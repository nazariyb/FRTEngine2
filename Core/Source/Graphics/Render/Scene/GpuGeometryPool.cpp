#include "Graphics/Render/Scene/GpuGeometryPool.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "Asserts.h"
#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Graphics/Render/RenderContext.h"
#include "Graphics/Render/RHI/GpuHeapAllocator.h"
#include "Graphics/Render/RHI/RHIConstants.h"
#include "Log/Log.h"
#include "Platform/IoBackend.h"


/**
 * The GpuGeometry pool (GpuGeometryPool.h; AssetManager-Design §8.5-§8.7, §8.9, §9.1; M9a decisions 22-28, 30, 33, 44; piece
 * R9a).
 *
 * Its state, behind Impl: one version per admitted mesh payload (its CPU streams and section table as TAssetSpan copies, its
 * GPU side once created, its state Admitted -> Queued -> Writing -> Written -> Published, or Failed), one entry per owner slot
 * keyed by the owner's HAsset, generation included (its Current version and a reload's Replacement, its GPU use count, the
 * GpuGeometry charge of its published version and how many BLASes were built from it), the write queue (the versions that
 * wait for their write, in use order), the batches in flight in issue order, each its own completion sink, and the BLAS
 * records keyed by their model's HAsset, kept in use order (the order they were first built).
 *
 * Residency follows GPU uses (decision 25): Admit keeps a version's CPU streams and creates nothing; the first GPU use of a
 * mesh queues its newest version (the replacement when one is pending, else the current one; an empty mesh never), a use
 * count reaching zero releases its buffers (they are written again from the same CPU blocks at its next use), and Remove
 * releases everything the owner has, its BLASes included, whatever its uses.
 *
 * The GPU tick (TickGpu, after the GpuTextures pool's, inside CGpuScene::Update):
 *  1. the batches reported since the last tick (a batch only outlives its tick past decision 26's bound): each written
 *     version publishes as in 4, a failed or refused group fails its mesh alone, a group the barrier's CancelAll cancelled
 *     goes back into the queue at its place with its buffers kept (unless a replacement admitted since is its owner's
 *     newest version, which alone is ever queued: then its buffers go), and a version its owner let go is released;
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
 *     external wait on the batch's fence and the transitions), the slot's ContentVersion and TAssetSpan copies of the
 *     version's sections and streams recorded for GetBuffers (decision 33), the charge set (each buffer's size rounded up to
 *     GpuBufferPlacementAlignment, decision 23); a replacement becomes the owner's current version and the old one's buffers
 *     are released. The barriers Publish records are flushed at the tick's end.
 *
 * A failed or refused group, or buffers that cannot be created, fail that mesh alone: one LOAD001 line (LOAD003 in Release)
 * naming the mesh and the model that uses it (its referrer chain), its buffers released; its uses draw nothing until a
 * replacement publishes. A failed replacement leaves the published version as it was ("the mesh loaded before stays").
 *
 * The BLAS code (decision 30) is the GPU scene's of before M9a, moved here: EnsureBlas builds a model's BLAS from its mesh's
 * published version (one geometry per section, opaque unless the model's material is not), unlimited per frame, a new
 * object per build with the old one released; it builds again when the mesh, the published version (its ContentVersion,
 * or the publication itself, which also tells two publications apart where no slot table is current and every version
 * records 0) or the opacity signature changes. A build that failed (one line, its model not ray traced) is not tried again
 * until one of those changes. UpdateCompaction walks the records in use order and compacts each at its build's frame +
 * MaxFramesInFlight + 1, as before. BLAS bytes are measured (GetStats().BlasBytes), never charged.
 *
 * Idle: nothing queued, no batch in flight, and every published mesh with an RT stream has at least as many BLASes built from
 * it as it has GPU uses (one use per mesh per model entry, one BLAS per model: no drawn model lacks its BLAS; a build that
 * failed counts, settled as a failed write is); a pending compaction is not work (decision 26).
 *
 * Detach (M8 decision 16's order): DrainForDetach drops the queue, waits for the batches in flight and refuses Admit until
 * the next Attach; ReleaseAll releases every buffer set and BLAS. A version a batch still writes after a drain that timed out
 * is released when that batch reports, never published; a pool destroyed with a batch in flight keeps the batch and its
 * source blocks for good (LeakInFlight), so the backend never reads freed memory or reports into a freed sink.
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

// Decision 23: a buffer's GpuGeometry charge, its size rounded up to the placement alignment (0 for no buffer).
[[nodiscard]] constexpr uint64 PlacedSize (uint64 Bytes) noexcept
{
	return (Bytes + rhi::GpuBufferPlacementAlignment - 1u) / rhi::GpuBufferPlacementAlignment * rhi::GpuBufferPlacementAlignment;
}

enum class EVersionState : uint8
{
	Admitted,    // CPU streams kept, no buffers (unused, released, or waiting behind a pending replacement)
	Queued,      // in the write queue
	Writing,     // its writes issued, not yet reported
	Written,     // its batch reported it written: published in the same tick, in use order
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
	FString Name;
	assets::SIssueOrder Order;
	uint64 QueueSequence = 0u;       // its place in the write queue (kept across a barrier cancel)
	SGeometryGpu Gpu;
	EVersionState State = EVersionState::Admitted;
	bool bDropped = false;           // its owner let it go while a batch writes it: released when the batch reports
	bool bReleaseOnReport = false;   // its uses went to zero while a batch writes it: its buffers go when the batch reports
	bool bAwaitsSwap = false;        // a replacement: not written while its owner's ContentVersion is AdmittedContentVersion
	uint32 AdmittedContentVersion = 0u;
	uint64 PublishSerial = 0u;       // which publication it is (the BLAS's staleness check)
	SGeometryBuffers Buffers;        // what GetBuffers answers once published

	[[nodiscard]] bool IsEmpty () const noexcept { return Vertices.empty() || Indices.empty(); }

	[[nodiscard]] uint64 GetStreamBytes (EGeometryStream Stream) const noexcept
	{
		switch (Stream)
		{
			case EGeometryStream::Vertices: return static_cast<uint64>(Vertices.size()) * sizeof(SVertex);
			case EGeometryStream::Indices: return static_cast<uint64>(Indices.size()) * sizeof(uint32);
			case EGeometryStream::RtVertices: return static_cast<uint64>(RtVertices.size());
		}
		return 0u;
	}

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

	[[nodiscard]] uint64 GetTotalBytes () const noexcept
	{
		return GetStreamBytes(EGeometryStream::Vertices) + GetStreamBytes(EGeometryStream::Indices) + GetStreamBytes(EGeometryStream::RtVertices);
	}

	// Decision 23: the GpuGeometry charge while published.
	[[nodiscard]] uint64 GetCharge () const noexcept
	{
		return PlacedSize(GetStreamBytes(EGeometryStream::Vertices)) + PlacedSize(GetStreamBytes(EGeometryStream::Indices))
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
	std::vector<SVersion*> Versions;             // null once a version left the batch (failed, re-queued, destroyed)
	std::vector<uint32> WriteSizes;              // per write, for the refusal line
	// Under Shared->Mutex (the I/O thread writes them).
	std::vector<platform::SIoGroupStatus> Statuses;
	std::vector<uint8> Reported;
	uint32 ReportedCount = 0u;
	// The main thread's.
	bool bProcessed = false;

	void OnGroupsComplete (platform::HIoBatch /*Batch*/, std::span<const platform::SIoGroupStatus> Groups) override
	{
		// Only posts. The lock is held while it notifies, so the pool, which frees this batch only after it saw every group
		// under the same lock, never frees it under this call.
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
		Shared->Reported.notify_all();
	}

	[[nodiscard]] bool IsReported () const
	{
		const std::lock_guard lock(Shared->Mutex);
		return ReportedCount == Statuses.size();
	}
};

