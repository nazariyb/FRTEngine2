// The rules of the engine's resource types that no image or dump gate sees (brief 4.12), checked without a device.
// CDevice::GetCreationState gives a resource nvrhi has just created the engine state it starts in, the one nvrhi value
// of the D3D12 state nvrhi creates it in (brief 2.6): every request's Before starts from it, and a slip changes only
// that Before over the same D3D12 barriers. GetFormatBytesPerPixel keeps the table the engine kept over DXGI's formats,
// row for row, which only the Denoiser panel's memory figure reads. Both types are move-only (brief N9), which the
// static_asserts below check, as no gate would see a copy.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <type_traits>

#include "Graphics/Render/RHI/Device.h"
#include "Graphics/Render/RHI/GpuResources.h"
#include "Profiler/RayCounters.h"

using namespace frt;
using namespace frt::graphics;

using rhi::CDevice;

// Move-only (brief N9): neither type copies, as a copy would split the engine state and free the bindless slots twice;
// both default-construct (the static empties and the "= {}" resets) and move without throwing.
static_assert(!std::is_copy_constructible_v<rhi::SGpuTexture>);
static_assert(!std::is_copy_assignable_v<rhi::SGpuTexture>);
static_assert(std::is_default_constructible_v<rhi::SGpuTexture>);
static_assert(std::is_nothrow_move_constructible_v<rhi::SGpuTexture>);
static_assert(std::is_nothrow_move_assignable_v<rhi::SGpuTexture>);
static_assert(!std::is_copy_constructible_v<rhi::SGpuBuffer>);
static_assert(!std::is_copy_assignable_v<rhi::SGpuBuffer>);
static_assert(std::is_default_constructible_v<rhi::SGpuBuffer>);
static_assert(std::is_nothrow_move_constructible_v<rhi::SGpuBuffer>);
static_assert(std::is_nothrow_move_assignable_v<rhi::SGpuBuffer>);


namespace
{
uint32 Bits (nvrhi::ResourceStates States)
{
	return static_cast<uint32>(States);
}

nvrhi::TextureDesc MakeTextureDesc (nvrhi::ResourceStates InitialState)
{
	nvrhi::TextureDesc desc;
	desc.setWidth(64u)
		.setHeight(64u)
		.setFormat(nvrhi::Format::RGBA16_FLOAT)
		.setInitialState(InitialState)
		.setKeepInitialState(false)
		.setDebugName("GpuResourcesTest");
	return desc;
}

nvrhi::BufferDesc MakeBufferDesc (nvrhi::CpuAccessMode CpuAccess)
{
	nvrhi::BufferDesc desc;
	desc.setByteSize(256u).setCpuAccess(CpuAccess).setKeepInitialState(false).setDebugName("GpuResourcesTest");
	return desc;
}
}


// A texture starts in its initial state, which nvrhi creates it in (d3d12-texture.cpp:344): each state the engine's
// textures ask for stays, bit for bit. A back buffer's Present and a description's default, Unknown, are D3D12's
// COMMON, which the engine names Common.
TEST(GpuResources, GetCreationStateGivesATextureItsInitialStateAndPresentAndUnknownCommon)
{
	struct SState
	{
		nvrhi::ResourceStates Initial;
		nvrhi::ResourceStates Expected;
		uint32 ExpectedBits;
		const char* Name;
	};
	const SState states[] = {
		{ nvrhi::ResourceStates::Present, nvrhi::ResourceStates::Common, 0x1u, "Present" },
		{ nvrhi::ResourceStates::Unknown, nvrhi::ResourceStates::Common, 0x1u, "Unknown" },
		{ nvrhi::ResourceStates::UnorderedAccess, nvrhi::ResourceStates::UnorderedAccess, 0x80u, "UnorderedAccess" },
		{ nvrhi::ResourceStates::RenderTarget, nvrhi::ResourceStates::RenderTarget, 0x100u, "RenderTarget" },
		{ nvrhi::ResourceStates::DepthWrite, nvrhi::ResourceStates::DepthWrite, 0x200u, "DepthWrite" },
		{ nvrhi::ResourceStates::ShaderResource, nvrhi::ResourceStates::ShaderResource, 0x60u, "ShaderResource" },
		{ nvrhi::ResourceStates::Common, nvrhi::ResourceStates::Common, 0x1u, "Common" },
		{
			nvrhi::ResourceStates::PixelShaderResource, nvrhi::ResourceStates::PixelShaderResource, 0x20u,
			"PixelShaderResource"
		},
		{ nvrhi::ResourceStates::CopyDest, nvrhi::ResourceStates::CopyDest, 0x1000u, "CopyDest" },
	};
	for (const SState& state : states)
	{
		const nvrhi::ResourceStates created = CDevice::GetCreationState(MakeTextureDesc(state.Initial));
		EXPECT_EQ(Bits(created), Bits(state.Expected)) << state.Name;
		EXPECT_EQ(Bits(created), state.ExpectedBits) << state.Name;
	}
}

