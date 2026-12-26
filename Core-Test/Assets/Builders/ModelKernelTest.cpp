// The model kernel's rules (Assets/Pipeline/Builders/ModelKernel.h, Assets/Types/MeshDerived.h; AssetManager-Design §7.7,
// §14.3; M9a decisions 11, 18; piece K9a), each on data built here, so a rule the golden's six models happen not to reach is
// still held (MeshKernel-Demo.txt holds the whole of today's output for the templates). Invariants:
// - ConvertModel skips a mesh without the triangle bit or without normals, lays the rest out at cumulative offsets in aiMesh
//   order with their material indices, copies positions, normals, tangents, the first uv set and the first colour set, and
//   negates the bitangent; without tangents or bitangents it writes (1, 0, 0) and (0, 0, 1), without uvs (0, 0), without
//   colours white; a face of other than three indices becomes 0, 0, 0; ScaleFactor multiplies positions only (1 keeps every
//   bit); a scene that counts meshes it does not hold, or a face naming a vertex past its mesh, is refused;
// - ConvertMaterial reads today's factors and slots: with no key at all SMaterial{}'s factors (metallic 0), base colour (else
//   diffuse), metallic 0 without its key, the emissive intensity only with some emission, the alpha mode by name, each slot's
//   first candidate texture with its URI escapes decoded, and an emissive texture with no intensity emits white at 1;
// - the runtime import (LegacyModelImportForTest.h keeps it, v9's) applies that emissive-texture fixup only where it keeps the
//   texture, as before the kernel: an absolute URI on another root than the model's gives no texture and no fixup;
// - ComputeMeshDerived writes each vertex's 28-byte RT record (position, octahedral snorm2x16 normal, octahedral snorm2x16
//   tangent with the handedness in bit 0, uv), the bounds over every vertex, and per section its area accumulated in double
//   from float cross products - a float-only sum differs on the data used here, so the rule is seen - its centroid from
//   (a + b + c) summed in float, its bounds over its triangles (section-local indices from its VertexOffset, a trailing index
//   short of a triangle ignored), and the model's bounds for a section without a triangle;
// - the kernel's outputs are equal from 8 threads at once (pure: no shared state);
// - Assimp's two threshold cosines (CalcTangentsProcess's 45 degrees, GenVertexNormalsProcess's 175) are bit-equal with the
//   CRT's FMA3 paths off and on (_set_FMA3_enable), so the import does not depend on the CRT's choice on this machine
//   (decision 18: if a future machine differs, the import's tangents may differ in the last bit there, and the golden and
//   the builder's --determinism-check name it); whether the switch is seen to take effect (some double cosines differ where
//   the CPU has FMA3) is printed, so the equality is read as a finding about float cosf, not a switch that did nothing.
// ConvertModel's and ConvertMaterial's cases build Assimp scenes, so they need Assimp's headers, which Core-Test sees only with
// K9a's Premake request (useAssimp and Assimp's import library in Premake/Projects/core-test.lua); without them those cases
// compile out and one case FAILS, naming the request, so the kernel's rules cannot go untested unnoticed. The other cases
// need no Assimp header. Every configuration.
#include <gtest/gtest.h>

#include <bit>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <intrin.h>
#include <math.h>
#include <system_error>
#include <thread>
#include <vector>

#include "TestCommon.h"
#include "Assets/Builders/LegacyModelImportForTest.h"

#include "Assets/Pipeline/Builders/ModelIntermediate.h"
#include "Assets/Pipeline/Builders/ModelKernel.h"
#include "Assets/Types/MeshDerived.h"
#include "Assets/Types/MeshTypes.h"
#include "Containers/String.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"

using namespace frt;
using namespace frt::assets;


namespace
{
// How Assimp's post-processing steps compute a threshold cosine from an angle in degrees: AI_DEG_TO_RAD
// (assimp/defs.h: x * (ai_real) 0.0174532925, ai_real float in this build) and std::cos of the float
// (CalcTangentsProcess.cpp:245, GenVertexNormalsProcess.cpp:205). The angle is read through a volatile so that the
// compiler cannot fold the call: the CRT computes it at run time, as in the import.
float AssimpThresholdCosine (float Degrees)
{
	volatile float degrees = Degrees;
	const float radians = degrees * static_cast<float>(0.0174532925);
	return std::cos(radians);
}

// The cosine of every one of Count values spread over [-8, 8], in float (as Assimp's ai_real) or in double, with the CRT's
// FMA3 paths as they are when called; each result's bits.
template <typename T>
std::vector<uint64> CosineBits (uint32 Count)
{
	std::vector<uint64> bits(Count);
	for (uint32 i = 0u; i < Count; ++i)
	{
		volatile T x = static_cast<T>(-8.0) + static_cast<T>(16.0) * static_cast<T>(i) / static_cast<T>(Count);
		const T cosine = std::cos(static_cast<T>(x));
		uint64 value = 0u;
		std::memcpy(&value, &cosine, sizeof(T));
		bits[i] = value;
	}
	return bits;
}

// Whether the CRT can take its FMA3 paths here: the CPU has FMA (CPUID 1, ECX bit 12) and the OS saves the AVX state (OSXSAVE,
// ECX bit 27, and XCR0's SSE and AVX bits).
bool CanUseFma3 ()
{
	int info[4] = {};
	__cpuid(info, 1);
	const uint32 ecx = static_cast<uint32>(info[2]);
	return (ecx & (1u << 12u)) != 0u && (ecx & (1u << 27u)) != 0u && (_xgetbv(0) & 6u) == 6u;
}

uint32 CountDiffering (const std::vector<uint64>& A, const std::vector<uint64>& B)
{
	uint32 differing = 0u;
	for (size_t i = 0u; i < A.size(); ++i)
	{
		differing += A[i] != B[i] ? 1u : 0u;
	}
	return differing;
}

bool SameFloat (float A, float B)
{
	return std::bit_cast<uint32>(A) == std::bit_cast<uint32>(B);
}

bool SameFloat3 (const DirectX::XMFLOAT3& A, float X, float Y, float Z)
{
	return SameFloat(A.x, X) && SameFloat(A.y, Y) && SameFloat(A.z, Z);
}

bool SameSections (std::span<const graphics::SMeshSection> A, std::span<const graphics::SMeshSection> B)
{
	return A.size() == B.size()
		&& (A.empty() || std::memcmp(A.data(), B.data(), A.size() * sizeof(graphics::SMeshSection)) == 0);
}

// A vertex at (X, Y, Z) facing +z, with a tangent along +x, a bitangent along +y, no uv and a white colour.
graphics::SVertex MakeVertex (float X, float Y, float Z)
{
	graphics::SVertex vertex;
	vertex.Position = Vector3f(X, Y, Z);
	vertex.Uv = Vector2f(0.0f, 0.0f);
	vertex.Normal = Vector3f(0.0f, 0.0f, 1.0f);
	vertex.Tangent = Vector3f(1.0f, 0.0f, 0.0f);
	vertex.Bitangent = Vector3f(0.0f, 1.0f, 0.0f);
	vertex.Color = DirectX::XMFLOAT4(1.0f, 1.0f, 1.0f, 1.0f);
	return vertex;
}

graphics::SMeshSection MakeSection (
	uint32 IndexOffset,
	uint32 IndexCount,
	uint32 VertexOffset,
	uint32 VertexCount,
	uint32 MaterialIndex)
{
	graphics::SMeshSection section;
	section.IndexOffset = IndexOffset;
	section.IndexCount = IndexCount;
	section.VertexOffset = VertexOffset;
	section.VertexCount = VertexCount;
	section.MaterialIndex = MaterialIndex;
	return section;
}

// Word I (of 7) of vertex V's RT record.
uint32 RtWord (const SMeshDerived& Derived, size_t V, uint32 I)
{
	uint32 word = 0u;
	std::memcpy(&word, Derived.RtVertices.data() + V * SRtVertexBytes + I * 4u, 4u);
	return word;
}

// What today's ImportMaterial gave a material with no key (it started from SMaterial{} and wrote metallic 0 when the key was
// absent; the emission's alpha is always 1): Material's factors must be those, field by field, each slot without a texture.
void ExpectTodaysDefaults (const SModelMaterial& Material)
{
	const graphics::SMaterial defaults;
	EXPECT_TRUE(
		SameFloat(Material.BaseColor[0], defaults.DiffuseAlbedo.R)
		&& SameFloat(Material.BaseColor[1], defaults.DiffuseAlbedo.G)
		&& SameFloat(Material.BaseColor[2], defaults.DiffuseAlbedo.B)
		&& SameFloat(Material.BaseColor[3], defaults.DiffuseAlbedo.A))
		<< "base colour";
	EXPECT_TRUE(SameFloat(Material.Metallic, 0.0f)) << "metallic";
	EXPECT_TRUE(SameFloat(Material.Roughness, defaults.Roughness)) << "roughness";
	EXPECT_TRUE(
		SameFloat(Material.Emissive[0], defaults.Emissive.R) && SameFloat(Material.Emissive[1], defaults.Emissive.G)
		&& SameFloat(Material.Emissive[2], defaults.Emissive.B))
		<< "emissive";
	EXPECT_TRUE(SameFloat(defaults.Emissive.A, 1.0f))
		<< "the runtime writes the emission's alpha as 1, which SMaterial{}'s must be";
	EXPECT_TRUE(SameFloat(Material.EmissiveIntensity, defaults.EmissiveIntensity)) << "emissive intensity";
	EXPECT_EQ(static_cast<uint8>(Material.AlphaMode), static_cast<uint8>(defaults.AlphaMode)) << "alpha mode";
	EXPECT_TRUE(SameFloat(Material.AlphaCutoff, defaults.AlphaCutoff)) << "alpha cutoff";
	EXPECT_EQ(Material.bDoubleSided, defaults.bDoubleSided) << "double-sided";
	EXPECT_TRUE(SameFloat(Material.SpecularFactor, defaults.SpecularFactor)) << "specular factor";
	EXPECT_TRUE(SameFloat(Material.Ior, defaults.Ior)) << "ior";
	EXPECT_TRUE(SameFloat(Material.Transmission, defaults.Transmission)) << "transmission";
	for (uint32 slot = 0u; slot < ModelMaterialSlotCount; ++slot)
	{
		EXPECT_TRUE(Material.SlotUris[slot].IsEmpty() && Material.SlotDecodedUris[slot].IsEmpty()) << "slot " << slot;
	}
}
}


