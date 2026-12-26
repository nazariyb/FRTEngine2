// Transients and handle payloads in the streamable manager (Assets/Runtime/StreamableManager.h; AssetManager-Design §8.5,
// §8.7, §8.11, §8.14; M9a decisions 2 and 34; piece S0c; M9b decisions 19-22, piece DT) over the fake catalog, the fake I/O
// backend and the test asset types (FakeCatalog.h, TestAssetTypes.h). Invariants:
// - ETransientPublish::Now: RegisterTransient decodes and finalizes on the calling thread, so its handle is complete when
//   the call returns - Ready, with no I/O, no Pump and no wait - and each import (STransientImport) is a hard dependency
//   pinned with a private ref while the transient lives, answered to its Finalize by its authored id (ResolveId, FindSlot)
//   even when no id lookup finds it (another transient), and released when the transient unloads.
// - Now does not wait for an import that still loads (its type judges what FindSlot answers); Pump waits for it, like a
//   read load's owner, and its request walks each import's closure when it registers, as a request's walk does - an
//   import admission held starts - so a wait on its handle finalizes the imports' dependencies too. An import whose slot Failed reaches the type, which decides (the test model keeps it); a Now
//   transient whose Decode or Finalize fails publishes its Failed placeholder with one LOAD001 line, as a read load fails.
// - Deduplication (M9b decision 19): a registration identical to one still held - its identity, its type, its chunk bytes
//   and its imports (authored id and slot, in order) - shares that live slot, Now and Pump alike, through the manager's one
//   transient index; no id lookup finds it all the same. Held means a public or an in-flight ref, or a private ref from a
//   held transient that imports it, so a doomed transient (its holders released, waiting for the next Pump) is never shared:
//   the new registration takes its identity over and the doomed slot is freed at the next Pump, outside the index - a world
//   dropped and built again registers every transient anew, Pump or no Pump between. The held test follows a chain of
//   holders of any length; a transient many others import stays shared while any of them is held, through their frees in
//   waves (a freed holder is forgotten lazily). A Now registration shares only a settled (Ready or Failed) slot: one
//   identical to a Pump-form slot still decoding registers apart, outside the index, with no collision line, while a
//   Pump-form one shares it, pinning it and its closure as they stand - no walk, so no import restarts and no issue order
//   moves, and deterministic finalization completes both - and both turn Ready together. A registration whose bytes differ
//   from a held one of its identity registers apart with one collision line; one whose import is another slot of the same
//   identity registers apart with none. A transient a leaked ref keeps through UnloadAll is never shared afterwards, and
//   UnloadAll gives back the kept registration of every transient it retires, as a free does. Over budget (CpuData, or
//   the pool its type charges), a registration, shared or not, is neither held by admission nor logged as an overrun, and
//   a Pump-form model over a shared mesh still decoding pins it (no walk, no LOAD line) and turns Ready with it, as at M9a.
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
// - After a module reload that brings its type back, a held transient loads again in its slot from its kept registration,
//   after its imports: assets with a file and transients only it held are still there. One nothing holds is freed, and what
//   it held with it. One whose import is gone for good stays Unbound; an import with a file that was freed meanwhile is
//   made again from the catalog. An identical Pump registration brings an Unbound one back too, before the load is announced;
//   one of a module's own asset type loads through the object the module registered again. An identical Now registration
//   ends the load the announcement started, and the payload that load had half made is unloaded.
// Every wait is bounded (M7 decisions 39, 40; M9a decision 57): PumpUntil with the tests' 10 s, WaitUntilComplete(10 s),
// or a child process the parent kills after 10 s.
#include <gtest/gtest.h>

#include <algorithm>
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
#include "Reflect/ScopedTestTypes.h"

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

bool WaitFor (CStreamableTestWorld& World, TFunctionRef<bool()> Done)
{
	return World.Get().PumpUntil(Done, 10.0);
}

// A transient of the test types over Text's bytes (one chunk), Now unless Publish says otherwise. Type: its reflected type.
CStreamableHandle Register (
	CStreamableTestWorld& World,
	uint64 Params,
	EAssetTypeIndex AssetType,
	FStringView Text,
	std::span<const STransientImport> Imports = {},
	ETransientPublish Publish = ETransientPublish::Now,
	reflect::TypeId Type = reflect::InvalidTypeId)
{
	SAssetHeapBlock bytes = World.Heap.Allocate(Text.Len(), 16u, SAssetHeapTag { EAssetHeapClass::Test, 0u, 0u });
	std::memcpy(bytes.GetData(), Text.GetData(), Text.Len());
	return World.Engine().RegisterTransient(
		SDerivedIdentity { "Test.Transient", Params }, AssetType, Type, std::span<const SAssetHeapBlock>(&bytes, 1u),
		Imports, Publish);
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
	CStreamableHandle model = Register(
		world, 2u, test::STestAssetTypes::ModelIndex, ModelText("model", { meshAuthored.Guid, TestGuid(1u) }), imports);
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
	EXPECT_FALSE(world.Table.IsLive(meshSlot))
		<< "its import's private ref went with it: the transient mesh is freed in the same Pump";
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
		CStreamableHandle now =
			Register(world, 1u, test::STestAssetTypes::ModelIndex, text, imports, ETransientPublish::Now);
		EXPECT_TRUE(now.IsComplete());
		EXPECT_EQ(world.StateOf(now.GetSlot()), EAssetState::Ready);
		EXPECT_EQ(ModelOf(now.GetSlot()).Deps, std::vector<HAsset>({ slowSlot }))
			<< "its Finalize was answered the loading import's slot";
		EXPECT_EQ(world.StateOf(slowSlot), EAssetState::Reading) << "and nothing waited for it";
	}
	world.Pump();   // the Now transient goes, and its private ref on the import with it

	CStreamableHandle pumped =
		Register(world, 2u, test::STestAssetTypes::ModelIndex, text, imports, ETransientPublish::Pump);
	EXPECT_FALSE(pumped.IsComplete());
	const HAsset pumpedSlot = pumped.GetSlot();
	ASSERT_TRUE(WaitFor(world, [&] { return world.StateOf(pumpedSlot) == EAssetState::WaitingDeps; }))
		<< "decoded, waiting for its import";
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
	CStreamableHandle held = Register(
		world, 3u, test::STestAssetTypes::ModelIndex, ModelText("model", { TestGuid(3u) }), laterImports,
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
		CStreamableHandle model = Register(
			world, 2u + static_cast<uint64>(publish), test::STestAssetTypes::ModelIndex,
			ModelText("model", { brokenAuthored.Guid }), imports, publish);
		ASSERT_TRUE(model.WaitUntilComplete(10.0));
		EXPECT_FALSE(model.HasFailures()) << "the test model finalizes past a Failed import";
		ASSERT_EQ(ModelOf(model.GetSlot()).Deps, std::vector<HAsset>({ brokenSlot }));
		EXPECT_EQ(assets::detail::GetState(ModelOf(model.GetSlot()).Deps[0]), EAssetState::Failed);
		world.Handles.push_back(std::move(model));
	}
	EXPECT_EQ(world.CountOf(brokenSlot, ESlotCount::Private), 2u);

	CStreamableHandle refused = Register(
		world, 9u, test::STestAssetTypes::ModelIndex, ModelText("fail-finalize", { brokenAuthored.Guid }), imports);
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
	EXPECT_FALSE(world.Table.IsLive(refusedSlot))
		<< "a Failed transient goes at its zero refs, as a Ready one does: nothing finds it again";
	EXPECT_FALSE(world.Table.IsLive(brokenSlot))
		<< "its importers' private refs went with them: freed in the same Pump";
	EXPECT_EQ(world.Table.GetLiveCount(), liveBefore);
	EXPECT_EQ(CountLines(capture, "LOAD001"), 2u) << "going logs nothing";
}

// A transient its loader refuses, at its decode or at its Finalize, in either form: its one LOAD001 names the code that
// registered it. No path could: the asset has no file.
TEST(StreamableTransient, AFailedTransientsLoad001NamesTheCodeThatRegisteredIt)
{
	CStreamableTestWorld world;
	uint64 params = 0u;
	for (const char* const text : { "fail-decode", "fail-finalize" })
	{
		for (const ETransientPublish publish : { ETransientPublish::Now, ETransientPublish::Pump })
		{
			SCOPED_TRACE(FString::Format("{}, {}", text, publish == ETransientPublish::Now ? "Now" : "Pump").CStr());
			const uint64 size = std::strlen(text);
			SAssetHeapBlock bytes = world.Heap.Allocate(size, 16u, SAssetHeapTag { EAssetHeapClass::Test, 0u, 0u });
			std::memcpy(bytes.GetData(), text, size);
			test::CLogCapture capture;
			const std::source_location where = std::source_location::current();
			CStreamableHandle handle = world.Engine().RegisterTransient(
				SDerivedIdentity { "Test.Refused", ++params }, test::STestAssetTypes::BlobIndex, reflect::InvalidTypeId,
				std::span<const SAssetHeapBlock>(&bytes, 1u), {}, publish, ELoadPriority::High, where);
			ASSERT_TRUE(handle.WaitUntilComplete(10.0));
			EXPECT_EQ(world.StateOf(handle.GetSlot()), EAssetState::Failed);
			EXPECT_EQ(CountLines(capture, "LOAD001"), 1u);
			const auto& lines = capture.GetEntries();
			EXPECT_TRUE(std::any_of(lines.begin(), lines.end(), [&] (const test::CLogCapture::SEntry& Entry)
			{
				return Entry.Line.Contains("LOAD001")
					&& Entry.Line.Contains(FString::Format("StreamableTransientTest.cpp:{}", where.line()));
			})) << "the wait's LOAD002 names the place too";
		}
	}
}

