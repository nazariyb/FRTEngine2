#include "Graphics/Render/MaterialUseRecorder.h"

#if FRT_WITH_DEV_TOOLS
#include <array>
#include <bit>
#include <map>
#include <optional>
#include <utility>

#include "Diagnostics/Diagnostics.h"
#include "EnginePaths.h"
#include "Enum.h"
#include "Graphics/Render/Material.h"
#include "Graphics/Render/MaterialFields.h"
#include "Hash/StableHash.h"
#include "Log/Log.h"
#include "Platform/FileSystem.h"
#include "Reflect/CanonicalEmitter.h"
#include "Reflect/DataTree.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/TreeWalkers.h"
#endif


namespace frt::graphics
{
namespace
{
// The innermost caller scope of each thread (the library itself is main thread only).
thread_local const SMaterialCallerScope* InnermostCallerScope = nullptr;
}

SMaterialCallerScope::SMaterialCallerScope (const std::filesystem::path& InModelPath, uint32 InAssimpIndex)
	: ModelPath(InModelPath)
	, AssimpIndex(InAssimpIndex)
	, Outer(InnermostCallerScope)
{
	InnermostCallerScope = this;
}

SMaterialCallerScope::~SMaterialCallerScope ()
{
	// Scopes close in the reverse order they opened (they live on the stack).
	frt_assert(InnermostCallerScope == this);
	InnermostCallerScope = Outer;
}

const SMaterialCallerScope* SMaterialCallerScope::GetCurrent () noexcept
{
	return InnermostCallerScope;
}
}


