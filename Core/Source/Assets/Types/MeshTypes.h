#pragma once

#include <DirectXMath.h>

#include <cstddef>
#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Types/CookedContainer.h"
#include "Assets/Types/CookedLayout.h"
#include "Containers/String.h"


/**
 * What a cooked mesh and a cooked model are (AssetManager-Design §6.2, §11.3; M9a decisions 3, 18, 20, 21; piece S0b,
 * complete): the layout constants, the section record graphics::SMeshSection, the Header codecs of frt.Mesh and frt.Model,
 * and the process's count of Assimp imports. The runtime's cooked formats, compiled into Release: the mesh and model asset
 * types read through them, the Mesh and Model builders write through them, `dump asset` and the cook read through them -
 * one definition, so the writer and every reader agree (§16.1 item 6). Nothing here includes cgltf or Assimp (the pipeline's
 * label and intermediate files are Assets/Pipeline/Importers/GltfLabels.h and Assets/Pipeline/Builders/ModelIntermediate.h),
 * so an edit of a runtime reader moves only the Mesh and Model rows of Assets/BuilderVersions.inl (decision 48) and the
 * runtime links no importer code. A builder source of those rows: pure functions of their arguments, any thread, but for
 * the imports counter (a diagnostic no build reads).
 *
 * The mesh Header (decision 20): a cooked container (Assets/Types/CookedLayout.h; ContainerVersion 1, TypeVersion
 * MeshTypeVersion, TypeId XXH3("frt.Mesh"), no import, no schema or layout hash) with one bulk entry per stream, in this
 * order - chunk 1 `Vertices` (Destination Cpu, VertexCount x 72 bytes: graphics::SVertex records), chunk 2 `Indices` (Cpu,
 * IndexCount x 4: uint32, section-local), chunk 3 `RtVertices` (GpuBuffer, VertexCount x 28: the RT records, decision 20;
 * absent when the mesh has none, a target without an RHI) - each of Kind Bulk, no flag, and this payload, little endian,
 * fixed width, every float as its raw bits:
 *
 *   offset  0  u32 VertexCount      4  u32 IndexCount      8  u32 SectionCount
 *          12  u16 VertexLayout (EVertexLayout::Vertex72)  14  u16 RtLayout (ERtVertexLayout: Rt28, or None without the stream)
 *          16  u32 Flags (MeshFlagHasRtStream; every other bit zero)
 *          20  f32 BoundsMin[3]    32  f32 BoundsMax[3]
 *          44  the section table: SectionCount records of 64 bytes - graphics::SMeshSection's image, field by field:
 *                0 u32 IndexOffset   4 u32 IndexCount   8 u32 VertexOffset   12 u32 VertexCount   16 u32 MaterialIndex
 *               20 u32 Reserved 0   24 f32 Area   28 f32 Centroid[3]   40 f32 BoundsMin[3]   52 f32 BoundsMax[3]
 *
 * Decision 20 calls one such record SCookedMeshSection: the name of this byte layout, not of a C++ type. The section record at
 * run time and in the builders is graphics::SMeshSection (one type, decision 3), and the cooked bytes are read and written
 * field by field (SCookedMeshView::GetSection and CopySections, WriteCookedMesh), never as a struct.
 *
 * A reader accepts a Header only when its bulk table is exactly that (sizes from the counts) and every section's index and
 * vertex ranges lie inside the streams, its index count a multiple of 3: a changed layout rule is a new MeshTypeVersion.
 * Layout ids are FRT's (§16.5: never a DXGI value). An empty mesh (no triangle: no vertex, no index, no section) has empty
 * streams.
 *
 * The model Header (decision 21): a container (TypeVersion ModelTypeVersion, TypeId XXH3("frt.Model"), no bulk, no schema
 * or layout hash) whose import table holds the model's mesh and materials as authored - the Model builder writes import 0,
 * the mesh `{zero GUID, SubId("mesh:#flat")}` (zero GUID: this asset, §4.5), then one per Assimp material, `{zero GUID,
 * SubId(label)}` or the `SubAssets.Remap` target's id (decision 16) - and this payload:
 *
 *   offset  0  u32 MeshImport      4  u32 MaterialCount      8  u32 MaterialImports[MaterialCount]
 *          8 + 4 x MaterialCount   u32 NodeCount 0 (a node table arrives with `Hierarchy: Preserve`, after M9a)
 */