// A registration that says where its caller is gives a handle named by that place - each handle of a shared slot by its own -
// so a line about the request says who made it; one that does not say is named by the place of its own call.
TEST(StreamableTransient, AHandleIsNamedByThePlaceThatRegisteredIt)
{
	CStreamableTestWorld world;
	const auto at = [&world] (ETransientPublish Publish, std::source_location Where)
	{
		SAssetHeapBlock bytes = world.Heap.Allocate(4u, 16u, SAssetHeapTag { EAssetHeapClass::Test, 0u, 0u });
		std::memcpy(bytes.GetData(), "same", 4u);
		return world.Engine().RegisterTransient(
			SDerivedIdentity { "Test.Transient", 6u }, test::STestAssetTypes::BlobIndex, reflect::InvalidTypeId,
			std::span<const SAssetHeapBlock>(&bytes, 1u), {}, Publish, ELoadPriority::High, Where);
	};
	const std::source_location made = std::source_location::current();
	const std::source_location shared = std::source_location::current();
	ASSERT_NE(made.line(), shared.line());
	CStreamableHandle first = at(ETransientPublish::Now, made);
	CStreamableHandle second = at(ETransientPublish::Now, shared);
	CStreamableHandle third = Register(world, 6u, test::STestAssetTypes::BlobIndex, "same");
	ASSERT_EQ(first.GetSlot(), second.GetSlot());
	ASSERT_EQ(first.GetSlot(), third.GetSlot());
	if (first.GetDebugName().IsEmpty())
	{
		GTEST_SKIP() << "a request has no name in this configuration";
	}
	EXPECT_EQ(first.GetDebugName(), FString::Format("StreamableTransientTest.cpp:{}", made.line()));
	EXPECT_EQ(second.GetDebugName(), FString::Format("StreamableTransientTest.cpp:{}", shared.line()));
	EXPECT_TRUE(third.GetDebugName().StartsWith("StreamableTransientTest.cpp:"))
		<< FString(third.GetDebugName()).CStr();
	EXPECT_NE(third.GetDebugName(), first.GetDebugName());
	EXPECT_NE(third.GetDebugName(), second.GetDebugName());
}

// M9b decision 19: a registration identical to one still held shares its live slot, Now and Pump alike (the Pump one while it
// still decodes) - one decode, one Finalize, one payload, a public ref per handle - and no id lookup finds it. Released by
// one handle it stays; released by both, the next Pump frees it. Seen failing at M9a's RegisterTransient (two slots).
TEST(StreamableTransient, TwoIdenticalRegistrationsShareOneLiveSlot)
{
	CStreamableTestWorld world;
	uint64 params = 7u;
	for (const ETransientPublish publish : { ETransientPublish::Now, ETransientPublish::Pump })
	{
		SCOPED_TRACE(publish == ETransientPublish::Now ? "Now" : "Pump");
		world.Types.ResetCounters();
		CStreamableHandle first = Register(world, params, test::STestAssetTypes::BlobIndex, "same", {}, publish);
		CStreamableHandle second = Register(world, params, test::STestAssetTypes::BlobIndex, "same", {}, publish);
		++params;
		ASSERT_TRUE(first.WaitUntilComplete(10.0));
		ASSERT_TRUE(second.WaitUntilComplete(10.0));
		const HAsset slot = first.GetSlot();
		EXPECT_EQ(second.GetSlot(), slot) << "one live slot";
		EXPECT_EQ(first.GetId(), second.GetId()) << "one derived identity";
		EXPECT_EQ(world.Table.GetId64(slot), first.GetId());
		EXPECT_FALSE(world.Table.Find(first.GetId()).IsValid()) << "transients stay out of the id map";
		EXPECT_FALSE(assets::detail::FindResident(first.GetId()).IsValid());
		EXPECT_EQ(world.TextOf(slot), "same");
		EXPECT_EQ(world.Types.Blob.Decodes, 1u) << "the second registration decodes nothing";
		EXPECT_EQ(world.Types.Blob.Finalizes, 1u);
		EXPECT_EQ(world.CountOf(slot, ESlotCount::Public), 2u) << "one public ref per handle";
		first.Release();
		world.Pump();
		ASSERT_TRUE(world.Table.IsLive(slot)) << "the other handle holds it";
		EXPECT_EQ(world.StateOf(slot), EAssetState::Ready);
		second.Release();
		world.Pump();
		EXPECT_FALSE(world.Table.IsLive(slot)) << "freed at the next Pump once neither holds it";
	}
}

// M9b decision 19's confirmation: a registration whose identity matches a held one but whose chunks differ in one byte (a
// 64-bit collision, or equal streams with other sections) gets a slot of its own, outside the index, with one collision line
// in dev builds; a third registration, identical to the first, still shares the first (the index kept naming it). Two
// registrations whose imports differ only by slot - the same authored id, another slot of that identity - register apart
// too, with no collision line. Seen failing with the byte comparison removed (the "samf" registration shared "same").
TEST(StreamableTransient, ARegistrationThatDiffersFromAHeldOneRegistersApartWithOneCollisionLine)
{
	CStreamableTestWorld world;
	test::CLogCapture capture;
	CStreamableHandle first = Register(world, 7u, test::STestAssetTypes::BlobIndex, "same");
	CStreamableHandle other = Register(world, 7u, test::STestAssetTypes::BlobIndex, "samf");
	ASSERT_TRUE(other.IsComplete());
	EXPECT_NE(other.GetSlot(), first.GetSlot()) << "its own slot";
	EXPECT_EQ(other.GetId(), first.GetId()) << "the same identity";
	EXPECT_EQ(world.TextOf(other.GetSlot()), "samf");
	EXPECT_EQ(CountLines(capture, "transient identity collision: Test.Transient"), FRT_WITH_DEV_TOOLS ? 1u : 0u);
	CStreamableHandle third = Register(world, 7u, test::STestAssetTypes::BlobIndex, "same");
	EXPECT_EQ(third.GetSlot(), first.GetSlot()) << "the index still names the first";
	CStreamableHandle fourth = Register(world, 7u, test::STestAssetTypes::BlobIndex, "samf");
	EXPECT_NE(fourth.GetSlot(), other.GetSlot()) << "a slot registered apart is outside the index: never shared";
	EXPECT_NE(fourth.GetSlot(), first.GetSlot());
	EXPECT_EQ(CountLines(capture, "transient identity collision"), FRT_WITH_DEV_TOOLS ? 1u : 0u)
		<< "once per indexed slot";

	// Imports differing by slot alone: two meshes of one identity (the second registered apart: other bytes), each imported
	// by a model of one identity and one text, under the same authored id.
	const SAssetId authored = world.Table.GetAssetId(first.GetSlot());
	const STransientImport ofFirst[] = { { authored, first.GetSlot() } };
	const STransientImport ofOther[] = { { authored, other.GetSlot() } };
	const FString text = ModelText("model", { authored.Guid });
	CStreamableHandle model = Register(world, 8u, test::STestAssetTypes::ModelIndex, text, ofFirst);
	CStreamableHandle apart = Register(world, 8u, test::STestAssetTypes::ModelIndex, text, ofOther);
	CStreamableHandle same = Register(world, 8u, test::STestAssetTypes::ModelIndex, text, ofFirst);
	ASSERT_TRUE(apart.IsComplete());
	EXPECT_NE(apart.GetSlot(), model.GetSlot()) << "another import slot: registered apart";
	EXPECT_EQ(ModelOf(apart.GetSlot()).Deps, std::vector<HAsset>({ other.GetSlot() }));
	EXPECT_EQ(same.GetSlot(), model.GetSlot()) << "the same import slot: shared";
	EXPECT_EQ(CountLines(capture, "transient identity collision"), FRT_WITH_DEV_TOOLS ? 1u : 0u)
		<< "another import slot is no collision";
	for (CStreamableHandle* handle : { &first, &other, &third, &fourth, &model, &apart, &same })
	{
		world.Handles.push_back(std::move(*handle));
	}
}

