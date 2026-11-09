#pragma once

#include <nvrhi/nvrhi.h>

#include "Containers/StringView.h"
#include "Graphics/Render/RHI/RHICommon.h"


namespace frt::graphics::rhi
{
enum class EBufferViewKind : uint8
{
	None,
	Raw,         // ByteAddressBuffer / RWByteAddressBuffer
	Structured,  // StructuredBuffer<T> with Stride
};

// The bindless views CDevice::CreateTexture gives a texture beside what its nvrhi description says: the SRV's
// format (UNKNOWN: the texture's own).
struct STextureViews
{
	nvrhi::Format SrvFormat = nvrhi::Format::UNKNOWN;
};

// The bindless views CDevice::CreateBuffer gives a buffer: one SRV and one UAV slot at most.
struct SBufferViews
{
	EBufferViewKind Srv = EBufferViewKind::None;
	EBufferViewKind Uav = EBufferViewKind::None;
};

// Interim until W11 (brief 4.13), like STextureDesc: the old CDevice::CreateBuffer converts it to an nvrhi
// description (RHI/PortConversions.h).
struct SBufferDesc
{
	uint64 Size = 0u;
	uint32 Stride = 0u;                 // Structured only
	EBufferViewKind SrvKind = EBufferViewKind::None;
	EBufferViewKind UavKind = EBufferViewKind::None;
	D3D12_HEAP_TYPE HeapType = D3D12_HEAP_TYPE_DEFAULT;   // DEFAULT or READBACK
	D3D12_RESOURCE_FLAGS Flags = D3D12_RESOURCE_FLAG_NONE;
	bool bAccelerationStructure = false;   // no views: bound as the root SRV t0
	// Debug name, borrowed until CreateBuffer returns: a computed name lives in a local FString
	// that outlives the call.
	FStringView Name;
};

// An engine buffer: nvrhi's object, the engine's state and its bindless slots.
struct FRT_CORE_API SGpuBuffer
{
	nvrhi::BufferHandle Buffer;
	// Interim until W8 (brief 4.13): the D3D12 resource under Buffer, for what still records D3D12.
	ComPtr<ID3D12Resource> Resource;
	uint64 Size = 0u;                     // the requested size: views and copies cover it; the allocation is AlignUp(Size, 16)
	uint32 Stride = 0u;
	// The engine's state of the whole buffer, kept across command lists and changed only by CBarrierBatch (brief 2.6):
	// one nvrhi value per D3D12 state (port::ToNvrhiStates), from the state nvrhi created the buffer in.
	nvrhi::ResourceStates State = nvrhi::ResourceStates::Common;
	uint32 Srv = InvalidDescriptorIndex;
	uint32 Uav = InvalidDescriptorIndex;
	uint8* Mapped = nullptr;              // CPU-visible buffers: mapped once at creation, never re-mapped

	bool IsValid () const { return Buffer != nullptr; }
	D3D12_GPU_VIRTUAL_ADDRESS GetGpuAddress () const { return Buffer ? Buffer->getGpuVirtualAddress() : 0u; }
};

// Interim until W11 (brief 4.13), like SBufferDesc: the old CDevice::CreateTexture converts it.
struct STextureDesc
{
	uint32 Width = 1u;
	uint32 Height = 1u;
	uint16 DepthOrArraySize = 1u;
	uint16 MipLevels = 1u;
	DXGI_FORMAT Format = DXGI_FORMAT_R8G8B8A8_UNORM;     // resource format (may be TYPELESS); UAVs and RTVs use it
	DXGI_FORMAT SrvFormat = DXGI_FORMAT_UNKNOWN;          // UNKNOWN = Format
	DXGI_FORMAT DsvFormat = DXGI_FORMAT_UNKNOWN;
	D3D12_RESOURCE_DIMENSION Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	D3D12_RESOURCE_STATES InitialState = D3D12_RESOURCE_STATE_COMMON;
	bool bSrv = true;
	bool bUav = false;          // UAV for every mip (Uav = mip 0, MipUavs[i])
	bool bRtv = false;
	bool bDsv = false;
	const D3D12_CLEAR_VALUE* ClearValue = nullptr;
	FStringView Name;                   // borrowed until CreateTexture returns, as SBufferDesc::Name
};

inline constexpr uint32 MaxTextureMips = 16u;

// An engine texture: nvrhi's object, the engine's state and its bindless slots.
struct FRT_CORE_API SGpuTexture
{
	nvrhi::TextureHandle Texture;
	// Interim until W8 (brief 4.13): the D3D12 resource under Texture, for what still records D3D12.
	ComPtr<ID3D12Resource> Resource;
	DXGI_FORMAT Format = DXGI_FORMAT_UNKNOWN;           // the resource's format (TYPELESS for a typeless texture)
	uint32 Width = 0u;
	uint32 Height = 0u;
	uint16 DepthOrArraySize = 1u;
	uint16 MipLevels = 1u;
	// The engine's state of every subresource at once, kept across command lists and changed only by CBarrierBatch
	// (brief 2.6): one nvrhi value per D3D12 state (port::ToNvrhiStates), from the state nvrhi created the texture in.
	nvrhi::ResourceStates State = nvrhi::ResourceStates::Common;
	uint32 Srv = InvalidDescriptorIndex;
	uint32 Uav = InvalidDescriptorIndex;                 // mip 0
	uint32 MipUavs[MaxTextureMips] = {
		InvalidDescriptorIndex, InvalidDescriptorIndex, InvalidDescriptorIndex, InvalidDescriptorIndex,
		InvalidDescriptorIndex, InvalidDescriptorIndex, InvalidDescriptorIndex, InvalidDescriptorIndex,
		InvalidDescriptorIndex, InvalidDescriptorIndex, InvalidDescriptorIndex, InvalidDescriptorIndex,
		InvalidDescriptorIndex, InvalidDescriptorIndex, InvalidDescriptorIndex, InvalidDescriptorIndex };
	uint32 Rtv = InvalidDescriptorIndex;                 // CPU RTV heap index
	uint32 Dsv = InvalidDescriptorIndex;                 // CPU DSV heap index

	bool IsValid () const { return Texture != nullptr; }
};

// Bytes per texel for the uncompressed formats the engine creates. 0 for unknown.
FRT_CORE_API uint32 GetFormatBytesPerPixel (DXGI_FORMAT Format);
FRT_CORE_API uint32 ComputeMipCount (uint32 Width, uint32 Height);
}
