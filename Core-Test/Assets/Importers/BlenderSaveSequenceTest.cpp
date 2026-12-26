// Blender's save sequence keeps the asset's identity (M9c decision 34; gap-watch-meta.md's Blender sequence): Blender writes
// `<f>@`, renames `f` to `f.blend1`, then renames `f@` over `f`. The watcher pairs by file identity and sees `f -> f.blend1`
// with the same file id, while `*.blend1` and `*.blend@` are built-in excludes (§3.5.2, BuiltinExcludes.cpp): the record, its
// GUID and its meta must stay on `f`. Over a scratch project watched by the real CFileWatcherService (its settle window 50 ms)
// and a writing registry with the live meta lifecycle (repairs on, as the editor runs it), two saves in a row - the second
// renames `f` over the `f.blend1` the first left - each a sequence of real renames through test::RenameWithRetry. Invariants:
// after each save the .blend's record has its meta's GUID and the saved bytes' stat (analyzed again); its meta stays beside it
// with the same GUID and no meta appears beside `f.blend1`; neither `f.blend1` nor `f@` has a record, a file row of its own or a
// RULE002. Model.Blender's Analyze runs against S0's fake tool (no Blender is started). Seen failing with the `*.blend[0-9]`
// exclude removed (BuiltinExcludes.cpp): `Ship.blend1` had a file row of its own after each save. Dev builds only (the seams
// and the fake are dev tools); every wait bounded.
#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <thread>
#include <vector>

#include "TestCommon.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Assets/Tools/FakeExternalTool.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/FileWatcherService.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Tools/ExternalTools.h"
#include "BuildConfig.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"

using namespace frt;
using namespace frt::assets;


#if FRT_WITH_DEV_TOOLS
namespace
{
constexpr FStringView ShipGuid = "7c2e4a6b8d0f42a1b3c5d7e9f1a3b5c7";
constexpr FStringView ShipPath = "/Project/Кораблі/Ship.blend";
constexpr FStringView BackupPath = "/Project/Кораблі/Ship.blend1";
constexpr FStringView TemporaryPath = "/Project/Кораблі/Ship.blend@";

std::vector<uint8> MakeBlend (FStringView Body)
{
	const FString text = FString::Format("BLENDER17-01v0503{}", Body);
	const std::span<const uint8> bytes = text.View().AsBytes();
	return std::vector<uint8>(bytes.begin(), bytes.end());
}
}


