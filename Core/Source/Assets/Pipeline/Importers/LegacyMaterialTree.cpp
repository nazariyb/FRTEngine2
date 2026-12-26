#include "Assets/Pipeline/Importers/LegacyMaterialTree.h"

#include <optional>
#include <span>
#include <utility>

#include "Assets/Archive.h"
#include "Assets/Pipeline/Importers/ImporterUtils.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Assets/TextAssetIO.h"
#include "Graphics/SColor.h"
#include "Reflect/CanonicalEmitter.h"
#include "Reflect/DataTreeArchive.h"
#include "Unicode/Ascii.h"


/**
 * The legacy material reader (LegacyMaterialTree.h; M7 decisions 15 and 16, piece L7): one walk over the legacy tree that
 * writes the v4 tree with a CDataTreeBuilder, every value at its source position, so a diagnostic about the v4 tree (the
 * gatherer's DATA009, a field's TYPE003) still points into the `.frtmat.yml`.
 *
 * The formats, as the legacy runtime read them (its serializers, deleted in M7: Graphics/Render/Serializers/
 * MaterialSerialize.cpp for v2 and v3, the v1 line reader of MaterialSerializers.cpp; decision 16's state for v4):
 * - **v2, v3**: YAML, the v4 field names already (the writer's names are frt.Material's, decision 2). Colour maps
 *   `{ r, g, b, a }` become sequences (a missing component is the field's C++ default component, listed); a sequence or
 *   any other colour value is malformed, as the runtime reads none. Texture strings are paths relative to the material.
 *   Keys the runtime never read (unknown ones) are kept: the gatherer reports them (TYPE003) and a writer keeps them.
 *   A null (yaml-cpp's: an empty value, `~`, `null`, `Null`, `NULL`) decides nothing: CYamlReadArchive skipped a null
 *   key, scalar or group, so the field kept the caller's value, and the key is left out (IsLegacyNull).
 * - **v4 under a legacy header** (`version: 4`, `name:`, then the canonical v4 body): the body as it is - colour sequences,
 *   `$asset` maps, nulls - with the same rules for anything legacy left in it (a colour map, a texture string). Its own
 *   `$type: frt.Material` and `$version: 4`, when it carries them, are the ones written; another is refused.
 * - **v1**: a flat tree of `key = value` lines (importers::ReadKeyValueTree, values not comment-stripped), a closed set of
 *   keys mapped to the v4 fields: `color` (albedo.color) and `emissive` (emissive.color) through SColor::FillFromString
 *   (`#hex` or `RGBA(r, g, b, a)`; anything else is malformed), `metallic`, `roughness`, `emissive_intensity` through the
 *   runtime's float parse (a value that is no number is left out, as the runtime leaves its field alone), each written in
 *   its shortest round-trip text so the reflected reader gets the runtime's bits, and `base_color_texture` (albedo.texture)
 *   as written. Every other key is dropped: the shader names and raster state (decision 15) and the keys the runtime
 *   ignores.
 * Pure: reads the tree and calls the resolver; any thread (Analyze runs it on workers). Tools/Lint/CheckPipeline.py
 * checked it while it was among the Material builder's sources, until piece C7d deleted the builder's legacy input.
 */
