// nvrhi includes <directx/d3d12.h>, the DirectX-Headers repository's layout. The engine vendors the
// D3D12 Agility SDK's headers instead (ThirdParty/D3D12Agility/include, ahead of the Windows SDK in
// every include path), whose d3d12.h is the same header at the same version: forward to it.
#pragma once
#include <d3d12.h>
