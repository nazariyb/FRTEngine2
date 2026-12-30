// Identity in the registry (Assets/AssetRegistry.h, design §5.2-§5.4, M4's E4): a file's meta gives its record the
// meta's GUID, and a FILES row of class Meta that no count, `files` field or dump line shows; a file without a meta
// keeps its provisional id and dumps as in M3, so a provisional id never reaches a golden; an unchanged meta of an
// unchanged file is never opened, a meta edit re-evaluates the record in memory, a lost meta keeps the identity and a
// broken one its salvaged GUID (the record's own while a conflict's two Guid: lines still name it, whichever comes
// first; a provisional id, when it salvages none, is no identity: fixing that meta tombstones nothing); the meta's
// values beat the rules (an Importer pin claims a file no rule claims); two records with one GUID answer for the
// smallest path and a move with its meta is a move to listeners; SubAssets
// renames keep an id and remaps add an edge. E4b: the meta's Aliases and FormerPaths resolve lookups and its bytes are
// kept in METAS (a re-evaluation reads them there, never the disk); a removed file with a meta-given GUID, or a GUID
// edited by hand, leaves a tombstone that the identity's return clears; a warm start keeps all of it. F3: a Broken or
// lost meta keeps the values of its last good METAS copy (labels, cook rule, Importer pin, SubAssets renames), on the
// re-evaluate and the analyze path; without a copy a Broken meta blocks its record's import until it is fixed. Small
// non-ASCII trees in the temp directory, no lifecycle (null desc).
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <system_error>
#include <thread>
#include <vector>

#include "../Discovery/DiscoveryTestUtils.h"
#include "../Rules/RulesTestUtils.h"
#include "AssetRegistryTestAccess.h"
#include "Reflect/TypeRegistry.h"
#include "RegistryTestFixture.h"
#include "ToolRecordTestSupport.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/AssetTypes.h"
#include "Assets/FileWatcherService.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/Timestamp.h"
#include "Reflect/DataTreeJson.h"

#include <Windows.h>

using namespace frt;
using namespace frt::assets;
using frt::test::rules::CRulesTree;


namespace
{
constexpr FStringLiteral GuidA = "5d1e7a3b9c0f42d68e1a2b3c4d5e6f70";
constexpr FStringLiteral GuidB = "3f2a9c4e7b1d4e0f9a8b6c5d4e3f2a1b";
constexpr FStringLiteral GuidC = "1c7e0a9b33d24f1e9a6b0c1d2e3f4a5b";
constexpr FStringLiteral GuidD = "8b4d2f6a1e9c4a7b8d3e5f60718293a4";

SGuid MakeGuid (FStringView Text)
{
	const std::optional<SGuid> guid = SGuid::Parse(Text);
	EXPECT_TRUE(guid.has_value());
	return guid.value_or(SGuid {});
}

// A PNG's header as stb_image's info reads it (AssetRegistryTest's).
std::vector<uint8> MakePng (uint32 Size)
{
	std::vector<uint8> png = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
	const auto u32 = [&] (uint32 Value)
	{
		png.insert(png.end(), { uint8(Value >> 24u), uint8(Value >> 16u), uint8(Value >> 8u), uint8(Value) });
	};
	u32(13u);
	png.insert(png.end(), { 'I', 'H', 'D', 'R' });
	u32(Size);
	u32(Size);
	png.insert(png.end(), { 8u, 6u, 0u, 0u, 0u });
	u32(0u);
	for (const char* type : { "IDAT", "IEND" })
	{
		u32(0u);
		png.insert(png.end(), type, type + 4);
		u32(0u);
	}
	return png;
}

// "FormatVersion: 1", the GUID, then Rest (more keys, already in YAML).
FString MetaText (FStringView Guid, FStringView Rest = {})
{
	return FString::Format("FormatVersion: 1\nGuid: {}\n{}", Guid, Rest);
}


class CMetaTree : public CRulesTree
{
public:
	explicit CMetaTree (FStringView Name)
		: CRulesTree(Name)
	{}

	void WritePng (FStringView Relative, uint32 Size = 4u) const
	{
		const std::filesystem::path path = Tree.ProjectContent() / Relative.ToPath();
		frt::test::rules::MakeDirectories(path.parent_path());
		ASSERT_TRUE(platform::WriteFileBytes(path, MakePng(Size)));
	}

	void WriteMeta (FStringView Relative, FStringView Text) const { WriteProjectContent(GetMetaPath(Relative), Text); }

	// Second gets the time of First, as a checkout gives it to many files.
	void SetOneTime (FStringView First, FStringView Second) const
	{
		std::error_code ec;
		const std::filesystem::path content = Tree.ProjectContent();
		const auto time = std::filesystem::last_write_time(content / First.ToPath(), ec);
		std::filesystem::last_write_time(content / Second.ToPath(), time, ec);
		ASSERT_FALSE(ec) << ec.message();
	}

	void Remove (FStringView Relative) const
	{
		std::error_code ec;
		std::filesystem::remove(Tree.ProjectContent() / Relative.ToPath(), ec);
	}

	void Rename (FStringView From, FStringView To) const
	{
		std::error_code ec;
		std::filesystem::create_directories((Tree.ProjectContent() / To.ToPath()).parent_path(), ec);
		// A virus scanner holds a file that was just written, and Windows moves no folder with an open file.
		for (uint32 attempt = 0u; attempt < 250u; ++attempt)
		{
			std::filesystem::rename(Tree.ProjectContent() / From.ToPath(), Tree.ProjectContent() / To.ToPath(), ec);
			if (!ec)
			{
				return;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		}
		FAIL() << ec.message();
	}

	[[nodiscard]] std::shared_ptr<const CMountTable> Mounts () const
	{
		return std::make_shared<const CMountTable>(Resolve());
	}
};


jobs::SWorkerPoolDesc MakePoolDesc ()
{
	jobs::SWorkerPoolDesc desc;
	desc.ThreadCount = 2u;
	desc.Name = "Registry Meta Test";
	return desc;
}

std::unique_ptr<CAssetRegistry> Open (
	jobs::CWorkerPool& Pool,
	std::shared_ptr<const CMountTable> Mounts,
	bool bWriter = false)
{
	SAssetRegistryDesc desc;
	desc.Mounts = std::move(Mounts);
	desc.Pool = &Pool;
	desc.bWriter = bWriter;
	desc.bLoadSnapshots = bWriter;
	auto registry = std::make_unique<CAssetRegistry>(std::move(desc));
	registry->Start();
	EXPECT_TRUE(registry->WaitForInitialScan(60.0));
	return registry;
}

FString DumpOf (const CRegistryView& View)
{
	FString text;
	View.DumpText(text);
	return text;
}

std::optional<SAssetData> FindById (const CRegistryView& View, const SAssetId& Id)
{
	SAssetData data;
	const std::optional<SRecordId> record = View.Find(Id);
	return record.has_value() && View.GetRecord(*record, data) ? std::optional<SAssetData>(data) : std::nullopt;
}

FString PathOf (const CRegistryView& View, FStringView Guid)
{
	const std::optional<SAssetData> data = FindById(View, SAssetId { MakeGuid(Guid), 0u });
	return data.has_value() ? data->MountPath : FString();
}

// The tables of Registry are those that a scan from nothing makes.
void ExpectAsNew (const CAssetRegistry& Registry, const CMetaTree& Tree)
{
	jobs::CWorkerPool pool(MakePoolDesc());
	std::unique_ptr<CAssetRegistry> fresh = Open(pool, Tree.Mounts());
	EXPECT_EQ(DumpOf(Registry.Live()), DumpOf(fresh->Live()));
	fresh->ShutDown();
}

using RevisionsByGuid_T = std::map<SGuid, std::set<uint64>>;

// The revisions since Before that removed a record of each GUID, and those that added one.
void ListRevisions (
	const CAssetRegistry& Registry,
	uint64 Before,
	RevisionsByGuid_T& OutRemoved,
	RevisionsByGuid_T& OutAdded)
{
	EXPECT_TRUE(Registry.ForEachChangeSince(Before, [&] (const SRecordChange& Change)
	{
		if (Change.Kind == ERecordChange::Removed || Change.Kind == ERecordChange::Added)
		{
			(Change.Kind == ERecordChange::Removed ? OutRemoved : OutAdded)[Change.Id.Guid].insert(Change.Revision);
		}
	}));
}

// Since Before each asset of Guids went from one path to another, and its id led to it at every revision: it was found at the
// new one before it was gone from the old one, or in the same commit.
void ExpectNoGap (const CAssetRegistry& Registry, uint64 Before, std::span<const FString> Guids)
{
	RevisionsByGuid_T removed;
	RevisionsByGuid_T added;
	ListRevisions(Registry, Before, removed, added);
	for (const FString& text : Guids)
	{
		const SGuid guid = MakeGuid(text);
		ASSERT_EQ(added[guid].size(), 1u) << text.CStr();
		ASSERT_EQ(removed[guid].size(), 1u) << text.CStr();
		EXPECT_LE(*added[guid].begin(), *removed[guid].begin())
			<< text.CStr() << ": gone in one commit and back in a later one";
	}
}


// A registry over Tree that a watcher tells of its files.
struct WatchedRegistry_T
{
	explicit WatchedRegistry_T (const CMetaTree& Tree)
		: Watcher(MakeSettings())
		, Pool(MakePoolDesc())
	{
		SAssetRegistryDesc desc;
		desc.Mounts = Tree.Mounts();
		desc.Pool = &Pool;
		desc.bWriter = true;
		desc.Watcher = &Watcher;
		for (const SMount& mount : desc.Mounts->GetMounts())
		{
			Watcher.AddMount(mount.ContentDir);
			Watcher.AddMount(mount.RulesFile.parent_path());
		}
		Registry = std::make_unique<CAssetRegistry>(std::move(desc));
		Registry->Start();
		EXPECT_TRUE(Registry->WaitForInitialScan(60.0));
	}

	~WatchedRegistry_T () { Registry->ShutDown(); }

	[[nodiscard]] static SFileWatcherSettings MakeSettings ()
	{
		SFileWatcherSettings settings;
		settings.SettleMs = 50u;
		settings.RemoveGraceMs = 100u;
		return settings;
	}