TEST(ModelKernelTest, AssimpThresholdCosinesAreEqualWithAndWithoutFma3)
{
	const int previous = _get_FMA3_enable();
	_set_FMA3_enable(0);
	const float tangents0 = AssimpThresholdCosine(45.0f);
	const float normals0 = AssimpThresholdCosine(175.0f);
	const std::vector<uint64> floats0 = CosineBits<float>(100000u);
	const std::vector<uint64> doubles0 = CosineBits<double>(100000u);
	_set_FMA3_enable(1);
	const float tangents1 = AssimpThresholdCosine(45.0f);
	const float normals1 = AssimpThresholdCosine(175.0f);
	const std::vector<uint64> floats1 = CosineBits<float>(100000u);
	const std::vector<uint64> doubles1 = CosineBits<double>(100000u);
	_set_FMA3_enable(previous);

	const uint32 doublesDiffering = CountDiffering(doubles0, doubles1);
	std::printf(
		"[ fma3     ] cos(45 deg) %08x / %08x, cos(175 deg) %08x / %08x (off / on); of 100000 spread cosines %u float and %u "
		"double ones differ\n",
		std::bit_cast<uint32>(tangents0), std::bit_cast<uint32>(tangents1), std::bit_cast<uint32>(normals0),
		std::bit_cast<uint32>(normals1), CountDiffering(floats0, floats1), doublesDiffering);

	// Whether the switch takes effect in this process (double cosines differ in their last bits, about 1 in 90 on the machine
	// K9a measured), so that the equality below is a finding rather than a switch that did nothing. A CRT that no longer
	// switches paths (an OS update of ucrtbase.dll in Debug and Development) is no defect of the import - with one path the
	// import cannot depend on the choice - so it is said, not failed.
	if (CanUseFma3() && doublesDiffering == 0u)
	{
		std::printf(
			"[ fma3     ] note: _set_FMA3_enable changed no double cosine on a CPU with FMA3: this CRT no longer switches "
			"paths, so the equality below no longer shows that Assimp's float thresholds are independent of the switch\n");
	}
	const char* risk =
		"with the CRT's FMA3 paths off and on this machine computes another threshold cosine, so Assimp's import (its "
		"tangent smoothing, CalcTangentsProcess.cpp:245, and normal smoothing below 175 degrees) depends on the CRT's choice: M9a "
		"decision 18 sets no _set_FMA3_enable, which is safe only while both are equal";
	EXPECT_EQ(std::bit_cast<uint32>(tangents0), std::bit_cast<uint32>(tangents1)) << risk;
	EXPECT_EQ(std::bit_cast<uint32>(normals0), std::bit_cast<uint32>(normals1)) << risk;
}

