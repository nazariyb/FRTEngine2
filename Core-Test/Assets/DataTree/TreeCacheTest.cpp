// The binary tree cache (design §5.5 step 1, §17 R11) and the in-memory tree LRU of the Data Browser. What must hold: a
// tree put under a document's content hash comes back equal without a YAML parse; the key holds the parser and binary
// versions, so a bump of either misses every old entry; a record that does not decode is a miss, counted as corrupt, never
// a bad tree; with no DDC every lookup misses; workers share one cache. The LRU keeps the most recently used trees within
// its byte budget, and an evicted tree lives on for the reader that holds it.
#include <gtest/gtest.h>
#include "TestCommon.h"

#include <filesystem>
#include <memory>
#include <system_error>
#include <thread>
#include <vector>

#include "DataTableFixture.h"

#include "Assets/DerivedDataCache.h"
#include "Assets/Pipeline/TreeCache.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Hash/StableHash.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"
#include "Reflect/DataTree.h"
#include "Reflect/DataTreeYaml.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::reflect;


namespace
{
CDataTree Parse (FStringView Text)
{
	CDataTree tree;
	SDiagnostic error;
	EXPECT_TRUE(ParseYaml(Text, tree, &error)) << error.Message.CStr();
	return tree;
}

hash::SContentHash HashOf (FStringView Text)
{
	return hash::HashContent(std::span(reinterpret_cast<const uint8*>(Text.GetData()), Text.Len()));
}


// Every test has a store of its own in a directory with a non-ASCII name, and no FRT_DDC_DIR of the developer's.
class TreeCacheTest : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
		const ::testing::TestInfo* test = ::testing::UnitTest::GetInstance()->current_test_info();
		Dir = std::filesystem::temp_directory_path()
			/ FString::Format("FRT Дерева 树 {}", platform::GetCurrentProcessId()).ToPath()
			/ FStringView(test->name()).ToPath();
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
		ASSERT_TRUE(std::filesystem::create_directories(Dir, ec)) << FString::FromUtf8Lossy(ec.message()).CStr();
		SavedUserDataDir = platform::GetEnvironmentPath("FRT_USER_DATA_DIR");
		SavedDdcDir = platform::GetEnvironmentPath("FRT_DDC_DIR");
		platform::SetEnvironmentPath("FRT_USER_DATA_DIR", Dir / "User");
		platform::SetEnvironmentPath("FRT_DDC_DIR", {});
		FString error;
		ASSERT_TRUE(Ddc.Open(Dir / FStringView("Сховище").ToPath(), &error)) << error.CStr();
	}

	virtual void TearDown () override
	{
		Ddc.Close();
		platform::SetEnvironmentPath("FRT_USER_DATA_DIR", SavedUserDataDir);
		platform::SetEnvironmentPath("FRT_DDC_DIR", SavedDdcDir);
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
		std::filesystem::remove(Dir.parent_path(), ec);
	}

	std::filesystem::path Dir;
	std::filesystem::path SavedUserDataDir;
	std::filesystem::path SavedDdcDir;
	CDerivedDataCache Ddc;
};
}


// ---- CTreeCache ----

TEST_F(TreeCacheTest, ATreePutUnderItsContentHashComesBackEqualWithoutAParse)
{
	const FString text = test::MakeDataTable(100u);
	const CDataTree tree = Parse(text.View());
	const hash::SContentHash hash = HashOf(text.View());
	CTreeCache cache(&Ddc);
	EXPECT_TRUE(cache.HasStore());

	CDataTree read;
	EXPECT_FALSE(cache.TryGet(hash, read));
	EXPECT_TRUE(read.IsEmpty());
	FString error;
	ASSERT_TRUE(cache.Put(hash, tree, &error)) << error.CStr();

	const uint64 parses = GetYamlParseCount();
	ASSERT_TRUE(cache.TryGet(hash, read));
	EXPECT_TRUE(read == tree);   // every node, style, key and position
	EXPECT_EQ(read.Find("Rows.Ammo00003.$id").GetLine(), tree.Find("Rows.Ammo00003.$id").GetLine());
	EXPECT_EQ(GetYamlParseCount(), parses);

	// A second cache over the same store, as another worker or the next session sees it.
	CTreeCache other(&Ddc);
	CDataTree again;
	EXPECT_TRUE(other.TryGet(hash, again));
	EXPECT_TRUE(again == tree);

	const STreeCacheCounters counters = cache.GetCounters();
	EXPECT_EQ(counters.Hits, 1u);
	EXPECT_EQ(counters.Misses, 1u);
	EXPECT_EQ(counters.Puts, 1u);
	EXPECT_EQ(counters.Corrupt, 0u);
	cache.ResetCounters();
	EXPECT_EQ(cache.GetCounters().Hits, 0u);
	EXPECT_EQ(cache.GetCounters().Puts, 0u);
}

