#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Types/TextureTypes.h"
#include "Containers/String.h"
#include "Platform/IoBackend.h"


/**
 * CFakeIoBackend (M6 brief, S0 item 10): the only test platform::IIoBackend. Header-only, complete.
 *
 * It serves in-memory files (AddFile), or wraps an inner backend (SetInner), which then opens files and does the reads
 * while the fake controls when each group's status reaches the outer sink: G6's wrapped CBlockingIoBackend runs and D6c's
 * delayed DirectStorage runs are this class.
 *
 * Schedules. At Issue, every group of the batch gets a delay and an order key that are a pure function of (seed, batch
 * sequence number, group index): a delay uniform in [0, MaxDelayMs], LateDelayMs more for a LateFraction share of groups,
 * plus what the fault hook injects per read. EMode::Scheduled: one completion thread reports each group when its delay
 * has passed (and, wrapped, once the inner backend reported it), earliest due first and the order key breaking ties - so
 * within a batch the completion order is a function of the seed alone, and across batches it also depends on when they
 * were issued. EMode::ManualStep: nothing completes until the test calls CompleteNext (the pending group with the lowest
 * order key: a pure function of the seed and the issue sequence), CompleteGroup or CompleteAll, on any thread, with no
 * sleeps (a wrapped group whose inner read is still in flight is waited for on a condition variable). The sink is always
 * called outside the fake's lock, one group per call.
 *
 * Failures: the fault hook can fail any read; a missing file, a read past the end of a file, a read larger than
 * GetMaxReadBytes() (as DirectStorage fails one its staging buffer cannot hold) and EIoCodec::GDeflate fail their read
 * (a GPU write: "GPU writes" below). A failed read fails its group (SIoGroupStatus::FirstFailure names the first). GetMaxReadBytes() is
 * SDesc::MaxReadBytes when set, else the inner backend's when wrapped, else platform::MaxIoRequestBytes.
 *
 * GPU writes (M8 decisions 3, 9, 17; piece S0b; buffer writes M9a decision 27, piece S0b). A read with NativeResource set
 * is a GPU write; its NativeResource is a test-owned CFakeGpuTexture (one byte buffer per subresource, in the footprint
 * layout of a one-subresource range) or CFakeGpuBuffer (one byte buffer) - GetNative() of either - and its source is
 * SourceMemory, which the fake checks for liveness as it does a CPU destination. A memory-source write of SubresourceCount
 * subresources from FirstSubresource copies each from its offset in the range's footprint layout (Size must be the range's
 * footprint total, assets::ComputeTextureFootprints); one with RegionBottom > RegionTop copies those rows of the one
 * subresource FirstSubresource (Size: the rows' footprint, the last row unpadded). A buffer write (SubresourceCount 0)
 * copies Size bytes to BufferOffset of its buffer: a stream larger than GetMaxReadBytes() arrives as several writes at
 * increasing offsets, which the caller splits. A write the backend would never accept is refused - its group fails with
 * SIoGroupStatus::bRefused - as DirectStorage's backend refuses it: no device attached (AttachGpuDevice), a file source or
 * no source memory, a backend codec, more than GetMaxReadBytes() (a GPU write is never split by a backend), a buffer write
 * of size 0, past its buffer's end or into a texture, and a texture write into a buffer. A texture write of the wrong size
 * or outside its texture fails its group without the flag. A batch whose every group writes the GPU is a GPU batch (texture
 * and buffer writes mix freely): it has a fence
 * (GetGpuFence: an SFakeGpuFence of its own, value 1), and it completes whole, as DirectStorage reports a GPU batch only
 * once its fence reached the batch's value (decision 9): when it comes due (its groups' latest delay; seeded across
 * batches, so batches still complete out of issue order) every write lands, the fence is signalled, and then each group is
 * reported, in group order. A GPU batch is the fake's own even when it wraps a backend; a batch that mixes GPU writes
 * with reads into memory is not one: wrapped, it goes to the inner backend whole, whose statuses decide every group, its
 * GPU writes included (CBlockingIoBackend refuses them), and the fake lands none of them.
 *
 * Cancel semantics (as DirectStorage's): Cancel(Mask, Value) marks every pending read whose (CancelTag & Mask) == Value;
 * a cancelled read may still land - the seed decides, unless bCancelledReadsMayLand is false - but always before its
 * group's status is reported, and its group reports failed. Wrapped, Cancel is forwarded to the inner backend too. With
 * bReportCancelledAtOnce (ManualStep), Cancel reports the groups it reached on the calling thread before it returns,
 * so a barrier's DrainForBarrier needs no helper thread.
 *
 * Liveness, in every configuration. At Issue the fake records each destination's CAssetHeap::GetLiveSerial (a
 * destination that is not a live block then is a violation at once); before each write and each report - every read,
 * whether it lands, is cancelled or fails, since the destination stays the issuer's only once its group reported, and a
 * real backend may write into a cancelled or failing read - it compares the serial again, so a block freed early is
 * caught even when the heap has handed its address to a new block meanwhile (wrapped: also when the inner backend reports
 * the group it wrote). It never writes into a destination that is not the block it was handed. Wrapped, a status from
 * the inner backend for a group it has already reported, for a group the batch does not have, or for a batch it never
 * returned (an orphan still unclaimed once no Issue is in flight) is a violation too: the inner backend may have written
 * into a destination its caller already owns again. ViolationCount() counts each of these once (a read at most once) and
 * must be 0 in every test that uses the fake. The constructor enables the heap's live tracking, so construct the fake
 * before allocating destinations. DisableLivenessCheckForPlainMemory is for the fake's own self-test over test-owned
 * buffers only.
 *
 * CompletionOrders() lists the reported groups' sequence numbers (0-based, every group of every batch in issue order) in
 * the order they were reported, so a test can prove its seeds changed the order.
 *
 * Destroy the fake only after its users drained it (CIoDispatcher::DrainForBarrier): pending groups are dropped
 * unreported.
 */
