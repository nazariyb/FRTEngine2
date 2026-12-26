// Documents in the asset registry (design §5.5, §6.7, §6.8; M5 decision 11; piece H5), with this file's types
// (CScopedTestTypes: every configuration): a data asset and a table commit their tags, rows and edges and answer
// queries; a Types-excluded document is registered TypeExcluded without a parse; layer-2 validators look rows up in the
// registry; a type no worker may construct commits TagsPending and gets its computed tags and validator problems from
// the registry's main-thread step, on the owner thread, in slices of about 1 ms, each row once; a module barrier drops
// a waiting step and runs it once under the new epoch; a re-gather after a TagSchemaHash change parses nothing (the
// tree cache); a released type's documents keep their tags (StaleTags) until it returns; the folder's Validation
// overrides reach the main-thread step's problems; that step skips the rows Analyze refused, gives each row its own
// computed tags in either row order and publishes a small table in the call of its last row, or in the next one when the
// slice had no time left for it; TagsPending is journaled StaleTags.
#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <thread>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Documents/DocumentTestTypes.h"
#include "Assets/Registry/AssetRegistryTestAccess.h"
#include "Assets/Registry/RegistryTestFixture.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Reflect/ScopedTestTypes.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetId.h"
#include "Assets/AssetRegistry.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Registry/Journal.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryView.h"
#include "Jobs/WorkerPool.h"
#include "Platform/ModuleRelease.h"
#include "Platform/Timestamp.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::assets::registry_test;
using namespace frt::test::documents;


namespace documentregistry
{
// A data asset renamed from DocTest.OldCrate: its documents keep the old $type.
struct SCrate
{
	int32 Slots = 4;
};


// One data asset type in two builds: the second changes a default, so its TagSchemaHash moves.
struct SCacheWeaponA
{
	int32 Damage = 10;
};


struct SCacheWeaponB
{
	int32 Damage = 11;
};
}


FRT_DECLARE_TYPE(documentregistry::SCrate, "DocTest.Crate");
FRT_REFLECT_STRUCT(documentregistry::SCrate, meta::DataAsset, meta::FormerTypeNames("DocTest.OldCrate"))
	FRT_FIELD(Slots)
FRT_REFLECT_END()
FRT_DECLARE_TYPE(documentregistry::SCacheWeaponA, "DocTest.CacheWeapon");
FRT_DECLARE_TYPE(documentregistry::SCacheWeaponB, "DocTest.CacheWeapon");
FRT_REFLECT_STRUCT(documentregistry::SCacheWeaponA, meta::DataAsset)
	FRT_FIELD(Damage)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(documentregistry::SCacheWeaponB, meta::DataAsset)
	FRT_FIELD(Damage)
FRT_REFLECT_END()


