// A cooked import's zero GUID names "this asset" (AssetManager-Design §4.5; M9a decision 21; S0 amendment, orchestrator
// decision O20): a model's mesh is {zero GUID, SubId("mesh:#flat")} and its materials {zero GUID, SubId(label)}. The
// streamable manager gives every slot it makes from a catalog the record's persistent id (ICatalog::FindAssetId), and its
// Finalize context resolves {zero GUID, SubId} to {the owner's GUID, SubId} through the alias index for any SubId. Over the
// dev catalog (CRegistryCatalog over a real registry with records and sub-entries), a cooked catalog (CCookedRegistry
// mounted from a description, as CookedRegistryTest writes one) and the fake catalog, with the test model type's
// "import-own <label>" lines (TestAssetTypes.h; the model and mesh types are not on this tip yet). Invariants:
// - FindAssetId answers each record's own id - an asset's {GUID, 0}, a sub-entry's {its asset's GUID, SubId} - and nothing
//   for an unknown id or an alias (ResolveAlias first); a slot the manager makes from the catalog carries that id;
// - an owner's Finalize resolves {zero GUID, SubId(label)} to its own sub-entry's id and FindSlot to that slot, never to
//   another asset's sub-entry of the same label, loaded beside it; a renamed label (the sub-entry keeps its old SubId, an
//   alias {own GUID, SubId(new label)} names it) resolves through the alias index to the canonical id;
// - a label the owner lacks resolves to nothing even while another asset's sub-entry of that label is loaded: the test
//   model takes no slot for it (bDepsSettled false) and still finalizes (R9b's model type fails on a mesh import that names
//   no slot and keeps a null handle for a material one);
// - SubId 0 still resolves to the owner itself.
#include <gtest/gtest.h>

#include <filesystem>
#include <optional>
#include <span>
#include <vector>

#include "TestCommon.h"
#include "Assets/Registry/AssetRegistryTestAccess.h"
#include "Assets/Registry/RegistryTestFixture.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Assets/Runtime/FakeCatalog.h"
#include "Assets/Runtime/TestAssetTypes.h"

#include "Assets/AssetRegistry.h"
#include "Assets/AssetTypes.h"
#include "Assets/Catalog/CookedRegistry.h"
#include "Assets/Catalog/RegistryCatalog.h"
#include "Assets/Cook/CookedRegistryWriter.h"
#include "Assets/Io/LooseChunkSource.h"
#include "Assets/Registry/RegistryDelta.h"
#include "Assets/Runtime/SlotApi.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Targets.h"
#include "Jobs/WorkerPool.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;
using test::CStreamableTestWorld;
using test::SStreamableWorldDesc;


namespace
{
// Two models, each with its own "mesh:#flat" and one material: A's "material:Body" was renamed from "material:Old", so its
// sub-entry keeps the old label's SubId and an alias {A, SubId("material:Body")} names it; B's is "material:Gone", a label A
// imports but does not have. Owners load as the test Model (EAssetTypeIndex::Raw), sub-entries as the test Blob (Texture).
struct SScenario
{
	SGuid A = MakeProvisionalGuid("/Project/Моделі/A.gltf");
	SGuid B = MakeProvisionalGuid("/Project/Моделі/B.gltf");
	uint64 Mesh = MakeSubId("mesh:#flat");
	uint64 Body = MakeSubId("material:Body");   // A's material by its current label: the alias
	uint64 Old = MakeSubId("material:Old");     // ... and by the SubId its sub-entry keeps
	uint64 Gone = MakeSubId("material:Gone");

