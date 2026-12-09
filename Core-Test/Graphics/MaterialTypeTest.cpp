// The material asset type and the GPU scene's material entries (Assets/Types/MaterialType.h, Graphics/Render/Scene/GpuScene.h;
// AssetManager-Design §14.1, §8.9; M7 decisions 3, 10, 24; M8 decisions 8, 10-14, 16, 18, 28; M9a decisions 4, 5, 31-33,
// 35; pieces R7a, then R9b, which replaced MaterialBridgeTest: the bridge went with module ABI 10). Invariants:
// - the payload is the material (decision 35): two requests of one material share one slot and one payload, and what the
//   asset leaves undecided holds SMaterial{}'s values (decision 5: no caller default reaches a payload);
// - a reload swaps in a new payload recomputed from scratch (decision 33): the same slot, ContentVersion + 1, a leaf the asset
//   no longer decides back at SMaterial{}'s value;
// - a decided texture is the payload's canonical id (M8 decision 11, M9a decision 4: an alias's import resolves to its
//   canonical id, one the catalog does not know keeps its authored id), a decided null names none, and the base colour flag
//   is set exactly when the base colour id has a record;
// - the Loading and Failed placeholder is one engine-owned SMaterial whose GPU table row equals the GPU scene's slot 0, with
//   no texture; a handle to a material whose build fails holds it, with one LOAD001 line naming the referrer chain, and the
//   material façade's handle is that slot (decision 5);
// - the GPU scene keys a material entry by its slot (decision 31): a reload refreshes the entry in place, its row index kept
//   and HasMaterialVersionChanged set, and another material has a row of its own (dev builds, not Headless, as below);
// - the GPU scene's regression check (CGpuScene::CheckMaterialEntries, M7 decision 24; dev builds) compares the entries the
//   checked Update drew and counts the others as undrawn: a material no longer drawn that reloads leaves it clean, and a
//   drawn material with a wrong table row fails it (not in Headless, which has no GPU scene);
// - the GPU scene's texture claims (M8 decisions 10, 12, 13, M9a decision 32; dev builds, not Headless; over the streamable
//   manager's test world - cooked materials and textures, the real frt.Material and frt.Texture loaders - and the GpuTextures
//   pool on the fake device): every texture slot claims the id its payload holds, in its slot's space; an entry re-claimed
//   across 10 reloads alternating its albedo holds exactly one request per claimed slot, each claimed texture slot's public
//   ref count equals the entries claiming it, and each superseded slot goes Cached; once published, the row's index is the
//   pool's SRV, CheckTextureClaims finds every drawn entry current and a spoiled row stale, and a claim whose request names
//   another texture or that holds none stale; a slot with no claim answers no SRV and white; an entry undrawn for 600
//   Updates releases its claims (Cached), and drawn again takes the same id silently, its row unchanged; drawn again while
//   the pool is over budget, its claim is held (no slot, no SRV, not stale) and once admitted takes its request's slot, and
//   its row the published texture's SRV (decision 8); a texture published in another space than its slot's logs MIG002
//   once per (texture, slot space) (decision 28); a claimed texture whose load fails before the pool sees it shows the
//   generated checker in its row from the frame it fails, with one line per claiming material and slot (decision 18); a
//   manager set again after the renderer's detach, holding textures the released pool backed, is named in one error line
//   (S1 row 38), and the first attach names nothing; through the real registry, a material document's texture is claimed
//   by its id, builds, loads and publishes into the row.
// The asset type's cases run in every configuration over the streamable manager's test world; the stage's need the dev
// pipeline.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <thread>
#include <unordered_map>
#include <vector>

#include "Assets/Runtime/BoundedWaits.h"
#include "Assets/Runtime/FakeCatalog.h"
#include "Graphics/MaterialStageWorld.h"
#include "Log/LogCapture.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRef.h"
#include "Assets/Runtime/AssetPtr.h"
#include "Assets/Runtime/AssetType.h"
#include "Assets/Runtime/CpuDataPool.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Types/CookedContainer.h"
#include "Assets/Types/MaterialType.h"
#include "Graphics/Render/Material.h"
#include "Graphics/Render/MaterialData.h"
#include "Memory/MemoryPool.h"
#include "Reflect/CookedWriter.h"
#include "Reflect/TypeRegistry.h"

#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)
#include <optional>

#include "Assets/Runtime/FakeIoBackend.h"
#include "Graphics/FakeTextureDevice.h"
#include "Graphics/GpuSceneTestAccess.h"

#include "Assets/Manager/AssetManager.h"
#include "Assets/Types/TextureType.h"
#include "Graphics/Render/RenderContext.h"
#include "Graphics/Render/RHI/RHIConstants.h"
#include "Graphics/Render/Scene/GpuScene.h"
#include "Platform/IoBackend.h"
#endif

using namespace frt;
using namespace frt::graphics;


namespace
{
constexpr FStringLiteral GuidA = "a07c8f7e4a5b4c1d9e2f3a4b5c6d7e01";
constexpr FStringLiteral GuidB = "a07c8f7e4a5b4c1d9e2f3a4b5c6d7e02";
constexpr FStringLiteral GuidNowhere = "a07c8f7e4a5b4c1d9e2f3a4b5c6d7eff";
constexpr double MaterialWaitSeconds = 10.0;

// The GPU table row's values a material gives (CGpuScene::WriteMaterialData, texture indices aside), and the GPU scene's
// slot 0 (CGpuScene::Update: the neutral grey dielectric), as the check of the Failed placeholder compares them.
struct SMaterialRow
{
	float BaseColor[4] = {};
	float Emissive[3] = {};
	float AlphaCutoff = 0.0f;
	float Metallic = 0.0f;
	float Roughness = 0.0f;
	float NormalScale = 0.0f;
	float SpecularFactor = 0.0f;
	uint32 Flags = 0u;
	float Ior = 0.0f;
	float Transmission = 0.0f;

	bool operator== (const SMaterialRow&) const = default;
};

SMaterialRow RowOf (const SMaterial& Material)
{
	SMaterialRow row;
	row.BaseColor[0] = Material.DiffuseAlbedo.R;
	row.BaseColor[1] = Material.DiffuseAlbedo.G;
	row.BaseColor[2] = Material.DiffuseAlbedo.B;
	row.BaseColor[3] = Material.DiffuseAlbedo.A;
	const float e = Material.IsEmissive() ? Material.EmissiveIntensity : 0.0f;
	row.Emissive[0] = Material.Emissive.R * e;
	row.Emissive[1] = Material.Emissive.G * e;
	row.Emissive[2] = Material.Emissive.B * e;
	row.AlphaCutoff = Material.AlphaCutoff;
	row.Metallic = Material.Metallic;
	row.Roughness = Material.Roughness;
	row.NormalScale = Material.NormalScale;
	row.SpecularFactor = Material.SpecularFactor;
	row.Flags = (Material.AlphaMode == EAlphaMode::Mask ? 1u : 0u) | (Material.AlphaMode == EAlphaMode::Blend ? 2u : 0u)
		| (Material.bDoubleSided ? 4u : 0u);
	row.Ior = Material.Ior;
	row.Transmission = Material.Transmission;
	return row;
}

SMaterialRow SlotZeroRow ()
{
	SMaterialRow row;
	row.BaseColor[0] = row.BaseColor[1] = row.BaseColor[2] = 0.8f;
	row.BaseColor[3] = 1.0f;
	row.Roughness = 0.6f;
	row.NormalScale = 1.0f;
	row.SpecularFactor = 1.0f;
	row.AlphaCutoff = 0.5f;
	row.Ior = 1.5f;
	return row;
}

bool HasNoTexture (const SMaterial& Material)
{
	return Material.BaseColorTexture.IsNull() && Material.NormalTexture.IsNull() && Material.MetallicRoughnessTexture.IsNull()
		&& Material.EmissiveTexture.IsNull() && Material.OcclusionTexture.IsNull();
}

/**
 * A cooked frt.Material Header chunk as the Material builder writes one (Graphics/Render/MaterialData.h's layout): the
 * present mask Mask, then Data's cooked stream, each non-null texture reference an import naming its id's GUID (Guids:
 * id64 -> GUID; the test textures' are test::TestGuid's), which Finalize resolves to the canonical id through the catalog
 * (decision 22). As text, the test world's chunk form.
 */
FString MakeMaterialChunk (const SMaterialData& Data, uint64 Mask, const std::unordered_map<uint64, assets::SGuid>& Guids)
{
	struct SImports
	{
		std::vector<assets::SCookedImport> Table;
		const std::unordered_map<uint64, assets::SGuid>* Guids = nullptr;
	};
	SImports imports;
	imports.Guids = &Guids;
	reflect::cooked::SReferenceSink sink;
	sink.User = &imports;
	sink.ImportIndex = [] (void* User, assets::SAssetId64 Target, assets::EDepFlags) -> uint32
	{
		SImports& self = *static_cast<SImports*>(User);
		const auto it = self.Guids->find(Target.Value);
		const assets::SCookedImport import { it != self.Guids->end() ? it->second : assets::SGuid {}, 0u };
		const auto found = std::find(self.Table.begin(), self.Table.end(), import);
		if (found != self.Table.end())
		{
			return static_cast<uint32>(found - self.Table.begin());
		}
		self.Table.push_back(import);
		return static_cast<uint32>(self.Table.size() - 1u);
	};
	const reflect::CTypeRegistry& registry = reflect::CTypeRegistry::Get();
	const reflect::TypeId type = reflect::core_types::Get().Material;
	const reflect::STypeInfo* const info = registry.Get(type);
	if (info == nullptr)
	{
		ADD_FAILURE() << "frt.Material's data type is not registered";
		return {};
	}
	std::vector<uint8> payload(8u);
	for (uint32 i = 0u; i < 8u; ++i)
	{
		payload[i] = static_cast<uint8>(Mask >> (8u * i));
	}
	EXPECT_TRUE(reflect::cooked::WriteValue(registry, type, &Data, reflect::cooked::EVariant::Cook, sink, payload));
	assets::SCookedDataHeader header;
	header.TypeVersion = MaterialTypeVersion;
	header.TypeId = assets::GetCookedTypeId(info->Name);
	header.SchemaHash = assets::GetCookedHashPrefix(info->Schema.SchemaHashCook);
	std::vector<uint8> chunk;
	assets::WriteCookedDataChunk(header, imports.Table, payload, chunk);
	return FString(FStringView(reinterpret_cast<const char*>(chunk.data()), chunk.size()));
}

SMaterialData FactorsOf (float Roughness, float Metallic)
{
	SMaterialData data;
	data.Roughness = Roughness;
	data.Metallic = Metallic;
	return data;
}

constexpr uint64 FactorsMask = (uint64 { 1u } << static_cast<uint32>(EMaterialLeaf::Roughness))
	| (uint64 { 1u } << static_cast<uint32>(EMaterialLeaf::Metallic));

/**
 * Cooked materials over the streamable manager's test world (Assets/Runtime/FakeCatalog.h) with frt.Material registered:
 * SetMaterial publishes a material's Header chunk and loads it (the first time) or reloads it (a changed record, as a build
 * would publish one), and answers its slot, held by the world until it goes. The textures a material names are records the
 * test adds (AddTextureRecord) or only GUIDs (TextureRef: an id with no record).
 */
class CMaterialWorld
{
public:
	// Material: the frt.Material type it registers (the engine's by default).
	explicit CMaterialWorld (FStringView Name = "Materials", const assets::IAssetType& Material = assets::GetMaterialAssetType())
		: World(MakeDesc(Name))
	{
		MaterialIndex = World.Types.Registry.Register(Material.GetInfo());
	}

