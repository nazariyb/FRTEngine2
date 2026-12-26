#include "Graphics/Render/Scene/GpuGeometryPool.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <exception>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Asserts.h"
#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/Runtime/EvictionOrder.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Graphics/Render/RenderContext.h"
#include "Graphics/Render/RHI/Device.h"
#include "Graphics/Render/RHI/GpuBackend.h"
#include "Graphics/Render/RHI/GpuHeapAllocator.h"
#include "Graphics/Render/RHI/RHIConstants.h"
#include "Log/Log.h"
#include "Platform/IoBackend.h"
#include "Profiler/Profiler.h"


/**
 * The GpuGeometry pool (GpuGeometryPool.h; AssetManager-Design §8.5-§8.7, §8.9, §9.1; M9a decisions 22-28, 30, 33, 44; piece
 * R9a).
 *
 * Its state, behind Impl: one version per admitted mesh payload (its CPU streams and section table as TAssetSpan copies, its
 * GPU side once created, its state Admitted -> Queued -> Writing -> Written -> Published, or Failed), one entry per owner slot
 * keyed by the owner's HAsset, generation included (its Current version and a reload's Replacement, its GPU use count and the
 * GpuGeometry charge of its published version), the write queue (the versions that wait for their write, in use order), the
 * batches in flight in issue order, each its own completion sink, the BLAS records (M9b decision 15) in the order they were
 * made, found by key and by model (each model's HAsset names one), and the BLAS queue (decision 16), first in first out.
 * Whether a mesh has an RT stream is its version's flag (SGeometryStreams::bHasRtStream, decision 18), never its CPU copy's
 * emptiness: the RT stream's GPU bytes are the vertex count's (assets::SRtVertexBytes each) when the flag is set, written
 * from the CPU copy, the one source until M12's file-source writes; a version whose copy is missing or of another size
 * fails at its issue, one LOAD001 line, rather than write past it.
 *
 * Residency follows GPU uses (decision 25): Admit keeps a version's CPU streams and creates nothing; the first GPU use of a
 * mesh queues its newest version (the replacement when one is pending, else the current one; an empty mesh never), and Remove
 * releases everything the owner has, its BLASes included, whatever its uses. A use count reaching zero releases nothing (M9b
 * decision 4): the published version stays published and charged, kept, with the TickSerial of that RemoveGpuUse as its
 * kept tick (a version still being written is kept once it publishes, with that tick; a queued one is unqueued), and a new
 * use re-uses it with no write. The pool's LRU (decision 5) releases kept versions only under budget pressure, in TickCpu
 * while the pool is over budget and in Trim until the bytes asked are freed, a whole kept version at a time, so it may free
 * more (a Shutdown trim releases every kept version), least recently used first through EvictsBefore
 * (Assets/Runtime/EvictionOrder.h: { Background, kept tick, charged bytes, owner id, slot index and generation }), each a
 * pool-only release (the charge drops at once, the buffers go at the next GPU tick) that leaves the mesh's slot as it was,
 * with its CPU streams, written again from them at its next use: Ready while something holds the mesh, or Cached (a kept
 * mesh whose model went Cached: the GPU scene's use is by handle, not a ref), which the manager's walks may then evict. A
 * replacement's Admit releases a kept version (it is stale, decision 8), and so do Remove and the detach. A kept version
 * has no BLAS (decision 6): the GPU scene releases a model's BLAS before its use. KeptBytes and the entries' kept charges
 * follow every change of uses, state and charge (SyncKept).
 *
 * The GPU tick (TickGpu, after the GpuTextures pool's, inside CGpuScene::Update):
 *  1. the batches reported since the last tick (a batch only outlives its tick past decision 26's bound): each written
 *     version publishes as in 4, a failed or refused group fails its mesh alone, a group the barrier's CancelAll cancelled
 *     goes back into the queue at its place with its buffers kept (unless no use wants it any more, or a replacement admitted
 *     since is its owner's newest version, which alone is ever queued: then its buffers go), and a version its owner let go
 *     is released;
 *  2. the buffer sets and BLASes let go since the last tick are released (IGeometryDeviceOps::Release and ReleaseBlas:
 *     Destroy and DeferRelease, which retire them with the frame's fence);
 *  3. issue: every queued version in use order (but a reload's replacement whose payload has not taken the owner's slot
 *     yet, which keeps its place: AwaitsSwap) gets its three buffers (IGeometryDeviceOps::Create, each at exactly its
 *     stream's byte size), and its streams become one group of memory-source buffer writes, each stream split into writes of
 *     at most the backend's GetMaxReadBytes() at increasing BufferOffset, covering [0, size) exactly, never a zero-size write
 *     (an empty stream gets no buffer and no write); all of them one batch at Normal through CIoDispatcher::IssueGpuWrites;
 *  4. in every mode, a wait on the CPU until that batch is reported (decision 26: 30 s, or the test seam's bound; past it
 *     one line, ReportTimeouts + 1, and the batch is published whenever it reports, at a later tick), timed into the wait
 *     figures; then publication in use order, of each version whose group reported written: IGeometryDeviceOps::Publish (the
 *     external wait on the batch's fence and the transitions), the ContentVersion of the version's payload (the slot's,
 *     recorded while that payload was the slot's: a version written again after a replacement's write failed keeps its own,
 *     cross-piece finding G3-5) and TAssetSpan copies of the
 *     version's sections and streams recorded for GetBuffers (decision 33), the charge set (each buffer's size rounded up to
 *     GpuBufferPlacementAlignment, decision 23), in the pool's total and in the owner slot's GpuGeometry column, which drops
 *     to 0 with the charge (cross-piece finding G4-7); a replacement becomes the owner's current version and the old one's
 *     buffers are released. The barriers Publish records are flushed at the tick's end.
 *
 * A failed or refused group, or buffers that cannot be created, fail that mesh alone: one LOAD001 line (LOAD003 in Release)
 * naming the mesh and the model that uses it (its referrer chain) and saying why (for buffers the device could not create, the
 * device's own reason: the nvrhi ops log nothing of their own), its buffers released; its uses draw nothing until a
 * replacement publishes. A failed replacement leaves the published version as it was ("the mesh loaded before stays").
 *
 * The BLAS code (decision 30) is the GPU scene's of before M9a, moved here, with M9b's shared records and one queue
 * (decisions 15 and 16). A BLAS is a record keyed by its mesh, the publication of the mesh it is built over (PublishSerial,
 * which also tells two publications apart where no slot table is current and every version records 0) and the per-section
 * opaque bytes (one geometry per section, opaque unless the model's material is not): the opacity signature only finds the
 * record (the lookup's hash), the bytes, kept in the record, confirm it. A model names at most one record, and the models
 * that ask for one key share it (Demo's Sphere and Light 1); the record goes with its last model (ReleaseBlas, or a model
 * whose key changed) or with its mesh (Remove), its BLAS released at the next tick. EnsureBlas never builds: it finds the
 * model's record for its key, or makes one and appends it, unbuilt, to the BLAS queue's tail (first-ask order: instance
 * order within an Update, Update order across Updates), and answers the record's entry once built. ServeBlasQueue is the one
 * build site (first builds and rebuilds alike: a rebuild is the new key's record), from the queue's head in order, at most
 * [Assets] BlasBuildsPerFrame builds a call (0: unlimited; the count is the call's own), the rest first at the next call
 * (decision 16; a build made by a later call than the first after its record joined the queue counts in BlasDeferred,
 * decision 34); a record whose last model released it left the queue then, and one whose mesh's published version is not
 * its PublishSerial any more (the mesh removed, its buffers released by the LRU or a replacement) leaves it unbuilt when
 * served, so no build reads released buffers. Nor is one built over a mesh with no GPU use (a kept version never has a BLAS,
 * decision 6; no GPU scene path asks for one: a model lets its record go before its use): asked for again once a use is
 * back, it joins the queue again. A build that failed (one line per record: its model is drawn but not ray traced, as the
 * GPU scene draws a model with published buffers in raster and gives one without its BLAS an inactive TLAS instance, M9b
 * decision 17) is settled, not queued, and not tried again for its key. UpdateCompaction walks the records in the order they
 * were made and compacts each once, at its build's frame + MaxFramesInFlight + 1, as before. BLAS bytes are measured
 * (GetStats().BlasBytes), never charged.
 *
 * Idle (M9b decision 18): nothing queued, no batch in flight, and no record in the BLAS queue that serving would build; a
 * failed build is settled, and a pending compaction is not work (decision 26). In an Update the residency tick publishes
 * first, then every drawn model asks for its record, then the queue is served: no window is lost.
 *
 * Detach (M8 decision 16's order): DrainForDetach drops the queue and the BLAS queue (its records go unbuilt, M9b
 * decision 18), waits for the batches in flight and refuses Admit until the next Attach; ReleaseAll releases every
 * buffer set and BLAS. A version a batch still writes after a drain that timed out is released when that batch reports,
 * never published; a pool destroyed with a batch in flight keeps the batch for good and gives it the versions it writes
 * from, whose source blocks go at its last report (LeakInFlight, SBatch::Orphan), so the backend never reads freed
 * memory or reports into a freed sink and the asset heap is empty again by the process's end, and abandons the buffers
 * it writes into (CDevice::Abandon: kept for the process, their placed ranges never reused), since their frame fence
 * orders nothing against a DirectStorage write (cross-piece finding G3-1).
 *
 * The device side the renderer gives it (Initialize(CDevice&, IGpuBackend&)) is CNvrhiGeometryDeviceOps below: buffers through
 * CDevice::CreateBuffer, placed in the heaps of the allocator the device made for the pool (CreateHeapAllocator("GpuGeometry"),
 * decision 28), with the descriptions, the creation order and the final states the GPU scene's upload had before M9a; their
 * native resources through IGpuBackend::GetNativeBufferForIo; publication as the frame's external wait plus CBarrierBatch
 * transitions; the BLAS build, its compacted-size query and the compaction as the GPU scene recorded them (decision 30).
 */
namespace frt::graphics
{
namespace
{
// Decision 26: how long the tick waits for its batch's report.
constexpr double ReportTimeoutSeconds = 30.0;
// The cancel tag of every pool write: no slot's own (an index of ~0u is no slot), so a slot's CancelSlot never reaches a
// mesh's write and only the barrier's CancelAll (mask 0) does.
constexpr uint64 PoolCancelTag = ~0ull;
constexpr uint32 StreamCount = 3u;

// The status says a Cancel alone failed the group (SIoGroupStatus::bCancelled).
[[nodiscard]] bool WasCancelled (const platform::SIoGroupStatus& Status) noexcept
{
	return Status.bFailed && Status.bCancelled && !Status.bRefused;
}

// An owner's key: index and generation, so a slot freed and reused under a new generation is another key (the ABA).
[[nodiscard]] constexpr uint64 KeyOf (assets::HAsset Owner) noexcept
{
	return (static_cast<uint64>(Owner.Generation) << 32u) | Owner.Index;
}

// The slot table's ResidentBytes column of the GpuGeometry pool (SlotTable.h: CpuData 0, GpuTextures 1, GpuGeometry 2,
// Audio 3), where decision 23 records a mesh's charge while it is published (cross-piece finding G4-7).
constexpr uint32 GpuGeometryPoolColumn = 2u;

// Decision 23: a buffer's GpuGeometry charge, its size rounded up to the placement alignment (0 for no buffer).
[[nodiscard]] constexpr uint64 PlacedSize (uint64 Bytes) noexcept
{
	return (Bytes + rhi::GpuBufferPlacementAlignment - 1u) / rhi::GpuBufferPlacementAlignment
		* rhi::GpuBufferPlacementAlignment;
}

enum class EVersionState : uint8
{
	Admitted,   // CPU streams kept, no buffers (unused, released, or waiting behind a pending replacement)
	Queued,     // in the write queue
	Writing,    // its writes issued, not yet reported
	Written,    // its batch reported it written: published in the same tick, in use order
	Published,
	Failed,
};


// One admitted mesh payload: an owner's current version, or a reload's replacement of it.
struct SVersion
{
	assets::HAsset Owner;
	assets::TAssetSpan<SVertex> Vertices;
	assets::TAssetSpan<uint32> Indices;
	assets::TAssetSpan<uint8> RtVertices;
	assets::TAssetSpan<SMeshSection> Sections;
	DirectX::XMFLOAT3 BoundsMin = { 0.0f, 0.0f, 0.0f };
	DirectX::XMFLOAT3 BoundsMax = { 0.0f, 0.0f, 0.0f };
	bool bTransient = false;
	// M9b decision 18: whether the mesh has an RT stream (SGeometryStreams::bHasRtStream, SMesh::Flags' MeshFlagHasRtStream),
	// which the pool sizes, writes and builds BLASes from: never inferred from RtVertices, the stream's CPU copy, which M12's
	// file-source writes may leave empty.
	bool bHasRtStream = false;
	FString Name;
	assets::SIssueOrder Order;
	uint64 QueueSequence = 0u;   // its place in the write queue (kept across a barrier cancel)
	SGeometryGpu Gpu;
	EVersionState State = EVersionState::Admitted;
	bool bDropped = false;           // its owner let it go while a batch writes it: released when the batch reports
	bool bReleaseOnReport = false;   // stale at zero uses while a batch writes it (a replacement's Admit, M9b decision 8): its
									 // buffers go when the batch reports, never published
	bool bAwaitsSwap = false;        // a replacement: not written while its owner's ContentVersion is AdmittedContentVersion
	bool bSupersedes = false;        // a replacement admitted while another was pending, which it dropped
	uint32 AdmittedContentVersion = 0u;
	// The owner slot's ContentVersion while the payload it copies is the slot's, recorded once (NotePayloadVersion): what its
	// publication stamps, so its buffers report their own bytes' version even when they are written after a later payload took
	// the slot (cross-piece finding G3-5: a replacement whose write failed leaves this version to be written again).
	uint32 PayloadContentVersion = 0u;
	bool bPayloadVersionKnown = false;
	uint64 PublishSerial = 0u;   // which publication it is (the BLAS's staleness check)
	SGeometryBuffers Buffers;    // what GetBuffers answers once published

	[[nodiscard]] bool IsEmpty () const noexcept { return Vertices.empty() || Indices.empty(); }

	// A stream's bytes on the GPU: the RT stream's from the flag and the vertex count (assets::SRtVertexBytes a vertex), never
	// from its CPU copy (M9b decision 18).
	[[nodiscard]] uint64 GetStreamBytes (EGeometryStream Stream) const noexcept
	{
		switch (Stream)
		{
			case EGeometryStream::Vertices: return static_cast<uint64>(Vertices.size()) * sizeof(SVertex);
			case EGeometryStream::Indices: return static_cast<uint64>(Indices.size()) * sizeof(uint32);
			case EGeometryStream::RtVertices:
				return bHasRtStream ? static_cast<uint64>(Vertices.size()) * assets::SRtVertexBytes : 0u;
		}
		return 0u;
	}

	// What a stream is written from: its resident CPU copy (the one source until M12's file-source writes).
	[[nodiscard]] const void* GetStreamData (EGeometryStream Stream) const noexcept
	{
		switch (Stream)
		{
			case EGeometryStream::Vertices: return Vertices.Data;
			case EGeometryStream::Indices: return Indices.Data;
			case EGeometryStream::RtVertices: return RtVertices.Data;
		}
		return nullptr;
	}

	// Whether every stream it writes has a CPU copy of exactly its GPU bytes to be written from: the RT stream's copy can be
	// missing (the flag set, RtVertices empty: M12's case) or another size; the vertex and index streams are their copies.
	[[nodiscard]] bool HasWriteSources () const noexcept
	{
		return !bHasRtStream || GetStreamBytes(EGeometryStream::RtVertices) == static_cast<uint64>(RtVertices.size());
	}

