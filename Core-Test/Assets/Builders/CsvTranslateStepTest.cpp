// A CSV data table through its importer's cached Translate step (Assets/Pipeline/Importers/CsvTableImporter.h, Builders/
// DataTableBuilder.h, BuildService.h; AssetManager-Design §3.6, §7.1, §7.4), over a scratch project with non-ASCII paths and a
// DDC of its own: the real importer, builder and build service. Invariants:
// - a CSV translates once and its table builds once from the stored intermediate, which keeps each cell's line; the next
//   start translates and builds nothing, each step a main-thread state hit;
// - a changed separator setting translates again, and a table whose content that leaves as it was is not built again: the
//   settings are the Translate step's key and not the table's;
// - a renamed field of the row type translates again (headers bind to fields there) and the table follows; so does a former
//   name given to a field or an enum entry alone, after the rename, in a `.csv` and a `.frt` table alike, and a RuntimeIndex
//   moved between two fields builds the table again;
// - byte-identical files stay apart: five copies of a CSV keep their tables over an empty BuildState, and a copy whose cell
//   names a row of the original (a `.frt` data asset, its original) refers to the original, which refers to itself;
// - the meta's `SubAssets.Renamed` is the table's one meta input: an edited comment builds nothing and reads nothing, an edit
//   of another SubAssets section goes to a worker and builds nothing, a renamed row builds the table alone and keeps the
//   older key's id, rows whose keys moved on or changed places have the registry's ids, a meta that no longer parses leaves
//   the renames of its last good text, and one another program holds leaves its settings and its renames as the registry
//   read them;
// - a CSV with CRLF line endings (VCS001) is translated and built in memory, with the bytes its LF twin is stored with, and
//   nothing of it reaches the DDC or BuildState;
// - a `.frt` table with no meta is a main-thread state hit at the next start.
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <system_error>
#include <utility>
#include <vector>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Rules/RulesTestUtils.h"

#include "Assets/AssetRef.h"
#include "Assets/AssetRegistry.h"
#include "Assets/BuildState.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Pipeline/Builders/DataTableBuilder.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/CsvTableImporter.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Types/CookedContainer.h"
#include "BuildConfig.h"
#include "Hash/Compression.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Reflect/DataTree.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/ScopedTestTypes.h"
#include "Reflect/TypeRegistry.h"

#include <Windows.h>

using namespace frt;
using namespace frt::assets;


namespace csvsteptest
{
struct SRow
{
	int32 Rounds = 12;
	FString Caliber;
};


// The row type a build later: the same name, its field renamed.
struct SRowRenamed
{
	int32 Shots = 12;
	FString Caliber;
};


// The renamed row type before its field was given the former name.
struct SRowMoved
{
	int32 Shots = 12;
	FString Caliber;
};


// The row type indexed by one field, and by the other.
struct SRowByRounds
{
	int32 Rounds = 12;
	int32 Weight = 3;
};


struct SRowByWeight
{
	int32 Rounds = 12;
	int32 Weight = 3;
};


// An enum before and after its entry Epic was given a former name, each in a row.
enum class EGradeBare : uint8
{
	Common,
	Epic
};

enum class EGrade : uint8
{
	Common,
	Epic
};


struct SGradedRowBare
{
	EGradeBare Grade = EGradeBare::Common;
};


struct SGradedRow
{
	EGrade Grade = EGrade::Common;
};


// A row that names a row, and a data asset that names a data asset.
struct SLinkRow
{
	int32 Rounds = 12;
	assets::TSoftRowRef<SLinkRow> Next;
};


struct SLink
{
	int32 Rounds = 12;
	assets::TSoftAssetRef<SLink> Next;
};
}


FRT_DECLARE_TYPE(csvsteptest::SRow, "CsvStepTest.Row");
FRT_DECLARE_TYPE(csvsteptest::SRowRenamed, "CsvStepTest.Row");
FRT_DECLARE_TYPE(csvsteptest::SRowMoved, "CsvStepTest.Row");
FRT_DECLARE_TYPE(csvsteptest::SRowByRounds, "CsvStepTest.Row");
FRT_DECLARE_TYPE(csvsteptest::SRowByWeight, "CsvStepTest.Row");

FRT_DECLARE_ENUM_REFLECTION(
	csvsteptest::EGradeBare,
	FRT_ENUM_ENTRY(csvsteptest::EGradeBare, Common),
	FRT_ENUM_ENTRY(csvsteptest::EGradeBare, Epic));
FRT_DECLARE_TYPE(csvsteptest::EGradeBare, "CsvStepTest.Grade");

FRT_DECLARE_ENUM_REFLECTION(
	csvsteptest::EGrade,
	FRT_ENUM_ENTRY(csvsteptest::EGrade, Common),
	FRT_ENUM_ENTRY(csvsteptest::EGrade, Epic));
FRT_ENUM_FORMER_NAMES(csvsteptest::EGrade, Epic, "Legendary");
FRT_DECLARE_TYPE(csvsteptest::EGrade, "CsvStepTest.Grade");

