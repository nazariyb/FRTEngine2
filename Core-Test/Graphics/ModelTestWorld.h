#pragma once

// Ready models for tests without an asset stage (M9a decisions 2, 3, 34): a streamable test world (Assets/Runtime/FakeCatalog.h)
// whose registry also holds Core's frt.Mesh, frt.Model and frt.Material with their loaders, so SRenderModel::FromMesh -
// which registers its transient mesh, model and default material through the current manager, by type name - makes Ready
// models whose payloads extraction, the scene and world clones read as they read cooked ones; AddCookedModel adds a cooked
// model and its cooked mesh to the world's catalog, for a test to request. The world must outlive every handle a test keeps
// (its ShutDown releases what it still holds).

#include <cstring>
#include <span>
#include <vector>

#include "Assets/Runtime/FakeCatalog.h"
#include "Assets/AssetId.h"
#include "Assets/Pipeline/Importers/GltfLabels.h"
#include "Assets/Types/MaterialType.h"
#include "Assets/Types/MeshType.h"
#include "Assets/Types/MeshTypes.h"
#include "Assets/Types/ModelType.h"
#include "Graphics/Mesh.h"
#include "Graphics/Model.h"


namespace frt::test
{
class CModelTestWorld
{
public:
	CModelTestWorld ()
	{
		MeshIndex = World.Types.Registry.Register(assets::GetMeshAssetType().GetInfo());
		ModelIndex = World.Types.Registry.Register(assets::GetModelAssetType().GetInfo());
		(void)World.Types.Registry.Register(assets::GetMaterialAssetType().GetInfo());
	}

	/**
	 * A mesh of SectionCount sections, each a triangle of its own (section s: vertices 3s..3s+2, its indices section-local
	 * 0, 1, 2, material s), built as a game would build a multi-section mesh - streams and the section table each in a heap
	 * block of their own.
	 */
	[[nodiscard]] static graphics::SMesh MakeSectionedMesh (uint32 SectionCount)
	{
		std::vector<graphics::SVertex> vertices(3u * SectionCount);
		std::vector<uint32> indices(3u * SectionCount);
		std::vector<graphics::SMeshSection> sections(SectionCount);
		for (uint32 s = 0u; s < SectionCount; ++s)
		{
			for (uint32 v = 0u; v < 3u; ++v)
			{
				vertices[3u * s + v].Position =
					Vector3f(static_cast<float>(s) + (v == 1u ? 1.0f : 0.0f), v == 2u ? 1.0f : 0.0f, 0.0f);
				vertices[3u * s + v].Normal = Vector3f(0.0f, 0.0f, 1.0f);
				indices[3u * s + v] = v;
			}
			sections[s].IndexOffset = 3u * s;
			sections[s].IndexCount = 3u;
			sections[s].VertexOffset = 3u * s;
			sections[s].VertexCount = 3u;
			sections[s].MaterialIndex = s;
		}
		graphics::SMesh mesh = graphics::MakeMesh(vertices, indices);
		assets::SAssetHeapBlock block = assets::CAssetHeap::Get().Allocate(
			sections.size() * sizeof(graphics::SMeshSection), 16u,
			assets::SAssetHeapTag { assets::EAssetHeapClass::Test, 0u, 0u });
		std::memcpy(block.GetData(), sections.data(), sections.size() * sizeof(graphics::SMeshSection));
		mesh.Sections = assets::MakeAssetSpan<graphics::SMeshSection>(block, 0u, SectionCount);
		return mesh;
	}

	// A Ready transient model of a SectionCount-section mesh and its default material (FromMesh).
	[[nodiscard]] assets::TAssetPtr<graphics::SRenderModel> MakeModel (uint32 SectionCount = 1u)
	{
		return graphics::SRenderModel::FromMesh(MakeSectionedMesh(SectionCount));
	}

