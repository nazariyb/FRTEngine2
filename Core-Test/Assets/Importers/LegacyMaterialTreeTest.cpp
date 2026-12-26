// The one legacy material reader (Assets/Pipeline/Importers/LegacyMaterialTree.h; AssetManager-Design §14.1, §14.8; M7
// decisions 15 and 16, piece L7). Invariant: every legacy form - v1 key:value trees, v2 and v3 YAML, the v4 body under a
// legacy header - becomes the v4 frt.Material tree the canonical writer turns into exactly the `.frt` the migrations will
// commit: `$type` and `$version: 4` first, `version`, `name` (returned), `shaders`, `depth`, `cull` and `blend` gone
// (bBlendEnabled when `blend.enable` or v1's `alpha_blend` was true), colour maps as `[r, g, b, a]` with a missing
// component the field's C++ default component (listed), alpha-mode words lower-cased, `""` a present null (a v2 or v3
// null left out: the runtime's reader skipped it and kept the caller's value), a texture path
// resolved against the material's folder and turned into `{ $asset, path }` by the resolver - a present null plus a legacy
// reference when it finds nothing, a legacy reference left out of the tree without a resolver, and a machine path never
// given to it. Scalars keep their source text (floats parse once, by the reflected reader). An unknown version, a
// malformed colour, a texture that is no string, and a v4 body's own `$type` or `$version` naming another type or version
// (frt.Material and 4 are taken) are refused with the field at fault. The comment scan finds a `#`
// comment and nothing in a quoted scalar or a v1 path, and a quote opens a scalar only where YAML lets one start (so a
// quote that is a plain scalar's text never hides a later comment). The six representative materials are BASE's committed bytes, as
// literals, so the test survives the content migrations.
#include <gtest/gtest.h>

#include <bit>
#include <optional>
#include <vector>

#include "Assets/AssetId.h"
#include "Assets/Pipeline/Importers/LegacyMaterialTree.h"
#include "Diagnostics/Diagnostics.h"
#include "Graphics/Render/MaterialData.h"
#include "Graphics/SColor.h"
#include "Reflect/DataTree.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/DocumentIO.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;


namespace
{
using reflect::CDataTree;
using reflect::HDataNode;

// BASE's bytes (0b338aa) of six committed materials, the mount path each lives at, and the textures they name.
constexpr FStringLiteral DuckPath = "/Project/Models/Duck/Duck_mat0.frtmat.yml";
constexpr FStringLiteral DuckBytes =
	"version: 2\n"
	"name: blinn3-fx\n"
	"\n"
	"shaders:\n"
	"  vertex: VertexShader\n"
	"  pixel: PixelShader\n"
	"\n"
	"albedo:\n"
	"  texture: DuckCM.png\n"
	"\n"
	"roughness: 0.9\n";

constexpr FStringLiteral FloorPath = "/Project/Materials/Floor.frtmat.yml";
constexpr FStringLiteral FloorBytes =
	"version: 2\n"
	"name: Floor\n"
	"\n"
	"albedo:\n"
	"  color: { r: 0.55, g: 0.55, b: 0.55, a: 1 }\n";

constexpr FStringLiteral LightPath = "/Project/Materials/Light.frtmat.yml";
constexpr FStringLiteral LightBytes =
	"version: 2\n"
	"name: Light\n"
	"\n"
	"emissive:\n"
	"  color: { r: 1.0, g: 0.85, b: 0.6 }\n"
	"  intensity: 40\n";

constexpr FStringLiteral LightMat0Path = "/Project/Light/light_mat0.frtmat.yml";
constexpr FStringLiteral LightMat0Bytes =
	"version: 2\n"
	"name: light_mat0\n"
	"\n"
	"emissive:\n"
	"  color: { r: 0.75, g: 0.3, b: 0.1 }\n"
	"  intensity: 50\n";

constexpr FStringLiteral CubePath = "/Project/Models/Cube/cube_mat0.frtmat.yml";
constexpr FStringLiteral CubeBytes =
	"version: 2\n"
	"name: defaultMat\n"
	"\n"
	"shaders:\n"
	"  vertex: VertexShader\n"
	"  pixel: PixelShader\n"
	"\n"
	"albedo:\n"
	"  color: { r: 0.8, g: 0.8, b: 0.8, a: 1 }\n"
	"  texture: Cube_BaseColor.png\n"
	"\n"
	"roughness: 0.1\n"
	"cull: front\n";

constexpr FStringLiteral SponzaPath = "/Project/Models/Sponza/Sponza_mat12.frtmat.yml";
constexpr FStringLiteral SponzaBytes =
	"version: 3\n"
	"name: Sponza_mat12\n"
	"shaders:\n"
	"  vertex: VertexShader\n"
	"  pixel: PixelShader\n"
	"albedo:\n"
	"  color: {r: 0.588, g: 0.588, b: 0.588, a: 1}\n"
	"  texture: white.png\n"
	"metallic: 0\n"
	"roughness: 1\n"
	"emissive:\n"
	"  color: {r: 0, g: 0, b: 0, a: 1}\n"
	"  intensity: 0\n"
	"  texture: \"\"\n"
	"metallicRoughnessTexture: \"\"\n"
	"normal:\n"
	"  texture: \"\"\n"
	"  scale: 1\n"
	"occlusion:\n"
	"  texture: \"\"\n"
	"  strength: 1\n"
	"alpha:\n"
	"  mode: opaque\n"
	"  cutoff: 0.5\n"
	"doubleSided: false\n"
	"specular:\n"
	"  factor: 1\n"
	"  ior: 1.5\n"
	"  transmission: 0\n"
	"depth:\n"
	"  enable: true\n"
	"  write: true\n"
	"  func: less\n"
	"cull: none\n"
	"blend:\n"
	"  enable: false\n";


// The committed textures' GUIDs (their metas at BASE), so each expected text is the `.frt` the migrations will write.
struct STexture
{
	FStringLiteral MountPath;
	FStringLiteral Guid;
};


constexpr STexture Textures[] = {
	{ "/Project/Models/Duck/DuckCM.png", "66d6cc786ffc48999852aeab007e9eee" },
	{ "/Project/Models/Cube/Cube_BaseColor.png", "8bacbb9bdb4f4d09a3284600b93ec76e" },
	{ "/Project/Models/Sponza/white.png", "52f940e0afd449159adf4ab26c3ee619" },
	{ "/Project/Матеріали/Камінь.png", "0a1b2c3d4e5f40718293a4b5c6d7e8f9" },
};


// The registry's path index, as the migrations resolve: the committed textures; every other path names nothing.
struct SResolver
{
	mutable uint32 Calls = 0u;

