// The commands about files (Assets/Meta/PlanFiles.cpp), through AssetCommands_T over a registry whose lifecycle repairs, and a
// recording provider. Invariants:
// - each command does what its plan says and leaves nothing for the repairs; undo gives the tree back byte for byte and redo
//   what the command had made; a process killed after any step of it leaves what the next start finishes;
// - a move takes along what the asset needs, its meta, its companions, a folder's rule files, and remembers the old path and
//   the old primary name; it lists who names the files by path and what stays behind, and refuses the whole of a folder that
//   it cannot list, that holds a link, or whose name is taken;
// - a copy is an asset of its own: no reference of a copied folder leads out of it to an original;
// - an import keeps the identity that a file brings unless somebody here has it, and one refused file keeps no other;
// - a new document holds its header and nothing that equals a default, and is valid;
// - what a refused command would do is not done, not even in part, and a plan is made for the files as they were read: one that
//   somebody saved since is neither moved nor trashed by it, but by the plan that is made again.
// Seen failing: see the cases. Every wait bounded.
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "Assets/Meta/FileCommandsTestUtils.h"
#include "TestProcess.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Meta/AssetCommandPlanners.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Meta/DocumentWriters.h"
#include "Assets/Meta/IdLedger.h"
#include "Assets/Meta/Validation.h"
#include "Containers/String.h"
#include "Platform/FileMove.h"
#include "Platform/Platform.h"


#if FRT_WITH_DEV_TOOLS
FRT_REFLECT_STRUCT(frt::test::files::Relic_D, meta::DataAsset)
	FRT_FIELD(Age)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test::files::Loot_D, meta::TableRow)
	FRT_FIELD(Count)
	FRT_FIELD(Weapon)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(frt::test::files::Weapon_D, meta::Primary("FileWeapon"))
	FRT_FIELD(Damage)
	FRT_FIELD(Twin)
	FRT_FIELD(Spare)
	FRT_FIELD(Icon)
FRT_REFLECT_END()


using namespace frt;
using namespace frt::assets;
using namespace frt::test::files;


namespace
{
// Files with each GUID that a meta of them has written as that meta's path: what two runs that draw random ones have in common.
Files_D NameIdentities (const Files_D& Files)
{
	std::vector<std::pair<FString, FString>> names;
	for (const auto& [path, text] : Files)
	{
		const SStringSplit split = text.View().SplitFirst("\nGuid: ");
		if (path.EndsWith(".meta") && split.bFound)
		{
			names.emplace_back(FString(split.Right.SplitFirst('\n').Left), FString::Format("<{}>", path));
		}
	}
	Files_D named = Files;
	for (auto& [path, text] : named)
	{
		for (const auto& [guid, name] : names)
		{
			text = text.Replace(guid, name);
		}
	}
	return named;
}

// "Kind path" or "Kind path -> to", for each step.
std::vector<FString> GetSteps (const AssetCommandPlan_D& Plan)
{
	std::vector<FString> steps;
	for (const SAssetOpStep& step : Plan.Op.Steps)
	{
		steps.push_back(
			step.ToPath.IsEmpty()
				? FString::Format("{} {}", enum_::ToString(step.Kind), step.Path)
				: FString::Format("{} {} -> {}", enum_::ToString(step.Kind), step.Path, step.ToPath));
	}
	return steps;
}

std::vector<FString> GetUses (const AssetCommandPlan_D& Plan)
{
	std::vector<FString> uses;
	for (const AssetUse_D& use : Plan.Uses)
	{
		static constexpr const char* kKinds[] = { "Reference", "Path", "Row", "Code" };
		uses.push_back(
			FString::Format("{} {} {}", FStringView(kKinds[static_cast<uint32>(use.Kind)]), use.UserPath, use.Where));
	}
	return uses;
}

// What a plan says of files that lose their comments: "'a', 'b'".
FString NameLostComments (FStringView Files)
{
	return FString::Format(
		"The # comments go in {}: a file that the engine writes keeps none, only what stands under $note.", Files);
}

// The command's name with one note, as whoever was asked nothing reads it, and the note as a problem.
void ExpectNoted (const AssetCommandOutcome_D& Outcome, FStringView Note)
{
	EXPECT_EQ(Outcome.State, AssetCommandState_E::Applied) << FileWorld_T::Describe(Outcome).CStr();
	EXPECT_TRUE(Outcome.Text.Contains(FString::Format(" Note: {}", Note))) << Outcome.Text.CStr();
	ASSERT_EQ(Outcome.Problems.size(), 1u) << FileWorld_T::Describe(Outcome).CStr();
	EXPECT_EQ(Outcome.Problems[0].Severity, ESeverity::Warning);
	EXPECT_EQ(Outcome.Problems[0].Message, Note);
}


// The meta of the asset Number as a merge leaves it whose two sides changed the labels.
FString MakeConflictedMeta (uint8 Number)
{
	return FString::Format(
		"FormatVersion: 1\nGuid: {}\nLabels:\n<<<<<<< HEAD\n  - Наша\n=======\n  - Їхня\n>>>>>>> гілка\n",
		MakeId(Number).ToString());
}


// A document as a merge leaves it whose two sides changed one field.
constexpr FStringLiteral kConflicted =
	"$type: FilesTest.Weapon\n<<<<<<< HEAD\nIcon: /Project/Дерево.png\n=======\nIcon: null\n>>>>>>> гілка\n";


// The planner of Command's kind, for a test that has to stand between it and the operation.
bool PlanFiles (
	const FileWorld_T& World,
	const CAssetWriter& Writer,
	const CRegistryView& View,
	const SAssetCommand& Command,
	AssetCommandPlan_D& Out)
{
	PlanContext_H context;
	context.View = &View;
	context.Mounts = &World.Tree.Mounts;
	context.Rules = &World.Registry->GetRules();
	context.Writer = &Writer;
	switch (Command.Kind)
	{
		case AssetCommandKind_E::Move: return PlanMove(context, Command, Out);
		case AssetCommandKind_E::Delete: return PlanDelete(context, Command, Out);
		case AssetCommandKind_E::Duplicate: return PlanDuplicate(context, Command, Out);
		case AssetCommandKind_E::Create: return PlanCreate(context, Command, Out);
		case AssetCommandKind_E::NewFolder: return PlanNewFolder(context, Command, Out);
		case AssetCommandKind_E::Import: return PlanImport(context, Command, Out);
		case AssetCommandKind_E::SetMeta: return PlanSetMeta(context, Command, Out);
		default: return false;
	}
}


// NOLINTNEXTLINE(naming): TEST_P names the suite by the fixture
class FileCommandTest : public ::testing::TestWithParam<Case_D>
{};
}


// Every command: done, undone and done again; and nothing is left for the lifecycle to repair, by any of the three.
TEST_P(FileCommandTest, IsUndoneAndRedoneByteForByteAndLeavesNothingToRepair)
{
	FileWorld_T world("Туди й назад");
	world.WriteProject();
	const SAssetCommand command = GetParam().Make(world);
	world.Open();
	const Files_D before = world.Capture();
	const std::vector<FString> problems = world.GetProblems();
	EXPECT_EQ(problems, std::vector<FString> {});

	(void)world.Do(command);
	const Files_D after = world.Capture();
	EXPECT_NE(DescribeDifference(before, after), "") << "it did nothing";
	EXPECT_EQ(world.GetProblems(ESeverity::Error), std::vector<FString> {});

	world.Undo();
	EXPECT_EQ(DescribeDifference(before, world.Capture()), "");
	world.ExpectQuiet();
	EXPECT_EQ(world.GetProblems(), std::vector<FString> {});
	EXPECT_EQ(world.Commands->Undo(), 0u);

	world.Redo();
	EXPECT_EQ(DescribeDifference(after, world.Capture()), "");
	world.ExpectQuiet();
	world.Undo();
	EXPECT_EQ(DescribeDifference(before, world.Capture()), "");
}

// Every command stopped after each of its steps, as a process that dies there leaves it: the next start finishes it, before its
// first scan, and what is there then is what a whole run makes.
TEST_P(FileCommandTest, IsFinishedByTheNextStartWhereverAProcessDiesInIt)
{
	Files_D whole;
	{
		FileWorld_T world("Ціле");
		world.WriteProject();
		const SAssetCommand command = GetParam().Make(world);
		world.Open();
		(void)world.Do(command);
		whole = NameIdentities(world.Capture());
	}
	uint32 stops = 0u;
	for (bool bStopped = true; bStopped; ++stops)
	{
		SCOPED_TRACE(stops);
		ASSERT_LT(stops, 64u);
		FileWorld_T world("Вбите");
		world.WriteProject();
		const SAssetCommand command = GetParam().Make(world);
		world.Open();
		const Files_D before = world.Capture();
		world.Registry->GetRepairs()->GetWriter()->SetStopAfterStepForTest(stops);
		const AssetCommandOutcome_D outcome = world.Run(command);
		bStopped = outcome.State != AssetCommandState_E::Applied;
		if (stops == 0u)
		{
			EXPECT_TRUE(bStopped);
			EXPECT_EQ(DescribeDifference(before, world.Capture()), "") << "only the journal knows of it";
		}
		world.Close();
		world.Open();
		EXPECT_EQ(DescribeDifference(whole, NameIdentities(world.Capture())), "");
		world.ExpectQuiet();
		EXPECT_EQ(world.GetProblems(ESeverity::Error), std::vector<FString> {});
	}
	EXPECT_GT(stops, 1u);
}

// A refusal of the provider before the first step that writes: nothing is written, and the outcome names the reason in its
// words. (Fails when a move or a deletion that is refused at its first file ends as one that is done in part.)
TEST_P(FileCommandTest, WritesNothingThatTheProviderRefuses)
{
	const FStringView name = GetParam().Name;
	std::set<FString> refused;
	for (const auto& [call, kind] : {
		std::pair { "CheckOut", EAssetOpStep::WriteFile }, std::pair { "Move", EAssetOpStep::Move },
		std::pair { "Delete", EAssetOpStep::Trash }
	})
	{
		SCOPED_TRACE(call);
		FileWorld_T world("Відмова");
		world.WriteProject();
		const SAssetCommand command = GetParam().Make(world);
		world.Open();
		const std::vector<SAssetOpStep> steps = world.Plan(command).Op.Steps;
		const Files_D before = world.Capture();
		world.Tree.Vcs.ClearCalls();
		world.Tree.Vcs.Refuse(call, EVcsError::LockedByOther, "locked by Олена");
		const AssetCommandOutcome_D outcome = world.Run(command);
		const bool bAsked = std::ranges::any_of(
			world.Tree.Vcs.GetWriteCalls(), [call] (const auto& Call) { return Call.Name == FStringView(call); });
		const auto first = std::ranges::find_if(
			steps, [] (const SAssetOpStep& Step) { return Step.Kind != EAssetOpStep::MakeFolder; });   // it is given back
		const bool bFirst = FStringView(call) == "CheckOut" || (first != steps.end() && first->Kind == kind);
		if (!bAsked || !bFirst)
		{
			continue;   // it does not ask for it, or has written files then: the writer's own tests are about that
		}
		refused.insert(call);
		EXPECT_EQ(outcome.State, AssetCommandState_E::Refused) << world.Describe(outcome).CStr();
		EXPECT_TRUE(world.Describe(outcome).Contains("Олена")) << world.Describe(outcome).CStr();
		EXPECT_EQ(DescribeDifference(before, world.Capture()), "");
		EXPECT_EQ(world.Commands->DescribeUndo(), "");
	}
	// That each of the three was refused to somebody.
	EXPECT_TRUE(name != "SetMeta" || refused.contains("CheckOut"));
	EXPECT_TRUE(name != "MoveModel" || refused.contains("Move"));
	EXPECT_TRUE(name != "DeleteFolder" || refused.contains("Delete"));
}

// A plan is for the files as it read them. By a plan that is not made again (MaxReplans 0) a file that somebody saved since is
// neither moved, trashed nor written over, and nothing else is done; a command plans again, for the file as it is then. (Fails
// when a step has no hash of its file.)
TEST_P(FileCommandTest, LeavesAFileAloneThatSomebodySavedAfterThePlan)
{
	FileWorld_T world("Встиг зберегти");
	world.WriteProject();
	const SAssetCommand command = GetParam().Make(world);
	world.Open();
	uint32 changed = 0u;
	Files_D saved;
	AssetOpOutcome_D outcome;
	bool bOver = false;
	AssetOpRequest_D request;
	request.Mount = ProjectMountId;
	request.Make = [&] (
		const CAssetWriter& Writer,
		const CRegistryView& View,
		SAssetOp& OutOp,
		std::vector<SDiagnostic>& OutProblems)
	{
		AssetCommandPlan_D plan;
		const bool bPlanned = PlanFiles(world, Writer, View, command, plan)
			&& HashStepFiles(plan.Op, world.Tree.Mounts, &View, OutProblems);
		OutOp = std::move(plan.Op);
		for (const SAssetOpStep& step : OutOp.Steps)
		{
			const bool bOver = step.Prior == EAssetOpPrior::Holds;
			const FString& file = bOver && !step.ToPath.IsEmpty() ? step.ToPath : step.Path;
			const bool bReads = step.Kind == EAssetOpStep::Move || step.Kind == EAssetOpStep::Trash || bOver;
			if (bReads && !file.EndsWith(".meta") && world.Tree.Exists(file))
			{
				world.Tree.Write(file, world.Tree.Read(file) + "\n# saved a moment ago\n");
				++changed;
				break;
			}
		}
		saved = world.Capture();
		return bPlanned;
	};
	request.OnDone = [&] (const AssetOpOutcome_D& Outcome)
	{
		outcome = Outcome;
		bOver = true;
	};
	(void)world.Registry->GetRepairs()->SubmitOp(std::move(request));
	ASSERT_TRUE(world.Registry->GetRepairs()->WaitForOps([&bOver] { return bOver; }, 60.0));
	if (changed == 0u)
	{
		return;   // it only makes new files
	}
	EXPECT_EQ(outcome.State, AssetOpState_E::NotApplied);
	EXPECT_EQ(DescribeDifference(saved, world.Capture()), "");
}

INSTANTIATE_TEST_SUITE_P(
	PlanFiles,
	FileCommandTest,
	::testing::ValuesIn(MakeCases()),
	[] (const ::testing::TestParamInfo<Case_D>& Info) { return Info.param.Name; });


// ---------------- Move ----------------

// The meta, the buffer without a record and the folder's rules go along; the model still finds its texture, so nobody is named.
TEST(PlanFilesTest, AMovedFolderTakesEverythingAlong)
{
	FileWorld_T world("Уся тека");
	world.WriteProject();
	world.Open();
	const SAssetCommand command =
		MakeCommand(AssetCommandKind_E::Move, { OfPath("/Project/Модель", "/Project/Речі/Ящики") });
	const AssetCommandPlan_D plan = world.Plan(command);
	EXPECT_TRUE(plan.Refusals.empty()) << world.Describe(plan).CStr();
	EXPECT_EQ(GetUses(plan), std::vector<FString> {});
	EXPECT_EQ(plan.LeftBehind, std::vector<FString> {});
	(void)world.Do(command);
	for (const char* file :
		{ "Ящик.gltf", "Ящик.gltf.meta", "Ящик.bin", "Assets.yml", "читай.xyz", "Текстури/Кора.png" })
	{
		EXPECT_TRUE(world.Tree.Exists(FString::Format("/Project/Речі/Ящики/{}", FStringView(file)))) << file;
	}
	EXPECT_FALSE(platform::Stat(world.Tree.Abs("/Project/Модель")).has_value()) << "the empty folders went too";
	EXPECT_EQ(world.GuidAt("/Project/Речі/Ящики/Текстури/Кора.png"), MakeId(6u));
	EXPECT_EQ(
		world.MetaOf("/Project/Речі/Ящики/Ящик.gltf").FormerPaths,
		std::vector<FString> { "/Project/Модель/Ящик.gltf" });
}

// Whoever names a folder by its path hears where it goes before it is there, and an undo takes it back. (Fails when the moves are
// told at the end only, when an undo tells those of its command, and when they come in the command's order there.)
TEST(PlanFilesTest, AMoveSaysWhereItsFoldersGoAndAnUndoWhereTheyComeBackTo)
{
	FileWorld_T world("Куди теки");
	world.WriteProject();
	world.Open();
	using Steps_T = std::vector<FolderStep_D>;
	const Steps_T there = { { "/Project/Модель", "/Project/Речі/Ящики" }, { "/Project/Зброя", "/Project/Луки" } };
	const Steps_T back = { { "/Project/Луки", "/Project/Зброя" }, { "/Project/Речі/Ящики", "/Project/Модель" } };
	const auto expectMoved = [&world] (uint64 Ticket, const Steps_T& Steps)
	{
		const AssetCommandOutcome_D before = world.Commands->GetOutcome(Ticket);
		EXPECT_NE(before.State, AssetCommandState_E::Applied);
		EXPECT_EQ(before.Moved, Steps);
		const AssetCommandOutcome_D after = world.Commands->WaitFor(Ticket);
		EXPECT_EQ(after.State, AssetCommandState_E::Applied) << world.Describe(after).CStr();
		EXPECT_EQ(after.Moved, Steps);
	};
	expectMoved(
		world.Commands->Submit(MakeCommand(
			AssetCommandKind_E::Move,
			{
				OfPath(there[0].From, there[0].To), OfAsset(1u, "/Project/Речі/Дерево.png"),
				OfPath(there[1].From, there[1].To)
			})),
		there);
	expectMoved(world.Commands->Undo(), back);
	expectMoved(world.Commands->Redo(), there);
	EXPECT_EQ(world.Do(MakeCommand(AssetCommandKind_E::Duplicate, { OfPath("/Project/Луки") })).Moved, Steps_T {});
}

// A model that goes alone loses sight of its texture, and a texture that goes alone is lost to its model; "Move together" takes
// both, at their places to each other. (Fails when the plan lists by GUID edges, and when the set is not closed.)
TEST(PlanFilesTest, AMoveNamesWhoUsesTheFilesByPathAndTakesThemTogether)
{
	FileWorld_T world("Разом");
	world.WriteProject();
	// Whoever names a file by its GUID misses nothing, and has no reason to come along.
	world.WriteAsset(
		"/Project/Зброя/Плакат.frt", FString::Format("$type: FilesTest.Weapon\nIcon: {}\n", FileWorld_T::RefTo(6u)),
		40u);
	world.Open();
	const AssetCommandPlan_D model =
		world.Plan(MakeCommand(AssetCommandKind_E::Move, { OfAsset(5u, "/Project/Нове/Ящик.gltf") }));
	EXPECT_EQ(GetUses(model), std::vector<FString> {});
	EXPECT_EQ(model.LeftBehind, std::vector<FString> { "/Project/Модель/Текстури/Кора.png" });
	EXPECT_EQ(
		GetSteps(model),
		(std::vector<FString> {
			"MakeFolder /Project/Нове", "Move /Project/Модель/Ящик.gltf -> /Project/Нове/Ящик.gltf",
			"Move /Project/Модель/Ящик.gltf.meta -> /Project/Нове/Ящик.gltf.meta",
			"Move /Project/Модель/Ящик.bin -> /Project/Нове/Ящик.bin", "WriteFile /Project/Нове/Ящик.gltf.meta"
		}));

	SAssetCommand texture = MakeCommand(AssetCommandKind_E::Move, { OfAsset(6u, "/Project/Нове/Кора.png") });
	const AssetCommandPlan_D alone = world.Plan(texture);
	ASSERT_EQ(alone.Uses.size(), 1u);
	EXPECT_EQ(alone.Uses[0].UserPath, "/Project/Модель/Ящик.gltf");
	EXPECT_EQ(alone.Uses[0].Kind, AssetUseKind_E::Path);
	EXPECT_EQ(alone.Uses[0].User.Guid, MakeId(5u));

	texture.Options.bMoveTogether = true;
	const AssetCommandPlan_D together = world.Plan(texture);
	EXPECT_TRUE(together.Refusals.empty()) << world.Describe(together).CStr();
	EXPECT_EQ(GetUses(together), std::vector<FString> {});
	EXPECT_EQ(together.LeftBehind, std::vector<FString> {});
	const Files_D before = world.Capture();
	(void)world.Do(texture);
	EXPECT_EQ(world.PathOf(MakeId(5u)), "/Project/Нове/Ящик.gltf");
	EXPECT_EQ(world.PathOf(MakeId(6u)), "/Project/Нове/Текстури/Кора.png");
	EXPECT_EQ(world.PathOf(MakeId(40u)), "/Project/Зброя/Плакат.frt");
	EXPECT_TRUE(world.Tree.Exists("/Project/Нове/Ящик.bin"));
	world.Undo();
	EXPECT_EQ(DescribeDifference(before, world.Capture()), "");

	// A new name cannot be followed by a URI.
	SAssetCommand rename = MakeCommand(AssetCommandKind_E::Move, { OfAsset(6u, "/Project/Модель/Текстури/Дуб.png") });
	EXPECT_EQ(world.Plan(rename).Uses.size(), 1u) << "asked at once after the undo, whose files are read again";
	rename.Options.bMoveTogether = true;
	EXPECT_EQ(world.Run(rename).State, AssetCommandState_E::Refused);
}

