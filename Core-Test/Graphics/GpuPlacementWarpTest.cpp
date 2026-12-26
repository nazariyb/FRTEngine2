// Placement on a device (Graphics/Render/RHI/Device.h: CDevice::CreateBuffer and CreateTexture with SGpuPlacement,
// CreateHeapAllocator, Destroy's range retirement; GpuHeapAllocator.h; AssetManager-Design §8.6, §16.5; port brief §7.2 M9a,
// Q20, R15; M9a decisions 23, 27, 28; piece H9), on WARP through GpuTestSupport's backends. Invariants:
// - A placed buffer and a placed texture, written by the device's upload path, read back equal through a copy.
// - A placed buffer's used bytes (its range, the allocator's figure) are its size rounded up to GpuBufferPlacementAlignment.
// - A destroyed resource's range is not reused before its release fence was reached and processed, and is after: the next
//   resource of its size is placed at its offset (the allocator's determinism).
// - Two resources at adjacent ranges of one heap do not overlap: each reads back its own bytes.
// - Placed resources start in Common, the engine state nvrhi creates them in (DirectStorage's destination rule).
// - A release pending when the resource's creator has gone frees its range into the live allocator at
//   ProcessDeferredReleases, and one pending at CDevice::Shutdown is freed before the allocators go (no leak line).
// - A placed resource released through the public DeferRelease instead of Destroy still returns its range with its fence,
//   and one [rhi] error line says it should have gone through Destroy; a creation that throws after its bind returns its
//   range at once.
// - Refusal (decision 28's heap tier 2): a bind that fails on a device that places fails that resource alone (the next is
//   placed, no refusal line); a device on which neither its first placement nor a probe buffer can bind refuses placement
//   in one line and makes every resource asked to be placed from then on committed, which works as before (faults made
//   through Device.cpp's dev seam, as WARP and the RTX 4080 are both tier 2).
// - The stale-bytes case (port R15: placed memory is not zeroed): buffer A placed in a range, filled with 0xCD by the upload
//   path and destroyed; after its fence buffer B is placed in the same range and written through CDirectStorageIoBackend's
//   split buffer writes; B reads back as its own bytes over its whole size. The control, the same case with one split write
//   skipped, shows 0xCD in that write's range, so a writer that left a gap would be caught. On a tree whose DirectStorage
//   backend takes buffer destinations (D9's, DirectStorageTakesBufferDestinations) a refusal fails both; only a tree
//   without them skips.
// - The reuse case on a WARP device with the D3D12 debug layer and GPU-based validation (a child process: the layer is
//   process-wide): a placed texture and a placed buffer written through DirectStorage (the buffer only on a tree that takes
//   buffer destinations, else through the upload path), released, their ranges placed again and written, published (the
//   external wait and the transition) and read back through a copy, with no debug-layer message. Its hardware twin is
//   GpuPlacementGpuTest. The child then runs the aliasing control: two buffers and two textures each bound to one range at
//   once and written one after the other in one command list with no aliasing barrier, which D3D12 asks for there; its
//   message count is printed beside the case's, so a run shows whether the layer reports a missing aliasing barrier at all
//   (on this machine's layer it does not: decision 28's answer rests on the D3D12 rules the case follows, see
//   RunAliasingControl).
// WARP is the software adapter, not a hardware device: no GPU lock, the normal suite. Dev, non-Headless builds only
// (GpuTestSupport is compiled out of Release and *-Headless). Every wait is bounded.
#include <gtest/gtest.h>

#include "TestCommon.h"
#include "BuildConfig.h"

#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <span>
#include <utility>
#include <vector>

#include <nvrhi/nvrhi.h>

#include "TestProcess.h"
#include "Assets/Types/TextureTypes.h"
#include "Graphics/Render/RHI/Device.h"
#include "Graphics/Render/RHI/GpuBackend.h"
#include "Graphics/Render/RHI/GpuHeapAllocator.h"
#include "Graphics/Render/RHI/GpuTestSupport.h"
#include "Log/LogCapture.h"
#include "Platform/IoBackend.h"
#include "Platform/Platform.h"

using namespace frt;
using namespace frt::graphics;


namespace frt::graphics::rhi::gputest
{
// GpuTestSupport.cpp's placement helpers (H9; not in the S0 header): a backend on WARP or the hardware adapter, with the
// D3D12 debug layer and GPU-based validation when asked (only in a process of its own), and its debug-layer messages.
FRT_CORE_API std::unique_ptr<IGpuBackend> CreatePlacementTestBackend (
	bool bHardware,
	bool bDebugLayer,
	bool bGpuBasedValidation,
	FString* OutError);
FRT_CORE_API std::vector<FString> TakePlacementTestBackendMessages (IGpuBackend& Backend);
}


namespace frt::graphics::rhi
{
// Device.cpp's dev test seam (Device.h is S0b's): the next Binds binds of placed resources fail as a bind nvrhi refused (the
// placement probe's too when bProbe), and the next AfterBind creations of a placed resource throw right after their bind.
FRT_CORE_API void SetPlacementFaultsForTest (uint32 Binds, bool bProbe, uint32 AfterBind);
}


namespace
{
constexpr uint64 Unit = rhi::GpuBufferPlacementAlignment;
constexpr uint8 Stale = 0xCDu;

[[nodiscard]] constexpr uint64 AlignUp (uint64 Value, uint64 Alignment)
{
	return (Value + Alignment - 1u) & ~(Alignment - 1u);
}

[[nodiscard]] std::vector<uint8> SeededBytes (size_t Count, uint64 Seed)
{
	std::vector<uint8> bytes(Count);
	std::mt19937_64 random(Seed);
	for (uint8& byte : bytes)
	{
		// Never the stale byte, so a byte left unwritten can never pass for a written one.
		do
		{
			byte = static_cast<uint8>(random() >> 56u);
		}
		while (byte == Stale);
	}
	return bytes;
}

[[nodiscard]] nvrhi::BufferDesc AssetBufferDesc (uint64 Bytes, const char* Name)
{
	nvrhi::BufferDesc desc;
	desc.setByteSize(Bytes)
		.setCanHaveRawViews(true)
		.setInitialState(nvrhi::ResourceStates::Common)
		.setKeepInitialState(false)
		.setDebugName(Name);
	return desc;
}

// The GpuTextures pool's texture (GpuTexturePool.cpp's Create): RGBA8 typeless in Common, a shader resource.
[[nodiscard]] nvrhi::TextureDesc AssetTextureDesc (uint32 Width, uint32 Height, uint32 Mips, const char* Name)
{
	nvrhi::TextureDesc desc;
	desc.setWidth(Width)
		.setHeight(Height)
		.setMipLevels(Mips)
		.setFormat(nvrhi::Format::RGBA8_UNORM)
		.setIsTypeless(true)
		.setInitialState(nvrhi::ResourceStates::Common)
		.setKeepInitialState(false)
		.setDebugName(Name);
	desc.isShaderResource = true;
	return desc;
}


/**
 * A CDevice over a backend, driven as the renderer drives it: frames with a fence value each (BeginFrame, the frame's list,
 * the external waits, execute, signal), and the deferred releases processed with the completed value. Its allocator is
 * the device's own ("PlacementTest"). Shut down before the backend goes.
 */
class CPlacementRig
{
public:
	explicit CPlacementRig (rhi::IGpuBackend& InBackend)
		: Backend(InBackend)
	{
		Device.Init(Backend.GetDevice(), Backend.GetCaps(), Backend.GetLiveObjects());
		Allocator = &Device.CreateHeapAllocator("PlacementTest");
		Device.BeginFrame(NextValue);
	}

	~CPlacementRig () { Shutdown(); }

	CPlacementRig (const CPlacementRig&) = delete;
	CPlacementRig& operator= (const CPlacementRig&) = delete;

	void Shutdown ()
	{
		if (bShutDown)
		{
			return;
		}
		bShutDown = true;
		Backend.Signal(NextValue);
		Backend.WaitForValue(NextValue);
		Device.Shutdown();
		Backend.GetDevice()->runGarbageCollection();
	}

