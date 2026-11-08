#pragma once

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

// D3D12 resource states as nvrhi's, bit for bit: ToD3D12States gives the same D3D12 states back.
nvrhi::ResourceStates ToNvrhiStates (D3D12_RESOURCE_STATES States);
// nvrhi's resource states as D3D12's, as nvrhi itself converts them (d3d12-constants.cpp:243-276).
D3D12_RESOURCE_STATES ToD3D12States (nvrhi::ResourceStates States);

// The format of a native RTV or a colour clear value over an nvrhi format (its typed format: R32_FLOAT for D32), and
// of a DSV or a depth clear value.
DXGI_FORMAT ToDxgiViewFormat (nvrhi::Format Format);
DXGI_FORMAT ToDxgiDepthFormat (nvrhi::Format Format);

// Today's engine descriptions in nvrhi's terms, with the views they ask for. A buffer's byteSize is the requested
// size: CDevice::CreateBuffer allocates AlignUp(byteSize, 16) and its views cover byteSize (R12).
nvrhi::TextureDesc ToNvrhiTextureDesc (const STextureDesc& Desc, STextureViews& OutViews);
nvrhi::BufferDesc ToNvrhiBufferDesc (const SBufferDesc& Desc, SBufferViews& OutViews);

// The state a D3D12 resource of this nvrhi description is created in: a texture in its initial state; a buffer in
// the state nvrhi forces (d3d12-buffer.cpp:117-134): COMMON, or RAYTRACING_ACCELERATION_STRUCTURE for that initial
// state, on the default heap, COPY_DEST on the readback heap, GENERIC_READ on the upload heap.
D3D12_RESOURCE_STATES GetCreationState (const nvrhi::TextureDesc& Desc);
D3D12_RESOURCE_STATES GetCreationState (const nvrhi::BufferDesc& Desc);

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
