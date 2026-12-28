// References into a file whose sub-asset labels are not known (ICatalog::FindUnlabelledAsset, ForEachPendingHardDependency;
// CStreamableManager::SImpl::AwaitsLabels), over ToolRecordTestSupport.h's Test.ToolRecords importer, a registry, a DDC, a build
// service, the pending-label resolver and a manager of their own. The file is a ship whose parts are its sub-assets, and a
// crew of documents names them by id, as a saved document does, or by path. Invariants:
// - while the ship's labels are pending, a request for a part that the registry does not know waits, by id and by path: it is
//   not complete, nothing is logged, and it loads once the export gave the labels; a blocking load waits for all of it;
// - an id that no document declares, and one of a part that the export did not give, are unknown ids (LOAD001);
// - a failed export and an unavailable importer fail the reference with their own text, never as an unknown id;
// - a document with a hard reference to such a part is not Ready before the part is, streamed as it comes and in order;
// - Finalize takes a pending part for one that exists; when the labels come without it, the document is loaded again without.
// Dev builds only; every wait bounded.
#include "BuildConfig.h"

#if FRT_WITH_DEV_TOOLS
#include <gtest/gtest.h>

#include <chrono>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <thread>
#include <vector>

#include "Assets/Manager/ManagerTestTypes.h"
#include "Assets/Registry/ToolRecordTestSupport.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Assets/Runtime/BoundedWaits.h"
#include "Assets/Runtime/FakeCatalog.h"
#include "Log/LogCapture.h"
#include "Reflect/ScopedTestTypes.h"
#include "TestCommon.h"
#include "TestProcess.h"

#include "Assets/AssetRegistry.h"
#include "Assets/Catalog/RegistryCatalog.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/Manager/AssetManager.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Pipeline/PendingLabels.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Runtime/CpuDataPool.h"
#include "Assets/Runtime/SlotApi.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Types/DataAssetType.h"
#include "Assets/Types/RawType.h"
#include "Reflect/ReflectMacros.h"
#include "Graphics/Render/Material.h"
#include "Jobs/WorkerPool.h"
#include "Platform/IoBackend.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::tool_records;


namespace unlabelledtest
{
// What a part of the ship is, and a document whose hard reference takes one: nothing is wrong with it before the labels are
// there nor after.
struct RawTarget_D
{};


struct Winch_D
{
	int32 Force = 1;
	assets::TAssetRef<RawTarget_D> Part;
};
}


FRT_DECLARE_TYPE(unlabelledtest::RawTarget_D, "frt.Raw");
FRT_DECLARE_TYPE(unlabelledtest::Winch_D, "UnlabelledTest.Winch");

FRT_REFLECT_STRUCT(unlabelledtest::Winch_D, meta::DataAsset)
	FRT_FIELD(Force)
	FRT_FIELD(Part)
FRT_REFLECT_END()


