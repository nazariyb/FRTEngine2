#pragma once

#include <filesystem>
#include <initializer_list>
#include <vector>

#include "CoreTypes.h"
#include "Containers/String.h"
#include "Containers/StringView.h"
#include "Assets/AssetId.h"
#include "Assets/Meta/ProblemList.h"
#include "Math/Math.h"


namespace frt
{
class CEngine;
}

namespace frt::config
{
class CConfig;
}

namespace frt::graphics
{
struct SMaterial;
}


namespace frt::editor
{
class CEditor;

/**
 * A scripted editor session (-Editor:SmokeTest=1): drives the editor through the same commands
 * the user issues - maximize, fullscreen, play, pause, step, stop - checks the state after each
 * (Stop must leave the edit world exactly as Play found it), presses bound keys through the
 * window's own message queue, rewrites its input overrides to check they are re-read, checks
 * the Unreal camera controller against Unreal's numbers, makes the game module's DLL look
 * rebuilt in edit and in play mode to check the editor reloads it, shows entity names beyond
 * ASCII in the Editor panel after checking the UI font has a glyph for each of their characters,
 * captures the whole window to PNG along the way, and exits with 0 when every check passed (2
 * otherwise). Captures and a log go to [Editor] SmokeTestDir, by default <project>/Local/SmokeTest
 * (also where a run whose SmokeTestDir is not UTF-8 fails).
 *
 * A smoke test is a scripted run, so the file watcher starts disabled ([Assets] Watch=0,
 * Engine/Automation.h); the steps that need it turn it on for themselves and Flush it after they
 * write, so that what they check does not depend on timing: the input overrides, and with
 * [Editor] SmokeTestEdits=1 the steps that edit the project's files, for a scratch copy only (FRT.bat
 * verify makes one with FRT.bat new, and a copy of the shaders it names with [Render] ShaderRoot):
 * one of the project's materials is rewritten and must reload through the asset pipeline - polled each
 * frame until its Version rose, at most DataEditTimeoutSeconds, then its new value shows at the same
 * address ("[smoke] ok <file> reloaded: version <a> -> <b>, roughness <r>, after <n> frames") -, one
 * shader include gets a comment and exactly the programs that include it must be
 * rebuilt, and a metaless PNG is added to Content/ and the lifecycle must create its meta through the
 * copy's VCS provider ("[smoke] ok the lifecycle created SmokeTest<Provider>.png.meta through the
 * <Provider> provider ..."; such a run is the copy's writer, Engine/Automation.h). They refuse, and
 * fail, when the project or the shaders are in the engine checkout.
 *
 * It also checks the asset registry (read-only in place, the scratch copy's writer with the file edits;
 * its meta lifecycle runs either way, "[smoke] ok the read-only registry runs the meta lifecycle,
 * reporting only" in place): its initial scan was complete before the first world was built
 * ("[smoke] ok registry: <n> records, initial scan <ms> ms"),
 * the editor's Assets panel shows what the registry answers for type:Texture, and the Asset problems
 * panel lists exactly what RunValidation returns over every mount with the panel's options ("[smoke] ok
 * the Asset problems panel lists <n> problem(s) ..."; validate's but for the providers, the lifecycle's),
 * offers the `assets fix --engine` command for a META001 on /Engine and no fix-it it could apply in a
 * read-only process, draws its rows, filters by code, and its "Go to" lists an entry's asset in the
 * Assets panel.
 *
 * And the GPU scene's material table against the material bridge (asset-manager M7 decision 24): at the end of the first
 * rendered Update that followed the world's build, each module reload and the material reload, before any Pump can write
 * a material again (CGpuScene::RequestMaterialEntriesCheck), every live bridge material whose GPU entry that Update
 * drew has its entry's Version and table row (CGpuScene::CheckMaterialEntries; an entry that Update did not draw is
 * counted apart as undrawn, not compared), reported the frame after: "[smoke] ok material entries: <n> checked after
 * <what>, <u> undrawn", n the entries compared, a count FRT.bat verify records per template, and u the live bridge
 * materials left out as not drawn (M8 decision 39).
 *
 * And the inspector over materials (asset-manager M7 decision 26; piece V7): in a project with Blank's Floor material (by
 * its meta's GUID) the inspector opens it - read-only in place, editable on a scratch copy - and draws every field of
 * frt.Material, its albedo colour the one the live material holds ("[smoke] ok inspector: Floor.frt (frt.Material)
 * read-only, <n> fields ..."). With [Editor] SmokeTestEdits on a scratch copy, once the scene's inspector edits are done,
 * the inspector edits the roughness of the project's loaded material with the second path (the first is the material the
 * reload step rewrites): the unsaved edit shows in the live material through a transient build while the file is
 * unchanged, Undo restores the live value and leaves the document clean, Redo and Save write the file canonically, apart
 * from what it was in that one key's line - each step polled every frame until the live material shows it, at most
 * DataEditTimeoutSeconds ("[smoke] ok material inspector: ..."), and the material entries checked after the edit.
 */
class CEditorSmokeTest
{
public:
	// What the smoke test asks the Assets panel ("[smoke] ok the Assets panel shows <n> of <m> record(s) of ...").
	static constexpr FStringLiteral AssetsPanelQuery = "type:Texture";

