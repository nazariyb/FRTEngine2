// A validator's DATA007 against a document analyzed in the same pass (§6.8 layer 2, M5 open item 14). A worker's
// validator looks rows up in the view its Analyze was submitted with, so a weapon whose ammo table arrives in the same
// batch, or commits while the weapon's job runs, failed against a registry without the table. The commit that brings the
// table (or the weapon's late result) flags the weapon StaleTags through the reverse reference index and its own edges,
// and its folder's next scan analyzes it again: the stale DATA007 goes. A row added later to the table clears a
// referrer's DATA007 the same way, and analyzes nothing else (a referrer without DATA007 stays as it is). A row removed
// from the table reaches the weapon whose validator found it and passed: it is analyzed again and reports DATA007. So does
// an id that leads to another row than before: an alias's, which a row of that very id takes over, or that moves to another
// row. A sub-asset that goes or comes does the same for the weapons that name one of its file. The id ledger read at a start, which
// leads an id to the row it named in the last session too, has nobody analyze. A weapon that was analyzed while the plugin of its
// table was away is analyzed again by the start that has the table from the snapshot beneath the journal.
// A record that a commit brings is judged by its references as they are now, passed or failed: one that leads elsewhere than in
// the view its validators looked in has it analyzed again, and none that it named before counts. One that passed without what it
// names is left alone when that comes.
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Documents/DocumentTestTypes.h"
#include "Assets/Query/QueryTestFixture.h"
#include "Assets/Registry/AssetRegistryTestAccess.h"
#include "Assets/Registry/RegistryTestFixture.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Reflect/ScopedTestTypes.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetId.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Registry/RegistryDelta.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryStore.h"
#include "Assets/Registry/RegistryView.h"
#include "Jobs/WorkerPool.h"
#include "Reflect/DataTree.h"
#include "Reflect/DataTreeYaml.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::assets::registry_test;
using namespace frt::test::documents;


namespace
{
SAssetRegistryDesc MakeDesc (const test::rules::CRulesTree& Tree, jobs::CWorkerPool& Pool, uint32 AnalyzeBatchFiles)
{
	SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const CMountTable>(Tree.Resolve());
	desc.Pool = &Pool;
	desc.AnalyzeBatchFiles = AnalyzeBatchFiles;
	return desc;
}

bool Settle (jobs::CWorkerPool& Pool, CAssetRegistry& Registry)
{
	return test::WaitUntil([&]
	{
		Pool.PumpCompletions();
		Registry.Pump();
		return Registry.IsIdle();
	}, std::chrono::seconds(60));
}

size_t CountProblems (const CRegistryView& View, FStringView Subject, uint32 Code)
{
	size_t count = 0u;
	View.ForEachDiagnosticAt(
		Subject, [&] (EProblemSource, const SDiagnostic& Diagnostic) { count += Diagnostic.Code == Code ? 1u : 0u; });
	return count;
}

ERecordFlags GetFlags (const CRegistryView& View, FStringView Path)
{
	SAssetData data;
	const SRecordId record = FindRecord(View, Path);
	return record.IsValid() && View.GetRecord(record, data) ? data.Flags : ERecordFlags::None;
}

FString MakeWeapon (FStringView Name, FStringView Row)
{
	return FString::Format(
		"$type: DocTest.Weapon\nDisplayName: {}\nAmmo: {{ $asset: {}, row: {} }}\n", Name,
		MakeProvisionalGuid("/Project/Data/Ammo.frt").ToString(), Row);
}

constexpr FStringView AmmoTable =
	"$type: frt.DataTable\n$rowType: DocTest.AmmoRow\nRows:\n  Rifle556: { Damage: 10, Caliber: \"5.56\" }\n";

// The weapon's Analyze waits (on its worker, its view already taken) until the test has seen the table committed.
std::atomic<bool> GHoldRifle = false;
std::atomic<bool> GRifleHeld = false;

void HoldRifleUntilReleased (FStringView MountPath)
{
	if (!MountPath.EndsWith("Rifle.frt"))
	{
		return;
	}
	GRifleHeld = true;
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
	while (GHoldRifle.load() && std::chrono::steady_clock::now() < deadline)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
}

// ---------------- Store level: a table whose rows' ids move, and the weapons that name them ----------------

constexpr FStringLiteral AmmoPath = "/Project/Data/Ammo.frt";


struct SRow
{
	FStringView Key;
	FStringView PinnedTo;   // the key whose id the row keeps (its $id pin); empty: its own key's
};


SRegistryDelta MakeAmmo (std::initializer_list<SRow> Rows)
{
	SRecordUpsert table = query_test::MakeRecord(AmmoPath, reflect::core_types::Get().DataTable, "Document");
	table.Flags = ERecordFlags::Primary;
	for (const SRow& row : Rows)
	{
		SSubEntryDecl sub;
		sub.Label = FString(row.Key);
		sub.SubId = MakeRowId(row.PinnedTo.IsEmpty() ? row.Key : row.PinnedTo);
		sub.Type = test::CScopedTestTypes::Find<SAmmoRow>();
		sub.Flags = row.PinnedTo.IsEmpty() ? ERecordFlags::None : ERecordFlags::PinnedId;
		table.SubEntries.push_back(std::move(sub));
	}
	AppendRenamedSubAliases(table.Guid, table.SubEntries, table.Aliases);
	SRegistryDelta delta;
	delta.FileUpserts.push_back(query_test::MakeFile(AmmoPath, 100u));
	delta.RecordUpserts.push_back(std::move(table));
	return delta;
}

// A store of the table and two weapons, both analyzed without a problem: ByMoney names the id of the key Money, ByGold Gold's.
void CommitWeapons (CRegistryStore& Store, std::initializer_list<SRow> Rows)
{
	SRegistryDelta delta = MakeAmmo(Rows);
	delta.Mounts.push_back(SMountUpsert { "Project", false, ProjectMountId });
	for (const auto& [path, key] : {
		std::pair<FStringView, FStringView>("/Project/ByMoney.frt", "Money"),
		std::pair<FStringView, FStringView>("/Project/ByGold.frt", "Gold")
	})
	{
		SRecordUpsert weapon = query_test::MakeRecord(path, test::CScopedTestTypes::Find<SWeaponData>(), "Document");
		SEdgeDecl edge;
		edge.Target = SAssetId { MakeProvisionalGuid(AmmoPath), MakeRowId(key) };
		edge.TargetPath = FString(AmmoPath);
		edge.Flags = EDepFlags::Declared | EDepFlags::Row;
		edge.FieldPath = "Ammo";
		edge.ExpectedType = test::CScopedTestTypes::Find<SAmmoRow>();
		weapon.Edges.push_back(std::move(edge));
		delta.FileUpserts.push_back(query_test::MakeFile(path, 100u));
		delta.RecordUpserts.push_back(std::move(weapon));
	}
	Store.Commit(std::move(delta));
}

SRegistryDelta MakeLedger ()
{
	const SGuid table = MakeProvisionalGuid(AmmoPath);
	SRegistryDelta delta;
	delta.IdLedgers.push_back(SIdLedgerSet {
		"Project", { SIdLedgerAlias { SAssetId { table, MakeRowId("Money") }, SAssetId { table, MakeRowId("Gold") } } }
	});
	return delta;
}

// The files Delta's commit has analyzed again.
std::vector<FString> CommitAndGetRevalidated (CRegistryStore& Store, SRegistryDelta Delta)
{
	Store.Commit(std::move(Delta));
	return Store.GetLastCommitStats().RevalidateFiles;
}
}


TEST(ValidatorRecheckTest, AWeaponAnalyzedInOneBatchWithItsAmmoTableLosesTheDataProblemOfTheMissingTable)
{
	const test::CScopedTestTypes types { test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<SWeaponData>() };
	ASSERT_TRUE(types.IsRegistered());
	const test::rules::CRulesTree tree("Перевірка в одній партії");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	tree.WriteProjectContent("Data/Ammo.frt", AmmoTable);
	tree.WriteProjectContent("Weapons/Rifle.frt", MakeWeapon("Rifle", "Rifle556").View());
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	CAssetRegistry registry(MakeDesc(tree, pool, 64u));   // both files in one Analyze job: one delta, one commit
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	ASSERT_TRUE(Settle(pool, registry));

	const CRegistryView& view = registry.Live();
	ASSERT_TRUE(FindRecord(view, "/Project/Weapons/Rifle.frt").IsValid()) << Dump(view).CStr();
	ASSERT_TRUE(FindRecord(view, "/Project/Data/Ammo.frt#Rifle556").IsValid()) << Dump(view).CStr();
	EXPECT_EQ(CountProblems(view, "/Project/Weapons/Rifle.frt", Data007), 0u)
		<< "validated again once its table was in: " << Dump(view).CStr();
	EXPECT_EQ(registry.GetCounters().Revalidated, 1u) << "the weapon alone; the table has no DATA007";
	EXPECT_FALSE(HasAnyFlags(GetFlags(view, "/Project/Weapons/Rifle.frt"), ERecordFlags::StaleTags));
	registry.ShutDown();
}