	[[nodiscard]] uint64 GetTotalBytes () const noexcept
	{
		return GetStreamBytes(EGeometryStream::Vertices) + GetStreamBytes(EGeometryStream::Indices)
			+ GetStreamBytes(EGeometryStream::RtVertices);
	}

	// Decision 23: the GpuGeometry charge while published.
	[[nodiscard]] uint64 GetCharge () const noexcept
	{
		return PlacedSize(GetStreamBytes(EGeometryStream::Vertices))
			+ PlacedSize(GetStreamBytes(EGeometryStream::Indices))
			+ PlacedSize(GetStreamBytes(EGeometryStream::RtVertices));
	}

	// GetBuffers answers it: published, with buffers (an empty mesh has none).
	[[nodiscard]] bool IsVisible () const noexcept { return State == EVersionState::Published && Gpu.IsValid(); }
};


// The state a batch's sink shares with the pool (and outlives it, when a pool is destroyed with a batch in flight).
struct SShared
{
	std::mutex Mutex;
	std::condition_variable Reported;
};


// One issued batch, its own completion sink: one group per version, in the order of Versions.
struct SBatch final : public platform::IIoCompletionSink
{
	std::shared_ptr<SShared> Shared;
	platform::HIoBatch Handle;
	uint64 Sequence = 0u;
	std::vector<SVersion*> Versions;   // null once a version left the batch (failed, re-queued, destroyed)
	std::vector<uint32> WriteSizes;    // per write, for the refusal line
	// Under Shared->Mutex (the I/O thread writes them).
	std::vector<platform::SIoGroupStatus> Statuses;
	std::vector<uint8> Reported;
	uint32 ReportedCount = 0u;
	// The versions it writes from, once a pool destroyed with it in flight gave them to it (Orphan, from LeakInFlight); freed
	// at its last report. Under Shared->Mutex.
	std::vector<std::unique_ptr<SVersion>> Orphans;
	bool bOrphaned = false;
	// The main thread's.
	bool bProcessed = false;

	virtual void OnGroupsComplete (
		platform::HIoBatch /*Batch*/,
		std::span<const platform::SIoGroupStatus> Groups) override
	{
		// Posts the statuses and wakes the pool; and at the last report of a batch whose pool went with it in flight,
		// frees the versions the batch was given (Orphan: the one exception to "a sink only posts", IoBackend.h). The
		// lock is held while it notifies, so the pool, which frees this batch only after it saw every group under the
		// same lock, never frees it under this call.
		const std::lock_guard lock(Shared->Mutex);
		for (const platform::SIoGroupStatus& status : Groups)
		{
			if (status.Group < Statuses.size() && Reported[status.Group] == 0u)
			{
				Statuses[status.Group] = status;
				Reported[status.Group] = 1u;
				++ReportedCount;
			}
		}
		FreeOrphansIfReportedLocked();
		Shared->Reported.notify_all();
	}

	[[nodiscard]] bool IsReported () const
	{
		const std::lock_guard lock(Shared->Mutex);
		return ReportedCount == Statuses.size();
	}

	/**
	 * Its pool goes with it in flight (LeakInFlight): InVersions, which it writes from, become its own. Their source blocks stay
	 * alive while the backend may read them and go at its last report, on the thread reporting it (the one exception to "a
	 * sink only posts", as no pool is left to take the report): the backend touches nothing of a batch once it reported its
	 * last group (IoBackend.h), and a block may be freed on any thread (SAssetHeapBlock's rule), as a version's other members
	 * may (the CRT heap). Every backend reports every batch before it goes (the DirectStorage one within GpuDrainTimeout of
	 * its shutdown, CIoDispatcher's drain waits for every GPU group), so the asset heap is empty again by the process's end
	 * (cross-piece review of xf3, finding 1). A batch already reported whole frees them at once.
	 */
	void Orphan (std::vector<std::unique_ptr<SVersion>> InVersions)
	{
		const std::lock_guard lock(Shared->Mutex);
		Orphans = std::move(InVersions);
		bOrphaned = true;
		FreeOrphansIfReportedLocked();
	}

private:
	void FreeOrphansIfReportedLocked ()
	{
		if (bOrphaned && ReportedCount == Statuses.size())
		{
			Orphans.clear();
		}
	}
};


struct SMeshEntry
{
	assets::HAsset Owner;   // its key's slot: the GpuGeometry column the charge is recorded in
	SVersion* Current = nullptr;
	SVersion* Replacement = nullptr;
	uint32 Uses = 0u;
	uint64 Charge = 0u;   // the published version's GpuGeometry charge, also its owner slot's GpuGeometry column
	// M9b decision 4: the pool's TickSerial at the RemoveGpuUse that dropped the last use (0 while a use holds it): the LRU's
	// last-used key while the entry is kept (IsKept), whatever tick its version publishes in.
	uint64 KeptTick = 0u;
	uint64 KeptCharge = 0u;   // what it adds to SImpl::KeptBytes now: its Charge while kept, else 0 (SyncKept)
	bool bTransient = false;
	// The version the owner's payload describes is not the one its uses draw, nor on its way (IsCopyCurrent, M9a amendment
	// G4): its write failed, or a replacement that superseded its pending one was cancelled. Cleared when a replacement
	// publishes.
	bool bCopyLost = false;
};


/**
 * One BLAS record (M9b decision 15): what EnsureBlas and FindBlas answer, keyed by its mesh (MeshKey, Entry.Mesh), the
 * publication it is built over (PublishSerial; Entry.MeshContentVersion is that version's) and the per-section opaque bytes
 * (OpaqueSections: one flag per section of that version), found through Lookup, the hash of the mesh key, the PublishSerial
 * and the opacity signature (Entry.OpacitySignature, the first asker's), and shared by the models that ask for that key
 * (Models, in the order they first named it). Unbuilt while queued (bQueued) or once serving dropped it; built, or failed
 * (bAttempted with Entry.Gpu invalid: settled, never built again), by ServeBlasQueue alone. QueuedAtServe is the count of
 * ServeBlasQueue calls when it last joined the queue: a build by a later call than the next one waited (BlasDeferred, M9b
 * decision 34). DebugName is the first asker's (the build's and its failure line's).
 */
struct SBlasRecord
{
	SBlasEntry Entry;
	uint64 MeshKey = 0u;
	uint64 PublishSerial = 0u;
	uint64 Lookup = 0u;
	uint64 QueuedAtServe = 0u;
	std::vector<uint8> OpaqueSections;
	std::vector<assets::HAsset> Models;
	FString DebugName;
	bool bQueued = false;
	bool bAttempted = false;
	bool bBuildFailureLogged = false;
};


// A record's lookup hash (M9b decision 15): its mesh key, its PublishSerial and the opacity signature, mixed (splitmix64's
// finalizer). Only finds: a record is shared only when its bytes confirm the key.
[[nodiscard]] uint64 BlasLookup (uint64 MeshKey, uint64 PublishSerial, uint64 Signature) noexcept
{
	uint64 hash = 0x9E3779B97F4A7C15ull;
	for (const uint64 value : { MeshKey, PublishSerial, Signature })
	{
		hash ^= value + 0x9E3779B97F4A7C15ull + (hash << 6u) + (hash >> 2u);
		hash = (hash ^ (hash >> 30u)) * 0xBF58476D1CE4E5B9ull;
		hash = (hash ^ (hash >> 27u)) * 0x94D049BB133111EBull;
		hash ^= hash >> 31u;
	}
	return hash;
}

// Every BLAS's flags (brief 4.6; the GPU scene's kBlasBuildFlags before M9a, decision 30), in its description and so in its
// build call, which passes the description's: the fastest traversal, and compaction, which the build's compacted-size output
// and compactAccelStruct want in the description and in the call (validation-commandlist.cpp:1404-1410). Never with
// AllowUpdate, which nvrhi's validation layer refuses beside it (validation-device.cpp:1973-1981).
const nvrhi::rt::AccelStructBuildFlags BlasBuildFlags =
	nvrhi::rt::AccelStructBuildFlags::PreferFastTrace | nvrhi::rt::AccelStructBuildFlags::AllowCompaction;

#if FRT_ASSERTIONS_ENABLED
// Whether a BLAS build's geometries equal the ones its stored description keeps in every field but the two buffers, which
// nvrhi nulls in that copy (d3d12-raytracing.cpp:916-937). Every build takes its size check and its scratch from a prebuild of
// the copy (2480-2498), so a field that differed would size them for another BLAS. (The GPU scene's, decision 30.)
bool SameGeometriesButBuffers (
	const std::vector<nvrhi::rt::GeometryDesc>& Stored,
	const std::vector<nvrhi::rt::GeometryDesc>& Built)
{
	if (Stored.size() != Built.size())
	{
		return false;
	}
	for (size_t i = 0; i < Stored.size(); ++i)
	{
		const nvrhi::rt::GeometryDesc& stored = Stored[i];
		const nvrhi::rt::GeometryDesc& built = Built[i];
		// The engine builds triangles only: the union's other members alias the same bytes.
		if (stored.geometryType != nvrhi::rt::GeometryType::Triangles
			|| built.geometryType != nvrhi::rt::GeometryType::Triangles || stored.flags != built.flags
			|| stored.useTransform != built.useTransform
			|| std::memcmp(&stored.transform, &built.transform, sizeof(stored.transform)) != 0)
		{
			return false;
		}
		const nvrhi::rt::GeometryTriangles& a = stored.geometryData.triangles;
		const nvrhi::rt::GeometryTriangles& b = built.geometryData.triangles;
		if (a.indexFormat != b.indexFormat || a.vertexFormat != b.vertexFormat || a.indexOffset != b.indexOffset
			|| a.vertexOffset != b.vertexOffset || a.indexCount != b.indexCount || a.vertexCount != b.vertexCount
			|| a.vertexStride != b.vertexStride || a.opacityMicromap != b.opacityMicromap
			|| a.ommIndexBuffer != b.ommIndexBuffer || a.ommIndexBufferOffset != b.ommIndexBufferOffset
			|| a.ommIndexFormat != b.ommIndexFormat || a.pOmmUsageCounts != b.pOmmUsageCounts
			|| a.numOmmUsageCounts != b.numOmmUsageCounts)
		{
			return false;
		}
	}
	return true;
}
#endif


/**
 * The nvrhi device side (decision 24): a mesh's three buffers through CDevice, placed in the heaps of the allocator the device
 * gave the pool (decision 28), their native resources through the backend, and its BLASes as the GPU scene built them before
 * M9a (decision 30). The allocator is the device's: a range a released buffer leaves returns to it with the release fence,
 * even after these ops are gone. Main thread, inside the GPU tick (and, for ReadBack, between frames).
 *
 * Buffers: today's descriptions and order (GpuScene.cpp's EnsureModel of before M9a), so the raw SRVs take their bindless
 * slots in today's order - the RT vertices (raw SRV, a BLAS build input), the raster vertices (a vertex buffer, no view),
 * the indices (raw SRV, an index buffer, a BLAS build input) - each at exactly its stream's size (CDevice aligns the
 * allocation to 16 bytes, as for every buffer) and in Common, DirectStorage's destination state; publication moves them to
 * today's final states, ShaderResource, VertexBuffer and ShaderResource | IndexBuffer, the D3D12 states of before bit for bit.
 * BLASes: committed (acceleration structures are M13's to place), each with its own compacted-size query and readback, which
 * go with it; a compaction is a new structure, the source released (DeferRelease) together with its query.
 */
class CNvrhiGeometryDeviceOps final : public IGeometryDeviceOps
{
public:
	CNvrhiGeometryDeviceOps (
		rhi::CDevice& InDevice,
		rhi::IGpuBackend& InBackend,
		rhi::CGpuHeapAllocator& InAllocator) noexcept
		: Device(InDevice)
		, Backend(InBackend)
		, Allocator(InAllocator)
	{}

	// A set a GPU batch still wrote when the pool went (a detach whose drain gave up) is not here any more: LeakInFlight kept
	// the batch (its source bytes until its last report) and abandoned the set (Abandon below, cross-piece finding G3-1). A
	// set still held here was never released by the pool (a pool destroyed without its Shutdown: no engine path), so nothing
	// writes it: it goes through Destroy as every other buffer does, before the device shuts down, its views and placed
	// ranges retired with the device's fence. Dropped here, its ranges would never return to the device's allocator, which
	// reports and asserts a range still placed as it goes. So do the structures.
	virtual ~CNvrhiGeometryDeviceOps () override
	{
		if (Device.GetNvrhi() == nullptr)
		{
			return;   // the device already shut down (no engine path): nothing can retire anything any more
		}
		for (const std::unique_ptr<SBufferSet>& set : Sets)
		{
			if (set->bLive)
			{
				DestroySet(*set);
			}
		}
		for (const std::unique_ptr<SBlasSlot>& slot : Blases)
		{
			if (slot->AccelStruct != nullptr)
			{
				ReleaseSlot(*slot);
			}
		}
	}

	CNvrhiGeometryDeviceOps (const CNvrhiGeometryDeviceOps&) = delete;
	CNvrhiGeometryDeviceOps& operator= (const CNvrhiGeometryDeviceOps&) = delete;

	virtual SGeometryGpu Create (const SGeometryCreateDesc& Desc) override
	{
		Failure.Clear();
		const uint32 index = TakeIndex(Sets, FreeSets);
		SBufferSet& set = *Sets[index];
		const rhi::SGpuPlacement placement { &Allocator };
		const rhi::SBufferViews rawSrv { .Srv = rhi::EBufferViewKind::Raw };
		try
		{
			// Today's order: the RT vertices, the raster vertices, the indices. Placed memory is not zeroed: the pool's writes
			// cover each buffer's [0, size) before it publishes (decision 28).
			if (Desc.RtVertexBytes != 0u)
			{
				set.Buffers[Slot(EGeometryStream::RtVertices)] = Device.CreateBuffer(
					nvrhi::BufferDesc()
						.setByteSize(Desc.RtVertexBytes)
						.setCanHaveRawViews(true)
						.setIsAccelStructBuildInput(true)
						.setDebugName(Name(Desc.DebugName, "RtVertices").CStr()),
					rawSrv, placement);
			}
			if (Desc.VertexBytes != 0u)
			{
				set.Buffers[Slot(EGeometryStream::Vertices)] = Device.CreateBuffer(
					nvrhi::BufferDesc()
						.setByteSize(Desc.VertexBytes)
						.setIsVertexBuffer(true)
						.setDebugName(Name(Desc.DebugName, "RasterVertices").CStr()),
					{}, placement);
			}
			if (Desc.IndexBytes != 0u)
			{
				set.Buffers[Slot(EGeometryStream::Indices)] = Device.CreateBuffer(
					nvrhi::BufferDesc()
						.setByteSize(Desc.IndexBytes)
						.setCanHaveRawViews(true)
						.setIsAccelStructBuildInput(true)
						.setIsIndexBuffer(true)
						.setDebugName(Name(Desc.DebugName, "Indices").CStr()),
					rawSrv, placement);
			}
		}
		catch (const std::exception& Error)
		{
			// The mesh fails alone, in one line: the pool's, which names it and its model and carries why (TakeFailure).
			Failure = FString(Error.what());
			DestroySet(set);
			FreeSets.push_back(index);
			return {};
		}
		set.bLive = true;
		SGeometryGpu gpu;
		gpu.Index = index;
		gpu.IndexSrv = set.Buffers[Slot(EGeometryStream::Indices)].Srv;
		gpu.RtVertexSrv = set.Buffers[Slot(EGeometryStream::RtVertices)].Srv;
		for (uint32 stream = 0u; stream < StreamCount; ++stream)
		{
			rhi::SGpuBuffer& buffer = set.Buffers[stream];
			if (buffer.IsValid())
			{
				gpu.NativeForIo[stream] = Backend.GetNativeBufferForIo(*buffer.Buffer);
				gpu.Buffers[stream] = buffer.Buffer.Get();
			}
		}
		return gpu;
	}

