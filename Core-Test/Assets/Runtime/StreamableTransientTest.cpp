// Transients and handle payloads in the streamable manager (Assets/Runtime/StreamableManager.h; AssetManager-Design §8.5,
// §8.7, §8.11, §8.14; M9a decisions 2 and 34; piece S0c) over the fake catalog, the fake I/O backend and the test asset
// types (FakeCatalog.h, TestAssetTypes.h). Invariants:
// - ETransientPublish::Now: RegisterTransient decodes and finalizes on the calling thread, so its handle is complete when
//   the call returns - Ready, with no I/O, no Pump and no wait - and each import (STransientImport) is a hard dependency
//   pinned with a private ref while the transient lives, answered to its Finalize by its authored id (ResolveId, FindSlot)
//   even when no id lookup finds it (another transient), and released when the transient unloads.
// - Now does not wait for an import that still loads (its type judges what FindSlot answers); Pump waits for it, like a
//   read load's owner, and its request walks each import's closure when it registers, as a request's walk does - an
//   import admission held starts - so a wait on its handle finalizes the imports' dependencies too. An import whose slot Failed reaches the type, which decides (the test model keeps it); a Now
//   transient whose Decode or Finalize fails publishes its Failed placeholder with one LOAD001 line, as a read load fails.
// - Two identical registrations are two slots sharing one Id64, which no id lookup finds (no deduplication).
// - A Now registration inside Finalize asserts (§8.11's nested rule; in a child process the parent waits for with a
//   deadline, so a missing assert fails the test instead of hanging the suite).
// - A registration inside an SNoTransientScope (M9b decisions 25, 34) asserts in dev builds, naming the innermost scope
//   still open (a child process, as above); once every scope closed, registrations work again; in Release a scope is
//   an empty object and changes nothing.
// - A transient whose last ref goes is freed at the next Pump, Ready or Failed, never Cached and never found again, its
//   imports with it;
//   a world dropped and built again leaves the same resident counts (slots per state, CPU charged and resident bytes).
// - Decision 2's revive rule: a Cached owner whose payload names a dependency's slot (FindSlot) that its dependency's pool
//   evicted loads again in its own slot when it is asked for - not Ready until its Finalize named the new slot,
//   ContentVersion + 1, Reloaded - while a control whose payload names no slot revives in place with no Finalize. The old
//   payload outlives the request's walk and its nested wait: unloaded in the next full Pump's step 7, as a swap's old
//   payload, so a raw pointer from Get() taken before stays valid until then (§8.3). An owner whose asset changed while it
//   was Cached loads again with the dependencies its record lists now, and its change is read by that load. A reload given
//   up before it published lists the slot Unloaded when it is freed. A module barrier unloads a retired payload at its
//   Discard step, before the image goes.
// Every wait is bounded (M7 decisions 39, 40; M9a decision 57): PumpUntil with the tests' 10 s, WaitUntilComplete(10 s),
// or a child process the parent kills after 10 s.
#include <gtest/gtest.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <span>
#include <vector>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Runtime/FakeCatalog.h"
#include "Assets/Runtime/TestAssetTypes.h"
#include "Log/LogCapture.h"

#include "Assets/AssetId.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Runtime/CpuDataPool.h"
#include "Assets/Runtime/SlotApi.h"
#include "Assets/Runtime/StreamableManager.h"
#include "BuildConfig.h"
#include "Platform/ModuleRelease.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"

using namespace frt;
using namespace frt::assets;
using test::CFakeIoBackend;
using test::CStreamableTestWorld;
using test::SStreamableWorldDesc;
using test::TestGuid;
using test::TestId;


namespace
{
uint32 CountLines (const test::CLogCapture& Capture, FStringView Needle)
{
	uint32 count = 0u;
	for (const test::CLogCapture::SEntry& entry : Capture.GetEntries())
	{
		count += entry.Line.Contains(Needle) ? 1u : 0u;
	}
	return count;
}

uint32 CountChanges (std::span<const SStreamableChange> Changes, EAssetChange Change)
{
	uint32 count = 0u;
	for (const SStreamableChange& entry : Changes)
	{
		count += entry.Change == Change ? 1u : 0u;
	}
	return count;
}

bool WaitFor (CStreamableTestWorld& World, TFunctionRef<bool ()> Done)
{
	return World.Get().PumpUntil(Done, 10.0);
}

// A transient of the test types over Text's bytes (one chunk), Now unless Publish says otherwise.
CStreamableHandle Register (CStreamableTestWorld& World, uint64 Params, EAssetTypeIndex AssetType, FStringView Text,
	std::span<const STransientImport> Imports = {}, ETransientPublish Publish = ETransientPublish::Now)
{
	SAssetHeapBlock bytes = World.Heap.Allocate(Text.Len(), 16u, SAssetHeapTag { EAssetHeapClass::Test, 0u, 0u });
	std::memcpy(bytes.GetData(), Text.GetData(), Text.Len());
	return World.Engine().RegisterTransient(SDerivedIdentity { "Test.Transient", Params }, AssetType, reflect::InvalidTypeId,
		std::span<const SAssetHeapBlock>(&bytes, 1u), Imports, Publish);
}

// The test model's text naming each of Guids in a "hard" line: its Finalize resolves each through ResolveId and FindSlot.
FString ModelText (FStringView Head, std::initializer_list<SGuid> Guids)
{
	FString text(Head);
	for (const SGuid& guid : Guids)
	{
		text += FString::Format(" hard {}", guid.ToString());
	}
	return text;
}

const test::STestModel& ModelOf (HAsset Slot)
{
	return *static_cast<const test::STestModel*>(assets::detail::GetPayload(Slot));
}
}


// ---------------- ETransientPublish::Now and imports ----------------