	CFileWatcherService Watcher;
	jobs::CWorkerPool Pool;
	std::unique_ptr<CAssetRegistry> Registry;
};


/**
 * Runs Scan. Each asset of Guids must go from its old path in the commit that brings it to the new one, so that its id leads to
 * it at every revision, and listeners must hear of no removal. The number of moves that they hear of, other assets' included.
 */
uint32 ExpectOnlyMoves (CAssetRegistry& Registry, std::span<const FString> Guids, const std::function<void()>& Scan)
{
	std::vector<SAssetChangeSet> changes;
	const SDelegateHandle handle =
		Registry.OnAssetsChanged().Add([&] (const SAssetChangeSet& Changes) { changes.push_back(Changes); });
	const uint64 before = Registry.GetRevision();
	Scan();
	Registry.OnAssetsChanged().Remove(handle);
	RevisionsByGuid_T removed;
	RevisionsByGuid_T added;
	ListRevisions(Registry, before, removed, added);
	std::set<SGuid> watched;
	for (const FString& guid : Guids)
	{
		watched.insert(MakeGuid(guid));
		EXPECT_EQ(removed[MakeGuid(guid)], added[MakeGuid(guid)]) << guid.CStr();
	}
	uint32 moves = 0u;
	for (const SAssetChangeSet& set : changes)
	{
		moves += static_cast<uint32>(set.Moved.size());
		for (const SAssetChange& change : set.Removed)
		{
			EXPECT_FALSE(watched.contains(change.Id.Guid)) << change.MountPath.CStr();
		}
	}
	return moves;
}

SGuid GuidAt (const CRegistryView& View, FStringView MountPath)
{
	SAssetData data;
	const std::optional<SRecordId> record = View.FindByPath(MountPath);
	return record.has_value() && View.GetRecord(*record, data) ? data.Id.Guid : SGuid {};
}

std::vector<SDiagnostic> ProblemsOf (const CRegistryView& View, uint32 Code)
{
	std::vector<SDiagnostic> found;
	View.ForEachProblem([&] (FStringView, EProblemSource, const SDiagnostic& Diagnostic)
	{
		if (Diagnostic.Code == Code)
		{
			found.push_back(Diagnostic);
		}
	});
	return found;
}
}


TEST(RegistryMeta, AFileWithAMetaTakesItsGuidAndAMetaRowThatNoCountOrDumpLineShows)
{
	CMetaTree tree("Ідентичність");
	tree.WritePng("Textures/Камінь.png");
	const FString metaText = MetaText(GuidA, "Labels:\n  - Rock\n");
	tree.WriteMeta("Textures/Камінь.png", metaText);
	tree.WritePng("Textures/Трава.png");
	tree.WriteMeta("Textures/Gone.png", MetaText(GuidB));
	jobs::CWorkerPool pool(MakePoolDesc());
	std::unique_ptr<CAssetRegistry> registry = Open(pool, tree.Mounts());
	const CRegistryView& view = registry->Live();

	EXPECT_EQ(PathOf(view, GuidA), "/Project/Textures/Камінь.png");
	const std::optional<SStoredFile> rock = FindStoredFile(view, "/Project/Textures/Камінь.png");
	ASSERT_TRUE(rock.has_value());
	EXPECT_EQ(rock->MetaState, EMetaState::Paired);
	EXPECT_EQ(rock->MetaHash, HashMetaBytes(metaText));
	const std::optional<SStoredFile> rockMeta = FindStoredFile(view, "/Project/Textures/Камінь.png.meta");
	ASSERT_TRUE(rockMeta.has_value());
	EXPECT_EQ(rockMeta->Class, EFileClass::Meta);
	EXPECT_EQ(rockMeta->MetaState, EMetaState::Paired);
	EXPECT_FALSE(rockMeta->Record.IsValid());
	const std::optional<SStoredFile> orphan = FindStoredFile(view, "/Project/Textures/Gone.png.meta");
	ASSERT_TRUE(orphan.has_value());
	EXPECT_EQ(orphan->Class, EFileClass::Meta);
	EXPECT_EQ(orphan->MetaState, EMetaState::Orphan);
	EXPECT_TRUE(PathOf(view, GuidB).IsEmpty()) << "an orphan's bytes are not read: it names no record";

	const std::optional<SStoredFile> grass = FindStoredFile(view, "/Project/Textures/Трава.png");
	ASSERT_TRUE(grass.has_value());
	EXPECT_EQ(grass->MetaState, EMetaState::PendingMeta);
	EXPECT_EQ(grass->Guid, MakeProvisionalGuid("/Project/Textures/Трава.png"));

	EXPECT_EQ(view.GetMetaFileCount(), 2u);
	uint32 rows = 0u;
	view.ForEachFile([&] (uint32) { ++rows; });
	EXPECT_EQ(view.GetFileCount(), rows - 2u) << "metas are no files of the count";

	const FString dump = DumpOf(view);
	const size_t pngSize = MakePng(4u).size();
	EXPECT_TRUE(dump.View().Contains(
		FString::Format(
			"  file /Project/Textures/Камінь.png Asset size={} meta=Paired\n    record guid={} type=frt.Texture",
			pngSize, GuidA).View()))
		<< dump.CStr();
	EXPECT_TRUE(dump.View().Contains(FStringView("    labels authored:Rock\n"))) << dump.CStr();
	EXPECT_TRUE(dump.View().Contains(
		FString::Format("  file /Project/Textures/Трава.png Asset size={}\n    record type=frt.Texture", pngSize)
			.View()))
		<< dump.CStr();
	EXPECT_FALSE(dump.View().Contains(FStringView(".meta"))) << "no meta has a line: " << dump.CStr();
	uint32 guids = 0u;
	view.DumpJson([&] (FStringView Line)
	{
		reflect::CDataTree tree;
		ASSERT_TRUE(reflect::ParseJson(Line, tree)) << FString(Line).CStr();
		const FStringView kind = tree.Find("kind").AsText().value_or(FStringView());
		const FStringView path = tree.Find("path").AsText().value_or(FStringView());
		EXPECT_FALSE(path.EndsWith(FStringView(".meta"))) << FString(Line).CStr();
		if (path == FStringView("/Project/Textures/Камінь.png"))
		{
			EXPECT_EQ(
				tree.Find(kind == FStringView("file") ? "meta" : "guid").AsText().value_or(FStringView()),
				kind == FStringView("file") ? FStringView("Paired") : GuidA.View())
				<< FString(Line).CStr();
			guids += kind == FStringView("record") ? 1u : 0u;
		}
		if (path == FStringView("/Project/Textures/Трава.png"))
		{
			EXPECT_FALSE(tree.Find("guid").IsValid()) << FString(Line).CStr();
			EXPECT_FALSE(tree.Find("meta").IsValid()) << FString(Line).CStr();
		}
	});
	EXPECT_EQ(guids, 1u);
	registry->ShutDown();
}

TEST(RegistryMeta, AWarmStartOpensNoMetaAndAMetaEditIsReEvaluatedWithoutAnalyze)
{
	CMetaTree tree("Тепло");
	tree.WritePng("Textures/Камінь.png");
	tree.WriteMeta("Textures/Камінь.png", MetaText(GuidA));
	jobs::CWorkerPool pool(MakePoolDesc());
	FString cold;
	{
		std::unique_ptr<CAssetRegistry> registry = Open(pool, tree.Mounts(), true);
		EXPECT_EQ(registry->GetCounters().MetasRead, 1u);
		cold = DumpOf(registry->Live());
		registry->ShutDown();
	}

	std::unique_ptr<CAssetRegistry> registry = Open(pool, tree.Mounts(), true);
	const CRegistryView& view = registry->Live();
	EXPECT_EQ(DumpOf(view), cold);
	EXPECT_EQ(registry->GetCounters().MetasRead, 0u) << "an unchanged meta of an unchanged file is never opened";
	EXPECT_EQ(registry->GetCounters().Analyzed, 0u);

	const std::vector<FString> folder = { "/Project/Textures" };
	tree.WriteMeta("Textures/Камінь.png", MetaText(GuidA, "Labels:\n  - Rock\nCook: Never\n"));
	ASSERT_TRUE(registry->ScanPathsSynchronous(folder, 30.0));
	EXPECT_EQ(registry->GetCounters().Analyzed, 0u) << "Cook and Labels are not Analyze-relevant";
	EXPECT_EQ(registry->GetCounters().MetasRead, 1u);
	EXPECT_GE(registry->GetCounters().ReEvaluated, 1u);
	SAssetData data;
	const std::optional<SRecordId> record = registry->Live().FindByPath("/Project/Textures/Камінь.png");
	ASSERT_TRUE(record.has_value());
	const FString edited = DumpOf(registry->Live());
	EXPECT_TRUE(edited.View().Contains(FStringView("cook=Never"))) << edited.CStr();
	EXPECT_TRUE(edited.View().Contains(FStringView("labels authored:Rock"))) << edited.CStr();

	// Another GUID in the meta: the record takes it, in memory; the old id answers nothing, and to a listener the old
	// id went and the new one came (never a Modified of an id it never saw added).
	std::vector<SAssetChangeSet> changes;
	const SDelegateHandle handle =
		registry->OnAssetsChanged().Add([&] (const SAssetChangeSet& Changes) { changes.push_back(Changes); });
	tree.WriteMeta(
		"Textures/Камінь.png", MetaText(GuidC, "# the GUID was edited by hand\nLabels:\n  - Rock\nCook: Never\n"));
	ASSERT_TRUE(registry->ScanPathsSynchronous(folder, 30.0));
	registry->OnAssetsChanged().Remove(handle);
	EXPECT_EQ(PathOf(registry->Live(), GuidC), "/Project/Textures/Камінь.png");
	EXPECT_TRUE(PathOf(registry->Live(), GuidA).IsEmpty());
	EXPECT_EQ(registry->GetCounters().Analyzed, 0u);
	std::vector<SAssetChange> added;
	std::vector<SAssetChange> removed;
	for (const SAssetChangeSet& set : changes)
	{
		EXPECT_FALSE(set.bRefreshAll);
		EXPECT_TRUE(set.Modified.empty()) << set.Modified[0].MountPath.CStr();
		EXPECT_TRUE(set.Moved.empty());
		added.insert(added.end(), set.Added.begin(), set.Added.end());
		removed.insert(removed.end(), set.Removed.begin(), set.Removed.end());
	}
	ASSERT_EQ(added.size(), 1u);
	ASSERT_EQ(removed.size(), 1u);
	EXPECT_EQ(added[0].Id, (SAssetId { MakeGuid(GuidC), 0u }));
	EXPECT_EQ(added[0].MountPath, "/Project/Textures/Камінь.png");
	EXPECT_EQ(removed[0].Id, (SAssetId { MakeGuid(GuidA), 0u }));
	EXPECT_EQ(removed[0].MountPath, "/Project/Textures/Камінь.png");

	// The meta lost: identity stays (no provisional id), and so does the stored pairing until the lifecycle decides.
	tree.Remove("Textures/Камінь.png.meta");
	ASSERT_TRUE(registry->ScanPathsSynchronous(folder, 30.0));
	EXPECT_EQ(PathOf(registry->Live(), GuidC), "/Project/Textures/Камінь.png");
	EXPECT_EQ(registry->Live().GetMetaFileCount(), 0u);
	EXPECT_EQ(FindStoredFile(registry->Live(), "/Project/Textures/Камінь.png")->MetaState, EMetaState::Paired);

	// A broken meta: its salvaged GUID, and the state Broken.
	tree.WriteMeta("Textures/Камінь.png", MetaText(GuidB, "Settings: [\n"));
	ASSERT_TRUE(registry->ScanPathsSynchronous(folder, 30.0));
	EXPECT_EQ(PathOf(registry->Live(), GuidB), "/Project/Textures/Камінь.png");
	EXPECT_EQ(FindStoredFile(registry->Live(), "/Project/Textures/Камінь.png")->MetaState, EMetaState::Broken);
	EXPECT_TRUE(DumpOf(registry->Live()).View().Contains(FStringView("meta=Broken")));
	EXPECT_TRUE(ProblemsOf(registry->Live(), Meta004).empty()) << "no lifecycle, no META problems";

	// A broken meta with no GUID to salvage: the record keeps a provisional id, which no dump shows.
	tree.WritePng("Textures/Трава.png");
	tree.WriteMeta("Textures/Трава.png", "FormatVersion: 1\nSettings: [\n");
	ASSERT_TRUE(registry->ScanPathsSynchronous(folder, 30.0));
	const std::optional<SStoredFile> grass = FindStoredFile(registry->Live(), "/Project/Textures/Трава.png");
	ASSERT_TRUE(grass.has_value());
	EXPECT_EQ(grass->MetaState, EMetaState::Broken);
	EXPECT_EQ(grass->Guid, MakeProvisionalGuid("/Project/Textures/Трава.png"));
	const FString broken = DumpOf(registry->Live());
	EXPECT_TRUE(broken.View().Contains(
		FString::Format(
			"  file /Project/Textures/Трава.png Asset size={} meta=Broken\n    record type=frt.Texture",
			MakePng(4u).size()).View()))
		<< broken.CStr();
	EXPECT_TRUE(broken.View().Contains(FString::Format("record guid={}", GuidB).View())) << broken.CStr();
	uint32 guids = 0u;
	registry->Live().DumpJson([&] (FStringView Line)
	{
		if (Line.Contains(FStringView("Трава.png")))
		{
			EXPECT_FALSE(Line.Contains(FStringView("\"guid\""))) << FString(Line).CStr();
		}
		guids += Line.Contains(FStringView("\"guid\"")) ? 1u : 0u;
	});
	EXPECT_EQ(guids, 1u) << "only Камінь.png's record has a meta GUID";

	// That meta fixed by hand: the provisional id was never an identity, so it leaves no tombstone (§4.6's "GUID edited
	// by hand" is about a meta-given one).
	const uint32 tombstones = registry->Live().GetTombstoneCount();
	tree.WriteMeta("Textures/Трава.png", MetaText(GuidD));
	ASSERT_TRUE(registry->ScanPathsSynchronous(folder, 30.0));
	EXPECT_EQ(PathOf(registry->Live(), GuidD), "/Project/Textures/Трава.png");
	EXPECT_FALSE(registry->Live().FindTombstone(MakeProvisionalGuid("/Project/Textures/Трава.png")).has_value());
	EXPECT_EQ(registry->Live().GetTombstoneCount(), tombstones);
	registry->ShutDown();
}

/**
 * A conflict between two Guid: lines (§4.6's Broken row) keeps the record's own GUID whichever side git wrote first; a
 * rebase writes upstream's first, so the GUID the record holds is often the second. The record keeps it with its METAS
 * copy, leaves no tombstone and no Removed/Added to listeners, and a reference to it stays resolved, on the re-evaluate
 * path (only the meta changed) as on the analyze path (the source in conflict too). A stored GUID that neither side
 * names is a GUID edited by hand: the first salvaged one replaces it and the old one is tombstoned.
 */
TEST(RegistryMeta, AConflictBetweenTwoGuidLinesKeepsTheRecordsOwnGuidWhicheverSideComesFirst)
{
	CMetaTree tree("Перебазування");
	constexpr FStringView logo = "/Project/Textures/Лого.png";
	tree.WritePng("Textures/Лого.png");
	tree.WriteMeta("Textures/Лого.png", MetaText(GuidB));
	tree.WriteProjectContent("Models/Box.gltf", R"({"asset":{"version":"2.0"},"materials":[{"name":"Skin"}]})");
	tree.WriteMeta(
		"Models/Box.gltf",
		MetaText(
			GuidC,
			"SubAssets:\n  Remap:\n    \"material:Skin\": { $asset: " + FString(GuidB)
				+ ", path: /Project/Textures/Лого.png }\n"));
	jobs::CWorkerPool pool(MakePoolDesc());
	std::unique_ptr<CAssetRegistry> registry = Open(pool, tree.Mounts());
	const SGuid b = MakeGuid(GuidB);
	ASSERT_TRUE(registry->Live().FindMetaCopy(b).has_value());
	const auto remapResolved = [&]
	{
		const CRegistryView& view = registry->Live();
		const std::optional<SRecordId> box = view.Find(SAssetId { MakeGuid(GuidC), 0u });
		const std::optional<SRecordId> target = view.FindByPath(logo);
		bool bResolved = false;
		if (box.has_value() && target.has_value())
		{
			view.ForEachDependency(*box, EDepFlags {}, EDepFlags {}, [&] (const SDependencyView& Edge)
			{
				bResolved = bResolved || (Edge.FieldPath == "SubAssets.Remap.material:Skin" && Edge.To == *target);
			});
		}
		return bResolved;
	};
	ASSERT_TRUE(remapResolved());

	const auto conflict = [] (FStringView First, FStringView Second)
	{
		return FString::Format(
			"FormatVersion: 1\n<<<<<<< HEAD\nGuid: {}\n=======\nGuid: {}\n>>>>>>> local\n", First, Second);
	};
	const std::vector<FString> folder = { "/Project/Textures" };
	const uint64 before = registry->GetRevision();
	struct SStep
	{
		FStringView First;
		FStringView Second;
		bool bSourceToo;
	};
	const SStep steps[] = {
		SStep { GuidA, GuidB, false },
		SStep { GuidB, GuidA, false },
		SStep { GuidA, GuidB, true }
	};
	for (const SStep& step : steps)
	{
		if (step.bSourceToo)
		{
			const std::filesystem::path png = tree.Tree.ProjectContent() / FStringView("Textures/Лого.png").ToPath();
			ASSERT_TRUE(platform::WriteFileBytes(png, MakePng(8u)));
		}
		const FStringView note = step.bSourceToo ? FStringView("# the image too\n") : FStringView();
		tree.WriteMeta("Textures/Лого.png", conflict(step.First, step.Second) + note);
		ASSERT_TRUE(registry->ScanPathsSynchronous(folder, 30.0));
		const CRegistryView& view = registry->Live();
		const FString context = FString::Format("{} first, the source changed: {}", step.First, step.bSourceToo);
		EXPECT_EQ(PathOf(view, GuidB), logo) << context.CStr();
		EXPECT_EQ(FindStoredFile(view, logo)->MetaState, EMetaState::Broken) << context.CStr();
		EXPECT_TRUE(view.FindMetaCopy(b).has_value()) << context.CStr();
		EXPECT_FALSE(view.FindTombstone(b).has_value()) << context.CStr();
		EXPECT_TRUE(remapResolved()) << context.CStr();
	}
	EXPECT_GE(registry->GetCounters().Analyzed, 1u) << "the last step analyzed the image";
	EXPECT_TRUE(registry->ForEachChangeSince(before, [&] (const SRecordChange& Change)
	{
		EXPECT_FALSE(Change.Kind == ERecordChange::Added || Change.Kind == ERecordChange::Removed)
			<< Change.MountPath.CStr();
	}));

	// Neither side names the record's GUID (D, edited in by hand before): the first salvaged one replaces it.
	tree.WriteMeta("Textures/Лого.png", MetaText(GuidD));
	ASSERT_TRUE(registry->ScanPathsSynchronous(folder, 30.0));
	ASSERT_EQ(PathOf(registry->Live(), GuidD), logo);
	tree.WriteMeta("Textures/Лого.png", conflict(GuidA, GuidB));
	ASSERT_TRUE(registry->ScanPathsSynchronous(folder, 30.0));
	EXPECT_EQ(PathOf(registry->Live(), GuidA), logo);
	EXPECT_TRUE(registry->Live().FindTombstone(MakeGuid(GuidD)).has_value());
	registry->ShutDown();
}

TEST(RegistryMeta, AnImporterPinClaimsAFileAndAWarmStartAnalyzesNothing)
{
	CMetaTree tree("Закріплення");
	tree.WriteProjectContent("Notes/дані.bin", "data");
	tree.WriteMeta("Notes/дані.bin", MetaText(GuidA, "Importer: Raw\n"));
	tree.WriteProjectContent("Notes/інше.bin", "other");
	jobs::CWorkerPool pool(MakePoolDesc());
	FString cold;
	{
		std::unique_ptr<CAssetRegistry> registry = Open(pool, tree.Mounts(), true);
		const CRegistryView& view = registry->Live();
		const std::optional<SStoredFile> pinned = FindStoredFile(view, "/Project/Notes/дані.bin");
		ASSERT_TRUE(pinned.has_value());
		EXPECT_EQ(pinned->Class, EFileClass::Raw);
		EXPECT_EQ(pinned->Type, reflect::core_types::Get().Raw);
		EXPECT_EQ(pinned->Guid, MakeGuid(GuidA));
		const std::vector<SDiagnostic> unclaimed = ProblemsOf(view, Rule002);
		ASSERT_EQ(unclaimed.size(), 1u);
		EXPECT_TRUE(unclaimed[0].Message.View().Contains(FStringView("інше.bin"))) << unclaimed[0].Message.CStr();
		EXPECT_FALSE(unclaimed[0].Message.View().Contains(FStringView("2 files"))) << unclaimed[0].Message.CStr();
		cold = DumpOf(view);
		registry->ShutDown();
	}
	std::unique_ptr<CAssetRegistry> registry = Open(pool, tree.Mounts(), true);
	EXPECT_EQ(DumpOf(registry->Live()), cold);
	EXPECT_EQ(registry->GetCounters().Analyzed, 0u);
	EXPECT_EQ(registry->GetCounters().ReEvaluated, 0u);
	registry->ShutDown();
}

TEST(RegistryMeta, TwoRecordsWithOneGuidAnswerForTheSmallestPathAndAMoveWithItsMetaIsAMove)
{
	CMetaTree tree("Копія");
	tree.WritePng("Textures/B.png");
	tree.WriteMeta("Textures/B.png", MetaText(GuidA));
	tree.WritePng("Textures/a.png");
	tree.WriteMeta("Textures/a.png", MetaText(GuidA));
	jobs::CWorkerPool pool(MakePoolDesc());
	std::unique_ptr<CAssetRegistry> registry = Open(pool, tree.Mounts());
	const RegistryCloser_T closer(registry);
	EXPECT_EQ(PathOf(registry->Live(), GuidA), "/Project/Textures/a.png")
		<< "the smallest folded path, not the first row";
	EXPECT_EQ(GuidAt(registry->Live(), "/Project/Textures/B.png"), MakeGuid(GuidA)) << "both records are kept";
	EXPECT_TRUE(ProblemsOf(registry->Live(), Meta003).empty()) << "no lifecycle, no META problems";

	std::vector<SAssetChangeSet> changes;
	const SDelegateHandle handle =
		registry->OnAssetsChanged().Add([&] (const SAssetChangeSet& Changes) { changes.push_back(Changes); });
	const uint64 before = registry->GetRevision();
	tree.Remove("Textures/a.png");
	tree.Remove("Textures/a.png.meta");
	tree.Rename("Textures/B.png", "Moved/C.png");
	tree.Rename("Textures/B.png.meta", "Moved/C.png.meta");
	const std::vector<FString> root = { "/Project" };
	ASSERT_TRUE(registry->ScanPathsSynchronous(root, 30.0));
	EXPECT_EQ(PathOf(registry->Live(), GuidA), "/Project/Moved/C.png");
	registry->OnAssetsChanged().Remove(handle);

	std::vector<FString> moved;
	uint32 removed = 0u;
	for (const SAssetChangeSet& set : changes)
	{
		EXPECT_FALSE(set.bRefreshAll);
		for (const SAssetChange& change : set.Moved)
		{
			EXPECT_EQ(change.Id.Guid, MakeGuid(GuidA));
			moved.push_back(change.MountPath);
		}
		removed += static_cast<uint32>(set.Removed.size());
		for (const SAssetChange& change : set.Added)
		{
			ADD_FAILURE() << "added " << change.MountPath.CStr();
		}
	}
	EXPECT_EQ(moved, std::vector<FString> { "/Project/Moved/C.png" });
	EXPECT_EQ(removed, 1u) << "a.png went; B.png moved";

	// The move is one commit (ConvertBatch pairs it inside the pass), not a removal and an addition that one broadcast
	// window happens to hold: one record of GUID A (a.png or B.png, both hold it) goes in the revision C.png's comes in,
	// the other in the pass's removals before it.
	std::vector<SRecordChange> ring;
	EXPECT_TRUE(registry->ForEachChangeSince(before, [&] (const SRecordChange& Change) { ring.push_back(Change); }));
	const auto added = std::find_if(ring.begin(), ring.end(), [] (const SRecordChange& Change)
	{
		return Change.Kind == ERecordChange::Added && Change.MountPath == "/Project/Moved/C.png";
	});
	ASSERT_NE(added, ring.end());
	uint32 removedWith = 0u;
	uint32 removedBefore = 0u;
	for (const SRecordChange& change : ring)
	{
		if (change.Kind == ERecordChange::Removed && change.Id == SAssetId { MakeGuid(GuidA), 0u })
		{
			removedWith += change.Revision == added->Revision ? 1u : 0u;
			removedBefore += change.Revision < added->Revision ? 1u : 0u;
		}
	}
	EXPECT_EQ(removedWith, 1u);
	EXPECT_EQ(removedBefore, 1u);
	registry->ShutDown();
}

/**
 * A folder that is gone with files whose assets are elsewhere now: each asset goes from the old path in the commit that brings it to
 * the new one, so an id leads to its asset at every revision, and listeners hear of moves alone. What went with the folder and is
 * nowhere else is removed, and the folder too, once its last file is; the tables end as a new scan makes them.
 */
TEST(RegistryMeta, AMovedFolderIsNeverWithoutItsAssets)
{
	constexpr uint32 kFolders = 24u;
	const auto guidOf = [] (uint32 I) { return FString::Format("5d1e7a3b9c0f42d68e1a2b3c4d5e{}", 1000u + I); };
	CMetaTree tree("Перенесення");
	for (uint32 i = 0u; i < kFolders; ++i)
	{
		const FString file = FString::Format("Набори/Набір {}/Колір.png", i);
		tree.WritePng(file);
		tree.WriteMeta(file, MetaText(guidOf(i)));
	}
	tree.WritePng("Набори/Без мети.png");
	tree.WritePng("Набори/Зайвий.png");
	tree.WriteMeta("Набори/Зайвий.png", MetaText(GuidA));
	jobs::CWorkerPool pool(MakePoolDesc());
	std::unique_ptr<CAssetRegistry> registry = Open(pool, tree.Mounts());
	const RegistryCloser_T closer(registry);
	std::vector<FString> guids;
	for (uint32 i = 0u; i < kFolders; ++i)
	{
		guids.push_back(guidOf(i));
	}
	const std::vector<FString> root = { "/Project" };
	const auto scan = [&]
	{
		return ExpectOnlyMoves(*registry, guids, [&] { EXPECT_TRUE(registry->ScanPathsSynchronous(root, 60.0)); });
	};
	const auto expectAt = [&] (const char* Folder)
	{
		for (uint32 i = 0u; i < kFolders; ++i)
		{
			EXPECT_EQ(
				PathOf(registry->Live(), guidOf(i)), FString::Format("/Project/{}/Набір {}/Колір.png", Folder, i));
		}
	};
	tree.Rename("Набори", "Інші");
	EXPECT_EQ(scan(), kFolders + 1u) << "and the one that goes later";
	expectAt("Інші");
	EXPECT_EQ(registry->Live().GetTombstoneCount(), 0u);
	EXPECT_FALSE(registry->Live().FindFolder("/Project/Набори").has_value());
	ExpectAsNew(*registry, tree);

	// Into folders below another one, and one asset is deleted: it alone is removed, with a tombstone.
	tree.Remove("Інші/Зайвий.png");
	tree.Remove("Інші/Зайвий.png.meta");
	tree.Rename("Інші", "Архів/Глибше/Набори");
	EXPECT_EQ(scan(), kFolders);
	expectAt("Архів/Глибше/Набори");
	EXPECT_EQ(registry->Live().GetTombstoneCount(), 1u);
	ASSERT_TRUE(registry->Live().FindTombstone(MakeGuid(GuidA)).has_value());
	EXPECT_EQ(registry->Live().FindTombstone(MakeGuid(GuidA))->LastPath, "/Project/Інші/Зайвий.png");
	EXPECT_FALSE(registry->Live().FindFolder("/Project/Інші").has_value());

	// Another spelling of the folder, and one asset out of it: the two spellings are never there together.
	tree.Rename("Архів", "АРХІВ");
	tree.Rename("АРХІВ/Глибше/Набори/Набір 0/Колір.png", "Осторонь.png");
	tree.Rename("АРХІВ/Глибше/Набори/Набір 0/Колір.png.meta", "Осторонь.png.meta");
	ASSERT_TRUE(registry->ScanPathsSynchronous(root, 60.0));
	EXPECT_EQ(PathOf(registry->Live(), guidOf(0u)), "/Project/Осторонь.png");
	EXPECT_EQ(PathOf(registry->Live(), guidOf(1u)), "/Project/АРХІВ/Глибше/Набори/Набір 1/Колір.png");
	ExpectAsNew(*registry, tree);
	registry->ShutDown();
}

// "Каміння 2" and "Каміння-старе" sort between "Каміння" and "Каміння/Глибше": what is below a folder goes by its path.
TEST(RegistryMeta, AFolderMovesWithItsSubfoldersBesideOnesOfLongerNames)
{
	CMetaTree tree("Довші імена");
	const std::vector<FString> guids = { GuidA, GuidB, GuidC, GuidD };
	const std::vector<FString> files = {
		"Каміння/А.png", "Каміння/Глибше/Б.png", "Каміння 2/В.png", "Каміння-старе/Глибше/Г.png"
	};
	for (size_t i = 0u; i < files.size(); ++i)
	{
		tree.WritePng(files[i]);
		tree.WriteMeta(files[i], MetaText(guids[i]));
	}
	jobs::CWorkerPool pool(MakePoolDesc());
	std::unique_ptr<CAssetRegistry> registry = Open(pool, tree.Mounts());
	for (const char* folder : { "Каміння", "Каміння 2", "Каміння-старе" })
	{
		tree.Rename(folder, FString::Format("Світ/{}", folder));
	}
	const std::vector<FString> root = { "/Project" };
	EXPECT_EQ(ExpectOnlyMoves(*registry, guids, [&] { EXPECT_TRUE(registry->ScanPathsSynchronous(root, 60.0)); }), 4u);
	for (size_t i = 0u; i < files.size(); ++i)
	{
		EXPECT_EQ(PathOf(registry->Live(), guids[i]), "/Project/Світ/" + files[i]);
	}
	EXPECT_EQ(registry->Live().GetTombstoneCount(), 0u);
	ExpectAsNew(*registry, tree);
	registry->ShutDown();
}

/**
 * A folder renamed to the name of another one, which got a new name at the same time: the path had an asset, with another id. Also
 * where the file there has the size and the time of the one before, as two files of one checkout may have; the metas have both.
 */
TEST(RegistryMeta, AnAssetThatTakesThePathOfAnotherIsMoved)
{
	for (const bool bSameStat : { false, true })
	{
		SCOPED_TRACE(bSameStat);
		CMetaTree tree("Заміна");
		tree.WritePng("Каміння/Колір.png");
		tree.WriteMeta("Каміння/Колір.png", MetaText(GuidA));
		tree.WritePng("Каміння нове/Колір.png");
		tree.WriteMeta("Каміння нове/Колір.png", MetaText(GuidB));
		const std::filesystem::path content = tree.Tree.ProjectContent();
		std::error_code ec;
		const auto time = std::filesystem::last_write_time(content / FStringView("Каміння/Колір.png").ToPath(), ec);
		std::filesystem::last_write_time(
			content / FStringView("Каміння нове/Колір.png").ToPath(), time + std::chrono::seconds(bSameStat ? 0 : 5),
			ec);
		ASSERT_FALSE(ec) << ec.message();
		tree.SetOneTime("Каміння/Колір.png.meta", "Каміння нове/Колір.png.meta");
		jobs::CWorkerPool pool(MakePoolDesc());
		std::unique_ptr<CAssetRegistry> registry = Open(pool, tree.Mounts());
		const uint64 analyzed = registry->GetCounters().Analyzed;
		tree.Rename("Каміння", "Каміння старе");
		tree.Rename("Каміння нове", "Каміння");
		const std::vector<FString> guids = { GuidB };
		const std::vector<FString> root = { "/Project" };
		(void)ExpectOnlyMoves(*registry, guids, [&] { EXPECT_TRUE(registry->ScanPathsSynchronous(root, 60.0)); });
		EXPECT_EQ(registry->GetCounters().Analyzed, analyzed + 2u);
		EXPECT_EQ(PathOf(registry->Live(), GuidA), "/Project/Каміння старе/Колір.png");
		EXPECT_EQ(PathOf(registry->Live(), GuidB), "/Project/Каміння/Колір.png");
		EXPECT_EQ(registry->Live().GetTombstoneCount(), 0u);
		ExpectAsNew(*registry, tree);
		registry->ShutDown();
	}
}

/**
 * Two assets that swap their names while nobody looks, with files of one size and one time each: every id goes with its file, and
 * what is known of the content too. The scan after it is one of a running registry, or the first of the next run.
 */
TEST(RegistryMeta, TwoThatSwapTheirNamesKeepTheirIdsAndContent)
{
	for (const bool bNextRun : { false, true })
	{
		SCOPED_TRACE(bNextRun);
		CMetaTree tree("Обмін");
		tree.WritePng("Перша.png", 4u);
		tree.WriteMeta("Перша.png", MetaText(GuidA));
		tree.WritePng("Друга.png", 8u);
		tree.WritePng("Третя.png", 4u);
		tree.WriteMeta("Третя.png", MetaText(GuidC));
		tree.WriteMeta("Друга.png", MetaText(GuidB));
		tree.SetOneTime("Перша.png", "Друга.png");
		tree.SetOneTime("Перша.png.meta", "Друга.png.meta");
		jobs::CWorkerPool pool(MakePoolDesc());
		std::unique_ptr<CAssetRegistry> registry = Open(pool, tree.Mounts(), bNextRun);
		const auto tagsOf = [&] (FStringView Guid)
		{
			std::vector<FString> tags;
			if (const auto record = registry->Live().Find(SAssetId { MakeGuid(Guid), 0u }))
			{
				registry->Live().ForEachTag(*record, [&] (FStringView Key, const STagValue& Value)
				{
					tags.push_back(FString::Format("{} {} {}", Key, Value.Bits, Value.Text));
				});
			}
			return tags;
		};
		const std::vector<FString> four = tagsOf(GuidA);
		const std::vector<FString> eight = tagsOf(GuidB);
		ASSERT_NE(four, eight) << "the premise";
		if (bNextRun)
		{
			registry->ShutDown();
		}
		for (const char* suffix : { "", ".meta" })
		{
			tree.Rename(FString::Format("Перша.png{}", suffix), FString::Format("Тимчасова{}", suffix));
			tree.Rename(FString::Format("Друга.png{}", suffix), FString::Format("Перша.png{}", suffix));
			tree.Rename(FString::Format("Тимчасова{}", suffix), FString::Format("Друга.png{}", suffix));
		}
		const uint64 analyzed = bNextRun ? 0u : registry->GetCounters().Analyzed;
		if (bNextRun)
		{
			registry = Open(pool, tree.Mounts(), true);
		}
		else
		{
			ASSERT_TRUE(registry->ScanPathsSynchronous(std::vector<FString> { "/Project" }, 60.0));
		}
		EXPECT_EQ(registry->GetCounters().Analyzed, analyzed + 2u) << "the third one is known from before";
		EXPECT_EQ(PathOf(registry->Live(), GuidA), "/Project/Друга.png");
		EXPECT_EQ(PathOf(registry->Live(), GuidB), "/Project/Перша.png");
		EXPECT_EQ(tagsOf(GuidA), four);
		EXPECT_EQ(tagsOf(GuidB), eight);
		ExpectAsNew(*registry, tree);
		registry->ShutDown();
	}
}

/**
 * The same swap in two steps with a scan in between, first the files and then their metas: at the end every id has the tags of its
 * file. Also for assets without metas, whose ids stay with their names.
 */
TEST(RegistryMeta, AFileInTheOthersPlaceIsReadAgainWithTheSizeAndTimeOfTheOther)
{
	CMetaTree tree("Два кроки");
	tree.WritePng("Перша.png", 4u);
	tree.WriteMeta("Перша.png", MetaText(GuidA));
	tree.WritePng("Друга.png", 8u);
	tree.WriteMeta("Друга.png", MetaText(GuidB));
	tree.WritePng("Третя.png", 4u);
	tree.WritePng("Четверта.png", 8u);
	for (const char* other : { "Друга.png", "Третя.png", "Четверта.png" })
	{
		tree.SetOneTime("Перша.png", other);
	}
	tree.SetOneTime("Перша.png.meta", "Друга.png.meta");
	jobs::CWorkerPool pool(MakePoolDesc());
	std::unique_ptr<CAssetRegistry> registry = Open(pool, tree.Mounts());
	const std::vector<FString> root = { "/Project" };
	const auto swap = [&tree] (FStringView First, FStringView Second)
	{
		tree.Rename(First, "Тимчасова");
		tree.Rename(Second, First);
		tree.Rename("Тимчасова", Second);
	};
	swap("Перша.png", "Друга.png");
	swap("Третя.png", "Четверта.png");
	ASSERT_TRUE(registry->ScanPathsSynchronous(root, 60.0));
	ExpectAsNew(*registry, tree);
	swap("Перша.png.meta", "Друга.png.meta");
	ASSERT_TRUE(registry->ScanPathsSynchronous(root, 60.0));
	EXPECT_EQ(PathOf(registry->Live(), GuidA), "/Project/Друга.png");
	ExpectAsNew(*registry, tree);
	const uint64 analyzed = registry->GetCounters().Analyzed;
	ASSERT_TRUE(registry->ScanPathsSynchronous(root, 60.0));
	EXPECT_EQ(registry->GetCounters().Analyzed, analyzed) << "once is enough";
	registry->ShutDown();
}

// The folder goes when its last asset has: what the scan says of the link that is there now stays.
TEST(RegistryMeta, ALinkLeftWhereAMovedFolderWasIsReported)
{
	CMetaTree tree("Посилання");
	tree.WritePng("Каміння/Колір.png");
	tree.WriteMeta("Каміння/Колір.png", MetaText(GuidA));
	jobs::CWorkerPool pool(MakePoolDesc());
	std::unique_ptr<CAssetRegistry> registry = Open(pool, tree.Mounts());
	const RegistryCloser_T closer(registry);
	tree.Rename("Каміння", "Скелі");
	const std::filesystem::path link = tree.Tree.ProjectContent() / FStringView("Каміння").ToPath();
	ASSERT_TRUE(frt::test::discovery::MakeJunction(link, tree.Tree.ProjectContent() / FStringView("Скелі").ToPath()));
	const std::vector<FString> guids = { GuidA };
	const std::vector<FString> root = { "/Project" };
	EXPECT_EQ(ExpectOnlyMoves(*registry, guids, [&] { EXPECT_TRUE(registry->ScanPathsSynchronous(root, 60.0)); }), 1u);
	EXPECT_EQ(PathOf(registry->Live(), GuidA), "/Project/Скелі/Колір.png");
	bool bTold = false;
	registry->Live().ForEachProblem([&] (FStringView Subject, EProblemSource, const SDiagnostic&)
	{
		bTold = bTold || Subject == FStringView("/Project/Каміння");
	});
	EXPECT_TRUE(bTold);
	ExpectAsNew(*registry, tree);
	registry->ShutDown();
	frt::test::discovery::RemoveJunction(link);
}

// The meta of another file is written while the scan reads it, so the scan converts its folders a second time.
TEST(RegistryMeta, ALinkLeftWhereAMovedFolderWasIsReportedByAScanThatReadsAMetaAgain)
{
	CMetaTree tree("Двічі");
	tree.WritePng("Каміння/Колір.png");
	tree.WriteMeta("Каміння/Колір.png", MetaText(GuidA));
	jobs::CWorkerPool pool(MakePoolDesc());
	SAssetRegistryDesc desc;
	desc.Mounts = tree.Mounts();
	desc.Pool = &pool;
	desc.RetryDelayMs = 300u;
	CAssetRegistry registry(std::move(desc));
	const RegistryCloser_T closer(registry);
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));

	tree.Rename("Каміння", "Скелі");
	const std::filesystem::path link = tree.Tree.ProjectContent() / FStringView("Каміння").ToPath();
	ASSERT_TRUE(frt::test::discovery::MakeJunction(link, tree.Tree.ProjectContent() / FStringView("Скелі").ToPath()));
	tree.WritePng("Новий.png");
	tree.WriteMeta("Новий.png", MetaText(GuidB));
	const HANDLE held = CreateFileW(
		(tree.Tree.ProjectContent() / FStringView("Новий.png.meta").ToPath()).c_str(), GENERIC_READ, 0u, nullptr,
		OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	ASSERT_NE(held, INVALID_HANDLE_VALUE);
	const uint64 read = registry.GetCounters().MetasRead;
	(void)registry.ScanPathsSynchronous(std::vector<FString> { "/Project" }, 0.0);
	const uint64 deadline = platform::MakeDeadline(30.0);
	const auto frame = [&]
	{
		(void)pool.PumpCompletions();
		registry.Pump();
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	};
	while (registry.GetCounters().MetasRead < read + 2u && platform::ReadTimestamp() < deadline)
	{
		frame();
	}
	EXPECT_EQ(registry.GetCounters().MetasRead, read + 2u) << "the moved file's, and the held one";
	CloseHandle(held);
	while (!registry.IsIdle() && platform::ReadTimestamp() < deadline)
	{
		frame();
	}
	EXPECT_EQ(registry.GetCounters().MetasRead, read + 3u);
	EXPECT_EQ(PathOf(registry.Live(), GuidA), "/Project/Скелі/Колір.png");
	EXPECT_EQ(PathOf(registry.Live(), GuidB), "/Project/Новий.png");
	bool bTold = false;
	registry.Live().ForEachProblem([&] (FStringView Subject, EProblemSource, const SDiagnostic&)
	{
		bTold = bTold || Subject == FStringView("/Project/Каміння");
	});
	EXPECT_TRUE(bTold);
	ExpectAsNew(registry, tree);
	registry.ShutDown();
	frt::test::discovery::RemoveJunction(link);
}