	virtual void Publish (
		const SGeometryGpu& Geometry,
		const platform::SNativeFence& Fence,
		CRenderContext& Render) override
	{
		SBufferSet* const set = Find(Geometry);
		frt_assert(set != nullptr);
		if (set == nullptr)
		{
			return;
		}
		// The frame's list waits on the batch's fence before it runs (the renderer drains ExternalWaits right before it executes
		// the list), and the transitions are recorded in the same breath, in today's order: Common -> today's final states,
		// replayed by CBarrierBatch (the one state tracker) when the pool flushes them at its tick's end.
		frt_assert(Render.ExternalWaits != nullptr);
		if (Render.ExternalWaits != nullptr && Fence.Fence != nullptr)
		{
			Render.ExternalWaits->push_back(Fence);
		}
		set->Fence = Fence;
		constexpr EGeometryStream order[] = {
			EGeometryStream::RtVertices, EGeometryStream::Vertices, EGeometryStream::Indices
		};
		for (const EGeometryStream stream : order)
		{
			rhi::SGpuBuffer& buffer = set->Buffers[Slot(stream)];
			if (buffer.IsValid())
			{
				Render.Barriers.Transition(buffer, FinalState(stream));
			}
		}
	}

	virtual void Release (const SGeometryGpu& Geometry) override
	{
		SBufferSet* const set = Find(Geometry);
		frt_assert(set != nullptr);
		if (set == nullptr)
		{
			return;
		}
		DestroySet(*set);
		FreeSets.push_back(Geometry.Index);
	}

	/**
	 * Geometry's buffers are the destinations of a batch whose report never came when the pool went (LeakInFlight; cross-piece
	 * finding G3-1): DirectStorage may still write them, and Release would retire them with the frame fence, which no
	 * DirectStorage write is ordered against. So each is abandoned (CDevice::Abandon: kept for the process, its placed range
	 * never reused) and the set is never handed out again. Before the device shuts down (the pool's Shutdown precedes it).
	 */
	void Abandon (const SGeometryGpu& Geometry)
	{
		SBufferSet* const set = Find(Geometry);
		if (set == nullptr || Device.GetNvrhi() == nullptr)
		{
			return;
		}
		for (rhi::SGpuBuffer& buffer : set->Buffers)
		{
			if (buffer.IsValid())
			{
				Device.Abandon(buffer);
			}
		}
		set->Fence = {};
		// Its index is not freed: the version names it until its batch's last report (SBatch::Orphan), and these ops go
		// right after LeakInFlight (Shutdown resets them, the destructor with the pool), so no set is made again and
		// the index is never reused.
		set->bLive = false;
	}

	virtual SBlasGpu BuildBlas (const SBlasBuildDesc& Desc, CRenderContext& Render) override
	{
		Failure.Clear();
		SBufferSet* const set = Find(Desc.Geometry);
		frt_assert(set != nullptr);
		if (set == nullptr || Render.CommandList == nullptr || !set->Buffers[Slot(EGeometryStream::Indices)].IsValid()
			|| !set->Buffers[Slot(EGeometryStream::RtVertices)].IsValid())
		{
			return {};
		}
		rhi::SGpuBuffer& indices = set->Buffers[Slot(EGeometryStream::Indices)];
		rhi::SGpuBuffer& rtVertices = set->Buffers[Slot(EGeometryStream::RtVertices)];
		FRT_GPU_SCOPE(Render.CommandList, "Scene_BuildBlas");

		// The description and the build from the same values (brief 4.6): one geometry per section, in section order, since
		// DXR's GeometryIndex is the section index the shaders look up. This vector, buffers included, is the description's,
		// so that nvrhi sizes the data buffer from a prebuild of the real addresses (as W0c check 2's BLAS was sized,
		// CompactionCheck.cpp:407), and the build call's. The copy nvrhi keeps has its buffers nulled (d3d12-raytracing.cpp:
		// 916-937) and never goes back into a call.
		nvrhi::rt::AccelStructDesc desc;
		desc.bottomLevelGeometries.reserve(Desc.Sections.size());
		for (size_t s = 0u; s < Desc.Sections.size(); ++s)
		{
			const SMeshSection& section = Desc.Sections[s];
			nvrhi::rt::GeometryTriangles triangles;
			triangles.setIndexBuffer(indices.Buffer.Get())
				.setIndexFormat(nvrhi::Format::R32_UINT)
				.setIndexOffset(static_cast<uint64>(section.IndexOffset) * sizeof(uint32))
				.setIndexCount(section.IndexCount)
				.setVertexBuffer(rtVertices.Buffer.Get())
				.setVertexFormat(nvrhi::Format::RGB32_FLOAT)
				.setVertexOffset(static_cast<uint64>(section.VertexOffset) * assets::SRtVertexBytes)
				.setVertexCount(section.VertexCount)
				.setVertexStride(assets::SRtVertexBytes);
			nvrhi::rt::GeometryDesc geometry;
			// Opaque geometry never invokes any-hit; only alpha-tested/blended sections pay for it.
			const bool bOpaque = s >= Desc.OpaqueSections.size() || Desc.OpaqueSections[s] != 0u;
			geometry.setTriangles(triangles).setFlags(
				bOpaque ? nvrhi::rt::GeometryFlags::Opaque : nvrhi::rt::GeometryFlags::None);
			desc.bottomLevelGeometries.push_back(geometry);
		}
		desc.setBuildFlags(BlasBuildFlags).setDebugName("Blas");

		// A new object per build: nvrhi's validation layer refuses to build an AllowCompaction BLAS again
		// (validation-commandlist.cpp:1787-1794). The pool releases the one it replaces.
		nvrhi::rt::AccelStructHandle blas = CreateAccelStruct(desc);
		if (blas == nullptr)
		{
			return {};
		}
		// Guards against a later edit or an nvrhi update, as both hold by construction here (brief 4.6): the stored
		// description's flags are the constant, and its geometries, from which every build takes its size check and scratch,
		// are the call's in every field but the buffers.
		frt_assert(blas->getDesc().buildFlags == BlasBuildFlags);
		frt_assert(SameGeometriesButBuffers(blas->getDesc().bottomLevelGeometries, desc.bottomLevelGeometries));
		const uint32 index = TakeIndex(Blases, FreeBlases);
		SBlasSlot& slot = *Blases[index];
		slot.AccelStruct = blas;
		try
		{
			// Its compacted size, written by the build and copied into a readback mapped once at its creation.
			slot.CompactedSizeQuery = Device.CreateBuffer(
				nvrhi::BufferDesc().setByteSize(16u).setCanHaveUAVs(true).setDebugName("BlasCompactedSize"));
			slot.CompactedSizeReadback = Device.CreateBuffer(nvrhi::BufferDesc()
				.setByteSize(16u)
				.setCpuAccess(nvrhi::CpuAccessMode::Read)
				.setInitialState(nvrhi::ResourceStates::CopyDest)
				.setDebugName("BlasCompactedSizeReadback"));
		}
		catch (const std::exception& Error)
		{
			// The build fails alone, in one line: the pool's, which names the model and the mesh and carries why (TakeFailure).
			Failure = FString::Format("its compacted-size query could not be created: {}", Error.what());
			ReleaseSlot(slot);
			FreeBlases.push_back(index);
			return {};
		}

		// The build's bracket (brief 2.6, 4.6), in this batch. Before the build, in one flush: the BLAS from its home to
		// AccelStructWrite (a UAV barrier), then the query to UnorderedAccess, the BLAS first as in W0c check 2
		// (CompactionCheck.cpp:445-449).
		rhi::CBarrierBatch barriers;
		barriers.Transition(blas.Get(), nvrhi::ResourceStates::AccelStructWrite);
		barriers.Transition(slot.CompactedSizeQuery, nvrhi::ResourceStates::UnorderedAccess);
		barriers.Flush(Render.CommandList);
		// With automatic barriers off nvrhi requires no state for the build and commits nothing, the flush having left nothing
		// pending: the inputs are in the read states their publication left, the query in UnorderedAccess. The build call
		// itself writes the compacted size (W0c's FRT: compaction patch), and nvrhi's scratch is the frame list's own, a region
		// per build of a chunk no submission still uses (d3d12-upload.cpp:135-159).
		nvrhi::rt::AccelStructCompactedSizeOutput compactedSize;
		compactedSize.setBuffer(slot.CompactedSizeQuery.Buffer.Get()).setOffset(0u);
		Render.CommandList->buildBottomLevelAccelStruct(
			blas, desc.bottomLevelGeometries.data(), desc.bottomLevelGeometries.size(), blas->getDesc().buildFlags,
			&compactedSize);
		// After it, in one flush, before the copy and the TLAS build read them: the BLAS home (a UAV barrier), the query to
		// CopySource.
		barriers.Transition(blas.Get(), nvrhi::ResourceStates::AccelStructBuildBlas);
		barriers.Transition(slot.CompactedSizeQuery, nvrhi::ResourceStates::CopySource);
		barriers.Flush(Render.CommandList);
		// Into the readback buffer, mapped once at its creation: no barrier with automatic barriers off, and the list keeps it
		// among its staging buffers, so nothing waits for it (d3d12-buffer.cpp:639-663).
		Render.CommandList->copyBuffer(
			slot.CompactedSizeReadback.Buffer, 0u, slot.CompactedSizeQuery.Buffer, 0u, sizeof(uint64));
		return SBlasGpu { index, Device.GetNvrhi()->getAccelStructMemoryRequirements(blas).size, blas.Get() };
	}

	virtual uint64 RequestCompaction (const SBlasGpu& Blas) override
	{
		// The pool asks once the frame that recorded the build is done (request frame + MaxFramesInFlight + 1): the copy has
		// landed in the mapped readback.
		const SBlasSlot* const slot = Find(Blas);
		frt_assert(slot != nullptr);
		if (slot == nullptr || slot->CompactedSizeReadback.Mapped == nullptr)
		{
			return 0u;
		}
		uint64 compactedSize = 0u;
		std::memcpy(&compactedSize, slot->CompactedSizeReadback.Mapped, sizeof(uint64));
		return compactedSize;
	}

	virtual SBlasGpu Compact (const SBlasGpu& Blas, uint64 CompactedBytes, CRenderContext& Render) override
	{
		SBlasSlot* const source = Find(Blas);
		frt_assert(source != nullptr);
		if (source == nullptr || Render.CommandList == nullptr || CompactedBytes == 0u)
		{
			return {};
		}
		FRT_GPU_SCOPE(Render.CommandList, "Scene_CompactBlas");
		// A structure of exactly the compacted size (d3d12-raytracing.cpp:885-886), with the source's flags.
		nvrhi::rt::AccelStructDesc desc;
		desc.setCompactedSize(CompactedBytes)
			.setBuildFlags(source->AccelStruct->getDesc().buildFlags)
			.setDebugName("BlasCompacted");
		nvrhi::rt::AccelStructHandle compacted = CreateAccelStruct(desc);
		if (compacted == nullptr)
		{
			return {};   // the source stays
		}
		frt_assert(compacted->getDesc().buildFlags == BlasBuildFlags);
		// Its bracket, each end a flush of its own (UAV barriers). The source gets no request: it was built in an earlier
		// submission, which has completed, as the readback of its size has. compactAccelStruct commits nothing with automatic
		// barriers off; the validation layer marks the destination built, which the TLAS build checks.
		rhi::CBarrierBatch barriers;
		barriers.Transition(compacted.Get(), nvrhi::ResourceStates::AccelStructWrite);
		barriers.Flush(Render.CommandList);
		Render.CommandList->compactAccelStruct(compacted, source->AccelStruct);
		barriers.Transition(compacted.Get(), nvrhi::ResourceStates::AccelStructBuildBlas);
		barriers.Flush(Render.CommandList);
		const uint32 index = TakeIndex(Blases, FreeBlases);   // never the source's: it is live (the slots do not move)
		Blases[index]->AccelStruct = compacted;
		// The source, its query and its readback go with this frame's fence (the pool keeps only the copy).
		ReleaseSlot(*source);
		FreeBlases.push_back(Blas.Index);
		return SBlasGpu { index, Device.GetNvrhi()->getAccelStructMemoryRequirements(compacted).size, compacted.Get() };
	}

	virtual void ReleaseBlas (const SBlasGpu& Blas) override
	{
		SBlasSlot* const slot = Find(Blas);
		frt_assert(slot != nullptr);
		if (slot == nullptr)
		{
			return;
		}
		ReleaseSlot(*slot);
		FreeBlases.push_back(Blas.Index);
	}

	[[nodiscard]] rhi::CGpuHeapAllocator& GetAllocator () const noexcept { return Allocator; }

	// Why the last Create or BuildBlas failed (a CDevice or nvrhi exception's text), once; empty when nothing said why. These
	// ops log nothing of their own: a mesh or BLAS failure is one line (the conventions' "logs once with its referrer chain"),
	// the pool's, which names the mesh and its model and carries this.
	[[nodiscard]] FString TakeFailure () { return std::exchange(Failure, FString()); }

#if FRT_WITH_DEV_TOOLS
	/**
	 * Decision 47's readback: Geometry's Stream as the GPU holds it, its first Bytes bytes (the stream's logical bytes). Between
	 * frames, after the frame whose list the publication's transitions were flushed into has run (the buffer's tracked state is
	 * then the GPU's): an nvrhi readback buffer, the buffer's round trip to CopySource and back through CBarrierBatch on a
	 * command list of its own, which waits on the publication's batch fence before it runs (QueueWaitExternal, as the frame's
	 * list did), one copyBuffer, then the readback mapped (mapBuffer waits for the copy's submission). False when the set or
	 * the stream is unknown, or a step fails.
	 */
	bool ReadBack (const SGeometryGpu& Geometry, EGeometryStream Stream, uint64 Bytes, std::vector<uint8>& Out)
	{
		Out.clear();
		SBufferSet* const set = Find(Geometry);
		if (set == nullptr)
		{
			return false;
		}
		rhi::SGpuBuffer& buffer = set->Buffers[Slot(Stream)];
		if (Bytes == 0u)
		{
			return true;   // an empty stream: no buffer, nothing to read
		}
		if (!buffer.IsValid() || Bytes > buffer.Size)
		{
			return false;
		}
		nvrhi::IDevice* const device = Device.GetNvrhi();
		nvrhi::BufferDesc desc;
		desc.setByteSize(Bytes)
			.setCpuAccess(nvrhi::CpuAccessMode::Read)
			.setInitialState(nvrhi::ResourceStates::CopyDest)
			.setDebugName("FRT geometry readback");
		nvrhi::BufferHandle readback = device->createBuffer(desc);
		nvrhi::CommandListHandle list = readback
			? device->createCommandList(nvrhi::CommandListParameters().setEnableImmediateExecution(false))
			: nvrhi::CommandListHandle();
		if (!readback || !list)
		{
			// nvrhi has logged why, as "[nvrhi] error: ...".
			return false;
		}
		// Neither may outlive nvrhi's device: the backend's guard sees both, as it sees every nvrhi object.
		Backend.GetLiveObjects().Add(readback.Get(), "buffer", "FRT geometry readback");
		Backend.GetLiveObjects().Add(list.Get(), "command list", "FRT geometry readback");
		list->open();
		list->setEnableAutomaticBarriers(false);
		rhi::CBarrierBatch barriers;
		const nvrhi::ResourceStates state = buffer.State;
		barriers.Transition(buffer, nvrhi::ResourceStates::CopySource);
		barriers.Flush(list.Get());
		list->copyBuffer(readback, 0u, buffer.Buffer, 0u, Bytes);
		barriers.Transition(buffer, state);
		barriers.Flush(list.Get());
		list->close();
		if (set->Fence.Fence != nullptr)
		{
			Backend.QueueWaitExternal(set->Fence);
		}
		device->executeCommandList(list);
		const auto* const mapped = static_cast<const uint8*>(device->mapBuffer(readback, nvrhi::CpuAccessMode::Read));
		const bool bRead = mapped != nullptr;
		if (bRead)
		{
			Out.assign(mapped, mapped + Bytes);
			device->unmapBuffer(readback);
		}
		// Through the fence-keyed queue, as everything the engine drops.
		Device.DeferRelease(readback.Get());
		Device.DeferRelease(list.Get());
		return bRead;
	}
#endif

private:
	struct SBufferSet
	{
		rhi::SGpuBuffer Buffers[StreamCount];   // by EGeometryStream; invalid for an empty stream
		platform::SNativeFence Fence;           // its publication's batch fence (ReadBack waits on it)
		bool bLive = false;
	};


