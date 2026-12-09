#pragma once

#include <memory>
#include <span>

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/String.h"


/**
 * The platform I/O backend (AssetManager-Design §8.6, §8.15; M6 decisions 13, 14, 16): reads byte ranges of files into
 * CPU memory (and, from M8, into GPU resources) and knows nothing about assets. CIoDispatcher (Assets/Io/IoTypes.h) turns
 * chunk ids into these reads through the process's one chunk source.
 *
 * Implementations: platform::CBlockingIoBackend (Platform/BlockingIoBackend.h, platform-neutral, synchronous: AssetTool,
 * the cooker, Core-Test), CDirectStorageIoBackend (Platform/Windows/DirectStorageIoBackend.cpp, the game and editor
 * hosts) and Core-Test's CFakeIoBackend. One backend per process. No Win32, D3D12 or DirectStorage type appears here.
 *
 * Batches and groups. Issue takes one batch of reads split into groups by GroupEnds: a group is one asset's reads, and
 * each group gets its own status (DirectStorage: its own status-array entry), so a failure is reported per asset. Every
 * group of a batch is reported to the sink exactly once, in one or several calls, in any order; the backend touches
 * nothing of the batch after its last group was reported. The CPU destination of a read belongs to the caller's request
 * until its group is reported, cancelled or not: a cancelled read may still land, but before its group's status.
 *
 * Cancel tags. SIoRead::CancelTag = (LoadEpoch << 32) | slot index is the only cancel key. Cancel(Mask, Value) reaches
 * every read in flight whose (CancelTag & Mask) == Value, on every queue: Cancel(~0ull, Tag) one slot's reads, Cancel(0,
 * 0) everything (the barrier's drain). A cancelled read's group fails, unless already decided (a backend decides a group
 * just before reporting it, so a Cancel in that window leaves it as decided), with SIoGroupStatus::bCancelled when
 * nothing else failed it; the others of its batch are unaffected.
 *
 * Codecs (decision 14). A backend reads stored bytes. EIoCodec is the backend's own codec: None, or GDeflate (refused
 * until M12's paks). zstd chunks are decompressed by the decoder on a worker, never by a backend.
 *
 * Threads. OpenFile is synchronous and runs on workers (the dispatcher's open tasks), never on the main thread or the I/O
 * thread; Issue, Cancel and AttachGpuDevice run on the dispatcher's owner (the main thread); CloseFile on any thread once
 * no read of the file is in flight; GetStats, GetName and GetMaxReadBytes on any thread. The sink is called on the
 * backend's I/O thread (CBlockingIoBackend: on the calling thread, before Issue returns) and only posts, but for one
 * exception (IIoCompletionSink).
 *
 * Read sizes. A read is at most the backend's GetMaxReadBytes(): MaxIoRequestBytes, or less where the backend holds less
 * (DirectStorage: its staging buffer). A longer read fails its group, so the dispatcher splits a longer chunk into
 * consecutive reads of at most that size, all in the chunk's group.
 *
 * GPU destinations (AssetManager-Design §8.6, §15 I25; M8 decisions 3, 6, 9, 17; M9a decision 27). From M8 a batch may
 * write GPU resources from memory: each read has SourceMemory set (File invalid) and NativeResource set, a resource the
 * caller created in COMMON (DirectStorage's destination rule) on the device AttachGpuDevice gave. A texture write names
 * SubresourceCount > 0 subresources from FirstSubresource (DirectStorage's MULTIPLE_SUBRESOURCES_RANGE: one mip, or a tail's
 * range), or, with RegionBottom > RegionTop, the rows [RegionTop, RegionBottom) of the one subresource FirstSubresource
 * (TEXTURE_REGION: a band of a mip), and its Size is that range's GetCopyableFootprints total (the last row unpadded). From
 * M9a a buffer write - SubresourceCount 0: Size bytes at BufferOffset of a buffer resource (DirectStorage's
 * DESTINATION_BUFFER) - is accepted by a backend with a device (CDirectStorageIoBackend from M9a's piece D9; CBlockingIoBackend
 * never). File-source GPU reads come with M12's paks; the GPU queues are memory-source queues, one per priority used, created
 * on the first GPU batch, and a batch may mix texture and buffer writes. A GPU write is never split by a backend or the
 * dispatcher: one larger than GetMaxReadBytes() is refused, and a buffer stream larger than that is split by its caller
 * into writes at increasing BufferOffset (the GpuGeometry pool, all in one group). A refusal - a GPU destination on a
 * backend without a device or with none at all (CBlockingIoBackend), a file source with a GPU destination, a backend codec
 * it does not take, a write larger than GetMaxReadBytes(), and for a buffer write a size of 0 (an invalid request would
 * poison every later GPU write of the backend's factory), an end past the buffer's or a resource that is no buffer - is
 * SIoGroupStatus::bRefused, which the loader fails at once (decision 17) instead of treating as a DDC miss.
 *
 * The GPU-batch contract (decision 9): a batch with a GPU destination is reported - every group of it - only once the
 * backend's fence for that batch has reached the batch's value (DirectStorage orders neither the fence's signal nor a set
 * event after the other, so the backend waits for the event and checks the fence's completed value), so a reported GPU
 * batch's bytes are in its resources and GetGpuFence names a fence already reached; the renderer still queues a wait on it
 * (IGpuBackend::QueueWaitExternal) before the direct queue reads them, which orders the queues for the GPU. A removed
 * device fails the batch's groups.
 */