	[[nodiscard]] rhi::SGpuBuffer Buffer (uint64 Bytes, const char* Name = "PlacementTest buffer")
	{
		rhi::SBufferViews views;
		views.Srv = rhi::EBufferViewKind::Raw;
		return Device.CreateBuffer(AssetBufferDesc(Bytes, Name), views, rhi::SGpuPlacement { Allocator });
	}

	[[nodiscard]] rhi::SGpuTexture Texture (
		uint32 Width,
		uint32 Height,
		uint32 Mips,
		const char* Name = "PlacementTest texture")
	{
		rhi::STextureViews views;
		views.SrvFormat = nvrhi::Format::RGBA8_UNORM;
		return Device.CreateTexture(
			AssetTextureDesc(Width, Height, Mips, Name), views,
			rhi::SGpuPlacement { TextureAllocator != nullptr ? TextureAllocator : Allocator });
	}

	// One frame: Record's commands on a list of their own, run after the external waits; the frame's fence waited for (at
	// most 30 s) and the deferred releases processed. Returns the frame's fence value.
	template <typename TRecord>
	uint64 Frame (TRecord&& Record, std::span<const platform::SNativeFence> Waits = {})
	{
		nvrhi::IDevice& nvrhiDevice = *Backend.GetDevice();
		const uint64 value = NextValue;
		{
			nvrhi::CommandListHandle list = nvrhiDevice.createCommandList();
			list->open();
			list->setEnableAutomaticBarriers(false);
			Record(*list);
			list->close();
			for (const platform::SNativeFence& wait : Waits)
			{
				Backend.QueueWaitExternal(wait);
			}
			nvrhiDevice.executeCommandList(list);
		}
		Backend.Signal(value);
		Backend.WaitForValue(value);
		EXPECT_GE(Backend.GetCompletedValue(), value) << "the frame did not complete";
		Device.ProcessDeferredReleases(Backend.GetCompletedValue());
		nvrhiDevice.runGarbageCollection();
		Device.BeginFrame(++NextValue);
		return value;
	}

	// The destroy of a resource in a frame that ends: its release fence is that frame's, reached and processed on return.
	template <typename TResource>
	void DestroyAndRetire (TResource& Resource)
	{
		Device.Destroy(Resource);
		(void)Frame([] (nvrhi::ICommandList&) {});
	}

	// Buffer's first Bytes bytes through a copy into a readback buffer, in a frame of their own.
	[[nodiscard]] std::vector<uint8> ReadBack (rhi::SGpuBuffer& Buffer, uint64 Bytes)
	{
		nvrhi::BufferDesc desc;
		desc.setByteSize(Bytes)
			.setCpuAccess(nvrhi::CpuAccessMode::Read)
			.setInitialState(nvrhi::ResourceStates::CopyDest)
			.setKeepInitialState(false)
			.setDebugName("PlacementTest readback");
		rhi::SGpuBuffer readback = Device.CreateBuffer(desc);
		(void)Frame([&] (nvrhi::ICommandList& List)
		{
			rhi::CBarrierBatch barriers;
			const nvrhi::ResourceStates state = Buffer.State;
			barriers.Transition(Buffer, nvrhi::ResourceStates::CopySource);
			barriers.Flush(&List);
			List.copyBuffer(readback.Buffer, 0u, Buffer.Buffer, 0u, Bytes);
			barriers.Transition(Buffer, state);
			barriers.Flush(&List);
		});
		std::vector<uint8> bytes(readback.Mapped, readback.Mapped + Bytes);
		Device.Destroy(readback);
		return bytes;
	}

	// Texture's mip Mip as tight rows, through a staging texture, in a frame of their own.
	[[nodiscard]] std::vector<uint8> ReadBack (rhi::SGpuTexture& Texture, uint32 Mip)
	{
		nvrhi::IDevice& nvrhiDevice = *Backend.GetDevice();
		nvrhi::TextureDesc desc = Texture.Texture->getDesc();
		desc.isVirtual = false;
		desc.debugName = "PlacementTest staging";
		nvrhi::StagingTextureHandle staging = nvrhiDevice.createStagingTexture(desc, nvrhi::CpuAccessMode::Read);
		EXPECT_TRUE(staging);
		if (!staging)
		{
			return {};
		}
		Backend.GetLiveObjects().Add(staging.Get(), "staging texture", "PlacementTest staging");
		const nvrhi::TextureSlice slice = nvrhi::TextureSlice().setMipLevel(Mip);
		(void)Frame([&] (nvrhi::ICommandList& List)
		{
			rhi::CBarrierBatch barriers;
			const nvrhi::ResourceStates state = Texture.State;
			barriers.Transition(Texture, nvrhi::ResourceStates::CopySource);
			barriers.Flush(&List);
			List.copyTexture(staging, slice, Texture.Texture, slice);
			barriers.Transition(Texture, state);
			barriers.Flush(&List);
		});
		size_t rowPitch = 0u;
		const auto* const base = static_cast<const uint8*>(
			nvrhiDevice.mapStagingTexture(staging, slice, nvrhi::CpuAccessMode::Read, &rowPitch));
		std::vector<uint8> tight;
		if (base != nullptr)
		{
			const uint32 width = std::max(Texture.Width >> Mip, 1u);
			const uint32 height = std::max(Texture.Height >> Mip, 1u);
			for (uint32 row = 0u; row < height; ++row)
			{
				tight.insert(
					tight.end(), base + static_cast<size_t>(row) * rowPitch,
					base + static_cast<size_t>(row) * rowPitch + width * 4u);
			}
			nvrhiDevice.unmapStagingTexture(staging);
		}
		Device.DeferRelease(staging.Get());
		return tight;
	}

	rhi::IGpuBackend& Backend;
	rhi::CDevice Device;
	rhi::CGpuHeapAllocator* Allocator = nullptr;
	rhi::CGpuHeapAllocator* TextureAllocator = nullptr;   // textures' own, as the pools have, when set; else Allocator
	uint64 NextValue = 1u;
	bool bShutDown = false;
};


// Records an upload of Bytes into Buffer through the device's upload path, ending in ShaderResource.
void Upload (CPlacementRig& Rig, rhi::SGpuBuffer& Buffer, std::span<const uint8> Bytes)
{
	(void)Rig.Frame([&] (nvrhi::ICommandList& List)
	{
		Rig.Device.UploadBuffer(&List, Buffer, Bytes.data(), Bytes.size(), 0u, nvrhi::ResourceStates::ShaderResource);
	});
}


// Where DirectStorage's reports land (the I/O thread posts, the test waits, bounded).
class CReportSink final : public platform::IIoCompletionSink
{
public:
	virtual void OnGroupsComplete (
		platform::HIoBatch /*Batch*/,
		std::span<const platform::SIoGroupStatus> Groups) override
	{
		{
			const std::scoped_lock lock(Mutex);
			Statuses.insert(Statuses.end(), Groups.begin(), Groups.end());
		}
		Reported.notify_all();
	}

	[[nodiscard]] bool WaitFor (size_t Count, std::chrono::seconds Timeout = std::chrono::seconds(30))
	{
		std::unique_lock lock(Mutex);
		return Reported.wait_for(lock, Timeout, [&] { return Statuses.size() >= Count; });
	}

	[[nodiscard]] std::vector<platform::SIoGroupStatus> Take ()
	{
		const std::scoped_lock lock(Mutex);
		return std::exchange(Statuses, {});
	}

private:
	std::mutex Mutex;
	std::condition_variable Reported;
	std::vector<platform::SIoGroupStatus> Statuses;
};


// The host's DirectStorage backend attached to Backend's device: what the renderer attaches at AttachAssets. Detached and
// destroyed before the device goes.
class CDirectStorageWriter
{
public:
	explicit CDirectStorageWriter (rhi::IGpuBackend& Backend)
	{
		platform::SIoBackendDesc desc;
		desc.bDevHost = true;
		desc.bDisableGpuDecompression = true;
		FString error;
		Io = platform::CreateHostIoBackend(desc, &error);
		EXPECT_NE(Io, nullptr) << error.CStr();
		if (Io != nullptr)
		{
			Io->AttachGpuDevice(Backend.GetNativeDeviceForIo());
		}
	}

