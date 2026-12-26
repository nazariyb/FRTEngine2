// Input maps and actions in the cook (Assets/Cook/CookKinds.h, Cooker.h; AssetManager-Design §11.1, §14.4), over a scratch
// project with a DDC of its own. Dev builds only: Release hosts mount a cook. Invariants:
// - an input document is cooked as any data asset: one chunk, a record of its own asset type, its file in CookedSources.txt
//   (the packager drops it);
// - what a cooked host needs is all in the cook: a map is found by its name (InputMap:IAM_Editor) and an evaluator over it
//   reads a key, with no build service and no source;
// - a version 1 map or action left in the project is excluded, the report saying why: nothing of it is in the cook, and its
//   file is in CookedSources.txt too, so a package ships no input file no part of the engine reads;
// - a map document whose action reference names such a version 1 action fails the cook with COOK001, which says why the
//   action has no cooked form;
// - a version 1 action beside the document it became is left out like any other; a version 1 map there fails the cook with
//   NAME001 on the document, whose primary name it has, until it is deleted, and the message says to delete it, as MIG002 does;
//   one of that name in another folder replaced nothing, and there the message says to rename one;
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

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetId.h"
#include "Assets/AssetTypes.h"
#include "Assets/Catalog/CookedRegistry.h"
#include "Assets/Cook/CookReport.h"
#include "Assets/Cook/Cooker.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/Io/LooseChunkSource.h"
#include "Assets/Targets.h"
#include "Input/InputTypes.h"
#include "Platform/IoBackend.h"

using namespace frt;
using namespace frt::assets;


namespace
{
#if FRT_WITH_DEV_TOOLS
constexpr const char* OldMapGuid = "1b0c2d3e4f5a46b7889900aabbccdd01";
constexpr const char* OldActionGuid = "1b0c2d3e4f5a46b7889900aabbccdd02";
constexpr const char* NewMapGuid = "1b0c2d3e4f5a46b7889900aabbccdd03";
constexpr FStringLiteral OldMapPath = "/Project/Input/IAM_Старий.frtinputmap";
constexpr FStringLiteral OldActionPath = "/Project/Input/IA_Старий.frtinputaction";
constexpr FStringLiteral NeverBuilt = "its importer Input.Legacy names no build for it, so it is never built";

// Cooked for this build's own target, which is the one its registry mounts.
SCookResult CookInput (test::CInputPipeline& Project, const std::filesystem::path& Output)
{
	SCookDesc desc;
	desc.Registry = Project.Registry.get();
	desc.Service = Project.Service.get();
	desc.OutputDir = Output;
	return RunCook(desc);
}

// A version 1 action and a map that binds it, as a branch made before the migration brings them.
void WriteOldInput (const test::CInputPipeline& Project)
{
	Project.Write("Input/IA_Старий.frtinputaction", "version: 1\naction: IA_Старий\ntype: Button\n", OldActionGuid);
	Project.Write(
		"Input/IAM_Старий.frtinputmap", "version: 1\naction: IA_Старий\ntype: Button\nbind: Key M\n", OldMapGuid);
}
#endif
}


