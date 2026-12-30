#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "imgui.h"

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Browsing/AssetSelection.h"
#include "Assets/Browsing/AssetTile.h"
#include "Assets/Browsing/BrowserActions.h"
#include "Assets/Browsing/BrowserList.h"
#include "Assets/Browsing/FolderSteps.h"
#include "Assets/Browsing/FolderTrails.h"
#include "Assets/Browsing/FolderTree.h"
#include "Assets/Browsing/NavigationHistory.h"
#include "Assets/Meta/AssetCommands.h"
#include "Containers/String.h"
#include "Containers/StringView.h"
#include "UI/Assets/AssetPane.h"
#include "UI/Assets/FolderPane.h"
#include "UI/Assets/NameField.h"
#include "UI/Assets/QueryBar.h"


/**
 * The Content Browser: the project's folders and what is in them, a search, and everything that is done to files. Dev builds
 * only; in Headless builds, which have no ImGui, nothing here is defined.
 */
#if FRT_WITH_DEV_TOOLS
namespace frt::assets
{
struct AssetCommandOutcome_D;
struct AssetCommandStatus_D;
struct EditorAssetState_D;
struct SDataViewSettings;
}


namespace frt::ui
{
/**
 * What the browser works with, and what it leaves to whoever has it. The functions are called while a call of the browser runs
 * and not after it; one that is not set is not there, and nor is what it is for.
 */
struct AssetBrowserHost_H
{
	std::shared_ptr<const assets::CRegistryView> View;   // not null
	const assets::CMountTable* Mounts = nullptr;
	assets::AssetSelection_T& Selection;
	assets::EditorAssetState_D& State;     // the folder, the size of the tiles, the order, the open folders
	const assets::BrowserFacts_H& Facts;   // of View
	const assets::AssetTileSources_H& Sources;
	const std::vector<assets::SDataViewSettings>& Saved;   // the saved searches
	// ---- the first scan of the project ----
	bool bScanning = false;
	uint64 ScannedCount = 0u;
	uint64 FileCount = 0u;         // 0: it is not known yet how many there are
	bool bFilesChanging = false;   // many files change on the disk, and nothing of it is shown before they are quiet
	FString VersionControl;        // "Git"; empty: the project has none
	// ---- what the commands do (AssetCommands_T): what one made is selected ----
	std::function<assets::AssetCommandStatus_D()> GetCommandStatus;
	std::function<assets::AssetCommandOutcome_D(uint64 Ticket)> GetCommandOutcome;   // Forgotten: never given, too
	// ---- what is done elsewhere ----
	std::function<void(assets::SAssetCommand Command)> Run;            // it may ask something first
	std::function<void(const assets::SelectionEntry_D& Entry)> Open;   // an asset, in the panel that shows it
	// Asks for the files to import into Folder, which TakePickedFiles gets later. Whether it asks.
	std::function<bool(FStringView Folder)> PickFiles;
	std::function<void(FStringView MountPath)> ShowInExplorer;
	std::function<void(FStringView MountPath)> OpenFile;                  // in the program that the system has for it
	std::function<void(const assets::SelectionEntry_D& Entry)> Explain;   // where its settings come from
	std::function<void(const assets::SelectionEntry_D& Entry)> ShowReferences;
	std::function<void()> ReadSaved;                                        // Saved again, whose list is about to be shown
	std::function<FString(const assets::SDataViewSettings& Search)> Save;   // why it could not; empty: it is saved
	// ---- what is drawn ----
	std::function<FString(assets::BrowserAction_E Action)> DescribeKeys;   // "Ctrl+D"; empty: it has none
	std::function<FString(ImGuiDir Arrow)> DescribeArrowKeys;              // the same for the arrows: back, forward, up
	std::function<ImTextureID(const assets::SAssetId& Asset)> FindPicture;
	std::function<bool()> HasCommandLine;   // there is something to say about the commands
	std::function<void(float Width)> DrawCommandLine;
};


// Whether a key pressed something in this frame, up to here: Enter and Space press what has the keyboard, whatever command
// they are bound to as well.
[[nodiscard]] FRT_CORE_API bool WasItemPressedByKey ();


/**
 * A row with the way to the folder, the search and the buttons; the tree of the folders beside what is in the one that is
 * shown; and a line that says what is shown and what the commands do. What is selected is the editor's one selection. A menu
 * and a key act on what is selected in the pane that has the keyboard: the folder of the tree, or those of the selected assets
 * that are shown beside it.
 *
 * Main thread. It fills the rest of the current window.
 */
class FRT_CORE_API AssetBrowser_T
{
public:
	// Ddc and Pool: as CDataView's; the folder tree is made on the pool too.
	AssetBrowser_T (assets::CDerivedDataCache* Ddc, jobs::CWorkerPool* Pool);

