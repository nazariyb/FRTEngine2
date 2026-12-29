// The Content Browser with everything behind it that the editor has: files on the disk, their registry with its watcher, the
// runner of the commands with its history, the dialogs, and the states of version control. Invariants:
// - what a command made is selected and what it moved stays selected, whatever its dialog changed on the way, and an undo and a
//   redo bring back what was selected;
// - a copy goes where it was dropped, under a name that is free there and in its type; what was cancelled leaves everything;
// - a folder that somebody renames or moves outside the editor is still the one that is shown, selected and named;
// - a tile has the letter of its source and its meta together, and a search for a state follows version control;
// - a command that is refused is said, and the browser goes on.
#include "UI/Assets/BrowserTestWorld.h"

#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "Assets/Meta/FileCommandsTestUtils.h"
#include "TestCommon.h"

#include "Assets/Discovery/Mounts.h"
#include "Assets/FileWatcherService.h"
#include "Assets/Meta/AssetCommandRunner.h"
#include "Assets/Meta/AssetCommands.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Vcs/VcsStatusTable.h"

#include "CommandDialogs.h"
#include "DialogQueue.h"

using namespace frt;
using namespace frt::assets;


namespace
{
using test::Names_T;
using test::files::MakeId;

constexpr const char* kProject = "/Project";
constexpr const char* kTree = "/Project/Дерево.png";
constexpr const char* kWeapons = "/Project/Зброя";
constexpr const char* kRifle = "/Project/Зброя/Rifle.frt";
constexpr const char* kBow = "/Project/Зброя/Bow.frt";
constexpr const char* kLongbow = "/Project/Зброя/Лук.frt";
constexpr const char* kModel = "/Project/Модель";
constexpr const char* kCrate = "/Project/Модель/Ящик.gltf";
constexpr const char* kTextures = "/Project/Модель/Текстури";
constexpr const char* kBark = "/Project/Модель/Текстури/Кора.png";


// What lives longer than the browser: the pool that it works on, and whoever watches the files.
struct Files_T
{
	explicit Files_T (FStringView Name)
		: Watcher(MakeSettings())
		, Files(Name)
	{}

	~Files_T () { Files.Close(); }

	[[nodiscard]] static SFileWatcherSettings MakeSettings ()
	{
		SFileWatcherSettings settings;
		settings.SettleMs = 50u;
		settings.RemoveGraceMs = 100u;
		return settings;
	}

	CFileWatcherService Watcher;
	test::files::FileWorld_T Files;
};


struct LiveWorld_T : Files_T, test::BrowserHands_A
{
	// EmptyFolder: one more that is there from the beginning, with nothing in it.
	explicit LiveWorld_T (FStringView Name, FStringView EmptyFolder = {})
		: Files_T(Name)
		, BrowserHands_A(&Files.Pool)
	{
		Files.WriteProject();
		if (!EmptyFolder.IsEmpty())
		{
			std::error_code ec;
			std::filesystem::create_directories(Files.Tree.Abs(EmptyFolder), ec);
		}
		for (const SMount& mount : Files.Tree.Mounts.GetMounts())
		{
			Watcher.AddMount(mount.ContentDir);
			Watcher.AddMount(mount.RulesFile.parent_path());
		}
		Files.Watcher = &Watcher;
		Files.Open();
		Status = std::make_unique<VcsStatusTable_T>(*Files.Registry, Files.Pool, 0u);
		AssetCommandsDesc_D desc;
		desc.Registry = Files.Registry.get();
		desc.WorkerPool = &Files.Pool;
		desc.Repairs = Files.Registry->GetRepairs();
		desc.StatusTable = Status.get();
		desc.Selection = &Selection;
		desc.OpenFile = [this] (const std::filesystem::path& File)
		{
			Edited.push_back(FString::FromPath(File.filename()));
			return true;
		};
		Files.Commands.reset();
		Files.Commands = std::make_unique<AssetCommands_T>(desc);
		State.TileSize = 6.0f;
		DrawContent = [this] { DrawEditor(true); };
		Rest();
	}

	virtual ~LiveWorld_T () override
	{
		Files.Commands.reset();
		Status->Quiesce();
		Browser.ShutDown();
		Status.reset();
	}

	[[nodiscard]] virtual const CRegistryView& View () const override { return Files.Registry->Live(); }