namespace frt::assets
{
namespace
{
using reflect::AppendCanonicalNumber;
using reflect::CDataTree;
using reflect::CDataTreeBuilder;
using reflect::ECollectionStyle;
using reflect::EScalarStyle;
using reflect::HDataNode;

using FResolver = TFunctionRef<std::optional<SGuid>(FStringView MountPath)>;

constexpr FStringLiteral MaterialTypeName = "frt.Material";
constexpr FStringLiteral MaterialVersionText = "4";
constexpr int32 LastLegacyVersion = 4;

// The legacy keys decision 15 drops: nothing reads them (GpuScene reads none; the live material keeps the caller default's
// until the v10 bump, and only the legacy reader's record, SMaterialFields, holds what a file says).
constexpr FStringLiteral DroppedKeys[] = { "shaders", "depth", "cull" };
constexpr FStringLiteral ColourKeys[] = { "r", "g", "b", "a" };


// The groups whose `color` is a colour, with the field's C++ default (SMaterialData: albedo White, emissive Black).
struct SColourGroup
{
	FStringLiteral Group;
	float Default[4];
};


constexpr SColourGroup ColourGroups[] = {
	{ "albedo", { 1.0f, 1.0f, 1.0f, 1.0f } },
	{ "emissive", { 0.0f, 0.0f, 0.0f, 1.0f } },
};

// The groups that hold a `texture`, and the root's one texture field.
constexpr FStringLiteral TextureGroups[] = { "albedo", "emissive", "normal", "occlusion" };
constexpr FStringLiteral RootTextureKey = "metallicRoughnessTexture";

[[nodiscard]] bool Contains (std::span<const FStringLiteral> Keys, FStringView Key) noexcept
{
	for (const FStringLiteral key : Keys)
	{
		if (Key == key)
		{
			return true;
		}
	}
	return false;
}

[[nodiscard]] const SColourGroup* FindColourGroup (FStringView Group) noexcept
{
	for (const SColourGroup& group : ColourGroups)
	{
		if (Group == group.Group)
		{
			return &group;
		}
	}
	return nullptr;
}

[[nodiscard]] FString JoinField (FStringView Group, FStringView Key)
{
	FString path(Group);
	path += '.';
	path += Key;
	return path;
}

// yaml-cpp's spellings of true (YAML 1.1, what the legacy runtime's CYamlReadArchive read `blend.enable` with), ASCII
// case ignored.
[[nodiscard]] bool SpellsTrue (HDataNode Node) noexcept
{
	if (!Node.IsScalar() || Node.IsNull())
	{
		return false;
	}
	const FStringView text = Node.GetText();
	for (const FStringView word : { FStringView("true"), FStringView("yes"), FStringView("on"), FStringView("y") })
	{
		if (text.Equals<ESearchCase::IgnoreCaseAscii>(word))
		{
			return true;
		}
	}
	return false;
}


class CConverter
{
public:
	CConverter (FStringView InMountPath, const FResolver* InResolver) noexcept
		: MountPath(InMountPath)
		, Resolver(InResolver)
	{}

	SLegacyMaterialRead Run (const CDataTree& Legacy)
	{
		const HDataNode root = Legacy.GetRoot();
		if (!root.IsMap())
		{
			Fail(FString("a legacy material is a map of keys, the first one `version:`"), root, {});
			return Finish();
		}
		const HDataNode version = root.FindChild("version");
		const std::optional<int32> number = version.IsScalar() && !version.IsNull()
			? text::StripTrailingComment(version.GetText()).ToInt32()
			: std::nullopt;
		if (!number.has_value() || *number < 1 || *number > LastLegacyVersion)
		{
			Fail(
				version.IsValid()
					? FString::Format(
						"the material's version '{}' has no reader (versions 1 to 4 have one)", version.GetText())
					: FString("the material has no `version:` key, so no reader takes it (versions 1 to 4 have one)"),
				version.IsValid() ? version : root, "version");
			return Finish();
		}
		Read.Version = *number;

		B.BeginMap(root.GetLine(), root.GetColumn());
		B.Key("$type", 0u, 0u);
		B.Scalar(MaterialTypeName, EScalarStyle::Plain, 0u, 0u);
		B.Key("$version", 0u, 0u);
		B.Scalar(MaterialVersionText, EScalarStyle::Plain, 0u, 0u);
		if (Read.Version == 1)
		{
			KeyValueBody(root);
		}
		else
		{
			YamlBody(root);
		}
		B.End();
		return Finish();
	}

private:
	// ---- v2, v3 and the v4 body ----

	void YamlBody (HDataNode Root)
	{
		for (uint32 i = 0u; i < Root.GetCount() && !bFailed; ++i)
		{
			const reflect::SDataChild child = Root.GetChild(i);
			if (child.Key == "version" || Contains(DroppedKeys, child.Key))
			{
				continue;
			}
			if (child.Key == "name")
			{
				Read.Name =
					child.Value.IsScalar() && !child.Value.IsNull() ? FString(child.Value.GetText()) : FString();
				continue;
			}
			if (child.Key == "blend")
			{
				Read.bBlendEnabled = Read.bBlendEnabled || SpellsTrue(child.Value.FindChild("enable"));
				continue;
			}
			if (IsLegacyNull(child.Value))
			{
				continue;   // decides nothing
			}
			if (Read.Version == LastLegacyVersion && (child.Key == "$type" || child.Key == "$version"))
			{
				BodyHeaderKey(child);
				continue;
			}
			if (child.Key == RootTextureKey)
			{
				Texture(child, child.Key);
				continue;
			}
			if (child.Value.IsMap())
			{
				Group(child);
				continue;
			}
			B.Key(child.Key, child.KeyLine, child.KeyColumn);
			B.Subtree(child.Value);
		}
	}