	[[nodiscard]] SAssetId64 Id (const SGuid& Guid, uint64 SubId = 0u) const { return MakeAssetId64(SAssetId { Guid, SubId }); }
	[[nodiscard]] std::vector<SAssetId> Records () const
	{
		return { { A, 0u }, { A, Mesh }, { A, Old }, { B, 0u }, { B, Mesh }, { B, Gone } };
	}
	[[nodiscard]] static FString TextOf (const SAssetId& Id, const SScenario& S)
	{
		if (Id.SubId != 0u)
		{
			return FString::Format("{} {:016x}", Id.Guid == S.A ? "A" : "B", Id.SubId);
		}
		return Id.Guid == S.A ? FString("model A\nimport-own mesh:#flat\nimport-own material:Body\nimport-own material:Gone")
			: FString("model B\nimport-own mesh:#flat\nimport-own material:Gone");
	}
};

const test::STestModel& ModelOf (HAsset Slot)
{
	return *static_cast<const test::STestModel*>(assets::detail::GetPayload(Slot));
}

/**
 * The scenario over World's manager (whose catalog describes SScenario's records): each record's chunks published, every
 * sub-entry loaded and held, then B, then A. Checks what FindAssetId answers, the slots' ids and what each owner's
 * Finalize resolved its "import-own" lines to.
 */
void RunScenario (CStreamableTestWorld& World, const ICatalog& Catalog, const SScenario& S)
{
	for (const SAssetId& id : S.Records())
	{
		World.AddChunks(MakeAssetId64(id), { SScenario::TextOf(id, S) });
	}

	// What the catalog hands out: each record's own id; nothing for an unknown id or an alias.
	for (const SAssetId& id : S.Records())
	{
		EXPECT_EQ(Catalog.FindAssetId(MakeAssetId64(id)), std::optional<SAssetId>(id)) << id.Guid.ToString().CStr() << " " << id.SubId;
	}
	EXPECT_FALSE(Catalog.FindAssetId(S.Id(S.A, S.Body)).has_value()) << "an alias is not followed";
	EXPECT_EQ(Catalog.ResolveAlias(S.Id(S.A, S.Body)), S.Id(S.A, S.Old)) << "the renamed label's alias";
	EXPECT_FALSE(Catalog.FindAssetId(S.Id(S.A, S.Gone)).has_value()) << "A has no such sub-entry";
	EXPECT_FALSE(Catalog.FindAssetId(SAssetId64 { 0x5E1Fu }).has_value());

	SAssetId64 selfZero;
	World.Types.Model.FinalizeHook = [&] (const SFinalizeContext& Context)
	{
		if (Context.Id == S.Id(S.A))
		{
			selfZero = Context.ResolveId(SAssetId { SGuid {}, 0u });
		}
	};

	const SAssetId64 subs[] = { S.Id(S.A, S.Mesh), S.Id(S.A, S.Old), S.Id(S.B, S.Mesh), S.Id(S.B, S.Gone) };
	CStreamableHandle subHandle = World.Get().Request(std::span<const SAssetId64>(subs), ELoadPriority::High);
	ASSERT_TRUE(subHandle.WaitUntilComplete(10.0));
	ASSERT_FALSE(subHandle.HasFailures());
	const HAsset aMesh = subHandle.GetSlot(0u);
	const HAsset aBody = subHandle.GetSlot(1u);
	const HAsset bMesh = subHandle.GetSlot(2u);
	const HAsset bGone = subHandle.GetSlot(3u);
	EXPECT_NE(aMesh, bMesh);

	const SAssetId64 b = S.Id(S.B);
	CStreamableHandle bHandle = World.Get().Request(std::span<const SAssetId64>(&b, 1u), ELoadPriority::High);
	ASSERT_TRUE(bHandle.WaitUntilComplete(10.0));
	const SAssetId64 a = S.Id(S.A);
	CStreamableHandle aHandle = World.Get().Request(std::span<const SAssetId64>(&a, 1u), ELoadPriority::High);
	ASSERT_TRUE(aHandle.WaitUntilComplete(10.0));
	EXPECT_FALSE(aHandle.HasFailures()) << "the test model finalizes past an import that names nothing";
	const HAsset aSlot = aHandle.GetSlot(0u);
	const HAsset bSlot = bHandle.GetSlot(0u);
	ASSERT_EQ(World.StateOf(aSlot), EAssetState::Ready);
	ASSERT_EQ(World.StateOf(bSlot), EAssetState::Ready);

	// The slots the manager made from the catalog carry their records' ids.
	EXPECT_EQ(World.Table.GetAssetId(aSlot), (SAssetId { S.A, 0u }));
	EXPECT_EQ(World.Table.GetAssetId(bSlot), (SAssetId { S.B, 0u }));
	EXPECT_EQ(World.Table.GetAssetId(aMesh), (SAssetId { S.A, S.Mesh }));
	EXPECT_EQ(World.Table.GetAssetId(aBody), (SAssetId { S.A, S.Old })) << "the sub-entry's own SubId, not its alias's";
	EXPECT_EQ(World.Table.GetAssetId(bGone), (SAssetId { S.B, S.Gone }));

	const test::STestModel& modelA = ModelOf(aSlot);
	EXPECT_EQ(modelA.OwnIds, (std::vector<SAssetId64> { S.Id(S.A, S.Mesh), S.Id(S.A, S.Old), SAssetId64 {} }))
		<< "its own mesh; its renamed material through the alias index; a label it lacks resolves to nothing although B's is loaded";
	EXPECT_EQ(modelA.Deps, (std::vector<HAsset> { aMesh, aBody, HAsset {} })) << "never B's slot of the same label";
	EXPECT_FALSE(modelA.bDepsSettled);
	EXPECT_EQ(selfZero, a) << "SubId 0 is the owner itself, as before";

	const test::STestModel& modelB = ModelOf(bSlot);
	EXPECT_EQ(modelB.OwnIds, (std::vector<SAssetId64> { S.Id(S.B, S.Mesh), S.Id(S.B, S.Gone) }));
	EXPECT_EQ(modelB.Deps, (std::vector<HAsset> { bMesh, bGone }));
	EXPECT_TRUE(modelB.bDepsSettled);
	World.Types.Model.FinalizeHook = nullptr;
}
}


