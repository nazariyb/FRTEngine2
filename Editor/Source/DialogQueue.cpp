#include "DialogQueue.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <utility>

#include "imgui.h"
#include "imgui_internal.h"

#include "Assets/Browsing/PickerQuery.h"
#include "Assets/Registry/RegistryView.h"
#include "UI/Assets/AssetStyle.h"
#include "UI/Assets/AssetTileWidget.h"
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
// Of a list's line, where it says something in a second column.
constexpr float kSubjectShare = 0.55f;
// A list keeps so many lines in a window that is too small for the dialog.
constexpr float kMinListLines = 3.0f;
constexpr float kFieldWidth = 14.0f;   // of a name or a menu, in units of the font's size

[[nodiscard]] float GetMaxListHeight ()
{
	return ImGui::GetFrameHeightWithSpacing() * static_cast<float>(ui::kMaxDialogLines);
}

void DrawWrapped (FStringView Text)
{
	ImGui::PushTextWrapPos(0.0f);
	ui::TextUnformatted(unicode::ToDisplayText(Text));
	ImGui::PopTextWrapPos();
}

void DrawRefusal (FStringView Text)
{
	ImGui::PushStyleColor(ImGuiCol_Text, ui::kErrorColor);
	DrawWrapped(Text);
	ImGui::PopStyleColor();
}

// ---------------- The list with ticks ----------------

// What a line is called.
[[nodiscard]] FString GetLineLabel (const assets::PlanChoice_D& Line, const DialogLineChoice_D* Choice)
{
	return unicode::ToDisplayText(Choice != nullptr && !Choice->Label.IsEmpty() ? Choice->Label : Line.Subject);
}

// Of one option, with its round button.
[[nodiscard]] float GetOptionWidth (const FString& Option)
{
	return ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x
		+ ImGui::CalcTextSize(unicode::ToDisplayText(Option).CStr()).x;
}

// Of all of them, beside each other.
[[nodiscard]] float GetOptionsWidth (const DialogLineChoice_D& Choice)
{
	const ImGuiStyle& style = ImGui::GetStyle();
	if (Choice.Options.empty())
	{
		return 0.0f;
	}
	if (Choice.bMenu)
	{
		return kFieldWidth * ImGui::GetFontSize();
	}
	float width = 0.0f;
	for (const FString& option : Choice.Options)
	{
		width += GetOptionWidth(option) + style.ItemSpacing.x;
	}
	return width;
}

/**
 * Whether another option of that width goes on the next line. End: where the ones before it on this line end, counted from the
 * first one; it moves behind this one.
 */
[[nodiscard]] bool BreaksLine (float& End, float OptionWidth, float Width)
{
	const float spacing = ImGui::GetStyle().ItemSpacing.x;
	const bool bBreaks = End > 0.0f && End + spacing + OptionWidth > Width;
	End = End > 0.0f && !bBreaks ? End + spacing + OptionWidth : OptionWidth;
	return bBreaks;
}

// How many lines the options take in that width.
[[nodiscard]] uint32 CountOptionLines (const DialogLineChoice_D& Choice, float Width)
{
	uint32 lines = 1u;
	float end = 0.0f;
	for (size_t i = 0u; i < Choice.Options.size() && !Choice.bMenu; ++i)
	{
		lines += BreaksLine(end, GetOptionWidth(Choice.Options[i]), Width) ? 1u : 0u;
	}
	return lines;
}

// How far options below a line stand to the right of it.
[[nodiscard]] float GetOptionsIndent ()
{
	return ImGui::GetFontSize() + ImGui::GetStyle().ItemSpacing.x;
}

// Whether the options have a line of their own, below what they are about.
[[nodiscard]] bool NeedsSecondLine (const assets::PlanChoice_D& Line, const DialogLineChoice_D& Choice, float Width)
{
	const ImGuiStyle& style = ImGui::GetStyle();
	const float before = ImGui::CalcTextSize(GetLineLabel(Line, &Choice).CStr()).x + style.ItemSpacing.x
		+ ImGui::CalcTextSize(Choice.Text.CStr()).x + style.ItemSpacing.x + ImGui::GetFrameHeightWithSpacing();
	return !Choice.Options.empty() && before + GetOptionsWidth(Choice) > Width;
}

