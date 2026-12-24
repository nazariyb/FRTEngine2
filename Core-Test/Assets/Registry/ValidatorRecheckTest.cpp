// A validator's DATA007 against a document analyzed in the same pass (§6.8 layer 2, M5 open item 14). A worker's
// validator looks rows up in the view its Analyze was submitted with, so a weapon whose ammo table arrives in the same
// batch, or commits while the weapon's job runs, failed against a registry without the table. The commit that brings the
// table (or the weapon's late result) flags the weapon StaleTags through the reverse reference index and its own edges,
// and its folder's next scan analyzes it again: the stale DATA007 goes. A row added later to the table clears a
// referrer's DATA007 the same way, and analyzes nothing else (a referrer without DATA007 stays as it is). A row removed
// from the table reaches the weapon whose validator found it and passed: it is analyzed again and reports DATA007. So does
// an id that leads to another row than before: an alias's, which a row of that very id takes over, or that moves to another
// row. A sub-asset that goes or comes does the same for the weapons that name one of its file. The id ledger read at a start, which leads an id to the row it named in the last session too, has nobody analyze.
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <initializer_list>
#include <thread>
#include <utility>
#include <vector>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Documents/DocumentTestTypes.h"
#include "Assets/Query/QueryTestFixture.h"
#include "Assets/Registry/RegistryTestFixture.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Reflect/ScopedTestTypes.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetId.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Registry/RegistryDelta.h"
#include "Assets/Registry/RegistryStore.h"
#include "Assets/Registry/RegistryView.h"
#include "Jobs/WorkerPool.h"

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
	return test::WaitUntil([&] { Pool.PumpCompletions(); Registry.Pump(); return Registry.IsIdle(); }, std::chrono::seconds(60));
}

size_t CountProblems (const CRegistryView& View, FStringView Subject, uint32 Code)
{
	size_t count = 0u;
	View.ForEachDiagnosticAt(Subject, [&] (EProblemSource, const SDiagnostic& Diagnostic) { count += Diagnostic.Code == Code ? 1u : 0u; });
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
	return FString::Format("$type: DocTest.Weapon\nDisplayName: {}\nAmmo: {{ $asset: {}, row: {} }}\n", Name,
		MakeProvisionalGuid("/Project/Data/Ammo.frt").ToString(), Row);
}

