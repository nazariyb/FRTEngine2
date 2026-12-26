// The main-thread step's result for a record Analyze committed TagsPending (M5 decision 11, RegistryDelta.h
// SComputedTagsSet): the store writes the computed columns of the record and its rows in place and clears TagsPending,
// with nothing else of the record upserted again; a record that no longer waits is left alone; the journal replays the
// result (its own item kind, format 6), and a replay without it leaves the record StaleTags; the asset registry parks a
// step whose type a module release left a stub until the module loads again. And the edge declarations' hash that lets
// a re-upserted table with thousands of rows skip comparing its edges one by one finds every change it must. The settled
// wait ends only when no step is left, and names what no step will complete.
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <optional>
#include <thread>

#include "../../Reflect/ScopedTestTypes.h"
#include "../Query/QueryBenchmarkGenerator.h"
#include "../Rules/RulesTestUtils.h"
#include "AssetRegistryTestAccess.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Registry/Journal.h"
#include "Assets/Registry/RegistryTables.h"
#include "Jobs/WorkerPool.h"
#include "Platform/ModuleRelease.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/ReflectMacros.h"
#include "RegistryTestFixture.h"
#include "TestCommon.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::assets::registry_test;


namespace computedtest
{
// A record no worker may construct (a TArray), whose computed tag takes longer than a whole slice of the main-thread step
// while bSlow is on.
struct SSlow
{
	int32 Value = 0;
	TArray<int32> Parts;
};


std::atomic<bool> bSlow = false;

int64 ComputeTwice (const SSlow& Slow)
{
	if (bSlow.load())
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	return int64 { Slow.Value } * 2;
}
}


FRT_DECLARE_TYPE(computedtest::SSlow, "ComputedTest.Slow");

FRT_REFLECT_STRUCT(computedtest::SSlow, meta::DataAsset, meta::ComputedTag<&computedtest::ComputeTwice>("Twice"))
	FRT_FIELD(Value)
	FRT_FIELD(Parts)
FRT_REFLECT_END()


namespace
{
constexpr FStringView WeaponPath = "/Project/Data/Rifle.frt";
constexpr FStringView TablePath = "/Project/Data/Ammo.frt";

ERecordFlags GetFlags (const CRegistryView& View, SRecordId Record)
{
	SAssetData data;
	return View.GetRecord(Record, data) ? data.Flags : ERecordFlags::None;
}

std::optional<double> GetDouble (const CRegistryView& View, SRecordId Record, FStringView Key)
{
	STagValue value;
	return View.GetTag(Record, Key, value) ? std::optional<double>(value.AsDouble()) : std::nullopt;
}

std::optional<int64> GetInt (const CRegistryView& View, SRecordId Record, FStringView Key)
{
	STagValue value;
	return View.GetTag(Record, Key, value) ? std::optional<int64>(value.AsInt64()) : std::nullopt;
}

// A Bench.Weapon record without its computed DPS, TagsPending (what Analyze commits for a type no worker constructs).
SRecordUpsert MakePendingWeapon (const query_bench::CBenchTypes& Types, double Damage)
{
	SRecordUpsert record = MakeRecord(WeaponPath, Types.Weapon, "Document");
	record.Flags = ERecordFlags::Primary | ERecordFlags::TagsPending;
	record.AnalyzeStamp = 0x77u;   // as Analyze leaves one: 0 is a record a snapshot lost part of, which no step's result completes
	record.Tags = {
		STagDecl { "Damage", STagValue::FromDouble(Damage) },
		STagDecl { "Rate", STagValue::FromDouble(600.0) }
	};
	return record;
}

// A frt.DataTable of Bench.RowDeferred rows Row_0.. without their computed TagCount, every row TagsPending.
SRecordUpsert MakePendingTable (const query_bench::CBenchTypes& Types, uint32 Rows)
{
	SRecordUpsert record = MakeRecord(TablePath, reflect::core_types::Get().DataTable, "Document");
	record.Flags = ERecordFlags::Primary | ERecordFlags::TagsPending;
	record.AnalyzeStamp = 0x77u;
	for (uint32 i = 0u; i < Rows; ++i)
	{
		const FString key = FString::Format("Row_{}", i);
		record.SubEntries.push_back(SSubEntryDecl {
			key,
			MakeRowId(key),
			Types.RowDeferred,
			ERecordFlags::TagsPending,
			{ MakeIntTag("Damage", 10 + i), MakeIntTag("Tags", i) }
		});
	}
	return record;
}

SComputedTagsSet MakeTableResult (const query_bench::CBenchTypes& Types, uint32 Rows, int64 Base)
{
	SComputedTagsSet computed;
	computed.FileMountPath = FString(TablePath);
	computed.Type = reflect::core_types::Get().DataTable;
	computed.RowType = Types.RowDeferred;
	for (uint32 i = 0u; i < Rows; ++i)
	{
		computed.Rows.push_back(
			SComputedTagRow { MakeRowId(FString::Format("Row_{}", i).View()), { MakeIntTag("TagCount", Base + i) } });
	}
	return computed;
}

SComputedTagsSet MakeWeaponResult (const query_bench::CBenchTypes& Types, double Dps)
{
	SComputedTagsSet computed;
	computed.FileMountPath = FString(WeaponPath);
	computed.Type = Types.Weapon;
	computed.Tags = { STagDecl { "DPS", STagValue::FromDouble(Dps) } };
	return computed;
}

// The mounts, both files and both records committed TagsPending.
void CommitPending (CRegistryStore& Store, const query_bench::CBenchTypes& Types, uint32 Rows)
{
	SRegistryDelta delta = MakeMountsDelta();
	delta.FileUpserts.push_back(MakeFile(WeaponPath));
	delta.FileUpserts.push_back(MakeFile(TablePath));
	delta.RecordUpserts.push_back(MakePendingWeapon(Types, 10.0));
	delta.RecordUpserts.push_back(MakePendingTable(Types, Rows));
	Store.Commit(std::move(delta));
}
}


