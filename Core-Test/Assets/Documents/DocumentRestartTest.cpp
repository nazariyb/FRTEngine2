// The start after the first M5 start (M5 brief P5, critic edit [73]): the first start over a snapshot of an older build
// re-analyzes each record once (the TagSchemaHash formula and the rules semantics hash changed), and from the second
// start on nothing is analyzed, hashed or re-evaluated - documents included. A project writer over data assets, a .frt
// table of a row type a worker can construct, one whose computed tags come from the registry's main-thread step
// (TagsPending until then, never persisted), and a CSV table claimed by a rule: the cold start analyzes every file; the
// start after it, with the same types registered again as a fresh process registers them, loads the snapshot, analyzes
// and hashes nothing, re-evaluates no rule, runs no main-thread step and dumps the same registry, computed tags included; a third start the same.
// M6 (decision 6): an exit in the engine's order - the registry's Quiesce while the types are still bound, then their
// module's barrier, then ShutDown - leaves the snapshot Quiesce wrote byte for byte, and the start after it analyzes,
// hashes and steps nothing either.
// Types through CScopedTestTypes (every configuration); a tree with non-ASCII names in the temp directory.
#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <optional>
#include <vector>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Documents/DocumentTestTypes.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Reflect/ScopedTestTypes.h"

#include "Assets/AssetId.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Registry/RegistryView.h"
#include "Jobs/WorkerPool.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::documents;


namespace
{
struct SStart
{
	FString Dump;
	SAssetRegistryCounters Counters;
	ESnapshotFileState ProjectSnapshot = ESnapshotFileState::Missing;
	std::optional<int64> PartCount;   // the deferred computed tag of Gear.frt's Gear003 row
	std::optional<int64> Dps;         // the worker's computed tag of Rifle.frt
};


std::optional<int64> GetIntTag (const CRegistryView& View, FStringView MountPath, FStringView Key)
{
	const std::optional<SRecordId> record = View.FindByPath(MountPath);
	STagValue value;
	return record.has_value() && View.GetTag(*record, Key, value)
		? std::optional<int64>(value.AsInt64())
		: std::nullopt;
}

/**
 * One start of the project's writer with the document types registered as a module would register them (released at
 * the end, as at a process exit): the initial scan, then frames until idle (the main-thread step's computed tags
 * included), then ShutDown, which writes the snapshot.
 */
SStart RunStart (const test::rules::CRulesTree& Tree, jobs::CWorkerPool& Pool)
{
	const test::CScopedTestTypes types {
		test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<SWeaponData>(), test::TypeDescOf<SGearRow>()
	};
	EXPECT_TRUE(types.IsRegistered());
	SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const CMountTable>(Tree.Resolve());
	desc.Pool = &Pool;
	desc.bWriter = true;
	CAssetRegistry registry(std::move(desc));
	registry.Start();
	EXPECT_TRUE(registry.WaitForInitialScan(120.0));
	EXPECT_TRUE(test::WaitUntil([&]
	{
		Pool.PumpCompletions();
		registry.Pump();
		return registry.IsIdle();
	}, std::chrono::seconds(60)));

	SStart start;
	const CRegistryView& view = registry.Live();
	view.DumpText(start.Dump);
	start.Counters = registry.GetCounters();
	for (const SSnapshotFileReport& report : registry.GetSnapshotReports())
	{
		if (FString::FromPath(report.Path.filename()) == "AssetRegistry.snapshot")
		{
			start.ProjectSnapshot = report.State;
		}
	}
	start.PartCount = GetIntTag(view, "/Project/Data/Шестерні.frt#Gear003", "PartCount");
	start.Dps = GetIntTag(view, "/Project/Weapons/Rifle.frt", "DPS");
	registry.ShutDown();
	return start;
}


// The snapshot file's bytes and last write time.
struct SFileState
{
	std::vector<uint8> Bytes;
	std::filesystem::file_time_type WriteTime {};
	[[nodiscard]] bool operator== (const SFileState&) const = default;
};


SFileState ReadFileState (const std::filesystem::path& Path)
{
	SFileState state;
	std::error_code ec;
	state.WriteTime = std::filesystem::last_write_time(Path, ec);
	std::ifstream file(Path, std::ios::binary);
	state.Bytes.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
	return state;
}

/**
 * RunStart's exit in the engine's order (decision 6): Quiesce once the registry is idle (the exit snapshot written with the
 * types bound), the types' release (their module's barrier, which the registry hears), then ShutDown. bSnapshotKept: the
 * barrier and ShutDown left the snapshot exactly as Quiesce wrote it.
 */
SStart RunQuiescedStart (const test::rules::CRulesTree& Tree, jobs::CWorkerPool& Pool, bool& bSnapshotKept)
{
	std::optional<test::CScopedTestTypes> types;
	types.emplace(std::initializer_list<const reflect::STypeDesc*> {
		test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<SWeaponData>(), test::TypeDescOf<SGearRow>()
	});
	EXPECT_TRUE(types->IsRegistered());
	SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const CMountTable>(Tree.Resolve());
	desc.Pool = &Pool;
	desc.bWriter = true;
	CAssetRegistry registry(std::move(desc));
	registry.Start();
	EXPECT_TRUE(registry.WaitForInitialScan(120.0));
	EXPECT_TRUE(test::WaitUntil([&]
	{
		Pool.PumpCompletions();
		registry.Pump();
		return registry.IsIdle();
	}, std::chrono::seconds(60)));
	registry.Quiesce();

	SStart start;
	const CRegistryView& view = registry.Live();
	view.DumpText(start.Dump);
	start.Counters = registry.GetCounters();
	start.PartCount = GetIntTag(view, "/Project/Data/Шестерні.frt#Gear003", "PartCount");
	start.Dps = GetIntTag(view, "/Project/Weapons/Rifle.frt", "DPS");
	const SFileState written = ReadFileState(registry.GetSnapshotPath());
	EXPECT_FALSE(written.Bytes.empty()) << "Quiesce wrote the exit snapshot";
	types.reset();   // the module barrier, after Quiesce
	Pool.PumpCompletions();
	registry.Pump();
	registry.ShutDown();
	bSnapshotKept = !written.Bytes.empty() && ReadFileState(registry.GetSnapshotPath()) == written;
	return start;
}
}