	virtual void WithHost (const std::function<void(const ui::AssetBrowserHost_H&)>& Use) override
	{
		const std::shared_ptr<const CRegistryView> view = Files.Registry->Acquire();
		AssetCommands_T& commands = *Files.Commands;
		BrowserFacts_H facts { *view };
		facts.FindOwnerRoot = [this] (MountId Mount) -> std::optional<uint32>
		{
			return Files.Registry->GetRepairs()->GetWriterOf(Mount) != nullptr
				? std::optional<uint32>(0u)
				: std::nullopt;
		};
		facts.IsTouched = [&commands] (const SAssetId& Asset, FStringView Path)
		{
			return commands.IsTouched(Asset, Path);
		};
		facts.IsInspectable = [] (SRecordId) { return true; };
		facts.bReferenceViewer = true;
		AssetTileSources_H sources;
		sources.VcsStatus = Status.get();
		ui::AssetBrowserHost_H host {
			.View = view,
			.Mounts = &Files.Registry->GetMounts(),
			.Selection = Selection,
			.State = State,
			.Facts = facts,
			.Sources = sources,
			.Saved = Saved,
			.VersionControl = "Recording",
		};
		host.GetCommandStatus = [&commands] { return commands.GetStatus(); };
		host.GetCommandOutcome = [&commands] (uint64 Ticket) { return commands.GetOutcome(Ticket); };
		host.Run = [this] (SAssetCommand Command) { Dialogs.Open(std::move(Command)); };
		host.Open = [this] (const SelectionEntry_D& Entry) { Opened.push_back(NameOf(Entry.Asset)); };
		host.OpenFile = [this] (FStringView MountPath) { Edited.emplace_back(MountPath); };
		Use(host);
	}

	// One frame of the editor: what changed outside, the commands, the dialogs, and the browser if it is to be seen.
	void DrawEditor (bool bBrowser)
	{
		Watcher.Pump();
		(void)Files.Pool.PumpCompletions();
		Files.Registry->Pump();
		Status->Pump(GetLifecycleNowMs());
		AssetCommands_T& commands = *Files.Commands;
		commands.Pump();
		const std::shared_ptr<const CRegistryView> view = Files.Registry->Acquire();
		editor::CommandDialogsHost_H host;
		host.RequestPlan = [&] (SAssetCommand Command) { return commands.RequestPlan(std::move(Command)); };
		host.GetPlan = [&] (uint64 Ticket) { return commands.GetPlan(Ticket); };
		host.GetState = [&] (uint64 Ticket) { return commands.GetOutcome(Ticket).State; };
		host.Submit = [&] (SAssetCommand Command) { LastTicket = commands.Submit(std::move(Command)); };
		host.View = view.get();
		host.Seconds = ImGui::GetTime();
		Dialogs.Update(host, Questions);
		if (bBrowser)
		{
			WithHost([this] (const ui::AssetBrowserHost_H& Host) { Browser.Draw(Host); });
		}
		// Nobody answers a dialog but the test; its changes are planned first, so that takes more than a frame.
		bAnswering = Questions.HasAnswer() || (bAnswering && Questions.IsOpen());
		ui::AssetPickerHost_H picker { view.get(), &State, {} };
		picker.VcsStatus = Status.get();
		Questions.Draw(bAnswering, picker);
	}