TEST(ComputedTagsTest, TheStepsResultWritesTheComputedColumnsInPlaceAndClearsTagsPending)
{
	FRT_TEST_MEMORY_POOL();
	const query_bench::CBenchTypes types;
	ASSERT_TRUE(types.IsRegistered());
	constexpr uint32 Rows = 40u;
	CRegistryStore store;
	CommitPending(store, types, Rows);
	// A record's id carries the revision it last changed in: found again after every commit that touches it.
	const auto weapon = [&] { return FindRecord(store.Live(), WeaponPath); };
	const auto table = [&] { return FindRecord(store.Live(), TablePath); };
	ASSERT_TRUE(weapon().IsValid() && table().IsValid());
	EXPECT_FALSE(GetDouble(store.Live(), weapon(), "DPS").has_value()) << "absent while TagsPending, never stale";
	const uint32 subRowsBefore = GetTables(store.Live()).SubEntries.Owner.Size();
	const uint32 edgesBefore = GetTables(store.Live()).Graph.LiveEdges;

	SRegistryDelta result;
	result.ComputedTags.push_back(MakeWeaponResult(types, 100.0));
	result.ComputedTags.push_back(MakeTableResult(types, Rows, 1000));
	store.Commit(std::move(result));
	const CRegistryView& view = store.Live();
	EXPECT_EQ(store.GetLastCommitStats().RecordsChanged, 2u) << "one Modified per record";
	EXPECT_EQ(GetDouble(view, weapon(), "DPS"), 100.0);
	EXPECT_EQ(GetDouble(view, weapon(), "Damage"), 10.0) << "the other columns stay";
	EXPECT_FALSE(HasAnyFlags(GetFlags(view, weapon()), ERecordFlags::TagsPending));
	EXPECT_TRUE(HasAnyFlags(GetFlags(view, weapon()), ERecordFlags::Primary));
	EXPECT_FALSE(HasAnyFlags(GetFlags(view, table()), ERecordFlags::TagsPending));
	for (uint32 i = 0u; i < Rows; ++i)
	{
		const std::optional<SRecordId> row = view.FindRow(table(), FString::Format("Row_{}", i).View());
		ASSERT_TRUE(row.has_value()) << i;
		EXPECT_EQ(GetInt(view, *row, "TagCount"), 1000 + static_cast<int64>(i)) << i;
		EXPECT_EQ(GetInt(view, *row, "Damage"), 10 + static_cast<int64>(i)) << i;
		EXPECT_FALSE(HasAnyFlags(GetFlags(view, *row), ERecordFlags::TagsPending)) << i;
	}
	EXPECT_EQ(GetTables(view).SubEntries.Owner.Size(), subRowsBefore) << "no row upserted again";
	EXPECT_EQ(GetTables(view).Graph.LiveEdges, edgesBefore);
	std::vector<SRecordId> records;
	EXPECT_EQ(view.RunText("rows TagCount>=1000", records).value_or(0u), Rows);

	// The record waits no more: a late result (a step for a state that is gone) changes nothing.
	SRegistryDelta late;
	late.ComputedTags.push_back(MakeWeaponResult(types, 5.0));
	store.Commit(std::move(late));
	EXPECT_EQ(GetDouble(store.Live(), weapon(), "DPS"), 100.0);
	EXPECT_EQ(store.GetLastCommitStats().RecordsChanged, 0u);
}

