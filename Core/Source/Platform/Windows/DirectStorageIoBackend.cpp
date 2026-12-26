#include "Platform/IoBackend.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Platform/Windows/WindowsCommon.h"

#include <dstorage.h>

#include "Asserts.h"
#include "BuildConfig.h"
#include "Log/Log.h"
#include "Platform/Platform.h"
#include "Platform/Thread.h"


/**
 * CDirectStorageIoBackend: the game and editor hosts' I/O backend on Windows (AssetManager-Design §8.6, §8.15; M6
 * decisions 10, 11, 14, 16-18; M8 decisions 3, 6, 9, 17; M9a decision 27). The one DirectStorage- and D3D12-aware file of
 * the platform I/O layer (Tools/Lint/CheckPlatform.py allows it alone): it has no header, the class lives in an anonymous
 * namespace, and HostIoBackendWindows.cpp declares its factory, so no SDK type leaves this file.
 *
 * The runtime (decision 18). The host's runtime directory is the executable's (HostIoBackendWindows.cpp):
 * <exe dir>/dstorage.dll is loaded by its full path (LoadLibraryExW with LOAD_WITH_ALTERED_SEARCH_PATH), and
 * DStorageSetConfiguration1 and DStorageGetFactory are taken through GetProcAddress, typed by the header's
 * declarations. dstorage.dll then loads DStorageCore.dll itself: from System32 if Windows has one, else from the
 * executable's directory joined with the DStorageSDKPath the executable may export (undocumented; FRT exports none) -
 * never from dstorage.dll's own directory, which is why the DLLs sit beside the executable and not in a DirectStorage/
 * subdirectory (the layout proof in DirectStorageIoBackendTest). Without a core every entry point answers E_NOTIMPL.
 * Nothing links dstorage.lib and nothing is delay-loaded, so no image imports dstorage.dll and a process that never
 * creates this backend (AssetTool, the cooker, Core-Test outside its DirectStorage test) never maps it. A missing file
 * or entry point fails the factory with a message naming it, which the host shows before it stops. The runtime is
 * loaded once per process and stays mapped until the process ends (its threads and its factory singleton outlive any
 * one backend); a later backend in the same process (the tests) reuses it. DirectStorage takes a new configuration once
 * the earlier backend's queues, files and factory reference are gone; while they live it answers
 * E_DSTORAGE_STAGING_BUFFER_LOCKED, which passes only for the configuration already applied.
 *
 * Set-up. DStorageSetConfiguration1 before the factory (MakeConfiguration: telemetry off; DisableGpuDecompression for
 * [Assets] GpuDecompression=Off; ForceFileBuffering with the DisableBypassIO it requires for a dev host, whose warm OS
 * cache wins), in dev builds SetDebugFlags(DSTORAGE_DEBUG_SHOW_ERRORS) (M8 decision 40), SetStagingBufferSize([Assets]
 * IoStagingMB) before the first queue, then one file-source queue per EIoPriority with CPU destinations and a null device
 * (the header: a null device is legal when every destination is memory), each at DSTORAGE_MAX_QUEUE_CAPACITY with its own
 * status array of that size used as a ring. No custom decompression queue is used: the backend reads stored bytes and the
 * decoder decompresses (decision 14), so GDeflate is refused.
 *
 * GPU writes (M8 decisions 3, 6, 9; M9a decision 27). A batch whose every read has a NativeResource is a GPU batch:
 * memory-source writes into textures and (from M9a) buffers the caller created in COMMON on the device AttachGpuDevice gave
 * (IoBackend.h, "GPU destinations"); a batch, and a group, may mix the two. They go on memory-source queues on that device,
 * created by the I/O thread at the first GPU batch of each priority, each at DSTORAGE_MAX_QUEUE_CAPACITY with a status ring
 * of that size, its own ID3D12Fence and its own completion event, and only while no file read is in flight (below). Each
 * write is one request: a texture write MULTIPLE_SUBRESOURCES_RANGE (SubresourceCount subresources from FirstSubresource)
 * or, for a band, TEXTURE_REGION (the rows [RegionTop, RegionBottom) of FirstSubresource, its whole width); a buffer write
 * (SubresourceCount 0) DESTINATION_BUFFER (Size bytes at BufferOffset; its texture fields are not read). UncompressedSize
 * is its Size. A buffer stream longer than one request arrives as several writes at increasing BufferOffset, which its
 * caller split (the GpuGeometry pool): the backend never splits a GPU write.
 * A GPU batch is enqueued as its groups' requests, one status entry per group, then EnqueueSignal(fence, ++value), with an
 * EnqueueSetEvent of the queue's completion event closing the slice, a Submit, and fence->SetEventOnCompletion(value, that
 * event): DirectStorage orders neither the fence write nor a set event after the other (dstorage.h), and a status entry
 * follows the set-event's order, not the fence's (D8's probe: a status may complete after the fence and the other way
 * round), so the event fires for both. The I/O thread reads each GPU group's status entry as soon as it completes, in
 * enqueue order as for a file queue, keeps its HRESULT and frees its ring slot - so a batch of more groups than the ring
 * holds still gets its last groups on the queue - and reports the batch - every group of it, in group order, in one sink
 * call - only once the fence's completed value has reached the batch's value (asserted again as it reports, decision 9)
 * and every status entry of it was read; each group's kept status gives its HRESULT. A removed device (the completed value
 * is UINT64_MAX) fails the batch's groups, once their statuses complete or, since DirectStorage may never complete a
 * removed device's statuses, GpuDrainTimeout after the removal was first seen, when the I/O thread gives its batches up
 * as it does a detached device's (below); nothing is ever retried. GetGpuFence answers the batch's queue fence and value
 * from the moment its signal is enqueued, for the most recent KeptGpuFences reported GPU batches, until the GPU queues go.
 *
 * Every GPU write is checked at Issue against its resource (GetDesc, the device's GetCopyableFootprints): a texture write
 * needs a 2D texture of the attached device, the subresource range inside it, a band inside its subresource, Size the
 * range's footprint total (a band's: its rows at the subresource's pitch, the last unpadded); a buffer write needs a buffer
 * of the attached device, a Size above 0 and [BufferOffset, BufferOffset + Size) inside its width. One that fails a check
 * fails its group without reaching DirectStorage - a texture write without the refusal flag (the caller's error), a buffer
 * write refused (below; CheckBufferWrite) - because DirectStorage 1.3.0 never isolates a bad GPU-destination request: D8's
 * probe (a TEXTURE_REGION box past its subresource, on WARP and on an RTX 4080) saw every later GPU write of the process's
 * factory on that device fail with E_INVALIDARG and land nothing - on a new queue too, and on WARP the writes submitted
 * with it as well - until every queue and the factory were released, and D9's mutation runs saw the same for a buffer
 * write past its buffer's end and a texture given as a buffer. A DirectStorage error on a GPU queue (unexpected after the
 * checks) is logged with that warning.
 *
 * A GPU queue is made only while no file read is in flight. DirectStorage 1.3.0 makes a device's staging buffers with the
 * first queue on that device and registers them on its IoRings inside that CreateQueue: it submits the registration
 * (completion UserData 0) on the ring the file reads use and takes the next completion there as its own, while its
 * completion thread takes the same ring's completions as requests (dstoragecore.dll's IORingFileSystem). With reads in
 * flight the registration may take a read's completion, which that read then never gets, and the completion thread the
 * registration's, a request at address 0: the editor's empty-DDC smoke died in 7 of 36 runs (R8b's: 6 of 11) with a read
 * of 0x74 in dstoragecore.dll, and a breakpoint trace saw the registration take a read's completion with 10 reads in
 * flight. So while a GPU queue is to be made and a file group the I/O thread enqueued is not complete, it takes no file
 * slice; it makes the queue once every such group is (its status entry complete: DirectStorage took its reads'
 * completions). The traces saw no registration at a queue's release, nor at a later queue on the same device. A batch
 * whose queue so waits fails at once, unwritten (logged), once its device is detached or the backend begins to shut down:
 * the wait lasts as long as the file reads do, so the detach would wait for them too, and past its bound the queue would
 * be made on a device the renderer may have released. With no file read in flight the queue is made at once, on a
 * detached device too, and the batch runs (below).
 *
 * The GPU queues live on one device at a time. AttachGpuDevice only records the device; the I/O thread destroys the GPU
 * queues once the device they are on is no longer the attached one and none of its GPU batches is unreported, and makes
 * them again on the next device at its first GPU batch. AttachGpuDevice(nullptr) waits until that happened (decision 16),
 * and the I/O thread gives a detached device's GPU batches - a removed device's too, from the first UINT64_MAX it reads,
 * and the destructor every GPU batch - at most GpuDrainTimeout (10 s) to report: then it logs, closes the GPU queues (they
 * complete nothing afterwards), fails the groups left and goes on. So every GPU batch reports within that bound plus the
 * thread's 1 s poll, and the dispatcher's barrier drain, which waits for every report, is bounded too.
 *
 * Threads. Issue, Cancel and AttachGpuDevice run on the dispatcher's owner and only record (Issue also checks each GPU
 * write against its resource); OpenFile runs on the workers' open tasks through the factory. One I/O thread ("FRT I/O")
 * alone creates and destroys the GPU queues, enqueues, submits, cancels on the file queues and reports:
 * - It takes a queue's waiting groups in issue order into a slice - whole groups only, each group's reads followed by
 *   its own EnqueueStatus and (a GPU queue) a batch's last group by the batch's signal, then one EnqueueSetEvent - of at
 *   most half the queue's capacity less one entry (the queue's own RequestCountUntilAutoSubmit, queried before each slice,
 *   never lets it auto-submit), that fits the queue's empty slots and the status ring, and Submits it. One slice per queue
 *   per round, so each query sees the queue as it is; no file slice while a GPU queue waits to be made (above).
 * - It waits on at most 17 handles: the work-available event (Issue, Cancel, AttachGpuDevice, shutdown) and, for each of
 *   the four file queues and of the GPU queues that exist (at most four), its completion event and its error event. On
 *   every wake it logs each signalled error event's RetrieveErrorRecord, then reads each queue's completed status entries
 *   in enqueue order (a status entry completes only once every request before it has: in order) - a file queue's group is
 *   finished then, a GPU queue's keeps its status for its batch - and polls each GPU queue's batches in signal order, and
 *   reports each finished group's status to its batch's sink, which only posts and calls CWorkerPool::NotifyExternal
 *   (decision 53). A ring slot is reused only after its entry was read.
 *
 * Groups and cancel (decision 16). Each group (one asset's reads) ends with its own status entry, so a failure fails
 * only its asset. dstorage.h says a cancelled request is no failure in its status entry, but on DirectStorage 1.3.0 a
 * file read it aborted fails its group's entry with ERROR_OPERATION_ABORTED (and its error record names it), and a
 * cancelled read may still land: so Cancel(Mask, Value) marks every group not yet reported that has a matching
 * CancelTag, and the mark fails it whatever its status says. Its SIoGroupStatus::bCancelled says a Cancel call alone
 * failed it: the status succeeded or, for a file group, failed with ERROR_OPERATION_ABORTED; never for the shutdown's
 * mark or a group given up. A file group's entry is one status for all its reads, so one whose other read also failed
 * may still say bCancelled (IoBackend.h's limit). A marked group that is still waiting is never enqueued (a
 * file queue's is reported at once; a GPU batch's goes onto the queue empty, so its batch still reports as a whole); a
 * marked group on a queue is reported only once its status entry completes, so its destinations - a GPU write's source -
 * stay the caller's until DirectStorage can no longer touch them. The I/O thread passes each Cancel to
 * CancelRequestsWithTag on every file queue before it enqueues any group issued after that Cancel, so a cancel never
 * reaches a later request with the same tag. It never passes one to a GPU queue: a GPU write on the queue runs to its
 * end and its mark alone fails its group. An aborted request counts as a failed one in DirectStorage's error record - on
 * the file queues, and on a GPU queue too (D8's fix pass: a cancel that met a queued 16 MiB write logged "1 request(s)
 * failed", 0x800703E3 ERROR_OPERATION_ABORTED) - and a failed GPU request is what made DirectStorage fail every later GPU
 * write of the device in D8's probe (see "GPU writes"; the aborted one did not, on WARP, but nothing promises that), so a
 * barrier's Cancel(0, 0) during streaming must not risk every later texture and mesh upload of the process. A GPU write
 * is at most 16 MiB from memory: letting it finish costs the barrier little.
 *
 * Refused (SIoGroupStatus::bRefused: the group fails at once, logged, nothing read; M8 decision 17): a GPU write in a
 * batch that also reads into CPU memory, a memory source with a CPU destination, GDeflate (M12), a raw size that differs
 * from the stored size, a missing destination, a read larger than the staging buffer (DirectStorage would fail it;
 * GetMaxReadBytes reports the smaller of the staging buffer and MaxIoRequestBytes, and the dispatcher splits every chunk
 * into reads no longer than that), a group with more reads than one slice holds, and - for a GPU write - no device
 * attached, a file source, no source memory, a backend codec, or more bytes than GetMaxReadBytes() (a GPU write is never
 * split); a texture write into a buffer; and a buffer write (M9a decision 27) of 0 bytes, into a resource that is no buffer
 * (a texture given as one) or a buffer of another device, or past its buffer's end. Failed at Issue without the flag: an
 * unknown file handle, and a texture write that fails its check against its texture (see above). A refused or failed group
 * of a GPU batch is reported with its batch.
 */
