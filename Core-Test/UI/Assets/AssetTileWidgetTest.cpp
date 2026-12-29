// How assets are drawn, selected and dragged (UI/Assets/AssetTileWidget.h), without a device. Invariants:
// - a pane that opens selects nothing, and neither does a press: its release does, and from the next frame on: what is being typed elsewhere arrives first;
// - a drag of an asset that is not selected takes it alone and changes no selection, one of a selected asset takes them all;
// - what is selected and not shown in the pane goes along with no drag;
// - a place that refuses gets nothing;
// - a line of the pane's menu can be chosen by the mouse where it lies over the pane, and the selection stays;
// - a range by Shift begins at the asset that was clicked, never at another one that stands in its place now;
// - every tile of a grid is as large as the others, and a text that is too long loses its middle.
#include "UI/Assets/WidgetTestWorld.h"

#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)
#include <unordered_map>

#include "TestCommon.h"

#include "Assets/Browsing/AssetTile.h"
#include "UI/Assets/AssetTileWidget.h"
#include "UI/ImGuiString.h"

using namespace frt;
using namespace frt::assets;


namespace
{
using Names_T = std::vector<FString>;


// The images of the project as tiles, a field for a value of the one that has the focus, and a place to drop on.
struct TileWorld_T : test::WidgetTestWorld_T
{
	TileWorld_T ()
	{
		for (const char* const image : { "Rock2", "Rock10", "Дерево", "Цегла" })
		{
			Tiles.push_back(MakeAssetTile(View(), Find(FString::Format("/Project/Images/{}.png", image))));
		}
		Tiles.push_back(MakeAssetTile(View(), Find("/Project/Models/Crate.gltf")));
		Tiles.push_back(MakeFolderTile(View(), "/Project/Models"));
		DrawContent = [this] { DrawAll(); };
	}

	// The window opens. bInItself: the tiles stand in it and not in a window of their own, so it opens with the keyboard on
	// the first one.
	void Open (bool bInItself = false)
	{
		bOwnWindow = !bInItself;
		Run(3u);
	}

	void DrawAll ()
	{
		Marked.clear();
		if (bFieldFirst)
		{
			DrawField();
		}
		if (bOwnWindow)
		{
			ImGui::BeginChild("tiles", ImVec2(0.0f, 420.0f));
		}
		Scope.Begin(
			Selection, static_cast<uint32>(Tiles.size()), [this] (uint32 Index) { return Tiles[Index].Entry; }, true);
		for (uint32 i = 0u; i < Tiles.size(); ++i)
		{
			if (i % 4u != 0u)
			{
				ImGui::SameLine();
			}
			ui::AssetTileLook_D look;
			look.VersionControl = "Git";
			look.bSelected = Scope.BeginItem(i);
			(void)ui::DrawAssetTile(Tiles[i], look);
			Note(Tiles[i].Name);
			if (look.bSelected)
			{
				Marked.push_back(Tiles[i].Name);
			}
			ui::AssetDrag_D drag;
			drag.Tile = &Tiles[i];
			if (bHidesRock10)
			{
				drag.KeepShown = [this] (std::vector<SelectionEntry_D>& Entries)
				{
					std::erase(Entries, Tiles[1].Entry);
				};
			}
			ui::DragAsset(Tiles[i].Entry, Tiles[i].Name, &Selection, drag);
			Scope.EndItem();
		}
		Scope.End();
		if (DrawInside)
		{
			DrawInside();
		}
		if (bOwnWindow)
		{
			ImGui::EndChild();
		}

		if (!bFieldFirst)
		{
			DrawField();
		}
		ImGui::Button("target", ImVec2(200.0f, 40.0f));
		Note("target");
		if (ui::AcceptAssets([this] (const std::vector<SelectionEntry_D>&) { return Offer; }))
		{
			for (const SelectionEntry_D& entry : *ui::GetDraggedAssets())
			{
				Dropped.push_back(NameOf(entry.Asset));
			}
		}
	}

	// As an inspector has it: of the asset with the focus, and each asset's field has an id of its own.
	void DrawField ()
	{
		if (const SelectionEntry_D* const focused = Selection.GetFocused())
		{
			const FString name = NameOf(focused->Asset);
			ImGui::PushID(name.CStr());
			FString text = Values[name];
			(void)ui::InputText("##value", text);
			if (ImGui::IsItemDeactivatedAfterEdit())
			{
				Values[name] = text;
			}
			Note("value");
			ImGui::PopID();
		}
	}