// What would come along lies in the folder already that the others go to, so there is nothing to offer: the plan says why, in
// the words of the refusal, before anybody asks for it. (Fails when only the refusal afterwards knows.)
TEST(PlanFilesTest, ThePlanSaysWhyNothingCanComeAlong)
{
	FileWorld_T world("Нема куди");
	world.WriteProject();
	world.WriteAsset("/Project/Бочки/Бочка.gltf", MakeGltfText("Бочка.bin", "Барви/Обруч.png"), 7u);
	world.Tree.Write("/Project/Бочки/Бочка.bin", "4321");
	world.WriteAsset("/Project/Бочки/Барви/Обруч.png", MakePngText(21u), 8u);
	world.Open();
	const SAssetCommand moved = MakeCommand(AssetCommandKind_E::Move, { OfAsset(6u, "/Project/Модель/Кора.png") });
	const SAssetCommand copied = MakeCommand(
		AssetCommandKind_E::Duplicate, { OfAsset(5u, "/Project/Ящик.gltf"), OfAsset(7u, "/Project/Бочка.gltf") });
	for (SAssetCommand command : { moved, copied })
	{
		const AssetCommandPlan_D plan = world.Plan(command);
		EXPECT_TRUE(plan.Refusals.empty()) << world.Describe(plan).CStr();
		EXPECT_TRUE(!plan.Uses.empty() || plan.LeftBehind.size() == 2u) << world.Describe(plan).CStr();
		EXPECT_TRUE(plan.WhyNotTogether.EndsWith("already, and only another folder can take all of it"))
			<< plan.WhyNotTogether.CStr();
		command.Options.bMoveTogether = true;
		const AssetCommandPlan_D together = world.Plan(command);
		ASSERT_EQ(together.Refusals.size(), 1u) << world.Describe(together).CStr();
		EXPECT_EQ(together.Refusals.front().Message, plan.WhyNotTogether);
	}
	SAssetCommand elsewhere = copied;
	elsewhere.Items[0].To = "/Project/Нове/Ящик.gltf";
	elsewhere.Items[1].To = "/Project/Нове/Бочка.gltf";
	EXPECT_EQ(world.Plan(elsewhere).WhyNotTogether, "");
	EXPECT_EQ(
		world.Plan(MakeCommand(AssetCommandKind_E::Move, { OfAsset(6u, "/Project/Нове/Кора.png") })).WhyNotTogether,
		"");
}

// An image that comes back to where its model looks for it is a move like any other: nothing is asked, and nothing has to come
// along. (Fails when the link is measured from where the image lies now, and when "together" gathers the model all the same: that
// built the model's folder into itself, and the model had lost both its image and its buffer.)
TEST(PlanFilesTest, AnImageThatGoesBackBesideItsModelIsSimplyMoved)
{
	FileWorld_T world("Назад до моделі");
	world.WriteProject();
	world.Open();
	const Files_D before = world.Capture();
	(void)world.Do(MakeCommand(AssetCommandKind_E::Move, { OfAsset(6u, "/Project/Склад/Кора.png") }));
	const Files_D away = world.Capture();
	SAssetCommand back = MakeCommand(AssetCommandKind_E::Move, { OfAsset(6u, "/Project/Модель/Текстури/Кора.png") });
	const std::vector<FString> steps = GetSteps(world.Plan(back));
	for (const bool bTogether : { false, true })
	{
		SCOPED_TRACE(bTogether);
		back.Options.bMoveTogether = bTogether;
		const AssetCommandPlan_D plan = world.Plan(back);
		EXPECT_TRUE(plan.Refusals.empty()) << world.Describe(plan).CStr();
		EXPECT_EQ(GetUses(plan), std::vector<FString> {}) << "nothing breaks, so there is nothing to ask";
		EXPECT_EQ(plan.LeftBehind, std::vector<FString> {});
		EXPECT_EQ(plan.GoAlong, std::vector<FString> {});
		EXPECT_EQ(plan.WhyNotTogether, "");
		EXPECT_EQ(plan.Notes, std::vector<FString> {});
		EXPECT_EQ(GetSteps(plan), steps);
		(void)world.Do(back);
		EXPECT_EQ(
			DescribeDifference(before, world.Capture()),
			"changed: /Project/Модель/Текстури/Кора.png.meta\nnew: /Project/Склад/\n");
		EXPECT_EQ(world.GetProblems(), std::vector<FString> {});
		world.Undo();
		EXPECT_EQ(DescribeDifference(away, world.Capture()), "");
	}

	// And so is the folder that it lies in.
	world.Undo();
	(void)world.Do(MakeCommand(AssetCommandKind_E::Move, { OfPath("/Project/Модель/Текстури", "/Project/Склад") }));
	SAssetCommand folder =
		MakeCommand(AssetCommandKind_E::Move, { OfPath("/Project/Склад", "/Project/Модель/Текстури") });
	EXPECT_EQ(GetUses(world.Plan(folder)), std::vector<FString> {});
	folder.Options.bMoveTogether = true;
	(void)world.Do(folder);
	EXPECT_EQ(DescribeDifference(before, world.Capture()), "changed: /Project/Модель/Текстури/Кора.png.meta\n");
}

// A model may spell the path of its image otherwise than the disk does, which finds it all the same. So the image goes back, and
// what lies where a copy looks serves it. (Fails when the paths are compared byte for byte: the model was asked about, and
// "together" was refused with "move it back there first" to whoever did just that.)
TEST(PlanFilesTest, ALinkInOtherLettersLeadsToTheSameFile)
{
	FileWorld_T world("Малими літерами");
	world.WriteProject();
	world.WriteAsset("/Project/Модель/Ящик.gltf", MakeGltfText("Ящик.bin", "текстури/кора.png"), 5u);
	world.Open();
	const Files_D before = world.Capture();
	(void)world.Do(MakeCommand(AssetCommandKind_E::Move, { OfAsset(6u, "/Project/Нове/Текстури/Кора.png") }));
	const Files_D away = world.Capture();
	SAssetCommand back = MakeCommand(AssetCommandKind_E::Move, { OfAsset(6u, "/Project/Модель/Текстури/Кора.png") });
	for (const bool bTogether : { false, true })
	{
		SCOPED_TRACE(bTogether);
		back.Options.bMoveTogether = bTogether;
		const AssetCommandPlan_D plan = world.Plan(back);
		EXPECT_TRUE(plan.Refusals.empty()) << world.Describe(plan).CStr();
		EXPECT_EQ(GetUses(plan), std::vector<FString> {});
		EXPECT_EQ(plan.GoAlong, std::vector<FString> {});
		EXPECT_EQ(world.Run(back).State, AssetCommandState_E::Applied);
		EXPECT_EQ(
			DescribeDifference(before, world.Capture()),
			"changed: /Project/Модель/Текстури/Кора.png.meta\nnew: /Project/Нове/\nnew: /Project/Нове/Текстури/\n");
		world.Undo();
		EXPECT_EQ(DescribeDifference(away, world.Capture()), "");
	}

	// The model into the folder where it finds the image now, and a copy of it there.
	const AssetCommandItem_D there = OfAsset(5u, "/Project/Нове/Ящик.gltf");
	for (const AssetCommandKind_E kind : { AssetCommandKind_E::Move, AssetCommandKind_E::Duplicate })
	{
		SCOPED_TRACE(kind == AssetCommandKind_E::Move ? "move" : "copy");
		EXPECT_EQ(world.Plan(MakeCommand(kind, { there })).LeftBehind, std::vector<FString> {});
		const AssetCommandPlan_D both = world.Plan(MakeCommand(
			kind, { OfAsset(5u, "/Project/Інше/Ящик.gltf"), OfAsset(6u, "/Project/Інше/Текстури/Кора.png") }));
		EXPECT_EQ(both.LeftBehind, std::vector<FString> {});
		EXPECT_EQ(GetUses(both), std::vector<FString> {});
	}
}

// What a model finds in place of an image that stays behind may come there by the same command: it is named as one that lay there
// before. (Fails when only what is there now is looked at: the model has a stranger's image, and nobody says so.)
TEST(PlanFilesTest, AFileThatComesInThePlaceOfOneLeftBehindIsNamed)
{
	FileWorld_T world("Чужа кора");
	world.WriteProject();
	world.WriteAsset("/Project/Чуже/Кора.png", MakePngText(40u), 7u);
	world.WriteAsset("/Project/Нове/Текстури/Кора.png", MakePngText(50u), 8u);
	world.Open();
	const FString own = "/Project/Модель/Текстури/Кора.png";
	const std::map<FString, FString> coming = { { own, "/Project/Інше/Текстури/Кора.png" } };
	for (const AssetCommandKind_E kind : { AssetCommandKind_E::Move, AssetCommandKind_E::Duplicate })
	{
		SCOPED_TRACE(kind == AssetCommandKind_E::Move ? "move" : "copy");
		const AssetCommandPlan_D plan = world.Plan(MakeCommand(
			kind, { OfAsset(5u, "/Project/Інше/Ящик.gltf"), OfAsset(7u, "/Project/Інше/Текстури/Кора.png") }));
		EXPECT_EQ(plan.LeftBehind, std::vector<FString> { own });
		EXPECT_EQ(plan.Instead, coming);
		EXPECT_EQ(DescribeInstead(plan, own), "uses the 'Кора.png' that goes there too");
		const AssetCommandPlan_D there = world.Plan(MakeCommand(kind, { OfAsset(5u, "/Project/Нове/Ящик.gltf") }));
		EXPECT_EQ(DescribeInstead(there, own), "uses the 'Кора.png' that is there already");
	}
	// What lies there leaves with the same command, and nothing comes.
	const AssetCommandPlan_D gone = world.Plan(MakeCommand(
		AssetCommandKind_E::Move, { OfAsset(5u, "/Project/Нове/Ящик.gltf"), OfAsset(8u, "/Project/Дуб.png") }));
	EXPECT_EQ(gone.LeftBehind, std::vector<FString> { own });
	EXPECT_EQ(gone.Instead, (std::map<FString, FString> {}));
}

// Where one of those that would come along lies already, or below it, "together" would build that folder into itself: it is
// refused, and names the file. (Fails when only the folder that holds all of them is no target.)
TEST(PlanFilesTest, NothingComesAlongIntoTheFolderWhereItsPartnerLies)
{
	FileWorld_T world("Партнер уже там");
	world.WriteProject();
	world.WriteAsset("/Project/Меблі/Столи/Стіл.gltf", MakeGltfText("Стіл.bin", "../Спільне/Дуб.png"), 7u);
	world.Tree.Write("/Project/Меблі/Столи/Стіл.bin", "abcd");
	world.WriteAsset("/Project/Меблі/Спільне/Дуб.png", MakePngText(30u), 8u);
	world.Open();
	const Files_D before = world.Capture();


	struct Target_D
	{
		const char* What;
		AssetCommandItem_D Item;
		const char* Why;
	};


	const Target_D cases[] = {
		{
			"the image beside its model, and not where that looks for it",
			OfAsset(6u, "/Project/Модель/Кора.png"),
			"'/Project/Модель/Ящик.gltf' lies in '/Project/Модель' already, and only another folder can take all of it"
		},
		{
			"the model into the folder of its image", OfAsset(5u, "/Project/Модель/Текстури/Ящик.gltf"),
			"'/Project/Модель/Текстури/Кора.png' lies in '/Project/Модель/Текстури' already, and only another folder can take "
			"all of it"
		},
		{
			"the image into the folder of its model", OfAsset(8u, "/Project/Меблі/Столи/Дуб.png"),
			"'/Project/Меблі/Столи/Стіл.gltf' lies in '/Project/Меблі/Столи' already, and only another folder can take all of it"
		},
		{
			"the folder of the image into that of the model",
			OfPath("/Project/Меблі/Спільне", "/Project/Меблі/Столи/Спільне"),
			"'/Project/Меблі/Столи/Стіл.gltf' lies in '/Project/Меблі/Столи' already, and only another folder can take all of it"
		},
		{
			"the image deeper into its own folder", OfAsset(8u, "/Project/Меблі/Спільне/Дерево/Дуб.png"),
			"'/Project/Меблі/Спільне' would go into itself, and only another folder can take all of it"
		},
	};
	for (const Target_D& one : cases)
	{
		SCOPED_TRACE(one.What);
		SAssetCommand command = MakeCommand(AssetCommandKind_E::Move, { one.Item });
		const AssetCommandPlan_D plan = world.Plan(command);
		EXPECT_TRUE(plan.Refusals.empty()) << world.Describe(plan).CStr();
		EXPECT_EQ(plan.WhyNotTogether, one.Why);
		command.Options.bMoveTogether = true;
		const AssetCommandPlan_D together = world.Plan(command);
		ASSERT_EQ(together.Refusals.size(), 1u) << world.Describe(together).CStr();
		EXPECT_EQ(together.Refusals.front().Message, one.Why);
		EXPECT_TRUE(FStringView(one.Why).Contains(together.Refusals.front().Subject))
			<< together.Refusals.front().Subject.CStr();
		EXPECT_EQ(world.Run(command).State, AssetCommandState_E::Refused);
		EXPECT_EQ(DescribeDifference(before, world.Capture()), "");
	}

	// Up out of its folder, and down into a new one below it, all of it can go: nothing lies on the way.
	SAssetCommand up = MakeCommand(AssetCommandKind_E::Move, { OfAsset(8u, "/Project/Дуб.png") });
	up.Options.bMoveTogether = true;
	(void)world.Do(up);
	EXPECT_EQ(world.PathOf(MakeId(7u)), "/Project/Столи/Стіл.gltf");
	EXPECT_EQ(world.PathOf(MakeId(8u)), "/Project/Спільне/Дуб.png");
	EXPECT_EQ(world.GetProblems(), std::vector<FString> {});
	world.Undo();
	SAssetCommand down = MakeCommand(AssetCommandKind_E::Move, { OfAsset(8u, "/Project/Меблі/Старі/Дуб.png") });
	down.Options.bMoveTogether = true;
	(void)world.Do(down);
	EXPECT_EQ(world.PathOf(MakeId(7u)), "/Project/Меблі/Старі/Столи/Стіл.gltf");
	EXPECT_EQ(world.PathOf(MakeId(8u)), "/Project/Меблі/Старі/Спільне/Дуб.png");
	EXPECT_EQ(world.GetProblems(), std::vector<FString> {});
	world.Undo();
	EXPECT_EQ(DescribeDifference(before, world.Capture()), "");
}

// A model finds an image that was moved by the path that it had. In another folder it looks for it at another path, which the
// image never had: the plan says that it would be lost, whether they go together or the model alone, or as a copy. (Fails when
// the link is measured from where the image lies now.)
TEST(PlanFilesTest, WhatIsFoundByItsOldPathIsLostInAnotherFolder)
{
	FileWorld_T world("Старим шляхом");
	world.WriteProject();
	world.Open();
	(void)world.Do(MakeCommand(AssetCommandKind_E::Move, { OfAsset(6u, "/Project/Склад/Кора.png") }));
	const Files_D before = world.Capture();
	constexpr FStringLiteral kWhy =
		"'/Project/Модель/Ящик.gltf' finds '/Project/Склад/Кора.png' only by its old path, "
		"'/Project/Модель/Текстури/Кора.png': move it back there first";
	for (const AssetCommandKind_E kind : { AssetCommandKind_E::Move, AssetCommandKind_E::Duplicate })
	{
		SCOPED_TRACE(kind == AssetCommandKind_E::Move ? "move" : "copy");
		SAssetCommand model = MakeCommand(kind, { OfAsset(5u, "/Project/Нове/Ящик.gltf") });
		const AssetCommandPlan_D plan = world.Plan(model);
		EXPECT_EQ(plan.LeftBehind, std::vector<FString> { "/Project/Склад/Кора.png" });
		EXPECT_EQ(plan.WhyNotTogether, kWhy);
		model.Options.bMoveTogether = true;
		const AssetCommandPlan_D together = world.Plan(model);
		ASSERT_EQ(together.Refusals.size(), 1u) << world.Describe(together).CStr();
		EXPECT_EQ(together.Refusals.front().Message, kWhy);
	}
	// Both at once lose each other too, and a copy beside the original loses nothing.
	EXPECT_EQ(
		GetUses(world.Plan(MakeCommand(
			AssetCommandKind_E::Move,
			{ OfAsset(5u, "/Project/Нове/Модель/Ящик.gltf"), OfAsset(6u, "/Project/Нове/Склад/Кора.png") }))).size(),
		1u);
	EXPECT_EQ(
		world.Plan(MakeCommand(AssetCommandKind_E::Duplicate, { OfAsset(5u) })).LeftBehind, std::vector<FString> {});
	EXPECT_EQ(DescribeDifference(before, world.Capture()), "");
}

// As a move does: a copy goes with its files to a folder that holds none of them.
TEST(PlanFilesTest, NothingIsCopiedAlongIntoTheFolderWhereItLies)
{
	FileWorld_T world("Копія до партнера");
	world.WriteProject();
	world.WriteAsset("/Project/Меблі/Столи/Стіл.gltf", MakeGltfText("Стіл.bin", "../Спільне/Дуб.png"), 7u);
	world.Tree.Write("/Project/Меблі/Столи/Стіл.bin", "abcd");
	world.WriteAsset("/Project/Меблі/Спільне/Дуб.png", MakePngText(30u), 8u);
	world.Open();
	const Files_D before = world.Capture();
	SAssetCommand copy =
		MakeCommand(AssetCommandKind_E::Duplicate, { OfAsset(7u, "/Project/Меблі/Спільне/Глибше/Стіл.gltf") });
	EXPECT_EQ(
		world.Plan(copy).WhyNotTogether,
		"'/Project/Меблі/Спільне' would go into itself, and only another folder can take all of it");
	copy.Options.bMoveTogether = true;
	EXPECT_EQ(world.Run(copy).State, AssetCommandState_E::Refused);
	EXPECT_EQ(DescribeDifference(before, world.Capture()), "");

	// Where a copy finds everything as it is, there is nothing to take along either: it goes where it was sent.
	SAssetCommand simple =
		MakeCommand(AssetCommandKind_E::Duplicate, { OfAsset(7u, "/Project/Меблі/Парти/Парта.gltf") });
	simple.Options.bMoveTogether = true;
	(void)world.Do(simple);
	EXPECT_TRUE(world.Tree.Exists("/Project/Меблі/Парти/Парта.gltf"));
	EXPECT_TRUE(world.Tree.Exists("/Project/Меблі/Парти/Стіл.bin"));
	EXPECT_EQ(world.GetProblems(), std::vector<FString> {});
}

