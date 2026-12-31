#include "AssetProblemsPanel.h"

#include <algorithm>
#include <ctime>

#include "imgui.h"
#include "imgui_internal.h"   // a text cut with an ellipsis

#include "CommandLine.h"
#include "EditorCommands.h"
#include "EditorContext.h"
#include "EditorDialogs.h"
#include "EditorInput.h"
#include "EditorPanels.h"
#include "InspectorPanel.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Browsing/AssetSelection.h"
#include "Assets/Browsing/EditorAssetState.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Meta/AssetCommandRunner.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Meta/CodeUses.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Tools/ExternalTools.h"
#include "Assets/Vcs/VcsStatusTable.h"
#include "Engine/AssetStage.h"
#include "Engine/Engine.h"
#include "EnginePaths.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileDialog.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"
#include "Platform/Timestamp.h"
#include "UI/Assets/AssetBrowser.h"
#include "UI/Assets/AssetStyle.h"
#include "UI/Assets/AssetTileWidget.h"
#include "UI/ImGuiString.h"
#include "Unicode/DisplayText.h"
#include "Window.h"


namespace frt::editor
{
namespace
{
// A cause that more files have starts folded.
constexpr size_t kMaxOpenCauseFiles = 20u;
constexpr double kWatchCooksSeconds = 2.0;
// The one tool whose program can be chosen here.
constexpr const char* kBlender = "Blender";
constexpr const char* kGoTo = "Go to";
constexpr const char* kFixing = "fixing...";   // in place of the buttons of a line whose fix is under way

[[nodiscard]] const ui::AssetGlyph_D& GetSeverityGlyph (ESeverity Severity) noexcept
{
	return Severity == ESeverity::Error ? ui::kErrorGlyph
		: Severity == ESeverity::Warning ? ui::kWarningGlyph
		: ui::kInfoGlyph;
}

// What a panel of its own shows the problem in, and at which field: the value that the field is of, else the asset or the row.
// Not valid: there is none for it, as for a texture, a folder or a file that is gone.
[[nodiscard]] assets::SelectionEntry_D FindOpened (
	const assets::CRegistryView& View,
	const assets::SProblemEntry& Entry)
{
	const bool bField = Entry.Source.IsValid();
	const FStringView subject = Entry.Problem.Subject.IsEmpty() ? Entry.Asset.View() : Entry.Problem.Subject.View();
	const std::optional<assets::SRecordId> record = bField ? View.Find(Entry.Source) : View.FindByPath(subject);
	assets::SelectionEntry_D opened;
	assets::SAssetData data;
	if (record.has_value() && View.GetRecord(*record, data) && View.Find(data.Id) == record
		&& EditorPanels_T::HasPanel(View, *record))
	{
		opened.Asset = data.Id;
		opened.Path = bField ? Entry.Field : FString();
	}
	return opened;
}

// What a problem is about, as a selection names it: its asset by the id. What has no record under exactly its path (a folder,
// a file that is gone, one whose GUID another file has too) by that path.
[[nodiscard]] assets::SelectionEntry_D MakeSelectionEntry (
	const assets::CRegistryView& View,
	const assets::SProblemEntry& Entry)
{
	assets::SelectionEntry_D selection;
	assets::SAssetData data;
	const std::optional<assets::SRecordId> record = Entry.bFolder ? std::nullopt : View.FindByPath(Entry.Asset);
	if (record.has_value() && View.GetRecord(*record, data) && data.MountPath == Entry.Asset
		&& View.Find(data.Id) == record)
	{
		selection.Asset = data.Id;
	}
	else
	{
		selection.Path = Entry.Asset;
	}
	return selection;
}

[[nodiscard]] double GetSeconds () noexcept
{
	return platform::TimestampToSeconds(platform::ReadTimestamp());
}

[[nodiscard]] FStringView GetLeaf (FStringView Path) noexcept
{
	const uint32 slash = Path.FindLast('/');
	return slash != FStringView::NotFound ? Path.RightChop(slash + 1u) : Path;
}

[[nodiscard]] std::tm ToLocalTime (int64 Seconds)
{
	const std::time_t time = static_cast<std::time_t>(Seconds);
	std::tm local {};
	localtime_s(&local, &time);
	return local;
}

// "14:02", with the day in front of it on another one.
[[nodiscard]] FString FormatTime (int64 Seconds)
{
	const std::tm then = ToLocalTime(Seconds);
	const std::tm now = ToLocalTime(static_cast<int64>(std::time(nullptr)));
	const bool bToday = then.tm_year == now.tm_year && then.tm_yday == now.tm_yday;
	const FString clock = FString::Format("{:02}:{:02}", then.tm_hour, then.tm_min);
	return bToday
		? clock
		: FString::Format("{:04}-{:02}-{:02} {}", then.tm_year + 1900, then.tm_mon + 1, then.tm_mday, clock);
}

// "Content/Textures/a.png:12:3", or the subject when the problem names no file.
[[nodiscard]] FString DescribeWhere (const SDiagnostic& Problem)
{
	FString where = unicode::ToDisplayText(Problem.File.IsEmpty() ? Problem.Subject.View() : Problem.File.View());
	if (Problem.Line > 0u)
	{
		where += FString::Format(":{}", Problem.Line);
		if (Problem.Column > 0u)
		{
			where += FString::Format(":{}", Problem.Column);
		}
	}
	if (!Problem.FieldPath.IsEmpty())
	{
		where += FString::Format(" ({})", unicode::ToDisplayText(Problem.FieldPath));
	}
	return where;
}

// The problem is of a text file that no panel shows: source code, a rule file.
[[nodiscard]] bool IsOfTextFile (const assets::SProblemEntry& Entry) noexcept
{
	return !Entry.Id.IsValid() && !Entry.Problem.File.IsEmpty() && (!Entry.bFolder || Entry.Problem.Line > 0u)
		&& !assets::GetMetaSource(Entry.Problem.File).has_value();
}

// What the ids of a line's items are made from: its problem, not the place that it has in the list, so that neither the keys
// nor a press that has begun pass to the line that takes the place in the next list.
[[nodiscard]] FString MakeLineId (const assets::SProblemEntry& Entry)
{
	const SDiagnostic& problem = Entry.Problem;
	return FString::Format(
		"{}|{}|{}|{}|{}", static_cast<uint32>(Entry.Origin), problem.Code, problem.Subject, problem.FieldPath,
		problem.Message);
}

void PushId (FStringView Text)
{
	ImGui::PushID(Text.GetData(), Text.GetData() + Text.Len());
}

// It is only the path of the file: the header says what they have in common.
[[nodiscard]] bool IsPathOnly (const assets::SProblemEntry& Entry) noexcept
{
	return Entry.Origin != assets::ProblemOrigin_E::Operation && !Entry.Cause.IsEmpty();
}

// The entry's line under its group's header.
[[nodiscard]] FString MakeLineText (const assets::SProblemEntry& Entry)
{
	const SDiagnostic& problem = Entry.Problem;
	const FString text = unicode::ToDisplayText(assets::GetProblemText(Entry));
	if (Entry.Origin == assets::ProblemOrigin_E::Operation)
	{
		return FString(text.View().SplitFirst(". ").Left);   // it is the short one, and the tooltip has them all
	}
	if (IsPathOnly(Entry))
	{
		return unicode::ToDisplayText(Entry.Asset);
	}
	if (IsOfTextFile(Entry))
	{
		return FString::Format(
			"{}{} {}", unicode::ToDisplayText(GetLeaf(problem.File)),
			problem.Line > 0u ? FString::Format(":{}", problem.Line) : FString(), text);
	}
	const FString field = unicode::ToDisplayText(problem.FieldPath);
	return field.IsEmpty() || text.StartsWith(field) ? text : FString::Format("{}: {}", field, text);
}

void Tooltip (FStringView Text)
{
	if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled)
		&& ImGui::BeginTooltip())
	{
		ImGui::PushTextWrapPos(ImGui::GetFontSize() * 40.0f);
		ui::TextUnformatted(Text);
		ImGui::PopTextWrapPos();
		ImGui::EndTooltip();
	}
}

