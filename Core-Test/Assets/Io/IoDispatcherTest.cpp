// CIoDispatcher (Assets/Io/IoTypes.h, M6 decisions 14, 16, 36; piece A6), over CFakeIoBackend in ManualStep mode and
// S0's CDdcChunkSource: what a group's result holds never depends on the order its batch's groups complete in (1000
// seeds, a fifth in Debug, whose fake completion orders differ); cancelling one slot's load fails that slot's group alone,
// before or after it reached the backend; a result whose tags no longer match its slot is still handed back, intact, for
// the owner to discard, and its blocks die with it; the open-file LRU never closes a file a read is still in flight on,
// and CloseFile closes a file only once its reads have reported; a group takes its open-file places all at once, so
// groups that share files never hold every place while each waits for another, and a group that reads more files than
// the LRU holds fails at Issue instead of waiting forever; an open task whose completion the pool destroys unrun
// closes its file, and the open is made again for the group that waits; a memory location completes at once, without the
// backend and without a copy; a chunk longer than the backend's largest read goes as consecutive reads of at most that
// size within its group, a failed piece failing the group alone; DrainForBarrier returns only after every issued group reported (in a child process, since
// a broken drain would hang); the backend's sink makes both its wakes before the owner can see its report, so an owner
// may destroy the dispatcher as soon as it has (in a child process with pinned threads). No destination is ever written
// after its group reported or after it was freed: the fake's ViolationCount() is 0 in every case. Seeds are fixed and
// printed.
#include <gtest/gtest.h>

#include "TestCommon.h"
#include "TestProcess.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <set>
#include <span>
#include <thread>
#include <vector>

#include "Assets/BenchmarkBudget.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Runtime/FakeIoBackend.h"
#include "Containers/String.h"
#include "Hash/StableHash.h"
#include "Jobs/WorkerPool.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"

#include <Windows.h>

using namespace frt;
using namespace frt::assets;
using test::CFakeIoBackend;


namespace
{
// Chunk Index of Asset: bytes that differ per asset, chunk and offset, so a read of the wrong range or file shows.
std::vector<uint8> ChunkBytes (SAssetId64 Asset, uint32 Index, size_t Size)
{
	std::vector<uint8> bytes(Size);
	uint64 state = Asset.Value * 0x9E3779B97F4A7C15ull + Index * 0xBF58476D1CE4E5B9ull + 1u;
	for (uint8& byte : bytes)
	{
		state ^= state << 13u;
		state ^= state >> 7u;
		state ^= state << 17u;
		byte = static_cast<uint8>(state >> 32u);
	}
	return bytes;
}

std::filesystem::path SourceRoot ()
{
	return std::filesystem::temp_directory_path()
		/ FString::Format("FRT Диспетчер 调度 😀 {}", platform::GetCurrentProcessId()).ToPath();
}

jobs::SWorkerPoolDesc MakePoolDesc ()
{
	jobs::SWorkerPoolDesc desc;
	desc.ThreadCount = 2u;
	desc.Name = "FRT IoTest";
	return desc;
}


/**
 * The test world: chunk files the fake serves from memory, by the absolute paths CDdcChunkSource gives their
 * DDC-relative names, and the assets published into the source as ranges of them. A chunk added with no file is a
 * transient build's block; one with a file the world never serves is a file that does not open.
 */
class CIoWorld
{
public:
	struct SChunk
	{
		FString File;   // DDC-relative; empty for a memory chunk
		uint64 Offset = 0u;
		std::vector<uint8> Bytes;
		EChunkCodec Codec = EChunkCodec::None;
		SAssetHeapBlock Memory;   // a memory chunk's block
	};


	CIoWorld (CDdcChunkSource& InSource, CAssetHeap& InHeap)
		: Source(InSource)
		, Heap(InHeap)
	{}

	// Appends a chunk of Size bytes to File (at a 16-byte-aligned offset, after what is there).
	void AddFileChunk (SAssetId64 Asset, FStringView File, size_t Size, EChunkCodec Codec = EChunkCodec::None)
	{
		std::vector<uint8>& file = Files[FString(File)];
		const uint32 index = static_cast<uint32>(Chunks[Asset.Value].size());
		SChunk chunk;
		chunk.File = File;
		chunk.Offset = (file.size() + 15u) & ~uint64(15u);
		chunk.Bytes = ChunkBytes(Asset, index, Size);
		chunk.Codec = Codec;
		file.resize(static_cast<size_t>(chunk.Offset), 0xA5u);
		file.insert(file.end(), chunk.Bytes.begin(), chunk.Bytes.end());
		Chunks[Asset.Value].push_back(std::move(chunk));
	}

	void AddMemoryChunk (SAssetId64 Asset, size_t Size)
	{
		const uint32 index = static_cast<uint32>(Chunks[Asset.Value].size());
		SChunk chunk;
		chunk.Bytes = ChunkBytes(Asset, index, Size);
		chunk.Memory = Heap.Allocate(Size, 16u, SAssetHeapTag { EAssetHeapClass::Test, 0u, 0u });
		std::memcpy(chunk.Memory.GetData(), chunk.Bytes.data(), Size);
		Chunks[Asset.Value].push_back(std::move(chunk));
	}

	// Publishes every asset into the source (file chunks as locations, memory chunks as a transient build's blocks).
	void Publish ()
	{
		for (const auto& [asset, chunks] : Chunks)
		{
			if (!chunks.empty() && chunks[0].File.IsEmpty())
			{
				std::vector<SAssetHeapBlock> blocks;
				for (const SChunk& chunk : chunks)
				{
					blocks.push_back(chunk.Memory);
				}
				ASSERT_TRUE(Source.PublishTransient(SAssetId64 { asset }, blocks));
				continue;
			}
			std::vector<SDdcValueLocation> locations;
			for (const SChunk& chunk : chunks)
			{
				SDdcValueLocation& location = locations.emplace_back();
				location.File = chunk.File;
				location.Offset = chunk.Offset;
				location.StoredSize = static_cast<uint32>(chunk.Bytes.size());
				location.RawSize = chunk.Codec == EChunkCodec::Zstd ? location.StoredSize * 3u : location.StoredSize;
				location.Codec = chunk.Codec;
				location.RawHash = hash::HashContent(chunk.Bytes);
			}
			ASSERT_TRUE(Source.Publish(SAssetId64 { asset }, locations));
		}
	}

	// The absolute path the dispatcher's open task asks the backend for.
	[[nodiscard]] FString PathOf (FStringView File) const
	{
		const std::optional<uint32> index = Source.FindFileIndex(File);
		FString path;
		if (!index || !Source.OpenFile(*index, path))
		{
			ADD_FAILURE() << "not published: " << FString(File).CStr();
		}
		return path;
	}

	[[nodiscard]] uint32 IndexOf (FStringView File) const
	{
		return Source.FindFileIndex(File).value_or(InvalidIoFileIndex);
	}

	// Serves every file except those named in Missing.
	void Serve (CFakeIoBackend& Fake, std::initializer_list<FStringView> Missing = {}) const
	{
		for (const auto& [file, bytes] : Files)
		{
			if (std::find(Missing.begin(), Missing.end(), FStringView(file)) == Missing.end())
			{
				Fake.AddFile(PathOf(file), bytes);
			}
		}
	}

	// Adds every chunk of Asset to Batch, in order.
	void AddAsset (CIoBatch& Batch, SAssetId64 Asset, HAsset Slot, uint32 LoadEpoch, uint32 ExtraChunks = 0u) const
	{
		const auto it = Chunks.find(Asset.Value);
		const uint32 count = (it != Chunks.end() ? static_cast<uint32>(it->second.size()) : 0u) + ExtraChunks;
		for (uint32 i = 0u; i < count; ++i)
		{
			Batch.Add(
				SIoChunkId::Make(Asset, static_cast<uint16>(i), i == 0u ? EIoChunkKind::Header : EIoChunkKind::Bulk),
				{}, Slot, LoadEpoch);
		}
	}

	// What a successful result of Asset holds, one line per chunk: index, size, codec, raw hash, memory or not, bytes' hash.
	[[nodiscard]] FString Expected (SAssetId64 Asset) const
	{
		FString text = "ok";
		const std::vector<SChunk>& chunks = Chunks.at(Asset.Value);
		for (uint32 i = 0u; i < chunks.size(); ++i)
		{
			const SChunk& chunk = chunks[i];
			// A memory location carries no raw hash: its bytes never left memory (SIoChunkLocation).
			const hash::SContentHash rawHash =
				chunk.File.IsEmpty() ? hash::SContentHash {} : hash::HashContent(chunk.Bytes);
			text += FString::Format(
				"|{}:{}:{}:{}:{}:{}", i, chunk.Bytes.size(), static_cast<uint32>(chunk.Codec), rawHash.ToString(),
				chunk.File.IsEmpty() ? 1 : 0, hash::HashContent(chunk.Bytes).ToString());
		}
		return text;
	}

