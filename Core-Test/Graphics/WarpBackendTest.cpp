// GPU test support's WARP half and the D3D12 backend's M8 calls (Graphics/Render/RHI/GpuTestSupport.h, GpuBackend.h;
// AssetManager-Design §7.13, §8.5; M8 decisions 6 and 24; piece S0b). Invariants:
// - IGpuBackend::QueueWaitExternal on a fence already signalled lets a list executed after it complete; on a fence not yet
//   signalled it holds the direct queue - the list and the queue's later signal - until the CPU signals the fence, so the
//   wait really is the queue's;
// - IGpuBackend::GetNativeTextureForIo answers the native resource of an nvrhi texture made on the backend's device, with
//   that texture's size and mips; GetNativeBufferForIo (M9a decision 27, piece S0b) answers a buffer's, with its size, and
//   DescribeNativeBuffer tells a buffer from a texture;
// - QueryCopyableFootprints answers D3D12's GetCopyableFootprints on WARP, and equals ComputeTextureFootprints
//   (Assets/Types/TextureTypes.h) for a sample of sizes, tail ranges and bands (the full sweep is K8b's
//   TextureFootprintWarpTest).
// WARP is the software adapter, not a hardware device, so no GPU lock (decision 40): these run in the normal suite. Dev and
// non-Headless builds only (GpuTestSupport is compiled out of Release and *-Headless). Every wait is bounded.
#include <gtest/gtest.h>

#include "TestCommon.h"
#include "BuildConfig.h"

#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)

#include <chrono>
#include <memory>
#include <optional>
#include <thread>
#include <tuple>
#include <vector>

#include <nvrhi/nvrhi.h>

#include "Assets/Types/TextureTypes.h"
#include "Graphics/Render/RHI/GpuBackend.h"
#include "Graphics/Render/RHI/GpuTestSupport.h"

using namespace frt;
using namespace frt::graphics;


