#include "UI/Assets/FolderPane.h"

#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)

#include <algorithm>
#include <utility>

#include "imgui.h"
#include "imgui_internal.h"   // the row that the keyboard came to

#include "Assets/Browsing/FolderSteps.h"
#include "Assets/Registry/RegistryView.h"
#include "UI/Assets/AssetStyle.h"
#include "UI/ImGuiString.h"


namespace frt::ui
{
namespace
{
constexpr float kPaneDimming = 0.45f;   // of the marked folder while the keyboard is elsewhere
constexpr float kBusyAlpha = 0.45f;     // of a folder that waits for a command

[[nodiscard]] bool IsLeaf (const assets::FolderTree_T& Tree, uint32 Node) noexcept
{
	return Tree.GetNodes()[Node].End == Node + 1u;
}

[[nodiscard]] bool Contains (const ImVec4& Rect, ImVec2 Point) noexcept
{
	return Point.x >= Rect.x && Point.x < Rect.z && Point.y >= Rect.y && Point.y < Rect.w;
}
}


void FolderPane_T::SetExpanded (const FolderPaneHost_H& Host, FStringView Folder, bool bExpand)
{
	const bool bWasBefore = !bExpand && OpenBefore.erase(FString(Folder)) != 0u;
	const bool bChanged = bExpand ? Open.insert(FString(Folder)).second : Open.erase(FString(Folder)) != 0u;
	if (bChanged || bWasBefore)
	{
		WriteExpanded(Host.Expanded);
	}
}

void FolderPane_T::WriteExpanded (std::vector<FString>& Expanded)
{
	Expanded.assign(Open.begin(), Open.end());
	std::ranges::sort(Expanded);
	bListed = false;
}

void FolderPane_T::ReadExpanded (const std::vector<FString>& Expanded)
{
	if (!std::exchange(bRead, true))
	{
		Open.insert(Expanded.begin(), Expanded.end());
	}
}

void FolderPane_T::DropGone (const assets::CRegistryView& View, std::vector<FString>& Expanded)
{
	ReadExpanded(Expanded);
	if (std::erase_if(Open, [&] (const FString& Folder) { return !View.FindFolder(Folder); }) != 0u)
	{
		WriteExpanded(Expanded);
	}
}

void FolderPane_T::Follow (const assets::FolderStep_D& Step, std::vector<FString>& Expanded)
{
	ReadExpanded(Expanded);
	std::vector<FString> moved;
	std::erase_if(Open, [&] (const FString& Folder)
	{
		std::optional<FString> path = assets::FollowStep(Folder, Step);
		if (path)
		{
			moved.push_back(std::move(*path));
			OpenBefore.insert(Folder);
		}
		return path.has_value();
	});
	if (!moved.empty())
	{
		Open.insert(moved.begin(), moved.end());
		WriteExpanded(Expanded);
	}
}

void FolderPane_T::ApplyRequests (const FolderPaneHost_H& Host)
{
	const std::span<const assets::FolderNode_D> nodes = Host.Tree->GetNodes();
	if (nodes.empty())
	{
		return;   // it is still being made: they wait for it
	}
	if (ToExpand)
	{
		const uint32 folder = Host.Tree->Find(*ToExpand);
		for (uint32 node = folder; folder != assets::kNoFolder && node < nodes[folder].End; ++node)
		{
			if (!IsLeaf(*Host.Tree, node))
			{
				Open.insert(nodes[node].Path);
			}
		}
		WriteExpanded(Host.Expanded);
		ToExpand.reset();
	}
	if (!ToReveal)
	{
		return;
	}
	const uint32 revealed = Host.Tree->Find(*ToReveal);
	if (revealed == assets::kNoFolder && Host.Tree->GetRevision() < Host.View.GetRevision())
	{
		return;   // made a moment ago
	}
	if (revealed != assets::kNoFolder)
	{
		for (uint32 node = nodes[revealed].Parent; node != assets::kNoFolder; node = nodes[node].Parent)
		{
			SetExpanded(Host, nodes[node].Path, true);
		}
		ToScroll = std::move(ToReveal);
	}
	ToReveal.reset();
}

void FolderPane_T::ListRows (const FolderPaneHost_H& Host)
{
	if (!OpenBefore.empty() && Host.Tree->GetRevision() >= Host.View.GetRevision())
	{
		OpenBefore.clear();
		bListed = false;
	}
	if (bListed && ListedTree == Host.Tree)
	{
		return;
	}
	ListedTree = Host.Tree;
	bListed = true;
	Visible.clear();
	const std::span<const assets::FolderNode_D> nodes = Host.Tree->GetNodes();
	for (uint32 node = 0u; node < nodes.size();)
	{
		Visible.push_back(node);
		node = IsOpen(nodes[node].Path) ? node + 1u : nodes[node].End;
	}
}

void FolderPane_T::TakeArrows (const FolderPaneHost_H& Host, uint32 Place, FolderPaneInput_D& Input)
{
	const std::span<const assets::FolderNode_D> nodes = Host.Tree->GetNodes();
	const uint32 node = Visible[Place];
	const assets::FolderNode_D& folder = nodes[node];
	const bool bOpen = !IsLeaf(*Host.Tree, node) && IsOpen(folder.Path);
	if (ImGui::IsKeyPressed(ImGuiKey_RightArrow))
	{
		if (bOpen)
		{
			Input.Chosen = nodes[node + 1u].Path;
			Input.bStep = true;
			ToScroll = Input.Chosen;
		}
		else if (!IsLeaf(*Host.Tree, node))
		{
			SetExpanded(Host, folder.Path, true);
		}
	}
	else if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow))
	{
		if (bOpen)
		{
			SetExpanded(Host, folder.Path, false);
		}
		else if (folder.Parent != assets::kNoFolder)
		{
			Input.Chosen = nodes[folder.Parent].Path;
			Input.bStep = true;
			ToScroll = Input.Chosen;
		}
	}
}