	[[nodiscard]] const std::vector<SChunk>& GetChunks (SAssetId64 Asset) const { return Chunks.at(Asset.Value); }

private:
	CDdcChunkSource& Source;
	CAssetHeap& Heap;
	std::map<FString, std::vector<uint8>> Files;
	std::map<uint64, std::vector<SChunk>> Chunks;
};


// A result in the form CIoWorld::Expected writes, or "failed[,cancelled]: <error>" for a failed one.
FString Describe (const SIoGroupResult& Result)
{
	if (Result.bFailed)
	{
		return FString::Format("failed{}: {}", Result.bCancelled ? ",cancelled" : "", Result.Error);
	}
	FString text = "ok";
	for (uint32 i = 0u; i < Result.Chunks.size(); ++i)
	{
		const SIoChunkResult& chunk = Result.Chunks[i];
		const std::span<const uint8> bytes(static_cast<const uint8*>(chunk.Block.GetData()), chunk.StoredSize);
		if (chunk.Chunk.Index != i || chunk.Block.GetSize() < chunk.StoredSize)
		{
			return FString::Format("chunk {} out of order or short", i);
		}
		text += FString::Format(
			"|{}:{}:{}:{}:{}:{}", chunk.Chunk.Index, chunk.StoredSize, static_cast<uint32>(chunk.Codec),
			chunk.RawHash.ToString(), chunk.bFromMemory ? 1 : 0, hash::HashContent(bytes).ToString());
	}
	return text;
}


// Declared right after a dispatcher: when a test returns early with groups still held by the ManualStep fake, the fake
// reports them before the dispatcher's destructor drains, so a failing test fails instead of hanging in that drain.
class CReportPendingOnExit
{
public:
	explicit CReportPendingOnExit (CFakeIoBackend& InFake) noexcept
		: Fake(InFake)
	{}

	~CReportPendingOnExit () { Fake.CompleteAll(); }

	CReportPendingOnExit (const CReportPendingOnExit&) = delete;
	CReportPendingOnExit& operator= (const CReportPendingOnExit&) = delete;

private:
	CFakeIoBackend& Fake;
};


HAsset SlotOf (uint32 Index, uint32 Generation = 1u)
{
	return HAsset { Index, Generation };
}

SAssetId64 AssetOf (uint32 Number)
{
	return SAssetId64 { 0xA600000000000000ull + Number * 0x10001ull };
}


class IoDispatcherTest : public ::testing::Test
{
protected:
	IoDispatcherTest ()
	{
		CAssetHeap::EnableLiveTracking();   // before any destination exists, so the fake checks every one
	}

	virtual void TearDown () override { Results.clear(); }

	// Pumps the pool and drains the dispatcher into Results until Done(); false after TimeoutSeconds.
	template <typename F>
	bool Pump (CIoDispatcher& Dispatcher, F&& Done, double TimeoutSeconds = 10.0)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(TimeoutSeconds);
		for (;;)
		{
			Pool.PumpCompletions();
			Dispatcher.DrainCompletions([this] (SIoGroupResult& Result) { Results.push_back(std::move(Result)); });
			if (Done())
			{
				return true;
			}
			if (std::chrono::steady_clock::now() > deadline)
			{
				return false;
			}
			Pool.WaitForCompletions(0.002);
		}
	}

	// Completes whatever the fake holds and pumps, until the dispatcher is idle and the fake holds nothing.
	bool Settle (CIoDispatcher& Dispatcher, CFakeIoBackend& Fake, double TimeoutSeconds = 10.0)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(TimeoutSeconds);
		for (;;)
		{
			Fake.CompleteAll();
			Pool.PumpCompletions();
			Dispatcher.DrainCompletions([this] (SIoGroupResult& Result) { Results.push_back(std::move(Result)); });
			if (Dispatcher.IsIdle() && Fake.GetPendingGroupCount() == 0u)
			{
				return true;
			}
			if (std::chrono::steady_clock::now() > deadline)
			{
				return false;
			}
			Pool.WaitForCompletions(0.002);
		}
	}

	// The result of Slot's load LoadEpoch, or null.
	[[nodiscard]] const SIoGroupResult* FindResult (HAsset Slot, uint32 LoadEpoch = 1u) const
	{
		for (const SIoGroupResult& result : Results)
		{
			if (result.Slot == Slot && result.LoadEpoch == LoadEpoch)
			{
				return &result;
			}
		}
		return nullptr;
	}

	// Opens every file of Assets' first chunks through one batch, completes it and forgets the results: the files stay in
	// the LRU, so a later batch of them reaches the backend as one batch at Issue.
	void WarmUp (
		CIoDispatcher& Dispatcher,
		CFakeIoBackend& Fake,
		const CIoWorld& Files,
		std::initializer_list<SAssetId64> Assets)
	{
		CIoBatch batch = Dispatcher.NewBatch(ELoadPriority::Normal);
		uint32 slot = 1000u;
		for (const SAssetId64 asset : Assets)
		{
			Files.AddAsset(batch, asset, SlotOf(slot++), 99u);
		}
		const uint32 groups = batch.Issue();
		const size_t before = Results.size();
		ASSERT_TRUE(Pump(Dispatcher, [&] { return Fake.GetPendingGroupCount() == groups; }));
		Fake.CompleteAll();
		ASSERT_TRUE(Pump(Dispatcher, [&] { return Results.size() == before + groups; }));
		Results.resize(before);
	}

	// Declared first, destroyed last: every block of the source, the results and the dispatchers goes back into it.
	CAssetHeap Heap;
	CDdcChunkSource Source { SourceRoot() };
	jobs::CWorkerPool Pool { MakePoolDesc() };
	CIoWorld World { Source, Heap };
	std::vector<SIoGroupResult> Results;
};
}


// Iterations: FixtureSize(1000) seeds (200 in Debug), seed i for iteration i; each a fresh fake and dispatcher over the
// same published world, one batch of 12 groups: file groups sharing files, a group across three files, a memory group, an
// empty chunk, an injected read failure, a file that does not open, a chunk that does not resolve and a slot cancelled
// while its reads are in flight. The groups complete one at a time in the seed's order, the dispatcher drained after
// each; every slot's result must equal what the world says, whatever the order.
TEST_F(IoDispatcherTest, AResultNeverDependsOnTheOrderTheGroupsOfItsBatchComplete)
{
	const SAssetId64 a1 = AssetOf(1u), a2 = AssetOf(2u), a3 = AssetOf(3u), a4 = AssetOf(4u), a5 = AssetOf(5u),
		a6 = AssetOf(6u);
	const SAssetId64 faulty = AssetOf(7u), missing = AssetOf(8u), memory = AssetOf(9u), unresolved = AssetOf(10u);
	const SAssetId64 empty = AssetOf(11u), cancelled = AssetOf(12u);
	World.AddFileChunk(a1, "Records/T/00/a.rec", 300u);
	World.AddFileChunk(a1, "Values/00/00/big1.val", 5000u, EChunkCodec::Zstd);
	World.AddFileChunk(a1, "Values/00/01/big2.val", 7000u);
	World.AddFileChunk(a2, "Records/T/00/a.rec", 120u);
	World.AddFileChunk(a3, "Records/T/01/b.rec", 64u);
	World.AddFileChunk(a3, "Values/00/00/big1.val", 9000u);
	World.AddFileChunk(a4, "Records/T/01/b.rec", 1u);
	World.AddFileChunk(a5, "Records/T/02/c.rec", 4096u);
	World.AddFileChunk(a5, "Values/00/01/big2.val", 333u);
	World.AddFileChunk(a6, "Records/T/02/c.rec", 77u);
	World.AddFileChunk(faulty, "Records/T/03/Faulty.rec", 50u);
	World.AddFileChunk(missing, "Records/T/04/Missing.rec", 50u);
	World.AddMemoryChunk(memory, 200u);
	World.AddMemoryChunk(memory, 9000u);
	World.AddFileChunk(unresolved, "Records/T/00/a.rec", 40u);
	World.AddFileChunk(empty, "Records/T/01/b.rec", 30u);
	World.AddFileChunk(empty, "Records/T/01/b.rec", 0u);
	World.AddFileChunk(cancelled, "Records/T/02/c.rec", 500u);
	ASSERT_NO_FATAL_FAILURE(World.Publish());

	const std::vector<SAssetId64> assets = {
		a1, a2, a3, a4, a5, a6, faulty, missing, memory, unresolved, empty, cancelled
	};
	std::map<uint32, FString> expected;
	for (uint32 i = 0u; i < assets.size(); ++i)
	{
		const SAssetId64 asset = assets[i];
		if (asset == faulty || asset == missing || asset == unresolved || asset == cancelled)
		{
			continue;
		}
		expected[i] = World.Expected(asset);
	}
	const uint64 heapBlocksBefore = Heap.GetTotal().Blocks;   // the memory asset's two blocks

	const uint32 seeds = bench::FixtureSize(1000u);
	std::set<std::vector<uint64>> orders;
	for (uint32 seed = 0u; seed < seeds; ++seed)
	{
		SCOPED_TRACE(FString::Format("seed {}", seed).CStr());
		CFakeIoBackend::SDesc desc;
		desc.Seed = seed;
		desc.Mode = CFakeIoBackend::EMode::ManualStep;
		CFakeIoBackend fake(desc);
		World.Serve(fake, { "Records/T/04/Missing.rec" });
		fake.SetFaultHook([] (const CFakeIoBackend::SReadInfo& Read)
		{
			return CFakeIoBackend::SReadFault { 0.0, Read.Path.EndsWith("Faulty.rec") };
		});
		CIoDispatcher dispatcher(fake, Source, Pool, &Heap);
		const CReportPendingOnExit reportPendingOnExit(fake);
		ASSERT_NO_FATAL_FAILURE(WarmUp(dispatcher, fake, World, { a1, a3, a5, faulty }));
		const size_t ordersBefore = fake.CompletionOrders().size();

		CIoBatch batch = dispatcher.NewBatch(ELoadPriority::Normal);
		for (uint32 i = 0u; i < assets.size(); ++i)
		{
			World.AddAsset(batch, assets[i], SlotOf(i), 1u, assets[i] == unresolved ? 1u : 0u);
		}
		ASSERT_EQ(batch.Issue(), assets.size());
		dispatcher.CancelSlot(SlotOf(11u), 1u);
		// Every file group but the missing file's is in one backend batch now; the memory and the unresolved groups
		// finished at Issue; the missing file's open fails on a worker.
		constexpr uint32 BackendGroups = 9u;   // a1-a6, faulty, empty, cancelled
		EXPECT_EQ(fake.GetPendingGroupCount(), BackendGroups);
		ASSERT_TRUE(Pump(dispatcher, [&] { return FindResult(SlotOf(7u)) != nullptr; }));   // the missing file
		while (fake.CompleteNext())
		{
			dispatcher.DrainCompletions([this] (SIoGroupResult& Result) { Results.push_back(std::move(Result)); });
		}
		ASSERT_TRUE(Pump(dispatcher, [&] { return dispatcher.IsIdle(); }));
		ASSERT_EQ(Results.size(), assets.size());

		for (uint32 i = 0u; i < assets.size(); ++i)
		{
			const SIoGroupResult* result = FindResult(SlotOf(i));
			ASSERT_NE(result, nullptr) << "slot " << i;
			const FString actual = Describe(*result);
			if (const auto it = expected.find(i); it != expected.end())
			{
				EXPECT_EQ(actual, it->second) << "slot " << i;
			}
			else if (assets[i] == faulty)
			{
				EXPECT_TRUE(actual.StartsWith("failed: reading chunk 0") && actual.Contains("Faulty.rec"))
					<< actual.CStr();
			}
			else if (assets[i] == missing)
			{
				EXPECT_TRUE(actual.StartsWith("failed: cannot open") && actual.Contains("Missing.rec"))
					<< actual.CStr();
			}
			else if (assets[i] == unresolved)
			{
				EXPECT_TRUE(actual.StartsWith("failed: chunk 1 of asset") && actual.Contains("does not resolve"))
					<< actual.CStr();
			}
			else
			{
				EXPECT_TRUE(actual.StartsWith("failed,cancelled")) << actual.CStr();
			}
		}
		// The memory group's blocks are the source's own (no copy), the rest the dispatcher allocated.
		const SIoGroupResult* memoryResult = FindResult(SlotOf(8u));
		ASSERT_NE(memoryResult, nullptr);
		ASSERT_EQ(memoryResult->Chunks.size(), 2u);
		EXPECT_TRUE(memoryResult->Chunks[0].Block == World.GetChunks(memory)[0].Memory);
		EXPECT_TRUE(memoryResult->Chunks[1].Block == World.GetChunks(memory)[1].Memory);

		const std::vector<uint64> all = fake.CompletionOrders();
		orders.insert(std::vector<uint64>(all.begin() + static_cast<ptrdiff_t>(ordersBefore), all.end()));
		EXPECT_EQ(fake.ViolationCount(), 0u);
		Results.clear();
		EXPECT_EQ(Heap.GetTotal().Blocks, heapBlocksBefore);   // every destination went with its result
	}
	// The seeds really reordered the completions: nearly every seed its own order of the nine backend groups.
	EXPECT_GT(orders.size(), seeds / 2u) << orders.size() << " distinct orders in " << seeds << " seeds";
}