	~CMaterialWorld ()
	{
		Materials.clear();
	}

	CMaterialWorld (const CMaterialWorld&) = delete;
	CMaterialWorld& operator= (const CMaterialWorld&) = delete;

	// Texture N's id (test::TestId) with its GUID known to the chunks, and no record.
	assets::SAssetId64 TextureRef (uint32 N)
	{
		const assets::SAssetId64 id = test::TestId(N);
		Guids[id.Value] = test::TestGuid(N);
		return id;
	}

	// Texture N's id with a record (an frt.Texture's index when one is registered, else Raw's: only the record counts here).
	assets::SAssetId64 AddTextureRecord (uint32 N)
	{
		const assets::SAssetId64 id = TextureRef(N);
		World.Catalog.Add(id, TextureIndex != assets::EAssetTypeIndex::Invalid ? TextureIndex : assets::EAssetTypeIndex::Raw);
		return id;
	}

	/**
	 * Material N with Data's leaves Mask decides: published and loaded (Ready) the first time, published again and reloaded
	 * (ContentVersion + 1) after. Its slot; invalid when it did not get there within MaterialWaitSeconds.
	 */
	assets::HAsset SetMaterial (uint32 N, const SMaterialData& Data, uint64 Mask)
	{
		const assets::SAssetId64 id = test::TestId(N);
		const FString chunk = MakeMaterialChunk(Data, Mask, Guids);
		const auto it = Materials.find(id.Value);
		if (it == Materials.end())
		{
			World.AddAsset(id, MaterialIndex, { chunk }, assets::EChunkCodec::None, reflect::core_types::Get().Material);
			assets::CStreamableHandle& handle = Materials[id.Value];
			handle = World.Get().Request(std::span<const assets::SAssetId64>(&id, 1u), assets::ELoadPriority::Normal);
			return PumpUntil([&] { return handle.IsComplete(); }) && World.StateOf(handle.GetSlot(0u)) == assets::EAssetState::Ready ? handle.GetSlot(0u)
				: assets::HAsset {};
		}
		const assets::HAsset slot = it->second.GetSlot(0u);
		const uint32 version = World.Table.GetContentVersion(slot);
		World.SetChunks(id, { chunk });
		World.Republish(id);
		World.Catalog.MarkChanged(id);
		return PumpUntil([&] { return World.Table.GetContentVersion(slot) > version; }) ? slot : assets::HAsset {};
	}

	// Material N deciding only its albedo texture (null: decides none).
	assets::HAsset SetAlbedo (uint32 N, assets::SAssetId64 Albedo)
	{
		SMaterialData data;
		data.Albedo.Texture.Id = Albedo;
		return SetMaterial(N, data, GetMaterialLeafBit(EMaterialLeaf::AlbedoTexture));
	}

	[[nodiscard]] const SMaterial& PayloadOf (assets::HAsset Slot) const
	{
		return *static_cast<const SMaterial*>(World.Table.GetPayload(Slot));
	}

	[[nodiscard]] uint32 VersionOf (assets::HAsset Slot) const { return World.Table.GetContentVersion(Slot); }

	// Pumps (and OnFrame, a host's per-frame work) until Done holds; false after MaterialWaitSeconds.
	bool PumpUntil (TFunctionRef<bool ()> Done)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(MaterialWaitSeconds);
		while (!Done())
		{
			if (std::chrono::steady_clock::now() > deadline)
			{
				return false;
			}
			World.Pump();
			std::this_thread::yield();
		}
		return true;
	}

	static test::SStreamableWorldDesc MakeDesc (FStringView Name)
	{
		test::SStreamableWorldDesc desc;
		desc.Name = Name;
		return desc;
	}

	test::CStreamableTestWorld World;
	assets::EAssetTypeIndex MaterialIndex = assets::EAssetTypeIndex::Invalid;
	assets::EAssetTypeIndex TextureIndex = assets::EAssetTypeIndex::Invalid;
	std::unordered_map<uint64, assets::SGuid> Guids;
	std::unordered_map<uint64, assets::CStreamableHandle> Materials;
};

/**
 * The engine's frt.Material type, measuring what each of its Finalize calls allocates on the TLSF pool - the window the
 * streamable manager measures around the call for the CPU charge's TLSF part (§8.7) - and forwarding everything else.
 */
class CTlsfMeasuringMaterialType final : public assets::IAssetType
{
public:
	CTlsfMeasuringMaterialType ()
		: Inner(assets::GetMaterialAssetType()), Info(Inner.GetInfo())
	{
		Info.Runtime = this;
	}

	int64 TlsfDelta = 0;   // the last Finalize call's
	uint32 Finalizes = 0u;

	[[nodiscard]] const assets::SAssetTypeInfo& GetInfo () const override { return Info; }
	assets::EDecodeResult Decode (const assets::SDecodeInput& In, assets::SDecodeOutput& Out) const override { return Inner.Decode(In, Out); }
	assets::EFinalizeResult Finalize (assets::SFinalizeContext& Context, assets::SDecodeOutput&& In, void*& InOutPayload) const override
	{
		const memory::CMemoryPool& pool = *memory::CMemoryPool::GetPrimaryInstance();
		const uint64 before = pool.GetAllocatedBytes();
		const assets::EFinalizeResult result = Inner.Finalize(Context, std::move(In), InOutPayload);
		auto& self = const_cast<CTlsfMeasuringMaterialType&>(*this);
		self.TlsfDelta = static_cast<int64>(pool.GetAllocatedBytes()) - static_cast<int64>(before);
		++self.Finalizes;
		return result;
	}
	void Unload (void* Payload, assets::SUnloadContext& Context) const override { Inner.Unload(Payload, Context); }
	[[nodiscard]] const void* GetPlaceholder (assets::EPlaceholder Kind, reflect::TypeId Type, reflect::TypeId RowType) const override
	{
		return Inner.GetPlaceholder(Kind, Type, RowType);
	}
	[[nodiscard]] assets::IResidencyPool* GetPool () const override { return Inner.GetPool(); }
	[[nodiscard]] uint64 GetReloadCost (const void* Payload) const override { return Inner.GetReloadCost(Payload); }

private:
	const assets::IAssetType& Inner;
	assets::SAssetTypeInfo Info;
};
}


// Decision 35: one slot per material id, its payload the SMaterial every holder reads; decision 5: what the asset does not
// decide is SMaterial{}'s.
TEST(MaterialTypeTest, OneSlotPerIdAndItsPayloadIsTheMaterialOverSMaterialDefaults)
{
	FRT_TEST_MEMORY_POOL();
	CMaterialWorld world("Матеріал 材质 слот");
	const assets::HAsset slot = world.SetMaterial(1u, FactorsOf(0.25f, 0.75f), FactorsMask);
	ASSERT_TRUE(slot.IsValid());
	const assets::SAssetId64 id = test::TestId(1u);
	assets::CStreamableHandle again = world.World.Get().Request(std::span<const assets::SAssetId64>(&id, 1u), assets::ELoadPriority::Normal);
	ASSERT_TRUE(world.PumpUntil([&] { return again.IsComplete(); }));
	EXPECT_EQ(again.GetSlot(0u), slot) << "one slot per id";
	const SMaterial& material = world.PayloadOf(slot);
	EXPECT_EQ(material.Roughness, 0.25f);
	EXPECT_EQ(material.Metallic, 0.75f);
	SMaterial expected;
	expected.Roughness = 0.25f;
	expected.Metallic = 0.75f;
	EXPECT_EQ(RowOf(material), RowOf(expected)) << "every undecided field SMaterial{}'s";
	EXPECT_TRUE(HasNoTexture(material));
	EXPECT_FALSE(material.Flags.HasFlag(EMaterialFlags::UseBaseColorTexture));
	const assets::TAssetPtr<SMaterial> handle = assets::TAssetPtr<SMaterial>::FromSlot(slot);
	EXPECT_EQ(handle.Get(), &material) << "a handle reads the slot's payload";
}