	// Frames until Condition holds. The workers have the time that a person has: what the browser waits for is no longer over
	// before the disk was read.
	bool Until (const std::function<bool()>& Condition)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		ImGuiIO& io = ImGui::GetIO();
		const float step = std::exchange(io.DeltaTime, 0.001f);
		bool bHolds = Condition();
		while (!bHolds && std::chrono::steady_clock::now() < deadline)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
			Run();
			bHolds = Condition();
		}
		io.DeltaTime = step;
		EXPECT_TRUE(bHolds) << "not within 10 seconds";
		return bHolds;
	}

	// Until every command that was given has ended, and the browser shows what is on the disk. A dialog stays open.
	void Rest ()
	{
		(void)Until([this]
		{
			return (!Dialogs.IsWorking() || Questions.IsOpen()) && Files.Commands->CountCommands() == 0u
				&& Watcher.IsIdle() && Files.Registry->IsIdle();
		});
		Run(8u);
		(void)Until([this]
		{
			// Under a name that is typed there nothing moves.
			const ui::NameEdit_D* const edit = Browser.GetNameField().GetEdit();
			return Files.Registry->IsIdle()
				&& ((edit != nullptr && edit->IsInList())
					|| Browser.GetPane().GetData().GetShownRevision() >= View().GetRevision());
		});
		Run(4u);
	}

	// The dialog that is open, or comes next, with this button.
	void Answer (editor::DialogAnswer_D NextAnswer)
	{
		WaitForDialog();
		ASSERT_TRUE(Questions.IsOpen());
		Questions.Answer(std::move(NextAnswer));
		(void)Until([this] { return !Questions.HasAnswer() && !Questions.IsOpen(); });
		Rest();
	}

	void WaitForDialog ()
	{
		(void)Until([this] { return Questions.IsOpen(); });
		Run(3u);
	}

	void Undo ()
	{
		EXPECT_NE(Files.Commands->Undo(), 0u);
		Rest();
	}

	void Redo ()
	{
		EXPECT_NE(Files.Commands->Redo(), 0u);
		Rest();
	}

	// Of the last command that was submitted.
	[[nodiscard]] AssetCommandOutcome_D GetOutcome () const { return Files.Commands->GetOutcome(LastTicket); }

	// Somebody's Explorer, not the editor.
	void RenameOutside (FStringView From, FStringView To)
	{
		// The watcher may have a handle in it for a moment.
		std::error_code ec;
		(void)Until([&]
		{
			std::filesystem::rename(Files.Tree.Abs(From), Files.Tree.Abs(To), ec);
			return !ec;
		});
		ASSERT_FALSE(ec) << ec.message();
		(void)Until([&] { return View().FindFile(To).has_value() || View().FindFolder(To).has_value(); });
		(void)Until([&] { return !View().FindFile(From) && !View().FindFolder(From); });
		Rest();
	}

	void Select (std::vector<const char*> Paths)
	{
		std::vector<SelectionEntry_D> entries;
		for (const char* const path : Paths)
		{
			entries.push_back(At(path));
		}
		Selection.Select(std::move(entries));
		Run(3u);
	}

	void Name (const char* Text)
	{
		ASSERT_TRUE(Browser.GetNameField().IsOpen());
		Press(ImGuiKey_A, ImGuiMod_Ctrl);
		Type(Text);
		Press(ImGuiKey_Enter);
		Rest();
	}

	// The mount paths of what is selected, sorted.
	[[nodiscard]] Names_T SelectedPaths () const
	{
		Names_T paths;
		for (const SelectionEntry_D& entry : Selection.GetEntries())
		{
			SAssetData data;
			const std::optional<SRecordId> record = View().Find(entry.Asset);
			paths.push_back(record && View().GetRecord(*record, data) ? data.MountPath : entry.Path);
		}
		std::ranges::sort(paths);
		return paths;
	}

	std::unique_ptr<VcsStatusTable_T> Status;
	editor::CommandDialogs_T Dialogs;
	editor::DialogQueue_T Questions;
	std::vector<SDataViewSettings> Saved;
	Names_T Opened;
	Names_T Edited;   // with another program
	uint64 LastTicket = 0u;
	bool bAnswering = false;
};
}


TEST(BrowserCommandsTest, ARenamedAssetStaysSelectedAndSoItIsUndone)
{
	FRT_TEST_MEMORY_POOL();
	LiveWorld_T world("Перейменування");
	world.GoTo(kWeapons);
	EXPECT_EQ(world.Listed(), (Names_T { "Bow", "Rifle", "Лук" }));
	world.ClickOn(world.TileAt(kRifle));
	world.Do(BrowserAction_E::Rename);
	world.Name("Musket");
	EXPECT_EQ(world.GetOutcome().State, AssetCommandState_E::Applied) << world.GetOutcome().Text.CStr();
	EXPECT_EQ(world.Listed(), (Names_T { "Bow", "Musket", "Лук" }));
	EXPECT_EQ(world.SelectedPaths(), (Names_T { "/Project/Зброя/Musket.frt" }));
	EXPECT_FALSE(world.Browser.GetNameField().IsOpen());
	world.Undo();
	EXPECT_EQ(world.SelectedPaths(), (Names_T { kRifle }));
	world.Redo();
	EXPECT_EQ(world.SelectedPaths(), (Names_T { "/Project/Зброя/Musket.frt" }));
}

