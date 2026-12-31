// The Content Browser (UI/Assets/AssetBrowser.h) with a person's mouse and keyboard, without a device. Invariants:
// - a folder is shown with its folders first, and a search with what matches in it and below;
// - back and forward go through the folders and searches, never to a folder that is gone;
// - a name is typed at its place: a refused one gives nothing, Enter gives it once and opens nothing, Esc leaves nothing, and
//   a file or folder is made only by Enter;
// - a drag moves, with Ctrl it copies, and it does what it said; onto what refuses it nothing happens, nor after Esc;
// - a command never touches what is selected but not shown;
// - what a command made is selected, and where a search hides it the browser says so; after a deletion the next one is selected;
// - what is selected stays selected through a move, also a folder, which has no id.
#include "UI/Assets/BrowserTestWorld.h"

#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)
#include <atomic>
#include <deque>
#include <filesystem>
#include <memory>
#include <optional>

#include "TestCommon.h"

#include "Assets/Browsing/EditorAssetState.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Meta/AssetCommandRunner.h"
#include "Jobs/WorkerPool.h"
#include "UI/Assets/AssetBrowser.h"

using namespace frt;
using namespace frt::assets;


namespace frt::test::browser
{
struct Shield_D
{
	int32 Weight = 1;
};
}


FRT_DECLARE_TYPE(frt::test::browser::Shield_D, "BrowserTest.Shield");
FRT_REFLECT_STRUCT(frt::test::browser::Shield_D, meta::DataAsset)
	FRT_FIELD(Weight)
FRT_REFLECT_END()


namespace
{
using test::Names_T;


// The browser over the small project, and an editor behind it that carries out the commands on the registry at once.
struct BrowserWorld_T : test::BrowserHands_A
{
	explicit BrowserWorld_T (jobs::CWorkerPool* Pool = nullptr)
		: BrowserHands_A(Pool)
	{
		State.TileSize = 6.0f;
		DrawContent = [this] { WithHost([this] (const ui::AssetBrowserHost_H& Host) { Browser.Draw(Host); }); };
		Run(4u);
	}

	virtual void WithHost (const std::function<void(const ui::AssetBrowserHost_H&)>& Use) override
	{
		const std::shared_ptr<const CRegistryView> view = Store.Acquire();
		BrowserFacts_H facts { *view };
		facts.FindOwnerRoot = [] (MountId Mount) -> std::optional<uint32>
		{
			return Mount == EngineMountId ? std::nullopt : std::optional<uint32>(Mount);
		};
		facts.IsInspectable = [this] (SRecordId) { return bInspectable; };
		facts.IsTouched = [this] (const SAssetId&, FStringView Path) { return !Touched.IsEmpty() && Path == Touched; };
		facts.EngineHint = EngineHint;
		facts.WhyReadOnly = [this] (FStringView Mount) { return Mount == "Engine" ? WhyReadOnly : FString(); };
		const AssetTileSources_H sources;
		ui::AssetBrowserHost_H host {
			.View = view,
			.Mounts = &Mounts,
			.Selection = Selection,
			.State = State,
			.Facts = facts,
			.Sources = sources,
			.Saved = Saved,
			.bScanning = bScanning,
			.ScannedCount = 1240u,
			.FileCount = 8150u,
			.bFilesChanging = bFilesChanging,
		};
		host.GetCommandStatus = [this] { return GetStatus(); };
		host.GetCommandOutcome = [this] (uint64 Ticket) { return GetOutcome(Ticket); };
		host.Run = [this] (SAssetCommand Command) { Take(std::move(Command)); };
		host.Open = [this] (const SelectionEntry_D& Entry) { Opened.push_back(NameOf(Entry.Asset)); };
		host.PickFiles = [this] (FStringView Folder)
		{
			PickedFor = FString(Folder);
			return true;
		};
		host.OpenFile = [this] (FStringView MountPath) { OpenedFiles.emplace_back(MountPath); };
		host.DescribeArrowKeys = [this] (ImGuiDir Arrow)
		{
			return Arrow == ImGuiDir_Left ? BackKeys : Arrow == ImGuiDir_Up ? UpKeys : FString();
		};
		host.Save = [this] (const SDataViewSettings& Search)
		{
			Saved.push_back(Search);
			return FString();
		};
		Use(host);
	}

	// ---- the editor ----
	void Take (SAssetCommand Command)
	{
		if (bCancelDialogs)
		{
			return;
		}
		Commands.push_back(Command);
		Outcomes.push_back({ .State = AssetCommandState_E::Queued, .Text = "Working." });
		for (const AssetCommandItem_D& item : Command.Items)
		{
			if (Command.Kind == AssetCommandKind_E::Move && !item.Asset.IsValid())
			{
				Outcomes.back().Moved.push_back({ item.From, item.To });
			}
		}
		Waiting.push_back(std::move(Command));
		if (!bHoldCommands)
		{
			Finish();
		}
	}

	// The one of the commands that has waited longest ends. bRefused: having done nothing.
	void Finish (bool bRefused = false)
	{
		ASSERT_FALSE(Waiting.empty());
		const SAssetCommand command = std::move(Waiting.front());
		Waiting.pop_front();
		Outcome = { .State = AssetCommandState_E::Applied, .Text = DoneText };
		if (bRefused)
		{
			Outcome = { .State = AssetCommandState_E::Refused, .Text = "It cannot be done." };
		}
		SRegistryDelta delta;
		for (const AssetCommandItem_D& item : command.Items)
		{
			if (!bRefused)
			{
				Apply(command, item, delta);
			}
		}
		AssetCommandOutcome_D& ended = Outcomes[Outcomes.size() - Waiting.size() - 1u];
		Outcome.Moved = std::move(ended.Moved);
		ended = Outcome;
		Written.push_back(std::move(delta));
		if (!bHoldFiles)
		{
			ReadFiles();
		}
	}

	// What the commands wrote is in the registry now.
	void ReadFiles ()
	{
		for (SRegistryDelta& delta : std::exchange(Written, {}))
		{
			Store.Commit(std::move(delta));
		}
	}

	// Of the command at work, or of the last one.
	[[nodiscard]] AssetCommandStatus_D GetStatus () const
	{
		const uint64 ticket = Outcomes.size() - (Waiting.empty() ? 0u : Waiting.size() - 1u);
		const AssetCommandOutcome_D outcome = GetOutcome(ticket);
		return { .Ticket = ticket, .Text = outcome.Text, .bRefused = outcome.State == AssetCommandState_E::Refused };
	}

	[[nodiscard]] AssetCommandOutcome_D GetOutcome (uint64 Ticket) const
	{
		return Ticket == 0u || Ticket > Outcomes.size()
			? AssetCommandOutcome_D { .State = AssetCommandState_E::Forgotten }
			: Outcomes[Ticket - 1u];
	}

	void Apply (const SAssetCommand& Command, const AssetCommandItem_D& Item, SRegistryDelta& Delta)
	{
		using enum AssetCommandKind_E;
		const CRegistryView& view = View();
		const auto move = [&] (FStringView From, FStringView To, bool bCopy)
		{
			SAssetData data;
			ASSERT_TRUE(view.GetRecord(Find(From), data));
			SRecordUpsert& record = Add(Delta, To, data.Type, "Texture");
			record.Guid = bCopy ? SGuid::NewRandom() : data.Id.Guid;
			Outcome.Assets.push_back({ record.Guid });
			if (!bCopy)
			{
				Delta.FileRemoves.emplace_back(From);
			}
		};
		if (Command.Kind == NewFolder)
		{
			Delta.FolderUpserts.push_back({ .MountPath = Item.To });
			Outcome.Folders.push_back(Item.To);
			return;
		}
		if (Command.Kind == Create && Item.To.View().EndsWith("/Assets.yml"))
		{
			Delta.RuleFileUpserts.push_back({ "Project", FString(GetMountPathParent(Item.To)) });
			return;
		}
		if (Command.Kind == Create || Command.Kind == Import)
		{
			SRecordUpsert& record = Command.Kind == Import
				? Add(Delta, Item.To, GetCore().Texture, "Texture")
				: Add(Delta, Item.To, GetCore().Material, "Document");
			Outcome.Assets.push_back({ record.Guid });
			return;
		}
		// A copy that nobody names stands beside what it is of.
		const auto findPlace = [&] (FStringView From, bool bFolder)
		{
			const BrowserName_D name = SplitBrowserName(From, bFolder);
			const FStringView folder = GetMountPathParent(From);
			return !Item.To.IsEmpty() || Command.Kind != Duplicate
				? Item.To
				: MakeChildMountPath(folder, FindFreeName(view, folder, name.Stem, name.Extension));
		};
		SAssetData data;
		std::vector<std::pair<FString, FString>> files;   // from and to
		if (Item.Asset.IsValid())
		{
			ASSERT_TRUE(view.GetRecord(*view.Find(Item.Asset), data));
			files.push_back({ FString(data.MountPath), findPlace(data.MountPath, false) });
		}
		else
		{
			const FString place = findPlace(Item.From, true);
			view.ForEachFileUnder(*view.FindFolder(Item.From), [&] (uint32 Row)
			{
				SFileData file;
				ASSERT_TRUE(view.GetFile(Row, file));
				files.push_back({ FString(file.MountPath), place + file.MountPath.RightChop(Item.From.Len()) });
			});
			if (Command.Kind != Delete)
			{
				Delta.FolderUpserts.push_back({ .MountPath = place });
			}
			if (Command.Kind != Duplicate)
			{
				Delta.FolderRemoves.push_back(Item.From);
			}
			else
			{
				Outcome.Folders.push_back(place);
			}
		}
		for (const auto& [from, to] : files)
		{
			if (Command.Kind == Delete)
			{
				Delta.FileRemoves.push_back(from);
			}
			else
			{
				move(from, to, Command.Kind == Duplicate);
			}
		}
	}

	std::filesystem::path Root = FString(u8"C:/Проєкт").ToPath();
	CMountTable Mounts = CMountTable::ForPackage(Root / "Engine", Root / "Content");
	std::vector<SDataViewSettings> Saved;
	std::vector<SAssetCommand> Commands;
	std::vector<AssetCommandOutcome_D> Outcomes;   // by ticket, from 1 on
	AssetCommandOutcome_D Outcome;                 // of the last one that ended
	std::deque<SAssetCommand> Waiting;
	std::vector<SRegistryDelta> Written;
	FString DoneText = "Done.";
	Names_T Opened;
	Names_T OpenedFiles;
	FString PickedFor;
	bool bHoldCommands = false;    // until Finish
	FString Touched;               // the mount path that a command is at work on
	bool bHoldFiles = false;       // what a command wrote, until ReadFiles
	bool bCancelDialogs = false;   // no command comes out of the dialog that asked about it
	bool bInspectable = true;
	bool bScanning = false;
	bool bFilesChanging = false;
	FString EngineHint;
	FString WhyReadOnly;   // /Engine
	FString BackKeys;      // what is bound to two of the arrows
	FString UpKeys;
};


// A pool with one worker, which does nothing while it is held.
struct HeldPool_T
{
	~HeldPool_T () { Release(); }

	void Hold ()
	{
		*bHeld = true;
		Pool.Submit(jobs::EWorkPriority::High, jobs::NoCancelGroup, [held = bHeld] { held->wait(true); });
	}

	void Release ()
	{
		*bHeld = false;
		bHeld->notify_all();
	}

	std::shared_ptr<std::atomic<bool>> bHeld = std::make_shared<std::atomic<bool>>(false);
	jobs::CWorkerPool Pool { { .ThreadCount = 1u } };
};


constexpr const char* kImages = "/Project/Images";
constexpr const char* kModels = "/Project/Models";
constexpr const char* kRock2 = "/Project/Images/Rock2.png";
constexpr const char* kRock10 = "/Project/Images/Rock10.png";
}


TEST(AssetBrowserTest, AFolderShowsItsFoldersFirstAndASearchWhatIsBelow)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	EXPECT_EQ(world.Browser.GetSearch().Folder, "/Project");
	EXPECT_EQ(world.Listed(), (Names_T { "/Project/Data", kImages, kModels }));
	EXPECT_TRUE(world.Says("3 folders"));
	world.GoTo(kModels);
	EXPECT_EQ(world.Listed(), (Names_T { "/Project/Models/Old", "Crate" }));
	EXPECT_TRUE(world.Says("1 folder, 1 asset"));
	EXPECT_EQ(world.State.Folder, kModels);

	world.GoTo("/Project");
	world.Browser.FocusSearch();
	world.Run(3u);
	world.Type("r");
	world.Type("ock");
	EXPECT_EQ(world.Listed(), (Names_T { "Rock2", "Rock10" }));
	EXPECT_TRUE(world.Says("2 assets match"));
	EXPECT_EQ(world.Browser.GetQuery(), "rock dir:/Project");
	EXPECT_EQ(world.SelectedNames(), Names_T {});
	world.Press(ImGuiKey_DownArrow);
	EXPECT_EQ(world.SelectedNames(), (Names_T { "Rock2" }));
	world.Press(ImGuiKey_RightArrow);
	EXPECT_EQ(world.SelectedNames(), (Names_T { "Rock10" })) << "the keyboard is with the tiles";

	// All mounts, which have no assets of their own.
	world.GoTo("");
	EXPECT_EQ(world.Listed(), (Names_T { "/Project", "/Engine" }));
}

TEST(AssetBrowserTest, ATypedFolderBecomesThePlaceWhereItIs)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.Browser.FocusSearch();
	world.Run(3u);
	world.Type("dir:/Project/Images");
	EXPECT_EQ(world.Browser.GetSearch().Folder, "/Project") << "it may go on";
	world.Type(" rock");
	EXPECT_EQ(world.Browser.GetSearch().Folder, "/Project") << "an \"or\" may come";
	EXPECT_EQ(world.Listed(), (Names_T { "Rock2", "Rock10" })) << "and it is searched all the same";
	world.Press(ImGuiKey_Enter);
	EXPECT_EQ(world.Browser.GetSearch(), (BrowserSearch_D { kImages, "rock" }));
	EXPECT_EQ(world.Listed(), (Names_T { "Rock2", "Rock10" }));
	world.Browser.FocusSearch();
	world.Run(3u);
	world.Press(ImGuiKey_Escape);
	EXPECT_EQ(world.Browser.GetSearch(), (BrowserSearch_D { kImages, "" }));
	EXPECT_EQ(world.Listed().size(), 4u);
	world.Type("dir:/Project/Models");
	world.Press(ImGuiKey_Enter);
	EXPECT_EQ(world.Browser.GetSearch(), (BrowserSearch_D { kModels, "" }));

	world.GoTo("/Project/Data", "rust or dir:/Project/Images");
	EXPECT_EQ(world.Listed().size(), 5u);
	EXPECT_TRUE(world.Says("several folders"));
	world.Do(BrowserAction_E::NewFolder);
	EXPECT_FALSE(world.Browser.GetNameField().IsOpen()) << "there is no place for it";
}