// Only computed keys are written: a result naming another key leaves it as the record's upsert wrote it, and a computed key
// the result does not name becomes absent; a result for another type, or for a record analyzed again since, is ignored.
TEST(ComputedTagsTest, AResultWritesOnlyComputedKeysAndOnlyForTheRecordStateItWasComputedFor)
{
	FRT_TEST_MEMORY_POOL();
	const query_bench::CBenchTypes types;
	ASSERT_TRUE(types.IsRegistered());
	CRegistryStore store;
	CommitPending(store, types, 3u);
	const auto weapon = [&] { return FindRecord(store.Live(), WeaponPath); };

	SComputedTagsSet other = MakeWeaponResult(types, 1.0);
	other.Type = types.RowDeferred;   // the record is a Bench.Weapon
	SRegistryDelta wrongType;
	wrongType.ComputedTags.push_back(std::move(other));
	store.Commit(std::move(wrongType));
	EXPECT_TRUE(HasAnyFlags(GetFlags(store.Live(), weapon()), ERecordFlags::TagsPending));

	SComputedTagsSet mixed = MakeWeaponResult(types, 50.0);
	mixed.Tags.push_back(STagDecl { "Damage", STagValue::FromDouble(99.0) });
	SRegistryDelta result;
	result.ComputedTags.push_back(std::move(mixed));
	store.Commit(std::move(result));
	EXPECT_EQ(GetDouble(store.Live(), weapon(), "DPS"), 50.0);
	EXPECT_EQ(GetDouble(store.Live(), weapon(), "Damage"), 10.0) << "not a computed key: dropped";

	// Analyzed again (TagsPending), then a result that names no DPS: the column is absent, as the step computed it.
	SRegistryDelta again;
	again.RecordUpserts.push_back(MakePendingWeapon(types, 20.0));
	store.Commit(std::move(again));
	SComputedTagsSet empty = MakeWeaponResult(types, 0.0);
	empty.Tags.clear();
	SRegistryDelta none;
	none.ComputedTags.push_back(std::move(empty));
	store.Commit(std::move(none));
	EXPECT_FALSE(GetDouble(store.Live(), weapon(), "DPS").has_value());
	EXPECT_FALSE(HasAnyFlags(GetFlags(store.Live(), weapon()), ERecordFlags::TagsPending));

	// A record StaleTags (a dropped table, a stale type) waits for an Analyze, not for this step.
	SRecordUpsert stale = MakePendingWeapon(types, 30.0);
	stale.Flags |= ERecordFlags::StaleTags;
	SRegistryDelta staleDelta;
	staleDelta.RecordUpserts.push_back(std::move(stale));
	store.Commit(std::move(staleDelta));
	SRegistryDelta ignored;
	ignored.ComputedTags.push_back(MakeWeaponResult(types, 7.0));
	store.Commit(std::move(ignored));
	EXPECT_FALSE(GetDouble(store.Live(), weapon(), "DPS").has_value());
	EXPECT_TRUE(HasAnyFlags(GetFlags(store.Live(), weapon()), ERecordFlags::StaleTags));
}