namespace
{
// Polls Done every millisecond for at most Seconds; whether it held.
template <typename TDone>
bool PollFor (double Seconds, TDone&& Done)
{
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(Seconds);
	while (!Done())
	{
		if (std::chrono::steady_clock::now() >= deadline)
		{
			return false;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	return true;
}

// An empty list, opened and closed: what the frame list is to the queue.
nvrhi::CommandListHandle MakeClosedList (nvrhi::IDevice& Device)
{
	nvrhi::CommandListHandle list = Device.createCommandList();
	list->open();
	list->close();
	return list;
}
}


TEST(WarpBackendTest, AnExternalWaitOnASignalledFenceLetsTheListExecutedAfterItComplete)
{
	FString error;
	const std::unique_ptr<rhi::IGpuBackend> backend = rhi::gputest::CreateWarpBackend(&error);
	ASSERT_TRUE(backend) << error.CStr();
	EXPECT_FALSE(backend->HasBackBuffers()) << "no window, no swap chain";
	nvrhi::IDevice& device = *backend->GetDevice();
	{
		nvrhi::CommandListHandle list = MakeClosedList(device);
		const rhi::gputest::CTestFence external(backend->GetNativeDeviceForIo(), 5u);
		ASSERT_TRUE(external.IsValid());
		backend->QueueWaitExternal(external.At(5u));
		device.executeCommandList(list);
		backend->Signal(1u);
		EXPECT_TRUE(PollFor(10.0, [&] { return backend->GetCompletedValue() >= 1u; }))
			<< "the list behind the wait completed";
		list = nullptr;
	}
	device.runGarbageCollection();
}

TEST(WarpBackendTest, AnExternalWaitOnAnUnsignalledFenceHoldsTheQueueUntilTheFenceIsSignalled)
{
	FString error;
	const std::unique_ptr<rhi::IGpuBackend> backend = rhi::gputest::CreateWarpBackend(&error);
	ASSERT_TRUE(backend) << error.CStr();
	nvrhi::IDevice& device = *backend->GetDevice();
	{
		nvrhi::CommandListHandle list = MakeClosedList(device);
		rhi::gputest::CTestFence external(backend->GetNativeDeviceForIo(), 0u);
		ASSERT_TRUE(external.IsValid());
		backend->QueueWaitExternal(external.At(1u));
		device.executeCommandList(list);
		backend->Signal(1u);
		std::this_thread::sleep_for(std::chrono::milliseconds(250));
		EXPECT_EQ(backend->GetCompletedValue(), 0u) << "nothing behind the wait ran while the fence was not reached";
		external.Signal(1u);   // always, so the queue never waits past the test
		EXPECT_TRUE(PollFor(10.0, [&] { return backend->GetCompletedValue() >= 1u; }))
			<< "the CPU's signal released the queue";
		list = nullptr;
	}
	device.runGarbageCollection();
}

TEST(WarpBackendTest, TheNativeResourceForIoIsTheTexturesOwn)
{
	FString error;
	const std::unique_ptr<rhi::IGpuBackend> backend = rhi::gputest::CreateWarpBackend(&error);
	ASSERT_TRUE(backend) << error.CStr();
	nvrhi::IDevice& device = *backend->GetDevice();
	{
		nvrhi::TextureDesc desc;
		desc.setWidth(64u)
			.setHeight(32u)
			.setMipLevels(4u)
			.setFormat(nvrhi::Format::RGBA8_UNORM)
			.setIsTypeless(true)
			.setInitialState(nvrhi::ResourceStates::Common)
			.setKeepInitialState(false)
			.setDebugName("WarpBackendTest");
		const nvrhi::TextureHandle texture = device.createTexture(desc);
		ASSERT_TRUE(texture);
		void* const native = backend->GetNativeTextureForIo(*texture);
		ASSERT_NE(native, nullptr);
		uint32 width = 0u;
		uint32 height = 0u;
		uint32 mips = 0u;
		ASSERT_TRUE(rhi::gputest::DescribeNativeTexture(native, width, height, mips));
		EXPECT_EQ(width, 64u);
		EXPECT_EQ(height, 32u);
		EXPECT_EQ(mips, 4u);
		EXPECT_EQ(backend->GetNativeTextureForIo(*texture), native) << "the same resource each time";
	}
	device.runGarbageCollection();
	uint32 width = 0u;
	uint32 height = 0u;
	uint32 mips = 0u;
	EXPECT_FALSE(rhi::gputest::DescribeNativeTexture(nullptr, width, height, mips));
}

TEST(WarpBackendTest, TheNativeResourceForIoIsTheBuffersOwn)
{
	FString error;
	const std::unique_ptr<rhi::IGpuBackend> backend = rhi::gputest::CreateWarpBackend(&error);
	ASSERT_TRUE(backend) << error.CStr();
	nvrhi::IDevice& device = *backend->GetDevice();
	{
		nvrhi::BufferDesc desc;
		desc.setByteSize(65536u + 48u)
			.setCanHaveRawViews(true)
			.setInitialState(nvrhi::ResourceStates::Common)
			.setKeepInitialState(false)
			.setDebugName("WarpBackendTest");
		const nvrhi::BufferHandle buffer = device.createBuffer(desc);
		ASSERT_TRUE(buffer);
		void* const native = backend->GetNativeBufferForIo(*buffer);
		ASSERT_NE(native, nullptr);
		uint64 bytes = 0u;
		ASSERT_TRUE(rhi::gputest::DescribeNativeBuffer(native, bytes));
		EXPECT_EQ(bytes, 65536u + 48u);
		EXPECT_EQ(backend->GetNativeBufferForIo(*buffer), native) << "the same resource each time";
		uint32 width = 0u;
		uint32 height = 0u;
		uint32 mips = 0u;
		EXPECT_FALSE(rhi::gputest::DescribeNativeTexture(native, width, height, mips)) << "a buffer is no texture";

		nvrhi::TextureDesc textureDesc;
		textureDesc.setWidth(16u)
			.setHeight(16u)
			.setFormat(nvrhi::Format::RGBA8_UNORM)
			.setInitialState(nvrhi::ResourceStates::Common)
			.setKeepInitialState(false)
			.setDebugName("WarpBackendTest");
		const nvrhi::TextureHandle texture = device.createTexture(textureDesc);
		ASSERT_TRUE(texture);
		EXPECT_NE(backend->GetNativeTextureForIo(*texture), native);
		EXPECT_FALSE(rhi::gputest::DescribeNativeBuffer(backend->GetNativeTextureForIo(*texture), bytes))
			<< "a texture is no buffer";
	}
	device.runGarbageCollection();
	uint64 bytes = 7u;
	EXPECT_FALSE(rhi::gputest::DescribeNativeBuffer(nullptr, bytes));
	EXPECT_EQ(bytes, 0u);
}

TEST(WarpFootprintTest, WarpsCopyableFootprintsEqualTheComputedOnesForASample)
{
	FString error;
	ASSERT_NE(rhi::gputest::GetWarpDevice(&error), nullptr) << error.CStr();
	const std::pair<uint32, uint32> sizes[] = {
		{ 1u, 1u },
		{ 3u, 5u },
		{ 256u, 256u },
		{ 300u, 200u },
		{ 128u, 127u },
		{ 4096u, 1u },
		{ 2049u, 2048u }
	};
	for (const auto& [width, height] : sizes)
	{
		SCOPED_TRACE(FString::Format("{}x{}", width, height).CStr());
		assets::STexturePlan plan;
		ASSERT_TRUE(assets::PlanTextureChunks(width, height, assets::ComputeTextureMipCount(width, height), plan));
		// The whole chain, then each chunk's own range: a mip, the tail, a band (a one-mip texture of its rows).
		std::vector<std::tuple<uint32, uint32, uint32, uint32, uint32>> ranges;   // width, height, mips, first, count
		ranges.emplace_back(width, height, plan.MipCount, 0u, plan.MipCount);
		for (const assets::STextureChunk& chunk : plan.Chunks)
		{
			if (chunk.Kind == assets::ETextureChunkKind::Band)
			{
				ranges.emplace_back(plan.Mips[chunk.Mip].Width, chunk.RowCount, 1u, 0u, 1u);
			}
			else
			{
				ranges.emplace_back(width, height, plan.MipCount, chunk.Mip, chunk.MipCount);
			}
		}
		for (const auto& [w, h, mipCount, first, count] : ranges)
		{
			std::vector<assets::STextureFootprint> warp(count);
			const std::optional<uint64> warpTotal =
				rhi::gputest::QueryCopyableFootprints(w, h, mipCount, first, count, warp);
			ASSERT_TRUE(warpTotal.has_value());
			std::vector<assets::STextureFootprint> computed(count);
			const uint64 total = assets::ComputeTextureFootprints(w, h, first, count, computed);
			EXPECT_EQ(total, *warpTotal) << w << "x" << h << " mips " << first << "+" << count;
			EXPECT_EQ(computed, warp) << w << "x" << h << " mips " << first << "+" << count;
		}
	}
	std::vector<assets::STextureFootprint> out(1u);
	EXPECT_FALSE(rhi::gputest::QueryCopyableFootprints(4u, 4u, 3u, 3u, 1u, out).has_value())
		<< "a range past the chain";
}

#endif
