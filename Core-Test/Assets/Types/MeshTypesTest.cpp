// The cooked mesh and model formats (Assets/Types/MeshTypes.h; AssetManager-Design §11.3; M9a decisions 3, 18, 20, 21;
// piece S0b). Invariants:
// - a cooked mesh round-trips through its Header chunk: counts, layouts, flags, bounds and every section field bit for bit,
//   its bulk table exactly the streams the payload names (Vertices and Indices for the CPU, RtVertices a GPU buffer, absent
//   without the RT stream), every byte at the offset the layout gives;
// - a reader refuses each malformed field once, naming it, and keeps nothing half read; the writer refuses what the reader
//   would and writes nothing;
// - a cooked model round-trips (its import table and the payload indexing it), and its reader and writer refuse an import
//   index outside the table, a node table and the wrong container;
// - the imports counter counts each NoteModelImport once;
// - the layout constants are the engine's records (static_asserts here and in MeshTypes.cpp): the cooked bytes store them.
// Compiled into Release (the mesh and model types read these), so every case runs in every configuration.
#include <gtest/gtest.h>

#include <bit>
#include <vector>

#include "Assets/Types/CookedLayout.h"
#include "Assets/Types/MeshTypes.h"
#include "Graphics/Render/GraphicsCoreTypes.h"

using namespace frt;
using namespace frt::assets;

static_assert(
	static_cast<uint16>(EVertexLayout::Vertex72) == 1u && static_cast<uint16>(ERtVertexLayout::None) == 0u
	&& static_cast<uint16>(ERtVertexLayout::Rt28) == 1u);
static_assert(
	SVertexBytes == sizeof(graphics::SVertex) && SRtVertexBytes == 28u
	&& CookedMeshSectionBytes == sizeof(graphics::SMeshSection));
static_assert(MeshFlagHasRtStream == 1u && MeshFlagCpuRtResident == 2u);


namespace
{
void Poke (std::vector<uint8>& Bytes, uint64 Offset, uint64 Value, uint32 Size)
{
	for (uint32 i = 0u; i < Size; ++i)
	{
		Bytes[static_cast<size_t>(Offset) + i] = static_cast<uint8>(Value >> (8u * i));
	}
}

uint32 PayloadOffsetOf (const std::vector<uint8>& Header)
{
	return static_cast<uint32>(ReadCookedLe(Header, 44u, 4u));
}

graphics::SMeshSection MakeSection (
	uint32 IndexOffset,
	uint32 IndexCount,
	uint32 VertexOffset,
	uint32 VertexCount,
	uint32 Material,
	float Seed)
{
	graphics::SMeshSection section;
	section.IndexOffset = IndexOffset;
	section.IndexCount = IndexCount;
	section.VertexOffset = VertexOffset;
	section.VertexCount = VertexCount;
	section.MaterialIndex = Material;
	section.Area = Seed;
	section.Centroid = { Seed + 0.25f, -Seed, 1.0e-30f };
	section.BoundsMin = { -Seed, -2.0f * Seed, -0.0f };
	section.BoundsMax = { Seed, 2.0f * Seed, 3.5f };
	return section;
}

// A mesh of 10 vertices and 12 indices in two sections, with an RT stream (or without).
SCookedMesh MakeMesh (bool bRtStream = true)
{
	SCookedMesh mesh;
	mesh.VertexCount = 10u;
	mesh.IndexCount = 12u;
	mesh.RtLayout = bRtStream ? ERtVertexLayout::Rt28 : ERtVertexLayout::None;
	mesh.Flags = bRtStream ? MeshFlagHasRtStream : 0u;
	mesh.BoundsMin[0] = -1.0f;
	mesh.BoundsMin[1] = -2.0f;
	mesh.BoundsMin[2] = -3.0f;
	mesh.BoundsMax[0] = 1.5f;
	mesh.BoundsMax[1] = 2.5f;
	mesh.BoundsMax[2] = 3.5f;
	mesh.Sections.push_back(MakeSection(0u, 6u, 0u, 6u, 1u, 2.5f));
	mesh.Sections.push_back(MakeSection(6u, 6u, 4u, 6u, 0u, 0.125f));
	return mesh;
}

std::vector<uint8> WriteMesh (const SCookedMesh& Mesh)
{
	std::vector<uint8> bytes;
	FString error;
	EXPECT_TRUE(WriteCookedMesh(Mesh, bytes, &error)) << error.CStr();
	return bytes;
}

bool SameBits (float A, float B)
{
	return std::bit_cast<uint32>(A) == std::bit_cast<uint32>(B);
}

bool SameSection (const graphics::SMeshSection& A, const graphics::SMeshSection& B)
{
	return A.IndexOffset == B.IndexOffset && A.IndexCount == B.IndexCount && A.VertexOffset == B.VertexOffset
		&& A.VertexCount == B.VertexCount && A.MaterialIndex == B.MaterialIndex && A.Reserved == B.Reserved
		&& SameBits(A.Area, B.Area) && SameBits(A.Centroid.x, B.Centroid.x) && SameBits(A.Centroid.y, B.Centroid.y)
		&& SameBits(A.Centroid.z, B.Centroid.z) && SameBits(A.BoundsMin.x, B.BoundsMin.x)
		&& SameBits(A.BoundsMin.y, B.BoundsMin.y) && SameBits(A.BoundsMin.z, B.BoundsMin.z)
		&& SameBits(A.BoundsMax.x, B.BoundsMax.x) && SameBits(A.BoundsMax.y, B.BoundsMax.y)
		&& SameBits(A.BoundsMax.z, B.BoundsMax.z);
}

SCookedModel MakeModel ()
{
	SCookedModel model;
	model.Imports.push_back(SCookedImport { SGuid {}, MakeSubId("mesh:#flat") });
	model.Imports.push_back(SCookedImport { SGuid {}, MakeSubId("material:#0") });
	SGuid remapped;
	remapped.Bytes[0] = 0x5Au;
	remapped.Bytes[15] = 0xA5u;
	model.Imports.push_back(SCookedImport { remapped, 0u });
	model.Imports.push_back(SCookedImport { SGuid {}, MakeSubId("material:#default") });
	model.MeshImport = 0u;
	model.MaterialImports = { 1u, 2u, 3u };
	return model;
}
}


