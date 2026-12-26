// The GpuGeometry pool (Graphics/Render/Scene/GpuGeometryPool.h; AssetManager-Design §8.5-§8.7, §8.9, §9.1; M9a decisions
// 22-28, 30, 33; piece R9a), over CFakeGeometryDevice (Graphics/FakeGeometryDevice.h), the real CIoDispatcher and
// CFakeIoBackend, whose buffer writes land in the device's CFakeGpuBuffers, behind a gate of the test's own that records
// every write it is asked for and can deliver a batch's reports in a seeded order, or hold them, or turn them into
// refusals. Owners are slots of a small CSlotTable the test makes current, so ContentVersions, debug names, the referrer
// chain and a slot index reused under a new generation are the real table's. Every wait is bounded: the pool's own wait by
// WaitSeconds through the dev seam (decision 26's 30 s without it), shortened to SeamSeconds only for a tick whose batch
// the test holds, so a tick that must publish never times out on a loaded machine; the gate's and the drain's by
// WaitSeconds. Invariants:
// - Uses (decision 25): buffers are created at the first GPU tick after a mesh's first use, in use order, each at exactly
//   its stream's size; an admitted mesh nobody uses gets none (the hidden portal); one batch a tick, one group a mesh.
// - Coverage (decision 28): a stream above the backend's GetMaxReadBytes() is split at increasing offsets, and for every
//   buffer the writes cover [0, size) exactly, none of size 0 or above the max; Publish sees every byte of every stream
//   (its fence reached, its buffers' bytes the source's): it is called only after the last write of its mesh reported.
// - Publication (decision 26): in the tick that issued, in use order, in deterministic and interactive mode alike; 100
//   seeded runs whose reports arrive in a seeded order publish the use order every time.
// - Failure: a failed or refused group, and buffers that cannot be created (or lack a native resource for I/O), fail their
//   mesh alone (one LOAD001 line naming it and the model whose mesh it is), with no write issued for buffers never made;
//   its neighbours publish, its buffers are released and it is not written again before a replacement, which publishes.
// - Use counts (M9b decisions 4 and 8): the last RemoveGpuUse keeps the published buffers charged ("kept", with the tick of
//   that call), and a new use re-uses them with no create and no write; released by the LRU (Trim), they go at the next tick
//   (Destroy, behind the frame's fence) and a new use writes again from the same CPU blocks; a second use and a replacement
//   keep the count and write one set each, the replaced set released; a use that comes back while a late batch is written
//   but not yet published keeps it, and it publishes; a version whose last use went while its write was in flight
//   publishes, then is kept with that call's tick, and a replacement's Admit releases a kept version (it is stale) and
//   stays unwritten until a use asks for it.
// - Unknown owners and stale generations are no-ops for AddGpuUse, RemoveGpuUse, ReleaseBlas, GetBuffers and
//   GetSlotState; Remove with a write in flight releases only after its report; the ABA: a slot index reused by mesh B
//   while mesh A's write is in flight: A's report publishes nothing, B publishes its own bytes, A's buffers go after it.
// - A barrier's cancel puts an owner's newest version back in the queue with its buffers kept, and releases a current
//   version that a replacement admitted meanwhile superseded (an empty replacement included): no group writes it.
// - Replacement (decision 33): the old version stays published until the new one publishes; a replacement with another
//   section count, held and then refused, leaves the old sections and buffers published (LOAD001 once); a superseded
//   replacement, queued or in flight, leaks no buffer and no block reference; CancelReplacement keeps what is published,
//   and writes the current version when the replacement had stood in for its write; a replacement admitted before its
//   payload swap (a Wait-scope Pump's shadow) is written only after the swap, so it publishes under the slot's new
//   ContentVersion, and a shadow discarded unswapped is dropped unpublished. IsCopyCurrent (M9a amendment G4's reload
//   cutoff) is false from a failed first or replacement write, and from the cancel of a replacement that superseded the
//   swapped-in payload's pending version, until another replacement is admitted; true otherwise. A failed write counts
//   from its batch's report on, before a tick takes the report in (the cutoff judges in a full Pump's step 3, the pool
//   takes reports in at its step 8 or the GPU tick).
// - Empty meshes: used with no Create, no write, null buffers and no BLAS; an empty replacement takes the buffers away.
// - BLAS (decision 30; M9b decisions 15, 16, 18): a record per (mesh, published version, per-section opacity), built once by
//   ServeBlasQueue (EnsureBlas only finds or queues it) and again for each new key, its opacity flags and section count the
//   build's; the models that ask for one key share its record (one build, one entry, released with the last of them; a
//   mesh replacement rebuilds each record once, whatever its model count; Remove(mesh) releases every record over it;
//   unequal opacity, even under one signature, is another record); a model whose key changes names no BLAS until its new
//   record is built; compaction once per record, at its build's frame + MaxFramesInFlight + 1, in the order the records were
//   made; the pool is not idle while a record waits in the queue, and idle once it is built and while a compaction is
//   pending; a hidden model asks for nothing, so a mesh published for its kept use leaves the pool idle; a failed build logs
//   once (saying its model is drawn but not ray traced: M9b decision 17, which replaced G4-11's "not drawn"), is not built
//   again for the same key and holds up no idle.
// - G3-5: a replacement whose first write fails leaves the version drawn reporting its own payload's ContentVersion.
// - Detach: the drain waits for the batch in flight, refuses a late Admit, and ReleaseAll leaves no batch, buffer set or
//   BLAS (placed ranges are the nvrhi device side's: GpuGeometryPoolGpuTest's); a batch never reported counts one timeout
//   with one line after the seam's bound, publishes nothing, shows in the wait figures and publishes once it reports.
// - Charges and stats follow every step (decision 23: each buffer's size rounded up to GpuBufferPlacementAlignment while
//   published; dropped synchronously in Remove); BlasBytes stays out of GetResidentBytes(). The charge is also the owner
//   slot's GpuGeometry column while published, 0 again whenever it drops (G4-7).
// - M9b's S0: the dev budget seam (decision 14) replaces the budget, which assets::IsOverBudget then reads, and 0 restores
//   ComputeGpuPoolBudgets' Geometry, moving no charge, and over it a used mesh is never released (nothing kept: KeptBytes
//   and LruReleases 0; BlasQueued 0 with nothing queued, BlasDeferred 0 until K2); FindBlas (decision 16) names the entry
//   of the record a model names once it is built and null for a model with none (never asked, failed, released, a new
//   occupant of its slot index), building and releasing nothing.
// The fake device's Violations and the fake backend's ViolationCount() stay 0 throughout (no source freed early, no write
// into released buffers, no BLAS over unpublished buffers). Headless builds compile no pool.
#include <gtest/gtest.h>

#if !defined(FRT_HEADLESS)

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <thread>
#include <unordered_map>
#include <vector>

#include "TestCommon.h"
#include "Graphics/FakeGeometryDevice.h"
#include "Log/LogCapture.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Runtime/EvictionOrder.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Types/MeshType.h"
#include "BuildConfig.h"
#include "Graphics/Render/RenderContext.h"
#include "Graphics/Render/RHI/GpuHeapAllocator.h"
#include "Graphics/Render/RHI/RHIConstants.h"
#include "Graphics/Render/Scene/GpuGeometryPool.h"
#include "Jobs/WorkerPool.h"

using namespace frt;
using namespace frt::assets;
using frt::graphics::CGpuGeometryPool;
using frt::graphics::EGeometryStream;
using frt::graphics::SBlasEntry;
using frt::graphics::SBlasInputs;
using frt::graphics::SGeometryBuffers;
using frt::test::CFakeGeometryDevice;
using frt::test::CFakeGpuBuffer;
using frt::test::CFakeIoBackend;
using frt::test::MakeSyntheticMesh;
using frt::test::SSyntheticMesh;
using EOp = frt::test::CFakeGeometryDevice::EOp;


namespace
{
constexpr double WaitSeconds = 10.0;
// The dev seam's bound on a batch's report (decision 26's 30 s shortened), as the brief's timeout case asks.
constexpr double SeamSeconds = 0.05;


// The dispatcher's chunk source: the pool's writes come from memory, so nothing resolves.
class CNoChunkSource final : public IChunkSource
{
public:
	virtual bool Resolve (const SIoChunkId& /*Id*/, SIoChunkLocation& /*Out*/) const override { return false; }
	virtual bool OpenFile (uint32 /*FileIndex*/, FString& /*OutPath*/) const override { return false; }
	virtual uint32 GetChunkCount (SAssetId64 /*Asset*/) const override { return 0u; }
};


jobs::SWorkerPoolDesc OneWorker ()
{
	jobs::SWorkerPoolDesc desc;
	desc.ThreadCount = 1u;
	desc.Name = "FRT GeometryPoolTest";
	return desc;
}


/**
 * The backend the dispatcher sees: every call goes to the fake, and every write the pool issues is recorded (a copy of
 * each batch's reads and group ends). Reports: a batch's groups are delivered once all of them arrived from the fake, in
 * group order, or in an order drawn from ShuffleSeed and the batch's index when ShuffleSeed is not 0; a batch HoldNext
 * marked waits for Release, from any thread, which can turn its statuses into refusals. Delivery happens outside the gate's
 * lock, one group per call.
 */
class CGpuWriteGate final : public platform::IIoBackend, private platform::IIoCompletionSink
{
public:
	struct SIssued
	{
		std::vector<platform::SIoRead> Writes;
		std::vector<uint32> GroupEnds;
	};


	CGpuWriteGate (platform::IIoBackend& InInner, uint64 InShuffleSeed)
		: Inner(InInner)
		, ShuffleSeed(InShuffleSeed)
	{}

	// The next Count batches' reports wait for Release.
	void HoldNext (uint32 Count)
	{
		const std::lock_guard lock(Mutex);
		HoldCount += Count;
	}

	// Delivers held batch Index (its issue index from 0) once the fake reported every group of it (waiting at most
	// WaitSeconds); with bRefuse each group reports failed and refused at its first write. False when it is not held or did
	// not complete in time.
	bool Release (uint32 Index, bool bRefuse = false)
	{
		std::unique_lock lock(Mutex);
		if (Index >= Batches.size() || !Batches[Index].bHeld)
		{
			return false;
		}
		SBatch& batch = Batches[Index];
		if (!Changed.wait_for(
			lock, std::chrono::duration<double>(WaitSeconds),
			[&batch] { return batch.Arrived.size() == batch.GroupCount; }))
		{
			return false;
		}
		batch.bHeld = false;
		if (bRefuse)
		{
			for (platform::SIoGroupStatus& status : batch.Arrived)
			{
				Refuse(batch, status);
			}
		}
		Deliver(lock, Index);
		return true;
	}

	// Group Group of batch BatchIndex (its issue index from 0) reports failed and refused at its first write, as a backend
	// refuses a write it would never accept, without a hold; the batch's other groups report as they arrived.
	void RefuseGroup (uint32 BatchIndex, uint32 Group)
	{
		const std::lock_guard lock(Mutex);
		Refusals.insert({ BatchIndex, Group });
	}

	// Every held batch delivered as reported (the teardown's, before the dispatcher's drain).
	void ReleaseAllHeld ()
	{
		uint32 count = 0u;
		{
			const std::lock_guard lock(Mutex);
			count = static_cast<uint32>(Batches.size());
		}
		for (uint32 i = 0u; i < count; ++i)
		{
			(void)Release(i);
		}
	}

	[[nodiscard]] std::vector<SIssued> GetIssued () const
	{
		const std::lock_guard lock(Mutex);
		std::vector<SIssued> issued;
		for (const SBatch& batch : Batches)
		{
			issued.push_back(batch.Issued);
		}
		return issued;
	}

	[[nodiscard]] uint32 GetIssuedCount () const
	{
		const std::lock_guard lock(Mutex);
		return static_cast<uint32>(Batches.size());
	}

	// Per delivered batch, its groups in the order they were delivered.
	[[nodiscard]] std::vector<std::vector<uint32>> GetDeliveredOrders () const
	{
		const std::lock_guard lock(Mutex);
		std::vector<std::vector<uint32>> orders;
		for (const SBatch& batch : Batches)
		{
			if (!batch.DeliveredOrder.empty())
			{
				orders.push_back(batch.DeliveredOrder);
			}
		}
		return orders;
	}

	// ---- platform::IIoBackend ----

	[[nodiscard]] virtual FStringView GetName () const noexcept override { return "Gate"; }
	[[nodiscard]] virtual uint32 GetMaxReadBytes () const override { return Inner.GetMaxReadBytes(); }

	virtual platform::HIoFile OpenFile (FStringView Path, FString* OutError = nullptr) override
	{
		return Inner.OpenFile(Path, OutError);
	}

	virtual void CloseFile (platform::HIoFile File) override { Inner.CloseFile(File); }
	virtual void AttachGpuDevice (void* NativeDevice) override { Inner.AttachGpuDevice(NativeDevice); }
	virtual void Cancel (uint64 TagMask, uint64 TagValue) override { Inner.Cancel(TagMask, TagValue); }

	virtual bool GetGpuFence (platform::HIoBatch Batch, platform::SNativeFence& Out) const override
	{
		return Inner.GetGpuFence(Batch, Out);
	}

	[[nodiscard]] virtual platform::SIoBackendStats GetStats () const override { return Inner.GetStats(); }

	virtual platform::HIoBatch Issue (
		std::span<const platform::SIoRead> Reads,
		std::span<const uint32> GroupEnds,
		platform::EIoPriority Priority,
		platform::IIoCompletionSink& Sink) override
	{
		// The lock is held across the fake's Issue, so a report (on the fake's thread) waits until the batch is mapped; the
		// fake never calls a sink from its Issue or under its own lock.
		const std::lock_guard lock(Mutex);
		const uint32 index = static_cast<uint32>(Batches.size());
		SBatch& batch = Batches.emplace_back();
		batch.Issued.Writes.assign(Reads.begin(), Reads.end());
		batch.Issued.GroupEnds.assign(GroupEnds.begin(), GroupEnds.end());
		batch.Sink = &Sink;
		batch.GroupCount = static_cast<uint32>(GroupEnds.size());
		if (HoldCount > 0u)
		{
			--HoldCount;
			batch.bHeld = true;
		}
		batch.Handle = Inner.Issue(Reads, GroupEnds, Priority, *this);
		ByInner.insert_or_assign(batch.Handle.Value, index);
		return batch.Handle;
	}

private:
	struct SBatch
	{
		SIssued Issued;
		platform::IIoCompletionSink* Sink = nullptr;
		platform::HIoBatch Handle;
		uint32 GroupCount = 0u;
		std::vector<platform::SIoGroupStatus> Arrived;
		std::vector<uint32> DeliveredOrder;
		bool bHeld = false;
		bool bDelivered = false;
	};


	virtual void OnGroupsComplete (
		platform::HIoBatch InnerBatch,
		std::span<const platform::SIoGroupStatus> Groups) override
	{
		std::unique_lock lock(Mutex);
		const auto it = ByInner.find(InnerBatch.Value);
		if (it == ByInner.end())
		{
			ADD_FAILURE() << "a report for a batch the gate never issued";
			return;
		}
		const uint32 index = it->second;
		SBatch& batch = Batches[index];
		batch.Arrived.insert(batch.Arrived.end(), Groups.begin(), Groups.end());
		Changed.notify_all();
		if (!batch.bHeld && batch.Arrived.size() == batch.GroupCount)
		{
			Deliver(lock, index);
		}
	}

	static void Refuse (const SBatch& Batch, platform::SIoGroupStatus& Status)
	{
		Status.bFailed = true;
		Status.bRefused = true;
		Status.bCancelled = false;
		Status.FirstFailure = Status.Group == 0u ? 0u : Batch.Issued.GroupEnds[Status.Group - 1u];
	}

	// Batch Index's statuses to its sink (a group RefuseGroup named refused): in group order, or shuffled by the seed; then
	// unlocks.
	void Deliver (std::unique_lock<std::mutex>& Lock, uint32 Index)
	{
		SBatch& batch = Batches[Index];
		for (platform::SIoGroupStatus& status : batch.Arrived)
		{
			if (Refusals.contains({ Index, status.Group }))
			{
				Refuse(batch, status);
			}
		}
		std::vector<platform::SIoGroupStatus> statuses = batch.Arrived;
		std::sort(
			statuses.begin(), statuses.end(),
			[] (const platform::SIoGroupStatus& A, const platform::SIoGroupStatus& B) { return A.Group < B.Group; });
		if (ShuffleSeed != 0u)
		{
			uint64 state = test::FakeIoMix(ShuffleSeed ^ test::FakeIoMix(Index + 1u));
			for (size_t i = statuses.size(); i > 1u; --i)
			{
				state = test::FakeIoMix(state);
				std::swap(statuses[i - 1u], statuses[static_cast<size_t>(state % i)]);
			}
		}
		for (const platform::SIoGroupStatus& status : statuses)
		{
			batch.DeliveredOrder.push_back(status.Group);
		}
		batch.bDelivered = true;
		platform::IIoCompletionSink* const sink = batch.Sink;
		const platform::HIoBatch handle = batch.Handle;
		Lock.unlock();
		for (const platform::SIoGroupStatus& status : statuses)
		{
			sink->OnGroupsComplete(handle, std::span<const platform::SIoGroupStatus>(&status, 1u));
		}
	}

	platform::IIoBackend& Inner;
	const uint64 ShuffleSeed;
	mutable std::mutex Mutex;
	std::condition_variable Changed;
	std::deque<SBatch> Batches;
	std::unordered_map<uint64, uint32> ByInner;
	std::set<std::pair<uint32, uint32>> Refusals;   // (batch index, group)
	uint32 HoldCount = 0u;
};


struct SGeometryWorldDesc
{
	CFakeIoBackend::SDesc Fake;
	SGpuResidencyDesc Gpu;
	uint64 ShuffleSeed = 0u;
};


// Every report later than the seam's bound (a loaded machine's scheduling, made certain): a test that holds one batch past
// the seam proves that its other ticks still publish.
SGeometryWorldDesc ReportsLaterThanTheSeam ()
{
	SGeometryWorldDesc desc;
	desc.Fake.LateFraction = 1.0;
	desc.Fake.LateDelayMs = 2000.0 * SeamSeconds;
	return desc;
}


/**
 * The pool as the renderer sets it up (decision 24), over the fake device: initialized, attached to a dispatcher over the
 * gate and the fake backend (given a device), installed; a slot table of the test's own, current, whose slots are the
 * owners; a render context whose external waits the test reads. Tick() is one GPU tick of a new frame. Meshes come from the
 * world's heap (make them after the world, so they go before it). Detach() is the renderer's detach (M8 decision 16's
 * order), which the destructor runs if the test did not.
 */
class CGeometryWorld
{
public:
	explicit CGeometryWorld (const SGeometryWorldDesc& Desc = {})
		: Fake(Desc.Fake)
		, Gate(Fake, Desc.ShuffleSeed)
		, Dispatcher(Gate, Source, Workers, &Heap)
		, bManual(Desc.Fake.Mode == CFakeIoBackend::EMode::ManualStep)
	{
		Table.StartUp();
		Pool.Initialize(Device);
		Gate.AttachGpuDevice(&DeviceToken);
		Pool.Attach(Dispatcher, Desc.Gpu);
		Installed.emplace(Pool);
		Render.ExternalWaits = &Waits;
#if FRT_WITH_DEV_TOOLS
		Pool.SetReportTimeoutForTest(WaitSeconds);   // a tick that must publish fails within the test's bound, not decision 26's 30 s
#endif
	}

	~CGeometryWorld ()
	{
		Detach();
		Dispatcher.DrainForBarrier();
		(void)Table.ShutDown();
	}

	CGeometryWorld (const CGeometryWorld&) = delete;
	CGeometryWorld& operator= (const CGeometryWorld&) = delete;

	[[nodiscard]] SSyntheticMesh Mesh (uint32 Vertices, uint32 Indices, uint32 Sections = 1u, uint32 Seed = 1u)
	{
		return MakeSyntheticMesh(Vertices, Indices, Sections, Seed, true, &Heap);
	}

	// A new slot named Name, published once (ContentVersion 1), as a loaded asset's.
	HAsset NewSlot (FStringView Name)
	{
		SSlotInit init;
		init.Id64 = SAssetId64 { ++NextId };
		init.DebugName = Name;
		init.bMapId = false;
		const HAsset slot = Table.CreateSlot(init);
		EXPECT_TRUE(slot.IsValid());
		(void)Table.BumpContentVersion(slot);
		SlotNames.insert_or_assign(Table.GetId64(slot).Value, FString(Name));
		return slot;
	}

	// Admit as a mesh type does, with the mesh's name in its streams (the table keeps debug names in dev builds only).
	void Admit (HAsset Owner, const SSyntheticMesh& Mesh, bool bTransient = false)
	{
		SGeometryStreams streams = Mesh.Streams;
		streams.bTransient = bTransient;
		const auto name = SlotNames.find(Table.GetId64(Owner).Value);
		if (name != SlotNames.end())
		{
			streams.DebugName = name->second;
		}
		Pool.Admit(Owner, SIssueOrder { ++NextOrder, 0u }, streams);
	}

	HAsset AddMesh (FStringView Name, const SSyntheticMesh& Mesh, bool bTransient = false)
	{
		const HAsset slot = NewSlot(Name);
		Admit(slot, Mesh, bTransient);
		return slot;
	}

	// A model slot whose imports name Mesh (what the referrer chain finds).
	HAsset AddModel (FStringView Name, HAsset Mesh)
	{
		const HAsset slot = NewSlot(Name);
		Table.SetImports(slot, std::span<const HAsset>(&Mesh, 1u));
		return slot;
	}