// The dev catalog: a real registry over a scratch project with both models' records and sub-entries committed as the
// registry's own (CommitForTest, as RegistryCatalogTest does), A's material renamed with its alias.
TEST(StreamableSelfImport, AZeroGuidImportResolvesToTheOwnersOwnSubEntryOverTheDevCatalog)
{
	const SScenario s;
	test::rules::CRulesTree tree("Свій імпорт 自身");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	SAssetRegistryDesc registryDesc;
	registryDesc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
	registryDesc.Pool = &pool;
	CAssetRegistry registry(std::move(registryDesc));
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	{
		const reflect::SCoreTypeIds& types = reflect::core_types::Get();
		SRegistryDelta delta;
		const auto addModel = [&] (FStringView Path, const SGuid& Guid, std::vector<SSubEntryDecl> Subs, std::vector<SAssetId> Aliases)
		{
			delta.FileUpserts.push_back(registry_test::MakeFile(Path));
			SRecordUpsert record = registry_test::MakeRecord(Path, types.Model, "Model.Gltf");
			record.Guid = Guid;
			record.AssetType = EAssetTypeIndex::Raw;   // the test Model
			record.SubEntries = std::move(Subs);        // their type's asset type, Texture: the test Blob
			record.Aliases = std::move(Aliases);
			delta.RecordUpserts.push_back(std::move(record));
		};
		addModel("/Project/Моделі/A.gltf", s.A,
			{ SSubEntryDecl { "mesh:#flat", 0u, types.Texture, ERecordFlags::None, {} },
				SSubEntryDecl { "material:Body", s.Old, types.Texture, ERecordFlags::None, {} } },
			{ SAssetId { s.A, s.Body } });
		addModel("/Project/Моделі/B.gltf", s.B,
			{ SSubEntryDecl { "mesh:#flat", 0u, types.Texture, ERecordFlags::None, {} },
				SSubEntryDecl { "material:Gone", 0u, types.Texture, ERecordFlags::None, {} } },
			{});
		SAssetRegistryTestAccess::Commit(registry, std::move(delta));
	}
	{
		CRegistryCatalog catalog(registry);
		ASSERT_TRUE(catalog.Find(s.Id(s.A, s.Mesh)).has_value());
		ASSERT_EQ(catalog.Find(s.Id(s.A, s.Mesh))->AssetType, EAssetTypeIndex::Texture) << "the scenario's sub-entries load as the test Blob";
		ASSERT_EQ(catalog.Find(s.Id(s.A))->AssetType, EAssetTypeIndex::Raw);
		SStreamableWorldDesc desc;
		desc.Catalog = &catalog;
		desc.Name = "SelfImportDev";
		CStreamableTestWorld world(desc);
		RunScenario(world, catalog, s);
		world.ShutDown();
		EXPECT_EQ(world.LeakedSlots, 0u);
	}
	registry.ShutDown();
}

