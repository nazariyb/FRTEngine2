// test::LoadNowWithin (Core-Test/Assets/Runtime/BoundedWaits.h; M7 decisions 39, 40): LoadNow with the test's own deadline.
// Invariants, over the streamable manager's test world:
// - a load that completes in time gives LoadNow's answer: the Ready slot (typed: a strong handle to the payload), and a
//   Failed one with its placeholder, without counting a LoadNow;
// - a load that cannot complete in time fails the test once, naming the deadline, and returns an invalid slot - it never
//   hangs: the wait ends at the deadline although the decode is still held;
// - a null id loads nothing.
#include <gtest/gtest.h>
#include <gtest/gtest-spi.h>

#include "Assets/Runtime/BoundedWaits.h"
#include "Assets/Runtime/FakeCatalog.h"
#include "Assets/Runtime/TestAssetTypes.h"
#include "Reflect/ScopedTestTypes.h"

#include "Assets/Runtime/AssetPtr.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Platform/Timestamp.h"

using namespace frt;
using namespace frt::assets;
using test::CStreamableTestWorld;
using test::TestId;


TEST(BoundedWaits, ALoadThatCompletesInTimeGivesLoadNowsAnswerWithoutCountingALoadNow)
{
	test::CScopedTestTypes types { test::TypeDescOf<test::STestBlob>() };
	ASSERT_TRUE(types.IsRegistered());
	const reflect::TypeId blobType = test::CScopedTestTypes::Find<test::STestBlob>();
	CStreamableTestWorld world;
	const SAssetId64 a = TestId(1u);
	const SAssetId64 broken = TestId(2u);
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "within" }, EChunkCodec::None, blobType);
	world.AddAsset(broken, test::STestAssetTypes::BlobIndex, { "fail-decode" }, EChunkCodec::None, blobType);

	const HAsset slot = test::LoadNowWithin(world.Get(), a, 10.0);
	ASSERT_TRUE(slot.IsValid());
	EXPECT_EQ(world.StateOf(slot), EAssetState::Ready);
	EXPECT_EQ(world.TextOf(slot), "within");

	const TAssetPtr<test::STestBlob> typed =
		test::LoadNowWithin(world.Get(), TSoftAssetRef<test::STestBlob> { a }, 10.0);
	ASSERT_TRUE(typed.IsValid());
	EXPECT_EQ(typed->Text, "within");

	const HAsset failed = test::LoadNowWithin(world.Get(), broken, 10.0);
	ASSERT_TRUE(failed.IsValid()) << "a failure completes the request: LoadNow's Failed slot";
	EXPECT_EQ(world.StateOf(failed), EAssetState::Failed);

	EXPECT_FALSE(test::LoadNowWithin(world.Get(), SAssetId64 {}, 10.0).IsValid());
	EXPECT_EQ(world.Get().GetStats().LoadNowTotal, 0u) << "LoadNow's own count";
}

TEST(BoundedWaits, ALoadThatCannotCompleteInTimeFailsTheTestOnceAndReturnsAnInvalidSlot)
{
	CStreamableTestWorld world;
	const SAssetId64 a = TestId(1u);
	world.AddAsset(a, test::STestAssetTypes::BlobIndex, { "held" });
	world.Types.Blob.DecodeGate.Close();   // the decode waits (at most 10 s) until the gate opens
	HAsset slot;
	const double started = platform::TimestampToSeconds(platform::ReadTimestamp());
	EXPECT_NONFATAL_FAILURE(slot = test::LoadNowWithin(world.Get(), a, 0.25), "did not complete within 0.25 s");
	const double waited = platform::TimestampToSeconds(platform::ReadTimestamp()) - started;
	world.Types.Blob.DecodeGate.Open();
	EXPECT_FALSE(slot.IsValid());
	EXPECT_LT(waited, 5.0) << "the wait ended at its deadline, not at the decode gate's 10 s";
}
