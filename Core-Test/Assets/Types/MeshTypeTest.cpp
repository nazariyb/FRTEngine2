// frt.Mesh's loader (Assets/Types/MeshType.h; AssetManager-Design §6.2, §8.5, §8.7, §8.9, §9.1; M9a decisions 3, 20, 22, 23,
// 25, 33, 36, 37; piece R9b), driven without a manager (DataTypeDriver.h) over a recording pool (RecordingGeometryPool.h).
// Invariants:
// - a cooked mesh (WriteCookedMesh's Header, then its Vertices, Indices and RtVertices chunks) decodes on a worker and
//   finalizes into a graphics::SMesh whose counts, bounds, flags and sections are the Header's, field for field, and
//   whose three streams are the very blocks the chunks were read into (TAssetSpans adopting them: no copy, decision 3); a
//   mesh without an RT stream has none (RtVertices empty, the flag clear), an empty mesh is empty;
// - a Header or a chunk set that is not one cooked mesh - the container, each payload field ReadCookedMesh checks, a chunk
//   missing, one too many, one of another size - is refused by Decode with LOAD001 (LOAD003 in Release) naming what is
//   wrong;
// - with no pool installed the mesh is CPU-only (decision 37: Finalize succeeds, GetPool() is null, nothing is admitted);
//   with one, Finalize admits the payload's own spans under the context's Owner and IssueOrder, the slot's debug name (dev
//   builds), and transient exactly when no id lookup finds its slot (decision 34's slots); its streams' bHasRtStream is the
//   payload's MeshFlagHasRtStream (M9b decision 18) - set for a cooked mesh with an RT stream and for a FromMesh transient,
//   clear without one, set for an empty mesh whose Header has the flag though its RT span is empty;
// - Unload tells the pool Remove for its own slot's payload, CancelReplacement for a reload's shadow never swapped in, and
//   nothing for a swap's old payload (decision 33); with no pool installed it touches none;
// - the placeholders are empty meshes, Loading and Failed alike (decision 36); the reload cost is the CPU bytes plus the
//   bytes its buffers would be written with (none for an empty mesh);
// - and the builder and the loader agree (dev builds, where the Mesh builder runs): what the real Mesh builder (K9b) makes of
//   Demo's Duck decodes into a payload whose mesh-contents line (MeshContentsLine.h: vb, ib, rt, sec, stats over the
//   payload's spans) is MeshKernel-Demo.txt's Duck line, so the runtime decode keeps today's bytes.
// How each was seen to fail: mutations of MeshType.cpp (the payload's spans over copies of the chunks; the RT stream's span
// kept without its flag; Admit under Slot instead of Owner; Remove for a swapped payload) each failed its case.
#include <gtest/gtest.h>

#include <cstring>
#include <optional>
#include <span>
#include <vector>

#include "TestCommon.h"
#include "Assets/Builders/ModelBuildTestSupport.h"
#include "Assets/Types/DataTypeDriver.h"
#include "Assets/Types/RecordingGeometryPool.h"
#include "Graphics/ModelTestWorld.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetId.h"
#include "Assets/Pipeline/Importers/GltfLabels.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Types/CookedLayout.h"
#include "Assets/Types/MeshContentsLine.h"
#include "Assets/Types/MeshType.h"
#include "Assets/Types/MeshTypes.h"
#include "BuildConfig.h"
#include "Graphics/Mesh.h"
#include "Graphics/Model.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::datatypes;
using frt::test::CRecordingGeometryPool;