	std::optional<SGuid> operator() (FStringView MountPath) const
	{
		++Calls;
		for (const STexture& texture : Textures)
		{
			if (MountPath == texture.MountPath)
			{
				return SGuid::Parse(texture.Guid);
			}
		}
		return std::nullopt;
	}
};


CDataTree ParseLegacy (FStringView Text)
{
	CDataTree tree;
	SDiagnostic error;
	EXPECT_TRUE(reflect::ParseYaml(Text, tree, &error)) << error.Message.CStr();
	return tree;
}

// A v1 file's tree as importers::ReadKeyValueTree makes it (a flat map; values trimmed, quotes removed, comments kept).
CDataTree KeyValueTree (std::initializer_list<std::pair<FStringView, FStringView>> Entries)
{
	reflect::CDataTreeBuilder builder;
	builder.BeginMap(1u, 1u);
	uint32 line = 1u;
	for (const auto& [key, value] : Entries)
	{
		builder.Key(key, line, 1u);
		builder.Scalar(value, reflect::EScalarStyle::Plain, line, key.Len() + 4u);
		++line;
	}
	builder.End();
	CDataTree tree;
	EXPECT_TRUE(builder.Finish(tree));
	return tree;
}

SLegacyMaterialRead ConvertResolved (const CDataTree& Legacy, FStringView MountPath, const SResolver& Resolver)
{
	return ConvertLegacyMaterialTree(Legacy, MountPath, [&] (FStringView Path) { return Resolver(Path); });
}

// The canonical `.frt` text of a conversion (the one document writer, as the migrations write it).
FString Emit (const SLegacyMaterialRead& Read)
{
	EXPECT_FALSE(Read.Error.has_value()) << (Read.Error.has_value() ? Read.Error->Message.CStr() : "");
	FString out;
	SDiagnostic error;
	EXPECT_TRUE(reflect::EmitDocument(Read.Tree, reflect::core_types::Get().Material, out, &error))
		<< error.Message.CStr();
	return out;
}

FString ConvertAndEmit (FStringView Bytes, FStringView MountPath)
{
	const SResolver resolver;
	return Emit(ConvertResolved(ParseLegacy(Bytes), MountPath, resolver));
}

void ExpectRefused (const SLegacyMaterialRead& Read, FStringView FieldPath, FStringView MessagePart)
{
	ASSERT_TRUE(Read.Error.has_value()) << FString(FieldPath).CStr();
	EXPECT_EQ(Read.Error->Severity, ESeverity::Error);
	EXPECT_EQ(Read.Error->FieldPath, FieldPath);
	EXPECT_TRUE(Read.Error->Message.View().Contains(MessagePart)) << Read.Error->Message.CStr();
	EXPECT_TRUE(Read.Tree.IsEmpty());
}

float ChannelOf (const CDataTree& Tree, FStringView Path) noexcept
{
	return static_cast<float>(Tree.Find(Path).AsDouble().value_or(-1.0));
}
}