// A Now transient is Ready when RegisterTransient returns - decoded and finalized there, no I/O, ContentVersion 1, its
// request complete - and a transient model importing it and a catalog material holds each with a private ref; its Finalize
// was answered both slots by their authored ids, the transient mesh's though no id lookup finds it. The caller's mesh
// handle goes and the model's ref keeps the mesh; the model goes and the next Pump frees it - never Cached - and the
// transient mesh with it, while the still-held material only loses the model's ref.
TEST(StreamableTransient, ANowTransientIsReadyOnReturnAndHoldsItsImportsWithPrivateRefsUntilItUnloads)
{
	CStreamableTestWorld world;
	const SAssetId64 material = TestId(1u);
	world.AddAsset(material, test::STestAssetTypes::BlobIndex, { "material" });
	world.Handles.push_back(world.Get().Request(std::span<const SAssetId64>(&material, 1u)));
	ASSERT_TRUE(world.Handles.back().WaitUntilComplete(10.0));
	const HAsset materialSlot = world.Handles.back().GetSlot();
	world.Pump();   // the material's Published change delivered
	world.Types.ResetCounters();
	const uint64 issued = world.Fake.GetIssuedGroupCount();

	CStreamableHandle mesh = Register(world, 1u, test::STestAssetTypes::BlobIndex, "mesh bytes");
	EXPECT_TRUE(mesh.IsComplete()) << "Ready on return: no Pump, no wait";
	EXPECT_FALSE(mesh.HasFailures());
	const HAsset meshSlot = mesh.GetSlot();
	ASSERT_TRUE(meshSlot.IsValid());
	EXPECT_EQ(world.StateOf(meshSlot), EAssetState::Ready);
	EXPECT_EQ(world.TextOf(meshSlot), "mesh bytes");
	EXPECT_EQ(assets::detail::GetContentVersion(meshSlot), 1u);
	EXPECT_EQ(world.Types.Blob.Decodes, 1u);
	EXPECT_EQ(world.Types.Blob.Finalizes, 1u);
	EXPECT_EQ(world.CountOf(meshSlot, ESlotCount::InFlight), 0u) << "its complete request dropped its pin";

	const SAssetId meshAuthored = world.Table.GetAssetId(meshSlot);
	const STransientImport imports[] = { { meshAuthored, meshSlot }, { SAssetId { TestGuid(1u), 0u }, materialSlot } };
	CStreamableHandle model = Register(world, 2u, test::STestAssetTypes::ModelIndex, ModelText("model", { meshAuthored.Guid, TestGuid(1u) }), imports);
	ASSERT_TRUE(model.IsComplete());
	EXPECT_FALSE(model.HasFailures());
	const HAsset modelSlot = model.GetSlot();
	EXPECT_EQ(world.StateOf(modelSlot), EAssetState::Ready);
	EXPECT_EQ(ModelOf(modelSlot).Deps, (std::vector<HAsset> { meshSlot, materialSlot }))
		<< "FindSlot answered each import by its authored id: the transient mesh too, which no id lookup finds";
	EXPECT_TRUE(ModelOf(modelSlot).bDepsSettled);
	EXPECT_EQ(world.CountOf(meshSlot, ESlotCount::Private), 1u) << "the model's import, pinned";
	EXPECT_EQ(world.CountOf(materialSlot, ESlotCount::Private), 1u);
	EXPECT_EQ(world.Fake.GetIssuedGroupCount(), issued) << "no I/O";

	mesh.Release();
	world.Pump();
	EXPECT_EQ(world.StateOf(meshSlot), EAssetState::Ready) << "the model's private ref keeps the mesh";
	EXPECT_EQ(CountChanges(world.Get().GetChanges(), EAssetChange::Published), 2u);

	model.Release();
	world.Pump();
	EXPECT_FALSE(world.Table.IsLive(modelSlot)) << "freed at the next Pump, never Cached";
	EXPECT_FALSE(world.Table.IsLive(meshSlot)) << "its import's private ref went with it: the transient mesh is freed in the same Pump";
	EXPECT_EQ(world.StateOf(materialSlot), EAssetState::Ready);
	EXPECT_EQ(world.CountOf(materialSlot, ESlotCount::Private), 0u);
	EXPECT_EQ(world.Get().GetStats().SoftCacheCount, 0u);
	EXPECT_EQ(CountChanges(world.Get().GetChanges(), EAssetChange::Unloaded), 2u);
	EXPECT_EQ(world.Types.Model.Destroyed, 1u);
	EXPECT_EQ(world.Types.Blob.Destroyed, 1u) << "the mesh's payload; the material's stays";
}

// Now finalizes past an import that still loads - its type judges what FindSlot answers (the test model names the slot) -
// so it is Ready on return. A Pump transient with such an import waits in WaitingDeps until the import settled, like a
// read load's owner: a wait on its handle finalizes the import too (its request pins its imports' closure), and the
// transient holds its import from the start, so a ref taken on it while it loads keeps the import loading once the
// transient's request and the import's own handle went (as a walked owner holds its dependencies, §8.7).
TEST(StreamableTransient, ANowTransientNamesALoadingImportWhileAPumpOneHoldsItAndWaitsForIt)
{
	CStreamableTestWorld world(SStreamableWorldDesc { .Mode = CFakeIoBackend::EMode::ManualStep });
	const SAssetId64 slow = TestId(2u);
	const SAssetId64 later = TestId(3u);
	world.AddAsset(slow, test::STestAssetTypes::BlobIndex, { "slow" });
	world.AddAsset(later, test::STestAssetTypes::BlobIndex, { "later" });
	world.Handles.push_back(world.Get().Request(std::span<const SAssetId64>(&slow, 1u)));
	const HAsset slowSlot = world.Handles.back().GetSlot();
	ASSERT_TRUE(WaitFor(world, [&] { return world.Fake.GetPendingGroupCount() >= 1u; }));
	ASSERT_EQ(world.StateOf(slowSlot), EAssetState::Reading);
	const STransientImport imports[] = { { SAssetId { TestGuid(2u), 0u }, slowSlot } };
	const FString text = ModelText("model", { TestGuid(2u) });

	{
		CStreamableHandle now = Register(world, 1u, test::STestAssetTypes::ModelIndex, text, imports, ETransientPublish::Now);
		EXPECT_TRUE(now.IsComplete());
		EXPECT_EQ(world.StateOf(now.GetSlot()), EAssetState::Ready);
		EXPECT_EQ(ModelOf(now.GetSlot()).Deps, std::vector<HAsset>({ slowSlot })) << "its Finalize was answered the loading import's slot";
		EXPECT_EQ(world.StateOf(slowSlot), EAssetState::Reading) << "and nothing waited for it";
	}
	world.Pump();   // the Now transient goes, and its private ref on the import with it

	CStreamableHandle pumped = Register(world, 2u, test::STestAssetTypes::ModelIndex, text, imports, ETransientPublish::Pump);
	EXPECT_FALSE(pumped.IsComplete());
	const HAsset pumpedSlot = pumped.GetSlot();
	ASSERT_TRUE(WaitFor(world, [&] { return world.StateOf(pumpedSlot) == EAssetState::WaitingDeps; })) << "decoded, waiting for its import";
	world.Fake.CompleteAll();
	ASSERT_TRUE(pumped.WaitUntilComplete(10.0)) << "the wait finalized its import too";
	EXPECT_EQ(world.StateOf(slowSlot), EAssetState::Ready);
	EXPECT_EQ(world.StateOf(pumpedSlot), EAssetState::Ready);
	EXPECT_EQ(ModelOf(pumpedSlot).Deps, std::vector<HAsset>({ slowSlot }));
	world.Handles.push_back(std::move(pumped));

	CStreamableHandle laterHandle = world.Get().Request(std::span<const SAssetId64>(&later, 1u));
	const HAsset laterSlot = laterHandle.GetSlot();
	ASSERT_TRUE(WaitFor(world, [&] { return world.Fake.GetPendingGroupCount() >= 1u; }));
	const STransientImport laterImports[] = { { SAssetId { TestGuid(3u), 0u }, laterSlot } };
	CStreamableHandle held = Register(world, 3u, test::STestAssetTypes::ModelIndex, ModelText("model", { TestGuid(3u) }), laterImports,
		ETransientPublish::Pump);
	const HAsset heldSlot = held.GetSlot();
	ASSERT_TRUE(WaitFor(world, [&] { return world.StateOf(heldSlot) == EAssetState::WaitingDeps; }));
	assets::detail::AddPublicRef(heldSlot);   // a ref taken on it mid-load (a TAssetPtr)
	held.Release();
	laterHandle.Release();
	world.Pump();
	ASSERT_TRUE(world.Table.IsLive(laterSlot)) << "the loading transient holds its import: it keeps loading";
	EXPECT_EQ(world.StateOf(laterSlot), EAssetState::Reading);
	EXPECT_EQ(world.CountOf(laterSlot, ESlotCount::Private), 1u);
	world.Fake.CompleteAll();
	ASSERT_TRUE(WaitFor(world, [&] { return world.StateOf(heldSlot) == EAssetState::Ready; }));
	EXPECT_EQ(ModelOf(heldSlot).Deps, std::vector<HAsset>({ laterSlot }));
	EXPECT_EQ(world.StateOf(laterSlot), EAssetState::Ready);
	assets::detail::ReleasePublicRef(heldSlot);
	world.Pump();
	EXPECT_FALSE(world.Table.IsLive(heldSlot));
	EXPECT_EQ(world.StateOf(laterSlot), EAssetState::Cached) << "a catalog asset: its last ref gone, Cached";
}

