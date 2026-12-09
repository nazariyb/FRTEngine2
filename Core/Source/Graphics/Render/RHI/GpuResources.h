#pragma once

#include <nvrhi/nvrhi.h>

#include "Graphics/Render/RHI/GpuHeapAllocator.h"
#include "Graphics/Render/RHI/RHIConstants.h"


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

// An engine buffer: nvrhi's object, the engine's state and its bindless slots. Move-only (brief N9): CDevice::Destroy
// frees the slots once, and a copy would split the state. A move copies the slots, Mapped and Placed and leaves them in
// the source, so a named buffer moved from is reset at once (= {}), or destroying it would free its slots twice.
struct FRT_CORE_API SGpuBuffer
{
	SGpuBuffer () = default;
	SGpuBuffer (const SGpuBuffer&) = delete;
	SGpuBuffer& operator= (const SGpuBuffer&) = delete;
	SGpuBuffer (SGpuBuffer&&) noexcept = default;
	SGpuBuffer& operator= (SGpuBuffer&&) noexcept = default;

	nvrhi::BufferHandle Buffer;
	uint64 Size = 0u;                     // the requested size: views and copies cover it; the allocation is AlignUp(Size, 16)
	uint32 Stride = 0u;
	// The engine's state of the whole buffer, kept across command lists and changed only by CBarrierBatch (brief 2.6):
	// one nvrhi value per D3D12 state, from the state nvrhi created the buffer in (CDevice::GetCreationState).
	nvrhi::ResourceStates State = nvrhi::ResourceStates::Common;
	uint32 Srv = InvalidDescriptorIndex;
	uint32 Uav = InvalidDescriptorIndex;
	uint8* Mapped = nullptr;              // CPU-visible buffers: mapped once at creation, never re-mapped
	// Its range in a placement heap when CDevice::CreateBuffer placed it (SGpuPlacement, asset-manager M9a decision 28);
	// invalid for a committed buffer. CDevice::Destroy retires it with the buffer.
	SGpuHeapRange Placed;

	bool IsValid () const { return Buffer != nullptr; }
	uint64 GetGpuAddress () const { return Buffer ? Buffer->getGpuVirtualAddress() : 0u; }
};

inline constexpr uint32 MaxTextureMips = 16u;

// An engine texture: nvrhi's object, the engine's state and its bindless slots. A render target has no view here: its
// framebuffers make their own. Move-only, as SGpuBuffer is, and a texture moved from keeps its slots the same way.
struct FRT_CORE_API SGpuTexture
{
	SGpuTexture () = default;
	SGpuTexture (const SGpuTexture&) = delete;
	SGpuTexture& operator= (const SGpuTexture&) = delete;
	SGpuTexture (SGpuTexture&&) noexcept = default;
	SGpuTexture& operator= (SGpuTexture&&) noexcept = default;

	nvrhi::TextureHandle Texture;
	// The texture's format, its nvrhi description's (format), which CDevice::CreateTexture and the back buffers' wrap
	// copy from it; a typeless texture says so in its description (isTypeless), where its readers look.
	nvrhi::Format Format = nvrhi::Format::UNKNOWN;
	uint32 Width = 0u;
	uint32 Height = 0u;
	uint16 DepthOrArraySize = 1u;
	uint16 MipLevels = 1u;
	// The engine's state of every subresource at once, kept across command lists and changed only by CBarrierBatch
	// (brief 2.6): one nvrhi value per D3D12 state, from the state nvrhi created the texture in
	// (CDevice::GetCreationState).
	nvrhi::ResourceStates State = nvrhi::ResourceStates::Common;
	uint32 Srv = InvalidDescriptorIndex;
	uint32 Uav = InvalidDescriptorIndex;                 // mip 0
	uint32 MipUavs[MaxTextureMips] = {
		InvalidDescriptorIndex, InvalidDescriptorIndex, InvalidDescriptorIndex, InvalidDescriptorIndex,
		InvalidDescriptorIndex, InvalidDescriptorIndex, InvalidDescriptorIndex, InvalidDescriptorIndex,
		InvalidDescriptorIndex, InvalidDescriptorIndex, InvalidDescriptorIndex, InvalidDescriptorIndex,
		InvalidDescriptorIndex, InvalidDescriptorIndex, InvalidDescriptorIndex, InvalidDescriptorIndex };
	// Its range in a placement heap when CDevice::CreateTexture placed it (SGpuPlacement, asset-manager M9a decision 28);
	// invalid for a committed texture. CDevice::Destroy retires it with the texture.
	SGpuHeapRange Placed;

	bool IsValid () const { return Texture != nullptr; }
};

// Bytes per texel for the uncompressed formats the engine creates; 0 for any other, R8_UINT included, which the
// table has never listed (so the Denoiser panel's memory figure leaves its young-tile mask out).
FRT_CORE_API uint32 GetFormatBytesPerPixel (nvrhi::Format Format);
FRT_CORE_API uint32 ComputeMipCount (uint32 Width, uint32 Height);
}
