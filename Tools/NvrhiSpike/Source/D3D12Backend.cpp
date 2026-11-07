// D3D12: the device is created as the engine creates it (Agility SDK 1.619, the debug layer on
// request) and handed to nvrhi, which wraps it - the engine keeps owning the device and the queue.
// Then the common checks, and interop: a native ID3D12Resource used through nvrhi, and native
// commands recorded into an nvrhi command list on an nvrhi buffer's native resource (what
// DirectStorage writes and ID3D12PipelineLibrary need: native objects underneath nvrhi's).
#include "Spike.h"

#include <windows.h>
#include <wrl/client.h>
#include <d3d12.h>
#include <dxgi1_6.h>

#include <nvrhi/d3d12.h>
#include <nvrhi/validation.h>

#include <cstdio>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace spike
{
namespace
{
constexpr uint32_t kSlotNativeBuffer = 5u;
constexpr uint32_t kInteropCount = 256u;

void CALLBACK OnDebugMessage (D3D12_MESSAGE_CATEGORY, D3D12_MESSAGE_SEVERITY Severity, D3D12_MESSAGE_ID, LPCSTR Description, void*)
{
	switch (Severity)
	{
	case D3D12_MESSAGE_SEVERITY_CORRUPTION:
	case D3D12_MESSAGE_SEVERITY_ERROR:
		GetMessageCallback().message(nvrhi::MessageSeverity::Error, Description);
		break;
	case D3D12_MESSAGE_SEVERITY_WARNING:
		GetMessageCallback().message(nvrhi::MessageSeverity::Warning, Description);
		break;
	default:
		break;
	}
}

// A buffer created with D3D12 directly, then used by nvrhi as a bindless UAV.
void TestNativeResourceInNvrhi (ID3D12Device* NativeDevice, nvrhi::IDevice* Device, STestScene& Scene, CReport& Report)
{
	D3D12_HEAP_PROPERTIES heap = {};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_RESOURCE_DESC desc = {};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = kInteropCount * sizeof(float);
	desc.Height = 1;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	ComPtr<ID3D12Resource> resource;
	if (FAILED(NativeDevice->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&resource))))
	{
		Report.Check(false, "native buffer created");
		return;
	}
	resource->SetName(L"NativeBuffer");

	nvrhi::BufferDesc bufferDesc;
	bufferDesc.byteSize = desc.Width;
	bufferDesc.structStride = sizeof(float);
	bufferDesc.canHaveUAVs = true;
	bufferDesc.debugName = "NativeBuffer";
	// The state the engine created it in, and nvrhi leaves it there after each command list.
	bufferDesc.initialState = nvrhi::ResourceStates::Common;
	bufferDesc.keepInitialState = true;
	nvrhi::BufferHandle buffer = Device->createHandleForNativeBuffer(nvrhi::ObjectTypes::D3D12_Resource, nvrhi::Object(resource.Get()), bufferDesc);
	Report.Check(buffer != nullptr, "createHandleForNativeBuffer wraps an ID3D12Resource the engine created");
	if (buffer)
	{
		RunBindlessDispatch(Device, Scene, buffer, kSlotNativeBuffer, Report, "bindless compute writing into the wrapped native buffer");
	}
}

// Native D3D12 commands inside an nvrhi command list, on the native resources of nvrhi buffers:
// nvrhi sets the states, the native copy runs, nvrhi carries on after clearState().
void TestNativeCommandsInNvrhi (nvrhi::IDevice* Device, STestScene& Scene, CReport& Report)
{
	nvrhi::BufferDesc desc;
	desc.byteSize = kInteropCount * sizeof(float);
	desc.structStride = sizeof(float);
	desc.debugName = "CopyDestination";
	desc.initialState = nvrhi::ResourceStates::CopyDest;
	desc.keepInitialState = true;
	nvrhi::BufferHandle destination = Device->createBuffer(desc);
	if (!destination)
	{
		Report.Check(false, "copy destination created");
		return;
	}

	ID3D12Resource* nativeSource = Scene.Input->getNativeObject(nvrhi::ObjectTypes::D3D12_Resource);
	ID3D12Resource* nativeDestination = destination->getNativeObject(nvrhi::ObjectTypes::D3D12_Resource);
	Report.Check(nativeSource && nativeDestination, "getNativeObject returns the ID3D12Resource under an nvrhi buffer");

	nvrhi::CommandListHandle commandList = Device->createCommandList();
	commandList->open();
	ID3D12GraphicsCommandList* native = commandList->getNativeObject(nvrhi::ObjectTypes::D3D12_GraphicsCommandList);
	Report.Check(native != nullptr, "getNativeObject returns the open ID3D12GraphicsCommandList");
	if (native && nativeSource && nativeDestination)
	{
		commandList->setBufferState(Scene.Input, nvrhi::ResourceStates::CopySource);
		commandList->setBufferState(destination, nvrhi::ResourceStates::CopyDest);
		commandList->commitBarriers();
		native->CopyBufferRegion(nativeDestination, 0, nativeSource, 0, desc.byteSize);
		commandList->clearState();
		// Back to nvrhi: it knows the destination is in CopyDest and moves it on for the readback.
	}
	commandList->close();
	Device->executeCommandList(commandList);
	Device->waitForIdle();

	const std::vector<uint8_t> bytes = ReadBack(Device, destination, desc.byteSize);
	uint32_t wrong = bytes.size() == desc.byteSize ? 0u : kInteropCount;
	for (uint32_t i = 0u; wrong == 0u && i < kInteropCount; ++i)
	{
		float value;
		std::memcpy(&value, bytes.data() + i * sizeof(float), sizeof(float));
		wrong += value != float(i) * 0.25f ? 1u : 0u;
	}
	Report.Check(wrong == 0u, "native CopyBufferRegion recorded into an nvrhi command list: %u of %u elements wrong", wrong, kInteropCount);
}
}

