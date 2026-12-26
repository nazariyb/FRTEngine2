// CFakeIoBackend's self-test (Core-Test/Assets/Runtime/FakeIoBackend.h, M6 brief S0 item 10): the test backend every
// dispatcher and manager test relies on does what it promises - the completion order is a pure function of the seed
// and differs between seeds; ManualStep completes nothing until asked; every group is reported exactly once and after
// its reads landed; a cancel fails exactly the groups it reaches, with bCancelled unless something else failed the group
// too, and a cancelled read lands, if at all, before its group's status; injected failures, missing files, short reads
// and GPU destinations fail their group alone; a wrapped backend does the reads while the fake holds the reports; a
// destination freed before its group reported is a violation that writes nothing - whether or not the read lands, and
// even when the heap has handed the address to a new block - and a wrapped backend that reports a group twice, a group
// its batch lacks or a batch it never returned is one too.
// GPU writes (M8, piece S0b): a memory-source write of a texture's chunks lands in its subresources in footprint layout,
// a band in its rows alone; a GPU batch completes whole - its groups in group order, after its fence - in an order that
// is a pure function of the seed; a write the backend never accepts fails its group alone with bRefused (no device, a
// buffer destination, a file source, too large, a codec), a write of the wrong size fails unrefused; a source freed before
// its report is a violation, and a cancel fails its group with bCancelled; wrapped, a batch that mixes a GPU write with
// reads into memory is the inner backend's whole, its statuses decide the GPU write's group, and the fake lands nothing.
// Buffer writes (M9a decision 27, piece S0b): a memory-source write of Size bytes lands at BufferOffset of its buffer, and a
// stream split into writes at increasing offsets covers it exactly; a buffer write the backend never accepts - no device,
// size 0, past the buffer's end, a texture given as a buffer or a buffer as a texture, a file source, too large, a codec -
// fails its group alone with bRefused and its neighbours land; a batch mixing texture and buffer writes is one GPU batch,
// completing whole after its fence in a seeded order; a freed source is a violation and a cancel fails its group.
// Seeds are fixed and printed.
#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <vector>

#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Runtime/FakeIoBackend.h"
#include "Assets/Types/TextureTypes.h"

using namespace frt;
using namespace frt::test;
using platform::HIoBatch;
using platform::HIoFile;
using platform::SIoGroupStatus;
using platform::SIoRead;


namespace
{
// Records every report, as the dispatcher's sink would post it.
class CRecordingSink final : public platform::IIoCompletionSink
{
public:
	struct SReport
	{
		uint64 Batch = 0u;
		SIoGroupStatus Status;
	};


	virtual void OnGroupsComplete (HIoBatch Batch, std::span<const SIoGroupStatus> Groups) override
	{
		const std::lock_guard lock(Mutex);
		for (const SIoGroupStatus& status : Groups)
		{
			Reports.push_back(SReport { Batch.Value, status });
		}
	}

	[[nodiscard]] std::vector<SReport> Get () const
	{
		const std::lock_guard lock(Mutex);
		return Reports;
	}

private:
	mutable std::mutex Mutex;
	std::vector<SReport> Reports;
};


std::vector<uint8> Pattern (uint32 Size, uint8 Seed)
{
	std::vector<uint8> bytes(Size);
	for (uint32 i = 0u; i < Size; ++i)
	{
		bytes[i] = static_cast<uint8>(Seed + i * 7u);
	}
	return bytes;
}


// GroupCount groups of one 64-byte read each from "/f", into Buffers (one per group).
struct SBatch
{
	std::vector<std::vector<uint8>> Buffers;
	std::vector<SIoRead> Reads;
	std::vector<uint32> GroupEnds;
};


SBatch MakeBatch (HIoFile File, uint32 GroupCount)
{
	SBatch batch;
	batch.Buffers.assign(GroupCount, std::vector<uint8>(64u, 0u));
	for (uint32 g = 0u; g < GroupCount; ++g)
	{
		SIoRead read;
		read.File = File;
		read.Offset = 64u * g;
		read.Size = 64u;
		read.RawSize = 64u;
		read.Memory = batch.Buffers[g].data();
		read.CancelTag = (uint64 { 1u } << 32u) | (100u + g);
		batch.Reads.push_back(read);
		batch.GroupEnds.push_back(g + 1u);
	}
	return batch;
}

CFakeIoBackend::SDesc ManualDesc (uint64 Seed)
{
	CFakeIoBackend::SDesc desc;
	desc.Seed = Seed;
	desc.Mode = CFakeIoBackend::EMode::ManualStep;
	return desc;
}

// The completion order of 16 single-read groups under Seed.
std::vector<uint64> OrderUnderSeed (uint64 Seed)
{
	CFakeIoBackend backend(ManualDesc(Seed));
	backend.DisableLivenessCheckForPlainMemory();
	backend.AddFile("/f", Pattern(64u * 16u, 1u));
	const HIoFile file = backend.OpenFile("/f");
	SBatch batch = MakeBatch(file, 16u);
	CRecordingSink sink;
	backend.Issue(batch.Reads, batch.GroupEnds, platform::EIoPriority::Normal, sink);
	backend.CompleteAll();
	return backend.CompletionOrders();
}
}


TEST(FakeIoBackend, TheCompletionOrderIsAPureFunctionOfTheSeed)
{
	std::set<std::vector<uint64>> distinct;
	for (uint64 seed = 1u; seed <= 8u; ++seed)
	{
		const std::vector<uint64> order = OrderUnderSeed(seed);
		ASSERT_EQ(order.size(), 16u) << "seed " << seed;
		EXPECT_EQ(OrderUnderSeed(seed), order) << "seed " << seed;
		std::vector<uint64> sorted = order;
		std::sort(sorted.begin(), sorted.end());
		for (uint64 i = 0u; i < sorted.size(); ++i)
		{
			EXPECT_EQ(sorted[i], i) << "seed " << seed << ": every group reported exactly once";
		}
		distinct.insert(order);
	}
	EXPECT_GE(distinct.size(), 7u) << "8 seeds should give (almost) 8 orders of 16 groups";
}

TEST(FakeIoBackend, ManualStepCompletesNothingUntilAskedAndReportsAfterTheWrites)
{
	CFakeIoBackend backend(ManualDesc(42u));
	backend.DisableLivenessCheckForPlainMemory();
	const std::vector<uint8> file = Pattern(64u * 4u, 9u);
	backend.AddFile("/f", file);
	FString error;
	const HIoFile handle = backend.OpenFile("/f", &error);
	ASSERT_TRUE(handle.IsValid()) << error.CStr();
	SBatch batch = MakeBatch(handle, 4u);
	CRecordingSink sink;
	const HIoBatch issued = backend.Issue(batch.Reads, batch.GroupEnds, platform::EIoPriority::High, sink);
	EXPECT_TRUE(issued.IsValid());

	EXPECT_EQ(backend.GetPendingGroupCount(), 4u);
	EXPECT_TRUE(sink.Get().empty());
	EXPECT_EQ(batch.Buffers[2], std::vector<uint8>(64u, 0u)) << "nothing lands before its group completes";

	ASSERT_TRUE(backend.CompleteGroup(2u));
	ASSERT_EQ(sink.Get().size(), 1u);
	EXPECT_EQ(sink.Get()[0].Status.Group, 2u);
	EXPECT_FALSE(sink.Get()[0].Status.bFailed);
	EXPECT_EQ(sink.Get()[0].Batch, issued.Value);
	EXPECT_TRUE(std::equal(batch.Buffers[2].begin(), batch.Buffers[2].end(), file.begin() + 128));
	EXPECT_FALSE(backend.CompleteGroup(2u)) << "a group is reported once";

	EXPECT_EQ(backend.CompleteAll(), 3u);
	EXPECT_FALSE(backend.CompleteNext());
	EXPECT_EQ(sink.Get().size(), 4u);
	for (uint32 g = 0u; g < 4u; ++g)
	{
		EXPECT_TRUE(std::equal(batch.Buffers[g].begin(), batch.Buffers[g].end(), file.begin() + 64 * g))
			<< "group " << g;
	}
	EXPECT_EQ(backend.ViolationCount(), 0u);
	EXPECT_EQ(backend.GetStats().GroupsInFlight, 0u);
	EXPECT_EQ(backend.GetStats().BytesRead, 256u);
}

