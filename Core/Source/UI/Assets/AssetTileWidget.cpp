#include "UI/Assets/AssetTileWidget.h"

#include <algorithm>
#include <cstring>
#include <utility>

#include "Hash/StableHash.h"
#include "UI/ImGuiString.h"
#include "Unicode/DisplayText.h"

#if !defined(FRT_HEADLESS)
#include "imgui_internal.h"
#endif


#if FRT_WITH_DEV_TOOLS
// Without the widgets too: the class is exported whole, and the copy that comes with it needs this one.
size_t frt::ui::AssetSelectionScope_T::EntryHasher_T::operator() (const assets::SelectionEntry_D& Entry) const noexcept
{
	return static_cast<size_t>(assets::MakeAssetId64(Entry.Asset).Value ^ Entry.Path.GetHash());
}
#endif


#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)
namespace frt::ui
{
namespace
{
constexpr const char* kCut = "...";
constexpr float kPaneDimming = 0.45f;   // of the selection in a pane that has not the keyboard
constexpr float kBusyAlpha = 0.45f;     // of a tile that waits for a command
constexpr ImVec4 kFolderColor(0.78f, 0.64f, 0.33f, 1.0f);
constexpr ImVec4 kGlyphBackColor(0.05f, 0.05f, 0.05f, 0.75f);

[[nodiscard]] float MeasureText (FStringView Text)
{
	return ImGui::CalcTextSize(Text.GetData(), Text.GetData() + Text.Len()).x;
}

// The bytes of the longest beginning of Text that fits, whole characters.
[[nodiscard]] uint32 FitStart (FStringView Text, float Width)
{
	const char* rest = Text.GetData();
	(void)ImGui::GetFont()->CalcTextSizeA(
		ImGui::GetFontSize(), std::max(Width, 1.0f), 0.0f, Text.GetData(), Text.GetData() + Text.Len(), &rest);
	return static_cast<uint32>(rest - Text.GetData());
}

// The bytes of the longest end of Text that fits.
[[nodiscard]] uint32 FitEnd (FStringView Text, float Width)
{
	uint32 begin = Text.Len();
	float width = 0.0f;
	while (begin > 0u)
	{
		uint32 before = begin - 1u;
		while (before > 0u && (static_cast<uint8>(Text[before]) & 0xC0u) == 0x80u)
		{
			--before;
		}
		width += MeasureText(Text.Mid(before, begin - before));
		if (width > Width)
		{
			break;
		}
		begin = before;
	}
	return Text.Len() - begin;
}

// A line ends behind a word where there is one in its last part: T_Floor_ | Old.
[[nodiscard]] uint32 FindBreak (FStringView Text, uint32 Fits)
{
	for (uint32 at = Fits; at > Fits / 2u; --at)
	{
		const char ch = Text[at - 1u];
		if (ch == '_' || ch == ' ' || ch == '-' || ch == '.' || ch == '/')
		{
			return at;
		}
	}
	return Fits;
}

[[nodiscard]] FString CutLine (FStringView Text, float Width)
{
	const float room = Width - MeasureText(kCut);
	const uint32 end = FitEnd(Text, room * 0.5f);
	const FStringView start = Text.Left(Text.Len() - end);
	const uint32 begin = room > 0.0f ? FitStart(start, room - MeasureText(Text.Right(end))) : 0u;
	return FString(Text.Left(begin)).Append(kCut).Append(Text.Right(end));
}

// The capitals of a type: DT for DataTable<AmmoRow>.
[[nodiscard]] FString MakeInitials (FStringView Type)
{
	FString initials;
	for (const char ch : Type)
	{
		if (ch == '<' || initials.Len() == 3u)
		{
			break;
		}
		if (ch >= 'A' && ch <= 'Z')
		{
			initials += ch;
		}
	}
	return initials.IsEmpty() ? FString("?") : initials;
}

void DrawIcon (const assets::AssetTile_D& Tile, ImVec2 Min, float Size)
{
	ImDrawList& list = *ImGui::GetWindowDrawList();
	const float round = Size * 0.06f;
	if (Tile.bFolder)
	{
		const ImU32 color = ImGui::GetColorU32(kFolderColor);
		list.AddRectFilled(
			ImVec2(Min.x + Size * 0.12f, Min.y + Size * 0.20f), ImVec2(Min.x + Size * 0.50f, Min.y + Size * 0.40f),
			color, round);
		list.AddRectFilled(
			ImVec2(Min.x + Size * 0.12f, Min.y + Size * 0.28f), ImVec2(Min.x + Size * 0.88f, Min.y + Size * 0.80f),
			color, round);
		if (Tile.bRules)
		{
			// The mark of its Assets.yml: three lines, as of a page.
			const ImU32 ink = ImGui::GetColorU32(kGlyphBackColor);
			for (int line = 0; line < 3; ++line)
			{
				const float y = Min.y + Size * (0.60f + 0.05f * static_cast<float>(line));
				list.AddLine(
					ImVec2(Min.x + Size * 0.66f, y), ImVec2(Min.x + Size * 0.82f, y), ink,
					std::max(Size * 0.02f, 1.0f));
			}
		}
		return;
	}
	// A colour for each type, the same in every run.
	const float hue = static_cast<float>(FStringView(Tile.Type).Left(24u).GetHash() % 360u) / 360.0f;
	ImVec4 color(0.0f, 0.0f, 0.0f, 1.0f);
	ImGui::ColorConvertHSVtoRGB(hue, 0.45f, 0.42f, color.x, color.y, color.z);
	const float edge = Size * 0.10f;
	list.AddRectFilled(
		ImVec2(Min.x + edge, Min.y + edge), ImVec2(Min.x + Size - edge, Min.y + Size - edge), ImGui::GetColorU32(color),
		round);
	const FString initials = MakeInitials(Tile.Type);
	const float height = Size * 0.32f;
	const ImVec2 text = ImGui::GetFont()->CalcTextSizeA(height, FLT_MAX, 0.0f, initials.CStr());
	list.AddText(
		ImGui::GetFont(), height, ImVec2(Min.x + (Size - text.x) * 0.5f, Min.y + (Size - text.y) * 0.5f),
		ImGui::GetColorU32(ImGuiCol_Text), initials.CStr());
}

void DrawPictureAt (const assets::AssetTile_D& Tile, ImTextureID Picture, ImVec2 Min, float Size)
{
	if (Picture != ImTextureID_Invalid)
	{
		ImGui::GetWindowDrawList()->AddImage(
			ImTextureRef(Picture), Min, ImVec2(Min.x + Size, Min.y + Size), ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f),
			ImGui::GetColorU32(IM_COL32_WHITE));
		return;
	}
	DrawIcon(Tile, Min, Size);
}

// Text on a dark ground, readable over any picture. Its right edge; whether the mouse is over it.
float DrawSign (ImVec2 Min, const char* Text, const ImVec4& Color, bool& bOutHovered)
{
	const ImVec2 size = ImGui::CalcTextSize(Text);
	const float pad = ImGui::GetFontSize() * 0.12f;
	const ImVec2 max(Min.x + size.x + 2.0f * pad, Min.y + size.y);
	ImDrawList& list = *ImGui::GetWindowDrawList();
	list.AddRectFilled(Min, max, ImGui::GetColorU32(kGlyphBackColor), pad * 2.0f);
	list.AddText(ImVec2(Min.x + pad, Min.y), ImGui::GetColorU32(Color), Text);
	bOutHovered = ImGui::IsMouseHoveringRect(Min, max);
	return max.x;
}

[[nodiscard]] FString JoinTooltips (const assets::AssetTile_D& Tile, size_t First)
{
	FString text;
	for (size_t i = First; i < Tile.Badges.size(); ++i)
	{
		text.Append(text.IsEmpty() ? "" : "\n").Append(Tile.Badges[i].Tooltip);
	}
	return text;
}

[[nodiscard]] FString GetBadgeTooltip (const assets::AssetTileBadge_D& Badge)
{
	return Badge.Tooltip.IsEmpty() ? FString(assets::GetBadgeText(Badge.Badge)) : Badge.Tooltip;
}

void ShowTooltip (FStringView Text)
{
	if (ImGui::BeginTooltip())
	{
		ImGui::PushTextWrapPos(ImGui::GetFontSize() * kDialogWidth);
		TextUnformatted(Text);
		ImGui::PopTextWrapPos();
		ImGui::EndTooltip();
	}
}

// All of a tile that a glance at it does not say: where it is, what it is, and what its most important signs mean.
[[nodiscard]] FString GetTileTooltip (const assets::AssetTile_D& Tile, FStringView VersionControl)
{
	FString text = unicode::ToDisplayText(Tile.Path);
	const auto add = [&text] (FStringView Line)
	{
		if (!Line.IsEmpty())
		{
			text.Append("\n").Append(Line);
		}
	};
	add(Tile.Type);
	add(assets::DescribeVcs(VersionControl, Tile.Vcs, Tile.VcsOwner));
	if (!Tile.Badges.empty() && Tile.Badges.front().Badge <= assets::AssetBadge_E::Problems)
	{
		const assets::AssetTileBadge_D& badge = Tile.Badges.front();
		add(badge.Problem.IsEmpty() ? GetBadgeTooltip(badge) : badge.Problem);
	}
	// Behind a more important sign too. The reason of a build that failed may be the problem itself.
	const auto problems =
		std::ranges::find(Tile.Badges, assets::AssetBadge_E::Problems, &assets::AssetTileBadge_D::Badge);
	if (problems != Tile.Badges.end() && !text.Contains(problems->Problem))
	{
		add(problems->Problem);
	}
	return text;
}

// The badges and the letter over a tile's picture. What the mouse is over, empty: none of them.
[[nodiscard]] FString DrawSigns (const assets::AssetTile_D& Tile, ImVec2 Min, float Size)
{
	constexpr size_t kShown = 2u;
	FString tooltip;
	const float gap = ImGui::GetFontSize() * 0.15f;
	ImVec2 at(Min.x + gap, Min.y + gap);
	bool bHovered = false;
	for (size_t i = 0u; i < std::min(Tile.Badges.size(), kShown); ++i)
	{
		const AssetGlyph_D& glyph = GetBadgeGlyph(Tile.Badges[i]);
		at.x = DrawSign(at, glyph.Text, glyph.Color, bHovered) + gap;
		tooltip = bHovered ? GetBadgeTooltip(Tile.Badges[i]) : tooltip;
	}
	if (Tile.Badges.size() > kShown)
	{
		const FString more = FString::Format("+{}", Tile.Badges.size() - kShown);
		(void)DrawSign(at, more.CStr(), kInfoColor, bHovered);
		tooltip = bHovered ? JoinTooltips(Tile, kShown) : tooltip;
	}
	const char letter = assets::GetVcsLetter(Tile.Vcs);
	if (letter != '\0')
	{
		const char text[] = { letter, '\0' };
		const ImVec2 size = ImGui::CalcTextSize(text);
		const float pad = ImGui::GetFontSize() * 0.12f;
		const ImVec2 place(Min.x + Size - size.x - 2.0f * pad - gap, Min.y + Size - size.y - gap);
		(void)DrawSign(place, text, ImGui::GetStyleColorVec4(ImGuiCol_Text), bHovered);
		tooltip = bHovered ? assets::DescribeVcs(Tile.Vcs, Tile.VcsOwner) : tooltip;
	}
	return tooltip;
}

// ---- dragging: one drag at a time, main thread ----
std::vector<assets::SelectionEntry_D> gDragged;
FString gDraggedName;
assets::AssetTile_D gDraggedTile;                    // what its icon goes by
bool gbDraggedTile = false;                          // it has one
ImTextureID gDraggedPicture = ImTextureID_Invalid;   // of the frame gDraggedPictureFrame, and dead after it
int gDraggedPictureFrame = -1;
AssetDropOffer_D gOffer;   // of the place under the mouse
int gOfferFrame = -1;      // in which frame it was made
int gTooltipFrame = -1;    // in which frame the drag was last shown
int gEndFrame = -1;        // in which frame it ended, by a drop or by Esc

[[nodiscard]] bool IsDraggingAssets ()
{
	const ImGuiPayload* const payload = ImGui::GetDragDropPayload();
	return payload != nullptr && payload->IsDataType(kAssetPayload);
}

// What goes along with the mouse, once a frame. The item that the drag began on may have been scrolled away since.
void DrawDrag ()
{
	const int frame = ImGui::GetFrameCount();
	if (!IsDraggingAssets() || gTooltipFrame == frame)
	{
		return;
	}
	gTooltipFrame = frame;
	if (ImGui::IsKeyPressed(ImGuiKey_Escape, false))
	{
		ImGui::ClearDragDrop();
		ImGui::ClearActiveID();   // or it would begin again: the button is still down
		gEndFrame = frame;
		return;
	}
	// The place under the mouse may be drawn after this: what it said in the last frame counts too.
	const bool bOffered = gOfferFrame >= frame - 1;
	if (!ImGui::BeginTooltip())
	{
		return;
	}
	if (gbDraggedTile)
	{
		const ImTextureID picture = gDraggedPictureFrame == frame ? gDraggedPicture : ImTextureID_Invalid;
		DrawAssetPicture(gDraggedTile, picture, 2.0f * ImGui::GetTextLineHeightWithSpacing());
		ImGui::SameLine();
	}
	ImGui::BeginGroup();
	TextUnformatted(
		gDragged.size() > 1u ? FString::Format("{} and {} more", gDraggedName, gDragged.size() - 1u) : gDraggedName);
	if (bOffered && !gOffer.Refusal.IsEmpty())
	{
		ImGui::SetMouseCursor(ImGuiMouseCursor_NotAllowed);
		ImGui::PushStyleColor(ImGuiCol_Text, kErrorColor);
		TextUnformatted(gOffer.Refusal);
		ImGui::PopStyleColor();
	}
	else if (bOffered && !gOffer.Text.IsEmpty())
	{
		TextUnformatted(gOffer.Text);
	}
	ImGui::EndGroup();
	ImGui::EndTooltip();
}
}