namespace frt::test
{
// SplitMix64: the fake's one source of pseudo-random numbers, the same on every machine.
[[nodiscard]] inline uint64 FakeIoMix (uint64 Value) noexcept
{
	Value += 0x9E3779B97F4A7C15ull;
	Value = (Value ^ (Value >> 30u)) * 0xBF58476D1CE4E5B9ull;
	Value = (Value ^ (Value >> 27u)) * 0x94D049BB133111EBull;
	return Value ^ (Value >> 31u);
}


// A GPU batch's fence (CFakeIoBackend::GetGpuFence: SNativeFence::Fence points at one, Value 1): Completed is 1 once
// every write of its batch landed, before the batch's first group is reported.
struct SFakeGpuFence
{
	std::atomic<uint64> Completed { 0u };
};


// What a fence the fake handed out has reached (any thread).
[[nodiscard]] inline uint64 GetFakeFenceCompletedValue (const platform::SNativeFence& Fence) noexcept
{
	return Fence.Fence != nullptr
		? static_cast<const SFakeGpuFence*>(Fence.Fence)->Completed.load(std::memory_order_acquire)
		: 0u;
}

/**
 * What a fake GPU destination is: the first member of CFakeGpuTexture and CFakeGpuBuffer, at offset 0 of each (static_asserted
 * below), so the first byte at SIoRead::NativeResource - their GetNative(), the object itself - is their Kind and the fake
 * tells a texture given as a buffer, or a buffer as a texture, from the right one. A test may cast a NativeResource straight
 * back to the class it made (static_cast<CFakeGpuTexture*>, as M8's tests do) or use FromNative.
 */
enum class EFakeGpuResourceKind : uint8
{
	Texture,
	Buffer,
};


/**
 * A GPU destination for the fake (SIoRead::NativeResource = GetNative()): an RGBA8 texture of MipCount mips as one byte
 * buffer per subresource, each in the footprint layout of a one-subresource range (rows at RowPitch, the last unpadded;
 * assets::ComputeTextureFootprints), zero until written. The test owns it; the fake writes it under its lock, and the
 * test reads it once the writes' groups reported.
 */
class CFakeGpuTexture
{
public:
	CFakeGpuTexture (uint32 InWidth, uint32 InHeight, uint32 InMipCount)
		: Width(InWidth)
		, Height(InHeight)
		, MipCount(InMipCount)
	{
		for (uint32 mip = 0u; mip < MipCount; ++mip)
		{
			assets::STextureFootprint footprint;
			const uint64 bytes = assets::ComputeTextureFootprints(
				Width, Height, mip, 1u, std::span<assets::STextureFootprint>(&footprint, 1u));
			Footprints.push_back(footprint);
			Subresources.emplace_back(static_cast<size_t>(bytes), uint8 { 0u });
		}
	}

	[[nodiscard]] void* GetNative () noexcept { return this; }

	[[nodiscard]] static CFakeGpuTexture& FromNative (void* Native) noexcept
	{
		return *static_cast<CFakeGpuTexture*>(Native);
	}

	// Mip's rows without their padding (width * 4 bytes each).
	[[nodiscard]] std::vector<uint8> ReadTight (uint32 Mip) const
	{
		std::vector<uint8> tight;
		if (Mip >= MipCount)
		{
			return tight;
		}
		const assets::STextureFootprint& footprint = Footprints[Mip];
		tight.resize(static_cast<size_t>(footprint.RowBytes) * footprint.RowCount);
		for (uint32 row = 0u; row < footprint.RowCount; ++row)
		{
			std::memcpy(
				tight.data() + static_cast<size_t>(row) * footprint.RowBytes,
				Subresources[Mip].data() + static_cast<size_t>(row) * footprint.RowPitch, footprint.RowBytes);
		}
		return tight;
	}

	const EFakeGpuResourceKind Kind = EFakeGpuResourceKind::Texture;   // first (see EFakeGpuResourceKind)
	uint32 Width = 0u;
	uint32 Height = 0u;
	uint32 MipCount = 0u;
	std::vector<assets::STextureFootprint> Footprints;
	std::vector<std::vector<uint8>> Subresources;
	uint32 WritesLanded = 0u;
};


/**
 * A GPU buffer destination for the fake (M9a decision 27; SIoRead::NativeResource = GetNative()): Size bytes, zero until
 * written. The test owns it; the fake writes it under its lock, and the test reads Bytes once the writes' groups reported.
 */
class CFakeGpuBuffer
{
public:
	explicit CFakeGpuBuffer (uint64 Size)
		: Bytes(static_cast<size_t>(Size), uint8 { 0u })
	{}

	[[nodiscard]] void* GetNative () noexcept { return this; }

	[[nodiscard]] static CFakeGpuBuffer& FromNative (void* Native) noexcept
	{
		return *static_cast<CFakeGpuBuffer*>(Native);
	}

	const EFakeGpuResourceKind Kind = EFakeGpuResourceKind::Buffer;   // first (see EFakeGpuResourceKind)
	std::vector<uint8> Bytes;
	uint32 WritesLanded = 0u;
};


// A NativeResource is the object itself, so a static_cast back to its class is exact whatever the layout; GetFakeGpuResourceKind
// reads Kind as the object's first byte, which holds only while Kind is at offset 0: a virtual function (a vptr first) or a
// base with members would move it, and this refuses to compile then. (Not is_standard_layout: Debug's std::vector is not.)
static_assert(
	!std::is_polymorphic_v<CFakeGpuTexture> && offsetof(CFakeGpuTexture, Kind) == 0u
	&& sizeof(EFakeGpuResourceKind) == 1u);
static_assert(!std::is_polymorphic_v<CFakeGpuBuffer> && offsetof(CFakeGpuBuffer, Kind) == 0u);

// The kind of the fake GPU destination Native points at (a CFakeGpuTexture's or CFakeGpuBuffer's GetNative()): its first byte.
[[nodiscard]] inline EFakeGpuResourceKind GetFakeGpuResourceKind (const void* Native) noexcept
{
	EFakeGpuResourceKind kind;
	std::memcpy(&kind, Native, sizeof(kind));
	return kind;
}


class CFakeIoBackend final : public platform::IIoBackend, private platform::IIoCompletionSink
{
public:
	enum class EMode : uint8
	{
		Scheduled,
		ManualStep,
	};