// The journal (format 6) stores the result as its own item; TagsPending is journaled StaleTags (ToPersistedRecordFlags),
// so a replay that ends before the result leaves the record StaleTags (analyzed again), and one with it ends where the
// live store did. FilterDeltaByMount keeps the result with its record's mount.
TEST(ComputedTagsTest, AJournalReplaysTheStepsResultAndWithoutItTheRecordStaysStale)
{
	FRT_TEST_MEMORY_POOL();
	const query_bench::CBenchTypes types;
	ASSERT_TRUE(types.IsRegistered());
	constexpr uint32 Rows = 5u;
	SRegistryDelta pending = MakeMountsDelta();
	pending.FileUpserts.push_back(MakeFile(WeaponPath));
	pending.FileUpserts.push_back(MakeFile(TablePath));
	pending.RecordUpserts.push_back(MakePendingWeapon(types, 10.0));
	pending.RecordUpserts.push_back(MakePendingTable(types, Rows));
	SRegistryDelta result;
	result.ComputedTags.push_back(MakeWeaponResult(types, 100.0));
	result.ComputedTags.push_back(MakeTableResult(types, Rows, 7));

	CRegistryStore live;
	SRegistryDelta liveFirst = pending;
	SRegistryDelta liveSecond = result;
	live.Commit(std::move(liveFirst));
	live.Commit(std::move(liveSecond));

	std::vector<uint8> first;
	std::vector<uint8> second;
	EncodeRegistryDelta(pending, first);
	EncodeRegistryDelta(result, second);
	std::optional<SRegistryDelta> decodedFirst = DecodeRegistryDelta(first);
	std::optional<SRegistryDelta> decodedSecond = DecodeRegistryDelta(second);
	ASSERT_TRUE(decodedFirst.has_value() && decodedSecond.has_value());
	ASSERT_EQ(decodedSecond->ComputedTags.size(), 2u);
	EXPECT_TRUE(decodedSecond->ComputedTags[0].bReplayed);
	EXPECT_EQ(decodedSecond->ComputedTags[0].Type, types.Weapon);
	EXPECT_EQ(decodedSecond->ComputedTags[1].RowType, types.RowDeferred);
	ASSERT_EQ(decodedSecond->ComputedTags[1].Rows.size(), Rows);
	EXPECT_EQ(decodedSecond->ComputedTags[1].Rows[3].SubId, MakeRowId("Row_3"));
	EXPECT_EQ(decodedSecond->ComputedTags[1].Rows[3].Tags[0].Value.AsInt64(), 10);

	CRegistryStore cut;
	SRegistryDelta cutFirst = *decodedFirst;
	cut.Commit(std::move(cutFirst));
	const SRecordId cutWeapon = FindRecord(cut.Live(), WeaponPath);
	EXPECT_TRUE(HasAnyFlags(GetFlags(cut.Live(), cutWeapon), ERecordFlags::StaleTags))
		<< "TagsPending is journaled StaleTags";
	EXPECT_FALSE(HasAnyFlags(GetFlags(cut.Live(), cutWeapon), ERecordFlags::TagsPending));

	CRegistryStore replayed;
	replayed.Commit(std::move(*decodedFirst));
	replayed.Commit(std::move(*decodedSecond));
	EXPECT_EQ(Dump(replayed.Live()), Dump(live.Live())) << "the replay ends where the live store did";
	const SRecordId weapon = FindRecord(replayed.Live(), WeaponPath);
	EXPECT_FALSE(HasAnyFlags(GetFlags(replayed.Live(), weapon), ERecordFlags::StaleTags | ERecordFlags::TagsPending));
	EXPECT_EQ(GetDouble(replayed.Live(), weapon, "DPS"), 100.0);

	SRegistryDelta mixedMounts = result;
	mixedMounts.ComputedTags[1].FileMountPath = "/Engine/Data/Ammo.frt";
	const SRegistryDelta project =
		FilterDeltaByMount(mixedMounts, [] (FStringView Mount) { return Mount == "Project"; });
	ASSERT_EQ(project.ComputedTags.size(), 1u);
	EXPECT_EQ(project.ComputedTags[0].FileMountPath, WeaponPath);
	EXPECT_FALSE(project.IsEmpty());
}

