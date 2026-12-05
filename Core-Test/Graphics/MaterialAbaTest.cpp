// V3, the ABA regression (AssetManager-Design §14.1; M7 decision 4; M9a decision 31; pieces R7a, then R9b): since module ABI
// 10 the GPU scene keys its material entries by the material slot's HAsset (index and generation), no longer by the
// `const SMaterial*` it reads, so a freed slot's key may never name another material, while a payload's freed address may
// well be taken by the next one. Invariants:
// - control: in this configuration a material payload's allocation (memory::NewUnmanaged<SMaterial>, as Finalize makes it)
//   freed and made again returns the same address, so the scenario below can see a reuse (if it did not, the test would
//   prove nothing, and it stops saying so);
// - material A loaded by a handle and released, its slot freed (SoftCacheMinFrames 0, a CpuData budget under one material,
//   then a Pump: the pool's evictions rose), then material B loaded by a handle: B's slot is not A's HAsset (a reused index
//   has a new generation), A's old HAsset resolves to nothing (the GPU scene's lookup of it answers no payload), and
//   loading A again gives a slot of its own with A's values;
// - the check can fail: keyed by the payload's address instead (as the GPU scene was until M9a), the same scenario sees B
//   at A's freed address.
// The GPU half is the smoke's CheckMaterialEntries (piece R7b). A scratch project with a non-ASCII name and its own DDC;
// every wait is bounded. Needs the dev pipeline: Release skips it.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <cstdio>
#include <filesystem>

#include "Assets/Runtime/BoundedWaits.h"
#include "Graphics/MaterialStageWorld.h"

#include "Assets/AssetRef.h"
#include "Assets/Runtime/AssetPtr.h"
#include "Assets/Runtime/CpuDataPool.h"
#include "Assets/Runtime/SlotApi.h"
#include "Graphics/Render/Material.h"
#include "Memory/Memory.h"

using namespace frt;
using namespace frt::graphics;


namespace
{
// The control: whether this configuration's allocator hands a freed material payload's block to the next one of its size.
bool AllocatorReusesAFreedMaterialsAddress ()
{
	SMaterial* const first = memory::NewUnmanaged<SMaterial>();
	const void* const address = first;
	first->~SMaterial();
	memory::DestroyUnmanaged(first);
	SMaterial* const again = memory::NewUnmanaged<SMaterial>();
	const bool bReused = again == address;
	again->~SMaterial();
	memory::DestroyUnmanaged(again);
	return bReused;
}
}


TEST(MaterialAbaTest, AFreedMaterialAllocationIsReusedSoTheScenarioCanSeeReuse)
{
	FRT_TEST_MEMORY_POOL();
	ASSERT_TRUE(AllocatorReusesAFreedMaterialsAddress()) << "this configuration's allocator does not hand a freed SMaterial's address to the next "
		"one: the ABA scenario cannot detect a reuse here, so it proves nothing (adjust the control before trusting it)";
}