namespace
{
SAssetRegistryDesc MakeDesc (
	const test::rules::CRulesTree& Tree,
	jobs::CWorkerPool& Pool,
	CDerivedDataCache* Ddc = nullptr)
{
	SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const CMountTable>(Tree.Resolve());
	desc.Pool = &Pool;
	desc.Ddc = Ddc;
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

std::optional<int64> GetIntTag (const CRegistryView& View, SRecordId Record, FStringView Key)
{
	STagValue value;
	return Record.IsValid() && View.GetTag(Record, Key, value) ? std::optional<int64>(value.AsInt64()) : std::nullopt;
}

SRecordId FindRow (const CRegistryView& View, FStringView TablePath, FStringView Key)
{
	return FindRecord(View, FString::Format("{}#{}", TablePath, Key).View());
}

ERecordFlags GetFlags (const CRegistryView& View, SRecordId Record)
{
	SAssetData data;
	return View.GetRecord(Record, data) ? data.Flags : ERecordFlags::None;
}

std::vector<SDiagnostic> GetProblems (const CRegistryView& View, FStringView Subject, uint32 Code)
{
	std::vector<SDiagnostic> found;
	View.ForEachDiagnosticAt(Subject, [&] (EProblemSource, const SDiagnostic& Diagnostic)
	{
		if (Diagnostic.Code == Code)
		{
			found.push_back(Diagnostic);
		}
	});
	return found;
}

uint32 Count (const CRegistryView& View, FStringView Query)
{
	std::vector<SRecordId> records;
	SDiagnostic error;
	const std::optional<uint32> count = View.RunText(Query, records, &error);
	EXPECT_TRUE(count.has_value()) << Query.ToStdString() << ": " << error.Message.CStr();
	return count.value_or(0u);
}

FString MakeGearTable (uint32 Rows, uint32 OverCapRow)
{
	FString text("$type: frt.DataTable\n$rowType: DocTest.GearRow\nRows:\n");
	for (uint32 i = 0u; i < Rows; ++i)
	{
		text.AppendFormat("  Gear{:03}:\n    Parts: [", i);
		for (uint32 p = 0u; p < i % 5u; ++p)
		{
			text.AppendFormat("{}{}", p == 0u ? " " : ", ", p);
		}
		text.AppendFormat(" ]\n    Level: {}\n", i == OverCapRow ? 120u : 1u + i % 50u);
	}
	return text;
}

constexpr FStringLiteral GearPath = "/Project/Data/Gear.frt";
}


TEST(DocumentRegistryTest, ADataAssetAndATableCommitTheirTagsRowsAndEdgesAndAnswerQueries)
{
	const test::CScopedTestTypes types { test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<SWeaponData>() };
	ASSERT_TRUE(types.IsRegistered());
	const test::rules::CRulesTree tree("Документи в реєстрі");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	tree.WriteProjectContent(
		"Data/Ammo.frt",
		"$type: frt.DataTable\n$rowType: DocTest.AmmoRow\nRows:\n  Rifle556: { Damage: 10, Caliber: \"5.56\" }\n  Pistol9: { Caliber: 9mm }\n");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	CAssetRegistry registry(MakeDesc(tree, pool));
	EXPECT_EQ(registry.GetDerivedDataCache(), nullptr) << "no DDC given: no tree cache, every Analyze parses";
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	ASSERT_TRUE(Settle(pool, registry));

	// The weapons come once the table is committed: their validator looks its rows up in the registry.
	const FString ammo = MakeProvisionalGuid("/Project/Data/Ammo.frt").ToString();
	tree.WriteProjectContent(
		"Weapons/Rifle.frt",
		FString::Format(
			"$type: DocTest.Weapon\nDisplayName: Rifle\nDamage: 31\nAmmo: {{ $asset: {}, row: Rifle556 }}\n", ammo)
			.View());
	tree.WriteProjectContent(
		"Weapons/Broken.frt",
		FString::Format("$type: DocTest.Weapon\nDisplayName: Broken\nAmmo: {{ $asset: {}, row: Missing }}\n", ammo)
			.View());
	const FString paths[] = { FString("/Project/Weapons") };
	ASSERT_TRUE(registry.ScanPathsSynchronous(paths, 60.0));
	ASSERT_TRUE(Settle(pool, registry));

	const CRegistryView& view = registry.Live();
	const SRecordId rifle = FindRecord(view, "/Project/Weapons/Rifle.frt");
	ASSERT_TRUE(rifle.IsValid()) << Dump(view).CStr();
	SAssetData data;
	ASSERT_TRUE(view.GetRecord(rifle, data));
	EXPECT_EQ(data.Type, test::CScopedTestTypes::Find<SWeaponData>());
	EXPECT_EQ(data.AssetType, EAssetTypeIndex::DataAsset);
	EXPECT_TRUE(HasAnyFlags(data.Flags, ERecordFlags::Primary));
	EXPECT_EQ(view.GetImporterName(rifle), "Document");
	EXPECT_EQ(GetIntTag(view, rifle, "Damage"), 31);
	EXPECT_EQ(GetIntTag(view, rifle, "DPS"), 62);
	EXPECT_EQ(Count(view, "DPS>=60"), 1u) << "a computed tag gathered on the worker answers queries";
	EXPECT_EQ(Count(view, "Damage>=30"), 1u);
	EXPECT_EQ(Count(view, "Damage>=20"), 2u) << "the default (24) of a weapon that never wrote Damage";

	const SRecordId rifleRow = FindRow(view, "/Project/Data/Ammo.frt", "Rifle556");
	ASSERT_TRUE(rifleRow.IsValid()) << Dump(view).CStr();
	EXPECT_EQ(GetIntTag(view, rifleRow, "Damage"), 10);
	const std::vector<SDependencyView> dependencies = GetDependencies(view, rifle);
	ASSERT_EQ(dependencies.size(), 1u);
	EXPECT_EQ(dependencies[0].To, rifleRow) << "the row reference resolves to the row";
	EXPECT_TRUE(HasAnyFlags(dependencies[0].Flags, EDepFlags::Row));

	EXPECT_TRUE(GetProblems(view, "/Project/Weapons/Rifle.frt", Data007).empty());
	const std::vector<SDiagnostic> missing = GetProblems(view, "/Project/Weapons/Broken.frt", Data007);
	ASSERT_EQ(missing.size(), 1u) << Dump(view).CStr();
	EXPECT_EQ(missing[0].FieldPath, "Ammo");
	EXPECT_EQ(Count(view, "is:problem"), 1u) << "DATA007 is in $Problems with nothing opened";
	registry.ShutDown();
}

TEST(DocumentRegistryTest, ADocumentThatNamesARenamedTypeIsLoadedThroughRedirect)
{
	const test::CScopedTestTypes types { test::TypeDescOf<documentregistry::SCrate>() };
	const test::rules::CRulesTree tree("Перейменований тип");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	tree.WriteProjectContent("Crates/Old.frt", "$type: DocTest.OldCrate\nSlots: 6\n");
	tree.WriteProjectContent("Crates/New.frt", "$type: DocTest.Crate\nSlots: 2\n");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	CAssetRegistry registry(MakeDesc(tree, pool));
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	ASSERT_TRUE(Settle(pool, registry));
	const CRegistryView& view = registry.Live();
	const SRecordId old = FindRecord(view, "/Project/Crates/Old.frt");
	SAssetData data;
	ASSERT_TRUE(view.GetRecord(old, data)) << Dump(view).CStr();
	EXPECT_EQ(data.Type, test::CScopedTestTypes::Find<documentregistry::SCrate>());
	EXPECT_TRUE(HasAnyFlags(data.Flags, ERecordFlags::LoadedThroughRedirect));
	EXPECT_EQ(GetIntTag(view, old, "Slots"), 6);
	EXPECT_FALSE(
		HasAnyFlags(GetFlags(view, FindRecord(view, "/Project/Crates/New.frt")), ERecordFlags::LoadedThroughRedirect));
	registry.ShutDown();
}

TEST(DocumentRegistryTest, ATypesExcludedDocumentIsRegisteredTypeExcludedWithoutAParse)
{
	const test::CScopedTestTypes types { test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<SWeaponData>() };
	const test::rules::CRulesTree tree("Виключені типи");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\nTypes:\n  Exclude: [ DocTest.Weapon ]\n");
	tree.WriteProjectContent("Weapons/Hidden.frt", "$type: DocTest.Weapon\nDamage: [ 1, 2\n}}} not: yaml\n");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	const uint64 before = reflect::GetYamlParseCount();
	CAssetRegistry registry(MakeDesc(tree, pool));
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	ASSERT_TRUE(Settle(pool, registry));
	const uint64 parsed = reflect::GetYamlParseCount() - before;
	const SRecordId hidden = FindRecord(registry.Live(), "/Project/Weapons/Hidden.frt");
	ASSERT_TRUE(hidden.IsValid()) << Dump(registry.Live()).CStr();
	EXPECT_TRUE(HasAnyFlags(GetFlags(registry.Live(), hidden), ERecordFlags::TypeExcluded));
	SAssetData data;
	ASSERT_TRUE(registry.Live().GetRecord(hidden, data));
	EXPECT_EQ(data.Type, test::CScopedTestTypes::Find<SWeaponData>());
	EXPECT_EQ(registry.GetCounters().Analyzed, 1u);
	// The rule files are YAML too (two Assets.yml reads); the document is not.
	EXPECT_LE(parsed, 2u);
	EXPECT_TRUE(GetProblems(registry.Live(), "/Project/Weapons/Hidden.frt", 0u).empty())
		<< Dump(registry.Live()).CStr();
	registry.ShutDown();
}

TEST(DocumentRegistryTest, ComputedTagsOfATypeNoWorkerMayConstructArriveFromTheOwnerThreadInSlices)
{
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types { test::TypeDescOf<SLoadout>(), test::TypeDescOf<SGearRow>() };
	ASSERT_TRUE(types.IsRegistered());
	constexpr uint32 RowCount = 40u;
	constexpr uint32 OverCapRow = 17u;
	const test::rules::CRulesTree tree("Головний потік");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	tree.WriteProjectContent("Loadouts/Basic.frt", "$type: DocTest.Loadout\nSlots: [ 1, 2, 3 ]\n");
	tree.WriteProjectContent("Loadouts/Heavy.frt", "$type: DocTest.Loadout\nWeight: -1\n");
	tree.WriteProjectContent("Data/Gear.frt", MakeGearTable(RowCount, OverCapRow).View());

	SProbe& probe = GetProbe();
	const uint32 gearBefore = probe.GearComputes.load();
	const uint32 loadoutBefore = probe.LoadoutComputes.load();
	for (std::atomic<uint32>& count : probe.GearComputesInPump)
	{
		count.store(0u);
	}
	probe.SpinMicroseconds.store(300u);
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	CAssetRegistry registry(MakeDesc(tree, pool));
	registry.Start();

	// Pumped as a host's frames pump it: each Pump commits, then runs the main-thread step for about 1 ms.
	bool bSawPending = false;
	uint32 pump = 0u;
	const bool bSettled = test::WaitUntil([&]
	{
		probe.PumpIndex.store(std::min(pump, 63u));
		pool.PumpCompletions();
		registry.Pump();
		++pump;
		const SRecordId gear = FindRecord(registry.Live(), GearPath);
		bSawPending =
			bSawPending || (gear.IsValid() && HasAnyFlags(GetFlags(registry.Live(), gear), ERecordFlags::TagsPending));
		return registry.IsInitialScanComplete() && registry.IsIdle();
	}, std::chrono::seconds(60));
	probe.SpinMicroseconds.store(0u);
	ASSERT_TRUE(bSettled);
	EXPECT_TRUE(bSawPending) << "the table commits before its computed tags";

	EXPECT_EQ(probe.GearComputes.load() - gearBefore, RowCount) << "each row once";
	EXPECT_EQ(probe.LoadoutComputes.load() - loadoutBefore, 2u);
	EXPECT_EQ(probe.LastDeferredThread.load(), HashThisThread()) << "on the owner thread";
	uint32 pumpsWithWork = 0u;
	uint32 mostInOnePump = 0u;
	for (uint32 i = 0u; i < 63u; ++i)
	{
		const uint32 count = probe.GearComputesInPump[i].load();
		pumpsWithWork += count != 0u ? 1u : 0u;
		mostInOnePump = std::max(mostInOnePump, count);
	}
	EXPECT_GE(pumpsWithWork, 3u) << "12 ms of work is spread over frames";
	EXPECT_LE(mostInOnePump, 5u) << "about 1 ms per Pump: rows of 0.3 ms";
	EXPECT_EQ(registry.GetCounters().DeferredGathers, 3u);

	const CRegistryView& view = registry.Live();
	const SRecordId gear = FindRecord(view, GearPath);
	ASSERT_TRUE(gear.IsValid());
	EXPECT_FALSE(HasAnyFlags(GetFlags(view, gear), ERecordFlags::TagsPending));
	for (uint32 i = 0u; i < RowCount; ++i)
	{
		const SRecordId row = FindRow(view, GearPath, FString::Format("Gear{:03}", i).View());
		ASSERT_TRUE(row.IsValid()) << i;
		EXPECT_EQ(GetIntTag(view, row, "PartCount"), static_cast<int64>(i % 5u)) << i;
		EXPECT_FALSE(HasAnyFlags(GetFlags(view, row), ERecordFlags::TagsPending)) << i;
	}
	const std::vector<SDiagnostic> overCap = GetProblems(view, GearPath, Data007);
	ASSERT_EQ(overCap.size(), 1u) << Dump(view).CStr();
	EXPECT_EQ(overCap[0].FieldPath, FString::Format("Rows.Gear{:03}.Level", OverCapRow));
	EXPECT_EQ(GetIntTag(view, FindRecord(view, "/Project/Loadouts/Basic.frt"), "SlotCount"), 3);
	const std::vector<SDiagnostic> weight = GetProblems(view, "/Project/Loadouts/Heavy.frt", Data007);
	ASSERT_EQ(weight.size(), 1u);
	EXPECT_EQ(weight[0].FieldPath, "Weight");
	EXPECT_EQ(Count(view, "rows PartCount>=4"), RowCount / 5u);
	registry.ShutDown();
}

TEST(DocumentRegistryTest, AModuleBarrierDropsAWaitingMainThreadStepAndRunsItOnceUnderTheNewEpoch)
{
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types { test::TypeDescOf<SGearRow>() };
	constexpr uint32 RowCount = 30u;
	const test::rules::CRulesTree tree("Бар'єр і крок");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	tree.WriteProjectContent("Data/Gear.frt", MakeGearTable(RowCount, ~0u).View());
	SProbe& probe = GetProbe();
	probe.SpinMicroseconds.store(300u);
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	CAssetRegistry registry(MakeDesc(tree, pool));
	registry.Start();

	// Pump until the step has begun and is not finished.
	const uint32 before = probe.GearComputes.load();
	ASSERT_TRUE(test::WaitUntil([&]
	{
		pool.PumpCompletions();
		registry.Pump();
		return probe.GearComputes.load() != before;
	}, std::chrono::seconds(60)));
	const uint32 partial = probe.GearComputes.load() - before;
	ASSERT_LT(partial, RowCount);

	// A barrier for an image with no types (a module's release and load), its pool drain moving the epoch.
	static const uint8 image[16] = {};
	const platform::SModuleImage module { image, image + sizeof(image) };
	platform::SModuleReleaseSteps steps;
	steps.DrainPool = [&pool] { pool.CancelAllAndDrain(); };
	platform::RunModuleRelease(module, steps);
	pool.BumpEpoch();
	EXPECT_EQ(registry.GetCounters().DeferredDropped, 1u);
	const uint32 atBarrier = probe.GearComputes.load();
	platform::NotifyModuleLoaded(platform::SModuleLoadInfo { module, {} });
	ASSERT_TRUE(Settle(pool, registry));
	probe.SpinMicroseconds.store(0u);

	EXPECT_EQ(probe.GearComputes.load() - atBarrier, RowCount) << "asked again once, from its first row";
	EXPECT_EQ(registry.GetCounters().DeferredGathers, 1u) << "published once";
	const CRegistryView& view = registry.Live();
	for (uint32 i = 0u; i < RowCount; ++i)
	{
		EXPECT_EQ(
			GetIntTag(view, FindRow(view, GearPath, FString::Format("Gear{:03}", i).View()), "PartCount"),
			static_cast<int64>(i % 5u))
			<< i;
	}
	registry.ShutDown();
}

TEST(DocumentRegistryTest, ARegatherAfterATagSchemaChangeParsesNothingAndReadsTheTreeCache)
{
	const test::rules::CRulesTree tree("Повторний збір");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	constexpr uint32 Documents = 3u;
	for (uint32 i = 0u; i < Documents; ++i)
	{
		tree.WriteProjectContent(
			FString::Format("Weapons/W{}.frt", i).View(),
			FString::Format("$type: DocTest.CacheWeapon\n# weapon {}\n", i).View());
	}
	tree.WriteProjectContent("Weapons/Strong.frt", "$type: DocTest.CacheWeapon\nDamage: 40\n");
	CDerivedDataCache ddc;
	FString error;
	ASSERT_TRUE(ddc.Open(tree.Tree / "ДДК", &error)) << error.CStr();
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });

	std::optional<test::CScopedTestTypes> first;
	first.emplace(
		std::initializer_list<const reflect::STypeDesc*> { test::TypeDescOf<documentregistry::SCacheWeaponA>() });
	const reflect::TypeId weapon = test::CScopedTestTypes::Find<documentregistry::SCacheWeaponA>();
	CAssetRegistry registry(MakeDesc(tree, pool, &ddc));
	// The tree cache is the given DDC's (what CEngine::StartUp hands its registry: registry.Ddc = DerivedData.get()).
	EXPECT_EQ(registry.GetDerivedDataCache(), &ddc);
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	ASSERT_TRUE(Settle(pool, registry));
	EXPECT_EQ(GetIntTag(registry.Live(), FindRecord(registry.Live(), "/Project/Weapons/W0.frt"), "Damage"), 10);
	const uint64 analyzed = registry.GetCounters().Analyzed;

	// The module reloads with a changed default: the type's table goes, its records are gathered again - from the cache.
	first.reset();
	const test::CScopedTestTypes second { test::TypeDescOf<documentregistry::SCacheWeaponB>() };
	ASSERT_EQ(test::CScopedTestTypes::Find<documentregistry::SCacheWeaponB>(), weapon) << "a rebind keeps the TypeId";
	const uint64 parsesBefore = reflect::GetYamlParseCount();
	const uint16 changed[] = { weapon };
	platform::NotifyModuleLoaded(platform::SModuleLoadInfo { second.GetImage(), changed });
	ASSERT_TRUE(Settle(pool, registry));
	EXPECT_EQ(registry.GetCounters().TypeTablesDropped, 1u);
	EXPECT_EQ(registry.GetCounters().Analyzed - analyzed, Documents + 1u) << "every record of the type, once";
	EXPECT_EQ(reflect::GetYamlParseCount(), parsesBefore)
		<< "a re-gather parses nothing: one tree-cache hit per document";
	EXPECT_EQ(GetIntTag(registry.Live(), FindRecord(registry.Live(), "/Project/Weapons/W0.frt"), "Damage"), 11);
	EXPECT_EQ(GetIntTag(registry.Live(), FindRecord(registry.Live(), "/Project/Weapons/Strong.frt"), "Damage"), 40);
	registry.ShutDown();
}

