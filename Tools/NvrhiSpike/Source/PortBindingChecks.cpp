// Port checks 5, 6 and 7 (Port-Brief.md 4.1 W0c): volatile constant buffers (R9, R10), native compute and graphics
// islands followed by clearState (the W6-W8 interim pattern), and the bindless table at heap index 0 with a slot written
// straight into the shader-visible heap (R29, the W2-W10 ImGui pattern).
#include "PortChecks.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

using Microsoft::WRL::ComPtr;


namespace spike
{
namespace
{
nvrhi::BufferHandle CreateUavBuffer (nvrhi::IDevice* Device, uint32 Float4Count, const char* Name)
{
	nvrhi::BufferDesc desc;
	desc.byteSize = uint64_t(Float4Count) * 16u;
	desc.structStride = 16u;
	desc.canHaveUAVs = true;
	desc.debugName = Name;
	desc.initialState = nvrhi::ResourceStates::UnorderedAccess;
	desc.keepInitialState = true;
	return Device->createBuffer(desc);
}

std::vector<float> ReadFloats (nvrhi::IDevice* Device, nvrhi::IBuffer* Buffer)
{
	const uint64_t byteSize = Buffer->getDesc().byteSize;
	const std::vector<uint8_t> bytes = ReadBack(Device, Buffer, byteSize);
	std::vector<float> floats(bytes.size() / sizeof(float));
	if (!floats.empty())
	{
		std::memcpy(floats.data(), bytes.data(), floats.size() * sizeof(float));
	}
	return floats;
}

// Context.Dispatch of Port-Brief.md 2.8: the compute state with the global set and the table, the whole 64-byte b0
// shadow, the dispatch.
void PortDispatch (
	nvrhi::ICommandList* CommandList,
	const SPortBindings& Bindings,
	nvrhi::IComputePipeline* Pipeline,
	const uint32 (&Shadow)[16],
	uint32 GroupsX)
{
	nvrhi::ComputeState state;
	state.setPipeline(Pipeline).addBindingSet(Bindings.ComputeSet).addBindingSet(Bindings.Table);
	CommandList->setComputeState(state);
	CommandList->setPushConstants(Shadow, sizeof(Shadow));
	CommandList->dispatch(GroupsX);
}

nvrhi::ComputePipelineHandle CreatePortComputePipeline (
	const SPortContext& Context,
	const wchar_t* File,
	const wchar_t* Entry,
	CReport& Report)
{
	nvrhi::ShaderHandle shader = CreatePortShader(Context, File, Entry, L"cs_6_6", nvrhi::ShaderType::Compute, Report);
	if (!shader)
	{
		return nullptr;
	}
	nvrhi::ComputePipelineDesc desc;
	desc.setComputeShader(shader);
	desc.bindingLayouts = Context.Bindings.PipelineLayouts;
	return Context.Device->createComputePipeline(desc);
}

bool SameFloat4 (const float* A, const float* B)
{
	return std::memcmp(A, B, 4u * sizeof(float)) == 0;
}

// ---- Check 7's 8x8 textures ----


struct STablePush
{
	uint32 DirectIndex;
	uint32 NeighbourIndex;
	uint32 OutputIndex;
	uint32 Pad;
};


// Distinct texel patterns: the slot written into the shader-visible heap, its neighbour, and the decoy that nvrhi's CPU
// heap holds for the direct slot.
uint8_t PatternTexel (uint32 Pattern, uint32 X, uint32 Y, uint32 Channel)
{
	switch (Pattern)
	{
		case 0u: return uint8_t(Channel == 0u ? X * 32u : Channel == 1u ? Y * 32u : Channel == 2u ? 200u : 255u);
		case 1u: return uint8_t(Channel == 0u ? 255u - X * 16u : Channel == 1u ? 7u * Y : Channel == 2u ? 100u : 128u);
		default: return uint8_t(17u * (Channel + 1u));
	}
}

nvrhi::TextureHandle CreatePatternTexture (
	nvrhi::IDevice* Device,
	nvrhi::ICommandList* CommandList,
	uint32 Pattern,
	const char* Name)
{
	nvrhi::TextureDesc desc;
	desc.setWidth(8u)
		.setHeight(8u)
		.setFormat(nvrhi::Format::RGBA8_UNORM)
		.setInitialState(nvrhi::ResourceStates::ShaderResource)
		.setKeepInitialState(true)
		.setDebugName(Name);
	nvrhi::TextureHandle texture = Device->createTexture(desc);
	if (texture)
	{
		uint8_t texels[8 * 8 * 4];
		for (uint32 i = 0u; i < 8u * 8u * 4u; ++i)
		{
			texels[i] = PatternTexel(Pattern, (i / 4u) % 8u, i / 32u, i % 4u);
		}
		CommandList->writeTexture(texture, 0u, 0u, texels, 8u * 4u, 0u);
	}
	return texture;
}

// Texels of the 64 Loads of one pattern that the shader returned (as UNORM floats) differently from the pattern.
uint32 CountPatternMismatches (const std::vector<float>& Output, uint32 First, uint32 Pattern)
{
	if (Output.size() < size_t(First + 64u) * 4u)
	{
		return 64u;
	}
	uint32 wrong = 0u;
	for (uint32 i = 0u; i < 64u; ++i)
	{
		bool bSame = true;
		for (uint32 c = 0u; c < 4u; ++c)
		{
			const float value = Output[(size_t(First) + i) * 4u + c];
			bSame = bSame && std::lround(value * 255.0f) == long(PatternTexel(Pattern, i % 8u, i / 8u, c));
		}
		wrong += bSame ? 0u : 1u;
	}
	return wrong;
}
}


// Check 5 (R9, R10). One frame constant buffer, one pass constant buffer per pipeline kind (Q6), all volatile; each
// dispatch and draw records what it read (PortConstants.hlsl). In one command list:
// - one write read by three dispatches of three pipelines (the denoiser's b2 at Denoiser.cpp:533, R9);
// - a write after the state was set is what the next dispatch reads: nvrhi re-points the root CBV at the dispatch
//   (d3d12-compute.cpp:145-171), and the latest version persists through the next state set;
// - compute and graphics b2 stay independent: a compute write does not move graphics b2, nor the reverse, while b1 is
//   shared by both kinds;
// - provoked on a side device with a callback of its own: setting a state whose volatile buffer was not written in the
//   list reports "before it was written into" (d3d12-resource-bindings.cpp:993-1001), and nothing once it was written.
// Negative control: one b2 buffer for both kinds makes the draw read the compute write.
void CheckVolatileConstants (SPortContext& Context, CReport& Report)
{
	nvrhi::IDevice* device = Context.Device;
	SPortBindings& bindings = Context.Bindings;
	nvrhi::ComputePipelineHandle compute[3] = {
		CreatePortComputePipeline(Context, L"PortConstants.hlsl", L"CsFirst", Report),
		CreatePortComputePipeline(Context, L"PortConstants.hlsl", L"CsSecond", Report),
		CreatePortComputePipeline(Context, L"PortConstants.hlsl", L"CsThird", Report),
	};
	nvrhi::ShaderHandle vs =
		CreatePortShader(Context, L"PortConstants.hlsl", L"VsRecord", L"vs_6_6", nvrhi::ShaderType::Vertex, Report);
	nvrhi::ShaderHandle ps =
		CreatePortShader(Context, L"PortConstants.hlsl", L"PsRecord", L"ps_6_6", nvrhi::ShaderType::Pixel, Report);
	if (!compute[0] || !compute[1] || !compute[2] || !vs || !ps)
	{
		Report.Check(false, "volatile constant buffer check: pipelines created");
		return;
	}

	// The graphics program: one RGBA8 target of one pixel, no depth, no vertices, through the engine's translation.
	SGraphicsPipelineState recordDesc;
	recordDesc.RenderTargetFormats[0] = nvrhi::Format::RGBA8_UNORM;
	recordDesc.RenderTargetCount = 1u;
	nvrhi::GraphicsPipelineDesc graphicsDesc;
	nvrhi::FramebufferInfo framebufferInfo;
	TranslateGraphicsPipeline(recordDesc, graphicsDesc, framebufferInfo);
	graphicsDesc.VS = vs;
	graphicsDesc.PS = ps;
	graphicsDesc.inputLayout = device->createInputLayout(nullptr, 0u, vs);
	graphicsDesc.bindingLayouts = bindings.PipelineLayouts;
	nvrhi::GraphicsPipelineHandle graphics = device->createGraphicsPipeline(graphicsDesc, framebufferInfo);
	nvrhi::TextureDesc targetDesc;
	targetDesc.setWidth(1u)
		.setHeight(1u)
		.setFormat(nvrhi::Format::RGBA8_UNORM)
		.setIsRenderTarget(true)
		.setInitialState(nvrhi::ResourceStates::RenderTarget)
		.setKeepInitialState(true)
		.setDebugName("RecordTarget");
	nvrhi::TextureHandle target = device->createTexture(targetDesc);
	nvrhi::FramebufferHandle framebuffer =
		target ? device->createFramebuffer(nvrhi::FramebufferDesc().addColorAttachment(target)) : nullptr;
	// The negative control's graphics set: b2 is the compute pass buffer.
	nvrhi::BindingSetHandle sharedSet =
		CreatePortGlobalSet(device, bindings, bindings.ComputePassConstants, Context.SceneTlas);
	constexpr uint32 kRecords = 16u;
	nvrhi::BufferHandle records = CreateUavBuffer(device, kRecords * 3u, "ConstantRecords");
	if (!graphics || !framebuffer || !sharedSet || !records)
	{
		Report.Check(false, "volatile constant buffer check: graphics pipeline, target, sets and records created");
		return;
	}
	device->writeDescriptorTable(
		bindings.Table, nvrhi::BindingSetItem::StructuredBuffer_UAV(PortSlot_Records, records));

	// The values: F frame, C compute pass, G graphics pass.
	const SPortFrameConstants frame1 = { { 1.5f, 2.5f, 3.5f, 4.5f }, { 101u, 0u, 0u, 0u } };
	const SPortFrameConstants frame2 = { { -1.5f, -2.5f, -3.5f, -4.5f }, { 102u, 0u, 0u, 0u } };
	const SPortPassConstants compute1 = { { 10.0f, 11.0f, 12.0f, 13.0f }, { 201u, 0u, 0u, 0u } };
	const SPortPassConstants compute2 = { { 20.0f, 21.0f, 22.0f, 23.0f }, { 202u, 0u, 0u, 0u } };
	const SPortPassConstants compute3 = { { 30.0f, 31.0f, 32.0f, 33.0f }, { 203u, 0u, 0u, 0u } };
	const SPortPassConstants compute4 = { { 35.0f, 36.0f, 37.0f, 38.0f }, { 204u, 0u, 0u, 0u } };
	const SPortPassConstants graphics1 = { { 40.0f, 41.0f, 42.0f, 43.0f }, { 301u, 0u, 0u, 0u } };
	const SPortPassConstants graphics2 = { { 50.0f, 51.0f, 52.0f, 53.0f }, { 302u, 0u, 0u, 0u } };
	const SPortPassConstants graphics3 = { { 55.0f, 56.0f, 57.0f, 58.0f }, { 303u, 0u, 0u, 0u } };
	struct SExpected
	{
		const SPortFrameConstants* Frame;
		const SPortPassConstants* Pass;
		float Kind;
		const char* What;
	};
	const SExpected expected[] = {
		{ &frame1, &compute1, 1.0f, "dispatch 1 of one write" },
		{ &frame1, &compute1, 2.0f, "dispatch 2 of one write" },
		{ &frame1, &compute1, 3.0f, "dispatch 3 of one write" },
		{ &frame1, &compute2, 3.0f, "write after the state was set, read by the next dispatch" },
		{ &frame1, &compute2, 1.0f, "latest version after another pipeline's state set" },
		{ &frame1, &graphics1, 4.0f, "draw after compute writes reads graphics b2" },
		{ &frame1, &graphics1, 4.0f, "draw after another compute write still reads it" },
		{ &frame1, &graphics2, 4.0f, "graphics write re-pointed at the next draw" },
		{ &frame1, &compute3, 2.0f, "dispatch after the graphics write reads compute b2" },
		{ &frame2, &compute3, 3.0f, "frame write read by a dispatch" },
		{ &frame2, &graphics2, 4.0f, "and by a draw" },
		{ &frame2, &compute4, 4.0f, "negative control: one b2 for both kinds, the draw reads the compute write" },
	};
	constexpr uint32 kNegativeRecord = 11u;

	const uint32 recordsIndex = bindings.TableBase + PortSlot_Records;
	auto shadow = [&] (uint32 Record, uint32 (&Out)[16])
	{
		std::memset(Out, 0, sizeof(Out));
		Out[0] = recordsIndex;
		Out[1] = Record;
		const float tag = float(Record);
		std::memcpy(&Out[2], &tag, sizeof(tag));
	};
	nvrhi::GraphicsState graphicsState;
	graphicsState.setPipeline(graphics)
		.setFramebuffer(framebuffer)
		.setViewport(nvrhi::ViewportState().addViewportAndScissorRect(nvrhi::Viewport(1.0f, 1.0f)));
	graphicsState.bindings = { bindings.GraphicsSet, bindings.Table };
	auto draw = [&] (nvrhi::ICommandList* CommandList, uint32 Record, bool bSetState)
	{
		uint32 values[16];
		shadow(Record, values);
		if (bSetState)
		{
			CommandList->setGraphicsState(graphicsState);
		}
		CommandList->setPushConstants(values, sizeof(values));
		CommandList->draw(nvrhi::DrawArguments().setVertexCount(3u));
	};
	auto dispatch = [&] (nvrhi::ICommandList* CommandList, uint32 Pipeline, uint32 Record)
	{
		uint32 values[16];
		shadow(Record, values);
		PortDispatch(CommandList, bindings, compute[Pipeline], values, 1u);
	};

	nvrhi::CommandListHandle commandList = device->createCommandList();
	commandList->open();
	commandList->writeBuffer(bindings.FrameConstants, &frame1, sizeof(frame1));
	commandList->writeBuffer(bindings.ComputePassConstants, &compute1, sizeof(compute1));
	commandList->writeBuffer(bindings.GraphicsPassConstants, &graphics1, sizeof(graphics1));
	dispatch(commandList, 0u, 0u);
	dispatch(commandList, 1u, 1u);
	dispatch(commandList, 2u, 2u);
	{
		// The state is set before the write: only the dispatch can re-point b2.
		uint32 values[16];
		shadow(3u, values);
		nvrhi::ComputeState state;
		state.setPipeline(compute[2]).addBindingSet(bindings.ComputeSet).addBindingSet(bindings.Table);
		commandList->setComputeState(state);
		commandList->writeBuffer(bindings.ComputePassConstants, &compute2, sizeof(compute2));
		commandList->setPushConstants(values, sizeof(values));
		commandList->dispatch(1u);
	}
	dispatch(commandList, 0u, 4u);
	draw(commandList, 5u, true);
	commandList->writeBuffer(bindings.ComputePassConstants, &compute3, sizeof(compute3));
	draw(commandList, 6u, false);
	commandList->writeBuffer(bindings.GraphicsPassConstants, &graphics2, sizeof(graphics2));
	draw(commandList, 7u, false);
	dispatch(commandList, 1u, 8u);
	commandList->writeBuffer(bindings.FrameConstants, &frame2, sizeof(frame2));
	dispatch(commandList, 2u, 9u);
	draw(commandList, 10u, true);
	// Negative control: a graphics set whose b2 is the compute buffer.
	commandList->writeBuffer(bindings.ComputePassConstants, &compute4, sizeof(compute4));
	commandList->writeBuffer(bindings.GraphicsPassConstants, &graphics3, sizeof(graphics3));
	graphicsState.bindings = { sharedSet, bindings.Table };
	draw(commandList, kNegativeRecord, true);
	commandList->close();
	device->executeCommandList(commandList);
	device->waitForIdle();

	const std::vector<float> values = ReadFloats(device, records);
	if (values.size() < size_t(kRecords) * 12u)
	{
		Report.Check(false, "volatile constant buffer check: records read back");
		return;
	}
	auto readAs = [&] (uint32 Record, const SExpected& Expect, char* Text, size_t Size)
	{
		const float* frameRead = &values[size_t(Record) * 12u];
		const float* passRead = frameRead + 4u;
		const float* tags = frameRead + 8u;
		uint32 frameTag, passTag;
		std::memcpy(&frameTag, &tags[2], sizeof(frameTag));
		std::memcpy(&passTag, &tags[3], sizeof(passTag));
		std::snprintf(
			Text, Size, "read b1 %g (tag %u), b2 %g (tag %u), kind %g", frameRead[0], frameTag, passRead[0], passTag,
			tags[1]);
		return SameFloat4(frameRead, Expect.Frame->Scale) && SameFloat4(passRead, Expect.Pass->Bias)
			&& tags[0] == float(Record) && tags[1] == Expect.Kind && frameTag == Expect.Frame->Tags[0]
			&& passTag == Expect.Pass->Tags[0];
	};
	for (uint32 record = 0u; record < kNegativeRecord; ++record)
	{
		char text[160];
		const bool bRight = readAs(record, expected[record], text, sizeof(text));
		Report.Check(bRight, "volatile CB record %u, %s: %s", record, expected[record].What, text);
	}
	{
		char text[160];
		const bool bCompute = readAs(kNegativeRecord, expected[kNegativeRecord], text, sizeof(text));
		Report.Check(
			bCompute, "volatile CB %s: %s, where independent buffers give b2 %g", expected[kNegativeRecord].What, text,
			graphics3.Bias[0]);
	}

	// The unwritten volatile buffer, provoked on a side device whose callback expects the message.
	device->waitForIdle();
	CExpectedMessageCallback callback("before it was written into");
	uint32 seenUnwritten = 0u, seenWritten = 0u;
	{
		nvrhi::DeviceHandle side = CreateSideDevice(Context, 1024u, &callback);
		std::vector<uint8_t> binary;
		if (!side || !CompilePortShader(Context, L"PortConstants.hlsl", L"CsEmpty", L"cs_6_6", binary, Report))
		{
			Report.Check(false, "volatile CB check: side device and program created");
			return;
		}
		nvrhi::BindingLayoutHandle layout = side->createBindingLayout(nvrhi::BindingLayoutDesc()
			.setVisibility(nvrhi::ShaderType::All)
			.addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(2u)));
		nvrhi::BufferDesc desc;
		desc.byteSize = 256u;
		desc.isConstantBuffer = true;
		desc.isVolatile = true;
		desc.maxVersions = 16u;
		desc.debugName = "PortUnwritten";
		nvrhi::BufferHandle buffer = side->createBuffer(desc);
		nvrhi::BindingSetHandle set = side->createBindingSet(
			nvrhi::BindingSetDesc().addItem(nvrhi::BindingSetItem::ConstantBuffer(2u, buffer)), layout);
		nvrhi::ShaderHandle shader = side->createShader(
			nvrhi::ShaderDesc().setShaderType(nvrhi::ShaderType::Compute), binary.data(), binary.size());
		nvrhi::ComputePipelineHandle pipeline =
			side->createComputePipeline(nvrhi::ComputePipelineDesc().setComputeShader(shader).addBindingLayout(layout));
		if (!layout || !buffer || !set || !pipeline)
		{
			Report.Check(false, "volatile CB check: side device objects created");
			return;
		}
		nvrhi::ComputeState state;
		state.setPipeline(pipeline).addBindingSet(set);
		nvrhi::CommandListHandle list = side->createCommandList();
		list->open();
		list->setComputeState(state);   // the buffer was not written in this list: reported, binding skipped, no dispatch follows
		list->close();
		side->executeCommandList(list);
		side->waitForIdle();
		seenUnwritten = callback.Seen;

		const SPortPassConstants data = compute1;
		list->open();
		list->writeBuffer(buffer, &data, sizeof(data));
		list->setComputeState(state);
		list->dispatch(1u);
		list->close();
		side->executeCommandList(list);
		side->waitForIdle();
		seenWritten = callback.Seen - seenUnwritten;
		side->runGarbageCollection();
	}
	Report.Check(
		seenUnwritten == 1u && seenWritten == 0u && callback.Text.find("PortUnwritten") != std::string::npos,
		"volatile CB provoked: a state whose volatile buffer this list never wrote reports it %u time(s) (\"%s\"), the written one %u",
		seenUnwritten, callback.Text.c_str(), seenWritten);
	device->runGarbageCollection();
}


