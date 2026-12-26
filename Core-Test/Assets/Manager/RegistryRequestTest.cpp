// Requests for primary assets over a real registry: CAssetManager's LoadPrimary, LoadByQuery and Combine through
// CRegistryCatalog, the build service and frt.DataAsset's loader (AssetManager-Design §10.3, §10.4, §10.6). What a request does
// with what its catalog answers is BundleRequestTest's, and what the catalog answers is DevCatalogViewTest's; here is what
// reaches a request of what happens to the files and to the types. Invariants:
// - a primary asset loads with the members of the bundles asked for: a hard reference with its owner, a row reference as its
//   table, a member that is primary with its own members;
// - a query's request is what CAssetManager::Query answers, in its order;
// - a request made during the initial scan finds what the scan found;
// - a member that stops shipping leaves a live request, and comes back when it ships again;
// - a module that comes back unchanged moves nothing; one whose bundles or keys changed reaches the requests that live, the
//   ones made while it was away and the ones that admission held all the time, once its records are gathered again;
// - when the new build does not load, a request is answered without the module's types, and its query again when a build does.
#include "BuildConfig.h"

#if FRT_WITH_DEV_TOOLS
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "Assets/Manager/ManagerTestTypes.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Assets/Runtime/FakeCatalog.h"
#include "Log/LogCapture.h"
#include "Reflect/ScopedTestTypes.h"
#include "TestCommon.h"
#include "TestProcess.h"

#include "Assets/AssetRegistry.h"
#include "Assets/Catalog/RegistryCatalog.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/Manager/AssetManager.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/PrimaryAssetId.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Runtime/CpuDataPool.h"
#include "Assets/Runtime/SlotApi.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Types/DataAssetType.h"
#include "Assets/Types/DataTable.h"
#include "Jobs/WorkerPool.h"
#include "Platform/IoBackend.h"
#include "Platform/ModuleRelease.h"
#include "Reflect/ReflectMacros.h"

using namespace frt;
using namespace frt::assets;
using test::manager::SAmmoRow;
using test::manager::SCharacter;
using test::manager::SPart;
using test::manager::SWeapon;


// A primary type of a module, before and after a change of its code: Badge moves from the bundle "UI" to "World", Power, which
// the first build gathers nothing of, becomes a key a query may name, and Grade has another default. Spare names a rig, an asset
// of the module's own type.
namespace frt::test::registry_request
{
struct SRigBefore
{
	int32 Power = 0;
	int32 Grade = 1;
	assets::TSoftAssetRef<SRigBefore> Spare;
	assets::TSoftAssetRef<manager::SPart> Badge;
	assets::TSoftAssetRef<manager::SPart> Body;
};


struct SRigAfter
{
	int32 Power = 0;
	int32 Grade = 5;
	assets::TSoftAssetRef<SRigAfter> Spare;
	assets::TSoftAssetRef<manager::SPart> Badge;
	assets::TSoftAssetRef<manager::SPart> Body;
};
}


FRT_DECLARE_TYPE(frt::test::registry_request::SRigBefore, "RequestTest.Rig");
FRT_DECLARE_TYPE(frt::test::registry_request::SRigAfter, "RequestTest.Rig");

FRT_REFLECT_STRUCT(frt::test::registry_request::SRigBefore, meta::Primary("TestRig"))
	FRT_FIELD(Power, meta::NotSearchable)
	FRT_FIELD(Grade, meta::CookTag)
	FRT_FIELD(Spare, meta::Bundle("Spare"))
	FRT_FIELD(Badge, meta::Bundle("UI"))
	FRT_FIELD(Body, meta::Bundle("World"))
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test::registry_request::SRigAfter, meta::Primary("TestRig"))
	FRT_FIELD(Power, meta::CookTag)
	FRT_FIELD(Grade, meta::CookTag)
	FRT_FIELD(Spare, meta::Bundle("Spare"))
	FRT_FIELD(Badge, meta::Bundle("World"))
	FRT_FIELD(Body, meta::Bundle("World"))
FRT_REFLECT_END()