	// The v4 body's own `$type` or `$version` (a legacy header followed by EmitDocument's output starts so): the one the
	// conversion writes is taken; another type or version is no material body under this header.
	void BodyHeaderKey (const reflect::SDataChild& Entry)
	{
		const HDataNode value = Entry.Value;
		const FStringView text = value.IsScalar() && !value.IsNull() ? value.GetText() : FStringView("(no text)");
		if (Entry.Key == "$type")
		{
			if (!value.IsScalar() || value.IsNull() || text != MaterialTypeName)
			{
				Fail(
					FString::Format(
						"the body's $type is '{}': a legacy material header holds a {} body", text,
						FStringView(MaterialTypeName)),
					value, Entry.Key);
			}
			return;
		}
		if (!value.IsScalar() || value.IsNull() || text.ToInt32() != std::optional<int32>(LastLegacyVersion))
		{
			Fail(
				FString::Format(
					"the body's $version is '{}': the legacy header says {}", text, FStringView(MaterialVersionText)),
				value, Entry.Key);
		}
	}

	// A root map - a group (albedo, emissive, normal, occlusion, alpha, specular) or an unknown key's: its colour, texture and
	// alpha mode converted, a v2 or v3 null left out (IsLegacyNull), the rest as is.
	void Group (const reflect::SDataChild& Entry)
	{
		const HDataNode map = Entry.Value;
		const SColourGroup* colour = FindColourGroup(Entry.Key);
		const bool bTextures = Contains(TextureGroups, Entry.Key);
		// A group whose every entry writes nothing - a texture left out of the tree (Analyze's form), a v2 or v3 null - is
		// left out with them: the tree says only what it decides. An empty map stays, as written.
		bool bEmits = map.GetCount() == 0u;
		for (uint32 i = 0u; i < map.GetCount() && !bEmits; ++i)
		{
			bEmits = !IsLegacyNull(map.GetValue(i))
				&& !(bTextures && map.GetKey(i) == "texture" && IsLeftOut(map.GetValue(i)));
		}
		if (!bEmits)
		{
			for (uint32 i = 0u; i < map.GetCount(); ++i)
			{
				if (!IsLegacyNull(map.GetValue(i)))
				{
					Texture(map.GetChild(i), JoinField(Entry.Key, "texture"));   // records the legacy reference
				}
			}
			return;
		}
		B.Key(Entry.Key, Entry.KeyLine, Entry.KeyColumn);
		B.BeginMap(map.GetLine(), map.GetColumn(), map.GetCollectionStyle());
		for (uint32 i = 0u; i < map.GetCount() && !bFailed; ++i)
		{
			const reflect::SDataChild child = map.GetChild(i);
			if (IsLegacyNull(child.Value))
			{
				continue;   // decides nothing
			}
			if (colour != nullptr && child.Key == "color")
			{
				Colour(child, *colour);
			}
			else if (bTextures && child.Key == "texture")
			{
				Texture(child, JoinField(Entry.Key, child.Key));
			}
			else if (Entry.Key == "alpha" && child.Key == "mode" && child.Value.IsScalar() && !child.Value.IsNull())
			{
				// The runtime parses the word ignoring case; frt.AlphaMode's names are lowercase.
				FString word;
				for (const char ch : child.Value.GetText())
				{
					word += ascii::ToLower(ch);
				}
				B.Key(child.Key, child.KeyLine, child.KeyColumn);
				B.Scalar(word.View(), EScalarStyle::Plain, child.Value.GetLine(), child.Value.GetColumn());
			}
			else
			{
				B.Key(child.Key, child.KeyLine, child.KeyColumn);
				B.Subtree(child.Value);
			}
		}
		B.End();
	}

