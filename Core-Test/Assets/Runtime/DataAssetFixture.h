#pragma once

// The small-data-asset fixture of the runtime benchmarks (M6 brief, piece N6; AssetManager-Design §8.6's budget, §8.7's
// peak): N data assets of one test type, N6Test.SmallData (a few scalars, an enum, a string and one soft reference, to
// the next asset of the set), each a document with its meta under a non-ASCII scratch project, built into a DDC of the
// fixture's own (never the machine's) through the dev hosts' path - the registry, C6's build service, S0's
// CDdcChunkSource, A6's dispatcher and frt.DataAsset's loader - and loaded by a new streamable manager per pass.
//
//	- GetDataAssetSet(N): the documents and metas on disk, written once per Core-Test process for each N and shared
//	  (StreamableBenchmarkTest, D6c's DirectStorage twin), removed at process exit. N = 1000 is the stated exception to the
//	  normal suite's 200-file rule (N documents, N metas and two DDC files per asset, about 4k files): the smallest set
//	  whose per-asset cost is above the timer's noise.
//	- CDataAssetRuntime: the dev pipeline over a set, in one test's scope (after FRT_TEST_MEMORY_POOL): the type
//	  registered, the registry scanned, the DDC opened, the build service over the set's BuildState, the chunk source,
//	  the dispatcher over the I/O backend the caller gives (CBlockingIoBackend by default) and the catalog. BuildAll
//	  builds every asset: the first time in the process cold (timed and printed, the BuildState written), afterwards
//	  from the warm BuildState (state hits, no build).
//	- RunLoadPass: one pass of N6's method - a new slot-table session and manager over the warm BuildState and DDC, one
//	  Request of every id, one PumpUntil until it completes (the OS cache warm after a first pass) - with the figures a
//	  miss of §8.6 is attributed by, and every payload checked against its document (Mismatches), so a pass that loads
//	  wrong values fails its test whatever it costs.
//	- MeasureWarmDdcLoad: the whole method - set, runtime, BuildAll, a warm-up pass, then the median of 5 passes reported
//	  through CheckBudget - over the backend the caller gives, so StreamableBenchmarkTest and D6c's DirectStorage twin
//	  measure alike.
//	- WriteDataAssetDocuments: the same documents and metas into any content directory (a scratch project for the
//	  editor-start figure; its game module must register N6Test.SmallData for the documents to gather as data assets).
//
// The type's descriptor is defined once, in the file that defines FRT_DATA_ASSET_FIXTURE_DESCRIPTOR before including
// this header (StreamableBenchmarkTest.cpp); every other includer gets the declarations only.

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <system_error>
#include <vector>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/BenchmarkBudget.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Assets/Runtime/FakeCatalog.h"
#include "Reflect/ScopedTestTypes.h"

#include "Assets/AssetId.h"
#include "Assets/AssetRef.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Catalog/RegistryCatalog.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaTypes.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Runtime/CpuDataPool.h"
#include "Assets/Runtime/SlotApi.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Types/DataAssetType.h"
#include "BuildConfig.h"
#include "Containers/String.h"
#include "Jobs/WorkerPool.h"
#include "Memory/MemoryPool.h"
#include "Platform/FileSystem.h"
#include "Platform/IoBackend.h"
#include "Platform/Platform.h"
#include "Platform/Timestamp.h"
#include "Reflect/ReflectMacros.h"

#if defined(_WIN32)
#include <Windows.h>
#include <intrin.h>
#endif


namespace frt::test::dataset
{
enum class ESmallKind : uint8
{
	Plain,
	Rare,
	Epic,
	Mythic,
};

// A small data asset: what a game's tuning record looks like (scalars, an enum, a name, a soft link to another record).
struct SSmallData
{
	int32 Count = 0;
	float Weight = 1.0f;
	double Ratio = 0.5;
	bool bEnabled = false;
	ESmallKind Kind = ESmallKind::Plain;
	FString Name;
	assets::TSoftAssetRef<SSmallData> Next;
};
}