	// A replacement of Owner's mesh as a reload's shadow admits it in a full Pump's step 6, then that Pump's swap (step 7:
	// ContentVersion + 1), both before the frame's GPU tick. (A shadow finalized in a Wait-scope Pump admits without the
	// swap, which waits for the next full Pump: Admit, then Table.BumpContentVersion later.)
	void Replace (HAsset Owner, const SSyntheticMesh& Mesh)
	{
		Admit(Owner, Mesh);
		(void)Table.BumpContentVersion(Owner);
	}

	void Tick (bool bDeterministic = false)
	{
		++Frame;
		Render.FrameNumber = Frame;
		Pool.TickGpu(SResidencyContext { Frame, bDeterministic, 120u }, Render);
		LastWaits = Waits;
		Waits.clear();
	}

	// The pool's CPU tick, as the next full Pump's step 8 runs it before that frame's GPU tick: the reports of a batch that
	// outlived its tick are taken in.
	void TickCpu () { Pool.TickCpu(SResidencyContext { Frame + 1u, false, 120u }); }

	// EnsureBlas of Model over Mesh's published version (every section opaque unless Opaque says otherwise): its record found
	// or queued, never built (M9b decision 16); its entry when the record is built already.
	const SBlasEntry* Ask (
		HAsset Model,
		HAsset Mesh,
		uint64 Signature = 1u,
		FStringView Name = "Blas",
		std::vector<uint8> Opaque = {})
	{
		const SGeometryBuffers* const buffers = Pool.GetBuffers(Mesh);
		if (Opaque.empty())
		{
			Opaque.assign(buffers != nullptr ? buffers->Sections.size() : 0u, uint8 { 1u });
		}
		SBlasInputs inputs;
		inputs.Mesh = Mesh;
		inputs.OpaqueSections = Opaque;
		inputs.OpacitySignature = Signature;
		inputs.DebugName = Name;
		return Pool.EnsureBlas(Model, inputs, Render);
	}

	// What the GPU scene's Update does for one drawn model (M9b decision 16): Ask, then the queue served (ServeBlasQueue, the
	// one build site), then the model's BLAS as the pool holds it now (FindBlas): its entry once built, null otherwise.
	const SBlasEntry* Blas (
		HAsset Model,
		HAsset Mesh,
		uint64 Signature = 1u,
		FStringView Name = "Blas",
		std::vector<uint8> Opaque = {})
	{
		(void)Ask(Model, Mesh, Signature, Name, std::move(Opaque));
		Pool.ServeBlasQueue(Render);
		return Pool.FindBlas(Model);
	}

	// The dev seam can shorten decision 26's bound, so a batch can outlive its tick. False in builds without dev tools.
	[[nodiscard]] static constexpr bool HasSeam () { return FRT_WITH_DEV_TOOLS != 0; }

	// One GPU tick whose batch the test holds or never completes: the seam's bound (SeamSeconds) for this tick alone, so it
	// outlives the tick. Every other tick must publish, so it keeps WaitSeconds, however loaded the machine is (several
	// worktrees build at once). Without the seam (Release): a plain tick.
	void TickPastTheSeam ()
	{
#if FRT_WITH_DEV_TOOLS
		Pool.SetReportTimeoutForTest(SeamSeconds);
		Tick();
		Pool.SetReportTimeoutForTest(WaitSeconds);
#else
		Tick();
#endif
	}

	// The renderer's detach: held reports delivered (and a manual fake's completed), the drain, unregistration, every
	// buffer and BLAS released.
	void Detach ()
	{
		if (bDetached)
		{
			return;
		}
		bDetached = true;
		Gate.ReleaseAllHeld();
		if (bManual)
		{
			(void)Fake.CompleteAll();
		}
		bDrained = Pool.DrainForDetach(WaitSeconds);
		Installed.reset();
		Pool.ReleaseAll();
		Gate.AttachGpuDevice(nullptr);
	}

	// The device's set GetBuffers(Mesh) names; null when nothing is published.
	[[nodiscard]] const CFakeGeometryDevice::SBufferSet* PublishedSet (HAsset Mesh) const
	{
		const SGeometryBuffers* const buffers = Pool.GetBuffers(Mesh);
		return buffers != nullptr && buffers->Gpu.Index < Device.Sets.size()
			? &Device.Sets[buffers->Gpu.Index]
			: nullptr;
	}