	struct SDesc
	{
		uint64 Seed = 1u;
		EMode Mode = EMode::Scheduled;
		double MaxDelayMs = 0.0;
		double LateFraction = 0.0;
		double LateDelayMs = 0.0;
		bool bCancelledReadsMayLand = true;
		bool bReportCancelledAtOnce = false;
		uint32 MaxReadBytes = 0u;   // GetMaxReadBytes(); 0: the inner backend's, or platform::MaxIoRequestBytes unwrapped
	};


	// One read as the fault hook sees it (Path: the path it was opened with; Batch from 1, Group within the batch).
	struct SReadInfo
	{
		uint64 Batch = 0u;
		uint32 Group = 0u;
		uint32 ReadIndex = 0u;
		FStringView Path;
		uint64 Offset = 0u;
		uint32 Size = 0u;
		uint64 CancelTag = 0u;
	};


	struct SReadFault
	{
		double ExtraDelayMs = 0.0;
		bool bFail = false;
	};


	using FFaultHook = std::function<SReadFault(const SReadInfo&)>;

	// Two constructors, not one with "= SDesc {}": a default argument is read before the class is
	// whole, when SDesc's own member initializers are not yet to be had. MSVC lets that through;
	// clang (the editor's reader of this code) does not.
	CFakeIoBackend ()
		: CFakeIoBackend(SDesc {})
	{}

	explicit CFakeIoBackend (const SDesc& InDesc)
		: Desc(InDesc)
	{
		assets::CAssetHeap::EnableLiveTracking();
		if (Desc.Mode == EMode::Scheduled)
		{
			Thread = std::thread([this] () { CompletionMain(); });
		}
	}

	virtual ~CFakeIoBackend () override
	{
		{
			const std::lock_guard lock(Mutex);
			bStopping = true;
		}
		Changed.notify_all();
		if (Thread.joinable())
		{
			Thread.join();
		}
	}

	CFakeIoBackend (const CFakeIoBackend&) = delete;
	CFakeIoBackend& operator= (const CFakeIoBackend&) = delete;

	// ---- Configuration ----

	void AddFile (FStringView Path, std::vector<uint8> Bytes)
	{
		const std::lock_guard lock(Mutex);
		Files.insert_or_assign(FString(Path), std::make_shared<const std::vector<uint8>>(std::move(Bytes)));
	}

	// Later opens fail; a file already open keeps its bytes (as a handle opened with FILE_SHARE_DELETE does).
	bool RemoveFile (FStringView Path)
	{
		const std::lock_guard lock(Mutex);
		return Files.erase(FString(Path)) != 0u;
	}

	void SetFaultHook (FFaultHook Hook)
	{
		const std::lock_guard lock(Mutex);
		FaultHook = std::move(Hook);
	}

	// Before any OpenFile: the inner backend opens, reads and reports; the fake only delays and reorders the reports.
	void SetInner (platform::IIoBackend* InInner)
	{
		const std::lock_guard lock(Mutex);
		Inner = InInner;
	}

	void DisableLivenessCheckForPlainMemory ()
	{
		const std::lock_guard lock(Mutex);
		bCheckLiveness = false;
	}

	// ---- ManualStep ----

	// Reports the pending group with the lowest order key; false when none is pending.
	bool CompleteNext ()
	{
		std::unique_lock lock(Mutex);
		SGroup* next = nullptr;
		for (SGroup& group : Pending)
		{
			if (next == nullptr || group.OrderKey < next->OrderKey)
			{
				next = &group;
			}
		}
		if (next == nullptr)
		{
			return false;
		}
		return CompleteAndReport(lock, next->Sequence);
	}

	// Reports the group with that sequence number; false when it is not pending.
	bool CompleteGroup (uint64 GroupSequence)
	{
		std::unique_lock lock(Mutex);
		return CompleteAndReport(lock, GroupSequence);
	}

	uint32 CompleteAll ()
	{
		uint32 count = 0u;
		while (CompleteNext())
		{
			++count;
		}
		return count;
	}

	[[nodiscard]] uint32 GetPendingGroupCount () const
	{
		const std::lock_guard lock(Mutex);
		return static_cast<uint32>(Pending.size());
	}

	// Until no group is pending and every report has returned from its sink (a group leaves Pending before its sink call,
	// which runs outside the lock); false at the timeout.
	bool WaitUntilAllReported (double TimeoutSeconds = 10.0) const
	{
		std::unique_lock lock(Mutex);
		return Changed.wait_for(
			lock, std::chrono::duration<double>(TimeoutSeconds),
			[this] () { return Pending.empty() && SinkCallsInFlight == 0u; });
	}

	// ---- What happened ----

	[[nodiscard]] uint32 ViolationCount () const
	{
		const std::lock_guard lock(Mutex);
		uint32 orphans = 0u;
		if (IssuesInFlight == 0u)
		{
			// Every Issue has mapped its inner batch: what is still unclaimed names a batch the inner never returned.
			for (const auto& [innerBatch, statuses] : OrphanStatuses)
			{
				orphans += static_cast<uint32>(statuses.size());
			}
		}
		return Violations + orphans;
	}

