#include "UI/Assets/AssetBrowser.h"

#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)

#include <algorithm>
#include <ranges>
#include <utility>

#include "imgui.h"
#include "imgui_internal.h"   // what a key pressed

#include "Assets/AssetTypes.h"
#include "Assets/Browsing/EditorAssetState.h"
#include "Assets/Meta/AssetCommandRunner.h"
#include "Assets/Registry/DataView.h"
#include "Assets/Registry/RegistryView.h"
#include "UI/Assets/AssetStyle.h"
#include "UI/ImGuiString.h"
#include "Unicode/DisplayText.h"


namespace frt::ui
{
namespace
{
constexpr double kNoticeSeconds = 8.0;    // as long as the line about a command that went well
constexpr double kMadePatience = 2.0;     // for what a command made to come into the view
constexpr double kGonePatience = 60.0;    // for what one deleted to go out of it: a slow drive is asked for all of it first
constexpr double kMoveSeconds = 10.0;     // for the folders that a command moved, which may have many files
constexpr double kTargetSeconds = 0.25;   // how old an answer about many assets may be
constexpr size_t kFewTargets = 64u;       // so many are looked at in every frame

[[nodiscard]] FString GetPathOf (const assets::CRegistryView& View, const assets::SelectionEntry_D& Entry)
{
	assets::SAssetData asset;
	const std::optional<assets::SRecordId> record = Entry.Asset.IsValid() ? View.Find(Entry.Asset) : std::nullopt;
	return record && View.GetRecord(View.GetOwner(*record), asset) ? FString(asset.MountPath) : Entry.Path;
}

// An asset that another one stands in for is gone, though its id still leads somewhere.
[[nodiscard]] bool Exists (const assets::CRegistryView& View, const assets::SelectionEntry_D& Entry)
{
	if (!Entry.Asset.IsValid())
	{
		return View.FindFolder(Entry.Path).has_value();
	}
	assets::SAssetData owner;
	const std::optional<assets::SRecordId> record = View.Find(Entry.Asset);
	return record && View.GetRecord(View.GetOwner(*record), owner) && owner.Id.Guid == Entry.Asset.Guid;
}

[[nodiscard]] bool HasRules (const assets::CRegistryView& View, FStringView Folder)
{
	assets::SFolderData folder;
	const std::optional<uint32> row = View.FindFolder(Folder);
	return row && View.GetFolder(*row, folder) && folder.RuleFile != assets::InvalidRow;
}
}


AssetBrowser_T::AssetBrowser_T (assets::CDerivedDataCache* Ddc, jobs::CWorkerPool* Pool)
	: Folders(Pool)
	, Pane(Ddc, Pool)
{}

void AssetBrowser_T::ShutDown ()
{
	Folders.ShutDown();
	Pane.ShutDown();
	LastView.reset();
	Watched.clear();
}

FStringView AssetBrowser_T::GetHere () const noexcept
{
	return Search.bSeveralFolders ? FStringView() : Search.Folder.View();
}

FString AssetBrowser_T::GetQuery () const
{
	if (Search.bSeveralFolders || Search.Folder.IsEmpty())
	{
		return Search.Text;
	}
	const FString folder = assets::CDataView::QuoteQueryValue(Search.Folder);
	return Search.IsPlain()
		? FString::Format("dir={}", folder)
		: AddQueryTerm(Search.Text, FString::Format("dir:{}", folder));
}

void AssetBrowser_T::Say (FString Text, bool bRefused)
{
	Notice = { std::move(Text), bRefused, std::nullopt, ImGui::GetTime() };
	Notice.After = bRefused ? LastTicket : 0u;
}


// ---------------- Where it is ----------------

void AssetBrowser_T::Start (const AssetBrowserHost_H& Host)
{
	if (std::exchange(bStarted, true))
	{
		return;
	}
	const FString project = Host.View->FindFolder("/Project") || Host.bScanning ? "/Project" : "";
	if (Host.State.ExpandedFolders.empty() && !project.IsEmpty())
	{
		Host.State.ExpandedFolders.push_back(project);
	}
	const FString folder = Host.State.Folder != assets::kAllFolders ? Host.State.Folder : FString();
	SetSearch({ Host.State.Folder.IsEmpty() ? project : folder, {}, false }, Host, true);
}

void AssetBrowser_T::SetSearch (
	assets::BrowserSearch_D NewSearch,
	const AssetBrowserHost_H& Host,
	bool bVisit,
	bool bKeepName)
{
	if (NewSearch.Folder != Search.Folder || !bVisit)
	{
		Tree.Reveal(NewSearch.Folder);
	}
	if (!bKeepName)
	{
		NameField.Close();
	}
	WayText.reset();
	bWalking = false;
	Search = std::move(NewSearch);
	Host.State.Folder = Search.Folder.IsEmpty() ? FString(assets::kAllFolders) : Search.Folder;
	Bar.SetText(Search.Text);
	if (bVisit)
	{
		History.Visit({ Search.Folder, Search.Text, {} });
	}
}

FStringView AssetBrowser_T::FindNearestFolder (FStringView Folder, const AssetBrowserHost_H& Host)
{
	while (!Host.bScanning && !Folder.IsEmpty() && !Host.View->FindFolder(Folder))
	{
		Folder = assets::GetMountPathParent(Folder);
	}
	return Folder;
}

void AssetBrowser_T::GoTo (FStringView Folder, FStringView Text, const AssetBrowserHost_H& Host)
{
	bStarted = true;
	// The tree is made on a worker, so its row may be of a folder that is gone.
	SetSearch(assets::MakeBrowserSearch(*Host.View, FindNearestFolder(Folder, Host), Text), Host, true);
}

void AssetBrowser_T::GoToParent (const AssetBrowserHost_H& Host)
{
	if (!Search.Folder.IsEmpty())
	{
		const assets::SelectionEntry_D left { {}, Search.Folder };
		GoTo(assets::GetMountPathParent(left.Path), {}, Host);
		Host.Selection.Select({ left });
		Pane.ScrollTo(left, Pane.IsPaneFocused());
	}
}

void AssetBrowser_T::GoBack (const AssetBrowserHost_H& Host)
{
	Go(false, Host);
}

void AssetBrowser_T::GoForward (const AssetBrowserHost_H& Host)
{
	Go(true, Host);
}

void AssetBrowser_T::Go (bool bForward, const AssetBrowserHost_H& Host)
{
	const auto exists = [&] (const assets::NavigationPlace_D& Place)
	{
		return Place.Folder.IsEmpty() || Host.View->FindFolder(Place.Folder).has_value();
	};
	const assets::NavigationPlace_D* const found = bForward ? History.GoForward(exists) : History.GoBack(exists);
	if (found == nullptr)
	{
		return;
	}
	const assets::NavigationPlace_D place = *found;
	SetSearch(assets::MakeBrowserSearch(*Host.View, place.Folder, place.Query), Host, false);
	if (place.Focused != assets::SelectionEntry_D {} && Exists(*Host.View, place.Focused))
	{
		Host.Selection.Select({ place.Focused });
		Pane.ScrollTo(place.Focused, Pane.IsPaneFocused());
	}
	else
	{
		NotedSelection = Host.Selection.GetRevision();   // what is selected was so elsewhere
	}
}

void AssetBrowser_T::Show (const assets::SelectionEntry_D& Entry, const AssetBrowserHost_H& Host)
{
	const FString path = GetPathOf(*Host.View, Entry);
	if (!Entry.Asset.IsValid() && Host.View->FindFolder(path))
	{
		GoTo(path, {}, Host);
		Pane.FocusFirst(false);
		return;
	}
	const FStringView folder = assets::GetMountPathParent(path);
	if (path.IsEmpty() || !Host.View->FindFolder(folder))
	{
		return;
	}
	if (Search.Folder != folder || !Search.IsPlain())
	{
		GoTo(folder, {}, Host);
	}
	// A file that is no asset, or is gone, has no tile: its folder is what can be shown of it. An old id leads to an asset that
	// has another one, and it is that asset which is shown.
	const std::optional<assets::SRecordId> record =
		Entry.Asset.IsValid() ? Host.View->Find(Entry.Asset) : Host.View->FindByPath(path);
	assets::SAssetData asset;
	if (record && Host.View->GetRecord(*record, asset))
	{
		const assets::SelectionEntry_D shown = { asset.Id, Entry.Asset.IsValid() ? Entry.Path : FString() };
		Host.Selection.Select({ shown });
		Pane.Show(shown);
	}
}

void AssetBrowser_T::TakeText (const AssetBrowserHost_H& Host, bool bStillTyping)
{
	assets::BrowserSearch_D next = assets::MakeBrowserSearch(*Host.View, Search.Folder, Bar.GetText(), bStillTyping);
	// A folder that left the text leaves the field too, also when it is the one that is shown already.
	Bar.SetText(next.Text);
	if (next == Search)
	{
		return;
	}
	// Each letter is no place of its own to go back to.
	const bool bVisit = next.Folder != Search.Folder || next.IsPlain() != Search.IsPlain();
	if (bVisit)
	{
		SetSearch(std::move(next), Host, true);
		return;
	}
	Search = std::move(next);
	History.Amend({ Search.Folder, Search.Text, {} });
}

const assets::SQueryOrder* AssetBrowser_T::GetOwnOrder ()
{
	if (OrderText != Search.Text)
	{
		OrderText = Search.Text;
		if (std::optional<assets::SAssetQuery> query = assets::SAssetQuery::Parse(OrderText))
		{
			Order = std::move(query->Order);
		}
	}
	return Order ? &*Order : nullptr;
}

FString AssetBrowser_T::RemoveOrder (FStringView Text)
{
	for (const QueryChip_D& chip : FindQueryChips(Text))
	{
		if (Text.RightChop(chip.Begin).StartsWith<ESearchCase::IgnoreCase>("order:"))
		{
			return RemoveQueryChip(Text, chip);
		}
	}
	return FString(Text);
}

void AssetBrowser_T::NoteFocused (const AssetBrowserHost_H& Host)
{
	if (NotedSelection == Host.Selection.GetRevision() || History.GetCurrent() == nullptr)
	{
		return;
	}
	NotedSelection = Host.Selection.GetRevision();
	const assets::SelectionEntry_D* const focused = Host.Selection.GetFocused();
	if (focused != nullptr && Pane.IsShown(*focused))
	{
		assets::NavigationPlace_D place = *History.GetCurrent();
		place.Focused = *focused;
		History.Amend(std::move(place));
	}
}

bool AssetBrowser_T::FollowMoves (const AssetBrowserHost_H& Host, std::vector<assets::SelectionEntry_D>& Entries)
{
	const double now = ImGui::GetTime();
	bool bMoved = false;
	std::erase_if(Moves, [&] (const FolderMove_D& Move)
	{
		if (Move.Until && now > *Move.Until)
		{
			return true;
		}
		const bool bThere = !Host.View->FindFolder(Move.Step.From) && Host.View->FindFolder(Move.Step.To);
		bMoved = (bThere && FollowMove(Move.Step, Host, Entries)) || bMoved;
		return bThere;
	});
	for (const assets::FolderStep_D& step : Trails.Follow(*Host.View, *Folders.GetTree(), now))
	{
		bMoved = FollowMove(step, Host, Entries) || bMoved;
	}
	return bMoved;
}

bool AssetBrowser_T::FollowMove (
	const assets::FolderStep_D& Step,
	const AssetBrowserHost_H& Host,
	std::vector<assets::SelectionEntry_D>& Entries)
{
	Tree.Follow(Step, Host.State.ExpandedFolders);
	if (const std::optional<FString> folder = assets::FollowStep(Search.Folder, Step))
	{
		assets::BrowserSearch_D search = Search;
		search.Folder = *folder;
		SetSearch(std::move(search), Host, true, true);
	}
	if (const NameEdit_D* const edit = NameField.GetEdit(); edit != nullptr && !edit->Entry.Asset.IsValid())
	{
		if (const std::optional<FString> path = assets::FollowStep(edit->IsNew() ? edit->Folder : edit->Path, Step))
		{
			NameField.MoveTo(*path);
		}
	}
	if (std::optional<FString> folder = assets::FollowStep(PickedFor, Step))
	{
		PickedFor = std::move(*folder);
	}
	return assets::FollowStep(Entries, Step);
}

void AssetBrowser_T::RememberFolders (const AssetBrowserHost_H& Host)
{
	const NameEdit_D* const edit = NameField.GetEdit();
	const FStringView named = edit == nullptr || edit->Entry.Asset.IsValid() ? FStringView()
		: edit->IsNew() ? edit->Folder.View()
		: edit->Path.View();
	const std::vector<FString>& open = Host.State.ExpandedFolders;
	const size_t count = open.size() + 3u;
	const bool bSame = LastView == Host.View && TrailedTree == Folders.GetTree()
		&& TrailedSelection == Host.Selection.GetRevision() && Trailed.size() >= count && Trailed[0] == Search.Folder
		&& Trailed[1] == named && Trailed[2] == PickedFor && std::equal(open.begin(), open.end(), Trailed.begin() + 3);
	if (bSame)
	{
		return;
	}
	TrailedTree = Folders.GetTree();
	TrailedSelection = Host.Selection.GetRevision();
	Trailed.assign({ Search.Folder, FString(named), PickedFor });
	Trailed.insert(Trailed.end(), open.begin(), open.end());
	for (const assets::SelectionEntry_D& entry : Host.Selection.GetEntries())
	{
		if (!entry.Asset.IsValid() && Trailed.size() < count + kFewTargets)
		{
			Trailed.push_back(entry.Path);
		}
	}
	Trails.Remember(*Host.View, *TrailedTree, Trailed, ImGui::GetTime());
}

void AssetBrowser_T::FollowName (const AssetBrowserHost_H& Host)
{
	const NameEdit_D* const edit = NameField.GetEdit();
	if (edit == nullptr || Host.bScanning)
	{
		return;
	}
	if (edit->IsNew() ? Host.View->FindFolder(edit->Folder).has_value() : Exists(*Host.View, edit->Entry))
	{
		if (const FString path = GetPathOf(*Host.View, edit->Entry); path != edit->Path)
		{
			NameField.MoveTo(path);
		}
		return;
	}
	Say(edit->IsNew()
		? FString::Format("Nothing was created: {} is gone", unicode::ToDisplayText(edit->Folder))
		: FString::Format("Not renamed: {} is gone", unicode::ToDisplayText(assets::GetMountPathLeaf(edit->Path))),
		true);
	NameField.Close();
}

void AssetBrowser_T::FollowView (const AssetBrowserHost_H& Host)
{
	const double now = ImGui::GetTime();
	// The end of a scan is no commit, and it is what tells that something is gone from what is not found yet.
	const bool bAllFound = std::exchange(bWasScanning, Host.bScanning) && !Host.bScanning;
	if (LastView == Host.View && !bAllFound && (GoneSince < 0.0 || now - GoneSince <= kMadePatience))
	{
		return;
	}
	const assets::CRegistryView& view = *Host.View;
	if (bAllFound)
	{
		Tree.DropGone(view, Host.State.ExpandedFolders);
	}
	const auto isGone = [&] (const assets::SelectionEntry_D& Entry) { return !Exists(view, Entry); };
	// Everything on one copy: of several selections in a frame only the last one counts, and another panel may have made one.
	std::vector<assets::SelectionEntry_D> entries = Host.Selection.GetNextEntries();
	size_t focus = Host.Selection.GetNextFocused();
	bool bChanged = FollowMoves(Host, entries);
	FollowName(Host);
	const auto dropGone = [&]
	{
		focus -= static_cast<size_t>(std::count_if(
			entries.begin(), entries.begin() + static_cast<std::ptrdiff_t>(std::min(focus, entries.size())), isGone));
		bChanged = std::erase_if(entries, isGone) != 0u || bChanged;
		GoneSince = -1.0;
	};
	if (const FStringView folder = FindNearestFolder(Search.Folder, Host); folder != Search.Folder)
	{
		SetSearch({ FString(folder), Search.Text, Search.bSeveralFolders }, Host, true);
	}
	if (!Deleted.empty() && std::ranges::all_of(Deleted, isGone))
	{
		Deleted.clear();
		dropGone();
		// Whatever was selected in the meantime stays.
		if (entries.empty() && !isGone(AfterDeleted))
		{
			entries = { AfterDeleted };
			focus = 0u;
			bChanged = true;
			Pane.ScrollTo(AfterDeleted, Pane.IsPaneFocused());
		}
	}
	// A program that writes a file anew may take it away for a moment, and the first scan has not found everything yet.
	if (Host.bScanning || std::ranges::none_of(entries, isGone))
	{
		GoneSince = -1.0;
	}
	else if (GoneSince < 0.0)
	{
		GoneSince = now;
	}
	else if (now - GoneSince > kMadePatience)
	{
		dropGone();
	}
	if (bChanged)
	{
		Host.Selection.Select(std::move(entries), static_cast<uint32>(focus));
	}
}


// ---------------- What it does ----------------

void AssetBrowser_T::Run (assets::SAssetCommand Command, const AssetBrowserHost_H& Host)
{
	if (!Host.Run)
	{
		return;
	}
	Notice = {};
	Host.Run(std::move(Command));
}

assets::BrowserTargets_D AssetBrowser_T::MakeFolderTargets (FStringView Folder, const AssetBrowserHost_H& Host) const
{
	const assets::SelectionEntry_D entry { {}, FString(Folder) };
	return assets::MakeBrowserTargets(Host.Facts, { &entry, Folder.IsEmpty() ? 0u : 1u });
}

const assets::BrowserTargets_D& AssetBrowser_T::GetTargets (const AssetBrowserHost_H& Host)
{
	if (Tree.IsPaneFocused())
	{
		const std::vector<assets::SelectionEntry_D> folder { { {}, FString(GetHere()) } };
		return GetTargetsOf(folder, nullptr, Host);
	}
	return GetTargetsOf(Pane.GetShownSelection(Host.Selection), Host.Selection.GetFocused(), Host);
}

const assets::BrowserTargets_D& AssetBrowser_T::GetTargetsOf (
	const std::vector<assets::SelectionEntry_D>& Entries,
	const assets::SelectionEntry_D* Focused,
	const AssetBrowserHost_H& Host)
{
	const double now = ImGui::GetTime();
	const assets::SelectionEntry_D focused = Focused != nullptr ? *Focused : assets::SelectionEntry_D {};
	const bool bSame = TargetsRevision == Host.View->GetRevision() && Entries.size() > kFewTargets
		&& now - TargetsSince < kTargetSeconds && TargetFocused == focused && TargetEntries == Entries;
	if (!bSame)
	{
		TargetEntries = Entries;
		TargetFocused = focused;
		Targets = assets::MakeBrowserTargets(Host.Facts, Entries, Focused);
		TargetsRevision = Host.View->GetRevision();
		TargetsSince = now;
	}
	return Targets;
}

bool WasItemPressedByKey ()
{
	// What had the keyboard may be gone or disabled since, and then nothing was pressed: what was, became active.
	const ImGuiContext& context = *ImGui::GetCurrentContext();
	return context.NavActivatePressedId != 0u && context.LastActiveId == context.NavActivatePressedId
		&& context.LastActiveIdTimer == 0.0f;
}

void AssetBrowser_T::Do (assets::BrowserAction_E Action, const AssetBrowserHost_H& Host)
{
	using enum assets::BrowserAction_E;
	Start(Host);
	// The key of the command pressed a button, too: one press does one thing.
	if (NameField.IsOpen() || bButtonPressed)
	{
		return;
	}
	// What makes something makes it in the folder that is shown, whatever is selected in it.
	const bool bMakes = Action == Create || Action == Import || Action == NewFolder;
	TryFor(Action, bMakes ? MakeFolderTargets(GetHere(), Host) : GetTargets(Host), Host);
}

void AssetBrowser_T::TryFor (
	assets::BrowserAction_E Action,
	const assets::BrowserTargets_D& For,
	const AssetBrowserHost_H& Host)
{
	const assets::BrowserVerdict_D verdict = assets::JudgeBrowserAction(Host.Facts, For, Action);
	if (verdict.CanRun())
	{
		DoFor(Action, For, Host);
		return;
	}
	FString reason = verdict.Refusal;
	if (!verdict.bShown)
	{
		// A menu leaves it out, but a key was pressed.
		reason = !For.Entries.empty() ? "not for what is selected"
			: Host.Selection.GetEntries().empty() ? "nothing is selected here"
			: "what is selected is not shown here";
	}
	constexpr FStringView kDots = "...";
	const FStringView label = GetActionLabel(Action);
	Say(FString::Format("{}: {}", label.EndsWith(kDots) ? label.Left(label.Len() - kDots.Len()) : label, reason), true);
	Notice.Selected = !verdict.bShown ? std::optional(Host.Selection.GetRevision()) : std::nullopt;
	if (!For.Touched.IsEmpty() && reason == For.Touched)
	{
		const auto touched = std::ranges::find_if(For.Entries, [&Host] (const assets::SelectionEntry_D& Entry)
		{
			return !assets::MakeBrowserTargets(Host.Facts, { &Entry, 1u }).Touched.IsEmpty();
		});
		Notice.Waits = touched != For.Entries.end() ? std::optional(*touched) : std::nullopt;
	}
}

void AssetBrowser_T::DoFor (
	assets::BrowserAction_E Action,
	const assets::BrowserTargets_D& For,
	const AssetBrowserHost_H& Host)
{
	using enum assets::BrowserAction_E;
	const assets::CRegistryView& view = *Host.View;
	const bool bFolder = !For.Focused.Asset.IsValid();
	switch (Action)
	{
		case Open:
			if (bFolder)
			{
				GoTo(For.FocusedPath, {}, Host);
				Pane.FocusFirst(false);   // what the inspector shows stays there while a folder is looked for
			}
			else if (Host.Open)
			{
				Host.Open(For.Focused);
			}
			break;
		case Import: PickFiles(For.FocusedPath, Host); break;
		case NewFolder:
			if (Search.Folder != For.FocusedPath || Search.bSeveralFolders)
			{
				GoTo(For.FocusedPath, {}, Host);
			}
			OpenNew(nullptr, {}, Host);
			break;
		case Rename:
		{
			NameEdit_D edit;
			edit.Entry = For.Focused;
			edit.Path = For.FocusedPath;
			edit.Folder = FString(assets::GetMountPathParent(edit.Path));
			assets::BrowserName_D name = assets::SplitBrowserName(edit.Path, bFolder);
			edit.Stem = std::move(name.Stem);
			edit.Extension = std::move(name.Extension);
			edit.bFolder = bFolder;
			if (const std::optional<assets::SRecordId> record = view.Find(edit.Entry.Asset))
			{
				edit.Alias = assets::FindNameAlias(view, *record);
			}
			// The folder that is shown stands in the tree, and where that is folded away only in the way to it.
			const bool bNotInList = bFolder && (Tree.IsPaneFocused() || !Pane.IsShown(edit.Entry));
			edit.bInTree = bNotInList && bTreeShown;
			edit.bInWay = bNotInList && !bTreeShown;
			if (edit.bInTree)
			{
				Tree.Reveal(edit.Path);
			}
			NameField.Open(std::move(edit));
			break;
		}
		case OpenFolderRules:
		{
			const FString path = assets::MakeChildMountPath(For.FocusedPath, "Assets.yml");
			if (HasRules(view, For.FocusedPath))
			{
				if (Host.OpenFile)
				{
					Host.OpenFile(path);
				}
			}
			else
			{
				Awaited.push_back({ path, AwaitedPath_D::Kind_E::Rules, ImGui::GetTime() });
				Run(assets::MakeCreateCommand(path, {}), Host);
			}
			break;
		}
		case ShowInExplorer:
			if (Host.ShowInExplorer)
			{
				Host.ShowInExplorer(For.FocusedPath);
			}
			break;
		case ExpandAll: Tree.ExpandAll(For.FocusedPath); break;
		case CopyReference: ImGui::SetClipboardText(assets::MakeReferenceTexts(view, For.Entries).CStr()); break;
		case CopyCppReference:
		case CopyCppPath:
		{
			FString text;
			for (const assets::SelectionEntry_D& entry : For.Entries)
			{
				text.Append(text.IsEmpty() ? "" : "\n")
					.Append(assets::MakeCppReference(view, entry.Asset, Action == CopyCppPath));
			}
			ImGui::SetClipboardText(text.CStr());
			break;
		}
		case FindReferences: GoTo({}, assets::CDataView::MakeReferencersQuery(view, For.FocusedRecord), Host); break;
		case ShowInReferenceViewer:
			if (Host.ShowReferences)
			{
				Host.ShowReferences(For.Focused);
			}
			break;
		case ExplainSettings:
			if (Host.Explain)
			{
				Host.Explain(For.Focused);
			}
			break;
		default:
			if (std::optional<assets::SAssetCommand> command = assets::MakeBrowserCommand(Host.Facts, For, Action))
			{
				if (Action == Delete)
				{
					Deleted = For.Entries;
					// What left a folder before does not lead away from it when it goes.
					Trails = {};
					TrailedSelection = ~0ull;
					AfterDeleted = Pane.FindNeighbour(Deleted);
					DeletedAfter = LastTicket;
					DeletedSince = ImGui::GetTime();
					bDeletedDone = false;
				}
				Run(std::move(*command), Host);
			}
			break;
	}
}

void AssetBrowser_T::OpenNew (const assets::CreateKind_D* Kind, FStringView Type, const AssetBrowserHost_H& Host)
{
	NameEdit_D edit;
	edit.Folder = FString(GetHere());
	edit.bFolder = Kind == nullptr;
	FString stem = "New folder";
	if (Kind != nullptr)
	{
		edit.Extension = ".frt";
		edit.DocumentType = Kind->bPicksDataAsset ? FString(Type) : FString(Kind->DocumentType);
		edit.RowType = Kind->bPicksRow ? FString(Type) : FString();
		stem = FString(Kind->Stem) + (Kind->bPicksDataAsset ? assets::GetShortTypeName(Type) : FStringView());
		edit.Alias = assets::FindNameAlias(edit.DocumentType, edit.RowType);
	}
	const FString free = assets::FindFreeName(*Host.View, edit.Folder, stem, edit.Extension, edit.Alias);
	edit.Stem = assets::SplitBrowserName(free, edit.bFolder).Stem;
	NameField.Open(std::move(edit));
}

void AssetBrowser_T::TakeName (const NameEdit_D& Named, const AssetBrowserHost_H& Host)
{
	if (!Named.IsNew())
	{
		if (std::optional<assets::SAssetCommand> command =
			assets::MakeRenameCommand(*Host.View, Named.Entry, Named.GetName()))
		{
			// To its place now for the keyboard, and to its new one as soon as it has it.
			if (!Named.bInTree)
			{
				Awaited.push_back({
					command->Items.front().To, AwaitedPath_D::Kind_E::Renamed, ImGui::GetTime(), Named.Entry
				});
			}
			if (Named.IsInList())
			{
				Pane.ScrollTo(Named.Entry, true);
			}
			Run(std::move(*command), Host);
		}
		return;
	}
	const FString path = assets::MakeChildMountPath(Named.Folder, Named.GetName());
	if (Named.bFolder)
	{
		assets::SAssetCommand command;
		command.Kind = assets::AssetCommandKind_E::NewFolder;
		command.Items.emplace_back().To = path;
		Run(std::move(command), Host);
		return;
	}
	Run(assets::MakeCreateCommand(path, Named.DocumentType, Named.RowType), Host);
}

void AssetBrowser_T::TakeFiles (
	std::span<const std::filesystem::path> Files,
	FStringView Folder,
	const AssetBrowserHost_H& Host)
{
	const FString refusal = assets::RefuseBrowserFolder(Host.Facts, Folder);
	if (!refusal.IsEmpty() || Host.Mounts == nullptr)
	{
		Say(FString::Format("Nothing was taken: {}", refusal), true);
		return;
	}
	const assets::DroppedAssets_D dropped = assets::SortDroppedFiles(*Host.View, *Host.Mounts, Files);
	if (!dropped.Outside.empty())
	{
		Run(assets::MakeImportCommand(dropped.Outside, Folder), Host);
	}
	if (!dropped.Inside.empty())
	{
		assets::BrowserDrop_D move =
			assets::JudgeBrowserDrop(Host.Facts, dropped.Inside, Folder, ImGui::GetIO().KeyCtrl);
		if (move.Command)
		{
			Run(std::move(*move.Command), Host);
		}
		else
		{
			Say(FString::Format("Not moved: {}", move.Refusal), true);
		}
	}
	else if (dropped.UnknownCount != 0u)
	{
		Say(FString::Format(
				"{} in the project already, and no {}", dropped.UnknownCount == 1u ? "The file is" : "The files are",
				dropped.UnknownCount == 1u ? "asset" : "assets"),
			true);
	}
}

void AssetBrowser_T::PickFiles (FStringView Folder, const AssetBrowserHost_H& Host)
{
	if (Host.PickFiles && Host.PickFiles(Folder))
	{
		PickedFor = FString(Folder);
	}
}

void AssetBrowser_T::TakePickedFiles (std::span<const std::filesystem::path> Files, const AssetBrowserHost_H& Host)
{
	const FString folder = std::exchange(PickedFor, {});
	if (!Files.empty())
	{
		TakeFiles(Files, folder, Host);
	}
}

void AssetBrowser_T::WatchCommands (const AssetBrowserHost_H& Host)
{
	if (!Host.GetCommandStatus || !Host.GetCommandOutcome)
	{
		return;
	}
	using enum assets::AssetCommandState_E;
	const double now = ImGui::GetTime();
	const int frame = ImGui::GetFrameCount();
	const bool bWasHidden = std::exchange(DrawnFrame, frame) < frame - 1;

	// Several may end between two frames, and the status names one of them: each ticket is asked for by itself.
	const uint64 told = Host.GetCommandStatus().Ticket;
	bool bNews = std::exchange(ToldTicket, told) != told && told > Notice.After;
	LastTicket = std::max(LastTicket, told - std::min<uint64>(told, assets::kMaxOutcomes));
	// The rest of a longer row comes with the next frame, and a host that forgets no ticket holds up none.
	for (uint32 i = 0u;
		i < assets::kMaxOutcomes && (LastTicket < told || Host.GetCommandOutcome(LastTicket + 1u).State != Forgotten);
		++i)
	{
		Watched.push_back({ ++LastTicket, bWasHidden || LastView == nullptr ? Host.View : LastView });
	}

	bool bAtWork = false;
	bool bFailed = false;
	std::erase_if(Watched, [&] (CommandWatch_D& Watch)
	{
		if (Watch.bEnded)
		{
			return bWasHidden;
		}
		assets::AssetCommandOutcome_D outcome = Host.GetCommandOutcome(Watch.Ticket);
		if (!std::exchange(Watch.bMovesTaken, true))
		{
			for (const assets::FolderStep_D& step : outcome.Moved)
			{
				Moves.push_back({ step, Watch.Ticket });
			}
		}
		if (outcome.State == Queued || outcome.State == Running)
		{
			bAtWork = true;
			return false;
		}
		if (Watch.Ticket > DeletedAfter)
		{
			bFailed = bFailed || outcome.State != Applied;
			bDeletedDone = bDeletedDone || (outcome.State == Applied && !outcome.Text.IsEmpty());   // and it was no plan
		}
		// A plan that was made says nothing. Of a command that was at work when the browser refused something, only what
		// went wrong is worth more than the reason of that.
		bNews = bNews || (!outcome.Text.IsEmpty() && (Watch.Ticket > Notice.After || outcome.State != Applied));
		const auto isItsOwn = [&Watch] (const FolderMove_D& Move) { return Move.Ticket == Watch.Ticket; };
		for (FolderMove_D& move : Moves | std::views::filter(isItsOwn))
		{
			move.Until = outcome.State == Applied ? now + kMoveSeconds : -1.0;   // or it moved nothing
		}
		// What ended while nobody saw the browser is no news: something else may be selected and worked on by now.
		if (outcome.State != Applied || bWasHidden)
		{
			return true;
		}
		Pane.ShowNewest();
		Watch.bEnded = true;
		Watch.Since = now;
		Watch.Text = std::move(outcome.Text);
		// What was moved into a new folder is not new, and what is selected follows it by itself.
		const bool bMoves = !outcome.Assets.empty() || !outcome.Moved.empty();
		Watch.Made = std::move(outcome.Assets);
		std::erase_if(
			Watch.Made, [&] (const assets::SAssetId& Asset) { return Watch.ViewBefore->Find(Asset).has_value(); });
		std::erase_if(outcome.Folders, [&, bNothingNew = bMoves && Watch.Made.empty()] (const FString& Folder)
		{
			return bNothingNew || Watch.ViewBefore->FindFolder(Folder);
		});
		Watch.Folders = std::move(outcome.Folders);
		return Watch.Made.empty() && Watch.Folders.empty();
	});
	std::erase_if(Awaited, [&] (const AwaitedPath_D& Path) { return bWasHidden && IsThere(*Host.View, Path); });
	// A dialog may ask something before there is a command at all.
	const bool bAsked = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup);
	for (AwaitedPath_D& awaited : Awaited)
	{
		awaited.Since = bAtWork || bAsked ? now : awaited.Since;
	}
	// They stay, and when somebody else deletes them later, nothing is selected in their place: the deletion was refused (while
	// something is asked or at work it may have been another command), nobody answered yes, or they are there again.
	DeletedSince = bAtWork || bAsked ? now : DeletedSince;
	if ((bFailed && !bDeletedDone && !bAtWork && !bAsked)
		|| now - DeletedSince > (bDeletedDone ? kGonePatience : kMadePatience))
	{
		Deleted.clear();
	}
	// What the browser itself said leaves the line to the commands that came after it.
	if (bNews)
	{
		Notice = {};
	}
}

