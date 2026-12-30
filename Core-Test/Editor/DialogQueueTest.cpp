// The editor's dialogs (Editor/Source/DialogQueue.h), drawn without a device and answered by the keyboard. Invariants:
// - one dialog at a time, in the order they were asked, and an answer may ask the next one;
// - the focus starts on the first button that can be pressed, or on the last where the first one discards something; Enter
//   presses it, Esc always the last;
// - whoever asked hears of every tick, and of the list as it was before the first one;
// - in a scripted run the dialog is drawn for two frames and takes the answer that was given for it, as data: the ticks,
//   then the button; without an answer, or with one that it does not know, its last button;
// - a name, a menu and a tick are heard of as the ticks of the list are; Esc closes what is open over the dialog first;
// - a dialog that is taken away answers nothing, and the next one begins as any other;
// - whatever the names and lists in it, its fields and buttons stand inside the window.
#include <gtest/gtest.h>

#include "BuildConfig.h"

#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)
#include <vector>

#include "TestCommon.h"
#include "UI/ImGuiTestUtils.h"

#include "DialogQueue.h"

using namespace frt;
using editor::DialogAnswer_D;
using editor::DialogQueue_T;
using editor::EditorDialog_D;


namespace
{
EditorDialog_D MakeDialog (FStringView Title, bool bFirstDiscards = false)
{
	EditorDialog_D dialog;
	dialog.Title = FString(Title);
	dialog.Buttons = { { "Так", {}, bFirstDiscards }, { "Інакше" }, { "Скасувати" } };
	return dialog;
}


// A queue in frames of its own, and what was answered.
struct DialogWorld_T
{
	void Ask (EditorDialog_D Dialog, DialogQueue_T::Change_T OnChanged = {})
	{
		Queue.Ask(std::move(Dialog), [this] (const EditorDialog_D& Answered, uint32 Button)
		{
			Answers.push_back(FString::Format("{}: {}", Answered.Title, Answered.Buttons[Button].Label));
			Last = Answered;
		}, std::move(OnChanged));
	}

	void Run (uint32 Count = 1u)
	{
		Frames.Run([this] { Queue.Draw(bUnattended); }, Count);
	}

	void Press (ImGuiKey Key)
	{
		Frames.Press(Key, [this] { Queue.Draw(bUnattended); });
	}

	test::ImGuiFrames_T Frames;
	DialogQueue_T Queue;
	std::vector<FString> Answers;
	EditorDialog_D Last;
	bool bUnattended = false;
};


using Answers_T = std::vector<FString>;

// The list of the dialog that is shown; null: it has none.
[[nodiscard]] const ImGuiWindow* FindList ()
{
	for (const ImGuiWindow* window : ImGui::GetCurrentContext()->Windows)
	{
		if (window->WasActive && FStringView(window->Name).Contains("##lines"))
		{
			return window;
		}
	}
	return nullptr;
}

// How far it scrolls; negative when there is none.
[[nodiscard]] float GetListScroll ()
{
	const ImGuiWindow* const list = FindList();
	return list != nullptr ? list->ScrollMax.y : -1.0f;
}

// The window of the dialog that is shown.
[[nodiscard]] ImGuiWindow& GetDialogWindow ()
{
	ImGuiWindow* const window = ImGui::FindWindowByName("###EditorDialog");
	frt_assert(window != nullptr);
	return *window;
}
}


TEST(DialogQueueTest, EnterPressesTheFirstButtonAndEscTheLast)
{
	DialogWorld_T world;
	world.Ask(MakeDialog("Перший"));
	world.Ask(MakeDialog("Другий"));
	world.Run(3u);
	EXPECT_TRUE(world.Queue.IsOpen());
	EXPECT_TRUE(world.Answers.empty()) << "nobody has pressed anything";
	world.Press(ImGuiKey_Enter);
	EXPECT_EQ(world.Answers, (Answers_T { "Перший: Так" })) << "one press answers one dialog";
	world.Run(3u);
	EXPECT_TRUE(world.Queue.IsOpen()) << "the second waited for the first";
	world.Press(ImGuiKey_Escape);
	EXPECT_EQ(world.Answers, (Answers_T { "Перший: Так", "Другий: Скасувати" }));
	world.Run(3u);
	EXPECT_FALSE(world.Queue.IsOpen());
	EXPECT_FALSE(ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel));
}