// Decision 33: a reload is a payload swap - the same slot, ContentVersion + 1, a new SMaterial made from scratch, so a leaf
// the reloaded asset no longer decides (a key deleted from its file) is SMaterial{}'s again.
TEST(MaterialTypeTest, AReloadSwapsInAPayloadRecomputedFromScratch)
{
	FRT_TEST_MEMORY_POOL();
	CMaterialWorld world("Матеріал 材质 перезавантаження");
	SMaterialData data;
	data.Roughness = 0.25f;
	data.Specular.Ior = 1.33f;
	const assets::HAsset slot = world.SetMaterial(1u, data,
		GetMaterialLeafBit(EMaterialLeaf::Roughness) | GetMaterialLeafBit(EMaterialLeaf::SpecularIor));
	ASSERT_TRUE(slot.IsValid());
	const assets::TAssetPtr<SMaterial> handle = assets::TAssetPtr<SMaterial>::FromSlot(slot);
	EXPECT_EQ(handle->Roughness, 0.25f);
	EXPECT_EQ(handle->Ior, 1.33f);
	const uint32 version = world.VersionOf(slot);

	// The roughness key deleted from the file: the reload decides only the IOR.
	ASSERT_EQ(world.SetMaterial(1u, data, GetMaterialLeafBit(EMaterialLeaf::SpecularIor)), slot) << "the same slot";
	EXPECT_EQ(world.VersionOf(slot), version + 1u) << "one swap";
	EXPECT_EQ(handle->Roughness, SMaterial {}.Roughness) << "a deleted key falls back to SMaterial{}'s value";
	EXPECT_EQ(handle->Ior, 1.33f);
	EXPECT_EQ(handle.GetSlot(), slot) << "a handle follows the swap";
}

// §8.7, AssetType.h's SDecodeOutput contract (cross-piece review G4-7): a slot's CPU charge is the TLSF delta its Finalize
// calls allocate plus the CAssetHeap bytes its payload keeps. A material's payload is one TLSF allocation, and its Finalize
// frees the decoded block, so its charge is its TLSF delta alone - after a load and after a reload's swap. Seen failing
// before the fix: Decode's ResidentBytes charged sizeof(SMaterial) on top of the delta.
TEST(MaterialTypeTest, AMaterialsCpuChargeIsItsTlsfDeltaAlone)
{
	FRT_TEST_MEMORY_POOL();
	CTlsfMeasuringMaterialType measuring;
	CMaterialWorld world("Матеріал 材质 заряд", measuring);
	const assets::HAsset slot = world.SetMaterial(1u, FactorsOf(0.25f, 0.75f), FactorsMask);
	ASSERT_TRUE(slot.IsValid());
	ASSERT_EQ(measuring.Finalizes, 1u);
	EXPECT_GE(measuring.TlsfDelta, static_cast<int64>(sizeof(SMaterial))) << "the payload is a TLSF allocation";
	EXPECT_EQ(world.World.Table.GetResidentBytes(slot, assets::CpuDataPoolColumn), static_cast<uint64>(measuring.TlsfDelta));

	ASSERT_EQ(world.SetMaterial(1u, FactorsOf(0.5f, 0.25f), FactorsMask), slot);
	ASSERT_EQ(measuring.Finalizes, 2u);
	EXPECT_EQ(world.World.Table.GetResidentBytes(slot, assets::CpuDataPoolColumn), static_cast<uint64>(measuring.TlsfDelta))
		<< "the swapped-in payload's charge";
}

// Decision 5 (cross-piece review G4-9): the transient a missing material renders (MakeTransientMaterialChunk) keeps a
// default's texture named by a retired id - the id resolves through the catalog's alias index first, since
// ICatalog::FindAssetId takes canonical ids only - and names the canonical one, as a cooked document's import resolves to it
// (decision 22). Seen failing before the fix: the base colour texture was dropped.
TEST(MaterialTypeTest, ATransientMaterialKeepsADefaultTextureNamedByARetiredId)
{
	FRT_TEST_MEMORY_POOL();
	CMaterialWorld world("Матеріал 材质 псевдонім");
	const assets::SAssetId64 canonical = test::TestId(201u);
	world.World.Catalog.Add(assets::SAssetId { test::TestGuid(201u), 0u }, assets::EAssetTypeIndex::Raw);
	const assets::SAssetId64 retired = test::TestId(202u);
	world.World.Catalog.AddAlias(retired, canonical);
	SMaterial fallback;
	fallback.Roughness = 0.4f;
	fallback.BaseColorTexture.Id = retired;
	fallback.NormalTexture.Id = canonical;
	const assets::SAssetHeapBlock chunk = assets::MakeTransientMaterialChunk(fallback, &world.World.Catalog);
	ASSERT_TRUE(chunk.IsValid());
	assets::CStreamableHandle transient = world.World.Engine().RegisterTransient(assets::SDerivedIdentity { "Test.MaterialDefault", 1u },
		world.MaterialIndex, reflect::core_types::Get().Material, std::span<const assets::SAssetHeapBlock>(&chunk, 1u), {},
		assets::ETransientPublish::Now);
	ASSERT_TRUE(transient.IsComplete());
	const assets::HAsset slot = transient.GetSlot(0u);
	ASSERT_EQ(world.World.StateOf(slot), assets::EAssetState::Ready);
	const SMaterial& material = world.PayloadOf(slot);
	EXPECT_EQ(material.Roughness, 0.4f);
	EXPECT_EQ(material.BaseColorTexture.Id, canonical) << "the retired id's texture, named by its canonical id";
	EXPECT_EQ(material.NormalTexture.Id, canonical);
	EXPECT_TRUE(material.Flags.HasFlag(EMaterialFlags::UseBaseColorTexture)) << "the base colour id has a record";
	transient.Release();
}

// M8 decision 11, M9a decision 4: a decided texture is the payload's canonical id - an alias's import resolves to the
// canonical record, an id the catalog does not know keeps its authored id - a decided null names none, an undecided one is
// null too (SMaterial{}'s), and the base colour flag asks whether the base colour id has a record.
TEST(MaterialTypeTest, DecidedTexturesAreThePayloadsCanonicalIdsAndTheBaseColorFlagAsksForARecord)
{
	FRT_TEST_MEMORY_POOL();
	CMaterialWorld world("Матеріал 材质 текстури");
	const assets::SAssetId64 albedo = world.AddTextureRecord(101u);
	const assets::SAssetId64 renamed = world.TextureRef(102u);
	const assets::SAssetId64 canonical = world.AddTextureRecord(103u);
	world.World.Catalog.AddAlias(renamed, canonical);
	const assets::SAssetId64 unknown = world.TextureRef(104u);

	SMaterialData data;
	data.Albedo.Texture.Id = albedo;
	data.Emissive.Texture.Id = renamed;
	data.Normal.Texture.Id = unknown;
	const uint64 mask = GetMaterialLeafBit(EMaterialLeaf::AlbedoTexture) | GetMaterialLeafBit(EMaterialLeaf::EmissiveTexture)
		| GetMaterialLeafBit(EMaterialLeaf::NormalTexture) | GetMaterialLeafBit(EMaterialLeaf::MetallicRoughnessTexture);
	const assets::HAsset slot = world.SetMaterial(1u, data, mask);
	ASSERT_TRUE(slot.IsValid());
	const SMaterial& material = world.PayloadOf(slot);
	EXPECT_EQ(material.BaseColorTexture.Id, albedo);
	EXPECT_EQ(material.EmissiveTexture.Id, canonical) << "an alias's import: the canonical id (decision 22)";
	EXPECT_EQ(material.NormalTexture.Id, unknown) << "an id with no record keeps its authored id";
	EXPECT_TRUE(material.MetallicRoughnessTexture.IsNull()) << "a decided null";
	EXPECT_TRUE(material.OcclusionTexture.IsNull()) << "undecided: SMaterial{}'s null";
	EXPECT_TRUE(material.Flags.HasFlag(EMaterialFlags::UseBaseColorTexture)) << "the base colour id has a record";

	// The base colour id without a record: no texture resolves, so no flag (the factors render).
	SMaterialData missing;
	missing.Albedo.Texture.Id = world.TextureRef(105u);
	const assets::HAsset other = world.SetMaterial(2u, missing, GetMaterialLeafBit(EMaterialLeaf::AlbedoTexture));
	ASSERT_TRUE(other.IsValid());
	EXPECT_EQ(world.PayloadOf(other).BaseColorTexture.Id, test::TestId(105u));
	EXPECT_FALSE(world.PayloadOf(other).Flags.HasFlag(EMaterialFlags::UseBaseColorTexture));

	// A decided null over a reload of the first: no texture, no flag.
	ASSERT_EQ(world.SetMaterial(1u, SMaterialData {}, GetMaterialLeafBit(EMaterialLeaf::AlbedoTexture)), slot);
	EXPECT_TRUE(world.PayloadOf(slot).BaseColorTexture.IsNull());
	EXPECT_FALSE(world.PayloadOf(slot).Flags.HasFlag(EMaterialFlags::UseBaseColorTexture));
}

TEST(MaterialTypeTest, ThePlaceholderOfAMaterialSlotHasTheGpuScenesSlotZeroRow)
{
	FRT_TEST_MEMORY_POOL();
	const assets::IAssetType& type = assets::GetMaterialAssetType();
	const auto* loading = static_cast<const SMaterial*>(type.GetPlaceholder(assets::EPlaceholder::Loading, reflect::core_types::Get().Material,
		reflect::InvalidTypeId));
	const auto* failed = static_cast<const SMaterial*>(type.GetPlaceholder(assets::EPlaceholder::Failed, reflect::core_types::Get().Material,
		reflect::InvalidTypeId));
	ASSERT_NE(loading, nullptr);
	EXPECT_EQ(loading, failed) << "one engine-owned placeholder serves Loading and Failed";
	EXPECT_EQ(RowOf(*failed), SlotZeroRow());
	EXPECT_TRUE(HasNoTexture(*failed)) << "no texture, as slot 0 has none";
	EXPECT_NE(RowOf(SMaterial {}), SlotZeroRow()) << "the check can fail: SMaterial{}'s row is not slot 0's";
}


// The GPU scene is not compiled into Headless Core (Premake/Projects/core.lua).
#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)