struct SMeshEntry
{
	SVersion* Current = nullptr;
	SVersion* Replacement = nullptr;
	uint32 Uses = 0u;
	uint64 Charge = 0u;     // the published version's GpuGeometry charge
	uint32 BlasRefs = 0u;   // built BLASes whose mesh this is (IsIdle)
	bool bTransient = false;
};

// One model's BLAS: what EnsureBlas answers, and what it was built from. After a failed build Entry.Gpu is invalid while
// Entry's mesh, ContentVersion and opacity signature, MeshKey and PublishSerial are still that build's inputs.
struct SBlasRecord
{
	assets::HAsset Model;
	SBlasEntry Entry;
	uint64 MeshKey = 0u;
	uint64 PublishSerial = 0u;
	bool bAttempted = false;   // built, or failed, for those inputs: not built again until one of them changes
	bool bCounted = false;     // counted in its mesh's BlasRefs (IsIdle): a failed build is settled too
	bool bBuildFailureLogged = false;
};
}


struct CGpuGeometryPool::SImpl
{
	IGeometryDeviceOps* Ops = nullptr;
	assets::CIoDispatcher* Dispatcher = nullptr;
	assets::SGpuResidencyDesc Desc;
	bool bRefusingAdmit = false;
	double ReportTimeoutOverride = 0.0;   // the test seam's bound (0: decision 26's)