TEST(AssetBrowserTest, TheFolderAboveTheTilesCanBeTyped)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	const auto type = [&] (const char* Path)
	{
		world.ClickOn(ImVec2(330.0f, 18.0f));   // beside the parts of the folder
		world.Type(Path);
		world.MoveTo(ImVec2(500.0f, 500.0f));
		world.Press(ImGuiKey_Enter);
		world.Run(2u);
	};
	type("/Project/Models/");
	EXPECT_EQ(world.Browser.GetSearch(), (BrowserSearch_D { kModels, "" }));
	type(kRock2);
	EXPECT_EQ(world.Browser.GetSearch(), (BrowserSearch_D { kImages, "" })) << "the folder of a file";
	EXPECT_EQ(world.SelectedNames(), (Names_T { "Rock2" }));

	type("/Project/Nothing");
	EXPECT_EQ(world.Browser.GetSearch().Folder, kImages);
	EXPECT_TRUE(world.Says("Nothing in the project is called so")) << "with the mouse elsewhere, too";
	world.Type("/Project/Data");
	EXPECT_FALSE(world.Says("Nothing in the project is called so")) << "it is another one now";
	world.Press(ImGuiKey_Escape);
	EXPECT_EQ(world.Browser.GetSearch().Folder, kImages);
	EXPECT_FALSE(world.Says("/Project/Data"));
}

TEST(AssetBrowserTest, BackAndForwardNeverGoToAFolderThatIsGone)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.ClickOn(world.RowAt(kImages));
	EXPECT_EQ(world.Browser.GetSearch().Folder, kImages);
	world.ClickOn(world.TileAt(kRock10));
	world.GoTo("/Project/Models/Old");
	world.GoTo("/Project/Data", "річ");
	const auto go = [&] (int Button)
	{
		world.MoveTo(ImVec2(500.0f, 500.0f));
		ImGui::GetIO().AddMouseButtonEvent(Button, true);
		world.Run();
		ImGui::GetIO().AddMouseButtonEvent(Button, false);
		world.Run(3u);
	};
	go(3);
	EXPECT_EQ(world.Browser.GetSearch(), (BrowserSearch_D { "/Project/Models/Old", "" }));
	go(4);
	EXPECT_EQ(world.Browser.GetSearch(), (BrowserSearch_D { "/Project/Data", "річ" }));

	SRegistryDelta delta;
	delta.FileRemoves.push_back("/Project/Models/Old/M_Rust.frt");
	delta.FolderRemoves.push_back("/Project/Models/Old");
	world.Store.Commit(std::move(delta));
	world.Selection.Select({});
	world.Run(3u);
	go(3);
	EXPECT_EQ(world.Browser.GetSearch(), (BrowserSearch_D { kImages, "" })) << "past the one that is gone";
	EXPECT_EQ(world.SelectedNames(), (Names_T { "Rock10" })) << "as it was left";
	go(3);
	EXPECT_EQ(world.Browser.GetSearch().Folder, "/Project");
	go(3);
	EXPECT_EQ(world.Browser.GetSearch().Folder, "/Project") << "nothing is before it";

	// The folder that is shown goes: the one above it is shown.
	world.GoTo("/Project/Data");
	SRegistryDelta gone;
	for (const char* const file : { "Річ", "Шабля", "Weapons", "Ammo" })
	{
		gone.FileRemoves.push_back(FString::Format("/Project/Data/{}.frt", file));
	}
	gone.FolderRemoves.push_back("/Project/Data");
	world.Store.Commit(std::move(gone));
	world.Run(3u);
	EXPECT_EQ(world.Browser.GetSearch().Folder, "/Project");
}

TEST(AssetBrowserTest, ANameIsTypedWhereItStands)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.GoTo(kImages);
	world.ClickOn(world.TileAt(kRock2));
	world.Do(BrowserAction_E::Rename);
	ASSERT_TRUE(world.Browser.GetNameField().IsOpen());
	EXPECT_EQ(world.Browser.GetNameField().GetEdit()->Stem, "Rock2") << "the extension stays";
	world.Type("Rock10");
	EXPECT_EQ(world.Browser.GetNameField().GetRefusal(), "there is a Rock10.png already");
	world.Press(ImGuiKey_Enter);
	EXPECT_TRUE(world.Browser.GetNameField().IsOpen());
	EXPECT_TRUE(world.Commands.empty());

	// Whatever happens in the project, the tile keeps its place.
	const ImVec2 before = world.TileAt(kRock2);
	SRegistryDelta delta;
	registry_test::AddTexture(delta, "/Project/Images/Aaa.png");
	world.Store.Commit(std::move(delta));
	world.Run(30u);
	EXPECT_EQ(world.Listed().size(), 4u);
	EXPECT_EQ(world.TileAt(kRock2).x, before.x);

	world.Type("b");   // behind what was refused: Rock10b
	EXPECT_EQ(world.Browser.GetNameField().GetEdit()->Stem, "Rock10b");
	world.Press(ImGuiKey_Enter);
	EXPECT_FALSE(world.Browser.GetNameField().IsOpen());
	ASSERT_EQ(world.Commands.size(), 1u);
	EXPECT_EQ(world.Commands[0].Kind, AssetCommandKind_E::Move);
	EXPECT_EQ(world.Commands[0].Items[0].To, "/Project/Images/Rock10b.png");
	EXPECT_EQ(world.Opened, Names_T {});
	world.Run(30u);
	EXPECT_EQ(world.SelectedNames(), (Names_T { "Rock10b" }));
	EXPECT_EQ(world.Listed().size(), 5u);

	// Esc, and a click elsewhere.
	world.Do(BrowserAction_E::Rename);
	world.Type("Other");
	world.Press(ImGuiKey_Escape);
	EXPECT_FALSE(world.Browser.GetNameField().IsOpen());
	EXPECT_EQ(world.SelectedNames(), (Names_T { "Rock10b" })) << "it was the field's Esc";
	world.Press(ImGuiKey_LeftArrow);
	EXPECT_EQ(world.SelectedNames(), (Names_T { "Rock10" })) << "the keyboard is on the tile again";
	world.Press(ImGuiKey_RightArrow);
	world.Do(BrowserAction_E::Rename);
	world.Type("Other");
	world.ClickOn(world.TileAt("/Project/Images/Aaa.png"));
	EXPECT_FALSE(world.Browser.GetNameField().IsOpen());
	EXPECT_EQ(world.Commands.size(), 1u);
}

TEST(AssetBrowserTest, AFolderIsRenamedInTheTreeThatHasTheKeyboard)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.GoTo(kImages);
	world.ClickOn(world.TileAt(kRock2));
	world.ClickOn(world.RowAt(kModels));
	EXPECT_EQ(world.Browser.GetSearch().Folder, kModels);
	world.Do(BrowserAction_E::Rename);
	ASSERT_TRUE(world.Browser.GetNameField().IsOpen());
	EXPECT_EQ(world.Browser.GetNameField().GetEdit()->Path, kModels) << "not the selected texture";
	world.Type("Things");
	world.Press(ImGuiKey_Enter);
	ASSERT_EQ(world.Commands.size(), 1u);
	EXPECT_EQ(world.Commands[0].Items[0].From, kModels);
	EXPECT_EQ(world.Commands[0].Items[0].To, "/Project/Things");
	world.Run(3u);
	EXPECT_EQ(world.Browser.GetSearch().Folder, "/Project/Things") << "the browser goes with it";
}

TEST(AssetBrowserTest, WhatCannotBeOpenedSaysWhy)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.GoTo(kModels);
	const ImVec2 crate = world.TileAt("/Project/Models/Crate.gltf");
	world.DoubleClickOn(crate);
	EXPECT_EQ(world.Opened, (Names_T { "Crate" }));
	world.bInspectable = false;
	world.Wait();
	world.DoubleClickOn(crate);
	EXPECT_EQ(world.Opened.size(), 1u);
	EXPECT_EQ(world.Browser.GetNotice(), "Open: its settings are in its .meta file for now");
	world.DoubleClickOn(world.TileAt("/Project/Models/Old"));
	EXPECT_EQ(world.Browser.GetSearch().Folder, "/Project/Models/Old") << "a folder can always be opened";
}

TEST(AssetBrowserTest, NothingIsMadeBeforeItsNameIsAccepted)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.GoTo(kModels);
	world.Do(BrowserAction_E::NewFolder);
	ASSERT_TRUE(world.Browser.GetNameField().IsOpen());
	EXPECT_EQ(world.Browser.GetNameField().GetEdit()->Stem, "New folder");
	EXPECT_EQ(world.Listed().size(), 3u) << "its tile stands in front";
	world.Press(ImGuiKey_Escape);
	EXPECT_EQ(world.Listed().size(), 2u);
	EXPECT_TRUE(world.Commands.empty());

	world.Do(BrowserAction_E::NewFolder);
	world.Type("Props");
	world.Press(ImGuiKey_Enter);
	ASSERT_EQ(world.Commands.size(), 1u);
	EXPECT_EQ(world.Commands[0].Kind, AssetCommandKind_E::NewFolder);
	EXPECT_EQ(world.Commands[0].Items[0].To, "/Project/Models/Props");
	world.Run(5u);
	EXPECT_EQ(world.Listed(), (Names_T { "/Project/Models/Old", "/Project/Models/Props", "Crate" }));
	EXPECT_EQ(world.SelectedNames(), (Names_T { "/Project/Models/Props" }));
}

TEST(AssetBrowserTest, WhatACommandMadeIsSelectedOrSaidToBeHidden)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.GoTo(kModels);
	const auto create = [&] (FStringView Path)
	{
		world.DoneText = "Created it.";
		world.Take(MakeCreateCommand(Path, "frt.Material"));
		world.Run(30u);
	};
	create("/Project/Models/M_New.frt");
	EXPECT_EQ(world.SelectedNames(), (Names_T { "M_New" }));
	EXPECT_TRUE(world.Browser.GetNotice().IsEmpty());

	world.GoTo(kModels, "crate");
	create("/Project/Models/M_Other.frt");
	EXPECT_EQ(world.SelectedNames(), (Names_T { "M_Other" }));
	EXPECT_EQ(world.Browser.GetNotice(), "Created it. The search hides it.");
	EXPECT_TRUE(world.Says("1 selected (1 elsewhere, not touched)"));
	world.GoTo(kModels);
	EXPECT_TRUE(world.Browser.GetNotice().IsEmpty()) << "nothing hides it any more";

	world.GoTo(kImages);
	create("/Project/Models/M_Third.frt");
	EXPECT_EQ(world.Browser.GetNotice(), "Created it. It is in /Project/Models.");
	// What a move takes elsewhere was not made: nothing is said of it.
	world.Selection.Select({});
	world.Run();
	SAssetCommand move = *MakeRenameCommand(world.View(), world.At(kRock2), "Moved.png");
	move.Items[0].To = "/Project/Models/Moved.png";
	world.Take(std::move(move));
	world.Run(30u);
	EXPECT_EQ(world.SelectedNames(), Names_T {});
}

TEST(AssetBrowserTest, WhatIsNotShownIsNotTouched)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.GoTo(kImages);
	world.ClickOn(world.TileAt(kRock2));
	world.ClickWith(ImGuiMod_Ctrl, world.TileAt(kRock10));
	world.ClickWith(ImGuiMod_Ctrl, world.TileAt("/Project/Images/Цегла.png"));
	EXPECT_EQ(world.SelectedNames().size(), 3u);
	world.GoTo(kImages, "rock");
	EXPECT_TRUE(world.Says("3 selected (1 elsewhere, not touched)"));
	EXPECT_FALSE(world.Says("files are changing"));
	world.bFilesChanging = true;
	EXPECT_TRUE(world.Says("3 selected (1 elsewhere, not touched), files are changing on the disk..."));
	world.bFilesChanging = false;
	world.bHoldCommands = true;
	world.Do(BrowserAction_E::Delete);
	ASSERT_EQ(world.Commands.size(), 1u);
	ASSERT_EQ(world.Commands[0].Items.size(), 2u);
	EXPECT_EQ(world.Commands[0].Items[0].Asset, world.IdOf(kRock2));
	EXPECT_EQ(world.Commands[0].Items[1].Asset, world.IdOf(kRock10));

	// Nor is it dragged.
	world.GoTo("/Project", "rock or crate");
	const ImVec2 crate = world.TileAt("/Project/Models/Crate.gltf");
	world.BeginDrag(world.TileAt(kRock2), crate);
	ASSERT_NE(ui::GetDraggedAssets(), nullptr);
	EXPECT_EQ(ui::GetDraggedAssets()->size(), 2u);
	world.Press(ImGuiKey_Escape);
	world.Hold(false);
	world.Run(3u);
	EXPECT_EQ(world.Commands.size(), 1u);
}

TEST(AssetBrowserTest, AfterADeletionTheNextOneIsSelected)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.GoTo(kImages);
	const Names_T names = world.Listed();   // Rock2, Rock10, Дерево, Цегла
	ASSERT_EQ(names.size(), 4u);
	world.ClickOn(world.TileAt(kRock10));
	world.Do(BrowserAction_E::Delete);
	world.Run(30u);
	EXPECT_EQ(world.SelectedNames(), (Names_T { names[2] }));
	world.Do(BrowserAction_E::Delete);
	world.Run(30u);
	EXPECT_EQ(world.SelectedNames(), (Names_T { names[3] }));
	world.Do(BrowserAction_E::Delete);
	world.Run(30u);
	EXPECT_EQ(world.SelectedNames(), (Names_T { names[0] })) << "nothing is behind the last one";
}

