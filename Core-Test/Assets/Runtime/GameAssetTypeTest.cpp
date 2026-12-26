// Game asset types as module-owned registrations (Assets/AssetTypes.h CAssetTypeRegistry::RegisterModuleType, ReleaseModule,
// MakeModuleAssetTypeRegistrar; the streamable manager's barrier, Assets/Runtime/Unbound.cpp; AssetManager-Design §6.7 as
// amended, M9a decisions 7 and 8; piece G9), driven without a DLL: a Core-Test asset type registered as if by a module
// (a register context naming stand-in image bytes), the manager over the fake catalog and I/O backend (FakeCatalog.h), and
// the core release listener's step for asset types played by a listener of the test's (R9b wires the engine's). Invariants:
// - A module type registers after the asset stage exists, appended under a new index, bound to its own object and of its
//   module's image; the same object again returns its index; its assets load through its own Decode and Finalize.
// - Its module's barrier unloads every payload of the type once, in ReleaseImage, while the image is mapped
//   (SUnloadContext::bReleasingImage); the slot goes Unbound (the Unbound sentinel, its handle and ContentVersion kept) and,
//   after ReleaseModule, the index keeps its name but is released - its Runtime the engine-owned Unbound sentinel type, of
//   no image. A module load that did not register the type again leaves the held slot Unbound, with one LOAD001 naming
//   why, and loads nothing for it.
// - A re-registration under the same name rebinds the same index to the new object, and the resume loads the held slot
//   again in place through it: Reloaded, ContentVersion + 1.
// - A type renamed with no former name is a new index; the released index keeps its name, and its slot stays Unbound.
// - A type renamed through its FormerNames (its old name listed), renamed back to a former name of the released type's,
//   or renamed in another case takes the released index, as reflected types' FormerTypeNames keep their TypeId: the
//   held slot loads again in place through the new object, and the index answers the names a cold start would give it.
//   A registration whose names meet two types, or a type bound by another module or by the same load, is refused.
// - Two modules' types stay apart: one may not take the other's bound name, and one module's barrier unbinds only its own
//   types' slots.
// - One load of a module (its image and its build) registers one object per name: a second object under a name it
//   registered is refused with one warning, the first kept; another load of the module that no release reached (a host
//   without the release listener) rebinds the index, whether mapped at the same address or at another.
// - Refusals, each with one warning naming the type: a Core type's name (or a former name that is one), no Runtime (no
//   decoder), a GetPool() that answers a pool (asked once), a malformed name; nothing is appended.
// - MakeModuleAssetTypeRegistrar's Add registers into the process registry what RegisterModuleType accepts and refuses
//   the rest (a null type, one whose GetInfo().Runtime is another object, a Core name, a pool).
// Every wait is bounded (M9a decision 57): WaitUntilComplete(10 s), PumpUntil with 10 s.
#include <gtest/gtest.h>

#include <functional>
#include <optional>
#include <span>
#include <vector>

#include "TestCommon.h"
#include "Assets/Runtime/FakeCatalog.h"
#include "Assets/Runtime/TestAssetTypes.h"
#include "Log/LogCapture.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetId.h"
#include "Assets/AssetTypes.h"
#include "Assets/Runtime/AssetType.h"
#include "Assets/Runtime/SlotApi.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Types/TextureType.h"
#include "Engine/GameTypes.h"
#include "Platform/ModuleImage.h"
#include "Platform/ModuleRelease.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;
using test::CStreamableTestWorld;
using test::TestId;


namespace
{
// Bytes standing in for game modules' images (mutable, so no two are folded into one): no code lies in them, so a type
// is of an image because it registered from it.
uint8 GModuleA[16];
uint8 GModuleAReloaded[16];
uint8 GModuleAThird[16];
uint8 GModuleAFourth[16];
uint8 GModuleB[16];
uint8 GRegistrarModule[16];

platform::SModuleImage ImageOf (uint8 (&Bytes)[16]) noexcept
{
	return platform::SModuleImage { Bytes, Bytes + sizeof(Bytes) };
}

reflect::SRegisterContext ContextOf (uint8 (&Bytes)[16], FStringView ModuleName) noexcept
{
	return reflect::SRegisterContext { ImageOf(Bytes), platform::SCodeStamp {}, ModuleName };
}

// The same, for the build Build of the module (a code stamp whose first byte is Build).
reflect::SRegisterContext ContextOf (uint8 (&Bytes)[16], FStringView ModuleName, uint8 Build) noexcept
{
	reflect::SRegisterContext context = ContextOf(Bytes, ModuleName);
	context.CodeStamp.Bytes[0] = Build;
	return context;
}


// The core release listener's step for asset types: CAssetTypeRegistry::ReleaseModule in the barrier's ReleaseModule
// phase, after every listener's ReleaseImage (the engine's listener calls it from R9b on).
class CAssetTypeReleaseListener final : public platform::IModuleReleaseListener
{
public:
	explicit CAssetTypeReleaseListener (CAssetTypeRegistry& InRegistry)
		: Registry(InRegistry)
	{
		bAdded = platform::AddModuleReleaseListener(*this);
	}

	virtual ~CAssetTypeReleaseListener () override { (void)platform::RemoveModuleReleaseListener(*this); }

	virtual void OnModuleRelease (platform::EModuleReleasePhase Phase, const platform::SModuleImage& Image) override
	{
		if (Phase == platform::EModuleReleasePhase::ReleaseModule)
		{
			Registry.ReleaseModule(Image);
		}
	}

	bool bAdded = false;

private:
	CAssetTypeRegistry& Registry;
};


// A pool a type may name (never ticked here): what a GPU pool answers from GetPool().
class CNamedPool final : public IResidencyPool
{
public:
	[[nodiscard]] virtual FStringLiteral GetName () const override { return "Test.GpuLike"; }
	[[nodiscard]] virtual uint64 GetBudgetBytes () const override { return 0u; }
	[[nodiscard]] virtual uint64 GetResidentBytes () const override { return 0u; }
	virtual void TickCpu (const SResidencyContext& /*Context*/) override {}
	virtual uint64 Trim (uint64 /*BytesToFree*/, ETrimReason /*Reason*/) override { return 0u; }
	[[nodiscard]] virtual bool IsIdle () const override { return true; }
};


// A type that loads nothing and counts its GetPool() calls: what the refusals register.
class CCountingType final : public IAssetType
{
public:
	CCountingType (FStringView InName, IResidencyPool* InPool, bool bWithRuntime = true)
		: Name(InName)
		, Pool(InPool)
	{
		Info.Name = Name;
		Info.Runtime = bWithRuntime ? this : nullptr;
	}