	// `color`: a `{ r, g, b, a }` map becomes `[r, g, b, a]`, each component's text as written and a missing one the field's C++
	// default component; the v4 body's sequence (and its null tombstone) stays as written.
	void Colour (const reflect::SDataChild& Entry, const SColourGroup& Group)
	{
		const FString field = JoinField(Group.Group, Entry.Key);
		const HDataNode value = Entry.Value;
		if (Read.Version == LastLegacyVersion && (value.IsSequence() || value.IsNull()))
		{
			B.Key(Entry.Key, Entry.KeyLine, Entry.KeyColumn);
			B.Subtree(value);
			return;
		}
		if (!value.IsMap())
		{
			Fail(FString::Format("{} is no colour: a map of r, g, b and a", field), value, field.View());
			return;
		}
		HDataNode components[4];
		for (uint32 i = 0u; i < value.GetCount(); ++i)
		{
			const reflect::SDataChild component = value.GetChild(i);
			uint32 index = 0u;
			while (index < 4u && component.Key != ColourKeys[index])
			{
				++index;
			}
			if (index == 4u)
			{
				Fail(
					FString::Format("{} is no colour: '{}' is none of r, g, b and a", field, component.Key),
					component.Value, field.View());
				return;
			}
			if (IsLegacyNull(component.Value))
			{
				continue;   // the runtime's read left the component alone: a missing one, completed and listed
			}
			if (!component.Value.IsScalar() || component.Value.IsNull() || !component.Value.AsDouble().has_value())
			{
				Fail(
					FString::Format("{} is no colour: its {} is no number", field, component.Key), component.Value,
					field.View());
				return;
			}
			components[index] = component.Value;
		}
		B.Key(Entry.Key, Entry.KeyLine, Entry.KeyColumn);
		B.BeginSequence(value.GetLine(), value.GetColumn(), ECollectionStyle::Flow);
		bool bCompleted = false;
		for (uint32 index = 0u; index < 4u; ++index)
		{
			if (components[index].IsValid())
			{
				B.Scalar(
					components[index].GetText(), EScalarStyle::Plain, components[index].GetLine(),
					components[index].GetColumn());
			}
			else
			{
				FString text;
				AppendCanonicalNumber(text, Group.Default[index]);
				B.Scalar(text.View(), EScalarStyle::Plain, 0u, 0u);
				bCompleted = true;
			}
		}
		B.End();
		if (bCompleted)
		{
			Read.CompletedColours.push_back(field);
		}
	}

	// v2 and v3 only: a null as yaml-cpp reads one (ParseYaml's Null node, and the `Null` and `NULL` it keeps as text), which
	// the legacy runtime's CYamlReadArchive skipped - a null scalar, group or colour component left its field at the
	// caller's value - so it decides nothing and its key is left out of the v4 tree, where a null decides its leaves
	// (§6.5). `""` is a string (an empty texture, decision 15's present null). The v4 body's null is §6.5's and stays as
	// written.
	[[nodiscard]] bool IsLegacyNull (HDataNode Value) const noexcept
	{
		if (Read.Version != 2 && Read.Version != 3)
		{
			return false;
		}
		return Value.IsNull()
			|| (Value.IsScalar() && Value.GetScalarStyle() == EScalarStyle::Plain
				&& (Value.GetText() == "Null" || Value.GetText() == "NULL"));
	}

	// ---- Textures ----

	// Analyze's form leaves a non-empty texture path out of the tree (it becomes the importer's Build | Path edge).
	[[nodiscard]] bool IsLeftOut (HDataNode Value) const noexcept
	{
		return Resolver == nullptr && Value.IsScalar() && !Value.IsNull() && !Value.GetText().IsEmpty();
	}

	// A texture value at Entry (FieldPath its v4 field): `""` or the v4 body's null a present null (a v2 or v3 null never gets
	// here: its key is left out); a path through the resolver; the v4 body's reference map as written.
	void Texture (const reflect::SDataChild& Entry, FStringView FieldPath)
	{
		const HDataNode value = Entry.Value;
		if (value.IsNull() || (value.IsScalar() && value.GetText().IsEmpty()))
		{
			B.Key(Entry.Key, Entry.KeyLine, Entry.KeyColumn);
			B.Null(value.GetLine(), value.GetColumn());
			return;
		}
		if (value.IsMap() && Read.Version == LastLegacyVersion)
		{
			B.Key(Entry.Key, Entry.KeyLine, Entry.KeyColumn);
			B.Subtree(value);
			return;
		}
		if (!value.IsScalar())
		{
			Fail(FString::Format("{} is no texture path: a texture is a string", FieldPath), value, FieldPath);
			return;
		}
		TexturePath(Entry.Key, Entry.KeyLine, Entry.KeyColumn, value, value.GetText(), FieldPath);
	}

