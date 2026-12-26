// A table's row type as a column of its record (Assets/Registry/RegistryTables.h SAssetsTable::RowType) and the row keys the
// dev catalog resolves. Invariants:
// - a table answers its row type with rows and without, from a document or a CSV, in the view, the catalog and the dump,
//   after a restart that analyzes nothing, a journal's replay and an image adopted in bulk or replayed;
// - no other record has one; a producer that leaves it out gets its first row's type;
// - a row type this process lacks is kept by its name, through another snapshot too, and bound when it registers;
// - an ASSETS section of the layout before is dropped and a journal of the version before is not read: both are gathered
//   again, each said in one line;
// - ResolveRow finds a renamed row by the key it had, unless another row has that key now.
#include <gtest/gtest.h>

#include <chrono>
#include <optional>
#include <vector>

#include "../Manager/ManagerTestTypes.h"
#include "../Rules/RulesTestUtils.h"
#include "../Snapshot/SnapshotTestUtils.h"
#include "AssetRegistryTestAccess.h"
#include "Log/LogCapture.h"
#include "TestCommon.h"
#include "TestProcess.h"

#include "Assets/AssetRegistry.h"
#include "Assets/Catalog/RegistryCatalog.h"
#include "Assets/MountPaths.h"
#include "Jobs/WorkerPool.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::assets::snapshot_test;
using frt::test::manager::CManagerTestTypes;


namespace
{
constexpr FStringView EmptyPath = "/Project/Data/Empty.frt";
constexpr FStringView AmmoPath = "/Project/Data/Ammo.frt";

reflect::TypeId RowTypeOf (const CRegistryView& View, FStringView Path)
{
	return View.GetRowType(FindRecord(View, Path));
}

SAssetId64 Id64Of (const CRegistryView& View, FStringView Path)
{
	SAssetData data;
	return View.GetRecord(FindRecord(View, Path), data) ? data.Id64 : SAssetId64 {};
}

void AddTable (SRegistryDelta& Delta, FStringView Path, reflect::TypeId RowType, std::vector<SSubEntryDecl> Rows = {})
{
	Delta.FileUpserts.push_back(MakeStatFile(Path, 80u, static_cast<uint32>(Delta.FileUpserts.size() + 1u)));
	SRecordUpsert record = MakeRecord(Path, reflect::core_types::Get().DataTable, "Document");
	record.RowType = RowType;
	record.SubEntries = std::move(Rows);
	Delta.RecordUpserts.push_back(std::move(record));
}

// An empty table, one whose producer named no row type, a data asset.
SRegistryDelta MakeTables (const CManagerTestTypes& Types)
{
	SRegistryDelta delta = MakeMountsDelta();
	AddTable(delta, EmptyPath, Types.AmmoRow);
	AddTable(
		delta, AmmoPath, reflect::InvalidTypeId,
		{ SSubEntryDecl { "9mm", MakeRowId("9mm"), Types.LootRow, ERecordFlags::None, {} } });
	delta.FileUpserts.push_back(MakeStatFile("/Project/Bolt.frt", 10u, 9u));
	delta.RecordUpserts.push_back(MakeRecord("/Project/Bolt.frt", Types.Part, "Document"));
	delta.RecordUpserts.back().RowType = Types.AmmoRow;   // not a table: ignored
	return delta;
}

void ExpectTables (const CRegistryView& View, const CManagerTestTypes& Types)
{
	EXPECT_EQ(RowTypeOf(View, EmptyPath), Types.AmmoRow);
	EXPECT_EQ(RowTypeOf(View, AmmoPath), Types.LootRow) << "the first row's, when the producer named none";
	EXPECT_EQ(RowTypeOf(View, "/Project/Data/Ammo.frt#9mm"), reflect::InvalidTypeId);
	EXPECT_EQ(RowTypeOf(View, "/Project/Bolt.frt"), reflect::InvalidTypeId);
}
}


