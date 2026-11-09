// A validator's DATA007 against a document analyzed in the same pass (§6.8 layer 2, M5 open item 14). A worker's
// validator looks rows up in the view its Analyze was submitted with, so a weapon whose ammo table arrives in the same
// batch, or commits while the weapon's job runs, failed against a registry without the table. The commit that brings the
// table (or the weapon's late result) flags the weapon StaleTags through the reverse reference index and its own edges,
// and its folder's next scan analyzes it again: the stale DATA007 goes. A row added later to the table clears a
// referrer's DATA007 the same way, and analyzes nothing else (a referrer without DATA007 stays as it is). A row removed
// from the table reaches the weapon whose validator found it and passed: it is analyzed again and reports DATA007.
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <thread>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Documents/DocumentTestTypes.h"
#include "Assets/Registry/RegistryTestFixture.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Reflect/ScopedTestTypes.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetId.h"
#include "Assets/AssetRegistry.h"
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