// A Now transient whose Decode fails is Failed on return with its Failed placeholder and one LOAD001 line, as a read load
// fails. An owner importing it is answered that Failed slot - only through its import: no id lookup finds a transient - and
// its type decides: the test model keeps it, in Now and in Pump alike (a Failed import is settled, so nothing waits). A
// type that refuses (its Finalize fails) is Failed with one more LOAD001 and drops its import's ref at once. Released, the
// Failed transients go at the next Pump like Ready ones (nothing could find them again), silently.
TEST(StreamableTransient, AnImportWhoseSlotFailedReachesItsTypeWhichDecidesAndANowFailureIsOneLoad001)
{
	CStreamableTestWorld world;
	const uint32 liveBefore = world.Table.GetLiveCount();
	test::CLogCapture capture;
	CStreamableHandle broken = Register(world, 1u, test::STestAssetTypes::BlobIndex, "fail-decode mesh");
	ASSERT_TRUE(broken.IsComplete());
	EXPECT_TRUE(broken.HasFailures());
	const HAsset brokenSlot = broken.GetSlot();
	EXPECT_EQ(world.StateOf(brokenSlot), EAssetState::Failed);
	EXPECT_EQ(world.TextOf(brokenSlot), "Test.Blob:failed");
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u);

	const SAssetId brokenAuthored = world.Table.GetAssetId(brokenSlot);
	const STransientImport imports[] = { { brokenAuthored, brokenSlot } };
	for (const ETransientPublish publish : { ETransientPublish::Now, ETransientPublish::Pump })
	{
		SCOPED_TRACE(publish == ETransientPublish::Now ? "Now" : "Pump");
		CStreamableHandle model = Register(world, 2u + static_cast<uint64>(publish), test::STestAssetTypes::ModelIndex,
			ModelText("model", { brokenAuthored.Guid }), imports, publish);
		ASSERT_TRUE(model.WaitUntilComplete(10.0));
		EXPECT_FALSE(model.HasFailures()) << "the test model finalizes past a Failed import";
		ASSERT_EQ(ModelOf(model.GetSlot()).Deps, std::vector<HAsset>({ brokenSlot }));
		EXPECT_EQ(assets::detail::GetState(ModelOf(model.GetSlot()).Deps[0]), EAssetState::Failed);
		world.Handles.push_back(std::move(model));
	}
	EXPECT_EQ(world.CountOf(brokenSlot, ESlotCount::Private), 2u);

	CStreamableHandle refused = Register(world, 9u, test::STestAssetTypes::ModelIndex, ModelText("fail-finalize", { brokenAuthored.Guid }), imports);
	ASSERT_TRUE(refused.IsComplete());
	EXPECT_TRUE(refused.HasFailures());
	EXPECT_EQ(world.StateOf(refused.GetSlot()), EAssetState::Failed);
	EXPECT_EQ(world.TextOf(refused.GetSlot()), "Test.Model:failed");
	EXPECT_EQ(CountLines(capture, "LOAD001"), 2u);
	EXPECT_EQ(world.CountOf(brokenSlot, ESlotCount::Private), 2u) << "a Failed owner holds none of its imports";

	const HAsset refusedSlot = refused.GetSlot();
	refused.Release();
	broken.Release();
	world.Handles.clear();   // the two models importing it
	world.Pump();
	EXPECT_FALSE(world.Table.IsLive(refusedSlot)) << "a Failed transient goes at its zero refs, as a Ready one does: nothing finds it again";
	EXPECT_FALSE(world.Table.IsLive(brokenSlot)) << "its importers' private refs went with them: freed in the same Pump";
	EXPECT_EQ(world.Table.GetLiveCount(), liveBefore);
	EXPECT_EQ(CountLines(capture, "LOAD001"), 2u) << "going logs nothing";
}

// No deduplication (§8.14; M9b's): two registrations of one identity are two slots sharing its Id64, Now and Pump alike, and
// neither is found by that id.
TEST(StreamableTransient, TwoIdenticalRegistrationsAreTwoSlotsSharingAnId64ThatNoIdLookupFinds)
{
	CStreamableTestWorld world;
	for (const ETransientPublish publish : { ETransientPublish::Now, ETransientPublish::Pump })
	{
		SCOPED_TRACE(publish == ETransientPublish::Now ? "Now" : "Pump");
		CStreamableHandle first = Register(world, 7u, test::STestAssetTypes::BlobIndex, "same", {}, publish);
		CStreamableHandle second = Register(world, 7u, test::STestAssetTypes::BlobIndex, "same", {}, publish);
		ASSERT_TRUE(first.WaitUntilComplete(10.0));
		ASSERT_TRUE(second.WaitUntilComplete(10.0));
		EXPECT_NE(first.GetSlot(), second.GetSlot()) << "one slot per call";
		EXPECT_EQ(first.GetId(), second.GetId()) << "one derived identity";
		EXPECT_EQ(world.Table.GetId64(first.GetSlot()), first.GetId());
		EXPECT_EQ(world.Table.GetId64(second.GetSlot()), first.GetId());
		EXPECT_FALSE(world.Table.Find(first.GetId()).IsValid());
		EXPECT_FALSE(assets::detail::FindResident(first.GetId()).IsValid());
		EXPECT_EQ(world.TextOf(first.GetSlot()), "same");
		EXPECT_EQ(world.TextOf(second.GetSlot()), "same");
		world.Handles.push_back(std::move(first));
		world.Handles.push_back(std::move(second));
	}
}


// ---------------- Released transients and a world's rebuild ----------------

namespace
{
// The slots per state and the CPU bytes charged: the CpuData pool's one figure, every slot's charge (M9b decision 9).
struct SResidentCounts
{
	uint32 Live = 0u;
	uint32 Ready = 0u;
	uint32 Cached = 0u;
	uint64 Charged = 0u;
};

SResidentCounts CountResident (CStreamableTestWorld& World)
{
	const SStreamingStats stats = World.Get().GetStats();
	const CCpuDataPool& cpu = GetCpuDataPool(World.Get());
	return SResidentCounts { World.Table.GetLiveCount(), stats.SlotsPerState[static_cast<uint32>(EAssetState::Ready)],
		stats.SlotsPerState[static_cast<uint32>(EAssetState::Cached)], cpu.GetResidentBytes() };
}

void ExpectCounts (const SResidentCounts& Actual, const SResidentCounts& Expected, const char* What)
{
	EXPECT_EQ(Actual.Live, Expected.Live) << What << ": live slots";
	EXPECT_EQ(Actual.Ready, Expected.Ready) << What << ": Ready slots";
	EXPECT_EQ(Actual.Cached, Expected.Cached) << What << ": Cached slots";
	EXPECT_EQ(Actual.Charged, Expected.Charged) << What << ": CPU bytes charged (CpuData's resident bytes)";
}
}

