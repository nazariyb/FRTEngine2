// D3D12: the device is created as the engine creates it (Agility SDK 1.619, the debug layer on
// request) and handed to nvrhi, which wraps it - the engine keeps owning the device and the queue.
// Then the common checks, and interop: a native ID3D12Resource used through nvrhi, and native
// commands recorded into an nvrhi command list on an nvrhi buffer's native resource (what
// DirectStorage writes and ID3D12PipelineLibrary need: native objects underneath nvrhi's).
#include "Spike.h"
#include "PortChecks.h"

#include <windows.h>
#include <wrl/client.h>
#include <d3d12.h>
#include <dxgi1_6.h>

#include <nvrhi/d3d12.h>
#include <nvrhi/validation.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;


namespace spike
{
namespace
{
constexpr uint32_t kSlotNativeBuffer = 5u;
constexpr uint32_t kInteropCount = 256u;

void CALLBACK OnDebugMessage (
	D3D12_MESSAGE_CATEGORY,
	D3D12_MESSAGE_SEVERITY Severity,
	D3D12_MESSAGE_ID,
	LPCSTR Description,
	void*)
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
		default: break;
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
	if (FAILED(NativeDevice->CreateCommittedResource(
		&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&resource))))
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
	nvrhi::BufferHandle buffer = Device->createHandleForNativeBuffer(
		nvrhi::ObjectTypes::D3D12_Resource, nvrhi::Object(resource.Get()), bufferDesc);
	Report.Check(buffer != nullptr, "createHandleForNativeBuffer wraps an ID3D12Resource the engine created");
	if (buffer)
	{
		RunBindlessDispatch(
			Device, Scene, buffer, kSlotNativeBuffer, Report,
			"bindless compute writing into the wrapped native buffer");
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
	Report.Check(
		wrong == 0u, "native CopyBufferRegion recorded into an nvrhi command list: %u of %u elements wrong", wrong,
		kInteropCount);
}

// ---- Static samplers against heap samplers ------------------------------------------------------

constexpr uint32_t kSlotSamplerTextures = 8u;   // 8, 9, 10
constexpr uint32_t kSlotSamplerStatic = 11u;
constexpr uint32_t kSlotSamplerHeap = 12u;
constexpr uint32_t kSlotSamplerControl = 13u;
constexpr uint32_t kSamplerTextureSize = 256u;
constexpr uint32_t kSamplerMips = 9u;
constexpr uint32_t kSamplerThreads = 32768u;
constexpr uint32_t kSamplerViews = 3u;
constexpr uint32_t kSamplerCount = 6u;
constexpr uint32_t kSamplerOps = 3u;
constexpr uint32_t kSamplesPerThread = kSamplerViews * kSamplerCount * kSamplerOps;


struct SSamplerPush
{
	uint32_t Texture0;
	uint32_t Texture1;
	uint32_t Texture2;
	uint32_t OutputSlot;
	uint32_t Count;
	uint32_t Pad[3];
};


static_assert(sizeof(SSamplerPush) == 32u);

// The engine's static samplers, exactly as Core/Source/Graphics/Render/RHI/Pipelines.cpp MakeSampler made them for its
// root signatures, until W7 (compute) and W8 (graphics), at 54b58e5.
D3D12_STATIC_SAMPLER_DESC MakeStaticSampler (
	UINT Register,
	D3D12_FILTER Filter,
	D3D12_TEXTURE_ADDRESS_MODE Address,
	UINT Anisotropy = 1u)
{
	D3D12_STATIC_SAMPLER_DESC desc = {};
	desc.Filter = Filter;
	desc.AddressU = Address;
	desc.AddressV = Address;
	desc.AddressW = Address;
	desc.MipLODBias = 0.0f;
	desc.MaxAnisotropy = Anisotropy;
	desc.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
	desc.BorderColor = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
	desc.MinLOD = 0.0f;
	desc.MaxLOD = D3D12_FLOAT32_MAX;
	desc.ShaderRegister = Register;
	desc.RegisterSpace = 0u;
	desc.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	return desc;
}

// The engine's compute root signature as Pipelines.cpp CreateGlobalRootSignature built it until W7 (at 54b58e5):
// b0 16 root constants, b1/b2 root CBVs, t0 root SRV, static samplers s0-s5, directly indexed CBV/SRV/UAV heap.
ComPtr<ID3D12RootSignature> CreateEngineRootSignature (ID3D12Device* Device)
{
	D3D12_ROOT_PARAMETER1 params[4] = {};
	params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	params[0].Constants.ShaderRegister = 0u;
	params[0].Constants.Num32BitValues = 16u;
	params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	for (UINT i = 1u; i <= 2u; ++i)
	{
		params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
		params[i].Descriptor.ShaderRegister = i;
		params[i].Descriptor.Flags = D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE;
		params[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	}
	params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
	params[3].Descriptor.ShaderRegister = 0u;
	params[3].Descriptor.Flags = D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE;
	params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

	const D3D12_STATIC_SAMPLER_DESC samplers[] = {
		MakeStaticSampler(0, D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_TEXTURE_ADDRESS_MODE_WRAP),
		MakeStaticSampler(1, D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_TEXTURE_ADDRESS_MODE_CLAMP),
		MakeStaticSampler(2, D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_CLAMP),
		MakeStaticSampler(3, D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_WRAP),
		MakeStaticSampler(4, D3D12_FILTER_ANISOTROPIC, D3D12_TEXTURE_ADDRESS_MODE_WRAP, 16u),
		MakeStaticSampler(5, D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_TEXTURE_ADDRESS_MODE_BORDER),
	};

	D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc = {};
	desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
	desc.Desc_1_1.NumParameters = 4u;
	desc.Desc_1_1.pParameters = params;
	desc.Desc_1_1.NumStaticSamplers = 6u;
	desc.Desc_1_1.pStaticSamplers = samplers;
	desc.Desc_1_1.Flags = D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;
	ComPtr<ID3DBlob> blob;
	ComPtr<ID3DBlob> error;
	ComPtr<ID3D12RootSignature> rootSignature;
	if (FAILED(D3D12SerializeVersionedRootSignature(&desc, &blob, &error))
		|| FAILED(Device->CreateRootSignature(
			0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&rootSignature))))
	{
		return nullptr;
	}
	return rootSignature;
}

// The same six samplers as nvrhi samplers; Border is s5's border colour (the engine's is transparent black).
std::vector<nvrhi::SamplerHandle> CreateHeapSamplers (nvrhi::IDevice* Device, const nvrhi::Color& Border)
{
	using EMode = nvrhi::SamplerAddressMode;
	auto make = [] (bool bLinear, EMode Address, float Anisotropy)
	{
		nvrhi::SamplerDesc desc;
		desc.setAllFilters(bLinear)
			.setAllAddressModes(Address)
			.setMaxAnisotropy(Anisotropy)
			.setBorderColor(nvrhi::Color(0.0f));
		return desc;
	};
	nvrhi::SamplerDesc descs[kSamplerCount] = {
		make(true, EMode::Wrap, 1.0f),
		make(true, EMode::Clamp, 1.0f),
		make(false, EMode::Clamp, 1.0f),
		make(false, EMode::Wrap, 1.0f),
		make(true, EMode::Wrap, 16.0f),
		make(true, EMode::Border, 1.0f),
	};
	descs[5].setBorderColor(Border);
	std::vector<nvrhi::SamplerHandle> samplers;
	for (const nvrhi::SamplerDesc& desc : descs)
	{
		samplers.push_back(Device->createSampler(desc));
	}
	return samplers;
}

uint32_t NextRandom (uint32_t& State)
{
	State ^= State << 13u;
	State ^= State >> 17u;
	State ^= State << 5u;
	return State;
}

// A 256x256 texture with a full mip chain of random texels: bytes for RGBA8, finite positive halves
// (2^-14 to 2^3) for RGBA16F. Uploaded through CommandList.
nvrhi::TextureHandle CreateSampledTexture (
	nvrhi::IDevice* Device,
	nvrhi::ICommandList* CommandList,
	nvrhi::Format Format,
	bool bTypeless,
	uint32_t BytesPerTexel,
	uint32_t Seed,
	const char* Name)
{
	nvrhi::TextureDesc desc;
	desc.setWidth(kSamplerTextureSize)
		.setHeight(kSamplerTextureSize)
		.setMipLevels(kSamplerMips)
		.setFormat(Format)
		.setIsTypeless(bTypeless)
		.setInitialState(nvrhi::ResourceStates::ShaderResource)
		.setKeepInitialState(true)
		.setDebugName(Name);
	nvrhi::TextureHandle texture = Device->createTexture(desc);
	if (!texture)
	{
		return nullptr;
	}
	uint32_t state = Seed;
	for (uint32_t mip = 0u; mip < kSamplerMips; ++mip)
	{
		const uint32_t size = kSamplerTextureSize >> mip;
		std::vector<uint8_t> data(size_t(size) * size * BytesPerTexel);
		if (BytesPerTexel == 4u)
		{
			for (uint8_t& byte : data)
			{
				byte = uint8_t(NextRandom(state) >> 24u);
			}
		}
		else
		{
			for (size_t i = 0u; i + 1u < data.size(); i += 2u)
			{
				const uint32_t random = NextRandom(state);
				const uint16_t half = uint16_t(((1u + (random >> 27u) % 17u) << 10u) | (random & 0x3FFu));
				std::memcpy(data.data() + i, &half, sizeof(half));
			}
		}
		CommandList->writeTexture(texture, 0u, mip, data.data(), size_t(size) * BytesPerTexel);
	}
	return texture;
}

void DescribeSample (uint32_t Index, char* Text, size_t Size)
{
	static const char* const views[kSamplerViews] = { "RGBA8 UNORM", "RGBA8 sRGB", "RGBA16F" };
	static const char* const samplers[kSamplerCount] = {
		"s0 LinearWrap", "s1 LinearClamp", "s2 PointClamp", "s3 PointWrap", "s4 AnisoWrap", "s5 LinearBorder"
	};
	static const char* const ops[kSamplerOps] = { "SampleLevel", "SampleGrad", "Sample" };
	const uint32_t thread = Index / kSamplesPerThread;
	const uint32_t rest = Index % kSamplesPerThread;
	std::snprintf(
		Text, Size, "thread %u, %s, %s, %s", thread, views[rest / (kSamplerCount * kSamplerOps)],
		samplers[(rest / kSamplerOps) % kSamplerCount], ops[rest % kSamplerOps]);
}

// The nvrhi port moves s0-s5 from static samplers into a sampler table (risk R1 of the port's usage
// map): the same samples through both must be bit-identical, or raster captures would change.
void TestSamplersMatchStaticSamplers (
	ID3D12Device* NativeDevice,
	nvrhi::IDevice* Device,
	const std::filesystem::path& ShaderDir,
	STestScene& Scene,
	CReport& Report)
{
	nvrhi::d3d12::IDevice* d3d12Device = Device->getNativeObject(nvrhi::ObjectTypes::Nvrhi_D3D12_Device);
	std::vector<uint8_t> dxil;
	std::string errors;
	if (!d3d12Device
		|| !CompileShader(EBackend::D3D12, ShaderDir, { L"Samplers.hlsl", L"main", L"cs_6_6", {} }, dxil, errors))
	{
		Report.Check(false, "sampler check: compile Samplers.hlsl: %s", errors.c_str());
		return;
	}

	// The textures, uploaded once.
	nvrhi::CommandListHandle upload = Device->createCommandList();
	upload->open();
	nvrhi::TextureHandle rgba8 =
		CreateSampledTexture(Device, upload, nvrhi::Format::RGBA8_UNORM, true, 4u, 0x1234567u, "SamplerRgba8");
	nvrhi::TextureHandle rgba16f =
		CreateSampledTexture(Device, upload, nvrhi::Format::RGBA16_FLOAT, false, 8u, 0x89ABCDEu, "SamplerRgba16f");
	upload->close();
	Device->executeCommandList(upload);
	Device->waitForIdle();
	if (!rgba8 || !rgba16f)
	{
		Report.Check(false, "sampler check: textures created");
		return;
	}
	Device->writeDescriptorTable(
		Scene.Table, nvrhi::BindingSetItem::Texture_SRV(kSlotSamplerTextures + 0u, rgba8, nvrhi::Format::RGBA8_UNORM));
	Device->writeDescriptorTable(
		Scene.Table, nvrhi::BindingSetItem::Texture_SRV(kSlotSamplerTextures + 1u, rgba8, nvrhi::Format::SRGBA8_UNORM));
	Device->writeDescriptorTable(
		Scene.Table,
		nvrhi::BindingSetItem::Texture_SRV(kSlotSamplerTextures + 2u, rgba16f, nvrhi::Format::RGBA16_FLOAT));

	const uint32_t sampleCount = kSamplerThreads * kSamplesPerThread;
	const uint64_t byteSize = uint64_t(sampleCount) * 16u;
	auto makeOutput = [&] (uint32_t Slot, const char* Name)
	{
		nvrhi::BufferDesc desc;
		desc.byteSize = byteSize;
		desc.structStride = 16u;
		desc.canHaveUAVs = true;
		desc.debugName = Name;
		desc.initialState = nvrhi::ResourceStates::UnorderedAccess;
		desc.keepInitialState = true;
		nvrhi::BufferHandle buffer = Device->createBuffer(desc);
		Device->writeDescriptorTable(Scene.Table, nvrhi::BindingSetItem::StructuredBuffer_UAV(Slot, buffer));
		return buffer;
	};
	nvrhi::BufferHandle staticOutput = makeOutput(kSlotSamplerStatic, "SamplerStaticOutput");
	nvrhi::BufferHandle heapOutput = makeOutput(kSlotSamplerHeap, "SamplerHeapOutput");
	nvrhi::BufferHandle controlOutput = makeOutput(kSlotSamplerControl, "SamplerControlOutput");
	const uint32_t base = Scene.Table->getFirstDescriptorIndexInHeap();
	auto makePush = [&] (uint32_t OutputSlot)
	{
		SSamplerPush push = {};
		push.Texture0 = base + kSlotSamplerTextures + 0u;
		push.Texture1 = base + kSlotSamplerTextures + 1u;
		push.Texture2 = base + kSlotSamplerTextures + 2u;
		push.OutputSlot = base + OutputSlot;
		push.Count = kSamplerThreads;
		return push;
	};

	// 1. Static samplers: the engine's root signature and a native PSO, recorded natively into an nvrhi
	// command list against nvrhi's shader-visible heap (the bindless table lives there).
	ComPtr<ID3D12RootSignature> rootSignature = CreateEngineRootSignature(NativeDevice);
	ComPtr<ID3D12PipelineState> pso;
	D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc = {};
	psoDesc.pRootSignature = rootSignature.Get();
	psoDesc.CS = { dxil.data(), dxil.size() };
	if (!rootSignature || FAILED(NativeDevice->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&pso))))
	{
		Report.Check(false, "sampler check: native root signature and PSO created");
		return;
	}
	{
		nvrhi::CommandListHandle commandList = Device->createCommandList();
		commandList->open();
		commandList->setTextureState(rgba8, nvrhi::AllSubresources, nvrhi::ResourceStates::ShaderResource);
		commandList->setTextureState(rgba16f, nvrhi::AllSubresources, nvrhi::ResourceStates::ShaderResource);
		commandList->setBufferState(staticOutput, nvrhi::ResourceStates::UnorderedAccess);
		commandList->commitBarriers();
		ID3D12GraphicsCommandList* native = commandList->getNativeObject(nvrhi::ObjectTypes::D3D12_GraphicsCommandList);
		ID3D12DescriptorHeap* heaps[] = {
			d3d12Device->getDescriptorHeap(nvrhi::d3d12::DescriptorHeapType::ShaderResourceView)->getShaderVisibleHeap()
		};
		const SSamplerPush push = makePush(kSlotSamplerStatic);
		native->SetDescriptorHeaps(1u, heaps);   // before the root signature: it indexes the heap directly
		native->SetComputeRootSignature(rootSignature.Get());
		native->SetComputeRoot32BitConstants(0u, sizeof(push) / 4u, &push, 0u);
		native->SetPipelineState(pso.Get());
		native->Dispatch(kSamplerThreads / 64u, 1u, 1u);
		commandList->clearState();
		commandList->close();
		Device->executeCommandList(commandList);
		Device->waitForIdle();
	}

	// 2. Heap samplers: an nvrhi pipeline whose binding set holds the six samplers at s0-s5. Then the
	// negative control: s5 with an opaque white border, which must change s5's samples and only those.
	nvrhi::ShaderHandle shader = Device->createShader(
		nvrhi::ShaderDesc().setShaderType(nvrhi::ShaderType::Compute).setEntryName("main"), dxil.data(), dxil.size());
	nvrhi::BindingLayoutDesc layoutDesc;
	layoutDesc.setVisibility(nvrhi::ShaderType::All)
		.addItem(nvrhi::BindingLayoutItem::PushConstants(0u, sizeof(SSamplerPush)));
	for (uint32_t i = 0u; i < kSamplerCount; ++i)
	{
		layoutDesc.addItem(nvrhi::BindingLayoutItem::Sampler(i));
	}
	nvrhi::BindingLayoutHandle layout = Device->createBindingLayout(layoutDesc);
	nvrhi::ComputePipelineDesc pipelineDesc;
	pipelineDesc.setComputeShader(shader).addBindingLayout(layout).addBindingLayout(Scene.BindlessLayout);
	nvrhi::ComputePipelineHandle pipeline = Device->createComputePipeline(pipelineDesc);
	if (!shader || !layout || !pipeline)
	{
		Report.Check(false, "sampler check: nvrhi pipeline with a sampler table created");
		return;
	}
	auto runHeap = [&] (const nvrhi::Color& Border, uint32_t OutputSlot)
	{
		const std::vector<nvrhi::SamplerHandle> samplers = CreateHeapSamplers(Device, Border);
		nvrhi::BindingSetDesc setDesc;
		setDesc.addItem(nvrhi::BindingSetItem::PushConstants(0u, sizeof(SSamplerPush)));
		for (uint32_t i = 0u; i < kSamplerCount; ++i)
		{
			setDesc.addItem(nvrhi::BindingSetItem::Sampler(i, samplers[i]));
		}
		nvrhi::BindingSetHandle set = Device->createBindingSet(setDesc, layout);
		nvrhi::CommandListHandle commandList = Device->createCommandList();
		commandList->open();
		nvrhi::ComputeState state;
		state.setPipeline(pipeline).addBindingSet(set).addBindingSet(Scene.Table);
		commandList->setComputeState(state);
		const SSamplerPush push = makePush(OutputSlot);
		commandList->setPushConstants(&push, sizeof(push));
		commandList->dispatch(kSamplerThreads / 64u);
		commandList->close();
		Device->executeCommandList(commandList);
		Device->waitForIdle();
	};
	runHeap(nvrhi::Color(0.0f), kSlotSamplerHeap);
	runHeap(nvrhi::Color(1.0f), kSlotSamplerControl);
	Device->runGarbageCollection();

	const std::vector<uint8_t> staticBytes = ReadBack(Device, staticOutput, byteSize);
	const std::vector<uint8_t> heapBytes = ReadBack(Device, heapOutput, byteSize);
	const std::vector<uint8_t> controlBytes = ReadBack(Device, controlOutput, byteSize);
	if (staticBytes.size() != byteSize || heapBytes.size() != byteSize || controlBytes.size() != byteSize)
	{
		Report.Check(false, "sampler check: outputs read back");
		return;
	}

	uint32_t nonZero = 0u, differ = 0u, firstDiffer = ~0u, controlS5 = 0u, controlOther = 0u;
	uint32_t differPerSampler[kSamplerCount] = {};
	for (uint32_t i = 0u; i < sampleCount; ++i)
	{
		const uint8_t* a = staticBytes.data() + size_t(i) * 16u;
		const uint8_t* b = heapBytes.data() + size_t(i) * 16u;
		const uint8_t* c = controlBytes.data() + size_t(i) * 16u;
		static const uint8_t zero[16] = {};
		nonZero += std::memcmp(a, zero, 16u) != 0 ? 1u : 0u;
		const uint32_t sampler = (i % kSamplesPerThread / kSamplerOps) % kSamplerCount;
		if (std::memcmp(a, b, 16u) != 0)
		{
			++differ;
			++differPerSampler[sampler];
			firstDiffer = std::min(firstDiffer, i);
		}
		if (std::memcmp(a, c, 16u) != 0)
		{
			(sampler == 5u ? controlS5 : controlOther) += 1u;
		}
	}
	Report.Info(
		"sampler check: %u samples (%u threads x 3 views x 6 samplers x SampleLevel/SampleGrad/Sample), %u non-zero",
		sampleCount, kSamplerThreads, nonZero);
	if (differ != 0u)
	{
		char where[160];
		DescribeSample(firstDiffer, where, sizeof(where));
		float a[4], b[4];
		std::memcpy(a, staticBytes.data() + size_t(firstDiffer) * 16u, 16u);
		std::memcpy(b, heapBytes.data() + size_t(firstDiffer) * 16u, 16u);
		Report.Info(
			"first difference at %s: static (%.9g %.9g %.9g %.9g), heap (%.9g %.9g %.9g %.9g); per sampler s0-s5: %u %u %u %u %u %u",
			where, a[0], a[1], a[2], a[3], b[0], b[1], b[2], b[3], differPerSampler[0], differPerSampler[1],
			differPerSampler[2], differPerSampler[3], differPerSampler[4], differPerSampler[5]);
	}
	Report.Check(
		nonZero > sampleCount / 2u && differ == 0u,
		"heap samplers in an nvrhi binding set match the engine's static samplers bit for bit: %u of %u samples differ",
		differ, sampleCount);
	Report.Check(
		controlS5 > 0u && controlOther == 0u,
		"negative control: an opaque white border on s5 changes %u of s5's samples and %u others", controlS5,
		controlOther);
}
}