FRT_DECLARE_TYPE(csvsteptest::SGradedRowBare, "CsvStepTest.Row");
FRT_DECLARE_TYPE(csvsteptest::SGradedRow, "CsvStepTest.Row");
FRT_DECLARE_TYPE(csvsteptest::SLinkRow, "CsvStepTest.Row");
FRT_DECLARE_TYPE(csvsteptest::SLink, "CsvStepTest.Link");

FRT_REFLECT_STRUCT(csvsteptest::SRow, meta::TableRow)
	FRT_FIELD(Rounds)
	FRT_FIELD(Caliber)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(csvsteptest::SRowRenamed, meta::TableRow)
	FRT_FIELD(Shots, meta::FormerNames("Rounds"))
	FRT_FIELD(Caliber)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(csvsteptest::SRowMoved, meta::TableRow)
	FRT_FIELD(Shots)
	FRT_FIELD(Caliber)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(csvsteptest::SRowByRounds, meta::TableRow)
	FRT_FIELD(Rounds, meta::RuntimeIndex)
	FRT_FIELD(Weight)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(csvsteptest::SRowByWeight, meta::TableRow)
	FRT_FIELD(Rounds)
	FRT_FIELD(Weight, meta::RuntimeIndex)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(csvsteptest::SGradedRowBare, meta::TableRow)
	FRT_FIELD(Grade)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(csvsteptest::SGradedRow, meta::TableRow)
	FRT_FIELD(Grade)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(csvsteptest::SLinkRow, meta::TableRow)
	FRT_FIELD(Rounds)
	FRT_FIELD(Next)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(csvsteptest::SLink, meta::DataAsset)
	FRT_FIELD(Rounds)
	FRT_FIELD(Next)
FRT_REFLECT_END()