	explicit CEditorSmokeTest (const config::CConfig& Config);

	// Every frame, after the editor applied its commands.
	void Update (CEditor& Editor, CEngine& Engine);

	// Where captures, the log and the run's own input overrides go.
	const std::filesystem::path& GetOutputDir () const { return OutputDir; }

private:
	void Check (bool bPassed, FStringView What);
	// The registry's initial scan is complete (CEditor::StartUp waited for it); the Assets panel is given a query.
	void CheckAssetRegistry (CEditor& Editor, CEngine& Engine);
	// The panel shows what the registry answers for that query.
	void CheckAssetsPanel (CEditor& Editor, CEngine& Engine);
	// The Asset problems panel lists what RunValidation does with the same options; "Go to" on one entry.
	void CheckProblemsPanel (CEditor& Editor, CEngine& Engine);
	// "Go to" on the entry CheckProblemsPanel picked; then the Assets panel ran its query and lists something.
	void GoToProblem (CEditor& Editor);
	// The panel drew rows in the frame before the capture.
	void CheckProblemsDrawn (CEditor& Editor);
	void CheckProblemsGoTo (CEditor& Editor, CEngine& Engine);
	void CheckCameraController ();
	void TouchGameBuild (CEditor& Editor);
	void WriteInputOverrides (FStringView Text);
	// The file watcher on or off for the steps that need it ([Assets] Watch is off in scripted runs),
	// on for the roots in or above OnlyUnder only (CFileWatcherService::SetEnabled): a step watches
	// its own files, never the rest of the checkout it runs in, which a developer may be editing.
	void WatchFiles (CEngine& Engine, bool bOn, std::initializer_list<std::filesystem::path> OnlyUnder = {});
	// Everything the watcher has seen happen in Directory's root is told now (CFileWatcherService::Flush).
	void FlushWatcher (CEngine& Engine, const std::filesystem::path& Directory, FStringView What);
	// [Editor] SmokeTestEdits: checks that the files to edit are a scratch copy's, picks them, watches.
	void BeginFileEdits (CEngine& Engine);
	void EditMaterial (CEngine& Engine);
	// Each frame after EditMaterial until its Version rose (then the value and the address) or the deadline passed.
	void UpdateMaterialReload (CEngine& Engine);
	// The GPU scene's material entries checked (CGpuScene::CheckMaterialEntries) at the end of the next rendered Update and
	// reported the frame after: armed after the world's build, a module reload, the material reload.
	void ArmMaterialEntriesCheck (CEngine& Engine, FStringView After);
	void UpdateMaterialEntriesCheck (CEngine& Engine);
	// The inspector over Blank's Floor material (opened, then checked a few frames later; a project without it skips).
	void OpenFloorMaterial (CEditor& Editor, CEngine& Engine);
	void CheckFloorMaterial (CEditor& Editor, CEngine& Engine);
	// [Editor] SmokeTestEdits: the inspector's edit of a material's roughness, Undo, Redo and Save, one step per frame.
	void BeginMaterialInspectorEdit ();
	void UpdateMaterialInspectorEdit (CEditor& Editor, CEngine& Engine);
	void EditShaderInclude (CEngine& Engine);
	void CheckProgramsRebuilt (CEngine& Engine);
	// A metaless PNG added once /Project's provider is known, then its meta awaited (each frame until done).
	void BeginMetaCreation (CEngine& Engine);
	void UpdateMetaCreation (CEngine& Engine);
	// The Which-th entity (of the first three) whose name is not ASCII, selected in the Editor
	// panel after checking the UI font has a glyph for each of its characters; Which 0 finds them.
	void SelectNamedEntity (CEditor& Editor, uint32 Which);
	void CaptureNamedEntity (CEngine& Engine, uint32 Which, FStringLiteral Name);
	void Capture (CEngine& Engine, FStringLiteral Name);
	void Log (FStringView Line);