TEST_F(TreeCacheTest, AnotherDocumentsHashMisses)
{
	CTreeCache cache(&Ddc);
	ASSERT_TRUE(cache.Put(HashOf("A: 1\n"), Parse("A: 1\n")));
	CDataTree read;
	EXPECT_FALSE(cache.TryGet(HashOf("A: 2\n"), read));
	EXPECT_TRUE(cache.TryGet(HashOf("A: 1\n"), read));
	EXPECT_EQ(read.Find("A").GetText(), "1");
}

TEST_F(TreeCacheTest, ABumpOfTheParserOrBinaryVersionMissesEveryOldEntry)
{
	const hash::SContentHash hash = HashOf("A: 1\n");
	const hash::SContentHash key = CTreeCache::ComputeKey(hash);
	EXPECT_NE(key, CTreeCache::ComputeKey(hash, CDataTree::ParserVersion + 1u));
	EXPECT_NE(key, CTreeCache::ComputeKey(hash, CDataTree::ParserVersion, CDataTree::BinaryVersion + 1u));
	EXPECT_NE(key, CTreeCache::ComputeKey(HashOf("A: 2\n")));
	EXPECT_EQ(key, CTreeCache::ComputeKey(hash, CDataTree::ParserVersion, CDataTree::BinaryVersion));

	CTreeCache current(&Ddc);
	ASSERT_TRUE(current.Put(hash, Parse("A: 1\n")));
	CTreeCache bumped(&Ddc, CDataTree::ParserVersion + 1u);
	CDataTree read;
	EXPECT_FALSE(bumped.TryGet(hash, read));
	EXPECT_EQ(bumped.GetCounters().Misses, 1u);
	EXPECT_EQ(bumped.GetCounters().Corrupt, 0u);
	// The old entry is still there for the old version: a miss deletes nothing.
	EXPECT_TRUE(current.TryGet(hash, read));
	// The record lives in the Intermediate bucket.
	EXPECT_TRUE(std::filesystem::exists(Ddc.GetRecordPath(CTreeCache::Bucket, key)));
}

TEST_F(TreeCacheTest, ARecordThatDoesNotDecodeIsACorruptMissNeverABadTree)
{
	const hash::SContentHash hash = HashOf("A: 1\n");
	const hash::SContentHash key = CTreeCache::ComputeKey(hash);
	CTreeCache cache(&Ddc);
	CDataTree read;

	// A well-formed DDC record whose value is not a tree.
	SDdcRecord record;
	record.Builder = FString(CTreeCache::BuilderName);
	SDdcValue& value = record.Values.emplace_back();
	value.Name = FString(CTreeCache::ValueName);
	value.Bytes = { 1u, 2u, 3u, 4u, 5u };
	ASSERT_TRUE(Ddc.PutRecord(CTreeCache::Bucket, key, record));
	EXPECT_FALSE(cache.TryGet(hash, read));
	EXPECT_TRUE(read.IsEmpty());
	EXPECT_EQ(cache.GetCounters().Corrupt, 1u);

	// A record without the tree's value, and one of another builder.
	record.Values[0].Name = FString("Other");
	ASSERT_TRUE(Ddc.PutRecord(CTreeCache::Bucket, key, record));
	EXPECT_FALSE(cache.TryGet(hash, read));
	std::vector<uint8> bytes;
	Parse("A: 1\n").Serialize(bytes);
	record.Values[0] = { .Name = FString(CTreeCache::ValueName), .Bytes = bytes };
	record.Builder = FString("Shader");
	ASSERT_TRUE(Ddc.PutRecord(CTreeCache::Bucket, key, record));
	EXPECT_FALSE(cache.TryGet(hash, read));
	EXPECT_EQ(cache.GetCounters().Corrupt, 3u);

	// The next Put overwrites it.
	ASSERT_TRUE(cache.Put(hash, Parse("A: 1\n")));
	EXPECT_TRUE(cache.TryGet(hash, read));

	// A record file damaged on disk (a truncated write): the DDC's checksum makes it a miss.
	const std::filesystem::path path = Ddc.GetRecordPath(CTreeCache::Bucket, key);
	const uintmax_t size = std::filesystem::file_size(path);
	std::filesystem::resize_file(path, size / 2u);
	EXPECT_FALSE(cache.TryGet(hash, read));
	EXPECT_TRUE(read.IsEmpty());
}

