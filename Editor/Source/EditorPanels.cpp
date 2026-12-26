#include "EditorPanels.h"

#include <optional>

#include "imgui.h"

#include "Assets/AssetRegistry.h"
#include "Assets/Browsing/AssetSelection.h"
#include "Assets/Meta/ProblemList.h"
#include "Assets/Registry/QueryEngine.h"
#include "Assets/Registry/RegistryView.h"
#include "Engine/Engine.h"

#include "EditorCommands.h"
#include "EditorContext.h"


namespace frt::editor
{
namespace
{
template <typename TPanel>
void DrawMenuItem (TPanel& Panel)
{
	if constexpr (TPanel::kbShown)
	{
		ImGui::MenuItem(TPanel::kName, nullptr, &Panel.bOpen);
	}
}
}


EditorPanels_T::EditorPanels_T (CEngine& InEngine)
	: Inspector(InEngine)
	, Engine(InEngine)
{}

void EditorPanels_T::Draw (const EditorContext_H& Context)
{
	AssetsPanel.Draw(Context.Engine.GetAssetRegistry());
	ContentBrowser.Draw(Context);
	ProblemsPanel.Draw(Context);
	DataBrowser.Draw(Context.Engine);
	ReferenceViewer.Draw(Context);
	Inspector.Draw(Context.Documents);
	// Save is for the inspector's document, unless a panel below has the focus and one of its own (EditorContext_H).
	Context.FocusedDocument =
		Inspector.GetAccess() != nullptr ? assets::SAssetId { Inspector.GetTarget().Id.Guid } : assets::SAssetId {};
	TableEditor.Draw(Context);
	Thumbnails.Draw(Context);   // last: it hears from the others what is on the screen
}

void EditorPanels_T::DrawViewMenu ()
{
	ImGui::MenuItem(CAssetsPanel::Name, nullptr, &AssetsPanel.bOpen);
	DrawMenuItem(ContentBrowser);
	ImGui::MenuItem(CAssetProblemsPanel::Name, nullptr, &ProblemsPanel.bOpen);
	ImGui::MenuItem(CDataBrowserPanel::Name, nullptr, &DataBrowser.bOpen);
	DrawMenuItem(TableEditor);
	DrawMenuItem(ReferenceViewer);
	ImGui::MenuItem(CInspectorPanel::Name, nullptr, &Inspector.bOpen);
}

void EditorPanels_T::Execute (EEditorCommand Command, const EditorContext_H& Context)
{
	const auto give = [&] (auto& Panel)
	{
		if (!Panel.HasFocus())
		{
			return false;
		}
		Panel.Execute(Command, Context);
		return true;
	};
	(void)(give(ContentBrowser) || give(ProblemsPanel) || give(DataBrowser) || give(ReferenceViewer) || give(Inspector)
		|| give(TableEditor));
}

void EditorPanels_T::OpenAsset (const assets::SelectionEntry_D& Entry)
{
	const assets::CAssetRegistry* registry = Engine.GetAssetRegistry();
	if (registry == nullptr)
	{
		return;
	}
	const assets::CRegistryView& view = registry->Live();
	if (!Entry.Asset.IsValid())
	{
		if (view.FindFolder(Entry.Path).has_value())
		{
			ShowInBrowser(Entry);
		}
		return;
	}
	const std::optional<assets::SRecordId> record = view.Find(Entry.Asset);
	assets::SAssetData data;
	if (!record.has_value() || !view.GetRecord(*record, data))
	{
		return;
	}
	if (view.GetRowType(*record) != reflect::InvalidTypeId)
	{
		if constexpr (TableEditorPanel_T::kbShown)
		{
			TableEditor.Open(Entry);
		}
		else
		{
			// Its rows, in the panel that lists rows.
			DataBrowser.SetQuery(FString::Format("table:\"{}\"", data.MountPath));
			DataBrowser.bOpen = true;
			ImGui::SetWindowFocus(CDataBrowserPanel::Name);
		}
		return;
	}
	InspectRecord(view, *record);
}

void EditorPanels_T::ShowInBrowser (const assets::SelectionEntry_D& Entry)
{
	if constexpr (ContentBrowserPanel_T::kbShown)
	{
		ContentBrowser.Show(Entry);
		return;
	}
	const assets::CAssetRegistry* registry = Engine.GetAssetRegistry();
	if (registry == nullptr)
	{
		return;
	}
	const assets::CRegistryView& view = registry->Live();
	// The Assets panel lists it with the query that finds one entry, one folder, or what stands beside a file that is gone.
	assets::SProblemEntry shown;
	shown.Asset = Entry.Path;
	std::optional<assets::SRecordId> record;
	if (Entry.Asset.IsValid())
	{
		assets::SAssetData data;
		record = view.Find(Entry.Asset);
		if (!record.has_value() || !view.GetRecord(view.GetOwner(*record), data))
		{
			return;
		}
		record = view.GetOwner(*record);
		shown.Asset = data.MountPath;
	}
	else
	{
		shown.bFolder = view.FindFolder(Entry.Path).has_value();
		record = shown.bFolder ? std::nullopt : view.FindByPath(Entry.Path);
	}
	if (record.has_value())
	{
		shown.Type = assets::FormatColumnValues(view, *record, "$Type");
	}
	AssetsPanel.bOpen = true;
	AssetsPanel.SetQuery(assets::MakeGoToQuery(shown));
	ImGui::SetWindowFocus(CAssetsPanel::Name);
}

void EditorPanels_T::ShutDown ()
{
	// Its validation job reads the registry's mounts, rules and providers: done before the registry goes, and first, since
	// waiting for a running one pumps the pool's completions while everything they may touch still stands.
	ProblemsPanel.ShutDown();
	ContentBrowser.ShutDown();
	DataBrowser.ShutDown();
	ReferenceViewer.ShutDown();
	TableEditor.ShutDown();
	Inspector.ShutDown();
	Thumbnails.ShutDown();   // last: the others ask it for pictures
}
}