// "Replace and delete" leads the old id to what stands in for the asset, and the asset is gone all the same: after the browser's
// own deletion its neighbour is selected, after anybody else's nothing is, and the line below counts no asset that is not there.
// (Fails when an id that leads anywhere is an asset that is there.)
TEST(AssetBrowserTest, WhatAnotherAssetStandsInForIsGone)
{
	FRT_TEST_MEMORY_POOL();
	for (const bool bHere : { true, false })
	{
		SCOPED_TRACE(bHere);
		BrowserWorld_T world;
		world.GoTo(kImages);
		const Names_T names = world.Listed();   // Rock2, Rock10, Дерево, Цегла
		world.ClickOn(world.TileAt(kRock10));
		ASSERT_EQ(world.SelectedNames(), (Names_T { names[1] }));
		if (bHere)
		{
			world.bHoldCommands = true;
			world.Do(BrowserAction_E::Delete);
		}
		SAssetData gone;
		SAssetData stands;
		ASSERT_TRUE(world.View().GetRecord(world.Find(kRock10), gone));
		ASSERT_TRUE(world.View().GetRecord(world.Find(kRock2), stands));
		SRegistryDelta delta;
		SRecordUpsert& record = world.Add(delta, kRock2, stands.Type, "Texture");
		record.Guid = stands.Id.Guid;
		record.Aliases.push_back(gone.Id);
		delta.FileRemoves.emplace_back(kRock10);
		world.Store.Commit(std::move(delta));
		ASSERT_TRUE(world.View().Find(gone.Id)) << "the old id leads to the other one";
		if (bHere)
		{
			world.Waiting.clear();
			world.Outcomes.back() = { .State = AssetCommandState_E::Applied, .Text = "Done." };
		}
		world.Run(200u);
		EXPECT_EQ(world.SelectedNames(), bHere ? Names_T { names[2] } : Names_T {});
		EXPECT_FALSE(world.Says("elsewhere"));

		// A link with the old id shows the asset that it leads to, and that stays selected.
		world.WithHost([&] (const ui::AssetBrowserHost_H& Host) { world.Browser.Show({ gone.Id, {} }, Host); });
		world.Run(200u);
		EXPECT_EQ(world.SelectedNames(), (Names_T { names[0] }));
		EXPECT_FALSE(world.Says("elsewhere"));
	}
}

// Only what this deletion takes away leaves the selection to its neighbour. What was refused, or given up in its dialog, may
// go much later, by somebody else's hand.
TEST(AssetBrowserTest, ADeletionThatDoesNotHappenSelectsNothingLater)
{
	FRT_TEST_MEMORY_POOL();
	const auto change = [] (BrowserWorld_T& World, FStringView Folder, bool bGone)
	{
		SRegistryDelta delta;
		if (bGone)
		{
			delta.FolderRemoves.emplace_back(Folder);
		}
		else
		{
			delta.FolderUpserts.push_back({ .MountPath = FString(Folder) });
		}
		World.Store.Commit(std::move(delta));
	};
	enum class End_E : uint8
	{
		Refused,
		Cancelled,
		Done,
	};
	for (const End_E end : { End_E::Refused, End_E::Cancelled, End_E::Done })
	{
		SCOPED_TRACE(static_cast<int>(end));
		BrowserWorld_T world;
		constexpr const char* kEmpty = "/Project/Models/Порожня";
		change(world, kEmpty, false);
		world.GoTo(kModels);
		world.Run(3u);
		world.ClickOn(world.TileAt(kEmpty));
		world.bHoldCommands = true;
		world.bCancelDialogs = end == End_E::Cancelled;
		// Its dialog, which stands there for a while.
		const std::function<void()> content = world.DrawContent;
		bool bOpen = end != End_E::Refused;
		world.DrawContent = [&]
		{
			content();
			if (bOpen)
			{
				ImGui::OpenPopup("asks", ImGuiPopupFlags_NoReopen);
			}
			if (ImGui::BeginPopupModal("asks"))
			{
				if (!bOpen)
				{
					ImGui::CloseCurrentPopup();
				}
				ImGui::EndPopup();
			}
		};
		world.Do(BrowserAction_E::Delete);
		world.Run(200u);
		bOpen = false;
		world.Run(3u);
		if (end == End_E::Done)
		{
			world.Run(200u);   // and it is at work
			world.Finish();
			world.Run(30u);
			EXPECT_EQ(world.SelectedNames().size(), 1u);
			EXPECT_NE(world.SelectedNames(), (Names_T { kEmpty })) << "its neighbour";
			continue;
		}
		if (end == End_E::Refused)
		{
			world.Finish(true);
			world.Run(3u);
		}
		else
		{
			world.Run(200u);
		}
		EXPECT_EQ(world.SelectedNames(), (Names_T { kEmpty }));
		change(world, kEmpty, true);
		world.Run(200u);
		EXPECT_EQ(world.SelectedNames(), Names_T {});
	}
}

// The files are gone long before the view knows it, when the drive takes its time or much else is read first. Nor does the end of
// another command say anything of a deletion that waits for its turn. (Fails when a deletion that was done is given up like one
// that nobody confirmed, and when any refusal is taken for its own.)
TEST(AssetBrowserTest, TheNextOneIsSelectedHoweverLateTheViewHearsOfTheDeletion)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.GoTo(kImages);
	const Names_T names = world.Listed();
	ASSERT_EQ(names.size(), 4u);
	world.ClickOn(world.TileAt(kRock10));
	world.bHoldCommands = true;
	world.bHoldFiles = true;
	world.Do(BrowserAction_E::Delete);
	world.Run(3u);
	// A save, which waits for no other command.
	world.Outcomes.push_back({ .State = AssetCommandState_E::Refused, .Text = "Not saved." });
	world.Run(3u);
	world.Outcomes.pop_back();
	world.Finish();
	world.Run(500u);
	EXPECT_EQ(world.SelectedNames(), (Names_T { "Rock10" })) << "nobody has looked yet";
	world.ReadFiles();
	world.Run(30u);
	EXPECT_EQ(world.SelectedNames(), (Names_T { names[2] }));
}

TEST(AssetBrowserTest, ADragMovesAndWithCtrlItCopies)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	SRegistryDelta delta;
	registry_test::AddTexture(delta, "/Project/Loose.png");
	registry_test::AddTexture(delta, "/Engine/White.png");
	world.Store.Commit(std::move(delta));
	world.Run(30u);
	const char* const loose = "/Project/Loose.png";
	// Esc takes it back, and nothing happens at the release.
	world.BeginDrag(world.TileAt(loose), world.TileAt(kModels));
	EXPECT_TRUE(world.Says("Move Loose.png to /Project/Models"));
	world.Press(ImGuiKey_Escape);
	world.Hold(false);
	world.Run(3u);
	EXPECT_TRUE(world.Commands.empty());
	// Beside the folders it stays where it is; onto a folder that nobody may write to neither.
	world.BeginDrag(world.TileAt(loose), ImVec2(900.0f, 600.0f));
	EXPECT_TRUE(world.Says("already here"));
	world.Hold(false);
	world.Run(3u);
	world.BeginDrag(world.TileAt(loose), world.RowAt("/Engine"));
	EXPECT_TRUE(world.Says("/Engine is read-only"));
	world.Hold(false);
	world.Run(3u);
	EXPECT_TRUE(world.Commands.empty());

	ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, true);
	world.DragTo(world.TileAt(loose), world.TileAt(kModels));
	ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, false);
	world.Run(3u);
	ASSERT_EQ(world.Commands.size(), 1u);
	EXPECT_EQ(world.Commands[0].Kind, AssetCommandKind_E::Duplicate);
	EXPECT_EQ(world.Commands[0].Items[0].To, "/Project/Models/Loose.png");

	// Into a folder of the tree.
	world.DragTo(world.TileAt(loose), world.RowAt(kImages));
	ASSERT_EQ(world.Commands.size(), 2u);
	EXPECT_EQ(world.Commands[1].Kind, AssetCommandKind_E::Move);
	EXPECT_EQ(world.Commands[1].Items[0].To, "/Project/Images/Loose.png");
	// And a folder out of the tree into one of the pane.
	world.DragTo(world.RowAt("/Project/Data"), world.TileAt(kModels));
	ASSERT_EQ(world.Commands.size(), 3u);
	EXPECT_EQ(world.Commands[2].Items[0].From, "/Project/Data");
	EXPECT_EQ(world.Commands[2].Items[0].To, "/Project/Models/Data");
}

TEST(AssetBrowserTest, AFolderOpensUnderADragThatRests)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.GoTo(kImages);
	world.BeginDrag(world.TileAt(kRock2), world.RowAt(kModels));
	EXPECT_FALSE(world.Browser.GetTree().FindRow("/Project/Models/Old"));
	world.Run(60u);
	ASSERT_TRUE(world.Browser.GetTree().FindRow("/Project/Models/Old"));
	world.MoveTo(world.RowAt("/Project/Models/Old"));
	world.Hold(false);
	world.Run(3u);
	ASSERT_EQ(world.Commands.size(), 1u);
	EXPECT_EQ(world.Commands[0].Items[0].To, "/Project/Models/Old/Rock2.png");

	// In the pane the browser goes into it, and what is dragged comes along.
	world.GoTo("/Project");
	world.BeginDrag(world.TileAt("/Project/Data"), world.TileAt(kModels));
	world.Run(60u);
	EXPECT_EQ(world.Browser.GetSearch().Folder, kModels);
	ASSERT_NE(ui::GetDraggedAssets(), nullptr);
	world.MoveTo(world.TileAt("/Project/Models/Old"));
	world.Hold(false);
	world.Run(3u);
	ASSERT_EQ(world.Commands.size(), 2u);
	EXPECT_EQ(world.Commands[1].Items[0].To, "/Project/Models/Old/Data");
}

TEST(AssetBrowserTest, FoldersAndAssetsStaySelectedThroughAMove)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.GoTo(kModels);
	world.Selection.Select({ world.At("/Project/Models/Old"), world.At("/Project/Models/Crate.gltf") });
	world.Run(2u);
	world.ClickOn(world.RowAt(kModels));
	world.Do(BrowserAction_E::Rename);
	world.Type("Things");
	world.Press(ImGuiKey_Enter);
	world.Run(30u);
	EXPECT_EQ(world.SelectedNames(), (Names_T { "/Project/Things/Old", "Crate" }));
	EXPECT_EQ(world.Listed(), (Names_T { "/Project/Things/Old", "Crate" }));

	// And back again, as an undo does it.
	SAssetCommand back;
	back.Kind = AssetCommandKind_E::Move;
	back.Items.push_back({ .From = "/Project/Things", .To = kModels });
	world.Take(std::move(back));
	world.Run(30u);
	EXPECT_EQ(world.Browser.GetSearch().Folder, kModels);
	EXPECT_EQ(world.SelectedNames(), (Names_T { "/Project/Models/Old", "Crate" }));
}

TEST(AssetBrowserTest, WhatIsInAnAssetOpensBelowIt)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.GoTo("/Project/Data");
	EXPECT_EQ(world.Listed(), (Names_T { "Ammo", "Weapons", "Річ", "Шабля" }));
	for (const float size : { 6.0f, 9.0f, 3.0f })
	{
		world.State.TileSize = size;
		world.Run(5u);
		const std::optional<ImVec4> tile = world.Browser.GetPane().FindItem(world.At("/Project/Data/Weapons.frt"));
		ASSERT_TRUE(tile);
		// Its ">": right of the name on a tile, in front of the name in the list.
		const ImVec2 arrow = size < ui::kMinTileSize
			? ImVec2(tile->x + 8.0f, (tile->y + tile->w) * 0.5f)
			: ImVec2(tile->z - 8.0f, tile->y + size * ImGui::GetFontSize() + 6.0f);
		world.ClickOn(arrow);
		EXPECT_EQ(world.Listed(), (Names_T { "Ammo", "Weapons", "Rifle556", "Rifle", "Axe", "Річ", "Шабля" })) << size;
		EXPECT_EQ(world.Opened, Names_T {});
		world.ClickOn(arrow);
		EXPECT_EQ(world.Listed().size(), 4u) << size;
	}
}

TEST(AssetBrowserTest, FilesOfTheDiskAreImportedAndThoseOfTheProjectMoved)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	EXPECT_EQ(world.Browser.FindDropFolder(world.TileAt(kModels)), kModels);
	EXPECT_EQ(world.Browser.FindDropFolder(world.RowAt(kImages)), kImages);
	EXPECT_EQ(world.Browser.FindDropFolder(ImVec2(900.0f, 600.0f)), "/Project") << "the folder that is shown";
	EXPECT_FALSE(world.Browser.FindDropFolder(ImVec2(2000.0f, 600.0f)));
	const std::vector<std::filesystem::path> files = {
		FString(u8"D:/Камінь.png").ToPath(), world.Root / "Content" / "Images" / "Rock2.png"
	};
	world.bHoldCommands = true;
	const auto drop = [&] (FStringView Folder)
	{
		world.WithHost([&] (const ui::AssetBrowserHost_H& Host) { world.Browser.TakeFiles(files, Folder, Host); });
	};
	drop(kModels);
	ASSERT_EQ(world.Commands.size(), 2u);
	EXPECT_EQ(world.Commands[0].Kind, AssetCommandKind_E::Import);
	EXPECT_EQ(world.Commands[0].Items[0].To, u8"/Project/Models/Камінь.png");
	EXPECT_EQ(world.Commands[1].Kind, AssetCommandKind_E::Move);
	EXPECT_EQ(world.Commands[1].Items[0].To, "/Project/Models/Rock2.png");
	drop("");
	EXPECT_EQ(world.Commands.size(), 2u);
	EXPECT_EQ(world.Browser.GetNotice(), "Nothing was taken: choose a folder first");
}

TEST(AssetBrowserTest, TheTreeIsWalkedWithTheKeyboard)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.ClickOn(world.RowAt("/Project"));
	world.Press(ImGuiKey_DownArrow);
	EXPECT_EQ(world.Browser.GetSearch().Folder, "/Project/Data");
	world.Press(ImGuiKey_DownArrow);
	world.Press(ImGuiKey_DownArrow);
	EXPECT_EQ(world.Browser.GetSearch().Folder, kModels);
	EXPECT_FALSE(world.Browser.GetTree().FindRow("/Project/Models/Old"));
	world.Press(ImGuiKey_RightArrow);
	EXPECT_TRUE(world.Browser.GetTree().FindRow("/Project/Models/Old"));
	EXPECT_EQ(world.State.ExpandedFolders, (Names_T { "/Project", kModels }));
	world.Press(ImGuiKey_RightArrow);
	EXPECT_EQ(world.Browser.GetSearch().Folder, "/Project/Models/Old");
	world.Press(ImGuiKey_LeftArrow);
	EXPECT_EQ(world.Browser.GetSearch().Folder, kModels);
	world.Press(ImGuiKey_LeftArrow);
	EXPECT_FALSE(world.Browser.GetTree().FindRow("/Project/Models/Old"));

	// Where the browser goes by itself the tree opens.
	world.GoTo("/Project/Models/Old");
	EXPECT_TRUE(world.Browser.GetTree().FindRow("/Project/Models/Old"));
}