	~CDirectStorageWriter ()
	{
		if (Io != nullptr)
		{
			Io->AttachGpuDevice(nullptr);
		}
	}

	CDirectStorageWriter (const CDirectStorageWriter&) = delete;
	CDirectStorageWriter& operator= (const CDirectStorageWriter&) = delete;


	struct SResult
	{
		bool bReported = false;
		bool bFailed = false;
		bool bRefused = false;
		platform::SNativeFence Fence;
	};


	// Writes, one group, at Normal; waits for the report (30 s) and returns the batch's fence.
	SResult Write (std::span<const platform::SIoRead> Writes)
	{
		SResult result;
		if (Io == nullptr || Writes.empty())
		{
			return result;
		}
		const uint32 ends[] = { static_cast<uint32>(Writes.size()) };
		const platform::HIoBatch batch = Io->Issue(Writes, ends, platform::EIoPriority::Normal, Sink);
		result.bReported = Sink.WaitFor(1u);
		for (const platform::SIoGroupStatus& status : Sink.Take())
		{
			result.bFailed = result.bFailed || status.bFailed;
			result.bRefused = result.bRefused || status.bRefused;
		}
		if (result.bReported && !result.bFailed)
		{
			EXPECT_TRUE(Io->GetGpuFence(batch, result.Fence)) << "a batch that wrote has a fence";
		}
		return result;
	}

	[[nodiscard]] uint32 GetMaxReadBytes () const { return Io != nullptr ? Io->GetMaxReadBytes() : 0u; }

	std::unique_ptr<platform::IIoBackend> Io;
	CReportSink Sink;
};


// Mip Mip of Texture as one memory-source write of its GetCopyableFootprints layout (what the cooked chunk holds), its tight
// rows from Tight; Source keeps the bytes until the group is reported.
platform::SIoRead MipWrite (
	rhi::IGpuBackend& Backend,
	rhi::SGpuTexture& Texture,
	uint32 Mip,
	std::span<const uint8> Tight,
	std::vector<uint8>& Source)
{
	assets::STextureFootprint footprint;
	const uint64 total = assets::ComputeTextureFootprints(
		Texture.Width, Texture.Height, Mip, 1u, std::span<assets::STextureFootprint>(&footprint, 1u));
	Source.assign(static_cast<size_t>(total), uint8 { 0u });
	for (uint32 row = 0u; row < footprint.RowCount; ++row)
	{
		std::memcpy(
			Source.data() + footprint.Offset + static_cast<size_t>(row) * footprint.RowPitch,
			Tight.data() + static_cast<size_t>(row) * footprint.RowBytes, footprint.RowBytes);
	}
	platform::SIoRead write;
	write.SourceMemory = Source.data();
	write.Size = static_cast<uint32>(total);
	write.RawSize = write.Size;
	write.NativeResource = Backend.GetNativeTextureForIo(*Texture.Texture);
	write.FirstSubresource = static_cast<uint16>(Mip);
	write.SubresourceCount = 1u;
	return write;
}

// Bytes as consecutive buffer writes into Buffer of at most Split bytes each, Skip (if any) left out: the GpuGeometry pool's
// split of a stream (decision 27), each at its offset.
std::vector<platform::SIoRead> SplitBufferWrites (
	rhi::IGpuBackend& Backend,
	rhi::SGpuBuffer& Buffer,
	std::span<const uint8> Bytes,
	uint64 Split,
	std::optional<size_t> Skip = std::nullopt)
{
	std::vector<platform::SIoRead> writes;
	size_t index = 0u;
	for (uint64 offset = 0u; offset < Bytes.size(); offset += Split, ++index)
	{
		if (Skip && *Skip == index)
		{
			continue;
		}
		platform::SIoRead write;
		write.SourceMemory = Bytes.data() + offset;
		write.Size = static_cast<uint32>(std::min<uint64>(Split, Bytes.size() - offset));
		write.RawSize = write.Size;
		write.NativeResource = Backend.GetNativeBufferForIo(*Buffer.Buffer);
		write.BufferOffset = offset;
		write.SubresourceCount = 0u;
		writes.push_back(write);
	}
	return writes;
}

// Publication as the pools do it: the frame's list waits on the batch's fence, and the resource goes from Common to State.
template <typename TResource>
void Publish (CPlacementRig& Rig, TResource& Resource, const platform::SNativeFence& Fence, nvrhi::ResourceStates State)
{
	const platform::SNativeFence waits[] = { Fence };
	(void)Rig.Frame([&] (nvrhi::ICommandList& List)
	{
		rhi::CBarrierBatch barriers;
		barriers.Transition(Resource, State);
		barriers.Flush(&List);
	}, Fence.Fence != nullptr
		? std::span<const platform::SNativeFence>(waits)
		: std::span<const platform::SNativeFence>());
}

std::unique_ptr<rhi::IGpuBackend> MakeWarpBackend ()
{
	FString error;
	std::unique_ptr<rhi::IGpuBackend> backend = rhi::gputest::CreateWarpBackend(&error);
	EXPECT_TRUE(backend) << error.CStr();
	return backend;
}

/**
 * Whether this tree's DirectStorage backend takes buffer destinations (M9a decision 27, piece D9). D9 brings them together
 * with the WARP I/O test buffer (GpuTestSupport.h's CIoTestBuffer), which S0b's stub leaves invalid until then
 * (GpuIoTestSupport.cpp), so the buffer cases tell "not on this tree yet" from a refusal they must fail on. D9 merges before
 * H9: from then on this is true, and a refused, unreported or upload-path buffer write fails the cases.
 */
[[nodiscard]] bool DirectStorageTakesBufferDestinations ()
{
	const rhi::gputest::CIoTestBuffer buffer(Unit);
	return buffer.IsValid();
}


// The device's placement faults for one scope (Device.cpp's dev seam), none again when it ends.
class CPlacementFaults
{
public:
	CPlacementFaults (uint32 Binds, bool bProbe, uint32 AfterBind)
	{
		rhi::SetPlacementFaultsForTest(Binds, bProbe, AfterBind);
	}

	~CPlacementFaults () { rhi::SetPlacementFaultsForTest(0u, false, 0u); }