FRT_DECLARE_ENUM_REFLECTION(frt::test::dataset::ESmallKind,
	FRT_ENUM_ENTRY(frt::test::dataset::ESmallKind, Plain),
	FRT_ENUM_ENTRY(frt::test::dataset::ESmallKind, Rare),
	FRT_ENUM_ENTRY(frt::test::dataset::ESmallKind, Epic),
	FRT_ENUM_ENTRY(frt::test::dataset::ESmallKind, Mythic));
FRT_DECLARE_TYPE(frt::test::dataset::ESmallKind, "N6Test.SmallKind");
FRT_DECLARE_TYPE(frt::test::dataset::SSmallData, "N6Test.SmallData");

#if defined(FRT_DATA_ASSET_FIXTURE_DESCRIPTOR)
FRT_REFLECT_STRUCT(frt::test::dataset::SSmallData, meta::DataAsset)
	FRT_FIELD(Count)
	FRT_FIELD(Weight)
	FRT_FIELD(Ratio)
	FRT_FIELD(bEnabled)
	FRT_FIELD(Kind)
	FRT_FIELD(Name)
	FRT_FIELD(Next)
FRT_REFLECT_END()
#endif


namespace frt::test::dataset
{
// ---------------- The documents ----------------

// Asset Index's GUID: "N6" and a fixed tag, then the index (its meta writes it, so the registry's id is known up front).
[[nodiscard]] inline assets::SGuid SmallDataGuid (uint32 Index) noexcept
{
	assets::SGuid guid;
	guid.Bytes[0] = 0x4Eu;
	guid.Bytes[1] = 0x36u;
	guid.Bytes[2] = 0xDAu;
	guid.Bytes[3] = 0x7Au;
	std::memcpy(guid.Bytes + 4u, &Index, sizeof(Index));
	guid.Bytes[12] = 0x5Eu;
	guid.Bytes[15] = 0x01u;
	return guid;
}

[[nodiscard]] inline assets::SAssetId64 SmallDataId (uint32 Index) noexcept
{
	return assets::MakeAssetId64(assets::SAssetId { SmallDataGuid(Index), 0u });
}

// Below the content directory, '/' separated: 100 documents per folder.
[[nodiscard]] inline FString SmallDataRelativePath (uint32 Index, FStringView Folder = "N6Data")
{
	return FString::Format("{}/S{:03}/D{:05}.frt", Folder, Index / 100u, Index);
}

// The values document Index holds (and its payload must read back).
[[nodiscard]] inline int32 ExpectedCount (uint32 Index) noexcept { return static_cast<int32>(Index); }
[[nodiscard]] inline float ExpectedWeight (uint32 Index) noexcept { return static_cast<float>(Index % 7u) + 0.5f; }
[[nodiscard]] inline double ExpectedRatio (uint32 Index) noexcept { return static_cast<double>(Index % 13u) / 16.0; }
[[nodiscard]] inline bool ExpectedEnabled (uint32 Index) noexcept { return Index % 2u == 1u; }
[[nodiscard]] inline ESmallKind ExpectedKind (uint32 Index) noexcept { return static_cast<ESmallKind>(Index % 4u); }
[[nodiscard]] inline FString ExpectedName (uint32 Index) { return FString::Format("Дані {}", Index); }

[[nodiscard]] inline FString SmallDataDocument (uint32 Index, uint32 Count, FStringView Folder = "N6Data")
{
	constexpr FStringLiteral kinds[] = { "Plain", "Rare", "Epic", "Mythic" };
	const uint32 next = (Index + 1u) % Count;
	return FString::Format("$type: N6Test.SmallData\nCount: {}\nWeight: {}\nRatio: {}\nbEnabled: {}\nKind: {}\nName: {}\n"
		"Next: {{ $asset: {}, path: /Project/{} }}\n",
		ExpectedCount(Index), ExpectedWeight(Index), ExpectedRatio(Index), ExpectedEnabled(Index) ? "true" : "false",
		kinds[static_cast<uint32>(ExpectedKind(Index))], ExpectedName(Index), SmallDataGuid(next).ToString(),
		SmallDataRelativePath(next, Folder));
}

// Count documents and their metas under ContentDir/Folder; the number of files written (2 x Count when all went).
inline uint32 WriteDataAssetDocuments (const std::filesystem::path& ContentDir, uint32 Count, FStringView Folder = "N6Data")
{
	uint32 written = 0u;
	for (uint32 i = 0u; i < Count; ++i)
	{
		const std::filesystem::path document = ContentDir / SmallDataRelativePath(i, Folder).ToPath();
		std::error_code ec;
		std::filesystem::create_directories(document.parent_path(), ec);
		const FString text = SmallDataDocument(i, Count, Folder);
		written += platform::WriteFileBytes(document, std::span(reinterpret_cast<const uint8*>(text.GetData()), text.Len())) ? 1u : 0u;
		assets::SAssetMeta meta;
		meta.Guid = SmallDataGuid(i);
		FString metaText;
		if (assets::EmitMeta(meta, metaText))
		{
			std::filesystem::path metaPath = document;
			metaPath += ".meta";
			written += platform::WriteFileBytes(metaPath, std::span(reinterpret_cast<const uint8*>(metaText.GetData()), metaText.Len())) ? 1u : 0u;
		}
	}
	return written;
}


// ---------------- The set on disk ----------------

// A set's project and DDC, written once per process for its size; the DDC is built by the first runtime's BuildAll.
struct SDataAssetSet
{
	uint32 Count = 0u;
	std::unique_ptr<test::rules::CRulesTree> Tree;   // removed at process exit
	std::filesystem::path DdcDir;
	std::vector<assets::SAssetId64> Ids;             // asset I's id at index I
	uint32 DocumentFiles = 0u;                       // documents and metas written
	double WriteSeconds = 0.0;
	bool bBuilt = false;                             // a BuildAll ran its cold pass in this process
	double ColdBuildSeconds = 0.0;