bool DrawOptions (DialogLineChoice_D& Choice)
{
	bool bChanged = false;
	if (Choice.bMenu)
	{
		const bool bAny = Choice.Chosen < Choice.Options.size();
		ImGui::SetNextItemWidth(GetOptionsWidth(Choice));
		if (ImGui::BeginCombo(
			"##option", bAny ? unicode::ToDisplayText(Choice.Options[Choice.Chosen]).CStr() : "choose"))
		{
			for (uint32 i = 0u; i < Choice.Options.size(); ++i)
			{
				if (ImGui::Selectable(unicode::ToDisplayText(Choice.Options[i]).CStr(), i == Choice.Chosen))
				{
					Choice.Chosen = i;
					bChanged = true;
				}
				if (i == Choice.Chosen)
				{
					ImGui::SetItemDefaultFocus();
				}
			}
			ImGui::EndCombo();
		}
		return bChanged;
	}
	const float start = ImGui::GetCursorPosX();
	const float width = ImGui::GetContentRegionAvail().x;
	const float room = width - GetOptionWidth({});
	float end = 0.0f;
	for (uint32 i = 0u; i < Choice.Options.size(); ++i)
	{
		const FString option = unicode::ToDisplayText(Choice.Options[i]);
		if (BreaksLine(end, GetOptionWidth(option), width))
		{
			ImGui::SetCursorPosX(start);
		}
		else if (i != 0u)
		{
			ImGui::SameLine();
		}
		const FString shown = ui::CutText(option, room, 1u).front();
		if (ImGui::RadioButton(FString::Format("{}###{}", shown, i).CStr(), i == Choice.Chosen))
		{
			Choice.Chosen = i;
			bChanged = true;
		}
		if (shown != option && ImGui::IsItemHovered())
		{
			ImGui::SetTooltip("%s", option.CStr());
		}
	}
	return bChanged;
}

// What a line is about, what it becomes and what is said of it, each cut in its middle where the line is too short for all.
void DrawLineText (const assets::PlanChoice_D& Line, const DialogLineChoice_D* Choice)
{
	const float width = ImGui::GetContentRegionAvail().x;
	const float spacing = ImGui::GetStyle().ItemSpacing.x;
	const auto measure = [spacing] (const FString& Text)
	{
		return Text.IsEmpty() ? 0.0f : ImGui::CalcTextSize(Text.CStr()).x + spacing;
	};
	constexpr const char* arrow = "->";
	const bool bLabel = Choice != nullptr && !Choice->Label.IsEmpty();
	const bool bProposed = !bLabel && !Line.Proposed.IsEmpty() && (Choice == nullptr || Choice->Options.empty());
	const FString proposed = bProposed ? unicode::ToDisplayText(Line.Proposed) : FString();
	const FString text = Choice != nullptr ? unicode::ToDisplayText(Choice->Text) : FString();
	const float behind = measure(proposed) + (bProposed ? measure(arrow) : 0.0f) + measure(text);

	ui::DrawTextCut(GetLineLabel(Line, Choice), std::max(width - behind, width * 0.5f));
	if (bLabel && ImGui::IsItemHovered())
	{
		ImGui::SetTooltip("%s", unicode::ToDisplayText(Line.Subject).CStr());
	}
	if (bProposed)
	{
		ImGui::SameLine();
		ImGui::TextDisabled("%s", arrow);
		ImGui::SameLine();
		const float rest = ImGui::GetContentRegionAvail().x;
		ui::DrawTextCut(proposed, std::max(rest - measure(text), rest * 0.5f));
	}
	if (!text.IsEmpty())
	{
		ImGui::SameLine();
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
		ui::DrawTextCut(text, ImGui::GetContentRegionAvail().x);
		ImGui::PopStyleColor();
	}
}

// Whether the tick or the choice was changed.
bool DrawLine (assets::PlanChoice_D& Line, bool bTick, DialogLineChoice_D* Choice)
{
	bool bChanged = false;
	const bool bGrey = Choice != nullptr && Choice->bGrey;
	const float width = ImGui::GetContentRegionAvail().x;
	ImGui::BeginDisabled(bGrey);
	ImGui::BeginGroup();
	if (bTick)
	{
		bChanged = ImGui::Checkbox("##tick", &Line.bSelected);
		ImGui::SameLine();
	}
	const float start = ImGui::GetCursorPosX();
	DrawLineText(Line, Choice);
	if (Choice != nullptr && !Choice->Options.empty())
	{
		if (NeedsSecondLine(Line, *Choice, width))
		{
			ImGui::SetCursorPosX(start + GetOptionsIndent());
		}
		else
		{
			ImGui::SameLine();
		}
		bChanged = DrawOptions(*Choice) || bChanged;
	}
	ImGui::EndGroup();
	ImGui::EndDisabled();
	if (Line.Refusal.IsEmpty())
	{
		return bChanged;
	}
	if (!bGrey)
	{
		DrawRefusal(Line.Refusal);
	}
	else if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
	{
		ImGui::SetTooltip("%s", Line.Refusal.CStr());
	}
	return bChanged;
}

