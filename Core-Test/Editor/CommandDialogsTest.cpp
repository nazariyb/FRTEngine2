// What the commands ask before they run (Editor/Source/CommandDialogs.h), over plans that nobody made. Invariants:
// - a plan that has nothing to ask is submitted at once, and when it is refused the line about the commands shows why; what
//   has something to ask is never submitted unasked, refused or not, nor on a plan of the project as it was before;
// - each dialog says what the plan found, and what the user makes of it is in the command that is submitted, by the items
//   and options that its kind has;
// - what refuses the plan is said in the dialog, whose last button alone can be pressed then;
// - a deletion offers to put another asset in the place of what is deleted, and Enter alone never deletes;
// - while a dialog is open the plan is made again when the registry, a document or what the user chose changes: until it is
//   there only Cancel can be pressed, and what the user had changed stays; a registry that changes all the time leaves the
//   buttons free most of it;
// - commands are asked one after another, and one whose documents are saved first may ask again;
// - an answer that takes more along is planned once more, and only unsaved files and what refuses it are shown then.
#include "UI/Assets/WidgetTestWorld.h"

#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)
#include <algorithm>
#include <map>
#include <optional>

#include "TestCommon.h"

#include "Assets/Meta/AssetCommandRunner.h"
#include "Assets/Meta/AssetCommands.h"

#include "CommandDialogs.h"
#include "DialogQueue.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::editor;


namespace
{
using Names_T = std::vector<FString>;
using enum AssetCommandKind_E;

constexpr FStringLiteral kBrick = "/Project/Images/Цегла.png";
constexpr FStringLiteral kTree = "/Project/Images/Дерево.png";

[[nodiscard]] Names_T ButtonsOf (const EditorDialog_D& Dialog)
{
	Names_T buttons;
	for (const DialogButton_D& button : Dialog.Buttons)
	{
		buttons.push_back(button.Refusal.IsEmpty() ? button.Label : FString::Format("({})", button.Label));
	}
	return buttons;
}

[[nodiscard]] Names_T LinesOf (const DialogList_D& List)
{
	Names_T lines;
	for (const DialogListLine_D& line : List.Lines)
	{
		lines.push_back(line.Where.IsEmpty() ? line.Subject : FString::Format("{} | {}", line.Subject, line.Where));
	}
	return lines;
}

[[nodiscard]] PlanChoice_D MakeChoice (FStringView Subject, FStringView Proposed, std::vector<FString> Candidates = {})
{
	PlanChoice_D choice;
	choice.Subject = FString(Subject);
	choice.Proposed = FString(Proposed);
	choice.Candidates = std::move(Candidates);
	return choice;
}

[[nodiscard]] SDiagnostic MakeRefusal (FStringView Message)
{
	SDiagnostic refusal;
	refusal.Severity = ESeverity::Error;
	refusal.Message = FString(Message);
	return refusal;
}


// The dialogs over a project, and in place of the editor's commands something that makes any plan and runs nothing.
struct CommandWorld_T : test::WidgetTestWorld_T
{
	CommandWorld_T ()
	{
		Host.RequestPlan = [this] (SAssetCommand Command)
		{
			Requested.push_back(std::move(Command));
			return static_cast<uint64>(Requested.size());
		};
		Host.GetPlan = [this] (uint64 Ticket) -> const AssetCommandPlan_D*
		{
			if (bHoldPlans)
			{
				return nullptr;
			}
			Made = Plan(Requested[Ticket - 1u]);
			return &*Made;
		};
		Host.GetState = [] (uint64) { return AssetCommandState_E::Running; };
		Host.Submit = [this] (SAssetCommand Command) { Submitted.push_back(std::move(Command)); };
		Host.GetDocumentStamp = [this] (const SAssetCommand&) { return DocumentStamp; };
		Host.View = &View();
	}

	// ---- commands ----
	[[nodiscard]] SAssetCommand Make (AssetCommandKind_E Kind, std::initializer_list<FStringView> Paths = {}) const
	{
		SAssetCommand command;
		command.Kind = Kind;
		for (const FStringView path : Paths)
		{
			command.Items.push_back({ IdOf(path), {}, {} });
		}
		return command;
	}

	[[nodiscard]] AssetUse_D MakeUse (
		FStringView User,
		FStringView Where,
		AssetUseKind_E Kind = AssetUseKind_E::Reference)
	{
		AssetUse_D use;
		use.UserPath = FString(User);
		use.Where = FString(Where);
		use.Kind = Kind;
		return use;
	}

	// The dialog of Command over Given, as it is shown.
	[[nodiscard]] EditorDialog_D Show (const SAssetCommand& Command, const AssetCommandPlan_D& Given) const
	{
		EditorDialog_D dialog = MakeCommandDialog(Command, Given, View());
		UpdateCommandDialog(Command, Given, dialog);
		return dialog;
	}

	// ---- frames of the editor ----
	void Step (uint32 Count = 1u)
	{
		for (uint32 i = 0u; i < Count; ++i)
		{
			Host.Seconds += 1.0 / 60.0;
			Dialogs.Update(Host, Queue);
			Frames.Run([this] { Queue.Draw(bUnattended, { &View(), nullptr, {} }); });
		}
	}

	void PressKey (ImGuiKey Key)
	{
		ImGui::GetIO().AddKeyEvent(Key, true);
		Step(2u);
		ImGui::GetIO().AddKeyEvent(Key, false);
		Step(2u);
	}

	// The dialog that is open, which only a scripted answer or a key ends.
	[[nodiscard]] EditorDialog_D* GetShown ()
	{
		for (uint64 number = 1u; number < 40u; ++number)
		{
			if (EditorDialog_D* const dialog = Queue.Find(number))
			{
				return dialog;
			}
		}
		return nullptr;
	}

	CommandDialogsHost_H Host;
	CommandDialogs_T Dialogs;
	DialogQueue_T Queue;
	std::function<AssetCommandPlan_D(const SAssetCommand&)> Plan = [] (const SAssetCommand&)
	{
		return AssetCommandPlan_D {};
	};
	std::optional<AssetCommandPlan_D> Made;
	std::vector<SAssetCommand> Requested;
	std::vector<SAssetCommand> Submitted;
	uint64 DocumentStamp = 0u;
	bool bHoldPlans = false;
	bool bUnattended = false;
};
}


TEST(CommandDialogsTest, ADeletionSaysWhoUsesItAndOffersAReplacement)
{
	FRT_TEST_MEMORY_POOL();
	CommandWorld_T world;
	const SAssetCommand command = world.Make(Delete, { kBrick, kTree });
	AssetCommandPlan_D plan;
	EditorDialog_D dialog = world.Show(command, plan);
	EXPECT_EQ(dialog.Title, "Delete 2 assets: Цегла.png, Дерево.png");
	EXPECT_EQ(dialog.Text, "Nothing uses them.");
	EXPECT_EQ(
		dialog.Notes,
		(Names_T {
			"Paths written as plain text in code are not found.",
			"The files go to the Recycle Bin. Undo brings them back."
		}));
	EXPECT_FALSE(dialog.Pick);

	// A document that cannot be read may use them, and the dialog says no more than it knows.
	const FString unread = "1 document cannot be read, so what it uses is not known: Chimney.frt";
	plan.Notes = { unread };
	dialog = world.Show(command, plan);
	EXPECT_EQ(dialog.Text, "Nothing that can be read uses them.");
	EXPECT_EQ(std::ranges::count(dialog.Notes, unread), 1) << "with the note that names it";
	AssetCommandPlan_D onePlan;
	onePlan.Notes = { "2 documents cannot be read, so what they use is not known: A.frt, B.frt" };
	EXPECT_EQ(world.Show(world.Make(Delete, { kTree }), onePlan).Text, "Nothing that can be read uses it.");
	plan.Notes.clear();

	plan.Uses = {
		world.MakeUse("/Project/M_Floor.frt", "BaseColor"),
		world.MakeUse("/Project/Models/Crate.gltf#material:Дерево/Темне", "Normal"),
		world.MakeUse("/Project/Data/Weapons.frt#Rifle", "Icon"),
		world.MakeUse("Source/Game.cpp", "41:7", AssetUseKind_E::Code)
	};
	dialog = world.Show(command, plan);
	ASSERT_EQ(dialog.Lists.size(), 1u);
	EXPECT_EQ(dialog.Lists[0].Text, "Used by 3 assets and 1 line of code:");
	EXPECT_EQ(
		LinesOf(dialog.Lists[0]),
		(Names_T {
			"M_Floor.frt | BaseColor", "Crate.gltf#material:Дерево/Темне | Normal", "Weapons.frt#Rifle | Icon",
			"Game.cpp:41 | FRT_ASSET"
		}));
	EXPECT_EQ(
		dialog.Notes,
		(Names_T {
			"Paths written as plain text in code are not found.",
			"3 references will be reported as REF001.", "1 use in code will be reported as REF008.",
			"The files go to the Recycle Bin. Undo brings them back."
		}));
	EXPECT_EQ(ButtonsOf(dialog), (Names_T { "Delete", "Cancel" }));
	EXPECT_TRUE(dialog.Buttons[0].bDiscards);
	const std::optional<SAssetCommand> deletion = MakeAnsweredCommand(command, dialog, 0u);
	EXPECT_EQ(deletion, command);
	EXPECT_EQ(MakeAnsweredCommand(command, dialog, 1u), std::nullopt);

	ASSERT_TRUE(dialog.Pick);
	EXPECT_EQ(dialog.Pick->Request.Target, world.GetCore().Texture) << "only an image can take the place of images";
	EXPECT_TRUE(dialog.Pick->Request.bExact);
	EXPECT_EQ(dialog.Pick->Request.Excluded, (std::vector<SAssetId> { world.IdOf(kBrick), world.IdOf(kTree) }));
	dialog.Pick->bTicked = true;
	UpdateCommandDialog(command, plan, dialog);
	EXPECT_EQ(ButtonsOf(dialog), (Names_T { "(Replace and delete)", "Cancel" })) << "nothing is picked";
	EXPECT_EQ(dialog.Notes.size(), 2u) << "no reference will be broken";
	dialog.Pick->Picked = world.IdOf(kTree);
	UpdateCommandDialog(command, plan, dialog);
	EXPECT_EQ(dialog.Buttons[0].Refusal, "It cannot take its own place");
	dialog.Pick->Picked = world.IdOf("/Project/Images/Rock2.png");
	UpdateCommandDialog(command, plan, dialog);
	EXPECT_EQ(ButtonsOf(dialog), (Names_T { "Replace and delete", "Cancel" }));
	const std::optional<SAssetCommand> replaced = MakeAnsweredCommand(command, dialog, 0u);
	ASSERT_TRUE(replaced);
	EXPECT_EQ(replaced->Kind, Consolidate);
	ASSERT_EQ(replaced->Items.size(), 2u);
	EXPECT_EQ(replaced->Items[0].Asset, command.Items[0].Asset);
	EXPECT_EQ(replaced->Items[1].With, world.IdOf("/Project/Images/Rock2.png"));
	AssetCommandPlan_D unsaved;
	unsaved.DirtyDocuments = { "/Project/Models/Old/M_Rust.frt" };
	EXPECT_EQ(world.Show(*replaced, unsaved).Title, "Replace and delete Цегла.png, Дерево.png");

	EXPECT_FALSE(world.Show(world.Make(Delete, { kBrick, "/Project/Models/Crate.gltf" }), plan).Pick)
		<< "nothing can take the place of an image and a model";
}