TEST(RowTypeTest, ATableKeepsItsRowTypeWithoutRowsThroughAJournalAndAnImage)
{
	FRT_TEST_MEMORY_POOL();
	const CManagerTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	const SRegistryDelta content = MakeTables(types);
	CRegistryStore store;
	store.Commit(SRegistryDelta(content));
	ExpectTables(store.Live(), types);
	const FString dump = Dump(store.Live());
	EXPECT_TRUE(dump.Contains(" rowtype=ManagerTest.AmmoRow ")) << dump.CStr();

	std::vector<uint8> bytes;
	EncodeRegistryDelta(content, bytes);
	std::optional<SRegistryDelta> decoded = DecodeRegistryDelta(bytes);
	ASSERT_TRUE(decoded.has_value());
	CRegistryStore replayed;
	replayed.Commit(std::move(*decoded));
	ExpectTables(replayed.Live(), types);

	CRegistryStore bulk;
	bulk.AdoptImage(store.Live().ExportImage({}), 2u);
	EXPECT_FALSE(bulk.GetLastCommitStats().bReplayedImage);
	ExpectTables(bulk.Live(), types);
	EXPECT_EQ(Dump(bulk.Live()), dump);
	CRegistryStore byDelta;
	byDelta.Commit(MakeMountsDelta());
	byDelta.AdoptImage(store.Live().ExportImage({}), 2u);
	EXPECT_TRUE(byDelta.GetLastCommitStats().bReplayedImage);
	ExpectTables(byDelta.Live(), types);
	EXPECT_EQ(Dump(byDelta.Live()), dump);

	// Written again as another kind of table: the column follows.
	SRegistryDelta again;
	AddTable(again, EmptyPath, types.LootRow);
	store.Commit(std::move(again));
	EXPECT_EQ(RowTypeOf(store.Live(), EmptyPath), types.LootRow);
}

TEST(RowTypeTest, AnEmptyTableAnswersItsRowTypeInTheCatalogAfterARestartThatAnalyzesNothing)
{
	FRT_TEST_MEMORY_POOL();
	const test::rules::CRulesTree tree("Порожня таблиця");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules(
		"FormatVersion: 1\nRules:\n  - { Match: \"Data/*.csv\", Importer: DataTable.Csv, Settings: { RowType: ManagerTest.LootRow } }\n");
	tree.WriteProjectContent("Data/Empty.frt", "$type: frt.DataTable\n$rowType: ManagerTest.AmmoRow\nRows: {}\n");
	tree.WriteProjectContent("Data/Loot.csv", "Key,Chance,Label\n");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	for (const bool bCold : { true, false })
	{
		SCOPED_TRACE(bCold ? "a cold start" : "from the snapshot");
		const CManagerTestTypes types;
		ASSERT_TRUE(types.IsRegistered());
		SAssetRegistryDesc desc;
		desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
		desc.Pool = &pool;
		desc.bWriter = true;
		CAssetRegistry registry(std::move(desc));
		registry.Start();
		ASSERT_TRUE(registry.WaitUntilSettled(60.0));
		EXPECT_EQ(registry.GetCounters().Analyzed, bCold ? 2u : 0u) << Dump(registry.Live()).CStr();
		{
			const CRegistryCatalog catalog(registry);
			const std::optional<SCatalogEntry> empty = catalog.Find(Id64Of(registry.Live(), EmptyPath));
			const std::optional<SCatalogEntry> loot = catalog.Find(Id64Of(registry.Live(), "/Project/Data/Loot.csv"));
			ASSERT_TRUE(empty.has_value() && loot.has_value());
			EXPECT_EQ(empty->AssetType, EAssetTypeIndex::DataTable);
			EXPECT_EQ(empty->RowType, types.AmmoRow);
			EXPECT_EQ(loot->RowType, types.LootRow) << "a CSV with its header alone";
		}
		registry.ShutDown();
	}
}

TEST_F(SnapshotTest, ARowTypeThisProcessLacksStaysByItsNameAndIsBoundWhenItRegisters)
{
	FRT_TEST_MEMORY_POOL();
	const std::filesystem::path path = Dir / "AssetRegistry.snapshot";
	const SGuid projectId = SGuid::NewRandom();
	const SSnapshotSource sources[] = { SSnapshotSource { path, projectId } };
	{
		const CManagerTestTypes types;
		ASSERT_TRUE(types.IsRegistered());
		CRegistryStore store;
		store.Commit(MakeTables(types));
		ASSERT_TRUE(WriteSnapshot(store.Live(), {}, path, projectId, 0u));
	}
	// Two processes without the types: each loads the file and writes it again, the second what the first wrote.
	for (uint32 process = 0u; process < 2u; ++process)
	{
		CRegistryStore store;
		ASSERT_TRUE(LoadSnapshots(store, sources).AnyLoaded());
		EXPECT_EQ(RowTypeOf(store.Live(), EmptyPath), reflect::InvalidTypeId);
		ASSERT_TRUE(WriteSnapshot(store.Live(), {}, path, projectId, 0u));
	}
	CRegistryStore store;
	ASSERT_TRUE(LoadSnapshots(store, sources).AnyLoaded());
	const CManagerTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	(void)store.RefreshAllTypeTables();
	EXPECT_EQ(RowTypeOf(store.Live(), EmptyPath), types.AmmoRow) << Dump(store.Live()).CStr();
}