	std::shared_ptr<SShared> Shared = std::make_shared<SShared>();
	std::vector<std::unique_ptr<SVersion>> Versions;
	std::unordered_map<uint64, SMeshEntry> Entries;
	std::vector<SVersion*> Queue;                       // by QueueSequence: the use order
	std::deque<std::unique_ptr<SBatch>> Batches;        // in issue order
	std::vector<SGeometryGpu> PendingReleases;
	std::vector<SBlasGpu> PendingBlasReleases;
	std::vector<std::unique_ptr<SBlasRecord>> Blases;   // in use order
	std::unordered_map<uint64, SBlasRecord*> BlasByModel;

	uint64 ResidentBytes = 0u;   // the published versions' charges (GetResidentBytes)
	uint32 PublishedSinceTake = 0u;
	uint64 NextQueue = 0u;
	uint64 NextIssue = 0u;
	uint64 NextPublish = 0u;

	assets::SGeometryPoolStats Stats;
	std::unordered_set<uint64> UsedKeys;
	std::unordered_set<uint64> PublishedKeys;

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
		Version.bAwaitsSwap = table != nullptr && table->IsLive(Version.Owner) && table->GetContentVersion(Version.Owner) == Version.AdmittedContentVersion;
		return Version.bAwaitsSwap;
	}

	// The version goes: its buffers released, its CPU streams' references dropped. It must be in no queue or live batch.
	void DestroyVersion (SVersion* Version)
	{
		ReleaseGpu(*Version);
		const auto it = std::find_if(Versions.begin(), Versions.end(), [Version] (const std::unique_ptr<SVersion>& Owned) { return Owned.get() == Version; });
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
		const auto at = std::upper_bound(Queue.begin(), Queue.end(), Version, [] (const SVersion* A, const SVersion* B)
		{
			return A->QueueSequence < B->QueueSequence;
		});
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
		if (newest == nullptr || newest->State != EVersionState::Admitted || (newest == Entry.Current && newest->IsEmpty()))
		{
			if (newest != nullptr && (newest->State == EVersionState::Writing || newest->State == EVersionState::Written))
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
			case EVersionState::Written:
				Version->bDropped = true;
				break;
			case EVersionState::Admitted:
			case EVersionState::Published:
			case EVersionState::Failed:
				DestroyVersion(Version);
				break;
		}
	}

	void Uncharge (SMeshEntry& Entry)
	{
		ResidentBytes -= std::min(ResidentBytes, Entry.Charge);
		Entry.Charge = 0u;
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
			const FString model = !name.IsEmpty() ? FString(name) : FString::Format("model {:016x}", table->GetId64(user).Value);
			const assets::SSlotRequester first = table->GetFirstRequester(user);
			return first.IsSet() ? FString::Format(" (the mesh of {}, first requested at {}:{})", model, first.File, first.Line)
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
				detail += FString::Format(" (a {}-byte buffer write; the {} backend takes at most {} bytes in one request)",
					Batch->WriteSizes[Status->FirstFailure], Dispatcher->GetBackend().GetName(), Dispatcher->GetBackend().GetMaxReadBytes());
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
			log::Error(log::Assets, "{} {}{}: {}; the mesh loaded before stays", FormatDiagnosticCode(code), Version->Name, users, detail);
			entry->Replacement = nullptr;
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
		// The owner's current version stays its own, Failed, until a replacement publishes: its uses draw nothing.
	}

	// ---- Reports and publication ----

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
					// nothing uses it any more, or a replacement admitted since is its owner's newest version (one version of
					// an owner is queued at most: the newest, which its use already queued): then it waits, admitted and
					// without buffers, for the replacement to publish (and drop it) or to go (and queue it again).
					batch.Versions[group] = nullptr;
					const SMeshEntry* const entry = FindEntry(version->Owner);
					const bool bSuperseded = entry != nullptr && entry->Replacement != nullptr && entry->Replacement != version;
					if (version->bReleaseOnReport || bSuperseded)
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
		const assets::CSlotTable* const table = assets::CSlotTable::GetCurrent();
		Version->Buffers.Gpu = Version->Gpu;
		Version->Buffers.ContentVersion = table != nullptr ? table->GetContentVersion(Version->Owner) : 0u;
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
			Uncharge(*entry);
			DropVersion(old);
			Stats.Replaced += bReplacedVisible ? 1u : 0u;
		}
		if (Version->IsVisible())
		{
			entry->Charge = Version->GetCharge();
			ResidentBytes += entry->Charge;
			PublishedKeys.insert(KeyOf(Version->Owner));
			Stats.Published = static_cast<uint32>(PublishedKeys.size());
		}
	}

	// The batches reported since the last call, in issue order: each written version publishes (in its batch's group
	// order, the use order), unless its uses went to zero meanwhile.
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
			if (version->IsEmpty())
			{
				// Only a replacement is queued empty: it replaces the owner's buffers with none, with no write.
				PublishVersion(version, platform::SNativeFence {}, Render);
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
					FailVersion(version, nullptr, nullptr, "its GPU buffers could not be created");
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
		const bool bReported = Shared->Reported.wait_for(lock, std::chrono::duration<double>(bound),
			[&Batch] { return Batch.ReportedCount == Batch.Statuses.size(); });
		lock.unlock();
		const double waitedMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
		Stats.WaitMsTotal += waitedMs;
		Stats.WaitMsMax = std::max(Stats.WaitMsMax, waitedMs);
		if (!bReported)
		{
			// What a scripted run's exit code 1 reads, with the texture pool's (decision 26, R9b).
			++Stats.ReportTimeouts;
			log::Error(log::Assets, "error: GPU geometry writes not reported after {} s: batch {} of {} mesh(es), from now on published when "
				"it reports", bound, Batch.Sequence, Batch.Versions.size());
		}
	}

	// ---- BLAS ----

	// Record's build (or its failure) counts for its mesh: one drawn model the less that lacks its BLAS (IsIdle).
	void AttachBlasRef (SBlasRecord& Record)
	{
		if (!Record.bCounted)
		{
			if (const auto it = Entries.find(Record.MeshKey); it != Entries.end())
			{
				++it->second.BlasRefs;
				Record.bCounted = true;
			}
		}
	}

	void DetachBlasRef (SBlasRecord& Record)
	{
		if (Record.bCounted)
		{
			if (const auto it = Entries.find(Record.MeshKey); it != Entries.end() && it->second.BlasRefs > 0u)
			{
				--it->second.BlasRefs;
			}
			Record.bCounted = false;
		}
	}

	// Record's BLAS goes (released at the next tick's start) and the record with it.
	void EraseBlas (SBlasRecord* Record)
	{
		DetachBlasRef(*Record);
		if (Record->Entry.Gpu.IsValid())
		{
			PendingBlasReleases.push_back(Record->Entry.Gpu);
		}
		BlasByModel.erase(KeyOf(Record->Model));
		const auto it = std::find_if(Blases.begin(), Blases.end(), [Record] (const std::unique_ptr<SBlasRecord>& Owned) { return Owned.get() == Record; });
		if (it != Blases.end())
		{
			Blases.erase(it);   // keeps the use order of the others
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
			EraseBlas(record);
		}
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

	// A pool destroyed with a batch in flight (a detach that timed out): the batch and the versions it writes from stay alive
	// for good, so the backend never reports into freed memory nor reads freed source bytes.
	void LeakInFlight ()
	{
		if (Batches.empty())
		{
			return;
		}
		log::Warning(log::Assets, "the GpuGeometry pool goes with {} GPU batch(es) still in flight: they and their source bytes are kept", Batches.size());
		for (std::unique_ptr<SBatch>& batch : Batches)
		{
			for (SVersion* const version : batch->Versions)
			{
				const auto it = std::find_if(Versions.begin(), Versions.end(), [version] (const std::unique_ptr<SVersion>& Owned) { return Owned.get() == version; });
				if (it != Versions.end())
				{
					(void)it->release();
					Versions.erase(it);
				}
			}
			(void)batch.release();
		}
		Batches.clear();
	}
};


