#pragma once

#include <DirectXMath.h>

#include <span>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Types/MeshTypes.h"
#include "Containers/String.h"


/**
 * The one text form of a mesh's contents (AssetManager-Design §7.7, §14.3; M9a decisions 19, 20, 47; piece K9a): the line
 * Core-Test/Assets/Golden/MeshKernel-Demo.txt records per mesh, which every test that checks mesh bytes against it and the
 * editor smoke's `[smoke] mesh contents:` lines (the GPU readback, decision 47) print - so a recorded line and a checked one
 * can only differ where the bytes do:
 *
 *   vb <h> ib <h> rt <h> sec <h> stats <h>
 *
 * each <h> the BLAKE3-160 (40 lower-case hex digits, hash::SContentHash) of:
 *   vb     the vertex stream as the raster vertex buffer holds it: VertexCount x 72 bytes (graphics::SVertex records);
 *   ib     the index stream: IndexCount x 4 bytes (uint32, section-local);
 *   rt     the RT vertex stream: VertexCount x 28 bytes (ERtVertexLayout::Rt28);
 *   sec    per section in order its IndexOffset, IndexCount, VertexOffset, VertexCount and MaterialIndex as little-endian
 *          uint32 (today's SRenderSection without SourceMesh: 20 bytes per section);
 *   stats  the mesh's BoundsMin[3] and BoundsMax[3], then per section its Area, Centroid[3], BoundsMin[3] and BoundsMax[3],
 *          each float as its raw bits, little endian (24 + 40 bytes per section).
 * The stream bytes are hashed as given: a caller hands exactly the streams' logical bytes (no padding, no allocation tail).
 *
 * Compiled into every configuration, Release included (the golden is checked in Release, decision 19, and the smoke links no
 * Core-Test header). A pure function of its arguments; any thread.
 */
namespace frt::assets
{
// What one mesh-contents line hashes.
struct SMeshContents
{
	std::span<const uint8> Vertices;     // VertexCount x SVertexBytes
	std::span<const uint8> Indices;      // IndexCount x 4
	std::span<const uint8> RtVertices;   // VertexCount x SRtVertexBytes
	std::span<const graphics::SMeshSection> Sections;
	DirectX::XMFLOAT3 BoundsMin = { 0.0f, 0.0f, 0.0f };
	DirectX::XMFLOAT3 BoundsMax = { 0.0f, 0.0f, 0.0f };
};

// The line's words, in order: "vb", "ib", "rt", "sec", "stats", each followed by its hash (MeshContentsTokens tokens).
inline constexpr uint32 MeshContentsTokens = 10u;

// "vb <h> ib <h> rt <h> sec <h> stats <h>" for Contents (see above), with no line end.
[[nodiscard]] FRT_CORE_API FString FormatMeshContentsLine (const SMeshContents& Contents);
}