TEST(ValidatorRecheckTest, AWeaponWhoseJobRanWhileItsTableCommittedIsValidatedAgainAfterItsOwnCommit)
{
	const test::CScopedTestTypes types { test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<SWeaponData>() };
	ASSERT_TRUE(types.IsRegistered());
	const test::rules::CRulesTree tree("Перевірка під час коміту");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	tree.WriteProjectContent("Data/Ammo.frt", AmmoTable);
	tree.WriteProjectContent("Weapons/Rifle.frt", MakeWeapon("Rifle", "Rifle556").View());
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	CAssetRegistry registry(MakeDesc(tree, pool, 1u));   // a job per file: the table commits on its own
	GHoldRifle = true;
	GRifleHeld = false;
	registry.SetAnalyzeHookForTest(&HoldRifleUntilReleased);
	registry.Start();
	// The table commits while the weapon's job (submitted with the view before it) waits; then the weapon's result commits.
	const bool bTableIn = test::WaitUntil([&]
	{
		pool.PumpCompletions();
		registry.Pump();
		return GRifleHeld.load() && FindRecord(registry.Live(), "/Project/Data/Ammo.frt#Rifle556").IsValid();
	}, std::chrono::seconds(20));
	GHoldRifle = false;
	ASSERT_TRUE(bTableIn);
	registry.SetAnalyzeHookForTest(nullptr);
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	ASSERT_TRUE(Settle(pool, registry));

	const CRegistryView& view = registry.Live();
	ASSERT_TRUE(FindRecord(view, "/Project/Weapons/Rifle.frt").IsValid()) << Dump(view).CStr();
	EXPECT_EQ(CountProblems(view, "/Project/Weapons/Rifle.frt", Data007), 0u)
		<< "its table committed after its view, before its result: " << Dump(view).CStr();
	EXPECT_EQ(registry.GetCounters().Revalidated, 1u);
	registry.ShutDown();
}

TEST(ValidatorRecheckTest, ARowAddedToTheTableClearsTheDataProblemOfTheWeaponThatNamesItAndAnalyzesNothingElse)
{
	const test::CScopedTestTypes types { test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<SWeaponData>() };
	ASSERT_TRUE(types.IsRegistered());
	const test::rules::CRulesTree tree("Рядок додано пізніше");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	tree.WriteProjectContent("Data/Ammo.frt", AmmoTable);
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	CAssetRegistry registry(MakeDesc(tree, pool, 16u));
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	ASSERT_TRUE(Settle(pool, registry));
	tree.WriteProjectContent("Weapons/Rifle.frt", MakeWeapon("Rifle", "Rifle556").View());
	tree.WriteProjectContent("Weapons/Carbine.frt", MakeWeapon("Carbine", "Carbine762").View());
	const FString weapons[] = { FString("/Project/Weapons") };
	ASSERT_TRUE(registry.ScanPathsSynchronous(weapons, 60.0));
	ASSERT_TRUE(Settle(pool, registry));
	ASSERT_EQ(CountProblems(registry.Live(), "/Project/Weapons/Carbine.frt", Data007), 1u)
		<< Dump(registry.Live()).CStr();
	ASSERT_EQ(CountProblems(registry.Live(), "/Project/Weapons/Rifle.frt", Data007), 0u);
	const uint64 analyzedBefore = registry.GetCounters().Analyzed;
	const uint64 revalidatedBefore = registry.GetCounters().Revalidated;

	tree.WriteProjectContent(
		"Data/Ammo.frt", FString::Format("{}  Carbine762: {{ Damage: 14, Caliber: \"7.62\" }}\n", AmmoTable).View());
	const FString data[] = { FString("/Project/Data") };
	ASSERT_TRUE(registry.ScanPathsSynchronous(data, 60.0));
	ASSERT_TRUE(Settle(pool, registry));

	const CRegistryView& view = registry.Live();
	EXPECT_EQ(CountProblems(view, "/Project/Weapons/Carbine.frt", Data007), 0u) << Dump(view).CStr();
	EXPECT_EQ(registry.GetCounters().Revalidated - revalidatedBefore, 1u)
		<< "the carbine alone: the rifle had no DATA007";
	EXPECT_EQ(registry.GetCounters().Analyzed - analyzedBefore, 2u) << "the table and the carbine, nothing else";
	EXPECT_FALSE(HasAnyFlags(GetFlags(view, "/Project/Weapons/Carbine.frt"), ERecordFlags::StaleTags));
	registry.ShutDown();
}

TEST(ValidatorRecheckTest, ARowRemovedFromTheTableGivesTheWeaponWhoseValidatorFoundItTheDataProblem)
{
	const test::CScopedTestTypes types { test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<SWeaponData>() };
	ASSERT_TRUE(types.IsRegistered());
	const test::rules::CRulesTree tree("Рядок вилучено");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	tree.WriteProjectContent(
		"Data/Ammo.frt", FString::Format("{}  Pistol9: {{ Damage: 7, Caliber: \"9mm\" }}\n", AmmoTable).View());
	tree.WriteProjectContent("Weapons/Rifle.frt", MakeWeapon("Rifle", "Rifle556").View());
	tree.WriteProjectContent("Weapons/Pistol.frt", MakeWeapon("Pistol", "Pistol9").View());
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	CAssetRegistry registry(MakeDesc(tree, pool, 16u));
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	ASSERT_TRUE(Settle(pool, registry));
	ASSERT_EQ(CountProblems(registry.Live(), "/Project/Weapons/Rifle.frt", Data007), 0u)
		<< Dump(registry.Live()).CStr();
	ASSERT_EQ(CountProblems(registry.Live(), "/Project/Weapons/Pistol.frt", Data007), 0u);
	const uint64 analyzedBefore = registry.GetCounters().Analyzed;
	const uint64 revalidatedBefore = registry.GetCounters().Revalidated;

	tree.WriteProjectContent(
		"Data/Ammo.frt",
		"$type: frt.DataTable\n$rowType: DocTest.AmmoRow\nRows:\n  Pistol9: { Damage: 7, Caliber: \"9mm\" }\n");
	const FString data[] = { FString("/Project/Data") };
	ASSERT_TRUE(registry.ScanPathsSynchronous(data, 60.0));
	ASSERT_TRUE(Settle(pool, registry));

	const CRegistryView& view = registry.Live();
	EXPECT_EQ(CountProblems(view, "/Project/Weapons/Rifle.frt", Data007), 1u)
		<< "its ammo row is gone: " << Dump(view).CStr();
	EXPECT_EQ(CountProblems(view, "/Project/Weapons/Pistol.frt", Data007), 0u);
	EXPECT_EQ(registry.GetCounters().Revalidated - revalidatedBefore, 1u)
		<< "the rifle alone: the pistol's row is still there";
	EXPECT_EQ(registry.GetCounters().Analyzed - analyzedBefore, 2u) << "the table and the rifle, nothing else";
	EXPECT_FALSE(HasAnyFlags(GetFlags(view, "/Project/Weapons/Rifle.frt"), ERecordFlags::StaleTags));
	registry.ShutDown();
}