	// A texture path Text at Value's position, written under Key.
	void TexturePath (
		FStringView Key,
		uint32 KeyLine,
		uint32 KeyColumn,
		HDataNode Value,
		FStringView Text,
		FStringView FieldPath)
	{
		SLegacyTextureRef reference;
		reference.FieldPath = FString(FieldPath);
		reference.Text = FString(Text);
		reference.Line = Value.GetLine();
		reference.Column = Value.GetColumn();
		const std::optional<FString> target = importers::ResolveRelativeReference(MountPath, Text);
		if (target.has_value())
		{
			reference.MountPath = *target;
		}
		if (Resolver == nullptr)
		{
			Read.LegacyRefs.push_back(std::move(reference));   // left out of the tree
			return;
		}
		B.Key(Key, KeyLine, KeyColumn);
		const std::optional<SGuid> guid = target.has_value() ? (*Resolver)(target->View()) : std::nullopt;
		if (guid.has_value() && guid->IsValid())
		{
			// `{ $asset, path }`; a mount path that is no well-formed hint (the writer would refuse it) leaves the hint out.
			const FStringView hint = IsWellFormedMountPath(target->View()) ? target->View() : FStringView();
			(void)reflect::WriteAssetRefNode(B, SArchiveRef::MakeAsset(*guid, hint));
			return;
		}
		// Nothing there: a present null, which renders the factors alone as the runtime's missing file does, and the legacy
		// reference (the builder's Build:Path input keeps it, so creating the file rebuilds the material).
		B.Null(Value.GetLine(), Value.GetColumn());
		Read.LegacyRefs.push_back(std::move(reference));
	}

	// ---- v1 ----

	void KeyValueBody (HDataNode Root)
	{
		const HDataNode name = Root.FindChild("name");
		Read.Name = name.IsScalar() ? FString(name.GetText()) : FString();
		Read.bBlendEnabled = Root.FindChild("alpha_blend").IsScalar()
			&& text::StripTrailingComment(Root.FindChild("alpha_blend").GetText()).TryParseBool()
				== std::optional<bool>(true);

		const HDataNode albedoColour = Root.FindChild("color");
		const HDataNode texture = Root.FindChild("base_color_texture");
		const bool bTextureLeftOut = texture.IsValid() && IsLeftOut(texture);
		if (albedoColour.IsValid() || (texture.IsValid() && !bTextureLeftOut))
		{
			B.Key("albedo", 0u, 0u);
			B.BeginMap(0u, 0u);
			KeyValueColour(albedoColour, "color", ColourGroups[0]);
			if (texture.IsValid() && !bFailed)
			{
				KeyValueTexture(texture);
			}
			B.End();
		}
		else if (bTextureLeftOut)
		{
			KeyValueTexture(texture);   // records the legacy reference
		}
		KeyValueFloat(Root.FindChild("metallic"), "metallic");
		KeyValueFloat(Root.FindChild("roughness"), "roughness");
		const HDataNode emissiveColour = Root.FindChild("emissive");
		const HDataNode intensity = Root.FindChild("emissive_intensity");
		if ((emissiveColour.IsValid() || HasFloat(intensity)) && !bFailed)
		{
			B.Key("emissive", 0u, 0u);
			B.BeginMap(0u, 0u);
			KeyValueColour(emissiveColour, "color", ColourGroups[1]);
			KeyValueFloat(intensity, "intensity");
			B.End();
		}
	}

	[[nodiscard]] static std::optional<float> ParseKeyValueFloat (HDataNode Node) noexcept
	{
		return Node.IsScalar() ? text::StripTrailingComment(Node.GetText()).ToFloat() : std::nullopt;
	}

