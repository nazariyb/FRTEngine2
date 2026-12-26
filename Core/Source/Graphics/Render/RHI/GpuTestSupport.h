#pragma once

#include "BuildConfig.h"

/**
 * GPU test support (AssetManager-Design §7.13, §15 I25; M8 decisions 24 and 40; piece S0b, its I/O half D8's; M9a decision
 * 27, pieces S0b and D9): what Core-Test needs to check GPU-facing code without a window or the engine's renderer - a WARP
 * device for the D3D12 copy layout, a backend over WARP, a fence the CPU signals, the description of a native texture or
 * buffer, and (D8's and D9's half) the device, texture, buffer and readbacks the DirectStorage GPU-destination tests write
 * into. Neutral: void* for native objects and FRT types only, so no Core-Test
 * file names a D3D12 type (Tools/Lint/CheckPlatform.py); the D3D12 code lives in RHI/D3D12/GpuTestSupport.cpp (S0b's) and
 * RHI/D3D12/GpuIoTestSupport.cpp (D8's).
 *
 * Dev only and never in Headless: declared under FRT_WITH_DEV_TOOLS && !FRT_HEADLESS (RHI/D3D12/ is not compiled in
 * *-Headless, and Release builds no test support), so every test that uses it is inside the same condition. WARP is the
 * software adapter, not a hardware device: tests over it run in the normal suite without the GPU lock (decision 40);
 * tests on the hardware adapter are named *GpuTest* and skip unless FRT_GPU_TESTS=1.
 */
#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)

#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Types/TextureTypes.h"
#include "Containers/String.h"
#include "Platform/IoBackend.h"


namespace frt::graphics::rhi
{
class IGpuBackend;
}


namespace frt::graphics::rhi::gputest
{
// ---- WARP (S0b) ----

// The process's WARP device (an ID3D12Device*), created on the first call and kept until the process ends; null, with
// the reason in OutError, when the WARP adapter or its device cannot be made. Never the debug layer. Any thread.
[[nodiscard]] FRT_CORE_API void* GetWarpDevice (FString* OutError = nullptr);

/**
 * ID3D12Device::GetCopyableFootprints on GetWarpDevice() for subresources [FirstMip, FirstMip + Count) of a Width x Height
 * R8G8B8A8_TYPELESS texture of MipCount mips, from base offset 0 (decision 24): Out receives Count footprints (offset,
 * width, height, row pitch, row count, a row's tight bytes), and the result is TotalBytes. nullopt when WARP is not
 * available or D3D12 rejects the description. What ComputeTextureFootprints (Assets/Types/TextureTypes.h) must equal.
 */
[[nodiscard]] FRT_CORE_API std::optional<uint64> QueryCopyableFootprints (
	uint32 Width,
	uint32 Height,
	uint32 MipCount,
	uint32 FirstMip,
	uint32 Count,
	std::span<assets::STextureFootprint> Out);

/**
 * A backend over a new WARP device (the D3D12 backend's own code: its direct queue, fence, nvrhi device, QueueWaitExternal
 * and GetNativeTextureForIo), with no window: no swap chain, HasBackBuffers false, and Present is never called. Never the
 * debug layer. Null, with the reason in OutError, when WARP is not available. Release every nvrhi object made on it before
 * it goes, as for the engine's backend.
 */
[[nodiscard]] FRT_CORE_API std::unique_ptr<IGpuBackend> CreateWarpBackend (FString* OutError = nullptr);


/**
 * A fence on a native device (an ID3D12Fence on NativeDevice, an ID3D12Device*), starting at InitialValue, that the test
 * signals from the CPU: what an I/O backend's GPU batch fence is to the queue that waits on it.
 */
class FRT_CORE_API CTestFence
{
public:
	CTestFence (void* NativeDevice, uint64 InitialValue);
	~CTestFence ();
	CTestFence (const CTestFence&) = delete;
	CTestFence& operator= (const CTestFence&) = delete;

	[[nodiscard]] bool IsValid () const noexcept { return Fence != nullptr; }

	// The fence at Value, as an I/O backend reports it (platform::SNativeFence).
	[[nodiscard]] platform::SNativeFence At (uint64 Value) const noexcept
	{
		return platform::SNativeFence { Fence, Value };
	}