#if FRT_WITH_DEV_TOOLS
/**
 * A scan reads a folder again, as a meta in it could not be read, once it has the result of each file that it analyzes. Until
 * then its time says nothing, however long ago it was: whoever sleeps until the next one would not sleep at all.
 */
TEST(RegistryMeta, AFolderThatIsReadAgainAfterAnAnalysisKeepsNobodyAwakeUntilThen)
{
	CMetaTree tree("Сон");
	const frt::test::tool_records::CScopedToolRecords toolRecords;
	ASSERT_TRUE(toolRecords.IsRegistered());
	frt::test::tool_records::SToolRecordsState& state = frt::test::tool_records::ToolRecordsState();
	jobs::CWorkerPool pool(MakePoolDesc());
	SAssetRegistryDesc desc;
	desc.Mounts = tree.Mounts();
	desc.Pool = &pool;
	desc.RetryDelayMs = 10u;
	CAssetRegistry registry(std::move(desc));
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));

	tree.WriteProjectContent("Довгий.rtool", "label a\n");
	tree.WriteMeta("Довгий.rtool", MetaText(GuidA));
	tree.WritePng("Новий.png");
	tree.WriteMeta("Новий.png", MetaText(GuidB));
	const HANDLE held = CreateFileW(
		(tree.Tree.ProjectContent() / FStringView("Новий.png.meta").ToPath()).c_str(), GENERIC_READ, 0u, nullptr,
		OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	ASSERT_NE(held, INVALID_HANDLE_VALUE);
	state.bHoldAnalyze.store(true);
	(void)registry.ScanPathsSynchronous(std::vector<FString> { "/Project" }, 0.0);
	const uint64 deadline = platform::MakeDeadline(30.0);
	const auto frame = [&]
	{
		(void)pool.PumpCompletions();
		registry.Pump();
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	};
	while (state.AnalyzesHeld.load() == 0u && platform::ReadTimestamp() < deadline)
	{
		frame();
	}
	for (uint32 i = 0u; i < 100u; ++i)
	{
		frame();
	}
	EXPECT_NE(state.AnalyzesHeld.load(), 0u);
	EXPECT_LT(registry.GetSecondsToNextPump(), 0.0);
	CloseHandle(held);
	state.bHoldAnalyze.store(false);
	EXPECT_TRUE(registry.ScanPathsSynchronous(std::vector<FString> { "/Project" }, 30.0));
	EXPECT_EQ(PathOf(registry.Live(), GuidA), "/Project/Довгий.rtool");
	EXPECT_EQ(PathOf(registry.Live(), GuidB), "/Project/Новий.png");
	registry.ShutDown();
}
#endif