// ---------------- One asset ----------------

const AssetGlyph_D& GetBadgeGlyph (const assets::AssetTileBadge_D& Badge) noexcept
{
	switch (Badge.Badge)
	{
		case assets::AssetBadge_E::Failed: return kFailedGlyph;
		case assets::AssetBadge_E::Crashed: return kCrashedGlyph;
		case assets::AssetBadge_E::ImporterUnavailable: return kImporterUnavailableGlyph;
		case assets::AssetBadge_E::MetaMissing: return kMetaMissingGlyph;
		case assets::AssetBadge_E::Problems:
			return Badge.Severity == ESeverity::Error ? kErrorGlyph
				: Badge.Severity == ESeverity::Warning ? kProblemsGlyph
				: kInfoGlyph;
		case assets::AssetBadge_E::Building: return kBuildingGlyph;
		case assets::AssetBadge_E::MetaPending: return kMetaPendingGlyph;
		case assets::AssetBadge_E::Redirected: return kRedirectedGlyph;
		case assets::AssetBadge_E::Unsaved: return kUnsavedGlyph;
	}
	return kInfoGlyph;
}

bool DrawAssetBadges (const assets::AssetTile_D& Tile, uint32 MaxShown)
{
	const size_t shown = std::min<size_t>(Tile.Badges.size(), MaxShown);
	for (size_t i = 0u; i < shown; ++i)
	{
		if (i != 0u)
		{
			ImGui::SameLine(0.0f, ImGui::GetFontSize() * 0.25f);
		}
		const AssetGlyph_D& glyph = GetBadgeGlyph(Tile.Badges[i]);
		ImGui::TextColored(glyph.Color, "%s", glyph.Text);
		if (ImGui::IsItemHovered())
		{
			ShowTooltip(GetBadgeTooltip(Tile.Badges[i]));
		}
	}
	if (Tile.Badges.size() > shown)
	{
		if (shown != 0u)
		{
			ImGui::SameLine(0.0f, ImGui::GetFontSize() * 0.25f);
		}
		ImGui::TextDisabled("+%d", static_cast<int>(Tile.Badges.size() - shown));
		if (ImGui::IsItemHovered())
		{
			ShowTooltip(JoinTooltips(Tile, shown));
		}
	}
	return !Tile.Badges.empty();
}

