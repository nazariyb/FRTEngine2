#include "Assets/Io/IoTypes.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <list>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Asserts.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Jobs/WorkerPool.h"
#include "Log/Log.h"


/**
 * CIoDispatcher (AssetManager-Design §8.6; M6 decisions 13, 14, 16, 36; piece A6). Everything here runs on the owner
 * thread - the thread that owns the worker pool, whose completions deliver the open tasks' results - except three
 * things: the open tasks' work (workers), the backend's sink (any thread: it only posts) and an open result's discard
 * (the pool destroys a completion it does not run on the owner thread too, so that one is the owner's as well).
 *
 * A group goes through: Add (its chunks recorded) -> Issue (resolved through the source; memory locations adopted; file
 * destinations allocated) -> waiting for places under the open-file cap -> admitted (the files it reads acquired in the
 * LRU, the missing ones' open tasks submitted) -> waiting for its files' open tasks -> ready -> issued to the backend in
 * one batch per I/O priority with the other ready groups, a chunk longer than the backend's GetMaxReadBytes() as
 * consecutive reads of at most that size (§8.6 "Set-up and limits") -> reported by the sink -> finished, its result
 * queued for DrainCompletions. A group that does not resolve, cannot get a destination, reads more files than MaxOpenFiles or whose
 * file does not open finishes failed before any read; a cancelled group that was not issued yet finishes cancelled at
 * once; a group with nothing to read (memory locations, empty chunks) finishes at Issue.
 *
 * Files. One SFileHandle per backend file handle. ByIndex is the LRU: the current handle of each file index, open,
 * opening, or queued again after its open was discarded. A handle counts against MaxOpenFiles from its open task's
 * submission until it closes. A group is admitted only when every file it reads can have its place at once - free, or
 * made by closing an idle handle (open, current, no group using it), the least recently idle first - so the LRU never
 * closes a file a group still reads, and no group holds a place while it waits for another: groups that share files
 * could otherwise hold all MaxOpenFiles places, each waiting for a file none of them would ever give a place to.
 * Waiting groups queue per work priority, most urgent first, each queue in order; a group whose files are all open or
 * opening already takes no place and is admitted at Issue. CloseFile detaches a file index's handle (a later read opens
 * a new one) and closes it once no group uses it. Ready groups are issued at the end of Issue and at the start of
 * DrainCompletions, so the groups that several open tasks made ready in one pool pump go out as one batch.
 *
 * DDC files under DirectStorage keep no idle handle. DirectStorage opens a file sharing reading only
 * (DirectStorageIoBackendTest's share-mode proof), so an idle DDC handle would block another writer's atomic replace of
 * the file and DeleteRecord. With a CDdcChunkSource and that backend a handle closes as soon as no group reads it (once
 * its batch reported); the cross-batch LRU keeps the files nothing replaces while they are open - loose cooked chunks -
 * and every file under a backend that shares delete, as CBlockingIoBackend does.
 *
 * Open tasks. Their work opens the file through the backend (synchronous, on a worker) under the task's mutex; their
 * completion is an RAII result (COpenResult) that hands the file to the dispatcher when it runs and closes it when the
 * pool destroys the completion unrun (the barrier's CancelAllAndDrain, an epoch bump, a cancel), after which the
 * dispatcher queues the open again if a group still waits for it. A dispatcher that goes first abandons its tasks under
 * their mutexes, so a late work opens nothing and a late completion touches neither the dispatcher nor the backend.
 *
 * Refusals (M8 decision 17). A group whose status says bRefused - the backend will never accept one of its reads - finishes
 * failed with SIoGroupResult::bRefused and an error naming the refusal, so the load fails at once instead of rebuilding.
 *
 * GPU writes (M8 decisions 3, 9, 17; M9a decision 27; IssueGpuWrites). The asset pools' memory-source writes - the
 * GpuTextures pool's texture writes and, from M9a, the GpuGeometry pool's buffer writes, mixed freely in a batch and in a
 * group - go to the backend as one batch per call, with no chunk resolution, no file and no split: a write longer than the
 * backend's GetMaxReadBytes() is logged here, naming [Assets] IoStagingMB and its size, and the backend refuses it
 * (bRefused); a buffer stream longer than that comes as several writes at increasing BufferOffset, which its pool split.
 * A buffer group is counted, cancelled and drained exactly as a texture group (a write's kind only names it in that line). The
 * caller's sink is wrapped (SGpuBatch): the wrapper forwards each status to it on the I/O thread first, then counts the
 * groups out of GpuGroupsInFlight under PostMutex and wakes the owner, as the CPU sink does - so once the owner sees a GPU
 * batch's last group counted out, the caller's sink has every status of it, and IsIdle, GetStats, DrainForBarrier
 * (CancelAll, then a wait for every GPU group too), CancelSlot, CancelAll (the backend's cancel tags) and the destructor
 * reach GPU batches. A wrapper lives until its last group was counted out and the owner's next DrainCompletions,
 * IssueGpuWrites or drain prunes it. GetGpuFence answers the backend's fence for the latest KeptGpuBatches GPU batches this
 * dispatcher issued.
 */
namespace frt::assets
{
namespace
{
constexpr FStringLiteral LogCategory = "assets";

// The alignment of the destinations the dispatcher allocates: a cache line, enough for every decoder.
constexpr uint32 DestinationAlignment = 64u;

// How long DrainForBarrier waits between its log lines while a backend has not reported.
constexpr std::chrono::seconds BarrierLogInterval { 5 };

// How many of its latest GPU batches GetGpuFence answers for (the backend keeps its fences for at least as many).
constexpr size_t KeptGpuBatches = 4096u;

[[nodiscard]] constexpr uint64 MakeCancelTag (HAsset Slot, uint32 LoadEpoch) noexcept
{
	return (static_cast<uint64>(LoadEpoch) << 32u) | Slot.Index;
}

[[nodiscard]] FString DescribeChunk (const SIoChunkId& Id)
{
	return FString::Format("chunk {} of asset {:016x}", Id.Index, Id.GetAssetId().Value);
}


// The key that makes one (Slot, LoadEpoch) one group of a batch.
struct SGroupKey
{
	uint32 SlotIndex = 0u;
	uint32 SlotGeneration = 0u;
	uint32 LoadEpoch = 0u;