TEST(BrowserCommandsTest, ACopyIsSelectedWhateverItIsCalled)
{
	FRT_TEST_MEMORY_POOL();
	LiveWorld_T world("Копії", "/Project/Порожня");
	world.GoTo(kWeapons);
	world.ClickOn(world.TileAt(kRifle));
	world.Do(BrowserAction_E::Duplicate);
	world.Rest();
	EXPECT_EQ(world.SelectedPaths(), (Names_T { "/Project/Зброя/Rifle_1.frt" }));
	world.Do(BrowserAction_E::Duplicate);
	world.Rest();
	EXPECT_EQ(world.SelectedPaths(), (Names_T { "/Project/Зброя/Rifle_2.frt" })) << "one more of the same row";
	world.Undo();
	EXPECT_EQ(world.SelectedPaths(), (Names_T { "/Project/Зброя/Rifle_1.frt" }));

	// A folder's dialog has a name that can be changed.
	world.GoTo(kProject);
	world.ClickOn(world.TileAt(kModel));
	world.Do(BrowserAction_E::Duplicate);
	world.Answer({ .Button = "Duplicate" });
	EXPECT_EQ(world.SelectedPaths(), (Names_T { "/Project/Модель_1" }));
	world.ClickOn(world.TileAt(kModel));
	world.Do(BrowserAction_E::Duplicate);
	world.Answer({ .Button = "Duplicate", .Name = FString("Скрині") });
	EXPECT_EQ(world.SelectedPaths(), (Names_T { "/Project/Скрині" }));
	// One without an asset.
	world.ClickOn(world.TileAt("/Project/Порожня"));
	world.Do(BrowserAction_E::Duplicate);
	world.Answer({ .Button = "Duplicate", .Name = FString("Запас") });
	EXPECT_EQ(world.SelectedPaths(), (Names_T { "/Project/Запас" }));
	world.Do(BrowserAction_E::Duplicate);
	world.Answer({ .Button = "Duplicate" });
	EXPECT_EQ(world.SelectedPaths(), (Names_T { "/Project/Запас_1" }));
	world.Do(BrowserAction_E::Duplicate);
	world.Answer({ .Button = "Cancel" });
	EXPECT_EQ(world.SelectedPaths(), (Names_T { "/Project/Запас_1" }));

	// The next key right after it is for the copy.
	world.GoTo(kProject);
	world.ClickOn(world.TileAt(kTree));
	world.Do(BrowserAction_E::Duplicate);
	(void)world.Until([&] { return world.SelectedPaths() == Names_T { "/Project/Дерево_1.png" }; });
	world.Run(2u);
	world.Do(BrowserAction_E::Delete);
	EXPECT_EQ(world.Browser.GetNotice(), "");
	world.Answer({ .Button = "Delete" });
	EXPECT_FALSE(world.View().FindFile("/Project/Дерево_1.png"));

	// Several things at once, and the copy that comes back: a folder is one thing, whatever is in it.
	world.Select({ kModel, "/Project/Порожня", kTree });
	world.Do(BrowserAction_E::Duplicate);
	world.Answer({ .Button = "Duplicate" });
	const Names_T copies = { "/Project/Дерево_1.png", "/Project/Модель_2", "/Project/Порожня_1" };
	EXPECT_EQ(world.SelectedPaths(), copies);
	world.Undo();
	EXPECT_EQ(world.SelectedPaths(), (Names_T { kTree, kModel, "/Project/Порожня" }));
	world.Redo();
	EXPECT_EQ(world.SelectedPaths(), copies);
}

TEST(BrowserCommandsTest, WhatIsDroppedWithCtrlIsCopiedToWhereItWasDropped)
{
	FRT_TEST_MEMORY_POOL();
	LiveWorld_T world("Копія деінде", "/Project/Запас");
	world.GoTo(kProject);
	ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, true);
	world.DragTo(world.TileAt(kModel), world.RowAt(kWeapons));
	ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, false);
	world.Answer({ .Button = "Duplicate" });
	EXPECT_EQ(world.GetOutcome().State, AssetCommandState_E::Applied) << world.GetOutcome().Text.CStr();
	EXPECT_TRUE(world.View().FindFile("/Project/Зброя/Модель/Ящик.gltf"));
	EXPECT_TRUE(world.View().FindFile(kCrate)) << "the original stays";
	EXPECT_EQ(world.SelectedPaths(), (Names_T { "/Project/Зброя/Модель" }));

	// Data that is found by its name: the copy gets the next one of its type.
	world.GoTo(kWeapons);
	ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, true);
	world.DragTo(world.TileAt(kRifle), world.RowAt("/Project/Запас"));
	ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, false);
	world.Rest();
	EXPECT_EQ(world.GetOutcome().State, AssetCommandState_E::Applied) << world.GetOutcome().Text.CStr();
	EXPECT_EQ(world.SelectedPaths(), (Names_T { "/Project/Запас/Rifle_1.frt" }));
	EXPECT_TRUE(world.Says("It is in /Project/Запас."));
	// Another folder of the same name is there already.
	world.GoTo(kProject);
	ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, true);
	world.DragTo(world.TileAt(kModel), world.RowAt(kWeapons));
	ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, false);
	world.Answer({ .Button = "Duplicate" });
	EXPECT_EQ(world.SelectedPaths(), (Names_T { "/Project/Зброя/Модель_1" }));
}

