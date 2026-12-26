#include "Graphics/MaterialGoldens.h"

#if FRT_WITH_DEV_TOOLS
#include <algorithm>
#include <bit>
#include <system_error>

#include "Assets/Meta/LegacyMaterialReader.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaTypes.h"
#include "Assets/TextAssetIO.h"
#include "Enum.h"
#include "EnginePaths.h"
#include "Hash/StableHash.h"
#include "Platform/Platform.h"
#include "Reflect/CanonicalEmitter.h"
#include "Reflect/DocumentHeader.h"


namespace frt::test::material_goldens
{
namespace
{
constexpr FStringLiteral FieldsHeader = "# FRT material fields v1";
constexpr FStringLiteral FieldsComment =
	"# Written by MaterialFieldGoldenTest (FRT_UPDATE_GOLDENS=1) through Core-Test/Graphics/MaterialGoldens.h: decision 36's\n"
	"# fields of every committed material as the legacy runtime read it (ReadLegacyMaterialFile) over each recorded default\n"
	"# (Core-Test/Assets/Golden/MaterialUses-*.txt), or over SMaterial{} for a material no use records; floats as their bits,\n"
	"# texture fields as the mount paths of the files the runtime opens. A frozen record once the materials are migrated.\n";
constexpr FStringLiteral StandaloneCaller = "standalone";

void AppendFloatBits (FString& Out, float Value)
{
	Out.Append(FString::Format("{:08x}", std::bit_cast<uint32>(Value)).View());
}

void AppendDecimal (FString& Out, float Value)
{
	reflect::AppendCanonicalNumber(Out, Value);
}

void AppendFloatLine (FString& Out, FStringView Name, float Value)
{
	Out.Append(Name);
	Out.AppendChar(' ');
	AppendFloatBits(Out, Value);
	Out.Append(" # ");
	AppendDecimal(Out, Value);
	Out.AppendChar('\n');
}

void AppendColorLine (FString& Out, FStringView Name, const SColor& Color)
{
	const float channels[4] = { Color.R, Color.G, Color.B, Color.A };
	Out.Append(Name);
	for (const float channel : channels)
	{
		Out.AppendChar(' ');
		AppendFloatBits(Out, channel);
	}
	Out.Append(" #");
	for (const float channel : channels)
	{
		Out.AppendChar(' ');
		AppendDecimal(Out, channel);
	}
	Out.AppendChar('\n');
}

void AppendTextLine (FString& Out, FStringView Name, FStringView Text)
{
	Out.Append(Name);
	Out.Append(" \"");
	for (const char ch : Text)
	{
		const unsigned char byte = static_cast<unsigned char>(ch);
		if (ch == '"' || ch == '\\')
		{
			Out.AppendChar('\\');
			Out.AppendChar(ch);
		}
		else if (byte < 0x20u || byte == 0x7Fu)
		{
			Out.Append(FString::Format("\\x{:02x}", static_cast<uint32>(byte)).View());
		}
		else
		{
			Out.AppendChar(ch);
		}
	}
	Out.Append("\"\n");
}

bool Refuse (FString& Error, FString Message)
{
	Error = std::move(Message);
	return false;
}

[[nodiscard]] bool IsLowerHex (FStringView Text) noexcept
{
	return !Text.IsEmpty()
		&& std::all_of(
			Text.begin(), Text.end(), [] (char Ch) { return (Ch >= '0' && Ch <= '9') || (Ch >= 'a' && Ch <= 'f'); });
}

// The value after "Name " on Line.
bool TakeValue (FStringView Line, FStringView Name, FStringView& Value, FString& Error)
{
	if (!Line.StartsWith(Name) || !Line.RightChop(Name.Len()).StartsWith(' '))
	{
		return Refuse(Error, FString::Format("expected {}", Name));
	}
	Value = Line.RightChop(Name.Len() + 1u);
	return true;
}

bool ReadBits (FStringView Token, float& Out, FString& Error)
{
	const std::optional<uint32> bits = Token.Len() == 8u && IsLowerHex(Token) ? Token.ToUInt32(16u) : std::nullopt;
	if (!bits)
	{
		return Refuse(Error, FString::Format("'{}' is not 8 lowercase hex digits", Token.Truncate(20u)));
	}
	Out = std::bit_cast<float>(*bits);
	return true;
}

// "<8 hex>[ <8 hex>...] # ..." (the comment is checked when the block is written again).
bool ReadFloats (FStringView Value, std::span<float> Out, FString& Error)
{
	FStringView rest = Value;
	for (float& value : Out)
	{
		const SStringSplit token = rest.SplitFirst(' ');
		if (!token || !ReadBits(token.Left, value, Error))
		{
			return Error.IsEmpty() ? Refuse(Error, FString("too few values")) : false;
		}
		rest = token.Right;
	}
	if (!rest.StartsWith('#'))
	{
		return Refuse(Error, FString("no '#' comment after the values"));
	}
	return true;
}

bool ReadQuoted (FStringView Value, FString& Out, FString& Error)
{
	Out.Clear();
	if (Value.Len() < 2u || !Value.StartsWith('"') || !Value.EndsWith('"'))
	{
		return Refuse(Error, FString("not a double-quoted text"));
	}
	const FStringView body = Value.Mid(1u, Value.Len() - 2u);
	for (uint32 i = 0u; i < body.Len();)
	{
		const char ch = body[i];
		if (ch == '"')
		{
			return Refuse(Error, FString("an unescaped quote"));
		}
		if (ch != '\\')
		{
			Out.AppendChar(ch);
			++i;
			continue;
		}
		if (i + 1u < body.Len() && (body[i + 1u] == '"' || body[i + 1u] == '\\'))
		{
			Out.AppendChar(body[i + 1u]);
			i += 2u;
			continue;
		}
		uint8 byte = 0u;
		if (i + 3u < body.Len() && body[i + 1u] == 'x' && body.Mid(i + 2u, 2u).DecodeHex(std::span<uint8>(&byte, 1u)))
		{
			Out.AppendChar(static_cast<char>(byte));
			i += 4u;
			continue;
		}
		return Refuse(Error, FString("an escape other than \\\", \\\\ or \\xHH"));
	}
	return true;
}

// The lines of one block, from "material" to "Flags", into Out. Lines points at the block's first line.
bool ReadBlock (std::span<const FStringView> Lines, SMaterialFieldBlock& Out, uint32& OutBad, FString& Error)
{
	constexpr uint32 BlockLines = 23u;
	if (Lines.size() < BlockLines)
	{
		OutBad = static_cast<uint32>(Lines.size());
		return Refuse(Error, FString("the block ends early"));
	}
	uint32 line = 0u;
	FStringView value;
	const auto fail = [&] ()
	{
		OutBad = line;
		return false;
	};

	if (!TakeValue(Lines[line], "material", value, Error))
	{
		return fail();
	}
	const std::optional<assets::SGuid> guid =
		value.Len() == assets::SGuid::TextLength && IsLowerHex(value) ? assets::SGuid::Parse(value) : std::nullopt;
	if (!guid || !guid->IsValid())
	{
		Error = "not a GUID of 32 lowercase hex digits";
		return fail();
	}
	Out.Guid = *guid;
	++line;
	if (!TakeValue(Lines[line], "use", value, Error))
	{
		return fail();
	}
	Out.Use = value;
	++line;
	if (!TakeValue(Lines[line], "default", value, Error))
	{
		return fail();
	}
	const std::optional<uint64> hash = value.Len() == 16u && IsLowerHex(value) ? value.ToUInt64(16u) : std::nullopt;
	if (!hash)
	{
		Error = "not a hash of 16 lowercase hex digits";
		return fail();
	}
	Out.DefaultHash = *hash;
	++line;
	if (!TakeValue(Lines[line], "file", value, Error))
	{
		return fail();
	}
	Out.File = value;
	++line;

	graphics::SMaterialFields& m = Out.Fields;
	const auto color = [&] (FStringView Name, SColor& Color)
	{
		float channels[4] = {};
		if (!TakeValue(Lines[line], Name, value, Error) || !ReadFloats(value, channels, Error))
		{
			return false;
		}
		Color = SColor(channels[0], channels[1], channels[2], channels[3]);
		++line;
		return true;
	};
	const auto number = [&] (FStringView Name, float& Number)
	{
		if (!TakeValue(Lines[line], Name, value, Error) || !ReadFloats(value, std::span<float>(&Number, 1u), Error))
		{
			return false;
		}
		++line;
		return true;
	};
	const auto text = [&] (FStringView Name, FString& Text)
	{
		if (!TakeValue(Lines[line], Name, value, Error) || !ReadQuoted(value, Text, Error))
		{
			return false;
		}
		++line;
		return true;
	};
	if (!color("DiffuseAlbedo", m.DiffuseAlbedo) || !text("BaseColorTexturePath", m.BaseColorTexturePath)
		|| !number("Metallic", m.Metallic) || !number("Roughness", m.Roughness) || !color("Emissive", m.Emissive)
		|| !number("EmissiveIntensity", m.EmissiveIntensity) || !text("EmissiveTexturePath", m.EmissiveTexturePath)
		|| !text("MetallicRoughnessTexturePath", m.MetallicRoughnessTexturePath)
		|| !text("NormalTexturePath", m.NormalTexturePath) || !number("NormalScale", m.NormalScale)
		|| !text("OcclusionTexturePath", m.OcclusionTexturePath) || !number("OcclusionStrength", m.OcclusionStrength))
	{
		return fail();
	}
	if (!TakeValue(Lines[line], "AlphaMode", value, Error) || !enum_::TryParse(value, &m.AlphaMode, false))
	{
		Error = Error.IsEmpty() ? FString("not opaque, mask or blend") : Error;
		return fail();
	}
	++line;
	if (!number("AlphaCutoff", m.AlphaCutoff))
	{
		return fail();
	}
	if (!TakeValue(Lines[line], "bDoubleSided", value, Error) || (value != "true" && value != "false"))
	{
		Error = Error.IsEmpty() ? FString("not true or false") : Error;
		return fail();
	}
	m.bDoubleSided = value == "true";
	++line;
	if (!number("SpecularFactor", m.SpecularFactor) || !number("Ior", m.Ior) || !number("Transmission", m.Transmission))
	{
		return fail();
	}
	if (!TakeValue(Lines[line], "Flags", value, Error) || value.Len() != 8u || !IsLowerHex(value))
	{
		Error = Error.IsEmpty() ? FString("not 8 lowercase hex digits") : Error;
		return fail();
	}
	m.Flags.Flags = static_cast<decltype(m.Flags.Flags)>(*value.ToUInt32(16u));
	++line;
	frt_assert(line == BlockLines);
	return true;
}
}


bool SMaterialFieldBlock::IsBefore (const SMaterialFieldBlock& Other) const
{
	if (Guid != Other.Guid)
	{
		return Guid < Other.Guid;
	}
	if (Use != Other.Use)
	{
		return Use.View() < Other.Use.View();
	}
	return DefaultHash < Other.DefaultHash;
}

bool SMaterialFieldBlock::HasKeyOf (const SMaterialFieldBlock& Other) const
{
	return Guid == Other.Guid && Use == Other.Use && DefaultHash == Other.DefaultHash;
}

FString DescribeCaller (const graphics::SMaterialUse& Use)
{
	return Use.IsStandalone()
		? FString(StandaloneCaller)
		: FString::Format("model:{}#{}", Use.ModelPath, Use.AssimpIndex);
}

uint64 GetUnusedMaterialHash ()
{
	return hash::Xxh3_64(graphics::FormatMaterialDefault(graphics::SMaterialFields {}).View());
}

FString FormatMaterialFieldBlock (const SMaterialFieldBlock& Block)
{
	const graphics::SMaterialFields& m = Block.Fields;
	FString out;
	out.Append("material ");
	Block.Guid.AppendText(out);
	out.Append("\nuse ");
	out.Append(Block.Use.View());
	out.Append(FString::Format("\ndefault {:016x}\nfile ", Block.DefaultHash).View());
	out.Append(Block.File.View());
	out.AppendChar('\n');
	AppendColorLine(out, "DiffuseAlbedo", m.DiffuseAlbedo);
	AppendTextLine(out, "BaseColorTexturePath", m.BaseColorTexturePath.View());
	AppendFloatLine(out, "Metallic", m.Metallic);
	AppendFloatLine(out, "Roughness", m.Roughness);
	AppendColorLine(out, "Emissive", m.Emissive);
	AppendFloatLine(out, "EmissiveIntensity", m.EmissiveIntensity);
	AppendTextLine(out, "EmissiveTexturePath", m.EmissiveTexturePath.View());
	AppendTextLine(out, "MetallicRoughnessTexturePath", m.MetallicRoughnessTexturePath.View());
	AppendTextLine(out, "NormalTexturePath", m.NormalTexturePath.View());
	AppendFloatLine(out, "NormalScale", m.NormalScale);
	AppendTextLine(out, "OcclusionTexturePath", m.OcclusionTexturePath.View());
	AppendFloatLine(out, "OcclusionStrength", m.OcclusionStrength);
	out.Append("AlphaMode ");
	out.Append(enum_::ToString(m.AlphaMode));
	out.AppendChar('\n');
	AppendFloatLine(out, "AlphaCutoff", m.AlphaCutoff);
	out.Append(m.bDoubleSided ? "bDoubleSided true\n" : "bDoubleSided false\n");
	AppendFloatLine(out, "SpecularFactor", m.SpecularFactor);
	AppendFloatLine(out, "Ior", m.Ior);
	AppendFloatLine(out, "Transmission", m.Transmission);
	out.Append(FString::Format("Flags {:08x}\n", static_cast<uint32>(m.Flags.Flags)).View());
	return out;
}

FString FormatMaterialFields (std::span<const SMaterialFieldBlock> Blocks)
{
	FString out(FieldsHeader);
	out.AppendChar('\n');
	out.Append(FieldsComment);
	for (const SMaterialFieldBlock& block : Blocks)
	{
		out.AppendChar('\n');
		out.Append(FormatMaterialFieldBlock(block).View());
	}
	return out;
}

bool ReadMaterialFields (FStringView Text, std::vector<SMaterialFieldBlock>& Out, FString& Error)
{
	Out.clear();
	Error.Clear();
	if (Text.Contains('\r'))
	{
		Error = "a carriage return (the format is LF only)";
		return false;
	}
	if (!Text.EndsWith('\n'))
	{
		Error = "the last line does not end in LF";
		return false;
	}
	std::vector<FStringView> lines;
	for (FStringView rest = Text; !rest.IsEmpty();)
	{
		const SStringSplit split = rest.SplitFirst('\n');
		lines.push_back(split.Left);
		rest = split.Right;
	}
	const auto refuse = [&] (size_t Index, FStringView Message)
	{
		Error = FString::Format("line {}: {}", Index + 1u, Message);
		return false;
	};
	if (lines.empty() || lines[0] != FStringView(FieldsHeader))
	{
		return refuse(0u, FString::Format("the header is not '{}'", FieldsHeader).View());
	}
	size_t index = 1u;
	while (index < lines.size() && lines[index].StartsWith('#'))
	{
		++index;
	}
	std::vector<SMaterialFieldBlock> blocks;
	while (index < lines.size())
	{
		if (!lines[index].IsEmpty())
		{
			return refuse(index, "expected a blank line before a block");
		}
		++index;
		SMaterialFieldBlock block;
		uint32 bad = 0u;
		FString blockError;
		const std::span<const FStringView> rest(lines.data() + index, lines.size() - index);
		if (!ReadBlock(rest, block, bad, blockError))
		{
			return refuse(index + bad, blockError.View());
		}
		// Canonical: the block written again is its own lines (the decimal comments, the escapes, the spellings).
		FString source;
		for (uint32 i = 0u; i < 23u; ++i)
		{
			source.Append(lines[index + i]);
			source.AppendChar('\n');
		}
		if (FormatMaterialFieldBlock(block) != source)
		{
			return refuse(index, "the block is not written as its values are (a comment or a spelling differs)");
		}
		if (!blocks.empty() && !blocks.back().IsBefore(block))
		{
			return refuse(
				index,
				blocks.back().HasKeyOf(block)
					? "a block repeats the key of the one before it"
					: "the blocks are not sorted");
		}
		blocks.push_back(std::move(block));
		index += 23u;
	}
	Out = std::move(blocks);
	return true;
}

std::filesystem::path GetMaterialFieldsPath ()
{
	return paths::GetEngineDir() / "Core-Test" / "Graphics" / "Golden" / "MaterialFields.txt";
}

std::filesystem::path GetMaterialUsesPath (FStringView Template)
{
	return paths::GetEngineDir() / "Core-Test" / "Assets" / "Golden" / ("MaterialUses-" + Template + ".txt").ToPath();
}

std::optional<FString> ReadGoldenText (const std::filesystem::path& File)
{
	const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(File);
	if (!bytes)
	{
		return std::nullopt;
	}
	const FStringView text(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size()));
	return FString(text).Replace("\r\n", "\n");
}