void FolderPane_T::DrawRow (const FolderPaneHost_H& Host, uint32 Place, FolderPaneInput_D& Input)
{
	const uint32 node = Visible[Place];
	const assets::FolderNode_D& folder = Host.Tree->GetNodes()[node];
	const assets::SelectionEntry_D entry { {}, folder.Path };
	const bool bLeaf = IsLeaf(*Host.Tree, node);
	const bool bOpen = !bLeaf && IsOpen(folder.Path);
	const float em = ImGui::GetFontSize();
	const float line = ImGui::GetTextLineHeight();

	ImGui::PushID(folder.Path.CStr());
	ImGui::PushStyleVar(
		ImGuiStyleVar_Alpha,
		ImGui::GetStyle().Alpha * (Host.IsTouched && Host.IsTouched(folder.Path) ? kBusyAlpha : 1.0f));
	ImVec4 fill = ImGui::GetStyleColorVec4(ImGuiCol_Header);
	fill.w *= bPaneFocused ? 1.0f : kPaneDimming;
	ImGui::PushStyleColor(ImGuiCol_Header, fill);
	const bool bPressed = ImGui::Selectable(
		"##folder", folder.Path == Host.Folder, ImGuiSelectableFlags_AllowOverlap, ImVec2(0.0f, line));
	ImGui::PopStyleColor();
	const ImVec2 min = ImGui::GetItemRectMin();
	const ImVec2 max = ImGui::GetItemRectMax();
	ImRect seen(min, max);
	seen.ClipWithFull(ImGui::GetCurrentWindow()->InnerRect);
	if (seen.GetWidth() > 0.0f && seen.GetHeight() > 0.0f)
	{
		Rows.push_back({ folder.Path, seen.ToVec4() });
	}
	const bool bMovedHere = ImGui::GetCurrentContext()->NavJustMovedToId == ImGui::GetItemID();
	if (bPressed || (bMovedHere && bPaneFocused))
	{
		Input.Chosen = folder.Path;
		Input.bStep = !bPressed;
	}
	bool bToggle = ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && !bLeaf;
	if (ImGui::IsItemFocused() && bPaneFocused && !Host.NameField.IsOpen())
	{
		TakeArrows(Host, Place, Input);
	}
	if (ToScroll && *ToScroll == folder.Path)
	{
		ToScroll.reset();
		if (!ImGui::IsRectVisible(min, max))
		{
			ImGui::SetScrollHereY(0.5f);
		}
		if (bPaneFocused && !Host.NameField.IsOpen())
		{
			ImGui::FocusItem();
		}
	}
	DragAsset(entry, folder.Name, nullptr);
	if (Targets.Accept(Host.Drops, folder.Path) && !bLeaf)
	{
		SetExpanded(Host, folder.Path, true);
	}
	if (Host.DrawMenu && ImGui::BeginPopupContextItem("##menu"))
	{
		Host.DrawMenu(folder.Path);
		ImGui::EndPopup();
	}

	DrawOverItem([&]
	{
		ImDrawList& list = *ImGui::GetWindowDrawList();
		const ImU32 ink = ImGui::GetColorU32(ImGuiCol_Text);
		const float left = min.x + static_cast<float>(folder.Depth) * em * 0.9f;
		if (!bLeaf)
		{
			ImGui::SetCursorScreenPos(ImVec2(left, min.y));
			if (ImGui::InvisibleButton("##open", ImVec2(em, line), ImGuiButtonFlags_NoNavFocus))
			{
				bToggle = !bToggle;
			}
			if (ImGui::IsItemHovered())
			{
				list.AddRectFilled(
					ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), ImGui::GetColorU32(ImGuiCol_ButtonHovered),
					em * 0.2f);
			}
			ImGui::RenderArrow(
				&list, ImVec2(left + em * 0.15f, min.y + line * 0.1f), ink, bOpen ? ImGuiDir_Down : ImGuiDir_Right,
				0.75f);
		}
		assets::AssetTile_D icon;
		icon.bFolder = true;
		ImGui::SetCursorScreenPos(ImVec2(left + em, min.y));
		DrawAssetPicture(icon, ImTextureID_Invalid, line);
		ImGui::SetCursorScreenPos(ImVec2(left + em + line + em * 0.25f, min.y));
		if (NamedFolder && *NamedFolder == folder.Path && Host.NameField.IsOpen())
		{
			ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(em * 0.2f, 0.0f));
			Input.Named = Host.NameField.Draw(Host.View, max.x - ImGui::GetCursorScreenPos().x);
			ImGui::PopStyleVar();
			return;
		}
		TextUnformatted(folder.Name);
		ImGui::PushStyleColor(ImGuiCol_Text, kInheritedColor);
		ImGui::SameLine(0.0f, em * 0.5f);
		TextUnformatted(FString::Format("{}", folder.AssetCount));
		if (const FString readOnly =
			folder.Depth == 0u && Host.DescribeReadOnly ? Host.DescribeReadOnly(folder.Path) : FString();
			!readOnly.IsEmpty())
		{
			ImGui::SameLine(0.0f, em * 0.5f);
			TextUnformatted("(ro)");
			ImGui::SetItemTooltip("%s", readOnly.CStr());
		}
		if (folder.bRules)
		{
			ImGui::SameLine(0.0f, em * 0.5f);
			ImGui::Dummy(ImVec2(em * 0.6f, line));
			const ImVec2 mark = ImGui::GetItemRectMin();   // three lines, as on the folder's tile
			for (int i = -1; i <= 1; ++i)
			{
				const float y = mark.y + line * (0.5f + 0.18f * static_cast<float>(i));
				list.AddLine(
					ImVec2(mark.x, y), ImVec2(mark.x + em * 0.6f, y), ImGui::GetColorU32(ImGuiCol_Text),
					std::max(em * 0.07f, 1.0f));
			}
			ImGui::SetItemTooltip("It has rules of its own (Assets.yml)");
		}
		ImGui::PopStyleColor();
	});
	if (bToggle)
	{
		SetExpanded(Host, folder.Path, !bOpen);
	}
	ImGui::PopStyleVar();
	ImGui::PopID();
}