	[[nodiscard]] std::filesystem::path GetProjectDir () const { return Tree->Tree.ProjectDir(); }
	[[nodiscard]] assets::SMountRoots GetRoots () const
	{
		assets::SMountRoots roots;
		roots.EngineDir = Tree->Tree.EngineDir();
		roots.EngineContentDir = Tree->Tree.EngineContent();
		roots.EngineConfigDir = Tree->Tree.EngineConfig();
		roots.ProjectDir = Tree->Tree.ProjectDir();
		return roots;
	}
};

[[nodiscard]] inline double NowSeconds () noexcept
{
	return platform::TimestampToSeconds(platform::ReadTimestamp());
}

// The set of Count assets, written on the first call for Count in this process (main thread; the tests run one at a time).
[[nodiscard]] inline SDataAssetSet& GetDataAssetSet (uint32 Count)
{
	static std::map<uint32, std::unique_ptr<SDataAssetSet>> sets;
	std::unique_ptr<SDataAssetSet>& set = sets[Count];
	if (set)
	{
		return *set;
	}
	set = std::make_unique<SDataAssetSet>();
	set->Count = Count;
	const double start = NowSeconds();
	set->Tree = std::make_unique<test::rules::CRulesTree>(FString::Format("Дані 数据 N6 {}", Count).View());
	set->Tree->WriteEngineRules("FormatVersion: 1\n");
	set->Tree->WriteProjectRules("FormatVersion: 1\n");
	set->DdcDir = set->Tree->Tree.Root / FStringView("Кеш DDC 缓存").ToPath();
	set->DocumentFiles = WriteDataAssetDocuments(set->Tree->Tree.ProjectContent(), Count);
	set->Ids.reserve(Count);
	for (uint32 i = 0u; i < Count; ++i)
	{
		set->Ids.push_back(SmallDataId(i));
	}
	set->WriteSeconds = NowSeconds() - start;
	std::printf("[streaming] data set of %u assets: %u documents and metas written in %.1f ms under %s\n", Count, set->DocumentFiles,
		set->WriteSeconds * 1000.0, FString::FromPath(set->Tree->Tree.ProjectDir()).CStr());
	return *set;
}


// ---------------- The main thread's CPU time ----------------

/**
 * The calling thread's CPU time (user and kernel) in seconds, or a negative value where it cannot be read. On Windows,
 * QueryThreadCycleTime's count at the time-stamp counter's rate, measured once against the performance counter: Windows
 * accounts thread cycles with the TSC, which is invariant on the CPUs this runs on (Chromium's ThreadTicks reads it the
 * same way). GetThreadTimes would do too, but it advances in clock ticks (15.6 ms), longer than a whole 1k pass.
 */
[[nodiscard]] inline double GetThreadCpuSeconds () noexcept
{
#if defined(_WIN32)
	static const double tscPerSecond = [] ()
	{
		LARGE_INTEGER frequency {};
		LARGE_INTEGER begin {};
		LARGE_INTEGER end {};
		(void)QueryPerformanceFrequency(&frequency);
		(void)QueryPerformanceCounter(&begin);
		const uint64 tscBegin = __rdtsc();
		do
		{
			(void)QueryPerformanceCounter(&end);
		}
		while (end.QuadPart - begin.QuadPart < frequency.QuadPart / 50);   // 20 ms
		const uint64 tscEnd = __rdtsc();
		return static_cast<double>(tscEnd - tscBegin) * static_cast<double>(frequency.QuadPart) / static_cast<double>(end.QuadPart - begin.QuadPart);
	}();
	ULONG64 cycles = 0u;
	if (tscPerSecond <= 0.0 || !QueryThreadCycleTime(GetCurrentThread(), &cycles))
	{
		return -1.0;
	}
	return static_cast<double>(cycles) / tscPerSecond;
#else
	return -1.0;
#endif
}


// ---------------- The runtime ----------------

struct SDataAssetRuntimeDesc
{
	std::unique_ptr<platform::IIoBackend> Backend;   // null: CBlockingIoBackend (tools, the cooker, Core-Test)
	uint32 Threads = 0u;                              // 0: the engine's default (logical cores - 2)
};

// One pass's figures (see RunLoadPass).
struct SLoadPassResult
{
	bool bOk = false;
	FString Error;
	double LoadMs = 0.0;                 // Request to every slot Ready
	double RequestMs = 0.0;              // of which the Request call (resolution, closure walks, Ensure, the I/O batch)
	double MainThreadMs = -1.0;          // the main thread's CPU time inside LoadMs (negative: not measured)
	double RequestReleaseNs = 0.0;       // a Request of every (resident) id and its Release, median of 5, whole set
	uint64 PeakCpuBytes = 0u;            // the peak of (CAssetHeap total + TLSF allocated) above the pass's start, sampled
	                                     // after the Request and at every round of the wait
	uint64 ResidentCpuBytes = 0u;        // the CpuData pool's charge at all-Ready
	uint64 FilesOpened = 0u;             // by the dispatcher's open tasks, in the pass
	double OpenTaskMs = 0.0;             // their total time
	uint32 Samples = 0u;                 // wait rounds sampled
	uint32 NotReady = 0u;                // slots not Ready at the end
	uint32 Mismatches = 0u;              // payloads whose values are not their document's
};

class CDataAssetRuntime
{
public:
	explicit CDataAssetRuntime (SDataAssetSet& InSet, SDataAssetRuntimeDesc Desc = {})
		: Set(InSet)
		, Pool(jobs::SWorkerPoolDesc { .ThreadCount = Desc.Threads != 0u ? Desc.Threads : jobs::CWorkerPool::GetDefaultThreadCount(),
			.Name = "FRT N6 Data" })
		, Backend(Desc.Backend ? std::move(Desc.Backend) : platform::CreateBlockingIoBackend())
	{
		if (!Types.IsRegistered())
		{
			Error = "N6Test.SmallData did not register";
			return;
		}
		FString error;
		if (!Ddc.Open(Set.DdcDir, &error))
		{
			Error = FString::Format("the fixture's DDC did not open: {}", error);
			return;
		}
		const double scanStart = NowSeconds();
		assets::SAssetRegistryDesc registryDesc;
		registryDesc.Mounts = std::make_shared<const assets::CMountTable>(assets::CMountTable::Resolve(Set.GetRoots(), nullptr));
		registryDesc.Pool = &Pool;
		Registry = std::make_unique<assets::CAssetRegistry>(std::move(registryDesc));
		Registry->Start();
		const bool bScanned = Registry->WaitForInitialScan(300.0)
			&& test::WaitUntil([this] { Pool.PumpCompletions(); Registry->Pump(); return Registry->IsIdle(); }, std::chrono::seconds(300));
		ScanSeconds = NowSeconds() - scanStart;
		if (!bScanned)
		{
			Error = "the registry's scan of the fixture did not end";
			return;
		}
		// Every document is a data asset of the type, under the id its meta gives it.
		const assets::CRegistryView& view = Registry->Live();
		for (uint32 i = 0u; i < Set.Count; ++i)
		{
			assets::SAssetData data;
			const FString path = FString::Format("/Project/{}", SmallDataRelativePath(i));
			const std::optional<assets::SRecordId> record = view.FindByPath(path.View());
			if (!record || !view.GetRecord(*record, data) || data.Id64 != Set.Ids[i] || data.AssetType != assets::EAssetTypeIndex::DataAsset)
			{
				Error = FString::Format("{} is not a data asset of the registry under its meta's id", path);
				return;
			}
		}
		Source = std::make_unique<assets::CDdcChunkSource>(Ddc.GetRoot());
		Dispatcher = std::make_unique<assets::CIoDispatcher>(*Backend, *Source, Pool, &Heap);
		Catalog = std::make_unique<assets::CRegistryCatalog>(*Registry);
		assets::SBuildServiceDesc serviceDesc;
		serviceDesc.Ddc = &Ddc;
		serviceDesc.Registry = Registry.get();
		serviceDesc.Pool = &Pool;
		serviceDesc.ChunkSource = Source.get();
		serviceDesc.Dispatcher = Dispatcher.get();
		serviceDesc.Heap = &Heap;
		serviceDesc.StateRoot = Set.GetProjectDir();
		serviceDesc.bWriter = true;   // one runtime at a time: the cold pass writes the BuildState every later one reads
		Service = assets::CreateBuildService(serviceDesc, &error);
		if (!Service)
		{
			Error = FString::Format("the build service did not start: {}", error);
		}
	}