/**
 * Files that went from many folders to others, with a change in the first of the old ones: whatever order the watcher tells it in,
 * the new places are scanned first, so that each file is found there before it is gone from the old one.
 */
TEST(RegistryMeta, FoldersThatFilesCameToAreScannedBeforeThoseTheyLeft)
{
	constexpr uint32 kFolders = 20u;
	CMetaTree tree("Порядок");
	std::vector<FString> guids;
	const auto fileOf = [] (const char* Root, uint32 I) { return FString::Format("{}/Набір {}/Колір.png", Root, I); };
	for (uint32 i = 0u; i < kFolders; ++i)
	{
		guids.push_back(FString::Format("5d1e7a3b9c0f42d68e1a2b3c4d5e{}", 1000u + i));
		tree.WritePng(fileOf("А", i));
		tree.WriteMeta(fileOf("А", i), MetaText(guids[i]));
	}
	WatchedRegistry_T watched(tree);
	const uint64 before = watched.Registry->GetRevision();
	tree.WritePng("А/Набір 0/Новий.png");
	for (uint32 i = 0u; i < kFolders; ++i)
	{
		tree.Rename(fileOf("А", i), fileOf("Б", i));
		tree.Rename(fileOf("А", i) + ".meta", fileOf("Б", i) + ".meta");
	}
	ASSERT_TRUE(watched.Registry->Flush(30.0));
	for (uint32 i = 0u; i < kFolders; ++i)
	{
		EXPECT_EQ(PathOf(watched.Registry->Live(), guids[i]), "/Project/" + fileOf("Б", i));
	}
	ExpectNoGap(*watched.Registry, before, guids);
	ExpectAsNew(*watched.Registry, tree);
}