namespace
{
constexpr FStringView kShipPath = "/Project/Флот/Корабель.rtool";
constexpr FStringView kShipRelative = "Флот/Корабель.rtool";
constexpr FStringView kShipGuid = "7c0d3b52a1e84f6f9b7e64c1d20a58f3";
constexpr FStringView kShipText = "label hull\nlabel mast\n";

SAssetId64 PartId (FStringView Name)
{
	return MakeAssetId64(SAssetId { *SGuid::Parse(kShipGuid), MakeSubId(FString::Format("part:{}", Name)) });
}

// A reference to the ship's part as a saved document writes it: by id, its path a hint.
FString PartRef (FStringView Name)
{
	return FString::Format("{{ $asset: {}, sub: \"part:{}\", path: {} }}", kShipGuid, Name, kShipPath);
}

uint32 CountLines (const test::CLogCapture& Capture, FStringView Needle)
{
	uint32 count = 0u;
	for (const test::CLogCapture::SEntry& entry : Capture.GetEntries())
	{
		count += entry.Line.Contains(Needle) ? 1u : 0u;
	}
	return count;
}


// The arena of the types' defaults, older than they are.
class PrimaryMemory_T
{
public:
	PrimaryMemory_T () { Pool.MakeThisPrimaryInstance(); }

private:
	memory::CMemoryPool Pool { 64ull * 1024ull * 1024ull };
};


class UnlabelledReference_T : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
		ASSERT_TRUE(Records.IsRegistered());
		ASSERT_TRUE(Types.IsRegistered());
		ASSERT_TRUE(Winch.IsRegistered());
		ToolRecordsState().bMainBuild.store(true);
		ToolRecordsState().bPartBuilds.store(true);
		const ::testing::TestInfo* test = ::testing::UnitTest::GetInstance()->current_test_info();
		Tree = std::make_unique<test::rules::CRulesTree>(FString::Format("Частини 部件 {}", test->line()).View());
		Tree->WriteEngineRules("FormatVersion: 1\n");
		Tree->WriteProjectRules("FormatVersion: 1\n");
		WriteShip(kShipText);
		Tree->WriteProjectContent(
			FString::Format("{}.meta", kShipRelative).View(),
			FString::Format("FormatVersion: 1\nGuid: {}\n", kShipGuid).View());
		// Who names the parts: by id, in soft references.
		Tree->WriteProjectContent(
			"Weapons/Crew.frt",
			FString::Format(
				"$type: ManagerTest.Weapon\nIcon: {}\nMesh: {}\nManual: {}\n", PartRef("hull"), PartRef("mast"),
				PartRef("ghost")).View());
		Pool =
			std::make_unique<jobs::CWorkerPool>(jobs::SWorkerPoolDesc { .ThreadCount = 4u, .Name = "FRT Unlabelled" });
	}

	virtual void TearDown () override
	{
		// The order in which the asset stage shuts down: the pool is drained while the manager is there, which has each decode
		// that ended after its load let go of what it made.
		ToolRecordsState().bHoldTranslate.store(false);
		Labels.reset();
		if (Service)
		{
			Service->Quiesce();
		}
		if (Registry)
		{
			Registry->Quiesce();
		}
		if (Dispatcher)
		{
			Dispatcher->DrainForBarrier();
		}
		if (Pool)
		{
			Pool->CancelAllAndDrain();
		}
		if (Manager)
		{
			(void)test::CStreamableTestAccess::Engine(*Manager).UnloadAll();
			(void)Dispatcher->DrainCompletions([] (SIoGroupResult&) {});
			SetDataTypesPool(nullptr);
			Manager.reset();
		}
		Service.reset();
		Catalog.reset();
		Dispatcher.reset();
		Source.reset();
		if (Table)
		{
			(void)Table->ShutDown();
			Table.reset();
		}
		if (Registry)
		{
			Registry->ShutDown();
			Registry.reset();
		}
		Pool.reset();
		Ddc.Close();
		Tree.reset();
	}

	void WriteShip (FStringView Text) { Tree->WriteProjectContent(kShipRelative, Text); }

	void Start (bool bDeterministic = false)
	{
		ASSERT_TRUE(Ddc.Open(Tree->Tree.Root / FStringView("Кеш DDC 缓存").ToPath()));
		SAssetRegistryDesc registry;
		registry.Mounts = std::make_shared<const CMountTable>(Tree->Resolve());
		registry.Pool = Pool.get();
		Registry = std::make_unique<CAssetRegistry>(std::move(registry));
		Registry->Start();
		ASSERT_TRUE(Registry->WaitForInitialScan(60.0));
		Table.emplace(4096u);
		Table->StartUp();
		Backend = platform::CreateBlockingIoBackend();
		Source = std::make_unique<CDdcChunkSource>(Ddc.GetRoot());
		Dispatcher = std::make_unique<CIoDispatcher>(*Backend, *Source, *Pool, &Heap);
		Catalog = std::make_unique<CRegistryCatalog>(*Registry);
		SBuildServiceDesc service;
		service.Ddc = &Ddc;
		service.Registry = Registry.get();
		service.Pool = Pool.get();
		service.ChunkSource = Source.get();
		service.Dispatcher = Dispatcher.get();
		service.Heap = &Heap;
		Service = CreateBuildService(service);
		ASSERT_NE(Service, nullptr);
		Labels = std::make_unique<CPendingLabels>(*Registry, *Service);
		SStreamableDesc desc;
		desc.Catalog = Catalog.get();
		desc.Dispatcher = Dispatcher.get();
		desc.BuildProvider = Service.get();
		desc.WorkerPool = Pool.get();
		desc.Heap = &Heap;
		Manager = std::make_unique<CStreamableManager>(desc);
		test::CStreamableTestAccess::Engine(*Manager).SetDeterministic(bDeterministic);
		SetDataTypesPool(&GetCpuDataPool(*Manager));
	}

	// Holds the ship's export until the case clears it.
	void StartWithExportHeld ()
	{
		ToolRecordsState().bHoldTranslate.store(true);
		Start();
		ASSERT_TRUE(IsShipPending());
	}

	void PumpFrame () { test::CStreamableTestAccess::Engine(*Manager).Pump(SPumpParams { ++Frame, 1000.0 }); }

	template <typename TDone>
	[[nodiscard]] bool RunUntil (TDone&& Done)
	{
		return test::WaitUntil([&]
		{
			PumpFrame();
			return Done();
		}, std::chrono::seconds(60));
	}

	// The ship's export has read its source and is held: nothing gives the labels until the case lets it go.
	[[nodiscard]] bool RunUntilExportHeld ()
	{
		return RunUntil([] { return ToolRecordsState().TranslatesHeld.load() != 0u; });
	}

	[[nodiscard]] bool IsShipPending () const
	{
		SAssetData ship;
		const std::optional<SRecordId> record = Registry->Live().FindByPath(kShipPath);
		return record && Registry->Live().GetRecord(*record, ship)
			&& HasAnyFlags(ship.Flags, ERecordFlags::LabelsPending);
	}

	[[nodiscard]] CStreamableHandle Request (SAssetId64 Id)
	{
		return Manager->Request(std::span<const SAssetId64>(&Id, 1u), ELoadPriority::Normal);
	}

	[[nodiscard]] SAssetId64 IdAt (FStringView Path) const
	{
		const std::optional<SAssetId64> id = Catalog->ResolvePath(Path);
		EXPECT_TRUE(id.has_value()) << FString(Path).CStr();
		return id.value_or(SAssetId64 {});
	}

	[[nodiscard]] bool IsReady (SAssetId64 Id) const
	{
		const HAsset slot = Table->Find(Id);
		return Table->IsLive(slot) && Table->GetState(slot) == EAssetState::Ready;
	}

	CScopedToolRecords Records;
	PrimaryMemory_T Memory;
	test::manager::CManagerTestTypes Types;
	test::CScopedTestTypes Winch { { test::TypeDescOf<unlabelledtest::Winch_D>() }, "Core-Test.UnlabelledTypes" };
	std::unique_ptr<test::rules::CRulesTree> Tree;
	std::unique_ptr<jobs::CWorkerPool> Pool;
	std::unique_ptr<CAssetRegistry> Registry;
	CDerivedDataCache Ddc;
	CAssetHeap Heap;
	std::optional<CSlotTable> Table;
	std::unique_ptr<platform::IIoBackend> Backend;
	std::unique_ptr<CDdcChunkSource> Source;
	std::unique_ptr<CIoDispatcher> Dispatcher;
	std::unique_ptr<CRegistryCatalog> Catalog;
	std::unique_ptr<CBuildService> Service;
	std::unique_ptr<CPendingLabels> Labels;
	std::unique_ptr<CStreamableManager> Manager;
	uint64 Frame = 0u;
};


