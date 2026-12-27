// The picker (UI/Assets/AssetPicker.h), without a device and by the keyboard alone. Invariants:
// - what is typed narrows the list, Up and Down move over the lines that can be picked, Enter picks, Esc picks nothing;
// - the first line that can be picked is marked, and the mark stays on its asset while the list changes under it;
// - candidates stand first, then the recent ones, then all, and what was picked is the first recent one the next time;
// - a text that is wrong picks nothing that the last right one did not find, and a part that is taken out of it changes the
//   lines at once;
// - whatever is clicked, the keyboard is in the search field again; Esc closes the menu of the folders before the picker;
// - a project that is still being read is not called empty, and without one no picker stays open;
// - a picker that is closed holds nothing of the project;
// - a picker of rows shows them below their tables; one of a field that needs a value offers no "None".
#include "UI/Assets/WidgetTestWorld.h"

#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)
#include <optional>

#include "TestCommon.h"

#include "Assets/Browsing/EditorAssetState.h"
#include "UI/Assets/AssetPicker.h"

using namespace frt;
using namespace frt::assets;
using ui::PickedAsset_D;


namespace
{
struct PickerWorld_T : test::WidgetTestWorld_T
{
	PickerWorld_T ()
	{
		Host = { &View(), &State, {} };
		DrawContent = [this]
		{
			if (const std::optional<PickedAsset_D> picked = Picker.Draw(Host))
			{
				Picked = picked;
				++Picks;
			}
		};
	}

	void Open (ui::AssetPickerSetup_D Setup)
	{
		Picked.reset();
		Picks = 0u;
		Picker.Open(std::move(Setup));
		Run(4u);
	}

	void OpenImages ()
	{
		ui::AssetPickerSetup_D setup;
		setup.Request.Target = GetCore().Texture;
		Open(std::move(setup));
	}

	// The window of the picker.
	[[nodiscard]] static ImRect GetWindow ()
	{
		const ImGuiContext& context = *ImGui::GetCurrentContext();
		const bool bOpen = !context.OpenPopupStack.empty() && context.OpenPopupStack[0].Window != nullptr;
		EXPECT_TRUE(bOpen);
		return bOpen ? context.OpenPopupStack[0].Window->Rect() : ImRect();
	}

	// The cross of the first part of the text, which stands below the field.
	void ClickFirstCross (const char* Part)
	{
		const ImGuiStyle& style = ImGui::GetStyle();
		const ImRect window = GetWindow();
		Click(ImVec2(
			window.Min.x + style.WindowPadding.x + style.FramePadding.x * 3.0f + ImGui::CalcTextSize(Part).x + 2.0f,
			window.Min.y + style.WindowPadding.y + ImGui::GetTextLineHeightWithSpacing()
				+ ImGui::GetFrameHeightWithSpacing() + ImGui::GetTextLineHeight() * 0.5f));
	}

	// The menu of the folders, at the right end of the field's line.
	void ClickFolders ()
	{
		const ImGuiStyle& style = ImGui::GetStyle();
		const ImRect window = GetWindow();
		Click(ImVec2(
			window.Max.x - style.WindowPadding.x - 5.0f,
			window.Min.y + style.WindowPadding.y + ImGui::GetTextLineHeightWithSpacing()
				+ ImGui::GetFrameHeight() * 0.5f));
	}

	[[nodiscard]] FString Marked () const { return NameOf(Picker.GetMarked()); }

	ui::AssetPicker_T Picker;
	ui::AssetPickerHost_H Host;
	EditorAssetState_D State;
	std::optional<PickedAsset_D> Picked;
	uint32 Picks = 0u;
};
}


