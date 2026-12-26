// The port checks' entry point and what they share (PortChecks.h says what they check).
#include "PortChecks.h"

#include <nvrhi/validation.h>

#include <algorithm>
#include <climits>
#include <cstdio>
#include <cstring>

using Microsoft::WRL::ComPtr;


namespace spike
{
namespace
{
D3D12_STATIC_SAMPLER_DESC MakeEngineSampler (
	UINT Register,
	D3D12_FILTER Filter,
	D3D12_TEXTURE_ADDRESS_MODE Address,
	UINT Anisotropy = 1u)
{
	// Pipelines.cpp MakeSampler, as the engine's root signatures took it until W7 (compute) and W8 (graphics), at 54b58e5.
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
}


nvrhi::SamplerDesc MakePortSamplerDesc (uint32 Register)
{
	using EMode = nvrhi::SamplerAddressMode;
	nvrhi::SamplerDesc desc;
	switch (Register)
	{
		case 0u: desc.setAllFilters(true).setAllAddressModes(EMode::Wrap); break;
		case 1u: desc.setAllFilters(true).setAllAddressModes(EMode::Clamp); break;
		case 2u: desc.setAllFilters(false).setAllAddressModes(EMode::Clamp); break;
		case 3u: desc.setAllFilters(false).setAllAddressModes(EMode::Wrap); break;
		case 4u: desc.setMaxAnisotropy(16.0f).setAllAddressModes(EMode::Wrap); break;
		default: desc.setAllFilters(true).setAllAddressModes(EMode::Border).setBorderColor(nvrhi::Color(0.0f)); break;
	}
	return desc;
}

nvrhi::BindingLayoutHandle CreatePortGlobalLayout (nvrhi::IDevice* Device)
{
	nvrhi::BindingLayoutDesc desc;
	desc.setVisibility(nvrhi::ShaderType::All)
		.addItem(nvrhi::BindingLayoutItem::PushConstants(0u, SPortBindings::PushConstantBytes))
		.addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(1u))
		.addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(2u));
	for (uint32 i = 0u; i < 6u; ++i)
	{
		desc.addItem(nvrhi::BindingLayoutItem::Sampler(i));
	}
	desc.addItem(nvrhi::BindingLayoutItem::RayTracingAccelStruct(0u));
	return Device->createBindingLayout(desc);
}

nvrhi::BindingLayoutHandle CreatePortBindlessLayout (nvrhi::IDevice* Device, uint32 Capacity)
{
	nvrhi::BindlessLayoutDesc desc;
	desc.setVisibility(nvrhi::ShaderType::All)
		.setFirstSlot(0u)
		.setMaxCapacity(Capacity)
		.setLayoutType(nvrhi::BindlessLayoutDesc::LayoutType::MutableSrvUavCbv);
	return Device->createBindlessLayout(desc);
}

nvrhi::BindingSetHandle CreatePortGlobalSet (
	nvrhi::IDevice* Device,
	const SPortBindings& Bindings,
	nvrhi::IBuffer* PassConstants,
	nvrhi::rt::IAccelStruct* Tlas)
{
	nvrhi::BindingSetDesc desc;
	desc.addItem(nvrhi::BindingSetItem::PushConstants(0u, SPortBindings::PushConstantBytes))
		.addItem(nvrhi::BindingSetItem::ConstantBuffer(1u, Bindings.FrameConstants))
		.addItem(nvrhi::BindingSetItem::ConstantBuffer(2u, PassConstants));
	for (uint32 i = 0u; i < 6u; ++i)
	{
		desc.addItem(nvrhi::BindingSetItem::Sampler(i, Bindings.Samplers[i]));
	}
	desc.addItem(nvrhi::BindingSetItem::RayTracingAccelStruct(0u, Tlas));
	return Device->createBindingSet(desc, Bindings.GlobalLayout);
}

ComPtr<ID3D12RootSignature> CreateEngineRootSignature (ID3D12Device* Device, bool bInputAssembler)
{
	D3D12_ROOT_PARAMETER1 params[4] = {};
	params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	params[0].Constants.ShaderRegister = 0u;
	params[0].Constants.RegisterSpace = 0u;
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
		MakeEngineSampler(0, D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_TEXTURE_ADDRESS_MODE_WRAP),
		MakeEngineSampler(1, D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_TEXTURE_ADDRESS_MODE_CLAMP),
		MakeEngineSampler(2, D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_CLAMP),
		MakeEngineSampler(3, D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_WRAP),
		MakeEngineSampler(4, D3D12_FILTER_ANISOTROPIC, D3D12_TEXTURE_ADDRESS_MODE_WRAP, 16u),
		MakeEngineSampler(5, D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_TEXTURE_ADDRESS_MODE_BORDER),
	};

	D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc = {};
	desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
	desc.Desc_1_1.NumParameters = 4u;
	desc.Desc_1_1.pParameters = params;
	desc.Desc_1_1.NumStaticSamplers = 6u;
	desc.Desc_1_1.pStaticSamplers = samplers;
	desc.Desc_1_1.Flags = D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;
	if (bInputAssembler)
	{
		desc.Desc_1_1.Flags |= D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
	}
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