TEST(DialogQueueTest, EnterDeletesNothingAndPressesNoButtonThatIsRefused)
{
	DialogWorld_T world;
	world.Ask(MakeDialog("Видалити?", true));
	world.Run(3u);
	world.Press(ImGuiKey_Enter);
	EXPECT_EQ(world.Answers, (Answers_T { "Видалити?: Скасувати" }));

	EditorDialog_D refused = MakeDialog("Перенести");
	refused.Buttons[0].Refusal = "the name is taken";
	world.Ask(std::move(refused));
	world.Run(3u);
	world.Press(ImGuiKey_Enter);
	EXPECT_EQ(world.Answers.back(), "Перенести: Інакше");
}

TEST(DialogQueueTest, AnAnswerMayAskTheNextQuestion)
{
	DialogWorld_T world;
	uint32 asked = 0u;
	const DialogQueue_T::Answer_T again = [&] (const EditorDialog_D&, uint32)
	{
		++asked;
		world.Ask(MakeDialog("Ще раз"));
	};
	world.Queue.Ask(MakeDialog("Перший"), again);
	world.Run(3u);
	world.Press(ImGuiKey_Enter);
	world.Run(3u);
	EXPECT_EQ(asked, 1u);
	ASSERT_TRUE(world.Queue.IsOpen());
	world.Press(ImGuiKey_Enter);
	EXPECT_EQ(world.Answers, (Answers_T { "Ще раз: Так" })) << "its first button has the focus, as in any other";
}

TEST(DialogQueueTest, WhoeverAskedHearsOfEveryTick)
{
	DialogWorld_T world;
	EditorDialog_D dialog = MakeDialog("Зберегти?");
	dialog.bTicks = true;
	dialog.Lines.resize(2u);
	dialog.Lines[0].Subject = "/Project/Лук.frt";
	dialog.Lines[1].Subject = "/Project/Меч.frt";
	std::vector<bool> ticks;
	world.Ask(std::move(dialog), [&ticks] (EditorDialog_D& Changed)
	{
		ticks.push_back(Changed.Lines[1].bSelected);
		Changed.Notes = { Changed.Lines[1].bSelected ? FString("нічого") : FString("Меч") };
	});
	world.Run(3u);
	EXPECT_EQ(ticks, (std::vector<bool> { true })) << "once, before the first tick";
	// The second line's tick.
	const ImGuiWindow* lines = nullptr;
	for (const ImGuiWindow* window : GImGui->Windows)
	{
		lines = window->ParentWindow != nullptr && FStringView(window->Name).Contains("##lines") ? window : lines;
	}
	ASSERT_NE(lines, nullptr);
	const int line = 1;
	const ImGuiID tick = ImHashStr("##tick", 0, ImHashData(&line, sizeof(line), lines->ID));
	world.Frames.Activate(tick, [&world] { world.Queue.Draw(false); });
	EXPECT_EQ(ticks, (std::vector<bool> { true, false }));
	world.Press(ImGuiKey_Escape);
	EXPECT_FALSE(world.Last.Lines[1].bSelected);
	EXPECT_TRUE(world.Last.Lines[0].bSelected);
	EXPECT_EQ(world.Last.Notes, (std::vector<FString> { "Меч" }));
}

