#include "Platform/IoBackend.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Platform/Windows/WindowsCommon.h"

#include <dstorage.h>

#include "Asserts.h"
#include "Log/Log.h"
#include "Platform/Platform.h"
#include "Platform/Thread.h"


/**
 * CDirectStorageIoBackend: the game and editor hosts' I/O backend on Windows (AssetManager-Design §8.6, §8.15; M6
 * decisions 10, 11, 14, 16-18). The one DirectStorage- and D3D12-aware file of the platform I/O layer
 * (Tools/Lint/CheckPlatform.py allows it alone): it has no header, the class lives in an anonymous namespace, and
 * HostIoBackendWindows.cpp declares its factory, so no SDK type leaves this file.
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
 * cache wins), SetStagingBufferSize([Assets] IoStagingMB) before the first queue, then one file-source queue per
 * EIoPriority with CPU destinations and a null device (the header: a null device is legal when every destination is
 * memory), each at DSTORAGE_MAX_QUEUE_CAPACITY with its own status array of that size used as a ring. No GPU queue is
 * created in M6: AttachGpuDevice only stores the renderer's device (decision 10), GPU queues come with the first GPU
 * batch (M8). No custom decompression queue is used either: the backend reads stored bytes and the decoder decompresses
 * (decision 14), so GDeflate and GPU destinations fail their group.
 *
 * Threads. Issue and Cancel run on the dispatcher's owner and only record; OpenFile runs on the workers' open tasks
 * through the factory. One I/O thread ("FRT I/O") alone enqueues, submits, cancels on the queues and reports:
 * - It takes a queue's waiting groups in issue order into a slice - whole groups only, each group's reads followed by
 *   its own EnqueueStatus, then one EnqueueSetEvent - of at most half the queue's capacity less one entry (the queue's
 *   own RequestCountUntilAutoSubmit, queried before each slice, never lets it auto-submit), that fits the queue's empty
 *   slots and the status ring, and Submits it. One slice per queue per round, so each query sees the queue as it is.
 * - It waits on at most 9 handles: one auto-reset event per queue (set after each slice), the four queues' error events
 *   and the work-available event (Issue, Cancel, shutdown). On every wake it logs each signalled error event's
 *   RetrieveErrorRecord, then polls each queue's enqueued groups in enqueue order (a status entry completes only once
 *   every request before it has: in order) and reports each finished group's status to its batch's sink, which only
 *   posts and calls CWorkerPool::NotifyExternal (decision 53). A ring slot is reused only after its entry was read.
 *
 * Groups and cancel (decision 16). Each group (one asset's reads) ends with its own status entry, so a failure fails
 * only its asset. DirectStorage does not count a cancelled request as a failure in its status entry (dstorage.h; its
 * error record may still name an aborted read, ERROR_OPERATION_ABORTED), and a cancelled read may still land: so
 * Cancel(Mask, Value) marks every group not yet reported that has a matching CancelTag, and the mark fails it whatever
 * its status says. A marked group that is still waiting is never enqueued (reported at once); a marked group on a queue
 * is reported only once its status entry completes, so its destinations stay the caller's until DirectStorage can no
 * longer write them. The I/O thread passes each Cancel to CancelRequestsWithTag on every queue before it enqueues any
 * group issued after that Cancel, so a cancel never reaches a later request with the same tag.
 *
 * Refused (the group fails at once, logged, nothing read): a GPU destination (M8), a memory source (M8), GDeflate
 * (M12), a raw size that differs from the stored size, a missing destination, an unknown file handle, a read larger
 * than the staging buffer (DirectStorage would fail it; GetMaxReadBytes reports the smaller of the staging buffer and
 * MaxIoRequestBytes, and the dispatcher splits every chunk into reads no longer than that), and a group with more reads
 * than one slice holds.
 */