TEST(
	ValidatorRecheckTest, AWeaponEditedWhileItsTablesPluginWasAwayIsValidatedAgainWhenThePluginIsBackOverTheSameJournal)
{
	const test::CScopedTestTypes types { test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<SWeaponData>() };
	ASSERT_TRUE(types.IsRegistered());
	const test::rules::CRulesTree tree("Плагін повернувся");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	tree.WritePluginContent("Ammo", "Data/Ammo.frt", AmmoTable);
	const auto writeWeapon = [&] (FStringView Name)
	{
		tree.WriteProjectContent(
			"Weapons/Rifle.frt",
			FString::Format(
				"$type: DocTest.Weapon\nDisplayName: {}\nAmmo: {{ $asset: {}, row: Rifle556 }}\n", Name,
				MakeProvisionalGuid("/Plugin.Ammo/Data/Ammo.frt").ToString()).View());
	};
	writeWeapon("Rifle");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	// One process: how many files it analyzed, and the weapon's DATA007 when it ends. Only the first writes a snapshot.
	const auto run = [&] (bool bSnapshot)
	{
		SAssetRegistryDesc desc = MakeDesc(tree, pool, 64u);
		desc.bWriter = true;
		desc.bSnapshotAtShutDown = bSnapshot;
		desc.SnapshotBatchRecords = 1000000u;
		desc.SnapshotIdleSeconds = 3600.0;
		CAssetRegistry registry(std::move(desc));
		registry.Start();
		EXPECT_TRUE(registry.WaitForInitialScan(60.0) && Settle(pool, registry));
		EXPECT_TRUE(FindRecord(registry.Live(), "/Project/Weapons/Rifle.frt").IsValid());
		const std::pair<uint64, size_t> result(
			registry.GetCounters().Analyzed, CountProblems(registry.Live(), "/Project/Weapons/Rifle.frt", Data007));
		registry.ShutDown();
		return result;
	};
	EXPECT_EQ(run(true).second, 0u);
	// A scanner that still has a file of the folder open holds the folder where it is.
	const auto move = [] (const std::filesystem::path& From, const std::filesystem::path& To)
	{
		return test::WaitUntil([&]
		{
			std::error_code ec;
			std::filesystem::rename(From, To, ec);
			return !ec;
		}, std::chrono::seconds(20));
	};
	const std::filesystem::path away = tree.PluginDir("Ammo").parent_path().parent_path() / "Away";
	ASSERT_TRUE(move(tree.PluginDir("Ammo"), away));
	writeWeapon("Long rifle");
	EXPECT_EQ(run(false), (std::pair<uint64, size_t>(1u, 1u))) << "the weapon was edited, and its table is not there";
	ASSERT_TRUE(move(away, tree.PluginDir("Ammo")));
	EXPECT_EQ(run(false), (std::pair<uint64, size_t>(1u, 0u)))
		<< "no file changed, but the snapshot gives the table again";
	EXPECT_EQ(run(false), (std::pair<uint64, size_t>(0u, 0u))) << "the last process had the mounts of this one";
}

TEST(ValidatorRecheckTest, AWeaponWhoseAmmoIdLeadsToAnotherRowThanBeforeIsValidatedAgainAndNoOther)
{
	const test::CScopedTestTypes types { test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<SWeaponData>() };
	ASSERT_TRUE(types.IsRegistered());
	const std::vector<FString> byMoney = { FString("/Project/ByMoney.frt") };
	{
		// Gold's row has the key Money and gives it up to a new row, whose id is that key's own.
		CRegistryStore store;
		CommitWeapons(store, { { "Money", "Gold" } });
		EXPECT_EQ(CommitAndGetRevalidated(store, MakeAmmo({ { "Tin", "Gold" }, { "Money" } })), byMoney)
			<< "the id is a row's own now";
		EXPECT_TRUE(HasAnyFlags(GetFlags(store.Live(), "/Project/ByMoney.frt"), ERecordFlags::StaleTags));
	}
	{
		CRegistryStore store;
		CommitWeapons(store, { { "Tin", "Gold" }, { "Money" } });
		EXPECT_EQ(CommitAndGetRevalidated(store, MakeAmmo({ { "Money", "Gold" } })), byMoney) << "and an alias's again";
	}
	{
		CRegistryStore store;
		CommitWeapons(store, { { "Money", "Gold" }, { "Coin", "Silver" } });
		EXPECT_EQ(CommitAndGetRevalidated(store, MakeAmmo({ { "Coin", "Gold" }, { "Money", "Silver" } })), byMoney)
			<< "two pinned rows swapped their keys";
	}
	{
		// The ledger's line, which stays in the index beside the row that takes the id over.
		CRegistryStore store;
		CommitWeapons(store, { { "Tin", "Gold" } });
		store.Commit(MakeLedger());
		EXPECT_EQ(CommitAndGetRevalidated(store, MakeAmmo({ { "Tin", "Gold" }, { "Money" } })), byMoney)
			<< "the ledger's id is a row's own now";
	}
	{
		// The id stays with Gold's row, whatever key the row has and whichever alias names it.
		CRegistryStore store;
		CommitWeapons(store, { { "Money", "Gold" } });
		store.Commit(MakeLedger());
		EXPECT_EQ(CommitAndGetRevalidated(store, MakeAmmo({ { "Tin", "Gold" } })), std::vector<FString> {})
			<< "the same row, by the ledger's line";
		EXPECT_EQ(
			CommitAndGetRevalidated(store, MakeAmmo({ { "Money", "Gold" }, { "Coin" } })), std::vector<FString> {})
			<< "the same row, by its own alias";
	}
}

// A sub-asset's id is the one its label gives, there or not, so a reference by the id or by that label says the same before and
// after. Seen failing with a table's rows alone followed: only the weapon that names it in another case, whose target does
// change, was validated again.
TEST(ValidatorRecheckTest, AWeaponIsValidatedAgainWhenTheSubAssetItNamesGoesAndAFailedOneWhenItComes)
{
	const test::CScopedTestTypes types { test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<SWeaponData>() };
	ASSERT_TRUE(types.IsRegistered());
	constexpr FStringLiteral heroPath = "/Project/Hero.gltf";
	const auto makeHero = [&] (std::initializer_list<FStringView> Labels, uint64 IdOfFirst = 0u)
	{
		SRecordUpsert hero = query_test::MakeRecord(heroPath, reflect::core_types::Get().Model, "Model.Gltf");
		for (const FStringView label : Labels)
		{
			hero.SubEntries.push_back(SSubEntryDecl {
				FString(label), hero.SubEntries.empty() ? IdOfFirst : 0u, reflect::core_types::Get().Texture,
				ERecordFlags::None, {}
			});
		}
		AppendRenamedSubAliases(hero.Guid, hero.SubEntries, hero.Aliases);
		SRegistryDelta delta;
		delta.FileUpserts.push_back(query_test::MakeFile(heroPath, 100u));
		delta.RecordUpserts.push_back(std::move(hero));
		return delta;
	};
	// Four weapons, each with one reference to a part of the model; those of Failed have the DATA007 of a validator.
	const auto commitWeapons = [&] (
		CRegistryStore& Store,
		std::initializer_list<FStringView> Labels,
		std::initializer_list<FStringView> Failed)
	{
		SRegistryDelta model = makeHero(Labels);
		model.Mounts.push_back(SMountUpsert { "Project", false, ProjectMountId });
		Store.Commit(std::move(model));   // on its own: the weapons were validated against it
		SRegistryDelta delta;
		const auto add = [&] (FStringView Path, SEdgeDecl Edge)
		{
			Edge.Flags = EDepFlags::Declared;
			Edge.FieldPath = "Icon";
			Edge.ExpectedType = reflect::core_types::Get().Texture;
			SRecordUpsert weapon =
				query_test::MakeRecord(Path, test::CScopedTestTypes::Find<SWeaponData>(), "Document");
			weapon.Edges.push_back(std::move(Edge));
			delta.FileUpserts.push_back(query_test::MakeFile(Path, 100u));
			delta.RecordUpserts.push_back(std::move(weapon));
		};
		SEdgeDecl byId;
		byId.Target = SAssetId { MakeProvisionalGuid(heroPath), MakeSubId("image:Oak") };
		add("/Project/ById.frt", byId);
		add("/Project/ByLabel.frt", MakePathEdge("/Project/Hero.gltf#image:Oak"));
		add("/Project/ByOtherCase.frt", MakePathEdge("/Project/Hero.gltf#image:oak"));
		add("/Project/Other.frt", MakePathEdge("/Project/Hero.gltf#image:Pine"));
		for (const FStringView path : Failed)
		{
			delta.Problems.push_back(SProblemsSet {
				FString(path),
				EProblemSource::Analyze,
				{
					SDiagnostic { ESeverity::Error, Data007, FString(path), FString(), 0u, 0u, "Icon", "no such icon" }
				}
			});
		}
		Store.Commit(std::move(delta));
	};
	using FPaths = std::vector<FString>;
	{
		CRegistryStore store;
		commitWeapons(store, { "image:Oak", "image:Pine" }, {});
		EXPECT_EQ(
			CommitAndGetRevalidated(store, makeHero({ "image:Pine" })),
			(FPaths { "/Project/ById.frt", "/Project/ByLabel.frt", "/Project/ByOtherCase.frt" }))
			<< "Oak went; the one that names Pine lost nothing";
	}
	{
		CRegistryStore store;
		commitWeapons(store, { "image:Oak", "image:Pine" }, {});
		EXPECT_EQ(
			CommitAndGetRevalidated(store, makeHero({ "image:Elm", "image:Pine" }, MakeSubId("image:Oak"))),
			FPaths { "/Project/ByOtherCase.frt" })
			<< "Oak was renamed: its id and the label it had lead to it still, that label in another case does not";
	}
	{
		CRegistryStore store;
		commitWeapons(store, { "image:Pine" }, { "/Project/ById.frt", "/Project/ByLabel.frt" });
		EXPECT_EQ(
			CommitAndGetRevalidated(store, makeHero({ "image:Pine", "image:Oak" })),
			(FPaths { "/Project/ById.frt", "/Project/ByLabel.frt" }))
			<< "Oak came: what their validators missed may be there; the others passed";
	}
}

