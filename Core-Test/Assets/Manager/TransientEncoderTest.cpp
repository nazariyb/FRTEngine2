// Assets made at run time through CAssetManager::RegisterTransient (AssetManager.h, TransientEncoder.h; AssetManager-Design
// §8.14, §10.7, §6.7) over the fake catalog, with the engine's own data-asset and material loaders. Invariants:
// - What the payload held is what the slot serves, field by field, as if a document with these values had been built: a
//   hard reference reads its target through TAssetRef::Get and holds it for the transient's life, a soft one keeps its id
//   and loads nothing. Transient and EditorOnly fields are not written.
// - A hard reference must name an asset with a file that is loaded now and of the type its field names. Any other is refused
//   with one LOAD001 naming the field's path and the caller's line, and nothing is registered. A type of another role is
//   refused with one error.
// - A registered payload is a default object afterwards, a refused one is untouched.
// - One identity with equal content is one slot; with other content each registration has its own values and a collision is
//   logged once. After the last handle the slot is freed. An identity without a generator asserts.
// - The caller's line is the slot's first requester: the leak report and a LOAD001 of the slot name it.
// - After a module reload a held transient is built again from what was registered, by the new module's code, in its slot;
//   what only it held is still there. When its type's schema changed it stays Unbound, with one LOAD001. The same content
//   registered while the slot is Unbound, or before a frame finished its new load, is that slot, Ready on return; other
//   content registered while it is Unbound gets a slot of its own, and no collision line.
// Every wait is bounded (10 s).
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/BenchmarkBudget.h"
#include "Assets/Manager/ManagerTestTypes.h"
#include "Assets/Runtime/FakeCatalog.h"
#include "Log/LogCapture.h"
#include "Reflect/ScopedTestTypes.h"

#include "Asserts.h"
#include "Assets/AssetId.h"
#include "Assets/AssetRef.h"
#include "Assets/AssetTypes.h"
#include "Assets/Manager/AssetManager.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Runtime/AssetPtr.h"
#include "Assets/Runtime/SlotApi.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Types/CookedContainer.h"
#include "Assets/Types/DataAssetType.h"
#include "BuildConfig.h"
#include "Graphics/Render/Material.h"
#include "Platform/Platform.h"
#include "Reflect/CookedWriter.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;
using test::CStreamableTestWorld;
using test::SStreamableWorldDesc;
using test::TestGuid;
using test::TestId;
using test::manager::CManagerTestTypes;
using test::manager::SAmmoRow;
using test::manager::SCharacter;
using test::manager::SPart;
using test::manager::SSkin;
using test::manager::SWeapon;


// Hard references where a path has to say more than a field's name, and fields the cook leaves out. A gadget in three
// builds of one module: as first built, rebuilt with the same schema (its not serialized member tells the code that
// made it), and with another schema.
namespace transienttest
{
struct SSocket
{
	FString Label;
	TAssetRef<SPart> Part;
};


// The cook writes its sockets by their labels, in whatever order they are here.
struct SLoadout
{
	TArray<SSocket> Sockets;
};


struct SHeavyPart : SPart
{
	int32 Mounts = 2;
};


struct SRig
{
	TArray<SSocket> Sockets;
	TStringMap<TAssetRef<SPart>> ByName;
	std::optional<TAssetRef<SPart>> Spare;
	TRowRef<SAmmoRow> Ammo;
	TAssetRef<SPart> Draft;
	TAssetRef<SPart> Preview;
	int32 Cache = 3;
};


// A type renamed since the code that still registers the old one was built.
struct SBadgeOld
{
	int32 Level = 1;
};


struct SBadge
{
	int32 Level = 1;
};


struct SGadget
{
	int32 Count = 1;
	FString Label;
	TAssetRef<SPart> Part;
	int32 Build = 1;
};


struct SGadgetRebuilt
{
	int32 Count = 1;
	FString Label;
	TAssetRef<SPart> Part;
	int32 Build = 2;
};


struct SGadgetChanged
{
	int32 Count = 1;
	FString Label;
	TAssetRef<SPart> Part;
	double Extra = 0.5;
};
}


FRT_DECLARE_TYPE(transienttest::SSocket, "TransientTest.Socket");
FRT_DECLARE_TYPE(transienttest::SHeavyPart, "TransientTest.HeavyPart");
FRT_DECLARE_TYPE(transienttest::SLoadout, "TransientTest.Loadout");
FRT_DECLARE_TYPE(transienttest::SRig, "TransientTest.Rig");
FRT_DECLARE_TYPE(transienttest::SBadgeOld, "TransientTest.BadgeOld");
FRT_DECLARE_TYPE(transienttest::SBadge, "TransientTest.Badge");
FRT_DECLARE_TYPE(transienttest::SGadget, "TransientTest.Gadget");
FRT_DECLARE_TYPE(transienttest::SGadgetRebuilt, "TransientTest.Gadget");
FRT_DECLARE_TYPE(transienttest::SGadgetChanged, "TransientTest.Gadget");

FRT_REFLECT_STRUCT(transienttest::SSocket)
	FRT_FIELD(Label)
	FRT_FIELD(Part)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(transienttest::SLoadout, meta::DataAsset)
	FRT_FIELD(Sockets, meta::Keyed("Label"))
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(transienttest::SHeavyPart, meta::DataAsset, meta::Base<SPart>())
	FRT_FIELD(Mounts)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(transienttest::SRig, meta::DataAsset)
	FRT_FIELD(Sockets)
	FRT_FIELD(ByName)
	FRT_FIELD(Spare)
	FRT_FIELD(Ammo)
	FRT_FIELD(Draft, meta::NoCook)
	FRT_FIELD(Preview, meta::EditorOnly)
	FRT_TRANSIENT(Cache)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(transienttest::SBadgeOld, meta::DataAsset)
	FRT_FIELD(Level)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(transienttest::SBadge, meta::DataAsset, meta::FormerTypeNames("TransientTest.BadgeOld"))
	FRT_FIELD(Level)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(transienttest::SGadget, meta::DataAsset)
	FRT_FIELD(Count)
	FRT_FIELD(Label)
	FRT_FIELD(Part)
	FRT_TRANSIENT(Build)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(transienttest::SGadgetRebuilt, meta::DataAsset)
	FRT_FIELD(Count)
	FRT_FIELD(Label)
	FRT_FIELD(Part)
	FRT_TRANSIENT(Build)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(transienttest::SGadgetChanged, meta::DataAsset)
	FRT_FIELD(Count)
	FRT_FIELD(Label)
	FRT_FIELD(Part)
	FRT_FIELD(Extra)
FRT_REFLECT_END()

using transienttest::SBadge;
using transienttest::SBadgeOld;
using transienttest::SGadget;
using transienttest::SGadgetChanged;
using transienttest::SGadgetRebuilt;
using transienttest::SLoadout;
using transienttest::SHeavyPart;
using transienttest::SRig;
using transienttest::SSocket;


