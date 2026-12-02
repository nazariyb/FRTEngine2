// The model kernel's rules (Assets/Pipeline/Builders/ModelKernel.h, Assets/Types/MeshDerived.h; AssetManager-Design §7.7,
// §14.3; M9a decisions 11, 18; piece K9a), each on a synthetic Assimp scene built here, so a rule the golden's six models
// happen not to reach is still held (MeshKernel-Demo.txt holds the whole of today's output for the templates). Invariants:
// - ConvertModel skips a mesh without the triangle bit or without normals, lays the rest out at cumulative offsets in aiMesh
//   order with their material indices, copies positions, normals, tangents, the first uv set and the first colour set, and
//   negates the bitangent; without tangents or bitangents it writes (1, 0, 0) and (0, 0, 1), without uvs (0, 0), without
//   colours white; a face of other than three indices becomes 0, 0, 0; ScaleFactor multiplies positions only (1 keeps every
//   bit); a scene that counts meshes it does not hold is refused;
// - ConvertMaterial reads today's factors and slots: base colour (else diffuse), metallic 0 without its key, the emissive
//   intensity only with some emission, the alpha mode by name, each slot's first candidate texture with its URI escapes
//   decoded, and an emissive texture with no intensity emits white at 1;
// - ComputeMeshDerived accumulates a section's area in double from float cross products - a float-only sum differs on the
//   scene used here, so the rule is seen - its centroid from (a + b + c) summed in float, its bounds over its triangles, and
//   falls back to the model's bounds for a section without a triangle;
// - the kernel's outputs are equal from 8 threads at once (pure: no shared state);
// - Assimp's two threshold cosines (CalcTangentsProcess's 45 degrees, GenVertexNormalsProcess's 175) are bit-equal with the
//   CRT's FMA3 paths off and on (_set_FMA3_enable), so the import does not depend on the CRT's choice on this machine
//   (decision 18: if a future machine differs, the import's tangents may differ in the last bit there, and the golden and
//   the builder's --determinism-check name it); where the CPU has FMA3, the switch is seen to take effect (some double
//   cosines differ), so the equality is a finding about float cosf, not a switch that did nothing.
// The scene cases need Assimp's headers, which Core-Test sees only with K9a's Premake request (useAssimp in core-test.lua);
// without them they compile out and one case says so. Every configuration.
#include <gtest/gtest.h>

#include <bit>
#include <cmath>
#include <cstring>
#include <intrin.h>
#include <math.h>
#include <thread>
#include <vector>

#include "TestCommon.h"

#include "Assets/Pipeline/Builders/ModelKernel.h"
#include "Assets/Types/MeshDerived.h"
#include "Assets/Types/MeshTypes.h"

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

	std::printf("[ fma3     ] cos(45 deg) %08x / %08x, cos(175 deg) %08x / %08x (off / on); of 100000 spread cosines %u float and %u "
		"double ones differ\n", std::bit_cast<uint32>(tangents0), std::bit_cast<uint32>(tangents1), std::bit_cast<uint32>(normals0),
		std::bit_cast<uint32>(normals1), CountDiffering(floats0, floats1), CountDiffering(doubles0, doubles1));

	// The switch takes effect in this process (double cosines differ in their last bits, about 1 in 90 here), so the equality
	// below is a finding, not a switch that did nothing. Only where the CPU and the OS give the CRT an FMA3 path.
	if (CanUseFma3())
	{
		EXPECT_GT(CountDiffering(doubles0, doubles1), 0u) << "_set_FMA3_enable changed no double cosine on a CPU with FMA3: the CRT "
			"no longer switches paths, so this case no longer shows that Assimp's float thresholds are independent of the switch";
	}
	const char* risk = "with the CRT's FMA3 paths off and on this machine computes another threshold cosine, so Assimp's import (its "
		"tangent smoothing, CalcTangentsProcess.cpp:245, and normal smoothing below 175 degrees) depends on the CRT's choice: M9a "
		"decision 18 sets no _set_FMA3_enable, which is safe only while both are equal";
	EXPECT_EQ(std::bit_cast<uint32>(tangents0), std::bit_cast<uint32>(tangents1)) << risk;
	EXPECT_EQ(std::bit_cast<uint32>(normals0), std::bit_cast<uint32>(normals1)) << risk;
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

bool SameFloat (float A, float B)
{
	return std::bit_cast<uint32>(A) == std::bit_cast<uint32>(B);
}

