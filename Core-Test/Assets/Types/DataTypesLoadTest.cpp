// H6's runtime data types through G6's streamable manager (Assets/Types/{DataAssetType,DataTableType,RawType}.h,
// Assets/Runtime/StreamableManager.h; AssetManager-Design §8.5, §8.9, §8.13, §11.3; M6 decisions 22, 23, 55; piece H6b):
// the load-level versions of H6's driver tests (DataTypeDriver.h). The in-process tests run CStreamableTestWorld (the fake
// catalog, CFakeIoBackend, a CDdcChunkSource of its own) with its manager made again over Core's asset types, whose
// frt.DataAsset, frt.DataTable and frt.Raw are H6's loaders, and the chunks the DataTable and DataAsset builders write.
// Invariants:
// - POD rows load in place through the manager: the table's rows point into the CAssetHeap block the Header chunk was read
//   (or, stored zstd, decompressed) into, no row block; a worker-constructible row type that is no POD gets a row block;
// - rows no worker may construct finalize across several frame Pumps with Continue under a finalize budget, the row
//   type's empty table serving meanwhile, and publish once with every row built, references canonical (decision 22);
// - a worker-constructible data asset is constructed on one of the manager's workers (Decode), the other in Finalize on
//   the main thread (thread ids compared);
// - a cooked stream that names an import outside its table is LOAD004, logged once with its instigator chain (the
//   requested owner first), however often the asset is requested again; the failed slot serves its type's default
//   instance (decision 23) and its owner still loads;
// - Core-TestGame's .testblob records (frt.Raw, built by its game builder Test.Blob) load through CRawType with the
//   source's bytes reversed, over the dev pipeline (the registry, C6's build service, the registry catalog, the
//   blocking backend); a reload of the same module image keeps the held ones Ready and unchanged and builds nothing (the
//   barrier), and a fresh load after it finds every step current and builds nothing (the same CodeStamp, decision 55).
//   It runs in a child process (60 s, then killed): a module barrier with a manager, a build service and a registry
//   listening could deadlock.
//   Debug and Development only (Release is monolithic: no game DLL, no build service).
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <thread>
#include <vector>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Assets/Runtime/FakeCatalog.h"
#include "Assets/Types/DataTypesTestTypes.h"
#include "Log/LogCapture.h"
#include "TestGame/TestGame.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/AssetTypes.h"
#include "Assets/Catalog/RegistryCatalog.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Pipeline/Builders/DataAssetBuilder.h"
#include "Assets/Pipeline/Builders/DataTableBuilder.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Runtime/SlotApi.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Types/CookedContainer.h"
#include "Assets/Types/DataAssetType.h"
#include "Assets/Types/DataTable.h"
#include "Assets/Types/DataTableType.h"
#include "Assets/Types/RawType.h"
#include "BuildConfig.h"
#include "Engine/Engine.h"
#include "Engine/GameModule.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/IoBackend.h"
#include "Platform/Platform.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::datatypes;


namespace
{
// ---------------- The in-process world ----------------


/**
 * G6's test world (CStreamableTestWorld: its heap, fake I/O, slot table, worker pool, chunk source, dispatcher and fake
 * catalog) with its manager made again over Core's asset types (SStreamableDesc::AssetTypes null: CAssetTypeRegistry::Get(),
 * where frt.DataAsset, frt.DataTable and frt.Raw run H6's loaders) instead of the test family's local registry. The world's
 * own manager goes first: one manager at a time. Shut down by the world (UnloadAll, drains, the slot table).
 */
struct SDataWorld
{
	explicit SDataWorld (const test::SStreamableWorldDesc& Desc = test::SStreamableWorldDesc { .Name = "Дані 数据" })
		: Base(Desc)
	{
		Base.Manager.reset();
		SStreamableDesc desc;
		desc.Catalog = &Base.Catalog;
		desc.Dispatcher = &Base.Dispatcher;
		desc.WorkerPool = &Base.Pool;
		desc.Heap = &Base.Heap;
		Base.Manager = std::make_unique<CStreamableManager>(desc);
	}

	// Publishes Header as Id's only chunk (stored as is, or as one zstd frame) and describes Id to the catalog: Core's
	// AssetType, the reflected Type and RowType, and Path, its debug name (the instigator chain's).
	void AddCooked (
		SAssetId64 Id,
		EAssetTypeIndex AssetType,
		reflect::TypeId Type,
		reflect::TypeId RowType,
		FStringView Path,
		std::span<const uint8> Header,
		EChunkCodec Codec = EChunkCodec::None)
	{
		Base.AddAsset(
			Id, AssetType, { FString(reinterpret_cast<const char*>(Header.data()), Header.size()) }, Codec, Type);
		Base.Catalog.Add(Id, AssetType, Type, Path, RowType);
	}

	[[nodiscard]] CStreamableManager& Get () { return Base.Get(); }

	// Requests Id at High and waits (10 s at most) for the request, then one frame Pump publishes.
	[[nodiscard]] CStreamableHandle Load (SAssetId64 Id)
	{
		CStreamableHandle handle = Base.Get().Request(std::span<const SAssetId64>(&Id, 1u), ELoadPriority::High);
		EXPECT_TRUE(handle.WaitUntilComplete(10.0)) << "the load did not complete within 10 s";
		Base.Pump();
		return handle;
	}

	[[nodiscard]] uint32 CountChanges (SAssetId64 Id, EAssetChange Change)
	{
		uint32 count = 0u;
		for (const SStreamableChange& change : Base.Get().GetChanges())
		{
			count += change.Id == Id && change.Change == Change ? 1u : 0u;
		}
		return count;
	}

