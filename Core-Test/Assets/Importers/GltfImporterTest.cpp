// The Model.Gltf importer's Analyze (E3, design §7.11, §3.2, §4.3, §4.4): glTF-native facts through cgltf on the JSON
// alone - counts summed over accessors, mesh:/material:/image: sub-entries labelled by name, index and document-order
// duplicate suffix (a SubId collision is an error, never a silent merge), external image URIs as Build | Path |
// Declared edges resolved as Translate's Assimp I/O will open them, buffers (and images no importer claims) as
// companions only, never edges, since a companion has no record an edge could name - for every
// Demo model, a .gltf hashed in its one read, and a .glb whose BIN chunk is never read.
// M9a (decisions 9-11, piece S0b): every glTF first declares what Translate builds, mesh:#flat (frt.Mesh) and
// material:#default (frt.Material), so a glTF mesh named "#flat" or material named "#default" collides with them and
// gets no sub-entry; every frt.GltfSettings field is Analyze-relevant, so a rule or meta edit of Hierarchy, Tangents
// or ScaleFactor gives the record another AnalyzeStamp under the importer's new AnalyzeVersion.
// M9a (decisions 9, 10, 17; piece K9b): the importer names its builds - Model for the record, Mesh for mesh:#flat, Material
// for material:#default and every glTF material entry Assimp imports, none for image: and glTF-native mesh: entries - over
// the record as the registry holds it (labels, ids, types, flags: no tags), so the builds of Analyze's result and of the
// record's are one. A glTF material Assimp's retrieval order does not reach keeps its entry, flagged NoBuild (decision 10:
// Assimp does not import it), and has no build.
// M9a (decision 21; the G1 amendment): the record declares what its model imports - Hard | Declared edges from the record to
// its own mesh:#flat, to each material Assimp imports, in Assimp's order, and to material:#default, by the path
// "<file>#<label>" - so the closure of the model is its import table; none to a NoBuild or undeclared material, an image or
// a glTF-native mesh. A meta's SubAssets.Remap drops its material's edge (the sub-entry's Remap edge, Hard, names the target)
// and the Types filter's removal of a sub-entry drops the edge naming it; a Remap of the mesh or of a NoBuild material
// replaces no edge, and its own edge is Declared without Hard.
// M9c (decisions 26, 45; piece G): the declarations are DescribeGltfLabels' (shared with Model.Blender) over Analyze's file
// probes. An image: entry whose image is embedded (a `data:` URI Assimp decodes, a buffer view) and which a built material
// uses through a texture slot of the intermediate is flagged Embedded, and the builds name a Texture build for it; an
// external one, one only a NoBuild material or an extension's texture uses, and one no material uses are not. Demo's six
// analyze as before (no flag), so only their stamps move.
#include <gtest/gtest.h>

#include <algorithm>
#include <vector>

#include "ImporterTestUtils.h"

#include "Assets/Rules/RulesTestUtils.h"

#include "Assets/FileHash.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/Builders/MaterialBuilder.h"
#include "Assets/Pipeline/Builders/MeshBuilder.h"
#include "Assets/Pipeline/Builders/ModelBuilder.h"
#include "Assets/Pipeline/GltfParse.h"
#include "Assets/Pipeline/Importers/GltfLabels.h"
#include "Assets/Pipeline/Rules.h"
#include "Platform/FileSystem.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::importers;


namespace
{
constexpr EDepFlags UriEdgeFlags = EDepFlags::Build | EDepFlags::Path | EDepFlags::Declared;

void AppendU32 (std::vector<uint8>& Out, uint32 Value)
{
	for (uint32 i = 0u; i < 4u; ++i)
	{
		Out.push_back(static_cast<uint8>(Value >> (8u * i)));
	}
}

// A GLB: header, JSON chunk (padded with spaces to 4 bytes), BIN chunk of BinBytes bytes.
std::vector<uint8> MakeGlb (FStringView Json, uint32 BinBytes)
{
	std::vector<uint8> json(Json.AsBytes().begin(), Json.AsBytes().end());
	while (json.size() % 4u != 0u)
	{
		json.push_back(' ');
	}
	const uint32 total =
		GlbHeaderBytes + GlbChunkHeaderBytes + static_cast<uint32>(json.size()) + GlbChunkHeaderBytes + BinBytes;
	std::vector<uint8> glb;
	AppendU32(glb, GlbMagic);
	AppendU32(glb, 2u);
	AppendU32(glb, total);
	AppendU32(glb, static_cast<uint32>(json.size()));
	AppendU32(glb, GlbJsonChunkType);
	glb.insert(glb.end(), json.begin(), json.end());
	AppendU32(glb, BinBytes);
	AppendU32(glb, GlbBinChunkType);
	glb.insert(glb.end(), BinBytes, uint8(0xFE));
	return glb;
}

std::vector<FString> GetLabels (const SAnalyzeResult& Result)
{
	std::vector<FString> labels;
	for (const SSubEntryDecl& sub : Result.SubEntries)
	{
		labels.push_back(sub.Label);
	}
	return labels;
}

using SOwnEdge = std::pair<FString, FString>;   // (label, field)

// The record's edges to the file's own sub-assets ("<FileMountPath>#<label>": what its model imports, decision 21), in order;
// each must be Hard | Declared from the record.
std::vector<SOwnEdge> GetOwnEdges (const SAnalyzeResult& Result, FStringView FileMountPath)
{
	const FString prefix = FString(FileMountPath) + "#";
	std::vector<SOwnEdge> own;
	for (const SEdgeDecl& edge : Result.Edges)
	{
		if (edge.TargetPath.View().StartsWith(prefix.View()))
		{
			EXPECT_EQ(edge.Flags, EDepFlags::Hard | EDepFlags::Declared) << edge.TargetPath.CStr();
			EXPECT_EQ(edge.FromSub, 0u) << edge.TargetPath.CStr();
			EXPECT_FALSE(edge.Target.IsValid()) << edge.TargetPath.CStr();
			own.emplace_back(FString(edge.TargetPath.View().RightChop(prefix.Len())), edge.FieldPath);
		}
	}
	return own;
}

// The other edges: the references to files beside it (image URIs).
std::vector<const SEdgeDecl*> GetFileEdges (const SAnalyzeResult& Result, FStringView FileMountPath)
{
	const FString prefix = FString(FileMountPath) + "#";
	std::vector<const SEdgeDecl*> edges;
	for (const SEdgeDecl& edge : Result.Edges)
	{
		if (!edge.TargetPath.View().StartsWith(prefix.View()))
		{
			edges.push_back(&edge);
		}
	}
	return edges;
}


struct SDemoModel
{
	FStringLiteral Path;
	int64 Meshes;
	int64 Materials;
	int64 Images;
	int64 Vertices;
	int64 Triangles;
	FStringLiteral Buffer;
};


// Counted from the files' accessors (POSITION counts; indices / 3 for triangle lists).
constexpr SDemoModel DemoModels[] = {
	{ "/Project/Models/Cube/Cube.gltf", 1, 1, 2, 36, 12, "/Project/Models/Cube/Cube.bin" },
	{ "/Project/Models/Duck/Duck.gltf", 1, 1, 1, 2399, 4212, "/Project/Models/Duck/Duck0.bin" },
	{ "/Project/Models/Fox/Fox.gltf", 1, 1, 1, 1728, 576, "/Project/Models/Fox/Fox.bin" },
	{ "/Project/Models/Lantern/Lantern.gltf", 3, 1, 4, 4145, 5394, "/Project/Models/Lantern/Lantern.bin" },
	{ "/Project/Models/Skull/scene.gltf", 1, 1, 2, 17358, 31016, "/Project/Models/Skull/scene.bin" },
	{ "/Project/Models/Sponza/Sponza.gltf", 1, 25, 69, 192496, 262267, "/Project/Models/Sponza/Sponza.bin" },
};
}


