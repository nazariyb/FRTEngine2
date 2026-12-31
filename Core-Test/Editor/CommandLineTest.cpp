// The one line that says what the asset commands do (Editor/Source/CommandLine.h). Invariants:
// - what went well is said for kSeconds; what is at work as long as it takes; what was refused, and what the start finished for
//   an editor that had been interrupted, until it is dismissed or the next command ends;
// - "Details" shows every reason, "x" takes the line away, and while the editor waits for the commands "Close now" is there,
//   until it was pressed;
// - the line keeps to its width, however long its text is, and its tooltip, which has all of it, to the window.
#include <gtest/gtest.h>

#include "BuildConfig.h"

#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)
#include <fstream>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "TestCommon.h"
#include "Assets/Editing/OpenDocumentsTestUtils.h"
#include "Assets/Meta/FileCommandsTestUtils.h"
#include "UI/ImGuiTestUtils.h"

#include "CommandLine.h"
#include "UI/Assets/AssetStyle.h"

using namespace frt;
using namespace frt::assets;


namespace
{
struct LineWorld_T
{
	explicit LineWorld_T (FStringView Name)
		: World(Name, { "Лук", "Меч" })
		, Line(
			[this] (editor::EditorDialog_D Dialog, editor::DialogQueue_T::Answer_T) { Asked = std::move(Dialog); },
			[this] { bClosedNow = true; })
	{}

	// The line's text at Now.
	FString At (double Now, bool bFinishing = false, bool bClosingNow = false)
	{
		Line.Update(World.Commands.get(), bFinishing, Now, bClosingNow);
		return Line.GetText();
	}

	void Draw ()
	{
		ImGui::Begin("Панель");
		ImGui::PushID("##CommandLine");
		Details = ImGui::GetID("Details");
		Dismiss = ImGui::GetID(ui::kClearText);
		Close = ImGui::GetID("Close now");
		ImGui::PopID();
		TextAt = ImGui::GetCursorScreenPos();
		ImGui::BeginGroup();
		Line.Draw(World.Commands.get(), Width);
		ImGui::EndGroup();
		Drawn = ImGui::GetItemRectSize().x;
		ImGui::End();
	}

	void Press (const ImGuiID& Id)
	{
		Frames.Run([this] { Draw(); }, 2u);
		Frames.Activate(Id, [this] { Draw(); });
	}

	// "Not saved: ...", since another program wrote the file.
	void RefuseASave ()
	{
		World.SetDamage(0u, "24");
		World.ChangeOnDisk(0u, "99");
		EXPECT_EQ(World.Commands->WaitFor(World.Save({ 0u })).State, AssetCommandState_E::Refused);
	}

	test::ImGuiFrames_T Frames;
	test::documents::OpenDocuments_T World;
	editor::CommandLine_T Line;
	std::optional<editor::EditorDialog_D> Asked;
	bool bClosedNow = false;
	float Width = 800.0f;
	float Drawn = 0.0f;
	ImVec2 TextAt;
	ImGuiID Details = 0;
	ImGuiID Dismiss = 0;
	ImGuiID Close = 0;
};
}


TEST(CommandLineTest, WhatWentWellIsSaidForAWhileAndWhatIsAtWorkAsLongAsItTakes)
{
	LineWorld_T world("Рядок");
	EXPECT_TRUE(world.At(0.0).IsEmpty());
	world.World.SetDamage(0u, "24");
	world.World.bBusy = true;
	const uint64 save = world.World.Save({ 0u });
	EXPECT_EQ(world.At(1.0), "Saving Лук.frt");
	EXPECT_EQ(world.At(100.0), "Saving Лук.frt");
	EXPECT_EQ(world.At(101.0, true), "Finishing: Saving Лук.frt");
	world.World.bBusy = false;
	EXPECT_EQ(world.World.Commands->WaitFor(save).State, AssetCommandState_E::Applied);
	EXPECT_EQ(world.At(110.0, true), "Saved Лук.frt.") << "it is done: nothing is finished any more";
	EXPECT_FALSE(world.Line.IsRefused());
	EXPECT_EQ(world.At(110.0 + editor::CommandLine_T::kSeconds - 0.1), "Saved Лук.frt.");
	EXPECT_TRUE(world.At(110.0 + editor::CommandLine_T::kSeconds + 0.1).IsEmpty());
	// Another one that says the same is said again.
	world.World.SetDamage(0u, "25");
	(void)world.World.Commands->WaitFor(world.World.Save({ 0u }));
	EXPECT_EQ(world.At(200.0), "Saved Лук.frt.");
}