[[nodiscard]] float GetLinesHeight (const EditorDialog_D& Dialog)
{
	const ImGuiStyle& style = ImGui::GetStyle();
	const float row = ImGui::GetFrameHeightWithSpacing();
	const float longest = GetMaxListHeight();
	const float width = ImGui::GetContentRegionAvail().x - 2.0f * style.WindowPadding.x;
	float height = 0.0f;
	for (size_t i = 0u; i < Dialog.Lines.size() && height < longest; ++i)
	{
		const assets::PlanChoice_D& line = Dialog.Lines[i];
		const DialogLineChoice_D* const choice = i < Dialog.Choices.size() ? &Dialog.Choices[i] : nullptr;
		const uint32 below = choice != nullptr && NeedsSecondLine(line, *choice, width)
			? CountOptionLines(*choice, width - GetOptionsIndent())
			: 0u;
		height += row * static_cast<float>(1u + below);
		if (!line.Refusal.IsEmpty() && (choice == nullptr || !choice->bGrey))
		{
			height += ImGui::CalcTextSize(line.Refusal.CStr(), nullptr, false, width).y + style.ItemSpacing.y;
		}
	}
	return std::min(height, longest) + 2.0f * style.WindowPadding.y;
}

bool DrawLines (EditorDialog_D& Dialog, float MaxHeight)
{
	bool bChanged = false;
	if (ImGui::BeginChild(
		"##lines", ImVec2(0.0f, std::min(GetLinesHeight(Dialog), MaxHeight)), ImGuiChildFlags_Borders))
	{
		for (size_t i = 0u; i < Dialog.Lines.size(); ++i)
		{
			ImGui::PushID(static_cast<int>(i));
			ImGui::AlignTextToFramePadding();
			DialogLineChoice_D* const choice = i < Dialog.Choices.size() ? &Dialog.Choices[i] : nullptr;
			bChanged = DrawLine(Dialog.Lines[i], Dialog.bTicks, choice) || bChanged;
			ImGui::PopID();
		}
	}
	ImGui::EndChild();
	return bChanged;
}