TEST(DocumentRestartTest, TheStartAfterTheFirstAnalyzesAndHashesNothingOverDocumentsAndACsvTable)
{
	// DocTest.GearRow holds a TArray: its temporary instance on the main-thread step allocates from the pool.
	FRT_TEST_MEMORY_POOL();
	GetProbe().SpinMicroseconds.store(0u);
	const test::rules::CRulesTree tree("Другий старт");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules(
		"FormatVersion: 1\nRules:\n  - { Match: \"Data/*.csv\", Importer: DataTable.Csv, Settings: { RowType: DocTest.AmmoRow } }\n");
	tree.WriteProjectContent(
		"Data/Набої.frt",
		"$type: frt.DataTable\n$rowType: DocTest.AmmoRow\nRows:\n  Rifle556: { Damage: 10, Caliber: \"5.56\" }\n  Pistol9: { Caliber: 9mm }\n");
	tree.WriteProjectContent(
		"Data/Шестерні.frt",
		"$type: frt.DataTable\n$rowType: DocTest.GearRow\nRows:\n  Gear001: { Parts: [ 1 ], Level: 2 }\n  Gear003: { Parts: [ 1, 2, 3 ], Level: 4 }\n");
	tree.WriteProjectContent("Data/Гранати.csv", "Key,Damage,Caliber\nFrag,40,40mm\nSmoke,0,40mm\n");
	const FString ammo = MakeProvisionalGuid("/Project/Data/Набої.frt").ToString();
	tree.WriteProjectContent(
		"Weapons/Rifle.frt",
		FString::Format(
			"$type: DocTest.Weapon\nDisplayName: Rifle\nDamage: 31\nAmmo: {{ $asset: {}, row: Rifle556 }}\n", ammo)
			.View());
	tree.WriteProjectContent("Weapons/Pistol.frt", "$type: DocTest.Weapon\nDisplayName: Pistol\n");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 4u });

	const SStart first = RunStart(tree, pool);
	// The rifle's validator looked its ammo row up before the table it came with was committed (one Analyze job): the
	// commit flags it, and it is analyzed again once, without the stale DATA007 (open item 14).
	EXPECT_EQ(first.Counters.Analyzed, 6u)
		<< "the cold start analyzes each of the five documents once, the rifle twice" << first.Dump.CStr();
	EXPECT_EQ(first.Counters.Revalidated, 1u);
	EXPECT_FALSE(first.Dump.Contains("DATA007")) << first.Dump.CStr();
	EXPECT_EQ(first.Counters.DeferredGathers, 1u) << "Gear.frt's rows wait for the main-thread step once";
	EXPECT_EQ(first.PartCount, 3) << "the main-thread step's computed tag is in before the snapshot is written";
	EXPECT_EQ(first.Dps, 62);
	ASSERT_TRUE(first.Dump.Contains("Гранати.csv")) << first.Dump.CStr();

	const SStart second = RunStart(tree, pool);
	EXPECT_EQ(second.ProjectSnapshot, ESnapshotFileState::Loaded);
	EXPECT_EQ(second.Counters.Analyzed, 0u) << second.Dump.CStr();
	EXPECT_EQ(second.Counters.Hashed, 0u);
	EXPECT_EQ(second.Counters.ReEvaluated, 0u);
	EXPECT_EQ(second.Counters.DeferredGathers, 0u) << "no main-thread step runs again";
	EXPECT_EQ(second.PartCount, 3) << "the deferred computed tag comes back from the snapshot, not from a new step";
	EXPECT_EQ(second.Dps, 62);
	EXPECT_EQ(second.Dump, first.Dump);

	const SStart third = RunStart(tree, pool);
	EXPECT_EQ(third.Counters.Analyzed, 0u);
	EXPECT_EQ(third.Counters.Hashed, 0u);
	EXPECT_EQ(third.Counters.ReEvaluated, 0u);
	EXPECT_EQ(third.Counters.DeferredGathers, 0u);
	EXPECT_EQ(third.Dump, first.Dump);
}