ComPtr<ID3D12PipelineState> CreateTodayGraphicsPipeline (
	ID3D12Device* Device,
	ID3D12RootSignature* RootSignature,
	const STodayGraphicsDesc& g,
	const std::vector<uint8_t>& Vs,
	const std::vector<uint8_t>& Ps)
{
	D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
	desc.pRootSignature = RootSignature;
	desc.VS = { Vs.data(), Vs.size() };
	desc.PS = { Ps.data(), Ps.size() };
	// Pipelines.cpp:431-462, verbatim.
	desc.BlendState.AlphaToCoverageEnable = FALSE;
	desc.BlendState.IndependentBlendEnable = FALSE;
	for (uint32 i = 0; i < 8; ++i)
	{
		D3D12_RENDER_TARGET_BLEND_DESC& rt = desc.BlendState.RenderTarget[i];
		rt.BlendEnable = g.bAlphaBlend ? TRUE : FALSE;
		rt.SrcBlend = D3D12_BLEND_SRC_ALPHA;
		rt.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
		rt.BlendOp = D3D12_BLEND_OP_ADD;
		rt.SrcBlendAlpha = D3D12_BLEND_ONE;
		rt.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
		rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
		rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	}
	desc.SampleMask = UINT_MAX;
	desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	desc.RasterizerState.CullMode = g.CullMode;
	desc.RasterizerState.FrontCounterClockwise = FALSE;
	desc.RasterizerState.DepthClipEnable = TRUE;
	desc.DepthStencilState.DepthEnable = g.bDepthTest ? TRUE : FALSE;
	desc.DepthStencilState.DepthWriteMask = g.bDepthWrite ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
	desc.DepthStencilState.DepthFunc = g.DepthFunc;
	desc.InputLayout.pInputElementDescs = g.InputLayout.empty() ? nullptr : g.InputLayout.data();
	desc.InputLayout.NumElements = static_cast<UINT>(g.InputLayout.size());
	desc.PrimitiveTopologyType = g.Topology;
	desc.NumRenderTargets = g.RenderTargetCount;
	for (uint32 i = 0; i < g.RenderTargetCount; ++i)
	{
		desc.RTVFormats[i] = g.RenderTargetFormats[i];
	}
	desc.DSVFormat = g.DepthFormat;
	desc.SampleDesc.Count = 1;

	ComPtr<ID3D12PipelineState> pso;
	if (FAILED(Device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso))))
	{
		return nullptr;
	}
	return pso;
}

bool CompilePortShader (
	const SPortContext& Context,
	const wchar_t* File,
	const wchar_t* EntryPoint,
	const wchar_t* Profile,
	std::vector<uint8_t>& OutBinary,
	CReport& Report)
{
	std::string errors;
	if (!CompileShader(EBackend::D3D12, Context.ShaderDir, { File, EntryPoint, Profile, {} }, OutBinary, errors))
	{
		Report.Check(false, "compile %ls %ls (%ls): %s", File, EntryPoint, Profile, errors.c_str());
		return false;
	}
	return true;
}

nvrhi::ShaderHandle CreatePortShader (
	const SPortContext& Context,
	const wchar_t* File,
	const wchar_t* EntryPoint,
	const wchar_t* Profile,
	nvrhi::ShaderType Type,
	CReport& Report)
{
	std::vector<uint8_t> binary;
	if (!CompilePortShader(Context, File, EntryPoint, Profile, binary, Report))
	{
		return nullptr;
	}
	char entry[64] = {};
	std::snprintf(entry, sizeof(entry), "%ls", EntryPoint);
	return Context.Device->createShader(
		nvrhi::ShaderDesc().setShaderType(Type).setEntryName(entry), binary.data(), binary.size());
}

nvrhi::DeviceHandle CreateSideDevice (
	const SPortContext& Context,
	uint32 ShaderResourceViewHeapSize,
	nvrhi::IMessageCallback* Callback)
{
	nvrhi::d3d12::DeviceDesc desc;
	desc.errorCB = Callback;
	desc.pDevice = Context.NativeDevice;
	desc.pGraphicsCommandQueue = Context.Queue;
	desc.shaderResourceViewHeapSize = ShaderResourceViewHeapSize;
	desc.enableHeapDirectlyIndexed = true;
	desc.enableEnhancedBarriers = Context.bEnhancedBarriers;
	nvrhi::DeviceHandle device = nvrhi::d3d12::createDevice(desc);
	if (device && Context.bValidation)
	{
		device = nvrhi::validation::createValidationLayer(device);
	}
	return device;
}