	test::CStreamableTestWorld Base;
};


/**
 * The empty tables DataTableType keeps by row type, process-wide (DataTableType.cpp): released when a test that loads tables
 * starts, so no test before it changes what it counts, and when it ends, however it ends (an ASSERT's return included), so
 * it leaves none to the tests after it. Made after STypes and before the world, whose slots are unloaded before the tables
 * they served go.
 */
struct STablePlaceholderScope
{
	STablePlaceholderScope () { (void)ReleaseTablePlaceholders(false); }
	~STablePlaceholderScope () { (void)ReleaseTablePlaceholders(false); }
	STablePlaceholderScope (const STablePlaceholderScope&) = delete;
	STablePlaceholderScope& operator= (const STablePlaceholderScope&) = delete;
};


// The canonical id of an asset whose documents name it by GUID Text (sub-id 0): what self-imports resolve to.
SAssetId64 IdOfGuid (const char* Text)
{
	return MakeAssetId64(SAssetId { MakeGuid(Text), 0u });
}

std::vector<uint8> BuildTable (FStringView Text, const char* Guid, reflect::TypeId RowType)
{
	CFakeBuildContext context(
		Text, "/Project/Data/Table.frt", MakeGuid(Guid), reflect::core_types::Get().DataTable, RowType);
	std::optional<std::vector<uint8>> header = BuildHeader(GetDataTableBuilder(), context);
	EXPECT_TRUE(header.has_value()) << context.Describe().CStr();
	return header.value_or(std::vector<uint8> {});
}

std::vector<uint8> BuildDataAsset (FStringView Text, const char* Guid, reflect::TypeId Type)
{
	CFakeBuildContext context(Text, "/Project/Data/Asset.frt", MakeGuid(Guid), Type);
	std::optional<std::vector<uint8>> header = BuildHeader(GetDataAssetBuilder(), context);
	EXPECT_TRUE(header.has_value()) << context.Describe().CStr();
	return header.value_or(std::vector<uint8> {});
}

/**
 * The ids (HashThisThread) of every worker of Pool: one task per thread, each waiting (5 s at most) until all of them
 * started, so no two run on one thread. Called before anything else uses the pool.
 */
std::set<uint64> CollectWorkerThreads (jobs::CWorkerPool& Pool)
{
	const uint32 count = Pool.GetThreadCount();
	std::mutex mutex;
	std::set<uint64> threads;
	std::atomic<uint32> started { 0u };
	std::atomic<uint32> finished { 0u };
	for (uint32 i = 0u; i < count; ++i)
	{
		(void)Pool.Submit(jobs::EWorkPriority::High, jobs::NoCancelGroup, [&]
		{
			{
				const std::lock_guard lock(mutex);
				threads.insert(HashThisThread());
			}
			started.fetch_add(1u);
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
			while (started.load() < count && std::chrono::steady_clock::now() < deadline)
			{
				std::this_thread::yield();
			}
			finished.fetch_add(1u);
		});
	}
	EXPECT_TRUE(Pool.PumpUntil([&] { return finished.load() == count; }, 10.0));
	return threads;
}

uint32 CountLines (const test::CLogCapture& Capture, FStringView Text)
{
	uint32 count = 0u;
	for (const test::CLogCapture::SEntry& entry : Capture.GetEntries())
	{
		count += entry.Line.Contains(Text) ? 1u : 0u;
	}
	return count;
}

constexpr const char* PodGuid = "1e5a7c9b3d2f4e6a8b0c1d2e3f4a5b61";
constexpr const char* PodZstdGuid = "2f6b8d0c4e3a4f7b9c1d2e3f4a5b6c72";
constexpr const char* LabelGuid = "3a7c9e1d5f4b4a8cad2e3f4a5b6c7d83";
constexpr const char* ProbeGuid = "4b8d0f2e6a5c4b9dbe3f4a5b6c7d8e94";
constexpr const char* HeavyProbeGuid = "5c9e1a3f7b6d4cae8f4a5b6c7d8e9fa5";
constexpr const char* ArsenalGuid = "6dafb2c4a8c74dbf9a5b6c7d8e9fa0b6";
constexpr const char* RifleGuid = "7eb0c3d5b9d84ec0ab6c7d8e9fa0b1c7";
constexpr const char* CanonicalTargetGuid = "8fc1d4e6cae94fd1bc7d8e9fa0b1c2d8";

const FStringView PodRows =
	"$type: frt.DataTable\n"
	"$rowType: H6Test.PodRow\n"
	"Defaults: { Tier: 2 }\n"
	"Rows:\n"
	"  Heavy: { bRare: true, Damage: 40, Weight: 3.5, Grade: Epic, Tier: 3, Offset: { X: 1, Y: -2 }, Bias: Low }\n"
	"  Light: ~\n"
	"  Medium: { Damage: 20, Grade: Rare }\n";
}


// ---------------- POD rows in place ----------------