namespace frt::platform
{
namespace
{
constexpr FStringLiteral LogCategory = "platform";

constexpr uint16 QueueCapacity = DSTORAGE_MAX_QUEUE_CAPACITY;
// A slice stays below half the capacity, the queue's auto-submit point (counting its reads, its groups' status entries
// and its set-event and signal entries); the queue's own RequestCountUntilAutoSubmit can only lower it.
constexpr uint32 MaxSliceEntries = QueueCapacity / 2u - 1u;
constexpr uint32 MaxStagingMB = 4095u;   // SetStagingBufferSize takes a UINT32 of bytes

// The queues: the file-source queues with CPU destinations at [0, IoPriorityCount), the memory-source GPU queues at
// [FirstGpuQueue, QueueCount), one per EIoPriority each.
constexpr uint32 FirstGpuQueue = IoPriorityCount;
constexpr uint32 QueueCount = 2u * IoPriorityCount;
// How long a detached device's GPU batches (or, at shutdown, every GPU batch) may take to report (decision 16).
constexpr std::chrono::seconds GpuDrainTimeout { 10 };
// How many reported GPU batches GetGpuFence still answers for (the pool publishes a batch within a few frames).
constexpr size_t KeptGpuFences = 4096u;

constexpr std::array<const char*, QueueCount> QueueNames = {
	"FRT I/O Low", "FRT I/O Normal", "FRT I/O High", "FRT I/O Realtime", "FRT GPU writes Low", "FRT GPU writes Normal",
	"FRT GPU writes High", "FRT GPU writes Realtime"
};
constexpr std::array<const char*, QueueCount> StatusNames = {
	"FRT I/O Low statuses", "FRT I/O Normal statuses", "FRT I/O High statuses", "FRT I/O Realtime statuses",
	"FRT GPU writes Low statuses", "FRT GPU writes Normal statuses", "FRT GPU writes High statuses",
	"FRT GPU writes Realtime statuses"
};
constexpr std::array<DSTORAGE_PRIORITY, IoPriorityCount> QueuePriorities = {
	DSTORAGE_PRIORITY_LOW, DSTORAGE_PRIORITY_NORMAL, DSTORAGE_PRIORITY_HIGH, DSTORAGE_PRIORITY_REALTIME
};
static_assert(static_cast<uint32>(EIoPriority::Realtime) + 1u == IoPriorityCount);

using FSetConfiguration1 = decltype(&DStorageSetConfiguration1);
using FGetFactory = decltype(&DStorageGetFactory);

// The configuration's fields as DescribeConfiguration names them: a field added by a newer SDK must be named there.
static_assert(sizeof(DSTORAGE_CONFIGURATION1) == 8u * 4u);

// ---- names for logs and messages ----

// The macro name of a DirectStorage HRESULT (dstorageerr.h), or empty for another code.
FStringView GetDirectStorageErrorName (HRESULT Result) noexcept
{
#define FRT_DSTORAGE_ERROR_NAME(Name) case Name: return #Name;
	switch (Result)
	{
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_ALREADY_RUNNING)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_NOT_RUNNING)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_INVALID_QUEUE_CAPACITY)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_XVD_DEVICE_NOT_SUPPORTED)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_UNSUPPORTED_VOLUME)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_END_OF_FILE)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_REQUEST_TOO_LARGE)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_ACCESS_VIOLATION)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_UNSUPPORTED_FILE)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_FILE_NOT_OPEN)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_RESERVED_FIELDS)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_INVALID_BCPACK_MODE)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_INVALID_SWIZZLE_MODE)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_INVALID_DESTINATION_SIZE)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_QUEUE_CLOSED)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_INVALID_CLUSTER_SIZE)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_TOO_MANY_QUEUES)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_INVALID_QUEUE_PRIORITY)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_TOO_MANY_FILES)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_INDEX_BOUND)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_IO_TIMEOUT)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_INVALID_FILE_HANDLE)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_DEPRECATED_PREVIEW_GDK)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_XVD_NOT_REGISTERED)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_INVALID_FILE_OFFSET)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_INVALID_SOURCE_TYPE)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_INVALID_INTERMEDIATE_SIZE)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_SYSTEM_NOT_SUPPORTED)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_STAGING_BUFFER_LOCKED)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_INVALID_STAGING_BUFFER_SIZE)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_STAGING_BUFFER_TOO_SMALL)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_INVALID_FENCE)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_INVALID_STATUS_ARRAY)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_INVALID_MEMORY_QUEUE_PRIORITY)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_DECOMPRESSION_ERROR)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_ZLIB_BAD_HEADER)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_ZLIB_BAD_DATA)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_ZLIB_PARITY_FAIL)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_BCPACK_BAD_HEADER)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_BCPACK_BAD_DATA)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_DECRYPTION_ERROR)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_PASSTHROUGH_ERROR)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_FILE_TOO_FRAGMENTED)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_COMPRESSED_DATA_TOO_LARGE)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_INVALID_DESTINATION_TYPE)
		FRT_DSTORAGE_ERROR_NAME(E_DSTORAGE_FILEBUFFERING_REQUIRES_DISABLED_BYPASSIO)
		default: return {};
	}
#undef FRT_DSTORAGE_ERROR_NAME
}

// What Factory->OpenFile answers while another handle refuses the open for now (IoOpenRetryBudgetMs, IoBackend.h): a
// sharing violation, a byte-range lock, or access denied - which is also what a file whose delete is pending answers.
bool IsOpenRefusedForNow (HRESULT Result) noexcept
{
	return Result == HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION) || Result == HRESULT_FROM_WIN32(ERROR_LOCK_VIOLATION)
		|| Result == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED) || Result == HRESULT_FROM_WIN32(ERROR_DELETE_PENDING);
}

// "0x89240007 E_DSTORAGE_END_OF_FILE", or "0x80070002 The system cannot find the file specified." for a system code.
FString DescribeResult (HRESULT Result)
{
	const uint32 code = static_cast<uint32>(Result);
	if (const FStringView name = GetDirectStorageErrorName(Result); !name.IsEmpty())
	{
		return FString::Format("0x{:08X} {}", code, name);
	}
	const FString text = GetSystemErrorMessage(code);
	return text.IsEmpty() ? FString::Format("0x{:08X}", code) : FString::Format("0x{:08X} {}", code, text);
}


// ---- configuration (decision 18; the seam DescribeDirectStorageConfiguration below) ----

DSTORAGE_CONFIGURATION1 MakeConfiguration (const SIoBackendDesc& Desc) noexcept
{
	DSTORAGE_CONFIGURATION1 configuration {};   // zero: DirectStorage's defaults
	configuration.DisableTelemetry = TRUE;      // the SDK reports telemetry unless the application opts out
	configuration.DisableGpuDecompression = Desc.bDisableGpuDecompression ? TRUE : FALSE;
	// A dev host reads the DDC's small files again and again: the OS cache wins there (§8.6). DirectStorage refuses
	// ForceFileBuffering without DisableBypassIO.
	configuration.ForceFileBuffering = Desc.bDevHost ? TRUE : FALSE;
	configuration.DisableBypassIO = Desc.bDevHost ? TRUE : FALSE;
	return configuration;
}

FString DescribeConfiguration (const DSTORAGE_CONFIGURATION1& Configuration)
{
	return FString::Format(
		"NumSubmitThreads={} NumBuiltInCpuDecompressionThreads={} ForceMappingLayer={} DisableBypassIO={} "
		"DisableTelemetry={} DisableGpuDecompressionMetacommand={} DisableGpuDecompression={} ForceFileBuffering={}",
		Configuration.NumSubmitThreads, Configuration.NumBuiltInCpuDecompressionThreads,
		Configuration.ForceMappingLayer, Configuration.DisableBypassIO, Configuration.DisableTelemetry,
		Configuration.DisableGpuDecompressionMetacommand, Configuration.DisableGpuDecompression,
		Configuration.ForceFileBuffering);
}

bool operator== (const DSTORAGE_CONFIGURATION1& A, const DSTORAGE_CONFIGURATION1& B) noexcept
{
	return std::memcmp(&A, &B, sizeof(A)) == 0;
}


// ---- the runtime: loaded once per process, never unloaded ----


struct SRuntime
{
	std::mutex Mutex;
	HMODULE Module = nullptr;
	std::filesystem::path DllPath;
	FSetConfiguration1 SetConfiguration1 = nullptr;
	FGetFactory GetFactory = nullptr;
	bool bConfigured = false;
	DSTORAGE_CONFIGURATION1 Applied {};
};


SRuntime& GetRuntime ()
{
	// Never destroyed with the module unloaded: the module stays mapped until the process ends.
	static SRuntime runtime;
	return runtime;
}

void SetError (FString* OutError, FString Message)
{
	if (OutError != nullptr)
	{
		*OutError = std::move(Message);
	}
}

