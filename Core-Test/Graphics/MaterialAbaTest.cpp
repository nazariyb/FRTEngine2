// V3, the ABA regression (AssetManager-Design §14.1; M7 decision 4; piece R7a): the GPU scene keys its material entries by
// `const SMaterial*`, so no material's address may ever be taken by another material within a stage. Invariants:
// - control: in this configuration a NewShared<SMaterial>() freed and allocated again returns the same address, so the
//   scenario below can see a reuse (if it did not, the test would prove nothing, and it stops saying so);
// - material A loaded by a handle and released, its slot freed (SoftCacheMinFrames 0, a CpuData budget under one material,
//   then a Pump: the pool's evictions rose), then material B loaded by a handle: B's live object is not at A's address,
//   the bridge still holds A's live object at its old address with A's values and Version, and loading A again gives that
//   address with Version + 1;
// - the check can fail: with the bridge's test seam making a slot's Unload drop the live object (as a bridge that let a
//   freed slot's address be taken again would), the same scenario fails it.
// The GPU half is the smoke's CheckMaterialEntries (piece R7b). A scratch project with a non-ASCII name and its own DDC; the
// stage installs its bridge and leaves none; every wait is bounded. Needs the dev pipeline: Release skips it.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <filesystem>

#include "Assets/Runtime/BoundedWaits.h"
#include "Graphics/MaterialStageWorld.h"

#include "Assets/AssetRef.h"
#include "Assets/Runtime/AssetPtr.h"
#include "Assets/Runtime/CpuDataPool.h"
#include "Graphics/Render/Material.h"
#include "Memory/Memory.h"

using namespace frt;
using namespace frt::graphics;


namespace
{
// The control: whether this configuration's allocator hands a freed SMaterial's block to the next one of its size.
bool AllocatorReusesAFreedMaterialsAddress ()
{
	const void* first = nullptr;
	{
		const memory::TRefShared<SMaterial> material = memory::NewShared<SMaterial>();
		first = material.GetRawIgnoringLifetime();
	}
	const memory::TRefShared<SMaterial> again = memory::NewShared<SMaterial>();
	return again.GetRawIgnoringLifetime() == first;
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

// The scenario, over a stage whose bridge drops live objects at Unload when bSeam: whether it holds (see the header).
::testing::AssertionResult RunAbaScenario (bool bSeam)
{
	CMaterialStage world(bSeam ? FStringView("ABA 复用 шов") : FStringView("ABA 复用"));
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
	world.Bridge().SetUnloadDropsLiveForTest(bSeam);
	assets::CStreamableManager& manager = world.Manager();
	assets::CCpuDataPool& pool = assets::GetCpuDataPool(manager);

	// A, loaded by a handle and released; its slot evicted under a budget below one material.
	const SMaterial* addressA = nullptr;
	uint32 versionA = 0u;
	{
		const assets::TAssetPtr<SMaterial> a = test::LoadNowWithin(manager, assets::TSoftAssetRef<SMaterial> { IdOf(GuidA) }, 10.0);
		if (!a.IsReady() || a->Roughness != 0.25f)
		{
			return ::testing::AssertionFailure() << "A did not load";
		}
		addressA = a.Get();
		versionA = a->Version;
	}
	const uint64 evictions = manager.GetStats().EvictionsTotal;
	pool.SetBudgetBytes(1u);
	if (!world.FramesUntil([&] { return manager.GetStats().EvictionsTotal > evictions; }, 10.0))
	{
		return ::testing::AssertionFailure() << "A's slot was not evicted";
	}
	pool.SetBudgetBytes(512ull * 1024u * 1024u);

	// B, loaded by a handle: never at A's address, whose live object the bridge keeps.
	const assets::TAssetPtr<SMaterial> b = test::LoadNowWithin(manager, assets::TSoftAssetRef<SMaterial> { IdOf(GuidB) }, 10.0);
	if (!b.IsReady() || b->Roughness != 0.75f)
	{
		return ::testing::AssertionFailure() << "B did not load";
	}
	if (b.Get() == addressA)
	{
		return ::testing::AssertionFailure() << "B's live object took A's freed address";
	}
	const memory::TRefShared<SMaterial> keptA = world.Bridge().FindLive(IdOf(GuidA));
	if (!keptA || keptA.GetRawIgnoringLifetime() != addressA)
	{
		return ::testing::AssertionFailure() << "the bridge no longer holds A's live object at its old address";
	}
	if (keptA->Roughness != 0.25f || keptA->Metallic != 0.5f || keptA->Version != versionA)
	{
		return ::testing::AssertionFailure() << "A's live object lost its values or its Version";
	}

	// A again: the same address, Version + 1.
	const assets::TAssetPtr<SMaterial> again = test::LoadNowWithin(manager, assets::TSoftAssetRef<SMaterial> { IdOf(GuidA) }, 10.0);
	if (!again.IsReady() || again.Get() != addressA || again->Version != versionA + 1u || again->Roughness != 0.25f)
	{
		return ::testing::AssertionFailure() << "loading A again did not give its address with Version + 1";
	}
	return ::testing::AssertionSuccess();
}
}


TEST(MaterialAbaTest, AFreedMaterialSlotsAddressIsNeverTakenByAnotherMaterialAndTheCheckFailsWhenTheBridgeDropsIt)
{
	FRT_TEST_MEMORY_POOL();
	ASSERT_TRUE(AllocatorReusesAFreedMaterialsAddress()) << "the control failed: see AFreedMaterialAllocationIsReusedSoTheScenarioCanSeeReuse";
	EXPECT_TRUE(RunAbaScenario(false));
	const ::testing::AssertionResult seam = RunAbaScenario(true);
	EXPECT_FALSE(seam) << "with the bridge's Unload dropping the live object the scenario must fail, and it held";
	std::printf("[ aba      ] with the seam: %s\n", seam ? "held (wrong)" : seam.message());
}
#endif