namespace
{
constexpr uint32 ExpectedFailure = FRT_WITH_DEV_TOOLS ? Load001 : Load003;

const SAssetId MeshId { SGuid::Parse("3d5a0b7e1c2f4e6d8a9b0c1d2e3f4a5b").value_or(SGuid {}), 0x51u };


// A cooked mesh as the Mesh builder writes one: its description and its chunks (Header, Vertices, Indices, RtVertices).
struct SCookedMeshChunks
{
	SCookedMesh Mesh;
	std::vector<std::vector<uint8>> Chunks;
};


// Sections sections of 4 vertices and 6 indices each (two triangles), every byte from Seed; the RT stream with bRt.
SCookedMeshChunks MakeCookedMesh (uint32 Sections, bool bRt, uint32 Seed)
{
	SCookedMeshChunks out;
	SCookedMesh& mesh = out.Mesh;
	mesh.VertexCount = Sections * 4u;
	mesh.IndexCount = Sections * 6u;
	mesh.RtLayout = bRt ? ERtVertexLayout::Rt28 : ERtVertexLayout::None;
	mesh.Flags = bRt ? MeshFlagHasRtStream : 0u;
	const float base = static_cast<float>(Seed);
	mesh.BoundsMin[0] = -base;
	mesh.BoundsMin[1] = -2.0f * base;
	mesh.BoundsMin[2] = -3.0f;
	mesh.BoundsMax[0] = base;
	mesh.BoundsMax[1] = 2.0f * base;
	mesh.BoundsMax[2] = 3.0f + base;
	for (uint32 s = 0u; s < Sections; ++s)
	{
		graphics::SMeshSection& section = mesh.Sections.emplace_back();
		section.IndexOffset = s * 6u;
		section.IndexCount = 6u;
		section.VertexOffset = s * 4u;
		section.VertexCount = 4u;
		section.MaterialIndex = (s + Seed) % 3u;
		section.Area = 0.5f + static_cast<float>(s) + base;
		section.Centroid = { base, static_cast<float>(s), -base };
		section.BoundsMin = { -1.0f, -1.0f - static_cast<float>(s), 0.0f };
		section.BoundsMax = { 1.0f, 1.0f + static_cast<float>(s), base };
	}
	std::vector<uint8> header;
	FString error;
	EXPECT_TRUE(WriteCookedMesh(mesh, header, &error)) << error.CStr();
	out.Chunks.push_back(std::move(header));

	std::vector<uint8> vertices(uint64 { mesh.VertexCount } * SVertexBytes);
	for (size_t i = 0u; i < vertices.size(); ++i)
	{
		vertices[i] = static_cast<uint8>(i * 7u + Seed);
	}
	out.Chunks.push_back(std::move(vertices));
	std::vector<uint8> indices(uint64 { mesh.IndexCount } * 4u);
	const uint32 quad[6] = { 0u, 1u, 2u, 0u, 2u, 3u };
	for (uint32 i = 0u; i < mesh.IndexCount; ++i)
	{
		std::memcpy(indices.data() + 4u * i, &quad[i % 6u], 4u);
	}
	out.Chunks.push_back(std::move(indices));
	if (bRt)
	{
		std::vector<uint8> rt(uint64 { mesh.VertexCount } * SRtVertexBytes);
		for (size_t i = 0u; i < rt.size(); ++i)
		{
			rt[i] = static_cast<uint8>(i * 13u + Seed + 1u);
		}
		out.Chunks.push_back(std::move(rt));
	}
	return out;
}

[[nodiscard]] const graphics::SMesh& MeshOf (const SDriveResult& Result)
{
	return *static_cast<const graphics::SMesh*>(Result.Payload);
}

void ExpectSectionsEqual (
	std::span<const graphics::SMeshSection> Actual,
	const std::vector<graphics::SMeshSection>& Expected)
{
	ASSERT_EQ(Actual.size(), Expected.size());
	for (size_t i = 0u; i < Expected.size(); ++i)
	{
		EXPECT_EQ(std::memcmp(&Actual[i], &Expected[i], sizeof(graphics::SMeshSection)), 0)
			<< "section " << i << " field for field";
	}
}

// A slot of the driver's table for the mesh (Loading placeholder), mapped by its id unless bMapped is false (a transient's).
HAsset MakeSlot (
	CTypeDriver& Driver,
	uint64 SubId,
	bool bMapped,
	FStringView DebugName = "/Project/Ящик/Box.gltf#mesh:#flat")
{
	SSlotInit init;
	init.Id = SAssetId { MeshId.Guid, SubId };
	init.Id64 = MakeAssetId64(init.Id);
	init.AssetType = EAssetTypeIndex::Mesh;
	init.Payload =
		GetMeshAssetType().GetPlaceholder(EPlaceholder::Loading, reflect::InvalidTypeId, reflect::InvalidTypeId);
	init.DebugName = DebugName;
	init.bMapId = bMapped;
	return Driver.Table.CreateSlot(init);
}

// Decode on the driver's worker and Finalize for Slot and Owner, outside the driver's bookkeeping (the caller unloads).
void* FinalizeFor (
	CTypeDriver& Driver,
	std::span<const std::vector<uint8>> Chunks,
	HAsset Slot,
	HAsset Owner,
	SIssueOrder Order,
	SDriveResult& Result)
{
	Result.Chunks = CTypeDriver::MakeChunks(Chunks, EAssetTypeIndex::Mesh);
	SDecodeInput in;
	in.Slot = Slot;
	in.Id = Driver.Table.GetId64(Slot);
	in.AssetType = EAssetTypeIndex::Mesh;
	in.Chunks = Result.Chunks;
	in.Heap = &CAssetHeap::Get();
	in.Tag = SAssetHeapTag { EAssetHeapClass::Decode, static_cast<uint16>(EAssetTypeIndex::Mesh), 0u };
	SDecodeOutput out;
	Result.Decode = Driver.Decode(GetMeshAssetType(), in, out);
	if (Result.Decode != EDecodeResult::Ok)
	{
		Result.ErrorCode = out.ErrorCode;
		Result.ErrorText = out.ErrorText;
		return nullptr;
	}
	SFinalizeContext context;
	context.Slot = Slot;
	context.Owner = Owner;
	context.IssueOrder = Order;
	context.Id = in.Id;
	context.AssetType = EAssetTypeIndex::Mesh;
	void* payload = nullptr;
	Result.Finalize = GetMeshAssetType().Finalize(context, std::move(out), payload);
	Result.ErrorCode = context.ErrorCode;
	Result.ErrorText = context.ErrorText;
	Result.Payload = payload;
	return payload;
}

SUnloadContext UnloadContext (HAsset Slot, HAsset Owner, bool bSwapped)
{
	SUnloadContext context;
	context.Slot = Slot;
	context.Owner = Owner;
	context.AssetType = EAssetTypeIndex::Mesh;
	context.bSwapped = bSwapped;
	return context;
}

SDriveResult Load (CTypeDriver& Driver, std::span<const std::vector<uint8>> Chunks, uint64 SubId = 0x51u)
{
	return Driver.Load(
		GetMeshAssetType(), Chunks, SAssetId { MeshId.Guid, SubId }, EAssetTypeIndex::Mesh, reflect::InvalidTypeId,
		reflect::InvalidTypeId);
}

void PokeLe (std::vector<uint8>& Bytes, uint64 At, uint64 Value, uint32 Width)
{
	ASSERT_LE(At + Width, Bytes.size());
	for (uint32 i = 0u; i < Width; ++i)
	{
		Bytes[At + i] = static_cast<uint8>(Value >> (8u * i));
	}
}

[[nodiscard]] uint32 PayloadOffsetOf (std::span<const uint8> Header)
{
	SCookedContainerView container;
	FString error;
	EXPECT_TRUE(ReadCookedContainer(Header, container, error)) << error.CStr();
	return container.PayloadOffset;
}
}