TEST(ModelKernelTest, SectionAreaAccumulatesInDoubleCentroidsSumInFloatAndAnEmptySectionTakesTheModelBounds)
{
	std::vector<graphics::SVertex> vertices;
	std::vector<uint32> indices;

	// Section 0: one right triangle of area 2^25 (legs 2^13), then 1000 of area 0.5: in float every 0.5 is lost next to 2^25
	// (its ulp is 4), in double they add up.
	const auto triangle = [&] (float X, float Y, float Leg)
	{
		const uint32 first = static_cast<uint32>(vertices.size());
		vertices.push_back(MakeVertex(X, Y, 0.0f));
		vertices.push_back(MakeVertex(X + Leg, Y, 0.0f));
		vertices.push_back(MakeVertex(X, Y + Leg, 0.0f));
		indices.insert(indices.end(), { first, first + 1u, first + 2u });
	};
	triangle(0.0f, 0.0f, 8192.0f);
	for (uint32 i = 0u; i < 1000u; ++i)
	{
		triangle(-10.0f - static_cast<float>(i % 7u), -3.0f - static_cast<float>(i % 5u), 1.0f);
	}
	const uint32 firstCount = static_cast<uint32>(vertices.size());

	// Section 1: three vertices and no triangle.
	for (uint32 i = 0u; i < 3u; ++i)
	{
		vertices.push_back(MakeVertex(static_cast<float>(i), 9000.0f + static_cast<float>(i % 2u), 0.0f));
	}

	// Section 2: its indices are section-local (from its VertexOffset): one triangle of area 3, then one index short of a
	// second triangle, which names a vertex no triangle uses.
	const uint32 thirdVertexOffset = static_cast<uint32>(vertices.size());
	const uint32 thirdIndexOffset = static_cast<uint32>(indices.size());
	vertices.push_back(MakeVertex(100.0f, 0.0f, 0.0f));
	vertices.push_back(MakeVertex(102.0f, 0.0f, 0.0f));
	vertices.push_back(MakeVertex(100.0f, 3.0f, 0.0f));
	vertices.push_back(MakeVertex(500.0f, 500.0f, 500.0f));
	indices.insert(indices.end(), { 0u, 1u, 2u, 3u });

	std::vector<graphics::SMeshSection> sections = {
		MakeSection(0u, firstCount, 0u, firstCount, 5u),
		MakeSection(firstCount, 0u, firstCount, 3u, 6u),
		MakeSection(thirdIndexOffset, 4u, thirdVertexOffset, 4u, 7u),
	};
	SMeshDerived derived;
	derived.RtVertices.resize(5u);
	ComputeMeshDerived(vertices, indices, sections, derived);

	// The rule written out again for section 0: double sums of float cross products and of float (a + b + c), and the float-only
	// sum the rule is not.
	double area = 0.0, cx = 0.0, cy = 0.0, cz = 0.0;
	float floatArea = 0.0f;
	for (uint32 t = 0u; t < firstCount; t += 3u)
	{
		const Vector3f& a = vertices[t].Position;
		const Vector3f& b = vertices[t + 1u].Position;
		const Vector3f& c = vertices[t + 2u].Position;
		const float e1x = b.x - a.x, e1y = b.y - a.y, e1z = b.z - a.z;
		const float e2x = c.x - a.x, e2y = c.y - a.y, e2z = c.z - a.z;
		const float nx = e1y * e2z - e1z * e2y, ny = e1z * e2x - e1x * e2z, nz = e1x * e2y - e1y * e2x;
		const double triArea =
			0.5 * std::sqrt(static_cast<double>(nx) * nx + static_cast<double>(ny) * ny + static_cast<double>(nz) * nz);
		area += triArea;
		floatArea += static_cast<float>(triArea);
		cx += triArea * (a.x + b.x + c.x) / 3.0;
		cy += triArea * (a.y + b.y + c.y) / 3.0;
		cz += triArea * (a.z + b.z + c.z) / 3.0;
	}
	ASSERT_FALSE(SameFloat(static_cast<float>(area), floatArea)) << "the data must tell a double sum from a float one";
	EXPECT_TRUE(SameFloat(sections[0].Area, static_cast<float>(area)))
		<< sections[0].Area << " vs " << static_cast<float>(area) << " (a float-only sum gives " << floatArea << ")";
	EXPECT_TRUE(SameFloat3(
		sections[0].Centroid, static_cast<float>(cx / area), static_cast<float>(cy / area),
		static_cast<float>(cz / area)));
	EXPECT_TRUE(
		SameFloat3(sections[0].BoundsMin, -16.0f, -7.0f, 0.0f)
		&& SameFloat3(sections[0].BoundsMax, 8192.0f, 8192.0f, 0.0f))
		<< "a section's bounds are its triangles'";

	EXPECT_TRUE(
		SameFloat3(derived.BoundsMin, -16.0f, -7.0f, 0.0f) && SameFloat3(derived.BoundsMax, 8192.0f, 9001.0f, 500.0f))
		<< "the model's bounds cover every vertex: the faceless section's and the one no triangle names too";
	EXPECT_TRUE(SameFloat(sections[1].Area, 0.0f));
	EXPECT_TRUE(SameFloat3(sections[1].Centroid, 0.0f, 0.0f, 0.0f));
	EXPECT_EQ(std::memcmp(&sections[1].BoundsMin, &derived.BoundsMin, sizeof(DirectX::XMFLOAT3)), 0)
		<< "no triangle: the model's bounds";
	EXPECT_EQ(std::memcmp(&sections[1].BoundsMax, &derived.BoundsMax, sizeof(DirectX::XMFLOAT3)), 0);

	// Section 2 by hand: area 0.5 * |(2, 0, 0) x (0, 3, 0)| = 3; centroid (302 / 3, 1, 0); bounds over its one triangle, so
	// neither section 0's vertices (the indices are section-local) nor the vertex only the trailing index names.
	EXPECT_TRUE(SameFloat(sections[2].Area, 3.0f)) << sections[2].Area;
	EXPECT_TRUE(SameFloat3(sections[2].Centroid, static_cast<float>(302.0 / 3.0), 1.0f, 0.0f));
	EXPECT_TRUE(
		SameFloat3(sections[2].BoundsMin, 100.0f, 0.0f, 0.0f) && SameFloat3(sections[2].BoundsMax, 102.0f, 3.0f, 0.0f));

	EXPECT_EQ(derived.RtVertices.size(), vertices.size() * SRtVertexBytes) << "Out is replaced";
	for (uint32 s = 0u; s < sections.size(); ++s)
	{
		EXPECT_EQ(sections[s].MaterialIndex, 5u + s) << "the ranges and material indices stay as given";
	}
	EXPECT_EQ(sections[2].IndexOffset, thirdIndexOffset);
	EXPECT_EQ(sections[2].VertexOffset, thirdVertexOffset);
}

