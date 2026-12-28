#include "DataBrowserPanel.h"

#include <algorithm>
#include <optional>

#include "imgui.h"
#include "imgui_internal.h"   // TableSetColumnSortDirection: the view's sort pushed into the table

#include "EnginePaths.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Vcs/VcsStatusTable.h"
#include "Engine/AssetStage.h"
#include "Engine/Automation.h"
#include "Engine/Engine.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/Timestamp.h"
#include "Reflect/TypeRegistry.h"
#include "UI/ImGuiString.h"

#include "EditorContext.h"
#include "InspectorPanel.h"


namespace frt::editor
{
namespace
{
const ImVec4 ErrorColor(1.0f, 0.45f, 0.35f, 1.0f);
const ImVec4 NoteColor(1.0f, 0.8f, 0.2f, 1.0f);
const ImVec4 PendingColor(0.6f, 0.75f, 1.0f, 1.0f);
const ImVec4 StaleColor(0.65f, 0.65f, 0.65f, 1.0f);
const ImVec4 LinkColor(0.45f, 0.75f, 1.0f, 1.0f);

// The header of a column: its key, with the unit, and a mark for an optional one.
FString MakeHeader (const assets::SDataColumn& Column)
{
	FString header = Column.Key;
	if (!Column.Unit.IsEmpty())
	{
		header += FString::Format(" ({})", Column.Unit);
	}
	if (Column.Kind == assets::EDataColumnKind::Slow)
	{
		header += " [slow]";
	}
	return header;
}

// Runs the view where the registry, or what it shows of version control, is another one now.
void UpdateView (assets::CDataView& View, CEngine& Engine, const assets::CAssetRegistry& Registry)
{
	const assets::VcsStatusTable_T* const status = Engine.GetAssetStage()->GetVcsStatusTable();
	View.SetVcsStatus(status != nullptr ? status->GetSnapshot() : nullptr);
	(void)View.Update(Registry.Live(), &Registry.GetMounts());
}
}


std::filesystem::path CDataBrowserPanel::GetSavedViewsPath ()
{
	return paths::GetLocalDir() / "Editor" / "DataViews.yml";
}

assets::CDataView& CDataBrowserPanel::EnsureView (CEngine& Engine)
{
	if (!View)
	{
		View = std::make_unique<assets::CDataView>(Engine.GetDerivedDataCache(), &Engine.GetWorkerPool());
		// A CSV table whose mapped tree is not in the DDC is analyzed again, which puts it there (the registry may be
		// gone or replaced by then: asked for at the call).
		View->SetAnalyzeAgain([&Engine] (FStringView MountPath)
		{
			assets::CAssetRegistry* registry = Engine.GetAssetRegistry();
			return registry != nullptr && registry->RequestAnalyze(MountPath);
		});
		View->SetQuery(QueryText);
	}
	return *View;
}

void CDataBrowserPanel::ShutDown ()
{
	if (View)
	{
		View->CancelReads();
	}
	View.reset();
}

void CDataBrowserPanel::SetQuery (FStringView Text)
{
	QueryText = FString(Text);
	FilterText.clear();
	if (View)
	{
		View->SetQuery(Text);
		for (const assets::SDataColumnFilter& filter : std::vector<assets::SDataColumnFilter>(View->GetColumnFilters()))
		{
			View->SetColumnFilter(filter.Column.View(), "");
		}
		View->SetSort("", false);
	}
}

bool CDataBrowserPanel::RefreshNow (CEngine& Engine)
{
	assets::CAssetRegistry* registry = Engine.GetAssetRegistry();
	if (registry == nullptr || !registry->IsInitialScanComplete())
	{
		return false;
	}
	UpdateView(EnsureView(Engine), Engine, *registry);
	return true;
}

void CDataBrowserPanel::LoadSavedViews ()
{
	bSavedViewsLoaded = true;
	SavedViews.clear();
	if (const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytesUncached(GetSavedViewsPath());
		bytes.has_value())
	{
		FString error;
		const FStringView text(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size()));
		if (!assets::ParseSavedViews(text, SavedViews, &error))
		{
			SaveMessage =
				FString::Format("{} is not readable: {}", FString::FromPath(GetSavedViewsPath().filename()), error);
		}
	}
}