TEST(MeshTypeTest, ACookedMeshDecodesOnAWorkerAndFinalizesIntoAPayloadThatAdoptsItsStreamBlocks)
{
	FRT_TEST_MEMORY_POOL();
	CTypeDriver driver;
	const SCookedMeshChunks cooked = MakeCookedMesh(3u, true, 5u);
	const SDriveResult result = Load(driver, cooked.Chunks);
	ASSERT_EQ(result.Decode, EDecodeResult::Ok) << result.ErrorText.CStr();
	ASSERT_EQ(result.Finalize, EFinalizeResult::Done) << result.ErrorText.CStr();
	EXPECT_NE(driver.DecodeThread, std::this_thread::get_id()) << "decoded on a worker";
	EXPECT_EQ(result.Continues, 0u);
	const graphics::SMesh& mesh = MeshOf(result);

	EXPECT_EQ(mesh.Vertices.size(), cooked.Mesh.VertexCount);
	EXPECT_EQ(mesh.Indices.size(), cooked.Mesh.IndexCount);
	EXPECT_EQ(mesh.RtVertices.size(), uint64 { cooked.Mesh.VertexCount } * SRtVertexBytes);
	EXPECT_EQ(mesh.Flags, MeshFlagHasRtStream);
	EXPECT_TRUE(mesh.HasRtStream());
	EXPECT_EQ(mesh.Reserved, 0u);
	EXPECT_EQ(mesh.BoundsMin.x, cooked.Mesh.BoundsMin[0]);
	EXPECT_EQ(mesh.BoundsMin.y, cooked.Mesh.BoundsMin[1]);
	EXPECT_EQ(mesh.BoundsMin.z, cooked.Mesh.BoundsMin[2]);
	EXPECT_EQ(mesh.BoundsMax.x, cooked.Mesh.BoundsMax[0]);
	EXPECT_EQ(mesh.BoundsMax.y, cooked.Mesh.BoundsMax[1]);
	EXPECT_EQ(mesh.BoundsMax.z, cooked.Mesh.BoundsMax[2]);
	ExpectSectionsEqual(mesh.Sections.AsSpan(), cooked.Mesh.Sections);

	// The streams are the read blocks themselves: the payload's spans point at them and hold them.
	ASSERT_EQ(result.Chunks.size(), 4u);
	EXPECT_EQ(static_cast<const void*>(mesh.Vertices.Data), result.Chunks[1].GetData()) << "no copy of the vertices";
	EXPECT_EQ(static_cast<const void*>(mesh.Indices.Data), result.Chunks[2].GetData()) << "no copy of the indices";
	EXPECT_EQ(static_cast<const void*>(mesh.RtVertices.Data), result.Chunks[3].GetData()) << "no copy of the RT stream";
	EXPECT_EQ(std::memcmp(mesh.Vertices.Data, cooked.Chunks[1].data(), cooked.Chunks[1].size()), 0);
	EXPECT_EQ(std::memcmp(mesh.Indices.Data, cooked.Chunks[2].data(), cooked.Chunks[2].size()), 0);
	EXPECT_EQ(std::memcmp(mesh.RtVertices.Data, cooked.Chunks[3].data(), cooked.Chunks[3].size()), 0);
	EXPECT_EQ(GetMeshAssetType().GetPool(), nullptr) << "no pool installed";
}

