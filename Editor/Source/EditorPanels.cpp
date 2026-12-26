#include "EditorPanels.h"

#include "imgui.h"

#include "Engine/Engine.h"

#include "EditorContext.h"


namespace frt::editor
{
EditorPanels_T::EditorPanels_T (CEngine& Engine)
	: Inspector(Engine)
{}

void EditorPanels_T::Draw (const EditorContext_H& Context)
{
	AssetsPanel.Draw(Context.Engine.GetAssetRegistry());
	ProblemsPanel.Draw(Context.Engine, AssetsPanel);
	DataBrowser.Draw(Context.Engine);
	Inspector.Draw(Context.Documents);
}

void EditorPanels_T::DrawViewMenu ()
{
	ImGui::MenuItem(CAssetsPanel::Name, nullptr, &AssetsPanel.bOpen);
	ImGui::MenuItem(CAssetProblemsPanel::Name, nullptr, &ProblemsPanel.bOpen);
	ImGui::MenuItem(CDataBrowserPanel::Name, nullptr, &DataBrowser.bOpen);
	ImGui::MenuItem(CInspectorPanel::Name, nullptr, &Inspector.bOpen);
}

void EditorPanels_T::ShutDown ()
{
	// Its validation job reads the registry's mounts, rules and providers: done before the registry goes, and first, since
	// waiting for a running one pumps the pool's completions while everything they may touch still stands.
	ProblemsPanel.ShutDown();
	DataBrowser.ShutDown();
	Inspector.ShutDown();
}
}
