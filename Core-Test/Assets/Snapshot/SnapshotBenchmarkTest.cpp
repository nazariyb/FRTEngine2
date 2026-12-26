// The snapshot rows of the §5.11 budget table, measured on G3's generator project (Query/QueryBenchmarkGenerator.h:
// the exact §5.2 schema through the real store): a full snapshot write from a view (export and encode on the worker,
// the row §5.11 budgets; the flushed atomic write to disk is reported beside it), a journal append per commit, the
// journal restart after a full write (the owner thread's part), and the load a start-up waits for - snapshot and
// journal read, checked, decoded and adopted with every index rebuilt (§5.11 "snapshot + journal load, all
// indices"), on the engine's worker count as at start-up. Beside the best load: the first load in the process (a
// fresh process pays page faults the later rounds do not), the same load on one thread, the file read past the OS
// cache (a cold read's approximation: the data, not the metadata), the engine's and the project's files loaded
// together in both orders, and the loaded store's resident memory, right after the load and with its change ring
// full. Core-Test runs 10k assets; the DISABLED_ tests run 100k and 100k + 500k rows on demand
// (--gtest_also_run_disabled_tests). How a row is judged: ../BenchmarkBudget.h.
//
// M5 (I5): the generator's tables hold real rows of the reflected row type Bench.Row (CBenchTypes), so the snapshot's
// TYPES table names them and the load resolves them by name. DISABLED_TypeRemapAt100kAssetsAnd500kRows loads a snapshot
// written under one type numbering in a child process whose bench TypeIds are all shifted (a padding type registered
// first), against the same 550 ms, with the type resolution's own time printed.
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdio>
#include <vector>

#include "../Query/QueryBenchmarkGenerator.h"
#include "../BenchmarkBudget.h"
#include "TestCommon.h"
#include "TestProcess.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Platform/Timestamp.h"
#include "SnapshotTestUtils.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::assets::bench;
using namespace frt::assets::snapshot_test;