TEST(ValidatorRecheckTest, TheIdLedgerReadAfterTheSnapshotAnalyzesNoWeaponAgainForTheRowThatItsLineNames)
{
	// A snapshot holds no ledger, so at every start a reference by an id that only the ledger knows leads to no row until the
	// ledgers are read, a commit later: it has lost nothing then.
	const test::CScopedTestTypes types { test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<SWeaponData>() };
	ASSERT_TRUE(types.IsRegistered());
	CRegistryStore store;
	CommitWeapons(store, { { "Tin", "Gold" } });
	CRegistryStore next;
	next.AdoptImage(store.Live().ExportImage({}), 1u);
	const auto countGold = [&]
	{
		return next.Live().GetRowReferrerCount(FindRecord(next.Live(), AmmoPath), MakeRowId("Gold"));
	};
	ASSERT_EQ(countGold(), 1u) << "ByGold alone";
	EXPECT_EQ(CommitAndGetRevalidated(next, MakeLedger()), std::vector<FString> {});
	EXPECT_EQ(countGold(), 2u) << "ByMoney too, by the ledger's line";
}

// ---------------- Store level: a weapon that comes with its reference, or after what the reference names ----------------


namespace
{
SEdgeDecl EdgeToRow (FStringView Key)
{
	SEdgeDecl edge;
	edge.Target = SAssetId { MakeProvisionalGuid(AmmoPath), MakeRowId(Key) };
	edge.TargetPath = FString(AmmoPath);
	return edge;
}

SEdgeDecl EdgeByName (FStringView Text)
{
	SEdgeDecl edge;
	edge.TargetName = FString(Text);
	return edge;
}

// A weapon at Path with one reference; bFailed: with a validator's DATA007.
void AddWeapon (SRegistryDelta& Delta, FStringView Path, SEdgeDecl Edge, bool bFailed = false)
{
	Edge.Flags = EDepFlags::Declared | EDepFlags::Row;
	Edge.FieldPath = "Ammo";
	Edge.ExpectedType = test::CScopedTestTypes::Find<SAmmoRow>();
	SRecordUpsert weapon = query_test::MakeRecord(Path, test::CScopedTestTypes::Find<SWeaponData>(), "Document");
	weapon.Edges.push_back(std::move(Edge));
	Delta.FileUpserts.push_back(query_test::MakeFile(Path, 100u));
	Delta.RecordUpserts.push_back(std::move(weapon));
	SProblemsSet problems { FString(Path), EProblemSource::Analyze, {} };
	if (bFailed)
	{
		problems.Diagnostics.push_back(
			SDiagnostic { ESeverity::Error, Data007, FString(Path), FString(), 0u, 0u, "Ammo", "no such row" });
	}
	Delta.Problems.push_back(std::move(problems));
}

void CommitTable (CRegistryStore& Store, std::initializer_list<SRow> Rows)
{
	SRegistryDelta delta = MakeAmmo(Rows);
	delta.Mounts.push_back(SMountUpsert { "Project", false, ProjectMountId });
	Store.Commit(std::move(delta));
}

using FPaths = std::vector<FString>;
}


TEST(ValidatorRecheckTest, AWeaponThatFailedOnAKeyItsTableTakesInTheSameCommitIsValidatedAgain)
{
	// The row keeps its id and its place, so the table's record and its row's are the ones of before: the key alone is new.
	const test::CScopedTestTypes types { test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<SWeaponData>() };
	ASSERT_TRUE(types.IsRegistered());
	for (const bool bTableFirst : { true, false })
	{
		SCOPED_TRACE(bTableFirst ? "table first" : "weapons first");
		const auto addWeapons = [] (SRegistryDelta& Delta)
		{
			AddWeapon(Delta, "/Project/ById.frt", EdgeToRow("Rifle556"), true);
			AddWeapon(Delta, "/Project/ByLabel.frt", MakePathEdge("/Project/Data/Ammo.frt#Rifle556"), true);
			AddWeapon(Delta, "/Project/ByName.frt", EdgeByName("DataTable:Ammo#Rifle556"), true);
			AddWeapon(Delta, "/Project/ByGhost.frt", EdgeByName("DataTable:Ammo#Ghost"), true);
		};
		CRegistryStore store;
		CommitTable(store, { { "Rifle" } });
		SRegistryDelta delta;
		if (!bTableFirst)
		{
			addWeapons(delta);
		}
		SRegistryDelta table = MakeAmmo({ { "Rifle556", "Rifle" } });
		delta.FileUpserts.push_back(std::move(table.FileUpserts[0]));
		delta.RecordUpserts.push_back(std::move(table.RecordUpserts[0]));
		if (bTableFirst)
		{
			addWeapons(delta);
		}
		EXPECT_EQ(
			CommitAndGetRevalidated(store, std::move(delta)),
			(FPaths { "/Project/ById.frt", "/Project/ByLabel.frt", "/Project/ByName.frt" }))
			<< "Ghost is no key before and after";
		SRegistryDelta again;
		AddWeapon(again, "/Project/ById.frt", EdgeToRow("Rifle556"));
		AddWeapon(again, "/Project/ByLabel.frt", MakePathEdge("/Project/Data/Ammo.frt#Rifle556"));
		AddWeapon(again, "/Project/ByName.frt", EdgeByName("DataTable:Ammo#Rifle556"));
		EXPECT_EQ(CommitAndGetRevalidated(store, std::move(again)), FPaths {}) << "it settles";
	}
}

TEST(ValidatorRecheckTest, AWeaponThatFailedOnARowThatCameAndWentSinceItsViewIsNotValidatedAgain)
{
	// Its view had no table, and there is none now. A reference to the row from before then, dropped since, changes nothing.
	const test::CScopedTestTypes types { test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<SWeaponData>() };
	ASSERT_TRUE(types.IsRegistered());
	for (const bool bNamedBefore : { true, false })
	{
		SCOPED_TRACE(bNamedBefore ? "another weapon named the row before" : "nobody named the row before");
		CRegistryStore store;
		SRegistryDelta first;
		first.Mounts.push_back(SMountUpsert { "Project", false, ProjectMountId });
		AddWeapon(first, "/Project/Other.frt", EdgeToRow(bNamedBefore ? "Tin" : "Gold"), true);
		store.Commit(std::move(first));
		SRegistryDelta second;
		AddWeapon(second, "/Project/Other.frt", EdgeToRow("Gold"), true);
		store.Commit(std::move(second));
		const std::shared_ptr<const CRegistryView> view = store.Acquire();
		store.Commit(MakeAmmo({ { "Tin" } }));
		SRegistryDelta delta;
		delta.FileRemoves.push_back(FString(AmmoPath));
		AddWeapon(delta, "/Project/ByTin.frt", EdgeToRow("Tin"), true);
		delta.ValidatedAtRevision = view->GetRevision();
		delta.ValidatedIn = view;
		EXPECT_EQ(CommitAndGetRevalidated(store, std::move(delta)), FPaths {});
	}
}

