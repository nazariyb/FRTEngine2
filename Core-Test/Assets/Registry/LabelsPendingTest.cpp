// ERecordFlags::LabelsPending in the registry (M9c decision 30; piece R): a tool-backed record whose Analyze found no label
// index entry for the file (ToolRecordTestSupport.h's Test.ToolRecords importer, over the fake tool) commits LabelsPending
// without sub-entries; a pending result over a record that has sub-entries keeps them, the edges they declare and their
// Analyze problems (the store's keep-labels rule, RegistryStore.cpp KeepLabelsOfPendingResults), while the file's own parts
// are the new result's; a hit replaces them and clears the flag; the flag survives a snapshot (persisted like NoBuild); and
// the catalog counts it among VolatileFlags, so a re-analysis that only clears it lists nothing a loader follows. Seen
// failing: without KeepLabelsOfPendingResults (the pending re-save dropped the record's two parts, its edge and its
// warning); with LabelsPending left out of VolatileFlags (DrainChanged listed the followed record when the hit cleared the
// flag). R-fix (the registry review's third and fourth findings): the record's own hard edges to its kept parts are kept
// too; another asset placed at the path inherits nothing; a move with the meta and a save in one pass keeps the parts at
// the new path, their path-named edges and problems spelled there. Dev builds only (the test seams); non-ASCII scratch
// paths, a registry of its own, no DDC.
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <vector>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Registry/RegistryTestFixture.h"
#include "Assets/Registry/ToolRecordTestSupport.h"
#include "Assets/Rules/RulesTestUtils.h"

#include "Assets/AssetRegistry.h"
#include "Assets/Catalog/RegistryCatalog.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryView.h"
#include "BuildConfig.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::tool_records;