	void Draw (const AssetBrowserHost_H& Host);

	// ---- the keys ----
	// To what the pane with the keyboard has selected. What cannot be done is said in the line below.
	void Do (assets::BrowserAction_E Action, const AssetBrowserHost_H& Host);
	void FocusSearch () { Bar.Focus(); }
	void GoBack (const AssetBrowserHost_H& Host);
	void GoForward (const AssetBrowserHost_H& Host);
	void GoToParent (const AssetBrowserHost_H& Host);

	// ---- from elsewhere ----
	// The folder of Entry, or the folder itself when it is one, without a search; what is in it is selected.
	void Show (const assets::SelectionEntry_D& Entry, const AssetBrowserHost_H& Host);
	void GoTo (FStringView Folder, FStringView Text, const AssetBrowserHost_H& Host);
	// Files of the disk that were dropped on Folder: those of a mount are moved, all others imported.
	void TakeFiles (std::span<const std::filesystem::path> Files, FStringView Folder, const AssetBrowserHost_H& Host);
	// The answer to PickFiles, for the folder that it was asked for, wherever that is by now.
	void TakePickedFiles (std::span<const std::filesystem::path> Files, const AssetBrowserHost_H& Host);
	// The folder that takes what is dropped at that point of the screen: that of a tile, a row or a part of the way to the
	// folder, else the one that is shown. nullopt: the point is not over the browser. As it was drawn last.
	[[nodiscard]] std::optional<FString> FindDropFolder (ImVec2 Point) const;

	// ---- what is shown ----
	[[nodiscard]] const assets::BrowserSearch_D& GetSearch () const noexcept { return Search; }
	// The whole search as a query, with its folder: "rust dir:/Project/Models".
	[[nodiscard]] FString GetQuery () const;
	[[nodiscard]] const AssetPane_T& GetPane () const noexcept { return Pane; }
	[[nodiscard]] const FolderPane_T& GetTree () const noexcept { return Tree; }
	[[nodiscard]] const NameField_T& GetNameField () const noexcept { return NameField; }
	// What the line below says beside the commands' own; empty: nothing.
	[[nodiscard]] const FString& GetNotice () const noexcept { return Notice.Text; }

	// Before the registry and the pool go: nothing of it runs on the pool after this.
	void ShutDown ();

private:
	struct Notice_D
	{
		FString Text;
		bool bRefused = false;
		std::optional<assets::SelectionEntry_D> ToShow;   // [Show] goes to it
		double Since = 0.0;
		uint64 LookedAt = ~0ull;   // the serial of the list in which ToShow was looked for last
		uint64 After = 0u;         // of a refusal: the last ticket that was given before it
		// Of a refusal because a command was at work on this entry: when none is any more, the notice goes.
		std::optional<assets::SelectionEntry_D> Waits;
		std::optional<uint64> Selected;   // of a refusal because of what was selected: the selection's revision then
	};


	// A command that anybody gave, from its ticket on until it is seen what it made.
	struct CommandWatch_D
	{
		uint64 Ticket = 0u;
		std::shared_ptr<const assets::CRegistryView> ViewBefore;   // not null
		bool bMovesTaken = false;                                  // into Moves
		bool bEnded = false;
		// ---- of one that ended ----
		double Since = 0.0;
		FString Text;                         // "Created M_Rust."
		std::vector<assets::SAssetId> Made;   // what was not there before
		std::vector<FString> Folders;         // new ones
	};


	// What a command of the browser's own brings to a path, for what comes after it.
	struct AwaitedPath_D
	{
		enum class Kind_E : uint8
		{
			Rules,     // of a folder: the file is opened
			Renamed,   // From has that name now
		};

		FString Path;
		Kind_E Kind = Kind_E::Rules;
		double Since = 0.0;   // as long as any command is at work: now
		assets::SelectionEntry_D From;
	};


	// A folder that a command moves, or an undo, whoever gave it. What names it by its path here follows once, when the
	// registry has it at its new place: after that another folder may get the old name.
	struct FolderMove_D
	{
		assets::FolderStep_D Step;
		uint64 Ticket = 0u;
		std::optional<double> Until;   // the end of the wait for the registry; nullopt: the command has not ended
	};


	struct CrumbRect_D
	{
		FString Folder;
		ImVec4 Rect;
	};


