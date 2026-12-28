#include "UI/Assets/FolderDrops.h"

#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)

#include <algorithm>

#include "imgui.h"
#include "imgui_internal.h"   // the window's inner rectangle


namespace frt::ui
{
namespace
{
constexpr float kScrollEdge = 2.0f;     // how near to an edge, in units of the font's size
constexpr float kScrollSpeed = 25.0f;   // at the edge itself, in the same units a second
}


bool FolderDropTargets_T::Accept (const FolderDrops_H& Drops, FStringView InFolder)
{
	if (!Drops.Judge)
	{
		return false;
	}
	bool bOver = false;
	if (AcceptAssets([&] (const std::vector<assets::SelectionEntry_D>& Dragged)
		{
			bOver = true;
			return Drops.Judge(Dragged, InFolder);
		}))
	{
		Drops.Drop(InFolder);
	}
	if (!bOver)
	{
		return false;
	}
	const int frame = ImGui::GetFrameCount();
	const double now = ImGui::GetTime();
	if (Folder != InFolder || Frame < frame - 1)
	{
		Folder = FString(InFolder);
		Since = now;
		bOpened = false;
	}
	Frame = frame;
	if (bOpened || now - Since < kSeconds)
	{
		return false;
	}
	bOpened = true;
	return true;
}

bool FolderDropTargets_T::IsOver () const noexcept
{
	return Frame == ImGui::GetFrameCount();
}

void ScrollWhileDragging ()
{
	if (GetDraggedAssets() == nullptr)
	{
		return;
	}
	const ImRect inside = ImGui::GetCurrentWindow()->InnerRect;
	const ImVec2 mouse = ImGui::GetMousePos();
	if (!inside.Contains(mouse))
	{
		return;
	}
	const float em = ImGui::GetFontSize();
	const float edge = std::min(kScrollEdge * em, inside.GetHeight() * 0.25f);
	const float above = std::max(inside.Min.y + edge - mouse.y, 0.0f);
	const float below = std::max(mouse.y - (inside.Max.y - edge), 0.0f);
	if (above + below > 0.0f)
	{
		ImGui::SetScrollY(ImGui::GetScrollY() + (below - above) / edge * kScrollSpeed * em * ImGui::GetIO().DeltaTime);
	}
}
}

#endif