TEST(AssetPickerTest, AnAssetIsFoundAndPickedWithoutAMouse)
{
	FRT_TEST_MEMORY_POOL();
	PickerWorld_T world;
	world.OpenImages();
	EXPECT_TRUE(world.Picker.IsOpen());
	EXPECT_EQ(world.Picker.GetTitle(), "Pick a Texture");
	EXPECT_EQ(world.Marked(), "image:Inside") << "the first of all";
	world.Type("rock");
	EXPECT_EQ(world.Marked(), "Rock2");
	world.Press(ImGuiKey_DownArrow);
	EXPECT_EQ(world.Marked(), "Rock10");
	world.Press(ImGuiKey_DownArrow);
	EXPECT_EQ(world.Marked(), "Rock10") << "it is the last";
	EXPECT_FALSE(world.Picked);
	world.Press(ImGuiKey_Enter);
	EXPECT_EQ(world.Picks, 1u);
	EXPECT_EQ(world.Picked, (PickedAsset_D { world.IdOf("/Project/Images/Rock10.png"), false }));
	EXPECT_FALSE(world.Picker.IsOpen());
	EXPECT_FALSE(ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel));

	// The next time it is there without a search.
	world.OpenImages();
	EXPECT_EQ(world.Marked(), "Rock10");
	const FString text = world.Read();
	EXPECT_TRUE(text.View().Contains("Recent")) << text.CStr();
	EXPECT_TRUE(text.View().Contains("All 5")) << text.CStr();
	world.Press(ImGuiKey_DownArrow);
	EXPECT_EQ(world.Marked(), "image:Inside") << "past the title of all";
	world.Press(ImGuiKey_Escape);
	EXPECT_FALSE(world.Picker.IsOpen());
	EXPECT_FALSE(world.Picked);
}

TEST(AssetPickerTest, EnterOnNothingPicksNothingAndCtrlEnterShows)
{
	FRT_TEST_MEMORY_POOL();
	PickerWorld_T world;
	world.OpenImages();
	world.Type("немаєтакого");
	EXPECT_TRUE(world.Read().View().Contains("Nothing matches."));
	world.Press(ImGuiKey_Enter);
	EXPECT_TRUE(world.Picker.IsOpen());
	EXPECT_FALSE(world.Picked);
	world.Press(ImGuiKey_A, ImGuiMod_Ctrl);
	world.Type("дер");
	EXPECT_EQ(world.Marked(), "Дерево") << "the field still has the keyboard";
	world.Press(ImGuiKey_Enter, ImGuiMod_Ctrl);
	EXPECT_EQ(world.Picked, (PickedAsset_D { world.IdOf("/Project/Images/Дерево.png"), true }));
}

TEST(AssetPickerTest, AWrongTextPicksNothingThatItDidNotFind)
{
	FRT_TEST_MEMORY_POOL();
	PickerWorld_T world;
	NoteRecentAsset(world.State, GetTypeName(world.GetCore().Texture), world.IdOf("/Project/Images/Цегла.png"));
	NoteRecentAsset(world.State, GetTypeName(world.GetCore().Texture), world.IdOf("/Project/Images/Rock10.png"));
	world.OpenImages();
	world.Type("rock");
	EXPECT_EQ(world.Marked(), "Rock10") << "a recent one";
	for (const char* const wrong : { "rock (", "rock type:НемаТакого" })
	{
		world.Press(ImGuiKey_A, ImGuiMod_Ctrl);
		world.Type(wrong);
		const FString text = world.Read();
		EXPECT_FALSE(text.View().Contains("Цегла")) << wrong << ": " << text.CStr();
		EXPECT_TRUE(text.View().Contains("Recent")) << wrong << ": " << text.CStr();
		EXPECT_EQ(world.Marked(), "Rock10") << wrong;
	}
	world.Press(ImGuiKey_Enter);
	EXPECT_EQ(world.Picked, (PickedAsset_D { world.IdOf("/Project/Images/Rock10.png"), false }));
}

TEST(AssetPickerTest, ThePartThatIsTakenOutCountsAtOnce)
{
	FRT_TEST_MEMORY_POOL();
	PickerWorld_T world;
	NoteRecentAsset(world.State, GetTypeName(world.GetCore().Texture), world.IdOf("/Project/Images/Цегла.png"));
	world.OpenImages();
	world.Type("rock");
	ASSERT_EQ(world.Marked(), "Rock2");
	world.ClickFirstCross("rock");
	EXPECT_EQ(world.Marked(), "Цегла") << "the lines are those without it";
	EXPECT_TRUE(world.Read().View().Contains("All 5")) << world.Read().CStr();
}

TEST(AssetPickerTest, TheKeyboardIsInTheFieldWhateverWasClicked)
{
	FRT_TEST_MEMORY_POOL();
	PickerWorld_T world;
	world.OpenImages();
	world.Type("rock");
	world.ClickFirstCross("rock");
	world.Run(4u);
	world.Type("дер");
	EXPECT_EQ(world.Marked(), "Дерево");

	// The title is no field.
	const ImRect window = PickerWorld_T::GetWindow();
	world.Click(ImVec2(window.GetCenter().x, window.Min.y + ImGui::GetStyle().WindowPadding.y + 4.0f));
	world.Run(4u);
	world.Type("rock");
	EXPECT_EQ(world.Marked(), "Rock2") << "it takes the place of what was typed";
	world.Type("10");
	EXPECT_EQ(world.Marked(), "Rock10") << "and is typed on";
	world.Press(ImGuiKey_Enter);
	EXPECT_EQ(world.Picked, (PickedAsset_D { world.IdOf("/Project/Images/Rock10.png"), false }));
}