// From a texture over its model and that one's buffer to the other model of the buffer and its texture: all of it goes, however
// far a link leads. (Fails when only what names the item joins it.)
TEST(PlanFilesTest, WhatMovesTogetherIsAllThatOneLinkAfterAnotherLeadsTo)
{
	FileWorld_T world("Ланцюг");
	world.WriteProject();
	world.WriteAsset("/Project/Модель/Бочка.gltf", MakeGltfText("Ящик.bin", "Обруч.png"), 7u);
	world.WriteAsset("/Project/Модель/Обруч.png", MakePngText(21u), 8u);
	world.Open();
	SAssetCommand hoop = MakeCommand(AssetCommandKind_E::Move, { OfAsset(8u, "/Project/Нове/Обруч.png") });
	const AssetCommandPlan_D alone = world.Plan(hoop);
	EXPECT_EQ(alone.Uses.size(), 1u);
	std::vector<FString> along = alone.GoAlong;
	std::ranges::sort(along);
	EXPECT_EQ(
		along,
		(std::vector<FString> {
			"/Project/Модель/Бочка.gltf", "/Project/Модель/Текстури/Кора.png", "/Project/Модель/Ящик.bin",
			"/Project/Модель/Ящик.gltf"
		}))
		<< "known before anybody answers";
	hoop.Options.bMoveTogether = true;
	const AssetCommandPlan_D together = world.Plan(hoop);
	EXPECT_TRUE(together.GoAlong.empty()) << "they are among what moves";
	EXPECT_TRUE(std::ranges::any_of(together.Notes, [] (const FString& Note)
	{
		return Note.Contains("4 more files go from '/Project/Модель' to '/Project/Нове'");
	})) << world.Describe(together).CStr();
	const AssetCommandOutcome_D outcome = world.Do(hoop);
	EXPECT_TRUE(outcome.Text.Contains("4 more files go from")) << outcome.Text.CStr();
	for (const char* file : { "Обруч.png", "Бочка.gltf", "Ящик.bin", "Ящик.gltf", "Текстури/Кора.png" })
	{
		EXPECT_TRUE(world.Tree.Exists(FString::Format("/Project/Нове/{}", FStringView(file)))) << file;
	}
	EXPECT_TRUE(world.Tree.Exists("/Project/Модель/читай.xyz")) << "nothing leads to it";
	EXPECT_EQ(world.GetProblems(), std::vector<FString> {});
}

// The copy of a model finds by its URIs what lies beside it, so in another folder it needs its buffer and its textures there, as
// a model that is moved does; beside the original it shares them. (Fails when only a move looks after them.)
TEST(PlanFilesTest, ACopyOfAModelElsewhereTakesWhatItNamesAsAMoveDoes)
{
	FileWorld_T world("Копія моделі");
	world.WriteProject();
	world.Tree.Write("/Project/Чуже/Ящик.bin", "9876");
	world.Open();
	const Files_D before = world.Capture();
	const std::vector<FString> problems = world.GetProblems();   // of the file that is nobody's
	SAssetCommand copy = MakeCommand(AssetCommandKind_E::Duplicate, { OfAsset(5u, "/Project/Нове/Ящик.gltf") });
	copy.Items.front().OnTaken = OnTaken_E::KeepBoth;
	const AssetCommandPlan_D alone = world.Plan(copy);
	EXPECT_EQ(alone.LeftBehind, std::vector<FString> { "/Project/Модель/Текстури/Кора.png" });
	EXPECT_EQ(alone.GoAlong, (std::vector<FString> { "/Project/Модель/Текстури/Кора.png", "/Project/Модель/Ящик.bin" }))
		<< "as many as the outcome says";
	EXPECT_EQ(
		GetSteps(alone),
		(std::vector<FString> {
			"MakeFolder /Project/Нове", "WriteFile /Project/Нове/Ящик.gltf.meta",
			"CopyFile /Project/Модель/Ящик.gltf -> /Project/Нове/Ящик.gltf",
			"CopyFile /Project/Модель/Ящик.bin -> /Project/Нове/Ящик.bin"
		}));

	copy.Options.bMoveTogether = true;
	const AssetCommandPlan_D together = world.Plan(copy);
	EXPECT_TRUE(together.Refusals.empty()) << world.Describe(together).CStr();
	EXPECT_EQ(together.LeftBehind, std::vector<FString> {});
	EXPECT_EQ(together.GoAlong, std::vector<FString> {});
	const AssetCommandOutcome_D outcome = world.Do(copy);
	EXPECT_TRUE(outcome.Text.Contains("2 more files are copied from '/Project/Модель' to '/Project/Нове'"))
		<< outcome.Text.CStr();
	EXPECT_EQ(
		DescribeDifference(before, world.Capture()),
		"new: /Project/Нове/\nnew: /Project/Нове/Текстури/\nnew: /Project/Нове/Текстури/Кора.png\n"
		"new: /Project/Нове/Текстури/Кора.png.meta\nnew: /Project/Нове/Ящик.bin\nnew: /Project/Нове/Ящик.gltf\n"
		"new: /Project/Нове/Ящик.gltf.meta\n");
	EXPECT_NE(world.GuidAt("/Project/Нове/Текстури/Кора.png"), MakeId(6u)) << "an asset of its own";
	EXPECT_EQ(world.GetProblems(), problems);

	// Once more: what is there already with the same bytes serves the second copy too.
	const Files_D once = world.Capture();
	copy.Options.bMoveTogether = false;
	EXPECT_EQ(world.Plan(copy).LeftBehind, std::vector<FString> {});
	copy.Options.bMoveTogether = true;
	(void)world.Do(copy);
	EXPECT_EQ(
		DescribeDifference(once, world.Capture()),
		"new: /Project/Нове/Ящик_1.gltf\nnew: /Project/Нове/Ящик_1.gltf.meta\n");
	world.Undo();
	world.Undo();
	EXPECT_EQ(DescribeDifference(before, world.Capture()), "");

	// Something else has the buffer's name there.
	SAssetCommand other = MakeCommand(AssetCommandKind_E::Duplicate, { OfAsset(5u, "/Project/Чуже/Ящик.gltf") });
	EXPECT_EQ(
		world.Plan(other).LeftBehind,
		(std::vector<FString> { "/Project/Модель/Текстури/Кора.png", "/Project/Модель/Ящик.bin" }));
	other.Options.bMoveTogether = true;
	const AssetCommandPlan_D taken = world.Plan(other);
	ASSERT_FALSE(taken.Refusals.empty());
	EXPECT_EQ(taken.Refusals.front().Message, "'/Project/Чуже/Ящик.bin' exists");

	// Beside the original.
	SAssetCommand beside = MakeCommand(AssetCommandKind_E::Duplicate, { OfAsset(5u) });
	EXPECT_EQ(world.Plan(beside).LeftBehind, std::vector<FString> {});
	EXPECT_EQ(
		GetSteps(world.Plan(beside)),
		(std::vector<FString> {
			"WriteFile /Project/Модель/Ящик_1.gltf.meta",
			"CopyFile /Project/Модель/Ящик.gltf -> /Project/Модель/Ящик_1.gltf"
		}));
	beside.Options.bMoveTogether = true;
	EXPECT_FALSE(world.Plan(beside).Refusals.empty()) << "there is no other folder to take them to";
}

// Several are taken to a folder where one of them lies already. That one is copied beside itself, and the model's files come along
// as they do for the model alone. (Fails when each item has to come from elsewhere.)
TEST(PlanFilesTest, WhatLiesWhereTheOthersAreCopiedToStaysBesideItsOriginal)
{
	FileWorld_T world("Одне вже там");
	world.WriteProject();
	world.Open();
	const Files_D before = world.Capture();
	for (const FStringView place : { FStringView(), FStringView("/Project/Дерево_1.png") })
	{
		for (const bool bFirst : { true, false })
		{
			SCOPED_TRACE(bFirst);
			SAssetCommand copy =
				MakeCommand(AssetCommandKind_E::Duplicate, { OfAsset(1u, place), OfAsset(5u, "/Project/Ящик.gltf") });
			if (!bFirst)
			{
				std::swap(copy.Items[0], copy.Items[1]);
			}
			const AssetCommandPlan_D asked = world.Plan(copy);
			EXPECT_EQ(asked.LeftBehind, std::vector<FString> { "/Project/Модель/Текстури/Кора.png" });
			EXPECT_EQ(asked.GoAlong.size(), 2u);
			copy.Options.bMoveTogether = true;
			const AssetCommandPlan_D together = world.Plan(copy);
			ASSERT_TRUE(together.Refusals.empty()) << world.Describe(together).CStr();
			const AssetCommandOutcome_D outcome = world.Do(copy);
			EXPECT_TRUE(outcome.Text.Contains("2 more files are copied from '/Project/Модель' to '/Project'"))
				<< outcome.Text.CStr();
			EXPECT_EQ(
				DescribeDifference(before, world.Capture()),
				"new: /Project/Дерево_1.png\nnew: /Project/Дерево_1.png.meta\nnew: /Project/Текстури/\n"
				"new: /Project/Текстури/Кора.png\nnew: /Project/Текстури/Кора.png.meta\nnew: /Project/Ящик.bin\n"
				"new: /Project/Ящик.gltf\nnew: /Project/Ящик.gltf.meta\n");
			world.Undo();
			EXPECT_EQ(DescribeDifference(before, world.Capture()), "");
		}
	}
}

// The question promises as many files as the outcome counts: one that is there already with the same bytes is not copied again.
TEST(PlanFilesTest, TheQuestionOfACopyCountsNoFileThatIsThereAlready)
{
	FileWorld_T world("Скільки разом");
	world.WriteProject();
	world.WriteAsset("/Project/Модель/Бочка.gltf", MakeGltfText("Ящик.bin", "Обруч.png"), 7u);
	world.WriteAsset("/Project/Модель/Обруч.png", MakePngText(21u), 8u);
	world.Tree.Write("/Project/Нове/Ящик.bin", "1234");
	world.Open();
	SAssetCommand copy = MakeCommand(AssetCommandKind_E::Duplicate, { OfAsset(7u, "/Project/Нове/Бочка.gltf") });
	const AssetCommandPlan_D asked = world.Plan(copy);
	EXPECT_EQ(asked.LeftBehind, std::vector<FString> { "/Project/Модель/Обруч.png" });
	EXPECT_EQ(asked.GoAlong, std::vector<FString> { "/Project/Модель/Обруч.png" });
	copy.Options.bMoveTogether = true;
	const AssetCommandOutcome_D outcome = world.Do(copy);
	EXPECT_TRUE(outcome.Text.Contains("1 more file is copied from '/Project/Модель' to '/Project/Нове'"))
		<< outcome.Text.CStr();
}

// What a model names beside its folder, as "../Спільне/Дуб.png", keeps its place to the copy, as it does in a move.
TEST(PlanFilesTest, WhatIsCopiedTogetherKeepsItsPlacesToEachOther)
{
	FileWorld_T world("Копія поруч");
	world.WriteProject();
	world.WriteAsset("/Project/Меблі/Столи/Стіл.gltf", MakeGltfText("Стіл.bin", "../Спільне/Дуб.png"), 7u);
	world.Tree.Write("/Project/Меблі/Столи/Стіл.bin", "abcd");
	world.WriteAsset("/Project/Меблі/Спільне/Дуб.png", MakePngText(30u), 8u);
	world.Open();
	SAssetCommand copy = MakeCommand(AssetCommandKind_E::Duplicate, { OfAsset(7u, "/Project/Нове/Парта.gltf") });
	EXPECT_EQ(world.Plan(copy).LeftBehind, std::vector<FString> { "/Project/Меблі/Спільне/Дуб.png" });
	copy.Options.bMoveTogether = true;
	(void)world.Do(copy);
	for (const char* const file : { "Столи/Парта.gltf", "Столи/Стіл.bin", "Спільне/Дуб.png" })
	{
		EXPECT_TRUE(world.Tree.Exists(FString::Format("/Project/Нове/{}", FStringView(file)))) << file;
	}
	EXPECT_EQ(world.GetProblems(), std::vector<FString> {});

	// A folder with what its files name outside it.
	SAssetCommand folder =
		MakeCommand(AssetCommandKind_E::Duplicate, { OfPath("/Project/Меблі/Столи", "/Project/Інше/Глибше/Столи") });
	EXPECT_EQ(world.Plan(folder).LeftBehind, std::vector<FString> { "/Project/Меблі/Спільне/Дуб.png" });
	folder.Options.bMoveTogether = true;
	(void)world.Do(folder);
	EXPECT_TRUE(world.Tree.Exists("/Project/Інше/Глибше/Столи/Стіл.gltf"));
	EXPECT_TRUE(world.Tree.Exists("/Project/Інше/Глибше/Спільне/Дуб.png"));
	EXPECT_EQ(world.GetProblems(), std::vector<FString> {});
}

// A glTF writes "Моя діжка.bin" as "%D0%9C...%20...bin", and the registry keeps both names, in case a file with the other one
// comes.
TEST(PlanFilesTest, OnlyWhatIsThereStaysBehind)
{
	FileWorld_T world("Дві назви");
	world.WriteProject();
	world.WriteAsset(
		"/Project/Модель/Діжка.gltf",
		MakeGltfText("%D0%9C%D0%BE%D1%8F%20%D0%B4%D1%96%D0%B6%D0%BA%D0%B0.bin", "Нема.png"), 7u);
	world.Tree.Write("/Project/Модель/Моя діжка.bin", "1234");
	world.Open();
	const AssetCommandPlan_D move =
		world.Plan(MakeCommand(AssetCommandKind_E::Move, { OfAsset(7u, "/Project/Нове/Діжка.gltf") }));
	EXPECT_EQ(move.LeftBehind, std::vector<FString> {});
	EXPECT_TRUE(
		std::ranges::contains(GetSteps(move), "Move /Project/Модель/Моя діжка.bin -> /Project/Нове/Моя діжка.bin"));
	const AssetCommandPlan_D copy =
		world.Plan(MakeCommand(AssetCommandKind_E::Duplicate, { OfAsset(7u, "/Project/Нове/Діжка.gltf") }));
	EXPECT_FALSE(std::ranges::any_of(copy.LeftBehind, [] (const FString& Path) { return Path.Contains("%"); }));
}

// (Fails when the plan says only that no files are written there, and Submit alone has the reason.)
TEST(PlanFilesTest, APlanWhereNothingIsWrittenSaysWhyAndWhatToDo)
{
	FileWorld_T world("Чуже");
	world.WriteProject();
	world.Tree.Write("/Engine/Шрифт.png", MakePngText(9u));
	world.Open();
	const AssetCommandPlan_D move =
		world.Plan(MakeCommand(AssetCommandKind_E::Move, { OfPath("/Engine/Шрифт.png", "/Project/Шрифт.png") }));
	ASSERT_FALSE(move.Refusals.empty());
	EXPECT_TRUE(move.Refusals[0].Message.Contains("cannot be moved from /Engine to /Project: duplicate it there"))
		<< world.Describe(move).CStr();
	const AssetCommandPlan_D gone =
		world.Plan(MakeCommand(AssetCommandKind_E::Delete, { OfPath("/Engine/Шрифт.png") }));
	ASSERT_FALSE(gone.Refusals.empty());
	EXPECT_TRUE(gone.Refusals[0].Message.Contains("this process does not write /Engine"))
		<< world.Describe(gone).CStr();
	const AssetCommandPlan_D beside =
		world.Plan(MakeCommand(AssetCommandKind_E::Duplicate, { OfPath("/Engine/Шрифт.png") }));
	ASSERT_FALSE(beside.Refusals.empty());
	EXPECT_TRUE(beside.Refusals[0].Message.Contains("A copy can go to /Project")) << world.Describe(beside).CStr();
	EXPECT_TRUE(
		world.Plan(MakeCommand(AssetCommandKind_E::Duplicate, { OfPath("/Engine/Шрифт.png", "/Project/Шрифт.png") }))
			.Refusals.empty());
}

// A plan waits a moment for the files that the registry still reads, and no longer: during a big import it reads for long what
// the plan has nothing to do with. (Fails when a plan waits until nothing is left to read.)
TEST(PlanFilesTest, APlanDoesNotWaitForAllThatTheRegistryReads)
{
	FileWorld_T world("Читає");
	world.WriteProject();
	world.Open();
	ASSERT_TRUE(world.Registry->RequestAnalyze("/Project/Зброя/Rifle.frt"));   // and nobody pumps it: it goes on
	ASSERT_FALSE(world.Registry->IsIdle());
	const uint64 ticket = world.Commands->RequestPlan(MakeCommand(AssetCommandKind_E::Delete, { OfAsset(2u) }));
	const auto isPlanned = [&]
	{
		world.Commands->Pump();
		world.Pool.PumpCompletions();
		return world.Commands->GetPlan(ticket) != nullptr;
	};
	EXPECT_FALSE(isPlanned()) << "it may be over at once";
	ASSERT_TRUE(test::WaitUntil(isPlanned, std::chrono::seconds(30)));
	EXPECT_FALSE(world.Registry->IsIdle());
	EXPECT_EQ(GetUses(*world.Commands->GetPlan(ticket)).size(), 2u);
}

// A check-out waits, as every command does, until it is known who keeps the files; and nothing is checked out, opened or
// written while the version control system rewrites them. (Fails when a check-out is told that nobody writes there before the
// providers have settled; and when it asks the provider in the middle of a rebase.)
TEST(PlanFilesTest, ACheckOutWaitsForItsProviderAndNothingRunsWhileThatRewritesTheTree)
{
	FileWorld_T world("Виписати");
	world.WriteProject();
	world.Open(true);
	CAssetRepairs& repairs = *world.Registry->GetRepairs();
	const uint64 early = world.Commands->Submit(MakeCommand(AssetCommandKind_E::CheckOut, { OfAsset(1u) }));
	for (uint32 frame = 0u; frame < 5u; ++frame)
	{
		world.Pool.PumpCompletions();
		world.Commands->Pump();
	}
	EXPECT_EQ(world.Commands->GetOutcome(early).State, AssetCommandState_E::Queued)
		<< world.Commands->GetOutcome(early).Text.CStr();
	repairs.SetProvider(EngineMountId, nullptr);
	repairs.SetProvider(ProjectMountId, &world.Tree.Vcs);
	const AssetCommandOutcome_D checkedOut = world.Commands->WaitFor(early);
	EXPECT_EQ(checkedOut.State, AssetCommandState_E::Applied) << world.Describe(checkedOut).CStr();
	EXPECT_EQ(world.Tree.Vcs.GetWriteCalls().size(), 1u);

	world.Tree.Vcs.ClearCalls();
	world.Tree.Vcs.SetBusy(true, true);
	for (const AssetCommandKind_E kind :
		{ AssetCommandKind_E::CheckOut, AssetCommandKind_E::EditSource, AssetCommandKind_E::PinCodeUse })
	{
		const AssetCommandOutcome_D refused = world.Run(MakeCommand(kind, { OfAsset(1u) }));
		EXPECT_EQ(refused.State, AssetCommandState_E::Refused) << world.Describe(refused).CStr();
		EXPECT_TRUE(refused.Text.Contains("is changing the files right now")) << world.Describe(refused).CStr();
	}
	EXPECT_TRUE(world.Tree.Vcs.GetWriteCalls().empty());
	world.Tree.Vcs.SetBusy(false, false);
}