void DrawColored (FStringView Text, const ImVec4& Color)
{
	ImGui::PushStyleColor(ImGuiCol_Text, Color);
	ui::TextUnformatted(Text);
	ImGui::PopStyleColor();
}

[[nodiscard]] float GetTextWidth (FStringView Text)
{
	return ImGui::CalcTextSize(Text.GetData(), Text.GetData() + Text.Len()).x;
}

// Of a button with that text, and the gap in front of it.
[[nodiscard]] float GetButtonWidth (FStringView Text)
{
	const ImGuiStyle& style = ImGui::GetStyle();
	return GetTextWidth(Text) + style.FramePadding.x * 2.0f + style.ItemSpacing.x;
}

// The piece of a text that can still be read, beside buttons: about twelve letters.
[[nodiscard]] float GetLeastTextWidth ()
{
	return ImGui::GetFontSize() * 6.0f;
}

// Text in at most Width pixels: its end gives way.
void DrawTextStart (const FString& Text, float Width)
{
	const ImVec2 size = ImGui::CalcTextSize(Text.CStr());
	if (size.x <= Width)
	{
		ui::TextUnformatted(Text);
		return;
	}
	const ImVec2 min = ImGui::GetCursorScreenPos();
	const ImVec2 max(min.x + std::max(Width, 1.0f), min.y + size.y);
	ImGui::Dummy(ImVec2(max.x - min.x, size.y));
	ImGui::RenderTextEllipsis(ImGui::GetWindowDrawList(), min, max, max.x, Text.CStr(), nullptr, &size);
}

// Text, whole in its tooltip where it is cut, and then, on the same line or under it, a button that goes whole.
void DrawTextBeforeButton (FStringView Text, FStringView Button)
{
	const float button = GetButtonWidth(Button);
	const float room = ImGui::GetContentRegionAvail().x;
	const ButtonLines_D placed = PlaceButtons({ &button, 1u }, GetTextWidth(Text), GetLeastTextWidth(), room, room);
	ui::DrawTextCut(Text, std::max(placed.TextWidth, 1.0f));
	if (placed.Count == 0u)
	{
		ImGui::SameLine();
	}
}

// On the same line where Width pixels are left on it, else on the next one.
void ContinueLine (float Width)
{
	ImGui::SameLine();
	if (ImGui::GetContentRegionAvail().x < Width)
	{
		ImGui::NewLine();
	}
}

[[nodiscard]] FString GetButtonText (const assets::SProblemFixIt& Fix)
{
	const bool bNamed = Fix.Kind != assets::EProblemFixKind::Copy || Fix.Label.StartsWith("Copy");
	return bNamed ? Fix.Label : FString::Format("Copy: {}", Fix.Label);
}

// The label of a button that may take Width pixels: a file's name in it may be longer than that, and gives way in its middle. It
// stays the same button, whatever is left of the label.
[[nodiscard]] FString CutButtonText (const FString& Text, float Width)
{
	const float beside = GetButtonWidth(Text) - GetTextWidth(Text);
	return GetTextWidth(Text) + beside <= Width
		? Text
		: FString::Format("{}###{}", ui::CutText(Text, std::max(Width - beside, 1.0f), 1u).front(), Text);
}

[[nodiscard]] bool IsFixing (const assets::ProblemFixes_T& Fixes, const SDiagnostic& Problem)
{
	const assets::ProblemFix_D* const fix = Fixes.Find(Problem);
	return fix != nullptr && fix->State == assets::ProblemFixState_E::Fixing;
}

// The header of a cause has the choice of the tool, and its entries the rest: one press repairs them all.
[[nodiscard]] bool IsOfEntry (const assets::SProblemEntry& Entry, const assets::SProblemFixIt& Fix) noexcept
{
	return Entry.Cause.IsEmpty() || Fix.Kind != assets::EProblemFixKind::Locate;
}

[[nodiscard]] bool IsOfHeader (const assets::SProblemGroup& Group, const assets::SProblemFixIt& Fix) noexcept
{
	return !Group.Cause.IsEmpty() && Fix.Kind == assets::EProblemFixKind::Locate;
}

[[nodiscard]] bool HasGoTo (const assets::SProblemEntry& Entry) noexcept
{
	return Entry.Origin != assets::ProblemOrigin_E::Operation;   // that is about no asset
}

[[nodiscard]] FString GetHeaderText (const assets::SProblemGroup& Group)
{
	const FStringView leaf = GetLeaf(Group.Asset);
	return unicode::ToDisplayText(!Group.Cause.IsEmpty() ? Group.Cause.View() : leaf.IsEmpty() ? Group.Asset : leaf);
}

[[nodiscard]] FString GetHeaderCount (const assets::SProblemGroup& Group)
{
	return Group.Cause.IsEmpty()
		? FString::Format("{}", Group.Entries.size())
		: FString::Format("{}{}", Group.Files, Group.Files == 1u ? " file" : " files");
}

[[nodiscard]] bool IsOpenAtFirst (const assets::SProblemGroup& Group) noexcept
{
	return Group.Cause.IsEmpty() || Group.Entries.size() <= kMaxOpenCauseFiles;
}

void DrawFixItTooltip (const assets::SProblemFixIt& Fix)
{
	if (!Fix.Disabled.IsEmpty())
	{
		Tooltip(FString::Format("{}\n(not here: {})", Fix.Text, Fix.Disabled));
	}
	else
	{
		Tooltip(
			Fix.Kind == assets::EProblemFixKind::Copy
				? FString::Format("{}\n(copied for you to run, never run here)", unicode::ToDisplayText(Fix.Text))
				: Fix.Text);
	}
}

// One name for a group from one list to the next.
[[nodiscard]] const FString& GetGroupName (const assets::SProblemGroup& Group) noexcept
{
	return Group.Cause.IsEmpty() ? Group.Asset : Group.Cause;
}
}


CAssetProblemsPanel::~CAssetProblemsPanel ()
{
	ShutDown();
}

void CAssetProblemsPanel::SetFilter (const assets::SProblemFilter& NewFilter)
{
	Filter = NewFilter;
	bInFolder = false;
	Rebuild();
}

void CAssetProblemsPanel::WaitForRefresh ()
{
	if (Job != nullptr && Pool != nullptr)
	{
		// A pump loop, as every wait on the pool: the work needs no completion, and the pump keeps the registry going.
		(void)Pool->PumpUntil([this] { return Job->bFinished.load(std::memory_order_acquire); });
	}
	(void)TakeJob();
}

void CAssetProblemsPanel::RefreshNow (const EditorContext_H& Context)
{
	WaitForRefresh();
	assets::CAssetRegistry* registry = Context.Engine.GetAssetRegistry();
	if (registry == nullptr || !registry->IsInitialScanComplete())
	{
		return;
	}
	// The pump may commit while the list is made: again until the list is of the revision it ends at.
	for (uint32 attempt = 0u; attempt < 16u; ++attempt)
	{
		StartRefresh(Context, true);
		WaitForRefresh();
		if (RanAt == registry->GetRevision())
		{
			return;
		}
	}
}