TEST(DataTypesLoadTest, PodRowsLoadInPlaceInTheBlockTheHeaderChunkWasReadIntoAndOtherRowsGetARowBlock)
{
	FRT_TEST_MEMORY_POOL();
	STypes types;
	ASSERT_TRUE(types.Scope.IsRegistered());
	const STablePlaceholderScope placeholders;
	const reflect::TypeId tableType = reflect::core_types::Get().DataTable;
	const std::vector<uint8> pod = BuildTable(PodRows, PodGuid, types.PodRow);
	const std::vector<uint8> podZstd = BuildTable(PodRows, PodZstdGuid, types.PodRow);
	FString labels("$type: frt.DataTable\n$rowType: H6Test.LabelRow\nRows:\n");
	for (uint32 i = 0u; i < 20u; ++i)
	{
		labels.AppendFormat("  L{:02}: {{ Label: \"Мітка {}\", Order: {} }}\n", i, i, i);
	}
	const std::vector<uint8> label = BuildTable(labels.View(), LabelGuid, types.LabelRow);
	ASSERT_FALSE(pod.empty() || podZstd.empty() || label.empty());
	SCookedDataView view;
	STablePayloadHeader podHeader;
	ASSERT_TRUE(ReadCookedDataChunk(pod, view) && ReadTablePayloadHeader(view.Payload, podHeader));
	ASSERT_EQ(podHeader.Flags, TableRowsInPlace) << "PodRow's rows are written in their in-memory layout";
	const uint32 rowsAt = view.PayloadOffset + podHeader.RowsOffset;

	{
		SDataWorld world;
		world.AddCooked(
			IdOfGuid(PodGuid), EAssetTypeIndex::DataTable, tableType, types.PodRow, "/Project/Data/Набої.frt", pod);
		world.AddCooked(
			IdOfGuid(PodZstdGuid), EAssetTypeIndex::DataTable, tableType, types.PodRow, "/Project/Data/Набої.zstd.frt",
			podZstd, EChunkCodec::Zstd);
		world.AddCooked(
			IdOfGuid(LabelGuid), EAssetTypeIndex::DataTable, tableType, types.LabelRow, "/Project/Data/Мітки.frt",
			label);

		for (const char* guid : { PodGuid, PodZstdGuid })
		{
			SCOPED_TRACE(guid == PodGuid ? "stored as is" : "stored as one zstd frame");
			const std::vector<uint8>& header = guid == PodGuid ? pod : podZstd;
			const CStreamableHandle handle = world.Load(IdOfGuid(guid));
			const TAssetPtr<TDataTable<SPodRow>> table = handle.Get<TDataTable<SPodRow>>();
			ASSERT_TRUE(table.IsValid());
			ASSERT_TRUE(table.IsReady()) << FString(world.Base.Table.GetErrorText(table.GetSlot())).CStr();
			EXPECT_EQ(world.CountChanges(IdOfGuid(guid), EAssetChange::Published), 1u);
			ASSERT_EQ(table->GetCount(), 3u);
			EXPECT_EQ(table->Find("Heavy")->Damage, 40);
			EXPECT_EQ(table->Find("Light")->Tier, 2u) << "Defaults: under a row of C++ defaults";
			EXPECT_EQ(table->Find("Medium")->Grade, EGrade::Rare);

			// In place: the rows lie in the live block that holds the whole Header chunk as the decoder saw it (read, or
			// decompressed), at the payload's row offset - a pointer into that block, no row block, no copy.
			const auto* const rows = static_cast<const uint8*>(table->GetRowData());
			const uint8* const chunk = rows - rowsAt;
			const uint64 rowsSerial = CAssetHeap::GetLiveSerial(rows, 3u * sizeof(SPodRow));
			EXPECT_NE(rowsSerial, 0u) << "the rows lie in a live CAssetHeap block";
			EXPECT_EQ(CAssetHeap::GetLiveSerial(chunk, header.size()), rowsSerial)
				<< "the block the Header chunk is in";
			EXPECT_EQ(std::memcmp(chunk, header.data(), header.size()), 0) << "its bytes are the Header chunk's";
			EXPECT_EQ(table->GetResidentBytes(), header.size() + sizeof(CDataTable))
				<< "the chunk and the table object: no row block";
		}

		// A row type a worker constructs but that is no POD: its rows are built into a row block of their own.
		const CStreamableHandle handle = world.Load(IdOfGuid(LabelGuid));
		const TAssetPtr<TDataTable<SLabelRow>> table = handle.Get<TDataTable<SLabelRow>>();
		ASSERT_TRUE(table.IsReady()) << FString(world.Base.Table.GetErrorText(table.GetSlot())).CStr();
		ASSERT_EQ(table->GetCount(), 20u);
		EXPECT_EQ(table->Find("L07")->Label, FStringView("Мітка 7"));
		EXPECT_EQ(table->GetResidentBytes(), label.size() + sizeof(CDataTable) + 20u * sizeof(SLabelRow))
			<< "the chunk, the table and a row block";
	}
	EXPECT_EQ(GetTablePlaceholderCount(), 2u) << "PodRow's and LabelRow's empty tables served while they loaded";
}

// A table without rows, built as the build service builds it (no row names its type to the step; the document does), loads
// as a table of the row type its catalog entry names, for rows in place and for rows in a block of their own.
TEST(DataTypesLoadTest, AnEmptyTableLoadsAsATableOfItsRowType)
{
	FRT_TEST_MEMORY_POOL();
	STypes types;
	ASSERT_TRUE(types.Scope.IsRegistered());
	const STablePlaceholderScope placeholders;
	const reflect::TypeId tableType = reflect::core_types::Get().DataTable;
	const std::vector<uint8> pod =
		BuildTable("$type: frt.DataTable\n$rowType: H6Test.PodRow\n", PodGuid, reflect::InvalidTypeId);
	const std::vector<uint8> label =
		BuildTable("$type: frt.DataTable\n$rowType: H6Test.LabelRow\nRows: {}\n", LabelGuid, reflect::InvalidTypeId);
	ASSERT_FALSE(pod.empty() || label.empty());
	SDataWorld world;
	world.AddCooked(
		IdOfGuid(PodGuid), EAssetTypeIndex::DataTable, tableType, types.PodRow, "/Project/Data/Порожня.frt", pod);
	world.AddCooked(
		IdOfGuid(LabelGuid), EAssetTypeIndex::DataTable, tableType, types.LabelRow, "/Project/Data/Порожня 2.frt",
		label);

	const CStreamableHandle podHandle = world.Load(IdOfGuid(PodGuid));
	const TAssetPtr<TDataTable<SPodRow>> podTable = podHandle.Get<TDataTable<SPodRow>>();
	ASSERT_TRUE(podTable.IsReady()) << FString(world.Base.Table.GetErrorText(podTable.GetSlot())).CStr();
	EXPECT_EQ(podTable->GetCount(), 0u);
	EXPECT_EQ(podTable->Find("Heavy"), nullptr);
	EXPECT_EQ(podTable->GetRowTypeId(), types.PodRow);

	const CStreamableHandle labelHandle = world.Load(IdOfGuid(LabelGuid));
	const TAssetPtr<TDataTable<SLabelRow>> labelTable = labelHandle.Get<TDataTable<SLabelRow>>();
	ASSERT_TRUE(labelTable.IsReady()) << FString(world.Base.Table.GetErrorText(labelTable.GetSlot())).CStr();
	EXPECT_EQ(labelTable->GetCount(), 0u);
	EXPECT_EQ(labelTable->GetRowTypeId(), types.LabelRow);
}