TEST_F(IoDispatcherTest, CancellingOneSlotFailsThatSlotsGroupAloneBeforeOrAfterItReachedTheBackend)
{
	const SAssetId64 a = AssetOf(21u), b = AssetOf(22u), c = AssetOf(23u), late = AssetOf(24u);
	World.AddFileChunk(a, "Records/T/10/x.rec", 100u);
	World.AddFileChunk(a, "Values/10/00/y.val", 3000u);
	World.AddFileChunk(b, "Records/T/10/x.rec", 200u);
	World.AddFileChunk(b, "Values/10/00/y.val", 4000u);
	World.AddFileChunk(c, "Records/T/10/x.rec", 300u);
	World.AddFileChunk(late, "Records/T/11/z.rec", 10u);   // a file not open yet: its group waits for an open task
	ASSERT_NO_FATAL_FAILURE(World.Publish());

	for (const bool bAtOnce : { false, true })
	{
		SCOPED_TRACE(
			bAtOnce ? "the backend reports a cancelled group at once" : "the backend reports in its own order");
		CFakeIoBackend::SDesc desc;
		desc.Seed = 0x0CA9CE1ull;
		desc.Mode = CFakeIoBackend::EMode::ManualStep;
		desc.bReportCancelledAtOnce = bAtOnce;
		CFakeIoBackend fake(desc);
		World.Serve(fake);
		CIoDispatcher dispatcher(fake, Source, Pool, &Heap);
		const CReportPendingOnExit reportPendingOnExit(fake);
		ASSERT_NO_FATAL_FAILURE(WarmUp(dispatcher, fake, World, { a }));

		CIoBatch batch = dispatcher.NewBatch(ELoadPriority::High);
		World.AddAsset(batch, a, SlotOf(1u), 5u);
		World.AddAsset(batch, b, SlotOf(2u), 5u);
		World.AddAsset(batch, c, SlotOf(3u), 5u);
		World.AddAsset(batch, late, SlotOf(4u), 5u);
		ASSERT_EQ(batch.Issue(), 4u);
		ASSERT_EQ(fake.GetPendingGroupCount(), 3u);   // a, b and c in one backend batch; late waits for its file

		dispatcher.CancelSlot(SlotOf(2u), 4u);   // another load of slot 2: reaches nothing
		dispatcher.CancelSlot(SlotOf(2u), 5u);   // in the backend
		dispatcher.CancelSlot(SlotOf(4u), 5u);   // still waiting for its open: finished at once, never issued
		ASSERT_TRUE(Pump(dispatcher, [&] { return FindResult(SlotOf(4u), 5u) != nullptr; }));
		EXPECT_EQ(fake.GetPendingGroupCount(), bAtOnce ? 2u : 3u);
		fake.CompleteAll();
		ASSERT_TRUE(Pump(dispatcher, [&] { return dispatcher.IsIdle(); }));
		ASSERT_EQ(Results.size(), 4u);

		EXPECT_EQ(Describe(*FindResult(SlotOf(1u), 5u)), World.Expected(a));
		EXPECT_EQ(Describe(*FindResult(SlotOf(3u), 5u)), World.Expected(c));
		const SIoGroupResult* cancelledB = FindResult(SlotOf(2u), 5u);
		ASSERT_NE(cancelledB, nullptr);
		EXPECT_TRUE(cancelledB->bFailed && cancelledB->bCancelled) << cancelledB->Error.CStr();
		const SIoGroupResult* cancelledLate = FindResult(SlotOf(4u), 5u);
		ASSERT_NE(cancelledLate, nullptr);
		EXPECT_TRUE(cancelledLate->bFailed && cancelledLate->bCancelled) << cancelledLate->Error.CStr();
		EXPECT_EQ(fake.GetIssuedGroupCount(), 1u + 3u);   // the warm-up's group and a, b, c: late never reached it
		EXPECT_EQ(dispatcher.GetStats().StaleResults, 2u);
		EXPECT_EQ(fake.ViolationCount(), 0u);
		Results.clear();
	}
}

// The owner (G6) keeps each slot's current LoadEpoch; a result whose epoch it has moved past is handed back like any
// other - tags as they were added, cancelled or not - and the owner drops it, which frees its blocks.
TEST_F(IoDispatcherTest, AResultWhoseTagsNoLongerMatchIsHandedBackForTheOwnerToDiscard)
{
	const SAssetId64 asset = AssetOf(31u);
	World.AddFileChunk(asset, "Records/T/20/s.rec", 256u);
	World.AddFileChunk(asset, "Values/20/00/s.val", 70000u);
	ASSERT_NO_FATAL_FAILURE(World.Publish());

	CFakeIoBackend::SDesc desc;
	desc.Seed = 31u;
	desc.Mode = CFakeIoBackend::EMode::ManualStep;
	CFakeIoBackend fake(desc);
	World.Serve(fake);
	CIoDispatcher dispatcher(fake, Source, Pool, &Heap);
	const CReportPendingOnExit reportPendingOnExit(fake);
	ASSERT_NO_FATAL_FAILURE(WarmUp(dispatcher, fake, World, { asset }));
	const HAsset slot = SlotOf(7u, 3u);
	std::map<uint32, uint32> currentEpoch;   // the owner's slot table: slot index -> LoadEpoch

	// Load 1 is cancelled by the owner, load 2 overtaken by load 3 without a cancel; all three are in the backend.
	for (const uint32 epoch : { 1u, 2u, 3u })
	{
		currentEpoch[slot.Index] = epoch;
		CIoBatch batch = dispatcher.NewBatch(ELoadPriority::Normal);
		World.AddAsset(batch, asset, slot, epoch);
		ASSERT_EQ(batch.Issue(), 1u);
		if (epoch == 1u)
		{
			dispatcher.CancelSlot(slot, 1u);
		}
	}
	ASSERT_EQ(fake.GetPendingGroupCount(), 3u);
	EXPECT_EQ(Heap.GetClassCounters(EAssetHeapClass::Io).Blocks, 6u);   // two destinations per load, held in flight
	ASSERT_TRUE(Settle(dispatcher, fake));

	std::vector<uint32> kept;
	std::vector<uint32> discarded;
	for (const SIoGroupResult& result : Results)
	{
		EXPECT_EQ(result.Slot, slot);
		EXPECT_EQ(result.bCancelled, result.LoadEpoch == 1u) << result.LoadEpoch;
		(result.LoadEpoch == currentEpoch[result.Slot.Index] ? kept : discarded).push_back(result.LoadEpoch);
	}
	std::sort(discarded.begin(), discarded.end());
	EXPECT_EQ(kept, std::vector<uint32> { 3u });
	EXPECT_EQ(discarded, (std::vector<uint32> { 1u, 2u }));              // every load handed back, tags intact
	EXPECT_EQ(Describe(*FindResult(slot, 2u)), World.Expected(asset));   // overtaken, yet read: the owner decides
	EXPECT_EQ(Describe(*FindResult(slot, 3u)), World.Expected(asset));
	EXPECT_EQ(dispatcher.GetStats().StaleResults, 1u);   // the cancelled one

	// The owner drops the two it discards: their blocks go, the kept one's stay.
	std::erase_if(
		Results, [&] (const SIoGroupResult& Result) { return Result.LoadEpoch != currentEpoch[Result.Slot.Index]; });
	EXPECT_EQ(Heap.GetClassCounters(EAssetHeapClass::Io).Blocks, 2u);
	Results.clear();
	EXPECT_EQ(Heap.GetClassCounters(EAssetHeapClass::Io).Blocks, 0u);
	EXPECT_EQ(fake.ViolationCount(), 0u);
}