FolderPaneInput_D FolderPane_T::Draw (const FolderPaneHost_H& Host)
{
	FolderPaneInput_D input;
	ReadExpanded(Host.Expanded);
	ApplyRequests(Host);
	ListRows(Host);
	Rows.clear();

	ImGuiListClipper clipper;
	clipper.Begin(static_cast<int>(Visible.size()));
	const auto include = [&] (const FString& Folder)
	{
		const uint32 node = Host.Tree->Find(Folder);
		const auto found = std::ranges::lower_bound(Visible, node);
		if (found != Visible.end() && *found == node)
		{
			clipper.IncludeItemByIndex(static_cast<int>(found - Visible.begin()));
			return true;
		}
		return false;
	};
	if (ToScroll && !include(*ToScroll))
	{
		ToScroll.reset();
	}
	if (const NameEdit_D* const edit = Host.NameField.GetEdit(); edit != nullptr && edit->bInTree)
	{
		// One that moved meanwhile keeps its row until the tree has it at its new place.
		if (!NamedFolder || Host.Tree->Find(edit->Path) != assets::kNoFolder)
		{
			NamedFolder = edit->Path;
		}
		(void)include(*NamedFolder);
	}
	else if (const std::optional<FString> named = std::exchange(NamedFolder, std::nullopt);
		named && !ToScroll && bPaneFocused && !ImGui::IsAnyMouseDown() && include(*named))
	{
		ToScroll = named;   // the keyboard was in the field, which is gone
	}
	while (clipper.Step())
	{
		for (int place = clipper.DisplayStart; place < clipper.DisplayEnd; ++place)
		{
			DrawRow(Host, static_cast<uint32>(place), input);
		}
	}
	ScrollWhileDragging();
	bPaneFocused = ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows);
	return input;
}

void FolderPane_T::Skip () noexcept
{
	Rows.clear();
	bPaneFocused = false;
}

const FString* FolderPane_T::FindFolderAt (ImVec2 Point) const noexcept
{
	const auto found = std::ranges::find_if(Rows, [&] (const Row_D& Row) { return Contains(Row.Rect, Point); });
	return found != Rows.end() ? &found->Folder : nullptr;
}

std::optional<ImVec4> FolderPane_T::FindRow (FStringView Folder) const noexcept
{
	const auto found = std::ranges::find_if(Rows, [&] (const Row_D& Row) { return Row.Folder == Folder; });
	return found != Rows.end() ? std::optional(found->Rect) : std::nullopt;
}
}

#endif