	std::vector<AssetTile_D> Tiles;
	ui::AssetSelectionScope_T Scope;
	std::function<void()> DrawInside;   // in the window of the tiles, after them
	std::unordered_map<FString, FString, NameHasher_T> Values;
	ui::AssetDropOffer_D Offer { "Take them", {} };
	Names_T Dropped;
	Names_T Marked;   // drawn as selected, in the last frame
	bool bOwnWindow = true;
	bool bFieldFirst = false;    // the field is drawn before the tiles
	bool bHidesRock10 = false;   // the pane counts it as not shown
};
}


TEST(AssetTileWidgetTest, TheReleaseSelectsAndTheKeysAddToWhatIsSelected)
{
	FRT_TEST_MEMORY_POOL();
	TileWorld_T world;
	world.Open();
	world.MoveTo("Rock10");
	world.Hold(true);
	world.Run(3u);
	EXPECT_EQ(world.SelectedNames(), Names_T {}) << "it may become a drag";
	world.Hold(false);
	EXPECT_EQ(world.SelectedNames(), Names_T {}) << "not in the middle of a frame";
	world.Run();
	EXPECT_EQ(world.SelectedNames(), (Names_T { "Rock10" }));
	world.Wait();

	ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, true);
	world.Click("Цегла");
	EXPECT_EQ(world.SelectedNames(), (Names_T { "Rock10", "Цегла" }));
	EXPECT_EQ(world.NameOf(world.Selection.GetFocused()->Asset), "Цегла");
	world.Wait();
	world.Click("Rock10");
	EXPECT_EQ(world.SelectedNames(), (Names_T { "Цегла" }));
	ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, false);
	world.Wait();

	world.Click("Rock2");
	world.Wait();
	ImGui::GetIO().AddKeyEvent(ImGuiMod_Shift, true);
	world.Click("Дерево");
	ImGui::GetIO().AddKeyEvent(ImGuiMod_Shift, false);
	EXPECT_EQ(world.SelectedNames(), (Names_T { "Rock2", "Rock10", "Дерево" }));
	EXPECT_EQ(world.NameOf(world.Selection.GetFocused()->Asset), "Дерево");
	world.Press(ImGuiKey_A, ImGuiMod_Ctrl);
	EXPECT_EQ(world.SelectedNames().size(), world.Tiles.size());
	EXPECT_EQ(world.SelectedNames().back(), "/Project/Models") << "a folder is selected as an asset is";
	world.Press(ImGuiKey_Escape);
	EXPECT_EQ(world.SelectedNames(), Names_T {});

	world.Wait();
	world.Click("Rock2");
	world.Press(ImGuiKey_RightArrow);
	EXPECT_EQ(world.SelectedNames(), (Names_T { "Rock10" })) << "the arrows select";
	const ImRect last = world.PlaceOf("Models");
	world.Click(ImVec2(last.Max.x + 40.0f, last.GetCenter().y));
	EXPECT_EQ(world.SelectedNames(), Names_T {}) << "a click beside the tiles";
}

TEST(AssetTileWidgetTest, ATileIsMarkedWhenAFieldOfItsAssetIsSelected)
{
	FRT_TEST_MEMORY_POOL();
	TileWorld_T world;
	world.Open();
	world.Selection.Select({ { world.Tiles[1].Entry.Asset, "albedo.texture" } });   // as the inspector does
	world.Run(2u);
	EXPECT_EQ(world.Marked, (Names_T { "Rock10" }));
	EXPECT_EQ(world.Selection.GetFocused()->Path, "albedo.texture") << "nobody has chosen anything here";
	ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, true);
	world.Click("Цегла");
	EXPECT_EQ(world.SelectedNames(), (Names_T { "Rock10", "Цегла" })) << "it is not lost";
	world.Wait();
	world.Click("Rock10");
	ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, false);
	EXPECT_EQ(world.SelectedNames(), (Names_T { "Цегла" }));
	EXPECT_EQ(world.Marked, (Names_T { "Цегла" }));
}

TEST(AssetTileWidgetTest, APaneThatOpensWithTheKeyboardSelectsNothingYet)
{
	FRT_TEST_MEMORY_POOL();
	TileWorld_T world;
	world.Open(true);
	EXPECT_NE(ImGui::GetCurrentContext()->NavId, 0u) << "the keyboard is on its first tile";
	EXPECT_EQ(world.SelectedNames(), Names_T {}) << "where nobody has put it";
	world.Press(ImGuiKey_RightArrow);
	EXPECT_EQ(world.SelectedNames(), (Names_T { "Rock10" })) << "the arrows select";
}

