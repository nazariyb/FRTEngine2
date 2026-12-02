#include "Graphics/Render/RHI/GpuTestSupport.h"

#if FRT_WITH_DEV_TOOLS

#include <exception>
#include <vector>

#include "Graphics/Render/RHI/D3D12/D3D12Backend.h"


// GPU test support's WARP half (RHI/GpuTestSupport.h; AssetManager-Design §7.13; M8 decision 24; piece S0b): the D3D12
// behind the neutral declarations. Dev only; RHI/D3D12/ is not compiled in *-Headless.
namespace frt::graphics::rhi::gputest
{
namespace
{
// The process's WARP device, made once and never released: it lives until the process ends, and no release runs while
// a DLL is being unloaded.
struct SWarpDevice
{
	ID3D12Device* Device = nullptr;
	FString Error;
};

const SWarpDevice& GetWarp ()
{
	static const SWarpDevice warp = []
	{
		SWarpDevice made;
		ComPtr<IDXGIFactory4> factory;
		HRESULT hr = CreateDXGIFactory2(0u, IID_PPV_ARGS(&factory));
		if (FAILED(hr))
		{
			made.Error = FString::Format("CreateDXGIFactory2 failed (0x{:08x})", static_cast<uint32>(hr));
			return made;
		}
		ComPtr<IDXGIAdapter> adapter;
		hr = factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter));
		if (FAILED(hr))
		{
			made.Error = FString::Format("the WARP adapter is not available (0x{:08x})", static_cast<uint32>(hr));
			return made;
		}
		hr = D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&made.Device));
		if (FAILED(hr))
		{
			made.Device = nullptr;
			made.Error = FString::Format("D3D12CreateDevice on WARP failed (0x{:08x})", static_cast<uint32>(hr));
		}
		return made;
	}();
	return warp;
}
}


void* GetWarpDevice (FString* OutError)
{
	const SWarpDevice& warp = GetWarp();
	if (warp.Device == nullptr && OutError != nullptr)
	{
		*OutError = warp.Error;
	}
	return warp.Device;
}

std::optional<uint64> QueryCopyableFootprints (uint32 Width, uint32 Height, uint32 MipCount, uint32 FirstMip, uint32 Count,
	std::span<assets::STextureFootprint> Out)
{
	ID3D12Device* const device = GetWarp().Device;
	if (device == nullptr || Width == 0u || Height == 0u || MipCount == 0u || MipCount > 0xFFFFu || Count == 0u || FirstMip >= MipCount
		|| Count > MipCount - FirstMip || Out.size() < Count)
	{
		return std::nullopt;
	}
	D3D12_RESOURCE_DESC desc = {};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = Width;
	desc.Height = Height;
	desc.DepthOrArraySize = 1u;
	desc.MipLevels = static_cast<UINT16>(MipCount);
	desc.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
	desc.SampleDesc.Count = 1u;
	desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
	std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> layouts(Count);
	std::vector<UINT> rows(Count);
	std::vector<UINT64> rowBytes(Count);
	UINT64 total = 0u;
	device->GetCopyableFootprints(&desc, FirstMip, Count, 0u, layouts.data(), rows.data(), rowBytes.data(), &total);
	if (total == UINT64_MAX)
	{
		return std::nullopt;   // D3D12 rejected the description
	}
	for (uint32 i = 0u; i < Count; ++i)
	{
		assets::STextureFootprint& footprint = Out[i];
		footprint.Offset = layouts[i].Offset;
		footprint.Width = layouts[i].Footprint.Width;
		footprint.Height = layouts[i].Footprint.Height;
		footprint.RowPitch = layouts[i].Footprint.RowPitch;
		footprint.RowCount = rows[i];
		footprint.RowBytes = static_cast<uint32>(rowBytes[i]);
	}
	return total;
}

std::unique_ptr<IGpuBackend> CreateWarpBackend (FString* OutError)
{
	try
	{
		return std::make_unique<CD3D12Backend>(CD3D12Backend::SWarpForTests {});
	}
	catch (const std::exception& Error)
	{
		if (OutError != nullptr)
		{
			*OutError = FString::Format("the WARP backend could not be made: {}", Error.what());
		}
		return nullptr;
	}
}

CTestFence::CTestFence (void* NativeDevice, uint64 InitialValue)
{
	ID3D12Fence* fence = nullptr;
	if (NativeDevice != nullptr
		&& SUCCEEDED(static_cast<ID3D12Device*>(NativeDevice)->CreateFence(InitialValue, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
	{
		Fence = fence;
	}
}

CTestFence::~CTestFence ()
{
	if (Fence != nullptr)
	{
		static_cast<ID3D12Fence*>(Fence)->Release();
	}
}

void CTestFence::Signal (uint64 Value)
{
	if (Fence != nullptr)
	{
		static_cast<ID3D12Fence*>(Fence)->Signal(Value);
	}
}

uint64 CTestFence::GetCompletedValue () const
{
	return Fence != nullptr ? static_cast<ID3D12Fence*>(Fence)->GetCompletedValue() : 0u;
}

bool DescribeNativeTexture (void* NativeResource, uint32& OutWidth, uint32& OutHeight, uint32& OutMipCount)
{
	OutWidth = 0u;
	OutHeight = 0u;
	OutMipCount = 0u;
	if (NativeResource == nullptr)
	{
		return false;
	}
	const D3D12_RESOURCE_DESC desc = static_cast<ID3D12Resource*>(NativeResource)->GetDesc();
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D)
	{
		return false;
	}
	OutWidth = static_cast<uint32>(desc.Width);
	OutHeight = desc.Height;
	OutMipCount = desc.MipLevels;
	return true;
}

bool DescribeNativeBuffer (void* NativeResource, uint64& OutBytes)
{
	OutBytes = 0u;
	if (NativeResource == nullptr)
	{
		return false;
	}
	const D3D12_RESOURCE_DESC desc = static_cast<ID3D12Resource*>(NativeResource)->GetDesc();
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
	{
		return false;
	}
	OutBytes = desc.Width;
	return true;
}
}

#endif