// ---------------- Rows built in Finalize, across Pumps ----------------

// A frame's finalize budget (FinalizeBudgetMs, 0.02 ms) against rows no worker may construct (TArray, references). The
// interactive Finalize builds rows in steps of TableMinRowsPerStep and returns Continue at the first step end past the
// frame's deadline, so the table spans frames only while building all of its rows but the last step takes longer than the
// budget. For 2000 rows to fit in one frame a row would have to cost under 10 ns (52 ns for Debug's 400). Measured with
// other builds running (the test prints the rows a frame): 0.13-0.27 us in Development and Release (75-165 rows a frame,
// 11-26 frames end Finalizing) and over 1.25 us in Debug (16 rows a frame, the least; 24 frames) - a margin of over 10
// times. The budget cannot go much lower instead: the pass checks the deadline before each slot too, so a budget below its
// own overhead finalizes nothing in any frame.
TEST(DataTypesLoadTest, RowsNoWorkerMayConstructFinalizeAcrossSeveralPumpsWithContinueWhileTheEmptyTableServes)
{
	FRT_TEST_MEMORY_POOL();
	STypes types;
	ASSERT_FALSE(reflect::CTypeRegistry::Get().Get(types.GearRow)->bWorkerConstructible);
	const STablePlaceholderScope placeholders;
	constexpr uint32 RowCount = FRT_BUILD_DEBUG ? 400u : 2000u;   // Debug's rows cost more: 400 give it the same margin
	constexpr double FinalizeBudgetMs = 0.02;
	FString text = FString::Format(
		"$type: frt.DataTable\n$rowType: H6Test.GearRow\nDefaults: {{ Target: {{ $asset: {0} }}, Parts: [7] }}\nRows:\n",
		TargetGuid);
	for (uint32 i = 0u; i < RowCount; ++i)
	{
		text.AppendFormat(
			"  G{:04}: {{ Name: \"Деталь {}\", Count: {}, Parts: [{}, {}], Link: {{ $asset: {}, row: L{} }}, Notes: hidden }}\n",
			i, i, i, i, i + 1u, TableGuid, i);
	}
	const std::vector<uint8> header = BuildTable(text.View(), TableGuid, types.GearRow);
	ASSERT_FALSE(header.empty());
	const reflect::TypeId tableType = reflect::core_types::Get().DataTable;
	const SAssetId64 id = TableId();
	const SAssetId64 canonical = IdOfGuid(CanonicalTargetGuid);

	{
		SDataWorld world;
		world.AddCooked(
			id, EAssetTypeIndex::DataTable, tableType, types.GearRow, "/Project/Data/Спорядження.frt", header);
		// Decision 22 through the manager: the rows' Target names an alias of another record, so their payload holds it.
		world.Base.Catalog.Add(canonical, EAssetTypeIndex::DataAsset, types.Target, "/Project/Data/Ціль.frt");
		world.Base.Catalog.AddAlias(TargetId(), canonical);
		const void* const placeholder =
			GetDataTableType().GetPlaceholder(EPlaceholder::Loading, tableType, types.GearRow);

		CStreamableHandle handle = world.Get().Request(std::span<const SAssetId64>(&id, 1u));
		const HAsset slot = handle.GetSlot();
		const TAssetPtr<TDataTable<SGearRow>> table = handle.Get<TDataTable<SGearRow>>();
		ASSERT_TRUE(table.IsValid());
		uint32 framesFinalizing = 0u;
		uint32 framesBuilding = 0u;
		uint32 published = 0u;
		uint32 placeholderMisses = 0u;
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
		while (published == 0u && std::chrono::steady_clock::now() < deadline)
		{
			world.Base.Pump(FinalizeBudgetMs);
			published += world.CountChanges(id, EAssetChange::Published);
			const EAssetState state = world.Base.StateOf(slot);
			if (state == EAssetState::Finalizing)
			{
				// Finalize returned Continue in this frame: the slot still serves the row type's empty table, never the
				// rows built so far.
				++framesFinalizing;
				placeholderMisses += table.Get() != placeholder || table->GetCount() != 0u ? 1u : 0u;
			}
			else if (state != EAssetState::Ready && state != EAssetState::Failed)
			{
				++framesBuilding;
				std::this_thread::sleep_for(std::chrono::microseconds(200));   // reading or decoding: give the threads a moment
			}
			else
			{
				break;
			}
		}
		std::printf(
			"[          ] %u frame(s) ended with the table Finalizing (Continue), about %u rows a frame; %u reading or decoding\n",
			framesFinalizing, RowCount / (framesFinalizing + 1u), framesBuilding);
		ASSERT_TRUE(table.IsReady()) << FString(world.Base.Table.GetErrorText(slot)).CStr();
		EXPECT_EQ(published, 1u) << "published once, in the frame its last Continue ended";
		EXPECT_GE(framesFinalizing, 1u) << "Finalize must have returned Continue at the end of a frame at least once";
		EXPECT_EQ(placeholderMisses, 0u) << "while it finalizes, the slot serves GearRow's empty table";
		ASSERT_EQ(table->GetCount(), RowCount);
		for (uint32 i = 0u; i < RowCount; ++i)
		{
			const SGearRow& row = table->GetRows()[i];
			ASSERT_EQ(row.Count, static_cast<int32>(i));
			ASSERT_EQ(row.Parts.Count(), 2u);
			EXPECT_EQ(row.Parts[1], static_cast<int32>(i + 1u));
			EXPECT_EQ(row.Target.Id, canonical)
				<< "Defaults: gives the reference, the catalog's alias makes it canonical";
			EXPECT_EQ(row.Link.Table, id) << "its own table: the zero-GUID import, resolved to the slot's id";
			EXPECT_EQ(row.Link.RowId, RowIdOf(FString::Format("L{}", i).View()));
			EXPECT_TRUE(row.Notes.IsEmpty()) << "EditorOnly";
		}
		EXPECT_EQ(table->Find("G0123")->Name, FStringView("Деталь 123"));
	}
	EXPECT_EQ(GetTablePlaceholderCount(), 1u) << "GearRow's empty table served while it finalized";
}


