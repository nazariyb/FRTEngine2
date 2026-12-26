#pragma once

/**
 * What the geometry runtime's tests feed and run on (M9a decisions 22-28, 30, 33; piece R9a). Header-only.
 *
 * MakeSyntheticMesh, in every configuration (the mesh type compiles into Headless too): a mesh's streams as its Finalize
 * admits them to the GpuGeometry pool (assets::SGeometryStreams: TAssetSpans over CAssetHeap blocks, the vertex, index and
 * RT streams one block each and the section table a fourth), their elements a pure function of the seed (each RT record
 * starting with its vertex's position, so a real device can build a BLAS over it), with copies of every byte so a test knows
 * what the GPU should receive.
 *
 * CFakeGeometryDevice (not Headless): the GpuGeometry pool's device side without a GPU (graphics::IGeometryDeviceOps), so
 * Core-Test proves the pool (Graphics/Render/Scene/GpuGeometryPool.h) over it. The pool's tests use it with CFakeIoBackend
 * (Assets/Runtime/FakeIoBackend.h), whose buffer writes land in the CFakeGpuBuffers this device creates.
 *
 * Create makes one CFakeGpuBuffer per non-empty stream, at exactly the size asked (zero bytes until written; an empty stream
 * gets none and a null NativeForIo), hands out fresh raw-SRV indices (FirstSrv + 2 x the set's index for the indices,
 * + 1 for the RT vertices: never reused, so a test names a set by them) and the buffers as NativeForIo; FailCreates makes the
 * next creates fail, DropRtNativeForIo makes the next ones give a set whose RT vertex buffer has no NativeForIo (a device side
 * that could not hand one out). Publish records the publication, the fence it waits on and a copy of each buffer's bytes at
 * that moment (what the GPU would read from then on: a publication before the last write landed shows as a copy that differs
 * from the source), appends the fence to the context's ExternalWaits as the nvrhi device side does, and counts a publication
 * whose fence was not reached yet. Release marks the set released and remembers how many writes had landed in each buffer, so a
 * write that lands after the release is counted. BuildBlas checks that its geometry is a published, unreleased set (a
 * violation otherwise), records the section count and opacity flags, and sizes the structure BlasBytesPerSection x sections
 * + BlasBaseBytes; RequestCompaction answers CompactedPercent of that (0 answers none); Compact makes a new structure of the
 * asked size and releases its source, as the nvrhi side does. Every set and structure lives as long as the device, so a late
 * write never touches freed memory. Every call is recorded in Ops, in order, with the frame number of the context it got.
 *
 * Main thread, like the pool; the fake I/O backend writes the buffers under its own lock, and a test reads them once the
 * writes' groups reported. Headless builds compile no pool, so the device is guarded like its users.
 */
#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <span>
#include <vector>

#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Runtime/AssetSpan.h"
#include "Assets/Types/MeshType.h"
#include "Assets/Types/MeshTypes.h"
#include "Containers/String.h"
#include "Graphics/Render/GraphicsCoreTypes.h"