	// ---- where it is ----
	void Start (const AssetBrowserHost_H& Host);
	// Folder, or of one that is gone the nearest above it that is there. Until everything was found none is gone.
	[[nodiscard]] static FStringView FindNearestFolder (FStringView Folder, const AssetBrowserHost_H& Host);
	// bKeepName: a name that is typed there goes on; else it is taken back.
	void SetSearch (
		assets::BrowserSearch_D NewSearch,
		const AssetBrowserHost_H& Host,
		bool bVisit,
		bool bKeepName = false);
	void Go (bool bForward, const AssetBrowserHost_H& Host);
	void TakeText (const AssetBrowserHost_H& Host, bool bStillTyping);
	// The `order:` that stands in the search; null: none does.
	[[nodiscard]] const assets::SQueryOrder* GetOwnOrder ();
	[[nodiscard]] static FString RemoveOrder (FStringView Text);
	void FollowView (const AssetBrowserHost_H& Host);
	// Entries: what is selected; whether a path in it changed.
	bool FollowMoves (const AssetBrowserHost_H& Host, std::vector<assets::SelectionEntry_D>& Entries);
	bool FollowMove (
		const assets::FolderStep_D& Step,
		const AssetBrowserHost_H& Host,
		std::vector<assets::SelectionEntry_D>& Entries);
	// Every folder that is named by its path here, at the end of a frame.
	void RememberFolders (const AssetBrowserHost_H& Host);
	void FollowName (const AssetBrowserHost_H& Host);
	void NoteFocused (const AssetBrowserHost_H& Host);
	// The folder where something is made; empty: there is none.
	[[nodiscard]] FStringView GetHere () const noexcept;
	[[nodiscard]] static FStringLiteral GetActionLabel (assets::BrowserAction_E Action) noexcept;

	// ---- what it does ----
	void Run (assets::SAssetCommand Command, const AssetBrowserHost_H& Host);
	void PickFiles (FStringView Folder, const AssetBrowserHost_H& Host);
	// One that cannot be done is said in the line below instead.
	void TryFor (assets::BrowserAction_E Action, const assets::BrowserTargets_D& For, const AssetBrowserHost_H& Host);
	void DoFor (assets::BrowserAction_E Action, const assets::BrowserTargets_D& For, const AssetBrowserHost_H& Host);
	void OpenNew (const assets::CreateKind_D* Kind, FStringView Type, const AssetBrowserHost_H& Host);
	void TakeName (const NameEdit_D& Named, const AssetBrowserHost_H& Host);
	void WatchCommands (const AssetBrowserHost_H& Host);
	[[nodiscard]] static bool IsThere (const assets::CRegistryView& View, const AwaitedPath_D& Path);
	void ShowMade (const AssetBrowserHost_H& Host);
	// Whether nothing more is to be waited for.
	[[nodiscard]] bool ShowMadeBy (const CommandWatch_D& Watch, const AssetBrowserHost_H& Host);
	// Selects them and scrolls there, or says where they are. Text: what made them, a sentence.
	void SelectMade (std::vector<assets::SelectionEntry_D> Entries, FStringView Text, const AssetBrowserHost_H& Host);
	void Say (FString Text, bool bRefused);
	[[nodiscard]] assets::BrowserTargets_D MakeFolderTargets (FStringView Folder, const AssetBrowserHost_H& Host) const;
	const assets::BrowserTargets_D& GetTargets (const AssetBrowserHost_H& Host);
	const assets::BrowserTargets_D& GetTargetsOf (
		const std::vector<assets::SelectionEntry_D>& Entries,
		const assets::SelectionEntry_D* Focused,
		const AssetBrowserHost_H& Host);