TEST(AssetPickerTest, EscClosesTheMenuOfTheFoldersFirst)
{
	FRT_TEST_MEMORY_POOL();
	PickerWorld_T world;
	world.OpenImages();
	world.ClickFolders();
	world.Run(2u);
	ASSERT_EQ(ImGui::GetCurrentContext()->OpenPopupStack.Size, 2) << "the menu is open over the picker";
	world.Press(ImGuiKey_Escape);
	EXPECT_EQ(ImGui::GetCurrentContext()->OpenPopupStack.Size, 1);
	EXPECT_TRUE(world.Picker.IsOpen());
	world.Run(4u);
	world.Type("rock");
	EXPECT_EQ(world.Marked(), "Rock2") << "and the keyboard is in the field";
	world.Press(ImGuiKey_Escape);
	EXPECT_FALSE(world.Picker.IsOpen());
	EXPECT_FALSE(world.Picked);
}

TEST(AssetPickerTest, AProjectThatIsBeingReadIsNotCalledEmpty)
{
	FRT_TEST_MEMORY_POOL();
	PickerWorld_T world;
	const CRegistryStore nothing;
	world.Host.View = &nothing.Live();
	world.Host.bScanning = true;
	world.OpenImages();
	EXPECT_FALSE(world.Read().View().Contains("No Texture")) << world.Read().CStr();
	EXPECT_TRUE(world.Read().View().Contains("...")) << world.Read().CStr();
	world.Type("rock");
	EXPECT_FALSE(world.Read().View().Contains("Nothing matches")) << world.Read().CStr();
	world.Host.bScanning = false;
	EXPECT_TRUE(world.Read().View().Contains("Nothing matches."));
	world.Press(ImGuiKey_A, ImGuiMod_Ctrl);
	world.Press(ImGuiKey_Delete);
	EXPECT_TRUE(world.Read().View().Contains("No Texture in this project.")) << world.Read().CStr();
}

TEST(AssetPickerTest, WithoutAProjectNoPickerStaysOpen)
{
	FRT_TEST_MEMORY_POOL();
	PickerWorld_T world;
	world.Host.View = nullptr;
	world.OpenImages();
	EXPECT_FALSE(world.Picker.IsOpen()) << "nobody sees it, and its keys would go nowhere";
}

TEST(AssetPickerTest, AClosedPickerHoldsNothingOfTheProject)
{
	FRT_TEST_MEMORY_POOL();
	PickerWorld_T world;
	world.OpenImages();
	ASSERT_TRUE(world.Picker.GetMarked().IsValid());
	world.Press(ImGuiKey_Escape);
	EXPECT_FALSE(world.Picker.GetMarked().IsValid());
	world.OpenImages();
	ASSERT_TRUE(world.Picker.GetMarked().IsValid());
	world.Picker.Close();
	EXPECT_FALSE(world.Picker.GetMarked().IsValid());
}

TEST(AssetPickerTest, TheLastLineSaysWhatEnterDoes)
{
	FRT_TEST_MEMORY_POOL();
	PickerWorld_T world;
	world.OpenImages();
	EXPECT_TRUE(world.Read().View().Contains("Enter picks, Ctrl+Enter shows in browser, Esc closes"));
	world.Press(ImGuiKey_Escape);
	ui::AssetPickerSetup_D setup;
	setup.bOpens = true;
	world.Open(std::move(setup));
	EXPECT_TRUE(world.Read().View().Contains("Enter opens, Ctrl+Enter shows in browser, Esc closes"));
}

TEST(AssetPickerTest, TheMarkStaysOnItsAssetWhileTheProjectChanges)
{
	FRT_TEST_MEMORY_POOL();
	PickerWorld_T world;
	world.OpenImages();
	world.Press(ImGuiKey_DownArrow);
	world.Press(ImGuiKey_DownArrow);
	ASSERT_EQ(world.Marked(), "Rock10");
	SRegistryDelta delta;
	registry_test::AddTexture(delta, "/Project/Images/Rock1.png");
	registry_test::AddTexture(delta, "/Project/Images/Rock5.png");
	world.Store.Commit(std::move(delta));
	world.Run(30u);   // half a second
	EXPECT_TRUE(world.Read().View().Contains("All 7"));
	EXPECT_EQ(world.Marked(), "Rock10");
	world.Press(ImGuiKey_Enter);
	EXPECT_EQ(world.Picked->Asset, world.IdOf("/Project/Images/Rock10.png"));
}