namespace
{
struct SSnapshotBudgets
{
	SBudget Load;          // snapshot + journal load, all indices (on the pool)
	SBudget WriteCpu;      // full snapshot write from a view: export + encode (worker)
	SBudget WriteTotal;    // ... with the flushed atomic write to disk: reported, not budgeted (§5.11, revised at M3)
	SBudget Append;        // journal append per commit
	SBudget Restart;       // journal restart after a full write, the owner thread's part (not in §5.11)
	SBudget Memory;        // resident memory of the loaded store with a full change ring
	bool bMetas = false;   // every asset with a meta (M4, edit [63]): the 100k columns
};


void Check (const char* Name, double Measured, const SBudget& Budget, const char* Unit, const char* Note = "")
{
	CheckBudget("[snapshot]", Name, Measured, Budget, Unit, Note);
}

FString DescribeLoad (const SSnapshotLoadResult& Load)
{
	return FString::Format(
		"read {:.2f} + decode {:.2f} + adopt {:.2f} ({}) + journal replay {:.2f} ms", Load.ReadMs, Load.DecodeMs,
		Load.AdoptMs, Load.bAdoptedInBulk ? "bulk" : "replayed", Load.ReplayMs);
}

void MeasureSnapshot (const std::filesystem::path& Dir, uint32 Assets, uint32 Rows, const SSnapshotBudgets& Budgets)
{
	FRT_TEST_MEMORY_POOL();
	const query_bench::CBenchTypes types;
	ASSERT_TRUE(types.IsRegistered());
	CRegistryStore store;
	query_bench::SGeneratorSpec spec;
	spec.Assets = Assets;
	spec.Rows = Rows;
	spec.bMetas = Budgets.bMetas;
	const query_bench::SGeneratorReport generated = query_bench::Generate(store, spec);
	std::printf(
		"[snapshot] generated %u assets, %u rows: %u records, %u sub-entries, %u files, %u edges; %u metas, %.2f MB of meta bytes\n",
		Assets, Rows, store.Live().GetRecordCount(), store.Live().GetSubEntryCount(), store.Live().GetFileCount(),
		GetTables(store.Live()).Graph.LiveEdges, generated.Metas, generated.MetaBytes / 1048576.0);
	// The engine's content for the two-file load: textures under /Engine, written to a file of their own.
	{
		SRegistryDelta engine;
		for (uint32 i = 0u; i < (std::max)(200u, Assets / 50u); ++i)
		{
			AddTexture(engine, FString::Format("/Engine/Textures/S{}/T_Engine_{}.png", i / 48u, i), 64 << (i % 4u), 64);
		}
		store.Commit(std::move(engine));
	}
	const MountId projectMounts[] = { ProjectMountId };
	const MountId engineMounts[] = { EngineMountId };
	const std::filesystem::path path = Dir / "AssetRegistry.snapshot";
	const std::filesystem::path enginePath = Dir / "Engine.snapshot";
	const SGuid projectId = SGuid::NewRandom();
	ASSERT_TRUE(WriteSnapshot(store.Live(), engineMounts, enginePath, projectId, 0u));

	// A full write of the project from a view: the best of three (the machine is shared).
	SSnapshotWriteStats write;
	write.ExportMs = 1e30;
	for (uint32 round = 0u; round < 3u; ++round)
	{
		SSnapshotWriteStats stats;
		FString error;
		ASSERT_TRUE(WriteSnapshot(*store.Acquire(), projectMounts, path, projectId, 0u, &error, &stats))
			<< error.CStr();
		if (stats.ExportMs + stats.EncodeMs < write.ExportMs + write.EncodeMs)
		{
			write = stats;
		}
	}
	std::printf(
		"[snapshot] file: %.2f MB; export %.2f ms, encode %.2f ms, write to disk %.2f ms\n", write.Bytes / 1048576.0,
		write.ExportMs, write.EncodeMs, write.WriteMs);
	Check("SnapshotWriteCpuMs", write.ExportMs + write.EncodeMs, Budgets.WriteCpu, "ms", "(export + encode, worker)");
	Check(
		"SnapshotWriteTotalMs", write.ExportMs + write.EncodeMs + write.WriteMs, Budgets.WriteTotal, "ms",
		FString::Format("(export + encode + flushed atomic write {:.2f} ms; 5.11 budgets the CPU part)", write.WriteMs)
			.CStr());

	// The journal: one-edit commits as F3 appends them (journal first), median of 101.
	CRegistryJournal journal;
	FString error;
	ASSERT_TRUE(journal.Open(GetJournalPath(path), projectId, store.GetRevision(), { "Project" }, &error))
		<< error.CStr();
	std::vector<double> appends;
	for (uint32 i = 0u; i < 101u; ++i)
	{
		SRegistryDelta edit;
		AddMaterial(
			edit, query_bench::GetMaterialPath(7u),
			{ query_bench::GetTexturePath(i), query_bench::GetTexturePath(i + 1u) });
		ASSERT_TRUE(journal.Append(edit, store.GetRevision() + 1u, &error)) << error.CStr();
		appends.push_back(journal.GetStats().LastAppendMs);
		store.Commit(std::move(edit));
	}
	journal.Close();
	std::sort(appends.begin(), appends.end());
	Check("JournalAppendMs", appends[appends.size() / 2u], Budgets.Append, "ms", "(median of 101 one-edit commits)");

	// The load: the project's snapshot + journal into a fresh store on the engine's worker count (at start-up the
	// load runs on a worker and splits its work over the pool, RegistryParallel.h): the first load in this process
	// and the best of three.
	jobs::CWorkerPool pool;
	const SSnapshotSource source { path, projectId };
	const SSnapshotSource engineSource { enginePath, projectId };
	SSnapshotLoadResult first;
	SSnapshotLoadResult best;
	best.TotalMs = 1e30;
	for (uint32 round = 0u; round < 3u; ++round)
	{
		CRegistryStore loaded;
		SSnapshotLoadResult result = LoadSnapshots(loaded, std::span(&source, 1u), {}, &pool);
		ASSERT_EQ(result.Files[0].State, ESnapshotFileState::Loaded) << result.Files[0].Message.CStr();
		ASSERT_EQ(result.Files[0].JournalCommits, 101u);
		ASSERT_EQ(loaded.Live().GetRecordCount(), Assets);
		if (round == 0u)
		{
			first = result;
		}
		if (result.TotalMs < best.TotalMs)
		{
			best = std::move(result);
		}
	}
	std::printf("[snapshot] best load: %s\n", DescribeLoad(best).CStr());
	Check(
		"SnapshotLoadMs", best.TotalMs, Budgets.Load, "ms",
		FString::Format("(best of 3 on {} workers)", pool.GetThreadCount()).CStr());
	Check(
		"SnapshotLoadFirstMs", first.TotalMs, SBudget {}, "ms",
		FString::Format("(the first load in this process: {})", DescribeLoad(first)).CStr());
	{
		double oneThreadMs = 1e30;
		for (uint32 round = 0u; round < 3u; ++round)
		{
			CRegistryStore loaded;
			oneThreadMs = (std::min)(oneThreadMs, LoadSnapshots(loaded, std::span(&source, 1u)).TotalMs);
		}
		Check("SnapshotLoadOneThreadMs", oneThreadMs, SBudget {}, "ms", "(the same load without a pool, best of 3)");
	}
	{
		double uncachedMs = 1e30;
		for (uint32 round = 0u; round < 3u; ++round)
		{
			const uint64 start = platform::ReadTimestamp();
			ASSERT_TRUE(platform::ReadFileBytesUncached(path).has_value());
			uncachedMs = (std::min)(uncachedMs, platform::TimestampToMilliseconds(platform::ReadTimestamp() - start));
		}
		Check(
			"SnapshotReadUncachedMs", uncachedMs, SBudget {}, "ms",
			FString::Format(
				"(the file read past the OS cache: a cold read of its data; the load above read it warm in {:.2f} ms)",
				best.ReadMs).CStr());
	}

	// The engine's and the project's files together, as at start-up, in either order (the larger image is merged
	// first either way; the bulk adoption merges the two sorted runs of files): equal to the store they were written
	// from. The rounds interleave the project's file alone with both pairs, so all three see the same process
	// state: later loads in a process run slower than its first ones (its heap has grown and been handed back).
	{
		const SSnapshotSource engineFirst[] = { engineSource, source };
		const SSnapshotSource projectFirst[] = { source, engineSource };
		const std::span<const SSnapshotSource> configs[] = { projectFirst, engineFirst, std::span(&source, 1u) };
		SSnapshotLoadResult bestOf[3];
		for (SSnapshotLoadResult& result : bestOf)
		{
			result.TotalMs = 1e30;
		}
		for (uint32 round = 0u; round < 3u; ++round)
		{
			for (uint32 config = 0u; config < 3u; ++config)
			{
				CRegistryStore loaded;
				SSnapshotLoadResult result = LoadSnapshots(loaded, configs[config], {}, &pool);
				ASSERT_TRUE(result.bAdoptedInBulk);
				if (round == 0u && config < 2u)
				{
					EXPECT_EQ(Dump(loaded.Live()), Dump(store.Live()));
				}
				if (result.TotalMs < bestOf[config].TotalMs)
				{
					bestOf[config] = std::move(result);
				}
			}
		}
		Check(
			"SnapshotLoadAloneLaterMs", bestOf[2].TotalMs, SBudget {}, "ms",
			FString::Format(
				"(AssetRegistry.snapshot alone, in the rounds beside the pairs: {})", DescribeLoad(bestOf[2])).CStr());
		Check(
			"SnapshotLoadEngineFirstMs", bestOf[1].TotalMs, SBudget {}, "ms",
			FString::Format("(Engine.snapshot, then AssetRegistry.snapshot: {})", DescribeLoad(bestOf[1])).CStr());
		Check(
			"SnapshotLoadProjectFirstMs", bestOf[0].TotalMs, SBudget {}, "ms",
			FString::Format("(AssetRegistry.snapshot, then Engine.snapshot: {})", DescribeLoad(bestOf[0])).CStr());
	}

	// The loaded store's resident memory (§5.11 counts the change ring full): right after the load, as start-up
	// leaves it, and after re-upserting the project until the ring has wrapped.
	{
		CRegistryStore loaded;
		ASSERT_TRUE(LoadSnapshots(loaded, std::span(&source, 1u), {}, &pool).AnyLoaded());
		const double afterLoadMB = loaded.GetMemoryStats().Total / 1048576.0;
		const uint64 loadedRevision = loaded.GetRevision();   // the ring reports nothing older (AdoptImage)
		for (uint32 round = 0u; round < 16u && loaded.ForEachChangeSince(loadedRevision, [] (const SRecordChange&) {});
			++round)
		{
			query_bench::Generate(loaded, spec);
		}
		const SRegistryMemoryStats memory = loaded.GetMemoryStats();
		Check("LoadedMemoryMB", afterLoadMB, SBudget {}, "MB", "(right after the load)");
		if (Budgets.bMetas)
		{
			EXPECT_EQ(loaded.Live().GetMetaCopyCount(), Assets);
			Check(
				"LoadedIdentityMemoryMB", memory.Identity / 1048576.0, SBudget {}, "MB",
				"(METAS bytes and columns, aliases, former paths, tombstones; part of the total below)");
		}
		const double ringMB = memory.ChangeRing / 1048576.0;
		const FString note = FString::Format("(change ring full: {:.2f} MB of it)", ringMB);
		Check("LoadedMemoryFullRingMB", memory.Total / 1048576.0, Budgets.Memory, "MB", note.CStr());
	}

	// The journal restart after a full write (§5.3: writing never stalls the owner thread; F3's Pump has 2 ms a
	// frame): BeginRestart where the view is taken, Prepare on the worker after the snapshot (the new journal
	// written, renamed over the old one, opened), FinishRestart in the completion. 101 commits appended, the view
	// at the 96th, the last 5 made while the worker ran (3 before its rename, 2 after it). A journal file of its
	// own, so the snapshot's stays as the load read it. The check holds the owner thread's whole part - work and
	// file (the handle swap, one append of the commits since BeginRestart) - as the median of 5 rounds: the part
	// takes about 0.2 ms, so one round a loaded machine preempts would decide a worst-of-5 guard, while a real
	// regression (a copy of the journal, a flush) moves the median. The worst round is printed beside it, and so
	// are the replaced handle's close (FinishRestart hands it back; F3 closes it on a worker: it frees the unlinked
	// file, and file-system filters work in it), the worker's part and the one-call Restart (all on the owner thread).
	std::vector<double> ownerRounds;
	double ownerFileMs = 0.0;
	double closeMs = 0.0;
	double workerMs = 0.0;
	double oneCallMs = 0.0;
	const auto makeEdit = [] (uint32 I)
	{
		SRegistryDelta edit;
		AddMaterial(
			edit, query_bench::GetMaterialPath(7u),
			{ query_bench::GetTexturePath(I), query_bench::GetTexturePath(I + 1u) });
		return edit;
	};
	for (uint32 round = 0u; round < 5u; ++round)
	{
		CRegistryJournal restarted;
		ASSERT_TRUE(restarted.Open(Dir / "Restart.journal", projectId, std::nullopt, {}, &error)) << error.CStr();
		for (uint32 i = 0u; i < 96u; ++i)
		{
			ASSERT_TRUE(restarted.Append(makeEdit(i), 1000u + i, &error)) << error.CStr();
		}
		CJournalRestart restart = restarted.BeginRestart(1000u + 95u);
		for (uint32 i = 96u; i < 99u; ++i)
		{
			ASSERT_TRUE(restarted.Append(makeEdit(i), 1000u + i, &error)) << error.CStr();
		}
		ASSERT_TRUE(restart.Prepare(&error)) << error.CStr();
		for (uint32 i = 99u; i < 101u; ++i)
		{
			ASSERT_TRUE(restarted.Append(makeEdit(i), 1000u + i, &error)) << error.CStr();
		}
		ASSERT_TRUE(restarted.FinishRestart(std::move(restart), &error)) << error.CStr();
		ASSERT_TRUE(restart.HoldsFile()) << "the replaced journal's handle comes back, for a worker to close";
		const uint64 closeStart = platform::ReadTimestamp();
		restart = CJournalRestart();
		closeMs = (std::max)(closeMs, platform::TimestampToMilliseconds(platform::ReadTimestamp() - closeStart));
		const SJournalStats& stats = restarted.GetStats();
		ownerRounds.push_back(stats.LastRestartMs);
		ownerFileMs = (std::max)(ownerFileMs, stats.LastRestartFileMs);
		workerMs = (std::max)(workerMs, stats.LastRestartWorkerMs);
		restarted.Close();
		EXPECT_EQ(ReadJournal(Dir / "Restart.journal").Deltas.size(), 5u);

		CRegistryJournal oneCall;
		ASSERT_TRUE(oneCall.Open(Dir / "OneCall.journal", projectId, std::nullopt, {}, &error)) << error.CStr();
		for (uint32 i = 0u; i < 101u; ++i)
		{
			ASSERT_TRUE(oneCall.Append(makeEdit(i), 1000u + i, &error)) << error.CStr();
		}
		ASSERT_TRUE(oneCall.Restart(1000u + 95u, &error)) << error.CStr();
		oneCallMs = (std::max)(oneCallMs, oneCall.GetStats().LastRestartMs);
	}
	std::sort(ownerRounds.begin(), ownerRounds.end());
	const double ownerMs = ownerRounds[ownerRounds.size() / 2u];
	Check("JournalRestartOwnerMs", ownerMs, Budgets.Restart, "ms", "(owner thread, median of 5)");
	Check(
		"JournalRestartOwnerWorstMs", ownerRounds.back(), SBudget {}, "ms",
		FString::Format("(owner thread, worst of 5; file work at most {:.3f} ms of a round)", ownerFileMs).CStr());
	Check(
		"JournalRestartCloseMs", closeMs, SBudget {}, "ms",
		"(the replaced journal's handle closed, on a worker in the registry; worst of 5)");
	Check("JournalRestartWorkerMs", workerMs, SBudget {}, "ms", "(Prepare on the worker, worst of 5)");
	Check(
		"JournalRestartOneCallMs", oneCallMs, SBudget {}, "ms",
		"(Restart, all on the owner thread, worst of 5; a full write does not use it)");
}
}