void CExpectedMessageCallback::message (nvrhi::MessageSeverity Severity, const char* InText)
{
	if (Expected && std::strstr(InText, Expected))
	{
		++Seen;
		Text = InText;
		std::printf("    [expected] %s\n", InText);
		return;
	}
	GetMessageCallback().message(Severity, InText);
}

bool CreateNativeStaging (ID3D12Device* Device, uint64_t Size, SNativeStaging& Out)
{
	// Device.cpp AllocateStaging's chunk as it was until W2 (95e7d9a's Device.cpp): a committed UPLOAD buffer in
	// GENERIC_READ, mapped once.
	D3D12_HEAP_PROPERTIES heap = {};
	heap.Type = D3D12_HEAP_TYPE_UPLOAD;
	D3D12_RESOURCE_DESC desc = {};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = std::max<uint64_t>(Size, 65536u);
	desc.Height = 1;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	Out = {};
	if (FAILED(Device->CreateCommittedResource(
		&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&Out.Buffer))))
	{
		return false;
	}
	Out.Buffer->SetName(L"PortStagingChunk");
	const D3D12_RANGE noRead = { 0, 0 };
	if (FAILED(Out.Buffer->Map(0, &noRead, reinterpret_cast<void**>(&Out.Mapped))))
	{
		return false;
	}
	Out.Size = desc.Width;
	return true;
}

uint64_t GetTodayUploadBytes (ID3D12Device* Device, ID3D12Resource* Destination, uint32 MipCount)
{
	const D3D12_RESOURCE_DESC desc = Destination->GetDesc();
	UINT64 totalBytes = 0u;
	Device->GetCopyableFootprints(&desc, 0, std::min<uint32>(MipCount, 16u), 0, nullptr, nullptr, nullptr, &totalBytes);
	return totalBytes + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
}