// Loads dstorage.dll from RuntimeDirectory (once per process), applies Desc's configuration and returns a reference to
// DirectStorage's factory, with the runtime's path in OutDllPath; null with the reason in OutError.
IDStorageFactory* OpenRuntime (
	const SIoBackendDesc& Desc,
	const std::filesystem::path& RuntimeDirectory,
	std::filesystem::path& OutDllPath,
	FString* OutError)
{
	SRuntime& runtime = GetRuntime();
	const std::lock_guard lock(runtime.Mutex);

	std::error_code ec;
	const std::filesystem::path directory = std::filesystem::absolute(RuntimeDirectory, ec);
	const std::filesystem::path dll = (ec ? RuntimeDirectory : directory) / L"dstorage.dll";
	// By its full path, its own imports resolved from its directory (decision 18): one load path, no search.
	HMODULE module = LoadLibraryExW(windows::ToWin32Path(dll).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
	if (module == nullptr)
	{
		const DWORD error = GetLastError();
		SetError(
			OutError,
			FString::Format(
				"cannot load the DirectStorage runtime '{}': {} ({}); the game and editor hosts read "
				"their assets through it, and the build copies dstorage.dll and dstoragecore.dll beside the executable",
				FString::FromPath(dll), GetSystemErrorMessage(error), error));
		return nullptr;
	}
	if (runtime.Module != nullptr && module != runtime.Module)
	{
		FreeLibrary(module);
		SetError(
			OutError,
			FString::Format(
				"cannot load the DirectStorage runtime '{}': this process runs '{}' already (one "
				"runtime per process)",
				FString::FromPath(dll), FString::FromPath(runtime.DllPath)));
		return nullptr;
	}
	if (runtime.Module == module)
	{
		FreeLibrary(module);   // the process keeps the one reference it took first
	}
	else
	{
		const auto setConfiguration =
			reinterpret_cast<FSetConfiguration1>(GetProcAddress(module, "DStorageSetConfiguration1"));
		const DWORD setError = setConfiguration == nullptr ? GetLastError() : 0u;
		const auto getFactory = reinterpret_cast<FGetFactory>(GetProcAddress(module, "DStorageGetFactory"));
		const DWORD getError = getFactory == nullptr ? GetLastError() : 0u;
		if (setConfiguration == nullptr || getFactory == nullptr)
		{
			FreeLibrary(module);
			SetError(
				OutError,
				FString::Format(
					"the DirectStorage runtime '{}' has no entry point {}: {} ({})", FString::FromPath(dll),
					setConfiguration == nullptr ? "DStorageSetConfiguration1" : "DStorageGetFactory",
					GetSystemErrorMessage(setConfiguration == nullptr ? setError : getError),
					setConfiguration == nullptr ? setError : getError));
			return nullptr;
		}
		runtime.Module = module;
		runtime.DllPath = dll;
		runtime.SetConfiguration1 = setConfiguration;
		runtime.GetFactory = getFactory;
	}

	// Before the factory (decision 18). A later backend of the same process (the tests) finds DirectStorage configured
	// already: the same configuration goes on, another one is refused.
	const DSTORAGE_CONFIGURATION1 configuration = MakeConfiguration(Desc);
	if (const HRESULT result = runtime.SetConfiguration1(&configuration); SUCCEEDED(result))
	{
		runtime.bConfigured = true;
		runtime.Applied = configuration;
	}
	else if (!(result == E_DSTORAGE_STAGING_BUFFER_LOCKED && runtime.bConfigured && runtime.Applied == configuration))
	{
		// E_NOTIMPL: dstorage.dll found no DStorageCore.dll (it looks in System32 and beside the executable only).
		SetError(
			OutError,
			FString::Format(
				"DirectStorage refused its configuration ({}): {}{}{}", DescribeConfiguration(configuration),
				DescribeResult(result),
				result == E_NOTIMPL
					? FString::Format(
						"; '{}' found no dstoragecore.dll, which it loads from "
						"System32 or from beside the executable '{}' only",
						FString::FromPath(dll), FString::FromPath(GetExecutablePath()))
					: FString(),
				runtime.bConfigured
					? FString::Format(
						"; this process configured it as {} already", DescribeConfiguration(runtime.Applied))
					: FString()));
		return nullptr;
	}

	IDStorageFactory* factory = nullptr;
	if (const HRESULT result = runtime.GetFactory(IID_PPV_ARGS(&factory)); FAILED(result) || factory == nullptr)
	{
		SetError(OutError, FString::Format("DirectStorage gave no factory: {}", DescribeResult(result)));
		return nullptr;
	}
	OutDllPath = runtime.DllPath;
	return factory;
}

template <typename T>
void ReleaseCom (T*& Object) noexcept
{
	if (Object != nullptr)
	{
		Object->Release();
		Object = nullptr;
	}
}


// ---- the backend ----


// One read as the I/O thread enqueues it: the caller's SIoRead with its file (a CPU read) or its destination (a GPU write)
// resolved at Issue.
struct SRead
{
	IDStorageFile* File = nullptr;
	uint64 Offset = 0u;
	void* Memory = nullptr;
	uint32 Size = 0u;
	uint64 CancelTag = 0u;
	// A GPU write (M8): its memory source and its texture destination, or (M9a) its buffer destination.
	const void* Source = nullptr;
	ID3D12Resource* Resource = nullptr;
	uint32 FirstSubresource = 0u;
	uint32 SubresourceCount = 0u;
	bool bRegion = false;   // TEXTURE_REGION: Region of FirstSubresource; else MULTIPLE_SUBRESOURCES_RANGE
	D3D12_BOX Region {};
	bool bBuffer = false;   // DESTINATION_BUFFER: Size bytes at BufferOffset of Resource
	uint64 BufferOffset = 0u;
};


struct SBatch;

enum class EGroupState : uint8
{
	Waiting,    // on its queue's Waiting list, or on Ready, or held by its GPU batch: nothing of it enqueued
	Enqueued,   // its reads and status entry are on the queue (a GPU group taken while cancelled: neither)
	Reported,   // given to the sink (its batch may live on for other groups)
};


struct SGroup
{
	SBatch* Batch = nullptr;
	uint32 Index = 0u;   // in the batch's GroupEnds
	uint32 Begin = 0u;   // the batch's reads [Begin, End)
	uint32 End = 0u;
	uint32 Requests = 0u;        // reads with bytes: one DirectStorage request each (0 when it failed at Issue)
	uint32 StatusIndex = 0u;     // its entry in the queue's status ring, while Enqueued
	uint32 FailedRead = 0u;      // the first read that refused or failed it at Issue
	uint32 CancelledRead = 0u;   // its first read that a Cancel matched, when bCancelled
	HRESULT Status = S_OK;       // a GPU group's status entry, once read (bStatusRead)
	EGroupState State = EGroupState::Waiting;
	bool bRefused = false;       // a read of it will never be accepted (bRefused in its status)
	bool bInvalid = false;       // failed at Issue without the refusal flag (an unknown file, a GPU write's check)
	bool bCancelled = false;     // marked: by a Cancel call, or by the shutdown
	bool bCancelCall = false;    // a Cancel call marked it (SIoGroupStatus::bCancelled may say so; the shutdown's mark never)
	bool bAbandoned = false;     // a GPU group still unreported GpuDrainTimeout after its device's detach or the shutdown,
								 // or whose queue waited for file reads then (ManageGpuQueues)
	bool bSkipped = false;       // a GPU group taken while cancelled: on the queue with no request and no status entry
	bool bClosesBatch = false;   // a GPU group: its batch's signal follows it on the queue
	bool bStatusRead = false;    // a GPU group: its status entry was read into Status and its ring slot freed

	[[nodiscard]] bool FailedAtIssue () const noexcept { return bRefused || bInvalid; }
};


struct SBatch
{
	uint64 Id = 0u;
	IIoCompletionSink* Sink = nullptr;
	uint32 Queue = 0u;   // the index in Queues of the queue its groups go on
	std::vector<SRead> Reads;
	std::vector<SGroup> Groups;   // never resized after Issue: the queues hold pointers into it
	uint32 Unreported = 0u;
	// A GPU batch: every read writes a GPU resource on Device (the attached one at Issue).
	bool bGpu = false;
	void* Device = nullptr;
	uint32 ToTake = 0u;   // its groups that go on the queue (not failed at Issue)
	uint32 Taken = 0u;
	uint64 FenceValue = 0u;   // set when its last group was taken: its queue fence's value once it is complete
};


// The first failed request of a queue's latest error record, to name a failed group's read.
struct SFailureRecord
{
	bool bValid = false;
	const void* Memory = nullptr;   // a file read's destination, a GPU write's source
	uint64 Offset = 0u;
	uint32 Size = 0u;
	uint64 CancelTag = 0u;
};


struct SQueue
{
	IDStorageQueue1* Queue = nullptr;
	IDStorageStatusArray* Statuses = nullptr;
	HANDLE Completion = nullptr;    // auto-reset; set after each slice (EnqueueSetEvent) and, a GPU queue's, at each batch's fence
	HANDLE Error = nullptr;         // the queue's own (GetErrorEvent)
	ID3D12Fence* Fence = nullptr;   // a GPU queue's
	// Under CDirectStorageIoBackend::Mutex:
	std::deque<SGroup*> Waiting;    // in issue order
	std::deque<SGroup*> Enqueued;   // the groups with a status entry not read yet, in enqueue order: their statuses complete
									// in this order
	std::deque<SBatch*> InFlight;   // a GPU queue's batches whose signal is enqueued, in signal order
	uint32 NextStatus = 0u;         // the status ring
	uint32 StatusesInUse = 0u;
	uint64 LastFenceValue = 0u;   // a GPU queue's: the value of the latest signal enqueued
	// The I/O thread's alone:
	SFailureRecord LastFailure;
	bool bCreateFailed = false;   // a GPU queue DirectStorage refused on the current GPU device: its writes are refused
};


// One group finished, as the I/O thread reports it.
struct SReport
{
	SGroup* Group = nullptr;
	bool bFailed = false;
	uint32 FirstFailure = 0u;
	bool bCancelled = false;   // failed by a Cancel alone (SIoGroupStatus::bCancelled)
	HRESULT Result = S_OK;     // the status entry's, for the log
};


// Why one read cannot be issued at all, and whether that is a refusal (decision 17); empty when it can.
struct SCheck
{
	FString Why;
	bool bRefused = true;
};


// A read of a batch that is no GPU batch.
SCheck CheckRead (const SIoRead& Read, const SRead& Resolved, uint32 StagingBytes)
{
	if (Read.NativeResource != nullptr)
	{
		return {
			"a GPU write in a batch that also reads into CPU memory (GPU writes go in batches of their own: "
			"CIoDispatcher::IssueGpuWrites)"
		};
	}
	if (Read.SourceMemory != nullptr)
	{
		return { "a memory source with a CPU destination (the memory-source queues write GPU resources)" };
	}
	if (Read.Codec != EIoCodec::None)
	{
		return { "the GDeflate codec (refused until M12's paks; the decoder decompresses zstd)" };
	}
	if (Read.RawSize != Read.Size)
	{
		return { "a raw size that differs from the stored size without a codec" };
	}
	if (Read.Size == 0u)
	{
		return {};
	}
	if (Read.Memory == nullptr)
	{
		return { "a read with no destination" };
	}
	if (Resolved.File == nullptr)
	{
		return { FString::Format("no open file with handle {}", Read.File.Value), false };
	}
	if (Read.Size > StagingBytes)
	{
		return {
			FString::Format(
				"{} bytes, more than the {} MiB staging buffer ([Assets] IoStagingMB) holds", Read.Size,
				StagingBytes >> 20u)
		};
	}
	return {};
}

// Whether A and B are the same COM object (their IUnknown).
bool IsSameObject (IUnknown* A, IUnknown* B) noexcept
{
	if (A == nullptr || B == nullptr)
	{
		return false;
	}
	IUnknown* a = nullptr;
	IUnknown* b = nullptr;
	const bool bSame =
		SUCCEEDED(A->QueryInterface(IID_PPV_ARGS(&a))) && SUCCEEDED(B->QueryInterface(IID_PPV_ARGS(&b))) && a == b;
	if (a != nullptr)
	{
		a->Release();
	}
	if (b != nullptr)
	{
		b->Release();
	}
	return bSame;
}

// Whether Resource was made on Device (its GetDevice is the same COM object).
bool IsOnDevice (ID3D12Resource& Resource, ID3D12Device* Device) noexcept
{
	ID3D12Device* owner = nullptr;
	(void)Resource.GetDevice(IID_PPV_ARGS(&owner));
	const bool bOwnDevice = IsSameObject(owner, Device);
	if (owner != nullptr)
	{
		owner->Release();
	}
	return bOwnDevice;
}

/**
 * A buffer write of a GPU batch (SubresourceCount 0; M9a decision 27), whose device, source, codec and size against one
 * request CheckGpuWrite has checked: refused - every failure here is one - for 0 bytes (before any call on its resource), a
 * resource that is no buffer (a texture given as one), a buffer of another device than the attached one, or [BufferOffset,
 * BufferOffset + Size) past the buffer's width; else it fills Out's destination. None of them may reach DirectStorage. D9's
 * mutation runs on WARP, each check taken out in turn: a write past the buffer's end and a texture given as a buffer each
 * reached it and failed the next valid buffer write of the factory on the device (D8's poisoning, for buffers); a 0-byte
 * write, enqueued as a request once the enqueue's zero-size skip was taken out too, ended the process (0xC0000409).
 */
SCheck CheckBufferWrite (const SIoRead& Read, ID3D12Device* Device, SRead& Out)
{
	if (Read.Size == 0u)
	{
		return { "a buffer write of 0 bytes (DirectStorage is never given an empty request)" };
	}
	auto* const resource = static_cast<ID3D12Resource*>(Read.NativeResource);
	const D3D12_RESOURCE_DESC desc = resource->GetDesc();
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
	{
		return {
			FString::Format(
				"a buffer write into a resource that is no buffer (dimension {}: a texture given as a buffer)",
				static_cast<uint32>(desc.Dimension))
		};
	}
	if (!IsOnDevice(*resource, Device))
	{
		return { "a buffer of another device than the attached one" };
	}
	if (Read.BufferOffset > desc.Width || Read.Size > desc.Width - Read.BufferOffset)
	{
		return {
			FString::Format(
				"bytes [{}, {}) of a buffer of {} bytes", Read.BufferOffset, Read.BufferOffset + Read.Size, desc.Width)
		};
	}
	Out.Source = Read.SourceMemory;
	Out.Resource = resource;
	Out.bBuffer = true;
	Out.BufferOffset = Read.BufferOffset;
	return {};
}

/**
 * A GPU write of a GPU batch (see "GPU writes" in the file comment): refused when no device was attached at Issue, for a
 * file source, no source, a codec or more than MaxBytes; then a buffer write (SubresourceCount 0) is checked by
 * CheckBufferWrite, and a texture write against its texture - a buffer given as its texture refused, every other failure
 * unrefused - which fills Out's destination. Only a write that passes reaches the resource's methods past GetDesc and
 * GetDevice.
 */
SCheck CheckGpuWrite (const SIoRead& Read, void* Device, uint32 MaxBytes, SRead& Out)
{
	if (Device == nullptr)
	{
		return { "a GPU destination with no device attached (AttachGpuDevice)" };
	}
	if (Read.File.IsValid())
	{
		return { "a GPU destination with a file source (file-source GPU queues come with M12's paks)" };
	}
	if (Read.SourceMemory == nullptr)
	{
		return { "a GPU destination with no source memory" };
	}
	if (Read.Codec != EIoCodec::None)
	{
		return { "the GDeflate codec (refused until M12's paks)" };
	}
	if (Read.Size > MaxBytes)
	{
		return {
			FString::Format(
				"a GPU write of {} bytes, more than one request takes ({} bytes: the smaller of 16 MiB and "
				"[Assets] IoStagingMB); a GPU write is never split (a buffer stream is split by its caller)",
				Read.Size, MaxBytes)
		};
	}
	auto* const device = static_cast<ID3D12Device*>(Device);
	if (Read.SubresourceCount == 0u)
	{
		return CheckBufferWrite(Read, device, Out);
	}

	auto* const resource = static_cast<ID3D12Resource*>(Read.NativeResource);
	const D3D12_RESOURCE_DESC desc = resource->GetDesc();
	if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
	{
		return { "a texture write into a buffer (a buffer write has SubresourceCount 0)" };
	}
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D)
	{
		return { "a destination that is no 2D texture", false };
	}
	if (!IsOnDevice(*resource, device))
	{
		return { "a texture of another device than the attached one", false };
	}
	const uint32 subresources = static_cast<uint32>(desc.MipLevels) * desc.DepthOrArraySize;
	if (Read.FirstSubresource >= subresources || Read.SubresourceCount > subresources - Read.FirstSubresource)
	{
		return {
			FString::Format(
				"subresources [{}, {}) of a texture of {}", Read.FirstSubresource,
				Read.FirstSubresource + Read.SubresourceCount, subresources),
			false
		};
	}
	if (Read.RegionBottom > Read.RegionTop)
	{
		if (Read.SubresourceCount != 1u)
		{
			return { FString::Format("a band across {} subresources", Read.SubresourceCount), false };
		}
		D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout {};
		UINT rows = 0u;
		UINT64 rowBytes = 0u;
		device->GetCopyableFootprints(&desc, Read.FirstSubresource, 1u, 0u, &layout, &rows, &rowBytes, nullptr);
		const uint32 mip = Read.FirstSubresource % desc.MipLevels;
		const uint32 height = std::max(desc.Height >> mip, 1u);
		if (rows != height)
		{
			return { "a band of a block-compressed texture", false };
		}
		if (Read.RegionBottom > rows)
		{
			return {
				FString::Format(
					"rows [{}, {}) of subresource {}, which has {}", Read.RegionTop, Read.RegionBottom,
					Read.FirstSubresource, rows),
				false
			};
		}
		const uint64 bytes =
			static_cast<uint64>(Read.RegionBottom - Read.RegionTop - 1u) * layout.Footprint.RowPitch + rowBytes;
		if (Read.Size != bytes)
		{
			return {
				FString::Format(
					"{} bytes for rows [{}, {}) of subresource {}, whose footprint is {} bytes", Read.Size,
					Read.RegionTop, Read.RegionBottom, Read.FirstSubresource, bytes),
				false
			};
		}
		Out.bRegion = true;
		Out.Region = D3D12_BOX {
			0u, Read.RegionTop, 0u, static_cast<UINT>(std::max<UINT64>(desc.Width >> mip, 1u)), Read.RegionBottom, 1u
		};
	}
	else
	{
		if (Read.RegionTop != 0u || Read.RegionBottom != 0u)
		{
			return { FString::Format("an empty band [{}, {})", Read.RegionTop, Read.RegionBottom), false };
		}
		UINT64 total = 0u;
		device->GetCopyableFootprints(
			&desc, Read.FirstSubresource, Read.SubresourceCount, 0u, nullptr, nullptr, nullptr, &total);
		if (Read.Size != total)
		{
			return {
				FString::Format(
					"{} bytes for subresources [{}, {}), whose footprint is {} bytes", Read.Size, Read.FirstSubresource,
					Read.FirstSubresource + Read.SubresourceCount, total),
				false
			};
		}
	}
	Out.Source = Read.SourceMemory;
	Out.Resource = resource;
	Out.FirstSubresource = Read.FirstSubresource;
	Out.SubresourceCount = Read.SubresourceCount;
	return {};
}