TEST(FakeIoBackend, ScheduledModeReportsEveryGroupOnceInASeededOrder)
{
	const auto run = [] (uint64 Seed)
	{
		CFakeIoBackend::SDesc desc;
		desc.Seed = Seed;
		desc.MaxDelayMs = 3.0;
		CFakeIoBackend backend(desc);
		backend.DisableLivenessCheckForPlainMemory();
		backend.AddFile("/f", Pattern(64u * 12u, 3u));
		const HIoFile file = backend.OpenFile("/f");
		SBatch batch = MakeBatch(file, 12u);
		CRecordingSink sink;
		backend.Issue(batch.Reads, batch.GroupEnds, platform::EIoPriority::Normal, sink);
		EXPECT_TRUE(backend.WaitUntilAllReported(10.0));
		EXPECT_EQ(sink.Get().size(), 12u);
		for (const CRecordingSink::SReport& report : sink.Get())
		{
			EXPECT_FALSE(report.Status.bFailed);
		}
		EXPECT_EQ(backend.ViolationCount(), 0u);
		return backend.CompletionOrders();
	};
	const std::vector<uint64> first = run(7u);
	EXPECT_EQ(run(7u), first) << "one batch: the order is the seed's";
	EXPECT_NE(run(8u), first) << "another seed, another order (12 groups)";
}

TEST(FakeIoBackend, ACancelFailsExactlyTheGroupsItReaches)
{
	for (const bool bAtOnce : { false, true })
	{
		CFakeIoBackend::SDesc desc = ManualDesc(5u);
		desc.bReportCancelledAtOnce = bAtOnce;
		CFakeIoBackend backend(desc);
		backend.DisableLivenessCheckForPlainMemory();
		backend.AddFile("/f", Pattern(64u * 4u, 4u));
		const HIoFile file = backend.OpenFile("/f");
		SBatch batch = MakeBatch(file, 4u);
		CRecordingSink sink;
		backend.Issue(batch.Reads, batch.GroupEnds, platform::EIoPriority::Normal, sink);

		backend.Cancel(~0ull, batch.Reads[1].CancelTag);
		EXPECT_EQ(sink.Get().size(), bAtOnce ? 1u : 0u) << "at once: " << bAtOnce;
		backend.CompleteAll();
		const std::vector<CRecordingSink::SReport> reports = sink.Get();
		ASSERT_EQ(reports.size(), 4u);
		for (const CRecordingSink::SReport& report : reports)
		{
			EXPECT_EQ(report.Status.bFailed, report.Status.Group == 1u) << "group " << report.Status.Group;
			EXPECT_EQ(report.Status.bCancelled, report.Status.Group == 1u)
				<< "a cancel alone failed it: group " << report.Status.Group;
			EXPECT_FALSE(report.Status.bRefused);
			if (report.Status.bFailed)
			{
				EXPECT_EQ(report.Status.FirstFailure, 1u);
			}
		}
		// Cancel(0, 0) reaches everything still pending: nothing is.
		backend.Cancel(0u, 0u);
		EXPECT_EQ(backend.GetPendingGroupCount(), 0u);
	}

	// Everything: Cancel(0, 0) fails every pending group.
	CFakeIoBackend backend(ManualDesc(6u));
	backend.DisableLivenessCheckForPlainMemory();
	backend.AddFile("/f", Pattern(64u * 3u, 5u));
	const HIoFile file = backend.OpenFile("/f");
	SBatch batch = MakeBatch(file, 3u);
	CRecordingSink sink;
	backend.Issue(batch.Reads, batch.GroupEnds, platform::EIoPriority::Normal, sink);
	backend.Cancel(0u, 0u);
	backend.CompleteAll();
	for (const CRecordingSink::SReport& report : sink.Get())
	{
		EXPECT_TRUE(report.Status.bFailed);
		EXPECT_TRUE(report.Status.bCancelled) << "group " << report.Status.Group;
	}
	EXPECT_EQ(sink.Get().size(), 3u);

	// A cancel that reaches a group something else failed too - here a short read, its first - is no bCancelled: the same
	// reads issued again would fail again.
	CFakeIoBackend mixed(ManualDesc(7u));
	mixed.DisableLivenessCheckForPlainMemory();
	mixed.AddFile("/f", Pattern(64u * 2u, 6u));
	const HIoFile mixedFile = mixed.OpenFile("/f");
	SBatch both = MakeBatch(mixedFile, 2u);
	both.Reads[0].Offset = 64u * 2u - 10u;   // past the end of the file
	both.GroupEnds = { 2u };                 // one group of both reads
	CRecordingSink mixedSink;
	mixed.Issue(both.Reads, both.GroupEnds, platform::EIoPriority::Normal, mixedSink);
	mixed.Cancel(~0ull, both.Reads[1].CancelTag);
	mixed.CompleteAll();
	const std::vector<CRecordingSink::SReport> mixedReports = mixedSink.Get();
	ASSERT_EQ(mixedReports.size(), 1u);
	EXPECT_TRUE(mixedReports[0].Status.bFailed);
	EXPECT_FALSE(mixedReports[0].Status.bCancelled) << "the short read failed it too";
	EXPECT_EQ(mixedReports[0].Status.FirstFailure, 0u);
}

TEST(FakeIoBackend, InjectedFailuresMissingFilesShortReadsAndGpuDestinationsFailTheirGroupAlone)
{
	CFakeIoBackend backend(ManualDesc(11u));
	backend.DisableLivenessCheckForPlainMemory();
	backend.AddFile("/f", Pattern(64u * 4u, 6u));
	FString error;
	EXPECT_FALSE(backend.OpenFile("/missing", &error).IsValid());
	EXPECT_FALSE(error.IsEmpty());
	const HIoFile file = backend.OpenFile("/f");
	backend.SetFaultHook([] (const CFakeIoBackend::SReadInfo& Read)
	{
		return CFakeIoBackend::SReadFault { 0.0, Read.Group == 0u && Read.Path == FStringView("/f") };
	});

	SBatch batch = MakeBatch(file, 4u);
	batch.Reads[1].Offset = 64u * 4u - 10u;   // past the end of the file
	int gpuResource = 0;
	batch.Reads[2].Memory = nullptr;
	batch.Reads[2].NativeResource = &gpuResource;   // a file-source GPU write, no device attached: refused (M8 decision 17)
	CRecordingSink sink;
	backend.Issue(batch.Reads, batch.GroupEnds, platform::EIoPriority::Normal, sink);
	backend.CompleteAll();
	const std::vector<CRecordingSink::SReport> reports = sink.Get();
	ASSERT_EQ(reports.size(), 4u);
	for (const CRecordingSink::SReport& report : reports)
	{
		EXPECT_EQ(report.Status.bFailed, report.Status.Group != 3u) << "group " << report.Status.Group;
		EXPECT_EQ(report.Status.bRefused, report.Status.Group == 2u)
			<< "only the GPU write is refused: group " << report.Status.Group;
	}
	EXPECT_EQ(backend.GetStats().GroupsFailed, 3u);
	EXPECT_EQ(backend.GetStats().OpenFailures, 1u);
}

TEST(FakeIoBackend, AWrappedBackendReadsWhileTheFakeHoldsTheReports)
{
	CFakeIoBackend inner;   // scheduled, no delay: reads and reports on its own thread
	inner.DisableLivenessCheckForPlainMemory();
	const std::vector<uint8> file = Pattern(64u * 6u, 8u);
	inner.AddFile("/inner", file);

	CFakeIoBackend outer(ManualDesc(13u));
	outer.DisableLivenessCheckForPlainMemory();
	outer.SetInner(&inner);
	const HIoFile handle = outer.OpenFile("/inner");
	ASSERT_TRUE(handle.IsValid()) << "the inner backend opens the file";
	SBatch batch = MakeBatch(handle, 6u);
	CRecordingSink sink;
	outer.Issue(batch.Reads, batch.GroupEnds, platform::EIoPriority::Normal, sink);

	ASSERT_TRUE(inner.WaitUntilAllReported(10.0));
	for (uint32 g = 0u; g < 6u; ++g)
	{
		EXPECT_TRUE(std::equal(batch.Buffers[g].begin(), batch.Buffers[g].end(), file.begin() + 64 * g))
			<< "the inner read group " << g;
	}
	EXPECT_TRUE(sink.Get().empty()) << "the outer sink hears nothing until the fake releases a group";
	EXPECT_EQ(outer.GetPendingGroupCount(), 6u);
	EXPECT_EQ(outer.CompleteAll(), 6u);
	EXPECT_EQ(sink.Get().size(), 6u);
	for (const CRecordingSink::SReport& report : sink.Get())
	{
		EXPECT_FALSE(report.Status.bFailed);
	}
	EXPECT_EQ(outer.ViolationCount(), 0u);
	outer.CloseFile(handle);
	EXPECT_EQ(inner.GetStats().FilesOpen, 0u);
}