	struct SBlasSlot
	{
		nvrhi::rt::AccelStructHandle AccelStruct;
		rhi::SGpuBuffer CompactedSizeQuery;   // none on a compacted copy
		rhi::SGpuBuffer CompactedSizeReadback;
	};


	[[nodiscard]] static constexpr uint32 Slot (EGeometryStream Stream) noexcept { return static_cast<uint32>(Stream); }

	// Today's final states (GpuScene.cpp's uploads before M9a): NON_PIXEL_SHADER_RESOURCE | PIXEL_SHADER_RESOURCE,
	// VERTEX_AND_CONSTANT_BUFFER, and both read states with INDEX_BUFFER.
	[[nodiscard]] static nvrhi::ResourceStates FinalState (EGeometryStream Stream) noexcept
	{
		switch (Stream)
		{
			case EGeometryStream::Vertices: return nvrhi::ResourceStates::VertexBuffer;
			case EGeometryStream::Indices:
				return nvrhi::ResourceStates::ShaderResource | nvrhi::ResourceStates::IndexBuffer;
			case EGeometryStream::RtVertices: return nvrhi::ResourceStates::ShaderResource;
		}
		return nvrhi::ResourceStates::ShaderResource;
	}

	// "<mesh> <Kind>" (the debug layer's, PIX's and the live-object guard's name), or today's Kind alone for an unnamed mesh.
	[[nodiscard]] static FString Name (FStringView Mesh, const char* Kind)
	{
		return Mesh.IsEmpty() ? FString(Kind) : FString::Format("{} {}", Mesh, Kind);
	}

	template <typename T>
	[[nodiscard]] static uint32 TakeIndex (std::vector<std::unique_ptr<T>>& Items, std::vector<uint32>& Free)
	{
		if (!Free.empty())
		{
			const uint32 index = Free.back();
			Free.pop_back();
			return index;
		}
		Items.push_back(std::make_unique<T>());
		return static_cast<uint32>(Items.size() - 1u);
	}

	// The set Geometry names, live and holding exactly Geometry's buffers; null otherwise.
	[[nodiscard]] SBufferSet* Find (const SGeometryGpu& Geometry) const noexcept
	{
		if (Geometry.Index >= Sets.size() || !Sets[Geometry.Index]->bLive)
		{
			return nullptr;
		}
		SBufferSet& set = *Sets[Geometry.Index];
		for (uint32 stream = 0u; stream < StreamCount; ++stream)
		{
			if (set.Buffers[stream].Buffer.Get() != Geometry.Buffers[stream])
			{
				return nullptr;
			}
		}
		return &set;
	}

	// The slot Blas names, holding exactly Blas's structure; null otherwise.
	[[nodiscard]] SBlasSlot* Find (const SBlasGpu& Blas) const noexcept
	{
		return Blas.Index < Blases.size() && Blases[Blas.Index]->AccelStruct != nullptr
				&& Blases[Blas.Index]->AccelStruct.Get() == Blas.AccelStruct
			? Blases[Blas.Index].get()
			: nullptr;
	}

	// Through CDevice::Destroy: each buffer's view and placed range retire with this frame's fence.
	void DestroySet (SBufferSet& Set)
	{
		for (rhi::SGpuBuffer& buffer : Set.Buffers)
		{
			if (buffer.IsValid())
			{
				Device.Destroy(buffer);
			}
		}
		Set.Fence = {};
		Set.bLive = false;
	}

	// Through the fence-keyed queue (N8): the structure, its query and its readback.
	void ReleaseSlot (SBlasSlot& Slot)
	{
		Device.DeferRelease(Slot.AccelStruct.Get());
		Slot.AccelStruct = nullptr;
		if (Slot.CompactedSizeQuery.IsValid())
		{
			Device.Destroy(Slot.CompactedSizeQuery);
		}
		if (Slot.CompactedSizeReadback.IsValid())
		{
			Device.Destroy(Slot.CompactedSizeReadback);
		}
	}

	// nvrhi's structure, on the backend's guard (its data buffer's destructor uses device state: no structure may outlive
	// nvrhi's device); null when nvrhi refused the description (its validation layer has logged why, as "[nvrhi] error: ...",
	// validation-device.cpp:1958-1990), which fails that build alone.
	[[nodiscard]] nvrhi::rt::AccelStructHandle CreateAccelStruct (const nvrhi::rt::AccelStructDesc& Desc)
	{
		nvrhi::rt::AccelStructHandle accelStruct = Device.GetNvrhi()->createAccelStruct(Desc);
		if (accelStruct != nullptr)
		{
			Backend.GetLiveObjects().Add(
				accelStruct.Get(), "acceleration structure",
				FStringView(Desc.debugName.c_str(), Desc.debugName.size()));
		}
		return accelStruct;
	}

	rhi::CDevice& Device;
	rhi::IGpuBackend& Backend;
	rhi::CGpuHeapAllocator& Allocator;
	std::vector<std::unique_ptr<SBufferSet>> Sets;
	std::vector<uint32> FreeSets;
	std::vector<std::unique_ptr<SBlasSlot>> Blases;
	std::vector<uint32> FreeBlases;
	FString Failure;   // TakeFailure's
};
}


struct CGpuGeometryPool::SImpl
{
	// Declared first, destroyed last: a set the pool never released goes through Destroy after the pool's state (a leaked
	// batch's sets were abandoned by LeakInFlight before).
	std::unique_ptr<CNvrhiGeometryDeviceOps> NvrhiOps;   // Initialize(CDevice&, IGpuBackend&)'s; null over another device side
	IGeometryDeviceOps* Ops = nullptr;
	assets::CIoDispatcher* Dispatcher = nullptr;
	assets::SGpuResidencyDesc Desc;
	bool bRefusingAdmit = false;
	double ReportTimeoutOverride = 0.0;   // the test seam's bound (0: decision 26's)
	uint64 BudgetOverride = 0u;           // SetBudgetBytesForTest's budget (0: the split's, M9b decision 14)

	std::shared_ptr<SShared> Shared = std::make_shared<SShared>();
	std::vector<std::unique_ptr<SVersion>> Versions;
	std::unordered_map<uint64, SMeshEntry> Entries;
	std::vector<SVersion*> Queue;                  // by QueueSequence: the use order
	std::deque<std::unique_ptr<SBatch>> Batches;   // in issue order
	std::vector<SGeometryGpu> PendingReleases;
	std::vector<SBlasGpu> PendingBlasReleases;
	// The BLAS records (M9b decisions 15, 16): owned in the order they were made (first-ask order: UpdateCompaction's), found
	// by lookup hash (each bucket in the order its records were made) and by model (the one record a model names), and the
	// queue of the unbuilt ones, first in first out. Only the vector and the queue are ever walked.
	std::vector<std::unique_ptr<SBlasRecord>> Blases;
	std::unordered_map<uint64, std::vector<SBlasRecord*>> BlasByLookup;
	std::unordered_map<uint64, SBlasRecord*> BlasByModel;
	std::deque<SBlasRecord*> BlasQueue;
	uint64 ServeSerial = 0u;   // + 1 at every ServeBlasQueue: the count a record's QueuedAtServe is (M9b decision 34)

	uint64 ResidentBytes = 0u;   // the published versions' charges (GetResidentBytes)
	uint64 KeptBytes = 0u;       // of them, the kept entries' (M9b decision 4: published at zero GPU uses; SyncKept)
	uint32 PublishedSinceTake = 0u;
	uint64 TickSerial = 1u;   // + 1 at every GPU tick: the count a kept tick is (M9b decision 4)
	uint64 NextQueue = 0u;
	uint64 NextIssue = 0u;
	uint64 NextPublish = 0u;

	assets::SGeometryPoolStats Stats;
	std::unordered_set<uint64> UsedKeys;
	std::unordered_set<uint64> PublishedKeys;

	// Why the device side's last Create or BuildBlas failed, for the one line that failure logs (the nvrhi ops say; another
	// device side says nothing).
	[[nodiscard]] FString TakeDeviceFailure () { return NvrhiOps != nullptr ? NvrhiOps->TakeFailure() : FString(); }

	// ---- Entries and versions ----

	[[nodiscard]] SMeshEntry* FindEntry (assets::HAsset Owner)
	{
		const auto it = Owner.IsValid() ? Entries.find(KeyOf(Owner)) : Entries.end();
		return it != Entries.end() ? &it->second : nullptr;
	}

	[[nodiscard]] const SMeshEntry* FindEntry (assets::HAsset Owner) const
	{
		const auto it = Owner.IsValid() ? Entries.find(KeyOf(Owner)) : Entries.end();
		return it != Entries.end() ? &it->second : nullptr;
	}

	// Version's buffers go: released at the start of the next GPU tick (Destroy, retired with that frame's fence), and its
	// published view with them.
	void ReleaseGpu (SVersion& Version)
	{
		if (Version.Gpu.IsValid())
		{
			PendingReleases.push_back(Version.Gpu);
			++Stats.Released;
		}
		Version.Gpu = SGeometryGpu {};
		Version.Buffers = SGeometryBuffers {};
	}

	// Decision 33: a reload's replacement is written only once its payload took the owner's slot. A shadow finalized in a
	// Wait-scope Pump admits its mesh at once, while the swap comes in the next full Pump's step 7 (ContentVersion + 1); a
	// GPU tick in between would publish the new bytes under the old ContentVersion for good (nothing tells the pool of the
	// swap but that number), and should the shadow then be discarded unswapped, its CancelReplacement would find the
	// replacement published already, drawn for a payload the slot never took. So until the owner's ContentVersion moves
	// past the one it was admitted under, it keeps its place in the queue unwritten, and the published version stays. An
	// in-slot load (a revive) bumps the version as its Finalize returns, before any GPU tick, so it never waits.
	[[nodiscard]] static bool AwaitsSwap (SVersion& Version)
	{
		if (!Version.bAwaitsSwap)
		{
			return false;
		}
		const assets::CSlotTable* const table = assets::CSlotTable::GetCurrent();
		Version.bAwaitsSwap = table != nullptr && table->IsLive(Version.Owner)
			&& table->GetContentVersion(Version.Owner) == Version.AdmittedContentVersion;
		return Version.bAwaitsSwap;
	}

	// G3-5: Version's payload is its owner slot's now, so the slot's ContentVersion is that payload's; recorded once, and
	// stamped at its publication whenever that comes. Called where that holds: a version about to be written (a replacement
	// only once its swap was seen, AwaitsSwap; a current version only while no replacement is pending), and the current
	// version when a replacement is admitted, before that replacement's payload can swap in (the first admit's payload takes
	// the slot only as its Finalize returns, so it is never recorded at its Admit). No slot table current, or the slot no
	// longer live: 0, as every version records then.
	static void NotePayloadVersion (SVersion& Version)
	{
		if (Version.bPayloadVersionKnown)
		{
			return;
		}
		const assets::CSlotTable* const table = assets::CSlotTable::GetCurrent();
		Version.PayloadContentVersion = table != nullptr ? table->GetContentVersion(Version.Owner) : 0u;
		Version.bPayloadVersionKnown = true;
	}

	// The version goes: its buffers released, its CPU streams' references dropped. It must be in no queue or live batch.
	void DestroyVersion (SVersion* Version)
	{
		ReleaseGpu(*Version);
		const auto it = std::find_if(
			Versions.begin(), Versions.end(),
			[Version] (const std::unique_ptr<SVersion>& Owned) { return Owned.get() == Version; });
		frt_assert(it != Versions.end());
		if (it != Versions.end())
		{
			std::swap(*it, Versions.back());
			Versions.pop_back();
		}
	}

	void QueueVersion (SVersion* Version)
	{
		if (Version->QueueSequence == 0u)
		{
			Version->QueueSequence = ++NextQueue;
		}
		Version->State = EVersionState::Queued;
		const auto at = std::upper_bound(
			Queue.begin(), Queue.end(), Version,
			[] (const SVersion* A, const SVersion* B) { return A->QueueSequence < B->QueueSequence; });
		Queue.insert(at, Version);
	}

	// Out of the queue and back to Admitted: its buffers (kept across a barrier cancel) released, its place forgotten.
	void Unqueue (SVersion* Version)
	{
		Queue.erase(std::remove(Queue.begin(), Queue.end(), Version), Queue.end());
		ReleaseGpu(*Version);
		Version->State = EVersionState::Admitted;
		Version->QueueSequence = 0u;
	}

	// What a GPU use writes: the newest version (the pending replacement, else the current one), when it has no buffers
	// and is not on its way. An empty current version is never written; an empty replacement publishes without a write.
	void QueueNewest (SMeshEntry& Entry)
	{
		SVersion* const newest = Entry.Replacement != nullptr ? Entry.Replacement : Entry.Current;
		if (newest == nullptr || newest->State != EVersionState::Admitted
			|| (newest == Entry.Current && newest->IsEmpty()))
		{
			if (newest != nullptr
				&& (newest->State == EVersionState::Writing || newest->State == EVersionState::Written))
			{
				// On its way already, and wanted again: written, it publishes at the next GPU tick. A batch that outlived its
				// tick is Written from the CPU tick that took its report in (the next Pump) until that GPU tick, so a use
				// that came back in between must keep it too.
				newest->bReleaseOnReport = false;
			}
			return;
		}
		QueueVersion(newest);
	}

	// An owner let Version go (Remove, CancelReplacement, a newer Admit): queued, admitted, failed or published, now; being
	// written, once its batch reports.
	void DropVersion (SVersion* Version)
	{
		if (Version == nullptr)
		{
			return;
		}
		switch (Version->State)
		{
			case EVersionState::Queued:
				Unqueue(Version);
				DestroyVersion(Version);
				break;
			case EVersionState::Writing:
			case EVersionState::Written: Version->bDropped = true; break;
			case EVersionState::Admitted:
			case EVersionState::Published:
			case EVersionState::Failed: DestroyVersion(Version); break;
		}
	}

	// Decision 23 (G4-7): the charge in Owner's GpuGeometry column, which the Loaded assets window adds to the slot's bytes.
	// Nothing for a slot no longer live (it went, or was reused under another generation), or with no slot table current.
	static void SetColumn (assets::HAsset Owner, uint64 Bytes)
	{
		assets::CSlotTable* const table = assets::CSlotTable::GetCurrent();
		if (table != nullptr && table->IsLive(Owner))
		{
			table->SetResidentBytes(Owner, GpuGeometryPoolColumn, Bytes);
		}
	}

	void Charge (SMeshEntry& Entry, uint64 Bytes)
	{
		Entry.Charge = Bytes;
		ResidentBytes += Bytes;
		SetColumn(Entry.Owner, Bytes);
		SyncKept(Entry);
	}

	void Uncharge (SMeshEntry& Entry)
	{
		ResidentBytes -= std::min(ResidentBytes, Entry.Charge);
		if (Entry.Charge != 0u)
		{
			SetColumn(Entry.Owner, 0u);
		}
		Entry.Charge = 0u;
		SyncKept(Entry);
	}