bool AssetBrowser_T::IsThere (const assets::CRegistryView& View, const AwaitedPath_D& Path)
{
	return Path.Kind == AwaitedPath_D::Kind_E::Rules ? HasRules(View, assets::GetMountPathParent(Path.Path))
		: Path.From.Asset.IsValid() ? View.FindFileExact(Path.Path).has_value()
		: View.FindFolder(Path.Path).has_value();
}

void AssetBrowser_T::ShowMade (const AssetBrowserHost_H& Host)
{
	const double now = ImGui::GetTime();
	const uint64 shown = Pane.GetData().GetShownRevision();
	const bool bOldRows = shown != assets::CDataView::NeverRan && shown < Host.View->GetRevision();
	std::erase_if(Awaited, [&] (const AwaitedPath_D& Path)
	{
		const bool bRenamed = Path.Kind == AwaitedPath_D::Kind_E::Renamed;
		if (!IsThere(*Host.View, Path) || (bRenamed && bOldRows))
		{
			return now - Path.Since > kMadePatience;
		}
		if (Path.Kind == AwaitedPath_D::Kind_E::Rules)
		{
			if (Host.OpenFile)
			{
				Host.OpenFile(Path.Path);
			}
			return true;
		}
		const assets::SelectionEntry_D entry =
			Path.From.Asset.IsValid() ? Path.From : assets::SelectionEntry_D { {}, Path.Path };
		// Unless something else is worked on by now.
		if (const assets::SelectionEntry_D* const focused = Host.Selection.GetFocused();
			focused != nullptr && (*focused == entry || assets::WithoutField(*focused) == Path.From))
		{
			Pane.ScrollTo(entry, Pane.IsPaneFocused());
		}
		return true;
	});
	std::erase_if(Watched, [&] (const CommandWatch_D& Watch) { return Watch.bEnded && ShowMadeBy(Watch, Host); });
}