// M9b decision 19 ([80]): a Pump-form registration identical to a Pump-form slot still decoding shares it, its request pinning
// the slot as the first's did, and both handles turn Ready in the same round - one decode, one Finalize; released at once,
// the first leaves the second's wait to finalize it. A Now registration identical to a slot still decoding is Ready on return
// in a slot of its own, outside the index, with no collision line (its caller expects it complete); a later Now registration
// shares the indexed Pump-form slot once it is Ready, never the one registered apart. Seen failing with the Now form allowed
// to match a loading slot (the Now handle was not complete on return).
TEST(StreamableTransient, APumpRegistrationSharesASlotStillDecodingWhileANowOneRegistersApart)
{
	CStreamableTestWorld world;
	test::CLogCapture capture;
	world.Types.ResetCounters();
	CStreamableHandle first =
		Register(world, 7u, test::STestAssetTypes::BlobIndex, "pumped", {}, ETransientPublish::Pump);
	const HAsset slot = first.GetSlot();
	ASSERT_FALSE(first.IsComplete());
	CStreamableHandle second =
		Register(world, 7u, test::STestAssetTypes::BlobIndex, "pumped", {}, ETransientPublish::Pump);
	EXPECT_EQ(second.GetSlot(), slot) << "a Pump registration shares the slot still decoding";
	EXPECT_FALSE(second.IsComplete());
	EXPECT_EQ(world.CountOf(slot, ESlotCount::InFlight), 2u) << "each request pins it";
	CStreamableHandle now = Register(world, 7u, test::STestAssetTypes::BlobIndex, "pumped", {}, ETransientPublish::Now);
	EXPECT_TRUE(now.IsComplete()) << "Ready on return";
	EXPECT_NE(now.GetSlot(), slot) << "a slot of its own: the indexed one still decodes";
	EXPECT_EQ(world.StateOf(now.GetSlot()), EAssetState::Ready);
	EXPECT_EQ(CountLines(capture, "transient identity collision"), 0u);
	ASSERT_TRUE(WaitFor(world, [&] { return first.IsComplete() || second.IsComplete(); }));
	EXPECT_TRUE(first.IsComplete() && second.IsComplete()) << "both turn Ready together";
	EXPECT_EQ(world.StateOf(slot), EAssetState::Ready);
	EXPECT_EQ(world.Types.Blob.Decodes, 2u) << "the shared slot's decode and the Now slot's";
	CStreamableHandle later = Register(world, 7u, test::STestAssetTypes::BlobIndex, "pumped");
	EXPECT_EQ(later.GetSlot(), slot) << "the index names the Pump-form slot, not the one registered apart";
	world.Handles.push_back(std::move(later));
	world.Handles.push_back(std::move(now));

	// The first handle released before anything finalized: the second's request pins the slot, so its wait finalizes it.
	CStreamableHandle lone = Register(world, 9u, test::STestAssetTypes::BlobIndex, "lone", {}, ETransientPublish::Pump);
	CStreamableHandle sharing =
		Register(world, 9u, test::STestAssetTypes::BlobIndex, "lone", {}, ETransientPublish::Pump);
	const HAsset loneSlot = lone.GetSlot();
	EXPECT_EQ(sharing.GetSlot(), loneSlot);
	lone.Release();
	ASSERT_TRUE(sharing.WaitUntilComplete(10.0)) << "its own request's pins: the wait finalized the shared slot";
	EXPECT_EQ(world.StateOf(loneSlot), EAssetState::Ready);
	EXPECT_EQ(world.TextOf(loneSlot), "lone");
	world.Handles.push_back(std::move(first));
	world.Handles.push_back(std::move(second));
	world.Handles.push_back(std::move(sharing));
}

// M9b decision 19: a Failed transient still held is shared like a Ready one - the handle complete on return with its
// failure, no second decode, no second LOAD001 - Now and Pump alike.
TEST(StreamableTransient, AnIdenticalRegistrationSharesAHeldFailedTransientWithoutASecondLoad001)
{
	CStreamableTestWorld world;
	test::CLogCapture capture;
	world.Types.ResetCounters();
	CStreamableHandle broken = Register(world, 1u, test::STestAssetTypes::BlobIndex, "fail-decode mesh");
	ASSERT_TRUE(broken.IsComplete());
	ASSERT_EQ(world.StateOf(broken.GetSlot()), EAssetState::Failed);
	for (const ETransientPublish publish : { ETransientPublish::Now, ETransientPublish::Pump })
	{
		SCOPED_TRACE(publish == ETransientPublish::Now ? "Now" : "Pump");
		CStreamableHandle again =
			Register(world, 1u, test::STestAssetTypes::BlobIndex, "fail-decode mesh", {}, publish);
		EXPECT_EQ(again.GetSlot(), broken.GetSlot()) << "the held Failed slot, shared";
		EXPECT_TRUE(again.IsComplete());
		EXPECT_TRUE(again.HasFailures());
		world.Handles.push_back(std::move(again));
	}
	EXPECT_EQ(world.Types.Blob.Decodes, 1u);
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u) << "one failed load, one line";
	world.Handles.push_back(std::move(broken));
}

// S0's hand-off request 4 (M9b decision 19): UnloadAll leaves a transient a leaked ref holds as a placeholder and forgets the
// transient index, so an identical registration afterwards gets a new slot, Ready, never the placeholder, and takes the
// identity over: no collision line (the index no longer names the placeholder), and a later Pump-form registration shares
// the Now one's slot. Seen failing without UnloadAll's index clear (one collision line, and the Pump-form registration
// compared against the placeholder's emptied registration and got a third slot).
TEST(StreamableTransient, ATransientALeakedRefKeepsThroughUnloadAllIsNeverSharedAfterwards)
{
	CStreamableTestWorld world;
	test::CLogCapture capture;
	CStreamableHandle leaked = Register(world, 3u, test::STestAssetTypes::BlobIndex, "leaked");
	const HAsset slot = leaked.GetSlot();
	ASSERT_EQ(world.StateOf(slot), EAssetState::Ready);
	(void)world.Engine().UnloadAll();
	ASSERT_TRUE(world.Table.IsLive(slot)) << "the leaked ref keeps the slot, a placeholder";
	EXPECT_NE(world.StateOf(slot), EAssetState::Ready);
	HAsset nowSlot;
	for (const ETransientPublish publish : { ETransientPublish::Now, ETransientPublish::Pump })
	{
		SCOPED_TRACE(publish == ETransientPublish::Now ? "Now" : "Pump");
		CStreamableHandle fresh = Register(world, 3u, test::STestAssetTypes::BlobIndex, "leaked", {}, publish);
		ASSERT_TRUE(fresh.WaitUntilComplete(10.0));
		EXPECT_NE(fresh.GetSlot(), slot) << "a slot of its own";
		EXPECT_EQ(world.StateOf(fresh.GetSlot()), EAssetState::Ready);
		EXPECT_EQ(world.TextOf(fresh.GetSlot()), "leaked");
		if (publish == ETransientPublish::Now)
		{
			nowSlot = fresh.GetSlot();
		}
		else
		{
			EXPECT_EQ(fresh.GetSlot(), nowSlot)
				<< "the Now registration took the identity over: the Pump one shares its slot";
		}
		world.Handles.push_back(std::move(fresh));
	}
	EXPECT_EQ(CountLines(capture, "transient identity collision"), 0u)
		<< "the index forgot the placeholder: no collision with it";
	world.Handles.push_back(std::move(leaked));
}

// M9b decision 19's kept registration goes with every slot UnloadAll retires, as with a slot FreeSlotNow frees (UnloadAll's
// frees bypass it): the chunk blocks of a transient it frees itself and of one a leaked ref keeps as a placeholder both go
// back to the heap. Seen failing without UnloadAll's drop (both registrations' Test-class bytes stayed live).
TEST(StreamableTransient, UnloadAllGivesBackTheKeptRegistrationOfEveryTransientItRetires)
{
	CStreamableTestWorld world;
	const uint64 before = world.Heap.GetClassCounters(EAssetHeapClass::Test).Bytes;
	CStreamableHandle freed = Register(world, 3u, test::STestAssetTypes::BlobIndex, "freed by UnloadAll");
	CStreamableHandle leaked = Register(world, 4u, test::STestAssetTypes::BlobIndex, "kept by a leaked ref");
	ASSERT_GT(world.Heap.GetClassCounters(EAssetHeapClass::Test).Bytes, before);
	const HAsset freedSlot = freed.GetSlot();
	freed.Release();   // no Pump: UnloadAll frees it itself
	(void)world.Engine().UnloadAll();
	EXPECT_FALSE(world.Table.IsLive(freedSlot));
	ASSERT_TRUE(world.Table.IsLive(leaked.GetSlot())) << "a placeholder the leaked ref keeps";
	EXPECT_EQ(world.Heap.GetClassCounters(EAssetHeapClass::Test).Bytes, before) << "no chunk block of either is left";
	world.Handles.push_back(std::move(leaked));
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
	return SResidentCounts {
		World.Table.GetLiveCount(), stats.SlotsPerState[static_cast<uint32>(EAssetState::Ready)],
		stats.SlotsPerState[static_cast<uint32>(EAssetState::Cached)], cpu.GetResidentBytes()
	};
}

void ExpectCounts (const SResidentCounts& Actual, const SResidentCounts& Expected, const char* What)
{
	EXPECT_EQ(Actual.Live, Expected.Live) << What << ": live slots";
	EXPECT_EQ(Actual.Ready, Expected.Ready) << What << ": Ready slots";
	EXPECT_EQ(Actual.Cached, Expected.Cached) << What << ": Cached slots";
	EXPECT_EQ(Actual.Charged, Expected.Charged) << What << ": CPU bytes charged (CpuData's resident bytes)";
}
}