TEST(GltfImporterTest, DuckGivesItsNativeFacts)
{
	const CMountTable mounts = ResolveDemoMounts();
	const SAnalyzeResult result = AnalyzeAt(mounts, "/Project/Models/Duck/Duck.gltf");
	ASSERT_EQ(result.Status, EImportStatus::Analyzed) << DescribeDiagnostics(result).CStr();
	EXPECT_TRUE(result.Diagnostics.empty()) << DescribeDiagnostics(result).CStr();
	EXPECT_EQ(result.Type, reflect::core_types::Get().Model);

	// Tags in the type's key order.
	ASSERT_EQ(result.Tags.size(), 5u);
	EXPECT_EQ(result.Tags[0].Key, "MeshCount");
	EXPECT_EQ(result.Tags[4].Key, "TriangleCount");
	EXPECT_EQ(GetIntTag(result.Tags, "MeshCount"), 1);
	EXPECT_EQ(GetIntTag(result.Tags, "MaterialCount"), 1);
	EXPECT_EQ(GetIntTag(result.Tags, "ImageCount"), 1);
	EXPECT_EQ(GetIntTag(result.Tags, "VertexCount"), 2399);
	EXPECT_EQ(GetIntTag(result.Tags, "TriangleCount"), 4212);

	EXPECT_EQ(
		GetLabels(result),
		(std::vector<FString> {
			"mesh:#flat", "material:#default", "mesh:LOD3spShape", "material:blinn3-fx", "image:#0"
		}));
	const SSubEntryDecl* mesh = FindSubEntry(result, "mesh:LOD3spShape");
	ASSERT_NE(mesh, nullptr);
	EXPECT_EQ(mesh->Type, reflect::core_types::Get().Mesh);
	EXPECT_EQ(mesh->SubId, MakeSubId("mesh:LOD3spShape"));
	EXPECT_EQ(GetIntTag(mesh->Tags, "VertexCount"), 2399);
	EXPECT_EQ(GetIntTag(mesh->Tags, "TriangleCount"), 4212);
	EXPECT_EQ(FindSubEntry(result, "material:blinn3-fx")->Type, reflect::core_types::Get().Material);
	const SSubEntryDecl* image = FindSubEntry(result, "image:#0");
	ASSERT_NE(image, nullptr);
	EXPECT_EQ(image->Type, reflect::core_types::Get().Texture);

	ASSERT_EQ(GetFileEdges(result, "/Project/Models/Duck/Duck.gltf").size(), 1u);
	const SEdgeDecl* texture = FindEdgeTo(result, "/Project/Models/Duck/DuckCM.png");
	ASSERT_NE(texture, nullptr);
	EXPECT_EQ(texture->FromSub, image->SubId);
	EXPECT_EQ(texture->Flags, UriEdgeFlags);
	EXPECT_EQ(texture->FieldPath, "images.0.uri");
	EXPECT_FALSE(texture->Target.IsValid());
	// The buffer is a companion only: it has no record, so no edge names it.
	EXPECT_EQ(FindEdgeTo(result, "/Project/Models/Duck/Duck0.bin"), nullptr);
	EXPECT_EQ(result.Companions, (std::vector<FString> { "/Project/Models/Duck/Duck0.bin" }));
	// What the model imports (decision 21): its mesh, its one material, the default Assimp appends.
	EXPECT_EQ(
		GetOwnEdges(result, "/Project/Models/Duck/Duck.gltf"),
		(std::vector<SOwnEdge> {
			{ "mesh:#flat", "meshes" },
			{ "material:blinn3-fx", "materials.0" },
			{ "material:#default", "materials" }
		}));

	// Hashed in the same read: the registry's content hash of the file.
	const std::optional<SAnalyzeInput> input =
		SAnalyzeInput::FromMount(*mounts.Find("Project"), "/Project/Models/Duck/Duck.gltf");
	ASSERT_TRUE(input.has_value());
	EXPECT_EQ(input->SourceFile, "Content/Models/Duck/Duck.gltf");
	ASSERT_TRUE(result.ContentHash.has_value());
	EXPECT_EQ(result.ContentHash, HashFileStable(input->Path));
}

TEST(GltfImporterTest, EveryDemoModelAnalyzesCleanly)
{
	const CMountTable mounts = ResolveDemoMounts();
	for (const SDemoModel& model : DemoModels)
	{
		SCOPED_TRACE(model.Path.GetData());
		const SAnalyzeResult result = AnalyzeAt(mounts, model.Path);
		ASSERT_EQ(result.Status, EImportStatus::Analyzed) << DescribeDiagnostics(result).CStr();
		EXPECT_TRUE(result.Diagnostics.empty()) << DescribeDiagnostics(result).CStr();
		EXPECT_EQ(GetIntTag(result.Tags, "MeshCount"), model.Meshes);
		EXPECT_EQ(GetIntTag(result.Tags, "MaterialCount"), model.Materials);
		EXPECT_EQ(GetIntTag(result.Tags, "ImageCount"), model.Images);
		EXPECT_EQ(GetIntTag(result.Tags, "VertexCount"), model.Vertices);
		EXPECT_EQ(GetIntTag(result.Tags, "TriangleCount"), model.Triangles);
		// What Translate builds first (decisions 9, 10), then the glTF-native entries.
		ASSERT_EQ(result.SubEntries.size(), static_cast<size_t>(2 + model.Meshes + model.Materials + model.Images));
		EXPECT_EQ(result.SubEntries[0].Label, "mesh:#flat");
		EXPECT_EQ(result.SubEntries[0].Type, reflect::core_types::Get().Mesh);
		EXPECT_EQ(result.SubEntries[0].SubId, MakeSubId("mesh:#flat"));
		EXPECT_TRUE(result.SubEntries[0].Tags.empty());
		EXPECT_EQ(result.SubEntries[1].Label, "material:#default");
		EXPECT_EQ(result.SubEntries[1].Type, reflect::core_types::Get().Material);
		EXPECT_EQ(result.SubEntries[1].SubId, MakeSubId("material:#default"));
		EXPECT_EQ(result.Companions, (std::vector<FString> { FString(model.Buffer) }));
		// One edge per external image, none to the buffer; never a link to the _mat<N> files beside the model.
		const std::vector<const SEdgeDecl*> files = GetFileEdges(result, model.Path);
		EXPECT_EQ(files.size(), static_cast<size_t>(model.Images));
		for (const SEdgeDecl* edge : files)
		{
			EXPECT_FALSE(edge->TargetPath.View().EndsWith(".frtmat.yml")) << edge->TargetPath.CStr();
			EXPECT_TRUE(IsWellFormedMountPath(edge->TargetPath)) << edge->TargetPath.CStr();
		}
		// And one to each sub-asset its model imports: the mesh, each glTF material (Assimp imports every Demo one), the default.
		const std::vector<SOwnEdge> own = GetOwnEdges(result, model.Path);
		ASSERT_EQ(own.size(), static_cast<size_t>(2 + model.Materials));
		EXPECT_EQ(own.front(), SOwnEdge("mesh:#flat", "meshes"));
		EXPECT_EQ(own.back(), SOwnEdge("material:#default", "materials"));
	}

	// Unnamed objects fall back to their index; image URIs below the model's folder resolve into it.
	const SAnalyzeResult sponza = AnalyzeAt(mounts, "/Project/Models/Sponza/Sponza.gltf");
	EXPECT_NE(FindSubEntry(sponza, "mesh:#0"), nullptr);
	EXPECT_NE(FindSubEntry(sponza, "material:#24"), nullptr);
	EXPECT_NE(FindSubEntry(sponza, "image:#68"), nullptr);
	const SAnalyzeResult skull = AnalyzeAt(mounts, "/Project/Models/Skull/scene.gltf");
	EXPECT_NE(FindEdgeTo(skull, "/Project/Models/Skull/textures/defaultMat_baseColor.jpeg"), nullptr);
}

TEST(GltfImporterTest, LabelsFollowTheVocabulary)
{
	const CImporterTree tree("Labels");
	tree.Write("Модель/labels.gltf", R"({"asset":{"version":"2.0"},
		"meshes":[{"name":"Body","primitives":[]},{"name":"Body","primitives":[]},{"primitives":[]},{"name":"Body","primitives":[]},
			{"name":"Тіло","primitives":[]},{"name":"Arm\/Left \u00e9","primitives":[]},{"name":"","primitives":[]}],
		"materials":[{"name":"Body"},{}],
		"images":[{"name":"Skin","bufferView":0,"mimeType":"image/png"}],
		"buffers":[{"byteLength":4}],"bufferViews":[{"buffer":0,"byteLength":4}]})");
	const SAnalyzeResult result = tree.Analyze("Модель/labels.gltf");
	ASSERT_EQ(result.Status, EImportStatus::Analyzed) << DescribeDiagnostics(result).CStr();
	EXPECT_TRUE(result.Diagnostics.empty()) << DescribeDiagnostics(result).CStr();
	EXPECT_EQ(
		GetLabels(result),
		(std::vector<FString> {
			"mesh:#flat", "material:#default", "mesh:Body", "mesh:Body#2", "mesh:#2", "mesh:Body#3", "mesh:Тіло",
			"mesh:Arm/Left é", "mesh:#6", "material:Body", "material:#1", "image:Skin"
		}));
	for (const SSubEntryDecl& sub : result.SubEntries)
	{
		EXPECT_EQ(sub.SubId, MakeSubId(sub.Label)) << sub.Label.CStr();
	}
	// An embedded image (bufferView) and a GLB-less buffer without a URI make no edge; with no scene Assimp imports no glTF
	// material, so the model imports its mesh and the default alone.
	EXPECT_TRUE(GetFileEdges(result, "/Project/Модель/labels.gltf").empty());
	EXPECT_EQ(
		GetOwnEdges(result, "/Project/Модель/labels.gltf"),
		(std::vector<SOwnEdge> { { "mesh:#flat", "meshes" }, { "material:#default", "materials" } }));
	EXPECT_TRUE(result.Companions.empty());
}

TEST(GltfImporterTest, SubIdCollisionIsAnErrorAndSkipsTheLaterObject)
{
	const CImporterTree tree("Collision");
	tree.Write("collide.gltf", R"({"asset":{"version":"2.0"},
		"meshes":[{"name":"Body#2","primitives":[]},{"name":"Body","primitives":[]},{"name":"Body","primitives":[]}]})");
	const SAnalyzeResult result = tree.Analyze("collide.gltf");
	EXPECT_EQ(result.Status, EImportStatus::Analyzed);
	EXPECT_EQ(
		GetLabels(result), (std::vector<FString> { "mesh:#flat", "material:#default", "mesh:Body#2", "mesh:Body" }));
	ASSERT_EQ(result.Diagnostics.size(), 1u) << DescribeDiagnostics(result).CStr();
	EXPECT_EQ(result.Diagnostics[0].Severity, ESeverity::Error);
	EXPECT_EQ(result.Diagnostics[0].Subject, "/Project/collide.gltf#mesh:Body#2");
	EXPECT_EQ(result.Diagnostics[0].File, "Content/collide.gltf");
	EXPECT_EQ(GetIntTag(result.Tags, "MeshCount"), 3);   // the record still counts every mesh
}