assets::CMountTable ResolveTemplateMounts (FStringView Template)
{
	return assets::CMountTable::Resolve(
		paths::GetEngineContentDir(), paths::GetEngineConfigPath().parent_path(),
		paths::GetEngineDir() / "Templates" / Template.ToPath(), nullptr);
}

bool FindCommittedMaterials (const assets::CMountTable& Mounts, std::vector<SCommittedMaterial>& Out, FString& Error)
{
	Out.clear();
	for (const assets::SMount& mount : Mounts.GetMounts())
	{
		if (mount.Kind == assets::EMountKind::Engine)
		{
			continue;
		}
		std::error_code ec;
		for (std::filesystem::recursive_directory_iterator it(mount.ContentDir, ec), end; !ec && it != end;
			it.increment(ec))
		{
			if (!it->is_regular_file(ec))
			{
				continue;
			}
			const std::filesystem::path& file = it->path();
			const FString name = FString::FromPath(file.filename());
			bool bMaterial = name.EndsWith(".frtmat.yml");
			if (!bMaterial && file.extension() == ".frt")
			{
				const std::optional<FString> text = platform::ReadFileText(file);
				bMaterial = text && reflect::ScanDocumentHeader(text->View()).Type == "frt.Material";
			}
			if (!bMaterial)
			{
				continue;
			}
			std::filesystem::path metaFile = file;
			metaFile += ".meta";
			const std::optional<FString> metaText = platform::ReadFileText(metaFile);
			assets::SMetaParseResult meta;
			if (metaText)
			{
				assets::ParseMeta(metaText->View(), meta);
			}
			const std::optional<FString> mountPath = Mounts.ToMountPath(file);
			if (!metaText || meta.State != assets::EMetaParseState::Ok || !meta.Meta.Guid.IsValid() || !mountPath)
			{
				Error = FString::Format(
					"{}: no readable meta with a GUID beside it", FString::FromPath(file, EPathStyle::Generic));
				return false;
			}
			Out.push_back(SCommittedMaterial { meta.Meta.Guid, file, *mountPath, meta.Meta.FormerPaths });
		}
		if (ec)
		{
			Error = FString::Format(
				"{}: {}", FString::FromPath(mount.ContentDir, EPathStyle::Generic),
				FString::FromUtf8Lossy(ec.message()));
			return false;
		}
	}
	std::sort(Out.begin(), Out.end(), [] (const SCommittedMaterial& A, const SCommittedMaterial& B)
	{
		return A.MountPath.View() < B.MountPath.View();
	});
	return true;
}