TEST(AssetBrowserTest, TheListHasTheSameOrderAndTheSameSelection)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.GoTo("/Project");
	SRegistryDelta delta;
	registry_test::AddTexture(delta, "/Project/B.png");
	registry_test::AddTexture(delta, "/Project/A.png");
	world.Store.Commit(std::move(delta));
	world.Run(30u);
	const Names_T names = world.Listed();
	EXPECT_EQ(names, (Names_T { "/Project/Data", kImages, kModels, "A", "B" }));
	world.ClickOn(world.TileAt("/Project/B.png"));
	world.State.TileSize = 3.0f;
	world.Run(5u);
	EXPECT_EQ(world.Listed(), names);
	EXPECT_EQ(world.SelectedNames(), (Names_T { "B" }));
	world.ClickOn(world.TileAt(kModels));
	EXPECT_EQ(world.SelectedNames(), (Names_T { kModels }));
	world.State.bSortDescending = true;
	world.Run(5u);
	EXPECT_EQ(world.Listed(), (Names_T { "/Project/Data", kImages, kModels, "B", "A" })) << "the folders stay in front";
}

TEST(AssetBrowserTest, AnEmptyPaneSaysWhyItIsEmpty)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.GoTo(kImages, "nothingiscalledso");
	EXPECT_TRUE(world.Says("Nothing in /Project/Images matches."));
	EXPECT_TRUE(world.Says("[ Search all folders ]"));
	EXPECT_TRUE(world.Says("[ Clear the search ]"));
	world.GoTo(kImages, "nothingiscalledso Width>=");
	EXPECT_TRUE(world.Says("The search cannot be read."));
	SRegistryDelta delta;
	delta.FolderUpserts.push_back({ .MountPath = "/Project/Empty" });
	delta.FolderUpserts.push_back({ .MountPath = "/Engine/Empty" });
	world.Store.Commit(std::move(delta));
	world.GoTo("/Project/Empty");
	EXPECT_TRUE(world.Says("This folder is empty. Drop files here, or"));
	world.GoTo("/Engine/Empty");
	EXPECT_TRUE(world.Says("This folder is empty."));
	EXPECT_FALSE(world.Says("Drop files here"));
	world.bScanning = true;
	EXPECT_TRUE(world.Says("Scanning: 1,240 of 8,150 files"));
	world.bFilesChanging = true;
	EXPECT_FALSE(world.Says("files are changing")) << "the scan says already that not all is shown";
}

TEST(AssetBrowserTest, ASavedSearchIsTheWholeQuery)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	SDataViewSettings saved;
	saved.Name = "Rocks";
	saved.Query = "rock dir:/Project/Images";
	saved.Filters.push_back({ "$Type", "Texture" });
	saved.SortColumn = "$Name";
	saved.bDescending = true;
	world.Saved = { saved };
	world.WithHost([&] (const ui::AssetBrowserHost_H& Host) { world.Browser.GoTo("", saved.Query, Host); });
	world.Run(3u);
	EXPECT_EQ(world.Browser.GetSearch(), (BrowserSearch_D { kImages, "rock" }));
	EXPECT_EQ(world.Browser.GetQuery(), saved.Query);
	world.GoTo(kImages);
	EXPECT_EQ(world.Browser.GetQuery(), "dir=/Project/Images");
	world.GoTo("", world.Browser.GetQuery());
	EXPECT_EQ(world.Browser.GetSearch(), (BrowserSearch_D { kImages, "" }));
}

TEST(AssetBrowserTest, EachOfSeveralCommandsSelectsWhatItMade)
{
	FRT_TEST_MEMORY_POOL();
	for (const bool bTogether : { true, false })
	{
		BrowserWorld_T world;
		world.GoTo(kModels);
		world.bHoldCommands = true;
		world.bHoldFiles = true;
		world.Take(MakeCreateCommand("/Project/Models/M_One.frt", "frt.Material"));
		world.Run(3u);
		if (bTogether)
		{
			world.Take(MakeCreateCommand("/Project/Models/M_Two.frt", "frt.Material"));
			world.Finish();   // and the other one is at work at once
		}
		else
		{
			world.Finish();
			world.Run(3u);
			world.Take(MakeCreateCommand("/Project/Models/M_Two.frt", "frt.Material"));
		}
		world.Run(3u);
		EXPECT_EQ(world.SelectedNames(), Names_T {});
		world.ReadFiles();
		world.Run(30u);
		EXPECT_EQ(world.SelectedNames(), (Names_T { "M_One" })) << bTogether;
		world.Finish();
		world.Run(3u);
		world.ReadFiles();
		world.Run(30u);
		EXPECT_EQ(world.SelectedNames(), (Names_T { "M_Two" })) << bTogether;
	}
}

TEST(AssetBrowserTest, ARefusalTakesNothingFromTheCommandsBesideIt)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.GoTo(kModels);
	world.bHoldCommands = true;
	world.bHoldFiles = true;
	world.Do(BrowserAction_E::NewFolder);
	world.Type("Props");
	world.Press(ImGuiKey_Enter);
	world.Take(MakeCreateCommand("/Project/Models/M_Refused.frt", "frt.Material"));
	world.Finish();
	world.Run(3u);
	world.Finish(true);
	world.Run(3u);
	world.ReadFiles();
	world.Run(30u);
	EXPECT_EQ(world.SelectedNames(), (Names_T { "/Project/Models/Props" }));

	// And a folder that was refused is not selected when another one makes it, long after.
	world.Selection.Select({});
	world.Do(BrowserAction_E::NewFolder);
	world.Type("Later");
	world.Press(ImGuiKey_Enter);
	world.Finish(true);
	world.Run(200u);
	SRegistryDelta delta;
	delta.FolderUpserts.push_back({ .MountPath = "/Project/Models/Later" });
	world.Store.Commit(std::move(delta));
	world.Run(30u);
	EXPECT_EQ(world.SelectedNames(), Names_T {});
}

TEST(AssetBrowserTest, WhatEndedWhileTheBrowserWasHiddenIsNotSelected)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.GoTo(kModels);
	const std::function<void()> content = std::exchange(world.DrawContent, [] {});
	world.Take(MakeCreateCommand("/Project/Models/M_New.frt", "frt.Material"));
	world.Run(5u);
	world.Selection.Select({ world.At("/Project/Models/Crate.gltf") });
	world.Run(5u);
	world.DrawContent = content;
	world.Run(30u);
	EXPECT_EQ(world.SelectedNames(), (Names_T { "Crate" })) << "someone works with it by now";
	world.bHoldCommands = true;
	world.Do(BrowserAction_E::NewFolder);
	world.Type("Props");
	world.Press(ImGuiKey_Enter);
	world.DrawContent = [] {};
	world.Finish();
	world.Selection.Select({ world.At("/Project/Models/Old") });
	world.Run(5u);
	world.DrawContent = content;
	world.Run(30u);
	EXPECT_EQ(world.SelectedNames(), (Names_T { "/Project/Models/Old" }));
	// One that is at work when it is shown again is followed.
	world.bHoldCommands = true;
	world.DrawContent = [] {};
	world.Take(MakeCreateCommand("/Project/Models/M_Other.frt", "frt.Material"));
	world.Run(5u);
	world.DrawContent = content;
	world.Run(5u);
	world.Finish();
	world.Run(30u);
	EXPECT_EQ(world.SelectedNames(), (Names_T { "M_Other" }));
}

TEST(AssetBrowserTest, ARefusalOfTheBrowserGoesWithTheNextCommand)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	const auto refuse = [&]
	{
		world.ClickOn(world.RowAt("/Engine"));
		world.Do(BrowserAction_E::Delete);
		ASSERT_FALSE(world.Browser.GetNotice().IsEmpty());
		world.Run(1000u);
		EXPECT_FALSE(world.Browser.GetNotice().IsEmpty()) << "it is red, and waits to be read";
	};
	refuse();
	// From another panel, a key or a dialog.
	world.Take(MakeCreateCommand("/Project/Models/M_New.frt", "frt.Material"));
	world.Run(3u);
	EXPECT_NE(world.Browser.GetNotice().View().Left(6u), "Delete");
	world.bHoldCommands = true;
	world.Take(MakeCreateCommand("/Project/Models/M_Other.frt", "frt.Material"));
	world.Run(3u);
	refuse();
	world.Finish(true);
	world.Run(3u);
	EXPECT_TRUE(world.Browser.GetNotice().IsEmpty()) << "the line belongs to what that one says";

	// One that was at work before, and that went well, leaves it there: nobody has read it yet.
	SAssetCommand gone;
	gone.Kind = AssetCommandKind_E::Delete;
	gone.Items.push_back({ .From = kModels });
	world.Take(std::move(gone));
	world.Run(3u);
	refuse();
	const FString reason = world.Browser.GetNotice();
	world.Finish(false);
	world.Run(3u);
	EXPECT_FALSE(world.View().FindFolder(kModels));
	EXPECT_EQ(world.Browser.GetNotice(), reason);
}

TEST(AssetBrowserTest, WhatACommandIsAtWorkOnIsSaidOnlyWhileItIs)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.ClickOn(world.RowAt(kModels));
	world.Touched = kModels;
	world.Do(BrowserAction_E::Delete);
	world.Run(5u);
	EXPECT_EQ(world.Browser.GetNotice(), "Delete: a command is at work on it");
	world.Run(1000u);
	EXPECT_EQ(world.Browser.GetNotice(), "Delete: a command is at work on it") << "it is red, and true still";
	world.Touched.Clear();
	world.Run(3u);
	EXPECT_EQ(world.Browser.GetNotice(), "");
}

TEST(AssetBrowserTest, WhereAThingWentIsSaidUntilTheNextCommand)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.GoTo(kImages);
	world.Take(MakeCreateCommand("/Project/Models/M_New.frt", "frt.Material"));
	world.Run(30u);
	EXPECT_EQ(world.Browser.GetNotice(), "Done. It is in /Project/Models.");
	SAssetCommand gone;
	gone.Kind = AssetCommandKind_E::Delete;
	gone.Items.push_back({ .From = "/Project/Models" });
	world.Take(std::move(gone));
	world.Run(3u);
	EXPECT_EQ(world.Browser.GetNotice(), "") << "it is not there any more, and the line says what was done last";
}

TEST(AssetBrowserTest, ACopyOfAFolderIsOneThingWhereverItLies)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.GoTo(kImages);
	SAssetCommand copy;
	copy.Kind = AssetCommandKind_E::Duplicate;
	copy.Items.push_back({ .From = kModels, .To = "/Project/Data/Models" });
	world.Take(std::move(copy));
	world.Run(30u);
	EXPECT_EQ(world.SelectedNames(), (Names_T { "/Project/Data/Models" }));
	EXPECT_EQ(world.Browser.GetNotice(), "Done. It is in /Project/Data.");

	// An empty one, and one that comes as a drop on another folder.
	SRegistryDelta delta;
	delta.FolderUpserts.push_back({ .MountPath = "/Project/Empty" });
	world.Store.Commit(std::move(delta));
	world.GoTo("/Project");
	world.Run(30u);
	ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, true);
	world.DragTo(world.TileAt("/Project/Empty"), world.TileAt(kModels));
	ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, false);
	world.Run(30u);
	EXPECT_EQ(world.SelectedNames(), (Names_T { "/Project/Models/Empty" }));
	EXPECT_EQ(world.Browser.GetNotice(), "Done. It is in /Project/Models.");
	world.ClickOn(world.TileAt("/Project/Empty"));
	world.Do(BrowserAction_E::Duplicate);
	world.Run(30u);
	EXPECT_EQ(world.SelectedNames(), (Names_T { "/Project/Empty_1" }));
}

TEST(AssetBrowserTest, TheRulesOfAFolderOpenAsSoonAsTheyAreMade)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.bHoldCommands = true;
	world.ClickOn(world.TileAt(kModels));
	world.Do(BrowserAction_E::OpenFolderRules);
	ASSERT_EQ(world.Commands.size(), 1u);
	EXPECT_EQ(world.Commands[0].Items[0].To, "/Project/Models/Assets.yml");
	EXPECT_EQ(world.OpenedFiles, Names_T {});
	world.Finish();
	world.Run(3u);
	EXPECT_EQ(world.OpenedFiles, (Names_T { "/Project/Models/Assets.yml" }));
	world.Run(300u);
	EXPECT_EQ(world.OpenedFiles.size(), 1u);
	world.Do(BrowserAction_E::OpenFolderRules);
	EXPECT_EQ(world.OpenedFiles.size(), 2u) << "they are there now";
	EXPECT_EQ(world.Commands.size(), 1u);
}

TEST(AssetBrowserTest, WithoutTheTreeTheKeysAreForTheTiles)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.ClickOn(world.RowAt(kImages));
	EXPECT_TRUE(world.Browser.GetTree().IsPaneFocused());
	world.MakeNarrow(480.0f);
	world.ClickOn(world.TileAt(kRock2));
	EXPECT_FALSE(world.Browser.GetTree().IsPaneFocused());
	world.bHoldCommands = true;
	world.Do(BrowserAction_E::Delete);
	ASSERT_EQ(world.Commands.size(), 1u);
	ASSERT_EQ(world.Commands[0].Items.size(), 1u);
	EXPECT_EQ(world.Commands[0].Items[0].Asset, world.IdOf(kRock2));
}

TEST(AssetBrowserTest, SeveralFoldersStaySelectedThroughOneMove)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.ClickOn(world.TileAt(kImages));
	world.ClickWith(ImGuiMod_Ctrl, world.TileAt(kModels));
	world.DragTo(world.TileAt(kModels), world.TileAt("/Project/Data"));
	ASSERT_EQ(world.Commands.size(), 1u);
	ASSERT_EQ(world.Commands[0].Items.size(), 2u);
	world.Run(30u);
	EXPECT_EQ(world.SelectedNames(), (Names_T { "/Project/Data/Images", "/Project/Data/Models" }));
}