	mutable uint32 PoolAsked = 0u;
	SAssetTypeInfo Info;

	[[nodiscard]] virtual const SAssetTypeInfo& GetInfo () const override { return Info; }

	virtual EDecodeResult Decode (const SDecodeInput& /*In*/, SDecodeOutput& /*Out*/) const override
	{
		return EDecodeResult::Failed;
	}

	virtual EFinalizeResult Finalize (
		SFinalizeContext& /*Ctx*/,
		SDecodeOutput&& /*In*/,
		void*& /*InOutPayload*/) const override
	{
		return EFinalizeResult::Failed;
	}

	virtual void Unload (void* /*Payload*/, SUnloadContext& /*Ctx*/) const override {}

	[[nodiscard]] virtual const void* GetPlaceholder (
		EPlaceholder /*Kind*/,
		reflect::TypeId /*Type*/,
		reflect::TypeId /*RowType*/) const override
	{
		return &Name;
	}

	[[nodiscard]] virtual IResidencyPool* GetPool () const override
	{
		++PoolAsked;
		return Pool;
	}

private:
	FString Name;
	IResidencyPool* Pool = nullptr;
};


uint32 CountWarnings (const test::CLogCapture& Capture, FStringView Needle)
{
	uint32 count = 0u;
	for (const test::CLogCapture::SEntry& entry : Capture.GetEntries())
	{
		count += entry.Level == log::ELevel::Warning && entry.Line.Contains(Needle) ? 1u : 0u;
	}
	return count;
}

uint32 CountLines (const test::CLogCapture& Capture, FStringView Needle)
{
	uint32 count = 0u;
	for (const test::CLogCapture::SEntry& entry : Capture.GetEntries())
	{
		count += entry.Line.Contains(Needle) ? 1u : 0u;
	}
	return count;
}

uint32 CountChanges (std::span<const SStreamableChange> Changes, HAsset Slot, EAssetChange Change)
{
	uint32 count = 0u;
	for (const SStreamableChange& entry : Changes)
	{
		count += entry.Slot == Slot && entry.Change == Change ? 1u : 0u;
	}
	return count;
}

// A module barrier over Image as CGameModule::Unload runs it - the engine's drain, AtUnload in place of the unload - then
// the epoch bump.
void RunBarrier (CStreamableTestWorld& World, const platform::SModuleImage& Image, std::function<void()> AtUnload = {})
{
	platform::SModuleReleaseSteps steps;
	steps.DrainPool = [&] { World.Pool.CancelAllAndDrain(); };
	steps.Unload = std::move(AtUnload);
	platform::RunModuleRelease(Image, steps);
	World.Pool.BumpEpoch();
}

// The module loaded (its types registered already), as CGameModule::Load and the asset stage tell the manager.
void NotifyLoaded (CStreamableTestWorld& World, const platform::SModuleImage& Image)
{
	platform::NotifyModuleLoaded(platform::SModuleLoadInfo { Image, {} });
	World.Engine().OnModuleLoaded();
}

// One asset of AssetType requested and held, Ready, its Published change delivered.
HAsset LoadHeld (CStreamableTestWorld& World, SAssetId64 Id, EAssetTypeIndex AssetType, FStringView Text)
{
	World.AddAsset(Id, AssetType, { FString(Text) });
	World.Handles.push_back(World.Get().Request(std::span<const SAssetId64>(&Id, 1u)));
	if (!World.Handles.back().WaitUntilComplete(10.0) || World.Handles.back().HasFailures())
	{
		return {};
	}
	World.Pump();
	return World.Handles.back().GetSlot();
}


// Releases Image's types in Registry when it goes, whatever the test's exit: the process registry never keeps an entry
// bound to a test's object after it died (entries are never removed).
struct SReleaseOnExit
{
	CAssetTypeRegistry& Registry;
	platform::SModuleImage Image;
	~SReleaseOnExit () { Registry.ReleaseModule(Image); }
};
}


// A module type registers into a registry the running manager reads, after the stage exists: appended under the next
// index, bound to the object, of its module's image (not of another); the same object again is its index. An asset of
// it loads through its own Decode and Finalize, as a Core type's does.
TEST(GameAssetTypeTest, ATypeRegisteredAfterTheStageExistsGetsAnIndexOfItsModuleAndLoadsThroughItsOwnObject)
{
	test::CTestAssetType weapon { test::CTestAssetType::EKind::Blob, "GameTest.Weapon" };
	CStreamableTestWorld world;
	CAssetTypeRegistry& registry = world.Types.Registry;
	const reflect::SRegisterContext module = ContextOf(GModuleA, "ModuleA");

	const EAssetTypeIndex index = registry.RegisterModuleType(weapon.GetInfoRef(), module);
	ASSERT_EQ(index, static_cast<EAssetTypeIndex>(5u)) << "after the test family's five";
	EXPECT_EQ(registry.GetCount(), 6u);
	EXPECT_TRUE(registry.IsBound(index));
	EXPECT_EQ(registry.Get(index).Runtime, &weapon);
	EXPECT_EQ(registry.Get(index).Name, "GameTest.Weapon");
	EXPECT_NE(registry.Get(index).Name.GetData(), weapon.GetInfoRef().Name.GetData())
		<< "its strings copied into the registry";
	EXPECT_TRUE(registry.IsOfImage(index, module.Image));
	EXPECT_FALSE(registry.IsOfImage(index, ImageOf(GModuleB)));
	EXPECT_FALSE(registry.IsOfImage(index, platform::SModuleImage {}));
	EXPECT_FALSE(registry.IsOfImage(test::STestAssetTypes::BlobIndex, module.Image)) << "a Core type is of no module";
	EXPECT_EQ(registry.RegisterModuleType(weapon.GetInfoRef(), module), index) << "the same object again";
	EXPECT_EQ(registry.GetCount(), 6u);

	const HAsset slot = LoadHeld(world, TestId(1u), index, "sword");
	ASSERT_TRUE(slot.IsValid());
	EXPECT_EQ(world.StateOf(slot), EAssetState::Ready);
	EXPECT_EQ(world.TextOf(slot), "sword");
	EXPECT_EQ(weapon.Decodes, 1u);
	EXPECT_EQ(weapon.Finalizes, 1u);
}