TEST(FakeIoBackend, AWriteIntoAFreedHeapBlockIsAViolationAndWritesNothing)
{
	CFakeIoBackend backend(ManualDesc(17u));   // live tracking on before the blocks are allocated
	assets::CAssetHeap heap;
	assets::SAssetHeapBlock live = heap.Allocate(64u, 16u, assets::SAssetHeapTag { assets::EAssetHeapClass::Test });
	assets::SAssetHeapBlock freed = heap.Allocate(64u, 16u, assets::SAssetHeapTag { assets::EAssetHeapClass::Test });
	ASSERT_TRUE(live.IsValid() && freed.IsValid());
	backend.AddFile("/f", Pattern(128u, 2u));
	const HIoFile file = backend.OpenFile("/f");
	std::vector<SIoRead> reads(2u);
	for (uint32 i = 0u; i < 2u; ++i)
	{
		reads[i].File = file;
		reads[i].Offset = 64u * i;
		reads[i].Size = 64u;
		reads[i].RawSize = 64u;
	}
	reads[0].Memory = live.GetData();
	reads[1].Memory = freed.GetData();
	const std::vector<uint32> groupEnds { 1u, 2u };
	CRecordingSink sink;
	backend.Issue(reads, groupEnds, platform::EIoPriority::Normal, sink);
	freed.Reset();   // the owner freed a destination before its group reported: a bug the fake must catch

	backend.CompleteAll();
	EXPECT_EQ(backend.ViolationCount(), 1u);
	const std::vector<uint8> expected = Pattern(128u, 2u);
	EXPECT_TRUE(std::equal(live.GetBytes().begin(), live.GetBytes().end(), expected.begin()));
}

TEST(FakeIoBackend, TheHeapGivesEveryLiveBlockItsOwnSerial)
{
	CFakeIoBackend backend(ManualDesc(19u));   // enables live tracking
	assets::CAssetHeap heap;
	assets::SAssetHeapBlock a = heap.Allocate(64u, 16u, assets::SAssetHeapTag { assets::EAssetHeapClass::Test });
	assets::SAssetHeapBlock b = heap.Allocate(64u, 16u, assets::SAssetHeapTag { assets::EAssetHeapClass::Test });
	ASSERT_TRUE(a.IsValid() && b.IsValid());
	const uint64 serialA = assets::CAssetHeap::GetLiveSerial(a.GetData(), 64u);
	const uint64 serialB = assets::CAssetHeap::GetLiveSerial(b.GetData(), 64u);
	EXPECT_NE(serialA, 0u);
	EXPECT_NE(serialB, 0u);
	EXPECT_NE(serialA, serialB);
	EXPECT_EQ(assets::CAssetHeap::GetLiveSerial(static_cast<uint8*>(a.GetData()) + 16, 48u), serialA)
		<< "a range inside";
	EXPECT_EQ(assets::CAssetHeap::GetLiveSerial(a.GetData(), 65u), 0u) << "past the block's end";
	EXPECT_TRUE(assets::CAssetHeap::IsLiveRange(a.GetData(), 64u));
	const void* address = a.GetData();
	a.Reset();
	EXPECT_EQ(assets::CAssetHeap::GetLiveSerial(address, 64u), 0u);
	EXPECT_FALSE(assets::CAssetHeap::IsLiveRange(address, 64u));
}

// The bug the serial exists for: the owner frees a destination early and the heap hands its address to a new block before
// the group reports. A liveness check by address alone would see a live block there and write into its new owner.
TEST(FakeIoBackend, ADestinationFreedAndHandedOutAgainIsStillAViolationAndWritesNothing)
{
	CFakeIoBackend backend(ManualDesc(23u));
	assets::CAssetHeap heap;
	const assets::SAssetHeapTag tag { assets::EAssetHeapClass::Test };
	assets::SAssetHeapBlock first = heap.Allocate(64u, 16u, tag);
	ASSERT_TRUE(first.IsValid());
	backend.AddFile("/f", Pattern(64u, 4u));
	const HIoFile file = backend.OpenFile("/f");
	SIoRead read;
	read.File = file;
	read.Size = 64u;
	read.RawSize = 64u;
	read.Memory = first.GetData();
	const std::vector<uint32> groupEnds { 1u };
	CRecordingSink sink;
	backend.Issue(std::span<const SIoRead>(&read, 1u), groupEnds, platform::EIoPriority::Normal, sink);
	void* const address = first.GetData();
	first.Reset();

	// Allocate blocks of the same size until the heap reuses the address (the CRT usually does at once).
	std::vector<assets::SAssetHeapBlock> blocks;
	assets::SAssetHeapBlock* reused = nullptr;
	for (uint32 i = 0u; i < 4096u && reused == nullptr; ++i)
	{
		assets::SAssetHeapBlock& block = blocks.emplace_back(heap.Allocate(64u, 16u, tag));
		ASSERT_TRUE(block.IsValid());
		std::memset(block.GetData(), 0xAB, 64u);
		if (block.GetData() == address)
		{
			reused = &block;
		}
	}
	if (reused == nullptr)
	{
		GTEST_SKIP() << "the heap did not hand the freed address out again in 4096 allocations";
	}
	ASSERT_TRUE(assets::CAssetHeap::IsLiveRange(address, 64u)) << "by address alone, the destination looks live";

	backend.CompleteAll();
	EXPECT_EQ(backend.ViolationCount(), 1u);
	EXPECT_EQ(std::vector<uint8>(reused->GetBytes().begin(), reused->GetBytes().end()), std::vector<uint8>(64u, 0xABu))
		<< "the new owner's bytes are untouched";
	ASSERT_EQ(sink.Get().size(), 1u);
	EXPECT_TRUE(sink.Get()[0].Status.bFailed);
}

// A destination stays the issuer's until its group reported, cancelled or failing alike: freeing it earlier is the bug
// even when nothing lands in it here, since DirectStorage may still write into a cancelled or failing read.
TEST(FakeIoBackend, ADestinationFreedBeforeACancelledOrFailingReadReportsIsAViolation)
{
	CFakeIoBackend::SDesc desc = ManualDesc(29u);
	desc.bCancelledReadsMayLand = false;
	CFakeIoBackend backend(desc);
	assets::CAssetHeap heap;
	const assets::SAssetHeapTag tag { assets::EAssetHeapClass::Test };
	backend.AddFile("/f", Pattern(64u * 3u, 5u));
	const HIoFile file = backend.OpenFile("/f");
	backend.SetFaultHook([] (const CFakeIoBackend::SReadInfo& Read)
	{
		return CFakeIoBackend::SReadFault { 0.0, Read.Group == 1u };
	});
	std::vector<assets::SAssetHeapBlock> blocks;
	std::vector<SIoRead> reads(3u);
	std::vector<uint32> groupEnds;
	for (uint32 g = 0u; g < 3u; ++g)
	{
		blocks.push_back(heap.Allocate(64u, 16u, tag));
		ASSERT_TRUE(blocks.back().IsValid());
		reads[g].File = file;
		reads[g].Offset = 64u * g;
		reads[g].Size = 64u;
		reads[g].RawSize = 64u;
		reads[g].Memory = blocks.back().GetData();
		reads[g].CancelTag = 100u + g;
		groupEnds.push_back(g + 1u);
	}
	CRecordingSink sink;
	backend.Issue(reads, groupEnds, platform::EIoPriority::Normal, sink);
	backend.Cancel(~0ull, 100u);   // group 0: cancelled, and (bCancelledReadsMayLand false) it will not land
	blocks[0].Reset();             // freed before the cancelled group reported
	blocks[1].Reset();             // freed before the failing group reported
	EXPECT_EQ(backend.ViolationCount(), 0u) << "nothing is counted before the reports";

	backend.CompleteAll();
	EXPECT_EQ(backend.ViolationCount(), 2u);
	const std::vector<CRecordingSink::SReport> reports = sink.Get();
	ASSERT_EQ(reports.size(), 3u);
	for (const CRecordingSink::SReport& report : reports)
	{
		EXPECT_EQ(report.Status.bFailed, report.Status.Group != 2u) << "group " << report.Status.Group;
	}
}