TEST_F(SnapshotTest, AnAssetsSectionOfTheLayoutBeforeAndAJournalOfTheVersionBeforeAreNotRead)
{
	FRT_TEST_MEMORY_POOL();
	const CManagerTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	CRegistryStore store;
	store.Commit(MakeTables(types));
	const std::filesystem::path path = Dir / "AssetRegistry.snapshot";
	const SGuid projectId = SGuid::NewRandom();
	ASSERT_TRUE(WriteSnapshot(store.Live(), {}, path, projectId, 0u));
	const std::vector<uint8> written = ReadBytes(path);
	const SSnapshotSource sources[] = { SSnapshotSource { path, projectId } };

	// A journal beside it, one delta long: a texture that came after the snapshot.
	const std::filesystem::path journalPath = GetJournalPath(path);
	{
		CRegistryJournal journal;
		FString error;
		ASSERT_TRUE(journal.Open(journalPath, projectId, store.GetRevision(), {}, &error)) << error.CStr();
		SRegistryDelta later;
		AddTexture(later, "/Project/T/Later.png");
		ASSERT_TRUE(journal.Append(later, store.GetRevision() + 1u));
		journal.Close();
	}
	{
		CRegistryStore loaded;
		const SSnapshotLoadResult result = LoadSnapshots(loaded, sources);
		ASSERT_TRUE(result.AnyLoaded());
		ExpectTables(loaded.Live(), types);
		EXPECT_TRUE(FindRecord(loaded.Live(), "/Project/T/Later.png").IsValid()) << "the journal is replayed";
	}
	// The version before: its deltas lack what this build stores with a record.
	std::vector<uint8> journalBytes = ReadBytes(journalPath);
	ASSERT_EQ(binary::ReadLittleEndianAt(journalBytes, 8u, 4u), JournalFormatVersion);
	ASSERT_EQ(JournalFormatVersion, 8u);
	binary::WriteLittleEndianAt(journalBytes, 8u, JournalFormatVersion - 1u, 4u);
	WriteBytes(journalPath, journalBytes);
	{
		CRegistryStore loaded;
		const SSnapshotLoadResult result = LoadSnapshots(loaded, sources);
		ASSERT_TRUE(result.AnyLoaded());
		EXPECT_FALSE(FindRecord(loaded.Live(), "/Project/T/Later.png").IsValid());
		EXPECT_FALSE(result.Files[0].bJournalUsed);
		EXPECT_EQ(result.Files[0].JournalMessage, "journal format 7 (this build reads 8)");
	}

	std::vector<uint8> bytes = written;
	const uint64 count = binary::ReadLittleEndianAt(bytes, 12u, 4u);
	for (uint64 i = 0u; i < count; ++i)
	{
		const size_t entry = SnapshotHeaderBytes + static_cast<size_t>(i) * SnapshotSectionEntryBytes;
		if (static_cast<ESnapshotSection>(binary::ReadLittleEndianAt(bytes, entry, 4u)) == ESnapshotSection::Assets)
		{
			ASSERT_EQ(binary::ReadLittleEndianAt(bytes, entry + 4u, 4u), 7u);
			binary::WriteLittleEndianAt(bytes, entry + 4u, 6u, 4u);
		}
	}
	WriteBytes(path, bytes);
	CRegistryStore loaded;
	const SSnapshotLoadResult result = LoadSnapshots(loaded, sources);
	ASSERT_EQ(result.Files.size(), 1u);
	EXPECT_TRUE(HasDropped(result.Files[0], ESnapshotSection::Assets)) << result.Files[0].Message.CStr();
	EXPECT_TRUE(result.Files[0].Message.View().Contains("ASSETS")) << result.Files[0].Message.CStr();
	EXPECT_EQ(loaded.Live().GetRecordCount(), 0u) << "every record is gathered again";
	EXPECT_EQ(loaded.Live().GetFileCount(), store.Live().GetFileCount()) << "the files keep their stats and hashes";
}

/**
 * A start that cannot use a section of the snapshot, or its journal, says so in one line each, with what it does about it:
 * the time the records are gathered again is otherwise unexplained. The next start, from what this one wrote, says nothing.
 */