	/**
	 * A cooked model of GUID Guid and its cooked mesh (its `mesh:#flat`: Quads quads in one section, 4 vertices and 6 indices
	 * each, with its RT stream; no material) in the world's catalog, the mesh a hard dependency of the model, as the Mesh and
	 * Model builders write them. The model names its mesh by the mesh's id in full: the world's catalog slots carry no GUID for
	 * a zero-GUID import to name. The model's id.
	 */
	assets::SAssetId64 AddCookedModel (const assets::SGuid& Guid, uint32 Quads)
	{
		const assets::SAssetId64 modelId = assets::MakeAssetId64(assets::SAssetId { Guid, 0u });
		const assets::SAssetId64 meshId =
			assets::MakeAssetId64(assets::SAssetId { Guid, assets::MakeSubId(assets::FlatMeshLabel) });
		assets::SCookedModel model;
		model.Imports = { { Guid, assets::MakeSubId(assets::FlatMeshLabel) } };
		model.MeshImport = 0u;
		std::vector<uint8> header;
		EXPECT_TRUE(assets::WriteCookedModel(model, header));
		World.AddAsset(
			meshId, MeshIndex, CookedQuadsChunks(Quads), assets::EChunkCodec::None,
			assets::detail::FindRefTypeId(assets::MeshTypeName));
		World.AddAsset(
			modelId, ModelIndex, { ChunkText(header) }, assets::EChunkCodec::None,
			assets::detail::FindRefTypeId(assets::ModelTypeName));
		World.Catalog.AddHardDependency(modelId, meshId);
		return modelId;
	}

	// A chunk's bytes as the text CStreamableTestWorld::AddAsset takes.
	[[nodiscard]] static FString ChunkText (std::span<const uint8> Bytes)
	{
		return FString(FStringView(reinterpret_cast<const char*>(Bytes.data()), static_cast<uint32>(Bytes.size())));
	}

	// A cooked mesh of Quads quads (4 vertices and 6 indices each) in one section with its RT stream: Header, Vertices, Indices,
	// RtVertices, the stream bytes a pure function of Quads.
	[[nodiscard]] static std::vector<FString> CookedQuadsChunks (uint32 Quads)
	{
		assets::SCookedMesh mesh;
		mesh.VertexCount = 4u * Quads;
		mesh.IndexCount = 6u * Quads;
		mesh.RtLayout = assets::ERtVertexLayout::Rt28;
		mesh.Flags = assets::MeshFlagHasRtStream;
		graphics::SMeshSection& section = mesh.Sections.emplace_back();
		section.IndexCount = mesh.IndexCount;
		section.VertexCount = mesh.VertexCount;
		std::vector<uint8> header;
		EXPECT_TRUE(assets::WriteCookedMesh(mesh, header));
		std::vector<uint8> indices(4u * mesh.IndexCount);
		const uint32 quad[6] = { 0u, 1u, 2u, 0u, 2u, 3u };
		for (uint32 q = 0u; q < Quads; ++q)
		{
			std::memcpy(indices.data() + 24u * q, quad, sizeof(quad));
		}
		return {
			ChunkText(header),
			ChunkText(std::vector<uint8>(
				uint64 { mesh.VertexCount } * assets::SVertexBytes, static_cast<uint8>(0x10u + Quads))),
			ChunkText(indices),
			ChunkText(std::vector<uint8>(
				uint64 { mesh.VertexCount } * assets::SRtVertexBytes, static_cast<uint8>(0x20u + Quads)))
		};
	}

	// The section count of Model's mesh (0 when either is not Ready).
	[[nodiscard]] static uint32 GetSectionCount (const graphics::SRenderModel& Model)
	{
		const assets::TAssetPtr<graphics::SMesh> mesh = Model.Mesh.Resolve();
		return mesh.IsReady() ? static_cast<uint32>(mesh->Sections.size()) : 0u;
	}

	CStreamableTestWorld World;
	assets::EAssetTypeIndex MeshIndex = assets::EAssetTypeIndex::Invalid;    // frt.Mesh's index in the world's registry
	assets::EAssetTypeIndex ModelIndex = assets::EAssetTypeIndex::Invalid;   // frt.Model's
};
}