/**
 * §5.11 as revised at M3: the full write is budgeted as worker CPU (export + encode), the flushed atomic write is
 * reported beside it; the load is budgeted at 20 / 250 / 550 ms on a worker. The thin-schema figures (5 / 30 / 120 ms)
 * could not be met: the exact schema's load decodes every section and rebuilds every index, the CSR, the file order
 * and every target's resolution; on the worker pool the independent parts run at once, but the records are written
 * by one thread (they append to shared pools in record order). The figures are for an optimized build (Release):
 * Development, the build that runs the live registry, is about twice as slow and is reported beside them. Measured
 * (i7-13700K, affinity 0xFFFFFC, warm; the figures of P3's review): see the M3 report.
 *
 * §5.11 as revised at M4: the 100k fixtures carry a meta per asset (edit [63]), which doubles the file rows and adds
 * every meta's bytes, so the 100k figures became 400 ms load, 600 ms load with 500k rows, 210 ms write CPU and 210 MB.
 * Measured in Release, alone, on the 9950X3D: with metas 359 / 556 ms load, 193 ms write CPU, 197 MB; the same fixtures
 * without metas 185 / 425 ms, 87 ms, 146 MB. Making the meta rows smaller is planned work, not M4's.
 */
TEST_F(SnapshotTest, SnapshotAndJournalMeetTheirBudgetsAt10kAssets)
{
	// The load's proposed revision, 22 ms (accepted 2026-11-07): 14.8-19.1 ms alone on the 9950X3D (Release, RAM at 3600,
	// either die), but 16.4-21.8 ms inside verify --nightly's registry step, where three of four runs missed 20 ms while
	// the same process's later loads took 16.9-17.2 ms. M3 measured 15.6-18.6 ms on the i7: the margin was always thin.
	//
	// The guards are about twice the upper end of what an unpinned run takes with the usual desktop running (2026-11-10,
	// 9950X3D, BenchmarkBudget.h): such a process mostly lands on CCD1, whose L3 the desktop's programs share, and there
	// the write and the load run in one of two modes. The write took 7.6-12.7 ms on CCD0 and 8.8-17.7 ms unpinned or on
	// CCD1 in Development (Release 7.1-10.8 and 12.0-18.8 ms), the load 20.3-35.0 and 20.2-37.7 ms (Release 17.6-20.8 and
	// 28.4-37.8 ms); whole Core-Test runs stayed inside those ranges. The write is memory-bound and measures alike in both
	// builds, so one guard, 38 ms, serves both; the load's is 72 ms. M3's guards from the i7 (the write 15 ms in
	// Development and 14.5 in Release, the load 40 and 36) failed such runs alone - the write in both builds, the load in
	// Release - and a whole Development Core-Test run that wrote in 16.7 ms. Smaller slowdowns are the nightly's relative
	// check's.
	SSnapshotBudgets budgets;
	budgets.Load = SBudget { 20.0, 22.0, 72.0, 72.0 };
	budgets.WriteCpu = SBudget { 10.0, -1.0, 38.0, 38.0 };
	budgets.WriteTotal = SBudget {};
	budgets.Append = SBudget { 0.1, -1.0, 0.05, 0.1 };
	budgets.Restart = SBudget { -1.0, 1.0, 1.5, 2.0 };
	// Memory is the same on every run. M7 made frt.Material a reflected DataAsset whose 16 searchable keys are columns of
	// its type table, and a fifth of the fixture's records plus the models' material sub-entries are frt.Material: 13.16
	// MB before, 14.16 after with the change ring full (Development and Release alike), so the guard is 14.5 (14.0
	// before).
	budgets.Memory = SBudget { 15.0, -1.0, 14.5, 14.5 };
	MeasureSnapshot(Dir, FixtureSize(10000u), 0u, budgets);
}

