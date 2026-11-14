// The global binding contract's descriptions, checked without a device (brief 4.7): the six samplers, field by field
// as the static samplers they replace (R1: nvrhi turns each field into the D3D12 descriptor, and exports no way to read
// that back); the global layout's items in order; the three volatile constant buffers; b1's neutral frame constants;
// and the sizes the contract relies on. Every program compiled against Common/Bindings.hlsli binds exactly this.
#include <cstddef>
#include <iterator>

#include <gtest/gtest.h>

#include "TestCommon.h"

#include "Graphics/Render/RHI/GlobalBindings.h"
#include "Graphics/Render/RHI/Pipelines.h"
#include "Shared/DenoiserData.h"
#include "Shared/FrameData.h"
#include "Shared/RasterData.h"

using namespace frt;
using namespace frt::graphics;

using rhi::CGlobalBindings;

// b1 and the largest b2 fit their buffers, and the renderer's 16 root constants are the 64 push-constant bytes.
static_assert(sizeof(gpu::SFrameConstants) <= CGlobalBindings::FrameConstantBytes);
static_assert(sizeof(gpu::SRasterConstants) <= CGlobalBindings::PassConstantBytes);
static_assert(sizeof(gpu::SDenoiserConstants) <= CGlobalBindings::PassConstantBytes);
static_assert(rhi::RootConstantCount * sizeof(uint32) == CGlobalBindings::PushConstantBytes);
// nvrhi aligns a constant buffer to 256 bytes (d3d12-buffer.cpp createBuffer): these need no rounding.
static_assert(CGlobalBindings::FrameConstantBytes % 256u == 0u && CGlobalBindings::PassConstantBytes % 256u == 0u);


namespace
{
struct SExpectedSampler
{
	bool bLinear = true;              // min, mag and mip filters
	nvrhi::SamplerAddressMode Address = nvrhi::SamplerAddressMode::Wrap;
	float MaxAnisotropy = 1.0f;
};

// f179a55's Pipelines.cpp MakeSampler (deleted in W8): s0 MIN_MAG_MIP_LINEAR wrap, s1 linear clamp, s2
// MIN_MAG_MIP_POINT clamp, s3 point wrap, s4 ANISOTROPIC wrap at 16, s5 linear border; MipLODBias 0, ComparisonFunc
// NEVER, TRANSPARENT_BLACK border.
constexpr SExpectedSampler kExpectedSamplers[CGlobalBindings::SamplerCount] = {
	{ true, nvrhi::SamplerAddressMode::Wrap, 1.0f },
	{ true, nvrhi::SamplerAddressMode::Clamp, 1.0f },
	{ false, nvrhi::SamplerAddressMode::Clamp, 1.0f },
	{ false, nvrhi::SamplerAddressMode::Wrap, 1.0f },
	{ true, nvrhi::SamplerAddressMode::Wrap, 16.0f },
	{ true, nvrhi::SamplerAddressMode::Border, 1.0f },
};
}


// nvrhi writes D3D12_FILTER_ANISOTROPIC for a sampler whose anisotropy is above 1, else the basic filter its three
// flags name, with the reduction type's encoding, the address modes, mipBias as MipLODBias, the anisotropy (at least
// 1), NEVER for a standard reduction, the border and MinLOD 0 / MaxLOD FLT_MAX (d3d12-device.cpp:632-667). So these
// fields are the whole descriptor.
TEST(GlobalBindings, EachSamplerDescribesTheStaticSamplerItReplaces)
{
	for (uint32 slot = 0u; slot < CGlobalBindings::SamplerCount; ++slot)
	{
		const nvrhi::SamplerDesc desc = CGlobalBindings::MakeSamplerDesc(slot);
		const SExpectedSampler& expected = kExpectedSamplers[slot];
		if (expected.MaxAnisotropy > 1.0f)
		{
			// Anisotropic: the filter flags are not read. They stay nvrhi's defaults.
			EXPECT_TRUE(desc.minFilter && desc.magFilter && desc.mipFilter) << "s" << slot;
		}
		else
		{
			EXPECT_EQ(desc.minFilter, expected.bLinear) << "s" << slot;
			EXPECT_EQ(desc.magFilter, expected.bLinear) << "s" << slot;
			EXPECT_EQ(desc.mipFilter, expected.bLinear) << "s" << slot;
		}
		EXPECT_EQ(desc.addressU, expected.Address) << "s" << slot;
		EXPECT_EQ(desc.addressV, expected.Address) << "s" << slot;
		EXPECT_EQ(desc.addressW, expected.Address) << "s" << slot;
		EXPECT_EQ(desc.maxAnisotropy, expected.MaxAnisotropy) << "s" << slot;
		EXPECT_EQ(desc.mipBias, 0.0f) << "s" << slot;
		EXPECT_EQ(desc.reductionType, nvrhi::SamplerReductionType::Standard) << "s" << slot;
		// TRANSPARENT_BLACK on all six, not nvrhi's default (1, 1, 1, 1): s5 addresses it, and on the others it keeps
		// the descriptor equal to the static sampler's in every field.
		EXPECT_EQ(desc.borderColor.r, 0.0f) << "s" << slot;
		EXPECT_EQ(desc.borderColor.g, 0.0f) << "s" << slot;
		EXPECT_EQ(desc.borderColor.b, 0.0f) << "s" << slot;
		EXPECT_EQ(desc.borderColor.a, 0.0f) << "s" << slot;
	}
}