TEST(GltfImporterTest, CountsAreSummedOverAccessors)
{
	const CImporterTree tree("Counts");
	tree.Write("counts.gltf", R"({"asset":{"version":"2.0"},
		"accessors":[
			{"componentType":5126,"count":4,"type":"VEC3"},
			{"componentType":5123,"count":6,"type":"SCALAR"},
			{"componentType":5126,"count":9,"type":"VEC3"},
			{"componentType":5126,"count":5,"type":"VEC3"},
			{"componentType":5126,"count":7,"type":"VEC3"}],
		"meshes":[
			{"name":"A","primitives":[{"attributes":{"POSITION":0},"indices":1},{"attributes":{"POSITION":2}}]},
			{"name":"B","primitives":[{"attributes":{"POSITION":3},"mode":5},{"attributes":{"POSITION":0},"indices":1,"mode":6},
				{"attributes":{"POSITION":4},"mode":0},{"attributes":{"POSITION":4},"mode":1},{"attributes":{"NORMAL":4}}]}]})");
	const SAnalyzeResult result = tree.Analyze("counts.gltf");
	ASSERT_EQ(result.Status, EImportStatus::Analyzed) << DescribeDiagnostics(result).CStr();
	const SSubEntryDecl* a = FindSubEntry(result, "mesh:A");
	const SSubEntryDecl* b = FindSubEntry(result, "mesh:B");
	ASSERT_NE(a, nullptr);
	ASSERT_NE(b, nullptr);
	// A: 4 indexed vertices, 6 indices -> 2 triangles; 9 vertices as a list -> 3.
	EXPECT_EQ(GetIntTag(a->Tags, "VertexCount"), 13);
	EXPECT_EQ(GetIntTag(a->Tags, "TriangleCount"), 5);
	// B: a strip of 5 -> 3; an indexed fan of 6 -> 4; points and lines -> 0; no POSITION -> nothing. Accessor 4,
	// drawn as points and as lines, is one set of 7 vertices.
	EXPECT_EQ(GetIntTag(b->Tags, "VertexCount"), 5 + 4 + 7);
	EXPECT_EQ(GetIntTag(b->Tags, "TriangleCount"), 7);
	// The file counts each POSITION accessor once: accessor 0 is shared by A and B.
	EXPECT_EQ(GetIntTag(result.Tags, "VertexCount"), 4 + 9 + 5 + 7);
	EXPECT_EQ(GetIntTag(result.Tags, "TriangleCount"), 12);
}

// A character outside the BMP written as an escaped surrogate pair (Python's json.dumps does so by default) is that
// character, in names (so the label and SubId do not depend on how the exporter escaped) and in URIs (so the edge
// names the file Assimp's JSON reader opens); an unpaired surrogate reads as U+FFFD with a warning.
TEST(GltfImporterTest, EscapedSurrogatePairsAreOneCharacter)
{
	const CImporterTree tree("Surrogates");
	tree.Write("E/\xF0\x9F\x98\x80.png", "x");
	tree.Write("E/model.gltf", R"({"asset":{"version":"2.0"},
		"meshes":[{"name":"\ud83d\ude00","primitives":[]},{"name":"\uD83D\uDE00 B","primitives":[]},{"name":"lone \ud83d!","primitives":[]},
			{"name":"\ude00","primitives":[]}],
		"images":[{"uri":"\ud83d\ude00.png"}]})");
	const SAnalyzeResult result = tree.Analyze("E/model.gltf");
	ASSERT_EQ(result.Status, EImportStatus::Analyzed) << DescribeDiagnostics(result).CStr();
	EXPECT_EQ(
		GetLabels(result),
		(std::vector<FString> {
			"mesh:#flat", "material:#default", "mesh:\xF0\x9F\x98\x80", "mesh:\xF0\x9F\x98\x80 B",
			"mesh:lone \xEF\xBF\xBD!", "mesh:\xEF\xBF\xBD", "image:#0"
		}));
	const SSubEntryDecl* emoji = FindSubEntry(result, "mesh:\xF0\x9F\x98\x80");
	ASSERT_NE(emoji, nullptr);
	EXPECT_EQ(emoji->SubId, MakeSubId(FStringView("mesh:\xF0\x9F\x98\x80")));
	const SEdgeDecl* image = FindEdgeTo(result, "/Project/E/\xF0\x9F\x98\x80.png");
	ASSERT_NE(image, nullptr);
	EXPECT_EQ(image->FieldPath, "images.0.uri");
	EXPECT_TRUE(result.Companions.empty());   // a .png has its own Texture record
	// The two unpaired surrogates: one warning each, naming the field.
	EXPECT_EQ(CountDiagnostics(result, ESeverity::Warning, 0u), 2u) << DescribeDiagnostics(result).CStr();
	const SDiagnostic* lone = FindDiagnostic(result, "unpaired");
	ASSERT_NE(lone, nullptr);
	EXPECT_EQ(lone->FieldPath, "meshes.2.name");
}

// An image no available importer claims (KHR_texture_basisu's .ktx2, EXT_texture_webp's .webp, MSFT_texture_dds's
// .dds) has no record: the model names it as a companion, like a buffer, and no edge names it.
TEST(GltfImporterTest, UnclaimedImagesAreCompanions)
{
	const CImporterTree tree("ImageCompanions");
	tree.Write("M/model.gltf", R"({"asset":{"version":"2.0"},
		"images":[{"uri":"albedo.ktx2"},{"uri":"albedo.ktx2"},{"uri":"normal.webp"},{"uri":"rough.dds"},{"uri":"base.png"}],
		"buffers":[{"uri":"model.bin","byteLength":4}]})");
	const SAnalyzeResult result = tree.Analyze("M/model.gltf");
	ASSERT_EQ(result.Status, EImportStatus::Analyzed) << DescribeDiagnostics(result).CStr();
	EXPECT_EQ(
		result.Companions,
		(std::vector<FString> {
			"/Project/M/albedo.ktx2", "/Project/M/normal.webp", "/Project/M/rough.dds", "/Project/M/model.bin"
		}));
	ASSERT_EQ(GetFileEdges(result, "/Project/M/model.gltf").size(), 1u);
	EXPECT_EQ(FindEdgeTo(result, "/Project/M/albedo.ktx2"), nullptr);
	const SEdgeDecl* png = FindEdgeTo(result, "/Project/M/base.png");
	ASSERT_NE(png, nullptr);
	EXPECT_EQ(png->FromSub, MakeSubId("image:#4"));
	EXPECT_EQ(png->Flags, UriEdgeFlags);
}

TEST(GltfImporterTest, UrisResolveAsTranslateWillOpenThem)
{
	const CImporterTree tree("Uris");
	tree.Write("M/Brick Wall.png", "x");
	tree.Write("M/Raw%41.png", "x");
	tree.Write("M/Текстура.png", "x");
	tree.Write("M/data.bin", "x");
	tree.Write("M/model.gltf", R"({"asset":{"version":"2.0"},
		"images":[
			{"uri":"Brick%20Wall.png"},
			{"uri":"Raw%41.png"},
			{"uri":"Missing%20File.png"},
			{"uri":"%D0%A2%D0%B5%D0%BA%D1%81%D1%82%D1%83%D1%80%D0%B0.png"},
			{"uri":"sub\/..\/tex\/a.png"},
			{"uri":"data:image/png;base64,AAAA"},
			{"uri":"../../../escape.png"},
			{"uri":"C:/Textures/x.png"},
			{"uri":"/rooted.png"},
			{"uri":"https://example.com/y.png"}],
		"buffers":[{"uri":"data.bin","byteLength":1},{"uri":"data.bin","byteLength":1},{"uri":"data:application/octet-stream;base64,AAAA","byteLength":3}]})");
	const SAnalyzeResult result = tree.Analyze("M/model.gltf");
	ASSERT_EQ(result.Status, EImportStatus::Analyzed) << DescribeDiagnostics(result).CStr();

	// The name as written when it names a file, else decoded (also when nothing exists yet).
	EXPECT_NE(FindEdgeTo(result, "/Project/M/Brick Wall.png"), nullptr);
	EXPECT_NE(FindEdgeTo(result, "/Project/M/Raw%41.png"), nullptr);
	EXPECT_NE(FindEdgeTo(result, "/Project/M/Missing File.png"), nullptr);
	EXPECT_NE(FindEdgeTo(result, "/Project/M/Текстура.png"), nullptr);
	EXPECT_NE(FindEdgeTo(result, "/Project/M/tex/a.png"), nullptr);
	const SEdgeDecl* brick = FindEdgeTo(result, "/Project/M/Brick Wall.png");
	ASSERT_NE(brick, nullptr);
	EXPECT_EQ(brick->FromSub, MakeSubId("image:#0"));
	EXPECT_EQ(brick->FieldPath, "images.0.uri");

	// data: URIs are embedded bytes: no edge and no complaint. The rest is not a folder-relative path.
	EXPECT_EQ(CountDiagnostics(result, ESeverity::Warning, 0u), 4u) << DescribeDiagnostics(result).CStr();
	const SDiagnostic* escape = FindDiagnostic(result, "../../../escape.png");
	ASSERT_NE(escape, nullptr);
	EXPECT_EQ(escape->FieldPath, "images.6.uri");
	EXPECT_NE(FindDiagnostic(result, "climbs above the mount root"), nullptr);
	EXPECT_NE(FindDiagnostic(result, "C:/Textures/x.png"), nullptr);
	EXPECT_NE(FindDiagnostic(result, "/rooted.png"), nullptr);
	EXPECT_NE(FindDiagnostic(result, "https://example.com/y.png"), nullptr);

	// Two buffers naming one file: one companion and no edge.
	EXPECT_EQ(result.Companions, (std::vector<FString> { "/Project/M/data.bin" }));
	EXPECT_EQ(FindEdgeTo(result, "/Project/M/data.bin"), nullptr);
	EXPECT_EQ(GetFileEdges(result, "/Project/M/model.gltf").size(), 5u);
}