#if FRT_WITH_DEV_TOOLS
namespace
{
constexpr FStringLiteral AmmoFile = "Дані/Набої.csv";
constexpr FStringLiteral AmmoPath = "/Project/Дані/Набої.csv";
constexpr FStringLiteral AmmoGuid = "3f0c5b7a9d2e4c61b8a7f6e5d4c3b2a1";
constexpr FStringLiteral AmmoText = "Key,Rounds,Caliber\nBox,40,9mm\nTin,,45\n";

std::vector<uint8> ReadBytes (const std::filesystem::path& Path)
{
	std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(Path);
	return bytes ? std::move(*bytes) : std::vector<uint8>();
}

// Whether Bytes hold the row id of Key's label, little endian, as a cooked table writes it.
bool HoldsRowId (std::span<const uint8> Bytes, FStringView Key)
{
	const uint64 id = MakeSubId(FString::Format("row:{}", Key).View());
	uint8 text[8];
	for (uint32 i = 0u; i < 8u; ++i)
	{
		text[i] = static_cast<uint8>(id >> (8u * i));
	}
	return std::search(Bytes.begin(), Bytes.end(), std::begin(text), std::end(text)) != Bytes.end();
}

// Whether Bytes hold Guid's bytes, as an import table writes an asset that is not its own.
bool HoldsGuid (std::span<const uint8> Bytes, FStringView Guid)
{
	const std::optional<SGuid> guid = SGuid::Parse(Guid);
	return guid
		&& std::search(Bytes.begin(), Bytes.end(), std::begin(guid->Bytes), std::end(guid->Bytes)) != Bytes.end();
}


class CsvTranslateStepTest : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
		const ::testing::TestInfo* const test = ::testing::UnitTest::GetInstance()->current_test_info();
		Tree = std::make_unique<test::rules::CRulesTree>(FString::Format("Таблиця CSV 表 {}", test->line()).View());
		Tree->WriteEngineRules("FormatVersion: 1\n");
		Tree->WriteProjectRules(
			"FormatVersion: 1\nRules:\n"
			"  - { Match: \"Дані/*.csv\", Importer: DataTable.Csv, Settings: { RowType: CsvStepTest.Row } }\n");
		FString error;
		ASSERT_TRUE(Ddc.Open(Tree->Tree.Root / FStringView("Кеш DDC").ToPath(), &error)) << error.CStr();
		Pool = std::make_unique<jobs::CWorkerPool>(jobs::SWorkerPoolDesc { .ThreadCount = 4u, .Name = "FRT Csv" });
		WriteContent(AmmoFile, AmmoText);
		WriteMeta(AmmoFile, AmmoGuid);
	}

	virtual void TearDown () override
	{
		EndSession();
		Pool.reset();
		Ddc.Close();
		Tree.reset();
	}

	void WriteContent (FStringView Relative, FStringView Text) const
	{
		const std::filesystem::path path = Tree->Tree.ProjectContent() / Relative.ToPath();
		std::error_code ec;
		std::filesystem::create_directories(path.parent_path(), ec);
		ASSERT_TRUE(platform::WriteFileBytes(path, Text.AsBytes())) << FString(Relative).CStr();
	}

	void WriteMeta (FStringView Relative, FStringView Guid, FStringView Rest = {}) const
	{
		WriteContent(
			FString::Format("{}.meta", Relative).View(),
			FString::Format("FormatVersion: 1\nGuid: {}\n{}", Guid, Rest).View());
	}

	bool Settle ()
	{
		return test::WaitUntil([this]
		{
			Pool->PumpCompletions();
			Registry->Pump();
			return Registry->IsIdle();
		}, std::chrono::seconds(60));
	}

	// The host's start: a registry over the project as it is on disk, then a build service over the BuildState the last one left.
	void StartSession ()
	{
		EndSession();
		SAssetRegistryDesc desc;
		desc.Mounts = std::make_shared<const CMountTable>(Tree->Resolve());
		desc.Pool = Pool.get();
		Registry = std::make_unique<CAssetRegistry>(std::move(desc));
		Registry->Start();
		ASSERT_TRUE(Registry->WaitForInitialScan(60.0));
		ASSERT_TRUE(Settle());
		StartService();
	}

	// BuildState goes, as in another worktree or on a branch switched back: the DDC is all the next service has.
	void DropBuildState ()
	{
		Service.reset();
		std::error_code ec;
		ASSERT_TRUE(std::filesystem::remove(GetBuildStatePath(Tree->Tree.ProjectDir()), ec)) << ec.message();
	}

	// A new build service over the running registry.
	void StartService ()
	{
		Service.reset();
		Chunks = std::make_unique<CDdcChunkSource>(Ddc.GetRoot());
		SBuildServiceDesc desc;
		desc.Ddc = &Ddc;
		desc.Registry = Registry.get();
		desc.Pool = Pool.get();
		desc.ChunkSource = Chunks.get();
		desc.Heap = &Heap;
		desc.StateRoot = Tree->Tree.ProjectDir();
		desc.bWriter = true;
		desc.Target = ETarget::Win64_D3D12;
		FString error;
		Service = CreateBuildService(desc, &error);
		ASSERT_NE(Service, nullptr) << error.CStr();
		Ddc.ResetCounters();
	}

	void EndSession ()
	{
		Service.reset();
		Chunks.reset();
		if (Registry)
		{
			Registry->ShutDown();
			Registry.reset();
		}
	}

	[[nodiscard]] SAssetId64 IdOf (FStringView MountPath) const
	{
		const CRegistryView& view = Registry->Live();
		SAssetData data;
		const std::optional<SRecordId> record = view.FindByPath(MountPath);
		EXPECT_TRUE(record.has_value()) << FString(MountPath).CStr() << " has no record";
		return record && view.GetRecord(*record, data) ? data.Id64 : SAssetId64 {};
	}

	[[nodiscard]] FString Failure (SAssetId64 Id) const
	{
		FString why;
		(void)Service->GetFailure(Id, why);
		return why;
	}

	// The table at MountPath, built and published; its Header chunk's bytes.
	std::vector<uint8> Build (FStringView MountPath = AmmoPath)
	{
		const SAssetId64 id = IdOf(MountPath);
		EXPECT_EQ(Service->EnsureNow(id, EBuildPriority::Visible, EBuildCheck::None, 30.0), EEnsureResult::Ready)
			<< Failure(id).CStr();
		SIoChunkLocation location;
		if (!Chunks->Resolve(SIoChunkId::Make(id, 0u, EIoChunkKind::Header), location))
		{
			ADD_FAILURE() << FString(MountPath).CStr() << " published nothing";
			return {};
		}
		bLastInMemory = location.IsMemory();
		if (bLastInMemory)
		{
			const std::span<const uint8> bytes = location.Memory.GetBytes();
			return std::vector<uint8>(bytes.begin(), bytes.end());
		}
		FString path;
		EXPECT_TRUE(Chunks->OpenFile(location.FileIndex, path));
		const std::vector<uint8> file = ReadBytes(path.ToPath());
		if (location.Offset + location.StoredSize > file.size())
		{
			ADD_FAILURE() << path.CStr() << " is shorter than the location says";
			return {};
		}
		std::vector<uint8> stored(
			file.begin() + static_cast<ptrdiff_t>(location.Offset),
			file.begin() + static_cast<ptrdiff_t>(location.Offset + location.StoredSize));
		return location.Codec == EChunkCodec::Zstd
			? compression::DecompressZstd(stored, location.RawSize).value_or(std::vector<uint8>())
			: stored;
	}

	[[nodiscard]] std::vector<SBuildStateEntry> ReadEntries () const
	{
		std::vector<SBuildStateEntry> entries;
		(void)CBuildStateLog::ReadEntries(
			GetBuildStatePath(Tree->Tree.ProjectDir()),
			[&entries] (const SBuildStateEntry& Entry) { entries.push_back(Entry); });
		return entries;
	}

	[[nodiscard]] SBuildStateEntry EntryOf (FStringView Builder) const
	{
		for (SBuildStateEntry& entry : ReadEntries())
		{
			if (entry.Step.Builder == Builder)
			{
				return std::move(entry);
			}
		}
		ADD_FAILURE() << "no BuildState entry of " << FString(Builder).CStr();
		return SBuildStateEntry {};
	}

	// The stored intermediate of the last Translate run.
	[[nodiscard]] reflect::CDataTree ReadIntermediate ()
	{
		reflect::CDataTree tree;
		const std::optional<SDdcRecord> record =
			Ddc.GetRecord("Intermediate", EntryOf(CsvTranslateBuilderName).Key, EDdcRead::Values);
		const SDdcValue* const value = record ? record->FindValue(TableIntermediateValue) : nullptr;
		EXPECT_NE(value, nullptr);
		EXPECT_TRUE(value != nullptr && tree.Deserialize(value->Bytes));
		return tree;
	}

	static size_t CountInputs (const SBuildStateEntry& Entry, FStringView Kind, FStringView Name)
	{
		return static_cast<size_t>(std::count_if(
			Entry.Inputs.begin(), Entry.Inputs.end(),
			[Kind, Name] (const SDdcInput& Input) { return Input.Kind == Kind && Input.Name == Name; }));
	}

	// What the running service did since it started: Translate runs and builder runs.
	void ExpectRuns (uint64 Translated, uint64 Built, const char* What) const
	{
		EXPECT_EQ(Service->GetCounters().Translated, Translated) << What << ": Translate runs";
		EXPECT_EQ(Service->GetCounters().Builds, Built) << What << ": table builds";
	}

	// The next step of the table is judged on the main thread: Ready at once, nothing read by a step.
	void ExpectMainThreadHit (FStringView MountPath, uint64 StateHits, const char* What)
	{
		const SAssetId64 id = IdOf(MountPath);
		EXPECT_EQ(Service->Ensure(id, EBuildPriority::Visible), EEnsureResult::Ready)
			<< What << ": " << Failure(id).CStr();
		EXPECT_EQ(Service->GetCounters().StateHits, StateHits) << What;
		EXPECT_EQ(Service->GetCounters().Steps, 0u) << What;
	}

	std::unique_ptr<test::rules::CRulesTree> Tree;
	CDerivedDataCache Ddc;
	CAssetHeap Heap;
	std::unique_ptr<jobs::CWorkerPool> Pool;
	std::unique_ptr<CAssetRegistry> Registry;
	std::unique_ptr<CDdcChunkSource> Chunks;
	std::unique_ptr<CBuildService> Service;
	bool bLastInMemory = false;   // whether the chunk Build read last was published from memory
};
}