	[[nodiscard]] std::vector<uint64> CompletionOrders () const
	{
		const std::lock_guard lock(Mutex);
		return Reported;
	}

	[[nodiscard]] uint64 GetIssuedGroupCount () const
	{
		const std::lock_guard lock(Mutex);
		return NextGroupSequence;
	}

	[[nodiscard]] void* GetAttachedDevice () const
	{
		const std::lock_guard lock(Mutex);
		return AttachedDevice;
	}

	// ---- platform::IIoBackend ----

	[[nodiscard]] virtual FStringView GetName () const noexcept override { return "Fake"; }

	[[nodiscard]] virtual uint32 GetMaxReadBytes () const override
	{
		if (Desc.MaxReadBytes != 0u)
		{
			return Desc.MaxReadBytes;
		}
		platform::IIoBackend* inner = nullptr;
		{
			const std::lock_guard lock(Mutex);
			inner = Inner;
		}
		return inner != nullptr ? inner->GetMaxReadBytes() : platform::MaxIoRequestBytes;
	}

	virtual platform::HIoFile OpenFile (FStringView Path, FString* OutError = nullptr) override
	{
		platform::IIoBackend* inner = nullptr;
		{
			const std::lock_guard lock(Mutex);
			inner = Inner;
		}
		if (inner != nullptr)
		{
			const platform::HIoFile file = inner->OpenFile(Path, OutError);
			const std::lock_guard lock(Mutex);
			if (file.IsValid())
			{
				OpenFiles.insert_or_assign(file.Value, SOpenFile { FString(Path), nullptr });
				++Stats.FilesOpened;
			}
			else
			{
				++Stats.OpenFailures;
			}
			return file;
		}
		const std::lock_guard lock(Mutex);
		const auto it = Files.find(FString(Path));
		if (it == Files.end())
		{
			++Stats.OpenFailures;
			if (OutError != nullptr)
			{
				*OutError = FString::Format("the fake I/O backend has no file '{}'", Path);
			}
			return {};
		}
		const platform::HIoFile file { NextFile++ };
		OpenFiles.insert_or_assign(file.Value, SOpenFile { FString(Path), it->second });
		++Stats.FilesOpened;
		return file;
	}

	virtual void CloseFile (platform::HIoFile File) override
	{
		platform::IIoBackend* inner = nullptr;
		{
			const std::lock_guard lock(Mutex);
			inner = Inner;
			OpenFiles.erase(File.Value);
		}
		if (inner != nullptr)
		{
			inner->CloseFile(File);
		}
	}

	virtual void AttachGpuDevice (void* NativeDevice) override
	{
		platform::IIoBackend* inner = nullptr;
		{
			const std::lock_guard lock(Mutex);
			AttachedDevice = NativeDevice;
			inner = Inner;
		}
		if (inner != nullptr)
		{
			inner->AttachGpuDevice(NativeDevice);
		}
	}

	virtual platform::HIoBatch Issue (
		std::span<const platform::SIoRead> Reads,
		std::span<const uint32> GroupEnds,
		platform::EIoPriority Priority,
		platform::IIoCompletionSink& Sink) override
	{
		const uint32 maxReadBytes = GetMaxReadBytes();
		std::unique_lock lock(Mutex);
		const uint64 batchSequence = ++NextBatchSequence;
		const platform::HIoBatch batch { batchSequence };
		const auto now = std::chrono::steady_clock::now();
		++Stats.BatchesIssued;
		Stats.ReadsIssued += Reads.size();

		uint32 begin = 0u;
		for (uint32 groupIndex = 0u; groupIndex < GroupEnds.size(); ++groupIndex)
		{
			const uint32 end = std::min<uint32>(GroupEnds[groupIndex], static_cast<uint32>(Reads.size()));
			SGroup& group = Pending.emplace_back();
			group.Sequence = NextGroupSequence++;
			group.Batch = batch;
			group.GroupIndex = groupIndex;
			group.FirstRead = begin;
			group.Sink = &Sink;
			group.bWrapped = Inner != nullptr;
			const uint64 base = FakeIoMix(Desc.Seed ^ FakeIoMix(batchSequence) ^ FakeIoMix(0x51EDull + groupIndex));
			group.OrderKey = FakeIoMix(base ^ 0x0DE5ull);
			double delayMs = Desc.MaxDelayMs * static_cast<double>(base % 1000001u) / 1000000.0;
			if (static_cast<double>(FakeIoMix(base ^ 0x1A7Eull) % 1000000u) < Desc.LateFraction * 1000000.0)
			{
				delayMs += Desc.LateDelayMs;
			}
			for (uint32 i = begin; i < end; ++i)
			{
				SRead& read = group.Reads.emplace_back();
				read.Read = Reads[i];
				read.bLandsIfCancelled = (FakeIoMix(base ^ (0xCA9CE1ull + i)) & 1u) != 0u;
				read.bGpu = Reads[i].NativeResource != nullptr;
				group.bGpu = group.bGpu || read.bGpu;
				if (GetLiveAddress(read.Read) != nullptr && bCheckLiveness)
				{
					read.LiveSerial =
						assets::CAssetHeap::GetLiveSerial(GetLiveAddress(read.Read), GetDestinationBytes(read.Read));
					if (read.LiveSerial == 0u)
					{
						++Violations;   // issued into something that is not a live CAssetHeap block
						read.bViolated = true;
					}
				}
				const auto file = OpenFiles.find(Reads[i].File.Value);
				if (file != OpenFiles.end())
				{
					read.Path = file->second.Path;
					read.Source = file->second.Bytes;
				}
				if (FaultHook)
				{
					const SReadFault fault = FaultHook(SReadInfo {
						batchSequence, groupIndex, i, read.Path, Reads[i].Offset, Reads[i].Size, Reads[i].CancelTag
					});
					delayMs += fault.ExtraDelayMs;
					read.bInjectedFailure = fault.bFail;
				}
			}
			group.Due = now + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
				std::chrono::duration<double, std::milli>(delayMs));
			begin = end;
		}

