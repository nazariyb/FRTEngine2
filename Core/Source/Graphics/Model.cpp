#include "Model.h"

#include <cstring>
#include <source_location>
#include <span>
#include <utility>
#include <vector>

#include "Mesh.h"
#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetId.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Assets/Runtime/LoadPipeline.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Types/MaterialType.h"
#include "Assets/Types/MeshDerived.h"
#include "Assets/Types/MeshTypes.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Engine/AssetStage.h"
#include "Hash/StableHash.h"
#include "Log/Log.h"
#include "Render/MaterialLibrary.h"


// The model and mesh payloads' construction at run time (Model.h, Mesh.h; AssetManager-Design §8.14, §14.3; M9a decisions 3, 5,
// 34): MakeMesh, the transients of FromMesh and the model façade. A model file is never imported at run time any more: its
// Translate step and the Mesh and Model builders made the cooked mesh and model the asset types load (decision 18).
namespace frt::graphics
{
namespace
{
// A stream copied into a CAssetHeap block of exactly its bytes; an empty block for an empty stream.
assets::SAssetHeapBlock CopyToBlock (const void* Data, uint64 Bytes)
{
	if (Bytes == 0u)
	{
		return {};
	}
	assets::SAssetHeapBlock block = assets::CAssetHeap::Get().Allocate(Bytes, 16u,
		assets::SAssetHeapTag { assets::EAssetHeapClass::Payload, static_cast<uint16>(assets::EAssetTypeIndex::Mesh), 0u });
	if (block.IsValid())
	{
		std::memcpy(block.GetData(), Data, static_cast<size_t>(Bytes));
	}
	return block;
}

// A span's bytes as a chunk of their own: its block when the span is that whole block (MakeMesh's, a cooked mesh's streams),
// else a copy.
template <typename T>
assets::SAssetHeapBlock ToChunk (const assets::TAssetSpan<T>& Span)
{
	const uint64 bytes = uint64 { Span.size() } * sizeof(T);
	if (bytes == 0u)
	{
		return {};
	}
	if (Span.Block.IsValid() && Span.Block.GetData() == static_cast<const void*>(Span.Data) && Span.Block.GetSize() == bytes)
	{
		return Span.Block;
	}
	return CopyToBlock(Span.Data, bytes);
}

/**
 * The id a transient's Header names an import by, matched to the slot its caller holds (STransientImport: any id with a
 * GUID; decision 34): the slot's own SAssetId when it has one (a transient's derived id), else a stand-in derived from its
 * Id64 (a catalog slot carries no SAssetId), which only this transient's import table ever names.
 */
assets::SAssetId ImportIdOf (const assets::CSlotTable& Table, assets::HAsset Slot)
{
	const assets::SAssetId own = Table.GetAssetId(Slot);
	if (own.Guid.IsValid())
	{
		return own;
	}
	return assets::SAssetId { assets::MakeDerivedGuid(assets::SGuid {}, "FromMesh.Import", FString::Format("{:016x}", Table.GetId64(Slot).Value).View()), 0u };
}

// Header chunk bytes into a block of their own.
assets::SAssetHeapBlock HeaderBlock (const std::vector<uint8>& Bytes)
{
	assets::SAssetHeapBlock block = assets::CAssetHeap::Get().Allocate(Bytes.size(), 16u,
		assets::SAssetHeapTag { assets::EAssetHeapClass::Decode, static_cast<uint16>(assets::EAssetTypeIndex::Mesh), 0u });
	if (block.IsValid())
	{
		std::memcpy(block.GetData(), Bytes.data(), Bytes.size());
	}
	return block;
}
}


SMesh MakeMesh (std::span<const SVertex> Vertices, std::span<const uint32> Indices)
{
	if (Vertices.empty() || Indices.empty())
	{
		return SMesh {};
	}
	SMesh mesh;
	const assets::SAssetHeapBlock vertices = CopyToBlock(Vertices.data(), Vertices.size_bytes());
	const assets::SAssetHeapBlock indices = CopyToBlock(Indices.data(), Indices.size_bytes());
	SMeshSection section;
	section.IndexOffset = 0u;
	section.IndexCount = static_cast<uint32>(Indices.size());
	section.VertexOffset = 0u;
	section.VertexCount = static_cast<uint32>(Vertices.size());
	section.MaterialIndex = 0u;
	const assets::SAssetHeapBlock sections = CopyToBlock(&section, sizeof(section));
	if (!vertices.IsValid() || !indices.IsValid() || !sections.IsValid())
	{
		return SMesh {};
	}
	mesh.Vertices = assets::MakeAssetSpan<SVertex>(vertices, 0u, Vertices.size());
	mesh.Indices = assets::MakeAssetSpan<uint32>(indices, 0u, Indices.size());
	mesh.Sections = assets::MakeAssetSpan<SMeshSection>(sections, 0u, 1u);
	return mesh;
}


assets::TAssetPtr<SRenderModel> SRenderModel::LoadFromFile (const std::filesystem::path& File, CMaterialLibrary& Library)
{
	// Decision 5: the façade's one rule, through the library's attached asset manager (null when detached).
	return assets::TAssetPtr<SRenderModel>::FromSlot(CMaterialLibrary::CEngineAccess(Library).LoadAsset(File, assets::EAssetTypeIndex::Model));
}

assets::TAssetPtr<SRenderModel> SRenderModel::FromMesh (SMesh&& Mesh, assets::TAssetPtr<SMaterial> Material)
{
	assets::CStreamableManager* const manager = assets::detail::GetCurrentStreamableManager();
	const assets::CSlotTable* const table = assets::CSlotTable::GetCurrent();
	if (manager == nullptr || table == nullptr || !table->IsStarted())
	{
		return {};
	}
	const SMesh mesh = std::move(Mesh);

	// The mesh completed through the one function the Mesh builder uses (decisions 18, 34): the RT records, the bounds and
	// each section's area, centroid and bounds. A mesh without a section but with triangles gets one over all of them (a
	// game's own SMesh built before MakeMesh existed is not possible: MakeMesh is the one way); the empty mesh keeps none.
	const std::span<const SVertex> vertices = mesh.Vertices.AsSpan();
	const std::span<const uint32> indices = mesh.Indices.AsSpan();
	const bool bEmpty = vertices.empty() || indices.empty();
	std::vector<SMeshSection> sections;
	if (!bEmpty)
	{
		sections.assign(mesh.Sections.begin(), mesh.Sections.end());
		if (sections.empty())
		{
			SMeshSection all;
			all.IndexCount = static_cast<uint32>(indices.size());
			all.VertexCount = static_cast<uint32>(vertices.size());
			sections.push_back(all);
		}
	}
	assets::SMeshDerived derived;
	if (!bEmpty)
	{
		assets::ComputeMeshDerived(vertices, indices, sections, derived);
	}

	// Laid out as a cooked mesh (decision 34): the Header, then the streams - the vertex and index blocks themselves where the
	// spans are whole blocks (no copy), the RT records in a block of their own.
	assets::SCookedMesh cooked;
	cooked.VertexCount = bEmpty ? 0u : static_cast<uint32>(vertices.size());
	cooked.IndexCount = bEmpty ? 0u : static_cast<uint32>(indices.size());
	cooked.RtLayout = bEmpty ? assets::ERtVertexLayout::None : assets::ERtVertexLayout::Rt28;
	cooked.Flags = bEmpty ? 0u : assets::MeshFlagHasRtStream;
	cooked.BoundsMin[0] = derived.BoundsMin.x;
	cooked.BoundsMin[1] = derived.BoundsMin.y;
	cooked.BoundsMin[2] = derived.BoundsMin.z;
	cooked.BoundsMax[0] = derived.BoundsMax.x;
	cooked.BoundsMax[1] = derived.BoundsMax.y;
	cooked.BoundsMax[2] = derived.BoundsMax.z;
	cooked.Sections = std::move(sections);
	std::vector<uint8> header;
	FString error;
	if (!assets::WriteCookedMesh(cooked, header, &error))
	{
		log::Error(log::Assets, "{} FromMesh: the mesh is no mesh a loader takes: {}", FormatDiagnosticCode(assets::Load001), error);
		return {};
	}
	std::vector<assets::SAssetHeapBlock> chunks;
	chunks.push_back(HeaderBlock(header));
	chunks.push_back(bEmpty ? assets::SAssetHeapBlock {} : ToChunk(mesh.Vertices));
	chunks.push_back(bEmpty ? assets::SAssetHeapBlock {} : ToChunk(mesh.Indices));
	if (!bEmpty)
	{
		chunks.push_back(CopyToBlock(derived.RtVertices.data(), derived.RtVertices.size()));
	}

	// Identities (decision 34; unchanged by M9b decision 20): the mesh's hashes its streams, not its sections. Identical calls
	// share the slot of a registration still held (M9b decision 19: RegisterTransient confirms the bytes, so equal streams with
	// other sections register apart); on a match the chunks made here go back to the heap with this call's blocks.
	const uint64 vertexHash = hash::Xxh3_64(std::span<const uint8>(reinterpret_cast<const uint8*>(vertices.data()), vertices.size_bytes()));
	const uint64 meshHash = hash::Xxh3_64(std::span<const uint8>(reinterpret_cast<const uint8*>(indices.data()), indices.size_bytes()), vertexHash);
	assets::CStreamableHandle meshHandle = CAssetStage::RegisterTransient(*manager, assets::SDerivedIdentity { "FromMesh", meshHash },
		assets::MeshTypeName, chunks, {}, std::source_location::current());
	const assets::HAsset meshSlot = meshHandle.GetSlot(0u);
	if (!meshSlot.IsValid())
	{
		return {};
	}

	// Its material, or the transient default SMaterial{} (M7 decision 46): one slot for every call while one is held (M9b
	// decision 19), where M9a made one per call.
	assets::CStreamableHandle materialHandle;
	assets::HAsset materialSlot = Material.GetHandle().Handle;
	if (!Material.IsValid())
	{
		const assets::SAssetHeapBlock materialChunk = assets::MakeTransientMaterialChunk(SMaterial {});
		materialHandle = CAssetStage::RegisterTransient(*manager, assets::SDerivedIdentity { "Material.Default", hash::Xxh3_64(FStringView()) },
			FStringView("frt.Material"), std::span<const assets::SAssetHeapBlock>(&materialChunk, 1u), {}, std::source_location::current());
		materialSlot = materialHandle.GetSlot(0u);
	}

	// The model (decision 21's cooked form): import 0 the mesh, import 1 the material, both named by the ids its imports
	// match (STransientImport), each pinned with a private ref while the model lives.
	std::vector<assets::STransientImport> imports;
	assets::SCookedModel model;
	model.MeshImport = 0u;
	imports.push_back(assets::STransientImport { ImportIdOf(*table, meshSlot), meshSlot });
	model.Imports.push_back(assets::SCookedImport { imports.back().Authored.Guid, imports.back().Authored.SubId });
	if (materialSlot.IsValid())
	{
		imports.push_back(assets::STransientImport { ImportIdOf(*table, materialSlot), materialSlot });
		model.Imports.push_back(assets::SCookedImport { imports.back().Authored.Guid, imports.back().Authored.SubId });
		model.MaterialImports.push_back(1u);
	}
	std::vector<uint8> modelHeader;
	if (!assets::WriteCookedModel(model, modelHeader, &error))
	{
		log::Error(log::Assets, "{} FromMesh: the model is no model a loader takes: {}", FormatDiagnosticCode(assets::Load001), error);
		return {};
	}
	const assets::SAssetHeapBlock modelChunk = HeaderBlock(modelHeader);
	const uint64 modelHash = hash::Xxh3_64(FString::Format("{:016x}{:016x}", table->GetId64(meshSlot).Value,
		materialSlot.IsValid() ? table->GetId64(materialSlot).Value : 0u).View());
	assets::CStreamableHandle modelHandle = CAssetStage::RegisterTransient(*manager, assets::SDerivedIdentity { "FromMesh.Model", modelHash },
		assets::ModelTypeName, std::span<const assets::SAssetHeapBlock>(&modelChunk, 1u), imports, std::source_location::current());
	// The model's slot holds its mesh and material now: the handles of both may go.
	return modelHandle.Get<SRenderModel>(0u);
}
}
