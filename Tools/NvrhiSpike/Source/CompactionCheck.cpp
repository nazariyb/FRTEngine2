// BLAS layout and compaction (check 2 of the nvrhi port's W0c, risk R31). One BLAS of four sections - opaque
// and not, at nonzero offsets into shared vertex and index buffers, with the engine's 28-byte vertex stride -
// is built twice:
// - natively, as Core/Source/Graphics/Render/Scene/GpuScene.cpp BuildBlas does: the geometry descriptions as an
//   array, PREFER_FAST_TRACE | ALLOW_COMPACTION, the compacted size written by the build call itself;
// - through nvrhi, from a description with exactly the build's flags and geometries (an array of pointers in
//   the backend), with the FRT: compacted-size output and W5's bracket: automatic barriers off, a flush before
//   the build and one after it.
// Both are compacted (native COMPACT; nvrhi's FRT: compactAccelStruct into a structure sized by compactedSize).
// The nvrhi pair is built once more with automatic barriers on and no bracket, the patch's other path. The
// compacted sizes must be equal, and inline rays over a dense grid against a TLAS over each BLAS must report
// bitwise identical hits and the same number of non-opaque candidates per ray, so the traversal itself is the
// same. A BLAS with one section's opaque flag flipped is the negative control.
// TestCompactionControls then makes the misuses the patch refuses, on devices of their own whose messages it
// counts: the validation layer's checks, and the D3D12 backend's own refusal to build into a compaction
// destination when validation is off.
#include "PatchChecks.h"

#include <windows.h>
#include <wrl/client.h>
#include <d3d12.h>

#include <nvrhi/d3d12.h>

#include <nvrhi/validation.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;


namespace spike
{
namespace
{
constexpr uint32_t kVertexStride = 28u;    // gpu::RtVertexStride (Core/Content/Shaders/Shared/SceneData.h)
constexpr uint32_t kGridSize = 1024u;      // rays per side
constexpr uint32_t kRecordWords = 8u;      // SHitRecord in Shaders/Compaction.hlsl
constexpr uint32_t kComparedWords = 7u;    // all but the candidate count
constexpr uint32_t kFlippedSection = 1u;   // the negative control makes this non-opaque section opaque


struct SSection
{
	uint32_t VertexOffset = 0u;   // in vertices
	uint32_t VertexCount = 0u;
	uint32_t IndexOffset = 0u;   // in indices
	uint32_t IndexCount = 0u;
	bool bOpaque = false;
};


struct SMesh
{
	std::vector<uint8_t> Vertices;   // kVertexStride bytes each: the position, then 16 bytes no build reads
	std::vector<uint32_t> Indices;   // relative to their section's first vertex, as the engine's
	std::vector<SSection> Sections;