/**
 * A step whose type a module release left a stub is parked, not retired, and runs when the module loads again, also with
 * an unchanged schema (no record is marked stale then, so nothing else would ask for it): an Unload barrier with no load
 * after it, a Pump (the step finds its type a stub), then the types registered again and the module's load announced.
 */
TEST(ComputedTagsTest, AStepWhoseTypeAReleaseLeftAStubRunsWhenTheModuleLoadsAgain)
{
	FRT_TEST_MEMORY_POOL();
	std::optional<query_bench::CBenchTypes> types;
	types.emplace();
	ASSERT_TRUE(types->IsRegistered());
	const reflect::TypeId weaponType = types->Weapon;
	const test::rules::CRulesTree tree("Відкладений крок і модуль");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
	desc.Pool = &pool;
	desc.FrameBudgetMs = 0.0;   // a Pump commits one delta and runs no step after it
	CAssetRegistry registry(desc);
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));

	SRegistryDelta add;
	add.FileUpserts.push_back(MakeFile(WeaponPath));
	add.RecordUpserts.push_back(MakePendingWeapon(*types, 10.0));
	auto document = std::make_shared<reflect::CDataTree>();
	ASSERT_TRUE(reflect::ParseYaml("$type: Bench.Weapon\nDamage: 12\nRate: 300\nModes: [1]\n", *document));
	SAssetRegistryTestAccess::QueueAnalyzed(
		registry, std::move(add), WeaponPath, weaponType, reflect::InvalidTypeId, std::move(document));
	pool.PumpCompletions();
	registry.Pump();
	const SRecordId weapon = FindRecord(registry.Live(), WeaponPath);
	ASSERT_TRUE(weapon.IsValid());
	ASSERT_TRUE(HasAnyFlags(GetFlags(registry.Live(), weapon), ERecordFlags::TagsPending))
		<< "committed, its step not run yet";

	types.reset();   // the release: Bench.Weapon is a stub now (no pool drain: the step stays queued under its epoch)
	ASSERT_FALSE(reflect::CTypeRegistry::Get().IsBound(weaponType));
	for (uint32 i = 0u; i < 4u; ++i)
	{
		pool.PumpCompletions();
		registry.Pump();
	}
	EXPECT_TRUE(registry.IsIdle()) << "parked: nothing runs while the type is a stub";
	EXPECT_TRUE(
		HasAnyFlags(GetFlags(registry.Live(), FindRecord(registry.Live(), WeaponPath)), ERecordFlags::TagsPending));

	types.emplace();   // the same names rebind the same TypeIds, with the same schema
	ASSERT_EQ(types->Weapon, weaponType);
	platform::NotifyModuleLoaded(platform::SModuleLoadInfo { platform::SModuleImage {}, {} });
	for (uint32 i = 0u; i < 50u && !registry.IsIdle(); ++i)
	{
		pool.PumpCompletions();
		registry.Pump();
	}
	pool.PumpCompletions();
	registry.Pump();
	EXPECT_TRUE(registry.IsIdle());
	const SRecordId after = FindRecord(registry.Live(), WeaponPath);
	query_bench::SBenchWeapon expected;
	expected.Damage = 12.f;
	expected.Rate = 300.f;
	EXPECT_EQ(GetDouble(registry.Live(), after, "DPS"), query_bench::ComputeBenchDps(expected))
		<< "the computed tag after the load";
	EXPECT_FALSE(HasAnyFlags(GetFlags(registry.Live(), after), ERecordFlags::TagsPending));
	registry.ShutDown();
}

/**
 * The scan is Ready while the steps of what it committed still wait: WaitUntilSettled runs them all, so that a reader of
 * the whole registry's tags (a cook, a query over the catalog) sees every record's. A record still pending when no step is
 * left (its type went while it waited) is named, sorted, and the wait answers false and does not hang.
 */