	[[nodiscard]] bool operator== (const SGroupKey&) const noexcept = default;
};


struct SGroupKeyHasher
{
	size_t operator() (const SGroupKey& Key) const noexcept
	{
		const uint64 value = (static_cast<uint64>(Key.SlotIndex) << 32u) ^ Key.SlotGeneration
			^ (static_cast<uint64>(Key.LoadEpoch) * 0x9E3779B97F4A7C15ull);
		return static_cast<size_t>(value ^ (value >> 31u));
	}
};


enum class EGroupState : uint8
{
	WaitingForPlaces,   // queued until every file it reads can have a place under MaxOpenFiles; holds no file
	WaitingForOpen,     // admitted: a file it reads is opening (or queued again after a discarded open)
	Ready,              // every file open; issued at the next flush
	Issued,             // in a backend batch, until the sink reports it
};

enum class EHandleState : uint8
{
	Queued,    // created, or its open was discarded: its open task is submitted next (a place is its own)
	Opening,   // its open task is in the pool
	Open,
};


// One chunk of a group, from Issue to its report.
struct SChunkEntry
{
	SIoChunkId Id;
	SIoChunkLocation Location;
	SAssetHeapBlock Destination;            // the stored bytes' block: the caller's, one allocated, or the memory location's
	uint32 FileSlot = 0u;                   // its file's index in SGroup::Files (file chunks)
	struct SFileHandle* Handle = nullptr;   // the file it is read from, once admitted; null for memory locations and empty chunks
	uint32 ReadCount = 0u;                  // once issued: the backend reads it went as (more than one past GetMaxReadBytes)
};


struct SGroup
{
	uint64 Id = 0u;
	HAsset Slot;
	uint32 LoadEpoch = 0u;
	uint64 CancelTag = 0u;
	platform::EIoPriority IoPriority = platform::EIoPriority::Normal;
	jobs::EWorkPriority WorkPriority = jobs::EWorkPriority::Normal;   // its open tasks' and its place in the admission queues
	EGroupState State = EGroupState::WaitingForPlaces;
	bool bCancelled = false;
	std::vector<SChunkEntry> Chunks;
	std::vector<uint32> Files;                  // the distinct file indices it reads, in the order its chunks name them
	std::vector<struct SFileHandle*> Handles;   // once admitted: distinct, each counted in its GroupsUsing
	uint32 HandlesPending = 0u;                 // of Handles, not open yet
	uint64 BytesToRead = 0u;
	// Once issued: where its reads are in the backend batch.
	uint64 BackendBatch = 0u;
	uint32 FirstRead = 0u;
};


// What an open task's work and its completion share with the dispatcher. Mutex guards everything but the constants.
struct SOpenTask
{
	platform::IIoBackend* const Backend;
	IChunkSource* const Source;
	const uint32 FileIndex;
	const uint64 HandleId;

	std::mutex Mutex;
	platform::HIoFile File;
	FString Path;
	FString Error;
	double Seconds = 0.0;
	bool bWorkRan = false;
	bool bTaken = false;       // delivered, or closed: nothing else touches the file
	bool bAbandoned = false;   // the dispatcher went: the work opens nothing

	SOpenTask (platform::IIoBackend* InBackend, IChunkSource* InSource, uint32 InFileIndex, uint64 InHandleId) noexcept
		: Backend(InBackend)
		, Source(InSource)
		, FileIndex(InFileIndex)
		, HandleId(InHandleId)
	{}
};


struct SFileHandle
{
	uint64 Id = 0u;
	uint32 FileIndex = 0u;
	EHandleState State = EHandleState::Queued;
	platform::HIoFile File;
	FString Path;                                              // once open: for messages
	jobs::EWorkPriority Priority = jobs::EWorkPriority::Low;   // its open task's: the most urgent group's that waits
	bool bAttached = true;                                     // the current handle of its file index (in ByIndex)
	uint32 GroupsUsing = 0u;
	std::vector<uint64> Waiting;       // ids of groups waiting for the open
	std::shared_ptr<SOpenTask> Task;   // while Opening
	bool bIdle = false;                // in IdleList
	std::list<SFileHandle*>::iterator IdleIt;
};


// The live link from open results to the dispatcher; null once the dispatcher went. Owner thread.
struct SDispatcherLink
{
	CIoDispatcher::SImpl* Impl = nullptr;
};


// One chunk read of a backend batch: which chunk of its group it reads.
struct SIssuedBatch
{
	std::vector<uint64> GroupIds;   // by group index in the batch
	uint32 Remaining = 0u;
};


struct SPostedStatus
{
	uint64 Batch = 0u;
	platform::SIoGroupStatus Status;
};


[[nodiscard]] uint32 ToIndex (jobs::EWorkPriority Priority) noexcept
{
	return static_cast<uint32>(Priority);
}

// Lower is more urgent (EWorkPriority::High is 0).
[[nodiscard]] bool IsMoreUrgent (jobs::EWorkPriority A, jobs::EWorkPriority B) noexcept
{
	return static_cast<uint32>(A) < static_cast<uint32>(B);
}
}


struct CIoBatch::SImpl
{
	struct SPendingChunk
	{
		SIoChunkId Id;
		SAssetHeapBlock Destination;
	};


	struct SPendingGroup
	{
		HAsset Slot;
		uint32 LoadEpoch = 0u;
		std::vector<SPendingChunk> Chunks;
	};


	CIoDispatcher::SImpl* Dispatcher = nullptr;
	ELoadPriority Priority = ELoadPriority::Normal;
	std::vector<SPendingGroup> Groups;
	std::unordered_map<SGroupKey, uint32, SGroupKeyHasher> GroupByKey;
};


struct CIoDispatcher::SImpl final : public platform::IIoCompletionSink
{
	platform::IIoBackend* Backend = nullptr;
	IChunkSource* Source = nullptr;
	jobs::CWorkerPool* Pool = nullptr;
	CAssetHeap* Heap = nullptr;
	std::shared_ptr<SDispatcherLink> Link;
	uint64 OpenCancelGroup = jobs::NoCancelGroup;
	bool bCloseUnusedFiles = false;   // no idle handles: DDC files under DirectStorage (see the file comment)

	// ---- owner thread ----
	std::unordered_map<uint64, std::unique_ptr<SGroup>> Groups;    // every group from Issue until it finished
	std::unordered_map<uint64, std::vector<uint64>> GroupsByTag;   // the live groups of each cancel tag
	uint64 NextGroupId = 1u;
	std::vector<uint64> ReadyGroups;

	std::unordered_map<uint64, std::unique_ptr<SFileHandle>> Handles;
	std::unordered_map<uint32, SFileHandle*> ByIndex;          // the LRU: each file index's current handle
	std::deque<uint64> AdmitQueues[jobs::WorkPriorityCount];   // ids of groups waiting for places, most urgent queue first
	std::vector<uint64> RetryOpens;                            // discarded opens to submit again at the next service
	std::list<SFileHandle*> IdleList;                          // open, current, unused: least recently idle first
	uint64 NextHandleId = 1u;
	uint32 OpenCount = 0u;   // handles Opening or Open

	std::unordered_map<uint64, SIssuedBatch> IssuedBatches;   // by the backend's batch id
	uint64 GroupsIssuedToBackend = 0u;
	std::deque<SIoGroupResult> Finished;   // for DrainCompletions, in arrival order

	SIoDispatcherStats Stats;
	uint64 BytesInFlight = 0u;

	// ---- the sink's queue (any thread) ----
	mutable std::mutex PostMutex;
	std::condition_variable PostedEvent;
	std::vector<SPostedStatus> Posted;
	uint64 GroupsReported = 0u;

	// ---- GPU writes (IssueGpuWrites) ----


	// One GPU batch's sink as the backend sees it: the caller's sink first, then the count (see the file comment).
	struct SGpuBatch final : public platform::IIoCompletionSink
	{
		SImpl* Owner = nullptr;
		platform::IIoCompletionSink* Sink = nullptr;
		uint32 Unreported = 0u;   // under Owner->PostMutex

		virtual void OnGroupsComplete (
			platform::HIoBatch Batch,
			std::span<const platform::SIoGroupStatus> Statuses) override
		{
			Sink->OnGroupsComplete(Batch, Statuses);
			Owner->OnGpuGroupsReported(*this, static_cast<uint32>(Statuses.size()));
			// Nothing of this object or the dispatcher is touched past the count: the owner may free both once it saw it.
		}
	};


	std::vector<std::unique_ptr<SGpuBatch>> GpuBatches;   // from IssueGpuWrites until pruned after its last group (under PostMutex)
	std::deque<uint64> GpuBatchIds;                       // owner thread: the latest KeptGpuBatches, ascending
	uint32 GpuGroupsInFlight = 0u;                        // under PostMutex