namespace frt::graphics
{
/**
 * One section of a mesh (decision 3): a range of its indices (section-local: an index counts from VertexOffset) drawn with
 * one material, and what ComputeMeshDerived (Assets/Types/MeshDerived.h) gives it - its surface area accumulated in double,
 * its area-weighted centroid and its bounds (the model's bounds when it has no triangle). MaterialIndex is Assimp's index
 * into the model's Materials (the appended default last, decision 10); every reader bounds-checks it. 64 bytes, a POD; the
 * frt.Mesh payload's Sections and the cooked mesh hold these (module ABI from v10, R9b's pins).
 */
struct SMeshSection
{
	uint32 IndexOffset = 0u;
	uint32 IndexCount = 0u;
	uint32 VertexOffset = 0u;
	uint32 VertexCount = 0u;
	uint32 MaterialIndex = 0u;
	uint32 Reserved = 0u;
	float Area = 0.0f;
	DirectX::XMFLOAT3 Centroid = { 0.0f, 0.0f, 0.0f };
	DirectX::XMFLOAT3 BoundsMin = { 0.0f, 0.0f, 0.0f };
	DirectX::XMFLOAT3 BoundsMax = { 0.0f, 0.0f, 0.0f };
};


static_assert(sizeof(SMeshSection) == 64u && alignof(SMeshSection) == 4u);
static_assert(
	offsetof(SMeshSection, MaterialIndex) == 16u && offsetof(SMeshSection, Area) == 24u
	&& offsetof(SMeshSection, Centroid) == 28u && offsetof(SMeshSection, BoundsMin) == 40u
	&& offsetof(SMeshSection, BoundsMax) == 52u);
}


namespace frt::assets
{
// The payload layout versions (SCookedHeader::TypeVersion) of frt.Mesh and frt.Model, and their names.
inline constexpr uint16 MeshTypeVersion = 1u;
inline constexpr uint16 ModelTypeVersion = 1u;
inline constexpr FStringLiteral MeshTypeName = "frt.Mesh";
inline constexpr FStringLiteral ModelTypeName = "frt.Model";

// A cooked mesh's vertex layout. The values are stored in cooked headers: pinned.
enum class EVertexLayout : uint16
{
	Vertex72 = 1,   // graphics::SVertex: position, uv, normal, tangent, bitangent (floats), colour (4 floats); 72 bytes
};

// A cooked mesh's RT vertex layout: the records the ray-tracing shaders read (Shaders/Shared/SceneData.h's RtVertexStride).
enum class ERtVertexLayout : uint16
{
	None = 0,   // no RT stream (a target without an RHI)
	Rt28 = 1,   // position (3 floats), the octahedral snorm2x16 normal and tangent (the handedness in bit 0), uv (2 floats)
};

static_assert(
	static_cast<uint16>(EVertexLayout::Vertex72) == 1u && static_cast<uint16>(ERtVertexLayout::None) == 0u
		&& static_cast<uint16>(ERtVertexLayout::Rt28) == 1u,
	"cooked mesh headers store these values");

// The bytes of one record of each layout (Vertex72, Rt28).
inline constexpr uint32 SVertexBytes = 72u;
inline constexpr uint32 SRtVertexBytes = 28u;

// The mesh payload's Flags (and graphics::SMesh::Flags at run time, decision 3).
inline constexpr uint32 MeshFlagHasRtStream = 1u << 0u;     // the cooked mesh has an RT stream, which goes to the GPU
inline constexpr uint32 MeshFlagCpuRtResident = 1u << 1u;   // reserved: 0 until M12 (never set in a cooked header)

inline constexpr uint32 CookedMeshPayloadBytes = 44u;    // SCookedMesh before its section table
inline constexpr uint32 CookedMeshSectionBytes = 64u;    // one section record of the table
inline constexpr uint32 CookedModelPayloadBytes = 12u;   // SCookedModel's payload without its MaterialImports

// The builder's value names of a cooked mesh's bulk chunks, in chunk order (1, 2, 3).
inline constexpr FStringLiteral MeshVerticesValue = "Vertices";
inline constexpr FStringLiteral MeshIndicesValue = "Indices";
inline constexpr FStringLiteral MeshRtVerticesValue = "RtVertices";


// A cooked mesh: what WriteCookedMesh writes (see the layout above). Bounds are the model's (over every vertex).
struct SCookedMesh
{
	uint32 VertexCount = 0u;
	uint32 IndexCount = 0u;
	EVertexLayout VertexLayout = EVertexLayout::Vertex72;
	ERtVertexLayout RtLayout = ERtVertexLayout::None;   // Rt28 exactly when Flags has MeshFlagHasRtStream
	uint32 Flags = 0u;
	float BoundsMin[3] = {};
	float BoundsMax[3] = {};
	std::vector<graphics::SMeshSection> Sections;
};


/**
 * A cooked mesh as ReadCookedMesh read it: its fields, and a view of its section table in the Header chunk's bytes (valid
 * while they are). GetSection and CopySections read the records field by field (no struct copy of cooked bytes).
 */
struct SCookedMeshView
{
	uint32 VertexCount = 0u;
	uint32 IndexCount = 0u;
	uint32 SectionCount = 0u;
	EVertexLayout VertexLayout = EVertexLayout::Vertex72;
	ERtVertexLayout RtLayout = ERtVertexLayout::None;
	uint32 Flags = 0u;
	float BoundsMin[3] = {};
	float BoundsMax[3] = {};
	std::span<const uint8> SectionBytes;   // SectionCount x CookedMeshSectionBytes