namespace frt::platform
{
// One DirectStorage queue per priority; ELoadPriority Background..Critical maps onto these (Assets/Runtime/Priorities.h).
enum class EIoPriority : uint8
{
	Low,
	Normal,
	High,
	Realtime,
};

inline constexpr uint32 IoPriorityCount = 4u;

// The largest stored size of one read: the pak format's MaxRequestBytes (§8.6 "Set-up and limits", §11.4). A backend
// may take less (IIoBackend::GetMaxReadBytes).
inline constexpr uint32 MaxIoRequestBytes = 16u << 20u;

// How long a backend's OpenFile retries an open that another handle refuses for now (M8 XF5). Windows refuses one with a
// sharing violation while a handle with delete access is open on the file: a DDC writer's rename handle (it names the file
// after its rename until it closes) or RemoveFile's handle, which DirectStorage refuses because it shares reading only. A
// byte-range lock refuses one too, and so does a delete that is pending, which answers access denied. Each of these
// windows is one call long, so the backend sleeps 1, 2, 4 ... ms (at most IoOpenRetryMaxSleepMs each) and tries again,
// until the open succeeds or this many milliseconds of wall time have passed since the first try. Past that, the open
// fails as it did before this retry existed, and the load counts a failed read: decision 36's miss. A missing file is a
// miss at once. Nothing else is retried.
inline constexpr uint32 IoOpenRetryBudgetMs = 100u;
inline constexpr uint32 IoOpenRetryMaxSleepMs = 20u;

// The backend's codec. zstd is not one: the decoder decompresses it (decision 14).
enum class EIoCodec : uint8
{
	None,
	GDeflate,   // M12: GPU bulk in paks; until then every backend refuses it (bRefused: the load fails, M8 decision 17)
};

// An open file of a backend. Opaque; 0 is none.
struct HIoFile
{
	uint64 Value = 0u;

	[[nodiscard]] constexpr bool IsValid () const noexcept { return Value != 0u; }
	constexpr bool operator== (const HIoFile&) const noexcept = default;
};

// One issued batch. Opaque, unique within the backend's lifetime; 0 is none.
struct HIoBatch
{
	uint64 Value = 0u;