	// ---- Kept versions and the LRU (M9b decisions 4, 5, 8) ----

	// Entry is kept: no GPU use holds it and its current version is published with buffers, charged. A version still being
	// written when its last use went is not kept yet (the walk never releases it before it publishes); it is from its
	// publication on, with the kept tick of that RemoveGpuUse.
	[[nodiscard]] static bool IsKept (const SMeshEntry& Entry) noexcept
	{
		return Entry.Uses == 0u && Entry.Current != nullptr && Entry.Current->IsVisible();
	}

	// KeptBytes follows Entry: after any change of its uses, its current version's state or its charge (Charge and Uncharge
	// call it; AddGpuUse and RemoveGpuUse too).
	void SyncKept (SMeshEntry& Entry) noexcept
	{
		const uint64 bytes = IsKept(Entry) ? Entry.Charge : 0u;
		KeptBytes = KeptBytes - std::min(KeptBytes, Entry.KeptCharge) + bytes;
		Entry.KeptCharge = bytes;
	}

	// The owner's SAssetId64 value for the eviction order (0 with no slot table current or the slot gone: the slot keys then
	// decide alone).
	[[nodiscard]] static uint64 IdOf (assets::HAsset Owner) noexcept
	{
		const assets::CSlotTable* const table = assets::CSlotTable::GetCurrent();
		return table != nullptr && table->IsLive(Owner) ? table->GetId64(Owner).Value : 0u;
	}

	/**
	 * Decision 5's walk: the kept entries ranked by EvictsBefore ({ Background, kept tick, charged bytes, owner id, owner
	 * slot index and generation }: a GPU use carries no priority, and writing a version again costs its bytes, no I/O),
	 * each released while More(bytes freed so far) holds. A release is a pool-only one: the charge drops now, the buffers go
	 * to PendingReleases (destroyed at the next TickGpu, behind the fences), the version is Admitted again with its CPU
	 * streams, and the next use writes it again from them. The owner slot is left as it was: Ready while something holds the
	 * mesh, or Cached (a kept mesh whose model went Cached), which the manager's walks may then evict. No built (or failed)
	 * BLAS record names a kept version (decision 6: the GPU scene releases a model's BLAS before its use, and a shared record
	 * goes with its last model; serving builds none over a mesh with no GPU use, IsBuildable), so none goes with it; a record
	 * still queued over it is dropped unbuilt when served (decision 16). Returns the bytes freed.
	 */
	template <typename TMore>
	uint64 ReleaseKept (TMore&& More)
	{
		if (KeptBytes == 0u)
		{
			return 0u;
		}
		struct SCandidate
		{
			SMeshEntry* Entry = nullptr;
			assets::SEvictionRank Rank;
		};
		std::vector<SCandidate> candidates;
		for (auto& [key, entry] : Entries)
		{
			if (IsKept(entry))
			{
				candidates.push_back(SCandidate {
					&entry,
					assets::SEvictionRank {
						assets::ELoadPriority::Background, entry.KeptTick, entry.Charge, IdOf(entry.Owner),
						entry.Owner.Index, entry.Owner.Generation
					}
				});
			}
		}
		// Ranks are unique (an owner's slot index and generation are its key), so the order is a function of ticks and data
		// alone, never of the map's.
		std::sort(
			candidates.begin(), candidates.end(),
			[] (const SCandidate& A, const SCandidate& B) { return assets::EvictsBefore(A.Rank, B.Rank); });
		uint64 freed = 0u;
		for (const SCandidate& candidate : candidates)
		{
			if (!More(freed))
			{
				break;
			}
			SMeshEntry& entry = *candidate.Entry;
			SVersion& version = *entry.Current;
#if FRT_ASSERTIONS_ENABLED
			const uint64 meshKey = KeyOf(entry.Owner);
			[[maybe_unused]] const bool bNoBlasNamesAKeptVersion = std::none_of(
				Blases.begin(), Blases.end(), [&] (const std::unique_ptr<SBlasRecord>& Record)
			{
				return Record->bAttempted && Record->MeshKey == meshKey
					&& Record->PublishSerial == version.PublishSerial;
			});
			frt_assert(bNoBlasNamesAKeptVersion);   // decision 6: the GPU scene released the model's BLAS before its use
#endif
			const uint64 bytes = entry.Charge;
			ReleaseGpu(version);
			version.State = EVersionState::Admitted;
			version.QueueSequence = 0u;
			Uncharge(entry);
			++Stats.LruReleases;
			freed += bytes;
		}
		return freed;
	}

	// ---- Diagnostics ----

	// The referrer chain of a mesh (the Conventions' rule): the model whose imports name it, with that model's first
	// requester; else the mesh's own first requester. A slot-table walk, on a failure only.
	[[nodiscard]] static FString DescribeUsers (assets::HAsset Owner)
	{
		const assets::CSlotTable* const table = assets::CSlotTable::GetCurrent();
		if (table == nullptr)
		{
			return FString();
		}
		assets::HAsset user;
		table->ForEachLive([&] (assets::HAsset Slot)
		{
			if (user.IsValid() || Slot == Owner)
			{
				return;
			}
			const std::span<const assets::HAsset> imports = table->GetImports(Slot);
			if (std::find(imports.begin(), imports.end(), Owner) != imports.end())
			{
				user = Slot;
			}
		});
		if (user.IsValid())
		{
			const FStringView name = table->GetDebugName(user);
			const FString model =
				!name.IsEmpty() ? FString(name) : FString::Format("model {:016x}", table->GetId64(user).Value);
			const assets::SSlotRequester first = table->GetFirstRequester(user);
			return first.IsSet()
				? FString::Format(" (the mesh of {}, first requested at {}:{})", model, first.File, first.Line)
				: FString::Format(" (the mesh of {})", model);
		}
		const assets::SSlotRequester first = table->GetFirstRequester(Owner);
		return first.IsSet() ? FString::Format(" (first requested at {}:{})", first.File, first.Line) : FString();
	}

	void FailVersion (SVersion* Version, const platform::SIoGroupStatus* Status, const SBatch* Batch, FStringView Why)
	{
		ReleaseGpu(*Version);
		Version->State = EVersionState::Failed;
		Version->QueueSequence = 0u;
		++Stats.Failed;

		FString detail(Why);
		if (Status != nullptr && Status->bRefused)
		{
			detail = FString("the I/O backend refused its GPU write");
			if (Batch != nullptr && Dispatcher != nullptr && Status->FirstFailure < Batch->WriteSizes.size())
			{
				detail += FString::Format(
					" (a {}-byte buffer write; the {} backend takes at most {} bytes in one request)",
					Batch->WriteSizes[Status->FirstFailure], Dispatcher->GetBackend().GetName(),
					Dispatcher->GetBackend().GetMaxReadBytes());
			}
		}
		else if (Status != nullptr)
		{
			detail = FString::Format("its GPU write failed (write {} of its batch)", Status->FirstFailure);
		}
		constexpr uint32 code = FRT_WITH_DEV_TOOLS ? assets::Load001 : assets::Load003;
		SMeshEntry* const entry = FindEntry(Version->Owner);
		const bool bOwners = entry != nullptr && (entry->Current == Version || entry->Replacement == Version);
		const FString users = DescribeUsers(Version->Owner);
		if (bOwners && entry->Replacement == Version)
		{
			// A reload's mesh: the version published before stays (decision 33), or, when none is, the current one is written
			// at its use.
			log::Error(
				log::Assets, "{} {}{}: {}; the mesh loaded before stays", FormatDiagnosticCode(code), Version->Name,
				users, detail);
			entry->Replacement = nullptr;
			entry->bCopyLost = true;   // the owner's payload (it was written after its swap) is not what its uses draw
			DestroyVersion(Version);
			if (entry->Uses > 0u)
			{
				QueueNewest(*entry);
			}
			return;
		}
		log::Error(log::Assets, "{} {}{}: {}", FormatDiagnosticCode(code), Version->Name, users, detail);
		if (!bOwners)
		{
			DestroyVersion(Version);
		}
		else
		{
			entry->bCopyLost = true;
		}
		// The owner's current version stays its own, Failed, until a replacement publishes: its uses draw nothing.
	}

	// ---- Reports and publication ----

	// Whether Version's write is issued and its batch already reported it failed (not a barrier's cancel): the next
	// DrainReports (TickCpu, in a full Pump's step 8, or TickGpu) fails it, so its copy is as good as lost already
	// (IsCopyCurrent).
	[[nodiscard]] bool HasUntakenFailure (const SVersion* Version) const
	{
		if (Version == nullptr || Version->State != EVersionState::Writing)
		{
			return false;
		}
		for (const std::unique_ptr<SBatch>& owned : Batches)
		{
			const SBatch& batch = *owned;
			if (batch.bProcessed)
			{
				continue;
			}
			for (size_t group = 0u; group < batch.Versions.size(); ++group)
			{
				if (batch.Versions[group] == Version)
				{
					const std::lock_guard lock(Shared->Mutex);
					const platform::SIoGroupStatus& status = batch.Statuses[group];
					return batch.Reported[group] != 0u && status.bFailed && !WasCancelled(status);
				}
			}
		}
		return false;
	}

	// Takes in every batch whose every group was reported since the last call (in any order).
	void DrainReports ()
	{
		for (std::unique_ptr<SBatch>& owned : Batches)
		{
			SBatch& batch = *owned;
			if (batch.bProcessed || !batch.IsReported())
			{
				continue;
			}
			batch.bProcessed = true;
			std::vector<platform::SIoGroupStatus> statuses;
			{
				const std::lock_guard lock(Shared->Mutex);
				statuses = batch.Statuses;
			}
			for (size_t group = 0u; group < batch.Versions.size(); ++group)
			{
				SVersion* const version = batch.Versions[group];
				if (version == nullptr)
				{
					continue;
				}
				const platform::SIoGroupStatus& status = statuses[group];
				if (!status.bFailed)
				{
					// Bytes on the GPU (SGeometryPoolStats::UploadedBytes): counted when written, so a write the barrier cancelled
					// and issued again counts once, a failed one never.
					Stats.UploadedBytes += version->GetTotalBytes();
					// Decision 44's "cooked mesh uploads" (S1-54): every write of a cooked mesh's buffers, a re-upload included.
					Stats.UploadsCooked += version->bTransient ? 0u : 1u;
				}
				if (version->bDropped)
				{
					batch.Versions[group] = nullptr;
					DestroyVersion(version);
				}
				else if (!status.bFailed)
				{
					version->State = EVersionState::Written;
				}
				else if (WasCancelled(status))
				{
					// The barrier cancelled it: back into the queue at its place, its buffers (still in COMMON) kept, unless
					// nothing uses it any more (M9b decision 4: nothing was written, so nothing is kept), it is a stale version
					// a replacement's Admit let go, or a replacement admitted since is its owner's newest version (one version
					// of an owner is queued at most: the newest, which its use already queued): then it waits, admitted and
					// without buffers, for the replacement to publish (and drop it) or to go (and queue it again).
					batch.Versions[group] = nullptr;
					const SMeshEntry* const entry = FindEntry(version->Owner);
					const bool bSuperseded =
						entry != nullptr && entry->Replacement != nullptr && entry->Replacement != version;
					const bool bUnused = entry != nullptr && entry->Uses == 0u;
					if (version->bReleaseOnReport || bSuperseded || bUnused)
					{
						version->bReleaseOnReport = false;
						ReleaseGpu(*version);
						version->State = EVersionState::Admitted;
						version->QueueSequence = 0u;
					}
					else
					{
						QueueVersion(version);
					}
				}
				else
				{
					batch.Versions[group] = nullptr;
					FailVersion(version, &status, &batch, {});
				}
			}
		}
	}

	void PublishVersion (SVersion* Version, const platform::SNativeFence& Fence, CRenderContext& Render)
	{
		SMeshEntry* const entry = FindEntry(Version->Owner);
		// Every version whose owner let it go is dropped (Remove, ReleaseAll), so a written version has its entry.
		frt_assert(entry != nullptr && (entry->Current == Version || entry->Replacement == Version));
		if (entry == nullptr || (entry->Current != Version && entry->Replacement != Version))
		{
			DestroyVersion(Version);
			return;
		}
		if (Version->Gpu.IsValid())
		{
			Ops->Publish(Version->Gpu, Fence, Render);
		}
		Version->State = EVersionState::Published;
		Version->QueueSequence = 0u;
		Version->PublishSerial = ++NextPublish;
		// The version of the bytes it holds (G3-5), recorded when its payload was the slot's; not the slot's live version, which
		// a later payload may have moved (a replacement whose write failed, so this one was written again).
		NotePayloadVersion(*Version);
		Version->Buffers.Gpu = Version->Gpu;
		Version->Buffers.ContentVersion = Version->PayloadContentVersion;
		Version->Buffers.Sections = Version->Sections;
		Version->Buffers.Vertices = Version->Vertices;
		Version->Buffers.Indices = Version->Indices;
		Version->Buffers.BoundsMin = Version->BoundsMin;
		Version->Buffers.BoundsMax = Version->BoundsMax;
		++PublishedSinceTake;

		if (entry->Replacement == Version)
		{
			// Decision 33: the owner switches to the new version; the old one's buffers go.
			SVersion* const old = entry->Current;
			frt_assert(old == nullptr || old->State != EVersionState::Queued);   // one version of an owner is queued at most: the newest
			const bool bReplacedVisible = old != nullptr && old->IsVisible();
			entry->Current = Version;
			entry->Replacement = nullptr;
			entry->bCopyLost = false;   // the newest version admitted for the owner is the one drawn
			Uncharge(*entry);
			DropVersion(old);
			Stats.Replaced += bReplacedVisible ? 1u : 0u;
		}
		if (Version->IsVisible())
		{
			Charge(*entry, Version->GetCharge());   // the pool's total and the owner slot's GpuGeometry column (G4-7)
			PublishedKeys.insert(KeyOf(Version->Owner));
			Stats.Published = static_cast<uint32>(PublishedKeys.size());
		}
	}

	// The batches reported since the last call, in issue order: each written version publishes (in its batch's group
	// order, the use order; at zero uses it is kept from then on, M9b decision 4), unless a replacement's Admit made it stale
	// meanwhile (bReleaseOnReport).
	void PublishReported (CRenderContext& Render)
	{
		DrainReports();
		for (auto it = Batches.begin(); it != Batches.end();)
		{
			SBatch& batch = **it;
			if (!batch.bProcessed)
			{
				++it;
				continue;
			}
			platform::SNativeFence fence;
			const bool bFence = Dispatcher != nullptr && Dispatcher->GetGpuFence(batch.Handle, fence);
			for (SVersion*& version : batch.Versions)
			{
				if (version == nullptr)
				{
					continue;
				}
				if (version->bDropped)
				{
					DestroyVersion(version);
				}
				else if (version->State == EVersionState::Written && version->bReleaseOnReport)
				{
					version->bReleaseOnReport = false;
					ReleaseGpu(*version);
					version->State = EVersionState::Admitted;
					version->QueueSequence = 0u;
				}
				else if (version->State == EVersionState::Written)
				{
					frt_assert(bFence);   // a reported GPU batch has its fence (IoBackend.h, the GPU-batch contract)
					PublishVersion(version, bFence ? fence : platform::SNativeFence {}, Render);
				}
				version = nullptr;
			}
			it = Batches.erase(it);
		}
	}

	void ReleasePending ()
	{
		for (const SGeometryGpu& gpu : PendingReleases)
		{
			Ops->Release(gpu);
		}
		PendingReleases.clear();
		for (const SBlasGpu& blas : PendingBlasReleases)
		{
			Ops->ReleaseBlas(blas);
		}
		PendingBlasReleases.clear();
	}