bool DrawVcsLetter (const assets::AssetTile_D& Tile)
{
	const char letter = assets::GetVcsLetter(Tile.Vcs);
	if (letter == '\0')
	{
		return false;
	}
	TextUnformatted(FStringView(&letter, 1u));
	if (ImGui::IsItemHovered())
	{
		ShowTooltip(assets::DescribeVcs(Tile.Vcs, Tile.VcsOwner));
	}
	return true;
}

void DrawOverItem (TFunctionRef<void()> DrawContent)
{
	ImGuiWindowTempData& layout = ImGui::GetCurrentWindow()->DC;
	const ImGuiLastItemData item = ImGui::GetCurrentContext()->LastItemData;
	const ImVec2 cursor = layout.CursorPos;
	const ImVec2 previous = layout.CursorPosPrevLine;
	const ImVec2 maximum = layout.CursorMaxPos;
	const ImVec2 ideal = layout.IdealMaxPos;
	const ImVec2 currentSize = layout.CurrLineSize;
	const ImVec2 previousSize = layout.PrevLineSize;
	const float currentBase = layout.CurrLineTextBaseOffset;
	const float previousBase = layout.PrevLineTextBaseOffset;
	const bool bSameLine = layout.IsSameLine;
	const bool bSet = layout.IsSetPos;
	DrawContent();
	layout.CursorPos = cursor;
	layout.CursorPosPrevLine = previous;
	layout.CursorMaxPos = maximum;
	layout.IdealMaxPos = ideal;
	layout.CurrLineSize = currentSize;
	layout.PrevLineSize = previousSize;
	layout.CurrLineTextBaseOffset = currentBase;
	layout.PrevLineTextBaseOffset = previousBase;
	layout.IsSameLine = bSameLine;
	layout.IsSetPos = bSet;
	ImGui::GetCurrentContext()->LastItemData = item;
}