// As git does where a folder's only file goes elsewhere and another one comes: the folder is removed and made again, and the
// watcher tells of the folder alone, not of the file that is gone.
TEST(RegistryMeta, AFolderMadeAgainIsScannedAfterTheOneThatItsFileWentTo)
{
	CMetaTree tree("Знову");
	tree.WritePng("Каміння/Колір.png");
	tree.WriteMeta("Каміння/Колір.png", MetaText(GuidA));
	WatchedRegistry_T watched(tree);
	const uint64 before = watched.Registry->GetRevision();
	for (const char* gone : { "Каміння/Колір.png", "Каміння/Колір.png.meta", "Каміння" })
	{
		tree.Remove(gone);
	}
	tree.WritePng("Каміння/Новий.png");
	tree.WritePng("Скелі/Колір.png");
	tree.WriteMeta("Скелі/Колір.png", MetaText(GuidA));
	ASSERT_TRUE(watched.Registry->Flush(30.0));
	EXPECT_EQ(PathOf(watched.Registry->Live(), GuidA), "/Project/Скелі/Колір.png");
	const std::vector<FString> guids = { GuidA };
	ExpectNoGap(*watched.Registry, before, guids);
	ExpectAsNew(*watched.Registry, tree);
}

// Two files that change places between folders: no order of two scans is right for both, so one scan finds both.
TEST(RegistryMeta, FilesThatCrossBetweenTwoFoldersAreFoundByOneScan)
{
	CMetaTree tree("Навхрест");
	tree.WritePng("Каміння/Перше/А.png");
	tree.WriteMeta("Каміння/Перше/А.png", MetaText(GuidA));
	tree.WritePng("Скелі/Друге/Б.png");
	tree.WriteMeta("Скелі/Друге/Б.png", MetaText(GuidB));
	WatchedRegistry_T watched(tree);
	const uint64 before = watched.Registry->GetRevision();
	for (const char* suffix : { "", ".meta" })
	{
		tree.Rename(FString::Format("Каміння/Перше/А.png{}", suffix), FString::Format("Скелі/Друге/А.png{}", suffix));
		tree.Rename(FString::Format("Скелі/Друге/Б.png{}", suffix), FString::Format("Каміння/Перше/Б.png{}", suffix));
	}
	ASSERT_TRUE(watched.Registry->Flush(30.0));
	EXPECT_EQ(PathOf(watched.Registry->Live(), GuidA), "/Project/Скелі/Друге/А.png");
	EXPECT_EQ(PathOf(watched.Registry->Live(), GuidB), "/Project/Каміння/Перше/Б.png");
	RevisionsByGuid_T removed;
	RevisionsByGuid_T added;
	ListRevisions(*watched.Registry, before, removed, added);
	for (const FStringLiteral& guid : { GuidA, GuidB })
	{
		EXPECT_EQ(removed[MakeGuid(guid)].size(), 1u);
		EXPECT_EQ(removed[MakeGuid(guid)], added[MakeGuid(guid)]);
	}
	ExpectAsNew(*watched.Registry, tree);
}

// A folder that a file only left waits behind those that files came to, but not as long as files come.
TEST(RegistryMeta, AFolderThatLostAFileIsScannedWhileFilesKeepComingElsewhere)
{
	constexpr uint32 kFolders = 8u;
	CMetaTree tree("Черга");
	tree.WritePng("Старе/Колір.png");
	for (uint32 i = 0u; i < kFolders; ++i)
	{
		tree.WritePng(FString::Format("Нове/Набір {}/Колір.png", i));
	}
	WatchedRegistry_T watched(tree);
	tree.Remove("Старе/Колір.png");
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
	bool bFound = false;
	for (uint32 i = 0u; !bFound && std::chrono::steady_clock::now() < deadline; ++i)
	{
		// Two more at least wait whenever a scan ends.
		std::vector<FString> folders;
		for (const uint32 next : { i, i + 1u, i + 2u })
		{
			folders.push_back(FString::Format("/Project/Нове/Набір {}", next % kFolders));
		}
		watched.Watcher.Pump();
		(void)watched.Registry->ScanPathsSynchronous(folders, 0.0);
		EXPECT_FALSE(watched.Registry->IsIdle()) << "the premise: something waits all the time";
		bFound = !watched.Registry->Live().FindByPath("/Project/Старе/Колір.png").has_value();
	}
	EXPECT_TRUE(bFound);
	EXPECT_TRUE(watched.Registry->Flush(30.0));
}

/**
 * OnAssetsChanged's lists from one broadcast window of the change ring, in ring order: an id that left a path it held
 * and holds one it did not is one Moved, whichever came first; a record added and removed within the window, a path
 * that went and came back (a rename there and back, a metaless file deleted and created again) stay Added and Removed.
 */
TEST(RegistryMeta, AMoveIsAnIdThatLeftAPathAndHoldsAnotherAtTheEndOfTheWindow)
{
	const SAssetId id { MakeGuid(GuidA), 0u };
	const SAssetId other { MakeGuid(GuidB), 0u };
	const auto change = [] (uint64 Revision, ERecordChange Kind, const SAssetId& Id, FStringView Path)
	{
		return SRecordChange { Revision, Kind, Id, FString(Path) };
	};
	const auto paths = [] (const std::vector<SAssetChange>& List)
	{
		std::vector<FString> out;
		for (const SAssetChange& entry : List)
		{
			out.push_back(entry.MountPath);
		}
		return out;
	};
	using FPaths = std::vector<FString>;
	constexpr ERecordChange Added = ERecordChange::Added;
	constexpr ERecordChange Removed = ERecordChange::Removed;
	constexpr ERecordChange Modified = ERecordChange::Modified;

	{
		// A rename with its meta, in one commit and then edited: one Moved and the edit.
		SAssetChangeSet set;
		const std::vector<SRecordChange> window = {
			change(1u, Removed, id, "/Project/B.png"), change(1u, Added, id, "/Project/C.png"),
			change(2u, Modified, id, "/Project/C.png"), change(2u, Added, other, "/Project/D.png")
		};
		AddRecordChanges(window, set);
		EXPECT_EQ(paths(set.Moved), FPaths { "/Project/C.png" });
		EXPECT_EQ(paths(set.Modified), FPaths { "/Project/C.png" });
		EXPECT_EQ(paths(set.Added), FPaths { "/Project/D.png" });
		EXPECT_TRUE(set.Removed.empty());
	}
	{
		// A copy with its meta (both records hold the id) deleted again: no move to a path that is gone.
		SAssetChangeSet set;
		const std::vector<SRecordChange> window = {
			change(1u, Added, id, "/Project/Copy.png"), change(2u, Removed, id, "/Project/Copy.png")
		};
		AddRecordChanges(window, set);
		EXPECT_TRUE(set.Moved.empty());
		EXPECT_EQ(paths(set.Added), FPaths { "/Project/Copy.png" });
		EXPECT_EQ(paths(set.Removed), FPaths { "/Project/Copy.png" });
	}
	{
		// A -> B -> A: the id is where it was.
		SAssetChangeSet set;
		const std::vector<SRecordChange> window = {
			change(1u, Removed, id, "/Project/A.png"), change(1u, Added, id, "/Project/B.png"),
			change(2u, Removed, id, "/Project/B.png"), change(2u, Added, id, "/Project/A.png")
		};
		AddRecordChanges(window, set);
		EXPECT_TRUE(set.Moved.empty());
		EXPECT_EQ(paths(set.Added), (FPaths { "/Project/B.png", "/Project/A.png" }));
		EXPECT_EQ(paths(set.Removed), (FPaths { "/Project/A.png", "/Project/B.png" }));
	}
	{
		// A file deleted and created again at its path (a metaless one keeps its path-derived id): no move.
		SAssetChangeSet set;
		const std::vector<SRecordChange> window = {
			change(1u, Removed, id, "/Project/A.png"), change(2u, Added, id, "/Project/A.png")
		};
		AddRecordChanges(window, set);
		EXPECT_TRUE(set.Moved.empty());
		EXPECT_EQ(paths(set.Removed), FPaths { "/Project/A.png" });
		EXPECT_EQ(paths(set.Added), FPaths { "/Project/A.png" });
	}
	{
		// A copy with its meta, then the original deleted: the asset ends at the copy's path, one Moved.
		SAssetChangeSet set;
		const std::vector<SRecordChange> window = {
			change(1u, Added, id, "/Project/Copy.png"), change(2u, Removed, id, "/Project/A.png")
		};
		AddRecordChanges(window, set);
		EXPECT_EQ(paths(set.Moved), FPaths { "/Project/Copy.png" });
		EXPECT_TRUE(set.Added.empty());
		EXPECT_TRUE(set.Removed.empty());
	}
	{
		// Two metas swapped (each record re-GUIDed in place): each id moved to the other path.
		SAssetChangeSet set;
		const std::vector<SRecordChange> window = {
			change(1u, Removed, id, "/Project/A.png"), change(1u, Added, other, "/Project/A.png"),
			change(1u, Removed, other, "/Project/B.png"), change(1u, Added, id, "/Project/B.png")
		};
		AddRecordChanges(window, set);
		ASSERT_EQ(set.Moved.size(), 2u);
		EXPECT_EQ(set.Moved[0].Id, other);
		EXPECT_EQ(set.Moved[0].MountPath, "/Project/A.png");
		EXPECT_EQ(set.Moved[1].Id, id);
		EXPECT_EQ(set.Moved[1].MountPath, "/Project/B.png");
		EXPECT_TRUE(set.Added.empty());
		EXPECT_TRUE(set.Removed.empty());
	}
}