TEST(ComputedTagsTest, TheSettledWaitEndsWithEveryComputedTagInAndNamesARecordNoStepWillComplete)
{
	FRT_TEST_MEMORY_POOL();
	const query_bench::CBenchTypes types;
	ASSERT_TRUE(types.IsRegistered());
	const test::CScopedTestTypes slowTypes { test::TypeDescOf<computedtest::SSlow>() };
	ASSERT_TRUE(slowTypes.IsRegistered());
	constexpr uint32 Files = 2000u;
	const test::rules::CRulesTree tree("Усі записи готові");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	for (uint32 i = 0u; i < Files; ++i)
	{
		tree.WriteProjectContent(
			FString::Format("Slow{}/S{}.frt", i % 8u, i).View(),
			FString::Format("$type: ComputedTest.Slow\nValue: {}\n", i + 1u).View());
	}
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 4u });
	SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
	desc.Pool = &pool;
	CAssetRegistry registry(desc);
	registry.Start();
	// One step per slice while the scan runs: when it is over, most of the records still wait.
	computedtest::bSlow = true;
	const bool bScanned = registry.WaitForInitialScan(120.0);
	computedtest::bSlow = false;
	ASSERT_TRUE(bScanned);
	EXPECT_FALSE(registry.AreRecordsSettled());
	ASSERT_GT(registry.GetPendingRecords().size(), Files / 2u) << "the scan's end alone is not the end of the wait";

	std::vector<FString> pending { "left from before" };
	EXPECT_TRUE(registry.WaitUntilSettled(120.0, &pending));
	EXPECT_EQ(pending.size(), 0u);
	EXPECT_TRUE(registry.AreRecordsSettled());
	uint32 complete = 0u;
	for (uint32 i = 0u; i < Files; ++i)
	{
		const SRecordId record =
			FindRecord(registry.Live(), FString::Format("/Project/Slow{}/S{}.frt", i % 8u, i).View());
		complete += GetInt(registry.Live(), record, "Twice") == std::optional<int64>(int64 { i + 1u } * 2) ? 1u : 0u;
	}
	EXPECT_EQ(complete, Files);

	// Two records whose steps were never queued: nothing will complete them.
	SRegistryDelta orphans;
	for (const FStringView path : { FStringView("/Project/B.frt"), FStringView("/Project/A.frt") })
	{
		SRecordUpsert record = MakePendingWeapon(types, 1.0);
		record.FileMountPath = FString(path);
		record.Guid = MakeProvisionalGuid(path);
		orphans.FileUpserts.push_back(MakeFile(path));
		orphans.RecordUpserts.push_back(std::move(record));
	}
	SAssetRegistryTestAccess::Commit(registry, std::move(orphans));
	EXPECT_FALSE(registry.AreRecordsSettled()) << "no step is left, and two records still wait";
	EXPECT_FALSE(registry.WaitUntilSettled(120.0, &pending));
	EXPECT_EQ(pending, (std::vector<FString> { "/Project/A.frt", "/Project/B.frt" }));
	registry.ShutDown();
}

/**
 * The wait covers the scans the registry owes after its initial one: a record flagged StaleTags while its step waits (what
 * its validators saw changed) is completed by no step, only by the scan that analyzes it again, and a file asked for again
 * has the tags of its last scan until then. Both are in when the wait ends, so no reader of the whole registry sees them.
 */
TEST(ComputedTagsTest, TheSettledWaitCoversTheScansTheRegistryStillOwes)
{
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types { test::TypeDescOf<computedtest::SSlow>() };
	ASSERT_TRUE(types.IsRegistered());
	constexpr FStringView Path = "/Project/Slow/A.frt";
	const test::rules::CRulesTree tree("Ще один обхід");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	tree.WriteProjectContent("Slow/A.frt", "$type: ComputedTest.Slow\nValue: 21\n");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
	desc.Pool = &pool;
	CAssetRegistry registry(desc);
	registry.Start();
	ASSERT_TRUE(registry.WaitUntilSettled(60.0));
	ASSERT_EQ(GetInt(registry.Live(), FindRecord(registry.Live(), Path), "Twice"), std::optional<int64>(42));

	// As a commit leaves a waiting record whose validators saw something else: stale too, its folder's scan asked for.
	SRegistryDelta stale;
	stale.RecordUpserts.push_back(MakeRecord(Path, test::CScopedTestTypes::Find<computedtest::SSlow>(), "Document"));
	stale.RecordUpserts.back().Flags = ERecordFlags::Primary | ERecordFlags::TagsPending | ERecordFlags::StaleTags;
	SAssetRegistryTestAccess::Commit(registry, std::move(stale));
	ASSERT_TRUE(registry.RequestAnalyze(Path));
	EXPECT_FALSE(registry.AreRecordsSettled());
	std::vector<FString> pending;
	EXPECT_TRUE(registry.WaitUntilSettled(60.0, &pending)) << "the scan completes it";
	EXPECT_TRUE(pending.empty());
	EXPECT_TRUE(registry.AreRecordsSettled());
	EXPECT_EQ(GetInt(registry.Live(), FindRecord(registry.Live(), Path), "Twice"), std::optional<int64>(42));

	tree.WriteProjectContent("Slow/A.frt", "$type: ComputedTest.Slow\nValue: 500\n");
	ASSERT_TRUE(registry.RequestAnalyze(Path));
	EXPECT_FALSE(registry.AreRecordsSettled()) << "no record waits, and one is about to change";
	EXPECT_TRUE(registry.WaitUntilSettled(60.0));
	EXPECT_EQ(GetInt(registry.Live(), FindRecord(registry.Live(), Path), "Twice"), std::optional<int64>(1000))
		<< "a scan asked for before the wait";
	registry.ShutDown();
}

