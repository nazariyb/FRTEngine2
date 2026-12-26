// The backend-independent checks: the engine's root layout and directly indexed bindless, a ray
// tracing pipeline with and without SER, inline ray queries, timer queries. Every check reads its
// result back and compares it on the CPU.
#include "Spike.h"

#include <algorithm>
#include <cmath>
#include <cstring>


namespace spike
{
namespace
{
constexpr uint32_t kElementCount = 256u;
constexpr uint32_t kImageWidth = 128u;
constexpr uint32_t kImageHeight = 96u;
constexpr uint32_t kTableSize = 16u;

// Bindless table slots. The interop checks use the slots after these.
constexpr uint32_t kSlotInput = 0u;
constexpr uint32_t kSlotOutput = 1u;
constexpr uint32_t kSlotRayTracing = 2u;
constexpr uint32_t kSlotRayTracingSer = 3u;
constexpr uint32_t kSlotRayQuery = 4u;


struct SPushConstants
{
	uint32_t TableBase;
	uint32_t InputSlot;
	uint32_t OutputSlot;
	uint32_t Count;
	uint32_t Height;
	uint32_t Pad[3];
};


static_assert(sizeof(SPushConstants) == 32u);


struct SConstants
{
	float Value;
	float Pad[3];
};


constexpr float kFrameScale = 3.0f;
constexpr float kPassBias = 0.5f;

nvrhi::BufferHandle CreateStructured (
	nvrhi::IDevice* Device,
	uint32_t Count,
	uint32_t Stride,
	bool bUav,
	const char* Name)
{
	nvrhi::BufferDesc desc;
	desc.byteSize = uint64_t(Count) * Stride;
	desc.structStride = Stride;
	desc.canHaveUAVs = bUav;
	desc.debugName = Name;
	desc.initialState = bUav ? nvrhi::ResourceStates::UnorderedAccess : nvrhi::ResourceStates::ShaderResource;
	desc.keepInitialState = true;
	return Device->createBuffer(desc);
}

nvrhi::BufferHandle CreateVolatileConstants (nvrhi::IDevice* Device, const char* Name)
{
	nvrhi::BufferDesc desc;
	desc.byteSize = sizeof(SConstants);
	desc.isConstantBuffer = true;
	desc.isVolatile = true;
	desc.maxVersions = 16u;
	desc.debugName = Name;
	return Device->createBuffer(desc);
}

void ExecuteAndWait (nvrhi::IDevice* Device, nvrhi::ICommandList* CommandList)
{
	Device->executeCommandList(CommandList);
	Device->waitForIdle();
	Device->runGarbageCollection();
}

// Writes the two root CBVs: each command list must write a volatile buffer before using it.
void WriteFrameConstants (nvrhi::ICommandList* CommandList, STestScene& Scene)
{
	const SConstants frame = { kFrameScale, {} };
	const SConstants pass = { kPassBias, {} };
	CommandList->writeBuffer(Scene.FrameConstants, &frame, sizeof(frame));
	CommandList->writeBuffer(Scene.PassConstants, &pass, sizeof(pass));
}

SPushConstants MakePush (STestScene& Scene, uint32_t InputSlot, uint32_t OutputSlot, uint32_t Count, uint32_t Height)
{
	SPushConstants push = {};
	push.TableBase = Scene.Table->getFirstDescriptorIndexInHeap();
	push.InputSlot = InputSlot;
	push.OutputSlot = OutputSlot;
	push.Count = Count;
	push.Height = Height;
	return push;
}

nvrhi::ShaderHandle CreateShader (
	const STestOptions& Options,
	const SShaderSource& Source,
	nvrhi::ShaderType Type,
	CReport& Report)
{
	std::vector<uint8_t> binary;
	std::string errors;
	if (!CompileShader(Options.Backend, Options.ShaderDir, Source, binary, errors))
	{
		Report.Check(false, "compile %ls (%ls): %s", Source.File, Source.Profile, errors.c_str());
		return nullptr;
	}
	nvrhi::ShaderDesc desc;
	desc.setShaderType(Type);
	desc.setEntryName("main");
	return Options.Device->createShader(desc, binary.data(), binary.size());
}

// ---- The expected image -------------------------------------------------------------------

// Signed distance from (X, Y) to the inside of the triangle (-0.4,-0.4) (0.4,-0.4) (0,0.4).
float TriangleDistance (float X, float Y)
{
	const float ax[3] = { -0.4f, 0.4f, 0.0f };
	const float ay[3] = { -0.4f, -0.4f, 0.4f };
	float distance = 1e9f;
	for (int i = 0; i < 3; ++i)
	{
		const int j = (i + 1) % 3;
		const float ex = ax[j] - ax[i];
		const float ey = ay[j] - ay[i];
		const float cross = ex * (Y - ay[i]) - ey * (X - ax[i]);
		distance = std::min(distance, cross / std::sqrt(ex * ex + ey * ey));
	}
	return distance;
}

// The expected value of a pixel, or 0 where it lies within two pixels of a triangle's edge.
uint32_t ExpectedPixel (uint32_t X, uint32_t Y)
{
	const float pixelX = 2.0f / kImageWidth;
	const float pixelY = 2.0f / kImageHeight;
	const float margin = 2.0f * std::max(pixelX, pixelY);
	const float x = (X + 0.5f) * pixelX - 1.0f;
	const float y = (Y + 0.5f) * pixelY - 1.0f;
	const float offsets[2] = { -0.5f, 0.5f };
	bool bNearEdge = false;
	for (uint32_t i = 0u; i < 2u; ++i)
	{
		const float distance = TriangleDistance(x - offsets[i], y);
		if (distance > margin)
		{
			return 2u + i;
		}
		bNearEdge = bNearEdge || distance > -margin;
	}
	return bNearEdge ? 0u : 1u;
}

bool CheckImage (const std::vector<uint32_t>& Pixels, CReport& Report, const char* What)
{
	if (Pixels.size() != size_t(kImageWidth) * kImageHeight)
	{
		Report.Check(false, "%s: no image read back", What);
		return false;
	}
	uint32_t wrong = 0u, flagged = 0u, misses = 0u, edges = 0u;
	uint32_t hits[2] = {};
	for (uint32_t y = 0u; y < kImageHeight; ++y)
	{
		for (uint32_t x = 0u; x < kImageWidth; ++x)
		{
			const uint32_t value = Pixels[y * kImageWidth + x];
			const uint32_t expected = ExpectedPixel(x, y);
			flagged += value >= 1000u ? 1u : 0u;
			if (expected == 0u)
			{
				++edges;
				wrong += (value >= 1u && value <= 3u) ? 0u : 1u;
				continue;
			}
			wrong += value != expected ? 1u : 0u;
			if (expected == 1u)
			{
				++misses;
			}
			else
			{
				++hits[expected - 2u];
			}
		}
	}
	return Report.Check(
		wrong == 0u && flagged == 0u,
		"%s: %u + %u pixels on the two instances, %u misses, %u edge pixels; %u wrong, %u with a bad hit distance or constants",
		What, hits[0], hits[1], misses, edges, wrong, flagged);
}

std::vector<uint32_t> ToPixels (const std::vector<uint8_t>& Bytes)
{
	std::vector<uint32_t> pixels(Bytes.size() / sizeof(uint32_t));
	if (!pixels.empty())
	{
		std::memcpy(pixels.data(), Bytes.data(), pixels.size() * sizeof(uint32_t));
	}
	return pixels;
}

// ---- The scene ----------------------------------------------------------------------------

bool BuildScene (const STestOptions& Options, STestScene& Scene, CReport& Report)
{
	nvrhi::IDevice* device = Options.Device;
	const float vertices[] = { -0.4f, -0.4f, 0.0f, 0.4f, -0.4f, 0.0f, 0.0f, 0.4f, 0.0f };
	const uint32_t indices[] = { 0u, 1u, 2u };

	nvrhi::BufferDesc vertexDesc;
	vertexDesc.byteSize = sizeof(vertices);
	vertexDesc.isVertexBuffer = true;
	vertexDesc.isAccelStructBuildInput = true;
	vertexDesc.debugName = "Vertices";
	vertexDesc.initialState = nvrhi::ResourceStates::ShaderResource;
	vertexDesc.keepInitialState = true;
	nvrhi::BufferHandle vertexBuffer = device->createBuffer(vertexDesc);

	nvrhi::BufferDesc indexDesc;
	indexDesc.byteSize = sizeof(indices);
	indexDesc.isIndexBuffer = true;
	indexDesc.isAccelStructBuildInput = true;
	indexDesc.debugName = "Indices";
	indexDesc.initialState = nvrhi::ResourceStates::ShaderResource;
	indexDesc.keepInitialState = true;
	nvrhi::BufferHandle indexBuffer = device->createBuffer(indexDesc);

	nvrhi::rt::GeometryTriangles triangles;
	triangles.setVertexBuffer(vertexBuffer)
		.setVertexFormat(nvrhi::Format::RGB32_FLOAT)
		.setVertexStride(12u)
		.setVertexCount(3u)
		.setIndexBuffer(indexBuffer)
		.setIndexFormat(nvrhi::Format::R32_UINT)
		.setIndexCount(3u);
	nvrhi::rt::GeometryDesc geometry;
	geometry.setTriangles(triangles);   // not opaque: any hit runs, as for alpha-tested materials

	nvrhi::rt::AccelStructDesc blasDesc;
	blasDesc.addBottomLevelGeometry(geometry)
		.setBuildFlags(nvrhi::rt::AccelStructBuildFlags::PreferFastTrace)
		.setDebugName("Blas");
	Scene.Blas = device->createAccelStruct(blasDesc);

	nvrhi::rt::AccelStructDesc tlasDesc;
	tlasDesc.setTopLevelMaxInstances(2u).setDebugName("Tlas");
	Scene.Tlas = device->createAccelStruct(tlasDesc);
	if (!Scene.Blas || !Scene.Tlas)
	{
		Report.Check(false, "acceleration structures created");
		return false;
	}

	nvrhi::rt::InstanceDesc instances[2];
	const nvrhi::rt::AffineTransform left = { 1, 0, 0, -0.5f, 0, 1, 0, 0, 0, 0, 1, 0.0f };
	const nvrhi::rt::AffineTransform right = { 1, 0, 0, 0.5f, 0, 1, 0, 0, 0, 0, 1, 0.5f };
	instances[0].setBLAS(Scene.Blas).setInstanceMask(0xFFu).setInstanceID(7u).setTransform(left);
	instances[1].setBLAS(Scene.Blas).setInstanceMask(0xFFu).setInstanceID(9u).setTransform(right);

	nvrhi::CommandListHandle commandList = device->createCommandList();
	commandList->open();
	commandList->writeBuffer(vertexBuffer, vertices, sizeof(vertices));
	commandList->writeBuffer(indexBuffer, indices, sizeof(indices));
	commandList->buildBottomLevelAccelStruct(Scene.Blas, &geometry, 1u);
	commandList->buildTopLevelAccelStruct(Scene.Tlas, instances, 2u);
	commandList->close();
	ExecuteAndWait(device, commandList);
	return true;
}

// The engine's root layout as nvrhi binding layouts, the bindless table and the global set.
bool CreateLayouts (const STestOptions& Options, STestScene& Scene, CReport& Report)
{
	nvrhi::IDevice* device = Options.Device;

	nvrhi::BindingLayoutDesc layoutDesc;
	layoutDesc.setVisibility(nvrhi::ShaderType::All)
		.addItem(nvrhi::BindingLayoutItem::PushConstants(0u, sizeof(SPushConstants)))
		.addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(1u))
		.addItem(nvrhi::BindingLayoutItem::VolatileConstantBuffer(2u))
		.addItem(nvrhi::BindingLayoutItem::RayTracingAccelStruct(0u));
	Scene.GlobalLayout = device->createBindingLayout(layoutDesc);