TEST(BrowserCommandsTest, AfterADeletionTheNextIsSelectedAndACancelledOneLeavesAll)
{
	FRT_TEST_MEMORY_POOL();
	LiveWorld_T world("Вилучення");
	world.GoTo(kWeapons);
	world.ClickOn(world.TileAt(kBow));
	world.Do(BrowserAction_E::Delete);
	world.Answer({ .Button = "Cancel" });
	EXPECT_EQ(world.SelectedPaths(), (Names_T { kBow }));
	EXPECT_EQ(world.Listed().size(), 3u);
	world.Do(BrowserAction_E::Delete);
	world.Answer({ .Button = "Delete" });
	EXPECT_EQ(world.Listed(), (Names_T { "Rifle", "Лук" }));
	EXPECT_EQ(world.SelectedPaths(), (Names_T { kRifle }));
	world.Undo();
	EXPECT_EQ(world.SelectedPaths(), (Names_T { kBow }));
	world.Redo();
	EXPECT_EQ(world.Listed(), (Names_T { "Rifle", "Лук" }));

	// The folder that is shown, from the tree.
	world.GoTo(kTextures);
	world.ClickOn(world.RowAt(kTextures));
	world.Do(BrowserAction_E::Delete);
	world.Answer({ .Button = "Delete" });
	EXPECT_EQ(world.Browser.GetSearch().Folder, kModel);
	world.Undo();
	EXPECT_TRUE(world.View().FindFile(kBark));
	EXPECT_EQ(world.Browser.GetSearch().Folder, kModel);
}

TEST(BrowserCommandsTest, SeveralFoldersAreMovedAndComeBack)
{
	FRT_TEST_MEMORY_POOL();
	LiveWorld_T world("Кілька тек", "/Project/Порожня");
	world.GoTo(kProject);
	world.Do(BrowserAction_E::NewFolder);
	world.Name("Речі");
	EXPECT_EQ(world.SelectedPaths(), (Names_T { "/Project/Речі" }));
	world.Select({ kWeapons, "/Project/Порожня" });
	world.DragTo(world.TileAt(kWeapons), world.TileAt("/Project/Речі"));
	world.Answer({ .Button = "Move" });
	EXPECT_EQ(world.GetOutcome().State, AssetCommandState_E::Applied) << world.GetOutcome().Text.CStr();
	EXPECT_EQ(world.SelectedPaths(), (Names_T { "/Project/Речі/Зброя", "/Project/Речі/Порожня" }));
	EXPECT_EQ(world.Listed(), (Names_T { kModel, "/Project/Речі", "Дерево" }));
	world.Undo();
	EXPECT_EQ(world.SelectedPaths(), (Names_T { kWeapons, "/Project/Порожня" }));
	EXPECT_TRUE(world.View().FindFolder("/Project/Порожня"));
	world.Redo();
	EXPECT_EQ(world.SelectedPaths(), (Names_T { "/Project/Речі/Зброя", "/Project/Речі/Порожня" }));
}