TEST(MeshTypesTest, ACookedMeshRoundTripsThroughItsHeaderWithEveryFieldAtItsOffset)
{
	const SCookedMesh mesh = MakeMesh();
	const std::vector<uint8> bytes = WriteMesh(mesh);

	SCookedContainerView container;
	FString error;
	ASSERT_TRUE(ReadCookedContainer(bytes, container, error)) << error.CStr();
	EXPECT_EQ(container.TypeId, GetMeshTypeId());
	EXPECT_EQ(container.TypeId, GetCookedTypeId("frt.Mesh"));
	EXPECT_EQ(container.TypeVersion, MeshTypeVersion);
	EXPECT_EQ(container.ImportCount, 0u);
	ASSERT_EQ(container.BulkCount, 3u);
	EXPECT_EQ(
		container.GetBulk(0u), (SCookedBulkEntry { 1u, CookedBulkKindBulk, CookedDestinationCpu, 0u, 10u * 72u }));
	EXPECT_EQ(container.GetBulk(1u), (SCookedBulkEntry { 2u, CookedBulkKindBulk, CookedDestinationCpu, 0u, 12u * 4u }));
	EXPECT_EQ(
		container.GetBulk(2u),
		(SCookedBulkEntry { 3u, CookedBulkKindBulk, CookedDestinationGpuBuffer, 0u, 10u * 28u }));
	ASSERT_EQ(container.Payload.size(), CookedMeshPayloadBytes + 2u * CookedMeshSectionBytes);

	// The layout's offsets, byte for byte.
	const std::span<const uint8> payload = container.Payload;
	EXPECT_EQ(ReadCookedLe(payload, 0u, 4u), 10u);
	EXPECT_EQ(ReadCookedLe(payload, 4u, 4u), 12u);
	EXPECT_EQ(ReadCookedLe(payload, 8u, 4u), 2u);
	EXPECT_EQ(ReadCookedLe(payload, 12u, 2u), 1u) << "Vertex72";
	EXPECT_EQ(ReadCookedLe(payload, 14u, 2u), 1u) << "Rt28";
	EXPECT_EQ(ReadCookedLe(payload, 16u, 4u), MeshFlagHasRtStream);
	EXPECT_EQ(ReadCookedLe(payload, 20u, 4u), std::bit_cast<uint32>(-1.0f));
	EXPECT_EQ(ReadCookedLe(payload, 40u, 4u), std::bit_cast<uint32>(3.5f));
	const uint64 second = CookedMeshPayloadBytes + CookedMeshSectionBytes;
	EXPECT_EQ(ReadCookedLe(payload, second + 0u, 4u), 6u) << "IndexOffset";
	EXPECT_EQ(ReadCookedLe(payload, second + 8u, 4u), 4u) << "VertexOffset";
	EXPECT_EQ(ReadCookedLe(payload, second + 16u, 4u), 0u) << "MaterialIndex";
	EXPECT_EQ(ReadCookedLe(payload, second + 24u, 4u), std::bit_cast<uint32>(0.125f)) << "Area";
	EXPECT_EQ(ReadCookedLe(payload, second + 28u, 4u), std::bit_cast<uint32>(0.375f)) << "Centroid.x";
	EXPECT_EQ(ReadCookedLe(payload, second + 48u, 4u), std::bit_cast<uint32>(-0.0f)) << "BoundsMin.z: its bits";
	EXPECT_EQ(ReadCookedLe(payload, second + 60u, 4u), std::bit_cast<uint32>(3.5f)) << "BoundsMax.z";

	SCookedMeshView view;
	ASSERT_TRUE(ReadCookedMesh(bytes, view, error)) << error.CStr();
	EXPECT_EQ(view.VertexCount, 10u);
	EXPECT_EQ(view.IndexCount, 12u);
	EXPECT_EQ(view.SectionCount, 2u);
	EXPECT_EQ(view.VertexLayout, EVertexLayout::Vertex72);
	EXPECT_EQ(view.RtLayout, ERtVertexLayout::Rt28);
	EXPECT_TRUE(view.HasRtStream());
	EXPECT_EQ(view.GetBulkCount(), 3u);
	for (uint32 i = 0u; i < 3u; ++i)
	{
		EXPECT_TRUE(SameBits(view.BoundsMin[i], mesh.BoundsMin[i])) << i;
		EXPECT_TRUE(SameBits(view.BoundsMax[i], mesh.BoundsMax[i])) << i;
	}
	std::vector<graphics::SMeshSection> sections(view.SectionCount);
	view.CopySections(sections);
	for (uint32 i = 0u; i < 2u; ++i)
	{
		EXPECT_TRUE(SameSection(sections[i], mesh.Sections[i])) << "section " << i;
		EXPECT_TRUE(SameSection(view.GetSection(i), mesh.Sections[i])) << "section " << i;
	}
	EXPECT_TRUE(SameSection(view.GetSection(2u), graphics::SMeshSection {})) << "a section past the table";

	// Without the RT stream: two bulk chunks, RtLayout None, no flag.
	const std::vector<uint8> cpuOnly = WriteMesh(MakeMesh(false));
	ASSERT_TRUE(ReadCookedMesh(cpuOnly, view, error)) << error.CStr();
	EXPECT_FALSE(view.HasRtStream());
	EXPECT_EQ(view.RtLayout, ERtVertexLayout::None);
	EXPECT_EQ(view.GetBulkCount(), 2u);
	ASSERT_TRUE(ReadCookedContainer(cpuOnly, container, error)) << error.CStr();
	EXPECT_EQ(container.BulkCount, 2u);

	// An empty mesh: no vertex, no index, no section, empty streams.
	SCookedMesh empty;
	const std::vector<uint8> emptyBytes = WriteMesh(empty);
	ASSERT_TRUE(ReadCookedMesh(emptyBytes, view, error)) << error.CStr();
	EXPECT_EQ(view.VertexCount, 0u);
	EXPECT_EQ(view.SectionCount, 0u);
	ASSERT_TRUE(ReadCookedContainer(emptyBytes, container, error)) << error.CStr();
	EXPECT_EQ(container.GetBulk(0u).RawSize, 0u);
}