	nvrhi::BindlessLayoutDesc bindlessDesc;
	bindlessDesc.setVisibility(nvrhi::ShaderType::All)
		.setFirstSlot(0u)
		.setMaxCapacity(1024u)
		.setLayoutType(nvrhi::BindlessLayoutDesc::LayoutType::MutableSrvUavCbv);
	Scene.BindlessLayout = device->createBindlessLayout(bindlessDesc);
	if (!Scene.GlobalLayout || !Scene.BindlessLayout)
	{
		Report.Check(false, "binding layouts created");
		return false;
	}

	Scene.Table = device->createDescriptorTable(Scene.BindlessLayout);
	device->resizeDescriptorTable(Scene.Table, kTableSize, false);
	Scene.FrameConstants = CreateVolatileConstants(device, "FrameConstants");
	Scene.PassConstants = CreateVolatileConstants(device, "PassConstants");

	nvrhi::BindingSetDesc setDesc;
	setDesc.addItem(nvrhi::BindingSetItem::PushConstants(0u, sizeof(SPushConstants)))
		.addItem(nvrhi::BindingSetItem::ConstantBuffer(1u, Scene.FrameConstants))
		.addItem(nvrhi::BindingSetItem::ConstantBuffer(2u, Scene.PassConstants))
		.addItem(nvrhi::BindingSetItem::RayTracingAccelStruct(0u, Scene.Tlas));
	Scene.GlobalSet = device->createBindingSet(setDesc, Scene.GlobalLayout);
	Report.Info(
		"bindless table: %u descriptors from heap index %u", kTableSize, Scene.Table->getFirstDescriptorIndexInHeap());
	return Scene.GlobalSet != nullptr;
}

// ---- Ray tracing --------------------------------------------------------------------------

std::vector<uint32_t> TraceImage (const STestOptions& Options, STestScene& Scene, bool bSer, CReport& Report)
{
	nvrhi::IDevice* device = Options.Device;
	const char* what = bSer ? "RT pipeline lib_6_9 SER" : "RT pipeline lib_6_8";
	std::vector<uint8_t> library;
	std::string errors;
	const SShaderSource source = bSer
		? SShaderSource { L"RayTracing.hlsl", L"", L"lib_6_9", { L"FRT_SER=1" } }
		: SShaderSource { L"RayTracing.hlsl", L"", L"lib_6_8", { L"FRT_SER=0" } };
	if (!CompileShader(Options.Backend, Options.ShaderDir, source, library, errors))
	{
		Report.Check(false, "%s: compile: %s", what, errors.c_str());
		return {};
	}
	nvrhi::ShaderLibraryHandle shaders = device->createShaderLibrary(library.data(), library.size());
	if (!shaders)
	{
		Report.Check(false, "%s: shader library created", what);
		return {};
	}

	nvrhi::rt::PipelineDesc pipelineDesc;
	pipelineDesc.addBindingLayout(Scene.GlobalLayout)
		.addBindingLayout(Scene.BindlessLayout)
		.addShader(nvrhi::rt::PipelineShaderDesc().setExportName("RayGen").setShader(
			shaders->getShader("RayGen", nvrhi::ShaderType::RayGeneration)))
		.addShader(nvrhi::rt::PipelineShaderDesc().setExportName("Miss").setShader(
			shaders->getShader("Miss", nvrhi::ShaderType::Miss)))
		.addHitGroup(nvrhi::rt::PipelineHitGroupDesc()
			.setExportName("HitGroup")
			.setClosestHitShader(shaders->getShader("ClosestHit", nvrhi::ShaderType::ClosestHit))
			.setAnyHitShader(shaders->getShader("AnyHit", nvrhi::ShaderType::AnyHit)))
		.setMaxPayloadSize(4u)
		.setMaxAttributeSize(8u)
		.setMaxRecursionDepth(1u);
	nvrhi::rt::PipelineHandle pipeline = device->createRayTracingPipeline(pipelineDesc);
	if (!pipeline)
	{
		Report.Check(false, "%s: pipeline created", what);
		return {};
	}
	nvrhi::rt::ShaderTableHandle shaderTable = pipeline->createShaderTable();
	shaderTable->setRayGenerationShader("RayGen");
	shaderTable->addMissShader("Miss");
	shaderTable->addHitGroup("HitGroup");

	const uint32_t slot = bSer ? kSlotRayTracingSer : kSlotRayTracing;
	nvrhi::BufferHandle output = CreateStructured(device, kImageWidth * kImageHeight, 4u, true, what);
	device->writeDescriptorTable(Scene.Table, nvrhi::BindingSetItem::StructuredBuffer_UAV(slot, output));

	nvrhi::TimerQueryHandle timer = device->createTimerQuery();
	nvrhi::CommandListHandle commandList = device->createCommandList();
	commandList->open();
	WriteFrameConstants(commandList, Scene);
	nvrhi::rt::State state;
	state.setShaderTable(shaderTable).addBindingSet(Scene.GlobalSet).addBindingSet(Scene.Table);
	commandList->setRayTracingState(state);
	const SPushConstants push = MakePush(Scene, 0u, slot, kImageWidth, kImageHeight);
	commandList->setPushConstants(&push, sizeof(push));
	commandList->beginTimerQuery(timer);
	commandList->dispatchRays(nvrhi::rt::DispatchRaysArguments().setWidth(kImageWidth).setHeight(kImageHeight));
	commandList->endTimerQuery(timer);
	commandList->close();
	ExecuteAndWait(device, commandList);
	if (device->pollTimerQuery(timer))
	{
		Report.Info(
			"%s: dispatchRays %ux%u took %.3f ms (timer query)", what, kImageWidth, kImageHeight,
			device->getTimerQueryTime(timer) * 1000.0f);
	}

	std::vector<uint32_t> pixels = ToPixels(ReadBack(device, output, uint64_t(kImageWidth) * kImageHeight * 4u));
	CheckImage(pixels, Report, what);
	return pixels;
}

std::vector<uint32_t> RayQueryImage (const STestOptions& Options, STestScene& Scene, CReport& Report)
{
	nvrhi::IDevice* device = Options.Device;
	nvrhi::ShaderHandle shader =
		CreateShader(Options, { L"RayQuery.hlsl", L"main", L"cs_6_6", {} }, nvrhi::ShaderType::Compute, Report);
	if (!shader)
	{
		return {};
	}
	nvrhi::ComputePipelineDesc pipelineDesc;
	pipelineDesc.setComputeShader(shader).addBindingLayout(Scene.GlobalLayout).addBindingLayout(Scene.BindlessLayout);
	nvrhi::ComputePipelineHandle pipeline = device->createComputePipeline(pipelineDesc);
	if (!pipeline)
	{
		Report.Check(false, "RayQuery pipeline created");
		return {};
	}

	nvrhi::BufferHandle output = CreateStructured(device, kImageWidth * kImageHeight, 4u, true, "RayQueryOutput");
	device->writeDescriptorTable(Scene.Table, nvrhi::BindingSetItem::StructuredBuffer_UAV(kSlotRayQuery, output));

	nvrhi::CommandListHandle commandList = device->createCommandList();
	commandList->open();
	WriteFrameConstants(commandList, Scene);
	nvrhi::ComputeState state;
	state.setPipeline(pipeline).addBindingSet(Scene.GlobalSet).addBindingSet(Scene.Table);
	commandList->setComputeState(state);
	const SPushConstants push = MakePush(Scene, 0u, kSlotRayQuery, kImageWidth, kImageHeight);
	commandList->setPushConstants(&push, sizeof(push));
	commandList->dispatch(kImageWidth / 8u, kImageHeight / 8u);
	commandList->close();
	ExecuteAndWait(device, commandList);

	std::vector<uint32_t> pixels = ToPixels(ReadBack(device, output, uint64_t(kImageWidth) * kImageHeight * 4u));
	CheckImage(pixels, Report, "inline RayQuery (compute)");
	return pixels;
}
}


