#pragma once

#include <memory>
#include <span>

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/String.h"
#include "Platform/IoBackend.h"


namespace frt::platform
{
/**
 * The synchronous I/O backend (AssetManager-Design §8.6, §8.15; M6 decisions 13, 14, 16): AssetTool, the cooker and
 * Core-Test read through it, and every host on M6's integration branch until the DirectStorage backend is in (decision
 * 17, CreateHostIoBackend). Platform-neutral - it reads through CBlockingFileReader, the per-file reader of BuildState,
 * ReadFileChunksStable and ReadFileBytes - and scanned by the platform lint like asset code, so no OS header or call
 * appears here or in its .cpp.
 *
 * Files. OpenFile opens one CBlockingFileReader and returns its handle; the reader lives exactly from OpenFile to
 * CloseFile in a mutex-guarded table keyed by the handle, so OpenFile and CloseFile may run on any threads at once (the
 * dispatcher's open tasks run on workers). The backend has no cache and never evicts or closes a file by itself: the
 * dispatcher's LRU is the only open-file LRU, for every backend (§8.6). A handle is never reused within the backend's
 * lifetime. Files are opened like ReadFileText's, sharing read, write and delete, so an open handle never blocks the
 * DDC's atomic replace or DeleteRecord.
 *
 * Issue reads every request of the batch, in order, ranged into its CPU destination with buffered positional reads
 * (64-bit offsets, no 2 GB cap; a read is at most 4 GiB - 1 bytes, as SIoRead::Size says), and calls the sink once with
 * every group's status before it returns - on the calling thread, which is all that differs from the asynchronous
 * backend (decision 16). It decompresses nothing (decision 14) and refuses what it will never read: a GPU destination
 * (M8), a memory source (M8), EIoCodec::GDeflate (M12), a RawSize that differs from Size or a missing destination fails
 * its group with SIoGroupStatus::bRefused (M8 decision 17) and a logged message; a read of a handle it does not hold or
 * a short read fails its group with the message alone, unrefused. The rest of a failed group is not read, and its
 * destinations are left as they were. A group is reported exactly once, and nothing of the batch is touched after the
 * sink returns. Different threads may Issue at once on different files (the tests do); a file is read by one Issue at a
 * time, as the dispatcher's owner thread guarantees.
 *
 * Cancel has nothing in flight to stop (every read is done when Issue returns) and only counts the call;
 * AttachGpuDevice ignores its device; GetGpuFence is false. GetStats counts opens, open failures, batches, reads, bytes
 * read and failed groups, and the files open now.
 */
class FRT_CORE_API CBlockingIoBackend final : public IIoBackend
{
public:
	CBlockingIoBackend ();
	// Closes whatever is still open (a dispatcher closes its files first).
	virtual ~CBlockingIoBackend () override;

	CBlockingIoBackend (const CBlockingIoBackend&) = delete;
	CBlockingIoBackend& operator= (const CBlockingIoBackend&) = delete;

	[[nodiscard]] virtual FStringView GetName () const noexcept override;
	virtual HIoFile OpenFile (FStringView Path, FString* OutError = nullptr) override;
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
	struct SImpl;
	std::unique_ptr<SImpl> Impl;
};
}