TEST(DialogQueueTest, AScriptedRunGivesItsAnswerAsDataOnceTheDialogWasDrawn)
{
	DialogWorld_T world;
	world.bUnattended = true;
	EditorDialog_D dialog = MakeDialog("Зберегти?");
	dialog.Lines.resize(2u);
	dialog.Lines[0].Subject = "/Project/Лук.frt";
	dialog.Lines[1].Subject = "/Project/Меч.frt";
	dialog.Lines[1].Proposed = "Меч.frt";
	world.Queue.Answer(
		{ "Інакше", { { .Subject = "/Project/Меч.frt", .Proposed = "Шабля.frt", .bSelected = false } } });
	EXPECT_TRUE(world.Queue.HasAnswer());
	world.Ask(dialog);
	world.Run();
	EXPECT_TRUE(world.Answers.empty()) << "a frame shows it first";
	world.Run();
	EXPECT_EQ(world.Answers, (Answers_T { "Зберегти?: Інакше" }));
	EXPECT_TRUE(world.Last.Lines[0].bSelected);
	EXPECT_FALSE(world.Last.Lines[1].bSelected);
	EXPECT_EQ(world.Last.Lines[1].Proposed, "Шабля.frt");
	EXPECT_FALSE(world.Queue.HasAnswer());

	world.Ask(dialog);
	world.Run(2u);
	EXPECT_EQ(world.Answers.back(), "Зберегти?: Скасувати") << "nobody answers it";

	EditorDialog_D refused = dialog;
	refused.Buttons[0].Refusal = "the name is taken";
	world.Queue.Answer({ "Так", {} });
	world.Ask(refused);
	world.Run(2u);
	EXPECT_EQ(world.Answers.back(), "Зберегти?: Скасувати") << "nobody could press that button";
	EXPECT_FALSE(world.Queue.IsOpen());
}

TEST(DialogQueueTest, AListIsAsTallAsItsLinesUntilItScrolls)
{
	DialogWorld_T world;
	EditorDialog_D dialog = MakeDialog("Список");
	dialog.bTicks = true;
	dialog.Lines.resize(3u);
	for (assets::PlanChoice_D& line : dialog.Lines)
	{
		line.Subject = "/Project/Лук.frt";
		line.Refusal = FString::Repeat("another program changed the file since it was read, and it ", 4u);
	}
	world.Ask(dialog);
	world.Run(4u);
	EXPECT_EQ(GetListScroll(), 0.0f) << "a reason in several lines is seen whole";
	world.Press(ImGuiKey_Escape);

	dialog.Lines.resize(40u);
	world.Ask(dialog);
	world.Run(4u);
	EXPECT_GT(GetListScroll(), 0.0f);
}

TEST(DialogQueueTest, LongListsLeaveTheButtonsInsideTheWindow)
{
	DialogWorld_T world;
	EditorDialog_D dialog = MakeDialog("Перенести");
	dialog.Notes = { "Перше.", "Друге." };
	dialog.Lists.resize(3u);
	for (editor::DialogList_D& list : dialog.Lists)
	{
		list.Text = "Ці файли:";
		list.Lines.resize(30u, { "Лук.frt", "Icon" });
	}
	dialog.Lists[1].Lines.resize(2u);
	const auto show = [&] (float Height)
	{
		ImGui::GetIO().DisplaySize = ImVec2(1280.0f, Height);
		world.Ask(dialog);
		world.Run(5u);
		const ImGuiWindow& window = GetDialogWindow();
		EXPECT_EQ(window.ScrollMax.y, 0.0f) << "the buttons are seen without scrolling, at " << Height;
		std::vector<float> heights;
		for (const ImGuiWindow* child : ImGui::GetCurrentContext()->Windows)
		{
			if (child->WasActive && child->ParentWindow == &window)
			{
				heights.push_back(child->Size.y);
			}
		}
		world.Press(ImGuiKey_Escape);
		return heights;
	};
	const std::vector<float> tall = show(900.0f);
	const std::vector<float> low = show(400.0f);
	ASSERT_EQ(tall.size(), 3u);
	ASSERT_EQ(low.size(), 3u);
	EXPECT_LT(low[0], tall[0]);
	EXPECT_EQ(low[0], low[2]);
	EXPECT_EQ(low[1], tall[1]) << "a short one stays whole";
}