bool RecordTodayTextureUpload (
	ID3D12Device* Device,
	ID3D12GraphicsCommandList* CommandList,
	SNativeStaging& Staging,
	ID3D12Resource* Destination,
	const std::vector<std::vector<uint8_t>>& MipData)
{
	const D3D12_RESOURCE_DESC desc = Destination->GetDesc();
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprints[16] = {};
	UINT rowCounts[16] = {};
	UINT64 rowSizes[16] = {};
	UINT64 totalBytes = 0u;
	const uint32 mipCount = std::min<uint32>(uint32(MipData.size()), 16u);
	Device->GetCopyableFootprints(&desc, 0, mipCount, 0, footprints, rowCounts, rowSizes, &totalBytes);

	const uint64_t offset = PortAlignUp(Staging.Cursor, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
	if (offset + totalBytes > Staging.Size)
	{
		return false;
	}
	Staging.Cursor = offset + totalBytes;

	for (uint32 mip = 0; mip < mipCount; ++mip)
	{
		if (MipData[mip].size() < rowSizes[mip] * rowCounts[mip])
		{
			return false;
		}
		const uint8_t* src = MipData[mip].data();
		uint8_t* dst = Staging.Mapped + offset + footprints[mip].Offset;
		for (UINT row = 0; row < rowCounts[mip]; ++row)
		{
			std::memcpy(
				dst + row * footprints[mip].Footprint.RowPitch, src + row * rowSizes[mip], size_t(rowSizes[mip]));
		}

		D3D12_TEXTURE_COPY_LOCATION dstLocation = {};
		dstLocation.pResource = Destination;
		dstLocation.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		dstLocation.SubresourceIndex = mip;

		D3D12_TEXTURE_COPY_LOCATION srcLocation = {};
		srcLocation.pResource = Staging.Buffer.Get();
		srcLocation.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		srcLocation.PlacedFootprint = footprints[mip];
		srcLocation.PlacedFootprint.Offset += offset;

		CommandList->CopyTextureRegion(&dstLocation, 0, 0, 0, &srcLocation, nullptr);
	}
	return true;
}

uint32 PortRandom (uint32& State)
{
	State ^= State << 13u;
	State ^= State >> 17u;
	State ^= State << 5u;
	return State;
}

uint64_t PortAlignUp (uint64_t Value, uint64_t Alignment)
{
	return (Value + Alignment - 1u) / Alignment * Alignment;
}

void FillRandom (std::vector<uint8_t>& Bytes, uint32 Seed)
{
	uint32 state = Seed | 1u;
	for (uint8_t& byte : Bytes)
	{
		byte = uint8_t(PortRandom(state) >> 24u);
	}
}

static_assert(PortSlot_Count <= SPortBindings::TableCapacity, "every check's slots fit the checks' table");

void RunPortChecks (
	ID3D12Device* NativeDevice,
	ID3D12CommandQueue* Queue,
	nvrhi::IDevice* Device,
	const std::filesystem::path& ShaderDir,
	bool bValidation,
	bool bEnhancedBarriers,
	STestScene& Scene,
	CReport& Report)
{
	SPortContext context;
	context.NativeDevice = NativeDevice;
	context.Queue = Queue;
	context.Device = Device;
	context.D3D12Device = Device->getNativeObject(nvrhi::ObjectTypes::Nvrhi_D3D12_Device);
	context.ShaderDir = ShaderDir;
	context.bValidation = bValidation;
	context.bEnhancedBarriers = bEnhancedBarriers;
	context.SceneTlas = Scene.Tlas;
	if (!context.D3D12Device || !context.SceneTlas)
	{
		Report.Check(false, "port checks: the D3D12 device interface and the scene TLAS exist");
		return;
	}

	SPortBindings& bindings = context.Bindings;
	bindings.GlobalLayout = CreatePortGlobalLayout(Device);
	bindings.BindlessLayout = CreatePortBindlessLayout(Device, 65536u);
	bindings.PipelineLayouts = { bindings.GlobalLayout, bindings.BindlessLayout };
	for (uint32 i = 0u; i < 6u; ++i)
	{
		bindings.Samplers[i] = Device->createSampler(MakePortSamplerDesc(i));
	}
	auto makeConstants = [&] (uint32 ByteSize, uint32 MaxVersions, const char* Name)
	{
		nvrhi::BufferDesc desc;
		desc.byteSize = ByteSize;
		desc.isConstantBuffer = true;
		desc.isVolatile = true;
		desc.maxVersions = MaxVersions;
		desc.debugName = Name;
		return Device->createBuffer(desc);
	};
	bindings.FrameConstants = makeConstants(SPortBindings::FrameConstantBytes, 64u, "PortFrameConstants");
	bindings.ComputePassConstants = makeConstants(SPortBindings::PassConstantBytes, 1024u, "PortComputePassConstants");
	bindings.GraphicsPassConstants =
		makeConstants(SPortBindings::PassConstantBytes, 1024u, "PortGraphicsPassConstants");
	bindings.ComputeSet = CreatePortGlobalSet(Device, bindings, bindings.ComputePassConstants, context.SceneTlas);
	bindings.GraphicsSet = CreatePortGlobalSet(Device, bindings, bindings.GraphicsPassConstants, context.SceneTlas);
	bindings.Table = Device->createDescriptorTable(bindings.BindlessLayout);
	if (bindings.Table)
	{
		Device->resizeDescriptorTable(bindings.Table, SPortBindings::TableCapacity, false);
		bindings.TableBase = bindings.Table->getFirstDescriptorIndexInHeap();
	}
	if (!bindings.GlobalLayout || !bindings.BindlessLayout || !bindings.ComputeSet || !bindings.GraphicsSet
		|| !bindings.Table)
	{
		Report.Check(false, "port checks: the end state's global layout, sets and a table created");
		return;
	}
	Report.Info(
		"port checks: global layout of 2.7, volatile b1/b2 per kind, table of %u slots at heap index %u",
		SPortBindings::TableCapacity, bindings.TableBase);

	// The run fails only on errors, so each check also asserts that it left no warning either: the debug layer's, or
	// nvrhi's own, such as the no-DSV override of a depth test (R3, d3d12-graphics.cpp:78-83, which the validation
	// layer reports as an error first when it is on). Every check ends with waitForIdle, so the debug layer's
	// execution-time messages have arrived by then. The message check 5 provokes on purpose goes to its own callback
	// and is not counted here.
	auto run = [&] (const char* Name, void (*Check)(SPortContext&, CReport&))
	{
		const CMessageCallback& messages = GetMessageCallback();
		const uint32 errors = messages.Errors;
		const uint32 warnings = messages.Warnings;
		Check(context, Report);
		Report.Check(
			messages.Errors == errors && messages.Warnings == warnings,
			"%s: nvrhi, its validation layer and the debug layer reported %u errors and %u warnings", Name,
			messages.Errors - errors, messages.Warnings - warnings);
	};
	run("port check 1, PSO equivalence", CheckPsoEquivalence);
	run("port check 3, writeTexture", CheckWriteTexture);
	run("port check 4, staging pitch", CheckStagingPitch);
	run("port check 5, volatile constant buffers", CheckVolatileConstants);
	run("port check 6, native islands", CheckNativeIsland);
	run("port check 7, bindless table", CheckBindlessTable);
	Device->waitForIdle();
	Device->runGarbageCollection();
}
}
