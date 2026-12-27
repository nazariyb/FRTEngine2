// The line of a reference (UI/Assets/ReferenceCell.h), without a device. Invariants:
// - it takes what is dropped or pasted on it when the field does, and anything else changes nothing and is explained;
// - a name that is typed is judged as a drop is, and no word clears a field that needs a value;
// - what it copies can be pasted into another;
// - a click opens the picker, and what is picked there is the new reference, once;
// - a target that is gone stands with the path it had, unless the project is still being read;
// - a cell that is read only takes nothing at all.
#include "UI/Assets/WidgetTestWorld.h"

#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)
#include "TestCommon.h"

#include "Assets/Browsing/EditorAssetState.h"
#include "Assets/Browsing/PickerQuery.h"
#include "UI/Assets/AssetTileWidget.h"
#include "UI/Assets/ReferenceCell.h"

using namespace frt;
using namespace frt::assets;


namespace
{
// A cell for an image, and two assets that can be dragged to it.
struct CellWorld_T : test::WidgetTestWorld_T, ui::IReferenceTextResolver
{
	CellWorld_T ()
	{
		Cell.Target = GetCore().Texture;
		Host.View = &View();
		Host.State = &State;
		Host.ShowTarget = [this] (const SAssetId& Asset) { Shown = NameOf(Asset); };
		DrawContent = [this]
		{
			for (const char* const path : { "/Project/Images/Цегла.png", "/Project/Models/Old/M_Rust.frt" })
			{
				ImGui::Button(path, ImVec2(300.0f, 30.0f));
				Note(NameOf(IdOf(path)));
				ui::DragAsset(EntryOf(path), path, nullptr);
			}
			ImGui::SetNextItemWidth(400.0f);
			SArchiveRef out;
			if (DrawCell(Cell, out))
			{
				Cell.Ref = out;
				++Edits;
			}
			Note("cell");
		};
		Run(3u);
	}

	virtual bool Resolve (FStringView Text, reflect::TypeId, bool, SArchiveRef& Out, FString& OutError) const override
	{
		const std::optional<SRecordId> record = FindByReferenceText(View(), Text);
		OutError = record ? FString() : FString("nothing is there");
		Out = record ? MakeReference(View(), *record) : SArchiveRef {};
		return record.has_value();
	}

	[[nodiscard]] virtual bool DrawCell (const ui::ReferenceCell_D& Drawn, SArchiveRef& Out) const override
	{
		return ui::DrawReferenceCell(*this, Host, Drawn, Out);
	}

	[[nodiscard]] FString Target () const { return Cell.Ref.IsNull() ? FString("nothing") : NameOf(Cell.Ref.Id); }

	// The keyboard goes to the cell, as by the arrows.
	void Focus ()
	{
		Press(ImGuiKey_DownArrow);
		Press(ImGuiKey_DownArrow);
		Press(ImGuiKey_DownArrow);
	}

	ui::ReferenceCell_D Cell;
	ui::ReferenceCellHost_H Host;
	EditorAssetState_D State;
	FString Shown;
	uint32 Edits = 0u;
};
}


TEST(ReferenceCellTest, ADropGivesTheAssetWhenTheFieldTakesIt)
{
	FRT_TEST_MEMORY_POOL();
	CellWorld_T world;
	world.Drag("M_Rust", "cell");
	world.Hold(false);
	world.Run(3u);
	EXPECT_EQ(world.Edits, 0u) << "a material is no texture";
	EXPECT_EQ(world.Target(), "nothing");
	world.Drag("Цегла", "cell");
	EXPECT_EQ(world.Edits, 0u) << "it is held over it";
	world.Hold(false);
	world.Run(3u);
	EXPECT_EQ(world.Edits, 1u);
	EXPECT_EQ(world.Target(), "Цегла");

	world.Cell.Ref = {};
	world.Cell.bReadOnly = true;
	world.Edits = 0u;
	world.Drag("Цегла", "cell");
	world.Hold(false);
	world.Run(3u);
	EXPECT_EQ(world.Edits, 0u);
}

TEST(ReferenceCellTest, AReferenceIsCopiedAndPastedAndAWrongOneIsRefused)
{
	FRT_TEST_MEMORY_POOL();
	CellWorld_T world;
	world.Focus();
	world.Clipboard = MakeReferenceText(world.View(), world.Find("/Project/Models/Old/M_Rust.frt"));
	world.Press(ImGuiKey_V, ImGuiMod_Ctrl);
	EXPECT_EQ(world.Edits, 0u);
	EXPECT_TRUE(world.Read().View().Contains("wants Texture, this is Material")) << world.Read().CStr();
	world.Clipboard = "просто слова";
	world.Press(ImGuiKey_V, ImGuiMod_Ctrl);
	EXPECT_EQ(world.Edits, 0u);
	EXPECT_TRUE(world.Read().View().Contains("What was copied is no reference")) << world.Read().CStr();

	world.Clipboard = "/Project/Images/Дерево.png";
	world.Press(ImGuiKey_V, ImGuiMod_Ctrl);
	EXPECT_EQ(world.Edits, 1u);
	EXPECT_EQ(world.Target(), "Дерево");
	world.Press(ImGuiKey_C, ImGuiMod_Ctrl);
	EXPECT_EQ(world.Clipboard, MakeReferenceText(world.View(), world.Find("/Project/Images/Дерево.png")));
}

