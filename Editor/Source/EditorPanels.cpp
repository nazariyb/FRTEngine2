#include "EditorPanels.h"

#include <optional>

#include "imgui.h"
#include "imgui_internal.h"   // the window with the focus

#include "Assets/AssetRegistry.h"
#include "Assets/AssetTypes.h"
#include "Assets/Browsing/AssetSelection.h"
#include "Assets/Browsing/EditorAssetState.h"
#include "Assets/Meta/ProblemList.h"
#include "Assets/Registry/QueryEngine.h"
#include "Assets/Registry/RegistryView.h"
#include "Engine/Engine.h"

#include "EditorCommands.h"
#include "EditorContext.h"


namespace frt::editor
{
template <typename TVisitor>
void EditorPanels_T::ForEachShown (TVisitor&& Visit)
{
	const auto visitShown = [&Visit]<typename TPanel>(TPanel& Panel)
	{
		if constexpr (TPanel::kbShown)
		{
			Visit(TPanel::kName, Panel.bOpen);
		}
	};
	Visit(CAssetsPanel::Name, AssetsPanel.bOpen);
	visitShown(ContentBrowser);
	Visit(CAssetProblemsPanel::Name, ProblemsPanel.bOpen);
	Visit(CDataBrowserPanel::Name, DataBrowser.bOpen);
	visitShown(TableEditor);
	visitShown(ReferenceViewer);
	Visit(CInspectorPanel::Name, Inspector.bOpen);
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
	DataBrowser.Draw(Context);
	ReferenceViewer.Draw(Context);
	Inspector.Draw(Context);
	// Save is for the inspector's document, unless a panel below has the focus and one of its own (EditorContext_H).
	Context.FocusedDocument =
		Inspector.GetAccess() != nullptr ? assets::SAssetId { Inspector.GetTarget().Id.Guid } : assets::SAssetId {};
	TableEditor.Draw(Context);
	Thumbnails.Draw(Context);   // last: it hears from the others what is on the screen
	UpdateFocus();
}

void EditorPanels_T::UpdateFocus ()
{
	bOtherFocused = false;
	const auto findFocused = [this]
	{
		return ContentBrowser.HasFocus() ? PanelFocus_E::ContentBrowser
			: ProblemsPanel.HasFocus() ? PanelFocus_E::Problems
			: DataBrowser.HasFocus() ? PanelFocus_E::DataBrowser
			: ReferenceViewer.HasFocus() ? PanelFocus_E::ReferenceViewer
			: Inspector.HasFocus() ? PanelFocus_E::Inspector
			: TableEditor.HasFocus() ? PanelFocus_E::TableEditor
			: PanelFocus_E::None;
	};
	if (const PanelFocus_E focused = findFocused(); focused != PanelFocus_E::None)
	{
		Focused = focused;
		return;
	}
	// The menu bar, the toolbar, a popup and a dialog cannot be docked, as every panel can.
	const ImGuiWindow* const window = ImGui::GetCurrentContext()->NavWindow;
	const ImGuiWindow* const root = window != nullptr ? window->RootWindow : nullptr;
	if (root != nullptr && (root->Flags & (ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_Popup)) == 0)
	{
		Focused = PanelFocus_E::Other;
		bOtherFocused = true;
	}
}

input::CommandScopeFlags_E EditorPanels_T::GetFocusedScope () const noexcept
{
	using enum input::CommandScopeFlags_E;
	switch (Focused)
	{
		case PanelFocus_E::ContentBrowser: return Browser;
		case PanelFocus_E::Problems:
		case PanelFocus_E::ReferenceViewer: return Lists;
		case PanelFocus_E::DataBrowser:
		case PanelFocus_E::TableEditor: return Tables;
		case PanelFocus_E::Inspector: return Inspector;
		default: return None;
	}
}

void EditorPanels_T::DrawViewMenu ()
{
	ForEachShown([] (const char* Name, bool& bOpen) { ImGui::MenuItem(Name, nullptr, &bOpen); });
}

void EditorPanels_T::Restore (const assets::EditorAssetState_D& State)
{
	ForEachShown([&State] (const char* Name, bool& bOpen) { bOpen = assets::IsPanelOpen(State, Name, bOpen); });
}

void EditorPanels_T::Remember (assets::EditorAssetState_D& State)
{
	ForEachShown([&State] (const char* Name, const bool& bOpen) { assets::NotePanel(State, Name, bOpen); });
}

void EditorPanels_T::Execute (EEditorCommand Command, const EditorContext_H& Context)
{
	switch (Focused)
	{
		case PanelFocus_E::ContentBrowser: ContentBrowser.Execute(Command, Context); break;
		case PanelFocus_E::Problems: ProblemsPanel.Execute(Command, Context); break;
		case PanelFocus_E::DataBrowser: DataBrowser.Execute(Command, Context); break;
		case PanelFocus_E::ReferenceViewer: ReferenceViewer.Execute(Command, Context); break;
		case PanelFocus_E::Inspector: Inspector.Execute(Command, Context); break;
		case PanelFocus_E::TableEditor: TableEditor.Execute(Command, Context); break;
		default: break;
	}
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
	// Also a table whose rows are of a type that is not loaded, which has to be seen to be put right.
	if (!record->IsSubEntry() && data.AssetType == assets::EAssetTypeIndex::DataTable)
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
	Inspector.Open(Entry);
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