TEST(AssetBrowserTest, WhatIsGoneIsNotSelected)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	SRegistryDelta delta;
	delta.FolderUpserts.push_back({ .MountPath = "/Project/Empty/Only" });
	delta.FolderUpserts.push_back({ .MountPath = "/Project/Other" });
	world.Store.Commit(std::move(delta));
	world.GoTo("/Project/Empty");
	world.Run(30u);
	world.ClickOn(world.TileAt("/Project/Empty/Only"));
	world.Do(BrowserAction_E::Delete);
	world.Run(30u);
	EXPECT_EQ(world.SelectedNames(), Names_T {});
	// An asset, with nothing beside it.
	world.GoTo("/Project/Models/Old");
	world.ClickOn(world.TileAt("/Project/Models/Old/M_Rust.frt"));
	world.Do(BrowserAction_E::Delete);
	world.Run(30u);
	EXPECT_EQ(world.SelectedNames(), Names_T {});
	// Outside the editor.
	world.Selection.Select({ world.At(kRock2), world.At("/Project/Other") });
	world.Run(3u);
	SRegistryDelta gone;
	gone.FolderRemoves.push_back("/Project/Other");
	world.Store.Commit(std::move(gone));
	world.Run(3u);
	EXPECT_EQ(world.SelectedNames().size(), 2u) << "it may come back at once";
	world.Run(200u);
	EXPECT_EQ(world.SelectedNames(), (Names_T { "Rock2" }));
}

TEST(AssetBrowserTest, TwoFilesOfOneIdKeepTheirOwnNames)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	SRegistryDelta delta;
	registry_test::AddTexture(delta, "/Project/Images/Copied.png");
	delta.RecordUpserts.back().Guid = world.IdOf(kRock2).Guid;
	world.Store.Commit(std::move(delta));
	world.State.TileSize = 3.0f;
	world.GoTo(kImages);
	world.Run(30u);
	EXPECT_TRUE(world.Says("Copied"));
	EXPECT_TRUE(world.Says("Rock2"));
}

TEST(AssetBrowserTest, APartIsShownBelowItsAsset)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	const auto show = [&] (FStringView Path)
	{
		world.WithHost([&] (const ui::AssetBrowserHost_H& Host) { world.Browser.Show(world.EntryOf(Path), Host); });
		world.Run(5u);
		EXPECT_TRUE(world.Browser.GetPane().FindItem(world.EntryOf(Path))) << FString(Path).CStr();
		EXPECT_EQ(world.SelectedNames(), (Names_T { world.NameOf(world.IdOf(Path)) }));
	};
	show("/Project/Models/Crate.gltf#material:Skin");
	show("/Project/Data/Weapons.frt#Axe");
	show("/Project/Data/Weapons.frt#Rifle");
	// One that was opened by hand stays open, and a folder's part is a folder.
	EXPECT_EQ(world.Listed(), (Names_T { "Ammo", "Weapons", "Rifle556", "Rifle", "Axe", "Річ", "Шабля" }));
}

TEST(AssetBrowserTest, AFolderThatIsLetGoOverItselfStays)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	const ImVec2 tile = world.TileAt(kModels);
	for (const bool bCtrl : { false, true })
	{
		ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, bCtrl);
		world.DragTo(tile, ImVec2(tile.x + 25.0f, tile.y + 20.0f));
		world.Wait();   // or the next press would be the second one of a double click
		EXPECT_TRUE(world.Commands.empty()) << bCtrl;
	}
	ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, false);
	world.Run(3u);
	// The place beside the tiles still takes a copy.
	ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, true);
	world.DragTo(tile, ImVec2(900.0f, 600.0f));
	ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, false);
	EXPECT_EQ(world.Commands.size(), 1u);
}

TEST(AssetBrowserTest, WhatIsScrolledOutOfItsPaneTakesNothing)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	SRegistryDelta delta;
	for (uint32 i = 0u; i < 200u; ++i)
	{
		delta.FolderUpserts.push_back({ .MountPath = FString::Format("/Project/Many/F_{:03}", i) });
	}
	world.Store.Commit(std::move(delta));
	world.GoTo("/Project/Many");
	world.ClickOn(world.RowAt("/Project/Many"));
	world.Press(ImGuiKey_RightArrow);
	world.Run(30u);
	for (const float size : { 3.0f, 5.0f, 6.0f, 7.0f, 8.0f, 9.0f })
	{
		world.State.TileSize = size;
		for (const float x : { 60.0f, 700.0f })
		{
			world.MoveTo(ImVec2(x, 500.0f));
			ImGui::GetIO().AddMouseWheelEvent(0.0f, -2.3f);
			world.Run(5u);
		}
		uint32 found = 0u;
		for (const float x : { 60.0f, 300.0f, 500.0f, 700.0f, 900.0f })
		{
			const auto isOverOne = [&] (float Y)
			{
				const std::optional<FString> folder = world.Browser.FindDropFolder(ImVec2(x, Y));
				return folder && folder->View().Contains("/F_");
			};
			// In the lines above and below both panes.
			for (const float y : { 12.0f, 20.0f, 27.0f, 826.0f, 832.0f, 838.0f })
			{
				EXPECT_FALSE(isOverOne(y)) << size << ": " << x << ", " << y;
			}
			for (float y = 60.0f; y < 800.0f; y += 10.0f)
			{
				found += isOverOne(y) ? 1u : 0u;
			}
		}
		EXPECT_GT(found, 100u) << size;
		if (size < ui::kMinTileSize)
		{
			// The rows go through behind the headers.
			uint32 header = 0u;
			for (float y = 36.0f; y < 70.0f; y += 1.0f)
			{
				header += world.Browser.FindDropFolder(ImVec2(700.0f, y)) == FString("/Project/Many") ? 1u : 0u;
			}
			EXPECT_GE(header, 15u);
		}
	}
}

TEST(AssetBrowserTest, WhatIsShownStaysWhileASearchCannotBeRead)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.GoTo(kModels);
	const Names_T models = world.Listed();
	world.Browser.FocusSearch();
	world.Run(3u);
	world.Type("(");
	EXPECT_EQ(world.Listed(), models) << "nothing can be read yet, so what is shown stays";
	EXPECT_TRUE(world.Says("1 folder, 1 asset"));
	world.Type("rust");
	EXPECT_EQ(world.Listed(), models);
	world.Type(")");
	EXPECT_EQ(world.Listed(), (Names_T { "M_Rust" }));
	world.Type(" (");
	EXPECT_EQ(world.Listed(), (Names_T { "M_Rust" }));
	world.Press(ImGuiKey_Escape);
	EXPECT_EQ(world.Listed(), models);

	// Another folder has nothing of this one in it, whatever its search says.
	world.GoTo(kImages, "(");
	EXPECT_EQ(world.Listed(), Names_T {});
	EXPECT_TRUE(world.Says("The search cannot be read."));
	// Nor can a type that nobody knows.
	world.GoTo(kModels);
	world.Browser.FocusSearch();
	world.Run(3u);
	world.Type("type:Mat");
	EXPECT_EQ(world.Listed(), models);
	world.Type("erial");
	EXPECT_EQ(world.Listed(), (Names_T { "M_Rust" }));
}

TEST(AssetBrowserTest, AFolderIsTakenOutOfASearchOnceItIsWhole)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	// Two folders: the first one waits in the field for what may come behind it.
	world.GoTo("/Project");
	world.Browser.FocusSearch();
	world.Run(3u);
	for (const char* const part : { "dir:/Project/Models", " rust", " ", "o", "r", " " })
	{
		world.Type(part);
		EXPECT_EQ(world.Browser.GetSearch().Folder, "/Project") << part;
	}
	world.Type("dir:/Project/Data");
	EXPECT_EQ(world.Browser.GetSearch().Text, "dir:/Project/Models rust or dir:/Project/Data");
	EXPECT_TRUE(world.Browser.GetSearch().bSeveralFolders);
	EXPECT_EQ(world.Listed().size(), 5u);
	world.Press(ImGuiKey_Enter);
	EXPECT_TRUE(world.Browser.GetSearch().bSeveralFolders) << "each belongs to its side of the \"or\"";

	// The folder that is shown, typed once more, leaves the field too.
	world.GoTo(kModels);
	world.Browser.FocusSearch();
	world.Run(3u);
	world.Type("dir:/Project/Models rust");
	world.Press(ImGuiKey_Enter);
	EXPECT_EQ(world.Browser.GetSearch(), (BrowserSearch_D { kModels, "rust" }));
	EXPECT_FALSE(world.Says("dir:/Project/Models"));
	// So it does when nothing else changes by it: the same search, put over the whole field.
	world.Browser.FocusSearch();
	world.Run(3u);
	world.Press(ImGuiKey_A, ImGuiMod_Ctrl);
	world.Type("dir:/Project/Models rust");
	world.Press(ImGuiKey_Enter);
	EXPECT_EQ(world.Browser.GetSearch(), (BrowserSearch_D { kModels, "rust" }));
	EXPECT_FALSE(world.Says("dir:/Project/Models"));
	EXPECT_TRUE(world.Says("rust"));
	world.Browser.FocusSearch();
	world.Run(3u);
	world.Press(ImGuiKey_Escape);
	world.Type("dir:/Project/Models");
	world.Press(ImGuiKey_Enter);
	EXPECT_EQ(world.Browser.GetSearch(), (BrowserSearch_D { kModels, "" }));
	EXPECT_FALSE(world.Says("dir:/Project/Models"));
}

TEST(AssetBrowserTest, ASearchKeepsTheOrderThatItNames)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.GoTo(kImages, "type:Texture order:$Path desc");
	EXPECT_EQ(world.Listed(), (Names_T { "Цегла", "Дерево", "Rock2", "Rock10" }));
	world.GoTo(kImages, "type:Texture order:$Path desc limit:1");
	EXPECT_EQ(world.Listed(), (Names_T { "Цегла" }));
	world.GoTo(kImages, "type:Texture");
	EXPECT_EQ(world.Listed(), (Names_T { "Rock2", "Rock10", "Дерево", "Цегла" })) << "by name, as people count";
	// A click on a header is the later word: it takes the other one out of the search.
	world.State.TileSize = 3.0f;
	world.GoTo(kImages, "order:$Type type:Texture");
	const auto clickName = [&]
	{
		const ui::AssetPane_T& pane = world.Browser.GetPane();
		const ImVec4 row = pane.FindItem(pane.GetEntry(0u)).value_or(ImVec4());
		world.ClickOn(ImVec2(row.x + 60.0f, row.y - 8.0f));
	};
	clickName();
	EXPECT_EQ(world.Browser.GetSearch().Text, "type:Texture");
	EXPECT_EQ(world.State.SortColumn, "$Name");
	clickName();
	EXPECT_EQ(world.Listed().front(), "Цегла");
	EXPECT_TRUE(world.State.bSortDescending);
}

TEST(AssetBrowserTest, ASavedSearchBringsItsOrderAndLeavesTheOneOfTheUser)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.State.TileSize = 3.0f;
	world.State.SortColumn = "$Type";
	SDataViewSettings saved;
	saved.Name = "Rocks";
	saved.Query = "rock dir:/Project/Images";
	saved.Filters.push_back({ "$Type", "Texture" });
	saved.SortColumn = "$Name";
	saved.bDescending = true;
	SDataViewSettings other;
	other.Name = "Weapons";
	other.Query = "dir:/Project/Images";
	other.SortColumn = "Width";   // a column of the Data Browser
	SDataViewSettings strange;
	strange.Name = "Strange";
	strange.Query = "rock order:$Path desc";
	strange.SortColumn = "NoSuchColumn";
	world.Saved = { saved, other, strange };
	const auto choose = [&] (const char* Name)
	{
		world.PressButton("Saved");
		world.Choose(Name, Name);
	};
	choose("Rocks");
	EXPECT_EQ(world.Browser.GetSearch().Folder, kImages);
	EXPECT_EQ(world.Listed(), (Names_T { "Rock10", "Rock2" })) << "with its filter and its order";
	EXPECT_EQ(world.State.SortColumn, "$Type");
	EXPECT_FALSE(world.State.bSortDescending);
	choose("Weapons");
	EXPECT_EQ(world.Listed().size(), 4u);
	EXPECT_EQ(world.State.SortColumn, "$Type");
	// What it is called by is the query with its order, whoever reads it.
	choose("Rocks");
	EXPECT_TRUE(world.Browser.GetQuery().View().Contains("order:$Name desc")) << world.Browser.GetQuery().CStr();
	EXPECT_FALSE(world.Browser.GetQuery().View().Contains("order:$Type"));
	choose("Strange");
	EXPECT_EQ(world.Listed(), (Names_T { "Rock2", "Rock10" })) << "its own order is all that is left";
	world.GoTo("/Project/Data");
	EXPECT_EQ(world.Listed().size(), 4u);
	EXPECT_EQ(world.Browser.GetQuery(), "dir=/Project/Data");
	EXPECT_EQ(world.State.SortColumn, "$Type");
}

TEST(AssetBrowserTest, AFolderIsShownWhileSomethingIsNamedInIt)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.ClickRightOn(world.RowAt(kModels));
	world.Choose("New folder");
	world.Run(3u);
	ASSERT_TRUE(world.Browser.GetNameField().IsOpen());
	EXPECT_EQ(world.Browser.GetSearch().Folder, kModels);
	EXPECT_EQ(world.Listed(), (Names_T { "", "/Project/Models/Old", "Crate" }));
	EXPECT_TRUE(world.Browser.GetNameField().IsDrawn());
}