void CAssetProblemsPanel::OpenFile (const EditorContext_H& Context, const SDiagnostic& Problem)
{
	const assets::CAssetRegistry* const registry = Context.Engine.GetAssetRegistry();
	const std::optional<std::filesystem::path> file =
		registry != nullptr ? assets::GetProblemFilePath(Problem, registry->GetMounts()) : std::nullopt;
	if (!file.has_value() || platform::IsUnattended())
	{
		return;
	}
	// A document opens in its program; a file that the shell would run is only shown in the file manager.
	const platform::EShellOpen result =
		platform::IsShellRunnable(*file) ? platform::ShowInFileManager(*file) : platform::OpenWithShell(*file);
	if (result != platform::EShellOpen::Done)
	{
		Post(
			FString::Format(
				"Cannot open {}: {}", unicode::ToDisplayText(FString::FromPath(*file)),
				result == platform::EShellOpen::NotFound ? "it does not exist"
					: result == platform::EShellOpen::NoProgram ? "no program is set to open it"
					: "the shell refused"),
			true);
	}
}

void CAssetProblemsPanel::GoTo (const EditorContext_H& Context, const assets::SProblemEntry& Entry)
{
	if (IsOfTextFile(Entry) && !platform::IsUnattended())
	{
		OpenFile(Context, Entry.Problem);
		return;
	}
	if (Context.View == nullptr)
	{
		return;
	}
	// The browser may be a tab beside this panel, and hides the list then: only for what nothing else shows.
	if (const assets::SelectionEntry_D opened = FindOpened(*Context.View, Entry); opened.Asset.IsValid())
	{
		Context.Panels.ContentBrowser.Follow(opened);
		Context.Panels.OpenAsset(opened);
	}
	else
	{
		ShowInBrowser(Context, Entry);
	}
}

bool CAssetProblemsPanel::HasPanel (const assets::CRegistryView& View, const assets::SProblemEntry& Entry)
{
	return FindOpened(View, Entry).Asset.IsValid();
}

void CAssetProblemsPanel::ShowInBrowser (const EditorContext_H& Context, const assets::SProblemEntry& Entry)
{
	if (Context.View != nullptr)
	{
		Context.Panels.ShowInBrowser(MakeSelectionEntry(*Context.View, Entry));
	}
}

void CAssetProblemsPanel::Execute (EEditorCommand Command, const EditorContext_H& Context)
{
	const bool bCurrent = Current >= 0 && static_cast<size_t>(Current) < Entries.size() + Lines.size();
	switch (Command)
	{
		case EEditorCommand::Open:
			// The key pressed a button, too: one press does one thing.
			if (bCurrent && !bButtonPressed)
			{
				GoTo(Context, GetLine(static_cast<uint32>(Current)));
			}
			break;
		case EEditorCommand::Copy:
			if (bCurrent)
			{
				CopyLine(GetLine(static_cast<uint32>(Current)));
			}
			break;
		case EEditorCommand::Find: bFocusFilter = true; break;
		default: break;
	}
}

void CAssetProblemsPanel::ShutDown ()
{
	if (Job != nullptr && Pool != nullptr)
	{
		// One not started yet is dropped (its guard says finished); one running is waited for.
		(void)Pool->Cancel(CancelGroup);
		(void)Pool->PumpUntil([this] { return Job->bFinished.load(std::memory_order_acquire); });
	}
	Job.reset();
	BuildProblems.Reset();
}

assets::ProblemListInputs_D CAssetProblemsPanel::GetInputs (const EditorContext_H& Context) const
{
	assets::ProblemListInputs_D inputs =
		assets::GetProblemListInputs(*Context.Engine.GetAssetRegistry(), Context.CodeUses, Context.VcsStatus);
	inputs.LastCook = CookSeen->load(std::memory_order_relaxed);
	inputs.Migrations = MigrationsSeen->load(std::memory_order_relaxed);
	return inputs;
}

assets::SProblemFixContext CAssetProblemsPanel::MakeFixContext (const EditorContext_H& Context) const
{
	assets::CAssetRegistry& registry = *Context.Engine.GetAssetRegistry();
	const assets::CAssetRepairs* const repairs = registry.GetRepairs();
	FString whyReader;
	if (!registry.IsWriter())
	{
		whyReader = repairs != nullptr ? repairs->GetReadOnlyReason(assets::ProjectMountId) : FString();
	}
	return {
		&registry.GetMounts(), registry.GetRepairs(), &registry.Live(), Context.CodeUses, &registry.GetRules(),
		std::move(whyReader)
	};
}

const assets::SProblemEntry& CAssetProblemsPanel::GetLine (uint32 Index) const
{
	return Index < Entries.size() ? Entries[Index] : Lines[Index - Entries.size()];
}

std::optional<assets::SProblemEntry> CAssetProblemsPanel::GetCurrent () const
{
	return Current >= 0 && static_cast<size_t>(Current) < Entries.size() + Lines.size()
		? std::optional(GetLine(static_cast<uint32>(Current)))
		: std::nullopt;
}

void CAssetProblemsPanel::FindCurrent (const std::optional<assets::SProblemEntry>& Was)
{
	Current = -1;
	for (uint32 i = 0u; Was.has_value() && i < Entries.size() + Lines.size(); ++i)
	{
		const assets::SProblemEntry& line = GetLine(i);
		if (line.Origin != Was->Origin || line.Problem.Code != Was->Problem.Code
			|| line.Problem.Subject != Was->Problem.Subject || line.Problem.FieldPath != Was->Problem.FieldPath)
		{
			continue;
		}
		if (line.Problem.Message == Was->Problem.Message)
		{
			Current = static_cast<int32>(i);
			return;
		}
		Current = Current < 0 ? static_cast<int32>(i) : Current;   // it says something else of the same field
	}
}

bool CAssetProblemsPanel::TakeJob ()
{
	if (Job == nullptr || !Job->bFinished.load(std::memory_order_acquire))
	{
		return false;
	}
	const std::shared_ptr<SJob> job = std::move(Job);
	if (!job->bRan.load(std::memory_order_acquire))
	{
		bRefreshRequested = true;   // dropped by a drain before it ran: once more
		return false;
	}
	const std::optional<assets::SProblemEntry> current = GetCurrent();
	Entries = std::move(job->Entries);
	FindCurrent(current);
	Inputs = job->Inputs;
	RanAt = job->Inputs.Registry;
	Fixes.TakeList(Entries, job->MadeMs);
	Tools = std::move(job->Tools);
	CookLines = std::move(job->Cook.Entries);
	LastCookTime = job->Cook.Time;
	CookSeen->store(Inputs.LastCook, std::memory_order_relaxed);
	MigrationsSeen->store(Inputs.Migrations, std::memory_order_relaxed);
	LastCookTarget = std::move(job->Cook.Target);
	FixIts.assign(Entries.size() + Lines.size(), std::nullopt);
	bSafeCounted = false;
	bLinesDirty = true;
	Types = assets::GetProblemTypes(Entries, Lines);
	Rebuild();
	return true;
}