namespace
{
uint32 CountLines (const test::CLogCapture& Capture, FStringView Text)
{
	return static_cast<uint32>(std::count_if(Capture.GetEntries().begin(), Capture.GetEntries().end(),
		[&] (const test::CLogCapture::SEntry& Entry) { return Entry.Line.Contains(Text); }));
}

FString DescribeLines (const test::CLogCapture& Capture)
{
	FString text;
	for (const test::CLogCapture::SEntry& entry : Capture.GetEntries())
	{
		text += entry.Line;
	}
	return text;
}

/**
 * The GPU scene as the renderer attaches it (M8 decisions 5, 10), over a material world (cooked materials in the streamable
 * manager's test world) with frt.Texture registered too: the scene's GpuTextures pool on the fake device registered with
 * the manager, attached to its dispatcher and installed; an asset manager over the world's catalog set on the scene
 * (Attach). Frame() is one engine frame: the full Pump, the GPU tick, then the scene's material work for the drawn material
 * slots (CGpuSceneTestAccess::Update). Detach() is the renderer's detach: the claims dropped, the drain, the pump until
 * idle, unregistered, released; the destructor detaches when attached.
 */
class CClaimWorld
{
public:
	CClaimWorld ()
		: Materials("Claims")
	{
		Materials.TextureIndex = World().Types.Registry.Register(assets::GetTextureAssetType().GetInfo());
		test::CGpuSceneTestAccess::InitTextures(Scene, Device);
		Render.ExternalWaits = &Waits;
		assets::SAssetManagerDesc front;
		front.Catalog = &World().Catalog;
		front.Streamable = &World().Get();
		Assets = std::make_unique<assets::CAssetManager>(front);
		Attach();
	}

	~CClaimWorld ()
	{
		Detach();
		Materials.Materials.clear();
		Assets.reset();
	}

	CClaimWorld (const CClaimWorld&) = delete;
	CClaimWorld& operator= (const CClaimWorld&) = delete;

	[[nodiscard]] test::CStreamableTestWorld& World () { return Materials.World; }
	[[nodiscard]] assets::CStreamableManager::CEngineAccess Engine () { return test::CStreamableTestAccess::Engine(World().Get()); }

	// As CRenderer::AttachAssets attaches a manager: the pool registered, the device and the dispatcher given, the pool
	// installed, the manager set on the scene.
	void Attach ()
	{
		Engine().RegisterPool(Scene.GetTextures());
		Engine().AttachGpuDevice(&DeviceToken);
		Scene.GetTextures().Attach(Engine().GetIoDispatcher(), assets::SGpuResidencyDesc {});
		Installed.emplace(Scene.GetTextures());
		Scene.SetAssets(Assets.get());
		bAttached = true;
	}

	// As CRenderer::AttachAssets(nullptr) detaches (M8 decision 16); nothing when not attached.
	void Detach ()
	{
		if (!bAttached)
		{
			return;
		}
		bAttached = false;
		Scene.ReleaseAssetClaims();
		Scene.SetAssets(nullptr);
		(void)Scene.GetTextures().DrainForDetach(MaterialWaitSeconds);
		(void)World().Get().PumpUntil([&] { return World().Get().IsIdle(); }, MaterialWaitSeconds, assets::EPumpScope::Frame);
		Engine().UnregisterPool(Scene.GetTextures());
		Installed.reset();
		Scene.GetTextures().ReleaseAll();
		Engine().AttachGpuDevice(nullptr);
	}

	// Texture N: a 64x64 synthetic cooked texture in Space.
	assets::SAssetId64 AddTexture (uint32 N, assets::ETextureColorSpace Space = assets::ETextureColorSpace::Srgb)
	{
		const assets::SAssetId64 id = Materials.TextureRef(N);
		World().AddAsset(id, Materials.TextureIndex, test::MakeSyntheticTexture(64u, 64u, 0u, Space, N).GetChunkTexts());
		return id;
	}

	// Texture N with its cooked header's magic damaged: its Decode refuses it, so its slot fails before the pool sees it.
	assets::SAssetId64 AddBrokenTexture (uint32 N)
	{
		const assets::SAssetId64 id = Materials.TextureRef(N);
		test::SSyntheticTexture texture = test::MakeSyntheticTexture(64u, 64u, 0u, assets::ETextureColorSpace::Srgb, N);
		texture.Chunks[0][0] ^= 0x20u;
		World().AddAsset(id, Materials.TextureIndex, texture.GetChunkTexts());
		return id;
	}

	assets::HAsset SetAlbedo (uint32 N, assets::SAssetId64 Albedo) { return Materials.SetAlbedo(N, Albedo); }
	assets::HAsset SetMaterial (uint32 N, const SMaterialData& Data, uint64 Mask) { return Materials.SetMaterial(N, Data, Mask); }

	graphics::CGpuScene::SMaterialEntriesCheck Frame (std::initializer_list<assets::HAsset> Drawn, bool* Changed = nullptr)
	{
		World().Pump();
		Engine().TickGpu(Render);
		Waits.clear();
		return test::CGpuSceneTestAccess::Update(Scene, Drawn, Changed);
	}

	// Frames drawing Drawn until Done holds; false after MaterialWaitSeconds.
	bool FramesUntil (std::initializer_list<assets::HAsset> Drawn, TFunctionRef<bool ()> Done)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(MaterialWaitSeconds);
		while (!Done())
		{
			if (std::chrono::steady_clock::now() > deadline)
			{
				return false;
			}
			(void)Frame(Drawn);
			std::this_thread::yield();
		}
		return true;
	}

	[[nodiscard]] uint32 PublicCount (assets::HAsset Slot) { return World().CountOf(Slot, assets::ESlotCount::Public); }
	[[nodiscard]] assets::EAssetState StateOf (assets::HAsset Slot) { return World().StateOf(Slot); }
	// The manager's open requests, the materials' own (one per material the world holds) left out.
	[[nodiscard]] uint32 OpenRequests () { return World().Get().GetStats().Requests - static_cast<uint32>(Materials.Materials.size()); }
	[[nodiscard]] bool Published (assets::HAsset Slot) const { return Scene.GetTextures().GetSlotState(Slot).bPublished; }

	CMaterialWorld Materials;
	test::CFakeTextureDevice Device;
	std::unique_ptr<assets::CAssetManager> Assets;
	graphics::CGpuScene Scene;
	std::optional<assets::CScopedTexturePool> Installed;
	graphics::CRenderContext Render;
	std::vector<platform::SNativeFence> Waits;
	int DeviceToken = 0;
	bool bAttached = false;
};

SMaterialData FactorsOnly ()
{
	return FactorsOf(0.9f, 0.1f);
}
}


// M9a decision 31: the GPU scene keys a material entry by the material's slot. A reload (decision 33) refreshes that entry in
// place - its row index kept, HasMaterialVersionChanged set, the row the new payload's - and another material has a row of
// its own; drawing the same slot twice in an Update makes one entry.
TEST(MaterialTypeTest, TheGpuSceneKeysAMaterialEntryByItsSlotAndAReloadRefreshesItInPlace)
{
	FRT_TEST_MEMORY_POOL();
	using test::CGpuSceneTestAccess;
	CClaimWorld world;
	const assets::HAsset brick = world.SetMaterial(1u, FactorsOf(0.25f, 0.0f), FactorsMask);
	const assets::HAsset moss = world.SetMaterial(2u, FactorsOf(0.75f, 0.5f), FactorsMask);
	ASSERT_TRUE(brick.IsValid() && moss.IsValid());
	(void)world.Frame({ brick, moss, brick });
	EXPECT_EQ(CGpuSceneTestAccess::EntryCount(world.Scene), 2u) << "one entry per slot";
	const uint32 brickRow = CGpuSceneTestAccess::RowIndex(world.Scene, brick);
	EXPECT_NE(brickRow, CGpuSceneTestAccess::RowIndex(world.Scene, moss)) << "a row each";
	EXPECT_NE(brickRow, 0u) << "slot 0 is the default material's";
	EXPECT_FALSE(world.Scene.HasMaterialVersionChanged()) << "new entries change no version";

	ASSERT_EQ(world.SetMaterial(1u, FactorsOf(0.5f, 0.0f), FactorsMask), brick);
	bool bChanged = false;
	graphics::CGpuScene::SMaterialEntriesCheck check = world.Frame({ brick, moss }, &bChanged);
	EXPECT_TRUE(bChanged);
	EXPECT_TRUE(world.Scene.HasMaterialVersionChanged()) << "a payload swap restarts the histories";
	EXPECT_EQ(CGpuSceneTestAccess::RowIndex(world.Scene, brick), brickRow) << "refreshed in place";
	EXPECT_EQ(CGpuSceneTestAccess::TableRow(world.Scene, brick).Roughness, 0.5f);
	EXPECT_EQ(CGpuSceneTestAccess::EntryCount(world.Scene), 2u);
	EXPECT_EQ(check.Checked, 2u);
	EXPECT_EQ(check.Mismatched, 0u) << check.FirstMismatch.CStr();
}

// Decision 24's check after the M7 review (F6): the GPU scene never erases a material entry and brings one up to date only
// in an Update that draws its material, so the check compares only the entries the checked Update drew, and counts the
// others as undrawn. A material drawn once, then no longer drawn, then reloaded (ContentVersion + 1) leaves the check clean;
// a drawn material whose table row is wrong still fails it; drawn again, the reloaded material's entry catches up and is
// compared.
TEST(MaterialTypeTest, TheGpuScenesEntriesCheckLeavesAnUndrawnReloadedMaterialOutAndStillFailsADrawnWrongRow)
{
	FRT_TEST_MEMORY_POOL();
	using test::CGpuSceneTestAccess;
	CClaimWorld world;
	const assets::HAsset drawn = world.SetMaterial(1u, FactorsOnly(), FactorsMask);
	const assets::HAsset dropped = world.SetMaterial(2u, FactorsOnly(), FactorsMask);
	ASSERT_TRUE(drawn.IsValid() && dropped.IsValid());

	graphics::CGpuScene::SMaterialEntriesCheck check = world.Frame({ drawn, dropped });
	EXPECT_EQ(check.Checked, 2u);
	EXPECT_EQ(check.Undrawn, 0u);
	EXPECT_EQ(check.Mismatched, 0u) << check.FirstMismatch.CStr();

	// Its last instance goes away, then it reloads: nothing draws its entry, which keeps the ContentVersion it was drawn with.
	(void)world.Frame({ drawn });
	const uint32 version = world.Materials.VersionOf(dropped);
	ASSERT_EQ(world.SetMaterial(2u, FactorsOf(0.25f, 0.1f), FactorsMask), dropped);
	ASSERT_EQ(world.Materials.VersionOf(dropped), version + 1u);
	check = world.Frame({ drawn });
	EXPECT_EQ(check.Mismatched, 0u) << "an undrawn material's stale entry is no failure: " << check.FirstMismatch.CStr();
	EXPECT_EQ(check.Checked, 1u) << "only the drawn material compared";
	EXPECT_EQ(check.Undrawn, 1u) << "the undrawn one counted apart";

	// A drawn material's row spoiled, as a missed table write would leave it: the check still fails it.
	CGpuSceneTestAccess::TableRow(world.Scene, drawn).Roughness = 0.5f;
	check = world.Frame({ drawn });
	EXPECT_EQ(check.Mismatched, 1u);
	EXPECT_EQ(check.Checked, 1u);
	EXPECT_TRUE(check.FirstMismatch.Contains("table row")) << check.FirstMismatch.CStr();

	// Drawn again, the reloaded material's entry catches up (its ContentVersion moved, so the table is written again) and is
	// compared with the other.
	check = world.Frame({ drawn, dropped });
	EXPECT_EQ(check.Checked, 2u);
	EXPECT_EQ(check.Undrawn, 0u);
	EXPECT_EQ(check.Mismatched, 0u) << check.FirstMismatch.CStr();
	EXPECT_EQ(CGpuSceneTestAccess::TableRow(world.Scene, dropped).Roughness, 0.25f);
}