// Its module's barrier unloads its payload once, in ReleaseImage with the image mapped (bReleasingImage), before the image
// goes; the held slot is Unbound on the sentinel, its ContentVersion kept, Unbound listed; ReleaseModule keeps the index
// under its name but released, its Runtime the Unbound sentinel type. The module loaded again without the type: the slot
// stays Unbound - one LOAD001 says its type is gone - and nothing is read, decoded or failed for it.
TEST(
	GameAssetTypeTest,
	ItsModulesBarrierUnloadsItsPayloadOnceWithTheImageMappedAndKeepsTheIndexUnboundUntilRegisteredAgain)
{
	test::CTestAssetType weapon { test::CTestAssetType::EKind::Blob, "GameTest.Weapon" };
	CStreamableTestWorld world;
	CAssetTypeRegistry& registry = world.Types.Registry;
	const reflect::SRegisterContext module = ContextOf(GModuleA, "ModuleA");
	const EAssetTypeIndex index = registry.RegisterModuleType(weapon.GetInfoRef(), module);
	ASSERT_NE(index, EAssetTypeIndex::Invalid);
	const HAsset slot = LoadHeld(world, TestId(1u), index, "sword");
	ASSERT_TRUE(slot.IsValid());
	ASSERT_EQ(world.Table.GetContentVersion(slot), 1u);

	std::vector<SUnloadContext> unloads;
	weapon.UnloadHook = [&] (const SUnloadContext& Context) { unloads.push_back(Context); };
	CAssetTypeReleaseListener release(registry);
	ASSERT_TRUE(release.bAdded);
	uint32 unloadsBeforeTheImageGoes = ~0u;
	bool bReleasedBeforeTheImageGoes = false;
	RunBarrier(world, module.Image, [&]
	{
		unloadsBeforeTheImageGoes = weapon.Unloads;
		bReleasedBeforeTheImageGoes = !registry.IsBound(index);
	});
	weapon.UnloadHook = nullptr;
	EXPECT_EQ(unloadsBeforeTheImageGoes, 1u) << "unloaded with the module's code mapped";
	EXPECT_TRUE(bReleasedBeforeTheImageGoes) << "ReleaseModule ran in the barrier";
	ASSERT_EQ(unloads.size(), 1u);
	EXPECT_EQ(unloads[0].Slot, slot);
	EXPECT_TRUE(unloads[0].bReleasingImage);
	EXPECT_FALSE(unloads[0].bShutdown);
	EXPECT_EQ(weapon.Destroyed, 1u);
	EXPECT_TRUE(world.Table.IsLive(slot)) << "the handle holds it";
	EXPECT_EQ(world.StateOf(slot), EAssetState::Unbound);
	EXPECT_EQ(world.Table.GetPayload(slot), CSlotTable::GetUnboundSentinel());
	EXPECT_EQ(world.Table.GetContentVersion(slot), 1u);

	EXPECT_EQ(registry.FindExact("GameTest.Weapon"), std::optional<EAssetTypeIndex>(index))
		<< "the index keeps its name";
	EXPECT_EQ(registry.GetCount(), 6u);
	EXPECT_FALSE(registry.IsBound(index));
	EXPECT_FALSE(registry.IsOfImage(index, module.Image)) << "released: of no image";
	const IAssetType* const sentinel = registry.Get(index).Runtime;
	ASSERT_NE(sentinel, nullptr) << "the Unbound sentinel type, never a dangling or null loader";
	EXPECT_NE(sentinel, &weapon);
	EXPECT_EQ(
		sentinel->GetPlaceholder(EPlaceholder::Loading, reflect::InvalidTypeId, reflect::InvalidTypeId),
		CSlotTable::GetUnboundSentinel());
	EXPECT_EQ(sentinel->GetPool(), nullptr);

	// The module loads again without the type.
	const uint64 issued = world.Fake.GetIssuedGroupCount();
	test::CLogCapture capture;
	NotifyLoaded(world, ImageOf(GModuleAReloaded));
	std::vector<SStreamableChange> changes;
	for (uint32 frame = 0u; frame < 5u; ++frame)
	{
		world.Pump();
		const std::span<const SStreamableChange> pumped = world.Get().GetChanges();
		changes.insert(changes.end(), pumped.begin(), pumped.end());
	}
	EXPECT_EQ(world.StateOf(slot), EAssetState::Unbound);
	EXPECT_EQ(world.Table.GetPayload(slot), CSlotTable::GetUnboundSentinel());
	EXPECT_EQ(CountLines(capture, "its type is gone after the module load"), 1u);
	EXPECT_EQ(CountLines(capture, FormatDiagnosticCode(Load001).View()), 1u);
	EXPECT_EQ(world.Fake.GetIssuedGroupCount(), issued) << "nothing read for a type that is gone";
	EXPECT_EQ(weapon.Decodes, 1u);
	EXPECT_EQ(CountChanges(changes, slot, EAssetChange::Unbound), 1u);
	EXPECT_EQ(CountChanges(changes, slot, EAssetChange::Failed), 0u);
	EXPECT_EQ(CountChanges(changes, slot, EAssetChange::Reloaded), 0u);
}