TEST(ValidatorRecheckTest, AWeaponThatPassedOnARowThatWentBeforeOrWithItsOwnCommitIsValidatedAgain)
{
	const test::CScopedTestTypes types { test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<SWeaponData>() };
	ASSERT_TRUE(types.IsRegistered());
	const auto addWeapons = [] (SRegistryDelta& Delta, bool bFailed)
	{
		AddWeapon(Delta, "/Project/ById.frt", EdgeToRow("Sword"), bFailed);
		AddWeapon(Delta, "/Project/ByLabel.frt", MakePathEdge("/Project/Data/Ammo.frt#Sword"), bFailed);
		AddWeapon(Delta, "/Project/ByName.frt", EdgeByName("DataTable:Ammo#Sword"), bFailed);
		AddWeapon(Delta, "/Project/ByTin.frt", EdgeToRow("Tin"));
	};
	const FPaths lost { "/Project/ById.frt", "/Project/ByLabel.frt", "/Project/ByName.frt" };
	const FPaths all { "/Project/ById.frt", "/Project/ByLabel.frt", "/Project/ByName.frt", "/Project/ByTin.frt" };
	enum class EWhen
	{
		OneCommit,
		ACommitLater,
		ACommitLaterWithoutTheView,
		AfterAWeaponThatNamesItToo,
		AfterAnEarlierSaveOfItsOwn
	};
	for (const EWhen when : {
		EWhen::OneCommit, EWhen::ACommitLater, EWhen::ACommitLaterWithoutTheView, EWhen::AfterAWeaponThatNamesItToo,
		EWhen::AfterAnEarlierSaveOfItsOwn
	})
	{
		SCOPED_TRACE(static_cast<int32>(when));
		CRegistryStore store;
		CommitTable(store, { { "Sword" }, { "Tin" } });
		if (when == EWhen::AfterAWeaponThatNamesItToo)
		{
			SRegistryDelta other;   // the reference's target is known, so the commit of the weapons resolves nothing
			AddWeapon(other, "/Project/Other.frt", EdgeToRow("Sword"));
			AddWeapon(other, "/Project/OtherByLabel.frt", MakePathEdge("/Project/Data/Ammo.frt#Sword"));
			AddWeapon(other, "/Project/OtherByName.frt", EdgeByName("DataTable:Ammo#Sword"));
			store.Commit(std::move(other));
		}
		else if (when == EWhen::AfterAnEarlierSaveOfItsOwn)
		{
			SRegistryDelta earlier;   // the table's commit flags them, and the Analyze that began before it must not end that
			addWeapons(earlier, false);
			store.Commit(std::move(earlier));
		}
		const std::shared_ptr<const CRegistryView> view = store.Acquire();
		SRegistryDelta delta = MakeAmmo({ { "Tin" } });
		if (when != EWhen::OneCommit)
		{
			store.Commit(std::move(delta));
			delta = SRegistryDelta {};
			delta.ValidatedAtRevision = view->GetRevision();
			delta.ValidatedIn = when != EWhen::ACommitLaterWithoutTheView ? view : nullptr;
		}
		addWeapons(delta, false);
		EXPECT_EQ(
			CommitAndGetRevalidated(store, std::move(delta)), when != EWhen::ACommitLaterWithoutTheView ? lost : all)
			<< "Tin is there, and was: only that view can tell";
		SRegistryDelta again;
		addWeapons(again, true);
		EXPECT_EQ(CommitAndGetRevalidated(store, std::move(again)), FPaths {})
			<< "it settles, by a view that has no Sword";
	}
}

TEST(ValidatorRecheckTest, AWeaponThatNoLongerNamesTheRowItsTableLosesIsNotValidatedAgain)
{
	const test::CScopedTestTypes types { test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<SWeaponData>() };
	ASSERT_TRUE(types.IsRegistered());
	CRegistryStore store;
	CommitWeapons(store, { { "Money" }, { "Gold" } });
	SRegistryDelta delta = MakeAmmo({ { "Gold" } });
	AddWeapon(delta, "/Project/ByMoney.frt", EdgeToRow("Gold"));
	EXPECT_EQ(CommitAndGetRevalidated(store, std::move(delta)), FPaths {}) << "its validators looked for Gold";
}

TEST(ValidatorRecheckTest, AWeaponWhoseAmmoIdIsARowsOwnIsNotValidatedAgainWhenTheRowOfThatKeyGoes)
{
	// The row Money keeps Gold's id, and the row Coin has Money's: a reference by the id of the key Money names Coin.
	const test::CScopedTestTypes types { test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<SWeaponData>() };
	ASSERT_TRUE(types.IsRegistered());
	CRegistryStore store;
	CommitWeapons(store, { { "Money", "Gold" }, { "Coin", "Money" } });
	EXPECT_EQ(CommitAndGetRevalidated(store, MakeAmmo({ { "Coin", "Money" } })), (FPaths { "/Project/ByGold.frt" }));
}

TEST(ValidatorRecheckTest, AWeaponWhoseTableTakesAnotherGuidThatTheLedgerLeadsToIsValidatedAgainForTheRowItLoses)
{
	// The table's file and the ids of its rows stay; the ledger leads the old GUID's Gold to a row of the new one that is not there.
	const test::CScopedTestTypes types { test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<SWeaponData>() };
	ASSERT_TRUE(types.IsRegistered());
	const SGuid now = MakeProvisionalGuid("/Project/Data/Other.frt");
	CRegistryStore store;
	CommitWeapons(store, { { "Gold" }, { "Money" } });
	SRegistryDelta ledger;
	ledger.IdLedgers.push_back(SIdLedgerSet {
		"Project",
		{
			SIdLedgerAlias {
				SAssetId { MakeProvisionalGuid(AmmoPath), MakeRowId("Gold") },
				SAssetId { now, MakeRowId("Tin") }
			}
		}
	});
	store.Commit(std::move(ledger));
	SRegistryDelta delta = MakeAmmo({ { "Money", "Gold" } });
	delta.RecordUpserts[0].Guid = now;
	delta.RecordUpserts[0].Aliases.clear();
	AppendRenamedSubAliases(now, delta.RecordUpserts[0].SubEntries, delta.RecordUpserts[0].Aliases);
	EXPECT_EQ(
		CommitAndGetRevalidated(store, std::move(delta)), (FPaths { "/Project/ByMoney.frt", "/Project/ByGold.frt" }))
		<< "nothing leads to Money any more";
}

// ---------------- A record evaluated again from an older view: by the rules or its meta alone, without an Analyze ----------------


namespace
{
constexpr FStringView WeaponsRules = "FormatVersion: 1\nRules:\n  - { Match: \"*.frt\", Labels: [ Арсенал ] }\n";
constexpr FStringLiteral RiflePath = "/Project/Weapons/Rifle.frt";

std::vector<FString> LabelsOf (const CRegistryView& View, FStringView Path)
{
	std::vector<FString> labels;
	View.ForEachLabel(FindRecord(View, Path), [&] (FStringView Label, bool) { labels.push_back(FString(Label)); });
	return labels;
}
}


TEST(ValidatorRecheckTest, AWeaponWhoseLabelsChangeInTheScanThatFindsItsTableGoneIsValidatedAgain)
{
	// The table's removal is the scan's first commit, and flags the weapon; its re-evaluation, made from the view before that,
	// is a later one of the same scan.
	const test::CScopedTestTypes types { test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<SWeaponData>() };
	ASSERT_TRUE(types.IsRegistered());
	const test::rules::CRulesTree tree("Таблиця зникла, мітки змінились");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	tree.WriteProjectContent("Data/Ammo.frt", AmmoTable);
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	CAssetRegistry registry(MakeDesc(tree, pool, 16u));
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	ASSERT_TRUE(Settle(pool, registry));
	tree.WriteProjectContent("Weapons/Rifle.frt", MakeWeapon("Rifle", "Rifle556").View());
	const FString project[] = { FString("/Project") };
	ASSERT_TRUE(registry.ScanPathsSynchronous(project, 60.0));
	ASSERT_EQ(CountProblems(registry.Live(), RiflePath, Data007), 0u) << Dump(registry.Live()).CStr();

	std::error_code ec;
	ASSERT_TRUE(std::filesystem::remove(tree.Tree.ProjectContent() / "Data" / "Ammo.frt", ec));
	tree.WriteProjectContent("Weapons/Assets.yml", WeaponsRules);
	ASSERT_TRUE(registry.ScanPathsSynchronous(project, 60.0));
	ASSERT_TRUE(Settle(pool, registry));
	const CRegistryView& view = registry.Live();
	EXPECT_EQ(LabelsOf(view, RiflePath), (std::vector<FString> { "Арсенал" }));
	EXPECT_FALSE(FindRecord(view, AmmoPath).IsValid());
	EXPECT_EQ(CountProblems(view, RiflePath, Data007), 1u) << "its table is gone: " << Dump(view).CStr();
	EXPECT_FALSE(HasAnyFlags(GetFlags(view, RiflePath), ERecordFlags::StaleTags));
	registry.ShutDown();
}