	// Any thread (the backend's I/O thread): Batch's groups are out. Under PostMutex with both wakes, as OnGroupsComplete.
	void OnGpuGroupsReported (SGpuBatch& Batch, uint32 Count)
	{
		const std::lock_guard lock(PostMutex);
		frt_assert(Batch.Unreported >= Count && GpuGroupsInFlight >= Count);   // each group of a batch exactly once
		Batch.Unreported -= std::min(Batch.Unreported, Count);
		GpuGroupsInFlight -= std::min(GpuGroupsInFlight, Count);
		PostedEvent.notify_all();
		Pool->NotifyExternal();
	}

	// Frees the wrappers whose every group was reported. Owner thread.
	void PruneGpuBatches ()
	{
		const std::lock_guard lock(PostMutex);
		std::erase_if(GpuBatches, [] (const std::unique_ptr<SGpuBatch>& Batch) { return Batch->Unreported == 0u; });
	}

	[[nodiscard]] bool HasGpuGroupsInFlight () const
	{
		const std::lock_guard lock(PostMutex);
		return GpuGroupsInFlight != 0u;
	}

	[[nodiscard]] bool IsOwnerThread () const noexcept { return Pool->IsOwnerThread(); }

	// ---- IIoCompletionSink: post, wake the owner, nothing else (decisions 16, 53) ----

	// Both wakes happen under PostMutex too. The owner sees a post only by taking PostMutex (ProcessPosted, the barrier's
	// wait, IsIdle), so once it has seen the last one this call is past its last use of the dispatcher, and the owner may
	// destroy the dispatcher at once (K6's shutdown: DrainForBarrier, then the destructor). A wake after the unlock would
	// touch a condition variable and a pool pointer the owner may already have freed. Lock order: PostMutex, then the
	// pool's completion mutex inside NotifyExternal; the pool runs no dispatcher code under its locks, so the owner never
	// holds one when it takes PostMutex.
	virtual void OnGroupsComplete (
		platform::HIoBatch Batch,
		std::span<const platform::SIoGroupStatus> Statuses) override
	{
		const std::lock_guard lock(PostMutex);
		for (const platform::SIoGroupStatus& status : Statuses)
		{
			Posted.push_back(SPostedStatus { Batch.Value, status });
		}
		GroupsReported += Statuses.size();
		PostedEvent.notify_all();
		Pool->NotifyExternal();
	}

	// ---- groups ----

	[[nodiscard]] SGroup* FindGroup (uint64 Id) const
	{
		const auto it = Groups.find(Id);
		return it != Groups.end() ? it->second.get() : nullptr;
	}

	uint32 IssueBatch (CIoBatch::SImpl& Batch)
	{
		frt_assert(IsOwnerThread());
		if (Batch.Groups.empty())
		{
			return 0u;
		}
		const platform::EIoPriority ioPriority = ToIoPriority(Batch.Priority);
		const jobs::EWorkPriority workPriority = ToWorkPriority(Batch.Priority);
		++Stats.BatchesIssued;
		const uint32 count = static_cast<uint32>(Batch.Groups.size());
		for (CIoBatch::SImpl::SPendingGroup& pending : Batch.Groups)
		{
			StartGroup(pending, ioPriority, workPriority);
		}
		Batch.Groups.clear();
		Batch.GroupByKey.clear();
		ServiceOpens();
		FlushReady();
		return count;
	}

	void StartGroup (
		CIoBatch::SImpl::SPendingGroup& Pending,
		platform::EIoPriority IoPriority,
		jobs::EWorkPriority WorkPriority)
	{
		auto owned = std::make_unique<SGroup>();
		SGroup& group = *owned;
		group.Id = NextGroupId++;
		group.Slot = Pending.Slot;
		group.LoadEpoch = Pending.LoadEpoch;
		group.CancelTag = MakeCancelTag(Pending.Slot, Pending.LoadEpoch);
		group.IoPriority = IoPriority;
		group.WorkPriority = WorkPriority;
		group.Chunks.reserve(Pending.Chunks.size());
		Groups.emplace(group.Id, std::move(owned));
		GroupsByTag[group.CancelTag].push_back(group.Id);
		++Stats.GroupsIssued;

		// Resolve and find every destination first: a group that fails here reads nothing and holds no file.
		FString error;
		for (CIoBatch::SImpl::SPendingChunk& chunk : Pending.Chunks)
		{
			SChunkEntry& entry = group.Chunks.emplace_back();
			entry.Id = chunk.Id;
			if (!error.IsEmpty())
			{
				continue;
			}
			if (!Source->Resolve(chunk.Id, entry.Location))
			{
				error = FString::Format("{} does not resolve in the chunk source", DescribeChunk(chunk.Id));
				continue;
			}
			if (entry.Location.IsMemory())
			{
				// A transient build's output: adopted as it is (one more reference), never copied or read.
				entry.Destination = entry.Location.Memory;
				continue;
			}
			if (entry.Location.StoredSize == 0u)
			{
				continue;   // nothing to read
			}
			if (entry.Location.FileIndex == InvalidIoFileIndex)
			{
				error = FString::Format("{} names neither a file nor a block in memory", DescribeChunk(chunk.Id));
				continue;
			}
			if (chunk.Destination.IsValid())
			{
				if (chunk.Destination.GetSize() < entry.Location.StoredSize)
				{
					error = FString::Format(
						"{}: the destination holds {} bytes, the chunk stores {}", DescribeChunk(chunk.Id),
						chunk.Destination.GetSize(), entry.Location.StoredSize);
					continue;
				}
				entry.Destination = std::move(chunk.Destination);
			}
			else
			{
				entry.Destination = Heap->Allocate(
					entry.Location.StoredSize, DestinationAlignment, SAssetHeapTag { EAssetHeapClass::Io, 0u, 0u });
				if (!entry.Destination.IsValid())
				{
					error = FString::Format(
						"{}: no memory for its {} bytes", DescribeChunk(chunk.Id), entry.Location.StoredSize);
					continue;
				}
			}
			group.BytesToRead += entry.Location.StoredSize;
		}
		if (!error.IsEmpty())
		{
			FinishGroup(group, true, false, std::move(error));
			return;
		}

		for (SChunkEntry& entry : group.Chunks)
		{
			if (!ReadsFile(entry))
			{
				continue;
			}
			const auto file = std::find(group.Files.begin(), group.Files.end(), entry.Location.FileIndex);
			entry.FileSlot = static_cast<uint32>(file - group.Files.begin());
			if (file == group.Files.end())
			{
				group.Files.push_back(entry.Location.FileIndex);
			}
		}
		if (group.Files.empty())
		{
			// Nothing for the backend: memory locations and empty chunks complete at once.
			++Stats.GroupsFromMemory;
			FinishGroup(group, false, false, {});
			return;
		}
		if (group.Files.size() > CIoDispatcher::MaxOpenFiles)
		{
			// It could never have every file it reads open at once: failed now, rather than waiting for places forever.
			FinishGroup(
				group, true, false,
				FString::Format(
					"asset {:016x}: its chunks are in {} files, more than the {} the open-file LRU holds open at once",
					group.Chunks.front().Id.GetAssetId().Value, group.Files.size(), CIoDispatcher::MaxOpenFiles));
			return;
		}
		group.State = EGroupState::WaitingForPlaces;
		if (CountPlaces(group).Needed == 0u)
		{
			Admit(group);   // every file it reads is open or opening already: it takes no place, so it waits for none
		}
		else
		{
			AdmitQueues[ToIndex(WorkPriority)].push_back(group.Id);
		}
	}

