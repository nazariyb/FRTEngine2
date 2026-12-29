#pragma once

#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Browsing/AssetSelection.h"
#include "Assets/Browsing/AssetTile.h"
#include "Assets/Meta/AssetCommands.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Containers/String.h"
#include "Containers/StringView.h"


/**
 * What can be done to what is selected in the Content Browser: one answer for its menus, its keys and its drags, and the
 * command that each makes. Without a window. Dev builds only.
 */
#if FRT_WITH_DEV_TOOLS
namespace frt::assets
{
class CMountTable;
class CRegistryView;

// The rows of a table can be renamed, duplicated and deleted from the browser. While not, the menu says where it is done.
inline constexpr bool kbRowCommands = false;
// The import settings of a source file open in the inspector.
inline constexpr bool kbImportSettings = false;

// What the menus and the keys of the browser do, in the order of the menus.
enum class BrowserAction_E : uint8
{
	Open,
	// ---- the folder's own ----
	Create,   // a menu of its own
	Import,
	NewFolder,
	// ---- everything's ----
	Rename,
	Duplicate,
	Delete,
	EditSource,
	OpenFolderRules,
	ShowInExplorer,
	ExpandAll,
	// ---- the asset's ----
	CopyReference,
	CopyCppReference,   // with the GUID
	CopyCppPath,        // the path alone
	FindReferences,
	ShowInReferenceViewer,
	ReplaceReferences,
	RefreshReferences,
	Rebuild,
	RetryBuild,
	RebuildEveryTime,
	ExplainSettings,
	ExtractMaterials,
	EditInSpreadsheet,
	ConfirmRename,
	Count
};


// What the browser knows beside the registry's view. What is not set is not asked.
struct BrowserFacts_H
{
	const CRegistryView& View;
	// The owner root whose files a mount's are, as a number of its own; nullopt: this editor writes nothing there. Not set:
	// everything is of one.
	std::function<std::optional<uint32>(MountId Mount)> FindOwnerRoot;
	// Why this editor writes nothing in the mount of that name, said behind its refusal; empty, or not set: nobody says.
	std::function<FString(FStringView MountName)> WhyReadOnly;
	// Whether a command that waits or runs is about it (AssetCommands_T::IsTouched).
	std::function<bool(const SAssetId& Asset, FStringView MountPath)> IsTouched;
	std::function<bool(const SAssetId& Asset)> HasBuild;
	std::function<AssetBuild_D(const SAssetId& Asset)> FindBuild;
	// Whether the inspector can show it.
	std::function<bool(SRecordId Record)> IsInspectable;
	FStringView EngineHint;          // what lets /Engine be changed here, said behind its refusal; empty: nothing does
	bool bReferenceViewer = false;   // there is one
};


/**
 * The entries that an action is for, looked at once: what a menu asks in every frame may be about a hundred thousand of them.
 * It holds as long as the view, the selection and the commands at work stay as they are.
 */
struct BrowserTargets_D
{
	std::vector<SelectionEntry_D> Entries;   // those that are there
	SelectionEntry_D Focused;                // one of them
	uint32 FolderCount = 0u;
	uint32 FileCount = 0u;
	uint32 PartCount = 0u;   // `mesh:`, `material:` and `image:` entries of a source file
	uint32 RowCount = 0u;
	uint32 ModelCount = 0u;   // models, and parts of one
	bool bBuilds = false;     // one of them has a build
	bool bFailed = false;     // and one of these has failed
	// ---- of the focused one ----
	FString FocusedPath;   // its file's mount path, or the folder's
	SAssetId FocusedFile;
	SRecordId FocusedRecord;
	bool bModel = false;   // it is a model, or a part of one
	bool bCsv = false;     // it is a CSV table, or a row of one
	bool bTable = false;
	uint32 MaterialPartCount = 0u;   // of all: the materials that are selected, or are in a selected model
	// ---- why nothing can be done to them; empty: nothing is in the way ----
	FString Fixed;      // "a mount", "part of Sponza.gltf"
	FString Row;        // "rows are edited in the file for now"
	FString ReadOnly;   // "/Engine is read-only: it belongs to the engine"
	FString Touched;    // a command is at work on it
	FString NoPin;      // of files: why code cannot name one of them by its GUID
};


struct BrowserVerdict_D
{
	bool bShown = false;   // the action is one for these entries
	FString Refusal;       // why it cannot be done now; empty: it can