// MaxOpenFiles (64) files, each with a group in flight that has not reported; groups of two more files wait - no open
// file is closed for them, and no 65th file is opened - until one group reports, whose file is then the one closed.
TEST_F(IoDispatcherTest, TheOpenFileLruNeverClosesAFileWithAReadInFlight)
{
	constexpr uint32 FileCount = CIoDispatcher::MaxOpenFiles + 2u;
	std::vector<SAssetId64> assets;
	std::vector<FString> files;
	for (uint32 i = 0u; i < FileCount; ++i)
	{
		assets.push_back(AssetOf(100u + i));
		files.push_back(FString::Format("Records/T/30/f{}.rec", i));
		World.AddFileChunk(assets.back(), files.back(), 64u + i);
	}
	ASSERT_NO_FATAL_FAILURE(World.Publish());

	CFakeIoBackend::SDesc desc;
	desc.Seed = 64u;
	desc.Mode = CFakeIoBackend::EMode::ManualStep;
	CFakeIoBackend fake(desc);
	World.Serve(fake);
	CIoDispatcher dispatcher(fake, Source, Pool, &Heap);
	const CReportPendingOnExit reportPendingOnExit(fake);

	CIoBatch first = dispatcher.NewBatch(ELoadPriority::Normal);
	for (uint32 i = 0u; i < CIoDispatcher::MaxOpenFiles; ++i)
	{
		World.AddAsset(first, assets[i], SlotOf(i), 1u);
	}
	first.Issue();
	ASSERT_TRUE(Pump(dispatcher, [&] { return fake.GetPendingGroupCount() == CIoDispatcher::MaxOpenFiles; }));
	EXPECT_EQ(fake.GetStats().FilesOpen, CIoDispatcher::MaxOpenFiles);

	CIoBatch more = dispatcher.NewBatch(ELoadPriority::Critical);
	World.AddAsset(more, assets[64u], SlotOf(64u), 1u);
	World.AddAsset(more, assets[65u], SlotOf(65u), 1u);
	more.Issue();
	// However long it pumps, nothing may give: every open file has a read in flight.
	EXPECT_FALSE(Pump(dispatcher, [&] { return fake.GetPendingGroupCount() != CIoDispatcher::MaxOpenFiles; }, 0.05));
	EXPECT_EQ(fake.GetStats().FilesOpened, CIoDispatcher::MaxOpenFiles);
	EXPECT_EQ(fake.GetStats().FilesOpen, CIoDispatcher::MaxOpenFiles);
	EXPECT_EQ(dispatcher.GetStats().FilesOpen, CIoDispatcher::MaxOpenFiles);

	// One group reports: its file - the only idle one - is closed for file 64, whose group reaches the backend.
	ASSERT_TRUE(fake.CompleteNext());
	ASSERT_TRUE(Pump(dispatcher, [&] { return fake.GetIssuedGroupCount() == CIoDispatcher::MaxOpenFiles + 1u; }));
	EXPECT_EQ(fake.GetStats().FilesOpened, CIoDispatcher::MaxOpenFiles + 1u);
	EXPECT_EQ(fake.GetStats().FilesOpen, CIoDispatcher::MaxOpenFiles);
	ASSERT_EQ(Results.size(), 1u);
	const uint32 closed = Results[0].Slot.Index;
	EXPECT_EQ(Describe(Results[0]), World.Expected(assets[closed]));

	// That file is the one closed: reading it again needs a new open (and waits for a place); another of the first 64,
	// whose read is in flight, is read through its open handle at once.
	const uint32 stillOpen = (closed + 1u) % CIoDispatcher::MaxOpenFiles;
	CIoBatch again = dispatcher.NewBatch(ELoadPriority::Normal);
	World.AddAsset(again, assets[closed], SlotOf(closed), 2u);
	World.AddAsset(again, assets[stillOpen], SlotOf(stillOpen), 2u);
	again.Issue();
	EXPECT_EQ(fake.GetIssuedGroupCount(), CIoDispatcher::MaxOpenFiles + 2u);
	EXPECT_EQ(fake.GetStats().FilesOpened, CIoDispatcher::MaxOpenFiles + 1u);

	ASSERT_TRUE(Settle(dispatcher, fake));
	ASSERT_EQ(Results.size(), FileCount + 2u);
	for (uint32 i = 0u; i < FileCount; ++i)
	{
		EXPECT_EQ(Describe(*FindResult(SlotOf(i))), World.Expected(assets[i])) << i;
	}
	EXPECT_EQ(Describe(*FindResult(SlotOf(closed), 2u)), World.Expected(assets[closed]));
	EXPECT_EQ(Describe(*FindResult(SlotOf(stillOpen), 2u)), World.Expected(assets[stillOpen]));
	EXPECT_LE(fake.GetStats().FilesOpen, CIoDispatcher::MaxOpenFiles);
	EXPECT_EQ(fake.ViolationCount(), 0u);
}

// The build service's miss path (decision 36): CloseFile before DeleteRecord closes the file only once the reads in
// flight on it reported, and a later read of the file index opens it anew.
TEST_F(IoDispatcherTest, CloseFileClosesAFileOnceItsReadsInFlightReportedAndALaterReadOpensItAgain)
{
	const SAssetId64 a = AssetOf(41u), b = AssetOf(42u);
	World.AddFileChunk(a, "Records/T/40/m.rec", 100u);
	World.AddFileChunk(b, "Records/T/41/n.rec", 100u);
	ASSERT_NO_FATAL_FAILURE(World.Publish());

	CFakeIoBackend::SDesc desc;
	desc.Seed = 41u;
	desc.Mode = CFakeIoBackend::EMode::ManualStep;
	CFakeIoBackend fake(desc);
	World.Serve(fake);
	CIoDispatcher dispatcher(fake, Source, Pool, &Heap);
	const CReportPendingOnExit reportPendingOnExit(fake);
	ASSERT_NO_FATAL_FAILURE(WarmUp(dispatcher, fake, World, { a, b }));
	EXPECT_EQ(fake.GetStats().FilesOpen, 2u);

	// Idle: closed at once. In flight: closed once its group reports.
	dispatcher.CloseFile(World.IndexOf("Records/T/41/n.rec"));
	EXPECT_EQ(fake.GetStats().FilesOpen, 1u);
	CIoBatch batch = dispatcher.NewBatch(ELoadPriority::Normal);
	World.AddAsset(batch, a, SlotOf(1u), 1u);
	batch.Issue();
	ASSERT_EQ(fake.GetPendingGroupCount(), 1u);
	dispatcher.CloseFile(World.IndexOf("Records/T/40/m.rec"));
	EXPECT_EQ(fake.GetStats().FilesOpen, 1u);   // its read is in flight

	CIoBatch after = dispatcher.NewBatch(ELoadPriority::Normal);
	World.AddAsset(after, a, SlotOf(2u), 1u);   // the same file index after CloseFile: a new handle
	after.Issue();
	ASSERT_TRUE(Pump(dispatcher, [&] { return fake.GetPendingGroupCount() == 2u; }));
	EXPECT_EQ(fake.GetStats().FilesOpened, 3u);
	EXPECT_EQ(fake.GetStats().FilesOpen, 2u);   // the old handle (read in flight) and the new one

	ASSERT_TRUE(fake.CompleteNext());
	ASSERT_TRUE(fake.CompleteNext());
	ASSERT_TRUE(Pump(dispatcher, [&] { return dispatcher.IsIdle(); }));
	EXPECT_EQ(fake.GetStats().FilesOpen, 1u);   // the detached handle closed with its last report; the new one stays
	EXPECT_EQ(Describe(*FindResult(SlotOf(1u))), World.Expected(a));
	EXPECT_EQ(Describe(*FindResult(SlotOf(2u))), World.Expected(a));
	EXPECT_EQ(fake.ViolationCount(), 0u);
}