TEST(ModelKernelTest, TheRtRecordIsThePositionTheOctahedralNormalAndTangentWithItsHandednessAndTheUv)
{
	// Each vertex's expected words 3 (normal) and 4 (tangent, handedness in bit 0), from the octahedral map (the L1-normalized
	// x and y, folded over for z < 0) quantized to snorm16 with lround (half away from zero), by hand.
	std::vector<graphics::SVertex> vertices(5u);
	vertices[0] = MakeVertex(1.0f, -2.0f, 3.5f);
	vertices[0].Uv = Vector2f(0.25f, 0.75f);   // N +z: (0, 0); T +x: (1, 0); cross(N, T) = +y = B: right-handed
	vertices[1] = MakeVertex(0.0f, 0.0f, 0.0f);
	vertices[1].Bitangent = Vector3f(0.0f, -1.0f, 0.0f);   // B against cross(N, T): bit 0 set
	vertices[2] = MakeVertex(0.0f, 0.0f, 0.0f);
	vertices[2].Normal = Vector3f(0.0f, 0.0f, -1.0f);     // folded: (1, 1)
	vertices[2].Tangent = Vector3f(0.0f, -1.0f, 0.0f);    // (0, -1); cross(N, T) = -x
	vertices[2].Bitangent = Vector3f(1.0f, 0.0f, 0.0f);   // against it: bit 0 set
	vertices[3] = MakeVertex(0.0f, 0.0f, 0.0f);
	vertices[3].Normal = Vector3f(0.5f, 0.25f, -0.25f);     // folded: ((1 - 0.25), (1 - 0.5)) = (0.75, 0.5) -> 24575.25, 16383.5
	vertices[3].Tangent = Vector3f(-0.5f, -0.25f, 0.25f);   // (-0.5, -0.25) -> -16383.5, -8191.75
	vertices[3].Bitangent = Vector3f(0.0f, 0.0f, 0.0f);     // no handedness: bit 0 clear
	vertices[4] = MakeVertex(0.0f, 0.0f, 0.0f);
	vertices[4].Normal = Vector3f(0.0f, 0.0f, 0.0f);   // the zero vector maps to (0, 0)
	vertices[4].Tangent = Vector3f(0.0f, 0.0f, 0.0f);
	const uint32 expectedNormal[5] = { 0x00000000u, 0x00000000u, 0x7FFF7FFFu, 0x40005FFFu, 0x00000000u };
	const uint32 expectedTangent[5] = { 0x00007FFEu, 0x00007FFFu, 0x80010001u, 0xE000C000u, 0x00000000u };

	SMeshDerived derived;
	ComputeMeshDerived(vertices, std::span<const uint32>(), std::span<graphics::SMeshSection>(), derived);
	ASSERT_EQ(derived.RtVertices.size(), vertices.size() * SRtVertexBytes);
	for (size_t v = 0u; v < vertices.size(); ++v)
	{
		EXPECT_EQ(std::memcmp(derived.RtVertices.data() + v * SRtVertexBytes, &vertices[v].Position, 12u), 0)
			<< v << ": the position's bytes";
		EXPECT_EQ(RtWord(derived, v, 3u), expectedNormal[v]) << v << ": the normal";
		EXPECT_EQ(RtWord(derived, v, 4u), expectedTangent[v]) << v << ": the tangent and its handedness";
		EXPECT_EQ(std::memcmp(derived.RtVertices.data() + v * SRtVertexBytes + 20u, &vertices[v].Uv, 8u), 0)
			<< v << ": the uv's bytes";
	}
	EXPECT_TRUE(SameFloat3(derived.BoundsMin, 0.0f, -2.0f, 0.0f) && SameFloat3(derived.BoundsMax, 1.0f, 0.0f, 3.5f));

	// No vertex: no record, zero bounds, and a section with no triangle takes those.
	std::vector<graphics::SMeshSection> sections = { MakeSection(0u, 0u, 0u, 0u, 0u) };
	ComputeMeshDerived(std::span<const graphics::SVertex>(), std::span<const uint32>(), sections, derived);
	EXPECT_TRUE(derived.RtVertices.empty()) << "Out is replaced";
	EXPECT_TRUE(SameFloat3(derived.BoundsMin, 0.0f, 0.0f, 0.0f) && SameFloat3(derived.BoundsMax, 0.0f, 0.0f, 0.0f));
	EXPECT_TRUE(
		SameFloat3(sections[0].BoundsMin, 0.0f, 0.0f, 0.0f) && SameFloat3(sections[0].BoundsMax, 0.0f, 0.0f, 0.0f));
}

TEST(ModelKernelTest, MeshDerivedDataIsEqualFromEightThreadsAtOnce)
{
	std::vector<graphics::SVertex> vertices;
	std::vector<uint32> indices;
	std::vector<graphics::SMeshSection> sections;
	for (uint32 s = 0u; s < 6u; ++s)
	{
		const uint32 first = static_cast<uint32>(vertices.size());
		const uint32 count = 200u + 37u * s;
		for (uint32 i = 0u; i < count; ++i)
		{
			graphics::SVertex vertex = MakeVertex(
				static_cast<float>(i) * 0.37f, static_cast<float>(s) + static_cast<float>(i % 3u) * 0.11f,
				static_cast<float>(i % 5u) * -0.07f);
			vertex.Normal = Vector3f(0.1f * static_cast<float>(i % 7u), -0.3f, 0.2f * static_cast<float>(s));
			vertex.Bitangent = Vector3f(1.0f, 0.0f, static_cast<float>(i) * 0.001f);
			vertex.Uv = Vector2f(static_cast<float>(i) * 0.01f, 0.5f);
			vertices.push_back(vertex);
		}
		const uint32 indexOffset = static_cast<uint32>(indices.size());
		for (uint32 i = 0u; i + 2u < count; ++i)
		{
			indices.insert(indices.end(), { i, i + 1u, i + 2u });
		}
		sections.push_back(
			MakeSection(indexOffset, static_cast<uint32>(indices.size()) - indexOffset, first, count, s));
	}

	struct SOutput
	{
		std::vector<graphics::SMeshSection> Sections;
		SMeshDerived Derived;
	};
	const auto run = [&] (SOutput& Out)
	{
		Out.Sections = sections;
		ComputeMeshDerived(vertices, indices, Out.Sections, Out.Derived);
	};
	SOutput serial;
	run(serial);

	constexpr uint32 Threads = 8u;
	std::vector<SOutput> outputs(Threads);
	std::vector<std::thread> threads;
	for (uint32 t = 0u; t < Threads; ++t)
	{
		threads.emplace_back([&, t]
		{
			for (uint32 i = 0u; i < 20u; ++i)
			{
				run(outputs[t]);
			}
		});
	}
	for (std::thread& thread : threads)
	{
		thread.join();
	}
	for (const SOutput& output : outputs)
	{
		EXPECT_TRUE(SameSections(output.Sections, serial.Sections));
		EXPECT_EQ(output.Derived.RtVertices, serial.Derived.RtVertices);
		EXPECT_EQ(std::memcmp(&output.Derived.BoundsMin, &serial.Derived.BoundsMin, sizeof(DirectX::XMFLOAT3)), 0);
		EXPECT_EQ(std::memcmp(&output.Derived.BoundsMax, &serial.Derived.BoundsMax, sizeof(DirectX::XMFLOAT3)), 0);
	}
}

TEST(ModelKernelTest, AModelMaterialsDefaultsAreTodaysForAMaterialWithNoKey)
{
	FRT_TEST_MEMORY_POOL();
	// ConvertMaterial starts from SModelMaterial{} and reads only the keys a material has (ConvertMaterialReadsTodaysFactors...
	// below, with Assimp's headers), so SModelMaterial{}'s factors are what a model material lacking a key gets, in the
	// runtime, in Translate and in the Material builder: they must be today's, which came from SMaterial{}.
	ExpectTodaysDefaults(SModelMaterial {});
}


namespace
{
// One triangle drawn twice, with two materials that name only an emissive texture (glTF's emissiveFactor defaults to black):
// "Away" by an absolute URI on another root than the model's (filled in by the test), "Here" by a relative one with no file.
constexpr FStringLiteral EmissiveGltf = R"json({
	"asset": { "version": "2.0" },
	"scene": 0,
	"scenes": [ { "nodes": [ 0 ] } ],
	"nodes": [ { "mesh": 0 } ],
	"meshes": [ { "primitives": [
		{ "attributes": { "POSITION": 0, "NORMAL": 1 }, "material": 0 },
		{ "attributes": { "POSITION": 0, "NORMAL": 1 }, "material": 1 } ] } ],
	"materials": [
		{ "name": "Away", "emissiveTexture": { "index": 0 } },
		{ "name": "Here", "emissiveTexture": { "index": 1 } } ],
	"textures": [ { "source": 0 }, { "source": 1 } ],
	"images": [ { "uri": "@AWAY@" }, { "uri": "glow.png" } ],
	"buffers": [ { "uri": "triangle.bin", "byteLength": 72 } ],
	"bufferViews": [ { "buffer": 0, "byteOffset": 0, "byteLength": 72 } ],
	"accessors": [
		{ "bufferView": 0, "byteOffset": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [ 0, 0, 0 ], "max": [ 1, 1, 0 ] },
		{ "bufferView": 0, "byteOffset": 36, "componentType": 5126, "count": 3, "type": "VEC3" } ]
}
)json";