TEST(LegacyMaterialTreeTest, TheSixRepresentativeMaterialsConvertToTheFrtTheMigrationsWillWrite)
{
	EXPECT_EQ(
		ConvertAndEmit(DuckBytes, DuckPath),
		"$type: frt.Material\n"
		"$version: 4\n"
		"albedo:\n"
		"  texture: { $asset: 66d6cc786ffc48999852aeab007e9eee, path: /Project/Models/Duck/DuckCM.png }\n"
		"roughness: 0.9\n");
	EXPECT_EQ(
		ConvertAndEmit(FloorBytes, FloorPath),
		"$type: frt.Material\n"
		"$version: 4\n"
		"albedo:\n"
		"  color: [ 0.55, 0.55, 0.55, 1 ]\n");
	EXPECT_EQ(
		ConvertAndEmit(LightBytes, LightPath),
		"$type: frt.Material\n"
		"$version: 4\n"
		"emissive:\n"
		"  color: [ 1, 0.85, 0.6, 1 ]\n"
		"  intensity: 40\n");
	EXPECT_EQ(
		ConvertAndEmit(LightMat0Bytes, LightMat0Path),
		"$type: frt.Material\n"
		"$version: 4\n"
		"emissive:\n"
		"  color: [ 0.75, 0.3, 0.1, 1 ]\n"
		"  intensity: 50\n");
	EXPECT_EQ(
		ConvertAndEmit(CubeBytes, CubePath),
		"$type: frt.Material\n"
		"$version: 4\n"
		"albedo:\n"
		"  color: [ 0.8, 0.8, 0.8, 1 ]\n"
		"  texture: { $asset: 8bacbb9bdb4f4d09a3284600b93ec76e, path: /Project/Models/Cube/Cube_BaseColor.png }\n"
		"roughness: 0.1\n");
	EXPECT_EQ(
		ConvertAndEmit(SponzaBytes, SponzaPath),
		"$type: frt.Material\n"
		"$version: 4\n"
		"albedo:\n"
		"  color: [ 0.588, 0.588, 0.588, 1 ]\n"
		"  texture: { $asset: 52f940e0afd449159adf4ab26c3ee619, path: /Project/Models/Sponza/white.png }\n"
		"metallic: 0\n"
		"roughness: 1\n"
		"emissive:\n"
		"  color: [ 0, 0, 0, 1 ]\n"
		"  intensity: 0\n"
		"  texture: null\n"
		"metallicRoughnessTexture: null\n"
		"normal:\n"
		"  texture: null\n"
		"  scale: 1\n"
		"occlusion:\n"
		"  texture: null\n"
		"  strength: 1\n"
		"alpha:\n"
		"  mode: opaque\n"
		"  cutoff: 0.5\n"
		"doubleSided: false\n"
		"specular:\n"
		"  factor: 1\n"
		"  ior: 1.5\n"
		"  transmission: 0\n");
}

TEST(LegacyMaterialTreeTest, TheReadReturnsTheNameAndVersionAndKeepsEachScalarsSourceText)
{
	const SResolver resolver;
	const SLegacyMaterialRead duck = ConvertResolved(ParseLegacy(DuckBytes), DuckPath, resolver);
	EXPECT_EQ(duck.Name, "blinn3-fx");
	EXPECT_EQ(duck.Version, 2);
	EXPECT_TRUE(duck.LegacyRefs.empty()) << "every path resolved";
	EXPECT_TRUE(duck.CompletedColours.empty());
	EXPECT_FALSE(duck.bBlendEnabled);
	EXPECT_FALSE(duck.bHasComments) << "the tree keeps no comments: HasLegacyMaterialComments of the bytes sets it";
	EXPECT_EQ(duck.Tree.GetRoot().GetKey(0u), "$type");
	EXPECT_EQ(duck.Tree.GetRoot().GetKey(1u), "$version");
	EXPECT_FALSE(duck.Tree.GetRoot().FindChild("name").IsValid());
	EXPECT_FALSE(duck.Tree.GetRoot().FindChild("version").IsValid());
	EXPECT_FALSE(duck.Tree.GetRoot().FindChild("shaders").IsValid());
	// Positions are the source's, so a problem with the v4 tree points into the .frtmat.yml.
	EXPECT_EQ(duck.Tree.Find("roughness").GetLine(), 11u);

	// Floats are parsed once, by the reflected reader: the tree holds the file's text ("1.0", not "1").
	const SLegacyMaterialRead light = ConvertResolved(ParseLegacy(LightBytes), LightPath, resolver);
	EXPECT_EQ(light.Tree.Find("emissive.color.0").GetText(), "1.0");
	EXPECT_EQ(light.Tree.Find("emissive.color.1").GetText(), "0.85");
	EXPECT_EQ(light.Name, "Light");

	const SLegacyMaterialRead sponza = ConvertResolved(ParseLegacy(SponzaBytes), SponzaPath, resolver);
	EXPECT_EQ(sponza.Version, 3);
	EXPECT_FALSE(sponza.bBlendEnabled) << "`blend: { enable: false }`";
	for (const FStringView dropped :
		{ FStringView("depth"), FStringView("cull"), FStringView("blend"), FStringView("shaders") })
	{
		EXPECT_FALSE(sponza.Tree.GetRoot().FindChild(dropped).IsValid()) << FString(dropped).CStr();
	}
}

TEST(LegacyMaterialTreeTest, APartialColourTakesTheFieldsDefaultComponentAndIsListed)
{
	const SResolver resolver;
	const SLegacyMaterialRead light = ConvertResolved(ParseLegacy(LightMat0Bytes), LightMat0Path, resolver);
	ASSERT_EQ(light.CompletedColours.size(), 1u);
	EXPECT_EQ(light.CompletedColours[0], "emissive.color");
	EXPECT_EQ(light.Tree.Find("emissive.color.3").GetText(), "1") << "emissive is Black: alpha 1";

	// Albedo is White: a missing r, b and a are 1.
	const SLegacyMaterialRead albedo = ConvertResolved(
		ParseLegacy("version: 3\nalbedo:\n  color: { g: 0.5 }\nemissive:\n  color: { r: 1, b: 1 }\n"),
		"/Project/A.frtmat.yml", resolver);
	EXPECT_EQ(
		Emit(albedo),
		"$type: frt.Material\n"
		"$version: 4\n"
		"albedo:\n"
		"  color: [ 1, 0.5, 1, 1 ]\n"
		"emissive:\n"
		"  color: [ 1, 0, 1, 1 ]\n");
	EXPECT_EQ(albedo.CompletedColours, (std::vector<FString> { FString("albedo.color"), FString("emissive.color") }));

	const SLegacyMaterialRead full = ConvertResolved(ParseLegacy(FloorBytes), FloorPath, resolver);
	EXPECT_TRUE(full.CompletedColours.empty());
}