namespace frt::test
{
// A mesh's streams as the pool takes them, and copies of their bytes.
struct SSyntheticMesh
{
	assets::SGeometryStreams Streams;   // DebugName empty: the pool names a mesh after its slot
	std::vector<uint8> VertexBytes;
	std::vector<uint8> IndexBytes;
	std::vector<uint8> RtVertexBytes;
	std::vector<graphics::SMeshSection> Sections;
};


/**
 * VertexCount vertices, IndexCount indices (each below VertexCount) in SectionCount sections of whole triangles (the last
 * takes the rest), RT records of assets::SRtVertexBytes each unless bRtStream is false, every byte a pure function of Seed;
 * Streams.bHasRtStream is bRtStream (M9b decision 18: what the pool reads; a test that wants the flag and the span to
 * disagree sets one of them afterwards); blocks from Heap (null: CAssetHeap::Get()). A zero count gives that stream the
 * empty span (an empty mesh).
 */
[[nodiscard]] inline SSyntheticMesh MakeSyntheticMesh (
	uint32 VertexCount,
	uint32 IndexCount,
	uint32 SectionCount = 1u,
	uint32 Seed = 1u,
	bool bRtStream = true,
	assets::CAssetHeap* Heap = nullptr)
{
	assets::CAssetHeap& heap = Heap != nullptr ? *Heap : assets::CAssetHeap::Get();
	const assets::SAssetHeapTag tag { assets::EAssetHeapClass::Test, 0u, 0u };
	uint64 state = 0x9E3779B97F4A7C15ull * (Seed + 1u);
	const auto next = [&state] ()
	{
		state = state * 6364136223846793005ull + 1442695040888963407ull;
		return static_cast<uint32>(state >> 32u);
	};
	SSyntheticMesh mesh;

	std::vector<graphics::SVertex> vertices(VertexCount);
	DirectX::XMFLOAT3 boundsMin = { 0.0f, 0.0f, 0.0f };
	DirectX::XMFLOAT3 boundsMax = { 0.0f, 0.0f, 0.0f };
	for (uint32 i = 0u; i < VertexCount; ++i)
	{
		float values[sizeof(graphics::SVertex) / sizeof(float)];
		for (float& value : values)
		{
			value = static_cast<float>(next() % 2001u) / 1000.0f - 1.0f;
		}
		static_assert(sizeof(values) == sizeof(graphics::SVertex));
		std::memcpy(&vertices[i], values, sizeof(values));
		boundsMin = {
			std::min(boundsMin.x, values[0]), std::min(boundsMin.y, values[1]), std::min(boundsMin.z, values[2])
		};
		boundsMax = {
			std::max(boundsMax.x, values[0]), std::max(boundsMax.y, values[1]), std::max(boundsMax.z, values[2])
		};
	}
	std::vector<uint32> indices(IndexCount);
	for (uint32& index : indices)
	{
		index = VertexCount != 0u ? next() % VertexCount : 0u;
	}
	std::vector<uint8> rt(bRtStream ? static_cast<size_t>(VertexCount) * assets::SRtVertexBytes : 0u);
	for (uint8& byte : rt)
	{
		byte = static_cast<uint8>(next() >> 24u);
	}
	// Each RT record starts with its vertex's position, as the kernel's do, so a BLAS built over the stream on a real device
	// (GpuGeometryPoolGpuTest) reads finite positions; the rest of the record stays seeded noise.
	for (size_t i = 0u; i < rt.size() / assets::SRtVertexBytes; ++i)
	{
		std::memcpy(rt.data() + i * assets::SRtVertexBytes, &vertices[i].Position, 3u * sizeof(float));
	}
	const uint32 triangles = IndexCount / 3u;
	const uint32 sections = IndexCount != 0u ? std::max(SectionCount, 1u) : 0u;
	for (uint32 s = 0u; s < sections; ++s)
	{
		graphics::SMeshSection& section = mesh.Sections.emplace_back();
		const uint32 first = triangles * s / sections;
		const uint32 upTo = triangles * (s + 1u) / sections;
		section.IndexOffset = first * 3u;
		section.IndexCount = s + 1u == sections ? IndexCount - first * 3u : (upTo - first) * 3u;
		section.VertexOffset = 0u;
		section.VertexCount = VertexCount;
		section.MaterialIndex = s;
		section.Area = static_cast<float>(next() % 1000u) / 10.0f;
		section.Centroid = { static_cast<float>(s), 0.5f, -0.5f };
		section.BoundsMin = boundsMin;
		section.BoundsMax = boundsMax;
	}

	// One block per stream, as a cooked mesh's decode leaves them, and the section table in a fourth.
	const auto adopt = [&heap, &tag] (const void* Bytes, uint64 Size, uint32 Align)
	{
		assets::SAssetHeapBlock block;
		if (Size != 0u)
		{
			block = heap.Allocate(Size, Align, tag);
			std::memcpy(block.GetData(), Bytes, static_cast<size_t>(Size));
		}
		return block;
	};
	const uint64 vertexBytes = static_cast<uint64>(vertices.size()) * sizeof(graphics::SVertex);
	const uint64 indexBytes = static_cast<uint64>(indices.size()) * sizeof(uint32);
	const uint64 sectionBytes = static_cast<uint64>(mesh.Sections.size()) * sizeof(graphics::SMeshSection);
	mesh.Streams.Vertices =
		assets::MakeAssetSpan<graphics::SVertex>(adopt(vertices.data(), vertexBytes, 16u), 0u, vertices.size());
	mesh.Streams.Indices = assets::MakeAssetSpan<uint32>(adopt(indices.data(), indexBytes, 16u), 0u, indices.size());
	mesh.Streams.RtVertices = assets::MakeAssetSpan<uint8>(adopt(rt.data(), rt.size(), 16u), 0u, rt.size());
	mesh.Streams.Sections = assets::MakeAssetSpan<graphics::SMeshSection>(
		adopt(mesh.Sections.data(), sectionBytes, 16u), 0u, mesh.Sections.size());
	mesh.Streams.BoundsMin = boundsMin;
	mesh.Streams.BoundsMax = boundsMax;
	// The flag the pool's RT code reads (M9b decision 18), as frt.Mesh's Admit sets it from SMesh::Flags: never the span.
	mesh.Streams.bHasRtStream = bRtStream;
	mesh.VertexBytes.assign(
		reinterpret_cast<const uint8*>(vertices.data()), reinterpret_cast<const uint8*>(vertices.data()) + vertexBytes);
	mesh.IndexBytes.assign(
		reinterpret_cast<const uint8*>(indices.data()), reinterpret_cast<const uint8*>(indices.data()) + indexBytes);
	mesh.RtVertexBytes = std::move(rt);
	return mesh;
}
}


