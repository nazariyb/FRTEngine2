#include "Assets/Types/MeshType.h"

#include <cstring>
#include <span>
#include <utility>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Runtime/SlotTable.h"
#include "BuildConfig.h"
#include "Graphics/Mesh.h"
#include "Graphics/Model.h"
#include "Memory/Memory.h"


// frt.Mesh's loader and the installed GpuGeometry pool (MeshType.h; AssetManager-Design §6.2, §8.5, §8.7, §8.9, §9.1; M9a
// decisions 3, 22, 23, 25, 33, 36, 37; pieces S0b and R9b).
//
// Decode (a worker) checks the Header chunk through ReadCookedMesh - the container, the payload's layouts, flags and size,
// the bulk table against the counts and every section's ranges - then that the chunks the pipeline read are the streams
// its bulk table names, each of its raw size, and passes the stream blocks through: no copy, the streams stay in the
// CAssetHeap blocks the reads filled (or the decoder decompressed). The one block it makes holds the counts, flags and
// bounds and the section table read field by field out of the Header (decision 20: the cooked section record is a byte
// layout, never a struct copy), so the Header goes with the decode. Finalize (the main thread) makes the payload,
// graphics::SMesh (Graphics/Mesh.h), in TLSF, whose TAssetSpans adopt those blocks, and with a pool
// installed admits the streams to it under the context's Owner and IssueOrder (IGeometryPool::Admit: no GPU object until a
// GPU use asks, decision 25); with none (the Headless hosts, a test) the mesh is CPU-only and Finalize succeeds (decision
// 37). The CPU bytes (the blocks and the TLSF payload) are the manager's charge; the pool sets the GpuGeometry column
// itself when it publishes (decision 23). Unload tells the installed pool - Remove for a payload of its own slot,
// CancelReplacement for a reload's shadow never swapped in (Slot != Owner), nothing for the old payload of a swap, whose
// buffers stay published until the replacement publishes (decision 33) - and with none it only frees the payload (the
// detach released every buffer). A mesh that cannot load is LOAD001 in dev builds and LOAD003 in a package, as a texture
// (§13.4: a package has nothing to rebuild); its slot serves the Failed placeholder, an empty mesh, as Loading does
// (decision 36).
namespace frt::assets
{
namespace
{
IGeometryPool* InstalledPool = nullptr;

constexpr uint32 MeshLoadFailure = FRT_WITH_DEV_TOOLS ? Load001 : Load003;

static_assert(sizeof(graphics::SVertex) == SVertexBytes, "a cooked Vertex72 record is one SVertex");
static_assert(sizeof(graphics::SMeshSection) == CookedMeshSectionBytes);

// Decode's output blocks, in this order: the three streams as read (RtVertices empty without an RT stream), then the block
// Decode made: an SDecodedMesh followed by the section table.
enum EDecodedBlock : uint32
{
	VerticesBlock,
	IndicesBlock,
	RtVerticesBlock,
	DecodedBlock,
	DecodedBlockCount,
};


// The head of Decode's own block: what Finalize needs of the Header, which it no longer has.
struct SDecodedMesh
{
	uint32 VertexCount = 0u;
	uint32 IndexCount = 0u;
	uint32 SectionCount = 0u;
	uint32 Flags = 0u;
	DirectX::XMFLOAT3 BoundsMin = { 0.0f, 0.0f, 0.0f };
	DirectX::XMFLOAT3 BoundsMax = { 0.0f, 0.0f, 0.0f };
};


// The section table's offset in that block: past the head, 16-byte aligned.
constexpr uint64 DecodedSectionsOffset = (sizeof(SDecodedMesh) + 15u) / 16u * 16u;

EDecodeResult FailDecode (SDecodeOutput& Out, FString Text)
{
	Out.ErrorCode = MeshLoadFailure;
	Out.ErrorText = std::move(Text);
	return EDecodeResult::Failed;
}

EFinalizeResult FailFinalize (SFinalizeContext& Context, FString Text)
{
	Context.ErrorCode = MeshLoadFailure;
	Context.ErrorText = std::move(Text);
	return EFinalizeResult::Failed;
}

[[nodiscard]] std::span<const uint8> BytesOf (const SAssetHeapBlock& Block) noexcept
{
	return std::span<const uint8>(static_cast<const uint8*>(Block.GetData()), static_cast<size_t>(Block.GetSize()));
}

[[nodiscard]] uint64 SizeOf (const SAssetHeapBlock& Block) noexcept
{
	return Block.IsValid() ? Block.GetSize() : 0u;
}

// A transient mesh (FromMesh, decision 34) is a slot no id lookup finds (registered with bMapId false); a cooked mesh's
// slot, and a reload's Owner, is the one its id maps to.
[[nodiscard]] bool IsTransientSlot (const SFinalizeContext& Context) noexcept
{
	const CSlotTable* const table = CSlotTable::GetCurrent();
	return table != nullptr && table->Find(Context.Id) != Context.Owner;
}

// The mesh's mount path or transient name for the pool's buffer names and lines (dev builds keep slot names; Release none).
[[nodiscard]] FStringView DebugNameOf (HAsset Owner) noexcept
{
#if FRT_WITH_DEV_TOOLS
	const CSlotTable* const table = CSlotTable::GetCurrent();
	return table != nullptr ? table->GetDebugName(Owner) : FStringView();
#else
	(void)Owner;
	return FStringView();
#endif
}


class CMeshType final : public IAssetType
{
public:
	CMeshType () noexcept
	{
		Info.Name = MeshTypeName;
		Info.TypeVersion = MeshTypeVersion;
		Info.Runtime = this;
	}