// A person's command waits for an answer that a slow drive holds back, and only a real rewrite refuses it. (Fails where not known
// counts for a rewrite, where it counts for none, and with a WaitFor that gives up when no worker is busy.)
TEST(PlanFilesTest, ACommandWaitsUntilItIsKnownWhatTheVcsDoesAndIsNotRefusedForIt)
{
	FileWorld_T world("Невідомо");
	world.WriteProject();
	world.Open();
	test::CRecordingVcsProvider& vcs = world.Tree.Vcs;
	const auto frames = [&world]
	{
		for (uint32 frame = 0u; frame < 50u; ++frame)
		{
			world.Pool.PumpCompletions();
			world.Registry->Pump();
			world.Registry->GetRepairs()->PumpOps();
			world.Commands->Pump();
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
	};
	const SAssetCommand commands[] = {
		MakeCommand(AssetCommandKind_E::CheckOut, { OfAsset(1u) }),
		MakeCommand(AssetCommandKind_E::Move, { OfAsset(1u, "/Project/Кора.png") }),
		MakeCommand(AssetCommandKind_E::PinCodeUse, { OfAsset(1u) })
	};
	vcs.ClearCalls();
	const uint32 waited = vcs.CountWaitingAsks();
	for (const SAssetCommand& command : commands)
	{
		SCOPED_TRACE(static_cast<uint32>(command.Kind));
		vcs.SetUnknown(true);
		vcs.SetBusy(true, true);
		const uint64 refused = world.Commands->Submit(command);
		frames();
		EXPECT_NE(world.Commands->GetOutcome(refused).State, AssetCommandState_E::Refused);
		EXPECT_FALSE(world.Commands->GetStatus().bRefused) << world.Commands->GetStatus().Text.CStr();
		vcs.SetUnknown(false);
		const AssetCommandOutcome_D outcome = world.Commands->WaitFor(refused);
		EXPECT_EQ(outcome.State, AssetCommandState_E::Refused) << world.Describe(outcome).CStr();
		EXPECT_TRUE(outcome.Text.Contains("is changing the files right now")) << world.Describe(outcome).CStr();
		vcs.SetBusy(false, false);
	}
	EXPECT_TRUE(vcs.GetWriteCalls().empty());

	for (const SAssetCommand& command : std::span(commands).first(2u))
	{
		SCOPED_TRACE(static_cast<uint32>(command.Kind));
		vcs.ClearCalls();
		vcs.SetUnknown(true);
		const uint64 ticket = world.Commands->Submit(command);
		frames();
		EXPECT_TRUE(vcs.GetWriteCalls().empty());
		const std::jthread answers([&vcs]
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(200));
			vcs.SetUnknown(false);
		});
		const AssetCommandOutcome_D outcome = world.Commands->WaitFor(ticket);
		EXPECT_EQ(outcome.State, AssetCommandState_E::Applied) << world.Describe(outcome).CStr();
		EXPECT_FALSE(vcs.GetWriteCalls().empty());
	}
	EXPECT_EQ(vcs.CountWaitingAsks(), waited) << "no frame waits for the drive";
}

// A material of a model, or a row, is no file: nothing is done to all of the file in its name.
TEST(PlanFilesTest, APartOfAFileIsNotTakenForTheFile)
{
	FileWorld_T world("Частина");
	world.WriteProject();
	world.Open();
	const std::shared_ptr<const CRegistryView> view = world.Registry->Acquire();
	std::optional<SAssetId> part;
	view->ForEachSubEntry(*view->FindByPath("/Project/Модель/Ящик.gltf"), [&] (SRecordId Part)
	{
		SAssetData data;
		if (view->GetRecord(Part, data))
		{
			part = data.Id;
		}
	});
	ASSERT_TRUE(part.has_value() && part->SubId != 0u);
	for (const AssetCommandKind_E kind : {
		AssetCommandKind_E::Move, AssetCommandKind_E::Duplicate, AssetCommandKind_E::Delete, AssetCommandKind_E::SetMeta
	})
	{
		SAssetCommand command = MakeCommand(kind);
		command.Items.push_back({ .Asset = *part, .To = "/Project/Нове/Ящик.gltf" });
		command.Edit.FieldPath = "RebuildNonce";
		const AssetCommandPlan_D plan = world.Plan(command);
		ASSERT_FALSE(plan.Refusals.empty()) << enum_::ToString(kind).Len();
		EXPECT_TRUE(plan.Refusals[0].Message.Contains("is part of 'Ящик.gltf'")) << world.Describe(plan).CStr();
		EXPECT_EQ(plan.Refusals[0].Message.Contains("one meta"), kind == AssetCommandKind_E::SetMeta);
	}
}

TEST(PlanFilesTest, AFolderThatHoldsALinkOrAFileThatCannotBeReadIsRefusedWhole)
{
	FileWorld_T world("Не вся");
	world.WriteProject();
	world.Open();
	const SAssetCommand commands[] = {
		MakeCommand(AssetCommandKind_E::Move, { OfPath("/Project/Модель", "/Project/Інша") }),
		MakeCommand(AssetCommandKind_E::Delete, { OfPath("/Project/Модель") }),
		MakeCommand(AssetCommandKind_E::Duplicate, { OfPath("/Project/Модель", "/Project/Інша") })
	};
	const std::filesystem::path link = world.Tree.Abs("/Project/Модель/Текстури/Туди");
	ASSERT_TRUE(test::discovery::MakeJunction(link, world.Tree.Tree / "Зовні"));
	const Files_D before = world.Capture();
	for (const SAssetCommand& command : commands)
	{
		const AssetCommandOutcome_D outcome = world.Run(command);
		EXPECT_EQ(outcome.State, AssetCommandState_E::Refused);
		EXPECT_TRUE(world.Describe(outcome).Contains("'/Project/Модель/Текстури/Туди' is a link"))
			<< world.Describe(outcome).CStr();
	}
	// Nothing goes through the link either.
	EXPECT_EQ(
		world.Run(MakeCommand(AssetCommandKind_E::Move, { OfAsset(1u, "/Project/Модель/Текстури/Туди/Дерево.png") }))
			.State,
		AssetCommandState_E::Refused);
	test::discovery::RemoveJunction(link);
	{
		// Open for one program alone: nobody else can read it.
		const HANDLE held = CreateFileW(
			world.Tree.Abs("/Project/Модель/Ящик.bin").c_str(), GENERIC_READ, 0u, nullptr, OPEN_EXISTING, 0u, nullptr);
		ASSERT_NE(held, INVALID_HANDLE_VALUE);
		for (const SAssetCommand& command : commands)
		{
			const AssetCommandOutcome_D outcome = world.Run(command);
			EXPECT_EQ(outcome.State, AssetCommandState_E::Refused) << world.Describe(outcome).CStr();
			EXPECT_TRUE(world.Describe(outcome).Contains("/Project/Модель/Ящик.bin")) << world.Describe(outcome).CStr();
		}
		CloseHandle(held);
	}
	Files_D now = world.Capture();
	now["/Project/Модель/Текстури/Туди/"] = FString();
	EXPECT_EQ(DescribeDifference(before, now), "");
}

// What stands in the way of a new name, each with its code, and nothing is done.
TEST(PlanFilesTest, ANameThatCannotBeHadIsRefusedWithItsReason)
{
	FileWorld_T world("Імена");
	world.WriteProject();
	world.Open();
	const Files_D before = world.Capture();
	const auto repeat = [] (uint32 Count)
	{
		FString name;
		for (uint32 count = 0u; count < Count; ++count)
		{
			name += "ж";
		}
		return name;
	};


	struct Row_D
	{
		AssetCommandItem_D Item;
		uint32 Code;
		const char* Says;
	};


	const std::vector<Row_D> rows = {
		{ OfAsset(1u, "/Project/зброя/BOW.FRT"), Path001, "'BOW.FRT' is taken in that folder, by 'Bow.frt'" },
		{ OfAsset(3u, "/Project/Зброя/Rifle.frt"), 0u, "'/Project/Зброя/Rifle.frt' exists" },
		{ OfAsset(1u, "/Project/CON.png"), Path002, "'CON.png' is not a portable name" },
		{ OfAsset(1u, "/Project/Кінець./а.png"), Path002, "'Кінець.' is not a portable name" },
		{ OfAsset(1u, FString::Format("/Project/{}.png", repeat(90u))), Path003, "184 UTF-8 bytes long in its mount" },
		{ OfAsset(1u, "/Project/.тека.png"), 0u, "no scan of the assets lists" },
		{ OfAsset(1u, "/Project/Модель/читай.xyz/а.png"), 0u, "'/Project/Модель/читай.xyz' is a file" },
		{ OfAsset(1u, "/Engine/а.png"), 0u, "duplicate it there" },
		{
			OfPath("/Project/Модель", "/Project/модель"), 0u,
			"rename the folder to another name first, then to this one"
		},
		{ OfPath("/Project/Модель", "/Project/Модель/Текстури/Модель"), 0u, "cannot go into itself" },
		{ OfPath("/Project/Модель/Ящик.gltf.meta", "/Project/a.meta"), 0u, "it goes wherever that file goes" },
		{ OfPath("/Project/Немає.png", "/Project/a.png"), 0u, "'/Project/Немає.png' is not there any more" },
		{ OfAsset(3u, "/Project/Інше/Rifle.frt"), Name001, "primary name 'FileWeapon:Rifle' is also the name of" }
	};
	for (const Row_D& row : rows)
	{
		SCOPED_TRACE(row.Says);
		const SAssetCommand command = MakeCommand(AssetCommandKind_E::Move, { row.Item });
		const AssetCommandPlan_D plan = world.Plan(command);
		ASSERT_FALSE(plan.Refusals.empty());
		EXPECT_EQ(plan.Refusals[0].Code, row.Code) << world.Describe(plan).CStr();
		EXPECT_TRUE(plan.Refusals[0].Message.Contains(FStringView(row.Says))) << world.Describe(plan).CStr();
		EXPECT_TRUE(plan.Op.Steps.empty());
		const AssetCommandOutcome_D outcome = world.Run(command);
		EXPECT_EQ(outcome.State, AssetCommandState_E::Refused);
		EXPECT_TRUE(world.Describe(outcome).Contains(FStringView(row.Says))) << world.Describe(outcome).CStr();
	}
	EXPECT_EQ(DescribeDifference(before, world.Capture()), "");

	// The longest that every other system takes, and away from it again.
	const FString longest = FString::Format("/Project/{}.png", repeat(88u));
	(void)world.Do(MakeCommand(AssetCommandKind_E::Move, { OfAsset(1u, longest) }));
	EXPECT_EQ(world.GuidAt(longest), MakeId(1u));
	(void)world.Do(MakeCommand(AssetCommandKind_E::Move, { OfPath(longest, "/Project/Дерево.png") }));
	EXPECT_EQ(world.GuidAt("/Project/Дерево.png"), MakeId(1u));
}

// An asset that would be none at its new place is not moved or copied there by name; what comes along in a folder goes, and the
// plan says what becomes of it. (Fails when nobody asks the rules about the new place.)
TEST(PlanFilesTest, AnAssetIsNotMovedToWhereItWouldBeNone)
{
	FileWorld_T world("Не ресурс");
	world.WriteProject();
	world.Tree.Write("/Project/Чернетки/Assets.yml", "FormatVersion: 1\nScan:\n  Exclude: [ \"*.png\" ]\n");
	world.Open();
	const Files_D before = world.Capture();
	for (const AssetCommandKind_E kind : { AssetCommandKind_E::Move, AssetCommandKind_E::Duplicate })
	{
		for (const char* to : { "/Project/Тека", "/Project/Дерево.xyz", "/Project/Чернетки/Дерево.png" })
		{
			SCOPED_TRACE(to);
			const AssetCommandPlan_D plan = world.Plan(MakeCommand(kind, { OfAsset(1u, to) }));
			ASSERT_EQ(plan.Refusals.size(), 1u);
			EXPECT_TRUE(plan.Refusals[0].Message.Contains("it would be no asset")) << world.Describe(plan).CStr();
			EXPECT_TRUE(plan.Refusals[0].Message.Contains(FStringView(to))) << world.Describe(plan).CStr();
		}
		const AssetCommandPlan_D folder =
			world.Plan(MakeCommand(kind, { OfPath("/Project/Модель", "/Project/Чернетки/Модель") }));
		EXPECT_TRUE(folder.Refusals.empty()) << world.Describe(folder).CStr();
		EXPECT_TRUE(std::ranges::any_of(folder.Notes, [] (const FString& Note)
		{
			return Note.Contains("/Project/Чернетки/Модель/Текстури/Кора.png") && Note.Contains("it will be no asset");
		}));
	}
	EXPECT_EQ(DescribeDifference(before, world.Capture()), "");
	// The rules that a folder brings hold for what comes with it, and what is no asset goes where it is told.
	world.Tree.Write("/Project/Модель/Assets.yml", "FormatVersion: 1\nScan:\n  Exclude: [ \"Кора.png\" ]\n");
	EXPECT_TRUE(
		world.Plan(MakeCommand(AssetCommandKind_E::Move, { OfPath("/Project/Модель/читай.xyz", "/Project/читай") }))
			.Refusals.empty());
}

// One Move of the provider for the file and its meta, the identity stays, and no list remembers a name that is the same.
TEST(PlanFilesTest, ARenameInTheCaseOnlyIsOneMoveAndRemembersNothing)
{
	FileWorld_T world("Регістр");
	world.WriteProject();
	world.Open();
	world.Tree.Vcs.ClearCalls();
	(void)world.Do(MakeCommand(AssetCommandKind_E::Move, { OfAsset(2u, "/Project/Зброя/RIFLE.frt") }));
	EXPECT_TRUE(world.Tree.IsSpelled("/Project/Зброя/RIFLE.frt"));
	EXPECT_TRUE(world.Tree.IsSpelled("/Project/Зброя/RIFLE.frt.meta"));
	const SAssetMeta meta = world.MetaOf("/Project/Зброя/RIFLE.frt");
	EXPECT_EQ(meta.Guid, MakeId(2u));
	EXPECT_TRUE(meta.FormerPaths.empty());
	EXPECT_TRUE(meta.FormerNames.empty());
	uint32 moves = 0u;
	for (const test::CRecordingVcsProvider::SCall& call : world.Tree.Vcs.GetWriteCalls())
	{
		moves += call.Name == "Move" ? 1u : 0u;
		if (call.Name == "Move")
		{
			EXPECT_EQ(call.Files.size(), 4u) << "both in one call";
		}
	}
	EXPECT_EQ(moves, 1u);
}

// Somebody types a path in another case, and the disk finds the file all the same: the plan names it as the disk does, and so
// does the list of former paths. (Fails when only the file's own name is looked up on the disk, and not its folders.)
TEST(PlanFilesTest, APathInAnotherCaseNamesTheFileAsTheDiskSpellsIt)
{
	FileWorld_T world("Як надруковано");
	world.WriteProject();
	world.Open();
	const SAssetCommand command =
		MakeCommand(AssetCommandKind_E::Move, { OfPath("/Project/МОДЕЛЬ/текстури/КОРА.png", "/Project/Кора.png") });
	EXPECT_EQ(
		GetSteps(world.Plan(command)),
		(std::vector<FString> {
			"Move /Project/Модель/Текстури/Кора.png -> /Project/Кора.png",
			"Move /Project/Модель/Текстури/Кора.png.meta -> /Project/Кора.png.meta", "WriteFile /Project/Кора.png.meta"
		}));
	(void)world.Do(command);
	EXPECT_EQ(
		world.MetaOf("/Project/Кора.png").FormerPaths, std::vector<FString> { "/Project/Модель/Текстури/Кора.png" });
}

// The old name finds a renamed primary asset, by a reference as text too, and a scan says so (REF006); the name that it gets
// again is taken out of the list, and an undo leaves neither. (Fails when FormerNames is not written.)
TEST(PlanFilesTest, ARenamedPrimaryAssetIsStillFoundByItsOldName)
{
	FileWorld_T world("Старе ім'я");
	world.WriteProject();
	world.Open();
	const Files_D before = world.Capture();
	(void)world.Do(MakeCommand(AssetCommandKind_E::Move, { OfAsset(2u, "/Project/Зброя/Musket.frt") }));
	SAssetMeta meta = world.MetaOf("/Project/Зброя/Musket.frt");
	EXPECT_EQ(meta.FormerNames, std::vector<FString> { "Rifle" });
	EXPECT_EQ(meta.FormerPaths, std::vector<FString> { "/Project/Зброя/Rifle.frt" });
	const std::shared_ptr<const CRegistryView> view = world.Registry->Acquire();
	for (const uint8 user : { uint8 { 3u }, uint8 { 4u } })
	{
		uint32 found = 0u;
		const std::optional<SRecordId> record = view->Find(SAssetId { MakeId(user), 0u });
		ASSERT_TRUE(record.has_value());
		view->ForEachDependency(*record, EDepFlags {}, EDepFlags {}, [&] (const SDependencyView& Edge)
		{
			if (Edge.FieldPath == "Twin")
			{
				SAssetData data;
				EXPECT_TRUE(view->GetRecord(Edge.To, data) && data.Id.Guid == MakeId(2u)) << user;
				EXPECT_TRUE(Edge.bRedirected);
				++found;
			}
		});
		EXPECT_EQ(found, 1u);
	}
	const std::vector<FString> problems = world.GetProblems(ESeverity::Info);
	EXPECT_EQ(std::ranges::count_if(problems, [] (const FString& Problem) { return Problem.StartsWith("REF006"); }), 2)
		<< "Bow by the name, Лук by the path";

	// Back by a rename: the name and the path of now are in no list, and those between stay.
	(void)world.Do(MakeCommand(AssetCommandKind_E::Move, { OfAsset(2u, "/Project/Зброя/Rifle.frt") }));
	meta = world.MetaOf("/Project/Зброя/Rifle.frt");
	EXPECT_EQ(meta.FormerNames, std::vector<FString> { "Musket" });
	EXPECT_EQ(meta.FormerPaths, std::vector<FString> { "/Project/Зброя/Musket.frt" });
	world.Undo();
	world.Undo();
	EXPECT_EQ(DescribeDifference(before, world.Capture()), "") << "both lists are empty";
}

// In the middle of a merge a meta still has the markers of both sides: no command writes or moves it, or its file, or a folder
// that it lies in, and whatever else the command names goes all the same. A deletion takes the file away, which ends the
// conflict too. (Fails when the meta moves with its markers: the old path is recorded nowhere.)
TEST(PlanFilesTest, WhatHasAConflictInItsMetaStaysAndTheOthersGo)
{
	FileWorld_T world("Злиття");
	world.WriteProject();
	const FString bow = "/Project/Зброя/Лук.frt";
	world.Tree.Write(bow + ".meta", MakeConflictedMeta(4u));
	world.Open();
	const Files_D before = world.Capture();
	constexpr FStringLiteral kWhy = "Лук.frt.meta has merge conflicts: resolve them first";
	SAssetCommand label = MakeCommand(AssetCommandKind_E::SetMeta, { OfPath(bow) });
	label.Edit.Op = reflect::EReflectedEditOp::AddKey;
	label.Edit.FieldPath = "Labels.Нова";
	const std::pair<const char*, SAssetCommand> alone[] = {
		{ "move", MakeCommand(AssetCommandKind_E::Move, { OfPath(bow, "/Project/Нове/Лук.frt") }) },
		{ "rename", MakeCommand(AssetCommandKind_E::Move, { OfPath(bow, "/Project/Зброя/Сагайдак.frt") }) },
		{ "folder", MakeCommand(AssetCommandKind_E::Move, { OfPath("/Project/Зброя", "/Project/Нове/Зброя") }) },
		{ "copy", MakeCommand(AssetCommandKind_E::Duplicate, { OfPath(bow) }) },
		{ "copy of the folder", MakeCommand(AssetCommandKind_E::Duplicate, { OfPath("/Project/Зброя") }) },
		{ "label", label }
	};
	for (const auto& [name, command] : alone)
	{
		SCOPED_TRACE(name);
		const AssetCommandPlan_D plan = world.Plan(command);
		ASSERT_EQ(plan.Refusals.size(), 1u) << world.Describe(plan).CStr();
		EXPECT_EQ(plan.Refusals[0].Message, kWhy);
		EXPECT_EQ(world.Run(command).State, AssetCommandState_E::Refused);
		EXPECT_EQ(DescribeDifference(before, world.Capture()), "");
	}

	// It is called by what it did, now and in the history.
	const auto expectNote = [&] (const AssetCommandOutcome_D& Outcome, FStringView Done, FStringView Left)
	{
		EXPECT_EQ(Outcome.State, AssetCommandState_E::Applied) << world.Describe(Outcome).CStr();
		EXPECT_EQ(Outcome.Text, FString::Format("{}. Note: {}. {} is left out.", Done, kWhy, Left));
	};
	const auto undo = [&world] (FStringView What)
	{
		EXPECT_EQ(world.Commands->WaitFor(world.Commands->Undo()).Text, FString::Format("Undid: {}.", What));
	};
	const AssetCommandOutcome_D moved = world.Run(MakeCommand(
		AssetCommandKind_E::Move, { OfPath(bow, "/Project/Нове/Лук.frt"), OfAsset(1u, "/Project/Нове/Дерево.png") }));
	expectNote(moved, "Moved Дерево.png to Нове", "Лук.frt");
	EXPECT_EQ(moved.LeftOut, std::vector<FString> { bow });
	EXPECT_TRUE(moved.Moved.empty()) << "whoever names the one that stayed by its path would follow it";
	EXPECT_EQ(world.MetaOf("/Project/Нове/Дерево.png").Guid, MakeId(1u));
	EXPECT_EQ(world.Tree.Read(bow + ".meta"), MakeConflictedMeta(4u));
	undo("Move Дерево.png to Нове");
	EXPECT_EQ(world.Commands->WaitFor(world.Commands->Redo()).Folders, std::vector<FString> { bow })
		<< "what stayed is selected where it is";
	undo("Move Дерево.png to Нове");
	EXPECT_EQ(DescribeDifference(before, world.Capture()), "");
	expectNote(
		world.Run(MakeCommand(AssetCommandKind_E::Duplicate, { OfPath("/Project/Зброя"), OfAsset(1u), OfAsset(5u) })),
		"Duplicated 2 assets", "Зброя");
	EXPECT_TRUE(world.Tree.Exists("/Project/Дерево_1.png"));
	EXPECT_TRUE(world.Tree.Exists("/Project/Модель/Ящик_1.gltf"));
	EXPECT_FALSE(world.Tree.Exists("/Project/Зброя_1"));
	undo("Duplicate 2 assets");
	label.Items = { OfPath(bow), OfAsset(1u) };
	expectNote(world.Run(label), "Added Labels.Нова of Дерево.png", "Лук.frt");
	EXPECT_EQ(world.MetaOf("/Project/Дерево.png").Labels, std::vector<FString> { "Нова" });
	EXPECT_EQ(world.Tree.Read(bow + ".meta"), MakeConflictedMeta(4u));
	undo("Add Labels.Нова of Дерево.png");
	EXPECT_EQ(DescribeDifference(before, world.Capture()), "");

	EXPECT_TRUE(world.Plan(MakeCommand(AssetCommandKind_E::Delete, { OfPath(bow) })).Refusals.empty());
	// One that comes from outside with a meta in that state stays outside.
	const FString picture = world.WriteOutside("Клен.png", MakePngText(70u));
	(void)world.WriteOutside("Клен.png.meta", MakeConflictedMeta(9u));
	const AssetCommandPlan_D import =
		world.Plan(MakeCommand(AssetCommandKind_E::Import, { OfPath(picture, "/Project/Клен.png") }));
	ASSERT_EQ(import.Refusals.size(), 1u);
	EXPECT_EQ(import.Refusals[0].Message, "Клен.png.meta has merge conflicts: resolve them first");
}