// An open task's result is an RAII handle: when the pool destroys its completion unrun - an epoch bump, the barrier's
// CancelAllAndDrain - the file closes, and the group that waits gets a new open; when the dispatcher goes first, its
// destructor's drain cancels the group, the discarded open closes its file and nothing touches the dispatcher later.
TEST_F(IoDispatcherTest, AnOpenResultThePoolDiscardsClosesItsFileAndTheOpenIsMadeAgain)
{
	const SAssetId64 asset = AssetOf(51u);
	World.AddFileChunk(asset, "Records/T/50/o.rec", 900u);
	ASSERT_NO_FATAL_FAILURE(World.Publish());

	enum class EDiscard
	{
		EpochBump,
		CancelAllAndDrain,
		DispatcherFirst
	};
	for (const EDiscard discard : { EDiscard::EpochBump, EDiscard::CancelAllAndDrain, EDiscard::DispatcherFirst })
	{
		SCOPED_TRACE(
			discard == EDiscard::EpochBump ? "an epoch bump"
				: discard == EDiscard::CancelAllAndDrain ? "CancelAllAndDrain"
				: "the dispatcher destroyed first");
		CFakeIoBackend::SDesc desc;
		desc.Seed = 51u;
		desc.Mode = CFakeIoBackend::EMode::ManualStep;
		CFakeIoBackend fake(desc);
		World.Serve(fake);
		{
			CIoDispatcher dispatcher(fake, Source, Pool, &Heap);
			const CReportPendingOnExit reportPendingOnExit(fake);
			CIoBatch batch = dispatcher.NewBatch(ELoadPriority::Background);
			World.AddAsset(batch, asset, SlotOf(1u), 1u);
			batch.Issue();
			// The open ran on a worker; its completion waits for the pump.
			ASSERT_TRUE(test::WaitUntil([&] { return Pool.GetStats().CompletionsWaiting == 1u; }));
			EXPECT_EQ(fake.GetStats().FilesOpen, 1u);
			if (discard != EDiscard::DispatcherFirst)
			{
				if (discard == EDiscard::EpochBump)
				{
					Pool.BumpEpoch();
					Pool.PumpCompletions();   // discards it: the result closes the file
				}
				else
				{
					Pool.CancelAllAndDrain();
				}
				EXPECT_EQ(fake.GetStats().FilesOpen, 0u);
				EXPECT_EQ(fake.GetStats().FilesOpened, 1u);
				EXPECT_TRUE(Results.empty());

				// The group still waits: the next drain opens the file again.
				ASSERT_TRUE(Pump(dispatcher, [&] { return fake.GetPendingGroupCount() == 1u; }));
				EXPECT_EQ(fake.GetStats().FilesOpened, 2u);
				ASSERT_TRUE(Settle(dispatcher, fake));
				ASSERT_EQ(Results.size(), 1u);
				EXPECT_EQ(Describe(Results[0]), World.Expected(asset));
				EXPECT_EQ(dispatcher.GetStats().OpenTasks, 2u);
				Results.clear();
			}
		}
		// Every file the dispatcher opened is closed with it, and a late completion finds nothing to touch.
		Pool.PumpCompletions();
		EXPECT_EQ(fake.GetStats().FilesOpen, 0u);
		EXPECT_EQ(fake.ViolationCount(), 0u);
		EXPECT_TRUE(Results.empty());
		EXPECT_EQ(Heap.GetClassCounters(EAssetHeapClass::Io).Blocks, 0u);   // the cancelled group's destination went too
	}
}

TEST_F(IoDispatcherTest, AMemoryLocationCompletesAtOnceWithoutTheBackendAndWithoutACopy)
{
	const SAssetId64 asset = AssetOf(61u);
	World.AddMemoryChunk(asset, 48u);
	World.AddMemoryChunk(asset, 2u * 1024u * 1024u);
	ASSERT_NO_FATAL_FAILURE(World.Publish());
	const std::vector<CIoWorld::SChunk>& chunks = World.GetChunks(asset);
	EXPECT_EQ(chunks[0].Memory.GetRefCount(), 2u);   // the world's and the source's

	CFakeIoBackend::SDesc desc;
	desc.Mode = CFakeIoBackend::EMode::ManualStep;
	CFakeIoBackend fake(desc);
	CIoDispatcher dispatcher(fake, Source, Pool, &Heap);
	const CReportPendingOnExit reportPendingOnExit(fake);
	EXPECT_TRUE(dispatcher.DoesChunkExist(SIoChunkId::Make(asset, 1u, EIoChunkKind::Bulk)));
	EXPECT_EQ(dispatcher.GetChunkSize(SIoChunkId::Make(asset, 1u, EIoChunkKind::Bulk)), 2u * 1024u * 1024u);
	EXPECT_EQ(dispatcher.GetChunkCount(asset), 2u);

	// A destination handed in for a memory location is not used.
	SAssetHeapBlock ignored = Heap.Allocate(64u, 16u, SAssetHeapTag { EAssetHeapClass::Test, 0u, 0u });
	CIoBatch batch = dispatcher.NewBatch(ELoadPriority::High);
	batch.Add(SIoChunkId::Make(asset, 0u, EIoChunkKind::Header), ignored, SlotOf(1u), 1u);
	batch.Add(SIoChunkId::Make(asset, 1u, EIoChunkKind::Bulk), {}, SlotOf(1u), 1u);
	EXPECT_EQ(batch.GetGroupCount(), 1u);
	ASSERT_EQ(batch.Issue(), 1u);
	EXPECT_TRUE(batch.IsEmpty());
	EXPECT_EQ(ignored.GetRefCount(), 1u);
	EXPECT_FALSE(dispatcher.IsIdle());   // the result waits for DrainCompletions

	// No pump needed: it finished at Issue.
	EXPECT_EQ(
		dispatcher.DrainCompletions([this] (SIoGroupResult& Result) { Results.push_back(std::move(Result)); }), 1u);
	EXPECT_TRUE(dispatcher.IsIdle());
	ASSERT_EQ(Results.size(), 1u);
	EXPECT_EQ(Describe(Results[0]), World.Expected(asset));
	ASSERT_EQ(Results[0].Chunks.size(), 2u);
	for (uint32 i = 0u; i < 2u; ++i)
	{
		EXPECT_TRUE(Results[0].Chunks[i].bFromMemory);
		EXPECT_TRUE(Results[0].Chunks[i].Block == chunks[i].Memory);   // the block itself
		EXPECT_EQ(chunks[i].Memory.GetRefCount(), 3u);                 // the world's, the source's and the result's
		EXPECT_FALSE(Results[0].Chunks[i].RawHash.IsValid());
	}
	const platform::SIoBackendStats backend = fake.GetStats();
	EXPECT_EQ(backend.BatchesIssued, 0u);
	EXPECT_EQ(backend.FilesOpened, 0u);
	EXPECT_EQ(dispatcher.GetStats().GroupsFromMemory, 1u);
	EXPECT_EQ(dispatcher.GetStats().OpenTasks, 0u);
	EXPECT_EQ(Heap.GetClassCounters(EAssetHeapClass::Io).Blocks, 0u);
	Results.clear();
	EXPECT_EQ(chunks[0].Memory.GetRefCount(), 2u);
}

// What fails before any read fails its group alone: a destination too small for its chunk, a chunk that does not resolve and a file
// that does not open (not remembered: the next load opens it again, and succeeds once the file is there). A
// destination handed in is the one read into.
TEST_F(IoDispatcherTest, AGroupThatCannotBeReadFailsAloneAndAGivenDestinationIsTheOneReadInto)
{
	const SAssetId64 good = AssetOf(71u), undersized = AssetOf(72u), later = AssetOf(73u);
	World.AddFileChunk(good, "Records/T/70/g.rec", 1000u);
	World.AddFileChunk(undersized, "Records/T/70/g.rec", 500u);
	World.AddFileChunk(later, "Records/T/71/later.rec", 20u);
	ASSERT_NO_FATAL_FAILURE(World.Publish());

	CFakeIoBackend::SDesc desc;
	desc.Seed = 71u;
	desc.Mode = CFakeIoBackend::EMode::ManualStep;
	CFakeIoBackend fake(desc);
	World.Serve(fake, { "Records/T/71/later.rec" });
	CIoDispatcher dispatcher(fake, Source, Pool, &Heap);
	const CReportPendingOnExit reportPendingOnExit(fake);

	SAssetHeapBlock given = Heap.Allocate(4096u, 64u, SAssetHeapTag { EAssetHeapClass::Test, 0u, 0u });
	SAssetHeapBlock tooSmall = Heap.Allocate(499u, 16u, SAssetHeapTag { EAssetHeapClass::Test, 0u, 0u });
	CIoBatch batch = dispatcher.NewBatch(ELoadPriority::Normal);
	batch.Add(SIoChunkId::Make(good, 0u, EIoChunkKind::Header), given, SlotOf(1u), 1u);
	batch.Add(SIoChunkId::Make(undersized, 0u, EIoChunkKind::Header), tooSmall, SlotOf(2u), 1u);
	batch.Add(SIoChunkId::Make(AssetOf(99u), 0u, EIoChunkKind::Header), {}, SlotOf(3u), 1u);
	batch.Add(SIoChunkId::Make(later, 0u, EIoChunkKind::Header), {}, SlotOf(4u), 1u);
	ASSERT_EQ(batch.Issue(), 4u);
	ASSERT_TRUE(
		Pump(dispatcher, [&] { return FindResult(SlotOf(4u)) != nullptr && fake.GetPendingGroupCount() == 1u; }));
	fake.CompleteAll();
	ASSERT_TRUE(Pump(dispatcher, [&] { return dispatcher.IsIdle(); }));

	const SIoGroupResult* goodResult = FindResult(SlotOf(1u));
	ASSERT_NE(goodResult, nullptr);
	EXPECT_EQ(Describe(*goodResult), World.Expected(good));
	EXPECT_TRUE(goodResult->Chunks[0].Block == given);
	EXPECT_TRUE(Describe(*FindResult(SlotOf(2u))).Contains("the destination holds 499 bytes, the chunk stores 500"))
		<< Describe(*FindResult(SlotOf(2u))).CStr();
	EXPECT_TRUE(Describe(*FindResult(SlotOf(3u))).Contains("does not resolve"))
		<< Describe(*FindResult(SlotOf(3u))).CStr();
	EXPECT_TRUE(Describe(*FindResult(SlotOf(4u))).Contains("cannot open")) << Describe(*FindResult(SlotOf(4u))).CStr();
	EXPECT_EQ(fake.GetIssuedGroupCount(), 1u);

	// The file appears (a rebuild wrote it): the next load opens it.
	fake.AddFile(World.PathOf("Records/T/71/later.rec"), World.GetChunks(later)[0].Bytes);
	CIoBatch retry = dispatcher.NewBatch(ELoadPriority::Normal);
	World.AddAsset(retry, later, SlotOf(4u), 2u);
	retry.Issue();
	ASSERT_TRUE(Pump(dispatcher, [&] { return fake.GetPendingGroupCount() == 1u; }));
	fake.CompleteAll();
	ASSERT_TRUE(Pump(dispatcher, [&] { return FindResult(SlotOf(4u), 2u) != nullptr; }));
	EXPECT_EQ(Describe(*FindResult(SlotOf(4u), 2u)), World.Expected(later));
	EXPECT_EQ(fake.ViolationCount(), 0u);
}