#if !defined(FRT_HEADLESS)

#include "Assets/Runtime/FakeIoBackend.h"

#include "Graphics/Render/RenderContext.h"
#include "Graphics/Render/Scene/GpuGeometryPool.h"
#include "Platform/IoBackend.h"


namespace frt::test
{
class CFakeGeometryDevice final : public graphics::IGeometryDeviceOps
{
public:
	static constexpr uint32 FirstSrv = 2000u;
	static constexpr uint32 StreamCount = 3u;

	enum class EOp : uint8
	{
		Create,
		Publish,
		Release,
		BuildBlas,
		RequestCompaction,
		Compact,
		ReleaseBlas,
	};


	struct SOp
	{
		EOp Op = EOp::Create;
		uint32 Index = ~0u;   // the set's (Create, Publish, Release) or the structure's (the BLAS ops)
		FString Name;
		platform::SNativeFence Fence;
		uint64 Frame = 0u;   // the context's frame number (Publish, BuildBlas, Compact)
		uint64 Bytes = 0u;   // a structure's size (BuildBlas, Compact) or the answered compacted size
	};


	// One Create: a mesh's buffers.
	struct SBufferSet
	{
		std::unique_ptr<CFakeGpuBuffer> Buffers[StreamCount];   // by graphics::EGeometryStream; null for an empty stream
		uint64 Sizes[StreamCount] = { 0u, 0u, 0u };
		FString Name;
		uint32 IndexSrv = ~0u;
		uint32 RtVertexSrv = ~0u;
		bool bPublished = false;
		bool bReleased = false;
		uint32 WritesAtRelease[StreamCount] = { 0u, 0u, 0u };
		std::vector<uint8> AtPublish[StreamCount];   // each buffer's bytes when Publish was called
		platform::SNativeFence Fence;

		[[nodiscard]] std::vector<uint8> Read (graphics::EGeometryStream Stream) const
		{
			const CFakeGpuBuffer* const buffer = Buffers[static_cast<uint32>(Stream)].get();
			return buffer != nullptr ? buffer->Bytes : std::vector<uint8>();
		}

		[[nodiscard]] bool Owns (const void* Native) const noexcept
		{
			for (const std::unique_ptr<CFakeGpuBuffer>& buffer : Buffers)
			{
				if (buffer != nullptr && buffer.get() == Native)
				{
					return true;
				}
			}
			return false;
		}
	};


	// One BLAS: its build's inputs, or a compaction's copy.
	struct SBlas
	{
		uint32 Set = ~0u;   // the buffer set it was built over
		uint32 SectionCount = 0u;
		std::vector<uint8> OpaqueSections;
		FString Name;
		uint64 Bytes = 0u;
		uint64 BuildFrame = 0u;
		bool bCompactedCopy = false;
		bool bReleased = false;
	};


	// ---- graphics::IGeometryDeviceOps ----

	virtual graphics::SGeometryGpu Create (const graphics::SGeometryCreateDesc& Desc) override
	{
		const uint32 index = static_cast<uint32>(Sets.size());
		Ops.push_back(SOp { EOp::Create, index, FString(Desc.DebugName), {}, 0u, 0u });
		if (FailCreates > 0u)
		{
			--FailCreates;
			++FailedCreates;
			return {};
		}
		SBufferSet& set = Sets.emplace_back();
		set.Name = FString(Desc.DebugName);
		const uint64 sizes[StreamCount] = { Desc.VertexBytes, Desc.IndexBytes, Desc.RtVertexBytes };
		graphics::SGeometryGpu gpu;
		gpu.Index = index;
		for (uint32 stream = 0u; stream < StreamCount; ++stream)
		{
			set.Sizes[stream] = sizes[stream];
			if (sizes[stream] != 0u)
			{
				set.Buffers[stream] = std::make_unique<CFakeGpuBuffer>(sizes[stream]);
				gpu.NativeForIo[stream] = set.Buffers[stream]->GetNative();
			}
		}
		set.IndexSrv = Desc.IndexBytes != 0u ? FirstSrv + 2u * index : ~0u;
		set.RtVertexSrv = Desc.RtVertexBytes != 0u ? FirstSrv + 2u * index + 1u : ~0u;
		gpu.IndexSrv = set.IndexSrv;
		gpu.RtVertexSrv = set.RtVertexSrv;
		if (DropRtNativeForIo > 0u)
		{
			--DropRtNativeForIo;
			gpu.NativeForIo[static_cast<uint32>(graphics::EGeometryStream::RtVertices)] = nullptr;
		}
		return gpu;
	}