// The same for the document itself, whose old place its own meta would name while nothing can read it: a merge that goes on
// afterwards finds nothing at the path that it wrote it to. What writes only its meta goes on.
TEST(PlanFilesTest, ADocumentInTheMiddleOfAMergeStaysWhereItIs)
{
	FileWorld_T world("Злиття документа");
	world.WriteProject();
	const FString bow = "/Project/Зброя/Лук.frt";
	world.Tree.Write(bow, kConflicted);
	world.Open();
	const Files_D before = world.Capture();
	constexpr FStringLiteral kWhy = "Лук.frt has merge conflicts: resolve them first";
	const std::pair<const char*, SAssetCommand> alone[] = {
		{ "move", MakeCommand(AssetCommandKind_E::Move, { OfPath(bow, "/Project/Нове/Лук.frt") }) },
		{ "rename", MakeCommand(AssetCommandKind_E::Move, { OfPath(bow, "/Project/Зброя/Сагайдак.frt") }) },
		{ "folder", MakeCommand(AssetCommandKind_E::Move, { OfPath("/Project/Зброя", "/Project/Нове/Зброя") }) },
		{ "copy", MakeCommand(AssetCommandKind_E::Duplicate, { OfPath(bow) }) }
	};
	for (const auto& [name, command] : alone)
	{
		SCOPED_TRACE(name);
		const AssetCommandPlan_D plan = world.Plan(command);
		ASSERT_EQ(plan.Refusals.size(), 1u) << world.Describe(plan).CStr();
		EXPECT_EQ(plan.Refusals[0].Message, kWhy);
		EXPECT_EQ(world.Run(command).State, AssetCommandState_E::Refused);
		EXPECT_EQ(DescribeDifference(before, world.Capture()), "");
	}

	const AssetCommandOutcome_D moved = world.Run(MakeCommand(
		AssetCommandKind_E::Move, { OfPath(bow, "/Project/Нове/Лук.frt"), OfAsset(1u, "/Project/Нове/Дерево.png") }));
	EXPECT_EQ(moved.State, AssetCommandState_E::Applied) << world.Describe(moved).CStr();
	EXPECT_TRUE(
		moved.Text.StartsWith(FString::Format("Moved Дерево.png to Нове. Note: {}. Лук.frt is left out.", kWhy)))
		<< moved.Text.CStr();
	EXPECT_EQ(world.Tree.Read(bow), kConflicted);
	world.Undo();
	EXPECT_EQ(DescribeDifference(before, world.Capture()), "");

	SAssetCommand label = MakeCommand(AssetCommandKind_E::SetMeta, { OfPath(bow) });
	label.Edit.Op = reflect::EReflectedEditOp::AddKey;
	label.Edit.FieldPath = "Labels.Нова";
	EXPECT_TRUE(world.Plan(label).Refusals.empty()) << "the document stays as it is";
	EXPECT_TRUE(world.Plan(MakeCommand(AssetCommandKind_E::Delete, { OfPath(bow) })).Refusals.empty());

	// Resolved behind the registry's back it may go, and one that got its markers since the scan stays.
	world.Tree.Write(bow, "$type: FilesTest.Weapon\n");
	EXPECT_TRUE(world.Plan(MakeCommand(AssetCommandKind_E::Duplicate, { OfPath(bow) })).Refusals.empty());
}

// "Nothing uses it" would be untrue of an asset that a document names which nothing can read.
TEST(PlanFilesTest, ADeletionSaysWhichDocumentsCannotBeRead)
{
	FileWorld_T world("Нечитане");
	world.WriteProject();
	world.Open();
	const auto getUnread = [&world] (SAssetCommand Command)
	{
		std::vector<FString> notes;
		for (const FString& note : world.Plan(Command).Notes)
		{
			if (IsAboutUnreadDocuments(note))
			{
				notes.push_back(note);
			}
		}
		return notes;
	};
	const SAssetCommand picture = MakeCommand(AssetCommandKind_E::Delete, { OfAsset(1u) });
	EXPECT_EQ(getUnread(picture), std::vector<FString> {});

	world.Tree.Write("/Project/Зброя/Лук.frt", kConflicted);
	ASSERT_TRUE(world.Registry->ScanPathsSynchronous(std::vector<FString> { "/Project/Зброя/Лук.frt" }, 60.0));
	world.Settle();
	EXPECT_EQ(
		getUnread(picture),
		std::vector<FString> { "1 document cannot be read, so what it uses is not known: Лук.frt" });
	EXPECT_EQ(getUnread(MakeCommand(AssetCommandKind_E::Delete, { OfAsset(4u) })), std::vector<FString> {})
		<< "who goes too misses nothing";

	std::vector<FString> added;
	for (uint32 i = 1u; i <= 7u; ++i)
	{
		added.push_back(FString::Format("/Project/Нечитані/{}.frt", i));
		world.Tree.Write(added.back(), i == 7u ? "$type: [ 1\n" : kConflicted.View());
	}
	ASSERT_TRUE(world.Registry->ScanPathsSynchronous(added, 60.0));
	world.Settle();
	EXPECT_EQ(
		getUnread(picture),
		std::vector<FString> {
			"8 documents cannot be read, so what they use is not known: Лук.frt, 1.frt, 2.frt and 5 more"
		});
	EXPECT_EQ(
		getUnread(MakeCommand(AssetCommandKind_E::Delete, { OfAsset(1u), OfPath("/Project/Нечитані") })),
		std::vector<FString> { "1 document cannot be read, so what it uses is not known: Лук.frt" });
}

// Another asset that had the name too: the plan says what NAME003 will.
TEST(PlanFilesTest, AMoveSaysWhenAnotherAssetHadTheNameToo)
{
	FileWorld_T world("Двоє мали");
	world.WriteProject();
	world.WriteAsset("/Project/Зброя/Спис.frt", "$type: FilesTest.Weapon\n", 7u, "FormerNames:\n  - Rifle\n  - Меч\n");
	world.Open();
	const AssetCommandPlan_D away =
		world.Plan(MakeCommand(AssetCommandKind_E::Move, { OfAsset(2u, "/Project/Зброя/Musket.frt") }));
	ASSERT_EQ(away.Notes.size(), 1u) << world.Describe(away).CStr();
	EXPECT_EQ(
		away.Notes[0],
		"former name 'FileWeapon:Rifle' is also a former name of /Project/Зброя/Спис.frt: it finds none of them until one "
		"drops it");
	const AssetCommandPlan_D taken =
		world.Plan(MakeCommand(AssetCommandKind_E::Move, { OfAsset(2u, "/Project/Зброя/Меч.frt") }));
	ASSERT_EQ(taken.Notes.size(), 2u);
	EXPECT_EQ(taken.Notes[0], away.Notes[0]);
	EXPECT_EQ(
		taken.Notes[1],
		"'/Project/Зброя/Спис.frt': former name 'FileWeapon:Меч' is the name of /Project/Зброя/Меч.frt now: it finds that "
		"asset, never this one");
	EXPECT_TRUE(taken.Refusals.empty());
}

// A move writes a meta anew that has to remember the old path, and its `#` comments go: the plan names it, and so does what
// came of the command. A file that goes with its bytes as they are keeps them, and nothing is said of it. (Fails when a move
// does not say it.)
TEST(PlanFilesTest, AMoveNamesTheMetasThatLoseTheirComments)
{
	FileWorld_T world("Коментарі");
	world.WriteProject();
	const FString bow = "/Project/Зброя/Лук.frt";
	world.WriteAsset(bow, "# Його власний коментар\n$type: FilesTest.Weapon\n", 4u, "# Зробив Остап\n");
	world.WriteAsset("/Project/Зброя/Меч.frt", "$type: FilesTest.Weapon\n", 7u, "Labels:\n  - Стара  # ще від діда\n");
	world.WriteAsset("/Project/Зброя/Спис.frt", "$type: FilesTest.Weapon\n", 8u, "Labels:\n  - 'Дошка #2'\n");
	world.Tree.Write("/Project/Зламане.png", MakePngText(1u));
	world.Tree.Write("/Project/Зламане.png.meta", "# чия вона\nGuid: [\n");
	const FStringView weapon = "$type: FilesTest.Weapon\n";
	world.WriteAsset("/Project/Нотатки/Блок.frt", weapon, 9u, "$note: |\n  # Звідки\n\n  див. #12\n");
	world.WriteAsset(
		"/Project/Нотатки/Згорток.frt", weapon, 10u, "$note: >-\n\n    рядок\n      # глибше\nLabels:\n  - Нова\n");
	world.WriteAsset("/Project/Нотатки/Після.frt", weapon, 11u, "$note: |\n    # рядок\n  # чуже\n");
	world.WriteAsset("/Project/Нотатки/Мітка.frt", weapon, 12u);
	world.Tree.Write(
		"/Project/Нотатки/Мітка.frt.meta",
		"\xEF\xBB\xBF# Зробив Остап\n" + world.Tree.Read("/Project/Нотатки/Мітка.frt.meta"));
	world.Open();
	const Files_D before = world.Capture();
	const auto getNotes = [&world] (AssetCommandItem_D Item)
	{
		const AssetCommandPlan_D plan = world.Plan(MakeCommand(AssetCommandKind_E::Move, { std::move(Item) }));
		EXPECT_TRUE(plan.Refusals.empty()) << world.Describe(plan).CStr();
		return plan.Notes;
	};
	const FString lost = NameLostComments("'/Project/Зброя/Лук.frt.meta'");
	EXPECT_EQ(getNotes(OfAsset(4u, "/Project/Зброя/Сагайдак.frt")), std::vector<FString> { lost });
	EXPECT_EQ(
		getNotes(OfPath("/Project/Зброя", "/Project/Сховище")),
		std::vector<FString> { NameLostComments("'/Project/Зброя/Лук.frt.meta', '/Project/Зброя/Меч.frt.meta'") })
		<< "one note for them all";
	EXPECT_EQ(getNotes(OfAsset(8u, "/Project/Зброя/Дротик.frt")), std::vector<FString> {}) << "a # in a name is none";
	const std::vector<FString> broken = getNotes(OfPath("/Project/Зламане.png", "/Project/Інше.png"));
	ASSERT_EQ(broken.size(), 1u);
	EXPECT_TRUE(broken[0].Contains("so it moves unchanged")) << broken[0].CStr();
	EXPECT_EQ(getNotes(OfAsset(9u, "/Project/Нотатки/Б.frt")), std::vector<FString> {})
		<< "a block of text under $note";
	EXPECT_EQ(getNotes(OfAsset(10u, "/Project/Нотатки/З.frt")), std::vector<FString> {}) << "a folded one";
	EXPECT_EQ(
		getNotes(OfAsset(11u, "/Project/Нотатки/П.frt")),
		std::vector<FString> { NameLostComments("'/Project/Нотатки/Після.frt.meta'") })
		<< "a comment after such a block";
	EXPECT_EQ(
		getNotes(OfAsset(12u, "/Project/Нотатки/М.frt")),
		std::vector<FString> { NameLostComments("'/Project/Нотатки/Мітка.frt.meta'") })
		<< "on the first line, after a byte order mark";
	const AssetCommandOutcome_D kept =
		world.Run(MakeCommand(AssetCommandKind_E::Move, { OfAsset(9u, "/Project/Нотатки/Б.frt") }));
	EXPECT_EQ(kept.Problems.size(), 0u) << world.Describe(kept).CStr();
	EXPECT_TRUE(world.Tree.Read("/Project/Нотатки/Б.frt.meta").Contains("# Звідки")) << "nothing of it goes";
	world.Undo();

	ExpectNoted(world.Run(MakeCommand(AssetCommandKind_E::Move, { OfAsset(4u, "/Project/Зброя/Сагайдак.frt") })), lost);
	EXPECT_FALSE(world.Tree.Read("/Project/Зброя/Сагайдак.frt.meta").Contains("#"));
	EXPECT_EQ(world.Tree.Read("/Project/Зброя/Сагайдак.frt"), before.at(bow)) << "only the meta is written";
	world.Undo();
	EXPECT_EQ(DescribeDifference(before, world.Capture()), "") << "they are back";
}


// ---------------- Delete ----------------

// The plan names everybody who will miss it, by a name, a path, an id or a URI; both files go to the trash through the provider,
// and what named them is a broken reference then.
TEST(PlanFilesTest, ADeletionNamesWhoWillMissTheFilesAndPutsThemInTheTrash)
{
	FileWorld_T world("Кошик");
	world.WriteProject();
	world.Tree.Write("/Project/Зброя/нотатки.txt", "x");
	world.Open();
	const SAssetCommand rifle = MakeCommand(AssetCommandKind_E::Delete, { OfAsset(2u) });
	EXPECT_EQ(
		GetUses(world.Plan(rifle)),
		(std::vector<FString> { "Reference /Project/Зброя/Bow.frt Twin", "Path /Project/Зброя/Лук.frt Twin" }));
	const AssetCommandPlan_D bark = world.Plan(MakeCommand(AssetCommandKind_E::Delete, { OfAsset(6u) }));
	ASSERT_EQ(bark.Uses.size(), 1u);
	EXPECT_EQ(bark.Uses[0].UserPath, "/Project/Модель/Ящик.gltf");
	EXPECT_EQ(bark.Uses[0].Kind, AssetUseKind_E::Path);
	EXPECT_EQ(
		GetUses(world.Plan(MakeCommand(AssetCommandKind_E::Delete, { OfPath("/Project/Модель/Ящик.bin") }))),
		std::vector<FString> { "Path /Project/Модель/Ящик.gltf " });
	const AssetCommandPlan_D model = world.Plan(MakeCommand(AssetCommandKind_E::Delete, { OfAsset(5u) }));
	EXPECT_EQ(
		GetSteps(model),
		(std::vector<FString> {
			"Trash /Project/Модель/Ящик.gltf", "Trash /Project/Модель/Ящик.gltf.meta", "Trash /Project/Модель/Ящик.bin"
		}))
		<< "the buffer is nobody's then, and the texture is an asset of its own";
	EXPECT_EQ(
		model.Notes, std::vector<FString> { "'/Project/Модель/Ящик.bin' is deleted too: only 'Ящик.gltf' uses it" });
	const AssetCommandPlan_D folder =
		world.Plan(MakeCommand(AssetCommandKind_E::Delete, { OfPath("/Project/Модель") }));
	EXPECT_EQ(folder.Notes, std::vector<FString> { "3 files that are no assets are deleted too" })
		<< "the buffer, the rules and a file that nothing reads";
	EXPECT_EQ(
		world.Plan(MakeCommand(AssetCommandKind_E::Delete, { OfPath("/Project/Зброя") })).Notes,
		std::vector<FString> { "'нотатки.txt' is no asset and is deleted too" })
		<< "one alone has its name";
	EXPECT_EQ(
		GetUses(world.Plan(MakeCommand(AssetCommandKind_E::Delete, { OfPath("/Project/Зброя") }))),
		std::vector<FString> {})
		<< "who goes too misses nothing";

	world.Tree.Vcs.ClearCalls();
	const AssetCommandOutcome_D outcome = world.Do(rifle);
	EXPECT_EQ(outcome.Text, "Deleted Rifle.frt.");
	EXPECT_FALSE(world.Tree.Exists("/Project/Зброя/Rifle.frt"));
	EXPECT_FALSE(world.Tree.Exists("/Project/Зброя/Rifle.frt.meta"));
	uint32 trashed = 0u;
	for (const test::CRecordingVcsProvider::SCall& call : world.Tree.Vcs.GetWriteCalls())
	{
		trashed += call.Name == "Delete" ? static_cast<uint32>(call.Files.size()) : 0u;
	}
	EXPECT_EQ(trashed, 2u);
	const std::shared_ptr<const CRegistryView> view = world.Registry->Acquire();
	uint32 broken = 0u;
	view->ForEachRecord([&] (SRecordId Record)
	{
		view->ForEachDependency(
			Record, EDepFlags::Unresolved, EDepFlags {}, [&broken] (const SDependencyView&) { ++broken; });
	});
	EXPECT_EQ(broken, 2u) << "Bow's by the name and Лук's by the path (REF001)";
}


// ---------------- Duplicate ----------------