bool AssetBrowser_T::ShowMadeBy (const CommandWatch_D& Watch, const AssetBrowserHost_H& Host)
{
	const assets::CRegistryView& view = *Host.View;
	std::vector<assets::SelectionEntry_D> entries;
	uint32 missing = 0u;
	for (const FString& folder : Watch.Folders)
	{
		if (view.FindFolder(folder))
		{
			entries.push_back({ {}, folder });
		}
		else
		{
			++missing;
		}
	}
	for (const assets::SAssetId& id : Watch.Made)
	{
		assets::SelectionEntry_D entry { id, {} };
		if (!Exists(view, entry))
		{
			++missing;
		}
		// What came as a whole folder is one thing: the folder.
		else if (const FString path = GetPathOf(view, entry); std::ranges::none_of(
			Watch.Folders,
			[&path] (const FString& Folder) { return assets::IsMountPathAtOrBelow(path, Folder, false); }))
		{
			entries.push_back(std::move(entry));
		}
	}
	const uint64 shown = Pane.GetData().GetShownRevision();   // it may be older for a moment
	const bool bOld = !Search.IsPlain() && shown != assets::CDataView::NeverRan && shown < view.GetRevision();
	if ((missing != 0u || bOld) && ImGui::GetTime() - Watch.Since < kMadePatience)
	{
		return false;
	}
	if (!entries.empty())
	{
		SelectMade(std::move(entries), Watch.Text, Host);
	}
	return true;
}