bool SameVertices (const std::vector<graphics::SVertex>& A, const std::vector<graphics::SVertex>& B)
{
	return A.size() == B.size() && (A.empty() || std::memcmp(A.data(), B.data(), A.size() * sizeof(graphics::SVertex)) == 0);
}

bool SameSections (std::span<const graphics::SMeshSection> A, std::span<const graphics::SMeshSection> B)
{
	return A.size() == B.size() && (A.empty() || std::memcmp(A.data(), B.data(), A.size() * sizeof(graphics::SMeshSection)) == 0);
}

// Sections for ComputeMeshDerived from ConvertModel's.
std::vector<graphics::SMeshSection> ToMeshSections (const SModelStreams& Streams)
{
	std::vector<graphics::SMeshSection> sections(Streams.Sections.size());
	for (size_t s = 0u; s < sections.size(); ++s)
	{
		sections[s].IndexOffset = Streams.Sections[s].IndexOffset;
		sections[s].IndexCount = Streams.Sections[s].IndexCount;
		sections[s].VertexOffset = Streams.Sections[s].VertexOffset;
		sections[s].VertexCount = Streams.Sections[s].VertexCount;
		sections[s].MaterialIndex = Streams.Sections[s].MaterialIndex;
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
	const std::unique_ptr<aiScene> scene = MakeScene({ Strip(3u, 0.0f, 2u), lines, noNormals, Strip(5u, 2.0f, 1u), Strip(4u, 3.0f, 0u) });

	SModelStreams streams;
	FString error;
	ASSERT_TRUE(ConvertModel(*scene, SModelConvertOptions {}, streams, error)) << error.CStr();
	ASSERT_EQ(streams.Sections.size(), 3u) << "the line mesh and the mesh without normals are skipped";
	EXPECT_EQ(streams.Sections[0], (SModelSection { 0u, 3u, 0u, 3u, 2u }));
	EXPECT_EQ(streams.Sections[1], (SModelSection { 3u, 9u, 3u, 5u, 1u })) << "offsets are cumulative over the kept meshes";
	EXPECT_EQ(streams.Sections[2], (SModelSection { 12u, 6u, 8u, 4u, 0u }));
	EXPECT_EQ(streams.Vertices.size(), 12u);
	ASSERT_EQ(streams.Indices.size(), 18u);
	EXPECT_EQ(streams.Indices[3], 0u) << "indices are section-local";
	EXPECT_TRUE(SameFloat(streams.Vertices[3].Position.y, 2.0f)) << "the second kept mesh's first vertex follows the first's";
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
	EXPECT_TRUE(SameFloat(withBoth.Tangent.x, 0.6f) && SameFloat(withBoth.Tangent.y, 0.8f) && SameFloat(withBoth.Tangent.z, 0.0f));
	EXPECT_TRUE(SameFloat(withBoth.Bitangent.x, -0.0f) && SameFloat(withBoth.Bitangent.y, -0.25f) && SameFloat(withBoth.Bitangent.z, 0.5f))
		<< "the stored bitangent is Assimp's negated (the glTF convention after FlipUVs), -0 included";
	for (const uint32 v : { 3u, 6u })
	{
		const graphics::SVertex& vertex = streams.Vertices[v];
		EXPECT_TRUE(SameFloat(vertex.Tangent.x, 1.0f) && SameFloat(vertex.Tangent.y, 0.0f) && SameFloat(vertex.Tangent.z, 0.0f)) << v;
		EXPECT_TRUE(SameFloat(vertex.Bitangent.x, 0.0f) && SameFloat(vertex.Bitangent.y, 0.0f) && SameFloat(vertex.Bitangent.z, 1.0f)) << v;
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

	EXPECT_EQ((std::vector<uint32>(streams.Indices.begin(), streams.Indices.begin() + 12)),
		(std::vector<uint32> { 0u, 1u, 2u, 0u, 0u, 0u, 0u, 0u, 0u, 3u, 2u, 1u })) << "a face of 2 or 4 indices is 0, 0, 0";
	const graphics::SVertex& plainVertex = streams.Vertices[1];
	EXPECT_TRUE(SameFloat(plainVertex.Uv.x, 0.0f) && SameFloat(plainVertex.Uv.y, 0.0f));
	EXPECT_TRUE(SameFloat(plainVertex.Color.x, 1.0f) && SameFloat(plainVertex.Color.y, 1.0f) && SameFloat(plainVertex.Color.z, 1.0f)
		&& SameFloat(plainVertex.Color.w, 1.0f));
	const graphics::SVertex& paintedVertex = streams.Vertices[4 + 2];
	EXPECT_TRUE(SameFloat(paintedVertex.Uv.x, 0.5f) && SameFloat(paintedVertex.Uv.y, 0.75f)) << "the first uv set's x and y";
	EXPECT_TRUE(SameFloat(paintedVertex.Color.x, 0.1f) && SameFloat(paintedVertex.Color.y, 0.2f) && SameFloat(paintedVertex.Color.z, 0.3f)
		&& SameFloat(paintedVertex.Color.w, 0.4f));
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
	EXPECT_TRUE(SameFloat(u.Position.x, 0.1f) && SameFloat(u.Position.y, 3.3f) && SameFloat(u.Position.z, -7.7f)) << "1 keeps the bits";
	EXPECT_TRUE(SameFloat(s.Position.x, static_cast<float>(static_cast<double>(0.1f) * 0.01))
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

TEST(ModelKernelTest, ConvertMaterialReadsTodaysFactorsSlotsAndTheEmissiveTextureRule)
{
	aiMaterial empty;
	SModelMaterial defaults;
	defaults.Label = FString("material:#0");
	defaults.GltfIndex = 4u;
	ConvertMaterial(empty, defaults);
	EXPECT_EQ(defaults.Label, FString("material:#0")) << "Label and GltfIndex are the caller's";
	EXPECT_EQ(defaults.GltfIndex, 4u);
	EXPECT_TRUE(defaults.IsStoredEqual([] { SModelMaterial m; m.Label = FString("material:#0"); m.GltfIndex = 4u; return m; }()))
		<< "no key: today's defaults (white, metallic 0, roughness 1, no emission, opaque, cutoff 0.5)";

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
	EXPECT_TRUE(SameFloat(read.BaseColor[0], 0.5f) && SameFloat(read.BaseColor[1], 0.25f) && SameFloat(read.BaseColor[2], 0.125f))
		<< "the diffuse colour when there is no base colour";
	EXPECT_TRUE(SameFloat(read.Metallic, 0.0f));
	EXPECT_EQ(read.AlphaMode, EModelAlphaMode::Blend);
	EXPECT_EQ(read.SlotUris[static_cast<uint32>(EModelMaterialSlot::BaseColor)], FString("textures/Brick%20Wall.png"));
	EXPECT_EQ(read.SlotDecodedUris[static_cast<uint32>(EModelMaterialSlot::BaseColor)], FString("textures/Brick Wall.png"));
	EXPECT_EQ(read.SlotUris[static_cast<uint32>(EModelMaterialSlot::MetallicRoughness)], FString("packed.png"))
		<< "UNKNOWN comes before METALNESS among the metallic-roughness candidates";
	EXPECT_TRUE(read.SlotDecodedUris[static_cast<uint32>(EModelMaterialSlot::MetallicRoughness)].IsEmpty()) << "no escape: no decoded form";
	EXPECT_TRUE(read.SlotUris[static_cast<uint32>(EModelMaterialSlot::Normal)].IsEmpty());
	// No emission, so the strength is not taken (intensity 0); then the emissive texture makes it white at 1.
	EXPECT_TRUE(SameFloat(read.Emissive[0], 1.0f) && SameFloat(read.Emissive[1], 1.0f) && SameFloat(read.Emissive[2], 1.0f));
	EXPECT_TRUE(SameFloat(read.EmissiveIntensity, 1.0f));

	aiMaterial lit;
	const aiColor3D red(2.0f, 0.0f, 0.0f);
	lit.AddProperty(&red, 1, AI_MATKEY_COLOR_EMISSIVE);
	lit.AddProperty(&strength, 1, AI_MATKEY_EMISSIVE_INTENSITY);
	SModelMaterial readLit;
	ConvertMaterial(lit, readLit);
	EXPECT_TRUE(SameFloat(readLit.Emissive[0], 2.0f) && SameFloat(readLit.EmissiveIntensity, 4.0f)) << "some emission takes the strength";
}

TEST(ModelKernelTest, SectionAreaAccumulatesInDoubleCentroidsSumInFloatAndAnEmptySectionTakesTheModelBounds)
{
	// One right triangle of area 2^25 (legs 2^13), then 1000 of area 0.5: in float every 0.5 is lost next to 2^25 (its ulp
	// is 4), in double they add up.
	SMeshSpec spec;
	const auto add = [&] (float X, float Y, float Leg)
	{
		const uint32 base = static_cast<uint32>(spec.Positions.size());
		spec.Positions.emplace_back(X, Y, 0.0f);
		spec.Positions.emplace_back(X + Leg, Y, 0.0f);
		spec.Positions.emplace_back(X, Y + Leg, 0.0f);
		for (uint32 i = 0u; i < 3u; ++i)
		{
			spec.Normals.emplace_back(0.0f, 0.0f, 1.0f);
		}
		spec.Faces.push_back({ base, base + 1u, base + 2u });
	};
	add(0.0f, 0.0f, 8192.0f);
	for (uint32 i = 0u; i < 1000u; ++i)
	{
		add(-10.0f - static_cast<float>(i % 7u), -3.0f - static_cast<float>(i % 5u), 1.0f);
	}
	SMeshSpec faceless = Strip(3u, 9000.0f, 1u);
	faceless.Faces.clear();
	const std::unique_ptr<aiScene> scene = MakeScene({ spec, faceless });

	SModelStreams streams;
	FString error;
	ASSERT_TRUE(ConvertModel(*scene, SModelConvertOptions {}, streams, error)) << error.CStr();
	std::vector<graphics::SMeshSection> sections = ToMeshSections(streams);
	SMeshDerived derived;
	ComputeMeshDerived(streams.Vertices, streams.Indices, sections, derived);
	ASSERT_EQ(sections.size(), 2u);

	// The rule written out again: double sums of float cross products and of float (a + b + c), and the float-only sum.
	double area = 0.0, cx = 0.0, cy = 0.0, cz = 0.0;
	float floatArea = 0.0f;
	for (size_t t = 0u; t < spec.Faces.size(); ++t)
	{
		const graphics::SVertex* v = &streams.Vertices[t * 3u];
		const float e1x = v[1].Position.x - v[0].Position.x, e1y = v[1].Position.y - v[0].Position.y;
		const float e2x = v[2].Position.x - v[0].Position.x, e2y = v[2].Position.y - v[0].Position.y;
		const float nz = e1x * e2y - e1y * e2x;
		const double triArea = 0.5 * std::sqrt(static_cast<double>(nz) * nz);
		area += triArea;
		floatArea += static_cast<float>(triArea);
		cx += triArea * (v[0].Position.x + v[1].Position.x + v[2].Position.x) / 3.0;
		cy += triArea * (v[0].Position.y + v[1].Position.y + v[2].Position.y) / 3.0;
		cz += triArea * (v[0].Position.z + v[1].Position.z + v[2].Position.z) / 3.0;
	}
	ASSERT_FALSE(SameFloat(static_cast<float>(area), floatArea)) << "the scene must tell a double sum from a float one";
	EXPECT_TRUE(SameFloat(sections[0].Area, static_cast<float>(area))) << sections[0].Area << " vs " << static_cast<float>(area)
		<< " (a float-only sum gives " << floatArea << ")";
	EXPECT_TRUE(SameFloat(sections[0].Centroid.x, static_cast<float>(cx / area)) && SameFloat(sections[0].Centroid.y, static_cast<float>(cy / area))
		&& SameFloat(sections[0].Centroid.z, static_cast<float>(cz / area)));
	EXPECT_TRUE(SameFloat(sections[0].BoundsMin.x, -16.0f) && SameFloat(sections[0].BoundsMin.y, -7.0f) && SameFloat(sections[0].BoundsMax.x, 8192.0f)
		&& SameFloat(sections[0].BoundsMax.y, 8192.0f)) << "a section's bounds are its triangles'";

	EXPECT_TRUE(SameFloat(derived.BoundsMax.y, 9001.0f)) << "the model's bounds cover every vertex, the faceless mesh's too";
	EXPECT_TRUE(SameFloat(sections[1].Area, 0.0f));
	EXPECT_TRUE(SameFloat(sections[1].Centroid.x, 0.0f) && SameFloat(sections[1].Centroid.y, 0.0f) && SameFloat(sections[1].Centroid.z, 0.0f));
	EXPECT_EQ(std::memcmp(&sections[1].BoundsMin, &derived.BoundsMin, sizeof(DirectX::XMFLOAT3)), 0) << "no triangle: the model's bounds";
	EXPECT_EQ(std::memcmp(&sections[1].BoundsMax, &derived.BoundsMax, sizeof(DirectX::XMFLOAT3)), 0);
	EXPECT_EQ(derived.RtVertices.size(), streams.Vertices.size() * SRtVertexBytes);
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
		threads.emplace_back([&, t] { for (uint32 i = 0u; i < 20u; ++i) { run(outputs[t]); } });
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
	GTEST_SKIP() << "Core-Test does not see Assimp's headers (no useAssimp in Premake/Projects/core-test.lua): the synthetic-scene "
		"cases of the model kernel compile in once M9a piece K9a's Premake request is applied";
}

#endif