TEST(DialogQueueTest, ALongLineIsCutAndItsOptionsStandBelowEachOther)
{
	DialogWorld_T world;
	EditorDialog_D dialog = MakeDialog("Список");
	const FString name = FString::Format("{}.png", FString::Repeat("Дуже_довга_назва_", 12u));
	dialog.Lines.resize(3u);
	dialog.Choices.resize(3u);
	for (size_t i = 0u; i < dialog.Lines.size(); ++i)
	{
		dialog.Lines[i].Subject = FString::Format("/Project/{}", name);
		dialog.Lines[i].Proposed = FString::Format("/Project/Images/{}", name);
		dialog.Choices[i].Text = "already here:";
	}
	dialog.Choices[1].Label = name;
	dialog.Choices[2].Options = { "Replace its contents", FString::Format("Keep both, as {}", name), "Skip" };
	dialog.Choices[2].Chosen = 0u;
	world.Ask(dialog);
	world.Run(4u);
	const ImGuiWindow* list = FindList();
	ASSERT_NE(list, nullptr);
	EXPECT_LE(list->ContentSize.x, list->InnerRect.GetWidth()) << "nothing is out of sight";
	EXPECT_EQ(GetListScroll(), 0.0f);
	const float height = list->ContentSize.y;
	world.Press(ImGuiKey_Escape);

	// Short ones stand beside each other.
	dialog.Choices[2].Options[1] = "Keep both";
	world.Ask(dialog);
	world.Run(4u);
	list = FindList();
	ASSERT_NE(list, nullptr);
	EXPECT_LT(list->ContentSize.y, height);
	EXPECT_EQ(GetListScroll(), 0.0f);
}

TEST(DialogQueueTest, ALongNameLeavesTheFieldsInsideTheDialog)
{
	DialogWorld_T world;
	const FString name = FString::Repeat("Довга_назва", 8u);
	EditorDialog_D dialog = MakeDialog(FString::Format("Замінити {}", name));
	dialog.Name = editor::DialogName_D { FString::Format("Дублювати /Project/{} як", name), "Лук", {} };
	dialog.Pick = editor::DialogPick_D { FString::Format("Замінити {} на", name), false };
	dialog.Pick->bAbove = true;
	dialog.Pick->Picked = { assets::SGuid::NewRandom(), 0u };
	dialog.Pick->PickedText = name;
	dialog.Text = "у 3 файлах:";
	world.Ask(dialog);
	world.Run(4u);
	const ImGuiWindow& window = GetDialogWindow();
	EXPECT_LE(window.ContentSize.x, window.WorkRect.GetWidth() + 0.5f) << "nothing is out of reach";
	EXPECT_LT(ImGui::CalcTextSize(window.Name, nullptr, true).x, window.Size.x);
	world.Press(ImGuiKey_Escape);

	// Without a sentence what comes next has a line of its own too.
	dialog.Text = FString();
	world.Ask(dialog);
	world.Run(4u);
	const float height = GetDialogWindow().ContentSize.y;
	world.Press(ImGuiKey_Escape);
	dialog.Notes.emplace_back("Два");
	world.Ask(dialog);
	world.Run(4u);
	EXPECT_GT(GetDialogWindow().ContentSize.y, height + ImGui::GetTextLineHeight());
}

