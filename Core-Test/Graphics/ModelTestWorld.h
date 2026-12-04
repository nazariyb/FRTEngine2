#pragma once

// Ready models for tests without an asset stage (M9a decisions 2, 3, 34): a streamable test world (Assets/Runtime/FakeCatalog.h)
// whose registry also holds Core's frt.Mesh, frt.Model and frt.Material with their loaders, so SRenderModel::FromMesh -
// which registers its transient mesh, model and default material through the current manager, by type name - makes Ready
// models whose payloads extraction, the scene and world clones read as they read cooked ones. The world must outlive every
// handle a test keeps (its ShutDown releases what it still holds).

#include <span>
#include <cstring>
#include <vector>

#include "Assets/Runtime/FakeCatalog.h"
#include "Assets/Types/MaterialType.h"
#include "Assets/Types/MeshType.h"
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
		(void)World.Types.Registry.Register(assets::GetMeshAssetType().GetInfo());
		(void)World.Types.Registry.Register(assets::GetModelAssetType().GetInfo());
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
				vertices[3u * s + v].Position = Vector3f(static_cast<float>(s) + (v == 1u ? 1.0f : 0.0f), v == 2u ? 1.0f : 0.0f, 0.0f);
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
		assets::SAssetHeapBlock block = assets::CAssetHeap::Get().Allocate(sections.size() * sizeof(graphics::SMeshSection), 16u,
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

	// The section count of Model's mesh (0 when either is not Ready).
	[[nodiscard]] static uint32 GetSectionCount (const graphics::SRenderModel& Model)
	{
		const assets::TAssetPtr<graphics::SMesh> mesh = Model.Mesh.Resolve();
		return mesh.IsReady() ? static_cast<uint32>(mesh->Sections.size()) : 0u;
	}

	CStreamableTestWorld World;
};
}