TEST(AssetBrowserTest, ANameFieldGoesWhereItsFileGoes)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.GoTo(kImages);
	world.ClickOn(world.TileAt(kRock2));
	world.Do(BrowserAction_E::Rename);
	world.Type("Mine");
	// It gets another name meanwhile.
	world.Rename(kRock2, "/Project/Images/Stone.png");
	world.Run(3u);
	ASSERT_TRUE(world.Browser.GetNameField().IsOpen());
	EXPECT_EQ(world.Browser.GetNameField().GetEdit()->Stem, "Mine") << "what was typed stays";
	EXPECT_EQ(world.Browser.GetNameField().GetEdit()->Path, "/Project/Images/Stone.png");
	// It moves elsewhere: its new name is one in the folder where it is now.
	world.Rename("/Project/Images/Stone.png", "/Project/Models/Stone.png");
	world.Run(3u);
	world.Press(ImGuiKey_Enter);
	ASSERT_EQ(world.Commands.size(), 1u);
	EXPECT_EQ(world.Commands[0].Items[0].To, "/Project/Models/Mine.png");

	// It is deleted.
	world.ClickOn(world.TileAt(kRock10));
	world.Do(BrowserAction_E::Rename);
	world.Type("Mine");
	SRegistryDelta delta;
	delta.FileRemoves.push_back(kRock10);
	world.Store.Commit(std::move(delta));
	world.Run(3u);
	EXPECT_FALSE(world.Browser.GetNameField().IsOpen());
	EXPECT_EQ(world.Browser.GetNotice(), "Not renamed: Rock10.png is gone");
	EXPECT_EQ(world.Listed().size(), 2u);

	// So is the folder in which something new is named.
	world.GoTo("/Project/Models/Old");
	world.Do(BrowserAction_E::NewFolder);
	SRegistryDelta gone;
	gone.FileRemoves.push_back("/Project/Models/Old/M_Rust.frt");
	gone.FolderRemoves.push_back("/Project/Models/Old");
	world.Store.Commit(std::move(gone));
	world.Run(3u);
	EXPECT_FALSE(world.Browser.GetNameField().IsOpen());
	EXPECT_EQ(world.Browser.GetSearch().Folder, kModels);
	EXPECT_EQ(world.Browser.GetNotice(), "Nothing was created: /Project/Models/Old is gone");
}

TEST(AssetBrowserTest, WhatIsNamedInAFolderGoesWithTheFolder)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.GoTo(kModels);
	world.DragTo(world.TileAt("/Project/Models/Old"), world.RowAt("/Project/Data"));
	world.Run(3u);
	world.GoTo("/Project/Data/Old");
	world.Do(BrowserAction_E::NewFolder);
	world.Type("Later");
	// What an undo does.
	SAssetCommand back;
	back.Kind = AssetCommandKind_E::Move;
	back.Items.push_back({ .From = "/Project/Data/Old", .To = "/Project/Models/Old" });
	world.Take(std::move(back));
	world.Run(3u);
	EXPECT_EQ(world.Browser.GetSearch().Folder, "/Project/Models/Old");
	ASSERT_TRUE(world.Browser.GetNameField().IsOpen());
	world.Press(ImGuiKey_Enter);
	EXPECT_EQ(world.Commands.back().Kind, AssetCommandKind_E::NewFolder);
	EXPECT_EQ(world.Commands.back().Items[0].To, "/Project/Models/Old/Later");
}

TEST(AssetBrowserTest, ANameFieldThatWasHiddenIsClosed)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.GoTo(kImages);
	world.ClickOn(world.TileAt(kRock2));
	world.Do(BrowserAction_E::Rename);
	world.Type("Mine");
	EXPECT_TRUE(world.Browser.GetNameField().IsDrawn());
	// Another tab stands in front, with Ctrl+Tab.
	const std::function<void()> content = std::exchange(world.DrawContent, [] {});
	world.Run();
	EXPECT_TRUE(world.Browser.GetNameField().IsOpen());
	EXPECT_FALSE(world.Browser.GetNameField().IsDrawn()) << "not in the frame that did not show it";
	world.Run(4u);
	world.DrawContent = content;
	world.Run(3u);
	EXPECT_FALSE(world.Browser.GetNameField().IsDrawn()) << "nor once it is closed";
	EXPECT_FALSE(world.Browser.GetNameField().IsOpen());
	EXPECT_TRUE(world.Commands.empty());
}

// The frame that closes it has drawn it, and nothing may take it for one that is there still.
TEST(AssetBrowserTest, ANameFieldIsNotDrawnAnyMoreAsSoonAsItIsClosed)
{
	FRT_TEST_MEMORY_POOL();
	for (const ImGuiKey key : { ImGuiKey_Escape, ImGuiKey_Enter })
	{
		SCOPED_TRACE(ImGui::GetKeyName(key));
		BrowserWorld_T world;
		world.GoTo(kImages);
		world.ClickOn(world.TileAt(kRock2));
		world.Do(BrowserAction_E::Rename);
		world.Type("Mine");
		const ui::NameField_T& field = world.Browser.GetNameField();
		ASSERT_TRUE(field.IsOpen());
		EXPECT_TRUE(field.IsDrawn());
		ImGui::GetIO().AddKeyEvent(key, true);
		for (uint32 frame = 0u; frame < 5u && field.IsOpen(); ++frame)
		{
			world.Run();
		}
		EXPECT_FALSE(field.IsOpen());
		EXPECT_FALSE(field.IsDrawn());
		ImGui::GetIO().AddKeyEvent(key, false);
		world.Run();
	}
}

TEST(AssetBrowserTest, TheFolderThatIsShownIsRenamedWhereItsNameStands)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.bHoldCommands = true;
	for (const bool bNarrow : { false, true })
	{
		world.GoTo("/Project/Models/Old");
		if (bNarrow)
		{
			world.MakeNarrow(480.0f);
		}
		world.ClickRightOn(ImVec2(bNarrow ? 300.0f : 900.0f, 600.0f));
		world.Choose("Rename");
		world.Run(3u);
		ASSERT_TRUE(world.Browser.GetNameField().IsOpen()) << bNarrow;
		EXPECT_TRUE(world.Browser.GetNameField().IsDrawn()) << bNarrow;
		world.Run(30u);
		world.Type(bNarrow ? "Narrow" : "Wide");
		world.Press(ImGuiKey_Enter);
		ASSERT_EQ(world.Commands.size(), bNarrow ? 2u : 1u);
		EXPECT_EQ(world.Commands.back().Items[0].From, "/Project/Models/Old");
		EXPECT_EQ(world.Commands.back().Items[0].To, bNarrow ? "/Project/Models/Narrow" : "/Project/Models/Wide");
	}
}

TEST(AssetBrowserTest, AFolderBeginsAtItsTop)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	SRegistryDelta delta;
	for (uint32 i = 0u; i < 300u; ++i)
	{
		registry_test::AddTexture(delta, FString::Format("/Project/Many/T_{:03}.png", i));
		registry_test::AddTexture(delta, FString::Format("/Project/More/T_{:03}.png", i));
	}
	world.Store.Commit(std::move(delta));
	const auto isSeen = [&] (FStringView Path) { return world.Browser.GetPane().FindItem(world.At(Path)).has_value(); };
	for (const float size : { 5.0f, 3.0f })
	{
		world.State.TileSize = size;
		world.GoTo("/Project/Many");
		const SelectionEntry_D last = world.EntryOf("/Project/Many/T_290.png");
		world.WithHost([&] (const ui::AssetBrowserHost_H& Host) { world.Browser.Show(last, Host); });
		world.Run(5u);
		EXPECT_TRUE(isSeen("/Project/Many/T_290.png")) << size;
		world.GoTo("/Project/More");
		world.Run(3u);
		EXPECT_TRUE(isSeen("/Project/More/T_000.png")) << size;
		// What was found is seen again among all the others.
		world.GoTo("/Project/Many", "T_290");
		world.Run(3u);
		world.GoTo("/Project/Many");
		world.Run(3u);
		EXPECT_TRUE(isSeen("/Project/Many/T_290.png")) << size;
	}
}

TEST(AssetBrowserTest, WhatWasRenamedIsInViewWhereItStandsNow)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	SRegistryDelta delta;
	for (uint32 i = 0u; i < 300u; ++i)
	{
		registry_test::AddTexture(delta, FString::Format("/Project/Many/T_{:03}.png", i));
		delta.FolderUpserts.push_back({ .MountPath = FString::Format("/Project/Folders/F_{:03}", i) });
	}
	world.Store.Commit(std::move(delta));
	world.bHoldCommands = true;
	world.bHoldFiles = true;
	const auto rename = [&] (FStringView Folder, FStringView From, FStringView To)
	{
		world.GoTo(Folder);
		world.Run(30u);
		world.ClickOn(world.TileAt(From));
		world.Do(BrowserAction_E::Rename);
		world.Type("Z_Last");
		world.Press(ImGuiKey_Enter);
		world.Run(200u);   // Git may take its time
		world.Finish();
		world.Run(10u);
		EXPECT_FALSE(world.Browser.GetPane().FindItem(world.At("/Project/Images")));
		world.ReadFiles();
		world.Run(30u);
		EXPECT_TRUE(world.Browser.GetPane().FindItem(world.At(To))) << FString(To).CStr();
		EXPECT_EQ(world.SelectedNames().size(), 1u);
	};
	rename("/Project/Many", "/Project/Many/T_002.png", "/Project/Many/Z_Last.png");
	rename("/Project/Folders", "/Project/Folders/F_002", "/Project/Folders/Z_Last");
	EXPECT_EQ(world.SelectedNames(), (Names_T { "/Project/Folders/Z_Last" }));
}

TEST(AssetBrowserTest, InASmallWindowARefusalTakesThePlaceOfTheCounts)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.GoTo(kImages);
	world.MakeNarrow(200.0f);
	world.ClickOn(world.TileAt(kRock2));
	EXPECT_TRUE(world.Says("4 assets, 1 selected"));
	world.bInspectable = false;
	world.Do(BrowserAction_E::Open);
	ASSERT_FALSE(world.Browser.GetNotice().IsEmpty());
	EXPECT_FALSE(world.Says("4 assets"));
	EXPECT_TRUE(world.Says("Open:"));
	EXPECT_TRUE(world.Says(ui::kClearText));
}

TEST(AssetBrowserTest, AFolderThatIsOpenedSelectsNothing)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.Selection.Select({ world.At(kRock2) });
	world.Run(3u);
	const auto open = [&] (bool bMouse)
	{
		world.GoTo("/Project");
		if (bMouse)
		{
			world.DoubleClickOn(world.TileAt(kModels));
		}
		else
		{
			world.ClickOn(world.TileAt(kModels));
			world.Do(BrowserAction_E::Open);
		}
		world.Run(5u);
		EXPECT_EQ(world.Browser.GetSearch().Folder, kModels);
		EXPECT_EQ(world.SelectedNames(), (Names_T { kModels })) << bMouse;
	};
	open(true);
	open(false);
	// The keyboard is on its first tile, and the next arrow goes on from there.
	world.Press(ImGuiKey_RightArrow);
	EXPECT_EQ(world.SelectedNames(), (Names_T { "Crate" }));
}

// Enter presses the button that has the keyboard, as Space does: the same press runs no command of the browser. Any other key
// presses nothing, and runs its command as ever.
TEST(AssetBrowserTest, AKeyThatPressesAButtonDoesNothingElse)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.GoTo(kModels);
	ImGuiContext& context = *ImGui::GetCurrentContext();
	// The keyboard comes to what stands there, as the arrow keys bring it.
	const auto focus = [&] (ImVec2 Point)
	{
		world.MoveTo(Point);
		const ImGuiID item = context.HoveredId;
		ASSERT_NE(item, 0u);
		ImGui::FocusWindow(context.HoveredWindow);
		ImGui::SetNavID(item, ImGuiNavLayer_Main, 0u, ImRect());
		ImGui::SetNavCursorVisible(true);
		world.MoveTo(ImVec2(world.kNowhere, world.kNowhere));
		ASSERT_EQ(context.NavId, item);
	};
	// A key to which the action is bound: the editor runs it after the frame that saw the key.
	const auto press = [&] (ImGuiKey Key, BrowserAction_E Action)
	{
		world.Opened.clear();
		ImGui::GetIO().AddKeyEvent(Key, true);
		world.Run();
		world.Do(Action);
		ImGui::GetIO().AddKeyEvent(Key, false);
		world.Run(2u);
		return world.Opened;
	};
	const ImVec2 pad = ImGui::GetStyle().WindowPadding;
	const ImVec2 saved(1000.0f - pad.x - 10.0f, pad.y + 10.0f);
	const auto expectPressed = [&] (const char* What)
	{
		EXPECT_EQ(context.OpenPopupStack.Size, 1) << What;   // the menu of [Saved]
		world.Press(ImGuiKey_Escape);
		EXPECT_EQ(context.OpenPopupStack.Size, 0) << What;
	};

	world.ClickOn(world.TileAt("/Project/Models/Old"));
	focus(saved);
	(void)press(ImGuiKey_Enter, BrowserAction_E::Open);
	EXPECT_EQ(world.Browser.GetSearch().Folder, kModels);
	expectPressed("Enter");

	constexpr const char* crate = "/Project/Models/Crate.gltf";
	world.ClickOn(world.TileAt(crate));
	for (const ImGuiKey key : { ImGuiKey_Enter, ImGuiKey_KeypadEnter, ImGuiKey_Space })
	{
		focus(saved);
		EXPECT_EQ(press(key, BrowserAction_E::Open), Names_T {}) << ImGui::GetKeyName(key);
		EXPECT_EQ(world.Browser.GetNotice(), "") << "nor is it refused";
		expectPressed(ImGui::GetKeyName(key));
	}
	focus(saved);
	(void)press(ImGuiKey_Enter, BrowserAction_E::Rename);
	EXPECT_FALSE(world.Browser.GetNameField().IsOpen()) << "whatever Enter is bound to";
	expectPressed("Enter, which renames");
	focus(saved);
	EXPECT_EQ(press(ImGuiKey_F4, BrowserAction_E::Open), (Names_T { "Crate" })) << "F4 presses no button";
	EXPECT_EQ(context.OpenPopupStack.Size, 0);

	const std::optional<ImVec4> tile = world.Browser.GetPane().FindItem(world.At(crate));
	ASSERT_TRUE(tile);
	const float em = ImGui::GetFontSize();
	const uint32 count = world.Browser.GetPane().GetCount();
	focus(ImVec2(tile->z - 0.5f * em, tile->y + (world.State.TileSize + 0.5f) * em));
	EXPECT_EQ(press(ImGuiKey_Enter, BrowserAction_E::Open), Names_T {});
	EXPECT_GT(world.Browser.GetPane().GetCount(), count) << "the arrow shows what is in it";
	focus(world.TileAt(crate));
	EXPECT_EQ(press(ImGuiKey_Enter, BrowserAction_E::Open), (Names_T { "Crate" }));

	world.State.TileSize = 0.0f;
	world.Run(3u);
	const std::optional<ImVec4> first = world.Browser.GetPane().FindItem(world.At("/Project/Models/Old"));
	ASSERT_TRUE(first);
	focus(ImVec2(world.TileAt(crate).x, first->y - 0.7f * em));   // the head of the column
	EXPECT_EQ(press(ImGuiKey_Enter, BrowserAction_E::Open), Names_T {});
	focus(world.TileAt(crate));
	EXPECT_EQ(press(ImGuiKey_Enter, BrowserAction_E::Open), (Names_T { "Crate" }));

	// A click leaves the keyboard where it is seen: on nothing. So Enter presses nothing, and opens.
	focus(saved);
	ImGui::SetNavCursorVisible(false);
	world.Run();
	EXPECT_EQ(press(ImGuiKey_Enter, BrowserAction_E::Open), (Names_T { "Crate" }));
	EXPECT_EQ(context.OpenPopupStack.Size, 0);
}