void CAssetProblemsPanel::UpdateLines (const EditorContext_H& Context)
{
	assets::CAssetRegistry* const registry = Context.Engine.GetAssetRegistry();
	if (registry == nullptr || Context.View == nullptr)
	{
		return;
	}
	const CAssetStage* const stage = Context.Engine.GetAssetStage();
	const assets::CBuildService* const service = stage != nullptr ? stage->GetBuildService() : nullptr;
	const bool bNewProblems = BuildProblems.Update(
		bVisible || Fixes.IsAwaitingLines(), assets::GetLifecycleNowMs(),
		[service] { return service != nullptr ? service->GetBuildProblems() : nullptr; });
	std::vector<assets::SProblemEntry> operations;
	if (const assets::CAssetRepairs* const repairs = registry->GetRepairs())
	{
		operations = assets::ListUnfinishedOperations(*repairs, Context.View.get());
	}
	const bool bSameOperations = std::equal(
		operations.begin(), operations.end(), Operations.begin(), Operations.end(),
		[] (const assets::SProblemEntry& A, const assets::SProblemEntry& B)
	{
		return A.Problem.Subject == B.Problem.Subject && A.Problem.Message == B.Problem.Message;
	});
	if (!bLinesDirty && bSameOperations && !bNewProblems)
	{
		return;
	}
	bLinesDirty = false;
	const std::optional<assets::SProblemEntry> current = GetCurrent();
	Operations = std::move(operations);
	Lines = Operations;
	if (BuildProblems.Get() != nullptr)
	{
		std::vector<assets::SProblemEntry> failed =
			assets::ListBuildProblems(*Context.View, *BuildProblems.Get(), Entries);
		std::move(failed.begin(), failed.end(), std::back_inserter(Lines));
	}
	Lines.insert(Lines.end(), CookLines.begin(), CookLines.end());
	FixIts.resize(Entries.size());   // those of the lines anew
	FixIts.resize(Entries.size() + Lines.size());
	FindCurrent(current);
	Types = assets::GetProblemTypes(Entries, Lines);
	Rebuild();
}

void CAssetProblemsPanel::UpdateFixes (const EditorContext_H& Context)
{
	assets::CAssetRegistry* const registry = Context.Engine.GetAssetRegistry();
	if (Context.Commands != nullptr && registry != nullptr && !Fixes.GetAll().empty())
	{
		Fixes.Update(
			*Context.Commands, &Context.Documents, registry->Live(), Lines, BuildProblems.GetAskedMs(),
			assets::GetLifecycleNowMs());
	}
	if (Fixes.GetAll() != ShownFixes)
	{
		ShownFixes = Fixes.GetAll();
		bRowsDirty = true;
	}
	if (registry != nullptr && registry->GetRepairs() != nullptr)
	{
		// The lifecycle's fix-its and providers moved without a revision: what each entry offers is asked again.
		if (const uint64 changes = registry->GetRepairs()->GetStats().Changes; changes != FixItsChanges)
		{
			FixItsChanges = changes;
			FixIts.assign(Entries.size() + Lines.size(), std::nullopt);
			bSafeCounted = false;
		}
	}
}

void CAssetProblemsPanel::Rebuild ()
{
	Groups = assets::GroupProblems(Entries, Filter, Lines);
	Counts = assets::CountProblems(Entries, Filter, Lines);
	bRowsDirty = true;
}

bool CAssetProblemsPanel::IsOpen (const assets::SProblemGroup& Group) const
{
	const auto told = Opened.find(GetGroupName(Group));
	return told != Opened.end() ? told->second : IsOpenAtFirst(Group);
}

void CAssetProblemsPanel::AddButtonRows (const FString& Id, std::map<FString, uint32>& Kept)
{
	const auto known = ButtonRows.find(Id);
	if (known == ButtonRows.end())
	{
		return;
	}
	SRow row = Rows.back();
	for (row.Buttons = 1u; row.Buttons <= known->second; ++row.Buttons)
	{
		Rows.push_back(row);
	}
	Kept.insert(*known);
}

void CAssetProblemsPanel::SetButtonRows (const FString& Id, uint32 Count)
{
	const auto known = ButtonRows.find(Id);
	if (Count == (known != ButtonRows.end() ? known->second : 0u))
	{
		return;
	}
	bRowsDirty = true;
	if (Count == 0u)
	{
		ButtonRows.erase(known);
	}
	else
	{
		ButtonRows.insert_or_assign(Id, Count);
	}
}

void CAssetProblemsPanel::RebuildRows ()
{
	bRowsDirty = false;
	Rows.clear();
	std::map<FString, uint32> buttonRows;   // what is not in Rows any more goes
	const int32 was = std::exchange(CurrentRow, -1);
	for (uint32 g = 0u; g < Groups.size(); ++g)
	{
		const assets::SProblemGroup& group = Groups[g];
		Rows.push_back({ g, -1 });
		AddButtonRows(GetGroupName(group), buttonRows);
		if (!IsOpen(group))
		{
			continue;
		}
		for (const uint32 index : group.Entries)
		{
			if (static_cast<int32>(index) == Current)
			{
				CurrentRow = static_cast<int32>(Rows.size());
			}
			Rows.push_back({ g, static_cast<int32>(index) });
			if (!ButtonRows.empty())
			{
				AddButtonRows(MakeLineId(GetLine(index)), buttonRows);
			}
			const assets::ProblemFix_D* const fix = Fixes.Find(GetLine(index).Problem);
			if (fix != nullptr && fix->State != assets::ProblemFixState_E::Fixing)
			{
				Rows.push_back({ g, static_cast<int32>(index), true });
			}
		}
	}
	ButtonRows = std::move(buttonRows);
	RowsMoved = was >= 0 && CurrentRow >= 0 ? CurrentRow - was : 0;
}

void CAssetProblemsPanel::StartRefresh (const EditorContext_H& Context, bool bUrgent)
{
	assets::CAssetRegistry& registry = *Context.Engine.GetAssetRegistry();
	const uint64 madeMs = assets::GetLifecycleNowMs();
	std::shared_ptr<const assets::CRegistryView> view = registry.Acquire();
	if (view == nullptr)
	{
		return;
	}
	bRefreshRequested = false;
	RefreshedAt = GetSeconds();
	Job = std::make_shared<SJob>();
	Job->Inputs = GetInputs(Context);
	Job->Inputs.Registry = view->GetRevision();
	Job->MadeMs = madeMs;
	Pool = &Context.Engine.GetWorkerPool();
	if (CancelGroup == 0u)
	{
		CancelGroup = Pool->CreateCancelGroup();
	}
	// The options point into the registry, which outlives the job: ShutDown cancels or waits for it before the registry goes.
	// Background work, unless someone waits for it.
	Pool->Submit(
		bUrgent ? jobs::EWorkPriority::High : jobs::EWorkPriority::Low, CancelGroup,
		[guard = SFinishGuard(Job), view = std::move(view), local = paths::GetLocalDir(),
			options = assets::MakeProblemListOptions(registry, Context.CodeUses, Context.VcsStatus)] ()
	{
		guard.Job->Inputs.Migrations = assets::FindMigrationsState(*options.Mounts);   // before they are read
		guard.Job->Entries = assets::ListAssetProblems(*view, options);
		guard.Job->Inputs.LastCook = assets::FindLastCookTime(local);
		guard.Job->Cook = assets::ReadLastCook(*view, local);
		guard.Job->Tools = assets::ListUsedTools(*view);
		guard.Job->bRan.store(true, std::memory_order_release);
	});
}

void CAssetProblemsPanel::MaybeRefresh (const EditorContext_H& Context, bool bShown)
{
	const assets::CAssetRegistry* const registry = Context.Engine.GetAssetRegistry();
	if (registry == nullptr || !registry->IsInitialScanComplete() || Job != nullptr)
	{
		return;
	}
	if (bShown)
	{
		WatchCooks(*registry);
	}
	const bool bDue = GetSeconds() - RefreshedAt >= MinRefreshSeconds;
	// A fix that was applied waits for a list made after it, shown or not, moved or not (its problem may simply stay).
	if (bRefreshRequested || RanAt == NeverRan
		|| (bDue && ((bShown && GetInputs(Context) != Inputs) || Fixes.IsAwaitingList())))
	{
		StartRefresh(Context, false);
	}
}