[[nodiscard]] FString LinesAsText (const EditorDialog_D& Dialog)
{
	FString text;
	for (size_t i = 0u; i < Dialog.Lines.size(); ++i)
	{
		const assets::PlanChoice_D& line = Dialog.Lines[i];
		const DialogLineChoice_D* const choice = i < Dialog.Choices.size() ? &Dialog.Choices[i] : nullptr;
		text.Append(line.Subject);
		if (choice != nullptr && !choice->Text.IsEmpty())
		{
			text.Append(" ").Append(choice->Text);
		}
		if (choice != nullptr && choice->Chosen < choice->Options.size())
		{
			text.Append(" ").Append(choice->Options[choice->Chosen]);
		}
		else if (!line.Proposed.IsEmpty())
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


// ---------------- Lists and the table ----------------

[[nodiscard]] FString ListAsText (const DialogList_D& List)
{
	FString text;
	for (const DialogListLine_D& line : List.Lines)
	{
		text.Append(line.Subject);
		if (!line.Where.IsEmpty())
		{
			text.Append("\t").Append(line.Where);
		}
		text.Append("\n");
	}
	return text;
}

[[nodiscard]] float GetListHeight (const DialogList_D& List)
{
	const ImGuiStyle& style = ImGui::GetStyle();
	const float shown = static_cast<float>(std::min<size_t>(List.Lines.size(), ui::kMaxDialogLines));
	return ImGui::GetTextLineHeightWithSpacing() * shown + 2.0f * style.WindowPadding.y - style.ItemSpacing.y;
}

void DrawList (const DialogList_D& List, float MaxHeight)
{
	const ImGuiStyle& style = ImGui::GetStyle();
	constexpr const char* copy = "Copy list";
	const float button = ImGui::CalcTextSize(copy).x + 2.0f * style.FramePadding.x;
	const float right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - button;
	ImGui::PushTextWrapPos(right - style.ItemSpacing.x);
	ui::TextUnformatted(unicode::ToDisplayText(List.Text));
	ImGui::PopTextWrapPos();
	ImGui::SameLine(right);
	if (ImGui::SmallButton(copy))
	{
		ImGui::SetClipboardText(ListAsText(List).CStr());
	}
	const float row = ImGui::GetTextLineHeightWithSpacing();
	if (ImGui::BeginChild("##list", ImVec2(0.0f, std::min(GetListHeight(List), MaxHeight)), ImGuiChildFlags_Borders))
	{
		const float start = ImGui::GetCursorPosX();
		const float width = ImGui::GetContentRegionAvail().x;
		ImGuiListClipper clipper;
		clipper.Begin(static_cast<int>(List.Lines.size()), row);
		while (clipper.Step())
		{
			for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i)
			{
				const DialogListLine_D& line = List.Lines[static_cast<size_t>(i)];
				ImGui::PushID(i);
				const bool bWhole = line.Where.IsEmpty();
				ui::DrawTextCut(unicode::ToDisplayText(line.Subject), bWhole ? width : width * kSubjectShare);
				if (!bWhole)
				{
					ImGui::SameLine(start + width * kSubjectShare + style.ItemSpacing.x);
					ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
					ui::DrawTextCut(
						unicode::ToDisplayText(line.Where), width * (1.0f - kSubjectShare) - style.ItemSpacing.x);
					ImGui::PopStyleColor();
				}
				ImGui::PopID();
			}
		}
	}
	ImGui::EndChild();
}

[[nodiscard]] const char* GetRowStateText (DialogRowState_E State) noexcept
{
	switch (State)
	{
		case DialogRowState_E::New: return "new";
		case DialogRowState_E::Changed: return "changed";
		case DialogRowState_E::Missing: return "not in the file";
	}
	return "";
}

[[nodiscard]] float GetTableHeight (const DialogTable_D& Table)
{
	const ImGuiStyle& style = ImGui::GetStyle();
	const float shown = static_cast<float>(std::min<size_t>(Table.Rows.size(), ui::kMaxDialogLines) + 1u);
	return (ImGui::GetTextLineHeight() + 2.0f * style.CellPadding.y) * shown + style.ScrollbarSize + 2.0f;
}

void DrawTable (const DialogTable_D& Table, float MaxHeight)
{
	const ImGuiTableFlags flags = ImGuiTableFlags_Resizable | ImGuiTableFlags_RowBg | ImGuiTableFlags_Borders
		| ImGuiTableFlags_ScrollX | ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingFixedFit
		| ImGuiTableFlags_NoSavedSettings;
	const int columns = static_cast<int>(std::min<size_t>(Table.Columns.size() + 2u, IMGUI_TABLE_MAX_COLUMNS - 1u));
	if (!ImGui::BeginTable("##table", columns, flags, ImVec2(0.0f, std::min(GetTableHeight(Table), MaxHeight))))
	{
		return;
	}
	ImGui::TableSetupScrollFreeze(1, 1);
	ImGui::TableSetupColumn("Row");
	ImGui::TableSetupColumn("");
	for (int i = 2; i < columns; ++i)
	{
		ImGui::TableSetupColumn(Table.Columns[static_cast<size_t>(i) - 2u].CStr());
	}
	ImGui::TableHeadersRow();
	ImGuiListClipper clipper;
	clipper.Begin(static_cast<int>(Table.Rows.size()));
	while (clipper.Step())
	{
		for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i)
		{
			const DialogTable_D::Row_D& line = Table.Rows[static_cast<size_t>(i)];
			ImGui::TableNextRow();
			ImGui::TableNextColumn();
			ui::TextUnformatted(unicode::ToDisplayText(line.Name));
			ImGui::TableNextColumn();
			ImGui::TextDisabled("%s", GetRowStateText(line.State));
			for (size_t cell = 0u; cell < line.Cells.size() && static_cast<int>(cell) + 2 < columns; ++cell)
			{
				ImGui::TableNextColumn();
				const DialogTable_D::Cell_D& value = line.Cells[cell];
				if (value.Old)
				{
					ImGui::TextDisabled("%s ->", unicode::ToDisplayText(*value.Old).CStr());
					ImGui::SameLine();
				}
				ui::TextUnformatted(unicode::ToDisplayText(value.Value));
			}
		}
	}
	ImGui::EndTable();
}


// Above which height what scrolls is cut, so that all of it together takes no more than Room: the longest gives way first.
[[nodiscard]] float ShareHeight (std::vector<float> Heights, float Room)
{
	std::ranges::sort(Heights);
	for (size_t i = 0u; i < Heights.size(); ++i)
	{
		const float share = Room / static_cast<float>(Heights.size() - i);
		if (Heights[i] > share)
		{
			return std::max(std::floor(share), kMinListLines * ImGui::GetTextLineHeightWithSpacing());
		}
		Room -= Heights[i];
	}
	return FLT_MAX;
}


// ---------------- The single fields ----------------

// What stands before a field on its line, which leaves kFieldWidth for the field.
void DrawBeforeField (FStringView Text)
{
	ImGui::AlignTextToFramePadding();
	ui::DrawTextCut(
		unicode::ToDisplayText(Text),
		ImGui::GetContentRegionAvail().x - kFieldWidth * ImGui::GetFontSize() - ImGui::GetStyle().ItemSpacing.x);
	ImGui::SameLine();
}

// 1: the text was changed, 2: Enter was pressed in it; or both.
uint32 DrawName (DialogName_D& Name)
{
	DrawBeforeField(Name.Before);
	ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
	const bool bChanged = ui::InputText("##name", Name.Value, ImGuiInputTextFlags_AutoSelectAll);
	const bool bEnter = ImGui::IsItemDeactivated()
		&& (ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false));
	if (!Name.Refusal.IsEmpty())
	{
		DrawRefusal(Name.Refusal);
	}
	return (bChanged ? 1u : 0u) | (bEnter ? 2u : 0u);
}