TEST(CookInputTest, DocumentsAreCookedAndACookedHostReadsTheMapThroughAnEvaluatorWhileVersion1FilesAreLeftOut)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the cooker is a dev tool: Release hosts mount a cook, they never make one";
#else
	FRT_TEST_MEMORY_POOL();
	namespace flyinput = test::flyinput;
	test::CInputPipeline project("Кук вводу 输入");
	project.WriteFlyInput();
	WriteOldInput(project);
	project.Scan();
	project.StartService();
	ASSERT_NE(project.Service, nullptr);

	const std::filesystem::path output = GetCookedDir(project.Tree.Tree.ProjectDir(), GetCurrentTarget());
	const SCookResult result = CookInput(project, output);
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
		EXPECT_EQ(
			asset.AssetType, asset.Path == "/Project/Input/IAM_Editor.frt" ? "frt.InputActionMap" : "frt.InputAction");
		EXPECT_EQ(asset.Type, asset.AssetType);
		EXPECT_EQ(asset.Chunks, 1u) << asset.Path.CStr();
	}
	std::sort(cooked.begin(), cooked.end());
	EXPECT_EQ(cooked, expected);
	std::vector<FString> excluded;
	for (const SCookReportExcluded& asset : result.Report.Excluded)
	{
		excluded.push_back(asset.Path);
		EXPECT_EQ(asset.Reason, NeverBuilt) << asset.Path.CStr();
	}
	std::sort(excluded.begin(), excluded.end());
	EXPECT_EQ(excluded, (std::vector<FString> { FString(OldMapPath), FString(OldActionPath) }));
	std::vector<FString> sources = expected;
	sources.insert(sources.end(), { FString(OldMapPath), FString(OldActionPath) });
	std::sort(sources.begin(), sources.end());
	EXPECT_EQ(result.CookedSources, sources) << "a package copies no version 1 file, which nothing reads";
	// Four actions that say the same have one key, and each asset a step of its own: a step that finds the first one's value
	// takes it, and one that ran beside the first builds it too.
	EXPECT_GE(result.Builds.Builds, 2u) << "the map, and the actions' one value";
	EXPECT_LE(result.Builds.Builds, 5u);

	const SCookResult again = CookInput(project, output);
	ASSERT_TRUE(again.bSucceeded) << test::rules::DescribeDiagnostics(again.Problems).CStr();
	EXPECT_EQ(again.Builds.Builds, 0u);
	EXPECT_EQ(again.CookId, result.CookId);

	CCookedRegistry registry;
	SDiagnostic error;
	ASSERT_TRUE(registry.Mount(output / "Content", GetCurrentTarget(), &error)) << error.Message.CStr();
	EXPECT_EQ(registry.GetRecordCount(), 5u) << "no record of a version 1 file";
	for (const char* guid : { OldMapGuid, OldActionGuid })
	{
		EXPECT_FALSE(registry.Find(MakeAssetId64(SAssetId { SGuid::Parse(guid).value_or(SGuid {}) })).has_value())
			<< guid;
	}
	CLooseChunkSource source(registry, output / "Content");
	const std::unique_ptr<platform::IIoBackend> backend = platform::CreateBlockingIoBackend();
	CIoDispatcher dispatcher(*backend, source, project.Pool, &project.Heap);
	const test::CInputPipeline::SKeyResult key =
		project.PressKeyThroughMap(registry, dispatcher, nullptr, "IAM_Editor", input::KeyCode::Space, "IA_MoveUp");
	EXPECT_TRUE(key.bLoaded);
	EXPECT_EQ(key.Actions, 4u);
	EXPECT_TRUE(key.State.bPressed);
	EXPECT_EQ(key.State.Value, 1.0f);
#endif
}

// What a merge from a branch made before the migration leaves: the old files beside their documents, with the GUIDs the
// documents took over.
TEST(CookInputTest, AnOldActionBesideItsDocumentIsLeftOutAndAnOldMapThereFailsTheCookUntilItIsDeleted)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the cooker is a dev tool: Release hosts mount a cook, they never make one";
#else
	FRT_TEST_MEMORY_POOL();
	namespace flyinput = test::flyinput;
	const flyinput::SFlyInputFile& action = flyinput::Actions[3];
	const FString oldMap = FString::Format("Input/{}{}", flyinput::Map.Name, flyinput::Map.Extension);
	const FString oldAction = FString::Format("Input/{}{}", action.Name, action.Extension);
	test::CInputPipeline project("Кук старе поруч");
	project.WriteFlyInput();
	project.Write(oldAction, action.Text, action.Guid);
	project.Write(oldMap, flyinput::Map.Text, flyinput::Map.Guid);
	project.Scan();
	project.StartService();
	const std::filesystem::path output = GetCookedDir(project.Tree.Tree.ProjectDir(), GetCurrentTarget());
	const SCookResult refused = CookInput(project, output);
	EXPECT_FALSE(refused.bSucceeded);
	ASSERT_EQ(refused.Problems.size(), 1u) << test::rules::DescribeDiagnostics(refused.Problems).CStr();
	EXPECT_EQ(refused.Problems.front().Code, Name001);
	EXPECT_EQ(refused.Problems.front().Subject, "/Project/Input/IAM_Editor.frt");
	// Nobody can rename their way out of it: the document has the old map's place, and the message says what to do, as MIG002 does.
	EXPECT_TRUE(refused.Problems.front().Message.View().EndsWith(
		": neither resolves by name while the legacy input file /Project/Input/IAM_Editor.frtinputmap is "
		"there, whose place the document beside it took: carry over what a branch changed in it, if anything, and delete it with its .meta"))
		<< refused.Problems.front().Message.CStr();

	std::error_code ec;
	const std::filesystem::path content = project.Tree.Tree.ProjectContent();
	EXPECT_TRUE(std::filesystem::remove(content / oldMap.ToPath(), ec)) << ec.value();
	EXPECT_TRUE(std::filesystem::remove(content / FString::Format("{}.meta", oldMap).ToPath(), ec)) << ec.value();
	project.Rescan("/Project/Input");
	const SCookResult result = CookInput(project, output);
	ASSERT_TRUE(result.bSucceeded) << test::rules::DescribeDiagnostics(result.Problems).CStr();
	EXPECT_EQ(result.Report.Assets.size(), 5u);
	ASSERT_EQ(result.Report.Excluded.size(), 1u);
	EXPECT_EQ(result.Report.Excluded.front().Path, "/Project/Input/IA_MoveUp.frtinputaction");
	EXPECT_EQ(result.Report.Excluded.front().Reason, NeverBuilt);
	EXPECT_EQ(result.CookedSources.size(), 6u);
	EXPECT_EQ(
		std::count(
			result.CookedSources.begin(), result.CookedSources.end(),
			FString("/Project/Input/IA_MoveUp.frtinputaction")),
		1);
	CCookedRegistry registry;
	SDiagnostic error;
	ASSERT_TRUE(registry.Mount(output / "Content", GetCurrentTarget(), &error)) << error.Message.CStr();
	EXPECT_TRUE(registry.Find(MakeAssetId64(SAssetId { SGuid::Parse(action.Guid).value_or(SGuid {}) })).has_value())
		<< "the document's GUID, still its";

	// An old map of that name in another folder is no file that the document replaced: it may be the only copy of its map.
	project.Write(
		FString::Format("Input/Інше/{}{}", flyinput::Map.Name, flyinput::Map.Extension), flyinput::Map.Text,
		OldMapGuid);
	project.Rescan("/Project/Input");
	const SCookResult elsewhere = CookInput(project, output);
	EXPECT_FALSE(elsewhere.bSucceeded);
	ASSERT_EQ(elsewhere.Problems.size(), 1u) << test::rules::DescribeDiagnostics(elsewhere.Problems).CStr();
	EXPECT_EQ(elsewhere.Problems.front().Code, Name001);
	EXPECT_TRUE(elsewhere.Problems.front().Message.View().EndsWith(
		"(/Project/Input/Інше/IAM_Editor.frtinputmap): neither resolves by name until one is renamed"))
		<< elsewhere.Problems.front().Message.CStr();
