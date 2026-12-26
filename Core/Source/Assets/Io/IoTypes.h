#pragma once

#include <functional>
#include <memory>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/Io/ChunkCodec.h"
#include "Assets/Runtime/AssetHandle.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Runtime/Priorities.h"
#include "Containers/String.h"
#include "Functional/FunctionRef.h"
#include "Hash/StableHash.h"
#include "Platform/IoBackend.h"


namespace frt::jobs
{
class CWorkerPool;
}


/**
 * Chunks and the I/O dispatcher (AssetManager-Design §8.6 as amended by M6 decisions 14, 16, 36; pieces A6, I6).
 *
 * A chunk is one stored value of one asset: its Header (index 0) and its bulk values after it, in the order the builder
 * wrote them (SBuildOutputs). An IChunkSource turns a chunk id into a location - a file range with its codec, or a block
 * already in memory - by a pure lookup that never builds, searches or parses: CDdcChunkSource (DDC values, dev,
 * Assets/Io/DdcChunkSource.h), CLooseChunkSource (a loose cook, decision 33) and, from M12, CPakChunkSource. One source per
 * process.
 *
 * CIoDispatcher (owner: the main thread) turns batches of chunk reads into backend reads. A batch holds one group per
 * asset (an HAsset with the LoadEpoch of its load), headers first. Files are opened by worker open tasks at the request's
 * priority through one LRU of open files (MaxOpenFiles, keyed by file index), which closes only files with no read in
 * flight; an open task's result is an RAII handle that closes its file if its completion is discarded. A location with
 * a non-null Memory (a transient build's output) completes its group at once by adopting the block as its destination
 * (one more reference, no copy, no backend). Completions go through an MPSC queue the owner empties with
 * DrainCompletions; the backend's sink posts there and then calls CWorkerPool::NotifyExternal (decision 53). A
 * destination block stays the dispatcher's until its group reported, cancelled or not. Cancels address one slot's load
 * (CancelSlot: the backend's Cancel(~0ull, tag)) or everything (CancelAll: Cancel(0, 0)), never a batch: one request's
 * batch holds slots other requests pin too (V17). A6 implements it (Assets/Io/IoDispatcher.cpp).
 */
namespace frt::assets
{
// What a chunk holds; the dispatcher reads headers first. A hint for ordering and statistics: a chunk source looks a
// chunk up by (asset, index) alone.
enum class EIoChunkKind : uint8
{
	Header,         // index 0: the cooked header, a data asset's or table's payload inline (decision 33)
	Bulk,           // a required bulk value (raw bytes, mesh streams, mips)
	OptionalBulk,   // a streamable value (high mips, M13)
	Shader,
	Raw,
};


/**
 * A chunk's id, 12 bytes like UE's FIoChunkId: the asset's SAssetId64 (as two 32-bit halves, so the struct packs to 12
 * bytes with 4-byte alignment), the value index within the asset (Header = 0, then the builder's other values in order)
 * and the kind hint. Identity is (asset, index) alone: operator== and std::hash ignore Kind and Reserved, so a table
 * keyed by SIoChunkId finds a chunk whatever kind the asker assumed (the loader knows an asset's chunk count, not each
 * chunk's kind - frt.Raw's Data may be cooked Bulk or Raw).
 */
struct SIoChunkId
{
	uint32 AssetIdLow = 0u;
	uint32 AssetIdHigh = 0u;
	uint16 Index = 0u;
	EIoChunkKind Kind = EIoChunkKind::Header;
	uint8 Reserved = 0u;

	[[nodiscard]] static constexpr SIoChunkId Make (SAssetId64 Asset, uint16 Index, EIoChunkKind Kind) noexcept
	{
		return SIoChunkId {
			static_cast<uint32>(Asset.Value), static_cast<uint32>(Asset.Value >> 32u), Index, Kind, 0u
		};
	}