// The reloaded module registers the same name with its new object: the same index, rebound (bound, of the new image,
// its Runtime the new object), and the resume loads the held Unbound slot again in place through it - Decode and
// Finalize of the new object, Reloaded, ContentVersion 2 - while the released object is never called again.
TEST(GameAssetTypeTest, AReRegistrationUnderTheSameNameRebindsTheIndexAndTheHeldSlotFinalizesAgainThroughTheNewObject)
{
	test::CTestAssetType weapon { test::CTestAssetType::EKind::Blob, "GameTest.Weapon" };
	test::CTestAssetType reloaded { test::CTestAssetType::EKind::Blob, "GameTest.Weapon" };
	CStreamableTestWorld world;
	CAssetTypeRegistry& registry = world.Types.Registry;
	const reflect::SRegisterContext module = ContextOf(GModuleA, "ModuleA");
	const EAssetTypeIndex index = registry.RegisterModuleType(weapon.GetInfoRef(), module);
	ASSERT_NE(index, EAssetTypeIndex::Invalid);
	const HAsset slot = LoadHeld(world, TestId(1u), index, "sword");
	ASSERT_TRUE(slot.IsValid());
	CAssetTypeReleaseListener release(registry);
	ASSERT_TRUE(release.bAdded);
	RunBarrier(world, module.Image);
	ASSERT_EQ(world.StateOf(slot), EAssetState::Unbound);
	ASSERT_EQ(weapon.Unloads, 1u);

	const reflect::SRegisterContext again = ContextOf(GModuleAReloaded, "ModuleA");
	EXPECT_EQ(registry.RegisterModuleType(reloaded.GetInfoRef(), again), index) << "rebound by name";
	EXPECT_EQ(registry.GetCount(), 6u);
	EXPECT_TRUE(registry.IsBound(index));
	EXPECT_EQ(registry.Get(index).Runtime, &reloaded);
	EXPECT_TRUE(registry.IsOfImage(index, again.Image));
	EXPECT_FALSE(registry.IsOfImage(index, module.Image));
	test::CLogCapture capture;
	NotifyLoaded(world, again.Image);
	ASSERT_TRUE(world.Get().PumpUntil([&] { return world.StateOf(slot) == EAssetState::Ready; }, 10.0));
	world.Pump();
	const std::span<const SStreamableChange> changes = world.Get().GetChanges();
	EXPECT_EQ(CountChanges(changes, slot, EAssetChange::Reloaded), 1u);
	EXPECT_EQ(CountChanges(changes, slot, EAssetChange::Failed), 0u);
	EXPECT_EQ(world.Table.GetContentVersion(slot), 2u);
	EXPECT_EQ(world.TextOf(slot), "sword");
	EXPECT_EQ(reloaded.Decodes, 1u);
	EXPECT_EQ(reloaded.Finalizes, 1u);
	EXPECT_EQ(weapon.Decodes, 1u) << "the released object is not called again";
	EXPECT_EQ(weapon.Finalizes, 1u);
	EXPECT_EQ(weapon.Unloads, 1u);
	EXPECT_EQ(CountLines(capture, FormatDiagnosticCode(Load001).View()), 0u);
}

// A renamed type is a new index - names identify module types - and the released index keeps its name and stays
// released: its held slot stays Unbound (one LOAD001) while the renamed type's assets load under the new index; the old
// name registered again later still rebinds the old index.
TEST(GameAssetTypeTest, ARenamedTypeIsANewIndexAndTheReleasedIndexKeepsItsNameAndItsSlotUnbound)
{
	test::CTestAssetType weapon { test::CTestAssetType::EKind::Blob, "GameTest.Weapon" };
	test::CTestAssetType blade { test::CTestAssetType::EKind::Blob, "GameTest.Blade" };
	test::CTestAssetType weaponBack { test::CTestAssetType::EKind::Blob, "GameTest.Weapon" };
	CStreamableTestWorld world;
	CAssetTypeRegistry& registry = world.Types.Registry;
	const reflect::SRegisterContext module = ContextOf(GModuleA, "ModuleA");
	const EAssetTypeIndex index = registry.RegisterModuleType(weapon.GetInfoRef(), module);
	ASSERT_NE(index, EAssetTypeIndex::Invalid);
	const HAsset slot = LoadHeld(world, TestId(1u), index, "sword");
	ASSERT_TRUE(slot.IsValid());
	CAssetTypeReleaseListener release(registry);
	ASSERT_TRUE(release.bAdded);
	RunBarrier(world, module.Image);

	const reflect::SRegisterContext again = ContextOf(GModuleAReloaded, "ModuleA");
	const EAssetTypeIndex renamed = registry.RegisterModuleType(blade.GetInfoRef(), again);
	ASSERT_NE(renamed, EAssetTypeIndex::Invalid);
	EXPECT_NE(renamed, index);
	EXPECT_EQ(renamed, static_cast<EAssetTypeIndex>(6u));
	EXPECT_FALSE(registry.IsBound(index));
	EXPECT_EQ(registry.FindExact("GameTest.Weapon"), std::optional<EAssetTypeIndex>(index));
	EXPECT_EQ(registry.FindExact("GameTest.Blade"), std::optional<EAssetTypeIndex>(renamed));
	test::CLogCapture capture;
	NotifyLoaded(world, again.Image);
	const HAsset bladeSlot = LoadHeld(world, TestId(2u), renamed, "katana");
	ASSERT_TRUE(bladeSlot.IsValid());
	EXPECT_EQ(world.TextOf(bladeSlot), "katana");
	EXPECT_EQ(world.StateOf(slot), EAssetState::Unbound);
	EXPECT_EQ(CountLines(capture, "its type is gone after the module load"), 1u);
	EXPECT_EQ(weapon.Decodes, 1u);

	// The old name again (a module that renamed it back): its own index, bound again.
	EXPECT_EQ(registry.RegisterModuleType(weaponBack.GetInfoRef(), again), index);
	EXPECT_TRUE(registry.IsBound(index));
	EXPECT_EQ(registry.GetCount(), 7u);
}