TEST_F(TreeCacheTest, WithoutADdcEveryLookupMissesAndNothingIsStored)
{
	CTreeCache cache(nullptr);
	EXPECT_FALSE(cache.HasStore());
	const hash::SContentHash hash = HashOf("A: 1\n");
	FString error;
	EXPECT_FALSE(cache.Put(hash, Parse("A: 1\n"), &error));
	EXPECT_FALSE(error.IsEmpty());
	CDataTree read;
	EXPECT_FALSE(cache.TryGet(hash, read));
	EXPECT_FALSE(cache.TryGet(hash, read));
	EXPECT_EQ(cache.GetCounters().Misses, 2u);
	EXPECT_EQ(cache.GetCounters().Puts, 0u);
}

TEST_F(TreeCacheTest, WorkersShareOneCache)
{
	constexpr uint32 Threads = 8u;
	constexpr uint32 PerThread = 12u;
	CTreeCache cache(&Ddc);
	std::vector<std::thread> threads;
	std::vector<uint32> failures(Threads, 0u);
	for (uint32 t = 0u; t < Threads; ++t)
	{
		threads.emplace_back([&cache, &failures, t] ()
		{
			for (uint32 i = 0u; i < PerThread; ++i)
			{
				// Each thread its own documents: one store, many writers and readers at once.
				const FString text = FString::Format("Doc: {}\nRows:\n  A:\n    V: {}\n", t * PerThread + i, i);
				CDataTree tree;
				if (!ParseYaml(text.View(), tree) || !cache.Put(HashOf(text.View()), tree))
				{
					++failures[t];
					continue;
				}
				CDataTree read;
				if (!cache.TryGet(HashOf(text.View()), read) || !(read == tree))
				{
					++failures[t];
				}
			}
		});
	}
	for (std::thread& thread : threads)
	{
		thread.join();
	}
	for (uint32 t = 0u; t < Threads; ++t)
	{
		EXPECT_EQ(failures[t], 0u) << "thread " << t;
	}
	EXPECT_EQ(cache.GetCounters().Hits, Threads * PerThread);
	EXPECT_EQ(cache.GetCounters().Puts, Threads * PerThread);
}


// ---- CTreeLru ----


namespace
{
hash::SContentHash LruHash (uint32 I)
{
	return HashOf(FString::Format("doc {}", I).View());
}

std::shared_ptr<const CDataTree> LruTree (uint32 I)
{
	return std::make_shared<const CDataTree>(Parse(FString::Format("Value: {}\n", I).View()));
}
}


TEST(TreeLruTest, ItHoldsTheMostRecentlyUsedTreesWithinItsBytes)
{
	CTreeLru lru(300u);
	EXPECT_EQ(lru.GetCapacityBytes(), 300u);
	lru.Put(LruHash(1u), LruTree(1u), 100u);
	lru.Put(LruHash(2u), LruTree(2u), 100u);
	lru.Put(LruHash(3u), LruTree(3u), 100u);
	EXPECT_EQ(lru.GetCount(), 3u);
	EXPECT_EQ(lru.GetHeldBytes(), 300u);

	// Reading 1 makes 2 the least recently used, so 4 pushes 2 out.
	ASSERT_NE(lru.Find(LruHash(1u)), nullptr);
	lru.Put(LruHash(4u), LruTree(4u), 100u);
	EXPECT_EQ(lru.Find(LruHash(2u)), nullptr);
	EXPECT_NE(lru.Find(LruHash(1u)), nullptr);
	EXPECT_NE(lru.Find(LruHash(3u)), nullptr);
	EXPECT_EQ(lru.Find(LruHash(4u))->Find("Value").GetText(), "4");
	EXPECT_EQ(lru.GetHeldBytes(), 300u);

	// One large tree pushes out as many as it needs; one larger than everything is not held.
	lru.Put(LruHash(5u), LruTree(5u), 250u);
	EXPECT_EQ(lru.GetCount(), 1u);
	EXPECT_EQ(lru.GetHeldBytes(), 250u);
	lru.Put(LruHash(6u), LruTree(6u), 301u);
	EXPECT_EQ(lru.Find(LruHash(6u)), nullptr);
	EXPECT_NE(lru.Find(LruHash(5u)), nullptr);

	lru.Clear();
	EXPECT_EQ(lru.GetCount(), 0u);
	EXPECT_EQ(lru.GetHeldBytes(), 0u);
}