	// ---- Issue ----

	// Version's streams as buffer writes: each stream from its CPU block into its buffer, in writes of at most MaxRead bytes
	// at increasing offsets, covering [0, size) exactly; an empty stream has no buffer and no write.
	static void AppendWrites (const SVersion& Version, uint32 MaxRead, std::vector<platform::SIoRead>& Writes)
	{
		const uint64 most = std::max<uint64>(MaxRead, 1u);
		for (uint32 stream = 0u; stream < StreamCount; ++stream)
		{
			const EGeometryStream kind = static_cast<EGeometryStream>(stream);
			const uint64 bytes = Version.GetStreamBytes(kind);
			const uint8* const source = static_cast<const uint8*>(Version.GetStreamData(kind));
			for (uint64 offset = 0u; offset < bytes; offset += most)
			{
				platform::SIoRead write;
				write.NativeResource = Version.Gpu.NativeForIo[stream];
				write.SourceMemory = source + offset;
				write.Size = static_cast<uint32>(std::min(most, bytes - offset));
				write.RawSize = write.Size;
				write.BufferOffset = offset;
				write.SubresourceCount = 0u;
				write.CancelTag = PoolCancelTag;
				Writes.push_back(write);
			}
		}
	}

	// The queue in use order, as one batch: buffers created for each version in that order (an empty replacement publishes
	// without any), one group per version. The batch, or null when nothing was issued.
	SBatch* Issue (CRenderContext& Render)
	{
		if (Dispatcher == nullptr || Queue.empty())
		{
			return nullptr;
		}
		const uint32 maxRead = Dispatcher->GetBackend().GetMaxReadBytes();
		std::vector<SVersion*> queued;
		queued.swap(Queue);
		std::vector<SVersion*> selected;
		std::vector<platform::SIoRead> writes;
		std::vector<uint32> groupEnds;
		for (SVersion* const version : queued)
		{
			if (AwaitsSwap(*version))
			{
				QueueVersion(version);   // its place kept for a later tick
				continue;
			}
			// Its payload is the slot's: a replacement past its swap, or a current version with no replacement pending (G3-5).
			NotePayloadVersion(*version);
			if (version->IsEmpty())
			{
				// Only a replacement is queued empty: it replaces the owner's buffers with none, with no write.
				PublishVersion(version, platform::SNativeFence {}, Render);
				continue;
			}
			if (!version->HasWriteSources())
			{
				// M9b decision 18: the RT stream is sized by the flag, and its only source until M12's file-source writes is its CPU
				// copy; one that is missing or of another size cannot be written (no write ever reads past a copy).
				FailVersion(
					version, nullptr, nullptr,
					FString::Format(
						"its RT stream ({} bytes) has no CPU copy of its size to be written "
						"from ({} bytes resident)",
						version->GetStreamBytes(EGeometryStream::RtVertices), version->RtVertices.size()));
				continue;
			}
			if (!version->Gpu.IsValid())
			{
				SGeometryCreateDesc create;
				create.VertexBytes = version->GetStreamBytes(EGeometryStream::Vertices);
				create.IndexBytes = version->GetStreamBytes(EGeometryStream::Indices);
				create.RtVertexBytes = version->GetStreamBytes(EGeometryStream::RtVertices);
				create.DebugName = version->Name;
				version->Gpu = Ops->Create(create);
				bool bCreated = version->Gpu.IsValid();
				uint32 buffers = 0u;
				for (uint32 stream = 0u; stream < StreamCount && bCreated; ++stream)
				{
					const bool bNeeded = version->GetStreamBytes(static_cast<EGeometryStream>(stream)) != 0u;
					bCreated = !bNeeded || version->Gpu.NativeForIo[stream] != nullptr;
					buffers += bNeeded ? 1u : 0u;
				}
				if (!bCreated)
				{
					const FString why = TakeDeviceFailure();
					FailVersion(
						version, nullptr, nullptr,
						why.IsEmpty()
							? FString("its GPU buffers could not be created")
							: FString::Format("its GPU buffers could not be created: {}", why));
					continue;
				}
				Stats.BuffersCreated += buffers;
			}
			AppendWrites(*version, maxRead, writes);
			groupEnds.push_back(static_cast<uint32>(writes.size()));
			selected.push_back(version);
			// Writing from here on: should a later version of this loop drop it (an empty replacement publishing), it stays
			// for this batch's report (bDropped) rather than being freed under the writes just appended.
			version->State = EVersionState::Writing;
		}
		if (selected.empty())
		{
			return nullptr;
		}
		auto owned = std::make_unique<SBatch>();
		SBatch& batch = *owned;
		batch.Shared = Shared;
		batch.Sequence = ++NextIssue;
		batch.Versions = std::move(selected);
		batch.Statuses.resize(batch.Versions.size());
		batch.Reported.assign(batch.Versions.size(), 0u);
		for (const platform::SIoRead& write : writes)
		{
			batch.WriteSizes.push_back(write.Size);
		}
		Batches.push_back(std::move(owned));
		// A synchronous backend reports inside the call: the batch is in Batches already, and its sink takes the reports.
		batch.Handle = Dispatcher->IssueGpuWrites(writes, groupEnds, assets::ELoadPriority::Normal, batch);
		return &batch;
	}

	// Decision 26: waits until Batch, the one this tick issued, is reported, at most the bound; past it, one line, and the
	// batch is published whenever it reports. The time blocked goes into the wait figures.
	void WaitForReport (SBatch& Batch)
	{
		const double bound = ReportTimeoutOverride > 0.0 ? ReportTimeoutOverride : ReportTimeoutSeconds;
		const auto start = std::chrono::steady_clock::now();
		std::unique_lock lock(Shared->Mutex);
		const bool bReported = Shared->Reported.wait_for(
			lock, std::chrono::duration<double>(bound),
			[&Batch] { return Batch.ReportedCount == Batch.Statuses.size(); });
		lock.unlock();
		const double waitedMs =
			std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
		Stats.WaitMsTotal += waitedMs;
		Stats.WaitMsMax = std::max(Stats.WaitMsMax, waitedMs);
		if (!bReported)
		{
			// What a scripted run's exit code 1 reads, with the texture pool's (decision 26, R9b).
			++Stats.ReportTimeouts;
			log::Error(
				log::Assets,
				"error: GPU geometry writes not reported after {} s: batch {} of {} mesh(es), from now on published when "
				"it reports",
				bound, Batch.Sequence, Batch.Versions.size());
		}
	}

	// ---- BLAS records and the queue (M9b decisions 15, 16, 18) ----

	// Whether Record's bytes are the key's: Given's flag for each of Sections sections (a short list leaves the rest opaque,
	// 1; extra flags are ignored), compared without copying them.
	[[nodiscard]] static bool SameOpacity (
		const SBlasRecord& Record,
		std::span<const uint8> Given,
		size_t Sections) noexcept
	{
		if (Record.OpaqueSections.size() != Sections)
		{
			return false;
		}
		const size_t given = std::min(Given.size(), Sections);
		if (given != 0u && std::memcmp(Record.OpaqueSections.data(), Given.data(), given) != 0)
		{
			return false;
		}
		return std::all_of(
			Record.OpaqueSections.begin() + static_cast<std::ptrdiff_t>(given), Record.OpaqueSections.end(),
			[] (uint8 Flag) { return Flag == 1u; });
	}

	// Whether Record is the one for this key: its mesh, its publication, its signature (what found it) and its bytes.
	[[nodiscard]] static bool IsRecordFor (
		const SBlasRecord& Record,
		uint64 MeshKey,
		uint64 PublishSerial,
		uint64 Signature,
		std::span<const uint8> Given,
		size_t Sections) noexcept
	{
		return Record.MeshKey == MeshKey && Record.PublishSerial == PublishSerial
			&& Record.Entry.OpacitySignature == Signature && SameOpacity(Record, Given, Sections);
	}

	// Whether serving builds Record now: its mesh still holds the version it was keyed by, published with buffers, with an RT
	// stream (the version's flag, M9b decision 18), and a GPU use. Otherwise (the mesh removed, its buffers released by the LRU, a replacement published) it leaves
	// the queue unbuilt, so no build reads released buffers (decision 16's queue lifetimes; a record its last model released
	// left the queue then). A mesh with no GPU use is kept, and a kept version never has a BLAS (decision 6): no GPU scene path
	// gets here (a model holds a use of its mesh while it names a record, and lets the record go before the use), so a record
	// over a kept version is a caller's that dropped the last use first; it is not built, and joins the queue again when asked
	// for once a use is back (EnsureBlas).
	[[nodiscard]] bool IsBuildable (const SBlasRecord& Record) const
	{
		const auto it = Entries.find(Record.MeshKey);
		if (it == Entries.end() || it->second.Uses == 0u)
		{
			return false;
		}
		const SVersion* const current = it->second.Current;
		return current != nullptr && current->IsVisible() && current->PublishSerial == Record.PublishSerial
			&& current->bHasRtStream;
	}

	// Model lets its record go (ReleaseBlas, or a key that changed): the record goes with its last model.
	void UnbindModel (uint64 ModelKey)
	{
		const auto it = BlasByModel.find(ModelKey);
		if (it == BlasByModel.end())
		{
			return;
		}
		SBlasRecord* const record = it->second;
		BlasByModel.erase(it);
		std::erase_if(record->Models, [ModelKey] (assets::HAsset Model) { return KeyOf(Model) == ModelKey; });
		if (record->Models.empty())
		{
			EraseRecord(record);
		}
	}

	// Record goes: its BLAS released at the next tick's start, out of the queue and the lookup, and every model that named it
	// names none (Remove of its mesh: their later ReleaseBlas is a no-op). The others keep their order.
	void EraseRecord (SBlasRecord* Record)
	{
		if (Record->Entry.Gpu.IsValid())
		{
			PendingBlasReleases.push_back(Record->Entry.Gpu);
		}
		for (const assets::HAsset model : Record->Models)
		{
			BlasByModel.erase(KeyOf(model));
		}
		if (const auto bucket = BlasByLookup.find(Record->Lookup); bucket != BlasByLookup.end())
		{
			std::erase(bucket->second, Record);
			if (bucket->second.empty())
			{
				BlasByLookup.erase(bucket);
			}
		}
		if (Record->bQueued)
		{
			std::erase(BlasQueue, Record);
		}
		const auto it = std::find_if(
			Blases.begin(), Blases.end(),
			[Record] (const std::unique_ptr<SBlasRecord>& Owned) { return Owned.get() == Record; });
		if (it != Blases.end())
		{
			Blases.erase(it);
		}
	}

	void EraseBlasesOf (uint64 MeshKey)
	{
		std::vector<SBlasRecord*> doomed;
		for (const std::unique_ptr<SBlasRecord>& record : Blases)
		{
			if (record->MeshKey == MeshKey)
			{
				doomed.push_back(record.get());
			}
		}
		for (SBlasRecord* const record : doomed)
		{
			EraseRecord(record);
		}
	}

	// The one build (decision 16: ServeBlasQueue's): Record's BLAS over its mesh's published version, a new object, recorded
	// on Render's list. Settled either way: a failed build, like a failed write, holds up no idle and is not tried again for
	// its key (its line says the model is drawn but not ray traced: the GPU scene draws a model with published buffers in
	// raster whatever its BLAS, and its TLAS instance names none, an inactive instance, M9b decision 17).
	void BuildRecord (SBlasRecord& Record, CRenderContext& Render)
	{
		const SVersion& version = *Entries.at(Record.MeshKey).Current;
		SBlasBuildDesc desc;
		desc.Geometry = version.Gpu;
		desc.Sections = version.Sections.AsSpan();
		desc.OpaqueSections = Record.OpaqueSections;
		desc.DebugName = Record.DebugName;
		const SBlasGpu built = Ops->BuildBlas(desc, Render);
		Record.bAttempted = true;
		if (!built.IsValid())
		{
			const FString why = TakeDeviceFailure();
			if (!Record.bBuildFailureLogged)
			{
				Record.bBuildFailureLogged = true;
				const FString detail = why.IsEmpty() ? FString() : FString::Format(" ({})", why);
				log::Error(
					log::Assets,
					"error: the BLAS of {} over {} could not be built{}: its model is drawn but not ray traced",
					Record.DebugName, version.Name, detail);
			}
			return;
		}
		Record.Entry.Gpu = built;
		Record.Entry.RequestFrame = Render.FrameNumber;
		Record.Entry.bCompacted = false;
		Record.Entry.bCompactionQueried = true;   // the build writes its compacted size
		++Stats.BlasBuilt;
		Stats.BlasBuiltCooked += version.bTransient ? 0u : 1u;
	}

	// ---- Detach and teardown ----

	// The version leaves its entry and goes (its write reported, or never issued).
	void Forget (SVersion* Version)
	{
		if (SMeshEntry* const entry = FindEntry(Version->Owner))
		{
			if (entry->Current == Version)
			{
				entry->Current = nullptr;
				Uncharge(*entry);
			}
			else if (entry->Replacement == Version)
			{
				entry->Replacement = nullptr;
			}
		}
		DestroyVersion(Version);
	}

	// Each queued version back to Admitted (its owner keeps it; nothing is written).
	void DropQueue ()
	{
		std::vector<SVersion*> queued = Queue;
		for (SVersion* const version : queued)
		{
			Unqueue(version);
		}
	}

	// The detach's half for the BLAS queue (decision 18: idle is the queue too): every queued record goes unbuilt, as with its
	// last model, so the pool is idle once its batches report; nothing builds from here to ReleaseAll. Built and failed records
	// stay for ReleaseAll.
	void DropBlasQueue ()
	{
		const std::deque<SBlasRecord*> queued = std::exchange(BlasQueue, {});
		for (SBlasRecord* const record : queued)
		{
			record->bQueued = false;
			EraseRecord(record);
		}
	}

	// Batches whose every group was reported leave; the versions they wrote are released unpublished (and back to Admitted
	// when their owner keeps them).
	void DropReportedBatches ()
	{
		DrainReports();
		for (auto it = Batches.begin(); it != Batches.end();)
		{
			SBatch& batch = **it;
			if (!batch.bProcessed)
			{
				++it;
				continue;
			}
			for (SVersion* const version : batch.Versions)
			{
				if (version == nullptr)
				{
					continue;
				}
				if (version->bDropped)
				{
					DestroyVersion(version);
					continue;
				}
				ReleaseGpu(*version);
				version->State = EVersionState::Admitted;
				version->QueueSequence = 0u;
				version->bReleaseOnReport = false;
			}
			it = Batches.erase(it);
		}
		DropQueue();   // what a cancel put back
	}

