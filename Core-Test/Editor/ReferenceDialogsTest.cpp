// The dialogs of the commands that change what refers to what (Editor/Source/CommandDialogs.h), over the plans that are really made
// for them (PlanReferences.cpp). Invariants:
// - a line that cannot be done is named and cannot be ticked, and where nothing is left to do the button says why;
// - what is gone is called by its GUID, never by the file that refers to it;
// - the command that the button submits is run, and does what the dialog said: the ticked files, the names that were chosen.
#include "BuildConfig.h"

#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)
#include <gtest/gtest.h>

#include <optional>
#include <vector>

#include "../Assets/Meta/ReferenceCommandsTestUtils.h"

#include "Assets/Meta/AssetCommandRunner.h"
#include "Assets/Meta/AssetCommands.h"

#include "CommandDialogs.h"
#include "DialogQueue.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::editor;
using namespace frt::test::references;


namespace
{
// A command as a menu makes it, its plan and the dialog over that; and what the dialog's first button makes of it.
struct Shown_D
{
	SAssetCommand Command;
	AssetCommandPlan_D Plan;
	EditorDialog_D Dialog;

	Shown_D (ReferenceWorld_T& World, SAssetCommand InCommand)
		: Command(std::move(InCommand))
	{
		const uint64 ticket = World.Commands->RequestPlan(Command);
		(void)World.Commands->WaitFor(ticket);
		Plan = *World.Commands->GetPlan(ticket);
		Dialog = MakeCommandDialog(Command, Plan, World.View());
		Update();
	}

	void Update () { UpdateCommandDialog(Command, Plan, Dialog); }

	[[nodiscard]] SAssetCommand Answer ()
	{
		Update();
		EXPECT_EQ(Dialog.Buttons.at(0u).Refusal, "");
		return MakeAnsweredCommand(Command, Dialog, 0u).value_or(SAssetCommand {});
	}

	[[nodiscard]] FString DescribeLines () const
	{
		std::vector<FString> lines;
		for (const PlanChoice_D& line : Dialog.Lines)
		{
			lines.push_back(FString::Format("{}{}", line.bSelected ? "" : "- ", line.Subject));
		}
		return Join(lines);
	}
};
}


TEST(ReferenceDialogsTest, TheTickedFilesReferToWhatWasPicked)
{
	ReferenceWorld_T world("Заміна у вікні");
	WritePictures(world);
	world.WriteCsv("Дані/Ціни.csv", kGuidF, "Name,Icon\nBow,/Project/Арт/Стара.png\n");
	world.WriteCode("Гра.cpp", FString::Format("FRT_ASSET(\"{}\", \"/Project/Арт/Стара.png\")", kGuidB));
	world.Open();
	Shown_D shown(world, MakeReplace(IdOf(kGuidB), {}));
	EXPECT_EQ(shown.Dialog.Title, "Replace references to Стара.png");
	EXPECT_EQ(shown.Dialog.Text, "in 2 files:");
	EXPECT_EQ(shown.DescribeLines(), "/Project/Зброя/Лук.frt | /Project/Зброя/Спис.frt");
	EXPECT_EQ(
		Join(shown.Dialog.Notes),
		"Cannot be changed: Ціни.csv:2. A CSV table is changed in a spreadsheet or a text editor. | "
		"Cannot be changed: Меч.frt. It names it by its path, not by a reference: pick it there. | "
		"Cannot be changed: Гра.cpp:3. Change it in your code editor.");
	ASSERT_TRUE(shown.Dialog.Pick);
	EXPECT_NE(shown.Dialog.Buttons.at(0u).Refusal, "") << "nothing is picked";
	shown.Dialog.Pick->Picked = IdOf(kGuidA);
	shown.Dialog.Lines.at(1u).bSelected = false;
	const Files_T before = world.Capture();
	(void)world.Run(shown.Answer());
	EXPECT_EQ(world.ChangesSince(before), "changed Зброя/Лук.frt");
	EXPECT_EQ(world.EdgesOf("Зброя/Лук.frt"), "Icon: /Project/Арт/Нова.png");

	shown = Shown_D(world, MakeReplace(IdOf(kGuidE), {}));
	EXPECT_EQ(shown.Dialog.Text, "Nothing refers to it.");
	EXPECT_EQ(shown.Dialog.Buttons.at(0u).Refusal, "Nothing refers to it");
}