#if FRT_WITH_DEV_TOOLS
namespace
{
constexpr FStringView ShipPath = "/Project/Кораблі/Корабель.rtool";
constexpr FStringView ShipRelative = "Кораблі/Корабель.rtool";
constexpr FStringView ShipV1 = "label hull\nlabel mast\n";
constexpr FStringView ShipV2 = "label hull\nlabel mast\n# moved the camera\n";

std::vector<uint8> BytesOf (FStringView Text)
{
	const std::span<const uint8> bytes = Text.AsBytes();
	return std::vector<uint8>(bytes.begin(), bytes.end());
}


class LabelsPendingTest : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
		ASSERT_TRUE(Records.IsRegistered());
		const ::testing::TestInfo* test = ::testing::UnitTest::GetInstance()->current_test_info();
		Tree = std::make_unique<test::rules::CRulesTree>(FString::Format("Мітки 标签 {}", test->line()).View());
		Tree->WriteEngineRules("FormatVersion: 1\n");
		Tree->WriteProjectRules("FormatVersion: 1\n");
		Pool = std::make_unique<jobs::CWorkerPool>(
			jobs::SWorkerPoolDesc { .ThreadCount = 4u, .Name = "FRT LabelsPending" });
	}

	virtual void TearDown () override
	{
		Catalog.reset();
		StopRegistry();
		Pool.reset();
		Tree.reset();
	}

	void Write (FStringView Text) const { Tree->WriteProjectContent(ShipRelative, Text); }

	void StartRegistry (bool bWriter = false, bool bLoadSnapshots = false)
	{
		SAssetRegistryDesc desc;
		desc.Mounts = std::make_shared<const CMountTable>(Tree->Resolve());
		desc.Pool = Pool.get();
		desc.bWriter = bWriter;
		desc.bLoadSnapshots = bLoadSnapshots;
		Registry = std::make_unique<CAssetRegistry>(std::move(desc));
		Registry->Start();
		ASSERT_TRUE(Registry->WaitForInitialScan(60.0));
		ASSERT_TRUE(Settle());
	}

	void StopRegistry ()
	{
		if (Registry)
		{
			Registry->ShutDown();
			Registry.reset();
		}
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

	void Rescan ()
	{
		ASSERT_TRUE(Registry->ScanPathsSynchronous(std::vector<FString> { FString(ShipPath) }, 60.0));
		ASSERT_TRUE(Settle());
	}

	void AnalyzeAgain ()
	{
		ASSERT_TRUE(Registry->RequestAnalyze(ShipPath));
		ASSERT_TRUE(Settle());
	}

	[[nodiscard]] SAssetData Ship () const
	{
		SAssetData data;
		const std::optional<SRecordId> record = Registry->Live().FindByPath(ShipPath);
		EXPECT_TRUE(record.has_value() && Registry->Live().GetRecord(*record, data)) << "the ship has a record";
		return data;
	}

	[[nodiscard]] std::vector<FString> Labels () const
	{
		std::vector<FString> labels;
		const CRegistryView& view = Registry->Live();
		const std::optional<SRecordId> record = view.FindByPath(ShipPath);
		if (record)
		{
			view.ForEachSubEntry(*record, [&] (SRecordId Sub)
			{
				SAssetData data;
				if (view.GetRecord(Sub, data))
				{
					labels.push_back(data.Name);
				}
			});
		}
		return labels;
	}

	// The sub-entries' declared edges (FieldPath "Parts.<n>"), as "<field> -> <target path>".
	[[nodiscard]] std::vector<FString> PartEdges () const
	{
		std::vector<FString> edges;
		const CRegistryView& view = Registry->Live();
		const std::optional<SRecordId> record = view.FindByPath(ShipPath);
		if (record)
		{
			view.ForEachDependency(*record, EDepFlags {}, EDepFlags {}, [&] (const SDependencyView& Edge)
			{
				if (Edge.FromSub != 0u)
				{
					edges.push_back(FString::Format(
						"{} -> {}{}", Edge.FieldPath, Edge.TargetPath, Edge.To.IsValid() ? "" : " (unresolved)"));
				}
			});
		}
		return edges;
	}

	// The record's own edges (FromSub 0) at Path, as "<field> -> <target path>[ hard]".
	[[nodiscard]] std::vector<FString> OwnEdges (FStringView Path) const
	{
		std::vector<FString> edges;
		const CRegistryView& view = Registry->Live();
		const std::optional<SRecordId> record = view.FindByPath(Path);
		if (record)
		{
			view.ForEachDependency(*record, EDepFlags {}, EDepFlags {}, [&] (const SDependencyView& Edge)
			{
				if (Edge.FromSub == 0u)
				{
					edges.push_back(FString::Format(
						"{} -> {}{}{}", Edge.FieldPath, Edge.TargetPath,
						HasAnyFlags(Edge.Flags, EDepFlags::Hard) ? " hard" : "",
						Edge.To.IsValid() ? "" : " (unresolved)"));
				}
			});
		}
		std::sort(edges.begin(), edges.end());
		return edges;
	}

	void WriteMeta (FStringView Relative, FStringView Guid) const
	{
		Tree->WriteProjectContent(
			FString::Format("{}.meta", Relative).View(), FString::Format("FormatVersion: 1\nGuid: {}\n", Guid).View());
	}

	// The Analyze problems whose subject is a sub-asset of the ship.
	[[nodiscard]] std::vector<FString> PartProblems () const
	{
		std::vector<FString> problems;
		Registry->Live().ForEachProblem([&] (FStringView Subject, EProblemSource Source, const SDiagnostic& Diagnostic)
		{
			if (Source == EProblemSource::Analyze && Subject.StartsWith(ShipPath) && Subject.Len() > ShipPath.Len()
				&& Subject[ShipPath.Len()] == '#')
			{
				problems.push_back(FString::Format("{}: {}", Subject, Diagnostic.Message));
			}
		});
		return problems;
	}

	CScopedToolRecords Records;
	std::unique_ptr<test::rules::CRulesTree> Tree;
	std::unique_ptr<jobs::CWorkerPool> Pool;
	std::unique_ptr<CAssetRegistry> Registry;
	std::unique_ptr<CRegistryCatalog> Catalog;
};
}


// A tool-backed file whose labels the index does not hold commits LabelsPending with no sub-entries, its status Analyzed and
// its tool available.
TEST_F(LabelsPendingTest, AMissCommitsLabelsPendingWithoutSubEntries)
{
	Write(ShipV1);
	StartRegistry();
	const SAssetData ship = Ship();
	EXPECT_TRUE(HasAnyFlags(ship.Flags, ERecordFlags::LabelsPending));
	EXPECT_TRUE(Labels().empty());
	const std::optional<SStoredFile> stored = FindStoredFile(Registry->Live(), ShipPath);
	ASSERT_TRUE(stored.has_value());
	EXPECT_EQ(stored->ImportStatus, EImportStatus::Analyzed);
	EXPECT_EQ(stored->Importer, ImporterName);
}