TEST(ReferenceCellTest, AClickOpensThePickerAndCtrlClickTheField)
{
	FRT_TEST_MEMORY_POOL();
	CellWorld_T world;
	world.Click("cell");
	world.Run(3u);
	world.Type("rock10");
	world.Press(ImGuiKey_Enter);
	EXPECT_EQ(world.Edits, 1u);
	EXPECT_EQ(world.Target(), "Rock10");
	world.Run(3u);
	EXPECT_EQ(world.Edits, 1u);
	const FString text = world.Read();
	EXPECT_TRUE(text.View().Contains("Rock10")) << text.CStr();
	EXPECT_TRUE(text.View().Contains("Texture")) << text.CStr();

	world.Wait();
	ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, true);
	world.Click("cell");
	ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, false);
	world.Run(3u);
	EXPECT_TRUE(world.Read().View().Contains("/Project/Images/Rock10.png")) << world.Read().CStr();
	world.Press(ImGuiKey_A, ImGuiMod_Ctrl);
	world.Type("/Project/Images/Цегла.png");
	world.Press(ImGuiKey_Enter);
	EXPECT_EQ(world.Edits, 2u);
	EXPECT_EQ(world.Target(), "Цегла");
}

TEST(ReferenceCellTest, WhatIsTypedIsJudgedAsADropIs)
{
	FRT_TEST_MEMORY_POOL();
	CellWorld_T world;
	const ImVec2 place = world.PlaceOf("cell").GetCenter();   // the field stands where the line did
	const auto type = [&world, place] (const char* Text)
	{
		world.Wait();
		ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, true);
		world.Click(place);
		ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, false);
		world.Run(3u);
		world.Press(ImGuiKey_A, ImGuiMod_Ctrl);
		world.Type(Text);
		world.Press(ImGuiKey_Enter);
		return world.Read();
	};
	world.Cell.Target = test::CScopedTestTypes::Find<test::browsing::Item_D>();
	static constexpr FStringLiteral kAllowed[] = { "BrowsingTest.Weapon" };
	world.Cell.AllowedTypes = kAllowed;
	FString text = type("/Project/Data/Річ.frt");
	EXPECT_EQ(world.Edits, 0u) << "it is no weapon";
	EXPECT_TRUE(text.View().Contains("wants Weapon, this is Item")) << text.CStr();
	EXPECT_TRUE(text.View().Contains("/Project/Data/Річ.frt")) << "it stays in the field: " << text.CStr();
	text = type("/Project/Data/Шабля.frt");
	EXPECT_EQ(world.Edits, 1u) << text.CStr();
	EXPECT_EQ(world.Target(), "Шабля");

	world.Cell.bRequired = true;
	for (const char* const nothing : { "None", "~", " " })
	{
		text = type(nothing);
		EXPECT_EQ(world.Edits, 1u) << nothing;
		EXPECT_TRUE(text.View().Contains("This field needs a value")) << nothing << ": " << text.CStr();
	}
	world.Cell.bRequired = false;
	(void)type("None");
	EXPECT_EQ(world.Edits, 2u);
	EXPECT_EQ(world.Target(), "nothing");
}

TEST(ReferenceCellTest, ATargetThatIsGoneIsShownWithItsPathAndCanBeCleared)
{
	FRT_TEST_MEMORY_POOL();
	CellWorld_T world;
	world.Host.Object = "/Project/Models/Цей.frt";   // or what a cell in this place refused before still stands below it
	world.Cell.Ref.Id.Guid = SGuid::NewRandom();
	world.Cell.Ref.Path = "/Project/Images/Зникле.png";
	FString text = world.Read();
	EXPECT_TRUE(text.View().Contains("/Project/Images/Зникле.png")) << text.CStr();
	EXPECT_TRUE(text.View().Contains("Locate")) << text.CStr();
	world.Host.bScanning = true;
	text = world.Read();
	EXPECT_FALSE(text.View().Contains("Locate")) << "it may be found yet: " << text.CStr();
	world.Host.bScanning = false;
	world.Run();
	// "Clear", behind "Locate" below the line. The field may refuse to name nothing.
	const ImRect cell = world.PlaceOf("cell");
	const ImGuiStyle& style = ImGui::GetStyle();
	const float locate = ImGui::CalcTextSize("Locate").x + 2.0f * style.FramePadding.x + style.ItemSpacing.x;
	const ImVec2 clear(cell.Min.x + locate + 8.0f, cell.Max.y - 8.0f);
	world.Cell.bRequired = true;
	world.Click(clear);
	EXPECT_EQ(world.Edits, 0u);
	world.Cell.bRequired = false;
	world.Wait();
	world.Click(clear);
	EXPECT_EQ(world.Edits, 1u);
	EXPECT_EQ(world.Target(), "nothing");
}
#endif