	// ---- how it looks (AssetBrowserMenus.cpp has the menus) ----
	void DrawTop (const AssetBrowserHost_H& Host, bool bNarrow);
	void DrawWay (const AssetBrowserHost_H& Host, float Width);
	void DrawButtons (const AssetBrowserHost_H& Host, bool bIcons);
	void DrawStatus (const AssetBrowserHost_H& Host, bool bOnlyList);
	void DrawEmpty (const AssetBrowserHost_H& Host);
	void DrawTreePane (const AssetBrowserHost_H& Host, float Height);
	void DrawAssetPane (const AssetBrowserHost_H& Host, float Height, bool bOnlyList);
	// The entry of a menu; one that is not for these is not there. Whether it was chosen.
	bool DrawAction (
		assets::BrowserAction_E Action,
		const assets::BrowserTargets_D& For,
		const AssetBrowserHost_H& Host);
	void DrawAssetMenu (const AssetBrowserHost_H& Host);
	void DrawFolderMenu (FStringView Folder, const AssetBrowserHost_H& Host);
	// Of the folder that is shown, beside everything in it.
	void DrawPlaceMenu (const AssetBrowserHost_H& Host);
	// Keeps the folder that the popup was opened in; false: it is gone, and so is the popup.
	bool KeepMenuFolder (const AssetBrowserHost_H& Host);
	void DrawCreateMenu (FStringView Folder, const AssetBrowserHost_H& Host);
	// Behind the buttons that open it, each in a window of its own: files, and a folder.
	void DrawCreatePopup (const AssetBrowserHost_H& Host);
	void DrawTypeMenu (const assets::CreateKind_D& Kind, FStringView Folder, const AssetBrowserHost_H& Host);
	void DrawSavedMenu (const AssetBrowserHost_H& Host);
	void ApplySaved (const assets::SDataViewSettings& Saved, const AssetBrowserHost_H& Host);
	[[nodiscard]] FolderDrops_H MakeDrops (const AssetBrowserHost_H& Host);

	assets::BrowserSearch_D Search;
	assets::NavigationHistory_T History;
	QueryBar_T Bar;
	assets::FolderTreeFeed_T Folders;
	FolderPane_T Tree;
	AssetPane_T Pane;
	NameField_T NameField;
	std::optional<assets::SQueryOrder> Order;   // in OrderText, or in the last one before it that could be read
	FString OrderText;
	bool bStarted = false;
	bool bWasScanning = true;
	bool bTyping = false;                                    // the search field has the keyboard
	bool bWalking = false;                                   // the arrow keys go through the tree
	bool bButtonPressed = false;                             // by a key, in the last frame
	double GoneSince = -1.0;                                 // something selected is not in the view; -1: all is
	std::shared_ptr<const assets::CRegistryView> LastView;   // of the last frame
	uint64 NotedSelection = ~0ull;                           // the revision whose focused entry the history has

	// ---- the way to the folder, typed ----
	std::optional<FString> WayText;
	bool bFocusWay = false;
	FString WayRefusal;
	std::vector<CrumbRect_D> Crumbs;   // of the last frame
	bool bTreeShown = false;           // the window is wide enough
	FolderDropTargets_T CrumbTargets;
	ImVec4 PaneRect;   // of what is beside the tree

	FString PickedFor;   // the folder of the last PickFiles; empty: nothing is asked

	// ---- what the commands do ----
	std::vector<FolderMove_D> Moves;   // that nothing has followed yet, the newest last
	assets::FolderTrails_T Trails;     // what others do to the folders
	std::vector<FString> Trailed;
	std::shared_ptr<const assets::FolderTree_T> TrailedTree;
	uint64 TrailedSelection = ~0ull;
	std::vector<CommandWatch_D> Watched;
	std::vector<AwaitedPath_D> Awaited;
	uint64 LastTicket = 0u;                          // that was seen
	uint64 ToldTicket = 0u;                          // of the command that the status was about
	int DrawnFrame = -2;                             // the last one
	std::vector<assets::SelectionEntry_D> Deleted;   // that are about to go, if nobody refuses it
	assets::SelectionEntry_D AfterDeleted;           // which is selected then
	uint64 DeletedAfter = 0u;                        // the last ticket that was given before that was asked for
	double DeletedSince = 0.0;                       // since when nothing has been asked and no command been at work for it
	bool bDeletedDone = false;                       // a command went well since: the view may hear of it much later
	Notice_D Notice;

	// ---- the targets of the menus and keys, as long as nothing changes ----
	assets::BrowserTargets_D Targets;
	std::vector<assets::SelectionEntry_D> TargetEntries;
	assets::SelectionEntry_D TargetFocused;
	uint64 TargetsRevision = ~0ull;
	double TargetsSince = -1.0;

	// ---- what the open menu was opened for, whatever is selected or shown since ----
	std::vector<assets::SelectionEntry_D> MenuEntries;
	assets::SelectionEntry_D MenuFocused;
	FString MenuFolder;   // of the menu of the empty place, and of the one that creates something

	// ---- the drop under the mouse ----
	assets::BrowserDrop_D Drop;
	FString DropFolder;
	std::vector<assets::SelectionEntry_D> DropEntries;
	bool bDropCopies = false;
	double DropSince = -1.0;

	// ---- the menus' own fields ----
	FString TypeFilter;
	FString SaveName;
	FString SaveRefusal;
};
}
#endif
