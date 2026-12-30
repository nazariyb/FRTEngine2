// The migrate framework (Assets/Meta/Migrations.h, MetaVerbs.h; design §13.2, §14.8; M7 decisions 17-20, piece M7a), in
// process over step tables a test sets (SetMigrationStepsForTest) and, for the metas step, a real registry as AssetTool
// opens one. Invariants: `migrate --all` runs every pending runnable step in the table's order and only those (a step
// the root records in full is named and not run, an unavailable one never runs), a named step runs whatever the root
// records; the parts of a step that migrates per kind are steps in that: --all runs only the ones the root lacks and lists the
// others as recorded already, the step by name runs every one; a step is recorded only once it is complete (no file left
// for a person, whatever its problems) and never by a dry run, and a step left incomplete does not stop the next, but no
// step runs or is recorded while the root's journal holds an operation that could not be finished; a dry
// run writes nothing (every file's bytes and modification time stay), previews no step after one that would write, and
// tells each step the names its earlier complete steps and parts would have recorded (a run that writes, none); a step
// this engine cannot run is refused naming its milestone (a test table's: since C9's availability commit every step of
// the engine's is planned by name, texture-colorspaces since C8 and model-materials since C9), an unknown one naming the
// steps, and a runnable step, or an available part of one, without a function is an internal error; a part-split step is
// recorded once under each available part's Recorded name, never under its own, each part that completes on its own; a
// root lacking an available step or part is MIG001 in the hosts' gate and in `validate`, while a recorded step this
// engine marks unavailable is kept and is not behind; the engine's documents entry records documents.material and
// documents.input, so a root with no material and no input file records both M7 steps (and texture-colorspaces and
// model-materials by their names), and one that records every step but documents.input is behind and gets it from
// --all; with the M7 steps made available WriteCurrentMigrations gives a root that is not behind, under that table
// and under today's ("content first, then availability"); the metas step's entry reports what MigrateMetas creates and
// leaves; what a sync brings into the record while the check-out runs is kept; --material-uses resolves against the
// working directory, refuses an empty name or a missing file, and reaches the steps' context. Each tree holds at most four
// files.
#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <system_error>
#include <vector>

#include "../Rules/RulesTestUtils.h"
#include "Assets/Vcs/RecordingVcsProvider.h"
#include "MigrationsTestUtils.h"
#include "TestCommon.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Meta/AssetCommands.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Meta/AssetWriter.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Meta/MetaVerbs.h"
#include "Assets/Meta/MigrateModels.h"
#include "Assets/Meta/Migrations.h"
#include "Assets/Meta/Validation.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Text/JsonWriter.h"

using namespace frt;
using namespace frt::assets;
using frt::test::CRecordingVcsProvider;
using frt::test::rules::CRulesTree;


namespace
{
constexpr FStringLiteral Salt = "Міграції";
constexpr FStringLiteral GuidA = "5d1e7a3b9c0f42d68e1a2b3c4d5e6f70";


// What the fake steps saw, in the order they ran.
struct SFakeRun
{
	FString Step;
	bool bDryRun = false;
	std::vector<std::filesystem::path> MaterialUses;
	std::vector<FString> DryRunRecorded;
};


std::vector<SFakeRun> FakeRuns;

SMigrateResult RecordRun (FStringView Step, const SMigrateContext& Context, bool bComplete = true)
{
	SFakeRun& run = FakeRuns.emplace_back();
	run.Step = FString(Step);
	run.bDryRun = Context.bDryRun;
	run.MaterialUses.assign(Context.MaterialUseFiles.begin(), Context.MaterialUseFiles.end());
	for (const FStringLiteral name : Context.DryRunRecorded)
	{
		run.DryRunRecorded.emplace_back(name);
	}
	SMigrateResult result;
	result.bComplete = bComplete;
	if (!bComplete)
	{
		result.Refused.push_back(FString("/Project/Needs a person.frtmat.yml"));
	}
	return result;
}

SMigrateResult RunFirst (const SMigrateContext& Context)
{
	return RecordRun("first", Context);
}

SMigrateResult RunDocs (const SMigrateContext& Context)
{
	return RecordRun("docs", Context);
}

SMigrateResult RunDone (const SMigrateContext& Context)
{
	return RecordRun("done", Context);
}

SMigrateResult RunLast (const SMigrateContext& Context)
{
	return RecordRun("last", Context);
}

SMigrateResult RunRefusing (const SMigrateContext& Context)
{
	return RecordRun("refusing", Context, false);
}

SMigrateResult RunNoMaterial (const SMigrateContext& Context)
{
	return RecordRun("no material", Context);
}

SMigrateResult RunNoInput (const SMigrateContext& Context)
{
	return RecordRun("no input", Context);
}

SMigrateResult RunNoTexture (const SMigrateContext& Context)
{
	return RecordRun("no texture", Context);
}

SMigrateResult RunNoModel (const SMigrateContext& Context)
{
	return RecordRun("no model", Context);
}

// Writes two files (a dry run: would), and is complete.
SMigrateResult RunPlans (const SMigrateContext& Context)
{
	SMigrateResult result = RecordRun("plans", Context);
	result.Changed = 2u;
	return result;
}

SMigrateResult WithProblem (SMigrateResult Result, uint32 Code, FStringView Subject)
{
	SDiagnostic& problem = Result.Problems.emplace_back();
	problem.Severity = ESeverity::Error;
	problem.Code = Code;
	problem.Subject = FString(Subject);
	problem.Message = "what the step reports";
	return Result;
}

// Says it is complete, and leaves a file whose Move the VCS refused (VCS002) for a person.
SMigrateResult RunCompleteButRefused (const SMigrateContext& Context)
{
	SMigrateResult result =
		WithProblem(RecordRun("complete but refused", Context), Vcs002, "/Project/Камінь.frtmat.yml");
	result.Refused.push_back(FString("/Project/Камінь.frtmat.yml"));
	return result;
}

// Complete, with an error about a file it did not migrate (as the metas step reports a broken meta elsewhere).
SMigrateResult RunCompleteWithAnError (const SMigrateContext& Context)
{
	return WithProblem(RecordRun("complete with an error", Context), Meta002, "/Project/Elsewhere.png.meta");
}

// One part available, with its function, one a later milestone's.
constexpr SMigrationPart DocsParts[] = {
	{ "x", "docs.x", "M7", true, &RunDocs },
	{ "y", "docs.y", "M10", false },
};


class CCollectedOutput final : public IMigrateOutput
{
public:
	virtual void Print (FStringView Line) override { Lines.emplace_back(Line); }
	virtual void PrintJson (const json::CJsonObject& Object) override { Json.push_back(Object.ToString()); }
	virtual void PrintError (FStringView Line) override { Errors.emplace_back(Line); }

	std::vector<FString> Lines;
	std::vector<FString> Json;
	std::vector<FString> Errors;
};


// The engine's table with its M7 steps made available, as C7's builds have it before their availability commits.
std::vector<SMigrationStep> MakeM7Available ()
{
	const std::span<const SMigrationStep> engine = GetMigrationSteps();
	std::vector<SMigrationStep> table(engine.begin(), engine.end());
	for (SMigrationStep& step : table)
	{
		if (FStringView(step.Milestone) == "M7")
		{
			step.bAvailable = true;
		}
	}
	return table;
}

FString ReadText (const std::filesystem::path& Path)
{
	const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytesUncached(Path);
	return bytes.has_value()
		? FString(FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size())))
		: FString();
}