// Positions, then normals.
constexpr float EmissiveTriangle[18] = {
	0.0f, 0.0f, 0.0f,   1.0f, 0.0f, 0.0f,   0.0f, 1.0f, 0.0f,
	0.0f, 0.0f, 1.0f,   0.0f, 0.0f, 1.0f,   0.0f, 0.0f, 1.0f,
};

// A file named on the root of a drive that exists and is not Dir's, for which std::filesystem::relative to Dir is an empty
// path with no error - the case the runtime's MakeMaterialRelative empties (a drive that does not exist gives an error
// instead, and the runtime keeps the path as written). Empty: no such drive.
std::filesystem::path FindFileOnAnotherRoot (const std::filesystem::path& Dir)
{
	const FString own = FString::FromPath(Dir.root_name()).ToUpper();
	for (char letter = 'C'; letter <= 'Z'; ++letter)
	{
		const char root[4] = { letter, ':', '/', '\0' };
		if (own == FStringView(root, 2u))
		{
			continue;
		}
		const std::filesystem::path rootPath = FStringView(root).ToPath();
		std::error_code ec;
		if (!std::filesystem::is_directory(rootPath, ec))
		{
			continue;
		}
		const std::filesystem::path file = rootPath / "FRT ModelKernelTest none" / "glow.png";
		const std::filesystem::path relative = std::filesystem::relative(file, Dir, ec);
		if (!ec && relative.empty())
		{
			return file;
		}
	}
	return {};
}
}


TEST(ModelKernelTest, TheLegacyDefaultAppliesTheEmissiveTextureFixupOnlyWhereItKeepsTheTexture)
{
	FRT_TEST_MEMORY_POOL();
	const std::filesystem::path dir = std::filesystem::temp_directory_path()
		/ FString::Format("FRT ModelKernelTest {}", platform::GetCurrentProcessId()).ToPath();
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	ASSERT_TRUE(std::filesystem::create_directories(dir, ec)) << FString::FromUtf8Lossy(ec.message()).CStr();
	struct SRemove
	{
		std::filesystem::path Dir;
		~SRemove ()
		{
			std::error_code ignored;
			std::filesystem::remove_all(Dir, ignored);
		}
	} remove { dir };

	const std::filesystem::path awayFile = FindFileOnAnotherRoot(dir);
	if (awayFile.empty())
	{
		GTEST_SKIP() << "no drive besides " << FString::FromPath(dir.root_name()).CStr()
			<< ": an absolute texture URI cannot name another root";
	}
	const FString away = FString::FromPath(awayFile, EPathStyle::Generic);
	ASSERT_TRUE(awayFile.is_absolute()) << away.CStr();
	ASSERT_TRUE(platform::WriteFileText(dir / "Emissive.gltf", FString(EmissiveGltf).Replace("@AWAY@", away.View())));
	ASSERT_TRUE(platform::WriteFileText(
		dir / "triangle.bin",
		FStringView(reinterpret_cast<const char*>(EmissiveTriangle), static_cast<uint32>(sizeof(EmissiveTriangle)))));

	const std::filesystem::path file = dir / "Emissive.gltf";
	CGltfScene scene;
	FString error;
	ASSERT_TRUE(test::models::ImportModelScene(file, scene, error)) << error.CStr();
	std::optional<graphics::SMaterialFields> awayMaterial;
	std::optional<graphics::SMaterialFields> hereMaterial;
	for (uint32 n = 0u; n < scene.Get()->mNumMaterials; ++n)
	{
		const graphics::SMaterialFields material = test::models::ImportLegacyMaterial(*scene.Get(), n, file);
		if (material.Name == FStringView("Away"))
		{
			SModelMaterial kernel;
			ConvertMaterial(*scene.Get()->mMaterials[n], kernel);
			EXPECT_EQ(kernel.SlotUris[static_cast<uint32>(EModelMaterialSlot::Emissive)], away);
			EXPECT_TRUE(
				SameFloat(kernel.Emissive[0], 1.0f) && SameFloat(kernel.Emissive[1], 1.0f)
				&& SameFloat(kernel.Emissive[2], 1.0f));
			EXPECT_TRUE(SameFloat(kernel.EmissiveIntensity, 1.0f));
			awayMaterial = material;
		}
		if (material.Name == FStringView("Here"))
		{
			hereMaterial = material;
		}
	}
	ASSERT_TRUE(awayMaterial.has_value());
	ASSERT_TRUE(hereMaterial.has_value());

	// The legacy default keeps the relative URI and applies the fixup.
	EXPECT_EQ(hereMaterial->EmissiveTexturePath, FString("glow.png"));
	EXPECT_TRUE(
		SameFloat(hereMaterial->Emissive.R, 1.0f) && SameFloat(hereMaterial->Emissive.G, 1.0f)
		&& SameFloat(hereMaterial->Emissive.B, 1.0f));
	EXPECT_TRUE(SameFloat(hereMaterial->EmissiveIntensity, 1.0f));

	// Relativizing the other-root URI clears the path and restores the original emissive factors.
	EXPECT_TRUE(awayMaterial->EmissiveTexturePath.IsEmpty())
		<< awayMaterial->EmissiveTexturePath.CStr() << " (URI " << away.CStr() << ")";
	EXPECT_TRUE(
		SameFloat(awayMaterial->Emissive.R, 0.0f) && SameFloat(awayMaterial->Emissive.G, 0.0f)
		&& SameFloat(awayMaterial->Emissive.B, 0.0f) && SameFloat(awayMaterial->Emissive.A, 1.0f))
		<< "black: glTF's emissiveFactor default, alpha 1";
	EXPECT_TRUE(SameFloat(awayMaterial->EmissiveIntensity, 0.0f)) << awayMaterial->EmissiveIntensity;
}


#if __has_include(<assimp/scene.h>)
#include <assimp/GltfMaterial.h>
#include <assimp/material.h>
#include <assimp/scene.h>