namespace
{
// Check 6's compute part (CheckNativeIsland says what it checks).
void CheckComputeIsland (SPortContext& Context, CReport& Report)
{
	nvrhi::IDevice* device = Context.Device;
	SPortBindings& bindings = Context.Bindings;
	std::vector<uint8_t> sampleDxil, markerDxil;
	if (!CompilePortShader(Context, L"PortIsland.hlsl", L"CsSample", L"cs_6_6", sampleDxil, Report)
		|| !CompilePortShader(Context, L"PortIsland.hlsl", L"CsMarker", L"cs_6_6", markerDxil, Report))
	{
		return;
	}
	nvrhi::ShaderHandle sampleShader = device->createShader(
		nvrhi::ShaderDesc().setShaderType(nvrhi::ShaderType::Compute), sampleDxil.data(), sampleDxil.size());
	nvrhi::ComputePipelineHandle samplePipeline = device->createComputePipeline(nvrhi::ComputePipelineDesc()
		.setComputeShader(sampleShader)
		.addBindingLayout(bindings.GlobalLayout)
		.addBindingLayout(bindings.BindlessLayout));
	ComPtr<ID3D12RootSignature> rootSignature = CreateEngineRootSignature(Context.NativeDevice, false);
	ComPtr<ID3D12PipelineState> nativeSample, nativeMarker;
	if (rootSignature)
	{
		D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {};
		desc.pRootSignature = rootSignature.Get();
		desc.CS = { sampleDxil.data(), sampleDxil.size() };
		Context.NativeDevice->CreateComputePipelineState(&desc, IID_PPV_ARGS(&nativeSample));
		desc.CS = { markerDxil.data(), markerDxil.size() };
		Context.NativeDevice->CreateComputePipelineState(&desc, IID_PPV_ARGS(&nativeMarker));
	}
	if (!samplePipeline || !nativeSample || !nativeMarker)
	{
		Report.Check(
			false, "native island check: nvrhi pipeline, the engine's compute root signature and native PSOs created");
		return;
	}

	// A 64x64 RGBA8 texture with seven mips of random texels, sampled through its UNORM view, and the outputs of both
	// recordings: [0] as specified, [1] the negative control's.
	constexpr uint32 kThreads = 1024u;
	constexpr uint32 kRecords = kThreads * 8u;
	nvrhi::TextureDesc textureDesc;
	textureDesc.setWidth(64u)
		.setHeight(64u)
		.setMipLevels(7u)
		.setFormat(nvrhi::Format::RGBA8_UNORM)
		.setIsTypeless(true)
		.setInitialState(nvrhi::ResourceStates::ShaderResource)
		.setKeepInitialState(true)
		.setDebugName("IslandTexture");
	nvrhi::TextureHandle texture = device->createTexture(textureDesc);
	enum EOutput : uint32
	{
		Output_Before,
		Output_IslandStatic,
		Output_IslandMarker,
		Output_After,
		Output_SrvOnlyMarker,
		Output_AfterSrvOnly,
		Output_Count
	};
	const char* outputNames[Output_Count] = {
		"IslandBefore", "IslandStatic", "IslandMarker", "IslandAfter", "IslandSrvOnlyMarker", "IslandAfterSrvOnly"
	};
	nvrhi::BufferHandle outputs[2][Output_Count];
	bool bOutputsCreated = true;
	for (uint32 variant = 0u; variant < 2u; ++variant)
	{
		for (uint32 i = 0u; i < Output_Count; ++i)
		{
			const std::string name = std::string(outputNames[i]) + (variant == 0u ? "" : "Negative");
			outputs[variant][i] = CreateUavBuffer(device, kRecords, name.c_str());
			bOutputsCreated = bOutputsCreated && outputs[variant][i];
		}
	}
	if (!texture || !bOutputsCreated)
	{
		Report.Check(false, "native island check: texture and outputs created");
		return;
	}
	{
		nvrhi::CommandListHandle upload = device->createCommandList();
		upload->open();
		for (uint32 mip = 0u; mip < 7u; ++mip)
		{
			const uint32 size = 64u >> mip;
			std::vector<uint8_t> texels(size_t(size) * size * 4u);
			FillRandom(texels, 0x1A2B3C4Du + mip);
			upload->writeTexture(texture, 0u, mip, texels.data(), size_t(size) * 4u, 0u);
		}
		upload->close();
		device->executeCommandList(upload);
		device->waitForIdle();
	}
	device->writeDescriptorTable(
		bindings.Table,
		nvrhi::BindingSetItem::Texture_SRV(PortSlot_IslandTexture, texture, nvrhi::Format::RGBA8_UNORM));
	for (uint32 variant = 0u; variant < 2u; ++variant)
	{
		for (uint32 i = 0u; i < Output_Count; ++i)
		{
			device->writeDescriptorTable(
				bindings.Table,
				nvrhi::BindingSetItem::StructuredBuffer_UAV(
					PortSlot_IslandOutputs + variant * Output_Count + i, outputs[variant][i]));
		}
	}

	const SPortFrameConstants frame = { { 0.375f, 1.75f, -2.25f, 8.0f }, { 501u, 0u, 0u, 0u } };
	const SPortPassConstants pass = { { -0.625f, 3.125f, 4.5f, -9.0f }, { 601u, 0u, 0u, 0u } };
	ID3D12DescriptorHeap* srvHeap =
		Context.D3D12Device->getDescriptorHeap(nvrhi::d3d12::DescriptorHeapType::ShaderResourceView)
			->getShaderVisibleHeap();
	ID3D12DescriptorHeap* samplerHeap =
		Context.D3D12Device->getDescriptorHeap(nvrhi::d3d12::DescriptorHeapType::Sampler)->getShaderVisibleHeap();

	// The whole sequence in one command list, into the outputs of Variant; the negative control (1) skips clearState.
	auto recordSequence = [&] (uint32 Variant) -> bool
	{
		const bool bClearState = Variant == 0u;
		auto shadowFor = [&] (uint32 Output, uint32 (&Out)[16])
		{
			std::memset(Out, 0, sizeof(Out));
			Out[0] = bindings.TableBase + PortSlot_IslandOutputs + Variant * Output_Count + Output;
			Out[1] = bindings.TableBase + PortSlot_IslandTexture;
			Out[2] = kThreads;
		};
		nvrhi::CommandListHandle commandList = device->createCommandList();
		commandList->open();
		commandList->writeBuffer(bindings.FrameConstants, &frame, sizeof(frame));
		commandList->writeBuffer(bindings.ComputePassConstants, &pass, sizeof(pass));
		uint32 values[16];
		shadowFor(Output_Before, values);
		PortDispatch(commandList, bindings, samplePipeline, values, kThreads / 64u);

		nvrhi::d3d12::ICommandList* d3d12List =
			commandList->getNativeObject(nvrhi::ObjectTypes::Nvrhi_D3D12_CommandList);
		ID3D12GraphicsCommandList* native = commandList->getNativeObject(nvrhi::ObjectTypes::D3D12_GraphicsCommandList);
		if (!d3d12List || !native)
		{
			commandList->close();
			return false;
		}
		// The W6 native DispatchRays adapter's root arguments: the compute shadow as 16 root constants, b1 and b2 from
		// getBufferGpuVA, t0 from the TLAS address.
		auto island = [&] (bool bBothHeaps, bool bSample, uint32 MarkerOutput)
		{
			for (uint32 i = 0u; i < Output_Count; ++i)
			{
				commandList->setBufferState(outputs[Variant][i], nvrhi::ResourceStates::UnorderedAccess);
			}
			commandList->commitBarriers();
			ID3D12DescriptorHeap* heaps[2] = { srvHeap, samplerHeap };
			native->SetDescriptorHeaps(bBothHeaps ? 2u : 1u, heaps);
			native->SetComputeRootSignature(rootSignature.Get());
			native->SetComputeRootConstantBufferView(1, d3d12List->getBufferGpuVA(bindings.FrameConstants));
			native->SetComputeRootConstantBufferView(2, d3d12List->getBufferGpuVA(bindings.ComputePassConstants));
			native->SetComputeRootShaderResourceView(3, Context.SceneTlas->getDeviceAddress());
			uint32 islandValues[16];
			if (bSample)
			{
				shadowFor(Output_IslandStatic, islandValues);
				native->SetComputeRoot32BitConstants(0, 16, islandValues, 0);
				native->SetPipelineState(nativeSample.Get());
				native->Dispatch(kThreads / 64u, 1, 1);
			}
			shadowFor(MarkerOutput, islandValues);
			native->SetComputeRoot32BitConstants(0, 16, islandValues, 0);
			native->SetPipelineState(nativeMarker.Get());
			native->Dispatch(kThreads / 64u, 1, 1);
			if (bClearState)
			{
				commandList->clearState();
			}
		};
		island(true, true, Output_IslandMarker);
		shadowFor(Output_After, values);
		PortDispatch(commandList, bindings, samplePipeline, values, kThreads / 64u);
		island(false, false, Output_SrvOnlyMarker);
		shadowFor(Output_AfterSrvOnly, values);
		PortDispatch(commandList, bindings, samplePipeline, values, kThreads / 64u);
		commandList->close();
		device->executeCommandList(commandList);
		device->waitForIdle();
		return true;
	};
	if (!recordSequence(0u) || !recordSequence(1u))
	{
		Report.Check(false, "native island check: the list's native objects");
		return;
	}

	std::vector<float> read[2][Output_Count];
	for (uint32 variant = 0u; variant < 2u; ++variant)
	{
		for (uint32 i = 0u; i < Output_Count; ++i)
		{
			read[variant][i] = ReadFloats(device, outputs[variant][i]);
			if (read[variant][i].size() != size_t(kRecords) * 4u)
			{
				Report.Check(false, "native island check: %s read back (recording %u)", outputNames[i], variant);
				return;
			}
		}
	}
	// Samples (records 0-5 of each thread) and the constants (records 6 and 7).
	auto countDifferent = [&] (const std::vector<float>& A, const std::vector<float>& B, bool bSamples)
	{
		uint32 differ = 0u;
		for (uint32 thread = 0u; thread < kThreads; ++thread)
		{
			for (uint32 record = bSamples ? 0u : 6u; record < (bSamples ? 6u : 8u); ++record)
			{
				const size_t offset = (size_t(thread) * 8u + record) * 4u;
				differ += SameFloat4(&A[offset], &B[offset]) ? 0u : 1u;
			}
		}
		return differ;
	};
	auto countAllDifferent = [&] (const std::vector<float>& A, const std::vector<float>& B)
	{
		return countDifferent(A, B, true) + countDifferent(A, B, false);
	};
	auto countConstantsWrong = [&] (const std::vector<float>& A)
	{
		uint32 wrong = 0u;
		for (uint32 thread = 0u; thread < kThreads; ++thread)
		{
			wrong += SameFloat4(&A[(size_t(thread) * 8u + 6u) * 4u], frame.Scale)
					&& SameFloat4(&A[(size_t(thread) * 8u + 7u) * 4u], pass.Bias)
				? 0u
				: 1u;
		}
		return wrong;
	};
	// Sample records that hold CsMarker's marker (-1, record, thread, -2).
	auto countMarkers = [&] (const std::vector<float>& A)
	{
		uint32 markers = 0u;
		for (uint32 thread = 0u; thread < kThreads; ++thread)
		{
			for (uint32 record = 0u; record < 6u; ++record)
			{
				const float* value = &A[(size_t(thread) * 8u + record) * 4u];
				markers +=
					value[0] == -1.0f && value[1] == float(record) && value[2] == float(thread) && value[3] == -2.0f
						? 1u
						: 0u;
			}
		}
		return markers;
	};
	const std::vector<float> (&specified)[Output_Count] = read[0];
	uint32 nonZero = 0u;
	for (uint32 thread = 0u; thread < kThreads; ++thread)
	{
		for (uint32 record = 0u; record < 6u; ++record)
		{
			const float* sample = &specified[Output_Before][(size_t(thread) * 8u + record) * 4u];
			nonZero += (sample[0] != 0.0f || sample[1] != 0.0f || sample[2] != 0.0f || sample[3] != 0.0f) ? 1u : 0u;
		}
	}
	const uint32 samples = kThreads * 6u;
	const uint32 beforeWrong = countConstantsWrong(specified[Output_Before]);
	const uint32 afterDiffer = countAllDifferent(specified[Output_Before], specified[Output_After]);
	const uint32 srvOnlyDiffer = countAllDifferent(specified[Output_Before], specified[Output_AfterSrvOnly]);
	const uint32 staticDiffer = countDifferent(specified[Output_Before], specified[Output_IslandStatic], true);
	const uint32 islandConstantsWrong = countConstantsWrong(specified[Output_IslandStatic])
		+ countConstantsWrong(specified[Output_IslandMarker]) + countConstantsWrong(specified[Output_SrvOnlyMarker]);
	Report.Check(
		nonZero > samples / 2u && beforeWrong == 0u,
		"native island: the nvrhi dispatch before the island samples through the global set's heap samplers (%u of %u samples non-zero, b1/b2 wrong in %u threads)",
		nonZero, samples, beforeWrong);
	Report.Check(
		islandConstantsWrong == 0u,
		"native island: the island's programs read b1 and b2 at the volatile versions nvrhi wrote, through getBufferGpuVA (%u threads wrong)",
		islandConstantsWrong);
	Report.Check(
		staticDiffer == 0u,
		"native island: the island's static samplers in the engine's root signature sample as the heap samplers: %u of %u samples differ",
		staticDiffer, samples);
	Report.Check(
		afterDiffer == 0u,
		"native island with both heaps, then clearState: the next nvrhi dispatch equals the first, %u of %u records differ",
		afterDiffer, kRecords);
	Report.Check(
		srvOnlyDiffer == 0u,
		"native island with the SRV heap only (today's binders), then clearState: the next nvrhi dispatch equals the first, %u of %u records differ",
		srvOnlyDiffer, kRecords);

	// The negative control: its recording ran (its first dispatch equals the specified one's), and without clearState
	// both later nvrhi dispatches differ, nvrhi's state cache having left the island's marker program bound.
	const uint32 negativeBeforeDiffer = countAllDifferent(specified[Output_Before], read[1][Output_Before]);
	const uint32 negativeAfterDiffer = countAllDifferent(specified[Output_Before], read[1][Output_After]);
	const uint32 negativeSrvOnlyDiffer = countAllDifferent(specified[Output_Before], read[1][Output_AfterSrvOnly]);
	Report.Check(
		negativeBeforeDiffer == 0u && negativeAfterDiffer > 0u && negativeSrvOnlyDiffer > 0u,
		"native island negative control, recorded without clearState: the two later nvrhi dispatches differ in %u and %u of %u records "
		"(%u and %u sample records hold the island's marker; the first dispatch differs in %u)",
		negativeAfterDiffer, negativeSrvOnlyDiffer, kRecords, countMarkers(read[1][Output_After]),
		countMarkers(read[1][Output_AfterSrvOnly]), negativeBeforeDiffer);
	device->runGarbageCollection();
}

// Check 6's graphics part (CheckNativeIsland says what it checks).
void CheckGraphicsIsland (SPortContext& Context, CReport& Report)
{
	nvrhi::IDevice* device = Context.Device;
	SPortBindings& bindings = Context.Bindings;
	std::vector<uint8_t> vsDxil, psDxil, markerDxil;
	if (!CompilePortShader(Context, L"PortConstants.hlsl", L"VsRecord", L"vs_6_6", vsDxil, Report)
		|| !CompilePortShader(Context, L"PortConstants.hlsl", L"PsRecord", L"ps_6_6", psDxil, Report)
		|| !CompilePortShader(Context, L"PortConstants.hlsl", L"PsRecordMarker", L"ps_6_6", markerDxil, Report))
	{
		return;
	}
	nvrhi::ShaderHandle vs = device->createShader(
		nvrhi::ShaderDesc().setShaderType(nvrhi::ShaderType::Vertex), vsDxil.data(), vsDxil.size());
	nvrhi::ShaderHandle ps =
		device->createShader(nvrhi::ShaderDesc().setShaderType(nvrhi::ShaderType::Pixel), psDxil.data(), psDxil.size());
	nvrhi::ComputePipelineHandle compute =
		CreatePortComputePipeline(Context, L"PortConstants.hlsl", L"CsFirst", Report);

	// The nvrhi program through the engine's translation: one RGBA8 target of one pixel, no depth, no vertices.
	SGraphicsPipelineState recordDesc;
	recordDesc.RenderTargetFormats[0] = nvrhi::Format::RGBA8_UNORM;
	recordDesc.RenderTargetCount = 1u;
	nvrhi::GraphicsPipelineDesc graphicsDesc;
	nvrhi::FramebufferInfo framebufferInfo;
	TranslateGraphicsPipeline(recordDesc, graphicsDesc, framebufferInfo);
	graphicsDesc.VS = vs;
	graphicsDesc.PS = ps;
	graphicsDesc.inputLayout = device->createInputLayout(nullptr, 0u, vs);
	graphicsDesc.bindingLayouts = bindings.PipelineLayouts;
	nvrhi::GraphicsPipelineHandle graphics =
		vs && ps ? device->createGraphicsPipeline(graphicsDesc, framebufferInfo) : nullptr;

	// The island's PSOs, as the W6 adapter kept them until W8: the same record program, then the marker, both built as
	// Pipelines.cpp built them on the engine's graphics root signature until W8.
	ComPtr<ID3D12RootSignature> rootSignature = CreateEngineRootSignature(Context.NativeDevice, true);
	STodayGraphicsDesc todayDesc;
	todayDesc.RenderTargetFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	todayDesc.RenderTargetCount = 1u;
	ComPtr<ID3D12PipelineState> nativeRecord, nativeMarker;
	if (rootSignature)
	{
		nativeRecord =
			CreateTodayGraphicsPipeline(Context.NativeDevice, rootSignature.Get(), todayDesc, vsDxil, psDxil);
		nativeMarker =
			CreateTodayGraphicsPipeline(Context.NativeDevice, rootSignature.Get(), todayDesc, vsDxil, markerDxil);
	}

	// The target, its framebuffer and the island's RTV (CCpuDescriptorHeap's), and one records buffer per recording.
	nvrhi::TextureDesc targetDesc;
	targetDesc.setWidth(1u)
		.setHeight(1u)
		.setFormat(nvrhi::Format::RGBA8_UNORM)
		.setIsRenderTarget(true)
		.setInitialState(nvrhi::ResourceStates::RenderTarget)
		.setKeepInitialState(true)
		.setDebugName("IslandTarget");
	nvrhi::TextureHandle target = device->createTexture(targetDesc);
	nvrhi::FramebufferHandle framebuffer =
		target ? device->createFramebuffer(nvrhi::FramebufferDesc().addColorAttachment(target)) : nullptr;
	ComPtr<ID3D12DescriptorHeap> rtvHeap;
	D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc = {};
	rtvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
	rtvHeapDesc.NumDescriptors = 1u;
	Context.NativeDevice->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap));
	constexpr uint32 kIslandRecords = 5u;
	nvrhi::BufferHandle records[2] = {
		CreateUavBuffer(device, kIslandRecords * 3u, "IslandRecords"),
		CreateUavBuffer(device, kIslandRecords * 3u, "IslandRecordsNegative")
	};
	if (!compute || !graphics || !nativeRecord || !nativeMarker || !framebuffer || !rtvHeap || !records[0]
		|| !records[1])
	{
		Report.Check(false, "graphics island check: programs, pipelines, native PSOs, target and records created");
		return;
	}
	D3D12_RENDER_TARGET_VIEW_DESC rtvDesc = {};
	rtvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
	const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
	Context.NativeDevice->CreateRenderTargetView(
		target->getNativeObject(nvrhi::ObjectTypes::D3D12_Resource), &rtvDesc, rtv);
	for (uint32 variant = 0u; variant < 2u; ++variant)
	{
		device->writeDescriptorTable(
			bindings.Table,
			nvrhi::BindingSetItem::StructuredBuffer_UAV(PortSlot_IslandRecords + variant, records[variant]));
	}

	const SPortFrameConstants frame = { { 2.5f, -0.5f, 0.25f, 6.0f }, { 701u, 0u, 0u, 0u } };
	const SPortPassConstants compute1 = { { 60.0f, 61.0f, 62.0f, 63.0f }, { 801u, 0u, 0u, 0u } };
	const SPortPassConstants graphics1 = { { 70.0f, 71.0f, 72.0f, 73.0f }, { 901u, 0u, 0u, 0u } };
	const SPortPassConstants graphics2 = { { 80.0f, 81.0f, 82.0f, 83.0f }, { 902u, 0u, 0u, 0u } };
	ID3D12DescriptorHeap* heaps[2] = {
		Context.D3D12Device->getDescriptorHeap(nvrhi::d3d12::DescriptorHeapType::ShaderResourceView)
			->getShaderVisibleHeap(),
		Context.D3D12Device->getDescriptorHeap(nvrhi::d3d12::DescriptorHeapType::Sampler)->getShaderVisibleHeap()
	};
	const D3D12_VIEWPORT viewport = { 0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f };
	const D3D12_RECT scissor = { 0, 0, 1, 1 };
	nvrhi::GraphicsState graphicsState;
	graphicsState.setPipeline(graphics)
		.setFramebuffer(framebuffer)
		.setViewport(nvrhi::ViewportState().addViewportAndScissorRect(nvrhi::Viewport(1.0f, 1.0f)));
	graphicsState.bindings = { bindings.GraphicsSet, bindings.Table };

	// The whole sequence in one command list, into the records of Variant; the negative control (1) skips clearState.
	auto recordSequence = [&] (uint32 Variant) -> bool
	{
		const uint32 recordsIndex = bindings.TableBase + PortSlot_IslandRecords + Variant;
		auto shadow = [&] (uint32 Record, uint32 (&Out)[16])
		{
			std::memset(Out, 0, sizeof(Out));
			Out[0] = recordsIndex;
			Out[1] = Record;
			const float tag = float(Record);
			std::memcpy(&Out[2], &tag, sizeof(tag));
		};
		uint32 values[16];
		nvrhi::CommandListHandle commandList = device->createCommandList();
		commandList->open();
		commandList->writeBuffer(bindings.FrameConstants, &frame, sizeof(frame));
		commandList->writeBuffer(bindings.ComputePassConstants, &compute1, sizeof(compute1));
		commandList->writeBuffer(bindings.GraphicsPassConstants, &graphics1, sizeof(graphics1));
		shadow(0u, values);
		commandList->setGraphicsState(graphicsState);
		commandList->setPushConstants(values, sizeof(values));
		commandList->draw(nvrhi::DrawArguments().setVertexCount(3u));

		nvrhi::d3d12::ICommandList* d3d12List =
			commandList->getNativeObject(nvrhi::ObjectTypes::Nvrhi_D3D12_CommandList);
		ID3D12GraphicsCommandList* native = commandList->getNativeObject(nvrhi::ObjectTypes::D3D12_GraphicsCommandList);
		if (!d3d12List || !native)
		{
			commandList->close();
			return false;
		}
		// The W6 adapter's BindGraphicsNative, until W8: nvrhi's heaps, the engine's graphics root signature, b1 and
		// graphics b2 from getBufferGpuVA, t0 from the TLAS address.
		native->SetDescriptorHeaps(2u, heaps);
		native->SetGraphicsRootSignature(rootSignature.Get());
		native->SetGraphicsRootConstantBufferView(1, d3d12List->getBufferGpuVA(bindings.FrameConstants));
		native->SetGraphicsRootConstantBufferView(2, d3d12List->getBufferGpuVA(bindings.GraphicsPassConstants));
		native->SetGraphicsRootShaderResourceView(3, Context.SceneTlas->getDeviceAddress());
		// PushGraphicsPassConstantsNative: writeBuffer, then SetGraphicsRootConstantBufferView at the new version.
		commandList->writeBuffer(bindings.GraphicsPassConstants, &graphics2, sizeof(graphics2));
		native->SetGraphicsRootConstantBufferView(2, d3d12List->getBufferGpuVA(bindings.GraphicsPassConstants));
		native->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
		native->RSSetViewports(1, &viewport);
		native->RSSetScissorRects(1, &scissor);
		native->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		shadow(1u, values);
		native->SetGraphicsRoot32BitConstants(0, 16, values, 0);
		native->SetPipelineState(nativeRecord.Get());
		native->DrawInstanced(3, 1, 0, 0);
		shadow(2u, values);
		native->SetGraphicsRoot32BitConstants(0, 16, values, 0);
		native->SetPipelineState(nativeMarker.Get());
		native->DrawInstanced(3, 1, 0, 0);
		if (Variant == 0u)
		{
			commandList->clearState();
		}
		// The next nvrhi draw, with the state of the first, and a dispatch.
		shadow(3u, values);
		commandList->setGraphicsState(graphicsState);
		commandList->setPushConstants(values, sizeof(values));
		commandList->draw(nvrhi::DrawArguments().setVertexCount(3u));
		shadow(4u, values);
		PortDispatch(commandList, bindings, compute, values, 1u);
		commandList->close();
		device->executeCommandList(commandList);
		device->waitForIdle();
		return true;
	};
	if (!recordSequence(0u) || !recordSequence(1u))
	{
		Report.Check(false, "graphics island check: the list's native objects");
		return;
	}

	struct SExpected
	{
		const SPortPassConstants* Pass;
		float Kind;   // PsRecord 4, PsRecordMarker 5, CsFirst 1
		const char* What;
	};
	const SExpected expected[kIslandRecords] = {
		{ &graphics1, 4.0f, "the nvrhi draw before the island" },
		{ &graphics2, 4.0f, "the island's draw, at the b2 version written inside the island" },
		{ &graphics2, 5.0f, "the island's marker draw" },
		{ &graphics2, 4.0f, "the nvrhi draw after clearState, at the version written inside the island" },
		{
			&compute1, 1.0f, "the nvrhi dispatch after the island, at compute b2, which the graphics write did not move"
		},
	};
	std::vector<float> read[2] = { ReadFloats(device, records[0]), ReadFloats(device, records[1]) };
	if (read[0].size() != size_t(kIslandRecords) * 12u || read[1].size() != size_t(kIslandRecords) * 12u)
	{
		Report.Check(false, "graphics island check: records read back");
		return;
	}
	auto readAs =
		[&] (const std::vector<float>& Values, uint32 Record, const SExpected& Expect, char* Text, size_t Size)
	{
		const float* frameRead = &Values[size_t(Record) * 12u];
		const float* passRead = frameRead + 4u;
		const float* tags = frameRead + 8u;
		uint32 frameTag, passTag;
		std::memcpy(&frameTag, &tags[2], sizeof(frameTag));
		std::memcpy(&passTag, &tags[3], sizeof(passTag));
		std::snprintf(Text, Size, "b1 tag %u, b2 tag %u, kind %g", frameTag, passTag, tags[1]);
		return SameFloat4(frameRead, frame.Scale) && SameFloat4(passRead, Expect.Pass->Bias) && tags[0] == float(Record)
			&& tags[1] == Expect.Kind && frameTag == frame.Tags[0] && passTag == Expect.Pass->Tags[0];
	};
	uint32 right = 0u;
	std::string texts;
	for (uint32 record = 0u; record < kIslandRecords; ++record)
	{
		char text[96];
		const bool bRight = readAs(read[0], record, expected[record], text, sizeof(text));
		right += bRight ? 1u : 0u;
		if (!bRight)
		{
			Report.Info("graphics island record %u, %s: read %s", record, expected[record].What, text);
		}
		texts += std::string(record == 0u ? "" : "; ") + text;
	}
	Report.Check(
		right == kIslandRecords,
		"graphics island (BindGraphicsNative, PushGraphicsPassConstantsNative inside it, clearState): %u of %u records read what they must (%s)",
		right, kIslandRecords, texts.c_str());

	// The negative control: its recording ran (the first draw read what it must), and without clearState the next nvrhi
	// draw is not what it must be: nvrhi's state cache left the island's marker PSO bound.
	char firstText[96], afterText[96];
	const bool bNegativeFirst = readAs(read[1], 0u, expected[0], firstText, sizeof(firstText));
	const bool bNegativeAfter = readAs(read[1], 3u, expected[3], afterText, sizeof(afterText));
	Report.Check(
		bNegativeFirst && !bNegativeAfter,
		"graphics island negative control, recorded without clearState: the nvrhi draw after the island reads %s, where kind 4 at "
		"b2 tag %u is right (the first draw read %s)",
		afterText, graphics2.Tags[0], firstText);
	device->runGarbageCollection();
}
}