TEST(RegistryMeta, SubAssetsRenamesKeepAnIdAndRemapsAddAnEdgeToTheExternalAsset)
{
	CMetaTree tree("Підресурси");
	tree.WritePng("Materials/Шкіра.png");
	tree.WriteMeta("Materials/Шкіра.png", MetaText(GuidA));
	// Body draws Skin, so Assimp imports it and the model uses the Remap's target in its place (a Remap of a material the
	// model does not import pins nothing: its edge is Declared alone, M9a's G1 amendment as refixed).
	tree.WriteProjectContent(
		"Models/Box.gltf",
		R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],"nodes":[{"mesh":0}],)"
		R"("meshes":[{"name":"Body","primitives":[{"attributes":{},"material":0}]}],"materials":[{"name":"Skin"}]})");
	const FString subAssets =
		"SubAssets:\n"
		"  Renamed:\n"
		"    \"mesh:Body\": \"mesh:Torso\"\n"
		"  Remap:\n"
		"    \"material:Skin\": { $asset: " + FString(GuidA) + ", path: /Project/Materials/Шкіра.png }\n"
		"  Overrides:\n"
		"    \"image:#9\":\n"
		"      ColorSpace: Srgb\n";
	tree.WriteMeta("Models/Box.gltf", MetaText(GuidB, subAssets));
	jobs::CWorkerPool pool(MakePoolDesc());
	std::unique_ptr<CAssetRegistry> registry = Open(pool, tree.Mounts());
	const CRegistryView& view = registry->Live();

	const SGuid box = MakeGuid(GuidB);
	const std::optional<SAssetData> torso = FindById(view, SAssetId { box, MakeSubId("mesh:Torso") });
	ASSERT_TRUE(torso.has_value()) << DumpOf(view).CStr();
	EXPECT_EQ(torso->Name, "mesh:Body") << "the new label keeps the old id";
	// The new label's own id resolves to it through the alias index (E4b), flagged as a redirect.
	bool bRedirected = false;
	const std::optional<SRecordId> byNewLabel = view.Find(SAssetId { box, MakeSubId("mesh:Body") }, &bRedirected);
	ASSERT_TRUE(byNewLabel.has_value());
	EXPECT_EQ(byNewLabel->Value, torso->Record.Value);
	EXPECT_TRUE(bRedirected);
	(void)view.Find(SAssetId { box, MakeSubId("mesh:Torso") }, &bRedirected);
	EXPECT_FALSE(bRedirected) << "the id it keeps is its own";

	const std::optional<SRecordId> record = view.Find(SAssetId { box, 0u });
	ASSERT_TRUE(record.has_value());
	const std::optional<SRecordId> skin = view.Find(SAssetId { MakeGuid(GuidA), 0u });
	ASSERT_TRUE(skin.has_value());
	bool bRemap = false;
	view.ForEachDependency(*record, EDepFlags {}, EDepFlags {}, [&] (const SDependencyView& Edge)
	{
		if (Edge.FieldPath == "SubAssets.Remap.material:Skin")
		{
			bRemap = true;
			EXPECT_EQ(Edge.TargetId, (SAssetId { MakeGuid(GuidA), 0u }));
			EXPECT_EQ(Edge.FromSub, MakeSubId("material:Skin"));
			EXPECT_TRUE(HasAllFlags(Edge.Flags, EDepFlags::Hard | EDepFlags::Declared));
			EXPECT_FALSE(HasAnyFlags(Edge.Flags, EDepFlags::Schemaless | EDepFlags::Unresolved));
			EXPECT_EQ(Edge.To, *skin);
		}
	});
	EXPECT_TRUE(bRemap) << DumpOf(view).CStr();

	bool bStaleOverride = false;
	view.ForEachProblem([&] (FStringView, EProblemSource Source, const SDiagnostic& Diagnostic)
	{
		if (Diagnostic.Message.View().Contains(FStringView("image:#9")))
		{
			bStaleOverride = true;
			EXPECT_EQ(Source, EProblemSource::Analyze);
			EXPECT_EQ(Diagnostic.Severity, ESeverity::Warning);
			EXPECT_EQ(Diagnostic.File, "Content/Models/Box.gltf.meta");
			EXPECT_EQ(Diagnostic.Line, 9u);
		}
	});
	EXPECT_TRUE(bStaleOverride);

	// SubAssets is in the AnalyzeStamp: an edit of it analyzes the model again, and the rename is undone.
	const uint64 analyzed = registry->GetCounters().Analyzed;
	tree.WriteMeta("Models/Box.gltf", MetaText(GuidB));
	ASSERT_TRUE(registry->ScanPathsSynchronous(std::vector<FString> { "/Project/Models" }, 30.0));
	EXPECT_EQ(registry->GetCounters().Analyzed, analyzed + 1u);
	EXPECT_TRUE(FindById(registry->Live(), SAssetId { box, MakeSubId("mesh:Body") }).has_value());
	registry->ShutDown();
}

/**
 * The store with ids from metas: a record whose GUID changes leaves no trace of the old one in either id index (main and
 * sub-entries); two records with one GUID answer every lookup by id - Find, a sub-entry's id, an edge by id - with the
 * one whose file sorts first under the portable fold, never an assert and never an ambiguous edge, and the other once
 * it goes; authored labels are kept beside rule labels; a meta row has no record and is no companion.
 */
TEST(RegistryMeta, TheStoreAnswersForTheSmallestPathOfAGuidAndForgetsAReplacedOne)
{
	using namespace frt::assets::registry_test;
	const SGuid guid = MakeGuid(GuidA);
	const auto texture = [&] (SRegistryDelta& Delta, FStringView Path, const SGuid& Guid)
	{
		Delta.FileUpserts.push_back(MakeFile(Path));
		SRecordUpsert record = MakeRecord(Path);
		record.Guid = Guid;
		record.SubEntries.push_back(SSubEntryDecl {
			"image:Шар", MakeSubId("image:Шар"), reflect::core_types::Get().Texture, ERecordFlags::None, {}
		});
		record.AuthoredLabels = { "Rock" };
		record.RuleLabels = { "Environment" };
		Delta.RecordUpserts.push_back(std::move(record));
	};

	CRegistryStore store;
	SRegistryDelta first = MakeMountsDelta();
	texture(first, "/Project/T/Камінь.png", MakeGuid(GuidC));
	store.Commit(std::move(first));
	SRegistryDelta second;
	texture(second, "/Project/T/Камінь.png", guid);
	store.Commit(std::move(second));
	EXPECT_FALSE(store.Live().Find(SAssetId { MakeGuid(GuidC), 0u }).has_value());
	EXPECT_FALSE(store.Live().Find(SAssetId { MakeGuid(GuidC), MakeSubId("image:Шар") }).has_value());
	EXPECT_EQ(PathOf(store.Live(), GuidA), "/Project/T/Камінь.png");

	SRegistryDelta copy;
	texture(copy, "/Project/T/Zebra.png", guid);
	texture(copy, "/Project/T/b.png", guid);
	copy.FileUpserts.push_back(MakeFile("/Project/T/Камінь.png.meta", 60u, EFileClass::Meta));
	copy.FileUpserts.push_back(MakeFile("/Project/M/m.frtmat.yml"));
	SRecordUpsert material =
		MakeRecord("/Project/M/m.frtmat.yml", reflect::core_types::Get().Material, "Material.Legacy");
	SEdgeDecl edge;
	edge.Target = SAssetId { guid, 0u };
	edge.Flags = EDepFlags::Schemaless;
	material.Edges.push_back(edge);
	material.Companions.push_back("/Project/T/Камінь.png.meta");
	copy.RecordUpserts.push_back(std::move(material));
	store.Commit(std::move(copy));
	const CRegistryView& view = store.Live();
	EXPECT_EQ(PathOf(view, GuidA), "/Project/T/b.png") << "b before Zebra before Камінь under the fold";
	const std::optional<SAssetData> sub = FindById(view, SAssetId { guid, MakeSubId("image:Шар") });
	ASSERT_TRUE(sub.has_value());
	EXPECT_EQ(sub->MountPath, "/Project/T/b.png#image:Шар");
	const std::vector<SDependencyView> edges = GetDependencies(view, FindRecord(view, "/Project/M/m.frtmat.yml"));
	ASSERT_EQ(edges.size(), 1u);
	EXPECT_FALSE(edges[0].bAmbiguous);
	EXPECT_EQ(edges[0].To, FindRecord(view, "/Project/T/b.png"));
	EXPECT_TRUE(GetDiagnostics(view, FindRecord(view, "/Project/M/m.frtmat.yml"), Path001).empty());
	std::vector<std::pair<FString, bool>> labels;
	view.ForEachLabel(
		FindRecord(view, "/Project/T/b.png"),
		[&] (FStringView Label, bool bRule) { labels.emplace_back(FString(Label), bRule); });
	EXPECT_EQ(labels, (std::vector<std::pair<FString, bool>> { { "Rock", false }, { "Environment", true } }));
	const std::optional<SStoredFile> meta = FindStoredFile(view, "/Project/T/Камінь.png.meta");
	ASSERT_TRUE(meta.has_value());
	EXPECT_EQ(meta->Class, EFileClass::Meta) << "a meta is never a companion";
	EXPECT_EQ(view.GetFileCount(), 4u);
	EXPECT_EQ(view.GetMetaFileCount(), 1u);

	SRegistryDelta gone;
	gone.FileRemoves = { "/Project/T/b.png", "/Project/T/Камінь.png.meta" };
	store.Commit(std::move(gone));
	EXPECT_EQ(PathOf(store.Live(), GuidA), "/Project/T/Zebra.png");
	EXPECT_EQ(
		GetDependencies(store.Live(), FindRecord(store.Live(), "/Project/M/m.frtmat.yml"))[0].To,
		FindRecord(store.Live(), "/Project/T/Zebra.png"));
	EXPECT_EQ(store.Live().GetMetaFileCount(), 0u);
}


// ---------------- E4b: what a meta gives beside its GUID, and what a removal leaves ----------------


namespace
{
FString RedirectingMeta ()
{
	return MetaText(
		GuidA,
		FString::Format(
			"Labels:\n  - Rock\nAliases:\n  - {}\nFormerPaths:\n  - /Project/Textures/Старий.png\n", GuidB));
}
}


TEST(RegistryMeta, AMetasAliasesAndFormerPathsResolveAndItsBytesAreKeptInMetas)
{
	CMetaTree tree("Перенаправлення");
	tree.WritePng("Textures/Камінь.png");
	tree.WriteMeta("Textures/Камінь.png", RedirectingMeta());
	tree.WritePng("Textures/Трава.png");
	jobs::CWorkerPool pool(MakePoolDesc());
	std::unique_ptr<CAssetRegistry> registry = Open(pool, tree.Mounts());
	const CRegistryView& view = registry->Live();

	const SRecordId rock = view.FindByPath("/Project/Textures/Камінь.png").value_or(SRecordId {});
	ASSERT_TRUE(rock.IsValid());
	bool bRedirected = false;
	EXPECT_EQ(view.Find(SAssetId { MakeGuid(GuidB), 0u }, &bRedirected), std::optional<SRecordId>(rock));
	EXPECT_TRUE(bRedirected);
	SDiagnostic notice;
	EXPECT_EQ(view.FindByPath("/Project/Textures/старий.png", nullptr, &notice), std::optional<SRecordId>(rock));
	EXPECT_EQ(notice.Code, Ref006);

	const std::optional<SMetaCopyView> copy = view.FindMetaCopy(MakeGuid(GuidA));
	ASSERT_TRUE(copy.has_value());
	std::vector<uint8> bytes;
	ASSERT_TRUE(view.ReadMetaCopyBytes(*copy, bytes));
	EXPECT_EQ(
		FStringView(reinterpret_cast<const char*>(bytes.data()), static_cast<uint32>(bytes.size())),
		RedirectingMeta().View());
	EXPECT_EQ(copy->Hash, HashMetaBytes(RedirectingMeta()));
	EXPECT_EQ(copy->SourcePath, "/Project/Textures/Камінь.png");
	EXPECT_EQ(view.GetMetaCopyCount(), 1u) << "a file without a meta has no copy";

	const FString dump = DumpOf(view);
	EXPECT_TRUE(dump.View().Contains(
		FString::Format("    alias {{{}}}\n    formerpath /Project/Textures/Старий.png\n", GuidB).View()))
		<< dump.CStr();
	std::vector<SRecordId> pending;
	EXPECT_EQ(view.RunText("is:pending-meta", pending).value_or(0u), 1u);
	EXPECT_EQ(pending, std::vector<SRecordId> { view.FindByPath("/Project/Textures/Трава.png").value_or(SRecordId {}) })
		<< "only Трава.png has no meta";
	registry->ShutDown();
}