	[[nodiscard]] constexpr bool IsValid () const noexcept { return Value != 0u; }
	constexpr bool operator== (const HIoBatch&) const noexcept = default;
};

// One read: Size at most the backend's GetMaxReadBytes() (§8.6 "Set-up and limits"); with a backend codec (M12),
// independently decodable.
struct SIoRead
{
	HIoFile File;                        // file source
	uint64 Offset = 0u;                  // in the file; 64-bit, no 2 GB cap
	const void* SourceMemory = nullptr;  // memory source of a GPU write (M8 decision 3), alive until its group is reported;
	                                     // null for a file read
	uint32 Size = 0u;                    // stored bytes to read
	uint32 RawSize = 0u;                 // bytes after the backend's codec; equals Size with EIoCodec::None
	EIoCodec Codec = EIoCodec::None;
	void* Memory = nullptr;              // CPU destination of RawSize bytes (a CAssetHeap block), or
	void* NativeResource = nullptr;      // GPU destination, a resource created in COMMON (see "GPU destinations")
	uint64 BufferOffset = 0u;            // GPU destination: offset in a buffer
	uint16 FirstSubresource = 0u;        // GPU destination: texture subresources
	uint16 SubresourceCount = 0u;
	uint32 RegionTop = 0u;               // a texture write's rows [RegionTop, RegionBottom) of subresource FirstSubresource
	uint32 RegionBottom = 0u;            // (a band, M8 decision 23); 0 / 0: whole subresources (see "GPU destinations")
	uint64 CancelTag = 0u;               // (LoadEpoch << 32) | slot index: the only cancel key
};

// The status of one group of a batch. Group indexes the batch's GroupEnds; FirstFailure is the index into the batch's
// Reads of the group's first failed read (a missing file, a short read, a refused destination or codec, a cancel),
// meaningful only when bFailed. bRefused (with bFailed): the backend will never accept that read - a destination or codec
// it does not take, a GPU write too large to stage (M8 decision 17) - so retrying it is pointless and the load fails.
// bCancelled (with bFailed, never with bRefused): a Cancel reached the group and nothing else failed it, so the same
// reads issued again may succeed - the GpuTextures pool re-queues a texture whose write the barrier's CancelAll
// cancelled, its blocks kept, where a failed or refused write fails the texture (M8 decisions 3 and 7). Its limit: a
// backend that has one status for a whole group, as DirectStorage has for a group of file reads, may say bCancelled for a
// cancelled group whose other read also failed, when that status reads as the cancel's (an undocumented choice of which
// read's result the status keeps). A consumer that re-queues on bCancelled then fails that load on the retry: the cost is
// one extra attempt.
struct SIoGroupStatus
{
	uint32 Group = 0u;
	bool bFailed = false;
	uint32 FirstFailure = 0u;
	bool bRefused = false;     // after FirstFailure, so the positional initializers { Group, bFailed, FirstFailure } keep
	                           // their meaning
	bool bCancelled = false;   // last, so { Group, bFailed, FirstFailure, bRefused } keep theirs
};

/**
 * Where a backend reports finished groups. Called on the backend's I/O thread (CBlockingIoBackend: the calling thread,
 * before Issue returns), one or more times per batch, each group exactly once. An implementation only posts - it copies
 * the statuses into its owner's queue and wakes the owner (CWorkerPool::NotifyExternal, decision 53) - and never
 * decodes, allocates payloads, issues I/O or waits. The one exception: a GPU pool's batch whose pool went with it in
 * flight (the GpuGeometry and GpuTexture pools' LeakInFlight) owns the sources it writes from, and its sink frees them
 * at its last report, on this thread - the backend touches nothing of a batch once it reported its last group, and an
 * asset heap block may be freed on any thread.
 */
class IIoCompletionSink
{
public:
	virtual void OnGroupsComplete (HIoBatch Batch, std::span<const SIoGroupStatus> Groups) = 0;

protected:
	~IIoCompletionSink () = default;
};

// The fence the direct queue waits on before using a GPU destination (M8). Opaque native objects.
struct SNativeFence
{
	void* Fence = nullptr;   // ID3D12Fence* on D3D12
	uint64 Value = 0u;
};

// What a backend did since it was created. Counts at the moment of the call where so marked.
struct SIoBackendStats
{
	uint64 FilesOpened = 0u;
	uint64 FilesOpen = 0u;       // now
	uint64 OpenFailures = 0u;
	uint64 BatchesIssued = 0u;
	uint64 ReadsIssued = 0u;
	uint64 BytesRead = 0u;       // stored bytes of reads that succeeded
	uint64 GroupsFailed = 0u;
	uint64 CancelCalls = 0u;
	uint32 ReadsInFlight = 0u;   // now
	uint32 GroupsInFlight = 0u;  // now
};

// How a host's backend is configured (CAssetStage reads the [Assets] keys, decision 38).
struct SIoBackendDesc
{
	bool bDevHost = false;                   // editor and dev Launcher: DirectStorage's ForceFileBuffering + DisableBypassIO
	bool bDisableGpuDecompression = false;   // [Assets] GpuDecompression=Off
	uint32 StagingMB = 128u;                 // [Assets] IoStagingMB
};

class IIoBackend
{
public:
	virtual ~IIoBackend () = default;