TEST(PlanFilesTest, ACopyIsAnAssetOfItsOwnWithTheNextFreeName)
{
	FileWorld_T world("Копії");
	world.WriteProject();
	world.WriteAsset(
		"/Project/Зброя/Спис.frt", "$type: FilesTest.Weapon\nDamage: 7\n", 7u,
		FString::Format(
			"RebuildNonce: {}\nLabels:\n  - Гостре\nFormerNames:\n  - Кіл\nAliases:\n  - {}\nFormerPaths:\n  - "
			"/Project/Старе/Кіл.frt\n",
			MakeId(90u).ToString(), MakeId(91u).ToString()));
	world.Open();
	const auto duplicate = [&world] (FStringView Path)
	{
		(void)world.Do(MakeCommand(AssetCommandKind_E::Duplicate, { OfPath(Path) }));
	};
	duplicate("/Project/Дерево.png");
	duplicate("/Project/Дерево.png");
	duplicate("/Project/Дерево_1.png");
	std::set<SGuid> ids;
	const FString picture = world.Tree.Read("/Project/Дерево.png");
	for (const char* path :
		{ "/Project/Дерево.png", "/Project/Дерево_1.png", "/Project/Дерево_2.png", "/Project/Дерево_3.png" })
	{
		EXPECT_EQ(world.Tree.Read(path), picture) << path;
		EXPECT_TRUE(world.GuidAt(path).IsValid()) << path;
		ids.insert(world.GuidAt(path));
	}
	EXPECT_EQ(ids.size(), 4u);

	const AssetCommandOutcome_D outcome = world.Do(MakeCommand(AssetCommandKind_E::Duplicate, { OfAsset(7u) }));
	EXPECT_EQ(outcome.Text, "Duplicated Спис.frt.");
	const SAssetMeta copy = world.MetaOf("/Project/Зброя/Спис_1.frt");
	ASSERT_EQ(outcome.Assets.size(), 1u);
	EXPECT_EQ(outcome.Assets[0].Guid, copy.Guid);
	EXPECT_NE(copy.Guid, MakeId(7u));
	EXPECT_EQ(copy.Labels, std::vector<FString> { "Гостре" });
	EXPECT_TRUE(copy.FormerNames.empty());
	EXPECT_TRUE(copy.FormerPaths.empty());
	EXPECT_TRUE(copy.Aliases.empty());
	EXPECT_FALSE(copy.RebuildNonce.has_value());
	EXPECT_EQ(world.Tree.Read("/Project/Зброя/Спис_1.frt"), world.Tree.Read("/Project/Зброя/Спис.frt"));

	// With a place of its own, and a name that somebody has.
	(void)world.Do(MakeCommand(AssetCommandKind_E::Duplicate, { OfAsset(7u, "/Project/Інше/Списик.frt") }));
	EXPECT_TRUE(world.GuidAt("/Project/Інше/Списик.frt").IsValid());
	const AssetCommandPlan_D twice =
		world.Plan(MakeCommand(AssetCommandKind_E::Duplicate, { OfAsset(7u, "/Project/Інше/Спис.frt") }));
	ASSERT_EQ(twice.Refusals.size(), 1u);
	EXPECT_EQ(twice.Refusals[0].Code, Name001);
}

// What is dropped into a folder comes under its own name, or under the next free one after it. (Fails when the place is taken as
// it was asked for: the type has the name of a data asset already, and two files cannot have one name.)
TEST(PlanFilesTest, ACopyThatKeepsBothTakesTheNextNameWhereItGoes)
{
	FileWorld_T world("Обидві");
	world.WriteProject();
	world.WriteAsset("/Project/Інше/Дерево.png", MakePngText(41u), 41u);
	world.WriteAsset("/Project/Інше/Кора_3.png", MakePngText(42u), 42u);
	world.Open();
	const auto copyTo = [&world] (std::vector<std::pair<const char*, const char*>> Places)
	{
		SAssetCommand command = MakeCommand(AssetCommandKind_E::Duplicate, {});
		for (const auto& [from, to] : Places)
		{
			command.Items.push_back(OfPath(from, to));
			command.Items.back().OnTaken = OnTaken_E::KeepBoth;
		}
		const AssetCommandPlan_D plan = world.Plan(command);
		EXPECT_TRUE(plan.Refusals.empty()) << world.Describe(plan).CStr();
		(void)world.Do(command);
	};
	copyTo({ { "/Project/Модель/Текстури/Кора.png", "/Project/Інше/Кора.png" } });
	EXPECT_TRUE(world.GuidAt("/Project/Інше/Кора.png").IsValid()) << "the name is free";
	copyTo({ { "/Project/Інше/Кора_3.png", "/Project/Зброя/Кора_3.png" } });
	EXPECT_TRUE(world.GuidAt("/Project/Зброя/Кора_3.png").IsValid()) << "a number that is free stays";
	copyTo({
		{ "/Project/Дерево.png", "/Project/Інше/Дерево.png" },
		{ "/Project/Інше/Дерево.png", "/Project/Інше/Дерево.png" }
	});
	EXPECT_TRUE(world.GuidAt("/Project/Інше/Дерево_1.png").IsValid());
	EXPECT_TRUE(world.GuidAt("/Project/Інше/Дерево_2.png").IsValid());
	copyTo({ { "/Project/Зброя/Rifle.frt", "/Project/Інше/Rifle.frt" } });
	EXPECT_TRUE(world.GuidAt("/Project/Інше/Rifle_1.frt").IsValid()) << "its type has that name in another folder";
	copyTo({ { "/Project/Модель", "/Project/Інше/Модель" } });
	copyTo({ { "/Project/Модель", "/Project/Інше/Модель" } });
	EXPECT_TRUE(world.Tree.Exists("/Project/Інше/Модель/Ящик.gltf"));
	EXPECT_TRUE(world.Tree.Exists("/Project/Інше/Модель_1/Ящик.gltf"));
}

// No edge leads from a copied folder to what was copied: not by an id, a path, a primary name, nor by a URI to a name that a file
// had before; and what lies elsewhere is still named. (Fails when former paths below the folder are dropped, and when the texts
// of the copies stay as they are.)
TEST(PlanFilesTest, ACopiedFolderRefersToItself)
{
	FileWorld_T world("Копія теки");
	world.WriteProject();
	world.WriteAsset(
		"/Project/Зброя/Скарби.frt",
		"$type: frt.DataTable\n$rowType: FilesTest.Loot\nRows:\n  Forest:\n    Weapon: /Project/Зброя/Bow.frt\n"
		"  North.East:\n    Weapon: FileWeapon:Лук\n",
		8u);
	world.Open();
	EXPECT_EQ(world.GetProblems(), std::vector<FString> {});
	(void)world.Do(MakeCommand(AssetCommandKind_E::Move, { OfAsset(6u, "/Project/Модель/Текстури/Дуб.png") }));
	(void)world.Do(MakeCommand(AssetCommandKind_E::Move, { OfAsset(3u, "/Project/Зброя/Арбалет.frt") }));
	const Files_D before = world.Capture();
	const std::vector<FString> problems = world.GetProblems(ESeverity::Info);
	const SAssetCommand command =
		MakeCommand(AssetCommandKind_E::Duplicate, { OfPath("/Project/Модель"), OfPath("/Project/Зброя") });
	const AssetCommandPlan_D plan = world.Plan(command);
	EXPECT_TRUE(plan.Refusals.empty()) << world.Describe(plan).CStr();
	EXPECT_EQ(plan.Notes, std::vector<FString> {});
	EXPECT_EQ(plan.LeftBehind, std::vector<FString> {});
	std::vector<FString> renamed;
	for (const PlanChoice_D& choice : plan.Choices)
	{
		renamed.push_back(FString::Format("{} becomes {}", choice.Subject, choice.Proposed));
	}
	std::ranges::sort(renamed);
	EXPECT_EQ(
		renamed,
		(std::vector<FString> {
			"Rifle becomes Rifle_1", "Арбалет becomes Арбалет_1", "Лук becomes Лук_1", "Скарби becomes Скарби_1"
		}));
	(void)world.Do(command);

	Files_D after = world.Capture();
	std::erase_if(after, [] (const auto& File)
	{
		return File.first.StartsWith("/Project/Модель_1/") || File.first.StartsWith("/Project/Зброя_1/");
	});
	EXPECT_EQ(DescribeDifference(before, after), "") << "the originals are as they were";
	EXPECT_EQ(
		world.MetaOf("/Project/Модель_1/Текстури/Дуб.png").FormerPaths,
		std::vector<FString> { "/Project/Модель_1/Текстури/Кора.png" });
	EXPECT_TRUE(world.Tree.Exists("/Project/Модель_1/Assets.yml"));
	EXPECT_TRUE(world.Tree.Exists("/Project/Модель_1/читай.xyz"));
	const FString bow = world.Tree.Read("/Project/Зброя_1/Арбалет_1.frt");
	EXPECT_TRUE(bow.Contains("Twin: \"FileWeapon:Rifle_1\"\n")) << bow.CStr();
	EXPECT_TRUE(bow.Contains("Icon: /Project/Дерево.png\n")) << bow.CStr();
	EXPECT_TRUE(world.Tree.Read("/Project/Зброя_1/Лук_1.frt").Contains("Twin: /Project/Зброя_1/Rifle_1.frt\n"));
	const FString loot = world.Tree.Read("/Project/Зброя_1/Скарби_1.frt");
	EXPECT_TRUE(loot.Contains("Weapon: /Project/Зброя_1/Арбалет_1.frt\n")) << loot.CStr();
	EXPECT_TRUE(loot.Contains("Weapon: \"FileWeapon:Лук_1\"\n")) << loot.CStr();

	const std::shared_ptr<const CRegistryView> view = world.Registry->Acquire();
	uint32 edges = 0u;
	view->ForEachRecord([&] (SRecordId Record)
	{
		SAssetData from;
		if (!view->GetRecord(Record, from)
			|| !(from.MountPath.StartsWith("/Project/Модель_1/") || from.MountPath.StartsWith("/Project/Зброя_1/")))
		{
			return;
		}
		view->ForEachDependency(Record, EDepFlags {}, EDepFlags {}, [&] (const SDependencyView& Edge)
		{
			SAssetData to;
			if (Edge.bCompanion)
			{
				return;   // a file beside it, by a path from its own folder
			}
			ASSERT_TRUE(view->IsValid(Edge.To) && view->GetRecord(Edge.To, to))
				<< from.MountPath.CStr() << " " << FString(Edge.TargetPath).CStr();
			EXPECT_FALSE(to.MountPath.StartsWith("/Project/Модель/") || to.MountPath.StartsWith("/Project/Зброя/"))
				<< from.MountPath.CStr() << " -> " << to.MountPath.CStr();
			++edges;
		});
	});
	EXPECT_GE(edges, 7u);
	EXPECT_EQ(world.GetProblems(ESeverity::Info).size(), problems.size() + 1u)
		<< "the copied model says the old name of its texture as the original does: no command changes a glTF";
}

// An old path within a folder that is copied whole goes with it, so nothing keeps the rest from coming along. (Fails when a
// link by an old path counts as lost there.)
TEST(PlanFilesTest, AFolderThatIsCopiedWholeKeepsItsOldPaths)
{
	FileWorld_T world("Стара назва в теці");
	world.WriteProject();
	world.WriteAsset("/Project/Модель/Дах.gltf", MakeGltfText("Ящик.bin", "../Дерево.png"), 9u);
	world.Open();
	(void)world.Do(MakeCommand(AssetCommandKind_E::Move, { OfAsset(6u, "/Project/Модель/Текстури/Дуб.png") }));
	const Files_D before = world.Capture();
	const std::vector<FString> problems = world.GetProblems();
	SAssetCommand copy =
		MakeCommand(AssetCommandKind_E::Duplicate, { OfPath("/Project/Модель", "/Project/Нове/Модель") });
	const AssetCommandPlan_D plan = world.Plan(copy);
	EXPECT_EQ(plan.LeftBehind, std::vector<FString> { "/Project/Дерево.png" });
	EXPECT_EQ(plan.WhyNotTogether, "");
	copy.Options.bMoveTogether = true;
	(void)world.Do(copy);
	EXPECT_TRUE(world.Tree.Exists("/Project/Нове/Модель/Текстури/Дуб.png"));
	EXPECT_TRUE(world.Tree.Exists("/Project/Нове/Дерево.png"));
	EXPECT_EQ(world.GetProblems(), problems);
	world.Undo();
	EXPECT_EQ(DescribeDifference(before, world.Capture()), "");
}

// A primary asset of a copied folder gets the next name that is free in it: also of what is copied with it and keeps its name.
// (Fails when the new names are chosen before the ones that stay are known: two files would get the one.)
TEST(PlanFilesTest, ANameThatACopyKeepsIsNotGivenToAnother)
{
	FileWorld_T world("Залишені імена");
	world.WriteProject();
	world.WriteAsset("/Project/Скарб/Кинджал.frt", "$type: FilesTest.Weapon\n", 20u);
	world.WriteAsset("/Project/Скарб/Кинджал_1.frt", "$type: FilesTest.Relic\n", 21u);
	world.Open();
	(void)world.Do(MakeCommand(AssetCommandKind_E::Duplicate, { OfPath("/Project/Скарб") }));
	EXPECT_TRUE(world.Tree.Read("/Project/Скарб_1/Кинджал_2.frt").Contains("FilesTest.Weapon"));
	EXPECT_TRUE(world.Tree.Read("/Project/Скарб_1/Кинджал_1.frt").Contains("FilesTest.Relic"));
	EXPECT_EQ(world.GetProblems(), std::vector<FString> {});
}

// The registry keeps one edge for the fields of a document that name the same asset, and every one of them is rewritten.
// (Fails when only the field that the edge names is.)
TEST(PlanFilesTest, EveryFieldOfACopyThatNamesACopyIsRewritten)
{
	FileWorld_T world("Кожне поле");
	world.WriteProject();
	world.WriteAsset(
		"/Project/Пара/Меч.frt", "$type: FilesTest.Weapon\nTwin: /Project/Пара/Щит.frt\nSpare: /Project/Пара/Щит.frt\n",
		20u);
	world.WriteAsset("/Project/Пара/Щит.frt", "$type: FilesTest.Weapon\n", 21u);
	world.WriteAsset(
		"/Project/Пара/Лати.frt", "$type: FilesTest.Weapon\nTwin: FileWeapon:Щит\nSpare: FileWeapon:Щит\n", 22u);
	world.Open();
	(void)world.Do(MakeCommand(AssetCommandKind_E::Duplicate, { OfPath("/Project/Пара") }));
	const FString byPath = world.Tree.Read("/Project/Пара_1/Меч_1.frt");
	EXPECT_TRUE(byPath.Contains("Twin: /Project/Пара_1/Щит_1.frt\n")) << byPath.CStr();
	EXPECT_TRUE(byPath.Contains("Spare: /Project/Пара_1/Щит_1.frt\n")) << byPath.CStr();
	const FString byName = world.Tree.Read("/Project/Пара_1/Лати_1.frt");
	EXPECT_TRUE(byName.Contains("Twin: \"FileWeapon:Щит_1\"\n")) << byName.CStr();
	EXPECT_TRUE(byName.Contains("Spare: \"FileWeapon:Щит_1\"\n")) << byName.CStr();
	EXPECT_EQ(world.GetProblems(), std::vector<FString> {});
}

TEST(PlanFilesTest, ACopyThatCannotSayWhatItIsIsRefusedAndOneThatCannotBeChangedIsTold)
{
	FileWorld_T world("Зламані копії");
	world.WriteProject();
	world.Tree.Write("/Project/Зламане/а.png", MakePngText(1u));
	world.Tree.Write("/Project/Зламане/а.png.meta", "FormatVersion: 1\nLabels: [ 1\n");
	world.Tree.Write("/Project/Новіше/б.png", MakePngText(2u));
	world.Tree.Write(
		"/Project/Новіше/б.png.meta", FString::Format("FormatVersion: 99\nGuid: {}\n", MakeId(20u).ToString()));
	world.WriteAsset(
		"/Project/Завтра/Меч.frt", "$type: FilesTest.Weapon\n$version: 9\nTwin: /Project/Завтра/Щит.frt\n", 21u);
	world.WriteAsset("/Project/Завтра/Щит.frt", "$type: FilesTest.Weapon\n", 22u);
	world.Open();
	const Files_D before = world.Capture();
	const AssetCommandOutcome_D broken =
		world.Run(MakeCommand(AssetCommandKind_E::Duplicate, { OfPath("/Project/Зламане") }));
	EXPECT_EQ(broken.State, AssetCommandState_E::Refused);
	EXPECT_TRUE(broken.Text.Contains("'/Project/Зламане/а.png.meta' cannot be read: mend it first"))
		<< broken.Text.CStr();
	const AssetCommandOutcome_D newer =
		world.Run(MakeCommand(AssetCommandKind_E::Duplicate, { OfPath("/Project/Новіше/б.png") }));
	EXPECT_EQ(newer.State, AssetCommandState_E::Refused);
	EXPECT_TRUE(newer.Text.Contains("was written by a newer engine: this one does not write it")) << newer.Text.CStr();
	EXPECT_EQ(DescribeDifference(before, world.Capture()), "");

	const AssetCommandPlan_D plan =
		world.Plan(MakeCommand(AssetCommandKind_E::Duplicate, { OfPath("/Project/Завтра") }));
	EXPECT_TRUE(plan.Refusals.empty()) << world.Describe(plan).CStr();
	EXPECT_EQ(
		plan.Notes,
		std::vector<FString> {
			"'/Project/Завтра/Меч.frt' was written by a newer engine: its copy still refers to the originals"
		});
}


// ---------------- Create ----------------

// Each kind that a person makes: a header, whose version is the type's of now, and nothing that equals a default; an asset without
// a problem that is read as its type.
TEST(PlanFilesTest, ANewDocumentOfEachKindIsWholeAndValid)
{
	FileWorld_T world("Нові");
	world.WriteProject();
	world.Open();


	struct Kind_D
	{
		const char* Type;
		const char* Row;
		const char* Text;
	};


	const Kind_D kinds[] = {
		{ "frt.Material", "", "$type: frt.Material\n$version: 4\n" },
		{ "FilesTest.Relic", "", "$type: FilesTest.Relic\n" },
		{ "frt.DataTable", "FilesTest.Loot", "$type: frt.DataTable\n$rowType: FilesTest.Loot\nRows: {}\n" },
		{ "frt.InputAction", "", "$type: frt.InputAction\n$version: 2\n" },
		{ "frt.InputActionMap", "", "$type: frt.InputActionMap\n$version: 2\n" }
	};
	for (const Kind_D& kind : kinds)
	{
		SCOPED_TRACE(kind.Type);
		SAssetCommand command = MakeCommand(AssetCommandKind_E::Create, { OfPath({}, "/Project/Нове/Річ.frt") });
		command.Options.DocumentType = kind.Type;
		command.Options.RowType = kind.Row;
		const Files_D before = world.Capture();
		const AssetCommandOutcome_D outcome = world.Do(command);
		EXPECT_EQ(outcome.Text, "Created Річ.frt.");
		EXPECT_EQ(world.Tree.Read("/Project/Нове/Річ.frt"), kind.Text);
		ASSERT_EQ(outcome.Assets.size(), 1u);
		EXPECT_EQ(world.PathOf(outcome.Assets[0].Guid), "/Project/Нове/Річ.frt");
		const std::shared_ptr<const CRegistryView> view = world.Registry->Acquire();
		SAssetData data;
		const std::optional<SRecordId> record = view->Find(outcome.Assets[0]);
		ASSERT_TRUE(record.has_value() && view->GetRecord(*record, data));
		EXPECT_EQ(data.Type, FindBoundDocumentType(kind.Type));
		EXPECT_EQ(data.Flags & ERecordFlags::StaleTags, ERecordFlags {});
		EXPECT_EQ(world.GetProblems(), std::vector<FString> {});
		world.Undo();
		EXPECT_EQ(DescribeDifference(before, world.Capture()), "") << "the folder went too";
	}
}

TEST(PlanFilesTest, WhatCannotBeCreatedIsRefusedWithItsReason)
{
	FileWorld_T world("Не нові");
	world.WriteProject();
	world.Open();
	const Files_D before = world.Capture();
	const auto refuse = [&world] (const char* Type, const char* Row, FStringView To, FStringView Says)
	{
		SCOPED_TRACE(FString(Says).CStr());
		SAssetCommand command = MakeCommand(AssetCommandKind_E::Create, { OfPath({}, To) });
		command.Options.DocumentType = Type;
		command.Options.RowType = Row;
		const AssetCommandOutcome_D outcome = world.Run(command);
		EXPECT_EQ(outcome.State, AssetCommandState_E::Refused);
		EXPECT_TRUE(outcome.Text.Contains(Says)) << outcome.Text.CStr();
	};
	refuse("FilesTest.Nothing", "", "/Project/а.frt", "FilesTest.Nothing");
	refuse("frt.DataTable", "", "/Project/а.frt", "$rowType");
	refuse("frt.DataTable", "FilesTest.Weapon", "/Project/а.frt", "FilesTest.Weapon");
	refuse("FilesTest.Loot", "", "/Project/а.frt", "FilesTest.Loot");
	refuse("FilesTest.Relic", "", "/Project/а.png", "its name has to end in .frt");
	refuse("FilesTest.Weapon", "", "/Project/Rifle.frt", "primary name 'FileWeapon:Rifle' is also the name of");
	refuse("FilesTest.Relic", "", "/Project/Зброя/rifle.frt", "is taken in that folder");
	refuse("", "", "/Project/а.frt", "needs a type");
	refuse("", "", "/Project/Модель/Assets.yml", "'/Project/Модель/Assets.yml' exists");
	EXPECT_EQ(DescribeDifference(before, world.Capture()), "");

	// The rules of a folder that has none yet.
	(void)world.Do(MakeCommand(AssetCommandKind_E::Create, { OfPath({}, "/Project/Зброя/Assets.yml") }));
	EXPECT_TRUE(world.Tree.Read("/Project/Зброя/Assets.yml").StartsWith("# "));
	EXPECT_EQ(world.GetProblems(), std::vector<FString> {});
}