// What a world's BuildWorld does with FromMesh (M9a decision 34): per model a transient mesh (two of the three alike), then a
// transient model importing it and a catalog material the world holds, the mesh's own handle dropped once the model holds
// it. The world drops its models: the next Pump frees every transient - none Cached, none found by its id again - and the
// counts are what they were before the build; the rebuild registers them again with the same resident counts as before
// the drop (a module reload's rebuild, decision 44).
TEST(StreamableTransient, AWorldDropFreesItsTransientsAtTheNextPumpAndItsRebuildLeavesTheSameResidentCounts)
{
	CStreamableTestWorld world;
	const SAssetId64 material = TestId(1u);
	world.AddAsset(material, test::STestAssetTypes::BlobIndex, { "material" });
	world.Handles.push_back(world.Get().Request(std::span<const SAssetId64>(&material, 1u)));
	ASSERT_TRUE(world.Handles.back().WaitUntilComplete(10.0));
	const HAsset materialSlot = world.Handles.back().GetSlot();
	world.Pump();
	const SResidentCounts empty = CountResident(world);

	std::vector<SAssetId64> ids;
	const auto build = [&]
	{
		std::vector<CStreamableHandle> models;
		for (uint32 i = 0u; i < 3u; ++i)
		{
			CStreamableHandle mesh = Register(world, 10u + i % 2u, test::STestAssetTypes::BlobIndex, i % 2u == 0u ? "sphere" : "cube");
			const SAssetId authored = world.Table.GetAssetId(mesh.GetSlot());
			const STransientImport imports[] = { { authored, mesh.GetSlot() }, { SAssetId { TestGuid(1u), 0u }, materialSlot } };
			models.push_back(Register(world, 20u + i, test::STestAssetTypes::ModelIndex, ModelText("model", { authored.Guid, TestGuid(1u) }), imports));
			EXPECT_TRUE(models.back().IsComplete());
			ids.push_back(mesh.GetId());
			ids.push_back(models.back().GetId());
		}
		return models;
	};

	std::vector<CStreamableHandle> scene = build();
	world.Pump();
	const SResidentCounts built = CountResident(world);
	EXPECT_EQ(built.Live, empty.Live + 6u) << "three meshes, two of them alike, and three models: one slot each";
	EXPECT_GT(built.Charged, empty.Charged);
	EXPECT_EQ(world.CountOf(materialSlot, ESlotCount::Private), 3u);

	scene.clear();   // the world drops
	world.Pump();
	ExpectCounts(CountResident(world), empty, "after the drop");
	EXPECT_EQ(world.Get().GetStats().SoftCacheCount, 0u) << "never Cached";
	EXPECT_EQ(CountChanges(world.Get().GetChanges(), EAssetChange::Unloaded), 6u);
	for (const SAssetId64 id : ids)
	{
		EXPECT_FALSE(assets::detail::FindResident(id).IsValid()) << "never found again";
	}
	EXPECT_EQ(world.CountOf(materialSlot, ESlotCount::Private), 0u);

	scene = build();
	world.Pump();
	ExpectCounts(CountResident(world), built, "after the rebuild");
	for (CStreamableHandle& handle : scene)
	{
		world.Handles.push_back(std::move(handle));
	}
}


// ---------------- §8.11's nested rule ----------------

#if FRT_ASSERTIONS_ENABLED
namespace
{
// The failed assert's exit code (platform::ExitOnCrash) in the child below.
constexpr int32 NowInFinalizeAssertExit = 72;

// "Core-Test --frt-test-child=streamable-now-transient-in-finalize": a's Finalize registers a Now transient, which would
// decode and finalize inside that Finalize. Its assert ends the process with NowInFinalizeAssertExit; 0 means the
// registration returned, 1 that a's load ended without it asserting.
int RunNowTransientInFinalize (std::span<const FString>)
{
	platform::ExitOnCrash(NowInFinalizeAssertExit);
	CStreamableTestWorld world;
	const SAssetId64 a = TestId(1u);
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "a" });
	bool bRegistered = false;
	world.Types.Blob.FinalizeHook = [&] (const SFinalizeContext&)
	{
		if (!bRegistered)
		{
			bRegistered = true;   // the transient's own Finalize, should it run, registers nothing again
			(void)Register(world, 1u, test::STestAssetTypes::BlobIndex, "nested");
			std::fputs("the Now registration inside Finalize returned\n", stderr);
			std::fflush(stderr);
			std::_Exit(0);
		}
	};
	CStreamableHandle request = world.Get().Request(std::span<const SAssetId64>(&a, 1u), ELoadPriority::High);
	(void)request.WaitUntilComplete(10.0);   // a's Finalize makes the registration under test
	std::fputs("a's load ended and its Finalize registered nothing\n", stderr);
	std::fflush(stderr);
	std::_Exit(1);
}

const bool bNowInFinalizeRegistered = test::RegisterChildMode("streamable-now-transient-in-finalize", &RunNowTransientInFinalize);
}

// §8.11 (M9a decision 34): a Now registration from inside Finalize would run one Finalize inside another - it asserts. In a
// child process the parent waits for with a deadline, as StreamableCallbacks' LoadNow case does.
TEST(StreamableTransient, ANowRegistrationInsideFinalizeAssertsInAChildTheParentWaitsForWithADeadline)
{
	const FString arguments[] = { FString(test::ChildModeSwitch) + "streamable-now-transient-in-finalize" };
	test::CTestProcess child;
	FString error;
	ASSERT_TRUE(child.Start(platform::GetExecutablePath(), arguments, false, {}, &error)) << error.CStr();
	child.CloseInput();
	const int32 code = child.Wait(std::chrono::seconds(10));
	if (code == -1)
	{
		child.Kill();
		FAIL() << "the child did not end within 10 s\n" << child.ReadOutput().CStr() << child.ReadErrors().CStr();
	}
	const FString errors = child.ReadErrors();
	EXPECT_EQ(code, NowInFinalizeAssertExit) << child.ReadOutput().CStr() << errors.CStr();
	EXPECT_TRUE(errors.Contains("ASSERT FAILED")) << errors.CStr();
}
#endif


// ---------------- M9b decision 25: no transient inside an SNoTransientScope ----------------