class CDirectStorageIoBackend final : public IIoBackend
{
public:
	CDirectStorageIoBackend () = default;
	virtual ~CDirectStorageIoBackend () override;

	CDirectStorageIoBackend (const CDirectStorageIoBackend&) = delete;
	CDirectStorageIoBackend& operator= (const CDirectStorageIoBackend&) = delete;

	bool Initialize (const SIoBackendDesc& Desc, const std::filesystem::path& RuntimeDirectory, FString* OutError);

	[[nodiscard]] virtual FStringView GetName () const noexcept override { return "DirectStorage"; }
	// A read must fit the staging buffer (CheckRead), and so must a GPU write (CheckGpuWrite): the dispatcher splits a longer
	// chunk below this and refuses a longer GPU write.
	[[nodiscard]] virtual uint32 GetMaxReadBytes () const override { return std::min(MaxIoRequestBytes, StagingBytes); }
	virtual HIoFile OpenFile (FStringView Path, FString* OutError) override;
	virtual void CloseFile (HIoFile File) override;
	virtual void AttachGpuDevice (void* NativeDevice) override;
	virtual HIoBatch Issue (
		std::span<const SIoRead> Reads,
		std::span<const uint32> GroupEnds,
		EIoPriority Priority,
		IIoCompletionSink& Sink) override;
	virtual void Cancel (uint64 TagMask, uint64 TagValue) override;
	virtual bool GetGpuFence (HIoBatch Batch, SNativeFence& Out) const override;
	[[nodiscard]] virtual SIoBackendStats GetStats () const override;

private:
	void Run ();
	void RetrieveErrorRecords ();
	void ManageGpuQueues ();
	bool CreateGpuQueue (uint32 Index, void* Device);
	void DestroyGpuQueues ();
	void FailGpuBatchLocked (SBatch& Batch);
	bool FormSlices (std::vector<SGroup*>& OutSlices, std::array<uint32, QueueCount>& OutSliceEnds);
	void EnqueueSlice (uint32 QueueIndex, std::span<SGroup* const> Groups);
	void CollectReports (std::vector<SReport>& OutReports);
	void DeliverReports (std::vector<SReport>& Reports);
	[[nodiscard]] SReport MakeReport (SGroup& Group, HRESULT Result, const SQueue* Queue) const;
	[[nodiscard]] uint32 NameFailedRead (const SGroup& Group, const SQueue& Queue) const;
	[[nodiscard]] bool HasUnreportedGpuBatchOnLocked (void* Device) const;
	[[nodiscard]] bool AreFileReadsInFlightLocked () const;

	IDStorageFactory* Factory = nullptr;
	std::array<SQueue, QueueCount> Queues;
	HANDLE WorkEvent = nullptr;   // auto-reset: Issue, Cancel, AttachGpuDevice, shutdown
	uint32 StagingBytes = 0u;
	std::filesystem::path DllPath;
	std::array<bool, QueueCount> SignalledErrors {};   // the I/O thread's: the queue's error event woke its wait
	bool bGpuErrorLogged = false;                      // the I/O thread's: the probe's warning, once per backend
	bool bHoldFileSlices = false;                      // the I/O thread's: a GPU queue waits to be made until no file read is in flight

	// The open files by handle value, from OpenFile to CloseFile.
	mutable std::mutex FilesMutex;
	std::unordered_map<uint64, IDStorageFile*> Files;
	uint64 NextFile = 1u;

	// Batches, groups' states and marks, the queues' lists and ring, the cancels and the devices for the I/O thread.
	std::mutex Mutex;
	std::condition_variable GpuChanged;   // a GPU batch reported or the GPU queues went (AttachGpuDevice(nullptr) waits)
	std::unordered_map<uint64, std::unique_ptr<SBatch>> Batches;
	std::vector<SGroup*> Ready;   // to report without I/O: failed at Issue, without bytes, marked before they were enqueued
	std::vector<std::pair<uint64, uint64>> PendingCancels;
	uint64 NextBatch = 1u;
	bool bStopping = false;
	bool bStopSeen = false;                                              // the I/O thread's
	void* AttachedDevice = nullptr;                                      // the renderer's (decision 10), what a GPU batch is issued for
	std::chrono::steady_clock::time_point DetachedAt;                    // when AttachedDevice last changed, or the shutdown began
	void* GpuQueueDevice = nullptr;                                      // the device the GPU queues are (or will be) on; null when there are none
	std::optional<std::chrono::steady_clock::time_point> GpuRemovedAt;   // when that device was first seen removed
	bool bGpuQueuesLive = false;                                         // some GPU queue exists
	uint32 GpuBatchesUnreported = 0u;

	// GetGpuFence's answers: each GPU batch's queue fence and value, from its signal until the GPU queues go.
	mutable std::mutex FenceMutex;
	std::unordered_map<uint64, SNativeFence> GpuFences;
	std::deque<uint64> ReportedGpuBatches;   // in report order; the oldest are dropped past KeptGpuFences

	std::thread Thread;

	std::atomic<uint64> FilesOpened { 0u };
	std::atomic<uint64> OpenFailures { 0u };
	std::atomic<uint64> BatchesIssued { 0u };
	std::atomic<uint64> ReadsIssued { 0u };
	std::atomic<uint64> BytesRead { 0u };
	std::atomic<uint64> GroupsFailed { 0u };
	std::atomic<uint64> CancelCalls { 0u };
	std::atomic<uint32> ReadsInFlight { 0u };
	std::atomic<uint32> GroupsInFlight { 0u };
};


bool CDirectStorageIoBackend::Initialize (
	const SIoBackendDesc& Desc,
	const std::filesystem::path& RuntimeDirectory,
	FString* OutError)
{
	if (Desc.StagingMB == 0u || Desc.StagingMB > MaxStagingMB)
	{
		SetError(OutError, FString::Format("[Assets] IoStagingMB={} is outside 1..{}", Desc.StagingMB, MaxStagingMB));
		return false;
	}
	StagingBytes = Desc.StagingMB << 20u;

	Factory = OpenRuntime(Desc, RuntimeDirectory, DllPath, OutError);
	if (Factory == nullptr)
	{
		return false;
	}
#if FRT_WITH_DEV_TOOLS
	// Dev builds (M8 decision 40): DirectStorage writes its own error messages to the debugger's output too.
	Factory->SetDebugFlags(DSTORAGE_DEBUG_SHOW_ERRORS);
#endif

	// Before the first queue (§8.6 "Set-up and limits").
	if (const HRESULT result = Factory->SetStagingBufferSize(StagingBytes); FAILED(result))
	{
		SetError(
			OutError,
			FString::Format(
				"DirectStorage refused a staging buffer of {} MiB: {}", Desc.StagingMB, DescribeResult(result)));
		return false;
	}

	WorkEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	if (WorkEvent == nullptr)
	{
		SetError(
			OutError,
			FString::Format("DirectStorage I/O: CreateEventW failed: {}", GetSystemErrorMessage(GetLastError())));
		return false;
	}
	for (uint32 index = 0u; index < FirstGpuQueue; ++index)
	{
		SQueue& queue = Queues[index];
		DSTORAGE_QUEUE_DESC desc {};
		desc.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
		desc.Capacity = QueueCapacity;
		desc.Priority = QueuePriorities[index];
		desc.Name = QueueNames[index];
		desc.Device = nullptr;   // CPU destinations only (decision 10): the header allows a null device for memory destinations
		if (const HRESULT result = Factory->CreateQueue(&desc, IID_PPV_ARGS(&queue.Queue));
			FAILED(result) || queue.Queue == nullptr)
		{
			SetError(
				OutError,
				FString::Format("DirectStorage refused the queue '{}': {}", QueueNames[index], DescribeResult(result)));
			return false;
		}
		if (const HRESULT result =
			Factory->CreateStatusArray(QueueCapacity, StatusNames[index], IID_PPV_ARGS(&queue.Statuses));
			FAILED(result) || queue.Statuses == nullptr)
		{
			SetError(
				OutError,
				FString::Format(
					"DirectStorage refused the status array of '{}': {}", QueueNames[index], DescribeResult(result)));
			return false;
		}
		queue.Completion = CreateEventW(nullptr, FALSE, FALSE, nullptr);
		queue.Error = queue.Queue->GetErrorEvent();
		if (queue.Completion == nullptr || queue.Error == nullptr)
		{
			SetError(OutError, FString::Format("DirectStorage I/O: no events for the queue '{}'", QueueNames[index]));
			return false;
		}
	}

	Thread = std::thread([this] { Run(); });
	// The core dstorage.dll mapped for itself: the one beside the executable, unless Windows ships one in System32, which
	// dstorage.dll tries first - so a host log shows which core it runs.
	log::Verbose(
		LogCategory,
		"DirectStorage I/O: '{}' with its core '{}', {}, staging {} MiB, {} file queues of {} entries with CPU "
		"destinations; memory-source GPU queues at the first GPU batch of each priority",
		FString::FromPath(DllPath), FString::FromPath(GetLoadedModulePath("dstoragecore.dll")),
		DescribeConfiguration(MakeConfiguration(Desc)), Desc.StagingMB, IoPriorityCount, QueueCapacity);
	return true;
}