	std::filesystem::path OutputDir;
	uint64 StartFrame = 0u;
	uint32 NextStep = 0u;
	uint32 Failures = 0u;
	float LongestFrameMs = 0.0f;
	uint64 EditWorldHash = 0u;
	uint64 PlayWorldHash = 0u;
	uint64 PausedFrames = 0u;
	uint32 InputGeneration = 0u;
	Vector3f CameraStart = Vector3f(0.0f, 0.0f, 0.0f);
	float ReleaseSpeed = 0.0f;
	uint32 GameReloads = 0u;
	uint32 EditEntities = 0u;
	FString GoToQuery;                         // the Asset problems panel's "Go to", for CheckProblemsGoTo
	assets::SProblemEntry GoToEntry;           // its entry
	bool bGoToListsSomething = false;          // its entry has a record, or is a folder
	std::vector<int32> NamedEntities;          // edit world indices, for SelectNamedEntity
	bool bCanReload = false;
	bool bFinished = false;
	// ---- [Editor] SmokeTestEdits ----
	bool bEditFiles = false;                   // asked for
	bool bCanEditFiles = false;                // and the files are a scratch copy's
	const graphics::SMaterial* EditedMaterial = nullptr;   // the material library keeps it alive
	assets::SAssetId64 EditedMaterialId;       // its id in the material bridge, which must keep that address
	uint32 MaterialVersion = 0u;
	float EditedRoughness = 0.0f;
	bool bAwaitingMaterialReload = false;      // EditMaterial wrote it; UpdateMaterialReload polls
	uint64 MaterialEditFrame = 0u;             // the engine frame it was written in
	uint64 MaterialDeadline = 0u;              // platform::ReadTimestamp ticks
	// ---- the material entries' check (CGpuScene::CheckMaterialEntries) ----
	FString EntriesCheckAfter;                 // what it follows ("the world was built"); empty: none armed
	// ---- the inspector over materials (M7 decision 26) ----
	assets::SAssetId FloorMaterial;            // Blank's Floor, while the inspector shows it in place
	FString FloorMaterialPath;                 // its mount path
	enum class EInspectorEditStep : uint8 { Idle, AwaitTurn, AwaitDocument, AwaitEdit, AwaitUndo, AwaitSave, Done };
	EInspectorEditStep InspectorEditStep = EInspectorEditStep::Idle;
	uint64 InspectorEditDeadline = 0u;          // platform::ReadTimestamp ticks
	uint64 InspectorEditFrame = 0u;            // the engine frame the step's request went out in
	const graphics::SMaterial* InspectedMaterial = nullptr;   // the material library keeps it alive
	assets::SAssetId InspectedMaterialAsset;   // its document's id (the record's)
	FString InspectedMaterialPath;             // its mount path
	std::filesystem::path InspectedMaterialFile;
	FString InspectedMaterialText;             // the file's bytes before the edit
	float InspectedRoughness[2] = { 0.0f, 0.0f };   // the live roughness before the edit, the edit's
	uint32 InspectedVersion = 0u;              // the live Version before the step's request
	uint64 InspectedRevision = 0u;             // the document's revision before the step's request
	std::filesystem::path EditedInclude;
	uint32 IncludePrograms = 0u;               // programs that read EditedInclude
	uint64 HotReloads = 0u;                    // the pipeline library's count before the edit
	enum class EMetaStep : uint8 { Idle, AwaitProvider, AwaitMeta, Done };
	EMetaStep MetaStep = EMetaStep::Idle;
	uint64 MetaDeadline = 0u;                  // platform::ReadTimestamp ticks
	FString MetaProvider;                      // /Project's provider ("Git", "None")
	std::filesystem::path AddedFile;           // the metaless PNG
};
}
