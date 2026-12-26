#include "Assets/Types/MeshDerived.h"

#include <algorithm>
#include <cmath>
#include <cstring>


// A mesh's derived data (MeshDerived.h; M9a decisions 18, 19): EnsureModel's CPU part (GpuScene.cpp's EnsureModel up to M9a,
// then ComputeModelGpuInputs), lifted unchanged - the same operations on the same types in the same order - so cooked and
// transient meshes carry the bytes the GPU scene uploaded until M9a (MeshKernel-Demo.txt, decision 19). Pure: spans in,
// std::vector out, std::sqrt and std::lround the only <cmath> calls (no transcendental: rule 2, design §7.7).
namespace frt::assets
{
namespace
{
// The octahedral map of a direction (its L1-normalized x and y, folded over for z < 0); (0, 0) for the zero vector.
void PackOctahedral (float X, float Y, float Z, float& OutU, float& OutV)
{
	const float l1 = std::abs(X) + std::abs(Y) + std::abs(Z);
	if (l1 <= 0.0f)
	{
		OutU = 0.0f;
		OutV = 0.0f;
		return;
	}
	X /= l1;
	Y /= l1;
	if (Z < 0.0f)
	{
		const float ox = (1.0f - std::abs(Y)) * (X >= 0.0f ? 1.0f : -1.0f);
		const float oy = (1.0f - std::abs(X)) * (Y >= 0.0f ? 1.0f : -1.0f);
		X = ox;
		Y = oy;
	}
	OutU = X;
	OutV = Y;
}

uint32 PackSnorm2x16 (float U, float V)
{
	const int32 qu = static_cast<int32>(std::lround(std::clamp(U, -1.0f, 1.0f) * 32767.0f));
	const int32 qv = static_cast<int32>(std::lround(std::clamp(V, -1.0f, 1.0f) * 32767.0f));
	return (static_cast<uint32>(qu) & 0xFFFFu) | (static_cast<uint32>(qv) << 16u);
}
}


void ComputeMeshDerived (
	std::span<const graphics::SVertex> Vertices,
	std::span<const uint32> Indices,
	std::span<graphics::SMeshSection> InOutSections,
	SMeshDerived& Out)
{
	using graphics::SVertex;
	static_assert(sizeof(SVertex) == SVertexBytes, "the RT records' sources are the 72-byte vertex records");

	// The RT records and the bounds over every vertex.
	const size_t vertexCount = Vertices.size();
	std::vector<uint8> rt(vertexCount * SRtVertexBytes);
	DirectX::XMFLOAT3 bmin = { 1e30f, 1e30f, 1e30f };
	DirectX::XMFLOAT3 bmax = { -1e30f, -1e30f, -1e30f };
	for (size_t i = 0; i < vertexCount; ++i)
	{
		const SVertex& v = Vertices[i];
		uint32 dst[SRtVertexBytes / 4u];
		std::memcpy(dst, &v.Position, 12u);
		bmin = { (std::min)(bmin.x, v.Position.x), (std::min)(bmin.y, v.Position.y), (std::min)(bmin.z, v.Position.z) };
		bmax = { (std::max)(bmax.x, v.Position.x), (std::max)(bmax.y, v.Position.y), (std::max)(bmax.z, v.Position.z) };

		float nu, nv;
		PackOctahedral(v.Normal.x, v.Normal.y, v.Normal.z, nu, nv);
		dst[3] = PackSnorm2x16(nu, nv);

		// Tangent sign: does the stored bitangent agree with cross(N, T)?
		const float cx = v.Normal.y * v.Tangent.z - v.Normal.z * v.Tangent.y;
		const float cy = v.Normal.z * v.Tangent.x - v.Normal.x * v.Tangent.z;
		const float cz = v.Normal.x * v.Tangent.y - v.Normal.y * v.Tangent.x;
		const float handed = cx * v.Bitangent.x + cy * v.Bitangent.y + cz * v.Bitangent.z;
		float tu, tv;
		PackOctahedral(v.Tangent.x, v.Tangent.y, v.Tangent.z, tu, tv);
		dst[4] = (PackSnorm2x16(tu, tv) & ~1u) | (handed < 0.0f ? 1u : 0u);
		std::memcpy(dst + 5, &v.Uv, 8u);
		std::memcpy(rt.data() + i * SRtVertexBytes, dst, SRtVertexBytes);
	}
	Out.RtVertices = std::move(rt);
	Out.BoundsMin = vertexCount ? bmin : DirectX::XMFLOAT3 {};
	Out.BoundsMax = vertexCount ? bmax : DirectX::XMFLOAT3 {};

	// Per-section surface area and centroid (the raster preview's energy balance and emitter stand-ins) and bounds.
	for (graphics::SMeshSection& section : InOutSections)
	{
		double area = 0.0, cx = 0.0, cy = 0.0, cz = 0.0;
		DirectX::XMFLOAT3 smin = { 1e30f, 1e30f, 1e30f };
		DirectX::XMFLOAT3 smax = { -1e30f, -1e30f, -1e30f };
		for (uint32 t = 0; t + 2u < section.IndexCount; t += 3u)
		{
			const size_t base = static_cast<size_t>(section.IndexOffset) + t;
			if (base + 2u >= Indices.size())
			{
				break;
			}
			const size_t ia = static_cast<size_t>(Indices[base + 0u]) + section.VertexOffset;
			const size_t ib = static_cast<size_t>(Indices[base + 1u]) + section.VertexOffset;
			const size_t ic = static_cast<size_t>(Indices[base + 2u]) + section.VertexOffset;
			// A triangle naming a vertex past the stream: the GPU scene's TArray asserted on it until M9a, and so does this (dev
			// builds); a span read past its end is undefined, so it is then left out. No mesh ConvertModel or a generator makes
			// has one (ConvertModel refuses such a face); a mesh game code makes could.
			const bool bInStream = ia < vertexCount && ib < vertexCount && ic < vertexCount;
			frt_assert(bInStream);
			if (!bInStream)
			{
				continue;
			}
			const Vector3f& a = Vertices[ia].Position;
			const Vector3f& b = Vertices[ib].Position;
			const Vector3f& c = Vertices[ic].Position;
			const float e1x = b.x - a.x, e1y = b.y - a.y, e1z = b.z - a.z;
			const float e2x = c.x - a.x, e2y = c.y - a.y, e2z = c.z - a.z;
			const float nx = e1y * e2z - e1z * e2y, ny = e1z * e2x - e1x * e2z, nz = e1x * e2y - e1y * e2x;
			const double triArea = 0.5
				* std::sqrt(static_cast<double>(nx) * nx + static_cast<double>(ny) * ny + static_cast<double>(nz) * nz);
			for (const Vector3f* v : { &a, &b, &c })
			{
				smin = { (std::min)(smin.x, v->x), (std::min)(smin.y, v->y), (std::min)(smin.z, v->z) };
				smax = { (std::max)(smax.x, v->x), (std::max)(smax.y, v->y), (std::max)(smax.z, v->z) };
			}
			area += triArea;
			cx += triArea * (a.x + b.x + c.x) / 3.0;
			cy += triArea * (a.y + b.y + c.y) / 3.0;
			cz += triArea * (a.z + b.z + c.z) / 3.0;
		}
		section.Area = static_cast<float>(area);
		section.BoundsMin = smax.x >= smin.x ? smin : Out.BoundsMin;
		section.BoundsMax = smax.x >= smin.x ? smax : Out.BoundsMax;
		section.Centroid = area > 0.0
			? DirectX::XMFLOAT3 {
				static_cast<float>(cx / area), static_cast<float>(cy / area), static_cast<float>(cz / area)
			}
			: DirectX::XMFLOAT3 {};
	}
}
}
