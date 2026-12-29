// The registry service (Assets/AssetRegistry.h) over generated mounts, the M3 acceptance cases of design §16.2: a
// restart after a Core.dll rebuild, a mount-rule edit, an engine-rule edit or another rules semantics hash analyzes and
// hashes nothing on unchanged files, and an importer's new AnalyzeVersion re-analyzes that importer's records alone, from
// a warm snapshot or its journal (§5.3); a folder Assets.yml edit re-analyzes exactly the files whose AnalyzeStamp changed
// and re-evaluates nothing outside its folder, offline and through the watcher; a plugin's rules never reach /Project
// and back; a torn snapshot section or journal tail costs a rescan, never a wrong registry; a watcher sequence
// (create, modify, rename, folder move, a VCS-sized burst) ends in the dump of a fresh scan; a process without the
// writer lock writes nothing; Validation: reaches the scan's and RULE002's severities; the tri-state Exists and the
// change notification; a pass cut short after its conversion (a clean exit while Analyze is pending, a crash) persists
// nothing that claims work it did not do; a broken journal is mended by the full write its break triggers, and loses no
// commit; a mount-rule edit over many files is committed in deltas of bounded size; a project writer's Flush fences only
// its own mounts. A meta that changes while read is read again within the pass (an error once it kept changing), once
// the pass's analyses are in (each file is analyzed once) and even in a pass that re-evaluated everything else, one
// held by another process during the initial scan is registered in that scan, and one that cannot be read is an error
// on it. The hooks beside it (SetBatchHooks) hear of one side each: batches of the source folders, which are watched only
// for them, and batches of the content. Every tree has non-ASCII names and lives in the temp directory.
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <system_error>
#include <vector>

#include "../Rules/RulesTestUtils.h"
#include "../Snapshot/JournalTestAccess.h"
#include "AssetRegistryTestAccess.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/AssetTypes.h"
#include "Assets/FileWatcherService.h"
#include "Assets/MountPaths.h"
#include "Assets/OwnerLock.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Rules.h"
#include "Assets/Registry/Journal.h"
#include "Assets/Registry/QueryEngine.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/Snapshot.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileMove.h"
#include "Platform/FileSystem.h"
#include "Platform/Process.h"
#include "Platform/Timestamp.h"
#include "Reflect/TypeRegistry.h"

#include <Windows.h>

using namespace frt;
using namespace frt::assets;
using frt::test::rules::CRulesTree;
using frt::test::rules::DescribeDiagnostics;


namespace
{
constexpr FStringLiteral EngineRulesText =
	"FormatVersion: 1\n"
	"Scan:\n"
	"  Quiet: [ \"**/README.md\" ]\n"
	"Presets:\n"
	"  Texture/Color:  { ColorSpace: Srgb,   Mips: Box, Compression: None }\n"
	"  Texture/Normal: { ColorSpace: Normal, Mips: Box, Compression: None }\n"
	"Rules:\n"
	"  - { Match: \"/Engine/Defaults/**\", Cook: Always }\n"
	"  - { Match: \"**/*.{png,jpg,jpeg,tga,bmp,psd,kra,ora}\", Preset: Texture/Color }\n";

constexpr FStringLiteral ProjectRulesText = "FormatVersion: 1\nScan:\n  Quiet: [ \"license.txt\" ]\n";
constexpr FStringLiteral Plugin = "Рослини";
constexpr FStringLiteral Foliage = "Environment/Листя";

// A PNG's header as stb_image's info reads it: signature, IHDR (8-bit RGBA), an empty IDAT, IEND.
std::vector<uint8> MakePng (uint32 Width, uint32 Height)
{
	std::vector<uint8> png = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
	const auto u32 = [&] (uint32 Value)
	{
		png.insert(png.end(), { uint8(Value >> 24u), uint8(Value >> 16u), uint8(Value >> 8u), uint8(Value) });
	};
	const auto chunk = [&] (
		const char (&Type)[5],
		std::initializer_list<uint8> Data,
		std::span<const uint32> Words = {})
	{
		u32(static_cast<uint32>(Data.size() + Words.size() * 4u));
		png.insert(png.end(), Type, Type + 4);
		for (const uint32 word : Words)
		{
			u32(word);
		}
		png.insert(png.end(), Data);
		u32(0u);   // stb never checks the CRC
	};
	const uint32 size[] = { Width, Height };
	chunk("IHDR", { 8u, 6u, 0u, 0u, 0u }, size);
	chunk("IDAT", {});
	chunk("IEND", {});
	return png;
}


/**
 * /Engine with textures and a quiet README; /Project with textures, a legacy material naming one, a glTF with its
 * buffer, an input action, an unclaimed note, and a folder with two leaves for the folder-rule cases; the plugin
 * /Plugin.Рослини, whose rules label its textures.
 */
class CServiceTree : public CRulesTree
{
public:
	explicit CServiceTree (FStringView Name)
		: CRulesTree(Name)
	{
		WriteEngineRules(EngineRulesText);
		WriteProjectRules(ProjectRulesText);
		WriteEnginePng("Textures/Типовий.png");
		WriteEnginePng("Defaults/Білий.png");
		WriteEngineContent("README.md", "# engine\n");
		WriteProjectPng("Textures/Камінь.png");
		WriteProjectPng("Textures/Камінь_n.png");
		WriteProjectPng("Textures/Трава.png");
		WriteProjectContent(
			"Materials/Камінь.frtmat.yml", "version: 2\nname: Камінь\n\nalbedo:\n  texture: ../Textures/Камінь.png\n");
		WriteProjectContent(
			"Models/Box/Box.gltf",
			"{\"asset\":{\"version\":\"2.0\"},\"buffers\":[{\"uri\":\"Box.bin\",\"byteLength\":4}]}");
		WriteProjectContent("Models/Box/Box.bin", "abcd");
		WriteProjectContent("Input/IA_Стрибок.frtinputaction", "version: 1\naction: IA_Стрибок\ntype: Button\n");
		WriteProjectContent("Notes/нотатки.txt", "notes");
		WriteProjectPng(FString::Format("{}/Лист.png", Foliage));
		WriteProjectPng(FString::Format("{}/Кора.png", Foliage));
		WriteProjectPng("Environment/Дерева/Дуб.png");
		WritePluginRules(Plugin, "FormatVersion: 1\nRules:\n  - { Match: \"**/*.png\", Labels: [ PluginLabel ] }\n");
		WritePluginPng("Textures/Значок.png");
	}

	void WriteEnginePng (FStringView Relative, uint32 Size = 4u) const
	{
		WriteBytes(Tree.EngineContent() / Relative.ToPath(), Size);
	}

	void WriteProjectPng (FStringView Relative, uint32 Size = 4u) const
	{
		WriteBytes(Tree.ProjectContent() / Relative.ToPath(), Size);
	}

	void WritePluginPng (FStringView Relative) const
	{
		WriteBytes(PluginDir(Plugin) / "Content" / Relative.ToPath(), 4u);
	}

	[[nodiscard]] std::filesystem::path ProjectContent (FStringView Relative) const
	{
		return Tree.ProjectContent() / Relative.ToPath();
	}

	[[nodiscard]] std::filesystem::path FolderRules () const { return ProjectContent(Foliage) / "Assets.yml"; }

	[[nodiscard]] std::shared_ptr<const CMountTable> Project () const
	{
		return std::make_shared<const CMountTable>(Resolve());
	}