bool CDataBrowserPanel::SaveView (CEngine& Engine)
{
	// A scripted run writes nothing (§16.1), and the panel never saves on its own: only this button does.
	if (CAutomation::IsScriptedRun(Engine.GetConfig()) || !View)
	{
		SaveMessage = "views are not saved in a scripted run";
		return false;
	}
	const FStringView name = SaveName.View().TrimStartAndEnd();
	if (name.IsEmpty())
	{
		SaveMessage = "name the view first";
		return false;
	}
	assets::SDataViewSettings settings = View->GetSettings();
	settings.Name = FString(name);
	// The file as it is now (another editor may have saved since it was loaded): its views are kept, and one this panel
	// cannot read is never overwritten.
	const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytesUncached(GetSavedViewsPath());
	const FStringView current = bytes.has_value()
		? FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size()))
		: FStringView();
	FString text;
	std::vector<assets::SDataViewSettings> views;
	FString error;
	if (!assets::UpsertSavedView(current, settings, text, views, &error))
	{
		SaveMessage = FString::Format("{}: {}", FString::FromPath(GetSavedViewsPath().filename()), error);
		return false;
	}
	if (!platform::WriteFileAtomic(GetSavedViewsPath(), text.View(), true, &error))
	{
		SaveMessage = FString::Format("could not write {}: {}", FString::FromPath(GetSavedViewsPath()), error);
		return false;
	}
	SavedViews = std::move(views);
	SaveMessage = FString::Format("saved \"{}\" in {}", name, FString::FromPath(GetSavedViewsPath()));
	return true;
}

void CDataBrowserPanel::Execute (EEditorCommand Command, const EditorContext_H& Context)
{
	(void)Command;
	(void)Context;
}

void CDataBrowserPanel::Draw (const EditorContext_H& Context)
{
	CEngine& engine = Context.Engine;
	bFocused = false;
	if (!bOpen)
	{
		return;
	}
	ImGui::SetNextWindowSize(ImVec2(960.0f, 480.0f), ImGuiCond_FirstUseEver);
	const bool bVisible = ImGui::Begin(Name, &bOpen);
	bFocused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
	if (bVisible)
	{
		assets::CAssetRegistry* registry = engine.GetAssetRegistry();
		assets::CDataView& view = EnsureView(engine);
		if (!bSavedViewsLoaded)
		{
			LoadSavedViews();
		}
		DrawToolbar(engine);
		if (registry == nullptr)
		{
			ImGui::TextDisabled("No asset registry here (Release, a project manager, or [Assets] Registry=0).");
		}
		else if (!registry->IsInitialScanComplete())
		{
			ImGui::TextDisabled("Scanning the mounts...");
		}
		else
		{
			// Visible: the view follows the registry's revision and the pool's epoch (it decides when to run).
			UpdateView(view, engine, *registry);
			if (!view.GetError().IsEmpty())
			{
				ImGui::PushStyleColor(ImGuiCol_Text, ErrorColor);
				ui::TextUnformatted(view.GetError());
				ImGui::PopStyleColor();
			}
			else
			{
				const assets::SDataViewStats stats = view.GetStats();
				ImGui::TextDisabled(
					"%u row(s) - query %.2f ms, table %.2f ms, revision %llu", view.GetRowCount(),
					stats.QueryMilliseconds, DrawMilliseconds,
					static_cast<unsigned long long>(view.GetShownRevision()));
				if (stats.SlowFilesRead != 0u || stats.SlowInFlight != 0u || stats.SlowUnreadable != 0u)
				{
					ImGui::SameLine();
					ImGui::TextDisabled(
						"- slow column: %u files read (%u from the cache)%s%s", stats.SlowFilesRead,
						stats.SlowFromCache,
						stats.SlowInFlight != 0u ? FString::Format(", {} reading", stats.SlowInFlight).CStr() : "",
						stats.SlowUnreadable != 0u
							? FString::Format(", {} unreadable", stats.SlowUnreadable).CStr()
							: "");
				}
				for (const FString& note : view.GetNotes())
				{
					ImGui::PushStyleColor(ImGuiCol_Text, NoteColor);
					ui::TextUnformatted(note);
					ImGui::PopStyleColor();
				}
			}
			DrawTable(engine);
		}
	}
	ImGui::End();
}