		// A GPU batch (every group writes the GPU) completes whole: one due time (its latest group's) and one order key
		// (its lowest), and a fence of its own. Never forwarded to a wrapped backend.
		const auto firstGroup = Pending.end() - static_cast<std::ptrdiff_t>(GroupEnds.size());
		const bool bGpuBatch = !GroupEnds.empty()
			&& std::all_of(firstGroup, Pending.end(), [] (const SGroup& Group) { return Group.bGpu; });
		if (bGpuBatch)
		{
			auto due = firstGroup->Due;
			uint64 orderKey = firstGroup->OrderKey;
			for (auto it = firstGroup; it != Pending.end(); ++it)
			{
				due = std::max(due, it->Due);
				orderKey = std::min(orderKey, it->OrderKey);
			}
			for (auto it = firstGroup; it != Pending.end(); ++it)
			{
				it->Due = due;
				it->OrderKey = orderKey;
				it->bGpuBatch = true;
				it->bWrapped = false;
			}
			GpuFences.insert_or_assign(batchSequence, std::make_unique<SFakeGpuFence>());
		}

		// The refusals, for the fake's own groups only (an unwrapped batch, or a GPU batch): a wrapped batch that mixes GPU
		// writes with reads into memory is the inner backend's whole, and its destinations need not be the fake's.
		if (Inner == nullptr || bGpuBatch)
		{
			for (auto it = Pending.end() - static_cast<std::ptrdiff_t>(GroupEnds.size()); it != Pending.end(); ++it)
			{
				for (SRead& read : it->Reads)
				{
					read.bRefused = read.bGpu && IsGpuWriteRefusedLocked(read.Read, maxReadBytes);
				}
			}
		}

		platform::IIoBackend* inner = Inner;
		if (inner == nullptr || bGpuBatch)
		{
			lock.unlock();
			Changed.notify_all();
			return batch;
		}

		// Wrapped: the inner backend reads into the destinations and reports to this object (OnGroupsComplete), which
		// holds each status until the schedule releases it. A synchronous inner reports before Issue returns, so the
		// batch is attributed through IssuingBatch until the inner's batch id is known.
		InnerReports.insert_or_assign(batchSequence, std::vector<bool>(GroupEnds.size(), false));
		IssuingBatch = batchSequence;
		IssuingThread = std::this_thread::get_id();
		++IssuesInFlight;
		lock.unlock();
		const platform::HIoBatch innerBatch = inner->Issue(Reads, GroupEnds, Priority, *this);
		lock.lock();
		--IssuesInFlight;
		IssuingBatch = 0u;
		InnerBatches.insert_or_assign(innerBatch.Value, batchSequence);
		if (const auto orphans = OrphanStatuses.find(innerBatch.Value); orphans != OrphanStatuses.end())
		{
			const std::vector<platform::SIoGroupStatus> statuses = std::move(orphans->second);
			OrphanStatuses.erase(orphans);
			ApplyInnerStatusesLocked(batchSequence, statuses);
		}
		lock.unlock();
		Changed.notify_all();
		return batch;
	}

	virtual void Cancel (uint64 TagMask, uint64 TagValue) override
	{
		std::vector<uint64> atOnce;
		platform::IIoBackend* inner = nullptr;
		{
			const std::lock_guard lock(Mutex);
			++Stats.CancelCalls;
			inner = Inner;
			for (SGroup& group : Pending)
			{
				bool bReached = false;
				for (SRead& read : group.Reads)
				{
					if ((read.Read.CancelTag & TagMask) == TagValue)
					{
						read.bCancelled = true;
						bReached = true;
					}
				}
				if (bReached && Desc.Mode == EMode::ManualStep && Desc.bReportCancelledAtOnce)
				{
					atOnce.push_back(group.Sequence);
				}
			}
		}
		if (inner != nullptr)
		{
			inner->Cancel(TagMask, TagValue);
		}
		for (const uint64 sequence : atOnce)
		{
			std::unique_lock lock(Mutex);
			CompleteAndReport(lock, sequence);
		}
	}

	// A GPU batch's fence (its own SFakeGpuFence, value 1); false for a batch that is no GPU batch of this fake.
	virtual bool GetGpuFence (platform::HIoBatch Batch, platform::SNativeFence& Out) const override
	{
		const std::lock_guard lock(Mutex);
		const auto it = GpuFences.find(Batch.Value);
		if (it == GpuFences.end())
		{
			Out = platform::SNativeFence {};
			return false;
		}
		Out = platform::SNativeFence { it->second.get(), 1u };
		return true;
	}

	[[nodiscard]] virtual platform::SIoBackendStats GetStats () const override
	{
		const std::lock_guard lock(Mutex);
		platform::SIoBackendStats stats = Stats;
		stats.FilesOpen = OpenFiles.size();
		stats.GroupsInFlight = static_cast<uint32>(Pending.size());
		uint32 reads = 0u;
		for (const SGroup& group : Pending)
		{
			reads += static_cast<uint32>(group.Reads.size());
		}
		stats.ReadsInFlight = reads;
		return stats;
	}

private:
	struct SOpenFile
	{
		FString Path;
		std::shared_ptr<const std::vector<uint8>> Bytes;   // null when wrapped
	};


	struct SRead
	{
		platform::SIoRead Read;
		FString Path;
		std::shared_ptr<const std::vector<uint8>> Source;
		bool bInjectedFailure = false;
		bool bCancelled = false;
		bool bLandsIfCancelled = false;
		uint64 LiveSerial = 0u;   // the destination's (a GPU write's: its source's) CAssetHeap serial at Issue (0: not checked)
		bool bViolated = false;   // counted in Violations already: never counted twice, never written
		bool bGpu = false;        // a GPU write (NativeResource set)
		bool bRefused = false;    // a GPU write the backend never accepts (decided at Issue)
	};