	// Declared first, destroyed last: every block goes back into it. The fake comes before any block (liveness).
	CAssetHeap Heap;
	CFakeIoBackend Fake;
	CGpuWriteGate Gate;
	CSlotTable Table { 4096u };
	jobs::CWorkerPool Workers { OneWorker() };
	CNoChunkSource Source;
	CIoDispatcher Dispatcher;
	CFakeGeometryDevice Device;
	CGpuGeometryPool Pool;
	std::optional<CScopedGeometryPool> Installed;
	graphics::CRenderContext Render;
	std::vector<platform::SNativeFence> Waits;
	std::vector<platform::SNativeFence> LastWaits;
	std::unordered_map<uint64, FString> SlotNames;   // by Id64
	uint64 Frame = 0u;
	uint64 NextId = 0u;
	uint64 NextOrder = 0u;
	int DeviceToken = 0;
	const bool bManual;
	bool bDetached = false;
	bool bDrained = false;
};


std::vector<FString> Names (std::initializer_list<const char*> List)
{
	std::vector<FString> names;
	for (const char* name : List)
	{
		names.push_back(FString(name));
	}
	return names;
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

FString FirstLineWith (const test::CLogCapture& Capture, FStringView Needle)
{
	for (const test::CLogCapture::SEntry& entry : Capture.GetEntries())
	{
		if (entry.Line.Contains(Needle))
		{
			return entry.Line;
		}
	}
	return FString();
}

// A mesh's GpuGeometry charge once published (decision 23): each buffer's size rounded up to the placement alignment.
uint64 PlacedOf (const SSyntheticMesh& Mesh)
{
	const auto placed = [] (uint64 Bytes)
	{
		const uint64 alignment = graphics::rhi::GpuBufferPlacementAlignment;
		return (Bytes + alignment - 1u) / alignment * alignment;
	};
	return placed(Mesh.VertexBytes.size()) + placed(Mesh.IndexBytes.size()) + placed(Mesh.RtVertexBytes.size());
}

// The code a failed mesh's line carries (FailVersion's rule: LOAD001 in dev builds, LOAD003 in a package).
FString FailureCode ()
{
	return FormatDiagnosticCode(FRT_WITH_DEV_TOOLS ? Load001 : Load003);
}

/**
 * The problems of every write the gate saw, empty when none: a write into no buffer of the device, a texture write, a group
 * that writes two meshes, a write of size 0 or above MaxRead, a buffer whose writes do not run at increasing offsets from 0
 * without a gap or an overlap, and a buffer of the device whose writes do not cover it exactly.
 */
FString CheckWrites (const CGeometryWorld& World, uint32 MaxRead)
{
	std::map<const void*, uint64> covered;
	for (const CGpuWriteGate::SIssued& batch : World.Gate.GetIssued())
	{
		uint32 begin = 0u;
		for (const uint32 end : batch.GroupEnds)
		{
			const CFakeGeometryDevice::SBufferSet* group = nullptr;
			for (uint32 i = begin; i < end; ++i)
			{
				const platform::SIoRead& write = batch.Writes[i];
				const CFakeGeometryDevice::SBufferSet* const set = World.Device.FindByNative(write.NativeResource);
				if (set == nullptr || write.SubresourceCount != 0u)
				{
					return FString::Format("write {} is no buffer write of the device's", i);
				}
				if (group != nullptr && group != set)
				{
					return FString::Format("a group writes {} and {}", group->Name, set->Name);
				}
				group = set;
				if (write.Size == 0u || write.Size > MaxRead || write.RawSize != write.Size
					|| write.SourceMemory == nullptr)
				{
					return FString::Format("a {}-byte write into {} (at most {})", write.Size, set->Name, MaxRead);
				}
				uint64& next = covered[write.NativeResource];
				if (write.BufferOffset != next)
				{
					return FString::Format(
						"a write into {} at {} where {} was next", set->Name, write.BufferOffset, next);
				}
				next += write.Size;
			}
			begin = end;
		}
	}
	for (const CFakeGeometryDevice::SBufferSet& set : World.Device.Sets)
	{
		for (uint32 stream = 0u; stream < CFakeGeometryDevice::StreamCount; ++stream)
		{
			const CFakeGpuBuffer* const buffer = set.Buffers[stream].get();
			const auto it = buffer != nullptr ? covered.find(buffer) : covered.end();
			if (buffer != nullptr && (it == covered.end() || it->second != set.Sizes[stream]))
			{
				return FString::Format(
					"stream {} of {} covered to {} of {} bytes", stream, set.Name,
					it != covered.end() ? it->second : 0u, set.Sizes[stream]);
			}
		}
	}
	return FString();
}

// Set's buffers hold Mesh's bytes now and held them when Publish was called (every write had landed by then).
void ExpectSetHolds (const CFakeGeometryDevice::SBufferSet* Set, const SSyntheticMesh& Mesh)
{
	ASSERT_NE(Set, nullptr);
	EXPECT_TRUE(Set->bPublished) << Set->Name.CStr();
	EXPECT_EQ(Set->Sizes[0], Mesh.VertexBytes.size()) << "a buffer at exactly its stream's size";
	EXPECT_EQ(Set->Sizes[1], Mesh.IndexBytes.size());
	EXPECT_EQ(Set->Sizes[2], Mesh.RtVertexBytes.size());
	EXPECT_TRUE(Set->AtPublish[0] == Mesh.VertexBytes) << Set->Name.CStr() << ": vertices at Publish";
	EXPECT_TRUE(Set->AtPublish[1] == Mesh.IndexBytes) << Set->Name.CStr() << ": indices at Publish";
	EXPECT_TRUE(Set->AtPublish[2] == Mesh.RtVertexBytes) << Set->Name.CStr() << ": RT vertices at Publish";
	EXPECT_TRUE(Set->Read(EGeometryStream::Vertices) == Mesh.VertexBytes) << Set->Name.CStr() << ": vertices now";
}

void ExpectClean (const CGeometryWorld& World)
{
	EXPECT_EQ(World.Device.Violations, 0u);
	EXPECT_EQ(World.Device.PublishedBeforeFence, 0u);
	EXPECT_EQ(World.Device.CountWritesAfterRelease(), 0u);
	EXPECT_EQ(World.Fake.ViolationCount(), 0u);
}
}


// ---------------- Uses, batches, coverage, publication ----------------

TEST(GpuGeometryPoolTest, UsesCreateBuffersInUseOrderAndAnAdmittedMeshNobodyUsesGetsNone)
{
	CGeometryWorld world;
	const SSyntheticMesh a = world.Mesh(40u, 120u, 2u, 1u);
	const SSyntheticMesh b = world.Mesh(4u, 6u, 1u, 2u);   // the hidden portal quad: admitted, never drawn
	const SSyntheticMesh c = world.Mesh(64u, 192u, 3u, 3u);
	const SSyntheticMesh d = world.Mesh(9u, 27u, 1u, 4u);
	const HAsset meshA = world.AddMesh("A", a);
	const HAsset meshB = world.AddMesh("B", b);
	const HAsset meshC = world.AddMesh("C", c);
	const HAsset meshD = world.AddMesh("D", d);
	world.Tick();
	EXPECT_EQ(world.Device.CountOps(EOp::Create), 0u) << "Admit creates no GPU object";

	world.Pool.AddGpuUse(meshC);
	world.Pool.AddGpuUse(meshA);
	world.Pool.AddGpuUse(meshD);
	EXPECT_EQ(world.Device.CountOps(EOp::Create), 0u) << "the buffers wait for the GPU tick";
	EXPECT_TRUE(world.Pool.GetSlotState(meshC).bQueued);
	world.Tick();
	EXPECT_EQ(world.Device.NamesOf(EOp::Create), Names({ "C", "A", "D" })) << "the use order";
	EXPECT_EQ(world.Device.NamesOf(EOp::Publish), Names({ "C", "A", "D" }));

	const SGeometryPoolSlotState hidden = world.Pool.GetSlotState(meshB);
	EXPECT_TRUE(hidden.bAdmitted);
	EXPECT_EQ(hidden.Uses, 0u);
	EXPECT_FALSE(hidden.bQueued);
	EXPECT_FALSE(hidden.bPublished);
	EXPECT_EQ(world.Pool.GetBuffers(meshB), nullptr);

	ExpectSetHolds(world.PublishedSet(meshA), a);
	ExpectSetHolds(world.PublishedSet(meshC), c);
	ExpectSetHolds(world.PublishedSet(meshD), d);
	const SGeometryBuffers* const buffers = world.Pool.GetBuffers(meshA);
	ASSERT_NE(buffers, nullptr);
	EXPECT_EQ(buffers->ContentVersion, 1u) << "the slot's ContentVersion when it published";
	EXPECT_EQ(buffers->Sections.size(), 2u);
	EXPECT_EQ(buffers->Vertices.size(), 40u);
	EXPECT_EQ(buffers->Indices.size(), 120u);
	EXPECT_EQ(buffers->Sections.Data, a.Streams.Sections.Data) << "copies of the admitted spans, not of their bytes";
	EXPECT_EQ(world.Pool.GetSlotState(meshA).IndexSrv, buffers->Gpu.IndexSrv);
	EXPECT_EQ(world.Pool.GetSlotState(meshA).RtVertexSrv, buffers->Gpu.RtVertexSrv);
	EXPECT_EQ(CheckWrites(world, world.Gate.GetMaxReadBytes()), FString());
	ExpectClean(world);
}

TEST(GpuGeometryPoolTest, EachTickIssuesOneBatchWithOneGroupPerMesh)
{
	CGeometryWorld world;
	std::vector<SSyntheticMesh> meshes;
	std::vector<HAsset> owners;
	for (uint32 i = 0u; i < 5u; ++i)
	{
		meshes.push_back(world.Mesh(12u + i, 36u, 1u, 10u + i));
		owners.push_back(world.AddMesh(FString::Format("M{}", i), meshes.back()));
	}
	for (const uint32 i : { 2u, 0u, 4u })
	{
		world.Pool.AddGpuUse(owners[i]);
	}
	world.Tick();
	for (const uint32 i : { 1u, 3u })
	{
		world.Pool.AddGpuUse(owners[i]);
	}
	world.Tick();
	world.Tick();   // nothing used: nothing issued

	const std::vector<CGpuWriteGate::SIssued> issued = world.Gate.GetIssued();
	ASSERT_EQ(issued.size(), 2u) << "one batch a tick that has work, none for a tick without";
	const std::vector<std::vector<FString>> expected = { Names({ "M2", "M0", "M4" }), Names({ "M1", "M3" }) };
	for (size_t b = 0u; b < issued.size(); ++b)
	{
		ASSERT_EQ(issued[b].GroupEnds.size(), expected[b].size()) << "one group a mesh";
		uint32 begin = 0u;
		for (size_t g = 0u; g < issued[b].GroupEnds.size(); ++g)
		{
			const uint32 end = issued[b].GroupEnds[g];
			EXPECT_EQ(end - begin, 3u) << "three streams, each one write under the max";
			for (uint32 i = begin; i < end; ++i)
			{
				const CFakeGeometryDevice::SBufferSet* const set =
					world.Device.FindByNative(issued[b].Writes[i].NativeResource);
				ASSERT_NE(set, nullptr);
				EXPECT_EQ(set->Name, expected[b][g]) << "batch " << b << " group " << g;
			}
			begin = end;
		}
	}
	EXPECT_EQ(world.Fake.GetStats().BatchesIssued, 2u);
	EXPECT_EQ(CheckWrites(world, world.Gate.GetMaxReadBytes()), FString());
	ExpectClean(world);
}

TEST(GpuGeometryPoolTest, AStreamAboveTheMaxReadIsSplitAtIncreasingOffsetsAndEveryBufferIsWrittenExactlyOnceOver)
{
	constexpr uint32 MaxRead = 4096u;
	SGeometryWorldDesc desc;
	desc.Fake.MaxReadBytes = MaxRead;
	CGeometryWorld world(desc);
	// 21600 vertex bytes (six writes, the last 1120), 3600 index bytes (one), 8400 RT bytes (three, the last 208).
	const SSyntheticMesh big = world.Mesh(300u, 900u, 3u, 5u);
	const SSyntheticMesh little = world.Mesh(10u, 30u, 1u, 6u);
	const HAsset meshBig = world.AddMesh("Big", big);
	const HAsset meshSmall = world.AddMesh("Small", little);
	world.Pool.AddGpuUse(meshBig);
	world.Pool.AddGpuUse(meshSmall);
	world.Tick();

	const std::vector<CGpuWriteGate::SIssued> issued = world.Gate.GetIssued();
	ASSERT_EQ(issued.size(), 1u);
	ASSERT_EQ(issued[0].GroupEnds.size(), 2u);
	EXPECT_EQ(issued[0].GroupEnds[0], 10u) << "6 + 1 + 3 writes for the big mesh";
	EXPECT_EQ(issued[0].GroupEnds[1], 13u);
	std::vector<uint64> vertexOffsets;
	const CFakeGeometryDevice::SBufferSet* const set = world.PublishedSet(meshBig);
	ASSERT_NE(set, nullptr);
	for (const platform::SIoRead& write : issued[0].Writes)
	{
		if (write.NativeResource == set->Buffers[0].get())
		{
			vertexOffsets.push_back(write.BufferOffset);
		}
	}
	EXPECT_EQ(vertexOffsets, (std::vector<uint64> { 0u, 4096u, 8192u, 12288u, 16384u, 20480u }));
	EXPECT_EQ(CheckWrites(world, MaxRead), FString());
	ExpectSetHolds(set, big);
	ExpectSetHolds(world.PublishedSet(meshSmall), little);
	EXPECT_EQ(
		world.Pool.GetStats().UploadedBytes,
		big.VertexBytes.size() + big.IndexBytes.size() + big.RtVertexBytes.size() + little.VertexBytes.size()
			+ little.IndexBytes.size() + little.RtVertexBytes.size());
	ExpectClean(world);
}

TEST(GpuGeometryPoolTest, PublicationIsInTheTickThatIssuedInUseOrderAfterTheReportInEveryMode)
{
	for (const bool bDeterministic : { false, true })
	{
		SCOPED_TRACE(bDeterministic ? "deterministic" : "interactive");
		SGeometryWorldDesc desc;
		desc.Fake.MaxDelayMs = 3.0;   // the report comes later than the issue: the tick waits for it
		desc.Fake.Seed = 7u;
		CGeometryWorld world(desc);
		const SSyntheticMesh a = world.Mesh(20u, 60u, 1u, 1u);
		const SSyntheticMesh b = world.Mesh(30u, 90u, 2u, 2u);
		const SSyntheticMesh c = world.Mesh(40u, 120u, 1u, 3u);
		const HAsset meshA = world.AddMesh("A", a);
		const HAsset meshB = world.AddMesh("B", b);
		const HAsset meshC = world.AddMesh("C", c);
		world.Pool.AddGpuUse(meshB);
		world.Pool.AddGpuUse(meshC);
		world.Pool.AddGpuUse(meshA);
		world.Tick(bDeterministic);

		EXPECT_EQ(world.Device.NamesOf(EOp::Publish), Names({ "B", "C", "A" }));
		for (const CFakeGeometryDevice::SOp& op : world.Device.Ops)
		{
			if (op.Op == EOp::Publish)
			{
				EXPECT_EQ(op.Frame, 1u) << "published in the tick that issued";
				EXPECT_EQ(test::GetFakeFenceCompletedValue(op.Fence), op.Fence.Value)
					<< "after the report: the batch's fence reached";
			}
		}
		for (const HAsset mesh : { meshA, meshB, meshC })
		{
			EXPECT_NE(world.Pool.GetBuffers(mesh), nullptr);
		}
		EXPECT_EQ(world.LastWaits.size(), 3u) << "each publication's external wait on the batch's fence";
		EXPECT_EQ(world.Pool.TakePublishedCount(), 3u);
		EXPECT_EQ(world.Pool.TakePublishedCount(), 0u);
		const SGeometryPoolStats stats = world.Pool.GetStats();
		EXPECT_GT(stats.WaitMsTotal, 0.0) << "the tick blocked until the report";
		EXPECT_EQ(stats.WaitMsMax, stats.WaitMsTotal) << "one wait";
		EXPECT_EQ(stats.ReportTimeouts, 0u);
		ExpectSetHolds(world.PublishedSet(meshB), b);
		ExpectClean(world);
	}
}

TEST(GpuGeometryPoolTest, SeededRunsWithRandomReportOrdersPublishTheUseOrderEveryTime)
{
	constexpr uint32 Runs = 100u;
	constexpr uint32 MaxRead = 2048u;   // most streams split
	// Used over three ticks, in an order that is not the admission's.
	const std::vector<std::vector<uint32>> usesPerTick = { { 3u, 0u }, { 5u, 1u, 4u }, { 2u } };
	std::vector<FString> expected;
	for (const std::vector<uint32>& tick : usesPerTick)
	{
		for (const uint32 index : tick)
		{
			expected.push_back(FString::Format("M{}", index));
		}
	}
	std::set<std::vector<uint32>> deliveredOrders;
	for (uint32 run = 0u; run < Runs; ++run)
	{
		SCOPED_TRACE(FString::Format("seed {}", run + 1u).CStr());
		// Every run's report order is its seed's; every tenth also has seeded delays, a few late (a timed wait costs about a
		// timer tick, so the others keep the test within its time).
		const bool bDelayed = run % 10u == 0u;
		SGeometryWorldDesc desc;
		desc.Fake.Seed = run + 1u;
		desc.Fake.MaxDelayMs = bDelayed ? 0.5 : 0.0;
		desc.Fake.LateFraction = bDelayed ? 0.3 : 0.0;
		desc.Fake.LateDelayMs = bDelayed ? 1.0 : 0.0;
		desc.Fake.MaxReadBytes = MaxRead;
		desc.ShuffleSeed = run + 1u;
		CGeometryWorld world(desc);
		std::vector<SSyntheticMesh> meshes;
		std::vector<HAsset> owners;
		for (uint32 i = 0u; i < 6u; ++i)
		{
			meshes.push_back(world.Mesh(10u + 17u * i, 30u + 21u * i, 1u + i % 3u, 100u + i));
			owners.push_back(world.AddMesh(FString::Format("M{}", i), meshes.back()));
		}
		for (const std::vector<uint32>& tick : usesPerTick)
		{
			for (const uint32 index : tick)
			{
				world.Pool.AddGpuUse(owners[index]);
			}
			world.Tick(run % 2u == 0u);
		}
		EXPECT_EQ(world.Device.NamesOf(EOp::Publish), expected) << "the use order";
		EXPECT_EQ(CheckWrites(world, MaxRead), FString());
		for (uint32 i = 0u; i < meshes.size(); ++i)
		{
			ExpectSetHolds(world.PublishedSet(owners[i]), meshes[i]);
		}
		EXPECT_EQ(world.Pool.GetStats().Published, 6u);
		for (const std::vector<uint32>& order : world.Gate.GetDeliveredOrders())
		{
			deliveredOrders.insert(order);
		}
		world.Detach();
		ExpectClean(world);
		if (HasFailure())
		{
			break;
		}
	}
	EXPECT_GT(deliveredOrders.size(), 3u) << "the seeds changed the order the groups were reported in";
}

// ---------------- Failure, use counts ----------------

TEST(GpuGeometryPoolTest, AFailedGroupFailsItsMeshAloneWithOneLineNamingItsModelAndItsNeighboursPublish)
{
	CGeometryWorld world;
	// The second group of the first batch (mesh B's writes) fails.
	world.Fake.SetFaultHook([] (const CFakeIoBackend::SReadInfo& Read)
	{
		return CFakeIoBackend::SReadFault { 0.0, Read.Batch == 1u && Read.Group == 1u };
	});
	const SSyntheticMesh a = world.Mesh(20u, 60u, 1u, 1u);
	const SSyntheticMesh b = world.Mesh(30u, 90u, 2u, 2u);
	const SSyntheticMesh c = world.Mesh(40u, 120u, 1u, 3u);
	const HAsset meshA = world.AddMesh("Models/A.gltf#mesh:#flat", a);
	const HAsset meshB = world.AddMesh("Models/B.gltf#mesh:#flat", b);
	const HAsset meshC = world.AddMesh("Models/C.gltf#mesh:#flat", c);
	const HAsset modelB = world.AddModel("Models/B.gltf", meshB);
	test::CLogCapture capture;
	for (const HAsset mesh : { meshA, meshB, meshC })
	{
		world.Pool.AddGpuUse(mesh);
	}
	world.Tick();

	EXPECT_EQ(world.Device.NamesOf(EOp::Publish), Names({ "Models/A.gltf#mesh:#flat", "Models/C.gltf#mesh:#flat" }))
		<< "its neighbours publish";
	const SGeometryPoolSlotState failed = world.Pool.GetSlotState(meshB);
	EXPECT_TRUE(failed.bFailed);
	EXPECT_FALSE(failed.bPublished);
	EXPECT_FALSE(failed.bQueued);
	EXPECT_EQ(failed.Uses, 1u) << "its use stays: it draws nothing";
	EXPECT_EQ(failed.Bytes, 0u);
	EXPECT_EQ(world.Pool.GetBuffers(meshB), nullptr);
	EXPECT_EQ(CountLines(capture, FailureCode()), 1u) << "one line";
	const FString line = FirstLineWith(capture, FailureCode());
	EXPECT_TRUE(line.Contains("Models/B.gltf#mesh:#flat")) << line.CStr();
	// The referrer chain: the model whose imports name the mesh, by its debug name (dev builds keep one), else its id.
	const FString chain = FRT_WITH_DEV_TOOLS
		? FString("the mesh of Models/B.gltf")
		: FString::Format("the mesh of model {:016x}", world.Table.GetId64(modelB).Value);
	EXPECT_TRUE(line.Contains(chain)) << "the referrer chain: " << line.CStr();
	EXPECT_TRUE(line.Contains("its GPU write failed")) << line.CStr();
	const SGeometryPoolStats stats = world.Pool.GetStats();
	EXPECT_EQ(stats.Failed, 1u);
	EXPECT_EQ(stats.Published, 2u);
	EXPECT_EQ(
		stats.UploadedBytes,
		a.VertexBytes.size() + a.IndexBytes.size() + a.RtVertexBytes.size() + c.VertexBytes.size() + c.IndexBytes.size()
			+ c.RtVertexBytes.size())
		<< "a failed write uploads nothing";

	world.Tick();
	EXPECT_EQ(world.Device.NamesOf(EOp::Release), Names({ "Models/B.gltf#mesh:#flat" })) << "its buffers released";
	// A use again does not write it again: it waits for a replacement.
	world.Pool.RemoveGpuUse(meshB);
	world.Pool.AddGpuUse(meshB);
	world.Tick();
	EXPECT_EQ(world.Device.CountOps(EOp::Create), 3u);
	EXPECT_EQ(CountLines(capture, FailureCode()), 1u);
	// A failed mesh holds up no idle: the drawn models of the others have their BLASes.
	(void)world.Blas(world.NewSlot("Models/A.gltf"), meshA);
	(void)world.Blas(world.NewSlot("Models/C.gltf"), meshC);
	EXPECT_EQ(world.Blas(modelB, meshB), nullptr) << "no BLAS without published buffers";
	EXPECT_TRUE(world.Pool.IsIdle());
	ExpectClean(world);
}

TEST(GpuGeometryPoolTest, ARefusedGroupFailsItsMeshAloneUntilAReplacementPublishesAndItsNeighboursPublish)
{
	CGeometryWorld world;
	world.Gate.RefuseGroup(0u, 1u);   // mesh B's writes in the first batch, as a backend refuses a write it never accepts
	const SSyntheticMesh a = world.Mesh(20u, 60u, 1u, 1u);
	const SSyntheticMesh b = world.Mesh(30u, 90u, 2u, 2u);
	const SSyntheticMesh b2 = world.Mesh(36u, 108u, 3u, 4u);
	const SSyntheticMesh c = world.Mesh(40u, 120u, 1u, 3u);
	const HAsset meshA = world.AddMesh("Models/A.gltf#mesh:#flat", a);
	const HAsset meshB = world.AddMesh("Models/B.gltf#mesh:#flat", b);
	const HAsset meshC = world.AddMesh("Models/C.gltf#mesh:#flat", c);
	const HAsset modelB = world.AddModel("Models/B.gltf", meshB);
	test::CLogCapture capture;
	for (const HAsset mesh : { meshA, meshB, meshC })
	{
		world.Pool.AddGpuUse(mesh);
	}
	world.Tick();

	EXPECT_EQ(world.Device.NamesOf(EOp::Publish), Names({ "Models/A.gltf#mesh:#flat", "Models/C.gltf#mesh:#flat" }));
	const SGeometryPoolSlotState failed = world.Pool.GetSlotState(meshB);
	EXPECT_TRUE(failed.bFailed);
	EXPECT_FALSE(failed.bPublished);
	EXPECT_FALSE(failed.bQueued);
	EXPECT_EQ(failed.Uses, 1u);
	EXPECT_EQ(world.Pool.GetBuffers(meshB), nullptr);
	EXPECT_EQ(CountLines(capture, FailureCode()), 1u) << "one line";
	const FString line = FirstLineWith(capture, FailureCode());
	EXPECT_TRUE(line.Contains("Models/B.gltf#mesh:#flat")) << line.CStr();
	const FString chain = FRT_WITH_DEV_TOOLS
		? FString("the mesh of Models/B.gltf")
		: FString::Format("the mesh of model {:016x}", world.Table.GetId64(modelB).Value);
	EXPECT_TRUE(line.Contains(chain)) << "the referrer chain: " << line.CStr();
	EXPECT_TRUE(line.Contains("the I/O backend refused its GPU write")) << line.CStr();
	EXPECT_TRUE(line.Contains("-byte buffer write; the Gate backend takes at most"))
		<< "the refused write's size and the backend's limit: " << line.CStr();
	EXPECT_FALSE(line.Contains("the mesh loaded before stays")) << "no version of it was published before";
	EXPECT_EQ(world.Pool.GetStats().Failed, 1u);
	EXPECT_EQ(
		world.Pool.GetStats().UploadedBytes,
		a.VertexBytes.size() + a.IndexBytes.size() + a.RtVertexBytes.size() + c.VertexBytes.size() + c.IndexBytes.size()
			+ c.RtVertexBytes.size())
		<< "a refused write uploads nothing";
	world.Tick();
	EXPECT_EQ(world.Device.NamesOf(EOp::Release), Names({ "Models/B.gltf#mesh:#flat" })) << "its buffers released";

	// Its uses draw nothing until a replacement publishes; a reload of it is written and published as any replacement.
	world.Replace(meshB, b2);
	world.Tick();
	ExpectSetHolds(world.PublishedSet(meshB), b2);
	const SGeometryPoolSlotState replaced = world.Pool.GetSlotState(meshB);
	EXPECT_TRUE(replaced.bPublished);
	EXPECT_FALSE(replaced.bFailed);
	EXPECT_EQ(replaced.PublishedContentVersion, 2u);
	EXPECT_EQ(replaced.Uses, 1u);
	EXPECT_EQ(world.Pool.GetStats().Replaced, 0u) << "nothing of it was published before";
	EXPECT_EQ(b.Streams.Vertices.Block.GetRefCount(), 1u) << "the failed version left the pool";
	EXPECT_EQ(CountLines(capture, FailureCode()), 1u);
	ExpectClean(world);
}

TEST(GpuGeometryPoolTest, BuffersThatCannotBeCreatedFailTheirMeshAloneWithOneLineAndNoWrite)
{
	CGeometryWorld world;
	const SSyntheticMesh a = world.Mesh(20u, 60u, 1u, 1u);
	const SSyntheticMesh b = world.Mesh(30u, 90u, 2u, 2u);
	const SSyntheticMesh c = world.Mesh(40u, 120u, 1u, 3u);
	const SSyntheticMesh d = world.Mesh(24u, 72u, 1u, 4u);
	const HAsset meshA = world.AddMesh("Models/A.gltf#mesh:#flat", a);
	const HAsset meshB = world.AddMesh("Models/B.gltf#mesh:#flat", b);
	const HAsset meshC = world.AddMesh("Models/C.gltf#mesh:#flat", c);
	const HAsset meshD = world.AddMesh("Models/D.gltf#mesh:#flat", d);
	const HAsset modelB = world.AddModel("Models/B.gltf", meshB);
	(void)world.AddModel("Models/D.gltf", meshD);
	test::CLogCapture capture;

	// B's Create fails outright; A, used after it, publishes.
	world.Device.FailCreates = 1u;
	world.Pool.AddGpuUse(meshB);
	world.Pool.AddGpuUse(meshA);
	world.Tick();
	EXPECT_EQ(world.Device.NamesOf(EOp::Create), Names({ "Models/B.gltf#mesh:#flat", "Models/A.gltf#mesh:#flat" }));
	EXPECT_EQ(world.Device.FailedCreates, 1u);
	EXPECT_EQ(world.Device.NamesOf(EOp::Publish), Names({ "Models/A.gltf#mesh:#flat" }));
	EXPECT_TRUE(world.Pool.GetSlotState(meshB).bFailed);
	EXPECT_EQ(world.Pool.GetBuffers(meshB), nullptr);
	EXPECT_EQ(CountLines(capture, FailureCode()), 1u);
	const FString line = FirstLineWith(capture, FailureCode());
	EXPECT_TRUE(line.Contains("Models/B.gltf#mesh:#flat")) << line.CStr();
	const FString chain = FRT_WITH_DEV_TOOLS
		? FString("the mesh of Models/B.gltf")
		: FString::Format("the mesh of model {:016x}", world.Table.GetId64(modelB).Value);
	EXPECT_TRUE(line.Contains(chain)) << "the referrer chain: " << line.CStr();
	EXPECT_TRUE(line.Contains("its GPU buffers could not be created")) << line.CStr();

	// D's set is made, but one of the buffers it needs has no native resource for I/O: it fails too, and the set it got is
	// released at the next tick; C, used after it, publishes.
	world.Device.DropRtNativeForIo = 1u;
	world.Pool.AddGpuUse(meshD);
	world.Pool.AddGpuUse(meshC);
	world.Tick();
	EXPECT_EQ(world.Device.NamesOf(EOp::Publish), Names({ "Models/A.gltf#mesh:#flat", "Models/C.gltf#mesh:#flat" }));
	EXPECT_TRUE(world.Pool.GetSlotState(meshD).bFailed);
	EXPECT_EQ(world.Pool.GetBuffers(meshD), nullptr);
	EXPECT_EQ(CountLines(capture, FailureCode()), 2u);
	EXPECT_EQ(CountLines(capture, "Models/D.gltf#mesh:#flat (the mesh of"), 1u);
	EXPECT_EQ(CountLines(capture, "its GPU buffers could not be created"), 2u);
	world.Tick();
	EXPECT_EQ(world.Device.NamesOf(EOp::Release), Names({ "Models/D.gltf#mesh:#flat" })) << "the set D got";

	// No write was issued for either: each tick's batch has its one good mesh's group alone.
	const std::vector<CGpuWriteGate::SIssued> issued = world.Gate.GetIssued();
	ASSERT_EQ(issued.size(), 2u);
	for (const CGpuWriteGate::SIssued& batch : issued)
	{
		EXPECT_EQ(batch.GroupEnds.size(), 1u);
	}
	const SGeometryPoolStats stats = world.Pool.GetStats();
	EXPECT_EQ(stats.Failed, 2u);
	EXPECT_EQ(stats.Published, 2u);
	EXPECT_EQ(stats.BuffersCreated, 6u) << "A's and C's";
	EXPECT_EQ(stats.Released, 1u) << "D's set";
	// A use again does not try again: a failed mesh waits for a replacement.
	world.Pool.RemoveGpuUse(meshB);
	world.Pool.AddGpuUse(meshB);
	world.Tick();
	EXPECT_EQ(world.Device.CountOps(EOp::Create), 4u);
	ASSERT_NE(world.Blas(world.NewSlot("Model A"), meshA), nullptr);
	ASSERT_NE(world.Blas(world.NewSlot("Model C"), meshC), nullptr);
	EXPECT_TRUE(world.Pool.IsIdle()) << "a failed mesh holds up no idle";
	EXPECT_EQ(world.Device.GetLiveSetCount(), 2u);
	ExpectClean(world);
}

// M9b decision 4: the last use keeps the published buffers, charged, with the pool's TickSerial of that RemoveGpuUse as its kept
// tick; a new use re-uses them as they are (no create, no write, the stats' published, uploaded and cooked uploads unmoved)
// and takes them out of the kept set; the LRU (Trim) releases a kept version - the charge at once, its buffers at the next
// tick - and a new use then writes it again from the same CPU blocks. How it was seen to fail: at M9a's code the last use
// released the buffers (GetBuffers null, the charge 0, a Release at the next tick).
TEST(GpuGeometryPoolTest, TheLastRemoveGpuUseKeepsThePublishedBuffersCharged)
{
	CGeometryWorld world;
	const SSyntheticMesh a = world.Mesh(50u, 150u, 2u, 1u);
	const HAsset mesh = world.AddMesh("A", a);
	EXPECT_EQ(a.Streams.Vertices.Block.GetRefCount(), 2u) << "the test's span and the pool's copy";
	world.Pool.AddGpuUse(mesh);
	world.Tick();
	const SGeometryBuffers* const published = world.Pool.GetBuffers(mesh);
	ASSERT_NE(published, nullptr);
	EXPECT_EQ(a.Streams.Vertices.Block.GetRefCount(), 3u) << "and the published version's copy";
	const void* const firstSource = world.Gate.GetIssued()[0].Writes[0].SourceMemory;
	const uint32 firstSrv = published->Gpu.IndexSrv;
	const SGeometryPoolStats before = world.Pool.GetStats();

	world.Tick();
	world.Tick();
	world.Pool.RemoveGpuUse(mesh);   // the pool's TickSerial: 1 at Attach, + 1 at each of the 3 ticks
	SGeometryPoolSlotState state = world.Pool.GetSlotState(mesh);
	EXPECT_EQ(world.Pool.GetBuffers(mesh), published) << "still drawable from the same version";
	EXPECT_TRUE(state.bPublished);
	EXPECT_TRUE(state.bKept);
	EXPECT_EQ(state.KeptTick, 4u);
	EXPECT_EQ(state.Uses, 0u);
	EXPECT_EQ(state.Bytes, PlacedOf(a)) << "still charged";
	EXPECT_EQ(world.Pool.GetResidentBytes(), PlacedOf(a));
	EXPECT_EQ(world.Pool.GetStats().KeptBytes, PlacedOf(a));
	world.Tick();
	EXPECT_EQ(world.Device.CountOps(EOp::Release), 0u) << "RemoveGpuUse never releases";
	EXPECT_EQ(world.Device.GetLiveSetCount(), 1u);
	EXPECT_TRUE(world.Pool.IsIdle()) << "a kept version is no work";

	world.Pool.AddGpuUse(mesh);   // re-used: no write
	world.Tick();
	state = world.Pool.GetSlotState(mesh);
	EXPECT_FALSE(state.bKept);
	EXPECT_EQ(state.KeptTick, 0u);
	EXPECT_EQ(state.IndexSrv, firstSrv) << "the same buffers";
	EXPECT_EQ(world.Device.CountOps(EOp::Create), 1u) << "no create";
	EXPECT_EQ(world.Gate.GetIssuedCount(), 1u) << "no write";
	SGeometryPoolStats stats = world.Pool.GetStats();
	EXPECT_EQ(stats.Published, before.Published);
	EXPECT_EQ(stats.UploadedBytes, before.UploadedBytes);
	EXPECT_EQ(stats.UploadsCooked, before.UploadsCooked);
	EXPECT_EQ(stats.KeptBytes, 0u);

	// Kept again, then released by the LRU: the charge at once, the buffers at the next tick; written again on a use.
	world.Pool.RemoveGpuUse(mesh);
	EXPECT_EQ(world.Pool.GetSlotState(mesh).KeptTick, 6u) << "a new kept tick: the last one counts";
	EXPECT_EQ(world.Pool.Trim(1u, ETrimReason::Budget), PlacedOf(a));
	EXPECT_EQ(world.Pool.GetBuffers(mesh), nullptr);
	EXPECT_EQ(world.Pool.GetResidentBytes(), 0u);
	EXPECT_TRUE(world.Pool.GetSlotState(mesh).bAdmitted) << "the CPU streams stay";
	EXPECT_FALSE(world.Pool.GetSlotState(mesh).bKept);
	EXPECT_EQ(a.Streams.Vertices.Block.GetRefCount(), 2u);
	EXPECT_EQ(world.Device.CountOps(EOp::Release), 0u) << "released by the next tick, behind its frame's fence";
	world.Tick();
	EXPECT_EQ(world.Device.CountOps(EOp::Release), 1u);
	EXPECT_EQ(world.Device.GetLiveSetCount(), 0u);

	world.Pool.AddGpuUse(mesh);
	world.Tick();
	EXPECT_EQ(world.Device.CountOps(EOp::Create), 2u) << "written again";
	ExpectSetHolds(world.PublishedSet(mesh), a);
	const std::vector<CGpuWriteGate::SIssued> issued = world.Gate.GetIssued();
	ASSERT_EQ(issued.size(), 2u);
	EXPECT_EQ(issued[1].Writes[0].SourceMemory, firstSource) << "from the same CPU blocks";
	stats = world.Pool.GetStats();
	EXPECT_EQ(stats.Used, 1u);
	EXPECT_EQ(stats.Published, 1u) << "distinct meshes";
	EXPECT_EQ(stats.BuffersCreated, 6u);
	EXPECT_EQ(stats.Released, 1u);
	EXPECT_EQ(stats.LruReleases, 1u);
	EXPECT_EQ(stats.UploadedBytes, 2u * (a.VertexBytes.size() + a.IndexBytes.size() + a.RtVertexBytes.size()));
	EXPECT_EQ(CheckWrites(world, world.Gate.GetMaxReadBytes()), FString());
	ExpectClean(world);
}

// M9b decision 8: Admit of an owner whose current version is kept (a reload) releases it - it is stale - and the replacement
// stays Admitted, unwritten, until a use asks for it: no write for an unused mesh. A use then writes the replacement alone.
// How it was seen to fail: without the release in Admit the stale version stayed published and charged (kept) beside the
// replacement.
TEST(GpuGeometryPoolTest, AReplacementAdmittedOverAKeptVersionReleasesItAndIsWrittenOnlyWhenAUseAsks)
{
	CGeometryWorld world;
	const SSyntheticMesh first = world.Mesh(20u, 60u, 1u, 1u);
	const SSyntheticMesh second = world.Mesh(24u, 72u, 1u, 2u);
	const HAsset mesh = world.AddMesh("A", first);
	world.Pool.AddGpuUse(mesh);
	world.Tick();
	world.Pool.RemoveGpuUse(mesh);
	ASSERT_TRUE(world.Pool.GetSlotState(mesh).bKept);

	world.Replace(mesh, second);
	SGeometryPoolSlotState state = world.Pool.GetSlotState(mesh);
	EXPECT_FALSE(state.bKept);
	EXPECT_FALSE(state.bPublished) << "the stale version is released at once";
	EXPECT_FALSE(state.bQueued) << "nothing is written for an unused mesh";
	EXPECT_EQ(world.Pool.GetResidentBytes(), 0u);
	EXPECT_EQ(world.Pool.GetStats().KeptBytes, 0u);
	world.Tick();
	world.Tick();
	EXPECT_EQ(world.Device.NamesOf(EOp::Release), Names({ "A" }));
	EXPECT_EQ(world.Device.CountOps(EOp::Create), 1u) << "the replacement is not written";
	EXPECT_EQ(world.Gate.GetIssuedCount(), 1u);

	world.Pool.AddGpuUse(mesh);
	world.Tick();
	EXPECT_EQ(world.Device.CountOps(EOp::Create), 2u);
	ExpectSetHolds(world.PublishedSet(mesh), second);
	EXPECT_EQ(world.Pool.GetSlotState(mesh).PublishedContentVersion, 2u);
	EXPECT_EQ(world.Pool.GetStats().Replaced, 0u) << "nothing visible was replaced: the kept version went at the Admit";
	EXPECT_EQ(world.Pool.GetStats().Released, 1u);
	ExpectClean(world);
}

// M9b decision 4 with a write in flight ([44]): a version whose last use goes while its batch writes it publishes as usual
// and is kept from then on, with the TickSerial of that RemoveGpuUse as its kept tick, whatever tick it publishes in; the
// walk skips it while it is Writing or Written, and releases it only once it published. A queued version whose last use goes
// is unqueued: nothing is created or written. The walk really runs in both windows: the budget is 0 and B, another mesh,
// is kept (charged) in each, so every TickCpu there is over budget with something kept, and releases B alone; A ranks
// before B (the same kept tick and no charge in the Writing window, the older tick in the Written one), so a walk that took
// a version not yet published would take A first. The budget comes from the attached desc, not the dev budget seam; but
// only the dev report-timeout seam lets a batch outlive its tick (decision 26's 30 s otherwise), so Release skips this
// case, as it skips this file's other in-flight cases (Release covers the unqueued version in GeometryBudgetPressureTest's
// walk case). How it was seen to fail: at M9a's code the write in flight was released at its report (bReleaseOnReport),
// never published; with the walk's candidate test made "no use and a current version" (published or not), A went in the
// Writing window's walk.
TEST(GpuGeometryPoolTest, AVersionWhoseLastUseWentWhileItsWriteWasInFlightPublishesThenIsKeptWithThatTick)
{
	SGeometryWorldDesc desc;
	desc.Gpu.DeterministicGpuBudgetMB = 1u;   // a 1 MiB total, all of it the textures' share: geometry's budget is 0
	desc.Gpu.IoStagingMB = 0u;
	desc.Gpu.GpuTextureShare = 1.0f;
	CGeometryWorld world(desc);
	if (!world.HasSeam())
	{
		GTEST_SKIP() << "needs the dev seam: a batch outlives its tick only past decision 26's 30 s otherwise";
	}
	ASSERT_EQ(world.Pool.GetBudgetBytes(), 0u);
	const test::CLogCapture capture;
	const SSyntheticMesh a = world.Mesh(40u, 120u, 2u, 1u);
	const SSyntheticMesh queued = world.Mesh(30u, 90u, 1u, 2u);
	const SSyntheticMesh other = world.Mesh(20u, 60u, 1u, 3u);
	const HAsset meshA = world.AddMesh("A", a);
	const HAsset meshQ = world.AddMesh("Q", queued);
	const HAsset meshB = world.AddMesh("B", other);
	world.Pool.AddGpuUse(meshB);
	world.Tick();   // TickSerial 2: B published
	ASSERT_TRUE(world.Pool.GetSlotState(meshB).bPublished);
	world.Gate.HoldNext(1u);
	world.Pool.AddGpuUse(meshA);
	world.TickPastTheSeam();   // TickSerial 3: A's write in flight
	ASSERT_EQ(world.Pool.GetStats().ReportTimeouts, 1u);
	world.Pool.AddGpuUse(meshQ);
	world.Pool.RemoveGpuUse(meshQ);
	EXPECT_FALSE(world.Pool.GetSlotState(meshQ).bQueued) << "a queued version is unqueued";

	// The Writing window: A's last use goes (its kept tick: 3), and B's, so B is kept and the pool over budget.
	world.Pool.RemoveGpuUse(meshA);
	world.Pool.RemoveGpuUse(meshB);
	EXPECT_TRUE(world.Pool.GetSlotState(meshA).bQueued) << "still being written";
	EXPECT_FALSE(world.Pool.GetSlotState(meshA).bKept) << "not kept before it publishes";
	ASSERT_EQ(world.Pool.GetStats().KeptBytes, PlacedOf(other));
	ASSERT_GT(world.Pool.GetResidentBytes(), world.Pool.GetBudgetBytes()) << "the walk runs";
	world.TickCpu();
	EXPECT_EQ(world.Pool.GetStats().LruReleases, 1u)
		<< "the walk ran and took B alone: it skips a version being written";
	EXPECT_FALSE(world.Pool.GetSlotState(meshB).bPublished);
	EXPECT_TRUE(world.Pool.GetSlotState(meshA).bQueued) << "A still being written";

	// The Written window: B used again (written again in a tick of its own while A's batch is held) and kept again at 4.
	world.Pool.AddGpuUse(meshB);
	world.Tick();   // TickSerial 4: B published again, A's batch still held
	ASSERT_TRUE(world.Pool.GetSlotState(meshB).bPublished);
	world.Pool.RemoveGpuUse(meshB);
	ASSERT_EQ(world.Pool.GetStats().KeptBytes, PlacedOf(other));
	ASSERT_TRUE(world.Gate.Release(1u));   // A's batch: the second issued (B's first write the first)
	world.TickCpu();                       // the report taken in (Written), then the walk
	EXPECT_TRUE(world.Pool.GetSlotState(meshA).bQueued) << "written, not yet published";
	EXPECT_EQ(world.Pool.GetStats().LruReleases, 2u)
		<< "the walk ran and took B alone: nor one written and not yet published";
	EXPECT_FALSE(world.Pool.GetSlotState(meshB).bPublished);
	EXPECT_EQ(world.Pool.GetStats().KeptBytes, 0u);

	world.Tick();   // TickSerial 5: A published
	const SGeometryPoolSlotState state = world.Pool.GetSlotState(meshA);
	EXPECT_TRUE(state.bPublished) << "published as usual";
	EXPECT_TRUE(state.bKept);
	EXPECT_EQ(state.KeptTick, 3u) << "the tick of the RemoveGpuUse, not of its publication";
	EXPECT_EQ(world.Pool.GetStats().KeptBytes, PlacedOf(a));
	EXPECT_EQ(world.Device.NamesOf(EOp::Publish), Names({ "B", "B", "A" }));
	EXPECT_EQ(world.Device.NamesOf(EOp::Create), Names({ "B", "A", "B" })) << "Q never created";

	world.TickCpu();
	EXPECT_EQ(world.Pool.GetStats().LruReleases, 3u) << "published: the walk releases it now";
	EXPECT_EQ(world.Pool.GetResidentBytes(), 0u);
	EXPECT_EQ(world.Pool.GetStats().KeptBytes, 0u);
	world.Tick();
	EXPECT_EQ(world.Device.NamesOf(EOp::Release), Names({ "B", "B", "A" }));
	EXPECT_EQ(CountLines(capture, "GPU geometry writes not reported"), 1u);
	ExpectClean(world);
}

TEST(GpuGeometryPoolTest, ASecondUseAndAReplacementKeepTheUseCountAndWriteOneBufferSetEach)
{
	CGeometryWorld world;
	const SSyntheticMesh first = world.Mesh(20u, 60u, 1u, 1u);
	const SSyntheticMesh second = world.Mesh(24u, 72u, 1u, 2u);
	const HAsset mesh = world.AddMesh("A", first);
	world.Pool.AddGpuUse(mesh);
	world.Pool.AddGpuUse(mesh);   // a second model entry
	EXPECT_EQ(world.Pool.GetSlotState(mesh).Uses, 2u);
	world.Tick();
	EXPECT_EQ(world.Device.CountOps(EOp::Create), 1u) << "one buffer set for both uses";

	world.Replace(mesh, second);
	EXPECT_EQ(world.Pool.GetSlotState(mesh).Uses, 2u) << "a ContentVersion change keeps the uses";
	world.Tick();
	EXPECT_EQ(world.Device.CountOps(EOp::Create), 2u) << "the new version once";
	EXPECT_EQ(world.Pool.GetSlotState(mesh).Uses, 2u);
	EXPECT_EQ(world.Pool.GetSlotState(mesh).PublishedContentVersion, 2u);
	ExpectSetHolds(world.PublishedSet(mesh), second);

	world.Pool.RemoveGpuUse(mesh);
	EXPECT_NE(world.Pool.GetBuffers(mesh), nullptr) << "one use left";
	EXPECT_FALSE(world.Pool.GetSlotState(mesh).bKept);
	world.Pool.RemoveGpuUse(mesh);
	EXPECT_NE(world.Pool.GetBuffers(mesh), nullptr) << "kept at zero uses (M9b decision 4)";
	EXPECT_TRUE(world.Pool.GetSlotState(mesh).bKept);
	world.Pool.RemoveGpuUse(mesh);   // none left: nothing
	EXPECT_EQ(world.Pool.GetSlotState(mesh).Uses, 0u);
	world.Tick();
	EXPECT_EQ(world.Device.GetLiveSetCount(), 1u) << "the replaced version's set went; the kept one stays";
	EXPECT_EQ(world.Pool.GetStats().Used, 1u);
	EXPECT_EQ(world.Pool.GetStats().Replaced, 1u);
	EXPECT_EQ(world.Pool.GetStats().Released, 1u);
	ExpectClean(world);
}

TEST(GpuGeometryPoolTest, UnknownOwnersAndStaleGenerationsAreNoOps)
{
	CGeometryWorld world;
	const SSyntheticMesh a = world.Mesh(20u, 60u, 1u, 1u);
	const SSyntheticMesh b = world.Mesh(30u, 90u, 1u, 2u);
	const HAsset never = world.NewSlot("Never admitted");
	world.Pool.AddGpuUse(never);
	world.Pool.RemoveGpuUse(never);
	world.Pool.ReleaseBlas(never);
	world.Pool.Remove(never);
	world.Pool.CancelReplacement(never);
	EXPECT_EQ(world.Pool.GetBuffers(never), nullptr);
	EXPECT_FALSE(world.Pool.GetSlotState(never).bAdmitted);
	EXPECT_EQ(world.Pool.GetBuffers(HAsset {}), nullptr);
	world.Tick();
	EXPECT_TRUE(world.Device.Ops.empty());

	// Mesh A and its model, then both slots freed and their indices reused (the table's LIFO free list) by B and its model.
	const HAsset meshA = world.AddMesh("A", a);
	const HAsset modelA = world.NewSlot("Model A");
	world.Pool.AddGpuUse(meshA);
	world.Tick();
	ASSERT_NE(world.Blas(modelA, meshA), nullptr);
	world.Pool.ReleaseBlas(modelA);
	world.Pool.RemoveGpuUse(meshA);
	world.Pool.Remove(meshA);
	world.Table.FreeSlot(modelA);
	world.Table.FreeSlot(meshA);
	const HAsset meshB = world.AddMesh("B", b);
	const HAsset modelB = world.NewSlot("Model B");
	ASSERT_EQ(meshB.Index, meshA.Index) << "the index was reused";
	ASSERT_NE(meshB.Generation, meshA.Generation);
	ASSERT_EQ(modelB.Index, modelA.Index);
	world.Pool.AddGpuUse(meshB);
	world.Tick();
	ASSERT_NE(world.Blas(modelB, meshB), nullptr);
	const size_t opsBefore = world.Device.Ops.size();

	world.Pool.AddGpuUse(meshA);
	world.Pool.RemoveGpuUse(meshA);
	world.Pool.RemoveGpuUse(meshA);
	world.Pool.ReleaseBlas(modelA);
	world.Pool.CancelReplacement(meshA);
	world.Pool.Remove(meshA);
	EXPECT_EQ(world.Pool.GetBuffers(meshA), nullptr);
	EXPECT_FALSE(world.Pool.GetSlotState(meshA).bAdmitted);
	world.Tick();
	EXPECT_EQ(world.Device.Ops.size(), opsBefore) << "nothing created, published or released for a stale owner";
	const SGeometryPoolSlotState stateB = world.Pool.GetSlotState(meshB);
	EXPECT_EQ(stateB.Uses, 1u) << "B's use count untouched";
	EXPECT_TRUE(stateB.bPublished);
	ExpectSetHolds(world.PublishedSet(meshB), b);
	EXPECT_EQ(world.Pool.GetStats().BlasBytes, world.Device.Blases.back().Bytes) << "B's model keeps its BLAS";
	EXPECT_TRUE(world.Pool.IsIdle());
	ExpectClean(world);
}

// ---------------- Writes in flight (the dev seam lets a batch outlive its tick) ----------------

TEST(GpuGeometryPoolTest, RemoveWithAWriteInFlightReleasesTheBuffersOnlyAfterTheReport)
{
	CGeometryWorld world;
	if (!world.HasSeam())
	{
		GTEST_SKIP() << "needs the dev seam: a batch outlives its tick only past decision 26's 30 s otherwise";
	}
	test::CLogCapture capture;
	const SSyntheticMesh a = world.Mesh(40u, 120u, 2u, 1u);
	const HAsset mesh = world.AddMesh("A", a);
	world.Gate.HoldNext(1u);
	world.Pool.AddGpuUse(mesh);
	world.TickPastTheSeam();
	EXPECT_EQ(world.Pool.GetStats().ReportTimeouts, 1u);
	EXPECT_TRUE(world.Pool.GetSlotState(mesh).bQueued) << "its write in flight";
	EXPECT_FALSE(world.Pool.IsIdle());

	world.Pool.Remove(mesh);
	EXPECT_FALSE(world.Pool.GetSlotState(mesh).bAdmitted);
	EXPECT_EQ(world.Pool.GetResidentBytes(), 0u);
	world.Tick();
	EXPECT_EQ(world.Device.CountOps(EOp::Release), 0u) << "not while its write may still land";
	EXPECT_EQ(a.Streams.Vertices.Block.GetRefCount(), 2u) << "its source kept until the report";

	ASSERT_TRUE(world.Gate.Release(0u));
	world.Tick();
	EXPECT_EQ(world.Device.CountOps(EOp::Release), 1u) << "after the report";
	EXPECT_EQ(world.Device.CountOps(EOp::Publish), 0u) << "never published";
	EXPECT_EQ(a.Streams.Vertices.Block.GetRefCount(), 1u) << "the pool's copies gone";
	EXPECT_TRUE(world.Pool.IsIdle());
	EXPECT_EQ(CountLines(capture, "GPU geometry writes not reported"), 1u);
	ExpectClean(world);
}

TEST(GpuGeometryPoolTest, ASlotReusedWhileItsOldMeshIsStillWrittenGetsItsOwnBytesAndTheOldReportPublishesNothing)
{
	CGeometryWorld world(ReportsLaterThanTheSeam());
	if (!world.HasSeam())
	{
		GTEST_SKIP() << "needs the dev seam: a batch outlives its tick only past decision 26's 30 s otherwise";
	}
	test::CLogCapture capture;
	const SSyntheticMesh a = world.Mesh(40u, 120u, 2u, 1u);
	const SSyntheticMesh b = world.Mesh(40u, 120u, 2u, 2u);   // the same sizes, other bytes
	const HAsset meshA = world.AddMesh("A", a);
	world.Gate.HoldNext(1u);
	world.Pool.AddGpuUse(meshA);
	world.TickPastTheSeam();
	ASSERT_EQ(world.Pool.GetStats().ReportTimeouts, 1u);

	// A unloads with its write in flight; its slot is freed and its index reused by B, admitted and used before A's report.
	world.Pool.Remove(meshA);
	world.Table.FreeSlot(meshA);
	const HAsset meshB = world.AddMesh("B", b);
	ASSERT_EQ(meshB.Index, meshA.Index) << "the free list reused the index";
	ASSERT_NE(meshB.Generation, meshA.Generation);
	world.Pool.AddGpuUse(meshB);
	world.Pool.AddGpuUse(meshA);   // a stale entry of A's: nothing
	world.Tick();
	EXPECT_EQ(world.Device.NamesOf(EOp::Publish), Names({ "B" }));
	EXPECT_EQ(world.Pool.GetSlotState(meshB).Uses, 1u);
	ExpectSetHolds(world.PublishedSet(meshB), b);
	EXPECT_EQ(world.Device.CountOps(EOp::Release), 0u) << "A's buffers stay while its write may still land";

	ASSERT_TRUE(world.Gate.Release(0u));
	world.Tick();
	EXPECT_EQ(world.Device.NamesOf(EOp::Publish), Names({ "B" })) << "A's report publishes nothing";
	EXPECT_EQ(world.Device.NamesOf(EOp::Release), Names({ "A" })) << "A's buffers go after its report";
	const CFakeGeometryDevice::SBufferSet* const set = world.PublishedSet(meshB);
	ASSERT_NE(set, nullptr);
	EXPECT_EQ(set->Name, FString("B"));
	EXPECT_TRUE(set->Read(EGeometryStream::Vertices) == b.VertexBytes)
		<< "B's buffers hold B's bytes (read back through the fake)";
	EXPECT_TRUE(set->Read(EGeometryStream::Indices) == b.IndexBytes);
	EXPECT_TRUE(set->Read(EGeometryStream::RtVertices) == b.RtVertexBytes);
	EXPECT_EQ(world.Pool.GetBuffers(meshA), nullptr);
	EXPECT_EQ(world.Pool.GetStats().Published, 1u);
	EXPECT_EQ(CountLines(capture, "GPU geometry writes not reported"), 1u) << "A's batch alone outlived its tick";
	ExpectClean(world);
}

TEST(GpuGeometryPoolTest, AUseThatComesBackBeforeALateReportPublishesKeepsTheMeshWrittenAndPublished)
{
	CGeometryWorld world;
	if (!world.HasSeam())
	{
		GTEST_SKIP() << "needs the dev seam: a batch outlives its tick only past decision 26's 30 s otherwise";
	}
	const test::CLogCapture capture;
	const SSyntheticMesh a = world.Mesh(40u, 120u, 2u, 1u);
	const SSyntheticMesh b = world.Mesh(30u, 90u, 1u, 2u);
	const HAsset meshA = world.AddMesh("A", a);
	const HAsset meshB = world.AddMesh("B", b);
	world.Pool.AddGpuUse(meshA);
	world.Pool.AddGpuUse(meshB);
	world.Gate.HoldNext(1u);
	world.TickPastTheSeam();
	ASSERT_EQ(world.Pool.GetStats().ReportTimeouts, 1u);

	// The 600-frame rule takes A's last use while its write is in flight; the report then arrives and the next Pump's CPU
	// tick takes it in (both versions written, not yet published); B's last use goes only then. Both models are drawn
	// again in that frame's geometry-use pass, before its GPU tick.
	world.Pool.RemoveGpuUse(meshA);
	ASSERT_TRUE(world.Gate.Release(0u));
	world.TickCpu();
	EXPECT_TRUE(world.Pool.GetSlotState(meshA).bQueued) << "written, not yet published";
	world.Pool.RemoveGpuUse(meshB);
	world.Pool.AddGpuUse(meshA);
	world.Pool.AddGpuUse(meshB);
	world.Tick();

	EXPECT_EQ(world.Device.NamesOf(EOp::Publish), Names({ "A", "B" })) << "a use came back: published, not released";
	ExpectSetHolds(world.PublishedSet(meshA), a);
	ExpectSetHolds(world.PublishedSet(meshB), b);
	EXPECT_EQ(world.Device.CountOps(EOp::Create), 2u) << "written once";
	EXPECT_EQ(world.Device.CountOps(EOp::Release), 0u);
	for (const HAsset mesh : { meshA, meshB })
	{
		const SGeometryPoolSlotState state = world.Pool.GetSlotState(mesh);
		EXPECT_EQ(state.Uses, 1u);
		EXPECT_TRUE(state.bPublished);
		EXPECT_FALSE(state.bQueued);
	}
	EXPECT_EQ(world.Pool.GetResidentBytes(), PlacedOf(a) + PlacedOf(b));
	const HAsset modelA = world.NewSlot("Model A");
	const HAsset modelB = world.NewSlot("Model B");
	(void)world.Ask(modelA, meshA);
	(void)world.Ask(modelB, meshB);
	EXPECT_FALSE(world.Pool.IsIdle()) << "two BLAS records queued (M9b decision 18)";
	ASSERT_NE(world.Blas(modelA, meshA), nullptr);
	ASSERT_NE(world.Blas(modelB, meshB), nullptr);
	EXPECT_TRUE(world.Pool.IsIdle());
	EXPECT_EQ(CountLines(capture, "GPU geometry writes not reported"), 1u);
	ExpectClean(world);
}

TEST(GpuGeometryPoolTest, ABarrierCancelWritesTheNewestVersionAgainAndReleasesACurrentOneAReplacementSuperseded)
{
	SGeometryWorldDesc desc;
	desc.Fake.Mode = CFakeIoBackend::EMode::ManualStep;   // nothing reports until the test, or a cancel, says so
	desc.Fake.bReportCancelledAtOnce = true;
	desc.Fake.bCancelledReadsMayLand = false;
	CGeometryWorld world(desc);
	if (!world.HasSeam())
	{
		GTEST_SKIP() << "needs the dev seam: a batch outlives its tick only past decision 26's 30 s otherwise";
	}
	const test::CLogCapture capture;
	const SSyntheticMesh a = world.Mesh(40u, 120u, 2u, 1u);
	const SSyntheticMesh b = world.Mesh(30u, 90u, 1u, 2u);
	const SSyntheticMesh c = world.Mesh(20u, 60u, 1u, 3u);
	const SSyntheticMesh c2 = world.Mesh(24u, 72u, 1u, 4u);
	const SSyntheticMesh nothing = world.Mesh(0u, 0u);
	const HAsset meshA = world.AddMesh("A", a);
	const HAsset meshB = world.AddMesh("B", b);
	const HAsset meshC = world.AddMesh("C", c);
	for (const HAsset mesh : { meshA, meshB, meshC })
	{
		world.Pool.AddGpuUse(mesh);
	}
	world.TickPastTheSeam();
	ASSERT_EQ(world.Pool.GetStats().ReportTimeouts, 1u);

	// Reloads while that batch is in flight: B's mesh is empty now (no triangles), C's another one. Then a module barrier's
	// CancelAll: the three groups report cancelled, none of their writes landed.
	world.Replace(meshB, nothing);
	world.Replace(meshC, c2);
	world.Dispatcher.DrainForBarrier();
	world.TickPastTheSeam();
	EXPECT_EQ(world.Pool.GetStats().ReportTimeouts, 2u) << "the next batch is the test's too";
	const std::vector<CGpuWriteGate::SIssued> issued = world.Gate.GetIssued();
	ASSERT_EQ(issued.size(), 2u);
	ASSERT_EQ(issued[1].GroupEnds.size(), 2u)
		<< "A's current version again, and C's replacement: no group for a superseded version";
	EXPECT_EQ(world.Device.FindByNative(issued[1].Writes.front().NativeResource), &world.Device.Sets[0])
		<< "A's buffers kept";
	EXPECT_EQ(world.Device.FindByNative(issued[1].Writes.back().NativeResource), &world.Device.Sets[3])
		<< "C's replacement's";
	EXPECT_EQ(world.Device.CountOps(EOp::Create), 4u);
	EXPECT_EQ(world.Pool.GetBuffers(meshB), nullptr) << "the empty replacement took B's place, with no buffers";
	EXPECT_FALSE(world.Pool.GetSlotState(meshB).bQueued);

	EXPECT_EQ(world.Fake.CompleteAll(), 1u);
	world.Tick();
	EXPECT_EQ(world.Device.NamesOf(EOp::Publish), Names({ "A", "C" }));
	ExpectSetHolds(world.PublishedSet(meshA), a);
	ExpectSetHolds(world.PublishedSet(meshC), c2);
	EXPECT_TRUE(world.Device.Sets[1].bReleased) << "B's buffers, never written";
	EXPECT_TRUE(world.Device.Sets[2].bReleased) << "C's old version's buffers, never written";
	EXPECT_EQ(b.Streams.Vertices.Block.GetRefCount(), 1u) << "the superseded versions leave the pool";
	EXPECT_EQ(c.Streams.Vertices.Block.GetRefCount(), 1u);
	EXPECT_EQ(world.Pool.GetStats().Replaced, 0u) << "neither B's nor C's old version was ever published";
	EXPECT_EQ(world.Pool.GetStats().Published, 2u);
	EXPECT_EQ(world.Pool.GetResidentBytes(), PlacedOf(a) + PlacedOf(c2));
	ASSERT_NE(world.Blas(world.NewSlot("Model A"), meshA), nullptr);
	ASSERT_NE(world.Blas(world.NewSlot("Model C"), meshC), nullptr);
	EXPECT_TRUE(world.Pool.IsIdle()) << "B's empty mesh needs no BLAS";
	EXPECT_EQ(world.Device.GetLiveSetCount(), 2u);
	EXPECT_EQ(CountLines(capture, "GPU geometry writes not reported"), 2u);
	ExpectClean(world);
}

// ---------------- Replacement (decision 33) ----------------

TEST(GpuGeometryPoolTest, AReplacementKeepsTheOldVersionPublishedUntilItsOwnPublishes)
{
	CGeometryWorld world;
	const SSyntheticMesh first = world.Mesh(60u, 180u, 3u, 1u);
	const SSyntheticMesh second = world.Mesh(80u, 300u, 5u, 2u);
	const HAsset mesh = world.AddMesh("A", first);
	world.Pool.AddGpuUse(mesh);
	world.Tick();
	const uint32 firstSrv = world.Pool.GetBuffers(mesh)->Gpu.IndexSrv;

	world.Replace(mesh, second);
	const SGeometryBuffers* before = world.Pool.GetBuffers(mesh);
	ASSERT_NE(before, nullptr);
	EXPECT_EQ(before->Sections.size(), 3u) << "the old sections until the new buffers publish";
	EXPECT_EQ(before->ContentVersion, 1u);
	EXPECT_EQ(before->Gpu.IndexSrv, firstSrv);
	EXPECT_TRUE(world.Pool.GetSlotState(mesh).bQueued);
	EXPECT_TRUE(world.Pool.GetSlotState(mesh).bPublished);

	world.Tick();
	const SGeometryBuffers* const after = world.Pool.GetBuffers(mesh);
	ASSERT_NE(after, nullptr);
	EXPECT_EQ(after->Sections.size(), 5u);
	EXPECT_EQ(after->ContentVersion, 2u);
	EXPECT_NE(after->Gpu.IndexSrv, firstSrv);
	ExpectSetHolds(world.PublishedSet(mesh), second);
	EXPECT_EQ(world.Pool.GetSlotState(mesh).Bytes, PlacedOf(second));
	EXPECT_EQ(world.Pool.GetStats().Replaced, 1u);
	EXPECT_EQ(world.Pool.GetStats().Published, 1u) << "a replacement's publication counts in Replaced";
	world.Tick();
	EXPECT_EQ(world.Device.CountOps(EOp::Release), 1u) << "the old buffers, after the new ones published";
	EXPECT_TRUE(world.Device.Sets[0].bReleased);
	ExpectClean(world);
}

TEST(GpuGeometryPoolTest, AReplacementAdmittedBeforeItsPayloadSwapIsWrittenOnlyAfterItAndRecordsTheSwappedVersion)
{
	CGeometryWorld world;
	const SSyntheticMesh first = world.Mesh(60u, 180u, 3u, 1u);
	const SSyntheticMesh second = world.Mesh(80u, 300u, 5u, 2u);
	const SSyntheticMesh third = world.Mesh(30u, 90u, 2u, 3u);
	const HAsset mesh = world.AddMesh("A", first);
	const HAsset model = world.AddModel("Model A", mesh);
	world.Pool.AddGpuUse(mesh);
	world.Tick();
	ASSERT_NE(world.Blas(model, mesh), nullptr);
	const uint32 firstSrv = world.Pool.GetBuffers(mesh)->Gpu.IndexSrv;

	// A reload's shadow finalized in a Wait-scope Pump admits its mesh at once, while the swap of its payload into the slot
	// waits for the next full Pump's step 7: a GPU tick in between writes nothing, and the version published stays.
	world.Admit(mesh, second);
	world.Tick();
	EXPECT_EQ(world.Device.CountOps(EOp::Create), 1u) << "not written before its payload took the slot";
	ASSERT_NE(world.Pool.GetBuffers(mesh), nullptr);
	EXPECT_EQ(world.Pool.GetBuffers(mesh)->Gpu.IndexSrv, firstSrv);
	EXPECT_EQ(world.Pool.GetBuffers(mesh)->Sections.size(), 3u);
	SGeometryPoolSlotState state = world.Pool.GetSlotState(mesh);
	EXPECT_TRUE(state.bPublished);
	EXPECT_TRUE(state.bQueued) << "the newest version waits";
	EXPECT_EQ(state.PublishedContentVersion, 1u);
	EXPECT_FALSE(world.Pool.IsIdle()) << "a used mesh's newest version is not written yet";

	// The swap (ContentVersion 2), then the GPU tick: written, and published under the version its bytes are.
	(void)world.Table.BumpContentVersion(mesh);
	world.Tick();
	ExpectSetHolds(world.PublishedSet(mesh), second);
	ASSERT_NE(world.Pool.GetBuffers(mesh), nullptr);
	EXPECT_EQ(world.Pool.GetBuffers(mesh)->ContentVersion, world.Table.GetContentVersion(mesh));
	EXPECT_EQ(world.Pool.GetSlotState(mesh).PublishedContentVersion, 2u);
	const SBlasEntry* const rebuilt = world.Blas(model, mesh);
	ASSERT_NE(rebuilt, nullptr);
	EXPECT_EQ(rebuilt->MeshContentVersion, 2u);
	EXPECT_EQ(world.Device.CountOps(EOp::BuildBlas), 2u);

	// A shadow admitted the same way and then discarded unswapped (its Unload: CancelReplacement) after a GPU tick: it is
	// dropped, never published, and the slot's payload and the published version still agree.
	world.Admit(mesh, third);
	world.Tick();
	world.Pool.CancelReplacement(mesh);
	world.Tick();
	EXPECT_EQ(world.Device.CountOps(EOp::Create), 2u);
	ExpectSetHolds(world.PublishedSet(mesh), second);
	EXPECT_EQ(world.Pool.GetBuffers(mesh)->ContentVersion, 2u);
	EXPECT_EQ(third.Streams.Vertices.Block.GetRefCount(), 1u) << "no reference of the pool's left";
	EXPECT_EQ(first.Streams.Vertices.Block.GetRefCount(), 1u);
	EXPECT_TRUE(world.Pool.IsIdle());
	EXPECT_EQ(world.Pool.GetStats().Replaced, 1u);
	ExpectClean(world);
}

TEST(GpuGeometryPoolTest, AFailedFirstWriteOfAReplacementPublishesTheOldVersionUnderItsOwnContentVersion)
{
	// Cross-piece finding G3-5: a mesh admitted and not drawn (A, ContentVersion 1), reloaded (B admitted, then swapped in:
	// 2) and then shown, whose replacement's first write is refused: the pool writes A again ("the mesh loaded before stays")
	// and publishes A's buffers under A's version, the one its bytes were admitted under, not the slot's live one (B's), so
	// GetBuffers, GetSlotState (the inspector) and the BLAS key all say 1 while A is drawn. A later replacement that publishes
	// carries its own version again.
	CGeometryWorld world;
	const test::CLogCapture capture;
	const SSyntheticMesh first = world.Mesh(60u, 180u, 3u, 1u);
	const SSyntheticMesh second = world.Mesh(80u, 300u, 5u, 2u);
	const SSyntheticMesh third = world.Mesh(30u, 90u, 2u, 3u);
	const HAsset mesh = world.AddMesh("A", first);
	const HAsset model = world.AddModel("Model A", mesh);
	world.Replace(mesh, second);
	ASSERT_EQ(world.Table.GetContentVersion(mesh), 2u);
	world.Gate.RefuseGroup(0u, 0u);   // B's write: the first batch's only group
	world.Pool.AddGpuUse(mesh);
	world.Tick();
	EXPECT_EQ(CountLines(capture, "the mesh loaded before stays"), 1u);
	EXPECT_EQ(world.Pool.GetBuffers(mesh), nullptr) << "nothing published yet: A is written at the next tick";

	world.Tick();
	ExpectSetHolds(world.PublishedSet(mesh), first);
	const SGeometryBuffers* const buffers = world.Pool.GetBuffers(mesh);
	ASSERT_NE(buffers, nullptr);
	EXPECT_EQ(buffers->Sections.size(), 3u) << "A's sections";
	EXPECT_EQ(buffers->ContentVersion, 1u) << "A's bytes are drawn: their version is A's, not the slot's live one";
	EXPECT_EQ(world.Pool.GetSlotState(mesh).PublishedContentVersion, 1u);
	EXPECT_FALSE(world.Pool.IsCopyCurrent(mesh)) << "the slot's payload (B) is not what is drawn";
	const SBlasEntry* const blas = world.Blas(model, mesh);
	ASSERT_NE(blas, nullptr);
	EXPECT_EQ(blas->MeshContentVersion, 1u);

	world.Replace(mesh, third);
	world.Tick();
	ExpectSetHolds(world.PublishedSet(mesh), third);
	ASSERT_NE(world.Pool.GetBuffers(mesh), nullptr);
	EXPECT_EQ(world.Pool.GetBuffers(mesh)->ContentVersion, 3u);
	EXPECT_EQ(world.Pool.GetSlotState(mesh).PublishedContentVersion, world.Table.GetContentVersion(mesh));
	EXPECT_TRUE(world.Pool.IsCopyCurrent(mesh));
	EXPECT_EQ(world.Blas(model, mesh)->MeshContentVersion, 3u);
	ExpectClean(world);
}

TEST(GpuGeometryPoolTest, AReplacementWithAnotherSectionCountHeldAndThenRefusedLeavesTheOldSectionsAndBuffersPublished)
{
	CGeometryWorld world(ReportsLaterThanTheSeam());
	if (!world.HasSeam())
	{
		GTEST_SKIP() << "needs the dev seam: a batch outlives its tick only past decision 26's 30 s otherwise";
	}
	const SSyntheticMesh first = world.Mesh(60u, 180u, 3u, 1u);
	const SSyntheticMesh second = world.Mesh(80u, 300u, 5u, 2u);
	const HAsset mesh = world.AddMesh("A", first);
	const HAsset model = world.AddModel("Model A", mesh);
	world.Pool.AddGpuUse(mesh);
	world.Tick();
	ASSERT_NE(world.Blas(model, mesh), nullptr);
	const uint32 firstSrv = world.Pool.GetBuffers(mesh)->Gpu.IndexSrv;
	test::CLogCapture capture;

	world.Replace(mesh, second);
	world.Gate.HoldNext(1u);
	world.TickPastTheSeam();
	EXPECT_EQ(world.Pool.GetStats().ReportTimeouts, 1u);
	ASSERT_NE(world.Pool.GetBuffers(mesh), nullptr);
	EXPECT_EQ(world.Pool.GetBuffers(mesh)->Sections.size(), 3u) << "held: the old sections stay";
	EXPECT_EQ(world.Pool.GetBuffers(mesh)->Gpu.IndexSrv, firstSrv);

	ASSERT_TRUE(world.Gate.Release(1u, true));
	world.Tick();
	const SGeometryBuffers* const buffers = world.Pool.GetBuffers(mesh);
	ASSERT_NE(buffers, nullptr);
	EXPECT_EQ(buffers->Sections.size(), 3u) << "refused: the old sections stay";
	EXPECT_EQ(buffers->Gpu.IndexSrv, firstSrv) << "and the old buffers";
	EXPECT_EQ(buffers->ContentVersion, 1u);
	ExpectSetHolds(world.PublishedSet(mesh), first);
	const SGeometryPoolSlotState state = world.Pool.GetSlotState(mesh);
	EXPECT_TRUE(state.bPublished);
	EXPECT_FALSE(state.bFailed);
	EXPECT_FALSE(state.bQueued);
	EXPECT_EQ(CountLines(capture, FailureCode()), 1u) << "once";
	EXPECT_TRUE(FirstLineWith(capture, FailureCode()).Contains("the mesh loaded before stays"));
	EXPECT_TRUE(FirstLineWith(capture, FailureCode()).Contains("refused"));
	EXPECT_EQ(world.Pool.GetStats().Failed, 1u);
	EXPECT_EQ(world.Pool.GetStats().Replaced, 0u);
	world.Tick();
	EXPECT_TRUE(world.Device.Sets[1].bReleased) << "the refused version's buffers";
	EXPECT_FALSE(world.Device.Sets[0].bReleased);
	const size_t builds = world.Device.CountOps(EOp::BuildBlas);
	EXPECT_NE(world.Blas(model, mesh), nullptr);
	EXPECT_EQ(world.Device.CountOps(EOp::BuildBlas), builds) << "the BLAS over the old version stays";
	ExpectClean(world);
}

TEST(GpuGeometryPoolTest, ASupersededReplacementQueuedOrInFlightLeaksNoBufferAndNoBlock)
{
	CGeometryWorld world(ReportsLaterThanTheSeam());
	std::vector<SSyntheticMesh> versions;
	for (uint32 v = 0u; v < 5u; ++v)
	{
		versions.push_back(world.Mesh(20u + v, 60u, 1u, 1u + v));
	}
	const HAsset mesh = world.AddMesh("A", versions[0]);
	world.Pool.AddGpuUse(mesh);
	world.Tick();
	world.Replace(mesh, versions[1]);
	world.Replace(mesh, versions[2]);   // before any write of the first replacement
	world.Tick();
	EXPECT_EQ(world.Device.CountOps(EOp::Create), 2u) << "the superseded version was never created";
	ExpectSetHolds(world.PublishedSet(mesh), versions[2]);
	EXPECT_EQ(versions[1].Streams.Vertices.Block.GetRefCount(), 1u) << "no reference of the pool's left";
	EXPECT_EQ(versions[0].Streams.Vertices.Block.GetRefCount(), 1u);

	if (world.HasSeam())
	{
		const test::CLogCapture capture;
		world.Gate.HoldNext(1u);
		world.Replace(mesh, versions[3]);
		world.TickPastTheSeam();   // its write in flight past the bound
		world.Replace(mesh, versions[4]);
		world.Tick();
		ExpectSetHolds(world.PublishedSet(mesh), versions[4]);
		ASSERT_TRUE(world.Gate.Release(2u));
		world.Tick();
		EXPECT_EQ(world.Device.CountOps(EOp::Create), 4u);
		EXPECT_FALSE(world.Device.Sets[2].bPublished) << "the superseded version never publishes";
		EXPECT_TRUE(world.Device.Sets[2].bReleased);
		EXPECT_EQ(versions[3].Streams.Vertices.Block.GetRefCount(), 1u);
		EXPECT_EQ(world.Pool.GetStats().Replaced, 2u);
		EXPECT_EQ(CountLines(capture, "GPU geometry writes not reported"), 1u);
	}
	world.Tick();
	EXPECT_EQ(world.Device.GetLiveSetCount(), 1u) << "the published version's alone";
	ExpectClean(world);
}

TEST(GpuGeometryPoolTest, CancelReplacementKeepsThePublishedVersionAndWritesTheCurrentOneWhenTheReplacementStoodInForIt)
{
	CGeometryWorld world;
	const SSyntheticMesh first = world.Mesh(20u, 60u, 1u, 1u);
	const SSyntheticMesh second = world.Mesh(30u, 90u, 2u, 2u);
	const SSyntheticMesh third = world.Mesh(40u, 120u, 1u, 3u);

	// Published, then a reload's shadow unloaded unswapped before its write: nothing is written, the old version stays.
	const HAsset published = world.AddMesh("Published", first);
	world.Pool.AddGpuUse(published);
	world.Tick();
	world.Admit(published, second);
	world.Pool.CancelReplacement(published);
	world.Tick();
	EXPECT_EQ(world.Device.CountOps(EOp::Create), 1u);
	ExpectSetHolds(world.PublishedSet(published), first);

	// Never written, a replacement pending when its first use comes: the newest version is the one queued; once the
	// replacement is cancelled the current one is written instead.
	const HAsset unused = world.AddMesh("Unused", second);
	world.Admit(unused, third);
	world.Pool.AddGpuUse(unused);
	world.Pool.CancelReplacement(unused);
	world.Tick();
	EXPECT_EQ(world.Device.CountOps(EOp::Create), 2u) << "one version written";
	ExpectSetHolds(world.PublishedSet(unused), second);
	EXPECT_EQ(third.Streams.Vertices.Block.GetRefCount(), 1u);
	EXPECT_EQ(world.Pool.GetStats().Replaced, 0u);
	ExpectClean(world);
}

// M9a amendment G4: the reload cutoff asks the pool whether the version an owner's payload describes is the one its uses
// draw or is on its way (IsCopyCurrent). False from a failed first write and from a replacement's failed write (the version
// before stays drawn), until another replacement is admitted - true while it waits and once it publishes; false after a
// replacement that superseded the swapped-in payload's pending version is cancelled unswapped; a cancelled replacement that
// superseded nothing leaves it true, and an owner the pool does not hold answers true.
TEST(
	GpuGeometryPoolTest,
	IsCopyCurrentIsFalseFromAFailedWriteOrACancelledSupersedingReplacementUntilAnotherReplacementIsAdmitted)
{
	CGeometryWorld world;
	std::vector<SSyntheticMesh> a;
	for (uint32 v = 0u; v < 7u; ++v)
	{
		a.push_back(world.Mesh(20u + v, 60u, 1u, 10u + v));
	}
	const SSyntheticMesh b = world.Mesh(30u, 90u, 2u, 20u);
	const SSyntheticMesh b2 = world.Mesh(36u, 108u, 3u, 21u);
	world.Gate.RefuseGroup(0u, 1u);   // B's first write
	const HAsset meshA = world.AddMesh("A", a[0]);
	const HAsset meshB = world.AddMesh("B", b);
	EXPECT_TRUE(world.Pool.IsCopyCurrent(meshA)) << "admitted, written at its first use";
	world.Pool.AddGpuUse(meshA);
	world.Pool.AddGpuUse(meshB);
	world.Tick();   // batch 0: A published, B refused
	EXPECT_TRUE(world.Pool.IsCopyCurrent(meshA));
	ASSERT_TRUE(world.Pool.GetSlotState(meshB).bFailed);
	EXPECT_FALSE(world.Pool.IsCopyCurrent(meshB)) << "its first write failed";
	world.Replace(meshB, b2);
	EXPECT_TRUE(world.Pool.IsCopyCurrent(meshB)) << "a replacement on its way";
	world.Tick();   // batch 1: B's replacement
	ExpectSetHolds(world.PublishedSet(meshB), b2);
	EXPECT_TRUE(world.Pool.IsCopyCurrent(meshB));

	// A replacement whose write is refused: A's first version stays drawn under the second's payload.
	world.Gate.RefuseGroup(2u, 0u);
	world.Replace(meshA, a[1]);
	EXPECT_TRUE(world.Pool.IsCopyCurrent(meshA)) << "on its way";
	world.Tick();   // batch 2: refused
	ExpectSetHolds(world.PublishedSet(meshA), a[0]);
	EXPECT_FALSE(world.Pool.IsCopyCurrent(meshA));
	world.Replace(meshA, a[2]);
	EXPECT_TRUE(world.Pool.IsCopyCurrent(meshA));
	world.Tick();   // batch 3
	ExpectSetHolds(world.PublishedSet(meshA), a[2]);
	EXPECT_TRUE(world.Pool.IsCopyCurrent(meshA));

	// A shadow's replacement cancelled unswapped, nothing pending before it: the published version is the payload's.
	world.Admit(meshA, a[3]);
	world.Pool.CancelReplacement(meshA);
	EXPECT_TRUE(world.Pool.IsCopyCurrent(meshA));

	// The fifth version swapped in, its write pending; the sixth's replacement supersedes it and is cancelled unswapped: the
	// third version is drawn under the fifth's payload until another replacement is admitted.
	world.Replace(meshA, a[4]);
	world.Admit(meshA, a[5]);
	EXPECT_TRUE(world.Pool.IsCopyCurrent(meshA));
	world.Pool.CancelReplacement(meshA);
	EXPECT_FALSE(world.Pool.IsCopyCurrent(meshA));
	world.Tick();
	ExpectSetHolds(world.PublishedSet(meshA), a[2]);
	EXPECT_FALSE(world.Pool.IsCopyCurrent(meshA));
	world.Replace(meshA, a[6]);
	EXPECT_TRUE(world.Pool.IsCopyCurrent(meshA));
	world.Tick();
	ExpectSetHolds(world.PublishedSet(meshA), a[6]);
	EXPECT_TRUE(world.Pool.IsCopyCurrent(meshA));

	EXPECT_TRUE(world.Pool.IsCopyCurrent(HAsset {})) << "an owner the pool does not hold";
	world.Pool.Remove(meshB);
	EXPECT_TRUE(world.Pool.IsCopyCurrent(meshB));
	world.Tick();
	ExpectClean(world);
}

// The cutoff judges a reload in a full Pump's step 3; the pool takes a batch's reports in at its step 8 (TickCpu) or the GPU
// tick. A replacement's write whose batch reported its failure in between is lost already: IsCopyCurrent answers false from
// that report on, so a rebuild of the same bytes judged then retries the upload instead of being cut off.
TEST(GpuGeometryPoolTest, IsCopyCurrentIsFalseOnceAWritesBatchReportedItsFailureBeforeATickTookTheReportIn)
{
	CGeometryWorld world(ReportsLaterThanTheSeam());
	if (!world.HasSeam())
	{
		GTEST_SKIP() << "needs the dev seam: a batch outlives its tick only past decision 26's 30 s otherwise";
	}
	const SSyntheticMesh first = world.Mesh(20u, 60u, 1u, 40u);
	const SSyntheticMesh second = world.Mesh(30u, 90u, 2u, 41u);
	const HAsset mesh = world.AddMesh("A", first);
	world.Pool.AddGpuUse(mesh);
	world.Tick();   // batch 0: the first version published
	ExpectSetHolds(world.PublishedSet(mesh), first);
	test::CLogCapture capture;

	world.Replace(mesh, second);   // swapped in; its write goes in the next tick
	world.Gate.HoldNext(1u);
	world.TickPastTheSeam();   // batch 1: in flight past its tick
	EXPECT_TRUE(world.Pool.IsCopyCurrent(mesh)) << "on its way";
	ASSERT_TRUE(world.Gate.Release(1u, true));   // its batch reports the write refused; no tick has taken that in
	EXPECT_EQ(world.Pool.GetStats().Failed, 0u) << "not taken in yet";
	EXPECT_FALSE(world.Pool.IsCopyCurrent(mesh)) << "a failure its batch reported is a lost copy already";
	world.TickCpu();   // the next full Pump's step 8
	EXPECT_EQ(world.Pool.GetStats().Failed, 1u);
	EXPECT_EQ(CountLines(capture, FailureCode()), 1u);
	EXPECT_FALSE(world.Pool.IsCopyCurrent(mesh)) << "and stays so once taken in";
	world.Tick();
	ExpectSetHolds(world.PublishedSet(mesh), first);
	world.Replace(mesh, second);
	EXPECT_TRUE(world.Pool.IsCopyCurrent(mesh)) << "the retry on its way";
	world.Tick();
	ExpectSetHolds(world.PublishedSet(mesh), second);
	EXPECT_TRUE(world.Pool.IsCopyCurrent(mesh));
	ExpectClean(world);
}

// ---------------- Empty meshes ----------------

TEST(GpuGeometryPoolTest, AnEmptyMeshIsUsedWithNoCreateNoWriteNoBuffersAndNoBlas)
{
	CGeometryWorld world;
	const SSyntheticMesh nothing = world.Mesh(0u, 0u);        // FromMesh(SMesh())
	const SSyntheticMesh noTriangles = world.Mesh(24u, 0u);   // a glTF with no triangle mesh
	const SSyntheticMesh full = world.Mesh(30u, 90u, 1u, 3u);
	const HAsset empty = world.AddMesh("Empty", nothing);
	const HAsset points = world.AddMesh("Points", noTriangles);
	const HAsset model = world.NewSlot("Model");
	world.Pool.AddGpuUse(empty);
	world.Pool.AddGpuUse(points);
	world.Tick();
	EXPECT_EQ(world.Device.CountOps(EOp::Create), 0u);
	EXPECT_EQ(world.Gate.GetIssuedCount(), 0u) << "no write, so no batch";
	for (const HAsset mesh : { empty, points })
	{
		EXPECT_EQ(world.Pool.GetBuffers(mesh), nullptr);
		const SGeometryPoolSlotState state = world.Pool.GetSlotState(mesh);
		EXPECT_TRUE(state.bAdmitted);
		EXPECT_EQ(state.Uses, 1u);
		EXPECT_FALSE(state.bQueued);
		EXPECT_FALSE(state.bPublished);
		EXPECT_FALSE(state.bFailed);
		EXPECT_EQ(state.Bytes, 0u);
		EXPECT_EQ(world.Blas(model, mesh), nullptr);
	}
	EXPECT_EQ(world.Device.CountOps(EOp::BuildBlas), 0u);
	EXPECT_TRUE(world.Pool.IsIdle());
	EXPECT_EQ(world.Pool.GetStats().Used, 2u);
	EXPECT_EQ(world.Pool.GetStats().Published, 0u);

	// An empty replacement of a published mesh takes its buffers away, with no write.
	const HAsset mesh = world.AddMesh("Full", full);
	world.Pool.AddGpuUse(mesh);
	world.Tick();
	ASSERT_NE(world.Pool.GetBuffers(mesh), nullptr);
	world.Replace(mesh, nothing);
	world.Tick();
	EXPECT_EQ(world.Pool.GetBuffers(mesh), nullptr);
	EXPECT_EQ(world.Pool.GetSlotState(mesh).Bytes, 0u);
	EXPECT_EQ(world.Pool.GetResidentBytes(), 0u);
	EXPECT_EQ(world.Device.CountOps(EOp::Create), 1u);
	EXPECT_EQ(world.Gate.GetIssuedCount(), 1u);
	world.Tick();
	EXPECT_EQ(world.Device.GetLiveSetCount(), 0u);
	EXPECT_TRUE(world.Pool.IsIdle());
	ExpectClean(world);
}

// ---------------- BLAS (decision 30) ----------------

TEST(GpuGeometryPoolTest, ABlasIsBuiltOncePerMeshVersionAndOpacityAndAgainForEachNewKeyAModelAsksFor)
{
	CGeometryWorld world;
	const SSyntheticMesh a = world.Mesh(40u, 120u, 2u, 1u);
	const SSyntheticMesh a2 = world.Mesh(44u, 132u, 2u, 2u);
	const SSyntheticMesh a3 = world.Mesh(48u, 144u, 2u, 3u);
	const SSyntheticMesh b = world.Mesh(30u, 90u, 1u, 4u);
	const HAsset meshA = world.AddMesh("A", a);
	const HAsset meshB = world.AddMesh("B", b, true);   // a transient: counted apart
	const HAsset model = world.NewSlot("Model");
	world.Pool.AddGpuUse(meshA);
	world.Pool.AddGpuUse(meshB);
	world.Tick();

	const SBlasEntry* const first = world.Blas(model, meshA, 11u, "Model", { 1u, 0u });
	ASSERT_NE(first, nullptr);
	EXPECT_EQ(world.Device.CountOps(EOp::BuildBlas), 1u);
	EXPECT_EQ(world.Device.Blases.back().SectionCount, 2u) << "one geometry per section";
	EXPECT_EQ(world.Device.Blases.back().OpaqueSections, (std::vector<uint8> { 1u, 0u }));
	EXPECT_EQ(first->Mesh, meshA);
	EXPECT_EQ(first->MeshContentVersion, 1u);
	EXPECT_EQ(first->OpacitySignature, 11u);
	EXPECT_EQ(first->RequestFrame, world.Frame);
	EXPECT_FALSE(first->bCompacted);
	EXPECT_TRUE(first->bCompactionQueried);
	EXPECT_EQ(world.Blas(model, meshA, 11u, "Model", { 1u, 0u }), first) << "the same inputs: no build";
	EXPECT_EQ(world.Device.CountOps(EOp::BuildBlas), 1u);

	EXPECT_NE(world.Blas(model, meshA, 12u, "Model", { 0u, 0u }), nullptr);
	EXPECT_EQ(world.Device.CountOps(EOp::BuildBlas), 2u) << "the opacity changed: another key's record";
	world.Tick();
	EXPECT_EQ(world.Device.CountOps(EOp::ReleaseBlas), 1u)
		<< "a new object per key, the old record released with its one model";

	world.Replace(meshA, a2);
	world.Tick();
	const SBlasEntry* const rebuilt = world.Blas(model, meshA, 12u, "Model", { 0u, 0u });
	ASSERT_NE(rebuilt, nullptr);
	EXPECT_EQ(world.Device.CountOps(EOp::BuildBlas), 3u) << "the mesh's version changed";
	EXPECT_EQ(rebuilt->MeshContentVersion, 2u);
	EXPECT_EQ(world.Device.Blases.back().Set, world.Pool.GetBuffers(meshA)->Gpu.Index) << "built over the new buffers";

	// A replacement admitted before its payload swap: no new buffers until the swap, so the BLAS stays; then built again over
	// the new ones.
	world.Admit(meshA, a3);
	world.Tick();
	EXPECT_EQ(world.Blas(model, meshA, 12u, "Model", { 0u, 0u }), rebuilt);
	EXPECT_EQ(world.Device.CountOps(EOp::BuildBlas), 3u) << "the published version did not change";
	(void)world.Table.BumpContentVersion(meshA);
	world.Tick();
	const SBlasEntry* const third = world.Blas(model, meshA, 12u, "Model", { 0u, 0u });
	ASSERT_NE(third, nullptr);
	EXPECT_EQ(world.Device.CountOps(EOp::BuildBlas), 4u);
	EXPECT_EQ(third->MeshContentVersion, 3u);

	const SBlasEntry* const other = world.Blas(model, meshB, 12u, "Model");
	ASSERT_NE(other, nullptr);
	EXPECT_EQ(world.Device.CountOps(EOp::BuildBlas), 5u) << "the model's mesh changed";
	EXPECT_EQ(other->Mesh, meshB);
	const SGeometryPoolStats stats = world.Pool.GetStats();
	EXPECT_EQ(stats.BlasBuilt, 5u);
	EXPECT_EQ(stats.BlasBuiltCooked, 4u) << "the transient's apart";
	EXPECT_EQ(stats.BlasBytes, world.Device.Blases.back().Bytes) << "one record a model names";
	ExpectClean(world);
}

TEST(GpuGeometryPoolTest, AFailedBlasBuildLogsOnceIsNotBuiltAgainForTheSameInputsAndHoldsUpNoIdle)
{
	CGeometryWorld world;
	const SSyntheticMesh a = world.Mesh(40u, 120u, 2u, 1u);
	const SSyntheticMesh b = world.Mesh(30u, 90u, 1u, 2u);
	const HAsset meshA = world.AddMesh("A", a);
	const HAsset meshB = world.AddMesh("B", b);
	const HAsset modelA = world.NewSlot("Model A");
	const HAsset modelB = world.NewSlot("Model B");
	world.Pool.AddGpuUse(meshA);
	world.Pool.AddGpuUse(meshB);
	world.Tick();
	const test::CLogCapture capture;
	world.Device.FailBuilds = 1u;
	EXPECT_EQ(world.Blas(modelA, meshA, 1u, "Model A"), nullptr) << "its build failed";
	ASSERT_NE(world.Blas(modelB, meshB, 1u, "Model B"), nullptr) << "a neighbour's builds";
	EXPECT_EQ(CountLines(capture, "could not be built"), 1u);
	EXPECT_TRUE(FirstLineWith(capture, "could not be built").Contains("Model A"))
		<< FirstLineWith(capture, "could not be built").CStr();
	// M9b decision 17: the GPU scene draws a model without its BLAS in raster, an inactive TLAS instance, so the line says so.
	EXPECT_TRUE(FirstLineWith(capture, "could not be built").Contains(": its model is drawn but not ray traced"))
		<< FirstLineWith(capture, "could not be built").CStr();
	EXPECT_TRUE(world.Pool.IsIdle()) << "a failed build is settled, as a failed write is";

	// The next frames ask for the same BLAS: nothing is built again (the device would fail it alike), nothing logged again.
	for (uint32 frame = 0u; frame < 3u; ++frame)
	{
		world.Tick();
		EXPECT_EQ(world.Blas(modelA, meshA, 1u, "Model A"), nullptr);
	}
	EXPECT_EQ(world.Device.CountOps(EOp::BuildBlas), 2u);
	EXPECT_EQ(CountLines(capture, "could not be built"), 1u);
	EXPECT_TRUE(world.Pool.IsIdle());
	EXPECT_EQ(world.Pool.GetStats().BlasBuilt, 1u) << "B's";
	EXPECT_EQ(world.Pool.GetStats().BlasBytes, world.Device.Blases.back().Bytes);

	// Another input (the opacity) builds again, and succeeds.
	const SBlasEntry* const built = world.Blas(modelA, meshA, 2u, "Model A");
	ASSERT_NE(built, nullptr);
	EXPECT_EQ(built->OpacitySignature, 2u);
	EXPECT_EQ(world.Device.CountOps(EOp::BuildBlas), 3u);
	EXPECT_TRUE(world.Pool.IsIdle());

	// Released (the 600-frame rule) with its use kept: no record is asked for, so the pool is idle (M9b decision 18); asked
	// for again, the new record is queued (not idle), and its failed build settles again.
	world.Pool.ReleaseBlas(modelA);
	EXPECT_TRUE(world.Pool.IsIdle());
	EXPECT_EQ(world.Ask(modelA, meshA, 2u, "Model A"), nullptr);
	EXPECT_FALSE(world.Pool.IsIdle()) << "its record is queued";
	world.Device.FailBuilds = 1u;
	EXPECT_EQ(world.Blas(modelA, meshA, 2u, "Model A"), nullptr);
	EXPECT_TRUE(world.Pool.IsIdle());
	EXPECT_EQ(CountLines(capture, "could not be built"), 2u) << "a new record's failure, logged once";
	world.Pool.ReleaseBlas(modelA);
	world.Pool.Remove(meshA);
	world.Tick();
	EXPECT_TRUE(world.Pool.IsIdle());
	ExpectClean(world);
}

TEST(GpuGeometryPoolTest, AHiddenModelsKeptUseAsksForNoBlasSoAMeshPublishedForItLeavesThePoolIdle)
{
	// Cross-piece finding G4-6, kept by M9b decision 18: idle asks only that the BLAS queue be empty, never counts GPU uses. A
	// model drawn once while its mesh had no published buffers (its write refused: no BLAS can be built) and hidden since
	// keeps its use until today's 600-Update rule; its mesh published by a reload is asked for by no drawn model, so the pool
	// is idle at once. Drawn again, the model's record is queued and built in that Update.
	CGeometryWorld world;
	const test::CLogCapture capture;
	const SSyntheticMesh first = world.Mesh(60u, 180u, 3u, 1u);
	const SSyntheticMesh second = world.Mesh(80u, 300u, 5u, 2u);
	const HAsset mesh = world.AddMesh("A", first);
	const HAsset model = world.AddModel("Model A", mesh);
	world.Gate.RefuseGroup(0u, 0u);
	world.Pool.AddGpuUse(mesh);
	world.Tick();
	EXPECT_EQ(world.Blas(model, mesh), nullptr) << "no published buffers to build over";
	EXPECT_TRUE(world.Pool.GetSlotState(mesh).bFailed);
	EXPECT_TRUE(world.Pool.IsIdle());

	// Hidden from here on: no EnsureBlas, no new use; the reload publishes for its kept use.
	world.Replace(mesh, second);
	world.Tick();
	ASSERT_NE(world.Pool.GetBuffers(mesh), nullptr);
	EXPECT_EQ(world.Pool.GetSlotState(mesh).Uses, 1u);
	EXPECT_TRUE(world.Pool.IsIdle()) << "the only use is a hidden model's: nothing is queued";
	for (uint32 frame = 0u; frame < 3u; ++frame)
	{
		world.Tick();
		EXPECT_TRUE(world.Pool.IsIdle()) << "frame " << frame;
	}

	// Drawn again: its BLAS is built in that Update.
	world.Tick();
	ASSERT_NE(world.Blas(model, mesh), nullptr);
	EXPECT_EQ(world.Device.CountOps(EOp::BuildBlas), 1u);
	EXPECT_TRUE(world.Pool.IsIdle());
	ExpectClean(world);
}

TEST(GpuGeometryPoolTest, CompactionRunsAtTheBuildFramePlusThreeInUseOrderAndThePoolIsIdleWhileItIsPending)
{
	CGeometryWorld world;
	const SSyntheticMesh a = world.Mesh(40u, 120u, 2u, 1u);
	const SSyntheticMesh b = world.Mesh(30u, 90u, 3u, 2u);
	const HAsset meshA = world.AddMesh("A", a);
	const HAsset meshB = world.AddMesh("B", b);
	const HAsset model1 = world.NewSlot("M1");
	const HAsset model2 = world.NewSlot("M2");
	world.Pool.AddGpuUse(meshA);
	world.Pool.AddGpuUse(meshB);
	world.Tick();
	EXPECT_TRUE(world.Pool.IsIdle()) << "published, and no record asked for yet";
	(void)world.Ask(model2, meshB, 1u, "M2");
	(void)world.Ask(model1, meshA, 1u, "M1");
	EXPECT_FALSE(world.Pool.IsIdle()) << "two records queued";
	world.Pool.ServeBlasQueue(world.Render);
	ASSERT_NE(world.Pool.FindBlas(model2), nullptr);
	ASSERT_NE(world.Pool.FindBlas(model1), nullptr);
	EXPECT_TRUE(world.Pool.IsIdle()) << "a pending compaction is not work";
	const uint64 built = world.Pool.GetStats().BlasBytes;
	const uint64 buildFrame = world.Frame;

	for (uint64 frame = buildFrame; frame < buildFrame + graphics::rhi::MaxFramesInFlight + 1u; ++frame)
	{
		world.Render.FrameNumber = frame;
		world.Pool.UpdateCompaction(world.Render);
		EXPECT_EQ(world.Device.CountOps(EOp::RequestCompaction), 0u) << "frame " << frame;
		EXPECT_TRUE(world.Pool.IsIdle());
	}
	world.Render.FrameNumber = buildFrame + graphics::rhi::MaxFramesInFlight + 1u;
	world.Pool.UpdateCompaction(world.Render);
	EXPECT_EQ(world.Device.NamesOf(EOp::RequestCompaction), Names({ "M2", "M1" })) << "in use order";
	EXPECT_EQ(world.Device.CountOps(EOp::Compact), 2u);
	EXPECT_EQ(world.Pool.GetStats().Compacted, 2u);
	EXPECT_EQ(world.Pool.GetStats().BlasBytes, built / 2u) << "the compacted sizes";
	EXPECT_EQ(world.Device.GetLiveBlasCount(), 2u) << "the sources released";
	const SBlasEntry* const entry = world.Blas(model1, meshA, 1u, "M1");
	ASSERT_NE(entry, nullptr);
	EXPECT_TRUE(entry->bCompacted);
	EXPECT_FALSE(entry->bCompactionQueried);
	EXPECT_EQ(world.Device.CountOps(EOp::BuildBlas), 2u) << "a compacted BLAS is not built again";

	// A structure that would not shrink stays as built (M3 asks for another opacity than M1's: a record of its own).
	world.Device.CompactedPercent = 100u;
	const HAsset model3 = world.NewSlot("M3");
	world.Pool.AddGpuUse(meshA);   // a second model entry
	ASSERT_NE(world.Blas(model3, meshA, 2u, "M3", { 0u, 1u }), nullptr);
	world.Render.FrameNumber += graphics::rhi::MaxFramesInFlight + 1u;
	world.Pool.UpdateCompaction(world.Render);
	world.Render.FrameNumber += 1u;
	world.Pool.UpdateCompaction(world.Render);
	EXPECT_EQ(world.Device.CountOps(EOp::RequestCompaction), 3u) << "once";
	EXPECT_EQ(world.Device.CountOps(EOp::Compact), 2u);
	EXPECT_EQ(world.Pool.GetStats().Compacted, 2u);
	EXPECT_TRUE(world.Pool.IsIdle());
	ExpectClean(world);
}

TEST(GpuGeometryPoolTest, RemovingAMeshReleasesTheBlasBuiltFromIt)
{
	CGeometryWorld world;
	const SSyntheticMesh a = world.Mesh(40u, 120u, 2u, 1u);
	const SSyntheticMesh b = world.Mesh(30u, 90u, 1u, 2u);
	const HAsset meshA = world.AddMesh("A", a);
	const HAsset meshB = world.AddMesh("B", b);
	const HAsset model1 = world.NewSlot("M1");
	const HAsset model2 = world.NewSlot("M2");
	world.Pool.AddGpuUse(meshA);
	world.Pool.AddGpuUse(meshB);
	world.Tick();
	ASSERT_NE(world.Blas(model1, meshA, 1u, "M1"), nullptr);
	ASSERT_NE(world.Blas(model2, meshB, 1u, "M2"), nullptr);
	const uint64 bytesB = world.Device.Blases[1].Bytes;

	world.Pool.Remove(meshA);
	EXPECT_EQ(world.Pool.GetStats().BlasBytes, bytesB) << "gone from the pool at once";
	EXPECT_EQ(world.Blas(model1, meshA, 1u, "M1"), nullptr);
	world.Tick();
	EXPECT_EQ(world.Device.NamesOf(EOp::ReleaseBlas), Names({ "M1" }));
	EXPECT_TRUE(world.Device.Blases[0].bReleased);
	EXPECT_FALSE(world.Device.Blases[1].bReleased) << "the other mesh's model keeps its own";
	EXPECT_TRUE(world.Device.Sets[0].bReleased) << "and the mesh's buffers";
	EXPECT_TRUE(world.Pool.IsIdle());
	ExpectClean(world);
}

// ---------------- Shared BLAS records (M9b decision 15) ----------------

// Two models over one mesh with equal opacity (Demo's Sphere and Light 1 after M9b's deduplication) name one record: one
// build, for its first asker, one entry both EnsureBlas calls return, released only when both models released it. Seen
// failing with the lookup never finding a record (a record per model, as before M9b): two builds, two entries.
TEST(GpuGeometryPoolTest, TwoModelsOverOneMeshWithEqualOpacityShareOneRecordBuiltOnceAndReleasedWithTheLastModel)
{
	CGeometryWorld world;
	const SSyntheticMesh a = world.Mesh(40u, 120u, 2u, 1u);
	const HAsset mesh = world.AddMesh("Sphere mesh", a, true);
	const HAsset sphere = world.AddModel("Sphere", mesh);
	const HAsset light = world.AddModel("Light 1", mesh);
	world.Pool.AddGpuUse(mesh);
	world.Pool.AddGpuUse(mesh);   // one use per model entry
	world.Tick();

	EXPECT_EQ(world.Ask(sphere, mesh, 5u, "Sphere"), nullptr) << "queued: EnsureBlas never builds";
	EXPECT_EQ(world.Ask(light, mesh, 5u, "Light 1"), nullptr);
	EXPECT_EQ(world.Device.CountOps(EOp::BuildBlas), 0u);
	EXPECT_EQ(world.Pool.GetStats().BlasQueued, 1u) << "one record for both";
	world.Pool.ServeBlasQueue(world.Render);
	const SBlasEntry* const shared = world.Pool.FindBlas(sphere);
	ASSERT_NE(shared, nullptr);
	EXPECT_EQ(world.Pool.FindBlas(light), shared) << "one record, one entry";
	EXPECT_EQ(world.Ask(sphere, mesh, 5u, "Sphere"), shared);
	EXPECT_EQ(world.Ask(light, mesh, 5u, "Light 1"), shared) << "both EnsureBlas return the same entry";
	EXPECT_EQ(world.Device.NamesOf(EOp::BuildBlas), Names({ "Sphere" })) << "built once, for its first asker";
	SGeometryPoolStats stats = world.Pool.GetStats();
	EXPECT_EQ(stats.BlasBuilt, 1u);
	EXPECT_EQ(stats.BlasBuiltCooked, 0u) << "a transient mesh's";
	EXPECT_EQ(stats.BlasBytes, world.Device.Blases[0].Bytes);
	EXPECT_EQ(world.Device.GetLiveBlasCount(), 1u);

	world.Pool.ReleaseBlas(sphere);
	EXPECT_EQ(world.Pool.FindBlas(sphere), nullptr);
	EXPECT_EQ(world.Pool.FindBlas(light), shared) << "the other model keeps it";
	world.Tick();
	EXPECT_EQ(world.Device.CountOps(EOp::ReleaseBlas), 0u);
	EXPECT_EQ(world.Pool.GetStats().BlasBytes, world.Device.Blases[0].Bytes);
	world.Pool.ReleaseBlas(light);
	EXPECT_EQ(world.Pool.FindBlas(light), nullptr);
	EXPECT_EQ(world.Pool.GetStats().BlasBytes, 0u) << "gone with its last model";
	world.Tick();
	EXPECT_EQ(world.Device.NamesOf(EOp::ReleaseBlas), Names({ "Sphere" }));
	EXPECT_EQ(world.Device.GetLiveBlasCount(), 0u);
	EXPECT_TRUE(world.Pool.IsIdle());
	ExpectClean(world);
}

// Unequal opacity over one mesh is two records, and so is unequal opacity under one signature (a signature only finds a
// record; its bytes confirm it): three builds, each with its model's flags. Seen failing with the bytes left out of the
// comparison: the third model shared the second's record (opaque flags { 1, 1 } built for { 0, 0 }).
TEST(GpuGeometryPoolTest, UnequalOpacityOverOneMeshIsTwoRecordsEvenUnderOneSignature)
{
	CGeometryWorld world;
	const SSyntheticMesh a = world.Mesh(40u, 120u, 2u, 1u);
	const HAsset mesh = world.AddMesh("A", a);
	const HAsset opaque = world.AddModel("Opaque", mesh);
	const HAsset cutout = world.AddModel("Cutout", mesh);
	const HAsset collision = world.AddModel("Collision", mesh);
	for (uint32 use = 0u; use < 3u; ++use)
	{
		world.Pool.AddGpuUse(mesh);
	}
	world.Tick();
	(void)world.Ask(opaque, mesh, 1u, "Opaque", { 1u, 1u });
	(void)world.Ask(cutout, mesh, 2u, "Cutout", { 1u, 0u });
	(void)world.Ask(collision, mesh, 1u, "Collision", { 0u, 0u });   // Opaque's signature, other bytes
	world.Pool.ServeBlasQueue(world.Render);
	ASSERT_EQ(world.Device.CountOps(EOp::BuildBlas), 3u);
	EXPECT_EQ(world.Device.Blases[0].OpaqueSections, (std::vector<uint8> { 1u, 1u }));
	EXPECT_EQ(world.Device.Blases[1].OpaqueSections, (std::vector<uint8> { 1u, 0u }));
	EXPECT_EQ(world.Device.Blases[2].OpaqueSections, (std::vector<uint8> { 0u, 0u }));
	const SBlasEntry* const first = world.Pool.FindBlas(opaque);
	ASSERT_NE(first, nullptr);
	EXPECT_NE(world.Pool.FindBlas(cutout), first);
	EXPECT_NE(world.Pool.FindBlas(collision), first);
	EXPECT_NE(world.Pool.FindBlas(collision), world.Pool.FindBlas(cutout));
	EXPECT_EQ(world.Pool.GetStats().BlasBuilt, 3u);
	ExpectClean(world);
}

// A mesh replacement gives every record over it a new key: each key the models ask for again is built once, whatever its
// model count (two models sharing one record, a third with other opacity: two builds, not three), each over the new
// buffers, and the old records go with their models. Seen failing with the lookup never finding a record: three builds.
TEST(GpuGeometryPoolTest, AMeshReplacementRebuildsEachRecordOnceWhateverItsModelCount)
{
	CGeometryWorld world;
	const SSyntheticMesh a = world.Mesh(40u, 120u, 2u, 1u);
	const SSyntheticMesh a2 = world.Mesh(44u, 132u, 2u, 2u);
	const HAsset mesh = world.AddMesh("A", a);
	const HAsset m1 = world.AddModel("M1", mesh);
	const HAsset m2 = world.AddModel("M2", mesh);
	const HAsset m3 = world.AddModel("M3", mesh);
	for (uint32 use = 0u; use < 3u; ++use)
	{
		world.Pool.AddGpuUse(mesh);
	}
	world.Tick();
	const auto askAll = [&world, mesh, m1, m2, m3] ()
	{
		(void)world.Ask(m1, mesh, 1u, "M1");
		(void)world.Ask(m2, mesh, 1u, "M2");
		(void)world.Ask(m3, mesh, 2u, "M3", { 0u, 1u });
		world.Pool.ServeBlasQueue(world.Render);
	};
	askAll();
	ASSERT_EQ(world.Device.CountOps(EOp::BuildBlas), 2u) << "two keys";
	EXPECT_EQ(world.Pool.FindBlas(m1), world.Pool.FindBlas(m2));

	world.Replace(mesh, a2);
	world.Tick();
	const uint32 newSet = world.Pool.GetBuffers(mesh)->Gpu.Index;
	askAll();
	EXPECT_EQ(world.Device.CountOps(EOp::BuildBlas), 4u) << "each record rebuilt once";
	EXPECT_EQ(world.Device.NamesOf(EOp::BuildBlas), Names({ "M1", "M3", "M1", "M3" }));
	for (size_t blas = 2u; blas < 4u; ++blas)
	{
		EXPECT_EQ(world.Device.Blases[blas].Set, newSet) << "built over the new buffers";
	}
	ASSERT_NE(world.Pool.FindBlas(m1), nullptr);
	EXPECT_EQ(world.Pool.FindBlas(m1), world.Pool.FindBlas(m2));
	EXPECT_EQ(world.Pool.FindBlas(m1)->MeshContentVersion, 2u);
	EXPECT_EQ(world.Pool.FindBlas(m3)->MeshContentVersion, 2u);
	world.Tick();
	EXPECT_EQ(world.Device.NamesOf(EOp::ReleaseBlas), Names({ "M1", "M3" }))
		<< "the old records, with their last models";
	EXPECT_EQ(world.Device.GetLiveBlasCount(), 2u);
	ExpectClean(world);
}

// Remove(mesh) releases every record over it, shared or not, built or queued: nothing names a BLAS of it, the BLAS bytes
// drop at once, the structures go at the next tick, a queued record is never built, and the models' later ReleaseBlas are
// no-ops. Seen failing with Remove leaving the records (EraseBlasesOf a no-op): the shared record's bytes stayed counted.
TEST(GpuGeometryPoolTest, RemovingAMeshReleasesTheSharedRecordsOverIt)
{
	CGeometryWorld world;
	const SSyntheticMesh a = world.Mesh(40u, 120u, 2u, 1u);
	const SSyntheticMesh b = world.Mesh(30u, 90u, 1u, 2u);
	const HAsset meshA = world.AddMesh("A", a);
	const HAsset meshB = world.AddMesh("B", b);
	const HAsset m1 = world.AddModel("M1", meshA);
	const HAsset m2 = world.AddModel("M2", meshA);
	const HAsset m3 = world.AddModel("M3", meshA);
	const HAsset m4 = world.AddModel("M4", meshA);
	const HAsset other = world.AddModel("Other", meshB);
	for (uint32 use = 0u; use < 4u; ++use)
	{
		world.Pool.AddGpuUse(meshA);
	}
	world.Pool.AddGpuUse(meshB);
	world.Tick();
	(void)world.Ask(m1, meshA, 1u, "M1");
	(void)world.Ask(m2, meshA, 1u, "M2");
	(void)world.Ask(m3, meshA, 2u, "M3", { 1u, 0u });
	(void)world.Ask(other, meshB, 1u, "Other");
	world.Pool.ServeBlasQueue(world.Render);
	ASSERT_EQ(world.Device.CountOps(EOp::BuildBlas), 3u);
	(void)world.Ask(m4, meshA, 3u, "M4", { 0u, 0u });   // queued when its mesh goes
	EXPECT_FALSE(world.Pool.IsIdle());

	world.Pool.Remove(meshA);
	EXPECT_EQ(world.Pool.GetStats().BlasBytes, world.Device.Blases[2].Bytes) << "only Other's record is left";
	for (const HAsset model : { m1, m2, m3, m4 })
	{
		EXPECT_EQ(world.Pool.FindBlas(model), nullptr);
	}
	EXPECT_TRUE(world.Pool.IsIdle()) << "the queued record went with its mesh";
	world.Pool.ServeBlasQueue(world.Render);
	EXPECT_EQ(world.Device.CountOps(EOp::BuildBlas), 3u) << "never built";
	world.Tick();
	EXPECT_EQ(world.Device.NamesOf(EOp::ReleaseBlas), Names({ "M1", "M3" }));
	const size_t ops = world.Device.Ops.size();
	for (const HAsset model : { m1, m2, m3, m4 })
	{
		world.Pool.ReleaseBlas(model);   // the GPU scene's 600-Update rule, later
	}
	world.Tick();
	EXPECT_EQ(world.Device.Ops.size(), ops) << "no-ops";
	EXPECT_NE(world.Pool.FindBlas(other), nullptr);
	ExpectClean(world);
}

// Compaction runs once per record (decision 15: at its build's frame + MaxFramesInFlight + 1), however many models name it:
// one query, one compaction, and both models see the compacted entry; the pool counts one compacted BLAS (the GPU scene's
// SSceneStats::BlasCompacted). Seen failing with the lookup never finding a record: two queries and two compactions; and
// with the count taken per model naming a compacted record (the scene's count before the fix): 2.
TEST(GpuGeometryPoolTest, CompactionIsCountedOncePerRecordWhateverItsModelCount)
{
	CGeometryWorld world;
	const SSyntheticMesh a = world.Mesh(40u, 120u, 2u, 1u);
	const HAsset mesh = world.AddMesh("A", a);
	const HAsset m1 = world.AddModel("M1", mesh);
	const HAsset m2 = world.AddModel("M2", mesh);
	world.Pool.AddGpuUse(mesh);
	world.Pool.AddGpuUse(mesh);
	world.Tick();
	(void)world.Ask(m1, mesh, 1u, "M1");
	(void)world.Ask(m2, mesh, 1u, "M2");
	world.Pool.ServeBlasQueue(world.Render);
	const SBlasEntry* const entry = world.Pool.FindBlas(m1);
	ASSERT_NE(entry, nullptr);
	EXPECT_EQ(entry->RequestFrame, world.Frame) << "its build's frame";
	const uint64 built = entry->Gpu.Bytes;
	EXPECT_EQ(world.Pool.CountCompactedBlases(), 0u);
	for (uint64 frame = world.Frame; frame <= world.Frame + graphics::rhi::MaxFramesInFlight + 2u; ++frame)
	{
		world.Render.FrameNumber = frame;
		world.Pool.UpdateCompaction(world.Render);
	}
	EXPECT_EQ(world.Device.CountOps(EOp::RequestCompaction), 1u);
	EXPECT_EQ(world.Device.CountOps(EOp::Compact), 1u);
	EXPECT_EQ(world.Pool.GetStats().Compacted, 1u);
	EXPECT_EQ(world.Pool.GetStats().BlasBytes, built / 2u);
	EXPECT_EQ(world.Pool.FindBlas(m1), world.Pool.FindBlas(m2));
	EXPECT_TRUE(world.Pool.FindBlas(m2)->bCompacted);
	EXPECT_EQ(world.Pool.CountCompactedBlases(), 1u) << "one compacted BLAS, named by two models";
	EXPECT_EQ(world.Device.GetLiveBlasCount(), 1u) << "the source released";
	world.Pool.ReleaseBlas(m1);
	EXPECT_EQ(world.Pool.CountCompactedBlases(), 1u) << "M2 keeps it";
	world.Pool.ReleaseBlas(m2);
	EXPECT_EQ(world.Pool.CountCompactedBlases(), 0u) << "gone with its last model";
	world.Tick();
	ExpectClean(world);
}

// [75]: the pool's idle over two models sharing a record goes true once the record is built, and stays true while both ask
// for it again (G4-6's per-Update demand, which counts models against built records, would never be idle here). Seen
// failing with EnsureBlas building at once (M9a's): the pool was idle while the models had asked and nothing was served.
TEST(GpuGeometryPoolTest, IsIdleOverTwoModelsSharingARecordGoesTrueOnceTheirRecordIsBuilt)
{
	CGeometryWorld world;
	const SSyntheticMesh a = world.Mesh(40u, 120u, 2u, 1u);
	const HAsset mesh = world.AddMesh("A", a);
	const HAsset m1 = world.AddModel("M1", mesh);
	const HAsset m2 = world.AddModel("M2", mesh);
	world.Pool.AddGpuUse(mesh);
	world.Pool.AddGpuUse(mesh);
	EXPECT_FALSE(world.Pool.IsIdle()) << "two uses' mesh waits to be written";
	world.Tick();
	EXPECT_TRUE(world.Pool.IsIdle()) << "published; no record asked for";
	(void)world.Ask(m1, mesh, 1u, "M1");
	EXPECT_FALSE(world.Pool.IsIdle());
	(void)world.Ask(m2, mesh, 1u, "M2");
	EXPECT_FALSE(world.Pool.IsIdle());
	world.Pool.ServeBlasQueue(world.Render);
	EXPECT_TRUE(world.Pool.IsIdle()) << "their record is built";
	for (uint32 frame = 0u; frame < 3u; ++frame)
	{
		world.Tick();
		EXPECT_NE(world.Ask(m1, mesh, 1u, "M1"), nullptr);
		EXPECT_NE(world.Ask(m2, mesh, 1u, "M2"), nullptr);
		EXPECT_TRUE(world.Pool.IsIdle()) << "frame " << frame;
	}
	EXPECT_EQ(world.Device.CountOps(EOp::BuildBlas), 1u);
	ExpectClean(world);
}

// A model whose key changes (here its opacity) lets its old record go at once and names no BLAS until its new record is
// built - an inactive instance in between (decision 16); a model sharing the old record keeps it. Seen failing with the old
// binding kept until the new record is built: FindBlas still named the old record, and its bytes stayed counted.
TEST(GpuGeometryPoolTest, AModelWhoseKeyChangesNamesNoBlasUntilItsNewRecordIsBuilt)
{
	CGeometryWorld world;
	const SSyntheticMesh a = world.Mesh(40u, 120u, 2u, 1u);
	const HAsset mesh = world.AddMesh("A", a);
	const HAsset alone = world.AddModel("Alone", mesh);
	const HAsset shared = world.AddModel("Shared", mesh);
	const HAsset keeper = world.AddModel("Keeper", mesh);
	for (uint32 use = 0u; use < 3u; ++use)
	{
		world.Pool.AddGpuUse(mesh);
	}
	world.Tick();
	ASSERT_NE(world.Blas(alone, mesh, 1u, "Alone", { 1u, 1u }), nullptr);
	ASSERT_NE(world.Blas(shared, mesh, 2u, "Shared", { 1u, 0u }), nullptr);
	ASSERT_NE(world.Blas(keeper, mesh, 2u, "Shared", { 1u, 0u }), nullptr);
	const SBlasEntry* const kept = world.Pool.FindBlas(keeper);
	const uint64 sharedBytes = kept->Gpu.Bytes;

	EXPECT_EQ(world.Ask(alone, mesh, 3u, "Alone", { 0u, 1u }), nullptr) << "its new record is queued";
	EXPECT_EQ(world.Pool.FindBlas(alone), nullptr) << "no BLAS until it is built";
	EXPECT_EQ(world.Ask(shared, mesh, 3u, "Shared", { 0u, 1u }), nullptr);
	EXPECT_EQ(world.Pool.FindBlas(shared), nullptr);
	EXPECT_EQ(world.Pool.FindBlas(keeper), kept) << "the other model of the old record keeps it";
	EXPECT_EQ(world.Pool.GetStats().BlasBytes, sharedBytes) << "Alone's old record went at once";
	world.Pool.ServeBlasQueue(world.Render);
	ASSERT_NE(world.Pool.FindBlas(alone), nullptr);
	EXPECT_EQ(world.Pool.FindBlas(shared), world.Pool.FindBlas(alone)) << "both asked for one new key";
	EXPECT_EQ(world.Device.CountOps(EOp::BuildBlas), 3u);
	world.Tick();
	EXPECT_EQ(world.Device.NamesOf(EOp::ReleaseBlas), Names({ "Alone" }));
	ExpectClean(world);
}

// M9b decision 16's read after serving: FindBlas names the entry of the record a model names once it is built (what
// EnsureBlas returns from then on), and null for a model with none - one never asked for, one whose record's build failed
// (another model asking for that key shares the failure), one whose BLAS was released, a new occupant of a model's slot
// index, an invalid handle. It reads only: no build, no release, no figure moves. Seen failing with FindBlas answering a
// failed record's entry.
TEST(GpuGeometryPoolTest, FindBlasNamesWhatEnsureBlasReturnedAndNullForAModelWithNone)
{
	CGeometryWorld world;
	const SSyntheticMesh a = world.Mesh(40u, 120u, 2u, 1u);
	const SSyntheticMesh b = world.Mesh(30u, 90u, 1u, 2u);
	const HAsset meshA = world.AddMesh("A", a);
	const HAsset meshB = world.AddMesh("B", b);
	const HAsset first = world.NewSlot("First");
	const HAsset failing = world.NewSlot("Failing");
	const HAsset third = world.NewSlot("Third");
	world.Pool.AddGpuUse(meshA);
	world.Pool.AddGpuUse(meshB);
	world.Tick();
	EXPECT_EQ(world.Pool.FindBlas(first), nullptr) << "never asked for";
	EXPECT_EQ(world.Pool.FindBlas(HAsset {}), nullptr);

	const SBlasEntry* const built = world.Blas(first, meshA, 1u, "First");
	ASSERT_NE(built, nullptr);
	EXPECT_EQ(world.Pool.FindBlas(first), built) << "the entry EnsureBlas returned";
	EXPECT_EQ(world.Pool.FindBlas(failing), nullptr) << "a model with none";
	world.Device.FailBuilds = 1u;
	EXPECT_EQ(world.Blas(failing, meshB, 1u, "Failing"), nullptr);
	EXPECT_EQ(world.Pool.FindBlas(failing), nullptr) << "its build failed";
	EXPECT_EQ(world.Blas(third, meshB, 1u, "Third"), nullptr)
		<< "Failing's key: its record, failed and settled, is Third's too";
	const SBlasEntry* const other = world.Blas(third, meshB, 3u, "Third", { 0u });
	ASSERT_NE(other, nullptr);
	EXPECT_EQ(world.Pool.FindBlas(third), other);

	const SGeometryPoolStats before = world.Pool.GetStats();
	const uint32 builds = world.Device.CountOps(EOp::BuildBlas);
	for (uint32 i = 0u; i < 3u; ++i)
	{
		EXPECT_EQ(world.Pool.FindBlas(first), built);
		EXPECT_EQ(world.Pool.FindBlas(failing), nullptr);
	}
	EXPECT_EQ(world.Device.CountOps(EOp::BuildBlas), builds) << "reads only";
	EXPECT_EQ(world.Pool.GetStats().BlasBuilt, before.BlasBuilt);
	EXPECT_EQ(world.Pool.GetStats().BlasBytes, before.BlasBytes);

	// Built again (another opacity): the model's entry as EnsureBlas returns it now.
	const SBlasEntry* const rebuilt = world.Blas(first, meshA, 2u, "First");
	ASSERT_NE(rebuilt, nullptr);
	EXPECT_EQ(world.Pool.FindBlas(first), rebuilt);
	EXPECT_EQ(world.Pool.FindBlas(first)->OpacitySignature, 2u);

	world.Pool.ReleaseBlas(first);
	EXPECT_EQ(world.Pool.FindBlas(first), nullptr) << "released";
	EXPECT_EQ(world.Pool.FindBlas(third), other) << "another model's stays";

	// The slot index of a model reused under a new generation: its new occupant has no BLAS.
	world.Table.FreeSlot(third);
	const HAsset reused = world.NewSlot("Reused");
	ASSERT_EQ(reused.Index, third.Index);
	EXPECT_EQ(world.Pool.FindBlas(reused), nullptr) << "a new occupant of the index";
	world.Pool.ReleaseBlas(third);
	world.Tick();
	ExpectClean(world);
}

// M9b decision 14's dev seam: SetBudgetBytesForTest's Bytes replaces the budget, which assets::IsOverBudget then reads,
// and 0 restores ComputeGpuPoolBudgets(Desc).Geometry; the seam moves no charge, and the walk over it releases no used mesh
// (nothing kept: KeptBytes and LruReleases 0; nothing queued: BlasQueued 0; BlasDeferred 0 until K2). Dev builds (the seam is
// dev-only, as the texture pool's; Release skips). Seen failing with GetBudgetBytes ignoring the override.
TEST(GpuGeometryPoolTest, TheBudgetSeamReplacesTheBudgetAndZeroRestoresTheSplitsGeometry)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "SetBudgetBytesForTest is a dev seam (M9b decision 14)";
#else
	SGeometryWorldDesc desc;
	desc.Gpu.DeterministicGpuBudgetMB = 256u;
	desc.Gpu.IoStagingMB = 16u;
	desc.Gpu.GpuTextureShare = 0.5f;
	CGeometryWorld world(desc);
	const uint64 split = ComputeGpuPoolBudgets(desc.Gpu).Geometry;
	ASSERT_EQ(split, 120ull * 1024u * 1024u) << "half of 256 - 16 MB";
	EXPECT_EQ(world.Pool.GetBudgetBytes(), split);