// M9a's cross-piece review, G1-2: Translate's I/O reads a buffer by its name as written, else decoded, at every Translate
// (AssimpRecordingIo's Find), while Analyze runs again only when the glTF changes, so a file that appears or goes at either
// spelling of a URI whose escapes decode to another path moves Translate to the other one. Such a companion is declared in
// both spellings, the one ResolveUri picks first, so the cook lists and the companion watch sees whichever file Translate
// reads; an image a record claims keeps its one edge, to the picked spelling, and its other spelling is no companion (that
// file would lose its texture record). A URI with no escape, or whose decoded form is no path relative to the folder, has one.
TEST(GltfImporterTest, AUriWhoseEscapesDecodeToAnotherPathNamesItsCompanionInBothSpellings)
{
	const CImporterTree tree("Spellings");
	tree.Write("M/Буфер 1.bin", "x");   // only the decoded spelling is there: it is picked
	tree.Write("M/raw%41.bin", "x");    // only the name as written is there: it is picked
	tree.Write("M/Brick Wall.png", "x");
	tree.Write("M/model.gltf", R"({"asset":{"version":"2.0"},
		"images":[{"uri":"Brick%20Wall.png"},{"uri":"albedo%20map.ktx2"}],
		"buffers":[
			{"uri":"%D0%91%D1%83%D1%84%D0%B5%D1%80%201.bin","byteLength":1},
			{"uri":"raw%41.bin","byteLength":1},
			{"uri":"not%20yet.bin","byteLength":1},
			{"uri":"plain.bin","byteLength":1},
			{"uri":"colon%3A.bin","byteLength":1}]})");
	const SAnalyzeResult result = tree.Analyze("M/model.gltf");
	ASSERT_EQ(result.Status, EImportStatus::Analyzed) << DescribeDiagnostics(result).CStr();
	EXPECT_TRUE(result.Diagnostics.empty()) << DescribeDiagnostics(result).CStr();

	EXPECT_EQ(
		result.Companions,
		(std::vector<FString> {
			"/Project/M/albedo map.ktx2", "/Project/M/albedo%20map.ktx2",     // an unclaimed image, neither there: decoded first
			"/Project/M/Буфер 1.bin", "/Project/M/%D0%91%D1%83%D1%84%D0%B5%D1%80%201.bin",
			"/Project/M/raw%41.bin", "/Project/M/rawA.bin",
			"/Project/M/not yet.bin", "/Project/M/not%20yet.bin",
			"/Project/M/plain.bin",                                            // no escape: one spelling
			"/Project/M/colon%3A.bin"   // "colon:.bin" is no relative path
		}));
	const SEdgeDecl* brick = FindEdgeTo(result, "/Project/M/Brick Wall.png");
	ASSERT_NE(brick, nullptr);
	EXPECT_EQ(brick->FromSub, MakeSubId("image:#0"));
	EXPECT_EQ(brick->Flags, UriEdgeFlags);
	EXPECT_EQ(FindEdgeTo(result, "/Project/M/Brick%20Wall.png"), nullptr);
	ASSERT_EQ(GetFileEdges(result, "/Project/M/model.gltf").size(), 1u) << "no edge to a companion";
}

// The review of G1-2's fix: the spelling Analyze does not pick is no companion when an importer claims its file - the store
// would class that file's row Companion, and the cook would list it for the packager to drop: here an input map of its own
// that a buffer URI's escape spells ("Controls%2Efrtinputmap") - and a spelling that resolves to the model's
// folder or one above it is neither spelling, since it names no file: "%2E" (the model's folder, or the mount root, which the
// store refuses as a companion with an error on the model), "%2E%2E" (the mount root from M/; the name as written is picked
// then, though no file is there yet), and "." (a warning, as for any URI that names no file). At 4b348ba1 the first three
// declared "/Project/M/Controls.frtinputmap", "/Project/M" and "/Project", and "." declared "/Project/M" with no warning.
TEST(GltfImporterTest, AUrisOtherSpellingIsNoCompanionWhenAnImporterClaimsItAndNeitherIsWhenItNamesTheModelsFolder)
{
	const CImporterTree tree("Spellings claimed");
	tree.Write("M/Controls%2Efrtinputmap", "x");            // the buffer Translate reads: the name as written
	tree.Write("M/Controls.frtinputmap", "version: 1\n");   // an input map, a record of its own
	tree.Write("M/%2E", "x");
	tree.Write("M/model.gltf", R"({"asset":{"version":"2.0"},
		"buffers":[
			{"uri":"Controls%2Efrtinputmap","byteLength":1},
			{"uri":"%2E","byteLength":1},
			{"uri":"%2E%2E","byteLength":1},
			{"uri":".","byteLength":1}]})");
	ASSERT_NE(FindImporterForFile("Controls.frtinputmap"), nullptr)
		<< "the premise: an importer claims the decoded spelling";
	const SAnalyzeResult result = tree.Analyze("M/model.gltf");
	ASSERT_EQ(result.Status, EImportStatus::Analyzed) << DescribeDiagnostics(result).CStr();
	EXPECT_EQ(
		result.Companions,
		(std::vector<FString> { "/Project/M/Controls%2Efrtinputmap", "/Project/M/%2E", "/Project/M/%2E%2E" }));
	EXPECT_EQ(CountDiagnostics(result, ESeverity::Warning, 0u), 1u) << DescribeDiagnostics(result).CStr();
	const SDiagnostic* folder = FindDiagnostic(result, "the URI '.' is not recorded: it names no file");
	EXPECT_NE(folder, nullptr) << DescribeDiagnostics(result).CStr();
	EXPECT_EQ(folder != nullptr ? folder->FieldPath : FString(), FString("buffers.3.uri"));

	// A model at the mount root, its buffer at the name as written "%2E": decoded, "." is the mount root.
	tree.Write("%2E", "x");
	tree.Write("root.gltf", R"({"asset":{"version":"2.0"},"buffers":[{"uri":"%2E","byteLength":1}]})");
	const SAnalyzeResult root = tree.Analyze("root.gltf");
	ASSERT_EQ(root.Status, EImportStatus::Analyzed) << DescribeDiagnostics(root).CStr();
	EXPECT_TRUE(root.Diagnostics.empty()) << DescribeDiagnostics(root).CStr();
	EXPECT_EQ(root.Companions, (std::vector<FString> { "/Project/%2E" }));
}

// The review of that fix (xf1-refix-1): nor is the spelling Analyze picks a companion when an importer claims its file, so a
// buffer URI names the same companions whichever of its files are there when Analyze runs. "Lone%2Efrtinputmap" with only the
// input map at the decoded spelling (the buffer not there yet: ResolveUri picks the decoded one) names the as-written spelling
// alone, as it does once the buffer is there; "Plain.frtinputmap", with no escape, names nothing. At 9d39aa49 the picked
// spelling was declared with no claim check: "/Project/M/Lone.frtinputmap" and "/Project/M/Plain.frtinputmap" were companions.
TEST(GltfImporterTest, ABufferUrisPickedSpellingIsNoCompanionWhenAnImporterClaimsItsFile)
{
	const CImporterTree tree("Spellings picked");
	tree.Write("M/Lone.frtinputmap", "version: 1\n");    // an input map at the decoded spelling; no file at the name as written
	tree.Write("M/Plain.frtinputmap", "version: 1\n");   // an input map a buffer URI names with no escape
	tree.Write("M/model.gltf", R"({"asset":{"version":"2.0"},
		"buffers":[
			{"uri":"Lone%2Efrtinputmap","byteLength":1},
			{"uri":"Plain.frtinputmap","byteLength":1}]})");
	ASSERT_NE(FindImporterForFile("Lone.frtinputmap"), nullptr)
		<< "the premise: an importer claims the decoded spelling";
	const SAnalyzeResult result = tree.Analyze("M/model.gltf");
	ASSERT_EQ(result.Status, EImportStatus::Analyzed) << DescribeDiagnostics(result).CStr();
	EXPECT_TRUE(result.Diagnostics.empty()) << DescribeDiagnostics(result).CStr();
	EXPECT_EQ(result.Companions, (std::vector<FString> { "/Project/M/Lone%2Efrtinputmap" }))
		<< "the buffer's spelling no importer claims, as when the buffer is there: never an input map";
	EXPECT_TRUE(GetFileEdges(result, "/Project/M/model.gltf").empty()) << "a buffer names no edge";

	// The buffer at the name as written: ResolveUri picks it now, and the companions are the same.
	tree.Write("M/Lone%2Efrtinputmap", "x");
	const SAnalyzeResult later = tree.Analyze("M/model.gltf");
	ASSERT_EQ(later.Status, EImportStatus::Analyzed) << DescribeDiagnostics(later).CStr();
	EXPECT_EQ(later.Companions, result.Companions);
}