	struct SGroup
	{
		uint64 Sequence = 0u;
		platform::HIoBatch Batch;
		uint32 GroupIndex = 0u;
		uint32 FirstRead = 0u;
		platform::IIoCompletionSink* Sink = nullptr;
		uint64 OrderKey = 0u;
		std::chrono::steady_clock::time_point Due;
		std::vector<SRead> Reads;
		bool bWrapped = false;
		bool bInnerReported = false;
		platform::SIoGroupStatus InnerStatus;
		bool bGpu = false;        // a read of it writes the GPU
		bool bGpuBatch = false;   // its batch is a GPU batch: it completes with the whole batch
	};


	// ---- IIoCompletionSink (the inner backend's reports) ----

	virtual void OnGroupsComplete (
		platform::HIoBatch InnerBatch,
		std::span<const platform::SIoGroupStatus> Groups) override
	{
		{
			const std::lock_guard lock(Mutex);
			const std::vector<platform::SIoGroupStatus> statuses(Groups.begin(), Groups.end());
			if (const auto it = InnerBatches.find(InnerBatch.Value); it != InnerBatches.end())
			{
				ApplyInnerStatusesLocked(it->second, statuses);
			}
			else if (IssuingBatch != 0u && IssuingThread == std::this_thread::get_id())
			{
				ApplyInnerStatusesLocked(IssuingBatch, statuses);
			}
			else
			{
				std::vector<platform::SIoGroupStatus>& orphans = OrphanStatuses[InnerBatch.Value];
				orphans.insert(orphans.end(), statuses.begin(), statuses.end());
			}
		}
		Changed.notify_all();
	}

	void ApplyInnerStatusesLocked (uint64 BatchSequence, std::span<const platform::SIoGroupStatus> Statuses)
	{
		std::vector<bool>* reported = nullptr;
		if (const auto it = InnerReports.find(BatchSequence); it != InnerReports.end())
		{
			reported = &it->second;
		}
		for (const platform::SIoGroupStatus& status : Statuses)
		{
			// Each group of the batch exactly once: a second status, or one for a group the batch does not have, means
			// the inner backend may have written into a destination whose group its caller already owns again.
			if (reported == nullptr || status.Group >= reported->size() || (*reported)[status.Group])
			{
				++Violations;
				continue;
			}
			(*reported)[status.Group] = true;
			const auto group = std::find_if(Pending.begin(), Pending.end(), [&] (const SGroup& Group)
			{
				return Group.Batch.Value == BatchSequence && Group.GroupIndex == status.Group;
			});
			if (group == Pending.end())
			{
				++Violations;   // not pending, yet not reported by the inner backend before: cannot happen, counted anyway
				continue;
			}
			group->bInnerReported = true;
			group->InnerStatus = status;
			// The inner backend wrote its reads before reporting them: every destination must still be its block.
			for (SRead& read : group->Reads)
			{
				CheckLiveLocked(read);
			}
		}
	}

	// The bytes a read's destination must hold (a GPU write's source: its Size).
	[[nodiscard]] static uint64 GetDestinationBytes (const platform::SIoRead& Io) noexcept
	{
		return Io.NativeResource != nullptr ? Io.Size : std::max<uint64>(Io.Size, Io.RawSize);
	}

	// The CAssetHeap memory the issuer must keep until the group reports: a CPU read's destination, a GPU write's source.
	[[nodiscard]] static const void* GetLiveAddress (const platform::SIoRead& Io) noexcept
	{
		return Io.NativeResource != nullptr ? Io.SourceMemory : Io.Memory;
	}

	// Whether the backend would never accept GPU write Io (decision 17; M9a decision 27), as DirectStorage's refuses it: no
	// device, a file source or no source memory, a backend codec, larger than one read may be; a buffer write of size 0, past
	// its buffer's end or into a texture; a texture write into a buffer.
	[[nodiscard]] bool IsGpuWriteRefusedLocked (const platform::SIoRead& Io, uint32 MaxReadBytes) const noexcept
	{
		if (AttachedDevice == nullptr || Io.File.IsValid() || Io.SourceMemory == nullptr
			|| Io.Codec != platform::EIoCodec::None || Io.Size > MaxReadBytes)
		{
			return true;
		}
		const EFakeGpuResourceKind kind = GetFakeGpuResourceKind(Io.NativeResource);
		if (Io.SubresourceCount != 0u)
		{
			return kind != EFakeGpuResourceKind::Texture;
		}
		if (kind != EFakeGpuResourceKind::Buffer)
		{
			return true;
		}
		const uint64 bytes = CFakeGpuBuffer::FromNative(Io.NativeResource).Bytes.size();
		return Io.Size == 0u || Io.BufferOffset > bytes || Io.Size > bytes - Io.BufferOffset;
	}

	// Whether Read's destination is still the CAssetHeap block it was at Issue (always, for unchecked plain memory or no
	// destination); a destination freed since - even if its address now belongs to a new block - is counted, once.
	bool CheckLiveLocked (SRead& Read)
	{
		if (Read.bViolated)
		{
			return false;
		}
		if (GetLiveAddress(Read.Read) == nullptr || Read.LiveSerial == 0u)
		{
			return true;
		}
		if (assets::CAssetHeap::GetLiveSerial(GetLiveAddress(Read.Read), GetDestinationBytes(Read.Read))
			!= Read.LiveSerial)
		{
			++Violations;
			Read.bViolated = true;
			return false;
		}
		return true;
	}

	// ---- Completing a group ----