void DrawAssetPicture (const assets::AssetTile_D& Tile, ImTextureID Picture, float Size)
{
	const ImVec2 min = ImGui::GetCursorScreenPos();
	ImGui::Dummy(ImVec2(Size, Size));
	if (ImGui::IsItemVisible())
	{
		DrawPictureAt(Tile, Picture, min, Size);
	}
}

std::vector<FString> CutText (FStringView Text, float Width, uint32 MaxLines)
{
	std::vector<FString> lines;
	FStringView rest = Text;
	while (lines.size() + 1u < MaxLines)
	{
		const uint32 fits = std::max(FitStart(rest, Width), 1u);
		if (fits >= rest.Len())
		{
			break;
		}
		const uint32 cut = FindBreak(rest, fits);
		lines.emplace_back(rest.Left(cut));
		rest = rest.RightChop(cut);
	}
	lines.push_back(MeasureText(rest) <= Width ? FString(rest) : CutLine(rest, Width));
	return lines;
}

void DrawTextCut (FStringView Text, float Width)
{
	const FString line = CutText(Text, Width, 1u).front();
	TextUnformatted(line);
	if (line != Text && ImGui::IsItemHovered())
	{
		ShowTooltip(Text);
	}
}


// ---------------- A tile in a grid ----------------

ImVec2 GetAssetTileSize (float TileSize, bool bFolderLine)
{
	const float em = ImGui::GetFontSize();
	const float line = ImGui::GetTextLineHeight();
	const float lines = (TileSize < kSmallTileSize ? 1.0f : 3.0f) + (bFolderLine ? 1.0f : 0.0f);
	return ImVec2(TileSize * em, TileSize * em + lines * line + em * 0.25f);
}