// §5.5 step 4: a module release leaves a type a stub; its documents keep their tags (StaleTags) instead of being
// analyzed schema-free, and are gathered again once the type returns.
TEST(DocumentRegistryTest, AReleasedTypesDocumentsKeepTheirTagsStaleUntilTheTypeReturns)
{
	const test::rules::CRulesTree tree("Тип відійшов");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	tree.WriteProjectContent("Weapons/Strong.frt", "$type: DocTest.CacheWeapon\nDamage: 40\n");
	tree.WriteProjectContent(
		"Data/Ammo.frt", "$type: frt.DataTable\n$rowType: DocTest.AmmoRow\nRows:\n  Rifle556: { Damage: 10 }\n");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	std::optional<test::CScopedTestTypes> first;
	first.emplace(std::initializer_list<const reflect::STypeDesc*> {
		test::TypeDescOf<documentregistry::SCacheWeaponA>(), test::TypeDescOf<SAmmoRow>(),
		test::TypeDescOf<SWeaponData>()
	});
	ASSERT_TRUE(first->IsRegistered());
	const reflect::TypeId weapon = test::CScopedTestTypes::Find<documentregistry::SCacheWeaponA>();
	const reflect::TypeId ammo = test::CScopedTestTypes::Find<SAmmoRow>();
	const reflect::TypeId weaponData = test::CScopedTestTypes::Find<SWeaponData>();
	CAssetRegistry registry(MakeDesc(tree, pool));
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	ASSERT_TRUE(Settle(pool, registry));
	const auto check = [&] (bool bStale)
	{
		const CRegistryView& view = registry.Live();
		const SRecordId strong = FindRecord(view, "/Project/Weapons/Strong.frt");
		const SRecordId table = FindRecord(view, "/Project/Data/Ammo.frt");
		EXPECT_EQ(GetIntTag(view, strong, "Damage"), 40) << Dump(view).CStr();
		EXPECT_EQ(GetIntTag(view, FindRow(view, "/Project/Data/Ammo.frt", "Rifle556"), "Damage"), 10)
			<< Dump(view).CStr();
		EXPECT_EQ(HasAnyFlags(GetFlags(view, strong), ERecordFlags::StaleTags), bStale);
		EXPECT_EQ(HasAnyFlags(GetFlags(view, table), ERecordFlags::StaleTags), bStale);
		EXPECT_FALSE(HasAnyFlags(GetFlags(view, strong), ERecordFlags::Schemaless));
	};
	check(false);
	const uint64 analyzed = registry.GetCounters().Analyzed;

	// The module goes (its types are stubs now) and a module without them loads.
	first.reset();
	static const uint8 image[16] = {};
	const uint16 gone[] = { weapon, ammo, weaponData };
	platform::NotifyModuleLoaded(
		platform::SModuleLoadInfo { platform::SModuleImage { image, image + sizeof(image) }, gone });
	ASSERT_TRUE(Settle(pool, registry));
	check(true);
	EXPECT_EQ(registry.GetCounters().Analyzed, analyzed) << "no Analyze without the types: it would lose the tags";

	// The types return (the same TagSchemaHash): the waiting documents are gathered again.
	const test::CScopedTestTypes second {
		test::TypeDescOf<documentregistry::SCacheWeaponA>(), test::TypeDescOf<SAmmoRow>(),
		test::TypeDescOf<SWeaponData>()
	};
	ASSERT_TRUE(second.IsRegistered());
	ASSERT_EQ(test::CScopedTestTypes::Find<documentregistry::SCacheWeaponA>(), weapon);
	ASSERT_EQ(test::CScopedTestTypes::Find<SAmmoRow>(), ammo);
	platform::NotifyModuleLoaded(platform::SModuleLoadInfo { second.GetImage(), gone });
	ASSERT_TRUE(Settle(pool, registry));
	check(false);
	EXPECT_EQ(registry.GetCounters().Analyzed - analyzed, 2u);
	registry.ShutDown();
}