	// A chunk the backend reads: neither a memory location nor empty.
	[[nodiscard]] static bool ReadsFile (const SChunkEntry& Entry) noexcept
	{
		return !Entry.Location.IsMemory() && Entry.Location.StoredSize != 0u;
	}

	// The group's result goes to Finished; its files are released and the group is gone. Any state. bRefused: the backend
	// will never accept a read of it (M8 decision 17).
	void FinishGroup (SGroup& Group, bool bFailed, bool bCancelled, FString Error, bool bRefused = false)
	{
		for (SFileHandle* handle : Group.Handles)
		{
			ReleaseHandle(*handle);
		}
		Group.Handles.clear();
		if (Group.State == EGroupState::Issued)
		{
			BytesInFlight -= Group.BytesToRead;
		}

		SIoGroupResult& result = Finished.emplace_back();
		result.Slot = Group.Slot;
		result.LoadEpoch = Group.LoadEpoch;
		result.bFailed = bFailed || bCancelled || bRefused;
		result.bCancelled = bCancelled;
		result.bRefused = bRefused;
		result.Error = std::move(Error);
		result.Chunks.reserve(Group.Chunks.size());
		for (SChunkEntry& entry : Group.Chunks)
		{
			SIoChunkResult& chunk = result.Chunks.emplace_back();
			chunk.Chunk = entry.Id;
			chunk.Block = std::move(entry.Destination);
			chunk.StoredSize = entry.Location.StoredSize;
			chunk.RawSize = entry.Location.RawSize;
			chunk.Codec = entry.Location.Codec;
			chunk.RawHash = entry.Location.RawHash;
			chunk.bFromMemory = entry.Location.IsMemory();
		}

		if (result.bFailed)
		{
			++Stats.GroupsFailed;
		}
		else
		{
			Stats.BytesRead += Group.BytesToRead;
		}
		if (bCancelled)
		{
			++Stats.StaleResults;   // cancelled: handed back for the owner to discard
		}

		if (const auto tagged = GroupsByTag.find(Group.CancelTag); tagged != GroupsByTag.end())
		{
			std::vector<uint64>& ids = tagged->second;
			ids.erase(std::remove(ids.begin(), ids.end(), Group.Id), ids.end());
			if (ids.empty())
			{
				GroupsByTag.erase(tagged);
			}
		}
		const uint64 id = Group.Id;   // not a reference into the node erase destroys
		Groups.erase(id);             // Group is gone from here on
	}

	// Cancels one group: an issued one is marked, so its report finishes it cancelled; any other finishes now.
	void CancelGroup (SGroup& Group)
	{
		if (Group.State == EGroupState::Issued)
		{
			Group.bCancelled = true;
			return;
		}
		FinishGroup(Group, true, true, "cancelled before it was read");
	}

	// ---- admission: a group takes its places under MaxOpenFiles all at once, or none ----


	struct SPlaces
	{
		uint32 Needed = 0u;    // its files with no handle: each needs a place
		uint32 OwnIdle = 0u;   // idle handles of its own files: in use once it is admitted, so not closable for it
	};


	[[nodiscard]] SPlaces CountPlaces (const SGroup& Group) const
	{
		SPlaces places;
		for (const uint32 file : Group.Files)
		{
			const auto it = ByIndex.find(file);
			if (it == ByIndex.end())
			{
				++places.Needed;
			}
			else if (it->second->bIdle)
			{
				++places.OwnIdle;
			}
			// Open or opening: it has its place. Queued again after a discarded open: ServiceOpens gives it one before
			// it admits any group.
		}
		return places;
	}

	// Admits Group when every file it reads can have a place now; false, with nothing changed, when they cannot all.
	[[nodiscard]] bool TryAdmit (SGroup& Group)
	{
		const SPlaces places = CountPlaces(Group);
		const uint32 free = CIoDispatcher::MaxOpenFiles - std::min(OpenCount, CIoDispatcher::MaxOpenFiles);
		const uint32 closable = static_cast<uint32>(IdleList.size()) - places.OwnIdle;
		if (places.Needed > free + closable)
		{
			return false;
		}
		Admit(Group);
		return true;
	}

	// Acquires every file Group reads - the handles it shares first, then a new handle, in a place, with its open task,
	// for each other file - and makes it ready or waiting for its opens. The caller has counted the places.
	void Admit (SGroup& Group)
	{
		frt_assert(Group.State == EGroupState::WaitingForPlaces);
		std::vector<SFileHandle*> handles(Group.Files.size(), nullptr);
		// In use from here on: no place made below closes one of them.
		for (size_t i = 0u; i < Group.Files.size(); ++i)
		{
			if (const auto it = ByIndex.find(Group.Files[i]); it != ByIndex.end())
			{
				handles[i] = it->second;
				AttachToGroup(Group, *handles[i]);
			}
		}
		for (size_t i = 0u; i < Group.Files.size(); ++i)
		{
			if (handles[i] != nullptr)
			{
				continue;
			}
			const bool bPlace = MakePlace();
			frt_assert(bPlace);   // TryAdmit counted it
			(void)bPlace;
			handles[i] = CreateHandle(Group.Files[i], Group.WorkPriority);
			AttachToGroup(Group, *handles[i]);   // before the submit: a pool that is draining discards the open at once
			SubmitOpen(*handles[i]);
		}
		for (SChunkEntry& entry : Group.Chunks)
		{
			if (ReadsFile(entry))
			{
				entry.Handle = handles[entry.FileSlot];
			}
		}
		if (Group.HandlesPending == 0u)
		{
			Group.State = EGroupState::Ready;
			ReadyGroups.push_back(Group.Id);
		}
		else
		{
			Group.State = EGroupState::WaitingForOpen;
		}
	}

	void AttachToGroup (SGroup& Group, SFileHandle& Handle)
	{
		Group.Handles.push_back(&Handle);
		UseHandle(Handle);
		if (Handle.State == EHandleState::Open)
		{
			return;
		}
		Handle.Waiting.push_back(Group.Id);
		++Group.HandlesPending;
		if (IsMoreUrgent(Group.WorkPriority, Handle.Priority))
		{
			Handle.Priority = Group.WorkPriority;   // queued again: its next submit; opening: the next open of the file, if any
		}
	}

	// A place under MaxOpenFiles for one more open: a free one, or one made by closing the least recently idle file.
	// False when every open file is in use.
	[[nodiscard]] bool MakePlace ()
	{
		if (OpenCount < CIoDispatcher::MaxOpenFiles)
		{
			return true;
		}
		if (IdleList.empty())
		{
			return false;
		}
		CloseAndDestroy(*IdleList.front());
		return true;
	}

	// ---- files ----

	SFileHandle* CreateHandle (uint32 FileIndex, jobs::EWorkPriority Priority)
	{
		frt_assert(!ByIndex.contains(FileIndex));
		auto owned = std::make_unique<SFileHandle>();
		SFileHandle* handle = owned.get();
		handle->Id = NextHandleId++;
		handle->FileIndex = FileIndex;
		handle->State = EHandleState::Queued;
		handle->Priority = Priority;
		Handles.emplace(handle->Id, std::move(owned));
		ByIndex.emplace(FileIndex, handle);
		return handle;
	}

	void UseHandle (SFileHandle& Handle)
	{
		if (Handle.GroupsUsing++ == 0u && Handle.bIdle)
		{
			IdleList.erase(Handle.IdleIt);
			Handle.bIdle = false;
		}
	}

	void ReleaseHandle (SFileHandle& Handle)
	{
		frt_assert(Handle.GroupsUsing > 0u);
		if (--Handle.GroupsUsing != 0u)
		{
			return;
		}
		OnHandleUnused(Handle);
	}

