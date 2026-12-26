#include "Assets/Pipeline/Importers/TextureImport.h"

#include <algorithm>
#include <climits>
#include <filesystem>

// The implementation is compiled once, in the texture kernel (Pipeline/Builders/TextureKernel.cpp, M8 decision 20): this
// file sees only the declarations.
#include <stb_image.h>

#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Pipeline/Builders/TextureBuilder.h"
#include "Assets/Pipeline/Builders/TextureKernel.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/ImporterUtils.h"
#include "Platform/Platform.h"
#include "Reflect/TypeRegistry.h"


namespace frt::assets::importers
{
namespace
{
/**
 * Points Diagnostic (a problem of the settings field Field, FieldPath Settings.<Field>) at the file that sets it, which is
 * what a person edits to fix it: the resolver's provenance when it kept one (`explain` asks for it; a scan's resolution
 * does not), else the file's `.meta` when its Settings hold the field (at the key's line), read only now, on this error
 * path. False when neither says: a rule or the field's default sets it. The CSV importer has the same rule of its own:
 * its file is a source of its Translate step (the Translate:DataTable.Csv row), which this one is not.
 */
bool LocateSetting (
	const SAnalyzeInput& In,
	const SResolvedSettings& Settings,
	FStringView Field,
	SDiagnostic& Diagnostic)
{
	if (Settings.Table != nullptr)
	{
		for (const SSettingValue& value : Settings.Values)
		{
			if (value.Field < Settings.Table->Fields.size()
				&& Settings.Table->Fields[value.Field].Name.Equals<ESearchCase::IgnoreCase>(Field)
				&& !value.Source.File.IsEmpty())
			{
				Diagnostic.File = value.Source.File;
				Diagnostic.Line = value.Source.Line;
				Diagnostic.Column = 0u;
				return true;
			}
		}
	}
	if (In.Path.empty())
	{
		return false;
	}
	std::filesystem::path metaPath = In.Path;
	metaPath += ".meta";
	const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(metaPath);
	if (!bytes.has_value() || bytes->size() > 0xFFFFFFFFull)
	{
		return false;
	}
	SMetaParseResult meta;
	ParseMeta(FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size())), meta);
	for (const reflect::SDataChild& child : meta.Meta.Settings.GetRoot().GetChildren())
	{
		if (child.Key.Equals<ESearchCase::IgnoreCase>(Field))
		{
			Diagnostic.File = GetMetaPath(In.SourceFile);
			Diagnostic.Line = child.KeyLine;
			Diagnostic.Column = child.KeyColumn;
			return true;
		}
	}
	return false;
}
}


std::optional<SImageInfo> GetImageInfo (std::span<const uint8> Bytes) noexcept
{
	FString error;
	return GetImageInfo(Bytes, error);
}

std::optional<SImageInfo> GetImageInfo (std::span<const uint8> Bytes, FString& OutError) noexcept
{
	bool bFinal = false;
	return GetImageInfo(Bytes, Bytes.size(), OutError, bFinal);
}

std::optional<SImageInfo> GetImageInfo (
	std::span<const uint8> Bytes,
	uint64 FileBytes,
	FString& OutError,
	bool& OutFinal) noexcept
{
	OutFinal = false;
	if (Bytes.empty() || Bytes.size() > static_cast<size_t>(INT_MAX))
	{
		OutError = FString::Format("it reads 1 to {} bytes, not {}", INT_MAX, Bytes.size());
		return std::nullopt;
	}
	bool bMoreMayPass = false;
	if (!CheckPngChunks(Bytes, FileBytes, EPngWalk::Header, OutError, bMoreMayPass))
	{
		OutFinal = !bMoreMayPass;
		return std::nullopt;
	}
	SImageInfo info;
	if (stbi_info_from_memory(Bytes.data(), static_cast<int>(Bytes.size()), &info.Width, &info.Height, &info.Channels)
		== 0)
	{
		const char* const reason = stbi_failure_reason();
		OutError = reason != nullptr ? FString(reason) : FString("unknown format");
		return std::nullopt;
	}
	return info;
}

bool MayNeedMoreThanThePrefix (std::span<const uint8> Prefix) noexcept
{
	static constexpr uint8 PngSignature[] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
	static constexpr uint8 JpegStart[] = { 0xFF, 0xD8, 0xFF };
	const auto startsWith = [&] (std::span<const uint8> Signature)
	{
		return Prefix.size() >= Signature.size() && std::equal(Signature.begin(), Signature.end(), Prefix.begin());
	};
	return startsWith(PngSignature) || startsWith(JpegStart);
}

bool ReadTextureVariants (
	const SAnalyzeInput& In,
	const SResolvedSettings& Settings,
	SAnalyzeResult& Out,
	std::vector<ETextureColorSpace>& OutVariants)
{
	OutVariants.clear();
	if (Settings.Table == nullptr)
	{
		return true;   // no settings resolved (a test calling Analyze directly): the type's defaults, no variant
	}
	const std::optional<ETextureColorSpace> main = ParseTextureColorSpaceName(FindSettingValue(Settings, "ColorSpace"));
	FString error;
	if (!ParseTextureVariants(
		FindSettingValue(Settings, "Variants"), main.value_or(ETextureColorSpace::Srgb), OutVariants, error))
	{
		SDiagnostic diagnostic = MakeFileDiagnostic(
			In, ESeverity::Error,
			FString::Format(
				"the setting Variants (\"{}\") names no variant this texture can have: {}",
				FindSettingValue(Settings, "Variants"), error));
		diagnostic.FieldPath = FString("Settings.Variants");
		if (!LocateSetting(In, Settings, "Variants", diagnostic))
		{
			diagnostic.Message += FString::Format(
				" (not in the file's meta: a rule sets it; `FRT.bat assets explain {}` says which)", In.FileMountPath);
		}
		Out.Diagnostics.push_back(std::move(diagnostic));
		return false;
	}
	return true;
}

void AddTextureRecord (
	SAnalyzeResult& Out,
	int64 Width,
	int64 Height,
	int64 Channels,
	bool bHasAlpha,
	std::span<const ETextureColorSpace> Variants)
{
	Out.Tags.push_back({ "Width", STagValue::FromInt64(Width) });
	Out.Tags.push_back({ "Height", STagValue::FromInt64(Height) });
	Out.Tags.push_back({ "Channels", STagValue::FromInt64(Channels) });
	Out.Tags.push_back({ "HasAlpha", STagValue::FromBool(bHasAlpha) });
	// One sub-asset per variant (decision 26), typed frt.Texture: the Texture builder builds each in its space.
	for (const ETextureColorSpace space : Variants)
	{
		SSubEntryDecl& sub = Out.SubEntries.emplace_back();
		sub.Label = FString(TextureVariantLabel(space));
		sub.SubId = MakeLabelSubId(sub.Label);
		sub.Type = reflect::core_types::Get().Texture;
	}
}

void GetTextureBuilds (const SAnalyzeResult& Analysis, std::vector<SBuildRequest>& Out)
{
	Out.push_back(SBuildRequest { TextureBuilderName, 0u });
	for (const SSubEntryDecl& sub : Analysis.SubEntries)
	{
		if (ParseTextureVariantLabel(sub.Label).has_value())
		{
			Out.push_back(SBuildRequest { TextureBuilderName, sub.SubId });
		}
	}
}
}