TEST(RegistryMeta, ARemovedFileLeavesATombstoneAndARestoredOneTakesItsIdentityBack)
{
	CMetaTree tree("Надгробок");
	tree.WritePng("Textures/Камінь.png");
	tree.WriteMeta("Textures/Камінь.png", MetaText(GuidA));
	tree.WritePng("Textures/Трава.png");
	jobs::CWorkerPool pool(MakePoolDesc());
	std::unique_ptr<CAssetRegistry> registry = Open(pool, tree.Mounts());
	const std::vector<FString> folder = { "/Project/Textures" };
	ASSERT_TRUE(registry->Live().FindMetaCopy(MakeGuid(GuidA)).has_value());
	SFileData stat;
	ASSERT_TRUE(registry->Live().GetFile(*registry->Live().FindFileExact("/Project/Textures/Камінь.png"), stat));

	// The source goes, its meta stays (an orphan): a tombstone of what was there, the copy dropped with the record.
	tree.Remove("Textures/Камінь.png");
	tree.Remove("Textures/Трава.png");
	ASSERT_TRUE(registry->ScanPathsSynchronous(folder, 30.0));
	const CRegistryView& gone = registry->Live();
	EXPECT_TRUE(PathOf(gone, GuidA).IsEmpty());
	EXPECT_EQ(gone.GetTombstoneCount(), 1u) << "a provisional id leaves none";
	const std::optional<STombstoneView> tombstone = gone.FindTombstone(MakeGuid(GuidA));
	ASSERT_TRUE(tombstone.has_value());
	EXPECT_EQ(tombstone->LastPath, "/Project/Textures/Камінь.png");
	EXPECT_EQ(tombstone->Identity, stat.Identity);
	EXPECT_GT(tombstone->RemovedFileTime, stat.MTime) << "now, as a file time";
	EXPECT_FALSE(gone.FindMetaCopy(MakeGuid(GuidA)).has_value());
	EXPECT_EQ(FindStoredFile(gone, "/Project/Textures/Камінь.png.meta")->MetaState, EMetaState::Orphan);

	// It comes back beside its meta: the same identity, no tombstone, the copy again.
	tree.WritePng("Textures/Камінь.png");
	ASSERT_TRUE(registry->ScanPathsSynchronous(folder, 30.0));
	EXPECT_EQ(PathOf(registry->Live(), GuidA), "/Project/Textures/Камінь.png");
	EXPECT_EQ(registry->Live().GetTombstoneCount(), 0u);
	EXPECT_TRUE(registry->Live().FindMetaCopy(MakeGuid(GuidA)).has_value());

	// A GUID edited by hand: the old one is tombstoned (§4.6), the new one registered with its copy.
	tree.WriteMeta("Textures/Камінь.png", MetaText(GuidC));
	ASSERT_TRUE(registry->ScanPathsSynchronous(folder, 30.0));
	EXPECT_EQ(PathOf(registry->Live(), GuidC), "/Project/Textures/Камінь.png");
	ASSERT_TRUE(registry->Live().FindTombstone(MakeGuid(GuidA)).has_value());
	EXPECT_EQ(registry->Live().FindTombstone(MakeGuid(GuidA))->LastPath, "/Project/Textures/Камінь.png");
	EXPECT_FALSE(registry->Live().FindMetaCopy(MakeGuid(GuidA)).has_value());
	EXPECT_TRUE(registry->Live().FindMetaCopy(MakeGuid(GuidC)).has_value());
	registry->ShutDown();
}

TEST(RegistryMeta, ARemovedCopyOfAGuidAnotherFileHoldsLeavesNoTombstoneAndKeepsTheCopy)
{
	CMetaTree tree("Двійник");
	tree.WritePng("Textures/Камінь.png");
	tree.WriteMeta("Textures/Камінь.png", MetaText(GuidA));
	tree.WritePng("Textures/Копія.png");
	tree.WriteMeta("Textures/Копія.png", MetaText(GuidA));
	jobs::CWorkerPool pool(MakePoolDesc());
	std::unique_ptr<CAssetRegistry> registry = Open(pool, tree.Mounts());
	tree.Remove("Textures/Копія.png");
	tree.Remove("Textures/Копія.png.meta");
	ASSERT_TRUE(registry->ScanPathsSynchronous(std::vector<FString> { "/Project/Textures" }, 30.0));
	EXPECT_EQ(PathOf(registry->Live(), GuidA), "/Project/Textures/Камінь.png");
	EXPECT_EQ(registry->Live().GetTombstoneCount(), 0u) << "the GUID is not gone";
	EXPECT_TRUE(registry->Live().FindMetaCopy(MakeGuid(GuidA)).has_value());

	// An importer that goes away from the other copy (a folder's rule) leaves the copy to the record that kept it.
	tree.WritePng("Textures/Excluded/Копія.png");
	tree.WriteMeta("Textures/Excluded/Копія.png", MetaText(GuidA));
	ASSERT_TRUE(registry->ScanPathsSynchronous(std::vector<FString> { "/Project/Textures" }, 30.0));
	EXPECT_TRUE(registry->Live().FindByPath("/Project/Textures/Excluded/Копія.png").has_value());
	tree.WriteProjectContent("Textures/Excluded/Assets.yml", "FormatVersion: 1\nImporters: { Exclude: [ Texture ] }\n");
	ASSERT_TRUE(registry->ScanPathsSynchronous(std::vector<FString> { "/Project/Textures" }, 30.0));
	EXPECT_FALSE(registry->Live().FindByPath("/Project/Textures/Excluded/Копія.png").has_value());
	EXPECT_EQ(PathOf(registry->Live(), GuidA), "/Project/Textures/Камінь.png");
	EXPECT_TRUE(registry->Live().FindMetaCopy(MakeGuid(GuidA)).has_value())
		<< "/Project/Textures/Камінь.png still holds the GUID";
	EXPECT_EQ(registry->Live().GetTombstoneCount(), 0u);
	registry->ShutDown();
}

// A rename that is not committed, and a pull that writes the meta of the old place again: whatever is read first, before and
// after a restart, and while that meta comes, changes and goes, its GUID leads to the asset that has its file.
TEST(RegistryMeta, AMetaThatComesBackWithoutItsFileTakesTheGuidFromNobody)
{
	for (const FStringView old : { "Аркуш/Камінь.png", "Щебінь/Камінь.png" })   // before the new place, and behind it
	{
		SCOPED_TRACE(FString(old).CStr());
		constexpr FStringView kNow = "Камені/Камінь.png";
		const FString nowPath = FString::Format("/Project/{}", kNow);
		const FString oldPath = FString::Format("/Project/{}", old);
		const std::vector<FString> oldFolder = { FString(GetMountPathParent(oldPath)) };
		const std::vector<FString> newFolder = { FString(GetMountPathParent(nowPath)) };
		CMetaTree tree("Повернена мета");
		tree.WritePng(old);
		tree.WriteMeta(old, MetaText(GuidA));
		tree.WriteProjectContent(FString::Format("{}/Сусід.bin", GetMountPathLeaf(oldFolder[0])));   // the folder stays
		const auto expectAsset = [&] (const CAssetRegistry& Registry, FStringView When)
		{
			SCOPED_TRACE(FString(When).CStr());
			const CRegistryView& view = Registry.Live();
			EXPECT_EQ(PathOf(view, GuidA), nowPath);
			EXPECT_EQ(GuidAt(view, nowPath), MakeGuid(GuidA));
			EXPECT_EQ(GuidAt(view, oldPath), MakeGuid(GuidA)) << "the old path still finds it";
			EXPECT_EQ(view.GetTombstoneCount(), 0u);
			EXPECT_TRUE(view.FindMetaCopy(MakeGuid(GuidA)).has_value());
		};
		const FString moved = MetaText(GuidA, FString::Format("FormerPaths:\n  - {}\n", oldPath));

		// The rename, as a scan sees it that reads the old folder first.
		{
			jobs::CWorkerPool pool(MakePoolDesc());
			std::unique_ptr<CAssetRegistry> registry = Open(pool, tree.Mounts(), true);
			tree.Rename(old, kNow);
			tree.Remove(GetMetaPath(old));
			tree.WriteMeta(kNow, moved);
			ASSERT_TRUE(registry->ScanPathsSynchronous(oldFolder, 30.0));
			ASSERT_TRUE(registry->ScanPathsSynchronous(newFolder, 30.0));
			expectAsset(*registry, "renamed");
			// Git brings the meta of the old place, somebody's label in it; then another one; then it goes.
			tree.WriteMeta(old, MetaText(GuidA, "Labels: [ Їхня ]\n"));
			ASSERT_TRUE(registry->ScanPathsSynchronous(oldFolder, 30.0));
			expectAsset(*registry, "the old meta is back");
			EXPECT_EQ(FindStoredFile(registry->Live(), GetMetaPath(oldPath))->MetaState, EMetaState::Orphan);
			tree.WriteMeta(old, MetaText(GuidA, "Labels: [ Їхня, Друга ]\n"));
			ASSERT_TRUE(registry->ScanPathsSynchronous(oldFolder, 30.0));
			ASSERT_TRUE(registry->ScanPathsSynchronous(newFolder, 30.0));
			expectAsset(*registry, "the old meta changed");
			ExpectAsNew(*registry, tree);
			registry->ShutDown();
		}
		// A start from the snapshot, with the two there, and with one that nobody saw change.
		{
			jobs::CWorkerPool pool(MakePoolDesc());
			tree.WriteMeta(old, MetaText(GuidA, "Labels: [ Третя ]\n"));
			std::unique_ptr<CAssetRegistry> registry = Open(pool, tree.Mounts(), true);
			EXPECT_EQ(registry->GetCounters().Analyzed, 0u) << "it was not read from the snapshot";
			expectAsset(*registry, "started again");
			tree.Remove(GetMetaPath(old));
			ASSERT_TRUE(registry->ScanPathsSynchronous(oldFolder, 30.0));
			expectAsset(*registry, "the old meta is gone");
			registry->ShutDown();
		}
	}
}

// Both copies of one GUID removed in one pass (as files, or with their folder): each one's view still holds the other,
// yet the GUID is gone, so it leaves one tombstone and no copy.
TEST(RegistryMeta, BothCopiesOfAGuidRemovedInOnePassLeaveOneTombstoneAndNoCopy)
{
	CMetaTree tree("Двійники");
	for (const FStringView name : {
		FStringView("Textures/Камінь.png"), FStringView("Textures/Копія.png"), FStringView("Textures/Пара/Камінь.png"),
		FStringView("Textures/Пара/Копія.png")
	})
	{
		tree.WritePng(name);
	}
	tree.WriteMeta("Textures/Камінь.png", MetaText(GuidA));
	tree.WriteMeta("Textures/Копія.png", MetaText(GuidA));
	tree.WriteMeta("Textures/Пара/Камінь.png", MetaText(GuidB));
	tree.WriteMeta("Textures/Пара/Копія.png", MetaText(GuidB));
	jobs::CWorkerPool pool(MakePoolDesc());
	std::unique_ptr<CAssetRegistry> registry = Open(pool, tree.Mounts());
	ASSERT_TRUE(registry->Live().FindMetaCopy(MakeGuid(GuidA)).has_value());
	ASSERT_TRUE(registry->Live().FindMetaCopy(MakeGuid(GuidB)).has_value());

	for (const FStringView name : { FStringView("Textures/Камінь.png"), FStringView("Textures/Копія.png") })
	{
		tree.Remove(name);
	}
	std::error_code ec;
	std::filesystem::remove_all(tree.Tree.ProjectContent() / FStringView("Textures/Пара").ToPath(), ec);
	EXPECT_FALSE(ec) << ec.message();
	ASSERT_TRUE(registry->ScanPathsSynchronous(std::vector<FString> { "/Project/Textures" }, 30.0));
	const CRegistryView& view = registry->Live();
	EXPECT_TRUE(PathOf(view, GuidA).IsEmpty());
	EXPECT_TRUE(PathOf(view, GuidB).IsEmpty());
	EXPECT_EQ(view.GetTombstoneCount(), 2u);
	const std::optional<STombstoneView> files = view.FindTombstone(MakeGuid(GuidA));
	EXPECT_TRUE(files.has_value()) << "two files removed";
	EXPECT_TRUE(files.has_value() && files->LastPath.StartsWith(FStringView("/Project/Textures/К")));
	const std::optional<STombstoneView> folder = view.FindTombstone(MakeGuid(GuidB));
	EXPECT_TRUE(folder.has_value()) << "their folder removed";
	EXPECT_TRUE(folder.has_value() && folder->LastPath.StartsWith(FStringView("/Project/Textures/Пара/")));
	EXPECT_EQ(view.GetMetaCopyCount(), 0u);
	registry->ShutDown();
}

