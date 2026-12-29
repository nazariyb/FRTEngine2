#include "UI/Assets/NameField.h"

#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)

#include <algorithm>
#include <utility>

#include "imgui.h"
#include "imgui_internal.h"   // the Enter that does nothing

#include "Assets/Browsing/BrowserActions.h"
#include "Assets/Registry/RegistryView.h"
#include "UI/Assets/AssetStyle.h"
#include "UI/ImGuiString.h"


namespace frt::ui
{
namespace
{
// A list may need some frames to scroll to the place of the field.
constexpr uint32 kPatienceFrames = 10u;
constexpr ImVec4 kRefusedBackColor(0.45f, 0.12f, 0.10f, 1.0f);
}


void DrawReasonBelow (const FString& Reason)
{
	const ImVec2 min = ImGui::GetItemRectMin();
	ImGui::SetNextWindowPos(ImVec2(min.x, ImGui::GetItemRectMax().y + ImGui::GetStyle().ItemSpacing.y));
	if (ImGui::BeginTooltip())
	{
		ImGui::PushStyleColor(ImGuiCol_Text, kErrorColor);
		TextUnformatted(Reason);
		ImGui::PopStyleColor();
		ImGui::EndTooltip();
	}
}


void NameField_T::Open (NameEdit_D NewEdit)
{
	Edit = std::move(NewEdit);
	Refusal.Clear();
	bFocus = true;
	bActive = false;
	DrawnFrame = -1;
	UndrawnFrames = 0u;
}

void NameField_T::Close () noexcept
{
	Edit.reset();
	Refusal.Clear();
	bFocus = false;
	bActive = false;
}

void NameField_T::MoveTo (FStringView Path)
{
	if (!Edit)
	{
		return;
	}
	if (Edit->IsNew())
	{
		Edit->Folder = FString(Path);
		return;
	}
	Edit->Entry.Path = Edit->Entry.Asset.IsValid() ? FString() : FString(Path);
	Edit->Path = FString(Path);
	Edit->Folder = FString(assets::GetMountPathParent(Path));
	Edit->Extension = assets::SplitBrowserName(Path, Edit->bFolder).Extension;
}

bool NameField_T::IsFor (const assets::SelectionEntry_D& Entry) const noexcept
{
	return Edit && !Edit->IsNew() && Edit->Entry == Entry;
}

std::optional<NameEdit_D> NameField_T::Draw (const assets::CRegistryView& View, float Width)
{
	if (!Edit)
	{
		return std::nullopt;
	}
	DrawnFrame = ImGui::GetFrameCount();
	const auto refuse = [&]
	{
		return assets::RefuseBrowserName(View, Edit->Folder, Edit->GetName(), Edit->Path, Edit->bFolder, Edit->Alias);
	};
	Refusal = refuse();   // also what another one has written in the meantime

	// The same one wherever in the window it is drawn: a row of the tree is another one once its folder has another path.
	ImGui::PushOverrideID(ImHashStr("##NameField", 0u, ImGui::GetCurrentWindow()->ID));
	const bool bRefused = !Refusal.IsEmpty();
	if (bRefused && bActive)
	{
		// The field would take Enter as the end of the typing.
		const ImGuiID nobody = ImGui::GetID("refused");
		ImGui::SetKeyOwner(ImGuiKey_Enter, nobody, ImGuiInputFlags_LockThisFrame);
		ImGui::SetKeyOwner(ImGuiKey_KeypadEnter, nobody, ImGuiInputFlags_LockThisFrame);
	}
	if (bFocus)
	{
		// Not SetKeyboardFocusHere: the keyboard would leave the tiles, which clears their selection.
		ImGui::ActivateItemByID(ImGui::GetID("##name"));
	}
	const float extension = Edit->Extension.IsEmpty()
		? 0.0f
		: ImGui::CalcTextSize(Edit->Extension.CStr()).x + ImGui::GetStyle().ItemInnerSpacing.x;
	ImGui::SetNextItemWidth(std::max(Width - extension, 3.0f * ImGui::GetFontSize()));
	if (bRefused)
	{
		ImGui::PushStyleColor(ImGuiCol_FrameBg, kRefusedBackColor);
	}
	const bool bEnter =
		InputText("##name", Edit->Stem, ImGuiInputTextFlags_AutoSelectAll | ImGuiInputTextFlags_EnterReturnsTrue);
	if (bRefused)
	{
		ImGui::PopStyleColor();
	}
	const bool bNowActive = ImGui::IsItemActive();
	const bool bLeft = ImGui::IsItemDeactivated();
	bFocus = bFocus && !bNowActive;
	bActive = bNowActive;
	if (bRefused && bNowActive)
	{
		DrawReasonBelow(Refusal);
	}
	if (extension > 0.0f)
	{
		ImGui::SameLine(0.0f, ImGui::GetStyle().ItemInnerSpacing.x);
		ImGui::PushStyleColor(ImGuiCol_Text, kInheritedColor);
		TextUnformatted(Edit->Extension);
		ImGui::PopStyleColor();
	}
	ImGui::PopID();

	if (bEnter)
	{
		Refusal = refuse();
		if (!Refusal.IsEmpty())
		{
			bFocus = true;   // typed and accepted within one frame
			return std::nullopt;
		}
		std::optional<NameEdit_D> accepted = std::move(Edit);
		Close();
		return accepted;
	}
	if (bLeft)
	{
		Close();
	}
	return std::nullopt;
}

bool NameField_T::IsDrawn () const noexcept
{
	// By ImGui's own count: whoever draws the field tells it nothing in a frame that shows none of it.
	return Edit && DrawnFrame >= ImGui::GetFrameCount() - (ImGui::GetCurrentContext()->WithinFrameScope ? 1 : 0);
}

void NameField_T::BeginFrame ()
{
	// ImGui took the keyboard from it, and it would have it back, with all of the name selected.
	if (Edit && bActive && DrawnFrame != ImGui::GetFrameCount() - 1)
	{
		Close();
	}
}

void NameField_T::EndFrame ()
{
	if (!Edit)
	{
		return;
	}
	UndrawnFrames = DrawnFrame == ImGui::GetFrameCount() ? 0u : UndrawnFrames + 1u;
	if (UndrawnFrames > (bActive ? 0u : kPatienceFrames))
	{
		Close();
	}
}
}

#endif