namespace
{
// An inner backend that breaks the "each group exactly once" contract on purpose: inside Issue it reports Script, one
// status per call, for the batch it returns; the test may report more through LastSink afterwards.
class CScriptedInnerBackend final : public platform::IIoBackend
{
public:
	std::vector<SIoGroupStatus> Script;
	platform::IIoCompletionSink* LastSink = nullptr;
	uint64 LastBatch = 0u;

	[[nodiscard]] virtual FStringView GetName () const noexcept override { return "Scripted"; }
	virtual HIoFile OpenFile (FStringView /*Path*/, FString* /*OutError*/) override { return HIoFile { 1u }; }
	virtual void CloseFile (HIoFile /*File*/) override {}
	virtual void AttachGpuDevice (void* /*NativeDevice*/) override {}

	virtual HIoBatch Issue (
		std::span<const SIoRead> /*Reads*/,
		std::span<const uint32> /*GroupEnds*/,
		platform::EIoPriority /*Priority*/,
		platform::IIoCompletionSink& Sink) override
	{
		LastSink = &Sink;
		LastBatch = 40u + (++Batches);
		for (const SIoGroupStatus& status : Script)
		{
			Sink.OnGroupsComplete(HIoBatch { LastBatch }, std::span<const SIoGroupStatus>(&status, 1u));
		}
		return HIoBatch { LastBatch };
	}

	virtual void Cancel (uint64 /*TagMask*/, uint64 /*TagValue*/) override {}
	virtual bool GetGpuFence (HIoBatch /*Batch*/, platform::SNativeFence& /*Out*/) const override { return false; }
	[[nodiscard]] virtual platform::SIoBackendStats GetStats () const override { return {}; }

private:
	uint64 Batches = 0u;
};
}


TEST(FakeIoBackend, AWrappedBackendThatReportsAGroupTwiceAnUnknownGroupOrAnUnknownBatchIsAViolation)
{
	CScriptedInnerBackend inner;
	inner.Script = { SIoGroupStatus { 0u }, SIoGroupStatus { 1u }, SIoGroupStatus { 0u }, SIoGroupStatus { 7u } };
	CFakeIoBackend outer(ManualDesc(31u));
	outer.DisableLivenessCheckForPlainMemory();
	outer.SetInner(&inner);
	const HIoFile file = outer.OpenFile("/inner");
	ASSERT_TRUE(file.IsValid());
	SBatch batch = MakeBatch(file, 2u);
	CRecordingSink sink;
	outer.Issue(batch.Reads, batch.GroupEnds, platform::EIoPriority::Normal, sink);
	EXPECT_EQ(outer.ViolationCount(), 2u) << "group 0 twice, and group 7 of a two-group batch";

	EXPECT_EQ(outer.CompleteAll(), 2u);
	EXPECT_EQ(sink.Get().size(), 2u) << "the outer sink still hears each group once";
	// After the outer report: a late status for a group the caller owns again, and one for a batch never returned.
	ASSERT_NE(inner.LastSink, nullptr);
	const SIoGroupStatus late { 1u };
	inner.LastSink->OnGroupsComplete(HIoBatch { inner.LastBatch }, std::span<const SIoGroupStatus>(&late, 1u));
	EXPECT_EQ(outer.ViolationCount(), 3u);
	inner.LastSink->OnGroupsComplete(HIoBatch { 999u }, std::span<const SIoGroupStatus>(&late, 1u));
	EXPECT_EQ(outer.ViolationCount(), 4u) << "a batch the inner backend never returned";
	EXPECT_EQ(sink.Get().size(), 2u);
}


// ---------------- GPU writes (M8 decisions 3, 9, 17; piece S0b) ----------------


namespace
{
// Records every report with whether the batch's fence had been reached when it arrived (the fake's GPU-batch contract).
class CFenceCheckingSink final : public platform::IIoCompletionSink
{
public:
	explicit CFenceCheckingSink (const CFakeIoBackend& InBackend) noexcept
		: Backend(InBackend)
	{}


	struct SReport
	{
		uint64 Batch = 0u;
		SIoGroupStatus Status;
		bool bHasFence = false;
		bool bFenceReached = false;
	};


	virtual void OnGroupsComplete (HIoBatch Batch, std::span<const SIoGroupStatus> Groups) override
	{
		platform::SNativeFence fence;
		const bool bHasFence = Backend.GetGpuFence(Batch, fence);
		const bool bReached = bHasFence && GetFakeFenceCompletedValue(fence) >= fence.Value;
		const std::lock_guard lock(Mutex);
		for (const SIoGroupStatus& status : Groups)
		{
			Reports.push_back(SReport { Batch.Value, status, bHasFence, bReached });
		}
	}

	[[nodiscard]] std::vector<SReport> Get () const
	{
		const std::lock_guard lock(Mutex);
		return Reports;
	}

private:
	const CFakeIoBackend& Backend;
	mutable std::mutex Mutex;
	std::vector<SReport> Reports;
};


std::vector<uint8> MakeTight (uint32 Width, uint32 Height, uint8 Seed)
{
	return Pattern(Width * Height * 4u, Seed);
}


// A texture's chunks as the Texture builder lays them out (assets::PlanTextureChunks, WriteTextureChunk), the tight mips
// they hold, and one GPU write per chunk into Destination.
struct SGpuTextureWrites
{
	assets::STexturePlan Plan;
	std::vector<std::vector<uint8>> Mips;
	std::vector<std::vector<uint8>> Chunks;
	std::vector<SIoRead> Writes;

	SGpuTextureWrites (uint32 Width, uint32 Height, CFakeGpuTexture& Destination, uint8 Seed = 3u)
	{
		EXPECT_TRUE(assets::PlanTextureChunks(Width, Height, assets::ComputeTextureMipCount(Width, Height), Plan));
		for (uint32 mip = 0u; mip < Plan.MipCount; ++mip)
		{
			Mips.push_back(MakeTight(Plan.Mips[mip].Width, Plan.Mips[mip].Height, static_cast<uint8>(Seed + mip)));
		}
		Chunks.resize(Plan.Chunks.size());
		for (size_t i = 0u; i < Plan.Chunks.size(); ++i)
		{
			const assets::STextureChunk& chunk = Plan.Chunks[i];
			EXPECT_TRUE(assets::WriteTextureChunk(Plan, chunk, Mips, Chunks[i]));
			SIoRead write;
			write.SourceMemory = Chunks[i].data();
			write.Size = static_cast<uint32>(chunk.RawSize);
			write.RawSize = write.Size;
			write.NativeResource = Destination.GetNative();
			write.FirstSubresource = static_cast<uint16>(chunk.Mip);
			write.SubresourceCount = static_cast<uint16>(chunk.MipCount);
			if (chunk.Kind == assets::ETextureChunkKind::Band)
			{
				write.RegionTop = chunk.FirstRow;
				write.RegionBottom = chunk.FirstRow + chunk.RowCount;
			}
			write.CancelTag = (uint64 { 1u } << 32u) | (200u + static_cast<uint32>(i));
			Writes.push_back(write);
		}
	}
};
}