TEST(ReferenceDialogsTest, WhereNoFileCanBeChangedNothingCanBePressed)
{
	ReferenceWorld_T world("Нічого змінити");
	world.WritePng("Арт/Стара.png", kGuidB, 10u);
	world.WriteGun("Зброя/Меч.frt", kGuidE, "Icon: /Project/Арт/Стара.png\n");
	world.Open();
	Shown_D shown(world, MakeReplace(IdOf(kGuidB), {}));
	EXPECT_EQ(shown.Dialog.Text, "in 0 files.");
	EXPECT_EQ(shown.DescribeLines(), "");
	EXPECT_EQ(
		Join(shown.Dialog.Notes),
		"Cannot be changed: Меч.frt. It names it by its path, not by a reference: pick it there.");
	EXPECT_EQ(shown.Dialog.Buttons.at(0u).Refusal, "None of them can be changed");
}

// As the list of problems offers it for one file (REF001).
TEST(ReferenceDialogsTest, WhatIsGoneIsCalledByItsGuidAndCanBeReplaced)
{
	ReferenceWorld_T world("Зникле");
	world.WritePng("Арт/Нова.png", kGuidA, 90u);
	world.WriteGun("Зброя/Лук.frt", kGuidC, FString::Format("Icon: {}\n", RefTo(kGuidB, "/Project/Арт/Стара.png")));
	world.WriteGun("Зброя/Спис.frt", kGuidD, FString::Format("Icon: {}\n", RefTo(kGuidB)));
	world.Open();
	Shown_D shown(
		world,
		MakeCommand(AssetCommandKind_E::ReplaceReferences, { MakeItem(IdOf(kGuidB), {}, "/Project/Зброя/Лук.frt") }));
	EXPECT_EQ(shown.Dialog.Title, FString::Format("Replace references to the missing asset {}", kGuidB));
	ASSERT_TRUE(shown.Dialog.Pick);
	EXPECT_EQ(shown.Dialog.Pick->Before, FString::Format("Replace the missing asset {} with", kGuidB));
	EXPECT_EQ(shown.DescribeLines(), "/Project/Зброя/Лук.frt");
	shown.Dialog.Pick->Picked = IdOf(kGuidA);
	(void)world.Run(shown.Answer());
	EXPECT_EQ(world.EdgesOf("Зброя/Лук.frt"), "Icon: /Project/Арт/Нова.png");
	EXPECT_NE(world.EdgesOf("Зброя/Спис.frt"), "Icon: /Project/Арт/Нова.png") << "the other file was not asked about";
}

// "Replace with" of a deletion is a consolidation.
TEST(ReferenceDialogsTest, ADeletedAssetIsReplacedByThePickedOne)
{
	ReferenceWorld_T world("Заміна замість видалення");
	WritePictures(world);
	world.Open();
	Shown_D shown(world, MakeCommand(AssetCommandKind_E::Delete, { MakeItem(IdOf(kGuidB)) }));
	ASSERT_TRUE(shown.Dialog.Pick);
	shown.Dialog.Pick->bTicked = true;
	shown.Dialog.Pick->Picked = IdOf(kGuidA);
	const SAssetCommand answered = shown.Answer();
	EXPECT_EQ(answered.Kind, AssetCommandKind_E::Consolidate);
	(void)world.Run(answered);
	EXPECT_FALSE(world.Exists("Арт/Стара.png"));
	EXPECT_EQ(world.EdgesOf("Зброя/Спис.frt"), "Icon: /Project/Арт/Нова.png (old)");
}