void CDataBrowserPanel::DrawToolbar (CEngine& Engine)
{
	assets::CDataView& view = *View;
	ImGui::SetNextItemWidth(-320.0f);
	if (ui::InputTextWithHint(
		"##query", "rows type:AmmoRow Damage>10 order:Damage desc  |  type:WeaponData  |  table:Ammo", QueryText))
	{
		view.SetQuery(QueryText);
	}
	ImGui::SameLine();
	if (ImGui::Button("Types"))
	{
		ImGui::OpenPopup("##types");
	}
	if (ImGui::BeginPopup("##types"))
	{
		// The sources of §12.2 by type: the data assets of a type, or the rows of every table of a row type.
		const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
		bool bAny = false;
		for (uint32 id = 0u; id < types.GetCount(); ++id)
		{
			const reflect::STypeInfo* info = types.Get(static_cast<reflect::TypeId>(id));
			if (info == nullptr || !info->bBound
				|| (info->Role != reflect::ETypeRole::DataAsset && info->Role != reflect::ETypeRole::TableRow))
			{
				continue;
			}
			bAny = true;
			const bool bRows = info->Role == reflect::ETypeRole::TableRow;
			const FString label = FString::Format("{}{}", info->Name, bRows ? "  (rows)" : "");
			if (ImGui::Selectable(label.CStr()))
			{
				SetQuery(
					FString::Format("{}type={}", bRows ? "rows " : "", assets::CDataView::QuoteQueryValue(info->Name))
						.View());
			}
		}
		if (!bAny)
		{
			ImGui::TextDisabled("No data asset or row type is registered (is the game module loaded?).");
		}
		ImGui::EndPopup();
	}
	ImGui::SameLine();
	if (ImGui::Button("Columns"))
	{
		ImGui::OpenPopup("##columns");
	}
	if (ImGui::BeginPopup("##columns"))
	{
		if (view.GetOptionalColumns().empty())
		{
			ImGui::TextDisabled("No optional column for these rows.");
		}
		for (const assets::SDataColumn& column : view.GetOptionalColumns())
		{
			bool bShown = view.IsColumnShown(column.Key.View());
			const FString label = MakeHeader(column);
			if (ImGui::Checkbox(label.CStr(), &bShown))
			{
				view.ShowColumn(column.Key.View(), bShown);
			}
		}
		ImGui::EndPopup();
	}
	ImGui::SameLine();
	if (ImGui::Button("Views"))
	{
		ImGui::OpenPopup("##views");
	}
	if (ImGui::BeginPopup("##views"))
	{
		for (const assets::SDataViewSettings& saved : SavedViews)
		{
			if (ImGui::Selectable(saved.Name.CStr()))
			{
				view.ApplySettings(saved);
				QueryText = saved.Query;
				FilterText.clear();
			}
		}
		if (SavedViews.empty())
		{
			ImGui::TextDisabled("No saved view yet.");
		}
		ImGui::Separator();
		ImGui::SetNextItemWidth(180.0f);
		ui::InputTextWithHint("##name", "view name", SaveName);
		ImGui::SameLine();
		const bool bScripted = CAutomation::IsScriptedRun(Engine.GetConfig());
		ImGui::BeginDisabled(bScripted);
		if (ImGui::Button("Save"))
		{
			(void)SaveView(Engine);
		}
		ImGui::EndDisabled();
		if (!SaveMessage.IsEmpty())
		{
			ImGui::TextDisabled("%s", SaveMessage.CStr());
		}
		ImGui::EndPopup();
	}
}

