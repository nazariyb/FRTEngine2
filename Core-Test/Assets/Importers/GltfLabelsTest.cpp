// The labels of a glTF's sub-assets and Assimp's material order (Assets/Pipeline/Importers/GltfLabels.h; AssetManager-Design
// §3.2, §14.3 step 2; M9a decisions 9, 10; piece S0b). Invariants:
// - a glTF material's label is Analyze's (`material:<name>` with its JSON escapes decoded, `material:#<index>` unnamed,
//   `#2`, `#3` for the second and third use of a label in document order), and the reserved labels are `mesh:#flat` and
//   `material:#default`;
// - Assimp's material index follows its glTF importer's retrieval order, not the document's: the default scene (`scene`,
//   else the first) depth first, a node's children before its own mesh, each node and mesh once, each mesh's primitives'
//   materials in order, then every skin's joints and every animation channel's target node; a material none of those
//   reaches is not imported; Assimp's appended default is index Order.size(), labelled `material:#default`;
// - on the six committed Demo glTFs, read in place and read-only: Sponza's order is [0, 3, 1, 4, ..., 12, 2, 13, ..., 24]
//   (its labels by Assimp index #0, #3, #1, #4, ..., then #default), each other model's is [0];
// - synthetic documents: an unreferenced material, references out of document order, a child node whose mesh comes before
//   its parent's, a material reached only through a skin's joint or an animation's target, a second scene that is not the
//   default.
// A dev pipeline function, but pure and compiled everywhere: every case runs in every configuration.
#include <gtest/gtest.h>

#include <numeric>
#include <optional>
#include <vector>

#include "ImporterTestUtils.h"

#include "Assets/Pipeline/GltfParse.h"
#include "Assets/Pipeline/Importers/GltfLabels.h"
#include "Platform/FileSystem.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::importers;


namespace
{
TGltfDataPtr Parse (FStringView Json)
{
	FString error;
	TGltfDataPtr data = ParseGltfJson(std::span<const uint8>(reinterpret_cast<const uint8*>(Json.GetData()), Json.Len()), &error);
	EXPECT_TRUE(data) << error.CStr();
	return data;
}

// A Demo glTF's JSON, read in place (never written).
TGltfDataPtr ParseDemoModel (FStringView MountPath)
{
	const CMountTable mounts = ResolveDemoMounts();
	const std::optional<SAnalyzeInput> input = SAnalyzeInput::FromMount(*mounts.Find("Project"), MountPath);
	EXPECT_TRUE(input.has_value()) << FString(MountPath).CStr();
	if (!input.has_value())
	{
		return nullptr;
	}
	const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(input->Path);
	EXPECT_TRUE(bytes.has_value()) << FString(MountPath).CStr();
	if (!bytes.has_value())
	{
		return nullptr;
	}
	FString error;
	TGltfDataPtr data = ParseGltfJson(*bytes, &error);
	EXPECT_TRUE(data) << error.CStr();
	return data;
}

std::vector<FString> LabelsByAssimpIndex (const cgltf_data& Data)
{
	const std::vector<uint32> order = GltfAssimpMaterialOrder(Data);
	std::vector<FString> labels;
	for (uint32 i = 0u; i <= order.size(); ++i)
	{
		labels.push_back(GltfMaterialLabelOfAssimpIndex(Data, order, i));
	}
	return labels;
}
}


