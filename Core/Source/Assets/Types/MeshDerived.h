#pragma once

#include <DirectXMath.h>

#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Types/MeshTypes.h"
#include "Graphics/Render/GraphicsCoreTypes.h"


/**
 * A mesh's derived data (AssetManager-Design §14.3 "Precomputed data", §7.7; M9a decisions 18, 20, 34; pieces S0b and K9a):
 * what the GPU scene computed at upload until M9a (GpuScene.cpp's EnsureModel) and what the Mesh builder and FromMesh
 * compute from M9a, through this one function - the RT vertex records, the model bounds and each section's area, centroid
 * and bounds - so cooked and transient meshes alike carry today's bytes (decision 19's golden proves it).
 *
 * Compiled into Release (FromMesh is runtime code) and a builder source of the Mesh row (decision 48): pure - no TArray,
 * TRefShared, CMemoryPool, file access, std::filesystem, paths::, CConfig, global state, unordered iteration or CRT
 * transcendental (std::sqrt and std::lround only); spans in, std::vector out. Any thread. S0b declares it; K9a implements it
 * (MeshDerived.cpp), today's code lifted unchanged.
 */
namespace frt::assets
{
// What ComputeMeshDerived gives besides the sections it completes.
struct SMeshDerived
{
	std::vector<uint8> RtVertices;                        // Vertices.size() x SRtVertexBytes: the RT records (ERtVertexLayout::Rt28)
	DirectX::XMFLOAT3 BoundsMin = { 0.0f, 0.0f, 0.0f };   // over every vertex; zero for a mesh without one
	DirectX::XMFLOAT3 BoundsMax = { 0.0f, 0.0f, 0.0f };
};


/**
 * The RT stream and bounds of a mesh, and each section's derived fields (decision 18; today's GpuScene.cpp:559-631): per
 * vertex its 28-byte RT record - the position, the octahedral snorm2x16 normal, the octahedral snorm2x16 tangent with the
 * handedness (whether the stored bitangent disagrees with cross(N, T)) in its bit 0, the uv; the bounds over every vertex;
 * per section of InOutSections (its index and vertex ranges as given, indices section-local) its Area accumulated in double
 * from float cross products, its area-weighted Centroid (each triangle's (a + b + c) summed in float, then divided by 3.0),
 * its bounds over its triangles' vertices, or the model's bounds when it has no triangle. Out is replaced.
 */
FRT_CORE_API void ComputeMeshDerived (
	std::span<const graphics::SVertex> Vertices,
	std::span<const uint32> Indices,
	std::span<graphics::SMeshSection> InOutSections,
	SMeshDerived& Out);
}