#if FRT_ASSERTIONS_ENABLED && FRT_WITH_DEV_TOOLS
namespace
{
// The failed assert's exit code (platform::ExitOnCrash) in the child below.
constexpr int32 TransientInScopeAssertExit = 73;

// "Core-Test --frt-test-child=streamable-transient-in-no-transient-scope": opens "Test.Outer", then "Test.Inner", closes the
// inner one and registers a transient (Pump, as a portal quad's FromMesh would) inside the outer one. Its assert ends the
// process with TransientInScopeAssertExit; 0 means the registration returned.
int RunTransientInNoTransientScope (std::span<const FString>)
{
	platform::ExitOnCrash(TransientInScopeAssertExit);
	CStreamableTestWorld world;
	SNoTransientScope outer("Test.Outer");
	{
		SNoTransientScope inner("Test.Inner");
	}
	(void)Register(world, 1u, test::STestAssetTypes::BlobIndex, "inside", {}, ETransientPublish::Pump);
	std::fputs("the registration inside the scope returned\n", stderr);
	std::fflush(stderr);
	std::_Exit(0);
}

const bool bTransientInScopeRegistered = test::RegisterChildMode("streamable-transient-in-no-transient-scope", &RunTransientInNoTransientScope);
}

// M9b decision 25: a registration inside an SNoTransientScope asserts, naming the innermost scope open - the outer one once
// the inner closed - in a child process the parent waits for with a deadline. Seen failing with RegisterTransient's assert
// removed (the child returned 0), and with the destructor not restoring the outer scope's name (stderr named Test.Inner).
TEST(StreamableTransient, ARegistrationInsideANoTransientScopeAssertsNamingTheInnermostOpenScope)
{
	const FString arguments[] = { FString(test::ChildModeSwitch) + "streamable-transient-in-no-transient-scope" };
	test::CTestProcess child;
	FString error;
	ASSERT_TRUE(child.Start(platform::GetExecutablePath(), arguments, false, {}, &error)) << error.CStr();
	child.CloseInput();
	const int32 code = child.Wait(std::chrono::seconds(10));
	if (code == -1)
	{
		child.Kill();
		FAIL() << "the child did not end within 10 s\n" << child.ReadOutput().CStr() << child.ReadErrors().CStr();
	}
	const FString errors = child.ReadErrors();
	EXPECT_EQ(code, TransientInScopeAssertExit) << child.ReadOutput().CStr() << errors.CStr();
	EXPECT_TRUE(errors.Contains("ASSERT FAILED")) << errors.CStr();
	EXPECT_TRUE(errors.Contains("SNoTransientScope \"Test.Outer\"")) << "names the innermost open scope: " << errors.CStr();
	EXPECT_FALSE(errors.Contains("Test.Inner")) << "the inner scope had closed: " << errors.CStr();
}
#endif

// Scopes that closed leave nothing behind: a registration after them is Ready (Now) and decodes once. In Release a scope is
// an empty object, so one registered inside it is Ready too.
TEST(StreamableTransient, ARegistrationAfterEveryNoTransientScopeClosedIsReadyAndInReleaseAScopeChangesNothing)
{
	CStreamableTestWorld world;
	{
		SNoTransientScope outer("Test.Outer");
		SNoTransientScope inner("Test.Inner");
	}
	CStreamableHandle after = Register(world, 1u, test::STestAssetTypes::BlobIndex, "after");
	ASSERT_TRUE(after.IsComplete());
	EXPECT_EQ(world.StateOf(after.GetSlot()), EAssetState::Ready);
	world.Handles.push_back(std::move(after));
#if !FRT_WITH_DEV_TOOLS
	SNoTransientScope scope("Test.Release");
	CStreamableHandle inside = Register(world, 2u, test::STestAssetTypes::BlobIndex, "inside");
	ASSERT_TRUE(inside.IsComplete());
	EXPECT_EQ(world.StateOf(inside.GetSlot()), EAssetState::Ready);
	world.Handles.push_back(std::move(inside));
#endif
	EXPECT_EQ(world.Types.Blob.Decodes, FRT_WITH_DEV_TOOLS ? 1u : 2u);
}


// ---------------- Decision 2: the revive rule for handle payloads ----------------

namespace
{
/**
 * The dependencies' pool, as GpuGeometry is to a model's mesh: the test type whose Pool it is charges each of its slots
 * ChargePerSlot bytes, by the payload's owner, in Finalize and drops the charge in Unload - synchronously, as M8 decision 49
 * requires of a pool's type.
 */
class CDependencyPool final : public IResidencyPool
{
public:
	static constexpr uint64 ChargePerSlot = 10u;

	[[nodiscard]] FStringLiteral GetName () const override { return "Test.DependencyPool"; }
	[[nodiscard]] uint64 GetBudgetBytes () const override { return Budget; }
	[[nodiscard]] uint64 GetResidentBytes () const override { return Resident; }
	void TickCpu (const SResidencyContext& /*Context*/) override {}
	uint64 Trim (uint64 /*BytesToFree*/, ETrimReason /*Reason*/) override { return 0u; }
	[[nodiscard]] bool IsIdle () const override { return true; }

	void Attach (test::CTestAssetType& Type)
	{
		Type.Pool = this;
		Type.FinalizeHook = [this] (const SFinalizeContext& Ctx) { Charge(Ctx.Owner, ChargePerSlot); };
		Type.UnloadHook = [this] (const SUnloadContext& Ctx)
		{
			if (!Ctx.bSwapped && Ctx.Slot == Ctx.Owner)
			{
				Charge(Ctx.Owner, 0u);
			}
		};
	}

	uint64 Budget = ~0ull;
	uint64 Resident = 0u;

private:
	void Charge (HAsset Slot, uint64 Bytes)
	{
		uint64& charge = Charges[(static_cast<uint64>(Slot.Generation) << 32u) | Slot.Index];
		Resident = Resident - charge + Bytes;
		charge = Bytes;
	}

	std::map<uint64, uint64> Charges;
};

// Pool's Cached slots evicted by that pool: TrimPool in dev; Release has no such seam, so the same walk from that pool's
// budget pressure in a Pump's step 8.
void EvictDependencies (CStreamableTestWorld& World, CDependencyPool& Pool)
{
#if FRT_WITH_DEV_TOOLS
	(void)World.Engine().TrimPool(Pool, ~0ull, ETrimReason::Budget);
#else
	Pool.Budget = 0u;
	World.Pump();
	Pool.Budget = ~0ull;
#endif
}
}