TEST(MeshTypeTest, AMeshWithoutAnRtStreamHasNoneAndAnEmptyMeshIsEmpty)
{
	FRT_TEST_MEMORY_POOL();
	CTypeDriver driver;
	const SCookedMeshChunks cpuOnly = MakeCookedMesh(2u, false, 9u);
	const SDriveResult result = Load(driver, cpuOnly.Chunks);
	ASSERT_EQ(result.Finalize, EFinalizeResult::Done) << result.ErrorText.CStr();
	const graphics::SMesh& mesh = MeshOf(result);
	EXPECT_EQ(mesh.Vertices.size(), 8u);
	EXPECT_EQ(mesh.Indices.size(), 12u);
	EXPECT_TRUE(mesh.RtVertices.empty());
	EXPECT_EQ(mesh.Flags, 0u);
	EXPECT_FALSE(mesh.HasRtStream());
	ExpectSectionsEqual(mesh.Sections.AsSpan(), cpuOnly.Mesh.Sections);

	const SCookedMeshChunks empty = MakeCookedMesh(0u, true, 1u);
	const SDriveResult none = Load(driver, empty.Chunks, 0x52u);
	ASSERT_EQ(none.Decode, EDecodeResult::Ok) << none.ErrorText.CStr();
	ASSERT_EQ(none.Finalize, EFinalizeResult::Done) << none.ErrorText.CStr();
	const graphics::SMesh& nothing = MeshOf(none);
	EXPECT_TRUE(nothing.Vertices.empty());
	EXPECT_TRUE(nothing.Indices.empty());
	EXPECT_TRUE(nothing.RtVertices.empty());
	EXPECT_TRUE(nothing.Sections.empty());
	EXPECT_TRUE(nothing.HasRtStream()) << "the flag is the Header's, whatever the stream holds (decision 3)";
}

TEST(MeshTypeTest, EachMalformedFieldOfTheHeaderOrOfTheChunkSetIsRefusedByDecode)
{
	FRT_TEST_MEMORY_POOL();
	CTypeDriver driver;
	const SCookedMeshChunks good = MakeCookedMesh(2u, true, 3u);
	const uint32 payload = PayloadOffsetOf(good.Chunks[0]);
	ASSERT_NE(payload, 0u);
	const uint64 section1 = payload + CookedMeshPayloadBytes + CookedMeshSectionBytes;

	struct SCase
	{
		const char* What;
		std::vector<std::vector<uint8>> Chunks;
		const char* Needle;
	};
	std::vector<SCase> cases;
	const auto with = [&] (const char* What, const char* Needle, auto&& Edit)
	{
		SCase& c = cases.emplace_back(SCase { What, good.Chunks, Needle });
		Edit(c.Chunks);
	};
	with("no chunk at all", "has no header chunk", [] (auto& C) { C.clear(); });
	with("an empty Header chunk", "has no header chunk", [] (auto& C) { C[0].clear(); });
	with("a Header that is no container", "no cooked mesh", [] (auto& C) { C[0].assign(64u, 0x42u); });
	with("a model's Header", "of another type", [] (auto& C)
	{
		SCookedModel model;
		model.Imports.push_back(SCookedImport { SGuid {}, MakeSubId(FlatMeshLabel) });
		C[0].clear();
		EXPECT_TRUE(WriteCookedModel(model, C[0]));
	});
	with(
		"another payload layout version", "layout version",
		[] (auto& C) { PokeLe(C[0], 6u, MeshTypeVersion + 1u, 2u); });
	with("an unknown vertex layout", "vertex layout", [&] (auto& C) { PokeLe(C[0], payload + 12u, 2u, 2u); });
	with("the RT flag without its layout", "RT stream flag", [&] (auto& C) { PokeLe(C[0], payload + 14u, 0u, 2u); });
	with(
		"a flag no cooked mesh sets", "flags",
		[&] (auto& C) { PokeLe(C[0], payload + 16u, MeshFlagHasRtStream | MeshFlagCpuRtResident, 4u); });
	with(
		"a section count the payload's size does not hold", "sections",
		[&] (auto& C) { PokeLe(C[0], payload + 8u, 3u, 4u); });
	with("a section's indices past the stream", "lie outside", [&] (auto& C) { PokeLe(C[0], section1 + 0u, 10u, 4u); });
	with(
		"a section of no whole triangle", "whole number of triangles",
		[&] (auto& C) { PokeLe(C[0], section1 + 4u, 4u, 4u); });
	with("a section's vertices past the stream", "lie outside", [&] (auto& C) { PokeLe(C[0], section1 + 8u, 6u, 4u); });
	with("a section's reserved field set", "reserved", [&] (auto& C) { PokeLe(C[0], section1 + 20u, 1u, 4u); });
	with("the RT bulk entry with another destination", "bulk entry 2", [] (auto& C)
	{
		PokeLe(C[0], CookedLayoutHeaderBytes + 2u * CookedBulkEntryBytes + 3u, CookedDestinationCpu, 1u);
	});
	with("the RT chunk missing", "bulk chunk(s) were read", [] (auto& C) { C.pop_back(); });
	with("a chunk too many", "bulk chunk(s) were read", [] (auto& C) { C.push_back(std::vector<uint8>(16u, 0u)); });
	with("a vertex chunk a byte short", "bulk chunk 1 (Vertices)", [] (auto& C) { C[1].pop_back(); });
	with("an index chunk a record long", "bulk chunk 2 (Indices)", [] (auto& C) { C[2].resize(C[2].size() + 4u, 0u); });
	with("an RT chunk of no record", "bulk chunk 3 (RtVertices)", [] (auto& C) { C[3].clear(); });

	for (SCase& c : cases)
	{
		SCOPED_TRACE(c.What);
		const SDriveResult result = Load(driver, c.Chunks);
		EXPECT_EQ(result.Decode, EDecodeResult::Failed);
		EXPECT_EQ(result.ErrorCode, ExpectedFailure);
		EXPECT_TRUE(result.ErrorText.Contains(c.Needle)) << result.ErrorText.CStr();
	}
	const SDriveResult control = Load(driver, good.Chunks);
	EXPECT_EQ(control.Finalize, EFinalizeResult::Done) << "the unmutated mesh loads: " << control.ErrorText.CStr();
}