namespace
{
// One synthetic aiMesh: what to give it (an empty stream is left null).
struct SMeshSpec
{
	std::vector<aiVector3D> Positions;
	std::vector<aiVector3D> Normals;
	std::vector<aiVector3D> Tangents;
	std::vector<aiVector3D> Bitangents;
	std::vector<aiVector3D> Uvs;
	std::vector<aiColor4D> Colors;
	std::vector<std::vector<uint32>> Faces;
	unsigned int PrimitiveTypes = aiPrimitiveType_TRIANGLE;
	unsigned int Material = 0u;
};


template <typename T>
T* CopyArray (const std::vector<T>& From)
{
	if (From.empty())
	{
		return nullptr;
	}
	T* to = new T[From.size()];
	for (size_t i = 0u; i < From.size(); ++i)
	{
		to[i] = From[i];
	}
	return to;
}

aiMesh* MakeMesh (const SMeshSpec& Spec)
{
	aiMesh* mesh = new aiMesh();
	mesh->mPrimitiveTypes = Spec.PrimitiveTypes;
	mesh->mMaterialIndex = Spec.Material;
	mesh->mNumVertices = static_cast<unsigned int>(Spec.Positions.size());
	mesh->mVertices = CopyArray(Spec.Positions);
	mesh->mNormals = CopyArray(Spec.Normals);
	mesh->mTangents = CopyArray(Spec.Tangents);
	mesh->mBitangents = CopyArray(Spec.Bitangents);
	mesh->mTextureCoords[0] = CopyArray(Spec.Uvs);
	mesh->mColors[0] = CopyArray(Spec.Colors);
	mesh->mNumFaces = static_cast<unsigned int>(Spec.Faces.size());
	mesh->mFaces = Spec.Faces.empty() ? nullptr : new aiFace[Spec.Faces.size()];
	for (size_t f = 0u; f < Spec.Faces.size(); ++f)
	{
		mesh->mFaces[f].mNumIndices = static_cast<unsigned int>(Spec.Faces[f].size());
		mesh->mFaces[f].mIndices = new unsigned int[Spec.Faces[f].size()];
		for (size_t i = 0u; i < Spec.Faces[f].size(); ++i)
		{
			mesh->mFaces[f].mIndices[i] = Spec.Faces[f][i];
		}
	}
	return mesh;
}

// A scene of the given meshes (its destructor frees them).
std::unique_ptr<aiScene> MakeScene (const std::vector<SMeshSpec>& Meshes)
{
	auto scene = std::make_unique<aiScene>();
	scene->mNumMeshes = static_cast<unsigned int>(Meshes.size());
	scene->mMeshes = Meshes.empty() ? nullptr : new aiMesh*[Meshes.size()];
	for (size_t i = 0u; i < Meshes.size(); ++i)
	{
		scene->mMeshes[i] = MakeMesh(Meshes[i]);
	}
	return scene;
}

// A mesh of Count vertices along x with normals, each face (i, i+1, i+2).
SMeshSpec Strip (uint32 Count, float Y, unsigned int Material)
{
	SMeshSpec spec;
	spec.Material = Material;
	for (uint32 i = 0u; i < Count; ++i)
	{
		spec.Positions.emplace_back(static_cast<float>(i), Y + static_cast<float>(i % 2u), 0.0f);
		spec.Normals.emplace_back(0.0f, 0.0f, 1.0f);
	}
	for (uint32 i = 0u; i + 2u < Count; ++i)
	{
		spec.Faces.push_back({ i, i + 1u, i + 2u });
	}
	return spec;
}

bool SameVertices (const std::vector<graphics::SVertex>& A, const std::vector<graphics::SVertex>& B)
{
	return A.size() == B.size()
		&& (A.empty() || std::memcmp(A.data(), B.data(), A.size() * sizeof(graphics::SVertex)) == 0);
}

// Sections for ComputeMeshDerived from ConvertModel's.
std::vector<graphics::SMeshSection> ToMeshSections (const SModelStreams& Streams)
{
	std::vector<graphics::SMeshSection> sections(Streams.Sections.size());
	for (size_t s = 0u; s < sections.size(); ++s)
	{
		sections[s] = MakeSection(
			Streams.Sections[s].IndexOffset, Streams.Sections[s].IndexCount, Streams.Sections[s].VertexOffset,
			Streams.Sections[s].VertexCount, Streams.Sections[s].MaterialIndex);
	}
	return sections;
}
}


TEST(ModelKernelTest, MeshesWithoutTrianglesOrNormalsAreSkippedAndTheRestLaidOutInAssimpOrder)
{
	SMeshSpec lines = Strip(4u, 0.0f, 7u);
	lines.PrimitiveTypes = aiPrimitiveType_LINE;
	SMeshSpec noNormals = Strip(5u, 1.0f, 8u);
	noNormals.Normals.clear();
	const std::unique_ptr<aiScene> scene =
		MakeScene({ Strip(3u, 0.0f, 2u), lines, noNormals, Strip(5u, 2.0f, 1u), Strip(4u, 3.0f, 0u) });

	SModelStreams streams;
	FString error;
	ASSERT_TRUE(ConvertModel(*scene, SModelConvertOptions {}, streams, error)) << error.CStr();
	ASSERT_EQ(streams.Sections.size(), 3u) << "the line mesh and the mesh without normals are skipped";
	EXPECT_EQ(streams.Sections[0], (SModelSection { 0u, 3u, 0u, 3u, 2u }));
	EXPECT_EQ(streams.Sections[1], (SModelSection { 3u, 9u, 3u, 5u, 1u }))
		<< "offsets are cumulative over the kept meshes";
	EXPECT_EQ(streams.Sections[2], (SModelSection { 12u, 6u, 8u, 4u, 0u }));
	EXPECT_EQ(streams.Vertices.size(), 12u);
	ASSERT_EQ(streams.Indices.size(), 18u);
	EXPECT_EQ(streams.Indices[3], 0u) << "indices are section-local";
	EXPECT_TRUE(SameFloat(streams.Vertices[3].Position.y, 2.0f))
		<< "the second kept mesh's first vertex follows the first's";
}

TEST(ModelKernelTest, DefaultTangentsWhenEitherIsMissingAndTheBitangentIsNegatedWhenBothArePresent)
{
	SMeshSpec both = Strip(3u, 0.0f, 0u);
	SMeshSpec tangentsOnly = Strip(3u, 0.0f, 0u);
	SMeshSpec bitangentsOnly = Strip(3u, 0.0f, 0u);
	for (uint32 i = 0u; i < 3u; ++i)
	{
		both.Tangents.emplace_back(0.6f, 0.8f, 0.0f);
		both.Bitangents.emplace_back(0.0f, 0.25f, -0.5f);
		tangentsOnly.Tangents.emplace_back(0.6f, 0.8f, 0.0f);
		bitangentsOnly.Bitangents.emplace_back(0.0f, 0.25f, -0.5f);
	}
	const std::unique_ptr<aiScene> scene = MakeScene({ both, tangentsOnly, bitangentsOnly });
	SModelStreams streams;
	FString error;
	ASSERT_TRUE(ConvertModel(*scene, SModelConvertOptions {}, streams, error)) << error.CStr();
	ASSERT_EQ(streams.Vertices.size(), 9u);

	const graphics::SVertex& withBoth = streams.Vertices[0];
	EXPECT_TRUE(
		SameFloat(withBoth.Tangent.x, 0.6f) && SameFloat(withBoth.Tangent.y, 0.8f)
		&& SameFloat(withBoth.Tangent.z, 0.0f));
	EXPECT_TRUE(
		SameFloat(withBoth.Bitangent.x, -0.0f) && SameFloat(withBoth.Bitangent.y, -0.25f)
		&& SameFloat(withBoth.Bitangent.z, 0.5f))
		<< "the stored bitangent is Assimp's negated (the glTF convention after FlipUVs), -0 included";
	for (const uint32 v : { 3u, 6u })
	{
		const graphics::SVertex& vertex = streams.Vertices[v];
		EXPECT_TRUE(
			SameFloat(vertex.Tangent.x, 1.0f) && SameFloat(vertex.Tangent.y, 0.0f) && SameFloat(vertex.Tangent.z, 0.0f))
			<< v;
		EXPECT_TRUE(
			SameFloat(vertex.Bitangent.x, 0.0f) && SameFloat(vertex.Bitangent.y, 0.0f)
			&& SameFloat(vertex.Bitangent.z, 1.0f))
			<< v;
	}
}