void CAssetProblemsPanel::WatchCooks (const assets::CAssetRegistry& Registry)
{
	// Before the first list there is nothing to compare with; one look at a time.
	if (Pool != nullptr && CookSeen.use_count() == 1 && GetSeconds() - CooksWatchedAt >= kWatchCooksSeconds)
	{
		CooksWatchedAt = GetSeconds();
		Pool->Submit(
			jobs::EWorkPriority::Low, CancelGroup,
			[seen = CookSeen, migrations = MigrationsSeen, local = paths::GetLocalDir(),
				mounts = Registry.GetMounts()] ()
		{
			seen->store(assets::FindLastCookTime(local), std::memory_order_relaxed);
			migrations->store(assets::FindMigrationsState(mounts), std::memory_order_relaxed);
		});
	}
}

void CAssetProblemsPanel::Post (FString Text, bool bError)
{
	Status = std::move(Text);
	bStatusIsError = bError;
	StatusSince = GetSeconds();
}

void CAssetProblemsPanel::DrawStatus ()
{
	// As the line of the last command: what went well stays a while, a refusal until somebody has read it.
	if (!bStatusIsError && GetSeconds() - StatusSince >= CommandLine_T::kSeconds)
	{
		Status.Clear();
	}
	if (Status.IsEmpty())
	{
		return;
	}
	ImGui::PushStyleColor(ImGuiCol_Text, bStatusIsError ? ui::kErrorColor : ui::kInfoColor);
	if (bStatusIsError)
	{
		DrawTextBeforeButton(Status, ui::kClearText);
	}
	else
	{
		ui::DrawTextCut(Status, std::max(ImGui::GetContentRegionAvail().x, 1.0f));
	}
	ImGui::PopStyleColor();
	if (bStatusIsError && ImGui::SmallButton(ui::kClearText))
	{
		Status.Clear();
	}
}

void CAssetProblemsPanel::Copy (FStringView Text)
{
	ImGui::SetClipboardText(FString(Text).CStr());
	Post("Copied: " + unicode::ToDisplayText(Text), false);
}

void CAssetProblemsPanel::CopyLine (const assets::SProblemEntry& Entry)
{
	const FString code = FormatDiagnosticCode(Entry.Problem.Code);
	Copy(FString::Format(
		"{}{}{}: {}", code, code.IsEmpty() ? "" : " ", DescribeWhere(Entry.Problem), assets::GetProblemText(Entry)));
}

void CAssetProblemsPanel::Draw (const EditorContext_H& Context)
{
	const assets::CAssetRegistry* const registry = Context.Engine.GetAssetRegistry();
	bFocused = false;
	bLineFocused = false;
	bButtonPressed = false;
	(void)TakeJob();
	UpdateLines(Context);
	UpdateFixes(Context);
	TakeChosenTool(Context);
	if (!bOpen)
	{
		bVisible = false;
		MaybeRefresh(Context, false);   // a fix applied before it was closed still gets its lists
		return;
	}
	bVisible = ImGui::Begin(Name, &bOpen);
	bFocused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
	MaybeRefresh(Context, bVisible);
	if (bVisible)
	{
		RowsDrawn = 0u;
		if (registry == nullptr)
		{
			ImGui::TextDisabled("No asset registry here (Release, a project manager, or [Assets] Registry=0).");
		}
		else if (RanAt == NeverRan)
		{
			ImGui::TextDisabled(registry->IsInitialScanComplete() ? "Validating..." : "Scanning the mounts...");
		}
		else
		{
			DrawFilters(Context);
			DrawButtons(Context);
			DrawTools(Context);
			DrawStatus();
			DrawRows(Context);
		}
		bButtonPressed = ui::WasItemPressedByKey() && !bLineFocused;
	}
	ImGui::End();
}

void CAssetProblemsPanel::DrawFilters (const EditorContext_H& Context)
{
	const float em = ImGui::GetFontSize();
	bool bChanged = false;
	ImGui::SetNextItemWidth(em * 14.0f);
	if (bFocusFilter)
	{
		ImGui::SetKeyboardFocusHere();
		bFocusFilter = false;
	}
	bChanged |= ui::InputTextWithHint("##filter", "filter", Filter.Text);
	Tooltip("What a line says, its field or code, or the name or path of its asset or file");

	const auto drawSeverity =
		[&] (const ui::AssetGlyph_D& Glyph, uint32 Count, const char* Id, const char* What, bool& bShown)
	{
		const FString label = FString::Format("{}{}", Glyph.Text, Count);
		ContinueLine(GetButtonWidth(label) + ImGui::GetFrameHeight());
		ImGui::PushStyleColor(ImGuiCol_Text, Glyph.Color);
		bChanged |= ImGui::Checkbox((label + Id).CStr(), &bShown);
		ImGui::PopStyleColor();
		Tooltip(What);
	};
	drawSeverity(ui::kErrorGlyph, Counts.Errors, "###errors", "Errors", Filter.bErrors);
	drawSeverity(ui::kWarningGlyph, Counts.Warnings, "###warnings", "Warnings", Filter.bWarnings);
	drawSeverity(ui::kInfoGlyph, Counts.Infos, "###infos", "Infos", Filter.bInfos);

	ContinueLine(em * 8.0f);
	ImGui::SetNextItemWidth(em * 8.0f);
	if (ImGui::BeginCombo("##type", Filter.Type.IsEmpty() ? "any type" : Filter.Type.CStr()))
	{
		if (ImGui::Selectable("any type", Filter.Type.IsEmpty()))
		{
			Filter.Type.Clear();
			bChanged = true;
		}
		for (const FString& type : Types)
		{
			if (ImGui::Selectable(type.CStr(), type == Filter.Type))
			{
				Filter.Type = type;
				bChanged = true;
			}
		}
		ImGui::EndCombo();
	}

	// The folder follows the browser's.
	const FString& folder = Context.State.Folder;
	const FString label = FString::Format(
		"only in {}###folder",
		folder.IsEmpty() ? FString("the browser's folder") : unicode::ToDisplayText(GetLeaf(folder)));
	ContinueLine(GetTextWidth(label) + ImGui::GetFrameHeight());
	ImGui::BeginDisabled(folder.IsEmpty() && !bInFolder);
	const bool bTicked = ImGui::Checkbox(label.CStr(), &bInFolder);
	ImGui::EndDisabled();
	Tooltip(folder.IsEmpty() ? FStringView("The content browser shows no folder") : folder.View());
	if (bTicked || (bInFolder && Filter.Folder != folder))
	{
		Filter.Folder = bInFolder ? folder : FString();
		bChanged = true;
	}
	if (bChanged)
	{
		Rebuild();
	}
}