// Whether the manager streams in order (CEngineAccess::SetDeterministic).
class UnlabelledReferenceWait_T : public UnlabelledReference_T, public ::testing::WithParamInterface<bool>
{};
}


INSTANTIATE_TEST_SUITE_P(
	Streaming,
	UnlabelledReferenceWait_T,
	::testing::Bool(),
	[] (const ::testing::TestParamInfo<bool>& Info) { return Info.param ? "InOrder" : "AsItComes"; });


TEST_F(UnlabelledReference_T, APartOfAPendingShipWaitsForTheLabelsThenLoads)
{
	StartWithExportHeld();
	const UnlabelledAsset_D ship = Catalog->FindUnlabelledAsset(PartId("hull"), {});
	EXPECT_EQ(ship.Id, IdAt(kShipPath));
	EXPECT_TRUE(ship.bPending);

	test::CLogCapture capture;
	const CStreamableHandle hull = Request(PartId("hull"));
	const CStreamableHandle mast = Request(PartId("mast"));
	ASSERT_TRUE(RunUntilExportHeld()) << "the request asks for the export that has the labels";
	for (uint32 i = 0u; i < 5u; ++i)
	{
		PumpFrame();
	}
	EXPECT_FALSE(hull.IsComplete());
	EXPECT_FALSE(mast.IsComplete());
	EXPECT_FALSE(Manager->IsIdle());
	EXPECT_EQ(CountLines(capture, "LOAD001"), 0u);

	ToolRecordsState().bHoldTranslate.store(false);
	ASSERT_TRUE(RunUntil([&] { return hull.IsComplete() && mast.IsComplete(); }));
	EXPECT_FALSE(hull.HasFailures());
	EXPECT_FALSE(mast.HasFailures());
	EXPECT_TRUE(IsReady(PartId("hull")));
	EXPECT_TRUE(IsReady(PartId("mast")));
	EXPECT_EQ(CountLines(capture, "LOAD001"), 0u);
	EXPECT_EQ(ToolRecordsState().Translates.load(), 1u);
}