TEST(AssetTileWidgetTest, AValueThatIsBeingTypedArrivesBeforeAnotherTileIsSelected)
{
	FRT_TEST_MEMORY_POOL();
	TileWorld_T world;
	world.Open();
	world.Click("Rock2");
	ASSERT_EQ(world.SelectedNames(), (Names_T { "Rock2" }));
	world.Click("value");
	world.Type("сорок два");
	EXPECT_EQ(world.Values["Rock2"], "") << "it is typed, not given";
	world.Click("Цегла");
	EXPECT_EQ(world.SelectedNames(), (Names_T { "Цегла" }));
	EXPECT_EQ(world.Values["Rock2"], "сорок два");
	EXPECT_EQ(world.Values["Цегла"], "");
}

TEST(AssetTileWidgetTest, ARightClickOnAnotherTileLosesNothingThatIsBeingTyped)
{
	FRT_TEST_MEMORY_POOL();
	// The press itself selects. A field that is drawn before the tiles notices only in the next frame that it was left.
	for (const bool bFieldFirst : { false, true })
	{
		TileWorld_T world;
		world.bFieldFirst = bFieldFirst;
		world.Open();
		world.Click("Rock2");
		world.Click("value");
		world.Type("сорок два");
		world.ClickRight("Цегла");
		EXPECT_EQ(world.SelectedNames(), (Names_T { "Цегла" })) << bFieldFirst;
		EXPECT_EQ(world.Values["Rock2"], "сорок два") << bFieldFirst;
		EXPECT_EQ(world.Values["Цегла"], "") << bFieldFirst;
	}
}

TEST(AssetTileWidgetTest, ASignSaysNothingThroughWhatIsOverIt)
{
	FRT_TEST_MEMORY_POOL();
	TileWorld_T world;
	world.Tiles[0].Badges.push_back({ AssetBadge_E::Failed, ESeverity::Error, "Failed: no picture" });
	bool bMenu = false;
	world.DrawContent = [&]
	{
		world.DrawAll();
		if (bMenu && !ImGui::IsPopupOpen("menu"))
		{
			ImGui::OpenPopup("menu");
		}
		if (ImGui::BeginPopup("menu"))
		{
			ImGui::MenuItem("Rename");
			ImGui::EndPopup();
		}
	};
	world.Open();
	const auto isSaid = []
	{
		return std::ranges::any_of(ImGui::GetCurrentContext()->Windows, [] (const ImGuiWindow* Window)
		{
			return Window->Active && !Window->Hidden && (Window->Flags & ImGuiWindowFlags_Tooltip) != 0;
		});
	};
	const ImVec2 corner = world.PlaceOf("Rock2").Min;
	world.MoveTo(ImVec2(corner.x + 9.0f, corner.y + 9.0f));
	world.Run(3u);
	EXPECT_TRUE(isSaid());
	bMenu = true;
	world.Run(5u);
	EXPECT_FALSE(isSaid());
}

TEST(AssetTileWidgetTest, TheSignOfProblemsIsThatOfTheWorstOne)
{
	const auto glyphOf = [] (ESeverity Severity)
	{
		return FStringView(ui::GetBadgeGlyph({ AssetBadge_E::Problems, Severity, {} }).Text);
	};
	EXPECT_EQ(glyphOf(ESeverity::Error), ui::kErrorGlyph.Text);
	EXPECT_EQ(glyphOf(ESeverity::Warning), ui::kProblemsGlyph.Text);
	EXPECT_EQ(glyphOf(ESeverity::Info), ui::kInfoGlyph.Text) << "the one that the problems panel has for it";
}