TEST(CommandLineTest, ARefusalStaysUntilItIsDismissedOrTheNextCommandEnds)
{
	LineWorld_T world("Відмова в рядку");
	world.RefuseASave();
	const FString refusal = world.At(0.0);
	EXPECT_TRUE(refusal.View().StartsWith("Not saved: Лук.frt: ")) << refusal.CStr();
	EXPECT_TRUE(world.Line.IsRefused());
	EXPECT_EQ(world.At(1000.0), refusal);

	world.Press(world.Details);
	ASSERT_TRUE(world.Asked.has_value());
	EXPECT_EQ(world.Asked->Text, refusal);
	ASSERT_EQ(world.Asked->Lines.size(), 1u);
	EXPECT_EQ(world.Asked->Lines.front().Subject, "/Project/Зброя/Лук.frt");
	EXPECT_FALSE(world.Asked->Lines.front().Refusal.IsEmpty());
	EXPECT_EQ(world.At(1001.0), refusal) << "looking at it does not take it away";

	world.Press(world.Dismiss);
	EXPECT_TRUE(world.At(1002.0).IsEmpty());

	(void)world.World.Commands->WaitFor(world.World.Save({ 0u }));
	EXPECT_TRUE(world.At(1003.0).View().StartsWith("Not saved"));
	world.World.SetDamage(1u, "25");
	EXPECT_TRUE(world.At(1004.0).IsEmpty()) << "an edit that went well";
}

// Between the key and the question the line is all that answers: it says what is being prepared, in the place of what the last
// command said, and offers nothing for it. What is at work comes first. (Fails when the line knows only what runs.)
TEST(CommandLineTest, WhatIsBeingPreparedIsSaidUntilItsQuestionIsThere)
{
	LineWorld_T world("Готується");
	world.RefuseASave();
	const FString refusal = world.At(0.0);
	world.Line.SetPreparing("Preparing: Delete 1 asset: Меч.frt");
	EXPECT_EQ(world.At(1.0), "Preparing: Delete 1 asset: Меч.frt");
	EXPECT_FALSE(world.Line.IsRefused()) << "that was another command";
	world.Press(world.Details);
	EXPECT_FALSE(world.Asked.has_value());
	world.Line.SetPreparing({});
	EXPECT_EQ(world.At(2.0), refusal) << "nobody has dismissed it";
	EXPECT_TRUE(world.Line.IsRefused());

	world.World.SetDamage(1u, "24");
	world.World.bBusy = true;
	const uint64 save = world.World.Save({ 1u });
	world.Line.SetPreparing("Preparing: Delete 1 asset: Меч.frt");
	EXPECT_EQ(world.At(3.0), "Saving Меч.frt");
	world.World.bBusy = false;
	(void)world.World.Commands->WaitFor(save);
}