constexpr FStringView AmmoTable = "$type: frt.DataTable\n$rowType: DocTest.AmmoRow\nRows:\n  Rifle556: { Damage: 10, Caliber: \"5.56\" }\n";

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
	for (const auto& [path, key] : { std::pair<FStringView, FStringView>("/Project/ByMoney.frt", "Money"), std::pair<FStringView, FStringView>("/Project/ByGold.frt", "Gold") })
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
	delta.IdLedgers.push_back(SIdLedgerSet { "Project", { SIdLedgerAlias { SAssetId { table, MakeRowId("Money") }, SAssetId { table, MakeRowId("Gold") } } } });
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
	ASSERT_EQ(CountProblems(registry.Live(), "/Project/Weapons/Carbine.frt", Data007), 1u) << Dump(registry.Live()).CStr();
	ASSERT_EQ(CountProblems(registry.Live(), "/Project/Weapons/Rifle.frt", Data007), 0u);
	const uint64 analyzedBefore = registry.GetCounters().Analyzed;
	const uint64 revalidatedBefore = registry.GetCounters().Revalidated;

	tree.WriteProjectContent("Data/Ammo.frt", FString::Format("{}  Carbine762: {{ Damage: 14, Caliber: \"7.62\" }}\n", AmmoTable).View());
	const FString data[] = { FString("/Project/Data") };
	ASSERT_TRUE(registry.ScanPathsSynchronous(data, 60.0));
	ASSERT_TRUE(Settle(pool, registry));

	const CRegistryView& view = registry.Live();
	EXPECT_EQ(CountProblems(view, "/Project/Weapons/Carbine.frt", Data007), 0u) << Dump(view).CStr();
	EXPECT_EQ(registry.GetCounters().Revalidated - revalidatedBefore, 1u) << "the carbine alone: the rifle had no DATA007";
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
	tree.WriteProjectContent("Data/Ammo.frt", FString::Format("{}  Pistol9: {{ Damage: 7, Caliber: \"9mm\" }}\n", AmmoTable).View());
	tree.WriteProjectContent("Weapons/Rifle.frt", MakeWeapon("Rifle", "Rifle556").View());
	tree.WriteProjectContent("Weapons/Pistol.frt", MakeWeapon("Pistol", "Pistol9").View());
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	CAssetRegistry registry(MakeDesc(tree, pool, 16u));
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	ASSERT_TRUE(Settle(pool, registry));
	ASSERT_EQ(CountProblems(registry.Live(), "/Project/Weapons/Rifle.frt", Data007), 0u) << Dump(registry.Live()).CStr();
	ASSERT_EQ(CountProblems(registry.Live(), "/Project/Weapons/Pistol.frt", Data007), 0u);
	const uint64 analyzedBefore = registry.GetCounters().Analyzed;
	const uint64 revalidatedBefore = registry.GetCounters().Revalidated;

	tree.WriteProjectContent("Data/Ammo.frt", "$type: frt.DataTable\n$rowType: DocTest.AmmoRow\nRows:\n  Pistol9: { Damage: 7, Caliber: \"9mm\" }\n");
	const FString data[] = { FString("/Project/Data") };
	ASSERT_TRUE(registry.ScanPathsSynchronous(data, 60.0));
	ASSERT_TRUE(Settle(pool, registry));

	const CRegistryView& view = registry.Live();
	EXPECT_EQ(CountProblems(view, "/Project/Weapons/Rifle.frt", Data007), 1u) << "its ammo row is gone: " << Dump(view).CStr();
	EXPECT_EQ(CountProblems(view, "/Project/Weapons/Pistol.frt", Data007), 0u);
	EXPECT_EQ(registry.GetCounters().Revalidated - revalidatedBefore, 1u) << "the rifle alone: the pistol's row is still there";
	EXPECT_EQ(registry.GetCounters().Analyzed - analyzedBefore, 2u) << "the table and the rifle, nothing else";
	EXPECT_FALSE(HasAnyFlags(GetFlags(view, "/Project/Weapons/Rifle.frt"), ERecordFlags::StaleTags));
	registry.ShutDown();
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
		EXPECT_EQ(CommitAndGetRevalidated(store, MakeAmmo({ { "Tin", "Gold" }, { "Money" } })), byMoney) << "the id is a row's own now";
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
		EXPECT_EQ(CommitAndGetRevalidated(store, MakeAmmo({ { "Coin", "Gold" }, { "Money", "Silver" } })), byMoney) << "two pinned rows swapped their keys";
	}
	{
		// The ledger's line, which stays in the index beside the row that takes the id over.
		CRegistryStore store;
		CommitWeapons(store, { { "Tin", "Gold" } });
		store.Commit(MakeLedger());
		EXPECT_EQ(CommitAndGetRevalidated(store, MakeAmmo({ { "Tin", "Gold" }, { "Money" } })), byMoney) << "the ledger's id is a row's own now";
	}
	{
		// The id stays with Gold's row, whatever key the row has and whichever alias names it.
		CRegistryStore store;
		CommitWeapons(store, { { "Money", "Gold" } });
		store.Commit(MakeLedger());
		EXPECT_EQ(CommitAndGetRevalidated(store, MakeAmmo({ { "Tin", "Gold" } })), std::vector<FString> {}) << "the same row, by the ledger's line";
		EXPECT_EQ(CommitAndGetRevalidated(store, MakeAmmo({ { "Money", "Gold" }, { "Coin" } })), std::vector<FString> {}) << "the same row, by its own alias";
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
			hero.SubEntries.push_back(SSubEntryDecl { FString(label), hero.SubEntries.empty() ? IdOfFirst : 0u, reflect::core_types::Get().Texture, ERecordFlags::None, {} });
		}
		AppendRenamedSubAliases(hero.Guid, hero.SubEntries, hero.Aliases);
		SRegistryDelta delta;
		delta.FileUpserts.push_back(query_test::MakeFile(heroPath, 100u));
		delta.RecordUpserts.push_back(std::move(hero));
		return delta;
	};
	// Four weapons, each with one reference to a part of the model; those of Failed have the DATA007 of a validator.
	const auto commitWeapons = [&] (CRegistryStore& Store, std::initializer_list<FStringView> Labels, std::initializer_list<FStringView> Failed)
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
			SRecordUpsert weapon = query_test::MakeRecord(Path, test::CScopedTestTypes::Find<SWeaponData>(), "Document");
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
			delta.Problems.push_back(SProblemsSet { FString(path), EProblemSource::Analyze, { SDiagnostic { ESeverity::Error, Data007, FString(path), FString(), 0u, 0u, "Icon", "no such icon" } } });
		}
		Store.Commit(std::move(delta));
	};
	using FPaths = std::vector<FString>;
	{
		CRegistryStore store;
		commitWeapons(store, { "image:Oak", "image:Pine" }, {});
		EXPECT_EQ(CommitAndGetRevalidated(store, makeHero({ "image:Pine" })), (FPaths { "/Project/ById.frt", "/Project/ByLabel.frt", "/Project/ByOtherCase.frt" }))
			<< "Oak went; the one that names Pine lost nothing";
	}
	{
		CRegistryStore store;
		commitWeapons(store, { "image:Oak", "image:Pine" }, {});
		EXPECT_EQ(CommitAndGetRevalidated(store, makeHero({ "image:Elm", "image:Pine" }, MakeSubId("image:Oak"))), FPaths { "/Project/ByOtherCase.frt" })
			<< "Oak was renamed: its id and the label it had lead to it still, that label in another case does not";
	}
	{
		CRegistryStore store;
		commitWeapons(store, { "image:Pine" }, { "/Project/ById.frt", "/Project/ByLabel.frt" });
		EXPECT_EQ(CommitAndGetRevalidated(store, makeHero({ "image:Pine", "image:Oak" })), (FPaths { "/Project/ById.frt", "/Project/ByLabel.frt" }))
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
	const auto countGold = [&] { return next.Live().GetRowReferrerCount(FindRecord(next.Live(), AmmoPath), MakeRowId("Gold")); };
	ASSERT_EQ(countGold(), 1u) << "ByGold alone";
	EXPECT_EQ(CommitAndGetRevalidated(next, MakeLedger()), std::vector<FString> {});
	EXPECT_EQ(countGold(), 2u) << "ByMoney too, by the ledger's line";
}