// A memory-source GPU write of a texture's chunks (own mips and the Tail) copies each into its subresources in footprint
// layout - every mip reads back as its tight rows - and the GPU batch is reported only once its fence reached its value.
TEST(FakeIoBackend, AMemorySourceWriteOfAMipChainLandsInItsSubresourcesAndReportsAfterItsFence)
{
	CFakeIoBackend::SDesc desc;
	desc.Seed = 41u;
	desc.MaxDelayMs = 2.0;
	CFakeIoBackend backend(desc);
	backend.DisableLivenessCheckForPlainMemory();
	int device = 0;
	backend.AttachGpuDevice(&device);
	CFakeGpuTexture texture(300u, 200u, assets::ComputeTextureMipCount(300u, 200u));
	const SGpuTextureWrites writes(300u, 200u, texture);
	ASSERT_GE(writes.Plan.Chunks.size(), 3u) << "two own mips and the tail";
	const std::vector<uint32> groupEnds { static_cast<uint32>(writes.Writes.size()) };
	CFenceCheckingSink sink(backend);
	const HIoBatch batch = backend.Issue(writes.Writes, groupEnds, platform::EIoPriority::Normal, sink);
	ASSERT_TRUE(backend.WaitUntilAllReported(10.0));
	const std::vector<CFenceCheckingSink::SReport> reports = sink.Get();
	ASSERT_EQ(reports.size(), 1u);
	EXPECT_FALSE(reports[0].Status.bFailed);
	EXPECT_TRUE(reports[0].bHasFence) << "a GPU batch has a fence";
	EXPECT_TRUE(reports[0].bFenceReached) << "reported only once its fence reached the batch's value";
	for (uint32 mip = 0u; mip < texture.MipCount; ++mip)
	{
		EXPECT_TRUE(texture.ReadTight(mip) == writes.Mips[mip]) << "mip " << mip;
	}
	EXPECT_EQ(texture.WritesLanded, writes.Writes.size());
	platform::SNativeFence fence;
	ASSERT_TRUE(backend.GetGpuFence(batch, fence));
	EXPECT_EQ(fence.Value, 1u);
	EXPECT_FALSE(backend.GetGpuFence(HIoBatch { batch.Value + 100u }, fence)) << "no such batch";
	EXPECT_EQ(backend.ViolationCount(), 0u);
}

// A band (RegionTop / RegionBottom of one subresource) fills those rows alone; a band of the wrong size fails its group,
// unrefused.
TEST(FakeIoBackend, ABandWriteFillsItsRowsAloneAndAWrongSizeFailsWithoutTheRefusalFlag)
{
	CFakeIoBackend backend(ManualDesc(43u));
	backend.DisableLivenessCheckForPlainMemory();
	int device = 0;
	backend.AttachGpuDevice(&device);
	CFakeGpuTexture texture(16u, 8u, 1u);
	const assets::STextureFootprint& footprint = texture.Footprints[0];
	ASSERT_EQ(footprint.RowPitch, 256u);
	const std::vector<uint8> band =
		Pattern(static_cast<uint32>(assets::GetTextureRowsBytes(footprint.RowPitch, footprint.RowBytes, 3u)), 9u);
	SIoRead write;
	write.SourceMemory = band.data();
	write.Size = static_cast<uint32>(band.size());
	write.RawSize = write.Size;
	write.NativeResource = texture.GetNative();
	write.SubresourceCount = 1u;
	write.RegionTop = 2u;
	write.RegionBottom = 5u;
	SIoRead wrong = write;
	wrong.Size -= 4u;
	wrong.RawSize = wrong.Size;
	const std::vector<SIoRead> writes { write, wrong };
	const std::vector<uint32> groupEnds { 1u, 2u };
	CRecordingSink sink;
	backend.Issue(writes, groupEnds, platform::EIoPriority::High, sink);
	EXPECT_EQ(backend.CompleteAll(), 1u) << "a GPU batch completes whole";
	const std::vector<CRecordingSink::SReport> reports = sink.Get();
	ASSERT_EQ(reports.size(), 2u);
	EXPECT_EQ(reports[0].Status.Group, 0u) << "in group order";
	EXPECT_FALSE(reports[0].Status.bFailed);
	EXPECT_TRUE(reports[1].Status.bFailed);
	EXPECT_FALSE(reports[1].Status.bRefused) << "a write of the wrong size fails; the backend does not refuse it";
	const std::vector<uint8> tight = texture.ReadTight(0u);
	for (uint32 row = 0u; row < 8u; ++row)
	{
		for (uint32 x = 0u; x < footprint.RowBytes; ++x)
		{
			const uint8 expected = row >= 2u && row < 5u ? band[(row - 2u) * footprint.RowPitch + x] : 0u;
			ASSERT_EQ(tight[row * footprint.RowBytes + x], expected) << "row " << row << " byte " << x;
		}
	}
}

// A GPU batch completes whole - its groups reported together, in group order, after its fence - while batches complete
// in an order that is a pure function of the seed, not issue order.
TEST(FakeIoBackend, GpuBatchesCompleteWholeInGroupOrderAfterTheirFenceInASeededOrder)
{
	const auto run = [] (uint64 Seed)
	{
		CFakeIoBackend backend(ManualDesc(Seed));
		backend.DisableLivenessCheckForPlainMemory();
		int device = 0;
		backend.AttachGpuDevice(&device);
		std::vector<std::unique_ptr<CFakeGpuTexture>> textures;
		std::vector<std::vector<uint8>> sources;
		CFenceCheckingSink sink(backend);
		for (uint32 b = 0u; b < 12u; ++b)
		{
			std::vector<SIoRead> writes;
			for (uint32 g = 0u; g < 3u; ++g)
			{
				textures.push_back(std::make_unique<CFakeGpuTexture>(4u, 4u, 1u));
				sources.push_back(Pattern(
					static_cast<uint32>(textures.back()->Subresources[0].size()), static_cast<uint8>(b * 3u + g)));
				SIoRead write;
				write.SourceMemory = sources.back().data();
				write.Size = static_cast<uint32>(sources.back().size());
				write.RawSize = write.Size;
				write.NativeResource = textures.back()->GetNative();
				write.SubresourceCount = 1u;
				writes.push_back(write);
			}
			const std::vector<uint32> groupEnds { 1u, 2u, 3u };
			backend.Issue(writes, groupEnds, platform::EIoPriority::Normal, sink);
		}
		EXPECT_EQ(backend.CompleteAll(), 12u) << "one completion per batch";
		const std::vector<CFenceCheckingSink::SReport> reports = sink.Get();
		EXPECT_EQ(reports.size(), 36u);
		std::vector<uint64> batches;
		for (size_t i = 0u; i < reports.size(); ++i)
		{
			EXPECT_TRUE(reports[i].bFenceReached) << "report " << i;
			EXPECT_FALSE(reports[i].Status.bFailed);
			EXPECT_EQ(reports[i].Status.Group, i % 3u) << "a batch's groups together, in group order";
			EXPECT_EQ(reports[i].Batch, reports[i - i % 3u].Batch);
			if (i % 3u == 0u)
			{
				batches.push_back(reports[i].Batch);
			}
		}
		for (size_t i = 0u; i < textures.size(); ++i)
		{
			EXPECT_TRUE(textures[i]->Subresources[0] == sources[i]) << "texture " << i;
		}
		return batches;
	};
	const std::vector<uint64> first = run(51u);
	EXPECT_EQ(run(51u), first) << "a pure function of the seed";
	std::vector<uint64> inIssueOrder = first;
	std::sort(inIssueOrder.begin(), inIssueOrder.end());
	EXPECT_NE(first, inIssueOrder) << "not issue order";
	EXPECT_NE(run(52u), first) << "another seed, another order";
}