	[[nodiscard]] bool CanRun () const noexcept { return bShown && Refusal.IsEmpty(); }
	[[nodiscard]] bool operator== (const BrowserVerdict_D&) const = default;
};


// Focused: null, or not one of Entries: the first.
[[nodiscard]] FRT_CORE_API BrowserTargets_D MakeBrowserTargets (
	const BrowserFacts_H& Facts,
	std::span<const SelectionEntry_D> Entries,
	const SelectionEntry_D* Focused = nullptr);
[[nodiscard]] FRT_CORE_API BrowserVerdict_D JudgeBrowserAction (
	const BrowserFacts_H& Facts,
	const BrowserTargets_D& Targets,
	BrowserAction_E Action);
// Why nothing can be made in Folder, which is where the browser is; empty: it can. Empty folder: above all mounts, or several.
[[nodiscard]] FRT_CORE_API FString RefuseBrowserFolder (const BrowserFacts_H& Facts, FStringView Folder);
/**
 * The command of an action that is nothing but a command. nullopt for the others, which the browser does itself (Open, Rename,
 * the copies), and where the action cannot run.
 */
[[nodiscard]] FRT_CORE_API std::optional<SAssetCommand> MakeBrowserCommand (
	const BrowserFacts_H& Facts,
	const BrowserTargets_D& Targets,
	BrowserAction_E Action);


// ---------------- Names ----------------


// The name of a file as it is edited: "T_Rust" and ".png". A folder's has no extension.
struct BrowserName_D
{
	FString Stem;
	FString Extension;

	[[nodiscard]] bool operator== (const BrowserName_D&) const = default;
};


[[nodiscard]] FRT_CORE_API BrowserName_D SplitBrowserName (FStringView MountPath, bool bFolder);
/**
 * The alias of an asset that is found by the name of its file, wherever that lies: "Weapon" of `Weapon:Rifle`. No two of one
 * alias can have one name. Empty: it is found by its path alone.
 */
[[nodiscard]] FRT_CORE_API FString FindNameAlias (const CRegistryView& View, SRecordId Record);
// Of a document that is not there yet.
[[nodiscard]] FRT_CORE_API FString FindNameAlias (FStringView DocumentType, FStringView RowType);
/**
 * Why the file or folder at From cannot be called Name (with its extension) in Folder; empty: it can, or it has that name
 * already. From empty: it is a new one. Alias: FindNameAlias of it.
 */
[[nodiscard]] FRT_CORE_API FString RefuseBrowserName (
	const CRegistryView& View,
	FStringView Folder,
	FStringView Name,
	FStringView From = {},
	bool bFolder = false,
	FStringView Alias = {});
// "M_New.frt", "M_New_1.frt": the first of these that nothing in Folder is called, and nothing of Alias anywhere.
[[nodiscard]] FRT_CORE_API FString FindFreeName (
	const CRegistryView& View,
	FStringView Folder,
	FStringView Stem,
	FStringView Extension,
	FStringView Alias = {});
// A rename is a move within the folder; nullopt: the name is refused, or it is the one it has.
[[nodiscard]] FRT_CORE_API std::optional<SAssetCommand> MakeRenameCommand (
	const CRegistryView& View,
	const SelectionEntry_D& Entry,
	FStringView Name);


// ---------------- What is created ----------------


// An entry of the Create menu.
struct CreateKind_D
{
	FStringLiteral Label;           // "Material"
	FStringLiteral DocumentType;    // the document's `$type`; empty: the type that is asked
	FStringLiteral Stem;            // of the name that is proposed
	bool bPicksDataAsset = false;   // which type is asked first, among FindCreatableTypes
	bool bPicksRow = false;
};


// Material, Data asset..., Data table..., Input action, Input action map.
[[nodiscard]] FRT_CORE_API std::span<const CreateKind_D> GetCreateKinds ();
// The names of the types of which a document (or a table's rows, bRow) can be made now, sorted as they are shown.
[[nodiscard]] FRT_CORE_API std::vector<FString> FindCreatableTypes (bool bRow);
// MountPath: of the new file. RowType: of a data table.
[[nodiscard]] FRT_CORE_API SAssetCommand MakeCreateCommand (
	FStringView MountPath,
	FStringView DocumentType,
	FStringView RowType = {});


// ---------------- What is dragged ----------------


// What letting go would do.
struct BrowserDrop_D
{
	FString Text;                           // "Move 3 assets to /Project/Props"
	FString Refusal;                        // or why it does nothing
	std::optional<SAssetCommand> Command;   // where it is not refused
};


// Dragged assets and folders over Folder (empty: above all mounts). bDuplicate: Ctrl is held.
[[nodiscard]] FRT_CORE_API BrowserDrop_D JudgeBrowserDrop (
	const BrowserFacts_H& Facts,
	std::span<const SelectionEntry_D> Dragged,
	FStringView Folder,
	bool bDuplicate);


// Files of the disk, told apart by where they lie.
struct DroppedAssets_D
{
	std::vector<SelectionEntry_D> Inside;         // of a mount: they are moved or duplicated
	std::vector<std::filesystem::path> Outside;   // these are imported
	uint32 UnknownCount = 0u;                     // in a mount, and no asset
};


// A `.meta` beside its file goes with it and is not counted.
[[nodiscard]] FRT_CORE_API DroppedAssets_D SortDroppedFiles (
	const CRegistryView& View,
	const CMountTable& Mounts,
	std::span<const std::filesystem::path> Files);
[[nodiscard]] FRT_CORE_API SAssetCommand MakeImportCommand (
	std::span<const std::filesystem::path> Files,
	FStringView Folder);


// ---------------- What is copied ----------------

/**
 * The asset as C++ code names it: `FRT_ASSET("<guid>", "/Project/T_Rust.png")`, or with its path alone. Empty: code cannot name
 * it so (a sub-asset, a row, one without an id).
 */
[[nodiscard]] FRT_CORE_API FString MakeCppReference (const CRegistryView& View, const SAssetId& Asset, bool bPathOnly);
// The references of all of them, a line each.
[[nodiscard]] FRT_CORE_API FString MakeReferenceTexts (
	const CRegistryView& View,
	std::span<const SelectionEntry_D> Entries);
}