// A backend fails a read larger than its GetMaxReadBytes() - DirectStorage one its staging buffer ([Assets] IoStagingMB)
// cannot hold - and under CDdcChunkSource the manager takes a failed group for a DDC miss that deletes and rebuilds the
// record (decision 36), so a chunk longer than that must go as consecutive reads of at most that size into consecutive
// ranges of its destination, all in its group: a fake that fails a longer read reads chunks of exactly the limit, one
// byte over it, five times it plus a remainder (zstd) and a bulk value after another chunk in the same file, every byte
// in place; a failed piece fails its group alone, and the error names the chunk and which of its reads failed.
TEST_F(IoDispatcherTest, AChunkLongerThanTheBackendsLargestReadIsReadInPiecesWithinItsGroup)
{
	constexpr uint32 MaxRead = 4096u;
	const SAssetId64 exact = AssetOf(81u), oneOver = AssetOf(82u), several = AssetOf(83u), mixed = AssetOf(84u),
		faulty = AssetOf(85u);
	World.AddFileChunk(exact, "Values/80/00/exact.val", MaxRead);
	World.AddFileChunk(oneOver, "Values/80/01/over.val", MaxRead + 1u);
	World.AddFileChunk(several, "Values/80/02/several.val", 5u * MaxRead + 123u, EChunkCodec::Zstd);
	World.AddFileChunk(mixed, "Records/T/80/mixed.rec", 100u);
	World.AddFileChunk(mixed, "Values/80/02/several.val", 3u * MaxRead);   // after several's chunk: a nonzero base offset
	World.AddFileChunk(faulty, "Values/80/03/faulty.val", 3u * MaxRead + 7u);
	ASSERT_NO_FATAL_FAILURE(World.Publish());
	const uint64 faultyPiece = World.GetChunks(faulty)[0].Offset + MaxRead;   // its second read

	CFakeIoBackend::SDesc desc;
	desc.Seed = 81u;
	desc.Mode = CFakeIoBackend::EMode::ManualStep;
	desc.MaxReadBytes = MaxRead;
	CFakeIoBackend fake(desc);
	ASSERT_EQ(fake.GetMaxReadBytes(), MaxRead);
	World.Serve(fake);
	uint32 reads = 0u;
	uint32 largest = 0u;
	fake.SetFaultHook([&] (const CFakeIoBackend::SReadInfo& Read)   // on this thread, in Issue
	{
		++reads;
		largest = std::max(largest, Read.Size);
		return CFakeIoBackend::SReadFault { 0.0, Read.Path.EndsWith("faulty.val") && Read.Offset == faultyPiece };
	});
	CIoDispatcher dispatcher(fake, Source, Pool, &Heap);
	const CReportPendingOnExit reportPendingOnExit(fake);

	CIoBatch batch = dispatcher.NewBatch(ELoadPriority::Normal);
	const SAssetId64 assets[] = { exact, oneOver, several, mixed, faulty };
	for (uint32 i = 0u; i < std::size(assets); ++i)
	{
		World.AddAsset(batch, assets[i], SlotOf(i + 1u), 1u);
	}
	ASSERT_EQ(batch.Issue(), std::size(assets));
	ASSERT_TRUE(Settle(dispatcher, fake));
	ASSERT_EQ(Results.size(), std::size(assets));

	for (uint32 i = 0u; i + 1u < std::size(assets); ++i)
	{
		const SIoGroupResult* result = FindResult(SlotOf(i + 1u));
		ASSERT_NE(result, nullptr) << "slot " << i + 1u;
		EXPECT_EQ(Describe(*result), World.Expected(assets[i])) << "slot " << i + 1u;
	}
	const SIoGroupResult* faultyResult = FindResult(SlotOf(5u));
	ASSERT_NE(faultyResult, nullptr);
	EXPECT_TRUE(faultyResult->bFailed && !faultyResult->bCancelled);
	EXPECT_TRUE(
		faultyResult->Error.StartsWith("reading chunk 0 of asset") && faultyResult->Error.Contains("faulty.val")
		&& faultyResult->Error.Contains("read 2 of 4"))
		<< faultyResult->Error.CStr();
	EXPECT_EQ(reads, 1u + 2u + 6u + (1u + 3u) + 4u);
	EXPECT_EQ(largest, MaxRead);
	EXPECT_EQ(fake.ViolationCount(), 0u);
}


// Decision 53's one wake, as CStreamableManager::PumpUntil will use it: an owner that sleeps only in the pool's
// WaitForCompletions, with no timeout of its own, is woken for every step of a load - an open task's result, a group made
// ready, a report from the backend's own thread (a Scheduled fake), and a place under the open cap freed by a report -
// so 100 files through the 64-file LRU never leave it asleep. A missing wake shows as a 2-second timeout (seed 53).
TEST_F(IoDispatcherTest, AnOwnerThatWaitsOnlyOnThePoolsEventIsWokenForEveryStepOfALoad)
{
	constexpr uint32 FileCount = 100u;
	std::vector<SAssetId64> assets;
	for (uint32 i = 0u; i < FileCount; ++i)
	{
		assets.push_back(AssetOf(200u + i));
		World.AddFileChunk(assets.back(), FString::Format("Records/T/90/w{}.rec", i), 32u + i);
	}
	ASSERT_NO_FATAL_FAILURE(World.Publish());

	CFakeIoBackend::SDesc desc;
	desc.Seed = 53u;
	desc.Mode = CFakeIoBackend::EMode::Scheduled;
	desc.MaxDelayMs = 1.0;
	CFakeIoBackend fake(desc);
	World.Serve(fake);
	CIoDispatcher dispatcher(fake, Source, Pool, &Heap);

	for (const uint32 round : { 1u, 2u })
	{
		CIoBatch batch = dispatcher.NewBatch(round == 1u ? ELoadPriority::Normal : ELoadPriority::Critical);
		for (uint32 i = 0u; i < FileCount; ++i)
		{
			World.AddAsset(batch, assets[i], SlotOf(i), round);
		}
		batch.Issue();
		uint32 timeouts = 0u;
		for (;;)
		{
			Pool.PumpCompletions();
			dispatcher.DrainCompletions([this] (SIoGroupResult& Result) { Results.push_back(std::move(Result)); });
			if (Results.size() == FileCount && dispatcher.IsIdle())
			{
				break;
			}
			if (!Pool.WaitForCompletions(2.0) && ++timeouts == 3u)
			{
				break;
			}
		}
		EXPECT_EQ(timeouts, 0u) << "round " << round << ", seed 53";
		ASSERT_EQ(Results.size(), FileCount) << "round " << round;
		for (uint32 i = 0u; i < FileCount; ++i)
		{
			const SIoGroupResult* result = FindResult(SlotOf(i), round);
			ASSERT_NE(result, nullptr) << i;
			EXPECT_EQ(Describe(*result), World.Expected(assets[i])) << i;
		}
		Results.clear();
	}
	EXPECT_LE(fake.GetStats().FilesOpen, CIoDispatcher::MaxOpenFiles);
	EXPECT_GE(fake.GetStats().FilesOpened, FileCount + (FileCount - CIoDispatcher::MaxOpenFiles));   // the LRU recycled places
	EXPECT_EQ(fake.ViolationCount(), 0u);
}


// The deterministic case of that wake: 64 reads in flight hold every place of the open-file LRU and a 65th file's open
// waits; all 64 report at once, before the owner pumps. Its one DrainCompletions sees the reports, so it must give the
// waiting open its place right there (or wake its owner to), because no other event will come: a missing wake shows as
// a 2-second timeout instead of the 65th group reaching the backend.
TEST_F(IoDispatcherTest, ReportsThatFreeOpenFilePlacesGiveTheWaitingOpenItsPlaceWithoutAnotherEvent)
{
	constexpr uint32 FileCount = CIoDispatcher::MaxOpenFiles + 1u;
	std::vector<SAssetId64> assets;
	for (uint32 i = 0u; i < FileCount; ++i)
	{
		assets.push_back(AssetOf(400u + i));
		World.AddFileChunk(assets.back(), FString::Format("Records/T/91/v{}.rec", i), 16u + i);
	}
	ASSERT_NO_FATAL_FAILURE(World.Publish());

	CFakeIoBackend::SDesc desc;
	desc.Seed = 65u;
	desc.Mode = CFakeIoBackend::EMode::ManualStep;
	CFakeIoBackend fake(desc);
	World.Serve(fake);
	CIoDispatcher dispatcher(fake, Source, Pool, &Heap);
	const CReportPendingOnExit reportPendingOnExit(fake);

	CIoBatch first = dispatcher.NewBatch(ELoadPriority::Normal);
	for (uint32 i = 0u; i < CIoDispatcher::MaxOpenFiles; ++i)
	{
		World.AddAsset(first, assets[i], SlotOf(i), 1u);
	}
	first.Issue();
	ASSERT_TRUE(Pump(dispatcher, [&] { return fake.GetPendingGroupCount() == CIoDispatcher::MaxOpenFiles; }));
	CIoBatch last = dispatcher.NewBatch(ELoadPriority::Normal);
	World.AddAsset(last, assets.back(), SlotOf(FileCount - 1u), 1u);
	last.Issue();
	ASSERT_EQ(fake.CompleteAll(), CIoDispatcher::MaxOpenFiles);   // every report before the owner's next pump

	uint32 timeouts = 0u;
	for (;;)
	{
		Pool.PumpCompletions();
		dispatcher.DrainCompletions([this] (SIoGroupResult& Result) { Results.push_back(std::move(Result)); });
		if (fake.GetPendingGroupCount() == 1u)
		{
			break;
		}
		if (!Pool.WaitForCompletions(2.0))
		{
			++timeouts;
			break;
		}
	}
	EXPECT_EQ(timeouts, 0u);
	ASSERT_TRUE(Settle(dispatcher, fake));
	ASSERT_EQ(Results.size(), FileCount);
	EXPECT_EQ(Describe(*FindResult(SlotOf(FileCount - 1u))), World.Expected(assets.back()));
	EXPECT_EQ(fake.ViolationCount(), 0u);
}