TEST_F(CsvTranslateStepTest, AnUnchangedCsvTranslatesOnceAndTheNextStartTranslatesAndBuildsNothing)
{
	const test::CScopedTestTypes types { test::TypeDescOf<csvsteptest::SRow>() };
	StartSession();
	const std::vector<uint8> cold = Build();
	ExpectRuns(1u, 1u, "cold");
	EXPECT_FALSE(bLastInMemory);

	const SBuildStateEntry translate = EntryOf(CsvTranslateBuilderName);
	EXPECT_EQ(translate.Status, EBuildStatus::Ok);
	EXPECT_EQ(translate.ValueNames, std::vector<FString>({ FString(TableIntermediateValue) }));
	EXPECT_EQ(CountInputs(translate, "Schema", "CsvStepTest.Row"), 1u) << "its columns map to the row type's fields";
	const SBuildStateEntry table = EntryOf(DataTableBuilderName);
	EXPECT_EQ(CountInputs(table, "Schema", "CsvStepTest.Row"), 1u) << "the table declares its row type itself";
	EXPECT_EQ(CountInputs(table, "MetaSection", "SubAssets.Renamed"), 1u);
	for (const SDdcInput& input : table.Inputs)
	{
		EXPECT_NE(input.Kind, FStringView("File")) << "the table reads no file: " << input.Name.CStr();
	}
	const reflect::CDataTree intermediate = ReadIntermediate();
	const reflect::HDataNode rounds = intermediate.GetRoot().FindChild("Rows").FindChild("Box").FindChild("Rounds");
	ASSERT_TRUE(rounds.IsScalar());
	EXPECT_EQ(rounds.GetText(), FStringView("40"));
	EXPECT_EQ(rounds.GetLine(), 2u) << "the cell's line, so a problem the builder finds still names it";

	StartSession();
	ExpectMainThreadHit(AmmoPath, 2u, "the table and the Translate step it rests on");
	EXPECT_EQ(Build(), cold);
	ExpectRuns(0u, 0u, "the next start");
}

