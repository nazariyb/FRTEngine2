#include "EditorLayout.h"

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
}


bool CEditorLayout::Draw ()
{
	ImGuiViewport* viewport = ImGui::GetMainViewport();
	const ImGuiID dockSpace = ImHashStr(DockSpaceName);

	// Before the dock space is submitted: DockBuilder edits the tree it is about to lay out.
	bool bBuilt = false;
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

void CEditorLayout::AddNewPanels ()
{
	const ImGuiWindowSettings* const problems = ImGui::FindWindowSettingsByID(ImHashStr(CAssetProblemsPanel::Name));
	const ImGuiID node = problems != nullptr ? problems->DockId : 0u;
	if (node == 0u)
	{
		return;   // it floats, or was never open: so do they
	}
	for (const char* const name : kBesideProblems)
	{
		if (ImGui::FindWindowSettingsByID(ImHashStr(name)) == nullptr && ImGui::FindWindowByName(name) == nullptr)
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
	ImGui::DockBuilderFinish(DockSpace);
}
}