// A folder says how much goes with it, in the title, which is there before the plan is. (Fails when it has the name alone.)
TEST(CommandDialogsTest, TheDeletionOfAFolderSaysHowManyAssetsGo)
{
	FRT_TEST_MEMORY_POOL();
	CommandWorld_T world;
	SRegistryDelta delta;
	for (uint32 number = 0u; number < 1200u; ++number)
	{
		registry_test::AddTexture(delta, FString::Format("/Project/Плитка/{}/Tile{}.png", number % 3u, number));
	}
	registry_test::AddTexture(delta, "/Project/Одна/Rock.png");
	delta.FileUpserts.push_back(registry_test::MakeFile("/Project/Одна/Rock.png.meta"));
	delta.FileUpserts.back().Class = EFileClass::Meta;
	delta.FileUpserts.push_back(registry_test::MakeFile("/Project/Нотатки/план.txt"));
	delta.FileUpserts.back().Class = EFileClass::Unclaimed;
	world.Store.Commit(std::move(delta));
	SAssetCommand command = world.Make(Delete);
	command.Items = { { {}, "/Project/Плитка", {} } };
	EXPECT_EQ(world.Show(command, {}).Title, "Delete 1 folder: Плитка (1,200 assets)");
	command.Items.push_back({ {}, "/Project/Одна", {} });
	command.Items.push_back({ world.IdOf(kBrick), {}, {} });
	EXPECT_EQ(
		world.Show(command, {}).Title,
		"Delete 2 folders and 1 asset: Плитка (1,200 assets), Одна (1 asset), Цегла.png");
	command.Items = { { {}, "/Project/Нотатки", {} } };
	EXPECT_EQ(world.Show(command, {}).Title, "Delete 1 folder: Нотатки (no assets)");
	command.Items = {
		{ {}, "/Project/Нотатки", {} },
		{ {}, "/Project/Одна", {} },
		{ {}, "/Project/Плитка/0", {} },
		{ {}, "/Project/Плитка/1", {} },
		{ {}, "/Project/Плитка/2", {} }
	};
	EXPECT_EQ(
		world.Show(command, {}).Title,
		"Delete 5 folders: Нотатки (no assets), Одна (1 asset), 0 (400 assets) and 2 more (800 assets)");
	command.Kind = Move;
	command.Items.resize(1u);
	command.Items.front().To = "/Project/Data/Нотатки";
	EXPECT_EQ(world.Show(command, {}).Title, "Move 1 folder") << "nothing goes";
}

// A reference that finds another asset by the id ledger is not broken: the plan's note says where it leads.
TEST(CommandDialogsTest, ADeletionCountsOnlyTheReferencesThatFindNothing)
{
	FRT_TEST_MEMORY_POOL();
	CommandWorld_T world;
	const SAssetCommand command = world.Make(Delete, { kBrick });
	const FString texts = "Paths written as plain text in code are not found.";
	const FString bin = "The files go to the Recycle Bin. Undo brings them back.";
	const FString along = "'Duck0.bin' is no asset and is deleted too";
	AssetCommandPlan_D plan;
	plan.Uses = {
		world.MakeUse("/Project/M_Floor.frt", "BaseColor"),
		world.MakeUse("/Project/Data/Weapons.frt#Rifle", "Icon"),
		world.MakeUse("Source/Game.cpp", "41:7", AssetUseKind_E::Code)
	};
	const auto show = [&] (FString Lead)
	{
		plan.Notes = DescribeLedgerLeads(plan.Uses);
		EXPECT_EQ(plan.Notes, (Names_T { std::move(Lead) }));
		plan.Notes.push_back(along);
		return world.Show(command, plan);
	};
	plan.Uses[0].LeadsTo = "/Project/Images/Rock2.png";
	plan.Uses[2].LeadsTo = "/Project/Images/Rock2.png";
	const FString two =
		"2 references lead to '/Project/Images/Rock2.png' from then on: the id ledger says that it took the "
		"place of what goes";
	EXPECT_EQ(show(two).Notes, (Names_T { texts, "1 reference will be reported as REF001.", two, along, bin }));

	plan.Uses[1].LeadsTo = "/Project/Images/Rock2.png";
	const FString three =
		"3 references lead to '/Project/Images/Rock2.png' from then on: the id ledger says that it took "
		"the place of what goes";
	EditorDialog_D dialog = show(three);
	EXPECT_EQ(dialog.Notes, (Names_T { texts, three, along, bin }));
	ASSERT_TRUE(dialog.Pick);
	dialog.Pick->bTicked = true;
	UpdateCommandDialog(command, plan, dialog);
	EXPECT_EQ(dialog.Notes, (Names_T { texts, along, bin })) << "the picked one takes them all over";

	// What the code asks for has a code of its own, and is counted apart.
	const FString one =
		"1 reference leads to '/Project/Images/Rock2.png' from then on: the id ledger says that it took the "
		"place of what goes";
	plan.Uses[1].LeadsTo.Clear();
	plan.Uses[2].LeadsTo.Clear();
	plan.Uses.push_back(world.MakeUse("Source/Game.cpp", "52:7", AssetUseKind_E::Code));
	EXPECT_EQ(
		show(one).Notes,
		(Names_T {
			texts, "1 reference will be reported as REF001.", "2 uses in code will be reported as REF008.", one, along,
			bin
		}));
	plan.Uses = { world.MakeUse("Source/Game.cpp", "41:7", AssetUseKind_E::Code) };
	plan.Notes.clear();
	EXPECT_EQ(world.Show(command, plan).Notes, (Names_T { texts, "1 use in code will be reported as REF008.", bin }));
}

TEST(CommandDialogsTest, AnImportAsksWhatToDoWithEachNameThatIsTaken)
{
	FRT_TEST_MEMORY_POOL();
	CommandWorld_T world;
	SAssetCommand command = world.Make(Import);
	for (const char* const file : { "Brick.png", "Rock.png", "Tree.gltf", "Old.png" })
	{
		command.Items.push_back(
			{ {}, FString::Format("C:/Завантаження/{}", file), FString::Format("/Project/Images/{}", file) });
	}
	AssetCommandPlan_D plan;
	plan.Choices = {
		MakeChoice("C:/Завантаження/Brick.png", "/Project/Images/Brick.png"),
		MakeChoice("C:/Завантаження/Rock.png", "/Project/Images/Rock_1.png", { "/Project/Images/Rock.png" }),
		MakeChoice("C:/Завантаження/Tree.gltf", "/Project/Images/Tree.gltf"),
		MakeChoice("C:/Завантаження/Old.png", "/Project/Images/Old_1.png", { "/Project/Images/Old.png" }),
	};
	plan.Choices[2].Uses = 4u;
	ASSERT_TRUE(AsksSomething(command, plan, world.View()));
	EditorDialog_D dialog = world.Show(command, plan);
	EXPECT_EQ(dialog.Title, "Import 4 files into /Project/Images");
	ASSERT_EQ(dialog.Choices.size(), 4u);
	EXPECT_EQ(dialog.Choices[0].Label, "Brick.png") << "all come from one folder, whose path says nothing";
	EXPECT_EQ(dialog.Choices[0].Text, "new");
	EXPECT_EQ(dialog.Choices[1].Text, "already here:");
	EXPECT_EQ(dialog.Choices[1].Options, (Names_T { "Replace its contents", "Keep both, as Rock_1.png", "Skip" }));
	EXPECT_EQ(dialog.Choices[1].Chosen, 1u) << "what loses nothing";
	EXPECT_EQ(dialog.Choices[2].Text, "new, with 4 files that stand next to it");
	EXPECT_EQ(ButtonsOf(dialog), (Names_T { "Import", "Cancel" }));

	std::optional<SAssetCommand> answered = MakeAnsweredCommand(command, dialog, 0u);
	ASSERT_TRUE(answered);
	ASSERT_EQ(answered->Items.size(), 4u);
	EXPECT_EQ(answered->Items[1].OnTaken, OnTaken_E::KeepBoth);
	EXPECT_EQ(answered->Items[1].To, "/Project/Images/Rock_1.png");
	dialog.Choices[1].Chosen = 0u;
	dialog.Choices[3].Chosen = 2u;
	answered = MakeAnsweredCommand(command, dialog, 0u);
	ASSERT_TRUE(answered);
	ASSERT_EQ(answered->Items.size(), 3u) << "one is skipped";
	EXPECT_EQ(answered->Items[1].OnTaken, OnTaken_E::ReplaceContents);
	EXPECT_EQ(answered->Items[1].To, "/Project/Images/Rock.png");
	EXPECT_EQ(answered->Items[2].From, "C:/Завантаження/Tree.gltf");
	{
		// Planned as it was answered: the lines of what is left.
		AssetCommandPlan_D rest = plan;
		rest.Choices.pop_back();
		EXPECT_FALSE(AsksSomething(*answered, rest, world.View())) << "everything is decided";
		EXPECT_TRUE(AsksSomething(command, rest, world.View()));
	}

	plan.Choices[0].Refusal = "its meta is broken";
	plan.Choices[1].Refusal = "it names a file outside its folder";
	dialog = world.Show(command, plan);
	EXPECT_EQ(dialog.Choices[0].Text, "not imported");
	EXPECT_EQ(dialog.Choices[1].Text, "not imported");
	EXPECT_TRUE(dialog.Choices[1].Options.empty()) << "there is nothing to choose";
	EXPECT_EQ(MakeAnsweredCommand(command, dialog, 0u)->Items.size(), 2u);
	plan.Choices[0].Refusal = FString();

	// Nothing is taken: there is nothing to ask.
	plan.Choices.resize(1u);
	command.Items.resize(1u);
	EXPECT_FALSE(AsksSomething(command, plan, world.View()));
	// Only one, and it is skipped.
	plan.Choices[0].Candidates = { "/Project/Images/Brick.png" };
	dialog = world.Show(command, plan);
	dialog.Choices[0].Chosen = 2u;
	UpdateCommandDialog(command, plan, dialog);
	EXPECT_EQ(ButtonsOf(dialog), (Names_T { "(Import)", "Cancel" }));
}