FString Ledger (std::initializer_list<FStringView> Names)
{
	std::vector<FString> applied(Names.begin(), Names.end());
	FString text;
	EXPECT_TRUE(EmitMigrations(applied, text));
	return text;
}

std::vector<FString> NamesOf (std::span<const SMigrationStep* const> Steps)
{
	std::vector<FString> names;
	for (const SMigrationStep* step : Steps)
	{
		names.emplace_back(step->Name);
	}
	return names;
}

std::vector<FString> FakeRunNames ()
{
	std::vector<FString> names;
	for (const SFakeRun& run : FakeRuns)
	{
		names.push_back(run.Step);
	}
	return names;
}

// A PNG's header as stb_image's info reads it; Size makes the bytes differ.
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


// Every file below Root: its bytes and modification time.
struct SFileState
{
	std::vector<uint8> Bytes;
	std::filesystem::file_time_type Time;

	[[nodiscard]] bool operator== (const SFileState& Other) const = default;
};


std::map<std::filesystem::path, SFileState> SnapshotFiles (const std::filesystem::path& Root)
{
	std::map<std::filesystem::path, SFileState> files;
	std::error_code ec;
	for (const std::filesystem::directory_entry& entry : std::filesystem::recursive_directory_iterator(Root, ec))
	{
		if (entry.is_regular_file(ec))
		{
			SFileState& state = files[entry.path()];
			state.Bytes = platform::ReadFileBytesUncached(entry.path()).value_or(std::vector<uint8> {});
			state.Time = entry.last_write_time(ec);
		}
	}
	return files;
}

jobs::SWorkerPoolDesc MakePoolDesc ()
{
	jobs::SWorkerPoolDesc desc;
	desc.ThreadCount = 2u;
	desc.Name = "Migrations Test";
	return desc;
}


/**
 * The registry `migrate` opens in AssetTool (MetaCommandlets.cpp): a lifecycle of its own with the recording provider on
 * /Project and the project salt, a writer that repairs, or for a dry run a reader that writes nothing.
 */
class CMigrateRig
{
public:
	CMigrateRig (const CRulesTree& Tree, bool bWriter)
		: Pool(MakePoolDesc())
	{
		Lifecycle.Providers = { { ProjectMountId, &Vcs } };
		Lifecycle.ProjectSalt = FString(Salt);
		Lifecycle.bRepairs = bWriter;
		Desc.Mounts = std::make_shared<const CMountTable>(Tree.Resolve());
		Desc.Pool = &Pool;
		Desc.bWriter = bWriter;
		Desc.bLoadSnapshots = false;
		Desc.bSnapshotAtShutDown = false;
		Desc.Lifecycle = &Lifecycle;
		Registry = std::make_unique<CAssetRegistry>(Desc);
		Registry->Start();
		bOpened = Registry->WaitForInitialScan(60.0);
	}

	~CMigrateRig () { Registry->ShutDown(); }

	// The context AssetTool builds for /Project.
	[[nodiscard]] SMigrateContext Context (const std::filesystem::path& Root, IMigrateOutput& Output, bool bDryRun)
	{
		SMigrateContext context;
		context.Root = Root;
		context.RootMountPath = "/Project";
		context.Mounts = Desc.Mounts.get();
		context.OwnMounts = OwnMounts;
		context.Registry = Registry.get();
		context.Provider = &Vcs;
		context.Writer =
			Registry->GetRepairs() != nullptr ? Registry->GetRepairs()->GetWriterOf(ProjectMountId) : nullptr;
		context.bDryRun = bDryRun;
		context.Output = &Output;
		context.ProjectSalt = Salt;
		return context;
	}

	static constexpr MountId OwnMounts[] = { ProjectMountId };
	jobs::CWorkerPool Pool;
	CRecordingVcsProvider Vcs;
	SLifecycleDesc Lifecycle;
	SAssetRegistryDesc Desc;
	std::unique_ptr<CAssetRegistry> Registry;
	bool bOpened = false;
};


// A context with no registry: the fake steps read nothing but what it says.
SMigrateContext FakeContext (const std::filesystem::path& Root, bool bDryRun = false)
{
	SMigrateContext context;
	context.Root = Root;
	context.RootMountPath = "/Project";
	context.bDryRun = bDryRun;
	return context;
}


// Every step the fake runs saw, each test from none, and the engine's table back after each (a failed assertion included).
class MigrationsTest : public ::testing::Test
{
protected:
	virtual void SetUp () override { FakeRuns.clear(); }

	virtual void TearDown () override
	{
		SetMigrationStepsForTest({});
		FakeRuns.clear();
	}

	// Plans Step over Root and runs the plan as AssetTool does, collecting what each step gave back in order and, for a
	// step a dry run did not preview, the step it waits for ("" for one that ran).
	bool PlanAndRun (
		FStringView Step,
		const SMigrateContext& Context,
		std::vector<SMigrateResult>* OutResults = nullptr,
		std::vector<FString>* OutWaitsFor = nullptr)
	{
		const SMigratePlan plan = PlanMigrations(Step, Context.Root);
		EXPECT_TRUE(plan.UsageError.IsEmpty() && plan.Error.IsEmpty() && plan.InternalError.IsEmpty())
			<< plan.UsageError.CStr() << plan.Error.CStr() << plan.InternalError.CStr();
		SMigrateContext context = Context;
		context.SkipParts = plan.RecordedParts;
		return RunMigrations(
			plan.Steps, context,
			[&] (const SMigrationStep&, const SMigrateResult& Result, const SMigrationStep* WaitsFor)
		{
			if (OutResults != nullptr)
			{
				OutResults->push_back(Result);
			}
			if (OutWaitsFor != nullptr)
			{
				OutWaitsFor->push_back(WaitsFor != nullptr ? FString(WaitsFor->Name) : FString());
			}
		});
	}
};
}


// --all over a fake table: the pending runnable steps in the table's order (an unavailable step and one the root records
// in full are not run, the latter named); each recorded after its run; a named step runs though the root records it.
TEST_F(MigrationsTest, AllRunsEveryPendingStepInTheTablesOrderAndNamesTheOnesRecordedAlready)
{
	static constexpr SMigrationStep table[] = {
		{ "first", "M4", true, {}, &RunFirst },
		{ "later", "M8", false },
		{ "docs", "M7", true, DocsParts },
		{ "done", "M7", true, {}, &RunDone },
		{ "last", "M7", true, {}, &RunLast },
	};
	CRulesTree tree("Усі кроки");
	const std::filesystem::path root = tree.Tree.ProjectDir();
	test::rules::WriteFile(GetMigrationsPath(root), Ledger({ "done" }));
	SetMigrationStepsForTest(table);

	const SMigratePlan plan = PlanMigrations({}, root);
	EXPECT_EQ(NamesOf(plan.Steps), (std::vector<FString> { "first", "docs", "last" }));
	EXPECT_EQ(NamesOf(plan.Recorded), (std::vector<FString> { "done" }));
	std::vector<FString> told;
	std::vector<SMigrateResult> results;
	EXPECT_TRUE(RunMigrations(
		plan.Steps, FakeContext(root),
		[&] (const SMigrationStep& Step, const SMigrateResult& Result, const SMigrationStep* WaitsFor)
	{
		EXPECT_EQ(WaitsFor, nullptr) << "no step waits in a run that writes";
		told.emplace_back(Step.Name);
		EXPECT_EQ(told.size(), FakeRuns.size()) << "each step's result is told before the next step runs";
		results.push_back(Result);
	}));
	EXPECT_EQ(FakeRunNames(), (std::vector<FString> { "first", "docs", "last" }));
	EXPECT_EQ(told, FakeRunNames());
	for (const SMigrateResult& result : results)
	{
		EXPECT_FALSE(result.bWasRecorded);
		EXPECT_TRUE(result.bRecorded);
	}
	EXPECT_EQ(ReadText(GetMigrationsPath(root)), Ledger({ "docs.x", "done", "first", "last" }));

	FakeRuns.clear();
	const SMigratePlan named = PlanMigrations("DONE", root);
	EXPECT_EQ(NamesOf(named.Steps), (std::vector<FString> { "done" }));
	EXPECT_TRUE(named.Recorded.empty());
	ASSERT_TRUE(PlanAndRun("done", FakeContext(root)));
	EXPECT_EQ(FakeRunNames(), (std::vector<FString> { "done" })) << "a named step runs whatever the root records";

	FakeRuns.clear();
	ASSERT_TRUE(PlanAndRun({}, FakeContext(root)));
	EXPECT_TRUE(FakeRuns.empty()) << "nothing is pending any more";
}