TEST(MeshTypeTest, WithAPoolInstalledFinalizeAdmitsThePayloadsOwnSpansUnderTheOwnerWithTheIssueOrder)
{
	FRT_TEST_MEMORY_POOL();
	CRecordingGeometryPool pool;
	CScopedGeometryPool installed(pool);
	CTypeDriver driver;
	EXPECT_EQ(GetMeshAssetType().GetPool(), &pool);
	const SCookedMeshChunks cooked = MakeCookedMesh(2u, true, 4u);

	const HAsset slot = MakeSlot(driver, 1u, true);
	SDriveResult own;
	void* const payload = FinalizeFor(driver, cooked.Chunks, slot, slot, SIssueOrder { 7u, 3u }, own);
	ASSERT_EQ(own.Finalize, EFinalizeResult::Done) << own.ErrorText.CStr();
	ASSERT_EQ(pool.Admits.size(), 1u);
	const CRecordingGeometryPool::SAdmit& admit = pool.Admits[0];
	const auto& mesh = *static_cast<const graphics::SMesh*>(payload);
	EXPECT_EQ(admit.Owner, slot);
	EXPECT_EQ(admit.Order, (SIssueOrder { 7u, 3u }));
	EXPECT_EQ(admit.Streams.Vertices.Data, mesh.Vertices.Data);
	EXPECT_EQ(admit.Streams.Vertices.size(), mesh.Vertices.size());
	EXPECT_EQ(admit.Streams.Indices.Data, mesh.Indices.Data);
	EXPECT_EQ(admit.Streams.Indices.size(), mesh.Indices.size());
	EXPECT_EQ(admit.Streams.RtVertices.Data, mesh.RtVertices.Data);
	EXPECT_EQ(admit.Streams.RtVertices.size(), mesh.RtVertices.size());
	EXPECT_EQ(admit.Streams.Sections.Data, mesh.Sections.Data);
	EXPECT_EQ(admit.Streams.Sections.size(), mesh.Sections.size());
	EXPECT_EQ(admit.Streams.BoundsMin.x, mesh.BoundsMin.x);
	EXPECT_EQ(admit.Streams.BoundsMax.z, mesh.BoundsMax.z);
	EXPECT_FALSE(admit.Streams.bTransient) << "its id maps to its slot";
#if FRT_WITH_DEV_TOOLS
	EXPECT_EQ(admit.Name, FString("/Project/Ящик/Box.gltf#mesh:#flat")) << "the slot's debug name";
#else
	EXPECT_TRUE(admit.Name.IsEmpty()) << "Release keeps no slot names";
#endif

	// A reload's shadow finalizes for the live slot it swaps into: Admit names the Owner (a replacement, decision 33).
	const HAsset shadow = MakeSlot(driver, 1u, false);
	SDriveResult replacement;
	void* const second = FinalizeFor(driver, cooked.Chunks, shadow, slot, SIssueOrder { 8u, 0u }, replacement);
	ASSERT_EQ(replacement.Finalize, EFinalizeResult::Done) << replacement.ErrorText.CStr();
	ASSERT_EQ(pool.Admits.size(), 2u);
	EXPECT_EQ(pool.Admits[1].Owner, slot) << "the Owner, not the shadow's own slot";
	EXPECT_FALSE(pool.Admits[1].Streams.bTransient) << "the Owner's id maps to it";

	// A slot no id lookup finds is a transient's (FromMesh's, decision 34).
	const HAsset transient = MakeSlot(driver, 2u, false, "FromMesh");
	SDriveResult made;
	void* const third = FinalizeFor(driver, cooked.Chunks, transient, transient, SIssueOrder { 9u, 0u }, made);
	ASSERT_EQ(made.Finalize, EFinalizeResult::Done) << made.ErrorText.CStr();
	ASSERT_EQ(pool.Admits.size(), 3u);
	EXPECT_TRUE(pool.Admits[2].Streams.bTransient);

	SUnloadContext a = UnloadContext(slot, slot, false);
	GetMeshAssetType().Unload(payload, a);
	SUnloadContext b = UnloadContext(shadow, slot, false);
	GetMeshAssetType().Unload(second, b);
	SUnloadContext c = UnloadContext(transient, transient, false);
	GetMeshAssetType().Unload(third, c);
}