TEST(CommandDialogsTest, AMoveAsksWhenItIsLargeOrSomethingUsesThePaths)
{
	FRT_TEST_MEMORY_POOL();
	CommandWorld_T world;
	SAssetCommand command = world.Make(Move, { kBrick });
	command.Items[0].To = "/Project/Models/Цегла.png";
	AssetCommandPlan_D plan;
	EXPECT_FALSE(AsksSomething(command, plan, world.View()));
	plan.Uses = { world.MakeUse("/Project/M_Floor.frt", "BaseColor") };
	EXPECT_FALSE(AsksSomething(command, plan, world.View())) << "a reference by its id does not notice";
	plan.Uses = {
		world.MakeUse("/Project/Models/Old/Wall.gltf", "images[0]", AssetUseKind_E::Path),
		world.MakeUse("/Project/Models/Crate.gltf", "images[1]", AssetUseKind_E::Path)
	};
	plan.LeftBehind = { "/Project/Images/Цегла.bin" };
	plan.GoAlong = { "/Project/Images/Цегла.bin", "/Project/Models/Crate.gltf", "/Project/Models/Old/Wall.gltf" };
	ASSERT_TRUE(AsksSomething(command, plan, world.View()));
	EditorDialog_D dialog = world.Show(command, plan);
	EXPECT_EQ(dialog.Title, "Move 1 asset");
	EXPECT_EQ(dialog.Text, "Move 1 asset to /Project/Models.");
	ASSERT_EQ(dialog.Lists.size(), 2u);
	EXPECT_EQ(dialog.Lists[0].Text, "2 files use what you move by its path:");
	EXPECT_EQ(dialog.Lists[0].Lines[0].Subject, "Wall.gltf");
	EXPECT_EQ(dialog.Lists[1].Text, "These files are used by it and would stay behind:");
	EXPECT_EQ(
		dialog.Notes,
		(Names_T {
			"Paths written as plain text in code are not found.", "\"Move together\" takes 3 more files along."
		}));
	EXPECT_EQ(ButtonsOf(dialog), (Names_T { "Move together", "Move anyway", "Cancel" }));
	EXPECT_TRUE(MakeAnsweredCommand(command, dialog, 0u)->Options.bMoveTogether);
	EXPECT_FALSE(MakeAnsweredCommand(command, dialog, 1u)->Options.bMoveTogether);

	// A new name in the same folder.
	command.Items[0].To = "/Project/Images/Стіна.png";
	dialog = world.Show(command, plan);
	EXPECT_EQ(dialog.Title, "Rename Цегла.png to Стіна.png");
	EXPECT_EQ(dialog.Lists[0].Text, "2 files use Цегла.png by its path:");
	EXPECT_EQ(
		dialog.Notes,
		(Names_T {
			"They keep working through the old path.", "Paths written as plain text in code are not found."
		}));
	EXPECT_EQ(ButtonsOf(dialog), (Names_T { "Rename anyway", "Cancel" }));
	// Two files of the same name: each with its folder.
	plan.Uses[1] = world.MakeUse("/Project/Models/Wall.gltf", "images[1]", AssetUseKind_E::Path);
	plan.Uses.push_back(world.MakeUse("/Project/Models/Crate.gltf", "images[0]", AssetUseKind_E::Path));
	dialog = world.Show(command, plan);
	ASSERT_EQ(dialog.Lists[0].Lines.size(), 3u);
	EXPECT_EQ(dialog.Lists[0].Lines[0].Subject, "/Project/Models/Old/Wall.gltf");
	EXPECT_EQ(dialog.Lists[0].Lines[1].Subject, "/Project/Models/Wall.gltf");
	EXPECT_EQ(dialog.Lists[0].Lines[2].Subject, "Crate.gltf");

	// Only code names it: nobody comes along, and a rename asks all the same.
	plan.Uses = { world.MakeUse("Source/Game.cpp", "12", AssetUseKind_E::Code) };
	plan.LeftBehind.clear();
	ASSERT_TRUE(AsksSomething(command, plan, world.View()));
	dialog = world.Show(command, plan);
	ASSERT_EQ(dialog.Lists.size(), 1u);
	EXPECT_EQ(LinesOf(dialog.Lists[0]), (Names_T { "Game.cpp:12 | FRT_ASSET" }));
	EXPECT_EQ(ButtonsOf(dialog), (Names_T { "Rename anyway", "Cancel" }));
	command.Items[0].To = "/Project/Models/Цегла.png";
	EXPECT_EQ(ButtonsOf(world.Show(command, plan)), (Names_T { "Move anyway", "Cancel" }));

	// Many at once, or a folder: by accident a whole project moves with one drag.
	SAssetCommand many = world.Make(Move);
	for (uint32 i = 0u; i <= kLargeEditAssets; ++i)
	{
		many.Items.push_back({ world.IdOf(kBrick), {}, FString::Format("/Project/Models/{}.png", i) });
	}
	EXPECT_TRUE(AsksSomething(many, {}, world.View()));
	many.Items.pop_back();
	EXPECT_FALSE(AsksSomething(many, {}, world.View())) << "twenty are not many";
	SAssetCommand folder = world.Make(Move);
	folder.Items.push_back({ {}, "/Project/Images", "/Project/Models/Images" });
	ASSERT_TRUE(AsksSomething(folder, {}, world.View()));
	dialog = world.Show(folder, {});
	EXPECT_EQ(dialog.Text, "Move 1 folder to /Project/Models.");
	EXPECT_EQ(ButtonsOf(dialog), (Names_T { "Move", "Cancel" }));
	folder.Items[0].To = "/Project/Pictures";
	EXPECT_FALSE(AsksSomething(folder, {}, world.View())) << "a folder gets another name as a file does";
}

TEST(CommandDialogsTest, ReferencesAreReplacedInTheTickedFiles)
{
	FRT_TEST_MEMORY_POOL();
	CommandWorld_T world;
	SAssetCommand command = world.Make(ReplaceReferences, { kBrick });
	AssetCommandPlan_D plan;
	plan.Choices = {
		MakeChoice("/Project/M_Floor.frt", {}), MakeChoice("/Project/M_Wall.frt", {}),
		MakeChoice("/Project/Data/Prices.csv:14", {}), MakeChoice("Source/Game.cpp:41", {})
	};
	plan.Choices[2].Refusal = "a CSV table is changed in a spreadsheet or a text editor";
	plan.Choices[3].Refusal = "change it in your code editor";
	EditorDialog_D dialog = world.Show(command, plan);
	ASSERT_TRUE(dialog.Pick);
	EXPECT_EQ(dialog.Pick->Before, "Replace Цегла.png with");
	EXPECT_TRUE(dialog.Pick->bAbove);
	EXPECT_EQ(dialog.Text, "in 2 files:");
	EXPECT_EQ(
		dialog.Notes,
		(Names_T {
			"Cannot be changed: Prices.csv:14. A CSV table is changed in a spreadsheet or a text editor.",
			"Cannot be changed: Game.cpp:41. Change it in your code editor."
		}));
	EXPECT_EQ(ButtonsOf(dialog), (Names_T { "(Replace the rest)", "Cancel" })) << "nothing is picked";
	dialog.Pick->Picked = world.IdOf(kTree);
	dialog.Lines[1].bSelected = false;
	UpdateCommandDialog(command, plan, dialog);
	EXPECT_EQ(ButtonsOf(dialog), (Names_T { "Replace the rest", "Cancel" }));
	const std::optional<SAssetCommand> answered = MakeAnsweredCommand(command, dialog, 0u);
	ASSERT_TRUE(answered);
	EXPECT_EQ(
		answered->Items,
		(std::vector<AssetCommandItem_D> {
			{ world.IdOf(kBrick), "/Project/M_Floor.frt", {}, world.IdOf(kTree) }
		}));
	EXPECT_TRUE(answered->Options.bSkipUnwritable);
	dialog.Lines[0].bSelected = false;
	UpdateCommandDialog(command, plan, dialog);
	EXPECT_EQ(dialog.Buttons[0].Refusal, "No file is ticked");

	plan.Choices.erase(plan.Choices.begin(), plan.Choices.begin() + 2);
	EXPECT_EQ(world.Show(command, plan).Buttons[0].Refusal, "None of them can be changed");
	plan.Choices[1] = MakeChoice("/Project/Data/Ціни.csv:3", {});
	plan.Choices[1].Refusal = plan.Choices[0].Refusal;
	EXPECT_EQ(
		world.Show(command, plan).Notes,
		(Names_T {
			"Cannot be changed: Prices.csv:14, Ціни.csv:3. A CSV table is changed in a spreadsheet or a text editor."
		}))
		<< "one reason is said once";
	EXPECT_EQ(world.Show(command, {}).Buttons[0].Refusal, "Nothing refers to it") << "whatever is picked";

	// A document that cannot be read may refer to it, and the dialog says no more than it knows.
	AssetCommandPlan_D unread;
	unread.Notes = { "1 document cannot be read, so what it uses is not known: Chimney.frt" };
	const EditorDialog_D unknown = world.Show(command, unread);
	EXPECT_EQ(unknown.Text, "Nothing that can be read uses it.");
	EXPECT_EQ(unknown.Buttons[0].Refusal, "Nothing that can be read uses it");
	EXPECT_EQ(unknown.Notes, unread.Notes);
}

TEST(CommandDialogsTest, TheDialogsOfAModelWriteTheirLinesIntoTheItems)
{
	FRT_TEST_MEMORY_POOL();
	CommandWorld_T world;
	const FStringView skin = "/Project/Models/Crate.gltf#material:Skin";
	SAssetCommand extract = world.Make(ExtractMaterials, { skin, "/Project/Models/Crate.gltf#mesh:Body/LOD0" });
	AssetCommandPlan_D plan;
	plan.Choices = {
		MakeChoice("material:Skin", "/Project/Models/M_Skin.frt"),
		MakeChoice("material:Glass", "/Project/Models/M_Glass.frt")
	};
	plan.Choices[1].Refusal = "it is a file already";
	EditorDialog_D dialog = world.Show(extract, plan);
	EXPECT_EQ(dialog.Title, "Extract materials of Crate.gltf");
	EXPECT_TRUE(dialog.Choices[1].bGrey);
	EXPECT_FALSE(dialog.Lines[1].bSelected);
	EXPECT_EQ(dialog.Notes, (Names_T { "The model looks the same until you change a file." }));
	std::optional<SAssetCommand> answered = MakeAnsweredCommand(extract, dialog, 0u);
	ASSERT_TRUE(answered);
	ASSERT_EQ(answered->Items.size(), 1u);
	EXPECT_EQ(answered->Items[0].Asset, world.IdOf(skin));
	EXPECT_EQ(answered->Items[0].To, "/Project/Models/M_Skin.frt");
	dialog.Lines[0].bSelected = false;
	UpdateCommandDialog(extract, plan, dialog);
	EXPECT_EQ(ButtonsOf(dialog), (Names_T { "(Extract)", "Cancel" }));

	const SAssetCommand confirm = world.Make(ConfirmRename, { "/Project/Models/Crate.gltf" });
	plan.Choices = {
		MakeChoice("material:Шкіра", "material:Skin", { "material:Glass", "material:Skin" }),
		MakeChoice("mesh:Old", {}, { "mesh:A", "mesh:B" })
	};
	plan.Choices[0].Uses = 4u;
	dialog = world.Show(confirm, plan);
	EXPECT_EQ(dialog.Title, "Confirm renames in Crate.gltf");
	EXPECT_EQ(dialog.Text, "These names are gone from Crate.gltf, and something uses them:");
	EXPECT_EQ(dialog.Choices[0].Text, "used by 4, is now");
	EXPECT_EQ(dialog.Choices[0].Chosen, 1u);
	EXPECT_GE(dialog.Choices[1].Chosen, dialog.Choices[1].Options.size()) << "two may be meant: the user says which";
	answered = MakeAnsweredCommand(confirm, dialog, 0u);
	ASSERT_TRUE(answered);
	EXPECT_EQ(
		answered->Items,
		(std::vector<AssetCommandItem_D> {
			{ world.IdOf("/Project/Models/Crate.gltf"), "material:Шкіра", "material:Skin" }
		}));
	dialog.Choices[0].Chosen = 2u;
	EXPECT_EQ(dialog.Choices[0].Options[2], "leave it out");
	UpdateCommandDialog(confirm, plan, dialog);
	EXPECT_EQ(dialog.Buttons[0].Refusal, "Choose a new name first");
	dialog.Choices[1].Chosen = 1u;
	UpdateCommandDialog(confirm, plan, dialog);
	EXPECT_TRUE(dialog.Buttons[0].Refusal.IsEmpty());
	answered = MakeAnsweredCommand(confirm, dialog, 0u);
	ASSERT_TRUE(answered);
	ASSERT_EQ(answered->Items.size(), 1u);
	EXPECT_EQ(answered->Items[0].To, "mesh:B");

	// One new material, and two old ones that it may be.
	plan.Choices = {
		MakeChoice("material:Шкіра", "material:Skin", { "material:Skin" }),
		MakeChoice("material:Обличчя", "material:Skin", { "material:Skin" })
	};
	dialog = world.Show(confirm, plan);
	EXPECT_EQ(ButtonsOf(dialog), (Names_T { "(Confirm)", "Cancel" })) << "it says for neither that it is meant";
	dialog.Choices[1].Chosen = 0u;
	UpdateCommandDialog(confirm, plan, dialog);
	EXPECT_EQ(ButtonsOf(dialog), (Names_T { "Confirm", "Cancel" }));
	dialog.Choices[0].Chosen = 0u;
	UpdateCommandDialog(confirm, plan, dialog);
	EXPECT_EQ(dialog.Buttons[0].Refusal, "material:Skin is chosen twice");
}