// A step that leaves a file for a person is not recorded, the next step still runs and is recorded, and the run is not
// complete (AssetTool's exit code 1).
TEST_F(MigrationsTest, AStepLeftIncompleteIsNotRecordedAndTheNextStepStillRuns)
{
	static constexpr SMigrationStep table[] = {
		{ "refusing", "M7", true, {}, &RunRefusing },
		{ "last", "M7", true, {}, &RunLast },
	};
	CRulesTree tree("Незавершений крок");
	const std::filesystem::path root = tree.Tree.ProjectDir();
	SetMigrationStepsForTest(table);
	std::vector<SMigrateResult> results;
	EXPECT_FALSE(PlanAndRun({}, FakeContext(root), &results));
	EXPECT_EQ(FakeRunNames(), (std::vector<FString> { "refusing", "last" }));
	ASSERT_EQ(results.size(), 2u);
	EXPECT_FALSE(results[0].bRecorded);
	EXPECT_EQ(results[0].Refused.size(), 1u);
	EXPECT_TRUE(results[1].bRecorded);
	EXPECT_EQ(ReadText(GetMigrationsPath(root)), Ledger({ "last" }));
	const std::vector<FStringLiteral> missing = GetMissingMigrations([&]
	{
		SMigrationsFile file;
		EXPECT_TRUE(ReadMigrations(root, file));
		return file;
	}());
	ASSERT_EQ(missing.size(), 1u);
	EXPECT_EQ(FStringView(missing[0]), "refusing") << "the root stays behind until a person settles it";
}

// What decides a step's record and the run's completion (Migrations.h, SMigrateResult): a file in Refused keeps a step, or
// a part, unrecorded and the run incomplete though the step says it is complete (and its bComplete is reported false); an
// error among its Problems alone, about a file it did not migrate, neither (M4's metas step records itself so).
TEST_F(MigrationsTest, AFileLeftForAPersonKeepsAStepUnrecordedAndProblemsAloneDoNot)
{
	static constexpr SMigrationPart parts[] = { { "x", "docs.x", "M7", true, &RunCompleteButRefused } };
	static constexpr SMigrationStep table[] = {
		{ "refused", "M7", true, {}, &RunCompleteButRefused },
		{ "docs", "M7", true, parts },
		{ "problems", "M7", true, {}, &RunCompleteWithAnError },
	};
	CRulesTree tree("Що вирішує запис");
	const std::filesystem::path root = tree.Tree.ProjectDir();
	SetMigrationStepsForTest(table);
	std::vector<SMigrateResult> results;
	EXPECT_FALSE(PlanAndRun({}, FakeContext(root), &results));
	ASSERT_EQ(results.size(), 3u);
	for (size_t i = 0u; i < 2u; ++i)
	{
		EXPECT_FALSE(results[i].bComplete) << i;
		EXPECT_FALSE(results[i].bRecorded) << i;
		EXPECT_EQ(results[i].Refused.size(), 1u) << i;
		ASSERT_EQ(results[i].Problems.size(), 1u) << i;
		EXPECT_EQ(results[i].Problems[0].Code, Vcs002) << i;
	}
	EXPECT_TRUE(results[2].bComplete);
	EXPECT_TRUE(results[2].bRecorded);
	EXPECT_EQ(results[2].Problems.size(), 1u) << "reported, not judged";
	EXPECT_EQ(ReadText(GetMigrationsPath(root)), Ledger({ "problems" }));
}

// A dry run of --all over the real metas step and a fake documents step on a real registry (a reader, as AssetTool opens
// for --dry-run): metas says what it would create and records nothing, the documents step waits for it (it would preview a
// tree without the meta metas only plans), and every file below the tree keeps its bytes and its modification time; the run that
// follows creates what the dry run said and records both.
TEST_F(MigrationsTest, ADryRunWritesNothingAndEveryFileKeepsItsBytesAndItsTime)
{
	const SMigrationStep metas = GetMigrationSteps()[0];
	ASSERT_EQ(FStringView(metas.Name), "metas");
	static constexpr SMigrationStep docs = { "docs", "M7", true, DocsParts };
	const SMigrationStep table[] = { metas, docs };
	CRulesTree tree("Пробний прогін");
	const std::filesystem::path root = tree.Tree.ProjectDir();
	const std::filesystem::path stone = tree.Tree.ProjectContent() / FStringView("Textures/Камінь.png").ToPath();
	test::rules::MakeDirectories(stone.parent_path());
	ASSERT_TRUE(platform::WriteFileBytes(stone, MakePng(4u)));
	ASSERT_TRUE(platform::WriteFileBytes(tree.Tree.ProjectContent() / "Kept.png", MakePng(5u)));
	tree.WriteProjectContent("Kept.png.meta", FString::Format("FormatVersion: 1\nGuid: {}\n", GuidA));
	test::rules::WriteFile(GetMigrationsPath(root), "FormatVersion: 1\n");
	SetMigrationStepsForTest(table);
	const std::filesystem::path treeRoot = tree.Tree.EngineDir().parent_path();
	const std::map<std::filesystem::path, SFileState> before = SnapshotFiles(treeRoot);
	ASSERT_EQ(before.size(), 4u);

	FString planned;
	{
		CMigrateRig rig(tree, false);
		ASSERT_TRUE(rig.bOpened);
		CCollectedOutput output;
		std::vector<SMigrateResult> results;
		std::vector<FString> waitsFor;
		EXPECT_TRUE(PlanAndRun({}, rig.Context(root, output, true), &results, &waitsFor));
		ASSERT_EQ(results.size(), 2u);
		EXPECT_EQ(results[0].Changed, 1u) << "the metas step: one meta to create";
		EXPECT_TRUE(results[0].bComplete);
		EXPECT_FALSE(results[0].bRecorded);
		EXPECT_FALSE(results[1].bRecorded);
		EXPECT_EQ(waitsFor, (std::vector<FString> { "", "metas" }));
		ASSERT_EQ(output.Lines.size(), 1u);
		EXPECT_TRUE(output.Lines[0].StartsWith("  would create  /Project/Textures/Камінь.png.meta  {"))
			<< output.Lines[0].CStr();
		ASSERT_EQ(output.Json.size(), 1u);
		EXPECT_TRUE(output.Json[0].Contains("\"kind\":\"meta\",\"path\":\"/Project/Textures/Камінь.png\""))
			<< output.Json[0].CStr();
		EXPECT_TRUE(output.Json[0].EndsWith("\"dryRun\":true}")) << output.Json[0].CStr();
		const FStringView line = output.Lines[0].View();
		planned = FString(line.Mid(line.Find("{") + 1u, SGuid::TextLength));
		EXPECT_TRUE(FakeRuns.empty()) << "the documents step waits for metas";
	}
	EXPECT_TRUE(SnapshotFiles(treeRoot) == before) << "a dry run writes nothing, not even a modification time";

	CMigrateRig rig(tree, true);
	ASSERT_TRUE(rig.bOpened);
	CCollectedOutput output;
	std::vector<SMigrateResult> results;
	EXPECT_TRUE(PlanAndRun({}, rig.Context(root, output, false), &results));
	ASSERT_EQ(results.size(), 2u);
	EXPECT_EQ(results[0].Changed, 1u);
	EXPECT_TRUE(results[0].bRecorded) << results[0].Error.CStr();
	EXPECT_TRUE(results[0].Refused.empty());
	ASSERT_EQ(output.Lines.size(), 1u);
	EXPECT_EQ(output.Lines[0], FString::Format("  created  /Project/Textures/Камінь.png.meta  {{{}}}", planned))
		<< "what the dry run said";
	EXPECT_TRUE(ReadText(std::filesystem::path(stone) += ".meta").Contains(planned));
	EXPECT_EQ(ReadText(GetMigrationsPath(root)), Ledger({ "docs.x", "metas" }));
	ASSERT_EQ(FakeRuns.size(), 1u);
	EXPECT_FALSE(FakeRuns[0].bDryRun);
}