// Another panel shows something in the browser, which comes to the front with it, or is opened for it.
TEST(AssetBrowserTest, WhatIsShownFromElsewhereGetsTheKeyboard)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	const std::function<void()> content = world.DrawContent;
	bool bOpen = false;
	std::optional<SelectionEntry_D> going;
	world.DrawContent = [&]
	{
		(void)ImGui::Button("elsewhere");
		if (going)
		{
			bOpen = true;
			ImGui::SetNextWindowFocus();
		}
		if (bOpen)
		{
			ImGui::SetNextWindowSize(ImVec2(900.0f, 700.0f));
			if (ImGui::Begin("the browser", nullptr, ImGuiWindowFlags_NoSavedSettings))
			{
				if (going)
				{
					world.WithHost([&] (const ui::AssetBrowserHost_H& Host) { world.Browser.Show(*going, Host); });
					going.reset();
				}
				content();
			}
			ImGui::End();
		}
	};
	const auto show = [&] (FStringView Path)
	{
		ImGui::SetWindowFocus("Панель");
		world.Run(2u);
		ImGui::SetNavCursorVisible(true);
		going = world.At(Path);
		world.Run(5u);
	};
	const auto enter = [&]
	{
		world.Opened.clear();
		ImGui::GetIO().AddKeyEvent(ImGuiKey_Enter, true);
		world.Run();
		world.Do(BrowserAction_E::Open);
		ImGui::GetIO().AddKeyEvent(ImGuiKey_Enter, false);
		world.Run(2u);
		return world.Opened;
	};

	// Opened for it, and with the keyboard on an arrow above when it had it last.
	for (const float size : { 5.0f, 0.0f })
	{
		world.State.TileSize = size;
		bOpen = false;
		world.Run(3u);
		for (const char* const path : { kRock2, "/Project/Models/Crate.gltf#material:Skin", kRock10 })
		{
			show(path);
			const Names_T name { world.NameOf(world.IdOf(path)) };
			EXPECT_EQ(world.SelectedNames(), name);
			EXPECT_TRUE(world.Browser.GetPane().IsItemFocused()) << path << " " << size;
			EXPECT_EQ(enter(), name) << path << " " << size;
			EXPECT_EQ(world.SelectedNames(), name) << "it is still there";
			ImGuiWindow* const window = ImGui::FindWindowByName("the browser");
			ASSERT_NE(window, nullptr);
			ImGui::FocusWindow(window);
			ImGui::SetNavID(window->GetID("##back"), ImGuiNavLayer_Main, 0u, ImRect());
			world.Run();
		}
	}
	// A folder is gone into, and the first thing in it has the keyboard, as when it is opened.
	show(kModels);
	EXPECT_EQ(world.Browser.GetSearch().Folder, kModels);
	EXPECT_TRUE(world.Browser.GetPane().IsItemFocused());
}

// What is shown may be listed some frames later only.
TEST(AssetBrowserTest, WhoeverWentOnElsewhereKeepsTheKeyboard)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	const std::function<void()> content = world.DrawContent;
	world.DrawContent = [&]
	{
		content();
		ImGui::SetNextWindowPos(ImVec2(1000.0f, 0.0f));
		ImGui::Begin("elsewhere", nullptr, ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing);
		(void)ImGui::Button("a button");
		ImGui::End();
	};
	world.Run(2u);
	const auto show = [&] (FStringView Path, const char* Window)
	{
		world.WithHost([&] (const ui::AssetBrowserHost_H& Host) { world.Browser.Show(world.EntryOf(Path), Host); });
		ImGui::SetWindowFocus(Window);
		world.Run(5u);
		EXPECT_EQ(world.SelectedNames(), (Names_T { world.NameOf(world.IdOf(Path)) }));
	};
	show(kRock2, "Панель");
	EXPECT_TRUE(world.Browser.GetPane().IsItemFocused());
	show("/Project/Models/Crate.gltf", "elsewhere");
	EXPECT_FALSE(world.Browser.GetPane().IsItemFocused());
	EXPECT_EQ(ImGui::GetCurrentContext()->NavWindow, ImGui::FindWindowByName("elsewhere"));
}

TEST(AssetBrowserTest, AnArrowNamesTheKeyThatIsBoundToIt)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.GoTo(kModels);
	const ImGuiStyle& style = ImGui::GetStyle();
	const float size = ImGui::GetFrameHeight();
	const auto expectTip = [&] (uint32 Arrow, const char* Text)
	{
		const float x = style.WindowPadding.x + static_cast<float>(Arrow) * (size + style.ItemInnerSpacing.x);
		world.MoveTo(ImVec2(x + 0.5f * size, style.WindowPadding.y + 0.5f * size));
		world.Run(30u);
		const FString text = world.Read();
		EXPECT_TRUE(text.View().Contains(Text)) << text.CStr();
		EXPECT_FALSE(text.View().Contains(FString::Format("{} (", Text))) << text.CStr();
	};
	expectTip(0u, "Back");
	expectTip(1u, "Forward");
	expectTip(2u, "To the folder above");
	world.BackKeys = "Ctrl+Left";
	world.UpKeys = "Home";
	expectTip(0u, "Back (Ctrl+Left)");
	expectTip(1u, "Forward");
	expectTip(2u, "To the folder above (Home)");
}

TEST(AssetBrowserTest, AKeyThatDoesNothingSaysWhy)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.GoTo(kModels);
	world.MoveTo(ImVec2(900.0f, 600.0f));
	world.Do(BrowserAction_E::Delete);
	EXPECT_EQ(world.Browser.GetNotice(), "Delete: nothing is selected here");
	world.Run(1000u);
	EXPECT_EQ(world.Browser.GetNotice(), "Delete: nothing is selected here") << "it is true still";
	world.Selection.Select({ world.At(kRock2) });
	world.Run(3u);
	EXPECT_EQ(world.Browser.GetNotice(), "") << "something is selected";
	world.Do(BrowserAction_E::Rename);
	EXPECT_EQ(world.Browser.GetNotice(), "Rename: what is selected is not shown here");
	world.ClickOn(world.TileAt("/Project/Models/Old"));
	EXPECT_EQ(world.Browser.GetNotice(), "") << "and it is shown";
	world.Do(BrowserAction_E::CopyCppReference);
	EXPECT_EQ(world.Browser.GetNotice(), "Copy C++ reference (with GUID): not for what is selected");
	EXPECT_TRUE(world.Commands.empty());
	EXPECT_TRUE(world.Clipboard.IsEmpty());
}

TEST(AssetBrowserTest, TheMenuOfAFolderNamesIt)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.GoTo(kImages);
	// The name, and a line below it.
	const auto isMenuOf = [&] (FStringView Name)
	{
		FString said = world.Read();
		said.RemoveAll('\r');
		return said.View().Contains(FString::Format("{}\n---", Name));
	};
	EXPECT_FALSE(isMenuOf("Models"));
	world.ClickRightOn(world.RowAt(kModels));
	EXPECT_TRUE(isMenuOf("Models")) << world.Read().CStr();
	world.Press(ImGuiKey_Escape);
	world.ClickRightOn(world.RowAt("/Project"));
	EXPECT_TRUE(isMenuOf("/Project")) << world.Read().CStr();
	world.Press(ImGuiKey_Escape);
	world.ClickRightOn(ImVec2(900.0f, 600.0f));   // beside the tiles: the folder that is open
	EXPECT_TRUE(isMenuOf("Images")) << world.Read().CStr();
}

TEST(AssetBrowserTest, WhereNothingCanBeWrittenItSaysWhatHelps)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	SRegistryDelta delta;
	registry_test::AddTexture(delta, "/Engine/White.png");
	world.Store.Commit(std::move(delta));
	world.GoTo("/Engine");
	world.ClickOn(world.TileAt("/Engine/White.png"));
	world.Do(BrowserAction_E::Delete);
	EXPECT_EQ(world.Browser.GetNotice(), "Delete: /Engine is read-only");
	world.EngineHint = "File > Edit engine content allows it";
	world.Do(BrowserAction_E::Delete);
	EXPECT_EQ(world.Browser.GetNotice(), "Delete: /Engine is read-only. File > Edit engine content allows it");
	world.EngineHint.Clear();
	world.WhyReadOnly = "another editor has it open (Editor, process 22308)";
	world.Do(BrowserAction_E::Delete);
	EXPECT_EQ(
		world.Browser.GetNotice(), "Delete: /Engine is read-only: another editor has it open (Editor, process 22308)");
	// The "(ro)" of the tree says it too, wherever in the row that stands.
	world.WhyReadOnly = "it is another project's";
	const std::optional<ImVec4> row = world.Browser.GetTree().FindRow("/Engine");
	ASSERT_TRUE(row);
	uint32 said = 0u;
	for (float x = row->x; x < row->z; x += 8.0f)
	{
		world.MoveTo(ImVec2(x, (row->y + row->w) * 0.5f));
		world.Wait();
		said += world.Says("/Engine is read-only: it is another project's") ? 1u : 0u;
	}
	EXPECT_NE(said, 0u);
}

TEST(AssetBrowserTest, AnEmptyFolderOffersWhatAFullOneDoes)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	SRegistryDelta delta;
	delta.FolderUpserts.push_back({ .MountPath = "/Project/Empty" });
	world.Store.Commit(std::move(delta));
	world.GoTo("/Project/Empty");
	const FString text = world.Read();
	EXPECT_TRUE(text.View().Contains("[ Import... ] .")) << text.CStr();
	world.PressButton("Create", "##assets");
	world.Choose("New folder");
	EXPECT_TRUE(world.Browser.GetNameField().IsOpen());
	EXPECT_TRUE(world.Browser.GetNameField().GetEdit()->bFolder);
}

TEST(AssetBrowserTest, ATypeIsChosenWithEnter)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.GoTo("/Project/Data");
	world.PressButton("+ Create");
	world.Choose("Data asset...");
	world.Run(3u);
	world.Type("nothing is called so");
	world.Press(ImGuiKey_Enter);
	EXPECT_FALSE(world.Browser.GetNameField().IsOpen());
	world.Press(ImGuiKey_A, ImGuiMod_Ctrl);
	world.Type("ingtest.weap");
	world.Press(ImGuiKey_Enter);
	ASSERT_TRUE(world.Browser.GetNameField().IsOpen());
	EXPECT_EQ(world.Browser.GetNameField().GetEdit()->DocumentType, "BrowsingTest.Weapon");
}

TEST(AssetBrowserTest, TheWayMayBeTypedWithoutItsFirstSlash)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	const auto type = [&] (const char* Path)
	{
		world.ClickOn(ImVec2(330.0f, 18.0f));
		world.Type(Path);
		world.Press(ImGuiKey_Enter);
		world.Run(3u);
	};
	type("Project/Models");
	EXPECT_EQ(world.Browser.GetSearch().Folder, kModels);
	type("project/images/rock2.png");
	EXPECT_EQ(world.Browser.GetSearch().Folder, kImages);
	EXPECT_EQ(world.SelectedNames(), (Names_T { "Rock2" }));
}

TEST(AssetBrowserTest, AWalkThroughTheTreeIsOnePlaceToGoBackTo)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.GoTo("/Project/Models/Old");
	world.ClickOn(world.RowAt("/Project"));
	for (uint32 i = 0u; i < 3u; ++i)
	{
		world.Press(ImGuiKey_DownArrow);
	}
	EXPECT_EQ(world.Browser.GetSearch().Folder, kModels);
	const auto back = [&]
	{
		world.WithHost([&] (const ui::AssetBrowserHost_H& Host) { world.Browser.GoBack(Host); });
		world.Run(3u);
		return world.Browser.GetSearch().Folder;
	};
	EXPECT_EQ(back(), "/Project") << "where the walk began";
	EXPECT_EQ(back(), "/Project/Models/Old");
}

TEST(AssetBrowserTest, AnOpenMenuKeepsWhatItWasOpenedFor)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.GoTo(kImages);
	world.ClickRightOn(world.TileAt(kRock2));
	EXPECT_EQ(world.SelectedNames(), (Names_T { "Rock2" }));
	world.Selection.Select({ world.At(kRock10) });   // a command, an undo, another panel
	world.Run(3u);
	world.bHoldCommands = true;
	world.Choose("Duplicate");
	ASSERT_EQ(world.Commands.size(), 1u);
	EXPECT_EQ(world.Commands[0].Items[0].Asset, world.IdOf(kRock2));
	// What it was opened for is gone.
	world.ClickRightOn(world.TileAt(kRock2));
	SRegistryDelta delta;
	delta.FileRemoves.push_back(kRock2);
	world.Store.Commit(std::move(delta));
	world.Run(3u);
	EXPECT_TRUE(ImGui::GetCurrentContext()->OpenPopupStack.empty());
}

TEST(AssetBrowserTest, WhatIsRememberedIsOfTheFoldersThatAreThere)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.bScanning = true;
	world.State.ExpandedFolders = { "/Project", "/Project/Gone", kModels };
	world.GoTo("/Project/Models/Gone/Deeper");
	EXPECT_EQ(world.Browser.GetSearch().Folder, "/Project/Models/Gone/Deeper") << "it may still be found";
	world.bScanning = false;   // and no commit comes with that
	world.Run(3u);
	EXPECT_EQ(world.Browser.GetSearch().Folder, kModels);

	// A new start.
	ui::AssetBrowser_T browser(nullptr, nullptr);
	EditorAssetState_D& state = world.State;
	state.ExpandedFolders = { "/Project", "/Project/Gone", kModels };
	world.DrawContent = [&] { world.WithHost([&] (const ui::AssetBrowserHost_H& Host) { browser.Draw(Host); }); };
	world.bScanning = true;
	world.Run(3u);
	EXPECT_EQ(state.ExpandedFolders.size(), 3u);
	world.bScanning = false;
	world.Run(3u);
	EXPECT_EQ(state.ExpandedFolders, (Names_T { "/Project", kModels }));

	// Above all mounts is a place too.
	world.WithHost([&] (const ui::AssetBrowserHost_H& Host) { browser.GoTo({}, {}, Host); });
	world.Run(3u);
	const EditorAssetStateText_D read = ParseEditorAssetState(EmitEditorAssetState(state));
	EXPECT_TRUE(read.Problem.IsEmpty()) << read.Problem.CStr();
	state = read.State;
	ui::AssetBrowser_T next(nullptr, nullptr);
	world.DrawContent = [&] { world.WithHost([&] (const ui::AssetBrowserHost_H& Host) { next.Draw(Host); }); };
	world.Run(3u);
	EXPECT_EQ(next.GetSearch().Folder, "");
}