bool RunD3D12 (
	const std::filesystem::path& ShaderDir,
	bool bDebugLayer,
	bool bValidation,
	bool bEnhancedBarriers,
	CReport& Report)
{
	if (bDebugLayer)
	{
		ComPtr<ID3D12Debug1> debug;
		if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))))
		{
			debug->EnableDebugLayer();
			// GPU-based validation with FRT_GBV=1, as the engine (Renderer.cpp, CreateDevice).
			char gbv[16] = {};
			if (GetEnvironmentVariableA("FRT_GBV", gbv, sizeof(gbv)) != 0u && gbv[0] == '1')
			{
				debug->SetEnableGPUBasedValidation(TRUE);
				Report.Info("GPU-based validation on (FRT_GBV=1)");
			}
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
	const bool bSer =
		shaderModel.HighestShaderModel >= D3D_SHADER_MODEL_6_9 && options5.RaytracingTier >= D3D12_RAYTRACING_TIER_1_2;
	Report.Info(
		"D3D12 on %ls: shader model 6.%d, raytracing tier 0x%x, debug layer %s, nvrhi validation %s, enhanced barriers requested %s",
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
			TestSamplersMatchStaticSamplers(device.Get(), nvrhiDevice, ShaderDir, scene, Report);
			RunPortChecks(
				device.Get(), queue.Get(), nvrhiDevice, ShaderDir, bValidation, bEnhancedBarriers, scene, Report);
		}
		nvrhiDevice->waitForIdle();
	}
	RunPatchChecks(nvrhiDevice, ShaderDir, bValidation, Report);
	nvrhiDevice = nullptr;

	if (infoQueue)
	{
		infoQueue->UnregisterMessageCallback(callbackCookie);
	}
	return true;
}
}