// ---------------- Which thread constructs a data asset ----------------

TEST(DataTypesLoadTest, AWorkerConstructibleDataAssetIsBuiltOnAWorkerAndTheOtherInFinalizeOnTheMainThread)
{
	FRT_TEST_MEMORY_POOL();
	STypes types;
	ASSERT_TRUE(reflect::CTypeRegistry::Get().Get(types.Probe)->bWorkerConstructible);
	ASSERT_FALSE(reflect::CTypeRegistry::Get().Get(types.HeavyProbe)->bWorkerConstructible);
	const std::vector<uint8> probe = BuildDataAsset("$type: H6Test.Probe\nValue: 5\n", ProbeGuid, types.Probe);
	const std::vector<uint8> heavy =
		BuildDataAsset("$type: H6Test.HeavyProbe\nValues: [1, 2, 3]\n", HeavyProbeGuid, types.HeavyProbe);
	ASSERT_FALSE(probe.empty() || heavy.empty());
	const uint64 main = HashThisThread();

	SDataWorld world;
	const std::set<uint64> workers = CollectWorkerThreads(world.Base.Pool);
	ASSERT_EQ(workers.size(), world.Base.Pool.GetThreadCount());
	ASSERT_FALSE(workers.contains(main));
	world.AddCooked(
		IdOfGuid(ProbeGuid), EAssetTypeIndex::DataAsset, types.Probe, reflect::InvalidTypeId, "/Project/Data/Зонд.frt",
		probe);
	world.AddCooked(
		IdOfGuid(HeavyProbeGuid), EAssetTypeIndex::DataAsset, types.HeavyProbe, reflect::InvalidTypeId,
		"/Project/Data/Важкий.frt", heavy);

	GetProbeThread().store(0u);
	{
		const CStreamableHandle handle = world.Load(IdOfGuid(ProbeGuid));
		const TAssetPtr<SProbe> payload = handle.Get<SProbe>();
		ASSERT_TRUE(payload.IsReady()) << FString(world.Base.Table.GetErrorText(payload.GetSlot())).CStr();
		EXPECT_EQ(payload->Value, 5);
		EXPECT_TRUE(workers.contains(GetProbeThread().load()))
			<< "constructed in Decode, on one of the manager's workers";
	}
	GetProbeThread().store(0u);
	{
		const CStreamableHandle handle = world.Load(IdOfGuid(HeavyProbeGuid));
		const TAssetPtr<SHeavyProbe> payload = handle.Get<SHeavyProbe>();
		ASSERT_TRUE(payload.IsReady()) << FString(world.Base.Table.GetErrorText(payload.GetSlot())).CStr();
		EXPECT_EQ(payload->Values.Count(), 3u);
		EXPECT_EQ(GetProbeThread().load(), main) << "a TArray: constructed in Finalize, on the main thread";
	}
}


// ---------------- LOAD004 ----------------

TEST(DataTypesLoadTest, Load004IsLoggedOnceWithItsInstigatorChainAndTheFailedSlotServesItsTypesDefaultInstance)
{
	FRT_TEST_MEMORY_POOL();
	STypes types;
	// The rifle's stream names import 0 (its Muzzle), but its table says it has none: a stream that does not read.
	std::vector<uint8> rifle = BuildDataAsset(
		FString::Format("$type: H6Test.Weapon\nDisplayName: Гвинтівка\nMuzzle: {{ $asset: {0} }}\n", TargetGuid).View(),
		RifleGuid, types.Weapon);
	ASSERT_EQ(ReadCookedLe(rifle, 12u, 4u), 1u);
	rifle[12] = 0u;
	const std::vector<uint8> arsenal = BuildDataAsset("$type: H6Test.Target\nValue: 3\n", ArsenalGuid, types.Target);
	ASSERT_FALSE(arsenal.empty());
	const SAssetId64 owner = IdOfGuid(ArsenalGuid);
	const SAssetId64 bad = IdOfGuid(RifleGuid);

	SDataWorld world;
	world.AddCooked(
		owner, EAssetTypeIndex::DataAsset, types.Target, reflect::InvalidTypeId, "/Project/Data/Арсенал.frt", arsenal);
	world.AddCooked(
		bad, EAssetTypeIndex::DataAsset, types.Weapon, reflect::InvalidTypeId, "/Project/Data/Гвинтівка.frt", rifle);
	world.Base.Catalog.AddHardDependency(owner, bad);
	test::CLogCapture capture;

	const CStreamableHandle first = world.Load(owner);
	const HAsset ownerSlot = first.GetSlot();
	const HAsset badSlot = world.Base.Table.Find(bad);
	ASSERT_TRUE(badSlot.IsValid()) << "the owner's load pinned its hard dependency";
	EXPECT_TRUE(assets::detail::IsReady(ownerSlot)) << "a failed hard dependency does not fail its owner";
	EXPECT_EQ(world.Base.StateOf(badSlot), EAssetState::Failed);
	EXPECT_EQ(world.CountChanges(bad, EAssetChange::Failed), 1u);
	EXPECT_EQ(CountLines(capture, "LOAD004"), 1u);
	EXPECT_EQ(CountLines(capture, "LOAD004 /Project/Data/Арсенал.frt → /Project/Data/Гвинтівка.frt: "), 1u)
		<< "the chain names the requested owner first";

	// Asked for again, directly and through its owner, it stays the one failure: nothing more is logged.
	const CStreamableHandle direct = world.Load(bad);
	EXPECT_TRUE(direct.HasFailures());
	const CStreamableHandle again = world.Load(owner);
	for (uint32 frame = 0u; frame < 5u; ++frame)
	{
		world.Base.Pump();
	}
	EXPECT_EQ(CountLines(capture, "LOAD004"), 1u);
	const FStringView why = world.Base.Table.GetErrorText(badSlot);
	EXPECT_TRUE(why.Contains("does not read")) << FString(why).CStr();

	// Decision 23: the Failed placeholder is the type's default instance.
	const TAssetPtr<SWeapon> weapon = direct.Get<SWeapon>();
	ASSERT_TRUE(weapon.IsValid());
	EXPECT_TRUE(weapon.HasFailed());
	EXPECT_EQ(static_cast<const void*>(weapon.Get()), reflect::CTypeRegistry::Get().GetDefaultInstance(types.Weapon));
	EXPECT_TRUE(weapon->DisplayName.IsEmpty());
}