	virtual const SAssetTypeInfo& GetInfo () const override { return Info; }

	virtual EDecodeResult Decode (const SDecodeInput& In, SDecodeOutput& Out) const override
	{
		if (In.Chunks.empty() || !In.Chunks[0].IsValid())
		{
			return FailDecode(Out, FString("the mesh has no header chunk"));
		}
		SCookedMeshView mesh;
		FString error;
		if (!ReadCookedMesh(BytesOf(In.Chunks[0]), mesh, error))
		{
			return FailDecode(Out, FString::Format("its header is no cooked mesh: {}", error));
		}
		const uint32 bulkCount = mesh.GetBulkCount();
		if (In.Chunks.size() != static_cast<size_t>(bulkCount) + 1u)
		{
			return FailDecode(
				Out,
				FString::Format("{} bulk chunk(s) were read, its header names {}", In.Chunks.size() - 1u, bulkCount));
		}
		const uint64 expected[3] = {
			uint64 { mesh.VertexCount } * SVertexBytes, uint64 { mesh.IndexCount } * 4u,
			uint64 { mesh.VertexCount } * SRtVertexBytes
		};
		const FStringLiteral names[3] = { MeshVerticesValue, MeshIndicesValue, MeshRtVerticesValue };
		for (uint32 i = 0u; i < bulkCount; ++i)
		{
			const uint64 size = SizeOf(In.Chunks[1u + i]);
			if (size != expected[i])
			{
				return FailDecode(
					Out,
					FString::Format(
						"bulk chunk {} ({}) holds {} bytes, its header says {}", i + 1u, names[i], size, expected[i]));
			}
		}
		if (In.Heap == nullptr)
		{
			return FailDecode(Out, FString("no heap to decode into"));
		}
		const uint64 decodedBytes =
			DecodedSectionsOffset + uint64 { mesh.SectionCount } * sizeof(graphics::SMeshSection);
		SAssetHeapBlock decoded = In.Heap->Allocate(
			decodedBytes, 16u, SAssetHeapTag { EAssetHeapClass::Decode, In.Tag.AssetType, In.Tag.LoadSet });
		if (!decoded.IsValid())
		{
			return FailDecode(Out, FString::Format("no memory for the decoded mesh ({} bytes)", decodedBytes));
		}
		uint8* const bytes = static_cast<uint8*>(decoded.GetData());
		SDecodedMesh head;
		head.VertexCount = mesh.VertexCount;
		head.IndexCount = mesh.IndexCount;
		head.SectionCount = mesh.SectionCount;
		head.Flags = mesh.Flags;
		head.BoundsMin = { mesh.BoundsMin[0], mesh.BoundsMin[1], mesh.BoundsMin[2] };
		head.BoundsMax = { mesh.BoundsMax[0], mesh.BoundsMax[1], mesh.BoundsMax[2] };
		std::memcpy(bytes, &head, sizeof(head));
		auto* const sections = reinterpret_cast<graphics::SMeshSection*>(bytes + DecodedSectionsOffset);
		mesh.CopySections(std::span<graphics::SMeshSection>(sections, mesh.SectionCount));

		// The streams through as they were read (each block exactly its chunk), the Header left behind.
		Out.Blocks.clear();
		Out.Blocks.reserve(DecodedBlockCount);
		Out.Blocks.push_back(In.Chunks[1]);
		Out.Blocks.push_back(In.Chunks[2]);
		Out.Blocks.push_back(mesh.HasRtStream() ? In.Chunks[3] : SAssetHeapBlock {});
		Out.Blocks.push_back(std::move(decoded));
		Out.ResidentBytes = 0u;
		for (const SAssetHeapBlock& block : Out.Blocks)
		{
			Out.ResidentBytes += SizeOf(block);
		}
		return EDecodeResult::Ok;
	}