void AssetBrowser_T::SelectMade (
	std::vector<assets::SelectionEntry_D> Entries,
	FStringView Text,
	const AssetBrowserHost_H& Host)
{
	const assets::SelectionEntry_D first = Entries.front();
	const FString folder = FString(assets::GetMountPathParent(GetPathOf(*Host.View, first)));
	const bool bMany = Entries.size() > 1u;
	Host.Selection.Select(std::move(Entries));
	if (Search.IsPlain() ? folder == Search.Folder : Pane.IsShown(first))
	{
		Pane.ScrollTo(first, Pane.IsPaneFocused());
		return;
	}
	Say(Search.IsPlain()
		? FString::Format("{} {} in {}.", Text, bMany ? "They are" : "It is", unicode::ToDisplayText(folder))
		: FString::Format("{} The search hides {}.", Text, bMany ? "them" : "it"),
		false);
	Notice.ToShow = first;
}


// ---------------- Drawing ----------------

FolderDrops_H AssetBrowser_T::MakeDrops (const AssetBrowserHost_H& Host)
{
	FolderDrops_H drops;
	drops.Judge = [this, &Host] (const std::vector<assets::SelectionEntry_D>& Dragged, FStringView Folder)
	{
		const bool bCopies = ImGui::GetIO().KeyCtrl;
		const double now = ImGui::GetTime();
		if (now - DropSince > kTargetSeconds || bDropCopies != bCopies || DropFolder != Folder
			|| DropEntries != Dragged)
		{
			Drop = assets::JudgeBrowserDrop(Host.Facts, Dragged, Folder, bCopies);
			DropFolder = FString(Folder);
			DropEntries = Dragged;
			bDropCopies = bCopies;
			DropSince = now;
		}
		return AssetDropOffer_D { Drop.Text, Drop.Refusal };
	};
	drops.Drop = [this, &Host] (FStringView)
	{
		if (Drop.Command)
		{
			Run(std::move(*Drop.Command), Host);
		}
		Drop = {};
		DropSince = -1.0;
	};
	return drops;
}