// With a meta per asset (edit [63]); §5.11 tightened after the metas were made smaller: a load of 245-301 ms and a write
// of 112-134 ms CPU measured (Release, alone, 9950X3D), 201 / 87 ms without metas.
TEST_F(SnapshotTest, DISABLED_SnapshotAndJournalAt100kAssets)
{
	SSnapshotBudgets budgets;
	budgets.Load = SBudget { 330.0, -1.0, 350.0, 700.0 };
	budgets.WriteCpu = SBudget { 150.0, -1.0, 160.0, 320.0 };
	budgets.WriteTotal = SBudget {};
	budgets.Append = SBudget { 0.1, -1.0, 0.05, 0.1 };
	budgets.Restart = SBudget { -1.0, 1.0, 1.5, 2.0 };
	budgets.bMetas = true;
	MeasureSnapshot(Dir, 100000u, 0u, budgets);
}

TEST_F(SnapshotTest, DISABLED_SnapshotAndJournalAt100kAssetsAnd500kRows)
{
	SSnapshotBudgets budgets;
	budgets.Load = SBudget { 550.0, -1.0, 570.0, 1100.0 };
	budgets.WriteCpu = SBudget { -1.0, -1.0, 320.0, 640.0 };
	budgets.Append = SBudget { 0.1, -1.0, 0.05, 0.1 };
	budgets.Restart = SBudget { -1.0, 1.0, 1.5, 2.0 };
	// With a meta per asset (edit [63]): a load of 440-504 ms and a write of 228-288 ms CPU, 171.8 MB (Release, alone,
	// 9950X3D; 426-450 ms, 217 ms and 147.2 MB without metas). §5.11 is back at its pre-M4 550 ms, and has 180 MB, since
	// the metas were made smaller (600 ms and 210 MB at M4, 150 MB before; RegistryBenchmarkTest has the breakdown).
	// M7's frt.Material type table (its 16 searchable keys) adds 5.5 MB with the change ring full: 172.4 MB before, 177.9
	// after, so the guard is 179 MB (175 before); §5.11's 180 MB is still met.
	budgets.Memory = SBudget { 180.0, -1.0, 179.0, 179.0 };
	budgets.bMetas = true;
	MeasureSnapshot(Dir, 100000u, 500000u, budgets);
}