void CAssetProblemsPanel::DrawButtons (const EditorContext_H& Context)
{
	const bool bValidating = Job != nullptr;
	ImGui::BeginDisabled(bValidating);
	if (ImGui::Button(bValidating ? "Validating...###validate" : "Run validators###validate"))
	{
		StartRefresh(Context, true);
	}
	ImGui::EndDisabled();
	Tooltip(
		"Makes the whole list again, with what the project's own validators say. A file that changed does it by itself.");

	const assets::CAssetRepairs* const repairs = Context.Engine.GetAssetRegistry()->GetRepairs();
	if (!bSafeCounted)
	{
		bSafeCounted = true;
		SafeCount = static_cast<uint32>(assets::GetSafeFixes(Entries, MakeFixContext(Context)).size());
	}
	const FString label = FString::Format("Fix all safe ({})###safe", SafeCount);
	ContinueLine(GetButtonWidth("Fix all safe (000)"));
	ImGui::BeginDisabled(SafeCount == 0u || Context.Commands == nullptr);
	if (ImGui::Button(label.CStr()))
	{
		FixAllSafe(Context);
	}
	ImGui::EndDisabled();
	const FString readOnly = repairs != nullptr ? repairs->GetReadOnlyReason(assets::ProjectMountId) : FString();
	Tooltip(
		!readOnly.IsEmpty() ? FString::Format("Nothing is repaired from here: {}", readOnly)
			: repairs == nullptr ? FString("Nothing is repaired from here: this editor writes no meta")
			: SafeCount == 0u ? FString("Nothing here can be repaired without a decision")
			: FString("Everything that needs no decision, as `FRT.bat assets validate --fix` does"));

	if (LastCookTime != 0)
	{
		const FString cook = "last cook " + FormatTime(LastCookTime);
		ContinueLine(GetTextWidth(cook));
		ImGui::AlignTextToFramePadding();
		DrawColored(cook, ui::kInfoColor);
		Tooltip(FString::Format("{}: {} file(s) were left out", LastCookTarget, CookLines.size()));
	}
}

void CAssetProblemsPanel::DrawTools (const EditorContext_H& Context)
{
	for (const assets::ToolLine_D& tool : Tools)
	{
		ImGui::PushID(tool.Tool.CStr());
		const bool bSettable = tool.Tool == kBlender;
		const FString text = unicode::ToDisplayText(tool.Text);
		ImGui::PushStyleColor(ImGuiCol_Text, tool.bAvailable ? ui::kInfoColor : ui::kWarningColor);
		if (bSettable)
		{
			DrawTextBeforeButton(text, "Set location...");
		}
		else
		{
			ui::DrawTextCut(text, std::max(ImGui::GetContentRegionAvail().x, 1.0f));
		}
		ImGui::PopStyleColor();
		if (bSettable)
		{
			ImGui::BeginDisabled(ToolAnswer != nullptr);
			if (ImGui::SmallButton("Set location..."))
			{
				ChooseTool(Context, tool.Tool);
			}
			ImGui::EndDisabled();
		}
		ImGui::PopID();
	}
}

void CAssetProblemsPanel::DrawRows (const EditorContext_H& Context)
{
	if (bRowsDirty)
	{
		RebuildRows();
	}
	if (Rows.empty())
	{
		if (Entries.empty() && Lines.empty())
		{
			ImGui::TextDisabled(
				"No problems in %u assets.", Context.View != nullptr ? Context.View->GetRecordCount() : 0u);
			return;
		}
		ImGui::TextDisabled("Nothing of %u matches.", static_cast<uint32>(Entries.size() + Lines.size()));
		ImGui::SameLine();
		if (ImGui::SmallButton("Show all"))
		{
			SetFilter({});
		}
		return;
	}
	const float rowHeight = ImGui::GetTextLineHeightWithSpacing();
	if (const int32 moved = std::exchange(RowsMoved, 0); moved != 0)
	{
		// The list goes along with the line that the user is at, if that showed: it may stand in another place altogether.
		const float place = static_cast<float>(CurrentRow - moved) * rowHeight;
		if (place > RowsSeen.x - rowHeight && place < RowsSeen.y)
		{
			ImGui::SetNextWindowScroll(
				ImVec2(-1.0f, std::max(RowsSeen.x + static_cast<float>(moved) * rowHeight, 0.0f)));
		}
	}
	if (ImGui::BeginChild("##problems"))
	{
		RowsSeen = ImVec2(ImGui::GetScrollY(), ImGui::GetScrollY() + ImGui::GetWindowHeight());
		ImGuiListClipper clipper;
		clipper.Begin(static_cast<int>(Rows.size()), rowHeight);
		if (CurrentRow >= 0)
		{
			// What is not drawn loses the keyboard: the line, and its buttons under it.
			int last = CurrentRow + 1;
			while (static_cast<size_t>(last) < Rows.size() && Rows[static_cast<size_t>(last)].Buttons != 0u)
			{
				++last;
			}
			clipper.IncludeItemsByIndex(CurrentRow, last);
		}
		while (clipper.Step())
		{
			for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i)
			{
				++RowsDrawn;
				const SRow row = Rows[static_cast<size_t>(i)];
				if (row.Buttons != 0u)
				{
					// The ids are the same as behind the text.
					PushId(
						row.Entry < 0
							? GetGroupName(Groups[row.Group])
							: MakeLineId(GetLine(static_cast<uint32>(row.Entry))));
					const ButtonLines_D placed = row.Entry < 0
						? PlaceHeaderButtons(Context, Groups[row.Group])
						: PlaceEntryButtons(Context, static_cast<uint32>(row.Entry));
					ImGui::Dummy(
						ImVec2(ImGui::GetTreeNodeToLabelSpacing() - ImGui::GetStyle().ItemSpacing.x, rowHeight * 0.5f));
					if (row.Entry < 0)
					{
						DrawHeaderButtons(Context, Groups[row.Group], placed, row.Buttons);
					}
					else
					{
						DrawEntryButtons(Context, static_cast<uint32>(row.Entry), placed, row.Buttons);
					}
					ImGui::PopID();
				}
				else if (row.Entry < 0)
				{
					DrawHeader(Context, Groups[row.Group]);
				}
				else if (row.bOutcome)
				{
					if (const assets::ProblemFix_D* const fix =
						Fixes.Find(GetLine(static_cast<uint32>(row.Entry)).Problem))
					{
						DrawOutcome(*fix);
					}
				}
				else
				{
					DrawEntry(Context, static_cast<uint32>(row.Entry));
					if (row.Entry == Current)
					{
						CurrentRow = i;
					}
				}
			}
		}
	}
	ImGui::EndChild();
}

void CAssetProblemsPanel::DrawHeader (const EditorContext_H& Context, const assets::SProblemGroup& Group)
{
	const FString& name = GetGroupName(Group);
	const bool bShown = IsOpen(Group);
	PushId(name);
	const ImVec2 start = ImGui::GetCursorScreenPos();
	const ButtonLines_D placed = PlaceHeaderButtons(Context, Group);
	SetButtonRows(name, placed.Count);
	ImGui::SetNextItemOpen(bShown, ImGuiCond_Always);
	const bool bNowOpen = ImGui::TreeNodeEx(
		"##group",
		ImGuiTreeNodeFlags_SpanAvailWidth | ImGuiTreeNodeFlags_NoTreePushOnOpen | ImGuiTreeNodeFlags_AllowOverlap);
	if (bNowOpen != bShown)
	{
		Opened.insert_or_assign(name, bNowOpen);
		bRowsDirty = true;
	}
	const bool bOfAsset = Group.Cause.IsEmpty();
	Tooltip(
		bOfAsset
			? FString::Format(
				"{}{}{}", unicode::ToDisplayText(Group.Asset), Group.Type.IsEmpty() ? "" : "\n", Group.Type)
			: unicode::ToDisplayText(Group.Cause));
	ui::DrawOverItem([&]
	{
		ImGui::SetCursorScreenPos(ImVec2(start.x + ImGui::GetTreeNodeToLabelSpacing(), start.y));
		DrawTextStart(GetHeaderText(Group), placed.TextWidth);
		ImGui::SameLine(0.0f, ImGui::GetFontSize());
		DrawColored(GetHeaderCount(Group), GetSeverityGlyph(Group.Worst).Color);
		DrawHeaderButtons(Context, Group, placed, 0u);
	});
	ImGui::PopID();
}