TEST(MeshTypesTest, AMeshReaderRefusesEachMalformedFieldOnceNamingIt)
{
	const std::vector<uint8> good = WriteMesh(MakeMesh());
	const uint32 payload = PayloadOffsetOf(good);
	const uint64 section0 = payload + CookedMeshPayloadBytes;
	const uint64 section1 = section0 + CookedMeshSectionBytes;
	const uint32 bulk = CookedLayoutHeaderBytes;   // no import: the bulk table follows the header
	struct SCase
	{
		const char* Name;
		uint64 Offset;
		uint64 Value;
		uint32 Size;
		const char* Expected;
	};
	const SCase cases[] = {
		{ "type id", 16u, 1u, 8u, "another type" },
		{ "type version", 6u, 2u, 2u, "layout version 2" },
		{ "schema hash", 24u, 7u, 8u, "imports, a schema or a layout" },
		{ "layout hash", 32u, 7u, 8u, "imports, a schema or a layout" },
		{ "vertex count", payload + 0u, 11u, 4u, "bulk entry 0" },
		{ "index count", payload + 4u, 15u, 4u, "bulk entry 1" },
		{ "section count", payload + 8u, 3u, 4u, "not the" },
		{ "vertex layout", payload + 12u, 2u, 2u, "vertex layout 2" },
		{ "RT layout", payload + 14u, 2u, 2u, "RT vertex layout 2" },
		{ "a reserved flag", payload + 16u, 3u, 4u, "flags 0x3" },
		{ "the RT flag without the stream", payload + 14u, 0u, 2u, "RT stream flag is set" },
		{ "a section's indices past the stream", section1 + 0u, 7u, 4u, "section 1's indices" },
		{ "a section's index count", section0 + 4u, 5u, 4u, "no whole number of triangles" },
		{ "a section's vertices past the stream", section1 + 12u, 7u, 4u, "section 1's vertices" },
		{ "a section's reserved field", section0 + 20u, 1u, 4u, "section 0's reserved field" },
		{ "a bulk entry's kind", bulk + 2u, CookedBulkKindRaw, 1u, "bulk entry 0" },
		{ "a bulk entry's destination", bulk + 32u + 3u, CookedDestinationCpu, 1u, "bulk entry 2" },
		{ "a bulk entry's flags", bulk + 16u + 4u, 1u, 4u, "bulk entry 1" },
		{ "a bulk entry's size", bulk + 8u, 5u, 8u, "bulk entry 0" },
	};
	for (const SCase& malformed : cases)
	{
		SCOPED_TRACE(malformed.Name);
		std::vector<uint8> bytes = good;
		Poke(bytes, malformed.Offset, malformed.Value, malformed.Size);
		SCookedMeshView view;
		FString error;
		EXPECT_FALSE(ReadCookedMesh(bytes, view, error));
		EXPECT_TRUE(error.Contains(malformed.Expected)) << error.CStr();
		EXPECT_EQ(view.SectionCount, 0u) << "nothing half read";
		EXPECT_TRUE(view.SectionBytes.empty());
	}
	// One stream fewer than the payload names: a container with two bulk entries over a payload with the RT flag.
	{
		SCookedContainerView container;
		FString error;
		ASSERT_TRUE(ReadCookedContainer(good, container, error));
		const SCookedBulkEntry entries[] = { container.GetBulk(0u), container.GetBulk(1u) };
		SCookedContainerDesc desc;
		desc.TypeVersion = MeshTypeVersion;
		desc.TypeId = GetMeshTypeId();
		desc.Bulk = entries;
		desc.Payload = container.Payload;
		std::vector<uint8> bytes;
		WriteCookedContainer(desc, bytes);
		SCookedMeshView view;
		EXPECT_FALSE(ReadCookedMesh(bytes, view, error));
		EXPECT_TRUE(error.Contains("names 2 bulk chunks, the mesh has 3 streams")) << error.CStr();
	}
	// No container at all.
	{
		SCookedMeshView view;
		FString error;
		const std::vector<uint8> tooShort(20u, 0u);
		EXPECT_FALSE(ReadCookedMesh(tooShort, view, error));
		EXPECT_FALSE(error.IsEmpty());
	}
}