namespace
{
// The bench types' TypeIds, one line ("row=7 rich=8 weapon=9 deferred=10").
FString DescribeBenchTypeIds (const query_bench::CBenchTypes& Types)
{
	return FString::Format(
		"row={} rich={} weapon={} deferred={}", Types.Row, Types.RichRow, Types.Weapon, Types.RowDeferred);
}

/**
 * The child of the type-remap benchmark: registers the bench types shifted (a padding type first), prints their TypeIds,
 * then loads the snapshot at the given path three times on the engine's worker count and prints the best load, its
 * parts and the type resolution's own time (ResolveImageTypes over the decoded image). Exit 0 when every load bulk-adopted
 * every record with nothing pending.
 */
int RunTypeRemapBenchmarkChild (std::span<const FString> Arguments)
{
	if (Arguments.size() != 2u)
	{
		return 2;
	}
	const std::filesystem::path path = Arguments[0].ToPath();
	const SGuid projectId = *SGuid::Parse(Arguments[1].View());
	FRT_TEST_MEMORY_POOL();
	const query_bench::CBenchTypes types(true);
	if (!types.IsRegistered())
	{
		return 3;
	}
	std::printf("types %s\n", DescribeBenchTypeIds(types).CStr());
	jobs::CWorkerPool pool;
	const SSnapshotSource source { path, projectId };
	double best = 1e30;
	FString parts;
	uint32 records = 0u;
	for (uint32 round = 0u; round < 3u; ++round)
	{
		CRegistryStore loaded;
		const SSnapshotLoadResult result = LoadSnapshots(loaded, std::span(&source, 1u), {}, &pool);
		if (result.Files.empty() || result.Files[0].State != ESnapshotFileState::Loaded || !result.bAdoptedInBulk
			|| loaded.GetPendingCount() != 0u)
		{
			return 4;
		}
		records = loaded.Live().GetRecordCount();
		if (result.TotalMs < best)
		{
			best = result.TotalMs;
			parts = DescribeLoad(result);
		}
	}
	SLoadedSnapshots image = ReadSnapshots(std::span(&source, 1u), {}, &pool);
	double resolveMs = 1e30;
	for (uint32 round = 0u; round < 5u; ++round)
	{
		const uint64 start = platform::ReadTimestamp();
		const SImageTypes resolved = ResolveImageTypes(image.Image);
		resolveMs = (std::min)(resolveMs, platform::TimestampToMilliseconds(platform::ReadTimestamp() - start));
		if (resolved.Reflected.size() != image.Image.TypeNames.size())
		{
			return 5;
		}
	}
	std::printf("load %.3f records %u resolve %.4f parts %s\n", best, records, resolveMs, parts.CStr());
	return 0;
}

const bool bTypeRemapBenchmarkChildRegistered =
	test::RegisterChildMode("snapshot-type-remap-benchmark", &RunTypeRemapBenchmarkChild);

// The value after Key in a child's output line ("load 432.1 ..."), or a negative number.
double ParseChildFigure (FStringView Output, FStringView Key)
{
	const uint32 at = Output.Find(Key);
	if (at == FStringView::NotFound)
	{
		return -1.0;
	}
	FStringView rest = Output.RightChop(at + Key.Len());
	uint32 length = 0u;
	while (length < rest.Len() && rest[length] != ' ' && rest[length] != '\n' && rest[length] != '\r')
	{
		++length;
	}
	return rest.Left(length).ToDouble().value_or(-1.0);
}
}