// A folder's Validation: overrides apply to layer 2's DATA007 on either path: the worker's and the main-thread step's.
TEST(DocumentRegistryTest, ValidationOverridesApplyToTheMainThreadStepsProblemsAsToTheWorkers)
{
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types {
		test::TypeDescOf<SLoadout>(), test::TypeDescOf<SGearRow>(), test::TypeDescOf<SAmmoRow>(),
		test::TypeDescOf<SWeaponData>()
	};
	ASSERT_TRUE(types.IsRegistered());
	const test::rules::CRulesTree tree("Перевизначення серйозності");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\nValidation: { DATA007: Warning }\n");
	tree.WriteProjectContent("Loadouts/Heavy.frt", "$type: DocTest.Loadout\nWeight: -1\n");
	tree.WriteProjectContent("Data/Gear.frt", MakeGearTable(5u, 2u).View());
	tree.WriteProjectContent(
		"Data/Ammo.frt", "$type: frt.DataTable\n$rowType: DocTest.AmmoRow\nRows:\n  Big: { Damage: 2000 }\n");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	CAssetRegistry registry(MakeDesc(tree, pool));
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	ASSERT_TRUE(Settle(pool, registry));
	const CRegistryView& view = registry.Live();
	for (const FStringView path :
		{ FStringView("/Project/Loadouts/Heavy.frt"), FStringView(GearPath), FStringView("/Project/Data/Ammo.frt") })
	{
		const std::vector<SDiagnostic> problems = GetProblems(view, path, Data007);
		ASSERT_EQ(problems.size(), 1u) << path.ToStdString() << "\n" << Dump(view).CStr();
		EXPECT_EQ(problems[0].Severity, ESeverity::Warning) << path.ToStdString();
	}
	EXPECT_EQ(registry.GetCounters().DeferredGathers, 2u) << "the loadout and the gear table ran on the main thread";
	registry.ShutDown();
}