void CDataBrowserPanel::SyncSort (uint64 Signature, std::span<const assets::SDataColumn> Columns)
{
	// The view owns the sort (a saved view, a pivot or a new query sets it); the table only shows it and reports clicks.
	// So the view's sort is pushed into the table whenever the table is new to this column set (ImGui then marks its
	// specs dirty with no sort, or with one its settings restored) or the view's sort moved since the last frame; only a
	// header click on the table already drawn writes back to the view.
	assets::CDataView& view = *View;
	ImGuiTableSortSpecs* specs = ImGui::TableGetSortSpecs();
	if (specs == nullptr)
	{
		return;
	}
	const bool bNewTable = Signature != DrawnSignature;
	const bool bViewMoved =
		view.GetSortColumn().View() != SyncedSortColumn.View() || view.IsSortDescending() != bSyncedDescending;
	if (bNewTable || bViewMoved)
	{
		std::optional<size_t> sorted;
		for (size_t i = 0u; i < Columns.size() && !view.GetSortColumn().IsEmpty(); ++i)
		{
			if (Columns[i].IsQueryable()
				&& Columns[i].Key.View().Equals<ESearchCase::IgnoreCase>(view.GetSortColumn().View()))
			{
				sorted = i;
				break;
			}
		}
		if (sorted.has_value())
		{
			ImGui::TableSetColumnSortDirection(
				static_cast<int>(*sorted),
				view.IsSortDescending() ? ImGuiSortDirection_Descending : ImGuiSortDirection_Ascending, false);
		}
		else
		{
			std::vector<int> shown;
			for (int i = 0; i < specs->SpecsCount; ++i)
			{
				shown.push_back(specs->Specs[i].ColumnIndex);
			}
			for (const int column : shown)
			{
				ImGui::TableSetColumnSortDirection(column, ImGuiSortDirection_None, false);
			}
		}
		specs = ImGui::TableGetSortSpecs();
	}
	else if (specs->SpecsDirty)
	{
		if (specs->SpecsCount > 0 && static_cast<size_t>(specs->Specs[0].ColumnIndex) < Columns.size())
		{
			const ImGuiTableColumnSortSpecs& spec = specs->Specs[0];
			view.SetSort(
				Columns[static_cast<size_t>(spec.ColumnIndex)].Key.View(),
				spec.SortDirection == ImGuiSortDirection_Descending);
		}
		else
		{
			view.SetSort("", false);
		}
	}
	if (specs != nullptr)
	{
		specs->SpecsDirty = false;
	}
	DrawnSignature = Signature;
	SyncedSortColumn = view.GetSortColumn();
	bSyncedDescending = view.IsSortDescending();
}