TEST(BrowserCommandsTest, WhatIsMadeAndWhatIsImportedIsSelected)
{
	FRT_TEST_MEMORY_POOL();
	LiveWorld_T world("Нове");
	const std::vector<std::filesystem::path> files = {
		world.Files.WriteOutside("Мох.png", test::files::MakePngText(61u)).ToPath(),
		world.Files.WriteOutside("Папороть.png", test::files::MakePngText(62u)).ToPath()
	};
	world.GoTo(kTextures);
	world.WithHost([&] (const ui::AssetBrowserHost_H& Host) { world.Browser.TakeFiles(files, kTextures, Host); });
	world.Rest();
	EXPECT_EQ(
		world.SelectedPaths(),
		(Names_T { "/Project/Модель/Текстури/Мох.png", "/Project/Модель/Текстури/Папороть.png" }));

	// The same names again: which stays is asked.
	world.WithHost([&] (const ui::AssetBrowserHost_H& Host) { world.Browser.TakeFiles(files, kTextures, Host); });
	world.WaitForDialog();
	EXPECT_TRUE(world.Says("already here:"));
	world.Answer({ .Button = "Import" });
	EXPECT_EQ(
		world.SelectedPaths(),
		(Names_T { "/Project/Модель/Текстури/Мох_1.png", "/Project/Модель/Текстури/Папороть_1.png" }));
	// Of the project itself: moved. A menu that is open stays.
	const std::vector<std::filesystem::path> inside = { world.Files.Tree.Abs(kTree) };
	world.ClickRightOn(world.TileAt(kBark));
	EXPECT_TRUE(ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup));
	world.WithHost([&] (const ui::AssetBrowserHost_H& Host) { world.Browser.TakeFiles(inside, kTextures, Host); });
	world.Rest();
	EXPECT_TRUE(ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup));
	world.Press(ImGuiKey_Escape);
	EXPECT_TRUE(world.View().FindFile("/Project/Модель/Текстури/Дерево.png"));

	// The rules of a folder that has none: they are made, and opened.
	world.GoTo(kWeapons);
	world.ClickOn(world.RowAt(kWeapons));
	world.Do(BrowserAction_E::OpenFolderRules);
	world.Rest();
	EXPECT_TRUE(world.Files.Tree.Exists("/Project/Зброя/Assets.yml"));
	EXPECT_EQ(world.Edited, (Names_T { "/Project/Зброя/Assets.yml" }));
	world.ClickOn(world.TileAt(kRifle));
	world.Do(BrowserAction_E::EditSource);
	world.Rest();
	EXPECT_EQ(world.Edited.back(), "Rifle.frt");
}

TEST(BrowserCommandsTest, AFolderThatIsRenamedInExplorerIsFollowed)
{
	FRT_TEST_MEMORY_POOL();
	LiveWorld_T world("Провідник");
	// It is shown, and an asset in it is selected.
	world.GoTo(kWeapons);
	world.ClickOn(world.TileAt(kRifle));
	world.RenameOutside(kWeapons, "/Project/Арсенал");
	EXPECT_EQ(world.Browser.GetSearch().Folder, "/Project/Арсенал");
	EXPECT_EQ(world.Listed(), (Names_T { "Bow", "Rifle", "Лук" }));
	EXPECT_EQ(world.SelectedPaths(), (Names_T { "/Project/Арсенал/Rifle.frt" }));

	// It is selected, and open in the tree.
	world.GoTo(kTextures);
	EXPECT_TRUE(world.Browser.GetTree().FindRow(kTextures));
	world.GoTo(kProject);
	world.ClickOn(world.TileAt(kModel));
	world.RenameOutside(kModel, "/Project/Моделі");
	EXPECT_EQ(world.SelectedPaths(), (Names_T { "/Project/Моделі" }));
	EXPECT_TRUE(world.Browser.GetTree().FindRow("/Project/Моделі/Текстури"));
	// The folder above the one that is shown, and into another one.
	world.GoTo("/Project/Моделі/Текстури");
	world.RenameOutside("/Project/Моделі", "/Project/Арсенал/Моделі");
	EXPECT_EQ(world.Browser.GetSearch().Folder, "/Project/Арсенал/Моделі/Текстури");
	EXPECT_EQ(world.Listed(), (Names_T { "Кора" }));

	// While the browser is not to be seen.
	world.DrawContent = [&] { world.DrawEditor(false); };
	std::error_code ec;
	std::filesystem::rename(world.Files.Tree.Abs("/Project/Арсенал"), world.Files.Tree.Abs("/Project/Склад"), ec);
	ASSERT_FALSE(ec) << ec.message();
	(void)world.Until([&] { return !world.View().FindFolder("/Project/Арсенал") && world.Files.Registry->IsIdle(); });
	world.DrawContent = [&] { world.DrawEditor(true); };
	world.Rest();
	EXPECT_EQ(world.Browser.GetSearch().Folder, "/Project/Склад/Моделі/Текстури");
}