// The main-thread step builds instances of the rows Analyze registered only: a refused row (ROW001) is validated nowhere.
TEST(DocumentRegistryTest, TheMainThreadStepSkipsTheRowsAnalyzeRefused)
{
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types { test::TypeDescOf<SGearRow>() };
	const test::rules::CRulesTree tree("Відхилені рядки");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	tree.WriteProjectContent(
		"Data/Gear.frt",
		"$type: frt.DataTable\n$rowType: DocTest.GearRow\nRows:\n  G1: { Level: 1 }\n  g1: { Level: 120 }\n  9x: { Level: 130 }\n");
	SProbe& probe = GetProbe();
	const uint32 before = probe.GearComputes.load();
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	CAssetRegistry registry(MakeDesc(tree, pool));
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	ASSERT_TRUE(Settle(pool, registry));
	const CRegistryView& view = registry.Live();
	EXPECT_EQ(GetProblems(view, GearPath, Row001).size(), 2u) << Dump(view).CStr();
	EXPECT_TRUE(GetProblems(view, GearPath, Data007).empty())
		<< "the refused rows' levels are past the cap, but no row of theirs exists";
	EXPECT_EQ(probe.GearComputes.load() - before, 1u) << "G1 alone";
	EXPECT_EQ(GetIntTag(view, FindRow(view, GearPath, "G1"), "PartCount"), 0);
	registry.ShutDown();
}