// M9a decision 32 (replacing M8's claims of caller default strings by mount path, which went with the strings): every texture
// slot claims the id its payload holds - base colour, normal, metallic-roughness and emissive, each in its slot's space -
// one request each, and a texture in its slot's space logs no MIG002.
TEST(MaterialTypeTest, EveryTextureSlotClaimsTheIdItsPayloadHoldsInItsSlotsSpace)
{
	FRT_TEST_MEMORY_POOL();
	using test::CGpuSceneTestAccess;
	CClaimWorld world;
	SMaterialData data;
	data.Albedo.Texture.Id = world.AddTexture(201u, assets::ETextureColorSpace::Srgb);
	data.Normal.Texture.Id = world.AddTexture(202u, assets::ETextureColorSpace::Normal);
	data.MetallicRoughnessTexture.Id = world.AddTexture(203u, assets::ETextureColorSpace::Linear);
	data.Emissive.Texture.Id = world.AddTexture(204u, assets::ETextureColorSpace::Srgb);
	const uint64 mask = GetMaterialLeafBit(EMaterialLeaf::AlbedoTexture) | GetMaterialLeafBit(EMaterialLeaf::NormalTexture)
		| GetMaterialLeafBit(EMaterialLeaf::MetallicRoughnessTexture) | GetMaterialLeafBit(EMaterialLeaf::EmissiveTexture);
	const assets::HAsset brick = world.SetMaterial(1u, data, mask);
	ASSERT_TRUE(brick.IsValid());
	test::CLogCapture capture;
	(void)world.Frame({ brick });
	const assets::SAssetId64 expected[] = { data.Albedo.Texture.Id, data.Normal.Texture.Id, data.MetallicRoughnessTexture.Id, data.Emissive.Texture.Id };
	for (uint32 slot = 0u; slot < 4u; ++slot)
	{
		const assets::HAsset claimed = CGpuSceneTestAccess::ClaimSlot(world.Scene, brick, slot);
		ASSERT_TRUE(claimed.IsValid()) << "slot " << slot;
		EXPECT_EQ(assets::CSlotTable::GetCurrent()->GetId64(claimed), expected[slot]) << "slot " << slot;
	}
	EXPECT_EQ(world.OpenRequests(), 4u) << "one request per claimed slot";
	ASSERT_TRUE(world.FramesUntil({ brick }, [&]
	{
		for (uint32 slot = 0u; slot < 4u; ++slot)
		{
			if (!world.Published(CGpuSceneTestAccess::ClaimSlot(world.Scene, brick, slot)))
			{
				return false;
			}
		}
		return true;
	}));
	(void)world.Frame({ brick });
	const gpu::SMaterialData& row = CGpuSceneTestAccess::TableRow(world.Scene, brick);
	EXPECT_EQ(row.BaseColorTexture, world.Scene.GetTextures().GetSrv(CGpuSceneTestAccess::ClaimSlot(world.Scene, brick, 0u)));
	EXPECT_EQ(row.NormalTexture, world.Scene.GetTextures().GetSrv(CGpuSceneTestAccess::ClaimSlot(world.Scene, brick, 1u)));
	EXPECT_EQ(row.MetallicRoughnessTexture, world.Scene.GetTextures().GetSrv(CGpuSceneTestAccess::ClaimSlot(world.Scene, brick, 2u)));
	EXPECT_EQ(row.EmissiveTexture, world.Scene.GetTextures().GetSrv(CGpuSceneTestAccess::ClaimSlot(world.Scene, brick, 3u)));
	EXPECT_EQ(CountLines(capture, "MIG002"), 0u) << DescribeLines(capture).CStr();
	const graphics::CGpuScene::STextureClaimsCheck check = world.Scene.CheckTextureClaims();
	EXPECT_EQ(check.Checked, 1u);
	EXPECT_EQ(check.Stale, 0u) << check.FirstStale.CStr();
}

// M8 decisions 10 and 12 (a): a material entry re-claimed after each of 10 reloads that alternate its albedo between two
// textures holds exactly one request (its one claimed slot), the claimed texture slot's public ref count is the number of
// entries claiming it (2 while a second material shares it), and the superseded slot goes Cached, still resident. Once
// published, the row's base colour index is the pool's SRV and CheckTextureClaims finds the drawn entries current; a row
// spoiled as a missed write would leave it is stale.
TEST(MaterialTypeTest, AnEntryReClaimedAcrossReloadsHoldsOneRequestPerSlotAndItsSupersededTexturesGoCached)
{
	FRT_TEST_MEMORY_POOL();
	CClaimWorld world;
	const assets::SAssetId64 a = world.AddTexture(101u);
	const assets::SAssetId64 b = world.AddTexture(102u);
	const assets::HAsset moss = world.SetAlbedo(1u, a);
	const assets::HAsset stone = world.SetAlbedo(2u, a);   // shares A until the end
	ASSERT_TRUE(moss.IsValid() && stone.IsValid());
	(void)world.Frame({ moss, stone });
	const assets::HAsset slotA = test::CGpuSceneTestAccess::ClaimSlot(world.Scene, moss, 0u);
	ASSERT_TRUE(slotA.IsValid());
	EXPECT_EQ(test::CGpuSceneTestAccess::ClaimSlot(world.Scene, stone, 0u), slotA) << "one texture, one slot";
	EXPECT_EQ(world.PublicCount(slotA), 2u) << "two entries claim it";
	EXPECT_EQ(world.OpenRequests(), 2u) << "one request per entry's claimed slot";
	ASSERT_TRUE(world.FramesUntil({ moss, stone }, [&] { return world.Published(slotA); }));

	assets::HAsset slotB;
	for (uint32 change = 0u; change < 10u; ++change)
	{
		const bool bToB = change % 2u == 0u;
		const uint32 version = world.Materials.VersionOf(moss);
		ASSERT_EQ(world.SetAlbedo(1u, bToB ? b : a), moss) << "a reload keeps the slot";
		ASSERT_EQ(world.Materials.VersionOf(moss), version + 1u);
		(void)world.Frame({ moss, stone });
		const assets::HAsset now = test::CGpuSceneTestAccess::ClaimSlot(world.Scene, moss, 0u);
		if (bToB)
		{
			slotB = now;
		}
		EXPECT_EQ(now, bToB ? slotB : slotA) << "change " << change;
		EXPECT_EQ(world.OpenRequests(), 2u) << "change " << change << ": still one request per entry's claimed slot";
		EXPECT_EQ(world.PublicCount(slotA), bToB ? 1u : 2u) << "change " << change;
		ASSERT_TRUE(world.FramesUntil({ moss, stone }, [&] { return world.Published(now); })) << "change " << change;
		if (bToB)
		{
			EXPECT_EQ(world.StateOf(slotA), assets::EAssetState::Ready) << "the other entry still claims A";
		}
		else
		{
			// The superseded texture: released after the new claim was taken, Cached by the next Pump, still resident.
			(void)world.Frame({ moss, stone });
			EXPECT_EQ(world.PublicCount(slotB), 0u) << "change " << change;
			EXPECT_EQ(world.StateOf(slotB), assets::EAssetState::Cached) << "change " << change;
			EXPECT_TRUE(world.Published(slotB)) << "a claim released to Cached keeps its resource";
		}
	}
	const uint32 srv = world.Scene.GetTextures().GetSrv(slotA);
	ASSERT_NE(srv, graphics::rhi::InvalidDescriptorIndex);
	EXPECT_EQ(test::CGpuSceneTestAccess::TableRow(world.Scene, moss).BaseColorTexture, srv) << "the row follows the residency";
	graphics::CGpuScene::STextureClaimsCheck check = world.Scene.CheckTextureClaims();
	EXPECT_EQ(check.Checked, 2u);
	EXPECT_EQ(check.Stale, 0u) << check.FirstStale.CStr();
	test::CGpuSceneTestAccess::TableRow(world.Scene, moss).BaseColorTexture = graphics::rhi::InvalidDescriptorIndex;
	check = world.Scene.CheckTextureClaims();
	EXPECT_EQ(check.Stale, 1u) << "a spoiled row";
	EXPECT_TRUE(check.FirstStale.Contains("albedo.texture")) << check.FirstStale.CStr();
}