TEST(CommandDialogsTest, TheDialogsOfATablesRows)
{
	FRT_TEST_MEMORY_POOL();
	CommandWorld_T world;
	const FStringView rifle = "/Project/Data/Weapons.frt#Rifle";
	SAssetCommand rename = world.Make(RenameRow, { rifle });
	rename.Items[0].To = "Гвинтівка";
	AssetCommandPlan_D plan;
	EXPECT_FALSE(AsksSomething(rename, plan, world.View()));
	plan.Uses = { world.MakeUse("/Project/A.frt", "Weapon"), world.MakeUse("/Project/A.frt", "Spare") };
	ASSERT_TRUE(AsksSomething(rename, plan, world.View()));
	EditorDialog_D dialog = world.Show(rename, plan);
	EXPECT_EQ(dialog.Title, "Rename Rifle to Гвинтівка");
	EXPECT_EQ(dialog.Lists[0].Text, "Used by 1 asset:");
	EXPECT_EQ(ButtonsOf(dialog), (Names_T { "Rename", "Rename and update 2 references", "Cancel" }));
	EXPECT_FALSE(MakeAnsweredCommand(rename, dialog, 0u)->Options.bUpdateReferences);
	EXPECT_TRUE(MakeAnsweredCommand(rename, dialog, 1u)->Options.bUpdateReferences);

	const SAssetCommand rows = world.Make(DeleteRows, { rifle, "/Project/Data/Weapons.frt#Axe" });
	EXPECT_FALSE(AsksSomething(rows, {}, world.View()));
	dialog = world.Show(rows, plan);
	EXPECT_EQ(dialog.Title, "Delete 2 rows: Rifle, Axe");
	ASSERT_TRUE(dialog.Pick);
	EXPECT_EQ(dialog.Pick->Before, "Use this row instead:");
	EXPECT_TRUE(dialog.Pick->Request.bRow);
	dialog.Pick->bTicked = true;
	dialog.Pick->Picked = world.IdOf("/Project/Data/Weapons.frt#Rifle556");
	UpdateCommandDialog(rows, plan, dialog);
	const std::optional<SAssetCommand> answered = MakeAnsweredCommand(rows, dialog, 0u);
	ASSERT_TRUE(answered);
	EXPECT_EQ(answered->Kind, DeleteRows);
	EXPECT_EQ(answered->Items[1].With, world.IdOf("/Project/Data/Weapons.frt#Rifle556"));

	// What is not written, or too much at once.
	const AssetCommandPlan_D used = plan;
	const auto check = [&] (FStringView Button, FStringView Why)
	{
		SCOPED_TRACE(FString(Why).CStr());
		const EditorDialog_D renames = world.Show(rename, plan);
		EXPECT_EQ(ButtonsOf(renames), (Names_T { "Rename", FString(Button), "Cancel" }));
		EXPECT_EQ(renames.Buttons[1].Refusal, Why);
		const EditorDialog_D deletes = world.Show(rows, plan);
		EXPECT_EQ(deletes.Pick.has_value(), Why.IsEmpty());
		EXPECT_EQ(
			std::ranges::count(deletes.Notes, FString::Format("Another row cannot take its place: {}.", Why)),
			Why.IsEmpty() ? 0 : 1);
	};
	plan.Uses.push_back(world.MakeUse("Source/Game.cpp", "41:7", AssetUseKind_E::Code));
	check("(Rename and update 2 references)", "Game.cpp:41 names it, and code is not written");
	plan = used;
	plan.Uses.push_back(world.MakeUse("/Project/Data/Prices.CSV#Rifle", "Item", AssetUseKind_E::Row));
	check("(Rename and update 3 references)", "Prices.CSV names it, and CSV tables are not written");
	plan = used;
	plan.Uses.resize(50u, plan.Uses[0]);
	check("Rename and update 50 references", "");
	plan.Uses.resize(51u, plan.Uses[0]);
	check("(Rename and update 51 references)", "it has 51 references, and 50 are the most");
}

TEST(CommandDialogsTest, ACsvFileIsReadAsTheMenusSay)
{
	FRT_TEST_MEMORY_POOL();
	CommandWorld_T world;
	SAssetCommand command = world.Make(ImportCsv, { "/Project/Data/Weapons.frt" });
	command.Items[0].From = "C:\\Експорт\\Зброя.csv";
	command.Options.CsvDelimiter = ';';
	command.Options.CsvDecimalSign = ',';
	CsvPreview_D csv { 3u, 7u, 2u, {} };
	csv.Table.Columns = { "Damage" };
	csv.Table.Rows = { { "Rifle", DialogRowState_E::Changed, { { "30", FString("24") } } } };
	EditorDialog_D dialog = MakeCommandDialog(command, {}, world.View(), csv);
	EXPECT_EQ(dialog.Text, "Зброя.csv into Weapons.frt: 3 new, 7 changed, 2 not in the file.");
	ASSERT_EQ(dialog.Menus.size(), 2u);
	EXPECT_EQ(dialog.Menus[0].Options[dialog.Menus[0].Chosen], ";");
	EXPECT_EQ(dialog.Menus[1].Options[dialog.Menus[1].Chosen], ",");
	EXPECT_EQ(dialog.Table, csv.Table);
	EXPECT_EQ(ButtonsOf(dialog), (Names_T { "Apply", "Cancel" }));
	SAssetCommand read = command;
	EXPECT_FALSE(ReadPlannedInput(dialog, read)) << "nobody changed anything";
	dialog.Menus[0].Chosen = 2u;
	dialog.Check->bSet = true;
	EXPECT_TRUE(ReadPlannedInput(dialog, read));
	EXPECT_EQ(read.Options.CsvDelimiter, '\t');
	EXPECT_TRUE(read.Options.bDeleteMissingRows);
	EXPECT_EQ(MakeAnsweredCommand(command, dialog, 0u), read);

	AssetCommandPlan_D refused;
	refused.Refusals = { MakeRefusal("\"трохи\" is no number") };
	refused.Refusals[0].Line = 4u;
	refused.Refusals[0].Column = 9u;
	ASSERT_TRUE(AsksSomething(command, refused, world.View())) << "another delimiter may mend it";
	dialog = MakeCommandDialog(command, refused, world.View(), {});
	EXPECT_EQ(dialog.Refusals, (Names_T { "Line 4, column 9: \"трохи\" is no number" }));
	EXPECT_EQ(ButtonsOf(dialog), (Names_T { "Close" }));
	EXPECT_EQ(MakeAnsweredCommand(command, dialog, 0u), std::nullopt);
	refused.Refusals.resize(500u, refused.Refusals[0]);
	dialog = MakeCommandDialog(command, refused, world.View(), {});
	EXPECT_TRUE(dialog.Refusals.empty());
	ASSERT_EQ(dialog.Lists.size(), 1u);
	EXPECT_EQ(dialog.Lists[0].Text, "500 problems:");
	ASSERT_EQ(dialog.Lists[0].Lines.size(), 500u);
	EXPECT_EQ(LinesOf(dialog.Lists[0])[7], "\"трохи\" is no number | line 4, column 9");
}

TEST(CommandDialogsTest, APlanThatIsRefusedLeavesNoButtonButTheLast)
{
	FRT_TEST_MEMORY_POOL();
	CommandWorld_T world;
	AssetCommandPlan_D plan;
	plan.Uses = { world.MakeUse("/Project/A.gltf", "images[0]", AssetUseKind_E::Path) };
	plan.Choices = { MakeChoice("material:Шкіра", "material:Skin", { "material:Skin" }) };
	plan.Refusals = { MakeRefusal("/Engine is read-only") };
	for (const AssetCommandKind_E kind :
		{ Delete, Import, Move, ReplaceReferences, ExtractMaterials, ConfirmRename, RenameRow, DeleteRows, SetMeta })
	{
		SAssetCommand command = world.Make(kind, { kBrick });
		command.Items[0].To = "/Project/Models/Цегла.png";
		command.Items[0].With = world.IdOf(kTree);
		EditorDialog_D dialog = world.Show(command, plan);
		EXPECT_EQ(dialog.Refusals, (Names_T { "/Engine is read-only" })) << dialog.Title.CStr();
		for (size_t i = 0u; i + 1u < dialog.Buttons.size(); ++i)
		{
			EXPECT_EQ(dialog.Buttons[i].Refusal, "/Engine is read-only") << dialog.Title.CStr();
		}
		EXPECT_TRUE(dialog.Buttons.back().Refusal.IsEmpty()) << dialog.Title.CStr();
	}
}

TEST(CommandDialogsTest, WhatAsksNothingIsSubmittedAtOnce)
{
	FRT_TEST_MEMORY_POOL();
	CommandWorld_T world;
	SAssetCommand move = world.Make(Move, { kBrick });
	move.Items[0].To = "/Project/Models/Цегла.png";
	world.Dialogs.Open(move);
	world.Step();
	EXPECT_EQ(world.Submitted, (std::vector<SAssetCommand> { move }));
	EXPECT_FALSE(world.Queue.IsOpen());
	EXPECT_FALSE(world.Dialogs.IsWorking());

	// A refused one too, of a kind that asks nothing: the line about the commands shows the reason.
	world.Plan = [] (const SAssetCommand&)
	{
		AssetCommandPlan_D plan;
		plan.Refusals = { MakeRefusal("/Engine is read-only") };
		return plan;
	};
	SAssetCommand folder = world.Make(NewFolder);
	folder.Items.push_back({ {}, {}, "/Engine/Нова" });
	world.Dialogs.Open(folder);
	world.Step();
	ASSERT_EQ(world.Submitted.size(), 2u);
	EXPECT_EQ(world.Submitted.back(), folder);
	EXPECT_FALSE(world.Queue.IsOpen());
}

