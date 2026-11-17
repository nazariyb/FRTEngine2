#pragma once

// The shader compiler's D3D12 shim (brief Q21). ShaderCompiler.h includes it for the Windows, D3D12 and WRL headers
// and the ComPtr alias that it and ShaderCompiler.cpp use: both are builder sources (BUILD003), unchanged until the
// Shader.Dxil GUID bump (M12, or the Vulkan backend), and the shim goes with that bump. D3D12Backend.h includes it
// for the backend. The renderer's API-neutral constants and helpers are in RHI/RHIConstants.h.

#include <Windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "Asserts.h"
#include "Containers/WideString.h"
#include "Core.h"
#include "CoreTypes.h"
#include "Exception.h"


namespace frt::graphics::rhi
{
using Microsoft::WRL::ComPtr;
}