bool RunD3D12 (const std::filesystem::path& ShaderDir, bool bDebugLayer, bool bValidation, bool bEnhancedBarriers, CReport& Report)
{
	if (bDebugLayer)
	{
		ComPtr<ID3D12Debug> debug;
		if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))))
		{
			debug->EnableDebugLayer();
		}
	}

	ComPtr<IDXGIFactory6> factory;
	if (FAILED(CreateDXGIFactory2(bDebugLayer ? DXGI_CREATE_FACTORY_DEBUG : 0u, IID_PPV_ARGS(&factory))))
	{
		return false;
	}
	ComPtr<IDXGIAdapter1> adapter;
	if (FAILED(factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter))))
	{
		return false;
	}
	DXGI_ADAPTER_DESC1 adapterDesc = {};
	adapter->GetDesc1(&adapterDesc);

	ComPtr<ID3D12Device5> device;
	if (FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_1, IID_PPV_ARGS(&device))))
	{
		return false;
	}

	ComPtr<ID3D12InfoQueue1> infoQueue;
	DWORD callbackCookie = 0;
	if (bDebugLayer && SUCCEEDED(device.As(&infoQueue)))
	{
		infoQueue->RegisterMessageCallback(OnDebugMessage, D3D12_MESSAGE_CALLBACK_FLAG_NONE, nullptr, &callbackCookie);
	}

	// The engine's capability test for SER (Core/Source/Graphics/Render/Renderer.cpp).
	D3D12_FEATURE_DATA_SHADER_MODEL shaderModel = { D3D_SHADER_MODEL_6_9 };
	device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &shaderModel, sizeof(shaderModel));
	D3D12_FEATURE_DATA_D3D12_OPTIONS5 options5 = {};
	device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options5, sizeof(options5));
	const bool bSer = shaderModel.HighestShaderModel >= D3D_SHADER_MODEL_6_9 && options5.RaytracingTier >= D3D12_RAYTRACING_TIER_1_2;
	Report.Info("D3D12 on %ls: shader model 6.%d, raytracing tier 0x%x, debug layer %s, nvrhi validation %s, enhanced barriers requested %s",
		adapterDesc.Description, shaderModel.HighestShaderModel & 0xF, options5.RaytracingTier,
		bDebugLayer ? "on" : "off", bValidation ? "on" : "off", bEnhancedBarriers ? "yes" : "no");

	D3D12_COMMAND_QUEUE_DESC queueDesc = {};
	queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
	ComPtr<ID3D12CommandQueue> queue;
	if (FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue))))
	{
		return false;
	}

	nvrhi::d3d12::DeviceDesc deviceDesc;
	deviceDesc.errorCB = &GetMessageCallback();
	deviceDesc.pDevice = device.Get();
	deviceDesc.pGraphicsCommandQueue = queue.Get();
	deviceDesc.enableHeapDirectlyIndexed = true;
	deviceDesc.enableEnhancedBarriers = bEnhancedBarriers;
	nvrhi::DeviceHandle nvrhiDevice = nvrhi::d3d12::createDevice(deviceDesc);
	if (!nvrhiDevice)
	{
		Report.Check(false, "nvrhi::d3d12::createDevice over the engine's device");
		return false;
	}
	if (bValidation)
	{
		nvrhiDevice = nvrhi::validation::createValidationLayer(nvrhiDevice);
	}

	{
		STestOptions options;
		options.Backend = EBackend::D3D12;
		options.Device = nvrhiDevice;
		options.ShaderDir = ShaderDir;
		options.bSerVariant = bSer;
		STestScene scene;
		RunCommonTests(options, Report, scene);
		if (scene.BindlessPipeline && scene.Input)
		{
			TestNativeResourceInNvrhi(device.Get(), nvrhiDevice, scene, Report);
			TestNativeCommandsInNvrhi(nvrhiDevice, scene, Report);
		}
		nvrhiDevice->waitForIdle();
	}
	nvrhiDevice = nullptr;

	if (infoQueue)
	{
		infoQueue->UnregisterMessageCallback(callbackCookie);
	}
	return true;
}
}