// M8 decisions 10 and 14: a slot with no claim - a decided null, and an undecided texture - holds a null HAsset, which
// answers no SRV and white (the factors render, and emissive power and the raster energy multiply by 1).
TEST(MaterialTypeTest, ASlotWithNoClaimAnswersNoSrvAndWhite)
{
	FRT_TEST_MEMORY_POOL();
	CClaimWorld world;
	const assets::HAsset bare = world.SetAlbedo(1u, {});
	ASSERT_TRUE(bare.IsValid());
	(void)world.Frame({ bare });
	for (uint32 slot = 0u; slot < 4u; ++slot)
	{
		EXPECT_FALSE(test::CGpuSceneTestAccess::ClaimSlot(world.Scene, bare, slot).IsValid()) << "slot " << slot;
		const DirectX::XMFLOAT4 average = test::CGpuSceneTestAccess::Average(world.Scene, bare, slot);
		EXPECT_TRUE(average.x == 1.0f && average.y == 1.0f && average.z == 1.0f && average.w == 1.0f) << "slot " << slot;
	}
	const gpu::SMaterialData& row = test::CGpuSceneTestAccess::TableRow(world.Scene, bare);
	EXPECT_EQ(row.BaseColorTexture, graphics::rhi::InvalidDescriptorIndex);
	EXPECT_EQ(row.NormalTexture, graphics::rhi::InvalidDescriptorIndex);
	EXPECT_EQ(row.MetallicRoughnessTexture, graphics::rhi::InvalidDescriptorIndex);
	EXPECT_EQ(row.EmissiveTexture, graphics::rhi::InvalidDescriptorIndex);
	EXPECT_EQ(world.OpenRequests(), 0u) << "nothing claimed";
}

// M8 decision 12 (b): an entry no Update drew for 600 Updates releases its claims (its texture Cached, still resident), and
// drawn again takes the same id again silently: the row is unchanged and the Update changes nothing.
TEST(MaterialTypeTest, AnEntryUndrawnFor600UpdatesReleasesItsClaimsAndDrawnAgainTakesThemSilently)
{
	FRT_TEST_MEMORY_POOL();
	CClaimWorld world;
	const assets::SAssetId64 a = world.AddTexture(101u);
	const assets::HAsset moss = world.SetAlbedo(1u, a);
	ASSERT_TRUE(moss.IsValid());
	(void)world.Frame({ moss });
	const assets::HAsset slot = test::CGpuSceneTestAccess::ClaimSlot(world.Scene, moss, 0u);
	ASSERT_TRUE(world.FramesUntil({ moss }, [&] { return world.Published(slot); }));
	(void)world.Frame({ moss });
	const gpu::SMaterialData before = test::CGpuSceneTestAccess::TableRow(world.Scene, moss);
	ASSERT_EQ(before.BaseColorTexture, world.Scene.GetTextures().GetSrv(slot));
	const uint64 epoch = world.Scene.GetTextures().GetResidencyEpoch();
	for (uint32 frame = 0u; frame < 600u; ++frame)
	{
		(void)world.Frame({});
	}
	EXPECT_EQ(world.OpenRequests(), 1u) << "600 undrawn Updates keep the claim";
	(void)world.Frame({});
	EXPECT_EQ(world.OpenRequests(), 0u) << "the 601st releases it";
	(void)world.Frame({});
	EXPECT_EQ(world.StateOf(slot), assets::EAssetState::Cached);
	EXPECT_TRUE(world.Published(slot)) << "Cached, still resident";
	EXPECT_EQ(world.Scene.GetTextures().GetResidencyEpoch(), epoch) << "a claim released to Cached moves no epoch (decision 13)";
	bool bChanged = true;
	(void)world.Frame({ moss }, &bChanged);
	EXPECT_FALSE(bChanged) << "the same id again, silently";
	EXPECT_EQ(test::CGpuSceneTestAccess::ClaimSlot(world.Scene, moss, 0u), slot);
	EXPECT_EQ(world.OpenRequests(), 1u);
	EXPECT_EQ(std::memcmp(&before, &test::CGpuSceneTestAccess::TableRow(world.Scene, moss), sizeof(before)), 0) << "its row unchanged";
}

// M8 decision 28 at run time: a claim whose texture is published built in another space than its slot's (a Linear texture
// in the base colour's Srgb slot, a use the recordings did not show) logs MIG002 once per (texture, slot space), naming the
// texture, the material and the slot; a texture in its slot's space logs nothing.
TEST(MaterialTypeTest, ATexturePublishedInAnotherSpaceThanItsSlotsLogsMig002OncePerTextureAndSpace)
{
	FRT_TEST_MEMORY_POOL();
	CClaimWorld world;
	const assets::SAssetId64 linear = world.AddTexture(301u, assets::ETextureColorSpace::Linear);
	const assets::SAssetId64 srgb = world.AddTexture(302u, assets::ETextureColorSpace::Srgb);
	const assets::HAsset wrong = world.SetAlbedo(1u, linear);
	const assets::HAsset right = world.SetAlbedo(2u, srgb);
	ASSERT_TRUE(wrong.IsValid() && right.IsValid());
	test::CLogCapture capture;
	(void)world.Frame({ wrong, right });
	const assets::HAsset slot = test::CGpuSceneTestAccess::ClaimSlot(world.Scene, wrong, 0u);
	const assets::HAsset other = test::CGpuSceneTestAccess::ClaimSlot(world.Scene, right, 0u);
	ASSERT_TRUE(world.FramesUntil({ wrong, right }, [&] { return world.Published(slot) && world.Published(other); }));
	for (uint32 frame = 0u; frame < 5u; ++frame)
	{
		(void)world.Frame({ wrong, right });
	}
	EXPECT_EQ(CountLines(capture, "MIG002"), 1u) << DescribeLines(capture).CStr();
	EXPECT_EQ(CountLines(capture, "for albedo.texture, a Srgb slot, and it is built as Linear"), 1u) << DescribeLines(capture).CStr();

	// Another material claims the same texture for the same slot space: the pair was named already.
	const assets::HAsset again = world.SetAlbedo(3u, linear);
	ASSERT_TRUE(again.IsValid());
	(void)world.Frame({ wrong, right, again });
	(void)world.Frame({ wrong, right, again });
	EXPECT_EQ(CountLines(capture, "MIG002"), 1u) << "once per (texture, slot space)";
}

// M8 decision 18 for a claimed texture whose load fails before the pool ever sees it (Decode refuses its damaged header, so
// its slot is Failed and nothing was admitted): in the frame its load fails, the row's index becomes the pool's generated
// checker (made then: nothing had failed before), and one dev line names the claiming material and slot beside the load's
// LOAD001, once however many frames follow; the claims stay current for CheckTextureClaims. A second material claiming the
// failed texture gets the checker at once and a line of its own.
TEST(MaterialTypeTest, AClaimedTextureWhoseLoadFailsShowsTheCheckerInItsRowAndOneLineNamesTheMaterialAndSlot)
{
	FRT_TEST_MEMORY_POOL();
	using test::CGpuSceneTestAccess;
	CClaimWorld world;
	const assets::SAssetId64 broken = world.AddBrokenTexture(401u);
	const assets::HAsset moss = world.SetAlbedo(1u, broken);
	ASSERT_TRUE(moss.IsValid());
	test::CLogCapture capture;
	(void)world.Frame({ moss });
	const assets::HAsset slot = CGpuSceneTestAccess::ClaimSlot(world.Scene, moss, 0u);
	ASSERT_TRUE(slot.IsValid());
	EXPECT_EQ(CGpuSceneTestAccess::TableRow(world.Scene, moss).BaseColorTexture, graphics::rhi::InvalidDescriptorIndex) << "loading: factors";
	ASSERT_TRUE(world.FramesUntil({ moss }, [&] { return world.StateOf(slot) == assets::EAssetState::Failed; }));
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u) << DescribeLines(capture).CStr();
	const uint32 index = CGpuSceneTestAccess::TableRow(world.Scene, moss).BaseColorTexture;
	const test::CFakeTextureDevice::STexture* const checker = world.Device.FindBySrv(index);
	ASSERT_NE(checker, nullptr) << "the row names the checker in the frame its load failed";
	EXPECT_EQ(checker->Name, FString("FRT failed texture"));
	EXPECT_EQ(index, world.Scene.GetTextures().GetSrv(slot));
	EXPECT_EQ(CountLines(capture, "whose load failed, is claimed by material"), 1u) << DescribeLines(capture).CStr();
	EXPECT_EQ(CountLines(capture, "for albedo.texture (a Srgb slot): it renders the checker"), 1u) << DescribeLines(capture).CStr();
	for (uint32 frame = 0u; frame < 5u; ++frame)
	{
		(void)world.Frame({ moss });
	}
	EXPECT_EQ(CountLines(capture, "is claimed by material"), 1u) << "once per (texture, material, slot)";
	graphics::CGpuScene::STextureClaimsCheck check = world.Scene.CheckTextureClaims();
	EXPECT_EQ(check.Checked, 1u);
	EXPECT_EQ(check.Stale, 0u) << check.FirstStale.CStr();

	const assets::HAsset stone = world.SetAlbedo(2u, broken);
	ASSERT_TRUE(stone.IsValid());
	(void)world.Frame({ moss, stone });
	EXPECT_EQ(CGpuSceneTestAccess::ClaimSlot(world.Scene, stone, 0u), slot) << "the same failed slot";
	EXPECT_EQ(CGpuSceneTestAccess::TableRow(world.Scene, stone).BaseColorTexture, index) << "the checker at once";
	EXPECT_EQ(CountLines(capture, "is claimed by material"), 2u) << DescribeLines(capture).CStr();
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u) << "the load failed once";
	EXPECT_EQ(world.Device.CountOps(test::CFakeTextureDevice::EOp::Create), 1u) << "one checker, no texture";
}