// Decision 17: a GPU write the backend never accepts fails its group alone with bRefused - no device attached, a buffer
// write into a texture (M9a: a buffer write into a buffer lands, FakeIoBackend's buffer cases), a file source, a write larger
// than GetMaxReadBytes() (never split), a backend codec - and the others of its batch land.
TEST(FakeIoBackend, AGpuWriteTheBackendNeverAcceptsFailsItsGroupAloneRefused)
{
	CFakeIoBackend::SDesc desc = ManualDesc(47u);
	desc.MaxReadBytes = 4096u;
	CFakeIoBackend backend(desc);
	backend.DisableLivenessCheckForPlainMemory();
	backend.AddFile("/f", Pattern(4096u, 1u));
	const HIoFile file = backend.OpenFile("/f");
	CFakeGpuTexture tiny(4u, 4u, 1u);
	CFakeGpuTexture big(64u, 64u, 1u);
	const std::vector<uint8> tinySource = Pattern(static_cast<uint32>(tiny.Subresources[0].size()), 5u);
	const std::vector<uint8> bigSource = Pattern(static_cast<uint32>(big.Subresources[0].size()), 6u);
	ASSERT_GT(bigSource.size(), 4096u);
	SIoRead good;
	good.SourceMemory = tinySource.data();
	good.Size = static_cast<uint32>(tinySource.size());
	good.RawSize = good.Size;
	good.NativeResource = tiny.GetNative();
	good.SubresourceCount = 1u;
	SIoRead buffer = good;
	buffer.SubresourceCount = 0u;
	buffer.BufferOffset = 256u;
	SIoRead fileSource = good;
	fileSource.SourceMemory = nullptr;
	fileSource.File = file;
	SIoRead tooLarge = good;
	tooLarge.SourceMemory = bigSource.data();
	tooLarge.Size = static_cast<uint32>(bigSource.size());
	tooLarge.RawSize = tooLarge.Size;
	tooLarge.NativeResource = big.GetNative();
	SIoRead codec = good;
	codec.Codec = platform::EIoCodec::GDeflate;
	const std::vector<SIoRead> writes { good, buffer, fileSource, tooLarge, codec };
	const std::vector<uint32> groupEnds { 1u, 2u, 3u, 4u, 5u };

	{
		CRecordingSink sink;
		backend.Issue(writes, groupEnds, platform::EIoPriority::Normal, sink);
		backend.CompleteAll();
		const std::vector<CRecordingSink::SReport> reports = sink.Get();
		ASSERT_EQ(reports.size(), 5u);
		for (const CRecordingSink::SReport& report : reports)
		{
			EXPECT_TRUE(report.Status.bFailed)
				<< "no device attached: every one refused, group " << report.Status.Group;
			EXPECT_TRUE(report.Status.bRefused) << "group " << report.Status.Group;
		}
		EXPECT_EQ(tiny.WritesLanded, 0u);
	}

	int device = 0;
	backend.AttachGpuDevice(&device);
	CRecordingSink sink;
	backend.Issue(writes, groupEnds, platform::EIoPriority::Normal, sink);
	backend.CompleteAll();
	const std::vector<CRecordingSink::SReport> reports = sink.Get();
	ASSERT_EQ(reports.size(), 5u);
	for (const CRecordingSink::SReport& report : reports)
	{
		const bool bGood = report.Status.Group == 0u;
		EXPECT_EQ(report.Status.bFailed, !bGood) << "group " << report.Status.Group;
		EXPECT_EQ(report.Status.bRefused, !bGood) << "group " << report.Status.Group;
		if (!bGood)
		{
			EXPECT_EQ(report.Status.FirstFailure, report.Status.Group) << "the refused write";
		}
	}
	EXPECT_TRUE(tiny.Subresources[0] == tinySource);
	EXPECT_EQ(big.WritesLanded, 0u);
}

// A GPU write's source belongs to the issuer until its group reports: freeing it earlier is a violation that writes
// nothing; a cancelled write fails its group, its source still checked live at the report.
TEST(FakeIoBackend, AGpuWritesSourceFreedBeforeItsReportIsAViolationAndACancelFailsItsGroup)
{
	CFakeIoBackend backend(ManualDesc(53u));   // live tracking on before the blocks are allocated
	int device = 0;
	backend.AttachGpuDevice(&device);
	assets::CAssetHeap heap;
	CFakeGpuTexture kept(4u, 4u, 1u);
	CFakeGpuTexture freedTexture(4u, 4u, 1u);
	CFakeGpuTexture cancelled(4u, 4u, 1u);
	const uint32 bytes = static_cast<uint32>(kept.Subresources[0].size());
	assets::SAssetHeapBlock keptSource =
		heap.Allocate(bytes, 16u, assets::SAssetHeapTag { assets::EAssetHeapClass::Test });
	assets::SAssetHeapBlock freedSource =
		heap.Allocate(bytes, 16u, assets::SAssetHeapTag { assets::EAssetHeapClass::Test });
	assets::SAssetHeapBlock cancelledSource =
		heap.Allocate(bytes, 16u, assets::SAssetHeapTag { assets::EAssetHeapClass::Test });
	ASSERT_TRUE(keptSource.IsValid() && freedSource.IsValid() && cancelledSource.IsValid());
	const std::vector<uint8> pattern = Pattern(bytes, 8u);
	std::memcpy(keptSource.GetData(), pattern.data(), bytes);
	std::memcpy(freedSource.GetData(), pattern.data(), bytes);
	std::memcpy(cancelledSource.GetData(), pattern.data(), bytes);
	std::vector<SIoRead> writes(3u);
	CFakeGpuTexture* const textures[] = { &kept, &freedTexture, &cancelled };
	const void* const sources[] = { keptSource.GetData(), freedSource.GetData(), cancelledSource.GetData() };
	for (uint32 i = 0u; i < 3u; ++i)
	{
		writes[i].SourceMemory = sources[i];
		writes[i].Size = bytes;
		writes[i].RawSize = bytes;
		writes[i].NativeResource = textures[i]->GetNative();
		writes[i].SubresourceCount = 1u;
		writes[i].CancelTag = (uint64 { 2u } << 32u) | (300u + i);
	}
	const std::vector<uint32> groupEnds { 1u, 2u, 3u };
	CRecordingSink sink;
	backend.Issue(writes, groupEnds, platform::EIoPriority::Normal, sink);
	freedSource.Reset();   // the issuer freed a source before its group reported
	backend.Cancel(~0ull, writes[2].CancelTag);
	backend.CompleteAll();
	EXPECT_EQ(backend.ViolationCount(), 1u) << "the freed source, once";
	const std::vector<CRecordingSink::SReport> reports = sink.Get();
	ASSERT_EQ(reports.size(), 3u);
	EXPECT_FALSE(reports[0].Status.bFailed);
	EXPECT_TRUE(reports[1].Status.bFailed) << "nothing written from a freed source";
	EXPECT_FALSE(reports[1].Status.bCancelled) << "no cancel reached it";
	EXPECT_TRUE(reports[2].Status.bFailed) << "cancelled";
	EXPECT_FALSE(reports[2].Status.bRefused);
	EXPECT_TRUE(reports[2].Status.bCancelled) << "a cancel alone failed it: the same write issued again may land";
	EXPECT_TRUE(kept.Subresources[0] == pattern);
	EXPECT_EQ(freedTexture.WritesLanded, 0u);
}

// A batch that mixes a read into memory with a GPU write is no GPU batch: a wrapping fake hands it to its inner backend
// whole, whose statuses decide every group, the GPU write's included, and the fake lands none of its GPU writes itself
// (the inner here has no device, so it refuses the write, as CBlockingIoBackend refuses every one).
TEST(FakeIoBackend, AWrappedMixedBatchsGpuWriteIsTheInnerBackendsAndLandsNothingInTheFake)
{
	CFakeIoBackend inner;   // scheduled, no delay, no device attached
	inner.DisableLivenessCheckForPlainMemory();
	const std::vector<uint8> file = Pattern(64u, 9u);
	inner.AddFile("/inner", file);
	CFakeIoBackend outer(ManualDesc(53u));
	outer.DisableLivenessCheckForPlainMemory();
	int device = 0;
	outer.AttachGpuDevice(&device);   // the fake itself would accept the write
	outer.SetInner(&inner);
	const HIoFile handle = outer.OpenFile("/inner");
	ASSERT_TRUE(handle.IsValid());
	SBatch batch = MakeBatch(handle, 1u);   // group 0: a read into memory
	CFakeGpuTexture texture(4u, 4u, 1u);
	const std::vector<uint8> source = Pattern(static_cast<uint32>(texture.Subresources[0].size()), 5u);
	SIoRead write;   // group 1: a memory-source GPU write
	write.SourceMemory = source.data();
	write.Size = static_cast<uint32>(source.size());
	write.RawSize = write.Size;
	write.NativeResource = texture.GetNative();
	write.SubresourceCount = 1u;
	batch.Reads.push_back(write);
	batch.GroupEnds.push_back(2u);
	CRecordingSink sink;
	const HIoBatch issued = outer.Issue(batch.Reads, batch.GroupEnds, platform::EIoPriority::Normal, sink);
	ASSERT_TRUE(inner.WaitUntilAllReported(10.0));
	EXPECT_EQ(outer.CompleteAll(), 2u);
	const std::vector<CRecordingSink::SReport> reports = sink.Get();
	ASSERT_EQ(reports.size(), 2u);
	for (const CRecordingSink::SReport& report : reports)
	{
		EXPECT_EQ(report.Status.bFailed, report.Status.Group == 1u) << "group " << report.Status.Group;
		EXPECT_EQ(report.Status.bRefused, report.Status.Group == 1u)
			<< "the inner backend refused the GPU write: group " << report.Status.Group;
	}
	EXPECT_TRUE(batch.Buffers[0] == file) << "the inner read group 0";
	EXPECT_EQ(texture.WritesLanded, 0u) << "the fake lands no GPU write of a batch it handed on";
	platform::SNativeFence fence;
	EXPECT_FALSE(outer.GetGpuFence(issued, fence)) << "no GPU batch: no fence";
	EXPECT_EQ(outer.ViolationCount(), 0u);
	outer.CloseFile(handle);
}