// A dry run previews a step only over the tree as it is (the upgrade preview of design 14.8, `migrate --all --dry-run`):
// once a step would write, the steps after it are not run and wait for it, counting neither way (a later step would
// refuse what only the earlier step's run brings about, as documents refuses a material below v4 that material-refs only
// plans to convert); a step that would write nothing, though it leaves a file for a person, lets the next one preview,
// which then sees the tree a run would; a run that writes runs every step.
TEST_F(MigrationsTest, ADryRunPreviewsNoStepAfterOneThatWouldWrite)
{
	static constexpr SMigrationStep table[] = {
		{ "plans", "M4", true, {}, &RunPlans },
		{ "refusing", "M7", true, {}, &RunRefusing },
		{ "last", "M7", true, {}, &RunLast },
	};
	CRulesTree tree("Попередній перегляд");
	const std::filesystem::path root = tree.Tree.ProjectDir();
	SetMigrationStepsForTest(table);
	std::vector<SMigrateResult> results;
	std::vector<FString> waitsFor;
	EXPECT_TRUE(PlanAndRun({}, FakeContext(root, true), &results, &waitsFor)) << "a step not previewed is no refusal";
	EXPECT_EQ(FakeRunNames(), (std::vector<FString> { "plans" }));
	EXPECT_EQ(waitsFor, (std::vector<FString> { "", "plans", "plans" }));
	ASSERT_EQ(results.size(), 3u);
	EXPECT_EQ(results[0].Changed, 2u);
	for (size_t i = 1u; i < results.size(); ++i)
	{
		EXPECT_EQ(results[i].Changed, 0u) << i;
		EXPECT_TRUE(results[i].Refused.empty()) << i;
		EXPECT_FALSE(results[i].bRecorded) << i;
	}
	EXPECT_FALSE(std::filesystem::exists(GetMigrationsPath(root)));

	static constexpr SMigrationStep refusingFirst[] = {
		{ "refusing", "M7", true, {}, &RunRefusing },
		{ "last", "M7", true, {}, &RunLast }
	};
	SetMigrationStepsForTest(refusingFirst);
	FakeRuns.clear();
	waitsFor.clear();
	EXPECT_FALSE(PlanAndRun({}, FakeContext(root, true), nullptr, &waitsFor));
	EXPECT_EQ(FakeRunNames(), (std::vector<FString> { "refusing", "last" })) << "the first would write nothing";
	EXPECT_EQ(waitsFor, (std::vector<FString> { "", "" }));

	SetMigrationStepsForTest(table);
	FakeRuns.clear();
	waitsFor.clear();
	EXPECT_FALSE(PlanAndRun({}, FakeContext(root), nullptr, &waitsFor));
	EXPECT_EQ(FakeRunNames(), (std::vector<FString> { "plans", "refusing", "last" }));
	EXPECT_EQ(waitsFor, (std::vector<FString> { "", "", "" }));
	EXPECT_EQ(ReadText(GetMigrationsPath(root)), Ledger({ "last", "plans" }));
}

// A dry run records nothing, while a run records each complete step before the next one runs, and a later step may ask the
// file for an earlier one (texture-colorspaces refuses a root that does not record material-refs). So a dry run tells each
// step what the steps and parts before it would have recorded (SMigrateContext::DryRunRecorded): every complete one in run
// order, a part's own name included, the step left for a person not, nor the step itself. A run that writes tells none:
// its steps are in the file.
TEST_F(MigrationsTest, ADryRunTellsEachStepWhatItsEarlierCompleteStepsWouldRecord)
{
	static constexpr SMigrationPart parts[] = {
		{ "x", "docs.x", "M7", true, &RunDocs },
		{ "z", "docs.z", "M7", true, &RunLast }
	};
	static constexpr SMigrationStep table[] = {
		{ "first", "M4", true, {}, &RunFirst },
		{ "refusing", "M7", true, {}, &RunRefusing },
		{ "docs", "M7", true, parts },
		{ "done", "M7", true, {}, &RunDone },
	};
	CRulesTree tree("Що записали б");
	const std::filesystem::path root = tree.Tree.ProjectDir();
	SetMigrationStepsForTest(table);
	std::vector<FString> waitsFor;
	EXPECT_FALSE(PlanAndRun({}, FakeContext(root, true), nullptr, &waitsFor)) << "refusing leaves a file for a person";
	EXPECT_EQ(waitsFor, (std::vector<FString> { "", "", "", "" })) << "no step would write a file";
	ASSERT_EQ(FakeRunNames(), (std::vector<FString> { "first", "refusing", "docs", "last", "done" }))
		<< "docs.z runs RunLast";
	const std::vector<std::vector<FString>> told = {
		{},
		{ "first" },
		{ "first" },
		{ "first", "docs.x" },
		{ "first", "docs.x", "docs.z" }
	};
	for (size_t i = 0u; i < told.size(); ++i)
	{
		EXPECT_EQ(FakeRuns[i].DryRunRecorded, told[i]) << FakeRuns[i].Step.CStr();
	}
	EXPECT_FALSE(std::filesystem::exists(GetMigrationsPath(root))) << "a dry run records nothing";

	FakeRuns.clear();
	EXPECT_FALSE(PlanAndRun({}, FakeContext(root)));
	ASSERT_EQ(FakeRuns.size(), told.size());
	for (const SFakeRun& run : FakeRuns)
	{
		EXPECT_TRUE(run.DryRunRecorded.empty()) << run.Step.CStr();
	}
	EXPECT_EQ(ReadText(GetMigrationsPath(root)), Ledger({ "docs.x", "docs.z", "done", "first" }));
}