// A re-save the index has no labels for (a viewport-only save: the export has not run) keeps the record's sub-entries, the
// edge one declares and the problem one has, while the record itself is the new result's - flagged LabelsPending. A hit then
// replaces them: a vanished label goes, a new one comes, and the flag is cleared.
TEST_F(LabelsPendingTest, APendingResultKeepsTheRecordsSubEntriesTheirEdgesAndProblemsAndAHitReplacesThem)
{
	Write(ShipV1);
	ToolLabels().Set(ShipPath, BytesOf(ShipV1), { FString("hull"), FString("mast") });
	StartRegistry();
	ASSERT_FALSE(HasAnyFlags(Ship().Flags, ERecordFlags::LabelsPending));
	const std::vector<FString> labels = { FString("part:hull"), FString("part:mast") };
	ASSERT_EQ(Labels(), labels);
	const std::vector<FString> edges = PartEdges();
	ASSERT_EQ(edges.size(), 1u);
	EXPECT_EQ(edges[0], FString::Format("Parts.1 -> {}#part:hull", ShipPath));
	const std::vector<FString> problems = PartProblems();
	ASSERT_EQ(problems.size(), 1u);
	EXPECT_EQ(problems[0], FString::Format("{}#part:mast: {}", ShipPath, PartWarning));
	const SAssetId hullId = SAssetId { Ship().Id.Guid, MakeSubId("part:hull") };

	// The re-save: a miss. The record is pending, and keeps what it had.
	Write(ShipV2);
	Rescan();
	const SAssetData pending = Ship();
	EXPECT_TRUE(HasAnyFlags(pending.Flags, ERecordFlags::LabelsPending));
	EXPECT_EQ(Labels(), labels) << "kept";
	EXPECT_EQ(PartEdges(), edges) << "kept, still resolved";
	EXPECT_EQ(PartProblems(), problems) << "kept";
	EXPECT_TRUE(Registry->Live().Find(MakeAssetId64(hullId)).has_value())
		<< "a reference to a sub-asset keeps resolving";

	// The export of the new bytes found a renamed label: the hit replaces the sub-entries and clears the flag.
	ToolLabels().Set(ShipPath, BytesOf(ShipV2), { FString("hull"), FString("sail") });
	AnalyzeAgain();
	const SAssetData hit = Ship();
	EXPECT_FALSE(HasAnyFlags(hit.Flags, ERecordFlags::LabelsPending));
	EXPECT_EQ(Labels(), (std::vector<FString> { FString("part:hull"), FString("part:sail") }));
	ASSERT_EQ(PartEdges().size(), 1u);
	EXPECT_EQ(PartEdges()[0], FString::Format("Parts.1 -> {}#part:hull", ShipPath));
	const std::vector<FString> after = PartProblems();
	ASSERT_EQ(after.size(), 1u);
	EXPECT_EQ(after[0], FString::Format("{}#part:sail: {}", ShipPath, PartWarning))
		<< "the vanished part's problem went with it";
	EXPECT_EQ(hit.Id.Guid, pending.Id.Guid);
}

// The record's own hard edges to its parts (a model's to its meshes and materials, which pin them when it loads) are kept
// with the parts by a pending re-save, still resolved, and replaced by the hit's. Seen failing with the rule keeping only the
// edges the parts declare (as before R-fix): the pending ship had no own edge, so a load of it would pin no part.
TEST_F(LabelsPendingTest, APendingResultKeepsTheRecordsOwnEdgesToItsKeptParts)
{
	ToolRecordsState().bOwnEdges.store(true);
	Write(ShipV1);
	ToolLabels().Set(ShipPath, BytesOf(ShipV1), { FString("hull"), FString("mast") });
	StartRegistry();
	const std::vector<FString> own = {
		FString::Format("Parts -> {}#part:hull hard", ShipPath), FString::Format("Parts -> {}#part:mast hard", ShipPath)
	};
	ASSERT_EQ(OwnEdges(ShipPath), own);

	Write(ShipV2);
	Rescan();
	ASSERT_TRUE(HasAnyFlags(Ship().Flags, ERecordFlags::LabelsPending));
	EXPECT_EQ(OwnEdges(ShipPath), own) << "kept with the parts, resolved";

	ToolLabels().Set(ShipPath, BytesOf(ShipV2), { FString("hull"), FString("sail") });
	AnalyzeAgain();
	EXPECT_EQ(
		OwnEdges(ShipPath),
		(std::vector<FString> {
			FString::Format("Parts -> {}#part:hull hard", ShipPath),
			FString::Format("Parts -> {}#part:sail hard", ShipPath)
		}));
}