TEST(GltfImporterTest, GlbReadsOnlyTheJsonChunk)
{
	const CImporterTree tree("Glb");
	constexpr FStringLiteral Json = R"({"asset":{"version":"2.0"},"buffers":[{"byteLength":64}],
		"images":[{"name":"Albedo","uri":"albedo.png"}],"meshes":[{"name":"Rock","primitives":[]}]})";
	tree.WriteBinary("Rocks/rock.glb", MakeGlb(Json, 64u));
	const SAnalyzeResult glb = tree.Analyze("Rocks/rock.glb");
	ASSERT_EQ(glb.Status, EImportStatus::Analyzed) << DescribeDiagnostics(glb).CStr();
	EXPECT_EQ(
		GetLabels(glb), (std::vector<FString> { "mesh:#flat", "material:#default", "mesh:Rock", "image:Albedo" }));
	const std::vector<const SEdgeDecl*> files = GetFileEdges(glb, "/Project/Rocks/rock.glb");
	ASSERT_EQ(files.size(), 1u);
	EXPECT_EQ(files[0]->TargetPath, "/Project/Rocks/albedo.png");
	EXPECT_EQ(files[0]->FromSub, MakeSubId("image:Albedo"));
	EXPECT_EQ(
		GetOwnEdges(glb, "/Project/Rocks/rock.glb"),
		(std::vector<SOwnEdge> { { "mesh:#flat", "meshes" }, { "material:#default", "materials" } }));
	EXPECT_TRUE(glb.Companions.empty());         // the BIN chunk is the GLB's own buffer
	EXPECT_FALSE(glb.ContentHash.has_value());   // never read whole, so never hashed

	// Binary glTF under the .gltf extension: read whole (and hashed), the JSON chunk taken from the bytes.
	tree.WriteBinary("Rocks/binary.gltf", MakeGlb(Json, 64u));
	const SAnalyzeResult disguised = tree.Analyze("Rocks/binary.gltf");
	ASSERT_EQ(disguised.Status, EImportStatus::Analyzed) << DescribeDiagnostics(disguised).CStr();
	EXPECT_EQ(GetLabels(disguised), GetLabels(glb));
	EXPECT_TRUE(disguised.ContentHash.has_value());
}

TEST(GltfImporterTest, MalformedDocumentsFailAndKeepTheModelType)
{
	const CImporterTree tree("Malformed");
	tree.Write("broken.gltf", "{ \"asset\": ");
	std::vector<uint8> truncated = MakeGlb(R"({"asset":{"version":"2.0"}})", 16u);
	truncated.resize(GlbHeaderBytes + 4u);
	tree.WriteBinary("truncated.glb", truncated);

	for (const FStringView file : { FStringView("broken.gltf"), FStringView("truncated.glb") })
	{
		SCOPED_TRACE(file.ToStdString());
		const SAnalyzeResult result = tree.Analyze(file);
		EXPECT_EQ(result.Status, EImportStatus::AnalyzeFailed);
		EXPECT_EQ(result.Type, reflect::core_types::Get().Model);
		EXPECT_TRUE(result.SubEntries.empty());
		ASSERT_EQ(CountDiagnostics(result, ESeverity::Error, 0u), 1u) << DescribeDiagnostics(result).CStr();
		EXPECT_EQ(result.Diagnostics[0].Subject, CImporterTree::MountPath(file));
	}
}

// Decisions 9 and 10: the reserved labels are declared first, so a glTF mesh literally named "#flat" and a glTF material
// literally named "#default" each get the collision error and no sub-entry, never the reserved label; a "#"-word cannot
// collide with an unnamed object's "#<index>" label, and an object of another kind may use the word.
TEST(GltfImporterTest, AMeshNamedFlatAndAMaterialNamedDefaultCollideWithTheReservedLabels)
{
	const CImporterTree tree("Reserved");
	tree.Write("reserved.gltf", R"({"asset":{"version":"2.0"},
		"meshes":[{"name":"#flat","primitives":[]},{"primitives":[]},{"name":"#default","primitives":[]}],
		"materials":[{"name":"#default"},{"name":"#flat"}]})");
	const SAnalyzeResult result = tree.Analyze("reserved.gltf");
	ASSERT_EQ(result.Status, EImportStatus::Analyzed) << DescribeDiagnostics(result).CStr();
	EXPECT_EQ(
		GetLabels(result),
		(std::vector<FString> { "mesh:#flat", "material:#default", "mesh:#1", "mesh:#default", "material:#flat" }));
	EXPECT_EQ(FindSubEntry(result, "mesh:#flat")->Type, reflect::core_types::Get().Mesh)
		<< "the reserved entry, not the glTF mesh";
	EXPECT_EQ(FindSubEntry(result, "material:#default")->Type, reflect::core_types::Get().Material);
	ASSERT_EQ(CountDiagnostics(result, ESeverity::Error, 0u), 2u) << DescribeDiagnostics(result).CStr();
	const SDiagnostic* mesh = FindDiagnostic(result, "the mesh 'mesh:#flat' (index 0)");
	ASSERT_NE(mesh, nullptr) << DescribeDiagnostics(result).CStr();
	EXPECT_EQ(mesh->Subject, "/Project/reserved.gltf#mesh:#flat");
	EXPECT_NE(FindDiagnostic(result, "the material 'material:#default' (index 0)"), nullptr)
		<< DescribeDiagnostics(result).CStr();
	EXPECT_EQ(GetIntTag(result.Tags, "MeshCount"), 3);   // the record still counts every glTF object
	EXPECT_EQ(GetIntTag(result.Tags, "MaterialCount"), 2);
}


namespace
{
constexpr FStringLiteral ModelMetaHead = "FormatVersion: 1\nGuid: 4b8d2f6a1c3e4e5f8a9b0c1d2e3f4a5b\n";


// A rules engine over a tree with a glTF at /Project/M/Ship.gltf, its meta (when Meta is not empty: its Settings block)
// and Rules as the project's rule file: the record's AnalyzeStamp as a scan resolves it, and its Analyze.
struct SResolvedModel
{
	SEffectiveFileSettings Settings;
	SAnalyzeResult Result;
	uint64 Stamp = 0u;
};


SResolvedModel ResolveAndAnalyzeModel (FStringView Name, FStringView Rules, FStringView Meta)
{
	const test::rules::CRulesTree tree(Name);
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules(Rules);
	const std::filesystem::path gltf = tree.Tree.ProjectContent() / "M" / "Ship.gltf";
	std::error_code ec;
	std::filesystem::create_directories(gltf.parent_path(), ec);
	EXPECT_TRUE(platform::WriteFileBytes(
		gltf, FStringView(R"({"asset":{"version":"2.0"},"meshes":[{"name":"Hull","primitives":[]}]})").AsBytes()));
	SMetaParseResult meta;
	SFileFacts facts;
	if (!Meta.IsEmpty())
	{
		const FString text = FString(ModelMetaHead.View()) + Meta;
		std::filesystem::path metaPath = gltf;
		metaPath += ".meta";
		EXPECT_TRUE(platform::WriteFileBytes(metaPath, text.AsBytes()));
		ParseMeta(text, meta);
		EXPECT_EQ(meta.State, EMetaParseState::Ok) << text.CStr();
		facts.Meta = &meta.Meta;
	}
	const CMountTable mounts = tree.Resolve();
	CRulesEngine engine(mounts, {});
	std::vector<SDiagnostic> diagnostics;
	const std::shared_ptr<const SScanScope> scope = engine.OpenScope("/Project", diagnostics);
	EXPECT_NE(scope, nullptr) << test::rules::DescribeDiagnostics(diagnostics).CStr();
	SResolvedModel out;
	if (scope == nullptr)
	{
		return out;
	}
	out.Settings = engine.ResolveFile(*scope, "/Project/M/Ship.gltf", facts);
	EXPECT_EQ(out.Settings.Importer, FindImporter("Model.Gltf"));
	if (out.Settings.Importer != nullptr)
	{
		out.Stamp = MakeAnalyzeStamp(out.Settings.Importer->AnalyzeVersion, out.Settings.Settings.AnalyzeHash);
	}
	const SMount* mount = mounts.Find("Project");
	const std::optional<SAnalyzeInput> input =
		mount != nullptr ? SAnalyzeInput::FromMount(*mount, "/Project/M/Ship.gltf") : std::nullopt;
	EXPECT_TRUE(input.has_value());
	if (input.has_value())
	{
		(void)AnalyzeFile(*input, out.Settings, out.Result);
	}
	return out;
}
}