// ---------------- Core-TestGame's .testblob records ----------------

#if FRT_WITH_DEV_TOOLS && !FRT_MONOLITHIC
namespace
{
// Below the project's content directory: three sizes of pseudo-random bytes (xorshift, seeded by the index), so no file is its
// own reverse.
constexpr FStringLiteral BlobFiles[] = { "Дані/Альфа.testblob", "Дані/Бета.testblob", "数据/伽马.testblob" };

std::vector<uint8> BlobBytes (uint32 Index)
{
	std::vector<uint8> bytes(300u + Index * 97u);
	uint64 state = 0x9E3779B97F4A7C15ull * (Index + 1u);
	for (uint8& byte : bytes)
	{
		state ^= state << 13u;
		state ^= state >> 7u;
		state ^= state << 17u;
		byte = static_cast<uint8>(state >> 24u);
	}
	return bytes;
}

[[noreturn]] void ExitChild (int Code, const char* Why)
{
	std::fprintf(stderr, "%s\n", Why);
	std::fflush(stdout);
	std::fflush(stderr);
	std::_Exit(Code);
}

SAssetId64 IdOfPath (const CAssetRegistry& Registry, FStringView MountPath)
{
	const CRegistryView& view = Registry.Live();
	SAssetData data;
	const std::optional<SRecordId> record = view.FindByPath(MountPath);
	return record && view.GetRecord(*record, data) ? data.Id64 : SAssetId64 {};
}

/**
 * "Core-Test --frt-test-child=data-types-testblob-reload <engine> <engine content> <engine config> <project> <project content>
 * <ddc>": Core-TestGame loaded through CGameModule (the core release listener first, as CEngine registers it), the
 * registry over the mounts, C6's build service over the DDC directory (BuildState under the project), the registry
 * catalog, A6's dispatcher over CBlockingIoBackend and a manager over Core's asset types. Three phases, one line each:
 *   1. the three blobs requested at once, from a cold DDC: built by Test.Blob, loaded through CRawType;
 *   2. while their request holds them, the same module image is loaded again (CGameModule::Load: the barrier, the same
 *      DLL) and the manager resumes; frames until the registry, the build service and the manager are idle (idle=1 says
 *      all three were, not the 30 s timeout). It checks the barrier: the held blobs stay Ready with their ContentVersion
 *      and nothing builds. A held frt.Raw slot is never Unbound; the build service's DrainChanged would name it for a
 *      reload had Test.Blob come back under another CodeStamp (StreamableBuildTest's reload test shows that case), so
 *      reloaded=0 builds=0 also says the same image kept the same stamp;
 *   3. the request released, the manager replaced (UnloadAll), the blobs requested again through the same service: each
 *      is ensured anew, so builds=0 with three hits is decision 55's check (the same image, the same CodeStamp, the same
 *      keys).
 * Then the module is unloaded (its hot-reload copy goes with it) and the child exits through _Exit: nothing else is torn
 * down.
 */
int RunTestBlobReload (std::span<const FString> Arguments)
{
	if (Arguments.size() != 6u)
	{
		return 2;
	}
	SMountRoots roots;
	roots.EngineDir = Arguments[0].ToPath();
	roots.EngineContentDir = Arguments[1].ToPath();
	roots.EngineConfigDir = Arguments[2].ToPath();
	roots.ProjectDir = Arguments[3].ToPath();
	const std::filesystem::path content = Arguments[4].ToPath();
	const CCoreModuleReleaseListener core;
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 4u, .Name = "FRT H6b" });
	CGameModule game(&pool);
	game.SetQuiet(true);
	if (!game.Load(test_game::ModuleName, test_game::GetTestBinariesDir()))
	{
		ExitChild(3, game.GetLoadError().CStr());
	}
	const platform::SCodeStamp firstStamp = game.GetCodeStamp();
	CDerivedDataCache ddc;
	if (!ddc.Open(Arguments[5].ToPath()))
	{
		ExitChild(4, "the DDC did not open");
	}
	SAssetRegistryDesc registryDesc;
	registryDesc.Mounts = std::make_shared<const CMountTable>(CMountTable::Resolve(roots, nullptr));
	registryDesc.Pool = &pool;
	auto* registry = new CAssetRegistry(std::move(registryDesc));   // never deleted: the process exits holding it
	registry->Start();
	if (!registry->WaitForInitialScan(60.0) || !test::WaitUntil([&]
		{
			pool.PumpCompletions();
			registry->Pump();
			return registry->IsIdle();
		}, std::chrono::seconds(60)))
	{
		ExitChild(5, "the registry did not settle");
	}
	auto* heap = new CAssetHeap();
	auto* table = new CSlotTable(4096u);
	table->StartUp();
	auto* source = new CDdcChunkSource(ddc.GetRoot());
	const std::unique_ptr<platform::IIoBackend> backend = platform::CreateBlockingIoBackend();
	auto* dispatcher = new CIoDispatcher(*backend, *source, pool, heap);
	auto* catalog = new CRegistryCatalog(*registry);
	SBuildServiceDesc serviceDesc;
	serviceDesc.Ddc = &ddc;
	serviceDesc.Registry = registry;
	serviceDesc.Pool = &pool;
	serviceDesc.ChunkSource = source;
	serviceDesc.Dispatcher = dispatcher;
	serviceDesc.Heap = heap;
	serviceDesc.StateRoot = roots.ProjectDir;
	serviceDesc.bWriter = true;
	FString error;
	std::unique_ptr<CBuildService> service = CreateBuildService(serviceDesc, &error);
	if (service == nullptr)
	{
		ExitChild(6, error.CStr());
	}
	const auto makeManager = [&] ()
	{
		SStreamableDesc desc;
		desc.Catalog = catalog;
		desc.Dispatcher = dispatcher;
		desc.BuildProvider = service.get();
		desc.WorkerPool = &pool;
		desc.Heap = heap;
		return std::make_unique<CStreamableManager>(desc);   // AssetTypes null: Core's, frt.Raw is CRawType
	};
	std::unique_ptr<CStreamableManager> manager = makeManager();
	uint64 frame = 0u;
	const auto pump = [&] () { test::CStreamableTestAccess::Engine(*manager).Pump(SPumpParams { ++frame, 1000.0 }); };

	std::vector<SAssetId64> ids;
	std::vector<std::vector<uint8>> reversed;
	uint32 rawRecords = 0u;
	for (const FStringLiteral file : BlobFiles)
	{
		const SAssetId64 id = IdOfPath(*registry, FString::Format("/Project/{}", FStringView(file)).View());
		const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(content / FStringView(file).ToPath());
		if (!id.IsValid() || !bytes)
		{
			ExitChild(7, "a blob has no record or no file");
		}
		const std::optional<SCatalogEntry> entry = catalog->Find(id);
		rawRecords += entry && entry->AssetType == EAssetTypeIndex::Raw ? 1u : 0u;
		ids.push_back(id);
		reversed.emplace_back(bytes->rbegin(), bytes->rend());
	}
	// How many of the slots serve the source reversed, through CRawType's payload.
	const auto countReversed = [&] (const CStreamableHandle& Handle)
	{
		uint32 count = 0u;
		for (uint32 i = 0u; i < static_cast<uint32>(ids.size()); ++i)
		{
			const HAsset slot = Handle.GetSlot(i);
			const auto* payload = assets::detail::IsReady(slot)
				? static_cast<const SRawPayload*>(assets::detail::GetPayload(slot))
				: nullptr;
			count += payload != nullptr
					&& std::equal(payload->Bytes.begin(), payload->Bytes.end(), reversed[i].begin(), reversed[i].end())
				? 1u
				: 0u;
		}
		return count;
	};
	const auto countHits = [] (const SBuildServiceCounters& Counters)
	{
		return Counters.StateHits + Counters.WorkerStateHits + Counters.DdcHits;
	};

	// 1. Cold.
	CStreamableHandle first = manager->Request(ids, ELoadPriority::High);
	const bool bFirstComplete = first.WaitUntilComplete(30.0);
	pump();
	uint32 byBlobBuilder = 0u;
	for (const SAssetId64 id : ids)
	{
		const std::optional<SBuildStepId> step = service->FindStep(id);
		byBlobBuilder += step && step->Builder == FString(test_game::BlobBuilderName) ? 1u : 0u;
	}
	const SBuildServiceCounters cold = service->GetCounters();
	std::vector<uint32> versions;
	for (uint32 i = 0u; i < static_cast<uint32>(ids.size()); ++i)
	{
		versions.push_back(assets::detail::GetContentVersion(first.GetSlot(i)));
	}
	std::printf(
		"cold: blobs=%u raw=%u complete=%d failures=%d builder=%u reversed=%u builds=%llu\n",
		static_cast<unsigned>(ids.size()), rawRecords, bFirstComplete ? 1 : 0, first.HasFailures() ? 1 : 0,
		byBlobBuilder, countReversed(first), static_cast<unsigned long long>(cold.Builds));
	std::fflush(stdout);   // what it saw so far survives a crash in the reload

	// 2. The same image again, the blobs held.
	if (!game.Load(test_game::ModuleName, test_game::GetTestBinariesDir()))
	{
		ExitChild(8, game.GetLoadError().CStr());
	}
	const bool bSameStamp = game.GetCodeStamp() == firstStamp;
	test::CStreamableTestAccess::Engine(*manager).OnModuleLoaded();
	uint32 unbound = 0u;
	uint32 reloaded = 0u;
	uint32 failed = 0u;
	uint32 frames = 0u;
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
	while (std::chrono::steady_clock::now() < deadline)
	{
		pump();
		++frames;
		for (const SStreamableChange& change : manager->GetChanges())
		{
			if (std::find(ids.begin(), ids.end(), change.Id) != ids.end())
			{
				unbound += change.Change == EAssetChange::Unbound ? 1u : 0u;
				reloaded += change.Change == EAssetChange::Reloaded ? 1u : 0u;
				failed += change.Change == EAssetChange::Failed ? 1u : 0u;
			}
		}
		if (frames >= 10u && registry->IsIdle() && manager->IsIdle() && service->IsIdle())
		{
			break;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	uint32 sameVersion = 0u;
	for (uint32 i = 0u; i < static_cast<uint32>(ids.size()); ++i)
	{
		sameVersion += assets::detail::IsReady(first.GetSlot(i))
				&& assets::detail::GetContentVersion(first.GetSlot(i)) == versions[i]
			? 1u
			: 0u;
	}
	const SBuildServiceCounters afterReload = service->GetCounters();
	std::printf(
		"reload: same-stamp=%d frames=%u idle=%d unbound=%u reloaded=%u failed=%u same-version=%u reversed=%u builds=%llu\n",
		bSameStamp ? 1 : 0, frames, registry->IsIdle() && manager->IsIdle() && service->IsIdle() ? 1 : 0, unbound,
		reloaded, failed, sameVersion, countReversed(first),
		static_cast<unsigned long long>(afterReload.Builds - cold.Builds));
	std::fflush(stdout);

	// 3. Loaded anew after the reload, through the same service.
	first.Release();
	test::CStreamableTestAccess::Engine(*manager).UnloadAll();
	manager.reset();
	manager = makeManager();
	CStreamableHandle again = manager->Request(ids, ELoadPriority::High);
	const bool bAgainComplete = again.WaitUntilComplete(30.0);
	pump();
	const SBuildServiceCounters fresh = service->GetCounters();
	std::printf(
		"fresh: complete=%d failures=%d reversed=%u builds=%llu hits=%llu\n", bAgainComplete ? 1 : 0,
		again.HasFailures() ? 1 : 0, countReversed(again),
		static_cast<unsigned long long>(fresh.Builds - afterReload.Builds),
		static_cast<unsigned long long>(countHits(fresh) - countHits(afterReload)));
	std::fflush(stdout);
	game.Unload();   // a barrier like the reload's; it also removes the hot-reload copy of the DLL
	std::fflush(stderr);
	std::_Exit(0);
}

const bool bTestBlobReloadRegistered = test::RegisterChildMode("data-types-testblob-reload", &RunTestBlobReload);
}