	const SSyntheticMesh little = world.Mesh(100u, 300u, 1u, 1u);
	const HAsset mesh = world.AddMesh("A", little);
	world.Pool.AddGpuUse(mesh);
	world.Tick();
	const uint64 resident = world.Pool.GetResidentBytes();
	ASSERT_EQ(resident, PlacedOf(little));
	EXPECT_FALSE(IsOverBudget(world.Pool));

	world.Pool.SetBudgetBytesForTest(resident - 1u);
	EXPECT_EQ(world.Pool.GetBudgetBytes(), resident - 1u) << "the seam's budget";
	EXPECT_TRUE(IsOverBudget(world.Pool));
	world.TickCpu();
	world.Tick();
	EXPECT_EQ(world.Pool.GetResidentBytes(), resident) << "the seam moves no charge";
	EXPECT_NE(world.Pool.GetBuffers(mesh), nullptr) << "and releases nothing";
	world.Pool.SetBudgetBytesForTest(resident);
	EXPECT_FALSE(IsOverBudget(world.Pool)) << "at the budget";

	world.Pool.SetBudgetBytesForTest(0u);
	EXPECT_EQ(world.Pool.GetBudgetBytes(), split) << "0 restores the split's";

	const SGeometryPoolStats stats = world.Pool.GetStats();
	EXPECT_EQ(stats.KeptBytes, 0u);
	EXPECT_EQ(stats.BlasQueued, 0u);
	EXPECT_EQ(stats.LruReleases, 0u);
	EXPECT_EQ(stats.BlasDeferred, 0u);
	EXPECT_FALSE(world.Pool.GetSlotState(mesh).bKept);
	EXPECT_EQ(world.Pool.GetSlotState(mesh).KeptTick, 0u);

