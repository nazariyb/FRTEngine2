#pragma once

#include <DirectXMath.h>

#include <cstddef>

#include "CoreTypes.h"
#include "Assets/Runtime/AssetHandle.h"
#include "Assets/Runtime/AssetSpan.h"
#include "Assets/Types/MeshTypes.h"
#include "Graphics/Render/GraphicsCoreTypes.h"
#include "Reflect/Builtins.h"


/**
 * The frt.Mesh and frt.Model payloads in their ABI v10 layouts (AssetManager-Design §6.2, §8.5; M9a decisions 2, 3; piece
 * R9b), ahead of the bump: graphics::v10::SMesh and graphics::v10::SRenderModel are what the mesh and model asset types
 * (Assets/Types/MeshType.h, ModelType.h) finalize, while graphics::SMesh and graphics::SRenderModel keep their v9 layouts,
 * which game modules built for version 9 use (Graphics/Mesh.h, Graphics/Model.h: the generators, FromMesh, LoadFromFile,
 * Comp_RenderModel). R9b's ABI commit moves these two definitions into Mesh.h and Model.h under those names, deletes the
 * v9 ones and this header (decision 1: every game-facing change in one commit), and registers the two types as frt.Mesh's
 * and frt.Model's runtime (Assets/CoreAssetTypes.cpp). Until then nothing registers them: the process's frt.Mesh and
 * frt.Model records keep no loader, so no handle of the v9 types can ever name a payload of these layouts.
 *
 * Core-internal until the bump: no template, frozen copy or test game names graphics::v10.
 */
namespace frt::graphics
{
struct SMaterial;
}

namespace frt::graphics::v10
{
/**
 * A mesh (decision 3): its three streams and its section table as TAssetSpans over the CAssetHeap blocks its load decoded,
 * adopted without a copy, its bounds (over every vertex) and Flags: bit 0 MeshFlagHasRtStream (the cooked mesh has an RT
 * stream, which is written to the GPU; RtVertices is its CPU copy, which M9b may leave empty while the bit stays set, so no
 * reader infers the stream from RtVertices.empty()), bit 1 MeshFlagCpuRtResident reserved (0 until M9b). Indices are
 * section-local; a section's MaterialIndex is Assimp's index into the model's Materials. SMesh() is the valid empty mesh.
 * Read-only: a payload is shared by every holder of its slot. 128 bytes.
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
static_assert(offsetof(SMesh, Vertices) == 0u && offsetof(SMesh, Indices) == 24u && offsetof(SMesh, RtVertices) == 48u
	&& offsetof(SMesh, Sections) == 72u && offsetof(SMesh, BoundsMin) == 96u && offsetof(SMesh, BoundsMax) == 108u
	&& offsetof(SMesh, Flags) == 120u && offsetof(SMesh, Reserved) == 124u);

/**
 * A model (decision 2): weak handles to its mesh and to its materials in Assimp index order (the appended default last,
 * decision 10), resolved at Finalize through the load's imports. The model's slot holds private refs to them, so a handle
 * stays valid while the payload lives; Resolve() gives a TAssetPtr on the main thread. A null handle is an import that
 * resolved to no slot. 32 bytes.
 */
struct SRenderModel
{
	assets::TAssetHandle<SMesh> Mesh;
	assets::TAssetSpan<assets::TAssetHandle<SMaterial>> Materials;
};

static_assert(sizeof(SRenderModel) == 32u && alignof(SRenderModel) == 8u);
static_assert(offsetof(SRenderModel, Mesh) == 0u && offsetof(SRenderModel, Materials) == 8u);
}


// The reflected names a handle of the v10 payloads checks its slot against (as Reflect/Builtins.h names the v9 types until
// the bump).
template <>
struct frt::reflect::TTypeTraits<frt::graphics::v10::SMesh>
{
	static constexpr bool bDefined = true;
	static constexpr ::frt::FStringLiteral Name = "frt.Mesh";
};

template <>
struct frt::reflect::TTypeTraits<frt::graphics::v10::SRenderModel>
{
	static constexpr bool bDefined = true;
	static constexpr ::frt::FStringLiteral Name = "frt.Model";
};