bool DrawMenus (std::vector<DialogMenu_D>& Menus)
{
	bool bChanged = false;
	for (DialogMenu_D& menu : Menus)
	{
		if (&menu != Menus.data())
		{
			ImGui::SameLine(0.0f, ImGui::GetFontSize() * 2.0f);
		}
		ImGui::PushID(menu.Label.CStr());
		ImGui::AlignTextToFramePadding();
		ui::TextUnformatted(menu.Label);
		ImGui::SameLine();
		ImGui::SetNextItemWidth(ImGui::GetFontSize() * 5.0f);
		if (ImGui::BeginCombo("##menu", menu.Chosen < menu.Options.size() ? menu.Options[menu.Chosen].CStr() : ""))
		{
			for (uint32 i = 0u; i < menu.Options.size(); ++i)
			{
				if (ImGui::Selectable(menu.Options[i].CStr(), i == menu.Chosen) && i != menu.Chosen)
				{
					menu.Chosen = i;
					bChanged = true;
				}
				if (i == menu.Chosen)
				{
					ImGui::SetItemDefaultFocus();
				}
			}
			ImGui::EndCombo();
		}
		ImGui::PopID();
	}
	return bChanged;
}


// ---------------- The buttons ----------------

[[nodiscard]] float GetButtonWidth (const DialogButton_D& Button)
{
	return ImGui::CalcTextSize(Button.Label.CStr()).x + 2.0f * ImGui::GetStyle().FramePadding.x;
}

[[nodiscard]] FStringView GetRefusal (const EditorDialog_D& Dialog, uint32 Button) noexcept
{
	return Dialog.bBusy && Button + 1u < Dialog.Buttons.size() ? FStringView("...") : Dialog.Buttons[Button].Refusal;
}

// The first one that can be pressed, or the last where the first deletes something.
[[nodiscard]] uint32 GetFirstButton (const EditorDialog_D& Dialog) noexcept
{
	const uint32 count = static_cast<uint32>(Dialog.Buttons.size());
	uint32 first = Dialog.Buttons.front().bDiscards ? count - 1u : 0u;
	while (first + 1u < count && !GetRefusal(Dialog, first).IsEmpty())
	{
		++first;
	}
	return first;
}

// From the right edge. bFocus: the one that is pressed first gets the keyboard now. The place of the one that was pressed, or
// Buttons.size().
uint32 DrawButtons (const EditorDialog_D& Dialog, bool bFocus)
{
	const uint32 count = static_cast<uint32>(Dialog.Buttons.size());
	uint32 pressed = count;
	float width = 0.0f;
	for (const DialogButton_D& button : Dialog.Buttons)
	{
		width += GetButtonWidth(button) + (&button == &Dialog.Buttons.front() ? 0.0f : ImGui::GetStyle().ItemSpacing.x);
	}
	const uint32 focused = GetFirstButton(Dialog);
	const float right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
	if (!Dialog.Lines.empty())
	{
		if (ImGui::Button("Copy list"))
		{
			ImGui::SetClipboardText(LinesAsText(Dialog).CStr());
		}
		ImGui::SameLine();
	}
	ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), right - width));
	for (uint32 i = 0u; i < count; ++i)
	{
		const DialogButton_D& button = Dialog.Buttons[i];
		const FString refusal(GetRefusal(Dialog, i));
		if (i != 0u)
		{
			ImGui::SameLine();
		}
		// By its label, so that another set of buttons does not put the focus on another meaning of the same place.
		ImGui::BeginDisabled(!refusal.IsEmpty());
		if (ImGui::Button(button.Label.CStr()))
		{
			pressed = i;
		}
		ImGui::EndDisabled();
		if (!refusal.IsEmpty() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
		{
			ImGui::SetTooltip("%s", refusal.CStr());
		}
		if (i == focused && bFocus)
		{
			if (ImGui::IsWindowAppearing())
			{
				ImGui::SetItemDefaultFocus();
			}
			else
			{
				ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
			}
			ImGui::SetNavCursorVisible(true);   // Enter presses it: it has to be seen which one that is
		}
	}
	return pressed;
}
}


uint64 DialogQueue_T::Ask (EditorDialog_D Dialog, Answer_T OnAnswer, Change_T OnChanged)
{
	frt_assert(!Dialog.Buttons.empty());
	Questions.push_back({ ++LastNumber, std::move(Dialog), std::move(OnAnswer), std::move(OnChanged) });
	return LastNumber;
}

void DialogQueue_T::Answer (DialogAnswer_D NextAnswer)
{
	Answers.push_back(std::move(NextAnswer));
}