// Decision 2: a model-like owner whose Finalize took its mesh's slot through FindSlot (a handle in its payload) goes Cached
// with the mesh; the mesh's pool evicts the mesh (TrimPool; in Release, which has no such seam, the same walk from that
// pool's budget pressure in a Pump's step 8); asked for again, the owner is not revived in place - its
// payload would name a dead generation - but loaded again in its own slot: not Ready, its Loading placeholder serving,
// until its new Finalize named the mesh's new slot; ContentVersion 2, one Reloaded change. Its old payload outlives the
// request and its wait - a raw pointer taken before still reads it - and is unloaded in the next full Pump's step 7, as a
// swap's old payload (§8.3). A control whose payload names no slot (its mesh is the catalog's edge alone) revives in place
// with no Finalize, waiting for its mesh, as in M8.
TEST(StreamableTransient, ACachedOwnerWhosePayloadNamesAnEvictedSlotLoadsAgainInItsOwnSlotWhileAnIdOnlyOneRevivesInPlace)
{
	CDependencyPool pool;
	CStreamableTestWorld world;
	pool.Attach(world.Types.Blob);
	world.Engine().RegisterPool(pool);
	const SAssetId64 owner = TestId(1u);
	const SAssetId64 mesh = TestId(2u);
	const SAssetId64 control = TestId(3u);
	const SAssetId64 controlMesh = TestId(4u);
	world.AddAsset(owner, test::STestAssetTypes::ModelIndex, { ModelText("model", { TestGuid(2u) }) });
	world.AddAsset(mesh, test::STestAssetTypes::BlobIndex, { "mesh" });
	world.Catalog.AddHardDependency(owner, mesh);
	world.AddAsset(control, test::STestAssetTypes::ModelIndex, { "control of ids" });
	world.AddAsset(controlMesh, test::STestAssetTypes::BlobIndex, { "control mesh" });
	world.Catalog.AddHardDependency(control, controlMesh);
	{
		const SAssetId64 roots[] = { owner, control };
		CStreamableHandle first = world.Get().Request(roots);
		ASSERT_TRUE(first.WaitUntilComplete(10.0));
		ASSERT_FALSE(first.HasFailures());
	}
	world.Pump();
	const HAsset ownerSlot = world.Table.Find(owner);
	const HAsset oldMesh = world.Table.Find(mesh);
	const HAsset controlSlot = world.Table.Find(control);
	const HAsset oldControlMesh = world.Table.Find(controlMesh);
	ASSERT_EQ(world.StateOf(ownerSlot), EAssetState::Cached);
	ASSERT_EQ(world.StateOf(oldMesh), EAssetState::Cached);
	ASSERT_EQ(world.StateOf(controlSlot), EAssetState::Cached);
	ASSERT_EQ(world.StateOf(oldControlMesh), EAssetState::Cached);
	ASSERT_EQ(ModelOf(ownerSlot).Deps, std::vector<HAsset>({ oldMesh })) << "its payload names the mesh's slot";
	ASSERT_TRUE(ModelOf(controlSlot).Deps.empty()) << "the control's names none";

#if FRT_WITH_DEV_TOOLS
	EXPECT_EQ(world.Engine().TrimPool(pool, ~0ull, ETrimReason::Budget), 2u * CDependencyPool::ChargePerSlot);
#else
	pool.Budget = 0u;
	world.Pump();
	pool.Budget = ~0ull;
#endif
	EXPECT_EQ(pool.Resident, 0u);
	EXPECT_FALSE(world.Table.IsLive(oldMesh));
	EXPECT_FALSE(world.Table.IsLive(oldControlMesh));
	ASSERT_EQ(world.StateOf(ownerSlot), EAssetState::Cached) << "the owners are CpuData's: not that pool's to evict";
	ASSERT_EQ(world.StateOf(controlSlot), EAssetState::Cached);
	world.Types.Model.ResetCounters();
	std::vector<SUnloadContext> unloads;
	world.Types.Model.UnloadHook = [&] (const SUnloadContext& Ctx) { unloads.push_back(Ctx); };
	const test::STestModel* const before = &ModelOf(ownerSlot);   // a raw pointer from Get(): valid until the next full Pump

	CStreamableHandle again = world.Get().Request(std::span<const SAssetId64>(&owner, 1u));
	EXPECT_FALSE(again.IsComplete()) << "not Ready until its new Finalize";
	EXPECT_EQ(again.GetSlot(), ownerSlot) << "its own slot";
	EXPECT_EQ(world.TextOf(ownerSlot), "Test.Model:loading") << "its Loading placeholder serves meanwhile";
	ASSERT_TRUE(again.WaitUntilComplete(10.0));
	EXPECT_FALSE(again.HasFailures());
	EXPECT_EQ(world.Types.Model.Unloads, 0u) << "its old payload outlives the request's walk and its nested wait (§8.3, §8.11)";
	ASSERT_EQ(world.Types.Model.Destroyed, 0u);
	EXPECT_EQ(before->Deps, std::vector<HAsset>({ oldMesh })) << "read through the raw pointer taken before";
	const HAsset newMesh = world.Table.Find(mesh);
	ASSERT_TRUE(newMesh.IsValid());
	EXPECT_NE(newMesh, oldMesh);
	EXPECT_EQ(world.StateOf(ownerSlot), EAssetState::Ready);
	EXPECT_EQ(ModelOf(ownerSlot).Deps, std::vector<HAsset>({ newMesh })) << "the handle in its payload is the mesh's new slot";
	EXPECT_EQ(world.Types.Model.Decodes, 1u);
	EXPECT_EQ(world.Types.Model.Finalizes, 1u);
	EXPECT_EQ(assets::detail::GetContentVersion(ownerSlot), 2u) << "ContentVersion + 1";
	EXPECT_EQ(world.CountOf(newMesh, ESlotCount::Private), 1u);
	world.Pump();
	EXPECT_EQ(world.Types.Model.Unloads, 1u) << "unloaded with its type's code in this full Pump's step 7";
	EXPECT_EQ(world.Types.Model.Destroyed, 1u);
	world.Types.Model.UnloadHook = nullptr;
	ASSERT_EQ(unloads.size(), 1u);
	EXPECT_EQ(unloads[0].Slot, ownerSlot);
	EXPECT_EQ(unloads[0].Owner, ownerSlot);
	EXPECT_TRUE(unloads[0].bSwapped) << "as a swap's old payload: its slot published again since";
	ASSERT_EQ(CountChanges(world.Get().GetChanges(), EAssetChange::Reloaded), 1u);
	for (const SStreamableChange& change : world.Get().GetChanges())
	{
		if (change.Change == EAssetChange::Reloaded)
		{
			EXPECT_EQ(change.Slot, ownerSlot);
			EXPECT_EQ(change.ContentVersion, 2u);
		}
	}

	world.Types.Model.ResetCounters();
	CStreamableHandle controlAgain = world.Get().Request(std::span<const SAssetId64>(&control, 1u));
	EXPECT_EQ(world.StateOf(controlSlot), EAssetState::WaitingDeps) << "revived in place, waiting for its mesh";
	EXPECT_EQ(world.TextOf(controlSlot), "control of ids") << "its payload stays";
	ASSERT_TRUE(controlAgain.WaitUntilComplete(10.0));
	EXPECT_EQ(world.StateOf(controlSlot), EAssetState::Ready);
	EXPECT_EQ(world.Types.Model.Decodes, 0u);
	EXPECT_EQ(world.Types.Model.Finalizes, 0u) << "no Finalize";
	EXPECT_EQ(world.Types.Model.Unloads, 0u);
	EXPECT_EQ(assets::detail::GetContentVersion(controlSlot), 1u);
	world.Handles.push_back(std::move(again));
	world.Handles.push_back(std::move(controlAgain));
	world.Pump();
	world.Engine().UnregisterPool(pool);
}