TEST(CommandDialogsTest, WhatHasToAskIsNotSubmittedUnaskedWhenItIsRefused)
{
	FRT_TEST_MEMORY_POOL();
	CommandWorld_T world;
	bool bRefused = true;
	world.Plan = [&] (const SAssetCommand&)
	{
		AssetCommandPlan_D plan;
		plan.Choices = { MakeChoice("material:Шкіра", "material:Skin", { "material:Skin" }) };
		if (bRefused)
		{
			plan.Refusals = { MakeRefusal("another program holds the file") };
		}
		return plan;
	};
	uint32 images = 0u;
	for (const AssetCommandKind_E kind : { Delete, ReplaceReferences, ExtractMaterials, ConfirmRename })
	{
		bRefused = true;
		SAssetCommand command = world.Make(kind, { kBrick });
		command.Items[0].With = world.IdOf(kTree);
		world.Dialogs.Open(command);
		world.Step(3u);
		EXPECT_TRUE(world.Submitted.empty()) << FString(enum_::ToString(kind)).CStr();
		const EditorDialog_D* shown = world.GetShown();
		ASSERT_NE(shown, nullptr) << FString(enum_::ToString(kind)).CStr();
		EXPECT_EQ(shown->Refusals.size(), 1u);
		EXPECT_EQ(shown->Buttons[0].Refusal, "another program holds the file");

		// It lets go of the file.
		bRefused = false;
		SRegistryDelta delta;
		registry_test::AddTexture(delta, FString::Format("/Project/Images/Новий{}.png", ++images));
		world.Store.Commit(std::move(delta));
		world.Step(3u);
		shown = world.GetShown();
		ASSERT_NE(shown, nullptr);
		EXPECT_TRUE(shown->Refusals.empty());
		EXPECT_TRUE(shown->Buttons[0].Refusal.IsEmpty()) << shown->Buttons[0].Refusal.CStr();
		world.PressKey(ImGuiKey_Escape);
		world.Step(2u);
		EXPECT_FALSE(world.Dialogs.IsWorking());
	}
	EXPECT_TRUE(world.Submitted.empty());
}

TEST(CommandDialogsTest, NothingIsSubmittedOnAPlanOfAnOlderProject)
{
	FRT_TEST_MEMORY_POOL();
	CommandWorld_T world;
	uint32 images = 0u;
	const auto commit = [&]
	{
		SRegistryDelta delta;
		registry_test::AddTexture(delta, FString::Format("/Project/Images/Новий{}.png", ++images));
		world.Store.Commit(std::move(delta));
	};
	SAssetCommand move = world.Make(Move, { kBrick });
	move.Items[0].To = "/Project/Models/Цегла.png";
	world.Plan = [&] (const SAssetCommand&)
	{
		AssetCommandPlan_D plan;
		if (world.Requested.size() > 1u)
		{
			plan.Uses = { world.MakeUse("/Project/Models/Crate.gltf", "images[1]", AssetUseKind_E::Path) };
		}
		return plan;
	};
	world.bHoldPlans = true;
	world.Dialogs.Open(move);
	world.Step();
	commit();   // a model that names the image by its path
	world.bHoldPlans = false;
	world.Step(3u);
	EXPECT_EQ(world.Requested.size(), 2u);
	EXPECT_TRUE(world.Submitted.empty());
	ASSERT_NE(world.GetShown(), nullptr);
	EXPECT_EQ(world.GetShown()->Lists.size(), 1u);
	world.PressKey(ImGuiKey_Escape);
	world.Step(2u);
	world.Requested.clear();

	// A document that changed counts as well.
	world.bHoldPlans = true;
	world.Dialogs.Open(move);
	world.Step();
	++world.DocumentStamp;
	world.bHoldPlans = false;
	world.Step(3u);
	EXPECT_EQ(world.Requested.size(), 2u);
	EXPECT_TRUE(world.Submitted.empty());
	world.PressKey(ImGuiKey_Escape);
	world.Step(2u);
	world.Requested.clear();

	// A project that never rests holds nobody up for ever.
	world.Plan = [&] (const SAssetCommand&)
	{
		commit();
		return AssetCommandPlan_D {};
	};
	world.Dialogs.Open(move);
	world.Step(8u);
	EXPECT_EQ(world.Submitted, (std::vector<SAssetCommand> { move }));
	EXPECT_EQ(world.Requested.size(), 1u + kMaxReplans);
}

TEST(CommandDialogsTest, EnterDeletesNothing)
{
	FRT_TEST_MEMORY_POOL();
	CommandWorld_T world;
	world.Dialogs.Open(world.Make(Delete, { kBrick }));
	world.Step(5u);
	ASSERT_TRUE(world.Queue.IsOpen());
	world.PressKey(ImGuiKey_Enter);
	EXPECT_FALSE(world.Queue.IsOpen());
	EXPECT_FALSE(world.Dialogs.IsWorking());
	EXPECT_TRUE(world.Submitted.empty());
	// Delete itself takes one more key.
	world.Dialogs.Open(world.Make(Delete, { kBrick }));
	world.Step(5u);
	world.PressKey(ImGuiKey_LeftArrow);
	world.PressKey(ImGuiKey_Enter);
	EXPECT_EQ(world.Submitted.size(), 1u);
}

TEST(CommandDialogsTest, TheReplacementIsPickedInAPickerOverTheDialog)
{
	FRT_TEST_MEMORY_POOL();
	CommandWorld_T world;
	world.Plan = [&] (const SAssetCommand&)
	{
		AssetCommandPlan_D plan;
		plan.Uses = { world.MakeUse("/Project/M_Floor.frt", "BaseColor") };
		return plan;
	};
	world.Dialogs.Open(world.Make(Delete, { kBrick }));
	world.Step(5u);
	ImGuiWindow* const window = ImGui::FindWindowByName("###EditorDialog");
	ASSERT_NE(window, nullptr);
	const ImGuiID tick = ImHashStr("Replace with:", 0u, window->GetID("##pick"));
	ImGui::ActivateItemByID(tick);
	world.Step(5u);
	EXPECT_EQ(ImGui::GetCurrentContext()->OpenPopupStack.Size, 2) << "the picker is open over the dialog";
	EXPECT_EQ(ButtonsOf(*world.GetShown()), (Names_T { "(Replace and delete)", "Cancel" }));
	world.PressKey(ImGuiKey_Escape);
	world.Step(2u);
	ASSERT_NE(world.GetShown(), nullptr) << "the first Esc closes the picker alone";
	EXPECT_FALSE(world.GetShown()->Pick->bTicked) << "nothing was picked";
	EXPECT_EQ(ButtonsOf(*world.GetShown()), (Names_T { "Delete", "Cancel" }));

	ImGui::ActivateItemByID(tick);
	world.Step(5u);
	ImGui::GetIO().AddInputCharactersUTF8("rock10");
	world.Step(5u);
	world.PressKey(ImGuiKey_Enter);
	world.Step(2u);
	ASSERT_NE(world.GetShown(), nullptr) << "Enter picked, and pressed no button";
	EXPECT_EQ(world.GetShown()->Pick->Picked, world.IdOf("/Project/Images/Rock10.png"));
	EXPECT_EQ(world.GetShown()->Pick->PickedText, "Rock10");
	EXPECT_EQ(ButtonsOf(*world.GetShown()), (Names_T { "Replace and delete", "Cancel" }));
}

TEST(CommandDialogsTest, ThePlanIsMadeAgainWhenTheProjectChangesAndTheChoicesStay)
{
	FRT_TEST_MEMORY_POOL();
	CommandWorld_T world;
	uint32 uses = 1u;
	world.Plan = [&] (const SAssetCommand&)
	{
		AssetCommandPlan_D plan;
		for (uint32 i = 0u; i < uses; ++i)
		{
			plan.Uses.push_back(world.MakeUse(FString::Format("/Project/{}.frt", i), "Icon"));
		}
		return plan;
	};
	world.Dialogs.Open(world.Make(Delete, { kBrick }));
	world.Step(5u);
	EXPECT_EQ(world.Requested.size(), 1u) << "nothing has changed since";
	ASSERT_NE(world.GetShown(), nullptr);
	EXPECT_EQ(world.GetShown()->Lists[0].Text, "Used by 1 asset:");

	world.PressKey(ImGuiKey_LeftArrow);   // to "Delete"
	world.bHoldPlans = true;
	uses = 2u;
	SRegistryDelta delta;
	registry_test::AddTexture(delta, "/Project/Images/Новий.png");
	world.Store.Commit(std::move(delta));
	world.Step(3u);
	EXPECT_EQ(world.Requested.size(), 2u);
	EXPECT_TRUE(world.GetShown()->bBusy) << "what it says may be wrong by now";
	world.PressKey(ImGuiKey_Enter);
	EXPECT_TRUE(world.Submitted.empty());
	ASSERT_NE(world.GetShown(), nullptr) << "the button is grey";

	// The user's own change waits for the new plan.
	DialogPick_D& pick = *world.GetShown()->Pick;
	pick.bTicked = true;
	pick.Picked = world.IdOf(kTree);
	world.bHoldPlans = false;
	world.Step(3u);
	EXPECT_FALSE(world.GetShown()->bBusy);
	EXPECT_EQ(world.GetShown()->Lists[0].Text, "Used by 2 assets:");
	EXPECT_TRUE(world.GetShown()->Pick->bTicked);
	EXPECT_EQ(world.GetShown()->Pick->Picked, world.IdOf(kTree));
	EXPECT_EQ(ButtonsOf(*world.GetShown()), (Names_T { "Replace and delete", "Cancel" }));

	world.DocumentStamp = 5u;   // somebody typed into a document that the command names
	world.Step(3u);
	EXPECT_EQ(world.Requested.size(), 3u);
}

// What the user was asked about is another file by now: the question names it, for as long as it is open. A change of anything
// else is no matter here. (Fails when the dialog that a new plan makes says nothing of why it is there.)
TEST(CommandDialogsTest, TheQuestionNamesTheFilesThatChangedSinceItWasAsked)
{
	FRT_TEST_MEMORY_POOL();
	CommandWorld_T world;
	const auto save = [&world] (FStringView Path, uint64 Size)
	{
		SRegistryDelta delta;
		registry_test::AddTexture(delta, Path);
		delta.FileUpserts.back().Size = Size;
		world.Store.Commit(std::move(delta));
		world.Step(90u);   // a plan rests a while before the next one
	};
	const auto count = [&world] (FStringView Text)
	{
		return world.GetShown() != nullptr
			? std::ranges::count(world.GetShown()->Notes, FString(Text))
			: std::ptrdiff_t { -1 };
	};
	world.Dialogs.Open(world.Make(Delete, { kBrick, kTree }));
	world.Step(5u);
	ASSERT_NE(world.GetShown(), nullptr);
	const Names_T asked = world.GetShown()->Notes;
	save("/Project/Images/Новий.png", 5u);
	EXPECT_EQ(world.Requested.size(), 2u);
	EXPECT_EQ(world.GetShown()->Notes, asked) << "another file";
	save(kBrick, 777u);
	EXPECT_EQ(world.Requested.size(), 3u);
	EXPECT_EQ(count("Changed since you asked: Цегла.png"), 1);
	EXPECT_EQ(world.GetShown()->Notes.size(), asked.size() + 1u);
	world.PressKey(ImGuiKey_LeftArrow);
	save("/Project/Images/Новий.png", 6u);
	EXPECT_EQ(count("Changed since you asked: Цегла.png"), 1)
		<< "it is still another one than the one that was asked about";
	save(kTree, 888u);
	EXPECT_EQ(count("Changed since you asked: Дерево.png, Цегла.png"), 1);
	EXPECT_EQ(world.GetShown()->Notes.size(), asked.size() + 1u);
	world.PressKey(ImGuiKey_Escape);

	// In a folder: what came, what went and what is another one.
	SAssetCommand folder = world.Make(Delete);
	folder.Items = { { {}, "/Project/Images", {} } };
	world.Dialogs.Open(folder);
	world.Step(5u);
	ASSERT_NE(world.GetShown(), nullptr);
	save("/Project/Images/А1.png", 5u);
	save("/Project/Images/А2.png", 5u);
	save(kBrick, 999u);
	save(kTree, 999u);
	EXPECT_EQ(count("Changed since you asked: А1.png, А2.png, Дерево.png and 1 more"), 1)
		<< FString::Join(world.GetShown()->Notes, " | ").CStr();
}