TEST(DialogQueueTest, ANameIsTypedAndEnterInItPressesTheFirstButton)
{
	DialogWorld_T world;
	EditorDialog_D dialog = MakeDialog("Дублювати");
	dialog.Name = editor::DialogName_D { "Дублювати як", "Лук_1", {} };
	std::vector<FString> heard;
	world.Ask(dialog, [&heard] (EditorDialog_D& Changed)
	{
		heard.push_back(Changed.Name->Value);
		Changed.Buttons[0].Refusal =
			Changed.Name->Value == FStringView("Лук") ? FString("the name is taken") : FString();
	});
	world.Run(3u);
	const auto draw = [&world] { world.Queue.Draw(false); };
	world.Frames.Activate(GetDialogWindow().GetID("##name"), draw);
	world.Frames.Type("Меч", draw);
	EXPECT_EQ(heard, (Answers_T { "Лук_1", "Меч" })) << "typing takes the place of the name that was offered";
	world.Press(ImGuiKey_Enter);
	EXPECT_EQ(world.Answers, (Answers_T { "Дублювати: Так" }));
	EXPECT_EQ(world.Last.Name->Value, "Меч");

	// Of a name that is refused Enter only leaves the field.
	dialog.Name->Value = "Лук";
	dialog.Buttons = { { "Так", "the name is taken" }, { "Скасувати" } };
	world.Ask(dialog);
	world.Run(3u);
	world.Frames.Activate(GetDialogWindow().GetID("##name"), draw);
	world.Press(ImGuiKey_Enter);
	EXPECT_EQ(world.Answers.size(), 1u);
	EXPECT_TRUE(world.Queue.IsOpen());
}

TEST(DialogQueueTest, EscClosesAnOpenMenuBeforeTheDialog)
{
	DialogWorld_T world;
	EditorDialog_D dialog = MakeDialog("Таблиця");
	dialog.Menus = { { "Delimiter", { ",", ";", "Tab" }, 1u } };
	dialog.Check = editor::DialogCheck_D { "Видалити решту", false };
	std::vector<FString> heard;
	world.Ask(dialog, [&heard] (EditorDialog_D& Changed)
	{
		heard.push_back(FString::Format("{} {}", Changed.Menus[0].Chosen, Changed.Check->bSet ? "x" : "-"));
	});
	world.Run(3u);
	const auto draw = [&world] { world.Queue.Draw(false); };
	const ImGuiID menu = ImHashStr("##menu", 0u, GetDialogWindow().GetID("Delimiter"));
	world.Frames.Activate(menu, draw);
	EXPECT_EQ(ImGui::GetCurrentContext()->OpenPopupStack.Size, 2) << "the menu is open over the dialog";
	world.Press(ImGuiKey_Escape);
	EXPECT_TRUE(world.Answers.empty());
	EXPECT_EQ(ImGui::GetCurrentContext()->OpenPopupStack.Size, 1);
	world.Frames.Activate(menu, draw);
	world.Press(ImGuiKey_DownArrow);
	world.Press(ImGuiKey_Enter);
	world.Frames.Activate(GetDialogWindow().GetID("Видалити решту"), draw);
	EXPECT_EQ(heard, (Answers_T { "1 -", "2 -", "2 x" }));
	world.Press(ImGuiKey_Escape);
	EXPECT_EQ(world.Answers, (Answers_T { "Таблиця: Скасувати" }));
}

TEST(DialogQueueTest, ADialogThatIsTakenAwayAnswersNothing)
{
	DialogWorld_T world;
	const uint64 first = world.Queue.Ask(MakeDialog("Перший"), [] (const EditorDialog_D&, uint32) { FAIL(); });
	world.Run(3u);
	world.Press(ImGuiKey_RightArrow);
	ASSERT_NE(world.Queue.Find(first), nullptr);
	world.Queue.Drop(first);
	EXPECT_EQ(world.Queue.Find(first), nullptr);
	world.Ask(MakeDialog("Другий"));
	world.Run(3u);
	world.Press(ImGuiKey_Enter);
	EXPECT_EQ(world.Answers, (Answers_T { "Другий: Так" })) << "the focus is not where the other dialog had it";

	const uint64 last = world.Queue.Ask(MakeDialog("Третій"), [] (const EditorDialog_D&, uint32) { FAIL(); });
	world.Run(3u);
	world.Queue.Drop(last);
	world.Run(3u);
	EXPECT_FALSE(ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel))
		<< "nothing is left to swallow the clicks";
}