TEST(ModelKernelTest, UvAndColourDefaultsAndCopiesAndDegenerateFaces)
{
	SMeshSpec plain = Strip(4u, 0.0f, 0u);
	plain.Faces = { { 0u, 1u, 2u }, { 1u, 2u }, { 0u, 1u, 2u, 3u }, { 3u, 2u, 1u } };
	SMeshSpec painted = Strip(3u, 0.0f, 0u);
	for (uint32 i = 0u; i < 3u; ++i)
	{
		painted.Uvs.emplace_back(0.25f * static_cast<float>(i), 0.75f, 0.5f);
		painted.Colors.emplace_back(0.1f, 0.2f, 0.3f, 0.4f);
	}
	const std::unique_ptr<aiScene> scene = MakeScene({ plain, painted });
	SModelStreams streams;
	FString error;
	ASSERT_TRUE(ConvertModel(*scene, SModelConvertOptions {}, streams, error)) << error.CStr();
	ASSERT_EQ(streams.Indices.size(), 15u);

	EXPECT_EQ(
		(std::vector<uint32>(streams.Indices.begin(), streams.Indices.begin() + 12)),
		(std::vector<uint32> { 0u, 1u, 2u, 0u, 0u, 0u, 0u, 0u, 0u, 3u, 2u, 1u }))
		<< "a face of 2 or 4 indices is 0, 0, 0";
	const graphics::SVertex& plainVertex = streams.Vertices[1];
	EXPECT_TRUE(SameFloat(plainVertex.Uv.x, 0.0f) && SameFloat(plainVertex.Uv.y, 0.0f));
	EXPECT_TRUE(
		SameFloat(plainVertex.Color.x, 1.0f) && SameFloat(plainVertex.Color.y, 1.0f)
		&& SameFloat(plainVertex.Color.z, 1.0f) && SameFloat(plainVertex.Color.w, 1.0f));
	const graphics::SVertex& paintedVertex = streams.Vertices[4 + 2];
	EXPECT_TRUE(SameFloat(paintedVertex.Uv.x, 0.5f) && SameFloat(paintedVertex.Uv.y, 0.75f))
		<< "the first uv set's x and y";
	EXPECT_TRUE(
		SameFloat(paintedVertex.Color.x, 0.1f) && SameFloat(paintedVertex.Color.y, 0.2f)
		&& SameFloat(paintedVertex.Color.z, 0.3f) && SameFloat(paintedVertex.Color.w, 0.4f));
	EXPECT_TRUE(SameFloat(paintedVertex.Normal.z, 1.0f));
}

TEST(ModelKernelTest, ScaleFactorScalesPositionsOnlyAndOneKeepsEveryBit)
{
	SMeshSpec spec = Strip(3u, 0.0f, 0u);
	spec.Positions[1] = aiVector3D(0.1f, 3.3f, -7.7f);
	for (uint32 i = 0u; i < 3u; ++i)
	{
		spec.Tangents.emplace_back(1.0f, 0.0f, 0.0f);
		spec.Bitangents.emplace_back(0.0f, 1.0f, 0.0f);
	}
	const std::unique_ptr<aiScene> scene = MakeScene({ spec });
	SModelStreams unit;
	SModelStreams scaled;
	FString error;
	ASSERT_TRUE(ConvertModel(*scene, SModelConvertOptions {}, unit, error)) << error.CStr();
	ASSERT_TRUE(ConvertModel(*scene, SModelConvertOptions { 0.01 }, scaled, error)) << error.CStr();

	const graphics::SVertex& u = unit.Vertices[1];
	const graphics::SVertex& s = scaled.Vertices[1];
	EXPECT_TRUE(SameFloat(u.Position.x, 0.1f) && SameFloat(u.Position.y, 3.3f) && SameFloat(u.Position.z, -7.7f))
		<< "1 keeps the bits";
	EXPECT_TRUE(
		SameFloat(s.Position.x, static_cast<float>(static_cast<double>(0.1f) * 0.01))
		&& SameFloat(s.Position.y, static_cast<float>(static_cast<double>(3.3f) * 0.01))
		&& SameFloat(s.Position.z, static_cast<float>(static_cast<double>(-7.7f) * 0.01)));
	EXPECT_EQ(std::memcmp(&u.Uv, &s.Uv, sizeof(graphics::SVertex) - offsetof(graphics::SVertex, Uv)), 0)
		<< "uv, normal, tangent, bitangent and colour are untouched";
}

TEST(ModelKernelTest, AScenePromisingMeshesItDoesNotHoldIsRefused)
{
	aiScene scene;
	scene.mNumMeshes = 2u;
	scene.mMeshes = nullptr;
	SModelStreams streams;
	streams.Vertices.resize(3u);
	FString error;
	EXPECT_FALSE(ConvertModel(scene, SModelConvertOptions {}, streams, error));
	EXPECT_FALSE(error.IsEmpty());
	EXPECT_TRUE(streams.Vertices.empty()) << "Out is replaced";
	scene.mNumMeshes = 0u;
}

TEST(ModelKernelTest, AFaceNamingAVertexPastItsMeshIsRefused)
{
	// Assimp's glTF importer drops such faces (glTF2Importer.cpp's SetFaceAndAdvance3), so no glTF reaches the kernel with one;
	// the kernel takes any aiScene, and an index past the vertex stream would reach the GPU and the derived data.
	SMeshSpec bad = Strip(4u, 0.0f, 0u);
	bad.Faces[1] = { 1u, 2u, 4u };
	const std::unique_ptr<aiScene> scene = MakeScene({ Strip(3u, 0.0f, 0u), bad });
	SModelStreams streams;
	FString error;
	EXPECT_FALSE(ConvertModel(*scene, SModelConvertOptions {}, streams, error));
	EXPECT_TRUE(error.View().Contains("mesh 1") && error.View().Contains("face 1") && error.View().Contains("vertex 4"))
		<< error.CStr();
	EXPECT_TRUE(streams.Vertices.empty() && streams.Indices.empty() && streams.Sections.empty()) << "Out is replaced";

	// A degenerate face (not three indices) is still 0, 0, 0, whatever it names.
	SMeshSpec degenerate = Strip(3u, 0.0f, 0u);
	degenerate.Faces.push_back({ 7u, 8u });
	const std::unique_ptr<aiScene> kept = MakeScene({ degenerate });
	ASSERT_TRUE(ConvertModel(*kept, SModelConvertOptions {}, streams, error)) << error.CStr();
	EXPECT_EQ(streams.Indices, (std::vector<uint32> { 0u, 1u, 2u, 0u, 0u, 0u }));
}