namespace frt::platform
{
namespace
{
constexpr FStringLiteral LogCategory = "platform";

constexpr uint16 QueueCapacity = DSTORAGE_MAX_QUEUE_CAPACITY;
// A slice stays below half the capacity, the queue's auto-submit point (counting its reads, its groups' status entries
// and its set-event entry); the queue's own RequestCountUntilAutoSubmit can only lower it.
constexpr uint32 MaxSliceEntries = QueueCapacity / 2u - 1u;
constexpr uint32 MaxStagingMB = 4095u;   // SetStagingBufferSize takes a UINT32 of bytes

constexpr std::array<const char*, IoPriorityCount> QueueNames = { "FRT I/O Low", "FRT I/O Normal", "FRT I/O High", "FRT I/O Realtime" };
constexpr std::array<const char*, IoPriorityCount> StatusNames = { "FRT I/O Low statuses", "FRT I/O Normal statuses",
	"FRT I/O High statuses", "FRT I/O Realtime statuses" };
constexpr std::array<DSTORAGE_PRIORITY, IoPriorityCount> QueuePriorities = { DSTORAGE_PRIORITY_LOW, DSTORAGE_PRIORITY_NORMAL,
	DSTORAGE_PRIORITY_HIGH, DSTORAGE_PRIORITY_REALTIME };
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
	return FString::Format("NumSubmitThreads={} NumBuiltInCpuDecompressionThreads={} ForceMappingLayer={} DisableBypassIO={} "
		"DisableTelemetry={} DisableGpuDecompressionMetacommand={} DisableGpuDecompression={} ForceFileBuffering={}",
		Configuration.NumSubmitThreads, Configuration.NumBuiltInCpuDecompressionThreads, Configuration.ForceMappingLayer,
		Configuration.DisableBypassIO, Configuration.DisableTelemetry, Configuration.DisableGpuDecompressionMetacommand,
		Configuration.DisableGpuDecompression, Configuration.ForceFileBuffering);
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
IDStorageFactory* OpenRuntime (const SIoBackendDesc& Desc, const std::filesystem::path& RuntimeDirectory, std::filesystem::path& OutDllPath,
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
		SetError(OutError, FString::Format("cannot load the DirectStorage runtime '{}': {} ({}); the game and editor hosts read "
			"their assets through it, and the build copies dstorage.dll and dstoragecore.dll beside the executable", FString::FromPath(dll),
			GetSystemErrorMessage(error), error));
		return nullptr;
	}
	if (runtime.Module != nullptr && module != runtime.Module)
	{
		FreeLibrary(module);
		SetError(OutError, FString::Format("cannot load the DirectStorage runtime '{}': this process runs '{}' already (one "
			"runtime per process)", FString::FromPath(dll), FString::FromPath(runtime.DllPath)));
		return nullptr;
	}
	if (runtime.Module == module)
	{
		FreeLibrary(module);   // the process keeps the one reference it took first
	}
	else
	{
		const auto setConfiguration = reinterpret_cast<FSetConfiguration1>(GetProcAddress(module, "DStorageSetConfiguration1"));
		const DWORD setError = setConfiguration == nullptr ? GetLastError() : 0u;
		const auto getFactory = reinterpret_cast<FGetFactory>(GetProcAddress(module, "DStorageGetFactory"));
		const DWORD getError = getFactory == nullptr ? GetLastError() : 0u;
		if (setConfiguration == nullptr || getFactory == nullptr)
		{
			FreeLibrary(module);
			SetError(OutError, FString::Format("the DirectStorage runtime '{}' has no entry point {}: {} ({})", FString::FromPath(dll),
				setConfiguration == nullptr ? "DStorageSetConfiguration1" : "DStorageGetFactory",
				GetSystemErrorMessage(setConfiguration == nullptr ? setError : getError), setConfiguration == nullptr ? setError : getError));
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
		SetError(OutError, FString::Format("DirectStorage refused its configuration ({}): {}{}{}", DescribeConfiguration(configuration),
			DescribeResult(result), result == E_NOTIMPL ? FString::Format("; '{}' found no dstoragecore.dll, which it loads from "
				"System32 or from beside the executable '{}' only", FString::FromPath(dll), FString::FromPath(GetExecutablePath())) : FString(),
			runtime.bConfigured ? FString::Format("; this process configured it as {} already", DescribeConfiguration(runtime.Applied)) : FString()));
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

// One read as the I/O thread enqueues it: the caller's SIoRead with its file resolved at Issue.
struct SRead
{
	IDStorageFile* File = nullptr;
	uint64 Offset = 0u;
	void* Memory = nullptr;
	uint32 Size = 0u;
	uint64 CancelTag = 0u;
};

struct SBatch;

enum class EGroupState : uint8
{
	Waiting,    // on its queue's Waiting list, or on Ready: nothing of it enqueued
	Enqueued,   // its reads and status entry are on the queue
	Reported,   // given to the sink (its batch may live on for other groups)
};

struct SGroup
{
	SBatch* Batch = nullptr;
	uint32 Index = 0u;              // in the batch's GroupEnds
	uint32 Begin = 0u;              // the batch's reads [Begin, End)
	uint32 End = 0u;
	uint32 Requests = 0u;           // reads with bytes: one DirectStorage request each
	uint32 StatusIndex = 0u;        // its entry in the queue's status ring, while Enqueued
	uint32 RefusedRead = 0u;        // the read that refused it, when bRefused
	uint32 CancelledRead = 0u;      // its first read that a Cancel matched, when bCancelled
	EGroupState State = EGroupState::Waiting;
	bool bRefused = false;
	bool bCancelled = false;
};

struct SBatch
{
	uint64 Id = 0u;
	IIoCompletionSink* Sink = nullptr;
	uint32 Queue = 0u;
	std::vector<SRead> Reads;
	std::vector<SGroup> Groups;     // never resized after Issue: the queues hold pointers into it
	uint32 Unreported = 0u;
};

// The first failed request of a queue's latest error record, to name a failed group's read.
struct SFailureRecord
{
	bool bValid = false;
	const void* Memory = nullptr;
	uint64 Offset = 0u;
	uint32 Size = 0u;
	uint64 CancelTag = 0u;
};

struct SQueue
{
	IDStorageQueue1* Queue = nullptr;
	IDStorageStatusArray* Statuses = nullptr;
	HANDLE Completion = nullptr;    // auto-reset; set after each slice (EnqueueSetEvent)
	HANDLE Error = nullptr;         // the queue's own (GetErrorEvent)
	// Under CDirectStorageIoBackend::Mutex:
	std::deque<SGroup*> Waiting;    // in issue order
	std::deque<SGroup*> Enqueued;   // in enqueue order: their statuses complete in this order
	uint32 NextStatus = 0u;         // the status ring
	uint32 StatusesInUse = 0u;
	// The I/O thread's alone:
	SFailureRecord LastFailure;
};

// One group finished, as the I/O thread reports it.
struct SReport
{
	SGroup* Group = nullptr;
	bool bFailed = false;
	uint32 FirstFailure = 0u;
	HRESULT Result = S_OK;          // the status entry's, for the log
};

// Why one read cannot be issued at all; empty when it can.
FString FindRefusal (const SIoRead& Read, const SRead& Resolved, uint32 StagingBytes)
{
	if (Read.NativeResource != nullptr)
	{
		return "a GPU destination (M6 reads into CPU memory only; GPU destinations come with M8)";
	}
	if (Read.SourceMemory != nullptr)
	{
		return "a memory source (reserved for M8's memory-source GPU queues)";
	}
	if (Read.Codec != EIoCodec::None)
	{
		return "the GDeflate codec (refused until M12's paks; the decoder decompresses zstd)";
	}
	if (Read.RawSize != Read.Size)
	{
		return "a raw size that differs from the stored size without a codec";
	}
	if (Read.Size == 0u)
	{
		return {};
	}
	if (Read.Memory == nullptr)
	{
		return "a read with no destination";
	}
	if (Resolved.File == nullptr)
	{
		return FString::Format("no open file with handle {}", Read.File.Value);
	}
	if (Read.Size > StagingBytes)
	{
		return FString::Format("{} bytes, more than the {} MiB staging buffer ([Assets] IoStagingMB) holds", Read.Size, StagingBytes >> 20u);
	}
	return {};
}


class CDirectStorageIoBackend final : public IIoBackend
{
public:
	CDirectStorageIoBackend () = default;
	~CDirectStorageIoBackend () override;

	CDirectStorageIoBackend (const CDirectStorageIoBackend&) = delete;
	CDirectStorageIoBackend& operator= (const CDirectStorageIoBackend&) = delete;

	bool Initialize (const SIoBackendDesc& Desc, const std::filesystem::path& RuntimeDirectory, FString* OutError);

	[[nodiscard]] FStringView GetName () const noexcept override { return "DirectStorage"; }
	// A read must fit the staging buffer (FindRefusal): the dispatcher splits a longer chunk below this.
	[[nodiscard]] uint32 GetMaxReadBytes () const override { return std::min(MaxIoRequestBytes, StagingBytes); }
	HIoFile OpenFile (FStringView Path, FString* OutError) override;
	void CloseFile (HIoFile File) override;
	void AttachGpuDevice (void* NativeDevice) override;
	HIoBatch Issue (std::span<const SIoRead> Reads, std::span<const uint32> GroupEnds, EIoPriority Priority,
		IIoCompletionSink& Sink) override;
	void Cancel (uint64 TagMask, uint64 TagValue) override;
	bool GetGpuFence (HIoBatch /*Batch*/, SNativeFence& /*Out*/) const override { return false; }   // no GPU batches until M8
	[[nodiscard]] SIoBackendStats GetStats () const override;

private:
	void Run ();
	void RetrieveErrorRecords ();
	bool FormSlices (std::vector<SGroup*>& OutSlices, std::array<uint32, IoPriorityCount>& OutSliceEnds);
	void EnqueueSlice (uint32 QueueIndex, std::span<SGroup* const> Groups);
	void CollectReports (std::vector<SReport>& OutReports);
	void DeliverReports (std::vector<SReport>& Reports);
	[[nodiscard]] uint32 NameFailedRead (const SGroup& Group, const SQueue& Queue) const;

	IDStorageFactory* Factory = nullptr;
	std::array<SQueue, IoPriorityCount> Queues;
	HANDLE WorkEvent = nullptr;     // auto-reset: Issue, Cancel, shutdown
	uint32 StagingBytes = 0u;
	std::filesystem::path DllPath;
	std::atomic<void*> GpuDevice { nullptr };   // stored for M8's GPU queues (decision 10)
	std::array<bool, IoPriorityCount> SignalledErrors {};   // the I/O thread's: the queue's error event woke its wait

	// The open files by handle value, from OpenFile to CloseFile.
	mutable std::mutex FilesMutex;
	std::unordered_map<uint64, IDStorageFile*> Files;
	uint64 NextFile = 1u;

	// Batches, groups' states and marks, the queues' lists and ring, the cancels for the I/O thread.
	std::mutex Mutex;
	std::unordered_map<uint64, std::unique_ptr<SBatch>> Batches;
	std::vector<SGroup*> Ready;     // to report without I/O: refused, without bytes, or marked before they were enqueued
	std::vector<std::pair<uint64, uint64>> PendingCancels;
	uint64 NextBatch = 1u;
	bool bStopping = false;
	bool bStopSeen = false;         // the I/O thread's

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


bool CDirectStorageIoBackend::Initialize (const SIoBackendDesc& Desc, const std::filesystem::path& RuntimeDirectory, FString* OutError)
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

	// Before the first queue (§8.6 "Set-up and limits").
	if (const HRESULT result = Factory->SetStagingBufferSize(StagingBytes); FAILED(result))
	{
		SetError(OutError, FString::Format("DirectStorage refused a staging buffer of {} MiB: {}", Desc.StagingMB, DescribeResult(result)));
		return false;
	}

	WorkEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	if (WorkEvent == nullptr)
	{
		SetError(OutError, FString::Format("DirectStorage I/O: CreateEventW failed: {}", GetSystemErrorMessage(GetLastError())));
		return false;
	}
	for (uint32 index = 0u; index < IoPriorityCount; ++index)
	{
		SQueue& queue = Queues[index];
		DSTORAGE_QUEUE_DESC desc {};
		desc.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
		desc.Capacity = QueueCapacity;
		desc.Priority = QueuePriorities[index];
		desc.Name = QueueNames[index];
		desc.Device = nullptr;   // CPU destinations only (decision 10): the header allows a null device for memory destinations
		if (const HRESULT result = Factory->CreateQueue(&desc, IID_PPV_ARGS(&queue.Queue)); FAILED(result) || queue.Queue == nullptr)
		{
			SetError(OutError, FString::Format("DirectStorage refused the queue '{}': {}", QueueNames[index], DescribeResult(result)));
			return false;
		}
		if (const HRESULT result = Factory->CreateStatusArray(QueueCapacity, StatusNames[index], IID_PPV_ARGS(&queue.Statuses));
			FAILED(result) || queue.Statuses == nullptr)
		{
			SetError(OutError, FString::Format("DirectStorage refused the status array of '{}': {}", QueueNames[index], DescribeResult(result)));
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
	log::Verbose(LogCategory, "DirectStorage I/O: '{}' with its core '{}', {}, staging {} MiB, {} file queues of {} entries with CPU "
		"destinations", FString::FromPath(DllPath), FString::FromPath(GetLoadedModulePath("dstoragecore.dll")),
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
	// Every status entry completed (the I/O thread waited for them), so DirectStorage writes nothing any more.
	for (SQueue& queue : Queues)
	{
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
			log::Warning(LogCategory, "DirectStorage I/O: {} file(s) still open when the backend went (the dispatcher closes its files first)",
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
	else if (const HRESULT result = Factory->OpenFile(windows::ToWin32Path(Path.ToPath()).c_str(), IID_PPV_ARGS(&file)); FAILED(result))
	{
		file = nullptr;
		SetError(OutError, FString::Format("DirectStorage cannot open '{}': {}", Path, DescribeResult(result)));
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
	// Stored only: M6 creates no GPU-destination queue; the first GPU batch (M8) creates them on this device.
	GpuDevice.store(NativeDevice, std::memory_order_release);
}

HIoBatch CDirectStorageIoBackend::Issue (std::span<const SIoRead> Reads, std::span<const uint32> GroupEnds, EIoPriority Priority,
	IIoCompletionSink& Sink)
{
	auto batch = std::make_unique<SBatch>();
	batch->Sink = &Sink;
	batch->Queue = std::min(static_cast<uint32>(Priority), IoPriorityCount - 1u);
	batch->Reads.resize(Reads.size());
	batch->Groups.resize(GroupEnds.size());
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
			resolved.Size = read.Size;
			resolved.CancelTag = read.CancelTag;
		}
	}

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
		for (uint32 read = begin; read < end; ++read)
		{
			if (const FString refusal = FindRefusal(Reads[read], batch->Reads[read], StagingBytes); !refusal.IsEmpty())
			{
				group.bRefused = true;
				group.RefusedRead = read;
				log::Warning(LogCategory, "DirectStorage I/O: read {} of group {} refused: {}", read, index, refusal);
				break;
			}
			group.Requests += batch->Reads[read].Size != 0u ? 1u : 0u;
		}
		if (!group.bRefused && group.Requests + 2u > MaxSliceEntries)
		{
			group.bRefused = true;
			group.RefusedRead = begin;
			log::Warning(LogCategory, "DirectStorage I/O: group {} has {} reads, more than one submission slice of {} entries holds",
				index, group.Requests, MaxSliceEntries);
		}
		requests += group.bRefused ? 0u : group.Requests;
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
		for (SGroup& group : batch->Groups)
		{
			if (group.bRefused || group.Requests == 0u)
			{
				Ready.push_back(&group);
			}
			else
			{
				Queues[batch->Queue].Waiting.push_back(&group);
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

	// At most 9 handles (decision 18 / D6b): the work event, one completion event per queue, the queues' error events.
	std::array<HANDLE, 1u + 2u * IoPriorityCount> handles {};
	handles[0] = WorkEvent;
	for (uint32 index = 0u; index < IoPriorityCount; ++index)
	{
		handles[1u + index] = Queues[index].Completion;
		handles[1u + IoPriorityCount + index] = Queues[index].Error;
	}

	std::vector<std::pair<uint64, uint64>> cancels;
	std::vector<SGroup*> slices;
	std::array<uint32, IoPriorityCount> sliceEnds {};
	std::vector<SReport> reports;
	auto stopStarted = std::chrono::steady_clock::now();
	auto nextStopWarning = stopStarted;
	for (;;)
	{
		RetrieveErrorRecords();

		bool bMoreToSlice = false;
		{
			const std::lock_guard lock(Mutex);
			if (bStopping && !bStopSeen)
			{
				// Shutdown: whatever is left fails as cancelled once DirectStorage is done with it.
				bStopSeen = true;
				stopStarted = std::chrono::steady_clock::now();
				nextStopWarning = stopStarted + std::chrono::seconds(10);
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

		// Cancels first: none of them may reach a request enqueued below (see the file comment).
		for (const auto& [mask, value] : cancels)
		{
			for (SQueue& queue : Queues)
			{
				queue.Queue->CancelRequestsWithTag(mask, value);
			}
		}
		cancels.clear();
		uint32 sliceBegin = 0u;
		for (uint32 index = 0u; index < IoPriorityCount; ++index)
		{
			if (sliceEnds[index] > sliceBegin)
			{
				EnqueueSlice(index, std::span<SGroup* const>(slices).subspan(sliceBegin, sliceEnds[index] - sliceBegin));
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
		{
			const std::lock_guard lock(Mutex);
			if (bStopSeen && Batches.empty())
			{
				break;
			}
			bInFlight = !Batches.empty();
		}
		if (bStopSeen && std::chrono::steady_clock::now() >= nextStopWarning)
		{
			log::Warning(LogCategory, "DirectStorage I/O: still waiting at shutdown for {} group(s) after {} s",
				GroupsInFlight.load(std::memory_order_relaxed),
				std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - stopStarted).count());
			nextStopWarning += std::chrono::seconds(10);
		}
		if (bMoreToSlice)
		{
			continue;   // another slice fits now: query the queue again
		}
		// The events cover every enqueued group (each slice ends with its set-event); the timeout only bounds a wait while
		// something is in flight, and paces the shutdown warning.
		const DWORD woke = WaitForMultipleObjects(static_cast<DWORD>(handles.size()), handles.data(), FALSE, bInFlight ? 1000u : INFINITE);
		// A wait on several handles resets only the auto-reset event it returns for: the completion events need no
		// memory (every enqueued status is polled), an error event's signal does.
		if (woke >= WAIT_OBJECT_0 + 1u + IoPriorityCount && woke < WAIT_OBJECT_0 + 1u + 2u * IoPriorityCount)
		{
			SignalledErrors[woke - WAIT_OBJECT_0 - 1u - IoPriorityCount] = true;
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
	for (uint32 index = 0u; index < IoPriorityCount; ++index)
	{
		SQueue& queue = Queues[index];
		// The event is auto-reset: the wait that woke on it took its signal (SignalledErrors), any other is still set.
		const bool bSignalled = std::exchange(SignalledErrors[index], false) || WaitForSingleObject(queue.Error, 0u) == WAIT_OBJECT_0;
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
		if (first.CommandType == DSTORAGE_COMMAND_TYPE_REQUEST)
		{
			const DSTORAGE_REQUEST& request = first.Request.Request;
			queue.LastFailure = SFailureRecord { true, request.Destination.Memory.Buffer, request.Source.File.Offset,
				request.Source.File.Size, request.CancellationTag };
			log::Warning(LogCategory, "DirectStorage I/O: queue '{}': {} request(s) failed; the first: {} reading {} bytes at offset {} "
				"of '{}'", QueueNames[index], record.FailureCount, DescribeResult(first.HResult), request.Source.File.Size,
				request.Source.File.Offset, FString::FromWide(first.Request.Filename));
		}
		else
		{
			queue.LastFailure = {};
			log::Warning(LogCategory, "DirectStorage I/O: queue '{}': {} command(s) failed; the first, of type {}: {}", QueueNames[index],
				record.FailureCount, static_cast<int32>(first.CommandType), DescribeResult(first.HResult));
		}
	}
}

bool CDirectStorageIoBackend::FormSlices (std::vector<SGroup*>& OutSlices, std::array<uint32, IoPriorityCount>& OutSliceEnds)
{
	bool bMore = false;
	for (uint32 index = 0u; index < IoPriorityCount; ++index)
	{
		SQueue& queue = Queues[index];
		// A group marked before it was enqueued never reaches the queue.
		while (!queue.Waiting.empty() && queue.Waiting.front()->bCancelled)
		{
			Ready.push_back(queue.Waiting.front());
			queue.Waiting.pop_front();
		}
		if (!queue.Waiting.empty())
		{
			DSTORAGE_QUEUE_INFO info {};
			queue.Queue->Query(&info);
			const uint32 autoSubmit = info.RequestCountUntilAutoSubmit;
			const uint32 limit = std::min<uint32>({ MaxSliceEntries, autoSubmit > 0u ? autoSubmit - 1u : 0u, info.EmptySlotCount });
			uint32 entries = 1u;   // the slice's set-event
			uint32 taken = 0u;
			while (!queue.Waiting.empty())
			{
				SGroup* group = queue.Waiting.front();
				if (group->bCancelled)
				{
					Ready.push_back(group);
					queue.Waiting.pop_front();
					continue;
				}
				const uint32 needed = group->Requests + 1u;   // its reads and its status entry
				if (entries + needed > limit || queue.StatusesInUse == QueueCapacity)
				{
					break;
				}
				group->StatusIndex = queue.NextStatus;
				queue.NextStatus = (queue.NextStatus + 1u) % QueueCapacity;
				++queue.StatusesInUse;
				group->State = EGroupState::Enqueued;
				queue.Enqueued.push_back(group);
				OutSlices.push_back(group);
				entries += needed;
				++taken;
				queue.Waiting.pop_front();
			}
			// More fits only once this slice is submitted and the queue queried again (the next group's reads, status and
			// set-event in the slots this slice leaves); otherwise a completion frees room.
			bMore |= taken != 0u && !queue.Waiting.empty() && queue.StatusesInUse < QueueCapacity
				&& entries + queue.Waiting.front()->Requests + 2u <= info.EmptySlotCount;
		}
		OutSliceEnds[index] = static_cast<uint32>(OutSlices.size());
	}
	return bMore;
}

void CDirectStorageIoBackend::EnqueueSlice (uint32 QueueIndex, std::span<SGroup* const> Groups)
{
	SQueue& queue = Queues[QueueIndex];
	for (const SGroup* group : Groups)
	{
		const SBatch& batch = *group->Batch;
		for (uint32 index = group->Begin; index < group->End; ++index)
		{
			const SRead& read = batch.Reads[index];
			if (read.Size == 0u)
			{
				continue;
			}
			DSTORAGE_REQUEST request {};
			request.Options.CompressionFormat = DSTORAGE_COMPRESSION_FORMAT_NONE;
			request.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
			request.Options.DestinationType = DSTORAGE_REQUEST_DESTINATION_MEMORY;
			request.Source.File.Source = read.File;
			request.Source.File.Offset = read.Offset;
			request.Source.File.Size = read.Size;
			request.Destination.Memory.Buffer = read.Memory;
			request.Destination.Memory.Size = read.Size;
			request.UncompressedSize = read.Size;
			request.CancellationTag = read.CancelTag;
			queue.Queue->EnqueueRequest(&request);
		}
		queue.Queue->EnqueueStatus(queue.Statuses, group->StatusIndex);
	}
	queue.Queue->EnqueueSetEvent(queue.Completion);
	queue.Queue->Submit();   // after each slice; the slice never reached the auto-submit point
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
		if (Queue.LastFailure.bValid && Queue.LastFailure.Memory == read.Memory && Queue.LastFailure.Offset == read.Offset
			&& Queue.LastFailure.Size == read.Size && Queue.LastFailure.CancelTag == read.CancelTag)
		{
			return index;
		}
	}
	return first < Group.End ? first : Group.Begin;
}

void CDirectStorageIoBackend::CollectReports (std::vector<SReport>& OutReports)
{
	const std::lock_guard lock(Mutex);
	for (SQueue& queue : Queues)
	{
		// In enqueue order: a status entry completes only after every request enqueued before it.
		while (!queue.Enqueued.empty() && queue.Statuses->IsComplete(queue.Enqueued.front()->StatusIndex))
		{
			SGroup* group = queue.Enqueued.front();
			queue.Enqueued.pop_front();
			SReport& report = OutReports.emplace_back();
			report.Group = group;
			report.Result = queue.Statuses->GetHResult(group->StatusIndex);
			--queue.StatusesInUse;   // its entry was read: the slot may be enqueued again
			if (group->bCancelled)
			{
				// DirectStorage counts a cancelled request as no failure: the mark fails the group.
				report.bFailed = true;
				report.FirstFailure = group->CancelledRead;
			}
			else if (FAILED(report.Result))
			{
				report.bFailed = true;
				report.FirstFailure = NameFailedRead(*group, queue);
			}
			group->State = EGroupState::Reported;
		}
	}
	for (SGroup* group : Ready)
	{
		SReport& report = OutReports.emplace_back();
		report.Group = group;
		report.bFailed = group->bRefused || group->bCancelled;
		report.FirstFailure = group->bRefused ? group->RefusedRead : group->CancelledRead;
		group->State = EGroupState::Reported;
	}
	Ready.clear();
}

void CDirectStorageIoBackend::DeliverReports (std::vector<SReport>& Reports)
{
	// One sink call per batch per round, its groups in the order they finished.
	std::stable_sort(Reports.begin(), Reports.end(), [] (const SReport& A, const SReport& B) { return A.Group->Batch->Id < B.Group->Batch->Id; });

	std::vector<SIoGroupStatus> statuses;
	std::vector<std::pair<uint64, uint32>> delivered;   // (batch id, groups reported now)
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
			statuses.push_back(SIoGroupStatus { group.Index, report.bFailed, report.bFailed ? report.FirstFailure : 0u });
			reads += group.bRefused ? 0u : group.Requests;
			if (report.bFailed)
			{
				++failed;
				if (!group.bCancelled && !group.bRefused)
				{
					log::Warning(LogCategory, "DirectStorage I/O: group {} of batch {} failed at read {}: {}", group.Index, batch.Id,
						report.FirstFailure, DescribeResult(report.Result));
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

	const std::lock_guard lock(Mutex);
	for (const auto& [id, count] : delivered)
	{
		const auto it = Batches.find(id);
		frt_assert(it != Batches.end() && it->second->Unreported >= count);
		if (it != Batches.end() && (it->second->Unreported -= count) == 0u)
		{
			Batches.erase(it);
		}
	}
}
}


// The factory, declared in HostIoBackendWindows.cpp (and by DirectStorageIoBackendTest, its one other caller): a
// backend over RuntimeDirectory/dstorage.dll, or null with the reason - the file or entry point missing, the
// configuration or a queue refused - in OutError.
FRT_CORE_API std::unique_ptr<IIoBackend> CreateDirectStorageIoBackend (const SIoBackendDesc& Desc, const std::filesystem::path& RuntimeDirectory,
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
