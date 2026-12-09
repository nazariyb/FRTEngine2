#include "Assets/Meta/LegacyMaterialReader.h"


/**
 * The legacy material read (LegacyMaterialReader.h; dev only since D7). The YAML formats (v2, v3) are read by the material
 * visitor the legacy serializers had (deleted in D7, with yaml-cpp's archives), here over CTreeReadArchive and ParseYaml's
 * tree instead of yaml-cpp; the v1 key:value lines by the line reader the legacy text serializer had. The words of the
 * raster state are the format's, read as the serializers read them (nothing reads the fields since M7; the migrations'
 * record keeps them in enums of its own, M9a decision 61, and the reader hands out what the library always did).
 */
#if FRT_WITH_DEV_TOOLS

#include <optional>

#include "Enum.h"
#include "Assets/Archive.h"
#include "Assets/TextAssetIO.h"
#include "Graphics/Render/MaterialFields.h"
#include "Graphics/SColor.h"
#include "Platform/Platform.h"
#include "Reflect/DataTree.h"
#include "Reflect/DataTreeArchive.h"
#include "Reflect/DataTreeYaml.h"
#include "Unicode/Ascii.h"


namespace frt::assets
{
namespace
{
using graphics::ELegacyCompareFunc;
using graphics::ELegacyCullMode;
using graphics::SMaterialFields;
using reflect::CDataTree;
using reflect::CDataTreeBuilder;
using reflect::EScalarStyle;
using reflect::HDataNode;

// The YAML format's versions: v2 is a strict subset of v3, every key it has meaning the same thing.
constexpr int32 FirstYamlVersion = 2;
constexpr int32 LastYamlVersion = 3;

// ---------------- yaml-cpp's meanings over ParseYaml's tree ----------------

// yaml-cpp's null spellings that ParseYaml keeps as text: a plain `Null` or `NULL` (ParseYaml's own nulls - an empty value,
// `~`, `null` - are Null nodes already). The yaml-cpp reader skipped a null key, so the tree read here says null there too.
[[nodiscard]] bool IsYamlCppNullText (HDataNode Node) noexcept
{
	return Node.IsScalar() && !Node.IsNull() && Node.GetScalarStyle() == EScalarStyle::Plain
		&& (Node.GetText() == "Null" || Node.GetText() == "NULL");
}

// Node and everything below it into Builder, a yaml-cpp null spelling as a null at its position.
void CopyWithYamlCppNulls (HDataNode Node, CDataTreeBuilder& Builder)
{
	if (Node.IsMap())
	{
		Builder.BeginMap(Node.GetLine(), Node.GetColumn(), Node.GetCollectionStyle());
		for (const reflect::SDataChild child : Node.GetChildren())
		{
			Builder.Key(child.Key, child.KeyLine, child.KeyColumn);
			CopyWithYamlCppNulls(child.Value, Builder);
		}
		Builder.End();
	}
	else if (Node.IsSequence())
	{
		Builder.BeginSequence(Node.GetLine(), Node.GetColumn(), Node.GetCollectionStyle());
		for (const reflect::SDataChild child : Node.GetChildren())
		{
			CopyWithYamlCppNulls(child.Value, Builder);
		}
		Builder.End();
	}
	else if (IsYamlCppNullText(Node))
	{
		Builder.Null(Node.GetLine(), Node.GetColumn());
	}
	else
	{
		Builder.Subtree(Node);
	}
}

// yaml-cpp's convert<bool>: y/n, yes/no, true/false, on/off, in a flexible case (all lower case, all upper case, or a capital
// followed by either), whatever the scalar's style.
[[nodiscard]] std::optional<bool> ParseYamlCppBool (FStringView Text) noexcept
{
	if (Text.IsEmpty())
	{
		return std::nullopt;
	}
	const auto all = [] (FStringView Part, bool bUpper)
	{
		for (const char ch : Part)
		{
			if (bUpper ? !ascii::IsUpper(ch) : !ascii::IsLower(ch))
			{
				return false;
			}
		}
		return true;
	};
	const FStringView rest = Text.RightChop(1u);
	if (!all(Text, false) && !(ascii::IsUpper(Text[0]) && (all(rest, false) || all(rest, true))))
	{
		return std::nullopt;
	}
	struct SWords
	{
		FStringLiteral True;
		FStringLiteral False;
	};
	constexpr SWords words[] = { { "y", "n" }, { "yes", "no" }, { "true", "false" }, { "on", "off" } };
	for (const SWords& pair : words)
	{
		if (Text.Equals<ESearchCase::IgnoreCaseAscii>(pair.True))
		{
			return true;
		}
		if (Text.Equals<ESearchCase::IgnoreCaseAscii>(pair.False))
		{
			return false;
		}
	}
	return std::nullopt;
}

// A boolean as the yaml-cpp reader read one (ParseYamlCppBool); absent or null: false, not reported; anything else
// reported, V unchanged.
bool ReadBool (IReadArchive& Ar, FStringLiteral Name, bool& V)
{
	FString text;
	if (!Ar.Has(Name) || !Ar.Read(Name, text))
	{
		return false;
	}
	if (const std::optional<bool> value = ParseYamlCppBool(text))
	{
		V = *value;
		return true;
	}
	Ar.Report(ESeverity::Error, Name, FString::Format("the value '{}' cannot be read as a boolean", text));
	return false;
}

// ---------------- The raster state's words (the format's; case ignored) ----------------

bool ParseCullMode (FStringView Input, ELegacyCullMode& Out)
{
	const auto matches = [Input] (FStringView Name) { return Input.Equals<ESearchCase::IgnoreCaseAscii>(Name); };
	if (matches("none"))  { Out = ELegacyCullMode::None;  return true; }
	if (matches("front")) { Out = ELegacyCullMode::Front; return true; }
	if (matches("back"))  { Out = ELegacyCullMode::Back;  return true; }
	return false;
}

// The YAML format has no word for NotEqual; the v1 format has it and the abbreviations.
bool ParseDepthFunc (FStringView Input, bool bLegacyWords, ELegacyCompareFunc& Out)
{
	const auto matches = [Input] (FStringView Name) { return Input.Equals<ESearchCase::IgnoreCaseAscii>(Name); };
	if (matches("never"))                                           { Out = ELegacyCompareFunc::Never;        return true; }
	if (matches("less"))                                            { Out = ELegacyCompareFunc::Less;         return true; }
	if (matches("equal"))                                           { Out = ELegacyCompareFunc::Equal;        return true; }
	if (matches("less_equal") || (bLegacyWords && matches("lequal")))    { Out = ELegacyCompareFunc::LessEqual;    return true; }
	if (matches("greater"))                                         { Out = ELegacyCompareFunc::Greater;      return true; }
	if (bLegacyWords && (matches("not_equal") || matches("notequal")))   { Out = ELegacyCompareFunc::NotEqual;     return true; }
	if (matches("greater_equal") || (bLegacyWords && matches("gequal"))) { Out = ELegacyCompareFunc::GreaterEqual; return true; }
	if (matches("always"))                                          { Out = ELegacyCompareFunc::Always;       return true; }
	return false;
}

// ---------------- v2, v3: the YAML visitor ----------------

// A colour group `{ r, g, b, a }`: each component present overlays its channel; a missing or null one keeps it; a colour
// that is no map is skipped.
void ReadColour (IReadArchive& Ar, FStringLiteral Name, SColor& C)
{
	if (!Ar.BeginGroup(Name))
	{
		return;
	}
	Ar.Read("r", C.R);
	Ar.Read("g", C.G);
	Ar.Read("b", C.B);
	Ar.Read("a", C.A);
	Ar.EndGroup();
}

// Every key of the YAML format over M, each one present overlaying its field and a missing, null or unreadable one leaving
// it. False only when the file's own `version` is not 2 or 3.
bool ReadYamlMaterial (IReadArchive& Ar, SMaterialFields& M)
{
	int32 version = 0;
	Ar.Read("version", version);
	if (version < FirstYamlVersion || version > LastYamlVersion)
	{
		return false;
	}

	Ar.Read("name", M.Name);

	if (Ar.BeginGroup("shaders"))
	{
		Ar.Read("vertex", M.VertexShaderName);
		Ar.Read("pixel", M.PixelShaderName);
		Ar.EndGroup();
	}

	if (Ar.BeginGroup("albedo"))
	{
		ReadColour(Ar, "color", M.DiffuseAlbedo);
		Ar.Read("texture", M.BaseColorTexturePath);
		Ar.EndGroup();
	}

	Ar.Read("metallic", M.Metallic);
	Ar.Read("roughness", M.Roughness);

	if (Ar.BeginGroup("emissive"))
	{
		ReadColour(Ar, "color", M.Emissive);
		Ar.Read("intensity", M.EmissiveIntensity);
		Ar.Read("texture", M.EmissiveTexturePath);
		Ar.EndGroup();
	}

	Ar.Read("metallicRoughnessTexture", M.MetallicRoughnessTexturePath);

	if (Ar.BeginGroup("normal"))
	{
		Ar.Read("texture", M.NormalTexturePath);
		Ar.Read("scale", M.NormalScale);
		Ar.EndGroup();
	}

	if (Ar.BeginGroup("occlusion"))
	{
		Ar.Read("texture", M.OcclusionTexturePath);
		Ar.Read("strength", M.OcclusionStrength);
		Ar.EndGroup();
	}

	if (Ar.BeginGroup("alpha"))
	{
		// EAlphaMode's reflected names are the file's (Material.h); case is ignored, as for the others.
		FString mode;
		if (Ar.Read("mode", mode))
		{
			(void)enum_::TryParse(mode, &M.AlphaMode);
		}
		Ar.Read("cutoff", M.AlphaCutoff);
		Ar.EndGroup();
	}

	ReadBool(Ar, "doubleSided", M.bDoubleSided);

	if (Ar.BeginGroup("specular"))
	{
		Ar.Read("factor", M.SpecularFactor);
		Ar.Read("ior", M.Ior);
		Ar.Read("transmission", M.Transmission);
		Ar.EndGroup();
	}

	if (Ar.BeginGroup("depth"))
	{
		ReadBool(Ar, "enable", M.bDepthEnable);
		ReadBool(Ar, "write", M.bDepthWrite);
		FString func;
		if (Ar.Read("func", func))
		{
			(void)ParseDepthFunc(func, false, M.DepthFunc);
		}
		Ar.EndGroup();
	}

	FString cull;
	if (Ar.Read("cull", cull))
	{
		(void)ParseCullMode(cull, M.CullMode);
	}

	if (Ar.BeginGroup("blend"))
	{
		ReadBool(Ar, "enable", M.bAlphaBlend);
		Ar.EndGroup();
	}
	return true;
}

// ---------------- v1: the key:value lines ----------------

// A value that is no number (strict: "0.5x" is none) leaves the field as it was.
void ParseKeyValueFloat (FStringView Input, float& Out)
{
	if (const std::optional<float> value = Input.ToFloat())
	{
		Out = *value;
	}
}

void ReadKeyValueMaterial (FStringView Text, SMaterialFields& Out)
{
	for (const FStringView line : Text.Lines())
	{
		FStringView key;
		FStringView value;
		if (!text::TryParseKeyValue(line, &key, &value))
		{
			continue;
		}
		if (key == "version" || key.IsEmpty())
		{
			continue;
		}

		// The version probe skips a comment after the version, so the values skip theirs too. Names and paths are taken as
		// written, as they always were: a " #" in them is theirs.
		const FStringView setting = text::StripTrailingComment(value);

		if (key == "name")                    Out.Name = value;
		else if (key == "vertex_shader")      Out.VertexShaderName = value;
		else if (key == "pixel_shader")       Out.PixelShaderName = value;
		else if (key == "color")              Out.DiffuseAlbedo.FillFromString(setting);
		else if (key == "metallic")           ParseKeyValueFloat(setting, Out.Metallic);
		else if (key == "roughness")          ParseKeyValueFloat(setting, Out.Roughness);
		else if (key == "emissive")           Out.Emissive.FillFromString(setting);
		else if (key == "emissive_intensity") ParseKeyValueFloat(setting, Out.EmissiveIntensity);
		else if (key == "base_color_texture") Out.BaseColorTexturePath = value;
		else if (key == "cull")               (void)ParseCullMode(setting, Out.CullMode);
		else if (key == "depth_enable")       Out.bDepthEnable = setting.TryParseBool().value_or(Out.bDepthEnable);
		else if (key == "depth_write")        Out.bDepthWrite = setting.TryParseBool().value_or(Out.bDepthWrite);
		else if (key == "depth_func")         (void)ParseDepthFunc(setting, true, Out.DepthFunc);
		else if (key == "alpha_blend")        Out.bAlphaBlend = setting.TryParseBool().value_or(Out.bAlphaBlend);
	}
}

// The YAML text's keys over Out. False with Error when FRT's parser refuses the text or the file's `version` is not 2 or 3.
bool ReadYamlText (FStringView Text, const std::filesystem::path& File, SMaterialFields& Out, FString& Error)
{
	CDataTree parsed;
	SDiagnostic parseError;
	if (!reflect::ParseYaml(Text, parsed, &parseError))
	{
		Error = FString::Format("{}:{}:{}: the YAML reader refused it: {}", FString::FromPath(File, EPathStyle::Generic), parseError.Line,
			parseError.Column, parseError.Message);
		return false;
	}
	CDataTreeBuilder builder;
	CopyWithYamlCppNulls(parsed.GetRoot(), builder);
	CDataTree tree;
	SDiagnostic copyError;
	if (!builder.Finish(tree, &copyError))
	{
		Error = FString::Format("{}: the YAML reader refused it: {}", FString::FromPath(File, EPathStyle::Generic), copyError.Message);
		return false;
	}
	reflect::CTreeReadArchive archive(tree.GetRoot());
	if (!ReadYamlMaterial(archive, Out))
	{
		Error = FString::Format("{}: the YAML reader refused it (its version is not 2 or 3)", FString::FromPath(File, EPathStyle::Generic));
		return false;
	}
	return true;
}
}


bool ReadLegacyMaterialText (FStringView Text, const std::filesystem::path& File, const graphics::SMaterialFields& Default,
	graphics::SMaterialFields& Out, FString& Error)
{
	Error.Clear();
	Out = Default;

	// The legacy library's order: YAML (v2, v3) first, the v1 key:value text as the fallback, by the first key's version.
	const int32 version = text::GetTextAssetVersionFromText(Text);
	bool bRead = false;
	if (version >= FirstYamlVersion && version <= LastYamlVersion)
	{
		bRead = ReadYamlText(Text, File, Out, Error);
	}
	else if (version == 1)
	{
		ReadKeyValueMaterial(Text, Out);
		bRead = true;
	}
	else
	{
		Error = FString::Format("{}: no legacy material reader takes it (missing, unreadable, or not version 1, 2 or 3)",
			FString::FromPath(File, EPathStyle::Generic));
	}

	if (Out.Name.IsEmpty())
	{
		Out.Name = FString::FromPath(File.stem());
	}
	const bool bWantsBaseColorTexture = !Out.BaseColorTexturePath.IsEmpty();
	Out.Flags << (graphics::EMaterialFlags::UseBaseColorTexture + bWantsBaseColorTexture);
	// Raster preview blends what the path tracer treats stochastically.
	Out.bAlphaBlend = Out.bAlphaBlend || Out.AlphaMode == graphics::EAlphaMode::Blend;
	return bRead;
}

bool ReadLegacyMaterialFile (const std::filesystem::path& File, const graphics::SMaterialFields& Default, graphics::SMaterialFields& Out,
	FString& Error)
{
	// Decoded as the legacy readers decoded it (platform::ReadFileText's Detect: a BOM, UTF-16): a UTF-16 file read as bytes
	// would match no key.
	const std::optional<FString> text = platform::ReadFileText(File);
	return ReadLegacyMaterialText(text.has_value() ? text->View() : FStringView(), File, Default, Out, Error);
}

std::filesystem::path ResolveLegacyTexturePath (const std::filesystem::path& MaterialFile, FStringView Texture)
{
	if (Texture.IsEmpty())
	{
		return {};
	}
	std::filesystem::path path = Texture.ToPath();
	if (path.is_relative() && !MaterialFile.empty())
	{
		path = MaterialFile.parent_path() / path;
	}
	return path.lexically_normal();
}
}

#endif