	virtual void Publish (
		const graphics::SGeometryGpu& Geometry,
		const platform::SNativeFence& Fence,
		graphics::CRenderContext& Render) override
	{
		SBufferSet* const set = Find(Geometry);
		Ops.push_back(SOp {
			EOp::Publish, Geometry.Index, set != nullptr ? set->Name : FString(), Fence, Render.FrameNumber, 0u
		});
		if (set == nullptr || set->bReleased || set->bPublished)
		{
			++Violations;
			return;
		}
		if (Fence.Fence == nullptr || GetFakeFenceCompletedValue(Fence) < Fence.Value)
		{
			++PublishedBeforeFence;
		}
		set->bPublished = true;
		set->Fence = Fence;
		for (uint32 stream = 0u; stream < StreamCount; ++stream)
		{
			set->AtPublish[stream] = set->Read(static_cast<graphics::EGeometryStream>(stream));
		}
		if (Render.ExternalWaits != nullptr)
		{
			Render.ExternalWaits->push_back(Fence);
		}
	}

	virtual void Release (const graphics::SGeometryGpu& Geometry) override
	{
		SBufferSet* const set = Find(Geometry);
		Ops.push_back(SOp { EOp::Release, Geometry.Index, set != nullptr ? set->Name : FString(), {}, 0u, 0u });
		if (set == nullptr || set->bReleased)
		{
			++Violations;
			return;
		}
		set->bReleased = true;
		for (uint32 stream = 0u; stream < StreamCount; ++stream)
		{
			set->WritesAtRelease[stream] = set->Buffers[stream] != nullptr ? set->Buffers[stream]->WritesLanded : 0u;
		}
	}

	virtual graphics::SBlasGpu BuildBlas (
		const graphics::SBlasBuildDesc& Desc,
		graphics::CRenderContext& Render) override
	{
		const uint32 index = static_cast<uint32>(Blases.size());
		const uint64 bytes = BlasBaseBytes + BlasBytesPerSection * Desc.Sections.size();
		Ops.push_back(SOp { EOp::BuildBlas, index, FString(Desc.DebugName), {}, Render.FrameNumber, bytes });
		const SBufferSet* const set = Find(Desc.Geometry);
		if (set == nullptr || set->bReleased || !set->bPublished)
		{
			++Violations;   // a BLAS over buffers nobody may read
		}
		if (FailBuilds > 0u)
		{
			--FailBuilds;
			return {};
		}
		SBlas& blas = Blases.emplace_back();
		blas.Set = Desc.Geometry.Index;
		blas.SectionCount = static_cast<uint32>(Desc.Sections.size());
		blas.OpaqueSections.assign(Desc.OpaqueSections.begin(), Desc.OpaqueSections.end());
		blas.Name = FString(Desc.DebugName);
		blas.Bytes = bytes;
		blas.BuildFrame = Render.FrameNumber;
		return graphics::SBlasGpu { index, bytes, nullptr };
	}

	virtual uint64 RequestCompaction (const graphics::SBlasGpu& Blas) override
	{
		SBlas* const blas = Find(Blas);
		const uint64 compacted = blas != nullptr ? blas->Bytes * CompactedPercent / 100u : 0u;
		Ops.push_back(
			SOp { EOp::RequestCompaction, Blas.Index, blas != nullptr ? blas->Name : FString(), {}, 0u, compacted });
		if (blas == nullptr || blas->bReleased)
		{
			++Violations;
		}
		return compacted;
	}