// M9b decision 18: what the pool's RT code reads is the flag, never an empty span. Finalize admits bHasRtStream as the
// payload's MeshFlagHasRtStream: set for a cooked mesh with an RT stream, clear for one without, set for an empty mesh whose
// Header has the flag while its RT span is empty, and set for a FromMesh transient (its mesh, completed by the Mesh
// builder's function, has the RT stream). Seen failing with Finalize admitting it as !RtVertices.empty() (the empty mesh's
// case) and with it left unset (every set case).
TEST(MeshTypeTest, FinalizeAdmitsTheRtStreamFlagOfTheHeaderForACookedMeshAndForAFromMeshTransient)
{
	FRT_TEST_MEMORY_POOL();
	{
		CRecordingGeometryPool pool;
		CScopedGeometryPool installed(pool);
		CTypeDriver driver;
		const struct
		{
			SCookedMeshChunks Chunks;
			bool bRtStream;
			const char* What;
		} cases[] = {
			{ MakeCookedMesh(2u, true, 4u), true, "a cooked mesh with an RT stream" },
			{ MakeCookedMesh(2u, false, 5u), false, "a cooked mesh without one" },
			{ MakeCookedMesh(0u, true, 6u), true, "an empty mesh whose Header has the flag" },
		};
		uint64 subId = 0x61u;
		for (const auto& entry : cases)
		{
			SCOPED_TRACE(entry.What);
			const HAsset slot = MakeSlot(driver, subId++, true);
			SDriveResult result;
			void* const payload = FinalizeFor(driver, entry.Chunks.Chunks, slot, slot, SIssueOrder { 1u, 0u }, result);
			ASSERT_EQ(result.Finalize, EFinalizeResult::Done) << result.ErrorText.CStr();
			ASSERT_FALSE(pool.Admits.empty());
			const SGeometryStreams& streams = pool.Admits.back().Streams;
			EXPECT_EQ(streams.bHasRtStream, entry.bRtStream);
			EXPECT_EQ(streams.bHasRtStream, static_cast<const graphics::SMesh*>(payload)->HasRtStream())
				<< "the payload's flag";
			EXPECT_EQ(streams.RtVertices.empty(), !entry.bRtStream || entry.Chunks.Mesh.VertexCount == 0u);
			SUnloadContext unload = UnloadContext(slot, slot, false);
			GetMeshAssetType().Unload(payload, unload);
		}
		ASSERT_EQ(pool.Admits.size(), 3u);
	}

	// A FromMesh transient, registered through a streamable world whose registry holds Core's mesh, model and material types.
	// On every exit the pool leaves the world before it shuts down, and the streams the pool kept, blocks of the world's
	// heap, go with the world (ModelTypeTest's order).
	CRecordingGeometryPool pool;
	CScopedGeometryPool installed(pool);
	test::CModelTestWorld world;
	world.World.Engine().RegisterPool(pool);
	struct SShutDownOnExit
	{
		test::CModelTestWorld& World;
		CRecordingGeometryPool& Pool;
		~SShutDownOnExit ()
		{
			World.World.Handles.clear();
			World.World.Engine().UnregisterPool(Pool);
			World.World.ShutDown();
			Pool.Admits.clear();
		}
	} const shutDownOnExit { world, pool };
	{
		const TAssetPtr<graphics::SRenderModel> model = world.MakeModel(2u);
		ASSERT_TRUE(model.IsReady());
		ASSERT_EQ(pool.Admits.size(), 1u) << "the transient mesh";
		const CRecordingGeometryPool::SAdmit& admit = pool.Admits[0];
		EXPECT_EQ(admit.Owner, model->Mesh.Handle);
		EXPECT_TRUE(admit.Streams.bTransient);
		EXPECT_TRUE(admit.Streams.bHasRtStream) << "FromMesh completes the RT stream";
		EXPECT_FALSE(admit.Streams.RtVertices.empty());
	}
	world.World.Pump();   // the model and its mesh go
}