// M8 decisions 8 and 12 (b) under budget pressure: an entry drawn again after its 600-Update release while the GpuTextures
// pool is over budget (another entry's texture resident and claimed, its own Cached) is a Normal claim the manager holds: no
// slot yet, no SRV in its row (its factors render), nothing stale. Once the budget allows, the request is admitted and gets
// a slot, the texture loads again and publishes, and the entry's claim and row follow: the claim's slot is the request's and
// the row's index the pool's SRV for it.
TEST(MaterialTypeTest, AClaimTheBudgetHoldsTakesItsRequestsSlotWhenAdmittedAndItsRowFollowsThePublication)
{
	FRT_TEST_MEMORY_POOL();
	using test::CGpuSceneTestAccess;
	CClaimWorld world;
	const assets::SAssetId64 a = world.AddTexture(101u);
	const assets::SAssetId64 b = world.AddTexture(102u);
	const assets::HAsset moss = world.SetAlbedo(1u, a);
	const assets::HAsset stone = world.SetAlbedo(2u, b);
	ASSERT_TRUE(moss.IsValid() && stone.IsValid());
	(void)world.Frame({ moss, stone });
	const assets::HAsset slotA = CGpuSceneTestAccess::ClaimSlot(world.Scene, moss, 0u);
	const assets::HAsset slotB = CGpuSceneTestAccess::ClaimSlot(world.Scene, stone, 0u);
	ASSERT_TRUE(world.FramesUntil({ moss, stone }, [&] { return world.Published(slotA) && world.Published(slotB); }));
	for (uint32 frame = 0u; frame < 602u; ++frame)
	{
		(void)world.Frame({ stone });
	}
	ASSERT_EQ(world.StateOf(slotA), assets::EAssetState::Cached) << "moss's claim released after 600 undrawn Updates";

	// B, claimed by stone, keeps the pool over a 1-byte budget. Moss is drawn again in the next Update, before a Pump could
	// evict A: its request is held, since A is Cached and so not on its way.
	world.Scene.GetTextures().SetBudgetBytesForTest(1u);
	(void)CGpuSceneTestAccess::Update(world.Scene, { moss, stone });
	EXPECT_EQ(world.World().Get().GetStats().AdmissionWaiting, 1u) << "moss's claim is held";
	EXPECT_FALSE(CGpuSceneTestAccess::ClaimSlot(world.Scene, moss, 0u).IsValid()) << "a held request has no slot yet";
	EXPECT_EQ(CGpuSceneTestAccess::TableRow(world.Scene, moss).BaseColorTexture, graphics::rhi::InvalidDescriptorIndex)
		<< "its factors render while it is held";
	graphics::CGpuScene::STextureClaimsCheck check = world.Scene.CheckTextureClaims();
	EXPECT_EQ(check.Stale, 0u) << "a held claim is no stale one: " << check.FirstStale.CStr();
	for (uint32 frame = 0u; frame < 5u; ++frame)
	{
		(void)world.Frame({ moss, stone });
	}
	EXPECT_EQ(world.World().Get().GetStats().AdmissionWaiting, 1u) << "still held while B keeps the pool over budget";

	// The budget allows it again: the request is admitted, A loads again, and the claim and row follow its publication.
	world.Scene.GetTextures().SetBudgetBytesForTest(0u);
	ASSERT_TRUE(world.FramesUntil({ moss, stone }, [&]
	{
		const assets::HAsset slot = CGpuSceneTestAccess::ClaimSlot(world.Scene, moss, 0u);
		return slot.IsValid() && world.Published(slot);
	})) << "the admitted claim's slot, published";
	(void)world.Frame({ moss, stone });
	const assets::HAsset now = CGpuSceneTestAccess::ClaimSlot(world.Scene, moss, 0u);
	EXPECT_EQ(assets::CSlotTable::GetCurrent()->GetId64(now), a);
	EXPECT_EQ(CGpuSceneTestAccess::TableRow(world.Scene, moss).BaseColorTexture, world.Scene.GetTextures().GetSrv(now)) << "the row follows";
	check = world.Scene.CheckTextureClaims();
	EXPECT_EQ(check.Checked, 2u);
	EXPECT_EQ(check.Stale, 0u) << check.FirstStale.CStr();
}

// M8 decision 10's claim is the request as well as the id: CheckTextureClaims finds a claim stale whose request names
// another texture (an id updated over a kept request), even when its slot and its row agree with that request, and one that
// holds no request although a manager is attached; put back, the claims are current again.
TEST(MaterialTypeTest, CheckTextureClaimsFindsAClaimWhoseRequestIsAnotherTexturesOrMissing)
{
	FRT_TEST_MEMORY_POOL();
	using test::CGpuSceneTestAccess;
	CClaimWorld world;
	const assets::SAssetId64 a = world.AddTexture(101u);
	const assets::SAssetId64 b = world.AddTexture(102u);
	const assets::HAsset moss = world.SetAlbedo(1u, a);
	const assets::HAsset stone = world.SetAlbedo(2u, b);
	ASSERT_TRUE(moss.IsValid() && stone.IsValid());
	(void)world.Frame({ moss, stone });
	const assets::HAsset slotA = CGpuSceneTestAccess::ClaimSlot(world.Scene, moss, 0u);
	const assets::HAsset slotB = CGpuSceneTestAccess::ClaimSlot(world.Scene, stone, 0u);
	ASSERT_TRUE(world.FramesUntil({ moss, stone }, [&] { return world.Published(slotA) && world.Published(slotB); }));
	(void)world.Frame({ moss, stone });
	graphics::CGpuScene::STextureClaimsCheck check = world.Scene.CheckTextureClaims();
	ASSERT_EQ(check.Checked, 2u);
	ASSERT_EQ(check.Stale, 0u) << check.FirstStale.CStr();

	CGpuSceneTestAccess::SwapClaimRequests(world.Scene, moss, stone, 0u);
	check = world.Scene.CheckTextureClaims();
	EXPECT_EQ(check.Stale, 2u) << "each claim holds the other texture's request";
	EXPECT_TRUE(check.FirstStale.Contains("request")) << check.FirstStale.CStr();

	CGpuSceneTestAccess::SwapClaimRequests(world.Scene, moss, stone, 0u);
	check = world.Scene.CheckTextureClaims();
	EXPECT_EQ(check.Stale, 0u) << "put back: " << check.FirstStale.CStr();

	CGpuSceneTestAccess::DropClaimRequest(world.Scene, moss, 0u);
	check = world.Scene.CheckTextureClaims();
	EXPECT_EQ(check.Stale, 1u) << "a claim with no request";
	EXPECT_TRUE(check.FirstStale.Contains("request")) << check.FirstStale.CStr();
}

// S1 row 38 (M8 decision 16): the detach's ReleaseAll leaves the manager's Ready and Cached textures without a GPU resource,
// and only a new load gives one back, so attaching that manager again would render those textures' factors for good while
// the pool reports idle. The GPU scene names it: one error line with the count when a manager is set holding textures no pool
// entry backs; the first attach names nothing.
TEST(MaterialTypeTest, AManagerAttachedAgainAfterADetachNamesTheTexturesItsLastPoolReleased)
{
	FRT_TEST_MEMORY_POOL();
	test::CLogCapture capture;
	CClaimWorld world;
	EXPECT_EQ(CountLines(capture, "no GpuTextures pool backs"), 0u) << "the first attach: " << DescribeLines(capture).CStr();
	const assets::SAssetId64 a = world.AddTexture(101u);
	const assets::HAsset moss = world.SetAlbedo(1u, a);
	ASSERT_TRUE(moss.IsValid());
	(void)world.Frame({ moss });
	const assets::HAsset slot = test::CGpuSceneTestAccess::ClaimSlot(world.Scene, moss, 0u);
	ASSERT_TRUE(world.FramesUntil({ moss }, [&] { return world.Published(slot); }));

	world.Detach();
	ASSERT_EQ(world.StateOf(slot), assets::EAssetState::Cached) << "the detach released the claim; the slot stays Cached";
	world.Attach();
	EXPECT_EQ(CountLines(capture, "1 texture(s) no GpuTextures pool backs"), 1u) << DescribeLines(capture).CStr();
}
#endif


#if FRT_WITH_DEV_TOOLS
namespace
{
using test::material_stage::CMaterialStage;
using test::material_stage::IdOf;
using test::material_stage::MaterialDocument;
using test::material_stage::WriteAsset;

SMaterial MakeDefault (float Roughness, float Metallic)
{
	SMaterial material;
	material.Roughness = Roughness;
	material.Metallic = Metallic;
	return material;
}
}


// Decisions 5 and 35: the façade hands out the material's slot, so a façade load and a handle load give one slot and one
// payload whichever comes first, and the caller's default never reaches the payload (a default unlike SMaterial{} is only
// reported, MIG002).
TEST(MaterialTypeTest, AFacadeLoadAndAHandleLoadShareOneSlotWhicheverComesFirst)
{
	FRT_TEST_MEMORY_POOL();
	CMaterialStage world("Матеріал 材质 спільний");
	ASSERT_TRUE(WriteAsset(world.Content("Матеріали/Цегла.frt"), MaterialDocument("roughness: 0.25\n").View(), GuidA));
	ASSERT_TRUE(WriteAsset(world.Content("Матеріали/Мох.frt"), MaterialDocument("metallic: 0.75\n").View(), GuidB));
	ASSERT_TRUE(world.Start().IsEmpty());
	assets::CStreamableManager& manager = world.Manager();

	// The façade first (in a loading phase, as BuildWorld), then a handle.
	assets::TAssetPtr<SMaterial> brick;
	{
		assets::SLoadingPhaseScope phase = manager.BeginLoadingPhase("BuildWorld");
		brick = world.Library.LoadOrCreateMaterial(world.Content("Матеріали/Цегла.frt"), MakeDefault(0.9f, 0.1f));
		ASSERT_TRUE(phase.End(30.0));
	}
	ASSERT_TRUE(brick.IsReady());
	EXPECT_EQ(brick->Roughness, 0.25f);
	EXPECT_EQ(brick->Metallic, SMaterial {}.Metallic) << "SMaterial{}'s, not the caller's default";
	assets::TAssetPtr<SMaterial> brickHandle = test::LoadNowWithin(manager, assets::TSoftAssetRef<SMaterial> { IdOf(GuidA) }, 10.0);
	ASSERT_TRUE(brickHandle.IsReady());
	EXPECT_EQ(brickHandle.GetSlot(), brick.GetSlot()) << "one slot";
	EXPECT_EQ(brickHandle.Get(), brick.Get()) << "one payload";

	// A handle first, then the façade: the same slot, the default reported and not applied.
	assets::TAssetPtr<SMaterial> mossHandle = test::LoadNowWithin(manager, assets::TSoftAssetRef<SMaterial> { IdOf(GuidB) }, 10.0);
	ASSERT_TRUE(mossHandle.IsReady());
	const uint32 version = mossHandle.GetContentVersion();
	test::CLogCapture capture;
	assets::TAssetPtr<SMaterial> moss = world.Library.LoadOrCreateMaterial(world.Content("Матеріали/Мох.frt"), MakeDefault(0.9f, 0.1f));
	ASSERT_TRUE(moss.IsReady());
	EXPECT_EQ(moss.GetSlot(), mossHandle.GetSlot());
	EXPECT_EQ(moss->Metallic, 0.75f);
	EXPECT_EQ(moss->Roughness, SMaterial {}.Roughness) << "no late default re-applies";
	EXPECT_EQ(moss.GetContentVersion(), version) << "nothing reloaded";
	uint32 reported = 0u;
	for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
	{
		reported += entry.Line.Contains("MIG002") ? 1u : 0u;
	}
	EXPECT_EQ(reported, 1u) << "the default that differs from SMaterial{} is reported once";
	brick.Reset();
	brickHandle.Reset();
	moss.Reset();
	mossHandle.Reset();
}