// What a world's BuildWorld does with FromMesh (M9a decision 34): per model a transient mesh (two of the three alike, so one
// slot since M9b's deduplication, decision 19), then a transient model importing it and a catalog material the world holds,
// the mesh's own handle dropped once the model holds it. The world drops its models: the next Pump frees every transient -
// none Cached, none found by its id again - and the counts are what they were before the build; the rebuild registers them
// again with the same resident counts as before the drop (a module reload's rebuild, M9a decision 44, M9b decision 21).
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
			CStreamableHandle mesh =
				Register(world, 10u + i % 2u, test::STestAssetTypes::BlobIndex, i % 2u == 0u ? "sphere" : "cube");
			const SAssetId authored = world.Table.GetAssetId(mesh.GetSlot());
			const STransientImport imports[] = {
				{ authored, mesh.GetSlot() },
				{ SAssetId { TestGuid(1u), 0u }, materialSlot }
			};
			models.push_back(Register(
				world, 20u + i, test::STestAssetTypes::ModelIndex, ModelText("model", { authored.Guid, TestGuid(1u) }),
				imports));
			EXPECT_TRUE(models.back().IsComplete());
			ids.push_back(mesh.GetId());
			ids.push_back(models.back().GetId());
		}
		return models;
	};

	std::vector<CStreamableHandle> scene = build();
	world.Pump();
	const SResidentCounts built = CountResident(world);
	EXPECT_EQ(built.Live, empty.Live + 5u) << "three meshes, two of them alike (one slot), and three models";
	EXPECT_GT(built.Charged, empty.Charged);
	EXPECT_EQ(world.CountOf(materialSlot, ESlotCount::Private), 3u);

	scene.clear();   // the world drops
	world.Pump();
	ExpectCounts(CountResident(world), empty, "after the drop");
	EXPECT_EQ(world.Get().GetStats().SoftCacheCount, 0u) << "never Cached";
	EXPECT_EQ(CountChanges(world.Get().GetChanges(), EAssetChange::Unloaded), 5u);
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

// M9b decisions 19 and 21's held rule ([73]): a world of FromMesh-like transients (a mesh, a model importing it) dropped and
// built again with no Pump between registers every transient in a new slot, exactly as with one Pump between - the dropped
// world's transients are doomed (their holders released), so none is shared - and the two orders end with the same slots
// live. The old slots are freed at the next Pump, outside the index (the new registrations took their identities over), and
// a third identical registration shares the newest. Seen failing with every candidate counted as held (the rebuild shared the
// doomed slots).
TEST(StreamableTransient, AWorldDroppedAndBuiltAgainWithOrWithoutAPumpBetweenRegistersEveryTransientAnew)
{
	struct SBuilt
	{
		HAsset Mesh;
		HAsset Model;
		CStreamableHandle Handle;
	};
	const auto build = [] (CStreamableTestWorld& World)
	{
		SBuilt built;
		CStreamableHandle mesh = Register(World, 10u, test::STestAssetTypes::BlobIndex, "sphere");
		const SAssetId authored = World.Table.GetAssetId(mesh.GetSlot());
		const STransientImport imports[] = { { authored, mesh.GetSlot() } };
		built.Handle =
			Register(World, 20u, test::STestAssetTypes::ModelIndex, ModelText("model", { authored.Guid }), imports);
		built.Mesh = mesh.GetSlot();
		built.Model = built.Handle.GetSlot();
		return built;   // the mesh's own handle goes: the model's private ref holds it
	};
	uint32 liveAfter[2] = {};
	for (const bool bPumpBetween : { false, true })
	{
		SCOPED_TRACE(bPumpBetween ? "one Pump between" : "no Pump between");
		CStreamableTestWorld world;
		const uint32 liveBefore = world.Table.GetLiveCount();
		SBuilt first = build(world);
		world.Pump();
		first.Handle.Release();   // the world drops
		if (bPumpBetween)
		{
			world.Pump();
			EXPECT_FALSE(world.Table.IsLive(first.Model));
			EXPECT_FALSE(world.Table.IsLive(first.Mesh));
		}
		SBuilt second = build(world);
		EXPECT_NE(second.Mesh, first.Mesh) << "a new mesh slot";
		EXPECT_NE(second.Model, first.Model) << "a new model slot";
		EXPECT_EQ(world.StateOf(second.Model), EAssetState::Ready);
		EXPECT_EQ(ModelOf(second.Model).Deps, std::vector<HAsset>({ second.Mesh }));
		world.Pump();
		EXPECT_FALSE(world.Table.IsLive(first.Model)) << "the old slots are freed at the next Pump";
		EXPECT_FALSE(world.Table.IsLive(first.Mesh));
		liveAfter[bPumpBetween ? 1 : 0] = world.Table.GetLiveCount() - liveBefore;
		CStreamableHandle third = Register(world, 10u, test::STestAssetTypes::BlobIndex, "sphere");
		EXPECT_EQ(third.GetSlot(), second.Mesh) << "the index names the newest";
		world.Handles.push_back(std::move(third));
		world.Handles.push_back(std::move(second.Handle));
	}
	EXPECT_EQ(liveAfter[0], 2u);
	EXPECT_EQ(liveAfter[0], liveAfter[1]) << "both orders end alike";
}

// M9b decision 19's held test walks holders: a mesh two models import is shared while one of them is held, even after the
// other was released (doomed, no Pump yet); once both are released it is doomed too, and an identical registration takes
// its identity over in a new slot.
TEST(StreamableTransient, AMeshALiveModelHoldsIsSharedWhileAnotherDoomedModelAlsoHoldsIt)
{
	CStreamableTestWorld world;
	CStreamableHandle mesh = Register(world, 10u, test::STestAssetTypes::BlobIndex, "sphere");
	const HAsset meshSlot = mesh.GetSlot();
	const SAssetId authored = world.Table.GetAssetId(meshSlot);
	const STransientImport imports[] = { { authored, meshSlot } };
	CStreamableHandle doomed =
		Register(world, 20u, test::STestAssetTypes::ModelIndex, ModelText("model a", { authored.Guid }), imports);
	CStreamableHandle live =
		Register(world, 21u, test::STestAssetTypes::ModelIndex, ModelText("model b", { authored.Guid }), imports);
	const HAsset doomedSlot = doomed.GetSlot();
	mesh.Release();
	doomed.Release();
	ASSERT_TRUE(world.Table.IsLive(doomedSlot)) << "no Pump: it waits in the zero queue";
	EXPECT_EQ(world.CountOf(meshSlot, ESlotCount::Private), 2u) << "both models still hold it";
	CStreamableHandle again = Register(world, 10u, test::STestAssetTypes::BlobIndex, "sphere");
	EXPECT_EQ(again.GetSlot(), meshSlot) << "held through the live model";
	again.Release();
	live.Release();   // both holders doomed now
	CStreamableHandle anew = Register(world, 10u, test::STestAssetTypes::BlobIndex, "sphere");
	EXPECT_NE(anew.GetSlot(), meshSlot) << "doomed: a new slot takes its identity over";
	world.Pump();
	EXPECT_FALSE(world.Table.IsLive(meshSlot));
	CStreamableHandle last = Register(world, 10u, test::STestAssetTypes::BlobIndex, "sphere");
	EXPECT_EQ(last.GetSlot(), anew.GetSlot());
	world.Handles.push_back(std::move(anew));
	world.Handles.push_back(std::move(last));
}

// The held test walks a chain of holders of any length (M9b decision 19): 24 transients, each importing the one before, with
// only the top one's handle left. Every one below it is held through the chain, so an identical registration of the bottom
// one, or of one in the middle, shares its slot; the top released, the whole chain is doomed and the bottom's identity is
// taken over. Seen failing with the walk bounded at 16 levels (the bottom one taken over while the chain still held it).
TEST(StreamableTransient, ATransientAtTheBottomOfALongChainOfHoldersIsSharedWhileItsTopIsHeld)
{
	CStreamableTestWorld world;
	constexpr uint32 Length = 24u;
	std::vector<CStreamableHandle> chain;
	std::vector<FString> texts;
	std::vector<std::vector<STransientImport>> imports;
	chain.push_back(Register(world, 1000u, test::STestAssetTypes::BlobIndex, "bottom"));
	texts.push_back(FString("bottom"));
	imports.emplace_back();
	for (uint32 i = 1u; i < Length; ++i)
	{
		const SAssetId below = world.Table.GetAssetId(chain.back().GetSlot());
		imports.push_back({ STransientImport { below, chain.back().GetSlot() } });
		texts.push_back(ModelText(FString::Format("link {}", i), { below.Guid }));
		chain.push_back(Register(world, 1000u + i, test::STestAssetTypes::ModelIndex, texts.back(), imports.back()));
		ASSERT_EQ(world.StateOf(chain.back().GetSlot()), EAssetState::Ready);
	}
	std::vector<HAsset> slots;
	for (CStreamableHandle& handle : chain)
	{
		slots.push_back(handle.GetSlot());
	}
	for (uint32 i = 0u; i + 1u < Length; ++i)
	{
		chain[i].Release();   // only the top's handle is left
	}
	CStreamableHandle bottom = Register(world, 1000u, test::STestAssetTypes::BlobIndex, "bottom");
	EXPECT_EQ(bottom.GetSlot(), slots[0]) << "held through 23 holders";
	const uint32 middle = Length / 2u;
	CStreamableHandle halfway =
		Register(world, 1000u + middle, test::STestAssetTypes::ModelIndex, texts[middle], imports[middle]);
	EXPECT_EQ(halfway.GetSlot(), slots[middle]);
	bottom.Release();
	halfway.Release();
	chain.back().Release();   // the top goes: every link is doomed
	CStreamableHandle anew = Register(world, 1000u, test::STestAssetTypes::BlobIndex, "bottom");
	EXPECT_NE(anew.GetSlot(), slots[0]) << "doomed: taken over";
	world.Handles.push_back(std::move(anew));
}

