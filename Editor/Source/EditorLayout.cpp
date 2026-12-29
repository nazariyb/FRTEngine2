#include "EditorLayout.h"

#include <algorithm>
#include <utility>

#include "imgui_internal.h"

#include "AssetProblemsPanel.h"
#include "ContentBrowserPanel.h"
#include "DataBrowserPanel.h"
#include "InspectorPanel.h"
#include "ReferenceViewerPanel.h"
#include "TableEditorPanel.h"


namespace frt::editor
{
namespace
{
// Fixed rather than derived from a window: saved layouts must keep finding it.
const char* const DockSpaceName = "FRT.Editor.DockSpace";

// Panels the default layout places, by window name: the viewports (CViewportPanel), the
// debug tools' panels (CDebugTools), the inspector (CInspectorPanel::Name), the Asset problems panel
// (CAssetProblemsPanel::Name) and what is a tab beside that one.
const char* const ScenePanel = "Scene";
const char* const GamePanel = "Game";
const char* const RendererPanel = "Renderer";
const char* const SkyPanel = "Sky / Sun";
const char* const EditorPanel = "Editor";
const char* const StatsPanel = "Stats";

const char* const kBesideProblems[] = {
	ContentBrowserPanel_T::kName, CDataBrowserPanel::Name, TableEditorPanel_T::kName, ReferenceViewerPanel_T::kName
};

// What a layout from before the Asset problems panel has at the bottom, the likeliest first: "Assets" was a panel then.
const char* const kOlderAtBottom[] = { CDataBrowserPanel::Name, "Assets", StatsPanel };

[[nodiscard]] bool IsKnownToLayout (const char* Name)
{
	return ImGui::FindWindowSettingsByID(ImHashStr(Name)) != nullptr || ImGui::FindWindowByName(Name) != nullptr;
}
}


bool CEditorLayout::Draw ()
{
	ImGuiViewport* viewport = ImGui::GetMainViewport();
	const ImGuiID dockSpace = ImHashStr(DockSpaceName);

	// Before the dock space is submitted: DockBuilder edits the tree it is about to lay out.
	bBuilt = false;
	if (bResetRequested || ImGui::DockBuilderGetNode(dockSpace) == nullptr)
	{
		BuildDefault(dockSpace);
		bResetRequested = false;
		bBuilt = true;
	}
	else if (!bPanelsAdded)
	{
		AddNewPanels();
	}
	bPanelsAdded = true;

	ImGui::DockSpaceOverViewport(dockSpace, viewport, ImGuiDockNodeFlags_None);
	return bBuilt;
}

void CEditorLayout::SettleFocus ()
{
	if (std::exchange(bAppearing, false) || bBuilt)
	{
		ImGui::SetWindowFocus(bBuilt ? ScenePanel : nullptr);
	}
}

void CEditorLayout::AddNewPanels ()
{
	ImGuiID node = 0u;
	const auto findNode = [&node] (const char* Name)
	{
		const ImGuiWindowSettings* const settings = ImGui::FindWindowSettingsByID(ImHashStr(Name));
		node = settings != nullptr ? settings->DockId : 0u;
		return node != 0u;
	};
	const bool bOlder = !IsKnownToLayout(CAssetProblemsPanel::Name);
	if (bOlder ? std::ranges::none_of(kOlderAtBottom, findNode) : !findNode(CAssetProblemsPanel::Name))
	{
		return;   // it floats, which somebody wanted: so do they
	}
	if (bOlder)
	{
		ImGui::DockBuilderDockWindow(CAssetProblemsPanel::Name, node);
	}
	for (const char* const name : kBesideProblems)
	{
		if (!IsKnownToLayout(name))
		{
			ImGui::DockBuilderDockWindow(name, node);
		}
	}
}

void CEditorLayout::BuildDefault (ImGuiID DockSpace)
{
	const ImGuiViewport* viewport = ImGui::GetMainViewport();

	ImGui::DockBuilderRemoveNode(DockSpace);
	ImGui::DockBuilderAddNode(DockSpace, ImGuiDockNodeFlags_DockSpace);
	// Sized before splitting, or the split ratios apply to an empty node.
	ImGui::DockBuilderSetNodePos(DockSpace, viewport->WorkPos);
	ImGui::DockBuilderSetNodeSize(DockSpace, viewport->WorkSize);

	ImGuiID centre = DockSpace;
	ImGuiID right = ImGui::DockBuilderSplitNode(centre, ImGuiDir_Right, 0.24f, nullptr, &centre);
	const ImGuiID rightBottom = ImGui::DockBuilderSplitNode(right, ImGuiDir_Down, 0.45f, nullptr, &right);
	const ImGuiID bottom = ImGui::DockBuilderSplitNode(centre, ImGuiDir_Down, 0.24f, nullptr, &centre);

	ImGui::DockBuilderDockWindow(ScenePanel, centre);
	ImGui::DockBuilderDockWindow(GamePanel, centre);
	ImGui::DockBuilderDockWindow(RendererPanel, right);
	// The inspector tabs with the renderer's tools: closed until a selection opens it, so the default layout looks as before.
	ImGui::DockBuilderDockWindow(CInspectorPanel::Name, right);
	ImGui::DockBuilderDockWindow(SkyPanel, rightBottom);
	ImGui::DockBuilderDockWindow(EditorPanel, rightBottom);
	// The panels about assets share the bottom with Stats, so the viewports keep their size.
	ImGui::DockBuilderDockWindow(CAssetProblemsPanel::Name, bottom);
	for (const char* const name : kBesideProblems)
	{
		ImGui::DockBuilderDockWindow(name, bottom);
	}
	ImGui::DockBuilderDockWindow(StatsPanel, bottom);
	// The id that ImGui gives a window's tab, before there is a window.
	ImGui::DockBuilderGetNode(bottom)->SelectedTabId = ImHashStr("#TAB", 0u, ImHashStr(ContentBrowserPanel_T::kName));
	ImGui::DockBuilderFinish(DockSpace);
}

void ForgetLastUsedItem (const char* Panel)
{
	if (ImGuiWindow* const window = ImGui::FindWindowByName(Panel))
	{
		window->NavLastIds[ImGuiNavLayer_Main] = 0u;
	}
}
}