	[[nodiscard]] constexpr SAssetId64 GetAssetId () const noexcept
	{
		return SAssetId64 { (static_cast<uint64>(AssetIdHigh) << 32u) | AssetIdLow };
	}

	// The same chunk: the same asset and index, whatever the kind hint says.
	[[nodiscard]] constexpr bool operator== (const SIoChunkId& Other) const noexcept
	{
		return AssetIdLow == Other.AssetIdLow && AssetIdHigh == Other.AssetIdHigh && Index == Other.Index;
	}
};


static_assert(sizeof(SIoChunkId) == 12u && alignof(SIoChunkId) == 4u);

// The file index of a location that is no file (a block in memory).
inline constexpr uint32 InvalidIoFileIndex = ~0u;


/**
 * Where a chunk's bytes are. A file location names its source's file by index (IChunkSource::OpenFile gives the path),
 * the range of its stored bytes and how they decode: Codec None (StoredSize == RawSize) or Zstd (one frame, decompressed
 * by the decoder on a worker, decision 14), RawHash the BLAKE3-160 of the raw bytes (verified in Debug and Development).
 * A memory location (Memory non-null, FileIndex InvalidIoFileIndex) is a transient build's output: Memory holds the raw
 * bytes (Codec None, StoredSize == RawSize == Memory.GetSize()), RawHash is zero and nothing verifies it, since the
 * bytes never left memory.
 */
struct SIoChunkLocation
{
	uint32 FileIndex = InvalidIoFileIndex;
	uint64 Offset = 0u;
	uint32 StoredSize = 0u;
	uint32 RawSize = 0u;
	EChunkCodec Codec = EChunkCodec::None;
	hash::SContentHash RawHash;
	SAssetHeapBlock Memory;

	[[nodiscard]] bool IsMemory () const noexcept { return Memory.IsValid(); }
};


/**
 * A chunk source (see the comment above). Resolve is a pure lookup on the dispatcher's owner thread (the main thread);
 * OpenFile gives the absolute path of a file index on any thread (the dispatcher's open tasks run on workers);
 * GetChunkCount tells the loader how many chunks an asset has (0: none known), on the owner thread.
 */
class IChunkSource
{
public:
	virtual ~IChunkSource () = default;

	[[nodiscard]] virtual bool Resolve (const SIoChunkId& Id, SIoChunkLocation& Out) const = 0;
	// The absolute UTF-8 path the dispatcher's open task opens for FileIndex; false for an index the source never gave.
	[[nodiscard]] virtual bool OpenFile (uint32 FileIndex, FString& OutPath) const = 0;
	[[nodiscard]] virtual uint32 GetChunkCount (SAssetId64 Asset) const = 0;
};


// One chunk of a finished group: its destination block (the stored bytes, or a memory location's block adopted) and
// what the decoder needs to turn them into raw bytes and check them.
struct SIoChunkResult
{
	SIoChunkId Chunk;
	SAssetHeapBlock Block;
	uint32 StoredSize = 0u;
	uint32 RawSize = 0u;
	EChunkCodec Codec = EChunkCodec::None;
	hash::SContentHash RawHash;   // zero for a memory location
	bool bFromMemory = false;
};


/**
 * One finished group, as DrainCompletions hands it to the owner. Slot and LoadEpoch are the tags it was added with: the
 * owner discards a result whose tags no longer match its slot (the blocks die with it). bFailed: a chunk did not resolve,
 * its file did not open, a read failed or was cancelled (Error says which); under CDdcChunkSource that is a DDC miss,
 * never a load failure (decision 36), unless bRefused: the backend refused a read it will never accept (a destination or
 * codec it does not take, platform::SIoGroupStatus::bRefused), which fails the load at once, LOAD001 in dev and LOAD003 in
 * a package (M8 decision 17). Chunks in the order they were added.
 */
struct SIoGroupResult
{
	HAsset Slot;
	uint32 LoadEpoch = 0u;
	bool bFailed = false;
	bool bCancelled = false;
	bool bRefused = false;
	FString Error;
	std::vector<SIoChunkResult> Chunks;
};


struct SIoDispatcherStats
{
	uint64 BatchesIssued = 0u;
	uint64 GroupsIssued = 0u;
	uint64 GroupsFailed = 0u;
	uint64 GroupsFromMemory = 0u;   // completed at once from memory locations
	uint64 StaleResults = 0u;       // handed back and discarded by the owner (counted by the owner's calls)
	uint64 BytesRead = 0u;
	uint32 GroupsInFlight = 0u;   // now
	uint64 BytesInFlight = 0u;    // now
	uint32 FilesOpen = 0u;        // now, in the LRU
	uint64 FilesOpened = 0u;
	uint64 OpenTasks = 0u;
	double OpenTaskSeconds = 0.0;   // the open tasks' total time
};


class CIoDispatcher;


/**
 * One batch being built (CIoDispatcher::NewBatch). Move-only; destroying a batch that was not issued drops it. Owner
 * thread.
 */
class FRT_CORE_API CIoBatch
{
public:
	CIoBatch (CIoBatch&& Other) noexcept;
	CIoBatch& operator= (CIoBatch&& Other) noexcept;
	~CIoBatch ();