// The held test over a long holder list (M9b decision 19): a mesh many models import - as every material-less FromMesh's
// model imports the one default material - stays shared while any of them is held, through their frees in waves, oldest
// first, with a Pump after each (a freed holder is forgotten lazily: its handle goes stale, and the list is compacted once
// half of it names freed holders, so a free costs O(1) amortized); the last wave's Pump frees the mesh with its last model.
// Seen failing with the compaction dropping every holder (the mesh taken over while 24 models still held it).
TEST(StreamableTransient, AMeshManyModelsImportStaysSharedWhileAnyHoldsItThroughWavesOfFrees)
{
	CStreamableTestWorld world;
	CStreamableHandle mesh = Register(world, 10u, test::STestAssetTypes::BlobIndex, "sphere");
	const HAsset meshSlot = mesh.GetSlot();
	const SAssetId authored = world.Table.GetAssetId(meshSlot);
	const STransientImport imports[] = { { authored, meshSlot } };
	std::vector<CStreamableHandle> models;
	for (uint64 i = 0u; i < 64u; ++i)
	{
		models.push_back(Register(
			world, 100u + i, test::STestAssetTypes::ModelIndex,
			ModelText(FString::Format("model {}", i), { authored.Guid }), imports));
		ASSERT_TRUE(models.back().IsComplete());
	}
	mesh.Release();
	while (!models.empty())
	{
		models.erase(models.begin(), models.begin() + 8);   // the oldest holders released
		world.Pump();
		SCOPED_TRACE(FString::Format("{} models left", models.size()).CStr());
		CStreamableHandle again = Register(world, 10u, test::STestAssetTypes::BlobIndex, "sphere");
		if (models.empty())
		{
			EXPECT_FALSE(world.Table.IsLive(meshSlot)) << "freed with its last holder";
			EXPECT_NE(again.GetSlot(), meshSlot);
			continue;
		}
		EXPECT_EQ(world.CountOf(meshSlot, ESlotCount::Private), models.size());
		EXPECT_EQ(again.GetSlot(), meshSlot) << "held through the models still live";
	}
}

// A pin of M9a's behaviour (M9b [51]): a Pump-form model whose mesh import is a deduplicated Pump-form mesh still decoding.
// The model's request pins the import - one in-flight ref more, no walk: no id lookup finds a transient, so neither LOAD001 nor LOAD003 -
// and a wait on the model finalizes the mesh with it, both handles of the shared mesh completing in that wait.
TEST(StreamableTransient, APumpModelOverASharedMeshStillDecodingPinsItAndTurnsReadyWithIt)
{
	CStreamableTestWorld world;
	test::CLogCapture capture;
	CStreamableHandle first =
		Register(world, 10u, test::STestAssetTypes::BlobIndex, "sphere", {}, ETransientPublish::Pump);
	CStreamableHandle shared =
		Register(world, 10u, test::STestAssetTypes::BlobIndex, "sphere", {}, ETransientPublish::Pump);
	const HAsset meshSlot = first.GetSlot();
	ASSERT_EQ(shared.GetSlot(), meshSlot);
	ASSERT_FALSE(shared.IsComplete());
	const uint32 pinsBefore = world.CountOf(meshSlot, ESlotCount::InFlight);
	const SAssetId authored = world.Table.GetAssetId(meshSlot);
	const STransientImport imports[] = { { authored, meshSlot } };
	CStreamableHandle model = Register(
		world, 20u, test::STestAssetTypes::ModelIndex, ModelText("model", { authored.Guid }), imports,
		ETransientPublish::Pump);
	EXPECT_EQ(world.CountOf(meshSlot, ESlotCount::InFlight), pinsBefore + 1u) << "pinned, not walked";
	ASSERT_TRUE(model.WaitUntilComplete(10.0));
	EXPECT_FALSE(model.HasFailures());
	EXPECT_EQ(world.StateOf(meshSlot), EAssetState::Ready);
	EXPECT_TRUE(first.IsComplete() && shared.IsComplete()) << "the mesh's handles completed in the same wait";
	EXPECT_EQ(ModelOf(model.GetSlot()).Deps, std::vector<HAsset>({ meshSlot }));
	EXPECT_EQ(CountLines(capture, "LOAD001") + CountLines(capture, "LOAD003"), 0u);
	world.Handles.push_back(std::move(first));
	world.Handles.push_back(std::move(shared));
	world.Handles.push_back(std::move(model));
}

// M9b decision 19: a Pump-form registration that shares a slot still loading pins the slot's closure as it stands and walks
// none of it, so it starts nothing and moves no issue order. A catalog import whose build failed when the slot's own
// registration walked it stays Failed although its provider would build it now - no retry is asked for - and deterministic
// finalization completes both handles, the model finalized past its Failed import as its registration made it. Seen failing
// with the match walking the closure (the import restarted under the second request's later key, and deterministic
// finalization stopped at the model, waiting for it: neither handle completed).
TEST(StreamableTransient, APumpRegistrationSharingASlotStillLoadingRestartsNoImportAndMovesNoIssueOrder)
{
	CStreamableTestWorld world(SStreamableWorldDesc { .bProvider = true });
	const SAssetId64 broken = TestId(4u);
	world.AddAsset(broken, test::STestAssetTypes::BlobIndex, { "broken" });
	world.Provider.SetFailed(broken, "the test builder refuses it");
	world.Handles.push_back(world.Get().Request(std::span<const SAssetId64>(&broken, 1u)));
	ASSERT_TRUE(world.Handles.back().WaitUntilComplete(10.0));
	const HAsset brokenSlot = world.Handles.back().GetSlot();
	ASSERT_EQ(world.StateOf(brokenSlot), EAssetState::Failed);
	world.Engine().SetDeterministic(true, 0u);

	const STransientImport imports[] = { { SAssetId { TestGuid(4u), 0u }, brokenSlot } };
	const FString text = ModelText("model", { TestGuid(4u) });
	CStreamableHandle first =
		Register(world, 7u, test::STestAssetTypes::ModelIndex, text, imports, ETransientPublish::Pump);
	ASSERT_FALSE(first.IsComplete());
	ASSERT_EQ(world.StateOf(brokenSlot), EAssetState::Failed) << "its build still fails: not restarted";
	world.Provider.SetReady(broken);   // its provider would build it now
	const uint32 ensures = world.Provider.Ensures;
	CStreamableHandle second =
		Register(world, 7u, test::STestAssetTypes::ModelIndex, text, imports, ETransientPublish::Pump);
	EXPECT_EQ(second.GetSlot(), first.GetSlot()) << "shared while it still loads";
	EXPECT_EQ(world.StateOf(brokenSlot), EAssetState::Failed) << "pinned as it stands: not restarted";
	EXPECT_EQ(world.Provider.Ensures, ensures) << "no retry asked for";
	EXPECT_EQ(world.CountOf(brokenSlot, ESlotCount::InFlight), 2u) << "each request pins it";
	for (uint32 frame = 0u; frame < 20u && !(first.IsComplete() && second.IsComplete()); ++frame)
	{
		world.Pump();
	}
	ASSERT_TRUE(first.IsComplete() && second.IsComplete()) << "deterministic finalization completed both";
	EXPECT_EQ(world.StateOf(first.GetSlot()), EAssetState::Ready);
	EXPECT_EQ(ModelOf(first.GetSlot()).Deps, std::vector<HAsset>({ brokenSlot })) << "finalized past its Failed import";
	EXPECT_EQ(world.StateOf(brokenSlot), EAssetState::Failed);
	world.Handles.push_back(std::move(first));
	world.Handles.push_back(std::move(second));
}


// ---------------- After a module reload ----------------


namespace
{
// A transient model over a transient mesh over an asset with a file, every payload of a module's type (each test model names
// what it imports): only the model has a handle, so each of the other two is held by the one over it alone.
struct SHeldChain
{
	explicit SHeldChain (CStreamableTestWorld& World, reflect::TypeId Type)
	{
		const SAssetId64 id = TestId(1u);
		World.AddAsset(id, test::STestAssetTypes::BlobIndex, { "file" }, EChunkCodec::None, Type);
		CStreamableHandle file = World.Get().Request(std::span<const SAssetId64>(&id, 1u), ELoadPriority::High);
		EXPECT_TRUE(file.WaitUntilComplete(10.0));
		File = file.GetSlot();
		const STransientImport ofFile[] = { { SAssetId { TestGuid(1u), 0u }, File } };
		CStreamableHandle mesh = Register(
			World, 1u, test::STestAssetTypes::ModelIndex, ModelText("mesh", { TestGuid(1u) }), ofFile,
			ETransientPublish::Now, Type);
		Mesh = mesh.GetSlot();
		const SAssetId authored = World.Table.GetAssetId(Mesh);
		const STransientImport ofMesh[] = { { authored, Mesh } };
		Handle = Register(
			World, 2u, test::STestAssetTypes::ModelIndex, ModelText("model", { authored.Guid }), ofMesh,
			ETransientPublish::Now, Type);
		Model = Handle.GetSlot();
		file.Release();
		mesh.Release();
		World.Pump();
		World.Pump();
		EXPECT_EQ(World.StateOf(File), EAssetState::Ready);
		EXPECT_EQ(World.StateOf(Mesh), EAssetState::Ready);
		EXPECT_EQ(World.StateOf(Model), EAssetState::Ready);
	}