	// No group uses Handle any more: an open current one becomes idle (evictable), an open detached one closes, and so
	// does every open one when the dispatcher keeps no idle handles (bCloseUnusedFiles). A queued one (a discarded open)
	// is dropped by the next ServiceOpens, an opening one decides when its open finishes.
	void OnHandleUnused (SFileHandle& Handle)
	{
		if (Handle.State != EHandleState::Open)
		{
			return;
		}
		if (Handle.bAttached && !bCloseUnusedFiles)
		{
			Handle.IdleIt = IdleList.insert(IdleList.end(), &Handle);
			Handle.bIdle = true;
		}
		else
		{
			CloseAndDestroy(Handle);
		}
		if (HasQueuedOpens())
		{
			Pool->NotifyExternal();   // a place under the cap may be free: the owner's next DrainCompletions takes it
		}
	}

	// A discarded open or a group waits for a place (or an id of a group that finished meanwhile is still queued).
	[[nodiscard]] bool HasQueuedOpens () const noexcept
	{
		if (!RetryOpens.empty())
		{
			return true;
		}
		for (const std::deque<uint64>& ids : AdmitQueues)
		{
			if (!ids.empty())
			{
				return true;
			}
		}
		return false;
	}

	// Removes Handle from ByIndex (a later read of its file index gets a new handle).
	void Detach (SFileHandle& Handle)
	{
		if (!Handle.bAttached)
		{
			return;
		}
		Handle.bAttached = false;
		if (const auto it = ByIndex.find(Handle.FileIndex); it != ByIndex.end() && it->second == &Handle)
		{
			ByIndex.erase(it);
		}
		if (Handle.bIdle)
		{
			IdleList.erase(Handle.IdleIt);
			Handle.bIdle = false;
		}
	}

	// An unused handle goes: closed in the backend when open. Handle is gone afterwards.
	void CloseAndDestroy (SFileHandle& Handle)
	{
		frt_assert(Handle.GroupsUsing == 0u);
		Detach(Handle);
		if (Handle.State == EHandleState::Open)
		{
			Backend->CloseFile(Handle.File);
			frt_assert(OpenCount > 0u);
			--OpenCount;
		}
		const uint64 id = Handle.Id;   // not a reference into the node erase destroys
		Handles.erase(id);
	}

	[[nodiscard]] SFileHandle* FindHandle (uint64 Id) const
	{
		const auto it = Handles.find(Id);
		return it != Handles.end() ? it->second.get() : nullptr;
	}

	// Gives out the places under MaxOpenFiles: first to the discarded opens (an admitted group waits for each), then to
	// the groups waiting for places, most urgent queue first, each queue in order. A group that does not fit yet holds
	// back the groups behind it until the files in use report.
	void ServiceOpens ()
	{
		frt_assert(IsOwnerThread());
		// Discarded opens are submitted again here, never from inside the pool's discard: a pool that is draining drops a
		// new task at once, and its discard would only queue it again. Each gave its place back when it was discarded,
		// and no group is admitted before they have taken theirs again, so they find them.
		const std::vector<uint64> retries = std::exchange(RetryOpens, {});
		for (size_t i = 0u; i < retries.size(); ++i)
		{
			SFileHandle* handle = FindHandle(retries[i]);
			if (handle == nullptr || handle->State != EHandleState::Queued)
			{
				continue;
			}
			if (handle->GroupsUsing == 0u)
			{
				Detach(*handle);   // every group that wanted it finished meanwhile
				Handles.erase(uint64 { handle->Id });
				continue;
			}
			if (!MakePlace())
			{
				RetryOpens.insert(RetryOpens.begin(), retries.begin() + static_cast<ptrdiff_t>(i), retries.end());
				return;   // (not expected, see above) and no group may take the place it waits for
			}
			SubmitOpen(*handle);
		}
		for (std::deque<uint64>& ids : AdmitQueues)
		{
			while (!ids.empty())
			{
				if (!RetryOpens.empty())
				{
					return;   // an open submitted here was discarded at once (a draining pool): its retry takes its place first
				}
				SGroup* group = FindGroup(ids.front());
				if (group == nullptr || group->State != EGroupState::WaitingForPlaces)
				{
					ids.pop_front();   // finished meanwhile (cancelled)
					continue;
				}
				if (!TryAdmit(*group))
				{
					return;   // the files in use report first: no group behind it overtakes it
				}
				ids.pop_front();
			}
		}
	}

	void SubmitOpen (SFileHandle& Handle)
	{
		Handle.State = EHandleState::Opening;
		++OpenCount;
		++Stats.OpenTasks;
		auto task = std::make_shared<SOpenTask>(Backend, Source, Handle.FileIndex, Handle.Id);
		Handle.Task = task;
		Pool->Submit(Handle.Priority, OpenCancelGroup, [task] ()
		{
			const auto start = std::chrono::steady_clock::now();
			const std::lock_guard lock(task->Mutex);
			if (task->bAbandoned || task->bTaken)
			{
				return;
			}
			task->bWorkRan = true;
			FString path;
			if (!task->Source->OpenFile(task->FileIndex, path))
			{
				task->Error = FString::Format("the chunk source names no file {}", task->FileIndex);
			}
			else
			{
				task->Path = path;
				task->File = task->Backend->OpenFile(path, &task->Error);
				if (!task->File.IsValid() && task->Error.IsEmpty())
				{
					task->Error = "the backend could not open it";
				}
			}
			task->Seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
		}, [result = COpenResult(task, Link)] () mutable { result.Deliver(); });
		// A pool that is draining dropped it at once: its result's discard has queued it again for the next service.
	}

	// The open task's completion ran (owner thread).
	void OnOpened (SOpenTask& Task, platform::HIoFile File, FString Path, FString Error, double Seconds)
	{
		Stats.OpenTaskSeconds += Seconds;
		SFileHandle* handle = FindHandle(Task.HandleId);
		if (handle == nullptr || handle->Task.get() != &Task)
		{
			frt_assert(false);   // a handle's open completes once, into that handle
			if (File.IsValid())
			{
				Backend->CloseFile(File);
			}
			return;
		}
		handle->Task.reset();
		std::vector<uint64> waiting = std::exchange(handle->Waiting, {});
		if (!File.IsValid())
		{
			--OpenCount;
			handle->State = EHandleState::Queued;   // never opened: nothing to close
			const FString message = FString::Format(
				"cannot open '{}': {}", Path.IsEmpty() ? FString::Format("file {}", Task.FileIndex) : Path, Error);
			for (const uint64 id : waiting)
			{
				if (SGroup* group = FindGroup(id); group != nullptr && group->State == EGroupState::WaitingForOpen)
				{
					FinishGroup(*group, true, false, message);
				}
			}
			// Not cached: a file that appears later (a rebuild) opens then.
			if (SFileHandle* stillThere = FindHandle(Task.HandleId); stillThere != nullptr)
			{
				frt_assert(stillThere->GroupsUsing == 0u);
				Detach(*stillThere);
				Handles.erase(uint64 { stillThere->Id });
			}
			Pool->NotifyExternal();   // a place under the cap is free: the owner's next DrainCompletions opens the next file
			return;
		}
		handle->State = EHandleState::Open;
		handle->File = File;
		handle->Path = std::move(Path);
		++Stats.FilesOpened;
		for (const uint64 id : waiting)
		{
			SGroup* group = FindGroup(id);
			if (group != nullptr && group->State == EGroupState::WaitingForOpen && --group->HandlesPending == 0u)
			{
				group->State = EGroupState::Ready;
				ReadyGroups.push_back(id);
			}
		}
		if (handle->GroupsUsing == 0u)
		{
			OnHandleUnused(*handle);
		}
		// The owner's wait returns and its DrainCompletions issues what became ready.
		Pool->NotifyExternal();
	}