CDirectStorageIoBackend::~CDirectStorageIoBackend ()
{
	if (Thread.joinable())
	{
		{
			const std::lock_guard lock(Mutex);
			bStopping = true;
		}
		SetEvent(WorkEvent);
		Thread.join();
	}
	// Every status entry completed (the I/O thread waited for them; a GPU queue it gave up on is closed), so DirectStorage
	// writes nothing any more.
	DestroyGpuQueues();
	for (uint32 index = 0u; index < FirstGpuQueue; ++index)
	{
		SQueue& queue = Queues[index];
		if (queue.Queue != nullptr)
		{
			queue.Queue->Close();
		}
		ReleaseCom(queue.Statuses);
		ReleaseCom(queue.Queue);
		if (queue.Completion != nullptr)
		{
			CloseHandle(queue.Completion);
		}
	}
	{
		const std::lock_guard lock(FilesMutex);
		if (!Files.empty())
		{
			log::Warning(
				LogCategory,
				"DirectStorage I/O: {} file(s) still open when the backend went (the dispatcher closes its files first)",
				Files.size());
		}
		for (auto& [handle, file] : Files)
		{
			file->Close();
			file->Release();
		}
		Files.clear();
	}
	ReleaseCom(Factory);
	if (WorkEvent != nullptr)
	{
		CloseHandle(WorkEvent);
	}
}

HIoFile CDirectStorageIoBackend::OpenFile (FStringView Path, FString* OutError)
{
	IDStorageFile* file = nullptr;
	if (Path.IsEmpty())
	{
		SetError(OutError, FString("no path to open"));
	}
	else
	{
		// DirectStorage opens sharing reading only (DirectStorageIoBackendTest's share-mode proof), so a DDC writer's rename
		// handle or RemoveFile's - each holds delete access for one call - refuses it with a sharing violation, and a pending
		// delete with access denied: tried again for IoOpenRetryBudgetMs (IoBackend.h; M8 XF5). A missing file fails at once.
		const std::filesystem::path win32 = windows::ToWin32Path(Path.ToPath());
		const auto start = std::chrono::steady_clock::now();
		const auto deadline = start + std::chrono::milliseconds(IoOpenRetryBudgetMs);
		std::chrono::milliseconds sleep { 1 };
		uint32 tries = 1u;
		HRESULT result = Factory->OpenFile(win32.c_str(), IID_PPV_ARGS(&file));
		while (FAILED(result) && IsOpenRefusedForNow(result))
		{
			const auto now = std::chrono::steady_clock::now();
			if (now >= deadline)
			{
				break;
			}
			std::this_thread::sleep_for(std::min<std::chrono::steady_clock::duration>(sleep, deadline - now));
			sleep = std::min(sleep * 2, std::chrono::milliseconds(IoOpenRetryMaxSleepMs));
			file = nullptr;
			result = Factory->OpenFile(win32.c_str(), IID_PPV_ARGS(&file));
			++tries;
		}
		if (FAILED(result))
		{
			file = nullptr;
			const FString retried = tries == 1u
				? FString()
				: FString::Format(
					" ({} tries in {} ms)", tries,
					std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start)
						.count());
			SetError(
				OutError,
				FString::Format("DirectStorage cannot open '{}': {}{}", Path, DescribeResult(result), retried));
		}
	}
	if (file == nullptr)
	{
		OpenFailures.fetch_add(1u, std::memory_order_relaxed);
		return {};
	}
	HIoFile handle;
	{
		const std::lock_guard lock(FilesMutex);
		handle.Value = NextFile++;
		Files.emplace(handle.Value, file);
	}
	FilesOpened.fetch_add(1u, std::memory_order_relaxed);
	return handle;
}

void CDirectStorageIoBackend::CloseFile (HIoFile File)
{
	IDStorageFile* file = nullptr;
	{
		const std::lock_guard lock(FilesMutex);
		const auto it = Files.find(File.Value);
		frt_assert(it != Files.end());   // a handle this backend gave, closed once
		if (it == Files.end())
		{
			return;
		}
		file = it->second;
		Files.erase(it);
	}
	// No read of it is in flight (IIoBackend::CloseFile): its OS handle closes here, outside the lock.
	file->Close();
	file->Release();
}

void CDirectStorageIoBackend::AttachGpuDevice (void* NativeDevice)
{
	{
		const std::lock_guard lock(Mutex);
		if (AttachedDevice == NativeDevice)
		{
			return;
		}
		AttachedDevice = NativeDevice;
		DetachedAt = std::chrono::steady_clock::now();
	}
	SetEvent(WorkEvent);
	if (NativeDevice != nullptr)
	{
		return;   // the next GPU batch makes the queues on it, once the earlier device's have reported and gone
	}
	// Detach (M8 decision 16): every GPU batch reported and the GPU queues gone - the I/O thread gives them GpuDrainTimeout,
	// then fails what is left. A little more here, so a stuck I/O thread cannot hold the renderer's shutdown for ever.
	std::unique_lock lock(Mutex);
	if (!GpuChanged.wait_for(
		lock, GpuDrainTimeout + std::chrono::seconds(2),
		[this] { return GpuBatchesUnreported == 0u && !bGpuQueuesLive; }))
	{
		log::Error(
			LogCategory,
			"DirectStorage I/O: the device's detach goes on with {} GPU batch(es) unreported and the GPU queues "
			"still there after {} s",
			GpuBatchesUnreported, GpuDrainTimeout.count() + 2);
	}
}

HIoBatch CDirectStorageIoBackend::Issue (
	std::span<const SIoRead> Reads,
	std::span<const uint32> GroupEnds,
	EIoPriority Priority,
	IIoCompletionSink& Sink)
{
	auto batch = std::make_unique<SBatch>();
	batch->Sink = &Sink;
	const uint32 priority = std::min(static_cast<uint32>(Priority), IoPriorityCount - 1u);
	batch->Reads.resize(Reads.size());
	batch->Groups.resize(GroupEnds.size());
	// A GPU batch: every read writes a GPU resource (a batch that mixes them with CPU reads refuses its GPU writes).
	batch->bGpu = !Reads.empty()
		&& std::all_of(Reads.begin(), Reads.end(), [] (const SIoRead& Read) { return Read.NativeResource != nullptr; });
	batch->Queue = batch->bGpu ? FirstGpuQueue + priority : priority;
	if (batch->bGpu)
	{
		const std::lock_guard lock(Mutex);
		batch->Device = AttachedDevice;
	}
	else
	{
		const std::lock_guard lock(FilesMutex);
		for (size_t index = 0u; index < Reads.size(); ++index)
		{
			const SIoRead& read = Reads[index];
			SRead& resolved = batch->Reads[index];
			const auto file = Files.find(read.File.Value);
			resolved.File = file != Files.end() ? file->second : nullptr;
			resolved.Offset = read.Offset;
			resolved.Memory = read.Memory;
		}
	}
	const uint32 maxGpuBytes = GetMaxReadBytes();
	// A group's reads, its status entry, - a GPU group closing its batch - the batch's signal, and the slice's set-event, in
	// one slice.
	const uint32 groupOverhead = batch->bGpu ? 3u : 2u;

	uint32 requests = 0u;
	uint32 begin = 0u;
	for (uint32 index = 0u; index < GroupEnds.size(); ++index)
	{
		// Strictly ascending ends, the last at Reads.size() (IIoBackend::Issue); a malformed end is clamped.
		frt_assert(GroupEnds[index] > begin && GroupEnds[index] <= Reads.size());
		const uint32 end = std::clamp<uint32>(GroupEnds[index], begin, static_cast<uint32>(Reads.size()));
		SGroup& group = batch->Groups[index];
		group.Batch = batch.get();
		group.Index = index;
		group.Begin = begin;
		group.End = end;
		// Every read is checked, so the group's flag says whether any read is refused (as the fake's does); the first that
		// fails names the group's failure and its log line.
		for (uint32 read = begin; read < end; ++read)
		{
			SRead& resolved = batch->Reads[read];
			resolved.Size = Reads[read].Size;
			resolved.CancelTag = Reads[read].CancelTag;
			const SCheck check = batch->bGpu
				? CheckGpuWrite(Reads[read], batch->Device, maxGpuBytes, resolved)
				: CheckRead(Reads[read], resolved, StagingBytes);
			if (check.Why.IsEmpty())
			{
				group.Requests += resolved.Size != 0u ? 1u : 0u;
				continue;
			}
			if (!group.FailedAtIssue())
			{
				group.FailedRead = read;
				log::Warning(
					LogCategory, "DirectStorage I/O: read {} of group {} {}: {}", read, index,
					check.bRefused ? "refused" : "fails", check.Why);
			}
			group.bRefused |= check.bRefused;
			group.bInvalid |= !check.bRefused;
		}
		if (!group.FailedAtIssue() && group.Requests + groupOverhead > MaxSliceEntries)
		{
			group.bRefused = true;
			group.FailedRead = begin;
			log::Warning(
				LogCategory,
				"DirectStorage I/O: group {} has {} reads, more than one submission slice of {} entries holds", index,
				group.Requests, MaxSliceEntries);
		}
		if (group.FailedAtIssue())
		{
			group.Requests = 0u;
		}
		else if (batch->bGpu)
		{
			++batch->ToTake;
		}
		requests += group.Requests;
		begin = end;
	}
	frt_assert(begin == Reads.size());   // the last group ends at the last read

	BatchesIssued.fetch_add(1u, std::memory_order_relaxed);
	ReadsIssued.fetch_add(Reads.size(), std::memory_order_relaxed);
	const uint32 groupCount = static_cast<uint32>(batch->Groups.size());
	HIoBatch handle;
	{
		const std::lock_guard lock(Mutex);
		handle.Value = NextBatch++;
		batch->Id = handle.Value;
		batch->Unreported = groupCount;
		if (batch->bGpu && batch->ToTake != 0u)
		{
			// Its groups that go on the queue wait there; the ones that failed at Issue are reported with the batch.
			++GpuBatchesUnreported;
			for (SGroup& group : batch->Groups)
			{
				if (!group.FailedAtIssue())
				{
					Queues[batch->Queue].Waiting.push_back(&group);
				}
			}
		}
		else
		{
			for (SGroup& group : batch->Groups)
			{
				if (group.FailedAtIssue() || group.Requests == 0u)
				{
					Ready.push_back(&group);
				}
				else
				{
					Queues[batch->Queue].Waiting.push_back(&group);
				}
			}
		}
		GroupsInFlight.fetch_add(groupCount, std::memory_order_relaxed);
		ReadsInFlight.fetch_add(requests, std::memory_order_relaxed);
		if (groupCount != 0u)
		{
			Batches.emplace(handle.Value, std::move(batch));
		}
	}
	if (groupCount != 0u)
	{
		SetEvent(WorkEvent);
	}
	return handle;
}

void CDirectStorageIoBackend::Cancel (uint64 TagMask, uint64 TagValue)
{
	CancelCalls.fetch_add(1u, std::memory_order_relaxed);
	bool bAny = false;
	{
		const std::lock_guard lock(Mutex);
		for (auto& [id, batch] : Batches)
		{
			for (SGroup& group : batch->Groups)
			{
				if (group.State == EGroupState::Reported || group.bCancelled)
				{
					continue;
				}
				for (uint32 read = group.Begin; read < group.End; ++read)
				{
					if ((batch->Reads[read].CancelTag & TagMask) == TagValue)
					{
						group.bCancelled = true;
						group.bCancelCall = true;
						group.CancelledRead = read;
						bAny = true;
						break;
					}
				}
			}
		}
		// The queues hear it before any group issued after this call is enqueued (Run takes both under this lock).
		if (bAny)
		{
			PendingCancels.emplace_back(TagMask, TagValue);
		}
	}
	if (bAny)
	{
		SetEvent(WorkEvent);
	}
}

bool CDirectStorageIoBackend::GetGpuFence (HIoBatch Batch, SNativeFence& Out) const
{
	const std::lock_guard lock(FenceMutex);
	const auto it = GpuFences.find(Batch.Value);
	if (it == GpuFences.end())
	{
		Out = SNativeFence {};
		return false;
	}
	Out = it->second;
	return true;
}

SIoBackendStats CDirectStorageIoBackend::GetStats () const
{
	SIoBackendStats stats;
	stats.FilesOpened = FilesOpened.load(std::memory_order_relaxed);
	stats.OpenFailures = OpenFailures.load(std::memory_order_relaxed);
	stats.BatchesIssued = BatchesIssued.load(std::memory_order_relaxed);
	stats.ReadsIssued = ReadsIssued.load(std::memory_order_relaxed);
	stats.BytesRead = BytesRead.load(std::memory_order_relaxed);
	stats.GroupsFailed = GroupsFailed.load(std::memory_order_relaxed);
	stats.CancelCalls = CancelCalls.load(std::memory_order_relaxed);
	stats.ReadsInFlight = ReadsInFlight.load(std::memory_order_relaxed);
	stats.GroupsInFlight = GroupsInFlight.load(std::memory_order_relaxed);
	{
		const std::lock_guard lock(FilesMutex);
		stats.FilesOpen = Files.size();
	}
	return stats;
}