// A chain of renames: Hull is Keel now, and Mast is Hull. Each keeps the id of its older label, so the model spells its use of
// the second one Mast: the path with Hull is the first one's. Kept with the parts all the same, where the model is and after a
// move.
TEST(LabelsPendingStoreTest, APendingResultKeepsAUseSpelledWithTheOlderLabelWhoseIdThePartKeeps)
{
	using namespace registry_test;
	for (const bool bMoved : { false, true })
	{
		SCOPED_TRACE(bMoved ? "moved" : "in place");
		const FString path = "/Project/Ship.blend";
		const FString pathAfter = bMoved ? FString("/Project/Fleet/Ship.blend") : path;
		const auto makeShip = [] (const FString& Path)
		{
			SRecordUpsert ship = MakeRecord(Path, reflect::core_types::Get().Model, "Model.Blender");
			ship.Guid = MakeDerivedGuid(SGuid {}, "labels-pending", "Ship");
			return ship;
		};
		CRegistryStore store;
		store.Commit(MakeMountsDelta());
		SRegistryDelta first;
		first.FileUpserts.push_back(MakeFile(path));
		SRecordUpsert ship = makeShip(path);
		const reflect::TypeId material = reflect::core_types::Get().Material;
		ship.SubEntries.push_back(
			SSubEntryDecl { "material:Keel", MakeSubId("material:Hull"), material, ERecordFlags::None, {} });
		ship.SubEntries.push_back(
			SSubEntryDecl { "material:Hull", MakeSubId("material:Mast"), material, ERecordFlags::None, {} });
		for (const FStringView label : { "material:Keel", "material:Mast" })
		{
			ship.Edges.push_back(MakePathEdge(
				FString::Format("{}#{}", path, label), EDepFlags::Hard | EDepFlags::Declared, "Materials"));
		}
		first.RecordUpserts.push_back(std::move(ship));
		store.Commit(std::move(first));
		const auto check = [&] (const FString& Path)
		{
			const CRegistryView& view = store.Live();
			std::vector<FString> used;   // by the labels of now: a path with Hull would find Keel, whose id it is
			for (const SDependencyView& use : GetDependencies(view, FindRecord(view, Path)))
			{
				SAssetData data;
				used.push_back(view.GetRecord(use.To, data) ? data.MountPath : FString("-"));
			}
			std::sort(used.begin(), used.end());
			EXPECT_EQ(
				used,
				(std::vector<FString> {
					FString::Format("{}#material:Hull", Path), FString::Format("{}#material:Keel", Path)
				}));
		};
		check(path);

		SRegistryDelta again;
		again.FileUpserts.push_back(MakeFile(pathAfter, 200u));
		if (bMoved)
		{
			again.FileRemoves.push_back(path);
		}
		again.RecordUpserts.push_back(makeShip(pathAfter));
		again.RecordUpserts.back().Flags |= ERecordFlags::LabelsPending;
		store.Commit(std::move(again));
		check(pathAfter);
	}
}

// Another asset placed at the path in one pass (the file and its meta replaced by ones with another GUID) is a first import:
// its pending result inherits none of the parts of the asset that was there. Seen failing with the path alone deciding (as
// before R-fix): the new asset got the old one's two parts.
TEST_F(LabelsPendingTest, AnotherAssetAtThePathInheritsNoParts)
{
	Write(ShipV1);
	WriteMeta(ShipRelative, "5d1e7a3b9c0f42d68e1a2b3c4d5e6f70");
	ToolLabels().Set(ShipPath, BytesOf(ShipV1), { FString("hull"), FString("mast") });
	StartRegistry();
	ASSERT_EQ(Labels().size(), 2u);
	const SGuid before = Ship().Id.Guid;

	Write(ShipV2);
	WriteMeta(ShipRelative, "3f2a9c4e7b1d4e0f9a8b6c5d4e3f2a1b");
	Rescan();
	const SAssetData replaced = Ship();
	ASSERT_NE(replaced.Id.Guid, before) << "the premise: another asset";
	EXPECT_TRUE(HasAnyFlags(replaced.Flags, ERecordFlags::LabelsPending));
	EXPECT_TRUE(Labels().empty()) << "nothing inherited";
}