TEST(AssetTileWidgetTest, ATileSaysWhatItsSignsMeanWhereverTheMouseIsOnIt)
{
	FRT_TEST_MEMORY_POOL();
	TileWorld_T world;
	world.Tiles[0].Vcs = EVcsState::Untracked;
	world.Tiles[0].Badges = {
		{
			AssetBadge_E::Problems, ESeverity::Error, "2 problems\nREF006 старе\nREF001 нічого немає",
			"REF001 нічого немає"
		},
		{ AssetBadge_E::Unsaved, ESeverity::Error, "Unsaved changes" }
	};
	world.Tiles[1].Badges = { { AssetBadge_E::Unsaved, ESeverity::Error, "Unsaved changes" } };
	world.Open();
	const auto readAt = [&] (ImVec2 Place)
	{
		world.MoveTo(Place);
		world.Wait();
		return world.Read();
	};
	const auto count = [] (const FString& Text, FStringView Part)
	{
		uint32 found = 0u;
		for (uint32 at = Text.Find(Part); at != FStringView::NotFound; at = Text.Find(Part, at + Part.Len()))
		{
			++found;
		}
		return found;
	};
	const ImRect rock2 = world.PlaceOf("Rock2");
	const FString whole = readAt(rock2.GetCenter());
	EXPECT_EQ(count(whole, "/Project/Images/Rock2.png"), 1u) << whole.CStr();
	EXPECT_EQ(count(whole, "Git: not in version control"), 1u) << whole.CStr();
	EXPECT_EQ(count(whole, "REF001 нічого немає"), 1u) << whole.CStr();
	EXPECT_EQ(count(whole, "REF006"), 0u) << "the rest is said by the sign itself: " << whole.CStr();
	// The sign has its own words, and says nothing a second time.
	const FString sign = readAt(ImVec2(rock2.Min.x + 9.0f, rock2.Min.y + 9.0f));
	EXPECT_EQ(count(sign, "REF001 нічого немає"), 1u) << sign.CStr();
	EXPECT_EQ(count(sign, "REF006 старе"), 1u) << sign.CStr();
	EXPECT_EQ(count(sign, "/Project/Images/Rock2.png"), 0u) << sign.CStr();
	// Behind a more important sign the problem is said too, and once where that one says it already.
	const std::vector<AssetTileBadge_D> signs = world.Tiles[0].Badges;
	for (const char* const failed : { "Failed: the file cannot be read", "Failed: REF001 нічого немає" })
	{
		world.Tiles[0].Badges.insert(world.Tiles[0].Badges.begin(), { AssetBadge_E::Failed, ESeverity::Error, failed });
		const FString both = readAt(rock2.GetCenter());
		EXPECT_EQ(count(both, failed), 1u) << both.CStr();
		EXPECT_EQ(count(both, "REF001 нічого немає"), 1u) << both.CStr();
		world.Tiles[0].Badges = signs;
	}
	// Of a tile without a letter and without a problem, only where and what it is.
	const FString other = readAt(world.PlaceOf("Rock10").GetCenter());
	EXPECT_EQ(count(other, "/Project/Images/Rock10.png"), 1u) << other.CStr();
	EXPECT_EQ(count(other, "Git"), 0u) << other.CStr();
	EXPECT_EQ(count(other, "Unsaved changes"), 0u) << other.CStr();
}

TEST(AssetTileWidgetTest, TheMouseChoosesFromAMenuThatLiesOverTheTiles)
{
	FRT_TEST_MEMORY_POOL();
	TileWorld_T world;
	uint32 chosen = 0u;
	bool bOpens = false;
	world.DrawInside = [&]
	{
		if (std::exchange(bOpens, false))
		{
			ImGui::OpenPopup("menu");
		}
		if (ImGui::BeginPopup("menu"))
		{
			chosen += ImGui::MenuItem("Rename") ? 1u : 0u;
			world.Note("Rename");
			ImGui::EndPopup();
		}
	};
	world.Open();
	world.Click("Rock2");
	world.Wait();
	// Beside the tiles, where a press clears the selection if no menu is there, and over one of them.
	const ImRect last = world.PlaceOf("Models");
	for (const ImVec2 place : { ImVec2(last.Max.x + 40.0f, last.GetCenter().y), world.PlaceOf("Rock10").Min })
	{
		chosen = 0u;
		world.MoveTo(place);
		bOpens = true;
		world.Run(3u);
		world.Click("Rename");
		EXPECT_EQ(chosen, 1u) << place.x;
		EXPECT_TRUE(ImGui::GetCurrentContext()->OpenPopupStack.empty()) << place.x;
		EXPECT_EQ(world.SelectedNames(), (Names_T { "Rock2" })) << place.x;
		world.Wait();
	}
	world.Click(ImVec2(last.Max.x + 40.0f, last.GetCenter().y));
	EXPECT_EQ(world.SelectedNames(), Names_T {}) << "the menu is gone";
}