// Who gives a command up before its question was there is told that nothing was done. It is no refusal, takes no other one away,
// and leaves the line to whatever comes next.
TEST(CommandLineTest, WhatWasGivenUpWhileItWasPreparedIsSaidForAWhile)
{
	constexpr double kSeconds = editor::CommandLine_T::kSeconds;
	LineWorld_T world("Передумали");
	world.RefuseASave();
	const FString refusal = world.At(0.0);
	world.Line.SetPreparing("Preparing: Delete 1 asset: Меч.frt");
	(void)world.At(1.0);
	world.Line.SetPreparing({});
	world.Line.SetCancelled("Not deleted: cancelled");
	EXPECT_EQ(world.At(2.0), "Not deleted: cancelled");
	EXPECT_FALSE(world.Line.IsRefused());
	world.Press(world.Details);
	EXPECT_FALSE(world.Asked.has_value());
	EXPECT_EQ(world.At(2.0 + kSeconds - 0.1), "Not deleted: cancelled");
	EXPECT_EQ(world.At(2.0 + kSeconds + 0.1), refusal);

	// The next one is prepared, and is given up too, or runs.
	world.Line.SetCancelled("Not deleted: cancelled");
	(void)world.At(20.0);
	world.Line.SetPreparing("Preparing: Delete 1 asset: Лук.frt");
	EXPECT_EQ(world.At(21.0), "Preparing: Delete 1 asset: Лук.frt");
	world.Line.SetPreparing({});
	EXPECT_EQ(world.At(22.0), refusal) << "that was the one before it";
	world.Line.SetCancelled("Not deleted: cancelled");
	EXPECT_EQ(world.At(23.0), "Not deleted: cancelled");
	world.World.SetDamage(1u, "24");
	world.World.bBusy = true;
	const uint64 save = world.World.Save({ 1u });
	EXPECT_EQ(world.At(24.0), "Saving Меч.frt");

	// While something else is at work it is said beside that, however far that comes meanwhile.
	world.Line.SetCancelled("Not deleted: cancelled");
	EXPECT_EQ(world.At(25.0), "Not deleted: cancelled. Saving Меч.frt");
	world.World.SetDamage(0u, "26");
	const uint64 second = world.World.Save({ 0u });
	const FString both = world.At(26.0);
	EXPECT_TRUE(both.View().StartsWith("Not deleted: cancelled. Saving Меч.frt (")) << both.CStr();
	EXPECT_EQ(world.At(25.0 + kSeconds + 0.1), both.View().RightChop(FStringView("Not deleted: cancelled. ").Len()));
	world.Line.SetCancelled("Not deleted: cancelled");
	(void)world.At(40.0);
	world.World.bBusy = false;
	(void)world.World.Commands->WaitFor(save);
	(void)world.World.Commands->WaitFor(second);
	(void)world.At(41.0);

	// It ends while that is said: its result has the rest of its time.
	world.World.SetDamage(1u, "27");
	world.World.bBusy = true;
	const uint64 last = world.World.Save({ 1u });
	EXPECT_EQ(world.At(60.0), "Saving Меч.frt");
	world.Line.SetCancelled("Not deleted: cancelled");
	(void)world.At(61.0);
	world.World.bBusy = false;
	(void)world.World.Commands->WaitFor(last);
	EXPECT_EQ(world.At(64.0), "Not deleted: cancelled");
	EXPECT_EQ(world.At(61.0 + kSeconds + 0.1), "Saved Меч.frt.");
}

TEST(CommandLineTest, WhatTheStartFinishedStaysUntilItIsDismissed)
{
	test::files::FileWorld_T world("Початок рядка");
	world.WriteProject();
	{
		// The editor before this one ended while it gave a picture another name.
		std::vector<SAssetOpStep> steps;
		for (const FStringView end : { ".png", ".png.meta" })
		{
			const FString from = FString::Format("/Project/Дерево{}", end);
			steps.push_back(test::meta::FileStep(
				EAssetOpStep::Move, from, world.Tree.Read(from), FString::Format("/Project/Дуб{}", end)));
		}
		const std::unique_ptr<CAssetWriter> writer = world.Tree.MakeWriter(true, &world.Tree.Vcs);
		writer->SetStopAfterStepForTest(1u);
		SAssetWriteReport report;
		(void)writer->Run(test::meta::MakeOp(std::move(steps)), report);
		ASSERT_TRUE(report.bLeftUnfinished);
	}
	world.Open();

	editor::CommandLine_T line([] (editor::EditorDialog_D, editor::DialogQueue_T::Answer_T) {}, [] {});
	const auto at = [&] (double Now)
	{
		line.Update(world.Commands.get(), false, Now);
		return line.GetText();
	};
	constexpr FStringView kSaid = "Finished what was interrupted: Rename Дерево.png to Дуб.png (2 files).";
	EXPECT_EQ(at(0.0), kSaid);
	EXPECT_FALSE(line.IsRefused());
	EXPECT_EQ(at(10.0 * editor::CommandLine_T::kSeconds), kSaid);

	test::ImGuiFrames_T frames;
	ImGuiID dismiss = 0u;
	const auto draw = [&]
	{
		ImGui::Begin("Панель");
		ImGui::PushID("##CommandLine");
		dismiss = ImGui::GetID(ui::kClearText);
		ImGui::PopID();
		line.Draw(world.Commands.get(), 800.0f);
		ImGui::End();
	};
	frames.Run(draw, 2u);
	frames.Activate(dismiss, draw);
	EXPECT_TRUE(at(1000.0).IsEmpty());
}