// The engine's table: an unknown step names every step, and every step and part it has is runnable. A fake table: a step it
// cannot run yet names the milestone that brings it and the steps it has, a step whose parts are all unavailable is refused
// alike, and a runnable step with no function is an internal error that runs nothing.
TEST_F(MigrationsTest, AStepThisEngineCannotRunYetIsRefusedNamingItsMilestone)
{
	CRulesTree tree("Пізніший крок");
	const std::filesystem::path root = tree.Tree.ProjectDir();
	EXPECT_EQ(
		PlanMigrations("ніщо", root).UsageError,
		"migrate: no step 'ніщо' (metas, material-refs, documents, texture-colorspaces, model-materials)");
	// The functions only where the migrations are built: a build without dev tools keeps the material migrations' entries,
	// which the hosts' gate reads, with none (Migrations.cpp), and has no AssetTool to run them.
	for (const SMigrationStep& step : GetMigrationSteps())
	{
		EXPECT_FALSE(FStringView(step.Milestone).IsEmpty()) << FString(step.Name).CStr();
		EXPECT_TRUE(step.Parts.empty() || step.Run == nullptr)
			<< "a step that migrates per kind runs its parts' functions: " << FString(step.Name).CStr();
		for (const SMigrationPart& part : step.Parts)
		{
			EXPECT_FALSE(FStringView(part.Milestone).IsEmpty()) << FString(part.Recorded).CStr();
#if FRT_WITH_DEV_TOOLS
			EXPECT_TRUE(!part.bAvailable || part.Run != nullptr)
				<< "an available part of the engine's has its function: " << FString(part.Recorded).CStr();
#endif
		}
#if FRT_WITH_DEV_TOOLS
		EXPECT_TRUE(!step.bAvailable || !step.Parts.empty() || step.Run != nullptr)
			<< "an available step of the engine's has its function: " << FString(step.Name).CStr();
#endif
	}
	// M8: texture-colorspaces is available since C8's availability commit, which followed the content commit its function
	// wrote (M7 decision 19's order), so a named run plans it; a build without dev tools keeps its entry without one.
	const SMigrationStep* textures = FindMigrationStep("texture-colorspaces");
	ASSERT_NE(textures, nullptr);
	EXPECT_TRUE(textures->bAvailable);
#if FRT_WITH_DEV_TOOLS
	EXPECT_NE(textures->Run, nullptr);
	const SMigratePlan colours = PlanMigrations("texture-colorspaces", root);
	EXPECT_TRUE(colours.UsageError.IsEmpty() && colours.InternalError.IsEmpty() && colours.Error.IsEmpty())
		<< colours.UsageError.CStr() << colours.InternalError.CStr() << colours.Error.CStr();
	ASSERT_EQ(colours.Steps.size(), 1u);
	EXPECT_EQ(colours.Steps[0], textures);
#endif
	// M9a: model-materials (its function T9's) is available since C9's availability commit, which followed the content
	// commit its run wrote (M7 decision 19's order), so a named run plans it, as texture-colorspaces'.
	const SMigrationStep* modelStep = FindMigrationStep("model-materials");
	ASSERT_NE(modelStep, nullptr);
	EXPECT_TRUE(modelStep->bAvailable);
	EXPECT_TRUE(modelStep->Parts.empty());
#if FRT_WITH_DEV_TOOLS
	EXPECT_EQ(modelStep->Run, &MigrateModelMaterials);
	const SMigratePlan models = PlanMigrations("model-materials", root);
	EXPECT_TRUE(models.UsageError.IsEmpty() && models.InternalError.IsEmpty() && models.Error.IsEmpty())
		<< models.UsageError.CStr() << models.InternalError.CStr() << models.Error.CStr();
	ASSERT_EQ(models.Steps.size(), 1u);
	EXPECT_EQ(models.Steps[0], modelStep);
#else
	EXPECT_EQ(modelStep->Run, nullptr);
#endif

	// A step this engine cannot run yet, now a test table's (model-materials was the engine's until C9): its milestone and
	// the runnable steps are named, and nothing is planned.
	static constexpr SMigrationPart laterParts[] = { { "y", "docs.y", "M10", false, &RunDocs } };
	static constexpr SMigrationStep table[] = {
		{ "docs", "M7", true, laterParts },
		{ "bare", "M7", true },
		{ "later", "M10", false },
	};
	SetMigrationStepsForTest(table);
	const SMigratePlan later = PlanMigrations("later", root);
	EXPECT_TRUE(later.Steps.empty());
	EXPECT_EQ(later.UsageError, "migrate later: arrives with M10; this engine has bare");
	EXPECT_EQ(PlanMigrations("docs", root).UsageError, "migrate docs: arrives with M7; this engine has bare");
	const SMigratePlan bare = PlanMigrations({}, root);
	EXPECT_TRUE(bare.Steps.empty());
	EXPECT_EQ(bare.InternalError, "migrate bare: the step is available but has no function (an engine bug)");

	// A part made available without its function (M10 flipping `input` and forgetting it) is caught before anything runs,
	// named or by --all, though the part beside it has one.
	static constexpr SMigrationPart bareParts[] = {
		{ "x", "docs.x", "M7", true, &RunDocs },
		{ "y", "docs.y", "M10", true }
	};
	static constexpr SMigrationStep partTable[] = {
		{ "first", "M4", true, {}, &RunFirst },
		{ "docs", "M7", true, bareParts }
	};
	SetMigrationStepsForTest(partTable);
	for (const FStringView step : { FStringView("docs"), FStringView() })
	{
		const SMigratePlan plan = PlanMigrations(step, root);
		EXPECT_TRUE(plan.Steps.empty()) << FString(step).CStr();
		EXPECT_EQ(plan.InternalError, "migrate docs: the part docs.y is available but has no function (an engine bug)")
			<< FString(step).CStr();
	}
	EXPECT_TRUE(FakeRuns.empty());
}

// A part-split step is recorded under its available part's Recorded name, once however often it runs, never under its
// own name or an unavailable part's; then nothing of it is missing, and its second run knew it was recorded.
TEST_F(MigrationsTest, APartIsRecordedOnceUnderItsOwnNameAndNeverUnderItsSteps)
{
	static constexpr SMigrationStep table[] = { { "docs", "M7", true, DocsParts } };
	CRulesTree tree("Частини");
	const std::filesystem::path root = tree.Tree.ProjectDir();
	SetMigrationStepsForTest(table);
	const std::vector<FStringLiteral> names = GetMigrationRecordedNames(table[0]);
	ASSERT_EQ(names.size(), 1u);
	EXPECT_EQ(FStringView(names[0]), "docs.x");

	std::vector<SMigrateResult> results;
	ASSERT_TRUE(PlanAndRun("docs", FakeContext(root), &results));
	ASSERT_TRUE(PlanAndRun("docs", FakeContext(root), &results));
	ASSERT_EQ(results.size(), 2u);
	EXPECT_FALSE(results[0].bWasRecorded);
	EXPECT_TRUE(results[1].bWasRecorded);
	EXPECT_EQ(ReadText(GetMigrationsPath(root)), "FormatVersion: 1\nApplied:\n  - docs.x\n");
	SMigrationsFile file;
	ASSERT_TRUE(ReadMigrations(root, file));
	EXPECT_TRUE(GetMissingMigrations(file).empty());

	constexpr SMigrationStep unavailable = { "docs", "M7", false, DocsParts };
	EXPECT_TRUE(GetMigrationRecordedNames(unavailable).empty()) << "a step this engine does not have records nothing";
}