	uint32_t VertexCount () const { return uint32_t(Vertices.size() / kVertexStride); }
};


uint32_t NextRandom (uint32_t& State)
{
	State ^= State << 13u;
	State ^= State >> 17u;
	State ^= State << 5u;
	return State;
}

float RandomFloat (uint32_t& State, float Low, float High)
{
	return Low + (High - Low) * float(NextRandom(State) >> 8u) / 16777216.0f;
}

void AddVertex (SMesh& Mesh, float X, float Y, float Z, uint32_t& Random)
{
	const float vertex[7] = {
		X, Y, Z, RandomFloat(Random, -1.0f, 1.0f), RandomFloat(Random, -1.0f, 1.0f), RandomFloat(Random, 0.0f, 1.0f),
		RandomFloat(Random, 0.0f, 1.0f)
	};
	static_assert(sizeof(vertex) == kVertexStride);
	const uint8_t* bytes = reinterpret_cast<const uint8_t*>(vertex);
	Mesh.Vertices.insert(Mesh.Vertices.end(), bytes, bytes + sizeof(vertex));
}

// Four sections behind padding, so that every one starts at a nonzero vertex and index offset:
// 0 opaque, a wavy sheet at the back; 1 not opaque, scattered triangles of any orientation; 2 opaque, smaller
// scattered triangles; 3 not opaque, a sheet with holes, wound the other way.
SMesh BuildMesh ()
{
	SMesh mesh;
	uint32_t random = 0x2545F491u;
	auto pad = [&] (uint32_t Vertices, uint32_t Indices)
	{
		for (uint32_t i = 0u; i < Vertices; ++i)
		{
			AddVertex(mesh, 9.0f, 9.0f, 9.0f, random);
		}
		mesh.Indices.resize(mesh.Indices.size() + Indices, 0u);
	};
	auto beginSection = [&] (bool bOpaque)
	{
		SSection section;
		section.VertexOffset = mesh.VertexCount();
		section.IndexOffset = uint32_t(mesh.Indices.size());
		section.bOpaque = bOpaque;
		mesh.Sections.push_back(section);
	};
	auto endSection = [&] ()
	{
		SSection& section = mesh.Sections.back();
		section.VertexCount = mesh.VertexCount() - section.VertexOffset;
		section.IndexCount = uint32_t(mesh.Indices.size()) - section.IndexOffset;
	};
	auto sheet = [&] (uint32_t Quads, float Depth, float Wave, bool bReverse, uint32_t HoleEvery)
	{
		for (uint32_t j = 0u; j <= Quads; ++j)
		{
			for (uint32_t i = 0u; i <= Quads; ++i)
			{
				const float x = -1.2f + 2.4f * float(i) / float(Quads);
				const float y = -1.2f + 2.4f * float(j) / float(Quads);
				AddVertex(mesh, x, y, Depth + Wave * std::sin(3.0f * x + 1.0f) * std::cos(2.0f * y), random);
			}
		}
		for (uint32_t j = 0u; j < Quads; ++j)
		{
			for (uint32_t i = 0u; i < Quads; ++i)
			{
				if (HoleEvery != 0u && (i + 2u * j) % HoleEvery == 0u)
				{
					continue;
				}
				const uint32_t a = j * (Quads + 1u) + i;
				const uint32_t b = a + 1u;
				const uint32_t c = a + Quads + 1u;
				const uint32_t d = c + 1u;
				const uint32_t triangles[6] = { a, b, c, b, d, c };
				for (uint32_t k = 0u; k < 6u; ++k)
				{
					mesh.Indices.push_back(triangles[bReverse ? 5u - k : k]);
				}
			}
		}
	};
	auto scatter = [&] (uint32_t Count, float Near, float Far, float Size)
	{
		for (uint32_t k = 0u; k < Count; ++k)
		{
			const float x = RandomFloat(random, -1.3f, 1.3f);
			const float y = RandomFloat(random, -1.3f, 1.3f);
			const float z = RandomFloat(random, Near, Far);
			for (uint32_t v = 0u; v < 3u; ++v)
			{
				AddVertex(
					mesh, x + RandomFloat(random, -Size, Size), y + RandomFloat(random, -Size, Size),
					z + RandomFloat(random, -Size, Size), random);
				mesh.Indices.push_back(3u * k + v);
			}
		}
	};

	pad(5u, 7u);
	beginSection(true);
	sheet(24u, 0.6f, 0.15f, false, 0u);
	endSection();
	pad(3u, 5u);
	beginSection(false);
	scatter(600u, -0.8f, 0.5f, 0.15f);
	endSection();
	pad(2u, 3u);
	beginSection(true);
	scatter(400u, -0.5f, 0.4f, 0.08f);
	endSection();
	pad(4u, 2u);
	beginSection(false);
	sheet(16u, -0.2f, 0.1f, true, 5u);
	endSection();
	return mesh;
}

// ---- Native: as GpuScene.cpp ------------------------------------------------------------------

uint64_t AlignUp (uint64_t Value, uint64_t Alignment)
{
	return (Value + Alignment - 1u) / Alignment * Alignment;
}

ComPtr<ID3D12Resource> CreateNativeBuffer (
	ID3D12Device* Device,
	uint64_t Size,
	D3D12_HEAP_TYPE Heap,
	D3D12_RESOURCE_FLAGS Flags,
	D3D12_RESOURCE_STATES State,
	const wchar_t* Name)
{
	D3D12_HEAP_PROPERTIES heap = {};
	heap.Type = Heap;
	D3D12_RESOURCE_DESC desc = {};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = Size;
	desc.Height = 1u;
	desc.DepthOrArraySize = 1u;
	desc.MipLevels = 1u;
	desc.SampleDesc.Count = 1u;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	desc.Flags = Flags;
	ComPtr<ID3D12Resource> resource;
	if (FAILED(Device->CreateCommittedResource(
		&heap, D3D12_HEAP_FLAG_NONE, &desc, State, nullptr, IID_PPV_ARGS(&resource))))
	{
		return nullptr;
	}
	resource->SetName(Name);
	return resource;
}


struct SNativeBlas
{
	ComPtr<ID3D12Resource> Result;
	uint64_t ResultSize = 0u;
	uint64_t CompactedSize = 0u;
};


// The geometry of GpuScene.cpp BuildBlas, section by section; FlipSection's opaque flag is inverted.
std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> NativeGeometries (
	const SMesh& Mesh,
	D3D12_GPU_VIRTUAL_ADDRESS Vertices,
	D3D12_GPU_VIRTUAL_ADDRESS Indices,
	uint32_t FlipSection)
{
	std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> geometries;
	for (uint32_t s = 0u; s < uint32_t(Mesh.Sections.size()); ++s)
	{
		const SSection& section = Mesh.Sections[s];
		D3D12_RAYTRACING_GEOMETRY_DESC g = {};
		g.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
		g.Flags = section.bOpaque != (s == FlipSection)
			? D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE
			: D3D12_RAYTRACING_GEOMETRY_FLAG_NONE;
		g.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
		g.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
		g.Triangles.IndexCount = section.IndexCount;
		g.Triangles.VertexCount = section.VertexCount;
		g.Triangles.IndexBuffer = Indices + uint64_t(section.IndexOffset) * sizeof(uint32_t);
		g.Triangles.VertexBuffer.StartAddress = Vertices + uint64_t(section.VertexOffset) * kVertexStride;
		g.Triangles.VertexBuffer.StrideInBytes = kVertexStride;
		geometries.push_back(g);
	}
	return geometries;
}

ComPtr<ID3D12GraphicsCommandList4> NativeList (nvrhi::ICommandList* CommandList)
{
	ID3D12GraphicsCommandList* list = static_cast<ID3D12GraphicsCommandList*>(
		CommandList->getNativeObject(nvrhi::ObjectTypes::D3D12_GraphicsCommandList));
	ComPtr<ID3D12GraphicsCommandList4> list4;
	if (list)
	{
		list->QueryInterface(IID_PPV_ARGS(&list4));
	}
	return list4;
}

D3D12_RESOURCE_BARRIER TransitionBarrier (
	ID3D12Resource* Resource,
	D3D12_RESOURCE_STATES Before,
	D3D12_RESOURCE_STATES After)
{
	D3D12_RESOURCE_BARRIER barrier = {};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition.pResource = Resource;
	barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	barrier.Transition.StateBefore = Before;
	barrier.Transition.StateAfter = After;
	return barrier;
}

D3D12_RESOURCE_BARRIER UavBarrier (ID3D12Resource* Resource)
{
	D3D12_RESOURCE_BARRIER barrier = {};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
	barrier.UAV.pResource = Resource;
	return barrier;
}

void ExecuteAndWait (nvrhi::IDevice* Device, nvrhi::ICommandList* CommandList)
{
	Device->executeCommandList(CommandList);
	Device->waitForIdle();
	Device->runGarbageCollection();
}

// GpuScene.cpp:507-569, recorded natively into an nvrhi command list.
bool BuildNative (
	nvrhi::IDevice* Device,
	ID3D12Device5* Native,
	const std::vector<D3D12_RAYTRACING_GEOMETRY_DESC>& Geometries,
	const wchar_t* Name,
	SNativeBlas& Out)
{
	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs = {};
	inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
	inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE
		| D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION;
	inputs.NumDescs = UINT(Geometries.size());
	inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
	inputs.pGeometryDescs = Geometries.data();
	D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO prebuild = {};
	Native->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &prebuild);

	ComPtr<ID3D12Resource> scratch = CreateNativeBuffer(
		Native, AlignUp(std::max<uint64_t>(prebuild.ScratchDataSizeInBytes, 1ull << 20u), 65536u),
		D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON,
		L"NativeBlasScratch");
	Out.ResultSize = AlignUp(prebuild.ResultDataMaxSizeInBytes, 256u);
	Out.Result = CreateNativeBuffer(
		Native, Out.ResultSize, D3D12_HEAP_TYPE_DEFAULT,
		D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_STRUCTURE,
		D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, Name);
	ComPtr<ID3D12Resource> query = CreateNativeBuffer(
		Native, 16u, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON,
		L"NativeBlasCompactedSize");
	ComPtr<ID3D12Resource> readback = CreateNativeBuffer(
		Native, 16u, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST,
		L"NativeBlasCompactedSizeReadback");
	if (!scratch || !Out.Result || !query || !readback)
	{
		return false;
	}