TEST(CommandLineTest, AnOperationThatWasEndedHalfwayStaysAsAWarningWithItsDetails)
{
	test::files::FileWorld_T world("Рядок застерігає");
	world.WriteProject();
	{
		std::vector<SAssetOpStep> steps;
		for (const FStringView end : { ".png", ".png.meta" })
		{
			const FString from = FString::Format("/Project/Дерево{}", end);
			steps.push_back(test::meta::FileStep(
				EAssetOpStep::Move, from, world.Tree.Read(from), FString::Format("/Project/Дуб{}", end)));
		}
		const std::unique_ptr<CAssetWriter> writer = world.Tree.MakeWriter(true, &world.Tree.Vcs);
		writer->SetStopAfterStepForTest(1u);
		SAssetWriteReport report;
		(void)writer->Run(test::meta::MakeOp(std::move(steps)), report);
		ASSERT_TRUE(report.bLeftUnfinished);
	}
	// Somebody puts the file back: nobody but a person goes on then.
	world.Tree.Write("/Project/Дерево.png", world.Tree.Read("/Project/Дуб.png"));
	world.Open();
	(void)world.Run(
		test::files::MakeCommand(AssetCommandKind_E::AbandonOperation, { test::files::OfPath("/Project") }));

	std::vector<editor::EditorDialog_D> asked;
	editor::CommandLine_T line([&asked] (editor::EditorDialog_D Dialog, editor::DialogQueue_T::Answer_T)
	{
		asked.push_back(std::move(Dialog));
	}, [] {});
	const auto at = [&] (double Now)
	{
		line.Update(world.Commands.get(), false, Now);
		return line.GetText();
	};
	constexpr FStringView kSaid =
		"Ended: Rename Дерево.png to Дуб.png (2 files). 1 file is both at its old place and at its new one, 1 was not moved.";
	EXPECT_EQ(at(0.0), kSaid);
	EXPECT_TRUE(line.IsWarning());
	EXPECT_FALSE(line.IsRefused());
	EXPECT_EQ(at(10.0 * editor::CommandLine_T::kSeconds), kSaid);

	test::ImGuiFrames_T frames;
	ImGuiID details = 0u;
	const auto draw = [&]
	{
		ImGui::Begin("Панель");
		ImGui::PushID("##CommandLine");
		details = ImGui::GetID("Details");
		ImGui::PopID();
		line.Draw(world.Commands.get(), 800.0f);
		ImGui::End();
	};
	frames.Run(draw, 2u);
	frames.Activate(details, draw);
	ASSERT_EQ(asked.size(), 1u);
	EXPECT_EQ(asked[0].Title, "What is left");
	EXPECT_FALSE(asked[0].Lines.empty());
}

TEST(CommandLineTest, WhileTheEditorWaitsItCanBeToldToCloseNow)
{
	LineWorld_T world("Закрити зараз");
	world.World.SetDamage(0u, "24");
	world.World.bBusy = true;
	(void)world.World.Save({ 0u });
	(void)world.At(0.0);
	world.Press(world.Close);
	EXPECT_FALSE(world.bClosedNow) << "nobody closes the editor: there is no such button";
	const FString said = world.At(1.0, true);
	world.Press(world.Close);
	EXPECT_TRUE(world.bClosedNow);
	// Told so, it goes on saying what is at work, and offers nothing twice. (Fails when the button stays.)
	world.bClosedNow = false;
	EXPECT_EQ(world.At(2.0, true, true), said);
	EXPECT_TRUE(said.StartsWith("Finishing: ")) << said.CStr();
	world.Press(world.Close);
	EXPECT_FALSE(world.bClosedNow);
}