	// "Blocking", "DirectStorage", "Fake": what the stage's start-up line names (`[assets] stage: backend=...`).
	[[nodiscard]] virtual FStringView GetName () const noexcept = 0;

	// The largest Size of one read this backend takes (see "Read sizes" above): MaxIoRequestBytes unless the backend
	// holds less. Any thread.
	[[nodiscard]] virtual uint32 GetMaxReadBytes () const { return MaxIoRequestBytes; }

	// Synchronous; a worker's open task, never the main thread or the I/O thread. Path is absolute, UTF-8. Invalid on
	// failure, with the reason in OutError when given. An open another handle refuses for now (a sharing violation, a
	// byte-range lock, a pending delete) is tried again for up to IoOpenRetryBudgetMs before it fails.
	virtual HIoFile OpenFile (FStringView Path, FString* OutError = nullptr) = 0;
	// Only once no read of File is in flight (the dispatcher's LRU guarantees it). Any thread.
	virtual void CloseFile (HIoFile File) = 0;

	// The renderer's device (decision 10): ID3D12Device* on D3D12, null to detach. CPU destinations need none; the
	// memory-source GPU-destination queues are created on it at the first GPU batch (M8 decisions 3, 9), and a detach
	// destroys them only after their last batch was reported (M8 decision 16).
	virtual void AttachGpuDevice (void* NativeDevice) = 0;

	/**
	 * Issues Reads as one batch at Priority. GroupEnds holds each group's exclusive end index into Reads, strictly
	 * ascending, the last equal to Reads.size(); a group is one asset's reads. Non-blocking for an asynchronous backend
	 * (DirectStorage enqueues on its I/O thread); CBlockingIoBackend reads everything and reports every group to Sink
	 * before it returns. Reads and GroupEnds are copied; Sink must outlive the batch's last report. The dispatcher's
	 * owner thread.
	 */
	virtual HIoBatch Issue (std::span<const SIoRead> Reads, std::span<const uint32> GroupEnds, EIoPriority Priority,
		IIoCompletionSink& Sink) = 0;

	// Cancels every read in flight whose (CancelTag & TagMask) == TagValue, on every queue (see the comment above).
	virtual void Cancel (uint64 TagMask, uint64 TagValue) = 0;

	// What the direct queue Waits on before using Batch's GPU destinations (M8 decisions 6, 9): the batch's fence and
	// value, already reached once the batch is reported (see "The GPU-batch contract") and still given after that report,
	// when the GpuTextures pool publishes, a few frames later at most. Not forever: the DirectStorage backend keeps the
	// fences of its latest 4096 reported GPU batches (KeptGpuFences) and drops all of them when its GPU queues go (a
	// detach, or a move to another device). False for a batch that wrote no GPU destination, or whose fence is no longer
	// kept.
	virtual bool GetGpuFence (HIoBatch Batch, SNativeFence& Out) const = 0;

	[[nodiscard]] virtual SIoBackendStats GetStats () const = 0;
};

// The synchronous backend, platform::CBlockingIoBackend (decision 13): AssetTool, the cooker and Core-Test. A6 defines it
// (Platform/BlockingIoBackend.cpp).
[[nodiscard]] FRT_CORE_API std::unique_ptr<IIoBackend> CreateBlockingIoBackend ();

// The game and editor hosts' backend: CDirectStorageIoBackend once D6b is in; a CBlockingIoBackend on the integration
// branch until then (decision 17). A6 defines it (Platform/Windows/HostIoBackendWindows.cpp), D6b replaces its body.
// Null when the host cannot read through it - a missing DirectStorage file or entry point (decision 18) - with the
// message naming it in OutError when given, which the host shows as its start-up error before it stops.
[[nodiscard]] FRT_CORE_API std::unique_ptr<IIoBackend> CreateHostIoBackend (const SIoBackendDesc& Desc, FString* OutError = nullptr);
}