/**
 * The snapshot type remap at scale (§5.11, verification item "snapshot type remap"; decision 5's fixture): a snapshot of
 * 100k assets (a meta each) and 500k Bench.Row rows written by this process, loaded by a child whose bench TypeIds are
 * all shifted (a padding type registered first), so every record's type and every type table resolves to another id by
 * name. The child must bulk-adopt with nothing pending, in at most the unshifted load's 550 ms; the unshifted load in
 * this process and the type resolution's own time are printed beside it.
 */
TEST_F(SnapshotTest, DISABLED_TypeRemapAt100kAssetsAnd500kRows)
{
	FString unshiftedTypes;
	const FStringView projectText = "4f1d2c3b5a6e47f8a9b0c1d2e3f4a5b6";
	const SGuid projectId = *SGuid::Parse(projectText);
	const std::filesystem::path path = Dir / "AssetRegistry.snapshot";
	double unshiftedMs = 1e30;
	{
		FRT_TEST_MEMORY_POOL();
		const query_bench::CBenchTypes types;
		ASSERT_TRUE(types.IsRegistered());
		unshiftedTypes = DescribeBenchTypeIds(types);
		CRegistryStore store;
		query_bench::SGeneratorSpec spec;
		spec.Assets = 100000u;
		spec.Rows = 500000u;
		spec.bMetas = true;
		ASSERT_TRUE(query_bench::Generate(store, spec).bRealRows);
		const MountId mounts[] = { ProjectMountId };
		FString error;
		ASSERT_TRUE(WriteSnapshot(store.Live(), mounts, path, projectId, 0u, &error)) << error.CStr();
		jobs::CWorkerPool pool;
		const SSnapshotSource source { path, projectId };
		for (uint32 round = 0u; round < 3u; ++round)
		{
			CRegistryStore loaded;
			const SSnapshotLoadResult result = LoadSnapshots(loaded, std::span(&source, 1u), {}, &pool);
			ASSERT_TRUE(result.bAdoptedInBulk);
			unshiftedMs = (std::min)(unshiftedMs, result.TotalMs);
		}
	}
	const std::vector<FString> arguments {
		FString(test::ChildModeSwitch) + "snapshot-type-remap-benchmark", FString::FromPath(path), FString(projectText)
	};
	const test::SProcessResult child = test::RunProcess(platform::GetExecutablePath(), arguments);
	ASSERT_EQ(child.ExitCode, 0) << child.Output.CStr() << child.Errors.CStr();
	std::printf("[snapshot] unshifted types %s; child: %s", unshiftedTypes.CStr(), child.Output.CStr());
	ASSERT_FALSE(child.Output.View().Contains(FString::Format("types {}", unshiftedTypes).View()))
		<< "the child's TypeIds did not move: vacuous";
	EXPECT_TRUE(child.Output.View().Contains("records 100000")) << child.Output.CStr();
	const double shiftedMs = ParseChildFigure(child.Output.View(), "load ");
	const double resolveMs = ParseChildFigure(child.Output.View(), "resolve ");
	ASSERT_GE(shiftedMs, 0.0);
	Check(
		"SnapshotLoadShiftedTypesMs", shiftedMs, SBudget { 550.0, -1.0, 570.0, 1100.0 }, "ms",
		FString::Format(
			"(a child with every bench TypeId shifted, best of 3; the unshifted load here {:.1f} ms; type resolution {:.4f} ms)",
			unshiftedMs, resolveMs).CStr());
}