	CIoBatch (const CIoBatch&) = delete;
	CIoBatch& operator= (const CIoBatch&) = delete;

	/**
	 * Adds one chunk to Slot's group: the chunks added with one (Slot, LoadEpoch) form one group, one asset's reads, so
	 * add an asset's chunks together, its Header first. Destination receives the stored bytes; an empty Destination makes
	 * the dispatcher allocate StoredSize bytes (EAssetHeapClass::Io). A memory location ignores Destination and adopts
	 * its own block. A chunk that does not resolve fails its group when issued.
	 */
	void Add (const SIoChunkId& Chunk, SAssetHeapBlock Destination, HAsset Slot, uint32 LoadEpoch);

	// Issues the batch and leaves it empty; returns its number of groups. Memory groups complete at once (the next
	// DrainCompletions hands them out), file groups once their open tasks and reads have finished.
	uint32 Issue ();

	[[nodiscard]] uint32 GetGroupCount () const noexcept;
	[[nodiscard]] bool IsEmpty () const noexcept;

	struct SImpl;

private:
	friend class CIoDispatcher;
	explicit CIoBatch (std::unique_ptr<SImpl> InImpl) noexcept;

	std::unique_ptr<SImpl> Impl;
};


class FRT_CORE_API CIoDispatcher final
{
public:
	// The open-file LRU's size (§8.6), shared by every backend: no backend caches files of its own.
	static constexpr uint32 MaxOpenFiles = 64u;

	// Backend, Source and Pool outlive the dispatcher. Pool runs the open tasks; its NotifyExternal wakes the owner when
	// a group arrives (decision 53). Heap: the destinations the dispatcher allocates (null: CAssetHeap::Get()).
	CIoDispatcher (
		platform::IIoBackend& Backend,
		IChunkSource& Source,
		jobs::CWorkerPool& Pool,
		CAssetHeap* Heap = nullptr);
	// DrainForBarrier first: no group may outlive the dispatcher.
	~CIoDispatcher ();

	CIoDispatcher (const CIoDispatcher&) = delete;
	CIoDispatcher& operator= (const CIoDispatcher&) = delete;

	[[nodiscard]] CIoBatch NewBatch (ELoadPriority Priority);

	// Through the source, no I/O.
	[[nodiscard]] bool DoesChunkExist (const SIoChunkId& Id) const;
	// The chunk's stored bytes (what a destination needs); 0 when it does not resolve.
	[[nodiscard]] uint64 GetChunkSize (const SIoChunkId& Id) const;
	[[nodiscard]] uint32 GetChunkCount (SAssetId64 Asset) const;
	// Where the chunk is now (its raw hash and size included); false when it does not resolve. The streamable manager's
	// reload cutoff compares a published value with the one a slot's payload was decoded from (M9a amendment G4).
	[[nodiscard]] bool ResolveChunk (const SIoChunkId& Id, SIoChunkLocation& Out) const;