FRT_DECLARE_ENUM_REFLECTION(
	frt::assets::BrowserAction_E,
	FRT_ENUM_ENTRY(frt::assets::BrowserAction_E, Open),
	FRT_ENUM_ENTRY(frt::assets::BrowserAction_E, Create),
	FRT_ENUM_ENTRY(frt::assets::BrowserAction_E, Import),
	FRT_ENUM_ENTRY(frt::assets::BrowserAction_E, NewFolder),
	FRT_ENUM_ENTRY(frt::assets::BrowserAction_E, Rename),
	FRT_ENUM_ENTRY(frt::assets::BrowserAction_E, Duplicate),
	FRT_ENUM_ENTRY(frt::assets::BrowserAction_E, Delete),
	FRT_ENUM_ENTRY(frt::assets::BrowserAction_E, EditSource),
	FRT_ENUM_ENTRY(frt::assets::BrowserAction_E, OpenFolderRules),
	FRT_ENUM_ENTRY(frt::assets::BrowserAction_E, ShowInExplorer),
	FRT_ENUM_ENTRY(frt::assets::BrowserAction_E, ExpandAll),
	FRT_ENUM_ENTRY(frt::assets::BrowserAction_E, CopyReference),
	FRT_ENUM_ENTRY(frt::assets::BrowserAction_E, CopyCppReference),
	FRT_ENUM_ENTRY(frt::assets::BrowserAction_E, CopyCppPath),
	FRT_ENUM_ENTRY(frt::assets::BrowserAction_E, FindReferences),
	FRT_ENUM_ENTRY(frt::assets::BrowserAction_E, ShowInReferenceViewer),
	FRT_ENUM_ENTRY(frt::assets::BrowserAction_E, ReplaceReferences),
	FRT_ENUM_ENTRY(frt::assets::BrowserAction_E, RefreshReferences),
	FRT_ENUM_ENTRY(frt::assets::BrowserAction_E, Rebuild),
	FRT_ENUM_ENTRY(frt::assets::BrowserAction_E, RetryBuild),
	FRT_ENUM_ENTRY(frt::assets::BrowserAction_E, RebuildEveryTime),
	FRT_ENUM_ENTRY(frt::assets::BrowserAction_E, ExplainSettings),
	FRT_ENUM_ENTRY(frt::assets::BrowserAction_E, ExtractMaterials),
	FRT_ENUM_ENTRY(frt::assets::BrowserAction_E, EditInSpreadsheet),
	FRT_ENUM_ENTRY(frt::assets::BrowserAction_E, ConfirmRename));
#endif