TEST(GltfLabelsTest, AMaterialsLabelIsAnalyzesAndTheReservedLabelsAreFixed)
{
	EXPECT_EQ(FStringView(FlatMeshLabel), "mesh:#flat");
	EXPECT_EQ(FStringView(DefaultMaterialLabel), "material:#default");
	const TGltfDataPtr data = Parse(R"({"asset":{"version":"2.0"},
		"materials":[{"name":"Body"},{},{"name":"Body"},{"name":"Arm\/Left é"},{"name":"#default"},{"name":"Body"},{"name":""},
			{"name":"😀"}]})");
	ASSERT_TRUE(data);
	const std::vector<FString> labels = GltfMaterialLabels(*data);
	EXPECT_EQ(labels, (std::vector<FString> { "material:Body", "material:#1", "material:Body#2", "material:Arm/Left é", "material:#default",
		"material:Body#3", "material:#6", "material:\xF0\x9F\x98\x80" }));
	for (uint32 i = 0u; i < labels.size(); ++i)
	{
		EXPECT_EQ(GltfMaterialLabel(*data, i), labels[i]) << i;
	}
	EXPECT_TRUE(GltfMaterialLabel(*data, 8u).IsEmpty()) << "past the document's materials";

	// The order: no node reaches a material, so Assimp imports none, and its default is index 0.
	const std::vector<uint32> order = GltfAssimpMaterialOrder(*data);
	EXPECT_TRUE(order.empty());
	EXPECT_EQ(GltfMaterialLabelOfAssimpIndex(*data, order, 0u), "material:#default");
	EXPECT_TRUE(GltfMaterialLabelOfAssimpIndex(*data, order, 1u).IsEmpty());

	// The decoder: escapes, a surrogate pair as one character, an unpaired surrogate as U+FFFD with the flag.
	bool bReplaced = true;
	EXPECT_EQ(DecodeGltfJsonString(R"(a\/bé\n)", bReplaced), "a/b\xC3\xA9\n");
	EXPECT_FALSE(bReplaced);
	EXPECT_EQ(DecodeGltfJsonString(R"(lone \ud83d!)", bReplaced), "lone \xEF\xBF\xBD!");
	EXPECT_TRUE(bReplaced);
	EXPECT_TRUE(DecodeGltfJsonString(nullptr, bReplaced).IsEmpty());
	EXPECT_FALSE(bReplaced);
}

TEST(GltfLabelsTest, TheAssimpOrderOfEveryDemoModelIsItsRetrievalOrder)
{
	struct SDemoModel
	{
		const char* Path;
		std::vector<FString> Labels;   // by Assimp index, the appended default last
	};
	std::vector<FString> sponza;
	const uint32 sponzaOrder[] = { 0u, 3u, 1u, 4u, 5u, 6u, 7u, 8u, 9u, 10u, 11u, 12u, 2u, 13u, 14u, 15u, 16u, 17u, 18u, 19u, 20u, 21u, 22u, 23u, 24u };
	for (const uint32 index : sponzaOrder)
	{
		sponza.push_back(FString::Format("material:#{}", index));
	}
	sponza.push_back("material:#default");
	const SDemoModel models[] = {
		{ "/Project/Models/Cube/Cube.gltf", { "material:Cube", "material:#default" } },
		{ "/Project/Models/Duck/Duck.gltf", { "material:blinn3-fx", "material:#default" } },
		{ "/Project/Models/Fox/Fox.gltf", { "material:fox_material", "material:#default" } },
		{ "/Project/Models/Lantern/Lantern.gltf", { "material:LanternPost_Mat", "material:#default" } },
		{ "/Project/Models/Skull/scene.gltf", { "material:defaultMat", "material:#default" } },
		{ "/Project/Models/Sponza/Sponza.gltf", sponza },
	};
	for (const SDemoModel& model : models)
	{
		SCOPED_TRACE(model.Path);
		const TGltfDataPtr data = ParseDemoModel(model.Path);
		ASSERT_TRUE(data);
		EXPECT_EQ(LabelsByAssimpIndex(*data), model.Labels);
	}
	const TGltfDataPtr data = ParseDemoModel("/Project/Models/Sponza/Sponza.gltf");
	ASSERT_TRUE(data);
	EXPECT_EQ(GltfAssimpMaterialOrder(*data), std::vector<uint32>(std::begin(sponzaOrder), std::end(sponzaOrder)));
}