// A reload that renames the type through its FormerNames - GameTest.Blade, FormerNames { GameTest.Weapon }, the rename
// mechanism, as reflected types' FormerTypeNames keep their TypeId - takes the released index: rebound to the new object
// under the new name and former names, nothing appended, no warning, the old name still finding the index (records and
// rules naming it resolve as a cold start's FindExact resolves them), and the resume loads the held slot again in place
// through the new object (Reloaded, ContentVersion 2). Renamed back to its former name, which it no longer lists, and
// renamed in another case, it takes the index again each time, named as registered (the names a cold start would give
// it), and the held slot loads again through each new object.
TEST(GameAssetTypeTest, ATypeRenamedThroughItsFormerNamesTakesTheReleasedIndexAndItsHeldSlotLoadsAgainThroughIt)
{
	test::CTestAssetType weapon { test::CTestAssetType::EKind::Blob, "GameTest.Weapon" };
	test::CTestAssetType blade { test::CTestAssetType::EKind::Blob, "GameTest.Blade" };
	test::CTestAssetType weaponBack { test::CTestAssetType::EKind::Blob, "GameTest.Weapon" };
	test::CTestAssetType weaponCased { test::CTestAssetType::EKind::Blob, "GameTest.WEAPON" };
	CStreamableTestWorld world;
	CAssetTypeRegistry& registry = world.Types.Registry;
	const reflect::SRegisterContext module = ContextOf(GModuleA, "ModuleA");
	const EAssetTypeIndex index = registry.RegisterModuleType(weapon.GetInfoRef(), module);
	ASSERT_NE(index, EAssetTypeIndex::Invalid);
	const HAsset slot = LoadHeld(world, TestId(1u), index, "sword");
	ASSERT_TRUE(slot.IsValid());
	CAssetTypeReleaseListener release(registry);
	ASSERT_TRUE(release.bAdded);
	const auto reloadsThrough = [&] (const platform::SModuleImage& Image, uint32 ContentVersion)
	{
		NotifyLoaded(world, Image);
		if (!world.Get().PumpUntil([&] { return world.StateOf(slot) == EAssetState::Ready; }, 10.0))
		{
			return false;
		}
		world.Pump();
		const std::span<const SStreamableChange> changes = world.Get().GetChanges();
		return CountChanges(changes, slot, EAssetChange::Reloaded) == 1u
			&& CountChanges(changes, slot, EAssetChange::Failed) == 0u
			&& world.Table.GetContentVersion(slot) == ContentVersion && world.TextOf(slot) == "sword";
	};

	RunBarrier(world, module.Image);
	ASSERT_EQ(world.StateOf(slot), EAssetState::Unbound);
	const FStringView formers[] = { "GameTest.Weapon" };
	SAssetTypeInfo renamedInfo = blade.GetInfoRef();
	renamedInfo.FormerNames = formers;
	const reflect::SRegisterContext second = ContextOf(GModuleAReloaded, "ModuleA");
	{
		test::CLogCapture capture;
		EXPECT_EQ(registry.RegisterModuleType(renamedInfo, second), index) << "the renamed type keeps the index";
		EXPECT_EQ(capture.GetEntries().size(), 0u);
	}
	EXPECT_EQ(registry.GetCount(), 6u) << "nothing appended";
	EXPECT_TRUE(registry.IsBound(index));
	EXPECT_TRUE(registry.IsOfImage(index, second.Image));
	EXPECT_EQ(registry.Get(index).Runtime, &blade);
	EXPECT_EQ(registry.Get(index).Name, "GameTest.Blade");
	EXPECT_EQ(registry.Get(index).ShortName, "Blade");
	ASSERT_EQ(registry.Get(index).FormerNames.size(), 1u);
	EXPECT_EQ(registry.Get(index).FormerNames[0], "GameTest.Weapon");
	EXPECT_EQ(registry.FindExact("GameTest.Blade"), std::optional<EAssetTypeIndex>(index));
	EXPECT_EQ(registry.FindExact("GameTest.Weapon"), std::optional<EAssetTypeIndex>(index))
		<< "the old name resolves to it";
	EXPECT_EQ(registry.Find("gametest.weapon"), std::optional<EAssetTypeIndex>(index));
	EXPECT_TRUE(reloadsThrough(second.Image, 2u));
	EXPECT_EQ(blade.Decodes, 1u);
	EXPECT_EQ(blade.Finalizes, 1u);
	EXPECT_EQ(weapon.Decodes, 1u) << "the released object is not called again";

	// Renamed back to the former name, listing none: the index again, its names the registration's.
	RunBarrier(world, second.Image);
	ASSERT_EQ(world.StateOf(slot), EAssetState::Unbound);
	EXPECT_EQ(blade.Unloads, 1u);
	const reflect::SRegisterContext third = ContextOf(GModuleAThird, "ModuleA");
	EXPECT_EQ(registry.RegisterModuleType(weaponBack.GetInfoRef(), third), index);
	EXPECT_EQ(registry.Get(index).Runtime, &weaponBack);
	EXPECT_EQ(registry.Get(index).Name, "GameTest.Weapon");
	EXPECT_TRUE(registry.Get(index).FormerNames.empty());
	EXPECT_FALSE(registry.FindExact("GameTest.Blade").has_value()) << "as a cold start of this module";
	EXPECT_TRUE(reloadsThrough(third.Image, 3u));
	EXPECT_EQ(weaponBack.Decodes, 1u);

	// Renamed in another case: the same name under the portable fold.
	RunBarrier(world, third.Image);
	ASSERT_EQ(world.StateOf(slot), EAssetState::Unbound);
	const reflect::SRegisterContext fourth = ContextOf(GModuleAFourth, "ModuleA");
	EXPECT_EQ(registry.RegisterModuleType(weaponCased.GetInfoRef(), fourth), index);
	EXPECT_EQ(registry.Get(index).Runtime, &weaponCased);
	EXPECT_EQ(registry.Get(index).Name, "GameTest.WEAPON");
	EXPECT_EQ(registry.GetCount(), 6u);
	EXPECT_TRUE(reloadsThrough(fourth.Image, 4u));
	EXPECT_EQ(weaponCased.Decodes, 1u);
}