// Nothing holds the export here: the wait itself has to bring it to its end, the re-analysis and the part's own build with it.
TEST_P(UnlabelledReferenceWait_T, ABlockingLoadOfAPartOfAPendingShipEndsReady)
{
	Start(GetParam());
	ASSERT_TRUE(IsShipPending());
	const HAsset hull = test::LoadNowWithin(*Manager, PartId("hull"), 30.0);
	EXPECT_TRUE(assets::detail::IsReady(hull));
	EXPECT_FALSE(IsShipPending());
}

TEST_F(UnlabelledReference_T, ABlockingLoadByPathOfAPartOfAPendingShipEndsReady)
{
	Start();
	ASSERT_TRUE(IsShipPending());
	CAssetManager assets(SAssetManagerDesc { .Catalog = Catalog.get(), .Streamable = Manager.get() });
	const HAsset mast = assets.LoadNowSlot(FString::Format("{}#part:mast", kShipPath).View());
	EXPECT_TRUE(assets::detail::IsReady(mast));
}

// The export is over and the registry reads its labels on a thread of its own: neither the build provider nor the catalog has
// anything to do that the wait could see, and the wait does not take that for a load that cannot end.
TEST(UnlabelledReferenceTest, ABlockingLoadOutlastsTheTimeBetweenTheExportAndItsLabels)
{
	test::CStreamableTestWorld world(test::SStreamableWorldDesc { .bProvider = true });
	const SAssetId64 ship = test::TestId(1u);
	const SAssetId64 hull = test::TestId(2u);
	world.Catalog.SetUnlabelled(hull, UnlabelledAsset_D { ship, true });
	uint32 waitTicks = 0u;
	world.Catalog.OnTick = [&] (EPumpScope Scope)
	{
		if (Scope == EPumpScope::Wait && ++waitTicks == 5u)
		{
			world.Catalog.SetUnlabelled(hull, UnlabelledAsset_D {});
			world.AddAsset(hull, test::STestAssetTypes::BlobIndex, { "hull" });
		}
	};
	CStreamableHandle load = world.Get().Request(std::span<const SAssetId64>(&hull, 1u), ELoadPriority::High);
	const std::jthread registry([&world] (std::stop_token Stop)
	{
		while (!Stop.stop_requested())
		{
			world.Pool.NotifyExternal();
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
	});
	EXPECT_TRUE(load.WaitUntilComplete(10.0));
	const HAsset slot = load.GetSlot();
	ASSERT_TRUE(world.Table.IsLive(slot));
	EXPECT_EQ(world.StateOf(slot), EAssetState::Ready);
	EXPECT_GE(waitTicks, 5u);
}

// The export says what the ship has: a part that a document names and the ship does not have is an unknown id from then on. One
// that no document names is unknown at once, for nothing says which file it could be of.
TEST_F(UnlabelledReference_T, APartThatTheExportDoesNotGiveIsAnUnknownId)
{
	StartWithExportHeld();
	test::CLogCapture capture;
	const CStreamableHandle ghost = Request(PartId("ghost"));
	const CStreamableHandle stray = Request(PartId("nobody names it"));
	ASSERT_TRUE(RunUntilExportHeld());
	EXPECT_FALSE(ghost.IsComplete());
	EXPECT_TRUE(stray.IsComplete());
	EXPECT_EQ(CountLines(capture, "names no asset the catalog holds"), 1u);

	ToolRecordsState().bHoldTranslate.store(false);
	ASSERT_TRUE(RunUntil([&] { return ghost.IsComplete(); }));
	EXPECT_TRUE(ghost.HasFailures());
	EXPECT_EQ(CountLines(capture, "names no asset the catalog holds"), 2u);
	EXPECT_EQ(CountLines(capture, "LOAD001"), 2u);
}

TEST_F(UnlabelledReference_T, AFailedExportFailsTheReferenceWithItsText)
{
	ToolRecordsState().bTranslateFails.store(true);
	Start();
	ASSERT_TRUE(IsShipPending());
	test::CLogCapture capture;
	const HAsset hull = test::LoadNowWithin(*Manager, PartId("hull"), 30.0);
	EXPECT_TRUE(assets::detail::HasFailed(hull));
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u);
	EXPECT_EQ(CountLines(capture, "its labels waited for its Translate step, which failed"), 1u);
	EXPECT_EQ(CountLines(capture, "names no asset"), 0u);
}