TEST(GltfLabelsTest, TheAssimpOrderReplaysTheRetrievalsOfSyntheticDocuments)
{
	// An unreferenced material, and references out of document order: C, then A; B is not imported.
	{
		const TGltfDataPtr data = Parse(R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],
			"nodes":[{"mesh":0}],
			"meshes":[{"primitives":[{"attributes":{},"material":2},{"attributes":{}},{"attributes":{},"material":0},{"attributes":{},"material":2}]}],
			"materials":[{"name":"A"},{"name":"B"},{"name":"C"}]})");
		ASSERT_TRUE(data);
		EXPECT_EQ(GltfAssimpMaterialOrder(*data), (std::vector<uint32> { 2u, 0u }));
		EXPECT_EQ(LabelsByAssimpIndex(*data), (std::vector<FString> { "material:C", "material:A", "material:#default" }));
	}
	// A child node's mesh before its parent's, each mesh once (mesh 0 is drawn by nodes 0 and 3), and no "scene": the
	// first scene. (cgltf refuses a node with two parents, so every node of a parsed document has one at most.)
	{
		const TGltfDataPtr data = Parse(R"({"asset":{"version":"2.0"},"scenes":[{"nodes":[0,1]}],
			"nodes":[{"mesh":0,"children":[2]},{"mesh":1,"children":[3]},{"mesh":2},{"mesh":0}],
			"meshes":[{"primitives":[{"attributes":{},"material":0}]},{"primitives":[{"attributes":{},"material":1}]},
				{"primitives":[{"attributes":{},"material":2}]}],
			"materials":[{},{},{}]})");
		ASSERT_TRUE(data);
		EXPECT_EQ(GltfAssimpMaterialOrder(*data), (std::vector<uint32> { 2u, 0u, 1u }));
	}
	// Materials reached only through a skin's joint and an animation channel's target node, after the scene's, in that
	// order; the skin's skeleton is no retrieval.
	{
		const TGltfDataPtr data = Parse(R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],
			"nodes":[{"mesh":0},{"mesh":1},{"mesh":2},{"mesh":3}],
			"meshes":[{"primitives":[{"attributes":{},"material":1}]},{"primitives":[{"attributes":{},"material":0}]},
				{"primitives":[{"attributes":{},"material":2}]},{"primitives":[{"attributes":{},"material":3}]}],
			"materials":[{"name":"Joint"},{"name":"Scene"},{"name":"Animated"},{"name":"Skeleton"}],
			"skins":[{"joints":[1],"skeleton":3}],
			"accessors":[{"componentType":5126,"count":1,"type":"SCALAR"},{"componentType":5126,"count":1,"type":"VEC3"}],
			"animations":[{"samplers":[{"input":0,"output":1}],"channels":[{"sampler":0,"target":{"node":2,"path":"translation"}}]}]})");
		ASSERT_TRUE(data);
		EXPECT_EQ(GltfAssimpMaterialOrder(*data), (std::vector<uint32> { 1u, 0u, 2u }));
		EXPECT_EQ(LabelsByAssimpIndex(*data), (std::vector<FString> { "material:Scene", "material:Joint", "material:Animated",
			"material:#default" }));
	}
	// A second scene that is not the default: only the default scene's nodes are retrieved.
	{
		const TGltfDataPtr data = Parse(R"({"asset":{"version":"2.0"},"scene":1,"scenes":[{"nodes":[0]},{"nodes":[1]}],
			"nodes":[{"mesh":0},{"mesh":1}],
			"meshes":[{"primitives":[{"attributes":{},"material":0}]},{"primitives":[{"attributes":{},"material":1}]}],
			"materials":[{"name":"First"},{"name":"Second"}]})");
		ASSERT_TRUE(data);
		EXPECT_EQ(GltfAssimpMaterialOrder(*data), (std::vector<uint32> { 1u }));
		EXPECT_EQ(LabelsByAssimpIndex(*data), (std::vector<FString> { "material:Second", "material:#default" }));
	}
	// A deep chain of nodes (no recursion in the replay): the leaf's mesh first.
	{
		FString nodes;
		constexpr uint32 Depth = 5000u;
		for (uint32 i = 0u; i < Depth; ++i)
		{
			nodes += i + 1u < Depth ? FString::Format("{{\"mesh\":{},\"children\":[{}]}},", i % 2u, i + 1u) : FString::Format("{{\"mesh\":{}}}", i % 2u);
		}
		const FString json = FString::Format(R"({{"asset":{{"version":"2.0"}},"scenes":[{{"nodes":[0]}}],"nodes":[{}],
			"meshes":[{{"primitives":[{{"attributes":{{}},"material":0}}]}},{{"primitives":[{{"attributes":{{}},"material":1}}]}}],
			"materials":[{{}},{{}}]}})", nodes);
		const TGltfDataPtr data = Parse(json);
		ASSERT_TRUE(data);
		EXPECT_EQ(GltfAssimpMaterialOrder(*data), (std::vector<uint32> { (Depth - 1u) % 2u, Depth % 2u }));
	}
}