	CPlacementFaults (const CPlacementFaults&) = delete;
	CPlacementFaults& operator= (const CPlacementFaults&) = delete;
};


// The captured warning and error lines.
[[nodiscard]] size_t CountWarningsAndErrors (const test::CLogCapture& Capture)
{
	size_t count = 0u;
	for (const test::CLogCapture::SEntry& entry : Capture.GetEntries())
	{
		count += entry.Level == log::ELevel::Error || entry.Level == log::ELevel::Warning ? 1u : 0u;
	}
	return count;
}

// The captured lines that contain Text.
[[nodiscard]] size_t CountLines (const test::CLogCapture& Capture, const char* Text)
{
	size_t count = 0u;
	for (const test::CLogCapture::SEntry& entry : Capture.GetEntries())
	{
		count += entry.Line.Contains(Text) ? 1u : 0u;
	}
	return count;
}


/**
 * The stale-bytes case on Backend: buffer A (Bytes bytes) placed, filled with 0xCD by the upload path, destroyed and its
 * fence passed; buffer B placed in the same range and written through DirectStorage's split buffer writes (Skip left out:
 * the control), published and read back. Returns B's bytes and what was read, or nullopt (with the reason in OutSkip) when
 * DirectStorage refuses buffer destinations on this tree.
 */
struct SStaleBytes
{
	std::vector<uint8> Expected;
	std::vector<uint8> Read;
	uint64 Split = 0u;
};


std::optional<SStaleBytes> RunStaleBytes (
	rhi::IGpuBackend& Backend,
	uint64 Bytes,
	std::optional<size_t> Skip,
	FString& OutSkip)
{
	CPlacementRig rig(Backend);
	CDirectStorageWriter writer(Backend);
	if (writer.Io == nullptr)
	{
		return std::nullopt;
	}
	// The keeper holds the heap live, so B reuses A's memory: an emptied heap is released, and a new one is another.
	rhi::SGpuBuffer keeper = rig.Buffer(Unit, "PlacementTest keeper");
	rhi::SGpuBuffer a = rig.Buffer(Bytes, "PlacementTest A");
	const rhi::SGpuHeapRange rangeA = a.Placed;
	const std::vector<uint8> stale(static_cast<size_t>(Bytes), Stale);
	Upload(rig, a, stale);
	EXPECT_TRUE(rig.ReadBack(a, Bytes) == stale) << "A holds the stale bytes";
	rig.DestroyAndRetire(a);

	rhi::SGpuBuffer b = rig.Buffer(Bytes, "PlacementTest B");
	EXPECT_EQ(b.Placed.Heap, rangeA.Heap);
	EXPECT_EQ(b.Placed.Offset, rangeA.Offset) << "the allocator's determinism places B in A's range";
	EXPECT_EQ(b.Placed.Bytes, rangeA.Bytes);
	SStaleBytes result;
	result.Expected = SeededBytes(static_cast<size_t>(Bytes), 0xB0B0u);
	result.Split = AlignUp(Bytes / 4u, 256u);
	const std::vector<platform::SIoRead> writes = SplitBufferWrites(Backend, b, result.Expected, result.Split, Skip);
	const CDirectStorageWriter::SResult written = writer.Write(writes);
	EXPECT_TRUE(written.bReported) << "DirectStorage did not report the writes in 30 s";
	if (written.bRefused)
	{
		if (DirectStorageTakesBufferDestinations())
		{
			ADD_FAILURE() << "DirectStorage refused the split buffer writes of " << Bytes << " bytes (at most "
				<< result.Split << " each), although this tree's backend takes buffer destinations";
		}
		else
		{
			OutSkip = "DirectStorage refuses buffer destinations on this tree (they arrive with M9a's piece D9)";
		}
		rig.Device.Destroy(b);
		rig.Device.Destroy(keeper);
		return std::nullopt;
	}
	EXPECT_FALSE(written.bFailed);
	Publish(rig, b, written.Fence, nvrhi::ResourceStates::ShaderResource);
	result.Read = rig.ReadBack(b, Bytes);
	rig.Device.Destroy(b);
	rig.Device.Destroy(keeper);
	return result;
}
}


TEST(GpuPlacementWarpTest, APlacedBufferAndTextureWrittenByTheUploadPathReadBackEqual)
{
	const std::unique_ptr<rhi::IGpuBackend> backend = MakeWarpBackend();
	ASSERT_TRUE(backend);
	CPlacementRig rig(*backend);
	const uint64 bytes = 3u * Unit + 1000u;
	rhi::SGpuBuffer buffer = rig.Buffer(bytes);
	ASSERT_TRUE(buffer.IsValid());
	EXPECT_TRUE(buffer.Placed.IsValid());
	EXPECT_NE(buffer.Srv, rhi::InvalidDescriptorIndex) << "a placed buffer has its views as a committed one";
	const std::vector<uint8> data = SeededBytes(static_cast<size_t>(bytes), 1u);
	Upload(rig, buffer, data);
	EXPECT_TRUE(rig.ReadBack(buffer, bytes) == data);

	rhi::SGpuTexture texture = rig.Texture(64u, 48u, 4u);
	ASSERT_TRUE(texture.IsValid());
	EXPECT_TRUE(texture.Placed.IsValid());
	EXPECT_NE(texture.Srv, rhi::InvalidDescriptorIndex);
	std::vector<std::vector<uint8>> mips;
	std::vector<const void*> mipData;
	for (uint32 mip = 0u; mip < 4u; ++mip)
	{
		mips.push_back(
			SeededBytes(static_cast<size_t>(std::max(64u >> mip, 1u)) * std::max(48u >> mip, 1u) * 4u, 10u + mip));
	}
	for (const std::vector<uint8>& mip : mips)
	{
		mipData.push_back(mip.data());
	}
	(void)rig.Frame([&] (nvrhi::ICommandList& List)
	{
		rig.Device.UploadTexture(&List, texture, mipData.data(), 4u, nvrhi::ResourceStates::ShaderResource);
	});
	for (uint32 mip = 0u; mip < 4u; ++mip)
	{
		EXPECT_TRUE(rig.ReadBack(texture, mip) == mips[mip]) << "mip " << mip;
	}
	rig.Device.Destroy(buffer);
	rig.Device.Destroy(texture);
}

TEST(GpuPlacementWarpTest, APlacedBuffersUsedBytesAreItsSizeRoundedUpToThePlacementAlignment)
{
	const std::unique_ptr<rhi::IGpuBackend> backend = MakeWarpBackend();
	ASSERT_TRUE(backend);
	CPlacementRig rig(*backend);
	// Multiples of 4 (a raw view needs at least one 4-byte element), around the alignment and up to Sponza's raster stream.
	const uint64 sizes[] = { 4u, 16u, Unit - 4u, Unit, Unit + 4u, 1000000u, 13900000u };
	std::vector<rhi::SGpuBuffer> buffers;
	buffers.reserve(std::size(sizes));
	uint64 expected = 0u;
	for (const uint64 size : sizes)
	{
		rhi::SGpuBuffer& buffer = buffers.emplace_back(rig.Buffer(size));
		EXPECT_TRUE(buffer.IsValid());
		EXPECT_EQ(buffer.Size, size) << "the views and copies cover the requested size";
		EXPECT_EQ(buffer.Placed.Bytes, AlignUp(size, Unit)) << size << " bytes";
		expected += AlignUp(size, Unit);
		EXPECT_EQ(rig.Allocator->GetStats().UsedBytes, expected) << size << " bytes";
	}
	EXPECT_EQ(rig.Device.GetHeapAllocatorStats().UsedBytes, expected) << "the device's sum is its one allocator's";
	EXPECT_EQ(rig.Device.GetHeapAllocatorStats().Ranges, static_cast<uint32>(std::size(sizes)));
	for (rhi::SGpuBuffer& buffer : buffers)
	{
		rig.Device.Destroy(buffer);
	}
}

TEST(GpuPlacementWarpTest, ADestroyedBuffersRangeIsNotReusedBeforeItsFenceAndIsAfter)
{
	const std::unique_ptr<rhi::IGpuBackend> backend = MakeWarpBackend();
	ASSERT_TRUE(backend);
	CPlacementRig rig(*backend);
	rhi::SGpuBuffer keep = rig.Buffer(Unit);   // the heap stays live throughout
	rhi::SGpuBuffer a = rig.Buffer(2u * Unit);
	const rhi::SGpuHeapRange rangeA = a.Placed;
	// Destroyed in the frame being recorded: its release fence is that frame's, not reached yet.
	const uint64 frame = rig.NextValue;
	rig.Device.Destroy(a);
	rhi::SGpuBuffer b = rig.Buffer(2u * Unit);
	EXPECT_EQ(b.Placed.Heap, rangeA.Heap);
	EXPECT_NE(b.Placed.Offset, rangeA.Offset) << "a range came back before its release fence";
	EXPECT_EQ(rig.Allocator->GetStats().Ranges, 3u) << "A's range is still out";
	rig.Device.ProcessDeferredReleases(frame - 1u);
	EXPECT_EQ(rig.Allocator->GetStats().Ranges, 3u) << "a completed value below the release fence frees nothing";
	(void)rig.Frame([] (nvrhi::ICommandList&) {});
	EXPECT_EQ(rig.Allocator->GetStats().Ranges, 2u) << "the release fence reached and processed: A's range is back";
	rhi::SGpuBuffer c = rig.Buffer(2u * Unit);
	EXPECT_EQ(c.Placed, rangeA) << "the next buffer of its size takes A's range";
	rig.Device.Destroy(keep);
	rig.Device.Destroy(b);
	rig.Device.Destroy(c);
}