TEST(ModelKernelTest, ConvertMaterialReadsTodaysFactorsSlotsAndTheEmissiveTextureRule)
{
	aiMaterial empty;
	SModelMaterial defaults;
	defaults.Label = FString("material:#0");
	defaults.GltfIndex = 4u;
	defaults.Metallic = 0.75f;
	defaults.SlotUris[0] = FString("stale.png");
	ConvertMaterial(empty, defaults);
	EXPECT_EQ(defaults.Label, FString("material:#0")) << "Label and GltfIndex are the caller's";
	EXPECT_EQ(defaults.GltfIndex, 4u);
	// No key: today's factors, SMaterial{}'s field by field (not SModelMaterial{}'s, which this function starts from).
	ExpectTodaysDefaults(defaults);

	aiMaterial material;
	const aiColor4D diffuse(0.5f, 0.25f, 0.125f, 1.0f);
	material.AddProperty(&diffuse, 1, AI_MATKEY_COLOR_DIFFUSE);
	const aiColor3D emissive(0.0f, 0.0f, 0.0f);
	material.AddProperty(&emissive, 1, AI_MATKEY_COLOR_EMISSIVE);
	const float strength = 4.0f;
	material.AddProperty(&strength, 1, AI_MATKEY_EMISSIVE_INTENSITY);
	const aiString blend("BLEND");
	material.AddProperty(&blend, AI_MATKEY_GLTF_ALPHAMODE);
	const aiString escaped("textures/Brick%20Wall.png");
	material.AddProperty(&escaped, AI_MATKEY_TEXTURE(aiTextureType_DIFFUSE, 0));
	const aiString metalness("mr.png");
	material.AddProperty(&metalness, AI_MATKEY_TEXTURE(aiTextureType_METALNESS, 0));
	const aiString unknown("packed.png");
	material.AddProperty(&unknown, AI_MATKEY_TEXTURE(aiTextureType_UNKNOWN, 0));
	const aiString glow("glow.png");
	material.AddProperty(&glow, AI_MATKEY_TEXTURE(aiTextureType_EMISSIVE, 0));

	SModelMaterial read;
	ConvertMaterial(material, read);
	EXPECT_TRUE(
		SameFloat(read.BaseColor[0], 0.5f) && SameFloat(read.BaseColor[1], 0.25f)
		&& SameFloat(read.BaseColor[2], 0.125f))
		<< "the diffuse colour when there is no base colour";
	EXPECT_TRUE(SameFloat(read.Metallic, 0.0f));
	EXPECT_EQ(read.AlphaMode, EModelAlphaMode::Blend);
	EXPECT_EQ(read.SlotUris[static_cast<uint32>(EModelMaterialSlot::BaseColor)], FString("textures/Brick%20Wall.png"));
	EXPECT_EQ(
		read.SlotDecodedUris[static_cast<uint32>(EModelMaterialSlot::BaseColor)], FString("textures/Brick Wall.png"));
	EXPECT_EQ(read.SlotUris[static_cast<uint32>(EModelMaterialSlot::MetallicRoughness)], FString("packed.png"))
		<< "UNKNOWN comes before METALNESS among the metallic-roughness candidates";
	EXPECT_TRUE(read.SlotDecodedUris[static_cast<uint32>(EModelMaterialSlot::MetallicRoughness)].IsEmpty())
		<< "no escape: no decoded form";
	EXPECT_TRUE(read.SlotUris[static_cast<uint32>(EModelMaterialSlot::Normal)].IsEmpty());
	// No emission, so the strength is not taken (intensity 0); then the emissive texture makes it white at 1.
	EXPECT_TRUE(
		SameFloat(read.Emissive[0], 1.0f) && SameFloat(read.Emissive[1], 1.0f) && SameFloat(read.Emissive[2], 1.0f));
	EXPECT_TRUE(SameFloat(read.EmissiveIntensity, 1.0f));

	aiMaterial lit;
	const aiColor3D red(2.0f, 0.0f, 0.0f);
	lit.AddProperty(&red, 1, AI_MATKEY_COLOR_EMISSIVE);
	lit.AddProperty(&strength, 1, AI_MATKEY_EMISSIVE_INTENSITY);
	SModelMaterial readLit;
	ConvertMaterial(lit, readLit);
	EXPECT_TRUE(SameFloat(readLit.Emissive[0], 2.0f) && SameFloat(readLit.EmissiveIntensity, 4.0f))
		<< "some emission takes the strength";
}

TEST(ModelKernelTest, TheKernelGivesEqualOutputsFromEightThreadsAtOnce)
{
	std::vector<SMeshSpec> specs;
	for (uint32 m = 0u; m < 6u; ++m)
	{
		SMeshSpec spec = Strip(200u + 37u * m, static_cast<float>(m), m);
		for (size_t i = 0u; i < spec.Positions.size(); ++i)
		{
			spec.Tangents.emplace_back(0.0f, 1.0f, 0.0f);
			spec.Bitangents.emplace_back(1.0f, 0.0f, static_cast<float>(i) * 0.001f);
			spec.Uvs.emplace_back(static_cast<float>(i) * 0.01f, 0.5f, 0.0f);
		}
		specs.push_back(std::move(spec));
	}
	const std::unique_ptr<aiScene> scene = MakeScene(specs);

	struct SOutput
	{
		SModelStreams Streams;
		std::vector<graphics::SMeshSection> Sections;
		SMeshDerived Derived;
		bool bConverted = false;
	};
	const auto run = [&] (SOutput& Out)
	{
		FString error;
		Out.bConverted = ConvertModel(*scene, SModelConvertOptions { 0.5 }, Out.Streams, error);
		Out.Sections = ToMeshSections(Out.Streams);
		ComputeMeshDerived(Out.Streams.Vertices, Out.Streams.Indices, Out.Sections, Out.Derived);
	};
	SOutput serial;
	run(serial);
	ASSERT_TRUE(serial.bConverted);

	constexpr uint32 Threads = 8u;
	std::vector<SOutput> outputs(Threads);
	std::vector<std::thread> threads;
	for (uint32 t = 0u; t < Threads; ++t)
	{
		threads.emplace_back([&, t]
		{
			for (uint32 i = 0u; i < 20u; ++i)
			{
				run(outputs[t]);
			}
		});
	}
	for (std::thread& thread : threads)
	{
		thread.join();
	}
	for (const SOutput& output : outputs)
	{
		EXPECT_TRUE(output.bConverted);
		EXPECT_TRUE(SameVertices(output.Streams.Vertices, serial.Streams.Vertices));
		EXPECT_EQ(output.Streams.Indices, serial.Streams.Indices);
		EXPECT_EQ(output.Streams.Sections, serial.Streams.Sections);
		EXPECT_TRUE(SameSections(output.Sections, serial.Sections));
		EXPECT_EQ(output.Derived.RtVertices, serial.Derived.RtVertices);
		EXPECT_EQ(std::memcmp(&output.Derived.BoundsMin, &serial.Derived.BoundsMin, sizeof(DirectX::XMFLOAT3)), 0);
		EXPECT_EQ(std::memcmp(&output.Derived.BoundsMax, &serial.Derived.BoundsMax, sizeof(DirectX::XMFLOAT3)), 0);
	}
}

#else

TEST(ModelKernelTest, TheSyntheticSceneCasesNeedAssimpsHeaders)
{
	FAIL()
		<< "Core-Test does not see Assimp's headers (no useAssimp in Premake/Projects/core-test.lua), so the model kernel's "
			"synthetic-scene cases (ConvertModel's and ConvertMaterial's rules, M9a decision 18) are compiled out: M9a piece K9a's "
			"Premake request (useAssimp() and Assimp's import library where Core is a DLL, in core-test.lua) must be applied before "
			"this branch merges";
}

#endif