TEST_F(UnlabelledReference_T, AnUnavailableImporterFailsTheReferenceWithIMP010)
{
	Records.Tool.SetMissing();
	CExternalTools::Get().SetToolForTest(&Records.Tool);
	Start();
	ASSERT_FALSE(IsShipPending());
	const UnlabelledAsset_D ship = Catalog->FindUnlabelledAsset(PartId("hull"), {});
	EXPECT_EQ(ship.Id, IdAt(kShipPath));
	EXPECT_FALSE(ship.bPending);
	test::CLogCapture capture;
	const HAsset hull = test::LoadNowWithin(*Manager, PartId("hull"), 30.0);
	EXPECT_TRUE(assets::detail::HasFailed(hull));
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u);
	EXPECT_EQ(CountLines(capture, "IMP010"), 1u);
	EXPECT_EQ(CountLines(capture, DescribeToolUnavailable(CExternalTools::Get().GetStatus(ToolName)).View()), 1u);
	EXPECT_EQ(CountLines(capture, "names no asset"), 0u);
	EXPECT_EQ(ToolRecordsState().Translates.load(), 0u);
}

// A bundle lists the assets that are there and says of each other member why it is not among them: Crew's UI names the hull.
TEST_F(UnlabelledReference_T, ABundleSaysOfAPartWithoutItsImporterWhatIsMissing)
{
	Records.Tool.SetMissing();
	CExternalTools::Get().SetToolForTest(&Records.Tool);
	Start();
	CAssetManager assets(SAssetManagerDesc { .Catalog = Catalog.get(), .Streamable = Manager.get() });
	test::CLogCapture capture;
	const CStreamableHandle crew = assets.LoadPrimary(IdAt("/Project/Weapons/Crew.frt"), { "UI" });
	ASSERT_TRUE(RunUntil([&] { return crew.IsComplete(); }));
	EXPECT_FALSE(crew.HasFailures());
	EXPECT_EQ(CountLines(capture, "leaves out"), 1u);
	EXPECT_EQ(CountLines(capture, "is a sub-asset of a file whose labels are not known: "), 1u);
	EXPECT_EQ(CountLines(capture, "IMP010"), 1u);
	EXPECT_EQ(CountLines(capture, "names no asset"), 0u);
	EXPECT_EQ(CountLines(capture, "waits for"), 0u);
}