TEST(DialogQueueTest, NothingIsPressedWhileTheDialogIsBusy)
{
	DialogWorld_T world;
	world.Ask(MakeDialog("Перенести"));
	world.Run(3u);
	world.Queue.Find(1u)->bBusy = true;
	world.Press(ImGuiKey_Enter);
	EXPECT_TRUE(world.Answers.empty());
	world.Press(ImGuiKey_Escape);
	EXPECT_EQ(world.Answers, (Answers_T { "Перенести: Скасувати" })) << "it can be given up at any time";

	// A scripted answer waits for it too.
	world.bUnattended = true;
	world.Queue.Answer({ "Так" });
	world.Ask(MakeDialog("Перенести"));
	world.Queue.Find(2u)->bBusy = true;
	world.Run(5u);
	EXPECT_EQ(world.Answers.size(), 1u);
	world.Queue.Find(2u)->bBusy = false;
	world.Run();
	EXPECT_EQ(world.Answers.back(), "Перенести: Так");
}

// Nobody can have an answer to what is still being found out: no key does anything in it but Esc, neither to a button nor to what
// stands above them, and the usual button has the keyboard as soon as it can be pressed.
TEST(DialogQueueTest, ADialogThatBeginsBusyTakesNoKeyUntilItIsReady)
{
	DialogWorld_T world;
	EditorDialog_D dialog = MakeDialog("Замінити");
	dialog.bBusy = true;
	dialog.Check = editor::DialogCheck_D { "Також у коді", false };
	world.Ask(dialog);
	world.Run(3u);
	for (const ImGuiKey key :
		{ ImGuiKey_Enter, ImGuiKey_Space, ImGuiKey_DownArrow, ImGuiKey_Space, ImGuiKey_Tab, ImGuiKey_Enter })
	{
		world.Press(key);
		ASSERT_TRUE(world.Answers.empty()) << ImGui::GetKeyName(key);
		ASSERT_FALSE(world.Queue.Find(1u)->Check->bSet) << ImGui::GetKeyName(key);
	}
	world.Queue.Find(1u)->bBusy = false;
	world.Run(2u);
	world.Press(ImGuiKey_Enter);
	EXPECT_EQ(world.Answers, (Answers_T { "Замінити: Так" }));

	world.Ask(dialog);
	world.Run(3u);
	world.Press(ImGuiKey_Escape);
	EXPECT_EQ(world.Answers.back(), "Замінити: Скасувати");
}

TEST(DialogQueueTest, AScriptedAnswerFillsInTheFields)
{
	DialogWorld_T world;
	world.bUnattended = true;
	EditorDialog_D dialog = MakeDialog("Таблиця");
	dialog.Name = editor::DialogName_D { "Дублювати як", "Лук_1", {} };
	dialog.Menus = { { "Delimiter", { ",", ";" }, 0u }, { "Decimal sign", { ".", "," }, 0u } };
	dialog.Check = editor::DialogCheck_D { "Видалити решту", false };
	dialog.Lines.resize(1u);
	dialog.Lines[0].Subject = "material:Шкіра";
	dialog.Choices = { { "is now", { "material:A", "material:B" }, ~0u, true } };
	DialogAnswer_D answer;
	answer.Button = "Так";
	answer.Name = "Меч";
	answer.Menus = { { "Decimal sign", {}, 1u } };
	answer.Check = true;
	answer.Lines = { { .Subject = "material:Шкіра", .Proposed = "material:B" } };
	world.Queue.Answer(answer);
	world.Ask(dialog);
	world.Run(2u);
	ASSERT_EQ(world.Answers, (Answers_T { "Таблиця: Так" }));
	EXPECT_EQ(world.Last.Name->Value, "Меч");
	EXPECT_EQ(world.Last.Menus[0].Chosen, 0u);
	EXPECT_EQ(world.Last.Menus[1].Chosen, 1u);
	EXPECT_TRUE(world.Last.Check->bSet);
	EXPECT_EQ(world.Last.Choices[0].Chosen, 1u);
}
#endif