	// The split is read from the desc attached now: the defaults' share after an attach with them.
	world.Pool.Attach(world.Dispatcher, SGpuResidencyDesc {});
	EXPECT_EQ(world.Pool.GetBudgetBytes(), 576ull * 1024u * 1024u);
	ExpectClean(world);
#endif
}

// ---------------- Detach, timeouts ----------------

TEST(GpuGeometryPoolTest, TheDetachDrainWaitsForTheBatchInFlightRefusesALateAdmitAndReleaseAllLeavesNoBatchBufferOrBlas)
{
	CGeometryWorld world(ReportsLaterThanTheSeam());
	const bool bSeam = world.HasSeam();
	const test::CLogCapture capture;
	const SSyntheticMesh a = world.Mesh(40u, 120u, 2u, 1u);
	const SSyntheticMesh b = world.Mesh(30u, 90u, 1u, 2u);
	const SSyntheticMesh c = world.Mesh(20u, 60u, 1u, 3u);
	const SSyntheticMesh late = world.Mesh(10u, 30u, 1u, 4u);
	const HAsset meshA = world.AddMesh("A", a);
	const HAsset meshB = world.AddMesh("B", b);
	const HAsset meshC = world.AddMesh("C", c);
	world.Pool.AddGpuUse(meshA);
	world.Pool.AddGpuUse(meshB);
	world.Tick();
	ASSERT_NE(world.Blas(world.NewSlot("M1"), meshA, 1u, "M1"), nullptr);
	ASSERT_NE(world.Blas(world.NewSlot("M2"), meshB, 1u, "M2"), nullptr);
	if (bSeam)
	{
		world.Gate.HoldNext(1u);   // C's write still in flight at the detach
	}
	world.Pool.AddGpuUse(meshC);
	world.TickPastTheSeam();

	std::thread releaser;
	if (bSeam)
	{
		releaser = std::thread([&world] ()
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
			(void)world.Gate.Release(1u);
		});
	}
	const bool bDrained = world.Pool.DrainForDetach(WaitSeconds);
	if (releaser.joinable())
	{
		releaser.join();
	}
	EXPECT_TRUE(bDrained) << "the batch in flight reported within the bound";
	world.bDetached = true;   // finished by hand below

	const HAsset lateMesh = world.NewSlot("Late");
	world.Admit(lateMesh, late);
	EXPECT_FALSE(world.Pool.GetSlotState(lateMesh).bAdmitted) << "refused from the drain on";
	EXPECT_EQ(late.Streams.Vertices.Block.GetRefCount(), 1u) << "nothing kept";
	world.Installed.reset();
	world.Pool.ReleaseAll();
	world.Gate.AttachGpuDevice(nullptr);

	EXPECT_EQ(world.Device.GetLiveSetCount(), 0u) << "no buffer";
	EXPECT_EQ(world.Device.GetLiveBlasCount(), 0u) << "no BLAS";
	EXPECT_EQ(world.Pool.GetResidentBytes(), 0u);
	const SGeometryPoolStats stats = world.Pool.GetStats();
	EXPECT_EQ(stats.ResidentCount, 0u);
	EXPECT_EQ(stats.PendingCount, 0u);
	EXPECT_EQ(stats.BlasBytes, 0u);
	// No placed range is left either, but a fake device places nothing (the pool's ranges are its nvrhi device side's
	// allocator's): GpuGeometryPoolGpuTest, on the hardware adapter, checks the drain leaves none.
	EXPECT_TRUE(world.Pool.IsIdle()) << "no batch";
	EXPECT_FALSE(world.Pool.GetSlotState(meshA).bAdmitted);
	EXPECT_EQ(world.Device.NamesOf(EOp::Publish), bSeam ? Names({ "A", "B" }) : Names({ "A", "B", "C" }))
		<< "C's write, reported during the drain, never published";
	EXPECT_EQ(a.Streams.Vertices.Block.GetRefCount(), 1u);
	EXPECT_EQ(c.Streams.Vertices.Block.GetRefCount(), 1u);
	EXPECT_EQ(CountLines(capture, "GPU geometry writes not reported"), bSeam ? 1u : 0u);
	ExpectClean(world);
}

