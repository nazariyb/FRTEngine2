#pragma once

#include <filesystem>
#include <memory>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Containers/String.h"
#include "Containers/StringView.h"


/**
 * What the editor's asset panels remember of a user in a project: <project>/Local/Editor/AssetEditor.yml. Convenience only: a
 * file that is gone, broken, or full of nonsense costs a user the size of the tiles, never a start of the editor. Dev builds only.
 */
#if FRT_WITH_DEV_TOOLS
namespace frt::jobs
{
class CWorkerPool;
}


namespace frt::assets
{
// How many recent assets are kept for each type of picker.
inline constexpr uint32 kMaxRecentAssets = 20u;


// The assets that a picker of one type picked, the newest first.
struct RecentAssets_D
{
	FString Type;   // the reflected name of the type that the picker asks for; empty: of any type
	std::vector<SAssetId> Assets;

	[[nodiscard]] bool operator== (const RecentAssets_D&) const = default;
};


// A panel, by its name in the View menu.
struct RememberedPanel_D
{
	FString Name;
	bool bOpen = false;

	[[nodiscard]] bool operator== (const RememberedPanel_D&) const = default;
};


// EditorAssetState_D::Folder above all mounts, which has no mount path.
inline constexpr FStringLiteral kAllFolders = "/";


struct EditorAssetState_D
{
	// ---- the browser ----
	FString Folder;          // the mount path of the one that is shown, or kAllFolders; empty: none yet
	float TileSize = 7.0f;   // in units of the font's size (UI/Assets/AssetStyle.h); under kMinTileSize: the list
	FString SortColumn;      // a key of CDataView's columns; empty: by name
	bool bSortDescending = false;
	std::vector<FString> ExpandedFolders;   // mount paths
	// ---- the pickers ----
	std::vector<RecentAssets_D> Recent;   // in the order of the types' names
	// ---- CSV files that are written ----
	char CsvDelimiter = ',';     // ',', ';' or a tab
	char CsvDecimalSign = '.';   // '.' or ','
	bool bCsvForExcel = true;    // with a byte order mark, and in the way that Excel reads here
	// ---- the panels, open and closed, in the order of their names ----
	// One that this editor does not have stays, for the editor that has it.
	std::vector<RememberedPanel_D> Panels;

	[[nodiscard]] bool operator== (const EditorAssetState_D&) const = default;
};


// Asset was picked for a field of Type: it is the first of the recent ones now.
FRT_CORE_API void NoteRecentAsset (EditorAssetState_D& State, FStringView Type, const SAssetId& Asset);
// The recent ones for Type, the newest first; null: none.
[[nodiscard]] FRT_CORE_API const std::vector<SAssetId>* FindRecentAssets (
	const EditorAssetState_D& State,
	FStringView Type);


FRT_CORE_API void NotePanel (EditorAssetState_D& State, FStringView Name, bool bOpen);
// bDefault: for a panel that the state says nothing of, one that is new to this user.
[[nodiscard]] FRT_CORE_API bool IsPanelOpen (const EditorAssetState_D& State, FStringView Name, bool bDefault);


// What a file's text says.
struct EditorAssetStateText_D
{
	EditorAssetState_D State;
	FString Problem;       // what was ignored, in one line: the first such thing and how many there were; empty: nothing
	bool bNewer = false;   // a newer editor wrote it: State has nothing of it
};


// Empty: State has no text, since it names one type twice in Recent.
[[nodiscard]] FRT_CORE_API FString EmitEditorAssetState (const EditorAssetState_D& State);
// What Text leaves out keeps its default, and so does what cannot be read or does not make sense: a folder that is no mount
// path, a tile a kilometre wide.
[[nodiscard]] FRT_CORE_API EditorAssetStateText_D ParseEditorAssetState (FStringView Text);


/**
 * The file. It is written when the state changed, at most every kWriteInterval seconds, on a worker, and once more at the end.
 * One that a newer editor wrote is left alone, and so is one that is there and cannot be read.
 *
 * Main thread only.
 */
class FRT_CORE_API EditorAssetStateFile_T
{
public:
	static constexpr double kWriteInterval = 5.0;

	// Pool: where it is written; null: on the calling thread.
	explicit EditorAssetStateFile_T (jobs::CWorkerPool* InPool = nullptr);
	~EditorAssetStateFile_T ();
	EditorAssetStateFile_T (const EditorAssetStateFile_T&) = delete;
	EditorAssetStateFile_T& operator= (const EditorAssetStateFile_T&) = delete;

	// Reads Path, saying in one line of the log what of it was ignored. Without a call nothing is ever written.
	[[nodiscard]] EditorAssetState_D Load (std::filesystem::path Path);
	// Every frame, with the time in seconds.
	void Update (const EditorAssetState_D& State, double Now);
	// The end: what is not written yet is, before it returns.
	void Flush (const EditorAssetState_D& State);

private:
	struct Writer_T;

	void Write (const EditorAssetState_D& State, bool bNow);

	jobs::CWorkerPool* Pool = nullptr;
	std::shared_ptr<Writer_T> Writer;   // null: nothing is written
	EditorAssetState_D Written;         // as it was given to the last write, or read
	double NextWrite = 0.0;
	uint64 WriteCount = 0u;
};
}
#endif