	CStreamableHandle Handle;   // the model's
	HAsset File;
	HAsset Mesh;
	HAsset Model;
};
}


// The chain above across a reload: all three load again in the slots they had, each once and after what it imports, and
// publish Reloaded with the next content version; in deterministic streaming too, where a load keyed after a slot that waits
// for it would never be reached. Nothing is read for the transients, and nothing is logged.
TEST(StreamableTransientBarrier, AHeldTransientLoadsAgainAfterItsImportsWhichOnlyItHeld)
{
	for (const bool bDeterministic : { false, true })
	{
		SCOPED_TRACE(bDeterministic ? "deterministic" : "interactive");
		test::CScopedTestTypes types { test::TypeDescOf<test::STestBlob>() };
		ASSERT_TRUE(types.IsRegistered());
		const reflect::TypeId type = test::CScopedTestTypes::Find<test::STestBlob>();
		CStreamableTestWorld world;
		SHeldChain chain(world, type);
		world.Engine().SetDeterministic(bDeterministic, 1u);
		std::vector<HAsset> finalized;
		const auto record = [&] (const SFinalizeContext& Context)
		{
			for (const HAsset slot : { chain.File, chain.Mesh, chain.Model })
			{
				if (world.Table.GetId64(slot) == Context.Id)
				{
					finalized.push_back(slot);
				}
			}
		};
		world.Types.Blob.FinalizeHook = record;
		world.Types.Model.FinalizeHook = record;
		const uint64 reads = world.Fake.GetIssuedGroupCount();
		test::CLogCapture capture;

		types.Release();
		for (const HAsset slot : { chain.File, chain.Mesh, chain.Model })
		{
			ASSERT_EQ(world.StateOf(slot), EAssetState::Unbound);
		}
		test::CScopedTestTypes again { test::TypeDescOf<test::STestBlob>() };
		ASSERT_TRUE(again.IsRegistered());
		world.Engine().OnModuleLoaded();
		uint32 reloaded = 0u;
		for (uint32 frame = 0u; frame < 200u && reloaded < 3u; ++frame)
		{
			(void)world.Get().PumpUntil(
				[&] { return bDeterministic || world.StateOf(chain.Model) == EAssetState::Ready; }, 10.0);
			world.Pump();
			for (const SStreamableChange& change : world.Get().GetChanges())
			{
				reloaded += change.Change == EAssetChange::Reloaded && change.ContentVersion == 2u ? 1u : 0u;
			}
		}
		EXPECT_EQ(reloaded, 3u);
		EXPECT_EQ(finalized, (std::vector<HAsset> { chain.File, chain.Mesh, chain.Model }));
		for (const HAsset slot : { chain.File, chain.Mesh, chain.Model })
		{
			EXPECT_EQ(world.StateOf(slot), EAssetState::Ready);
		}
		ASSERT_EQ(world.StateOf(chain.Model), EAssetState::Ready);
		EXPECT_EQ(ModelOf(chain.Model).Deps, std::vector<HAsset>({ chain.Mesh }));
		EXPECT_EQ(ModelOf(chain.Mesh).Deps, std::vector<HAsset>({ chain.File }));
		EXPECT_EQ(world.TextOf(chain.File), "file");
		EXPECT_EQ(world.CountOf(chain.Mesh, ESlotCount::Private), 1u);
		EXPECT_EQ(world.CountOf(chain.File, ESlotCount::Private), 1u);
		EXPECT_EQ(world.CountOf(chain.Model, ESlotCount::InFlight), 0u);
		EXPECT_EQ(world.Fake.GetIssuedGroupCount(), reads + 1u) << "the file alone";
		EXPECT_EQ(CountLines(capture, "LOAD001"), 0u);
		world.Types.Blob.FinalizeHook = nullptr;
		world.Types.Model.FinalizeHook = nullptr;

		chain.Handle.Release();
		world.Pump();
		EXPECT_FALSE(world.Table.IsLive(chain.Model));
		EXPECT_FALSE(world.Table.IsLive(chain.Mesh));
		EXPECT_EQ(world.CountOf(chain.File, ESlotCount::Private), 0u);
	}
}

// The chain released while its module is away: the resume frees all three and loads nothing.
TEST(StreamableTransientBarrier, ATransientReleasedWhileUnboundGoesAtTheResumeWithWhatItHeld)
{
	test::CScopedTestTypes types { test::TypeDescOf<test::STestBlob>() };
	ASSERT_TRUE(types.IsRegistered());
	CStreamableTestWorld world;
	SHeldChain chain(world, test::CScopedTestTypes::Find<test::STestBlob>());
	const uint64 reads = world.Fake.GetIssuedGroupCount();
	test::CLogCapture capture;
	types.Release();
	chain.Handle.Release();
	test::CScopedTestTypes again { test::TypeDescOf<test::STestBlob>() };
	ASSERT_TRUE(again.IsRegistered());
	world.Engine().OnModuleLoaded();
	world.Pump();
	EXPECT_FALSE(world.Table.IsLive(chain.Model));
	EXPECT_FALSE(world.Table.IsLive(chain.Mesh));
	EXPECT_FALSE(world.Table.IsLive(chain.File));
	EXPECT_EQ(world.Fake.GetIssuedGroupCount(), reads);
	EXPECT_EQ(CountLines(capture, "LOAD001"), 0u);
}

// A module loads without the type, then with it again. After the first load the transient cannot come back, so it lets its
// import go, and nothing else holds that. After the second the import is made again from the catalog, in a new slot the
// transient's payload names; when the project has the asset no more, the transient stays Unbound. Either way one LOAD001,
// the first load's, says it.
TEST(StreamableTransientBarrier, AnImportFreedWhileTheTypeWasGoneIsMadeAgainFromTheCatalogOrTheTransientStaysUnbound)
{
	for (const bool bRemoved : { false, true })
	{
		SCOPED_TRACE(bRemoved ? "the import's asset removed" : "the import's asset there");
		test::CScopedTestTypes types { test::TypeDescOf<test::STestBlob>() };
		ASSERT_TRUE(types.IsRegistered());
		const reflect::TypeId type = test::CScopedTestTypes::Find<test::STestBlob>();
		CStreamableTestWorld world;
		const SAssetId64 id = TestId(1u);
		world.AddAsset(id, test::STestAssetTypes::BlobIndex, { "file" }, EChunkCodec::None, type);
		CStreamableHandle file = world.Get().Request(std::span<const SAssetId64>(&id, 1u), ELoadPriority::High);
		ASSERT_TRUE(file.WaitUntilComplete(10.0));
		const HAsset fileSlot = file.GetSlot();
		const STransientImport imports[] = { { SAssetId { TestGuid(1u), 0u }, fileSlot } };
		CStreamableHandle model = Register(
			world, 1u, test::STestAssetTypes::ModelIndex, ModelText("model", { TestGuid(1u) }), imports,
			ETransientPublish::Now, type);
		const HAsset slot = model.GetSlot();
		file.Release();
		world.Pump();
		test::CLogCapture capture;

		types.Release();
		world.Engine().OnModuleLoaded();
		world.Pump();
		EXPECT_EQ(world.StateOf(slot), EAssetState::Unbound);
		EXPECT_FALSE(world.Table.IsLive(fileSlot)) << "let go: nothing says that the type comes back";
		EXPECT_EQ(CountLines(capture, "its type is gone after the module load"), 1u);
		if (bRemoved)
		{
			world.Catalog.Remove(id);
		}
		test::CScopedTestTypes again { test::TypeDescOf<test::STestBlob>() };
		ASSERT_TRUE(again.IsRegistered());
		world.Engine().OnModuleLoaded();
		if (bRemoved)
		{
			world.Pump();
			EXPECT_EQ(world.StateOf(slot), EAssetState::Unbound);
		}
		else
		{
			ASSERT_TRUE(WaitFor(world, [&] { return world.StateOf(slot) == EAssetState::Ready; }));
			const HAsset made = world.Table.Find(id);
			ASSERT_TRUE(world.Table.IsLive(made));
			EXPECT_NE(made, fileSlot);
			EXPECT_EQ(world.StateOf(made), EAssetState::Ready);
			EXPECT_EQ(ModelOf(slot).Deps, std::vector<HAsset>({ made }));
			EXPECT_EQ(world.CountOf(made, ESlotCount::Private), 1u);
			const STransientImport ofMade[] = { { SAssetId { TestGuid(1u), 0u }, made } };
			const CStreamableHandle same = Register(
				world, 1u, test::STestAssetTypes::ModelIndex, ModelText("model", { TestGuid(1u) }), ofMade,
				ETransientPublish::Now, type);
			EXPECT_EQ(same.GetSlot(), slot) << "a registration over the import it has now is identical";
		}
		EXPECT_EQ(CountLines(capture, "LOAD001"), 1u);
	}
}