TEST(BrowserCommandsTest, ANameThatIsTypedStaysWhileItsFileIsMoved)
{
	FRT_TEST_MEMORY_POOL();
	LiveWorld_T world("Поле");
	// Its folder gets another name in Explorer.
	world.GoTo(kWeapons);
	world.ClickOn(world.TileAt(kLongbow));
	world.Do(BrowserAction_E::Rename);
	world.Press(ImGuiKey_A, ImGuiMod_Ctrl);
	world.Type("Арбалет");
	world.RenameOutside(kWeapons, "/Project/Арсенал");
	ASSERT_TRUE(world.Browser.GetNameField().IsOpen());
	EXPECT_EQ(world.Browser.GetNameField().GetEdit()->Stem, "Арбалет");
	world.Press(ImGuiKey_Enter);
	world.Rest();
	EXPECT_EQ(world.SelectedPaths(), (Names_T { "/Project/Арсенал/Арбалет.frt" }));

	// The folder that is named itself.
	world.GoTo(kProject);
	world.ClickOn(world.TileAt(kModel));
	world.Do(BrowserAction_E::Rename);
	world.Press(ImGuiKey_A, ImGuiMod_Ctrl);
	world.Type("Скрині");
	world.RenameOutside(kModel, "/Project/Моделі");
	ASSERT_TRUE(world.Browser.GetNameField().IsOpen()) << world.Browser.GetNotice().CStr();
	EXPECT_EQ(world.Browser.GetNameField().GetEdit()->Path, "/Project/Моделі");
	world.Press(ImGuiKey_Enter);
	world.Rest();
	EXPECT_EQ(world.SelectedPaths(), (Names_T { "/Project/Скрині" }));

	// An undo moves it back.
	world.ClickOn(world.TileAt("/Project/Скрині"));
	world.Do(BrowserAction_E::Rename);
	world.Undo();
	ASSERT_TRUE(world.Browser.GetNameField().IsOpen());
	EXPECT_EQ(world.Browser.GetNameField().GetEdit()->Path, "/Project/Моделі");
	world.Press(ImGuiKey_Escape);
	// The same in the tree, where the typing goes on.
	world.ClickOn(world.RowAt("/Project/Моделі"));
	world.Do(BrowserAction_E::Rename);
	world.Press(ImGuiKey_A, ImGuiMod_Ctrl);
	world.Type("Ящ");
	world.RenameOutside("/Project/Моделі", "/Project/Шухляди");
	ASSERT_TRUE(world.Browser.GetNameField().IsOpen());
	EXPECT_TRUE(world.Browser.GetNameField().GetEdit()->bInTree);
	world.Type("ики");
	EXPECT_EQ(world.Browser.GetNameField().GetEdit()->Stem, "Ящики");
	world.Press(ImGuiKey_Enter);
	world.Rest();
	EXPECT_EQ(world.Browser.GetSearch().Folder, "/Project/Ящики");
	world.GoTo(kProject);
	// Another program deletes it.
	world.ClickOn(world.TileAt(kTree));
	world.Do(BrowserAction_E::Rename);
	std::error_code ec;
	std::filesystem::remove(world.Files.Tree.Abs(kTree), ec);
	(void)world.Until([&] { return !world.View().FindFile(kTree); });
	world.Rest();
	EXPECT_FALSE(world.Browser.GetNameField().IsOpen());
	EXPECT_EQ(world.Browser.GetNotice(), "Not renamed: Дерево.png is gone");
}

TEST(BrowserCommandsTest, SeveralCommandsInARowAndOneThatNobodySees)
{
	FRT_TEST_MEMORY_POOL();
	LiveWorld_T world("Поспіль");
	world.GoTo(kProject);
	for (const char* const folder : { "/Project/А", "/Project/Б", "/Project/В" })
	{
		SAssetCommand command;
		command.Kind = AssetCommandKind_E::NewFolder;
		command.Items.emplace_back().To = FString(folder);
		world.Dialogs.Open(std::move(command));
	}
	world.Select({ kTree });
	world.Do(BrowserAction_E::Duplicate);
	world.Rest();
	EXPECT_EQ(world.SelectedPaths(), (Names_T { "/Project/Дерево_1.png" }));
	EXPECT_TRUE(world.View().FindFolder("/Project/В"));

	// Another panel has the place of the browser until the command has ended: what is selected there stays.
	world.Do(BrowserAction_E::Duplicate);
	world.DrawContent = [&] { world.DrawEditor(false); };
	world.Run(1u);
	(void)world.Until([&] { return world.View().FindFile("/Project/Дерево_2.png").has_value(); });
	(void)world.Until([&] { return world.Files.Commands->CountCommands() == 0u && world.Files.Registry->IsIdle(); });
	world.Run(3u);
	world.Select({ kTree });
	world.DrawContent = [&] { world.DrawEditor(true); };
	world.Rest();
	EXPECT_EQ(world.SelectedPaths(), (Names_T { kTree }));
}