void AssetBrowser_T::DrawTreePane (const AssetBrowserHost_H& Host, float Height)
{
	const float em = ImGui::GetFontSize();
	const FString here(GetHere());   // what is chosen in a menu goes elsewhere in the middle of the tree
	ImGui::SetNextWindowSizeConstraints(
		ImVec2(8.0f * em, 0.0f), ImVec2(ImGui::GetContentRegionAvail().x * 0.6f, FLT_MAX));
	if (ImGui::BeginChild(
		"##folders", ImVec2(15.0f * em, Height), ImGuiChildFlags_Borders | ImGuiChildFlags_ResizeX,
		ImGuiWindowFlags_HorizontalScrollbar))
	{
		const FolderPaneHost_H pane {
			.Tree = Folders.GetTree(),
			.View = *Host.View,
			.Folder = here,
			.Expanded = Host.State.ExpandedFolders,
			.DescribeReadOnly = [&] (FStringView Folder) { return MakeFolderTargets(Folder, Host).ReadOnly; },
			.IsTouched = [&] (FStringView Folder)
			{
				return Host.Facts.IsTouched && Host.Facts.IsTouched(assets::SAssetId {}, Folder);
			},
			.DrawMenu = [&] (FStringView Folder) { DrawFolderMenu(Folder, Host); },
			.Drops = MakeDrops(Host),
			.NameField = NameField,
		};
		FolderPaneInput_D input = Tree.Draw(pane);
		if (input.Chosen && (*input.Chosen != Search.Folder || !Search.IsPlain()))
		{
			// A walk with the arrow keys is one place to go back to: where it ends.
			if (input.bStep && bWalking)
			{
				SetSearch(assets::MakeBrowserSearch(*Host.View, *input.Chosen, {}), Host, false);
				History.Amend({ Search.Folder, {}, {} });
			}
			else
			{
				GoTo(*input.Chosen, {}, Host);
			}
			bWalking = input.bStep;
		}
		if (input.Named)
		{
			TakeName(*input.Named, Host);
		}
		bWalking = bWalking && Tree.IsPaneFocused();
	}
	ImGui::EndChild();
}

