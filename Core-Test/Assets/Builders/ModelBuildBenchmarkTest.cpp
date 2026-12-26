// The Translate step's and the Mesh builder's rates (Assets/Pipeline/Importers/GltfTranslate.h, Builders/MeshBuilder.h; M9a
// decisions 18, 20, 58, 59; piece K9b): a synthetic glTF of 200,704 vertices (a 448 x 448 grid over a gently curved sheet,
// with normals and uvs, one material; its JSON and its buffer written by the test, in memory) translated in-process through
// the Model.Gltf importer's Translate (Assimp with today's flags through the recording I/O, then the model kernel, into the
// intermediate; no build service, no DDC), then built by the Mesh builder from that intermediate (ComputeMeshDerived and the
// cooked mesh). One untimed warm-up pass, then the median of 5. Figures: TranslateMsPerMVertex and MeshBuildMsPerMVertex,
// milliseconds per million vertices. No design target: §5.11 has no model row. Dev only (Release registers no builder and
// skips); Debug runs one pass of a fifth of the vertices (FixtureSize) and judges nothing; it never joins the nightly
// (decision 58) and RelativePerf never judges it.
//
// Guards (Development), by decision 59's rule, from the orchestrator's runs on the stage-1 tip f2a4da2a on 2026-12-03 (no
// build running, the ASUS ITERHPGen crash loop active): ten runs of the test alone (CCD0, high priority) 600-714 ms/Mvert
// for Translate and 103-128 for Mesh, three whole Development Core-Test runs 653-736 and 107-119. max(2x the largest
// alone, 2x the median whole-suite, 1.25x the largest whole-suite) gives 1428 and 256: 1500 and 300. Re-derived at the
// merge from the runs on ae450903 on 2026-12-09 (the same method, the crash loop active again): alone 609-690 and
// 104-126 ms/Mvert, whole-suite 644-735 and 108-110; the formula gives 1379 and 253, so both guards hold unchanged.
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <vector>

#include "TestCommon.h"
#include "Assets/BenchmarkBudget.h"
#include "Assets/Builders/ModelBuildTestSupport.h"

#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/Builders/MeshBuilder.h"
#include "Assets/Pipeline/Builders/ModelIntermediate.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Assets/Pipeline/Importers/GltfLabels.h"
#include "BuildConfig.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::models;
using bench::CheckBudget;
using bench::SBudget;


TEST(ModelBuildBenchmarkTest, TranslatesAndBuildsAMeshOfTwoHundredThousandVerticesAtAFixedRate)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the Translate step and the Mesh builder are dev-only: Release builds no asset";
#else
	constexpr const char* Prefix = "[models]";
	const uint32 side = FRT_BUILD_DEBUG ? 200u : 448u;   // Debug: about a fifth of the vertices (FixtureSize's rule)
	SGltfDesc desc;
	desc.Materials.resize(1u);
	desc.Materials[0].Name = "Sheet";
	desc.Meshes.push_back({ MakeGrid(side, 0) });
	std::vector<uint8> buffer;
	const FString json = WriteGltfJson(desc, buffer);
	const std::vector<uint8> source(json.View().AsBytes().begin(), json.View().AsBytes().end());
	const double mvertices = static_cast<double>(side) * side / 1e6;

	const IAssetImporter* const importer = FindAssetImporter("Model.Gltf");
	ASSERT_NE(importer, nullptr);
	const IAssetBuilder& mesh = GetMeshBuilder();
	const SAssetId id { *SGuid::Parse("6f7a8b9c0d1e42f3a4b5c6d7e8f90a1b"), 0u };
	std::vector<uint8> intermediate;
	const auto translate = [&] ()
	{
		CDirectContext context(source, "/Project/Bench/Sheet.gltf", id);
		context.Files["/Project/Bench/buffer.bin"] = buffer;
		SBuildOutputs outputs;
		const auto start = std::chrono::steady_clock::now();
		const EBuildResult result = importer->Translate(context, SResolvedSettings {}, outputs);
		const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
		EXPECT_EQ(result, EBuildResult::Ok) << context.DescribeDiagnostics().CStr();
		if (result == EBuildResult::Ok && outputs.Values.size() == 1u)
		{
			intermediate = std::move(outputs.Values[0].Bytes);
		}
		return ms;
	};
	const auto build = [&] ()
	{
		CDirectContext context(
			{}, "/Project/Bench/Sheet.gltf#mesh:#flat", SAssetId { id.Guid, MakeSubId(FlatMeshLabel) });
		context.Intermediate = intermediate;
		SBuildOutputs outputs;
		const auto start = std::chrono::steady_clock::now();
		const EBuildResult result = mesh.Build(context, SResolvedSettings {}, outputs);
		const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
		EXPECT_EQ(result, EBuildResult::Ok) << context.DescribeDiagnostics().CStr();
		EXPECT_EQ(outputs.Values.size(), 4u);
		return ms;
	};

	const uint32 passes = FRT_BUILD_DEBUG ? 1u : 5u;
	if constexpr (!FRT_BUILD_DEBUG)
	{
		(void)translate();   // warm-up: the allocator's pages and the code
		(void)build();
	}
	std::vector<double> translateTimes;
	std::vector<double> buildTimes;
	for (uint32 i = 0u; i < passes; ++i)
	{
		translateTimes.push_back(translate());
		buildTimes.push_back(build());
	}
	ASSERT_FALSE(intermediate.empty());
	SModelIntermediate read;
	FString error;
	ASSERT_TRUE(ReadModelIntermediate(intermediate, read, error)) << error.CStr();
	EXPECT_EQ(read.VertexCount, side * side)
		<< "the grid's vertices, each one kept (no two share a position, uv and normal)";
	std::sort(translateTimes.begin(), translateTimes.end());
	std::sort(buildTimes.begin(), buildTimes.end());
	const double translateMedian = translateTimes[translateTimes.size() / 2u];
	const double buildMedian = buildTimes[buildTimes.size() / 2u];
	std::printf(
		"%s %u vertices (%.3f M) a pass; Translate %.1f .. %.1f ms, Mesh %.1f .. %.1f ms\n", Prefix, side * side,
		mvertices, translateTimes.front(), translateTimes.back(), buildTimes.front(), buildTimes.back());
	// Development guards (decision 59; the readings are in the header).
	CheckBudget(
		Prefix, "TranslateMsPerMVertex", translateMedian / mvertices, SBudget { -1.0, -1.0, -1.0, 1500.0 }, "ms/Mvert",
		"", !FRT_BUILD_DEBUG);
	CheckBudget(
		Prefix, "MeshBuildMsPerMVertex", buildMedian / mvertices, SBudget { -1.0, -1.0, -1.0, 300.0 }, "ms/Mvert", "",
		!FRT_BUILD_DEBUG);
#endif
}