// Decision 11: every frt.GltfSettings field is Analyze-relevant, so a rule edit and a meta edit of Hierarchy (and of
// Tangents and ScaleFactor) each give the record another AnalyzeStamp - the file is analyzed again and the catalog's
// InputsOf moves - while the same effective settings give the same stamp wherever they are set; the importer's
// AnalyzeVersion is M9c's (decision 45: the Embedded flag).
TEST(GltfImporterTest, ARuleEditAndAMetaEditOfEachSettingChangeTheAnalyzeStamp)
{
	const SImporterDesc* importer = FindImporter("Model.Gltf");
	ASSERT_NE(importer, nullptr);
	EXPECT_TRUE(importer->GetSettings()->bAllAnalyzeRelevant);
	EXPECT_EQ(importer->AnalyzeVersion, SGuid::Parse("02a3d75ba6dc45959e787747ffbe5f56").value_or(SGuid {}));

	const SResolvedModel plain = ResolveAndAnalyzeModel("Модель штамп", "FormatVersion: 1\n", "");
	ASSERT_EQ(plain.Result.Status, EImportStatus::Analyzed) << DescribeDiagnostics(plain.Result).CStr();
	EXPECT_EQ(GetLabels(plain.Result), (std::vector<FString> { "mesh:#flat", "material:#default", "mesh:Hull" }));
	const SResolvedModel rule = ResolveAndAnalyzeModel(
		"Модель правило",
		"FormatVersion: 1\nRules:\n  - { Match: \"M/**\", For: Model.Gltf, Settings: { Hierarchy: Preserve } }\n", "");
	const SResolvedModel meta =
		ResolveAndAnalyzeModel("Модель мета", "FormatVersion: 1\n", "Settings:\n  Hierarchy: Preserve\n");
	const SResolvedModel tangents =
		ResolveAndAnalyzeModel("Модель дотичні", "FormatVersion: 1\n", "Settings:\n  Tangents: Import\n");
	const SResolvedModel scale =
		ResolveAndAnalyzeModel("Модель масштаб", "FormatVersion: 1\n", "Settings:\n  ScaleFactor: 0.01\n");
	const SResolvedModel spelled =
		ResolveAndAnalyzeModel("Модель явно", "FormatVersion: 1\n", "Settings:\n  Hierarchy: Flatten\n");
	EXPECT_NE(plain.Settings.Settings.AnalyzeHash, 0u) << "every glTF setting enters the hash, defaults included";
	EXPECT_NE(rule.Stamp, plain.Stamp) << "a rule's Hierarchy";
	EXPECT_NE(meta.Stamp, plain.Stamp) << "a meta's Hierarchy";
	EXPECT_EQ(meta.Stamp, rule.Stamp) << "the same effective settings, wherever they are set";
	EXPECT_NE(tangents.Stamp, plain.Stamp) << "Tangents";
	EXPECT_NE(scale.Stamp, plain.Stamp) << "ScaleFactor";
	EXPECT_NE(scale.Stamp, tangents.Stamp);
	EXPECT_EQ(spelled.Stamp, plain.Stamp) << "the default spelled out is the default";
	EXPECT_EQ(GetLabels(rule.Result), GetLabels(plain.Result))
		<< "Analyze declares the same entries under Preserve (Translate refuses it)";
}


namespace
{
// The builds a record's importer names, as (builder, label) in its order.
std::vector<std::pair<FString, FString>> DescribeBuilds (const SAnalyzeResult& Analysis)
{
	const SImporterDesc* const desc = FindImporter("Model.Gltf");
	EXPECT_NE(desc, nullptr);
	std::vector<SBuildRequest> builds;
	if (desc != nullptr)
	{
		GetImporterBuilds(*desc, Analysis, builds);
	}
	std::vector<std::pair<FString, FString>> described;
	for (const SBuildRequest& build : builds)
	{
		FString label = build.SubId == 0u ? FString("(record)") : FString("(unknown)");
		for (const SSubEntryDecl& sub : Analysis.SubEntries)
		{
			if (sub.SubId == build.SubId)
			{
				label = sub.Label;
			}
		}
		described.emplace_back(FString(build.Builder), std::move(label));
	}
	return described;
}

// Analysis as the build service and the cook reconstruct it from a record: its sub-entries' labels, ids, types and flags.
SAnalyzeResult AsRecorded (const SAnalyzeResult& Analysis)
{
	SAnalyzeResult record;
	record.Type = Analysis.Type;
	record.AssetType = Analysis.AssetType;
	record.Status = Analysis.Status;
	record.Flags = Analysis.Flags;
	for (const SSubEntryDecl& sub : Analysis.SubEntries)
	{
		SSubEntryDecl& copy = record.SubEntries.emplace_back();
		copy.Label = sub.Label;
		copy.SubId = sub.SubId;
		copy.Type = sub.Type;
		copy.Flags = sub.Flags;
	}
	return record;
}
}


TEST(GltfImporterTest, TheBuildsAreTheModelItsFlatMeshAndEveryMaterialButNoImageOrNativeMesh)
{
	const CMountTable mounts = ResolveDemoMounts();
	const SAnalyzeResult duck = AnalyzeAt(mounts, "/Project/Models/Duck/Duck.gltf");
	ASSERT_EQ(duck.Status, EImportStatus::Analyzed) << DescribeDiagnostics(duck).CStr();
	using SBuild = std::pair<FString, FString>;
	EXPECT_EQ(
		DescribeBuilds(duck),
		(std::vector<SBuild> {
			{ "Model", "(record)" },
			{ "Mesh", "mesh:#flat" },
			{ "Material", "material:#default" },
			{ "Material", "material:blinn3-fx" }
		}))
		<< "no build for mesh:LOD3spShape (glTF-native) or image:#0";
	EXPECT_EQ(FStringView(ModelBuilderName), FStringView("Model"));
	EXPECT_EQ(FStringView(MeshBuilderName), FStringView("Mesh"));
	EXPECT_EQ(FStringView(MaterialBuilderName), FStringView("Material"));

	for (const SDemoModel& model : DemoModels)
	{
		SCOPED_TRACE(model.Path.GetData());
		const SAnalyzeResult result = AnalyzeAt(mounts, model.Path);
		const std::vector<SBuild> builds = DescribeBuilds(result);
		EXPECT_EQ(DescribeBuilds(AsRecorded(result)), builds)
			<< "the record as the registry holds it names the same builds";
		ASSERT_EQ(builds.size(), static_cast<size_t>(3 + model.Materials))
			<< "the model, its mesh, its default and each glTF material";
		EXPECT_EQ(builds[0], SBuild("Model", "(record)"));
		EXPECT_EQ(builds[1], SBuild("Mesh", FString(FlatMeshLabel)));
		EXPECT_EQ(builds[2], SBuild("Material", FString(DefaultMaterialLabel)));
		for (size_t i = 3u; i < builds.size(); ++i)
		{
			EXPECT_EQ(builds[i].first, FString("Material"));
			EXPECT_TRUE(builds[i].second.View().StartsWith("material:")) << builds[i].second.CStr();
		}
	}
}

TEST(GltfImporterTest, DemosSixAnalyzeAsBeforeWithNoImageFlaggedEmbedded)
{
	// M9c decision 45 (critic edit 56): Demo's six glTFs reference 79 external images and embed none, so their Analyze results
	// are M9b's (Registry-Demo.txt moves only their six stamp= lines, under Model.Gltf's new AnalyzeVersion): no sub-entry is
	// flagged Embedded, every image: entry is external (its file's edge), and no Texture build is named.
	const CMountTable mounts = ResolveDemoMounts();
	int64 images = 0;
	for (const SDemoModel& model : DemoModels)
	{
		SCOPED_TRACE(model.Path.GetData());
		const SAnalyzeResult result = AnalyzeAt(mounts, model.Path);
		ASSERT_EQ(result.Status, EImportStatus::Analyzed) << DescribeDiagnostics(result).CStr();
		for (const SSubEntryDecl& sub : result.SubEntries)
		{
			EXPECT_FALSE(HasAnyFlags(sub.Flags, ERecordFlags::Embedded)) << sub.Label.CStr();
			if (sub.Label.View().StartsWith("image:"))
			{
				++images;
				EXPECT_TRUE(std::any_of(
					result.Edges.begin(), result.Edges.end(),
					[&] (const SEdgeDecl& Edge) { return Edge.FromSub == sub.SubId; }))
					<< sub.Label.CStr() << " is external";
			}
		}
		for (const auto& [builder, label] : DescribeBuilds(result))
		{
			EXPECT_NE(builder, FString("Texture")) << label.CStr();
		}
	}
	EXPECT_EQ(images, 79);
}