TEST(LegacyMaterialTreeTest, AnEmptyTexturePathIsAPresentNullThatDecidesItsLeaf)
{
	const SResolver resolver;
	const SLegacyMaterialRead sponza = ConvertResolved(ParseLegacy(SponzaBytes), SponzaPath, resolver);
	ASSERT_FALSE(sponza.Error.has_value());
	for (const FStringView path : {
		FStringView("emissive.texture"), FStringView("metallicRoughnessTexture"), FStringView("normal.texture"),
		FStringView("occlusion.texture")
	})
	{
		EXPECT_TRUE(sponza.Tree.Find(path).IsValid()) << FString(path).CStr();
		EXPECT_TRUE(sponza.Tree.Find(path).IsNull()) << FString(path).CStr();
	}
	EXPECT_TRUE(sponza.LegacyRefs.empty()) << "an empty path is no reference";
	// Sponza's `metallicRoughnessTexture: ""` must override an imported texture (decision 12): its bit is set.
	const uint64 mask = graphics::ComputeMaterialPresentMask(sponza.Tree.GetRoot());
	EXPECT_EQ(mask, graphics::MaterialAllLeavesMask) << "Sponza_mat12 writes every leaf";
	EXPECT_NE(mask & graphics::GetMaterialLeafBit(graphics::EMaterialLeaf::MetallicRoughnessTexture), 0u);

	// The v4 body's null (`texture:`, decision 16's empty texture) is the same present null; without a resolver too. A v2 or
	// v3 null is not: AV2OrV3NullDecidesNothingAndIsLeftOutAsTheRuntimesReaderSkippedIt.
	const SLegacyMaterialRead empty =
		ConvertLegacyMaterialTree(ParseLegacy("version: 4\nnormal:\n  texture:\n"), "/Project/N.frtmat.yml");
	EXPECT_TRUE(empty.Tree.Find("normal.texture").IsNull());
	EXPECT_TRUE(empty.Tree.Find("normal.texture").IsValid());
	EXPECT_TRUE(empty.LegacyRefs.empty());
}

// v2 and v3 were read by the legacy runtime's CYamlReadArchive (deleted in M7), which skipped a null (yaml-cpp's: an
// empty value, `~`, `null`, `Null`, `NULL`): a null texture, scalar, group or colour component left its field at the
// caller's value (SRenderModel's glTF texture, say).
// A present null would override that value (decision 12's mask), so the key is left out; `""` stays the present null and
// the v4 body's null stays as written.
TEST(LegacyMaterialTreeTest, AV2OrV3NullDecidesNothingAndIsLeftOutAsTheRuntimesReaderSkippedIt)
{
	constexpr FStringLiteral NullsPath = "/Project/Нулі/Nulls.frtmat.yml";
	constexpr FStringLiteral NullsBytes =
		"version: 3\n"
		"albedo:\n"
		"  texture:\n"
		"roughness: ~\n"
		"metallic: Null\n"
		"emissive:\n"
		"metallicRoughnessTexture: null\n"
		"normal:\n"
		"  texture: ~\n"
		"  scale: NULL\n"
		"occlusion:\n"
		"  texture: \"\"\n"
		"  strength: ~\n"
		"alpha:\n"
		"  mode: ~\n"
		"  cutoff: 0.3\n"
		"specular:\n"
		"  factor: ~\n"
		"  ior: 1.4\n"
		"doubleSided:\n";
	constexpr FStringLiteral Expected =
		"$type: frt.Material\n"
		"$version: 4\n"
		"occlusion:\n"
		"  texture: null\n"
		"alpha:\n"
		"  cutoff: 0.3\n"
		"specular:\n"
		"  ior: 1.4\n";
	const SResolver resolver;
	const SLegacyMaterialRead read = ConvertResolved(ParseLegacy(NullsBytes), NullsPath, resolver);
	EXPECT_EQ(Emit(read), Expected);
	EXPECT_EQ(resolver.Calls, 0u) << "a null is no path";
	EXPECT_TRUE(read.LegacyRefs.empty());
	EXPECT_TRUE(read.CompletedColours.empty());
	EXPECT_EQ(
		graphics::ComputeMaterialPresentMask(read.Tree.GetRoot()),
		graphics::GetMaterialLeafBit(graphics::EMaterialLeaf::OcclusionTexture)
			| graphics::GetMaterialLeafBit(graphics::EMaterialLeaf::AlphaCutoff)
			| graphics::GetMaterialLeafBit(graphics::EMaterialLeaf::SpecularIor))
		<< "only `\"\"` and the numbers decide their leaves";
	// Analyze's form is the same tree: no texture path to leave out.
	const SLegacyMaterialRead analyze = ConvertLegacyMaterialTree(ParseLegacy(NullsBytes), NullsPath);
	EXPECT_EQ(Emit(analyze), Expected);
	EXPECT_TRUE(analyze.LegacyRefs.empty());

	// A null colour decides nothing either (the runtime ignored it; it is no malformed colour), and a null component is a
	// missing one: the field's C++ default component, listed.
	const SLegacyMaterialRead colour = ConvertResolved(
		ParseLegacy("version: 2\n"
			"albedo:\n"
			"  color: ~\n"
			"emissive:\n"
			"  color: { r: 1, g: ~, b: 0.5 }\n"),
		NullsPath, resolver);
	EXPECT_EQ(
		Emit(colour),
		"$type: frt.Material\n"
		"$version: 4\n"
		"emissive:\n"
		"  color: [ 1, 0, 0.5, 1 ]\n");
	EXPECT_EQ(colour.CompletedColours, (std::vector<FString> { FString("emissive.color") }));

	// The v4 body's null is a present null (§6.5): a scalar decides its leaf, a group all of its leaves.
	const SLegacyMaterialRead body =
		ConvertResolved(ParseLegacy("version: 4\nroughness: ~\nemissive:\n"), NullsPath, resolver);
	ASSERT_FALSE(body.Error.has_value());
	EXPECT_TRUE(body.Tree.Find("roughness").IsValid());
	EXPECT_TRUE(body.Tree.Find("roughness").IsNull());
	EXPECT_TRUE(body.Tree.Find("emissive").IsNull());
	const uint64 mask = graphics::ComputeMaterialPresentMask(body.Tree.GetRoot());
	EXPECT_NE(mask & graphics::GetMaterialLeafBit(graphics::EMaterialLeaf::Roughness), 0u);
	EXPECT_NE(mask & graphics::GetMaterialLeafBit(graphics::EMaterialLeaf::EmissiveTexture), 0u);
}

