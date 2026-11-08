#pragma once

// Shared includes and small helpers for the D3D12 backend layer.
//
// Everything under Graphics/Render/RHI is a thin, explicit wrapper over D3D12: it owns
// lifetimes (ComPtr + fence-keyed deferred release), bindless descriptor slots and
// resource-state bookkeeping, and nothing else. Passes still talk D3D12 directly.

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

// Sentinel for "no bindless descriptor". Shaders test against the same value.
inline constexpr uint32 InvalidDescriptorIndex = 0xFFFFFFFFu;

// Frames the CPU may record ahead of the GPU. Every per-frame ring is sized by this.
inline constexpr uint32 MaxFramesInFlight = 2u;

// The one place debug names become UTF-16 (ID3D12Object::SetName).
inline void SetDebugName (ID3D12Object* Object, FStringView Name)
{
	if (Object && !Name.IsEmpty())
	{
		Object->SetName(ToWide(Name).CStr());
	}
}

constexpr uint64 AlignUp (uint64 Value, uint64 Alignment)
{
	return (Value + Alignment - 1u) & ~(Alignment - 1u);
}

constexpr uint32 DivideRoundUp (uint32 Value, uint32 Divisor)
{
	return (Value + Divisor - 1u) / Divisor;
}
}