	// Cancels the reads of one slot's load (the backend's Cancel(~0ull, (LoadEpoch << 32) | Slot.Index)); its groups
	// report failed and cancelled. Other slots of the same batches are unaffected.
	void CancelSlot (HAsset Slot, uint32 LoadEpoch);
	// Cancels every read in flight (Cancel(0, 0)).
	void CancelAll ();

	// Owner thread: hands every group that has finished since the last call to OnGroup, in arrival order, and returns
	// how many. OnGroup may move the blocks out of the result.
	uint32 DrainCompletions (TFunctionRef<void(SIoGroupResult&)> OnGroup);
	// The barrier's drain (§6.7): CancelAll, then waits on the backend until every issued group has reported; their
	// results wait for DrainCompletions. Owner thread.
	void DrainForBarrier ();

	// Closes the file of FileIndex once every group reading it has reported (the build service calls it before
	// CDerivedDataCache::DeleteRecord, decision 36); a later read opens it again.
	void CloseFile (uint32 FileIndex);

	/**
	 * GPU writes from memory (M8 decisions 3, 9, 17; M9a decision 27; the GPU pools' one door to the backend: a pool never
	 * calls the backend itself). Writes are memory-source GPU-destination reads (platform::IoBackend.h "GPU destinations":
	 * SourceMemory set, File invalid, NativeResource set; a texture write has SubresourceCount > 0 and, for a band,
	 * RegionTop / RegionBottom; a buffer write, from M9a, SubresourceCount 0, BufferOffset and Size), grouped by GroupEnds as
	 * Issue groups reads (one group per texture or mesh), at Priority, with their CancelTags; no chunk resolution, and never
	 * split by the dispatcher: a write larger than the backend's GetMaxReadBytes() is refused, so a caller splits a buffer
	 * stream into writes of at most that size itself. The dispatcher wraps Sink: it counts the
	 * batch's groups in flight, so IsIdle, DrainForBarrier, CancelAll and the destructor reach GPU batches too, then forwards
	 * each status (bRefused included) to Sink on the I/O thread. Sink must outlive the batch's last report. The batch's
	 * handle; owner thread.
	 */
	platform::HIoBatch IssueGpuWrites (
		std::span<const platform::SIoRead> Writes,
		std::span<const uint32> GroupEnds,
		ELoadPriority Priority,
		platform::IIoCompletionSink& Sink);
	// The fence the direct queue waits on before using Batch's resources (the backend's GetGpuFence): false for a batch
	// that is no GPU batch of this dispatcher.
	[[nodiscard]] bool GetGpuFence (platform::HIoBatch Batch, platform::SNativeFence& Out) const;

	// Nothing in flight and no result waiting for DrainCompletions.
	[[nodiscard]] bool IsIdle () const;
	[[nodiscard]] SIoDispatcherStats GetStats () const;

	[[nodiscard]] platform::IIoBackend& GetBackend () const noexcept;
	[[nodiscard]] IChunkSource& GetSource () const noexcept;

	struct SImpl;

private:
	std::unique_ptr<SImpl> Impl;
};
}


// Over (asset, index), as operator== compares: the kind hint is not part of a chunk's identity.
template <>
struct std::hash<frt::assets::SIoChunkId>
{
	size_t operator() (const frt::assets::SIoChunkId& Id) const noexcept
	{
		const uint64 asset = Id.GetAssetId().Value;
		return static_cast<size_t>((asset ^ (asset >> 29u)) * 0x9E3779B97F4A7C15ull + static_cast<uint64>(Id.Index));
	}
};