	// In the stage's order (decision 50): the service, the catalog, the dispatcher drained, the pool's work, the chunk
	// source, the registry, the DDC; the types last.
	~CDataAssetRuntime ()
	{
		Service.reset();
		Catalog.reset();
		if (Dispatcher)
		{
			Dispatcher->DrainForBarrier();
			(void)Dispatcher->DrainCompletions([] (assets::SIoGroupResult&) {});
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

	CDataAssetRuntime (const CDataAssetRuntime&) = delete;
	CDataAssetRuntime& operator= (const CDataAssetRuntime&) = delete;

	[[nodiscard]] bool IsOk () const noexcept { return Error.IsEmpty(); }
	[[nodiscard]] const FString& GetError () const noexcept { return Error; }
	[[nodiscard]] double GetScanSeconds () const noexcept { return ScanSeconds; }

	/**
	 * Every asset Ready in the build service: the first runtime of the process builds them cold - timed and printed, the
	 * BuildState written - and every later one finds them current in that BuildState (state hits, no build). False, with
	 * GetError, when one does not build.
	 */
	bool BuildAll ()
	{
		if (!IsOk())
		{
			return false;
		}
		const double start = NowSeconds();
		for (const assets::SAssetId64 id : Set.Ids)
		{
			(void)Service->Ensure(id, assets::EBuildPriority::Background);
		}
		(void)Service->PumpUntil([this] { return Service->IsIdle(); }, 600.0);
		for (uint32 i = 0u; i < Set.Count; ++i)
		{
			if (Service->Ensure(Set.Ids[i], assets::EBuildPriority::Background) != assets::EEnsureResult::Ready)
			{
				FString failure;
				(void)Service->GetFailure(Set.Ids[i], failure);
				Error = FString::Format("{} did not build: {}", SmallDataRelativePath(i), failure);
				return false;
			}
		}
		const double seconds = NowSeconds() - start;
		const assets::SBuildServiceCounters counters = Service->GetCounters();
		if (!Set.bBuilt)
		{
			Set.bBuilt = true;
			Set.ColdBuildSeconds = seconds;
			std::error_code ec;
			uint32 ddcFiles = 0u;
			for (auto it = std::filesystem::recursive_directory_iterator(Set.DdcDir, ec); !ec && it != std::filesystem::recursive_directory_iterator();
				it.increment(ec))
			{
				ddcFiles += it->is_regular_file(ec) ? 1u : 0u;
			}
			std::printf("[streaming] data set of %u assets: cold build %.1f ms (%llu builds, %llu DDC hits, %u files in the DDC), registry scan %.1f ms\n",
				Set.Count, seconds * 1000.0, static_cast<unsigned long long>(counters.Builds), static_cast<unsigned long long>(counters.DdcHits),
				ddcFiles, ScanSeconds * 1000.0);
		}
		else
		{
			std::printf("[streaming] data set of %u assets: warm BuildState %.1f ms (%llu state hits, %llu builds), registry scan %.1f ms\n",
				Set.Count, seconds * 1000.0, static_cast<unsigned long long>(counters.StateHits), static_cast<unsigned long long>(counters.Builds),
				ScanSeconds * 1000.0);
		}
		return true;
	}

	/**
	 * One pass (N6's method): a new slot-table session and manager over the warm BuildState and DDC, one Request of every id
	 * (High), one PumpUntil until it completes; then every payload checked, the Request/Release cost of the resident set,
	 * the request released, every slot unloaded and the manager and session ended. Call BuildAll first.
	 */
	SLoadPassResult RunLoadPass ()
	{
		SLoadPassResult result;
		if (!IsOk() || !Set.bBuilt)
		{
			result.Error = IsOk() ? FString("BuildAll did not run") : Error;
			return result;
		}
		Table.StartUp();
		assets::SStreamableDesc desc;
		desc.Catalog = Catalog.get();
		desc.Dispatcher = Dispatcher.get();
		desc.BuildProvider = Service.get();
		desc.WorkerPool = &Pool;
		desc.Heap = &Heap;
		auto manager = std::make_unique<assets::CStreamableManager>(desc);
		assets::SetDataTypesPool(&assets::GetCpuDataPool(*manager));   // as the asset stage does (K6)

		const memory::CMemoryPool* tlsf = memory::CMemoryPool::GetPrimaryInstance();
		const auto cpuBytes = [&] () { return Heap.GetTotal().Bytes + (tlsf != nullptr ? tlsf->GetAllocatedBytes() : 0u); };
		const uint64 baseline = cpuBytes();
		uint64 peak = baseline;
		const assets::SIoDispatcherStats ioBefore = Dispatcher->GetStats();

		const double cpuStart = GetThreadCpuSeconds();
		const double start = NowSeconds();
		assets::CStreamableHandle handle = manager->Request(Set.Ids, assets::ELoadPriority::High);
		result.RequestMs = (NowSeconds() - start) * 1000.0;
		peak = std::max(peak, cpuBytes());
		const bool bComplete = manager->PumpUntil([&] ()
		{
			peak = std::max(peak, cpuBytes());
			++result.Samples;
			return handle.IsComplete();
		}, 600.0);
		const double end = NowSeconds();
		const double cpuEnd = GetThreadCpuSeconds();

		result.LoadMs = (end - start) * 1000.0;
		result.MainThreadMs = cpuStart >= 0.0 && cpuEnd >= 0.0 ? (cpuEnd - cpuStart) * 1000.0 : -1.0;
		result.PeakCpuBytes = peak - baseline;
		result.ResidentCpuBytes = assets::GetCpuDataPool(*manager).GetResidentBytes();
		const assets::SIoDispatcherStats ioAfter = Dispatcher->GetStats();
		result.FilesOpened = ioAfter.FilesOpened - ioBefore.FilesOpened;
		result.OpenTaskMs = (ioAfter.OpenTaskSeconds - ioBefore.OpenTaskSeconds) * 1000.0;

		for (uint32 i = 0u; i < Set.Count; ++i)
		{
			const assets::HAsset slot = handle.GetSlot(i);
			if (assets::detail::GetState(slot) != assets::EAssetState::Ready)
			{
				++result.NotReady;
				continue;
			}
			const auto* data = static_cast<const SSmallData*>(assets::detail::GetPayload(slot));
			const bool bMatches = data != nullptr && data->Count == ExpectedCount(i) && data->Weight == ExpectedWeight(i)
				&& data->Ratio == ExpectedRatio(i) && data->bEnabled == ExpectedEnabled(i) && data->Kind == ExpectedKind(i)
				&& data->Name == ExpectedName(i) && data->Next.Id == Set.Ids[(i + 1u) % Set.Count];
			result.Mismatches += bMatches ? 0u : 1u;
		}

		// The bookkeeping of a request over resident assets: it completes at once, and its release drops one ref each.
		std::vector<double> requestRelease;
		for (uint32 repeat = 0u; repeat < 5u; ++repeat)
		{
			const double at = NowSeconds();
			assets::CStreamableHandle again = manager->Request(Set.Ids, assets::ELoadPriority::High);
			const bool bAtOnce = again.IsComplete();
			again.Release();
			requestRelease.push_back((NowSeconds() - at) * 1e9);
			if (!bAtOnce)
			{
				result.Error = "a request of the resident set did not complete at once";
			}
		}
		std::sort(requestRelease.begin(), requestRelease.end());
		result.RequestReleaseNs = requestRelease[requestRelease.size() / 2u];

		handle.Release();
		(void)test::CStreamableTestAccess::Engine(*manager).UnloadAll();
		manager.reset();
		(void)Dispatcher->DrainCompletions([] (assets::SIoGroupResult&) {});
		assets::SetDataTypesPool(nullptr);
		const uint32 leaked = Table.ShutDown();

		if (!bComplete)
		{
			result.Error = "the request did not complete within 600 s";
		}
		else if (leaked != 0u)
		{
			result.Error = FString::Format("{} slot(s) still held a count at the session's end", leaked);
		}
		result.bOk = result.Error.IsEmpty() && result.NotReady == 0u && result.Mismatches == 0u;
		return result;
	}

	// Declared first, destroyed last: the type outlives everything that reads or holds its values.
	test::CScopedTestTypes Types { test::TypeDescOf<SSmallData>() };
	SDataAssetSet& Set;
	assets::CDerivedDataCache Ddc;
	jobs::CWorkerPool Pool;
	std::unique_ptr<assets::CAssetRegistry> Registry;
	assets::CAssetHeap Heap;
	assets::CSlotTable Table { 64u * 1024u };
	std::unique_ptr<platform::IIoBackend> Backend;
	std::unique_ptr<assets::CDdcChunkSource> Source;
	std::unique_ptr<assets::CIoDispatcher> Dispatcher;
	std::unique_ptr<assets::CRegistryCatalog> Catalog;
	std::unique_ptr<assets::CBuildService> Service;

private:
	FString Error;
	double ScanSeconds = 0.0;
};


// ---------------- N6's method, shared with D6c's DirectStorage twin ----------------

inline constexpr const char* BenchmarkPrefix = "[streaming]";

[[nodiscard]] inline double Median (std::vector<double> Values)
{
	if (Values.empty())
	{
		return 0.0;
	}
	std::sort(Values.begin(), Values.end());
	return Values[Values.size() / 2u];
}

[[nodiscard]] inline FString DescribePass (const SLoadPassResult& Pass)
{
	return FString::Format("{} (not Ready {}, mismatches {})", Pass.Error, Pass.NotReady, Pass.Mismatches);
}

// The figures of the warm-DDC load, one budget each (MainThreadUsPerAsset is not reported where no thread clock exists).
struct SWarmLoadBudgets
{
	assets::bench::SBudget LoadMs;
	assets::bench::SBudget MainThreadUsPerAsset;
	assets::bench::SBudget RequestReleaseNsPerAsset;
	assets::bench::SBudget PeakCpuMB;
	assets::bench::SBudget ResidentCpuMB;
};

/**
 * The warm-DDC load of Count assets over Desc's backend (inside a test, after FRT_TEST_MEMORY_POOL): the set, a runtime,
 * BuildAll, one untimed warm-up pass, then 5 passes, every one checked; the medians reported through CheckBudget as
 * LoadMs, MainThreadUsPerAsset, RequestReleaseNsPerAsset, PeakCpuMB, ResidentCpuMB and OpenTaskMs (unbudgeted), with the
 * files opened and the peak's ratio to §8.7's 1.1 x resident as a note. A failure is a gtest failure of the caller.
 */
inline void MeasureWarmDdcLoad (uint32 Count, const SWarmLoadBudgets& Budgets, SDataAssetRuntimeDesc Desc = {})
{
	using assets::bench::CheckBudget;
	const char* const prefix = BenchmarkPrefix;
	SDataAssetSet& set = GetDataAssetSet(Count);
	ASSERT_EQ(set.DocumentFiles, 2u * Count) << "documents and metas written";
	CDataAssetRuntime runtime(set, std::move(Desc));
	ASSERT_TRUE(runtime.IsOk()) << runtime.GetError().CStr();
	ASSERT_TRUE(runtime.BuildAll()) << runtime.GetError().CStr();

	const SLoadPassResult warmUp = runtime.RunLoadPass();
	ASSERT_TRUE(warmUp.bOk) << "warm-up: " << DescribePass(warmUp).CStr();
	std::vector<double> load;
	std::vector<double> mainThread;
	std::vector<double> requestRelease;
	std::vector<double> peak;
	std::vector<double> resident;
	std::vector<double> openTasks;
	std::vector<double> filesOpened;
	for (uint32 pass = 0u; pass < 5u; ++pass)
	{
		const SLoadPassResult result = runtime.RunLoadPass();
		ASSERT_TRUE(result.bOk) << "pass " << pass << ": " << DescribePass(result).CStr();
		load.push_back(result.LoadMs);
		mainThread.push_back(result.MainThreadMs);
		requestRelease.push_back(result.RequestReleaseNs);
		peak.push_back(static_cast<double>(result.PeakCpuBytes));
		resident.push_back(static_cast<double>(result.ResidentCpuBytes));
		openTasks.push_back(result.OpenTaskMs);
		filesOpened.push_back(static_cast<double>(result.FilesOpened));
		std::printf("%s   pass %u: %.3f ms (the Request call %.3f ms), main thread %.3f ms, %u wait rounds, %llu files opened\n", prefix, pass,
			result.LoadMs, result.RequestMs, result.MainThreadMs, result.Samples, static_cast<unsigned long long>(result.FilesOpened));
	}

	constexpr double MB = 1024.0 * 1024.0;
	const double count = static_cast<double>(Count);
	CheckBudget(prefix, "LoadMs", Median(load), Budgets.LoadMs, "ms", "(median of 5 passes, each a new manager, after a warm-up pass)");
	const double mainThreadMs = Median(mainThread);
	if (mainThreadMs >= 0.0)
	{
		CheckBudget(prefix, "MainThreadUsPerAsset", mainThreadMs * 1000.0 / count, Budgets.MainThreadUsPerAsset, "us", "(the main thread's CPU time)");
	}
	else
	{
		std::printf("%s MainThreadUsPerAsset not measured: no thread clock on this platform\n", prefix);
	}
	CheckBudget(prefix, "RequestReleaseNsPerAsset", Median(requestRelease) / count, Budgets.RequestReleaseNsPerAsset, "ns",
		"(a request of the resident set, complete at once, and its release)");
	const double peakMB = Median(peak) / MB;
	const double residentMB = Median(resident) / MB;
	CheckBudget(prefix, "PeakCpuMB", peakMB, Budgets.PeakCpuMB, "MB", "(CAssetHeap + TLSF above the pass's start, sampled at every wait round)");
	CheckBudget(prefix, "ResidentCpuMB", residentMB, Budgets.ResidentCpuMB, "MB", "(the CpuData pool's charge at all-Ready)");
	CheckBudget(prefix, "OpenTaskMs", Median(openTasks), assets::bench::SBudget {}, "ms", "(the dispatcher's open tasks, summed)");
	std::printf("%s note: %.0f files opened per pass; peak / resident = %.3f (§8.7: <= 1.1, %s)\n", prefix, Median(filesOpened),
		residentMB > 0.0 ? peakMB / residentMB : 0.0, residentMB > 0.0 && peakMB <= 1.1 * residentMB ? "met" : "MISSED");
	EXPECT_GT(residentMB, 0.0) << "every payload is charged to the CpuData pool";
}
}