AssetTileClick_D DrawAssetTile (const assets::AssetTile_D& Tile, const AssetTileLook_D& Look)
{
	AssetTileClick_D click;
	const float em = ImGui::GetFontSize();
	const float picture = Look.Size * em;
	const ImVec2 size = GetAssetTileSize(Look.Size, Look.bFolderLine);
	const ImVec2 min = ImGui::GetCursorScreenPos();
	const ImVec2 max(min.x + size.x, min.y + size.y);

	ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * (Look.bDimmed ? kBusyAlpha : 1.0f));
	ImVec4 fill = ImGui::GetStyleColorVec4(ImGuiCol_Header);
	fill.w *= Look.bPaneFocused ? 1.0f : kPaneDimming;
	ImGui::PushStyleColor(ImGuiCol_Header, fill);
	ImGui::Selectable("##tile", Look.bSelected, ImGuiSelectableFlags_AllowOverlap, size);
	ImGui::PopStyleColor();
	if (!ImGui::IsItemVisible())
	{
		ImGui::PopStyleVar();
		return click;
	}
	const bool bHovered = ImGui::IsItemHovered();
	const bool bTooltip = ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip);
	click.bOpen = bHovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);

	ImDrawList& list = *ImGui::GetWindowDrawList();
	DrawPictureAt(Tile, Look.Picture, min, picture);
	if (Look.bSelected)
	{
		ImVec4 border = ImGui::GetStyleColorVec4(ImGuiCol_NavCursor);
		border.w *= Look.bPaneFocused ? 1.0f : kPaneDimming;
		list.AddRect(
			min, max, ImGui::GetColorU32(border), ImGui::GetStyle().FrameRounding, 0, std::max(em * 0.1f, 1.0f));
	}
	FString tooltip = DrawSigns(Tile, min, picture);
	if (!bHovered)
	{
		tooltip.Clear();   // a menu or another window is over the sign
	}

	// ---- the texts ----
	const float pad = em * 0.2f;
	const bool bArrow = Tile.bExpandable && !Tile.bFolder;
	const float arrow = bArrow ? em : 0.0f;
	const float line = ImGui::GetTextLineHeight();
	const bool bSmall = Look.Size < kSmallTileSize;
	float y = min.y + picture;
	const auto drawLine = [&] (FStringView Text, float Width, ImU32 Color)
	{
		const FString cut = CutText(Text, Width, 1u).front();
		list.AddText(ImVec2(min.x + pad, y), Color, cut.CStr());
		y += line;
	};
	const ImU32 ink = ImGui::GetColorU32(ImGuiCol_Text);
	const ImU32 grey = ImGui::GetColorU32(ImGuiCol_TextDisabled);
	const float width = size.x - 2.0f * pad;
	const std::vector<FString> name = CutText(Tile.Name, width - arrow, bSmall ? 1u : 2u);
	for (const FString& part : name)
	{
		list.AddText(ImVec2(min.x + pad, y), ink, part.CStr());
		y += line;
	}
	if (!bSmall)
	{
		drawLine(Tile.bFolder ? FString::Format("{}", Tile.AssetCount) : Tile.Type, width, grey);
	}
	if (Look.bFolderLine)
	{
		drawLine(Tile.Folder, width, grey);
	}
	if (bArrow)
	{
		DrawOverItem([&]
		{
			ImGui::SetCursorScreenPos(ImVec2(max.x - arrow - pad * 0.5f, min.y + picture));
			click.bExpand = ImGui::InvisibleButton("##expand", ImVec2(arrow, line), ImGuiButtonFlags_EnableNav);
			if (ImGui::IsItemHovered())
			{
				list.AddRectFilled(
					ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), ImGui::GetColorU32(ImGuiCol_ButtonHovered), pad);
				tooltip = Look.bExpanded ? "Hide what is in it" : "Show what is in it";
				click.bOpen = false;
			}
			ImGui::RenderArrow(
				&list, ImVec2(max.x - arrow, min.y + picture), ink, Look.bExpanded ? ImGuiDir_Down : ImGuiDir_Right,
				0.8f);
		});
	}
	ImGui::PopStyleVar();
	if (tooltip.IsEmpty() && bTooltip)
	{
		tooltip = GetTileTooltip(Tile, Look.VersionControl);
	}
	if (!tooltip.IsEmpty() && !IsDraggingAssets())
	{
		ShowTooltip(tooltip);
	}
	return click;
}