	[[nodiscard]] static bool HasFloat (HDataNode Node) noexcept { return ParseKeyValueFloat(Node).has_value(); }

	// A v1 number as the runtime parses it (ParseLegacyFloat: comment stripped, strict); one that is no number is left out.
	void KeyValueFloat (HDataNode Node, FStringView Key)
	{
		const std::optional<float> value = ParseKeyValueFloat(Node);
		if (!value.has_value() || bFailed)
		{
			return;
		}
		FString text;
		AppendCanonicalNumber(text, *value);
		B.Key(Key, Node.GetLine(), 0u);
		B.Scalar(text.View(), EScalarStyle::Plain, Node.GetLine(), Node.GetColumn());
	}

	void KeyValueColour (HDataNode Node, FStringView Key, const SColourGroup& Group)
	{
		if (!Node.IsValid() || bFailed)
		{
			return;
		}
		const FString field = JoinField(Group.Group, "color");
		SColor colour(Group.Default[0], Group.Default[1], Group.Default[2], Group.Default[3]);
		if (!Node.IsScalar() || !colour.FillFromString(text::StripTrailingComment(Node.GetText())))
		{
			Fail(
				FString::Format("{} is no colour: '#RRGGBB', '#RRGGBBAA', '#RGB' or 'RGBA(r, g, b, a)'", field), Node,
				field.View());
			return;
		}
		B.Key(Key, Node.GetLine(), 0u);
		B.BeginSequence(Node.GetLine(), Node.GetColumn(), ECollectionStyle::Flow);
		for (const float channel : { colour.R, colour.G, colour.B, colour.A })
		{
			FString text;
			AppendCanonicalNumber(text, channel);
			B.Scalar(text.View(), EScalarStyle::Plain, Node.GetLine(), Node.GetColumn());
		}
		B.End();
	}

	void KeyValueTexture (HDataNode Node)
	{
		constexpr FStringLiteral field = "albedo.texture";
		if (!Node.IsScalar() || Node.GetText().IsEmpty())
		{
			B.Key("texture", Node.GetLine(), 0u);
			B.Null(Node.GetLine(), Node.GetColumn());
			return;
		}
		TexturePath("texture", Node.GetLine(), 0u, Node, Node.GetText(), field);
	}

	// ---- The result ----

	void Fail (FString Message, HDataNode Node, FStringView FieldPath)
	{
		if (bFailed)
		{
			return;
		}
		bFailed = true;
		SDiagnostic error;
		error.Severity = ESeverity::Error;
		error.Subject = FString(MountPath);
		error.Line = Node.GetLine();
		error.Column = Node.GetColumn();
		error.FieldPath = FString(FieldPath);
		error.Message = std::move(Message);
		Read.Error = std::move(error);
	}

	SLegacyMaterialRead Finish ()
	{
		if (!bFailed)
		{
			SDiagnostic error;
			if (!B.Finish(Read.Tree, &error))
			{
				// Only a source the builder refuses gets here (a v2 or v3 body's `$type` or `$version` key beside the ones it
				// writes; the v4 body's are BodyHeaderKey's).
				Fail(FString::Format("the material cannot be converted: {}", error.Message), HDataNode(), {});
				Read.Error->Line = error.Line;
				Read.Error->Column = error.Column;
			}
		}
		if (bFailed)
		{
			Read.Tree = CDataTree();
		}
		return std::move(Read);
	}