	[[nodiscard]] std::shared_ptr<const CMountTable> EngineOnly () const
	{
		SMountRoots roots;
		roots.EngineDir = Tree.EngineDir();
		roots.EngineContentDir = Tree.EngineContent();
		roots.EngineConfigDir = Tree.EngineConfig();
		return std::make_shared<const CMountTable>(CMountTable::Resolve(roots, nullptr));
	}

private:
	static void WriteBytes (const std::filesystem::path& Path, uint32 Size)
	{
		frt::test::rules::MakeDirectories(Path.parent_path());
		const std::vector<uint8> png = MakePng(Size, Size);
		ASSERT_TRUE(platform::WriteFileBytes(Path, png)) << FString::FromPath(Path).CStr();
	}
};


struct SOpen
{
	EAssetRegistryOwner Owner = EAssetRegistryOwner::Project;
	bool bWriter = false;
	bool bLoadSnapshots = true;
	bool bSnapshotAtShutDown = true;
	bool bEngineMetasWritable = false;
	CFileWatcherService* Watcher = nullptr;
	FString Target;
};


// What one run of a registry left: its dump and counters, and what its start-up loaded.
struct SRun
{
	FString Dump;
	SAssetRegistryCounters Counters;
	std::vector<SSnapshotFileReport> Reports;
};


FString DumpOf (const CRegistryView& View)
{
	FString text;
	View.DumpText(text);
	return text;
}

jobs::SWorkerPoolDesc MakePoolDesc (uint32 Threads)
{
	jobs::SWorkerPoolDesc desc;
	desc.ThreadCount = Threads;
	desc.Name = "Registry Service Test";
	return desc;
}

std::unique_ptr<CAssetRegistry> Open (
	jobs::CWorkerPool& Pool,
	std::shared_ptr<const CMountTable> Mounts,
	const SOpen& Options = {})
{
	SAssetRegistryDesc desc;
	desc.Mounts = std::move(Mounts);
	desc.Pool = &Pool;
	desc.Owner = Options.Owner;
	desc.bWriter = Options.bWriter;
	desc.bLoadSnapshots = Options.bLoadSnapshots;
	desc.bSnapshotAtShutDown = Options.bSnapshotAtShutDown;
	desc.bEngineMetasWritable = Options.bEngineMetasWritable;
	desc.Watcher = Options.Watcher;
	desc.RulesOptions.Target = Options.Target;
	auto registry = std::make_unique<CAssetRegistry>(std::move(desc));
	registry->Start();
	EXPECT_TRUE(registry->WaitForInitialScan(120.0));
	return registry;
}

SRun Close (std::unique_ptr<CAssetRegistry>& Registry)
{
	SRun run;
	run.Dump = DumpOf(Registry->Live());
	run.Counters = Registry->GetCounters();
	run.Reports.assign(Registry->GetSnapshotReports().begin(), Registry->GetSnapshotReports().end());
	Registry->ShutDown();
	Registry.reset();
	return run;
}

SRun RunOnce (jobs::CWorkerPool& Pool, std::shared_ptr<const CMountTable> Mounts, const SOpen& Options = {})
{
	std::unique_ptr<CAssetRegistry> registry = Open(Pool, std::move(Mounts), Options);
	return Close(registry);
}

// A cold scan by a reader: the dump every warm or incremental registry must equal.
FString FreshDump (jobs::CWorkerPool& Pool, std::shared_ptr<const CMountTable> Mounts, FStringView Target = {})
{
	SOpen options;
	options.bLoadSnapshots = false;
	options.Target = FString(Target);
	return RunOnce(Pool, std::move(Mounts), options).Dump;
}

// Engine.snapshot through an engine-owner registry, then AssetRegistry.snapshot through the project's writer: the
// state every warm-start case starts from.
SRun WriteBothSnapshots (jobs::CWorkerPool& Pool, const CServiceTree& Tree)
{
	SOpen engine;
	engine.Owner = EAssetRegistryOwner::Engine;
	engine.bWriter = true;
	(void)RunOnce(Pool, Tree.EngineOnly(), engine);
	SOpen project;
	project.bWriter = true;
	return RunOnce(Pool, Tree.Project(), project);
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

const SSnapshotFileReport* FindReport (const SRun& Run, FStringView FileName)
{
	for (const SSnapshotFileReport& report : Run.Reports)
	{
		if (FString::FromPath(report.Path.filename()) == FileName)
		{
			return &report;
		}
	}
	return nullptr;
}

std::set<FString> LabelsOf (const CRegistryView& View, FStringView MountPath)
{
	std::set<FString> labels;
	if (const std::optional<SRecordId> record = View.FindByPath(MountPath); record.has_value())
	{
		View.ForEachLabel(*record, [&] (FStringView Label, bool) { labels.insert(FString(Label)); });
	}
	return labels;
}

reflect::TypeId TypeOf (const CRegistryView& View, FStringView MountPath)
{
	SAssetData data;
	const std::optional<SRecordId> record = View.FindByPath(MountPath);
	return record.has_value() && View.GetRecord(*record, data) ? data.Type : reflect::InvalidTypeId;
}

// Frames as a host runs them (worker completions, then the registry's Pump with its commit budget) until Done holds;
// false when TimeoutSeconds ran out first.
template <typename F>
bool PumpFramesUntil (jobs::CWorkerPool& Pool, CAssetRegistry& Registry, F&& Done, double TimeoutSeconds)
{
	const uint64 deadline = platform::MakeDeadline(TimeoutSeconds);
	while (!Done())
	{
		if (platform::ReadTimestamp() >= deadline)
		{
			return false;
		}
		Pool.PumpCompletions();
		Registry.Pump();
		if (Done())
		{
			break;
		}
		Pool.WaitForCompletions(0.01);
	}
	return true;
}

// Every file below Directory, relative and '/' separated.
std::set<FString> ListFiles (const std::filesystem::path& Directory)
{
	std::set<FString> files;
	std::error_code ec;
	for (std::filesystem::recursive_directory_iterator it(Directory, ec), end; it != end; it.increment(ec))
	{
		if (!it->is_directory(ec))
		{
			files.insert(FString::FromPath(std::filesystem::relative(it->path(), Directory, ec), EPathStyle::Generic));
		}
	}
	return files;
}
}


TEST(AssetRegistry, AColdScanCommitsWhatTheFilesSayAndARestartAnalyzesAndHashesNothing)
{
	const CServiceTree tree("Restart");
	jobs::CWorkerPool pool(MakePoolDesc(4u));

	SOpen engine;
	engine.Owner = EAssetRegistryOwner::Engine;
	engine.bWriter = true;
	const SRun engineRun = RunOnce(pool, tree.EngineOnly(), engine);
	EXPECT_GT(engineRun.Counters.Analyzed, 0u);
	std::error_code ec;
	EXPECT_TRUE(std::filesystem::exists(GetEngineSnapshotPath(tree.Tree.EngineDir()), ec));
	EXPECT_TRUE(std::filesystem::exists(GetProjectIdPath(tree.Tree.EngineDir()), ec));
	EXPECT_TRUE(std::filesystem::exists(GetRulesCachePath(tree.Tree.EngineDir()), ec));

	SOpen writer;
	writer.bWriter = true;
	std::unique_ptr<CAssetRegistry> registry = Open(pool, tree.Project(), writer);
	{
		const CRegistryView& view = registry->Live();
		EXPECT_EQ(TypeOf(view, "/Project/Textures/Камінь.png"), reflect::core_types::Get().Texture);
		EXPECT_EQ(TypeOf(view, "/Project/Models/Box/Box.gltf"), reflect::core_types::Get().Model);
		EXPECT_EQ(TypeOf(view, "/Project/Materials/Камінь.frtmat.yml"), reflect::core_types::Get().Material);
		EXPECT_EQ(TypeOf(view, "/Project/Input/IA_Стрибок.frtinputaction"), reflect::core_types::Get().InputAction);
		std::vector<SRecordId> found;
		SDiagnostic error;
		EXPECT_EQ(view.RunText("ref:/Project/Textures/Камінь.png", found, &error), std::optional<uint32>(1u))
			<< error.Message.CStr();
		EXPECT_TRUE(ProblemsOf(view, Rule001).empty()) << DescribeDiagnostics(ProblemsOf(view, Rule001)).CStr();
		const std::vector<SDiagnostic> rule002 = ProblemsOf(view, Rule002);
		ASSERT_EQ(rule002.size(), 1u) << DescribeDiagnostics(rule002).CStr();
		EXPECT_EQ(rule002[0].Subject, "/Project/Notes");
		const std::optional<uint32> buffer = view.FindFileExact("/Project/Models/Box/Box.bin");
		SFileData data;
		ASSERT_TRUE(buffer.has_value() && view.GetFile(*buffer, data));
		EXPECT_EQ(data.Class, EFileClass::Companion);
	}
	const SRun cold = Close(registry);
	EXPECT_GT(cold.Counters.Analyzed, 0u);
	EXPECT_TRUE(std::filesystem::exists(GetRegistrySnapshotPath(tree.Tree.ProjectDir()), ec));
	EXPECT_TRUE(std::filesystem::exists(GetProjectIdPath(tree.Tree.ProjectDir()), ec));
	EXPECT_TRUE(std::filesystem::exists(GetRulesCachePath(tree.Tree.ProjectDir()), ec));

	// (a) The restart after a Core.dll rebuild: the same rules basis and files: nothing analyzed, hashed or re-evaluated.
	const SRun warm = RunOnce(pool, tree.Project(), writer);
	EXPECT_EQ(warm.Counters.Analyzed, 0u);
	EXPECT_EQ(warm.Counters.Hashed, 0u);
	EXPECT_EQ(warm.Counters.ReEvaluated, 0u);
	EXPECT_EQ(warm.Dump, cold.Dump);
	const SSnapshotFileReport* engineReport = FindReport(warm, "Engine.snapshot");
	const SSnapshotFileReport* projectReport = FindReport(warm, "AssetRegistry.snapshot");
	ASSERT_TRUE(engineReport != nullptr && projectReport != nullptr);
	EXPECT_EQ(engineReport->State, ESnapshotFileState::Loaded) << engineReport->Message.CStr();
	EXPECT_EQ(projectReport->State, ESnapshotFileState::Loaded) << projectReport->Message.CStr();
	// A reader warm-starts the same way, and a fresh scan agrees with both.
	const SRun reader = RunOnce(pool, tree.Project());
	EXPECT_EQ(reader.Counters.Analyzed, 0u);
	EXPECT_EQ(reader.Dump, cold.Dump);
	EXPECT_EQ(FreshDump(pool, tree.Project()), cold.Dump);
}

TEST(AssetRegistry, RuleEditsAndAnotherSemanticsHashReEvaluateWithoutAnalyzeOrHashes)
{
	const CServiceTree tree("Rule Edits");
	jobs::CWorkerPool pool(MakePoolDesc(4u));
	(void)WriteBothSnapshots(pool, tree);
	SOpen writer;
	writer.bWriter = true;

	// (b) A mount-rule edit with no Analyze-relevant change: every record of /Project re-evaluated, labels changed.
	tree.WriteProjectRules(FString(ProjectRulesText) + "Rules:\n  - { Match: \"Textures/**\", Labels: [ Герой ] }\n");
	const SRun mountEdit = RunOnce(pool, tree.Project(), writer);
	EXPECT_EQ(mountEdit.Counters.Analyzed, 0u);
	EXPECT_EQ(mountEdit.Counters.Hashed, 0u);
	EXPECT_GT(mountEdit.Counters.ReEvaluated, 0u);
	EXPECT_EQ(mountEdit.Dump, FreshDump(pool, tree.Project()));
	EXPECT_NE(mountEdit.Dump.View().Find(FStringView("Герой")), FStringView::NotFound);
	// The restart after it re-evaluates nothing: the new RULEFILES row went in with the records it covers.
	EXPECT_EQ(RunOnce(pool, tree.Project(), writer).Counters.ReEvaluated, 0u);

	// (c) A non-Analyze-relevant edit of the engine's rules: the project's RulesBasis and /Engine's row change.
	tree.WriteEngineRules(FString(EngineRulesText) + "  - { Match: \"**/*.txt\", Cook: Never }\n");
	const SRun engineEdit = RunOnce(pool, tree.Project(), writer);
	EXPECT_EQ(engineEdit.Counters.Analyzed, 0u);
	EXPECT_EQ(engineEdit.Counters.Hashed, 0u);
	EXPECT_GT(engineEdit.Counters.ReEvaluated, 0u);
	const SSnapshotFileReport* report = FindReport(engineEdit, "AssetRegistry.snapshot");
	ASSERT_NE(report, nullptr);
	EXPECT_TRUE(report->bRuleFilesDropped);
	EXPECT_TRUE(report->bRulesBasisChanged);
	EXPECT_EQ(engineEdit.Dump, FreshDump(pool, tree.Project()));

	// (d) Another rules semantics hash (a rebuilt Core.dll whose importer table or rules engine changed; here a Target):
	// everything re-evaluated, nothing analyzed or hashed.
	SOpen target = writer;
	target.Target = "Win64-Headless";
	const SRun semantics = RunOnce(pool, tree.Project(), target);
	EXPECT_EQ(semantics.Counters.Analyzed, 0u);
	EXPECT_EQ(semantics.Counters.Hashed, 0u);
	EXPECT_GT(semantics.Counters.ReEvaluated, 0u);
	EXPECT_EQ(semantics.Dump, FreshDump(pool, tree.Project(), "Win64-Headless"));
}

TEST(AssetRegistry, AnImporterUpgradeReAnalyzesItsRecordsFromAWarmSnapshotAndFromItsJournal)
{
	// §5.3: each record's AnalyzeStamp decides whether "any record after an importer upgrade" is re-analyzed. An unchanged
	// file takes the warm scan's early exit before its stamp is compared, so the upgrade reaches it through the RulesBasis:
	// the semantics hash covers each importer's AnalyzeVersion (RulesTest). Here AssetRegistry.snapshot is what a build
	// whose Model.Gltf had another AnalyzeVersion left - that build's basis, and Box.gltf's record with that build's stamp
	// and without the edges to its own sub-assets the M9a G1 amendment's Analyze declares - first in the snapshot itself,
	// then in its journal. Either start re-analyzes Box.gltf alone and ends where a fresh scan does.
	const CServiceTree tree("Importer Upgrade");
	jobs::CWorkerPool pool(MakePoolDesc(4u));
	const SRun cold = WriteBothSnapshots(pool, tree);
	const std::shared_ptr<const CMountTable> mounts = tree.Project();
	constexpr FStringLiteral Box = "/Project/Models/Box/Box.gltf";
	ASSERT_NE(cold.Dump.View().Find(FStringView("/Project/Models/Box/Box.gltf#mesh:#flat")), FStringView::NotFound)
		<< "the premise: the record has its own edges now";

	std::vector<SImporterDesc> older(GetImporters().begin(), GetImporters().end());
	const auto gltf = std::find_if(
		older.begin(), older.end(),
		[] (const SImporterDesc& Importer) { return FStringView(Importer.Name) == "Model.Gltf"; });
	ASSERT_NE(gltf, older.end());
	gltf->AnalyzeVersion = SGuid::Parse("7c130ccd0c494b7fa1f6b5e7dacca7ba").value_or(SGuid {});   // M9a's before the G1 amendment
	const uint64 olderBasis = CRulesEngine(*mounts, SRulesOptions { FString(), older }).GetRulesBasis(true);
	EXPECT_NE(olderBasis, CRulesEngine(*mounts).GetRulesBasis(true)) << "the AnalyzeVersion is part of the basis";

	const std::filesystem::path snapshot = GetRegistrySnapshotPath(tree.Tree.ProjectDir());
	const std::optional<SGuid> projectId = ReadProjectId(tree.Tree.ProjectDir());
	const std::optional<SGuid> engineId = ReadProjectId(tree.Tree.EngineDir());
	ASSERT_TRUE(projectId.has_value() && engineId.has_value());
	std::vector<SMountUpsert> mountUpserts;
	std::vector<MountId> projectMounts;
	for (const SMount& mount : mounts->GetMounts())
	{
		mountUpserts.push_back(SMountUpsert { mount.Name, mount.Volume.bCaseSensitive, mount.Id });
		if (mount.Name != "Engine")
		{
			projectMounts.push_back(mount.Id);
		}
	}
	// Both files as the start-up reads them (no basis checked), into a store of the test's own.
	const auto load = [&] (CRegistryStore& Store)
	{
		const SSnapshotSource sources[] = {
			SSnapshotSource { GetEngineSnapshotPath(tree.Tree.EngineDir()), *engineId, false, 0u },
			SSnapshotSource { snapshot, *projectId, false, 0u }
		};
		return LoadSnapshots(Store, sources, mountUpserts).AnyLoaded();
	};
	// Box.gltf's record as the older build analyzed it.
	const auto olderBox = [&] (const CRegistryView& View)
	{
		SRegistryDelta delta;
		const std::optional<SRecordId> record = View.FindByPath(Box);
		EXPECT_TRUE(record.has_value());
		if (record.has_value())
		{
			SRecordUpsert upsert = MakeRecordUpsertFromView(View, *record);
			upsert.AnalyzeStamp ^= 0x5eedu;
			std::erase_if(upsert.Edges, [] (const SEdgeDecl& Edge)
			{
				return Edge.TargetPath.View().StartsWith("/Project/Models/Box/Box.gltf#");
			});
			delta.RecordUpserts.push_back(std::move(upsert));
		}
		return delta;
	};
	const auto expectUpgraded = [&] (const SRun& Run, bool bJournal)
	{
		EXPECT_EQ(Run.Counters.Analyzed, 1u) << "Box.gltf alone, the upgraded importer's record";
		EXPECT_EQ(Run.Counters.Hashed, 1u) << "Box.gltf's, in its Analyze's one read; nothing else";
		EXPECT_GT(Run.Counters.ReEvaluated, 0u);
		const SSnapshotFileReport* report = FindReport(Run, "AssetRegistry.snapshot");
		ASSERT_NE(report, nullptr);
		EXPECT_TRUE(report->bRulesBasisChanged);
		EXPECT_EQ(report->bJournalUsed, bJournal) << report->JournalMessage.CStr();
		EXPECT_EQ(Run.Dump, cold.Dump) << "its stamp and its own edges, as a fresh scan gives them";
	};
	SOpen writer;
	writer.bWriter = true;
	FString error;

	// The snapshot itself.
	{
		CRegistryStore store;
		ASSERT_TRUE(load(store));
		store.Commit(olderBox(store.Live()));
		ASSERT_TRUE(WriteSnapshot(store.Live(), projectMounts, snapshot, *projectId, olderBasis, &error))
			<< error.CStr();
		std::error_code ec;
		std::filesystem::remove(GetJournalPath(snapshot), ec);
	}
	expectUpgraded(RunOnce(pool, mounts, writer), false);

	// Its journal: the older build's snapshot of the current records, then its commit of Box.gltf's record.
	{
		CRegistryStore store;
		ASSERT_TRUE(load(store));
		ASSERT_TRUE(WriteSnapshot(store.Live(), projectMounts, snapshot, *projectId, olderBasis, &error))
			<< error.CStr();
		std::vector<FString> names;
		for (const SMount& mount : mounts->GetMounts())
		{
			if (mount.Name != "Engine")
			{
				names.push_back(mount.Name);
			}
		}
		CRegistryJournal journal;
		ASSERT_TRUE(journal.Open(GetJournalPath(snapshot), *projectId, store.GetRevision(), std::move(names), &error))
			<< error.CStr();
		SRegistryDelta delta = olderBox(store.Live());
		ASSERT_TRUE(journal.Append(delta, store.GetRevision() + 1u, &error)) << error.CStr();
		store.Commit(std::move(delta));
		journal.Close();
	}
	expectUpgraded(RunOnce(pool, mounts, writer), true);

	// And the start after it analyzes nothing.
	const SRun warm = RunOnce(pool, mounts, writer);
	EXPECT_EQ(warm.Counters.Analyzed, 0u);
	EXPECT_EQ(warm.Counters.ReEvaluated, 0u);
	EXPECT_EQ(warm.Dump, cold.Dump);
}

TEST(AssetRegistry, AFolderRuleEditReAnalyzesOnlyChangedStampsAndReEvaluatesOnlyItsFolder)
{
	const CServiceTree tree("Folder Edit");
	jobs::CWorkerPool pool(MakePoolDesc(4u));
	(void)WriteBothSnapshots(pool, tree);
	SOpen writer;
	writer.bWriter = true;

	// A labels edit (no setting): the folder's two textures re-evaluated, none analyzed.
	frt::test::rules::WriteFile(
		tree.FolderRules(), "FormatVersion: 1\nRules:\n  - { Match: \"*.png\", Labels: [ Листя ] }\n");
	const SRun labels = RunOnce(pool, tree.Project(), writer);
	EXPECT_EQ(labels.Counters.Analyzed, 0u);
	EXPECT_EQ(labels.Counters.Hashed, 0u);
	EXPECT_EQ(labels.Counters.ReEvaluated, 2u) << "only the records in the folder's interval";

	// A settings edit: since M8 every texture setting is Analyze-relevant (decision 25), so the folder's two textures are
	// analyzed again (in M3 a ColorSpace edit only re-evaluated them).
	frt::test::rules::WriteFile(
		tree.FolderRules(),
		"FormatVersion: 1\nRules:\n  - { Match: \"*.png\", For: Texture, Settings: { ColorSpace: Linear } }\n");
	const SRun colorSpace = RunOnce(pool, tree.Project(), writer);
	EXPECT_EQ(colorSpace.Counters.Analyzed, 2u) << "exactly the folder's two textures";
	EXPECT_EQ(colorSpace.Counters.Hashed, 0u);

	// An importer switch changes the AnalyzeStamp: exactly those two PNGs analyzed again, now frt.Raw.
	frt::test::rules::WriteFile(
		tree.FolderRules(), "FormatVersion: 1\nRules:\n  - { Match: \"*.png\", Importer: Raw }\n");
	std::unique_ptr<CAssetRegistry> registry = Open(pool, tree.Project(), writer);
	EXPECT_EQ(registry->GetCounters().Analyzed, 2u);
	EXPECT_EQ(registry->GetCounters().ReEvaluated, 0u);
	EXPECT_EQ(
		TypeOf(registry->Live(), FString::Format("/Project/{}/Лист.png", Foliage)), reflect::core_types::Get().Raw);
	EXPECT_EQ(TypeOf(registry->Live(), "/Project/Environment/Дерева/Дуб.png"), reflect::core_types::Get().Texture);
	const SRun raw = Close(registry);
	EXPECT_EQ(raw.Dump, FreshDump(pool, tree.Project()));

	// The folder file removed offline: a change too (absent = 0), back to textures.
	std::error_code ec;
	std::filesystem::remove(tree.FolderRules(), ec);
	const SRun removed = RunOnce(pool, tree.Project(), writer);
	EXPECT_EQ(removed.Counters.Analyzed, 2u);
	EXPECT_EQ(removed.Dump, FreshDump(pool, tree.Project()));
}


namespace
{
// A glTF with a mesh and a material (sub-entries the Types filter can leave out) beside the tree's Box.
void WriteCube (const CServiceTree& Tree)
{
	Tree.WriteProjectContent(
		"Models/Куб/Куб.gltf",
		"{\"asset\":{\"version\":\"2.0\"},\"buffers\":[{\"uri\":\"Куб.bin\",\"byteLength\":4}],"
		"\"meshes\":[{\"name\":\"Сітка\",\"primitives\":[]}],\"materials\":[{\"name\":\"Метал\"}]}");
	Tree.WriteProjectContent("Models/Куб/Куб.bin", "abcd");
}

constexpr FStringLiteral CubeMesh = "/Project/Models/Куб/Куб.gltf#mesh:Сітка";
constexpr FStringLiteral CubeMaterial = "/Project/Models/Куб/Куб.gltf#material:Метал";

// The severity every REF007 of View has (the legacy material's reference); nullopt when there is none or they differ.
std::optional<ESeverity> Ref007Severity (const CRegistryView& View)
{
	const std::vector<SDiagnostic> found = ProblemsOf(View, Ref007);
	if (found.empty()
		|| std::any_of(
			found.begin(), found.end(),
			[&] (const SDiagnostic& Diagnostic) { return Diagnostic.Severity != found[0].Severity; }))
	{
		return std::nullopt;
	}
	return found[0].Severity;
}


// The Types and Validation edits both filter tests make, in order: (rule file, its text or none, the mesh then
// registered, REF007's severity then, files analyzed again).
struct SFilterStep
{
	const char* Name;
	FStringView Folder;
	std::optional<FStringView> Rules;
	bool bMesh;
	ESeverity Ref007;
	uint64 Analyzed;
};


constexpr FStringView ModelsFolder = "Models";
constexpr FStringView MaterialsFolder = "Materials";

// Each edit analyzes the scope's records again: Models holds Box and Куб, Materials one legacy material.
const SFilterStep FilterSteps[] = {
	{
		"a Types exclude of a sub-asset type", ModelsFolder, "FormatVersion: 1\nTypes: { Exclude: [ frt.Mesh ] }\n",
		false, ESeverity::Info, 2u
	},
	{ "the exclude lifted", ModelsFolder, std::nullopt, true, ESeverity::Info, 2u },
	{
		"a Types include without the type", ModelsFolder,
		"FormatVersion: 1\nTypes: { Include: [ frt.Model, frt.Material ] }\n", false, ESeverity::Info, 2u
	},
	{ "the include removed", ModelsFolder, std::nullopt, true, ESeverity::Info, 2u },
	{
		"a Validation override of an Analyze problem", MaterialsFolder,
		"FormatVersion: 1\nValidation: { REF007: Warning }\n", true, ESeverity::Warning, 1u
	},
	{ "the override removed", MaterialsFolder, std::nullopt, true, ESeverity::Info, 1u },
};

void ApplyFilterStep (const CServiceTree& Tree, const SFilterStep& Step)
{
	const std::filesystem::path file = Tree.ProjectContent(Step.Folder) / "Assets.yml";
	if (Step.Rules.has_value())
	{
		frt::test::rules::WriteFile(file, *Step.Rules);
	}
	else
	{
		std::error_code ec;
		std::filesystem::remove(file, ec);
	}
}
}


TEST(AssetRegistry, TypesAndValidationEditsReachTheSubEntriesAndProblemsOfStoredRecordsAtARestart)
{
	const CServiceTree tree("Filters Offline");
	WriteCube(tree);
	jobs::CWorkerPool pool(MakePoolDesc(4u));
	(void)WriteBothSnapshots(pool, tree);
	SOpen writer;
	writer.bWriter = true;
	for (const SFilterStep& step : FilterSteps)
	{
		ApplyFilterStep(tree, step);
		std::unique_ptr<CAssetRegistry> registry = Open(pool, tree.Project(), writer);
		const CRegistryView& view = registry->Live();
		EXPECT_EQ(view.FindByPath(CubeMesh).has_value(), step.bMesh) << step.Name;
		EXPECT_TRUE(view.FindByPath(CubeMaterial).has_value()) << step.Name;
		EXPECT_EQ(Ref007Severity(view), std::optional<ESeverity>(step.Ref007)) << step.Name;
		EXPECT_EQ(registry->GetCounters().Analyzed, step.Analyzed) << step.Name;
		const SRun run = Close(registry);
		EXPECT_EQ(run.Dump, FreshDump(pool, tree.Project())) << step.Name;
		// The restart after it has nothing left to do.
		EXPECT_EQ(RunOnce(pool, tree.Project(), writer).Counters.Analyzed, 0u) << step.Name;
	}
}

TEST(AssetRegistry, TypesAndValidationEditsReachTheSubEntriesAndProblemsOfStoredRecordsThroughTheWatcher)
{
	const CServiceTree tree("Filters Watched");
	WriteCube(tree);
	jobs::CWorkerPool pool(MakePoolDesc(4u));
	jobs::CWorkerPool freshPool(MakePoolDesc(2u));   // the fresh scans, apart from the watched registry's work
	SFileWatcherSettings settings;
	settings.SettleMs = 50u;
	CFileWatcherService watcher(settings);
	const std::shared_ptr<const CMountTable> mounts = tree.Project();
	for (const SMount& mount : mounts->GetMounts())
	{
		watcher.AddMount(mount.ContentDir);
		watcher.AddMount(mount.RulesFile.parent_path());
	}
	SOpen writer;
	writer.bWriter = true;
	writer.bLoadSnapshots = false;
	writer.Watcher = &watcher;
	std::unique_ptr<CAssetRegistry> registry = Open(pool, mounts, writer);
	for (const SFilterStep& step : FilterSteps)
	{
		const uint64 analyzed = registry->GetCounters().Analyzed;
		ApplyFilterStep(tree, step);
		ASSERT_TRUE(registry->Flush(30.0)) << step.Name;
		const CRegistryView& view = registry->Live();
		EXPECT_EQ(view.FindByPath(CubeMesh).has_value(), step.bMesh) << step.Name;
		EXPECT_EQ(Ref007Severity(view), std::optional<ESeverity>(step.Ref007)) << step.Name;
		EXPECT_EQ(registry->GetCounters().Analyzed - analyzed, step.Analyzed) << step.Name;
		EXPECT_EQ(DumpOf(view), FreshDump(freshPool, tree.Project())) << step.Name;
	}
	// The writer's Rules.cache (written on a worker after each rule edit, coalesced) holds the newest listing once it
	// shut down.
	SRulesListing expected = registry->GetRules().GetListing();
	for (SRuleFileListing& file : expected.Files)
	{
		file.Diagnostics.clear();   // not stored
	}
	(void)Close(registry);
	const std::optional<SRulesListing> listing = ReadRulesCache(GetRulesCachePath(tree.Tree.ProjectDir()));
	ASSERT_TRUE(listing.has_value());
	EXPECT_TRUE(*listing == expected) << FormatRulesCache(*listing).CStr() << "\n---\n"
		<< FormatRulesCache(expected).CStr();
}

TEST(AssetRegistry, AFileInAnotherFolderGetsItsRule002WhenNoRecordNamesItAsACompanionAndLosesItWhenOneDoes)
{
	const CServiceTree tree("Companions Elsewhere");
	tree.WriteProjectContent("Models/Буфери/Спільний.bin", "abcd");
	const auto writeModel = [&] (bool bNamesBuffer)
	{
		tree.WriteProjectContent(
			"Models/Кулі/Куля.gltf",
			bNamesBuffer
				? FStringView(
					"{\"asset\":{\"version\":\"2.0\"},\"buffers\":[{\"uri\":\"../Буфери/Спільний.bin\",\"byteLength\":4}]}")
				: FStringView("{\"asset\":{\"version\":\"2.0\"}}"));
	};
	const auto rule002At = [] (const CRegistryView& View, FStringView Folder)
	{
		const std::vector<SDiagnostic> found = ProblemsOf(View, Rule002);
		return std::count_if(
			found.begin(), found.end(), [&] (const SDiagnostic& Diagnostic) { return Diagnostic.Subject == Folder; });
	};
	constexpr FStringView buffers = "/Project/Models/Буфери";
	const FString model[] = { "/Project/Models/Кулі/Куля.gltf" };
	writeModel(true);
	jobs::CWorkerPool pool(MakePoolDesc(4u));
	jobs::CWorkerPool freshPool(MakePoolDesc(2u));
	SOpen reader;
	reader.bLoadSnapshots = false;
	std::unique_ptr<CAssetRegistry> registry = Open(pool, tree.Project(), reader);
	EXPECT_EQ(rule002At(registry->Live(), buffers), 0) << "a companion is claimed";

	// The model no longer names the buffer: only the model's folder is scanned, and the buffer's folder gets its RULE002.
	writeModel(false);
	ASSERT_TRUE(registry->ScanPathsSynchronous(model, 30.0));
	EXPECT_EQ(rule002At(registry->Live(), buffers), 1);
	EXPECT_EQ(DumpOf(registry->Live()), FreshDump(freshPool, tree.Project()));

	// And names it again: the RULE002 goes.
	writeModel(true);
	ASSERT_TRUE(registry->ScanPathsSynchronous(model, 30.0));
	EXPECT_EQ(rule002At(registry->Live(), buffers), 0);
	EXPECT_EQ(DumpOf(registry->Live()), FreshDump(freshPool, tree.Project()));
	(void)Close(registry);
}

TEST(AssetRegistry, PluginRulesReachOnlyThePluginAndProjectRulesOnlyTheProject)
{
	const CServiceTree tree("Plugin Rules");
	tree.WriteProjectRules(
		FString(ProjectRulesText) + "Rules:\n  - { Match: \"**/*.png\", Labels: [ ProjectLabel ] }\n");
	jobs::CWorkerPool pool(MakePoolDesc(4u));
	std::unique_ptr<CAssetRegistry> registry = Open(pool, tree.Project());
	const CRegistryView& view = registry->Live();
	const FString pluginTexture = FString::Format("/Plugin.{}/Textures/Значок.png", Plugin);
	EXPECT_TRUE(LabelsOf(view, pluginTexture) == (std::set<FString> { "PluginLabel" }));
	EXPECT_TRUE(LabelsOf(view, "/Project/Textures/Камінь.png") == (std::set<FString> { "ProjectLabel" }));

	// Explain shows the chains: the plugin's file and the engine fallback for the plugin's texture, never /Project's.
	std::vector<SDiagnostic> diagnostics;
	const CRulesEngine& rules = registry->GetRules();
	const std::shared_ptr<const SScanScope> pluginScope =
		rules.OpenFolderScope(FString(GetMountPathParent(pluginTexture)), diagnostics);
	const SRuleExplanation pluginExplanation = rules.Explain(*pluginScope, pluginTexture);
	ASSERT_FALSE(pluginExplanation.Chain.empty());
	for (const SRuleChainEntry& entry : pluginExplanation.Chain)
	{
		EXPECT_NE(entry.Origin.MountName, "Project") << entry.Origin.File.CStr();
	}
	const std::shared_ptr<const SScanScope> projectScope = rules.OpenFolderScope("/Project/Textures", diagnostics);
	for (const SRuleChainEntry& entry : rules.Explain(*projectScope, "/Project/Textures/Камінь.png").Chain)
	{
		EXPECT_EQ(entry.Origin.MountName.View().Find(FStringView("Plugin.")), FStringView::NotFound)
			<< entry.Origin.File.CStr();
	}
	(void)Close(registry);
}

TEST(AssetRegistry, ATornSnapshotSectionOrJournalTailCostsARescanNeverAWrongRegistry)
{
	const CServiceTree tree("Torn Files");
	jobs::CWorkerPool pool(MakePoolDesc(4u));
	const SRun first = WriteBothSnapshots(pool, tree);
	const std::filesystem::path snapshot = GetRegistrySnapshotPath(tree.Tree.ProjectDir());
	const std::filesystem::path journal = GetJournalPath(snapshot);

	// A run that commits changes and leaves them in the journal alone (no exit snapshot, as after a crash).
	tree.WriteProjectPng("Textures/Трава.png", 8u);
	tree.WriteProjectPng("Textures/Нова.png");
	SOpen crash;
	crash.bWriter = true;
	crash.bSnapshotAtShutDown = false;
	(void)RunOnce(pool, tree.Project(), crash);
	const SJournalContents contents = ReadJournal(journal, false);
	ASSERT_TRUE(contents.bHeaderValid) << contents.Message.CStr();
	EXPECT_GT(contents.ValidBytes, uint64(JournalHeaderBytes)) << "the commits are in the journal";
	const FString expected = FreshDump(pool, tree.Project());

	// The journal replays: a warm start with nothing to analyze.
	SOpen reader;
	const SRun replayed = RunOnce(pool, tree.Project(), reader);
	EXPECT_EQ(replayed.Dump, expected);
	EXPECT_EQ(replayed.Counters.Analyzed, 0u);
	const SSnapshotFileReport* report = FindReport(replayed, "AssetRegistry.snapshot");
	ASSERT_NE(report, nullptr);
	EXPECT_TRUE(report->bJournalUsed) << report->JournalMessage.CStr();

	// A torn tail (half a frame appended) is dropped; the rest replays.
	{
		std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(journal);
		ASSERT_TRUE(bytes.has_value());
		bytes->insert(bytes->end(), { 0x10u, 0x00u, 0x00u, 0x00u, 0x01u, 0x02u });
		ASSERT_TRUE(platform::WriteFileBytes(journal, *bytes));
	}
	const SRun torn = RunOnce(pool, tree.Project(), reader);
	EXPECT_EQ(torn.Dump, expected);
	report = FindReport(torn, "AssetRegistry.snapshot");
	ASSERT_NE(report, nullptr);
	EXPECT_TRUE(report->bJournalTornTail);

	// A damaged section (bytes flipped in the middle of the file): dropped alone or the file rejected; the scan and
	// Analyze rebuild what it held.
	{
		std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(snapshot);
		ASSERT_TRUE(bytes.has_value() && bytes->size() > 256u);
		for (size_t i = bytes->size() / 2u; i < bytes->size() / 2u + 16u; ++i)
		{
			(*bytes)[i] ^= 0x5Au;
		}
		ASSERT_TRUE(platform::WriteFileBytes(snapshot, *bytes));
	}
	const SRun damaged = RunOnce(pool, tree.Project(), reader);
	EXPECT_EQ(damaged.Dump, expected);
	report = FindReport(damaged, "AssetRegistry.snapshot");
	ASSERT_NE(report, nullptr);
	EXPECT_TRUE(
		!report->DroppedSections.empty() || !report->DroppedTypeTables.empty()
		|| report->State == ESnapshotFileState::Rejected)
		<< report->Message.CStr();
	(void)first;

	// One bad section of Analyze outputs (DEPS: edges and companions) costs only the records that had them: they are
	// flagged StaleTags at load and analyzed again, nothing else.
	SOpen writer;
	writer.bWriter = true;
	(void)RunOnce(pool, tree.Project(), writer);
	{
		std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(snapshot);
		ASSERT_TRUE(bytes.has_value() && bytes->size() > SnapshotHeaderBytes);
		uint32 sections = 0u;
		std::memcpy(&sections, bytes->data() + 12u, sizeof(sections));
		bool bFlipped = false;
		for (uint32 i = 0u; i < sections; ++i)
		{
			const uint8* entry = bytes->data() + SnapshotHeaderBytes + i * SnapshotSectionEntryBytes;
			uint32 id = 0u;
			uint64 offset = 0u;
			uint64 size = 0u;
			std::memcpy(&id, entry, sizeof(id));
			std::memcpy(&offset, entry + 8u, sizeof(offset));
			std::memcpy(&size, entry + 16u, sizeof(size));
			if (id == static_cast<uint32>(ESnapshotSection::Deps) && size > 0u)
			{
				(*bytes)[offset + size / 2u] ^= 0xA5u;
				bFlipped = true;
			}
		}
		ASSERT_TRUE(bFlipped);
		ASSERT_TRUE(platform::WriteFileBytes(snapshot, *bytes));
	}
	const SRun stale = RunOnce(pool, tree.Project(), reader);
	EXPECT_EQ(stale.Dump, expected);
	report = FindReport(stale, "AssetRegistry.snapshot");
	ASSERT_NE(report, nullptr);
	EXPECT_EQ(report->State, ESnapshotFileState::Loaded) << report->Message.CStr();
	EXPECT_NE(
		std::find(report->DroppedSections.begin(), report->DroppedSections.end(), ESnapshotSection::Deps),
		report->DroppedSections.end());
	EXPECT_GT(report->StaleRecords, 0u);
	EXPECT_EQ(stale.Counters.Analyzed, report->StaleRecords) << "exactly the records that lost their edges";
}

// A selection of many folders that was moved, or a checkout: a pass for each would take minutes. Those nearest to each other are
// scanned together, and what is beside them is not read.
TEST(AssetRegistry, ManyFoldersThatWaitForAScanGetFewAndTheTablesOfAFreshOne)
{
	const CServiceTree tree("Many Folders");
	constexpr uint32 kFolders = 200u;
	const auto fileOf = [] (const char* Root, uint32 I) { return FString::Format("{}/Набір {}/Колір.png", Root, I); };
	for (uint32 i = 0u; i < kFolders; ++i)
	{
		tree.WriteProjectPng(fileOf("Скани", i));
	}
	jobs::CWorkerPool pool(MakePoolDesc(4u));
	SOpen reader;
	reader.bLoadSnapshots = false;
	std::unique_ptr<CAssetRegistry> registry = Open(pool, tree.Project(), reader);
	const RegistryCloser_T closer(registry);

	std::vector<FString> paths;
	std::error_code ec;
	std::filesystem::create_directories(tree.ProjectContent("Архів"), ec);
	FString error;
	for (uint32 i = 0u; i < kFolders; ++i)
	{
		// Waits for who has a file in it open, as a virus scanner has one that was just written.
		ASSERT_TRUE(platform::MoveFolderNoReplace(
			tree.ProjectContent(FString::Format("Скани/Набір {}", i)),
			tree.ProjectContent(FString::Format("Архів/Набір {}", i)), &error))
			<< i << ": " << error.CStr();
		paths.push_back("/Project/" + fileOf("Скани", i));
		paths.push_back("/Project/" + fileOf("Архів", i));
	}
	const SAssetRegistryCounters before = registry->GetCounters();
	ASSERT_TRUE(registry->ScanPathsSynchronous(paths, 60.0));
	EXPECT_EQ(registry->GetCounters().Passes - before.Passes, 2u) << "one of each parent";
	EXPECT_EQ(registry->GetCounters().Scanned - before.Scanned, uint64(kFolders)) << "nothing of the other folders";
	for (const FString& path : paths)
	{
		EXPECT_EQ(registry->Live().FindByPath(path).has_value(), path.StartsWith("/Project/Архів/")) << path.CStr();
	}
	const FString dump = Close(registry).Dump;
	jobs::CWorkerPool freshPool(MakePoolDesc(2u));
	EXPECT_EQ(dump, FreshDump(freshPool, tree.Project()));
}

// Mounts are found by their names in every case, and paths compare exactly.
TEST(AssetRegistry, FoldersOfAMountNamedInAnotherCaseAreScannedAsTheMountsOwn)
{
	const CServiceTree tree("Mount Case");
	jobs::CWorkerPool pool(MakePoolDesc(4u));
	SOpen reader;
	reader.bLoadSnapshots = false;
	std::unique_ptr<CAssetRegistry> registry = Open(pool, tree.Project(), reader);
	std::vector<FString> paths;
	for (uint32 i = 0u; i < 20u; ++i)
	{
		const FString folder = FString::Format("Нові {}", i);
		tree.WriteProjectPng(folder + "/Колір.png");
		paths.push_back((i % 2u == 0u ? "/project/" : "/Project/") + folder);
	}
	ASSERT_TRUE(registry->ScanPathsSynchronous(paths, 60.0));
	for (uint32 i = 0u; i < 20u; ++i)
	{
		EXPECT_TRUE(registry->Live().FindByPath(FString::Format("/Project/Нові {}/Колір.png", i)).has_value()) << i;
	}
	// A file that is gone, too: its folder is scanned, which the registry finds by the file's record.
	std::error_code ec;
	std::filesystem::remove(tree.ProjectContent("Нові 0/Колір.png"), ec);
	const std::vector<FString> gone = { "/project/Нові 0/Колір.png" };
	ASSERT_TRUE(registry->ScanPathsSynchronous(gone, 60.0));
	EXPECT_FALSE(registry->Live().FindByPath("/Project/Нові 0/Колір.png").has_value());
	const FString dump = Close(registry).Dump;
	jobs::CWorkerPool freshPool(MakePoolDesc(2u));
	EXPECT_EQ(dump, FreshDump(freshPool, tree.Project()));
}

TEST(AssetRegistry, AWatcherSequenceEndsInTheDumpOfAFreshScan)
{
	const CServiceTree tree("Watcher Sequence");
	jobs::CWorkerPool pool(MakePoolDesc(4u));
	SFileWatcherSettings settings;
	settings.SettleMs = 50u;
	settings.RemoveGraceMs = 100u;
	settings.VcsSettleMs = 200u;
	CFileWatcherService watcher(settings);
	{
		const std::shared_ptr<const CMountTable> mounts = tree.Project();
		for (const SMount& mount : mounts->GetMounts())
		{
			watcher.AddMount(mount.ContentDir);
			watcher.AddMount(mount.RulesFile.parent_path());
		}
	}
	SOpen writer;
	writer.bWriter = true;
	writer.Watcher = &watcher;
	std::unique_ptr<CAssetRegistry> registry = Open(pool, tree.Project(), writer);
	uint32 notifications = 0u;
	const SDelegateHandle handle = registry->OnAssetsChanged().Add([&] (const SAssetChangeSet&) { ++notifications; });
	const RegistryCloser_T closer(registry);
	const auto settle = [&] (const char* Step) { ASSERT_TRUE(registry->Flush(30.0)) << Step; };

	tree.WriteProjectPng("Textures/Нова.png");   // create
	settle("create");
	EXPECT_EQ(TypeOf(registry->Live(), "/Project/Textures/Нова.png"), reflect::core_types::Get().Texture);
	tree.WriteProjectPng("Textures/Камінь.png", 16u);   // modify
	settle("modify");
	FString error;
	ASSERT_TRUE(platform::MoveFileNoReplace(   // rename
		tree.ProjectContent("Textures/Трава.png"), tree.ProjectContent("Textures/Трава2.png"), &error))
		<< error.CStr();
	settle("rename");
	EXPECT_FALSE(registry->Live().FindByPath("/Project/Textures/Трава.png").has_value());
	ASSERT_TRUE(platform::MoveFolderNoReplace(   // folder move
		tree.ProjectContent("Environment/Дерева"), tree.ProjectContent(FString::Format("{}/Дерева", Foliage)), &error))
		<< error.CStr();
	settle("folder move");
	for (uint32 i = 0u; i < 300u; ++i)   // a VCS-sized burst
	{
		tree.WriteProjectPng(FString::Format("Пакет/Файл_{:03}.png", i));
	}
	settle("burst");
	const uint64 analyzed = registry->GetCounters().Analyzed;
	frt::test::rules::WriteFile(
		tree.FolderRules(),                                                           // a folder rule that changes no stamp (a label;
		"FormatVersion: 1\nRules:\n  - { Match: \"*.png\", Labels: [ Листя ] }\n");   // since M8 a texture setting would)
	settle("folder settings");
	EXPECT_EQ(registry->GetCounters().Analyzed, analyzed);
	frt::test::rules::WriteFile(
		tree.FolderRules(), "FormatVersion: 1\nRules:\n  - { Match: \"*.png\", Importer: Raw }\n");   // one that does
	settle("folder rule");
	// "*.png" floats (gitignore): the folder's two PNGs and the one in the subfolder moved into it, nothing else.
	EXPECT_EQ(registry->GetCounters().Analyzed - analyzed, 3u);
	EXPECT_EQ(
		TypeOf(registry->Live(), FString::Format("/Project/{}/Дерева/Дуб.png", Foliage)),
		reflect::core_types::Get().Raw);
	EXPECT_EQ(
		TypeOf(registry->Live(), FString::Format("/Project/{}/Кора.png", Foliage)), reflect::core_types::Get().Raw);
	tree.WriteProjectRules("FormatVersion: 1\nScan:\n  Quiet: [ \"license.txt\" ]\n  Exclude: [ \"Notes/**\" ]\n");   // a mount rule (membership)
	settle("mount rule");

	EXPECT_GT(notifications, 0u);
	registry->OnAssetsChanged().Remove(handle);
	const SRun live = Close(registry);
	EXPECT_EQ(live.Dump, FreshDump(pool, tree.Project()));
	EXPECT_EQ(live.Dump.View().Find(FStringView("нотатки")), FStringView::NotFound) << "excluded by the mount rule";
	EXPECT_NE(live.Dump.View().Find(FStringView("Файл_299.png")), FStringView::NotFound);
}

TEST(AssetRegistry, AProcessWithoutTheWriterLockWritesNothing)
{
	const CServiceTree tree("No Lock");
	jobs::CWorkerPool pool(MakePoolDesc(4u));
	// Another process's lock (taken here): the host would not set bWriter.
	FString owner;
	std::optional<platform::CExclusiveFileLock> lock = TryTakeOwnerLock(tree.Tree.ProjectDir(), &owner);
	ASSERT_TRUE(lock.has_value());
	const std::set<FString> before = ListFiles(tree.Tree.ProjectDir() / "Local");
	EXPECT_TRUE(before == (std::set<FString> { "Assets/Owner.lock" }));

	SFileWatcherSettings settings;
	CFileWatcherService watcher(settings);
	SOpen reader;
	reader.Watcher = &watcher;
	std::unique_ptr<CAssetRegistry> registry = Open(pool, tree.Project(), reader);
	EXPECT_FALSE(registry->IsWriter());
	tree.WriteProjectPng("Textures/Нова.png");
	const FString added[] = { "/Project/Textures/Нова.png" };
	ASSERT_TRUE(registry->ScanPathsSynchronous(added, 30.0));
	EXPECT_FALSE(registry->WriteSnapshotNow());
	(void)Close(registry);

	EXPECT_TRUE(ListFiles(tree.Tree.ProjectDir() / "Local") == before);
	std::error_code ec;
	EXPECT_FALSE(std::filesystem::exists(tree.Tree.EngineDir() / "Local", ec));
	EXPECT_EQ(ListFiles(tree.Tree.ProjectContent()).count("Textures/Нова.png"), 1u);
	for (const FString& file : ListFiles(tree.Tree.ProjectContent()))
	{
		EXPECT_FALSE(file.View().Contains(FStringView(".frt-fence"))) << file.CStr();
	}
}

TEST(AssetRegistry, ValidationSeveritiesReachTheScanAndUnclaimedProblemsUnderTheirFolderOnly)
{
	const CServiceTree tree("Validation");
	frt::test::rules::WriteFile(
		tree.ProjectContent("Notes/Assets.yml"), "FormatVersion: 1\nValidation: { PATH003: Error, RULE002: Info }\n");
	// PATH003: a relative path over 180 bytes, under Notes and outside it.
	FString longName;
	for (uint32 i = 0u; i < 18u; ++i)
	{
		longName += "Довга";   // 2 UTF-8 bytes a letter: over 180 bytes, short of MAX_PATH in UTF-16
	}
	longName += ".txt";
	tree.WriteProjectContent(FString::Format("Notes/{}", longName), "x");
	tree.WriteProjectContent(FString::Format("Other/{}", longName), "x");
	jobs::CWorkerPool pool(MakePoolDesc(4u));
	std::unique_ptr<CAssetRegistry> registry = Open(pool, tree.Project());
	const CRegistryView& view = registry->Live();
	for (const SDiagnostic& diagnostic : ProblemsOf(view, Path003))
	{
		const bool bNotes = diagnostic.Subject.StartsWith("/Project/Notes/");
		EXPECT_EQ(diagnostic.Severity, bNotes ? ESeverity::Error : ESeverity::Warning) << diagnostic.Subject.CStr();
	}
	EXPECT_EQ(ProblemsOf(view, Path003).size(), 2u);
	const std::vector<SDiagnostic> rule002 = ProblemsOf(view, Rule002);
	ASSERT_EQ(rule002.size(), 2u) << DescribeDiagnostics(rule002).CStr();
	for (const SDiagnostic& diagnostic : rule002)
	{
		EXPECT_EQ(diagnostic.Severity, diagnostic.Subject == "/Project/Notes" ? ESeverity::Info : ESeverity::Warning)
			<< diagnostic.Subject.CStr();
	}
	(void)Close(registry);
}

TEST(AssetRegistry, ExistsIsUnknownUntilTheInitialScanAndTheChangeSetSaysItCompleted)
{
	const CServiceTree tree("Exists");
	jobs::CWorkerPool pool(MakePoolDesc(4u));
	SAssetRegistryDesc desc;
	desc.Mounts = tree.Project();
	desc.Pool = &pool;
	CAssetRegistry registry(std::move(desc));
	const SAssetId rock { MakeProvisionalGuid("/Project/Textures/Камінь.png"), 0u };
	EXPECT_EQ(registry.Exists(rock), EExists::Unknown);
	bool bCompleted = false;
	const SDelegateHandle handle = registry.OnAssetsChanged().Add([&] (const SAssetChangeSet& Changes)
	{
		bCompleted = bCompleted || Changes.bScanCompleted;
	});
	registry.Start();
	EXPECT_EQ(registry.Exists(rock), EExists::Unknown);
	EXPECT_EQ(registry.GetScanState() == EScanState::Ready, false);
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	EXPECT_TRUE(bCompleted);
	EXPECT_EQ(registry.Exists(rock), EExists::Yes);
	EXPECT_EQ(registry.Exists(SAssetId { MakeProvisionalGuid("/Project/Textures/Немає.png"), 0u }), EExists::No);
	const SInitialScanReport& report = registry.GetInitialScanReport();
	EXPECT_TRUE(report.bComplete);
	EXPECT_EQ(report.Records, registry.Live().GetRecordCount());
	registry.OnAssetsChanged().Remove(handle);
	registry.ShutDown();
}

TEST(AssetRegistry, AFileThatKeepsChangingIsCommittedAnalyzeFailedAfterItsRetriesSoTheInitialScanEnds)
{
	const CServiceTree tree("Keeps Changing");
	jobs::CWorkerPool pool(MakePoolDesc(4u));
	(void)WriteBothSnapshots(pool, tree);
	constexpr FStringView path = "/Project/Textures/Трава.png";
	tree.WriteProjectPng("Textures/Трава.png", 8u);   // the one file the warm start analyzes
	SAssetRegistryDesc desc;
	desc.Mounts = tree.Project();
	desc.Pool = &pool;
	desc.RetryDelayMs = 50u;
	const uint32 retries = desc.SourceChangedRetries;
	CAssetRegistry registry(std::move(desc));
	SAssetRegistryTestAccess::SetSourceChanged(registry, path);
	const uint64 start = platform::ReadTimestamp();
	registry.Start();
	// The hosts' wait before BuildWorld has no timeout: it must end by itself.
	ASSERT_TRUE(registry.WaitForInitialScan(60.0)) << "the initial scan never completed";
	const double milliseconds = platform::TimestampToMilliseconds(platform::ReadTimestamp() - start);
	EXPECT_EQ(registry.GetCounters().Analyzed, retries + 1u) << "the first attempt and its retries, nothing else";
	EXPECT_GE(milliseconds, retries * 50.0) << "each retry waits for the settle window";
	const std::optional<SStoredFile> stored = FindStoredFile(registry.Live(), path);
	ASSERT_TRUE(stored.has_value() && stored->Record.IsValid());
	EXPECT_EQ(stored->ImportStatus, EImportStatus::AnalyzeFailed);
	bool bProblem = false;
	registry.Live().ForEachProblem([&] (FStringView Subject, EProblemSource Source, const SDiagnostic& Diagnostic)
	{
		bProblem = bProblem
			|| (Subject == path && Source == EProblemSource::Analyze && Diagnostic.Code == 0u
				&& Diagnostic.Severity == ESeverity::Error && Diagnostic.Message.Contains("kept changing"));
	});
	EXPECT_TRUE(bProblem) << "a code-0 error says why";
	registry.ShutDown();
}


namespace
{
// The registry's Scan problems on Subject whose message contains Text, with error severity.
uint32 CountScanErrors (const CRegistryView& View, FStringView Subject, FStringView Text)
{
	uint32 found = 0u;
	View.ForEachProblem([&] (FStringView ProblemSubject, EProblemSource Source, const SDiagnostic& Diagnostic)
	{
		const FStringView subject = Diagnostic.Subject.IsEmpty() ? ProblemSubject : Diagnostic.Subject.View();
		found += subject == Subject && Source == EProblemSource::Scan && Diagnostic.Severity == ESeverity::Error
				&& Diagnostic.Message.Contains(Text)
			? 1u
			: 0u;
	});
	return found;
}
}


// A meta that changes while it is read (git or an editor writing it) leaves its file out of the conversion, rather than
// committing a record made without it (a provisional id, no pin). The pass reads it again after the settle window,
// SourceChangedRetries times, and then reports an error on the meta; the next read takes the meta's GUID and clears it.
TEST(AssetRegistry, AFileWhoseMetaKeepsChangingWhileReadIsNeverCommittedWithoutItAndIsAnErrorOnIt)
{
	const CServiceTree tree("Meta Changing");
	constexpr FStringView path = "/Project/Textures/Трава.png";
	const FString metaPath = FString(path) + ".meta";
	constexpr FStringLiteral guidText = "5d1e7a3b9c0f42d68e1a2b3c4d5e6f70";
	tree.WriteProjectContent("Textures/Трава.png.meta", FString::Format("FormatVersion: 1\nGuid: {}\n", guidText));
	const std::optional<SGuid> guid = SGuid::Parse(guidText);
	ASSERT_TRUE(guid.has_value());
	jobs::CWorkerPool pool(MakePoolDesc(2u));
	const auto makeDesc = [&]
	{
		SAssetRegistryDesc desc;
		desc.Mounts = tree.Project();
		desc.Pool = &pool;
		desc.bWriter = true;
		desc.bLoadSnapshots = true;
		desc.RetryDelayMs = 50u;
		return desc;
	};
	{
		CAssetRegistry registry(makeDesc());
		SAssetRegistryTestAccess::SetSourceChanged(registry, metaPath);
		const uint64 start = platform::ReadTimestamp();
		registry.Start();
		ASSERT_TRUE(registry.WaitForInitialScan(60.0));
		const double milliseconds = platform::TimestampToMilliseconds(platform::ReadTimestamp() - start);
		const CRegistryView& view = registry.Live();
		EXPECT_FALSE(FindStoredFile(view, path).has_value()) << "nothing of the file without its meta";
		EXPECT_FALSE(FindStoredFile(view, metaPath).has_value());
		EXPECT_FALSE(view.Find(SAssetId { MakeProvisionalGuid(path), 0u }).has_value())
			<< "no provisional id for a file with a meta";
		EXPECT_TRUE(FindStoredFile(view, "/Project/Textures/Камінь.png").has_value())
			<< "the rest of the folder is committed";
		const uint32 retries = SAssetRegistryDesc {}.SourceChangedRetries;
		EXPECT_EQ(registry.GetCounters().MetasRead, retries + 1u)
			<< "the first read and its retries, in the initial scan";
		EXPECT_GE(milliseconds, retries * 50.0) << "each retry waits for the settle window";
		EXPECT_EQ(CountScanErrors(view, metaPath, "kept changing"), 1u);
		registry.ShutDown();
	}
	CAssetRegistry registry(makeDesc());
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	const std::optional<SStoredFile> stored = FindStoredFile(registry.Live(), path);
	ASSERT_TRUE(stored.has_value() && stored->Record.IsValid());
	EXPECT_EQ(stored->Guid, *guid);
	EXPECT_EQ(stored->MetaState, EMetaState::Paired);
	EXPECT_EQ(CountScanErrors(registry.Live(), metaPath, "kept changing"), 0u) << "the scan that read it cleared it";
	registry.ShutDown();
}

// A meta another process holds while the initial scan reads it (a sharing violation reads as a change) is read again
// in that scan once it is let go: a host without a watcher (validate --ci, migrate metas) registers it in this run.
TEST(AssetRegistry, AMetaHeldWhileTheInitialScanReadsItIsRegisteredInThatScan)
{
	const CServiceTree tree("Meta Held");
	constexpr FStringView path = "/Project/Textures/Трава.png";
	constexpr FStringLiteral guidText = "3f2a9c4e7b1d4e0f9a8b6c5d4e3f2a1b";
	tree.WriteProjectContent("Textures/Трава.png.meta", FString::Format("FormatVersion: 1\nGuid: {}\n", guidText));
	jobs::CWorkerPool pool(MakePoolDesc(2u));
	SAssetRegistryDesc desc;
	desc.Mounts = tree.Project();
	desc.Pool = &pool;
	desc.RetryDelayMs = 50u;
	CAssetRegistry registry(std::move(desc));
	const HANDLE held = CreateFileW(
		tree.ProjectContent("Textures/Трава.png.meta").c_str(), GENERIC_READ, 0u, nullptr, OPEN_EXISTING,
		FILE_ATTRIBUTE_NORMAL, nullptr);
	ASSERT_NE(held, INVALID_HANDLE_VALUE);
	registry.Start();
	const uint64 deadline = platform::MakeDeadline(30.0);
	while (registry.GetCounters().MetasRead == 0u && platform::ReadTimestamp() < deadline)
	{
		EXPECT_FALSE(registry.WaitForInitialScan(0.01)) << "the initial scan waits for the meta's retry";
	}
	EXPECT_EQ(registry.GetCounters().MetasRead, 1u) << "read once while it was held";
	CloseHandle(held);
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	const std::optional<SStoredFile> stored = FindStoredFile(registry.Live(), path);
	ASSERT_TRUE(stored.has_value() && stored->Record.IsValid());
	EXPECT_EQ(stored->Guid, SGuid::Parse(guidText).value_or(SGuid {}));
	EXPECT_EQ(stored->MetaState, EMetaState::Paired);
	EXPECT_EQ(registry.GetCounters().MetasRead, 2u);
	EXPECT_EQ(CountScanErrors(registry.Live(), FString(path) + ".meta", "meta"), 0u);
	registry.ShutDown();
}

// The pass reads a changing meta again by converting its folder again, against what the pass committed so far: it waits
// for every Analyze the pass asked for, or the files beside the meta whose results are still in flight (a cold scan's,
// large ones here, with no settle window) would look new again and be analyzed twice, on every retry.
TEST(AssetRegistry, AMetaReadAgainInItsScanWaitsForItsPassesAnalysesSoEachFileIsAnalyzedOnce)
{
	const CServiceTree tree("Meta Retry Waits");
	const FString metaPath = "/Project/Textures/Трава.png.meta";
	tree.WriteProjectContent("Textures/Трава.png.meta", "FormatVersion: 1\nGuid: 5d1e7a3b9c0f42d68e1a2b3c4d5e6f70\n");
	for (uint32 index = 0u; index < 4u; ++index)
	{
		std::vector<uint8> png = MakePng(64u, 64u);
		png.resize(png.size() + (32u << 20u), uint8(index));
		ASSERT_TRUE(
			platform::WriteFileBytes(tree.ProjectContent(FString::Format("Textures/Великий_{}.png", index)), png));
	}
	jobs::CWorkerPool pool(MakePoolDesc(2u));
	const auto analyzed = [&] (bool bHeld)
	{
		SAssetRegistryDesc desc;
		desc.Mounts = tree.Project();
		desc.Pool = &pool;
		desc.bLoadSnapshots = false;
		desc.bSnapshotAtShutDown = false;
		desc.RetryDelayMs = 0u;
		CAssetRegistry registry(std::move(desc));
		if (bHeld)
		{
			SAssetRegistryTestAccess::SetSourceChanged(registry, metaPath);
		}
		registry.Start();
		EXPECT_TRUE(registry.WaitForInitialScan(120.0));
		const SAssetRegistryCounters counters = registry.GetCounters();
		if (bHeld)
		{
			EXPECT_EQ(counters.MetasRead, SAssetRegistryDesc {}.SourceChangedRetries + 1u) << "every retry ran";
			EXPECT_EQ(CountScanErrors(registry.Live(), metaPath, "kept changing"), 1u);
		}
		registry.ShutDown();
		return counters.Analyzed;
	};
	const uint64 all = analyzed(false);
	EXPECT_EQ(analyzed(true), all - 1u) << "each file once, and the one whose meta kept changing never";
}

// A pass that re-evaluates every record (the mount's rule file changed) skips nothing it re-reads: a record whose meta
// is read from the file (Broken, so no copy) and changed while read goes again, and its re-read is a read, though
// nothing else about it changed since the pass's first conversion.
TEST(AssetRegistry, AMetaReadAgainInAPassThatReEvaluatesEverythingIsReadAgain)
{
	const CServiceTree tree("Meta Retry Re-evaluates");
	const FString metaPath = "/Project/Textures/Трава.png.meta";
	tree.WriteProjectContent(
		"Textures/Трава.png.meta", "FormatVersion: 1\nGuid: 5d1e7a3b9c0f42d68e1a2b3c4d5e6f70\nLabels: [ unclosed\n");
	jobs::CWorkerPool pool(MakePoolDesc(2u));
	const auto makeDesc = [&]
	{
		SAssetRegistryDesc desc;
		desc.Mounts = tree.Project();
		desc.Pool = &pool;
		desc.bWriter = true;
		desc.bLoadSnapshots = true;
		desc.RetryDelayMs = 50u;
		return desc;
	};
	{
		CAssetRegistry registry(makeDesc());
		registry.Start();
		ASSERT_TRUE(registry.WaitForInitialScan(60.0));
		ASSERT_EQ(
			FindStoredFile(registry.Live(), "/Project/Textures/Трава.png").value_or(SStoredFile {}).MetaState,
			EMetaState::Broken);
		registry.ShutDown();
	}
	tree.WriteProjectRules(FString(ProjectRulesText) + "Rules:\n  - { Match: \"Textures/**\", Labels: [ Герой ] }\n");
	CAssetRegistry registry(makeDesc());
	SAssetRegistryTestAccess::SetSourceChanged(registry, metaPath);
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	EXPECT_EQ(registry.GetCounters().MetasRead, SAssetRegistryDesc {}.SourceChangedRetries + 1u)
		<< "read again on every retry";
	EXPECT_EQ(CountScanErrors(registry.Live(), metaPath, "kept changing"), 1u) << "never dropped silently";
	registry.ShutDown();
}

// A meta that cannot be opened (no access, an I/O error, a cloud file not fetched) is no silent hole, though no event
// follows it and every scan fails alike: it is an error on the meta at once, in every host. A new file stays out
// rather than being committed without its meta; an existing record keeps what was registered of it; the scan that
// reads the meta clears the error.
TEST(AssetRegistry, AMetaThatCannotBeReadIsAnErrorOnItAndItsFileIsNeverRegisteredWithoutIt)
{
	const CServiceTree tree("Meta Unreadable");
	constexpr FStringView path = "/Project/Textures/Трава.png";
	const FString metaPath = FString(path) + ".meta";
	constexpr FStringLiteral guidText = "1c7e0a9b33d24f1e9a6b0c1d2e3f4a5b";
	tree.WriteProjectContent("Textures/Трава.png.meta", FString::Format("FormatVersion: 1\nGuid: {}\n", guidText));
	const SGuid guid = SGuid::Parse(guidText).value_or(SGuid {});
	jobs::CWorkerPool pool(MakePoolDesc(2u));
	const auto makeDesc = [&]
	{
		SAssetRegistryDesc desc;
		desc.Mounts = tree.Project();
		desc.Pool = &pool;
		desc.bWriter = true;
		desc.bLoadSnapshots = true;
		return desc;
	};
	{
		CAssetRegistry registry(makeDesc());
		SAssetRegistryTestAccess::SetMetaUnreadable(registry, metaPath);
		registry.Start();
		ASSERT_TRUE(registry.WaitForInitialScan(60.0));
		const CRegistryView& view = registry.Live();
		EXPECT_FALSE(FindStoredFile(view, path).has_value()) << "nothing of the file without its meta";
		EXPECT_FALSE(view.Find(SAssetId { MakeProvisionalGuid(path), 0u }).has_value());
		EXPECT_EQ(CountScanErrors(view, metaPath, "is not registered"), 1u);
		EXPECT_EQ(registry.GetCounters().MetasRead, 1u) << "no retry: it would fail alike";
		registry.ShutDown();
	}
	{
		CAssetRegistry registry(makeDesc());
		registry.Start();
		ASSERT_TRUE(registry.WaitForInitialScan(60.0));
		EXPECT_EQ(FindStoredFile(registry.Live(), path).value_or(SStoredFile {}).Guid, guid);
		EXPECT_EQ(CountScanErrors(registry.Live(), metaPath, "cannot read"), 0u) << "the scan that read it cleared it";
		registry.ShutDown();
	}

	// An asset whose meta changes and can then not be read keeps what was registered of it.
	const FString edited = FString::Format("FormatVersion: 1\nGuid: {}\nLabels:\n  - Трава\n", guidText);
	tree.WriteProjectContent("Textures/Трава.png.meta", edited);
	CAssetRegistry registry(makeDesc());
	SAssetRegistryTestAccess::SetMetaUnreadable(registry, metaPath);
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	const std::optional<SStoredFile> stored = FindStoredFile(registry.Live(), path);
	ASSERT_TRUE(stored.has_value() && stored->Record.IsValid());
	EXPECT_EQ(stored->Guid, guid);
	EXPECT_EQ(stored->MetaState, EMetaState::Paired);
	EXPECT_EQ(CountScanErrors(registry.Live(), metaPath, "keeps what was registered of it"), 1u);
	registry.ShutDown();
}

TEST(AssetRegistry, CompactionKeepsTheDumpAndTheJournalReplay)
{
	const CServiceTree tree("Compaction");
	// Ten models of fifty meshes, renamed every round: every re-analysis leaves fifty dead sub-entry rows behind.
	const auto writeModels = [&] (uint32 Round)
	{
		for (uint32 model = 0u; model < 10u; ++model)
		{
			FString meshes;
			for (uint32 mesh = 0u; mesh < 50u; ++mesh)
			{
				meshes.AppendFormat(
					"{}{{\"name\":\"Сітка_{}_{}\",\"primitives\":[]}}", mesh == 0u ? "" : ",", Round, mesh);
			}
			const FString text =
				FString::Format("{{\"asset\":{{\"version\":\"2.0\"}},\"meshes\":[{}]}}{:>{}}", meshes, "", Round);
			tree.WriteProjectContent(FString::Format("Models/Many/Модель_{}.gltf", model), text);
		}
	};
	writeModels(0u);
	jobs::CWorkerPool pool(MakePoolDesc(4u));
	(void)WriteBothSnapshots(pool, tree);

	SOpen writer;
	writer.bWriter = true;
	writer.bSnapshotAtShutDown = false;   // what it committed stays in the journal: the replay is checked below
	std::unique_ptr<CAssetRegistry> registry = Open(pool, tree.Project(), writer);
	const FString folder[] = { "/Project/Models/Many" };
	for (uint32 round = 1u; round <= 12u && registry->GetCounters().Compactions == 0u; ++round)
	{
		writeModels(round);
		ASSERT_TRUE(registry->ScanPathsSynchronous(folder, 60.0));
	}
	EXPECT_GT(registry->GetCounters().Compactions, 0u);
	const SRun live = Close(registry);
	const FString fresh = FreshDump(pool, tree.Project());
	EXPECT_EQ(live.Dump, fresh);
	const SRun replayed = RunOnce(pool, tree.Project());
	EXPECT_EQ(replayed.Dump, fresh);
	EXPECT_EQ(replayed.Counters.Analyzed, 0u);
}

TEST(AssetRegistry, AWriterWritesItsSnapshotAfterABatchAndWhenIdle)
{
	const CServiceTree tree("Snapshot Triggers");
	jobs::CWorkerPool pool(MakePoolDesc(4u));
	for (const bool bBatch : { true, false })
	{
		SAssetRegistryDesc desc;
		desc.Mounts = tree.Project();
		desc.Pool = &pool;
		desc.bWriter = true;
		desc.bLoadSnapshots = false;
		desc.SnapshotBatchRecords = bBatch ? 1u : 1000000u;
		desc.SnapshotIdleSeconds = bBatch ? 3600.0 : 0.0;
		CAssetRegistry registry(std::move(desc));
		registry.Start();
		ASSERT_TRUE(registry.WaitForInitialScan(60.0));
		const uint64 deadline = platform::MakeDeadline(30.0);
		while (registry.GetCounters().SnapshotsWritten == 0u && platform::ReadTimestamp() < deadline)
		{
			pool.PumpCompletions();
			registry.Pump();
			pool.WaitForCompletions(0.05);
		}
		EXPECT_GT(registry.GetCounters().SnapshotsWritten, 0u) << (bBatch ? "after a batch" : "when idle");
		registry.ShutDown();
		std::error_code ec;
		EXPECT_TRUE(std::filesystem::exists(GetRegistrySnapshotPath(tree.Tree.ProjectDir()), ec));
		std::filesystem::remove(GetRegistrySnapshotPath(tree.Tree.ProjectDir()), ec);
	}
}

TEST(AssetRegistry, APassCutShortAfterItsConversionLeavesTheNextStartEverythingToRedo)
{
	const CServiceTree tree("Cut Short");
	jobs::CWorkerPool pool(MakePoolDesc(4u));
	(void)WriteBothSnapshots(pool, tree);
	// Changed files (Analyze), a new one, and a folder rule that switches the importer (another AnalyzeStamp).
	tree.WriteProjectPng("Textures/Камінь.png", 16u);
	tree.WriteProjectPng("Textures/Трава.png", 8u);
	tree.WriteProjectPng("Textures/Нова.png");
	frt::test::rules::WriteFile(
		tree.FolderRules(), "FormatVersion: 1\nRules:\n  - { Match: \"*.png\", Importer: Raw }\n");
	{
		SAssetRegistryDesc desc;
		desc.Mounts = tree.Project();
		desc.Pool = &pool;
		desc.bWriter = true;
		desc.AnalyzeBatchFiles = 1u;
		CAssetRegistry registry(std::move(desc));
		registry.Start();
		ASSERT_TRUE(PumpFramesUntil(
			pool, registry, [&] { return registry.GetScanState() != EScanState::LoadingSnapshots; }, 60.0));
		// The first commit after the snapshots' adoption is the project's conversion; its Analyze tasks were submitted
		// in the same frame, and ShutDown cancels them before any of their completions runs (a clean exit, or a crash
		// once the journal holds the conversion).
		const uint64 adopted = registry.GetCounters().Committed;
		ASSERT_TRUE(PumpFramesUntil(pool, registry, [&] { return registry.GetCounters().Committed > adopted; }, 60.0));
		EXPECT_FALSE(registry.IsInitialScanComplete());
		registry.ShutDown();
	}
	// The next start finds every file and rule edit still to do: what the half pass persisted claims nothing it did not
	// do.
	const FString fresh = FreshDump(pool, tree.Project());
	const SRun next = RunOnce(pool, tree.Project());
	EXPECT_EQ(next.Dump, fresh);
	SOpen writer;
	writer.bWriter = true;
	std::unique_ptr<CAssetRegistry> registry = Open(pool, tree.Project(), writer);
	EXPECT_EQ(
		TypeOf(registry->Live(), FString::Format("/Project/{}/Лист.png", Foliage)), reflect::core_types::Get().Raw);
	EXPECT_EQ(TypeOf(registry->Live(), "/Project/Textures/Нова.png"), reflect::core_types::Get().Texture);
	EXPECT_EQ(Close(registry).Dump, fresh);
}

TEST(AssetRegistry, ABrokenJournalIsRestartedByTheFullWriteItTriggersAndLosesNoCommit)
{
	const CServiceTree tree("Broken Journal");
	jobs::CWorkerPool pool(MakePoolDesc(4u));
	(void)WriteBothSnapshots(pool, tree);
	SAssetRegistryDesc desc;
	desc.Mounts = tree.Project();
	desc.Pool = &pool;
	desc.bWriter = true;
	desc.bSnapshotAtShutDown = false;   // what follows the full write stays in the journal alone
	desc.SnapshotBatchRecords = 1000000u;
	desc.SnapshotIdleSeconds = 3600.0;
	CAssetRegistry registry(std::move(desc));
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	CRegistryJournal* journal = SAssetRegistryTestAccess::GetJournal(registry);
	ASSERT_NE(journal, nullptr);

	// The next append is cut short: the journal breaks and a full write starts. A second commit lands while it runs or
	// right after it, a third once the journal is back.
	SRegistryJournalTestAccess::FailNextAppendAfter(*journal, 20u);
	tree.WriteProjectPng("Textures/Нова.png");
	const FString added[] = { "/Project/Textures/Нова.png" };
	ASSERT_TRUE(registry.ScanPathsSynchronous(added, 30.0));
	tree.WriteProjectPng("Textures/Трава.png", 8u);
	const FString modified[] = { "/Project/Textures/Трава.png" };
	ASSERT_TRUE(registry.ScanPathsSynchronous(modified, 30.0));
	EXPECT_TRUE(PumpFramesUntil(
		pool, registry, [&] { return registry.GetCounters().SnapshotsWritten > 0u && !journal->IsBroken(); }, 10.0))
		<< "the full write restarts the broken journal";
	tree.WriteProjectPng("Textures/Камінь.png", 16u);
	const FString later[] = { "/Project/Textures/Камінь.png" };
	ASSERT_TRUE(registry.ScanPathsSynchronous(later, 30.0));
	EXPECT_FALSE(journal->IsBroken());
	const FString live = DumpOf(registry.Live());
	registry.ShutDown();

	// The snapshot and the restarted journal hold every commit: a warm start with nothing to analyze.
	const SRun replayed = RunOnce(pool, tree.Project());
	EXPECT_EQ(replayed.Dump, live);
	EXPECT_EQ(replayed.Dump, FreshDump(pool, tree.Project()));
	EXPECT_EQ(replayed.Counters.Analyzed, 0u);
	const SSnapshotFileReport* report = FindReport(replayed, "AssetRegistry.snapshot");
	ASSERT_NE(report, nullptr);
	EXPECT_TRUE(report->bJournalUsed) << report->JournalMessage.CStr();
	EXPECT_GT(report->JournalCommits, 0u);
}

TEST(AssetRegistry, AMountRuleEditOverManyFilesCommitsInDeltasOfBoundedSize)
{
	const CServiceTree tree("Bounded Deltas");
	for (uint32 i = 0u; i < 700u; ++i)
	{
		tree.WriteProjectPng(FString::Format("Багато/Файл_{:03}.png", i));
	}
	jobs::CWorkerPool pool(MakePoolDesc(4u));
	(void)WriteBothSnapshots(pool, tree);
	// Every texture's labels change: every record of the pass is committed again, none analyzed.
	tree.WriteProjectRules(FString(ProjectRulesText) + "Rules:\n  - { Match: \"**/*.png\", Labels: [ Усі ] }\n");
	SAssetRegistryDesc desc;
	desc.Mounts = tree.Project();
	desc.Pool = &pool;
	desc.FrameBudgetMs = 0.0;   // one delta per Pump: each change set below is one delta's
	CAssetRegistry registry(std::move(desc));
	size_t largest = 0u;
	size_t changed = 0u;
	const SDelegateHandle handle = registry.OnAssetsChanged().Add([&] (const SAssetChangeSet& Changes)
	{
		if (!Changes.bRefreshAll)
		{
			const size_t size = Changes.Added.size() + Changes.Removed.size() + Changes.Modified.size();
			largest = std::max(largest, size);
			changed += size;
		}
	});
	registry.Start();
	ASSERT_TRUE(PumpFramesUntil(pool, registry, [&] { return registry.IsInitialScanComplete(); }, 120.0));
	registry.OnAssetsChanged().Remove(handle);
	EXPECT_EQ(registry.GetCounters().Analyzed, 0u);
	EXPECT_GE(changed, 700u);
	EXPECT_LE(largest, 256u) << "a frame commits a bounded delta, never a whole pass";
	const FString dump = DumpOf(registry.Live());
	registry.ShutDown();
	EXPECT_EQ(dump, FreshDump(pool, tree.Project()));
}

TEST(AssetRegistry, AProjectWriterFencesOnlyItsOwnMounts)
{
	const CServiceTree tree("Own Fences");
	// The fence files this process's watcher would write into /Engine's roots are taken by directories there, so a
	// fence of /Engine fails as it would in a read-only engine checkout.
	for (const std::filesystem::path& root : { tree.Tree.EngineContent(), tree.Tree.EngineConfig() })
	{
		for (uint32 n = 1u; n <= 64u; ++n)
		{
			frt::test::rules::MakeDirectories(
				root / FString::Format(".frt-fence-{}-{}", platform::GetCurrentProcessId(), n).ToPath());
		}
	}
	jobs::CWorkerPool pool(MakePoolDesc(4u));
	SFileWatcherSettings settings;
	settings.SettleMs = 50u;
	CFileWatcherService watcher(settings);
	const std::shared_ptr<const CMountTable> mounts = tree.Project();
	for (const SMount& mount : mounts->GetMounts())
	{
		watcher.AddMount(mount.ContentDir);
		watcher.AddMount(mount.RulesFile.parent_path());
	}
	SOpen writer;
	writer.bWriter = true;
	writer.bLoadSnapshots = false;
	writer.Watcher = &watcher;
	std::unique_ptr<CAssetRegistry> registry = Open(pool, mounts, writer);
	tree.WriteProjectPng("Textures/Нова.png");
	EXPECT_TRUE(registry->Flush(30.0)) << "only /Project and its plugins are fenced";
	EXPECT_EQ(TypeOf(registry->Live(), "/Project/Textures/Нова.png"), reflect::core_types::Get().Texture);
	(void)Close(registry);
}

#if FRT_WITH_DEV_TOOLS
// The hooks hear of one side each, through the registry's own watcher: the sources with the paths that changed, our own
// writes among them; the content only that something settled. A source file never becomes the registry's business.
TEST(AssetRegistry, ABatchOfSourcesReachesItsHookWithItsPathsAndOneOfContentTheOther)
{
	const CServiceTree tree("Batch Hooks");
	const std::filesystem::path sources = tree.Tree.ProjectDir() / "Source";
	frt::test::rules::MakeDirectories(sources / FStringView("Гра").ToPath());
	jobs::CWorkerPool pool(MakePoolDesc(4u));
	SFileWatcherSettings settings;
	settings.SettleMs = 50u;
	CFileWatcherService watcher(settings);
	const std::shared_ptr<const CMountTable> mounts = tree.Project();
	for (const SMount& mount : mounts->GetMounts())
	{
		watcher.AddMount(mount.ContentDir);
		watcher.AddMount(mount.RulesFile.parent_path());
	}
	SOpen writer;
	writer.bWriter = true;
	writer.bLoadSnapshots = false;
	writer.Watcher = &watcher;
	std::unique_ptr<CAssetRegistry> registry = Open(pool, mounts, writer);
	EXPECT_TRUE(registry->Flush(30.0));
	const uint32 subscriptions = watcher.GetStats().Subscriptions;

	std::set<FString> heard;
	uint32 contents = 0u;
	registry->SetBatchHooks([&] (std::span<const SFileChange> Changes)
	{
		for (const SFileChange& change : Changes)
		{
			heard.insert(change.RelativePath);
		}
	}, [&] { ++contents; });
	EXPECT_EQ(watcher.GetStats().Subscriptions, subscriptions + 1u) << "the project's Source/, not the engine's";
	EXPECT_TRUE(watcher.Flush(sources, 30.0));
	heard.clear();
	const uint64 revision = registry->GetRevision();

	const FString text = "// Гра\n";
	const std::span<const uint8> bytes = text.View().AsBytes();
	const std::filesystem::path own = sources / FStringView("Гра/Своє.cpp").ToPath();
	watcher.ExpectWrite(own, bytes);
	EXPECT_TRUE(platform::WriteFileBytes(own, bytes));
	EXPECT_TRUE(platform::WriteFileBytes(sources / FStringView("Чуже.h").ToPath(), bytes));
	EXPECT_TRUE(watcher.Flush(sources, 30.0));
	EXPECT_TRUE(heard.contains(FString("Гра/Своє.cpp"))) << "a write of our own is told too";
	EXPECT_TRUE(heard.contains(FString("Чуже.h")));
	EXPECT_EQ(contents, 0u);
	EXPECT_TRUE(registry->Flush(30.0));
	EXPECT_EQ(registry->GetRevision(), revision);

	heard.clear();
	tree.WriteProjectPng("Textures/Нова.png");
	EXPECT_TRUE(registry->Flush(30.0));
	EXPECT_GE(contents, 1u);
	EXPECT_TRUE(heard.empty());

	// Nobody hears any more, and nothing is watched for nobody.
	registry->SetBatchHooks({}, {});
	EXPECT_EQ(watcher.GetStats().Subscriptions, subscriptions);
	contents = 0u;
	tree.WriteProjectPng("Textures/Ще одна.png");
	EXPECT_TRUE(platform::WriteFileBytes(sources / "Later.h", bytes));
	EXPECT_TRUE(registry->Flush(30.0));
	EXPECT_EQ(contents, 0u);
	EXPECT_TRUE(heard.empty());

	// What is set when it quiesces is dropped, and nothing is taken after it.
	registry->SetBatchHooks([&] (std::span<const SFileChange>) { heard.insert(FString("late")); }, [&] { ++contents; });
	registry->Quiesce();
	const uint32 left = watcher.GetStats().Subscriptions;
	EXPECT_LE(left, subscriptions);
	registry->SetBatchHooks([&] (std::span<const SFileChange>) { heard.insert(FString("late")); }, [&] { ++contents; });
	EXPECT_EQ(watcher.GetStats().Subscriptions, left);
	(void)Close(registry);
	EXPECT_EQ(contents, 0u);
	EXPECT_TRUE(heard.empty());
}

TEST(AssetRegistry, HooksThatWereSetBeforeTheStartHearFromTheStartOn)
{
	const CServiceTree tree("Early Hooks");
	const std::filesystem::path sources = tree.Tree.ProjectDir() / "Source";
	frt::test::rules::MakeDirectories(sources);
	jobs::CWorkerPool pool(MakePoolDesc(2u));
	SFileWatcherSettings settings;
	settings.SettleMs = 50u;
	CFileWatcherService watcher(settings);
	SAssetRegistryDesc desc;
	desc.Mounts = tree.Project();
	desc.Pool = &pool;
	desc.bLoadSnapshots = false;
	desc.Watcher = &watcher;
	auto registry = std::make_unique<CAssetRegistry>(std::move(desc));
	bool bHeard = false;
	registry->SetBatchHooks([&] (std::span<const SFileChange>) { bHeard = true; }, {});
	EXPECT_EQ(watcher.GetStats().Subscriptions, 0u) << "nothing is watched before the start";
	registry->Start();
	EXPECT_TRUE(watcher.Flush(sources, 30.0));
	bHeard = false;
	EXPECT_TRUE(platform::WriteFileBytes(sources / "Game.cpp", FStringView("// game\n").AsBytes()));
	EXPECT_TRUE(watcher.Flush(sources, 30.0));
	EXPECT_TRUE(bHeard);
	(void)Close(registry);
	EXPECT_EQ(watcher.GetStats().Subscriptions, 0u);
}

TEST(AssetRegistry, TheEnginesSourcesBelongToAProcessThatOwnsTheEngine)
{
	const CServiceTree tree("Source Folders");
	jobs::CWorkerPool pool(MakePoolDesc(2u));
	const std::filesystem::path project = tree.Tree.ProjectDir() / "Source";
	const std::filesystem::path engine = tree.Tree.EngineDir() / "Core" / "Source";
	using Dirs_D = std::vector<std::filesystem::path>;
	const auto dirsOf = [&] (const std::shared_ptr<const CMountTable>& Mounts, const SOpen& Options)
	{
		std::unique_ptr<CAssetRegistry> registry = Open(pool, Mounts, Options);
		const Dirs_D dirs = registry->GetSourceDirs();
		(void)Close(registry);
		return dirs;
	};
	SOpen options;
	options.bLoadSnapshots = false;
	options.bSnapshotAtShutDown = false;
	EXPECT_EQ(dirsOf(tree.Project(), options), Dirs_D { project });
	options.bWriter = true;
	EXPECT_EQ(dirsOf(tree.Project(), options), Dirs_D { project }) << "a project's writer uses the engine as it is";
	options.bEngineMetasWritable = true;
	EXPECT_EQ(dirsOf(tree.Project(), options), (Dirs_D { project, engine }));
	SOpen engineOnly;
	engineOnly.Owner = EAssetRegistryOwner::Engine;
	engineOnly.bLoadSnapshots = false;
	engineOnly.bSnapshotAtShutDown = false;
	EXPECT_EQ(dirsOf(tree.EngineOnly(), engineOnly), Dirs_D {});
	engineOnly.bWriter = true;
	EXPECT_EQ(dirsOf(tree.EngineOnly(), engineOnly), Dirs_D { engine });
}
#endif