// ---- Shared with the backends -------------------------------------------------------------

std::vector<uint8_t> ReadBack (nvrhi::IDevice* Device, nvrhi::IBuffer* Buffer, uint64_t ByteSize)
{
	nvrhi::BufferDesc desc;
	desc.byteSize = ByteSize;
	desc.cpuAccess = nvrhi::CpuAccessMode::Read;
	desc.initialState = nvrhi::ResourceStates::CopyDest;
	desc.keepInitialState = true;
	desc.debugName = "Readback";
	nvrhi::BufferHandle staging = Device->createBuffer(desc);

	nvrhi::CommandListHandle commandList = Device->createCommandList();
	commandList->open();
	commandList->copyBuffer(staging, 0u, Buffer, 0u, ByteSize);
	commandList->close();
	ExecuteAndWait(Device, commandList);

	std::vector<uint8_t> bytes(size_t(ByteSize), 0u);
	const void* mapped = Device->mapBuffer(staging, nvrhi::CpuAccessMode::Read);
	if (!mapped)
	{
		return {};
	}
	std::memcpy(bytes.data(), mapped, bytes.size());
	Device->unmapBuffer(staging);
	return bytes;
}

bool RunBindlessDispatch (
	nvrhi::IDevice* Device,
	STestScene& Scene,
	nvrhi::IBuffer* Output,
	uint32_t OutputSlot,
	CReport& Report,
	const char* What)
{
	if (!Scene.BindlessPipeline)
	{
		return Report.Check(false, "%s: no bindless pipeline", What);
	}
	Device->writeDescriptorTable(Scene.Table, nvrhi::BindingSetItem::StructuredBuffer_UAV(OutputSlot, Output));

	nvrhi::CommandListHandle commandList = Device->createCommandList();
	commandList->open();
	WriteFrameConstants(commandList, Scene);
	nvrhi::ComputeState state;
	state.setPipeline(Scene.BindlessPipeline).addBindingSet(Scene.GlobalSet).addBindingSet(Scene.Table);
	commandList->setComputeState(state);
	const SPushConstants push = MakePush(Scene, kSlotInput, OutputSlot, kElementCount, 0u);
	commandList->setPushConstants(&push, sizeof(push));
	commandList->dispatch((kElementCount + 63u) / 64u);
	commandList->close();
	ExecuteAndWait(Device, commandList);

	const std::vector<uint8_t> bytes = ReadBack(Device, Output, kElementCount * sizeof(float));
	uint32_t wrong = bytes.size() == kElementCount * sizeof(float) ? 0u : kElementCount;
	for (uint32_t i = 0u; wrong == 0u && i < kElementCount; ++i)
	{
		float value;
		std::memcpy(&value, bytes.data() + i * sizeof(float), sizeof(float));
		wrong += value != float(i) * 0.25f * kFrameScale + kPassBias ? 1u : 0u;
	}
	return Report.Check(wrong == 0u, "%s: %u of %u elements wrong", What, wrong, kElementCount);
}