TEST(CommandLineTest, ItKeepsToItsWidth)
{
	LineWorld_T world("Вузько");
	world.RefuseASave();
	ASSERT_FALSE(world.At(0.0).IsEmpty());
	world.Width = 4000.0f;
	world.Frames.Run([&world] { world.Draw(); }, 2u);
	const float whole = world.Drawn;
	ASSERT_GT(whole, 300.0f);
	world.Width = 250.0f;
	world.Frames.Run([&world] { world.Draw(); }, 2u);
	EXPECT_LE(world.Drawn, 250.5f);
	EXPECT_GT(world.Drawn, 200.0f) << "it uses the room that it has";
}

// What the line has no room for is read in its tooltip, so that wraps, and ends at the edge of the window with any scale of the
// text. (Fails for one line as wide as the text is.)
TEST(CommandLineTest, TheTooltipOfWhatIsCutStaysInTheWindow)
{
	for (const float scale : { 1.0f, 1.5f, 2.0f })
	{
		SCOPED_TRACE(scale);
		LineWorld_T world("Підказка");
		ImGui::GetStyle().FontScaleMain = scale;
		FString text = "Preparing: Move";
		for (uint32 i = 0u; i < 40u; ++i)
		{
			text += FString::Format(" /Project/Дуже/Довга/Дорога/Файл_{}.png", i);
		}
		world.Line.SetPreparing(text);
		ASSERT_EQ(world.At(1.0), text);
		world.Width = 250.0f;
		const auto draw = [&world] { world.Draw(); };
		world.Frames.Run(draw, 2u);
		ImGui::GetIO().AddMousePosEvent(world.TextAt.x + 100.0f, world.TextAt.y + 5.0f);
		world.Frames.Run(draw, 120u);
		const ImGuiWindow* tooltip = nullptr;
		for (const ImGuiWindow* const window : ImGui::GetCurrentContext()->Windows)
		{
			if (window->Active && !window->Hidden && (window->Flags & ImGuiWindowFlags_Tooltip) != 0)
			{
				tooltip = window;
			}
		}
		ASSERT_NE(tooltip, nullptr);
		const ImVec2 display = ImGui::GetIO().DisplaySize;
		EXPECT_GE(tooltip->Pos.x, 0.0f);
		EXPECT_GE(tooltip->Pos.y, 0.0f);
		EXPECT_LE(tooltip->Pos.x + tooltip->Size.x, display.x);
		EXPECT_LE(tooltip->Pos.y + tooltip->Size.y, display.y);
		EXPECT_LE(tooltip->ContentSize.x, tooltip->Size.x) << "nothing of it is cut";
		EXPECT_GT(tooltip->ContentSize.y, 3.0f * ImGui::GetTextLineHeight());
	}
}

// The file is named in the text already. A second line that says the same looks like a second reason.
TEST(CommandLineTest, TheDetailsOfARefusalSayNothingTwice)
{
	test::files::FileWorld_T world("Двічі");
	world.WriteProject();
	world.Open();
	std::optional<editor::EditorDialog_D> asked;
	editor::CommandLine_T line(
		[&asked] (editor::EditorDialog_D Dialog, editor::DialogQueue_T::Answer_T) { asked = std::move(Dialog); },
		[] {});
	{
		const std::ifstream holder(world.Tree.Abs("/Project/Дерево.png"), std::ios::binary);
		ASSERT_TRUE(holder.is_open());
		(void)world.Run(
			test::files::MakeCommand(AssetCommandKind_E::Move, { test::files::OfAsset(1u, "/Project/Кора.png") }));
	}
	line.Update(world.Commands.get(), false, 1.0);
	EXPECT_EQ(line.GetText(), "Not renamed: another program has '/Project/Дерево.png' open");
	test::ImGuiFrames_T frames;
	ImGuiID details = 0u;
	const auto draw = [&]
	{
		ImGui::Begin("Панель");
		ImGui::PushID("##CommandLine");
		details = ImGui::GetID("Details");
		ImGui::PopID();
		line.Draw(world.Commands.get(), 800.0f);
		ImGui::End();
	};
	frames.Run(draw, 2u);
	frames.Activate(details, draw);
	ASSERT_TRUE(asked.has_value());
	EXPECT_EQ(asked->Text, line.GetText());
	EXPECT_TRUE(asked->Lines.empty());
}
#endif