	FStringView MountPath;
	const FResolver* Resolver = nullptr;
	CDataTreeBuilder B;
	SLegacyMaterialRead Read;
	bool bFailed = false;
};


// The v1 keys whose values the runtime takes as written (names and paths: a " #" in them is theirs); every other value
// is read with its trailing comment stripped (text::StripTrailingComment).
constexpr FStringLiteral KeyValueTextKeys[] = { "name", "vertex_shader", "pixel_shader", "base_color_texture" };

bool HasKeyValueComments (FStringView Text) noexcept
{
	for (const FStringView line : Text.Lines())
	{
		const FStringView trimmed = line.TrimStartAndEnd();
		if (trimmed.StartsWith('#') || trimmed.StartsWith("//"))
		{
			return true;
		}
		FStringView key;
		FStringView value;
		if (text::TryParseKeyValue(line, &key, &value) && !Contains(KeyValueTextKeys, key)
			&& (value.Contains(" #") || value.Contains("\t#")))
		{
			return true;
		}
	}
	return false;
}

[[nodiscard]] bool IsBlankOrEnd (FStringView Text, uint32 Index) noexcept
{
	return Index >= Text.Len() || Text[Index] == ' ' || Text[Index] == '\t' || Text[Index] == '\r'
		|| Text[Index] == '\n';
}

/**
 * YAML's rule: a '#' at a line's start or after a space or tab, outside a quoted scalar. A quote opens a scalar only where
 * YAML lets one start, so a quote anywhere else is text (`name: it's`, `name: Wall, 'old`, `name: a - 'b`):
 * - where a value starts: a line's first character, after a mapping's `: ` (or a `:` that ends the line), and after a block
 *   sequence's `- ` or a complex key's `? ` that come first on their line (or after another such indicator: `- - a`);
 * - inside a flow collection (`[...]`, `{...}`, which may span lines), also after `[`, `{`, `,` and a flow key's `? `.
 *   Outside one, `,`, `[`, `{`, `]` and `}` within a plain scalar are its text: a flow collection opens only where a value
 *   starts, and a line break inside one starts nothing;
 * - never on a line that continues the plain scalar a line ended with, or is the body of its block scalar (`|`, `>`): one
 *   more indented than that value's parent, taken as the key's column for a key's value, the last `- ` / `? `'s for a
 *   sequence entry, and for a value alone on its line the key's or last indicator's column on the line of nodes before
 *   it that ended at a value start (`key:`, a lone `-`; blank lines between them), or with no such parent one less than
 *   the value's own indentation. Only a comment counts on such a text line. In valid YAML no other line follows a value
 *   that indented, so a text line can only find a comment that is not one (a ` #` in a block scalar's body: the file is
 *   refused), never miss one.
 */
bool HasYamlComments (FStringView Text) noexcept
{
	enum class EState : uint8
	{
		Plain,
		Single,
		Double
	};
	EState state = EState::Plain;
	uint32 flowDepth = 0u;     // the flow collections open here
	bool bValueStart = true;   // the next non-blank character starts a scalar
	bool bIndicator = true;    // this line holds only its indentation and `- ` / `? ` indicators so far
	bool bEntry = false;       // this line has such an indicator
	bool bKeyed = false;       // this line has a mapping's `: ` outside flow collections
	bool bTextLines = false;   // the lines more indented than textIndent are text
	uint32 textIndent = 0u;
	uint32 lineStart = 0u;
	uint32 lineIndent = 0u;        // this line's leading spaces
	uint32 nodeColumn = 0u;        // where this line's node starts, past its indicators (a keyed line: its key)
	uint32 indicatorColumn = 0u;   // this line's last `- ` / `? ` indicator
	constexpr uint32 NoParent = ~0u;
	uint32 pendingParent = NoParent;   // the key's or indicator's column a line of nodes ended at a value start with
	char previous = '\n';
	for (uint32 i = 0u; i < Text.Len(); ++i)
	{
		// A line that starts outside quotes and flow collections: a text line, or a line of nodes.
		if (state == EState::Plain && flowDepth == 0u && (i == 0u || Text[i - 1u] == '\n'))
		{
			lineStart = i;
			uint32 indent = 0u;
			while (i + indent < Text.Len() && Text[i + indent] == ' ')
			{
				++indent;
			}
			uint32 first = i + indent;
			while (first < Text.Len() && (Text[first] == ' ' || Text[first] == '\t' || Text[first] == '\r'))
			{
				++first;
			}
			const bool bBlankLine = first >= Text.Len() || Text[first] == '\n';
			if (bTextLines && (bBlankLine || indent > textIndent))
			{
				for (; i < Text.Len() && Text[i] != '\n'; ++i)
				{
					if (Text[i] == '#' && (i == lineStart || Text[i - 1u] == ' ' || Text[i - 1u] == '\t'))
					{
						return true;
					}
				}
				previous = '\n';
				continue;   // the loop steps past the line break
			}
			bTextLines = false;
			lineIndent = indent;
			nodeColumn = indent;
			bValueStart = true;
			bIndicator = true;
			bEntry = false;
			bKeyed = false;
		}

		const char ch = Text[i];
		switch (state)
		{
			case EState::Single:
				if (ch == '\'')
				{
					if (i + 1u < Text.Len() && Text[i + 1u] == '\'')
					{
						++i;   // '' is a quote inside the scalar
					}
					else
					{
						state = EState::Plain;
					}
				}
				break;
			case EState::Double:
				if (ch == '\\')
				{
					++i;   // an escape: the next character is the scalar's
				}
				else if (ch == '"')
				{
					state = EState::Plain;
				}
				break;
			case EState::Plain:
			{
				const bool bWasIndicator = bIndicator;
				if (ch == '\n')
				{
					// A line that ended with a value (not with `:` or an indicator, whose node follows) makes the lines more
					// indented than that value's parent text. A line that ends at a value start with a key or an indicator is
					// the parent of a value alone on the next line of nodes (a blank line keeps it); a value alone with no such
					// parent less indented takes one less than its own indentation, and at column 0 (a directive, `---`) none.
					// Inside a flow collection a line break is a blank.
					if (flowDepth == 0u && !bValueStart)
					{
						if (bKeyed || bEntry || lineIndent > 0u)
						{
							bTextLines = true;
							textIndent = bKeyed ? nodeColumn
								: bEntry ? indicatorColumn
								: pendingParent != NoParent && pendingParent < lineIndent ? pendingParent
								: lineIndent - 1u;
						}
						pendingParent = NoParent;
					}
					else if (flowDepth == 0u && (bKeyed || bEntry))
					{
						pendingParent = bKeyed ? nodeColumn : indicatorColumn;
					}
				}
				else if (ch == '#' && (previous == ' ' || previous == '\t' || previous == '\n' || previous == '\r'))
				{
					return true;
				}
				else if (ch == ' ' || ch == '\t' || ch == '\r')
				{
					// blanks keep bValueStart as it is
				}
				else if (bValueStart && (ch == '\'' || ch == '"'))
				{
					state = ch == '\'' ? EState::Single : EState::Double;
					bValueStart = false;
					bIndicator = false;
				}
				else if ((ch == '[' || ch == '{') && (bValueStart || flowDepth > 0u))
				{
					++flowDepth;
					bValueStart = true;
					bIndicator = false;
				}
				else if ((ch == ']' || ch == '}') && flowDepth > 0u)
				{
					--flowDepth;
					bValueStart = false;
				}
				else if (ch == ',' && flowDepth > 0u)
				{
					bValueStart = true;
				}
				else if ((ch == '-' || ch == '?') && IsBlankOrEnd(Text, i + 1u)
					&& (flowDepth == 0u ? bIndicator : ch == '?' && bValueStart))
				{
					bValueStart = true;   // bIndicator stays: `- - a`, `- ? a`
					if (flowDepth == 0u)
					{
						bEntry = true;
						indicatorColumn = i - lineStart;
					}
				}
				else if (ch == ':' && IsBlankOrEnd(Text, i + 1u))
				{
					bValueStart = true;
					bIndicator = false;
					bKeyed = bKeyed || flowDepth == 0u;
				}
				else
				{
					bValueStart = false;
					bIndicator = false;
				}
				if (bWasIndicator && !bIndicator)
				{
					nodeColumn = i - lineStart;
				}
				break;
			}
		}
		previous = state == EState::Plain ? ch : 'x';
	}
	return false;
}
}


SLegacyMaterialRead ConvertLegacyMaterialTree (const reflect::CDataTree& Legacy, FStringView MaterialMountPath)
{
	return CConverter(MaterialMountPath, nullptr).Run(Legacy);
}

SLegacyMaterialRead ConvertLegacyMaterialTree (
	const reflect::CDataTree& Legacy,
	FStringView MaterialMountPath,
	TFunctionRef<std::optional<SGuid>(FStringView MountPath)> Resolver)
{
	return CConverter(MaterialMountPath, &Resolver).Run(Legacy);
}

bool HasLegacyMaterialComments (FStringView Text) noexcept
{
	// The first key decides the format, as for the runtime's readers (text::GetTextAssetVersionFromText).
	return text::GetTextAssetVersionFromText(Text) == 1 ? HasKeyValueComments(Text) : HasYamlComments(Text);
}
}