// An asset removed while its module was away, its slot still there and held by a transient alone: the transient does not turn
// Ready over what can never load again. It stays Unbound, the one LOAD001 says why, and it lets the slot go. With the asset
// back at a later load both come back.
TEST(StreamableTransientBarrier, ATransientOverAnAssetRemovedDuringTheReloadStaysUnbound)
{
	test::CScopedTestTypes types { test::TypeDescOf<test::STestBlob>() };
	ASSERT_TRUE(types.IsRegistered());
	const reflect::TypeId type = test::CScopedTestTypes::Find<test::STestBlob>();
	CStreamableTestWorld world;
	const SAssetId64 id = TestId(1u);
	world.AddAsset(id, test::STestAssetTypes::BlobIndex, { "file" }, EChunkCodec::None, type);
	CStreamableHandle file = world.Get().Request(std::span<const SAssetId64>(&id, 1u), ELoadPriority::High);
	ASSERT_TRUE(file.WaitUntilComplete(10.0));
	const HAsset fileSlot = file.GetSlot();
	const STransientImport imports[] = { { SAssetId { TestGuid(1u), 0u }, fileSlot } };
	const CStreamableHandle model = Register(
		world, 1u, test::STestAssetTypes::ModelIndex, ModelText("model", { TestGuid(1u) }), imports,
		ETransientPublish::Now, type);
	const HAsset slot = model.GetSlot();
	file.Release();
	world.Pump();
	test::CLogCapture capture;

	types.Release();
	ASSERT_EQ(world.StateOf(fileSlot), EAssetState::Unbound);
	world.Catalog.Remove(id);
	test::CScopedTestTypes again { test::TypeDescOf<test::STestBlob>() };
	ASSERT_TRUE(again.IsRegistered());
	world.Engine().OnModuleLoaded();
	(void)world.Get().PumpUntil([&] { return world.StateOf(slot) == EAssetState::Ready; }, 0.2);
	world.Pump();
	EXPECT_EQ(world.StateOf(slot), EAssetState::Unbound);
	EXPECT_FALSE(world.Table.IsLive(fileSlot));
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u);
	EXPECT_EQ(CountLines(capture, "an asset it refers to is gone after the module load"), 1u);

	world.AddAsset(id, test::STestAssetTypes::BlobIndex, { "file" }, EChunkCodec::None, type);
	world.Engine().OnModuleLoaded();
	EXPECT_TRUE(WaitFor(world, [&] { return world.StateOf(slot) == EAssetState::Ready; }));
	const HAsset made = world.Table.Find(id);
	EXPECT_EQ(world.StateOf(made), EAssetState::Ready);
	EXPECT_EQ(world.CountOf(made, ESlotCount::Private), 1u);
}

// A Pump registration identical to a held slot that is Unbound - the module's types are registered again, its load not yet
// announced - brings the slot back and shares it: it loads as any Pump one does, one decode and one Finalize for both
// handles, and the announcement starts nothing more.
TEST(StreamableTransientBarrier, AnIdenticalPumpRegistrationBringsAnUnboundTransientBack)
{
	test::CScopedTestTypes types { test::TypeDescOf<test::STestBlob>() };
	ASSERT_TRUE(types.IsRegistered());
	const reflect::TypeId type = test::CScopedTestTypes::Find<test::STestBlob>();
	CStreamableTestWorld world;
	CStreamableHandle first =
		Register(world, 1u, test::STestAssetTypes::BlobIndex, "pumped", {}, ETransientPublish::Pump, type);
	ASSERT_TRUE(first.WaitUntilComplete(10.0));
	const HAsset slot = first.GetSlot();
	world.Types.ResetCounters();
	test::CLogCapture capture;
	types.Release();
	world.Pump();   // a frame without the module
	ASSERT_EQ(world.StateOf(slot), EAssetState::Unbound);
	test::CScopedTestTypes again { test::TypeDescOf<test::STestBlob>() };
	ASSERT_TRUE(again.IsRegistered());
	CStreamableHandle second =
		Register(world, 1u, test::STestAssetTypes::BlobIndex, "pumped", {}, ETransientPublish::Pump, type);
	EXPECT_EQ(second.GetSlot(), slot);
	EXPECT_FALSE(second.IsComplete()) << "it decodes on a worker";
	world.Engine().OnModuleLoaded();
	ASSERT_TRUE(second.WaitUntilComplete(10.0));
	EXPECT_EQ(world.StateOf(slot), EAssetState::Ready);
	EXPECT_EQ(world.TextOf(slot), "pumped");
	EXPECT_EQ(assets::detail::GetContentVersion(slot), 2u);
	EXPECT_EQ(world.Types.Blob.Decodes, 1u);
	EXPECT_EQ(world.Types.Blob.Finalizes, 1u);
	EXPECT_EQ(CountLines(capture, "LOAD001"), 0u);
	EXPECT_EQ(CountLines(capture, "transient identity collision"), 0u);
	world.Handles.push_back(std::move(first));
	world.Handles.push_back(std::move(second));
}


namespace
{
// The core release listener's step for asset types: a module's go at its release.
class CReleaseAssetTypes final : public platform::IModuleReleaseListener
{
public:
	explicit CReleaseAssetTypes (CAssetTypeRegistry& InRegistry)
		: Registry(InRegistry)
	{
		bAdded = platform::AddModuleReleaseListener(*this);
	}

	virtual ~CReleaseAssetTypes () override { (void)platform::RemoveModuleReleaseListener(*this); }

	virtual void OnModuleRelease (platform::EModuleReleasePhase Phase, const platform::SModuleImage& Image) override
	{
		if (Phase == platform::EModuleReleasePhase::ReleaseModule)
		{
			Registry.ReleaseModule(Image);
		}
	}

	bool bAdded = false;

private:
	CAssetTypeRegistry& Registry;
};
}


// A transient of a module's own asset type, registered again with the same content once the module registered that type anew
// and before the load is announced: the slot loads at once through the new object. Its record still names the stand-in every
// slot of a released type gets.
TEST(StreamableTransientBarrier, AnIdenticalRegistrationLoadsThroughTheAssetTypeTheModuleRegisteredAgain)
{
	test::CTestAssetType before { test::CTestAssetType::EKind::Blob, "Test.ModuleBlob" };
	test::CTestAssetType rebuilt { test::CTestAssetType::EKind::Blob, "Test.ModuleBlob" };
	CStreamableTestWorld world;
	CAssetTypeRegistry& registry = world.Types.Registry;
	const CReleaseAssetTypes release(registry);
	ASSERT_TRUE(release.bAdded);
	test::CScopedTestTypes module { test::TypeDescOf<test::STestBlob>() };
	const EAssetTypeIndex index = registry.RegisterModuleType(before.GetInfoRef(), module.GetContext());
	ASSERT_NE(index, EAssetTypeIndex::Invalid);
	const CStreamableHandle first = Register(world, 1u, index, "bytes");
	const HAsset slot = first.GetSlot();
	ASSERT_EQ(world.StateOf(slot), EAssetState::Ready);
	test::CLogCapture capture;

	module.Release();
	world.Pump();   // a frame without the module
	ASSERT_EQ(world.StateOf(slot), EAssetState::Unbound);
	test::CScopedTestTypes again { test::TypeDescOf<test::STestBlob>() };
	ASSERT_EQ(registry.RegisterModuleType(rebuilt.GetInfoRef(), again.GetContext()), index);
	const CStreamableHandle second = Register(world, 1u, index, "bytes");
	EXPECT_EQ(second.GetSlot(), slot);
	EXPECT_EQ(world.StateOf(slot), EAssetState::Ready);
	EXPECT_EQ(rebuilt.Decodes, 1u);
	EXPECT_EQ(rebuilt.Finalizes, 1u);
	if (world.StateOf(slot) == EAssetState::Ready)
	{
		EXPECT_EQ(world.TextOf(slot), "bytes");
	}
	world.Engine().OnModuleLoaded();
	world.Pump();
	EXPECT_EQ(rebuilt.Decodes, 1u) << "the announcement starts nothing more";
	EXPECT_EQ(assets::detail::GetContentVersion(slot), 2u);
	EXPECT_EQ(CountLines(capture, "LOAD001"), 0u);
}