TEST(RegistryMeta, AReEvaluationTakesAnUnchangedMetaFromItsCopyAndAWarmStartKeepsTheIdentityState)
{
	CMetaTree tree("Копія");
	tree.WritePng("Textures/Камінь.png");
	tree.WriteMeta("Textures/Камінь.png", RedirectingMeta());
	jobs::CWorkerPool pool(MakePoolDesc());
	FString cold;
	{
		std::unique_ptr<CAssetRegistry> registry = Open(pool, tree.Mounts(), true);
		cold = DumpOf(registry->Live());
		registry->ShutDown();
	}

	std::unique_ptr<CAssetRegistry> registry = Open(pool, tree.Mounts(), true);
	EXPECT_EQ(DumpOf(registry->Live()), cold);
	EXPECT_EQ(registry->GetCounters().MetasRead, 0u);
	ASSERT_TRUE(registry->Live().FindMetaCopy(MakeGuid(GuidA)).has_value()) << "METAS comes back with the snapshot";
	bool bRedirected = false;
	EXPECT_TRUE(registry->Live().Find(SAssetId { MakeGuid(GuidB), 0u }, &bRedirected).has_value() && bRedirected);

	// A rule edit re-evaluates the folder in memory: the meta's values come from its copy, never the disk.
	tree.WriteProjectContent(
		"Textures/Assets.yml", "FormatVersion: 1\nRules:\n  - { Match: \"**/*.png\", Labels: [ Stone ] }\n");
	const std::vector<FString> folder = { "/Project/Textures" };
	ASSERT_TRUE(registry->ScanPathsSynchronous(folder, 30.0));
	EXPECT_GE(registry->GetCounters().ReEvaluated, 1u);
	EXPECT_EQ(registry->GetCounters().MetasRead, 0u);
	EXPECT_EQ(registry->GetCounters().Analyzed, 0u);
	const FString edited = DumpOf(registry->Live());
	EXPECT_TRUE(edited.View().Contains(FStringView("    labels authored:Rock, rule:Stone\n"))) << edited.CStr();
	EXPECT_TRUE(edited.View().Contains(FStringView("    formerpath /Project/Textures/Старий.png\n"))) << edited.CStr();

	// A meta edit that drops an alias: re-evaluated from the file, and the alias resolves no more.
	tree.WriteMeta("Textures/Камінь.png", MetaText(GuidA, "Labels:\n  - Rock\n"));
	ASSERT_TRUE(registry->ScanPathsSynchronous(folder, 30.0));
	EXPECT_EQ(registry->GetCounters().MetasRead, 1u);
	EXPECT_FALSE(registry->Live().Find(SAssetId { MakeGuid(GuidB), 0u }).has_value());
	EXPECT_FALSE(registry->Live().FindByPath("/Project/Textures/Старий.png").has_value());
	EXPECT_EQ(
		registry->Live().FindMetaCopy(MakeGuid(GuidA))->Hash, HashMetaBytes(MetaText(GuidA, "Labels:\n  - Rock\n")));
	registry->ShutDown();
}


// ---------------- F3: what a Broken or lost meta leaves a record ----------------


namespace
{
// A conflict inside a meta's Labels (one Guid: line, salvaged), its Rest kept below.
FString ConflictedMeta (FStringView Guid, FStringView Rest)
{
	return MetaText(
		Guid,
		FString::Format("<<<<<<< HEAD\nLabels:\n  - Ours\n=======\nLabels:\n  - Theirs\n>>>>>>> theirs\n{}", Rest));
}

constexpr FStringView BoxJson = R"({"asset":{"version":"2.0"},"meshes":[{"name":"Body","primitives":[]}]})";
}


/**
 * A meta broken by a merge (§4.6: never overwritten, import blocked until fixed) keeps what its last good meta gave
 * the record, taken from that meta's METAS copy: the authored labels and cook rule, an Importer pin (a file only the
 * pin claims keeps its record and its copy), and a SubAssets rename's kept id and alias - on the re-evaluate path,
 * and on the analyze path when the source changes while the meta is broken. Nothing is analyzed under the rules
 * alone.
 */
TEST(RegistryMeta, ABrokenMetaKeepsTheValuesOfItsLastGoodCopy)
{
	CMetaTree tree("Злиття");
	tree.WritePng("Textures/Камінь.png");
	tree.WriteMeta("Textures/Камінь.png", MetaText(GuidA, "Labels:\n  - Rock\nCook: Never\n"));
	tree.WriteProjectContent("Notes/дані.bin", "data");
	tree.WriteMeta("Notes/дані.bin", MetaText(GuidC, "Importer: Raw\n"));
	tree.WriteProjectContent("Models/Box.gltf", BoxJson);
	constexpr FStringView renamed = "SubAssets:\n  Renamed:\n    \"mesh:Body\": \"mesh:Torso\"\n";
	tree.WriteMeta("Models/Box.gltf", MetaText(GuidB, renamed));
	jobs::CWorkerPool pool(MakePoolDesc());
	std::unique_ptr<CAssetRegistry> registry = Open(pool, tree.Mounts());
	const FString before = DumpOf(registry->Live());
	const SGuid box = MakeGuid(GuidB);
	const auto expectKept = [&] (FStringView Context)
	{
		const CRegistryView& view = registry->Live();
		const FStringView paths[] = {
			"/Project/Textures/Камінь.png", "/Project/Notes/дані.bin", "/Project/Models/Box.gltf"
		};
		for (const FStringView path : paths)
		{
			const FString where = FString::Format("{}, {}", path, Context);
			const std::optional<SStoredFile> stored = FindStoredFile(view, path);
			ASSERT_TRUE(stored.has_value() && stored->Record.IsValid()) << where.CStr();
			EXPECT_EQ(stored->MetaState, EMetaState::Broken) << where.CStr();
			EXPECT_TRUE(view.FindMetaCopy(stored->Guid).has_value()) << where.CStr();
		}
		const FString dump = DumpOf(view);
		EXPECT_TRUE(dump.View().Contains(FStringView("cook=Never"))) << Context.GetData() << "\n" << dump.CStr();
		EXPECT_TRUE(dump.View().Contains(FStringView("labels authored:Rock\n"))) << Context.GetData() << "\n"
			<< dump.CStr();
		EXPECT_FALSE(dump.View().Contains(FStringView("Ours"))) << Context.GetData() << "\n" << dump.CStr();
		EXPECT_EQ(FindStoredFile(view, "/Project/Notes/дані.bin")->Type, reflect::core_types::Get().Raw)
			<< Context.GetData();
		const std::optional<SAssetData> torso = FindById(view, SAssetId { box, MakeSubId("mesh:Torso") });
		ASSERT_TRUE(torso.has_value()) << Context.GetData() << "\n" << dump.CStr();
		EXPECT_EQ(torso->Name, "mesh:Body");
		bool bRedirected = false;
		EXPECT_EQ(
			view.Find(SAssetId { box, MakeSubId("mesh:Body") }, &bRedirected), std::optional<SRecordId>(torso->Record))
			<< Context.GetData();
		EXPECT_TRUE(bRedirected) << Context.GetData();
	};

	const uint64 analyzed = registry->GetCounters().Analyzed;
	tree.WriteMeta("Textures/Камінь.png", ConflictedMeta(GuidA, "Cook: Never\n"));
	tree.WriteMeta("Notes/дані.bin", ConflictedMeta(GuidC, "Importer: Raw\n"));
	tree.WriteMeta("Models/Box.gltf", ConflictedMeta(GuidB, renamed));
	const std::vector<FString> root = { "/Project" };
	ASSERT_TRUE(registry->ScanPathsSynchronous(root, 30.0));
	expectKept("re-evaluated");
	EXPECT_EQ(registry->GetCounters().Analyzed, analyzed) << "nothing is analyzed under the rules alone";
	EXPECT_EQ(DumpOf(registry->Live()), before.Replace("meta=Paired", "meta=Broken")) << "only the meta state differs";

	// The model changes while its meta is broken: analyzed again with its last good meta's SubAssets.
	tree.WriteProjectContent(
		"Models/Box.gltf",
		R"({"asset":{"version":"2.0"},"meshes":[{"name":"Body","primitives":[]},{"name":"Lid","primitives":[]}]})");
	ASSERT_TRUE(registry->ScanPathsSynchronous(root, 30.0));
	EXPECT_EQ(registry->GetCounters().Analyzed, analyzed + 1u);
	expectKept("analyzed");
	EXPECT_TRUE(FindById(registry->Live(), SAssetId { box, MakeSubId("mesh:Lid") }).has_value());
	registry->ShutDown();
}

/**
 * A Broken meta with no last good copy - here a file first seen with a broken meta, whose salvaged GUID is its
 * identity - blocks the import (§4.6): a source edit is not analyzed while the meta is broken, and the file's row
 * keeps the stat its record was made from, so once the meta is fixed the edit is analyzed with the meta's values.
 */
TEST(RegistryMeta, ABrokenMetaWithNoLastGoodCopyBlocksTheImportUntilItIsFixed)
{
	CMetaTree tree("Заблоковано");
	constexpr FStringView path = "/Project/Textures/Камінь.png";
	tree.WritePng("Textures/Камінь.png");
	tree.WriteMeta("Textures/Камінь.png", MetaText(GuidA, "Labels: [\n"));
	jobs::CWorkerPool pool(MakePoolDesc());
	std::unique_ptr<CAssetRegistry> registry = Open(pool, tree.Mounts());
	const std::optional<SStoredFile> first = FindStoredFile(registry->Live(), path);
	ASSERT_TRUE(first.has_value() && first->Record.IsValid());
	EXPECT_EQ(first->Guid, MakeGuid(GuidA)) << "first sight: the salvaged GUID, the rules' values";
	EXPECT_EQ(first->MetaState, EMetaState::Broken);
	EXPECT_FALSE(registry->Live().FindMetaCopy(MakeGuid(GuidA)).has_value());

	const std::vector<FString> folder = { "/Project/Textures" };
	const uint64 analyzed = registry->GetCounters().Analyzed;
	std::error_code ec;
	const std::filesystem::path png = tree.Tree.ProjectContent() / FStringView("Textures/Камінь.png").ToPath();
	ASSERT_TRUE(platform::WriteFileBytes(png, MakePng(8u)));
	std::filesystem::last_write_time(png, std::filesystem::last_write_time(png, ec) + std::chrono::seconds(5), ec);
	tree.WriteMeta("Textures/Камінь.png", MetaText(GuidA, "Labels: [ Rock\n"));
	ASSERT_TRUE(registry->ScanPathsSynchronous(folder, 30.0));
	EXPECT_EQ(registry->GetCounters().Analyzed, analyzed) << "import blocked until the meta is fixed";
	const std::optional<SStoredFile> blocked = FindStoredFile(registry->Live(), path);
	ASSERT_TRUE(blocked.has_value() && blocked->Record.IsValid());
	EXPECT_EQ(blocked->Guid, MakeGuid(GuidA));
	EXPECT_EQ(blocked->Stat.MTime, first->Stat.MTime) << "the stat its record was made from";
	EXPECT_EQ(blocked->MetaHash, HashMetaBytes(MetaText(GuidA, "Labels: [ Rock\n"))) << "the broken bytes' hash";

	tree.WriteMeta("Textures/Камінь.png", MetaText(GuidA, "Labels:\n  - Rock\n"));
	ASSERT_TRUE(registry->ScanPathsSynchronous(folder, 30.0));
	EXPECT_EQ(registry->GetCounters().Analyzed, analyzed + 1u) << "the edit made while it was broken";
	const std::optional<SStoredFile> fixed = FindStoredFile(registry->Live(), path);
	ASSERT_TRUE(fixed.has_value());
	EXPECT_EQ(fixed->MetaState, EMetaState::Paired);
	EXPECT_NE(fixed->Stat.MTime, first->Stat.MTime);
	EXPECT_TRUE(DumpOf(registry->Live()).View().Contains(FStringView("labels authored:Rock\n")));
	registry->ShutDown();
}

/**
 * A lost meta never changes identity (§4.6), nor what it gave the record: while the lifecycle has not restored it, a
 * rule edit or a source edit takes the meta's values from its METAS copy, so a file only its Importer pin claims keeps
 * its record, its type and its authored labels.
 */
TEST(RegistryMeta, ALostMetasValuesComeFromItsCopyWhenItsFileIsWorkedOn)
{
	CMetaTree tree("Загублено");
	constexpr FStringView path = "/Project/Notes/дані.bin";
	tree.WriteProjectContent("Notes/дані.bin", "data");
	tree.WriteMeta("Notes/дані.bin", MetaText(GuidA, "Importer: Raw\nLabels:\n  - Дані\n"));
	jobs::CWorkerPool pool(MakePoolDesc());
	std::unique_ptr<CAssetRegistry> registry = Open(pool, tree.Mounts());
	const std::vector<FString> folder = { "/Project/Notes" };
	tree.Remove("Notes/дані.bin.meta");
	ASSERT_TRUE(registry->ScanPathsSynchronous(folder, 30.0));
	ASSERT_EQ(GuidAt(registry->Live(), path), MakeGuid(GuidA));

	tree.WriteProjectContent(
		"Notes/Assets.yml", "FormatVersion: 1\nRules:\n  - { Match: \"**/*.bin\", Labels: [ Stone ] }\n");
	ASSERT_TRUE(registry->ScanPathsSynchronous(folder, 30.0));
	EXPECT_EQ(GuidAt(registry->Live(), path), MakeGuid(GuidA)) << "the pin still claims it";
	const FString relabelled = DumpOf(registry->Live());
	EXPECT_TRUE(relabelled.View().Contains(FStringView("labels authored:Дані, rule:Stone\n"))) << relabelled.CStr();

	tree.WriteProjectContent("Notes/дані.bin", "more data");
	ASSERT_TRUE(registry->ScanPathsSynchronous(folder, 30.0));
	const std::optional<SStoredFile> stored = FindStoredFile(registry->Live(), path);
	ASSERT_TRUE(stored.has_value() && stored->Record.IsValid());
	EXPECT_EQ(stored->Type, reflect::core_types::Get().Raw);
	EXPECT_EQ(stored->Guid, MakeGuid(GuidA));
	EXPECT_EQ(stored->MetaState, EMetaState::Paired) << "a lost meta's state is the lifecycle's to change";
	EXPECT_TRUE(registry->Live().FindMetaCopy(MakeGuid(GuidA)).has_value());
	EXPECT_TRUE(DumpOf(registry->Live()).View().Contains(FStringView("labels authored:Дані, rule:Stone\n")));
	registry->ShutDown();
}