// Decision 2 after a change: the owner's asset was re-imported while it was Cached and held - a registry callback took a
// ref between a Pump's revival (step 1) and its change feed (step 2), so the feed marked the Cached owner changed - and its
// record now names another mesh, while the mesh its payload names was evicted. Asked for, the owner loads again in its own
// slot with the dependencies its record lists now: the new mesh is walked, loaded, held by the owner and named by its
// payload, and the old one is not made again; one Decode and one Finalize read the change, so no second reload follows.
TEST(StreamableTransient, ACachedOwnerWhoseAssetChangedLoadsAgainWithTheDependenciesItsRecordListsNow)
{
	CDependencyPool pool;
	CStreamableTestWorld world;
	pool.Attach(world.Types.Blob);
	world.Engine().RegisterPool(pool);
	const SAssetId64 owner = TestId(1u);
	const SAssetId64 mesh = TestId(2u);
	const SAssetId64 other = TestId(5u);
	world.AddAsset(owner, test::STestAssetTypes::ModelIndex, { ModelText("model", { TestGuid(2u) }) });
	world.AddAsset(mesh, test::STestAssetTypes::BlobIndex, { "mesh" });
	world.AddAsset(other, test::STestAssetTypes::BlobIndex, { "other mesh" });
	world.Catalog.AddHardDependency(owner, mesh);
	{
		CStreamableHandle first = world.Get().Request(std::span<const SAssetId64>(&owner, 1u));
		ASSERT_TRUE(first.WaitUntilComplete(10.0));
		ASSERT_FALSE(first.HasFailures());
	}
	world.Pump();
	const HAsset ownerSlot = world.Table.Find(owner);
	const HAsset oldMesh = world.Table.Find(mesh);
	ASSERT_EQ(world.StateOf(ownerSlot), EAssetState::Cached);
	ASSERT_EQ(ModelOf(ownerSlot).Deps, std::vector<HAsset>({ oldMesh }));
	EvictDependencies(world, pool);
	ASSERT_FALSE(world.Table.IsLive(oldMesh));

	// The re-import: the owner's record names the other mesh now.
	world.SetChunks(owner, { ModelText("model", { TestGuid(5u) }) });
	world.Catalog.Remove(owner);
	world.Catalog.Add(owner, test::STestAssetTypes::ModelIndex, reflect::InvalidTypeId, FString::Format("/Project/Test/{:016x}", owner.Value));
	world.Catalog.AddHardDependency(owner, other);
	world.Republish(owner);
	world.Catalog.MarkChanged(owner);
	bool bTaken = false;
	world.Catalog.OnTick = [&] (EPumpScope Scope)
	{
		if (Scope == EPumpScope::Frame && !bTaken)
		{
			bTaken = true;
			assets::detail::AddPublicRef(ownerSlot);
		}
	};
	world.Pump();
	world.Catalog.OnTick = nullptr;
	ASSERT_TRUE(bTaken);
	ASSERT_EQ(world.StateOf(ownerSlot), EAssetState::Cached) << "held since this Pump's revival: Cached until a walk reaches it";
	world.Types.Model.ResetCounters();

	CStreamableHandle again = world.Get().Request(std::span<const SAssetId64>(&owner, 1u));
	ASSERT_TRUE(again.WaitUntilComplete(10.0));
	EXPECT_FALSE(again.HasFailures());
	const HAsset otherSlot = world.Table.Find(other);
	ASSERT_TRUE(otherSlot.IsValid()) << "the dependency its record lists now was walked";
	EXPECT_EQ(world.StateOf(otherSlot), EAssetState::Ready);
	EXPECT_EQ(world.StateOf(ownerSlot), EAssetState::Ready);
	EXPECT_EQ(ModelOf(ownerSlot).Deps, std::vector<HAsset>({ otherSlot })) << "the handle in its payload is the new mesh's slot";
	EXPECT_TRUE(ModelOf(ownerSlot).bDepsSettled);
	EXPECT_EQ(world.CountOf(otherSlot, ESlotCount::Private), 1u) << "held by the owner";
	EXPECT_FALSE(world.Table.Find(mesh).IsValid()) << "the mesh its record no longer lists is not made again";
	EXPECT_EQ(assets::detail::GetContentVersion(ownerSlot), 2u);
	world.Pump();
	world.Pump();
	EXPECT_EQ(world.Types.Model.Decodes, 1u);
	EXPECT_EQ(world.Types.Model.Finalizes, 1u) << "its change was read: no reload follows";
	EXPECT_EQ(assets::detail::GetContentVersion(ownerSlot), 2u);
	assets::detail::ReleasePublicRef(ownerSlot);
	world.Handles.push_back(std::move(again));
	world.Pump();
	world.Engine().UnregisterPool(pool);
}

// Decision 2's reload given up: the request that started the owner's reload in its own slot goes before the reload
// published (its reads never complete). The next Pump stops the reload and frees the slot, and lists it Unloaded at the
// version it had published - GetChanges said Published, and the payload is gone - and step 7 unloads the retired payload as
// an eviction's: the freed slot published nothing since that a pool could keep for it.
TEST(StreamableTransient, AnOwnersReloadGivenUpBeforeItPublishesListsItUnloadedAndItsOldPayloadGoesAsAnEvictions)
{
	CDependencyPool pool;
	CStreamableTestWorld world(SStreamableWorldDesc { .Mode = CFakeIoBackend::EMode::ManualStep });
	pool.Attach(world.Types.Blob);
	world.Engine().RegisterPool(pool);
	const SAssetId64 owner = TestId(1u);
	const SAssetId64 mesh = TestId(2u);
	world.AddAsset(owner, test::STestAssetTypes::ModelIndex, { ModelText("model", { TestGuid(2u) }) });
	world.AddAsset(mesh, test::STestAssetTypes::BlobIndex, { "mesh" });
	world.Catalog.AddHardDependency(owner, mesh);
	{
		CStreamableHandle first = world.Get().Request(std::span<const SAssetId64>(&owner, 1u));
		ASSERT_TRUE(WaitFor(world, [&] { world.Fake.CompleteAll(); return first.IsComplete(); }));
		ASSERT_FALSE(first.HasFailures());
	}
	world.Pump();
	const HAsset ownerSlot = world.Table.Find(owner);
	ASSERT_EQ(world.StateOf(ownerSlot), EAssetState::Cached);
	EvictDependencies(world, pool);
	ASSERT_FALSE(world.Table.Find(mesh).IsValid());
	world.Types.Model.ResetCounters();
	std::vector<SUnloadContext> unloads;
	world.Types.Model.UnloadHook = [&] (const SUnloadContext& Ctx) { unloads.push_back(Ctx); };

	{
		CStreamableHandle again = world.Get().Request(std::span<const SAssetId64>(&owner, 1u));
		EXPECT_FALSE(again.IsComplete());
		EXPECT_EQ(world.TextOf(ownerSlot), "Test.Model:loading") << "its reload started: the payload it published retired";
	}
	EXPECT_EQ(world.Types.Model.Unloads, 0u);
	world.Pump();
	world.Types.Model.UnloadHook = nullptr;
	EXPECT_FALSE(world.Table.IsLive(ownerSlot)) << "nothing holds it: its reload stopped and the slot went";
	uint32 unloaded = 0u;
	for (const SStreamableChange& change : world.Get().GetChanges())
	{
		if (change.Change == EAssetChange::Unloaded && change.Slot == ownerSlot)
		{
			++unloaded;
			EXPECT_EQ(change.ContentVersion, 1u) << "the version it had published";
		}
	}
	EXPECT_EQ(unloaded, 1u) << "the published payload's end is listed, as an eviction's would be";
	EXPECT_EQ(world.Types.Model.Unloads, 1u) << "the retired payload, in this Pump's step 7";
	EXPECT_EQ(world.Types.Model.Destroyed, 1u);
	ASSERT_EQ(unloads.size(), 1u);
	EXPECT_EQ(unloads[0].Owner, ownerSlot);
	EXPECT_FALSE(unloads[0].bSwapped) << "as an eviction's: its slot published nothing since";
	world.Engine().UnregisterPool(pool);
}


