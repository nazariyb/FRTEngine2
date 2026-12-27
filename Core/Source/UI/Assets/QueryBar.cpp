#include "UI/Assets/QueryBar.h"

#include <algorithm>
#include <optional>
#include <utility>

#include "Assets/AssetTypes.h"
#include "Assets/Registry/AssetQuery.h"
#include "Assets/Registry/DataView.h"
#include "Assets/Registry/RegistryView.h"
#include "Diagnostics/Diagnostics.h"
#include "Reflect/TypeRegistry.h"
#include "UI/Assets/AssetStyle.h"
#include "UI/ImGuiString.h"
#include "Unicode/Ascii.h"

#if !defined(FRT_HEADLESS)
#include "imgui_internal.h"
#endif


#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)
namespace frt::ui
{
namespace
{
// ---- where the terms of a text that parses begin and end ----

constexpr bool IsSpace (char Ch) noexcept
{
	return Ch == ' ' || Ch == '\t' || Ch == '\r' || Ch == '\n';
}

[[nodiscard]] uint32 SkipSpace (FStringView Text, uint32 At) noexcept
{
	while (At < Text.Len() && IsSpace(Text[At]))
	{
		++At;
	}
	return At;
}

// Whether Word, which is ASCII, stands at At in either case. By its bytes and through no view of a part: At plus the word's
// length may be inside a letter.
[[nodiscard]] bool StandsAt (FStringView Text, uint32 At, FStringView Word) noexcept
{
	return At <= Text.Len() && Word.Len() <= Text.Len() - At
		&& std::equal(
			Word.begin(), Word.end(), Text.begin() + At,
			[] (char A, char B) { return ascii::ToLower(A) == ascii::ToLower(B); });
}

// A word that stands alone: "or", "in", "desc".
[[nodiscard]] bool IsWordAt (FStringView Text, uint32 At, FStringView Word) noexcept
{
	const uint32 end = At + Word.Len();
	return StandsAt(Text, At, Word)
		&& (end == Text.Len() || IsSpace(Text[end]) || Text[end] == '(' || Text[end] == ')');
}

// Behind the quote that closes the one at At.
[[nodiscard]] uint32 SkipQuoted (FStringView Text, uint32 At) noexcept
{
	const char quote = Text[At++];
	while (At < Text.Len() && Text[At] != quote)
	{
		At += Text[At] == '\\' && At + 1u < Text.Len() ? 2u : 1u;
	}
	return std::min(At + 1u, Text.Len());
}

// Whether a quote at At opens a value; elsewhere it is a character like any other: Olena's.
[[nodiscard]] bool OpensQuote (FStringView Text, uint32 Start, uint32 At) noexcept
{
	if (Text[At] != '"' && Text[At] != '\'')
	{
		return false;
	}
	if (At == Start)
	{
		return true;
	}
	const char before = Text[At - 1u];
	return before == ':' || before == '=' || before == '<' || before == '>'
		|| (before == '~' && At - Start >= 2u && Text[At - 2u] == ':');
}

// Behind the parenthesis that closes the one at At.
[[nodiscard]] uint32 SkipGroup (FStringView Text, uint32 At) noexcept
{
	uint32 depth = 0u;
	uint32 start = At;   // of the word that At is in
	while (At < Text.Len())
	{
		const char ch = Text[At];
		if (OpensQuote(Text, start, At))
		{
			At = SkipQuoted(Text, At);
			continue;
		}
		++At;
		if (ch == '(' || ch == ')' || ch == ',' || IsSpace(ch))
		{
			start = At;
		}
		if (ch == '(')
		{
			++depth;
		}
		else if (ch == ')' && --depth == 0u)
		{
			break;
		}
	}
	return At;
}

// Behind the term at At: a group, a word, "Key in (a, b)", "order:Key desc".
[[nodiscard]] uint32 SkipTerm (FStringView Text, uint32 At) noexcept
{
	if (Text[At] == '(')
	{
		return SkipGroup(Text, At);
	}
	const uint32 start = At;
	while (At < Text.Len() && !IsSpace(Text[At]) && Text[At] != '(' && Text[At] != ')')
	{
		At = OpensQuote(Text, start, At) ? SkipQuoted(Text, At) : At + 1u;
	}
	const uint32 next = SkipSpace(Text, At);
	if (IsWordAt(Text, next, "in"))
	{
		const uint32 list = SkipSpace(Text, next + 2u);
		if (list < Text.Len() && Text[list] == '(')
		{
			return SkipGroup(Text, list);
		}
	}
	if (StandsAt(Text, start, "order:"))
	{
		return IsWordAt(Text, next, "asc") ? next + 3u : IsWordAt(Text, next, "desc") ? next + 4u : At;
	}
	return At;
}


struct QueryTerm_D
{
	QueryChip_D Place;
	uint32 Alternative = 0u;   // how many "or" stand before it
	bool bWhole = false;       // rows, order: or limit:, which apply to the whole query wherever they stand
};


[[nodiscard]] std::vector<QueryTerm_D> FindTerms (FStringView Text)
{
	std::vector<QueryTerm_D> terms;
	uint32 alternative = 0u;
	for (uint32 at = SkipSpace(Text, 0u); at < Text.Len(); at = SkipSpace(Text, at))
	{
		if (IsWordAt(Text, at, "or"))
		{
			++alternative;
			at += 2u;
			continue;
		}
		const uint32 end = std::max(SkipTerm(Text, at), at + 1u);
		const bool bWhole = IsWordAt(Text, at, "rows") || StandsAt(Text, at, "order:") || StandsAt(Text, at, "limit:");
		terms.push_back({ { at, end }, alternative, bWhole });
		at = end;
	}
	return terms;
}

[[nodiscard]] bool HasAlternatives (const std::vector<QueryTerm_D>& Terms) noexcept
{
	return !Terms.empty() && Terms.front().Alternative != Terms.back().Alternative;
}

// The terms as they were typed. OutWhole gets those that apply to the whole query when "or" stands between the others: such
// a term may stand on neither side alone, nor in brackets.
[[nodiscard]] FString JoinTerms (FStringView Text, const std::vector<QueryTerm_D>& Terms, FString& OutWhole)
{
	const bool bAlternatives = HasAlternatives(Terms);
	FString joined;
	uint32 alternative = 0u;
	for (const QueryTerm_D& term : Terms)
	{
		const FStringView text = Text.Mid(term.Place.Begin, term.Place.End - term.Place.Begin);
		if (bAlternatives && term.bWhole)
		{
			OutWhole.Append(" ").Append(text);
			continue;
		}
		const char* const between = joined.IsEmpty() ? "" : term.Alternative != alternative ? " or " : " ";
		joined.Append(between).Append(text);
		alternative = term.Alternative;
	}
	return joined;
}

[[nodiscard]] bool Parses (FStringView Text, FString* OutError = nullptr)
{
	SDiagnostic error;
	if (assets::SAssetQuery::Parse(Text, &error))
	{
		return true;
	}
	if (OutError != nullptr)
	{
		*OutError = error.Column > 0u ? FString::Format("column {}: {}", error.Column, error.Message) : error.Message;
	}
	return false;
}

// The rows of a menu that is longer than this scroll.
constexpr float kMenuRows = 20.0f;


// The keys that a field of a picker gives away, as ImGui's callback hears of them.
struct FieldMoves_D
{
	int32 Lines = 0;
};


int OnFieldEvent (ImGuiInputTextCallbackData* Data)
{
	if (Data->EventFlag == ImGuiInputTextFlags_CallbackHistory)
	{
		static_cast<FieldMoves_D*>(Data->UserData)->Lines += Data->EventKey == ImGuiKey_UpArrow ? -1 : 1;
	}
	return 0;
}

[[nodiscard]] FStringLiteral DescribePredicate (assets::ESystemPredicate Predicate) noexcept
{
	switch (Predicate)
	{
		case assets::ESystemPredicate::BrokenRef: return "Refers to something that is gone";
		case assets::ESystemPredicate::Unused: return "Nothing refers to it";
		case assets::ESystemPredicate::LegacyRef: return "Refers by path as the old format did";
		case assets::ESystemPredicate::Excluded: return "Excluded by a rule";
		case assets::ESystemPredicate::Problem: return "Has problems";
		case assets::ESystemPredicate::StaleTags: return "Read by an older version of its type";
		case assets::ESystemPredicate::Primary: return "Primary asset";
		case assets::ESystemPredicate::Redirected: return "Found by a former name";
		case assets::ESystemPredicate::Unsaved: return "Has unsaved changes";
		case assets::ESystemPredicate::PendingMeta: return "Has no .meta yet";
	}
	return "";
}
}


std::vector<QueryChip_D> FindQueryChips (FStringView Text)
{
	std::vector<QueryChip_D> chips;
	if (!Parses(Text))
	{
		return chips;
	}
	const std::vector<QueryTerm_D> terms = FindTerms(Text);
	const bool bAlternatives = HasAlternatives(terms);
	std::optional<uint32> alternative;   // the one that chips[part] is of
	size_t part = 0u;
	for (const QueryTerm_D& term : terms)
	{
		if (bAlternatives && !term.bWhole && alternative == term.Alternative)
		{
			chips[part].End = term.Place.End;
			continue;
		}
		if (!term.bWhole)
		{
			alternative = term.Alternative;
			part = chips.size();
		}
		chips.push_back(term.Place);
	}
	return chips;
}

FString RemoveQueryChip (FStringView Text, const QueryChip_D& Chip)
{
	std::vector<QueryTerm_D> terms = FindTerms(Text);
	// What applies to the whole query stays, also where it stands inside the alternative that goes.
	std::erase_if(terms, [&Chip] (const QueryTerm_D& Term)
	{
		return Term.Place == Chip || (!Term.bWhole && Term.Place.Begin >= Chip.Begin && Term.Place.End <= Chip.End);
	});
	FString whole;
	FString left = JoinTerms(Text, terms, whole);
	return left.Append(whole);
}

FString AddQueryTerm (FStringView Text, FStringView Term)
{
	const FStringView text = Text.TrimStartAndEnd();
	if (text.IsEmpty())
	{
		return FString(Term);
	}
	const std::vector<QueryTerm_D> terms = FindTerms(text);
	if (!HasAlternatives(terms) || !Parses(text))
	{
		return FString::Format("{} {}", text, Term);
	}
	// A term binds closer than "or": it would narrow only the last alternative.
	FString whole;
	const FString joined = JoinTerms(text, terms, whole);
	return FString::Format("({}) {}{}", joined, Term, whole);
}


void QueryBar_T::Reparse ()
{
	ParseError.Clear();
	(void)Parses(Text, &ParseError);
	Chips = FindQueryChips(Text);
}

void QueryBar_T::SetText (FString NewText)
{
	if (Text != NewText)
	{
		Text = std::move(NewText);
		bReload = true;
		Reparse();
	}
}

void QueryBar_T::ReadTerms (const assets::CRegistryView& View)
{
	if (ReadFrame == ImGui::GetFrameCount() - 1 || ReadFrame == ImGui::GetFrameCount())
	{
		ReadFrame = ImGui::GetFrameCount();
		return;   // the menu is open: what it offers stays under the mouse
	}
	ReadFrame = ImGui::GetFrameCount();
	Types.clear();
	Labels.clear();
	const auto add = [] (std::vector<MenuTerm_D>& Terms, FString Label, FString Term)
	{
		if (std::ranges::find(Terms, Term, &MenuTerm_D::Term) == Terms.end())
		{
			Terms.push_back({ std::move(Label), std::move(Term) });
		}
	};
	std::vector<reflect::TypeId> seen;
	View.ForEachRecord([&] (assets::SRecordId Record)
	{
		assets::SAssetData data;
		if (!View.GetRecord(Record, data))
		{
			return;
		}
		if (std::ranges::find(seen, data.Type) == seen.end())
		{
			seen.push_back(data.Type);
			const FStringView name = assets::GetTypeName(data.Type);
			const FStringView shortName = assets::GetShortTypeName(name);
			// The short name where it means this type and no other.
			const FStringView said = reflect::CTypeRegistry::Get().Find(shortName).Type == data.Type ? shortName : name;
			add(Types, FString(shortName), FString::Format("type:{}", assets::CDataView::QuoteQueryValue(said)));
		}
		View.ForEachLabel(Record, [&] (FStringView Label, bool)
		{
			add(Labels, FString(Label), FString::Format("label:{}", assets::CDataView::QuoteQueryValue(Label)));
		});
	});
	std::ranges::sort(Types, {}, &MenuTerm_D::Label);
	std::ranges::sort(Labels, {}, &MenuTerm_D::Label);
}

bool QueryBar_T::DrawTerms (const std::vector<MenuTerm_D>& Terms, const char* Nothing)
{
	bool bAdded = false;
	if (Terms.empty())
	{
		ImGui::TextDisabled("%s", Nothing);
	}
	for (const MenuTerm_D& term : Terms)
	{
		if (ImGui::MenuItem(term.Label.CStr(), term.Term.CStr()))
		{
			SetText(AddQueryTerm(Text, term.Term));
			bAdded = true;
		}
	}
	return bAdded;
}

bool QueryBar_T::DrawMenus (const QueryBarHost_H& Host)
{
	bool bAdded = false;
	const float height = kMenuRows * ImGui::GetTextLineHeightWithSpacing();
	const auto drawMenu = [&] (const char* Name, auto&& DrawContent)
	{
		ImGui::SetNextWindowSizeConstraints(ImVec2(0.0f, 0.0f), ImVec2(FLT_MAX, height));
		if (ImGui::BeginMenu(Name))
		{
			DrawContent();
			ImGui::EndMenu();
		}
	};
	drawMenu("Type", [&]
	{
		ReadTerms(*Host.View);
		bAdded = DrawTerms(Types, "No assets yet.") || bAdded;
	});
	drawMenu("Label", [&]
	{
		ReadTerms(*Host.View);
		bAdded = DrawTerms(Labels, "No asset has a label.") || bAdded;
	});
	drawMenu("State", [&]
	{
		for (uint32 i = 0u; i < assets::SystemPredicateCount; ++i)
		{
			const auto predicate = static_cast<assets::ESystemPredicate>(i);
			const FString term = FString::Format("is:{}", assets::GetSystemPredicateName(predicate));
			if (ImGui::MenuItem(DescribePredicate(predicate).GetData(), term.CStr()))
			{
				SetText(AddQueryTerm(Text, term));
				bAdded = true;
			}
		}
	});
	if (Host.bVersionControl)
	{
		drawMenu("VCS", [&]
		{
			static const std::vector<MenuTerm_D> kStates = {
				{ "Modified", "vcs:modified" },
				{ "Added", "vcs:added" },
				{ "Deleted", "vcs:deleted" },
				{ "Not in version control", "vcs:untracked" },
				{ "In conflict", "vcs:conflicted" },
				{ "Open by somebody else", "vcs:openedbyother" },
				{ "Locked by somebody else", "vcs:locked" },
				{ "Behind the server", "vcs:outofdate" },
				{ "Unchanged", "vcs:clean" },
			};
			bAdded = DrawTerms(kStates, "") || bAdded;
		});
	}
	return bAdded;
}

QueryBarInput_D QueryBar_T::DrawField (const QueryBarHost_H& Host, float Width)
{
	QueryBarInput_D input;
	ImGui::PushID(this);
	const float button = Host.View != nullptr ? ImGui::GetFrameHeight() : 0.0f;
	ImGui::SetNextItemWidth(std::max(Width - button, ImGui::GetFontSize() * 4.0f));
	if (bFocus)
	{
		ImGui::SetKeyboardFocusHere();
		bFocus = false;
	}
	const ImGuiID id = ImGui::GetID("##query");
	if (bReload)
	{
		if (ImGuiInputTextState* const state = ImGui::GetInputTextState(id))
		{
			state->ReloadUserBufAndMoveToEnd();
		}
		bReload = false;
	}
	const bool bWrong = !ParseError.IsEmpty() || !Host.Error.IsEmpty();
	if (bWrong)
	{
		ImGui::PushStyleColor(
			ImGuiCol_FrameBg, ImVec4(kErrorColor.x * 0.4f, kErrorColor.y * 0.3f, kErrorColor.z * 0.3f, 1.0f));
	}
	FieldMoves_D moves;
	ImGuiInputTextFlags flags = ImGuiInputTextFlags_AutoSelectAll;
	flags |= Host.bEscapeClears ? ImGuiInputTextFlags_EscapeClearsAll : ImGuiInputTextFlags_None;
	flags |= Host.bTakesMoves ? ImGuiInputTextFlags_CallbackHistory : ImGuiInputTextFlags_None;
	input.bChanged = ui::InputTextWithHint("##query", Host.Hint, Text, flags, OnFieldEvent, &moves);
	bActive = ImGui::IsItemActive();
	// Enter ends the editing of a field: it is not active any more in the frame that hears of it.
	const bool bHeard = bActive || ImGui::IsItemDeactivated();
	if (bWrong)
	{
		ImGui::PopStyleColor();
	}
	if (input.bChanged)
	{
		Reparse();
	}
	if (bHeard)
	{
		input.bEnter = ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false);
		if (Host.bTakesMoves)
		{
			input.Lines = moves.Lines;
			for (const auto& [key, step] : { std::pair(ImGuiKey_PageUp, -1), std::pair(ImGuiKey_PageDown, 1) })
			{
				input.Pages += ImGui::IsKeyPressed(key) ? step : 0;
				ImGui::SetKeyOwner(key, id);   // or it would scroll the window and take the focus along
			}
		}
		else
		{
			input.bDown = ImGui::IsKeyPressed(ImGuiKey_DownArrow, false);
		}
	}
	if (Host.View != nullptr)
	{
		ImGui::SameLine(0.0f, 0.0f);
		if (ImGui::ArrowButton("##terms", ImGuiDir_Down))
		{
			ImGui::OpenPopup("##menus");
		}
		if (ImGui::IsItemHovered())
		{
			ImGui::SetTooltip("Search by type, label or state");
		}
		ImGui::SetNextWindowPos(ImVec2(ImGui::GetItemRectMin().x, ImGui::GetItemRectMax().y), ImGuiCond_Appearing);
		if (ImGui::BeginPopup("##menus"))
		{
			input.bChanged = DrawMenus(Host) || input.bChanged;
			ImGui::EndPopup();
		}
	}
	ImGui::PopID();
	return input;
}