TEST(
	GpuGeometryPoolTest,
	ABatchNeverReportedCountsOneTimeoutWithOneLineAfterTheSeamBoundPublishesNothingAndShowsInTheWaitFigures)
{
	SGeometryWorldDesc desc;
	desc.Fake.Mode = CFakeIoBackend::EMode::ManualStep;   // nothing reports until the test says so
	CGeometryWorld world(desc);
	if (!world.HasSeam())
	{
		GTEST_SKIP() << "needs the dev seam: decision 26's bound is 30 s otherwise";
	}
	const SSyntheticMesh a = world.Mesh(40u, 120u, 2u, 1u);
	const HAsset mesh = world.AddMesh("A", a);
	test::CLogCapture capture;
	world.Pool.AddGpuUse(mesh);
	world.TickPastTheSeam();

	SGeometryPoolStats stats = world.Pool.GetStats();
	EXPECT_EQ(stats.ReportTimeouts, 1u);
	EXPECT_EQ(CountLines(capture, "GPU geometry writes not reported"), 1u);
	EXPECT_TRUE(FirstLineWith(capture, "GPU geometry writes not reported").Contains("after 0.05 s"))
		<< FirstLineWith(capture, "GPU geometry writes not reported").CStr();
	EXPECT_TRUE(FirstLineWith(capture, "GPU geometry writes not reported").Contains("[assets]"));
	EXPECT_EQ(world.Device.CountOps(EOp::Publish), 0u) << "nothing published";
	EXPECT_EQ(world.Pool.GetBuffers(mesh), nullptr);
	EXPECT_GE(stats.WaitMsMax, 49.0) << "the wait went to the bound";
	EXPECT_GE(stats.WaitMsTotal, stats.WaitMsMax);
	EXPECT_FALSE(world.Pool.IsIdle()) << "a batch in flight";

	world.Tick();   // nothing new to issue: no wait, no second line
	EXPECT_EQ(world.Pool.GetStats().ReportTimeouts, 1u);
	EXPECT_EQ(CountLines(capture, "GPU geometry writes not reported"), 1u);
	EXPECT_EQ(world.Pool.GetStats().WaitMsTotal, stats.WaitMsTotal);

	EXPECT_EQ(world.Fake.CompleteAll(), 1u);
	world.Tick();
	EXPECT_EQ(world.Device.NamesOf(EOp::Publish), Names({ "A" })) << "published once it reports";
	ExpectSetHolds(world.PublishedSet(mesh), a);
	EXPECT_EQ(world.Pool.GetStats().ReportTimeouts, 1u);
	ExpectClean(world);
}