TEST(AssetTileWidgetTest, ADragTakesWhatIsSelectedOrTheOneAssetUnderIt)
{
	FRT_TEST_MEMORY_POOL();
	TileWorld_T world;
	world.Open();
	world.Click("Rock2");
	world.Wait();
	world.Drag("Цегла", "target");
	ASSERT_NE(ui::GetDraggedAssets(), nullptr);
	EXPECT_EQ(*ui::GetDraggedAssets(), (std::vector<SelectionEntry_D> { world.Tiles[3].Entry }));
	const ImGuiWindow* tip = nullptr;
	for (const ImGuiWindow* window : ImGui::GetCurrentContext()->Windows)
	{
		tip = window->WasActive && (window->Flags & ImGuiWindowFlags_Tooltip) != 0 ? window : tip;
	}
	ASSERT_NE(tip, nullptr);
	EXPECT_GT(tip->ContentSize.x, ImGui::CalcTextSize("Take them").x + 2.0f * ImGui::GetTextLineHeight())
		<< "beside the two lines there is a picture";
	EXPECT_EQ(world.SelectedNames(), (Names_T { "Rock2" }));
	world.Hold(false);
	world.Run(2u);
	EXPECT_EQ(world.Dropped, (Names_T { "Цегла" }));
	EXPECT_EQ(world.SelectedNames(), (Names_T { "Rock2" })) << "a drag selects nothing, neither at its end";
	EXPECT_EQ(ui::GetDraggedAssets(), nullptr);

	world.Wait();
	ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, true);
	world.Click("Дерево");
	ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, false);
	world.Wait();
	world.Dropped.clear();
	world.Drag("Rock2", "target");
	world.Hold(false);
	world.Run(2u);
	EXPECT_EQ(world.Dropped, (Names_T { "Rock2", "Дерево" }));
	EXPECT_EQ(world.SelectedNames(), (Names_T { "Rock2", "Дерево" }));

	world.Wait();
	world.Dropped.clear();
	world.Drag("Rock2", "target");
	world.Press(ImGuiKey_Escape);
	EXPECT_EQ(ui::GetDraggedAssets(), nullptr);
	world.Hold(false);
	world.Run(2u);
	EXPECT_EQ(world.Dropped, Names_T {}) << "Esc gave it up";
	EXPECT_EQ(world.SelectedNames(), (Names_T { "Rock2", "Дерево" })) << "and the selection stays";

	world.Wait();
	world.Offer = { {}, "/Engine is read-only" };
	world.Drag("Rock2", "target");
	world.Hold(false);
	world.Run(2u);
	EXPECT_EQ(world.Dropped, Names_T {});
}

TEST(AssetTileWidgetTest, ADragLeavesOutWhatThePaneDoesNotShow)
{
	FRT_TEST_MEMORY_POOL();
	TileWorld_T world;
	world.Open();
	world.Selection.Select({ world.Tiles[0].Entry, world.Tiles[1].Entry, world.Tiles[2].Entry });
	world.Run(2u);
	world.bHidesRock10 = true;
	world.Drag("Rock2", "target");
	world.Hold(false);
	world.Run(2u);
	EXPECT_EQ(world.Dropped, (Names_T { "Rock2", "Дерево" }));
	EXPECT_EQ(world.SelectedNames(), (Names_T { "Rock2", "Rock10", "Дерево" })) << "it stays selected";
}

TEST(AssetTileWidgetTest, ARangeBeginsAtTheAssetThatWasClickedAndNotAtItsPlace)
{
	FRT_TEST_MEMORY_POOL();
	TileWorld_T world;
	world.Open();
	world.Click("Rock2");
	world.Wait();
	std::swap(world.Tiles[0], world.Tiles[3]);   // another order: "Цегла" stands first now
	world.Run(2u);
	EXPECT_EQ(world.SelectedNames(), (Names_T { "Rock2" }));
	ImGui::GetIO().AddKeyEvent(ImGuiMod_Shift, true);
	world.Click("Rock10");
	ImGui::GetIO().AddKeyEvent(ImGuiMod_Shift, false);
	EXPECT_EQ(world.SelectedNames(), (Names_T { "Rock10", "Дерево", "Rock2" }))
		<< "nobody chose the one that stands first";
}