// ---------------- Import ----------------

// The three answers to a name that somebody has, and that nobody has answered yet.
TEST(PlanFilesTest, ATakenNameWaitsForAnAnswerAndEachAnswerDoesWhatItSays)
{
	FileWorld_T world("Відповіді");
	world.WriteProject();
	const FString picture = world.WriteOutside("Дерево.png", MakePngText(77u));
	world.Open();
	const auto make = [&picture] (OnTaken_E Answer)
	{
		return MakeCommand(AssetCommandKind_E::Import, { OfPath(picture, "/Project/Дерево.png", Answer) });
	};
	const AssetCommandPlan_D asked = world.Plan(make(OnTaken_E::Ask));
	EXPECT_TRUE(asked.Refusals.empty()) << world.Describe(asked).CStr();
	ASSERT_EQ(asked.Choices.size(), 1u);
	EXPECT_EQ(asked.Choices[0].Subject, picture);
	EXPECT_EQ(asked.Choices[0].Proposed, "/Project/Дерево_1.png");
	EXPECT_EQ(asked.Choices[0].Candidates, std::vector<FString> { "/Project/Дерево.png" });
	EXPECT_TRUE(asked.Choices[0].bSelected);
	const AssetCommandOutcome_D unanswered = world.Run(make(OnTaken_E::Ask));
	EXPECT_EQ(unanswered.State, AssetCommandState_E::Refused);
	EXPECT_TRUE(unanswered.Text.Contains("nobody has said yet")) << unanswered.Text.CStr();

	const Files_D before = world.Capture();
	const AssetCommandOutcome_D skipped = world.Do(make(OnTaken_E::Skip));
	EXPECT_EQ(skipped.Text, "Imported nothing.");
	EXPECT_EQ(DescribeDifference(before, world.Capture()), "");
	EXPECT_EQ(world.Commands->DescribeUndo(), "");

	const AssetCommandOutcome_D replaced = world.Do(make(OnTaken_E::ReplaceContents));
	EXPECT_EQ(world.Tree.Read("/Project/Дерево.png"), MakePngText(77u));
	EXPECT_EQ(world.GuidAt("/Project/Дерево.png"), MakeId(1u)) << "it is a new version of the same asset";
	ASSERT_EQ(replaced.Assets.size(), 1u);
	EXPECT_EQ(replaced.Assets[0].Guid, MakeId(1u));
	EXPECT_EQ(DescribeDifference(before, world.Capture()), "changed: /Project/Дерево.png\n");

	(void)world.Do(make(OnTaken_E::KeepBoth));
	EXPECT_EQ(world.Tree.Read("/Project/Дерево_1.png"), MakePngText(77u));
	EXPECT_TRUE(world.GuidAt("/Project/Дерево_1.png").IsValid());
	EXPECT_EQ(world.GuidAt("/Project/Дерево.png"), MakeId(1u));
	world.Undo();
	world.Undo();
	EXPECT_EQ(DescribeDifference(before, world.Capture()), "");
	EXPECT_EQ(platform::ReadFileBytes(picture.ToPath())->size(), MakePngText(77u).Len()) << "the original stays there";
}

// (Fails when the first file of the import is named, whose place is free.)
TEST(PlanFilesTest, AnImportThatNobodyDecidedNamesTheFileThatWaits)
{
	FileWorld_T world("Чекає");
	world.WriteProject();
	const FString fresh = world.WriteOutside("Клен.png", MakePngText(70u));
	const FString taken = world.WriteOutside("Дерево.png", MakePngText(71u));
	world.Open();
	const AssetCommandOutcome_D outcome = world.Run(MakeCommand(
		AssetCommandKind_E::Import, { OfPath(fresh, "/Project/Клен.png"), OfPath(taken, "/Project/Дерево.png") }));
	EXPECT_EQ(outcome.State, AssetCommandState_E::Refused);
	EXPECT_TRUE(outcome.Text.Contains("nobody has said yet") && outcome.Text.Contains("Дерево.png"))
		<< outcome.Text.CStr();
	EXPECT_FALSE(outcome.Text.Contains("Клен.png")) << outcome.Text.CStr();
}

// One of the files is changed while the import runs, when another is there already: the import ends there. (Fails when it is
// planned again: the first file would come a second time, under the next free name.)
TEST(PlanFilesTest, AnImportThatIsInterruptedBringsNoFileTwice)
{
	FileWorld_T world("Не двічі");
	world.WriteProject();
	const FString fresh = world.WriteOutside("Клен.png", MakePngText(70u));
	const FString bark = world.WriteOutside("Кора.png", MakePngText(71u));
	world.Tree.Write("/Project/Клен.png", MakePngText(1u));
	world.Open();
	world.Tree.Vcs.SetDuringNextCheckOut([&world]
	{
		world.Tree.Write("/Project/Модель/Текстури/Кора.png", MakePngText(99u));
	});
	const AssetCommandOutcome_D outcome = world.Run(MakeCommand(
		AssetCommandKind_E::Import,
		{
			OfPath(fresh, "/Project/Клен.png", OnTaken_E::KeepBoth),
			OfPath(bark, "/Project/Модель/Текстури/Кора.png", OnTaken_E::ReplaceContents)
		}));
	EXPECT_EQ(outcome.State, AssetCommandState_E::NotApplied) << world.Describe(outcome).CStr();
	EXPECT_TRUE(outcome.Text.Contains("A part of it is done")) << outcome.Text.CStr();
	EXPECT_TRUE(world.Tree.Exists("/Project/Клен_1.png"));
	EXPECT_FALSE(world.Tree.Exists("/Project/Клен_2.png"));
	EXPECT_EQ(world.Tree.Read("/Project/Модель/Текстури/Кора.png"), MakePngText(99u)) << "what somebody wrote stays";
	world.Undo();
	EXPECT_FALSE(world.Tree.Exists("/Project/Клен_1.png"));
	EXPECT_EQ(world.Tree.Read("/Project/Модель/Текстури/Кора.png"), MakePngText(99u));
}

// A glTF brings what its URIs name, escaped or not, at the same places beside it; one whose file lies elsewhere is refused by
// itself, and the others of the command come all the same.
TEST(PlanFilesTest, AModelBringsItsNeighboursAndOneThatLeavesItsFolderStaysAlone)
{
	FileWorld_T world("Сусіди");
	world.WriteProject();
	const FString table = world.WriteOutside("Меблі/Стіл.gltf", MakeGltfText("Стіл.bin", "Дошки/Мій%20дуб.png"));
	(void)world.WriteOutside("Меблі/Стіл.bin", "abcd");
	(void)world.WriteOutside("Меблі/Дошки/Мій дуб.png", MakePngText(30u));
	const FString chair =
		world.WriteOutside("Меблі/Стілець.gltf", MakeGltfText("../Спільне.bin", "Дошки/Мій%20дуб.png"));
	(void)world.WriteOutside("Спільне.bin", "abcd");
	world.Open();
	const Files_D before = world.Capture();
	const SAssetCommand command = MakeCommand(
		AssetCommandKind_E::Import,
		{ OfPath(table, "/Project/Меблі/Стіл.gltf"), OfPath(chair, "/Project/Меблі/Стілець.gltf") });
	const AssetCommandPlan_D plan = world.Plan(command);
	EXPECT_TRUE(plan.Refusals.empty()) << world.Describe(plan).CStr();
	ASSERT_EQ(plan.Choices.size(), 2u);
	EXPECT_EQ(plan.Choices[0].Uses, 2u);
	EXPECT_TRUE(plan.Choices[0].Candidates.empty());
	EXPECT_TRUE(plan.Choices[1].Refusal.Contains("names '../Спільне.bin', which does not lie in or below its folder"))
		<< plan.Choices[1].Refusal.CStr();
	EXPECT_FALSE(plan.Choices[1].bSelected);
	const AssetCommandOutcome_D outcome = world.Do(command);
	EXPECT_TRUE(outcome.Text.StartsWith("Imported Стіл.gltf. Not imported: '")) << outcome.Text.CStr();
	EXPECT_EQ(
		DescribeDifference(before, world.Capture()),
		"new: /Project/Меблі/\nnew: /Project/Меблі/Дошки/\nnew: /Project/Меблі/Дошки/Мій дуб.png\n"
		"new: /Project/Меблі/Дошки/Мій дуб.png.meta\nnew: /Project/Меблі/Стіл.bin\nnew: /Project/Меблі/Стіл.gltf\n"
		"new: /Project/Меблі/Стіл.gltf.meta\n");
	EXPECT_EQ(world.Commands->DescribeUndo(), "Import Стіл.gltf");
	const AssetCommandOutcome_D alone =
		world.Run(MakeCommand(AssetCommandKind_E::Import, { OfPath(chair, "/Project/Меблі/Стілець.gltf") }));
	EXPECT_EQ(alone.State, AssetCommandState_E::Refused);

	// The buffer's name is taken now, and a URI cannot follow a new one: the second model gets a folder.
	SAssetCommand again =
		MakeCommand(AssetCommandKind_E::Import, { OfPath(table, "/Project/Меблі/Стіл.gltf", OnTaken_E::KeepBoth) });
	EXPECT_EQ(world.Plan(again).Choices.at(0).Proposed, "/Project/Меблі/Стіл/Стіл.gltf");
	(void)world.Do(again);
	EXPECT_TRUE(world.Tree.Exists("/Project/Меблі/Стіл/Дошки/Мій дуб.png"));
	EXPECT_EQ(world.GetProblems(), std::vector<FString> {});
}

// What a plan had to say beside the command's name is said when it is done, for whoever was asked nothing before. (Fails when
// the notes of a plan and what a copy does not find stay in the plan.)
TEST(PlanFilesTest, WhatThePlanHadToSayIsSaidWhenItIsDone)
{
	FileWorld_T world("Сказано");
	world.WriteProject();
	world.WriteAsset("/Project/Інше/Шабля.frt", "$type: FilesTest.Weapon\n", 7u, "FormerNames:\n  - Musket\n");
	const FString table = world.WriteOutside("Стіл.gltf", MakeGltfText("Стіл.bin", "Немає.png"));
	(void)world.WriteOutside("Стіл.bin", "abcd");
	world.Tree.Write("/Project/Чуже/Ящик.bin", "9876");
	world.Open();
	const auto isTold = [&world] (const AssetCommandOutcome_D& Outcome, FStringView Says)
	{
		EXPECT_EQ(Outcome.State, AssetCommandState_E::Applied) << world.Describe(Outcome).CStr();
		EXPECT_TRUE(std::ranges::any_of(Outcome.Problems, [Says] (const SDiagnostic& Problem)
		{
			return Problem.Severity == ESeverity::Warning && Problem.Message.Contains(Says);
		})) << world.Describe(Outcome).CStr();
	};
	const auto expect = [&isTold] (const AssetCommandOutcome_D& Outcome, FStringView Says)
	{
		EXPECT_TRUE(Outcome.Text.Contains(Says)) << Outcome.Text.CStr();
		isTold(Outcome, Says);
	};
	expect(
		world.Run(MakeCommand(AssetCommandKind_E::Import, { OfPath(table, "/Project/Меблі/Стіл.gltf") })),
		"names 'Немає.png', which is not there");
	expect(
		world.Run(MakeCommand(AssetCommandKind_E::Move, { OfAsset(2u, "/Project/Зброя/Musket.frt") })),
		"former name 'FileWeapon:Musket'");
	const AssetCommandOutcome_D copy =
		world.Run(MakeCommand(AssetCommandKind_E::Duplicate, { OfAsset(5u, "/Project/Інше/Ящик.gltf") }));
	expect(copy, "'/Project/Модель/Текстури/Кора.png' is not copied along");
	EXPECT_EQ(copy.Problems.size(), 1u) << "its buffer is, as with a move";
	// Two files stay behind, and the line has room for one: the other one's name is taken there by a file of somebody else.
	const AssetCommandOutcome_D taken =
		world.Run(MakeCommand(AssetCommandKind_E::Duplicate, { OfAsset(5u, "/Project/Чуже/Ящик.gltf") }));
	expect(taken, "'/Project/Модель/Текстури/Кора.png' is not copied along, and the copy looks for it beside itself");
	isTold(
		taken,
		"'/Project/Модель/Ящик.bin' is not copied along, and the copy uses the 'Ящик.bin' that is there already");
}

// A file that no importer takes is copied and is in no list of the assets: the line about the import says so, once for the
// files of one kind, and for a table how it becomes one. What a model needs beside it is no such file, whether it is imported
// alone or with its folder. (Fails when the import says only how many files it brought.)
TEST(PlanFilesTest, AnImportNamesTheFilesThatWillBeNoAssets)
{
	FileWorld_T world("Не ресурси");
	world.WriteProject();
	const FString picture = world.WriteOutside("Клен.png", MakePngText(70u));
	const FString prices = world.WriteOutside("Ціни.csv", "Name,Price\nМеч,3\n");
	const FString table = world.WriteOutside("Стіл.gltf", MakeGltfText("Стіл.bin", "Дошки/Дуб.png"));
	(void)world.WriteOutside("Стіл.bin", "abcd");
	(void)world.WriteOutside("Дошки/Дуб.png", MakePngText(30u));
	(void)world.WriteOutside("Тека/Крісло.gltf", MakeGltfText("Крісло.bin", "Дуб.png"));
	(void)world.WriteOutside("Тека/Крісло.bin", "abcd");
	(void)world.WriteOutside("Тека/Дуб.png", MakePngText(31u));
	(void)world.WriteOutside("Тека/б.docx", "б");
	(void)world.WriteOutside("Тека/а.DOCX", "а");
	world.Open();
	const FString csv =
		"nothing imports 'Ціни.csv', so it is no asset: a CSV table needs a rule that names its row type "
		"(Docs/Assets.md, \"A CSV file as a table\")";
	const AssetCommandOutcome_D two = world.Run(MakeCommand(
		AssetCommandKind_E::Import, { OfPath(picture, "/Project/Клен.png"), OfPath(prices, "/Project/Ціни.csv") }));
	EXPECT_EQ(two.State, AssetCommandState_E::Applied) << world.Describe(two).CStr();
	EXPECT_EQ(two.Text, FString::Format("Imported 2 files. Note: {}.", csv));
	EXPECT_TRUE(world.Tree.Exists("/Project/Ціни.csv"));

	const AssetCommandPlan_D model =
		world.Plan(MakeCommand(AssetCommandKind_E::Import, { OfPath(table, "/Project/Меблі/Стіл.gltf") }));
	EXPECT_EQ(model.Notes, std::vector<FString> {}) << "its buffer comes with it";
	const AssetCommandPlan_D folder =
		world.Plan(MakeCommand(AssetCommandKind_E::Import, { OfPath(world.GetOutside("Тека"), "/Project/Тека") }));
	EXPECT_EQ(folder.Notes, std::vector<FString> { "nothing imports 'а.DOCX' and 1 more, so they are no assets" });

	// A rule of the folder where it goes makes it one.
	world.Tree.Write(
		"/Project/Таблиці/Assets.yml",
		"FormatVersion: 1\nRules:\n  - { Match: \"*.csv\", Importer: DataTable.Csv, Settings: { RowType: FilesTest.Loot } }\n");
	EXPECT_EQ(
		world.Plan(MakeCommand(AssetCommandKind_E::Import, { OfPath(prices, "/Project/Таблиці/Ціни.csv") })).Notes,
		std::vector<FString> {});
}

// The buffer of a model that the project has already is read by that model, whether it is there or was missing until now.
// (Fails when only the models of the same import count: the line calls it a file that nothing imports.)
TEST(PlanFilesTest, AnImportedFileThatAModelOfTheProjectReadsIsNotCalledUnused)
{
	FileWorld_T world("Буфер");
	world.WriteProject();
	world.WriteAsset("/Project/Меблі/Стіл.gltf", MakeGltfText("Стіл.bin", "../Дерево.png"), 9u);
	const FString buffer = world.WriteOutside("буфер.bin", "abcd");
	world.Open();
	const auto importTo = [&] (FStringView To)
	{
		return world.Run(MakeCommand(AssetCommandKind_E::Import, { OfPath(buffer, To, OnTaken_E::ReplaceContents) }))
			.Text;
	};
	EXPECT_EQ(importTo("/Project/Модель/Ящик.bin"), "Imported буфер.bin.");
	EXPECT_EQ(world.Tree.Read("/Project/Модель/Ящик.bin"), "abcd");
	EXPECT_EQ(importTo("/Project/Меблі/Стіл.bin"), "Imported буфер.bin.");
	EXPECT_EQ(
		importTo("/Project/Меблі/Інше.bin"),
		"Imported буфер.bin. Note: nothing imports 'Інше.bin', so it is no asset.");
}

// A neighbour that two models share comes with the one that is imported, when the other is refused. (Fails when a refused line
// keeps the places that it had taken before the refusal.)
TEST(PlanFilesTest, ARefusedModelTakesNoSharedNeighbourAway)
{
	FileWorld_T world("Спільне");
	world.WriteProject();
	const FString broken = world.WriteOutside("Стіл.gltf", MakeGltfText("Спільне.bin", "Ялина.png"));
	const FString whole = world.WriteOutside("Стілець.gltf", MakeGltfText("Спільне.bin", "Клен.png"));
	(void)world.WriteOutside("Спільне.bin", "abcd");
	(void)world.WriteOutside("Клен.png", MakePngText(30u));
	(void)world.WriteOutside("Ялина.png", MakePngText(31u));
	(void)world.WriteOutside("Ялина.png.meta", "Guid: [\n");
	world.Open();
	const AssetCommandOutcome_D outcome = world.Do(MakeCommand(
		AssetCommandKind_E::Import,
		{ OfPath(broken, "/Project/Меблі/Стіл.gltf"), OfPath(whole, "/Project/Меблі/Стілець.gltf") }));
	EXPECT_TRUE(outcome.Text.Contains("cannot be read: mend it first")) << outcome.Text.CStr();
	EXPECT_EQ(outcome.LeftOut, std::vector<FString> { broken });
	EXPECT_FALSE(world.Tree.Exists("/Project/Меблі/Стіл.gltf"));
	EXPECT_TRUE(world.Tree.Exists("/Project/Меблі/Стілець.gltf"));
	EXPECT_TRUE(world.Tree.Exists("/Project/Меблі/Клен.png"));
	EXPECT_TRUE(world.Tree.Exists("/Project/Меблі/Спільне.bin"));
	EXPECT_EQ(world.GetProblems(), std::vector<FString> {});
}