// A step that migrates per kind records each part that is complete on its own (decision 19): the part left for a person
// is not recorded, the other is, the step's result merges both and is not complete, and the root is behind only for the
// part left; once that part completes, --all runs it - the recorded one not again - and records it beside the other.
TEST_F(MigrationsTest, EachPartIsRecordedOnItsOwnSoAPartLeftForAPersonKeepsNoOtherBack)
{
	static constexpr SMigrationPart parts[] = {
		{ "x", "docs.x", "M7", true, &RunDocs },
		{ "y", "docs.y", "M10", true, &RunRefusing }
	};
	static constexpr SMigrationStep table[] = { { "docs", "M7", true, parts } };
	CRulesTree tree("Окремі частини");
	const std::filesystem::path root = tree.Tree.ProjectDir();
	SetMigrationStepsForTest(table);
	std::vector<SMigrateResult> results;
	EXPECT_FALSE(PlanAndRun({}, FakeContext(root), &results));
	EXPECT_EQ(FakeRunNames(), (std::vector<FString> { "docs", "refusing" }))
		<< "each available part, in the table's order";
	ASSERT_EQ(results.size(), 1u);
	EXPECT_FALSE(results[0].bComplete);
	EXPECT_FALSE(results[0].bRecorded) << "not every part of the step is listed";
	EXPECT_EQ(results[0].Refused.size(), 1u);
	EXPECT_EQ(ReadText(GetMigrationsPath(root)), Ledger({ "docs.x" }));
	const std::optional<SDiagnostic> gap = FindMigrationGap(root, "/Project", false);
	ASSERT_TRUE(gap.has_value());
	EXPECT_EQ(
		gap->Message,
		"/Project is behind this engine: Schemas/Migrations.yml does not list docs.y (run FRT.bat assets migrate --all)");

	static constexpr SMigrationPart settled[] = {
		{ "x", "docs.x", "M7", true, &RunDocs },
		{ "y", "docs.y", "M10", true, &RunLast }
	};
	static constexpr SMigrationStep settledTable[] = { { "docs", "M7", true, settled } };
	SetMigrationStepsForTest(settledTable);
	FakeRuns.clear();
	results.clear();
	EXPECT_TRUE(PlanAndRun({}, FakeContext(root), &results));
	EXPECT_EQ(FakeRunNames(), (std::vector<FString> { "last" })) << "docs.x is recorded: --all does not run it again";
	ASSERT_EQ(results.size(), 1u);
	EXPECT_TRUE(results[0].bComplete);
	EXPECT_TRUE(results[0].bRecorded);
	EXPECT_EQ(ReadText(GetMigrationsPath(root)), Ledger({ "docs.x", "docs.y" }));
	EXPECT_FALSE(FindMigrationGap(root, "/Project", false).has_value());
}

// --all over a root that records none, one or every part of a step: the parts it lacks run, the others are listed as recorded
// before and skipped, and a step with every part recorded is no step of the run. The step by name runs every part, whatever
// the root records. Each part's line has its own counts.
TEST_F(MigrationsTest, AllRunsOnlyThePartsTheRootLacksAndTheStepByNameRunsEveryPart)
{
	static constexpr SMigrationPart parts[] = {
		{ "x", "docs.x", "M7", true, &RunDocs },
		{ "y", "docs.y", "M10", true, &RunPlans },
		{ "z", "docs.z", "M11", false }
	};
	static constexpr SMigrationStep table[] = { { "docs", "M7", true, parts } };
	SetMigrationStepsForTest(table);
	struct SCase
	{
		FStringView Step;   // empty: --all
		std::initializer_list<FStringView> Recorded;
		std::vector<FString> Runs;
		std::vector<bool> Skipped;   // per available part; empty: the step is not run
	};
	const SCase cases[] = {
		{ "", {}, { "docs", "plans" }, { false, false } },
		{ "", { "docs.x" }, { "plans" }, { true, false } },
		{ "", { "docs.y" }, { "docs" }, { false, true } },
		{ "", { "docs.x", "docs.y" }, {}, {} },
		{ "docs", { "docs.x" }, { "docs", "plans" }, { false, false } },
		{ "docs", { "docs.x", "docs.y" }, { "docs", "plans" }, { false, false } },
	};
	for (const SCase& c : cases)
	{
		const FString trace = FString::Format("'{}' with {} part(s) recorded", c.Step, c.Recorded.size());
		SCOPED_TRACE(trace.CStr());
		CRulesTree tree("Лише нові частини");
		const std::filesystem::path root = tree.Tree.ProjectDir();
		if (c.Recorded.size() != 0u)
		{
			test::rules::WriteFile(GetMigrationsPath(root), Ledger(c.Recorded));
		}
		const SMigratePlan plan = PlanMigrations(c.Step, root);
		EXPECT_EQ(plan.Recorded.size(), c.Skipped.empty() ? 1u : 0u);
		FakeRuns.clear();
		std::vector<SMigrateResult> results;
		EXPECT_TRUE(PlanAndRun(c.Step, FakeContext(root), &results));
		EXPECT_EQ(FakeRunNames(), c.Runs);
		EXPECT_EQ(ReadText(GetMigrationsPath(root)), Ledger({ "docs.x", "docs.y" }));
		if (c.Skipped.empty())
		{
			EXPECT_TRUE(results.empty());
			continue;
		}
		ASSERT_EQ(results.size(), 1u);
		EXPECT_TRUE(results[0].bComplete && results[0].bRecorded);
		ASSERT_EQ(results[0].Parts.size(), 2u) << "the available ones";
		uint32 changed = 0u;
		for (size_t i = 0u; i < 2u; ++i)
		{
			const SMigratePartResult& part = results[0].Parts[i];
			EXPECT_EQ(FStringView(part.Recorded), i == 0u ? "docs.x" : "docs.y");
			EXPECT_EQ(part.bSkipped, c.Skipped[i]);
			EXPECT_TRUE(part.bComplete && part.bRecorded);
			const bool bWas =
				std::find(c.Recorded.begin(), c.Recorded.end(), FStringView(part.Recorded)) != c.Recorded.end();
			EXPECT_EQ(part.bWasRecorded, bWas);
			EXPECT_EQ(part.Changed, i == 1u && !part.bSkipped ? 2u : 0u);
			changed += part.Changed;
		}
		EXPECT_EQ(results[0].Changed, changed);
	}
}

// An operation the root's journal still holds is one the host could not finish when it started: its files are half way, some
// moved and not yet written, so a step that finds nothing left to do there says nothing about the root.
TEST_F(MigrationsTest, AnOperationLeftUnfinishedKeepsEveryStepFromRunningAndFromBeingRecorded)
{
	static constexpr SMigrationStep table[] = {
		{ "first", "M4", true, {}, &RunFirst },
		{ "docs", "M7", true, DocsParts }
	};
	SetMigrationStepsForTest(table);
	CRulesTree tree("Незавершена дія");
	const std::filesystem::path root = tree.Tree.ProjectDir();
	CMigrateRig rig(tree, true);
	ASSERT_TRUE(rig.bOpened);
	CCollectedOutput output;
	const SMigrateContext context = rig.Context(root, output, false);
	ASSERT_NE(context.Writer, nullptr);
	tree.WriteProjectContent("a.bin");
	SCreateMetaRequest request;
	request.Source = "/Project/a.bin";
	context.Writer->SetStopAfterStepForTest(0u);
	(void)CreateMeta(*context.Writer, request);
	ASSERT_TRUE(context.Writer->GetUnfinished().has_value());

	std::vector<SMigrateResult> results;
	EXPECT_FALSE(PlanAndRun("", context, &results));
	ASSERT_EQ(results.size(), 2u);
	for (const SMigrateResult& result : results)
	{
		EXPECT_FALSE(result.bComplete || result.bRecorded);
		EXPECT_TRUE(result.Error.View().Contains("the operation 'create-meta' is unfinished")) << result.Error.CStr();
	}
	EXPECT_TRUE(FakeRuns.empty());
	EXPECT_FALSE(platform::Stat(GetMigrationsPath(root)).has_value());

	// What the next start does; then both run.
	FString error;
	ASSERT_TRUE(context.Writer->RollForward(&error)) << error.CStr();
	EXPECT_TRUE(PlanAndRun("", context));
	EXPECT_EQ(FakeRunNames(), (std::vector<FString> { "first", "docs" }));
	EXPECT_EQ(ReadText(GetMigrationsPath(root)), Ledger({ "docs.x", "first" }));
}