	// The pool destroyed an open task's completion unrun (owner thread); its file is closed already.
	void OnOpenDiscarded (SOpenTask& Task)
	{
		SFileHandle* handle = FindHandle(Task.HandleId);
		if (handle == nullptr || handle->Task.get() != &Task)
		{
			return;
		}
		handle->Task.reset();
		frt_assert(OpenCount > 0u);
		--OpenCount;
		handle->State = EHandleState::Queued;
		if (handle->GroupsUsing == 0u)
		{
			Detach(*handle);
			Handles.erase(uint64 { handle->Id });
			return;
		}
		RetryOpens.push_back(handle->Id);
		Pool->NotifyExternal();
	}

	// ---- the backend ----

	// Issues every ready group: one backend batch per I/O priority.
	void FlushReady ()
	{
		frt_assert(IsOwnerThread());
		if (ReadyGroups.empty())
		{
			return;
		}
		// The backend fails a longer read (DirectStorage: one its staging buffer cannot hold), and under CDdcChunkSource
		// a failed group is a DDC miss that deletes and rebuilds the record (decision 36), so a chunk longer than this goes
		// as consecutive reads of at most this size into consecutive ranges of its destination, all in its group.
		const uint32 maxReadBytes = std::max(Backend->GetMaxReadBytes(), 1u);
		std::vector<uint64> byPriority[platform::IoPriorityCount];
		for (const uint64 id : std::exchange(ReadyGroups, {}))
		{
			if (const SGroup* group = FindGroup(id); group != nullptr && group->State == EGroupState::Ready)
			{
				byPriority[static_cast<uint32>(group->IoPriority)].push_back(id);
			}
		}
		// Most urgent first.
		for (uint32 priority = platform::IoPriorityCount; priority-- > 0u;)
		{
			if (byPriority[priority].empty())
			{
				continue;
			}
			std::vector<platform::SIoRead> reads;
			std::vector<uint32> groupEnds;
			SIssuedBatch issued;
			issued.GroupIds = byPriority[priority];
			issued.Remaining = static_cast<uint32>(issued.GroupIds.size());
			groupEnds.reserve(issued.GroupIds.size());
			for (const uint64 id : issued.GroupIds)
			{
				SGroup& group = *FindGroup(id);
				group.FirstRead = static_cast<uint32>(reads.size());
				for (SChunkEntry& entry : group.Chunks)
				{
					if (entry.Handle == nullptr)
					{
						continue;
					}
					uint8* const destination = static_cast<uint8*>(entry.Destination.GetData());
					entry.ReadCount = 0u;
					for (uint32 done = 0u; done < entry.Location.StoredSize; ++entry.ReadCount)
					{
						const uint32 size = std::min(entry.Location.StoredSize - done, maxReadBytes);
						platform::SIoRead& read = reads.emplace_back();
						read.File = entry.Handle->File;
						read.Offset = entry.Location.Offset + done;
						read.Size = size;
						read.RawSize = size;   // the backend reads stored bytes (decision 14)
						read.Codec = platform::EIoCodec::None;
						read.Memory = destination + done;
						read.CancelTag = group.CancelTag;
						done += size;
					}
				}
				groupEnds.push_back(static_cast<uint32>(reads.size()));
				group.State = EGroupState::Issued;
				BytesInFlight += group.BytesToRead;
			}
			GroupsIssuedToBackend += issued.GroupIds.size();
			// A synchronous backend reports before Issue returns: the statuses wait in Posted until this batch is known.
			const platform::HIoBatch batch =
				Backend->Issue(reads, groupEnds, static_cast<platform::EIoPriority>(priority), *this);
			frt_assert(batch.IsValid() && !IssuedBatches.contains(batch.Value));
			for (const uint64 id : issued.GroupIds)
			{
				FindGroup(id)->BackendBatch = batch.Value;
			}
			IssuedBatches.insert_or_assign(batch.Value, std::move(issued));
		}
	}

	// Finishes the groups the sink has reported since the last call.
	void ProcessPosted ()
	{
		frt_assert(IsOwnerThread());
		std::vector<SPostedStatus> posted;
		{
			const std::lock_guard lock(PostMutex);
			posted.swap(Posted);
		}
		for (const SPostedStatus& report : posted)
		{
			const auto batch = IssuedBatches.find(report.Batch);
			if (batch == IssuedBatches.end() || report.Status.Group >= batch->second.GroupIds.size())
			{
				frt_assert(false);   // a backend reports only the groups of the batches it returned
				continue;
			}
			SGroup* group = FindGroup(batch->second.GroupIds[report.Status.Group]);
			if (group == nullptr || group->State != EGroupState::Issued || group->BackendBatch != report.Batch)
			{
				frt_assert(false);   // and each exactly once
				continue;
			}
			FString error;
			const bool bRefused = report.Status.bFailed && report.Status.bRefused;
			if (group->bCancelled)
			{
				error = "cancelled";
			}
			else if (bRefused)
			{
				error = FString::Format(
					"the {} I/O backend refused it, a read it never takes: {}", Backend->GetName(),
					DescribeFailedRead(*group, report.Status.FirstFailure));
			}
			else if (report.Status.bFailed)
			{
				error = DescribeFailedRead(*group, report.Status.FirstFailure);
			}
			FinishGroup(*group, report.Status.bFailed, group->bCancelled, std::move(error), bRefused);
			if (--batch->second.Remaining == 0u)
			{
				IssuedBatches.erase(batch);
			}
		}
	}

	[[nodiscard]] FString DescribeFailedRead (const SGroup& Group, uint32 FirstFailure) const
	{
		uint32 read = Group.FirstRead;
		for (const SChunkEntry& entry : Group.Chunks)
		{
			if (entry.Handle == nullptr)
			{
				continue;
			}
			if (FirstFailure - read < entry.ReadCount)   // unsigned: also false for a FirstFailure before this chunk's reads
			{
				const FString piece = entry.ReadCount > 1u
					? FString::Format(", its read {} of {}", FirstFailure - read + 1u, entry.ReadCount)
					: FString();
				return FString::Format(
					"reading {} from '{}' ({} bytes at offset {}{}) failed", DescribeChunk(entry.Id),
					entry.Handle->Path, entry.Location.StoredSize, entry.Location.Offset, piece);
			}
			read += entry.ReadCount;
		}
		return "a read failed";
	}

	// ---- the barrier and teardown ----

	void CancelAllGroups ()
	{
		std::vector<uint64> ids;
		ids.reserve(Groups.size());
		for (const auto& [id, group] : Groups)
		{
			ids.push_back(id);
		}
		std::sort(ids.begin(), ids.end());   // finish the unissued ones in the order they were issued
		for (const uint64 id : ids)
		{
			if (SGroup* group = FindGroup(id); group != nullptr)
			{
				CancelGroup(*group);
			}
		}
		for (std::deque<uint64>& queued : AdmitQueues)
		{
			queued.clear();   // every group waiting for places has finished
		}
	}

	// Every group issued to the backend reported: the CPU groups' statuses posted and the GPU batches' groups counted out.
	void WaitForEveryReport ()
	{
		std::unique_lock lock(PostMutex);
		const auto done = [this] () { return GroupsReported >= GroupsIssuedToBackend && GpuGroupsInFlight == 0u; };
		while (!done())
		{
			if (!PostedEvent.wait_for(lock, BarrierLogInterval, done))
			{
				log::Warning(
					LogCategory,
					"io: the barrier's drain still waits for {} group(s) and {} GPU write group(s) the {} backend has not "
					"reported",
					GroupsIssuedToBackend - std::min(GroupsReported, GroupsIssuedToBackend), GpuGroupsInFlight,
					Backend->GetName());
			}
		}
	}