std::optional<DialogAnswer_D> DialogQueue_T::TakeAnswer ()
{
	if (Answers.empty())
	{
		return std::nullopt;
	}
	DialogAnswer_D answer = std::move(Answers.front());
	Answers.pop_front();
	return answer;
}

EditorDialog_D* DialogQueue_T::Find (uint64 Number) noexcept
{
	const auto question = std::ranges::find(Questions, Number, &Question_D::Number);
	return question != Questions.end() ? &question->Dialog : nullptr;
}

void DialogQueue_T::Drop (uint64 Number)
{
	std::erase_if(Questions, [Number] (const Question_D& Question) { return Question.Number == Number; });
}

void DialogQueue_T::Clear ()
{
	Questions.clear();
	Answers.clear();
	Picker.Close();
}

bool DialogQueue_T::DrawPick (DialogPick_D& Pick, const ui::AssetPickerHost_H& PickerHost)
{
	bool bChanged = false;
	ImGui::PushID("##pick");
	if (Pick.bTick)
	{
		bChanged = ImGui::Checkbox(Pick.Before.CStr(), &Pick.bTicked);
		if (bChanged && Pick.bTicked && !Pick.Picked.IsValid())
		{
			Picker.Open({ Pick.Request, {}, {}, false, false });
		}
		ImGui::SameLine();
	}
	else
	{
		DrawBeforeField(Pick.Before);
	}
	const FString what = assets::DescribePicked(Pick.Request);
	const FString label = Pick.Picked.IsValid()
		? unicode::ToDisplayText(Pick.PickedText)
		: FString::Format("pick {} {}", FStringView("aeioAEIO").Contains(what[0u]) ? "an" : "a", what);
	const float room = ImGui::GetContentRegionAvail().x - 2.0f * ImGui::GetStyle().FramePadding.x;
	const FString shown = ui::CutText(label, room, 1u).front();
	if (ImGui::Button(FString::Format("{}###picked", shown).CStr()))
	{
		Picker.Open({ Pick.Request, {}, {}, false, false });
	}
	if (shown != label && ImGui::IsItemHovered())
	{
		ImGui::SetTooltip("%s", label.CStr());
	}
	if (const std::optional<ui::PickedAsset_D> picked = Picker.Draw(PickerHost))
	{
		assets::SAssetData data;
		if (const std::optional<assets::SRecordId> record = PickerHost.View->Find(picked->Asset);
			record && PickerHost.View->GetRecord(*record, data))
		{
			Pick.Picked = data.Id;
			Pick.PickedText = FString(data.Name);
			Pick.Refusal = FString();
			Pick.bTicked = true;
			bChanged = true;
		}
	}
	else if (Pick.bTicked && !Pick.Picked.IsValid() && !Picker.IsOpen())
	{
		Pick.bTicked = false;   // nothing was picked after all
		bChanged = true;
	}
	ImGui::PopID();
	return bChanged;
}