TEST_F(CsvTranslateStepTest, AChangedSeparatorSettingTranslatesAgainAndATableItLeavesAsItWasIsNotBuiltAgain)
{
	const test::CScopedTestTypes types { test::TypeDescOf<csvsteptest::SRow>() };
	// One column: the file reads alike with either separator, so only the setting changes.
	WriteContent(AmmoFile, "Key\nBox\nTin\n");
	StartSession();
	const std::vector<uint8> before = Build();
	ExpectRuns(1u, 1u, "cold");
	const hash::SContentHash key = EntryOf(CsvTranslateBuilderName).StaticKey;

	WriteMeta(AmmoFile, AmmoGuid, "Settings:\n  Delimiter: \";\"\n");
	StartSession();
	EXPECT_EQ(Build(), before);
	ExpectRuns(1u, 0u, "after the edit");
	EXPECT_NE(EntryOf(CsvTranslateBuilderName).StaticKey, key) << "the setting is in the Translate step's key";
}

TEST_F(CsvTranslateStepTest, ARenamedFieldOfTheRowTypeTranslatesAgainAndTheTableFollows)
{
	std::vector<uint8> before;
	{
		const test::CScopedTestTypes types { test::TypeDescOf<csvsteptest::SRow>() };
		StartSession();
		before = Build();
		ExpectRuns(1u, 1u, "cold");
		EndSession();
	}
	const test::CScopedTestTypes types { test::TypeDescOf<csvsteptest::SRowRenamed>() };
	StartSession();
	const std::vector<uint8> after = Build();
	ExpectRuns(1u, 1u, "after the rename");
	EXPECT_NE(after, before) << "the row type's schema is in the header";
	const reflect::CDataTree intermediate = ReadIntermediate();
	const reflect::HDataNode box = intermediate.GetRoot().FindChild("Rows").FindChild("Box");
	EXPECT_EQ(box.FindChild("Shots").GetText(), FStringView("40")) << "the column Rounds under its field's name of now";
	EXPECT_FALSE(box.FindChild("Rounds").IsValid());
}

TEST_F(CsvTranslateStepTest, OnlyTheRenamedSectionOfTheMetaIsAnInputOfTheTable)
{
	const test::CScopedTestTypes types { test::TypeDescOf<csvsteptest::SRow>() };
	StartSession();
	const std::vector<uint8> before = Build();
	EXPECT_TRUE(HoldsRowId(before, "Box"));

	WriteMeta(AmmoFile, AmmoGuid, "# Перевірено: 40 rounds a box\n");
	StartSession();
	ExpectMainThreadHit(AmmoPath, 2u, "an edited comment");
	EXPECT_EQ(Build(), before);
	ExpectRuns(0u, 0u, "an edited comment");

	// The record is analyzed again (its AnalyzeStamp covers SubAssets), so a worker reads the section: unchanged.
	WriteMeta(
		AmmoFile, AmmoGuid,
		FString::Format("SubAssets:\n  Remap:\n    \"row:Lead\": {{ $asset: {} }}\n", AmmoGuid).View());
	StartSession();
	EXPECT_EQ(Build(), before);
	ExpectRuns(0u, 0u, "another section");
	EXPECT_EQ(Service->GetCounters().WorkerStateHits, 1u) << "the premise: the main thread could not tell";
	StartSession();
	ExpectMainThreadHit(AmmoPath, 2u, "the start after it");

	constexpr FStringLiteral renames = "SubAssets:\n  Renamed:\n    \"row:Box\": \"row:Crate\"\n";
	WriteMeta(AmmoFile, AmmoGuid, renames);
	StartSession();
	const std::vector<uint8> renamed = Build();
	ExpectRuns(0u, 1u, "a renamed row");
	EXPECT_NE(renamed, before);
	EXPECT_TRUE(HoldsRowId(renamed, "Crate")) << "the row keeps the older key's id";
	SAssetData row;
	const std::optional<SRecordId> record = Registry->Live().FindByPath(FString::Format("{}#Box", AmmoPath).View());
	ASSERT_TRUE(record && Registry->Live().GetRecord(*record, row));
	EXPECT_EQ(row.Id.SubId, MakeSubId("row:Crate")) << "as the registry gives it";
	StartSession();
	ExpectMainThreadHit(AmmoPath, 2u, "the start after the rename");

	// A meta that no longer parses: the registry keeps its last good one, and so do the settings and the renames of a table
	// built again over an edited file.
	const FString meta = FString::Format("{}.meta", AmmoPath);
	WriteContent(
		FString::Format("{}.meta", AmmoFile).View(),
		FString::Format("FormatVersion: 1\nGuid: {}\n{}  - broken: [\n", AmmoGuid, renames).View());
	WriteContent(AmmoFile, "Key,Rounds,Caliber\nBox,41,9mm\nTin,,45\n");
	ASSERT_TRUE(Registry->ScanPathsSynchronous(std::vector<FString> { meta, FString(AmmoPath) }, 60.0));
	ASSERT_TRUE(Settle());
	StartService();
	const std::vector<uint8> edited = Build();
	ExpectRuns(1u, 1u, "a broken meta beside an edited file");
	EXPECT_NE(edited, renamed);
	EXPECT_TRUE(HoldsRowId(edited, "Crate")) << "the last good meta's rename";
}