TEST(LegacyMaterialTreeTest, TheResolversGuidBecomesAnAssetMapAndAPathItCannotFindAPresentNullAndALegacyReference)
{
	const SResolver resolver;
	const CDataTree legacy = ParseLegacy(
		"version: 3\n"
		"albedo:\n"
		"  texture: ../Матеріали/Камінь.png\n"
		"normal:\n"
		"  texture: Missing\\normal.png\n"
		"emissive:\n"
		"  texture: C:/Textures/glow.png\n");
	const SLegacyMaterialRead read = ConvertResolved(legacy, "/Project/Стіни/Wall.frtmat.yml", resolver);
	EXPECT_EQ(
		Emit(read),
		"$type: frt.Material\n"
		"$version: 4\n"
		"albedo:\n"
		"  texture: { $asset: 0a1b2c3d4e5f40718293a4b5c6d7e8f9, path: /Project/Матеріали/Камінь.png }\n"
		"emissive:\n"
		"  texture: null\n"
		"normal:\n"
		"  texture: null\n");   // in descriptor order
	EXPECT_EQ(resolver.Calls, 2u) << "a machine path is never given to the resolver";
	ASSERT_EQ(read.LegacyRefs.size(), 2u) << "only the references not converted";
	EXPECT_EQ(read.LegacyRefs[0].FieldPath, "normal.texture");
	EXPECT_EQ(read.LegacyRefs[0].MountPath, "/Project/Стіни/Missing/normal.png")
		<< "'\\' separates, against the material's folder";
	EXPECT_EQ(read.LegacyRefs[0].Text, "Missing\\normal.png");
	EXPECT_EQ(read.LegacyRefs[0].Line, 5u);
	EXPECT_EQ(read.LegacyRefs[0].Column, 12u);
	EXPECT_EQ(read.LegacyRefs[1].FieldPath, "emissive.texture");
	EXPECT_TRUE(read.LegacyRefs[1].MountPath.IsEmpty()) << "a drive path names no file under a mount";
	EXPECT_EQ(read.LegacyRefs[1].Text, "C:/Textures/glow.png");
	// Each unresolved path still decides its leaf (a present null renders the factors alone, as a missing file did).
	const uint64 mask = graphics::ComputeMaterialPresentMask(read.Tree.GetRoot());
	EXPECT_NE(mask & graphics::GetMaterialLeafBit(graphics::EMaterialLeaf::NormalTexture), 0u);
	EXPECT_NE(mask & graphics::GetMaterialLeafBit(graphics::EMaterialLeaf::EmissiveTexture), 0u);
}

TEST(LegacyMaterialTreeTest, WithoutAResolverEveryTexturePathIsALegacyReferenceLeftOutOfTheTree)
{
	const SLegacyMaterialRead duck = ConvertLegacyMaterialTree(ParseLegacy(DuckBytes), DuckPath);
	ASSERT_FALSE(duck.Error.has_value());
	// The albedo group held only its texture, so it is left out with it: the tree says only what it decides.
	EXPECT_EQ(Emit(duck), "$type: frt.Material\n$version: 4\nroughness: 0.9\n");
	ASSERT_EQ(duck.LegacyRefs.size(), 1u);
	EXPECT_EQ(duck.LegacyRefs[0].FieldPath, "albedo.texture");
	EXPECT_EQ(duck.LegacyRefs[0].MountPath, "/Project/Models/Duck/DuckCM.png");
	EXPECT_EQ(duck.LegacyRefs[0].Text, "DuckCM.png");
	EXPECT_EQ(duck.LegacyRefs[0].Line, 9u);
	EXPECT_EQ(duck.LegacyRefs[0].Column, 12u);

	// A group with more than its texture keeps the rest.
	const SLegacyMaterialRead cube = ConvertLegacyMaterialTree(ParseLegacy(CubeBytes), CubePath);
	EXPECT_EQ(Emit(cube), "$type: frt.Material\n$version: 4\nalbedo:\n  color: [ 0.8, 0.8, 0.8, 1 ]\nroughness: 0.1\n");
	ASSERT_EQ(cube.LegacyRefs.size(), 1u);
	EXPECT_EQ(cube.LegacyRefs[0].MountPath, "/Project/Models/Cube/Cube_BaseColor.png");

	const SLegacyMaterialRead machine =
		ConvertLegacyMaterialTree(ParseLegacy("version: 2\nmetallicRoughnessTexture: /orm.png\n"), DuckPath);
	ASSERT_EQ(machine.LegacyRefs.size(), 1u);
	EXPECT_TRUE(machine.LegacyRefs[0].MountPath.IsEmpty()) << "a rooted path is a machine path";
	EXPECT_FALSE(machine.Tree.GetRoot().FindChild("metallicRoughnessTexture").IsValid());
}