	virtual graphics::SBlasGpu Compact (
		const graphics::SBlasGpu& Blas,
		uint64 CompactedBytes,
		graphics::CRenderContext& Render) override
	{
		const uint32 index = static_cast<uint32>(Blases.size());
		SBlas* const source = Find(Blas);
		Ops.push_back(SOp {
			EOp::Compact, index, source != nullptr ? source->Name : FString(), {}, Render.FrameNumber, CompactedBytes
		});
		if (source == nullptr || source->bReleased)
		{
			++Violations;
			return {};
		}
		SBlas copy = *source;
		copy.Bytes = CompactedBytes;
		copy.bCompactedCopy = true;
		copy.bReleased = false;
		source->bReleased = true;   // the ops release the source (DeferRelease)
		Blases.push_back(std::move(copy));
		return graphics::SBlasGpu { index, CompactedBytes, nullptr };
	}

	virtual void ReleaseBlas (const graphics::SBlasGpu& Blas) override
	{
		SBlas* const blas = Find(Blas);
		Ops.push_back(SOp { EOp::ReleaseBlas, Blas.Index, blas != nullptr ? blas->Name : FString(), {}, 0u, 0u });
		if (blas == nullptr || blas->bReleased)
		{
			++Violations;
			return;
		}
		blas->bReleased = true;
	}

	// ---- What tests read ----

	[[nodiscard]] uint32 CountOps (EOp Op) const
	{
		uint32 count = 0u;
		for (const SOp& op : Ops)
		{
			count += op.Op == Op ? 1u : 0u;
		}
		return count;
	}

	// The names of the ops of one kind, in call order.
	[[nodiscard]] std::vector<FString> NamesOf (EOp Op) const
	{
		std::vector<FString> names;
		for (const SOp& op : Ops)
		{
			if (op.Op == Op)
			{
				names.push_back(op.Name);
			}
		}
		return names;
	}

	// Buffer sets created and not released.
	[[nodiscard]] uint32 GetLiveSetCount () const
	{
		uint32 count = 0u;
		for (const SBufferSet& set : Sets)
		{
			count += set.bReleased ? 0u : 1u;
		}
		return count;
	}

	// Structures built or compacted and not released.
	[[nodiscard]] uint32 GetLiveBlasCount () const
	{
		uint32 count = 0u;
		for (const SBlas& blas : Blases)
		{
			count += blas.bReleased ? 0u : 1u;
		}
		return count;
	}

	// Writes that landed in a buffer after its set was released (each a pool that released buffers still being written).
	[[nodiscard]] uint32 CountWritesAfterRelease () const
	{
		uint32 count = 0u;
		for (const SBufferSet& set : Sets)
		{
			for (uint32 stream = 0u; stream < StreamCount; ++stream)
			{
				count += set.bReleased && set.Buffers[stream] != nullptr
					? set.Buffers[stream]->WritesLanded - set.WritesAtRelease[stream]
					: 0u;
			}
		}
		return count;
	}

	// The set whose buffer Native is (a write's NativeResource); null for none of this device's.
	[[nodiscard]] const SBufferSet* FindByNative (const void* Native) const
	{
		for (const SBufferSet& set : Sets)
		{
			if (set.Owns(Native))
			{
				return &set;
			}
		}
		return nullptr;
	}

	[[nodiscard]] const SBufferSet* FindBySrv (uint32 IndexSrv) const
	{
		return IndexSrv >= FirstSrv && (IndexSrv - FirstSrv) / 2u < Sets.size()
			? &Sets[(IndexSrv - FirstSrv) / 2u]
			: nullptr;
	}

	std::vector<SBufferSet> Sets;
	std::vector<SBlas> Blases;
	std::vector<SOp> Ops;
	uint32 FailCreates = 0u;
	uint32 FailedCreates = 0u;
	uint32 DropRtNativeForIo = 0u;   // the next creates make their set but give its RT vertex buffer no native resource for I/O
	uint32 FailBuilds = 0u;
	uint64 BlasBaseBytes = 4096u;
	uint64 BlasBytesPerSection = 1024u;
	uint64 CompactedPercent = 50u;
	uint32 PublishedBeforeFence = 0u;
	uint32 Violations = 0u;   // a call on an unknown or released set or structure, a second publication, a BLAS over unpublished buffers

private:
	[[nodiscard]] SBufferSet* Find (const graphics::SGeometryGpu& Geometry)
	{
		return Geometry.Index < Sets.size() && Sets[Geometry.Index].IndexSrv == Geometry.IndexSrv
			? &Sets[Geometry.Index]
			: nullptr;
	}

	[[nodiscard]] SBlas* Find (const graphics::SBlasGpu& Blas)
	{
		return Blas.Index < Blases.size() && Blases[Blas.Index].Bytes == Blas.Bytes ? &Blases[Blas.Index] : nullptr;
	}
};
}

#endif
