// Cooked mesh bytes are today's vertex data (AssetManager-Design §16.2 M9a "cooked mesh bytes == today's vertex data", §11.3,
// §17 R3; M9a decisions 18-20; piece K9b). Invariant: every Demo glTF's mesh:#flat, built through the real CBuildService
// (the Model.Gltf importer's Translate step, then the Mesh builder) from the checkout's Templates/Demo read in place and
// read-only into a DDC of the test's own, has chunks whose raw bytes hash to MeshKernel-Demo.txt's vb, ib and rt (K9a's
// frozen record of the runtime's import and EnsureModel's CPU part before the model kernel existed), and a Header whose
// counts, sections and stats - read back through ReadCookedMesh - give the line's sec and stats. First one model at a time;
// then three more times with the service's pool at full width and the six meshes scheduled together, so their Translate
// steps run on several workers at once (decision 18: one Assimp::Importer per call, no logger): each run translates each
// glTF exactly once and every chunk is the golden's again.
// Development and Debug (Release builds no asset); over the ~2 s rule by design: §16.2's proof on real content, Sponza's
// 192k vertices translated four times (the figure is printed). Joins REGISTRY_GATE_TESTS in K9's merge.
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <optional>
#include <thread>
#include <vector>

#include "Assets/Builders/ModelBuildTestSupport.h"

#include "Assets/Pipeline/Importers/GltfLabels.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::models;


TEST(MeshBuilderGoldenTest, EveryDemoModelsMeshBuildsToItsKernelGoldenLineOneAtATimeAndSixAtOnce)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the Mesh builder and the build service are dev tools: Release builds no asset";
#else
	const auto start = std::chrono::steady_clock::now();
	std::vector<SKernelGoldenLine> golden = ReadKernelGoldenModels();
	std::erase_if(golden, [] (const SKernelGoldenLine& Line) { return Line.bMaterial; });
	ASSERT_EQ(golden.size(), 6u) << "MeshKernel-Demo.txt's six Demo models (K9a's golden; decision 62: all six import)";

	const uint32 threads = (std::max)(2u, std::thread::hardware_concurrency());
	CDemoInPlace demo("Сітка 网格", threads);
	ASSERT_TRUE(demo.bReady) << "Demo's registry in place";
	std::vector<SAssetId64> meshes;
	for (const SKernelGoldenLine& line : golden)
	{
		const std::optional<SAssetId64> mesh = demo.Find(FString::Format("{}#{}", line.Model, FlatMeshLabel).View());
		ASSERT_TRUE(mesh.has_value()) << line.Model.CStr() << " has no " << FStringView(FlatMeshLabel).ToStdString();
		meshes.push_back(*mesh);
	}
	// Each model's vertices from the first run that gave the golden's: a later run's wrong ones are described against them.
	std::vector<std::vector<uint8>> goldenVertices(golden.size());
	const auto check = [&] (CBuildService& Service, const CDerivedDataCache& Cache, FStringView Run)
	{
		for (size_t i = 0u; i < golden.size(); ++i)
		{
			FString counts;
			std::vector<std::vector<uint8>> values = CDemoInPlace::ValuesOf(Service, meshes[i], Cache);
			const FString contents = MeshContentsOf(values, &counts);
			EXPECT_EQ(contents, golden[i].Contents)
				<< FString(Run).CStr() << ": " << golden[i].Model.CStr()
				<< "'s cooked mesh is not the golden's; its vertices: "
				<< (values.size() > 1u && !goldenVertices[i].empty()
					? DescribeByteDifference(values[1], goldenVertices[i], sizeof(graphics::SVertex)).CStr()
					: "nothing to compare with");
			if (values.size() > 1u && goldenVertices[i].empty() && contents == golden[i].Contents)
			{
				goldenVertices[i] = std::move(values[1]);
			}
			EXPECT_TRUE(golden[i].Counts.View().StartsWith(counts.View()))
				<< FString(Run).CStr() << ": " << golden[i].Model.CStr() << ": " << counts.CStr()
				<< " (golden: " << golden[i].Counts.CStr() << ")";
		}
		EXPECT_EQ(Service.GetCounters().Translated, golden.size())
			<< FString(Run).CStr() << ": each glTF translated once";
		EXPECT_EQ(Service.GetCounters().Failed, 0u) << FString(Run).CStr();
	};

	// One at a time.
	{
		CBuildService* const service = demo.MakeService("serial");
		ASSERT_NE(service, nullptr);
		for (size_t i = 0u; i < meshes.size(); ++i)
		{
			FString failure;
			const EEnsureResult result =
				service->EnsureNow(meshes[i], EBuildPriority::Escalated, EBuildCheck::None, 300.0);
			if (result != EEnsureResult::Ready)
			{
				(void)service->GetFailure(meshes[i], failure);
			}
			ASSERT_EQ(result, EEnsureResult::Ready) << golden[i].Model.CStr() << ": " << failure.CStr();
		}
		check(*service, demo.LastCache(), "one at a time");
	}
	const double serialSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();

	// Six at once, three times, each over a DDC of its own.
	double togetherSeconds[3] = {};
	for (uint32 run = 0u; run < 3u; ++run)
	{
		const auto runStart = std::chrono::steady_clock::now();
		CBuildService* const service = demo.MakeService(FString::Format("together {}", run).View());
		ASSERT_NE(service, nullptr);
		const auto building = [&] ()
		{
			bool bAny = false;
			for (const SAssetId64 mesh : meshes)
			{
				bAny = service->Ensure(mesh, EBuildPriority::Escalated) == EEnsureResult::Building || bAny;
			}
			return bAny;
		};
		(void)building();
		ASSERT_TRUE(service->PumpUntil([&] { return !building(); }, 600.0))
			<< "run " << run << ": the six builds did not end within 600 s";
		for (size_t i = 0u; i < meshes.size(); ++i)
		{
			FString failure;
			if (service->Ensure(meshes[i], EBuildPriority::Escalated) != EEnsureResult::Ready)
			{
				(void)service->GetFailure(meshes[i], failure);
				ADD_FAILURE() << "run " << run << ": " << golden[i].Model.CStr() << " not built: " << failure.CStr();
			}
		}
		check(*service, demo.LastCache(), FString::Format("six at once, run {}", run).View());
		togetherSeconds[run] = std::chrono::duration<double>(std::chrono::steady_clock::now() - runStart).count();
	}
	const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
	std::printf(
		"[ golden   ] %u Demo meshes built through the service and matched, one at a time (%.2f s with the registry) and six at once "
		"on %u workers (%.2f, %.2f, %.2f s); %.2f s\n",
		static_cast<uint32>(golden.size()), serialSeconds, threads, togetherSeconds[0], togetherSeconds[1],
		togetherSeconds[2], seconds);
#endif
}