bool IsLegacyRuntimeMaterial (const std::filesystem::path& File)
{
	if (!FString::FromPath(File.filename()).EndsWith(".frtmat.yml"))
	{
		return false;
	}
	// Decoded as the legacy reader decodes it (platform::ReadFileText's Detect), the version probed as it probes it.
	const std::optional<FString> text = platform::ReadFileText(File);
	const int32 version = text.has_value() ? assets::text::GetTextAssetVersionFromText(*text) : 0;
	return version >= 1 && version <= 3;
}

bool ToMountTextures (
	graphics::SMaterialFields& Material,
	const std::filesystem::path& MaterialFile,
	const assets::CMountTable& Mounts,
	FString& Error)
{
	FString* const fields[] = {
		&Material.BaseColorTexturePath, &Material.EmissiveTexturePath, &Material.MetallicRoughnessTexturePath,
		&Material.NormalTexturePath, &Material.OcclusionTexturePath
	};
	for (FString* field : fields)
	{
		if (field->IsEmpty())
		{
			continue;
		}
		const std::filesystem::path file = assets::ResolveLegacyTexturePath(MaterialFile, field->View());
		const std::optional<FString> mountPath = Mounts.ToMountPath(file);
		if (!mountPath)
		{
			Error =
				FString::Format("the texture {} is outside every mount", FString::FromPath(file, EPathStyle::Generic));
			return false;
		}
		*field = *mountPath;
	}
	return true;
}

std::map<assets::SGuid, std::vector<uint64>> CollectDefaultHashes (std::span<const graphics::SMaterialUse> Uses)
{
	std::map<assets::SGuid, std::vector<uint64>> hashes;
	for (const graphics::SMaterialUse& use : Uses)
	{
		std::vector<uint64>& ofGuid = hashes[use.Guid];
		if (std::find(ofGuid.begin(), ofGuid.end(), use.DefaultHash) == ofGuid.end())
		{
			ofGuid.push_back(use.DefaultHash);
		}
	}
	for (auto& entry : hashes)
	{
		std::sort(entry.second.begin(), entry.second.end());
	}
	return hashes;
}
}
#endif