/**
 * While the snapshots load, the store is a worker's: the questions about every record read nothing of it, and nothing is
 * settled. The pool's one worker is held, so the load is still to come.
 */
TEST(ComputedTagsTest, WhileTheSnapshotsLoadNoRecordIsReadAndNoneIsSettled)
{
	FRT_TEST_MEMORY_POOL();
	const query_bench::CBenchTypes types;
	ASSERT_TRUE(types.IsRegistered());
	const test::rules::CRulesTree tree("Знімок ще читається");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 1u });
	SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
	desc.Pool = &pool;
	desc.bWriter = true;
	{
		CAssetRegistry writer(desc);
		writer.Start();
		ASSERT_TRUE(writer.WaitForInitialScan(60.0));
		writer.ShutDown();
	}
	CAssetRegistry registry(desc);
	SRegistryDelta waiting = MakeMountsDelta();
	waiting.FileUpserts.push_back(MakeFile(WeaponPath));
	waiting.RecordUpserts.push_back(MakePendingWeapon(types, 1.0));
	SAssetRegistryTestAccess::Commit(registry, std::move(waiting));
	ASSERT_EQ(registry.GetPendingRecords(), std::vector<FString> { FString(WeaponPath) });

	std::atomic<bool> bHold = true;
	pool.Submit(jobs::EWorkPriority::High, jobs::NoCancelGroup, [&bHold]
	{
		while (bHold.load())
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
	});
	registry.Start();
	ASSERT_EQ(registry.GetScanState(), EScanState::LoadingSnapshots);
	EXPECT_TRUE(registry.GetPendingRecords().empty());
	EXPECT_FALSE(registry.AreRecordsSettled());
	EXPECT_FALSE(registry.WaitUntilSettled(0.0));
	bHold = false;
	EXPECT_TRUE(registry.WaitForInitialScan(60.0));
	registry.ShutDown();
}

/**
 * A table of many rows (EdgeHashMinEdges or more edges) re-upserted with its sub-entries in place compares its edge
 * declarations' hash with the one its live edges came from. Unchanged, nothing is rewritten (no garbage edge); one edge's
 * target changed, or its field path, or its flags, or the rows reordered (the edges name rows by position), and the edges
 * are written again and resolve to what the declarations say.
 */