// A cooked catalog: the same records written by WriteCookedRegistry (types remapped by name: frt.Raw and frt.Texture, the
// test Model's and Blob's indices) and mounted; A's renamed label is an ALIASES entry, as the cook writes a live alias.
TEST(StreamableSelfImport, AZeroGuidImportResolvesToTheOwnersOwnSubEntryOverACookedCatalog)
{
	const SScenario s;
	SCookedRegistryDesc cooked;
	cooked.Target = GetCurrentTarget();
	for (const EAssetTypeIndex type : { EAssetTypeIndex::Raw, EAssetTypeIndex::Texture })
	{
		cooked.Types.push_back(*DescribeCookedAssetType(type));
		if (const std::optional<SCookedTypeDesc> reflected = DescribeCookedReflectedType(GetReflectedTypeOf(type)))
		{
			cooked.Types.push_back(*reflected);
		}
	}
	for (const SAssetId& id : s.Records())
	{
		const EAssetTypeIndex type = id.SubId == 0u ? EAssetTypeIndex::Raw : EAssetTypeIndex::Texture;
		SCookedRecordDesc& record = cooked.Records.emplace_back();
		record.Id = id;
		record.AssetType = FString(CAssetTypeRegistry::Get().Get(type).Name);
		const reflect::STypeInfo* info = reflect::CTypeRegistry::Get().Get(GetReflectedTypeOf(type));
		record.Type = info != nullptr ? FString(info->Name) : FString();
		record.DebugName = FString::Format("{}#{:016x}", id.Guid == s.A ? "/Project/A.gltf" : "/Project/B.gltf", id.SubId);
		const FString header = SScenario::TextOf(id, s);
		record.Chunks.push_back(SCookedChunkDesc { EIoChunkKind::Header, EChunkCodec::None, 0u, header.Len(), header.Len(),
			hash::HashContent(header.View().AsBytes()) });
	}
	cooked.Aliases.emplace_back(s.Id(s.A, s.Body), s.Id(s.A, s.Old));
	std::vector<uint8> bytes;
	FString error;
	ASSERT_TRUE(WriteCookedRegistry(cooked, bytes, nullptr, &error)) << error.CStr();
	CCookedRegistry catalog;
	SCookedMountOptions options;
	options.Target = GetCurrentTarget();
	SDiagnostic mountError;
	ASSERT_TRUE(catalog.MountBytes(std::move(bytes), options, "self-import.bin", &mountError)) << mountError.Message.CStr();
	ASSERT_EQ(catalog.Find(s.Id(s.A))->AssetType, EAssetTypeIndex::Raw);
	ASSERT_EQ(catalog.Find(s.Id(s.B, s.Gone))->AssetType, EAssetTypeIndex::Texture);

	SStreamableWorldDesc desc;
	desc.Catalog = &catalog;
	desc.Name = "SelfImportCooked";
	CStreamableTestWorld world(desc);
	RunScenario(world, catalog, s);
	world.ShutDown();
	EXPECT_EQ(world.LeakedSlots, 0u);
}

// The fake catalog: records added by their SAssetId hand it out, and the renamed label is an alias; a record added by its
// id64 alone has none to hand out (FindAssetId nullopt), so its slot carries no id and a zero GUID with a SubId resolves
// to nothing under it, as before the amendment.
TEST(StreamableSelfImport, AZeroGuidImportResolvesToTheOwnersOwnSubEntryOverTheFakeCatalog)
{
	const SScenario s;
	CStreamableTestWorld world(SStreamableWorldDesc { .Name = "SelfImportFake" });
	for (const SAssetId& id : s.Records())
	{
		world.Catalog.Add(id, id.SubId == 0u ? test::STestAssetTypes::ModelIndex : test::STestAssetTypes::BlobIndex);
	}
	world.Catalog.AddAlias(s.Id(s.A, s.Body), s.Id(s.A, s.Old));
	RunScenario(world, world.Catalog, s);

	// An owner whose record names no persistent id: its slot has none, and its own-label import finds nothing.
	const SGuid anonymous = MakeDerivedGuid(SGuid {}, "self-import-test", "anonymous");
	const SAssetId64 owner = MakeAssetId64(SAssetId { anonymous, 0u });
	world.AddAsset(owner, test::STestAssetTypes::ModelIndex, { "model C\nimport-own mesh:#flat" });
	world.AddAsset(MakeAssetId64(SAssetId { anonymous, s.Mesh }), test::STestAssetTypes::BlobIndex, { "C mesh" });
	EXPECT_FALSE(world.Catalog.FindAssetId(owner).has_value());
	const SAssetId64 mesh = MakeAssetId64(SAssetId { anonymous, s.Mesh });
	CStreamableHandle meshHandle = world.Get().Request(std::span<const SAssetId64>(&mesh, 1u), ELoadPriority::High);
	ASSERT_TRUE(meshHandle.WaitUntilComplete(10.0));
	CStreamableHandle handle = world.Get().Request(std::span<const SAssetId64>(&owner, 1u), ELoadPriority::High);
	ASSERT_TRUE(handle.WaitUntilComplete(10.0));
	const HAsset slot = handle.GetSlot(0u);
	EXPECT_FALSE(world.Table.GetAssetId(slot).IsValid());
	EXPECT_EQ(ModelOf(slot).OwnIds, std::vector<SAssetId64> { SAssetId64 {} });
	EXPECT_EQ(ModelOf(slot).Deps, std::vector<HAsset> { HAsset {} });
}