// The file and its meta move to another folder and the file is saved in the same pass (a miss): the record of its GUID keeps
// its parts at the new path, the part's edge to its sibling and the record's own edges spelled at the new path (resolved),
// and the part's problem under the new subject. Seen failing with the lookup by path alone (as before R-fix): the moved
// record had no parts.
TEST_F(LabelsPendingTest, AMoveWithItsMetaAndASaveInOnePassKeepsThePartsAtTheNewPath)
{
	constexpr FStringView movedRelative = "Флот/Корабель.rtool";
	constexpr FStringView movedPath = "/Project/Флот/Корабель.rtool";
	ToolRecordsState().bOwnEdges.store(true);
	Write(ShipV1);
	WriteMeta(ShipRelative, "1c7e0a9b33d24f1e9a6b0c1d2e3f4a5b");
	ToolLabels().Set(ShipPath, BytesOf(ShipV1), { FString("hull"), FString("mast") });
	StartRegistry();
	ASSERT_EQ(Labels().size(), 2u);
	const SGuid guid = Ship().Id.Guid;

	std::error_code ec;
	const std::filesystem::path content = Tree->Tree.ProjectContent();
	std::filesystem::create_directories((content / movedRelative.ToPath()).parent_path(), ec);
	std::filesystem::rename(content / ShipRelative.ToPath(), content / movedRelative.ToPath(), ec);
	ASSERT_FALSE(ec) << ec.message();
	std::filesystem::rename(
		content / FString::Format("{}.meta", ShipRelative).ToPath(),
		content / FString::Format("{}.meta", movedRelative).ToPath(), ec);
	ASSERT_FALSE(ec) << ec.message();
	Tree->WriteProjectContent(movedRelative, ShipV2);
	ASSERT_TRUE(Registry->ScanPathsSynchronous(std::vector<FString> { FString("/Project") }, 60.0));
	ASSERT_TRUE(Settle());

	const CRegistryView& view = Registry->Live();
	ASSERT_FALSE(view.FindByPath(ShipPath).has_value()) << "the old path is gone";
	const std::optional<SRecordId> record = view.FindByPath(movedPath);
	ASSERT_TRUE(record.has_value());
	SAssetData moved;
	ASSERT_TRUE(view.GetRecord(*record, moved));
	EXPECT_EQ(moved.Id.Guid, guid);
	EXPECT_TRUE(HasAnyFlags(moved.Flags, ERecordFlags::LabelsPending));
	std::vector<FString> labels;
	std::vector<FString> partEdges;
	view.ForEachSubEntry(*record, [&] (SRecordId Sub)
	{
		SAssetData data;
		if (view.GetRecord(Sub, data))
		{
			labels.push_back(data.Name);
		}
	});
	view.ForEachDependency(*record, EDepFlags {}, EDepFlags {}, [&] (const SDependencyView& Edge)
	{
		if (Edge.FromSub != 0u)
		{
			partEdges.push_back(FString::Format(
				"{} -> {}{}", Edge.FieldPath, Edge.TargetPath, Edge.To.IsValid() ? "" : " (unresolved)"));
		}
	});
	EXPECT_EQ(labels, (std::vector<FString> { FString("part:hull"), FString("part:mast") }));
	EXPECT_EQ(partEdges, std::vector<FString> { FString::Format("Parts.1 -> {}#part:hull", movedPath) });
	EXPECT_EQ(
		OwnEdges(movedPath),
		(std::vector<FString> {
			FString::Format("Parts -> {}#part:hull hard", movedPath),
			FString::Format("Parts -> {}#part:mast hard", movedPath)
		}));
	std::vector<FString> problems;
	view.ForEachProblem([&] (FStringView Subject, EProblemSource Source, const SDiagnostic& Diagnostic)
	{
		if (Source == EProblemSource::Analyze && Subject.Contains(FStringView("#part:")))
		{
			problems.push_back(FString::Format("{}: {}", Subject, Diagnostic.Message));
		}
	});
	EXPECT_EQ(problems, std::vector<FString> { FString::Format("{}#part:mast: {}", movedPath, PartWarning) });
}