TEST(GpuPlacementWarpTest, TwoResourcesAtAdjacentRangesDoNotOverlap)
{
	const std::unique_ptr<rhi::IGpuBackend> backend = MakeWarpBackend();
	ASSERT_TRUE(backend);
	CPlacementRig rig(*backend);
	const uint64 bytes = Unit + 4000u;
	rhi::SGpuBuffer first = rig.Buffer(bytes, "PlacementTest first");
	rhi::SGpuBuffer second = rig.Buffer(bytes, "PlacementTest second");
	rhi::SGpuTexture third = rig.Texture(128u, 128u, 1u, "PlacementTest third");
	ASSERT_EQ(second.Placed.Heap, first.Placed.Heap);
	EXPECT_EQ(second.Placed.Offset, first.Placed.Offset + first.Placed.Bytes)
		<< "adjacent: the second starts where the first ends";
	ASSERT_EQ(third.Placed.Heap, first.Placed.Heap);
	EXPECT_EQ(third.Placed.Offset, second.Placed.Offset + second.Placed.Bytes)
		<< "the texture right after the second buffer";
	const std::vector<uint8> one = SeededBytes(static_cast<size_t>(bytes), 21u);
	const std::vector<uint8> two = SeededBytes(static_cast<size_t>(bytes), 22u);
	const std::vector<uint8> texels = SeededBytes(128u * 128u * 4u, 23u);
	Upload(rig, first, one);
	Upload(rig, second, two);
	const void* const mip = texels.data();
	(void)rig.Frame([&] (nvrhi::ICommandList& List)
	{
		rig.Device.UploadTexture(&List, third, &mip, 1u, nvrhi::ResourceStates::ShaderResource);
	});
	EXPECT_TRUE(rig.ReadBack(first, bytes) == one) << "the first buffer's bytes were overwritten";
	EXPECT_TRUE(rig.ReadBack(second, bytes) == two) << "the second buffer's bytes were overwritten";
	EXPECT_TRUE(rig.ReadBack(third, 0u) == texels) << "the texture's texels were overwritten";
	rig.Device.Destroy(first);
	rig.Device.Destroy(second);
	rig.Device.Destroy(third);
}

TEST(GpuPlacementWarpTest, PlacedResourcesStartInCommon)
{
	const std::unique_ptr<rhi::IGpuBackend> backend = MakeWarpBackend();
	ASSERT_TRUE(backend);
	CPlacementRig rig(*backend);
	rhi::SGpuBuffer buffer = rig.Buffer(1000u);
	rhi::SGpuTexture texture = rig.Texture(32u, 32u, 6u);
	EXPECT_EQ(buffer.State, nvrhi::ResourceStates::Common);
	EXPECT_EQ(texture.State, nvrhi::ResourceStates::Common);
	EXPECT_EQ(texture.MipLevels, 6u);
	uint64 width = 0u;
	EXPECT_TRUE(rhi::gputest::DescribeNativeBuffer(backend->GetNativeBufferForIo(*buffer.Buffer), width));
	EXPECT_EQ(width, AlignUp(1000u, 16u)) << "placed at the committed allocation's size";
	uint32 w = 0u;
	uint32 h = 0u;
	uint32 mips = 0u;
	EXPECT_TRUE(rhi::gputest::DescribeNativeTexture(backend->GetNativeTextureForIo(*texture.Texture), w, h, mips));
	EXPECT_EQ(mips, 6u);
	rig.Device.Destroy(buffer);
	rig.Device.Destroy(texture);
}

TEST(GpuPlacementWarpTest, AReleasePendingAfterItsCreatorWentFreesItsRangeIntoTheLiveAllocatorAndShutdownFreesTheLast)
{
	const std::unique_ptr<rhi::IGpuBackend> backend = MakeWarpBackend();
	ASSERT_TRUE(backend);
	test::CLogCapture capture;
	{
		CPlacementRig rig(*backend);
		{
			// A pool's device ops in miniature: they create and destroy their textures, and go while the releases are
			// pending (the pools' ops go at the scene's shutdown, before the device's last deferred releases).
			struct SOps
			{
				std::vector<rhi::SGpuTexture> Textures;
			};
			auto ops = std::make_unique<SOps>();
			ops->Textures.push_back(rig.Texture(256u, 256u, 1u));
			ops->Textures.push_back(rig.Texture(16u, 16u, 1u));
			for (rhi::SGpuTexture& texture : ops->Textures)
			{
				rig.Device.Destroy(texture);
			}
			ops.reset();
		}
		EXPECT_EQ(rig.Allocator->GetStats().Ranges, 2u) << "the releases are pending";
		EXPECT_EQ(rig.Allocator->GetStats().Heaps, 1u);
		(void)rig.Frame([] (nvrhi::ICommandList&) {});
		EXPECT_EQ(rig.Allocator->GetStats().Ranges, 0u) << "the pending releases freed their ranges into the allocator";
		EXPECT_EQ(rig.Allocator->GetStats().Heaps, 0u) << "the emptied heap is released with its last free";
		// One more, still pending when the device shuts down: Shutdown's last deferred releases free it before the allocators go.
		rhi::SGpuTexture last = rig.Texture(8u, 8u, 1u);
		rig.Device.Destroy(last);
		EXPECT_EQ(rig.Allocator->GetStats().Ranges, 1u);
		rig.Shutdown();
	}
	for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
	{
		EXPECT_FALSE(entry.Line.Contains("still placed")) << entry.Line.CStr();
	}
}


TEST(
	GpuPlacementWarpTest, APlacedBufferReleasedThroughDeferReleaseStillReturnsItsRangeWithItsFenceAndOneLineSaysDestroy)
{
	const std::unique_ptr<rhi::IGpuBackend> backend = MakeWarpBackend();
	ASSERT_TRUE(backend);
	test::CLogCapture capture;
	CPlacementRig rig(*backend);
	rhi::SGpuBuffer keep = rig.Buffer(Unit);   // the heap stays live throughout
	rhi::SGpuBuffer buffer = rig.Buffer(2u * Unit);
	const rhi::SGpuHeapRange range = buffer.Placed;
	ASSERT_TRUE(range.IsValid());
	// The wrong door: the object alone, as a release of any other nvrhi object. Its view is freed by hand, as Destroy would.
	rig.Device.DeferRelease(buffer.Buffer.Get());
	rig.Device.DeferFreeDescriptor(buffer.Srv);
	buffer = {};
	EXPECT_EQ(CountLines(capture, "released through DeferRelease"), 1u) << "one line names the wrong door";
	EXPECT_EQ(rig.Allocator->GetStats().Ranges, 2u) << "a range came back before its release fence";
	(void)rig.Frame([] (nvrhi::ICommandList&) {});
	EXPECT_EQ(rig.Allocator->GetStats().Ranges, 1u) << "the range was lost: it did not return with its fence";
	rhi::SGpuBuffer again = rig.Buffer(2u * Unit);
	EXPECT_EQ(again.Placed, range) << "the next buffer of its size takes the returned range";
	rig.Device.Destroy(again);
	rig.Device.Destroy(keep);
	EXPECT_EQ(CountLines(capture, "released through DeferRelease"), 1u) << "Destroy says nothing";
}