#endif
}

// The action was left as version 1 while the map that names it is a document: a package would hold a map that never answers
// for it, so the cook says so. Once the action is a document, with the same GUID, the same project cooks.
TEST(CookInputTest, ADocumentMapWhoseActionIsStillAVersion1FileFailsTheCook)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the cooker is a dev tool: Release hosts mount a cook, they never make one";
#else
	FRT_TEST_MEMORY_POOL();
	const FString map = FString::Format(
		"$type: frt.InputActionMap\n$version: 2\nActions:\n  IA_Старий:\n    Action: {{ $asset: {}, path: {} }}\n"
		"    Bindings:\n      - Key M\n",
		OldActionGuid, OldActionPath);
	{
		test::CInputPipeline project("Кук стара дія");
		WriteOldInput(project);
		project.Write("Input/IAM_Новий.frt", map, NewMapGuid);
		project.Scan();
		project.StartService();
		const std::filesystem::path output = GetCookedDir(project.Tree.Tree.ProjectDir(), GetCurrentTarget());
		const SCookResult result = CookInput(project, output);
		EXPECT_FALSE(result.bSucceeded);
		ASSERT_EQ(result.Problems.size(), 1u) << test::rules::DescribeDiagnostics(result.Problems).CStr();
		const SDiagnostic& problem = result.Problems.front();
		EXPECT_EQ(problem.Code, Cook001);
		EXPECT_EQ(problem.Subject, "/Project/Input/IAM_Новий.frt");
		EXPECT_TRUE(problem.Message.Contains(OldActionPath)) << problem.Message.CStr();
		EXPECT_TRUE(problem.Message.Contains(NeverBuilt)) << problem.Message.CStr();
		EXPECT_FALSE(std::filesystem::exists(output)) << "a failed cook moves nothing into place";
	}
	test::CInputPipeline project("Кук нова дія");
	project.Write("Input/IA_Старий.frt", "$type: frt.InputAction\n$version: 2\nKind: Button\n", OldActionGuid);
	project.Write("Input/IAM_Новий.frt", map, NewMapGuid);
	project.Scan();
	project.StartService();
	const SCookResult result = CookInput(project, GetCookedDir(project.Tree.Tree.ProjectDir(), GetCurrentTarget()));
	ASSERT_TRUE(result.bSucceeded) << test::rules::DescribeDiagnostics(result.Problems).CStr();
	EXPECT_EQ(result.Report.Assets.size(), 2u);
#endif
}
