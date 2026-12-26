#include "DialogQueue.h"

#include <algorithm>
#include <cstdio>
#include <optional>
#include <utility>

#include "imgui.h"

#include "UI/Assets/AssetStyle.h"
#include "UI/ImGuiString.h"
#include "Unicode/DisplayText.h"


namespace frt::editor
{
namespace
{
// Behind the title in the window's name: one id for all dialogs, whatever they are called.
constexpr const char* kPopupId = "###EditorDialog";
// A dialog's size is known after its first frame, which shows nothing.
constexpr uint32 kUnattendedFrames = 2u;

// Whether the tick was changed.
bool DrawLine (assets::PlanChoice_D& Line, bool bTick)
{
	bool bChanged = false;
	if (bTick)
	{
		bChanged = ImGui::Checkbox("##tick", &Line.bSelected);
		ImGui::SameLine();
	}
	ui::TextUnformatted(unicode::ToDisplayText(Line.Subject));
	if (!Line.Proposed.IsEmpty())
	{
		ImGui::SameLine();
		ImGui::TextDisabled("->");
		ImGui::SameLine();
		ui::TextUnformatted(unicode::ToDisplayText(Line.Proposed));
	}
	if (!Line.Refusal.IsEmpty())
	{
		ImGui::PushStyleColor(ImGuiCol_Text, ui::kErrorColor);
		ImGui::PushTextWrapPos(0.0f);
		ui::TextUnformatted(Line.Refusal);
		ImGui::PopTextWrapPos();
		ImGui::PopStyleColor();
	}
	return bChanged;
}

bool DrawLines (EditorDialog_D& Dialog)
{
	const ImGuiStyle& style = ImGui::GetStyle();
	const float row = ImGui::GetFrameHeightWithSpacing();
	const float longest = row * static_cast<float>(ui::kMaxDialogLines);
	const float width = ImGui::GetContentRegionAvail().x - 2.0f * style.WindowPadding.x;
	float height = 0.0f;
	for (size_t i = 0u; i < Dialog.Lines.size() && height < longest; ++i)
	{
		const FString& refusal = Dialog.Lines[i].Refusal;
		height += row;
		if (!refusal.IsEmpty())
		{
			height += ImGui::CalcTextSize(refusal.CStr(), nullptr, false, width).y + style.ItemSpacing.y;
		}
	}
	bool bChanged = false;
	if (ImGui::BeginChild(
		"##lines", ImVec2(0.0f, std::min(height, longest) + 2.0f * style.WindowPadding.y), ImGuiChildFlags_Borders))
	{
		for (size_t i = 0u; i < Dialog.Lines.size(); ++i)
		{
			ImGui::PushID(static_cast<int>(i));
			ImGui::AlignTextToFramePadding();
			bChanged = DrawLine(Dialog.Lines[i], Dialog.bTicks) || bChanged;
			ImGui::PopID();
		}
	}
	ImGui::EndChild();
	return bChanged;
}

[[nodiscard]] FString ListAsText (const EditorDialog_D& Dialog)
{
	FString text;
	for (const assets::PlanChoice_D& line : Dialog.Lines)
	{
		text.Append(line.Subject);
		if (!line.Proposed.IsEmpty())
		{
			text.Append(" -> ").Append(line.Proposed);
		}
		if (!line.Refusal.IsEmpty())
		{
			text.Append(": ").Append(line.Refusal);
		}
		text.Append("\n");
	}
	return text;
}

[[nodiscard]] float GetButtonWidth (const DialogButton_D& Button)
{
	return ImGui::CalcTextSize(Button.Label.CStr()).x + 2.0f * ImGui::GetStyle().FramePadding.x;
}

// From the right edge. The place of the one that was pressed, or Buttons.size().
uint32 DrawButtons (const EditorDialog_D& Dialog, bool bAppearing)
{
	const uint32 count = static_cast<uint32>(Dialog.Buttons.size());
	uint32 pressed = count;
	float width = 0.0f;
	for (const DialogButton_D& button : Dialog.Buttons)
	{
		width += GetButtonWidth(button) + (&button == &Dialog.Buttons.front() ? 0.0f : ImGui::GetStyle().ItemSpacing.x);
	}
	uint32 focused = Dialog.Buttons.front().bDiscards ? count - 1u : 0u;
	while (focused + 1u < count && !Dialog.Buttons[focused].Refusal.IsEmpty())
	{
		++focused;
	}
	const float right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
	if (!Dialog.Lines.empty())
	{
		if (ImGui::Button("Copy list"))
		{
			ImGui::SetClipboardText(ListAsText(Dialog).CStr());
		}
		ImGui::SameLine();
	}
	ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), right - width));
	for (uint32 i = 0u; i < count; ++i)
	{
		const DialogButton_D& button = Dialog.Buttons[i];
		if (i != 0u)
		{
			ImGui::SameLine();
		}
		ImGui::PushID(static_cast<int>(i));
		ImGui::BeginDisabled(!button.Refusal.IsEmpty());
		if (ImGui::Button(button.Label.CStr()))
		{
			pressed = i;
		}
		ImGui::EndDisabled();
		if (!button.Refusal.IsEmpty() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
		{
			ImGui::SetTooltip("%s", button.Refusal.CStr());
		}
		if (i == focused && bAppearing)
		{
			ImGui::SetItemDefaultFocus();
			ImGui::SetNavCursorVisible(true);   // Enter presses it: it has to be seen which one that is
		}
		ImGui::PopID();
	}
	return pressed;
}
}