// A registration takes at most one index: whose names meet two types - two former names two released types, or its name
// one and a former name another - is refused, as is a former name of another module's bound type or of a type the same
// load registered, each with one warning naming the type, and nothing changes. A former name of one released type
// alone renames that type, and a former name of a type its module's earlier load registered with no release since (a
// host without the release listener) renames that one in place.
TEST(GameAssetTypeTest, ARenameWhoseNamesMeetTwoTypesOrABoundOneIsRefusedAndOneThatMeetsOneTypeTakesItsIndex)
{
	CAssetTypeRegistry registry;
	RegisterCoreAssetTypes(registry);
	const reflect::SRegisterContext moduleA = ContextOf(GModuleA, "ModuleA");
	const reflect::SRegisterContext moduleB = ContextOf(GModuleB, "ModuleB");
	CCountingType weapon { "GameTest.Weapon", nullptr };
	CCountingType shield { "GameTest.Shield", nullptr };
	CCountingType thing { "GameTestB.Thing", nullptr };
	const EAssetTypeIndex weaponIndex = registry.RegisterModuleType(weapon.Info, moduleA);
	const EAssetTypeIndex shieldIndex = registry.RegisterModuleType(shield.Info, moduleA);
	const EAssetTypeIndex thingIndex = registry.RegisterModuleType(thing.Info, moduleB);
	ASSERT_NE(weaponIndex, EAssetTypeIndex::Invalid);
	ASSERT_NE(shieldIndex, EAssetTypeIndex::Invalid);
	ASSERT_NE(thingIndex, EAssetTypeIndex::Invalid);
	registry.ReleaseModule(moduleA.Image);
	ASSERT_FALSE(registry.IsBound(weaponIndex));
	ASSERT_FALSE(registry.IsBound(shieldIndex));
	const reflect::SRegisterContext reloaded = ContextOf(GModuleAReloaded, "ModuleA");
	CCountingType axe { "GameTest.Axe", nullptr };
	const EAssetTypeIndex axeIndex = registry.RegisterModuleType(axe.Info, reloaded);
	ASSERT_NE(axeIndex, EAssetTypeIndex::Invalid);
	const uint32 count = registry.GetCount();

	test::CLogCapture capture;
	CCountingType merged { "GameTest.Gear", nullptr };
	const FStringView both[] = { "GameTest.Weapon", "GameTest.Shield" };
	merged.Info.FormerNames = both;
	EXPECT_EQ(registry.RegisterModuleType(merged.Info, reloaded), EAssetTypeIndex::Invalid);
	EXPECT_EQ(
		CountWarnings(
			capture,
			"'GameTest.Gear' refused: its former name 'GameTest.Shield' is GameTest.Shield's, and its name "
			"or another former name GameTest.Weapon's: a type takes one index"),
		1u);

	CCountingType weaponAndShield { "GameTest.Weapon", nullptr };
	const FStringView shieldOnly[] = { "GameTest.Shield" };
	weaponAndShield.Info.FormerNames = shieldOnly;
	EXPECT_EQ(registry.RegisterModuleType(weaponAndShield.Info, reloaded), EAssetTypeIndex::Invalid);
	EXPECT_EQ(
		CountWarnings(
			capture,
			"'GameTest.Weapon' refused: its former name 'GameTest.Shield' is GameTest.Shield's, and its "
			"name or another former name GameTest.Weapon's: a type takes one index"),
		1u);

	CCountingType borrowed { "GameTest.Borrowed", nullptr };
	const FStringView bound[] = { "GameTestB.Thing" };
	borrowed.Info.FormerNames = bound;
	EXPECT_EQ(registry.RegisterModuleType(borrowed.Info, reloaded), EAssetTypeIndex::Invalid);
	EXPECT_EQ(
		CountWarnings(capture, "'GameTest.Borrowed' refused: its former name 'GameTestB.Thing' is malformed or taken"),
		1u);

	CCountingType hatchet { "GameTest.Hatchet", nullptr };
	const FStringView axeOnly[] = { "GameTest.Axe" };
	hatchet.Info.FormerNames = axeOnly;
	EXPECT_EQ(registry.RegisterModuleType(hatchet.Info, reloaded), EAssetTypeIndex::Invalid)
		<< "the same load registered GameTest.Axe";
	EXPECT_EQ(
		CountWarnings(capture, "'GameTest.Hatchet' refused: its former name 'GameTest.Axe' is malformed or taken"), 1u);

	EXPECT_EQ(capture.GetEntries().size(), 4u) << "one warning per refusal";
	EXPECT_EQ(registry.GetCount(), count) << "nothing appended";
	EXPECT_FALSE(registry.IsBound(weaponIndex));
	EXPECT_FALSE(registry.IsBound(shieldIndex));
	EXPECT_EQ(registry.Get(weaponIndex).Name, "GameTest.Weapon");
	EXPECT_EQ(registry.Get(shieldIndex).Name, "GameTest.Shield");
	EXPECT_EQ(registry.Get(thingIndex).Runtime, &thing);
	EXPECT_EQ(registry.Get(axeIndex).Runtime, &axe);

	CCountingType gear { "GameTest.Gear", nullptr };
	gear.Info.FormerNames = shieldOnly;
	EXPECT_EQ(registry.RegisterModuleType(gear.Info, reloaded), shieldIndex) << "one released type met: its rename";
	EXPECT_EQ(registry.Get(shieldIndex).Name, "GameTest.Gear");
	EXPECT_TRUE(registry.IsOfImage(shieldIndex, reloaded.Image));

	// The module's next load with no release in between renames the axe it registered.
	const reflect::SRegisterContext moved = ContextOf(GModuleAThird, "ModuleA");
	CCountingType hatchetMoved { "GameTest.Hatchet", nullptr };
	hatchetMoved.Info.FormerNames = axeOnly;
	EXPECT_EQ(registry.RegisterModuleType(hatchetMoved.Info, moved), axeIndex);
	EXPECT_EQ(registry.Get(axeIndex).Runtime, &hatchetMoved);
	EXPECT_EQ(registry.Get(axeIndex).Name, "GameTest.Hatchet");
	EXPECT_TRUE(registry.IsOfImage(axeIndex, moved.Image));
	EXPECT_EQ(registry.GetCount(), count);
	EXPECT_EQ(capture.GetEntries().size(), 4u);
}