TEST(MeshTypeTest, WithNoPoolInstalledAMeshIsCpuOnlyAndUnloadTouchesNoPool)
{
	FRT_TEST_MEMORY_POOL();
	CRecordingGeometryPool pool;   // never installed: nothing may reach it
	CTypeDriver driver;
	ASSERT_EQ(GetInstalledGeometryPool(), nullptr);
	EXPECT_EQ(GetMeshAssetType().GetPool(), nullptr) << "CpuData (decision 37)";
	const SCookedMeshChunks cooked = MakeCookedMesh(1u, true, 2u);
	const HAsset slot = MakeSlot(driver, 3u, true);
	SDriveResult result;
	void* const payload = FinalizeFor(driver, cooked.Chunks, slot, slot, SIssueOrder { 1u, 0u }, result);
	ASSERT_EQ(result.Finalize, EFinalizeResult::Done) << result.ErrorText.CStr();
	EXPECT_EQ(static_cast<const graphics::SMesh*>(payload)->Vertices.size(), 4u);
	SUnloadContext unload = UnloadContext(slot, slot, false);
	GetMeshAssetType().Unload(payload, unload);
	EXPECT_TRUE(pool.Admits.empty());
	EXPECT_TRUE(pool.Removes.empty());
	EXPECT_TRUE(pool.Cancels.empty());
}

TEST(MeshTypeTest, UnloadRemovesItsOwnSlotsMeshCancelsAnUnswappedShadowsAndLeavesASwapsOldOneToThePool)
{
	FRT_TEST_MEMORY_POOL();
	CRecordingGeometryPool pool;
	CScopedGeometryPool installed(pool);
	CTypeDriver driver;
	const SCookedMeshChunks cooked = MakeCookedMesh(1u, true, 6u);
	const HAsset slot = MakeSlot(driver, 4u, true);
	const HAsset shadow = MakeSlot(driver, 4u, false);

	SDriveResult first;
	void* const swapped = FinalizeFor(driver, cooked.Chunks, slot, slot, SIssueOrder { 1u, 0u }, first);
	SDriveResult second;
	void* const unswapped = FinalizeFor(driver, cooked.Chunks, shadow, slot, SIssueOrder { 2u, 0u }, second);
	SDriveResult third;
	void* const own = FinalizeFor(driver, cooked.Chunks, slot, slot, SIssueOrder { 3u, 0u }, third);
	ASSERT_TRUE(swapped != nullptr && unswapped != nullptr && own != nullptr);

	SUnloadContext swap = UnloadContext(slot, slot, true);
	GetMeshAssetType().Unload(swapped, swap);
	EXPECT_TRUE(pool.Removes.empty())
		<< "a swap's old payload: the pool releases its buffers when the replacement publishes";
	EXPECT_TRUE(pool.Cancels.empty());

	SUnloadContext cancel = UnloadContext(shadow, slot, false);
	GetMeshAssetType().Unload(unswapped, cancel);
	EXPECT_TRUE(pool.Removes.empty());
	ASSERT_EQ(pool.Cancels.size(), 1u);
	EXPECT_EQ(pool.Cancels[0], slot) << "the Owner's pending replacement";

	SUnloadContext remove = UnloadContext(slot, slot, false);
	GetMeshAssetType().Unload(own, remove);
	ASSERT_EQ(pool.Removes.size(), 1u);
	EXPECT_EQ(pool.Removes[0], slot);
	EXPECT_EQ(pool.Cancels.size(), 1u);
}