void DialogQueue_T::Ask (EditorDialog_D Dialog, Answer_T OnAnswer, Change_T OnChanged)
{
	frt_assert(!Dialog.Buttons.empty());
	Questions.push_back({ std::move(Dialog), std::move(OnAnswer), std::move(OnChanged) });
}

void DialogQueue_T::Answer (DialogAnswer_D NextAnswer)
{
	Answers.push_back(std::move(NextAnswer));
}

void DialogQueue_T::Clear ()
{
	Questions.clear();
	Answers.clear();
}

uint32 DialogQueue_T::DrawDialog (Question_D& Question)
{
	EditorDialog_D& dialog = Question.Dialog;
	const uint32 none = static_cast<uint32>(dialog.Buttons.size());
	if (!ImGui::IsPopupOpen(kPopupId))
	{
		ImGui::OpenPopup(kPopupId);
	}
	const ImGuiViewport& viewport = *ImGui::GetMainViewport();
	const float width = std::min(ui::kDialogWidth * ImGui::GetFontSize(), ui::kMaxDialogShare * viewport.WorkSize.x);
	ImGui::SetNextWindowPos(viewport.GetWorkCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
	ImGui::SetNextWindowSizeConstraints(ImVec2(width, 0.0f), ImVec2(width, ui::kMaxDialogShare * viewport.WorkSize.y));
	const FString name = unicode::ToDisplayText(dialog.Title) + kPopupId;
	if (!ImGui::BeginPopupModal(
		name.CStr(), nullptr,
		ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings))
	{
		return none;
	}
	const auto drawText = [] (const FString& Text)
	{
		ImGui::PushTextWrapPos(0.0f);
		ui::TextUnformatted(Text);
		ImGui::PopTextWrapPos();
	};
	if (!dialog.Text.IsEmpty())
	{
		drawText(dialog.Text);
	}
	if (!dialog.Lines.empty() && DrawLines(dialog) && Question.OnChanged)
	{
		Question.OnChanged(dialog);
	}
	for (const FString& note : dialog.Notes)
	{
		drawText(note);
	}
	ImGui::Separator();
	uint32 pressed = DrawButtons(dialog, ImGui::IsWindowAppearing());
	if (pressed == none && ImGui::IsKeyPressed(ImGuiKey_Escape, false))
	{
		pressed = none - 1u;
	}
	if (pressed != none)
	{
		ImGui::CloseCurrentPopup();
	}
	ImGui::EndPopup();
	return pressed;
}

uint32 DialogQueue_T::TakeAnswer (Question_D& Question, const DialogAnswer_D& Answer)
{
	EditorDialog_D& dialog = Question.Dialog;
	for (const assets::PlanChoice_D& changed : Answer.Lines)
	{
		const auto line = std::ranges::find(dialog.Lines, changed.Subject, &assets::PlanChoice_D::Subject);
		if (line == dialog.Lines.end())
		{
			std::printf("[editor] the dialog '%s' has no line '%s'\n", dialog.Title.CStr(), changed.Subject.CStr());
			continue;
		}
		line->bSelected = changed.bSelected;
		line->Proposed = changed.Proposed;
	}
	if (!Answer.Lines.empty() && Question.OnChanged)
	{
		Question.OnChanged(dialog);
	}
	const auto button = std::ranges::find(dialog.Buttons, Answer.Button, &DialogButton_D::Label);
	if (button == dialog.Buttons.end() || !button->Refusal.IsEmpty())
	{
		std::printf(
			"[editor] the dialog '%s' has no button '%s' that can be pressed: cancelled\n", dialog.Title.CStr(),
			Answer.Button.CStr());
		return static_cast<uint32>(dialog.Buttons.size()) - 1u;
	}
	return static_cast<uint32>(button - dialog.Buttons.begin());
}

void DialogQueue_T::Draw (bool bUnattended)
{
	if (Questions.empty())
	{
		return;
	}
	Question_D& shown = Questions.front();
	if (shown.DrawnFrames++ == 0u && shown.OnChanged)
	{
		shown.OnChanged(shown.Dialog);
	}
	uint32 pressed = DrawDialog(shown);
	if (bUnattended && shown.DrawnFrames >= kUnattendedFrames)
	{
		if (!Answers.empty())
		{
			pressed = TakeAnswer(shown, Answers.front());
			Answers.pop_front();
		}
		else
		{
			std::printf("[editor] nobody answers the dialog '%s': cancelled\n", shown.Dialog.Title.CStr());
			pressed = static_cast<uint32>(shown.Dialog.Buttons.size()) - 1u;
		}
	}
	if (pressed >= shown.Dialog.Buttons.size())
	{
		return;
	}
	// Out of the queue first: whoever hears of the answer may ask again.
	const Question_D answered = std::move(shown);
	Questions.pop_front();
	if (answered.OnAnswer)
	{
		answered.OnAnswer(answered.Dialog, pressed);
	}
}
}