// A folder of the project that is a junction leads somewhere else: what an import replaces does not lie there, nor what a meta
// there had lost. (Fails when only the places of new files are asked for the folders above them.)
TEST(PlanFilesTest, AnImportReplacesNothingBehindALink)
{
	FileWorld_T world("За ланкою");
	world.WriteProject();
	const FString table = world.WriteOutside("Стіл.gltf", MakeGltfText("Стіл.bin", "Дошки/Дуб.png"));
	(void)world.WriteOutside("Стіл.bin", "abcd");
	(void)world.WriteOutside("Дошки/Дуб.png", MakePngText(30u));
	world.Open();
	const std::filesystem::path elsewhere = world.Tree.Tree / "Деінде";
	std::error_code ec;
	std::filesystem::create_directories(elsewhere, ec);
	const std::filesystem::path link = world.Tree.Abs("/Project/Модель/Дошки");
	ASSERT_TRUE(test::discovery::MakeJunction(link, elsewhere));
	for (const char* there : { "Дуб.png", "Дуб.png.meta" })
	{
		SCOPED_TRACE(there);
		const std::filesystem::path file = elsewhere / FStringView(there).ToPath();
		ASSERT_TRUE(platform::WriteFileText(file, "somebody's\n"));
		const Files_D before = FileWorld_T::CaptureAt(elsewhere, "Деінде");
		const AssetCommandOutcome_D outcome = world.Run(MakeCommand(
			AssetCommandKind_E::Import, { OfPath(table, "/Project/Модель/Стіл.gltf", OnTaken_E::ReplaceContents) }));
		EXPECT_EQ(outcome.State, AssetCommandState_E::Refused) << world.Describe(outcome).CStr();
		EXPECT_TRUE(world.Describe(outcome).Contains("'/Project/Модель/Дошки' is a link"))
			<< world.Describe(outcome).CStr();
		EXPECT_EQ(DescribeDifference(before, FileWorld_T::CaptureAt(elsewhere, "Деінде")), "");
		EXPECT_FALSE(world.Tree.Exists("/Project/Модель/Стіл.gltf"));
		std::filesystem::remove(file, ec);
	}
	test::discovery::RemoveJunction(link);
}

// The metas of files from another project: each keeps its GUID, unless somebody here has it; then the file is somebody new, and
// what comes with it refers to that. (Fails when the GUID of a live asset is written a second time.)
TEST(PlanFilesTest, AnImportedFileKeepsItsIdentityUnlessSomebodyHereHasIt)
{
	FileWorld_T world("Особи");
	world.WriteProject();
	const auto writeOutside = [&world] (FStringView Path, FStringView Text, uint8 Number, FStringView Rest = {})
	{
		(void)world.WriteOutside(Path, Text);
		(void)world.WriteOutside(
			FString(Path) + ".meta",
			FString::Format("FormatVersion: 1\nGuid: {}\n{}", MakeId(Number).ToString(), Rest));
	};
	// 2 is Rifle's here, and 40 nobody's.
	writeOutside("Набір/Меч.frt", FString::Format("$type: FilesTest.Weapon\nTwin: {}\n", FileWorld_T::RefTo(2u)), 40u);
	writeOutside("Набір/Щит.frt", FString::Format("$type: FilesTest.Weapon\nTwin: {}\n", FileWorld_T::RefTo(40u)), 2u);
	writeOutside("Набір/Глибше/Лук.png", MakePngText(3u), 41u, "Labels:\n  - Чуже\n");
	(void)world.WriteOutside("Набір/Assets.yml", "FormatVersion: 1\nScan:\n  Exclude: [ \"*.tmp.png\" ]\n");
	(void)world.WriteOutside("Набір/а.tmp.png", MakePngText(4u));
	(void)world.WriteOutside("Набір/Зниклий.png.meta", "FormatVersion: 1\n");
	(void)world.WriteOutside("Зламане.png", MakePngText(5u));
	(void)world.WriteOutside("Зламане.png.meta", "Guid: [\n");
	world.Open();
	const Files_D before = world.Capture();
	const AssetCommandPlan_D plan =
		world.Plan(MakeCommand(AssetCommandKind_E::Import, { OfPath(world.GetOutside("Набір"), "/Project/Набір") }));
	EXPECT_TRUE(plan.Refusals.empty()) << world.Describe(plan).CStr();
	ASSERT_EQ(plan.Choices.size(), 1u);
	EXPECT_EQ(plan.Choices[0].Uses, 5u);
	const AssetCommandOutcome_D outcome =
		world.Do(MakeCommand(AssetCommandKind_E::Import, { OfPath(world.GetOutside("Набір"), "/Project/Набір") }));
	EXPECT_EQ(world.GuidAt("/Project/Набір/Меч.frt"), MakeId(40u));
	EXPECT_EQ(world.GuidAt("/Project/Набір/Глибше/Лук.png"), MakeId(41u));
	EXPECT_EQ(world.MetaOf("/Project/Набір/Глибше/Лук.png").Labels, std::vector<FString> { "Чуже" });
	EXPECT_EQ(world.GuidAt("/Project/Зброя/Rifle.frt"), MakeId(2u));
	const SGuid shield = world.GuidAt("/Project/Набір/Щит.frt");
	EXPECT_TRUE(shield.IsValid());
	EXPECT_NE(shield, MakeId(2u));
	EXPECT_TRUE(world.Tree.Read("/Project/Набір/Меч.frt").Contains(shield.ToString()));
	EXPECT_TRUE(world.Tree.Read("/Project/Набір/Щит.frt").Contains(MakeId(40u).ToString()));
	EXPECT_TRUE(world.Tree.Exists("/Project/Набір/а.tmp.png"));
	EXPECT_FALSE(world.Tree.Exists("/Project/Набір/а.tmp.png.meta")) << "its own rules leave it out";
	EXPECT_FALSE(world.Tree.Exists("/Project/Набір/Зниклий.png.meta"));
	EXPECT_EQ(outcome.Assets.size(), 3u);
	EXPECT_EQ(world.GetProblems(), std::vector<FString> {});

	// Its GUIDs are retired after the undo and the deletion of what it made: nobody gets them again.
	world.Undo();
	EXPECT_EQ(DescribeDifference(before, world.Capture()), "");

	const AssetCommandOutcome_D broken = world.Run(
		MakeCommand(AssetCommandKind_E::Import, { OfPath(world.GetOutside("Зламане.png"), "/Project/Зламане.png") }));
	EXPECT_EQ(broken.State, AssetCommandState_E::Refused);
	EXPECT_TRUE(broken.Text.Contains("cannot be read: mend it first")) << broken.Text.CStr();
	const AssetCommandOutcome_D inside = world.Run(MakeCommand(
		AssetCommandKind_E::Import,
		{ OfPath(FString::FromPath(world.Tree.Abs("/Project/Дерево.png")), "/Project/Клен.png") }));
	EXPECT_EQ(inside.State, AssetCommandState_E::Refused);
	EXPECT_TRUE(inside.Text.Contains("is among the assets already")) << inside.Text.CStr();
}

// A GUID that the ledger retired is given to nobody, also when the asset that absorbed its own is gone: whoever saved it outside
// the project would find the imported file in its place. (Fails when only the ids that still lead somewhere are asked for.)
TEST(PlanFilesTest, AnImportedFileGetsNoIdentityThatTheLedgerRetired)
{
	FileWorld_T world("Відставка");
	world.WriteProject();
	const std::filesystem::path rules = world.Tree.Tree.ProjectDir() / "Config" / "Assets.yml";
	std::error_code ec;
	std::filesystem::create_directories(rules.parent_path(), ec);
	ASSERT_TRUE(platform::WriteFileText(rules, "FormatVersion: 1\nSafety: { IdLedger: true }\n"));
	SIdLedgerEntry entry;
	entry.Retired = SAssetId { MakeId(40u), 0u };
	entry.Canonical = SAssetId { MakeId(41u), 0u };   // which is not here any more either
	entry.Kind = EIdLedgerKind::Consolidation;
	FString ledger;
	ASSERT_TRUE(EmitIdLedger(std::span<const SIdLedgerEntry>(&entry, 1u), ledger));
	const std::filesystem::path file = GetIdLedgerPath(world.Tree.Tree.ProjectDir());
	std::filesystem::create_directories(file.parent_path(), ec);
	ASSERT_TRUE(platform::WriteFileText(file, ledger));
	const FString picture = world.WriteOutside("Клен.png", MakePngText(50u));
	(void)world.WriteOutside("Клен.png.meta", FString::Format("FormatVersion: 1\nGuid: {}\n", MakeId(40u).ToString()));
	world.Open();
	(void)world.Do(MakeCommand(AssetCommandKind_E::Import, { OfPath(picture, "/Project/Клен.png") }));
	EXPECT_TRUE(world.GuidAt("/Project/Клен.png").IsValid());
	EXPECT_NE(world.GuidAt("/Project/Клен.png"), MakeId(40u));
}

// A file that takes the place of one that is here is a new version of that asset, whatever identity it had where it comes from:
// what comes with it refers to the asset that is here. (Fails when the meta of a file that replaces another is not read.)
TEST(PlanFilesTest, WhatComesWithAReplacementRefersToTheAssetThatIsHere)
{
	FileWorld_T world("Нова версія");
	world.WriteProject();
	const auto writeOutside = [&world] (FStringView Path, FStringView Text, uint8 Number)
	{
		(void)world.WriteOutside(
			FString(Path) + ".meta", FString::Format("FormatVersion: 1\nGuid: {}\n", MakeId(Number).ToString()));
		return world.WriteOutside(Path, Text);
	};
	const FString picture = writeOutside("Дерево.png", MakePngText(50u), 40u);
	const FString sword =
		writeOutside("Меч.frt", FString::Format("$type: FilesTest.Weapon\nIcon: {}\n", FileWorld_T::RefTo(40u)), 41u);
	world.Open();
	const AssetCommandOutcome_D outcome = world.Do(MakeCommand(
		AssetCommandKind_E::Import,
		{
			OfPath(sword, "/Project/Зброя/Меч.frt"),
			OfPath(picture, "/Project/Дерево.png", OnTaken_E::ReplaceContents)
		}));
	EXPECT_EQ(world.Tree.Read("/Project/Дерево.png"), MakePngText(50u)) << world.Describe(outcome).CStr();
	EXPECT_EQ(world.GuidAt("/Project/Дерево.png"), MakeId(1u));
	EXPECT_EQ(world.GuidAt("/Project/Зброя/Меч.frt"), MakeId(41u));
	const FString text = world.Tree.Read("/Project/Зброя/Меч.frt");
	EXPECT_TRUE(text.Contains(MakeId(1u).ToString())) << text.CStr();
	EXPECT_FALSE(text.Contains(MakeId(40u).ToString())) << text.CStr();
	EXPECT_EQ(world.GetProblems(), std::vector<FString> {});
}


// ---------------- SetMeta ----------------

TEST(PlanFilesTest, AMetaKeepsWhateverAnEditDoesNotName)
{
	FileWorld_T world("Мета");
	world.WriteProject();
	world.Tree.Write("/Project/Зламане.png", MakePngText(1u));
	world.Tree.Write("/Project/Зламане.png.meta", "Guid: [\n");
	world.Open();
	const auto make = [] (reflect::EReflectedEditOp Op, FStringView Path, uint8 Number)
	{
		SAssetCommand command = MakeCommand(AssetCommandKind_E::SetMeta, { OfAsset(Number) });
		command.Edit.Op = Op;
		command.Edit.FieldPath = Path;
		return command;
	};
	const Files_D before = world.Capture();
	(void)world.Do(make(reflect::EReflectedEditOp::AddKey, "Labels.Нова", 4u));
	EXPECT_EQ(world.MetaOf("/Project/Зброя/Лук.frt").Labels, (std::vector<FString> { "Нова", "Стара" }));
	(void)world.Do(make(reflect::EReflectedEditOp::RemoveKey, "Labels.Стара", 4u));
	EXPECT_EQ(world.MetaOf("/Project/Зброя/Лук.frt").Labels, std::vector<FString> { "Нова" });
	(void)world.Do(make(reflect::EReflectedEditOp::Set, "RebuildNonce", 4u));
	const std::optional<SGuid> nonce = world.MetaOf("/Project/Зброя/Лук.frt").RebuildNonce;
	ASSERT_TRUE(nonce.has_value() && nonce->IsValid());
	(void)world.Do(make(reflect::EReflectedEditOp::Set, "RebuildNonce", 4u));
	EXPECT_NE(world.MetaOf("/Project/Зброя/Лук.frt").RebuildNonce, nonce) << "each time another";
	world.Undo();
	EXPECT_EQ(world.MetaOf("/Project/Зброя/Лук.frt").RebuildNonce, nonce);
	(void)world.Do(make(reflect::EReflectedEditOp::Reset, "RebuildNonce", 4u));
	EXPECT_FALSE(world.MetaOf("/Project/Зброя/Лук.frt").RebuildNonce.has_value());
	EXPECT_EQ(world.MetaOf("/Project/Зброя/Лук.frt").Guid, MakeId(4u));
	world.Undo();
	world.Undo();
	world.Undo();
	world.Undo();
	EXPECT_EQ(DescribeDifference(before, world.Capture()), "");
	EXPECT_EQ(world.Run(make(reflect::EReflectedEditOp::Set, "Guid", 4u)).State, AssetCommandState_E::Refused);
	SAssetCommand broken = make(reflect::EReflectedEditOp::AddKey, "Labels.Нова", 4u);
	broken.Items = { OfPath("/Project/Зламане.png") };
	EXPECT_EQ(world.Run(broken).State, AssetCommandState_E::Refused);
	EXPECT_EQ(DescribeDifference(before, world.Capture()), "");
}

// Git writes the metas of old places again, with what others have changed in them: the settings go to the assets, which keep who
// they are and were, and those metas go, of many assets in one operation. (Fails when the asset takes the former paths too, and
// when a meta goes that is something else by now.)
TEST(PlanFilesTest, WhatTheMetasOfOldPlacesSayGoesToTheirAssets)
{
	FileWorld_T world("Старі місця");
	world.WriteProject();
	world.WriteAsset(
		"/Project/Дерево.png", MakePngText(10u), 1u,
		"Labels:\n  - Моя\nFormerNames:\n  - Oak\nAliases:\n  - 7e2a3f4b5c6d4e7f8a0b1c2d3e4f5061\n"
		"FormerPaths:\n  - /Project/Ліс/Дерево.png\n");
	const FString old = "/Project/Ліс/Дерево.png.meta";
	const FString oldBow = "/Project/Ліс/Лук.frt.meta";
	const auto writeOld = [&] (const FString& Path, uint8 Number, FStringView Rest)
	{
		world.Tree.Write(Path, FString::Format("FormatVersion: 1\nGuid: {}\n{}", MakeId(Number).ToString(), Rest));
	};
	writeOld(old, 1u, "Labels:\n  - Їхня\nFormerPaths:\n  - /Project/Давно.png\nCook: Never\n");
	writeOld(oldBow, 4u, "Labels:\n  - Друга\n");
	world.Tree.Write("/Project/Ліс/Пень.txt", "лишається");
	world.Open();
	const SAssetMeta before = world.MetaOf("/Project/Дерево.png");
	const Files_D files = world.Capture();
	SAssetCommand take = MakeCommand(AssetCommandKind_E::SetMeta, { OfAsset(1u), OfAsset(4u) });
	take.Items[0].From = old;
	take.Items[1].From = oldBow;
	const AssetCommandPlan_D plan = world.Plan(take);
	EXPECT_EQ(plan.Op.Steps.size(), 4u) << world.Describe(plan).CStr();
	(void)world.Do(take);
	EXPECT_EQ(DescribeAssetCommand(take), "Replace settings with those of 2 metas");
	SAssetMeta wanted = before;
	wanted.Labels = { "Їхня" };
	wanted.Cook = ECookRule::Never;
	FString wantedText;
	ASSERT_TRUE(EmitMeta(wanted, wantedText));
	EXPECT_EQ(world.Tree.Read("/Project/Дерево.png.meta"), wantedText);
	EXPECT_EQ(world.MetaOf("/Project/Зброя/Лук.frt").Labels, std::vector<FString> { "Друга" });
	EXPECT_FALSE(world.Tree.Exists(old) || world.Tree.Exists(oldBow));
	world.Undo();
	EXPECT_EQ(DescribeDifference(files, world.Capture()), "");

	take.Items.pop_back();
	EXPECT_EQ(DescribeAssetCommand(take), "Replace settings with those of Дерево.png.meta");
	const auto expectRefusal = [&] (FStringView Reason)
	{
		const AssetCommandPlan_D refused = world.Plan(take);
		ASSERT_EQ(refused.Refusals.size(), 1u) << world.Describe(refused).CStr();
		EXPECT_TRUE(refused.Refusals[0].Message.Contains(Reason)) << refused.Refusals[0].Message.CStr();
	};
	world.Tree.Write("/Project/Ліс/Дерево.png", MakePngText(11u));
	expectRefusal("'/Project/Ліс/Дерево.png.meta' has changed since: look again");
	std::filesystem::remove(world.Tree.Abs("/Project/Ліс/Дерево.png"));
	writeOld(old, 9u, "");
	expectRefusal("'/Project/Ліс/Дерево.png.meta' is the meta of another asset");
	world.Tree.Write(old, MakeConflictedMeta(1u));
	expectRefusal("has merge conflicts");
	std::filesystem::remove(world.Tree.Abs(old));
	expectRefusal("'/Project/Ліс/Дерево.png.meta' has changed since: look again");

	// One that says the same goes, and only as long as it does: git may have written it once more.
	constexpr FStringLiteral kSame = "Labels:\n  - Стара\nFormerPaths:\n  - /Project/Давно.frt\n";
	SAssetCommand spare = MakeCommand(AssetCommandKind_E::Delete, { OfPath(oldBow) });
	spare.Items[0].With = OfAsset(4u).Asset;
	writeOld(oldBow, 4u, kSame);
	const AssetCommandPlan_D goes = world.Plan(spare);
	EXPECT_TRUE(goes.Refusals.empty()) << world.Describe(goes).CStr();
	EXPECT_EQ(goes.Op.Steps.size(), 1u) << world.Describe(goes).CStr();
	take = spare;
	for (const FStringView rest : { FStringView("Labels:\n  - Нова\n"), FStringView("Cook: Never\n") })
	{
		writeOld(oldBow, 4u, rest);
		expectRefusal("'/Project/Ліс/Лук.frt.meta' has changed since: look again");
	}
	writeOld(oldBow, 9u, "");
	expectRefusal("'/Project/Ліс/Лук.frt.meta' has changed since: look again");
	spare.Items[0].With = {};
	EXPECT_TRUE(world.Plan(spare).Refusals.empty()) << "somebody who names the file itself means it";
}

// Of the metas that an edit writes, the ones that lose a `#` comment by it, and none that it leaves as it is. A repair, which
// writes metas as well, names them the same way. (Fails when either does not say it.)
TEST(PlanFilesTest, AnEditAndARepairNameTheMetasThatLoseTheirComments)
{
	FileWorld_T world("Коментарі мети");
	world.WriteProject();
	world.WriteAsset("/Project/Дерево.png", MakePngText(10u), 1u, "# з лісу\n");
	world.WriteAsset("/Project/Зброя/Bow.frt", "$type: FilesTest.Weapon\n", 3u, "Labels:\n  - Нова\n# має її вже\n");
	world.Open();
	SAssetCommand edit = MakeCommand(AssetCommandKind_E::SetMeta, { OfAsset(1u), OfAsset(4u) });
	edit.Edit.Op = reflect::EReflectedEditOp::AddKey;
	edit.Edit.FieldPath = "Labels.Нова";
	const FString lost = NameLostComments("'/Project/Дерево.png.meta'");
	EXPECT_EQ(world.Plan(edit).Notes, std::vector<FString> { lost });

	SAssetCommand repair = MakeCommand(AssetCommandKind_E::Repair);
	SLifecycleAction& action = repair.Repairs.emplace_back();
	action.Kind = ELifecycleAction::ReGuid;
	action.Path = "/Project/Дерево.png.meta";
	action.Guid = MakeId(9u);
	action.Remap = { { MakeId(1u), action.Guid } };
	const AssetCommandPlan_D plan = world.Plan(repair);
	EXPECT_EQ(plan.Op.Steps.size(), 1u) << world.Describe(plan).CStr();
	EXPECT_EQ(plan.Notes, std::vector<FString> { lost });

	const Files_D before = world.Capture();
	ExpectNoted(world.Run(edit), lost);
	EXPECT_FALSE(world.Tree.Read("/Project/Дерево.png.meta").Contains("#"));
	EXPECT_EQ(world.Plan(repair).Notes, std::vector<FString> {}) << "it has none any more";
	world.Undo();
	EXPECT_EQ(DescribeDifference(before, world.Capture()), "") << "they are back";
	ExpectNoted(world.Run(repair), lost);
}
#endif