TEST(MeshTypeTest, ThePlaceholdersAreEmptyMeshesAndTheReloadCostIsTheCpuBytesAndTheBytesWrittenToTheBuffers)
{
	FRT_TEST_MEMORY_POOL();
	const auto* const loading = static_cast<const graphics::SMesh*>(
		GetMeshAssetType().GetPlaceholder(EPlaceholder::Loading, reflect::InvalidTypeId, reflect::InvalidTypeId));
	const auto* const failed = static_cast<const graphics::SMesh*>(
		GetMeshAssetType().GetPlaceholder(EPlaceholder::Failed, reflect::InvalidTypeId, reflect::InvalidTypeId));
	ASSERT_NE(loading, nullptr);
	EXPECT_EQ(loading, failed) << "Loading and Failed alike (decision 36)";
	EXPECT_TRUE(
		loading->Vertices.empty() && loading->Indices.empty() && loading->RtVertices.empty()
		&& loading->Sections.empty());
	EXPECT_EQ(loading->Flags, 0u);
	EXPECT_EQ(GetMeshAssetType().GetInfo().Name, MeshTypeName);
	EXPECT_EQ(GetMeshAssetType().GetInfo().TypeVersion, MeshTypeVersion);
	EXPECT_EQ(GetMeshAssetType().GetInfo().Runtime, &GetMeshAssetType());

	CTypeDriver driver;
	const SCookedMeshChunks cooked = MakeCookedMesh(2u, true, 8u);
	const SDriveResult result = Load(driver, cooked.Chunks);
	ASSERT_EQ(result.Finalize, EFinalizeResult::Done) << result.ErrorText.CStr();
	const uint64 cpu = 8u * SVertexBytes + 12u * 4u + 8u * SRtVertexBytes + 2u * CookedMeshSectionBytes;
	const uint64 gpu = 8u * SVertexBytes + 12u * 4u + 8u * SRtVertexBytes;
	EXPECT_EQ(GetMeshAssetType().GetReloadCost(result.Payload), cpu + gpu);
	const SCookedMeshChunks empty = MakeCookedMesh(0u, true, 1u);
	const SDriveResult none = Load(driver, empty.Chunks, 0x53u);
	ASSERT_EQ(none.Finalize, EFinalizeResult::Done) << none.ErrorText.CStr();
	EXPECT_EQ(GetMeshAssetType().GetReloadCost(none.Payload), 0u) << "an empty mesh is never written";
	EXPECT_EQ(GetMeshAssetType().GetReloadCost(nullptr), 0u);
}


// ---------------- The Mesh builder's output (dev builds) ----------------


namespace
{
constexpr FStringLiteral DuckMesh = "/Project/Качка/Duck.gltf#mesh:#flat";

// The mesh-contents part ("vb <h> ib <h> rt <h> sec <h> stats <h>") of MeshKernel-Demo.txt's line for Model.
FString GoldenContents (FStringView Model)
{
	const std::optional<std::vector<uint8>> bytes =
		platform::ReadFileBytes(paths::GetEngineDir() / "Core-Test" / "Assets" / "Golden" / "MeshKernel-Demo.txt");
	if (!bytes)
	{
		return {};
	}
	const FString text =
		FString(FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size())))
			.Replace("\r\n", "\n");
	const FString prefix = FString::Format("{} vertices ", Model);
	for (FStringView rest = text.View(); !rest.IsEmpty();)
	{
		const FStringView line = rest.ConsumeToken('\n');
		if (line.StartsWith(prefix.View()))
		{
			const uint32 vb = line.Find(" vb ");
			return vb != FStringView::NotFound ? FString(line.RightChop(vb + 1u)) : FString();
		}
	}
	return {};
}


class MeshTypeBuilderTest : public test::models::CModelProjectTest
{};
}


TEST_F(MeshTypeBuilderTest, WhatTheMeshBuilderMakesOfDuckDecodesIntoAPayloadWhoseContentsAreItsKernelGoldenLine)
{
	CopyDemo("Models/Duck/Duck.gltf", "Качка/Duck.gltf");
	CopyDemo("Models/Duck/Duck0.bin", "Качка/Duck0.bin");
	CopyDemo("Models/Duck/DuckCM.png", "Качка/DuckCM.png");
	StartRegistry();
	CBuildService& service = MakeService();
	const SAssetId64 meshId = IdOf(DuckMesh);
	FString failure;
	ASSERT_EQ(Build(service, meshId, &failure), EEnsureResult::Ready) << failure.CStr();
	const std::vector<std::vector<uint8>> values = ValuesOf(service, meshId);
	ASSERT_EQ(values.size(), 4u) << "Header, Vertices, Indices, RtVertices";

	FRT_TEST_MEMORY_POOL();
	CTypeDriver driver;
	const SDriveResult result = Load(driver, values);
	ASSERT_EQ(result.Decode, EDecodeResult::Ok) << result.ErrorText.CStr();
	ASSERT_EQ(result.Finalize, EFinalizeResult::Done) << result.ErrorText.CStr();
	const graphics::SMesh& mesh = MeshOf(result);
	SMeshContents contents;
	contents.Vertices = std::span<const uint8>(
		reinterpret_cast<const uint8*>(mesh.Vertices.Data), mesh.Vertices.size() * sizeof(graphics::SVertex));
	contents.Indices =
		std::span<const uint8>(reinterpret_cast<const uint8*>(mesh.Indices.Data), mesh.Indices.size() * sizeof(uint32));
	contents.RtVertices = mesh.RtVertices.AsSpan();
	contents.Sections = mesh.Sections.AsSpan();
	contents.BoundsMin = mesh.BoundsMin;
	contents.BoundsMax = mesh.BoundsMax;
	const FString golden = GoldenContents("/Project/Models/Duck/Duck.gltf");
	ASSERT_FALSE(golden.IsEmpty()) << "MeshKernel-Demo.txt has Duck's line";
	EXPECT_EQ(FormatMeshContentsLine(contents), golden)
		<< "the runtime's decode of the builder's chunks is today's mesh";
}