// Check 6, the W6-W8 interim pattern: passes that were not ported yet recorded natively inside the frame list, and the
// next nvrhi state set was preceded by clearState() (the engine's lines, until W8). Each part is recorded twice, each
// time in a command list and into outputs of its own: as specified, and without clearState, the negative control,
// which must differ. The stale state stays inside the negative control's own list, because close() clears nvrhi's
// state cache (d3d12-commandlist.cpp:336), and the islands' last programs read no texture or sampler, so the stale
// bindings cannot fault the device.
// - Compute: an nvrhi dispatch that samples through the six heap samplers of the global set (CsSample); a native island
//   with the engine's compute root signature (static samplers) and the W6 native DispatchRays adapter's root arguments,
//   b1 and b2 at the volatile versions nvrhi wrote (getBufferGpuVA on the list's nvrhi::d3d12::ICommandList, N14),
//   running the same program and then another one (CsMarker); clearState(); the nvrhi dispatch again. Then a second
//   island that binds only the SRV heap, as today's binders do, which leaves nvrhi's sampler heap unbound for clearState
//   to restore. Every nvrhi dispatch must equal the first bit for bit, and the island's static samples must equal the
//   heap samples (R1).
// - Graphics, the W6 native graphics adapter's pattern, until W8 (Port-Brief.md 4.7): an nvrhi draw; an island with
//   BindGraphicsNative (both heaps, the engine's graphics root signature, b1, b2, t0) and PushGraphicsPassConstantsNative
//   (writeBuffer of graphics b2 inside the island, then SetGraphicsRootConstantBufferView at its new version), drawing
//   the record program and then a marker; clearState(); an nvrhi draw, which must read the version written inside the
//   island, and an nvrhi dispatch, whose compute b2 that write must not move.
void CheckNativeIsland (SPortContext& Context, CReport& Report)
{
	CheckComputeIsland(Context, Report);
	CheckGraphicsIsland(Context, Report);
}