TEST(BrowserCommandsTest, WhatIsRefusedIsSaidAndTheBrowserGoesOn)
{
	FRT_TEST_MEMORY_POOL();
	LiveWorld_T world("Відмова");
	world.GoTo(kWeapons);
	world.ClickOn(world.TileAt(kRifle));
	for (const BrowserAction_E action : { BrowserAction_E::ReplaceReferences, BrowserAction_E::RefreshReferences })
	{
		world.Do(action);
		world.Rest();
		if (world.Questions.IsOpen())
		{
			world.Answer({ .Button = "Cancel" });
		}
		EXPECT_EQ(world.SelectedPaths(), (Names_T { kRifle }));
	}
	// Version control says no.
	world.Files.Tree.Vcs.Refuse("Move", EVcsError::Failed, "the depot is locked");
	world.Do(BrowserAction_E::Rename);
	world.Name("Musket");
	EXPECT_NE(world.GetOutcome().State, AssetCommandState_E::Applied);
	EXPECT_EQ(world.SelectedPaths(), (Names_T { kRifle }));
	EXPECT_EQ(world.Listed(), (Names_T { "Bow", "Rifle", "Лук" }));
	world.Files.Tree.Vcs.Refuse("Move", EVcsError::None);
	world.Do(BrowserAction_E::Rename);
	world.Name("Musket");
	EXPECT_EQ(world.SelectedPaths(), (Names_T { "/Project/Зброя/Musket.frt" }));
}

TEST(BrowserCommandsTest, ANameThatItsTypeHasElsewhereIsRefusedWhileItIsTyped)
{
	FRT_TEST_MEMORY_POOL();
	LiveWorld_T world("Імена типу", "/Project/Запас");
	SAssetCommand command = MakeCreateCommand("/Project/Запас/Спис.frt", "FilesTest.Weapon");
	world.Dialogs.Open(std::move(command));
	world.Rest();
	world.GoTo("/Project/Запас");
	world.ClickOn(world.TileAt("/Project/Запас/Спис.frt"));
	world.Do(BrowserAction_E::Rename);
	world.Press(ImGuiKey_A, ImGuiMod_Ctrl);
	world.Type("rifle");
	EXPECT_FALSE(world.Browser.GetNameField().GetRefusal().IsEmpty()) << "/Project/Зброя has it";
	world.Press(ImGuiKey_Enter);
	EXPECT_TRUE(world.Browser.GetNameField().IsOpen());
	world.Type("1");
	EXPECT_EQ(world.Browser.GetNameField().GetRefusal(), "");
	world.Press(ImGuiKey_Enter);
	world.Rest();
	EXPECT_EQ(world.SelectedPaths(), (Names_T { "/Project/Запас/rifle1.frt" }));
}

TEST(BrowserCommandsTest, TheLettersAndASearchFollowVersionControl)
{
	FRT_TEST_MEMORY_POOL();
	LiveWorld_T world("Стани");
	const auto set = [&] (FStringView Path, EVcsState State)
	{
		world.Files.Tree.Vcs.SetStatus(world.Files.Tree.VcsPath(Path), SVcsStatus { State, {} });
	};
	const auto ask = [&]
	{
		const uint64 before = world.Status->GetRevision();
		world.Status->Request();
		(void)world.Until([&] { return world.Status->GetRevision() != before; });
		world.Run(4u);
	};
	for (const char* const path : { kRifle, kBow, kLongbow })
	{
		set(path, EVcsState::Clean);
		set(FString(path) + ".meta", EVcsState::Clean);
	}
	set(FString(kBow) + ".meta", EVcsState::Modified);   // a label, and nothing in the file itself
	ask();
	world.GoTo(kWeapons, "vcs:modified");
	world.Rest();
	EXPECT_EQ(world.Listed(), (Names_T { "Bow" }));
	set(kRifle, EVcsState::Modified);
	set(FString(kBow) + ".meta", EVcsState::Clean);
	ask();
	world.Rest();
	EXPECT_EQ(world.Listed(), (Names_T { "Rifle" })) << "nothing else changed";
	// The line below says it of what has the focus.
	world.Select({ kRifle });
	EXPECT_TRUE(world.Says("Rifle.frt   Recording: modified"));
	world.Select({ kBow });
	EXPECT_TRUE(world.Says("Bow.frt"));
	EXPECT_FALSE(world.Says("Recording:"));
}
#endif
