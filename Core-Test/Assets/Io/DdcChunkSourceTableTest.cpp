// CDdcChunkSource's tables (Assets/Io/DdcChunkSource.h, M6 decision 36): what the build service publishes resolves by
// (asset, chunk index) in one lookup, Header first, with the location's range, sizes, codec and raw hash unchanged; a
// file the store holds is one FileIndex however many chunks name it, and an index never changes meaning, so a stale
// completion cannot name another file; a publish replaces the asset's chunks and Forget drops them while the file table
// keeps its paths; a location that could name a file outside the store is refused; a transient build's blocks resolve as
// memory locations; a chunk id compares and hashes by (asset, index) alone. The end-to-end case - DDC values written by
// Put, located, published and read back through the dispatcher - is A6's DdcChunkSourceTest.
#include <gtest/gtest.h>

#include <atomic>
#include <filesystem>
#include <optional>
#include <thread>
#include <unordered_map>
#include <vector>

#include "Assets/DerivedDataCache.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Containers/String.h"
#include "Hash/StableHash.h"

using namespace frt;
using namespace frt::assets;


namespace
{
hash::SContentHash HashOf (FStringView Text)
{
	return hash::HashContent(Text.AsBytes());
}

SDdcValueLocation MakeLocation (
	FStringView File,
	uint64 Offset,
	uint32 StoredSize,
	uint32 RawSize,
	EChunkCodec Codec,
	FStringView Content)
{
	SDdcValueLocation location;
	location.File = File;
	location.Offset = Offset;
	location.StoredSize = StoredSize;
	location.RawSize = RawSize;
	location.Codec = Codec;
	location.RawHash = HashOf(Content);
	return location;
}

const std::filesystem::path& TestRoot ()
{
	static const std::filesystem::path root =
		std::filesystem::temp_directory_path() / FStringView("FRT Кеш 缓存 chunk source").ToPath();
	return root;
}

constexpr SAssetId64 AssetA { 0x1111222233334444ull };
constexpr SAssetId64 AssetB { 0x5555666677778888ull };
}


// A chunk's identity is (asset, index): the kind is a hint, so a table any piece keys by SIoChunkId (a loose cook's, a
// pak's) finds a chunk whatever kind the loader assumed.
static_assert(SIoChunkId::Make(AssetA, 1u, EIoChunkKind::Bulk) == SIoChunkId::Make(AssetA, 1u, EIoChunkKind::Raw));
static_assert(SIoChunkId::Make(AssetA, 1u, EIoChunkKind::Bulk) != SIoChunkId::Make(AssetA, 2u, EIoChunkKind::Bulk));
static_assert(SIoChunkId::Make(AssetA, 0u, EIoChunkKind::Header) != SIoChunkId::Make(AssetB, 0u, EIoChunkKind::Header));

TEST(DdcChunkSourceTable, AChunkIdHashesAndComparesByAssetAndIndexAlone)
{
	const std::hash<SIoChunkId> hasher;
	EXPECT_EQ(
		hasher(SIoChunkId::Make(AssetA, 1u, EIoChunkKind::Bulk)),
		hasher(SIoChunkId::Make(AssetA, 1u, EIoChunkKind::Raw)));
	EXPECT_EQ(
		hasher(SIoChunkId::Make(AssetA, 1u, EIoChunkKind::Bulk)),
		hasher(SIoChunkId::Make(AssetA, 1u, EIoChunkKind::OptionalBulk)));
	std::unordered_map<SIoChunkId, uint32> table;
	table.emplace(SIoChunkId::Make(AssetA, 1u, EIoChunkKind::Raw), 7u);
	const auto found = table.find(SIoChunkId::Make(AssetA, 1u, EIoChunkKind::Bulk));
	ASSERT_NE(found, table.end());
	EXPECT_EQ(found->second, 7u);
	EXPECT_EQ(table.find(SIoChunkId::Make(AssetA, 0u, EIoChunkKind::Raw)), table.end());
}