// The order nvrhi turns into root parameters: push constants, then the volatile CBVs in the order listed, then the
// sampler table, then the SRV table (d3d12-resource-bindings.cpp:416-599), so b0, b1 and b2 are parameters 0-2 as
// in the engine root signature, s0-s5 are one range and t0 one descriptor. Space 0 and every stage, as
// Common/Bindings.hlsli declares them.
TEST(GlobalBindings, TheGlobalLayoutListsBZeroToTZeroInOrder)
{
	const nvrhi::BindingLayoutDesc desc = CGlobalBindings::MakeGlobalLayoutDesc();
	EXPECT_EQ(desc.visibility, nvrhi::ShaderType::All);
	EXPECT_EQ(desc.registerSpace, 0u);
	EXPECT_FALSE(desc.registerSpaceIsDescriptorSet);

	struct SItem
	{
		nvrhi::ResourceType Type;
		uint32 Slot;
		uint32 Size;   // bytes for push constants, else the array size
	};
	const SItem expected[] = {
		{ nvrhi::ResourceType::PushConstants, 0u, CGlobalBindings::PushConstantBytes },
		{ nvrhi::ResourceType::VolatileConstantBuffer, 1u, 1u },
		{ nvrhi::ResourceType::VolatileConstantBuffer, 2u, 1u },
		{ nvrhi::ResourceType::Sampler, 0u, 1u },
		{ nvrhi::ResourceType::Sampler, 1u, 1u },
		{ nvrhi::ResourceType::Sampler, 2u, 1u },
		{ nvrhi::ResourceType::Sampler, 3u, 1u },
		{ nvrhi::ResourceType::Sampler, 4u, 1u },
		{ nvrhi::ResourceType::Sampler, 5u, 1u },
		{ nvrhi::ResourceType::RayTracingAccelStruct, 0u, 1u },
	};
	ASSERT_EQ(desc.bindings.size(), std::size(expected));
	for (size_t i = 0; i < std::size(expected); ++i)
	{
		EXPECT_EQ(static_cast<nvrhi::ResourceType>(desc.bindings[i].type), expected[i].Type) << "item " << i;
		EXPECT_EQ(desc.bindings[i].slot, expected[i].Slot) << "item " << i;
		EXPECT_EQ(static_cast<uint32>(desc.bindings[i].size), expected[i].Size) << "item " << i;
	}
}

// Objects without slots, made by createBuffer directly: volatile constant buffers with no CPU access, which nvrhi's
// validation requires to be constant buffers with nonzero maxVersions (validation-device.cpp:420-434), sized for the
// largest struct each kind pushes and named as the debug layer and the guard show them.
TEST(GlobalBindings, TheConstantBuffersAreVolatileWithTheirSizesVersionsAndNames)
{
	struct SBuffer
	{
		rhi::EConstantBuffer Which;
		uint64 Bytes;
		uint32 Versions;
		const char* Name;
	};
	const SBuffer expected[] = {
		{ rhi::EConstantBuffer::Frame, 1024u, 64u, "FrameConstants" },
		{ rhi::EConstantBuffer::ComputePass, 4096u, 1024u, "ComputePassConstants" },
		{ rhi::EConstantBuffer::GraphicsPass, 4096u, 1024u, "GraphicsPassConstants" },
	};
	for (const SBuffer& buffer : expected)
	{
		const nvrhi::BufferDesc desc = CGlobalBindings::MakeConstantBufferDesc(buffer.Which);
		EXPECT_EQ(desc.byteSize, buffer.Bytes) << buffer.Name;
		EXPECT_EQ(desc.maxVersions, buffer.Versions) << buffer.Name;
		EXPECT_TRUE(desc.isConstantBuffer) << buffer.Name;
		EXPECT_TRUE(desc.isVolatile) << buffer.Name;
		EXPECT_EQ(desc.cpuAccess, nvrhi::CpuAccessMode::None) << buffer.Name;
		EXPECT_EQ(FStringView(desc.debugName.c_str(), desc.debugName.size()), FStringView(buffer.Name));
		// No other usage: validation refuses a volatile buffer with any (validation-device.cpp:436-450).
		EXPECT_FALSE(desc.canHaveUAVs || desc.isVertexBuffer || desc.isIndexBuffer || desc.isDrawIndirectArgs ||
			desc.isAccelStructBuildInput || desc.isAccelStructStorage || desc.isShaderBindingTable || desc.isVirtual) << buffer.Name;
		EXPECT_FALSE(desc.keepInitialState) << buffer.Name;
	}
}

// b1 after every open() and in PrepareScene: every byte zero but RayCounterBuffer and BlueNoiseTexture, which name no
// slot. All zeros would make RayCounterBuffer name bindless slot 0, the ray counters' UAV (brief 4.7).
TEST(GlobalBindings, TheNeutralFrameConstantsAreZeroButTheTwoInvalidIndices)
{
	const gpu::SFrameConstants frame = CGlobalBindings::MakeNeutralFrameConstants();
	EXPECT_EQ(frame.RayCounterBuffer, FRT_INVALID_INDEX);
	EXPECT_EQ(frame.BlueNoiseTexture, FRT_INVALID_INDEX);
	const size_t invalidIndices[] = {
		offsetof(gpu::SFrameConstants, RayCounterBuffer),
		offsetof(gpu::SFrameConstants, BlueNoiseTexture),
	};
	const uint8* bytes = reinterpret_cast<const uint8*>(&frame);
	for (size_t byte = 0; byte < sizeof(frame); ++byte)
	{
		bool bInvalidIndex = false;
		for (const size_t offset : invalidIndices)
		{
			bInvalidIndex = bInvalidIndex || (byte >= offset && byte < offset + sizeof(uint32));
		}
		if (!bInvalidIndex)
		{
			EXPECT_EQ(static_cast<uint32>(bytes[byte]), 0u) << "byte " << byte;
		}
	}
}