namespace
{
using test::registry_request::SRigAfter;
using test::registry_request::SRigBefore;

// An asset of the tests' project: the GUID its meta gives it.
SGuid GuidOf (FStringView Relative)
{
	return MakeDerivedGuid(SGuid {}, "registry-request", Relative);
}

SAssetId64 IdOf (FStringView Relative)
{
	return MakeAssetId64(SAssetId { GuidOf(Relative), 0u });
}

std::vector<SAssetId64> IdsOf (std::initializer_list<FStringView> Relatives)
{
	std::vector<SAssetId64> ids;
	for (const FStringView relative : Relatives)
	{
		ids.push_back(IdOf(relative));
	}
	return ids;
}

// The same by id: the order a bundle lists its members in.
std::vector<SAssetId64> ById (std::initializer_list<FStringView> Relatives)
{
	std::vector<SAssetId64> ids = IdsOf(Relatives);
	std::sort(ids.begin(), ids.end(), [] (SAssetId64 A, SAssetId64 B) { return A.Value < B.Value; });
	return ids;
}

std::vector<SAssetId64> Join (std::initializer_list<std::vector<SAssetId64>> Lists)
{
	std::vector<SAssetId64> all;
	for (const std::vector<SAssetId64>& list : Lists)
	{
		all.insert(all.end(), list.begin(), list.end());
	}
	return all;
}

std::vector<SAssetId64> IdsOf (const CStreamableHandle& Handle)
{
	std::vector<SAssetId64> ids;
	for (uint32 i = 0u; i < Handle.GetNum(); ++i)
	{
		ids.push_back(Handle.GetId(i));
	}
	return ids;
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


/**
 * A scratch project and what a dev host loads it through, as the asset stage builds them: the registry, a DDC of its own, the
 * build service, the dispatcher over plain file reads, the catalog and the two managers. Declare it after the types and
 * FRT_TEST_MEMORY_POOL; write the files, then Start.
 */
class CRequestWorld
{
public:
	CRequestWorld ()
		: Tree(
			FString::Format("Запити 请求 {}", ::testing::UnitTest::GetInstance()->current_test_info()->line()).View())
		, Pool(jobs::SWorkerPoolDesc { .ThreadCount = 4u, .Name = "FRT Requests" })
		, Backend(platform::CreateBlockingIoBackend())
	{
		Tree.WriteEngineRules("FormatVersion: 1\n");
		Tree.WriteProjectRules("FormatVersion: 1\n");
	}

	~CRequestWorld ()
	{
		Assets.reset();
		if (Streamable)
		{
			(void)test::CStreamableTestAccess::Engine(*Streamable).UnloadAll();
			Streamable.reset();
			SetDataTypesPool(nullptr);
			EXPECT_EQ(Table.ShutDown(), 0u) << "slots that something still holds";
		}
		Service.reset();
		Catalog.reset();
		if (Dispatcher)
		{
			Dispatcher->DrainForBarrier();
			(void)Dispatcher->DrainCompletions([] (SIoGroupResult&) {});
		}
		Pool.CancelAllAndDrain();
		Dispatcher.reset();
		Source.reset();
		if (Registry)
		{
			Registry->ShutDown();
			Registry.reset();
		}
		Ddc.Close();
	}

	CRequestWorld (const CRequestWorld&) = delete;
	CRequestWorld& operator= (const CRequestWorld&) = delete;

	// A document below /Project and its meta.
	void Write (FStringView Relative, FStringView Text, std::optional<ECookRule> Cook = {})
	{
		Tree.WriteProjectContent(Relative, Text);
		WriteCook(Relative, Cook);
	}

	void WriteCook (FStringView Relative, std::optional<ECookRule> Cook)
	{
		SAssetMeta meta;
		meta.Guid = GuidOf(Relative);
		meta.Cook = Cook;
		FString text;
		ASSERT_TRUE(EmitMeta(meta, text));
		Tree.WriteProjectContent(FString::Format("{}.meta", Relative).View(), text.View());
	}

	void WriteParts (std::initializer_list<FStringView> Names)
	{
		for (const FStringView name : Names)
		{
			Write(FString::Format("Parts/{}.frt", name).View(), "$type: ManagerTest.Part\nWeight: 3\n");
		}
	}

	// Without a pump the initial scan has begun and cannot end: the registry commits what it finds in its pump alone.
	void Start (uint64 CpuDataBudgetBytes = SStreamableDesc {}.CpuDataBudgetBytes)
	{
		FString error;
		ASSERT_TRUE(Ddc.Open(Tree.Tree.Root / "Ddc", &error)) << error.CStr();
		SAssetRegistryDesc registryDesc;
		registryDesc.Mounts = std::make_shared<const CMountTable>(Tree.Resolve());
		registryDesc.Pool = &Pool;
		Registry = std::make_unique<CAssetRegistry>(std::move(registryDesc));
		Registry->Start();
		Source = std::make_unique<CDdcChunkSource>(Ddc.GetRoot());
		Dispatcher = std::make_unique<CIoDispatcher>(*Backend, *Source, Pool, &Heap);
		Catalog = std::make_unique<CRegistryCatalog>(*Registry);
		SBuildServiceDesc serviceDesc;
		serviceDesc.Ddc = &Ddc;
		serviceDesc.Registry = Registry.get();
		serviceDesc.Pool = &Pool;
		serviceDesc.ChunkSource = Source.get();
		serviceDesc.Dispatcher = Dispatcher.get();
		serviceDesc.Heap = &Heap;
		Service = CreateBuildService(serviceDesc, &error);
		ASSERT_NE(Service, nullptr) << error.CStr();
		Table.StartUp();
		SStreamableDesc desc;
		desc.Catalog = Catalog.get();
		desc.Dispatcher = Dispatcher.get();
		desc.BuildProvider = Service.get();
		desc.WorkerPool = &Pool;
		desc.Heap = &Heap;
		desc.CpuDataBudgetBytes = CpuDataBudgetBytes;
		Streamable = std::make_unique<CStreamableManager>(desc);
		SetDataTypesPool(&GetCpuDataPool(*Streamable));
		Assets = std::make_unique<CAssetManager>(
			SAssetManagerDesc { .Catalog = Catalog.get(), .Streamable = Streamable.get() });
	}

	void Pump () { test::CStreamableTestAccess::Engine(*Streamable).Pump(SPumpParams { ++Frame, 1000.0 }); }

	// Frames until nothing is left to do. EachFrame runs after every one of them.
	template <typename F>
	[[nodiscard]] bool RunUntilIdle (F&& EachFrame)
	{
		return test::WaitUntil([&]
		{
			Pump();
			EachFrame();
			return Registry->IsIdle() && Service->IsIdle() && Streamable->IsIdle();
		}, std::chrono::seconds(60));
	}

	[[nodiscard]] bool RunUntilIdle ()
	{
		return RunUntilIdle([] {});
	}

	// The files below Relative are read again, as a watcher's event makes the registry do it.
	void Rescan (FStringView Relative)
	{
		const FString path = FString::Format("/Project/{}", Relative);
		ASSERT_TRUE(Registry->ScanPathsSynchronous(std::span<const FString>(&path, 1u), 60.0));
	}

	[[nodiscard]] EAssetState StateOf (SAssetId64 Id) const
	{
		const HAsset slot = Table.Find(Id);
		return Table.IsLive(slot) ? Table.GetState(slot) : EAssetState::Registered;
	}

	// The requests' refs on the asset.
	[[nodiscard]] uint32 RefsOf (SAssetId64 Id) const
	{
		const HAsset slot = Table.Find(Id);
		return Table.IsLive(slot) ? Table.GetCount(slot, ESlotCount::Public) : 0u;
	}

	[[nodiscard]] bool IsLoaded (const CStreamableHandle& Handle) const
	{
		for (uint32 i = 0u; i < Handle.GetNum(); ++i)
		{
			if (Table.GetState(Handle.GetSlot(i)) != EAssetState::Ready)
			{
				return false;
			}
		}
		return Handle.IsComplete() && !Handle.HasFailures();
	}

	test::rules::CRulesTree Tree;
	CDerivedDataCache Ddc;
	jobs::CWorkerPool Pool;
	std::unique_ptr<CAssetRegistry> Registry;
	CAssetHeap Heap;
	CSlotTable Table { 4096u };
	std::unique_ptr<platform::IIoBackend> Backend;
	std::unique_ptr<CDdcChunkSource> Source;
	std::unique_ptr<CIoDispatcher> Dispatcher;
	std::unique_ptr<CRegistryCatalog> Catalog;
	std::unique_ptr<CBuildService> Service;
	std::unique_ptr<CStreamableManager> Streamable;
	std::unique_ptr<CAssetManager> Assets;
	uint64 Frame = 0u;
};


/**
 * The module that has the rig's type, over a world that has nothing in flight. Unload and Load are the two halves of a reload as
 * CEngine::ReloadGameModule runs it: the module's release; its types from the new build, every listener told of the load, and
 * the asset stage's resume. FailToLoad is the second half when the new build does not load, and the Load after it releases
 * nothing but runs a barrier all the same, as CGameModule::Load does.
 */
class CRigModule
{
public:
	explicit CRigModule (const reflect::STypeDesc* Rig) { Types.emplace({ Rig }, "Core-Test.Rig"); }

	void Unload (CRequestWorld& World)
	{
		RunBarrier(World, Types->GetImage());
		Types.reset();
	}

	void FailToLoad ()
	{
		const uint16 rig = test::CScopedTestTypes::Find<SRigBefore>();
		platform::NotifyModuleLoaded(
			platform::SModuleLoadInfo { platform::SModuleImage {}, std::span<const uint16>(&rig, 1u) });
		bFailed = true;
	}

	void Load (CRequestWorld& World, const reflect::STypeDesc* Rig, bool bChanged)
	{
		if (std::exchange(bFailed, false))
		{
			RunBarrier(World, platform::SModuleImage {});
		}
		Types.emplace(std::initializer_list<const reflect::STypeDesc*> { Rig }, "Core-Test.Rig");
		ASSERT_TRUE(Types->IsRegistered());
		const uint16 rig = test::CScopedTestTypes::Find<SRigBefore>();
		platform::NotifyModuleLoaded(
			platform::SModuleLoadInfo { Types->GetImage(), std::span<const uint16>(&rig, bChanged ? 1u : 0u) });
		// What the host waits for before the game's code runs again: the records of a changed type are gathered after the load.
		EXPECT_EQ(World.Registry->IsIdle(), !bChanged);
		ASSERT_TRUE(World.Registry->WaitUntilSettled(60.0));
		test::CStreamableTestAccess::Engine(*World.Streamable).OnModuleLoaded();
	}

private:
	static void RunBarrier (CRequestWorld& World, const platform::SModuleImage& Image)
	{
		platform::SModuleReleaseSteps steps;
		steps.DrainPool = [&World] { World.Pool.CancelAllAndDrain(); };
		platform::RunModuleRelease(Image, steps);
		World.Pool.BumpEpoch();
	}

	std::optional<test::CScopedTestTypes> Types;
	bool bFailed = false;
};
}


// ---------------- What loads ----------------

// A weapon, its hard reference, its bundle "UI", then "World" beside it: a row as its table, and the character that names the
// weapon again.
TEST(RegistryRequestTest, APrimaryAssetLoadsWithTheMembersOfItsBundles)
{
	FRT_TEST_MEMORY_POOL();
	const test::manager::CManagerTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	CRequestWorld world;
	world.WriteParts({ "Stock", "Icon", "Mesh", "Decal", "Reticle", "Sticker", "Manual", "Portrait", "Lines" });
	world.Write(
		"Tables/Ammo.frt",
		"$type: frt.DataTable\n$rowType: ManagerTest.AmmoRow\nRows:\n  Light: { Damage: 4 }\n  Heavy: { Damage: 12 }\n");
	world.Write(
		"Heroes/Hero.frt",
		"$type: ManagerTest.Character\nPortrait: /Project/Parts/Portrait.frt\nSidearm: /Project/Weapons/Rifle.frt\n"
		"Lines: /Project/Parts/Lines.frt\n");
	world.Write(
		"Weapons/Rifle.frt",
		"$type: ManagerTest.Weapon\nDamage: 42\nFrame: /Project/Parts/Stock.frt\nIcon: /Project/Parts/Icon.frt\n"
		"Mesh: /Project/Parts/Mesh.frt\nSkin:\n  Decal: /Project/Parts/Decal.frt\n  Reticle: /Project/Parts/Reticle.frt\n"
		"  Stickers: [ /Project/Parts/Sticker.frt ]\nOwner: /Project/Heroes/Hero.frt\nAmmo: DataTable:Ammo#Heavy\nManual: /Project/Parts/Manual.frt\n");
	world.Start();
	ASSERT_TRUE(world.RunUntilIdle());

	const SAssetId64 rifle = IdOf("Weapons/Rifle.frt");
	SPrimaryAssetId name;
	ASSERT_TRUE(world.Catalog->GetPrimaryId(rifle, name));
	EXPECT_EQ(name.Name, "Rifle");
	CStreamableHandle request = world.Assets->LoadPrimary(name, { "UI" });
	EXPECT_EQ(IdsOf(request), Join({ { rifle }, ById({ "Parts/Icon.frt", "Parts/Reticle.frt" }) }));
	ASSERT_TRUE(world.RunUntilIdle());
	ASSERT_TRUE(world.IsLoaded(request));
	const TAssetPtr<SWeapon> weapon = request.Get<SWeapon>();
	ASSERT_TRUE(weapon);
	EXPECT_EQ(weapon->Damage, 42);
	EXPECT_EQ(world.StateOf(IdOf("Parts/Stock.frt")), EAssetState::Ready) << "a hard reference, in no bundle";
	EXPECT_EQ(weapon->Ammo.Get(), nullptr) << "the row's table is not loaded: it is in World";

	world.Assets->ChangeBundles(request, { "World" }, {});
	EXPECT_FALSE(request.IsComplete());
	ASSERT_TRUE(world.RunUntilIdle());
	EXPECT_EQ(
		IdsOf(request),
		Join({
			{ rifle },
			ById({ "Parts/Icon.frt", "Parts/Reticle.frt" }),
			ById({ "Parts/Mesh.frt", "Parts/Decal.frt", "Parts/Sticker.frt", "Heroes/Hero.frt", "Tables/Ammo.frt" })
		}))
		<< "the hero's own World names the weapon again, and nothing asked for its other bundles";
	ASSERT_TRUE(world.IsLoaded(request));
	const SAmmoRow* const row = weapon->Ammo.Get();
	ASSERT_NE(row, nullptr) << "the reference finds its row in the table that the bundle loaded";
	EXPECT_EQ(row->Damage, 12);
	EXPECT_EQ(world.StateOf(IdOf("Parts/Manual.frt")), EAssetState::Registered) << "a soft reference in no bundle";
	EXPECT_EQ(world.StateOf(IdOf("Parts/Portrait.frt")), EAssetState::Registered);
}

TEST(RegistryRequestTest, AQuerysRequestIsWhatTheQueryAnswers)
{
	FRT_TEST_MEMORY_POOL();
	const test::manager::CManagerTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	CRequestWorld world;
	world.Write("Weapons/Rifle.frt", "$type: ManagerTest.Weapon\nDamage: 42\n");
	world.Write("Weapons/Musket.frt", "$type: ManagerTest.Weapon\nDamage: 60\n");
	world.Write("Weapons/Pistol.frt", "$type: ManagerTest.Weapon\nDamage: 8\n");
	world.Write("Weapons/Test.frt", "$type: ManagerTest.Weapon\nDamage: 99\n", ECookRule::Never);
	world.Start();
	ASSERT_TRUE(world.RunUntilIdle());

	CStreamableHandle strong =
		world.Assets->LoadByQuery(SAssetQuery().Where(&SWeapon::Damage, ECompare::Ge, 20).OrderBy("Damage", false));
	EXPECT_EQ(IdsOf(strong), IdsOf({ "Weapons/Musket.frt", "Weapons/Rifle.frt" }))
		<< "the order of the query, without what does not ship";
	ASSERT_TRUE(world.RunUntilIdle());
	ASSERT_TRUE(world.IsLoaded(strong));
	EXPECT_EQ(strong.Get<SWeapon>(1u)->Damage, 42);

	const CStreamableHandle none = world.Assets->LoadByQuery(SAssetQuery().Where(&SWeapon::Damage, ECompare::Gt, 1000));
	EXPECT_EQ(none.GetNum(), 0u);
	EXPECT_TRUE(none.IsComplete());
	EXPECT_FALSE(none.HasFailures());

	test::CLogCapture capture;
	const CStreamableHandle refused = world.Assets->LoadByQuery(SAssetQuery().Where(&SWeapon::Price, ECompare::Gt, 5));
	EXPECT_EQ(refused.GetNum(), 0u);
	EXPECT_TRUE(refused.IsComplete());
	EXPECT_TRUE(refused.HasFailures()) << "Price is not cooked";
	static bool bSaid = false;   // the message is logged once in a process: a repeated run sees it no more
	EXPECT_EQ(CountLines(capture, "COOK004"), bSaid ? 0u : 1u);
	bSaid = true;
}


// ---------------- What changes under a request ----------------

// Requested while the registry scans, by name, by a query and both combined: they wait. Then the meta alone of a member says that
// the cook leaves it out, and takes it back; the member that does not ship at first is the other way round.
TEST(RegistryRequestTest, ARequestWaitsForTheScanAndFollowsWhatItsMembersShip)
{
	FRT_TEST_MEMORY_POOL();
	const test::manager::CManagerTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	CRequestWorld world;
	world.WriteParts({ "Icon" });
	world.Write("Parts/Reticle.frt", "$type: ManagerTest.Part\n", ECookRule::Never);
	world.Write(
		"Weapons/Rifle.frt",
		"$type: ManagerTest.Weapon\nDamage: 42\nIcon: /Project/Parts/Icon.frt\nSkin: { Reticle: /Project/Parts/Reticle.frt }\n");
	world.Start();
	ASSERT_FALSE(world.Streamable->IsInitialScanComplete());
	test::CLogCapture capture;
	const SAssetId64 rifle = IdOf("Weapons/Rifle.frt");
	const SAssetId64 icon = IdOf("Parts/Icon.frt");
	const SAssetId64 reticle = IdOf("Parts/Reticle.frt");
	CStreamableHandle request =
		world.Assets->LoadPrimary(SPrimaryAssetId { InternPrimaryAlias("TestWeapon"), "Rifle" }, { "UI" });
	CStreamableHandle query = world.Assets->LoadByQuery(SAssetQuery().Where(&SWeapon::Damage, ECompare::Ge, 20));
	CStreamableHandle sources[] = {
		world.Assets->LoadPrimary(rifle, { "UI" }), world.Assets->LoadByQuery(SAssetQuery().OfType<SWeapon>())
	};
	CStreamableHandle combined = CStreamableHandle::Combine(sources);
	for (CStreamableHandle& source : sources)
	{
		source.Release();
	}
	EXPECT_FALSE(request.IsComplete());
	EXPECT_FALSE(query.IsComplete());
	EXPECT_FALSE(combined.IsComplete());
	ASSERT_TRUE(world.RunUntilIdle());
	EXPECT_EQ(IdsOf(request), (std::vector<SAssetId64> { rifle, icon }));
	EXPECT_EQ(IdsOf(query), (std::vector<SAssetId64> { rifle }));
	EXPECT_EQ(IdsOf(combined), (std::vector<SAssetId64> { rifle, icon, rifle }));
	EXPECT_TRUE(world.IsLoaded(request) && world.IsLoaded(query) && world.IsLoaded(combined));
	combined.Release();

	const auto follows = [&] (SAssetId64 Member, std::vector<SAssetId64> Expected)
	{
		world.Rescan("Parts");
		ASSERT_TRUE(world.RunUntilIdle());
		EXPECT_EQ(IdsOf(request), Expected);
		EXPECT_TRUE(world.IsLoaded(request));
		EXPECT_EQ(world.RefsOf(Member), std::count(Expected.begin(), Expected.end(), Member));
	};
	world.WriteCook("Parts/Icon.frt", ECookRule::Never);
	follows(icon, { rifle });
	world.WriteCook("Parts/Icon.frt", {});
	follows(icon, { rifle, icon });
	world.WriteCook("Parts/Reticle.frt", {});
	follows(reticle, Join({ { rifle }, ById({ "Parts/Icon.frt", "Parts/Reticle.frt" }) }));
	EXPECT_EQ(CountLines(capture, "leaves out ManagerTest.Part:Icon, which the cook does not ship"), 1u);
	EXPECT_EQ(CountLines(capture, "leaves out ManagerTest.Part:Reticle, which the cook does not ship"), 2u)
		<< "the first request and the combined one";
}

// A module that comes back as it went, at once or some frames later. In every frame the catalog knows the rig as the primary
// asset it was, with its members: they stay loaded all the time, and the rig alone loads again.
TEST(RegistryRequestTest, AModuleThatComesBackUnchangedMovesNoMember)
{
	FRT_TEST_MEMORY_POOL();
	const test::manager::CManagerTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	CRigModule module(test::TypeDescOf<SRigBefore>());
	CRequestWorld world;
	world.WriteParts({ "Badge", "Body" });
	world.Write(
		"Rigs/Big.frt",
		"$type: RequestTest.Rig\nPower: 20\nBadge: /Project/Parts/Badge.frt\nBody: /Project/Parts/Body.frt\n");
	world.Start();
	const SAssetId64 rig = IdOf("Rigs/Big.frt");
	const SAssetId64 badge = IdOf("Parts/Badge.frt");
	CStreamableHandle request = world.Assets->LoadPrimary(rig, { "UI" });
	ASSERT_TRUE(world.RunUntilIdle());
	ASSERT_EQ(IdsOf(request), (std::vector<SAssetId64> { rig, badge }));
	ASSERT_TRUE(world.IsLoaded(request));

	uint32 frames = 0u;
	uint32 rigChanges = 0u;
	const auto check = [&]
	{
		++frames;
		SPrimaryAssetId name;
		EXPECT_TRUE(world.Catalog->GetPrimaryId(rig, name)) << "frame " << frames;
		EXPECT_EQ(name.Name, "Big");
		std::vector<SAssetId64> members;
		EXPECT_TRUE(world.Catalog->ForEachBundleMember(rig, "UI", [&] (SAssetId64 Id) { members.push_back(Id); }))
			<< "frame " << frames;
		EXPECT_EQ(members, (std::vector<SAssetId64> { badge })) << "frame " << frames;
		EXPECT_EQ(IdsOf(request), (std::vector<SAssetId64> { rig, badge })) << "frame " << frames;
		EXPECT_EQ(world.RefsOf(badge), 1u) << "frame " << frames;
		for (const SStreamableChange& change : world.Streamable->GetChanges())
		{
			EXPECT_NE(change.Id, badge) << "frame " << frames;
			rigChanges += change.Id == rig && change.Change == EAssetChange::Reloaded ? 1u : 0u;
		}
	};
	for (const bool bFramesWithout : { false, true })
	{
		SCOPED_TRACE(bFramesWithout ? "frames without the module" : "back at once");
		module.Unload(world);
		EXPECT_EQ(world.StateOf(rig), EAssetState::Unbound);
		for (uint32 i = 0u; i < (bFramesWithout ? 5u : 0u); ++i)
		{
			world.Pump();
			check();
		}
		module.Load(world, test::TypeDescOf<SRigBefore>(), false);
		rigChanges = 0u;
		ASSERT_TRUE(world.RunUntilIdle(check));
		EXPECT_EQ(rigChanges, 1u);
		EXPECT_TRUE(world.IsLoaded(request));
	}
}

/**
 * A module that comes back with other bundles and another key. The records say so once they are gathered again, which the host
 * waits for before the game's code runs. The requests that were there follow, and the ones made while the module was away - which
 * wait, and of which a query's and a combined one read the catalog once and never again - find what the new build declares.
 */
TEST(RegistryRequestTest, WhatAModuleBringsBackChangedReachesTheRequestsBeforeAndDuringItsReload)
{
	FRT_TEST_MEMORY_POOL();
	const test::manager::CManagerTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	CRigModule module(test::TypeDescOf<SRigBefore>());
	CRequestWorld world;
	world.WriteParts({ "Badge", "Body" });
	world.Write(
		"Rigs/Big.frt",
		"$type: RequestTest.Rig\nPower: 20\nBadge: /Project/Parts/Badge.frt\nBody: /Project/Parts/Body.frt\n");
	world.Write("Rigs/Small.frt", "$type: RequestTest.Rig\nPower: 2\nBadge: /Project/Parts/Badge.frt\n");
	world.Start();
	const SAssetId64 big = IdOf("Rigs/Big.frt");
	const SAssetId64 badge = IdOf("Parts/Badge.frt");
	CStreamableHandle ui = world.Assets->LoadPrimary(big, { "UI" });
	CStreamableHandle whole = world.Assets->LoadPrimary(big, { "World" });
	ASSERT_TRUE(world.RunUntilIdle());
	ASSERT_EQ(IdsOf(ui), (std::vector<SAssetId64> { big, badge }));
	ASSERT_EQ(IdsOf(whole), IdsOf({ "Rigs/Big.frt", "Parts/Body.frt" }));

	module.Unload(world);
	const SAssetQuery strongRigs = SAssetQuery().Where(&SRigAfter::Power, ECompare::Ge, 10);
	CStreamableHandle query = world.Assets->LoadByQuery(strongRigs);
	CStreamableHandle live = world.Assets->LoadPrimary(IdOf("Rigs/Small.frt"), { "UI" });
	CStreamableHandle sources[] = {
		world.Assets->LoadPrimary(IdOf("Rigs/Small.frt"), { "UI" }), world.Assets->LoadPrimary(big, { "World" })
	};
	CStreamableHandle combined = CStreamableHandle::Combine(sources);
	for (CStreamableHandle& source : sources)
	{
		source.Release();
	}
	EXPECT_FALSE(query.IsComplete());
	EXPECT_FALSE(combined.IsComplete());
	module.Load(world, test::TypeDescOf<SRigAfter>(), true);
	uint32 frames = 0u;
	ASSERT_TRUE(world.RunUntilIdle([&]
	{
		++frames;
		EXPECT_EQ(IdsOf(ui), (std::vector<SAssetId64> { big })) << "frame " << frames;
		EXPECT_EQ(IdsOf(whole), Join({ { big }, ById({ "Parts/Badge.frt", "Parts/Body.frt" }) })) << "frame " << frames;
	}));
	EXPECT_EQ(IdsOf(query), (std::vector<SAssetId64> { big }));
	EXPECT_EQ(IdsOf(live), IdsOf({ "Rigs/Small.frt" }));
	EXPECT_EQ(
		IdsOf(combined),
		Join({ IdsOf({ "Rigs/Small.frt", "Rigs/Big.frt" }), ById({ "Parts/Badge.frt", "Parts/Body.frt" }) }));
	EXPECT_TRUE(
		world.IsLoaded(ui) && world.IsLoaded(whole) && world.IsLoaded(query) && world.IsLoaded(live)
		&& world.IsLoaded(combined));
	const TAssetPtr<SRigAfter> rig = query.Get<SRigAfter>();
	ASSERT_TRUE(rig);
	EXPECT_EQ(rig->Power, 20);
}

/**
 * Three requests that admission holds when the module goes: a query's, a combined one and a live one. The rigs' payloads, which
 * kept the pool over its budget, go with the module, so the host's resume admits all three at once, before any frame. What they
 * were expanded to came from the old build's records; what they load is what the new build's say.
 */
TEST(RegistryRequestTest, WhatAdmissionHoldsThroughAReloadIsReadFromTheNewBuildsRecords)
{
	FRT_TEST_MEMORY_POOL();
	const test::manager::CManagerTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	CRigModule module(test::TypeDescOf<SRigBefore>());
	CRequestWorld world;
	world.WriteParts({ "Badge", "Weight" });
	world.Write("Rigs/Big.frt", "$type: RequestTest.Rig\nGrade: 2\nBadge: /Project/Parts/Badge.frt\n");
	world.Write("Rigs/Small.frt", "$type: RequestTest.Rig\n");
	world.Start(1u);
	const SAssetId64 big = IdOf("Rigs/Big.frt");
	const SAssetId64 little = IdOf("Rigs/Small.frt");
	const SAssetId64 badge = IdOf("Parts/Badge.frt");
	const SAssetId64 weight = IdOf("Parts/Weight.frt");
	const auto load = [&] (SAssetId64 Id)
	{
		return world.Streamable->Request(std::span<const SAssetId64>(&Id, 1u), ELoadPriority::High);
	};
	CStreamableHandle filler = load(weight);
	ASSERT_TRUE(world.RunUntilIdle());
	ASSERT_EQ(world.StateOf(weight), EAssetState::Ready);

	// A combined request has something to expand only when its sources wait for the scan or, as here, for a module.
	module.Unload(world);
	CStreamableHandle query =
		world.Assets->LoadByQuery(SAssetQuery().Where(&SRigBefore::Grade, ECompare::Lt, 3).OrderBy("Grade", false));
	CStreamableHandle live = world.Assets->LoadPrimary(big, { "UI" });
	CStreamableHandle sources[] = {
		world.Assets->LoadPrimary(big, { "UI" }), world.Assets->LoadPrimary(little, { "UI" })
	};
	CStreamableHandle combined = CStreamableHandle::Combine(sources);
	for (CStreamableHandle& source : sources)
	{
		source.Release();
	}
	module.Load(world, test::TypeDescOf<SRigBefore>(), false);
	CStreamableHandle rig = load(little);
	ASSERT_TRUE(test::WaitUntil([&]
	{
		world.Pump();
		return rig.IsComplete();
	}, std::chrono::seconds(60)));
	filler.Release();
	for (uint32 frame = 0u; frame < 3u; ++frame)
	{
		world.Pump();
	}
	ASSERT_EQ(world.StateOf(weight), EAssetState::Registered) << "the rig alone keeps the pool over its budget";
	ASSERT_EQ(world.Streamable->GetStats().AdmissionWaiting, 3u);
	ASSERT_EQ(IdsOf(query), (std::vector<SAssetId64> { big, little }));
	ASSERT_EQ(IdsOf(live), (std::vector<SAssetId64> { big, badge }));
	ASSERT_EQ(IdsOf(combined), (std::vector<SAssetId64> { big, badge, little }));

	module.Unload(world);
	module.Load(world, test::TypeDescOf<SRigAfter>(), true);
	EXPECT_EQ(world.Streamable->GetStats().AdmissionWaiting, 0u) << "before any frame";
	EXPECT_EQ(IdsOf(query), (std::vector<SAssetId64> { big })) << "the other's grade is 5 now";
	EXPECT_EQ(IdsOf(live), (std::vector<SAssetId64> { big }));
	EXPECT_EQ(IdsOf(combined), (std::vector<SAssetId64> { big, little }));
	ASSERT_TRUE(
		world.RunUntilIdle([&] { EXPECT_NE(world.StateOf(badge), EAssetState::Ready) << "no request asks for it"; }));
	EXPECT_EQ(IdsOf(query), (std::vector<SAssetId64> { big }));
	EXPECT_EQ(IdsOf(combined), (std::vector<SAssetId64> { big, little }));
	EXPECT_TRUE(world.IsLoaded(query) && world.IsLoaded(live) && world.IsLoaded(combined));
}

/**
 * The new build does not load, and frames go by until one does. A request made meanwhile, or while the module was replaced, is
 * answered at once: a query fails, for nobody knows its type, and nothing waits for a build that may never come. When a build
 * loads, the queries are asked again, a combined request's too, or they would lack the module's assets for good. A failure from
 * before all this stays one. The bundles are the last build's all the time, so no member leaves.
 */
TEST(RegistryRequestTest, WhatWasAskedForAfterAFailedReloadIsReadAgainWhenAModuleIsBack)
{
	FRT_TEST_MEMORY_POOL();
	const test::manager::CManagerTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	CRigModule module(test::TypeDescOf<SRigBefore>());
	CRequestWorld world;
	world.WriteParts({ "Icon" });
	world.Write("Rigs/Big.frt", "$type: RequestTest.Rig\nGrade: 2\nSpare: /Project/Rigs/Small.frt\n");
	world.Write("Rigs/Small.frt", "$type: RequestTest.Rig\n");
	world.Write("Weapons/Rifle.frt", "$type: ManagerTest.Weapon\nIcon: /Project/Parts/Icon.frt\n");
	world.Start();
	const SAssetId64 big = IdOf("Rigs/Big.frt");
	const SAssetId64 little = IdOf("Rigs/Small.frt");
	const SAssetId64 rifle = IdOf("Weapons/Rifle.frt");
	const SAssetId64 icon = IdOf("Parts/Icon.frt");
	test::CLogCapture capture;
	CStreamableHandle live = world.Assets->LoadPrimary(big, { "Spare" });
	CStreamableHandle refused = world.Assets->LoadByQuery(SAssetQuery().Where(&SRigBefore::Power, ECompare::Ge, 3));
	ASSERT_TRUE(world.RunUntilIdle());
	ASSERT_TRUE(refused.IsComplete() && refused.HasFailures()) << "Power is no key of this build";
	ASSERT_EQ(IdsOf(live), (std::vector<SAssetId64> { big, little }));

	std::vector<CStreamableHandle> queries;
	std::vector<CStreamableHandle> empty;
	std::vector<CStreamableHandle> combined;
	const auto ask = [&]
	{
		queries.push_back(world.Assets->LoadByQuery(
			SAssetQuery().Where(&SRigBefore::Grade, ECompare::Lt, 3).OrderBy("Grade", false)));
		empty.push_back(world.Assets->LoadByQuery(SAssetQuery().Where(&SRigBefore::Grade, ECompare::Gt, 100)));
		CStreamableHandle sources[] = {
			world.Assets->LoadPrimary(big, { "Spare" }), world.Assets->LoadPrimary(rifle, { "UI" }),
			world.Assets->LoadByQuery(SAssetQuery().Where(&SRigBefore::Grade, ECompare::Eq, 2))
		};
		combined.push_back(CStreamableHandle::Combine(sources));
		for (CStreamableHandle& source : sources)
		{
			source.Release();
		}
	};
	module.Unload(world);
	ask();
	CStreamableHandle withRefused[] = { std::move(refused), world.Assets->LoadPrimary(rifle, { "UI" }) };
	const CStreamableHandle stillRefused = CStreamableHandle::Combine(withRefused);
	module.FailToLoad();
	ASSERT_TRUE(world.RunUntilIdle());
	ask();
	ASSERT_TRUE(world.RunUntilIdle()) << "no request waits for the module";
	for (size_t i = 0u; i < 2u; ++i)
	{
		SCOPED_TRACE(i);
		EXPECT_TRUE(queries[i].IsComplete() && queries[i].HasFailures());
		EXPECT_EQ(queries[i].GetNum(), 0u);
		EXPECT_TRUE(empty[i].IsComplete() && empty[i].HasFailures());
		EXPECT_EQ(IdsOf(combined[i]), (std::vector<SAssetId64> { big, little, rifle, icon }));
		EXPECT_TRUE(combined[i].IsComplete() && combined[i].HasFailures());
	}
	EXPECT_EQ(IdsOf(live), (std::vector<SAssetId64> { big, little }));
	EXPECT_EQ(world.StateOf(icon), EAssetState::Ready) << "what is not the module's loads";

	module.Load(world, test::TypeDescOf<SRigBefore>(), true);
	ASSERT_TRUE(world.RunUntilIdle());
	EXPECT_EQ(IdsOf(live), (std::vector<SAssetId64> { big, little }));
	EXPECT_TRUE(world.IsLoaded(live));
	for (size_t i = 0u; i < 2u; ++i)
	{
		SCOPED_TRACE(i);
		EXPECT_EQ(IdsOf(queries[i]), (std::vector<SAssetId64> { big, little }));
		EXPECT_TRUE(world.IsLoaded(queries[i]));
		EXPECT_TRUE(empty[i].IsComplete() && !empty[i].HasFailures()) << "it compiles now, and finds nothing";
		EXPECT_EQ(IdsOf(combined[i]), (std::vector<SAssetId64> { big, little, rifle, icon, big }));
		EXPECT_TRUE(world.IsLoaded(combined[i]));
	}
	EXPECT_TRUE(stillRefused.IsComplete() && stillRefused.HasFailures());
	EXPECT_EQ(CountLines(capture, "which the cook does not ship"), 0u);
	EXPECT_EQ(CountLines(capture, "declares the bundle"), 0u);
}
#endif