// ---------------- What is selected ----------------

void AssetSelectionScope_T::ReadSelection ()
{
	if (ReadRevision == Selection->GetRevision())
	{
		return;
	}
	ReadRevision = Selection->GetRevision();
	Selected.clear();
	for (const assets::SelectionEntry_D& entry : Selection->GetEntries())
	{
		Selected.insert(assets::WithoutField(entry));
	}
}

void AssetSelectionScope_T::FollowRangeStart (ImGuiMultiSelectIO& Io)
{
	// Not through Io.RangeSrcReset, which counts only while the pane has the keyboard.
	ImGuiMultiSelectState& state = *ImGui::GetCurrentContext()->CurrentMultiSelect->Storage;
	const auto standsAt = [this] (int64 Place)
	{
		return Place >= 0 && Place < static_cast<int64>(ItemCount)
			&& GetEntry(static_cast<uint32>(Place)) == RangeStart;
	};
	int64 place = state.RangeSrcItem;
	if (!RangeStart.Asset.IsValid() && RangeStart.Path.IsEmpty())
	{
		place = ImGuiSelectionUserData_Invalid;
	}
	else if (!standsAt(place))
	{
		place = 0;
		while (place < static_cast<int64>(ItemCount) && !standsAt(place))
		{
			++place;
		}
		place = place < static_cast<int64>(ItemCount) ? place : ImGuiSelectionUserData_Invalid;
	}
	state.RangeSrcItem = place;
	Io.RangeSrcItem = place;
	Needed = static_cast<int>(place);
}