// Rows whose keys moved on (Tin is now what Box was) or changed places have, in the table, the ids the registry gives them:
// both apply the renames of the meta as one map (OrderSubAssetRenames), whatever their order there. (Fails when they apply one
// after the other: the row whose older id another still has keeps its key's own.)
TEST_F(CsvTranslateStepTest, RowsThatMovedOnOrChangedPlacesHaveTheIdsTheRegistryGivesThem)
{
	const test::CScopedTestTypes types { test::TypeDescOf<csvsteptest::SRow>() };
	WriteContent(AmmoFile, "Key,Rounds,Caliber\nBox,40,9mm\nCase,7,45\nLeft,1,45\nRight,2,45\nTin,,45\n");
	WriteMeta(
		AmmoFile, AmmoGuid,
		"SubAssets:\n  Renamed:\n    \"row:Tin\": \"row:Box\"\n    \"row:Left\": \"row:Right\"\n"
		"    \"row:Box\": \"row:Crate\"\n    \"row:Right\": \"row:Left\"\n");
	StartSession();
	const std::vector<uint8> header = Build();
	SCookedDataView view;
	STablePayloadHeader payload;
	ASSERT_TRUE(ReadCookedDataChunk(header, view));
	ASSERT_TRUE(ReadTablePayloadHeader(view.Payload, payload));
	ASSERT_EQ(payload.RowCount, 5u);
	std::vector<uint64> ids(payload.RowCount);   // by row, that is in key order
	for (uint32 i = 0u; i < payload.RowCount; ++i)
	{
		const uint64 at = payload.IdsOffset + static_cast<uint64>(i) * TableIdEntryBytes;
		ids[static_cast<size_t>(ReadCookedLe(view.Payload, at + 8u, 4u))] = ReadCookedLe(view.Payload, at, 8u);
	}
	const std::pair<const char*, const char*> rows[] = {
		{ "Box", "Crate" }, { "Case", "Case" }, { "Left", "Right" }, { "Right", "Left" }, { "Tin", "Box" }
	};
	for (size_t i = 0u; i < std::size(rows); ++i)
	{
		const uint64 expected = MakeSubId(FString::Format("row:{}", rows[i].second).View());
		EXPECT_EQ(ids[i], expected) << rows[i].first << " in the table";
		SAssetData row;
		const std::optional<SRecordId> record =
			Registry->Live().FindByPath(FString::Format("{}#{}", AmmoPath, rows[i].first).View());
		ASSERT_TRUE(record && Registry->Live().GetRecord(*record, row));
		EXPECT_EQ(row.Id.SubId, expected) << rows[i].first << " in the registry";
	}
}

TEST_F(CsvTranslateStepTest, ACrlfCsvIsTranslatedAndBuiltInMemoryWithItsLfTwinsBytes)
{
	const test::CScopedTestTypes types { test::TypeDescOf<csvsteptest::SRow>() };
	StartSession();
	const std::vector<uint8> stored = Build();
	EndSession();
	const size_t entries = ReadEntries().size();
	ASSERT_EQ(entries, 2u);

	constexpr FStringLiteral crlf = "Key,Rounds,Caliber\r\nBox,40,9mm\r\nTin,,45\r\n";
	WriteContent("Дані/Від Excel.csv", crlf);
	WriteMeta("Дані/Від Excel.csv", "5a1d7c3e9b2f4e80a6c4d2b1f0e9d8c7");
	StartSession();
	const std::vector<uint8> inMemory = Build("/Project/Дані/Від Excel.csv");
	EXPECT_TRUE(bLastInMemory) << "VCS001: never stored";
	EXPECT_EQ(inMemory, stored);
	ExpectRuns(1u, 1u, "CRLF");
	EXPECT_EQ(Ddc.GetCounters().RecordWrites, 0u);
	EXPECT_EQ(ReadEntries().size(), entries) << "nothing recorded in BuildState";
	const SAssetId64 id = IdOf("/Project/Дані/Від Excel.csv");
	EXPECT_EQ(Service->EnsureNow(id, EBuildPriority::Visible, EBuildCheck::Determinism, 30.0), EEnsureResult::Ready)
		<< Failure(id).CStr();

	// Its line endings fixed, it is translated and stored as any other.
	WriteContent("Дані/Від Excel.csv", AmmoText);
	StartSession();
	EXPECT_EQ(Build("/Project/Дані/Від Excel.csv"), stored);
	EXPECT_FALSE(bLastInMemory);
	EXPECT_EQ(ReadEntries().size(), entries + 2u);
}

TEST_F(CsvTranslateStepTest, AFrtTableWithNoMetaIsAMainThreadStateHitAtTheNextStart)
{
	const test::CScopedTestTypes types { test::TypeDescOf<csvsteptest::SRow>() };
	constexpr FStringLiteral path = "/Project/Дані/Таблиця.frt";
	WriteContent("Дані/Таблиця.frt", "$type: frt.DataTable\n$rowType: CsvStepTest.Row\nRows:\n  Box: { Rounds: 40 }\n");
	StartSession();
	const std::vector<uint8> cold = Build(path);
	ExpectRuns(0u, 1u, "cold");
	StartSession();
	ExpectMainThreadHit(path, 1u, "the next start");
	EXPECT_EQ(Build(path), cold);
	ExpectRuns(0u, 0u, "the next start");
}