bool QueryBar_T::DrawChips (const QueryBarHost_H& Host)
{
	const FStringView error = !ParseError.IsEmpty() ? ParseError.View() : Host.Error;
	if (!error.IsEmpty())
	{
		ImGui::PushStyleColor(ImGuiCol_Text, kErrorColor);
		ImGui::PushTextWrapPos(0.0f);
		ui::TextUnformatted(error);
		ImGui::PopTextWrapPos();
		ImGui::PopStyleColor();
	}
	const ImGuiStyle& style = ImGui::GetStyle();
	const float right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
	size_t removed = Chips.size();
	ImGui::PushID(this);
	for (size_t i = 0u; i < Chips.size(); ++i)
	{
		const FStringView part = Text.View().Mid(Chips[i].Begin, Chips[i].End - Chips[i].Begin);
		const float pad = style.FramePadding.x;
		const float width = ImGui::CalcTextSize(part.GetData(), part.GetData() + part.Len()).x
			+ ImGui::CalcTextSize(kClearText).x + 4.0f * pad;
		if (i != 0u)
		{
			ImGui::SameLine();
			if (ImGui::GetCursorPosX() + width > right)
			{
				ImGui::NewLine();
			}
		}
		const ImVec2 min = ImGui::GetCursorScreenPos();
		const float height = ImGui::GetTextLineHeight();
		ImGui::GetWindowDrawList()->AddRectFilled(
			min, ImVec2(min.x + width, min.y + height), ImGui::GetColorU32(ImGuiCol_FrameBg), height * 0.5f);
		ImGui::PushID(static_cast<int>(i));
		ImGui::SetCursorPosX(ImGui::GetCursorPosX() + pad);
		ui::TextUnformatted(part);
		ImGui::SameLine(0.0f, pad);
		ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, height * 0.5f);
		ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
		if (ImGui::SmallButton(kClearText))
		{
			removed = i;
		}
		ImGui::PopStyleColor();
		ImGui::PopStyleVar();
		if (ImGui::IsItemHovered())
		{
			ImGui::SetTooltip("Take this out of the search");
		}
		ImGui::PopID();
	}
	ImGui::PopID();
	if (removed == Chips.size())
	{
		return false;
	}
	SetText(RemoveQueryChip(Text, Chips[removed]));
	return true;
}
}
#endif