// A module barrier between the revive rule and the next full Pump: its Discard step unloads the retired payload, before the
// image goes (its type could be the image's own) - nothing retired outlives a module release - and after the resume the
// owner's reload finishes; the next Pump's step 7 has nothing left to unload.
TEST(StreamableTransient, AModuleBarrierUnloadsAPayloadTheReviveRuleRetiredBeforeTheImageGoes)
{
	CDependencyPool pool;
	CStreamableTestWorld world(SStreamableWorldDesc { .Mode = CFakeIoBackend::EMode::ManualStep });
	pool.Attach(world.Types.Blob);
	world.Engine().RegisterPool(pool);
	const SAssetId64 owner = TestId(1u);
	const SAssetId64 mesh = TestId(2u);
	world.AddAsset(owner, test::STestAssetTypes::ModelIndex, { ModelText("model", { TestGuid(2u) }) });
	world.AddAsset(mesh, test::STestAssetTypes::BlobIndex, { "mesh" });
	world.Catalog.AddHardDependency(owner, mesh);
	{
		CStreamableHandle first = world.Get().Request(std::span<const SAssetId64>(&owner, 1u));
		ASSERT_TRUE(WaitFor(world, [&] { world.Fake.CompleteAll(); return first.IsComplete(); }));
	}
	world.Pump();
	const HAsset ownerSlot = world.Table.Find(owner);
	ASSERT_EQ(world.StateOf(ownerSlot), EAssetState::Cached);
	EvictDependencies(world, pool);
	world.Types.Model.ResetCounters();
	CStreamableHandle again = world.Get().Request(std::span<const SAssetId64>(&owner, 1u));
	ASSERT_EQ(world.TextOf(ownerSlot), "Test.Model:loading") << "its payload retired";
	EXPECT_EQ(world.Types.Model.Unloads, 0u);

	uint32 unloadsBeforeTheImageGoes = ~0u;
	platform::SModuleReleaseSteps steps;
	steps.DrainPool = [&] { world.Pool.CancelAllAndDrain(); };
	steps.Unload = [&] { unloadsBeforeTheImageGoes = world.Types.Model.Unloads; };
	platform::RunModuleRelease(platform::SModuleImage {}, steps);
	world.Pool.BumpEpoch();
	EXPECT_EQ(unloadsBeforeTheImageGoes, 1u) << "the retired payload, unloaded at the barrier's Discard step";
	EXPECT_EQ(world.Types.Model.Destroyed, 1u);
	world.Engine().OnModuleLoaded();
	ASSERT_TRUE(WaitFor(world, [&] { world.Fake.CompleteAll(); return again.IsComplete(); }));
	EXPECT_FALSE(again.HasFailures());
	EXPECT_EQ(ModelOf(ownerSlot).Deps, std::vector<HAsset>({ world.Table.Find(mesh) }));
	world.Pump();
	EXPECT_EQ(world.Types.Model.Unloads, 1u) << "nothing retired is left for step 7";
	world.Handles.push_back(std::move(again));
	world.Engine().UnregisterPool(pool);
}

// ---------------- A Pump transient's request ----------------

// A Pump transient waits for its imports, so its request pins each import's closure as a request's walk pins a read
// asset's (§8.7): walked when it registers, not copied from the import's record as it was then. An import reserved by its
// own request while admission held that request (decision 20) - no dependencies known yet - is walked and started with its
// dependency by the transient's request, so a wait on the transient finalizes that dependency too, even when the import's
// own request is admitted inside the wait (a wait round finalizes only its requests' pins, §8.4).
TEST(StreamableTransient, APumpTransientsRequestWalksAnAdmissionHeldImportSoAWaitOnItFinalizesTheImportsDependency)
{
	CStreamableTestWorld world;
	const SAssetId64 filler = TestId(1u);
	const SAssetId64 import = TestId(2u);
	const SAssetId64 dep = TestId(3u);
	world.AddAsset(filler, test::STestAssetTypes::BlobIndex, { "ffffffffffff" });
	world.AddAsset(import, test::STestAssetTypes::ModelIndex, { ModelText("import", { TestGuid(3u) }) });
	world.AddAsset(dep, test::STestAssetTypes::BlobIndex, { "dependency" });
	world.Catalog.AddHardDependency(import, dep);
	world.Handles.push_back(world.Get().Request(std::span<const SAssetId64>(&filler, 1u), ELoadPriority::High));
	ASSERT_TRUE(world.Handles.back().WaitUntilComplete(10.0));
	CCpuDataPool& cpu = GetCpuDataPool(world.Get());
	const uint64 budget = cpu.GetBudgetBytes();
	cpu.SetBudgetBytes(cpu.GetResidentBytes() - 1u);
	ASSERT_TRUE(cpu.IsOverBudget());
	CStreamableHandle held = world.Get().Request(std::span<const SAssetId64>(&import, 1u));
	const HAsset importSlot = held.GetSlot();
	ASSERT_TRUE(importSlot.IsValid()) << "a reserved slot";
	ASSERT_EQ(world.StateOf(importSlot), EAssetState::Queued);
	ASSERT_EQ(world.Get().GetStats().AdmissionWaiting, 1u);

	const STransientImport imports[] = { { SAssetId { TestGuid(2u), 0u }, importSlot } };
	CStreamableHandle transient = Register(world, 1u, test::STestAssetTypes::ModelIndex, ModelText("model", { TestGuid(2u) }), imports,
		ETransientPublish::Pump);
	cpu.SetBudgetBytes(budget);   // room again: a round of the wait below admits the held request
	ASSERT_TRUE(transient.WaitUntilComplete(10.0)) << "the wait finalized the import and its dependency";
	EXPECT_FALSE(transient.HasFailures());
	const HAsset depSlot = world.Table.Find(dep);
	ASSERT_TRUE(depSlot.IsValid());
	EXPECT_EQ(world.StateOf(depSlot), EAssetState::Ready);
	EXPECT_EQ(world.StateOf(importSlot), EAssetState::Ready);
	EXPECT_EQ(ModelOf(importSlot).Deps, std::vector<HAsset>({ depSlot }));
	EXPECT_EQ(ModelOf(transient.GetSlot()).Deps, std::vector<HAsset>({ importSlot }));
	EXPECT_TRUE(ModelOf(transient.GetSlot()).bDepsSettled);
	ASSERT_TRUE(WaitFor(world, [&] { return held.IsComplete(); })) << "the import's own request completes too";
	EXPECT_FALSE(held.HasFailures());
	world.Handles.push_back(std::move(held));
	world.Handles.push_back(std::move(transient));
}