// Check 7 (Q2, R29). On side devices whose SRV heap is the engine's (131072), created and used in the engine's order:
// - the bindless table is the heap's first allocation: base 0 after resizeDescriptorTable(65536) (createDescriptorTable
//   alone allocates nothing, d3d12-resource-bindings.cpp:381-389);
// - with every one of its slots written, the global sets of both kinds for two TLAS objects, 1024 more sets created and
//   released, and the clear UAVs of a ten-mip texture, the heap never grows: the same ID3D12DescriptorHeap, the same
//   GPU handles, 131072 descriptors;
// - a slot written straight into the shader-visible heap, as imgui_impl_dx12 writes its font atlas in W2-W10, stays
//   intact through all those writeDescriptorTable calls, which copy one descriptor each (:905); nvrhi's CPU heap holds a
//   decoy for that slot, so a copy from the CPU heap would show.
// Negative controls: a binding set created before the table moves the table off base 0; and with a heap of 65536 the
// first descriptor past the table grows the heap, which copies the CPU heap only (d3d12-descriptor-heap.cpp:85-119),
// so the directly written slot reads the decoy.
void CheckBindlessTable (SPortContext& Context, CReport& Report)
{
	Context.Device->waitForIdle();
	std::vector<uint8_t> readDxil;
	if (!CompilePortShader(Context, L"PortTable.hlsl", L"CsReadSlots", L"cs_6_6", readDxil, Report))
	{
		return;
	}
	constexpr uint32 kTableCapacity = 65536u;
	constexpr uint32 kSlotDirect = 4097u;
	constexpr uint32 kSlotNeighbour = 4098u;
	constexpr uint32 kSlotOutput = 4096u;

	// One device's table, the direct slot and the reading dispatch; the load in between is the caller's.
	struct STableRun
	{
		nvrhi::DeviceHandle Device;
		nvrhi::d3d12::IDescriptorHeap* Heap = nullptr;
		nvrhi::BindingLayoutHandle BindlessLayout;
		nvrhi::BindingLayoutHandle PushLayout;
		nvrhi::DescriptorTableHandle Table;
		nvrhi::ComputePipelineHandle Pipeline;
		nvrhi::TextureHandle Direct, Neighbour, Decoy;
		nvrhi::BufferHandle Output;
		uint32 Base = ~0u;
		// The shader-visible heap right after device creation, referenced: Grow releases the old heap before it creates the
		// new one (d3d12-descriptor-heap.cpp:35-36, 85-119), so without a reference the new heap can get the old one's
		// address and a pointer comparison would miss the growth.
		ComPtr<ID3D12DescriptorHeap> InitialHeap;
		UINT64 InitialGpuStart = 0u;
	};
	auto begin = [&] (STableRun& Run, uint32 HeapSize, bool bSetFirst) -> bool
	{
		Run.Device = CreateSideDevice(Context, HeapSize, &GetMessageCallback());
		if (!Run.Device)
		{
			return false;
		}
		nvrhi::d3d12::IDevice* d3d12 = Run.Device->getNativeObject(nvrhi::ObjectTypes::Nvrhi_D3D12_Device);
		Run.Heap = d3d12 ? d3d12->getDescriptorHeap(nvrhi::d3d12::DescriptorHeapType::ShaderResourceView) : nullptr;
		if (!Run.Heap)
		{
			return false;
		}
		Run.InitialHeap = Run.Heap->getShaderVisibleHeap();
		Run.InitialGpuStart = Run.Heap->getGpuHandle(0u).ptr;
		nvrhi::BufferHandle early;
		nvrhi::BindingLayoutHandle earlyLayout;
		nvrhi::BindingSetHandle earlySet;
		if (bSetFirst)
		{
			// The negative control: something takes a descriptor of the heap before the table.
			earlyLayout = Run.Device->createBindingLayout(nvrhi::BindingLayoutDesc()
				.setVisibility(nvrhi::ShaderType::All)
				.addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(0u)));
			early = Run.Device->createBuffer(nvrhi::BufferDesc()
				.setByteSize(64u)
				.setStructStride(16u)
				.setDebugName("EarlyBuffer")
				.setInitialState(nvrhi::ResourceStates::ShaderResource)
				.setKeepInitialState(true));
			earlySet = Run.Device->createBindingSet(
				nvrhi::BindingSetDesc().addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(0u, early)), earlyLayout);
		}
		// CBindlessTable::Init: the layout, the table, the resize, the base.
		Run.BindlessLayout = CreatePortBindlessLayout(Run.Device, kTableCapacity);
		Run.Table = Run.Device->createDescriptorTable(Run.BindlessLayout);
		if (!Run.Table)
		{
			return false;
		}
		Run.Device->resizeDescriptorTable(Run.Table, kTableCapacity, false);
		Run.Base = Run.Table->getFirstDescriptorIndexInHeap();
		if (bSetFirst)
		{
			return true;
		}
		Run.PushLayout = Run.Device->createBindingLayout(
			nvrhi::BindingLayoutDesc()
				.setVisibility(nvrhi::ShaderType::All)
				.addItem(nvrhi::BindingLayoutItem::PushConstants(0u, sizeof(STablePush))));
		nvrhi::ShaderHandle shader = Run.Device->createShader(
			nvrhi::ShaderDesc().setShaderType(nvrhi::ShaderType::Compute), readDxil.data(), readDxil.size());
		Run.Pipeline = Run.Device->createComputePipeline(nvrhi::ComputePipelineDesc()
			.setComputeShader(shader)
			.addBindingLayout(Run.PushLayout)
			.addBindingLayout(Run.BindlessLayout));
		Run.Output = CreateUavBuffer(Run.Device, 128u, "TableOutput");
		nvrhi::CommandListHandle upload = Run.Device->createCommandList();
		upload->open();
		Run.Direct = CreatePatternTexture(Run.Device, upload, 0u, "DirectSlotTexture");
		Run.Neighbour = CreatePatternTexture(Run.Device, upload, 1u, "NeighbourSlotTexture");
		Run.Decoy = CreatePatternTexture(Run.Device, upload, 2u, "DecoyTexture");
		upload->close();
		Run.Device->executeCommandList(upload);
		Run.Device->waitForIdle();
		if (!Run.Pipeline || !Run.Output || !Run.Direct || !Run.Neighbour || !Run.Decoy)
		{
			return false;
		}
		// nvrhi's CPU heap gets the decoy for the direct slot; the shader-visible heap gets ImGui's view on top of it.
		Run.Device->writeDescriptorTable(Run.Table, nvrhi::BindingSetItem::Texture_SRV(kSlotDirect, Run.Decoy));
		D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
		srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srv.Texture2D.MipLevels = 1u;
		Context.NativeDevice->CreateShaderResourceView(
			Run.Direct->getNativeObject(nvrhi::ObjectTypes::D3D12_Resource), &srv,
			Run.Heap->getCpuHandleShaderVisible(Run.Base + kSlotDirect));
		Run.Device->writeDescriptorTable(Run.Table, nvrhi::BindingSetItem::Texture_SRV(kSlotNeighbour, Run.Neighbour));
		Run.Device->writeDescriptorTable(
			Run.Table, nvrhi::BindingSetItem::StructuredBuffer_UAV(kSlotOutput, Run.Output));
		return true;
	};
	auto readSlots = [&] (STableRun& Run, uint32& OutDirectWrong, uint32& OutNeighbourWrong, uint32& OutDecoyWrong)
	{
		nvrhi::BindingSetHandle pushSet = Run.Device->createBindingSet(
			nvrhi::BindingSetDesc().addItem(nvrhi::BindingSetItem::PushConstants(0u, sizeof(STablePush))),
			Run.PushLayout);
		const STablePush push = { Run.Base + kSlotDirect, Run.Base + kSlotNeighbour, Run.Base + kSlotOutput, 0u };
		nvrhi::CommandListHandle commandList = Run.Device->createCommandList();
		commandList->open();
		nvrhi::ComputeState state;
		state.setPipeline(Run.Pipeline).addBindingSet(pushSet).addBindingSet(Run.Table);
		commandList->setComputeState(state);
		commandList->setPushConstants(&push, sizeof(push));
		commandList->dispatch(1u);
		commandList->close();
		Run.Device->executeCommandList(commandList);
		Run.Device->waitForIdle();
		const std::vector<float> output = ReadFloats(Run.Device, Run.Output);
		OutDirectWrong = CountPatternMismatches(output, 0u, 0u);
		OutNeighbourWrong = CountPatternMismatches(output, 64u, 1u);
		OutDecoyWrong = CountPatternMismatches(output, 0u, 2u);
	};

	// 1. The engine's order.
	{
		STableRun run;
		if (!begin(run, 131072u, false))
		{
			Report.Check(false, "bindless table check: side device, table, textures and the direct slot");
			return;
		}
		Report.Check(
			run.Base == 0u && run.Table->getCapacity() == kTableCapacity,
			"bindless table created first: resizeDescriptorTable(%u) puts it at heap index %u", kTableCapacity,
			run.Base);

		// Every other slot written through writeDescriptorTable.
		nvrhi::BufferHandle filler = run.Device->createBuffer(nvrhi::BufferDesc()
			.setByteSize(64u)
			.setStructStride(16u)
			.setDebugName("TableFiller")
			.setInitialState(nvrhi::ResourceStates::ShaderResource)
			.setKeepInitialState(true));
		uint32 writesFailed = 0u, writes = 0u;
		for (uint32 slot = 0u; slot < kTableCapacity; ++slot)
		{
			if (slot == kSlotDirect || slot == kSlotNeighbour || slot == kSlotOutput)
			{
				continue;
			}
			writesFailed +=
				run.Device->writeDescriptorTable(run.Table, nvrhi::BindingSetItem::StructuredBuffer_SRV(slot, filler))
					? 0u
					: 1u;
			++writes;
		}
		writesFailed += run.Device->writeDescriptorTable(
			run.Table, nvrhi::BindingSetItem::Texture_SRV(kSlotNeighbour, run.Neighbour))
			? 0u
			: 1u;
		writesFailed += run.Device->writeDescriptorTable(
			run.Table, nvrhi::BindingSetItem::StructuredBuffer_UAV(kSlotOutput, run.Output))
			? 0u
			: 1u;
		writes += 2u;

		// The rest of the end state's heap users: CGlobalBindings' sets for both kinds and two TLAS objects, a burst of
		// other sets (released again, as a replaced TLAS's sets are), the clear UAVs of a ten-mip UAV texture.
		SPortBindings global;
		global.GlobalLayout = CreatePortGlobalLayout(run.Device);
		for (uint32 i = 0u; i < 6u; ++i)
		{
			global.Samplers[i] = run.Device->createSampler(MakePortSamplerDesc(i));
		}
		auto makeConstants = [&] (uint32 ByteSize, const char* Name)
		{
			nvrhi::BufferDesc desc;
			desc.byteSize = ByteSize;
			desc.isConstantBuffer = true;
			desc.isVolatile = true;
			desc.maxVersions = 64u;
			desc.debugName = Name;
			return run.Device->createBuffer(desc);
		};
		global.FrameConstants = makeConstants(SPortBindings::FrameConstantBytes, "TableFrameConstants");
		nvrhi::BufferHandle computePass = makeConstants(SPortBindings::PassConstantBytes, "TableComputePass");
		nvrhi::BufferHandle graphicsPass = makeConstants(SPortBindings::PassConstantBytes, "TableGraphicsPass");
		nvrhi::rt::AccelStructHandle tlas[2] = {
			run.Device->createAccelStruct(
				nvrhi::rt::AccelStructDesc().setTopLevelMaxInstances(256u).setDebugName("TableTlas0")),
			run.Device->createAccelStruct(
				nvrhi::rt::AccelStructDesc().setTopLevelMaxInstances(256u).setDebugName("TableTlas1")),
		};
		std::vector<nvrhi::BindingSetHandle> sets;
		for (uint32 i = 0u; i < 2u; ++i)
		{
			sets.push_back(CreatePortGlobalSet(run.Device, global, computePass, tlas[i]));
			sets.push_back(CreatePortGlobalSet(run.Device, global, graphicsPass, tlas[i]));
		}
		nvrhi::BindingLayoutHandle churnLayout = run.Device->createBindingLayout(nvrhi::BindingLayoutDesc()
			.setVisibility(nvrhi::ShaderType::All)
			.addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(0u)));
		std::vector<nvrhi::BindingSetHandle> churn;
		for (uint32 i = 0u; i < 1024u; ++i)
		{
			churn.push_back(run.Device->createBindingSet(
				nvrhi::BindingSetDesc().addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(0u, filler)), churnLayout));
		}
		uint32 setsMissing = 0u;
		for (const nvrhi::BindingSetHandle& set : sets)
		{
			setsMissing += set ? 0u : 1u;
		}
		for (const nvrhi::BindingSetHandle& set : churn)
		{
			setsMissing += set ? 0u : 1u;
		}
		churn.clear();
		nvrhi::TextureHandle uavTexture = run.Device->createTexture(nvrhi::TextureDesc()
			.setWidth(512u)
			.setHeight(512u)
			.setMipLevels(10u)
			.setFormat(nvrhi::Format::R32_FLOAT)
			.setIsUAV(true)
			.setInitialState(nvrhi::ResourceStates::UnorderedAccess)
			.setKeepInitialState(true)
			.setDebugName("TableClearTarget"));
		{
			nvrhi::CommandListHandle clear = run.Device->createCommandList();
			clear->open();
			clear->clearTextureFloat(uavTexture, nvrhi::AllSubresources, nvrhi::Color(0.5f));
			clear->close();
			run.Device->executeCommandList(clear);
			run.Device->waitForIdle();
		}

		ID3D12DescriptorHeap* heapAfter = run.Heap->getShaderVisibleHeap();
		const UINT heapSize = heapAfter ? heapAfter->GetDesc().NumDescriptors : 0u;
		const bool bSameHandles = run.Heap->getGpuHandle(0u).ptr == run.InitialGpuStart;
		Report.Check(
			heapAfter == run.InitialHeap.Get() && bSameHandles && heapSize == 131072u && writesFailed == 0u
				&& setsMissing == 0u && uavTexture,
			"bindless table: the heap of 131072 does not grow with %u slot writes, 4 global sets, 1024 more sets and 10 clear UAVs "
			"(same heap as at device creation: %s, same GPU handles: %s, %u descriptors, %u writes failed)",
			writes, heapAfter == run.InitialHeap.Get() ? "yes" : "no", bSameHandles ? "yes" : "no", heapSize,
			writesFailed);

		uint32 directWrong = 0u, neighbourWrong = 0u, decoyWrong = 0u;
		readSlots(run, directWrong, neighbourWrong, decoyWrong);
		Report.Check(
			directWrong == 0u && neighbourWrong == 0u,
			"bindless table: the slot written into the shader-visible heap (ImGui) is intact after %u writeDescriptorTable calls: %u of 64 texels "
			"wrong (%u read the CPU heap's decoy instead); its neighbour %u wrong",
			writes, directWrong, 64u - decoyWrong, neighbourWrong);
		sets.clear();
		run.Device->waitForIdle();
		run.Device->runGarbageCollection();
	}

	// 2. Negative control: a set before the table.
	{
		STableRun run;
		const bool bCreated = begin(run, 131072u, true);
		Report.Check(
			bCreated && run.Base != 0u && run.Base != ~0u,
			"bindless table negative control: a binding set created before the table puts the table at heap index %u",
			run.Base);
		if (run.Device)
		{
			run.Device->waitForIdle();
			run.Device->runGarbageCollection();
		}
	}

	// 3. Negative control: a heap of 65536 has no room past the table, so the next descriptor grows it.
	{
		STableRun run;
		if (!begin(run, kTableCapacity, false) || run.Base != 0u)
		{
			Report.Check(
				false, "bindless table negative control: side device with a heap of %u and its table at 0",
				kTableCapacity);
			return;
		}
		const bool bUnchangedBefore = run.Heap->getShaderVisibleHeap() == run.InitialHeap.Get();
		nvrhi::BindingLayoutHandle layout = run.Device->createBindingLayout(nvrhi::BindingLayoutDesc()
			.setVisibility(nvrhi::ShaderType::All)
			.addItem(nvrhi::BindingLayoutItem::StructuredBuffer_SRV(0u)));
		nvrhi::BufferHandle buffer = run.Device->createBuffer(nvrhi::BufferDesc()
			.setByteSize(64u)
			.setStructStride(16u)
			.setDebugName("GrowBuffer")
			.setInitialState(nvrhi::ResourceStates::ShaderResource)
			.setKeepInitialState(true));
		nvrhi::BindingSetHandle set = run.Device->createBindingSet(
			nvrhi::BindingSetDesc().addItem(nvrhi::BindingSetItem::StructuredBuffer_SRV(0u, buffer)), layout);
		ID3D12DescriptorHeap* heapAfter = run.Heap->getShaderVisibleHeap();
		const UINT heapSize = heapAfter ? heapAfter->GetDesc().NumDescriptors : 0u;
		// The old heap is still referenced, so the new one cannot reuse its descriptors: its GPU handles must move.
		const bool bHandlesMoved = run.Heap->getGpuHandle(0u).ptr != run.InitialGpuStart;
		uint32 directWrong = 0u, neighbourWrong = 0u, decoyWrong = 0u;
		readSlots(run, directWrong, neighbourWrong, decoyWrong);
		Report.Check(
			set && bUnchangedBefore && heapAfter != run.InitialHeap.Get() && bHandlesMoved && heapSize > kTableCapacity
				&& directWrong == 64u && decoyWrong == 0u && neighbourWrong == 0u,
			"bindless table negative control: with a heap of %u the next set grows it to %u (new heap: %s, GPU handles moved: %s), and the "
			"directly written slot reads the CPU heap's decoy in %u of 64 texels (neighbour %u wrong)",
			kTableCapacity, heapSize, heapAfter != run.InitialHeap.Get() ? "yes" : "no", bHandlesMoved ? "yes" : "no",
			64u - decoyWrong, neighbourWrong);
		run.Device->waitForIdle();
		run.Device->runGarbageCollection();
	}
}
}