// The same move to the path of another asset, which is gone: its parts come along, and nothing of what was there.
TEST_F(LabelsPendingTest, AMoveToThePathOfAnotherAssetKeepsTheParts)
{
	constexpr FStringView otherRelative = "Флот/Корабель.rtool";
	constexpr FStringView otherPath = "/Project/Флот/Корабель.rtool";
	constexpr FStringView other = "label oar\nlabel sail\nlabel rudder\n";
	Write(ShipV1);
	WriteMeta(ShipRelative, "1c7e0a9b33d24f1e9a6b0c1d2e3f4a5b");
	Tree->WriteProjectContent(otherRelative, other);
	WriteMeta(otherRelative, "5d1e7a3b9c0f42d68e1a2b3c4d5e6f70");
	std::error_code ec;
	const std::filesystem::path content = Tree->Tree.ProjectContent();
	// The metas have one size, and one time too, as when a checkout writes both.
	std::filesystem::last_write_time(
		content / FString::Format("{}.meta", otherRelative).ToPath(),
		std::filesystem::last_write_time(content / FString::Format("{}.meta", ShipRelative).ToPath(), ec), ec);
	ASSERT_FALSE(ec) << ec.message();
	ToolLabels().Set(ShipPath, BytesOf(ShipV1), { FString("hull"), FString("mast") });
	ToolLabels().Set(otherPath, BytesOf(other), { FString("oar"), FString("sail"), FString("rudder") });
	StartRegistry();
	ASSERT_EQ(Labels().size(), 2u);
	const SGuid guid = Ship().Id.Guid;

	for (const char* suffix : { "", ".meta" })
	{
		std::filesystem::rename(
			content / FString::Format("{}{}", ShipRelative, suffix).ToPath(),
			content / FString::Format("{}{}", otherRelative, suffix).ToPath(), ec);
		ASSERT_FALSE(ec) << ec.message();
	}
	Tree->WriteProjectContent(otherRelative, ShipV2);
	ASSERT_TRUE(Registry->ScanPathsSynchronous(std::vector<FString> { FString("/Project") }, 60.0));
	ASSERT_TRUE(Settle());

	const CRegistryView& view = Registry->Live();
	const std::optional<SRecordId> record = view.FindByPath(otherPath);
	ASSERT_TRUE(record.has_value());
	SAssetData moved;
	ASSERT_TRUE(view.GetRecord(*record, moved));
	EXPECT_EQ(moved.Id.Guid, guid);
	EXPECT_TRUE(HasAnyFlags(moved.Flags, ERecordFlags::LabelsPending));
	std::vector<FString> labels;
	view.ForEachSubEntry(*record, [&] (SRecordId Sub)
	{
		SAssetData data;
		labels.push_back(view.GetRecord(Sub, data) ? data.Name : FString());
	});
	EXPECT_EQ(labels, (std::vector<FString> { FString("part:hull"), FString("part:mast") }));
}

// A copy of the file and its meta (one GUID, two files) saved in the same pass is no move: the original stays where it is, and
// the copy's pending result inherits none of its parts. Seen failing with the lookup by GUID taking any record of the GUID
// (before this rule asked that the delta removes its path): the copy got the original's two parts.
TEST_F(LabelsPendingTest, ACopyWithTheSameMetaInheritsNoParts)
{
	constexpr FStringView copyRelative = "Кораблі/Копія.rtool";
	constexpr FStringView copyPath = "/Project/Кораблі/Копія.rtool";
	Write(ShipV1);
	WriteMeta(ShipRelative, "8b4d2f6a1e9c4a7b8d3e5f60718293a4");
	ToolLabels().Set(ShipPath, BytesOf(ShipV1), { FString("hull"), FString("mast") });
	StartRegistry();
	ASSERT_EQ(Labels().size(), 2u);

	Tree->WriteProjectContent(copyRelative, ShipV2);
	WriteMeta(copyRelative, "8b4d2f6a1e9c4a7b8d3e5f60718293a4");
	ASSERT_TRUE(Registry->ScanPathsSynchronous(std::vector<FString> { FString("/Project") }, 60.0));
	ASSERT_TRUE(Settle());
	const CRegistryView& view = Registry->Live();
	ASSERT_TRUE(view.FindByPath(ShipPath).has_value()) << "the original stays";
	EXPECT_EQ(Labels(), (std::vector<FString> { FString("part:hull"), FString("part:mast") })) << "and keeps its parts";
	const std::optional<SStoredFile> copy = FindStoredFile(view, copyPath);
	ASSERT_TRUE(copy.has_value() && copy->Record.IsValid());
	EXPECT_TRUE(HasAnyFlags(copy->Flags, ERecordFlags::LabelsPending));
	uint32 copyParts = 0u;
	view.ForEachSubEntry(copy->Record, [&copyParts] (SRecordId) { ++copyParts; });
	EXPECT_EQ(copyParts, 0u) << "a first import";
}