	// Whether the group's data is there to report (always, unless wrapped and the inner backend has not reported it).
	[[nodiscard]] static bool IsReady (const SGroup& Group) noexcept { return !Group.bWrapped || Group.bInnerReported; }

	// Writes (unwrapped) and reports the pending group Sequence: the writes under the lock, the sink call outside it.
	// Waits for a wrapped group's inner report.
	bool CompleteAndReport (std::unique_lock<std::mutex>& Lock, uint64 Sequence)
	{
		const auto find = [this, Sequence] ()
		{
			return std::find_if(
				Pending.begin(), Pending.end(),
				[Sequence] (const SGroup& Group) { return Group.Sequence == Sequence; });
		};
		if (find() == Pending.end())
		{
			return false;
		}
		Changed.wait(Lock, [&] ()
		{
			const auto it = find();
			return it == Pending.end() || IsReady(*it) || bStopping;
		});
		const auto it = find();
		if (it == Pending.end() || !IsReady(*it))
		{
			return false;
		}
		if (it->bGpuBatch)
		{
			return CompleteGpuBatchAndReport(Lock, it->Batch);
		}
		SGroup group = std::move(*it);
		Pending.erase(it);
		const platform::SIoGroupStatus status = FinishLocked(group);
		Reported.push_back(group.Sequence);
		++SinkCallsInFlight;   // out of Pending, not yet reported: WaitUntilAllReported waits for it
		Lock.unlock();
		group.Sink->OnGroupsComplete(group.Batch, std::span<const platform::SIoGroupStatus>(&status, 1u));
		Lock.lock();
		--SinkCallsInFlight;
		Changed.notify_all();
		return true;
	}

	platform::SIoGroupStatus FinishLocked (SGroup& Group)
	{
		platform::SIoGroupStatus status;
		status.Group = Group.GroupIndex;
		if (Group.bWrapped)
		{
			status = Group.InnerStatus;
			status.Group = Group.GroupIndex;
		}
		// bCancelled (SIoGroupStatus): a read of it was cancelled, and nothing else - a refusal, an injected failure, a failed
		// write, a wrapped group's inner failure - failed it.
		bool bAnyCancelled = Group.bWrapped && Group.InnerStatus.bCancelled;
		bool bOtherFailure = Group.bWrapped && Group.InnerStatus.bFailed && !Group.InnerStatus.bCancelled;
		for (uint32 i = 0u; i < Group.Reads.size(); ++i)
		{
			SRead& read = Group.Reads[i];
			// Every destination (a GPU write's source), landing or not: the issuer may free it only once this report is out.
			const bool bLive = CheckLiveLocked(read);
			// A wrapped group's reads are the inner backend's, a GPU write of a mixed batch included: its status says how
			// they went, and the fake writes none of them.
			bool bOk = Group.bWrapped
				|| (read.bGpu ? !read.bRefused && bLive && WriteGpuLocked(read) : bLive && WriteLocked(read));
			bAnyCancelled |= read.bCancelled;
			bOtherFailure |= read.bInjectedFailure || (read.bRefused && !Group.bWrapped) || (!bOk && !read.bCancelled);
			if (read.bCancelled || read.bInjectedFailure)
			{
				bOk = false;
			}
			if (read.bRefused && !Group.bWrapped)
			{
				status.bRefused = true;
			}
			if (!bOk && !status.bFailed)
			{
				status.bFailed = true;
				status.FirstFailure = Group.FirstRead + i;
			}
			if (bOk && !Group.bWrapped)
			{
				Stats.BytesRead += read.Read.Size;
			}
		}
		status.bCancelled = status.bFailed && !status.bRefused && bAnyCancelled && !bOtherFailure;
		if (status.bFailed)
		{
			++Stats.GroupsFailed;
		}
		return status;
	}

	// One unwrapped read into its destination, whose liveness FinishLocked checked; false when it fails. A cancelled read
	// lands or not by the seed.
	bool WriteLocked (const SRead& Read)
	{
		const platform::SIoRead& io = Read.Read;
		if (Read.bCancelled && !(Desc.bCancelledReadsMayLand && Read.bLandsIfCancelled))
		{
			return false;
		}
		const uint32 maxReadBytes = Desc.MaxReadBytes != 0u ? Desc.MaxReadBytes : platform::MaxIoRequestBytes;   // unwrapped
		if (Read.bInjectedFailure || !Read.Source || io.Memory == nullptr || io.NativeResource != nullptr
			|| io.Codec != platform::EIoCodec::None || io.RawSize != io.Size || io.Size > maxReadBytes
			|| io.Offset > Read.Source->size() || Read.Source->size() - io.Offset < io.Size)
		{
			return false;
		}
		if (io.Size != 0u)
		{
			std::memcpy(io.Memory, Read.Source->data() + io.Offset, io.Size);
		}
		return true;
	}