// A material whose build fails: a handle to it holds the Failed placeholder (the GPU scene's slot 0 row), one LOAD001 line
// names the referrer chain, and the façade - which hands out the slot since decision 5 - hands out that same failed slot.
TEST(MaterialTypeTest, AHandleAndTheFacadeToAMaterialWhoseBuildFailsHoldTheFailedPlaceholder)
{
	FRT_TEST_MEMORY_POOL();
	CMaterialStage world("Матеріал 材质 збій");
	// Analyzed (its record exists), but its build fails: its base names nothing.
	const FString body = FString::Format("base: {{ $asset: {} }}\nroughness: 0.25\n", FStringView(GuidNowhere));
	ASSERT_TRUE(WriteAsset(world.Content("Зламаний.frt"), MaterialDocument(body.View()).View(), GuidA));
	ASSERT_TRUE(world.Start().IsEmpty());
	assets::CStreamableManager& manager = world.Manager();

	test::CLogCapture capture;
	assets::TAssetPtr<SMaterial> facade;
	{
		assets::SLoadingPhaseScope phase = manager.BeginLoadingPhase("BuildWorld");
		facade = world.Library.LoadOrCreateMaterial(world.Content("Зламаний.frt"), MakeDefault(0.9f, 0.1f));
		(void)phase.End(30.0);
	}
	assets::TAssetPtr<SMaterial> handle = test::LoadNowWithin(manager, assets::TSoftAssetRef<SMaterial> { IdOf(GuidA) }, 10.0);
	ASSERT_TRUE(handle.IsValid());
	EXPECT_TRUE(handle.HasFailed());
	const void* const placeholder = assets::GetMaterialAssetType().GetPlaceholder(assets::EPlaceholder::Failed, reflect::core_types::Get().Material,
		reflect::InvalidTypeId);
	EXPECT_EQ(static_cast<const void*>(handle.Get()), placeholder) << "the handle holds the Failed placeholder";
	EXPECT_EQ(RowOf(*handle), SlotZeroRow());
	ASSERT_TRUE(facade.IsValid()) << "the façade's handle names the slot";
	EXPECT_EQ(facade.GetSlot(), handle.GetSlot());
	EXPECT_TRUE(facade.HasFailed());
	uint32 failures = 0u;
	for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
	{
		if (entry.Line.Contains("LOAD001") && entry.Line.Contains("/Project/Зламаний.frt"))
		{
			++failures;
		}
	}
	EXPECT_EQ(failures, 1u) << "one LOAD001 line naming the material's referrer chain";
	facade.Reset();
	handle.Reset();
}


#if !defined(FRT_HEADLESS)
namespace
{
constexpr FStringLiteral GuidMoss = "a07c8f7e4a5b4c1d9e2f3a4b5c6d7e04";

// A 4x4 uncompressed 32-bit TGA (top-left origin).
std::vector<uint8> MakeTga ()
{
	std::vector<uint8> tga = { 0u, 0u, 2u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 4u, 0u, 4u, 0u, 32u, 0x28u };
	for (uint32 i = 0u; i < 16u; ++i)
	{
		tga.insert(tga.end(), { static_cast<uint8>(40u + i * 7u), static_cast<uint8>(120u + i * 11u), static_cast<uint8>(215u - i), 255u });
	}
	return tga;
}

/**
 * The material stage over the real registry, read through a fake I/O backend wrapping the blocking one (the pool's GPU
 * writes land in the fake device), the GPU scene's GpuTextures pool registered, given the device and the dispatcher and
 * installed, and the stage's asset manager set on the scene, as CRenderer::AttachAssets attaches them. Frame() is one engine
 * frame: the stage's Pump, the GPU tick, the scene's material work for the drawn material slots. The destructor is the
 * renderer's detach, then the stage's shutdown.
 */
struct SStageClaimWorld
{
	explicit SStageClaimWorld (FStringView Name)
		: World(Name)
		, Fake(test::CFakeIoBackend::SDesc {})
		, Inner(platform::CreateBlockingIoBackend())
	{
		Fake.SetInner(Inner.get());
		Render.ExternalWaits = &Waits;
	}

	~SStageClaimWorld ()
	{
		Material.Reset();
		if (bAttached)
		{
			Scene.ReleaseAssetClaims();
			Scene.SetAssets(nullptr);
			(void)Scene.GetTextures().DrainForDetach(MaterialWaitSeconds);
			(void)World.Manager().PumpUntil([&] { return World.Manager().IsIdle(); }, MaterialWaitSeconds, assets::EPumpScope::Frame);
			Engine().UnregisterPool(Scene.GetTextures());
			Installed.reset();
			Scene.GetTextures().ReleaseAll();
			Engine().AttachGpuDevice(nullptr);
		}
		World.Stop();
	}

	[[nodiscard]] assets::CStreamableManager::CEngineAccess Engine () { return test::CStreamableTestAccess::Engine(World.Manager()); }

	::testing::AssertionResult Start ()
	{
		CMaterialStage::SOptions options;
		options.Backend = &Fake;
		if (const FString error = World.Start(options); !error.IsEmpty())
		{
			return ::testing::AssertionFailure() << error.CStr();
		}
		test::CGpuSceneTestAccess::InitTextures(Scene, Device);
		Engine().RegisterPool(Scene.GetTextures());
		Engine().AttachGpuDevice(&DeviceToken);
		Scene.GetTextures().Attach(Engine().GetIoDispatcher(), World.Manager().GetDesc().Gpu);
		Installed.emplace(Scene.GetTextures());
		Scene.SetAssets(&World.Assets());
		bAttached = true;
		return ::testing::AssertionSuccess();
	}

	void Frame (std::initializer_list<assets::HAsset> Drawn)
	{
		World.Frame();
		Engine().TickGpu(Render);
		Waits.clear();
		(void)test::CGpuSceneTestAccess::Update(Scene, Drawn);
	}

	bool FramesUntil (std::initializer_list<assets::HAsset> Drawn, TFunctionRef<bool ()> Done)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(20.0);
		while (!Done())
		{
			if (std::chrono::steady_clock::now() > deadline)
			{
				return false;
			}
			Frame(Drawn);
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		return true;
	}

	CMaterialStage World;
	test::CFakeIoBackend Fake;
	std::unique_ptr<platform::IIoBackend> Inner;
	test::CFakeTextureDevice Device;
	graphics::CGpuScene Scene;
	std::optional<assets::CScopedTexturePool> Installed;
	graphics::CRenderContext Render;
	std::vector<platform::SNativeFence> Waits;
	assets::TAssetPtr<SMaterial> Material;
	int DeviceToken = 0;
	bool bAttached = false;
};
}

// M9a decision 32 through the real registry (replacing M8's retry of a caller default string, which went with the strings):
// a material document's albedo texture is its payload's id, which the GPU scene claims - the image built, loaded and
// published - and the row's index is the pool's SRV for it.
TEST(MaterialTypeTest, AMaterialDocumentsTextureIsClaimedByItsIdThroughTheRealRegistryAndPublishedIntoItsRow)
{
	FRT_TEST_MEMORY_POOL();
	using test::CGpuSceneTestAccess;
	SStageClaimWorld world("Матеріал 材质 текстура");
	const std::filesystem::path image = world.World.Content("Текстури/Мох.tga");
	ASSERT_TRUE(WriteAsset(image, MakeTga(), GuidMoss));
	const FString body = FString::Format("albedo: {{ texture: {{ $asset: {} }} }}\nroughness: 0.5\n", FStringView(GuidMoss));
	ASSERT_TRUE(WriteAsset(world.World.Content("Матеріали/Мох.frt"), MaterialDocument(body.View()).View(), GuidA));
	ASSERT_TRUE(world.Start());
	{
		assets::SLoadingPhaseScope phase = world.World.Manager().BeginLoadingPhase("BuildWorld");
		world.Material = world.World.Library.LoadOrCreateMaterial(world.World.Content("Матеріали/Мох.frt"), SMaterial {});
		ASSERT_TRUE(phase.End(30.0));
	}
	ASSERT_TRUE(world.Material.IsReady());
	EXPECT_EQ(world.Material->BaseColorTexture.Id, IdOf(GuidMoss)) << "the payload holds the texture's id";
	EXPECT_TRUE(world.Material->Flags.HasFlag(EMaterialFlags::UseBaseColorTexture));
	const assets::HAsset material = world.Material.GetSlot();
	world.Frame({ material });
	const assets::HAsset slot = CGpuSceneTestAccess::ClaimSlot(world.Scene, material, 0u);
	ASSERT_TRUE(slot.IsValid());
	EXPECT_EQ(assets::CSlotTable::GetCurrent()->GetId64(slot), IdOf(GuidMoss));
	ASSERT_TRUE(world.FramesUntil({ material }, [&] { return world.Scene.GetTextures().GetSlotState(slot).bPublished; }))
		<< "built, loaded and published";
	world.Frame({ material });
	EXPECT_EQ(CGpuSceneTestAccess::TableRow(world.Scene, material).BaseColorTexture, world.Scene.GetTextures().GetSrv(slot));
}
#endif
#endif