TEST(ComputedTagsTest, ATableWithManyEdgesRewritesItsEdgesExactlyWhenTheirDeclarationsChange)
{
	constexpr uint32 Rows = 300u;
	CRegistryStore store;
	SRegistryDelta setup = MakeMountsDelta();
	AddTexture(setup, "/Project/T/A.png");
	AddTexture(setup, "/Project/T/B.png");
	setup.FileUpserts.push_back(MakeFile(TablePath));
	store.Commit(std::move(setup));
	const auto makeTable = [&] (
		bool bReversed,
		uint32 Changed,
		FStringView ChangedTarget,
		FStringView ChangedField,
		EDepFlags ChangedFlags)
	{
		SRecordUpsert record = MakeRecord(TablePath, reflect::core_types::Get().DataTable, "Document");
		for (uint32 n = 0u; n < Rows; ++n)
		{
			const uint32 i = bReversed ? Rows - 1u - n : n;
			const FString key = FString::Format("Row_{}", i);
			record.SubEntries.push_back(
				SSubEntryDecl { key, MakeRowId(key), reflect::core_types::Get().Unknown, ERecordFlags::None, {} });
			SEdgeDecl edge = MakePathEdge(
				i == Changed ? ChangedTarget : FStringView("/Project/T/A.png"),
				i == Changed ? ChangedFlags : EDepFlags::Path,
				i == Changed ? ChangedField : FStringView(FString::Format("Rows.{}.Icon", key)));
			edge.FromSub = MakeRowId(key);
			record.Edges.push_back(std::move(edge));
		}
		SRegistryDelta delta;
		delta.RecordUpserts.push_back(std::move(record));
		store.Commit(std::move(delta));
	};
	// Row i's edge: its target and field path, as the view resolves it.
	const auto edgeOf = [&] (uint32 I) -> std::pair<FString, FString>
	{
		const CRegistryView& view = store.Live();
		const std::optional<SRecordId> row =
			view.FindRow(FindRecord(view, TablePath), FString::Format("Row_{}", I).View());
		SAssetData rowData;
		std::pair<FString, FString> found;
		if (!row.has_value() || !view.GetRecord(*row, rowData))
		{
			return found;
		}
		for (const SDependencyView& dependency : GetDependencies(view, FindRecord(view, TablePath)))
		{
			SAssetData target;
			if (dependency.FromSub == rowData.Id.SubId && view.GetRecord(dependency.To, target))
			{
				found = { target.MountPath, FString(dependency.FieldPath) };
			}
		}
		return found;
	};
	const FString defaultField42("Rows.Row_42.Icon");
	makeTable(false, ~0u, {}, {}, EDepFlags::Path);
	const uint32 garbage = GetTables(store.Live()).Graph.GarbageEdges;
	makeTable(false, ~0u, {}, {}, EDepFlags::Path);
	makeTable(false, ~0u, {}, {}, EDepFlags::Path);
	EXPECT_EQ(GetTables(store.Live()).Graph.GarbageEdges, garbage) << "unchanged twice: no edge rewritten";
	EXPECT_EQ(edgeOf(42), std::make_pair(FString("/Project/T/A.png"), defaultField42));

	makeTable(false, 42u, "/Project/T/B.png", defaultField42.View(), EDepFlags::Path);
	EXPECT_EQ(edgeOf(42).first, "/Project/T/B.png") << "another target";
	EXPECT_GT(GetTables(store.Live()).Graph.GarbageEdges, garbage);
	makeTable(false, 42u, "/Project/T/B.png", "Rows.Row_42.Other", EDepFlags::Path);
	EXPECT_EQ(edgeOf(42).second, "Rows.Row_42.Other") << "another field path";
	makeTable(false, 42u, "/Project/T/B.png", "Rows.Row_42.Other", EDepFlags::Path | EDepFlags::Hard);
	bool bHard = false;
	for (const SDependencyView& dependency : GetDependencies(store.Live(), FindRecord(store.Live(), TablePath)))
	{
		bHard = bHard || HasAnyFlags(dependency.Flags, EDepFlags::Hard);
	}
	EXPECT_TRUE(bHard) << "other flags";

	// The rows reversed (not reused in place) with the same declarations: each edge still comes from its own row.
	makeTable(true, 42u, "/Project/T/B.png", "Rows.Row_42.Other", EDepFlags::Path | EDepFlags::Hard);
	EXPECT_EQ(edgeOf(42).first, "/Project/T/B.png");
	EXPECT_EQ(edgeOf(41), std::make_pair(FString("/Project/T/A.png"), FString("Rows.Row_41.Icon")));
	makeTable(false, 42u, "/Project/T/B.png", "Rows.Row_42.Other", EDepFlags::Path | EDepFlags::Hard);
	EXPECT_EQ(edgeOf(42).first, "/Project/T/B.png");
	EXPECT_EQ(edgeOf(299), std::make_pair(FString("/Project/T/A.png"), FString("Rows.Row_299.Icon")));
}