TEST(CommandDialogsTest, WhatWasPickedAndIsGoneTakesNoPlace)
{
	FRT_TEST_MEMORY_POOL();
	CommandWorld_T world;
	world.Plan = [&] (const SAssetCommand&)
	{
		AssetCommandPlan_D plan;
		plan.Uses = { world.MakeUse("/Project/M_Floor.frt", "BaseColor") };
		return plan;
	};
	world.Dialogs.Open(world.Make(Delete, { kBrick }));
	world.Step(3u);
	ASSERT_NE(world.GetShown(), nullptr);
	DialogPick_D& pick = *world.GetShown()->Pick;
	pick.bTicked = true;
	pick.Picked = world.IdOf("/Project/Images/Rock2.png");
	pick.PickedText = "Rock2";
	world.Rename("/Project/Images/Rock2.png", "/Project/Images/Камінь.png");
	world.Step(3u);
	EXPECT_EQ(world.GetShown()->Pick->PickedText, "Камінь");
	EXPECT_EQ(ButtonsOf(*world.GetShown()), (Names_T { "Replace and delete", "Cancel" }));

	world.Step(20u);
	SRegistryDelta delta;
	delta.FileRemoves.emplace_back("/Project/Images/Камінь.png");
	world.Store.Commit(std::move(delta));
	world.Step(3u);
	EXPECT_EQ(ButtonsOf(*world.GetShown()), (Names_T { "(Replace and delete)", "Cancel" }));
	EXPECT_EQ(world.GetShown()->Buttons[0].Refusal, "Камінь: it is not there any more");
	EXPECT_TRUE(world.GetShown()->Pick->bTicked) << "the user picks another one, or unticks it";
}

TEST(CommandDialogsTest, TheButtonsAreFreeWhileTheRegistryChangesInEveryFrame)
{
	FRT_TEST_MEMORY_POOL();
	CommandWorld_T world;
	// A plan takes a frame.
	uint64 asked = 0u;
	const auto getPlan = world.Host.GetPlan;
	world.Host.GetPlan = [&] (uint64 Ticket)
	{
		return std::exchange(asked, Ticket) == Ticket ? getPlan(Ticket) : nullptr;
	};
	world.Dialogs.Open(world.Make(Delete, { kBrick }));
	world.Step(5u);
	ASSERT_NE(world.GetShown(), nullptr);
	uint32 images = 0u;
	const auto commitAndStep = [&]
	{
		SRegistryDelta delta;
		registry_test::AddTexture(delta, FString::Format("/Project/Images/Новий{}.png", ++images));
		world.Store.Commit(std::move(delta));
		world.Step();
	};
	uint32 busy = 0u;
	for (uint32 frame = 0u; frame < 120u; ++frame)
	{
		commitAndStep();
		busy += world.GetShown()->bBusy ? 1u : 0u;
	}
	EXPECT_GE(world.Requested.size(), 7u) << "what the dialog says keeps up";
	EXPECT_LE(world.Requested.size(), 10u);
	EXPECT_LE(busy, 20u);
	// What the user changes is planned at once all the same, and no frame passes with the button free.
	world.PressKey(ImGuiKey_LeftArrow);
	const ImGuiID button = ImGui::FindWindowByName("###EditorDialog")->GetID("Delete");
	for (uint32 tries = 0u; tries < 3u && world.Submitted.empty(); ++tries)
	{
		ImGui::ActivateItemByID(button);
		commitAndStep();
		commitAndStep();
	}
	EXPECT_EQ(world.Submitted.size(), 1u);
}

TEST(CommandDialogsTest, UnsavedFilesAreAskedAboutFirstAndThenTheRest)
{
	FRT_TEST_MEMORY_POOL();
	CommandWorld_T world;
	world.bUnattended = true;
	world.Plan = [&] (const SAssetCommand& Command)
	{
		AssetCommandPlan_D plan;
		plan.DirtyDocuments = { "/Project/Models/Old/M_Rust.frt" };
		plan.Uses = { world.MakeUse("/Project/A.gltf", "images[0]", AssetUseKind_E::Path) };
		EXPECT_EQ(Command.Options.bSaveDirty, world.Requested.size() > 1u);
		return plan;
	};
	SAssetCommand move = world.Make(Move, { "/Project/Models/Old/M_Rust.frt" });
	move.Items[0].To = "/Project/Models/M_Rust.frt";
	const EditorDialog_D dialog = world.Show(move, world.Plan(move));
	EXPECT_EQ(dialog.Text, "M_Rust.frt has unsaved changes.");
	EXPECT_EQ(ButtonsOf(dialog), (Names_T { "Save and continue", "Cancel" }));
	world.Queue.Answer({ "Save and continue" });
	world.Queue.Answer({ "Move together" });
	world.Dialogs.Open(move);
	world.Step(8u);
	ASSERT_EQ(world.Submitted.size(), 1u);
	EXPECT_TRUE(world.Submitted[0].Options.bSaveDirty);
	EXPECT_TRUE(world.Submitted[0].Options.bMoveTogether);
	EXPECT_EQ(world.Requested.size(), 3u);
}

TEST(CommandDialogsTest, AnAnswerThatTakesMoreAlongIsPlannedOnceMore)
{
	FRT_TEST_MEMORY_POOL();
	CommandWorld_T world;
	world.bUnattended = true;
	const FStringView rifle = "/Project/Data/Weapons.frt#Rifle";
	world.Plan = [&] (const SAssetCommand& Command)
	{
		AssetCommandPlan_D plan;
		plan.Uses = { world.MakeUse("/Project/A.gltf", "images[0]", AssetUseKind_E::Path) };
		if (Command.Kind == Import)
		{
			plan.Uses.clear();
			plan.Choices = {
				MakeChoice("C:/Завантаження/Rock.png", "/Project/Images/Rock_1.png", { "/Project/Images/Rock.png" })
			};
		}
		if (Command.Options.bMoveTogether || Command.Options.bUpdateReferences || Command.Items[0].With.IsValid()
			|| Command.Items[0].OnTaken == OnTaken_E::ReplaceContents)
		{
			plan.DirtyDocuments = { "/Project/A.frt" };
		}
		return plan;
	};
	SAssetCommand move = world.Make(Move, { kBrick });
	move.Items[0].To = "/Project/Models/Цегла.png";
	SAssetCommand rename = world.Make(RenameRow, { rifle });
	rename.Items[0].To = "Гвинтівка";
	SAssetCommand import = world.Make(Import);
	import.Items.push_back({ {}, "C:/Завантаження/Rock.png", "/Project/Images/Rock.png" });
	const SAssetId rock = world.IdOf("/Project/Images/Rock2.png");
	const SAssetId axe = world.IdOf("/Project/Data/Weapons.frt#Axe");


	struct Case_D
	{
		SAssetCommand Command;
		DialogAnswer_D Answer;
	};


	for (const Case_D& given : {
		Case_D { move, { "Move together" } },
		Case_D { rename, { "Rename and update 1 reference" } },
		Case_D { world.Make(Delete, { kBrick }), { "Replace and delete", {}, {}, rock } },
		Case_D { world.Make(DeleteRows, { rifle }), { "Delete", {}, {}, axe } },
		Case_D { import, { "Import", { MakeChoice("C:/Завантаження/Rock.png", "Replace its contents") } } }
	})
	{
		SCOPED_TRACE(given.Answer.Button.CStr());
		world.Requested.clear();
		world.Submitted.clear();
		world.Queue.Answer(given.Answer);
		world.Queue.Answer({ "Save and continue" });
		world.Dialogs.Open(given.Command);
		world.Step(12u);
		EXPECT_EQ(world.Requested.size(), 3u) << "as it is, as it was answered, and with the files saved";
		ASSERT_EQ(world.Submitted.size(), 1u);
		EXPECT_TRUE(world.Submitted[0].Options.bSaveDirty);
		EXPECT_EQ(world.Submitted[0], world.Requested.back());
		EXPECT_FALSE(world.Queue.HasAnswer());
	}

	// What takes nothing more along is not planned again.
	world.Requested.clear();
	world.Queue.Answer({ "Move anyway" });
	world.Plan = [&] (const SAssetCommand& Command)
	{
		AssetCommandPlan_D plan;
		plan.Uses = { world.MakeUse("/Project/A.gltf", "images[0]", AssetUseKind_E::Path) };
		if (Command.Options.bMoveTogether)
		{
			plan.Refusals = { MakeRefusal("/Project/A.gltf is read-only") };
		}
		return plan;
	};
	world.Dialogs.Open(move);
	world.Step(8u);
	EXPECT_EQ(world.Requested.size(), 1u);
	EXPECT_EQ(world.Submitted.size(), 2u);

	// And one that is refused then says so where the user looks.
	world.Submitted.clear();
	world.Queue.Answer({ "Move together" });
	world.Dialogs.Open(move);
	std::optional<EditorDialog_D> refused;
	for (uint32 i = 0u; i < 10u; ++i)
	{
		world.Step();
		const EditorDialog_D* const shown = world.GetShown();
		refused = shown != nullptr && !shown->Refusals.empty() ? std::optional(*shown) : refused;
	}
	ASSERT_TRUE(refused);
	EXPECT_EQ(refused->Refusals, (Names_T { "/Project/A.gltf is read-only" }));
	EXPECT_EQ(ButtonsOf(*refused), (Names_T { "Close" }));
	EXPECT_TRUE(world.Submitted.empty());
	EXPECT_FALSE(world.Dialogs.IsWorking());
}