// A Now registration that ends the load a module reload started, between two steps of that load's Finalize: what the first
// step had made is unloaded, once, and the slot is Ready on return with a payload of its own.
TEST(StreamableTransientBarrier, AnIdenticalNowRegistrationUnloadsWhatTheLoadItEndsHadHalfMade)
{
	test::CScopedTestTypes types { test::TypeDescOf<test::STestBlob>() };
	ASSERT_TRUE(types.IsRegistered());
	const reflect::TypeId type = test::CScopedTestTypes::Find<test::STestBlob>();
	CStreamableTestWorld world;
	test::CTestAssetType& stepped = world.Types.Continue;
	stepped.ContinueSteps = 2u;
	const CStreamableHandle first =
		Register(world, 1u, test::STestAssetTypes::ContinueIndex, "whole", {}, ETransientPublish::Now, type);
	const HAsset slot = first.GetSlot();
	ASSERT_EQ(world.StateOf(slot), EAssetState::Ready);

	types.Release();
	stepped.ResetCounters();
	const test::CScopedTestTypes again { test::TypeDescOf<test::STestBlob>() };
	ASSERT_TRUE(again.IsRegistered());
	world.Engine().OnModuleLoaded();
	ASSERT_TRUE(WaitFor(world, [&] { return stepped.Finalizes == 1u; }));
	ASSERT_EQ(world.StateOf(slot), EAssetState::Finalizing) << "one step of three";
	const uint32 unloads = stepped.Unloads;

	const CStreamableHandle second =
		Register(world, 1u, test::STestAssetTypes::ContinueIndex, "whole", {}, ETransientPublish::Now, type);
	EXPECT_EQ(second.GetSlot(), slot);
	ASSERT_EQ(world.StateOf(slot), EAssetState::Ready);
	EXPECT_EQ(world.TextOf(slot), "whole");
	EXPECT_EQ(stepped.Unloads - unloads, 1u) << "the half-made payload";
	EXPECT_EQ(stepped.Finalizes, 4u) << "one step of the ended load, three of this one";
	world.Pump();
	EXPECT_EQ(stepped.Unloads - unloads, 1u) << "and nothing else";
	EXPECT_EQ(assets::detail::GetContentVersion(slot), 2u);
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

const bool bNowInFinalizeRegistered =
	test::RegisterChildMode("streamable-now-transient-in-finalize", &RunNowTransientInFinalize);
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

const bool bTransientInScopeRegistered =
	test::RegisterChildMode("streamable-transient-in-no-transient-scope", &RunTransientInNoTransientScope);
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
	EXPECT_TRUE(errors.Contains("SNoTransientScope \"Test.Outer\""))
		<< "names the innermost open scope: " << errors.CStr();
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

	[[nodiscard]] virtual FStringLiteral GetName () const override { return "Test.DependencyPool"; }
	[[nodiscard]] virtual uint64 GetBudgetBytes () const override { return Budget; }
	[[nodiscard]] virtual uint64 GetResidentBytes () const override { return Resident; }
	virtual void TickCpu (const SResidencyContext& /*Context*/) override {}
	virtual uint64 Trim (uint64 /*BytesToFree*/, ETrimReason /*Reason*/) override { return 0u; }
	[[nodiscard]] virtual bool IsIdle () const override { return true; }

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
TEST(
	StreamableTransient, ACachedOwnerWhosePayloadNamesAnEvictedSlotLoadsAgainInItsOwnSlotWhileAnIdOnlyOneRevivesInPlace)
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
	EXPECT_EQ(world.Types.Model.Unloads, 0u)
		<< "its old payload outlives the request's walk and its nested wait (§8.3, §8.11)";
	ASSERT_EQ(world.Types.Model.Destroyed, 0u);
	EXPECT_EQ(before->Deps, std::vector<HAsset>({ oldMesh })) << "read through the raw pointer taken before";
	const HAsset newMesh = world.Table.Find(mesh);
	ASSERT_TRUE(newMesh.IsValid());
	EXPECT_NE(newMesh, oldMesh);
	EXPECT_EQ(world.StateOf(ownerSlot), EAssetState::Ready);
	EXPECT_EQ(ModelOf(ownerSlot).Deps, std::vector<HAsset>({ newMesh }))
		<< "the handle in its payload is the mesh's new slot";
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
	world.Catalog.Add(
		owner, test::STestAssetTypes::ModelIndex, reflect::InvalidTypeId,
		FString::Format("/Project/Test/{:016x}", owner.Value));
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
	ASSERT_EQ(world.StateOf(ownerSlot), EAssetState::Cached)
		<< "held since this Pump's revival: Cached until a walk reaches it";
	world.Types.Model.ResetCounters();

	CStreamableHandle again = world.Get().Request(std::span<const SAssetId64>(&owner, 1u));
	ASSERT_TRUE(again.WaitUntilComplete(10.0));
	EXPECT_FALSE(again.HasFailures());
	const HAsset otherSlot = world.Table.Find(other);
	ASSERT_TRUE(otherSlot.IsValid()) << "the dependency its record lists now was walked";
	EXPECT_EQ(world.StateOf(otherSlot), EAssetState::Ready);
	EXPECT_EQ(world.StateOf(ownerSlot), EAssetState::Ready);
	EXPECT_EQ(ModelOf(ownerSlot).Deps, std::vector<HAsset>({ otherSlot }))
		<< "the handle in its payload is the new mesh's slot";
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
		ASSERT_TRUE(WaitFor(world, [&]
		{
			world.Fake.CompleteAll();
			return first.IsComplete();
		}));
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
		EXPECT_EQ(world.TextOf(ownerSlot), "Test.Model:loading")
			<< "its reload started: the payload it published retired";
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
		ASSERT_TRUE(WaitFor(world, [&]
		{
			world.Fake.CompleteAll();
			return first.IsComplete();
		}));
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
	ASSERT_TRUE(WaitFor(world, [&]
	{
		world.Fake.CompleteAll();
		return again.IsComplete();
	}));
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
	CStreamableHandle transient = Register(
		world, 1u, test::STestAssetTypes::ModelIndex, ModelText("model", { TestGuid(2u) }), imports,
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


// ---------------- M9b: registrations over budget ----------------

// A pin of M9a's behaviour (M9b [51]), before and after L: a transient registration while CpuData or the pool its type
// charges (CDependencyPool, as GpuGeometry is a mesh's) is over budget is neither held by admission nor logged as an overrun
// - its request is admitted before it holds an entry - at Normal and at High, in either form, and so is a registration that
// shares a slot.
TEST(StreamableTransient, ARegistrationWhileAPoolIsOverBudgetIsNeitherHeldNorLoggedAsAnOverrun)
{
	CDependencyPool pool;
	CStreamableTestWorld world;
	pool.Attach(world.Types.Blob);
	world.Engine().RegisterPool(pool);
	const SAssetId64 filler = TestId(1u);
	world.AddAsset(filler, test::STestAssetTypes::ModelIndex, { "filler model" });   // the model type names no pool: CpuData
	world.Handles.push_back(world.Get().Request(std::span<const SAssetId64>(&filler, 1u), ELoadPriority::High));
	ASSERT_TRUE(world.Handles.back().WaitUntilComplete(10.0));
	world.Handles.push_back(Register(world, 1u, test::STestAssetTypes::BlobIndex, "charged to the pool"));
	ASSERT_EQ(pool.Resident, CDependencyPool::ChargePerSlot);
	CCpuDataPool& cpu = GetCpuDataPool(world.Get());
	ASSERT_GT(cpu.GetResidentBytes(), 0u);
	cpu.SetBudgetBytes(cpu.GetResidentBytes() - 1u);
	pool.Budget = 0u;
	ASSERT_TRUE(cpu.IsOverBudget());
	ASSERT_GT(pool.GetResidentBytes(), pool.GetBudgetBytes());

	test::CLogCapture capture;
	const uint64 waits = world.Get().GetStats().AdmissionWaitsTotal;
	uint64 params = 10u;
	for (const ETransientPublish publish : { ETransientPublish::Now, ETransientPublish::Pump })
	{
		for (const ELoadPriority priority : { ELoadPriority::Normal, ELoadPriority::High })
		{
			for (const EAssetTypeIndex type : { test::STestAssetTypes::BlobIndex, test::STestAssetTypes::ModelIndex })
			{
				SCOPED_TRACE(FString::Format(
					"{} {} {}", publish == ETransientPublish::Now ? "Now" : "Pump",
					priority == ELoadPriority::High ? "High" : "Normal",
					type == test::STestAssetTypes::BlobIndex ? "pool" : "CpuData").CStr());
				const auto registerOne = [&] (uint64 Params)
				{
					SAssetHeapBlock bytes =
						world.Heap.Allocate(5u, 16u, SAssetHeapTag { EAssetHeapClass::Test, 0u, 0u });
					std::memcpy(bytes.GetData(), "bytes", 5u);
					return world.Engine().RegisterTransient(
						SDerivedIdentity { "Test.Transient", Params }, type, reflect::InvalidTypeId,
						std::span<const SAssetHeapBlock>(&bytes, 1u), {}, publish, priority);
				};
				CStreamableHandle first = registerOne(params);
				CStreamableHandle second = registerOne(params);
				++params;
				EXPECT_EQ(second.GetSlot(), first.GetSlot()) << "shared";
				ASSERT_TRUE(first.WaitUntilComplete(10.0));
				ASSERT_TRUE(second.WaitUntilComplete(10.0));
				EXPECT_EQ(world.StateOf(first.GetSlot()), EAssetState::Ready);
				EXPECT_EQ(world.Get().GetStats().AdmissionWaiting, 0u);
				world.Handles.push_back(std::move(first));
				world.Handles.push_back(std::move(second));
			}
		}
	}
	EXPECT_EQ(world.Get().GetStats().AdmissionWaitsTotal, waits) << "never held by admission";
	EXPECT_EQ(CountLines(capture, "is over its budget"), 0u) << "never logged as an overrun";
}