TEST(LegacyMaterialTreeTest, AV4BodyUnderALegacyHeaderIsReadAsItIs)
{
	// Decision 16: what `migrate material-refs` leaves - the legacy header, then the canonical v4 body.
	const SResolver resolver;
	const SLegacyMaterialRead read = ConvertResolved(
		ParseLegacy("version: 4\n"
			"name: blinn3-fx\n"
			"albedo:\n"
			"  color: [1, 0.5, 0.25, 1]\n"
			"  texture: { $asset: 66d6cc786ffc48999852aeab007e9eee, path: /Project/Models/Duck/DuckCM.png }\n"
			"emissive:\n"
			"  texture: null\n"
			"alpha:\n"
			"  mode: Mask\n"
			"roughness: 0.9\n"),
		DuckPath, resolver);
	EXPECT_EQ(read.Version, 4);
	EXPECT_EQ(read.Name, "blinn3-fx");
	EXPECT_EQ(
		Emit(read),
		"$type: frt.Material\n"
		"$version: 4\n"
		"albedo:\n"
		"  color: [ 1, 0.5, 0.25, 1 ]\n"
		"  texture: { $asset: 66d6cc786ffc48999852aeab007e9eee, path: /Project/Models/Duck/DuckCM.png }\n"
		"roughness: 0.9\n"
		"emissive:\n"
		"  texture: null\n"
		"alpha:\n"
		"  mode: mask\n");
	EXPECT_EQ(resolver.Calls, 0u) << "a reference map is already converted";
	EXPECT_TRUE(read.LegacyRefs.empty());
	EXPECT_TRUE(read.CompletedColours.empty());

	// The body may be EmitDocument's whole output, its own `$type` and `$version` first: they are the ones written.
	constexpr FStringLiteral Body =
		"albedo:\n"
		"  texture: { $asset: 66d6cc786ffc48999852aeab007e9eee, path: /Project/Models/Duck/DuckCM.png }\n"
		"roughness: 0.9\n";
	FString emitted("version: 4\nname: blinn3-fx\n$type: frt.Material\n$version: 4\n");
	emitted += FStringView(Body);
	const SLegacyMaterialRead whole = ConvertResolved(ParseLegacy(emitted), DuckPath, resolver);
	FString expected("$type: frt.Material\n$version: 4\n");
	expected += FStringView(Body);
	EXPECT_EQ(Emit(whole), expected);
	EXPECT_EQ(whole.Tree.GetRoot().GetCount(), 4u) << "one $type and one $version";
	// Another type or version is no material body under this header.
	const auto refused = [&] (FStringView HeaderKeys)
	{
		FString text("version: 4\n");
		text += HeaderKeys;
		text += FStringView(Body);
		return ConvertResolved(ParseLegacy(text), DuckPath, resolver);
	};
	ExpectRefused(refused("$type: frt.DataTable\n"), "$type", "'frt.DataTable'");
	ExpectRefused(refused("$type: frt.Material\n$version: 5\n"), "$version", "'5'");
	ExpectRefused(refused("$version:\n"), "$version", "the legacy header says 4");
}