#if FRT_WITH_DEV_TOOLS
namespace
{
using test::material_stage::CMaterialStage;
using test::material_stage::IdOf;
using test::material_stage::MaterialDocument;
using test::material_stage::WriteAsset;

constexpr FStringLiteral GuidA = "c2d4e6f8a1b3c5d7e9f0a2b4c6d8e001";
constexpr FStringLiteral GuidB = "c2d4e6f8a1b3c5d7e9f0a2b4c6d8e002";

// How the scenario keys a material, as the GPU scene would: by its slot (M9a) or by its payload's address (before).
enum class EKey : uint8
{
	Slot,
	Address,
};

// The scenario (see the header): whether it holds under Key.
::testing::AssertionResult RunAbaScenario (EKey Key)
{
	CMaterialStage world(Key == EKey::Address ? FStringView("ABA 复用 адреса") : FStringView("ABA 复用"));
	if (!WriteAsset(world.Content(FStringView("Матеріал А.frt")), MaterialDocument("roughness: 0.25\nmetallic: 0.5\n").View(), GuidA)
		|| !WriteAsset(world.Content(FStringView("Матеріал Б.frt")), MaterialDocument("roughness: 0.75\n").View(), GuidB))
	{
		return ::testing::AssertionFailure() << "the scratch project was not written";
	}
	world.Config.SetOverride("Assets", "SoftCacheMinFrames", "0");
	CMaterialStage::SOptions options;
	options.bAttach = false;
	if (const FString error = world.Start(options); !error.IsEmpty())
	{
		return ::testing::AssertionFailure() << error.CStr();
	}
	assets::CStreamableManager& manager = world.Manager();
	assets::CCpuDataPool& pool = assets::GetCpuDataPool(manager);

	// A, loaded by a handle and released; its slot evicted under a budget below one material.
	assets::HAsset slotA;
	const SMaterial* addressA = nullptr;
	{
		const assets::TAssetPtr<SMaterial> a = test::LoadNowWithin(manager, assets::TSoftAssetRef<SMaterial> { IdOf(GuidA) }, 10.0);
		if (!a.IsReady() || a->Roughness != 0.25f)
		{
			return ::testing::AssertionFailure() << "A did not load";
		}
		slotA = a.GetSlot();
		addressA = a.Get();
	}
	const uint64 evictions = manager.GetStats().EvictionsTotal;
	pool.SetBudgetBytes(1u);
	if (!world.FramesUntil([&] { return manager.GetStats().EvictionsTotal > evictions; }, 10.0))
	{
		return ::testing::AssertionFailure() << "A's slot was not evicted";
	}
	pool.SetBudgetBytes(512ull * 1024u * 1024u);
	if (assets::detail::Resolve(slotA).IsValid())
	{
		return ::testing::AssertionFailure() << "A's slot is still live after its eviction";
	}

	// B, loaded by a handle: never under A's key.
	assets::TAssetPtr<SMaterial> b = test::LoadNowWithin(manager, assets::TSoftAssetRef<SMaterial> { IdOf(GuidB) }, 10.0);
	if (!b.IsReady() || b->Roughness != 0.75f)
	{
		return ::testing::AssertionFailure() << "B did not load";
	}
	if (Key == EKey::Address && b.Get() == addressA)
	{
		return ::testing::AssertionFailure() << "B's payload took A's freed address";
	}
	if (Key == EKey::Slot && b.GetSlot() == slotA)
	{
		return ::testing::AssertionFailure() << "B's slot is A's freed HAsset";
	}
	if (assets::detail::GetPayload(assets::detail::Resolve(slotA)) != nullptr)
	{
		return ::testing::AssertionFailure() << "A's freed HAsset still answers a payload";
	}

	// A again: a slot of its own, A's values.
	assets::TAssetPtr<SMaterial> again = test::LoadNowWithin(manager, assets::TSoftAssetRef<SMaterial> { IdOf(GuidA) }, 10.0);
	if (!again.IsReady() || again->Roughness != 0.25f || again->Metallic != 0.5f)
	{
		return ::testing::AssertionFailure() << "loading A again did not give A's values";
	}
	if (again.GetSlot() == slotA || again.GetSlot() == b.GetSlot())
	{
		return ::testing::AssertionFailure() << "loading A again gave an old or another material's HAsset";
	}
	b.Reset();
	again.Reset();
	return ::testing::AssertionSuccess();
}
}


TEST(MaterialAbaTest, AFreedMaterialSlotsKeyIsNeverTakenByAnotherMaterialWhileItsAddressIs)
{
	FRT_TEST_MEMORY_POOL();
	ASSERT_TRUE(AllocatorReusesAFreedMaterialsAddress()) << "the control failed: see AFreedMaterialAllocationIsReusedSoTheScenarioCanSeeReuse";
	EXPECT_TRUE(RunAbaScenario(EKey::Slot));
	const ::testing::AssertionResult byAddress = RunAbaScenario(EKey::Address);
	EXPECT_FALSE(byAddress) << "keyed by the payload's address the scenario must fail, and it held";
	std::printf("[ aba      ] keyed by address: %s\n", byAddress ? "held (wrong)" : byAddress.message());
}
#endif
