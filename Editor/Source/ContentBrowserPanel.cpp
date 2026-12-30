#include "ContentBrowserPanel.h"

#include <algorithm>
#include <mutex>
#include <utility>

#include "imgui.h"
#include "imgui_internal.h"   // the window under files that were dropped

#include "EnginePaths.h"
#include "Window.h"
#include "Assets/AssetRegistry.h"
#include "Assets/FileWatcherService.h"
#include "Assets/Browsing/SettingsReport.h"
#include "Assets/Meta/AssetCommandRunner.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Meta/ProblemList.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Vcs/VcsProvider.h"
#include "Engine/AssetStage.h"
#include "Engine/Automation.h"
#include "Engine/Engine.h"
#include "Log/Log.h"
#include "Platform/BlockingFileReader.h"
#include "Platform/FileDialog.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "UI/ImGuiString.h"
#include "Unicode/DisplayText.h"

#include "CommandLine.h"
#include "EditorCommands.h"
#include "EditorContext.h"
#include "EditorDialogs.h"
#include "EditorInput.h"
#include "EditorLayout.h"
#include "EditorPanels.h"
#include "ViewportPanel.h"


namespace frt::editor
{
namespace
{
constexpr double kNoticeSeconds = 5.0;
constexpr double kBuildProblemsSeconds = 0.5;
constexpr double kOldBuildProblemsSeconds = 10.0;   // while no step has ended: a retry changes them without one

[[nodiscard]] auto OrderOf (const assets::SBuildStepId& Step)
{
	return std::tie(Step.Asset, Step.Builder, Step.Label, Step.Target);
}

[[nodiscard]] uint64 CountEndedSteps (const assets::SBuildServiceCounters& Counters)
{
	return Counters.Steps + Counters.StateHits + Counters.Failed + Counters.CrashedRefusals + Counters.Misses;
}

constexpr size_t kMaxRepairs = 3u;   // named in the tooltip of a badge

[[nodiscard]] std::filesystem::path GetSavedPath ()
{
	return CDataBrowserPanel::GetSavedViewsPath();   // one list for both browsers
}

[[nodiscard]] bool IsScripted (const EditorContext_H& Context)
{
	return CAutomation::IsScriptedRun(Context.Engine.GetConfig());
}

// "Fix: create the .meta"; what the Asset problems panel offers for it.
[[nodiscard]] FString DescribeFixes (assets::CAssetRegistry& Registry, const SDiagnostic& Problem)
{
	const assets::SProblemFixContext context { &Registry.GetMounts(), Registry.GetRepairs(), &Registry.Live() };
	FString text;
	size_t count = 0u;
	for (const assets::SProblemFixIt& fix : assets::GetProblemFixIts(Problem, context))
	{
		if (fix.Kind == assets::EProblemFixKind::Apply && fix.Disabled.IsEmpty() && count++ < kMaxRepairs)
		{
			text.Append(text.IsEmpty() ? "Fix: " : ", or ").Append(fix.Label);
		}
	}
	return text;
}

[[nodiscard]] DialogList_D MakeList (FString Text, const std::vector<assets::SettingLine_D>& Lines)
{
	DialogList_D list { std::move(Text), {} };
	for (const assets::SettingLine_D& line : Lines)
	{
		list.Lines.push_back(
			{ line.Value.IsEmpty() ? line.Name : FString::Format("{}: {}", line.Name, line.Value), line.Source });
	}
	return list;
}
}


struct ContentBrowserPanel_T::Picked_T
{
	std::mutex Mutex;
	std::vector<std::filesystem::path> Files;
	bool bAnswered = false;
};


// ---------------- What the browser sees of the editor ----------------

assets::AssetBuild_D ContentBrowserPanel_T::FindBuild (const EditorContext_H& Context, const assets::SAssetId& Asset)
{
	assets::AssetBuild_D build;
	const assets::CBuildService* const service = Context.Engine.GetAssetStage()->GetBuildService();
	if (service == nullptr)
	{
		return build;
	}
	// The service goes through all of its steps for them.
	const double now = ImGui::GetTime();
	if (BuildProblemsSince < 0.0 || now - BuildProblemsSince > kBuildProblemsSeconds)
	{
		const uint64 at = CountEndedSteps(service->GetCounters());
		if (BuildProblemsSince < 0.0 || BuildProblemsAt != at || now - BuildProblemsSince > kOldBuildProblemsSeconds)
		{
			BuildProblems = service->GetProblems();
			std::ranges::sort(
				BuildProblems, {}, [] (const assets::SBuildStepProblem& Problem) { return OrderOf(Problem.Step); });
			BuildProblemsSince = now;
			BuildProblemsAt = at;
		}
	}
	if (BuildProblems.empty())
	{
		return build;
	}
	const std::optional<assets::SBuildStepId> step = service->FindStep(assets::MakeAssetId64(Asset));
	if (!step)
	{
		return build;
	}
	const auto problem = std::ranges::lower_bound(
		BuildProblems, OrderOf(*step), {},
		[] (const assets::SBuildStepProblem& Problem) { return OrderOf(Problem.Step); });
	if (problem != BuildProblems.end() && problem->Step == *step)
	{
		build.Status = problem->Status;
		build.Message = problem->Diagnostics.empty() ? FString() : problem->Diagnostics.front();
	}
	return build;
}

FString ContentBrowserPanel_T::GetVersionControl (const EditorContext_H& Context) const
{
	const FStringView folder = Browser->GetSearch().Folder;
	const FStringView name = folder.IsEmpty() ? FStringView("Project") : folder.RightChop(1u).SplitFirst('/').Left;
	const std::optional<assets::SMountInfo> mount = Context.View->FindMount(name);
	const assets::CAssetRepairs* const repairs = Context.Engine.GetAssetRegistry()->GetRepairs();
	const assets::IVcsProvider* const provider =
		mount && repairs != nullptr ? repairs->GetProvider(mount->Id) : nullptr;
	return provider == nullptr || provider->GetName() == "None" ? FString() : FString(provider->GetName());
}

assets::AssetTileSources_H ContentBrowserPanel_T::MakeTileSources (const EditorContext_H& Context)
{
	assets::AssetTileSources_H sources;
	sources.VcsStatus = Context.VcsStatus;
	sources.FindBuild = [this, &Context] (const assets::SAssetId& Asset) { return FindBuild(Context, Asset); };
	sources.IsUnsaved = [&Context] (const assets::SAssetId& Asset)
	{
		const assets::CDataDocument* const document = Context.Documents.Find(Asset);
		return document != nullptr && document->IsDirty();
	};
	sources.DescribeFixes = [registry = Context.Engine.GetAssetRegistry()] (const SDiagnostic& Problem)
	{
		return DescribeFixes(*registry, Problem);
	};
	return sources;
}

template <typename TUse>
void ContentBrowserPanel_T::WithHost (const EditorContext_H& Context, TUse&& Use)
{
	CEngine& engine = Context.Engine;
	assets::CAssetRegistry* const registry = engine.GetAssetRegistry();
	if (registry == nullptr || Context.View == nullptr)
	{
		return;
	}
	if (Browser == nullptr)
	{
		Browser = std::make_unique<ui::AssetBrowser_T>(engine.GetDerivedDataCache(), &engine.GetWorkerPool());
		ReadSaved();
	}
	assets::CBuildService* const builds = engine.GetAssetStage()->GetBuildService();
	const assets::CRegistryView& view = *Context.View;

	assets::BrowserFacts_H facts { view };
	facts.FindOwnerRoot = [registry] (assets::MountId Mount) -> std::optional<uint32>
	{
		assets::CAssetRepairs* const repairs = registry->GetRepairs();
		if (repairs == nullptr || repairs->GetWriterOf(Mount) == nullptr)
		{
			return std::nullopt;
		}
		// The first mount of the same root stands for it.
		const assets::CMountTable& mounts = registry->GetMounts();
		const assets::SMount* const mount = mounts.Find(Mount);
		for (const assets::SMount& other : mounts.GetMounts())
		{
			if (mount != nullptr && other.OwnerRoot == mount->OwnerRoot)
			{
				return static_cast<uint32>(other.Id);
			}
		}
		return static_cast<uint32>(Mount);
	};
	facts.WhyReadOnly = [registry] (FStringView MountName)
	{
		const assets::CAssetRepairs* const repairs = registry->GetRepairs();
		const assets::SMount* const mount = registry->GetMounts().Find(MountName);
		return repairs != nullptr && mount != nullptr ? repairs->GetReadOnlyReason(mount->Id) : FString();
	};
	facts.IsTouched = [&Context] (const assets::SAssetId& Asset, FStringView MountPath)
	{
		return Context.Commands != nullptr && Context.Commands->IsTouched(Asset, MountPath);
	};
	facts.HasBuild = [builds] (const assets::SAssetId& Asset)
	{
		return builds != nullptr && builds->HasBuild(assets::MakeAssetId64(Asset));
	};
	facts.FindBuild = [this, &Context] (const assets::SAssetId& Asset) { return FindBuild(Context, Asset); };
	facts.IsInspectable = [&view] (assets::SRecordId Record) { return MakeInspectorTarget(view, Record).has_value(); };
	facts.bReferenceViewer = ReferenceViewerPanel_T::kbShown;
	if (registry->IsWriter() && !engine.GetAssetStage()->IsEngineOwnerMode())
	{
		facts.EngineHint = engine.GetConfig().Get("Assets", "EngineWritable", false)
			? "It can be changed after a restart"
			: "File > Edit engine content allows it";
	}

	const assets::AssetTileSources_H sources = MakeTileSources(Context);

	// How many files there will be is known only to a registry that was here before: from its snapshot.
	const uint64 scanned = registry->GetCounters().Scanned;
	const uint64 known = view.GetFileCount();

	ui::AssetBrowserHost_H host {
		.View = Context.View,
		.Mounts = &registry->GetMounts(),
		.Selection = Context.Selection,
		.State = Context.State,
		.Facts = facts,
		.Sources = sources,
		.Saved = Saved,
		.bScanning = !registry->IsInitialScanComplete(),
		.ScannedCount = scanned,
		.FileCount = known > scanned ? known : 0u,
		.bFilesChanging = engine.GetFileWatcher() != nullptr && engine.GetFileWatcher()->GetStats().bHolding,
		.VersionControl = GetVersionControl(Context),
	};
	if (Context.Commands != nullptr)
	{
		host.GetCommandStatus = [&Context] { return Context.Commands->GetStatus(); };
		host.GetCommandOutcome = [&Context] (uint64 Ticket) { return Context.Commands->GetOutcome(Ticket); };
	}
	host.Run = [&Context] (assets::SAssetCommand Command) { Context.Dialogs.Open(std::move(Command)); };
	host.Open = [&Context] (const assets::SelectionEntry_D& Entry) { Context.Panels.OpenAsset(Entry); };
	host.PickFiles = [this, &Context] (FStringView Folder) { return PickFiles(Context, Folder); };
	host.ShowInExplorer = [this, &Context] (FStringView MountPath) { ShowInExplorer(Context, MountPath); };
	host.OpenFile = [this, &Context] (FStringView MountPath) { OpenFile(Context, MountPath); };
	host.Explain = [this, &Context] (const assets::SelectionEntry_D& Entry) { Explain(Context, Entry); };
	host.ShowReferences = [&Context] (const assets::SelectionEntry_D& Entry)
	{
		Context.Selection.Select({ Entry });
		Context.Panels.ReferenceViewer.Show(Entry.Asset);
	};
	host.ReadSaved = [this] { ReadSaved(); };
	host.Save = [this, &Context] (const assets::SDataViewSettings& Search) { return Save(Context, Search); };
	host.FindPicture = [&Context] (const assets::SAssetId& Asset) { return Context.Panels.Thumbnails.Find(Asset); };
	host.HasCommandLine = [&Context] { return !Context.Line.GetText().IsEmpty(); };
	host.DrawCommandLine = [&Context] (float Width) { Context.Line.Draw(Context.Commands, Width); };
	host.DescribeKeys = [&Context] (assets::BrowserAction_E Action)
	{
		using enum assets::BrowserAction_E;
		switch (Action)
		{
			case Open: return Context.Input.GetShortcutText(EEditorCommand::Open);
			case Rename: return Context.Input.GetShortcutText(EEditorCommand::Rename);
			case Duplicate: return Context.Input.GetShortcutText(EEditorCommand::Duplicate);
			case Delete: return Context.Input.GetShortcutText(EEditorCommand::Delete);
			case CopyReference: return Context.Input.GetShortcutText(EEditorCommand::Copy);
			case CopyCppReference: return Context.Input.GetShortcutText(EEditorCommand::CopyCppReference);
			default: return FString();
		}
	};
	host.DescribeArrowKeys = [&Context] (ImGuiDir Arrow)
	{
		return Context.Input.GetShortcutText(
			Arrow == ImGuiDir_Left ? EEditorCommand::HistoryBack
				: Arrow == ImGuiDir_Right ? EEditorCommand::HistoryForward
				: EEditorCommand::ParentFolder);
	};
	Use(std::as_const(host));
}


// ---------------- The window ----------------

void ContentBrowserPanel_T::Draw (const EditorContext_H& Context)
{
	bFocused = false;
	const bool bComes = Going.has_value() && Going->bToFront;
	bOpen = bOpen || bComes;
	const bool bDrawn = bOpen;
	bool bVisible = false;
	if (bDrawn)
	{
		const float em = ImGui::GetFontSize();
		ImGui::SetNextWindowSize(ImVec2(60.0f * em, 28.0f * em), ImGuiCond_FirstUseEver);
		if (bComes)
		{
			ForgetLastUsedItem(kName);
			ImGui::SetNextWindowFocus();
		}
		bVisible = ImGui::Begin(kName, &bOpen, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
		bFocused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
		if (bVisible && Context.Engine.GetAssetRegistry() == nullptr)
		{
			ImGui::TextDisabled("Without the asset registry there is nothing to browse ([Assets] Registry=0).");
		}
	}
	const auto drawAndTake = [&] (const ui::AssetBrowserHost_H& Host)
	{
		if (const std::optional<Going_D> going = std::exchange(Going, std::nullopt))
		{
			going->bToEntry ? Browser->Show(going->Entry, Host) : Browser->GoTo(going->Folder, going->Text, Host);
		}
		if (bVisible)
		{
			if (std::exchange(bFocusSearch, false))
			{
				Browser->FocusSearch();
			}
			Browser->Draw(Host);
		}
		TakeDroppedFiles(Context, Host, bVisible);
		TakePickedFiles(Host);
	};
	if (bVisible || Going || Picked != nullptr || Context.DroppedFiles != nullptr)
	{
		WithHost(Context, drawAndTake);
	}
	if (bDrawn)
	{
		ImGui::End();
	}
	bOnScreen = bVisible;
	DrawNotice();
}

void ContentBrowserPanel_T::Execute (EEditorCommand Command, const EditorContext_H& Context)
{
	using enum assets::BrowserAction_E;
	WithHost(Context, [&] (const ui::AssetBrowserHost_H& Host)
	{
		switch (Command)
		{
			case EEditorCommand::Open: Browser->Do(Open, Host); break;
			case EEditorCommand::Rename: Browser->Do(Rename, Host); break;
			case EEditorCommand::Delete: Browser->Do(Delete, Host); break;
			case EEditorCommand::Duplicate: Browser->Do(Duplicate, Host); break;
			case EEditorCommand::Copy: Browser->Do(CopyReference, Host); break;
			case EEditorCommand::CopyCppReference: Browser->Do(CopyCppReference, Host); break;
			case EEditorCommand::Find: bFocusSearch = true; break;
			case EEditorCommand::HistoryBack: Browser->GoBack(Host); break;
			case EEditorCommand::HistoryForward: Browser->GoForward(Host); break;
			case EEditorCommand::ParentFolder: Browser->GoToParent(Host); break;
			default: break;
		}
	});
}

void ContentBrowserPanel_T::Show (const assets::SelectionEntry_D& Entry)
{
	Going = Going_D { .Entry = Entry, .bToEntry = true };
}

void ContentBrowserPanel_T::Follow (const assets::SelectionEntry_D& Entry)
{
	if (bOnScreen && !Going)
	{
		Going = Going_D { .Entry = Entry, .bToEntry = true, .bToFront = false };
	}
}

void ContentBrowserPanel_T::GoTo (FStringView Folder, FStringView Text)
{
	Going = Going_D { .Folder = FString(Folder), .Text = FString(Text) };
}

void ContentBrowserPanel_T::ShutDown ()
{
	if (Browser != nullptr)
	{
		Browser->ShutDown();
		Browser.reset();
	}
	Picked.reset();
}


// ---------------- Files from outside ----------------

void ContentBrowserPanel_T::TakeDroppedFiles (
	const EditorContext_H& Context,
	const ui::AssetBrowserHost_H& Host,
	bool bVisible)
{
	if (Context.DroppedFiles == nullptr)
	{
		return;
	}
	const ImVec2 origin = ImGui::GetMainViewport()->Pos;
	const ImVec2 point(
		origin.x + static_cast<float>(Context.DroppedFiles->Point.x),
		origin.y + static_cast<float>(Context.DroppedFiles->Point.y));
	ImGuiWindow* under = nullptr;
	ImGui::FindHoveredWindowEx(point, true, &under, nullptr);
	const ImGuiWindow* const own = ImGui::FindWindowByName(kName);
	const bool bOver = bVisible && under != nullptr && own != nullptr && under->RootWindow == own->RootWindow;
	const std::optional<FString> folder = bOver ? Browser->FindDropFolder(point) : std::nullopt;
	if (folder && !Context.Dialogs.IsOpen())
	{
		Browser->TakeFiles(Context.DroppedFiles->Files, *folder, Host);
		return;
	}
	const bool bViewport = under != nullptr && IsViewportWindow(under->RootWindow->Name);
	Notice = Context.Dialogs.IsOpen()
		? FString("Answer the dialog first.")
		: FString::Format(
			"{}{}Drop files on a folder in the Content Browser.",
			bViewport ? kNoAssetsInViewports.View() : "", bViewport ? " " : "");
	NoticeX = point.x;
	NoticeY = point.y;
	NoticeSince = ImGui::GetTime();
}

void ContentBrowserPanel_T::DrawNotice ()
{
	if (Notice.IsEmpty())
	{
		return;
	}
	if (ImGui::GetTime() - NoticeSince > kNoticeSeconds)
	{
		Notice.Clear();
		return;
	}
	ImGui::SetNextWindowPos(ImVec2(NoticeX, NoticeY), ImGuiCond_Always, ImVec2(0.5f, 1.0f));
	constexpr ImGuiWindowFlags flags = ImGuiWindowFlags_Tooltip | ImGuiWindowFlags_NoInputs
		| ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize
		| ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoDocking;
	if (ImGui::Begin("##droppedNotice", nullptr, flags))
	{
		ui::TextUnformatted(Notice);
	}
	ImGui::End();
}

bool ContentBrowserPanel_T::PickFiles (const EditorContext_H& Context, FStringView Folder)
{
	const std::shared_ptr<Picked_T> picked = std::make_shared<Picked_T>();
	platform::FileDialogDesc_D desc;
	desc.Title = FString::Format("Import into {}", unicode::ToDisplayText(Folder));
	desc.bPickSeveral = true;
	desc.OwnerWindow = Context.Engine.GetWindow()->GetHandle();
	desc.OnAnswer = [picked] (std::vector<std::filesystem::path> Files)
	{
		const std::scoped_lock lock(picked->Mutex);
		picked->Files = std::move(Files);
		picked->bAnswered = true;
	};
	if (!platform::ShowOpenFileDialog(std::move(desc)))
	{
		log::Info("editor", "no dialog for the files to import into {}: nobody is there to answer it", Folder);
		return false;
	}
	Picked = picked;
	return true;
}

void ContentBrowserPanel_T::TakePickedFiles (const ui::AssetBrowserHost_H& Host)
{
	if (Picked == nullptr)
	{
		return;
	}
	std::vector<std::filesystem::path> files;
	{
		const std::scoped_lock lock(Picked->Mutex);
		if (!Picked->bAnswered)
		{
			return;
		}
		files = std::move(Picked->Files);
	}
	Picked.reset();
	Browser->TakePickedFiles(files, Host);
}


// ---------------- Other programs ----------------

void ContentBrowserPanel_T::ShowInExplorer (const EditorContext_H& Context, FStringView MountPath)
{
	const std::optional<std::filesystem::path> file =
		Context.Engine.GetAssetRegistry()->GetMounts().FromMountPath(MountPath);
	if (IsScripted(Context))
	{
		log::Info("editor", "a scripted run shows no file: {}", MountPath);
	}
	else if (!file || platform::ShowInFileManager(*file) != platform::EShellOpen::Done)
	{
		log::Warning("editor", "{} could not be shown in the file manager", MountPath);
	}
}

void ContentBrowserPanel_T::OpenFile (const EditorContext_H& Context, FStringView MountPath)
{
	const std::optional<std::filesystem::path> file =
		Context.Engine.GetAssetRegistry()->GetMounts().FromMountPath(MountPath);
	if (IsScripted(Context))
	{
		log::Info("editor", "a scripted run opens no file: {}", MountPath);
	}
	else if (file && platform::OpenWithShell(*file) == platform::EShellOpen::NoProgram)
	{
		(void)platform::ShowInFileManager(*file);
	}
}

void ContentBrowserPanel_T::Explain (const EditorContext_H& Context, const assets::SelectionEntry_D& Entry)
{
	const assets::CRegistryView& view = *Context.View;
	assets::SAssetData asset;
	const std::optional<assets::SRecordId> record = view.Find(Entry.Asset);
	if (!record || !view.GetRecord(view.GetOwner(*record), asset))
	{
		return;
	}
	const assets::CAssetRegistry& registry = *Context.Engine.GetAssetRegistry();
	const assets::SettingsReport_D report =
		assets::ReportSettings(view, registry.GetMounts(), registry.GetRules(), asset.MountPath);
	EditorDialog_D dialog;
	dialog.Title = "Explain settings";
	dialog.Text = unicode::ToDisplayText(report.Path);
	if (!report.ExcludedBy.IsEmpty())
	{
		dialog.Lists.push_back({ "It is kept out of the project", { { report.ExcludedBy, {} } } });
	}
	if (!report.General.empty())
	{
		dialog.Lists.push_back(MakeList("What it is", report.General));
	}
	if (!report.Settings.empty())
	{
		dialog.Lists.push_back(MakeList(report.SettingsType, report.Settings));
	}
	if (!report.RuleFiles.empty())
	{
		dialog.Lists.push_back(MakeList("Rule files, the nearest first", report.RuleFiles));
	}
	dialog.Notes = report.Notes;
	dialog.Buttons = { { "Close" } };
	Context.Dialogs.Ask(std::move(dialog), [] (const EditorDialog_D&, uint32) {});
}


// ---------------- Saved searches ----------------

void ContentBrowserPanel_T::ReadSaved ()
{
	Saved.clear();
	const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(GetSavedPath());
	FString error;
	if (bytes
		&& !assets::ParseSavedViews(
			FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size())), Saved,
			&error))
	{
		log::Warning("editor", "{} cannot be read: {}", FString::FromPath(GetSavedPath()), error);
	}
}

FString ContentBrowserPanel_T::Save (const EditorContext_H& Context, const assets::SDataViewSettings& Search)
{
	if (IsScripted(Context))
	{
		return "a scripted run saves no search";
	}
	// The file as it is now, which the Data Browser or another editor may have written since: what it has is kept, and one
	// that cannot be read is never written over.
	FString error;
	platform::EFileFailure failure = platform::EFileFailure::None;
	const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(GetSavedPath(), &error, &failure);
	if (!bytes && failure != platform::EFileFailure::NotFound)
	{
		return error;
	}
	const FStringView current = bytes
		? FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size()))
		: FStringView();
	FString text;
	std::vector<assets::SDataViewSettings> all;
	if (!assets::UpsertSavedView(current, Search, text, all, &error)
		|| !platform::WriteFileAtomic(GetSavedPath(), text, true, &error))
	{
		return error;
	}
	Saved = std::move(all);
	return {};
}
}