TEST(CommandDialogsTest, AFolderIsCopiedUnderANameThatIsFree)
{
	FRT_TEST_MEMORY_POOL();
	CommandWorld_T world;
	world.Plan = [] (const SAssetCommand& Command)
	{
		AssetCommandPlan_D plan;
		if (Command.Items[0].To == FStringView("/Project/Models"))
		{
			plan.Refusals = { MakeRefusal("/Project/Models is there already") };
		}
		plan.Choices = { MakeChoice("Rifle", "Rifle_1") };
		return plan;
	};
	SAssetCommand copy = world.Make(Duplicate);
	copy.Items.push_back({ {}, "/Project/Images", {} });
	world.Dialogs.Open(copy);
	world.Step(3u);
	const EditorDialog_D* const shown = world.GetShown();
	ASSERT_NE(shown, nullptr);
	ASSERT_TRUE(shown->Name);
	EXPECT_EQ(shown->Name->Before, "Duplicate /Project/Images as");
	EXPECT_EQ(shown->Name->Value, "Images_1");
	EXPECT_EQ(shown->Text, "4 files. References between them will point at the copies.");
	EXPECT_EQ(LinesOf(shown->Lists[0]), (Names_T { "Rifle becomes Rifle_1" }));

	world.Queue.Answer({ "Duplicate", {}, FString("Models") });
	world.bUnattended = true;
	world.Step(6u);
	EXPECT_TRUE(world.Submitted.empty()) << "the name is taken, and a button that is refused cannot be pressed";
	world.Queue.Answer({ "Duplicate", {}, FString("Картинки") });
	world.Dialogs.Open(copy);
	world.Step(6u);
	ASSERT_EQ(world.Submitted.size(), 1u);
	EXPECT_EQ(world.Submitted[0].Items[0].To, "/Project/Картинки");
	EXPECT_EQ(world.Requested.back(), world.Submitted[0]) << "it was planned under that name";
}

TEST(CommandDialogsTest, SeveralFoldersAreCopiedAfterAQuestionToo)
{
	FRT_TEST_MEMORY_POOL();
	CommandWorld_T world;
	SAssetCommand copy = world.Make(Duplicate, { kBrick });
	EXPECT_FALSE(AsksSomething(copy, {}, world.View())) << "a file is copied at once";
	copy.Items.push_back({ {}, "/Project/Images", {} });
	copy.Items.push_back({ {}, "/Project/Data", {} });
	ASSERT_TRUE(AsksSomething(copy, {}, world.View()));
	const EditorDialog_D dialog = world.Show(copy, {});
	EXPECT_EQ(dialog.Title, "Duplicate 2 folders and 1 asset");
	EXPECT_EQ(
		dialog.Text,
		"Copy Цегла.png, Images, Data, each under the next free name: 9 files. References between them will point at the "
		"copies.");
	EXPECT_FALSE(dialog.Name);
	EXPECT_EQ(ButtonsOf(dialog), (Names_T { "Duplicate", "Cancel" }));
	EXPECT_EQ(MakeAnsweredCommand(copy, dialog, 0u), copy);
}

// A copy that would not find what its model names asks what a move asks. (Fails when only the line afterwards says it.)
TEST(CommandDialogsTest, ACopyThatLeavesFilesBehindAsksAsAMoveDoes)
{
	FRT_TEST_MEMORY_POOL();
	CommandWorld_T world;
	SAssetCommand copy = world.Make(Duplicate, { "/Project/Models/Crate.gltf" });
	copy.Items[0].To = "/Project/Data/Crate.gltf";
	AssetCommandPlan_D plan;
	EXPECT_FALSE(AsksSomething(copy, plan, world.View()));
	plan.LeftBehind = { "/Project/Models/Кора.png", "/Project/Models/Лак.png" };
	plan.GoAlong = plan.LeftBehind;
	ASSERT_TRUE(AsksSomething(copy, plan, world.View()));
	EditorDialog_D dialog = world.Show(copy, plan);
	EXPECT_EQ(dialog.Title, "Duplicate Crate.gltf");
	EXPECT_EQ(dialog.Text, "Copy 1 asset to /Project/Data.");
	EXPECT_FALSE(dialog.Name) << "it goes under the first name that is free";
	ASSERT_EQ(dialog.Lists.size(), 1u);
	EXPECT_EQ(dialog.Lists[0].Text, "These files are used by it and would stay behind:");
	EXPECT_EQ(LinesOf(dialog.Lists[0]).size(), 2u);
	EXPECT_EQ(dialog.Notes, (Names_T { "\"Copy together\" takes 2 more files along." }));
	EXPECT_EQ(ButtonsOf(dialog), (Names_T { "Copy together", "Copy anyway", "Cancel" }));
	EXPECT_TRUE(MakeAnsweredCommand(copy, dialog, 0u)->Options.bMoveTogether);
	EXPECT_EQ(MakeAnsweredCommand(copy, dialog, 1u), copy);

	// Another file has the name of one of them there already.
	plan.Instead = { { "/Project/Models/Лак.png", "/Project/Data/Лак.png" } };
	const Names_T paths = {
		"/Project/Models/Кора.png", "/Project/Models/Лак.png | uses the 'Лак.png' that is there already"
	};
	EXPECT_EQ(LinesOf(world.Show(copy, plan).Lists.at(0u)), paths);
	SAssetCommand taken = world.Make(Move, { "/Project/Models/Crate.gltf" });
	taken.Items[0].To = copy.Items[0].To;
	EXPECT_EQ(LinesOf(world.Show(taken, plan).Lists.at(0u)), paths);
	plan.Instead.clear();

	// What can only be refused is not offered.
	AssetCommandPlan_D nowhere = plan;
	nowhere.WhyNotTogether = "what it uses by its path lies in '/Project/Data' already";
	const EditorDialog_D only = world.Show(copy, nowhere);
	EXPECT_EQ(
		only.Notes,
		(Names_T { "There is no \"Copy together\": what it uses by its path lies in '/Project/Data' already." }));
	EXPECT_EQ(ButtonsOf(only), (Names_T { "Copy anyway", "Cancel" }));
	EXPECT_EQ(MakeAnsweredCommand(copy, only, 0u), copy);
	SAssetCommand moved = world.Make(Move, { "/Project/Models/Crate.gltf" });
	moved.Items[0].To = copy.Items[0].To;
	EXPECT_EQ(ButtonsOf(world.Show(moved, nowhere)), (Names_T { "Move anyway", "Cancel" }));

	// One of several lies in that folder already and is copied beside itself: it has no place of its own to name.
	SAssetCommand several = world.Make(Duplicate, { kBrick, "/Project/Models/Crate.gltf" });
	several.Items[1].To = "/Project/Images/Crate.gltf";
	EXPECT_EQ(world.Show(several, plan).Text, "Copy 2 assets to /Project/Images.");

	// A folder keeps the field for its name.
	SAssetCommand folder = world.Make(Duplicate);
	folder.Items = { { {}, "/Project/Images", "/Project/Data/Images" } };
	EXPECT_EQ(ButtonsOf(world.Show(folder, {})), (Names_T { "Duplicate", "Cancel" }));
	dialog = world.Show(folder, plan);
	EXPECT_TRUE(dialog.Name);
	EXPECT_EQ(dialog.Lists.size(), 1u);
	EXPECT_EQ(ButtonsOf(dialog), (Names_T { "Copy together", "Copy anyway", "Cancel" }));

	// The answer is planned once more, and asks nothing else.
	world.Plan = [&plan] (const SAssetCommand& Command)
	{
		return Command.Options.bMoveTogether ? AssetCommandPlan_D {} : plan;
	};
	world.Dialogs.Open(copy);
	world.Step(3u);
	ASSERT_NE(world.GetShown(), nullptr);
	world.PressKey(ImGuiKey_Enter);
	world.Step(3u);
	ASSERT_EQ(world.Submitted.size(), 1u);
	EXPECT_TRUE(world.Submitted[0].Options.bMoveTogether);
	EXPECT_EQ(world.Submitted[0].Items, copy.Items);
	EXPECT_FALSE(world.Dialogs.IsWorking());
}

TEST(CommandDialogsTest, AFolderThatWasDroppedElsewhereIsCopiedThere)
{
	FRT_TEST_MEMORY_POOL();
	CommandWorld_T world;
	SAssetCommand copy = world.Make(Duplicate);
	copy.Items.push_back({ {}, "/Project/Images", "/Project/Models/Images" });
	copy.Items[0].OnTaken = assets::OnTaken_E::KeepBoth;
	world.Dialogs.Open(copy);
	world.Step(3u);
	const EditorDialog_D* const shown = world.GetShown();
	ASSERT_NE(shown, nullptr);
	ASSERT_TRUE(shown->Name);
	EXPECT_EQ(shown->Name->Before, "Duplicate /Project/Images to /Project/Models as");
	EXPECT_EQ(shown->Name->Value, "Images");
	world.bUnattended = true;
	world.Queue.Answer({ "Duplicate", {}, FString("Картинки") });
	world.Step(6u);
	ASSERT_EQ(world.Submitted.size(), 1u);
	EXPECT_EQ(world.Submitted[0].Items[0].To, "/Project/Models/Картинки");

	// Where the name is taken it is the next one, also beside the folder itself.
	world.bUnattended = false;
	copy.Items[0].To = "/Project/Images";
	world.Dialogs.Open(copy);
	world.Step(3u);
	ASSERT_NE(world.GetShown(), nullptr);
	EXPECT_EQ(world.GetShown()->Name->Value, "Images_1");
}

TEST(CommandDialogsTest, TheCopyOfAFolderStandsBesideItWhateverWasTyped)
{
	FRT_TEST_MEMORY_POOL();
	CommandWorld_T world;
	SAssetCommand copy = world.Make(Duplicate);
	copy.Items.push_back({ {}, "/Project/Images", "/Project/Images_1" });
	EditorDialog_D dialog = world.Show(copy, {});
	for (const char* const wrong : { "a/b", "a\\b", "" })
	{
		dialog.Name->Value = wrong;
		EXPECT_FALSE(ReadPlannedInput(dialog, copy)) << wrong;
		UpdateCommandDialog(copy, {}, dialog);
		EXPECT_EQ(ButtonsOf(dialog), (Names_T { "(Duplicate)", "Cancel" })) << wrong;
		EXPECT_EQ(dialog.Name->Refusal.IsEmpty(), dialog.Name->Value.IsEmpty()) << wrong;
	}
	dialog.Name->Value = "ab";
	EXPECT_TRUE(ReadPlannedInput(dialog, copy));
	EXPECT_EQ(copy.Items[0].To, "/Project/ab");
	UpdateCommandDialog(copy, {}, dialog);
	EXPECT_TRUE(dialog.Name->Refusal.IsEmpty());
	EXPECT_EQ(MakeAnsweredCommand(copy, dialog, 0u), copy) << "what was planned is submitted";
}

TEST(CommandDialogsTest, WithoutARegistryNothingWaits)
{
	FRT_TEST_MEMORY_POOL();
	CommandWorld_T world;
	world.Dialogs.Open(world.Make(Delete, { kBrick }));
	world.Dialogs.Open(world.Make(Delete, { kTree }));
	world.Step(3u);
	ASSERT_NE(world.GetShown(), nullptr);
	world.Host.View = nullptr;
	world.Step(2u);
	EXPECT_FALSE(world.Dialogs.IsWorking());
	EXPECT_FALSE(world.Queue.IsOpen()) << "nobody would hear of its answer";
	EXPECT_TRUE(world.Submitted.empty());
}