	// The dispatcher goes: no open task may touch it or the backend afterwards (see the file comment).
	void AbandonOpenTasks ()
	{
		Link->Impl = nullptr;
		Pool->Cancel(OpenCancelGroup);
		for (auto& [id, handle] : Handles)
		{
			if (!handle->Task)
			{
				continue;
			}
			SOpenTask& task = *handle->Task;
			const std::lock_guard lock(task.Mutex);   // a work opening now finishes first
			task.bAbandoned = true;
			if (!task.bTaken && task.File.IsValid())
			{
				Backend->CloseFile(task.File);
				task.File = {};
			}
			task.bTaken = true;
		}
		for (auto& [id, handle] : Handles)
		{
			if (handle->State == EHandleState::Open)
			{
				Backend->CloseFile(handle->File);
			}
		}
		Handles.clear();
		ByIndex.clear();
		IdleList.clear();
		OpenCount = 0u;
	}

	// ---- open results ----


	/**
	 * An open task's completion: hands the opened file to the dispatcher when it runs (Deliver); when the pool destroys
	 * it unrun, closes the file and tells the dispatcher, which queues the open again for the groups still waiting. Both
	 * on the owner thread. Move-only; a moved-from result does nothing.
	 */
	class COpenResult
	{
	public:
		COpenResult (std::shared_ptr<SOpenTask> InTask, std::shared_ptr<SDispatcherLink> InLink) noexcept
			: Task(std::move(InTask))
			, Link(std::move(InLink))
		{}

		COpenResult (COpenResult&&) noexcept = default;
		COpenResult& operator= (COpenResult&&) = delete;
		COpenResult (const COpenResult&) = delete;
		COpenResult& operator= (const COpenResult&) = delete;

		~COpenResult ()
		{
			if (Task)
			{
				Discard();
			}
		}

		void Deliver ()
		{
			std::shared_ptr<SOpenTask> task = std::move(Task);
			platform::HIoFile file;
			FString path;
			FString error;
			double seconds = 0.0;
			{
				const std::lock_guard lock(task->Mutex);
				if (task->bTaken)
				{
					return;
				}
				task->bTaken = true;
				file = std::exchange(task->File, {});
				path = std::move(task->Path);
				error = std::move(task->Error);
				seconds = task->Seconds;
				if (!task->bWorkRan && error.IsEmpty())
				{
					error = "its open task never ran";
				}
			}
			if (Link->Impl != nullptr)
			{
				Link->Impl->OnOpened(*task, file, std::move(path), std::move(error), seconds);
			}
			else if (file.IsValid())
			{
				task->Backend->CloseFile(file);
			}
		}

	private:
		void Discard () noexcept
		{
			std::shared_ptr<SOpenTask> task = std::move(Task);
			platform::HIoFile file;
			{
				const std::lock_guard lock(task->Mutex);
				if (task->bTaken)
				{
					return;
				}
				task->bTaken = true;
				file = std::exchange(task->File, {});
			}
			if (file.IsValid())
			{
				task->Backend->CloseFile(file);
			}
			if (Link->Impl != nullptr)
			{
				Link->Impl->OnOpenDiscarded(*task);
			}
		}