TEST(TreeLruTest, PuttingAHashAgainReplacesItsTreeAndItsBytes)
{
	CTreeLru lru(1000u);
	lru.Put(LruHash(1u), LruTree(1u), 400u);
	lru.Put(LruHash(1u), LruTree(9u), 100u);
	EXPECT_EQ(lru.GetCount(), 1u);
	EXPECT_EQ(lru.GetHeldBytes(), 100u);
	EXPECT_EQ(lru.Find(LruHash(1u))->Find("Value").GetText(), "9");
	lru.Put(LruHash(2u), nullptr, 10u);
	EXPECT_EQ(lru.GetCount(), 1u);
}

TEST(TreeLruTest, EveryEntryCostsSomethingSoEmptyTreesCannotPileUp)
{
	// An empty document's tree estimates at 0 bytes; held at 0, it would never count toward the capacity and the Data
	// Browser over many empty documents would keep every one. Each entry costs at least its overhead.
	const std::shared_ptr<const CDataTree> empty = std::make_shared<const CDataTree>();
	CTreeLru lru(10u * CTreeLru::EntryOverheadBytes);
	for (uint32 i = 0u; i < 100u; ++i)
	{
		lru.Put(LruHash(i), empty);
	}
	EXPECT_EQ(lru.GetCount(), 10u);
	EXPECT_EQ(lru.GetHeldBytes(), 10u * CTreeLru::EntryOverheadBytes);
	// A smaller explicit size is raised to the floor too.
	lru.Put(LruHash(1000u), LruTree(1u), 1u);
	EXPECT_EQ(lru.GetCount(), 10u);
	EXPECT_NE(lru.Find(LruHash(1000u)), nullptr);

	// A capacity of 0 holds nothing at all.
	CTreeLru none(0u);
	none.Put(LruHash(1u), empty);
	EXPECT_EQ(none.GetCount(), 0u);
	EXPECT_EQ(none.GetHeldBytes(), 0u);
}

TEST(TreeLruTest, AnEvictedTreeLivesOnForTheReaderThatHoldsIt)
{
	CTreeLru lru(100u);
	lru.Put(LruHash(1u), LruTree(1u), 100u);
	const std::shared_ptr<const CDataTree> held = lru.Find(LruHash(1u));
	lru.Put(LruHash(2u), LruTree(2u), 100u);
	EXPECT_EQ(lru.Find(LruHash(1u)), nullptr);
	ASSERT_NE(held, nullptr);
	EXPECT_EQ(held->Find("Value").GetText(), "1");
}

TEST(TreeLruTest, ATreesBytesAreEstimatedFromWhatItHolds)
{
	EXPECT_EQ(CTreeLru::EstimateBytes(CDataTree()), 0u);
	const uint64 smallest = CTreeLru::EstimateBytes(Parse("A: 1\n"));
	const uint64 larger = CTreeLru::EstimateBytes(Parse(test::MakeDataTable(10u).View()));
	const uint64 largest = CTreeLru::EstimateBytes(Parse(test::MakeDataTable(1000u).View()));
	EXPECT_GT(smallest, 0u);
	EXPECT_GT(larger, smallest);
	EXPECT_GT(largest, larger * 50u);
	// Put without a byte count estimates it.
	CTreeLru lru;
	EXPECT_EQ(lru.GetCapacityBytes(), CTreeLru::DefaultCapacityBytes);
	lru.Put(LruHash(1u), std::make_shared<const CDataTree>(Parse("A: 1\n")));
	EXPECT_EQ(lru.GetHeldBytes(), smallest);
}