TEST(
	DocumentRestartTest, AStartAfterAQuiescedExitAnalyzesAndHashesNothingAndTheBarrierLeavesTheSnapshotAsQuiesceWroteIt)
{
	FRT_TEST_MEMORY_POOL();
	GetProbe().SpinMicroseconds.store(0u);
	const test::rules::CRulesTree tree("Тихий вихід");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules(
		"FormatVersion: 1\nRules:\n  - { Match: \"Data/*.csv\", Importer: DataTable.Csv, Settings: { RowType: DocTest.AmmoRow } }\n");
	tree.WriteProjectContent(
		"Data/Набої.frt",
		"$type: frt.DataTable\n$rowType: DocTest.AmmoRow\nRows:\n  Rifle556: { Damage: 10, Caliber: \"5.56\" }\n  Pistol9: { Caliber: 9mm }\n");
	tree.WriteProjectContent(
		"Data/Шестерні.frt",
		"$type: frt.DataTable\n$rowType: DocTest.GearRow\nRows:\n  Gear001: { Parts: [ 1 ], Level: 2 }\n  Gear003: { Parts: [ 1, 2, 3 ], Level: 4 }\n");
	tree.WriteProjectContent("Data/Гранати.csv", "Key,Damage,Caliber\nFrag,40,40mm\nSmoke,0,40mm\n");
	const FString ammo = MakeProvisionalGuid("/Project/Data/Набої.frt").ToString();
	tree.WriteProjectContent(
		"Weapons/Rifle.frt",
		FString::Format(
			"$type: DocTest.Weapon\nDisplayName: Rifle\nDamage: 31\nAmmo: {{ $asset: {}, row: Rifle556 }}\n", ammo)
			.View());
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 4u });

	bool bSnapshotKept = false;
	const SStart quiesced = RunQuiescedStart(tree, pool, bSnapshotKept);
	EXPECT_GT(quiesced.Counters.Analyzed, 0u) << "a cold start";
	EXPECT_EQ(quiesced.PartCount, 3) << "the main-thread step's computed tag, before the exit snapshot";
	EXPECT_EQ(quiesced.Dps, 62);
	EXPECT_TRUE(bSnapshotKept) << "the barrier and ShutDown after Quiesce write nothing";

	const SStart next = RunStart(tree, pool);
	EXPECT_EQ(next.ProjectSnapshot, ESnapshotFileState::Loaded);
	EXPECT_EQ(next.Counters.Analyzed, 0u) << next.Dump.CStr();
	EXPECT_EQ(next.Counters.Hashed, 0u);
	EXPECT_EQ(next.Counters.ReEvaluated, 0u);
	EXPECT_EQ(next.Counters.DeferredGathers, 0u) << "every game type table came back with its tags";
	EXPECT_EQ(next.PartCount, 3);
	EXPECT_EQ(next.Dump, quiesced.Dump);
}