TEST_F(UnlabelledReference_T, ABundleSaysOfAPartWhoseExportFailedWhy)
{
	ToolRecordsState().bTranslateFails.store(true);
	Start();
	CAssetManager assets(SAssetManagerDesc { .Catalog = Catalog.get(), .Streamable = Manager.get() });
	const HAsset hull = test::LoadNowWithin(*Manager, PartId("hull"), 30.0);
	ASSERT_TRUE(assets::detail::HasFailed(hull));
	test::CLogCapture capture;
	const CStreamableHandle crew = assets.LoadPrimary(IdAt("/Project/Weapons/Crew.frt"), { "UI" });
	ASSERT_TRUE(RunUntil([&] { return crew.IsComplete(); }));
	EXPECT_EQ(CountLines(capture, "leaves out"), 1u);
	EXPECT_EQ(CountLines(capture, "is a sub-asset of a file whose labels are not known: "), 1u);
	EXPECT_EQ(CountLines(capture, "its labels waited for its Translate step, which failed"), 1u);
	EXPECT_EQ(CountLines(capture, "waits for"), 0u);
}

// Each thing about a member is said once: that it waits, and, when the labels came without it, that it is no asset.
TEST_F(UnlabelledReference_T, ABundleSaysThatAPartWaitsAndThenThatTheShipHasNone)
{
	Tree->WriteProjectContent(
		"Weapons/Ghost.frt", FString::Format("$type: ManagerTest.Weapon\nIcon: {}\n", PartRef("ghost")).View());
	StartWithExportHeld();
	CAssetManager assets(SAssetManagerDesc { .Catalog = Catalog.get(), .Streamable = Manager.get() });
	test::CLogCapture capture;
	const CStreamableHandle ghost = assets.LoadPrimary(IdAt("/Project/Weapons/Ghost.frt"), { "UI" });
	const CStreamableHandle crew = assets.LoadPrimary(IdAt("/Project/Weapons/Crew.frt"), { "UI" });
	ASSERT_TRUE(RunUntil([&] { return ghost.IsComplete() && crew.IsComplete(); }));
	EXPECT_EQ(CountLines(capture, "waits for its file's labels"), 2u);
	EXPECT_EQ(CountLines(capture, "names no asset"), 0u);

	const CStreamableHandle hull = Request(PartId("hull"));
	ToolRecordsState().bHoldTranslate.store(false);
	ASSERT_TRUE(RunUntil([&] { return hull.IsComplete() && !IsShipPending() && Manager->IsIdle(); }));
	EXPECT_EQ(crew.GetNum(), 2u) << "the hull joined";
	EXPECT_EQ(ghost.GetNum(), 1u);
	EXPECT_EQ(CountLines(capture, "waits for its file's labels"), 2u);
	EXPECT_EQ(CountLines(capture, "names no asset"), 1u);
}

