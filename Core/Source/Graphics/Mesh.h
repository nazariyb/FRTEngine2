#pragma once

#include <DirectXMath.h>

#include <cstddef>
#include <span>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Runtime/AssetSpan.h"
#include "Assets/Types/MeshTypes.h"
#include "Graphics/Render/GraphicsCoreTypes.h"
// TTypeTraits<SMesh>: the name a handle of the payload checks its slot against (frt.Mesh).
#include "Reflect/Builtins.h"


namespace frt::graphics
{
/**
 * A mesh (AssetManager-Design §6.2, §14.3; M9a decision 3; module ABI from v10): the frt.Mesh payload, and what the
 * generators (MeshGeneration.h, GeometryScript.h) return. Its three streams and its section table are TAssetSpans over
 * CAssetHeap blocks (a cooked mesh's are the blocks its load read, adopted without a copy), its bounds are over every vertex
 * and Flags bit 0 is assets::MeshFlagHasRtStream: the mesh has an RT stream, which is written to the GPU. RtVertices is that
 * stream's CPU copy (raw 28-byte records), which M12's file-source writes may leave empty while the bit stays set, so no
 * reader infers the stream from RtVertices.empty() (M9b decisions 18, 26); bit 1 (assets::MeshFlagCpuRtResident) is
 * reserved, 0 until M12. Indices are section-local; a section's MaterialIndex is the model's index into its Materials.
 * SMesh() is the valid empty mesh.
 *
 * Read-only: a payload is shared by every holder of its slot, and game code only passes an SMesh by value (to
 * SRenderModel::FromMesh). MakeMesh is the one way to make one from vertices and indices. 128 bytes.
 */
struct SMesh
{
	assets::TAssetSpan<SVertex> Vertices;
	assets::TAssetSpan<uint32> Indices;
	assets::TAssetSpan<uint8> RtVertices;
	assets::TAssetSpan<SMeshSection> Sections;
	DirectX::XMFLOAT3 BoundsMin = { 0.0f, 0.0f, 0.0f };
	DirectX::XMFLOAT3 BoundsMax = { 0.0f, 0.0f, 0.0f };
	uint32 Flags = 0u;
	uint32 Reserved = 0u;

	[[nodiscard]] bool HasRtStream () const noexcept { return (Flags & assets::MeshFlagHasRtStream) != 0u; }
};


static_assert(sizeof(SMesh) == 128u && alignof(SMesh) == 8u);
static_assert(
	offsetof(SMesh, Vertices) == 0u && offsetof(SMesh, Indices) == 24u && offsetof(SMesh, RtVertices) == 48u
	&& offsetof(SMesh, Sections) == 72u && offsetof(SMesh, BoundsMin) == 96u && offsetof(SMesh, BoundsMax) == 108u
	&& offsetof(SMesh, Flags) == 120u && offsetof(SMesh, Reserved) == 124u);

/**
 * The one way to make a mesh (decision 3): each stream copied into one CAssetHeap block of exactly its bytes, and one section
 * over all of them (material 0; Area, Centroid and bounds zero, HasRtStream clear: SRenderModel::FromMesh completes the mesh
 * through ComputeMeshDerived). Empty Vertices or Indices give SMesh(), the empty mesh. Every generator returns through it,
 * and a game's own generator (terrain, say) uses it too. Any thread.
 */
[[nodiscard]] FRT_CORE_API SMesh MakeMesh (std::span<const SVertex> Vertices, std::span<const uint32> Indices);
}