TEST(ValidatorRecheckTest, AWeaponFlaggedWhileAScanReEvaluatesItStaysFlaggedUntilItIsAnalyzed)
{
	// What flags the weapon commits between the view the scan works on and the scan's own commit: a line of the id ledger that
	// leads the id it names to a row at last, or another mount's scan that takes the row away.
	const test::CScopedTestTypes types { test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<SWeaponData>() };
	ASSERT_TRUE(types.IsRegistered());
	for (const bool bLedger : { true, false })
	{
		SCOPED_TRACE(bLedger ? "a ledger's line" : "a row that goes");
		const test::rules::CRulesTree tree("Позначка під час перегляду");
		tree.WriteEngineRules("FormatVersion: 1\n");
		tree.WriteProjectRules("FormatVersion: 1\n");
		jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
		CAssetRegistry registry(MakeDesc(tree, pool, 16u));
		registry.Start();
		ASSERT_TRUE(registry.WaitForInitialScan(60.0));
		SAssetRegistryTestAccess::Commit(registry, MakeAmmo({ { bLedger ? "Gold" : "Money" } }));
		tree.WriteProjectContent("Weapons/Rifle.frt", MakeWeapon("Rifle", "Money").View());
		tree.WriteProjectContent("Weapons/Other.frt", "$type: DocTest.Weapon\nDisplayName: Other\n");
		const FString weapons[] = { FString("/Project/Weapons") };
		ASSERT_TRUE(registry.ScanPathsSynchronous(weapons, 60.0));
		ASSERT_EQ(CountProblems(registry.Live(), RiflePath, Data007), bLedger ? 1u : 0u)
			<< Dump(registry.Live()).CStr();

		tree.WriteProjectContent("Weapons/Assets.yml", WeaponsRules);
		ASSERT_TRUE(registry.RequestAnalyze("/Project/Weapons/Other.frt"));   // its folder's scan, which begins in the next Pump
		registry.Pump();
		SAssetRegistryTestAccess::Commit(registry, bLedger ? MakeLedger() : MakeAmmo({ { "Tin" } }));
		ASSERT_TRUE(HasAnyFlags(GetFlags(registry.Live(), RiflePath), ERecordFlags::StaleTags));
		ASSERT_TRUE(LabelsOf(registry.Live(), RiflePath).empty()) << "the scan has not committed yet";
		ASSERT_TRUE(Settle(pool, registry));
		const CRegistryView& view = registry.Live();
		EXPECT_EQ(LabelsOf(view, RiflePath), (std::vector<FString> { "Арсенал" }));
		EXPECT_EQ(CountProblems(view, RiflePath, Data007), bLedger ? 0u : 1u) << Dump(view).CStr();
		EXPECT_FALSE(HasAnyFlags(GetFlags(view, RiflePath), ERecordFlags::StaleTags));
		registry.ShutDown();
	}
}

TEST(ValidatorRecheckTest, ARecordWhoseMainThreadStepEndsWhileAScanReEvaluatesItKeepsTheStepsResult)
{
	const test::CScopedTestTypes types { test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<SWeaponData>() };
	ASSERT_TRUE(types.IsRegistered());
	const test::rules::CRulesTree tree("Крок під час перегляду");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	tree.WriteProjectContent("Weapons/Rifle.frt", "$type: DocTest.Weapon\nDisplayName: Rifle\nDamage: 31\n");
	tree.WriteProjectContent("Weapons/Other.frt", "$type: DocTest.Weapon\nDisplayName: Other\n");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	CAssetRegistry registry(MakeDesc(tree, pool, 16u));
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	ASSERT_TRUE(Settle(pool, registry));

	// The weapon as Analyze commits a type that no worker may construct: without its computed DPS, its step to come.
	const SRecordUpsert complete = MakeRecordUpsertFromView(registry.Live(), FindRecord(registry.Live(), RiflePath));
	SRegistryDelta pending;
	pending.RecordUpserts.push_back(complete);
	pending.RecordUpserts[0].Flags |= ERecordFlags::TagsPending;
	std::erase_if(pending.RecordUpserts[0].Tags, [] (const STagDecl& Tag) { return Tag.Key == "DPS"; });
	SAssetRegistryTestAccess::Commit(registry, SRegistryDelta(pending));
	tree.WriteProjectContent("Weapons/Assets.yml", WeaponsRules);
	ASSERT_TRUE(registry.RequestAnalyze("/Project/Weapons/Other.frt"));
	registry.Pump();
	ASSERT_TRUE(HasAnyFlags(GetFlags(registry.Live(), RiflePath), ERecordFlags::TagsPending)) << "as the scan sees it";
	SRegistryDelta step;
	SComputedTagsSet& computed = step.ComputedTags.emplace_back();
	computed.FileMountPath = RiflePath;
	computed.Type = test::CScopedTestTypes::Find<SWeaponData>();
	computed.Tags = { query_test::Int("DPS", 62) };
	SAssetRegistryTestAccess::Commit(registry, std::move(step));
	ASSERT_FALSE(HasAnyFlags(GetFlags(registry.Live(), RiflePath), ERecordFlags::TagsPending));
	ASSERT_TRUE(Settle(pool, registry));

	const CRegistryView& view = registry.Live();
	EXPECT_EQ(LabelsOf(view, RiflePath), (std::vector<FString> { "Арсенал" }));
	EXPECT_FALSE(HasAnyFlags(GetFlags(view, RiflePath), ERecordFlags::TagsPending)) << "no step is left to run";
	STagValue dps;
	EXPECT_TRUE(view.GetTag(FindRecord(view, RiflePath), "DPS", dps) && dps.AsInt64() == 62);
	EXPECT_TRUE(registry.GetPendingRecords().empty());
	registry.ShutDown();
}

TEST(ValidatorRecheckTest, AStepThatEndsWithAnotherOfAnOlderViewIsJudgedInItsOwn)
{
	// Main-thread steps that end in one slice. The first began before the row that the weapons name took another id, the weapons'
	// after it: they looked at what is there now, and are judged by that, in one commit.
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types {
		test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<SWeaponData>(), test::TypeDescOf<SGearRow>()
	};
	ASSERT_TRUE(types.IsRegistered());
	const test::rules::CRulesTree tree("Два кроки в одному коміті");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 1u });
	SAssetRegistryDesc desc = MakeDesc(tree, pool, 16u);
	desc.FrameBudgetMs = 1000.0f;   // a step's slice is its 1 ms whole
	CAssetRegistry registry(std::move(desc));
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	ASSERT_TRUE(Settle(pool, registry));
	SAssetRegistryTestAccess::Commit(registry, MakeAmmo({ { "Money" } }));

	constexpr FStringLiteral gearPath = "/Project/Gear.frt";
	constexpr uint32 WeaponCount = 8u;
	const auto parse = [] (FStringView Text)
	{
		auto document = std::make_shared<reflect::CDataTree>();
		EXPECT_TRUE(reflect::ParseYaml(Text, *document));
		return document;
	};
	SRegistryDelta gear;
	gear.FileUpserts.push_back(query_test::MakeFile(gearPath, 100u));
	SRecordUpsert& table = gear.RecordUpserts.emplace_back(
		query_test::MakeRecord(gearPath, reflect::core_types::Get().DataTable, "Document"));
	table.Flags = ERecordFlags::TagsPending;
	for (const FStringView key : { FStringView("A"), FStringView("B") })
	{
		table.SubEntries.push_back(SSubEntryDecl {
			FString(key), MakeRowId(key), test::CScopedTestTypes::Find<SGearRow>(), ERecordFlags::TagsPending, {}
		});
	}
	SAssetRegistryTestAccess::QueueAnalyzed(
		registry, std::move(gear), gearPath, reflect::core_types::Get().DataTable,
		test::CScopedTestTypes::Find<SGearRow>(),
		parse("$type: frt.DataTable\n$rowType: DocTest.GearRow\nRows:\n  A: { Level: 1 }\n  B: { Level: 2 }\n"));

	SProbe& probe = GetProbe();
	const uint32 gearBefore = probe.GearComputes.load();
	const uint32 weaponBefore = probe.WeaponComputes.load();
	probe.SpinMicroseconds.store(3000u);
	registry.Pump();
	probe.SpinMicroseconds.store(0u);
	ASSERT_EQ(probe.GearComputes.load() - gearBefore, 1u) << "the first row used the slice up";
	SAssetRegistryTestAccess::Commit(registry, MakeAmmo({ { "Money", "Gold" } }));   // the id of the key Money is an alias's now
	FPaths weapons;
	for (uint32 i = 0u; i < WeaponCount; ++i)
	{
		weapons.push_back(FString::Format("/Project/Weapon_{}.frt", i));
		SRegistryDelta weapon;
		AddWeapon(weapon, weapons.back(), EdgeToRow("Money"));
		weapon.RecordUpserts[0].Flags = ERecordFlags::TagsPending;
		SAssetRegistryTestAccess::QueueAnalyzed(
			registry, std::move(weapon), weapons.back(), test::CScopedTestTypes::Find<SWeaponData>(),
			reflect::InvalidTypeId, parse(MakeWeapon("Weapon", "Money").View()));
	}
	const uint64 revalidated = registry.GetCounters().Revalidated;
	const uint64 committed = registry.GetCounters().Committed;
	ASSERT_TRUE(registry.WaitUntilSettled(60.0));   // in slices long enough for every step
	EXPECT_EQ(probe.WeaponComputes.load() - weaponBefore, WeaponCount);
	const uint64 commits = registry.GetCounters().Committed - committed;
	EXPECT_GE(commits, WeaponCount + 2u)
		<< "each weapon as Analyze left it, the first step's result, the other steps' together";
	EXPECT_LT(commits, WeaponCount + 5u) << "room for a slice that a busy machine cut short";
	for (const FString& path : weapons)
	{
		EXPECT_FALSE(HasAnyFlags(GetFlags(registry.Live(), path), ERecordFlags::TagsPending));
		EXPECT_EQ(CountProblems(registry.Live(), path, Data007), 0u);
	}
	EXPECT_EQ(registry.GetCounters().Revalidated, revalidated) << "their steps found the row where it is";
	registry.ShutDown();
}