ButtonLines_D CAssetProblemsPanel::PlaceHeaderButtons (
	const EditorContext_H& Context,
	const assets::SProblemGroup& Group)
{
	std::vector<float> buttons;
	for (const assets::SProblemFixIt& fix : GetFixIts(Context, Group.Entries.front()))
	{
		if (IsOfHeader(Group, fix))
		{
			buttons.push_back(GetButtonWidth(GetButtonText(fix)));
		}
	}
	const float ownRoom = ImGui::GetContentRegionAvail().x - ImGui::GetTreeNodeToLabelSpacing();
	const float count = ImGui::GetFontSize() + GetTextWidth(GetHeaderCount(Group));
	return PlaceButtons(buttons, GetTextWidth(GetHeaderText(Group)), GetLeastTextWidth(), ownRoom - count, ownRoom);
}

void CAssetProblemsPanel::DrawHeaderButtons (
	const EditorContext_H& Context,
	const assets::SProblemGroup& Group,
	const ButtonLines_D& Placed,
	uint32 Line)
{
	size_t next = 0u;
	for (const assets::SProblemFixIt& fix : GetFixIts(Context, Group.Entries.front()))
	{
		if (IsOfHeader(Group, fix) && Placed.Lines[next++] == Line)
		{
			ImGui::SameLine();
			DrawFixIt(Context, Group.Entries.front(), fix, Placed.ButtonWidth);
		}
	}
}

void CAssetProblemsPanel::DrawOutcome (const assets::ProblemFix_D& Fix)
{
	ImGui::Indent(ImGui::GetFontSize() * 3.0f);
	const FString text = FString::Format("{}: {}", Fix.Label, unicode::ToDisplayText(Fix.Text));
	ImGui::PushStyleColor(
		ImGuiCol_Text, Fix.State == assets::ProblemFixState_E::Unsaved ? ui::kPendingColor : ui::kErrorColor);
	ui::DrawTextCut(text, std::max(ImGui::GetContentRegionAvail().x, 1.0f));
	ImGui::PopStyleColor();
	ImGui::Unindent(ImGui::GetFontSize() * 3.0f);
}

const std::vector<assets::SProblemFixIt>& CAssetProblemsPanel::GetFixIts (const EditorContext_H& Context, uint32 Index)
{
	std::optional<std::vector<assets::SProblemFixIt>>& fixIts = FixIts[Index];
	if (!fixIts.has_value())
	{
		fixIts = assets::GetProblemFixIts(GetLine(Index), MakeFixContext(Context));
	}
	return *fixIts;
}

void CAssetProblemsPanel::DrawEntry (const EditorContext_H& Context, uint32 Index)
{
	const assets::SProblemEntry& entry = GetLine(Index);
	const SDiagnostic& problem = entry.Problem;
	const FString id = MakeLineId(entry);
	PushId(id);

	const bool bFixing = IsFixing(Fixes, problem);
	const std::vector<assets::SProblemFixIt>& fixIts = GetFixIts(Context, Index);
	const ImVec2 start = ImGui::GetCursorScreenPos();
	const ButtonLines_D placed = PlaceEntryButtons(Context, Index);
	SetButtonRows(id, placed.Count);
	if (ImGui::Selectable(
		"##line", Current == static_cast<int32>(Index),
		ImGuiSelectableFlags_AllowOverlap | ImGuiSelectableFlags_AllowDoubleClick))
	{
		Current = static_cast<int32>(Index);
		if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
		{
			GoTo(Context, entry);
		}
	}
	if (ImGui::IsItemFocused())
	{
		Current = static_cast<int32>(Index);
		bLineFocused = true;
	}
	Tooltip(FString::Format("{}\n{}", DescribeWhere(problem), unicode::ToDisplayText(assets::GetProblemText(entry))));
	if (ImGui::BeginPopupContextItem("##menu"))
	{
		Current = static_cast<int32>(Index);
		if (ImGui::MenuItem("Go to", Context.Input.GetShortcutText(EEditorCommand::Open).CStr()))
		{
			GoTo(Context, entry);
		}
		if (ImGui::MenuItem("Show in the browser", nullptr, false, !IsOfTextFile(entry)))
		{
			ShowInBrowser(Context, entry);
		}
		if (ImGui::MenuItem("Copy", Context.Input.GetShortcutText(EEditorCommand::Copy).CStr()))
		{
			CopyLine(entry);
		}
		// Its buttons too.
		bool bFirst = true;
		for (const assets::SProblemFixIt& offered : fixIts)
		{
			if (bFixing || offered.Kind == assets::EProblemFixKind::Note)
			{
				continue;
			}
			if (std::exchange(bFirst, false))
			{
				ImGui::Separator();
			}
			PushId(offered.Text);
			if (ImGui::MenuItem(GetButtonText(offered).CStr(), nullptr, false, IsEnabled(Context, offered)))
			{
				PressFixIt(Context, Index, offered);
			}
			ImGui::PopID();
			DrawFixItTooltip(offered);
		}
		const std::optional<std::filesystem::path> file =
			assets::GetProblemFilePath(problem, Context.Engine.GetAssetRegistry()->GetMounts());
		if (file.has_value() && !entry.bFolder)
		{
			ImGui::Separator();
			if (ImGui::MenuItem("Open the file"))
			{
				OpenFile(Context, problem);
			}
			if (problem.Line > 0u && ImGui::MenuItem("Copy the file and the line"))
			{
				// An IDE's go-to-location form: path(line,column).
				Copy(
					FString::Format("{}({},{})", FString::FromPath(*file), problem.Line, std::max(problem.Column, 1u)));
			}
		}
		ImGui::EndPopup();
	}

	ui::DrawOverItem([&]
	{
		ImGui::SetCursorScreenPos(ImVec2(start.x + ImGui::GetTreeNodeToLabelSpacing(), start.y));
		const ui::AssetGlyph_D& glyph = GetSeverityGlyph(problem.Severity);
		DrawColored(glyph.Text, glyph.Color);
		ImGui::SameLine();
		if (const FString code = FormatDiagnosticCode(problem.Code); !code.IsEmpty())
		{
			DrawColored(code, ui::kInfoColor);
			ImGui::SameLine();
		}
		const FString text = MakeLineText(entry);
		if (IsPathOnly(entry))
		{
			ui::TextUnformatted(ui::CutText(text, std::max(placed.TextWidth, 1.0f), 1u).front());   // the name is its end
		}
		else
		{
			DrawTextStart(text, placed.TextWidth);
		}
		DrawEntryButtons(Context, Index, placed, 0u);
	});
	ImGui::PopID();
}

ButtonLines_D CAssetProblemsPanel::PlaceEntryButtons (const EditorContext_H& Context, uint32 Index)
{
	const assets::SProblemEntry& entry = GetLine(Index);
	std::vector<float> buttons;
	for (const assets::SProblemFixIt& offered : GetFixIts(Context, Index))
	{
		if (IsOfEntry(entry, offered))
		{
			buttons.push_back(GetButtonWidth(GetButtonText(offered)));
		}
	}
	const float gap = ImGui::GetStyle().ItemSpacing.x;
	if (IsFixing(Fixes, entry.Problem))
	{
		// It stands where the first of them stood, and the others keep their room: no line moves by a press.
		buttons.resize(std::max<size_t>(buttons.size(), 1u));
		buttons.front() = std::max(buttons.front(), GetTextWidth(kFixing) + gap);
	}
	if (HasGoTo(entry))
	{
		buttons.push_back(GetButtonWidth(kGoTo));
	}
	const float ownRoom = ImGui::GetContentRegionAvail().x - ImGui::GetTreeNodeToLabelSpacing();
	const FString code = FormatDiagnosticCode(entry.Problem.Code);
	const float used = GetTextWidth(GetSeverityGlyph(entry.Problem.Severity).Text) + gap
		+ (code.IsEmpty() ? 0.0f : GetTextWidth(code) + gap);
	return PlaceButtons(buttons, GetTextWidth(MakeLineText(entry)), GetLeastTextWidth(), ownRoom - used, ownRoom);
}