// A group can only be read with every file it reads open at once, so one that reads more files than the open-file LRU
// holds (65) fails at Issue with a message instead of holding 64 places while it waits forever for a 65th; one that reads
// exactly 64 is read, and a group that needs a place while those 64 are in use waits for their report, then is read too.
// A broken dispatcher shows as a 5-second Settle timeout, not a hang (the fake reports what it holds at exit).
TEST_F(IoDispatcherTest, AGroupReadingMoreFilesThanTheOpenFileLruHoldsFailsAtIssueAndOneReadingExactlyThatManyIsRead)
{
	const SAssetId64 wide = AssetOf(500u), full = AssetOf(501u), other = AssetOf(502u);
	for (uint32 i = 0u; i <= CIoDispatcher::MaxOpenFiles; ++i)
	{
		World.AddFileChunk(wide, FString::Format("Values/50/{:02}/w.val", i), 40u + i);
	}
	for (uint32 i = 0u; i < CIoDispatcher::MaxOpenFiles; ++i)
	{
		World.AddFileChunk(full, FString::Format("Values/50/{:02}/w.val", i), 20u + i);   // 64 of wide's files
	}
	World.AddFileChunk(other, "Records/T/50/other.rec", 30u);
	ASSERT_NO_FATAL_FAILURE(World.Publish());

	CFakeIoBackend::SDesc desc;
	desc.Seed = 500u;
	desc.Mode = CFakeIoBackend::EMode::ManualStep;
	CFakeIoBackend fake(desc);
	World.Serve(fake);
	CIoDispatcher dispatcher(fake, Source, Pool, &Heap);
	const CReportPendingOnExit reportPendingOnExit(fake);

	CIoBatch batch = dispatcher.NewBatch(ELoadPriority::Normal);
	World.AddAsset(batch, wide, SlotOf(1u), 1u);
	World.AddAsset(batch, full, SlotOf(2u), 1u);
	World.AddAsset(batch, other, SlotOf(3u), 1u);
	ASSERT_EQ(batch.Issue(), 3u);
	// The wide group failed at Issue, before any open; the full one's 64 opens take every place.
	EXPECT_EQ(
		dispatcher.DrainCompletions([this] (SIoGroupResult& Result) { Results.push_back(std::move(Result)); }), 1u);
	ASSERT_NE(FindResult(SlotOf(1u)), nullptr);
	EXPECT_TRUE(Describe(*FindResult(SlotOf(1u))).Contains("65 files, more than the 64"))
		<< Describe(*FindResult(SlotOf(1u))).CStr();
	ASSERT_TRUE(Pump(dispatcher, [&] { return fake.GetPendingGroupCount() == 1u; }));
	EXPECT_EQ(fake.GetStats().FilesOpened, CIoDispatcher::MaxOpenFiles);   // other.rec waits for a place

	ASSERT_TRUE(Settle(dispatcher, fake, 5.0));
	ASSERT_EQ(Results.size(), 3u);
	EXPECT_EQ(Describe(*FindResult(SlotOf(2u))), World.Expected(full));
	EXPECT_EQ(Describe(*FindResult(SlotOf(3u))), World.Expected(other));
	EXPECT_EQ(fake.GetStats().FilesOpened, CIoDispatcher::MaxOpenFiles + 1u);
	EXPECT_LE(fake.GetStats().FilesOpen, CIoDispatcher::MaxOpenFiles);
	EXPECT_EQ(fake.ViolationCount(), 0u);
}

// Groups that share files must never hold every place of the open-file LRU while each waits for another file: a group
// takes its places only when it can have all of them. The layout that would deadlock a dispatcher whose waiting groups
// hold their open files: in one batch, 64 groups G_i each read file s_i, then 64 groups H_i each read s_i and t_i (DDC
// value files are content-addressed, so two assets with the same large value share one). The s_i fill all 64 places;
// once the G_i reported, an s_i still held by its waiting H_i could never be closed for t_i. Every group must be read; a
// deadlock shows as a 5-second Settle timeout (seed 64).
TEST_F(IoDispatcherTest, GroupsThatShareFilesNeverHoldEveryOpenFilePlaceWhileEachWaitsForAnother)
{
	constexpr uint32 PairCount = CIoDispatcher::MaxOpenFiles;
	std::vector<SAssetId64> single, pair;
	for (uint32 i = 0u; i < PairCount; ++i)
	{
		single.push_back(AssetOf(600u + i));
		pair.push_back(AssetOf(700u + i));
		World.AddFileChunk(single.back(), FString::Format("Values/60/{:02}/s.val", i), 24u + i);
		World.AddFileChunk(pair.back(), FString::Format("Values/60/{:02}/s.val", i), 8u + i);
		World.AddFileChunk(pair.back(), FString::Format("Values/61/{:02}/t.val", i), 16u + i);
	}
	ASSERT_NO_FATAL_FAILURE(World.Publish());

	CFakeIoBackend::SDesc desc;
	desc.Seed = 64u;
	desc.Mode = CFakeIoBackend::EMode::ManualStep;
	CFakeIoBackend fake(desc);
	World.Serve(fake);
	CIoDispatcher dispatcher(fake, Source, Pool, &Heap);
	const CReportPendingOnExit reportPendingOnExit(fake);

	CIoBatch batch = dispatcher.NewBatch(ELoadPriority::Normal);
	for (uint32 i = 0u; i < PairCount; ++i)
	{
		World.AddAsset(batch, single[i], SlotOf(i), 1u);
	}
	for (uint32 i = 0u; i < PairCount; ++i)
	{
		World.AddAsset(batch, pair[i], SlotOf(PairCount + i), 1u);
	}
	ASSERT_EQ(batch.Issue(), 2u * PairCount);

	ASSERT_TRUE(Settle(dispatcher, fake, 5.0))
		<< "seed 64: " << Results.size() << " of " << 2u * PairCount << " groups read";
	ASSERT_EQ(Results.size(), 2u * PairCount);
	for (uint32 i = 0u; i < PairCount; ++i)
	{
		EXPECT_EQ(Describe(*FindResult(SlotOf(i))), World.Expected(single[i])) << i;
		EXPECT_EQ(Describe(*FindResult(SlotOf(PairCount + i))), World.Expected(pair[i])) << i;
	}
	EXPECT_LE(fake.GetStats().FilesOpen, CIoDispatcher::MaxOpenFiles);
	EXPECT_EQ(fake.ViolationCount(), 0u);
}


// ---------------- The barrier's drain and the sink's exit, in child processes ----------------


