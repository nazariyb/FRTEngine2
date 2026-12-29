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

#include "SmokeSequence.h"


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
 * (also where a run whose SmokeTestDir is not UTF-8 fails). [Editor] SmokeTestScale=<percent>
 * draws the editor in that scale whatever the monitor's is; without it nothing changes.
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
 * After all of these come the steps of the Content Browser, the dialogs and the closing of the editor (SmokeBrowser.cpp):
 * they wait for what they ask for, not for a frame (SmokeSequence.h). In a project that is only read they look; on a scratch
 * copy they make, import, rename, move, replace, duplicate and delete assets, by commands, by posted keys and with the mouse,
 * and the last of them closes the editor. [Editor] SmokeTestBrowser=1 runs them alone.
 *
 * It also checks the asset registry (read-only in place, the scratch copy's writer with the file edits;
 * its meta lifecycle runs either way, "[smoke] ok the read-only registry runs the meta lifecycle,
 * reporting only" in place): its initial scan was complete before the first world was built
 * ("[smoke] ok registry: <n> records, initial scan <ms> ms"),
 * the Content Browser shows what the registry answers for type:Texture, and the Asset problems
 * panel lists exactly what RunValidation returns over every mount with the panel's options ("[smoke] ok
 * the Asset problems panel lists <n> problem(s) ..."; validate's but for the providers, the lifecycle's),
 * offers the `assets fix --engine` command for a META001 on /Engine and no fix-it it could apply in a
 * read-only process, draws its rows, filters by code, and its "Go to" shows an entry's asset in the
 * Content Browser.
 *
 * And the GPU scene's material table against the material payloads (asset-manager M7 decision 24): at the end of the first
 * rendered Update that followed the world's build, each module reload and the material reload, before any Pump can write
 * a material again (CGpuScene::RequestMaterialEntriesCheck), every material whose GPU entry that Update
 * drew has its slot's ContentVersion and its payload's table row there (CGpuScene::CheckMaterialEntries; an entry that Update did not draw is
 * counted apart as undrawn, not compared), reported the frame after: "[smoke] ok material entries: <n> checked after
 * <what>, <u> undrawn", n the entries compared, a count FRT.bat verify records per template, and u the live
 * entries left out as not drawn (M8 decision 39).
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
 *
 * And the textures (asset-manager M8 decisions 10, 12, 19, 25, 33, 46; piece V8). In every run, once the asset manager is
 * idle after the world's build: the GPU scene's texture claims (CGpuScene::CheckTextureClaims: "[smoke] ok texture claims:
 * <n> checked, 0 stale", n a count FRT.bat verify records per template) and one published texture as the Loaded assets
 * window shows it (its "GpuTextures: published; SRV ..." line); in a read-only run (in place) every published texture read
 * back from the GPU (CGpuTexturePool::ReadBackTight), one "[smoke] texture contents: <mount path> <space> <BLAKE3-160 of its
 * mips' tight bytes>" line each, which verify compares with Core-Test/Assets/Golden/TextureKernel-Demo.txt, then "[smoke] ok
 * texture contents: <n> of <n> published texture(s) read back from the GPU". With [Editor] SmokeTestEdits on a scratch copy
 * of Demo, after the other file edits: a texture a drawn material uses overwritten with another committed image of its size
 * through the copy's asset writer, polled until the pool published its new version ("[smoke] ok texture reloaded: <path>
 * version <a> -> <b>, after <n> frames; ..." with its mean colour moved, the residency as before, one replacement); a
 * material document's albedo switched between two textures ten times, ending as it began, each reloaded, then no stale
 * claim, every texture slot held by its claims' requests alone, as many open requests as before and the texture no longer
 * claimed freed by the manager's eviction walk ("[smoke] ok texture leak: 10 edits, handles <h> -> <h>, resident <a> ... ->
 * <a> ..."); and the budget pressure: Sponza destroyed through the edit world, 601 Updates, the GpuTextures budget lowered
 * below what the soft cache holds (CGpuTexturePool::SetBudgetBytesForTest), the manager's eviction, the budget restored and
 * Sponza back ("[smoke] ok texture budget: evicted <e>, resident <r> MiB <= budget <b> MiB, reloaded <e>; ..."). Two run modes:
 * [Editor] SmokeTestTextures runs the texture checks alone and quits (verify's texture contents from an empty and a warm
 * DDC); [Editor] SmokeTestOwnerRestart, on a scratch copy with SmokeTestEdits (the copy's owner), runs no step and closes
 * through its window once idle (decision 25's owner restart: verify starts the copy so twice).
 *
 * And the models (asset-manager M9a decisions 25, 33, 44, 45, 47, 63; pieces R9b and V9). In every run, once the texture checks
 * are done: the GpuGeometry pool's figures ("[smoke] ok geometry at the first idle: used <u> (cooked <k>, transient <t>), <b>
 * buffers, published <p>, blas built <bb> (cooked <bk>); ...; drawn models <m>": every drawn mesh used, published, in three
 * buffers - once per distinct mesh since M9b's deduplication (decision 19) - and one BLAS per distinct record, shared by the
 * models over one mesh with equal opacity since M9b's C4 (decision 15): on the templates the used meshes), and - read-only runs only - every published mesh read back from the GPU ("[smoke] mesh contents: <model mount path> vb
 * <h> ib <h> rt <h> sec <h> stats <h>", "transient" for a transient), which verify compares with
 * Core-Test/Assets/Golden/MeshKernel-Demo.txt. After each module reload, once the rebuilt world's fourth frame rendered (decision
 * 44's line closed): "[smoke] ok module reload: imports 0, cooked mesh uploads 0, cooked blas builds 0, transient meshes <t>,
 * frames <f>". At the first Play: the play world after its first rendered frame against the edit world - every cloned
 * component's model handle the edit world's, each model's public refs up by its copies, no slot more than at the edit world's
 * first idle but the data the game's BeginPlay loaded for itself, counted apart ("[smoke] ok play shares handles: models <n>,
 * slots +0, game data +<d>"); after each Stop those slots, if any, are held by nothing. In a project with Demo's Duck_mat1.frt
 * the inspector's line above a material document with a base: ("[smoke] ok inspector: Duck_mat1.frt shows 'values not set here come from
 * /Project/Models/Duck/Duck.gltf#material:#default; ...' above its fields"). With [Editor] SmokeTestEdits on a scratch copy of
 * Demo, after the other file edits and before the texture edits: Duck's buffer rewritten with one vertex moved, polled until its
 * mesh's ContentVersion moved and the pool published the replacement ("[smoke] ok model reloaded: Duck version <a> -> <b>, after
 * <n> frames; translated +1, imports +1, replaced +1, blas built +1, cooked mesh uploads +1, the other <k> published meshes
 * untouched ..."), then its bytes written back; and in the texture budget step (M9b decision 14), Sponza's model let go by its
 * entity twice (its id and slot recorded, no handle kept), each time its mesh's GPU use and its BLAS held through the 600
 * undrawn Updates and released after them, the mesh's buffers kept, the model Ready while a load set holds it (Demo's World
 * set) or else Cached: (a) back in its slot, requested by its id, its kept buffers re-used with no upload and its BLAS built
 * again ("[smoke] ok geometry kept: <m> MiB kept at zero use after 600 Updates, re-used on respawn with 0 uploads, its BLAS
 * rebuilt ..."); (b) after the texture budget's eviction, the only kept mesh (checked first) released by the GpuGeometry
 * pool's LRU under a budget one byte below its charge (CGpuGeometryPool::SetBudgetBytesForTest) and nothing else, the budgets
 * restored, and back in its slot, its mesh written again once and read back ("[smoke] geometry budget contents: <model mount
 * path> vb <h> ib <h> rt <h> sec <h> stats <h>", which verify compares with MeshKernel-Demo.txt; "[smoke] ok geometry budget:
 * <m> MiB released by the LRU under a <b> MiB budget, nothing else released, re-uploaded on respawn, model handle kept ...").
 *
 * And the DCC sources (asset-manager M9c, piece V; verification V1, V2, V4, V5): with [Editor] SmokeTestEdits on a scratch copy and
 * [Editor] SmokeTestDcc naming the stage FRT.bat verify wrote below it (Tools/Verify/DccFixtures.py's Smoke.psd, Smoke.kra and
 * Smoke.ora in A and B, its dcc.json, and make_fixtures.py's Smoke.blend and SmokeLib.blend when Blender was found), after the
 * model reload and before the texture edits, one state a frame with the copy's watcher on: the A files written into
 * Content/DccSmoke/, each registered with its importer and a meta ("[smoke] ok dcc registered: <path> as <importer>, meta ..."),
 * loaded by id and read back against dcc.json ("dcc loaded: ...": a texture's mean colour, the model's distinct positions and
 * bounds), saved as B through its application's sequence and updated once the watcher settled ("dcc reloaded: <path> version
 * <a> -> <b>, after <n> frames; ..."), the sequences' temporary and backup names - each on disk - never registered ("dcc
 * excludes: ..."); with the .blend files the library saved as its B ("dcc library: ..."), the model saved back as A with its
 * export killed in flight and retried once ("dcc restart: killed 1, started <a> -> <b>, retries 1; ..."), Blender reconfigured
 * missing and back (three "dcc unavailable: ..." lines), the .blend saves' names checked again ("dcc excludes of the .blend
 * saves: ..."); then the folder deleted ("dcc clean-up: ..."). A failure or a close mid-step undoes the step's changes to the
 * process (the restart's seam, Blender's settings).
 * Without the .blend files: "skip  dcc: the .blend steps: Blender not found (I29)". EditorSmokeTest.cpp's SDccSmoke has the
 * details.
 *
 * All of these run at fixed frames, or are polled from there. A step that waits for something else to happen first belongs in
 * the sequence that follows them (SmokeSequence.h): it starts when the last fixed step ran and nothing is awaited, and the
 * run ends after it.
 */
class CEditorSmokeTest
{
public:
	// What the smoke test searches for in the Content Browser ("[smoke] ok the Content Browser finds <n> asset(s) with ...").
	static constexpr FStringLiteral kBrowserQuery = "type:Texture";

	explicit CEditorSmokeTest (const config::CConfig& Config);
	// Drops the engine memory the steps' file-scope state still holds (a run closed in the middle of a step: the texture budget's
	// destroyed entity and its model request), while the engine runs (CEditor::ShutDown), not at static destruction.
	~CEditorSmokeTest ();
	CEditorSmokeTest (const CEditorSmokeTest&) = delete;
	CEditorSmokeTest& operator= (const CEditorSmokeTest&) = delete;

	// Every frame, after the editor applied its commands.
	void Update (CEditor& Editor, CEngine& Engine);

	// Where captures, the log and the run's own input overrides go.
	const std::filesystem::path& GetOutputDir () const { return OutputDir; }

	// ---- for the steps, wherever they are written ----
	// A line of the log; one that did not pass fails the run.
	void Check (bool bPassed, FStringView What);
	// The whole window into OutputDir, as the frame's end leaves it.
	void Capture (CEngine& Engine, FStringLiteral Name);
	void Log (FStringView Line);
	// The file watcher on or off for the steps that need it ([Assets] Watch is off in scripted runs),
	// on for the roots in or above OnlyUnder only (CFileWatcherService::SetEnabled): a step watches
	// its own files, never the rest of the checkout it runs in, which a developer may be editing.
	void WatchFiles (CEngine& Engine, bool bOn, std::initializer_list<std::filesystem::path> OnlyUnder = {});
	// Everything the watcher has seen happen in Directory's root is told now (CFileWatcherService::Flush).
	void FlushWatcher (CEngine& Engine, const std::filesystem::path& Directory, FStringView What);

private:
	// The registry's initial scan is complete (CEditor::StartUp waited for it); the Content Browser is given a search.
	void CheckAssetRegistry (CEditor& Editor, CEngine& Engine);
	// It shows what the registry answers for that search.
	void CheckContentBrowser (CEditor& Editor, CEngine& Engine);
	// The Asset problems panel lists what RunValidation does with the same options; "Go to" on one entry.
	void CheckProblemsPanel (CEditor& Editor, CEngine& Engine);
	// "Go to" on the entry CheckProblemsPanel picked; then the Content Browser shows it, selected.
	void GoToProblem (CEditor& Editor);
	// The panel drew rows in the frame before the capture.
	void CheckProblemsDrawn (CEditor& Editor);
	void CheckProblemsGoTo (CEditor& Editor, CEngine& Engine);
	void CheckCameraController ();
	// Makes the game module look rebuilt (the editor reloads it on the next frame) and arms the reload's figures (M9a decision 44).
	// bUnsavedEdit: a document the reload must build again is dirty (V19's reload), so its figures may count builds.
	void TouchGameBuild (CEditor& Editor, CEngine& Engine, bool bUnsavedEdit = false);
	// Each frame while armed: once the rebuilt world rendered its fourth frame, what the reload imported, uploaded and drew again.
	void UpdateModuleReloadFigures (CEditor& Editor, CEngine& Engine);
	// M9a decision 45: the edit world read just before the first Play; the play world checked after its first rendered frame.
	void ReadEditWorldForPlay (CEditor& Editor, CEngine& Engine);
	void CheckPlaySharesHandles (CEditor& Editor, CEngine& Engine);
	// M9a decision 63: the inspector over Demo's Duck_mat1.frt (a document with a base:), opened, then its base line checked.
	void OpenBaseMaterial (CEditor& Editor, CEngine& Engine);
	void CheckBaseMaterial (CEditor& Editor, CEngine& Engine);
	void WriteInputOverrides (FStringView Text);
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
	// [Editor] SmokeTestOwnerRestart: once idle, the run closes through its window (asset-manager M8 decision 25).
	void UpdateOwnerRestart (CEngine& Engine);
	// The Content Browser, the dialogs and the closing of the editor, into Sequence (SmokeBrowser.cpp): once the project's
	// providers are known.
	void AddBrowserSteps (CEditor& Editor, CEngine& Engine);
	// The Which-th entity (of the first three) whose name is not ASCII, selected in the Editor
	// panel after checking the UI font has a glyph for each of its characters; Which 0 finds them.
	void SelectNamedEntity (CEditor& Editor, uint32 Which);
	void CaptureNamedEntity (CEngine& Engine, uint32 Which, FStringLiteral Name);

	std::filesystem::path OutputDir;
	uint64 StartFrame = 0u;
	uint32 NextStep = 0u;
	SmokeSequence_T Sequence;   // after the steps at fixed frames; filled when these are over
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
	std::optional<assets::SProblemEntry> GoToEntry;   // the Asset problems panel's "Go to", for CheckProblemsGoTo
	std::vector<int32> NamedEntities;                 // edit world indices, for SelectNamedEntity
	bool bCanReload = false;
	bool bFinished = false;
	// ---- asset-manager M8's run modes ----
	bool bTexturesOnly = false;   // [Editor] SmokeTestTextures: the texture checks alone
	bool bOwnerRestart = false;   // [Editor] SmokeTestOwnerRestart: an owner start closed through its window
	bool bBrowserOnly = false;    // [Editor] SmokeTestBrowser: no steps but those of the Content Browser
	bool bBrowserAdded = false;   // AddBrowserSteps ran
	// ---- asset-manager M9c's DCC step ----
	std::filesystem::path DccStage;   // [Editor] SmokeTestDcc: the scratch copy's DCC stage; empty: no DCC step
	uint32 OwnerIdleFrames = 0u;      // frames the asset manager has been idle in a row
	uint64 OwnerDeadline = 0u;        // platform::ReadTimestamp ticks
	// ---- [Editor] SmokeTestEdits ----
	bool bEditFiles = false;                    // asked for
	bool bCanEditFiles = false;                 // and the files are a scratch copy's
	assets::SAssetId64 EditedMaterialId;        // the edited material (M9a: its payload swaps at a reload, so it is found by id)
	std::filesystem::path EditedMaterialFile;   // its document
	uint32 MaterialVersion = 0u;                // its slot's ContentVersion before the edit
	float EditedRoughness = 0.0f;
	bool bAwaitingMaterialReload = false;   // EditMaterial wrote it; UpdateMaterialReload polls
	uint64 MaterialEditFrame = 0u;          // the engine frame it was written in
	uint64 MaterialDeadline = 0u;           // platform::ReadTimestamp ticks
	// ---- the material entries' check (CGpuScene::CheckMaterialEntries) ----
	FString EntriesCheckAfter;          // what it follows ("the world was built"); empty: none armed
	uint64 EntriesCheckDeadline = 0u;   // platform::ReadTimestamp ticks: no GPU scene Update ran it by then
	// ---- the inspector over materials (M7 decision 26) ----
	assets::SAssetId FloorMaterial;   // Blank's Floor, while the inspector shows it in place
	FString FloorMaterialPath;        // its mount path
	assets::SAssetId BaseMaterial;    // Demo's Duck_mat1.frt, while the inspector shows its base: line in place (M9a)
	FString BaseMaterialPath;

	enum class EInspectorEditStep : uint8
	{
		Idle,
		AwaitTurn,
		AwaitDocument,
		AwaitEdit,
		AwaitUndo,
		AwaitSave,
		Done
	};

	EInspectorEditStep InspectorEditStep = EInspectorEditStep::Idle;
	uint64 InspectorEditDeadline = 0u;         // platform::ReadTimestamp ticks
	uint64 InspectorEditFrame = 0u;            // the engine frame the step's request went out in
	assets::SAssetId64 InspectedMaterialId;    // the inspected material, found by id (its payload swaps at each build)
	assets::SAssetId InspectedMaterialAsset;   // its document's id (the record's)
	FString InspectedMaterialPath;             // its mount path
	std::filesystem::path InspectedMaterialFile;
	FString InspectedMaterialText;                  // the file's bytes before the edit
	float InspectedRoughness[2] = { 0.0f, 0.0f };   // the live roughness before the edit, the edit's
	uint32 InspectedVersion = 0u;                   // the slot's ContentVersion before the step's request
	uint64 InspectedRevision = 0u;                  // the document's revision before the step's request
	std::filesystem::path EditedInclude;
	uint32 IncludePrograms = 0u;   // programs that read EditedInclude
	uint64 HotReloads = 0u;        // the pipeline library's count before the edit

	enum class EMetaStep : uint8
	{
		Idle,
		AwaitProvider,
		AwaitMeta,
		Done
	};

	EMetaStep MetaStep = EMetaStep::Idle;
	uint64 MetaDeadline = 0u;          // platform::ReadTimestamp ticks
	FString MetaProvider;              // /Project's provider ("Git", "None")
	std::filesystem::path AddedFile;   // the metaless PNG
};
}