TEST_F(CsvTranslateStepTest, FiveCopiesOfACsvKeepTheirTablesOverAnEmptyBuildState)
{
	// One content, so one intermediate: each table keys its own record beside it, and so has a manifest of its own - a
	// manifest keeps four input sets, and each table's names its own record's Translate step.
	const test::CScopedTestTypes types { test::TypeDescOf<csvsteptest::SRow>() };
	std::vector<FString> paths;
	for (uint32 i = 0u; i < 5u; ++i)
	{
		const FString file = FString::Format("Дані/Копія {}.csv", i);
		WriteContent(file.View(), AmmoText);
		WriteMeta(file.View(), FString::Format("3f0c5b7a9d2e4c61b8a7f6e5d4c3b2b{}", i).View());
		paths.push_back(FString::Format("/Project/{}", file));
	}
	StartSession();
	std::vector<std::vector<uint8>> cold;
	for (const FString& path : paths)
	{
		cold.push_back(Build(path.View()));
	}
	ExpectRuns(5u, 5u, "cold");

	DropBuildState();
	StartService();
	for (size_t i = 0u; i < paths.size(); ++i)
	{
		EXPECT_EQ(Build(paths[i].View()), cold[i]) << paths[i].CStr();
	}
	ExpectRuns(0u, 0u, "an empty BuildState over the same DDC");
}

TEST_F(CsvTranslateStepTest, ACopyThatNamesItsOriginalRefersToTheOriginalAndTheOriginalToItself)
{
	const test::CScopedTestTypes types {
		test::TypeDescOf<csvsteptest::SLinkRow>(), test::TypeDescOf<csvsteptest::SLink>()
	};
	constexpr FStringLiteral original = "6c1d2e3f4a5b4c6d8e7f9a0b1c2d3e4f";
	constexpr FStringLiteral copy = "7d2e3f4a5b6c4d7e9f8a0b1c2d3e4f5a";
	const struct
	{
		FStringView Original;
		FStringView Copy;
		FStringView Text;
	} cases[] = {
		{ "Дані/Ланка.csv", "Дані/Ланка копія.csv", "Key,Next\nBox,\nTin,DataTable:Ланка#Box\n" },
		{
			"Дані/Ланка.frt", "Дані/Ланка копія.frt",
			"$type: frt.DataTable\n$rowType: CsvStepTest.Row\nRows:\n  Box: {}\n"
			"  Tin: { Next: { $asset: 6c1d2e3f4a5b4c6d8e7f9a0b1c2d3e4f, row: Box } }\n"
		},
		{ "Дані/Коло.frt", "Дані/Коло копія.frt", "$type: CsvStepTest.Link\nNext: /Project/Дані/Коло.frt\n" },
	};
	for (const auto& entry : cases)
	{
		SCOPED_TRACE(FString(entry.Original).CStr());
		EndSession();
		WriteContent(entry.Original, entry.Text);
		WriteMeta(entry.Original, original);
		WriteContent(entry.Copy, entry.Text);
		WriteMeta(entry.Copy, copy);
		StartSession();
		const std::vector<uint8> first = Build(FString::Format("/Project/{}", entry.Original).View());
		EXPECT_FALSE(HoldsGuid(first, original)) << "itself, by no GUID (the import is self-relative)";
		const std::vector<uint8> second = Build(FString::Format("/Project/{}", entry.Copy).View());
		EXPECT_TRUE(HoldsGuid(second, original)) << "the copy refers to the original, not to itself";
		EXPECT_FALSE(HoldsGuid(second, copy));
		EndSession();
		for (const FStringView file : { entry.Original, entry.Copy })
		{
			std::error_code ec;
			std::filesystem::remove(Tree->Tree.ProjectContent() / file.ToPath(), ec);
			std::filesystem::remove(Tree->Tree.ProjectContent() / FString::Format("{}.meta", file).View().ToPath(), ec);
		}
	}
}