	[[nodiscard]] bool HasRtStream () const noexcept { return (Flags & MeshFlagHasRtStream) != 0u; }
	// The bulk chunks the Header names: 3 with an RT stream, else 2.
	[[nodiscard]] uint32 GetBulkCount () const noexcept { return HasRtStream() ? 3u : 2u; }
	// Section Index (a default section outside the table).
	[[nodiscard]] FRT_CORE_API graphics::SMeshSection GetSection (uint32 Index) const noexcept;
	// Every section into Out, which holds SectionCount entries (asserted).
	FRT_CORE_API void CopySections (std::span<graphics::SMeshSection> Out) const noexcept;
};


// XXH3_64 of "frt.Mesh" and of "frt.Model": SCookedHeader::TypeId.
[[nodiscard]] FRT_CORE_API uint64 GetMeshTypeId () noexcept;
[[nodiscard]] FRT_CORE_API uint64 GetModelTypeId () noexcept;

/**
 * Appends Mesh's whole Header chunk through WriteCookedContainer: the container (its bulk table from the counts) and the
 * payload. False with OutError, appending nothing, for a mesh no reader would accept (a layout, flag or section rule above).
 */
[[nodiscard]] FRT_CORE_API bool WriteCookedMesh (
	const SCookedMesh& Mesh,
	std::vector<uint8>& Out,
	FString* OutError = nullptr);

/**
 * Reads a cooked mesh from its Header chunk as ReadCookedContainer viewed it: the container's fields (TypeId, TypeVersion,
 * no import, no hash), the payload (layouts, flags, its exact size for its section count), the bulk table (exactly the
 * streams the payload says, each of its size, kind and destination) and every section (its ranges inside the streams, its
 * index count a multiple of 3, Reserved 0). False with Error naming the first field that is not; Out is then empty.
 */
[[nodiscard]] FRT_CORE_API bool ReadCookedMeshPayload (
	const SCookedContainerView& Container,
	SCookedMeshView& Out,
	FString& Error);
// ReadCookedContainer over Payload (a mesh's whole Header chunk), then ReadCookedMeshPayload.
[[nodiscard]] FRT_CORE_API bool ReadCookedMesh (std::span<const uint8> Payload, SCookedMeshView& Out, FString& Error);


// A cooked model: its import table and the payload that indexes it (see the layout above).
struct SCookedModel
{
	std::vector<SCookedImport> Imports;    // as authored; a zero GUID names this asset
	uint32 MeshImport = 0u;                // the mesh's import (0 as the Model builder writes it)
	std::vector<uint32> MaterialImports;   // per Assimp material, in index order: its import
	uint32 NodeCount = 0u;                 // 0: no node table until `Hierarchy: Preserve`
};


/**
 * Appends Model's whole Header chunk through WriteCookedContainer. False with OutError, appending nothing, for a model no
 * reader would accept: an import index outside Imports, or a node count other than 0.
 */
[[nodiscard]] FRT_CORE_API bool WriteCookedModel (
	const SCookedModel& Model,
	std::vector<uint8>& Out,
	FString* OutError = nullptr);

/**
 * Reads a cooked model from its whole Header chunk: the container (TypeId, TypeVersion, no bulk entry, no hash), the
 * payload's exact size for its material count, every import index inside the import table, NodeCount 0. False with Error
 * naming the first field that is not; Out is then empty.
 */
[[nodiscard]] FRT_CORE_API bool ReadCookedModel (std::span<const uint8> Payload, SCookedModel& Out, FString& Error);

/**
 * The process's count of Assimp imports (decision 18): every ReadFile goes through the one import function
 * (ImportGltfScene, Assets/Pipeline/Importers/GltfTranslate.h), which calls NoteModelImport once per import. The host lines
 * (`imports <n>`) and the tests read it; no build reads it. Here, beside the cooked formats, so that the host lines and
 * Release link no importer or builder translation unit. Any thread (relaxed).
 */
[[nodiscard]] FRT_CORE_API uint64 GetModelImportsCount () noexcept;
FRT_CORE_API void NoteModelImport () noexcept;
}