TEST(CommandDialogsTest, APlanThatTakesLongIsWaitedForAndCanBeGivenUp)
{
	FRT_TEST_MEMORY_POOL();
	CommandWorld_T world;
	world.bHoldPlans = true;
	world.Dialogs.Open(world.Make(Delete, { kBrick }));
	world.Step(5u);
	EXPECT_EQ(world.Dialogs.GetPreparing(), "") << "most plans are there by now";
	world.Step(10u);
	EXPECT_EQ(world.Dialogs.GetPreparing(), "Preparing: Delete 1 asset: Цегла.png") << "the key was heard";
	world.Step(40u);
	EXPECT_FALSE(world.Queue.IsOpen()) << "nothing flashes up for a moment";
	EXPECT_TRUE(world.Dialogs.IsWorking());
	EXPECT_EQ(world.Dialogs.GetPreparing(), "Preparing: Delete 1 asset: Цегла.png");
	world.Step(10u);
	ASSERT_NE(world.GetShown(), nullptr);
	EXPECT_EQ(world.GetShown()->Text, "Preparing: Delete 1 asset: Цегла.png");
	EXPECT_EQ(world.Dialogs.GetPreparing(), "") << "the dialog says it now";
	EXPECT_EQ(world.Dialogs.TakeCancelled(), "");
	world.PressKey(ImGuiKey_Escape);
	world.Step(2u);
	EXPECT_EQ(world.Dialogs.TakeCancelled(), "Not deleted: cancelled");
	EXPECT_EQ(world.Dialogs.TakeCancelled(), "") << "it is said once";
	EXPECT_FALSE(world.Dialogs.IsWorking());
	world.bHoldPlans = false;
	world.Step(5u);
	EXPECT_TRUE(world.Submitted.empty());
	EXPECT_FALSE(world.Queue.IsOpen());

	// And one that comes in time takes the place of the waiting dialog.
	world.bHoldPlans = true;
	world.Dialogs.Open(world.Make(Delete, { kTree }));
	world.Step(65u);
	ASSERT_NE(world.GetShown(), nullptr);
	world.bHoldPlans = false;
	world.Step(3u);
	ASSERT_NE(world.GetShown(), nullptr);
	EXPECT_EQ(world.GetShown()->Text, "Nothing uses it.");
	world.PressKey(ImGuiKey_Escape);

	// One that takes less than a second is not followed by a dialog that says so: the question comes at once.
	world.bHoldPlans = true;
	world.Dialogs.Open(world.Make(Delete, { kTree }));
	world.Step(40u);
	EXPECT_FALSE(world.Queue.IsOpen());
	world.bHoldPlans = false;
	world.Step(3u);
	ASSERT_NE(world.GetShown(), nullptr);
	EXPECT_EQ(world.GetShown()->Text, "Nothing uses it.");
	EXPECT_EQ(world.Dialogs.GetPreparing(), "");
}

// Whoever presses Enter for the question that he expects has not seen it yet: until it is there no button has the keyboard, and
// the key that he holds down is not its answer.
TEST(CommandDialogsTest, WhatIsPressedBeforeThePlanIsThereAnswersNothing)
{
	FRT_TEST_MEMORY_POOL();
	CommandWorld_T world;
	world.Plan = [&world] (const SAssetCommand&)
	{
		AssetCommandPlan_D plan;
		plan.Uses = { world.MakeUse("/Project/Models/Crate.gltf", "images[1]", AssetUseKind_E::Path) };
		return plan;
	};
	world.bHoldPlans = true;
	SAssetCommand rename = world.Make(Move, { kBrick });
	rename.Items[0].To = "/Project/Images/Стіна.png";
	world.Dialogs.Open(rename);
	world.Step(65u);
	ASSERT_NE(world.Queue.Find(1u), nullptr);
	EXPECT_EQ(world.Queue.Find(1u)->Text, "Preparing: Rename Цегла.png to Стіна.png");
	for (const ImGuiKey key : {
		ImGuiKey_Enter, ImGuiKey_KeypadEnter, ImGuiKey_Space, ImGuiKey_Tab, ImGuiKey_Enter, ImGuiKey_LeftArrow,
		ImGuiKey_Space
	})
	{
		world.PressKey(key);
		ASSERT_TRUE(world.Dialogs.IsWorking()) << ImGui::GetKeyName(key);
		ASSERT_NE(world.Queue.Find(1u), nullptr) << ImGui::GetKeyName(key);
	}

	ImGui::GetIO().AddKeyEvent(ImGuiKey_Enter, true);
	world.Step(2u);
	world.bHoldPlans = false;
	world.Step(3u);
	const EditorDialog_D* const shown = world.Queue.Find(1u);
	ASSERT_NE(shown, nullptr) << "it is the same dialog";
	EXPECT_EQ(shown->Lists.size(), 1u);
	EXPECT_EQ(ButtonsOf(*shown), (Names_T { "Rename anyway", "Cancel" }));
	EXPECT_TRUE(world.Submitted.empty());
	ImGui::GetIO().AddKeyEvent(ImGuiKey_Enter, false);
	world.Step(3u);
	EXPECT_TRUE(world.Submitted.empty()) << "it was pressed before the question was there";
	EXPECT_TRUE(world.Dialogs.IsWorking());
	world.PressKey(ImGuiKey_Enter);
	ASSERT_EQ(world.Submitted.size(), 1u);
	EXPECT_EQ(world.Submitted[0], rename);
	EXPECT_FALSE(world.Dialogs.IsWorking());

	// Of what deletes something Cancel has it, as always.
	world.bHoldPlans = true;
	world.Dialogs.Open(world.Make(Delete, { kBrick }));
	world.Step(65u);
	world.PressKey(ImGuiKey_Enter);
	ASSERT_NE(world.Queue.Find(2u), nullptr);
	world.bHoldPlans = false;
	world.Step(3u);
	ASSERT_NE(world.Queue.Find(2u), nullptr);
	EXPECT_EQ(ButtonsOf(*world.Queue.Find(2u)), (Names_T { "Delete", "Cancel" }));
	world.PressKey(ImGuiKey_Enter);
	EXPECT_EQ(world.Submitted.size(), 1u);
	EXPECT_FALSE(world.Dialogs.IsWorking());
	EXPECT_EQ(world.Dialogs.TakeCancelled(), "") << "its question said what it is about";

	// Whoever does not want to wait presses Esc, or the button with the mouse.
	world.bHoldPlans = true;
	world.Dialogs.Open(rename);
	world.Step(65u);
	world.PressKey(ImGuiKey_Escape);
	EXPECT_FALSE(world.Dialogs.IsWorking());
	EXPECT_EQ(world.Dialogs.TakeCancelled(), "Not renamed: cancelled");
	rename.Items[0].To = "/Project/Models/Цегла.png";
	world.Dialogs.Open(rename);
	world.Step(65u);
	world.PressKey(ImGuiKey_Escape);
	EXPECT_EQ(world.Dialogs.TakeCancelled(), "Not moved: cancelled");
	EXPECT_EQ(world.Submitted.size(), 1u);
}

// The registry moves on while a plan is made, most of all where one takes long: then the question is there, and is planned once
// more before anybody can answer it. The keyboard waits for that plan too, and does not go to Cancel, the one button that can be
// pressed meanwhile. (Fails when the question that comes gets the keyboard at once.)
TEST(CommandDialogsTest, AQuestionThatIsPlannedOnceMoreGetsTheKeyboardAfterThat)
{
	FRT_TEST_MEMORY_POOL();
	// Whether a dialog said before that the plan is being made.
	for (const bool bWaits : { true, false })
	{
		SCOPED_TRACE(bWaits);
		CommandWorld_T world;
		world.Plan = [&world] (const SAssetCommand&)
		{
			AssetCommandPlan_D plan;
			plan.Uses = { world.MakeUse("/Project/Models/Crate.gltf", "images[1]", AssetUseKind_E::Path) };
			return plan;
		};
		world.bHoldPlans = true;
		SAssetCommand rename = world.Make(Move, { kBrick });
		rename.Items[0].To = "/Project/Images/Стіна.png";
		world.Dialogs.Open(rename);
		world.Step(bWaits ? 65u : 5u);
		EXPECT_EQ(world.GetShown() != nullptr, bWaits);
		SRegistryDelta delta;
		registry_test::AddTexture(delta, "/Project/Images/Новий.png");
		world.Store.Commit(std::move(delta));
		world.bHoldPlans = false;
		world.Step();
		world.bHoldPlans = true;
		world.Step(3u);
		ASSERT_NE(world.GetShown(), nullptr);
		EXPECT_FALSE(world.GetShown()->bWaits);
		EXPECT_TRUE(world.GetShown()->bBusy);
		EXPECT_EQ(world.Requested.size(), 2u);
		for (const ImGuiKey key : { ImGuiKey_Enter, ImGuiKey_Space })
		{
			world.PressKey(key);
			ASSERT_TRUE(world.Dialogs.IsWorking()) << ImGui::GetKeyName(key);
		}
		world.bHoldPlans = false;
		world.Step(3u);
		ASSERT_NE(world.GetShown(), nullptr);
		EXPECT_EQ(ButtonsOf(*world.GetShown()), (Names_T { "Rename anyway", "Cancel" }));
		EXPECT_TRUE(world.Submitted.empty());
		world.PressKey(ImGuiKey_Enter);
		ASSERT_EQ(world.Submitted.size(), 1u) << "its usual button has the keyboard";
		EXPECT_EQ(world.Submitted[0], rename);
	}
}

// What the plan goes on without is not done, so nothing counts or names it: the note alone says why.
TEST(CommandDialogsTest, WhatIsLeftOutIsNotCounted)
{
	FRT_TEST_MEMORY_POOL();
	CommandWorld_T world;
	AssetCommandPlan_D plan;
	plan.LeftOut = { FString(kTree) };
	plan.Notes = { "'Дерево.png' is there already. Дерево.png is left out" };
	SAssetCommand move = world.Make(Move, { kBrick, kTree });
	for (AssetCommandItem_D& item : move.Items)
	{
		item.To = "/Project/Models/x.png";
	}
	EditorDialog_D dialog = world.Show(move, plan);
	EXPECT_EQ(dialog.Title, "Move 1 asset");
	EXPECT_EQ(dialog.Text, "Move 1 asset to /Project/Models.");
	EXPECT_EQ(dialog.Notes, plan.Notes);
	EXPECT_EQ(MakeAnsweredCommand(move, dialog, 0u)->Items.size(), 2u) << "it is planned again as it was asked for";

	SAssetCommand copy = move;
	copy.Kind = Duplicate;
	copy.Items.push_back({ {}, "/Project/Images", "/Project/Models/Images" });
	dialog = world.Show(copy, plan);
	EXPECT_EQ(dialog.Title, "Duplicate 1 folder and 1 asset");
	EXPECT_EQ(
		dialog.Text,
		"Copy Цегла.png, Images, each under the next free name: 5 files. References between them will point at the "
		"copies.");
	plan.LeftOut = { "/Project/Images" };
	EXPECT_EQ(world.Show(copy, plan).Title, "Duplicate 2 assets") << "a folder is left out by its own path";

	const SAssetCommand deletion = world.Make(Delete, { kBrick, kTree });
	plan.LeftOut = { FString(kBrick) };
	EXPECT_EQ(world.Show(deletion, plan).Title, "Delete 1 asset: Дерево.png");
	EXPECT_EQ(world.Show(deletion, {}).Title, "Delete 2 assets: Цегла.png, Дерево.png");
}
#endif