CGpuGeometryPool::CGpuGeometryPool ()
	: Impl(std::make_unique<SImpl>())
{
}

CGpuGeometryPool::~CGpuGeometryPool ()
{
	Impl->LeakInFlight();
}

// The nvrhi device ops arrive with R9a's nvrhi half (after D9 and H9 merged): until then the pool keeps no device side here,
// so it holds, writes and publishes nothing (nothing installs or registers it before R9b).
void CGpuGeometryPool::Initialize (rhi::CDevice& /*Device*/, rhi::IGpuBackend& /*Backend*/)
{
	Impl->Ops = nullptr;
}

void CGpuGeometryPool::Initialize (IGeometryDeviceOps& DeviceOps)
{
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
}

FStringLiteral CGpuGeometryPool::GetName () const
{
	return "GpuGeometry";
}

uint64 CGpuGeometryPool::GetBudgetBytes () const
{
	// Decision 24: what the one split leaves the textures, 576 MB at the defaults until M13.
	return assets::ComputeGpuPoolBudgets(Impl->Desc).Geometry;
}

uint64 CGpuGeometryPool::GetResidentBytes () const
{
	return Impl->ResidentBytes;
}

void CGpuGeometryPool::TickCpu (const assets::SResidencyContext& /*Context*/)
{
	// Its own bookkeeping: the reports of a batch that outlived its tick. Eviction and admission are the manager's (M8
	// decision 49).
	if (Impl->Ops != nullptr)
	{
		Impl->DrainReports();
	}
}