TEST(ReferenceDialogsTest, OnlyMaterialsWithoutAFileAreExtractedUnderTheNamesThatAreShown)
{
	ReferenceWorld_T world("Матеріали у вікні");
	WriteExtracted(world);
	world.WriteModel(
		"Арт/Щит.gltf", kGuidD, { "Дерево", "Залізо", "Скло" },
		FString::Format("SubAssets:\n  Remap:\n    \"material:Дерево\": {}\n", RefTo(kGuidB, "/Project/Арт/Дуб.frt")));
	world.Open();
	SAssetCommand command = MakeExtract({ "material:Дерево", "material:Залізо", "material:Скло" });
	for (AssetCommandItem_D& item : command.Items)
	{
		item.Asset.Guid = IdOf(kGuidD).Guid;
	}
	Shown_D shown(world, command);
	EXPECT_EQ(shown.Dialog.Title, "Extract materials of Щит.gltf");
	EXPECT_EQ(shown.DescribeLines(), "- material:Дерево | material:Залізо | material:Скло");
	EXPECT_TRUE(shown.Dialog.Choices.at(0u).bGrey);
	shown.Dialog.Lines.at(1u).bSelected = false;
	const FString file = shown.Dialog.Lines.at(2u).Proposed;
	const Files_T before = world.Capture();
	(void)world.Run(shown.Answer());
	const FString relative(file.View().RightChop(FStringView("/Project/").Len()));
	EXPECT_EQ(
		world.ChangesSince(before), FString::Format("changed Арт/Щит.gltf.meta | new {0} | new {0}.meta", relative));
}

TEST(ReferenceDialogsTest, TheChosenNamesAreConfirmed)
{
	ReferenceWorld_T world("Назви у вікні");
	world.WriteModel("Арт/Щит.gltf", kGuidA, { "Дуб", "Сталь" });
	world.WriteGun(
		"Зброя/Спис.frt", kGuidE, FString::Format("Look: {}\n", RefTo(kGuidA, {}, ", sub: \"animation:Помах\"")));
	world.WriteGun(
		"Зброя/Лук.frt", kGuidC, FString::Format("Look: {}\n", RefTo(kGuidA, {}, ", sub: \"material:Дерево\"")));
	world.WriteGun(
		"Зброя/Меч.frt", kGuidD, FString::Format("Look: {}\n", RefTo(kGuidA, {}, ", sub: \"material:Залізо\"")));
	world.Open();
	Shown_D shown(world, MakeConfirm(kGuidA));
	EXPECT_EQ(shown.Dialog.Title, "Confirm renames in Щит.gltf");
	EXPECT_EQ(shown.DescribeLines(), "animation:Помах | material:Дерево | material:Залізо");
	EXPECT_EQ(shown.Dialog.Choices.at(0u).Text, "used by 1, and there is no new name for it");
	EXPECT_EQ(shown.Dialog.Lines.at(0u).Refusal, "nothing of its kind is new in the file");
	EXPECT_EQ(shown.Dialog.Choices.at(2u).Text, "used by 1, is now");
	EXPECT_EQ(shown.Dialog.Buttons.at(0u).Refusal, "Choose a new name first");
	shown.Dialog.Choices.at(2u).Chosen = 0u;
	(void)world.Run(shown.Answer());
	EXPECT_EQ(world.EdgesOf("Зброя/Меч.frt"), "Look: /Project/Арт/Щит.gltf#material:Дуб");

	// One is left, and one name for it: nobody has to choose.
	shown = Shown_D(world, MakeConfirm(kGuidA));
	EXPECT_EQ(shown.DescribeLines(), "animation:Помах | material:Дерево");
	(void)world.Run(shown.Answer());
	EXPECT_EQ(world.EdgesOf("Зброя/Лук.frt"), "Look: /Project/Арт/Щит.gltf#material:Сталь");
}
#endif