TEST_F(CsvTranslateStepTest, AFormerNameGivenAfterTheRenameBuildsTheTablesAgain)
{
	// The old column (a `.frt` row's old key) names no field while the renamed field has no former name: the table builds with
	// the field's default. The name given then changes no cooked schema, and must build it again all the same.
	constexpr FStringLiteral table = "/Project/Дані/Таблиця.frt";
	WriteContent("Дані/Таблиця.frt", "$type: frt.DataTable\n$rowType: CsvStepTest.Row\nRows:\n  Box: { Rounds: 40 }\n");
	WriteContent(
		"Дані/Таблиця нова.frt", "$type: frt.DataTable\n$rowType: CsvStepTest.Row\nRows:\n  Box: { Shots: 40 }\n");
	WriteContent("Дані/Нові.csv", "Key,Shots,Caliber\nBox,40,9mm\nTin,,45\n");
	WriteMeta("Дані/Нові.csv", "4a0c5b7a9d2e4c61b8a7f6e5d4c3b2a1");
	std::vector<uint8> csvBefore;
	std::vector<uint8> frtBefore;
	{
		const test::CScopedTestTypes types { test::TypeDescOf<csvsteptest::SRowMoved>() };
		StartSession();
		csvBefore = Build();
		frtBefore = Build(table);
		EXPECT_NE(csvBefore, Build("/Project/Дані/Нові.csv")) << "the premise: the old column is not read";
		EndSession();
	}
	const test::CScopedTestTypes types { test::TypeDescOf<csvsteptest::SRowRenamed>() };
	StartSession();
	const std::vector<uint8> csv = Build();
	ExpectRuns(1u, 1u, "the CSV after its field was given the former name");
	EXPECT_NE(csv, csvBefore);
	EXPECT_EQ(csv, Build("/Project/Дані/Нові.csv")) << "the rows of the file that uses the new name";
	const std::vector<uint8> frt = Build(table);
	EXPECT_NE(frt, frtBefore);
	EXPECT_EQ(frt, Build("/Project/Дані/Таблиця нова.frt"));
}

TEST_F(CsvTranslateStepTest, AFormerNameGivenToAnEnumEntryBuildsTheTableAgain)
{
	WriteContent(AmmoFile, "Key,Grade\nBox,Legendary\n");
	WriteContent("Дані/Нові.csv", "Key,Grade\nBox,Epic\n");
	WriteMeta("Дані/Нові.csv", "4a0c5b7a9d2e4c61b8a7f6e5d4c3b2a1");
	{
		const test::CScopedTestTypes types { test::TypeDescOf<csvsteptest::SGradedRowBare>() };
		StartSession();
		EXPECT_EQ(
			Service->EnsureNow(IdOf(AmmoPath), EBuildPriority::Visible, EBuildCheck::None, 30.0), EEnsureResult::Failed)
			<< "the premise: no entry has the name";
		EndSession();
	}
	const test::CScopedTestTypes types { test::TypeDescOf<csvsteptest::SGradedRow>() };
	StartSession();
	const std::vector<uint8> graded = Build();
	EXPECT_FALSE(graded.empty()) << "the recorded failure does not outlive its reason";
	EXPECT_EQ(graded, Build("/Project/Дані/Нові.csv"));
}

TEST_F(CsvTranslateStepTest, ARuntimeIndexMovedToAnotherFieldBuildsTheTableAgain)
{
	WriteContent(AmmoFile, "Key,Rounds,Weight\nBox,40,1\nTin,20,2\n");
	std::vector<uint8> before;
	{
		const test::CScopedTestTypes types { test::TypeDescOf<csvsteptest::SRowByRounds>() };
		StartSession();
		before = Build();
		EndSession();
	}
	const test::CScopedTestTypes types { test::TypeDescOf<csvsteptest::SRowByWeight>() };
	StartSession();
	EXPECT_NE(Build(), before) << "the payload lists the rows by Weight now, where the runtime looks";
	EXPECT_EQ(Service->GetCounters().Builds, 1u);
}

TEST_F(CsvTranslateStepTest, AMetaAnotherProgramHoldsStillGivesItsSettingsAndRenames)
{
	const test::CScopedTestTypes types { test::TypeDescOf<csvsteptest::SRow>() };
	WriteContent(AmmoFile, "Key;Rounds;Caliber\nBox;40;9mm\nTin;;45\n");
	WriteMeta(
		AmmoFile, AmmoGuid, "Settings:\n  Delimiter: \";\"\nSubAssets:\n  Renamed:\n    \"row:Box\": \"row:Crate\"\n");
	StartSession();
	const std::filesystem::path meta =
		Tree->Tree.ProjectContent() / FString::Format("{}.meta", AmmoFile).View().ToPath();
	std::vector<uint8> held;
	{
		const HANDLE handle =
			CreateFileW(meta.c_str(), GENERIC_READ, 0u, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		ASSERT_NE(handle, INVALID_HANDLE_VALUE);
		held = Build();
		CloseHandle(handle);
	}
	EXPECT_TRUE(HoldsRowId(held, "Crate")) << "the rename of the meta the registry read";
	EXPECT_EQ(
		ReadIntermediate().GetRoot().FindChild("Rows").FindChild("Box").FindChild("Rounds").GetText(),
		FStringView("40"))
		<< "read with its separator";

	// What it recorded is the file's own state: nothing is built once the file can be read.
	StartService();
	ExpectMainThreadHit(AmmoPath, 2u, "the meta readable again");
	DropBuildState();
	StartService();
	EXPECT_EQ(Build(), held);
	ExpectRuns(0u, 0u, "judged on a worker, with the file's meta");
}
#endif