	nvrhi::CommandListHandle commandList = Device->createCommandList();
	commandList->open();
	ComPtr<ID3D12GraphicsCommandList4> list = NativeList(commandList);
	if (list)
	{
		const D3D12_RESOURCE_BARRIER scratchToUav =
			TransitionBarrier(scratch.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		list->ResourceBarrier(1u, &scratchToUav);
		const D3D12_RESOURCE_BARRIER queryToUav =
			TransitionBarrier(query.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		list->ResourceBarrier(1u, &queryToUav);

		D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build = {};
		build.Inputs = inputs;
		build.DestAccelerationStructureData = Out.Result->GetGPUVirtualAddress();
		build.ScratchAccelerationStructureData = scratch->GetGPUVirtualAddress();
		D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC postbuild = {};
		postbuild.InfoType = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE;
		postbuild.DestBuffer = query->GetGPUVirtualAddress();
		list->BuildRaytracingAccelerationStructure(&build, 1u, &postbuild);

		const D3D12_RESOURCE_BARRIER after[3] = {
			UavBarrier(scratch.Get()), UavBarrier(Out.Result.Get()),
			TransitionBarrier(query.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE)
		};
		list->ResourceBarrier(3u, after);
		list->CopyBufferRegion(readback.Get(), 0u, query.Get(), 0u, 8u);
	}
	commandList->close();
	ExecuteAndWait(Device, commandList);

	void* mapped = nullptr;
	const D3D12_RANGE range = { 0u, 8u };
	if (!list || FAILED(readback->Map(0u, &range, &mapped)))
	{
		return false;
	}
	std::memcpy(&Out.CompactedSize, mapped, sizeof(uint64_t));
	const D3D12_RANGE written = { 0u, 0u };
	readback->Unmap(0u, &written);
	return true;
}

// GpuScene.cpp UpdateCompaction: COMPACT into a buffer of the compacted size, then a UAV barrier.
bool CompactNative (
	nvrhi::IDevice* Device,
	ID3D12Device5* Native,
	const SNativeBlas& Source,
	const wchar_t* Name,
	SNativeBlas& Out)
{
	Out.ResultSize = AlignUp(Source.CompactedSize, 256u);
	Out.Result = CreateNativeBuffer(
		Native, Out.ResultSize, D3D12_HEAP_TYPE_DEFAULT,
		D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_STRUCTURE,
		D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, Name);
	if (!Out.Result || Source.CompactedSize == 0u)
	{
		return false;
	}
	nvrhi::CommandListHandle commandList = Device->createCommandList();
	commandList->open();
	ComPtr<ID3D12GraphicsCommandList4> list = NativeList(commandList);
	if (list)
	{
		list->CopyRaytracingAccelerationStructure(
			Out.Result->GetGPUVirtualAddress(), Source.Result->GetGPUVirtualAddress(),
			D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_COMPACT);
		const D3D12_RESOURCE_BARRIER uav = UavBarrier(Out.Result.Get());
		list->ResourceBarrier(1u, &uav);
	}
	commandList->close();
	ExecuteAndWait(Device, commandList);
	return list != nullptr;
}

// ---- nvrhi: W5's build and compaction ---------------------------------------------------------

std::vector<nvrhi::rt::GeometryDesc> NvrhiGeometries (
	const SMesh& Mesh,
	nvrhi::IBuffer* Vertices,
	nvrhi::IBuffer* Indices)
{
	std::vector<nvrhi::rt::GeometryDesc> geometries;
	for (const SSection& section : Mesh.Sections)
	{
		nvrhi::rt::GeometryTriangles triangles;
		triangles.setIndexBuffer(Indices)
			.setIndexFormat(nvrhi::Format::R32_UINT)
			.setIndexOffset(uint64_t(section.IndexOffset) * sizeof(uint32_t))
			.setIndexCount(section.IndexCount)
			.setVertexBuffer(Vertices)
			.setVertexFormat(nvrhi::Format::RGB32_FLOAT)
			.setVertexOffset(uint64_t(section.VertexOffset) * kVertexStride)
			.setVertexStride(kVertexStride)
			.setVertexCount(section.VertexCount);
		nvrhi::rt::GeometryDesc geometry;
		geometry.setTriangles(triangles).setFlags(
			section.bOpaque ? nvrhi::rt::GeometryFlags::Opaque : nvrhi::rt::GeometryFlags::None);
		geometries.push_back(geometry);
	}
	return geometries;
}

uint64_t ReadSize (nvrhi::IDevice* Device, nvrhi::IBuffer* Readback)
{
	uint64_t size = 0u;
	const void* mapped = Device->mapBuffer(Readback, nvrhi::CpuAccessMode::Read);
	if (mapped)
	{
		std::memcpy(&size, mapped, sizeof(size));
		Device->unmapBuffer(Readback);
	}
	return size;
}

// The engine's build in W5: a description with the build's flags and geometries, the BLAS to AccelStructWrite
// and the size buffer to UnorderedAccess in one flush, the build with the compacted-size output, then the BLAS
// home and the size buffer to CopySource in one flush, then the copy to readback. With bAutomaticBarriers, the
// same build and copy without the bracket: nvrhi places the size buffer in UnorderedAccess for the build (the
// patch's requirement) and in CopySource for the copy, and close() returns both home.
nvrhi::rt::AccelStructHandle BuildNvrhi (
	nvrhi::IDevice* Device,
	const std::vector<nvrhi::rt::GeometryDesc>& Geometries,
	bool bAutomaticBarriers,
	const char* Name,
	uint64_t& OutCompactedSize)
{
	nvrhi::rt::AccelStructDesc desc;
	desc.bottomLevelGeometries = Geometries;
	desc.setBuildFlags(
		nvrhi::rt::AccelStructBuildFlags::PreferFastTrace | nvrhi::rt::AccelStructBuildFlags::AllowCompaction)
		.setDebugName(Name);
	nvrhi::rt::AccelStructHandle blas = Device->createAccelStruct(desc);

	nvrhi::BufferDesc sizeDesc;
	sizeDesc.byteSize = 16u;
	sizeDesc.canHaveUAVs = true;
	sizeDesc.debugName = "NvrhiBlasCompactedSize";
	if (bAutomaticBarriers)
	{
		// Known to the tracker from the start, so that automatic barriers can move it.
		sizeDesc.initialState = nvrhi::ResourceStates::Common;
		sizeDesc.keepInitialState = true;
	}
	nvrhi::BufferHandle sizeBuffer = Device->createBuffer(sizeDesc);
	nvrhi::BufferDesc readbackDesc;
	readbackDesc.byteSize = 16u;
	readbackDesc.cpuAccess = nvrhi::CpuAccessMode::Read;
	readbackDesc.initialState = nvrhi::ResourceStates::CopyDest;
	readbackDesc.keepInitialState = true;
	readbackDesc.debugName = "NvrhiBlasCompactedSizeReadback";
	nvrhi::BufferHandle readback = Device->createBuffer(readbackDesc);
	if (!blas || !sizeBuffer || !readback)
	{
		return nullptr;
	}

	using EStates = nvrhi::ResourceStates;
	nvrhi::CommandListHandle commandList = Device->createCommandList();
	commandList->open();
	nvrhi::rt::AccelStructCompactedSizeOutput output;
	output.setBuffer(sizeBuffer).setOffset(0u);
	if (bAutomaticBarriers)
	{
		commandList->buildBottomLevelAccelStruct(
			blas, Geometries.data(), Geometries.size(), blas->getDesc().buildFlags, &output);
	}
	else
	{
		commandList->setEnableAutomaticBarriers(false);
		commandList->setAccelStructState(blas, EStates::AccelStructWrite);
		commandList->beginTrackingBufferState(sizeBuffer, EStates::Common);
		commandList->setBufferState(sizeBuffer, EStates::UnorderedAccess);
		commandList->commitBarriers();
		commandList->buildBottomLevelAccelStruct(
			blas, Geometries.data(), Geometries.size(), blas->getDesc().buildFlags, &output);
		commandList->setAccelStructState(blas, EStates::AccelStructBuildBlas);
		commandList->setBufferState(sizeBuffer, EStates::CopySource);
		commandList->commitBarriers();
	}
	commandList->copyBuffer(readback, 0u, sizeBuffer, 0u, sizeof(uint64_t));
	commandList->close();
	ExecuteAndWait(Device, commandList);
	OutCompactedSize = ReadSize(Device, readback);
	return blas;
}

// W5's UpdateCompaction: a structure sized by compactedSize, compactAccelStruct in a Write -> home bracket with
// both flushes; with bAutomaticBarriers, compactAccelStruct alone.
nvrhi::rt::AccelStructHandle CompactNvrhi (
	nvrhi::IDevice* Device,
	nvrhi::rt::IAccelStruct* Source,
	uint64_t CompactedSize,
	bool bAutomaticBarriers,
	const char* Name)
{
	nvrhi::rt::AccelStructDesc desc;
	desc.setCompactedSize(CompactedSize).setBuildFlags(Source->getDesc().buildFlags).setDebugName(Name);
	nvrhi::rt::AccelStructHandle compacted = CompactedSize != 0u ? Device->createAccelStruct(desc) : nullptr;
	if (!compacted)
	{
		return nullptr;
	}
	nvrhi::CommandListHandle commandList = Device->createCommandList();
	commandList->open();
	if (bAutomaticBarriers)
	{
		commandList->compactAccelStruct(compacted, Source);
	}
	else
	{
		commandList->setEnableAutomaticBarriers(false);
		commandList->setAccelStructState(compacted, nvrhi::ResourceStates::AccelStructWrite);
		commandList->commitBarriers();
		commandList->compactAccelStruct(compacted, Source);
		commandList->setAccelStructState(compacted, nvrhi::ResourceStates::AccelStructBuildBlas);
		commandList->commitBarriers();
	}
	commandList->close();
	ExecuteAndWait(Device, commandList);
	return compacted;
}

// ---- The rays -----------------------------------------------------------------------------------


struct SRayPass
{
	nvrhi::BindingLayoutHandle Layout;
	nvrhi::ComputePipelineHandle Pipeline;
};


struct SPush
{
	uint32_t Size;
	uint32_t Pad[3];
};


static_assert(sizeof(SPush) == 16u);

// A TLAS with one instance of the BLAS, filled as W5 fills it (identity transform, InstanceID 0, mask 0x01,
// contribution 0, TriangleCullDisable), then the rays against it. An nvrhi BLAS goes in by pointer, through
// the validated buildTopLevelAccelStruct; a native one by address, from InstanceBuffer at InstanceOffset.
std::vector<uint32_t> TraceGrid (
	nvrhi::IDevice* Device,
	const SRayPass& Pass,
	nvrhi::rt::IAccelStruct* Blas,
	nvrhi::IBuffer* InstanceBuffer,
	uint64_t InstanceOffset,
	const char* Name)
{
	nvrhi::rt::AccelStructDesc tlasDesc;
	tlasDesc.setTopLevelMaxInstances(1u)
		.setBuildFlags(nvrhi::rt::AccelStructBuildFlags::PreferFastTrace)
		.setDebugName(Name);
	nvrhi::rt::AccelStructHandle tlas = Device->createAccelStruct(tlasDesc);

	nvrhi::BufferDesc outputDesc;
	outputDesc.byteSize = uint64_t(kGridSize) * kGridSize * kRecordWords * sizeof(uint32_t);
	outputDesc.structStride = kRecordWords * sizeof(uint32_t);
	outputDesc.canHaveUAVs = true;
	outputDesc.initialState = nvrhi::ResourceStates::UnorderedAccess;
	outputDesc.keepInitialState = true;
	outputDesc.debugName = "CompactionHits";
	nvrhi::BufferHandle output = Device->createBuffer(outputDesc);
	if (!tlas || !output)
	{
		return {};
	}
	nvrhi::BindingSetDesc setDesc;
	setDesc.addItem(nvrhi::BindingSetItem::PushConstants(0u, sizeof(SPush)))
		.addItem(nvrhi::BindingSetItem::RayTracingAccelStruct(0u, tlas))
		.addItem(nvrhi::BindingSetItem::StructuredBuffer_UAV(0u, output));
	nvrhi::BindingSetHandle set = Device->createBindingSet(setDesc, Pass.Layout);

	nvrhi::CommandListHandle commandList = Device->createCommandList();
	commandList->open();
	if (Blas)
	{
		nvrhi::rt::InstanceDesc instance;
		instance.setInstanceMask(0x01u).setFlags(nvrhi::rt::InstanceFlags::TriangleCullDisable).setBLAS(Blas);
		commandList->buildTopLevelAccelStruct(tlas, &instance, 1u, tlas->getDesc().buildFlags);
	}
	else
	{
		commandList->buildTopLevelAccelStructFromBuffer(
			tlas, InstanceBuffer, InstanceOffset, 1u, tlas->getDesc().buildFlags);
	}
	nvrhi::ComputeState state;
	state.setPipeline(Pass.Pipeline).addBindingSet(set);
	commandList->setComputeState(state);
	const SPush push = { kGridSize, {} };
	commandList->setPushConstants(&push, sizeof(push));
	commandList->dispatch(kGridSize / 8u, kGridSize / 8u);
	commandList->close();
	ExecuteAndWait(Device, commandList);

	const std::vector<uint8_t> bytes = ReadBack(Device, output, outputDesc.byteSize);
	std::vector<uint32_t> words(bytes.size() / sizeof(uint32_t));
	if (!words.empty())
	{
		std::memcpy(words.data(), bytes.data(), words.size() * sizeof(uint32_t));
	}
	return words;
}


struct SComparison
{
	uint32_t Rays = 0u;
	uint32_t Hits = 0u;         // in the reference
	uint64_t Candidates = 0u;   // non-opaque candidates offered over the whole reference grid
	uint32_t HitDiffer = 0u;    // rays whose hit records differ
	uint32_t FirstDiffer = ~0u;
	uint32_t CandidatesDiffer = 0u;   // rays whose traversal offered a different number of candidates
};


SComparison Compare (const std::vector<uint32_t>& Reference, const std::vector<uint32_t>& Other)
{
	SComparison result;
	result.Rays = kGridSize * kGridSize;
	if (Reference.size() != size_t(result.Rays) * kRecordWords || Other.size() != Reference.size())
	{
		result.HitDiffer = result.Rays;
		result.CandidatesDiffer = result.Rays;
		return result;
	}
	for (uint32_t ray = 0u; ray < result.Rays; ++ray)
	{
		const uint32_t* a = Reference.data() + size_t(ray) * kRecordWords;
		const uint32_t* b = Other.data() + size_t(ray) * kRecordWords;
		result.Hits += a[0];
		result.Candidates += a[7];
		if (std::memcmp(a, b, kComparedWords * sizeof(uint32_t)) != 0)
		{
			++result.HitDiffer;
			result.FirstDiffer = std::min(result.FirstDiffer, ray);
		}
		result.CandidatesDiffer += a[7] != b[7] ? 1u : 0u;
	}
	return result;
}

// Both halves must hold: the hit records, and the candidate counts that fingerprint the traversal (W5 keeps
// its exact path-traced kinds on the strength of the second).
void ReportComparison (
	const char* What,
	const SComparison& Result,
	const std::vector<uint32_t>& Reference,
	const std::vector<uint32_t>& Other,
	CReport& Report)
{
	if (Result.HitDiffer != 0u && Result.FirstDiffer != ~0u)
	{
		const uint32_t* a = Reference.data() + size_t(Result.FirstDiffer) * kRecordWords;
		const uint32_t* b = Other.data() + size_t(Result.FirstDiffer) * kRecordWords;
		float ta, tb;
		std::memcpy(&ta, a + 1, sizeof(float));
		std::memcpy(&tb, b + 1, sizeof(float));
		Report.Info(
			"BLAS compaction (check 2): %s: first difference at ray %u: hit %u t %.9g primitive %u geometry %u front %u, against hit %u t %.9g primitive %u geometry %u front %u",
			What, Result.FirstDiffer, a[0], ta, a[2], a[3], a[6], b[0], tb, b[2], b[3], b[6]);
	}
	Report.Check(
		Result.HitDiffer == 0u && Result.CandidatesDiffer == 0u,
		"BLAS compaction (check 2): %s: hit records (t, primitive, geometry, "
		"barycentrics, front face) bitwise identical for all %u rays (%u hits): %u differ; traversal identical, the same number of "
		"non-opaque candidates per ray: %u rays differ",
		What, Result.Rays, Result.Hits, Result.HitDiffer, Result.CandidatesDiffer);
}

// ---- Controls: the misuses the patch refuses ----------------------------------------------------


// What one nvrhi device reports. The controls run on devices of their own that report here, so the spike's
// callback, which fails the run on any error, never sees the errors they expect.
class CMessageCapture final : public nvrhi::IMessageCallback
{
public:
	virtual void message (nvrhi::MessageSeverity Severity, const char* Text) override
	{
		if (Severity != nvrhi::MessageSeverity::Info)
		{
			Messages.push_back({ Severity, Text });
		}
	}


	struct SMessage
	{
		nvrhi::MessageSeverity Severity;
		std::string Text;
	};


	std::vector<SMessage> Messages;
};


// Passes when exactly one message arrived since the last call, an error containing Expected.
void ExpectOneError (CMessageCapture& Capture, const char* Expected, const char* What, CReport& Report)
{
	const bool bOne = Capture.Messages.size() == 1u;
	const bool bError = bOne
		&& (Capture.Messages[0].Severity == nvrhi::MessageSeverity::Error
			|| Capture.Messages[0].Severity == nvrhi::MessageSeverity::Fatal);
	const bool bText = bOne && Capture.Messages[0].Text.find(Expected) != std::string::npos;
	Report.Check(
		bError && bText, "BLAS compaction controls: %s is refused with one error (%zu messages): %s", What,
		Capture.Messages.size(), Capture.Messages.empty() ? "nothing reported" : Capture.Messages[0].Text.c_str());
	Capture.Messages.clear();
}


// One triangle in buffers of the given device, uploaded.
struct STriangle
{
	nvrhi::BufferHandle Vertices;
	nvrhi::BufferHandle Indices;
	nvrhi::rt::GeometryDesc Geometry;
};


bool CreateTriangle (nvrhi::IDevice* Device, STriangle& Out)
{
	const float vertices[] = { -0.5f, -0.5f, 0.0f, 0.5f, -0.5f, 0.0f, 0.0f, 0.5f, 0.0f };
	const uint32_t indices[] = { 0u, 1u, 2u };
	auto makeInput = [&] (uint64_t Size, const char* Name)
	{
		nvrhi::BufferDesc desc;
		desc.byteSize = Size;
		desc.isAccelStructBuildInput = true;
		desc.initialState = nvrhi::ResourceStates::AccelStructBuildInput;
		desc.keepInitialState = true;
		desc.debugName = Name;
		return Device->createBuffer(desc);
	};
	Out.Vertices = makeInput(sizeof(vertices), "ControlVertices");
	Out.Indices = makeInput(sizeof(indices), "ControlIndices");
	if (!Out.Vertices || !Out.Indices)
	{
		return false;
	}
	nvrhi::rt::GeometryTriangles triangles;
	triangles.setVertexBuffer(Out.Vertices)
		.setVertexFormat(nvrhi::Format::RGB32_FLOAT)
		.setVertexStride(12u)
		.setVertexCount(3u)
		.setIndexBuffer(Out.Indices)
		.setIndexFormat(nvrhi::Format::R32_UINT)
		.setIndexCount(3u);
	Out.Geometry.setTriangles(triangles).setFlags(nvrhi::rt::GeometryFlags::Opaque);

	nvrhi::CommandListHandle upload = Device->createCommandList();
	upload->open();
	upload->writeBuffer(Out.Vertices, vertices, sizeof(vertices));
	upload->writeBuffer(Out.Indices, indices, sizeof(indices));
	upload->close();
	ExecuteAndWait(Device, upload);
	return true;
}

nvrhi::rt::AccelStructHandle CreateBlas (
	nvrhi::IDevice* Device,
	const STriangle& Triangle,
	nvrhi::rt::AccelStructBuildFlags Flags,
	const char* Name)
{
	nvrhi::rt::AccelStructDesc desc;
	desc.addBottomLevelGeometry(Triangle.Geometry).setBuildFlags(Flags).setDebugName(Name);
	return Device->createAccelStruct(desc);
}

nvrhi::rt::AccelStructHandle CreateDestination (nvrhi::IDevice* Device, const char* Name)
{
	nvrhi::rt::AccelStructDesc desc;
	desc.setCompactedSize(65536u)
		.setBuildFlags(
			nvrhi::rt::AccelStructBuildFlags::PreferFastTrace | nvrhi::rt::AccelStructBuildFlags::AllowCompaction)
		.setDebugName(Name);
	return Device->createAccelStruct(desc);
}
}


void TestCompaction (nvrhi::IDevice* Device, const std::filesystem::path& ShaderDir, CReport& Report)
{
	ID3D12Device* device = static_cast<ID3D12Device*>(Device->getNativeObject(nvrhi::ObjectTypes::D3D12_Device));
	ComPtr<ID3D12Device5> native;
	if (!device || FAILED(device->QueryInterface(IID_PPV_ARGS(&native))))
	{
		Report.Check(false, "BLAS compaction (check 2): ID3D12Device5");
		return;
	}

	// The mesh, in nvrhi buffers both builds read.
	const SMesh mesh = BuildMesh();
	auto makeInput = [&] (uint64_t Size, const char* Name)
	{
		nvrhi::BufferDesc desc;
		desc.byteSize = Size;
		desc.isAccelStructBuildInput = true;
		desc.initialState = nvrhi::ResourceStates::AccelStructBuildInput;
		desc.keepInitialState = true;
		desc.debugName = Name;
		return Device->createBuffer(desc);
	};
	nvrhi::BufferHandle vertices = makeInput(mesh.Vertices.size(), "CompactionVertices");
	nvrhi::BufferHandle indices = makeInput(mesh.Indices.size() * sizeof(uint32_t), "CompactionIndices");
	if (!vertices || !indices)
	{
		Report.Check(false, "BLAS compaction (check 2): mesh buffers created");
		return;
	}
	{
		nvrhi::CommandListHandle upload = Device->createCommandList();
		upload->open();
		upload->writeBuffer(vertices, mesh.Vertices.data(), mesh.Vertices.size());
		upload->writeBuffer(indices, mesh.Indices.data(), mesh.Indices.size() * sizeof(uint32_t));
		upload->close();
		ExecuteAndWait(Device, upload);
	}
	const SSection* s = mesh.Sections.data();
	Report.Info(
		"BLAS compaction (check 2): 4 sections, opaque %d %d %d %d, triangles %u %u %u %u, vertex offsets %u %u %u %u, index offsets %u %u %u %u, stride %u",
		s[0].bOpaque, s[1].bOpaque, s[2].bOpaque, s[3].bOpaque, s[0].IndexCount / 3u, s[1].IndexCount / 3u,
		s[2].IndexCount / 3u, s[3].IndexCount / 3u, s[0].VertexOffset, s[1].VertexOffset, s[2].VertexOffset,
		s[3].VertexOffset, s[0].IndexOffset, s[1].IndexOffset, s[2].IndexOffset, s[3].IndexOffset, kVertexStride);

	// The four BLASes, and the negative control.
	const D3D12_GPU_VIRTUAL_ADDRESS vertexAddress =
		static_cast<ID3D12Resource*>(vertices->getNativeObject(nvrhi::ObjectTypes::D3D12_Resource))
			->GetGPUVirtualAddress();
	const D3D12_GPU_VIRTUAL_ADDRESS indexAddress =
		static_cast<ID3D12Resource*>(indices->getNativeObject(nvrhi::ObjectTypes::D3D12_Resource))
			->GetGPUVirtualAddress();
	SNativeBlas nativeBlas, nativeCompacted, flipped;
	const bool bNative = BuildNative(
		Device, native.Get(), NativeGeometries(mesh, vertexAddress, indexAddress, ~0u), L"NativeBlas", nativeBlas)
		&& CompactNative(Device, native.Get(), nativeBlas, L"NativeBlasCompacted", nativeCompacted)
		&& BuildNative(Device, native.Get(), NativeGeometries(mesh, vertexAddress, indexAddress, kFlippedSection),
			L"NativeBlasFlipped", flipped);
	// The nvrhi pair twice: W5's bracket with automatic barriers off, then automatic barriers alone.
	const std::vector<nvrhi::rt::GeometryDesc> geometries = NvrhiGeometries(mesh, vertices, indices);
	uint64_t nvrhiCompactedSize = 0u, automaticCompactedSize = 0u;
	nvrhi::rt::AccelStructHandle nvrhiBlas = BuildNvrhi(Device, geometries, false, "NvrhiBlas", nvrhiCompactedSize);
	nvrhi::rt::AccelStructHandle nvrhiCompacted =
		nvrhiBlas ? CompactNvrhi(Device, nvrhiBlas, nvrhiCompactedSize, false, "NvrhiBlasCompacted") : nullptr;
	nvrhi::rt::AccelStructHandle automaticBlas =
		BuildNvrhi(Device, geometries, true, "NvrhiBlasAutomatic", automaticCompactedSize);
	nvrhi::rt::AccelStructHandle automaticCompacted = automaticBlas
		? CompactNvrhi(Device, automaticBlas, automaticCompactedSize, true, "NvrhiBlasAutomaticCompacted")
		: nullptr;
	if (!bNative || !nvrhiBlas || !nvrhiCompacted || !automaticBlas || !automaticCompacted)
	{
		Report.Check(
			false,
			"BLAS compaction (check 2): the BLASes were built and compacted (native %d, nvrhi %d, nvrhi compacted %d, "
			"automatic barriers %d, automatic barriers compacted %d)",
			bNative, nvrhiBlas != nullptr, nvrhiCompacted != nullptr, automaticBlas != nullptr,
			automaticCompacted != nullptr);
		return;
	}
	const uint64_t nvrhiResultSize =
		static_cast<ID3D12Resource*>(nvrhiBlas->getNativeObject(nvrhi::ObjectTypes::D3D12_Resource))->GetDesc().Width;
	Report.Info(
		"BLAS compaction (check 2): result buffers %llu bytes native (aligned to 256), %llu nvrhi; compacted sizes %llu native, %llu nvrhi, "
		"%llu nvrhi with automatic barriers; the flipped control compacts to %llu",
		(unsigned long long)nativeBlas.ResultSize, (unsigned long long)nvrhiResultSize,
		(unsigned long long)nativeBlas.CompactedSize, (unsigned long long)nvrhiCompactedSize,
		(unsigned long long)automaticCompactedSize, (unsigned long long)flipped.CompactedSize);
	Report.Check(
		nativeBlas.CompactedSize != 0u && nativeBlas.CompactedSize == nvrhiCompactedSize
			&& nativeBlas.CompactedSize < nativeBlas.ResultSize,
		"BLAS compaction (check 2): the compacted size the nvrhi build call wrote equals the native build's (%llu bytes, of %llu)",
		(unsigned long long)nvrhiCompactedSize, (unsigned long long)nativeBlas.ResultSize);
	Report.Check(
		automaticCompactedSize == nativeBlas.CompactedSize,
		"BLAS compaction (check 2): with automatic barriers, the compacted size the build call wrote equals the native build's (%llu bytes)",
		(unsigned long long)automaticCompactedSize);
	Report.Check(
		nvrhiCompacted->isCompacted() && !nvrhiBlas->isCompacted() && automaticCompacted->isCompacted()
			&& !automaticBlas->isCompacted(),
		"BLAS compaction (check 2): compactAccelStruct marks only its destination compacted");

	// The rays.
	std::vector<uint8_t> dxil;
	std::string errors;
	if (!CompileShader(EBackend::D3D12, ShaderDir, { L"Compaction.hlsl", L"main", L"cs_6_6", {} }, dxil, errors))
	{
		Report.Check(false, "BLAS compaction (check 2): compile Compaction.hlsl: %s", errors.c_str());
		return;
	}
	SRayPass pass;
	nvrhi::ShaderHandle shader = Device->createShader(
		nvrhi::ShaderDesc().setShaderType(nvrhi::ShaderType::Compute).setEntryName("main"), dxil.data(), dxil.size());
	nvrhi::BindingLayoutDesc layoutDesc;
	layoutDesc.setVisibility(nvrhi::ShaderType::Compute)
		.addItem(nvrhi::BindingLayoutItem::PushConstants(0u, sizeof(SPush)))
		.addItem(nvrhi::BindingLayoutItem::RayTracingAccelStruct(0u))
		.addItem(nvrhi::BindingLayoutItem::StructuredBuffer_UAV(0u));
	pass.Layout = Device->createBindingLayout(layoutDesc);
	nvrhi::ComputePipelineDesc pipelineDesc;
	pipelineDesc.setComputeShader(shader).addBindingLayout(pass.Layout);
	pass.Pipeline = shader && pass.Layout ? Device->createComputePipeline(pipelineDesc) : nullptr;

	// The native BLASes enter their TLAS by address: one instance each, filled as for the nvrhi ones.
	nvrhi::rt::InstanceDesc instances[3];
	ID3D12Resource* const natives[3] = { nativeBlas.Result.Get(), nativeCompacted.Result.Get(), flipped.Result.Get() };
	for (uint32_t i = 0u; i < 3u; ++i)
	{
		instances[i].setInstanceMask(0x01u).setFlags(nvrhi::rt::InstanceFlags::TriangleCullDisable);
		instances[i].blasDeviceAddress = natives[i]->GetGPUVirtualAddress();
	}
	nvrhi::BufferDesc instanceDesc;
	instanceDesc.byteSize = sizeof(instances);
	instanceDesc.isAccelStructBuildInput = true;
	instanceDesc.initialState = nvrhi::ResourceStates::AccelStructBuildInput;
	instanceDesc.keepInitialState = true;
	instanceDesc.debugName = "CompactionInstances";
	nvrhi::BufferHandle instanceBuffer = Device->createBuffer(instanceDesc);
	if (!pass.Pipeline || !instanceBuffer)
	{
		Report.Check(false, "BLAS compaction (check 2): ray query pipeline and instance buffer created");
		return;
	}
	{
		nvrhi::CommandListHandle upload = Device->createCommandList();
		upload->open();
		upload->writeBuffer(instanceBuffer, instances, sizeof(instances));
		upload->close();
		ExecuteAndWait(Device, upload);
	}

	const std::vector<uint32_t> nativeHits =
		TraceGrid(Device, pass, nullptr, instanceBuffer, 0u * sizeof(nvrhi::rt::InstanceDesc), "TlasNative");
	const std::vector<uint32_t> nativeCompactedHits =
		TraceGrid(Device, pass, nullptr, instanceBuffer, 1u * sizeof(nvrhi::rt::InstanceDesc), "TlasNativeCompacted");
	const std::vector<uint32_t> flippedHits =
		TraceGrid(Device, pass, nullptr, instanceBuffer, 2u * sizeof(nvrhi::rt::InstanceDesc), "TlasNativeFlipped");
	const std::vector<uint32_t> nvrhiHits = TraceGrid(Device, pass, nvrhiBlas, nullptr, 0u, "TlasNvrhi");
	const std::vector<uint32_t> nvrhiCompactedHits =
		TraceGrid(Device, pass, nvrhiCompacted, nullptr, 0u, "TlasNvrhiCompacted");
	const std::vector<uint32_t> automaticHits =
		TraceGrid(Device, pass, automaticBlas, nullptr, 0u, "TlasNvrhiAutomatic");
	const std::vector<uint32_t> automaticCompactedHits =
		TraceGrid(Device, pass, automaticCompacted, nullptr, 0u, "TlasNvrhiAutomaticCompacted");

	// The reference must have hits, misses and non-opaque candidates, or the comparisons below prove nothing.
	const SComparison reference = Compare(nativeHits, nativeHits);
	Report.Check(
		reference.HitDiffer == 0u && reference.Hits > 0u && reference.Hits < reference.Rays
			&& reference.Candidates > 0u,
		"BLAS compaction (check 2): the native reference has hits and misses (%u hits of %u rays) and offers non-opaque candidates (%llu)",
		reference.Hits, reference.Rays, (unsigned long long)reference.Candidates);
	ReportComparison(
		"nvrhi BLAS against the native one", Compare(nativeHits, nvrhiHits), nativeHits, nvrhiHits, Report);
	ReportComparison(
		"native compacted against native", Compare(nativeHits, nativeCompactedHits), nativeHits, nativeCompactedHits,
		Report);
	ReportComparison(
		"nvrhi compacted against native", Compare(nativeHits, nvrhiCompactedHits), nativeHits, nvrhiCompactedHits,
		Report);
	ReportComparison(
		"nvrhi BLAS with automatic barriers against native", Compare(nativeHits, automaticHits), nativeHits,
		automaticHits, Report);
	ReportComparison(
		"nvrhi compacted with automatic barriers against native", Compare(nativeHits, automaticCompactedHits),
		nativeHits, automaticCompactedHits, Report);

	// Negative control: the same comparison against the BLAS whose section 1 was made opaque. Both halves of the
	// comparison must see it.
	const SComparison control = Compare(nativeHits, flippedHits);
	Report.Check(
		control.HitDiffer > 0u && control.CandidatesDiffer > 0u,
		"BLAS compaction (check 2) negative control: section %u made opaque "
		"changes %u of %u hit records and the candidate counts of %u rays",
		kFlippedSection, control.HitDiffer, control.Rays, control.CandidatesDiffer);
}

void TestCompactionControls (nvrhi::IDevice* Device, CReport& Report)
{
	using EFlags = nvrhi::rt::AccelStructBuildFlags;
	const EFlags flags = EFlags::PreferFastTrace | EFlags::AllowCompaction;

	// Two more nvrhi devices over the same D3D12 device and queue, both reporting to a capture of their own:
	// one with the validation layer, one without it, for the D3D12 backend's own checks.
	ID3D12Device* native = static_cast<ID3D12Device*>(Device->getNativeObject(nvrhi::ObjectTypes::D3D12_Device));
	ID3D12CommandQueue* queue = static_cast<ID3D12CommandQueue*>(
		Device->getNativeQueue(nvrhi::ObjectTypes::D3D12_CommandQueue, nvrhi::CommandQueue::Graphics));
	CMessageCapture validatedCapture, plainCapture;
	auto createDevice = [&] (CMessageCapture& Capture)
	{
		nvrhi::d3d12::DeviceDesc desc;
		desc.errorCB = &Capture;
		desc.pDevice = native;
		desc.pGraphicsCommandQueue = queue;
		desc.enableEnhancedBarriers = false;
		return native && queue ? nvrhi::d3d12::createDevice(desc) : nullptr;
	};
	nvrhi::DeviceHandle validated = createDevice(validatedCapture);
	nvrhi::DeviceHandle plain = createDevice(plainCapture);
	if (validated)
	{
		validated = nvrhi::validation::createValidationLayer(validated);
	}
	STriangle triangle, plainTriangle;
	if (!validated || !plain || !CreateTriangle(validated, triangle) || !CreateTriangle(plain, plainTriangle))
	{
		Report.Check(false, "BLAS compaction controls: devices of their own and their geometry created");
		return;
	}
	validatedCapture.Messages.clear();
	plainCapture.Messages.clear();

	nvrhi::rt::AccelStructHandle blas = CreateBlas(validated, triangle, flags, "ControlBlas");
	// The output past the buffer gets a BLAS of its own: should validation let it through, the BLAS counts as
	// built, and the controls after it would fail for that reason instead of their own.
	nvrhi::rt::AccelStructHandle overflowBlas = CreateBlas(validated, triangle, flags, "ControlOverflowBlas");
	nvrhi::rt::AccelStructHandle blasWithoutCompaction =
		CreateBlas(validated, triangle, EFlags::PreferFastTrace, "ControlBlasWithoutCompaction");
	nvrhi::rt::AccelStructHandle destination = CreateDestination(validated, "ControlDestination");
	nvrhi::rt::AccelStructDesc tlasDesc;
	tlasDesc.setTopLevelMaxInstances(1u).setBuildFlags(EFlags::PreferFastTrace).setDebugName("ControlTlas");
	nvrhi::rt::AccelStructHandle tlas = validated->createAccelStruct(tlasDesc);
	nvrhi::BufferDesc sizeDesc;
	sizeDesc.byteSize = 16u;
	sizeDesc.canHaveUAVs = true;
	sizeDesc.debugName = "ControlCompactedSize";
	nvrhi::BufferHandle sizeBuffer = validated->createBuffer(sizeDesc);
	sizeDesc.canHaveUAVs = false;
	sizeDesc.debugName = "ControlCompactedSizeWithoutUavs";
	nvrhi::BufferHandle sizeBufferWithoutUavs = validated->createBuffer(sizeDesc);
	if (!blas || !overflowBlas || !blasWithoutCompaction || !destination || !tlas || !sizeBuffer
		|| !sizeBufferWithoutUavs || !validatedCapture.Messages.empty())
	{
		Report.Check(
			false, "BLAS compaction controls: the structures and buffers created without a message (%zu)",
			validatedCapture.Messages.size());
		return;
	}
	auto output = [] (nvrhi::IBuffer* Buffer, uint64_t Offset)
	{
		nvrhi::rt::AccelStructCompactedSizeOutput result;
		result.setBuffer(Buffer).setOffset(Offset);
		return result;
	};

	// Every call here is refused before it records anything, and the list is never executed.
	nvrhi::CommandListHandle commandList = validated->createCommandList();
	commandList->open();
	const nvrhi::rt::GeometryDesc* geometry = &triangle.Geometry;
	nvrhi::rt::AccelStructCompactedSizeOutput target = output(sizeBufferWithoutUavs, 0u);
	commandList->buildBottomLevelAccelStruct(blas, geometry, 1u, flags, &target);
	ExpectOneError(validatedCapture, "canHaveUAVs", "a compacted-size output in a buffer without UAVs", Report);
	target = output(sizeBuffer, 4u);
	commandList->buildBottomLevelAccelStruct(blas, geometry, 1u, flags, &target);
	ExpectOneError(validatedCapture, "at offset 4 ", "a compacted-size output at a misaligned offset", Report);
	target = output(sizeBuffer, 0u);
	commandList->buildBottomLevelAccelStruct(blasWithoutCompaction, geometry, 1u, EFlags::PreferFastTrace, &target);
	ExpectOneError(
		validatedCapture, "AllowCompaction", "a compacted-size output for a BLAS created without AllowCompaction",
		Report);
	commandList->buildBottomLevelAccelStruct(blas, geometry, 1u, EFlags::PreferFastTrace, &target);
	ExpectOneError(
		validatedCapture, "AllowCompaction", "a compacted-size output for a build without AllowCompaction", Report);
	commandList->buildBottomLevelAccelStruct(destination, geometry, 1u, flags);
	ExpectOneError(validatedCapture, "compaction destination", "a build into a compaction destination", Report);
	commandList->compactAccelStruct(destination, blas);
	ExpectOneError(validatedCapture, "before it was built", "compacting a BLAS that was never built", Report);
	commandList->compactAccelStruct(blas, blas);
	ExpectOneError(validatedCapture, "into itself", "compacting a BLAS into itself", Report);
	nvrhi::rt::InstanceDesc instance;
	instance.setInstanceMask(0x01u).setBLAS(destination);
	commandList->buildTopLevelAccelStruct(tlas, &instance, 1u, tlas->getDesc().buildFlags);
	ExpectOneError(
		validatedCapture, "never built", "a TLAS over a compaction destination nothing was compacted into", Report);
	commandList->close();
	commandList = nullptr;

	nvrhi::rt::AccelStructDesc compactedTlasDesc = tlasDesc;
	compactedTlasDesc.setCompactedSize(65536u).setDebugName("ControlCompactedTlas");
	nvrhi::rt::AccelStructHandle compactedTlas = validated->createAccelStruct(compactedTlasDesc);
	ExpectOneError(validatedCapture, "compactedSize", "a TLAS created with compactedSize", Report);
	Report.Check(compactedTlas == nullptr, "BLAS compaction controls: no TLAS is created with compactedSize");

	// A BLAS created with AllowCompaction, built without it (valid, and executed), cannot be compacted.
	commandList = validated->createCommandList();
	commandList->open();
	commandList->buildBottomLevelAccelStruct(blas, geometry, 1u, EFlags::PreferFastTrace);
	commandList->close();
	ExecuteAndWait(validated, commandList);
	Report.Check(
		validatedCapture.Messages.empty(),
		"BLAS compaction controls: a BLAS created with AllowCompaction builds without it (%zu messages)",
		validatedCapture.Messages.size());
	validatedCapture.Messages.clear();
	commandList = validated->createCommandList();
	commandList->open();
	commandList->compactAccelStruct(destination, blas);
	ExpectOneError(validatedCapture, "AllowCompaction", "compacting a BLAS whose build lacked AllowCompaction", Report);
	commandList->close();
	commandList = nullptr;

	// Without the validation layer the D3D12 backend refuses a build into a compaction destination itself: the
	// buffer was sized for a compacted copy, and the build would overrun it. Not executed either way.
	nvrhi::rt::AccelStructHandle plainDestination = CreateDestination(plain, "ControlPlainDestination");
	if (!plainDestination || !plainCapture.Messages.empty())
	{
		Report.Check(
			false, "BLAS compaction controls: a compaction destination created without validation (%zu messages)",
			plainCapture.Messages.size());
		return;
	}
	commandList = plain->createCommandList();
	commandList->open();
	commandList->buildBottomLevelAccelStruct(plainDestination, &plainTriangle.Geometry, 1u, flags);
	ExpectOneError(
		plainCapture, "compaction destination", "without the validation layer, a build into a compaction destination",
		Report);
	commandList->close();
	commandList = nullptr;

	// Last: an aligned offset whose end wraps past 2^64. Let through, the build would carry a postbuild address
	// just below the buffer, which the debug layer reports and which ended the process once.
	commandList = validated->createCommandList();
	commandList->open();
	target = output(sizeBuffer, ~uint64_t(7u));
	commandList->buildBottomLevelAccelStruct(overflowBlas, geometry, 1u, flags, &target);
	ExpectOneError(
		validatedCapture, "at offset 18446744073709551608 ",
		"a compacted-size output at an aligned offset near 2^64, past the buffer", Report);
	commandList->close();
	commandList = nullptr;

	validated->waitForIdle();
	plain->waitForIdle();
}
}