// ---------------- Charges and stats (decision 23) ----------------

TEST(GpuGeometryPoolTest, ChargesAndStatsFollowEveryStep)
{
	SGeometryWorldDesc desc;
	CGeometryWorld world(desc);
	EXPECT_EQ(world.Pool.GetName(), "GpuGeometry");
	EXPECT_EQ(world.Pool.GetBudgetBytes(), ComputeGpuPoolBudgets(desc.Gpu).Geometry);
	EXPECT_EQ(world.Pool.GetBudgetBytes(), 576ull * 1024u * 1024u) << "the defaults' share";

	// 7200 vertex bytes, 1200 index bytes, 2800 RT bytes: three 64 KiB ranges.
	const SSyntheticMesh little = world.Mesh(100u, 300u, 1u, 1u);
	// 72000 + 12000 + 28000 bytes: two ranges, one and one.
	const SSyntheticMesh bigger = world.Mesh(1000u, 3000u, 2u, 2u);
	const SSyntheticMesh sphere = world.Mesh(50u, 150u, 1u, 3u);
	const HAsset mesh = world.AddMesh("A", little);
	const HAsset transient = world.AddMesh("Sphere", sphere, true);
	EXPECT_EQ(world.Pool.GetResidentBytes(), 0u) << "admitted: no charge";
	EXPECT_EQ(world.Pool.GetSlotState(mesh).Bytes, 0u);

	world.Pool.AddGpuUse(mesh);
	world.Pool.AddGpuUse(transient);
	SGeometryPoolStats stats = world.Pool.GetStats();
	EXPECT_EQ(stats.Used, 2u);
	EXPECT_EQ(stats.UsedCooked, 1u);
	EXPECT_EQ(stats.UsedTransient, 1u);
	EXPECT_EQ(stats.PendingCount, 2u);
	world.Tick();
	const uint64 range = graphics::rhi::GpuBufferPlacementAlignment;
	EXPECT_EQ(world.Pool.GetSlotState(mesh).Bytes, 3u * range);
	EXPECT_EQ(world.Pool.GetResidentBytes(), 6u * range);
	stats = world.Pool.GetStats();
	EXPECT_EQ(stats.BuffersCreated, 6u);
	EXPECT_EQ(stats.Published, 2u);
	EXPECT_EQ(stats.ResidentCount, 2u);
	EXPECT_EQ(stats.ResidentBytes, 6u * range);
	EXPECT_EQ(stats.PendingCount, 0u);
	EXPECT_EQ(stats.UploadedBytes, 7200u + 1200u + 2800u + 3600u + 600u + 1400u);
	// Heaps and PlacedBytes are the nvrhi device side's allocator's figures: a fake device places nothing, and
	// GpuGeometryPoolGpuTest checks them.

	const HAsset model = world.NewSlot("Model");
	ASSERT_NE(world.Blas(model, mesh), nullptr);
	EXPECT_GT(world.Pool.GetStats().BlasBytes, 0u);
	EXPECT_EQ(world.Pool.GetResidentBytes(), 6u * range) << "BLAS bytes are in no charge";

	world.Replace(mesh, bigger);
	EXPECT_EQ(world.Pool.GetSlotState(mesh).Bytes, 3u * range) << "the published version's until the new one publishes";
	world.Tick();
	EXPECT_EQ(world.Pool.GetSlotState(mesh).Bytes, 4u * range);
	EXPECT_EQ(world.Pool.GetResidentBytes(), 7u * range);
	EXPECT_EQ(world.Pool.GetStats().Replaced, 1u);

	world.Pool.RemoveGpuUse(transient);
	EXPECT_EQ(world.Pool.GetResidentBytes(), 7u * range)
		<< "the last use keeps the transient's buffers charged (M9b decision 4)";
	EXPECT_EQ(world.Pool.GetStats().KeptBytes, 3u * range);
	EXPECT_EQ(world.Pool.GetStats().ResidentCount, 2u);
	EXPECT_EQ(world.Pool.GetStats().Released, 1u) << "the replaced version's";

	world.Pool.Remove(mesh);
	EXPECT_EQ(world.Pool.GetResidentBytes(), 3u * range) << "Remove drops the charge synchronously";
	EXPECT_EQ(world.Pool.GetStats().ResidentCount, 1u);
	EXPECT_EQ(world.Pool.GetStats().BlasBytes, 0u);
	EXPECT_EQ(world.Pool.Trim(1u, ETrimReason::Budget), 3u * range) << "the LRU's release of the kept transient";
	EXPECT_EQ(world.Pool.GetResidentBytes(), 0u);
	EXPECT_EQ(world.Pool.GetStats().KeptBytes, 0u);
	EXPECT_EQ(world.Pool.Trim(~0ull, ETrimReason::Budget), 0u) << "nothing kept is left";
	world.Tick();
	EXPECT_EQ(world.Device.GetLiveSetCount(), 0u);
	stats = world.Pool.GetStats();
	EXPECT_EQ(stats.Released, 3u) << "the replaced version's, the removed mesh's and the transient's";
	EXPECT_EQ(stats.LruReleases, 1u) << "the transient's";
	EXPECT_EQ(stats.BlasBuilt, 1u);
	EXPECT_EQ(stats.BlasBuiltCooked, 1u);
	EXPECT_EQ(stats.Failed, 0u);
	EXPECT_EQ(stats.ReportTimeouts, 0u);
	ExpectClean(world);
}