TEST(AssetTileWidgetTest, ARangeBeginsAtItsAssetWheneverTheOrderChanged)
{
	FRT_TEST_MEMORY_POOL();
	const auto extend = [] (TileWorld_T& World, FStringView To)
	{
		ImGui::GetIO().AddKeyEvent(ImGuiMod_Shift, true);
		World.Click(To);
		ImGui::GetIO().AddKeyEvent(ImGuiMod_Shift, false);
		World.Run(2u);
	};
	{
		// Before the next frame after the click.
		TileWorld_T world;
		world.Open();
		world.MoveTo("Rock2");
		world.Hold(true);
		world.Hold(false);
		std::swap(world.Tiles[0], world.Tiles[3]);
		world.Wait();
		ASSERT_EQ(world.SelectedNames(), (Names_T { "Rock2" }));
		extend(world, "Rock10");
		EXPECT_EQ(world.SelectedNames(), (Names_T { "Rock10", "Дерево", "Rock2" }));
	}
	{
		// While the keyboard is in a field elsewhere.
		TileWorld_T world;
		world.Open();
		world.Click("Rock2");
		world.Click("value");
		std::swap(world.Tiles[0], world.Tiles[3]);
		world.Wait();
		extend(world, "Rock10");
		EXPECT_EQ(world.SelectedNames(), (Names_T { "Rock10", "Дерево", "Rock2" }));
	}
	{
		// It is not in the list any more: a range has no beginning until another one is chosen.
		TileWorld_T world;
		world.Open();
		world.Click("Rock2");
		world.Click("value");
		world.Tiles.erase(world.Tiles.begin());
		world.Wait();
		extend(world, "Цегла");
		EXPECT_EQ(world.SelectedNames(), (Names_T { "Цегла" })) << "nobody chose one of the others";
		world.Wait();
		// By the keyboard too, whose item is gone with it.
		world.Click("Rock10");
		world.Tiles.erase(world.Tiles.begin());
		world.Run(3u);
		world.Press(ImGuiKey_RightArrow, ImGuiMod_Shift);
		world.Press(ImGuiKey_RightArrow, ImGuiMod_Shift);
		EXPECT_FALSE(world.SelectedNames().empty());
	}
}

TEST(AssetTileWidgetTest, EveryTileHasTheSameSizeWhateverItSays)
{
	FRT_TEST_MEMORY_POOL();
	TileWorld_T world;
	world.Open();
	AssetTile_D& changed = world.Tiles[1];
	changed.Name = "Дуже довга назва каменю, яка не вміщується ні в один рядок, ні у два рядки під картинкою";
	changed.Badges = {
		{ AssetBadge_E::Failed, ESeverity::Error, {} }, { AssetBadge_E::Problems, ESeverity::Error, {} },
		{ AssetBadge_E::Unsaved, ESeverity::Error, {} }
	};
	changed.Vcs = EVcsState::LockedByOther;
	world.Run(2u);
	// ImGui lets an item reach into the space between it and the next one.
	const ImVec2 tile = ui::GetAssetTileSize(ui::AssetTileLook_D().Size, false);
	const ImVec2 spacing = ImGui::GetStyle().ItemSpacing;
	const ImVec2 size(tile.x + spacing.x, tile.y + spacing.y);
	for (const AssetTile_D& each : world.Tiles)
	{
		const ImRect place = world.PlaceOf(each.Name);
		EXPECT_FLOAT_EQ(place.GetWidth(), size.x) << each.Name.CStr();
		EXPECT_FLOAT_EQ(place.GetHeight(), size.y) << each.Name.CStr();
	}
	const ImRect crate = world.PlaceOf("Crate");
	const ImRect models = world.PlaceOf("Models");
	EXPECT_FLOAT_EQ(models.Min.y, crate.Min.y) << "the arrow on a tile moves nothing beside it";
	EXPECT_FLOAT_EQ(models.Min.x, crate.Max.x);
	EXPECT_GT(ui::GetAssetTileSize(7.0f, true).y, ui::GetAssetTileSize(7.0f, false).y) << "the folder's line";

	world.DrawContent = []
	{
		const FString name = "Дуже_довга_назва_каменю_01_Color.png";
		const float width = ImGui::CalcTextSize(name.CStr()).x;
		EXPECT_EQ(ui::CutText(name, width + 1.0f, 1u), (Names_T { name }));
		const Names_T cut = ui::CutText(name, width * 0.5f, 1u);
		ASSERT_EQ(cut.size(), 1u);
		EXPECT_LE(ImGui::CalcTextSize(cut.front().CStr()).x, width * 0.5f);
		EXPECT_TRUE(cut.front().View().Contains("...")) << cut.front().CStr();
		EXPECT_TRUE(cut.front().View().StartsWith("Дуж")) << cut.front().CStr();
		EXPECT_TRUE(cut.front().View().EndsWith(".png")) << "the end tells one from the next: " << cut.front().CStr();
		EXPECT_LE(ui::CutText(name, width * 0.4f, 2u).size(), 2u);
	};
	world.Run();
}
#endif