void RunCommonTests (const STestOptions& Options, CReport& Report, STestScene& Scene)
{
	nvrhi::IDevice* device = Options.Device;
	const bool bHeapIndexing = device->queryFeatureSupport(nvrhi::Feature::HeapDirectlyIndexed);
	Report.Info(
		"features: HeapDirectlyIndexed=%d RayTracingPipeline=%d RayQuery=%d SER=%d EnhancedBarriers=%d", bHeapIndexing,
		device->queryFeatureSupport(nvrhi::Feature::RayTracingPipeline),
		device->queryFeatureSupport(nvrhi::Feature::RayQuery),
		device->queryFeatureSupport(nvrhi::Feature::ShaderExecutionReordering),
		device->queryFeatureSupport(nvrhi::Feature::EnhancedBarriers));
	Report.Check(bHeapIndexing, "directly indexed descriptor heap (ResourceDescriptorHeap) available");

	if (!BuildScene(Options, Scene, Report) || !CreateLayouts(Options, Scene, Report))
	{
		return;
	}

	// 1. The engine's root layout and SM 6.6 bindless.
	nvrhi::ShaderHandle bindless =
		CreateShader(Options, { L"Bindless.hlsl", L"main", L"cs_6_6", {} }, nvrhi::ShaderType::Compute, Report);
	if (bindless)
	{
		nvrhi::ComputePipelineDesc pipelineDesc;
		pipelineDesc.setComputeShader(bindless)
			.addBindingLayout(Scene.GlobalLayout)
			.addBindingLayout(Scene.BindlessLayout);
		Scene.BindlessPipeline = device->createComputePipeline(pipelineDesc);

		std::vector<float> input(kElementCount);
		for (uint32_t i = 0u; i < kElementCount; ++i)
		{
			input[i] = float(i) * 0.25f;
		}
		Scene.Input = CreateStructured(device, kElementCount, 4u, false, "Input");
		nvrhi::CommandListHandle commandList = device->createCommandList();
		commandList->open();
		commandList->writeBuffer(Scene.Input, input.data(), input.size() * sizeof(float));
		commandList->close();
		ExecuteAndWait(device, commandList);
		device->writeDescriptorTable(Scene.Table, nvrhi::BindingSetItem::StructuredBuffer_SRV(kSlotInput, Scene.Input));

		nvrhi::BufferHandle output = CreateStructured(device, kElementCount, 4u, true, "Output");
		RunBindlessDispatch(
			device, Scene, output, kSlotOutput, Report, "bindless compute through the engine's root layout");
	}

	// 2. Ray tracing pipelines and inline ray queries over the same scene.
	const std::vector<uint32_t> traced = TraceImage(Options, Scene, false, Report);
	if (Options.bSerVariant)
	{
		const std::vector<uint32_t> reordered = TraceImage(Options, Scene, true, Report);
		Report.Check(!traced.empty() && reordered == traced, "SER image identical to the non-SER image");
	}
	else
	{
		Report.Info(
			"SER variant skipped: %s",
			Options.Backend == EBackend::Vulkan
				? "DXC's SPIR-V backend does not implement dx::HitObject (the engine selects lib_6_8 there)"
				: "the device lacks SM 6.9 / DXR 1.2");
	}
	const std::vector<uint32_t> queried = RayQueryImage(Options, Scene, Report);
	Report.Check(!traced.empty() && queried == traced, "RayQuery image identical to the RT pipeline image");
}
}