// Two modules' types stay apart: module B may not take module A's bound name (one warning naming A), and A's barrier
// unbinds A's slot only - B's stays Ready and is not unloaded, B's type stays bound and of B's image alone.
TEST(GameAssetTypeTest, TwoModulesTypesStayApartInTheRegistryAndAtOneModulesBarrier)
{
	test::CTestAssetType alpha { test::CTestAssetType::EKind::Blob, "GameTestA.Thing" };
	test::CTestAssetType beta { test::CTestAssetType::EKind::Blob, "GameTestB.Thing" };
	test::CTestAssetType impostor { test::CTestAssetType::EKind::Blob, "GameTestA.Thing" };
	CStreamableTestWorld world;
	CAssetTypeRegistry& registry = world.Types.Registry;
	const reflect::SRegisterContext moduleA = ContextOf(GModuleA, "ModuleA");
	const reflect::SRegisterContext moduleB = ContextOf(GModuleB, "ModuleB");
	const EAssetTypeIndex a = registry.RegisterModuleType(alpha.GetInfoRef(), moduleA);
	const EAssetTypeIndex b = registry.RegisterModuleType(beta.GetInfoRef(), moduleB);
	ASSERT_NE(a, EAssetTypeIndex::Invalid);
	ASSERT_NE(b, EAssetTypeIndex::Invalid);
	{
		test::CLogCapture capture;
		EXPECT_EQ(registry.RegisterModuleType(impostor.GetInfoRef(), moduleB), EAssetTypeIndex::Invalid);
		EXPECT_EQ(CountWarnings(capture, "'GameTestA.Thing' refused: the name is ModuleA's already"), 1u);
		EXPECT_EQ(registry.Get(a).Runtime, &alpha);
	}
	EXPECT_FALSE(registry.IsOfImage(a, moduleB.Image));
	EXPECT_FALSE(registry.IsOfImage(b, moduleA.Image));
	const HAsset slotA = LoadHeld(world, TestId(1u), a, "alpha");
	const HAsset slotB = LoadHeld(world, TestId(2u), b, "beta");
	ASSERT_TRUE(slotA.IsValid() && slotB.IsValid());

	CAssetTypeReleaseListener release(registry);
	ASSERT_TRUE(release.bAdded);
	RunBarrier(world, moduleA.Image);
	EXPECT_EQ(world.StateOf(slotA), EAssetState::Unbound);
	EXPECT_EQ(alpha.Unloads, 1u);
	EXPECT_EQ(world.StateOf(slotB), EAssetState::Ready);
	EXPECT_EQ(world.TextOf(slotB), "beta");
	EXPECT_EQ(beta.Unloads, 0u);
	EXPECT_FALSE(registry.IsBound(a));
	EXPECT_TRUE(registry.IsBound(b));
	EXPECT_EQ(registry.Get(b).Runtime, &beta);
	EXPECT_TRUE(registry.IsOfImage(b, moduleB.Image));
	NotifyLoaded(world, ImageOf(GModuleAReloaded));
	world.Pump();
	EXPECT_EQ(world.StateOf(slotB), EAssetState::Ready);
}

// One load of a module - its image and its build - registers one object per name: a second object under a name that
// load registered (a game's mistake) is refused with one warning naming the type and the first object stays bound; the
// first object again is its index. Another load of the same module that no release reached (a host without the release
// listener; the old object went with its image) rebinds the index to its object: the module rebuilt and mapped at the
// same address, or mapped at another.
TEST(GameAssetTypeTest, ASecondObjectUnderANameOfTheSameLoadIsRefusedWhileAnotherLoadOfItsModuleRebindsTheIndex)
{
	CAssetTypeRegistry registry;
	RegisterCoreAssetTypes(registry);
	const reflect::SRegisterContext load = ContextOf(GModuleA, "ModuleA", 1u);
	CCountingType first { "GameTest.Twice", nullptr };
	CCountingType second { "GameTest.Twice", nullptr };
	CCountingType third { "GameTest.Twice", nullptr };
	const EAssetTypeIndex index = registry.RegisterModuleType(first.Info, load);
	ASSERT_NE(index, EAssetTypeIndex::Invalid);
	const uint32 count = registry.GetCount();
	{
		test::CLogCapture capture;
		EXPECT_EQ(registry.RegisterModuleType(second.Info, load), EAssetTypeIndex::Invalid);
		EXPECT_EQ(
			CountWarnings(
				capture,
				"ModuleA: game asset type 'GameTest.Twice' refused: this load of the module registered "
				"another object under that name already"),
			1u);
		EXPECT_TRUE(registry.GetLastErrorText().Contains("registered another object under that name already"));
		EXPECT_EQ(registry.Get(index).Runtime, &first) << "the first object stays bound";
		EXPECT_EQ(registry.RegisterModuleType(first.Info, load), index) << "the first object again";
		EXPECT_EQ(capture.GetEntries().size(), 1u);
	}

	const reflect::SRegisterContext rebuilt = ContextOf(GModuleA, "ModuleA", 2u);
	EXPECT_EQ(registry.RegisterModuleType(second.Info, rebuilt), index) << "rebuilt, mapped at the same address";
	EXPECT_EQ(registry.Get(index).Runtime, &second);
	EXPECT_TRUE(registry.IsBound(index));
	EXPECT_TRUE(registry.IsOfImage(index, rebuilt.Image));

	const reflect::SRegisterContext moved = ContextOf(GModuleAReloaded, "ModuleA", 2u);
	EXPECT_EQ(registry.RegisterModuleType(third.Info, moved), index) << "mapped at another address";
	EXPECT_EQ(registry.Get(index).Runtime, &third);
	EXPECT_TRUE(registry.IsOfImage(index, moved.Image));
	EXPECT_FALSE(registry.IsOfImage(index, load.Image));
	EXPECT_EQ(registry.GetCount(), count) << "nothing appended";
}