TEST(GltfImporterTest, AnEmbeddedImageABuiltMaterialUsesIsFlaggedAndItsTextureBuildIsNamed)
{
	// M9c decision 45: an image: entry is flagged Embedded when its image is embedded - a `data:` URI Assimp decodes (base64)
	// or a buffer view - and a material that has a build (one Assimp imports, not NoBuild) uses it through a texture slot the
	// intermediate stores (base colour, normal, metallic-roughness, emissive, occlusion); GetBuilds then names a Texture build
	// for it, also over the record as the registry holds it. Not flagged: an external image (its file has a record), an
	// embedded one only a NoBuild material uses, one no material uses, one only an extension's texture uses (clearcoat: no
	// slot of the intermediate), a `data:` URI Assimp holds no bytes of (not base64), and one that is no PNG or JPEG (a KTX2:
	// no texture builds from it).
	constexpr FStringLiteral Json =
		R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],"nodes":[{"mesh":0}],)"
		R"("extensionsUsed":["KHR_materials_clearcoat"],)"
		R"("meshes":[{"primitives":[{"attributes":{"POSITION":0},"material":0}]}],)"
		R"("materials":[{"name":"Drawn","pbrMetallicRoughness":{"baseColorTexture":{"index":0},"metallicRoughnessTexture":{"index":2}},)"
		R"("normalTexture":{"index":1},"occlusionTexture":{"index":5},"emissiveTexture":{"index":7},)"
		R"("extensions":{"KHR_materials_clearcoat":{"clearcoatTexture":{"index":6}}}},)"
		R"({"name":"Undrawn","pbrMetallicRoughness":{"baseColorTexture":{"index":3}}}],)"
		R"("textures":[{"source":0},{"source":1},{"source":2},{"source":3},{"source":4},{"source":5},{"source":6},{"source":7}],)"
		R"("images":[{"name":"Data","uri":"data:image/png;base64,iVBORw0KGgo="},{"name":"View","bufferView":1,"mimeType":"image/png"},)"
		R"({"name":"External","uri":"external.png"},{"name":"NoBuildOnly","uri":"data:image/png;base64,iVBORw0KGgo="},)"
		R"({"name":"Unused","bufferView":1,"mimeType":"image/png"},{"name":"NotBase64","uri":"data:image/png,raw"},)"
		R"({"name":"Coat","uri":"data:image/png;base64,iVBORw0KGgo="},{"name":"Ktx","uri":"data:image/ktx2;base64,AAAAAAAA"}],)"
		R"("accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3"}],)"
		R"("bufferViews":[{"buffer":0,"byteLength":36},{"buffer":0,"byteOffset":36,"byteLength":8}],)"
		R"("buffers":[{"uri":"buffer.bin","byteLength":44}]})";
	const CImporterTree tree("Embedded");
	tree.Write("Модель/embedded.gltf", Json);
	const SAnalyzeResult result = tree.Analyze("Модель/embedded.gltf");
	ASSERT_EQ(result.Status, EImportStatus::Analyzed) << DescribeDiagnostics(result).CStr();
	EXPECT_TRUE(result.Diagnostics.empty()) << DescribeDiagnostics(result).CStr();
	for (const FStringView label : {
		FStringView("image:Data"), FStringView("image:View"), FStringView("image:External"),
		FStringView("image:NoBuildOnly"), FStringView("image:Unused"), FStringView("image:NotBase64"),
		FStringView("image:Coat"), FStringView("image:Ktx")
	})
	{
		const SSubEntryDecl* sub = FindSubEntry(result, label);
		ASSERT_NE(sub, nullptr) << FString(label).CStr();
		EXPECT_EQ(
			HasAnyFlags(sub->Flags, ERecordFlags::Embedded),
			label == FStringView("image:Data") || label == FStringView("image:View"))
			<< FString(label).CStr();
	}
	EXPECT_TRUE(HasAnyFlags(FindSubEntry(result, "material:Undrawn")->Flags, ERecordFlags::NoBuild));
	ASSERT_NE(FindEdgeTo(result, "/Project/Модель/external.png"), nullptr) << "the external image keeps its edge";
	using SBuild = std::pair<FString, FString>;
	const std::vector<SBuild> expected {
		{ "Model", "(record)" },
		{ "Mesh", "mesh:#flat" },
		{ "Material", "material:#default" },
		{ "Material", "material:Drawn" },
		{ "Texture", "image:Data" },
		{ "Texture", "image:View" }
	};
	EXPECT_EQ(DescribeBuilds(result), expected);
	EXPECT_EQ(DescribeBuilds(AsRecorded(result)), expected) << "the record keeps the flag";

	// A .glb holds the same images: the same flags.
	FString glbJson(Json);
	glbJson.ReplaceInline("{\"uri\":\"buffer.bin\",\"byteLength\":44}", "{\"byteLength\":44}");
	tree.WriteBinary("Модель/embedded.glb", MakeGlb(glbJson.View(), 44u));
	const SAnalyzeResult glb = tree.Analyze("Модель/embedded.glb");
	ASSERT_EQ(glb.Status, EImportStatus::Analyzed) << DescribeDiagnostics(glb).CStr();
	EXPECT_EQ(DescribeBuilds(glb), expected);
}

TEST(GltfImporterTest, AGlbsUnusedEmbeddedImageAndOneOnlyANoBuildMaterialUsesGetNoFlagAndNoBuild)
{
	// M9c decision 45 (critic edit 6): a .glb embeds every image; one no material uses and one only a material Assimp drops
	// uses (nothing draws it: NoBuild) keep their entries with no flag and no build - a build would fail the cook, which cooks
	// every built sub-asset (decision 49), since Translate writes no value for them. (The cook of such a model passing is
	// GltfTranslateTest's case: it needs geometry Assimp imports.)
	constexpr FStringLiteral Json =
		R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],"nodes":[{"mesh":0}],)"
		R"("meshes":[{"primitives":[{"attributes":{"POSITION":0},"material":0}]}],)"
		R"("materials":[{"name":"Drawn"},{"name":"Dropped","pbrMetallicRoughness":{"baseColorTexture":{"index":1}}}],)"
		R"("textures":[{"source":0},{"source":1}],)"
		R"("images":[{"name":"Unused","bufferView":1,"mimeType":"image/png"},{"name":"DroppedOnly","bufferView":1,"mimeType":"image/png"}],)"
		R"("accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3"}],)"
		R"("bufferViews":[{"buffer":0,"byteLength":36},{"buffer":0,"byteOffset":36,"byteLength":8}],"buffers":[{"byteLength":44}]})";
	const CImporterTree tree("Embedded");
	tree.WriteBinary("Модель/dropped.glb", MakeGlb(Json, 44u));
	const SAnalyzeResult result = tree.Analyze("Модель/dropped.glb");
	ASSERT_EQ(result.Status, EImportStatus::Analyzed) << DescribeDiagnostics(result).CStr();
	for (const FStringView label : { FStringView("image:Unused"), FStringView("image:DroppedOnly") })
	{
		const SSubEntryDecl* sub = FindSubEntry(result, label);
		ASSERT_NE(sub, nullptr) << FString(label).CStr();
		EXPECT_FALSE(HasAnyFlags(sub->Flags, ERecordFlags::Embedded)) << FString(label).CStr();
	}
	EXPECT_TRUE(HasAnyFlags(FindSubEntry(result, "material:Dropped")->Flags, ERecordFlags::NoBuild));
	using SBuild = std::pair<FString, FString>;
	EXPECT_EQ(
		DescribeBuilds(result),
		(std::vector<SBuild> {
			{ "Model", "(record)" },
			{ "Mesh", "mesh:#flat" },
			{ "Material", "material:#default" },
			{ "Material", "material:Drawn" }
		}));
}

TEST(GltfImporterTest, AMaterialWhoseLabelCollidesHasNoEntryAndSoNoBuild)
{
	// "a", "a", "a#2": the third's label is the second's, so Analyze declares no entry for it, and no build is named for it.
	// One mesh draws all three, so Assimp would import each (none is flagged NoBuild).
	const CImporterTree tree("Builds");
	tree.Write(
		"Модель/collide.gltf",
		R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],"nodes":[{"mesh":0}],)"
		R"("meshes":[{"primitives":[{"attributes":{},"material":0},{"attributes":{},"material":1},{"attributes":{},"material":2}]}],)"
		R"("materials":[{"name":"a"},{"name":"a"},{"name":"a#2"}]})");
	const SAnalyzeResult result = tree.Analyze("Модель/collide.gltf");
	ASSERT_EQ(result.Status, EImportStatus::Analyzed);
	using SBuild = std::pair<FString, FString>;
	EXPECT_EQ(
		DescribeBuilds(result),
		(std::vector<SBuild> {
			{ "Model", "(record)" },
			{ "Mesh", "mesh:#flat" },
			{ "Material", "material:#default" },
			{ "Material", "material:a" },
			{ "Material", "material:a#2" }
		}));
}

TEST(GltfImporterTest, AMaterialAssimpDoesNotImportKeepsItsEntryFlaggedNoBuildAndHasNoBuild)
{
	// Materials A, B, C; node 0 draws C and node 1 draws A, nothing draws B: Assimp retrieves [C, A] (decision 10's replay,
	// GltfAssimpMaterialOrder) and never imports B, so B keeps its entry, flagged NoBuild, and no build is named for it - also
	// over the record as the registry holds it, which keeps the flag.
	const CImporterTree tree("Builds");
	tree.Write(
		"Модель/unused.gltf",
		R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0,1]}],)"
		R"("nodes":[{"mesh":0},{"mesh":1}],"meshes":[{"primitives":[{"attributes":{},"material":2}]},{"primitives":[{"attributes":{},"material":0}]}],)"
		R"("materials":[{"name":"A"},{"name":"B"},{"name":"C"}]})");
	const SAnalyzeResult result = tree.Analyze("Модель/unused.gltf");
	ASSERT_EQ(result.Status, EImportStatus::Analyzed) << DescribeDiagnostics(result).CStr();
	for (const FStringView label : {
		FStringView("material:A"), FStringView("material:B"), FStringView("material:C"),
		FStringView(DefaultMaterialLabel)
	})
	{
		const SSubEntryDecl* sub = FindSubEntry(result, label);
		ASSERT_NE(sub, nullptr) << FString(label).CStr();
		EXPECT_EQ(HasAnyFlags(sub->Flags, ERecordFlags::NoBuild), label == FStringView("material:B"))
			<< FString(label).CStr();
	}
	using SBuild = std::pair<FString, FString>;
	const std::vector<SBuild> expected {
		{ "Model", "(record)" },
		{ "Mesh", "mesh:#flat" },
		{ "Material", "material:#default" },
		{ "Material", "material:A" },
		{ "Material", "material:C" }
	};
	EXPECT_EQ(DescribeBuilds(result), expected) << "no build for material:B";
	EXPECT_EQ(DescribeBuilds(AsRecorded(result)), expected) << "the record keeps the flag";
}