// A root that records a part-split step under its own name but lacks the available part's Recorded name is behind: the
// hosts' gate (FindMigrationGap, which opens it read-only) and `validate` (RunValidation over a registry) report one
// MIG001 naming the part and the command; recording the part brings it up to date.
TEST_F(MigrationsTest, ARootLackingAnAvailablePartIsMig001InTheGateAndInValidate)
{
	static constexpr SMigrationStep table[] = {
		{ "first", "M4", true, {}, &RunFirst },
		{ "docs", "M7", true, DocsParts },
	};
	CRulesTree tree("Позаду");
	const std::filesystem::path root = tree.Tree.ProjectDir();
	test::rules::WriteFile(GetMigrationsPath(root), Ledger({ "docs", "first" }));
	SetMigrationStepsForTest(table);
	const std::optional<SDiagnostic> gap = FindMigrationGap(root, "/Project", false);
	ASSERT_TRUE(gap.has_value());
	EXPECT_EQ(gap->Code, Mig001);
	EXPECT_EQ(
		gap->Message,
		"/Project is behind this engine: Schemas/Migrations.yml does not list docs.x (run FRT.bat assets migrate --all)");

	{
		CMigrateRig rig(tree, false);
		ASSERT_TRUE(rig.bOpened);
		SValidateOptions options;
		options.Mounts = rig.Desc.Mounts.get();
		options.Scope = { ProjectMountId };
		std::vector<SDiagnostic> problems;
		RunValidation(rig.Registry->Live(), options, problems);
		const auto mig001 = std::find_if(
			problems.begin(), problems.end(), [] (const SDiagnostic& Problem) { return Problem.Code == Mig001; });
		ASSERT_NE(mig001, problems.end()) << test::rules::DescribeDiagnostics(problems).CStr();
		EXPECT_EQ(mig001->Subject, "/Project");
		EXPECT_EQ(mig001->Message, gap->Message);
	}

	FString error;
	ASSERT_TRUE(RecordMigration(root, "docs.x", nullptr, &error)) << error.CStr();
	EXPECT_FALSE(FindMigrationGap(root, "/Project", false).has_value());
}

// The check-out is a call to a server, and a sync may write the file meanwhile, with a teammate's step or this very one.
TEST_F(MigrationsTest, AStepThatIsRecordedDuringTheCheckOutStaysRecorded)
{
	for (const bool bOwnArrives : { false, true })
	{
		SCOPED_TRACE(bOwnArrives ? "this one too" : "a teammate's");
		const CRulesTree tree(FString::Format("Чужий крок {}", bOwnArrives));
		const std::filesystem::path root = tree.Tree.ProjectDir();
		const std::filesystem::path path = GetMigrationsPath(root);
		frt::test::rules::WriteFile(path, Ledger({ "first" }));
		CRecordingVcsProvider vcs;
		vcs.SetDuringNextCheckOut([&]
		{
			frt::test::rules::WriteFile(
				path, bOwnArrives ? Ledger({ "docs.x", "first", "theirs" }) : Ledger({ "first", "theirs" }));
		});
		FString error;
		EXPECT_TRUE(RecordMigration(root, "docs.x", &vcs, &error)) << error.CStr();
		SMigrationsFile file;
		ASSERT_TRUE(ReadMigrations(root, file));
		EXPECT_EQ(file.Applied, (std::vector<FString> { "docs.x", "first", "theirs" }));
	}
}

// A ledger that a merge left with both its versions says so and where, not what the parser makes of the first line of them.
TEST_F(MigrationsTest, ALedgerWithMergeConflictsSaysWhereTheyAre)
{
	CRulesTree tree("Злиття");
	const std::filesystem::path root = tree.Tree.ProjectDir();
	test::rules::WriteFile(
		GetMigrationsPath(root),
		"FormatVersion: 1\nApplied:\n<<<<<<< HEAD\n  - metas\n=======\n  - documents\n>>>>>>> гілка\n");
	SMigrationsFile file;
	SDiagnostic error;
	EXPECT_FALSE(ReadMigrations(root, file, &error));
	EXPECT_EQ(error.Message, "Schemas/Migrations.yml has merge conflicts (line 3)");
	EXPECT_EQ(error.Line, 3u);
	const std::optional<SDiagnostic> gap = FindMigrationGap(root, "/Project", false);
	ASSERT_TRUE(gap.has_value());
	EXPECT_EQ(
		gap->Message,
		"Schemas/Migrations.yml has merge conflicts (line 3): run FRT.bat assets migrate --all after fixing it");
}

// A recorded step this engine marks unavailable (a newer engine's, or an M7 step before C7's availability commit) is not
// behind, is never run, and stays in the file when another step records itself.
TEST_F(MigrationsTest, ARecordedStepThisEngineMarksUnavailableIsKeptAndIsNotBehind)
{
	static constexpr SMigrationStep table[] = {
		{ "first", "M4", true, {}, &RunFirst },
		{ "later", "M8", false },
	};
	CRulesTree tree("Записаний крок");
	const std::filesystem::path root = tree.Tree.ProjectDir();
	test::rules::WriteFile(GetMigrationsPath(root), Ledger({ "later" }));
	SetMigrationStepsForTest(table);
	ASSERT_TRUE(PlanAndRun({}, FakeContext(root)));
	EXPECT_EQ(FakeRunNames(), (std::vector<FString> { "first" }));
	EXPECT_EQ(ReadText(GetMigrationsPath(root)), Ledger({ "first", "later" }));
	EXPECT_FALSE(FindMigrationGap(root, "/Project", false).has_value());
}