TEST(GpuPlacementWarpTest, ACreationThatThrowsAfterItsBindReturnsItsRangeAtOnce)
{
	const std::unique_ptr<rhi::IGpuBackend> backend = MakeWarpBackend();
	ASSERT_TRUE(backend);
	CPlacementRig rig(*backend);
	rhi::SGpuBuffer keep = rig.Buffer(Unit);   // the heap stays live throughout
	{
		const CPlacementFaults faults(0u, false, 1u);
		EXPECT_ANY_THROW((void)rig.Buffer(2u * Unit, "PlacementTest thrown buffer"));
	}
	// No fence: the range came back as the creation threw (nothing used the buffer).
	EXPECT_EQ(rig.Allocator->GetStats().Ranges, 1u) << "a buffer creation that threw kept its range";
	{
		const CPlacementFaults faults(0u, false, 1u);
		EXPECT_ANY_THROW((void)rig.Texture(64u, 64u, 1u, "PlacementTest thrown texture"));
	}
	EXPECT_EQ(rig.Allocator->GetStats().Ranges, 1u) << "a texture creation that threw kept its range";
	rhi::SGpuBuffer next = rig.Buffer(2u * Unit);
	EXPECT_EQ(next.Placed.Heap, keep.Placed.Heap);
	EXPECT_EQ(next.Placed.Offset, keep.Placed.Offset + keep.Placed.Bytes)
		<< "the next buffer takes the range the thrown ones had";
	rig.Device.Destroy(next);
	rig.Device.Destroy(keep);
}

TEST(GpuPlacementWarpTest, ABindThatFailsOnADeviceThatPlacesFailsThatResourceAlone)
{
	const std::unique_ptr<rhi::IGpuBackend> backend = MakeWarpBackend();
	ASSERT_TRUE(backend);
	test::CLogCapture capture;
	CPlacementRig rig(*backend);
	{
		// The device's first bind fails, the probe binds: the device places, so only that resource fails.
		const CPlacementFaults faults(1u, false, 0u);
		EXPECT_ANY_THROW((void)rig.Buffer(1000u, "PlacementTest first"));
	}
	EXPECT_EQ(CountLines(capture, "placement is refused"), 0u) << "one failed bind refused the device";
	EXPECT_EQ(rig.Allocator->GetStats().Ranges, 0u) << "the failed bind's range came back";
	rhi::SGpuBuffer buffer = rig.Buffer(1000u);
	rhi::SGpuTexture texture = rig.Texture(32u, 32u, 1u);
	EXPECT_TRUE(buffer.Placed.IsValid()) << "the next buffer is placed";
	EXPECT_TRUE(texture.Placed.IsValid()) << "the next texture is placed";
	{
		// A bind that fails once placement has bound on the device: that resource alone, without a probe.
		const CPlacementFaults faults(1u, true, 0u);
		EXPECT_ANY_THROW((void)rig.Buffer(1000u, "PlacementTest later"));
	}
	rhi::SGpuBuffer after = rig.Buffer(1000u);
	EXPECT_TRUE(after.Placed.IsValid());
	EXPECT_EQ(CountLines(capture, "placement is refused"), 0u);
	rig.Device.Destroy(buffer);
	rig.Device.Destroy(texture);
	rig.Device.Destroy(after);
}

TEST(GpuPlacementWarpTest, ADeviceThatCannotBindAProbeEitherRefusesPlacementInOneLineAndCommitsWhatIsAskedToBePlaced)
{
	const std::unique_ptr<rhi::IGpuBackend> backend = MakeWarpBackend();
	ASSERT_TRUE(backend);
	test::CLogCapture capture;
	CPlacementRig rig(*backend);
	rhi::SGpuBuffer buffer;
	rhi::SGpuTexture texture;
	{
		// Every bind fails, the probe's too: what a resource heap tier 1 device does with nvrhi's heaps.
		const CPlacementFaults faults(~0u, true, 0u);
		buffer = rig.Buffer(3u * Unit + 1000u, "PlacementTest refused buffer");
		texture = rig.Texture(64u, 48u, 4u, "PlacementTest refused texture");
	}
	ASSERT_TRUE(buffer.IsValid()) << "the device that refused placement made the buffer committed";
	ASSERT_TRUE(texture.IsValid()) << "and the texture";
	EXPECT_FALSE(buffer.Placed.IsValid());
	EXPECT_FALSE(texture.Placed.IsValid());
	EXPECT_EQ(CountLines(capture, "placement is refused"), 1u) << "one line, at the refusal";
	EXPECT_EQ(CountWarningsAndErrors(capture), 1u) << "and no other";
	rhi::SGpuBuffer later = rig.Buffer(1000u);
	EXPECT_FALSE(later.Placed.IsValid()) << "refused for good, without another try";
	EXPECT_EQ(CountWarningsAndErrors(capture), 1u);
	const rhi::SGpuHeapAllocatorStats stats = rig.Allocator->GetStats();
	EXPECT_EQ(stats.Ranges, 0u);
	EXPECT_EQ(stats.Heaps, 0u) << "the heap the first try made went with its range";
	// Committed, they work as before placement.
	EXPECT_EQ(buffer.State, nvrhi::ResourceStates::Common);
	EXPECT_EQ(texture.State, nvrhi::ResourceStates::Common);
	const std::vector<uint8> data = SeededBytes(static_cast<size_t>(3u * Unit + 1000u), 31u);
	Upload(rig, buffer, data);
	EXPECT_TRUE(rig.ReadBack(buffer, data.size()) == data);
	const std::vector<uint8> texels = SeededBytes(64u * 48u * 4u, 32u);
	const void* const mip = texels.data();
	(void)rig.Frame([&] (nvrhi::ICommandList& List)
	{
		rig.Device.UploadTexture(&List, texture, &mip, 1u, nvrhi::ResourceStates::ShaderResource);
	});
	EXPECT_TRUE(rig.ReadBack(texture, 0u) == texels);
	rig.Device.Destroy(buffer);
	rig.Device.Destroy(texture);
	rig.Device.Destroy(later);
}


// ---- The stale-bytes case (port R15) and its control ----

TEST(GpuPlacementWarpTest, AStaleRangeReusedByABufferWrittenThroughSplitDirectStorageWritesReadsBackOnlyItsBytes)
{
	const std::unique_ptr<rhi::IGpuBackend> backend = MakeWarpBackend();
	ASSERT_TRUE(backend);
	FString skip;
	const std::optional<SStaleBytes> result = RunStaleBytes(*backend, 3u * Unit + 1000u, std::nullopt, skip);
	if (!result)
	{
		ASSERT_FALSE(skip.IsEmpty()) << "the case could not run";
		ASSERT_FALSE(DirectStorageTakesBufferDestinations()) << "a skip on a tree that takes buffer destinations";
		GTEST_SKIP() << skip.CStr();
	}
	ASSERT_EQ(result->Read.size(), result->Expected.size());
	size_t stale = 0u;
	for (const uint8 byte : result->Read)
	{
		stale += byte == Stale ? 1u : 0u;
	}
	EXPECT_EQ(stale, 0u) << "bytes of the destroyed buffer showed through";
	EXPECT_TRUE(result->Read == result->Expected)
		<< "the new buffer does not read back as its bytes over its whole size";
}

TEST(GpuPlacementWarpTest, TheStaleBytesControlWithOneSplitWriteSkippedShowsTheOldBytesInThatRange)
{
	const std::unique_ptr<rhi::IGpuBackend> backend = MakeWarpBackend();
	ASSERT_TRUE(backend);
	FString skip;
	const std::optional<SStaleBytes> result = RunStaleBytes(*backend, 3u * Unit + 1000u, size_t { 1u }, skip);
	if (!result)
	{
		ASSERT_FALSE(skip.IsEmpty()) << "the case could not run";
		ASSERT_FALSE(DirectStorageTakesBufferDestinations()) << "a skip on a tree that takes buffer destinations";
		GTEST_SKIP() << skip.CStr();
	}
	ASSERT_EQ(result->Read.size(), result->Expected.size());
	const size_t begin = static_cast<size_t>(result->Split);
	const size_t end = static_cast<size_t>(std::min<uint64>(2u * result->Split, result->Read.size()));
	for (size_t i = 0u; i < result->Read.size(); ++i)
	{
		const bool bSkipped = i >= begin && i < end;
		if (bSkipped ? result->Read[i] != Stale : result->Read[i] != result->Expected[i])
		{
			ADD_FAILURE() << "byte " << i
				<< (bSkipped ? " of the skipped write is not the old buffer's" : " of a written range is wrong");
			break;
		}
	}
}