// ---- the I/O thread ----

void CDirectStorageIoBackend::Run ()
{
	ConfigureThread("FRT I/O", EThreadPriority::AboveNormal);

	std::vector<std::pair<uint64, uint64>> cancels;
	std::vector<SGroup*> slices;
	std::array<uint32, QueueCount> sliceEnds {};
	std::vector<SReport> reports;
	// At most 17 handles: the work event, then each existing queue's completion and error events.
	std::vector<HANDLE> handles;
	std::vector<uint32> handleQueues;   // per handle past the work event: the queue index, + QueueCount for an error event
	auto nextStopWarning = std::chrono::steady_clock::now();
	for (;;)
	{
		RetrieveErrorRecords();
		ManageGpuQueues();

		bool bMoreToSlice = false;
		{
			const std::lock_guard lock(Mutex);
			if (bStopping && !bStopSeen)
			{
				// Shutdown: whatever is left fails as cancelled once DirectStorage is done with it.
				bStopSeen = true;
				DetachedAt = std::chrono::steady_clock::now();
				nextStopWarning = DetachedAt + std::chrono::seconds(10);
				for (auto& [id, batch] : Batches)
				{
					for (SGroup& group : batch->Groups)
					{
						if (group.State != EGroupState::Reported && !group.bCancelled)
						{
							group.bCancelled = true;
							group.CancelledRead = group.Begin;
						}
					}
				}
				PendingCancels.emplace_back(0u, 0u);
			}
			cancels.swap(PendingCancels);
			bMoreToSlice = FormSlices(slices, sliceEnds);
		}

		// Cancels first: none of them may reach a request enqueued below. File queues only: a GPU write runs to its end, its
		// mark fails its group (see "Groups and cancel" in the file comment).
		for (const auto& [mask, value] : cancels)
		{
			for (uint32 index = 0u; index < FirstGpuQueue; ++index)
			{
				if (Queues[index].Queue != nullptr)
				{
					Queues[index].Queue->CancelRequestsWithTag(mask, value);
				}
			}
		}
		cancels.clear();
		uint32 sliceBegin = 0u;
		for (uint32 index = 0u; index < QueueCount; ++index)
		{
			if (sliceEnds[index] > sliceBegin)
			{
				EnqueueSlice(
					index, std::span<SGroup* const>(slices).subspan(sliceBegin, sliceEnds[index] - sliceBegin));
			}
			sliceBegin = sliceEnds[index];
		}
		slices.clear();

		CollectReports(reports);
		if (!reports.empty())
		{
			DeliverReports(reports);
			reports.clear();
		}

		bool bInFlight = false;
		bool bStopped = false;
		bool bRetireDue = false;
		{
			const std::lock_guard lock(Mutex);
			bStopped = bStopSeen && Batches.empty();
			bInFlight = !Batches.empty();
			// A detached device's GPU queues go once its last GPU batch reported - perhaps in this round, woken by the last
			// signal its queue's event gets, with nothing else in flight to wake the next: that round comes at once.
			bRetireDue = GpuQueueDevice != nullptr && (AttachedDevice != GpuQueueDevice || bStopSeen)
				&& !HasUnreportedGpuBatchOnLocked(GpuQueueDevice);
		}
		if (bStopped)
		{
			break;
		}
		if (bStopSeen && std::chrono::steady_clock::now() >= nextStopWarning)
		{
			const std::lock_guard lock(Mutex);
			log::Warning(
				LogCategory, "DirectStorage I/O: still waiting at shutdown for {} group(s) after {} s",
				GroupsInFlight.load(std::memory_order_relaxed),
				std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - DetachedAt)
					.count());
			nextStopWarning += std::chrono::seconds(10);
		}
		if (bMoreToSlice || bRetireDue)
		{
			continue;   // another slice fits now (query the queue again), or the GPU queues retire
		}
		handles.assign(1u, WorkEvent);
		handleQueues.clear();
		for (uint32 index = 0u; index < QueueCount; ++index)
		{
			if (Queues[index].Queue != nullptr)
			{
				handles.push_back(Queues[index].Completion);
				handleQueues.push_back(index);
				handles.push_back(Queues[index].Error);
				handleQueues.push_back(QueueCount + index);
			}
		}
		// The events cover every enqueued group (each file slice and each GPU batch sets its queue's completion event); the
		// timeout only bounds a wait while something is in flight, and paces the shutdown warning and the GPU drain.
		const DWORD woke = WaitForMultipleObjects(
			static_cast<DWORD>(handles.size()), handles.data(), FALSE, bInFlight ? 1000u : INFINITE);
		// A wait on several handles resets only the auto-reset event it returns for: the completion events need no
		// memory (every enqueued status is polled), an error event's signal does.
		if (woke > WAIT_OBJECT_0 && woke < WAIT_OBJECT_0 + handles.size()
			&& handleQueues[woke - WAIT_OBJECT_0 - 1u] >= QueueCount)
		{
			SignalledErrors[handleQueues[woke - WAIT_OBJECT_0 - 1u] - QueueCount] = true;
		}
		else if (woke == WAIT_FAILED)
		{
			// Cannot happen while the handles live; never spin if it does.
			log::Error(LogCategory, "DirectStorage I/O: waiting failed: {}", GetSystemErrorMessage(GetLastError()));
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
	}
}

void CDirectStorageIoBackend::RetrieveErrorRecords ()
{
	for (uint32 index = 0u; index < QueueCount; ++index)
	{
		SQueue& queue = Queues[index];
		if (queue.Queue == nullptr)
		{
			SignalledErrors[index] = false;
			continue;
		}
		// The event is auto-reset: the wait that woke on it took its signal (SignalledErrors), any other is still set.
		const bool bSignalled =
			std::exchange(SignalledErrors[index], false) || WaitForSingleObject(queue.Error, 0u) == WAIT_OBJECT_0;
		if (!bSignalled)
		{
			continue;
		}
		// Once per signal (dstorage.h).
		DSTORAGE_ERROR_RECORD record {};
		queue.Queue->RetrieveErrorRecord(&record);
		if (record.FailureCount == 0u)
		{
			continue;
		}
		const DSTORAGE_ERROR_FIRST_FAILURE& first = record.FirstFailure;
		if (first.CommandType == DSTORAGE_COMMAND_TYPE_REQUEST
			&& first.Request.Request.Options.SourceType == DSTORAGE_REQUEST_SOURCE_MEMORY)
		{
			const DSTORAGE_REQUEST& request = first.Request.Request;
			queue.LastFailure = SFailureRecord {
				true, request.Source.Memory.Source, 0u, request.Source.Memory.Size, request.CancellationTag
			};
			log::Warning(
				LogCategory,
				"DirectStorage I/O: queue '{}': {} request(s) failed; the first: {} writing {} bytes from memory into "
				"a GPU resource (destination type {})",
				QueueNames[index], record.FailureCount, DescribeResult(first.HResult), request.Source.Memory.Size,
				static_cast<uint32>(request.Options.DestinationType));
		}
		else if (first.CommandType == DSTORAGE_COMMAND_TYPE_REQUEST)
		{
			const DSTORAGE_REQUEST& request = first.Request.Request;
			queue.LastFailure = SFailureRecord {
				true, request.Destination.Memory.Buffer, request.Source.File.Offset, request.Source.File.Size,
				request.CancellationTag
			};
			log::Warning(
				LogCategory,
				"DirectStorage I/O: queue '{}': {} request(s) failed; the first: {} reading {} bytes at offset {} "
				"of '{}'",
				QueueNames[index], record.FailureCount, DescribeResult(first.HResult), request.Source.File.Size,
				request.Source.File.Offset, FString::FromWide(first.Request.Filename));
		}
		else
		{
			queue.LastFailure = {};
			log::Warning(
				LogCategory, "DirectStorage I/O: queue '{}': {} command(s) failed; the first, of type {}: {}",
				QueueNames[index], record.FailureCount, static_cast<int32>(first.CommandType),
				DescribeResult(first.HResult));
		}
		if (index >= FirstGpuQueue && !std::exchange(bGpuErrorLogged, true))
		{
			log::Warning(
				LogCategory,
				"DirectStorage I/O: after a failed GPU write DirectStorage 1.3.0 fails every later GPU write on this "
				"device, on every queue, until all its queues and its factory are released (the backend's checks at Issue exist to keep "
				"such a write from reaching it)");
		}
	}
}

bool CDirectStorageIoBackend::AreFileReadsInFlightLocked () const
{
	for (uint32 index = 0u; index < FirstGpuQueue; ++index)
	{
		// Every enqueued request is followed by its group's status entry, and the entries complete in enqueue order, each
		// once DirectStorage completed every request before it: the queue's last entry tells, read or not.
		const SQueue& queue = Queues[index];
		if (!queue.Enqueued.empty() && !queue.Statuses->IsComplete(queue.Enqueued.back()->StatusIndex))
		{
			return true;
		}
	}
	return false;
}

bool CDirectStorageIoBackend::HasUnreportedGpuBatchOnLocked (void* Device) const
{
	for (const auto& [id, batch] : Batches)
	{
		if (batch->bGpu && batch->ToTake != 0u && batch->Device == Device)
		{
			return true;   // a GPU batch with groups on the queues stays in Batches until its groups are reported
		}
	}
	return false;
}