TEST(AssetPickerTest, CandidatesStandFirst)
{
	FRT_TEST_MEMORY_POOL();
	PickerWorld_T world;
	ui::AssetPickerSetup_D setup;
	setup.Request.Target = world.GetCore().Texture;
	setup.Request.bRequired = true;
	setup.Candidates = {
		world.IdOf("/Project/Images/Цегла.png"), world.IdOf("/Project/Models/Old/M_Rust.frt")
	};
	NoteRecentAsset(world.State, GetTypeName(world.GetCore().Texture), world.IdOf("/Project/Images/Rock2.png"));
	world.Open(std::move(setup));
	const FString text = world.Read();
	const uint32 meant = text.View().Find("May be meant");
	const uint32 recent = text.View().Find("Recent");
	const uint32 all = text.View().Find("All 5");
	EXPECT_LT(meant, recent) << text.CStr();
	EXPECT_LT(recent, all) << text.CStr();
	EXPECT_FALSE(text.View().Contains("M_Rust")) << "a material is no texture, whoever offers it";
	EXPECT_EQ(world.Marked(), "Цегла");
	world.Press(ImGuiKey_DownArrow);
	EXPECT_EQ(world.Marked(), "Rock2");
}

TEST(AssetPickerTest, RowsStandBelowTheirTables)
{
	FRT_TEST_MEMORY_POOL();
	PickerWorld_T world;
	ui::AssetPickerSetup_D setup;
	setup.Request.Target = test::CScopedTestTypes::Find<test::browsing::WeaponRow_D>();
	setup.Request.bRow = true;
	SRegistryDelta delta;
	PickerWorld_T::AddTable(delta, "/Project/Data/Щити.frt", setup.Request.Target, { "Stock", "Barrel" });
	world.Store.Commit(std::move(delta));
	world.Open(std::move(setup));
	EXPECT_EQ(world.Picker.GetTitle(), "Pick a row of WeaponRow");
	EXPECT_TRUE(world.Read().View().Contains("/Project/Data/Weapons.frt"));
	EXPECT_EQ(world.Marked(), "Axe");
	world.Press(ImGuiKey_DownArrow);
	EXPECT_EQ(world.Marked(), "Rifle") << "by name, whatever the file's order is";
	world.Press(ImGuiKey_DownArrow);
	world.Press(ImGuiKey_DownArrow);
	EXPECT_EQ(world.Marked(), "Barrel") << "the rows of the next table come after all of this one";
	world.Press(ImGuiKey_UpArrow);
	world.Press(ImGuiKey_UpArrow);
	world.Press(ImGuiKey_UpArrow);
	world.Press(ImGuiKey_UpArrow);
	EXPECT_EQ(world.Marked(), "Axe") << "no table can be picked";
	world.Press(ImGuiKey_Enter);
	EXPECT_EQ(world.Picked->Asset, world.IdOf("/Project/Data/Weapons.frt#Axe"));
}

TEST(AssetPickerTest, CandidatesStandFirstAmongRowsToo)
{
	FRT_TEST_MEMORY_POOL();
	PickerWorld_T world;
	ui::AssetPickerSetup_D setup;
	setup.Request.Target = test::CScopedTestTypes::Find<test::browsing::WeaponRow_D>();
	setup.Request.bRow = true;
	setup.Candidates = {
		world.IdOf("/Project/Data/Weapons.frt#Rifle556"), world.IdOf("/Project/Data/Ammo.frt#Shell")
	};
	world.Open(std::move(setup));
	const FString text = world.Read();
	EXPECT_LT(text.View().Find("May be meant"), text.View().Find("Axe")) << text.CStr();
	EXPECT_FALSE(text.View().Contains("Shell")) << "a row of another type";
	EXPECT_EQ(world.Marked(), "Rifle556");
	world.Press(ImGuiKey_DownArrow);
	EXPECT_EQ(world.Marked(), "Axe") << "and then the tables";
	world.Press(ImGuiKey_UpArrow);
	world.Press(ImGuiKey_Enter);
	ASSERT_TRUE(world.Picked);
	EXPECT_EQ(world.Picked->Asset, world.IdOf("/Project/Data/Weapons.frt#Rifle556"));
}
#endif