void CAssetProblemsPanel::DrawEntryButtons (
	const EditorContext_H& Context,
	uint32 Index,
	const ButtonLines_D& Placed,
	uint32 Line)
{
	const assets::SProblemEntry& entry = GetLine(Index);
	size_t next = 0u;
	// Whether the next button stands on Line: the cursor is where it goes, then.
	const auto isHere = [&]
	{
		const bool bHere = Placed.Lines[next++] == Line;
		if (bHere)
		{
			ImGui::SameLine();
		}
		return bHere;
	};
	if (IsFixing(Fixes, entry.Problem))
	{
		if (isHere())
		{
			DrawColored(kFixing, ui::kPendingColor);
		}
		next = Placed.Lines.size() - (HasGoTo(entry) ? 1u : 0u);
	}
	else
	{
		for (const assets::SProblemFixIt& offered : GetFixIts(Context, Index))
		{
			if (IsOfEntry(entry, offered) && isHere())
			{
				PushId(offered.Text);   // two files of one name have one label
				DrawFixIt(Context, Index, offered, Placed.ButtonWidth);
				ImGui::PopID();
			}
		}
	}
	if (!HasGoTo(entry) || !isHere())
	{
		return;
	}
	if (ImGui::SmallButton(kGoTo))
	{
		Current = static_cast<int32>(Index);
		GoTo(Context, entry);
	}
	Tooltip(IsOfTextFile(entry) ? "Opens the file" : "Shows the asset, at the field that it is about where it has one");
}

void CAssetProblemsPanel::DrawFixIt (
	const EditorContext_H& Context,
	uint32 Index,
	const assets::SProblemFixIt& Fix,
	float Width)
{
	if (Fix.Kind == assets::EProblemFixKind::Note)
	{
		ImGui::TextDisabled("(%.*s)", static_cast<int>(Fix.Label.Len()), Fix.Label.GetData());
		Tooltip(Fix.Text);
		return;
	}
	ImGui::BeginDisabled(!IsEnabled(Context, Fix));
	const bool bPressed = ImGui::SmallButton(CutButtonText(GetButtonText(Fix), Width).CStr());
	ImGui::EndDisabled();
	DrawFixItTooltip(Fix);
	if (bPressed)
	{
		PressFixIt(Context, Index, Fix);
	}
}

bool CAssetProblemsPanel::IsEnabled (const EditorContext_H& Context, const assets::SProblemFixIt& Fix) const
{
	const bool bCommand = Fix.Kind == assets::EProblemFixKind::Apply || Fix.Kind == assets::EProblemFixKind::Ask;
	return Fix.Disabled.IsEmpty() && (!bCommand || Context.Commands != nullptr)
		&& (Fix.Kind != assets::EProblemFixKind::Locate || ToolAnswer == nullptr);
}

void CAssetProblemsPanel::PressFixIt (const EditorContext_H& Context, uint32 Index, const assets::SProblemFixIt& Fix)
{
	Status.Clear();
	switch (Fix.Kind)
	{
		case assets::EProblemFixKind::Apply:
		{
			const assets::SProblemEntry* const entry = &GetLine(Index);
			Fixes.Start(
				Fix, { &entry, 1u }, *Context.Commands, &Context.Documents, Context.Engine.GetAssetRegistry()->Live());
			break;
		}
		case assets::EProblemFixKind::Ask: Context.Dialogs.Open(Fix.Command); break;
		case assets::EProblemFixKind::Copy: Copy(Fix.Text); break;
		case assets::EProblemFixKind::Locate: ChooseTool(Context, Fix.Tool); break;
		case assets::EProblemFixKind::Note: break;
	}
}

void CAssetProblemsPanel::FixAllSafe (const EditorContext_H& Context)
{
	const assets::SProblemFixContext fixContext = MakeFixContext(Context);
	assets::SProblemFixIt all;
	all.Kind = assets::EProblemFixKind::Apply;
	all.Label = "Fix all safe";
	all.Command.Kind = assets::AssetCommandKind_E::Repair;
	std::vector<const assets::SProblemEntry*> fixed;
	all.Command.Repairs = assets::GetSafeFixes(Entries, fixContext, &fixed);
	if (all.Command.Repairs.empty())
	{
		return;
	}
	Status.Clear();
	Fixes.Start(all, fixed, *Context.Commands, &Context.Documents, *fixContext.View);
}

void CAssetProblemsPanel::ChooseTool (const EditorContext_H& Context, FStringView Tool)
{
	if (ToolAnswer != nullptr || Tool != kBlender)
	{
		return;
	}
	const assets::SToolStatus status = assets::CExternalTools::Get().GetStatus(Tool);
	const auto answer = std::make_shared<FileAnswer_T>();
	platform::FileDialogDesc_D dialog;
	dialog.OwnerWindow = Context.Engine.GetWindow()->GetHandle();
	dialog.Folder = status.Exe.ToPath().parent_path();
	dialog.Title = "The Blender that reads this project's .blend files";
	dialog.FilterName = "Blender (blender.exe)";
	dialog.FilterPatterns = "blender.exe";
	dialog.OnAnswer = [answer] (const std::vector<std::filesystem::path>& Picked)
	{
		answer->Picked = Picked.empty() ? std::filesystem::path() : Picked.front();
		answer->bDone = true;
	};
	if (platform::ShowOpenFileDialog(std::move(dialog)))
	{
		ToolAnswer = answer;
	}
}

void CAssetProblemsPanel::TakeChosenTool (const EditorContext_H& Context)
{
	if (ToolAnswer == nullptr || !ToolAnswer->bDone)
	{
		return;
	}
	const std::filesystem::path picked = std::move(ToolAnswer->Picked);
	ToolAnswer.reset();
	if (!picked.empty())
	{
		(void)SetToolLocation(Context, picked);
	}
}

bool CAssetProblemsPanel::SetToolLocation (const EditorContext_H& Context, const std::filesystem::path& Exe)
{
	const CAssetStage* const stage = Context.Engine.GetAssetStage();
	assets::CBuildService* const service = stage != nullptr ? stage->GetBuildService() : nullptr;
	if (service == nullptr)
	{
		Post("Blender stays as it was: nothing is built in this editor", true);
		return false;
	}
	const FString refusal = assets::SetBlenderLocation(
		Exe, stage->GetToolSettings(), Context.Engine.GetConfig(), [&] (const assets::SToolSettings& Settings)
	{
		service->ReconfigureTool(kBlender, Settings);
	}, platform::GetExecutableVersion);
	if (refusal.IsEmpty())
	{
		Post(FString::Format("Blender is {} now", unicode::ToDisplayText(FString::FromPath(Exe))), false);
	}
	else
	{
		Post(FString::Format("Blender stays as it was: {}", unicode::ToDisplayText(refusal)), true);
	}
	return refusal.IsEmpty();
}
}