TEST(RowTypeTest, AStartFromASnapshotAndAJournalOfAnOlderVersionSaysOnceWhatItGathersAgain)
{
	FRT_TEST_MEMORY_POOL();
	const CManagerTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	const test::rules::CRulesTree tree("Старий знімок");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	tree.WriteProjectContent("Parts/Star.frt", "$type: ManagerTest.Part\nWeight: 3\n");
	tree.WriteProjectContent("Weapons/Rifle.frt", "$type: ManagerTest.Weapon\nIcon: /Project/Parts/Star.frt\n");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	// The lines of a start about the snapshot file, and how many files it analyzed.
	const auto start = [&] (uint64 ExpectedAnalyzed)
	{
		test::CLogCapture capture;
		SAssetRegistryDesc desc;
		desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
		desc.Pool = &pool;
		desc.bWriter = true;
		CAssetRegistry registry(std::move(desc));
		registry.Start();
		EXPECT_TRUE(registry.WaitUntilSettled(60.0));
		EXPECT_EQ(registry.GetCounters().Analyzed, ExpectedAnalyzed);
		registry.ShutDown();
		std::vector<FString> lines;
		for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
		{
			if (entry.Text.StartsWith("AssetRegistry.snapshot"))
			{
				EXPECT_EQ(entry.Level, log::ELevel::Info);
				lines.push_back(entry.Text);
			}
		}
		return lines;
	};
	EXPECT_EQ(start(2u), std::vector<FString>()) << "a cold start has nothing to say";
	EXPECT_EQ(start(0u), std::vector<FString>()) << "a warm one neither";

	const std::filesystem::path path = GetRegistrySnapshotPath(tree.Tree.ProjectDir());
	std::vector<uint8> bytes = ReadBytes(path);
	const uint64 count = binary::ReadLittleEndianAt(bytes, 12u, 4u);
	for (uint64 i = 0u; i < count; ++i)
	{
		const size_t entry = SnapshotHeaderBytes + static_cast<size_t>(i) * SnapshotSectionEntryBytes;
		if (static_cast<ESnapshotSection>(binary::ReadLittleEndianAt(bytes, entry, 4u)) == ESnapshotSection::Deps)
		{
			binary::WriteLittleEndianAt(bytes, entry + 4u, 5u, 4u);
		}
	}
	WriteBytes(path, bytes);
	const std::filesystem::path journalPath = GetJournalPath(path);
	std::vector<uint8> journal = ReadBytes(journalPath);
	ASSERT_GE(journal.size(), 12u) << "the writer leaves a journal behind its snapshot";
	binary::WriteLittleEndianAt(journal, 8u, JournalFormatVersion - 1u, 4u);
	WriteBytes(journalPath, journal);
	EXPECT_EQ(
		start(1u),
		(std::vector<FString> {
			"AssetRegistry.snapshot is loaded in part, dropped: DEPS; what is missing is gathered again",
			"AssetRegistry.snapshot: its journal is not used, journal format 7 (this build reads 8); what is missing is gathered again"
		}));
	EXPECT_EQ(start(0u), std::vector<FString>()) << "said once";
}

TEST(RowTypeTest, TheCatalogFindsARenamedRowByTheKeyItHadUnlessAnotherRowHasItNow)
{
	FRT_TEST_MEMORY_POOL();
	const CManagerTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	const test::rules::CRulesTree tree("Рядки 行");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	const auto writeTable = [&] (FStringView Rows)
	{
		tree.WriteProjectContent(
			"Data/Ammo.frt",
			FString::Format("$type: frt.DataTable\n$rowType: ManagerTest.AmmoRow\nRows:\n{}", Rows).View());
	};
	writeTable(
		FString::Format("  Rifle556: {{ $id: ${:016x}, Damage: 9 }}\n  9mm: {{ Damage: 3 }}\n", MakeRowId("Rifle"))
			.View());
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
	desc.Pool = &pool;
	CAssetRegistry registry(desc);
	registry.Start();
	ASSERT_TRUE(registry.WaitUntilSettled(60.0));
	const CRegistryCatalog catalog(registry);
	const auto rowOf = [&] (FStringView Key)
	{
		const std::optional<SAssetId64> row = catalog.ResolveRow(Id64Of(registry.Live(), AmmoPath), Key);
		FString name;
		if (row.has_value())
		{
			catalog.GetDebugName(*row, name);
		}
		return name;
	};
	EXPECT_EQ(rowOf("Rifle556"), "/Project/Data/Ammo.frt#Rifle556");
	EXPECT_EQ(rowOf("Rifle"), "/Project/Data/Ammo.frt#Rifle556") << "the key it had, which its pin is the id of";
	EXPECT_EQ(rowOf("rifle"), "") << "row keys are byte-exact";
	EXPECT_EQ(rowOf("Pistol"), "");

	// A new row takes the old key: the pin of the renamed one is another id then, or the two would collide (ROW001).
	writeTable("  Rifle556: { $id: $00000000000000ab, Damage: 9 }\n  Rifle: { Damage: 3 }\n");
	const FString paths[] = { FString("/Project/Data") };
	ASSERT_TRUE(registry.ScanPathsSynchronous(paths, 60.0));
	EXPECT_EQ(rowOf("Rifle"), "/Project/Data/Ammo.frt#Rifle");
	EXPECT_EQ(rowOf("Rifle556"), "/Project/Data/Ammo.frt#Rifle556");
	registry.ShutDown();
}