// The flag is persisted: a writer's snapshot carries it to the next start, whose scan finds the stamp current and analyzes
// nothing.
TEST_F(LabelsPendingTest, TheFlagSurvivesASnapshot)
{
	Write(ShipV1);
	StartRegistry(true);
	ASSERT_TRUE(HasAnyFlags(Ship().Flags, ERecordFlags::LabelsPending));
	ASSERT_TRUE(Registry->WriteSnapshotNow());
	StopRegistry();
	const uint32 analyzesBefore = ToolRecordsState().Analyzes.load();

	StartRegistry(false, true);
	EXPECT_TRUE(HasAnyFlags(Ship().Flags, ERecordFlags::LabelsPending)) << "from the snapshot";
	EXPECT_EQ(ToolRecordsState().Analyzes.load(), analyzesBefore) << "the stamp is current: nothing analyzed";
	EXPECT_TRUE(Labels().empty());
}

// LabelsPending is one of the catalog's VolatileFlags: the re-analysis after an export that found the labels the record kept
// only clears the flag, so a loader following the record (and its parts) is told of nothing; a hit that changes the labels
// is told of.
TEST_F(LabelsPendingTest, ClearingTheFlagAloneChangesNothingALoaderFollows)
{
	Write(ShipV1);
	ToolLabels().Set(ShipPath, BytesOf(ShipV1), { FString("hull"), FString("mast") });
	StartRegistry();
	Write(ShipV2);
	Rescan();
	ASSERT_TRUE(HasAnyFlags(Ship().Flags, ERecordFlags::LabelsPending));
	ASSERT_EQ(Labels().size(), 2u);

	Catalog = std::make_unique<CRegistryCatalog>(*Registry);
	const SAssetData ship = Ship();
	const SAssetId64 hull = MakeAssetId64(SAssetId { ship.Id.Guid, MakeSubId("part:hull") });
	ASSERT_TRUE(Catalog->Find(ship.Id64).has_value());   // followed from now on
	ASSERT_TRUE(Catalog->Find(hull).has_value());
	Catalog->DrainChanged([] (SAssetId64) {});

	const uint64 revision = Registry->GetRevision();
	ToolLabels().Set(ShipPath, BytesOf(ShipV2), { FString("hull"), FString("mast") });
	AnalyzeAgain();
	ASSERT_GT(Registry->GetRevision(), revision) << "the re-analysis committed";
	ASSERT_FALSE(HasAnyFlags(Ship().Flags, ERecordFlags::LabelsPending));
	std::vector<uint64> changed;
	Catalog->DrainChanged([&] (SAssetId64 Id) { changed.push_back(Id.Value); });
	EXPECT_TRUE(std::find(changed.begin(), changed.end(), ship.Id64.Value) == changed.end())
		<< "the flag alone is volatile";
	EXPECT_TRUE(std::find(changed.begin(), changed.end(), hull.Value) == changed.end());

	// A hit that renames a part is told of.
	Write("label hull\nlabel keel\n");
	ToolLabels().Set(ShipPath, BytesOf("label hull\nlabel keel\n"), { FString("hull"), FString("keel") });
	Rescan();
	changed.clear();
	Catalog->DrainChanged([&] (SAssetId64 Id) { changed.push_back(Id.Value); });
	EXPECT_TRUE(std::find(changed.begin(), changed.end(), ship.Id64.Value) != changed.end());
}
#endif