TEST(GpuGeometryPoolTest, APublishedMeshsChargeIsInItsSlotsGpuGeometryColumnWhilePublished)
{
	// Decision 23 (cross-piece finding G4-7): a mesh's GPU bytes are recorded in its owner slot's GpuGeometry column while
	// published - the column the Loaded assets window's Bytes and sort add up with the CPU one - set as it publishes (a
	// replacement's when it does), kept with a kept version (M9b decision 4), and back to 0 whenever the charge drops: the
	// LRU's release, Remove, the detach's ReleaseAll. Admitted or queued, nothing.
	constexpr uint32 GpuGeometryColumn = 2u;   // SlotTable.h: CpuData 0, GpuTextures 1, GpuGeometry 2, Audio 3
	const uint64 range = graphics::rhi::GpuBufferPlacementAlignment;
	CGeometryWorld world;
	const SSyntheticMesh little = world.Mesh(100u, 300u, 1u, 1u);     // three 64 KiB ranges
	const SSyntheticMesh bigger = world.Mesh(1000u, 3000u, 2u, 2u);   // four
	const SSyntheticMesh other = world.Mesh(50u, 150u, 1u, 3u);       // three
	const HAsset mesh = world.AddMesh("A", little);
	const HAsset kept = world.AddMesh("B", other);
	const auto column = [&world, GpuGeometryColumn] (HAsset Slot)
	{
		return world.Table.GetResidentBytes(Slot, GpuGeometryColumn);
	};
	world.Pool.AddGpuUse(mesh);
	EXPECT_EQ(column(mesh), 0u) << "queued: nothing published";
	world.Tick();
	EXPECT_EQ(column(mesh), 3u * range);
	EXPECT_EQ(column(mesh), world.Pool.GetSlotState(mesh).Bytes);

	world.Replace(mesh, bigger);
	EXPECT_EQ(column(mesh), 3u * range) << "the published version's until the new one publishes";
	world.Tick();
	EXPECT_EQ(column(mesh), 4u * range);
	EXPECT_EQ(column(mesh), world.Pool.GetSlotState(mesh).Bytes);

	world.Pool.RemoveGpuUse(mesh);
	EXPECT_EQ(column(mesh), 4u * range) << "kept: still charged";
	EXPECT_EQ(world.Pool.Trim(1u, ETrimReason::Budget), 4u * range);
	EXPECT_EQ(column(mesh), 0u) << "the LRU's release drops the charge at once";
	world.Pool.AddGpuUse(mesh);
	world.Tick();
	EXPECT_EQ(column(mesh), 4u * range) << "written again from the same blocks";
	world.Pool.Remove(mesh);
	EXPECT_EQ(column(mesh), 0u) << "Remove drops the charge synchronously";

	world.Pool.AddGpuUse(kept);
	world.Tick();
	EXPECT_EQ(column(kept), 3u * range);
	EXPECT_EQ(world.Table.GetResidentBytes(kept, 0u), 0u) << "the CpuData column is the manager's, untouched";
	world.Detach();
	EXPECT_EQ(column(kept), 0u) << "the detach's ReleaseAll drops every charge";
	ExpectClean(world);
}

#endif