void CDataBrowserPanel::DrawTable (CEngine& Engine)
{
	assets::CDataView& view = *View;
	const assets::CRegistryView& live = Engine.GetAssetRegistry()->Live();
	const std::vector<assets::SDataColumn>& allColumns = view.GetColumns();
	if (allColumns.empty())
	{
		return;
	}
	// ImGui's table holds at most IMGUI_TABLE_MAX_COLUMNS columns (one kept for safety): the rest are named, not dropped
	// silently.
	constexpr size_t MaxColumns = IMGUI_TABLE_MAX_COLUMNS - 1u;
	const std::span<const assets::SDataColumn> columns(allColumns.data(), (std::min)(allColumns.size(), MaxColumns));
	if (columns.size() < allColumns.size())
	{
		ImGui::PushStyleColor(ImGuiCol_Text, NoteColor);
		ImGui::Text(
			"The first %u of %u columns are shown.", static_cast<unsigned>(columns.size()),
			static_cast<unsigned>(allColumns.size()));
		ImGui::PopStyleColor();
	}
	const uint64 start = platform::ReadTimestamp();
	// One table per column set: ImGui keeps a table's widths and sort by its id and column index.
	uint64 signature = 1469598103934665603ull;
	for (const assets::SDataColumn& column : columns)
	{
		for (const char ch : column.Key.View())
		{
			signature = (signature ^ static_cast<uint8>(ch)) * 1099511628211ull;
		}
		signature = (signature ^ 0xFFu) * 1099511628211ull;
	}
	ImGui::PushID(static_cast<int>(signature ^ (signature >> 32u)));
	constexpr ImGuiTableFlags tableFlags = ImGuiTableFlags_Resizable | ImGuiTableFlags_RowBg
		| ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_ScrollY | ImGuiTableFlags_ScrollX
		| ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_Sortable | ImGuiTableFlags_SortTristate
		| ImGuiTableFlags_Hideable;
	DrawnRows = 0u;
	if (ImGui::BeginTable("##data", static_cast<int>(columns.size()), tableFlags))
	{
		ImGui::TableSetupScrollFreeze(1, 2);
		for (const assets::SDataColumn& column : columns)
		{
			const FString header = MakeHeader(column);
			ImGui::TableSetupColumn(
				header.CStr(), column.IsQueryable() ? ImGuiTableColumnFlags_None : ImGuiTableColumnFlags_NoSort);
		}
		ImGui::TableHeadersRow();
		SyncSort(signature, columns);

		// The filter row: a predicate per column, appended to the query.
		ImGui::TableNextRow(ImGuiTableRowFlags_Headers);
		for (size_t i = 0u; i < columns.size(); ++i)
		{
			ImGui::TableSetColumnIndex(static_cast<int>(i));
			if (!columns[i].IsQueryable())
			{
				continue;
			}
			auto [entry, bAdded] =
				FilterText.try_emplace(columns[i].Key, FString(view.GetColumnFilter(columns[i].Key.View())));
			ImGui::PushID(static_cast<int>(i));
			ImGui::SetNextItemWidth(-1.0f);
			if (ui::InputTextWithHint("##filter", ">=10, Fire, in (a, b)", entry->second))
			{
				view.SetColumnFilter(columns[i].Key.View(), entry->second.View());
			}
			ImGui::PopID();
		}

		ImGuiListClipper clipper;
		clipper.Begin(static_cast<int>(view.GetRowCount()));
		while (clipper.Step())
		{
			// Rows past the fetched window: the next Update fetches a larger one (the engine partial-sorts it).
			view.RequireRows(static_cast<uint32>(clipper.DisplayEnd));
			for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i)
			{
				const uint32 row = static_cast<uint32>(i);
				ImGui::TableNextRow();
				if (row >= view.GetFetchedCount())
				{
					ImGui::TableNextColumn();
					ImGui::TextDisabled("...");
					continue;
				}
				++DrawnRows;
				const assets::ERecordFlags flags = view.GetRowFlags(live, row);
				ImGui::PushID(i);
				for (uint32 c = 0u; c < columns.size(); ++c)
				{
					ImGui::TableNextColumn();
					const FString text = view.FormatCell(live, row, c);
					if (c == 0u)
					{
						const bool bPending = HasAnyFlags(flags, assets::ERecordFlags::TagsPending);
						const bool bStale =
							HasAnyFlags(flags, assets::ERecordFlags::StaleTags | assets::ERecordFlags::Schemaless);
						if (bPending || bStale)
						{
							ImGui::PushStyleColor(ImGuiCol_Text, bPending ? PendingColor : StaleColor);
						}
						// The selection is the inspector's target (M6): a data asset or a table row opens there.
						assets::SAssetData record;
						const bool bInspected = live.GetRecord(view.GetRecord(row), record) && IsInspected(record.Id);
						if (ImGui::Selectable(
							text.CStr(), bInspected,
							ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap))
						{
							InspectRecord(live, view.GetRecord(row));
						}
						if (bPending || bStale)
						{
							ImGui::PopStyleColor();
						}
						if (ImGui::IsItemHovered() && (bPending || bStale))
						{
							ImGui::SetTooltip(
								bPending
									? "computed columns pending (the registry's main-thread step)"
									: "tags from an older schema, or no schema");
						}
						if (ImGui::BeginPopupContextItem("##row"))
						{
							if (ImGui::MenuItem(
								"Inspect", nullptr, false, MakeInspectorTarget(live, view.GetRecord(row)).has_value()))
							{
								InspectRecord(live, view.GetRecord(row));
							}
							if (ImGui::MenuItem("Referencers"))
							{
								SetQuery(assets::CDataView::MakeReferencersQuery(live, view.GetRecord(row)));
							}
							if (ImGui::MenuItem("Open as its own view"))
							{
								SetQuery(assets::CDataView::MakeOpenQuery(live, view.GetRecord(row)));
							}
							ImGui::EndPopup();
						}
						continue;
					}
					if (columns[c].Kind == assets::EDataColumnKind::Tag && !text.IsEmpty()
						&& view.FindReferenceTarget(live, row, c).has_value())
					{
						// A reference: clicking opens its target.
						ImGui::PushStyleColor(ImGuiCol_Text, LinkColor);
						ImGui::PushID(static_cast<int>(c));
						if (ImGui::SmallButton(text.CStr()))
						{
							if (const std::optional<assets::SRecordId> target = view.FindReferenceTarget(live, row, c))
							{
								SetQuery(assets::CDataView::MakeOpenQuery(live, *target));
							}
						}
						ImGui::PopID();
						ImGui::PopStyleColor();
						continue;
					}
					ui::TextUnformatted(text);
				}
				ImGui::PopID();
			}
		}
		ImGui::EndTable();
	}
	ImGui::PopID();
	DrawMilliseconds = platform::TimestampToSeconds(platform::ReadTimestamp() - start) * 1000.0;
}
}