namespace
{
uint32 CountLines (const test::CLogCapture& Capture, FStringView Needle)
{
	uint32 count = 0u;
	for (const test::CLogCapture::SEntry& entry : Capture.GetEntries())
	{
		count += entry.Line.Contains(Needle) ? 1u : 0u;
	}
	return count;
}

// What a failed count prints.
FString DescribeLines (const test::CLogCapture& Capture)
{
	FString text;
	for (const test::CLogCapture::SEntry& entry : Capture.GetEntries())
	{
		text += entry.Line;
	}
	return text;
}

FString CallerOf (const std::source_location& Where)
{
	return FString::Format("TransientEncoderTest.cpp:{}", Where.line());
}

SStreamableWorldDesc OverTheEnginesTypes (SStreamableWorldDesc Desc)
{
	Desc.AssetTypes = &CAssetTypeRegistry::Get();
	Desc.Name = "Transient";
	return Desc;
}

// The Header chunk a part's document would be built into.
FString CookPart (reflect::TypeId Type, int32 Weight)
{
	const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
	const reflect::STypeInfo* const info = types.Get(Type);
	const SPart part { Weight };
	std::vector<uint8> stream;
	EXPECT_TRUE(reflect::cooked::WriteValue(types, Type, &part, reflect::cooked::EVariant::Cook, {}, stream));
	SCookedDataHeader header;
	header.TypeVersion = DataAssetTypeVersion;
	header.TypeId = GetCookedTypeId(info->Name);
	header.SchemaHash = GetCookedHashPrefix(info->Schema.SchemaHashCook);
	std::vector<uint8> bytes;
	WriteCookedDataChunk(header, {}, stream, bytes);
	return FString(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}


// An asset manager over the fake catalog whose streamable manager runs the engine's asset types.
class CTransientWorld
{
public:
	explicit CTransientWorld (const SStreamableWorldDesc& Desc = {})
		: World(OverTheEnginesTypes(Desc))
		, Manager(SAssetManagerDesc { .Catalog = &World.Catalog, .Streamable = &World.Get() })
	{}

	// The part with a file that TestId(N) names.
	SAssetId64 AddPart (uint32 N, int32 Weight)
	{
		const reflect::TypeId type = test::CScopedTestTypes::Find<SPart>();
		World.AddChunks(TestId(N), { CookPart(type, Weight) });
		World.Catalog.Add(
			SAssetId { TestGuid(N), 0u }, EAssetTypeIndex::DataAsset, type,
			FString::Format("/Project/Parts/{}.frt", N));
		return TestId(N);
	}

	// The same, loaded and held by the returned handle.
	CStreamableHandle LoadPart (uint32 N, int32 Weight)
	{
		const SAssetId64 id = AddPart(N, Weight);
		CStreamableHandle handle = World.Get().Request(std::span<const SAssetId64>(&id, 1u), ELoadPriority::High);
		EXPECT_TRUE(handle.WaitUntilComplete(10.0));
		EXPECT_EQ(World.StateOf(handle.GetSlot()), EAssetState::Ready)
			<< FString(World.Table.GetErrorText(handle.GetSlot())).CStr();
		World.Pump();
		return handle;
	}

	// A loaded asset of Type, though with the bytes of an empty file: a reference is checked against what its slot says it is.
	CStreamableHandle LoadStandIn (uint32 N, reflect::TypeId Type, reflect::TypeId RowType = reflect::InvalidTypeId)
	{
		SBuildOutputs raw;
		WriteRawOutputs({}, raw);
		std::vector<FString> chunks;
		for (const SBuildOutputValue& value : raw.Values)
		{
			chunks.emplace_back(
				reinterpret_cast<const char*>(value.Bytes.data()), static_cast<uint32>(value.Bytes.size()));
		}
		World.AddChunks(TestId(N), std::move(chunks));
		World.Catalog.Add(
			SAssetId { TestGuid(N), 0u }, EAssetTypeIndex::Raw, Type, FString::Format("/Project/StandIns/{}.frt", N),
			RowType);
		const SAssetId64 id = TestId(N);
		CStreamableHandle handle = World.Get().Request(std::span<const SAssetId64>(&id, 1u), ELoadPriority::High);
		EXPECT_TRUE(handle.WaitUntilComplete(10.0));
		EXPECT_EQ(World.StateOf(handle.GetSlot()), EAssetState::Ready)
			<< FString(World.Table.GetErrorText(handle.GetSlot())).CStr();
		World.Pump();
		return handle;
	}

	// An asset with a file that is not loaded: only its record.
	SAssetId64 Describe (uint32 N, EAssetTypeIndex AssetType, reflect::TypeId Type, FStringView Path)
	{
		World.Catalog.Add(SAssetId { TestGuid(N), 0u }, AssetType, Type, Path);
		return TestId(N);
	}

	[[nodiscard]] bool WaitForState (HAsset Slot, EAssetState State)
	{
		return World.Get().PumpUntil([&] { return World.StateOf(Slot) == State; }, 10.0);
	}

	CStreamableTestWorld World;
	CAssetManager Manager;
};


uint32 CountChanges (CTransientWorld& World, HAsset Slot, EAssetChange Change)
{
	uint32 count = 0u;
	for (const SStreamableChange& entry : World.World.Get().GetChanges())
	{
		count += entry.Slot == Slot && entry.Change == Change ? 1u : 0u;
	}
	return count;
}

SWeapon MakeWeapon ()
{
	SWeapon weapon;
	weapon.bSilenced = true;
	weapon.Damage = -42;
	weapon.Spread = 0.375f;
	weapon.FireMode = test::manager::EFireMode::Auto;
	weapon.Range = 1234.0625;
	weapon.DisplayName = "Гвинтівка 步枪";
	weapon.Maker = "Арсенал";
	weapon.Traits = { FString("Rare"), FString(""), FString("Двозарядна") };
	weapon.Slots = static_cast<test::manager::EWeaponSlot>(5u);   // Scope and Barrel
	weapon.Price = 7;
	return weapon;
}

SGadget MakeGadget (int32 Count, FStringView Label, SAssetId64 Part = {})
{
	SGadget gadget;
	gadget.Count = Count;
	gadget.Label = Label;
	gadget.Part.Id = Part;
	gadget.Build = 77;   // not serialized: the slot has what its code sets
	return gadget;
}
}


// ---------------- What the slot serves ----------------

// A data asset with numbers, texts, an array, flags, a nested struct and references of each kind comes back equal, Ready on
// return, without a read. Its hard reference is read through TAssetRef::Get while the caller's own handle of the part is
// gone, since the transient holds the part; soft references keep their ids and start nothing. The last handle goes and
// the next Pump frees the transient and gives the part back.
TEST(AssetManagerTransient, ADataAssetComesBackFieldByFieldAndHoldsWhatItsHardReferenceNames)
{
	FRT_TEST_MEMORY_POOL();
	const CManagerTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	CTransientWorld world;
	CStreamableHandle part = world.LoadPart(1u, 17);
	const HAsset partSlot = part.GetSlot();
	SWeapon weapon = MakeWeapon();
	weapon.Frame.Id = TestId(1u);
	weapon.Icon.Id = world.AddPart(2u, 5);
	weapon.Skin.Decal.Id = TestId(1u);   // the asset the hard reference names, softly: one import
	weapon.Skin.Stickers = {
		TSoftAssetRef<SPart> { TestId(2u) },
		TSoftAssetRef<SPart> {},
		TSoftAssetRef<SPart> { TestId(1u) }
	};
	weapon.Owner.Id = world.Describe(3u, EAssetTypeIndex::DataAsset, types.Character, "/Project/Characters/Hero.frt");
	weapon.Ammo.Table =
		world.Describe(4u, EAssetTypeIndex::DataTable, reflect::InvalidTypeId, "/Project/Tables/Ammo.frt");
	weapon.Ammo.RowId = 0x1234567890ABCDEFull;
	const SWeapon expected = weapon;
	const uint64 reads = world.World.Fake.GetIssuedGroupCount();
	test::CLogCapture capture;

	TAssetPtr<SWeapon> made =
		world.Manager.RegisterTransient(std::move(weapon), SDerivedIdentity { "Test.Weapon", 1u });
	ASSERT_TRUE(made.IsValid());
	ASSERT_TRUE(made.IsReady()) << FString(world.World.Table.GetErrorText(made.GetSlot())).CStr();
	const HAsset slot = made.GetSlot();
	EXPECT_EQ(made->bSilenced, expected.bSilenced);
	EXPECT_EQ(made->Damage, expected.Damage);
	EXPECT_EQ(made->Spread, expected.Spread);
	EXPECT_EQ(made->FireMode, expected.FireMode);
	EXPECT_EQ(made->Range, expected.Range);
	EXPECT_EQ(made->DisplayName, expected.DisplayName);
	EXPECT_EQ(made->Maker, expected.Maker);
	ASSERT_EQ(made->Traits.Count(), 3u);
	for (uint32 i = 0u; i < 3u; ++i)
	{
		EXPECT_EQ(made->Traits[i], expected.Traits[i]) << i;
	}
	EXPECT_EQ(made->Slots, expected.Slots);
	EXPECT_EQ(made->Price, expected.Price);
	EXPECT_EQ(made->Frame, expected.Frame);
	EXPECT_EQ(made->Icon, expected.Icon);
	EXPECT_EQ(made->Mesh, expected.Mesh) << "null";
	EXPECT_EQ(made->Skin.Decal, expected.Skin.Decal);
	EXPECT_EQ(made->Skin.Reticle, expected.Skin.Reticle);
	ASSERT_EQ(made->Skin.Stickers.Count(), 3u);
	for (uint32 i = 0u; i < 3u; ++i)
	{
		EXPECT_EQ(made->Skin.Stickers[i], expected.Skin.Stickers[i]) << i;
	}
	EXPECT_EQ(made->Owner, expected.Owner);
	EXPECT_EQ(made->Ammo, expected.Ammo);
	EXPECT_EQ(made->Manual, expected.Manual);

	part.Release();
	world.World.Pump();
	ASSERT_NE(made->Frame.Get(), nullptr) << "the transient holds the part";
	EXPECT_EQ(made->Frame.Get()->Weight, 17);
	EXPECT_EQ(world.World.CountOf(partSlot, ESlotCount::Private), 1u) << "named twice, held once";
	EXPECT_FALSE(world.World.Table.Find(TestId(2u)).IsValid()) << "a soft reference loads nothing";
	EXPECT_EQ(world.World.Fake.GetIssuedGroupCount(), reads) << "and nothing was read";
	EXPECT_EQ(CountLines(capture, "RegisterTransient"), 0u) << DescribeLines(capture).CStr();

	made = {};
	world.World.Pump();
	EXPECT_FALSE(world.World.Table.IsLive(slot)) << "freed with its last handle";
	EXPECT_EQ(world.World.CountOf(partSlot, ESlotCount::Private), 0u);
	EXPECT_EQ(world.World.StateOf(partSlot), EAssetState::Cached);
}

// Hard references inside an array of structs, a map and an optional are held - one asset once, though a former id of it names
// it too, which comes back as the id it has now - and read back. The fields the cook leaves out have the type's own defaults,
// whatever the payload had, and nothing is said of what an EditorOnly one named. A reference whose target the cook does not
// follow need not be loaded and keeps its id.
TEST(AssetManagerTransient, ReferencesInContainersAreHeldAndFieldsTheCookLeavesOutHaveTheirDefaults)
{
	FRT_TEST_MEMORY_POOL();
	const CManagerTestTypes parts;
	const test::CScopedTestTypes types { test::TypeDescOf<SRig>() };
	ASSERT_TRUE(parts.IsRegistered() && types.IsRegistered());
	CTransientWorld world;
	std::vector<CStreamableHandle> held;
	for (uint32 i = 1u; i <= 4u; ++i)
	{
		held.push_back(world.LoadPart(i, static_cast<int32>(i) * 10));
	}
	SRig rig;
	rig.Sockets = {
		SSocket { FString("Ліва"), { TestId(1u) } },
		SSocket { FString("порожня"), {} },
		SSocket { FString("Права"), { TestId(2u) } },
		SSocket { FString("Ще раз ліва"), { TestId(11u) } }
	};
	world.World.Catalog.AddAlias(TestId(11u), TestId(1u));
	rig.ByName[FString("Left")] = TAssetRef<SPart> { TestId(3u) };
	rig.Spare = TAssetRef<SPart> { TestId(4u) };
	rig.Draft.Id = world.AddPart(5u, 50);
	rig.Preview.Id = TestId(9u);   // no asset has it
	rig.Cache = 99;
	test::CLogCapture capture;
	const TAssetPtr<SRig> made = world.Manager.RegisterTransient(std::move(rig), SDerivedIdentity { "Test.Rig", 1u });
	ASSERT_TRUE(made.IsReady());
	const HAsset twice = held.front().GetSlot();
	held.clear();
	world.World.Pump();
	EXPECT_EQ(world.World.CountOf(twice, ESlotCount::Private), 1u);
	ASSERT_EQ(made->Sockets.Count(), 4u);
	EXPECT_EQ(made->Sockets[3].Part.Id, TestId(1u));
	EXPECT_EQ(made->Sockets[0].Label, FStringView("Ліва"));
	ASSERT_NE(made->Sockets[0].Part.Get(), nullptr);
	EXPECT_EQ(made->Sockets[0].Part.Get()->Weight, 10);
	EXPECT_TRUE(made->Sockets[1].Part.IsNull());
	ASSERT_NE(made->Sockets[2].Part.Get(), nullptr);
	EXPECT_EQ(made->Sockets[2].Part.Get()->Weight, 20);
	const auto left = made->ByName.find(FString("Left"));
	ASSERT_TRUE(left != made->ByName.end() && left->second.Get() != nullptr);
	EXPECT_EQ(left->second.Get()->Weight, 30);
	ASSERT_TRUE(made->Spare.has_value() && made->Spare->Get() != nullptr);
	EXPECT_EQ(made->Spare->Get()->Weight, 40);
	EXPECT_EQ(made->Draft.Id, TestId(5u)) << "NoCook";
	EXPECT_TRUE(made->Preview.IsNull()) << "EditorOnly";
	EXPECT_EQ(made->Cache, 3) << "not serialized";
	EXPECT_EQ(CountLines(capture, "RegisterTransient"), 0u) << DescribeLines(capture).CStr();
	EXPECT_FALSE(world.World.Table.Find(TestId(5u)).IsValid());
}

// A material comes back equal in every authored field, its textures the ids of their records; none of them loads.
TEST(AssetManagerTransient, AMaterialComesBackWithItsTextures)
{
	FRT_TEST_MEMORY_POOL();
	CTransientWorld world;
	const SAssetId64 colour =
		world.Describe(1u, EAssetTypeIndex::Texture, reflect::InvalidTypeId, "/Project/Textures/Rust.png");
	const SAssetId64 normal =
		world.Describe(2u, EAssetTypeIndex::Texture, reflect::InvalidTypeId, "/Project/Textures/Rust_N.png");
	graphics::SMaterial material;
	material.DiffuseAlbedo = SColor { 0.25f, 0.5f, 0.75f, 0.5f };
	material.BaseColorTexture.Id = colour;
	material.Metallic = 0.125f;
	material.Roughness = 0.625f;
	material.NormalTexture.Id = normal;
	material.NormalScale = 2.0f;
	material.OcclusionStrength = 0.75f;
	material.Emissive = SColor { 1.0f, 0.5f, 0.25f, 1.0f };
	material.EmissiveIntensity = 3.0f;
	material.AlphaMode = graphics::EAlphaMode::Mask;
	material.AlphaCutoff = 0.25f;
	material.bDoubleSided = true;
	material.SpecularFactor = 0.5f;
	material.Ior = 1.25f;
	material.Transmission = 0.375f;
	const graphics::SMaterial expected = material;

	TAssetPtr<graphics::SMaterial> made =
		world.Manager.RegisterTransient(std::move(material), SDerivedIdentity { "Test.Material", 1u });
	ASSERT_TRUE(made.IsValid());
	ASSERT_TRUE(made.IsReady()) << FString(world.World.Table.GetErrorText(made.GetSlot())).CStr();
	const auto sameColour = [] (const SColor& A, const SColor& B)
	{
		return A.R == B.R && A.G == B.G && A.B == B.B && A.A == B.A;
	};
	EXPECT_TRUE(sameColour(made->DiffuseAlbedo, expected.DiffuseAlbedo));
	EXPECT_EQ(made->BaseColorTexture, expected.BaseColorTexture);
	EXPECT_EQ(made->Metallic, expected.Metallic);
	EXPECT_EQ(made->Roughness, expected.Roughness);
	EXPECT_TRUE(made->MetallicRoughnessTexture.IsNull());
	EXPECT_EQ(made->NormalTexture, expected.NormalTexture);
	EXPECT_EQ(made->NormalScale, expected.NormalScale);
	EXPECT_EQ(made->OcclusionStrength, expected.OcclusionStrength);
	EXPECT_TRUE(sameColour(made->Emissive, expected.Emissive));
	EXPECT_EQ(made->EmissiveIntensity, expected.EmissiveIntensity);
	EXPECT_EQ(made->AlphaMode, expected.AlphaMode);
	EXPECT_EQ(made->AlphaCutoff, expected.AlphaCutoff);
	EXPECT_EQ(made->bDoubleSided, expected.bDoubleSided);
	EXPECT_EQ(made->SpecularFactor, expected.SpecularFactor);
	EXPECT_EQ(made->Ior, expected.Ior);
	EXPECT_EQ(made->Transmission, expected.Transmission);
	EXPECT_TRUE(made->Flags.HasFlag(graphics::EMaterialFlags::UseBaseColorTexture));
	EXPECT_FALSE(world.World.Table.Find(colour).IsValid()) << "its textures are soft";

	const HAsset slot = made.GetSlot();
	made = {};
	world.World.Pump();
	EXPECT_FALSE(world.World.Table.IsLive(slot));
}


// ---------------- What is refused ----------------

// A hard reference to an asset that is not loaded - one with a file, one whose build failed, one without a file - is
// refused with one LOAD001 naming the field's path and the caller's line; so is one to a transient, which is said. Nothing
// is registered, and the same payload registers once its target is loaded.
TEST(AssetManagerTransient, AHardReferenceToWhatIsNotLoadedOrIsATransientIsRefusedNamingTheFieldAndTheCaller)
{
	FRT_TEST_MEMORY_POOL();
	const CManagerTestTypes parts;
	const test::CScopedTestTypes types { test::TypeDescOf<SRig>() };
	ASSERT_TRUE(parts.IsRegistered() && types.IsRegistered());
	CTransientWorld world;
	const TAssetPtr<SPart> transient =
		world.Manager.RegisterTransient(SPart { 3 }, SDerivedIdentity { "Test.Part", 1u });
	ASSERT_TRUE(transient.IsReady());
	world.World.AddChunks(TestId(3u), { "no container" });
	const SAssetId64 broken = world.Describe(3u, EAssetTypeIndex::DataAsset, parts.Part, "/Project/Parts/Broken.frt");
	CStreamableHandle failed = world.World.Get().Request(std::span<const SAssetId64>(&broken, 1u), ELoadPriority::High);
	ASSERT_TRUE(failed.WaitUntilComplete(10.0));
	ASSERT_EQ(world.World.StateOf(failed.GetSlot()), EAssetState::Failed);
	const SAssetId64 unloaded = world.AddPart(2u, 20);
	const uint32 live = world.World.Table.GetLiveCount();

	const auto inArray = [] (SRig& Rig, SAssetId64 Id)
	{
		Rig.Sockets = { SSocket {}, SSocket { FString("b"), { Id } } };
	};
	const auto inMap = [] (SRig& Rig, SAssetId64 Id) { Rig.ByName[FString("Left")] = TAssetRef<SPart> { Id }; };
	const auto inOptional = [] (SRig& Rig, SAssetId64 Id) { Rig.Spare = TAssetRef<SPart> { Id }; };
	struct SCase
	{
		const char* Field;
		void (*Set)(SRig&, SAssetId64);
		SAssetId64 Target;
		const char* Name;
		const char* Why;
	};
	const FString transientName = FString::Format("{:016x}", transient.GetId().Value);
	const FString unknownName = FString::Format("{:016x}", TestId(9u).Value);
	const SCase cases[] = {
		{ "Sockets[1].Part", inArray, unloaded, "/Project/Parts/2.frt", "is not loaded" },
		{ "ByName.Left", inMap, broken, "/Project/Parts/Broken.frt", "failed to load" },
		{ "Spare", inOptional, TestId(9u), unknownName.CStr(), "no asset with a file has" },
		{ "Sockets[1].Part", inArray, transient.GetId(), transientName.CStr(), "is a transient" },
	};
	for (const SCase& entry : cases)
	{
		SCOPED_TRACE(FString::Format("{}: {}", entry.Field, entry.Why).CStr());
		SRig rig;
		entry.Set(rig, entry.Target);
		test::CLogCapture capture;
		const std::source_location where = std::source_location::current();
		const TAssetPtr<SRig> made =
			world.Manager.RegisterTransient(std::move(rig), SDerivedIdentity { "Test.Rig", 1u }, where);
		EXPECT_FALSE(made.IsValid());
		const FString lines = DescribeLines(capture);
		EXPECT_EQ(CountLines(capture, "LOAD001"), 1u) << lines.CStr();
		EXPECT_TRUE(lines.Contains(FString::Format("its field {} names ", entry.Field))) << lines.CStr();
		EXPECT_TRUE(lines.Contains(entry.Name)) << lines.CStr();
		EXPECT_TRUE(lines.Contains(entry.Why)) << lines.CStr();
		EXPECT_TRUE(lines.Contains(CallerOf(where))) << lines.CStr();
		EXPECT_TRUE(lines.Contains("TransientTest.Rig (Test.Rig)")) << lines.CStr();
		EXPECT_EQ(world.World.Table.GetLiveCount(), live) << "nothing registered";
	}

	CStreamableHandle loaded =
		world.World.Get().Request(std::span<const SAssetId64>(&unloaded, 1u), ELoadPriority::High);
	ASSERT_TRUE(loaded.WaitUntilComplete(10.0));
	SRig rig;
	inArray(rig, unloaded);
	const TAssetPtr<SRig> made = world.Manager.RegisterTransient(std::move(rig), SDerivedIdentity { "Test.Rig", 1u });
	ASSERT_TRUE(made.IsReady());
	EXPECT_EQ(made->Sockets[1].Part.Get()->Weight, 20);
}

// A hard reference reads its target as the type its field names, so a loaded asset of another type is refused as one that is
// not loaded is, with both types in the line: an asset of another type, a table where an asset is wanted, a table of other
// rows, an asset that a field before it names rightly. A type derived from the field's is taken, and a table of its rows.
TEST(AssetManagerTransient, AHardReferenceToALoadedAssetOfAnotherTypeIsRefusedNamingBothTypes)
{
	FRT_TEST_MEMORY_POOL();
	const CManagerTestTypes parts;
	const test::CScopedTestTypes types { test::TypeDescOf<SRig>(), test::TypeDescOf<SHeavyPart>() };
	ASSERT_TRUE(parts.IsRegistered() && types.IsRegistered());
	CTransientWorld world;
	const reflect::TypeId table = reflect::core_types::Get().DataTable;
	const CStreamableHandle part = world.LoadPart(1u, 10);
	const CStreamableHandle weapon = world.LoadStandIn(2u, parts.Weapon);
	const CStreamableHandle heavy = world.LoadStandIn(3u, test::CScopedTestTypes::Find<SHeavyPart>());
	const CStreamableHandle ammo = world.LoadStandIn(4u, table, parts.AmmoRow);
	const CStreamableHandle loot = world.LoadStandIn(5u, table, parts.LootRow);
	const uint32 live = world.World.Table.GetLiveCount();
	struct SCase
	{
		const char* Field;
		SAssetId64 Spare;
		SAssetId64 Ammo;
		const char* Is;
		const char* Wanted;
	};
	const SCase cases[] = {
		{ "Spare", TestId(2u), {}, "a ManagerTest.Weapon", "a ManagerTest.Part" },
		{ "Spare", TestId(4u), {}, "a table of ManagerTest.AmmoRow", "a ManagerTest.Part" },
		{ "Ammo", {}, TestId(5u), "a table of ManagerTest.LootRow", "a table of ManagerTest.AmmoRow" },
		{ "Ammo", TestId(1u), TestId(1u), "a ManagerTest.Part", "a table of ManagerTest.AmmoRow" },
	};
	const auto make = [] (SAssetId64 Spare, SAssetId64 Ammo)
	{
		SRig rig;
		rig.Spare = TAssetRef<SPart> { Spare };
		rig.Ammo.Table = Ammo;
		return rig;
	};
	for (const SCase& entry : cases)
	{
		SCOPED_TRACE(FString::Format("{}: {}", entry.Field, entry.Is).CStr());
		test::CLogCapture capture;
		const std::source_location where = std::source_location::current();
		EXPECT_FALSE(
			world.Manager.RegisterTransient(make(entry.Spare, entry.Ammo), SDerivedIdentity { "Test.Rig", 1u }, where)
				.IsValid());
		const FString lines = DescribeLines(capture);
		EXPECT_EQ(CountLines(capture, "LOAD001"), 1u) << lines.CStr();
		EXPECT_TRUE(lines.Contains(FString::Format("its field {} names ", entry.Field))) << lines.CStr();
		EXPECT_TRUE(lines.Contains(FString::Format("which is {}, not {}", entry.Is, entry.Wanted))) << lines.CStr();
		EXPECT_TRUE(lines.Contains(CallerOf(where))) << lines.CStr();
		EXPECT_EQ(world.World.Table.GetLiveCount(), live) << "nothing registered";
	}
	test::CLogCapture capture;
	EXPECT_TRUE(
		world.Manager.RegisterTransient(make(TestId(3u), TestId(4u)), SDerivedIdentity { "Test.Rig", 1u }).IsReady());
	EXPECT_EQ(CountLines(capture, "LOAD001"), 0u) << DescribeLines(capture).CStr();
}

// A soft reference to what has no file cannot be kept across a restart of the slot: it is empty in the slot, and one
// warning names the field and the caller. The rest of the payload registers.
TEST(AssetManagerTransient, ASoftReferenceThatNamesNoAssetWithAFileIsEmptyWithOneWarning)
{
	FRT_TEST_MEMORY_POOL();
	const CManagerTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	CTransientWorld world;
	const TAssetPtr<SPart> transient =
		world.Manager.RegisterTransient(SPart { 3 }, SDerivedIdentity { "Test.Part", 1u });
	ASSERT_TRUE(transient.IsReady());
	SWeapon weapon = MakeWeapon();
	weapon.Skin.Stickers = {
		TSoftAssetRef<SPart> { world.AddPart(2u, 5) },
		TSoftAssetRef<SPart> { transient.GetId() }
	};
	test::CLogCapture capture;
	const std::source_location where = std::source_location::current();
	const TAssetPtr<SWeapon> made =
		world.Manager.RegisterTransient(std::move(weapon), SDerivedIdentity { "Test.Weapon", 1u }, where);
	ASSERT_TRUE(made.IsReady());
	EXPECT_EQ(made->Damage, -42);
	ASSERT_EQ(made->Skin.Stickers.Count(), 2u);
	EXPECT_EQ(made->Skin.Stickers[0].Id, TestId(2u));
	EXPECT_TRUE(made->Skin.Stickers[1].IsNull());
	const FString lines = DescribeLines(capture);
	EXPECT_EQ(CountLines(capture, "its field Skin.Stickers[1] names "), 1u) << lines.CStr();
	EXPECT_TRUE(lines.Contains(CallerOf(where))) << lines.CStr();
	EXPECT_EQ(CountLines(capture, "LOAD001"), 0u) << lines.CStr();
}

// Only a type's own .cpp says its role, so a table's row and a plain struct compile: each is refused with one error that
// names the type and the caller, and an empty handle. So is a data asset whose module is not loaded, also when its name is a
// former one of a registered type: that type's fields do not describe the payload.
TEST(AssetManagerTransient, AReflectedTypeThatIsNoDataAssetIsRefusedNamingTheTypeAndTheCaller)
{
	FRT_TEST_MEMORY_POOL();
	std::optional<CManagerTestTypes> types(std::in_place);
	ASSERT_TRUE(types->IsRegistered());
	CTransientWorld world;
	const uint32 live = world.World.Table.GetLiveCount();
	const auto check = [&] (auto Payload, FStringView Type, FStringView Why)
	{
		SCOPED_TRACE(FString(Type).CStr());
		test::CLogCapture capture;
		const std::source_location where = std::source_location::current();
		EXPECT_FALSE(world.Manager.RegisterTransient(std::move(Payload), SDerivedIdentity { "Test.Refused", 1u }, where)
			.IsValid());
		const FString lines = DescribeLines(capture);
		EXPECT_EQ(capture.GetEntries().size(), 1u) << lines.CStr();
		EXPECT_EQ(CountLines(capture, FString::Format("RegisterTransient of a {} (Test.Refused) from ", Type)), 1u)
			<< lines.CStr();
		EXPECT_TRUE(lines.Contains(CallerOf(where))) << lines.CStr();
		EXPECT_TRUE(lines.Contains(Why)) << lines.CStr();
		EXPECT_EQ(world.World.Table.GetLiveCount(), live);
	};
	check(SAmmoRow {}, "ManagerTest.AmmoRow", "the type is no data asset");
	check(SSkin {}, "ManagerTest.Skin", "the type is no data asset");
	types.reset();
	check(SWeapon {}, "ManagerTest.Weapon", "the type is not registered");
	const test::CScopedTestTypes renamed { test::TypeDescOf<SBadge>() };
	ASSERT_TRUE(renamed.IsRegistered());
	world.World.Engine().OnModuleLoaded();
	check(SBadgeOld {}, "TransientTest.BadgeOld", "the type is not registered");
}

#if FRT_ASSERTIONS_ENABLED
namespace
{
// The failed assert's exit code (platform::ExitOnCrash) in the child below.
constexpr int32 EmptyIdentityAssertExit = 74;

// "Core-Test --frt-test-child=asset-manager-transient-without-a-generator": registers a part under an identity without a
// generator. Its assert ends the process with EmptyIdentityAssertExit; 0 means the registration returned.
int RunRegistrationWithoutAGenerator (std::span<const FString>)
{
	platform::ExitOnCrash(EmptyIdentityAssertExit);
	FRT_TEST_MEMORY_POOL();
	const CManagerTestTypes types;
	CTransientWorld world;
	(void)world.Manager.RegisterTransient(SPart { 1 }, SDerivedIdentity { "", 1u });
	std::fputs("the registration without a generator returned\n", stderr);
	std::fflush(stderr);
	std::_Exit(0);
}

const bool bWithoutAGeneratorRegistered =
	test::RegisterChildMode("asset-manager-transient-without-a-generator", &RunRegistrationWithoutAGenerator);
}


// An identity that does not say what made the asset asserts, in a child process the parent waits for with a deadline.
TEST(AssetManagerTransient, AnIdentityWithoutAGeneratorAsserts)
{
	const FString arguments[] = { FString(test::ChildModeSwitch) + "asset-manager-transient-without-a-generator" };
	test::CTestProcess child;
	FString error;
	ASSERT_TRUE(child.Start(platform::GetExecutablePath(), arguments, false, {}, &error)) << error.CStr();
	child.CloseInput();
	const int32 code = child.Wait(std::chrono::seconds(10));
	if (code == -1)
	{
		child.Kill();
		FAIL() << "the child did not end within 10 s\n" << child.ReadOutput().CStr() << child.ReadErrors().CStr();
	}
	const FString errors = child.ReadErrors();
	EXPECT_EQ(code, EmptyIdentityAssertExit) << child.ReadOutput().CStr() << errors.CStr();
	EXPECT_TRUE(errors.Contains("ASSERT FAILED: !Identity.Generator.IsEmpty()")) << errors.CStr();
}
#endif


// ---------------- Identity ----------------

// Equal content under one identity is one slot, though each call made its own payload; one field that differs is a slot of
// its own with its own values, and one collision line for both of its registrations. The second handle keeps the slot; once
// both are gone a registration makes a new one.
TEST(AssetManagerTransient, OneIdentityWithEqualContentIsOneSlotAndWithOtherContentTwoWithOneCollisionLine)
{
	FRT_TEST_MEMORY_POOL();
	const CManagerTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	CTransientWorld world;
	const CStreamableHandle part = world.LoadPart(1u, 17);
	const SDerivedIdentity identity { "Test.Weapon", 5u };
	const auto make = [] (int32 Damage)
	{
		SWeapon weapon = MakeWeapon();
		weapon.Damage = Damage;
		weapon.Frame.Id = TestId(1u);
		return weapon;
	};
	test::CLogCapture capture;
	TAssetPtr<SWeapon> first = world.Manager.RegisterTransient(make(10), identity);
	TAssetPtr<SWeapon> same = world.Manager.RegisterTransient(make(10), identity);
	ASSERT_TRUE(first.IsReady() && same.IsReady());
	EXPECT_EQ(same.GetSlot(), first.GetSlot());
	EXPECT_EQ(world.World.CountOf(part.GetSlot(), ESlotCount::Private), 1u);
	EXPECT_EQ(CountLines(capture, "transient identity collision"), 0u);

	const TAssetPtr<SWeapon> other = world.Manager.RegisterTransient(make(11), identity);
	const TAssetPtr<SWeapon> another = world.Manager.RegisterTransient(make(12), identity);
	ASSERT_TRUE(other.IsReady() && another.IsReady());
	EXPECT_NE(other.GetSlot(), first.GetSlot());
	EXPECT_NE(another.GetSlot(), other.GetSlot());
	EXPECT_EQ(first->Damage, 10);
	EXPECT_EQ(other->Damage, 11);
	EXPECT_EQ(another->Damage, 12);
	EXPECT_EQ(CountLines(capture, "transient identity collision: Test.Weapon"), FRT_WITH_DEV_TOOLS ? 1u : 0u)
		<< DescribeLines(capture).CStr();

	const HAsset slot = first.GetSlot();
	first = {};
	world.World.Pump();
	EXPECT_TRUE(world.World.Table.IsLive(slot)) << "the second handle holds it";
	same = {};
	world.World.Pump();
	EXPECT_FALSE(world.World.Table.IsLive(slot));
	const TAssetPtr<SWeapon> again = world.Manager.RegisterTransient(make(10), identity);
	ASSERT_TRUE(again.IsReady());
	EXPECT_NE(again.GetSlot(), slot) << "a new slot";
	EXPECT_EQ(again->Damage, 10);
}

// A keyed array is written by its keys, so two payloads that filled one in other orders are the same content: one slot, with
// the elements in the keys' order, each hard reference held once, and no collision line.
TEST(AssetManagerTransient, AKeyedArrayFilledInAnotherOrderIsTheSameContent)
{
	FRT_TEST_MEMORY_POOL();
	const CManagerTestTypes parts;
	const test::CScopedTestTypes types { test::TypeDescOf<SLoadout>() };
	ASSERT_TRUE(parts.IsRegistered() && types.IsRegistered());
	CTransientWorld world;
	const CStreamableHandle left = world.LoadPart(1u, 10);
	const CStreamableHandle right = world.LoadPart(2u, 20);
	const SSocket a { FString("a"), { TestId(1u) } };
	const SSocket b { FString("b"), { TestId(2u) } };
	const SDerivedIdentity identity { "Test.Loadout", 1u };
	test::CLogCapture capture;
	const TAssetPtr<SLoadout> first = world.Manager.RegisterTransient(SLoadout { { b, a } }, identity);
	const TAssetPtr<SLoadout> same = world.Manager.RegisterTransient(SLoadout { { a, b } }, identity);
	ASSERT_TRUE(first.IsReady() && same.IsReady());
	EXPECT_EQ(same.GetSlot(), first.GetSlot());
	EXPECT_EQ(CountLines(capture, "transient identity collision"), 0u) << DescribeLines(capture).CStr();
	ASSERT_EQ(first->Sockets.Count(), 2u);
	EXPECT_EQ(first->Sockets[0].Label, FStringView("a"));
	ASSERT_NE(first->Sockets[0].Part.Get(), nullptr);
	EXPECT_EQ(first->Sockets[0].Part.Get()->Weight, 10);
	ASSERT_NE(first->Sockets[1].Part.Get(), nullptr);
	EXPECT_EQ(first->Sockets[1].Part.Get()->Weight, 20);
	EXPECT_EQ(world.World.CountOf(left.GetSlot(), ESlotCount::Private), 1u);
	EXPECT_EQ(world.World.CountOf(right.GetSlot(), ESlotCount::Private), 1u);
}

// The call takes the payload: a named one is a default object afterwards, whether its content got a slot or shared one. A
// refused payload is as it was, so its caller loads what was missing and registers it.
TEST(AssetManagerTransient, ARegisteredPayloadIsEmptyAfterwardsAndARefusedOneIsAsItWas)
{
	FRT_TEST_MEMORY_POOL();
	const CManagerTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	CTransientWorld world;
	const SAssetId64 id = world.AddPart(1u, 17);
	SWeapon weapon = MakeWeapon();
	weapon.Frame.Id = id;
	SWeapon equal = weapon;
	const SDerivedIdentity identity { "Test.Weapon", 1u };
	EXPECT_FALSE(world.Manager.RegisterTransient(std::move(weapon), identity).IsValid()) << "its part is not loaded";
	EXPECT_EQ(weapon.DisplayName, equal.DisplayName);
	EXPECT_EQ(weapon.Traits.Count(), 3u);
	EXPECT_EQ(weapon.Frame.Id, id);

	const CStreamableHandle part = world.LoadPart(1u, 17);
	const TAssetPtr<SWeapon> made = world.Manager.RegisterTransient(std::move(weapon), identity);
	const TAssetPtr<SWeapon> same = world.Manager.RegisterTransient(std::move(equal), identity);
	ASSERT_TRUE(made.IsReady());
	EXPECT_EQ(same.GetSlot(), made.GetSlot());
	EXPECT_EQ(made->Traits.Count(), 3u);
	for (const SWeapon* const taken : { &weapon, &equal })
	{
		EXPECT_TRUE(taken->DisplayName.IsEmpty());
		EXPECT_EQ(taken->Traits.Count(), 0u);
		EXPECT_TRUE(taken->Frame.IsNull());
		EXPECT_EQ(taken->Damage, SWeapon {}.Damage);
	}

	graphics::SMaterial material;
	material.Roughness = 0.625f;
	const TAssetPtr<graphics::SMaterial> rough =
		world.Manager.RegisterTransient(std::move(material), SDerivedIdentity { "Test.Material", 1u });
	ASSERT_TRUE(rough.IsReady());
	EXPECT_EQ(rough->Roughness, 0.625f);
	EXPECT_EQ(material.Roughness, graphics::SMaterial {}.Roughness);
}

// The code that registered a transient is its slot's first requester: a ref nobody gave back is reported with that line.
TEST(AssetManagerTransient, ALeakedTransientIsReportedWithTheLineThatRegisteredIt)
{
	FRT_TEST_MEMORY_POOL();
	const CManagerTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	CTransientWorld world;
	const std::source_location where = std::source_location::current();
	const TAssetPtr<SPart> part =
		world.Manager.RegisterTransient(SPart { 2 }, SDerivedIdentity { "Test.Part", 1u }, where);
	ASSERT_TRUE(part.IsReady());
	world.World.Pump();
	FString leaks;
	EXPECT_EQ(world.World.Engine().ReportLeaks(leaks), 1u);
	EXPECT_TRUE(leaks.Contains("leaked 1 public ref(s) of ")) << leaks.CStr();
	EXPECT_TRUE(leaks.Contains(CallerOf(where))) << leaks.CStr();
}


// ---------------- A module reload ----------------

// A held transient of a module's type, over a part of a type of that module which nothing else holds, across a reload whose
// build has the same schema: both come back in their slots, the part first, with one Reloaded each and the next content
// version. The payload is one the new code made - its member that is not serialized has the new value - from the values
// registered, and its reference reads the part again. No LOAD001. Released, both go.
TEST(AssetManagerTransientBarrier, AHeldTransientOfTheSameSchemaComesBackFromItsChunkWithWhatOnlyItHeld)
{
	FRT_TEST_MEMORY_POOL();
	test::CScopedTestTypes module { test::TypeDescOf<SPart>(), test::TypeDescOf<SGadget>() };
	ASSERT_TRUE(module.IsRegistered());
	CTransientWorld world;
	CStreamableHandle part = world.LoadPart(1u, 17);
	const HAsset partSlot = part.GetSlot();
	TAssetPtr<SGadget> gadget =
		world.Manager.RegisterTransient(MakeGadget(5, "п'ять", TestId(1u)), SDerivedIdentity { "Test.Gadget", 1u });
	ASSERT_TRUE(gadget.IsReady());
	EXPECT_EQ(gadget->Build, 1);
	const HAsset slot = gadget.GetSlot();
	part.Release();
	world.World.Pump();
	ASSERT_EQ(world.World.StateOf(partSlot), EAssetState::Ready);
	test::CLogCapture capture;

	module.Release();
	EXPECT_EQ(world.World.StateOf(slot), EAssetState::Unbound);
	EXPECT_EQ(world.World.StateOf(partSlot), EAssetState::Unbound);
	EXPECT_FALSE(gadget.IsReady());
#if !FRT_BUILD_DEBUG
	EXPECT_EQ(gadget.Get(), nullptr);   // Debug asserts
#endif
	const test::CScopedTestTypes rebuilt { test::TypeDescOf<SPart>(), test::TypeDescOf<SGadgetRebuilt>() };
	ASSERT_TRUE(rebuilt.IsRegistered());
	world.World.Engine().OnModuleLoaded();
	ASSERT_TRUE(world.WaitForState(slot, EAssetState::Ready)) << DescribeLines(capture).CStr();
	EXPECT_EQ(world.World.StateOf(partSlot), EAssetState::Ready) << "its import, before it";
	world.World.Pump();
	EXPECT_EQ(CountChanges(world, slot, EAssetChange::Reloaded), 1u);
	EXPECT_EQ(CountChanges(world, partSlot, EAssetChange::Reloaded), 1u) << "the slot it had: it was never freed";
	EXPECT_EQ(assets::detail::GetContentVersion(slot), 2u);
	EXPECT_EQ(assets::detail::GetContentVersion(partSlot), 2u);
	const auto* const payload = static_cast<const SGadgetRebuilt*>(assets::detail::GetPayload(slot));
	EXPECT_EQ(payload->Count, 5);
	EXPECT_EQ(payload->Label, FStringView("п'ять"));
	EXPECT_EQ(payload->Build, 2) << "made by the new module's code";
	ASSERT_NE(payload->Part.Get(), nullptr);
	EXPECT_EQ(payload->Part.Get()->Weight, 17);
	EXPECT_EQ(world.World.CountOf(partSlot, ESlotCount::Private), 1u);
	EXPECT_EQ(CountLines(capture, "LOAD001"), 0u) << DescribeLines(capture).CStr();

	gadget = {};
	world.World.Pump();
	EXPECT_FALSE(world.World.Table.IsLive(slot));
	EXPECT_EQ(world.World.CountOf(partSlot, ESlotCount::Private), 0u);
}


namespace
{
// The reload of the test below; bFrameBetween: a frame passes without the module, as after a build that failed.
void ReloadWithAnotherSchema (bool bFrameBetween)
{
	FRT_TEST_MEMORY_POOL();
	const CManagerTestTypes parts;
	test::CScopedTestTypes module { test::TypeDescOf<SGadget>() };
	ASSERT_TRUE(parts.IsRegistered() && module.IsRegistered());
	CTransientWorld world;
	const CStreamableHandle part = world.LoadPart(1u, 17);
	const SDerivedIdentity identity { "Test.Gadget", 1u };
	const std::source_location where = std::source_location::current();
	TAssetPtr<SGadget> gadget = world.Manager.RegisterTransient(MakeGadget(5, "five", TestId(1u)), identity, where);
	ASSERT_TRUE(gadget.IsReady());
	const HAsset slot = gadget.GetSlot();
	test::CLogCapture capture;

	module.Release();
	if (bFrameBetween)
	{
		world.World.Pump();
		EXPECT_EQ(world.World.CountOf(part.GetSlot(), ESlotCount::Private), 1u) << "it may still come back";
	}
	const test::CScopedTestTypes changed { test::TypeDescOf<SGadgetChanged>() };
	ASSERT_TRUE(changed.IsRegistered());
	world.World.Engine().OnModuleLoaded();
	world.World.Pump();
	world.World.Engine().OnModuleLoaded();
	world.World.Pump();
	EXPECT_EQ(world.World.StateOf(slot), EAssetState::Unbound);
	EXPECT_FALSE(gadget.IsReady());
#if !FRT_BUILD_DEBUG
	EXPECT_EQ(gadget.Get(), nullptr);   // Debug asserts
#endif
	const FString lines = DescribeLines(capture);
	EXPECT_EQ(CountLines(capture, "LOAD001"), 1u) << "said once: " << lines.CStr();
	EXPECT_TRUE(lines.Contains("its type has another schema after the module load")) << lines.CStr();
	EXPECT_TRUE(lines.Contains(CallerOf(where))) << lines.CStr();
	EXPECT_EQ(world.World.CountOf(part.GetSlot(), ESlotCount::Private), 0u) << "it needs its import no more";

	SGadgetChanged next;
	next.Count = 6;
	next.Extra = 2.5;
	next.Part.Id = TestId(1u);
	const TAssetPtr<SGadgetChanged> made = world.Manager.RegisterTransient(std::move(next), identity);
	ASSERT_TRUE(made.IsReady());
	EXPECT_NE(made.GetSlot(), slot);
	EXPECT_EQ(made->Extra, 2.5);
	EXPECT_EQ(CountLines(capture, "transient identity collision"), 0u);
	gadget = {};
	world.World.Pump();
	EXPECT_FALSE(world.World.Table.IsLive(slot));
	EXPECT_TRUE(made.IsReady());
	next = SGadgetChanged {};
	next.Count = 6;
	next.Extra = 2.5;
	next.Part.Id = TestId(1u);
	EXPECT_EQ(world.Manager.RegisterTransient(std::move(next), identity).GetSlot(), made.GetSlot())
		<< "the identity names the new slot";
}
}


// A reload whose build changed the type's schema, at once or after frames without the module: nothing can turn the registered
// value into the new layout, so the slot stays Unbound, with one LOAD001 that names the code that registered it and why,
// however many modules load after it. It is safe to ask and to hold; its import is let go; the module's next registration
// under that identity gets a slot of its own without a collision line; and the old one is freed with its last handle.
TEST(AssetManagerTransientBarrier, AHeldTransientOfAnotherSchemaStaysUnboundWithOneLoad001)
{
	for (const bool bFrameBetween : { false, true })
	{
		SCOPED_TRACE(bFrameBetween ? "after a frame without the module" : "at once");
		ReloadWithAnotherSchema(bFrameBetween);
	}
}

// A module registers what it needs again as it loads, before the manager hears of the load. With the content the slot was
// registered with, the held Unbound slot comes back at once and is shared, its import with it; with other content the
// registration gets a slot of its own, which the identity names from then on, and no collision line - and the old one
// comes back on its own once the load is announced.
TEST(AssetManagerTransientBarrier, TheSameContentRegisteredWhileUnboundRevivesTheSlotAndOtherContentGetsItsOwn)
{
	FRT_TEST_MEMORY_POOL();
	const CManagerTestTypes parts;
	ASSERT_TRUE(parts.IsRegistered());
	for (const bool bSameContent : { true, false })
	{
		SCOPED_TRACE(bSameContent ? "the same content" : "other content");
		test::CScopedTestTypes module { test::TypeDescOf<SGadget>() };
		ASSERT_TRUE(module.IsRegistered());
		CTransientWorld world;
		const CStreamableHandle part = world.LoadPart(1u, 17);
		const SDerivedIdentity identity { "Test.Gadget", 1u };
		const TAssetPtr<SGadget> gadget = world.Manager.RegisterTransient(MakeGadget(5, "five", TestId(1u)), identity);
		ASSERT_TRUE(gadget.IsReady());
		const HAsset slot = gadget.GetSlot();
		test::CLogCapture capture;

		module.Release();
		world.World.Pump();   // the build failed: frames go on without the module
		ASSERT_EQ(world.World.StateOf(slot), EAssetState::Unbound);
		EXPECT_EQ(world.World.CountOf(part.GetSlot(), ESlotCount::Private), 1u)
			<< "it may come back: it keeps its import";
		const test::CScopedTestTypes rebuilt { test::TypeDescOf<SGadget>() };
		ASSERT_TRUE(rebuilt.IsRegistered());
		const TAssetPtr<SGadget> again =
			world.Manager.RegisterTransient(MakeGadget(bSameContent ? 5 : 6, "five", TestId(1u)), identity);
		ASSERT_TRUE(again.IsReady());
		if (bSameContent)
		{
			EXPECT_EQ(again.GetSlot(), slot) << "revived and shared";
			ASSERT_TRUE(gadget.IsReady());
			EXPECT_EQ(gadget->Count, 5);
			EXPECT_EQ(world.World.CountOf(part.GetSlot(), ESlotCount::Private), 1u);
		}
		else
		{
			EXPECT_NE(again.GetSlot(), slot);
			EXPECT_EQ(again->Count, 6);
			EXPECT_EQ(world.World.StateOf(slot), EAssetState::Unbound);
			EXPECT_EQ(
				world.Manager.RegisterTransient(MakeGadget(6, "five", TestId(1u)), identity).GetSlot(), again.GetSlot())
				<< "the identity names the new slot";
		}
		world.World.Engine().OnModuleLoaded();
		ASSERT_TRUE(world.WaitForState(slot, EAssetState::Ready));
		world.World.Pump();
		ASSERT_TRUE(gadget.IsReady());
		EXPECT_EQ(gadget->Count, 5);
		EXPECT_EQ(assets::detail::GetContentVersion(slot), 2u) << "made again once";
		EXPECT_EQ(CountLines(capture, "transient identity collision"), 0u) << DescribeLines(capture).CStr();
		EXPECT_EQ(CountLines(capture, "LOAD001"), 0u) << DescribeLines(capture).CStr();
	}
}

// The same content registered once the load is announced and before a frame passed: the held slot is loading again, and the
// registration ends that load at once and shares the slot. It is made again once, and what the worker had begun is dropped.
TEST(AssetManagerTransientBarrier, TheSameContentRegisteredRightAfterTheLoadIsSharedReadyOnReturn)
{
	FRT_TEST_MEMORY_POOL();
	const CManagerTestTypes parts;
	test::CScopedTestTypes module { test::TypeDescOf<SGadget>() };
	ASSERT_TRUE(parts.IsRegistered() && module.IsRegistered());
	CTransientWorld world;
	const CStreamableHandle part = world.LoadPart(1u, 17);
	const SDerivedIdentity identity { "Test.Gadget", 1u };
	const TAssetPtr<SGadget> gadget = world.Manager.RegisterTransient(MakeGadget(5, "five", TestId(1u)), identity);
	ASSERT_TRUE(gadget.IsReady());
	const HAsset slot = gadget.GetSlot();
	world.World.Pump();
	test::CLogCapture capture;

	module.Release();
	const test::CScopedTestTypes rebuilt { test::TypeDescOf<SGadgetRebuilt>() };
	ASSERT_TRUE(rebuilt.IsRegistered());
	world.World.Engine().OnModuleLoaded();
	ASSERT_FALSE(gadget.IsReady()) << "no frame finished its load";
	SGadgetRebuilt payload;
	payload.Count = 5;
	payload.Label = "five";
	payload.Part.Id = TestId(1u);
	const TAssetPtr<SGadgetRebuilt> again = world.Manager.RegisterTransient(std::move(payload), identity);
	ASSERT_TRUE(again.IsReady());
	EXPECT_EQ(again.GetSlot(), slot);
	EXPECT_EQ(again->Count, 5);
	EXPECT_EQ(again->Build, 2) << "made by the new module's code";
	EXPECT_EQ(assets::detail::GetContentVersion(slot), 2u);
	uint32 reloaded = 0u;
	for (uint32 frame = 0u; frame < 3u; ++frame)
	{
		(void)world.World.Get().PumpUntil([&] { return world.Manager.GetStreamableManager().IsIdle(); }, 10.0);
		world.World.Pump();
		reloaded += CountChanges(world, slot, EAssetChange::Reloaded);
	}
	EXPECT_EQ(reloaded, 1u);
	EXPECT_EQ(assets::detail::GetContentVersion(slot), 2u) << "and not again by the decode that was under way";
	EXPECT_EQ(world.World.CountOf(part.GetSlot(), ESlotCount::Private), 1u);
	EXPECT_EQ(CountLines(capture, "transient identity collision"), 0u) << DescribeLines(capture).CStr();
	EXPECT_EQ(CountLines(capture, "LOAD001"), 0u) << DescribeLines(capture).CStr();
}

// Deterministic streaming over registrations: what publishes in which frame is a function of the calls and their frames
// alone, whatever order the reads of the parts complete in, and a module reload in between brings the parts and the
// transients over them back in one order, each part before its transient.
TEST(AssetManagerTransientBarrier, DeterministicStreamingPublishesRegistrationsAndTheirReloadInOneOrder)
{
	FRT_TEST_MEMORY_POOL();
	struct SEvent
	{
		uint64 Frame = 0u;
		FString Name;
		EAssetChange Change = EAssetChange::Published;
		uint32 ContentVersion = 0u;

		bool operator== (const SEvent&) const = default;
	};
	const auto run = [] (uint64 Seed)
	{
		std::vector<SEvent> sequence;
		test::CScopedTestTypes module { test::TypeDescOf<SPart>(), test::TypeDescOf<SGadget>() };
		SStreamableWorldDesc desc;
		desc.Seed = Seed;
		desc.LateFraction = 0.3;
		desc.LateDelayMs = 4.0;
		CTransientWorld world(desc);
		world.World.Engine().SetDeterministic(true, 1u);
		std::vector<std::pair<HAsset, FString>> names;
		const auto pump = [&]
		{
			world.World.Pump();
			for (const SStreamableChange& change : world.World.Get().GetChanges())
			{
				FString name("?");
				for (const auto& [slot, text] : names)
				{
					name = slot == change.Slot ? text : name;
				}
				sequence.push_back(SEvent { world.World.Frame, name, change.Change, change.ContentVersion });
			}
		};
		std::vector<SAssetId64> ids;
		for (uint32 i = 1u; i <= 6u; ++i)
		{
			ids.push_back(world.AddPart(i, static_cast<int32>(i)));
		}
		CStreamableHandle parts = world.World.Get().Request(ids);
		for (uint32 i = 0u; i < 6u; ++i)
		{
			names.emplace_back(parts.GetSlot(i), FString::Format("part {}", i + 1u));
		}
		while (!parts.IsComplete() && world.World.Frame < 60u)
		{
			pump();
		}
		std::vector<TAssetPtr<SGadget>> gadgets;
		for (uint32 i = 6u; i > 0u; --i)
		{
			gadgets.push_back(world.Manager.RegisterTransient(
				MakeGadget(static_cast<int32>(i), "g", TestId(i)), SDerivedIdentity { "Test.Gadget", i }));
			names.emplace_back(gadgets.back().GetSlot(), FString::Format("gadget {}", i));
		}
		parts.Release();
		gadgets.erase(gadgets.begin() + 1);   // gadget 5 goes, and part 5 with it
		pump();
		module.Release();
		const test::CScopedTestTypes rebuilt { test::TypeDescOf<SPart>(), test::TypeDescOf<SGadget>() };
		world.World.Engine().OnModuleLoaded();
		const auto allReady = [&]
		{
			return std::all_of(
				gadgets.begin(), gadgets.end(), [] (const TAssetPtr<SGadget>& Gadget) { return Gadget.IsReady(); });
		};
		for (uint32 frame = 0u; frame < 60u && !allReady(); ++frame)
		{
			pump();
		}
		pump();
		EXPECT_TRUE(allReady()) << "the reload did not end in deterministic streaming";
		return sequence;
	};
	const std::vector<SEvent> first = run(1u);
	ASSERT_FALSE(first.empty());
	for (uint64 seed = 2u; seed <= 5u; ++seed)
	{
		const std::vector<SEvent> other = run(seed);
		ASSERT_EQ(other.size(), first.size());
		for (size_t i = 0u; i < first.size(); ++i)
		{
			EXPECT_TRUE(other[i] == first[i])
				<< "entry " << i << ", seed " << seed << ": " << other[i].Name.CStr() << " in frame " << other[i].Frame
				<< ", with seed 1 " << first[i].Name.CStr() << " in frame " << first[i].Frame;
		}
	}
	// The reload's part of the sequence: the pairs in registration order, each part before the gadget over it.
	std::vector<FString> order;
	for (const SEvent& event : first)
	{
		if (event.Change == EAssetChange::Reloaded)
		{
			order.push_back(event.Name);
			EXPECT_EQ(event.ContentVersion, 2u) << event.Name.CStr();
		}
	}
	EXPECT_EQ(
		order,
		(std::vector<FString> {
			"part 6", "gadget 6", "part 4", "gadget 4", "part 3", "gadget 3", "part 2", "gadget 2", "part 1", "gadget 1"
		}));
}


// ---------------- What it costs ----------------

// The time of one registration, for the record: a material, and a data asset of about 1 KB with one hard reference. Each is
// timed over 1000 registrations of distinct content that stay held. The figures are reported, never judged.
TEST(AssetManagerTransientBenchmark, RegisterTransientOfAMaterialAndOfAOneKilobyteDataAsset)
{
	FRT_TEST_MEMORY_POOL();
	const CManagerTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	CTransientWorld world;
	const CStreamableHandle part = world.LoadPart(1u, 17);
	constexpr uint32 Count = 1000u;
	const auto measure = [] (const char* Median, const char* Percentile, auto&& Register)
	{
		std::vector<double> times;
		times.reserve(Count);
		for (uint32 i = 0u; i < Count; ++i)
		{
			const auto start = std::chrono::steady_clock::now();
			Register(i);
			times.push_back(
				std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count());
		}
		std::sort(times.begin(), times.end());
		bench::CheckBudget("[transient]", Median, times[Count / 2u], bench::SBudget {}, "us", "", false);
		bench::CheckBudget("[transient]", Percentile, times[Count * 95u / 100u], bench::SBudget {}, "us", "", false);
	};
	std::vector<TAssetPtr<graphics::SMaterial>> materials(Count);
	std::vector<TAssetPtr<SWeapon>> weapons(Count);
	measure("MaterialMedianUs", "MaterialP95Us", [&] (uint32 I)
	{
		graphics::SMaterial material;
		material.Roughness = static_cast<float>(I) / static_cast<float>(Count);
		materials[I] = world.Manager.RegisterTransient(std::move(material), SDerivedIdentity { "Test.Material", I });
	});
	std::vector<SWeapon> payloads(Count);
	for (uint32 i = 0u; i < Count; ++i)
	{
		payloads[i] = MakeWeapon();
		payloads[i].Damage = static_cast<int32>(i);
		payloads[i].Frame.Id = TestId(1u);
		payloads[i].DisplayName = "A line of text as long as a description often is";
		for (uint32 trait = 0u; trait < 24u; ++trait)
		{
			payloads[i].Traits.Add(FString::Format("Trait number {} of this weapon", trait));
		}
	}
	measure("DataAssetMedianUs", "DataAssetP95Us", [&] (uint32 I)
	{
		weapons[I] = world.Manager.RegisterTransient(std::move(payloads[I]), SDerivedIdentity { "Test.Weapon", I });
	});
	EXPECT_TRUE(materials.back().IsReady() && weapons.back().IsReady());
}