TEST(LegacyMaterialTreeTest, AV1KeyValueTreeConvertsWithTheRuntimesColourAndNumberReads)
{
	const CDataTree legacy = KeyValueTree({
		{ "version", "1  # old" },
		{ "name", "stone #2" },
		{ "vertex_shader", "VertexShader" },
		{ "color", "#FF8000" },
		{ "metallic", "0.25  # glossy" },
		{ "roughness", "0.5x" },
		{ "emissive", "RGBA(1, 0.5, 0, 0.75)" },
		{ "emissive_intensity", "3" },
		{ "base_color_texture", "Textures/stone #1.png" },
		{ "cull", "front" },
		{ "depth_func", "lequal" },
		{ "alpha_blend", "true" },
		{ "glow", "2" },
	});
	const SResolver resolver;
	const SLegacyMaterialRead read = ConvertResolved(legacy, "/Project/Old/stone.frtmat.yml", resolver);
	ASSERT_FALSE(read.Error.has_value()) << read.Error->Message.CStr();
	EXPECT_EQ(read.Version, 1);
	EXPECT_EQ(read.Name, "stone #2") << "a name is taken as written";
	EXPECT_TRUE(read.bBlendEnabled) << "`alpha_blend = true` is dropped and flagged";
	// The colours are SColor::FillFromString's, bit for bit (the runtime's v1 read), written so from_chars reads them back.
	SColor albedo;
	ASSERT_TRUE(albedo.FillFromString("#FF8000"));
	EXPECT_EQ(std::bit_cast<uint32>(ChannelOf(read.Tree, "albedo.color.1")), std::bit_cast<uint32>(albedo.G));
	EXPECT_EQ(ChannelOf(read.Tree, "albedo.color.3"), 1.0f);
	EXPECT_EQ(read.Tree.Find("emissive.color.3").GetText(), "0.75");
	EXPECT_EQ(read.Tree.Find("metallic").GetText(), "0.25")
		<< "a number's comment is stripped, as the runtime strips it";
	EXPECT_FALSE(read.Tree.GetRoot().FindChild("roughness").IsValid())
		<< "no number: the runtime leaves the field alone";
	EXPECT_EQ(read.Tree.Find("emissive.intensity").GetText(), "3");
	for (const FStringView gone : {
		FStringView("vertex_shader"), FStringView("cull"), FStringView("depth_func"), FStringView("alpha_blend"),
		FStringView("glow"), FStringView("color"), FStringView("base_color_texture")
	})
	{
		EXPECT_FALSE(read.Tree.GetRoot().FindChild(gone).IsValid()) << FString(gone).CStr();
	}
	ASSERT_EQ(read.LegacyRefs.size(), 1u);
	EXPECT_EQ(read.LegacyRefs[0].FieldPath, "albedo.texture") << "the v4 field, whatever the v1 key";
	EXPECT_EQ(read.LegacyRefs[0].MountPath, "/Project/Old/Textures/stone #1.png") << "a path keeps its \" #\"";
	EXPECT_TRUE(read.Tree.Find("albedo.texture").IsNull());

	// Without a resolver the texture is left out and the colour stays.
	const SLegacyMaterialRead analyze = ConvertLegacyMaterialTree(legacy, "/Project/Old/stone.frtmat.yml");
	EXPECT_TRUE(analyze.Tree.Find("albedo.color").IsSequence());
	EXPECT_FALSE(analyze.Tree.Find("albedo.texture").IsValid());
	ASSERT_EQ(analyze.LegacyRefs.size(), 1u);

	// A v1 colour that is none of the runtime's forms is refused.
	ExpectRefused(
		ConvertLegacyMaterialTree(
			KeyValueTree({ { "version", "1" }, { "color", "1 1 1" } }), "/Project/Old/x.frtmat.yml"),
		"albedo.color", "no colour");
}

TEST(LegacyMaterialTreeTest, UnknownKeysStayAndBlendEnableIsFlagged)
{
	const SResolver resolver;
	const SLegacyMaterialRead read = ConvertResolved(
		ParseLegacy("version: 3\n"
			"glow: 2\n"
			"albedo:\n"
			"  tint: 1\n"
			"blend:\n"
			"  enable: true\n"),
		"/Project/G.frtmat.yml", resolver);
	EXPECT_TRUE(read.bBlendEnabled);
	EXPECT_EQ(read.Tree.Find("glow").GetText(), "2") << "the gatherer reports it (TYPE003) and a writer keeps it";
	EXPECT_EQ(read.Tree.Find("albedo.tint").GetText(), "1");
	EXPECT_FALSE(read.Tree.GetRoot().FindChild("blend").IsValid());
}

TEST(LegacyMaterialTreeTest, AnUnknownVersionAMalformedColourAndATextureThatIsNoStringAreRefused)
{
	const auto convert = [] (FStringView Text)
	{
		return ConvertLegacyMaterialTree(ParseLegacy(Text), "/Project/Bad.frtmat.yml");
	};
	ExpectRefused(convert("version: 7\nroughness: 1\n"), "version", "has no reader");
	ExpectRefused(convert("version: two\n"), "version", "has no reader");
	ExpectRefused(convert("roughness: 1\n"), "version", "no `version:`");
	ExpectRefused(convert("version: 2\nalbedo:\n  color: red\n"), "albedo.color", "no colour");
	ExpectRefused(convert("version: 2\nalbedo:\n  color: { r: 1, x: 2 }\n"), "albedo.color", "'x'");
	ExpectRefused(convert("version: 2\nemissive:\n  color: { r: one }\n"), "emissive.color", "no number");
	ExpectRefused(convert("version: 3\nalbedo:\n  color: [1, 1, 1, 1]\n"), "albedo.color", "no colour");
	ExpectRefused(
		convert("version: 2\nemissive:\n  texture: { path: x }\n"), "emissive.texture", "a texture is a string");
	ExpectRefused(convert("version: 4\nnormal:\n  texture: [a.png]\n"), "normal.texture", "a texture is a string");
	ExpectRefused(
		convert("version: 2\nmetallicRoughnessTexture: { $asset: 66d6cc786ffc48999852aeab007e9eee }\n"),
		"metallicRoughnessTexture", "a texture is a string");

	const SLegacyMaterialRead position = convert("version: 2\nalbedo:\n  color: red\n");
	ASSERT_TRUE(position.Error.has_value());
	EXPECT_EQ(position.Error->Subject, "/Project/Bad.frtmat.yml");
	EXPECT_EQ(position.Error->Line, 3u);
	EXPECT_EQ(position.Error->Column, 10u);
}