TEST(ValidatorRecheckTest, AWeaponThatReachesItsTableThroughARetiredGuidIsValidatedAsTheReferenceResolves)
{
	// A consolidation: the weapon names a GUID that another table's meta lists among its Aliases. The reference resolves
	// (REF006), so its validator finds the row too.
	const test::CScopedTestTypes types { test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<SWeaponData>() };
	ASSERT_TRUE(types.IsRegistered());
	const FString kept = MakeDerivedGuid(SGuid {}, "recheck-test", "kept").ToString();
	const FString retired = MakeDerivedGuid(SGuid {}, "recheck-test", "retired").ToString();
	const auto makeMeta = [] (const FString& Guid, FStringView Rest)
	{
		return FString::Format("FormatVersion: 1\nGuid: {}\n{}", Guid, Rest);
	};
	const auto makeWeapon = [&] (FStringView Name, FStringView Row)
	{
		return FString::Format(
			"$type: DocTest.Weapon\nDisplayName: {}\nAmmo: {{ $asset: {}, row: {} }}\n", Name, retired, Row);
	};
	const FString project[] = { FString("/Project") };
	for (const bool bInPlace : { true, false })
	{
		SCOPED_TRACE(bInPlace ? "the table takes another GUID in place" : "another table takes the GUID over");
		const test::rules::CRulesTree tree("Об'єднання таблиць");
		tree.WriteEngineRules("FormatVersion: 1\n");
		tree.WriteProjectRules("FormatVersion: 1\n");
		tree.WriteProjectContent("Data/Ammo.frt", AmmoTable);
		tree.WriteProjectContent("Data/Ammo.frt.meta", makeMeta(retired, "").View());
		jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
		CAssetRegistry registry(MakeDesc(tree, pool, 16u));
		registry.Start();
		ASSERT_TRUE(registry.WaitForInitialScan(60.0));
		ASSERT_TRUE(Settle(pool, registry));
		tree.WriteProjectContent("Weapons/Rifle.frt", makeWeapon("Rifle", "Rifle556").View());
		tree.WriteProjectContent("Weapons/Ghost.frt", makeWeapon("Ghost", "Ghost").View());
		ASSERT_TRUE(registry.ScanPathsSynchronous(project, 60.0));
		ASSERT_EQ(CountProblems(registry.Live(), RiflePath, Data007), 0u) << Dump(registry.Live()).CStr();
		ASSERT_EQ(CountProblems(registry.Live(), "/Project/Weapons/Ghost.frt", Data007), 1u);

		const FString takesOver = makeMeta(kept, FString::Format("Aliases: [ {} ]\n", retired).View());
		if (bInPlace)
		{
			tree.WriteProjectContent("Data/Ammo.frt.meta", takesOver.View());
		}
		else
		{
			std::error_code ec;
			ASSERT_TRUE(std::filesystem::remove(tree.Tree.ProjectContent() / "Data" / "Ammo.frt", ec));
			ASSERT_TRUE(std::filesystem::remove(tree.Tree.ProjectContent() / "Data" / "Ammo.frt.meta", ec));
			tree.WriteProjectContent("Data/AllAmmo.frt", AmmoTable);
			tree.WriteProjectContent("Data/AllAmmo.frt.meta", takesOver.View());
		}
		ASSERT_TRUE(registry.ScanPathsSynchronous(project, 60.0));
		ASSERT_TRUE(Settle(pool, registry));
		// Whatever the store asked for, the weapon analyzed once more says the same.
		for (const bool bAgain : { false, true })
		{
			SCOPED_TRACE(bAgain ? "analyzed once more" : "as the scans left it");
			if (bAgain)
			{
				ASSERT_TRUE(registry.RequestAnalyze(RiflePath));
				ASSERT_TRUE(Settle(pool, registry));
			}
			const CRegistryView& view = registry.Live();
			const std::vector<SDependencyView> ammo = GetDependencies(view, FindRecord(view, RiflePath));
			ASSERT_EQ(ammo.size(), 1u);
			EXPECT_TRUE(ammo[0].bRedirected && ammo[0].To.IsSubEntry()) << Dump(view).CStr();
			EXPECT_EQ(CountProblems(view, RiflePath, Data007), 0u) << Dump(view).CStr();
			EXPECT_EQ(CountProblems(view, "/Project/Weapons/Ghost.frt", Data007), 1u) << "no table has that row";
		}
		registry.ShutDown();
	}
}

TEST(ValidatorRecheckTest, AWeaponThatPassedOnARowOfAConsolidatedTableThatWentBeforeOrWithItsOwnCommitIsValidatedAgain)
{
	// The meta that lists the old GUID stays as it is, so nothing of the alias changes, only what it leads to.
	const test::CScopedTestTypes types { test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<SWeaponData>() };
	ASSERT_TRUE(types.IsRegistered());
	const SGuid consolidated = MakeDerivedGuid(SGuid {}, "recheck-test", "consolidated");
	const auto makeAmmo = [&] (std::initializer_list<SRow> Rows)
	{
		SRegistryDelta delta = MakeAmmo(Rows);
		delta.RecordUpserts[0].Aliases.push_back(SAssetId { consolidated, 0u });
		return delta;
	};
	for (const bool bOneCommit : { true, false })
	{
		SCOPED_TRACE(bOneCommit);
		CRegistryStore store;
		SRegistryDelta table = makeAmmo({ { "Tin" }, { "Gold" } });
		table.Mounts.push_back(SMountUpsert { "Project", false, ProjectMountId });
		store.Commit(std::move(table));
		SEdgeDecl tin = EdgeToRow("Tin");
		tin.Target.Guid = consolidated;
		SEdgeDecl gold = EdgeToRow("Gold");
		gold.Target.Guid = consolidated;
		const auto addWeapons = [&] (SRegistryDelta& Delta)
		{
			AddWeapon(Delta, "/Project/ByTin.frt", tin);
			AddWeapon(Delta, "/Project/ByGold.frt", gold);
		};
		SRegistryDelta weapons;
		addWeapons(weapons);
		store.Commit(std::move(weapons));
		const std::shared_ptr<const CRegistryView> view = store.Acquire();
		SRegistryDelta delta = makeAmmo({ { "Gold" } });
		if (!bOneCommit)
		{
			EXPECT_EQ(CommitAndGetRevalidated(store, std::move(delta)), (FPaths { "/Project/ByTin.frt" }));
			delta = SRegistryDelta {};
		}
		addWeapons(delta);   // as their Analyze found them in the view before
		delta.ValidatedAtRevision = view->GetRevision();
		delta.ValidatedIn = view;
		EXPECT_EQ(CommitAndGetRevalidated(store, std::move(delta)), (FPaths { "/Project/ByTin.frt" }));
	}
}