// The ship got a new part while it keeps the labels of its earlier export: the wait asks for the ship as a whole, whose build
// needs the new export.
TEST_F(UnlabelledReference_T, ANewPartOfAShipThatKeepsItsEarlierLabelsIsWaitedFor)
{
	Tree->WriteProjectContent(
		"Weapons/Diver.frt", FString::Format("$type: ManagerTest.Weapon\nIcon: {}\n", PartRef("keel")).View());
	Start();
	const HAsset hull = test::LoadNowWithin(*Manager, PartId("hull"), 30.0);
	ASSERT_TRUE(assets::detail::IsReady(hull));
	WriteShip("label hull\nlabel mast\nlabel keel\n");
	ASSERT_TRUE(Registry->ScanPathsSynchronous(std::vector<FString> { FString(kShipPath) }, 60.0));
	ASSERT_TRUE(RunUntil([&] { return Registry->IsIdle(); }));
	ASSERT_TRUE(IsShipPending());
	ASSERT_TRUE(Catalog->FindUnlabelledAsset(PartId("keel"), {}).bPending);
	test::CLogCapture capture;
	const HAsset keel = test::LoadNowWithin(*Manager, PartId("keel"), 30.0);
	EXPECT_TRUE(assets::detail::IsReady(keel));
	EXPECT_EQ(CountLines(capture, "LOAD001"), 0u);
}

// The wait for a new part asks for the ship's own build. Where the importer names none, nothing says that labels are coming, so
// the part fails at once. The export brings it all the same, for who asks after that.
TEST_F(UnlabelledReference_T, ANewPartOfAShipWithoutABuildFailsUntilItsLabelsAreThere)
{
	ToolRecordsState().bMainBuild.store(false);
	Tree->WriteProjectContent(
		"Weapons/Diver.frt", FString::Format("$type: ManagerTest.Weapon\nIcon: {}\n", PartRef("keel")).View());
	Start();
	ASSERT_TRUE(assets::detail::IsReady(test::LoadNowWithin(*Manager, PartId("hull"), 30.0)));
	WriteShip("label hull\nlabel mast\nlabel keel\n");
	ASSERT_TRUE(Registry->ScanPathsSynchronous(std::vector<FString> { FString(kShipPath) }, 60.0));
	ASSERT_TRUE(RunUntil([&] { return Registry->IsIdle(); }));
	ASSERT_TRUE(IsShipPending());
	test::CLogCapture capture;
	{
		const CStreamableHandle keel = Request(PartId("keel"));
		ASSERT_TRUE(RunUntil([&] { return keel.IsComplete(); }));
		EXPECT_TRUE(keel.HasFailures());
		EXPECT_EQ(CountLines(capture, "LOAD001"), 1u);
		EXPECT_EQ(CountLines(capture, "names a sub-asset of a file whose labels are not known: "), 1u);
	}
	ASSERT_TRUE(RunUntil([&]
	{
		Labels->Tick();
		return !IsShipPending() && Manager->IsIdle();
	}));
	EXPECT_TRUE(assets::detail::IsReady(test::LoadNowWithin(*Manager, PartId("keel"), 30.0)));
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u);
}

// A hard reference to a part: its document waits before it is built, then walks its closure again and has the part in it, so
// that whoever waited for the document finds both.
TEST_P(UnlabelledReferenceWait_T, ADocumentWithAHardReferenceToAPendingPartIsReadyAfterThePart)
{
	Tree->WriteProjectContent(
		"Weapons/Oar.frt",
		FString::Format("$type: ManagerTest.Weapon\nDamage: 7\nFrame: {}\n", PartRef("hull")).View());
	Start(GetParam());
	ASSERT_TRUE(IsShipPending());
	const HAsset oar = test::LoadNowWithin(*Manager, IdAt("/Project/Weapons/Oar.frt"), 30.0);
	EXPECT_TRUE(assets::detail::IsReady(oar));
	EXPECT_FALSE(IsShipPending());
	EXPECT_TRUE(IsReady(PartId("hull"))) << "in the closure that the wait loaded";
}