TEST(DdcChunkSourceTable, PublishedValuesResolveByAssetAndChunkIndexHeaderFirst)
{
	CDdcChunkSource source(TestRoot());
	const SDdcValueLocation header =
		MakeLocation("Records/Data/ab/abcdef.rec", 120u, 300u, 300u, EChunkCodec::None, "header");
	const SDdcValueLocation data =
		MakeLocation("Values/12/34/123456.val", 36u, 5000u, 20000u, EChunkCodec::Zstd, "data");
	ASSERT_TRUE(source.Publish(AssetA, std::vector<SDdcValueLocation> { header, data }));

	EXPECT_TRUE(source.IsPublished(AssetA));
	EXPECT_FALSE(source.IsPublished(AssetB));
	EXPECT_EQ(source.GetChunkCount(AssetA), 2u);
	EXPECT_EQ(source.GetChunkCount(AssetB), 0u);

	SIoChunkLocation location;
	ASSERT_TRUE(source.Resolve(SIoChunkId::Make(AssetA, 0u, EIoChunkKind::Header), location));
	EXPECT_EQ(location.Offset, 120u);
	EXPECT_EQ(location.StoredSize, 300u);
	EXPECT_EQ(location.RawSize, 300u);
	EXPECT_EQ(location.Codec, EChunkCodec::None);
	EXPECT_EQ(location.RawHash, HashOf("header"));
	EXPECT_FALSE(location.IsMemory());
	FString path;
	ASSERT_TRUE(source.OpenFile(location.FileIndex, path));
	EXPECT_EQ(
		std::filesystem::path(path.ToPath()).lexically_normal(),
		(TestRoot() / "Records/Data/ab/abcdef.rec").lexically_normal());

	// The kind is a hint: the lookup is by (asset, index).
	ASSERT_TRUE(source.Resolve(SIoChunkId::Make(AssetA, 1u, EIoChunkKind::Bulk), location));
	EXPECT_EQ(location.Offset, 36u);
	EXPECT_EQ(location.StoredSize, 5000u);
	EXPECT_EQ(location.RawSize, 20000u);
	EXPECT_EQ(location.Codec, EChunkCodec::Zstd);
	EXPECT_EQ(location.RawHash, HashOf("data"));
	ASSERT_TRUE(source.Resolve(SIoChunkId::Make(AssetA, 1u, EIoChunkKind::Raw), location));
	EXPECT_EQ(location.Offset, 36u);

	EXPECT_FALSE(source.Resolve(SIoChunkId::Make(AssetA, 2u, EIoChunkKind::Bulk), location));
	EXPECT_FALSE(source.Resolve(SIoChunkId::Make(AssetB, 0u, EIoChunkKind::Header), location));
	EXPECT_FALSE(source.OpenFile(1000u, path));
}

TEST(DdcChunkSourceTable, AFileIsOneIndexAndAnIndexNeverChangesMeaning)
{
	CDdcChunkSource source(TestRoot());
	const FStringView record = "Records/Data/cd/cdef01.rec";
	ASSERT_TRUE(source.Publish(
		AssetA,
		std::vector<SDdcValueLocation> {
			MakeLocation(record, 50u, 10u, 10u, EChunkCodec::None, "a0"),
			MakeLocation(record, 80u, 20u, 20u, EChunkCodec::None, "a1")
		}));
	ASSERT_TRUE(source.Publish(
		AssetB, std::vector<SDdcValueLocation> { MakeLocation(record, 200u, 30u, 30u, EChunkCodec::None, "b0") }));
	EXPECT_EQ(source.GetFileCount(), 1u);

	SIoChunkLocation a0, a1, b0;
	ASSERT_TRUE(source.Resolve(SIoChunkId::Make(AssetA, 0u, EIoChunkKind::Header), a0));
	ASSERT_TRUE(source.Resolve(SIoChunkId::Make(AssetA, 1u, EIoChunkKind::Bulk), a1));
	ASSERT_TRUE(source.Resolve(SIoChunkId::Make(AssetB, 0u, EIoChunkKind::Header), b0));
	EXPECT_EQ(a0.FileIndex, a1.FileIndex);
	EXPECT_EQ(a0.FileIndex, b0.FileIndex);
	EXPECT_EQ(source.FindFileIndex(record), a0.FileIndex);
	EXPECT_FALSE(source.FindFileIndex("Records/Data/00/000000.rec").has_value());

	// A rebuild publishes the asset's new locations in another file; the old index still names the old file.
	const uint32 oldIndex = a0.FileIndex;
	ASSERT_TRUE(source.Publish(
		AssetA,
		std::vector<SDdcValueLocation> {
			MakeLocation("Records/Data/ef/ef0123.rec", 60u, 11u, 11u, EChunkCodec::None, "a0 rebuilt")
		}));
	EXPECT_EQ(source.GetChunkCount(AssetA), 1u);
	ASSERT_TRUE(source.Resolve(SIoChunkId::Make(AssetA, 0u, EIoChunkKind::Header), a0));
	EXPECT_NE(a0.FileIndex, oldIndex);
	EXPECT_EQ(a0.RawHash, HashOf("a0 rebuilt"));
	FString oldPath;
	ASSERT_TRUE(source.OpenFile(oldIndex, oldPath));
	EXPECT_TRUE(oldPath.EndsWith("cdef01.rec"));
	EXPECT_EQ(source.GetFileCount(), 2u);

	// Forget drops the chunks; the files stay known.
	source.Forget(AssetA);
	EXPECT_FALSE(source.IsPublished(AssetA));
	EXPECT_FALSE(source.Resolve(SIoChunkId::Make(AssetA, 0u, EIoChunkKind::Header), a0));
	EXPECT_TRUE(source.IsPublished(AssetB));
	EXPECT_EQ(source.GetAssetCount(), 1u);
	EXPECT_EQ(source.GetFileCount(), 2u);
	ASSERT_TRUE(source.OpenFile(oldIndex, oldPath));

	// An asset with no chunks is published (and resolves nothing).
	ASSERT_TRUE(source.Publish(AssetA, {}));
	EXPECT_TRUE(source.IsPublished(AssetA));
	EXPECT_EQ(source.GetChunkCount(AssetA), 0u);
}