void CDirectStorageIoBackend::ManageGpuQueues ()
{
	// What to do, decided under the lock; the DirectStorage calls outside it (this thread alone makes and destroys queues).
	void* current = nullptr;
	bool bRetire = false;
	bool bAbandon = false;
	bool bRemoved = false;
	std::array<bool, IoPriorityCount> create {};
	uint32 givenUp = 0u;
	{
		const std::lock_guard lock(Mutex);
		current = GpuQueueDevice;
		bHoldFileSlices = false;
		const auto now = std::chrono::steady_clock::now();
		if (current != nullptr && (AttachedDevice != current || bStopSeen))
		{
			// Detached (or shutting down): the queues go once the device's GPU batches reported, or after GpuDrainTimeout.
			if (!HasUnreportedGpuBatchOnLocked(current))
			{
				bRetire = true;
			}
			else
			{
				bAbandon = now - DetachedAt >= GpuDrainTimeout;
			}
		}
		else if (current != nullptr && GpuBatchesUnreported != 0u)
		{
			// A removed device (decision 9): its fences read UINT64_MAX, and its batches fail once their statuses complete -
			// which DirectStorage may never do for a removed device's requests, so they get GpuDrainTimeout from the first
			// such reading, as a detached device's do, and then the queues close. (The queues are on the attached device
			// here, which every unreported GPU batch is for: an earlier device's reported before they moved.)
			if (!GpuRemovedAt.has_value())
			{
				for (uint32 index = FirstGpuQueue; index < QueueCount; ++index)
				{
					if (Queues[index].Fence != nullptr && Queues[index].Fence->GetCompletedValue() == UINT64_MAX)
					{
						GpuRemovedAt = now;
						log::Error(
							LogCategory,
							"DirectStorage I/O: the renderer's device was removed (a GPU queue's fence reads UINT64_MAX): "
							"its GPU batches fail as their statuses complete, or after {} s",
							GpuDrainTimeout.count());
						break;
					}
				}
			}
			bRemoved = GpuRemovedAt.has_value();
			bAbandon = bRemoved && now - *GpuRemovedAt >= GpuDrainTimeout;
		}
		if (!bRetire && !bAbandon)
		{
			// DirectStorage 1.3.0 may register buffers on the ring its file reads use as it makes the queue (see the file
			// comment): a queue is made only once every file group enqueued is complete, and none is made after such a wait
			// for a device the renderer no longer has.
			const bool bFileReads = GpuBatchesUnreported != 0u && AreFileReadsInFlightLocked();
			void* device = current;
			bool bMake = false;
			for (uint32 priority = 0u; priority < IoPriorityCount; ++priority)
			{
				const SQueue& queue = Queues[FirstGpuQueue + priority];
				if (queue.Waiting.empty() || queue.Queue != nullptr)
				{
					continue;
				}
				if (bFileReads)
				{
					// Its queue would wait for the file reads: a batch for a device detached meanwhile, or any once the backend
					// began to shut down, fails now, unwritten - nothing of it reached DirectStorage. A detach so waits for no
					// file read, and no queue is made on a device the renderer may release once the detach returned.
					std::vector<SBatch*> gone;
					for (const SGroup* group : queue.Waiting)
					{
						if ((bStopSeen || group->Batch->Device != AttachedDevice)
							&& std::find(gone.begin(), gone.end(), group->Batch) == gone.end())
						{
							gone.push_back(group->Batch);
						}
					}
					for (SBatch* batch : gone)
					{
						FailGpuBatchLocked(*batch);
					}
					givenUp += static_cast<uint32>(gone.size());
					if (queue.Waiting.empty())
					{
						continue;
					}
				}
				void* const wanted = queue.Waiting.front()->Batch->Device;
				if (device == nullptr)
				{
					device = wanted;   // the first GPU queue picks the device
				}
				create[priority] = wanted == device;
				bMake |= create[priority] && !queue.bCreateFailed;
			}
			// No file slice until every file group enqueued is complete, then the queue.
			bHoldFileSlices = bMake && bFileReads;
			if (bHoldFileSlices)
			{
				create = {};
			}
			else
			{
				current = device;
				GpuQueueDevice = device;
			}
		}
	}

	if (givenUp != 0u)
	{
		log::Warning(
			LogCategory,
			"DirectStorage I/O: {} GPU batch(es) fail unwritten: their device was detached, or the backend began to shut "
			"down, while their GPU queue waited for the file reads in flight",
			givenUp);
	}
	if (bAbandon)
	{
		uint32 failed = 0u;
		{
			const std::lock_guard lock(Mutex);
			std::vector<SBatch*> left;
			for (auto& [id, batch] : Batches)
			{
				if (batch->bGpu && batch->ToTake != 0u && batch->Device == current)
				{
					left.push_back(batch.get());
				}
			}
			std::sort(left.begin(), left.end(), [] (const SBatch* A, const SBatch* B) { return A->Id < B->Id; });
			for (SBatch* batch : left)
			{
				FailGpuBatchLocked(*batch);
				++failed;
			}
		}
		log::Error(
			LogCategory,
			"DirectStorage I/O: {} GPU batch(es) not reported {} s after their device {}: their groups fail, and the GPU "
			"queues close",
			failed, GpuDrainTimeout.count(),
			bRemoved ? "was removed" : "was detached or the backend began to shut down");
		bRetire = true;
	}
	if (bRetire)
	{
		DestroyGpuQueues();
		{
			const std::lock_guard lock(Mutex);
			GpuQueueDevice = nullptr;
			GpuRemovedAt.reset();
			bGpuQueuesLive = false;
			GpuChanged.notify_all();
		}
		SetEvent(WorkEvent);   // another round at once: a batch waiting for the next device makes its queues there
		return;
	}
	for (uint32 priority = 0u; priority < IoPriorityCount; ++priority)
	{
		if (!create[priority])
		{
			continue;
		}
		if (Queues[FirstGpuQueue + priority].bCreateFailed || !CreateGpuQueue(FirstGpuQueue + priority, current))
		{
			// Its waiting batches for this device fail, refused; later ones too, until the device changes.
			const std::lock_guard lock(Mutex);
			std::vector<SBatch*> batches;
			for (SGroup* group : Queues[FirstGpuQueue + priority].Waiting)
			{
				if (group->Batch->Device == current
					&& std::find(batches.begin(), batches.end(), group->Batch) == batches.end())
				{
					batches.push_back(group->Batch);
				}
			}
			for (SBatch* batch : batches)
			{
				for (SGroup& group : batch->Groups)
				{
					group.bRefused = true;
					group.FailedRead = group.Begin;
				}
				FailGpuBatchLocked(*batch);
			}
			continue;
		}
		const std::lock_guard lock(Mutex);
		bGpuQueuesLive = true;
	}
}

bool CDirectStorageIoBackend::CreateGpuQueue (uint32 Index, void* Device)
{
	SQueue& queue = Queues[Index];
	DSTORAGE_QUEUE_DESC desc {};
	desc.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
	desc.Capacity = QueueCapacity;
	desc.Priority = QueuePriorities[Index - FirstGpuQueue];
	desc.Name = QueueNames[Index];
	desc.Device = static_cast<ID3D12Device*>(Device);
	HRESULT result = Factory->CreateQueue(&desc, IID_PPV_ARGS(&queue.Queue));
	if (SUCCEEDED(result))
	{
		result = Factory->CreateStatusArray(QueueCapacity, StatusNames[Index], IID_PPV_ARGS(&queue.Statuses));
	}
	if (SUCCEEDED(result))
	{
		result = static_cast<ID3D12Device*>(Device)->CreateFence(0u, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&queue.Fence));
	}
	if (SUCCEEDED(result))
	{
		queue.Completion = CreateEventW(nullptr, FALSE, FALSE, nullptr);
		queue.Error = queue.Queue->GetErrorEvent();
		result = queue.Completion != nullptr && queue.Error != nullptr ? S_OK : HRESULT_FROM_WIN32(GetLastError());
	}
	if (FAILED(result))
	{
		if (queue.Queue != nullptr)
		{
			queue.Queue->Close();
		}
		ReleaseCom(queue.Statuses);
		ReleaseCom(queue.Queue);
		ReleaseCom(queue.Fence);
		if (queue.Completion != nullptr)
		{
			CloseHandle(queue.Completion);
			queue.Completion = nullptr;
		}
		queue.Error = nullptr;
		queue.bCreateFailed = true;
		log::Error(
			LogCategory,
			"DirectStorage I/O: the memory-source queue '{}' could not be made on the renderer's device: {}; its GPU "
			"writes are refused",
			QueueNames[Index], DescribeResult(result));
		return false;
	}
	queue.LastFenceValue = 0u;
	queue.NextStatus = 0u;
	queue.StatusesInUse = 0u;
	queue.LastFailure = {};
	log::Verbose(
		LogCategory, "DirectStorage I/O: memory-source queue '{}' of {} entries made on the renderer's device",
		QueueNames[Index], QueueCapacity);
	return true;
}

void CDirectStorageIoBackend::DestroyGpuQueues ()
{
	{
		// GetGpuFence answers nothing for a fence about to go.
		const std::lock_guard lock(FenceMutex);
		GpuFences.clear();
		ReportedGpuBatches.clear();
	}
	for (uint32 index = FirstGpuQueue; index < QueueCount; ++index)
	{
		SQueue& queue = Queues[index];
		queue.bCreateFailed = false;
		if (queue.Queue == nullptr)
		{
			continue;
		}
		// Closed first: it completes nothing afterwards (dstorage.h), which a queue given up on needs.
		queue.Queue->Close();
		ReleaseCom(queue.Statuses);
		ReleaseCom(queue.Queue);
		ReleaseCom(queue.Fence);
		CloseHandle(queue.Completion);
		queue.Completion = nullptr;
		queue.Error = nullptr;
		SignalledErrors[index] = false;
	}
}

void CDirectStorageIoBackend::FailGpuBatchLocked (SBatch& Batch)
{
	// Every group of it not reported yet goes to Ready, in group order, so the batch still reports whole.
	SQueue& queue = Queues[Batch.Queue];
	std::erase_if(queue.Waiting, [&] (const SGroup* Group) { return Group->Batch == &Batch; });
	std::erase_if(queue.Enqueued, [&] (const SGroup* Group) { return Group->Batch == &Batch; });
	std::erase(queue.InFlight, &Batch);
	for (SGroup& group : Batch.Groups)
	{
		if (group.State == EGroupState::Reported)
		{
			continue;
		}
		if (group.State == EGroupState::Enqueued && !group.bSkipped && !group.bStatusRead && queue.StatusesInUse != 0u)
		{
			--queue.StatusesInUse;   // its queue is about to close: the entry is never read
		}
		group.bAbandoned = !group.FailedAtIssue();
		group.State = EGroupState::Waiting;
		Ready.push_back(&group);
	}
}

bool CDirectStorageIoBackend::FormSlices (std::vector<SGroup*>& OutSlices, std::array<uint32, QueueCount>& OutSliceEnds)
{
	bool bMore = false;
	for (uint32 index = 0u; index < QueueCount; ++index)
	{
		SQueue& queue = Queues[index];
		const bool bGpu = index >= FirstGpuQueue;
		// A file group marked before it was enqueued never reaches the queue. (A GPU one goes on empty: its batch reports whole.)
		while (!bGpu && !queue.Waiting.empty() && queue.Waiting.front()->bCancelled)
		{
			Ready.push_back(queue.Waiting.front());
			queue.Waiting.pop_front();
		}
		// A file queue takes nothing while a GPU queue waits to be made (ManageGpuQueues).
		if (!queue.Waiting.empty() && queue.Queue != nullptr && (bGpu || !bHoldFileSlices))
		{
			DSTORAGE_QUEUE_INFO info {};
			queue.Queue->Query(&info);
			const uint32 autoSubmit = info.RequestCountUntilAutoSubmit;
			const uint32 limit =
				std::min<uint32>({ MaxSliceEntries, autoSubmit > 0u ? autoSubmit - 1u : 0u, info.EmptySlotCount });
			uint32 entries = 1u;   // the slice's set-event
			uint32 taken = 0u;
			while (!queue.Waiting.empty())
			{
				SGroup* group = queue.Waiting.front();
				if (!bGpu && group->bCancelled)
				{
					Ready.push_back(group);
					queue.Waiting.pop_front();
					continue;
				}
				SBatch& batch = *group->Batch;
				if (bGpu && batch.Device != GpuQueueDevice)
				{
					break;   // the GPU queues move to its device once the earlier device's batches reported
				}
				const bool bSkip = bGpu && group->bCancelled;
				const bool bCloses = bGpu && batch.Taken + 1u == batch.ToTake;
				// Its reads and its status entry; a GPU batch's last group, the batch's signal too.
				const uint32 needed = (bSkip ? 0u : group->Requests + 1u) + (bCloses ? 1u : 0u);
				if (entries + needed > limit || (!bSkip && queue.StatusesInUse == QueueCapacity))
				{
					break;
				}
				if (!bSkip)
				{
					group->StatusIndex = queue.NextStatus;
					queue.NextStatus = (queue.NextStatus + 1u) % QueueCapacity;
					++queue.StatusesInUse;
					queue.Enqueued.push_back(group);
				}
				group->bSkipped = bSkip;
				group->bClosesBatch = bCloses;
				group->State = EGroupState::Enqueued;
				if (bGpu)
				{
					++batch.Taken;
					if (bCloses)
					{
						batch.FenceValue = ++queue.LastFenceValue;
						queue.InFlight.push_back(&batch);
						const std::lock_guard lock(FenceMutex);
						GpuFences.insert_or_assign(batch.Id, SNativeFence { queue.Fence, batch.FenceValue });
					}
				}
				OutSlices.push_back(group);
				entries += needed;
				++taken;
				queue.Waiting.pop_front();
			}
			// More fits only once this slice is submitted and the queue queried again (the next group's reads, status and
			// set-event in the slots this slice leaves); otherwise a completion frees room.
			bMore |= taken != 0u && !queue.Waiting.empty() && queue.StatusesInUse < QueueCapacity
				&& entries + queue.Waiting.front()->Requests + (bGpu ? 3u : 2u) <= info.EmptySlotCount
				&& (!bGpu || queue.Waiting.front()->Batch->Device == GpuQueueDevice);
		}
		OutSliceEnds[index] = static_cast<uint32>(OutSlices.size());
	}
	return bMore;
}

