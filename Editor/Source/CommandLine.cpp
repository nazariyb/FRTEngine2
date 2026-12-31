#include "CommandLine.h"

#include <algorithm>
#include <iterator>
#include <utility>

#include "imgui.h"
#include "imgui_internal.h"   // a text cut with an ellipsis

#include "UI/Assets/AssetStyle.h"
#include "UI/ImGuiString.h"
#include "Unicode/DisplayText.h"


namespace frt::editor
{
namespace
{
const ImVec4 kDoneColor(0.55f, 0.85f, 0.55f, 1.0f);

// The buttons behind the text, from left to right.
enum class LineAction_E : uint8
{
	Undo,
	Details,
	Dismiss,
	CloseNow,
	Count,
};


// The text in at most Width pixels, whole in its tooltip when it does not fit.
void DrawCutText (const FString& Text, const ImVec4& Color, float Width)
{
	const ImVec2 size = ImGui::CalcTextSize(Text.CStr());
	ImGui::PushStyleColor(ImGuiCol_Text, Color);
	if (size.x <= Width)
	{
		ImGui::TextUnformatted(Text.CStr());
	}
	else
	{
		const ImVec2 min = ImGui::GetCursorScreenPos();
		const ImVec2 max(min.x + Width, min.y + size.y);
		ImGui::Dummy(ImVec2(Width, size.y));
		ImGui::RenderTextEllipsis(ImGui::GetWindowDrawList(), min, max, max.x, Text.CStr(), nullptr, &size);
	}
	ImGui::PopStyleColor();
	if (size.x > Width && ImGui::BeginItemTooltip())
	{
		// Wide enough to read, and never wider than the window: ImGui moves a tooltip into it, but cuts one that is too wide.
		const float most = ImGui::GetMainViewport()->WorkSize.x - 2.0f * ImGui::GetStyle().WindowPadding.x;
		ImGui::PushTextWrapPos(std::min(40.0f * ImGui::GetFontSize(), most));
		ImGui::TextUnformatted(Text.CStr());
		ImGui::PopTextWrapPos();
		ImGui::EndTooltip();
	}
}
}


CommandLine_T::CommandLine_T (Ask_T InAsk, std::function<void()> InCloseNow)
	: Ask(std::move(InAsk))
	, CloseNow(std::move(InCloseNow))
{}

void CommandLine_T::Update (const assets::AssetCommands_T* Commands, bool bInFinishing, double Now, bool bInClosingNow)
{
	const assets::AssetCommandStatus_D status =
		Commands != nullptr ? Commands->GetStatus() : assets::AssetCommandStatus_D {};
	bool bNowRunning = false;
	if (status.Ticket != 0u)
	{
		const assets::AssetCommandState_E state = Commands->GetOutcome(status.Ticket).State;
		bNowRunning = state == assets::AssetCommandState_E::Queued || state == assets::AssetCommandState_E::Running;
	}
	if (status != Status || bNowRunning != bRunning)
	{
		// The next command leaves nothing of what was given up before it. One that was at work already only goes on.
		CancelledSince = status.Ticket != 0u && status.Ticket != Status.Ticket ? -kSeconds : CancelledSince;
		Status = status;
		bRunning = bNowRunning;
		Since = Now;
	}
	if (std::exchange(bCancelledNow, false))
	{
		CancelledSince = Now;
	}
	else if (!Preparing.IsEmpty() || Now - CancelledSince >= kSeconds)
	{
		Cancelled.Clear();
	}
	bFinishing = bInFinishing;
	bClosingNow = bInClosingNow;
	bPreparing = !bRunning && (!Preparing.IsEmpty() || !Cancelled.IsEmpty());
	Text = !bPreparing ? FString() : !Preparing.IsEmpty() ? Preparing : Cancelled;
	const bool bSaid = Status.Ticket != 0u && (bRunning || Status.bRefused || Status.bWarns || Now - Since < kSeconds);
	if (!bPreparing && (Status.bOfStart || bSaid))
	{
		Text = bFinishing && bRunning ? FString::Format("Finishing: {}", Status.Text) : Status.Text;
		// Whoever gave something up is answered at once, and what is at work stays in the line.
		Text = bRunning && !Cancelled.IsEmpty() ? FString::Format("{}. {}", Cancelled, Text) : Text;
	}
}

void CommandLine_T::Draw (assets::AssetCommands_T* Commands, float Width)
{
	if (Text.IsEmpty() || Commands == nullptr)
	{
		return;
	}
	const std::pair<const char*, bool> actions[] = {
		{ "Undo", Status.bCanUndo && !bRunning && !bPreparing },
		{ "Details", IsRefused() || IsWarning() },
		{ ui::kClearText, IsRefused() || IsWarning() || (Status.bOfStart && !bPreparing) },
		{ "Close now", bFinishing && bRunning && !bClosingNow },
	};
	static_assert(std::size(actions) == static_cast<size_t>(LineAction_E::Count));
	const ImGuiStyle& style = ImGui::GetStyle();
	float room = Width;
	for (const auto& [label, bShown] : actions)
	{
		room -= bShown ? style.ItemSpacing.x + ImGui::CalcTextSize(label).x + 2.0f * style.FramePadding.x : 0.0f;
	}
	ImGui::PushID("##CommandLine");
	// A click here leaves the focus, and with it the keys, with the panel that has it.
	ImGui::PushItemFlag(ImGuiItemFlags_NoFocus, true);
	ImGui::AlignTextToFramePadding();
	DrawCutText(
		Text,
		IsRefused() ? ui::kErrorColor
			: IsWarning() ? ui::kWarningColor
			: bRunning || bPreparing ? ui::kPendingColor
			: kDoneColor,
		std::max(room, ImGui::GetFontSize()));
	LineAction_E pressed = LineAction_E::Count;
	for (uint32 i = 0u; i < std::size(actions); ++i)
	{
		if (actions[i].second)
		{
			ImGui::SameLine();
			pressed = ImGui::SmallButton(actions[i].first) ? static_cast<LineAction_E>(i) : pressed;
		}
	}
	ImGui::PopItemFlag();
	ImGui::PopID();
	switch (pressed)
	{
		case LineAction_E::Undo: Commands->Undo(); break;
		case LineAction_E::Details: ShowDetails(*Commands); break;
		case LineAction_E::Dismiss: Commands->DismissStatus(); break;
		case LineAction_E::CloseNow: CloseNow(); break;
		case LineAction_E::Count: break;
	}
}

void CommandLine_T::ShowDetails (const assets::AssetCommands_T& Commands) const
{
	EditorDialog_D dialog;
	dialog.Title = Status.bWarns ? "What is left" : "What was refused";
	dialog.Text = Status.Text;
	const std::vector<SDiagnostic> problems = Commands.GetOutcome(Status.Ticket).Problems;
	for (const SDiagnostic& problem : problems)
	{
		// It is about no file, or names its file itself, and the text has it.
		const bool bNamesIt =
			problems.size() == 1u && problem.Message.Contains(unicode::ToDisplayText(problem.Subject));
		if (problem.Subject.IsEmpty()
			? Status.Text.View().StartsWith(problem.Message)
			: bNamesIt && Status.Text.Contains(problem.Message))
		{
			continue;
		}
		assets::PlanChoice_D& line = dialog.Lines.emplace_back();
		line.Subject = problem.Subject;
		line.Refusal = problem.Message;
	}
	dialog.Buttons = { { "Close" } };
	Ask(std::move(dialog), {});
}
}