TEST(LegacyMaterialTreeTest, TheCommentScanFindsACommentAndNothingInAQuotedScalarOrAV1Path)
{
	EXPECT_FALSE(HasLegacyMaterialComments(DuckBytes));
	EXPECT_FALSE(HasLegacyMaterialComments(SponzaBytes));
	EXPECT_TRUE(HasLegacyMaterialComments("version: 2\nroughness: 0.5  # glossy\n"));
	EXPECT_TRUE(HasLegacyMaterialComments("# a note\nversion: 2\n"));
	EXPECT_TRUE(HasLegacyMaterialComments("version: 2\nalbedo:\n    # indented\n  texture: a.png\n"));
	EXPECT_TRUE(HasLegacyMaterialComments("version: 2\nname: it's #1\n"))
		<< "a quote inside a plain scalar opens nothing";
	EXPECT_FALSE(HasLegacyMaterialComments("version: 2\nalbedo:\n  texture: \"stone #1.png\"\n"));
	EXPECT_FALSE(HasLegacyMaterialComments("version: 2\nalbedo:\n  texture: 'it''s #1.png'\n"));
	EXPECT_FALSE(HasLegacyMaterialComments("version: 2\nalbedo:\n  color: { r: 1, g: 1, b: 1 }\nname: a#b\n"));
	// Inside a flow collection, over lines too, `,` and `: ` start a value; a block sequence's `- ` starts one, nested too.
	EXPECT_FALSE(HasLegacyMaterialComments("version: 4\nalbedo:\n  color: [0.5, '0.5 #1', 0.5, 1]\n"));
	EXPECT_FALSE(HasLegacyMaterialComments(
		"version: 3\nalbedo:\n  texture: { path: 'x #1.png',\n    other: \"y #2\" }\nroughness: 1\n"));
	EXPECT_FALSE(HasLegacyMaterialComments("version: 3\ntextures:\n  - 'a #1.png'\n  - - \"b #2.png\"\n"));
	// A line no more indented than the parent of the value a line ended with is nodes again: a key's sibling, a sequence
	// entry's sibling key, a key's sibling after a value alone on its line (one nested too), and every line after a
	// document marker.
	EXPECT_FALSE(HasLegacyMaterialComments("version: 3\nalbedo:\n  texture: a.png\n  name: 'x #1'\n"));
	EXPECT_FALSE(HasLegacyMaterialComments("version: 3\ntextures:\n  - path: a.png\n    name: 'x #1'\n"));
	EXPECT_FALSE(HasLegacyMaterialComments("version: 3\nname:\n    'Wall'\nother: 'x #1'\n"));
	EXPECT_FALSE(HasLegacyMaterialComments("version: 3\nalbedo:\n  texture:\n      a.png\n  name: 'x #1'\n"));
	EXPECT_FALSE(HasLegacyMaterialComments("---\nversion: 3\nname: 'Wall #2'\n"));
	// Anywhere else a quote is a plain scalar's text and opens nothing, so the comments after it count: in block context `,`,
	// `[` and a `- ` within a line, a line that continues a plain scalar (any line more indented than the value's key or
	// `- `, also when the value sits alone on its line further in, a blank line before it), a block scalar's body, and a
	// plain scalar that continues over lines inside a flow collection. Each is YAML FRT reads (a migration would rewrite it
	// and drop the comment), the quote in its value.
	const auto expectComment = [] (FStringView Text, FStringView Path, FStringView Value)
	{
		SCOPED_TRACE(Text.ToStdString());
		const CDataTree tree = ParseLegacy(Text);
		EXPECT_EQ(tree.Find(Path).GetText(), Value);
		EXPECT_TRUE(HasLegacyMaterialComments(Text));
	};
	expectComment("version: 3\nname: Wall, 'old\nroughness: 0.5 # tuned\n", "name", "Wall, 'old");
	expectComment("version: 3\r\nname: Wall, 'old\r\nroughness: 0.5 # tuned\r\n", "name", "Wall, 'old");
	expectComment("name: a - 'b\nroughness: 1 # x\n", "name", "a - 'b");
	expectComment("version: 3\nname: Wall [old, 'x\nroughness: 1 # y\n", "name", "Wall [old, 'x");
	expectComment("version: 3\nname: Wall\n  'old\nroughness: 0.5 # tuned\n", "name", "Wall 'old");
	expectComment("version: 3\nnames:\n  - Wall\n    'old\nroughness: 0.5 # tuned\n", "names.0", "Wall 'old");
	expectComment("version: 3\nname:\n  Wall\n  'old\nroughness: 0.5 # tuned\n", "name", "Wall 'old");
	expectComment("version: 3\nname:\n    Wall\n  'old\nroughness: 0.5 # tuned\n", "name", "Wall 'old");
	expectComment("version: 3\nnames:\n  -\n      Wall\n    'old\nroughness: 1 # x\n", "names.0", "Wall 'old");
	expectComment("version: 3\nname:\n\n    Wall\n  'old\nroughness: 0.5 # tuned\n", "name", "Wall 'old");
	expectComment("version: 3\nname: |\n  'quoted line\n\nroughness: 0.5 # tuned\n", "name", "'quoted line\n");
	expectComment("version: 3\nalbedo: { texture: a\n  'b.png }\nroughness: 1 # y\n", "albedo.texture", "a 'b.png");
	// v1: a comment line, or a comment after a value that is no free text; a path or name keeps its " #".
	EXPECT_TRUE(HasLegacyMaterialComments("version = 1  # legacy\n"));
	EXPECT_TRUE(HasLegacyMaterialComments("version = 1\n// note\n"));
	EXPECT_TRUE(HasLegacyMaterialComments("version = 1\nmetallic = 0.5 # x\n"));
	EXPECT_FALSE(
		HasLegacyMaterialComments("version = 1\nbase_color_texture = stone #1.png\nname = a #b\ncolor = #FF8000\n"));
}