TEST(DdcChunkSourceTable, ALocationThatCouldNameAFileOutsideTheStoreIsRefused)
{
	CDdcChunkSource source(TestRoot());
	ASSERT_TRUE(source.Publish(
		AssetA,
		std::vector<SDdcValueLocation> { MakeLocation("Records/Data/ab/ab.rec", 0u, 1u, 1u, EChunkCodec::None, "x") }));
	for (const FStringView bad : {
		FStringView(""), FStringView("/Records/a.rec"), FStringView("C:/Windows/a.rec"),
		FStringView("Records/../../a.rec"), FStringView("Records/./a.rec"), FStringView("Records//a.rec"),
		FStringView("Records\\a.rec"), FStringView("Records/a.rec/")
	})
	{
		EXPECT_FALSE(source.Publish(
			AssetA, std::vector<SDdcValueLocation> { MakeLocation(bad, 0u, 1u, 1u, EChunkCodec::None, "y") }))
			<< FString(bad).CStr();
	}
	// Nothing changed: the asset keeps its chunk, and no file was added.
	SIoChunkLocation location;
	ASSERT_TRUE(source.Resolve(SIoChunkId::Make(AssetA, 0u, EIoChunkKind::Header), location));
	EXPECT_EQ(location.RawHash, HashOf("x"));
	EXPECT_EQ(source.GetFileCount(), 1u);
	EXPECT_FALSE(source.Publish(SAssetId64 {}, {}));
}

TEST(DdcChunkSourceTable, OpenFileAndFindFileIndexWorkFromAnyThread)
{
	CDdcChunkSource source(TestRoot());
	constexpr uint32 fileCount = 64u;
	for (uint32 i = 0u; i < fileCount; ++i)
	{
		const FString file = FString::Format("Values/{:02x}/00/{:040x}.val", i, i);
		ASSERT_TRUE(source.Publish(
			SAssetId64 { 1000u + i },
			std::vector<SDdcValueLocation> { MakeLocation(file, 36u, 4u, 4u, EChunkCodec::None, file) }));
	}
	std::vector<std::thread> threads;
	std::atomic<uint32> failures = 0u;
	for (uint32 t = 0u; t < 8u; ++t)
	{
		threads.emplace_back([&source, &failures] ()
		{
			for (uint32 round = 0u; round < 200u; ++round)
			{
				const uint32 i = round % fileCount;
				const FString file = FString::Format("Values/{:02x}/00/{:040x}.val", i, i);
				const std::optional<uint32> index = source.FindFileIndex(file);
				FString path;
				if (!index || !source.OpenFile(*index, path) || !path.EndsWith(FString::Format("{:040x}.val", i)))
				{
					failures.fetch_add(1u);
				}
			}
		});
	}
	for (std::thread& thread : threads)
	{
		thread.join();
	}
	EXPECT_EQ(failures.load(), 0u);
}

TEST(DdcChunkSourceTable, ATransientBuildsBlocksResolveAsMemoryLocations)
{
	// The heap outlives the source: a failed expectation that returns early leaves the source holding blocks, which its
	// destructor then releases into a live heap instead of tripping ~CAssetHeap's every-block-freed assert.
	CAssetHeap heap;
	CDdcChunkSource source(TestRoot());
	EXPECT_FALSE(source.PublishTransient(AssetA, std::vector<SAssetHeapBlock>(1u))) << "an empty block is refused";
	EXPECT_FALSE(source.IsPublished(AssetA));

	SAssetHeapBlock header = heap.Allocate(64u, 16u, SAssetHeapTag { EAssetHeapClass::Test });
	SAssetHeapBlock data = heap.Allocate(4096u, 16u, SAssetHeapTag { EAssetHeapClass::Test });
	ASSERT_TRUE(header.IsValid() && data.IsValid());
	const uint32 refsBefore = header.GetRefCount();
	ASSERT_TRUE(source.PublishTransient(AssetA, std::vector<SAssetHeapBlock> { header, data }));
	EXPECT_EQ(header.GetRefCount(), refsBefore + 1u) << "the source holds one reference per block";

	SIoChunkLocation location;
	ASSERT_TRUE(source.Resolve(SIoChunkId::Make(AssetA, 1u, EIoChunkKind::Bulk), location));
	EXPECT_TRUE(location.IsMemory());
	EXPECT_EQ(location.Memory, data);
	EXPECT_EQ(location.FileIndex, InvalidIoFileIndex);
	EXPECT_EQ(location.StoredSize, 4096u);
	EXPECT_EQ(location.RawSize, 4096u);
	EXPECT_EQ(location.Codec, EChunkCodec::None);
	location = SIoChunkLocation {};

	// A later publish of real locations releases the blocks.
	ASSERT_TRUE(source.Publish(
		AssetA,
		std::vector<SDdcValueLocation> { MakeLocation("Records/Data/ab/ab.rec", 0u, 1u, 1u, EChunkCodec::None, "x") }));
	EXPECT_EQ(header.GetRefCount(), refsBefore);
}