TEST(DataTypesLoadTest, CoreTestGamesTestBlobsLoadThroughCRawTypeAndAReloadOfTheSameImageRebuildsNone)
{
	const std::filesystem::path module =
		test_game::GetModuleFile(test_game::GetTestBinariesDir(), test_game::ModuleName);
	std::error_code ec;
	ASSERT_TRUE(std::filesystem::is_regular_file(module, ec)) << FString::FromPath(module).CStr() << " is missing";
	const test::rules::CRulesTree tree("Тестові блоби 块");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	for (uint32 i = 0u; i < std::size(BlobFiles); ++i)
	{
		const std::vector<uint8> bytes = BlobBytes(i);
		tree.WriteProjectContent(
			BlobFiles[i], FStringView(reinterpret_cast<const char*>(bytes.data()), static_cast<uint32>(bytes.size())));
	}
	const std::filesystem::path ddc = tree.Tree.Root / FStringView("Кеш DDC 缓存").ToPath();
	const std::vector<FString> arguments = {
		FString(test::ChildModeSwitch) + "data-types-testblob-reload", FString::FromPath(tree.Tree.EngineDir()),
		FString::FromPath(tree.Tree.EngineContent()), FString::FromPath(tree.Tree.EngineConfig()),
		FString::FromPath(tree.Tree.ProjectDir()), FString::FromPath(tree.Tree.ProjectContent()), FString::FromPath(ddc)
	};
	test::CTestProcess child;
	FString error;
	ASSERT_TRUE(child.Start(platform::GetExecutablePath(), arguments, false, {}, &error)) << error.CStr();
	child.CloseInput();
	const int32 code = child.Wait(std::chrono::seconds(60));
	if (code == -1)
	{
		child.Kill();
		FAIL() << "the child did not end within 60 s: a deadlock\n"
			<< child.ReadOutput().CStr() << child.ReadErrors().CStr();
	}
	// One fact line per phase; the child's standard output is a text stream (CRLF), so its lines are taken without CRs.
	const FString output = child.ReadOutput().Replace("\r\n", "\n");
	ASSERT_EQ(code, 0) << output.CStr() << child.ReadErrors().CStr();
	std::printf("%s", output.CStr());
	EXPECT_TRUE(output.Contains("cold: blobs=3 raw=3 complete=1 failures=0 builder=3 reversed=3 builds=3\n"))
		<< "three frt.Raw records built by Test.Blob, loaded through CRawType: " << output.CStr();
	EXPECT_TRUE(output.Contains("reload: same-stamp=1 ")) << "the same image, the same CodeStamp: " << output.CStr();
	EXPECT_TRUE(output.Contains(" idle=1 unbound=0 reloaded=0 failed=0 same-version=3 reversed=3 builds=0\n"))
		<< "the barrier (frt.Raw is Core's type) leaves the held blobs Ready and unchanged and builds nothing, once the registry, the "
			"build service and the manager are idle; the same CodeStamp makes nothing stale, so nothing reloads: "
		<< output.CStr();
	EXPECT_TRUE(output.Contains("fresh: complete=1 failures=0 reversed=3 builds=0 hits=3\n"))
		<< "decision 55: ensured anew after the reload of the same image, every step keys as before it, so nothing builds: "
		<< output.CStr();
}
#else
TEST(DataTypesLoadTest, CoreTestGamesTestBlobsLoadThroughCRawTypeAndAReloadOfTheSameImageRebuildsNone)
{
	GTEST_SKIP()
		<< "Release is monolithic: Core-TestGame, Core-TestGameStale and the frozen templates' DLLs exist in Debug and "
			"Development only, so the tests that load them run there";
}
#endif