	// One GPU write into its CFakeGpuTexture or CFakeGpuBuffer (see the header comment), whose source's liveness
	// FinishLocked checked and which the refusal checked is of the write's kind; false when it fails. A cancelled write lands
	// or not by the seed.
	bool WriteGpuLocked (const SRead& Read)
	{
		const platform::SIoRead& io = Read.Read;
		if (Read.bCancelled && !(Desc.bCancelledReadsMayLand && Read.bLandsIfCancelled))
		{
			return false;
		}
		if (io.SubresourceCount == 0u)
		{
			CFakeGpuBuffer& buffer = CFakeGpuBuffer::FromNative(io.NativeResource);
			if (Read.bInjectedFailure || io.Size == 0u || io.BufferOffset > buffer.Bytes.size()
				|| io.Size > buffer.Bytes.size() - io.BufferOffset)
			{
				return false;
			}
			std::memcpy(buffer.Bytes.data() + io.BufferOffset, io.SourceMemory, io.Size);
			++buffer.WritesLanded;
			return true;
		}
		CFakeGpuTexture& texture = CFakeGpuTexture::FromNative(io.NativeResource);
		const uint8* const source = static_cast<const uint8*>(io.SourceMemory);
		if (Read.bInjectedFailure || io.FirstSubresource >= texture.MipCount
			|| io.SubresourceCount > texture.MipCount - io.FirstSubresource)
		{
			return false;
		}
		if (io.RegionBottom > io.RegionTop)
		{
			// Rows [RegionTop, RegionBottom) of one subresource: a band, laid out at its pitch with the last row unpadded.
			const assets::STextureFootprint& footprint = texture.Footprints[io.FirstSubresource];
			if (io.SubresourceCount != 1u || io.RegionBottom > footprint.RowCount
				|| io.Size != assets::GetTextureRowsBytes(
					footprint.RowPitch, footprint.RowBytes, io.RegionBottom - io.RegionTop))
			{
				return false;
			}
			std::memcpy(
				texture.Subresources[io.FirstSubresource].data()
					+ static_cast<size_t>(io.RegionTop) * footprint.RowPitch,
				source, io.Size);
		}
		else
		{
			if (io.RegionTop != 0u || io.RegionBottom != 0u)
			{
				return false;   // an empty region
			}
			std::vector<assets::STextureFootprint> footprints(io.SubresourceCount);
			const uint64 total = assets::ComputeTextureFootprints(
				texture.Width, texture.Height, io.FirstSubresource, io.SubresourceCount, footprints);
			if (total == 0u || io.Size != total)
			{
				return false;
			}
			for (uint32 i = 0u; i < io.SubresourceCount; ++i)
			{
				std::vector<uint8>& subresource = texture.Subresources[io.FirstSubresource + i];
				std::memcpy(subresource.data(), source + footprints[i].Offset, subresource.size());
			}
		}
		++texture.WritesLanded;
		return true;
	}

	// A GPU batch completes whole (decision 9): every group's writes, then its fence, then each group's report in group
	// order, outside the lock.
	bool CompleteGpuBatchAndReport (std::unique_lock<std::mutex>& Lock, platform::HIoBatch Batch)
	{
		std::vector<SGroup> groups;
		for (auto it = Pending.begin(); it != Pending.end();)
		{
			if (it->Batch == Batch)
			{
				groups.push_back(std::move(*it));
				it = Pending.erase(it);
			}
			else
			{
				++it;
			}
		}
		std::sort(
			groups.begin(), groups.end(),
			[] (const SGroup& A, const SGroup& B) { return A.GroupIndex < B.GroupIndex; });
		std::vector<platform::SIoGroupStatus> statuses;
		for (SGroup& group : groups)
		{
			statuses.push_back(FinishLocked(group));
			Reported.push_back(group.Sequence);
		}
		if (const auto fence = GpuFences.find(Batch.Value); fence != GpuFences.end())
		{
			fence->second->Completed.store(1u, std::memory_order_release);
		}
		++SinkCallsInFlight;   // the batch's reports, out of Pending: WaitUntilAllReported waits for them
		Lock.unlock();
		for (size_t i = 0u; i < groups.size(); ++i)
		{
			groups[i].Sink->OnGroupsComplete(Batch, std::span<const platform::SIoGroupStatus>(&statuses[i], 1u));
		}
		Lock.lock();
		--SinkCallsInFlight;
		Changed.notify_all();
		return !groups.empty();
	}

	// EMode::Scheduled: reports each group once it is due and ready, earliest due first, the order key breaking ties.
	void CompletionMain ()
	{
		std::unique_lock lock(Mutex);
		while (!bStopping)
		{
			SGroup* next = nullptr;
			for (SGroup& group : Pending)
			{
				if (IsReady(group)
					&& (next == nullptr || group.Due < next->Due
						|| (group.Due == next->Due && group.OrderKey < next->OrderKey)))
				{
					next = &group;
				}
			}
			if (next == nullptr)
			{
				Changed.wait(lock);
				continue;
			}
			if (next->Due > std::chrono::steady_clock::now())
			{
				// A copy: wait_until reads its time again after the wait, when Pending may have moved or lost the group.
				const std::chrono::steady_clock::time_point due = next->Due;
				Changed.wait_until(lock, due);
				continue;
			}
			CompleteAndReport(lock, next->Sequence);
		}
	}

	const SDesc Desc;
	mutable std::mutex Mutex;
	mutable std::condition_variable Changed;
	std::thread Thread;
	bool bStopping = false;
	bool bCheckLiveness = true;

	std::unordered_map<FString, std::shared_ptr<const std::vector<uint8>>> Files;
	std::unordered_map<uint64, SOpenFile> OpenFiles;
	uint64 NextFile = 1u;
	FFaultHook FaultHook;
	platform::IIoBackend* Inner = nullptr;
	void* AttachedDevice = nullptr;

	std::vector<SGroup> Pending;
	std::vector<uint64> Reported;
	uint64 NextBatchSequence = 0u;
	uint64 NextGroupSequence = 0u;
	uint32 Violations = 0u;
	platform::SIoBackendStats Stats;

	uint64 IssuingBatch = 0u;
	std::thread::id IssuingThread;
	uint32 IssuesInFlight = 0u;                        // wrapped Issues whose inner batch id is not mapped yet
	uint32 SinkCallsInFlight = 0u;                     // reports out of Pending whose sink call has not returned yet
	std::unordered_map<uint64, uint64> InnerBatches;   // the inner backend's batch id -> this one's batch sequence
	std::unordered_map<uint64, std::vector<platform::SIoGroupStatus>> OrphanStatuses;
	std::unordered_map<uint64, std::vector<bool>> InnerReports;             // per wrapped batch: which groups the inner reported
	std::unordered_map<uint64, std::unique_ptr<SFakeGpuFence>> GpuFences;   // per GPU batch, kept for the fake's life
};
}