TEST(BlenderSaveSequenceTest, BlendersThreeStepsKeepTheRecordItsGuidAndItsMetaOnTheBlendAndNoneOnItsBackupOrTemporary)
{
	test::CFakeExternalTool tool { "Blender" };
	CExternalTools::Get().SetToolForTest(&tool);
	struct SResetTools
	{
		~SResetTools () { CExternalTools::Get().ResetForTest(); }
	} const resetTools;

	const test::rules::CRulesTree tree("Blender save 保存");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	const std::filesystem::path folder = tree.Tree.ProjectContent() / FStringView("Кораблі").ToPath();
	const std::filesystem::path ship = folder / "Ship.blend";
	const std::filesystem::path meta = folder / "Ship.blend.meta";
	const std::filesystem::path backup = folder / "Ship.blend1";
	const std::filesystem::path temporary = folder / "Ship.blend@";
	std::error_code ec;
	std::filesystem::create_directories(folder, ec);
	ASSERT_TRUE(platform::WriteFileBytes(ship, MakeBlend(" the first save")));
	ASSERT_TRUE(
		platform::WriteFileBytes(meta, FString::Format("FormatVersion: 1\nGuid: {}\n", ShipGuid).View().AsBytes()));

	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u, .Name = "FRT Blender save" });
	SFileWatcherSettings settings;
	settings.SettleMs = 50u;
	CFileWatcherService watcher(settings);
	const std::shared_ptr<const CMountTable> mounts = std::make_shared<const CMountTable>(tree.Resolve());
	for (const SMount& mount : mounts->GetMounts())
	{
		watcher.AddMount(mount.ContentDir);
		watcher.AddMount(mount.RulesFile.parent_path());
	}
	SLifecycleDesc lifecycle;
	lifecycle.bRepairs = true;
	lifecycle.bLive = true;
	SAssetRegistryDesc desc;
	desc.Mounts = mounts;
	desc.Pool = &pool;
	desc.Watcher = &watcher;
	desc.bWriter = true;
	desc.Lifecycle = &lifecycle;
	desc.bLoadSnapshots = false;
	CAssetRegistry registry(std::move(desc));
	struct SShutDown
	{
		CAssetRegistry& Registry;
		~SShutDown () { Registry.ShutDown(); }
	} shutDown { registry };
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	const std::filesystem::path content = tree.Tree.ProjectContent();
	// A host's frames: the watcher tells the registry what settled, the registry commits it, until both are quiet.
	const auto settle = [&] ()
	{
		const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(400);
		while (std::chrono::steady_clock::now() < end)
		{
			watcher.Pump();
			pool.PumpCompletions();
			registry.Pump();
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		ASSERT_TRUE(watcher.Flush(content, 10.0));
		ASSERT_TRUE(registry.Flush(30.0));
	};
	const auto expectKept = [&] (FStringView Save, uint64 Size)
	{
		SCOPED_TRACE(FString(Save).CStr());
		const CRegistryView& view = registry.Live();
		const std::optional<SStoredFile> stored = FindStoredFile(view, ShipPath);
		ASSERT_TRUE(stored.has_value()) << "the .blend keeps its record";
		EXPECT_EQ(stored->Guid.ToString(), FString(ShipGuid)) << "its meta's GUID";
		EXPECT_EQ(stored->Stat.Size, Size) << "analyzed again: the saved bytes' stat";
		EXPECT_EQ(FString(stored->Importer), FString("Model.Blender"));
		const std::optional<std::vector<uint8>> metaBytes = platform::ReadFileBytes(meta);
		ASSERT_TRUE(metaBytes.has_value()) << "its meta stays beside it";
		EXPECT_TRUE(
			FStringView(reinterpret_cast<const char*>(metaBytes->data()), static_cast<uint32>(metaBytes->size()))
				.Contains(ShipGuid));
		EXPECT_FALSE(std::filesystem::exists(folder / "Ship.blend1.meta")) << "no meta follows the renamed backup";
		for (const FStringView path : { BackupPath, TemporaryPath })
		{
			EXPECT_FALSE(view.FindByPath(path).has_value()) << FString(path).CStr() << " has a record";
			EXPECT_FALSE(FindStoredFile(view, path).has_value()) << FString(path).CStr() << " has a file row";
		}
		uint32 rule002 = 0u;
		view.ForEachProblem([&] (FStringView Subject, EProblemSource, const SDiagnostic& Diagnostic)
		{
			rule002 += (Subject == BackupPath || Subject == TemporaryPath) && Diagnostic.Code == Rule002 ? 1u : 0u;
		});
		EXPECT_EQ(rule002, 0u);
	};
	ASSERT_EQ(FindStoredFile(registry.Live(), ShipPath).value_or(SStoredFile {}).Guid.ToString(), FString(ShipGuid));

	// Blender's save, twice: write f@, rename f to f.blend1 (over the last backup the second time), rename f@ over f.
	const FStringView saves[] = {
		" the second save, more bytes than the first", " the third save, once more and longer than both"
	};
	for (const FStringView body : saves)
	{
		const std::vector<uint8> bytes = MakeBlend(body);
		ASSERT_TRUE(platform::WriteFileBytes(temporary, bytes));
		FString error;
		ASSERT_TRUE(test::RenameWithRetry(ship, backup, &error)) << error.CStr();
		ASSERT_TRUE(test::RenameWithRetry(temporary, ship, &error)) << error.CStr();
		settle();
		expectKept(body, bytes.size());
	}
	EXPECT_EQ(tool.GetStarts(), 0u) << "Analyze never starts the tool";
}
#endif