#if FRT_WITH_DEV_TOOLS
namespace frt::graphics
{
namespace
{
constexpr FStringLiteral StandaloneCaller = "standalone";
constexpr FStringLiteral ModelCallerPrefix = "model:";

// ---- The default as a canonical flow map (decision 9) ----

void AddNumber (reflect::CDataTreeBuilder& Builder, float Value)
{
	FString text;
	reflect::AppendCanonicalNumber(text, Value);
	Builder.Scalar(text.View(), reflect::EScalarStyle::Plain, 0u, 0u);
}

void AddText (reflect::CDataTreeBuilder& Builder, FStringView Text)
{
	// Text whatever it spells: the emitter quotes it only where YAML would read it as something else.
	Builder.Scalar(Text, reflect::EScalarStyle::DoubleQuoted, 0u, 0u);
}

void AddColor (reflect::CDataTreeBuilder& Builder, const SColor& Color)
{
	Builder.BeginSequence(0u, 0u, reflect::ECollectionStyle::Flow);
	AddNumber(Builder, Color.R);
	AddNumber(Builder, Color.G);
	AddNumber(Builder, Color.B);
	AddNumber(Builder, Color.A);
	Builder.End();
}

void AddKey (reflect::CDataTreeBuilder& Builder, FStringView Key)
{
	Builder.Key(Key, 0u, 0u);
}

// The 18 authored fields as a material document holds them (MaterialData.h: decision 2's names and order), with the
// texture strings in place of references.
reflect::CDataTree MakeDefaultTree (const SMaterialFields& M)
{
	reflect::CDataTreeBuilder builder;
	builder.BeginMap(0u, 0u, reflect::ECollectionStyle::Flow);
	AddKey(builder, "albedo");
	builder.BeginMap(0u, 0u, reflect::ECollectionStyle::Flow);
	AddKey(builder, "color");
	AddColor(builder, M.DiffuseAlbedo);
	AddKey(builder, "texture");
	AddText(builder, M.BaseColorTexturePath.View());
	builder.End();
	AddKey(builder, "metallic");
	AddNumber(builder, M.Metallic);
	AddKey(builder, "roughness");
	AddNumber(builder, M.Roughness);
	AddKey(builder, "emissive");
	builder.BeginMap(0u, 0u, reflect::ECollectionStyle::Flow);
	AddKey(builder, "color");
	AddColor(builder, M.Emissive);
	AddKey(builder, "intensity");
	AddNumber(builder, M.EmissiveIntensity);
	AddKey(builder, "texture");
	AddText(builder, M.EmissiveTexturePath.View());
	builder.End();
	AddKey(builder, "metallicRoughnessTexture");
	AddText(builder, M.MetallicRoughnessTexturePath.View());
	AddKey(builder, "normal");
	builder.BeginMap(0u, 0u, reflect::ECollectionStyle::Flow);
	AddKey(builder, "texture");
	AddText(builder, M.NormalTexturePath.View());
	AddKey(builder, "scale");
	AddNumber(builder, M.NormalScale);
	builder.End();
	AddKey(builder, "occlusion");
	builder.BeginMap(0u, 0u, reflect::ECollectionStyle::Flow);
	AddKey(builder, "texture");
	AddText(builder, M.OcclusionTexturePath.View());
	AddKey(builder, "strength");
	AddNumber(builder, M.OcclusionStrength);
	builder.End();
	AddKey(builder, "alpha");
	builder.BeginMap(0u, 0u, reflect::ECollectionStyle::Flow);
	AddKey(builder, "mode");
	builder.Scalar(enum_::ToString(M.AlphaMode), reflect::EScalarStyle::Plain, 0u, 0u);
	AddKey(builder, "cutoff");
	AddNumber(builder, M.AlphaCutoff);
	builder.End();
	AddKey(builder, "doubleSided");
	builder.Scalar(M.bDoubleSided ? FStringView("true") : FStringView("false"), reflect::EScalarStyle::Plain, 0u, 0u);
	AddKey(builder, "specular");
	builder.BeginMap(0u, 0u, reflect::ECollectionStyle::Flow);
	AddKey(builder, "factor");
	AddNumber(builder, M.SpecularFactor);
	AddKey(builder, "ior");
	AddNumber(builder, M.Ior);
	AddKey(builder, "transmission");
	AddNumber(builder, M.Transmission);
	builder.End();
	builder.End();

	reflect::CDataTree tree;
	const bool bFinished = builder.Finish(tree);
	frt_assert(bFinished);
	(void)bFinished;
	return tree;
}

// The whole map on one line: the root is flow, so everything below it is.
constexpr reflect::SEmitRule DefaultFlowRules[] = { { .Path = "", .bFlow = true } };

// ---- Reading a default back ----

bool Refuse (FString& Error, FString Message)
{
	Error = std::move(Message);
	return false;
}

bool ReadFloat (reflect::HDataNode Node, FStringView Path, float& Out, FString& Error)
{
	uint64 bits = 0u;
	FString message;
	if (!Node.IsScalar() || !reflect::ReadScalarAs(Node, reflect::EKind::Float, bits, &message))
	{
		return Refuse(Error, FString::Format("{}: not a float{}{}", Path, message.IsEmpty() ? "" : ": ", message));
	}
	Out = std::bit_cast<float>(static_cast<uint32>(bits));
	return true;
}

bool ReadColor (reflect::HDataNode Node, FStringView Path, SColor& Out, FString& Error)
{
	if (!Node.IsSequence() || Node.GetCount() != 4u)
	{
		return Refuse(Error, FString::Format("{}: not a colour of four floats", Path));
	}
	float* const channels[4] = { &Out.R, &Out.G, &Out.B, &Out.A };
	for (uint32 i = 0u; i < 4u; ++i)
	{
		if (!ReadFloat(Node.GetValue(i), Path, *channels[i], Error))
		{
			return false;
		}
	}
	return true;
}

bool ReadText (reflect::HDataNode Node, FStringView Path, FString& Out, FString& Error)
{
	const std::optional<FStringView> text = Node.AsText();
	if (!text)
	{
		return Refuse(Error, FString::Format("{}: not a text", Path));
	}
	Out = *text;
	return true;
}

// Default's 18 fields from its text, which must be exactly their canonical form.
bool ParseDefault (FStringView Text, SMaterialFields& Out, FString& Error)
{
	reflect::CDataTree tree;
	SDiagnostic diagnostic;
	if (!reflect::ParseYaml(Text, tree, &diagnostic))
	{
		return Refuse(Error, FString::Format("the default does not parse: {}", diagnostic.Message));
	}
	const reflect::HDataNode root = tree.GetRoot();
	if (!root.IsMap())
	{
		return Refuse(Error, FString("the default is no map"));
	}
	SMaterialFields m;
	const auto at = [&root] (FStringView Path) { return root.Find(Path); };
	if (!ReadColor(at("albedo.color"), "albedo.color", m.DiffuseAlbedo, Error)
		|| !ReadText(at("albedo.texture"), "albedo.texture", m.BaseColorTexturePath, Error)
		|| !ReadFloat(at("metallic"), "metallic", m.Metallic, Error)
		|| !ReadFloat(at("roughness"), "roughness", m.Roughness, Error)
		|| !ReadColor(at("emissive.color"), "emissive.color", m.Emissive, Error)
		|| !ReadFloat(at("emissive.intensity"), "emissive.intensity", m.EmissiveIntensity, Error)
		|| !ReadText(at("emissive.texture"), "emissive.texture", m.EmissiveTexturePath, Error)
		|| !ReadText(at("metallicRoughnessTexture"), "metallicRoughnessTexture", m.MetallicRoughnessTexturePath, Error)
		|| !ReadText(at("normal.texture"), "normal.texture", m.NormalTexturePath, Error)
		|| !ReadFloat(at("normal.scale"), "normal.scale", m.NormalScale, Error)
		|| !ReadText(at("occlusion.texture"), "occlusion.texture", m.OcclusionTexturePath, Error)
		|| !ReadFloat(at("occlusion.strength"), "occlusion.strength", m.OcclusionStrength, Error)
		|| !ReadFloat(at("alpha.cutoff"), "alpha.cutoff", m.AlphaCutoff, Error)
		|| !ReadFloat(at("specular.factor"), "specular.factor", m.SpecularFactor, Error)
		|| !ReadFloat(at("specular.ior"), "specular.ior", m.Ior, Error)
		|| !ReadFloat(at("specular.transmission"), "specular.transmission", m.Transmission, Error))
	{
		return false;
	}
	const std::optional<FStringView> mode = at("alpha.mode").AsText();
	if (!mode || !enum_::TryParse(*mode, &m.AlphaMode, false))
	{
		return Refuse(Error, FString("alpha.mode: not opaque, mask or blend"));
	}
	const std::optional<bool> doubleSided = at("doubleSided").AsBool();
	if (!doubleSided)
	{
		return Refuse(Error, FString("doubleSided: not true or false"));
	}
	m.bDoubleSided = *doubleSided;
	// Key order, spelling, extra keys, number spelling: the text must be the one its fields are written as.
	if (FormatMaterialDefault(m) != Text)
	{
		return Refuse(Error, FString("the default is not the canonical text of its fields"));
	}
	Out = std::move(m);
	return true;
}

// ---- Lines ----

[[nodiscard]] bool NeedsPathQuotes (FStringView Path) noexcept
{
	if (Path.IsEmpty())
	{
		return true;
	}
	for (const char ch : Path)
	{
		const unsigned char byte = static_cast<unsigned char>(ch);
		if (ch == ' ' || ch == '"' || ch == '\\' || byte < 0x20u || byte == 0x7Fu)
		{
			return true;
		}
	}
	return false;
}

void AppendPath (FString& Out, FStringView Path)
{
	if (!NeedsPathQuotes(Path))
	{
		Out.Append(Path);
		return;
	}
	Out.AppendChar('"');
	for (const char ch : Path)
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
	Out.AppendChar('"');
}

void AppendUseLine (FString& Out, const SMaterialUse& Use)
{
	if (Use.Guid.IsValid())
	{
		Use.Guid.AppendText(Out);
	}
	else
	{
		Out.AppendChar('-');
	}
	Out.AppendChar(' ');
	AppendPath(Out, Use.MaterialPath.View());
	Out.AppendChar(' ');
	if (Use.IsStandalone())
	{
		Out.Append(StandaloneCaller);
	}
	else
	{
		Out.Append(ModelCallerPrefix);
		AppendPath(Out, Use.ModelPath.View());
		Out.AppendChar('#');
		Out.AppendNumber(Use.AssimpIndex);
	}
	Out.AppendChar(' ');
	Out.Append(FString::Format("{:016x}", Use.DefaultHash).View());
	Out.AppendChar(' ');
	Out.Append(Use.Default.View());
}

[[nodiscard]] bool IsLowerHex (FStringView Text) noexcept
{
	for (const char ch : Text)
	{
		if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f')))
		{
			return false;
		}
	}
	return true;
}

// A path field at the start of Rest: plain up to the next space (or the end of Rest), or double-quoted. Rest is advanced
// past it. Either spelling is the one AppendPath writes (a plain path holds nothing NeedsPathQuotes quotes, a quoted one
// needs its quotes), so what the reader takes writes back as the text it read.
bool ReadPath (FStringView& Rest, FString& Out, FString& Error)
{
	Out.Clear();
	if (!Rest.StartsWith('"'))
	{
		uint32 length = 0u;
		while (length < Rest.Len() && Rest[length] != ' ')
		{
			const unsigned char byte = static_cast<unsigned char>(Rest[length]);
			if (Rest[length] == '"' || Rest[length] == '\\')
			{
				return Refuse(Error, FString("a plain path holds a quote or a backslash"));
			}
			if (byte < 0x20u || byte == 0x7Fu)
			{
				return Refuse(Error, FString::Format("a plain path holds the control character \\x{:02x}, which only a quoted one "
					"spells", static_cast<uint32>(byte)));
			}
			++length;
		}
		if (length == 0u)
		{
			return Refuse(Error, FString("a path is missing"));
		}
		Out = Rest.Left(length);
		Rest.RightChopInline(length);
		return true;
	}
	uint32 i = 1u;
	for (;;)
	{
		if (i >= Rest.Len())
		{
			return Refuse(Error, FString("a quoted path does not end"));
		}
		const char ch = Rest[i];
		if (ch == '"')
		{
			break;
		}
		if (ch != '\\')
		{
			Out.AppendChar(ch);
			++i;
			continue;
		}
		if (i + 1u < Rest.Len() && (Rest[i + 1u] == '"' || Rest[i + 1u] == '\\'))
		{
			Out.AppendChar(Rest[i + 1u]);
			i += 2u;
			continue;
		}
		uint8 byte = 0u;
		if (i + 3u < Rest.Len() && Rest[i + 1u] == 'x' && Rest.Mid(i + 2u, 2u).DecodeHex(std::span<uint8>(&byte, 1u)))
		{
			Out.AppendChar(static_cast<char>(byte));
			i += 4u;
			continue;
		}
		return Refuse(Error, FString("a quoted path holds an escape other than \\\", \\\\ or \\xHH"));
	}
	Rest.RightChopInline(i + 1u);
	if (!NeedsPathQuotes(Out.View()))
	{
		return Refuse(Error, FString("a path is quoted that needs no quotes"));
	}
	return true;
}

bool ExpectSpace (FStringView& Rest, FStringView What, FString& Error)
{
	if (!Rest.StartsWith(' '))
	{
		return Refuse(Error, FString::Format("no single space after {}", What));
	}
	Rest.RightChopInline(1u);
	if (Rest.StartsWith(' '))
	{
		return Refuse(Error, FString::Format("more than one space after {}", What));
	}
	return true;
}

bool ParseUseLine (FStringView Line, SMaterialUse& Out, FString& Error)
{
	FStringView rest = Line;

	// The GUID.
	const SStringSplit guid = rest.SplitFirst(' ');
	if (!guid)
	{
		return Refuse(Error, FString("fewer than five fields"));
	}
	if (guid.Left != "-")
	{
		const std::optional<assets::SGuid> parsed = guid.Left.Len() == assets::SGuid::TextLength && IsLowerHex(guid.Left)
			? assets::SGuid::Parse(guid.Left) : std::nullopt;
		if (!parsed || !parsed->IsValid())
		{
			return Refuse(Error, FString::Format("'{}' is neither a GUID of 32 lowercase hex digits nor -", guid.Left.Truncate(40u)));
		}
		Out.Guid = *parsed;
	}
	rest = guid.Right;
	if (rest.StartsWith(' '))
	{
		return Refuse(Error, FString("more than one space after the GUID"));
	}

	// The requested path.
	if (!ReadPath(rest, Out.MaterialPath, Error) || !ExpectSpace(rest, "the material path", Error))
	{
		return false;
	}

	// The caller.
	if (rest.StartsWith(FStringView(StandaloneCaller)) && rest.RightChop(StandaloneCaller.Len()).StartsWith(' '))
	{
		rest.RightChopInline(StandaloneCaller.Len());
	}
	else if (rest.StartsWith(FStringView(ModelCallerPrefix)))
	{
		rest.RightChopInline(ModelCallerPrefix.Len());
		if (rest.StartsWith('"'))
		{
			if (!ReadPath(rest, Out.ModelPath, Error))
			{
				return false;
			}
		}
		else
		{
			// Plain: the token up to the space, its last '#' before the index (a '#' in the path is the path's).
			const SStringSplit token = rest.SplitFirst(' ');
			const FStringView text = token ? token.Left : rest;
			const uint32 separator = text.FindLast('#');
			if (separator == FStringView::NotFound || separator == 0u)
			{
				return Refuse(Error, FString("a model caller has no model path or no '#'"));
			}
			// The token holds no space, so a plain read takes all of it.
			FStringView model = text.Left(separator);
			if (!ReadPath(model, Out.ModelPath, Error))
			{
				return false;
			}
			rest.RightChopInline(separator);
		}
		if (!rest.StartsWith('#'))
		{
			return Refuse(Error, FString("a model caller has no '#' before its Assimp index"));
		}
		rest.RightChopInline(1u);
		const SStringSplit index = rest.SplitFirst(' ');
		const FStringView digits = index ? index.Left : rest;
		const std::optional<uint32> parsed = !digits.IsEmpty() && !digits.StartsWith('+') && (digits == "0" || !digits.StartsWith('0'))
			? digits.ToUInt32() : std::nullopt;
		if (!parsed)
		{
			return Refuse(Error, FString::Format("the Assimp index '{}' is no decimal number", digits.Truncate(20u)));
		}
		Out.AssimpIndex = *parsed;
		rest.RightChopInline(digits.Len());
	}
	else
	{
		return Refuse(Error, FString("the caller is neither standalone nor model:<path>#<index>"));
	}
	if (!ExpectSpace(rest, "the caller", Error))
	{
		return false;
	}

	// The hash and the default.
	const SStringSplit hashField = rest.SplitFirst(' ');
	const std::optional<uint64> parsedHash = hashField && hashField.Left.Len() == 16u && IsLowerHex(hashField.Left)
		? hashField.Left.ToUInt64(16u) : std::nullopt;
	if (!parsedHash)
	{
		return Refuse(Error, FString("no default hash of 16 lowercase hex digits"));
	}
	Out.DefaultHash = *parsedHash;
	Out.Default = hashField.Right;
	if (Out.Default.IsEmpty())
	{
		return Refuse(Error, FString("no default"));
	}
	if (hash::Xxh3_64(Out.Default.View()) != Out.DefaultHash)
	{
		return Refuse(Error, FString::Format("the hash {:016x} is not XXH3-64 of the default ({:016x})", Out.DefaultHash,
			hash::Xxh3_64(Out.Default.View())));
	}
	SMaterialFields ignored;
	FString defaultError;
	if (!ParseDefault(Out.Default.View(), ignored, defaultError))
	{
		return Refuse(Error, std::move(defaultError));
	}
	return true;
}

// The mount path of an absolute path, or its absolute generic spelling outside every mount.
FString ToRecordedPath (const std::filesystem::path& Path)
{
	if (std::optional<FString> mount = paths::ToMountPath(Path))
	{
		return std::move(*mount);
	}
	return FString::FromPath(Path.lexically_normal(), EPathStyle::Generic);
}

struct SLineLess
{
	[[nodiscard]] bool operator() (const FString& A, const FString& B) const noexcept
	{
		return A.View() < B.View();
	}
};
}


FString FormatMaterialDefault (const SMaterialFields& Default)
{
	reflect::SEmitPolicy policy;
	policy.Rules = DefaultFlowRules;
	FString text;
	SDiagnostic error;
	// Every field is a number, a word or text: refused only for a texture string that is not valid UTF-8 (empty text).
	if (!reflect::EmitCanonical(MakeDefaultTree(Default), policy, text, &error))
	{
		return FString();
	}
	(void)text.RemoveFromEnd("\n");
	return text;
}

FString FormatMaterialDefault (const SMaterial& Default)
{
	return FormatMaterialDefault(ToMaterialFields(Default));
}

FString FormatMaterialUses (std::span<const SMaterialUse> Uses)
{
	FString text(MaterialUsesHeader);
	text.AppendChar('\n');
	for (const SMaterialUse& use : Uses)
	{
		AppendUseLine(text, use);
		text.AppendChar('\n');
	}
	return text;
}


struct CMaterialUseRecorder::SImpl
{
	// Each distinct use by its line, which sorts the file.
	std::map<FString, SMaterialUse, SLineLess> Uses;
};

CMaterialUseRecorder::CMaterialUseRecorder ()
	: Impl(std::make_unique<SImpl>())
{}

CMaterialUseRecorder::~CMaterialUseRecorder () = default;

void CMaterialUseRecorder::Record (const assets::SGuid& Guid, const std::filesystem::path& MaterialPath,
	const SMaterialCallerScope* Caller, const SMaterial& Default)
{
	SMaterialUse use;
	use.Guid = Guid;
	use.MaterialPath = ToRecordedPath(MaterialPath);
	if (Caller != nullptr)
	{
		use.ModelPath = ToRecordedPath(Caller->GetModelPath());
		use.AssimpIndex = Caller->GetAssimpIndex();
	}
	use.Default = FormatMaterialDefault(Default);
	if (use.Default.IsEmpty())
	{
		// No line the reader would take: say so, record the rest.
		log::Error(log::Assets, "material uses: the use of {} is not recorded: a texture string of its default is not valid UTF-8",
			use.MaterialPath);
		return;
	}
	use.DefaultHash = hash::Xxh3_64(use.Default.View());
	FString line;
	AppendUseLine(line, use);
	Impl->Uses.try_emplace(std::move(line), std::move(use));
}

std::vector<SMaterialUse> CMaterialUseRecorder::GetUses () const
{
	std::vector<SMaterialUse> uses;
	uses.reserve(Impl->Uses.size());
	for (const auto& entry : Impl->Uses)
	{
		uses.push_back(entry.second);
	}
	return uses;
}

uint32 CMaterialUseRecorder::GetUseCount () const noexcept
{
	return static_cast<uint32>(Impl->Uses.size());
}

FString CMaterialUseRecorder::ToText () const
{
	return FormatMaterialUses(GetUses());
}

bool CMaterialUseRecorder::Write (const std::filesystem::path& File, FString* OutError) const
{
	return platform::WriteFileAtomic(File, ToText().View(), false, OutError);
}


bool ReadMaterialUses (FStringView Text, std::vector<SMaterialUse>& Out, FString& Error)
{
	Out.clear();
	Error.Clear();
	if (!Text.EndsWith('\n'))
	{
		Error = Text.IsEmpty() ? FString("line 1: no header (the text is empty)") : FString("the last line does not end in LF");
		return false;
	}
	uint32 lineNumber = 0u;
	FStringView rest = Text;
	FStringView previous;
	bool bHasPrevious = false;
	std::vector<SMaterialUse> uses;
	while (!rest.IsEmpty())
	{
		++lineNumber;
		const SStringSplit split = rest.SplitFirst('\n');
		const FStringView line = split.Left;
		rest = split.Right;
		FString lineError;
		if (line.Contains('\r'))
		{
			lineError = "a carriage return (the format is LF only)";
		}
		else if (lineNumber == 1u)
		{
			if (line != FStringView(MaterialUsesHeader))
			{
				lineError = FString::Format("the header is not '{}'", MaterialUsesHeader);
			}
		}
		else if (bHasPrevious && !(previous < line))
		{
			lineError = previous == line ? FString("a use repeats the line before it") : FString("the lines are not sorted");
		}
		else
		{
			SMaterialUse use;
			if (ParseUseLine(line, use, lineError))
			{
				uses.push_back(std::move(use));
			}
		}
		if (!lineError.IsEmpty())
		{
			Error = FString::Format("line {}: {}", lineNumber, lineError);
			return false;
		}
		if (lineNumber > 1u)
		{
			previous = line;
			bHasPrevious = true;
		}
	}
	Out = std::move(uses);
	return true;
}

SMaterialFields MakeRecordedDefault (const SMaterialUse& Use)
{
	SMaterialFields material;
	FString error;
	const bool bParsed = ParseDefault(Use.Default.View(), material, error);
	frt_assert(bParsed);
	(void)bParsed;
	return material;
}
}
#endif