namespace
{
constexpr const char* BarrierDrainMode = "io-barrier-drain";
constexpr const char* SinkExitMode = "io-sink-exit";

int ChildFailure (const char* Mode, int Code, const char* What)
{
	std::fprintf(stderr, "%s: %s\n", Mode, What);
	std::fflush(stderr);
	return Code;
}

/**
 * "Core-Test --frt-test-child=io-barrier-drain": issues groups that reach the backend and one that waits for its open,
 * then DrainForBarrier, while a helper thread reports the backend's groups 150 ms later (ManualStep) - and, second,
 * with the fake's own completion thread delaying every group (Scheduled). DrainForBarrier must return only after the
 * last report, and every group must come back cancelled. 0 on success; a broken drain hangs, and the parent kills it.
 */
int RunBarrierDrainChild (std::span<const FString> /*Arguments*/)
{
	CAssetHeap::EnableLiveTracking();
	CAssetHeap heap;
	CDdcChunkSource source(SourceRoot());
	jobs::CWorkerPool pool(MakePoolDesc());
	CIoWorld world(source, heap);
	const SAssetId64 a = AssetOf(81u), b = AssetOf(82u), c = AssetOf(83u), d = AssetOf(84u), cold = AssetOf(85u);
	world.AddFileChunk(a, "Records/T/80/p.rec", 100u);
	world.AddFileChunk(b, "Records/T/80/p.rec", 200u);
	world.AddFileChunk(c, "Records/T/81/q.rec", 300u);
	world.AddFileChunk(d, "Records/T/81/q.rec", 400u);
	world.AddFileChunk(cold, "Records/T/82/cold.rec", 500u);
	world.Publish();

	for (const bool bScheduled : { false, true })
	{
		CFakeIoBackend::SDesc desc;
		desc.Seed = 80u;
		desc.Mode = bScheduled ? CFakeIoBackend::EMode::Scheduled : CFakeIoBackend::EMode::ManualStep;
		desc.MaxDelayMs = bScheduled ? 150.0 : 0.0;
		CFakeIoBackend fake(desc);
		world.Serve(fake);
		std::vector<SIoGroupResult> results;
		{
			CIoDispatcher dispatcher(fake, source, pool, &heap);
			const auto drain = [&] ()
			{
				pool.PumpCompletions();
				dispatcher.DrainCompletions([&] (SIoGroupResult& R) { results.push_back(std::move(R)); });
			};

			// Open p.rec and q.rec, so the measured groups reach the backend at Issue.
			{
				CIoBatch warm = dispatcher.NewBatch(ELoadPriority::Normal);
				world.AddAsset(warm, a, SlotOf(90u), 1u);
				world.AddAsset(warm, c, SlotOf(91u), 1u);
				warm.Issue();
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
				while (results.size() < 2u)
				{
					drain();
					if (!bScheduled)
					{
						fake.CompleteAll();
					}
					if (std::chrono::steady_clock::now() > deadline)
					{
						return ChildFailure(BarrierDrainMode, 2, "the warm-up did not finish");
					}
					pool.WaitForCompletions(0.002);
				}
				results.clear();
			}

			CIoBatch batch = dispatcher.NewBatch(ELoadPriority::Normal);
			world.AddAsset(batch, a, SlotOf(1u), 1u);
			world.AddAsset(batch, b, SlotOf(2u), 1u);
			world.AddAsset(batch, c, SlotOf(3u), 1u);
			world.AddAsset(batch, d, SlotOf(4u), 1u);
			world.AddAsset(batch, cold, SlotOf(5u), 1u);   // waits for its open at the barrier
			batch.Issue();
			if (fake.GetIssuedGroupCount() != 2u + 4u)
			{
				return ChildFailure(BarrierDrainMode, 3, "the measured groups did not reach the backend at Issue");
			}

			std::atomic<int64> reportAt { 0 };
			std::thread helper;
			if (!bScheduled)
			{
				helper = std::thread([&] ()
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(150));
					reportAt.store(std::chrono::steady_clock::now().time_since_epoch().count());
					fake.CompleteAll();
				});
			}
			dispatcher.DrainForBarrier();
			const int64 returnedAt = std::chrono::steady_clock::now().time_since_epoch().count();
			const uint32 pending = fake.GetPendingGroupCount();
			if (helper.joinable())
			{
				helper.join();
			}
			if (pending != 0u)
			{
				return ChildFailure(
					BarrierDrainMode, 4, "DrainForBarrier returned while the backend still had groups to report");
			}
			if (!bScheduled && returnedAt < reportAt.load())
			{
				return ChildFailure(BarrierDrainMode, 5, "DrainForBarrier returned before the backend reported");
			}
			drain();
			if (results.size() != 5u)
			{
				return ChildFailure(
					BarrierDrainMode, 6, "the drained groups' results did not all wait for DrainCompletions");
			}
			for (const SIoGroupResult& result : results)
			{
				if (!result.bFailed || !result.bCancelled)
				{
					return ChildFailure(BarrierDrainMode, 7, "a group came back uncancelled from the barrier's drain");
				}
			}
			if (!dispatcher.IsIdle())
			{
				return ChildFailure(BarrierDrainMode, 8, "the dispatcher is not idle after the drain");
			}
			results.clear();
			pool.CancelAllAndDrain();   // the barrier's pool drain: the cold file's open result, if any, closes its file
		}
		if (fake.ViolationCount() != 0u)
		{
			return ChildFailure(BarrierDrainMode, 9, "a destination was written after its group reported or was freed");
		}
		if (fake.GetStats().FilesOpen != 0u)
		{
			return ChildFailure(BarrierDrainMode, 10, "a file stayed open after the dispatcher went");
		}
	}
	std::printf("io-barrier-drain: ok\n");
	return 0;
}

/**
 * "Core-Test --frt-test-child=io-sink-exit": the owner may destroy the dispatcher as soon as it has seen a group's report
 * (K6's shutdown: DrainForBarrier, then the destructor), so by then the backend's sink must be done with the dispatcher,
 * both of its wakes included. That window is a few instructions wide, so the child pins the owner and a helper thread that
 * reports the backend's group (ManualStep, CompleteNext) to one logical processor, the owner at
 * THREAD_PRIORITY_TIME_CRITICAL and the helper at THREAD_PRIORITY_ABOVE_NORMAL: the helper runs only while the owner
 * sleeps in DrainForBarrier's wait, and the sink's wake hands the processor to the owner at once. The owner returns from
 * DrainForBarrier and pumps the pool while the helper stands wherever that wake left it. A sink with a wake still to make
 * makes it once the owner lets the helper finish (join): then the pool has been woken since the owner's pump, and
 * WaitForCompletions(0) says so. 8 iterations, seeds 83-90, each printed on failure; 0 on success.
 */
int RunSinkExitChild (std::span<const FString> /*Arguments*/)
{
	// Hard pins (SetThreadAffinityMask), not platform::ConfigureThread: its CPU sets are a preference the scheduler may
	// break, and a helper on a second processor would run on beside the owner and close the window again.
	const DWORD processor = std::min<DWORD>(GetCurrentProcessorNumber(), 63u);
	const DWORD_PTR mask = DWORD_PTR(1) << processor;
	if (SetThreadAffinityMask(GetCurrentThread(), mask) == 0
		|| !SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL))
	{
		return ChildFailure(SinkExitMode, 2, "cannot pin the owner thread");
	}
	CAssetHeap::EnableLiveTracking();
	CAssetHeap heap;
	CDdcChunkSource source(SourceRoot());
	jobs::CWorkerPool pool(MakePoolDesc());   // its workers run the open task anywhere
	CIoWorld world(source, heap);
	const SAssetId64 asset = AssetOf(86u);
	world.AddFileChunk(asset, "Records/T/83/r.rec", 100u);
	world.Publish();

	for (uint32 iteration = 0u; iteration < 8u; ++iteration)
	{
		const uint64 seed = 83u + iteration;
		CFakeIoBackend::SDesc desc;
		desc.Seed = seed;
		desc.Mode = CFakeIoBackend::EMode::ManualStep;
		CFakeIoBackend fake(desc);
		world.Serve(fake);
		bool bWokenLate = false;
		{
			CIoDispatcher dispatcher(fake, source, pool, &heap);
			std::vector<SIoGroupResult> results;
			const auto drain = [&] ()
			{
				pool.PumpCompletions();
				dispatcher.DrainCompletions([&] (SIoGroupResult& R) { results.push_back(std::move(R)); });
			};

			// Open the file, so the measured group reaches the backend at Issue.
			{
				CIoBatch warm = dispatcher.NewBatch(ELoadPriority::Normal);
				world.AddAsset(warm, asset, SlotOf(90u), 1u);
				warm.Issue();
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
				while (results.empty())
				{
					drain();
					fake.CompleteAll();
					if (std::chrono::steady_clock::now() > deadline)
					{
						return ChildFailure(SinkExitMode, 3, "the warm-up did not finish");
					}
					pool.WaitForCompletions(0.002);
				}
				results.clear();
			}

			CIoBatch batch = dispatcher.NewBatch(ELoadPriority::Normal);
			world.AddAsset(batch, asset, SlotOf(1u), 1u);
			batch.Issue();
			if (fake.GetPendingGroupCount() != 1u)
			{
				return ChildFailure(SinkExitMode, 4, "the measured group did not reach the backend at Issue");
			}
			std::thread helper([&] ()
			{
				SetThreadAffinityMask(GetCurrentThread(), mask);
				SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
				// The owner sleeps in DrainForBarrier's wait by then: should anything block it briefly on its way there, the
				// sleep lets it get there first.
				std::this_thread::sleep_for(std::chrono::milliseconds(20));
				fake.CompleteNext();
			});
			dispatcher.DrainForBarrier();
			pool.PumpCompletions();   // what the pool has heard when the owner has seen the report
			helper.join();            // the helper finishes its sink call
			bWokenLate = pool.WaitForCompletions(0.0);
			drain();
			if (results.size() != 1u || !results[0].bCancelled)
			{
				return ChildFailure(SinkExitMode, 5, "the drained group did not come back cancelled");
			}
		}
		if (bWokenLate)
		{
			std::fprintf(stderr, "%s: seed %llu\n", SinkExitMode, static_cast<unsigned long long>(seed));
			return ChildFailure(
				SinkExitMode, 6,
				"the sink woke the pool after the owner had seen its report, so an owner that "
				"destroys the dispatcher then frees what the sink still touches");
		}
		if (fake.ViolationCount() != 0u)
		{
			return ChildFailure(SinkExitMode, 7, "a destination was written after its group reported or was freed");
		}
	}
	std::printf("io-sink-exit: ok\n");
	return 0;
}

const bool bBarrierDrainRegistered = test::RegisterChildMode(BarrierDrainMode, &RunBarrierDrainChild);
const bool bSinkExitRegistered = test::RegisterChildMode(SinkExitMode, &RunSinkExitChild);
}


TEST(IoDispatcherBarrier, DrainForBarrierReturnsOnlyAfterEveryIssuedGroupReported)
{
	ASSERT_TRUE(bBarrierDrainRegistered);
	const std::vector<FString> arguments = { FString(test::ChildModeSwitch) + BarrierDrainMode };
	const test::SProcessResult child =
		test::RunProcess(platform::GetExecutablePath(), arguments, {}, std::chrono::seconds(60));
	EXPECT_EQ(child.ExitCode, 0) << child.Output.CStr() << child.Errors.CStr();
	EXPECT_TRUE(child.Output.Contains("io-barrier-drain: ok")) << child.Output.CStr();
}

// The sink posts and wakes the owner under its lock, so the owner that has seen a report may destroy the dispatcher at
// once (RunSinkExitChild). A child process: its threads run pinned at raised priorities, and a sink that touches a
// destroyed dispatcher can crash it.
TEST(IoDispatcherSink, TheSinkMakesBothWakesBeforeTheOwnerCanSeeItsReport)
{
	ASSERT_TRUE(bSinkExitRegistered);
	const std::vector<FString> arguments = { FString(test::ChildModeSwitch) + SinkExitMode };
	const test::SProcessResult child =
		test::RunProcess(platform::GetExecutablePath(), arguments, {}, std::chrono::seconds(60));
	EXPECT_EQ(child.ExitCode, 0) << child.Output.CStr() << child.Errors.CStr();
	EXPECT_TRUE(child.Output.Contains("io-sink-exit: ok")) << child.Output.CStr();
}