// ---------------- Buffer writes (M9a decision 27; piece S0b) ----------------


namespace
{
// A memory-source buffer write of Source[Offset, Offset + Size) to Offset of Destination.
SIoRead MakeBufferWrite (
	CFakeGpuBuffer& Destination,
	const std::vector<uint8>& Source,
	uint64 Offset,
	uint32 Size,
	uint64 CancelTag = 0u)
{
	SIoRead write;
	write.SourceMemory = Source.data() + Offset;
	write.Size = Size;
	write.RawSize = Size;
	write.NativeResource = Destination.GetNative();
	write.BufferOffset = Offset;
	write.CancelTag = CancelTag;
	return write;
}
}


// A buffer write (SubresourceCount 0) copies its bytes to BufferOffset of its buffer: a stream split by its caller into
// writes at increasing offsets, all in one group, covers the buffer exactly, and the GPU batch - with a second buffer
// written whole in another group - is reported only once its fence reached its value, every byte landed.
TEST(FakeIoBackend, BufferWritesLandAtTheirOffsetsAndASplitStreamCoversItsBufferBeforeTheFence)
{
	CFakeIoBackend::SDesc desc;
	desc.Seed = 61u;
	desc.MaxDelayMs = 2.0;
	desc.MaxReadBytes = 400u;
	CFakeIoBackend backend(desc);
	backend.DisableLivenessCheckForPlainMemory();
	int device = 0;
	backend.AttachGpuDevice(&device);
	CFakeGpuBuffer split(1000u);
	CFakeGpuBuffer whole(256u);
	const std::vector<uint8> splitSource = Pattern(1000u, 3u);
	const std::vector<uint8> wholeSource = Pattern(256u, 7u);
	const std::vector<SIoRead> writes {
		MakeBufferWrite(split, splitSource, 0u, 400u), MakeBufferWrite(split, splitSource, 400u, 400u),
		MakeBufferWrite(split, splitSource, 800u, 200u), MakeBufferWrite(whole, wholeSource, 0u, 256u)
	};
	const std::vector<uint32> groupEnds { 3u, 4u };
	CFenceCheckingSink sink(backend);
	const HIoBatch batch = backend.Issue(writes, groupEnds, platform::EIoPriority::Normal, sink);
	ASSERT_TRUE(backend.WaitUntilAllReported(10.0));
	const std::vector<CFenceCheckingSink::SReport> reports = sink.Get();
	ASSERT_EQ(reports.size(), 2u);
	for (const CFenceCheckingSink::SReport& report : reports)
	{
		EXPECT_FALSE(report.Status.bFailed) << "group " << report.Status.Group;
		EXPECT_TRUE(report.bHasFence) << "a batch of buffer writes is a GPU batch";
		EXPECT_TRUE(report.bFenceReached) << "reported only once its fence reached the batch's value";
	}
	EXPECT_TRUE(split.Bytes == splitSource) << "the three writes cover the buffer exactly";
	EXPECT_EQ(split.WritesLanded, 3u);
	EXPECT_TRUE(whole.Bytes == wholeSource);
	EXPECT_EQ(whole.WritesLanded, 1u);
	platform::SNativeFence fence;
	EXPECT_TRUE(backend.GetGpuFence(batch, fence));
	EXPECT_EQ(backend.ViolationCount(), 0u);

	// A write skipped leaves its range as it was (zero): the coverage is the writes', nothing fills a gap.
	CFakeGpuBuffer gapped(1000u);
	const std::vector<SIoRead> partial { writes[0], writes[2] };
	std::vector<SIoRead> retargeted = partial;
	for (SIoRead& write : retargeted)
	{
		write.NativeResource = gapped.GetNative();
	}
	const std::vector<uint32> oneGroup { 2u };
	CFenceCheckingSink gapSink(backend);
	backend.Issue(retargeted, oneGroup, platform::EIoPriority::Normal, gapSink);
	ASSERT_TRUE(backend.WaitUntilAllReported(10.0));
	EXPECT_TRUE(std::equal(gapped.Bytes.begin(), gapped.Bytes.begin() + 400, splitSource.begin()));
	EXPECT_TRUE(
		std::all_of(gapped.Bytes.begin() + 400, gapped.Bytes.begin() + 800, [] (uint8 Byte) { return Byte == 0u; }));
	EXPECT_TRUE(std::equal(gapped.Bytes.begin() + 800, gapped.Bytes.end(), splitSource.begin() + 800));
}

// Decision 27: a buffer write the backend never accepts fails its group alone with bRefused - no device attached, a size
// of 0, an end past its buffer's, a texture given as a buffer, a buffer given as a texture, a file source, more than
// GetMaxReadBytes(), a backend codec - and its neighbours land, so one bad write poisons nothing after it.
TEST(FakeIoBackend, ABufferWriteTheBackendNeverAcceptsFailsItsGroupAloneRefused)
{
	CFakeIoBackend::SDesc desc = ManualDesc(67u);
	desc.MaxReadBytes = 512u;
	CFakeIoBackend backend(desc);
	backend.DisableLivenessCheckForPlainMemory();
	backend.AddFile("/f", Pattern(4096u, 1u));
	const HIoFile file = backend.OpenFile("/f");
	CFakeGpuBuffer buffer(600u);
	CFakeGpuBuffer good(128u);
	CFakeGpuTexture texture(4u, 4u, 1u);
	const std::vector<uint8> source = Pattern(600u, 11u);
	SIoRead valid = MakeBufferWrite(good, source, 0u, 128u);
	SIoRead empty = MakeBufferWrite(buffer, source, 0u, 0u);
	SIoRead pastTheEnd = MakeBufferWrite(buffer, source, 500u, 100u);
	pastTheEnd.BufferOffset = 520u;
	SIoRead intoATexture = MakeBufferWrite(buffer, source, 0u, 64u);
	intoATexture.NativeResource = texture.GetNative();
	SIoRead asATexture = MakeBufferWrite(buffer, source, 0u, static_cast<uint32>(texture.Subresources[0].size()));
	asATexture.SubresourceCount = 1u;
	SIoRead fileSource = MakeBufferWrite(buffer, source, 0u, 64u);
	fileSource.SourceMemory = nullptr;
	fileSource.File = file;
	SIoRead tooLarge = MakeBufferWrite(buffer, source, 0u, 600u);
	SIoRead codec = MakeBufferWrite(buffer, source, 0u, 64u);
	codec.Codec = platform::EIoCodec::GDeflate;
	const std::vector<SIoRead> writes {
		valid, empty, pastTheEnd, intoATexture, asATexture, fileSource, tooLarge, codec, valid
	};
	std::vector<uint32> groupEnds;
	for (uint32 g = 1u; g <= writes.size(); ++g)
	{
		groupEnds.push_back(g);
	}

	{
		CRecordingSink sink;
		backend.Issue(writes, groupEnds, platform::EIoPriority::Normal, sink);
		backend.CompleteAll();
		const std::vector<CRecordingSink::SReport> reports = sink.Get();
		ASSERT_EQ(reports.size(), writes.size());
		for (const CRecordingSink::SReport& report : reports)
		{
			EXPECT_TRUE(report.Status.bFailed && report.Status.bRefused)
				<< "no device attached: every one refused, group " << report.Status.Group;
		}
		EXPECT_EQ(good.WritesLanded, 0u);
	}

	int device = 0;
	backend.AttachGpuDevice(&device);
	CRecordingSink sink;
	backend.Issue(writes, groupEnds, platform::EIoPriority::Normal, sink);
	EXPECT_EQ(backend.CompleteAll(), 1u) << "a GPU batch completes whole";
	const std::vector<CRecordingSink::SReport> reports = sink.Get();
	ASSERT_EQ(reports.size(), writes.size());
	for (const CRecordingSink::SReport& report : reports)
	{
		const bool bGood = report.Status.Group == 0u || report.Status.Group + 1u == writes.size();
		EXPECT_EQ(report.Status.bFailed, !bGood) << "group " << report.Status.Group;
		EXPECT_EQ(report.Status.bRefused, !bGood) << "group " << report.Status.Group;
		EXPECT_FALSE(report.Status.bCancelled) << "group " << report.Status.Group;
	}
	EXPECT_EQ(good.WritesLanded, 2u) << "the valid writes before and after the refused ones land";
	EXPECT_TRUE(std::equal(good.Bytes.begin(), good.Bytes.end(), source.begin()));
	EXPECT_EQ(buffer.WritesLanded, 0u) << "no refused write lands";
	EXPECT_TRUE(std::all_of(buffer.Bytes.begin(), buffer.Bytes.end(), [] (uint8 Byte) { return Byte == 0u; }));
	EXPECT_EQ(texture.WritesLanded, 0u);
	backend.CloseFile(file);
}