void AssetSelectionScope_T::Begin (assets::AssetSelection_T& InSelection, uint32 Count, Entry_T InGetEntry, bool bGrid)
{
	Selection = &InSelection;
	GetEntry = std::move(InGetEntry);
	ItemCount = Count;
	ReadSelection();
	const ImGuiContext& context = *ImGui::GetCurrentContext();
	if (ChosenFrame != context.FrameCount - 1)
	{
		bChosen = false;   // held back, and then the pane was not drawn any more
	}
	// Esc ends a drag, and the selection stays.
	const bool bEscapeClears = !IsDraggingAssets() && gEndFrame != ImGui::GetFrameCount();
	// ImGui puts the keyboard on the first item of a window that opens, which is nobody's choice.
	const bool bLanded = Landing != 0u && context.NavJustMovedToId == Landing;
	const ImGuiMultiSelectFlags flags = ImGuiMultiSelectFlags_ClearOnClickVoid
		| ImGuiMultiSelectFlags_SelectOnClickRelease
		| (bEscapeClears ? ImGuiMultiSelectFlags_ClearOnEscape : ImGuiMultiSelectFlags_None)
		| (bLanded
			? ImGuiMultiSelectFlags_NoAutoSelect | ImGuiMultiSelectFlags_NoAutoClear
			: ImGuiMultiSelectFlags_None)
		| (bGrid
			? ImGuiMultiSelectFlags_BoxSelect2d | ImGuiMultiSelectFlags_NavWrapX
			: ImGuiMultiSelectFlags_BoxSelect1d);
	// ImGui insists on some place when Shift moves the keyboard. The right one is told right after.
	if (ImGuiMultiSelectState* const state = ImGui::GetMultiSelectState(ImGui::GetCurrentWindow()->IDStack.back()))
	{
		state->RangeSrcItem = std::max<ImGuiSelectionUserData>(state->RangeSrcItem, 0);
	}
	ImGuiMultiSelectIO& io =
		*ImGui::BeginMultiSelect(flags, static_cast<int>(Selected.size()), static_cast<int>(ItemCount));
	FollowRangeStart(io);
	Apply(io);
}

bool AssetSelectionScope_T::BeginItem (uint32 Index)
{
	const assets::SelectionEntry_D entry = GetEntry(Index);
	const size_t hash = EntryHasher_T()(entry);
	// By what it is and not by its place, so that the keyboard stays on it when the list is sorted.
	ImGui::PushID(static_cast<int>(hash ^ (hash >> 32u)));
	ImGui::SetNextItemSelectionUserData(static_cast<ImGuiSelectionUserData>(Index));
	return Selected.contains(entry);
}

void AssetSelectionScope_T::EndItem ()
{
	ImGui::PopID();
}

void AssetSelectionScope_T::SetSelected (const assets::SelectionEntry_D& Entry, bool bSelected)
{
	if (!Entry.Asset.IsValid() && Entry.Path.IsEmpty())
	{
		return;
	}
	if (!bSelected)
	{
		ChosenSet.erase(Entry);
	}
	else if (ChosenSet.insert(Entry).second)
	{
		Chosen.push_back(Entry);
	}
}

void AssetSelectionScope_T::Apply (const ImGuiMultiSelectIO& Requests)
{
	for (const ImGuiSelectionRequest& request : Requests.Requests)
	{
		if (!bChosen)
		{
			bChosen = true;
			Chosen = Selection->GetEntries();
			std::ranges::transform(Chosen, Chosen.begin(), assets::WithoutField);
			ChosenSet = Selected;
			const assets::SelectionEntry_D* const focused = Selection->GetFocused();
			ChosenFocus = focused != nullptr ? assets::WithoutField(*focused) : assets::SelectionEntry_D {};
		}
		if (request.Type == ImGuiSelectionRequestType_SetAll)
		{
			if (!request.Selected)
			{
				Chosen.clear();
				ChosenSet.clear();
				continue;
			}
			for (uint32 i = 0u; i < ItemCount; ++i)
			{
				SetSelected(GetEntry(i), true);
			}
		}
		else if (request.Type == ImGuiSelectionRequestType_SetRange)
		{
			const int64 first = std::max<int64>(request.RangeFirstItem, 0);
			const int64 last = std::min<int64>(request.RangeLastItem, static_cast<int64>(ItemCount) - 1);
			for (int64 i = first; i <= last; ++i)
			{
				SetSelected(GetEntry(static_cast<uint32>(i)), request.Selected);
			}
			if (request.Selected && first <= last)
			{
				// The one that was clicked, at whichever end of the range it is.
				ChosenFocus = GetEntry(static_cast<uint32>(request.RangeDirection < 0 ? first : last));
			}
		}
	}
}