// The engine's own entries for the M7 steps, made available as C7 makes them, with their functions replaced by ones that
// find no material and no input file (the engine root has none): --all over a root that records metas runs material-refs
// then documents, and records material-refs, documents.material and documents.input - not documents. texture-colorspaces,
// the engine's since C8's availability commit, runs after them, its function replaced by one that finds no texture, then
// model-materials, the engine's since C9's, its function replaced by one that finds no model; each is recorded by its own
// name.
TEST_F(MigrationsTest, TheEngineRootRecordsBothM7StepsWithNoMaterialToMigrate)
{
	std::vector<SMigrationStep> table = MakeM7Available();
	std::vector<SMigrationPart> parts;
	for (SMigrationStep& step : table)
	{
		if (FStringView(step.Name) == "texture-colorspaces")
		{
			step.Run = &RunNoTexture;
			continue;
		}
		if (FStringView(step.Name) == "model-materials")
		{
			step.Run = &RunNoModel;
			continue;
		}
		if (FStringView(step.Milestone) != "M7")
		{
			continue;
		}
		if (step.Parts.empty())
		{
			step.Run = &RunNoMaterial;
			continue;
		}
		ASSERT_TRUE(parts.empty()) << "one M7 step migrates per kind";
		parts.assign(step.Parts.begin(), step.Parts.end());
		for (SMigrationPart& part : parts)
		{
			part.Run = !part.bAvailable ? nullptr
				: FStringView(part.Recorded) == "documents.input" ? &RunNoInput
				: &RunNoMaterial;
		}
		step.Parts = parts;
	}
	CRulesTree tree("Рушій без матеріалів");
	const std::filesystem::path engine = tree.Tree.EngineDir();
	test::rules::WriteFile(GetMigrationsPath(engine), Ledger({ "metas" }));
	SetMigrationStepsForTest(table);
	SMigrateContext context = FakeContext(engine);
	context.RootMountPath = "/Engine";
	context.bEngine = true;
	std::vector<SMigrateResult> results;
	ASSERT_TRUE(PlanAndRun({}, context, &results));
	EXPECT_EQ(
		FakeRunNames(), (std::vector<FString> { "no material", "no material", "no input", "no texture", "no model" }))
		<< "material-refs, documents' two parts, texture-colorspaces, then model-materials";
	for (const SMigrateResult& result : results)
	{
		EXPECT_EQ(result.Changed, 0u);
		EXPECT_TRUE(result.bRecorded);
	}
	EXPECT_EQ(
		ReadText(GetMigrationsPath(engine)),
		Ledger({
			"documents.input", "documents.material", "material-refs", "metas", "model-materials", "texture-colorspaces"
		}));
	EXPECT_FALSE(FindMigrationGap(engine, "/Engine", true).has_value());
}

// A project that records every other step is behind this engine by documents.input alone, in the engine's own table: the
// hosts' gate names it, and --all runs that part and no other, then records it.
TEST_F(MigrationsTest, ARootThatRecordsEveryStepButTheInputPartIsBehindAndRunsThatPartAlone)
{
	CRulesTree tree("Без вводу");
	const std::filesystem::path root = tree.Tree.ProjectDir();
	test::rules::WriteFile(
		GetMigrationsPath(root),
		Ledger({ "documents.material", "material-refs", "metas", "model-materials", "texture-colorspaces" }));
	const std::optional<SDiagnostic> gap = FindMigrationGap(root, "/Project", false);
	ASSERT_TRUE(gap.has_value());
	EXPECT_EQ(gap->Code, Mig001);
	EXPECT_EQ(
		gap->Message,
		"/Project is behind this engine: Schemas/Migrations.yml does not list documents.input (run FRT.bat assets migrate --all)");

	std::vector<SMigrationStep> table(GetMigrationSteps().begin(), GetMigrationSteps().end());
	std::vector<SMigrationPart> parts;
	for (SMigrationStep& step : table)
	{
		step.Run = step.Parts.empty() ? &RunNoTexture : nullptr;
		if (!step.Parts.empty())
		{
			ASSERT_TRUE(parts.empty()) << "one step migrates per kind";
			parts.assign(step.Parts.begin(), step.Parts.end());
			for (SMigrationPart& part : parts)
			{
				part.Run = FStringView(part.Recorded) == "documents.input" ? &RunNoInput : &RunNoMaterial;
			}
			step.Parts = parts;
		}
	}
	SetMigrationStepsForTest(table);
	ASSERT_TRUE(PlanAndRun({}, FakeContext(root)));
	EXPECT_EQ(FakeRunNames(), (std::vector<FString> { "no input" }));
	EXPECT_EQ(
		ReadText(GetMigrationsPath(root)),
		Ledger({
			"documents.input", "documents.material", "material-refs", "metas", "model-materials", "texture-colorspaces"
		}));
	EXPECT_FALSE(FindMigrationGap(root, "/Project", false).has_value());
}

// Content first, then availability (decision 19): with the M7 steps made available, the up-to-date ledger the fixtures
// write records them (documents by its parts), texture-colorspaces (available since C8's availability commit) and
// model-materials (since C9's), the root is not behind under that table, and it is not behind under the engine's table
// either, which keeps the steps it marks unavailable.
TEST_F(MigrationsTest, WithTheM7StepsAvailableWriteCurrentMigrationsGivesARootThatIsNotBehind)
{
	const std::vector<SMigrationStep> table = MakeM7Available();
	CRulesTree tree("Поточний журнал");
	const std::filesystem::path root = tree.Tree.ProjectDir();
	SetMigrationStepsForTest(table);
	test::meta::WriteCurrentMigrations(root);
	EXPECT_EQ(
		ReadText(GetMigrationsPath(root)),
		"FormatVersion: 1\nApplied:\n  - documents.input\n  - documents.material\n  - material-refs\n"
		"  - metas\n  - model-materials\n  - texture-colorspaces\n");
	EXPECT_FALSE(FindMigrationGap(root, "/Project", false).has_value());
	SetMigrationStepsForTest({});
	EXPECT_FALSE(FindMigrationGap(root, "/Project", false).has_value())
		<< "the engine's table, whichever M7 steps it has made available";
}

// --material-uses: each name against the working directory unless absolute, a name given twice taken once; an empty list,
// an empty name, a missing file or a directory refused; the files reach every step's context unchanged.
TEST_F(MigrationsTest, MaterialUsesResolveAgainstTheWorkingDirectoryAndReachTheStepsContext)
{
	CRulesTree tree("Використання");
	const std::filesystem::path dir = tree.Tree.ProjectDir();
	const std::filesystem::path relative = dir / FStringView("Використання Demo.txt").ToPath();
	const std::filesystem::path absolute = tree.Tree.EngineDir() / FStringView("Uses 用途.txt").ToPath();
	test::rules::WriteFile(relative, "# FRT material uses v1\n");
	test::rules::WriteFile(absolute, "# FRT material uses v1\n");

	std::vector<std::filesystem::path> files;
	FString error;
	const FString value =
		FString::Format("Використання Demo.txt,{},Використання Demo.txt", FString::FromPath(absolute));
	ASSERT_TRUE(ParseMaterialUseFiles(value, dir, files, error)) << error.CStr();
	ASSERT_EQ(files.size(), 2u);
	EXPECT_EQ(files[0], relative.lexically_normal());
	EXPECT_EQ(files[1], absolute.lexically_normal());
	for (const FStringView bad :
		{ FStringView(""), FStringView("Використання Demo.txt,,x"), FStringView("Немає.txt"), FStringView(".") })
	{
		std::vector<std::filesystem::path> refused;
		FString why;
		EXPECT_FALSE(ParseMaterialUseFiles(bad, dir, refused, why)) << FString(bad).CStr();
		EXPECT_FALSE(why.IsEmpty()) << FString(bad).CStr();
	}

	static constexpr SMigrationStep table[] = {
		{ "first", "M4", true, {}, &RunFirst },
		{ "docs", "M7", true, DocsParts }
	};
	SetMigrationStepsForTest(table);
	SMigrateContext context = FakeContext(dir, true);
	context.MaterialUseFiles = files;
	ASSERT_TRUE(PlanAndRun({}, context));
	ASSERT_EQ(FakeRuns.size(), 2u);
	for (const SFakeRun& run : FakeRuns)
	{
		EXPECT_EQ(run.MaterialUses, files) << run.Step.CStr();
		EXPECT_TRUE(run.bDryRun) << run.Step.CStr();
	}
}