// The same with a part of the type that the field takes: the document has no problem before nor after, so only what its
// reference leads to tells the loader to walk its closure again.
TEST_P(UnlabelledReferenceWait_T, ADocumentWithoutAnyProblemIsReadyAfterThePendingPartToo)
{
	Tree->WriteProjectContent(
		"Winch.frt", FString::Format("$type: UnlabelledTest.Winch\nForce: 7\nPart: {}\n", PartRef("hull")).View());
	Start(GetParam());
	ASSERT_TRUE(IsShipPending());
	const HAsset winch = test::LoadNowWithin(*Manager, IdAt("/Project/Winch.frt"), 30.0);
	EXPECT_TRUE(assets::detail::IsReady(winch));
	EXPECT_FALSE(IsShipPending());
	EXPECT_TRUE(IsReady(PartId("hull"))) << "in the closure that the wait loaded";
	SAssetData data;
	ASSERT_TRUE(Registry->Live().GetRecord(*Registry->Live().FindByPath("/Project/Winch.frt"), data));
	EXPECT_FALSE(HasAnyFlags(data.Flags, ERecordFlags::HasProblems));
}

TEST_F(UnlabelledReference_T, ADocumentWithAHardReferenceIsBuiltOnceTheExportFailed)
{
	ToolRecordsState().bTranslateFails.store(true);
	Tree->WriteProjectContent(
		"Weapons/Oar.frt",
		FString::Format("$type: ManagerTest.Weapon\nDamage: 7\nFrame: {}\n", PartRef("hull")).View());
	Start();
	const HAsset oar = test::LoadNowWithin(*Manager, IdAt("/Project/Weapons/Oar.frt"), 30.0);
	EXPECT_TRUE(assets::detail::IsReady(oar));
	EXPECT_TRUE(IsShipPending());
}

// The base colour of each material is a part of the ship, one that the export gives and one that it does not. Until the labels
// are there both count as textures; afterwards the second material is loaded again and has none.
TEST_F(UnlabelledReference_T, FinalizeTakesAPendingPartForOneThatExists)
{
	Tree->WriteProjectContent(
		"Materials/Hull.frt",
		FString::Format("$type: frt.Material\n$version: 4\nalbedo: {{ texture: {} }}\n", PartRef("hull")).View());
	Tree->WriteProjectContent(
		"Materials/Ghost.frt",
		FString::Format("$type: frt.Material\n$version: 4\nalbedo: {{ texture: {} }}\n", PartRef("ghost")).View());
	StartWithExportHeld();
	const CStreamableHandle hull = Request(IdAt("/Project/Materials/Hull.frt"));
	const CStreamableHandle ghost = Request(IdAt("/Project/Materials/Ghost.frt"));
	ASSERT_TRUE(RunUntil([&] { return hull.IsComplete() && ghost.IsComplete(); }));
	const auto hasTexture = [] (const CStreamableHandle& Handle)
	{
		const auto* const material =
			static_cast<const graphics::SMaterial*>(assets::detail::GetPayload(Handle.GetSlot(0u)));
		return material->Flags.HasFlag(graphics::EMaterialFlags::UseBaseColorTexture);
	};
	EXPECT_TRUE(hasTexture(hull));
	EXPECT_TRUE(hasTexture(ghost));
	EXPECT_EQ(ToolRecordsState().Translates.load(), 0u) << "a soft reference asks for no export";

	const uint32 version = Table->GetContentVersion(hull.GetSlot(0u));
	const CStreamableHandle part = Request(PartId("ghost"));
	ASSERT_TRUE(RunUntilExportHeld());
	ToolRecordsState().bHoldTranslate.store(false);
	ASSERT_TRUE(RunUntil([&] { return part.IsComplete() && !IsShipPending() && Manager->IsIdle(); }));
	EXPECT_TRUE(hasTexture(hull));
	EXPECT_EQ(Table->GetContentVersion(hull.GetSlot(0u)), version) << "the same payload: nothing was swapped";
	EXPECT_FALSE(hasTexture(ghost));
}
#endif