TEST(AssetBrowserTest, AFrameAsksForNoMoreCommandsThanAreRemembered)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.Run(3u);
	uint32 asked = 0u;
	world.DrawContent = [&]
	{
		world.WithHost([&] (const ui::AssetBrowserHost_H& Host)
		{
			ui::AssetBrowserHost_H host = Host;
			host.GetCommandOutcome = [&] (uint64)   // knows every ticket, and has an end only for this test
			{
				return AssetCommandOutcome_D {
					.State = ++asked > 100'000u ? AssetCommandState_E::Forgotten : AssetCommandState_E::Applied
				};
			};
			world.Browser.Draw(host);
		});
	};
	world.Run(1u);
	EXPECT_GT(asked, 0u);
	EXPECT_LE(asked, 2u * kMaxOutcomes);
}

TEST(AssetBrowserTest, TheWayToAFolderThatIsGoneEndsAtTheNearestOne)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.GoTo(kImages);
	world.GoTo("/Project/Models/Gone/Deeper");
	EXPECT_EQ(world.Browser.GetSearch().Folder, kModels);
	world.WithHost([&] (const ui::AssetBrowserHost_H& Host) { world.Browser.GoBack(Host); });
	world.Run(3u);
	EXPECT_EQ(world.Browser.GetSearch().Folder, kImages) << "no place was made of the one that is gone";
}

TEST(AssetBrowserTest, AFolderWithAnOldNameIsAnotherFolder)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.GoTo(kModels);
	world.ClickOn(world.TileAt("/Project/Models/Old"));
	world.Do(BrowserAction_E::Rename);
	world.Type("Kept");
	world.Press(ImGuiKey_Enter);
	world.Run(30u);
	EXPECT_EQ(world.SelectedNames(), (Names_T { "/Project/Models/Kept" }));
	world.Do(BrowserAction_E::NewFolder);
	world.Type("Old");
	world.Press(ImGuiKey_Enter);
	world.Run(30u);
	EXPECT_EQ(world.SelectedNames(), (Names_T { "/Project/Models/Old" })) << "it is new, whatever had its name before";

	// The first one goes, outside the editor: nothing says that the other one is it.
	world.ClickOn(world.TileAt("/Project/Models/Kept"));
	SRegistryDelta gone;
	gone.FileRemoves.push_back("/Project/Models/Kept/M_Rust.frt");
	gone.FolderRemoves.push_back("/Project/Models/Kept");
	world.Store.Commit(std::move(gone));
	world.Run(3u);
	EXPECT_EQ(world.SelectedNames(), (Names_T { "/Project/Models/Kept" })) << "it may come back at once";
	world.Run(200u);
	EXPECT_EQ(world.SelectedNames(), Names_T {});
}

TEST(AssetBrowserTest, AMoveThatWasCancelledOrRefusedLeadsNowhere)
{
	FRT_TEST_MEMORY_POOL();
	for (const bool bRefused : { false, true })
	{
		BrowserWorld_T world;
		world.GoTo(kModels);
		world.bCancelDialogs = !bRefused;
		world.bHoldCommands = true;
		world.DragTo(world.TileAt("/Project/Models/Old"), world.RowAt("/Project/Data"));
		if (bRefused)
		{
			ASSERT_EQ(world.Commands.size(), 1u);
			world.Finish(true);
			world.Run(3u);
		}
		world.bCancelDialogs = false;
		world.bHoldCommands = false;
		world.Wait();
		ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, true);
		world.DragTo(world.TileAt("/Project/Models/Old"), world.RowAt("/Project/Data"));
		ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, false);
		world.Run(30u);
		ASSERT_TRUE(world.View().FindFolder("/Project/Data/Old"));
		world.GoTo("/Project/Models/Old");
		SRegistryDelta gone;
		gone.FileRemoves.push_back("/Project/Models/Old/M_Rust.frt");
		gone.FolderRemoves.push_back("/Project/Models/Old");
		world.Store.Commit(std::move(gone));
		world.Run(3u);
		EXPECT_EQ(world.Browser.GetSearch().Folder, kModels) << "not into the copy: " << bRefused;
	}
}

TEST(AssetBrowserTest, AFolderWithoutAnAssetIsFollowedWhoeverMovesIt)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	SRegistryDelta delta;
	delta.FolderUpserts.push_back({ .MountPath = "/Project/Empty" });
	world.Store.Commit(std::move(delta));
	world.GoTo("/Project/Empty");
	const auto move = [&] (const char* From, const char* To)
	{
		SAssetCommand command;
		command.Kind = AssetCommandKind_E::Move;
		command.Items.push_back({ .From = From, .To = To });
		world.Take(std::move(command));
	};
	move("/Project/Empty", "/Project/Data/Empty");
	world.Run(3u);
	EXPECT_EQ(world.Browser.GetSearch().Folder, "/Project/Data/Empty");
	// While another tab is in front, too.
	const std::function<void()> content = std::exchange(world.DrawContent, [] {});
	move("/Project/Data/Empty", "/Project/Images/Empty");
	world.Run(5u);
	world.DrawContent = content;
	world.Run(3u);
	EXPECT_EQ(world.Browser.GetSearch().Folder, "/Project/Images/Empty");
}

TEST(AssetBrowserTest, AboveTheMountsAWrongSearchSaysSoAndIsForgotten)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	const auto isWrong = [&] { return !world.Browser.GetPane().GetError().IsEmpty(); };
	world.GoTo("");
	EXPECT_FALSE(isWrong());
	world.Browser.FocusSearch();
	world.Run(3u);
	world.Type("type:Mat");
	EXPECT_TRUE(isWrong()) << "nobody knows such a type";
	EXPECT_EQ(world.Listed(), (Names_T { "/Project", "/Engine" })) << "what is shown stays";
	world.Type("erial");
	EXPECT_FALSE(isWrong());
	EXPECT_EQ(world.Listed(), (Names_T { "M_Rust" }));
	world.Type("s");
	EXPECT_TRUE(isWrong());
	world.Press(ImGuiKey_Escape);
	EXPECT_TRUE(world.Browser.GetSearch().IsPlain());
	EXPECT_FALSE(isWrong()) << "nothing is searched any more";
	world.GoTo(kImages, "type:Nothing");
	EXPECT_TRUE(isWrong());
	world.GoTo("");
	EXPECT_FALSE(isWrong());
}

TEST(AssetBrowserTest, WhatIsSelectedWhileAFolderMovesStaysSelected)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.GoTo(kModels);
	world.ClickOn(world.TileAt("/Project/Models/Old"));
	const std::function<void()> content = world.DrawContent;
	// Another panel shows its asset in the frame in which the browser hears of the move.
	world.DrawContent = [&]
	{
		world.WithHost([&] (const ui::AssetBrowserHost_H& Host) { world.Browser.Show(world.EntryOf(kRock2), Host); });
		content();
	};
	SAssetCommand move;
	move.Kind = AssetCommandKind_E::Move;
	move.Items.push_back({ .From = "/Project/Models/Old", .To = "/Project/Data/Old" });
	world.Take(std::move(move));
	world.Run();
	world.DrawContent = content;
	world.Run(30u);
	EXPECT_EQ(world.Browser.GetSearch().Folder, kImages);
	EXPECT_EQ(world.SelectedNames(), (Names_T { "Rock2" }));
}

TEST(AssetBrowserTest, WhatWasWaitedForWhenTheBrowserWasHiddenIsNotSelected)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	world.GoTo(kModels);
	world.bHoldFiles = true;
	world.Take(MakeCreateCommand("/Project/Models/M_New.frt", "frt.Material"));
	world.Run(2u);   // it has ended, and its file is not in the registry yet
	const std::function<void()> content = std::exchange(world.DrawContent, [] {});
	world.ReadFiles();
	world.Selection.Select({ world.At("/Project/Models/Crate.gltf") });
	world.Run(5u);
	world.DrawContent = content;
	world.Run(30u);
	EXPECT_EQ(world.SelectedNames(), (Names_T { "Crate" })) << "someone works with it by now";
}

TEST(AssetBrowserTest, ANameFieldStaysWhereItIsUntilTheTreeKnowsTheNewPath)
{
	FRT_TEST_MEMORY_POOL();
	enum class Place_E : uint8
	{
		Row,        // of the folder that moves
		RowBelow,   // of one in it
		Tile,       // of one in it
	};
	for (const Place_E place : { Place_E::Row, Place_E::RowBelow, Place_E::Tile })
	{
		const int number = static_cast<int>(place);
		HeldPool_T held;
		BrowserWorld_T world(&held.Pool);
		const auto waitForRow = [&] (const char* Folder)
		{
			return held.Pool.PumpUntil([&]
			{
				world.Run();
				return world.Browser.GetTree().FindRow(Folder).has_value();
			}, 10.0);
		};
		ASSERT_TRUE(waitForRow(kModels));
		world.GoTo(place == Place_E::RowBelow ? "/Project/Models/Old" : kModels);
		if (place == Place_E::Tile)
		{
			world.Run(30u);
			world.ClickOn(world.TileAt("/Project/Models/Old"));
		}
		else
		{
			world.ClickOn(world.RowAt(place == Place_E::Row ? kModels : "/Project/Models/Old"));
		}
		world.Do(BrowserAction_E::Rename);
		ASSERT_TRUE(world.Browser.GetNameField().IsOpen()) << number;
		EXPECT_EQ(world.Browser.GetNameField().GetEdit()->bInTree, place != Place_E::Tile);
		world.Type("Mi");

		// All of the move comes in one commit, and the tree is made while more is typed.
		held.Hold();
		SAssetCommand move;
		move.Kind = AssetCommandKind_E::Move;
		move.Items.push_back({ .From = kModels, .To = "/Project/Things" });
		world.Take(std::move(move));
		world.Run(3u);
		world.Type("ne");
		world.Run(3u);
		ASSERT_TRUE(world.Browser.GetNameField().IsOpen()) << number;
		EXPECT_TRUE(world.Browser.GetNameField().IsDrawn()) << number;
		EXPECT_EQ(world.Browser.GetNameField().GetEdit()->Stem, "Mine") << number;
		held.Release();
		ASSERT_TRUE(waitForRow("/Project/Things"));
		world.Run(5u);
		ASSERT_TRUE(world.Browser.GetNameField().IsOpen()) << number;
		EXPECT_TRUE(world.Browser.GetNameField().IsDrawn()) << number;
		EXPECT_FALSE(world.Browser.GetTree().FindRow(kModels));
		world.Press(ImGuiKey_Enter);
		ASSERT_EQ(world.Commands.size(), 2u) << number;
		EXPECT_EQ(world.Commands[1].Items[0].From, place == Place_E::Row ? "/Project/Things" : "/Project/Things/Old");
		EXPECT_EQ(world.Commands[1].Items[0].To, place == Place_E::Row ? "/Project/Mine" : "/Project/Things/Mine");
		world.Browser.ShutDown();
	}
}

TEST(AssetBrowserTest, FilesThatArePickedGoWhereTheirFolderIsByThen)
{
	FRT_TEST_MEMORY_POOL();
	BrowserWorld_T world;
	const std::vector<std::filesystem::path> files = { "D:/Bark.png" };
	const auto answer = [&]
	{
		world.WithHost([&] (const ui::AssetBrowserHost_H& Host) { world.Browser.TakePickedFiles(files, Host); });
	};
	// Somebody goes elsewhere while the dialog is open, and the folder gets another name: by a command, and outside.
	for (const bool bCommand : { true, false })
	{
		const FString from = bCommand ? "/Project/Models/Old" : "/Project/Models/Kept";
		const FString to = bCommand ? "/Project/Models/Kept" : "/Project/Models/Rusty";
		world.GoTo(from);
		world.Do(BrowserAction_E::Import);
		EXPECT_EQ(world.PickedFor, from);
		world.GoTo(kImages);
		if (bCommand)
		{
			SAssetCommand command;
			command.Kind = AssetCommandKind_E::Move;
			command.Items.push_back({ .From = from, .To = to });
			world.Take(std::move(command));
		}
		else
		{
			world.Rename(from + "/M_Rust.frt", to + "/M_Rust.frt");
			SRegistryDelta delta;
			delta.FolderRemoves.push_back(from);
			world.Store.Commit(std::move(delta));
		}
		world.Run(3u);
		answer();
		ASSERT_FALSE(world.Commands.empty());
		EXPECT_EQ(world.Commands.back().Kind, AssetCommandKind_E::Import) << world.Browser.GetNotice().CStr();
		EXPECT_EQ(world.Commands.back().Items[0].To, to + "/Bark.png");
		EXPECT_TRUE(world.View().FindByPath(to + "/Bark.png"));
	}
	// The answer is taken once.
	const size_t count = world.Commands.size();
	answer();
	EXPECT_EQ(world.Commands.size(), count);
}

TEST(AssetBrowserTest, ASearchForATypeCountsOnceItsModuleIsLoaded)
{
	FRT_TEST_MEMORY_POOL();
	jobs::CWorkerPool pool({ .ThreadCount = 1u });
	BrowserWorld_T world(&pool);
	world.GoTo("/Project/Data", "type:BrowserTest.Shield");
	EXPECT_FALSE(world.Browser.GetPane().GetError().IsEmpty());
	EXPECT_EQ(world.Listed(), Names_T {});
	// Nothing in the project has the type yet, so the registry has nothing to say about it.
	const test::CScopedTestTypes types({ test::TypeDescOf<test::browser::Shield_D>() }, "Core-Test.Shields");
	ASSERT_TRUE(types.IsRegistered());
	(void)pool.BumpEpoch();   // as the barrier does, behind which the module was replaced
	world.Run(3u);
	EXPECT_EQ(world.Browser.GetPane().GetError(), "");
}
#endif