	// ID3D12Fence::Signal from the CPU.
	void Signal (uint64 Value);
	[[nodiscard]] uint64 GetCompletedValue () const;

private:
	void* Fence = nullptr;
};


// A native texture's description (an ID3D12Resource*'s GetDesc): false when NativeResource is null or no texture.
[[nodiscard]] FRT_CORE_API bool DescribeNativeTexture (
	void* NativeResource,
	uint32& OutWidth,
	uint32& OutHeight,
	uint32& OutMipCount);
// A native buffer's description (an ID3D12Resource*'s GetDesc, M9a): false when NativeResource is null or no buffer.
// OutBytes is its width: what the device allocated (CDevice rounds a buffer up to 16 bytes).
[[nodiscard]] FRT_CORE_API bool DescribeNativeBuffer (void* NativeResource, uint64& OutBytes);


// ---- The I/O half (D8, RHI/D3D12/GpuIoTestSupport.cpp: stubs until D8's probe) ----

/**
 * The device the DirectStorage GPU-destination tests attach to their I/O backend (IIoBackend::AttachGpuDevice): WARP when
 * DirectStorage 1.3.0 accepts a WARP device for a memory-source GPU-destination queue, else the hardware adapter (D8's
 * probe decides, decision 40). Created on the first call and kept until the process ends; null with OutError when none.
 */
[[nodiscard]] FRT_CORE_API void* GetIoTestDevice (FString* OutError = nullptr);
// Whether GetIoTestDevice is the hardware adapter: its tests are then named *GpuTest* and need FRT_GPU_TESTS=1.
[[nodiscard]] FRT_CORE_API bool IsIoTestDeviceHardware ();


/**
 * A Width x Height RGBA8 texture of MipCount mips on GetIoTestDevice(), in COMMON (DirectStorage's destination rule): a GPU
 * destination (GetNative is what platform::SIoRead::NativeResource takes) whose mips the test reads back.
 */
class FRT_CORE_API CIoTestTexture
{
public:
	CIoTestTexture (uint32 Width, uint32 Height, uint32 MipCount);
	~CIoTestTexture ();
	CIoTestTexture (const CIoTestTexture&) = delete;
	CIoTestTexture& operator= (const CIoTestTexture&) = delete;

	[[nodiscard]] bool IsValid () const noexcept;
	[[nodiscard]] void* GetNative () const noexcept;
	/**
	 * Mip's texels read back as tight rows (width_mip * 4 bytes each, top to bottom), after Fence has been reached (the
	 * write that filled it: its batch's fence; a default fence waits for nothing). False with OutError on a failure.
	 */
	bool ReadBackMip (
		uint32 Mip,
		const platform::SNativeFence& Fence,
		std::vector<uint8>& Out,
		FString* OutError = nullptr);

	struct SImpl;

private:
	std::unique_ptr<SImpl> Impl;
};


/**
 * A Bytes-byte buffer on GetIoTestDevice(), on the default heap in COMMON (DirectStorage's destination rule, M9a decision
 * 27): a GPU buffer destination (GetNative is what platform::SIoRead::NativeResource takes) whose bytes the test reads back.
 * S0b's declaration; D9 implements it (RHI/D3D12/GpuIoTestSupport.cpp).
 */
class FRT_CORE_API CIoTestBuffer
{
public:
	explicit CIoTestBuffer (uint64 Bytes);
	~CIoTestBuffer ();
	CIoTestBuffer (const CIoTestBuffer&) = delete;
	CIoTestBuffer& operator= (const CIoTestBuffer&) = delete;

	[[nodiscard]] bool IsValid () const noexcept;
	[[nodiscard]] void* GetNative () const noexcept;
	[[nodiscard]] uint64 GetSize () const noexcept;
	// Its Bytes bytes read back after Fence has been reached (the write that filled it: its batch's fence; a default fence
	// waits for nothing). False with OutError on a failure.
	bool ReadBack (const platform::SNativeFence& Fence, std::vector<uint8>& Out, FString* OutError = nullptr);

	struct SImpl;

private:
	std::unique_ptr<SImpl> Impl;
};
}

#endif
