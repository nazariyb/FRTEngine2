// DDC values read as chunks, end to end (M6 decision 36; piece A6): values written by CDerivedDataCache::Put - inline and
// in their own .val files, zstd and stored - located with LocateValue and published into S0's CDdcChunkSource resolve
// and read back through CIoDispatcher and CBlockingIoBackend as exactly the stored bytes the DDC wrote, which decode
// (zstd where the location says so) to the original raw bytes with the location's raw hash; an asset whose values sit in
// two files is one group; and a value file deleted after the dispatcher closed it (the build service's CloseFile before
// DeleteRecord) is a reported failed group of that asset alone - a miss for the provider, never a crash.
#include <gtest/gtest.h>

#include <chrono>
#include <cstring>
#include <filesystem>
#include <optional>
#include <span>
#include <system_error>
#include <vector>

#include "Assets/DerivedDataCache.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Containers/String.h"
#include "Hash/Compression.h"
#include "Hash/StableHash.h"
#include "Jobs/WorkerPool.h"
#include "Platform/BlockingIoBackend.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"

using namespace frt;
using namespace frt::assets;


namespace
{
// Bytes that do not compress (xorshift): the DDC stores them as they are.
std::vector<uint8> RandomBytes (size_t Size, uint32 Seed)
{
	std::vector<uint8> bytes(Size);
	uint32 state = Seed * 2654435761u + 0x9E3779B9u;
	for (uint8& byte : bytes)
	{
		state ^= state << 13u;
		state ^= state >> 17u;
		state ^= state << 5u;
		byte = static_cast<uint8>(state >> 24u);
	}
	return bytes;
}

// Bytes that compress well: the DDC stores them as one zstd frame.
std::vector<uint8> RepetitiveBytes (size_t Size, uint8 Seed)
{
	std::vector<uint8> bytes(Size);
	for (size_t i = 0u; i < Size; ++i)
	{
		bytes[i] = static_cast<uint8>(Seed + (i / 64u) % 4u);
	}
	return bytes;
}

// Half random, half zeros: compresses, yet its zstd frame stays above the DDC's inline limit when large.
std::vector<uint8> HalfZeroBytes (size_t Size, uint32 Seed)
{
	std::vector<uint8> bytes = RandomBytes(Size / 2u, Seed);
	bytes.resize(Size, 0u);
	return bytes;
}

SDdcValue MakeValue (FStringView Name, std::vector<uint8> Bytes)
{
	SDdcValue value;
	value.Name = Name;
	value.Bytes = std::move(Bytes);
	return value;
}


class DdcChunkSourceTest : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
		Dir = std::filesystem::temp_directory_path()
			/ FString::Format("FRT Кеш як фрагменти 缓存 😀 {}", platform::GetCurrentProcessId()).ToPath();
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
		ASSERT_TRUE(std::filesystem::create_directories(Dir, ec)) << FString::FromUtf8Lossy(ec.message()).CStr();
		FString error;
		ASSERT_TRUE(Ddc.Open(Dir / FStringView("Сховище").ToPath(), &error)) << error.CStr();
	}

	virtual void TearDown () override
	{
		Ddc.Close();
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
	}

	// Puts Values as one record (the builder's outputs, Header first) and returns their locations, in value order.
	std::vector<SDdcValueLocation> PutAndLocate (uint32 Number, std::vector<SDdcValue> Values)
	{
		SDdcRecord record;
		record.Builder = "Test.Chunks";
		record.Version = SGuid::Parse("1e6a7c02b9f84b5aa3d1f6b0c2e94d71").value_or(SGuid());
		record.Values = std::move(Values);
		const hash::SContentHash staticKey = hash::HashContent(FString::Format("chunk source {}", Number).AsBytes());
		FString error;
		const std::optional<hash::SContentHash> key = Ddc.Put("Test", staticKey, {}, record, &error);
		EXPECT_TRUE(key.has_value()) << error.CStr();
		std::vector<SDdcValueLocation> locations;
		if (!key)
		{
			return locations;
		}
		const std::optional<SDdcRecord> stored = Ddc.GetRecord("Test", *key, EDdcRead::MetadataOnly);
		EXPECT_TRUE(stored.has_value());
		if (!stored)
		{
			return locations;
		}
		const SDdcRecordView view { "Test", *key, &*stored };
		for (const SDdcValue& value : record.Values)
		{
			const std::optional<SDdcValueLocation> location = Ddc.LocateValue(view, value.Name);
			EXPECT_TRUE(location.has_value()) << value.Name.CStr();
			if (location)
			{
				locations.push_back(*location);
			}
		}
		Keys.push_back(*key);
		return locations;
	}

	std::filesystem::path Dir;
	CDerivedDataCache Ddc;
	std::vector<hash::SContentHash> Keys;
};