void AssetBrowser_T::DrawAssetPane (const AssetBrowserHost_H& Host, float Height, bool bOnlyList)
{
	if (ImGui::BeginChild("##assets", ImVec2(0.0f, Height), ImGuiChildFlags_Borders))
	{
		const assets::BrowserSearch_D search = Search;   // what is chosen in it goes elsewhere in the middle of it
		// The order that the search names counts before the one of the list.
		const assets::SQueryOrder* const order = GetOwnOrder();
		const FString sortColumn = order != nullptr ? order->Key : Host.State.SortColumn;
		const AssetPaneHost_H pane {
			.View = *Host.View,
			.Mounts = Host.Mounts,
			.Selection = Host.Selection,
			.Search = search,
			.Tree = Folders.GetTree(),
			.TileSize = bOnlyList ? 0.0f : Host.State.TileSize,
			.SortColumn = sortColumn,
			.bSortDescending = order != nullptr ? !order->bAscending : Host.State.bSortDescending,
			.Sources = Host.Sources,
			.VersionControl = Host.VersionControl,
			.IsTouched = Host.Facts.IsTouched,
			.FindPicture = Host.FindPicture,
			.DrawMenu = [&] { DrawAssetMenu(Host); },
			.DrawFolderMenu = [&] { DrawPlaceMenu(Host); },
			.DrawEmpty = [&] { DrawEmpty(Host); },
			.Drops = MakeDrops(Host),
			.NameField = NameField,
			.Seconds = ImGui::GetTime(),
		};
		AssetPaneInput_D input = Pane.Draw(pane);
		if (input.bSorted)
		{
			Host.State.SortColumn = std::move(input.SortColumn);
			Host.State.bSortDescending = input.bSortDescending;
			if (order != nullptr)
			{
				Bar.SetText(RemoveOrder(Search.Text));
				TakeText(Host, false);
			}
		}
		if (input.Named)
		{
			TakeName(*input.Named, Host);
		}
		else if (input.Entered)
		{
			GoTo(*input.Entered, {}, Host);
		}
		else if (input.Opened)
		{
			TryFor(assets::BrowserAction_E::Open, assets::MakeBrowserTargets(Host.Facts, { &*input.Opened, 1u }), Host);
		}
	}
	ImGui::EndChild();
	const ImVec2 min = ImGui::GetItemRectMin();
	const ImVec2 max = ImGui::GetItemRectMax();
	PaneRect = ImVec4(min.x, min.y, max.x, max.y);
}

