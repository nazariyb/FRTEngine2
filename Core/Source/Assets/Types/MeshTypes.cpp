#include "Assets/Types/MeshTypes.h"

#include <atomic>
#include <bit>

#include "Asserts.h"
#include "Graphics/Render/GraphicsCoreTypes.h"
#include "Shared/SceneData.h"


// The cooked mesh and model formats and the imports counter (MeshTypes.h; AssetManager-Design §11.3; M9a decisions 3, 18,
// 20, 21; piece S0b). A builder source of the Mesh and Model rows (Assets/BuilderVersions.inl): pure functions of their
// arguments, but for ModelImports, the imports counter, which no build reads.
namespace frt::assets
{
// The records the layouts name are the engine's: graphics::SVertex and the shaders' RT stride.
static_assert(sizeof(graphics::SVertex) == SVertexBytes, "EVertexLayout::Vertex72 is graphics::SVertex");
static_assert(gpu::RtVertexStride == SRtVertexBytes, "ERtVertexLayout::Rt28 is the shaders' RT vertex record");
static_assert(CookedMeshSectionBytes == sizeof(graphics::SMeshSection));


namespace
{
std::atomic<uint64> ModelImports { 0u };

bool Fail (FString& Error, FString Message)
{
	Error = std::move(Message);
	return false;
}

void AppendFloat (std::vector<uint8>& Out, float Value)
{
	AppendCookedLe(Out, std::bit_cast<uint32>(Value), 4u);
}

[[nodiscard]] float ReadFloat (std::span<const uint8> Data, uint64 Offset) noexcept
{
	return std::bit_cast<float>(static_cast<uint32>(ReadCookedLe(Data, Offset, 4u)));
}

// Whether [Offset, Offset + Count) lies inside [0, Size), without overflow.
[[nodiscard]] constexpr bool IsRangeInside (uint64 Offset, uint64 Count, uint64 Size) noexcept
{
	return Offset <= Size && Count <= Size - Offset;
}

/**
 * The rules a cooked mesh's fields keep, whoever checks them (the writer before it writes, the reader after it read): the
 * layouts, the flags, and each section inside the streams. Empty when they hold, else what breaks one.
 */
FString CheckMeshFields (
	EVertexLayout VertexLayout,
	ERtVertexLayout RtLayout,
	uint32 Flags,
	uint32 VertexCount,
	uint32 IndexCount,
	std::span<const graphics::SMeshSection> Sections)
{
	if (VertexLayout != EVertexLayout::Vertex72)
	{
		return FString::Format("vertex layout {} is not one this build reads", static_cast<uint32>(VertexLayout));
	}
	if (RtLayout != ERtVertexLayout::None && RtLayout != ERtVertexLayout::Rt28)
	{
		return FString::Format("RT vertex layout {} is not one this build reads", static_cast<uint32>(RtLayout));
	}
	if ((Flags & ~MeshFlagHasRtStream) != 0u)
	{
		return FString::Format("flags {:#x} hold a bit no cooked mesh sets", Flags);
	}
	if (((Flags & MeshFlagHasRtStream) != 0u) != (RtLayout == ERtVertexLayout::Rt28))
	{
		return FString::Format(
			"the RT stream flag is {} while the RT vertex layout is {}",
			(Flags & MeshFlagHasRtStream) != 0u ? "set" : "clear", static_cast<uint32>(RtLayout));
	}
	for (size_t i = 0u; i < Sections.size(); ++i)
	{
		const graphics::SMeshSection& section = Sections[i];
		if (!IsRangeInside(section.IndexOffset, section.IndexCount, IndexCount))
		{
			return FString::Format(
				"section {}'s indices [{}, +{}) lie outside the mesh's {}", i, section.IndexOffset, section.IndexCount,
				IndexCount);
		}
		if (section.IndexCount % 3u != 0u)
		{
			return FString::Format(
				"section {}'s index count {} is no whole number of triangles", i, section.IndexCount);
		}
		if (!IsRangeInside(section.VertexOffset, section.VertexCount, VertexCount))
		{
			return FString::Format(
				"section {}'s vertices [{}, +{}) lie outside the mesh's {}", i, section.VertexOffset,
				section.VertexCount, VertexCount);
		}
		if (section.Reserved != 0u)
		{
			return FString::Format("section {}'s reserved field is not zero", i);
		}
	}
	return FString();
}

// The bulk table a mesh of these counts has (see the layout in MeshTypes.h).
std::vector<SCookedBulkEntry> PlanMeshBulk (uint32 VertexCount, uint32 IndexCount, bool bRtStream)
{
	std::vector<SCookedBulkEntry> bulk;
	bulk.push_back(
		{ 1u, CookedBulkKindBulk, CookedDestinationCpu, 0u, static_cast<uint64>(VertexCount) * SVertexBytes });
	bulk.push_back({ 2u, CookedBulkKindBulk, CookedDestinationCpu, 0u, static_cast<uint64>(IndexCount) * 4u });
	if (bRtStream)
	{
		bulk.push_back({
			3u, CookedBulkKindBulk, CookedDestinationGpuBuffer, 0u, static_cast<uint64>(VertexCount) * SRtVertexBytes
		});
	}
	return bulk;
}

graphics::SMeshSection ReadSection (std::span<const uint8> Bytes, uint64 At) noexcept
{
	graphics::SMeshSection section;
	section.IndexOffset = static_cast<uint32>(ReadCookedLe(Bytes, At, 4u));
	section.IndexCount = static_cast<uint32>(ReadCookedLe(Bytes, At + 4u, 4u));
	section.VertexOffset = static_cast<uint32>(ReadCookedLe(Bytes, At + 8u, 4u));
	section.VertexCount = static_cast<uint32>(ReadCookedLe(Bytes, At + 12u, 4u));
	section.MaterialIndex = static_cast<uint32>(ReadCookedLe(Bytes, At + 16u, 4u));
	section.Reserved = static_cast<uint32>(ReadCookedLe(Bytes, At + 20u, 4u));
	section.Area = ReadFloat(Bytes, At + 24u);
	section.Centroid = { ReadFloat(Bytes, At + 28u), ReadFloat(Bytes, At + 32u), ReadFloat(Bytes, At + 36u) };
	section.BoundsMin = { ReadFloat(Bytes, At + 40u), ReadFloat(Bytes, At + 44u), ReadFloat(Bytes, At + 48u) };
	section.BoundsMax = { ReadFloat(Bytes, At + 52u), ReadFloat(Bytes, At + 56u), ReadFloat(Bytes, At + 60u) };
	return section;
}

void AppendSection (std::vector<uint8>& Out, const graphics::SMeshSection& Section)
{
	AppendCookedLe(Out, Section.IndexOffset, 4u);
	AppendCookedLe(Out, Section.IndexCount, 4u);
	AppendCookedLe(Out, Section.VertexOffset, 4u);
	AppendCookedLe(Out, Section.VertexCount, 4u);
	AppendCookedLe(Out, Section.MaterialIndex, 4u);
	AppendCookedLe(Out, Section.Reserved, 4u);
	AppendFloat(Out, Section.Area);
	for (const DirectX::XMFLOAT3* vector : { &Section.Centroid, &Section.BoundsMin, &Section.BoundsMax })
	{
		AppendFloat(Out, vector->x);
		AppendFloat(Out, vector->y);
		AppendFloat(Out, vector->z);
	}
}
}


graphics::SMeshSection SCookedMeshView::GetSection (uint32 Index) const noexcept
{
	if (Index >= SectionCount)
	{
		return graphics::SMeshSection {};
	}
	return ReadSection(SectionBytes, static_cast<uint64>(Index) * CookedMeshSectionBytes);
}

void SCookedMeshView::CopySections (std::span<graphics::SMeshSection> Out) const noexcept
{
	frt_assert(Out.size() == SectionCount);
	for (uint32 i = 0u; i < SectionCount && i < Out.size(); ++i)
	{
		Out[i] = ReadSection(SectionBytes, static_cast<uint64>(i) * CookedMeshSectionBytes);
	}
}

uint64 GetMeshTypeId () noexcept
{
	return GetCookedTypeId(FStringView(MeshTypeName));
}

uint64 GetModelTypeId () noexcept
{
	return GetCookedTypeId(FStringView(ModelTypeName));
}

bool WriteCookedMesh (const SCookedMesh& Mesh, std::vector<uint8>& Out, FString* OutError)
{
	const FString problem =
		CheckMeshFields(Mesh.VertexLayout, Mesh.RtLayout, Mesh.Flags, Mesh.VertexCount, Mesh.IndexCount, Mesh.Sections);
	if (!problem.IsEmpty() || Mesh.Sections.size() > 0xFFFFFFFFu)
	{
		if (OutError != nullptr)
		{
			*OutError = problem.IsEmpty() ? FString("too many sections") : problem;
		}
		return false;
	}
	std::vector<uint8> payload;
	payload.reserve(CookedMeshPayloadBytes + Mesh.Sections.size() * CookedMeshSectionBytes);
	AppendCookedLe(payload, Mesh.VertexCount, 4u);
	AppendCookedLe(payload, Mesh.IndexCount, 4u);
	AppendCookedLe(payload, Mesh.Sections.size(), 4u);
	AppendCookedLe(payload, static_cast<uint16>(Mesh.VertexLayout), 2u);
	AppendCookedLe(payload, static_cast<uint16>(Mesh.RtLayout), 2u);
	AppendCookedLe(payload, Mesh.Flags, 4u);
	for (const float value : Mesh.BoundsMin)
	{
		AppendFloat(payload, value);
	}
	for (const float value : Mesh.BoundsMax)
	{
		AppendFloat(payload, value);
	}
	for (const graphics::SMeshSection& section : Mesh.Sections)
	{
		AppendSection(payload, section);
	}
	const std::vector<SCookedBulkEntry> bulk =
		PlanMeshBulk(Mesh.VertexCount, Mesh.IndexCount, (Mesh.Flags & MeshFlagHasRtStream) != 0u);
	SCookedContainerDesc desc;
	desc.TypeVersion = MeshTypeVersion;
	desc.TypeId = GetMeshTypeId();
	desc.Bulk = bulk;
	desc.Payload = payload;
	WriteCookedContainer(desc, Out);
	return true;
}

bool ReadCookedMeshPayload (const SCookedContainerView& Container, SCookedMeshView& Out, FString& Error)
{
	Out = SCookedMeshView {};
	if (Container.TypeId != GetMeshTypeId())
	{
		return Fail(
			Error,
			FString::Format(
				"the payload is of another type than {} (type id {:016x})", MeshTypeName, Container.TypeId));
	}
	if (Container.TypeVersion != MeshTypeVersion)
	{
		return Fail(
			Error,
			FString::Format(
				"mesh payload layout version {}, this build reads {}", Container.TypeVersion, MeshTypeVersion));
	}
	if (Container.ImportCount != 0u || Container.SchemaHash != 0u || Container.LayoutHash != 0u)
	{
		return Fail(Error, FString("a mesh's header names imports, a schema or a layout"));
	}
	const std::span<const uint8> payload = Container.Payload;
	if (payload.size() < CookedMeshPayloadBytes)
	{
		return Fail(
			Error,
			FString::Format(
				"the mesh payload has {} bytes, fewer than its {}-byte header", payload.size(),
				CookedMeshPayloadBytes));
	}
	SCookedMeshView view;
	view.VertexCount = static_cast<uint32>(ReadCookedLe(payload, 0u, 4u));
	view.IndexCount = static_cast<uint32>(ReadCookedLe(payload, 4u, 4u));
	view.SectionCount = static_cast<uint32>(ReadCookedLe(payload, 8u, 4u));
	view.VertexLayout = static_cast<EVertexLayout>(ReadCookedLe(payload, 12u, 2u));
	view.RtLayout = static_cast<ERtVertexLayout>(ReadCookedLe(payload, 14u, 2u));
	view.Flags = static_cast<uint32>(ReadCookedLe(payload, 16u, 4u));
	for (uint32 i = 0u; i < 3u; ++i)
	{
		view.BoundsMin[i] = ReadFloat(payload, 20u + 4u * i);
		view.BoundsMax[i] = ReadFloat(payload, 32u + 4u * i);
	}
	const uint64 expectedSize =
		CookedMeshPayloadBytes + static_cast<uint64>(view.SectionCount) * CookedMeshSectionBytes;
	if (payload.size() != expectedSize)
	{
		return Fail(
			Error,
			FString::Format(
				"the mesh payload has {} bytes, not the {} of {} sections", payload.size(), expectedSize,
				view.SectionCount));
	}
	view.SectionBytes = payload.subspan(CookedMeshPayloadBytes);
	std::vector<graphics::SMeshSection> sections(view.SectionCount);
	view.CopySections(sections);
	if (const FString problem =
		CheckMeshFields(view.VertexLayout, view.RtLayout, view.Flags, view.VertexCount, view.IndexCount, sections);
		!problem.IsEmpty())
	{
		return Fail(Error, problem);
	}
	const std::vector<SCookedBulkEntry> expected = PlanMeshBulk(view.VertexCount, view.IndexCount, view.HasRtStream());
	if (Container.BulkCount != expected.size())
	{
		return Fail(
			Error,
			FString::Format(
				"the header names {} bulk chunks, the mesh has {} streams", Container.BulkCount, expected.size()));
	}
	for (uint32 i = 0u; i < Container.BulkCount; ++i)
	{
		const SCookedBulkEntry entry = Container.GetBulk(i);
		if (!(entry == expected[i]))
		{
			return Fail(
				Error,
				FString::Format(
					"bulk entry {} (chunk {}, kind {}, destination {}, flags {:#x}, {} bytes) is not the mesh's "
					"{} stream of {} bytes",
					i, entry.Index, entry.Kind, entry.Destination, entry.Flags, entry.RawSize,
					i == 0u ? MeshVerticesValue : i == 1u ? MeshIndicesValue : MeshRtVerticesValue,
					expected[i].RawSize));
		}
	}
	Out = view;
	return true;
}

bool ReadCookedMesh (std::span<const uint8> Payload, SCookedMeshView& Out, FString& Error)
{
	Out = SCookedMeshView {};
	SCookedContainerView container;
	if (!ReadCookedContainer(Payload, container, Error))
	{
		return false;
	}
	return ReadCookedMeshPayload(container, Out, Error);
}

bool WriteCookedModel (const SCookedModel& Model, std::vector<uint8>& Out, FString* OutError)
{
	const auto fail = [OutError] (FString Message)
	{
		if (OutError != nullptr)
		{
			*OutError = std::move(Message);
		}
		return false;
	};
	if (Model.Imports.size() > 0xFFFFFFFFu || Model.MaterialImports.size() > 0xFFFFFFFFu)
	{
		return fail(FString("too many imports"));
	}
	if (Model.MeshImport >= Model.Imports.size())
	{
		return fail(FString::Format(
			"the mesh's import {} lies outside the {}-entry import table", Model.MeshImport, Model.Imports.size()));
	}
	for (size_t i = 0u; i < Model.MaterialImports.size(); ++i)
	{
		if (Model.MaterialImports[i] >= Model.Imports.size())
		{
			return fail(FString::Format(
				"material {}'s import {} lies outside the {}-entry import table", i, Model.MaterialImports[i],
				Model.Imports.size()));
		}
	}
	if (Model.NodeCount != 0u)
	{
		return fail(FString::Format("{} nodes: a node table arrives with Hierarchy: Preserve", Model.NodeCount));
	}
	std::vector<uint8> payload;
	AppendCookedLe(payload, Model.MeshImport, 4u);
	AppendCookedLe(payload, Model.MaterialImports.size(), 4u);
	for (const uint32 import : Model.MaterialImports)
	{
		AppendCookedLe(payload, import, 4u);
	}
	AppendCookedLe(payload, Model.NodeCount, 4u);
	SCookedContainerDesc desc;
	desc.TypeVersion = ModelTypeVersion;
	desc.TypeId = GetModelTypeId();
	desc.Imports = Model.Imports;
	desc.Payload = payload;
	WriteCookedContainer(desc, Out);
	return true;
}

bool ReadCookedModel (std::span<const uint8> Payload, SCookedModel& Out, FString& Error)
{
	Out = SCookedModel {};
	SCookedContainerView container;
	if (!ReadCookedContainer(Payload, container, Error))
	{
		return false;
	}
	if (container.TypeId != GetModelTypeId())
	{
		return Fail(
			Error,
			FString::Format(
				"the payload is of another type than {} (type id {:016x})", ModelTypeName, container.TypeId));
	}
	if (container.TypeVersion != ModelTypeVersion)
	{
		return Fail(
			Error,
			FString::Format(
				"model payload layout version {}, this build reads {}", container.TypeVersion, ModelTypeVersion));
	}
	if (container.BulkCount != 0u || container.SchemaHash != 0u || container.LayoutHash != 0u)
	{
		return Fail(Error, FString("a model's header names bulk chunks, a schema or a layout"));
	}
	const std::span<const uint8> payload = container.Payload;
	if (payload.size() < CookedModelPayloadBytes)
	{
		return Fail(
			Error,
			FString::Format(
				"the model payload has {} bytes, fewer than its {}-byte minimum", payload.size(),
				CookedModelPayloadBytes));
	}
	SCookedModel model;
	model.MeshImport = static_cast<uint32>(ReadCookedLe(payload, 0u, 4u));
	const uint32 materialCount = static_cast<uint32>(ReadCookedLe(payload, 4u, 4u));
	const uint64 expectedSize = CookedModelPayloadBytes + static_cast<uint64>(materialCount) * 4u;
	if (payload.size() != expectedSize)
	{
		return Fail(
			Error,
			FString::Format(
				"the model payload has {} bytes, not the {} of {} materials", payload.size(), expectedSize,
				materialCount));
	}
	if (model.MeshImport >= container.ImportCount)
	{
		return Fail(
			Error,
			FString::Format(
				"the mesh's import {} lies outside the {}-entry import table", model.MeshImport,
				container.ImportCount));
	}
	model.MaterialImports.resize(materialCount);
	for (uint32 i = 0u; i < materialCount; ++i)
	{
		model.MaterialImports[i] = static_cast<uint32>(ReadCookedLe(payload, 8u + 4u * static_cast<uint64>(i), 4u));
		if (model.MaterialImports[i] >= container.ImportCount)
		{
			return Fail(
				Error,
				FString::Format(
					"material {}'s import {} lies outside the {}-entry import table", i, model.MaterialImports[i],
					container.ImportCount));
		}
	}
	model.NodeCount = static_cast<uint32>(ReadCookedLe(payload, 8u + 4u * static_cast<uint64>(materialCount), 4u));
	if (model.NodeCount != 0u)
	{
		return Fail(Error, FString::Format("{} nodes: a node table arrives with Hierarchy: Preserve", model.NodeCount));
	}
	model.Imports.resize(container.ImportCount);
	for (uint32 i = 0u; i < container.ImportCount; ++i)
	{
		model.Imports[i] = container.GetImport(i);
	}
	Out = std::move(model);
	return true;
}

uint64 GetModelImportsCount () noexcept
{
	return ModelImports.load(std::memory_order_relaxed);
}

void NoteModelImport () noexcept
{
	ModelImports.fetch_add(1u, std::memory_order_relaxed);
}
}