TEST(ValidatorRecheckTest, AWeaponThatTheLedgerLeadsToARowIsNotValidatedAgainWhenTheRowOfTheIdItNamesGoes)
{
	// The ids of rows are the ids of their keys, so another GUID's row and one of this table may share one: the row Rifle that
	// goes is not the one a retired GUID's Rifle leads to.
	const test::CScopedTestTypes types { test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<SWeaponData>() };
	ASSERT_TRUE(types.IsRegistered());
	const SGuid retired = MakeDerivedGuid(SGuid {}, "recheck-test", "retired");
	const auto commitAll = [&] (CRegistryStore& Store)
	{
		CommitTable(Store, { { "Rifle" }, { "Rifle556" } });
		SRegistryDelta ledger;
		ledger.IdLedgers.push_back(SIdLedgerSet {
			"Project",
			{
				SIdLedgerAlias {
					SAssetId { retired, MakeRowId("Rifle") },
					SAssetId { MakeProvisionalGuid(AmmoPath), MakeRowId("Rifle556") }
				}
			}
		});
		Store.Commit(std::move(ledger));
		SRegistryDelta weapons;
		SEdgeDecl edge = EdgeToRow("Rifle");
		edge.Target.Guid = retired;
		AddWeapon(weapons, "/Project/ByLedger.frt", edge);
		AddWeapon(weapons, "/Project/ById.frt", EdgeToRow("Rifle"));
		Store.Commit(std::move(weapons));
	};
	{
		CRegistryStore store;
		commitAll(store);
		EXPECT_EQ(CommitAndGetRevalidated(store, MakeAmmo({ { "Rifle556" } })), (FPaths { "/Project/ById.frt" }))
			<< "the ledger's leads to Rifle556 still";
	}
	{
		CRegistryStore store;
		commitAll(store);
		EXPECT_EQ(CommitAndGetRevalidated(store, MakeAmmo({ { "Rifle" } })), (FPaths { "/Project/ByLedger.frt" }))
			<< "that one went";
	}
}

TEST(ValidatorRecheckTest, AResultThatCommitsAfterOtherChangesComparesOnlyTheReferencesTheyReach)
{
	// A table whose rows all name a row of another one, judged in the view of before a commit: one that changes nothing they
	// name costs none of them, one of the table they name each.
	const test::CScopedTestTypes types { test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<SWeaponData>() };
	ASSERT_TRUE(types.IsRegistered());
	constexpr uint32 RowCount = 2000u;
	constexpr FStringLiteral lootPath = "/Project/Data/Loot.frt";
	for (const bool bStep : { true, false })
	{
		SCOPED_TRACE(bStep ? "a main-thread step" : "an Analyze");
		const auto makeLoot = [&]
		{
			SRecordUpsert loot = query_test::MakeRecord(lootPath, reflect::core_types::Get().DataTable, "Document");
			loot.Flags = bStep ? ERecordFlags::TagsPending : ERecordFlags::None;
			for (uint32 i = 0u; i < RowCount; ++i)
			{
				const FString key = FString::Format("Row_{}", i);
				loot.SubEntries.push_back(SSubEntryDecl {
					key, MakeRowId(key), test::CScopedTestTypes::Find<SAmmoRow>(),
					bStep ? ERecordFlags::TagsPending : ERecordFlags::None, {}
				});
				SEdgeDecl edge = EdgeToRow(i % 2u == 0u ? "Money" : "Gold");
				edge.Flags = EDepFlags::Declared | EDepFlags::Row;
				edge.FromSub = MakeRowId(key);
				edge.FieldPath = FString::Format("Rows.{}.Ammo", key);
				loot.Edges.push_back(std::move(edge));
			}
			return loot;
		};
		CRegistryStore store;
		CommitTable(store, { { "Money" }, { "Gold" } });
		SRegistryDelta first;
		first.FileUpserts.push_back(query_test::MakeFile(lootPath, 100u));
		first.RecordUpserts.push_back(makeLoot());
		store.Commit(std::move(first));
		for (const bool bReached : { false, true })
		{
			SCOPED_TRACE(bReached ? "their table was edited" : "another file was edited");
			const std::shared_ptr<const CRegistryView> view = store.Acquire();
			SRegistryDelta between;
			if (bReached)
			{
				between = MakeAmmo({ { "Money" }, { "Gold" }, { "Tin" } });
			}
			else
			{
				AddWeapon(between, "/Project/Other.frt", EdgeToRow("Gold"));
			}
			store.Commit(std::move(between));
			SRegistryDelta result;
			result.ValidatedAtRevision = view->GetRevision();
			result.ValidatedIn = view;
			if (bStep)
			{
				SComputedTagsSet& computed = result.ComputedTags.emplace_back();
				computed.FileMountPath = lootPath;
				computed.Type = reflect::core_types::Get().DataTable;
				computed.RowType = test::CScopedTestTypes::Find<SAmmoRow>();
			}
			else
			{
				result.RecordUpserts.push_back(makeLoot());
			}
			EXPECT_EQ(CommitAndGetRevalidated(store, std::move(result)), FPaths {}) << "every row leads where it led";
			EXPECT_EQ(store.GetLastCommitStats().ReferencesCompared, bReached ? RowCount : 0u);
			if (bStep)
			{
				SRegistryDelta again;   // the step to run once more
				again.RecordUpserts.push_back(makeLoot());
				store.Commit(std::move(again));
			}
		}
	}
}

TEST(ValidatorRecheckTest, AValueEditedInATableComparesNoReferenceOfItsRowsAndChecksNoReferrer)
{
	// The table's rows have references of their own, and weapons name its rows in every way: a value edited with the list of
	// its rows and their references as they were costs the table's own record alone, whatever number of rows it has.
	const test::CScopedTestTypes types { test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<SWeaponData>() };
	ASSERT_TRUE(types.IsRegistered());
	constexpr uint32 RowCount = 2000u;
	const auto makeTable = [&] (int64 Damage)
	{
		SRecordUpsert table = query_test::MakeRecord(AmmoPath, reflect::core_types::Get().DataTable, "Document");
		table.Flags = ERecordFlags::Primary;
		for (uint32 i = 0u; i < RowCount; ++i)
		{
			const FString key = FString::Format("Row_{}", i);
			SSubEntryDecl sub { key, MakeRowId(key), test::CScopedTestTypes::Find<SAmmoRow>(), ERecordFlags::None, {} };
			sub.Tags = { query_test::Int("Damage", i == 7u ? Damage : 1) };
			table.SubEntries.push_back(std::move(sub));
			SEdgeDecl edge = EdgeByName(FString::Format("DataTable:Ammo#Row_{}", (i + 1u) % RowCount));
			edge.Flags = EDepFlags::Declared | EDepFlags::Row;
			edge.FromSub = MakeRowId(key);
			edge.FieldPath = FString::Format("Rows.{}.Tracer", key);
			table.Edges.push_back(std::move(edge));
		}
		SRegistryDelta delta;
		delta.FileUpserts.push_back(query_test::MakeFile(AmmoPath, 100u));
		delta.RecordUpserts.push_back(std::move(table));
		return delta;
	};
	CRegistryStore store;
	SRegistryDelta first = makeTable(1);
	first.Mounts.push_back(SMountUpsert { "Project", false, ProjectMountId });
	AddWeapon(first, "/Project/ById.frt", EdgeToRow("Row_7"));
	AddWeapon(first, "/Project/ByLabel.frt", MakePathEdge("/Project/Data/Ammo.frt#Row_7"));
	AddWeapon(first, "/Project/ByName.frt", EdgeByName("DataTable:Ammo#Row_7"));
	store.Commit(std::move(first));
	EXPECT_GE(store.GetLastCommitStats().ReferencesCompared, 1u);
	store.Commit(makeTable(2));
	const SRegistryCommitStats& stats = store.GetLastCommitStats();
	EXPECT_EQ(stats.ReferencesCompared, 0u);
	EXPECT_EQ(stats.RecordsChecked, 1u) << "the table";
	EXPECT_LE(stats.TargetsResolved, 1u) << "ById's, of the table's GUID";
	EXPECT_EQ(stats.RowReferenceRecords, 0u);
	EXPECT_EQ(stats.RevalidateFiles, FPaths {});
}