void AssetBrowser_T::Draw (const AssetBrowserHost_H& Host)
{
	NameField.BeginFrame();
	Start(Host);
	WatchCommands(Host);   // what moves is known before the registry has it elsewhere
	FollowView(Host);
	ShowMade(Host);
	(void)Folders.Update(Host.View, ImGui::GetTime());
	if (GetDraggedAssets() == nullptr && ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows))
	{
		if (ImGui::IsMouseClicked(3))
		{
			GoBack(Host);
		}
		else if (ImGui::IsMouseClicked(4))
		{
			GoForward(Host);
		}
	}

	const float em = ImGui::GetFontSize();
	const float width = ImGui::GetContentRegionAvail().x;
	const bool bNarrow = width < 45.0f * em;
	const bool bOnlyList = width < 25.0f * em;
	bTreeShown = !bNarrow;
	DrawTop(Host, bNarrow);
	const float height = std::max(
		ImGui::GetContentRegionAvail().y - ImGui::GetFrameHeightWithSpacing(), 4.0f * ImGui::GetTextLineHeight());
	if (bNarrow)
	{
		Tree.Skip();
	}
	else
	{
		DrawTreePane(Host, height);
		ImGui::SameLine();
	}
	DrawAssetPane(Host, height, bOnlyList);
	if (Notice.Selected.has_value() && Notice.Selected != Host.Selection.GetRevision())
	{
		Notice = {};   // it was about what was selected, or that nothing was
	}
	DrawStatus(Host, bOnlyList);
	bButtonPressed = WasItemPressedByKey() && !Tree.IsPaneFocused() && !Pane.IsItemFocused();
	NameField.EndFrame();
	NoteFocused(Host);
	RememberFolders(Host);
	LastView = Host.View;
}

std::optional<FString> AssetBrowser_T::FindDropFolder (ImVec2 Point) const
{
	if (const FString* const folder = Pane.FindFolderAt(Point))
	{
		return *folder;
	}
	if (const FString* const folder = Tree.FindFolderAt(Point))
	{
		return *folder;
	}
	const auto isOver = [Point] (const ImVec4& Rect)
	{
		return Point.x >= Rect.x && Point.x < Rect.z && Point.y >= Rect.y && Point.y < Rect.w;
	};
	for (const CrumbRect_D& crumb : Crumbs)
	{
		if (isOver(crumb.Rect))
		{
			return crumb.Folder;
		}
	}
	return isOver(PaneRect) ? std::optional(FString(GetHere())) : std::nullopt;
}
}

#endif