// A buffer starts in the state of its heap, whatever its initial state says (d3d12-buffer.cpp:117-134): the default
// heap's COMMON, the readback heap's COPY_DEST and the upload heap's GENERIC_READ, whose nvrhi bits are VertexBuffer,
// IndexBuffer, IndirectArgument, PixelShaderResource, NonPixelShaderResource and CopySource. So do the ray counters'
// three buffers, one on each heap.
TEST(GpuResources, GetCreationStateGivesABufferTheStateOfItsHeap)
{
	nvrhi::BufferDesc common = MakeBufferDesc(nvrhi::CpuAccessMode::None);
	common.setInitialState(nvrhi::ResourceStates::Common);
	const nvrhi::BufferDesc byDefault = MakeBufferDesc(nvrhi::CpuAccessMode::None);
	nvrhi::BufferDesc shaderResource = MakeBufferDesc(nvrhi::CpuAccessMode::None);
	shaderResource.setInitialState(nvrhi::ResourceStates::ShaderResource);
	EXPECT_EQ(Bits(CDevice::GetCreationState(common)), 0x1u) << "the default heap, Common";
	EXPECT_EQ(Bits(CDevice::GetCreationState(byDefault)), 0x1u) << "the default heap, nvrhi's default initial state";
	EXPECT_EQ(Bits(CDevice::GetCreationState(shaderResource)), 0x1u) << "the default heap, ShaderResource";

	nvrhi::BufferDesc readback = MakeBufferDesc(nvrhi::CpuAccessMode::Read);
	readback.setInitialState(nvrhi::ResourceStates::CopyDest);
	EXPECT_EQ(Bits(CDevice::GetCreationState(readback)), Bits(nvrhi::ResourceStates::CopyDest)) << "the readback heap";
	EXPECT_EQ(Bits(CDevice::GetCreationState(readback)), 0x1000u) << "the readback heap";
	const nvrhi::BufferDesc upload = MakeBufferDesc(nvrhi::CpuAccessMode::Write);
	EXPECT_EQ(Bits(CDevice::GetCreationState(upload)), 0x207Cu) << "the upload heap";

	using profiler::CRayCounters;
	EXPECT_EQ(
		Bits(CDevice::GetCreationState(CRayCounters::MakeCounterBufferDesc())), Bits(nvrhi::ResourceStates::Common))
		<< "RayCounters";
	EXPECT_EQ(Bits(CDevice::GetCreationState(CRayCounters::MakeZeroBufferDesc())), 0x207Cu) << "RayCountersZero";
	EXPECT_EQ(
		Bits(CDevice::GetCreationState(CRayCounters::MakeReadbackBufferDesc())), Bits(nvrhi::ResourceStates::CopyDest))
		<< "RayCountersReadback";
}

// Every row of the table the engine kept over DXGI's formats, each typeless row folded into its nvrhi format, the
// denoiser's targets among them (RG32_UINT, RGBA16_FLOAT, R11G11B10_FLOAT, R16_FLOAT, RGBA32_FLOAT); then formats the
// table never listed, at 0: R8_UINT, the denoiser's young-tile mask, which its memory figure therefore leaves out,
// UNKNOWN, a depth-stencil format and a block-compressed one.
TEST(GpuResources, GetFormatBytesPerPixelKeepsItsTable)
{
	struct SFormat
	{
		nvrhi::Format Format;
		uint32 Bytes;
		const char* Name;
	};
	const SFormat formats[] = {
		{ nvrhi::Format::RGBA32_FLOAT, 16u, "RGBA32_FLOAT" },
		{ nvrhi::Format::RGBA32_UINT, 16u, "RGBA32_UINT" },
		{ nvrhi::Format::RGB32_FLOAT, 12u, "RGB32_FLOAT" },
		{ nvrhi::Format::RGBA16_FLOAT, 8u, "RGBA16_FLOAT" },
		{ nvrhi::Format::RGBA16_UNORM, 8u, "RGBA16_UNORM" },
		{ nvrhi::Format::RG32_FLOAT, 8u, "RG32_FLOAT" },
		{ nvrhi::Format::RG32_UINT, 8u, "RG32_UINT" },
		{ nvrhi::Format::RGBA8_UNORM, 4u, "RGBA8_UNORM" },
		{ nvrhi::Format::SRGBA8_UNORM, 4u, "SRGBA8_UNORM" },
		{ nvrhi::Format::BGRA8_UNORM, 4u, "BGRA8_UNORM" },
		{ nvrhi::Format::SBGRA8_UNORM, 4u, "SBGRA8_UNORM" },
		{ nvrhi::Format::R10G10B10A2_UNORM, 4u, "R10G10B10A2_UNORM" },
		{ nvrhi::Format::R11G11B10_FLOAT, 4u, "R11G11B10_FLOAT" },
		{ nvrhi::Format::RG16_FLOAT, 4u, "RG16_FLOAT" },
		{ nvrhi::Format::RG16_UNORM, 4u, "RG16_UNORM" },
		{ nvrhi::Format::R32_FLOAT, 4u, "R32_FLOAT" },
		{ nvrhi::Format::R32_UINT, 4u, "R32_UINT" },
		{ nvrhi::Format::D32, 4u, "D32" },
		{ nvrhi::Format::RG8_UNORM, 2u, "RG8_UNORM" },
		{ nvrhi::Format::R16_FLOAT, 2u, "R16_FLOAT" },
		{ nvrhi::Format::R16_UNORM, 2u, "R16_UNORM" },
		{ nvrhi::Format::R8_UNORM, 1u, "R8_UNORM" },
		{ nvrhi::Format::R8_UINT, 0u, "R8_UINT" },
		{ nvrhi::Format::UNKNOWN, 0u, "UNKNOWN" },
		{ nvrhi::Format::D24S8, 0u, "D24S8" },
		{ nvrhi::Format::BC7_UNORM, 0u, "BC7_UNORM" },
	};
	for (const SFormat& format : formats)
	{
		EXPECT_EQ(rhi::GetFormatBytesPerPixel(format.Format), format.Bytes) << format.Name;
	}
}