// What RegisterModuleType refuses, each with one warning naming the type and nothing appended: a Core type's name (as
// it is, in another case, or as a former name), a type with no Runtime (no decoder), one whose GetPool() answers a pool
// (asked once: decision 7), a malformed name.
TEST(GameAssetTypeTest, ACoreNameNoDecoderAPoolOrAMalformedNameIsRefusedWithOneWarningNamingTheType)
{
	CAssetTypeRegistry registry;
	RegisterCoreAssetTypes(registry);
	const uint32 count = registry.GetCount();
	const reflect::SRegisterContext module = ContextOf(GModuleA, "ModuleA");
	test::CLogCapture capture;

	CCountingType texture { "frt.Texture", nullptr };
	EXPECT_EQ(registry.RegisterModuleType(texture.Info, module), EAssetTypeIndex::Invalid);
	EXPECT_EQ(CountWarnings(capture, "'frt.Texture' refused: frt.Texture is Core's asset type"), 1u);
	EXPECT_TRUE(registry.GetLastErrorText().Contains("frt.Texture is Core's asset type"));
	EXPECT_EQ(registry.Get(EAssetTypeIndex::Texture).Runtime, &GetTextureAssetType());

	CCountingType folded { "FRT.material", nullptr };
	EXPECT_EQ(registry.RegisterModuleType(folded.Info, module), EAssetTypeIndex::Invalid);
	EXPECT_EQ(CountWarnings(capture, "'FRT.material' refused: frt.Material is Core's asset type"), 1u);

	CCountingType former { "GameTest.Former", nullptr };
	const FStringView formers[] = { "frt.Texture" };
	former.Info.FormerNames = formers;
	EXPECT_EQ(registry.RegisterModuleType(former.Info, module), EAssetTypeIndex::Invalid);
	EXPECT_EQ(
		CountWarnings(capture, "'GameTest.Former' refused: its former name 'frt.Texture' is malformed or taken"), 1u);

	CCountingType noDecoder { "GameTest.NoDecoder", nullptr, false };
	EXPECT_EQ(registry.RegisterModuleType(noDecoder.Info, module), EAssetTypeIndex::Invalid);
	EXPECT_EQ(CountWarnings(capture, "'GameTest.NoDecoder' refused: it has no Runtime"), 1u);

	CNamedPool pool;
	CCountingType pooled { "GameTest.Pooled", &pool };
	EXPECT_EQ(registry.RegisterModuleType(pooled.Info, module), EAssetTypeIndex::Invalid);
	EXPECT_EQ(pooled.PoolAsked, 1u) << "GetPool() asked once";
	EXPECT_EQ(CountWarnings(capture, "GameTest.Pooled"), 1u);
	EXPECT_EQ(CountWarnings(capture, "'GameTest.Pooled' refused: its GetPool() answers a residency pool"), 1u);
	EXPECT_FALSE(registry.FindExact("GameTest.Pooled").has_value());

	CCountingType malformed { "not a name", nullptr };
	EXPECT_EQ(registry.RegisterModuleType(malformed.Info, module), EAssetTypeIndex::Invalid);
	EXPECT_EQ(CountWarnings(capture, "'not a name' refused: the name is not a type name"), 1u);

	EXPECT_EQ(registry.GetCount(), count) << "nothing appended";
	for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
	{
		EXPECT_TRUE(entry.Line.Contains("ModuleA: game asset type '")) << entry.Line.CStr();
	}
	EXPECT_EQ(capture.GetEntries().size(), 6u) << "one warning per refusal";

	CCountingType accepted { "GameTest.Accepted", nullptr };
	EXPECT_NE(registry.RegisterModuleType(accepted.Info, module), EAssetTypeIndex::Invalid)
		<< "the same registry accepts a valid one";
	EXPECT_EQ(accepted.PoolAsked, 1u);
}

// MakeModuleAssetTypeRegistrar's Add, as a module's FrtRegisterGameTypes calls it: a type registers into the process
// registry under its module (Context), the same object again is accepted, and what RegisterModuleType refuses - a Core
// name, a pool - is refused through it with one warning each, as are a null type and one whose GetInfo().Runtime is
// another object. The module's release leaves the entry released.
TEST(GameAssetTypeTest, TheModuleRegistrarRegistersIntoTheProcessRegistryAndRefusesWhatRegisterModuleTypeRefuses)
{
	CAssetTypeRegistry& registry = CAssetTypeRegistry::Get();
	const reflect::SRegisterContext context = ContextOf(GRegistrarModule, "RegistrarModule");
	const SReleaseOnExit release { registry, context.Image };
	const SAssetTypeRegistrar registrar = MakeModuleAssetTypeRegistrar(context);
	ASSERT_NE(registrar.Register, nullptr);
	EXPECT_EQ(registrar.Context, &context);

	test::CTestAssetType thing { test::CTestAssetType::EKind::Blob, "GameAssetTypeTest.Registrar" };
	test::CLogCapture capture;
	EXPECT_TRUE(registrar.Add(thing));
	const std::optional<EAssetTypeIndex> index = registry.FindExact("GameAssetTypeTest.Registrar");
	ASSERT_TRUE(index.has_value());
	EXPECT_EQ(registry.Get(*index).Runtime, &thing);
	EXPECT_TRUE(registry.IsBound(*index));
	EXPECT_TRUE(registry.IsOfImage(*index, context.Image));
	EXPECT_TRUE(registrar.Add(thing)) << "the same object again";
	EXPECT_EQ(capture.GetEntries().size(), 0u);

	EXPECT_FALSE(registrar.Register(registrar.Context, nullptr));
	EXPECT_EQ(CountWarnings(capture, "RegistrarModule: a null game asset type was offered and refused"), 1u);
	CCountingType other { "GameAssetTypeTest.Other", nullptr };
	CCountingType borrower { "GameAssetTypeTest.Borrower", nullptr };
	borrower.Info.Runtime = &other;
	EXPECT_FALSE(registrar.Add(borrower));
	EXPECT_EQ(
		CountWarnings(capture, "'GameAssetTypeTest.Borrower' refused: its GetInfo().Runtime is not the object offered"),
		1u);
	CCountingType texture { "frt.Texture", nullptr };
	EXPECT_FALSE(registrar.Add(texture));
	EXPECT_EQ(CountWarnings(capture, "'frt.Texture' refused: frt.Texture is Core's asset type"), 1u);
	CNamedPool pool;
	CCountingType pooled { "GameAssetTypeTest.Pooled", &pool };
	EXPECT_FALSE(registrar.Add(pooled));
	EXPECT_EQ(pooled.PoolAsked, 1u);
	EXPECT_EQ(CountWarnings(capture, "GameAssetTypeTest.Pooled"), 1u);
	EXPECT_EQ(capture.GetEntries().size(), 4u);
	EXPECT_EQ(registry.Get(EAssetTypeIndex::Texture).Runtime, &GetTextureAssetType());

	registry.ReleaseModule(context.Image);
	EXPECT_FALSE(registry.IsBound(*index));
	EXPECT_NE(registry.Get(*index).Runtime, &thing);
}