		std::shared_ptr<SOpenTask> Task;
		std::shared_ptr<SDispatcherLink> Link;
	};
};


// ---------------- CIoBatch ----------------

CIoBatch::CIoBatch (std::unique_ptr<SImpl> InImpl) noexcept
	: Impl(std::move(InImpl))
{}

CIoBatch::CIoBatch (CIoBatch&& Other) noexcept = default;
CIoBatch& CIoBatch::operator= (CIoBatch&& Other) noexcept = default;
CIoBatch::~CIoBatch () = default;

void CIoBatch::Add (const SIoChunkId& Chunk, SAssetHeapBlock Destination, HAsset Slot, uint32 LoadEpoch)
{
	frt_assert(Impl != nullptr);   // not a moved-from batch
	if (Impl == nullptr)
	{
		return;
	}
	frt_assert(Impl->Dispatcher->IsOwnerThread());
	const SGroupKey key { Slot.Index, Slot.Generation, LoadEpoch };
	auto [it, bNew] = Impl->GroupByKey.try_emplace(key, static_cast<uint32>(Impl->Groups.size()));
	if (bNew)
	{
		SImpl::SPendingGroup& group = Impl->Groups.emplace_back();
		group.Slot = Slot;
		group.LoadEpoch = LoadEpoch;
	}
	Impl->Groups[it->second].Chunks.push_back(SImpl::SPendingChunk { Chunk, std::move(Destination) });
}

uint32 CIoBatch::Issue ()
{
	if (Impl == nullptr)
	{
		return 0u;
	}
	return Impl->Dispatcher->IssueBatch(*Impl);
}

uint32 CIoBatch::GetGroupCount () const noexcept
{
	return Impl != nullptr ? static_cast<uint32>(Impl->Groups.size()) : 0u;
}

bool CIoBatch::IsEmpty () const noexcept
{
	return GetGroupCount() == 0u;
}


// ---------------- CIoDispatcher ----------------

CIoDispatcher::CIoDispatcher (
	platform::IIoBackend& Backend,
	IChunkSource& Source,
	jobs::CWorkerPool& Pool,
	CAssetHeap* Heap)
	: Impl(std::make_unique<SImpl>())
{
	frt_assert(Pool.IsOwnerThread());   // the open tasks' completions run on the pool's owner: the dispatcher's owner
	Impl->Backend = &Backend;
	Impl->Source = &Source;
	Impl->Pool = &Pool;
	Impl->Heap = Heap != nullptr ? Heap : &CAssetHeap::Get();
	Impl->Link = std::make_shared<SDispatcherLink>();
	Impl->Link->Impl = Impl.get();
	Impl->OpenCancelGroup = Pool.CreateCancelGroup();
	// DirectStorage shares reading only, and DDC files are replaced and deleted while a dev host runs (the file comment).
	Impl->bCloseUnusedFiles =
		Backend.GetName() == FStringView("DirectStorage") && dynamic_cast<const CDdcChunkSource*>(&Source) != nullptr;
}

CIoDispatcher::~CIoDispatcher ()
{
	frt_assert(Impl->IsOwnerThread());
	// A group stays until its report was processed, so none left - and no GPU group counted in - means nothing in flight.
	if (!Impl->Groups.empty() || Impl->HasGpuGroupsInFlight())
	{
		DrainForBarrier();
	}
	Impl->PruneGpuBatches();
	frt_assert(Impl->GpuBatches.empty());
	Impl->Finished.clear();
	Impl->AbandonOpenTasks();
}

CIoBatch CIoDispatcher::NewBatch (ELoadPriority Priority)
{
	frt_assert(Impl->IsOwnerThread());
	auto batch = std::make_unique<CIoBatch::SImpl>();
	batch->Dispatcher = Impl.get();
	batch->Priority = Priority;
	return CIoBatch(std::move(batch));
}

bool CIoDispatcher::DoesChunkExist (const SIoChunkId& Id) const
{
	frt_assert(Impl->IsOwnerThread());
	SIoChunkLocation location;
	return Impl->Source->Resolve(Id, location);
}

uint64 CIoDispatcher::GetChunkSize (const SIoChunkId& Id) const
{
	frt_assert(Impl->IsOwnerThread());
	SIoChunkLocation location;
	return Impl->Source->Resolve(Id, location) ? location.StoredSize : 0u;
}

uint32 CIoDispatcher::GetChunkCount (SAssetId64 Asset) const
{
	frt_assert(Impl->IsOwnerThread());
	return Impl->Source->GetChunkCount(Asset);
}

bool CIoDispatcher::ResolveChunk (const SIoChunkId& Id, SIoChunkLocation& Out) const
{
	frt_assert(Impl->IsOwnerThread());
	return Impl->Source->Resolve(Id, Out);
}

void CIoDispatcher::CancelSlot (HAsset Slot, uint32 LoadEpoch)
{
	frt_assert(Impl->IsOwnerThread());
	const uint64 tag = MakeCancelTag(Slot, LoadEpoch);
	if (const auto tagged = Impl->GroupsByTag.find(tag); tagged != Impl->GroupsByTag.end())
	{
		for (const uint64 id : std::vector<uint64>(tagged->second))
		{
			if (SGroup* group = Impl->FindGroup(id); group != nullptr)
			{
				Impl->CancelGroup(*group);
			}
		}
	}
	Impl->Backend->Cancel(~0ull, tag);
}

void CIoDispatcher::CancelAll ()
{
	frt_assert(Impl->IsOwnerThread());
	Impl->CancelAllGroups();
	Impl->Backend->Cancel(0u, 0u);
}

uint32 CIoDispatcher::DrainCompletions (TFunctionRef<void(SIoGroupResult&)> OnGroup)
{
	frt_assert(Impl->IsOwnerThread());
	Impl->PruneGpuBatches();
	Impl->ServiceOpens();
	Impl->FlushReady();
	Impl->ProcessPosted();
	// The groups just finished may have left files idle: a queued open takes such a place now, not a pump later (nothing
	// else would wake an owner that waits for it).
	Impl->ServiceOpens();
	std::deque<SIoGroupResult> results = std::exchange(Impl->Finished, {});
	for (SIoGroupResult& result : results)
	{
		OnGroup(result);
	}
	return static_cast<uint32>(results.size());
}

void CIoDispatcher::DrainForBarrier ()
{
	frt_assert(Impl->IsOwnerThread());
	CancelAll();
	// Open tasks not started yet are dropped (their groups are finished already); one running finishes, and its
	// completion is discarded, which closes its file.
	Impl->Pool->Cancel(Impl->OpenCancelGroup);
	Impl->WaitForEveryReport();
	Impl->ProcessPosted();
	Impl->PruneGpuBatches();
}

void CIoDispatcher::CloseFile (uint32 FileIndex)
{
	frt_assert(Impl->IsOwnerThread());
	const auto it = Impl->ByIndex.find(FileIndex);
	if (it == Impl->ByIndex.end())
	{
		return;
	}
	SFileHandle& handle = *it->second;
	Impl->Detach(handle);
	if (handle.State == EHandleState::Open && handle.GroupsUsing == 0u)
	{
		Impl->CloseAndDestroy(handle);
	}
	// Otherwise it closes once the last group reading it has reported (OnHandleUnused), or once its open finishes.
}

bool CIoDispatcher::IsIdle () const
{
	frt_assert(Impl->IsOwnerThread());
	if (!Impl->Groups.empty() || !Impl->Finished.empty())
	{
		return false;
	}
	const std::lock_guard lock(Impl->PostMutex);
	return Impl->Posted.empty() && Impl->GpuGroupsInFlight == 0u;
}

SIoDispatcherStats CIoDispatcher::GetStats () const
{
	frt_assert(Impl->IsOwnerThread());
	SIoDispatcherStats stats = Impl->Stats;
	{
		// GPU write groups are in flight too (IssueGpuWrites), from their issue until the backend reported them.
		const std::lock_guard lock(Impl->PostMutex);
		stats.GroupsInFlight = static_cast<uint32>(Impl->Groups.size()) + Impl->GpuGroupsInFlight;
	}
	stats.BytesInFlight = Impl->BytesInFlight;
	uint32 open = 0u;
	for (const auto& [id, handle] : Impl->Handles)
	{
		open += handle->State == EHandleState::Open ? 1u : 0u;
	}
	stats.FilesOpen = open;
	return stats;
}

platform::IIoBackend& CIoDispatcher::GetBackend () const noexcept
{
	return *Impl->Backend;
}

IChunkSource& CIoDispatcher::GetSource () const noexcept
{
	return *Impl->Source;
}

// GPU writes (IoTypes.h; M8 decisions 3, 9, 17; see the file comment).
platform::HIoBatch CIoDispatcher::IssueGpuWrites (
	std::span<const platform::SIoRead> Writes,
	std::span<const uint32> GroupEnds,
	ELoadPriority Priority,
	platform::IIoCompletionSink& Sink)
{
	frt_assert(Impl->IsOwnerThread());
	Impl->PruneGpuBatches();
	if (GroupEnds.empty())
	{
		return {};
	}
	// Never split and never asserted: the backend refuses a write it cannot take in one request (bRefused), and the load
	// fails at once (decision 17). This line says why, which the status cannot.
	const uint32 maxBytes = Impl->Backend->GetMaxReadBytes();
	uint32 group = 0u;
	for (uint32 index = 0u; index < Writes.size(); ++index)
	{
		while (group + 1u < GroupEnds.size() && GroupEnds[group] <= index)
		{
			++group;
		}
		if (Writes[index].Size > maxBytes)
		{
			log::Warning(
				LogCategory,
				"io: GPU {} write {} of group {} is {} bytes, more than the {} backend takes in one request ({} bytes; "
				"DirectStorage's is the smaller of 16 MiB and [Assets] IoStagingMB): refused, never split",
				Writes[index].SubresourceCount == 0u ? "buffer" : "texture", index, group, Writes[index].Size,
				Impl->Backend->GetName(), maxBytes);
		}
	}
	auto owned = std::make_unique<SImpl::SGpuBatch>();
	SImpl::SGpuBatch& batch = *owned;
	batch.Owner = Impl.get();
	batch.Sink = &Sink;
	batch.Unreported = static_cast<uint32>(GroupEnds.size());
	{
		// Counted in before the backend has it: a synchronous backend reports inside Issue.
		const std::lock_guard lock(Impl->PostMutex);
		Impl->GpuGroupsInFlight += batch.Unreported;
		Impl->GpuBatches.push_back(std::move(owned));
	}
	const platform::HIoBatch handle = Impl->Backend->Issue(Writes, GroupEnds, ToIoPriority(Priority), batch);
	if (handle.IsValid())
	{
		frt_assert(Impl->GpuBatchIds.empty() || Impl->GpuBatchIds.back() < handle.Value);   // a backend's batch ids only grow
		Impl->GpuBatchIds.push_back(handle.Value);
		if (Impl->GpuBatchIds.size() > KeptGpuBatches)
		{
			Impl->GpuBatchIds.pop_front();
		}
	}
	return handle;
}

bool CIoDispatcher::GetGpuFence (platform::HIoBatch Batch, platform::SNativeFence& Out) const
{
	frt_assert(Impl->IsOwnerThread());
	Out = platform::SNativeFence {};
	const std::deque<uint64>& ids = Impl->GpuBatchIds;
	if (!Batch.IsValid() || !std::binary_search(ids.begin(), ids.end(), Batch.Value))
	{
		return false;   // no GPU batch of this dispatcher's (or one too old)
	}
	return Impl->Backend->GetGpuFence(Batch, Out);
}
}