// ---- The reuse case under the D3D12 debug layer (a child process; GpuPlacementGpuTest runs it on the hardware adapter) ----


namespace
{
constexpr FStringLiteral ReuseChildMode = "gpu-placement-reuse";

void WriteOutput (const FString& Text)
{
	std::fwrite(Text.GetData(), 1u, Text.Len(), stdout);
	std::fflush(stdout);
}

/**
 * The aliasing control (decision 28's aliasing question), on the reuse case's device once the case is done: two buffers and
 * two textures, each pair bound to one range at once (one range of Rig's allocator, both objects bound at its offset), each
 * pair written one after the other through the upload path in one command list with no aliasing barrier between them, which
 * D3D12 asks for there (the second becomes the range's active resource while the first's copy may still run in the same
 * ExecuteCommandLists). Returns the messages the debug layer raised for it, which the case's line counts apart: an
 * observation printed, not a check. A layer that reports none here cannot tell the reuse case's "no message" from a missing
 * barrier, and the case's answer then rests on the D3D12 rules the pools follow: a range is placed again only after the
 * release fence of its previous resource was reached on the CPU, so the two are never used in one ExecuteCommandLists, and
 * the new resource is written whole before anything reads it (port R15), with no render-target or depth texture among the
 * asset resources (none needs a Clear, Copy or DiscardResource to initialise it).
 */
std::vector<FString> RunAliasingControl (CPlacementRig& Rig)
{
	rhi::IGpuBackend& backend = Rig.Backend;
	{
		CPlacementRig& rig = Rig;
		nvrhi::IDevice& device = *backend.GetDevice();
		// Wrapped in the engine's structs for CBarrierBatch, never recorded as placed: they go as nvrhi objects.
		const auto bindPair = [&] (auto First, auto Second, const nvrhi::MemoryRequirements& Requirements, auto Bind)
		{
			const rhi::CGpuHeapAllocator::SPlacement placement = rig.Allocator->Allocate(Requirements);
			const bool bBound = placement.Heap != nullptr && Bind(First, placement) && Bind(Second, placement);
			return std::pair(bBound, placement.Range);
		};
		nvrhi::BufferDesc bufferDesc = AssetBufferDesc(Unit, "Aliasing control buffer");
		bufferDesc.isVirtual = true;
		rhi::SGpuBuffer firstBuffer;
		rhi::SGpuBuffer secondBuffer;
		firstBuffer.Buffer = device.createBuffer(bufferDesc);
		secondBuffer.Buffer = device.createBuffer(bufferDesc);
		const auto [bBuffers, bufferRange] = bindPair(
			firstBuffer.Buffer.Get(), secondBuffer.Buffer.Get(), device.getBufferMemoryRequirements(firstBuffer.Buffer),
			[&] (nvrhi::IBuffer* Buffer, const rhi::CGpuHeapAllocator::SPlacement& At)
		{
			return device.bindBufferMemory(Buffer, At.Heap, At.Offset);
		});
		nvrhi::TextureDesc textureDesc = AssetTextureDesc(64u, 64u, 1u, "Aliasing control texture");
		textureDesc.isVirtual = true;
		rhi::SGpuTexture firstTexture;
		rhi::SGpuTexture secondTexture;
		firstTexture.Texture = device.createTexture(textureDesc);
		secondTexture.Texture = device.createTexture(textureDesc);
		const auto [bTextures, textureRange] = bindPair(
			firstTexture.Texture.Get(), secondTexture.Texture.Get(),
			device.getTextureMemoryRequirements(firstTexture.Texture),
			[&] (nvrhi::ITexture* Texture, const rhi::CGpuHeapAllocator::SPlacement& At)
		{
			return device.bindTextureMemory(Texture, At.Heap, At.Offset);
		});
		if (bBuffers && bTextures)
		{
			for (rhi::SGpuTexture* texture : { &firstTexture, &secondTexture })
			{
				texture->Width = 64u;
				texture->Height = 64u;
				texture->MipLevels = 1u;
				texture->DepthOrArraySize = 1u;
				texture->Format = nvrhi::Format::RGBA8_UNORM;
			}
			for (rhi::SGpuBuffer* buffer : { &firstBuffer, &secondBuffer })
			{
				buffer->Size = Unit;
			}
			const std::vector<uint8> one = SeededBytes(static_cast<size_t>(Unit), 41u);
			const std::vector<uint8> two = SeededBytes(static_cast<size_t>(Unit), 42u);
			const void* const texelsOne = one.data();
			const void* const texelsTwo = two.data();
			(void)rig.Frame([&] (nvrhi::ICommandList& List)
			{
				rig.Device.UploadBuffer(
					&List, firstBuffer, one.data(), Unit, 0u, nvrhi::ResourceStates::ShaderResource);
				rig.Device.UploadBuffer(
					&List, secondBuffer, two.data(), Unit, 0u, nvrhi::ResourceStates::ShaderResource);
				rig.Device.UploadTexture(&List, firstTexture, &texelsOne, 1u, nvrhi::ResourceStates::ShaderResource);
				rig.Device.UploadTexture(&List, secondTexture, &texelsTwo, 1u, nvrhi::ResourceStates::ShaderResource);
			});
		}
		// The frame's fence was waited for: nothing uses them any more.
		firstBuffer = {};
		secondBuffer = {};
		firstTexture = {};
		secondTexture = {};
		if (bufferRange.IsValid())
		{
			rig.Allocator->Free(bufferRange);
		}
		if (textureRange.IsValid())
		{
			rig.Allocator->Free(textureRange);
		}
		if (!bBuffers || !bTextures)
		{
			WriteOutput(FString("error=the aliasing control could not bind its pairs\n"));
		}
	}
	return rhi::gputest::TakePlacementTestBackendMessages(backend);
}

/**
 * The reuse case on Backend: a placed texture and a placed buffer, each written through DirectStorage (the buffer through
 * the upload path only on a tree whose DirectStorage backend refuses buffer destinations), published (the frame's wait on
 * the batch's fence and the transition from Common) and released; after the release fence, another of each placed in the
 * same range, written, published and read back through a copy; then the aliasing control on the same device. Prints one
 * "reuse ..." line of what it saw, then the case's debug-layer messages, one "message: ..." line each, then the control's,
 * one "aliasing control message: ..." line each.
 */
bool RunReuseCase (rhi::IGpuBackend& Backend)
{
	bool bOk = true;
	FString adapter(Backend.GetAdapterName());
	for (char& c : adapter)
	{
		c = c == ' ' ? '_' : c;
	}
	FString line = FString::Format("reuse adapter={}", adapter);
	std::vector<FString> messages;
	std::vector<FString> controlMessages;
	{
		CPlacementRig rig(Backend);
		CDirectStorageWriter writer(Backend);
		if (writer.Io == nullptr)
		{
			WriteOutput(FString("error=no DirectStorage backend\n"));
			return false;
		}

		// The pools' layout: textures and buffers in allocators of their own; a keeper in each holds its heap live, so the
		// second resource reuses the first one's memory (an emptied heap is released, and a new one is other memory).
		rig.TextureAllocator = &rig.Device.CreateHeapAllocator("PlacementTest textures");
		rhi::SGpuTexture textureKeeper = rig.Texture(16u, 16u, 1u, "Reuse texture keeper");
		rhi::SGpuBuffer bufferKeeper = rig.Buffer(Unit, "Reuse buffer keeper");

		// Textures: A written with the stale byte, released; B in A's range, written, read back.
		constexpr uint32 Side = 256u;
		rhi::SGpuTexture textureA = rig.Texture(Side, Side, 1u, "Reuse texture A");
		const rhi::SGpuHeapRange textureRange = textureA.Placed;
		std::vector<uint8> source;
		const std::vector<uint8> staleTexels(Side * Side * 4u, Stale);
		const platform::SIoRead writeA = MipWrite(Backend, textureA, 0u, staleTexels, source);
		const CDirectStorageWriter::SResult writtenA = writer.Write(std::span<const platform::SIoRead>(&writeA, 1u));
		bOk = bOk && writtenA.bReported && !writtenA.bFailed;
		Publish(rig, textureA, writtenA.Fence, nvrhi::ResourceStates::ShaderResource);
		rig.DestroyAndRetire(textureA);
		rhi::SGpuTexture textureB = rig.Texture(Side, Side, 1u, "Reuse texture B");
		const bool bTextureSame = textureB.Placed == textureRange;
		const std::vector<uint8> texels = SeededBytes(Side * Side * 4u, 77u);
		const platform::SIoRead writeB = MipWrite(Backend, textureB, 0u, texels, source);
		const CDirectStorageWriter::SResult writtenB = writer.Write(std::span<const platform::SIoRead>(&writeB, 1u));
		bOk = bOk && writtenB.bReported && !writtenB.bFailed;
		Publish(rig, textureB, writtenB.Fence, nvrhi::ResourceStates::ShaderResource);
		const bool bTextureEqual = rig.ReadBack(textureB, 0u) == texels;
		rig.Device.Destroy(textureB);
		line += FString::Format(
			" texture_range={} texture={}", bTextureSame ? "same" : "other", bTextureEqual ? "equal" : "differ");
		bOk = bOk && bTextureSame && bTextureEqual;

		// Buffers: the same, through split DirectStorage writes, or the upload path where they are refused.
		const uint64 bytes = 3u * Unit + 1000u;
		const uint64 split = AlignUp(bytes / 4u, 256u);
		rhi::SGpuBuffer bufferA = rig.Buffer(bytes, "Reuse buffer A");
		const rhi::SGpuHeapRange bufferRange = bufferA.Placed;
		const std::vector<uint8> staleBytes(static_cast<size_t>(bytes), Stale);
		const std::vector<platform::SIoRead> writesA = SplitBufferWrites(Backend, bufferA, staleBytes, split);
		const CDirectStorageWriter::SResult bufferWrittenA = writer.Write(writesA);
		const bool bDirectStorage = bufferWrittenA.bReported && !bufferWrittenA.bRefused;
		if (bDirectStorage)
		{
			bOk = bOk && !bufferWrittenA.bFailed;
			Publish(rig, bufferA, bufferWrittenA.Fence, nvrhi::ResourceStates::ShaderResource);
		}
		else
		{
			Upload(rig, bufferA, staleBytes);
		}
		rig.DestroyAndRetire(bufferA);
		rhi::SGpuBuffer bufferB = rig.Buffer(bytes, "Reuse buffer B");
		const bool bBufferSame = bufferB.Placed == bufferRange;
		const std::vector<uint8> data = SeededBytes(static_cast<size_t>(bytes), 78u);
		if (bDirectStorage)
		{
			const std::vector<platform::SIoRead> writesB = SplitBufferWrites(Backend, bufferB, data, split);
			const CDirectStorageWriter::SResult bufferWrittenB = writer.Write(writesB);
			bOk = bOk && bufferWrittenB.bReported && !bufferWrittenB.bFailed;
			Publish(rig, bufferB, bufferWrittenB.Fence, nvrhi::ResourceStates::ShaderResource);
		}
		else
		{
			Upload(rig, bufferB, data);
		}
		const bool bBufferEqual = rig.ReadBack(bufferB, bytes) == data;
		rig.Device.Destroy(bufferB);
		rig.Device.Destroy(bufferKeeper);
		rig.Device.Destroy(textureKeeper);
		line += FString::Format(
			" buffer_writes={} buffer_range={} buffer={}", bDirectStorage ? "directstorage" : "upload",
			bBufferSame ? "same" : "other", bBufferEqual ? "equal" : "differ");
		bOk = bOk && bBufferSame && bBufferEqual;
		// The case's messages, then the control's on the same device (a backend's shader-visible heap takes one CDevice's
		// table: a second rig cannot start at heap index 0); what the rig's shutdown raises counts as the case's.
		(void)rig.Frame([] (nvrhi::ICommandList&) {});
		messages = rhi::gputest::TakePlacementTestBackendMessages(Backend);
		controlMessages = RunAliasingControl(rig);
		rig.Shutdown();
	}
	for (FString& message : rhi::gputest::TakePlacementTestBackendMessages(Backend))
	{
		messages.push_back(std::move(message));
	}
	line += FString::Format(" aliasing_control_messages={} messages={}\n", controlMessages.size(), messages.size());
	for (const FString& message : messages)
	{
		line += FString::Format("message: {}\n", message);
	}
	for (const FString& message : controlMessages)
	{
		line += FString::Format("aliasing control message: {}\n", message);
	}
	WriteOutput(line);
	return bOk;
}

// The child: Arguments[0] is "warp" or "hardware"; the debug layer and GPU-based validation on before any device is made.
int RunReuseChild (std::span<const FString> Arguments)
{
	if (Arguments.size() != 1u || (Arguments[0] != "warp" && Arguments[0] != "hardware"))
	{
		return 2;
	}
	FString error;
	std::unique_ptr<rhi::IGpuBackend> backend =
		rhi::gputest::CreatePlacementTestBackend(Arguments[0] == "hardware", true, true, &error);
	if (backend == nullptr)
	{
		WriteOutput(FString::Format("error={}\n", error));
		return 1;
	}
	const bool bOk = RunReuseCase(*backend);
	backend.reset();
	return bOk ? 0 : 1;
}

const bool bReuseChildRegistered = test::RegisterChildMode(ReuseChildMode, &RunReuseChild);
}