TEST(MeshTypesTest, TheMeshWriterRefusesWhatTheReaderWouldAndWritesNothing)
{
	const auto refused = [] (const SCookedMesh& Mesh, const char* Expected)
	{
		std::vector<uint8> bytes { 1u, 2u, 3u };
		FString error;
		EXPECT_FALSE(WriteCookedMesh(Mesh, bytes, &error)) << Expected;
		EXPECT_TRUE(error.Contains(Expected)) << error.CStr();
		EXPECT_EQ(bytes.size(), 3u) << "nothing appended";
	};
	SCookedMesh mesh = MakeMesh();
	mesh.Sections[1].IndexCount = 9u;
	refused(mesh, "section 1's indices");
	mesh = MakeMesh();
	mesh.Sections[0].VertexCount = 11u;
	refused(mesh, "section 0's vertices");
	mesh = MakeMesh();
	mesh.Flags = 0u;
	refused(mesh, "RT stream flag is clear");
	mesh = MakeMesh();
	mesh.Flags |= MeshFlagCpuRtResident;
	refused(mesh, "flags 0x3");
	mesh = MakeMesh();
	mesh.Sections[0].Reserved = 9u;
	refused(mesh, "reserved field");
}

TEST(MeshTypesTest, ACookedModelRoundTripsAndItsReaderAndWriterRefuseEachMalformedField)
{
	const SCookedModel model = MakeModel();
	std::vector<uint8> good;
	FString error;
	ASSERT_TRUE(WriteCookedModel(model, good, &error)) << error.CStr();

	SCookedContainerView container;
	ASSERT_TRUE(ReadCookedContainer(good, container, error)) << error.CStr();
	EXPECT_EQ(container.TypeId, GetCookedTypeId("frt.Model"));
	EXPECT_EQ(container.TypeVersion, ModelTypeVersion);
	EXPECT_EQ(container.BulkCount, 0u);
	EXPECT_EQ(container.ImportCount, 4u);
	ASSERT_EQ(container.Payload.size(), CookedModelPayloadBytes + 3u * 4u);
	EXPECT_EQ(ReadCookedLe(container.Payload, 0u, 4u), 0u) << "MeshImport";
	EXPECT_EQ(ReadCookedLe(container.Payload, 4u, 4u), 3u) << "MaterialCount";
	EXPECT_EQ(ReadCookedLe(container.Payload, 12u, 4u), 2u) << "MaterialImports[1]";
	EXPECT_EQ(ReadCookedLe(container.Payload, 20u, 4u), 0u) << "NodeCount";

	SCookedModel read;
	ASSERT_TRUE(ReadCookedModel(good, read, error)) << error.CStr();
	EXPECT_EQ(read.Imports, model.Imports);
	EXPECT_EQ(read.MeshImport, 0u);
	EXPECT_EQ(read.MaterialImports, model.MaterialImports);
	EXPECT_EQ(read.NodeCount, 0u);

	const uint32 payload = PayloadOffsetOf(good);
	struct SCase
	{
		const char* Name;
		uint64 Offset;
		uint64 Value;
		uint32 Size;
		const char* Expected;
	};
	const SCase cases[] = {
		{ "type id", 16u, 1u, 8u, "another type" },
		{ "type version", 6u, 3u, 2u, "layout version 3" },
		{ "schema hash", 24u, 1u, 8u, "bulk chunks, a schema or a layout" },
		{ "the mesh's import", payload + 0u, 4u, 4u, "the mesh's import 4" },
		{ "the material count", payload + 4u, 2u, 4u, "not the" },
		{ "a material's import", payload + 8u + 4u, 9u, 4u, "material 1's import 9" },
		{ "the node count", payload + 20u, 1u, 4u, "node table" },
	};
	for (const SCase& malformed : cases)
	{
		SCOPED_TRACE(malformed.Name);
		std::vector<uint8> bytes = good;
		Poke(bytes, malformed.Offset, malformed.Value, malformed.Size);
		SCookedModel out;
		FString caseError;
		EXPECT_FALSE(ReadCookedModel(bytes, out, caseError));
		EXPECT_TRUE(caseError.Contains(malformed.Expected)) << caseError.CStr();
		EXPECT_TRUE(out.Imports.empty() && out.MaterialImports.empty()) << "nothing half read";
	}
	// A mesh's Header is no model.
	SCookedModel out;
	EXPECT_FALSE(ReadCookedModel(WriteMesh(MakeMesh()), out, error));
	EXPECT_TRUE(error.Contains("another type")) << error.CStr();

	// The writer refuses an import outside the table and a node table, and writes nothing.
	SCookedModel bad = MakeModel();
	bad.MaterialImports[2] = 4u;
	std::vector<uint8> bytes;
	EXPECT_FALSE(WriteCookedModel(bad, bytes, &error));
	EXPECT_TRUE(error.Contains("material 2's import 4")) << error.CStr();
	bad = MakeModel();
	bad.MeshImport = 7u;
	EXPECT_FALSE(WriteCookedModel(bad, bytes, &error));
	bad = MakeModel();
	bad.NodeCount = 2u;
	EXPECT_FALSE(WriteCookedModel(bad, bytes, &error));
	EXPECT_TRUE(error.Contains("node table")) << error.CStr();
	EXPECT_TRUE(bytes.empty());
}

TEST(MeshTypesTest, TheImportsCounterCountsEachNotedImportOnce)
{
	const uint64 before = GetModelImportsCount();
	NoteModelImport();
	NoteModelImport();
	EXPECT_EQ(GetModelImportsCount(), before + 2u);
}