void CDirectStorageIoBackend::EnqueueSlice (uint32 QueueIndex, std::span<SGroup* const> Groups)
{
	SQueue& queue = Queues[QueueIndex];
	const bool bGpu = QueueIndex >= FirstGpuQueue;
	// A signal takes a slice entry, and so does the slice's set-event: fewer signals than entries.
	std::array<uint64, MaxSliceEntries> signals {};
	uint32 signalCount = 0u;
	for (const SGroup* group : Groups)
	{
		const SBatch& batch = *group->Batch;
		if (!group->bSkipped)
		{
			for (uint32 index = group->Begin; index < group->End; ++index)
			{
				const SRead& read = batch.Reads[index];
				if (read.Size == 0u)
				{
					continue;
				}
				DSTORAGE_REQUEST request {};
				request.Options.CompressionFormat = DSTORAGE_COMPRESSION_FORMAT_NONE;
				if (bGpu)
				{
					// A memory-source write into a texture in COMMON (M8 decisions 3, 6) or a buffer in COMMON (M9a decision 27).
					request.Options.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
					request.Source.Memory.Source = read.Source;
					request.Source.Memory.Size = read.Size;
					if (read.bBuffer)
					{
						request.Options.DestinationType = DSTORAGE_REQUEST_DESTINATION_BUFFER;
						request.Destination.Buffer.Resource = read.Resource;
						request.Destination.Buffer.Offset = read.BufferOffset;
						request.Destination.Buffer.Size = read.Size;
					}
					else if (read.bRegion)
					{
						request.Options.DestinationType = DSTORAGE_REQUEST_DESTINATION_TEXTURE_REGION;
						request.Destination.Texture.Resource = read.Resource;
						request.Destination.Texture.SubresourceIndex = read.FirstSubresource;
						request.Destination.Texture.Region = read.Region;
					}
					else
					{
						request.Options.DestinationType = DSTORAGE_REQUEST_DESTINATION_MULTIPLE_SUBRESOURCES_RANGE;
						request.Destination.MultipleSubresourcesRange.Resource = read.Resource;
						request.Destination.MultipleSubresourcesRange.FirstSubresource = read.FirstSubresource;
						request.Destination.MultipleSubresourcesRange.NumSubresources = read.SubresourceCount;
					}
				}
				else
				{
					request.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
					request.Options.DestinationType = DSTORAGE_REQUEST_DESTINATION_MEMORY;
					request.Source.File.Source = read.File;
					request.Source.File.Offset = read.Offset;
					request.Source.File.Size = read.Size;
					request.Destination.Memory.Buffer = read.Memory;
					request.Destination.Memory.Size = read.Size;
				}
				request.UncompressedSize = read.Size;
				request.CancellationTag = read.CancelTag;
				queue.Queue->EnqueueRequest(&request);
			}
			queue.Queue->EnqueueStatus(queue.Statuses, group->StatusIndex);
		}
		if (group->bClosesBatch)
		{
			// Decision 9: the batch's fence value (the slice's set-event below follows it).
			queue.Queue->EnqueueSignal(queue.Fence, batch.FenceValue);
			frt_assert(signalCount < signals.size());
			signals[signalCount++] = batch.FenceValue;
		}
	}
	// The statuses before it complete for this event, the file groups' and the GPU groups' alike, so the I/O thread reads
	// them - and frees their ring slots - as each slice completes.
	queue.Queue->EnqueueSetEvent(queue.Completion);
	queue.Queue->Submit();   // after each slice; the slice never reached the auto-submit point
	for (uint32 index = 0u; index < signalCount; ++index)
	{
		// After the Submit (decision 9): the event fires once the fence reached the value, whichever of it and the slice's
		// set-event comes last.
		if (const HRESULT result = queue.Fence->SetEventOnCompletion(signals[index], queue.Completion); FAILED(result))
		{
			log::Error(
				LogCategory, "DirectStorage I/O: queue '{}': SetEventOnCompletion({}) failed: {}",
				QueueNames[QueueIndex], signals[index], DescribeResult(result));
		}
	}
}

uint32 CDirectStorageIoBackend::NameFailedRead (const SGroup& Group, const SQueue& Queue) const
{
	const SBatch& batch = *Group.Batch;
	uint32 first = Group.End;
	for (uint32 index = Group.Begin; index < Group.End; ++index)
	{
		const SRead& read = batch.Reads[index];
		if (read.Size == 0u)
		{
			continue;
		}
		first = std::min(first, index);
		// The queue's latest error record names a request: this group's when the buffer and range match.
		const void* const memory = read.Resource != nullptr ? read.Source : read.Memory;
		const uint64 offset = read.Resource != nullptr ? 0u : read.Offset;
		if (Queue.LastFailure.bValid && Queue.LastFailure.Memory == memory && Queue.LastFailure.Offset == offset
			&& Queue.LastFailure.Size == read.Size && Queue.LastFailure.CancelTag == read.CancelTag)
		{
			return index;
		}
	}
	return first < Group.End ? first : Group.Begin;
}

SReport CDirectStorageIoBackend::MakeReport (SGroup& Group, HRESULT Result, const SQueue* Queue) const
{
	SReport report;
	report.Group = &Group;
	report.Result = Result;
	if (Group.FailedAtIssue())
	{
		report.bFailed = true;
		report.FirstFailure = Group.FailedRead;
	}
	else if (Group.bCancelled)
	{
		// The mark fails the group whatever its status says. It is bCancelled (IoBackend.h) when a Cancel call marked
		// it and nothing else failed it: not the shutdown's mark, not a group given up, and not one whose status entry
		// failed on its own. A file group's status fails with ERROR_OPERATION_ABORTED when DirectStorage aborted its
		// read for the Cancel (seen on DirectStorage 1.3.0, though dstorage.h says a cancelled request is no failure):
		// that one is the cancel's. The entry is one status for the group's reads, so a group whose other read failed
		// too may still say bCancelled (IoBackend.h's limit). A GPU write runs to its end, so a GPU group's failed
		// status is always its own.
		const bool bCancelAlone =
			SUCCEEDED(Result) || (!Group.Batch->bGpu && Result == HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED));
		report.bFailed = true;
		report.bCancelled = Group.bCancelCall && !Group.bAbandoned && bCancelAlone;
		report.FirstFailure = Group.CancelledRead;
	}
	else if (Group.bAbandoned)
	{
		report.bFailed = true;
		report.FirstFailure = Group.Begin;
	}
	else if (FAILED(Result))
	{
		report.bFailed = true;
		report.FirstFailure = Queue != nullptr ? NameFailedRead(Group, *Queue) : Group.Begin;
	}
	Group.State = EGroupState::Reported;
	return report;
}

void CDirectStorageIoBackend::CollectReports (std::vector<SReport>& OutReports)
{
	const std::lock_guard lock(Mutex);
	for (uint32 index = 0u; index < FirstGpuQueue; ++index)
	{
		SQueue& queue = Queues[index];
		// In enqueue order: a status entry completes only after every request enqueued before it.
		while (!queue.Enqueued.empty() && queue.Statuses->IsComplete(queue.Enqueued.front()->StatusIndex))
		{
			SGroup* group = queue.Enqueued.front();
			queue.Enqueued.pop_front();
			const HRESULT result = queue.Statuses->GetHResult(group->StatusIndex);
			--queue.StatusesInUse;   // its entry was read: the slot may be enqueued again
			OutReports.push_back(MakeReport(*group, result, &queue));
		}
	}
	for (uint32 index = FirstGpuQueue; index < QueueCount; ++index)
	{
		SQueue& queue = Queues[index];
		if (queue.Queue == nullptr)
		{
			continue;
		}
		// Each completed status entry first, in enqueue order, its slot freed: a batch of more groups than the ring holds
		// gets its later groups - and its signal - on the queue only once its first groups' entries were read.
		while (!queue.Enqueued.empty() && queue.Statuses->IsComplete(queue.Enqueued.front()->StatusIndex))
		{
			SGroup* group = queue.Enqueued.front();
			queue.Enqueued.pop_front();
			group->Status = queue.Statuses->GetHResult(group->StatusIndex);
			group->bStatusRead = true;
			--queue.StatusesInUse;
		}
		// Then the batches in signal order (decision 9): a batch is reported once the fence reached its value and every
		// status entry of it was read. A removed device's fence reads UINT64_MAX: its batches fail once their statuses
		// complete (or ManageGpuQueues gives them up after GpuDrainTimeout).
		while (!queue.InFlight.empty())
		{
			SBatch& batch = *queue.InFlight.front();
			const uint64 completed = queue.Fence->GetCompletedValue();
			const bool bRemoved = completed == UINT64_MAX;
			if (completed < batch.FenceValue)
			{
				break;
			}
			const bool bStatuses = std::all_of(batch.Groups.begin(), batch.Groups.end(), [] (const SGroup& Group)
			{
				return Group.State != EGroupState::Enqueued || Group.bSkipped || Group.bStatusRead;
			});
			if (!bStatuses)
			{
				break;
			}
			frt_assert(queue.Fence->GetCompletedValue() >= batch.FenceValue);   // decision 9: reported only once its fence is reached
			for (SGroup& group : batch.Groups)
			{
				HRESULT result = S_OK;
				if (group.State == EGroupState::Enqueued && !group.bSkipped)
				{
					result = group.Status;
				}
				if (bRemoved && SUCCEEDED(result))
				{
					result = DXGI_ERROR_DEVICE_REMOVED;
				}
				OutReports.push_back(MakeReport(group, result, &queue));
			}
			queue.InFlight.pop_front();
		}
	}
	for (SGroup* group : Ready)
	{
		OutReports.push_back(MakeReport(*group, S_OK, nullptr));
	}
	Ready.clear();
}

void CDirectStorageIoBackend::DeliverReports (std::vector<SReport>& Reports)
{
	// One sink call per batch per round, its groups in the order they finished (a GPU batch's: its group order).
	std::stable_sort(
		Reports.begin(), Reports.end(),
		[] (const SReport& A, const SReport& B) { return A.Group->Batch->Id < B.Group->Batch->Id; });

	std::vector<SIoGroupStatus> statuses;
	std::vector<std::pair<uint64, uint32>> delivered;   // (batch id, groups reported now)
	std::vector<uint64> gpuReported;
	for (size_t begin = 0u; begin < Reports.size();)
	{
		SBatch& batch = *Reports[begin].Group->Batch;
		size_t end = begin;
		uint64 bytes = 0u;
		uint32 reads = 0u;
		uint32 failed = 0u;
		statuses.clear();
		for (; end < Reports.size() && Reports[end].Group->Batch == &batch; ++end)
		{
			const SReport& report = Reports[end];
			const SGroup& group = *report.Group;
			statuses.push_back(SIoGroupStatus {
				group.Index, report.bFailed, report.bFailed ? report.FirstFailure : 0u,
				report.bFailed && group.bRefused, report.bCancelled
			});
			reads += group.Requests;
			if (report.bFailed)
			{
				++failed;
				if (!group.bCancelled && !group.FailedAtIssue() && !group.bAbandoned)
				{
					log::Warning(
						LogCategory, "DirectStorage I/O: group {} of batch {} failed at read {}: {}", group.Index,
						batch.Id, report.FirstFailure, DescribeResult(report.Result));
				}
			}
			else
			{
				for (uint32 index = group.Begin; index < group.End; ++index)
				{
					bytes += batch.Reads[index].Size;
				}
			}
		}
		delivered.emplace_back(batch.Id, static_cast<uint32>(end - begin));
		if (batch.bGpu && batch.ToTake != 0u && batch.Unreported == end - begin)
		{
			gpuReported.push_back(batch.Id);
		}
		IIoCompletionSink* sink = batch.Sink;
		// Statistics before the sink: once it has the batch's last group, its owner may look at them and go.
		BytesRead.fetch_add(bytes, std::memory_order_relaxed);
		GroupsFailed.fetch_add(failed, std::memory_order_relaxed);
		ReadsInFlight.fetch_sub(reads, std::memory_order_relaxed);
		GroupsInFlight.fetch_sub(static_cast<uint32>(end - begin), std::memory_order_relaxed);
		// After the sink has a batch's last group nothing of the caller's batch is touched (our copy goes below).
		sink->OnGroupsComplete(HIoBatch { batch.Id }, statuses);
		begin = end;
	}

	if (!gpuReported.empty())
	{
		// GetGpuFence keeps answering for the latest reported GPU batches.
		const std::lock_guard lock(FenceMutex);
		for (const uint64 id : gpuReported)
		{
			ReportedGpuBatches.push_back(id);
		}
		while (ReportedGpuBatches.size() > KeptGpuFences)
		{
			GpuFences.erase(ReportedGpuBatches.front());
			ReportedGpuBatches.pop_front();
		}
	}
	const std::lock_guard lock(Mutex);
	for (const auto& [id, count] : delivered)
	{
		const auto it = Batches.find(id);
		frt_assert(it != Batches.end() && it->second->Unreported >= count);
		if (it != Batches.end() && (it->second->Unreported -= count) == 0u)
		{
			if (it->second->bGpu && it->second->ToTake != 0u)
			{
				frt_assert(GpuBatchesUnreported > 0u);
				--GpuBatchesUnreported;
			}
			Batches.erase(it);
		}
	}
	if (!gpuReported.empty())
	{
		GpuChanged.notify_all();
	}
}
}


// The factory, declared in HostIoBackendWindows.cpp (and by DirectStorageIoBackendTest, its one other caller): a
// backend over RuntimeDirectory/dstorage.dll, or null with the reason - the file or entry point missing, the
// configuration or a queue refused - in OutError.
FRT_CORE_API std::unique_ptr<IIoBackend> CreateDirectStorageIoBackend (
	const SIoBackendDesc& Desc,
	const std::filesystem::path& RuntimeDirectory,
	FString* OutError)
{
	auto backend = std::make_unique<CDirectStorageIoBackend>();
	if (!backend->Initialize(Desc, RuntimeDirectory, OutError))
	{
		return nullptr;
	}
	return backend;
}

// The test seam (DirectStorageIoBackendTest): the configuration the backend applies for Desc, every field of
// DSTORAGE_CONFIGURATION1 by name, as "Name=Value" separated by spaces.
FRT_CORE_API FString DescribeDirectStorageConfiguration (const SIoBackendDesc& Desc)
{
	return DescribeConfiguration(MakeConfiguration(Desc));
}
}