namespace frt::test
{
// Runs the reuse case's child on Adapter ("warp", "hardware") and checks its line: both ranges reused, both read back equal,
// no debug-layer message. GpuPlacementGpuTest calls it for the hardware adapter.
void ExpectPlacementReuseWithoutDebugLayerMessages (FStringView Adapter)
{
	const FString arguments[] = { FString(ChildModeSwitch) + ReuseChildMode, FString(Adapter) };
	const SProcessResult child = RunProcess(platform::GetExecutablePath(), arguments, {}, std::chrono::seconds(180));
	FString line;
	for (const FStringView text : child.Output.View().Lines())
	{
		if (text.TrimEnd().StartsWith("reuse "))
		{
			line = FString(text.TrimEnd());
		}
	}
	std::printf("[          ] %s\n", line.CStr());
	ASSERT_EQ(child.ExitCode, 0) << "-1 is the timeout\n" << child.Output.CStr() << child.Errors.CStr();
	ASSERT_FALSE(line.IsEmpty()) << child.Output.CStr();
	EXPECT_TRUE(line.Contains(" texture_range=same texture=equal ")) << line.CStr();
	EXPECT_TRUE(line.Contains(" buffer_range=same buffer=equal ")) << line.CStr();
	if (DirectStorageTakesBufferDestinations())
	{
		// The buffer half of the question is decided only by DirectStorage writes into the reused range.
		EXPECT_TRUE(line.Contains(" buffer_writes=directstorage "))
			<< "this tree's DirectStorage takes buffer destinations, so "
				"the case writes its buffers through it: "
			<< line.CStr();
	}
	EXPECT_TRUE(line.Contains(" aliasing_control_messages=")) << line.CStr();
	// The control's count says something only when its pairs were bound and written.
	EXPECT_FALSE(child.Output.Contains("error=the aliasing control")) << child.Output.CStr();
	EXPECT_TRUE(line.EndsWith(" messages=0")) << "the debug layer reported:\n" << child.Output.CStr();
}
}


TEST(GpuPlacementWarpTest, OnWarpWithTheDebugLayerAndGpuBasedValidationTheReuseCaseRaisesNoMessage)
{
	test::ExpectPlacementReuseWithoutDebugLayerMessages("warp");
}

#endif