// The main-thread step gives each row its own computed tags whether the record lists its rows in its tree's order or not
// (the step matches them in order, and by key where they disagree), and a small table's follow-up is published in the
// frame that ran its last row (only a table of hundreds of rows gets a slice of its own for it), or in the next one when that
// frame's slice was over. A preempted thread uses its slice up on any machine, so which of the two it was is no failure by
// itself: only a Pump that took less than the slice and left the follow-up for the next one is.
TEST(DocumentRegistryTest, TheMainThreadStepGivesEachRowItsOwnTagsInEitherRowOrderAndASmallTableSettlesWithItsLastRow)
{
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types { test::TypeDescOf<SGearRow>() };
	ASSERT_TRUE(types.IsRegistered());
	const reflect::TypeId gearRow = test::CScopedTestTypes::Find<SGearRow>();
	constexpr uint32 RowCount = 12u;
	const test::rules::CRulesTree tree("Порядок рядків");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	tree.WriteProjectContent("Data/Gear.frt", MakeGearTable(RowCount, ~0u).View());
	SProbe& probe = GetProbe();
	probe.SpinMicroseconds.store(0u);
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	SAssetRegistryDesc desc = MakeDesc(tree, pool);
	desc.FrameBudgetMs = 1000.0f;   // the step's slice is its 1 ms whole, whatever the frame's commits took
	CAssetRegistry registry(std::move(desc));
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	ASSERT_TRUE(Settle(pool, registry));
	// The slice without what the step wants left for the follow-up of 12 rows (0.05 ms): a Pump that took less had the time.
	constexpr double SliceWithTimeLeftMs = 0.9;

	for (const bool bReversed : { false, true })
	{
		// Analyze's result as a worker queues it: the record TagsPending without PartCount, and a tree whose row i has
		// (i * 3 + Shift) % 7 parts (neighbours differ, so a count on the wrong row shows).
		const uint32 shift = bReversed ? 2u : 1u;
		const auto partsOf = [shift] (uint32 Row) { return (Row * 3u + shift) % 7u; };
		FString text("$type: frt.DataTable\n$rowType: DocTest.GearRow\nRows:\n");
		for (uint32 i = 0u; i < RowCount; ++i)
		{
			text.AppendFormat("  Gear{:03}:\n    Parts: [", i);
			for (uint32 p = 0u; p < partsOf(i); ++p)
			{
				text.AppendFormat("{}{}", p == 0u ? " " : ", ", p);
			}
			text += " ]\n    Level: 1\n";
		}
		auto document = std::make_shared<reflect::CDataTree>();
		ASSERT_TRUE(reflect::ParseYaml(text.View(), *document));
		SRegistryDelta delta;
		SRecordUpsert& record = delta.RecordUpserts.emplace_back(
			MakeRecordUpsertFromView(registry.Live(), FindRecord(registry.Live(), GearPath)));
		ASSERT_EQ(record.SubEntries.size(), RowCount);
		record.Flags |= ERecordFlags::TagsPending;
		for (SSubEntryDecl& sub : record.SubEntries)
		{
			sub.Flags |= ERecordFlags::TagsPending;
			std::erase_if(sub.Tags, [] (const STagDecl& Tag) { return Tag.Key == "PartCount"; });
		}
		if (bReversed)
		{
			std::reverse(record.SubEntries.begin(), record.SubEntries.end());
		}
		SAssetRegistryTestAccess::QueueAnalyzed(
			registry, std::move(delta), GearPath, reflect::core_types::Get().DataTable, gearRow, std::move(document));

		const uint32 before = probe.GearComputes.load();
		bool bRanEveryRow = false;
		double lastRowMs = 0.0;              // what the Pump that ran the last row took
		uint32 pumpsToThePublication = 0u;   // after it: 0 when it published the follow-up itself
		bool bPublished = false;
		FString firstLabel;
		ASSERT_TRUE(test::WaitUntil([&]
		{
			pool.PumpCompletions();
			const uint64 start = platform::ReadTimestamp();
			registry.Pump();
			const double milliseconds = platform::TimestampToSeconds(platform::ReadTimestamp() - start) * 1000.0;
			const SRecordId gear = FindRecord(registry.Live(), GearPath);
			if (firstLabel.IsEmpty())
			{
				registry.Live().ForEachSubEntry(gear, [&] (SRecordId Sub)
				{
					SAssetData data;
					if (firstLabel.IsEmpty() && registry.Live().GetRecord(Sub, data))
					{
						firstLabel = data.Name;
					}
				});
			}
			if (bRanEveryRow && !bPublished)
			{
				++pumpsToThePublication;
			}
			else if (!bRanEveryRow && probe.GearComputes.load() - before == RowCount)
			{
				bRanEveryRow = true;
				lastRowMs = milliseconds;
			}
			bPublished = bRanEveryRow && !HasAnyFlags(GetFlags(registry.Live(), gear), ERecordFlags::TagsPending);
			return registry.IsIdle();
		}, std::chrono::seconds(60)));
		EXPECT_EQ(firstLabel, bReversed ? "Gear011" : "Gear000") << "the view lists the rows in the record's order";
		EXPECT_TRUE(bRanEveryRow) << bReversed;
		EXPECT_TRUE(bPublished) << bReversed;
		EXPECT_LE(pumpsToThePublication, 1u)
			<< "the frame after a used-up slice starts with the follow-up, reversed " << bReversed;
		EXPECT_TRUE(pumpsToThePublication == 0u || lastRowMs >= SliceWithTimeLeftMs)
			<< "the Pump of the last row took " << lastRowMs
			<< " ms and left a 12-row table's follow-up for the next one, reversed " << bReversed;
		const CRegistryView& view = registry.Live();
		EXPECT_FALSE(HasAnyFlags(GetFlags(view, FindRecord(view, GearPath)), ERecordFlags::TagsPending));
		for (uint32 i = 0u; i < RowCount; ++i)
		{
			const SRecordId row = FindRow(view, GearPath, FString::Format("Gear{:03}", i).View());
			EXPECT_EQ(GetIntTag(view, row, "PartCount"), static_cast<int64>(partsOf(i)))
				<< "row " << i << ", reversed " << bReversed;
			EXPECT_FALSE(HasAnyFlags(GetFlags(view, row), ERecordFlags::TagsPending)) << i;
		}
	}
	registry.ShutDown();
}