// The raw bytes of a chunk result, decoded as its codec says (what the decoder will do on a worker).
std::optional<std::vector<uint8>> Decode (const SIoChunkResult& Chunk)
{
	const std::span<const uint8> stored(static_cast<const uint8*>(Chunk.Block.GetData()), Chunk.StoredSize);
	if (Chunk.Codec == EChunkCodec::Zstd)
	{
		return compression::DecompressZstd(stored, Chunk.RawSize);
	}
	return std::vector<uint8>(stored.begin(), stored.end());
}
}


TEST_F(DdcChunkSourceTest, ValuesPutLocatedAndPublishedReadBackThroughTheDispatcherAsTheirBytes)
{
	// One asset per value placement, and one whose values span the record file and two .val files.
	const std::vector<uint8> inlineStored = RandomBytes(3000u, 1u);
	const std::vector<uint8> inlineZstd = RepetitiveBytes(40000u, 2u);
	const std::vector<uint8> externalStored = RandomBytes(300u * 1024u, 3u);
	const std::vector<uint8> externalZstd = HalfZeroBytes(900u * 1024u, 4u);
	const SAssetId64 inlineAsset { 0x1A6000000000001ull };
	const SAssetId64 externalAsset { 0x1A6000000000002ull };
	const SAssetId64 mixedAsset { 0x1A6000000000003ull };

	CDdcChunkSource source(Ddc.GetRoot());
	const std::vector<SDdcValueLocation> inlineLocations =
		PutAndLocate(1u, { MakeValue("Header", inlineStored), MakeValue("Data", inlineZstd) });
	const std::vector<SDdcValueLocation> externalLocations =
		PutAndLocate(2u, { MakeValue("Header", externalStored), MakeValue("Data", externalZstd) });
	const std::vector<SDdcValueLocation> mixedLocations = PutAndLocate(
		3u,
		{
			MakeValue("Header", RandomBytes(100u, 5u)), MakeValue("Mip0", RandomBytes(200u * 1024u, 6u)),
			MakeValue("Mip1", HalfZeroBytes(500u * 1024u, 7u))
		});
	ASSERT_EQ(inlineLocations.size(), 2u);
	ASSERT_EQ(externalLocations.size(), 2u);
	ASSERT_EQ(mixedLocations.size(), 3u);
	// The placements this test means to cover.
	EXPECT_EQ(inlineLocations[0].File, inlineLocations[1].File);
	EXPECT_EQ(inlineLocations[0].Codec, EChunkCodec::None);
	EXPECT_EQ(inlineLocations[1].Codec, EChunkCodec::Zstd);
	EXPECT_NE(externalLocations[0].File, externalLocations[1].File);
	EXPECT_EQ(externalLocations[0].Codec, EChunkCodec::None);
	EXPECT_EQ(externalLocations[1].Codec, EChunkCodec::Zstd);
	EXPECT_EQ(externalLocations[0].Offset, 36u);
	ASSERT_TRUE(source.Publish(inlineAsset, inlineLocations));
	ASSERT_TRUE(source.Publish(externalAsset, externalLocations));
	ASSERT_TRUE(source.Publish(mixedAsset, mixedLocations));

	const std::vector<std::vector<uint8>> expected[3] = {
		{ inlineStored, inlineZstd },
		{ externalStored, externalZstd },
		{ RandomBytes(100u, 5u), RandomBytes(200u * 1024u, 6u), HalfZeroBytes(500u * 1024u, 7u) },
	};
	const SAssetId64 assets[3] = { inlineAsset, externalAsset, mixedAsset };
	const std::vector<SDdcValueLocation>* locations[3] = { &inlineLocations, &externalLocations, &mixedLocations };

	CAssetHeap heap;
	platform::CBlockingIoBackend backend;
	jobs::SWorkerPoolDesc poolDesc;
	poolDesc.ThreadCount = 2u;
	jobs::CWorkerPool pool(poolDesc);
	std::vector<SIoGroupResult> results;
	{
		CIoDispatcher dispatcher(backend, source, pool, &heap);
		const auto pumpUntilIdle = [&] ()
		{
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
			for (;;)
			{
				pool.PumpCompletions();
				dispatcher.DrainCompletions([&] (SIoGroupResult& Result) { results.push_back(std::move(Result)); });
				if (dispatcher.IsIdle())
				{
					return true;
				}
				if (std::chrono::steady_clock::now() > deadline)
				{
					return false;
				}
				pool.WaitForCompletions(0.002);
			}
		};

		CIoBatch batch = dispatcher.NewBatch(ELoadPriority::Normal);
		for (uint32 a = 0u; a < 3u; ++a)
		{
			EXPECT_EQ(dispatcher.GetChunkCount(assets[a]), expected[a].size());
			for (uint32 i = 0u; i < expected[a].size(); ++i)
			{
				const SIoChunkId id = SIoChunkId::Make(
					assets[a], static_cast<uint16>(i), i == 0u ? EIoChunkKind::Header : EIoChunkKind::Bulk);
				EXPECT_EQ(dispatcher.GetChunkSize(id), (*locations[a])[i].StoredSize);
				batch.Add(id, {}, HAsset { a + 1u, 1u }, 1u);
			}
		}
		ASSERT_EQ(batch.Issue(), 3u);
		ASSERT_TRUE(pumpUntilIdle());
		ASSERT_EQ(results.size(), 3u);

		for (const SIoGroupResult& result : results)
		{
			const uint32 a = result.Slot.Index - 1u;
			SCOPED_TRACE(FString::Format("asset {}", a).CStr());
			ASSERT_FALSE(result.bFailed) << result.Error.CStr();
			ASSERT_EQ(result.Chunks.size(), expected[a].size());
			for (uint32 i = 0u; i < result.Chunks.size(); ++i)
			{
				const SIoChunkResult& chunk = result.Chunks[i];
				const SDdcValueLocation& location = (*locations[a])[i];
				EXPECT_EQ(chunk.Chunk.Index, i);
				EXPECT_FALSE(chunk.bFromMemory);
				EXPECT_EQ(chunk.Codec, location.Codec);
				EXPECT_EQ(chunk.StoredSize, location.StoredSize);
				EXPECT_EQ(chunk.RawSize, expected[a][i].size());
				EXPECT_EQ(chunk.RawHash, hash::HashContent(expected[a][i]));

				// The stored bytes, exactly as the DDC wrote them at that place on disk.
				const std::optional<std::vector<uint8>> file =
					platform::ReadFileBytes(Ddc.GetRoot() / location.File.ToPath());
				ASSERT_TRUE(file.has_value());
				ASSERT_LE(location.Offset + location.StoredSize, file->size());
				EXPECT_EQ(0, std::memcmp(chunk.Block.GetData(), file->data() + location.Offset, chunk.StoredSize))
					<< "chunk " << i;
				// And decoded, the raw bytes.
				const std::optional<std::vector<uint8>> raw = Decode(chunk);
				ASSERT_TRUE(raw.has_value()) << "chunk " << i;
				EXPECT_EQ(*raw, expected[a][i]) << "chunk " << i;
			}
		}
		const SIoDispatcherStats stats = dispatcher.GetStats();
		EXPECT_EQ(stats.GroupsIssued, 3u);
		EXPECT_EQ(stats.GroupsFailed, 0u);
		// The record file of each asset with an inline value, and each external value's .val file: each opened once.
		EXPECT_EQ(stats.FilesOpened, 1u + 2u + 3u);
		EXPECT_EQ(backend.GetStats().FilesOpen, stats.FilesOpen);
		results.clear();

		// The miss path (decision 36): the dispatcher closes the external zstd value's file, the file goes; the next load
		// of that asset is a failed group naming the file, while the other assets still load.
		const std::optional<uint32> fileIndex = source.FindFileIndex(externalLocations[1].File);
		ASSERT_TRUE(fileIndex.has_value());
		dispatcher.CloseFile(*fileIndex);
		std::error_code ec;
		ASSERT_TRUE(std::filesystem::remove(Ddc.GetRoot() / externalLocations[1].File.ToPath(), ec))
			<< FString::FromUtf8Lossy(ec.message()).CStr();
		CIoBatch again = dispatcher.NewBatch(ELoadPriority::High);
		for (uint32 a = 0u; a < 2u; ++a)
		{
			for (uint32 i = 0u; i < expected[a].size(); ++i)
			{
				again.Add(
					SIoChunkId::Make(assets[a], static_cast<uint16>(i), EIoChunkKind::Bulk), {}, HAsset { a + 1u, 1u },
					2u);
			}
		}
		ASSERT_EQ(again.Issue(), 2u);
		ASSERT_TRUE(pumpUntilIdle());
		ASSERT_EQ(results.size(), 2u);
		for (const SIoGroupResult& result : results)
		{
			if (result.Slot.Index == 2u)
			{
				EXPECT_TRUE(result.bFailed);
				EXPECT_FALSE(result.bCancelled);
				EXPECT_TRUE(result.Error.Contains("cannot open")) << result.Error.CStr();
			}
			else
			{
				EXPECT_FALSE(result.bFailed) << result.Error.CStr();
			}
		}
		results.clear();
	}
	EXPECT_EQ(backend.GetStats().FilesOpen, 0u);   // the dispatcher closed every file it opened
	EXPECT_EQ(heap.GetTotal().Blocks, 0u);
}