uint32 DialogQueue_T::DrawDialog (Question_D& Question, const ui::AssetPickerHost_H& PickerHost)
{
	EditorDialog_D& dialog = Question.Dialog;
	const uint32 none = static_cast<uint32>(dialog.Buttons.size());
	// Also in the place of a dialog that was taken away: the focus begins anew.
	if (Question.DrawnFrames == 1u || !ImGui::IsPopupOpen(kPopupId))
	{
		ImGui::OpenPopup(kPopupId);
	}
	const ImGuiViewport& viewport = *ImGui::GetMainViewport();
	const float width = std::min(ui::kDialogWidth * ImGui::GetFontSize(), ui::kMaxDialogShare * viewport.WorkSize.x);
	ImGui::SetNextWindowPos(viewport.GetWorkCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
	const float maxHeight = ui::kMaxDialogShare * viewport.WorkSize.y;
	ImGui::SetNextWindowSizeConstraints(ImVec2(width, 0.0f), ImVec2(width, maxHeight));
	const FString title = unicode::ToDisplayText(dialog.Title);
	const FString shownTitle = ui::CutText(title, width - 2.0f * ImGui::GetStyle().FramePadding.x, 1u).front();
	const FString name = shownTitle + kPopupId;
	if (!ImGui::BeginPopupModal(
		name.CStr(), nullptr,
		ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings))
	{
		return none;
	}
	if (shownTitle != title && ImGui::IsItemHovered())
	{
		ImGui::SetTooltip("%s", title.CStr());
	}
	// Esc is the field's first that is being edited, and the one's that is open over the dialog.
	const bool bEscapes =
		!Question.bCovered && !ImGui::IsAnyItemActive() && ImGui::IsKeyPressed(ImGuiKey_Escape, false);
	// A key that is pressed before anything can be answered was meant for the question: nothing in the dialog has the keyboard
	// until then. What somebody does in it with the mouse meanwhile is not taken out of his hands.
	Question.bAwaitsReady = Question.bAwaitsReady || ImGui::IsWindowAppearing();
	const bool bFocuses = Question.bAwaitsReady && !dialog.bWaits && !dialog.bBusy
		&& (ImGui::IsWindowAppearing() || (!Question.bCovered && !ImGui::IsAnyItemActive()));
	Question.bAwaitsReady = Question.bAwaitsReady && !bFocuses;
	ImGui::PushItemFlag(ImGuiItemFlags_NoNav | ImGuiItemFlags_NoTabStop, Question.bAwaitsReady);
	std::vector<float> heights;
	if (!dialog.Lines.empty())
	{
		heights.push_back(GetLinesHeight(dialog));
	}
	for (const DialogList_D& list : dialog.Lists)
	{
		heights.push_back(GetListHeight(list));
	}
	if (dialog.Table)
	{
		heights.push_back(GetTableHeight(*dialog.Table));
	}
	const float longest = ShareHeight(heights, maxHeight - Question.FixedHeight);
	bool bChanged = false;
	uint32 named = 0u;
	if (dialog.Name)
	{
		named = DrawName(*dialog.Name);
		bChanged = (named & 1u) != 0u;
	}
	if (dialog.Pick && dialog.Pick->bAbove)
	{
		bChanged = DrawPick(*dialog.Pick, PickerHost) || bChanged;
		// One sentence, if there is room for it.
		const float start = ImGui::GetCurrentWindowRead()->DC.CursorPosPrevLine.x + ImGui::GetStyle().ItemSpacing.x;
		const float end = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
		if (!dialog.Text.IsEmpty() && start + ImGui::CalcTextSize(unicode::ToDisplayText(dialog.Text).CStr()).x <= end)
		{
			ImGui::SameLine();
		}
	}
	if (!dialog.Text.IsEmpty())
	{
		DrawWrapped(dialog.Text);
	}
	bChanged = DrawMenus(dialog.Menus) || bChanged;
	bChanged = (!dialog.Lines.empty() && DrawLines(dialog, longest)) || bChanged;
	for (size_t i = 0u; i < dialog.Lists.size(); ++i)
	{
		ImGui::PushID(static_cast<int>(i));
		DrawList(dialog.Lists[i], longest);
		ImGui::PopID();
	}
	if (dialog.Table)
	{
		DrawTable(*dialog.Table, longest);
	}
	if (dialog.Pick && !dialog.Pick->bAbove)
	{
		bChanged = DrawPick(*dialog.Pick, PickerHost) || bChanged;
	}
	if (dialog.Check)
	{
		bChanged = ImGui::Checkbox(dialog.Check->Label.CStr(), &dialog.Check->bSet) || bChanged;
	}
	if (bChanged && Question.OnChanged)
	{
		Question.OnChanged(dialog);
	}
	for (const FString& note : dialog.Notes)
	{
		DrawWrapped(note);
	}
	for (const FString& refusal : dialog.Refusals)
	{
		DrawRefusal(refusal);
	}
	ImGui::Separator();
	uint32 pressed = DrawButtons(dialog, bFocuses);
	ImGui::PopItemFlag();
	if (pressed == none && (named & 2u) != 0u && !bChanged && GetFirstButton(dialog) + 1u < none)
	{
		pressed = GetFirstButton(dialog);
	}
	Question.FixedHeight = ImGui::GetCursorPosY() - ImGui::GetStyle().ItemSpacing.y + ImGui::GetStyle().WindowPadding.y;
	for (const float height : heights)
	{
		Question.FixedHeight -= std::min(height, longest);
	}
	const ImGuiContext& context = *ImGui::GetCurrentContext();
	Question.bCovered = context.OpenPopupStack.Size > context.BeginPopupStack.Size;
	if (pressed == none && bEscapes)
	{
		pressed = static_cast<uint32>(dialog.Buttons.size()) - 1u;
	}
	if (pressed < dialog.Buttons.size())
	{
		ImGui::CloseCurrentPopup();
	}
	ImGui::EndPopup();
	return pressed;
}

void DialogQueue_T::MakeChanges (
	Question_D& Question,
	const DialogAnswer_D& Answer,
	const ui::AssetPickerHost_H& PickerHost)
{
	EditorDialog_D& dialog = Question.Dialog;
	const auto complain = [&dialog] (const char* What, FStringView Name)
	{
		std::printf("[editor] the dialog '%s' has no %s '%s'\n", dialog.Title.CStr(), What, FString(Name).CStr());
	};
	bool bChanged = false;
	for (const assets::PlanChoice_D& changed : Answer.Lines)
	{
		const auto line = std::ranges::find(dialog.Lines, changed.Subject, &assets::PlanChoice_D::Subject);
		if (line == dialog.Lines.end())
		{
			complain("line", changed.Subject);
			continue;
		}
		bChanged = true;
		line->bSelected = changed.bSelected;
		const size_t place = static_cast<size_t>(line - dialog.Lines.begin());
		if (place >= dialog.Choices.size() || dialog.Choices[place].Options.empty())
		{
			line->Proposed = changed.Proposed;
			continue;
		}
		DialogLineChoice_D& choice = dialog.Choices[place];
		const auto option = std::ranges::find(choice.Options, changed.Proposed);
		if (option != choice.Options.end())
		{
			choice.Chosen = static_cast<uint32>(option - choice.Options.begin());
		}
		else if (!changed.Proposed.IsEmpty())
		{
			complain("option", changed.Proposed);
		}
	}
	if (Answer.Name)
	{
		if (dialog.Name)
		{
			dialog.Name->Value = *Answer.Name;
			bChanged = true;
		}
		else
		{
			complain("name", *Answer.Name);
		}
	}
	if (Answer.Picked)
	{
		const std::optional<assets::SRecordId> record =
			PickerHost.View != nullptr ? PickerHost.View->Find(*Answer.Picked) : std::nullopt;
		assets::SAssetData data;
		if (dialog.Pick && record && PickerHost.View->GetRecord(*record, data)
			&& assets::CanPick(*PickerHost.View, dialog.Pick->Request, *record))
		{
			dialog.Pick->Picked = data.Id;
			dialog.Pick->PickedText = FString(data.Name);
			dialog.Pick->Refusal = FString();
			dialog.Pick->bTicked = true;
			bChanged = true;
		}
		else
		{
			complain("place for the asset", Answer.Picked->Guid.ToString());
		}
	}
	for (const DialogMenu_D& changed : Answer.Menus)
	{
		const auto menu = std::ranges::find(dialog.Menus, changed.Label, &DialogMenu_D::Label);
		if (menu == dialog.Menus.end())
		{
			complain("menu", changed.Label);
			continue;
		}
		menu->Chosen = changed.Chosen;
		bChanged = true;
	}
	if (Answer.Check && dialog.Check)
	{
		dialog.Check->bSet = *Answer.Check;
		bChanged = true;
	}
	if (bChanged && Question.OnChanged)
	{
		Question.OnChanged(dialog);
	}
}

uint32 DialogQueue_T::AnswerUnattended (Question_D& Question, const ui::AssetPickerHost_H& PickerHost)
{
	const EditorDialog_D& dialog = Question.Dialog;
	if (dialog.bBusy)
	{
		return static_cast<uint32>(dialog.Buttons.size());
	}
	if (!Question.Taken)
	{
		Question.Taken = TakeAnswer();
		if (!Question.Taken)
		{
			std::printf("[editor] nobody answers the dialog '%s': cancelled\n", dialog.Title.CStr());
			return static_cast<uint32>(dialog.Buttons.size()) - 1u;
		}
		MakeChanges(Question, *Question.Taken, PickerHost);
		if (dialog.bBusy)
		{
			return static_cast<uint32>(dialog.Buttons.size());   // the changes are planned first
		}
	}
	const auto button = std::ranges::find(dialog.Buttons, Question.Taken->Button, &DialogButton_D::Label);
	if (button == dialog.Buttons.end() || !button->Refusal.IsEmpty())
	{
		std::printf(
			"[editor] the dialog '%s' has no button '%s' that can be pressed: cancelled\n", dialog.Title.CStr(),
			Question.Taken->Button.CStr());
		return static_cast<uint32>(dialog.Buttons.size()) - 1u;
	}
	return static_cast<uint32>(button - dialog.Buttons.begin());
}

void DialogQueue_T::Draw (bool bUnattended, const ui::AssetPickerHost_H& PickerHost)
{
	if (Questions.empty())
	{
		return;
	}
	Question_D& shown = Questions.front();
	if (shown.DrawnFrames++ == 0u)
	{
		Picker.Close();
		if (shown.OnChanged)
		{
			shown.OnChanged(shown.Dialog);
		}
	}
	// Solid: a menu or the picker stands over the dialog's own text.
	ImVec4 ground = ImGui::GetStyleColorVec4(ImGuiCol_PopupBg);
	ground.w = 1.0f;
	ImGui::PushStyleColor(ImGuiCol_PopupBg, ground);
	uint32 pressed = DrawDialog(shown, PickerHost);
	ImGui::PopStyleColor();
	if (bUnattended && shown.DrawnFrames >= kUnattendedFrames)
	{
		pressed = AnswerUnattended(shown, PickerHost);
	}
	if (pressed >= shown.Dialog.Buttons.size())
	{
		return;
	}
	Picker.Close();
	// Out of the queue first: whoever hears of the answer may ask again.
	const Question_D answered = std::move(shown);
	Questions.pop_front();
	if (answered.OnAnswer)
	{
		answered.OnAnswer(answered.Dialog, pressed);
	}
}
}