// A batch that mixes texture and buffer writes is one GPU batch: it completes whole - its groups in group order, after its
// fence - and batches of them complete in an order that is a pure function of the seed, not issue order; a buffer write's
// source freed before its report is a violation that lands nothing, and a cancel fails its group with bCancelled.
TEST(FakeIoBackend, MixedTextureAndBufferBatchesCompleteWholeInASeededOrderAndKeepTheirSourcesChecked)
{
	const auto run = [] (uint64 Seed)
	{
		CFakeIoBackend backend(ManualDesc(Seed));
		backend.DisableLivenessCheckForPlainMemory();
		int device = 0;
		backend.AttachGpuDevice(&device);
		std::vector<std::unique_ptr<CFakeGpuTexture>> textures;
		std::vector<std::unique_ptr<CFakeGpuBuffer>> buffers;
		std::vector<std::vector<uint8>> sources;
		CFenceCheckingSink sink(backend);
		for (uint32 b = 0u; b < 12u; ++b)
		{
			textures.push_back(std::make_unique<CFakeGpuTexture>(4u, 4u, 1u));
			buffers.push_back(std::make_unique<CFakeGpuBuffer>(96u));
			sources.push_back(
				Pattern(static_cast<uint32>(textures.back()->Subresources[0].size()), static_cast<uint8>(b * 2u)));
			SIoRead textureWrite;
			textureWrite.SourceMemory = sources.back().data();
			textureWrite.Size = static_cast<uint32>(sources.back().size());
			textureWrite.RawSize = textureWrite.Size;
			textureWrite.NativeResource = textures.back()->GetNative();
			textureWrite.SubresourceCount = 1u;
			sources.push_back(Pattern(96u, static_cast<uint8>(b * 2u + 1u)));
			const std::vector<SIoRead> writes {
				textureWrite, MakeBufferWrite(*buffers.back(), sources.back(), 0u, 96u)
			};
			const std::vector<uint32> groupEnds { 1u, 2u };
			backend.Issue(writes, groupEnds, platform::EIoPriority::Normal, sink);
		}
		EXPECT_EQ(backend.CompleteAll(), 12u) << "one completion per batch";
		const std::vector<CFenceCheckingSink::SReport> reports = sink.Get();
		EXPECT_EQ(reports.size(), 24u);
		std::vector<uint64> batches;
		for (size_t i = 0u; i < reports.size(); ++i)
		{
			EXPECT_TRUE(reports[i].bFenceReached) << "report " << i;
			EXPECT_FALSE(reports[i].Status.bFailed);
			EXPECT_EQ(reports[i].Status.Group, i % 2u) << "a batch's groups together, in group order";
			if (i % 2u == 0u)
			{
				batches.push_back(reports[i].Batch);
			}
		}
		for (size_t b = 0u; b < textures.size(); ++b)
		{
			EXPECT_TRUE(textures[b]->Subresources[0] == sources[2u * b]) << "texture " << b;
			EXPECT_TRUE(buffers[b]->Bytes == sources[2u * b + 1u]) << "buffer " << b;
		}
		return batches;
	};
	const std::vector<uint64> first = run(71u);
	EXPECT_EQ(run(71u), first) << "a pure function of the seed";
	std::vector<uint64> inIssueOrder = first;
	std::sort(inIssueOrder.begin(), inIssueOrder.end());
	EXPECT_NE(first, inIssueOrder) << "not issue order";
	EXPECT_NE(run(72u), first) << "another seed, another order";

	// Liveness and cancels, as for texture writes.
	CFakeIoBackend backend(ManualDesc(73u));   // live tracking on before the blocks are allocated
	int device = 0;
	backend.AttachGpuDevice(&device);
	assets::CAssetHeap heap;
	CFakeGpuBuffer kept(64u);
	CFakeGpuBuffer freed(64u);
	CFakeGpuBuffer cancelled(64u);
	assets::SAssetHeapBlock keptSource =
		heap.Allocate(64u, 16u, assets::SAssetHeapTag { assets::EAssetHeapClass::Test });
	assets::SAssetHeapBlock freedSource =
		heap.Allocate(64u, 16u, assets::SAssetHeapTag { assets::EAssetHeapClass::Test });
	assets::SAssetHeapBlock cancelledSource =
		heap.Allocate(64u, 16u, assets::SAssetHeapTag { assets::EAssetHeapClass::Test });
	ASSERT_TRUE(keptSource.IsValid() && freedSource.IsValid() && cancelledSource.IsValid());
	const std::vector<uint8> pattern = Pattern(64u, 13u);
	for (const assets::SAssetHeapBlock* block : { &keptSource, &freedSource, &cancelledSource })
	{
		std::memcpy(block->GetData(), pattern.data(), pattern.size());
	}
	std::vector<SIoRead> writes(3u);
	CFakeGpuBuffer* const destinations[] = { &kept, &freed, &cancelled };
	const void* const sources[] = { keptSource.GetData(), freedSource.GetData(), cancelledSource.GetData() };
	for (uint32 i = 0u; i < 3u; ++i)
	{
		writes[i].SourceMemory = sources[i];
		writes[i].Size = 64u;
		writes[i].RawSize = 64u;
		writes[i].NativeResource = destinations[i]->GetNative();
		writes[i].CancelTag = (uint64 { 3u } << 32u) | (400u + i);
	}
	const std::vector<uint32> groupEnds { 1u, 2u, 3u };
	CRecordingSink sink;
	backend.Issue(writes, groupEnds, platform::EIoPriority::Normal, sink);
	freedSource.Reset();   // the issuer freed a source before its group reported
	backend.Cancel(~0ull, writes[2].CancelTag);
	backend.CompleteAll();
	EXPECT_EQ(backend.ViolationCount(), 1u) << "the freed source, once";
	const std::vector<CRecordingSink::SReport> reports = sink.Get();
	ASSERT_EQ(reports.size(), 3u);
	EXPECT_FALSE(reports[0].Status.bFailed);
	EXPECT_TRUE(reports[1].Status.bFailed) << "nothing written from a freed source";
	EXPECT_TRUE(reports[2].Status.bFailed && reports[2].Status.bCancelled && !reports[2].Status.bRefused);
	EXPECT_TRUE(kept.Bytes == pattern);
	EXPECT_EQ(freed.WritesLanded, 0u);
}