void CGpuGeometryPool::TickGpu (const assets::SResidencyContext& /*Context*/, CRenderContext& Render)
{
	SImpl& impl = *Impl;
	if (impl.Ops == nullptr)
	{
		return;
	}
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

uint64 CGpuGeometryPool::Trim (uint64 /*BytesToFree*/, assets::ETrimReason /*Reason*/)
{
	// Eviction is the manager's (M8 decision 49); the LRU over a zero use count is M9b's. The pool frees nothing on its own.
	return 0u;
}

bool CGpuGeometryPool::IsIdle () const
{
	const SImpl& impl = *Impl;
	if (!impl.Queue.empty() || !impl.Batches.empty())
	{
		return false;
	}
	for (const auto& [key, entry] : impl.Entries)
	{
		// A drawn model lacks its BLAS: a published mesh with an RT stream has fewer BLASes built from it than uses.
		if (entry.Uses > entry.BlasRefs && entry.Current != nullptr && entry.Current->IsVisible() && !entry.Current->RtVertices.empty())
		{
			return false;
		}
	}
	return true;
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
	if (bNew || entry.Current == nullptr)
	{
		entry.Current = version;
		entry.bTransient = Streams.bTransient;
		if (entry.Uses > 0u)
		{
			impl.QueueNewest(entry);
		}
		return;
	}
	// Decision 33: a replacement, whatever the state of the owner's version (published, on its way, or failed). That version
	// stays the owner's until the replacement publishes, so a reload's shadow unloaded unswapped (CancelReplacement) leaves the
	// owner the version its payload describes. A replacement still pending is superseded: the newer one wins. It is written
	// once its payload took the slot (AwaitsSwap), so it publishes under the ContentVersion its bytes are.
	impl.DropVersion(entry.Replacement);
	entry.Replacement = version;
	version->bAwaitsSwap = table != nullptr && table->IsLive(Owner);
	version->AdmittedContentVersion = version->bAwaitsSwap ? table->GetContentVersion(Owner) : 0u;
	if (entry.Current->State == EVersionState::Queued)
	{
		impl.Unqueue(entry.Current);   // the newest version is the one written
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
	// The charge drops now (M8 decision 49's synchronous drop); the buffers go at the next tick, or once a write in flight
	// reported.
	impl.ResidentBytes -= std::min(impl.ResidentBytes, entry.Charge);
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
	impl.DropVersion(replacement);
	if (entry->Uses > 0u)
	{
		impl.QueueNewest(*entry);   // the current version, when the replacement stood in for its write
	}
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
			state.bQueued = state.bQueued || version->State == EVersionState::Queued || version->State == EVersionState::Writing
				|| version->State == EVersionState::Written;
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
	return state;
}

assets::SGeometryPoolStats CGpuGeometryPool::GetStats () const
{
	const SImpl& impl = *Impl;
	assets::SGeometryPoolStats stats = impl.Stats;
	stats.ResidentCount = 0u;
	stats.ResidentBytes = 0u;
	stats.PendingCount = 0u;
	for (const auto& [key, entry] : impl.Entries)
	{
		if (entry.Current != nullptr && entry.Current->IsVisible())
		{
			++stats.ResidentCount;
			stats.ResidentBytes += entry.Charge;
		}
		bool bPending = false;
		for (const SVersion* version : { entry.Current, entry.Replacement })
		{
			bPending = bPending || (version != nullptr && (version->State == EVersionState::Queued || version->State == EVersionState::Writing
				|| version->State == EVersionState::Written));
		}
		stats.PendingCount += bPending ? 1u : 0u;
	}
	stats.BlasBytes = 0u;
	for (const std::unique_ptr<SBlasRecord>& record : impl.Blases)
	{
		stats.BlasBytes += record->Entry.Gpu.IsValid() ? record->Entry.Gpu.Bytes : 0u;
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
	// Decision 25: the last use went (today's 600-frame rule): the buffers go; the CPU streams stay, written again at the next
	// use.
	for (SVersion* const version : { entry->Replacement, entry->Current })
	{
		if (version == nullptr)
		{
			continue;
		}
		switch (version->State)
		{
			case EVersionState::Queued:
				impl.Unqueue(version);
				break;
			case EVersionState::Writing:
			case EVersionState::Written:
				version->bReleaseOnReport = true;
				break;
			case EVersionState::Published:
				impl.ReleaseGpu(*version);
				version->State = EVersionState::Admitted;
				impl.Uncharge(*entry);
				break;
			case EVersionState::Admitted:
			case EVersionState::Failed:
				break;
		}
	}
}

const SGeometryBuffers* CGpuGeometryPool::GetBuffers (assets::HAsset Mesh) const
{
	const SMeshEntry* const entry = Impl->FindEntry(Mesh);
	return entry != nullptr && entry->Current != nullptr && entry->Current->IsVisible() ? &entry->Current->Buffers : nullptr;
}

const SBlasEntry* CGpuGeometryPool::EnsureBlas (assets::HAsset Model, const SBlasInputs& Inputs, CRenderContext& Render)
{
	SImpl& impl = *Impl;
	SMeshEntry* const mesh = impl.FindEntry(Inputs.Mesh);
	if (impl.Ops == nullptr || !Model.IsValid() || mesh == nullptr || mesh->Current == nullptr || !mesh->Current->IsVisible()
		|| mesh->Current->RtVertices.empty())
	{
		return nullptr;   // no published buffers (not yet, empty, failed, released or unknown), or no RT stream
	}
	const SVersion& version = *mesh->Current;
	SBlasRecord*& slot = impl.BlasByModel[KeyOf(Model)];
	if (slot == nullptr)
	{
		slot = impl.Blases.emplace_back(std::make_unique<SBlasRecord>()).get();
		slot->Model = Model;
	}
	SBlasRecord& record = *slot;
	const uint64 meshKey = KeyOf(Inputs.Mesh);
	if (record.bAttempted && record.MeshKey == meshKey && record.PublishSerial == version.PublishSerial
		&& record.Entry.MeshContentVersion == version.Buffers.ContentVersion && record.Entry.OpacitySignature == Inputs.OpacitySignature)
	{
		// Built from these inputs, or failed from them (logged once; the device would fail it alike): nothing to build.
		return record.Entry.Gpu.IsValid() ? &record.Entry : nullptr;
	}
	// One flag per section of the published version; a short list leaves the rest opaque.
	std::vector<uint8> opaque(version.Sections.size(), uint8 { 1u });
	frt_assert(Inputs.OpaqueSections.size() == opaque.size());
	std::copy_n(Inputs.OpaqueSections.begin(), std::min(Inputs.OpaqueSections.size(), opaque.size()), opaque.begin());
	SBlasBuildDesc desc;
	desc.Geometry = version.Gpu;
	desc.Sections = version.Sections.AsSpan();
	desc.OpaqueSections = opaque;
	desc.DebugName = !Inputs.DebugName.IsEmpty() ? Inputs.DebugName : FStringView(version.Name);
	const SBlasGpu built = impl.Ops->BuildBlas(desc, Render);
	// A new object per build (nvrhi refuses to build an AllowCompaction BLAS again): the old one goes.
	impl.DetachBlasRef(record);
	if (record.Entry.Gpu.IsValid())
	{
		impl.PendingBlasReleases.push_back(record.Entry.Gpu);
	}
	record.Entry = SBlasEntry {};
	record.MeshKey = meshKey;
	record.PublishSerial = version.PublishSerial;
	record.Entry.Mesh = Inputs.Mesh;
	record.Entry.MeshContentVersion = version.Buffers.ContentVersion;
	record.Entry.OpacitySignature = Inputs.OpacitySignature;
	record.bAttempted = true;
	// Settled either way: a failed build, like a failed write, holds up no idle (its line says the model is not ray traced),
	// and is tried again only when its inputs change.
	impl.AttachBlasRef(record);
	if (!built.IsValid())
	{
		if (!record.bBuildFailureLogged)
		{
			record.bBuildFailureLogged = true;
			log::Error(log::Assets, "error: the BLAS of {} over {} could not be built: its model is not ray traced", desc.DebugName, version.Name);
		}
		return nullptr;
	}
	record.bBuildFailureLogged = false;
	record.Entry.Gpu = built;
	record.Entry.RequestFrame = Render.FrameNumber;
	record.Entry.bCompacted = false;
	record.Entry.bCompactionQueried = true;   // the build writes its compacted size
	impl.AttachBlasRef(record);
	++impl.Stats.BlasBuilt;
	impl.Stats.BlasBuiltCooked += version.bTransient ? 0u : 1u;
	return &record.Entry;
}

void CGpuGeometryPool::ReleaseBlas (assets::HAsset Model)
{
	SImpl& impl = *Impl;
	const auto it = Model.IsValid() ? impl.BlasByModel.find(KeyOf(Model)) : impl.BlasByModel.end();
	if (it != impl.BlasByModel.end())
	{
		impl.EraseBlas(it->second);
	}
}

void CGpuGeometryPool::UpdateCompaction (CRenderContext& Render)
{
	SImpl& impl = *Impl;
	if (impl.Ops == nullptr)
	{
		return;
	}
	for (const std::unique_ptr<SBlasRecord>& owned : impl.Blases)
	{
		SBlasEntry& entry = owned->Entry;
		// The size the build wrote is read back once the frame that recorded it is done: MaxFramesInFlight frames past it.
		if (entry.bCompacted || !entry.bCompactionQueried || !entry.Gpu.IsValid() || Render.FrameNumber < entry.RequestFrame + rhi::MaxFramesInFlight + 1u)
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
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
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
		log::Warning(log::Assets, "the GpuGeometry pool's detach waited {} s: {} GPU batch(es) still in flight", TimeoutSeconds, impl.Batches.size());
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
	for (SVersion* const version : versions)
	{
		impl.DestroyVersion(version);
	}
	impl.Entries.clear();
	impl.ResidentBytes = 0u;
	for (const std::unique_ptr<SBlasRecord>& record : impl.Blases)
	{
		if (record->Entry.Gpu.IsValid())
		{
			impl.PendingBlasReleases.push_back(record->Entry.Gpu);
		}
	}
	impl.Blases.clear();
	impl.BlasByModel.clear();
	impl.ReleasePending();
}

#if FRT_WITH_DEV_TOOLS
// Decision 47's readback (the stream's logical bytes) is the nvrhi device ops', which arrive with R9a's nvrhi half: a fake
// device side reads back nothing.
bool CGpuGeometryPool::ReadBack (assets::HAsset /*Mesh*/, EGeometryStream /*Stream*/, std::vector<uint8>& Out)
{
	Out.clear();
	return false;
}

void CGpuGeometryPool::SetReportTimeoutForTest (double Seconds)
{
	Impl->ReportTimeoutOverride = std::max(Seconds, 0.0);
}
#endif
}
