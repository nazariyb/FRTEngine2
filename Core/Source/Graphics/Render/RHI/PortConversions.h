#pragma once

#include <type_traits>

#include <nvrhi/nvrhi.h>

#include "Graphics/Render/RHI/GpuResources.h"


/**
 * Interim conversions of the nvrhi port (brief 4.13: removed in W11 with STextureDesc and SBufferDesc, when every
 * caller describes its resources in nvrhi's terms). The old CDevice::Create* overloads convert today's engine
 * descriptions here and forward to the new ones; CDevice writes its RTVs and DSVs natively from nvrhi's formats until
 * W8. Every conversion is exact for what the engine creates and asserts on anything else.
 */
namespace frt::graphics::rhi::port
{
// The DXGI format of a texture as an nvrhi format (map 6.1's table): typeless formats come back as nvrhi's typed
// format with bOutTypeless set (R8G8B8A8_TYPELESS: RGBA8_UNORM; R32_TYPELESS: D32, the depth targets' format).
nvrhi::Format ToNvrhiFormat (DXGI_FORMAT Format, bool& bOutTypeless);
// The format of a view: a typed DXGI format, sRGB included.
nvrhi::Format ToNvrhiViewFormat (DXGI_FORMAT Format);

namespace detail
{
struct SStateBit
{
	uint32 D3d12;
	uint32 Nvrhi;
};

// Each D3D12 state bit and the nvrhi state nvrhi converts back to exactly that bit (d3d12-constants.cpp:243-276).
inline constexpr SStateBit kD3d12StateBits[] = {
	{ D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, static_cast<uint32>(nvrhi::ResourceStates::VertexBuffer) },
	{ D3D12_RESOURCE_STATE_INDEX_BUFFER, static_cast<uint32>(nvrhi::ResourceStates::IndexBuffer) },
	{ D3D12_RESOURCE_STATE_RENDER_TARGET, static_cast<uint32>(nvrhi::ResourceStates::RenderTarget) },
	{ D3D12_RESOURCE_STATE_UNORDERED_ACCESS, static_cast<uint32>(nvrhi::ResourceStates::UnorderedAccess) },
	{ D3D12_RESOURCE_STATE_DEPTH_WRITE, static_cast<uint32>(nvrhi::ResourceStates::DepthWrite) },
	{ D3D12_RESOURCE_STATE_DEPTH_READ, static_cast<uint32>(nvrhi::ResourceStates::DepthRead) },
	{ D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, static_cast<uint32>(nvrhi::ResourceStates::NonPixelShaderResource) },
	{ D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, static_cast<uint32>(nvrhi::ResourceStates::PixelShaderResource) },
	{ D3D12_RESOURCE_STATE_STREAM_OUT, static_cast<uint32>(nvrhi::ResourceStates::StreamOut) },
	{ D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, static_cast<uint32>(nvrhi::ResourceStates::IndirectArgument) },
	{ D3D12_RESOURCE_STATE_COPY_DEST, static_cast<uint32>(nvrhi::ResourceStates::CopyDest) },
	{ D3D12_RESOURCE_STATE_COPY_SOURCE, static_cast<uint32>(nvrhi::ResourceStates::CopySource) },
	{ D3D12_RESOURCE_STATE_RESOLVE_DEST, static_cast<uint32>(nvrhi::ResourceStates::ResolveDest) },
	{ D3D12_RESOURCE_STATE_RESOLVE_SOURCE, static_cast<uint32>(nvrhi::ResourceStates::ResolveSource) },
	{ D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, static_cast<uint32>(nvrhi::ResourceStates::AccelStructRead) },
	{ D3D12_RESOURCE_STATE_SHADING_RATE_SOURCE, static_cast<uint32>(nvrhi::ResourceStates::ShadingRateSurface) },
};

// nvrhi's convertResourceStates, mapping for mapping (d3d12-constants.cpp:243-276): each nvrhi state bit and the
// D3D12 states it becomes. Several nvrhi bits share a D3D12 bit; D3D12's PRESENT is COMMON, 0. A copy by hand, since
// nvrhi keeps that function internal (d3d12-backend.h): until W11 deletes this table, compare it with
// convertResourceStates whenever nvrhi is updated. The replay's commit converts with nvrhi's function, the native
// path and the capture call sites with this table, and the emitted-barrier gate sees a difference only in the states
// its frames hold.
inline constexpr SStateBit kNvrhiStateBits[] = {
	{ D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, static_cast<uint32>(nvrhi::ResourceStates::ConstantBuffer) },
	{ D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, static_cast<uint32>(nvrhi::ResourceStates::VertexBuffer) },
	{ D3D12_RESOURCE_STATE_INDEX_BUFFER, static_cast<uint32>(nvrhi::ResourceStates::IndexBuffer) },
	{ D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, static_cast<uint32>(nvrhi::ResourceStates::IndirectArgument) },
	{ D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, static_cast<uint32>(nvrhi::ResourceStates::PixelShaderResource) },
	{ D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, static_cast<uint32>(nvrhi::ResourceStates::NonPixelShaderResource) },
	{ D3D12_RESOURCE_STATE_UNORDERED_ACCESS, static_cast<uint32>(nvrhi::ResourceStates::UnorderedAccess) },
	{ D3D12_RESOURCE_STATE_RENDER_TARGET, static_cast<uint32>(nvrhi::ResourceStates::RenderTarget) },
	{ D3D12_RESOURCE_STATE_DEPTH_WRITE, static_cast<uint32>(nvrhi::ResourceStates::DepthWrite) },
	{ D3D12_RESOURCE_STATE_DEPTH_READ, static_cast<uint32>(nvrhi::ResourceStates::DepthRead) },
	{ D3D12_RESOURCE_STATE_STREAM_OUT, static_cast<uint32>(nvrhi::ResourceStates::StreamOut) },
	{ D3D12_RESOURCE_STATE_COPY_DEST, static_cast<uint32>(nvrhi::ResourceStates::CopyDest) },
	{ D3D12_RESOURCE_STATE_COPY_SOURCE, static_cast<uint32>(nvrhi::ResourceStates::CopySource) },
	{ D3D12_RESOURCE_STATE_RESOLVE_DEST, static_cast<uint32>(nvrhi::ResourceStates::ResolveDest) },
	{ D3D12_RESOURCE_STATE_RESOLVE_SOURCE, static_cast<uint32>(nvrhi::ResourceStates::ResolveSource) },
	{ D3D12_RESOURCE_STATE_PRESENT, static_cast<uint32>(nvrhi::ResourceStates::Present) },
	{ D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, static_cast<uint32>(nvrhi::ResourceStates::AccelStructRead) },
	{ D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, static_cast<uint32>(nvrhi::ResourceStates::AccelStructWrite) },
	{ D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, static_cast<uint32>(nvrhi::ResourceStates::AccelStructBuildInput) },
	{ D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, static_cast<uint32>(nvrhi::ResourceStates::AccelStructBuildBlas) },
	{ D3D12_RESOURCE_STATE_SHADING_RATE_SOURCE, static_cast<uint32>(nvrhi::ResourceStates::ShadingRateSurface) },
	{ D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, static_cast<uint32>(nvrhi::ResourceStates::OpacityMicromapBuildInput) },
	{ D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, static_cast<uint32>(nvrhi::ResourceStates::OpacityMicromapWrite) },
	{ D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, static_cast<uint32>(nvrhi::ResourceStates::ConvertCoopVecMatrixInput) },
	{ D3D12_RESOURCE_STATE_UNORDERED_ACCESS, static_cast<uint32>(nvrhi::ResourceStates::ConvertCoopVecMatrixOutput) },
};
}

// D3D12 resource states as nvrhi's, bit for bit (brief 4.4): each D3D12 bit becomes the one nvrhi bit that
// ToD3D12States turns back into it, COMMON (and so PRESENT, the same value) becomes Common, and NPSR | PSR becomes
// ShaderResource. ToD3D12States(ToNvrhiStates(x)) == x for every x, so two D3D12 states are equal exactly when their
// nvrhi states are: the engine keeps one nvrhi value per D3D12 state. PortConversions.cpp checks it at compile time
// on every state the engine uses. Asserts on a bit nvrhi cannot express (the video states).
constexpr nvrhi::ResourceStates ToNvrhiStates (D3D12_RESOURCE_STATES States)
{
	if (States == D3D12_RESOURCE_STATE_COMMON)
	{
		return nvrhi::ResourceStates::Common;
	}
	uint32 result = 0u;
	uint32 remaining = static_cast<uint32>(States);
	for (const detail::SStateBit& bit : detail::kD3d12StateBits)
	{
		if ((static_cast<uint32>(States) & bit.D3d12) == bit.D3d12)
		{
			result |= bit.Nvrhi;
			remaining &= ~bit.D3d12;
		}
	}
	if (!std::is_constant_evaluated())
	{
		frt_assert(remaining == 0u)
	}
	return static_cast<nvrhi::ResourceStates>(result);
}

// nvrhi's resource states as D3D12's, as nvrhi itself converts them (d3d12-constants.cpp:243-276).
constexpr D3D12_RESOURCE_STATES ToD3D12States (nvrhi::ResourceStates States)
{
	if (States == nvrhi::ResourceStates::Common)
	{
		return D3D12_RESOURCE_STATE_COMMON;
	}
	uint32 result = 0u;
	for (const detail::SStateBit& bit : detail::kNvrhiStateBits)
	{
		if ((static_cast<uint32>(States) & bit.Nvrhi) != 0u)
		{
			result |= bit.D3d12;
		}
	}
	return static_cast<D3D12_RESOURCE_STATES>(result);
}

// The format of a native RTV or a colour clear value over an nvrhi format (its typed format: R32_FLOAT for D32), and
// of a DSV or a depth clear value.
DXGI_FORMAT ToDxgiViewFormat (nvrhi::Format Format);
DXGI_FORMAT ToDxgiDepthFormat (nvrhi::Format Format);

// Today's engine descriptions in nvrhi's terms, with the views they ask for. A buffer's byteSize is the requested
// size: CDevice::CreateBuffer allocates AlignUp(byteSize, 16) and its views cover byteSize (R12).
nvrhi::TextureDesc ToNvrhiTextureDesc (const STextureDesc& Desc, STextureViews& OutViews);
nvrhi::BufferDesc ToNvrhiBufferDesc (const SBufferDesc& Desc, SBufferViews& OutViews);

// The engine state of a resource nvrhi has just created from this description: the D3D12 state the resource is
// created in, as ToNvrhiStates gives it, so that the engine holds one nvrhi value per D3D12 state. A texture is
// created in its initial state (convertResourceStates(initialState), d3d12-texture.cpp:344); a buffer in the state
// nvrhi forces (d3d12-buffer.cpp:117-134): COMMON, or RAYTRACING_ACCELERATION_STRUCTURE when its initial state
// converts to exactly that, on the default heap, COPY_DEST on the readback heap, GENERIC_READ on the upload heap.
// A buffer cannot take its initial state as it is, and a back buffer's PRESENT is Common here (D3D12's PRESENT is
// COMMON), so this stays until W11 with the rest of this file.
nvrhi::ResourceStates GetCreationState (const nvrhi::TextureDesc& Desc);
nvrhi::ResourceStates GetCreationState (const nvrhi::BufferDesc& Desc);

#if FRT_BUILD_DEBUG
// Debug only, until W11 (brief 4.3): the D3D12_RESOURCE_DESC and heap today's code built for a description
// (CDevice::Create* at 95e7d9a), compared field by field with the resource nvrhi created (the one flag the runtime
// never reports, RAYTRACING_ACCELERATION_STRUCTURE, on the converted description), and for a texture the formats and
// kinds of the views today's code wrote, compared with those CDevice writes from the converted description: the SRV
// and UAVs through nvrhi, in the view format it gives the format CDevice passes, the RTV and DSV natively.
// A difference logs "[rhi] error: ..." and asserts.
void CheckCreatedResource (ID3D12Resource* Resource, const STextureDesc& Desc, const nvrhi::TextureDesc& Converted,
	const STextureViews& Views);
void CheckCreatedResource (ID3D12Resource* Resource, const SBufferDesc& Desc, const nvrhi::BufferDesc& Converted);

// Debug only, until W11 (brief 4.3): a description given to createHandleForNative* describes the resource it wraps,
// since nvrhi keeps it as given and reads nothing back (d3d12-texture.cpp and d3d12-buffer.cpp
// createHandleForNative*): a texture's dimension, width, height, format, mips, array size and sample count are the
// resource's; a buffer is at least byteSize long. The wraps are the back buffers (a typed colour format, whose view
// format is the resource's) and the ray counters' buffer. A difference logs "[rhi] error: ..." and asserts.
void CheckNativeWrap (ID3D12Resource* Resource, const nvrhi::TextureDesc& Desc);
void CheckNativeWrap (ID3D12Resource* Resource, const nvrhi::BufferDesc& Desc);
#endif
}