// TagsPending is never persisted (decision 11): the main-thread step it waits for lives in memory only, so a journal
// replay after a crash before the step's follow-up must analyze the record again (StaleTags), as a snapshot does.
TEST(DocumentRegistryTest, ATagsPendingRecordIsJournaledStaleTags)
{
	SRegistryDelta delta;
	SRecordUpsert& record = delta.RecordUpserts.emplace_back();
	record.FileMountPath = FString(GearPath);
	record.Guid = MakeProvisionalGuid(GearPath);
	record.Type = reflect::core_types::Get().DataTable;
	record.AssetType = EAssetTypeIndex::DataTable;
	record.Importer = FString("Document");
	record.Flags = ERecordFlags::TagsPending | ERecordFlags::Primary;
	SSubEntryDecl& row = record.SubEntries.emplace_back();
	row.Label = FString("G1");
	row.SubId = MakeSubId("row:G1");
	row.Type = reflect::core_types::Get().Unknown;
	row.Flags = ERecordFlags::TagsPending | ERecordFlags::PinnedId;
	std::vector<uint8> bytes;
	EncodeRegistryDelta(delta, bytes);
	const std::optional<SRegistryDelta> decoded = DecodeRegistryDelta(bytes);
	ASSERT_TRUE(decoded.has_value());
	ASSERT_EQ(decoded->RecordUpserts.size(), 1u);
	const SRecordUpsert& read = decoded->RecordUpserts[0];
	EXPECT_EQ(read.Flags, ERecordFlags::StaleTags | ERecordFlags::Primary);
	ASSERT_EQ(read.SubEntries.size(), 1u);
	EXPECT_EQ(read.SubEntries[0].Flags, ERecordFlags::StaleTags | ERecordFlags::PinnedId);
}