void AssetSelectionScope_T::End ()
{
	ImGuiContext& context = *ImGui::GetCurrentContext();
	Landing = !context.NavInitRequestFromMove && context.NavInitResult.FocusScopeId == context.CurrentFocusScopeId
		? context.NavInitResult.ID
		: 0u;
	const ImGuiMultiSelectState* const state = context.CurrentMultiSelect->Storage;
	// ImGui takes a menu that was opened from the pane for a part of it, and the menu is drawn later: a press on one of its lines
	// that lies over the pane would be one beside the items, which gives the pane the keyboard and so closes the menu.
	const bool bIsElsewhere = context.HoveredId == 0u
		&& !ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows | ImGuiHoveredFlags_NoPopupHierarchy);
	if (bIsElsewhere)
	{
		context.HoveredId = context.CurrentWindow->ID;
	}
	Apply(*ImGui::EndMultiSelect());
	if (bIsElsewhere)
	{
		context.HoveredId = 0u;
	}
	const int64 rangeStart = state->RangeSrcItem;
	RangeStart = rangeStart >= 0 && rangeStart < static_cast<int64>(ItemCount)
		? GetEntry(static_cast<uint32>(rangeStart))
		: assets::SelectionEntry_D {};
	bPaneFocused = ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows);
	ChosenFrame = context.FrameCount;
	// A right click selects with its press. A field that lost the keyboard to it gives what was typed when it is drawn next:
	// if it stands before this pane, in the next frame, which has to show the old selection still.
	const bool bFieldHasToGive = context.InputTextDeactivatedState.ID != 0u;
	if (bChosen && !bFieldHasToGive)
	{
		std::vector<assets::SelectionEntry_D> entries;
		uint32 focused = ~0u;   // the last one, if the one with the focus is not selected any more
		for (assets::SelectionEntry_D& entry : Chosen)
		{
			// Out of the set, so that one that went and came back is there once.
			if (ChosenSet.erase(entry) == 0u)
			{
				continue;
			}
			focused = entry == ChosenFocus ? static_cast<uint32>(entries.size()) : focused;
			entries.push_back(std::move(entry));
		}
		Selection->Select(std::move(entries), focused);
		Chosen.clear();
		ChosenSet.clear();
		bChosen = false;
	}
	Selection = nullptr;
	GetEntry = {};
	DrawDrag();
}


// ---------------- Dragging ----------------

void DragAsset (
	const assets::SelectionEntry_D& Entry,
	FStringView Name,
	const assets::AssetSelection_T* Selection,
	const AssetDrag_D& Drag)
{
	if (!ImGui::BeginDragDropSource(ImGuiDragDropFlags_SourceNoPreviewTooltip))
	{
		return;
	}
	if (!IsDraggingAssets())
	{
		gDragged = { Entry };
		if (Selection != nullptr && Selection->IsSelected(Entry))
		{
			gDragged = Selection->GetEntries();
			if (Drag.KeepShown)
			{
				Drag.KeepShown(gDragged);
			}
		}
		gDraggedName = FString(Name);
		gbDraggedTile = Drag.Tile != nullptr;
		gDraggedTile = gbDraggedTile ? *Drag.Tile : assets::AssetTile_D {};
		gOfferFrame = -1;
	}
	gDraggedPicture = Drag.Picture;
	gDraggedPictureFrame = ImGui::GetFrameCount();
	ImGui::SetDragDropPayload(kAssetPayload, nullptr, 0u);
	ImGui::EndDragDropSource();
	DrawDrag();
}

const std::vector<assets::SelectionEntry_D>* GetDraggedAssets () noexcept
{
	return IsDraggingAssets() || gEndFrame == ImGui::GetFrameCount() ? &gDragged : nullptr;
}

bool AcceptAssets (const std::function<AssetDropOffer_D(const std::vector<assets::SelectionEntry_D>& Dragged)>& Judge)
{
	if (!ImGui::BeginDragDropTarget())
	{
		return false;
	}
	bool bDropped = false;
	if (IsDraggingAssets())
	{
		gOffer = Judge(gDragged);
		gOfferFrame = ImGui::GetFrameCount();
		bDropped = gOffer.Refusal.IsEmpty() && ImGui::AcceptDragDropPayload(kAssetPayload) != nullptr;
		gEndFrame = bDropped ? ImGui::GetFrameCount() : gEndFrame;
	}
	ImGui::EndDragDropTarget();
	return bDropped;
}
}
#endif