	// A pool destroyed with a batch in flight (a detach that timed out): the batch stays alive for good, so the backend never
	// reports into freed memory; the versions it writes from become the batch's, so their source bytes stay while the backend
	// may read them and go at its last report (SBatch::Orphan; cross-piece review of xf3, finding 1); and the buffers it writes
	// into are abandoned (cross-piece finding G3-1: kept for the process, so a late DirectStorage write never lands in a freed
	// resource or a reused or freed heap range). Each version's buffers are abandoned before the batch takes it: from then on
	// the reporting thread may free it.
	void LeakInFlight ()
	{
		if (Batches.empty())
		{
			return;
		}
		log::Warning(
			log::Assets,
			"the GpuGeometry pool goes with {} GPU batch(es) still in flight: they and their destination buffers are "
			"kept, their source bytes until their last report",
			Batches.size());
		for (std::unique_ptr<SBatch>& batch : Batches)
		{
			std::vector<std::unique_ptr<SVersion>> written;
			for (SVersion* const version : batch->Versions)
			{
				if (version == nullptr)
				{
					continue;
				}
				if (version->Gpu.IsValid() && NvrhiOps != nullptr)
				{
					NvrhiOps->Abandon(version->Gpu);
				}
				const auto it = std::find_if(
					Versions.begin(), Versions.end(),
					[version] (const std::unique_ptr<SVersion>& Owned) { return Owned.get() == version; });
				if (it != Versions.end())
				{
					written.push_back(std::move(*it));
					Versions.erase(it);
				}
			}
			batch->Orphan(std::move(written));
			(void)batch.release();
		}
		Batches.clear();
	}
};


CGpuGeometryPool::CGpuGeometryPool ()
	: Impl(std::make_unique<SImpl>())
{}

CGpuGeometryPool::~CGpuGeometryPool ()
{
	Impl->LeakInFlight();
}

void CGpuGeometryPool::Initialize (rhi::CDevice& Device, rhi::IGpuBackend& Backend)
{
	// The pool's placement allocator is the device's (decision 28), which outlives these ops: it goes at the device's shutdown,
	// after the last deferred releases, so every range ReleaseAll retires returns to it first.
	Impl->NvrhiOps =
		std::make_unique<CNvrhiGeometryDeviceOps>(Device, Backend, Device.CreateHeapAllocator("GpuGeometry"));
	Impl->Ops = Impl->NvrhiOps.get();
}

void CGpuGeometryPool::Initialize (IGeometryDeviceOps& DeviceOps)
{
	Impl->NvrhiOps.reset();
	Impl->Ops = &DeviceOps;
}

void CGpuGeometryPool::Attach (assets::CIoDispatcher& Dispatcher, const assets::SGpuResidencyDesc& Desc)
{
	SImpl& impl = *Impl;
	impl.Dispatcher = &Dispatcher;
	impl.Desc = Desc;
	impl.bRefusingAdmit = false;
	impl.Stats = assets::SGeometryPoolStats {};
	impl.UsedKeys.clear();
	impl.PublishedKeys.clear();
}

void CGpuGeometryPool::Shutdown ()
{
	SImpl& impl = *Impl;
	if (impl.Ops != nullptr)
	{
		(void)DrainForDetach(10.0);
		ReleaseAll();
	}
	impl.LeakInFlight();
	impl.Dispatcher = nullptr;
	impl.Ops = nullptr;
	impl.NvrhiOps.reset();
}

FStringLiteral CGpuGeometryPool::GetName () const
{
	return "GpuGeometry";
}

uint64 CGpuGeometryPool::GetBudgetBytes () const
{
	if (Impl->BudgetOverride != 0u)
	{
		return Impl->BudgetOverride;   // the dev seam's (M9b decision 14)
	}
	// Decision 24: what the one split leaves the textures, 576 MB at the defaults until M13.
	return assets::ComputeGpuPoolBudgets(Impl->Desc).Geometry;
}

uint64 CGpuGeometryPool::GetResidentBytes () const
{
	return Impl->ResidentBytes;
}

void CGpuGeometryPool::TickCpu (const assets::SResidencyContext& /*Context*/)
{
	// Its own bookkeeping: the reports of a batch that outlived its tick. Then the first step of the one pressure sequence (M9b
	// decision 5): while the pool is over budget and keeps buffers at zero uses, the LRU releases them, least recently used
	// first, until it is within its budget. Over budget with nothing kept costs one comparison more, never a sort. The
	// manager's walk over Cached mesh slots follows in Pump step 8 (M8 decision 49).
	SImpl& impl = *Impl;
	if (impl.Ops == nullptr)
	{
		return;
	}
	impl.DrainReports();
	if (impl.KeptBytes != 0u && assets::IsOverBudget(*this))
	{
		(void)impl.ReleaseKept([this] (uint64) { return assets::IsOverBudget(*this); });
	}
}

void CGpuGeometryPool::TickGpu (const assets::SResidencyContext& /*Context*/, CRenderContext& Render)
{
	SImpl& impl = *Impl;
	if (impl.Ops == nullptr)
	{
		return;
	}
	++impl.TickSerial;   // the kept ticks' count (M9b decision 4)
	const uint32 published = impl.PublishedSinceTake;
	impl.PublishReported(Render);
	impl.ReleasePending();
	if (!impl.bRefusingAdmit)
	{
		// Decision 26: in every mode, the batch is waited for and published in the tick that issued it.
		if (SBatch* const batch = impl.Issue(Render); batch != nullptr)
		{
			impl.WaitForReport(*batch);
			impl.PublishReported(Render);
		}
	}
	if (impl.PublishedSinceTake != published)
	{
		Render.FlushBarriers();
	}
}

uint64 CGpuGeometryPool::Trim (uint64 BytesToFree, assets::ETrimReason Reason)
{
	// M9b decision 5: the LRU's walk until BytesToFree are freed or nothing kept is left (Shutdown: every kept version),
	// lowest rank first; the bytes freed. CEngineAccess::TrimPool runs the manager's walk over the pool's Cached mesh slots for
	// the rest. Only kept versions go: a used mesh is never released here.
	SImpl& impl = *Impl;
	if (impl.Ops == nullptr)
	{
		return 0u;
	}
	if (Reason == assets::ETrimReason::Shutdown)
	{
		return impl.ReleaseKept([] (uint64) { return true; });
	}
	return impl.ReleaseKept([BytesToFree] (uint64 Freed) { return Freed < BytesToFree; });
}

bool CGpuGeometryPool::IsIdle () const
{
	// M9b decision 18: no write waits or is in flight, and the BLAS queue holds no record serving would build (one whose mesh's
	// version went, or whose mesh has no GPU use, leaves it unbuilt: no work), records BlasBuildsPerFrame left for a later
	// Update included. A failed build is settled, and a pending compaction is not work. G4-6's count of the models drawn in
	// the latest Update is gone with it: shared records count no models.
	const SImpl& impl = *Impl;
	if (!impl.Queue.empty() || !impl.Batches.empty())
	{
		return false;
	}
	return std::none_of(
		impl.BlasQueue.begin(), impl.BlasQueue.end(),
		[&impl] (const SBlasRecord* Record) { return impl.IsBuildable(*Record); });
}

void CGpuGeometryPool::Admit (assets::HAsset Owner, assets::SIssueOrder Order, const assets::SGeometryStreams& Streams)
{
	SImpl& impl = *Impl;
	if (impl.bRefusingAdmit || impl.Ops == nullptr || !Owner.IsValid())
	{
		// Detaching (M8 decision 16), or no device side: nothing is kept (the streams' blocks stay the caller's).
		return;
	}
	auto owned = std::make_unique<SVersion>();
	SVersion* const version = owned.get();
	version->Owner = Owner;
	version->Vertices = Streams.Vertices;
	version->Indices = Streams.Indices;
	version->RtVertices = Streams.RtVertices;
	version->Sections = Streams.Sections;
	version->BoundsMin = Streams.BoundsMin;
	version->BoundsMax = Streams.BoundsMax;
	version->bTransient = Streams.bTransient;
	version->bHasRtStream = Streams.bHasRtStream;
	version->Order = Order;
	const assets::CSlotTable* const table = assets::CSlotTable::GetCurrent();
	const FStringView slotName = table != nullptr ? table->GetDebugName(Owner) : FStringView();
	if (!Streams.DebugName.IsEmpty())
	{
		version->Name = FString(Streams.DebugName);
	}
	else if (!slotName.IsEmpty())
	{
		version->Name = FString(slotName);
	}
	else
	{
		const uint64 id = table != nullptr && table->IsLive(Owner) ? table->GetId64(Owner).Value : KeyOf(Owner);
		version->Name = FString::Format("mesh {:016x}", id);
	}
	impl.Versions.push_back(std::move(owned));

	auto [it, bNew] = impl.Entries.try_emplace(KeyOf(Owner));
	SMeshEntry& entry = it->second;
	entry.Owner = Owner;
	if (bNew || entry.Current == nullptr)
	{
		entry.Current = version;
		entry.bTransient = Streams.bTransient;
		entry.bCopyLost = false;
		if (entry.Uses > 0u)
		{
			impl.QueueNewest(entry);
		}
		return;
	}
	// Decision 33: a replacement, whatever the state of the owner's version (published, on its way, or failed). That version
	// stays the owner's until the replacement publishes, so a reload's shadow unloaded unswapped (CancelReplacement) leaves the
	// owner the version its payload describes. A replacement still pending is superseded: the newer one wins. It is written
	// once its payload took the slot (AwaitsSwap), so it publishes under the ContentVersion its bytes are. A superseded one was
	// the copy of the payload the owner holds now (its shadow swapped in): if this one is cancelled unswapped, the owner's uses
	// draw the version before it (IsCopyCurrent).
	// The current version's payload is the slot's until this replacement's swaps in (or was, until a pending replacement's
	// did, which recorded it then): its ContentVersion now is the one its bytes publish under, whenever they are written
	// (G3-5: should this replacement's write fail, the current version is written again after the swap).
	SImpl::NotePayloadVersion(*entry.Current);
	version->bSupersedes = entry.Replacement != nullptr;
	impl.DropVersion(entry.Replacement);
	entry.Replacement = version;
	version->bAwaitsSwap = table != nullptr && table->IsLive(Owner);
	version->AdmittedContentVersion = version->bAwaitsSwap ? table->GetContentVersion(Owner) : 0u;
	if (entry.Current->State == EVersionState::Queued)
	{
		impl.Unqueue(entry.Current);   // the newest version is the one written
	}
	if (entry.Uses == 0u)
	{
		// M9b decision 8: a kept version is stale once a replacement is admitted (a reload): released now (its charge drops, its
		// buffers go at the next tick), or, still being written, once its batch reports, never published. The replacement
		// stays Admitted, unwritten, until a use asks for it: no write is issued for an unused mesh.
		SVersion& current = *entry.Current;
		if (current.State == EVersionState::Published)
		{
			impl.ReleaseGpu(current);
			current.State = EVersionState::Admitted;
			current.QueueSequence = 0u;
			impl.Uncharge(entry);
		}
		else if (current.State == EVersionState::Writing || current.State == EVersionState::Written)
		{
			current.bReleaseOnReport = true;
		}
	}
	if (entry.Uses > 0u)
	{
		impl.QueueNewest(entry);
	}
}

void CGpuGeometryPool::Remove (assets::HAsset Owner)
{
	SImpl& impl = *Impl;
	const auto it = Owner.IsValid() ? impl.Entries.find(KeyOf(Owner)) : impl.Entries.end();
	if (it == impl.Entries.end())
	{
		return;
	}
	impl.EraseBlasesOf(it->first);
	SMeshEntry entry = it->second;
	impl.Entries.erase(it);
	// The charge drops now (M8 decision 49's synchronous drop), the slot's GpuGeometry column with it; the buffers go at the
	// next tick, or once a write in flight reported.
	impl.Uncharge(entry);
	impl.DropVersion(entry.Replacement);
	impl.DropVersion(entry.Current);
}

void CGpuGeometryPool::CancelReplacement (assets::HAsset Owner)
{
	SImpl& impl = *Impl;
	SMeshEntry* const entry = impl.FindEntry(Owner);
	if (entry == nullptr || entry->Replacement == nullptr)
	{
		return;
	}
	SVersion* const replacement = entry->Replacement;
	entry->Replacement = nullptr;
	entry->bCopyLost = entry->bCopyLost || replacement->bSupersedes;   // the pending copy it dropped is gone with it
	impl.DropVersion(replacement);
	if (entry->Uses > 0u)
	{
		impl.QueueNewest(*entry);   // the current version, when the replacement stood in for its write
	}
}

bool CGpuGeometryPool::IsCopyCurrent (assets::HAsset Owner) const
{
	// A replacement on its way is the owner's newest payload's (a shadow freed unswapped cancels its own); without one, the
	// owner's version is current (drawn, or written at its next use) unless its copy was lost. A write whose failure its
	// batch reported and the pool has not taken in yet (that happens in the next TickCpu or TickGpu) is lost already. An
	// owner the pool holds nothing for has no copy to retry.
	const SImpl& impl = *Impl;
	const SMeshEntry* const entry = impl.FindEntry(Owner);
	if (entry == nullptr)
	{
		return true;
	}
	if (entry->Replacement != nullptr)
	{
		return !impl.HasUntakenFailure(entry->Replacement);
	}
	return !entry->bCopyLost && !impl.HasUntakenFailure(entry->Current);
}

assets::SGeometryPoolSlotState CGpuGeometryPool::GetSlotState (assets::HAsset Owner) const
{
	assets::SGeometryPoolSlotState state;
	const SMeshEntry* const entry = Impl->FindEntry(Owner);
	if (entry == nullptr)
	{
		return state;
	}
	state.bAdmitted = true;
	state.Uses = entry->Uses;
	for (const SVersion* version : { entry->Current, entry->Replacement })
	{
		if (version != nullptr)
		{
			state.bQueued = state.bQueued || version->State == EVersionState::Queued
				|| version->State == EVersionState::Writing || version->State == EVersionState::Written;
		}
	}
	state.bFailed = entry->Current != nullptr && entry->Current->State == EVersionState::Failed;
	if (entry->Current != nullptr && entry->Current->IsVisible())
	{
		state.bPublished = true;
		state.PublishedContentVersion = entry->Current->Buffers.ContentVersion;
		state.Bytes = entry->Charge;
		state.IndexSrv = entry->Current->Gpu.IndexSrv;
		state.RtVertexSrv = entry->Current->Gpu.RtVertexSrv;
	}
	if (SImpl::IsKept(*entry))
	{
		state.bKept = true;   // M9b decision 8: published at zero uses, until the LRU, a use, a replacement or Remove
		state.KeptTick = entry->KeptTick;
	}
	return state;
}

assets::SGeometryPoolStats CGpuGeometryPool::GetStats () const
{
	const SImpl& impl = *Impl;
	assets::SGeometryPoolStats stats = impl.Stats;
	stats.ResidentCount = 0u;
	stats.ResidentBytes = 0u;
	stats.PendingCount = 0u;
	[[maybe_unused]] uint64 keptBytes = 0u;
	for (const auto& [key, entry] : impl.Entries)
	{
		if (entry.Current != nullptr && entry.Current->IsVisible())
		{
			++stats.ResidentCount;
			stats.ResidentBytes += entry.Charge;
		}
		keptBytes += SImpl::IsKept(entry) ? entry.Charge : 0u;
		bool bPending = false;
		for (const SVersion* version : { entry.Current, entry.Replacement })
		{
			bPending = bPending
				|| (version != nullptr
					&& (version->State == EVersionState::Queued || version->State == EVersionState::Writing
						|| version->State == EVersionState::Written));
		}
		stats.PendingCount += bPending ? 1u : 0u;
	}
	stats.BlasBytes = 0u;
	for (const std::unique_ptr<SBlasRecord>& record : impl.Blases)
	{
		stats.BlasBytes += record->Entry.Gpu.IsValid() ? record->Entry.Gpu.Bytes : 0u;
	}
	// M9b decision 34's figures now: the kept entries' charges (kept up to date as they move, checked against the walk above),
	// and the BLAS queue's records serving would build (IsIdle's), those BlasBuildsPerFrame left for a later Update among
	// them. LruReleases and BlasDeferred (ServeBlasQueue's: the successful builds of records that waited at least one Update;
	// a failed build counts in neither BlasBuilt nor BlasDeferred) are counted in Stats.
	frt_assert(keptBytes == impl.KeptBytes);
	stats.KeptBytes = impl.KeptBytes;
	stats.BlasQueued = static_cast<uint32>(std::count_if(
		impl.BlasQueue.begin(), impl.BlasQueue.end(),
		[&impl] (const SBlasRecord* Record) { return impl.IsBuildable(*Record); }));
	// The placement figures are the device's allocator's (a range counts until its release fence passed); a fake device side
	// places nothing.
	stats.Heaps = 0u;
	stats.PlacedBytes = 0u;
	if (impl.NvrhiOps != nullptr)
	{
		const rhi::SGpuHeapAllocatorStats placed = impl.NvrhiOps->GetAllocator().GetStats();
		stats.Heaps = placed.Heaps;
		stats.PlacedBytes = placed.UsedBytes;
	}
	return stats;
}

void CGpuGeometryPool::AddGpuUse (assets::HAsset Mesh)
{
	SImpl& impl = *Impl;
	SMeshEntry* const entry = impl.FindEntry(Mesh);
	if (entry == nullptr)
	{
		return;   // decision 25: an unknown owner, or one under another generation
	}
	if (++entry->Uses > 1u)
	{
		return;
	}
	// M9b decision 4: a kept version is re-used as it is (it leaves the kept set now, and is kept again, with a new kept tick,
	// only when its last use goes again): QueueNewest queues only an Admitted version, so it writes nothing, and the stats'
	// published and uploaded and the cooked uploads stay.
	entry->KeptTick = 0u;
	impl.SyncKept(*entry);
	if (impl.UsedKeys.insert(KeyOf(Mesh)).second)
	{
		++impl.Stats.Used;
		++(entry->bTransient ? impl.Stats.UsedTransient : impl.Stats.UsedCooked);
	}
	impl.QueueNewest(*entry);
}

void CGpuGeometryPool::RemoveGpuUse (assets::HAsset Mesh)
{
	SImpl& impl = *Impl;
	SMeshEntry* const entry = impl.FindEntry(Mesh);
	if (entry == nullptr || entry->Uses == 0u || --entry->Uses > 0u)
	{
		return;
	}
	// M9b decision 4: the last use went (the GPU scene's 600-Update rule, or budget pressure's 1 Update): nothing is released.
	// A published version stays published and charged, kept, its kept tick this call's TickSerial (a count, never a time); a
	// version being written publishes as usual and is kept from then on with the same tick, so report timing never moves the
	// LRU's order; a queued one is unqueued (nothing was written, so nothing is kept). Kept buffers go only by the LRU under
	// budget pressure (decision 5), Remove, a replacement's Admit (decision 8) and the detach.
	entry->KeptTick = impl.TickSerial;
	for (SVersion* const version : { entry->Replacement, entry->Current })
	{
		if (version != nullptr && version->State == EVersionState::Queued)
		{
			impl.Unqueue(version);
		}
	}
	impl.SyncKept(*entry);
}

const SGeometryBuffers* CGpuGeometryPool::GetBuffers (assets::HAsset Mesh) const
{
	const SMeshEntry* const entry = Impl->FindEntry(Mesh);
	return entry != nullptr && entry->Current != nullptr && entry->Current->IsVisible()
		? &entry->Current->Buffers
		: nullptr;
}

const SBlasEntry* CGpuGeometryPool::EnsureBlas (
	assets::HAsset Model,
	const SBlasInputs& Inputs,
	CRenderContext& /*Render*/)
{
	// M9b decisions 15 and 16: finds or queues, never builds. The key is the mesh, its published version (PublishSerial) and
	// the opaque bytes per section of that version; the signature finds the record and the bytes confirm it. The model names
	// that record from now on (shared with every model that asks for the same key); the record it named before, of another
	// key, goes at once with its last model. A new record joins the queue's tail unbuilt, and ServeBlasQueue builds it.
	SImpl& impl = *Impl;
	if (impl.Ops == nullptr || !Model.IsValid())
	{
		return nullptr;
	}
	const uint64 modelKey = KeyOf(Model);
	SMeshEntry* const mesh = impl.FindEntry(Inputs.Mesh);
	if (mesh == nullptr || mesh->Current == nullptr || !mesh->Current->IsVisible() || !mesh->Current->bHasRtStream)
	{
		// No published buffers (not yet, empty, failed, released or unknown), or no RT stream (the version's flag, M9b decision
		// 18): no record for these inputs, so the model's record (of other inputs) goes.
		impl.UnbindModel(modelKey);
		return nullptr;
	}
	const SVersion& version = *mesh->Current;
	const size_t sections = version.Sections.size();
	frt_assert(Inputs.OpaqueSections.size() == sections);
	const uint64 meshKey = KeyOf(Inputs.Mesh);
	const auto named = impl.BlasByModel.find(modelKey);
	SBlasRecord* record = named != impl.BlasByModel.end() ? named->second : nullptr;
	if (record == nullptr
		|| !SImpl::IsRecordFor(
			*record, meshKey, version.PublishSerial, Inputs.OpacitySignature, Inputs.OpaqueSections, sections))
	{
		impl.UnbindModel(modelKey);
		const uint64 lookup = BlasLookup(meshKey, version.PublishSerial, Inputs.OpacitySignature);
		record = nullptr;
		if (const auto bucket = impl.BlasByLookup.find(lookup); bucket != impl.BlasByLookup.end())
		{
			for (SBlasRecord* const candidate : bucket->second)
			{
				if (SImpl::IsRecordFor(
					*candidate, meshKey, version.PublishSerial, Inputs.OpacitySignature, Inputs.OpaqueSections,
					sections))
				{
					record = candidate;
					break;
				}
			}
		}
		if (record == nullptr)
		{
			record = impl.Blases.emplace_back(std::make_unique<SBlasRecord>()).get();
			record->MeshKey = meshKey;
			record->PublishSerial = version.PublishSerial;
			record->Lookup = lookup;
			record->Entry.Mesh = Inputs.Mesh;
			record->Entry.MeshContentVersion = version.Buffers.ContentVersion;
			record->Entry.OpacitySignature = Inputs.OpacitySignature;
			// One flag per section of the published version; a short list leaves the rest opaque.
			record->OpaqueSections.assign(sections, uint8 { 1u });
			std::copy_n(
				Inputs.OpaqueSections.begin(), std::min(Inputs.OpaqueSections.size(), sections),
				record->OpaqueSections.begin());
			record->DebugName = FString(!Inputs.DebugName.IsEmpty() ? Inputs.DebugName : FStringView(version.Name));
			impl.BlasByLookup[lookup].push_back(record);
		}
		record->Models.push_back(Model);
		impl.BlasByModel[modelKey] = record;
	}
	// A record neither built, failed nor queued goes to the queue's tail: a new one, or one serving dropped unbuilt while its
	// mesh had no GPU use (IsBuildable) and asked for again. Serving drops a record for no other reason a key still asked for
	// names: the others change the key (a new PublishSerial) or leave no published buffers (no record, above).
	if (!record->bQueued && !record->bAttempted)
	{
		record->bQueued = true;
		record->QueuedAtServe = impl.ServeSerial;
		impl.BlasQueue.push_back(record);
	}
	return record->Entry.Gpu.IsValid() ? &record->Entry : nullptr;
}

void CGpuGeometryPool::ReleaseBlas (assets::HAsset Model)
{
	// The model names no record from now on; the record goes with its last model (M9b decision 15), queued or built.
	if (Model.IsValid())
	{
		Impl->UnbindModel(KeyOf(Model));
	}
}

void CGpuGeometryPool::ServeBlasQueue (CRenderContext& Render)
{
	// M9b decision 16: the one build site, from the queue's head in order, while this call's builds are under N, [Assets]
	// BlasBuildsPerFrame as Attach gave it (0: unlimited). The count is this call's own: no tick serial, so a scene Update with
	// no residency tick still serves, and what is left goes first at the next call, in order. Each record is checked first:
	// one whose mesh's published version is not the one it was keyed by any more, or whose mesh has no GPU use, leaves the
	// queue unbuilt and counts nothing; every build tried counts, a failed one too. Compactions are no builds. A build by a
	// later call than the first after its record joined the queue waited: it is deferred (decision 34's count).
	SImpl& impl = *Impl;
	if (impl.Ops == nullptr)
	{
		return;
	}
	const uint64 serve = ++impl.ServeSerial;
	const uint32 most = impl.Desc.BlasBuildsPerFrame;
	uint32 builds = 0u;
	while (!impl.BlasQueue.empty() && (most == 0u || builds < most))
	{
		SBlasRecord* const record = impl.BlasQueue.front();
		impl.BlasQueue.pop_front();
		record->bQueued = false;
		if (!impl.IsBuildable(*record))
		{
			continue;
		}
		impl.BuildRecord(*record, Render);
		++builds;
		if (record->Entry.Gpu.IsValid() && record->QueuedAtServe + 1u < serve)
		{
			++impl.Stats.BlasDeferred;
		}
	}
}

const SBlasEntry* CGpuGeometryPool::FindBlas (assets::HAsset Model) const
{
	const SImpl& impl = *Impl;
	const auto it = Model.IsValid() ? impl.BlasByModel.find(KeyOf(Model)) : impl.BlasByModel.end();
	return it != impl.BlasByModel.end() && it->second->Entry.Gpu.IsValid() ? &it->second->Entry : nullptr;
}

uint32 CGpuGeometryPool::CountCompactedBlases () const
{
	const SImpl& impl = *Impl;
	return static_cast<uint32>(std::count_if(
		impl.Blases.begin(), impl.Blases.end(), [] (const std::unique_ptr<SBlasRecord>& Record)
	{
		return Record->Entry.Gpu.IsValid() && Record->Entry.bCompacted;
	}));
}

void CGpuGeometryPool::UpdateCompaction (CRenderContext& Render)
{
	SImpl& impl = *Impl;
	if (impl.Ops == nullptr)
	{
		return;
	}
	// Once per record (M9b decision 15), in the order the records were made, at its build's frame + MaxFramesInFlight + 1.
	for (const std::unique_ptr<SBlasRecord>& owned : impl.Blases)
	{
		SBlasEntry& entry = owned->Entry;
		// The size the build wrote is read back once the frame that recorded it is done: MaxFramesInFlight frames past it.
		if (entry.bCompacted || !entry.bCompactionQueried || !entry.Gpu.IsValid()
			|| Render.FrameNumber < entry.RequestFrame + rhi::MaxFramesInFlight + 1u)
		{
			continue;
		}
		const uint64 compactedBytes = impl.Ops->RequestCompaction(entry.Gpu);
		entry.bCompactionQueried = false;
		entry.bCompacted = true;
		// Against the size allocated, as before M9a: a structure that would not shrink stays.
		if (compactedBytes == 0u || compactedBytes >= entry.Gpu.Bytes)
		{
			continue;
		}
		const SBlasGpu compacted = impl.Ops->Compact(entry.Gpu, compactedBytes, Render);
		if (compacted.IsValid())
		{
			entry.Gpu = compacted;   // the ops released the source
			++impl.Stats.Compacted;
		}
	}
}

uint32 CGpuGeometryPool::TakePublishedCount ()
{
	return std::exchange(Impl->PublishedSinceTake, 0u);
}

bool CGpuGeometryPool::DrainForDetach (double TimeoutSeconds)
{
	SImpl& impl = *Impl;
	impl.bRefusingAdmit = true;
	if (impl.Ops == nullptr)
	{
		return impl.Batches.empty();
	}
	impl.DropQueue();
	impl.DropBlasQueue();
	const auto deadline = std::chrono::steady_clock::now()
		+ std::chrono::duration_cast<std::chrono::steady_clock::duration>(
			std::chrono::duration<double>(std::max(TimeoutSeconds, 0.0)));
	for (;;)
	{
		impl.DropReportedBatches();
		if (impl.Batches.empty())
		{
			break;
		}
		std::unique_lock lock(impl.Shared->Mutex);
		const bool bAny = impl.Shared->Reported.wait_until(lock, deadline, [&impl]
		{
			return std::any_of(impl.Batches.begin(), impl.Batches.end(), [] (const std::unique_ptr<SBatch>& Batch)
			{
				return !Batch->bProcessed && Batch->ReportedCount == Batch->Statuses.size();
			});
		});
		if (!bAny)
		{
			break;
		}
	}
	if (!impl.Batches.empty())
	{
		log::Warning(
			log::Assets, "the GpuGeometry pool's detach waited {} s: {} GPU batch(es) still in flight", TimeoutSeconds,
			impl.Batches.size());
	}
	return impl.Batches.empty();
}

void CGpuGeometryPool::ReleaseAll ()
{
	SImpl& impl = *Impl;
	if (impl.Ops == nullptr)
	{
		return;
	}
	// Batches reported since the drain leave first, their versions unpublished. Every version but those a batch still in
	// flight writes goes now; those stay for their batch (a detach that timed out), each marked dropped, so its late report
	// only releases it: it never publishes, fails or re-queues against an entry that is gone, nor touches an entry admitted
	// later under the same owner.
	impl.DropReportedBatches();
	std::unordered_set<const SVersion*> inFlight;
	for (const std::unique_ptr<SBatch>& batch : impl.Batches)
	{
		for (SVersion* const version : batch->Versions)
		{
			if (version != nullptr)
			{
				version->bDropped = true;
				inFlight.insert(version);
			}
		}
	}
	std::vector<SVersion*> versions;
	for (const std::unique_ptr<SVersion>& version : impl.Versions)
	{
		if (!inFlight.contains(version.get()))
		{
			versions.push_back(version.get());
		}
	}
	impl.Queue.clear();
	// The charges first, while each entry's versions still exist: Uncharge's SyncKept reads a zero-use entry's current
	// version (IsKept), which DestroyVersion frees.
	for (auto& [key, entry] : impl.Entries)
	{
		impl.Uncharge(entry);   // the slots' GpuGeometry columns too (G4-7)
	}
	for (SVersion* const version : versions)
	{
		impl.DestroyVersion(version);
	}
	impl.Entries.clear();
	impl.ResidentBytes = 0u;
	impl.KeptBytes = 0u;   // kept versions went with the rest (M9b decision 8): the exit's "0 leaked" holds
	for (const std::unique_ptr<SBlasRecord>& record : impl.Blases)
	{
		if (record->Entry.Gpu.IsValid())
		{
			impl.PendingBlasReleases.push_back(record->Entry.Gpu);
		}
	}
	impl.Blases.clear();
	impl.BlasByLookup.clear();
	impl.BlasByModel.clear();
	impl.BlasQueue.clear();
	impl.ReleasePending();
}

#if FRT_WITH_DEV_TOOLS
// Decision 47's readback of the published version's stream, its logical bytes only, through an nvrhi readback buffer
// (CNvrhiGeometryDeviceOps::ReadBack); a fake device side reads back nothing. Between frames only, once the frame whose list
// carried the publication's Common -> final transitions has run: the readback's own list starts from the buffer's tracked
// state, which is ahead of the GPU's from the publishing tick until that list runs (called in between, its barrier names the
// wrong before-state, a debug-layer error, and so does the frame list's transition after it). Nothing the pool or the device
// sees tells that point from the inside of a frame (CDevice's submission fence value stays the publishing frame's from its
// BeginFrame until the next one, before and after its list runs), so the caller keeps the rule, as the texture pool's
// ReadBackTight's caller does.
bool CGpuGeometryPool::ReadBack (assets::HAsset Mesh, EGeometryStream Stream, std::vector<uint8>& Out)
{
	Out.clear();
	SImpl& impl = *Impl;
	const SMeshEntry* const entry = impl.FindEntry(Mesh);
	if (entry == nullptr || entry->Current == nullptr || !entry->Current->IsVisible() || impl.NvrhiOps == nullptr)
	{
		return false;
	}
	return impl.NvrhiOps->ReadBack(entry->Current->Gpu, Stream, entry->Current->GetStreamBytes(Stream), Out);
}

void CGpuGeometryPool::SetReportTimeoutForTest (double Seconds)
{
	Impl->ReportTimeoutOverride = std::max(Seconds, 0.0);
}

void CGpuGeometryPool::SetBudgetBytesForTest (uint64 Bytes)
{
	Impl->BudgetOverride = Bytes;
}
#endif
}
