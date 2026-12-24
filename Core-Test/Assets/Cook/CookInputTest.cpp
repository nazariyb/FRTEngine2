// Input maps and actions in the cook (Assets/Cook/CookKinds.h, Cooker.h; AssetManager-Design §11.1, §14.4), over a scratch
// project with a DDC of its own. Dev builds only: Release hosts mount a cook. Invariants:
// - an input document is cooked as any data asset: one chunk, a record of its own asset type, its file in CookedSources.txt
//   (the packager drops it) and no raw record, though the map references its actions;
// - what a cooked host needs is all in the cook: a map is found by its name (InputMap:IAM_Editor) and an evaluator over it
//   reads a key, with no build service and no source;
// - a legacy map in the same project keeps its form until it is migrated: it is not cooked and its file stays the
//   packager's to copy;
// - a second cook over the same DDC builds nothing.
#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <memory>
#include <optional>
#include <vector>

#include "TestCommon.h"
#include "Input/FlyInputFiles.h"
#include "Input/InputPipelineFixture.h"

#include "Assets/AssetTypes.h"
#include "Assets/Catalog/CookedRegistry.h"
#include "Assets/Cook/CookReport.h"
#include "Assets/Cook/Cooker.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/Io/LooseChunkSource.h"
#include "Input/InputTypes.h"
#include "Platform/IoBackend.h"

using namespace frt;
using namespace frt::assets;


TEST(CookInputTest, DocumentsAreCookedAndACookedHostReadsTheMapThroughAnEvaluatorWhileALegacyMapStaysRaw)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the cooker is a dev tool: Release hosts mount a cook, they never make one";
#else
	FRT_TEST_MEMORY_POOL();
	namespace flyinput = test::flyinput;
	test::CInputPipeline project("Кук вводу 输入");
	project.WriteFlyInput();
	project.Write("Input/IAM_Старий.frtinputmap", "version: 1\naction: Open\ntype: Button\nbind: Key M\n", "1b0c2d3e4f5a46b7889900aabbccdd01");
	project.Scan();
	project.StartService();
	ASSERT_NE(project.Service, nullptr);

	const std::filesystem::path output = GetCookedDir(project.Tree.Tree.ProjectDir(), ETarget::Win64_D3D12);
	const auto cook = [&]
	{
		SCookDesc desc;
		desc.Registry = project.Registry.get();
		desc.Service = project.Service.get();
		desc.OutputDir = output;
		return RunCook(desc);
	};
	const SCookResult result = cook();
	ASSERT_TRUE(result.bSucceeded) << test::rules::DescribeDiagnostics(result.Problems).CStr();
	std::vector<FString> expected { FString("/Project/Input/IAM_Editor.frt") };
	for (const flyinput::SFlyInputFile& action : flyinput::Actions)
	{
		expected.push_back(FString::Format("/Project/Input/{}.frt", action.Name));
	}
	std::sort(expected.begin(), expected.end());
	std::vector<FString> cooked;
	for (const SCookReportAsset& asset : result.Report.Assets)
	{
		cooked.push_back(asset.Path);
		EXPECT_EQ(asset.AssetType, asset.Path == "/Project/Input/IAM_Editor.frt" ? "frt.InputActionMap" : "frt.InputAction");
		EXPECT_EQ(asset.Type, asset.AssetType);
		EXPECT_EQ(asset.Chunks, 1u) << asset.Path.CStr();
	}
	std::sort(cooked.begin(), cooked.end());
	EXPECT_EQ(cooked, expected);
	EXPECT_EQ(result.CookedSources, expected) << "the legacy map's file is the packager's to copy";
	EXPECT_TRUE(result.Report.Raw.empty()) << result.Report.Raw.front().Path.CStr();
	EXPECT_EQ(result.RawRecords, 0u);
	// Four actions that say the same have one key, and each asset a step of its own: a step that finds the first one's value
	// takes it, and one that ran beside the first builds it too.
	EXPECT_GE(result.Builds.Builds, 2u) << "the map, and the actions' one value";
	EXPECT_LE(result.Builds.Builds, 5u);

	const SCookResult again = cook();
	ASSERT_TRUE(again.bSucceeded) << test::rules::DescribeDiagnostics(again.Problems).CStr();
	EXPECT_EQ(again.Builds.Builds, 0u);
	EXPECT_EQ(again.CookId, result.CookId);

	CCookedRegistry registry;
	SDiagnostic error;
	ASSERT_TRUE(registry.Mount(output / "Content", ETarget::Win64_D3D12, &error)) << error.Message.CStr();
	EXPECT_EQ(registry.GetRecordCount(), 5u);
	CLooseChunkSource source(registry, output / "Content");
	const std::unique_ptr<platform::IIoBackend> backend = platform::CreateBlockingIoBackend();
	CIoDispatcher dispatcher(*backend, source, project.Pool, &project.Heap);
	const test::CInputPipeline::SKeyResult key = project.PressKeyThroughMap(registry, dispatcher, nullptr, "IAM_Editor", input::KeyCode::Space, "IA_MoveUp");
	EXPECT_TRUE(key.bLoaded);
	EXPECT_EQ(key.Actions, 4u);
	EXPECT_TRUE(key.State.bPressed);
	EXPECT_EQ(key.State.Value, 1.0f);
#endif
}