	virtual EFinalizeResult Finalize (SFinalizeContext& Context, SDecodeOutput&& In, void*& InOutPayload) const override
	{
		if (In.Blocks.size() != DecodedBlockCount || !In.Blocks[DecodedBlock].IsValid())
		{
			return FailFinalize(Context, FString("the decoded mesh is gone"));
		}
		if (memory::DefaultPool::GetPrimaryInstance() == nullptr)
		{
			return FailFinalize(Context, FString("no TLSF pool holds payloads on this thread"));
		}
		SDecodedMesh head;
		std::memcpy(&head, In.Blocks[DecodedBlock].GetData(), sizeof(head));

		graphics::SMesh* const payload = memory::NewUnmanaged<graphics::SMesh>();
		payload->Vertices = MakeAssetSpan<graphics::SVertex>(In.Blocks[VerticesBlock], 0u, head.VertexCount);
		payload->Indices = MakeAssetSpan<uint32>(In.Blocks[IndicesBlock], 0u, head.IndexCount);
		if ((head.Flags & MeshFlagHasRtStream) != 0u)
		{
			payload->RtVertices =
				MakeAssetSpan<uint8>(In.Blocks[RtVerticesBlock], 0u, uint64 { head.VertexCount } * SRtVertexBytes);
		}
		payload->Sections =
			MakeAssetSpan<graphics::SMeshSection>(In.Blocks[DecodedBlock], DecodedSectionsOffset, head.SectionCount);
		payload->BoundsMin = head.BoundsMin;
		payload->BoundsMax = head.BoundsMax;
		payload->Flags = head.Flags;
		In.Blocks.clear();   // the payload's spans hold every block it needs

		if (IGeometryPool* const pool = InstalledPool)
		{
			SGeometryStreams streams;
			streams.Vertices = payload->Vertices;
			streams.Indices = payload->Indices;
			streams.RtVertices = payload->RtVertices;
			streams.Sections = payload->Sections;
			streams.BoundsMin = payload->BoundsMin;
			streams.BoundsMax = payload->BoundsMax;
			streams.bTransient = IsTransientSlot(Context);
			streams.bHasRtStream = payload->HasRtStream();   // the flag, never RtVertices.empty() (M9b decision 18)
			streams.DebugName = DebugNameOf(Context.Owner);
			pool->Admit(Context.Owner, Context.IssueOrder, streams);
		}
		InOutPayload = payload;
		return EFinalizeResult::Done;
	}

	virtual void Unload (void* Payload, SUnloadContext& Context) const override
	{
		if (Payload == nullptr)
		{
			return;
		}
		if (IGeometryPool* const pool = InstalledPool)
		{
			if (Context.bSwapped)
			{
				// The old version stays published until the replacement publishes; the pool releases it then (decision 33).
			}
			else if (Context.Slot != Context.Owner)
			{
				pool->CancelReplacement(Context.Owner);
			}
			else
			{
				pool->Remove(Context.Owner);
			}
		}
		auto* const mesh = static_cast<graphics::SMesh*>(Payload);
		mesh->~SMesh();   // the spans release their blocks (the pool keeps its own references while it needs them)
		memory::DestroyUnmanaged(mesh);
	}

	virtual const void* GetPlaceholder (
		EPlaceholder /*Kind*/,
		reflect::TypeId /*Type*/,
		reflect::TypeId /*RowType*/) const override
	{
		// Loading and Failed alike, an empty mesh (decision 36): it draws nothing.
		static const graphics::SMesh placeholder {};
		return &placeholder;
	}

	virtual IResidencyPool* GetPool () const override { return InstalledPool; }

	// What reloading the mesh costs: its CPU bytes (the streams and the section table) and the bytes the pool writes from
	// them (its three buffers, decision 23's 64 KiB rounding being a charge figure only), none for an empty mesh.
	virtual uint64 GetReloadCost (const void* Payload) const override
	{
		if (Payload == nullptr)
		{
			return 0u;
		}
		const auto& mesh = *static_cast<const graphics::SMesh*>(Payload);
		const uint64 vertexBytes = uint64 { mesh.Vertices.size() } * SVertexBytes;
		const uint64 indexBytes = uint64 { mesh.Indices.size() } * 4u;
		const uint64 cpu = vertexBytes + indexBytes + mesh.RtVertices.size()
			+ uint64 { mesh.Sections.size() } * sizeof(graphics::SMeshSection);
		const bool bWritten = !mesh.Vertices.empty() && !mesh.Indices.empty();
		const uint64 gpu = bWritten
			? vertexBytes + indexBytes + (mesh.HasRtStream() ? uint64 { mesh.Vertices.size() } * SRtVertexBytes : 0u)
			: 0u;
		return cpu + gpu;
	}

private:
	SAssetTypeInfo Info;
};
}


const IAssetType& GetMeshAssetType () noexcept
{
	static const CMeshType type;
	return type;
}

void SetGeometryPool (IGeometryPool* Pool) noexcept
{
	InstalledPool = Pool;
}

IGeometryPool* GetInstalledGeometryPool () noexcept
{
	return InstalledPool;
}
}
