#pragma once

#include <filesystem>
#include <memory>
#include <optional>
#include <vector>

#include "CoreTypes.h"
#include "Assets/Browsing/AssetSelection.h"
#include "Assets/Browsing/AssetTile.h"
#include "Assets/Browsing/BrowserActions.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Registry/DataView.h"
#include "UI/Assets/AssetBrowser.h"


namespace frt::editor
{
enum class EEditorCommand : uint8;
struct EditorContext_H;


/**
 * The Content Browser: the mounts' folders as a tree, and the folders and assets of the one that is shown as tiles or as a
 * list. A search field finds assets in that folder and below. Files are created, imported, moved, renamed and deleted here.
 *
 * What it shows and does is ui::AssetBrowser_T; the panel gives it the project, the commands and the dialogs.
 */
class ContentBrowserPanel_T
{
public:
	static constexpr const char* kName = "Content Browser";
	// Whether the editor offers the panel: its entry in the View menu, and what leads to it from elsewhere.
	static constexpr bool kbShown = true;

	// Every frame, open or not.
	void Draw (const EditorContext_H& Context);
	// A command given while the panel has the focus (EditorPanels_T::Execute); one that is not the panel's does nothing.
	void Execute (EEditorCommand Command, const EditorContext_H& Context);
	// Whether it had the keyboard's focus when it was last drawn.
	[[nodiscard]] bool HasFocus () const noexcept { return bFocused; }
	// Goes to the folder of Entry, or into it when it is a folder, selects it, and comes to the front.
	void Show (const assets::SelectionEntry_D& Entry);
	// The same for an entry that another panel opens: only while this one is on the screen, and the focus stays there.
	void Follow (const assets::SelectionEntry_D& Entry);
	// The signs of a tile, for every panel that shows one, so that an asset has the same ones everywhere. Needs a registry,
	// and lives no longer than Context.
	[[nodiscard]] assets::AssetTileSources_H MakeTileSources (const EditorContext_H& Context);
	// Before the registry, the build service and the pool go (CEditor::ShutDown): nothing of the panel runs on the pool after it.
	void ShutDown ();

	// ---- for scripted runs ----
	// Goes to Folder with Text as the search, and comes to the front.
	void GoTo (FStringView Folder, FStringView Text);
	// Null before it was drawn for the first time.
	[[nodiscard]] ui::AssetBrowser_T* GetBrowser () noexcept { return Browser.get(); }
	[[nodiscard]] const ui::AssetBrowser_T* GetBrowser () const noexcept { return Browser.get(); }

	bool bOpen = true;

private:
	struct Picked_T;   // the files that the system's dialog gives, on a thread of its own


	struct Going_D
	{
		assets::SelectionEntry_D Entry;
		FString Folder;
		FString Text;
		bool bToEntry = false;
		bool bToFront = true;
	};


	// Calls Use(const ui::AssetBrowserHost_H&) with the editor as the browser sees it, where there is a registry.
	template <typename TUse>
	void WithHost (const EditorContext_H& Context, TUse&& Use);
	[[nodiscard]] assets::AssetBuild_D FindBuild (const EditorContext_H& Context, const assets::SAssetId& Asset);
	[[nodiscard]] FString GetVersionControl (const EditorContext_H& Context) const;

	void TakeDroppedFiles (const EditorContext_H& Context, const ui::AssetBrowserHost_H& Host, bool bVisible);
	void TakePickedFiles (const ui::AssetBrowserHost_H& Host);
	void DrawNotice ();

	[[nodiscard]] bool PickFiles (const EditorContext_H& Context, FStringView Folder);
	void ShowInExplorer (const EditorContext_H& Context, FStringView MountPath);
	void OpenFile (const EditorContext_H& Context, FStringView MountPath);
	void Explain (const EditorContext_H& Context, const assets::SelectionEntry_D& Entry);

	void ReadSaved ();
	[[nodiscard]] FString Save (const EditorContext_H& Context, const assets::SDataViewSettings& Search);

	std::unique_ptr<ui::AssetBrowser_T> Browser;
	std::optional<Going_D> Going;   // until it is drawn next
	bool bFocused = false;
	bool bOnScreen = false;   // as it was last drawn
	bool bFocusSearch = false;

	std::vector<assets::SDataViewSettings> Saved;

	std::shared_ptr<Picked_T> Picked;

	// What the build service says is wrong, asked for a few times a second.
	std::vector<assets::SBuildStepProblem> BuildProblems;   // ordered by OrderOf
	double BuildProblemsSince = -1.0;
	uint64 BuildProblemsAt = 0u;   // how far the build service was then

	// Said where files were dropped that nothing takes.
	FString Notice;
	float NoticeX = 0.0f;
	float NoticeY = 0.0f;
	double NoticeSince = 0.0;
};
}