// Decision 21 (the G1 amendment): the record's edges to its own sub-assets are its model's import table - mesh:#flat, each
// material Assimp imports, in Assimp's order (C, then A; none to the NoBuild B, nor to a material whose label collides and so
// has no entry), the default - and a meta's SubAssets.Remap of a material drops that material's edge (its sub-entry's own
// Remap edge names the target; the record's other edges stay), as the Types filter's removal of the materials drops theirs.
TEST(GltfImporterTest, TheRecordsEdgesToItsOwnSubAssetsAreItsModelsImportsAndARemapOrTheTypesFilterDropsOne)
{
	const CImporterTree tree("Imports");
	tree.Write(
		"Модель/unused.gltf",
		R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0,1]}],)"
		R"("nodes":[{"mesh":0},{"mesh":1}],"meshes":[{"primitives":[{"attributes":{},"material":2}]},{"primitives":[{"attributes":{},"material":0}]}],)"
		R"("materials":[{"name":"A"},{"name":"B"},{"name":"C"}]})");
	constexpr FStringLiteral Path = "/Project/Модель/unused.gltf";
	const SAnalyzeResult result = tree.Analyze("Модель/unused.gltf");
	ASSERT_EQ(result.Status, EImportStatus::Analyzed) << DescribeDiagnostics(result).CStr();
	EXPECT_EQ(
		GetOwnEdges(result, Path),
		(std::vector<SOwnEdge> {
			{ "mesh:#flat", "meshes" },
			{ "material:C", "materials.2" },
			{ "material:A", "materials.0" },
			{ "material:#default", "materials" }
		}))
		<< "Assimp's order; B is NoBuild";
	EXPECT_TRUE(GetFileEdges(result, Path).empty());

	// "a", "a", "a#2", all drawn: the second is labelled "a#2", so the third, named "a#2", has no entry and no edge.
	tree.Write(
		"Модель/collide.gltf",
		R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],"nodes":[{"mesh":0}],)"
		R"("meshes":[{"primitives":[{"attributes":{},"material":0},{"attributes":{},"material":1},{"attributes":{},"material":2}]}],)"
		R"("materials":[{"name":"a"},{"name":"a"},{"name":"a#2"}]})");
	EXPECT_EQ(
		GetOwnEdges(tree.Analyze("Модель/collide.gltf"), "/Project/Модель/collide.gltf"),
		(std::vector<SOwnEdge> {
			{ "mesh:#flat", "meshes" },
			{ "material:a", "materials.0" },
			{ "material:a#2", "materials.1" },
			{ "material:#default", "materials" }
		}));

	// C remapped in the meta: its edge goes, the Remap edge from its sub-entry names the target, the others stay.
	const CMountTable mounts = tree.Resolve();
	const std::optional<SAnalyzeInput> input = SAnalyzeInput::FromMount(*mounts.Find("Project"), Path);
	ASSERT_TRUE(input.has_value());
	constexpr FStringLiteral Target = "1c7e0a9b33d24f1e9a6b0c1d2e3f4a5b";
	SMetaParseResult meta;
	ParseMeta(
		FString::Format(
			"FormatVersion: 1\nGuid: 4b8d2f6a1c3e4e5f8a9b0c1d2e3f4a5b\nSubAssets:\n  Remap:\n    \"material:C\": {{ $asset: {} }}\n",
			Target),
		meta);
	ASSERT_EQ(meta.State, EMetaParseState::Ok);
	SAnalyzeResult remapped = result;
	ApplySubAssetOverrides(remapped, *input, meta.Meta, "Content/Модель/unused.gltf.meta");
	EXPECT_EQ(
		GetOwnEdges(remapped, Path),
		(std::vector<SOwnEdge> {
			{ "mesh:#flat", "meshes" },
			{ "material:A", "materials.0" },
			{ "material:#default", "materials" }
		}));
	const auto remap = std::find_if(
		remapped.Edges.begin(), remapped.Edges.end(),
		[] (const SEdgeDecl& Edge) { return Edge.FieldPath == "SubAssets.Remap.material:C"; });
	ASSERT_NE(remap, remapped.Edges.end());
	EXPECT_EQ(remap->FromSub, MakeSubId("material:C"));
	EXPECT_EQ(remap->Target, (SAssetId { *SGuid::Parse(Target), 0u }));
	EXPECT_EQ(remap->Flags, EDepFlags::Hard | EDepFlags::Declared);

	// The Types filter without frt.Material: the materials' edges go with their sub-entries; the mesh's stays.
	SAnalyzeResult filtered = result;
	RemoveSubEntries(filtered, Path, [] (reflect::TypeId Type) { return Type != reflect::core_types::Get().Material; });
	EXPECT_EQ(GetOwnEdges(filtered, Path), (std::vector<SOwnEdge> { { "mesh:#flat", "meshes" } }));
}

// A Remap replaces only a material the model imports (decision 16: the Model builder asks for its materials' labels alone):
// a Remap of mesh:#flat, which the builder imports whatever a Remap says, or of the NoBuild B, which it does not import,
// leaves the record's own edges as they are and pins nothing - its edge is Declared without Hard - while C's, beside them,
// replaces C's edge and is Hard. (Before, a Remap of the mesh dropped the mesh's edge, so such a model was requested
// without its mesh, and one of B pinned a target nothing imports.)
TEST(GltfImporterTest, ARemapOfItsMeshOrOfAMaterialAssimpDoesNotImportReplacesNoEdgeAndPinsNothing)
{
	const CImporterTree tree("Remap Kinds");
	tree.Write(
		"Модель/unused.gltf",
		R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0,1]}],)"
		R"("nodes":[{"mesh":0},{"mesh":1}],"meshes":[{"primitives":[{"attributes":{},"material":2}]},{"primitives":[{"attributes":{},"material":0}]}],)"
		R"("materials":[{"name":"A"},{"name":"B"},{"name":"C"}]})");
	constexpr FStringLiteral Path = "/Project/Модель/unused.gltf";
	const SAnalyzeResult result = tree.Analyze("Модель/unused.gltf");
	ASSERT_EQ(result.Status, EImportStatus::Analyzed) << DescribeDiagnostics(result).CStr();
	const CMountTable mounts = tree.Resolve();
	const std::optional<SAnalyzeInput> input = SAnalyzeInput::FromMount(*mounts.Find("Project"), Path);
	ASSERT_TRUE(input.has_value());
	constexpr FStringLiteral Target = "1c7e0a9b33d24f1e9a6b0c1d2e3f4a5b";
	constexpr FStringLiteral Other = "2d8f1b0c44e34a2f8b7c1d2e3f4a5b6c";
	SMetaParseResult meta;
	ParseMeta(
		FString::Format(
			"FormatVersion: 1\nGuid: 4b8d2f6a1c3e4e5f8a9b0c1d2e3f4a5b\nSubAssets:\n  Remap:\n"
			"    \"mesh:#flat\": {{ $asset: {} }}\n    \"material:B\": {{ $asset: {} }}\n    \"material:C\": {{ $asset: {} }}\n",
			Other, Other, Target),
		meta);
	ASSERT_EQ(meta.State, EMetaParseState::Ok);
	SAnalyzeResult remapped = result;
	ApplySubAssetOverrides(remapped, *input, meta.Meta, "Content/Модель/unused.gltf.meta");
	EXPECT_TRUE(remapped.Diagnostics.empty()) << DescribeDiagnostics(remapped).CStr();
	EXPECT_EQ(
		GetOwnEdges(remapped, Path),
		(std::vector<SOwnEdge> {
			{ "mesh:#flat", "meshes" },
			{ "material:A", "materials.0" },
			{ "material:#default", "materials" }
		}))
		<< "the mesh's edge stays; C's goes; B never had one";
	const auto remapOf = [&] (FStringView Label) -> const SEdgeDecl*
	{
		const FString field = FString::Format("SubAssets.Remap.{}", Label);
		const auto found = std::find_if(
			remapped.Edges.begin(), remapped.Edges.end(),
			[&] (const SEdgeDecl& Edge) { return Edge.FieldPath == field.View(); });
		return found != remapped.Edges.end() ? &*found : nullptr;
	};
	for (const FStringView label : { FStringView("mesh:#flat"), FStringView("material:B") })
	{
		const SEdgeDecl* edge = remapOf(label);
		ASSERT_NE(edge, nullptr) << FString(label).CStr();
		EXPECT_EQ(edge->FromSub, MakeSubId(label));
		EXPECT_EQ(edge->Target, (SAssetId { *SGuid::Parse(Other), 0u }));
		EXPECT_EQ(edge->Flags, EDepFlags::Declared)
			<< FString(label).CStr() << ": nothing imports it, so nothing loads its target";
	}
	const SEdgeDecl* c = remapOf("material:C");
	ASSERT_NE(c, nullptr);
	EXPECT_EQ(c->Flags, EDepFlags::Hard | EDepFlags::Declared) << "the model imports the target in C's place";
}
