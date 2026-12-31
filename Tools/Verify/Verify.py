"""FRT.bat verify: the engine's merge gate, run on a developer's machine.

CI checks only the style, as byte-exact D3D12 captures need a GPU, which hosted runners lack, so the gate is this
script, behind FRT.bat verify (Premake/tools.lua). A milestone branch merges only after it passes. In order:

  1. builds: the engine's solution and the templates' generated again (FRT.bat generate: Premake finds
     source files by glob, so a solution older than the sources would build without the new ones), then
     the engine in Debug and Development (FRT.bat build), and the templates' game modules in both (--quick:
     in Development only, which the golden dumps load: Blank's documents are of its own types). The
     engine's build includes FrozenTemplate-Blank and FrozenTemplate-Demo (FROZEN_TEMPLATES): the templates'
     game code as it was at the previous game module ABI (Core-Test/FrozenTemplates/v10), built as games
     against today's headers, so game code of the last ABI that stops compiling fails the build step, which
     checks that both were built (their Release, monolithic executables, with --nightly). Then, for step 6's
     headless host, the engine and HEADLESS_TEMPLATE in Development-Headless;
  2. Core-Test in Debug and Development, each also listing its tests once, whether or not a test failed, against
     REGISTRY_GATE_TESTS (every pattern must name an enabled test) and NIGHTLY_REGISTRY_FILTER (every pattern must
     name a test, a DISABLED_ one too; M9a), a listing that fails named once; in full mode also Development's GPU
     tests (M8 decision 40: GPU_TESTS_FILTER with FRT_GPU_TESTS=1, under the GpuRun.py lock the caller holds), which
     must all run and pass - none skipped, as many run as are listed - or, with none compiled, print "0 GPU tests
     (none compiled)";
  3. the lints: Tools/Lint/CheckStrings.py, Tools/Lint/CheckPipeline.py (the builder contract, over the
     files the build listed in Local/Build/PipelineSources.txt, with design 7.7's rule 2 since M8, and since M9a the
     model pipeline's files by name before a row lists them, ThirdParty/assimp/ exempt as a tree) and its
     self-test (Tools/Lint/CheckPipelineTest.py), Tools/Lint/CheckPlatform.py when it exists, and its self-test
     (Tools/Lint/CheckPlatformTest.py), the C++ style (Tools/Lint/Style.py, Docs/CodeStyle.md): every file laid out, the
     names that HEAD has and main does not, and its self-test (Tools/Lint/StyleTest.py), the unit tests of
     RelativePerf.py and of this script's own checks
     (Tools/Verify/VerifyTest.py: the docs' placeholders, the gate list, the steps --steps selects,
     --steps through FRT.bat),
     line endings: every file .gitattributes makes LF is LF in the index and in the working tree, every
     -text file is checked out as committed (FRT.bat check-line-endings: the rules FRT.bat setup applies, in
     Premake/tools.lua only), and the builder source guard: no builder's sources changed without a new
     version GUID (FRT.bat check-builders, BUILD003);
  4. AssetTool through FRT.bat assets: newguid --json exits with 0, and its standard output is JSON objects,
     one per line, and nothing else; -Project= names the project, and arguments reach AssetTool unchanged;
     every asset registry verb with --json over Templates/Demo, read-only (scan --ci, status, query, refs,
     referencers, explain, list-rules, dump registry); the registry's golden dumps: dump registry --text --ci
     of the engine (/Engine) and of each template (/Project) in place, on a tree git says is unchanged there,
     equal to Core-Test/Assets/Golden/Registry-*.txt and clean of PATH001-003, RULE001-002 and errors (Core-Test
     compares the same files over temp copies); and every verb of FRT.bat assets help --json and every code of
     Core/Source/Assets/AssetDiagnosticCodes.h is named in Docs/Assets.md, which holds no [[ placeholder left for a
     later fill-in (M9a); the engine's committed schema artifacts
     (design 6.6, 6.8): assets schemas --check --engine (Schemas/frt.schema.json is what the code writes) and
     assets schema-lock --engine without --update (Schemas/Core.types.lock.yml holds, no TYPE002, and lists every
     Core type); in full mode also validate --ci of the engine (--engine) and of each template, in place, with
     the template's game module built and loaded: clean (no error, no warning), no MIG002 or REF007 at all (M7's
     migrations leave no legacy material and no legacy path reference), and no "game module not loaded" info, which
     would mean its documents and schema lock went unchecked; and each template's frt.Material records (assets query
     type:frt.Material) are its COOK_MATERIALS, every one a .frt document, and its frt.Texture records its COOK_TEXTURES
     (M8), the count printed;
  5. the editor's smoke test (-Editor:SmokeTest=1) over Templates/Demo and Templates/Blank, in place, in
     Debug and Development, which also checks the asset registry's initial scan and the editor's Content Browser
     (its "[smoke] ok registry:" line; in Demo the browser finds textures) and that its Asset problems panel lists
     what validate does over every mount, with the lifecycle's providers ("[smoke] ok the Asset problems panel lists"),
     and that its Data Browser lists what the registry answers for type:frt.Texture with a Width column
     (SMOKE_DATA_BROWSER_LINE; in Demo some textures), and what each run shows of the asset runtime
     (check_smoke_assets: the fonts, the template's data and its materials loaded, none failed, no synchronous load, as
     many assets resident after each module reload as before, none leaked at exit, and the GPU scene's material entries
     equal to the material payloads after the world's build and each module reload, MATERIAL_ENTRIES of them, each line
     with its undrawn count (M8 decision 39); over Blank, its data's checks, DATA_SMOKE_CHECKS: resident once
     the edit world is built, Play, Stop, Play leaving every slot as it
     was, its payloads released at exit, the inspector showing its scene read-only, and its Floor material read-only
     with every field of frt.Material, MATERIAL_FIELDS, its colour the live material's: M7 decision 26); every in-place
     run's "[assets] builds:" line appends no BuildState record (M7 decision 31); M8 (piece V8): the log names the
     template's game module (check_module), no run logs MIG002, the GpuTextures pool's exit line has TEMPLATE_TEXTURES
     claimed and published, failed 0, issue-order breaks 0, the smoke test's texture checks once the loads are idle
     (check_smoke_textures: the GPU scene's claims, TEXTURE_CLAIMS of them, 0 stale; the Loaded assets window's view of a
     published texture; every published texture read back from the GPU equal to its line of TEXTURE_GOLDENS,
     TEMPLATE_TEXTURES of them), and each in-place run over the run's shared DDC builds from it as its state says
     (check_builds_from: the first run of a template builds its materials, data and textures and decodes their images,
     every later one is warm - 0 run, 0 images decoded, its loads all DDC or state hits); M9a (piece V9): the idle line's models
     and meshes (TEMPLATE_MODELS, TEMPLATE_MESHES), the GpuGeometry pool's exit line exact for a world built once and again at
     each module reload (check_geometry_line), each "[module] reload:" line with no import, no cooked mesh uploaded or given a
     BLAS again and the world's transients drawn again (check_module_reload_figures) and the smoke test's own reading of it, the
     smoke test's geometry at the first idle (check_smoke_geometry), every published mesh read back from the GPU equal to
     MESH_GOLDEN (check_smoke_meshes, MESH_CONTENTS), the play world sharing the edit world's model handles with no slot more
     but the data the game's BeginPlay loads (check_play_shares_handles) and the inspector's base: line over a material document with one (check_inspector_base);
     last the Content Browser: a folder, a search and two pickers are drawn, an asset is picked and opened, and no file of
     the project is new, gone or written (check_browser_look); then,
     in each configuration,
     TEXTURE_CONTENTS_TEMPLATE's texture contents read back from an empty and a warm DDC of their own (the smoke test's
     texture checks alone, -Editor:SmokeTestTextures=1: texture_contents), so both configurations see both; then its
     steps that edit files, on a scratch copy of Templates/Demo made with
     FRT.bat new and a copy of the shaders (Gate.smoke_scratch): a material rewritten must reload (polled until its
     Version rose: "reloaded: version <a> -> <b>, ..., after <n> frames", then its material entries checked again) and a
     shader include edited must rebuild exactly the programs that include it, through the file watcher, a
     table whose $rowType is not registered (Content/SmokeTable.frt) must be listed by the Data Browser's rows
     table:SmokeTable (the third of SCRATCH_EDIT_CHECKS), and a
     metaless PNG added must get its meta from the editor's lifecycle through the copy's Git provider, both files
     left untracked; the inspector edits another material's roughness (M7 decision 26): the unsaved edit shows in the
     live material through a transient build, Undo restores it, Redo and Save write the file canonically, and the
     Git run's git diff of it shows that one key's line (check_material_save_diff); M8 (piece V8): a texture a drawn
     material uses is overwritten with another committed image of its size and reloads (decision 19), a material's
     albedo is switched between two textures ten times with no handle or residency leaked (decision 12), and an entity's
     textures are evicted under a lowered budget and loaded again (decision 33; SCRATCH_TEXTURE_CHECKS); M9a (piece V9): Duck's
     buffer rewritten with one vertex moved reloads its mesh (translated, imported, replaced and given a BLAS once more, no
     other mesh touched) and the budget step's entity, its model let go by id, keeps its mesh's buffers at zero use through
     600 undrawn Updates (its BLAS released, nothing else) and re-uses them on its return with no upload, then, destroyed
     again, has them released by the GpuGeometry pool's LRU under a budget one byte below the pool's charge and written
     again on its return, read back equal to MESH_GOLDEN (M9b decision 14; SCRATCH_MODEL_CHECKS); last the Content Browser's
     steps (SCRATCH_BROWSER_CHECKS): files made, imported, renamed, moved, replaced, copied and undone by commands whose
     dialogs get their answers beforehand, the problems it lists, a rename, a drag and an asset opened by posted keys and
     mouse messages alone, and the closing of the editor, stopped by a save that is refused and then, as the end of the
     run, over an unsaved document that is discarded; then, with the
     copy's .git deleted and nothing rebuilt, the same run once more through None, which renames, moves, replaces and
     copies; then, its BuildState.log deleted, the
     copy is started twice as its owner, each closed through its window once idle (-Editor:SmokeTestOwnerRestart=1): the
     first appends an entry for every step it serves, and the second builds nothing, decodes no image and finds every
     texture through the main thread's fast path (owner_restart, M8 decision 25), neither translating or importing a scene
     (M9a); the Content Browser's steps alone in BROWSER_CONFIG, on a copy of their own (smoke_browser);
     then the same file edits on scratch copies of Templates/Blank (DATA_SMOKE_TEMPLATE, Gate.smoke_scratch_data;
     M6 verification V19, V20), through Git and then through None, each on a fresh copy, which also edit Blank's
     scene in the inspector (DATA_SCRATCH_CHECKS: the unsaved edit in its payload, across a module reload, Undo,
     Redo and Save), play, stop and play again, and exit with its payloads released. M9c (piece V): before the Demo copy's
     runs verify writes its DCC stage (dcc_stage: Tools/Verify/DccFixtures.py's Smoke.psd, Smoke.kra and Smoke.ora, A and
     B, and dcc.json; where `assets status --json` finds Blender, make_fixtures.py's Smoke.blend, SmokeLib.blend and
     Determinism.blend in one headless run - a Blender that Steam is updating fails the step instead (check_steam_blender) -
     and where it finds none, BLENDER_SKIP_NOTICE), which the Git run's
     smoke saves into Content/DccSmoke through each application's sequence ([Editor] SmokeTestDcc; SCRATCH_DCC_CHECKS:
     registered, loaded, reloaded after the watcher settled, no record for the saves' temporary names, the library save,
     the restart mid-export, Blender reconfigured missing and back, the clean-up); then AssetTool on that copy with Blender
     forced missing (V2: ImporterUnavailable with IMP010, never built, never dropped) and `assets build
     --determinism-check` of its .blend files with a private DDC (V3: one of the two outcomes), and a scratch copy of Blank
     with DCC sources cooked and packaged (step 7). Every in-place smoke and launcher module reload logs its asset stage's
     tools line, and every template AssetTool summary (scan, validate, the nightly's determinism check and cook --verify)
     its tools counters: located 0, started 0 (a template has no .blend);
  6. automation captures of Templates/Demo through the launcher, in Debug and in Development: one raster,
     compared byte for byte with its baseline, which holds on a quiet GPU only (RASTER_NEEDS_QUIET_GPU), and one
     path traced, compared by relative RMSE and taken again when it is beyond the tolerance
     (PATH_TRACED_TOLERANCE, PATH_TRACED_ATTEMPTS). Demo's raster capture is
     taken once more in Development at -Assets:BlasBuildsPerFrame=1 (BLAS_DEFERRED_CAPTURE, M9b) and must equal
     that run's default capture byte for byte at the same frame, its geometry line reading deferred 8 and blas
     built as at the default - the end state once every BLAS has landed, as a capture waits for idle (the frames
     while a BLAS waits are Core-Test's GpuSceneKeyTest's); every other run's geometry line reads deferred 0, the
     default capture it is compared with included. Every process of the run shares one derived-data cache,
     emptied at the start: the first editor start compiles the shaders,
     the second start of each configuration must compile none (its "[shader] cache:" line says so), and
     the captures, taken from the warm cache, must still match (step 5's scratch copy is not counted: debug
     information names the shader root, a copy there, so it compiles its own). Then the captures from an
     empty and a warm DDC (design 16.1 item 3, M6 verification V24), in each configuration: Demo's two
     captures and Blank's raster capture again (EMPTY_DDC_CAPTURES), each first from a DDC of its own, new
     and empty (the shaders compile, the fonts and Blank's data build), then from that DDC warm (nothing
     compiles), every raster pair byte-identical, Demo's captures equal to its baselines as above and
     Blank's (no baselines in Debug and Development) to each other, with no load failed and Blank's two data
     documents loaded, the empty DDC's "[assets] builds:" line running at least the template's materials, data and
     textures and decoding their images, and the warm one's none, its loads all DDC or state hits (M7 decision 31, M8
     decision 20); a raster pair that differs fails with both runs' seconds and which of the configuration's other
     captures each equals (mismatch_note); and after Demo's raster pair in Development the largest texture values of the
     pair's own DDC are zero-filled and the warm capture taken again: the same image, those textures built again (M8 decision
     2's fix A end to end, damaged_warm_ddc). The captures step's in-place runs load the template's textures in
     deterministic mode (no claim-order break) and build from the shared DDC as its state says (check_builds_from).
     Every in-place capture run is read-only: its builds line appends no BuildState record. Then the
     launcher's module reload with data (V21): each of RELOAD_TEMPLATES' game module
     reloaded at a frame ([Automation] ReloadGameModuleAtFrame), as a newer build would be, with as many
     assets resident after it as before and nothing built, and since M9a (decision 44) no import, no cooked mesh uploaded or
     given a BLAS again, the world's transient meshes drawn again (TEMPLATE_DRAWN_TRANSIENT_MESHES) and the line closed after the rebuilt
     world's fourth frame, the run's exit geometry line exact for a world built twice. And the headless host (V12): HEADLESS_TEMPLATE's
     launcher in Development-Headless loads its data from the DDC with no D3D12 device;
  7. the Release package baseline: FRT.bat package of both templates into a short scratch directory (each
     package must hold the fonts' licenses, FONT_LICENSES; the cook's time per template goes into the
     timings, M6 decision 47), the same two captures of each packaged game, against the Release baselines,
     and the packaged smoke run (V23): each package runs with automation from its cooked registry and loose
     chunks (source=loose), with no load failed, the engine's four fonts read (raw 4), Blank's two data
     documents and Demo's five input documents too (TEMPLATE_PLAY_DATA), each template's cooked materials
     (TEMPLATE_MATERIALS), no synchronous load, and at exit Blank's payloads released and none leaked, and (M8) its textures from their cooked chunks (TEMPLATE_TEXTURES); each
     package's cook converted M8's BASE count plus its textures (BASE_COOKED, COOK_TEXTURES) and, M9a, its models and
     meshes (COOK_MODELS, COOK_MESHES), the package holds no material source (no .frtmat.yml, no .frt of type
     frt.Material), no older input file (.frtinput*), no source image under its Content/ and no model source (MODEL_SOURCE_EXTENSIONS: no .gltf, .glb or
     .bin buffer; check_package_models; each cooked mesh's chunks today's bytes, MESH_GOLDEN's vb, ib and rt, read by
     assets dump chunk), and its chunk files - one per converted asset at its loose path, none besides - texture bytes and
     size are printed (check_package_textures); each packaged run's GpuGeometry exit line shows imports 0 and, with a
     renderer, the template's cooked meshes used (check_packaged_geometry: packaged Release runs no Assimp); and what the
     game can ask of each package (cooked_queries): the cook's report lists the types COOKED_TYPES names, assets dump types
     --cooked lists the same with the report's counts, and assets query --cooked in the project and query --cooked-registry
     over the package's AssetRegistry.bin
     give the same answers, to a query of each of those types (exactly the report's assets), to COOKED_QUERIES (names, a
     primary name, a primary type's assets, orders, limits) and to REFUSED_COOKED_QUERIES (COOK004 in both);
  8. after the mode's last editor or game run, 'captures with SyncLoadPolicy=Fail', which starts nothing: every such run,
     from steps 5-7 and the nightly, has SYNC_LOAD_ARGUMENTS on its command line (-Assets:SyncLoadPolicy=Fail: a
     synchronous load outside a loading phase is the error LOAD002) and must have left, checked by its own step
     (check_sync_loads), the asset stage's teardown line "[assets] sync loads: gameplay 0, phases <n> in <ms> ms (<names>)"
     with BuildWorld among the names - and BeginPlay where the Launcher or a package plays a game that loads data there -
     and no LOAD002. Each step names the runs it must make, so one that never started fails this step too. The argument is
     no part of a capture's recipe: no image depends on it;
  9. git status --porcelain is empty at the end: nothing it ran changed a tracked file.
Every editor and game run of steps 5-7 also checks the asset stage's start-up line (CAssetStage, M6 piece K6): the
hosts read through DirectStorage (piece D6b; before its backend, DIRECT_STORAGE_BACKEND, was in the tree, through
the blocking backend that stood in for it, and the step's detail says "D6 not merged"), for the Win64 target of the
build, from the DDC in place and from the loose cook in a package; and a host with a renderer handed it the GPU
device ("[assets] gpu device: attached"), a headless one none.
Steps that later milestones bring print "skipped (<why>)". It ends with a summary table and the timings a
commit message reports (the hosts' "[assets] initial scan:" lines among them: the scan and how long
BuildWorld waited for it and for the records' computed tags - a Debug or Development host must print it before its first BuildWorld - and their
"[world] BuildWorld:" and "[module] reload:" times, and since M8 each capture's and editor run's time to idle, from its
first frame's end to its "[assets] idle at frame" line), and exits with 1 when any step failed. --nightly also checks
that builds and cooks repeat (design 13.5): assets build --determinism-check over each template (each step built
twice, bypassing the DDC, the outputs compared byte for byte: no BUILD002), Demo's raster captures from the warm DDC
with -Ddc:Verify=100 (every DDC hit, shader or asset, built again and compared: no BUILD002; the build service's "[assets]
ddc verify:" line checked at least the template's materials, textures and, M9a, its Model and Mesh steps) against their baselines, assets cook --verify of
each template for both Win64 targets (two cooks from empty DDCs, byte-identical, the first's chunks read back against
its DDC values: exactly BASE_COOKED, COOK_MODELS and COOK_MESHES assets, and COOK_TEXTURES more for Win64-D3D12, so Demo's Win64-Headless cook proves a
headless target converts no texture; each cook translated and imported each glTF record once, COOK_MODELS; and, M9a, a
template with meshes cooked once more for Win64-Headless and read as a package: no texture chunk, each mesh's vb and ib
MESH_GOLDEN's and no RtVertices chunk, check_headless_cook), the determinism check once more over each template's
textures alone and, M9a, its meshes alone (their counts printed), and HEADLESS_TEMPLATE packaged in
Release-Headless (no Agility SDK, no shader compiler, no Engine/Content/Shaders, no texture chunk) running and answering
queries as step 7's packages do, its fonts left unread; and design 8.6's, 8.7's and 5.10's figures (M6 verification V13,
DESIGN_TARGET_TESTS): the warm-DDC load of 10k small data assets through the blocking backend and through DirectStorage (with each load's peak /
resident ratio), the 10k cooked-registry mount and the Content Browser at 100k records, in Development's Core-Test, printed against their design targets
and failing only when a test fails, is skipped or is no longer listed (the figures that count are taken alone,
pinned). Then it builds Release
(the frozen templates' monolithic executables with it) and runs its
Core-Test.exe over the asset system's benchmark suites (NIGHTLY_REGISTRY_FILTER, each of whose patterns must name a
test), the DISABLED_ 100k/1M/100k + 500k ones and the D7 YAML gate included, compared with a reference build of main
on this machine (Development's Core-Test step judges the 10k suites by its regression guards, and REGISTRY_GATE_TESTS
must exist and be enabled there).

The nightly's benchmark step is relative (Tools/Verify/RelativePerf.py, whose unit tests every mode runs): the same
tests on the tree under test and on main's merge-base (main's first parent on main; --perf-ref overrides), built in a
reusable worktree under Local/PerfRef, each test a process of its own, interleaved and pinned to one CPU set, several
rounds; a figure fails only when the tip is slower beyond a noise-aware threshold that extra rounds confirm. Design
5.11's figures are design targets for the reference PC: printed met / MISSED, failing nothing. FRT_PERF_STRICT=1 holds
them in a manual run: one Release test alone, pinned (start /affinity 0xFFFF Core-Test.exe --gtest_filter=<test>).
A branch that is knowingly slower in a figure goes through with --perf-accept=<pattern>[,...]: that figure's SLOWER
verdict becomes "accepted", which the step's summary counts with its ratio, naming any pattern that matched no
confirmed SLOWER figure as unused (a slower? or reported figure does not count; it fails nothing); the accepted figures
belong in the merge message.

    python -I Tools/Verify/Verify.py [--quick | --nightly] [--record-baselines] [--baselines=<dir>]
                                     [--pt-tolerance=<rmse>] [--visible] [--steps=<pattern>[,<pattern>...]]
    python -I Tools/Verify/Verify.py --update-goldens
    python -I Tools/Verify/Verify.py --nightly [--perf-ref=<commit>] [--perf-cpus=<set>]
                                     [--perf-accept=<pattern>[,<pattern>...]]

  --quick             build Development, run its Core-Test, the lints and AssetTool: the pre-commit subset
  --nightly           everything, and the long checks (placeholders until they exist)
  --record-baselines  record the captures as the baselines instead of comparing with them; a baseline is
                      kept only when two recordings agree, byte for byte for raster, and a configuration's
                      baselines replace its old ones only when every one of its captures recorded
  --baselines=<dir>   where the baselines are (default <engine>/Local/Verify/Baselines): Debug/ and
                      Development/ for the in-place captures, Release/ for the packaged games'
  --pt-tolerance=<x>  the relative RMSE a path-traced capture may differ by (default 1e-4)
  --visible           show the engine's windows (-Automation:Visible=1 on every editor and game run), to watch
                      the smoke tests and the captures; they still never take the focus. Nothing else changes
  --steps=<p>         run only the mode's steps whose names these fnmatch patterns match (case-sensitive; comma-
                      separated, or the option given again), besides the generates, the builds and git status, which
                      always run; the others print "left out", and a pattern that names no step of the mode, run or
                      skipped, fails the run (M9a: FAILED --steps '<p>'). For a change to some steps: run them, not the
                      whole gate (a step that needs a package a left-out step makes prints "not run", never using an
                      older one; an in-place run after a scratch copy's, the headless host's or a package's run over the
                      shared DDC, with no in-place run of its template before them, takes what it finds there as
                      unknown; 'captures with SyncLoadPolicy=Fail' judges the runs of the steps named beside it, and
                      fails when they make none).
                      Not with --record-baselines (it would record some captures and delete the others' baselines) or
                      --update-goldens. FRT.bat verify forwards it as --steps=<p> (Premake takes an option's value
                      only after '='), every one given (M9a decision 56)
  --update-goldens    write the registry's golden dumps again (Core-Test/Assets/Golden) from FRT.bat assets
                      dump registry, show what changed, and run nothing else: for a commit that changes content
  --perf-ref=<commit> the nightly's benchmark reference instead of the merge-base with main (RelativePerf.py)
  --perf-cpus=<set>   its CPU set: auto (default: the cores of the largest L3), all, 0xFFFF or 0-15
  --perf-accept=<p>   figures the branch is knowingly slower in, let through as "accepted": fnmatch patterns
                      (case-sensitive) on a figure's name or <Suite>.<Test>.<Figure>, the test with or without
                      its DISABLED_ prefix, comma-separated or the option given again (RelativePerf.py)

Baselines belong to a machine: a capture depends on the GPU, its driver and the display's scaling, which
sets the window's size. Baseline.ini beside them says what took them, and a comparison with baselines
from another GPU or another recipe fails as such. What a run writes - logs, captures, the smoke tests'
output, and a user-data directory (FRT_USER_DATA_DIR) of its own, new and empty, for every process it
starts, so that no step sees what an earlier one left there, except the derived-data cache they share on
purpose (FRT_DDC_DIR, Last/DDC; the captures from an empty DDC each make one of their own under Last/EmptyDdc,
deleted once its pair passed) - goes to <engine>/Local/Verify/Last, emptied first; packages go to
%TEMP%/frtv-<hash of the engine path>, the scratch copy to %TEMP%/frts-<the same hash> (short paths: MSBuild
fails on paths beyond MAX_PATH), deleted once its step passed.

The gate runs while someone works at the machine, so its editor and game runs stay out of their way. Each is
a scripted run, whose window the engine opens on no monitor and never activates (Engine/Automation.h;
--visible puts it on the screen, still unactivated), and each starts with SW_SHOWNOACTIVATE in its
STARTUPINFO and without the "working in background" cursor (engine_startup). Neither the position nor the
focus enters a capture: the window keeps the primary monitor's DPI, hence its size. A watched run's
-Automation:Visible=1 is not part of the recipe. Nor does a run ever wait at a dialog: a scripted run that
crashes ends at once with exit code 3, and its step says it crashed, with the lines saying how (ended).

The captures pin what would otherwise depend on the machine's state or on wall-clock time: the render
mode, a windowed window, and manual exposure. Auto exposure adapts by measured frame times, and the
raster preview's TAA history keeps a trace of every frame's exposure, so with auto exposure a raster
capture repeats only while every run has the same frame times - not on a busy machine. So no capture
covers auto exposure yet, which every run's summary says (see CAPTURE_ARGUMENTS).

Standard library only.
"""
import argparse
import array
import datetime
import difflib
import fnmatch
import hashlib
import importlib.util
import json
import math
import os
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
BINARIES = ROOT / 'Binaries' / 'Win64'
FRT = ROOT / 'FRT.bat'
# What FRT.bat runs, for a check that must start Premake without a batch file in between.
PREMAKE = ROOT / 'ThirdParty' / 'premake-5.0.0-beta2-windows' / 'premake5.exe'
TEMPLATES = ('Demo', 'Blank')
CAPTURED_IN_PLACE = ('Demo',)
# The scratch copy's template, its name (FRT.bat new) and the configuration its smoke steps run in: one is
# enough for steps that test the file watcher, and Development compiles the copy's shaders fastest.
SCRATCH_TEMPLATE = 'Demo'
SCRATCH_NAME = 'Scratch'
SCRATCH_CONFIG = 'Development'
# The configuration whose editor takes the Content Browser's steps alone, on a scratch copy of its own (Gate.smoke_browser):
# SCRATCH_CONFIG's takes them at the end of its whole smoke run.
BROWSER_CONFIG = 'Debug'
# The template whose data the editor's smoke test checks (Editor/Source/EditorSmokeTest.cpp, M6 piece L6: Blank's scene and
# its shapes' table): in place, and with the inspector's edits on scratch copies of its own (verification V19, V20, V22).
DATA_SMOKE_TEMPLATE = 'Blank'
CAPTURE_CONFIGS = ('Debug', 'Development')
# M6 verification V24 (design 16.1 item 3): (template, capture kinds) taken in place from an empty DDC and again from that
# DDC warm, in each of CAPTURE_CONFIGS. Demo's are also compared with its baselines (CAPTURED_IN_PLACE); Blank, whose
# world is built from its two data documents, has none in Debug and Development, and its pair is compared with itself.
EMPTY_DDC_CAPTURES = (('Demo', ('Raster', 'PathTraced')), ('Blank', ('Raster',)))
# The templates the launcher's module reload (V21) runs: Blank, whose world is built from its data (Content/Data, M6 decision
# 42: a data asset and a table), and since M9a Demo too (decision 44: its cooked models' meshes neither uploaded nor given a
# BLAS again, its transients drawn again); and the template the headless host (V12) loads, Blank's data.
RELOAD_TEMPLATES = ('Blank', 'Demo')
HEADLESS_TEMPLATE = 'Blank'
HEADLESS_CONFIG = 'Development-Headless'
# The data assets and tables each template's world loads, by the end of BuildWorld (M6 decision 42: Blank's scene and its
# shapes' table; Demo builds its world in code), which an editor run must report loaded ("[assets] idle at frame ... (data
# <n>, ..."): the editor's first idle comes before any Play.
TEMPLATE_DATA = {'Demo': 0, 'Blank': 2}
# The same once the game's BeginPlay ran too, which every run of a game must report: the launcher plays before its first
# frame, in place, headless and packaged. Demo 5: the input map its BeginPlay preloads by FRT_ASSET (IAM_Editor, an
# frt.InputActionMap document) and the four actions the map names, its hard references. Blank's game loads nothing more. An
# editor run that plays (the smoke test) builds them too, after its idle line. VerifyTest derives these three from the game
# modules and Registry-<T>.txt.
TEMPLATE_PLAY_DATA = {'Demo': 5, 'Blank': 2}
# Of the latter, the ones of the game module's own types, which the module's barrier releases with the old code: what the exit
# line counts ("[assets] exit: released <n> game payloads"). Blank's two; Demo's five are the engine's types.
TEMPLATE_GAME_PAYLOADS = {'Demo': 0, 'Blank': 2}
# The materials each template's world loads (frt.Material assets, every one inside a
# loading phase), which its game runs must report loaded ("[assets] idle at frame ... material <n>), ..., sync loads 0").
# M9a (piece R9b, re-derived after C9's content commit 2ce29430, with the switch and I9's cook merged): Demo's
# 34 are the 4 standalone documents DemoGame.cpp preloads by FRT_ASSET (floor,
# pillar, cube, light) and the 30 owned documents its three models import as their SubAssets.Remap targets (Sponza 26,
# Duck 2, Skull 2: every material of the three import tables), loaded through each model's hard closure where the deleted
# _mat<N> loop requested them before. The material: sub-assets they replace are never loaded (each is a document's base:,
# built only as an upstream, TEMPLATE_UPSTREAM_STEPS); the default material FromMesh gives a mesh made without one is not
# in the count (MATERIAL_ENTRIES counts it). Blank's 3 are its shapes' materials (Floor, Shape, Light; piece R9c, decision
# 43): a Blank.ShapeRow (version 2) names its material by a soft reference
# (TSoftAssetRef: a table row holds no hard one, REF009), so BuildWorld, once the scene's wait has loaded the table,
# preloads the materials of the rows it spawns into the world's load set, in spawn order and without repeats, and waits
# again inside its loading phase (BlankGame.cpp:62-75); its four rows name three (Cube and Sphere both Shape). Seen as
# "material 34" and "material 3" in every run R9b made at 226f9484: the in-place smokes and texture-contents runs (Debug,
# Development, empty and warm DDC), the capture A/Bs, the launcher module reloads and the packaged smoke runs; and
# "material 3" in every Blank run R9c made at 0747a149 (V9's steps merged): the in-place smokes (Debug, Development), the
# scratch-copy smokes, the empty- and warm-DDC captures, the launcher module reloads, the headless load and the packaged
# smoke run.
TEMPLATE_MATERIALS = {'Demo': 34, 'Blank': 3}
# M8 (decisions 10, 31; piece R8b): the textures each template's world claims through its materials (the GPU scene's claims,
# frt.Texture assets), which its game and editor runs with a renderer must report loaded ("[assets] idle at frame ...
# texture <t>), ..."): every distinct texture its drawn materials use - Demo 73 (C8's dry run: 73 used, 28 Srgb), Blank
# none (its materials have no image), measured by R8b's in-place runs. A host without a renderer (headless) claims none.
TEMPLATE_TEXTURES = {'Demo': 73, 'Blank': 0}
# The GPU scene's material entries the editor's smoke test checks (CGpuScene::CheckMaterialEntries, M7 decision 24: "[smoke]
# ok material entries: <n> checked after ..."): the material entries the checked Update drew (the review's F6; the rest count
# as Undrawn), after the world's build, each module reload and (on a scratch copy) the material reload. Each template draws
# all of its materials. M9a (decision 33, piece R9b): the entries are keyed by the material's slot and transients are checked
# too (M7 decision 46's skip went with the bridge), so Demo's count gains the one transient material a drawn model holds - the
# Sphere's default material (DemoGame.cpp's FromMesh without a material; the portal quad's default is never drawn) - which
# TEXTURE_CLAIMS already counted: 35 = its 34 material assets + 1, as R9b's in-place smoke of Demo showed after the world's
# build and both module reloads (2026-12-04, the tip's G1 and G2 merged). Blank's three shapes each name a material asset.
# C9's content changes neither: the 30 documents are the same assets, reached as Remap targets (TEMPLATE_MATERIALS), and
# each model still holds as many materials as Assimp's list. Seen again after merging C9 and I9 (226f9484): 35 and 3 after
# the world's build and both module reloads in the in-place smokes, Debug and Development, and 35 after the scratch copy's
# material reload and inspector edit.
MATERIAL_ENTRIES = {'Demo': 35, 'Blank': 3}
# M9a (decisions 18, 44; piece R9b): the glTF models each template's world loads (Demo's Skull, Duck and Sponza,
# DemoGame.cpp's FRT_ASSET constants; Blank none), which a run from a DDC without them translates and imports exactly once
# each ("[assets] builds: ... <t> translated, <im> imports") and a warm run never.
TEMPLATE_GLTF_MODELS = {'Demo': 3, 'Blank': 0}
# M9a (decisions 9, 16, 21; piece R9b): the Model and Mesh steps each template's world requests from the build service once
# models are assets, derived from its game module and content, never recorded from a run. Each glTF model its world loads
# (TEMPLATE_GLTF_MODELS) is the Model step of its record, and the model's hard closure holds that record's one Mesh step,
# the flattened mesh:#flat (decision 9; the glTF-native mesh: entries build nothing): Demo 3 + 3 (DemoGame.cpp preloads
# SkullModel, DuckModel and SponzaModel), Blank none (BlankGame.cpp loads no model). The closure requests no material: step
# of the model's own: every material of the three import tables (Assimp's order, decision 21: Sponza #0-#24 and #default,
# Duck blinn3-fx and #default, Skull defaultMat and #default) is a SubAssets.Remap target in its meta since C9's content
# commit (2ce29430), so the model imports the document, one of TEMPLATE_MATERIALS, and the replaced material's own edge
# is gone (Registry-Demo.txt: Sponza 27 Hard edges, Duck 3, Skull 3, i.e. 3 meshes and 30 documents). The transient meshes,
# models and default materials FromMesh registers (decision 34: Demo's Floor, Pillar, Mirror, Cube, Sphere, Light 1 and
# Ceiling, the portal quad) are no build-service steps.
TEMPLATE_MODEL_STEPS = {'Demo': 6, 'Blank': 0}
# M9a (decisions 25, 34, 44; piece V9): the transient models each template's world draws, one per SRenderModel::FromMesh call
# its BuildWorld makes, derived from its game module and content, never recorded from a run: Demo 7 - the ECS Floor
# (DemoGame.cpp:65, GenerateGrid), Pillar (:71), Mirror (:80), Cube (:88), Sphere (:97, no material: the transient default
# material), Light 1 (:117) and Ceiling (:137, BuildFromScript); Blank 4, one per BlankShapes.frt row (Cube, Floor, Light,
# Sphere: BlankGame.cpp:97). M9b (decisions 19, 22; piece DT): RegisterTransient shares the slot of an identical registration
# still held, but no two of these calls name the same mesh and the same material (Demo's Sphere and Light 1 share a mesh and
# differ in material), so each is a model slot of its own: the idle line's models (TEMPLATE_MODELS). Their BLASes follow the
# meshes, not these, since M9b's C4 (decision 15: one record per mesh and opacity, and Sphere and Light 1 are both opaque, so
# they share one). Demo's portal quad (graphics::BuildPortalMeshes at BuildWorld since M9b's C1, decision 23; a FromMesh
# with no material, so it shares the Sphere's default material) is a transient too, but hidden
# (Options.bShowPortalMeshes false): no GPU use, no buffer, no BLAS, so it is not among them. Each is drawn from frame 1,
# once per build of the world (a module reload's world registers them again: M9a decision 44, M9b decision 21).
TEMPLATE_DRAWN_TRANSIENTS = {'Demo': 7, 'Blank': 4}
# M9b (decisions 19-22; piece DT): the distinct transient meshes those models draw, derived from the same sources, never
# recorded: one mesh slot, so one GPU use and one buffer set, per distinct generator call, since a FromMesh whose streams and
# sections equal a mesh still held shares its slot (RegisterTransient's deduplication, confirmed byte for byte) - Demo 6, its
# Sphere (:97) and Light 1 (:117) both GenerateSphere(.3f, 30u, 30u), the other five calls distinct; Blank 4, its four rows'
# meshes all distinct (a unit cube, a 12x12 grid, spheres of radius 0.2 and 0.6). The geometry line's "transient" count once
# per build of the world and "released" once per module reload (a rebuilt world registers its transients in new slots, Pump or
# no Pump between: decision 21), its "[module] reload:" line's "transient meshes", and the smoke test's first-idle
# "transient" with its buffers; and, since M9b's C4, the transient BLAS records (decision 15: every template mesh is drawn
# with one opacity, so one record each).
TEMPLATE_DRAWN_TRANSIENT_MESHES = {'Demo': 6, 'Blank': 4}
# M9a (decision 44; piece V9): the models and the meshes the idle line counts ("[assets] idle at frame ... model <o>, mesh
# <s>), ..."), transients' slots included: the cooked glTF models the world loads (TEMPLATE_GLTF_MODELS, each one frt.Model and
# its one frt.Mesh, mesh:#flat), the drawn transients (TEMPLATE_DRAWN_TRANSIENTS models naming TEMPLATE_DRAWN_TRANSIENT_MESHES
# meshes since M9b's deduplication, decision 22) and the portal quad's model and mesh where the world has a portal: models Demo
# 3 + 7 + 1 = 11, Blank 0 + 4 = 4; meshes Demo 3 + 6 + 1 = 10, Blank 0 + 4 = 4. M9b (decision 23; piece PQ): the quad is
# counted because it is registered at BuildWorld - graphics::BuildPortalMeshes, which every host with a renderer (the editor's
# BuildEditWorld, the Launcher's buildGame, a module reload's too) calls inside the "BuildWorld" loading phase, right after
# the game's BuildWorld - and the idle line comes from the second Pump after BuildWorld on (CAssetStage::NoteWorldBuilt);
# extraction registers nothing (decision 25). M9a registered it in frame 1's extraction, also before the idle line, so no
# count moved. A headless host builds no quad, and the only headless template run is Blank's, which has no portal. Seen as
# "model 11, mesh 11" and "model 4, mesh 4" in R9b's in-place, capture, launcher, headless and packaged runs (M9a stage 4),
# and in PQ's in-place smokes; since DT, "model 11, mesh 10" for Demo.
TEMPLATE_PORTAL_QUADS = {'Demo': 1, 'Blank': 0}
TEMPLATE_MODELS = {name: TEMPLATE_GLTF_MODELS[name] + TEMPLATE_DRAWN_TRANSIENTS[name] + TEMPLATE_PORTAL_QUADS[name] for name in TEMPLATES}
TEMPLATE_MESHES = {name: TEMPLATE_GLTF_MODELS[name] + TEMPLATE_DRAWN_TRANSIENT_MESHES[name] + TEMPLATE_PORTAL_QUADS[name] for name in TEMPLATES}
# M9a (decisions 24, 30; piece V9): a drawn mesh's GPU buffers - its RT vertices, raster vertices and indices
# (CGpuGeometryPool's ops, S1-57: today's three buffers in today's order) - one set per mesh slot, which M9b's deduplication
# makes one per distinct mesh (decision 22). So a template's first idle has GEOMETRY_BUFFERS_PER_MESH x (TEMPLATE_GLTF_MODELS
# + TEMPLATE_DRAWN_TRANSIENT_MESHES) buffers (Demo 27, Blank 12), and one BLAS build per BLAS record (M9b's C4, decision 15: a
# record per mesh, published version and per-section opacity, shared by the models that draw one mesh with equal opacity;
# every template mesh is drawn with one opacity, so one per drawn mesh: Demo 9, cooked 3 - Sphere and Light 1 share one -
# and Blank 4), which the smoke test prints once the first idle came ("[smoke] ok geometry at the first idle: ...").
GEOMETRY_BUFFERS_PER_MESH = 3
# M9a decision 47 (piece V9): the meshes a read-only smoke run of each template reads back from the GPU ("[smoke] mesh contents:
# <model mount path> vb <h> ib <h> rt <h> sec <h> stats <h>", "transient" in the path's place for a transient), each compared
# with its line of MESH_GOLDEN (Core-Test/Assets/Golden/MeshKernel-Demo.txt, recorded from the pre-M9a runtime, K9a): the cooked
# meshes the world draws by their model's mount path (Demo's three FRT_ASSET models, DemoGame.cpp:32-34; Blank none), and the
# drawn transient meshes by their five hashes, one golden "transient <generator call>" line each, one per mesh slot the pool
# published (TEMPLATE_DRAWN_TRANSIENT_MESHES: since M9b's deduplication Demo's Sphere and Light 1 are one GenerateSphere(0.3,30,30)
# mesh, so one line; Demo's unit cube and Blank's Cube one golden line, S1-35). The hidden portal quad publishes nothing and has
# no line.
MESH_GOLDEN = 'MeshKernel-Demo.txt'
MESH_CONTENTS = {
    'Demo': (('/Project/Models/Duck/Duck.gltf', '/Project/Models/Skull/scene.gltf', '/Project/Models/Sponza/Sponza.gltf'),
             ('GenerateGrid(10,10,16,16)', 'GenerateCube((0.65,1.8,0.65),1)', 'GenerateQuad(3,3)', 'GenerateCube((1,1,1),1)',
              'GenerateSphere(0.3,30,30)', 'BuildFromScript(Rect:AddBase:(0,0):(5.1,3);Rect:Cut:(-1.5,0):(0.5,0.8))')),
    'Blank': ((), ('GenerateCube((1,1,1),1)', 'GenerateGrid(12,12,16,16)', 'GenerateSphere(0.2,24,24)', 'GenerateSphere(0.6,32,32)')),
}
# M7 (decisions 11, 35; piece V7): the materials each template's cook converts - every frt.Material record of its Content/,
# all `.frt` documents once its content is migrated (Demo has one more than its world loads) - which validate's step counts.
# BASE_COOKED holds them since M8's BASE cooked them.
COOK_MATERIALS = {'Demo': 35, 'Blank': 3}
# M8 (decisions 29, 30; piece V8): the frt.Texture records of each template's Content/ - every image, Demo's 79 of
# Core-Test/Assets/Golden/TextureKernel-Demo.txt, not only the TEMPLATE_TEXTURES its world claims - which validate's step
# counts (assets query type:frt.Texture) and a cook for a target with a renderer (Win64-D3D12) converts on top of
# BASE_COOKED. A headless target cooks none (the Texture builder needs an RHI: the cook lists each as excluded).
COOK_TEXTURES = {'Demo': 79, 'Blank': 0}
# What FRT.bat package's cook converted at M8's BASE (7b323d2, the asset-manager-m7 tip: materials cooked, textures still
# raw files): the "cooked <n> asset(s) for <target>" line, per template and cook target, from a BASE run (7b323d2's
# AssetTool-Development-Default.exe -Run=Cook -Target=<target> --loose, as FRT.bat package runs it, over copies of 7b323d2's
# templates with a private DDC, 2026-12-01: Demo 4 fonts and 35 materials, Blank 4 fonts, 2 data documents and 3 materials,
# for both targets). A package's cook must convert exactly this plus COOK_TEXTURES for a target with a renderer: its
# textures, no image left beside them (decision 37: a count seen, not only the absence of a failure). M7's BASE (0b338aa)
# cooked 4 and 6. M9a (K9's merge): Demo's cook also converts its 36 model materials (the material: sub-assets of its glTFs,
# which the Material builder builds from each model's intermediate): 75 for both targets, from one FRT.bat package of a
# copy of Demo at K9's merge with a private DDC (cooked 154 for Win64-D3D12: 75 and the 79 textures) and that copy's
# Win64-Headless cook (cooked 75, 79 excluded). Blank has no model. Since Demo's input map and its four actions are documents
# (TEMPLATE_PLAY_DATA), the cook converts those five data assets too, where it converted no input file before: 80 for both
# targets, from FRT.bat assets cook of both templates for both targets (Demo cooked 171 for Win64-D3D12: 80, the 79 textures,
# 6 models and 6 meshes; and 92 for Win64-Headless; Blank 9 for both, as before).
BASE_COOKED = {('Demo', 'Win64-D3D12'): 80, ('Blank', 'Win64-D3D12'): 9, ('Demo', 'Win64-Headless'): 80, ('Blank', 'Win64-Headless'): 9}
# M9a (decision 38; piece R9b, after I9's merge): the models and meshes each template's cook converts on top of BASE_COOKED,
# for both targets (no RHI needed): every frt.Model record of its Content/ is Cooked, and the generic sub-asset cook converts
# its mesh:#flat (decision 9; the glTF-native mesh: entries and the image: entries have no build), so two per glTF record -
# Demo's six (Cube, Duck, Fox, Lantern, Skull's scene and Sponza: AllIncluded cooks the three its world never loads too -
# Cube, Fox and Lantern; DemoGame.cpp preloads Duck, Skull and Sponza), Blank
# none. From R9b's FRT.bat package of both templates after merging I9 (3da4494c), each from a private empty DDC: Demo cooked
# 166 for Win64-D3D12 (75 + 79 textures + 6 frt.Model + 6 frt.Mesh in its CookReport.json) and 87 for Win64-Headless
# (75 + 12, 79 textures excluded), Blank 9 for both. V9 split the figure into its two halves, each derived from the
# templates' glTF records (VerifyTest.PackagedModels re-derives them from Registry-<T>.txt): COOK_MODELS, every cook=Auto
# frt.Model record, and COOK_MESHES, each one's mesh:#flat. A cook from an empty DDC also translates and imports each glTF
# record exactly once (I9's cook summary, "translated <t>, imports <i>"): COOK_MODELS of each.
COOK_MODELS = {'Demo': 6, 'Blank': 0}
COOK_MESHES = {'Demo': 6, 'Blank': 0}
# A cooked mesh's chunks in a package (M9a decision 20; MeshTypes.h, dump chunk's "mesh stream" lines): 0 the Header, 1 its
# Vertices, 2 its Indices and, for a target with an RHI, 3 its RtVertices; each chunk's raw BLAKE3-160 is the mesh-contents
# hash MESH_GOLDEN calls vb, ib and rt.
MESH_STREAM_CHUNKS = (('vb', 1), ('ib', 2), ('rt', 3))
# Decision 38: what a package never holds once models are cooked - a model's source (.gltf, .glb) or its companion buffers
# (.bin), which CookedSources.txt lists and the packager drops - anywhere in it, except the cooked registry the cook writes
# as Content/AssetRegistry.bin (Assets/Catalog/CookedRegistry.h's CookedRegistryFileName).
MODEL_SOURCE_EXTENSIONS = ('.gltf', '.glb', '.bin')
COOKED_REGISTRY_FILE = Path('Content') / 'AssetRegistry.bin'
# The types each package ships, by template and cook target: what the cook's report must list and cooked_queries asks one query of
# each about. A list of its own, not the report's, or a type that stopped shipping would only be a query less.
COOKED_TYPES = {
    ('Demo', 'Win64-D3D12'): ('frt.InputAction', 'frt.InputActionMap', 'frt.Material', 'frt.Mesh', 'frt.Model', 'frt.Raw', 'frt.Texture'),
    ('Blank', 'Win64-D3D12'): ('Blank.SceneData', 'frt.DataTable', 'frt.Material', 'frt.Raw'),
    ('Blank', 'Win64-Headless'): ('Blank.SceneData', 'frt.DataTable', 'frt.Material', 'frt.Raw'),
}
# What cooked_queries asks of each template, in the project and of its package, beside one query per cooked type: the first
# letters of names, a primary asset by its name, a primary type's assets in the order of their names, and an order with a
# limit, over one type and over all. Each must find something.
COOKED_QUERIES = {
    'Demo': ('$Name:Sponza_ order:$Name', '$PrimaryName=IAM_Editor', 'type:frt.InputActionMap order:$PrimaryName',
             'type:frt.Material order:$Name desc limit:5', 'order:$Name limit:7'),
    'Blank': ('$Name:Sha order:$Name', '$PrimaryName=BlankShapes', 'type:frt.DataTable order:$PrimaryName',
              'type:frt.Material order:$Name desc limit:2', 'order:$Name limit:7'),
}
# And what a package cannot answer, so that neither may (COOK004): an editor scope, and a field no cook rule or type lists as
# a cooked tag.
REFUSED_COOKED_QUERIES = ('dir:/Project', 'type:frt.Material roughness>0.5')
# The cook targets that convert textures (the ones whose games have a renderer: Assets/Targets.inl).
TEXTURE_COOK_TARGETS = ('Win64-D3D12',)
# The image files a package never holds once textures are cooked (M8 decision 29): no source image under its Content/.
IMAGE_EXTENSIONS = ('.png', '.jpg', '.jpeg', '.tga', '.bmp')
# The files .frt documents replaced (materials, input maps and actions), by the end of a path, whatever follows their extension
# (a copy put aside as IA_Move.frtinputaction.old is no input either, and would ship raw): no template has one, and no
# package holds one.
LEGACY_DOCUMENT = re.compile(r'\.(?:frtmat\.yml|frtinput)[^/\\]*$', re.IGNORECASE)
# M8 decisions 10 and 46 (piece V8): the editor's smoke test checks the GPU scene's texture claims once the asset manager is
# idle ("[smoke] ok texture claims: <n> checked, 0 stale"): n, the drawn material entries whose claims it compared, per
# template, measured by V8's in-place runs, Debug and Development: every material entry of the world (MATERIAL_ENTRIES) and
# the ones of materials no bridge holds - Demo's 34 and its Sphere's default material (a mesh made without one), Blank's 3.
# M9a (piece R9b): claims are made by id from the material payloads, transients' included (decision 32), so the count is
# MATERIAL_ENTRIES' again: Demo's 34 material assets and the Sphere's transient default material, Blank's 3; C9's content
# (the same 30 documents, reached as Remap targets) leaves the count where it was. Seen after merging C9 and I9
# (226f9484): "texture claims: 35 checked, 0 stale" in Demo's in-place smokes and texture-contents runs, Debug and
# Development, empty and warm DDC, and "3 checked, 0 stale" in Blank's.
TEXTURE_CLAIMS = {'Demo': 35, 'Blank': 3}
# Decision 46: the golden each template's read-back textures are compared with ("[smoke] texture contents: <mount path>
# <space> <BLAKE3-160>", one line per published texture, each the golden line of that path and space), in GOLDEN_DIR. Blank
# publishes none.
TEXTURE_GOLDENS = {'Demo': 'TextureKernel-Demo.txt'}
# The textures a scratch copy's texture edits claim beyond TEMPLATE_TEXTURES (EditorSmokeTest.cpp): the leak edits' texture B,
# Demo's Fox Texture.png, which no drawn material uses; the pool's exit line counts it among the distinct textures claimed and
# published. (The reload replaces a texture, which counts in "replaced", and the budget pressure brings back the same ones.)
SCRATCH_TEXTURE_EDITS = {'Demo': 1}
# Decision 33 (b) (piece V8): the textures a scratch copy's budget-pressure step must see evicted and loaded again - the ones only
# the destroyed entity's materials claim (Demo's Sponza: 69 of its 73, the drawn materials keeping the other 4), measured by V8's
# runs; the smoke works the set out by decision 10's rule before the destroy, and this count, a count seen, makes a smoke whose
# expectation went wrong with the release fail too ("[smoke] ok texture budget: evicted <e>, ..., reloaded <e>").
SCRATCH_BUDGET_EVICTED = {'Demo': 69}
# M9c (piece V; the brief's V section, decisions 37, 38, 41, 42, 54): the DCC sources on the scratch copy. Verify writes the
# stage below the copy (DCC_STAGE): Tools/Verify/DccFixtures.py's Smoke.psd, Smoke.kra and Smoke.ora in A and B and their
# dcc.json, and, when `assets status --json` finds Blender, Tools/Blender/Tests/make_fixtures.py's .blend files below
# DCC_BLEND_DIR in one Blender run; the copy's Git smoke run reads it through [Editor] SmokeTestDcc (EditorSmokeTest.h's
# SDccSmoke), which saves each file into Content/DCC_CONTENT through its application's sequence and takes it out again. The
# AssetTool steps after it - without Blender (V2) and the determinism check (V3) - work on the same copy, and the package
# step on a copy of DATA_SMOKE_TEMPLATE of its own.
DCC_STAGE = Path('Local') / 'Smoke' / 'Dcc'
DCC_CONTENT = 'DccSmoke'
DCC_FIXTURES = ROOT / 'Tools' / 'Verify' / 'DccFixtures.py'
BLENDER_FIXTURES = ROOT / 'Tools' / 'Blender' / 'Tests' / 'make_fixtures.py'
# What verify prints, and what a run without Blender still runs (I29): the texture steps, and V2 over a header-only .blend.
BLENDER_SKIP_NOTICE = 'Blender not found: the .blend steps are skipped (I29)'
BLENDER_FIXTURES_TIMEOUT = 300
# make_fixtures.py's exit code after a save refused four times (the %TEMP% refusal, decision 54): the stage is made once more.
BLENDER_REFUSAL_EXIT = 3
# The forced-missing executable of V2 and the smoke's Unavailable step, below the copy and never created (decision 15's
# explicit-wins rule: no fallback to auto-detect).
NO_BLENDER = Path('Local') / 'NoBlender' / 'blender.exe'
# A Blender 4.x file header and nothing else (BlenderHeader.h's 12-byte form): what V2 registers on a machine without Blender,
# where make_fixtures.py cannot run. Model.Blender's Analyze reads the header before it asks for the tool (R's R-5), so the
# file is ImporterUnavailable there as a real one is.
BLEND_HEADER_ONLY = b'BLENDER-v404REND\x00\x00\x00\x00ENDB\x00\x00\x00\x00'
# M9c [15], [72] (decision 14): a template run never locates Blender. Every dev host's asset stage logs this line once, at its
# teardown (CAssetStage, piece R), and every AssetTool JSON summary carries the same counters as "tools".
TOOLS_LINE = re.compile(r'^\[assets\] tools: located (\d+) started (\d+) exports (\d+) retries (\d+) kills (\d+)\s*$', re.MULTILINE)
# A diagnostic code in a message (AssetDiagnosticCodes.h's families: IMP010, BUILD002, LOAD001, ...).
DIAGNOSTIC_CODE = re.compile(r'\b[A-Z]{3,5}\d{3}\b')
# A project's build state (Core/Source/Assets/BuildState.h: <MountRoot>/Local/Assets/BuildState.log), which the owner restart
# deletes on the scratch copy so that its first start has every step's entry to append (M8 decision 25).
BUILD_STATE_LOG = Path('Local') / 'Assets' / 'BuildState.log'
# M9a (C9's content commit, 2ce29430): the steps each template's world builds only as upstreams of the steps it loads, never
# requested themselves. Each commits its BuildState entry as a requested step does, but counts in no step counter
# (BuildService.h; BuildService.cpp's CommitUpstreamRuns), so the owner restart's first start appends them without a DDC hit
# of theirs: Demo's 30 model materials, the material:<label> sub-assets its owned documents name with base: (Sponza 26, Duck
# 2, Skull 2, each document a label of its own), and the Translate steps of their 3 models (Sponza.gltf, Duck.gltf and
# Skull's scene.gltf), whose intermediates those read. Blank's documents name no base:. R9b's switch (stage 4) moves
# neither: the 3 Model and 3 Mesh steps it requests (TEMPLATE_MODEL_STEPS) read the same 3 Translate steps
# (GetIntermediate), which stay unrequested, and the model imports each Remap target instead of the material it replaces.
TEMPLATE_UPSTREAM_STEPS = {'Demo': 33, 'Blank': 0}
# The template whose texture contents verify reads back from an empty and a warm DDC of their own in each of CAPTURE_CONFIGS
# (texture_contents: the editor's smoke test with [Editor] SmokeTestTextures=1), so both configurations see both; the
# in-place smokes add theirs.
TEXTURE_CONTENTS_TEMPLATE = 'Demo'
# M8 decision 2's fix A end to end (piece V8): in the empty/warm DDC step of this template, kind and configuration, the largest
# DAMAGED_DDC_FILES texture value files of the step's own DDC (never the machine's; the largest value of all is the CJK font's,
# a raw asset) are zero-filled at their sizes after the pair, and the warm capture is taken again: the same image, the damaged
# values read as failures and their textures built again (one build each), none failed.
DAMAGED_DDC_CAPTURE = ('Demo', 'Raster', 'Development')
DAMAGED_DDC_FILES = 3
# frt.Material's top-level fields (decision 2: albedo, metallic, roughness, emissive, metallicRoughnessTexture, normal,
# occlusion, alpha, doubleSided, specular): what the smoke test's inspector draws of Blank's Floor material.
MATERIAL_FIELDS = 10
# The engine's UI fonts (Core/Source/Assets/BuiltinAssets.h), raw assets every host with a UI reads (M6 decision 52).
ENGINE_FONTS = 4
# The frames of a smoke run of a game: the packaged smoke run, the headless host, the module reload (at half of it).
GAME_SMOKE_FRAMES = 120
# What every package holds in Engine/Content/Fonts: the licenses of the fonts it ships cooked (Core/Content/Fonts/README.md).
FONT_LICENSES = ('OFL.txt', 'Roboto-LICENSE.txt')
# What only a renderer uses (the Agility SDK, the shader compiler): a Release-Headless package ships none of it.
RENDERER_RUNTIME = ('D3D12', 'dxcompiler.dll', 'dxil.dll')
# The cook targets of the Win64 platform (Core/Source/Assets/Targets.inl), which --nightly's assets cook --verify cooks.
COOK_TARGETS = ('Win64-D3D12', 'Win64-Headless')
# DirectStorage's runtime, beside every packaged game's executable whenever the engine vendors it (Premake/tools.lua).
DIRECT_STORAGE_RUNTIME = ('dstorage.dll', 'dstoragecore.dll', 'DirectStorage-NOTICES.txt')
DIRECT_STORAGE_VENDORED = ROOT / 'ThirdParty' / 'DirectStorage'
# The I/O backend of every game and editor host (M6 decision 17, piece D6b): once this file is in the tree, every host's
# asset stage must read through DirectStorage; before, a blocking backend stood in for it.
DIRECT_STORAGE_BACKEND = ROOT / 'Core' / 'Source' / 'Platform' / 'Windows' / 'DirectStorageIoBackend.cpp'
# The registry's golden dumps (design 5.3): (golden name, template or None for the engine, dump arguments). Each
# dumps only its own mounts, so an engine content change touches only Registry-Engine.txt.
GOLDEN_DIR = ROOT / 'Core-Test' / 'Assets' / 'Golden'
GOLDENS = (
    ('Engine', None, ('--engine', '--mount=Engine')),
    ('Demo', 'Demo', ('--mount=Project',)),
    ('Blank', 'Blank', ('--mount=Project',)),
)
# M8 decision 40: Core-Test's GPU tests - tests that need the hardware adapter (where DirectStorage refuses WARP: D8's
# probe decides), named *GpuTest* and skipped unless FRT_GPU_TESTS=1. Every full verify runs them in this configuration,
# under the GpuRun.py lock its caller holds (Verify.py takes no lock of its own).
GPU_TESTS_FILTER = '*GpuTest*'
GPU_TESTS_CONFIG = 'Development'
# Templates whose in-place smoke test must find textures in the editor's Content Browser (type:Texture).
SMOKE_TEXTURES = ('Demo',)
# Core-Test's tests the gate relies on: they must exist and not be disabled (each Core-Test step runs them). Since M5
# the registry benchmarks measure real rows (the generator's Bench.Row tables); the D7 YAML gate's 5k-row cases, the
# lookups at their fullest (FindPrimary, FindRow), the deferred computed-tag step frame by frame, the committed Core
# schema lock and the second start over documents join them. M6 adds the streamable manager's state-machine tables
# (V10), GEA Table 7.2 (V14), the publish sequence under random I/O order (V15), through DirectStorage (V11) and from an
# empty and a warm DDC (V24's unit half), the asset stage's tests (exit, module reloads, dev and cooked parity), the
# cook's reproducibility (two cooks from empty DDCs; V26's case-sensitive template copies) and the normal-suite runtime
# benchmarks: the 1k warm-DDC load, the idle Pump at 10k slots and the 1k cooked-registry mount. M7 adds its materials'
# tests: the field-equal check over every committed material and recorded use (V1, MaterialFieldEqualTest) with the
# field golden, the reader of the recorded material uses and their shared readers, and the legacy read the golden came from; no
# material address reused (V3, MaterialAbaTest); the material asset type (MaterialTypeTest; until M9a the bridge), materials
# loaded by path (missing ones, spellings, phases: MaterialLoadTest) and the reloads through the pipeline (WatchedReloadTest;
# the asset stage's material cases are AssetStageTest's already); the Material builder, base: through
# the build service and the cooked-to-tree reader; the legacy conversion
# and reader the migrations compare with, the two migrations and the step table; materials in the cook; the package
# mount table, the inspector's material documents (a legacy one read-only, a BOM and UTF-16 one included), the
# Loaded assets window's material view, the text-asset version probe left after the serializers went, and the
# normal-suite material benchmark (dev builds; decision 41). The brief's MigrateMaterialsTest is the suite
# MigrateMaterials, and D7 renamed TextAssetFileTest to TextAssetVersion and TextAssetValue. M8 adds its textures' tests:
# the texture kernel (its frozen golden from the pre-M8 runtime decode, the sRGB tables and thresholds, the neighbours;
# decision 20) and the Texture builder (kernel equality, layout, determinism, every Demo image through the build service
# against that golden, the build guard; decisions 22-24); the warm step on the main thread with no source read is the
# suite TextureBuildServiceTest (the brief's TextureBuilderTest case); footprints against WARP, the texture payload and
# cooked container (TextureTypesTest, CookedLayoutTest), the texture asset type and the GpuTextures pool on the fake
# device (upload budget, issue and claim order, replacement, detach drain, budget pressure; decisions 5-9, 16, 18, 19,
# 33); the importer's settings and variants (decisions 25, 26); migrate texture-colorspaces (the brief's
# MigrateTexturesTest is the suite MigrateTextures), AnchorTextureMountPath against both recordings and MIG002's
# colour-space pattern (decisions 27, 28); textures and a cooked sub-asset's record in the cook (decision 29); the warm
# fast path for settings and the version-2 BuildState log rewritten (decisions 25, 37); fix A (decision 2): the build
# service's repairs after a damaged value, an upstream's too, the DDC's zero-filled value, overwrite and two writers of
# one value, and FileSystemTest's Fast writes, with M8 XF5's fix of the empty-DDC LOAD001: assets with the same inputs
# and their repairs (BuildServiceDurabilityTwinTest, the in-memory rebuild beside a holder the loads cannot open past
# included), puts that keep a key's equal files, the repair that deletes only what is damaged and only the file it
# judged (FileSystemTest's RemoveFileIfSame and ProbeOpenSharingReadOnly), and both backends' open retry
# (BlockingFileReaderTest's Denied, BlockingIoBackendTest's and DirectStorageIoBackendTest's retry cases); GPU writes through the dispatcher, the fake backend and DirectStorage
# (each memory-source write, the issue order, the fake's parity case, which is DirectStorageIoBackendTest's, and the hold
# before a device's first GPU queue), refusals as load failures (decision 17), the manager's eviction and admission for
# every pool and the reload contexts (StreamablePools, StreamableReloadContexts: decisions 49, 19), the registry's
# ColorSpace stamp, decided texture strings left empty (decision 11), the texture-pool leak listener (decision 40), the
# WARP backend's external waits and native resource (decision 6) and the texture benchmarks' guards (decision 41).
# MaterialBuildServiceTest.* keeps its flipped base: case; AssetStageTest.*, MaterialTypeTest.* (MaterialBridgeTest.*'s
# cases since module ABI 10, M9a piece R9b), WatchedReloadTest.*, CookMaterialTest.* and LoadedAssetsPanelTest.* hold M8's
# claim, detach, reload, cook and window cases by suite. The
# RawFilePaths suite went with IRawFilePaths (decision 11), and the material bypass with its tests (decision 32).
# M8 XF2's consumers of one repaired upstream (BuildServiceDurabilityTwoConsumersTest) joined at M9a's stage 0. M9a adds
# (piece N9, from the brief's N9 section and the pieces' requests) its models' tests. The formats and the kernel: the
# asset span (AssetSpanTest), the cooked mesh and model formats (MeshTypesTest), the intermediate (ModelIntermediateTest),
# the labels and Assimp's material order (GltfLabelsTest, and GltfImporterTest's cases for the vocabulary, the reserved
# labels, a colliding or unimported material, the builds and own edges a glTF names and a Remap of its mesh or of a
# material Assimp does not import, which replaces no edge), the kernel's rules (ModelKernelTest) and its golden from
# the pre-M9a import (ModelKernelGoldenTest, joined at K9's merge), and the
# migrations' record of a material's fields (MaterialFieldsTest, decision 61, joined at stage 0). The build side:
# Translate (GltfTranslateTest, GltfTranslateDirectTest), the Translate step and the Upstream rule
# (BuildServiceTranslateTest), the Mesh and Model builders (MeshBuilderTest, ModelBuilderTest) with the Mesh builder's
# chunks against the golden (MeshBuilderGoldenTest, joined at K9's merge), model materials from the intermediate
# (MaterialFromModelTest, and MaterialFromModelGoldenTest through Translate, joined at K9's merge), and the build
# benchmark (ModelBuildBenchmarkTest, dev builds). GPU memory and writes: the range and heap allocators and placement on
# WARP (GpuRangeAllocatorTest, GpuPlacementWarpTest), DirectStorage's and the fake backend's buffer writes (the exact
# cases below; IoDispatcherGpuWriteTest.* holds the dispatcher's), the geometry pool on the fake device and on WARP
# (GpuGeometryPoolTest, GpuGeometryPoolWarpTest) with its leak listener, and the mesh streaming benchmarks
# (MeshStreamingBenchmarkTest, decision 46); the hardware GpuPlacementGpuTest and GpuGeometryPoolGpuTest are the
# *GpuTest* step's (GPU_TESTS_FILTER). The runtime: the mesh and model types and the revive rule (MeshTypeTest,
# ModelTypeTest, StreamableTransient), a model's closure and its zero-GUID imports (ModelClosure, StreamableSelfImport),
# an importer's new AnalyzeVersion reaching a warm registry (AssetRegistry's case from a warm snapshot and from its
# journal, RulesEngine's semantics hash over each importer's AnalyzeVersion: decision 51's first start), a former GUID
# handed to another record listing what resolves through it (RegistryCatalog's case; these three and GltfImporterTest's
# Remap case came with the S1 amendments' review round g12 and are named exactly, as their suites hold much else), the
# transient meshes against the golden (TransientMeshGoldenTest), models loaded by path (ModelLoadTest), the GPU scene's
# HAsset keys and decision 44's upload count after a rebuild (GpuSceneKeyTest), a companion's rewrite and the reload cutoff
# (CompanionReload, StreamableReloadCutoff), a world clone sharing handles (the brief's WorldCloneTest is the suite
# WorldClone) and module-owned game asset types (GameAssetTypeTest). The brief also names
# the frozen Demo's case (GameModule.FrozenV10DemoPlaysTheSameWorld now): it is compiled into Development
# alone (FRT_BUILD_DEVELOPMENT, not Headless), so this list, which every Debug and Development Core-Test step checks,
# cannot name it; Development's step runs it like any test. Content and the cook: migrate model-materials (the brief's
# MigrateModelsTest is the suite MigrateModels), MIG002's _mat<N> pattern, texture-colorspaces from a glTF's slots,
# models and meshes in the cook (CookModelTest) and the verbs that read them (CookModelVerbTest: dump asset, size --ddc,
# cook --verify). MaterialAbaTest.* (decision 33's ABA, re-expressed over HAsset keys), MaterialBuildServiceTest.* (P9's
# warm base: chain) and MaterialTypeTest.* hold their M9a cases by suite. M9b adds (piece ND, from the brief's ND section)
# its geometry behaviour's tests: extraction reading only, with the portal quads built at BuildWorld and the dev assert's
# child cases (WorldExtractionReadOnly: the suite of WorldExtractionReadOnlyTest.cpp; decisions 23-25), transient
# deduplication through FromMesh and the GPU scene (TransientDedupeTest, decisions 19-22), the one eviction order
# (EvictionOrder: the suite of EvictionOrderTest.cpp; decision 5), the geometry pool's kept buffers, its LRU, the one
# pressure sequence and the pressure override (GeometryBudgetPressureTest, decisions 4-8 and 14), CpuData's one figure,
# its cross-pool walk, admission, the over-budget line and G4-2 (CpuDataCrossPoolTest, decisions 9-13), and the one BLAS
# queue with its count and the landing signal (BlasQueueTest, decisions 15-18 and 43 item 6). TransientDedupeTest's
# DISABLED_RegistrationCost is decision 37's one-off figure, an orchestrator window's, which neither list runs. M9b's
# changed cases stay in suites this list names already: StreamableTransient.* (the held rule),
# GpuGeometryPoolTest.* (kept versions, compaction per record), GpuSceneKeyTest.* (inactive
# instances, a failed BLAS drawn in raster, no emitter over a mesh without an RT stream), LoadedAssetsPanelTest.*,
# AssetStageTest.* (the BlasBuildsPerFrame key) and the benchmarks MeshStreamingBenchmarkTest.* and
# StreamableBenchmarkTest.IdlePump*. Its hardware cases (L's LRU release and re-placement inside the three-mesh case, K2's
# TLAS with an inactive instance under nvrhi's validation layer) are GpuGeometryPoolGpuTest's, which the *GpuTest* step
# runs by GPU_TESTS_FILTER with no pattern here: that step needs every listed case run and passed, none skipped, so both
# are held by the suite's name. M9c adds (piece ND, from the brief's ND section) its DCC importers' tests by suite. The
# format readers: the zip reader and its CRC-32 (ZipReadTest, Crc32Test), the PSD composite reader (PsdKernelTest), the two
# texture importers (PsdImporterTest, KritaImporterTest), Krita's shipped templates read in place (KritaSampleTest) and the
# translated image's header (TranslatedImageTest). The glTF and plan pieces: embedded images (GltfEmbeddedImageTest) and a
# record's one build plan (RecordBuildPlanTest). Statuses and labels: ImporterUnavailableTest, LabelsPendingTest, the
# pending-label resolver (PendingLabelsTest) and the label index (ToolLabelIndexTest). The build service's tool steps and
# the bridge: BuildServiceToolTest, FakeExternalToolTest, ToolProtocolTest, ToolLocateTest, ToolIdentityCacheTest,
# ExternalToolsTest and BlenderBridgeTest. Blender: BlenderHeaderTest, BlenderImporterTest, BlenderSaveSequenceTest and
# BlenderEndToEndTest. And the nine new suites ND's list left out, which the cross-piece fixes added (the M9c log's
# decision 46.1): the platform's long-lived tool process, its pipe and listed spellings (SpawnToolProcessTest,
# ToolProcessPipeTest, ListedSpellingTest) and the locator's helpers (ToolLocateHelpersTest); the file versions' format and
# order (ToolLocateVersionTest), the identity cache with the bridge (ToolIdentityCacheBridgeTest) and the busy bridge's assert
# (BlenderBridgeDeathTest, in every configuration); a blocking load of a first-import .blend model through the fake tool
# (BlenderImporterLoadTest); and AssetTool's tool records (AssetToolToolRecordsTest: the cook's and validate's IMP010, the
# cook report's toolVersion). Since XF3's request piece XF3-rq (the M9c log's decision 53), AssetToolRealBlenderTest: the
# cook's re-check of tool records, through AssetTool, on a scratch project whose snapshot labels an input's removal made
# stale (a plain cook, and a --verify whose BuildState cannot be opened). Four of them use what this PC has installed:
# BlenderBridgeTest.Real* and BlenderEndToEndTest.* start Blender headless, found by the engine's own search (Program Files,
# then the Steam libraries; they read no [Tools] BlenderExe, whose setting a host would use instead),
# AssetToolRealBlenderTest.* runs AssetTool's cooks with the Blender its status finds on the scratch project (that search
# too) and skips only where status says Blender is unavailable, or on a headless target, and KritaSampleTest.* reads
# Krita's install in place without starting it; each skips naming Blender or Krita where there is none. A skip still
# passes this list's check (the test is listed and enabled), so the M9c stage gates read every skip's reason from the
# Core-Test XML instead, and a skip naming Blender or Krita in Debug or Development fails the gate on a machine that has
# them (the M9c log's decision 34 and the M9c brief's decision 54). PsdCorpusTest stays out: its one case is DISABLED_
# and reads the files $FRT_PSD_CORPUS_LIST lists; BlenderEndToEndTest's DISABLED_ corpus case (folder
# $FRT_BLEND_CORPUS_DIR) is left out by the enabled rule. M10 adds every suite it brought. What a game asks for: the public
# headers' promises (AssetManagerApiTest), primary names with their former ones (PrimaryAssetIdTest, FormerNamesTest),
# bundles from the record to the request (BundleNamesTest, BundleMembersTest, BundleRequest, RegistryRequestTest: requests
# over the real registry), CLoadSet::Transition (LoadSetTransition, LoadSetTransitionDeathTest) and transients with a
# module's reload (AssetManagerTransient, AssetManagerTransientBarrier, StreamableTransientBarrier). Runtime queries: the
# executor's rules, and its answers beside the editor's engine over random queries (CatalogQueryTest, CatalogQueryFuzzTest),
# the view a cook writes and dev keeps up to date with the keys that ship (CatalogViewBuilderTest, DevCatalogViewTest,
# CookTagTest), the rule file's cook keys (RulesCookTest), the manager's calls
# (AssetManagerQueriesTest), dev and the cooked file giving one answer (QueryParityTest, CookedQueryGameTest) and the verbs
# (CookedQueryVerbTest). Input: InputBindingTextTest, InputMapEvaluatorTest, InputDocumentsTest, MigrateInputTest,
# CookInputTest. Then the build service's repairs down a chain of steps (BuildServiceDurabilityChainTest), the CSV Translate
# step (CsvTranslateStepTest), a table's row type in its record (RowTypeTest), the one list of asset types
# (AssetTypeKindsTest), models and materials loaded in a game (ModelLoadTest, MaterialLoadTest, above), the reader of the
# material-use recordings (MaterialUseReader) and README's note for the game module ABI (MigrationNoteV11Test). Its two
# benchmarks report and judge nothing (CatalogQueryBenchmarkTest, AssetManagerTransientBenchmark). The editor's browser adds the
# suites of its widgets and dialogs: what it lists, shows and gives as commands (AssetBrowserTest with its folder tree, list,
# actions, trails and settings; AssetGridTest, AssetTileTest, AssetTileWidgetTest, QueryBarTest, NameOrderTest, NavigationHistoryTest),
# the pickers and the reference cells (AssetPickerTest, PickerQueryTest, ReferenceCellTest) and the dialogs with their queue and the
# command line (CommandDialogsTest, DialogQueueTest, FileDialogsTest, CommandLineTest, BrowserCommandsTest); and what the browser
# costs the main thread over 10,000 records, judged by its guards (AssetBrowserBenchmark.TheBrowserAt10kRecords).
# What the browser rests on: the selection, what its panels remember, the columns of the reference viewer (AssetSelectionTest,
# EditorAssetStateTest, ReferenceViewTest), and who gets a key (KeyScopesTest, EditorInputTest, EditorKeys_T).
# The commands that change assets: the runner and the one undo history (AssetCommandRunnerTest, CommandHistoryTest); the bytes kept
# for an undo (OpUndoTest, OpUndoLinkTest) and operations at random against a model in memory (AssetOpRandomTest); the plans about
# files, each case as planned, in any order and as the build takes them (PlanFilesTest, PlanFiles/FileCommandTest, which has a
# case for each command, PlanFilesRandomTest, PlanFilesBuildTest_T); the plans about references, by command (ConsolidateTest,
# ReplaceReferencesTest, RefreshReferencesTest, PruneAliasesTest, ExtractMaterialsTest, ConfirmRenameTest), what they write into the
# id ledger (IdLedgerCommandsTest), how they run and are undone (ReferenceCommandsTest), their dialogs (ReferenceDialogsTest)
# and the rewriter of references (ReferenceRewriter); and the verbs of AssetTool that give them (AssetCommandletsTest_T,
# CodeCommandletsTest_T). What the source code names: its scan, and where the uses lead (CodeUseScan, CodeUsesTest_T).
# Version control: the table of states beside the registry, over a fake provider and over git (VcsStatusTableTest_T,
# VcsStatusTableGitTest_T), its column in a query (VcsQueryTest_T), and a file that others write in the meantime (SharedFileTest).
# Ids and references: ids that lead to a consolidated asset, in the store and in a query (AliasChainTest, ConsolidatedIdQueryTest_T),
# where a query's terms stand (QueryTermsTest), references that lead nowhere and what they may have meant (MissingReferenceTest,
# ReferenceCandidatesTest), names against the rules (ValidateNames_T), labels that are not known yet (LabelsPendingStoreTest,
# UnlabelledReference_T, UnlabelledReferenceTest, Streaming/UnlabelledReferenceWait_T), and materials and pictures whose names moved in
# their model's file (RenamedMaterialTest, SubAssetRenameOrderTest). While the editor runs: loads that wait for a scan which moves
# assets (StreamableHeldChange) and new settings of the build service's tools (BuildServiceReconfigureTest). The end of the editor
# and its scripted runs: the question before it closes (EditorClosingTest), the smoke test's waiting steps (SmokeSequence), what
# a window is told, a request to close and dropped files (WindowEventsTest), and that a scripted run opens no file dialog (FileDialogTest).
# An operation beside a Git command: with a git of its own (OpBesideGitTest_T, and for an asset with its meta PairsBesideGitTest_T)
# and with one that is played (OpWatchTest_T, OpWatchPairTest_T), one that was interrupted (OpLeftUnfinishedTest_T), what becomes of
# the files that it had kept (OpHandedOnTest_T), and what is said of all of them (OpMessagesTest, OpSummaryTest); every order of such
# events in which a file could be lost (OpLossMatrixTest_T), with a model of Git that is held against the real one
# (OpLossMatrixGitTest_T). Where the editor's windows stand at its first start, and which of them has the keyboard (EditorLayoutTest); where the buttons
# of a narrow window break into lines (ButtonLinesTest); and that
# the panel of statistics asks the drive for its session's folder only when the answer may have changed (DebugTools).
REGISTRY_GATE_TESTS = (
    'RegistryGoldenTest.*', 'AssetQueryParseTest.RandomTokenStreamsNeverCrashAndEveryErrorHasAPosition',
    'QueryEngineTest.RandomQueriesNeverCrashAndEveryErrorHasAPosition',
    'RegistryBenchmarkTest.TheStoreMeetsItsBudgetsAt10kAssets', 'QueryBenchmarkTest.TheQueryEngineMeetsItsBudgetsAt10kAssets',
    'SnapshotTest.SnapshotAndJournalMeetTheirBudgetsAt10kAssets',
    'AssetRegistryBudget.TwentyThousandFilesWarmStartWithinTheirBudgetAlsoAfterAMountRuleEdit',
    'DocumentGatherBenchmark.FiveThousandRowTable*',
    'RegistryBenchmarkTest.TheLookupsMeetTheirBudgetsWithTheIndicesAtTheirFullest',
    'RegistryBenchmarkTest.TheDeferredDataEditsFrameByFrameAt10kAssetsAnd50kRows',
    'CoreSchemaLockTest.*', 'DocumentRestartTest.*',
    'StreamableStateTable.*', 'LoadSet.GeaTable72TwoSetsInTheIncrementNewDecrementOldOrderReloadNothingTheyShare',
    'DeterministicStreaming.*',
    'DirectStorageIoBackendTest.TheManagerPublishesOneSequenceOfTheSamePayloadsThroughDirectStorageAndTheBlockingBackendTenRunsEach',
    'StreamableBuildTest.AnEmptyAndAWarmDdcPublishTheSameSequenceInDeterministicMode',
    'AssetStageTest.*', 'CookTest.TwoCooksEachFromItsOwnEmptyDdcAreByteIdentical', 'TemplateCookTest.*',
    'StreamableBenchmarkTest.ThousandSmall*', 'StreamableBenchmarkTest.IdlePump*',
    'CookedRegistryTest.ThousandRecordsMountWithinTheDesignTarget',
    'MaterialFieldEqualTest.*', 'MaterialFieldGoldenTest.*', 'MaterialUseReader.*', 'MaterialGoldens.*',
    'MaterialFieldsTest.*', 'MigrationNoteV11Test.*',
    'LegacyMaterialFile.*', 'MaterialAbaTest.*', 'MaterialTypeTest.*', 'MaterialLoadTest.*', 'WatchedReloadTest.*',
    'MaterialBuilderTest.*', 'MaterialBuildServiceTest.*', 'ReadCookedTreeTest.*', 'LegacyMaterialTreeTest.*',
    'LegacyMaterialReader.*', 'MigrateMaterials.*', 'MigrationsTest.*', 'CookMaterialTest.*', 'MountsTest.*',
    'DataDocumentTest.*', 'LoadedAssetsPanelTest.*', 'TextAssetVersion.*', 'TextAssetValue.*',
    'MaterialBenchmarkTest.*',
    'TextureKernelGoldenTest.*', 'TextureKernelTest.*', 'TextureBuilderTest.*', 'TextureBuildServiceTest.*',
    'TextureBuilderGoldenTest.*', 'TextureFootprintWarpTest.*', 'TextureBuildBenchmarkTest.*', 'TextureTypesTest.*',
    'CookedLayoutTest.*', 'GpuTexturePoolTest.*', 'TextureTypeTest.*', 'TextureImporterTest.*', 'MigrateTextures.*',
    'MountPaths.AnchorTextureMountPathEqualsTheRuntimesClaimForEveryRecordedUseOfBothGoldens',
    'ProblemList.ATextureUsedInAnotherSpaceThanItsSlotsIsMig002OnceTheRootRecordsTextureColorspaces',
    'CookTextureTest.*', 'CookedRegistryTest.ACookedSubAssetIsARecordWithItsOwnChunksAndItsOwnFileHashLabelPaths',
    'CookedRegistryTest.TheTablesOfQueriesAreTheViewTheyWereWrittenFromAndTheOtherSectionsAnswerAsGiven',
    'CookedRegistryTest.TheMountRefusesATableWhoseKeysThisExecutableDoesNotCook',
    'CookedRegistryTest.AFileWithAnyOffsetOrCountChangedIsRefusedOrReadWithinItsBytes',
    'CookedRegistryTest.TenThousandRandomByteFlipsAreRefusedOrReadWithinTheFile',
    'CookedRegistryTest.TheMountRefusesACookWithoutTheTableOfATypeThatThisExecutableCooksKeysOf',
    'CookedRegistryTest.TheMountRefusesTypesOutOfOrderAndFormerNamesThatAreNotEachTypesOwn',
    'CookedRegistryTest.ACookedTypeThatThisExecutableDoesNotHaveIsPassedOverWhereNoRecordNamesIt',
    'CookDataTest.TheRowsOfATableResolveByTheirIdsUnderAGuidItAbsorbedWhereAnEntryOfTheLedgerForOneWins',
    'CookDataTest.BundleMembersThatNameNoAssetFailTheCookWithACook001AndALineForEachTheyName',
    'CookedRegistryTest.ARegistryOfAnotherFormatIsRefusedWithLoad005NamingFrtBatPackage', 'QueryParityTest.*',
    'CookDataTest.ATableWithNoRowsKeepsItsRowTypeInTheCookWhileItLoadsOnceLoadedAndWhenItsChunkIsGone',
    'BuildServiceSettingsTest.*', 'BuildStateTest.AVersionTwoLogIsReadWithoutStampsAndItsOwnerRewritesItInVersionThree',
    'BuildServiceDurabilityTest.*', 'BuildServiceDurabilityUpstreamTest.*', 'BuildServiceDurabilityTwinTest.*',
    'BuildServiceDurabilityTwoConsumersTest.*', 'BuildServiceDurabilityChainTest.*',
    'ModelKernelGoldenTest.*', 'MeshBuilderGoldenTest.*', 'MaterialFromModelGoldenTest.*',
    'AssetSpanTest.*', 'MeshTypesTest.*', 'ModelIntermediateTest.*', 'GltfLabelsTest.*', 'ModelKernelTest.*',
    *('GltfImporterTest.' + name for name in (
        'LabelsFollowTheVocabulary', 'AMeshNamedFlatAndAMaterialNamedDefaultCollideWithTheReservedLabels',
        'AMaterialWhoseLabelCollidesHasNoEntryAndSoNoBuild',
        'AMaterialAssimpDoesNotImportKeepsItsEntryFlaggedNoBuildAndHasNoBuild',
        'TheBuildsAreTheModelItsFlatMeshAndEveryMaterialButNoImageOrNativeMesh',
        'TheRecordsEdgesToItsOwnSubAssetsAreItsModelsImportsAndARemapOrTheTypesFilterDropsOne',
        'ARemapOfItsMeshOrOfAMaterialAssimpDoesNotImportReplacesNoEdgeAndPinsNothing')),
    'GltfTranslateTest.*', 'GltfTranslateDirectTest.*', 'BuildServiceTranslateTest.*', 'MeshBuilderTest.*',
    'ModelBuilderTest.*', 'MaterialFromModelTest.*', 'ModelBuildBenchmarkTest.*',
    'GpuRangeAllocatorTest.*', 'GpuPlacementWarpTest.*', 'GpuGeometryPoolTest.*', 'GpuGeometryPoolWarpTest.*',
    'GeometryPoolListener.ATestThatLeavesAPoolInstalledFailsAndTheNextStartsWithNone', 'MeshStreamingBenchmarkTest.*',
    'MeshTypeTest.*', 'ModelTypeTest.*', 'StreamableTransient.*', 'ModelClosure.*', 'StreamableSelfImport.*',
    'AssetRegistry.AnImporterUpgradeReAnalyzesItsRecordsFromAWarmSnapshotAndFromItsJournal',
    'RulesEngine.TheSemanticsHashCoversEachImportersAnalyzeVersion',
    'RegistryCatalog.AFormerGuidHandedToAnotherRecordInOneCommitListsWhatResolvesThroughIt',
    'TransientMeshGoldenTest.*', 'ModelLoadTest.*', 'GpuSceneKeyTest.*', 'CompanionReload.*', 'StreamableReloadCutoff.*',
    'WorldClone.*', 'GameAssetTypeTest.*',
    'MigrateModels.*', 'ProblemList.ALeftoverModelMaterialDocumentBesideARemappedModelIsMig002OnceTheRootRecordsModelMaterials',
    'MigrateTextures.AGltfRootWithoutRecordingsIsMigratedFromTheGltfsMaterialSlots', 'CookModelTest.*', 'CookModelVerbTest.*',
    *('DerivedDataCacheTest.' + name for name in (
        'AZeroFilledValueBehindAValidRecordIsAMissAndItsRebuildWritesItAgain',
        'TwoProcessesStoringTheSameContentAddressedValueBothSucceed', 'OverwriteRewritesAValueFileOfTheExpectedSize',
        'DeleteValueFileIfDamagedDeletesOnlyADamagedExternalValueFile',
        'APutOfAKeyThatIsThereLeavesItsFilesInPlaceWhileReadersHoldThem',
        'ARecordWithOtherBytesIsReplacedOnceItsReaderLetsGoAndAPutFailsAfterItsRetries',
        'AFileAPutWouldKeepThatVanishesBeforeItsTouchIsWrittenAfterAll',
        'DeleteRecordIfDamagedLeavesWhatIsWholeAndDeletesWhatIsDamaged',
        'DeleteRecordIfDamagedAnswersFalseWhileAHandleRefusesTheLoadsOnAWholeFile',
        'ADamagedFileThatAnotherPutReplacesBeforeItsDeleteStays')),
    *('FileSystemTest.' + name for name in (
        'AFastWriteSurvivesAKilledWriter', 'AFastWriteReplacesAtomicallyAndLeavesNoTemporaryFile',
        'AReaderSeesTheOldOrTheNewBytesOfAFastWrite', 'RemoveFileIfSameDeletesOnlyTheFileItsIdentityNames',
        'ProbeOpenSharingReadOnlyNamesWhatRefusesAReaderThatSharesOnlyReading')),
    'BlockingFileReaderTest.AFileWhoseDeleteIsPendingIsDenied',
    'BlockingIoBackendTest.AnOpenRefusedForNowIsTriedAgainForItsBudgetAndAMissingFileFailsAtOnce',
    'IoDispatcherGpuWriteTest.*',
    *('DirectStorageIoBackendTest.' + name for name in (
        'GpuWritesItNeverTakesAreRefusedInTheirOwnGroupsBeforeAnyDeviceCall',
        'AMemorySourceWriteOfAMipChainLandsInItsTextureAndReadsBackEqualOnceItsFenceIsReached',
        'AHundredGpuBatchesOfRandomSizesPublishInIssueOrderWhateverOrderTheyReportIn',
        'ACancelledGpuWriteFailsItsGroupAloneAndItsSourceStaysTheCallersUntilItsBatchReported',
        'AGpuWriteCancelledWhileStillWaitingGoesOnTheQueueEmptyAndFailsItsGroupAlone',
        'AGpuBatchOfMoreGroupsThanTheStatusRingHoldsReportsWholeOnceEveryGroupLanded',
        'AGpuBatchInFlightWhenItsDeviceIsRemovedReportsEveryGroupFailedInOneCall',
        'ABandPastItsSubresourceFailsItsGroupAloneBeforeDirectStorageSeesItAndItsNeighboursLand',
        'AReadBackPastItsTimeoutRetiresTheDevicesReadBackQueueUntilItsListCompletes',
        'TheDetachWaitsForGpuBatchesAndAReattachMakesTheQueuesAgain',
        'TheFakeAndDirectStorageReportTheSameGroupsWithTheSameStatusesForTheSameGpuBatches',
        'ABackendsFirstGpuQueueWaitsForItsFileReadsInFlightSoDirectStorageNeitherCrashesNorLosesARead',
        'AGpuBatchWhoseQueueWaitsForFileReadsFailsUnwrittenAtItsDevicesDetachAndTheDetachWaitsForNoRead',
        'AnOpenThatADeleteAccessHandleRefusesIsTriedAgainForItsBudget',
        'BuffersWrittenFromMemoryInOneTwoAndFourWritesAtIncreasingOffsetsReadBackEqualOnceTheirFenceIsReached',
        'ABatchMixingTextureMipsAndBufferWritesReportsWholeOnceItsFenceIsReachedAndEveryDestinationReadsBackEqual',
        'BufferWritesItNeverTakesAreRefusedAtIssueAndAValidWriteAfterEachLandsOnTheSameFactory')),
    *('FakeIoBackend.' + name for name in (
        'AMemorySourceWriteOfAMipChainLandsInItsSubresourcesAndReportsAfterItsFence',
        'ABandWriteFillsItsRowsAloneAndAWrongSizeFailsWithoutTheRefusalFlag',
        'GpuBatchesCompleteWholeInGroupOrderAfterTheirFenceInASeededOrder',
        'AGpuWriteTheBackendNeverAcceptsFailsItsGroupAloneRefused',
        'AGpuWritesSourceFreedBeforeItsReportIsAViolationAndACancelFailsItsGroup',
        'AWrappedMixedBatchsGpuWriteIsTheInnerBackendsAndLandsNothingInTheFake',
        'BufferWritesLandAtTheirOffsetsAndASplitStreamCoversItsBufferBeforeTheFence',
        'ABufferWriteTheBackendNeverAcceptsFailsItsGroupAloneRefused',
        'MixedTextureAndBufferBatchesCompleteWholeInASeededOrderAndKeepTheirSourcesChecked')),
    'BlockingIoBackendTest.GpuWritesAreRefusedGroupByGroupWithOrWithoutADevice',
    'StreamableStateTable.ARefusedReadFailsOnceWithLoad001AndIsNotRebuilt', 'StreamablePools.*',
    'StreamableReloadContexts.*',
    'RegistryCatalog.AColorSpaceRuleEditListsATextureTheLoaderAskedAboutAndALabelEditDoesNot',
    'MaterialApplyTest.DecidedTexturesAreEmptyAndTheBaseColorFlagAsksWhetherTheCanonicalIdHasARecord',
    'TexturePoolListener.ATestThatLeavesAPoolInstalledFailsAndTheNextStartsWithNone',
    'WarpBackendTest.*', 'WarpFootprintTest.*', 'TextureStreamingBenchmarkTest.*',
    'WorldExtractionReadOnly.*', 'TransientDedupeTest.*', 'EvictionOrder.*', 'GeometryBudgetPressureTest.*',
    'CpuDataCrossPoolTest.*', 'BlasQueueTest.*',
    'ZipReadTest.*', 'Crc32Test.*', 'PsdKernelTest.*', 'PsdImporterTest.*', 'KritaImporterTest.*', 'KritaSampleTest.*',
    'TranslatedImageTest.*', 'GltfEmbeddedImageTest.*', 'RecordBuildPlanTest.*',
    'ImporterUnavailableTest.*', 'LabelsPendingTest.*', 'PendingLabelsTest.*', 'ToolLabelIndexTest.*',
    'BuildServiceToolTest.*', 'FakeExternalToolTest.*', 'ToolProtocolTest.*', 'ToolLocateTest.*', 'ToolIdentityCacheTest.*',
    'ExternalToolsTest.*', 'BlenderBridgeTest.*',
    'BlenderHeaderTest.*', 'BlenderImporterTest.*', 'BlenderSaveSequenceTest.*', 'BlenderEndToEndTest.*',
    'SpawnToolProcessTest.*', 'ToolProcessPipeTest.*', 'ListedSpellingTest.*', 'ToolLocateHelpersTest.*', 'ToolLocateVersionTest.*',
    'ToolIdentityCacheBridgeTest.*', 'BlenderBridgeDeathTest.*', 'BlenderImporterLoadTest.*', 'AssetToolToolRecordsTest.*',
    'AssetToolRealBlenderTest.*',
    'AssetManagerApiTest.*', 'PrimaryAssetIdTest.*', 'FormerNamesTest.*', 'BundleNamesTest.*', 'BundleMembersTest.*', 'BundleRequest.*',
    'RegistryRequestTest.*', 'LoadSetTransition.*', 'LoadSetTransitionDeathTest.*', 'AssetManagerTransient.*',
    'AssetManagerTransientBarrier.*', 'StreamableTransientBarrier.*', 'AssetManagerTransientBenchmark.*',
    'CatalogQueryTest.*', 'CatalogQueryFuzzTest.*', 'CatalogViewBuilderTest.*', 'DevCatalogViewTest.*', 'CookTagTest.*', 'RulesCookTest.*',
    'AssetManagerQueriesTest.*', 'CookedQueryGameTest.*', 'CookedQueryVerbTest.*', 'CatalogQueryBenchmarkTest.*',
    'InputBindingTextTest.*', 'InputMapEvaluatorTest.*', 'InputDocumentsTest.*', 'MigrateInputTest.*', 'CookInputTest.*',
    'CsvTranslateStepTest.*', 'RowTypeTest.*', 'AssetTypeKindsTest.*',
    'AssetBrowserTest.*', 'AssetBrowserBenchmark.TheBrowserAt10kRecords', 'FolderTreeTest.*', 'FolderTrailsTest.*', 'FolderStepsTest.*',
    'BrowserListTest.*', 'BrowserActionsTest.*', 'SettingsReportTest_T.*', 'AssetGridTest.*', 'AssetTileTest.*', 'AssetTileWidgetTest.*',
    'QueryBarTest.*', 'NameOrderTest.*', 'NavigationHistoryTest.*', 'AssetPickerTest.*', 'PickerQueryTest.*', 'ReferenceCellTest.*',
    'CommandDialogsTest.*', 'DialogQueueTest.*', 'FileDialogsTest.*', 'CommandLineTest.*', 'BrowserCommandsTest.*',
    'AssetSelectionTest.*', 'EditorAssetStateTest.*', 'ReferenceViewTest.*', 'KeyScopesTest.*', 'EditorInputTest.*', 'EditorKeys_T.*',
    'AssetCommandRunnerTest.*', 'CommandHistoryTest.*', 'OpUndoTest.*', 'OpUndoLinkTest.*', 'AssetOpRandomTest.*',
    'PlanFilesTest.*', 'PlanFiles/FileCommandTest.*', 'PlanFilesRandomTest.*', 'PlanFilesBuildTest_T.*',
    'ConsolidateTest.*', 'ReplaceReferencesTest.*', 'RefreshReferencesTest.*', 'PruneAliasesTest.*', 'ExtractMaterialsTest.*',
    'ConfirmRenameTest.*', 'IdLedgerCommandsTest.*', 'ReferenceCommandsTest.*', 'ReferenceDialogsTest.*', 'ReferenceRewriter.*',
    'AssetCommandletsTest_T.*', 'CodeCommandletsTest_T.*', 'CodeUseScan.*', 'CodeUsesTest_T.*',
    'VcsStatusTableTest_T.*', 'VcsStatusTableGitTest_T.*', 'VcsQueryTest_T.*', 'SharedFileTest.*',
    'AliasChainTest.*', 'ConsolidatedIdQueryTest_T.*', 'QueryTermsTest.*', 'MissingReferenceTest.*', 'ReferenceCandidatesTest.*',
    'ValidateNames_T.*', 'LabelsPendingStoreTest.*', 'UnlabelledReference_T.*', 'UnlabelledReferenceTest.*',
    'Streaming/UnlabelledReferenceWait_T.*', 'RenamedMaterialTest.*', 'SubAssetRenameOrderTest.*',
    'StreamableHeldChange.*', 'BuildServiceReconfigureTest.*',
    'EditorClosingTest.*', 'SmokeSequence.*', 'WindowEventsTest.*', 'FileDialogTest.*',
    'OpBesideGitTest_T.*', 'PairsBesideGitTest_T.*', 'OpWatchTest_T.*', 'OpWatchPairTest_T.*', 'OpLeftUnfinishedTest_T.*',
    'OpHandedOnTest_T.*', 'OpMessagesTest.*', 'OpSummaryTest.*', 'OpLossMatrixTest_T.*', 'OpLossMatrixGitTest_T.*',
    'ButtonLinesTest.*',
    'EditorLayoutTest.*', 'DebugTools.*',
)
# --nightly: the registry's benchmark suites in Release, the DISABLED_ ones included. Each pattern must name at least
# one test of Release's Core-Test.exe (Gate.missing_nightly_patterns), and since M9a one of Debug's and of Development's
# in every Core-Test step (Gate.gate_list_problems), so a rename fails a stage's gate, not the nightly after the merges.
# RegistryBenchmarkTest.* includes
# DISABLED_TheDeferredDataEditsAt100kAssetsAnd500kRows (the deferred computed-tag step at 100k + 500k);
# DocumentGatherBenchmark.* is the D7 YAML gate at 5k and 50k rows (and the 16-thread run, reported); SnapshotTest's
# TypeRemap is the 100k + 500k load under shifted TypeIds; DataViewTest's DISABLED_ case prints the Data Browser's
# 500k-row result (no budget); DirectStorageIoBackendTest's DISABLED_TenThousand* is design 8.6's warm-DDC load of 10k
# small data assets through DirectStorage, a dev host's path: Release's Core-Test has no dev tools and skips it, so its
# figures come from Development runs (the design-target step, DESIGN_TARGET_TESTS). The two StreamableBenchmarkTest
# patterns (M6) are the streamable manager's benchmarks: the warm-DDC loads of 1k and 10k small data assets through the
# blocking backend (skipped in Release, as the DirectStorage twin is) and the idle Pump at 10k Ready slots. They name
# the benchmarks, not the suite: its DISABLED_LaysTheTenThousandSetOutAsAProjectForTheEditorStartFigure is a tool that
# writes 20,000 files into $FRT_N6_PROJECT_DIR and edits that project's game module, measures nothing, and is compiled
# into Release, so a nightly run from a shell that exports the variable would rewrite the project. CookedRegistryTest's
# DISABLED_ case is the 10k cooked-registry mount (5.10). M7 adds nothing: AnalyzeBenchmarkTest.* already measures its
# legacy material and material document (K4, K7, K8), and MaterialBenchmarkTest is a dev host's path that Release skips
# (decision 41; Development's Core-Test step judges it by its guards). M8 adds the GpuTextures pool's two Release-capable
# benchmarks (decision 41): 64 cooked textures loaded through the pool on the fake device, from loose chunks the test
# writes, and the idle Pump with 200 resident textures, which StreamableBenchmarkTest's idle Pump (a world with no
# renderer) never sees; they are new figures at M8, judged by RelativePerf from M9a. They name the benchmarks, not the
# suite: its warm-DDC case is a dev host's path that Release skips and the nightly never takes (Development's Core-Test
# step judges it by its guards), and TextureBuildBenchmarkTest is the same. And it adds decision 20's exhaustive proof,
# TextureKernelTest.DISABLED_LinearToSrgbTableEqualsPowForEveryFloat: every float of [0, 1] (1,065,353,217) through the
# kernel's committed sRGB thresholds against the CRT's powf formula, 0 mismatches (about 0.7 s in Release over 32 threads
# when K8a ran it); a mismatch fails the test, so the nightly fails. M9a adds the GpuGeometry pool's three Release-capable
# benchmarks (decision 46; pieces R9a and R9b): 64 small cooked meshes and one Sponza-sized one (192k vertices) decoded,
# finalized and admitted through the pool on the fake device from loose chunks the test writes (FinalizeUsPerMesh,
# FinalizeUsLargeMesh: design 8.5's 0.2 ms per mesh, a design target), and the idle Pump with 200 resident meshes. They
# are new figures at M9a, reported against their targets and judged by RelativePerf from the next milestone.
# ModelBuildBenchmarkTest (Translate and the Mesh builder at a fixed rate) is a dev tool path that Release skips:
# Development's Core-Test step judges it by its guards. M9b adds nothing (decision 37: no new benchmark, no new guard; a
# moved figure is reported and its guard derived again). Its two one-off figures are an orchestrator window's, run by name
# and never here: TransientDedupeTest.DISABLED_RegistrationCost (the dedupe lookup's cost and the kept registrations'
# bytes per FromMesh) and MeshStreamingBenchmarkTest.DISABLED_IdlePumpWithTwoHundredResidentMeshesOverTheGeometryBudget (the
# idle Pump with the geometry pool over budget, decision 5), which the exact IdlePump pattern below leaves out. M9c adds
# no pattern: AnalyzeBenchmarkTest.* already takes its three new figures, K9 (a PSD), K10 (a .kra) and K11 (a .blend's
# header with Blender unavailable), new at M9c and judged by RelativePerf from the next milestone; and
# TextureBuildBenchmarkTest.DISABLED_TheDccSourcesOfTwoKBuildBesideAPng (the log's decision 35: a 2K PSD and Krita build
# beside a PNG's) is a dev host's path that Release skips, taken by name in an orchestrator window. M10 adds the runtime
# queries' benchmark (CatalogQueryBenchmarkTest: the executor beside the editor's engine case by case, and what a commit
# costs the dev view) and the transients' (AssetManagerTransientBenchmark: one registration of a material and of a 1 KB data
# asset), both reported and never judged. The browser's benchmark is no pattern here: Release's Core-Test has no editor, so its
# DISABLED_ cases at 100,000 records run in Development, with the design-target step (DESIGN_TARGET_TESTS).
NIGHTLY_REGISTRY_FILTER = ':'.join((
    'RegistryBenchmarkTest.*', 'QueryBenchmarkTest.*', 'SnapshotTest.*AndJournal*', 'AssetRegistryBudget.*',
    'RegistryRulesEditBenchmark.*', 'DataTreeYamlTest.*Rate*', 'MountScannerTest.*Budget*', 'AnalyzeBenchmarkTest.*',
    'RulesScan.*Budget*', 'DocumentGatherBenchmark.*', 'SnapshotTest.*TypeRemap*',
    'DataViewTest.DISABLED_ALargeResultAt100kAssetsAnd500kRows',
    'DirectStorageIoBackendTest.DISABLED_TenThousand*',
    'StreamableBenchmarkTest.*SmallDataAssetsLoadFromAWarmDdc', 'StreamableBenchmarkTest.IdlePump*',
    'CookedRegistryTest.DISABLED_TenThousandRecordsMountWithinTheDesignTarget',
    'TextureStreamingBenchmarkTest.SixtyFourCooked*', 'TextureStreamingBenchmarkTest.IdlePump*',
    'TextureKernelTest.DISABLED_LinearToSrgbTableEqualsPowForEveryFloat',
    'MeshStreamingBenchmarkTest.SixtyFourCookedMeshesFinalizeThroughThePool',
    'MeshStreamingBenchmarkTest.OneLargeCookedMeshFinalizesWithoutACopy',
    'MeshStreamingBenchmarkTest.IdlePumpWithTwoHundredResidentMeshes',
    'CatalogQueryBenchmarkTest.*', 'AssetManagerTransientBenchmark.*',
))
# --nightly's design-target step (M6 verification V13; design 8.6, 8.7 and 5.10): the warm-DDC load of 10k small data
# assets through CBlockingIoBackend and through DirectStorage, in one process so the 10k set is built cold once, and the
# mount of a 10k-record cooked registry, in Development's Core-Test (Release's has no dev tools and skips both loads); and the
# Content Browser and a picker over 100,000 records (a frame, the ones after a commit, a picker's first lines).
# Their figures (LoadMs, PeakCpuMB against ResidentCpuMB, the mount's milliseconds) are printed against their design
# targets and judged by nothing here: a loaded nightly is no place for them, so the step fails only when a test fails,
# is skipped (it measured nothing) or is no longer listed, and the figures that count come from runs alone on CCD0.
DESIGN_TARGET_TESTS = (
    'StreamableBenchmarkTest.DISABLED_TenThousandSmallDataAssetsLoadFromAWarmDdc',
    'DirectStorageIoBackendTest.DISABLED_TenThousandSmallDataAssetsLoadFromAWarmDdc',
    'CookedRegistryTest.DISABLED_TenThousandRecordsMountWithinTheDesignTarget',
    'AssetBrowserBenchmark.DISABLED_TheBrowserAt100kRecords',
    'AssetBrowserBenchmark.DISABLED_ThePickerAt100kRecords',
)
# Design 8.7's design target: the peak CPU memory during a load is at most this many times what stays resident (a
# test's PeakCpuMB against its ResidentCpuMB; the figures carry no spec of their own, so the step pairs them).
PEAK_TO_RESIDENT_TARGET = 1.1
# The game module ABI's compile test (Premake/Projects/core-test.lua): the templates' game code of the previous ABI,
# built by every engine build as FrozenTemplate-<Name>, a DLL in Debug and Development and the monolithic game in
# Release, under Intermediate/FrozenTemplates/<Name>.
FROZEN_TEMPLATES = ('FrozenTemplate-Blank', 'FrozenTemplate-Demo')
NIGHTLY_TIMEOUT = 7200
# --nightly's relative benchmark check, and its unit tests (every mode).
RELATIVE_PERF = ROOT / 'Tools' / 'Verify' / 'RelativePerf.py'
SMOKE_CONFIGS = ('Debug', 'Development')
CAPTURE_FRAME = 400
# ||capture - baseline|| / ||baseline|| over every channel of every pixel of the linear HDR capture. Path-traced
# runs of identical binaries came out as different images while the driver could swap recompiled programs in
# mid-run; the programs of that image are IEEE-strict since (MakeIeeeStrictShaderDesc, RenderContext.h), and every
# compilation of them has given one image, beside other work on the GPU too. The tolerance and the repeats stay for
# a driver that breaks this: a capture beyond it is taken again, up to PATH_TRACED_ATTEMPTS times. A real change
# moves the image by far more, so it fails every attempt; the summary shows the attempts a pass needed.
PATH_TRACED_TOLERANCE = 1e-4
PATH_TRACED_ATTEMPTS = 5
# The raster image keeps its plain programs, whose image such a swap still moves: beside another program that loaded
# the GPU, Demo's raster capture was another image in 16 of 21 runs (2026-12-25; at most 0.012, rel-RMSE 1.2e-4), on a
# quiet GPU never. Said wherever a raster capture differs, as it is no fault of the code then.
RASTER_NEEDS_QUIET_GPU = 'raster captures repeat on a quiet GPU only: rule out other work on it first'

# Every capture: frame-indexed, manual exposure, windowed.
#
# TODO(renderer): manual exposure leaves auto exposure (ExposureAdapt.hlsl, and its part of
# PostProcess.cpp) without a capture, so a regression there passes the gate. It adapts by
# g_Frame.DeltaTime, which nothing sets, so the shader falls back to the CPU's wall-clock frame time
# (PostProcess.cpp: FallbackDeltaTime) and a capture with auto exposure differs from run to run. Once a
# renderer change - announced, and judged on its own - sets FrameData.DeltaTime from the automation's
# fixed step, add a raster capture kind with auto exposure to CAPTURE_KINDS (or take the pin off the
# raster kind), record the baselines again, and drop the 'capture with auto exposure' line in Gate.run.
CAPTURE_ARGUMENTS = (
    f'-Automation:CaptureFrame={CAPTURE_FRAME}',
    f'-Automation:ExitFrame={CAPTURE_FRAME}',
    '-Render:AutoExposure=false',
    '-Render:ExposureEV=3',
    '-Display:FullscreenMode=Windowed',
)
# After every editor and game run's own arguments (Gate.run_host): a synchronous load outside a loading phase is an error in
# the log (LOAD002) beside the count each run's "[assets] sync loads:" line ends with (Gate.check_sync_loads). No image
# depends on it, so it is no part of a capture's recipe, and the baselines' manifest does not name it.
SYNC_LOAD_ARGUMENTS = ('-Assets:SyncLoadPolicy=Fail',)
# (name, arguments, byte-exact)
CAPTURE_KINDS = (
    ('Raster', ('-Render:RenderMode=Raster',), True),
    ('PathTraced', ('-Render:RenderMode=Raytracing',), False),
)
# M9b decisions 17 and 43 item 1 (sub-piece K2): the full verify's permanent check that the GpuGeometry pool's BLAS queue, at
# one build an Update, leaves the end state of raster as at the default. One more capture of BLAS_DEFERRED_CAPTURE's template,
# raster kind and configuration, over the run's shared DDC, warm from that template's captures, with BLAS_DEFERRED_ARGUMENTS
# after the recipe: one BLAS build per Update, so every BLAS of the first Updates but one waits while its model is drawn in
# raster, an inactive TLAS instance. It must equal the captures step's default capture of the same run byte for byte, at the
# same frame (the capture line's spp count, which each landing BLAS resets in every render mode, is not compared), and its
# geometry line read blas built as at the default and deferred = that count less one (one build an Update, every record
# asked for before the queue first runs dry: Demo 8, blas_deferred_at_one). What it proves is that end state only: a
# capture waits for idle, the queue is part of idle (decision 18), so by the capture frame every BLAS has landed, and a
# model left out of raster while its BLAS waits (M9a's erase clause put back) would pass it (decision 43 item 3). That the
# waiting frames move no raster pixel is held by Core-Test's GpuSceneKeyTest
# (AModelWhoseBlasWaitsInTheQueueIsDrawnAndItsTlasInstanceNamesNoBlas, TheQueueMovesNoTlasInstanceOnlyWhichOfThemNameABlas)
# and was judged by decision 43 item 3's raster dumps at frames 1, 2 and k in its one-off judged runs, never by verify. Its
# own constant: CAPTURE_ARGUMENTS and CAPTURE_KINDS stay decision 40's one recipe.
BLAS_DEFERRED_CAPTURE = ('Demo', 'Raster', 'Development')
BLAS_DEFERRED_ARGUMENTS = ('-Assets:BlasBuildsPerFrame=1',)

# cl.exe crashes now and then on some machines with these, and a retry builds (internal compiler errors,
# corrupt PCH reads); any other error fails the build at once.
FLAKY_COMPILER = re.compile(rb'\b(C1060|C1001|C2018|C2026|C1907|C2001)\b')
BUILD_ATTEMPTS = 4

# How long a process may run before it counts as hung, and is killed with everything it started. A build
# or a package (a Release build of a game, then a copy) gets room for a build from scratch; one that runs
# past it is a hung compiler, MSBuild node or Premake, and fails without the retries a flaky compiler gets.
BUILD_TIMEOUT = 3600
PACKAGE_TIMEOUT = 3600
CAPTURE_TIMEOUT = 900
SMOKE_TIMEOUT = 900
# The 6,000 tests in one process: about half an hour beside other builds and tests, much less alone.
TEST_TIMEOUT = 3600
LINT_TIMEOUT = 600
# A Core-Test listing (--gtest_list_tests) takes about a second; one past this hung in the executable's start.
LIST_TIMEOUT = 120
GENERATE_TIMEOUT = 600


def log_name(text):
    return re.sub(r'[^A-Za-z0-9]+', '-', text).strip('-')


class StepFailed(Exception):
    """A step's failure, with the line the summary shows."""


def step_patterns(values):
    """--steps' fnmatch patterns, in order, from its values (the option given once or more, each value comma-separated),
    blanks dropped: what Gate.only selects with and what parse_options' refusal names."""
    return [pattern.strip() for value in (values or []) for pattern in value.split(',') if pattern.strip()]


# ---------------------------------------------------------------------------------------------------------
# Processes

def kill_tree(process):
    # A build runs cmd, Premake, MSBuild and compilers: the whole tree goes.
    subprocess.run(['taskkill', '/T', '/F', '/PID', str(process.pid)], stdout=subprocess.DEVNULL,
                   stderr=subprocess.DEVNULL)


SW_SHOWNOACTIVATE = 4
STARTF_FORCEOFFFEEDBACK = 0x00000080


def engine_startup():
    """The STARTUPINFO of an editor or game run. STARTF_USESHOWWINDOW with SW_SHOWNOACTIVATE: Windows may take the
    first ShowWindow's command from here rather than from the call, so here it does not activate either.
    STARTF_FORCEOFFFEEDBACK: no "working in background" cursor while the process starts. The position is the engine's
    (no STARTF_USEPOSITION): a scripted run opens on no monitor at a position of its own (Window.h, EWindowPresence),
    and with -Automation:Visible=1 where Windows places it."""
    startup = subprocess.STARTUPINFO()
    startup.dwFlags |= subprocess.STARTF_USESHOWWINDOW | STARTF_FORCEOFFFEEDBACK
    startup.wShowWindow = SW_SHOWNOACTIVATE
    return startup


def run(command, log, cwd=None, env=None, timeout=None, on_line=None, stdout=None, startupinfo=None, poll=0.05):
    """Runs Command (a list) with its output appended to Log. Returns (exit code, seconds); the code is None
    when it ran past Timeout and was killed. OnLine(line bytes, seconds since start) sees each line, a
    little after it was written (at most Poll seconds: the file is read again that often). With Stdout (a
    path), standard output goes to that file instead, emptied first, and only standard error to Log: for a
    command whose standard output is data. Startupinfo: the process's STARTUPINFO (engine_startup for an
    editor or game run).

    The output goes straight into the file, never through a pipe: a build leaves processes behind
    (mspdbsrv, MSBuild nodes) that inherit the output handle, and a pipe would stay open as long as they
    live. A file is read back while the process runs instead."""
    command = [str(part) for part in command]
    # perf_counter, not monotonic: before Python 3.13, Windows' time.monotonic ticks in 15.625 ms (GetTickCount64), which made
    # every time to idle a multiple of that and a Blank one 0 ms.
    start = time.perf_counter()
    with open(log, 'ab') as out, open(stdout or os.devnull, 'wb') as data:
        out.write(f'$ {subprocess.list2cmdline(command)}{f" > {stdout}" if stdout else ""}\n'.encode('utf-8'))
        out.flush()
        offset = out.tell()
        process = subprocess.Popen(command, cwd=cwd, env=env, stdin=subprocess.DEVNULL, stdout=data if stdout else out,
                                   stderr=out if stdout else subprocess.STDOUT, startupinfo=startupinfo)
        timed_out = False
        pending = b''
        with open(log, 'rb') as reader:
            reader.seek(offset)
            while True:
                code = process.poll()
                if on_line:
                    pending += reader.read()
                    read_at = time.perf_counter() - start   # every line of one read arrived by then
                    *lines, pending = pending.split(b'\n')
                    for line in lines:
                        on_line(line + b'\n', read_at)
                if code is not None:
                    break
                if timeout and time.perf_counter() - start > timeout:
                    timed_out = True
                    kill_tree(process)
                    code = process.wait()
                    break
                time.sleep(poll)
            if on_line and pending:
                on_line(pending + reader.read(), time.perf_counter() - start)
        seconds = time.perf_counter() - start
        out.seek(0, os.SEEK_END)
        out.write(f'# exit code {code} after {seconds:.1f} s{" (timed out)" if timed_out else ""}\n\n'
                  .encode('utf-8'))
    return (None if timed_out else code), seconds


def output_of(command, cwd=ROOT):
    """A quick command's standard output (bytes), or None when it fails."""
    try:
        result = subprocess.run([str(part) for part in command], cwd=cwd, stdin=subprocess.DEVNULL,
                                capture_output=True)
    except OSError:
        return None
    return result.stdout if result.returncode == 0 else None


def tail(log, since=0, lines=12, pattern=None):
    """The last Lines lines of Log from byte Since on, or the first lines matching Pattern when it is given."""
    with open(log, 'rb') as f:
        f.seek(since)
        text = [line for line in f.read().decode('utf-8', errors='replace').splitlines()
                if line.strip() and not line.startswith(('$ ', '# exit code '))]
    if pattern:
        matching = [line.strip() for line in text if re.search(pattern, line)]
        if matching:
            return matching[:lines]
    return [line.rstrip() for line in text[-lines:]]


# CAutomation::CrashExitCode (Engine/Automation.h): an editor or game run that crashed (platform::ExitOnCrash). The
# lines that say how: a failed frt_assert's two, the CRT's for a failed C assert(), ExitOnCrash's own.
CRASH_EXIT_CODE = 3
CRASH_LINES = r'^ASSERT FAILED: |^  at \S.*:\d+$|^Assertion failed: |^\[crash\] '


def ended(code, log, since=0):
    """How a failed editor or game run ended, to begin its step's message: 'timed out', 'exit code N', or
    'crashed (...)' with the lines of Log from byte Since on that say how."""
    if code is None:
        return 'timed out'
    if code == CRASH_EXIT_CODE:
        return f'crashed ({"; ".join(tail(log, since=since, lines=3, pattern=CRASH_LINES))})'
    return f'exit code {code}'


class LineTimes:
    """An OnLine (run) that notes when an editor or game run's first frame ended - its "[shader] cache:" line, which the
    renderer logs after the first frame - and when its loads were first idle - the asset stage's "[assets] idle at frame"
    line - in seconds since the run started, as the lines arrive (run with a short Poll). Then passes the line on to Next."""

    IDLE = re.compile(rb'\[assets\] idle at frame (\d+)')

    def __init__(self, next_on_line=None):
        self.next_on_line = next_on_line
        self.first_frame = None
        self.idle = None
        self.idle_frame = None

    def __call__(self, line, seconds):
        if self.first_frame is None and line.startswith(b'[shader] cache:'):
            self.first_frame = seconds
        if self.idle is None:
            idle = self.IDLE.match(line)
            if idle:
                self.idle = seconds
                self.idle_frame = int(idle.group(1))
        if self.next_on_line:
            self.next_on_line(line, seconds)


# How often a run whose time to idle the timings print reads its output (LineTimes). A line is timed by the read that found
# it (run's time.perf_counter): the engine's log lines reach the file unbuffered (stderr), so the figure is within about this
# of the host's own, and two lines that arrive between two reads, as a Blank run's frames 1 and 2 may, are 0 ms apart; the
# timings print it beside each figure.
TIMED_POLL = 0.005


def git(*arguments):
    return output_of(['git', '-C', ROOT, *arguments])


def remove_tree(path):
    """Deletes the directory Path with everything in it, read-only files included (git makes its objects
    read-only, and a scratch copy is a git repository). Nothing when it does not exist."""
    def make_writable_and_retry(function, failed, *_):
        try:
            os.chmod(failed, stat.S_IWRITE)
            function(failed)
        except OSError:
            pass

    if not Path(path).exists():
        return
    if sys.version_info >= (3, 12):
        shutil.rmtree(path, onexc=make_writable_and_retry)
    else:
        shutil.rmtree(path, onerror=make_writable_and_retry)


_DCC_FIXTURES = []


def editor_state_files(project_dir):
    """What the editor remembers of the project at Project_Dir for its user (<project>/Local/Editor: its panels, its browser's folder,
    the saved searches): the files by their path there, each with its size and the time it was written."""
    folder = Path(project_dir) / 'Local' / 'Editor'
    files = ((file.relative_to(folder).as_posix(), file.stat()) for file in sorted(folder.rglob('*')) if file.is_file())
    return {name: (info.st_size, info.st_mtime_ns) for name, info in files}


def dcc_fixtures():
    """Tools/Verify/DccFixtures.py as a module, imported once, after sys.dont_write_bytecode is set (no __pycache__ in the tree,
    as nightly_relative imports RelativePerf.py): the DCC stage's writer (M9c piece V)."""
    if not _DCC_FIXTURES:
        sys.dont_write_bytecode = True
        spec = importlib.util.spec_from_file_location('frt_dcc_fixtures', DCC_FIXTURES)
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        _DCC_FIXTURES.append(module)
    return _DCC_FIXTURES[0]


# ---------------------------------------------------------------------------------------------------------
# Images: PFM (the linear HDR capture) parsed here; PNG compared as bytes only

def read_pfm(path):
    """(width, height, channels, floats) of a PFM file: "PF" (RGB) or "Pf" (grey), a negative scale for
    little-endian data, rows bottom to top."""
    data = Path(path).read_bytes()
    tokens = []
    position = 0
    while len(tokens) < 4:
        while position < len(data) and data[position:position + 1].isspace():
            position += 1
        start = position
        while position < len(data) and not data[position:position + 1].isspace():
            position += 1
        if start == position:
            raise ValueError(f'{path}: not a PFM file')
        tokens.append(data[start:position].decode('ascii', errors='replace'))
    position += 1   # the single whitespace character after the scale
    kind, width, height, scale = tokens[0], int(tokens[1]), int(tokens[2]), float(tokens[3])
    if kind not in ('PF', 'Pf'):
        raise ValueError(f'{path}: not a PFM file')
    channels = 3 if kind == 'PF' else 1
    count = width * height * channels
    if len(data) - position < count * 4:
        raise ValueError(f'{path}: truncated')
    floats = array.array('f')
    floats.frombytes(data[position:position + count * 4])
    if (scale < 0) != (sys.byteorder == 'little'):
        floats.byteswap()
    return width, height, channels, floats


def compare_pfm(capture, baseline):
    """(relative RMSE, max abs difference, size text) of two PFM files; raises ValueError when they cannot
    be compared."""
    w1, h1, c1, a = read_pfm(capture)
    w2, h2, c2, b = read_pfm(baseline)
    if (w1, h1, c1) != (w2, h2, c2):
        raise ValueError(f'the capture is {w1}x{h1}, the baseline {w2}x{h2} (display scaling or window size '
                         f'changed? then record the baselines again)')
    error = 0.0
    reference = 0.0
    largest = 0.0
    for x, y in zip(a, b):
        d = x - y
        error += d * d
        reference += y * y
        if abs(d) > largest:
            largest = abs(d)
    if not (math.isfinite(error) and math.isfinite(reference)):
        raise ValueError('non-finite values in the capture or the baseline')
    relative = math.sqrt(error / reference) if reference > 0.0 else (0.0 if error == 0.0 else math.inf)
    return relative, largest, f'{w1}x{h1}'


def design_target_figures(lines):
    """The design-target step's report of FRT_PERF_FIGURES rows (Lines: one JSON object each, BenchmarkBudget.h's
    ReportFigure schema): (timings, rows). Every figure goes into the timings, with its design target met or MISSED
    where it has one (spec); a test that reports both PeakCpuMB and ResidentCpuMB also gets design 8.7's ratio, met when
    the peak is at most PEAK_TO_RESIDENT_TARGET times a resident charge above 0 (the test's own note says the same).
    A figure whose "better" is "higher" meets its target at or above it. Rows: the verdicts alone, for the step's
    detail, each led by its test's suite, since both loads report the same names (LoadMs and the rest)."""
    timings, rows, memory = [], [], {}
    for line in lines:
        try:
            figure = json.loads(line)
        except ValueError:
            continue
        if not isinstance(figure, dict) or figure.get('value') is None:
            continue
        value, spec = figure['value'], figure.get('spec')
        test, name, unit = figure.get('test', '?'), figure.get('name', '?'), figure.get('unit', '')
        suite = test.split('.')[0]
        if name in ('PeakCpuMB', 'ResidentCpuMB'):
            memory.setdefault(test, {})[name] = value
        if spec is None:
            timings.append((f'design target, {test} {name}', f'{value:.3f} {unit}'))
            continue
        verdict = 'met' if (value >= spec if figure.get('better') == 'higher' else value <= spec) else 'MISSED'
        timings.append((f'design target, {test} {name}', f'{value:.3f} {unit} (design target {spec:g}: {verdict})'))
        rows.append(f'{suite} {name} {value:.1f} {unit} ({verdict} {spec:g})')
    for test, figures in memory.items():
        if len(figures) != 2:
            continue
        peak, resident = figures['PeakCpuMB'], figures['ResidentCpuMB']
        verdict = 'met' if resident > 0 and peak <= PEAK_TO_RESIDENT_TARGET * resident else 'MISSED'
        ratio = f'{peak / resident:.3f}' if resident > 0 else 'undefined (nothing resident)'
        timings.append((f'design target, {test} PeakCpuMB / ResidentCpuMB',
                        f'{ratio} (design target {PEAK_TO_RESIDENT_TARGET:g}: {verdict})'))
        rows.append(f'{test.split(".")[0]} peak / resident {ratio} ({verdict} {PEAK_TO_RESIDENT_TARGET:g})')
    return timings, rows


def same_bytes(a, b):
    return Path(a).read_bytes() == Path(b).read_bytes()


# ---------------------------------------------------------------------------------------------------------
# The gate

class Gate:
    def __init__(self, options):
        self.options = options
        self.mode = 'quick' if options.quick else ('nightly' if options.nightly else 'full')
        self.record = options.record_baselines
        self.tolerance = options.pt_tolerance
        # After every editor and game run's own arguments, outside a capture's recipe: --visible shows its window.
        self.window_arguments = ['-Automation:Visible=1'] if getattr(options, 'visible', False) else []
        self.baselines = Path(options.baselines) if options.baselines else ROOT / 'Local' / 'Verify' / 'Baselines'
        self.run_dir = ROOT / 'Local' / 'Verify' / 'Last'
        self.logs = self.run_dir / 'Logs'
        engine_hash = hashlib.sha1(os.path.normcase(str(ROOT)).encode('utf-8')).hexdigest()[:8]
        self.package_root = Path(tempfile.gettempdir()) / ('frtv-' + engine_hash)
        self.scratch_root = Path(tempfile.gettempdir()) / ('frts-' + engine_hash)
        self.results = []    # (name, status, seconds, detail)
        self.timings = []    # (what, text)
        self.broken = set()  # what failed and so cannot be used: ('engine', config), (template, config)
        self.left_out = set()  # what a step --steps left out would have made (step's Makes): not this run's, so not used
        self.gpu = None
        self.step_number = 0
        # (what, files, records, scan ms, BuildWorld wait ms) of every host start that logged its initial scan.
        self.initial_scans = []
        # --steps: the fnmatch patterns of the steps to run (empty: all of the mode's).
        self.only = step_patterns(getattr(options, 'steps', None))
        # Those of them that named a step of the mode, run or skipped (selected, skip); run() fails each of the others.
        self.named = set()
        # M8 (piece V8): what each template's in-place runs find in the run's shared DDC (Last/DDC, emptied at the start):
        # 'empty' until one of its runs built its assets into it, 'warm' from then on, None once a run of it failed before
        # its builds were checked, or a run whose builds nothing compares with this state ran over it while it was 'empty'
        # (note_untracked_ddc_run): what those left there is unknown. check_shared_ddc_builds reads and moves it.
        self.ddc_warmth = {name: 'empty' for name in TEMPLATES}
        # (what, seconds) of the last take_capture's run, for a pair that differs (empty_and_warm_ddc).
        self.last_capture_seconds = None
        # Every editor and game run of this verify, as (its step, which of the step's runs): None until its "[assets] sync
        # loads:" line was checked, then that line's names of phases and its text. A step names the runs it must make (step's
        # Runs) before it makes them, so one that never started is here too, as None (sync_load_runs).
        self.host_runs = {}
        self.current_step = ''
        self.current_host = None
        # Where the last such run's output is: (its log, the byte its command line starts at), what check_sync_loads reads.
        self.host_output = None

        env = dict(os.environ)
        # Never the user's own; every process gets a directory of its own below this one (env_for).
        env['FRT_USER_DATA_DIR'] = str(self.run_dir / 'UserData')
        # One derived-data cache for every process of the run, never the machine's (and not below a
        # process's own user-data directory): emptied with run_dir at the start, so the first editor start
        # compiles every shader and the later ones read them back - which check_shader_cache checks, and
        # under which the captures must still match their baselines byte for byte.
        self.ddc_dir = self.run_dir / 'DDC'
        env['FRT_DDC_DIR'] = str(self.ddc_dir)
        # The [shader] cache: line of every editor or game start that printed one, per configuration, in
        # the order they ran: (what, hits, compiled, milliseconds).
        self.shader_starts = {}
        # The templates find the engine they are in; an override would send them to another one.
        env.pop('FRT_ENGINE_DIR', None)
        # Only the 'Core-Test GPU tests' step sets FRT_GPU_TESTS (M8 decision 40): one left in the shell would run the
        # hardware-adapter *GpuTest* tests in every Core-Test step, a --quick run's too, outside the caller's GPU lock.
        env.pop('FRT_GPU_TESTS', None)
        # GoogleTest reads its flags from the environment too: a GTEST_FILTER, GTEST_REPEAT or
        # GTEST_SHARD_* left in the shell would run a subset of Core-Test, and the gate would pass on it.
        for key in [key for key in env if key.upper().startswith('GTEST_')]:
            env.pop(key)
        self.env = env

    def env_for(self, log):
        """The environment of the process whose output goes to Log: FRT_USER_DATA_DIR is a directory of its
        own, new and empty, named after the log. What one process writes there - the editor's state, a
        game's settings and captures, the engine registry - would otherwise reach every later one, and a
        step's result would depend on which steps ran before it, and differ when it runs alone or after a
        step that did not run."""
        user_data = self.run_dir / 'UserData' / Path(log).stem
        shutil.rmtree(user_data, ignore_errors=True)
        user_data.mkdir(parents=True, exist_ok=True)
        return dict(self.env, FRT_USER_DATA_DIR=str(user_data))

    # ---- bookkeeping ----

    def log_path(self, name):
        self.step_number += 1
        return self.logs / f'{self.step_number:02d}-{log_name(name)}.log'

    def report(self, name, status, seconds, detail=''):
        self.results.append((name, status, seconds, detail))
        time_text = f'{seconds:7.1f} s' if seconds is not None else ' ' * 9
        print(f'[verify] {name:<40} {status:<16} {time_text}  {detail}', flush=True)

    # The steps --steps never leaves out: what every other step runs with (the generates and builds), and the last check.
    ALWAYS_RUN = ('generate *', 'build *', 'git status')

    def note_named(self, name):
        """The --steps patterns that name the step Name (fnmatch, case-sensitive), noted in named."""
        patterns = [pattern for pattern in self.only if fnmatch.fnmatchcase(name, pattern)]
        self.named.update(patterns)
        return patterns

    def selected(self, name):
        """Whether the step Name runs: always without --steps; with it, when a pattern names it (fnmatch, case-sensitive) or
        it is one of ALWAYS_RUN."""
        return not self.only or bool(self.note_named(name)) or any(fnmatch.fnmatchcase(name, pattern) for pattern in self.ALWAYS_RUN)

    def unnamed_steps(self):
        """M9a: each --steps pattern that named no step of the mode reported FAILED, after the last step. Such a pattern
        (a typo, a case slip, a step of another mode, an exact name holding the ',' that separates patterns) would
        otherwise leave out every step it was meant to run and still pass."""
        for pattern in self.only:
            if pattern not in self.named:
                self.report(f'--steps {pattern!r}', 'FAILED', None, f'names no step of the {self.mode} mode (fnmatch, '
                            f'case-sensitive; a comma separates patterns, so a name holding one needs a * there)')

    def step(self, name, function, *arguments, needs=(), makes=(), runs=()):
        """Runs Function(log, *Arguments), which returns a detail text or raises StepFailed; returns whether it ran and
        passed. Makes: what it makes that later steps' Needs name (a package: (template, config)). A step that fails or does
        not run puts it into broken; one --steps leaves out reports "left out" and puts it into left_out. A step that needs
        either reports "not run" rather than use what an earlier run of verify left behind (a package in the package root,
        which no run empties). Runs: the editor and game runs it makes when it passes, each as run_host's Part ('' for a
        step's only one), which sync_load_runs then expects, unless --steps leaves the step out."""
        if not self.selected(name):
            self.report(name, 'left out', None, '--steps')
            self.left_out.update(makes)
            return False
        self.current_step = name
        for part in runs:
            self.host_runs.setdefault((name, part))
        missing = [what for what in needs if what in self.broken or what in self.left_out]
        if missing:
            self.report(name, 'not run', None, 'needs ' + ', '.join(' '.join(what) + (' (left out)' if what in self.left_out else '')
                                                                   for what in missing))
            self.broken.update(makes)
            return False
        log = self.log_path(name)
        start = time.monotonic()
        try:
            detail = function(log, *arguments)
            self.report(name, 'ok', time.monotonic() - start, detail or '')
            return True
        except StepFailed as failure:
            self.report(name, 'FAILED', time.monotonic() - start, str(failure))
            if log.exists():
                print(f'           log: {log}')
            self.broken.update(makes)
            return False
        except Exception as error:   # a bug here, or the machine: the step fails, the gate goes on
            self.report(name, 'FAILED', time.monotonic() - start, f'{type(error).__name__}: {error}')
            self.broken.update(makes)
            return False

    def skip(self, name, why):
        # A step the mode skips is still one a pattern names: it is in the summary, as skipped.
        self.note_named(name)
        self.report(name, why, None)

    def run_host(self, command, log, part='', **options):
        """run for one editor or game run of the current step, in place, on a scratch copy, headless or packaged: Command with
        SYNC_LOAD_ARGUMENTS after it, noted in host_runs as Part of the step, unchecked until check_sync_loads read its output.
        Every start of an editor or a game goes through here."""
        self.current_host = (self.current_step, part)
        self.host_runs[self.current_host] = None
        self.host_output = (log, Path(log).stat().st_size if Path(log).exists() else 0)
        return run([*command, *SYNC_LOAD_ARGUMENTS], log, **options)

    # ---- builds ----

    def generate(self, log, *arguments):
        """FRT.bat generate, with the generation options this checkout remembers. FRT.bat build generates
        only a missing solution, and Premake adds source files by glob when it generates, so without this a
        branch whose solution predates its new sources (a new test file, a new project) would build and
        test without them, and pass."""
        code, _ = run([FRT, 'generate', *arguments], log, cwd=ROOT, env=self.env_for(log), timeout=GENERATE_TIMEOUT)
        if code != 0:
            errors = tail(log, lines=3, pattern=r'error|failed|cannot')
            raise StepFailed(('timed out; ' if code is None else '') +
                             ('; '.join(errors) if errors else f'exit code {code}'))

    def generate_engine(self):
        if not self.step('generate engine', self.generate):
            self.broken.add(('generate', 'engine'))

    def generate_template(self, name):
        project = ROOT / 'Templates' / name / f'{name}.frtproject'
        if not self.step(f'generate {name}', self.generate, f'--project={project}'):
            self.broken.add(('generate', name))

    def build(self, log, *arguments, env=None):
        """FRT.bat build with Arguments, retried when the compiler crashed (FLAKY_COMPILER). Env: the
        environment of every attempt; by default each gets a new user-data directory (env_for)."""
        retries = []
        for attempt in range(BUILD_ATTEMPTS):
            since = log.stat().st_size if log.exists() else 0
            code, _ = run([FRT, 'build', *arguments], log, cwd=ROOT, env=env or self.env_for(log), timeout=BUILD_TIMEOUT)
            if code == 0:
                return f'after {len(retries)} retr{"y" if len(retries) == 1 else "ies"} ({", ".join(retries)})' \
                    if retries else ''
            if code is None:
                raise StepFailed(f'timed out after {BUILD_TIMEOUT / 60:g} min and was killed (a hung compiler, '
                                 f'MSBuild node or Premake?)' + (f'; retried before: {", ".join(retries)}'
                                                                if retries else ''))
            with open(log, 'rb') as f:
                f.seek(since)
                flaky = FLAKY_COMPILER.search(f.read())
            if not flaky or attempt + 1 == BUILD_ATTEMPTS:
                break
            retries.append(flaky.group(1).decode('ascii'))
        errors = tail(log, since, lines=4, pattern=r'\berror\b|\bfailed\b')
        raise StepFailed('; '.join(errors) if errors else f'exit code {code}')

    def build_engine_step(self, log, config):
        """FRT.bat build of the engine in Config (build), which builds the whole solution, the frozen templates
        (FROZEN_TEMPLATES) among them: their output lines must be in this build's part of Log, so a solution that lost
        them, or a build that skipped them, fails the step instead of leaving the ABI's compile test unrun."""
        since = log.stat().st_size if log.exists() else 0
        retries = self.build(log, f'--config={config}')
        with open(log, 'rb') as f:
            f.seek(since)
            text = f.read().decode('utf-8', errors='replace')
        missing = [name for name in FROZEN_TEMPLATES if not re.search(r'\b' + re.escape(name) + r'\.vcxproj -> ', text)]
        if missing:
            raise StepFailed(f'{" and ".join(missing)} not built: the game module ABI\'s compile test (the previous ABI\'s '
                             f'template code, Core-Test/FrozenTemplates) did not run')
        return ', '.join(filter(None, (retries, f'with {" and ".join(FROZEN_TEMPLATES)}')))

    def build_engine(self, config):
        if not self.step(f'build engine ({config})', self.build_engine_step, config, needs=[('generate', 'engine')]):
            self.broken.add(('engine', config))

    def build_template(self, name, config):
        project = ROOT / 'Templates' / name / f'{name}.frtproject'
        if not self.step(f'build {name} ({config})', self.build, f'--project={project}', f'--config={config}',
                         needs=[('generate', name), ('engine', config)]):
            self.broken.add((name, config))

    # ---- Core-Test and the lints ----

    def core_test(self, log, config):
        exe = BINARIES / f'Core-Test-{config}-Default.exe'
        if not exe.exists():
            raise StepFailed(f'no {exe.name}')
        report = self.gtest_report(log)
        code, seconds = run([exe, '--gtest_brief=1', *self.gtest_output(report)], log, cwd=ROOT, env=self.env_for(log),
                            timeout=TEST_TIMEOUT)
        text = Path(log).read_bytes().decode('utf-8', errors='replace')
        passed = re.findall(r'\[  PASSED  \] (\d+) test', text)
        skipped = re.findall(r'\[  SKIPPED \] (\d+) test', text)
        disabled = re.findall(r'YOU HAVE (\d+) DISABLED TEST', text)
        counts = f'{passed[-1] if passed else 0} passed'
        if skipped:
            counts += f', {skipped[-1]} skipped'
        if disabled:
            counts += f', {disabled[-1]} disabled'
        self.timings.append((f'Core-Test {config}', f'{seconds:.1f} s'))
        # Whether or not the suite passed (M9a decision 56, N8's request): a failing test would otherwise hide a gate test
        # renamed, removed or DISABLED_ in the same change until the failure is fixed.
        problems = self.gate_list_problems(exe, log)
        gate = ''.join('; ' + problem for problem in problems)
        if code != 0:
            raise StepFailed(self.failed_run(code, counts, text, report) + gate)
        if report is not None:
            report.unlink(missing_ok=True)
        if problems:
            raise StepFailed(counts + gate)
        return counts

    @staticmethod
    def gtest_report(log):
        """Where a Core-Test step's run writes GoogleTest's JSON report (--gtest_output=json:<file>): beside Log, as its test
        listing is, kept when the step fails; None where GoogleTest cannot write it, and the step asks for none. Any earlier
        report there is removed first, so a report read after the run is that run's own. GoogleTest's posix::FOpen
        (gtest-port.h) widens the path's bytes one by one (a codecvt of the "C" locale) before _wfopen, and Core-Test's
        argv is UTF-8 (Utf8CodePage.manifest): a path with any non-ASCII character - a checkout under D:\\Ігри, which
        FRT.bat takes (README) - names a folder that does not exist, and GoogleTest logs FATAL "Unable to open file" after
        the run's totals and aborts (exit code 3), failing a green suite. Without a report the log's own lines tell what
        the report would (failed_run)."""
        report = Path(log).with_suffix('.json')
        report.unlink(missing_ok=True)
        return report if str(report).isascii() else None

    @staticmethod
    def gtest_output(report):
        """The switch that asks GoogleTest for its JSON report at Report (gtest_report), none when Report is None."""
        return [] if report is None else [f'--gtest_output=json:{report}']

    @staticmethod
    def gtest_report_document(report):
        """GoogleTest's JSON report at Report, parsed; None when there is none or it does not parse: the run ended before
        GoogleTest wrote it, or while it did."""
        try:
            document = json.loads(Path(report).read_bytes().decode('utf-8', errors='replace'))
        except (OSError, ValueError):
            return None
        return document if isinstance(document, dict) and isinstance(document.get('testsuites'), list) else None

    @classmethod
    def failed_run(cls, code, counts, text, report):
        """What a Core-Test step says of its run that failed: exit code Code (None: it timed out and was killed), Counts its
        totals as the log Text has them, Report its JSON report. Both steps run --gtest_brief=1 with --gtest_output=json
        wherever GoogleTest can write the report (gtest_report). GoogleTest writes it at the end of the run, right after
        the brief printer's totals ("[==========] <n> tests
        from <m> test suites ran.", "[  PASSED  ] <n> tests."), so a report is the sign that the run completed, and the
        failed tests and their number are the report's (report_failed_names). A run that did not - an frt_assert's
        breakpoint or a stack overflow, which GoogleTest's SEH handler passes on, a fail-fast, an abort, the timeout's
        kill - ended without its summary, and its exit code is the only sign of how: the step says so, keeps the code and
        names the tests the run's own lines say failed before it (own_failed_names), with no count or totals from the log.
        The brief printer never prints a "[  FAILED  ] <n> test(s), listed below:" summary or a failed count: one in the
        log is a child Core-Test's that a failure message quotes, so none is ever read. A completed run's exit code other
        than RUN_ALL_TESTS' 1 (a crash after the summary) is kept too. Report None: the step asked for no report
        (gtest_report: GoogleTest could not write it there), and the log's own lines say both whether the run completed
        (own_totals) and what failed (own_failed_names; a failure outside a suite's tests, which the brief log shows only
        as its message, goes unnamed there)."""
        exit_text = 'killed' if code is None else f'exit code {code}'
        timed_out = 'timed out; ' if code is None else ''
        document = None if report is None else cls.gtest_report_document(report)
        if document is not None:
            names = cls.report_failed_names(document)
        else:
            names = cls.own_failed_names(text)
            if report is not None or not cls.own_totals(text):
                return (timed_out + f'ended without its summary ({exit_text})' +
                        (f'; {len(names)} failed before that: ' + ', '.join(names[:5]) if names else ''))
        if not names:
            return timed_out + counts + f', {exit_text}'
        return (timed_out + counts + f', {len(names)} failed: ' + ', '.join(names[:5]) +
                ('' if code == 1 else f'; {exit_text}'))

    @staticmethod
    def report_failed_names(document):
        """The failed tests GoogleTest's JSON report Document names, each once, in its order: Suite.Test, as --gtest_filter
        names them (a typed suite's Prefix/<n> and a parameterized test's /<name> included); a failure outside a suite's
        tests (its SetUpTestSuite or TearDownTestSuite, or the report's NonTestSuiteFailure for an environment's) as the
        suite's name and "(outside its tests)". The report holds only the run's own tests: a child Core-Test's output that
        a failure message quotes is text in that message there."""
        names = []
        for suite in document['testsuites']:
            if not isinstance(suite, dict):
                continue
            for test in suite.get('testsuite') or []:
                if isinstance(test, dict) and test.get('failures'):
                    names.append(f"{suite.get('name')}.{test['name']}" if test.get('name') else
                                 f"{suite.get('name')} (outside its tests)")
        return list(dict.fromkeys(names))

    # A test's start and end as GoogleTest's printers write them: "[ RUN      ] Suite.Test", which only the unbriefed
    # printer writes, and "[  FAILED  ] Suite.Test (<n> ms)" (both printers; "[       OK ]" and "[  SKIPPED ]" ends only
    # the unbriefed one), a typed or parameterized test's ", where ..." comment before the time. The summaries' lists
    # ("[  FAILED  ] Suite.Test" under "listed below:") have no time.
    GTEST_TEST_START = re.compile(r'\[ RUN      \] ([A-Za-z_][^\s,]*\.[^\s,]+)\s*')
    GTEST_TEST_END = re.compile(r'\[(  FAILED  |       OK |  SKIPPED )\] ([A-Za-z_][^\s,]*\.[^\s,]+)(?:, where .*)? \(\d+ ms\)\s*')

    @classmethod
    def own_failed_names(cls, text):
        """The tests a brief run's own lines in Text say failed, each once, in order: its "[  FAILED  ] Suite.Test (<n> ms)"
        lines, for a run that ended before its report or was asked for none. A failure message may quote a child
        Core-Test's whole unbriefed output (GeometryPoolListenerTest and TexturePoolListenerTest stream it into theirs),
        whose test ends look the same; but the unbriefed printer opens each test with "[ RUN      ] Suite.Test", which the
        brief one never prints, so an end whose start the text holds is the child's. A DISABLED_ test is never the run's
        own either: Verify never asks for those."""
        started, names = {}, []
        for line in text.splitlines():
            start = cls.GTEST_TEST_START.fullmatch(line)
            if start:
                started[start.group(1)] = started.get(start.group(1), 0) + 1
                continue
            end = cls.GTEST_TEST_END.fullmatch(line)
            if not end:
                continue
            kind, name = end.groups()
            if started.get(name):
                started[name] -= 1
            elif kind == '  FAILED  ' and not cls.gtest_disabled(name):
                names.append(name)
        return list(dict.fromkeys(names))

    # A run's start and its totals as GoogleTest's printers write them: "[==========] Running <n> tests from <m> test
    # suites.", which only the unbriefed printer writes, and "[==========] <n> tests from <m> test suites ran." (both; the
    # same counts, "1 test" and "1 test suite" singular), " (<t> ms total)" after it.
    GTEST_RUN_START = re.compile(r'\[==========\] Running (\d+ tests? from \d+ test suites?)\.\s*')
    GTEST_RUN_TOTALS = re.compile(r'\[==========\] (\d+ tests? from \d+ test suites?) ran\.(?: \(\d+ ms total\))?\s*')

    @classmethod
    def own_totals(cls, text):
        """Whether a brief run's own lines in Text hold its totals, which GoogleTest prints when the run completed: for a run
        asked for no report (gtest_report). A child Core-Test's unbriefed output that a failure message quotes holds totals
        too, but the unbriefed printer opens each run with "[==========] Running <n> tests from <m> test suites.", which
        the brief one never prints: totals that a start of the same counts opens are the child's, and a crashed child's
        start, which has none, takes no others."""
        started = {}
        for line in text.splitlines():
            start = cls.GTEST_RUN_START.fullmatch(line)
            if start:
                started[start.group(1)] = started.get(start.group(1), 0) + 1
                continue
            totals = cls.GTEST_RUN_TOTALS.fullmatch(line)
            if not totals:
                continue
            if not started.get(totals.group(1)):
                return True
            started[totals.group(1)] -= 1
        return False

    def core_test_gpu(self, log, config):
        """M8 decision 40: Config's Core-Test over GPU_TESTS_FILTER with FRT_GPU_TESTS=1, under the caller's GPU lock. It
        lists the tests the filter names (the DISABLED_ ones apart), runs them and fails when one fails or skips (a GPU
        test that skips under FRT_GPU_TESTS=1 measured nothing) or when fewer ran than are listed - 0 while any is
        compiled. With none compiled (D8 found that DirectStorage writes through WARP, so every GPU-destination test runs
        in the normal suite) it says "0 GPU tests (none compiled)" and passes."""
        exe = BINARIES / f'Core-Test-{config}-Default.exe'
        if not exe.exists():
            raise StepFailed(f'no {exe.name}')
        listed = self.list_tests(exe, GPU_TESTS_FILTER)
        if listed is None:
            raise StepFailed(f'{exe.name} --gtest_list_tests --gtest_filter={GPU_TESTS_FILTER} failed')
        enabled = [name for name in listed if not any(part.startswith('DISABLED_') for part in name.split('.'))]
        disabled = f', {len(listed) - len(enabled)} disabled' if len(listed) > len(enabled) else ''
        Path(log).write_text(f'{GPU_TESTS_FILTER} lists {len(enabled)} enabled test(s){disabled}:\n'
                             + ''.join(f'  {name}\n' for name in listed), encoding='utf-8')
        if not enabled:
            return f'0 GPU tests (none compiled){disabled}'
        env = dict(self.env_for(log), FRT_GPU_TESTS='1')
        report = self.gtest_report(log)
        code, _ = run([exe, '--gtest_brief=1', f'--gtest_filter={GPU_TESTS_FILTER}', *self.gtest_output(report)], log,
                      cwd=ROOT, env=env, timeout=TEST_TIMEOUT)
        text = Path(log).read_bytes().decode('utf-8', errors='replace')
        passed = re.findall(r'\[  PASSED  \] (\d+) test', text)
        skipped = re.findall(r'\[  SKIPPED \] (\d+) test', text)
        ran = int(passed[-1]) if passed else 0
        counts = f'{ran} of {len(enabled)} GPU test(s) passed{disabled}'
        if code != 0:
            raise StepFailed(self.failed_run(code, counts, text, report))
        if report is not None:
            report.unlink(missing_ok=True)
        if skipped and int(skipped[-1]) > 0:
            raise StepFailed(f'{counts}, {skipped[-1]} skipped: a GPU test that skips under FRT_GPU_TESTS=1 measured nothing')
        if ran != len(enabled):
            raise StepFailed(f'{counts}: {len(enabled)} listed, {ran} ran')
        return counts

    def gate_list_problems(self, exe, log):
        """What Exe's test list says against the gate's lists: empty when every REGISTRY_GATE_TESTS pattern names an
        enabled test (the golden dumps, the query fuzz test and the 10k registry budgets must run in every Core-Test
        step, so a rename or a DISABLED_ fails the step) and every NIGHTLY_REGISTRY_FILTER pattern names a test, the
        DISABLED_ ones included (a renamed benchmark would otherwise surface only at the nightly, after the merges), else
        one text per problem. core_test asks whether or not the suite passed (M9a decision 56 and the brief's gate-list
        hygiene): a change that renames a test either list names fails here at once, even while another test fails, so
        it keeps the name or carries the Verify.py hunk. The list is read once, unfiltered, and
        matched here (gtest_pattern): a suite that failed to start, crashing or hanging before its first test, fails
        that one listing too, which is named once, with its exit code, after at most LIST_TIMEOUT, and blames no pattern;
        its output stays beside Log."""
        listing = Path(log).with_suffix('.tests')
        listing.unlink(missing_ok=True)
        code, _ = run([exe, '--gtest_list_tests'], listing, cwd=ROOT, env=self.env_for(log), timeout=LIST_TIMEOUT)
        if code != 0:
            return [f'its test list could not be read (--gtest_list_tests: '
                    f'{f"timed out after {LIST_TIMEOUT} s" if code is None else f"exit code {code}"}; {listing})']
        tests = self.test_names(listing.read_bytes().decode('utf-8', errors='replace'))
        listing.unlink(missing_ok=True)
        enabled = [name for name in tests if not self.gtest_disabled(name)]
        missing = [pattern for pattern, match in ((p, self.gtest_pattern(p).fullmatch) for p in REGISTRY_GATE_TESTS)
                   if not any(map(match, enabled))]
        # The nightly's patterns name DISABLED_ benchmarks too (it runs them): any compiled test counts, as in
        # missing_nightly_patterns, which judges Release's executable at the nightly itself.
        nightly = [pattern for pattern, match in ((p, self.gtest_pattern(p).fullmatch) for p in NIGHTLY_REGISTRY_FILTER.split(':'))
                   if not any(map(match, tests))]
        problems = ["the gate's tests are missing or disabled: " + ', '.join(missing)] if missing else []
        if nightly:
            problems.append('the nightly\'s benchmark patterns name no test: ' + ', '.join(nightly) + ' (NIGHTLY_REGISTRY_FILTER)')
        return problems

    @staticmethod
    def test_names(listing):
        """The names (Suite.Test) a --gtest_list_tests listing's text holds, the DISABLED_ ones included; a typed or
        parameterized test's comment (# TypeParam = ..., # GetParam() = ...) dropped."""
        tests, suite = [], None
        for line in listing.splitlines():
            name = line.split('#', 1)[0].rstrip()
            if not name:
                continue
            if not line.startswith(' ') and name.endswith('.'):
                suite = name
            elif line.startswith('  ') and suite:
                tests.append(suite + name.strip())
        return tests

    @staticmethod
    def gtest_pattern(pattern):
        """GoogleTest's match of one positive --gtest_filter pattern over a full name, as a regex to fullmatch: '*' any
        text, '?' one character, everything else itself."""
        return re.compile(''.join('.*' if c == '*' else '.' if c == '?' else re.escape(c) for c in pattern))

    @staticmethod
    def gtest_disabled(name):
        """Whether GoogleTest leaves the test Name (Suite.Test) out unless asked for disabled tests: its suite's or its
        own name is DISABLED_* or */DISABLED_* (kDisableTestFilter; the second form is a parameterized prefix's)."""
        suite, _, test = name.partition('.')
        return any(part.startswith('DISABLED_') or '/DISABLED_' in part for part in (suite, test))

    def lint(self, log, script, *arguments):
        code, _ = run([sys.executable, '-I', ROOT / script, *arguments], log, cwd=ROOT, env=self.env_for(log), timeout=LINT_TIMEOUT)
        if code != 0:
            raise StepFailed(('timed out; ' if code is None else '') + '; '.join(tail(log, lines=3, pattern=r'^(STYLE|NAME)\d+ ')))
        last = tail(log, lines=1)
        return last[0].strip() if last else ''

    def line_endings(self, log):
        """FRT.bat check-line-endings: the rules live in Premake/tools.lua alone, beside setup, which fixes
        what they find. Setup must work before Python is installed, so the check is not written here."""
        code, _ = run([FRT, 'check-line-endings'], log, cwd=ROOT, env=self.env_for(log), timeout=LINT_TIMEOUT)
        text = Path(log).read_bytes().decode('utf-8', errors='replace')
        if code != 0:
            raise StepFailed(('timed out; ' if code is None else '') + '; '.join(tail(log, lines=4)))
        summary = re.findall(r'Line endings: (.*?)\.?\s*$', text, re.MULTILINE)
        return summary[-1] if summary else ''

    def check_builders(self, log):
        """FRT.bat check-builders (BUILD003): every builder whose sources changed since the hash committed with
        its version has a new version GUID and the new hash recorded. Lua in Premake/tools.lua, beside the
        builder-hashes step every build runs, so the hash is computed in one place."""
        code, _ = run([FRT, 'check-builders'], log, cwd=ROOT, env=self.env_for(log), timeout=LINT_TIMEOUT)
        text = Path(log).read_bytes().decode('utf-8', errors='replace')
        if code != 0:
            problems = re.findall(r'^(BUILD003 \S+|\S+ \(Core/Source/Assets/BuilderVersions\.inl:\d+\))', text, re.MULTILINE)
            raise StepFailed(('timed out; ' if code is None else '') +
                             ('; '.join(problems[:3]) if problems else '; '.join(tail(log, lines=3))))
        summary = re.findall(r'Builders: (.*?)\.?\s*$', text, re.MULTILINE)
        return summary[-1] if summary else ''

    # ---- AssetTool ----

    def assets_json(self, log, command, expected_code, timeout=BUILD_TIMEOUT):
        """Runs Command, an FRT.bat assets command with --json, the way a script runs it: standard output to a
        file of its own, standard error to Log. Raises StepFailed unless it exits with Expected Code and every
        line of its standard output is one JSON object - nothing else, not a line from Premake or from a build
        of AssetTool (those belong on standard error). Returns the objects."""
        output = Path(log).with_suffix('.stdout')
        code, _ = run(command, log, cwd=ROOT, env=self.env_for(log), timeout=timeout, stdout=output)
        text = output.read_bytes().decode('utf-8', errors='replace')
        if code != expected_code:
            raise StepFailed(('timed out; ' if code is None else f'exit code {code}, not {expected_code}; ') +
                             '; '.join(tail(log, lines=3) + text.splitlines()[:2]))
        objects = []
        for line in text.splitlines():
            try:
                value = json.loads(line)
            except ValueError as error:
                raise StepFailed(f'standard output has a line that is no JSON: {line[:80]!r} ({error})')
            if not isinstance(value, dict):
                raise StepFailed(f'standard output has a line that is no JSON object: {line[:80]!r}')
            objects.append(value)
        return objects

    def assets_newguid(self, log):
        """FRT.bat assets newguid 3 --json: exit code 0, and standard output is three lines, each a JSON object
        with the stable fields "guid" (32 lowercase hex digits, all different) and "cpp"."""
        objects = self.assets_json(log, [FRT, 'assets', 'newguid', '3', '--json'], 0)
        if len(objects) != 3:
            raise StepFailed(f'{len(objects)} lines of standard output instead of 3')
        for value in objects:
            if not isinstance(value.get('guid'), str) or not re.fullmatch(r'[0-9a-f]{32}', value['guid']) or \
                    not isinstance(value.get('cpp'), str):
                raise StepFailed(f'no "guid" and "cpp" in {json.dumps(value)[:80]}')
        if len({value['guid'] for value in objects}) != 3:
            raise StepFailed('the same GUID twice')
        return '3 GUIDs as JSON lines'

    # The text of an argument that cmd.exe would change on its way from Premake to AssetTool unless it is
    # escaped for it: variables (%OS% is set everywhere), carets, &, quotes - one after backslashes - a
    # pipe, redirections, parentheses, !NAME! and non-ASCII text.
    CMD_SPECIAL_ARGUMENT = '%OS% 50%% ^caret& "quoted" back\\"slash (a|b) <c> !OS! ї 资产'

    def assets_arguments(self, log):
        """How FRT.bat assets hands its arguments to AssetTool:
          - -Project=<file or directory>, AssetTool's own spelling of --project, names the project (here
            Templates/Blank, which lock locks and lets go of at once, as its input is empty);
          - an argument reaches AssetTool with its text unchanged, through the cmd.exe that Premake starts
            it with: help '<CMD_SPECIAL_ARGUMENT>' --json exits with 2 and names that text in its error.
            Premake runs directly, with no FRT.bat: a batch file expands %NAME% itself, before Premake gets
            to the text, as it does for every command."""
        locked = self.assets_json(log, [FRT, 'assets', '-Project=Templates/Blank', 'lock', '--json'], 0)
        lock_file = str(ROOT / 'Templates' / 'Blank' / 'Local' / 'Assets' / 'Owner.lock')
        if len(locked) != 2 or locked[0].get('locked') != '/Project' or \
                os.path.normcase(locked[0].get('lockFile', '')) != os.path.normcase(lock_file):
            raise StepFailed(f'-Project= did not lock Templates/Blank: {json.dumps(locked)[:120]}')

        argument = self.CMD_SPECIAL_ARGUMENT
        refused = self.assets_json(log, [PREMAKE, f'--file={ROOT / "premake5.lua"}', 'assets', 'help', argument, '--json'], 2)
        expected = f"help: no verb '{argument}' (FRT.bat assets help lists them)"
        if len(refused) != 1 or refused[0].get('error') != expected or refused[0].get('exitCode') != 2:
            raise StepFailed(f'the argument changed on its way: {json.dumps(refused, ensure_ascii=False)[:160]}')
        return '-Project= and an argument cmd.exe would change'

    # ---- the asset registry ----

    def assets_registry_verbs(self, log):
        """Every asset registry verb of FRT.bat assets with --json over Templates/Demo, in place and read-only (--ci:
        only scan could write, and with --ci it writes nothing): each exits with 0 and prints JSON lines with its
        stable fields. The files it asks about come from a query, so nothing here names a file of the template."""
        def verb(*arguments):
            return self.assets_json(log, [FRT, 'assets', '-Project=Templates/Demo', *arguments, '--json', '--ci'], 0)

        scan = verb('scan')
        if len(scan) != 1 or scan[0].get('verb') != 'scan' or scan[0].get('writer') is not False or not scan[0].get('records'):
            raise StepFailed(f'scan --ci: {json.dumps(scan)[:160]}')
        self.check_tools_json(scan[0], 'scan --ci of Demo')   # M9c [15], [72]
        status = verb('status')
        if not any(o.get('kind') == 'summary' for o in status) or not any(o.get('kind') == 'ddc' for o in status):
            raise StepFailed(f'status: no "summary" or "ddc" line in {json.dumps(status)[:160]}')
        textures = verb('query', 'type:Texture', '--columns=$Path,Width')
        if len(textures) < 2 or not textures[-1].get('matched') or 'path' not in textures[0]:
            raise StepFailed(f'query type:Texture: {json.dumps(textures)[:160]}')
        texture = textures[0]['path']
        models = verb('query', 'type:Model', '--columns=$Path,$Dependencies')
        model = next((o['path'] for o in models if o.get('dependencies', 0) > 0), None)
        if model is None:
            raise StepFailed(f'query type:Model: no model with dependencies in {json.dumps(models)[:160]}')
        refs = verb('refs', model)
        if not refs or any(set(o) != {'from', 'target', 'resolved', 'flags', 'field', 'state'} for o in refs):
            raise StepFailed(f'refs {model}: {json.dumps(refs)[:160]}')
        referencers = verb('referencers', texture, '--transitive')
        if any(set(o) != {'path', 'type'} for o in referencers):
            raise StepFailed(f'referencers {texture} --transitive: {json.dumps(referencers)[:160]}')
        explain = verb('explain', texture)
        if len(explain) != 1 or explain[0].get('importer') != 'Texture' or not explain[0].get('chain'):
            raise StepFailed(f'explain {texture}: {json.dumps(explain)[:160]}')
        rules = verb('list-rules')
        if not rules or rules[0] != {'format': 'frt.rules.cache', 'version': 1}:
            raise StepFailed(f'list-rules: {json.dumps(rules)[:160]}')
        dump = verb('dump', 'registry', '--mount=Project')
        records = sum(1 for o in dump if o.get('kind') == 'record')
        if not records or dump[0] != {'kind': 'mount', 'mount': '/Project'}:
            raise StepFailed(f'dump registry --mount=Project: {json.dumps(dump[:2])[:160]}')
        return (f'8 verbs: {scan[0]["records"]} records (tools located 0, started 0), {textures[-1]["matched"]} textures, {len(refs)} edge(s) '
                f'of a model, {records} records dumped')

    # validate's info when a project's game module is not built or did not load (M5): its documents and its schema lock
    # (TYPE002) were not checked.
    MISSING_MODULE_INFO = re.compile(r'^game module not loaded \(')
    # What a root whose materials are not migrated reports (M7 decisions 17, 20): none may be left after M7's migrations.
    LEGACY_MATERIAL_CODES = ('MIG002', 'REF007')

    def assets_validate(self, log):
        """FRT.bat assets validate --ci over the engine (--engine) and each template, in place and read-only (design
        13.5, edit [11]): each exits with 0, which with --ci means clean - every included file has its committed meta,
        each repository's Schemas/Migrations.yml is current, nothing is a META, VCS, MIG, PATH, RULE, TYPE, DATA, ROW
        or REF error or warning; infos pass. The templates' game modules are built (the step needs them), so each must
        have loaded: validate's TYPE001 info "game module not loaded" would mean the template's documents and schema lock
        went unchecked. M7 (piece V7): no root reports MIG002 (a `.frtmat.yml` left in a migrated root, decision 20) or
        REF007 (a legacy path reference, which migrate material-refs ends) at any severity, and, as positive evidence,
        each template's frt.Material records - FRT.bat assets query type:frt.Material over it, in place and read-only -
        are its COOK_MATERIALS, every one a `.frt` document; the detail counts them. M8 (piece V8): and its frt.Texture
        records (assets query type:frt.Texture) are its COOK_TEXTURES, the texture count validate checked."""
        found = []
        for name, arguments in (('engine', ['--engine']), *((template, [f'-Project=Templates/{template}']) for template in TEMPLATES)):
            lines = self.assets_json(log, [FRT, 'assets', *arguments, 'validate', '--ci', '--json'], 0)
            summary = next((o for o in lines if o.get('kind') == 'summary'), None)
            if summary is None or not summary.get('clean') or summary.get('errors') or summary.get('warnings'):
                raise StepFailed(f'validate --ci of {name}: {json.dumps(summary or lines[:2])[:160]}')
            self.check_tools_json(summary, f'validate --ci of {name}')   # M9c [15], [72]
            unloaded = next((o for o in lines if o.get('kind') == 'problem' and o.get('code') == 'TYPE001'
                             and self.MISSING_MODULE_INFO.match(o.get('message', ''))), None)
            if unloaded is not None and name != 'engine':
                raise StepFailed(f'validate --ci of {name}: its built game module did not load: {unloaded["message"][:160]}')
            legacy = [o for o in lines if o.get('kind') == 'problem' and o.get('code') in self.LEGACY_MATERIAL_CODES]
            if legacy:
                raise StepFailed(f'validate --ci of {name}: {len(legacy)} legacy material problem(s), first: {legacy[0].get("code")} '
                                 f'{legacy[0].get("subject", "")} {legacy[0].get("message", "")[:120]} (FRT.bat assets migrate --all)')
            materials = ''
            if name in COOK_MATERIALS:
                listed = self.assets_json(log, [FRT, 'assets', *arguments, 'query', 'type:frt.Material', '--columns=$Path', '--json', '--ci'], 0)
                paths = [o['path'] for o in listed if 'path' in o]
                matched = listed[-1].get('matched') if listed else None
                if matched != COOK_MATERIALS[name] or len(paths) != matched:
                    raise StepFailed(f'{name}: {matched} frt.Material record(s) listed ({len(paths)} path(s)), not {COOK_MATERIALS[name]} '
                                     f'(COOK_MATERIALS)')
                stray = [path for path in paths if not path.endswith('.frt')]
                if stray:
                    raise StepFailed(f'{name}: {len(stray)} frt.Material record(s) not a `.frt` document, first {stray[0]} (FRT.bat assets '
                                     f'migrate --all)')
                materials = f', {matched} materials (.frt)'
            if name in COOK_TEXTURES:
                listed = self.assets_json(log, [FRT, 'assets', *arguments, 'query', 'type:frt.Texture', '--columns=$Path', '--json', '--ci'], 0)
                matched = listed[-1].get('matched') if listed else None
                if matched != COOK_TEXTURES[name]:
                    raise StepFailed(f'{name}: {matched} frt.Texture record(s) listed, not {COOK_TEXTURES[name]} (COOK_TEXTURES)')
                materials += f', {matched} textures'
            if name in COOK_MODELS:
                # M9a (piece V9): and its frt.Model records (assets query type:frt.Model) are its COOK_MODELS, the model count
                # validate checked - its glTFs, each a model since M9a.
                listed = self.assets_json(log, [FRT, 'assets', *arguments, 'query', 'type:frt.Model', '--columns=$Path', '--json', '--ci'], 0)
                matched = listed[-1].get('matched') if listed else None
                if matched != COOK_MODELS[name]:
                    raise StepFailed(f'{name}: {matched} frt.Model record(s) listed, not {COOK_MODELS[name]} (COOK_MODELS)')
                materials += f', {matched} models'
            found.append(f'{name} {summary.get("infos", 0)} info{materials}')
        return 'clean, no MIG002 or REF007, tools located 0 and started 0: ' + ', '.join(found)

    def assets_schema_check(self, log):
        """The engine's committed schema artifacts against the code (design 6.6, 6.8; Docs/Assets.md, "Types and
        reflection"): FRT.bat assets schemas --check --engine says Schemas/frt.schema.json is up to date (exit 0, state
        upToDate), and FRT.bat assets schema-lock --engine (no --update) says Schemas/Core.types.lock.yml holds with no
        TYPE002 and lists every Core type as the code has it (state upToDate; "holds" means a Core type or field was
        added without schema-lock --update --engine). Read-only: neither writes without --update or without --check."""
        schema = self.assets_json(log, [FRT, 'assets', '--engine', 'schemas', '--check', '--json'], 0)
        state = next((o.get('state') for o in schema if o.get('kind') == 'schema'), None)
        if state != 'upToDate':
            raise StepFailed(f'schemas --check --engine: Schemas/frt.schema.json is {state or "not reported"} '
                             f'(FRT.bat assets schemas --engine writes it): {json.dumps(schema)[:160]}')
        lock = self.assets_json(log, [FRT, 'assets', '--engine', 'schema-lock', '--json'], 0)
        report = next((o for o in lock if o.get('kind') == 'lock'), None)
        if report is None or report.get('state') != 'upToDate' or report.get('problems'):
            raise StepFailed(f'schema-lock --engine: Schemas/Core.types.lock.yml is {(report or {}).get("state", "not reported")} '
                             f'(FRT.bat assets schema-lock --update --engine records what was added): {json.dumps(lock)[:160]}')
        return f'frt.schema.json up to date; Core.types.lock.yml holds, {report.get("types", 0)} Core types'

    def golden_dump(self, log, name, template, arguments):
        """FRT.bat assets dump registry --text --ci for one golden dump (GOLDENS), in place, with LF line endings."""
        output = Path(log).with_suffix(f'.{name}.txt')
        command = [FRT, 'assets', *([f'-Project=Templates/{template}'] if template else []), 'dump', 'registry', '--text', '--ci', *arguments]
        code, _ = run(command, log, cwd=ROOT, env=self.env_for(log), timeout=BUILD_TIMEOUT, stdout=output)
        if code != 0:
            raise StepFailed(f'{name}: ' + ('timed out' if code is None else f'exit code {code}') + '; ' + '; '.join(tail(log, lines=2)))
        return output.read_bytes().decode('utf-8', errors='replace').replace('\r\n', '\n')

    @staticmethod
    def golden_sources(template):
        """What a golden dump reads, and nothing else (an edit of Game.ini or Engine.ini changes no dump): the engine's
        content and rule file, and a template's, with its plugins' content and rule files (mounted when they exist).
        The engine's shaders are left out: its rules exclude them from the scan (and their Bin/ is ignored output)."""
        sources = ['Core/Content', 'Core/Config/Assets.yml', ':(exclude)Core/Content/Shaders']
        if template:
            root = f'Templates/{template}'
            sources += [f'{root}/Content', f'{root}/Config/Assets.yml',
                        f':(glob){root}/Plugins/*/Content/**', f':(glob){root}/Plugins/*/Config/Assets.yml']
        return sources

    # A dump line that breaks design 1.1 G11 (the engine and the templates are clean of portable-path and rule
    # problems) or that reports an error.
    G11_PROBLEM = re.compile(r'^  problem (?:(?:PATH00[123]|RULE00[12]) |\S+ error )', re.MULTILINE)

    @classmethod
    def golden_source_status(cls, template):
        """git status of what a golden dump reads (golden_sources), ignored files included: a file .gitignore hides (a
        .d or .o beside a model) is scanned and dumped all the same, and no other checkout has it. None outside git."""
        return git('status', '--porcelain', '--ignored', '--untracked-files=all', '--', *cls.golden_sources(template))

    def registry_goldens(self, log):
        """The registry's golden dumps (GOLDENS): dump registry --text --ci in place, on a tree whose dumped content
        git says is unchanged, ignored files included (the runtime can write Content/), equals
        Core-Test/Assets/Golden/Registry-<name>.txt and passes G11. The difference goes into the log;
        --update-goldens writes the files again."""
        compared = []
        for name, template, arguments in GOLDENS:
            changed = self.golden_source_status(template)
            if changed is None:
                raise StepFailed('not a git checkout: the dumped content cannot be checked unchanged')
            if changed.strip():
                raise StepFailed(f'{name}: its content has uncommitted or ignored files, so the dump says nothing about the commit: '
                                 + '; '.join(changed.decode('utf-8', errors='replace').splitlines()[:3]))
            dumped = self.golden_dump(log, name, template, arguments)
            golden_path = GOLDEN_DIR / f'Registry-{name}.txt'
            if not golden_path.exists():
                raise StepFailed(f'no {golden_path.relative_to(ROOT)}: FRT.bat verify --update-goldens writes it')
            golden = golden_path.read_bytes().decode('utf-8', errors='replace').replace('\r\n', '\n')
            if dumped != golden:
                diff = list(difflib.unified_diff(golden.splitlines(), dumped.splitlines(), f'golden/{golden_path.name}',
                                                 f'dumped/{golden_path.name}', lineterm='', n=1))
                with open(log, 'a', encoding='utf-8') as f:
                    f.write('\n'.join(diff[:400]) + '\n')
                first = next((line for line in diff[2:] if line[:1] in '-+'), '')
                raise StepFailed(f'{name}: the dump differs from {golden_path.name} (first: {first[:100]!r}; the diff is in the log); '
                                 f'content changed on purpose: FRT.bat verify --update-goldens')
            broken = self.G11_PROBLEM.findall(dumped)
            if broken:
                raise StepFailed(f'{name}: {len(broken)} problem(s) G11 forbids, first: ' +
                                 next(line for line in dumped.splitlines() if self.G11_PROBLEM.match(line + '\n')).strip()[:120])
            compared.append(name)
        return 'equal to the golden files of ' + ', '.join(compared)

    def update_goldens(self):
        """--update-goldens: each golden dump written again from FRT.bat assets dump registry, what changed shown,
        nothing else run (so no git status step counts the rewritten files)."""
        shutil.rmtree(self.run_dir, ignore_errors=True)
        self.logs.mkdir(parents=True, exist_ok=True)
        (self.run_dir / 'UserData').mkdir(parents=True, exist_ok=True)
        GOLDEN_DIR.mkdir(parents=True, exist_ok=True)
        failed = False
        for name, template, arguments in GOLDENS:
            log = self.log_path(f'golden {name}')
            golden_path = GOLDEN_DIR / f'Registry-{name}.txt'
            changed = self.golden_source_status(template)
            ignored = [line for line in (changed or b'').decode('utf-8', errors='replace').splitlines() if line.startswith('!! ')]
            if ignored:
                # No other checkout has them, so a golden written with them would fail RegistryGoldenTest everywhere.
                print(f'[verify] {name}: not written: its content holds files git ignores ({"; ".join(ignored[:3])})')
                failed = True
                continue
            if changed and changed.strip():
                print(f'[verify] {name}: its content has uncommitted changes; the golden file will hold them')
            try:
                dumped = self.golden_dump(log, name, template, arguments)
            except StepFailed as failure:
                print(f'[verify] {name}: FAILED: {failure}')
                failed = True
                continue
            old = golden_path.read_bytes().decode('utf-8', errors='replace').replace('\r\n', '\n') if golden_path.exists() else ''
            if old == dumped:
                print(f'[verify] {golden_path.relative_to(ROOT)}: unchanged')
                continue
            golden_path.write_bytes(dumped.encode('utf-8'))
            diff = list(difflib.unified_diff(old.splitlines(), dumped.splitlines(), f'a/{golden_path.name}', f'b/{golden_path.name}',
                                             lineterm='', n=1))
            print(f'[verify] {golden_path.relative_to(ROOT)}: written ({len(dumped.splitlines())} lines)')
            for line in diff[:80]:
                print('  ' + line)
            if len(diff) > 80:
                print(f'  ... {len(diff) - 80} more diff lines (git diff shows them)')
        return 1 if failed else 0

    # A placeholder a milestone's docs leave for a figure or a name filled in later (M8 wrote [[orchestrator: ms]]): any
    # '[[' in Docs/Assets.md fails the docs step (M9a decision 56, N8's request), so none reaches a merge unfilled.
    DOCS_PLACEHOLDER = '[['

    @classmethod
    def docs_placeholders(cls, docs):
        """(line number, line) of every line of Docs' text that holds DOCS_PLACEHOLDER."""
        return [(number, line.strip()) for number, line in enumerate(docs.splitlines(), 1) if cls.DOCS_PLACEHOLDER in line]

    def docs_coverage(self, log):
        """Design 16.1 item 10: every verb FRT.bat assets help --json lists and every diagnostic code of
        Core/Source/Assets/AssetDiagnosticCodes.h is named in Docs/Assets.md (a verb in backquotes), and the file holds
        no '[[' placeholder (docs_placeholders: each one's line goes into the failure and all of them into the log)."""
        verbs = [o['verb'] for o in self.assets_json(log, [FRT, 'assets', 'help', '--json'], 0) if 'verb' in o]
        codes = re.findall(r'DiagnosticCode\("([A-Z]+[0-9]+)"\)',
                           (ROOT / 'Core' / 'Source' / 'Assets' / 'AssetDiagnosticCodes.h').read_text(encoding='utf-8'))
        docs = (ROOT / 'Docs' / 'Assets.md').read_text(encoding='utf-8')
        missing = [f'the verb {v}' for v in verbs if not re.search('`' + re.escape(v) + r'(?![\w-])', docs)]
        missing += [f'the code {c}' for c in codes if not re.search(r'\b' + c + r'\b', docs)]
        placeholders = self.docs_placeholders(docs)
        if placeholders:
            with open(log, 'a', encoding='utf-8') as f:
                f.write(''.join(f'Docs/Assets.md:{number}: {line}\n' for number, line in placeholders))
        problems = []
        if not verbs or not codes:
            problems.append(f'{len(verbs)} verbs and {len(codes)} codes found: nothing to check')
        if missing:
            problems.append('Docs/Assets.md does not name ' + ', '.join(missing))
        if placeholders:
            problems.append(f'Docs/Assets.md holds {len(placeholders)} {self.DOCS_PLACEHOLDER} placeholder(s): '
                            + ', '.join(f'line {number} ({line[:80]!r})' for number, line in placeholders[:3])
                            + (' and more (the log lists them)' if len(placeholders) > 3 else ''))
        if problems:
            raise StepFailed('; '.join(problems))
        return f'{len(verbs)} verbs and {len(codes)} codes named, no {self.DOCS_PLACEHOLDER} placeholder'

    @staticmethod
    def list_tests(exe, gtest_filter):
        """The names (Suite.Test) of Exe's tests that Filter selects, the DISABLED_ ones included; None when the
        listing fails."""
        listing = output_of([exe, '--gtest_list_tests', '--gtest_also_run_disabled_tests', f'--gtest_filter={gtest_filter}'])
        return None if listing is None else Gate.test_names(listing.decode('utf-8', errors='replace'))

    @classmethod
    def missing_nightly_patterns(cls, exe):
        """The patterns of NIGHTLY_REGISTRY_FILTER that name no test of Exe, the DISABLED_ ones included: a renamed
        benchmark would otherwise drop out of the nightly while the filter as a whole still lists others."""
        return [pattern for pattern in NIGHTLY_REGISTRY_FILTER.split(':') if not cls.list_tests(exe, pattern)]

    def relative_perf_command(self, exe, out):
        """RelativePerf.py's command line for nightly_relative: Exe, built already, under the caller's lock, results in
        Out, and the --perf-* options, every --perf-accept given (RelativePerfTest.py checks it)."""
        command = [sys.executable, '-I', str(RELATIVE_PERF), '--no-build-tip', '--lock-held', f'--tip-exe={exe}', f'--out={out}']
        if self.options.perf_ref:
            command.append(f'--perf-ref={self.options.perf_ref}')
        if self.options.perf_cpus:
            command.append(f'--cpus={self.options.perf_cpus}')
        for patterns in self.options.perf_accept or []:
            command.append(f'--perf-accept={patterns}')
        return command

    def nightly_relative(self, log):
        """--nightly: the asset system's benchmark suites (NIGHTLY_REGISTRY_FILTER, the DISABLED_ ones included) judged
        against a reference build of main by Tools/Verify/RelativePerf.py: interleaved, pinned, each test a process of
        its own; a figure fails only when the tip is confirmed slower beyond the noise. Release's Core-Test.exe has just
        been built. The machine is the caller's (Local/GpuRun.lock, --lock-held); when nobody holds that lock (a nightly
        run by hand), the driver takes it. The driver's own deadlines, builds and measuring apart, end it before this
        step's timeout (its STEP_TIMEOUT: the lock wait, both deadlines and the most a pair can run past them) would."""
        exe = BINARIES / 'Core-Test.exe'
        if not exe.exists():
            raise StepFailed(f'no {exe.name}')
        missing = self.missing_nightly_patterns(exe)
        if missing:
            raise StepFailed(f'{exe.name} lists no test for ' + ', '.join(missing) + ' (renamed or removed? NIGHTLY_REGISTRY_FILTER)')
        sys.dont_write_bytecode = True    # no __pycache__ in the tree (the git status step)
        spec = importlib.util.spec_from_file_location('frt_relative_perf', RELATIVE_PERF)
        driver = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(driver)
        out = self.run_dir / 'RelativePerf'
        code, _ = run(self.relative_perf_command(exe, out), log, cwd=ROOT, env=self.env_for(log), timeout=driver.STEP_TIMEOUT)
        last = tail(log, lines=1)
        summary = last[0].strip() if last else ''
        try:
            results = json.loads((out / 'results.json').read_text(encoding='utf-8'))
            self.timings.append(('relative benchmarks', f'{results.get("measure_seconds", 0) / 60:.1f} min (builds '
                                 f'{results.get("build_seconds", 0) / 60:.1f} min; {out / "results.txt"})'))
        except (OSError, ValueError):
            pass
        if code is None:
            raise StepFailed(f'timed out and was killed ({out / "results.json"} holds the pairs so far: RelativePerf.py --rejudge)')
        if code == 1:
            raise StepFailed(summary)
        if code != 0:
            raise StepFailed(summary if summary.startswith('not judged') else f'not judged: {summary}')
        return summary

    def design_targets(self, log):
        """--nightly (M6 verification V13): the tests of DESIGN_TARGET_TESTS in Development's Core-Test, one process, the
        DISABLED_ ones run, with nothing judged by time (FRT_PERF_JUDGE=0) and every figure appended to a file
        (FRT_PERF_FIGURES), whose rows go into the timings beside their design targets, met or MISSED, with design 8.7's
        peak / resident ratio of each load (design_target_figures). A test that is no
        longer listed (renamed or removed), fails or is skipped (it measured nothing) fails the step; a missed design
        target does not."""
        exe = BINARIES / 'Core-Test-Development-Default.exe'
        if not exe.exists():
            raise StepFailed(f'no {exe.name}')
        missing = [name for name in DESIGN_TARGET_TESTS if not self.list_tests(exe, name)]
        if missing:
            raise StepFailed(f'{exe.name} lists no ' + ', '.join(missing) + ' (renamed or removed? DESIGN_TARGET_TESTS)')
        figures = self.run_dir / 'DesignTargets.jsonl'
        figures.unlink(missing_ok=True)
        env = dict(self.env_for(log), FRT_PERF_FIGURES=str(figures), FRT_PERF_JUDGE='0')
        code, seconds = run([exe, '--gtest_also_run_disabled_tests', f'--gtest_filter={":".join(DESIGN_TARGET_TESTS)}'],
                            log, cwd=ROOT, env=env, timeout=NIGHTLY_TIMEOUT)
        self.timings.append(('design-target tests (Development, unpinned, under the nightly\'s load)', f'{seconds:.1f} s'))
        text = Path(log).read_bytes().decode('utf-8', errors='replace')
        try:
            lines = figures.read_text(encoding='utf-8').splitlines()
        except OSError:
            lines = []
        figure_timings, rows = design_target_figures(lines)
        self.timings.extend(figure_timings)
        if code is None:
            raise StepFailed(f'timed out after {NIGHTLY_TIMEOUT / 60:g} min and was killed (log: {log})')
        if code != 0:
            names = re.findall(r'^\[  FAILED  \] (\w+\.\w+)', text, re.MULTILINE)
            raise StepFailed(f'exit code {code}' + (': ' + ', '.join(sorted(set(names))[:3]) if names else '') + f' (log: {log})')
        skipped = sorted(set(re.findall(r'^\[  SKIPPED \] (\w+\.\w+)', text, re.MULTILINE)))
        if skipped:
            raise StepFailed('skipped, so measured nothing: ' + ', '.join(skipped) + f' (log: {log})')
        ran = re.findall(r'\[       OK \] (\S+)', text)
        if len(set(ran)) != len(DESIGN_TARGET_TESTS):
            raise StepFailed(f'{len(set(ran))} of {len(DESIGN_TARGET_TESTS)} tests ran (log: {log})')
        return (f'{len(ran)} test(s) passed, figures not judged here: ' + '; '.join(rows)) if rows else f'{len(ran)} test(s) passed, no figure reported'

    # The hosts' start-up line (CAssetRegistry::WaitBeforeBuildWorld).
    INITIAL_SCAN_LINE = re.compile(r'\[assets\] initial scan: (\d+) files, (\d+) records, ([\d.]+) ms; BuildWorld waited ([\d.]+) ms')

    # The hosts' own timings: the game's BuildWorld, and a module reload (unload, load, BuildWorld of the new world).
    BUILD_WORLD_LINE = re.compile(r'\[world\] BuildWorld: ([\d.]+) ms')
    MODULE_RELOAD_LINE = re.compile(r'\[module\] reload: ([\d.]+) ms')

    def read_initial_scan(self, what, log, required):
        """Records the "[assets] initial scan:" line a host start printed to Log, its first BuildWorld and any module
        reload for the summary. Required (a Debug or Development host over a project: its registry runs): the line
        must be there and come before the first "[world] BuildWorld:" line - the host waited for the scan before
        building its world - or StepFailed. Returns the match, None without one (Release)."""
        text = Path(log).read_bytes().decode('utf-8', errors='replace')
        match = self.INITIAL_SCAN_LINE.search(text)
        build = self.BUILD_WORLD_LINE.search(text)
        if match:
            self.initial_scans.append((what, int(match.group(1)), int(match.group(2)), float(match.group(3)), float(match.group(4))))
        if build:
            self.timings.append((f'BuildWorld, {what}', f'{float(build.group(1)):.1f} ms'))
        for reload in self.MODULE_RELOAD_LINE.finditer(text):
            self.timings.append((f'module reload, {what}', f'{float(reload.group(1)):.1f} ms'))
        if required:
            if not match:
                raise StepFailed(f'no "[assets] initial scan:" line: the host did not wait for the asset registry before BuildWorld (log: {log})')
            if build and build.start() < match.start():
                raise StepFailed(f'BuildWorld ran before the initial scan was complete (log: {log})')
        return match

    # ---- the asset stage (M6) ----

    # Every game and editor host's asset stage (CAssetStage, M6 piece K6): its start-up line, the renderer's hand-over of
    # its device to the I/O backend (CRenderer::AttachAssets, M6 decision 10), the line it logs once when its loads are
    # first idle after the first BuildWorld, the one at exit (after the game module's barrier; in Release at the stage's
    # shutdown), and a load that failed (LOAD001-LOAD005, with its instigator chain).
    ASSET_STAGE_LINE = re.compile(r'\[assets\] stage: backend=(\S+) target=(\S+) source=(\S+)')
    GPU_DEVICE_LINE = re.compile(r'\[assets\] gpu device: attached')
    # M8 (decision 31): the idle line counts the textures the GPU scene claimed beside the data, raw files and materials;
    # M9a (module ABI 10) the models and meshes too (transients' slots included).
    ASSETS_IDLE_LINE = re.compile(r'\[assets\] idle at frame (\d+): loaded (\d+) \(data (\d+), raw (\d+), material (\d+), texture (\d+), '
                                  r'model (\d+), mesh (\d+)\), failed (\d+), sync loads (\d+)')
    ASSETS_EXIT_LINE = re.compile(r'\[assets\] exit: released (\d+) game payloads, (\d+) leaked')
    # M7 decision 31's exit lines of every dev host's stage (CAssetStage::ShutDown, once its build service quiesced): what
    # its builds came to - since M8 the main thread's fast-path state hits apart, and the images the texture kernel decoded
    # in the process (decision 31) - and with -Ddc:Verify above 0 what that rebuilt and found different.
    # M9a decision 44 adds what Translate ran and how many scenes Assimp imported.
    ASSETS_BUILDS_LINE = re.compile(r'\[assets\] builds: (\d+) run, (\d+) ddc hits, (\d+) state hits \((\d+) main thread\), (\d+) state appends, '
                                    r'(\d+) images decoded, (\d+) translated, (\d+) imports')
    # M9a decision 44's exit line of the GpuGeometry pool (CAssetStage::UnloadGameModuleForExit, every configuration with a
    # renderer): meshes used (cooked and transient apart), published, replaced, released (M9b decision 34: of them the LRU's),
    # the MiB kept at zero uses, uploaded MiB, the main thread's wait, BLASes built (cooked and deferred apart) and compacted,
    # BLAS MiB, Assimp imports, heaps and placed MiB. Its users read the groups by name, so a field added later shifts none.
    ASSETS_GEOMETRY_LINE = re.compile(r'\[assets\] geometry: used (?P<used>\d+) \(cooked (?P<cooked>\d+), transient (?P<transient>\d+)\), '
                                      r'published (?P<published>\d+), replaced (?P<replaced>\d+), released (?P<released>\d+) \(lru (?P<lru>\d+)\), '
                                      r'kept (?P<kept>[\d.]+) MiB, uploaded (?P<uploaded>[\d.]+) MiB, wait (?P<wait>[\d.]+) ms total, '
                                      r'(?P<wait_max>[\d.]+) ms max, blas built (?P<blas>\d+) \(cooked (?P<blas_cooked>\d+), deferred (?P<deferred>\d+)\), '
                                      r'compacted (?P<compacted>\d+), blas (?P<blas_mib>[\d.]+) MiB, imports (?P<imports>\d+), heaps (?P<heaps>\d+) '
                                      r'\((?P<placed>[\d.]+) MiB placed\)')
    # M8 decision 31's exit line of a dev host's GpuTextures pool (CAssetStage::UnloadGameModuleForExit, while the renderer
    # still has it installed): distinct textures claimed and published, replacements, failures, the two order counters
    # (issue-order breaks 0 by construction; claim-order breaks 0 in deterministic runs), uploaded and peak staging MiB.
    ASSETS_TEXTURES_LINE = re.compile(r'\[assets\] textures: claimed (\d+) \(distinct\), published (\d+) \(distinct\), replaced (\d+), '
                                      r'failed (\d+), issue-order breaks (\d+), claim-order breaks (\d+), uploaded ([\d.]+) MiB, '
                                      r'peak staging ([\d.]+) MiB')
    ASSETS_DDC_VERIFY_LINE = re.compile(r'\[assets\] ddc verify: (\d+) checked, (\d+) differed \(BUILD002\)')
    LOAD_PROBLEM = re.compile(r'\bLOAD00\d\b')
    # Every host's teardown line of its synchronous loads (CAssetStage::ShutDown, every configuration): how many ran outside a
    # loading phase, then the phases in which something was requested, their times added up (a phase inside another, as a module
    # reload's BuildWorld, is in both) and their names, each once. A line of its own: what a game prints of one is none.
    SYNC_LOADS_LINE = re.compile(r'^\[assets\] sync loads: gameplay (\d+), phases (\d+) in ([\d.]+) ms \(([^\r\n]*)\)(?=\r?$)', re.MULTILINE)
    # Such a load, as the streamable manager logs it. The code elsewhere in a line, as in a file's name, is none.
    SYNC_LOAD_IN_GAMEPLAY = re.compile(r'^\[assets\] LOAD002\b[^\r\n]*', re.MULTILINE)
    # A packaged game without its cook (K6's start-up error): FRT.bat package and the game disagree on the layout.
    NO_COOKED_REGISTRY = re.compile(r'No cooked registry at .*')

    @staticmethod
    def cook_target(config):
        """The cook target a build of Config loads (Assets/Targets.inl): Win64-Headless without a renderer."""
        return 'Win64-Headless' if config.endswith('-Headless') else 'Win64-D3D12'

    @staticmethod
    def expected_backend():
        """(the I/O backend every game and editor host must read through, what a step's detail adds): DirectStorage once
        its backend is in the tree (DIRECT_STORAGE_BACKEND, M6 piece D6b), else the blocking backend that stood in for it
        until then (M6 decision 17), which the detail names."""
        if DIRECT_STORAGE_BACKEND.exists():
            return 'DirectStorage', ''
        return 'Blocking', 'backend=Blocking (D6 not merged)'

    def check_asset_stage(self, text, log, target, source, renderer):
        """The asset stage's start-up of one editor or game run, whose output is Text: "[assets] stage: backend=<the
        expected backend> target=<Target> source=<Source>" (ddc in Debug and Development, loose from a package's cook),
        and "[assets] gpu device: attached" exactly when the host has a renderer (Renderer; never headless). Returns what
        the step's detail adds (expected_backend), or raises StepFailed."""
        stage = self.ASSET_STAGE_LINE.search(text)
        if not stage:
            missing = self.NO_COOKED_REGISTRY.search(text)
            raise StepFailed((missing.group(0).strip()[:160] if missing else 'no "[assets] stage:" line: the asset stage did not start')
                             + f' (log: {log})')
        backend, note = self.expected_backend()
        if stage.groups() != (backend, target, source):
            raise StepFailed(f'{stage.group(0)}, not backend={backend} target={target} source={source} (log: {log})')
        attached = self.GPU_DEVICE_LINE.search(text)
        if renderer and not attached:
            raise StepFailed(f'no "[assets] gpu device: attached" line: the renderer gave the I/O backend no device (log: {log})')
        if attached and not renderer:
            raise StepFailed(f'"[assets] gpu device: attached" in a host without a renderer (log: {log})')
        return note

    def check_asset_loads(self, text, log, data=None, raw=None, released=None, materials=None, textures=None, textures_line=False,
                          deterministic=False, line_textures=None, models=None, meshes=None, geometry_of=None, deferred=0):
        """What one editor or game run of a template whose output is Text loaded (M6 verification V12, V21, V23, V24): no
        LOAD00x line; the "[assets] idle at frame" line with failed 0 and sync loads 0 (M7 decision 5: every load of a
        template run, its materials included, ran inside a loading phase), and with Data data assets and tables, Raw raw
        files, Materials materials (TEMPLATE_MATERIALS), Textures textures (TEMPLATE_TEXTURES; 0 without a renderer) and,
        M9a, Models models and Meshes meshes (TEMPLATE_MODELS, TEMPLATE_MESHES) when they are given; with Textures_line (a
        dev host with a renderer, M8 decision 31) the GpuTextures pool's exit line, claimed and published equal to
        Line_textures (a run that claimed more after its first idle: a scratch copy's texture edits) or else to Textures when
        given, failed 0, issue-order breaks 0 and, Deterministic (a scripted capture run), claim-order breaks 0, and the
        GpuGeometry pool's, its imports the builds line's and its deferred BLAS builds Deferred (M9b decision 34: 0 in every run
        at the default BlasBuildsPerFrame, where no template asks for more than 16 BLASes in an Update; the BLAS_DEFERRED_CAPTURE
        run gives its own) - with Geometry_of ((template, module reloads): an in-place run that edits nothing, M9a decision 44)
        its counts exactly (check_geometry_line); no MIG002 line (check_no_mig002); the exit line with 0 leaked, and at least
        Released game payloads released when given. Returns the idle line's counts as a detail text, or raises StepFailed."""
        problem = next((line.strip() for line in text.splitlines() if self.LOAD_PROBLEM.search(line)), None)
        if problem:
            raise StepFailed(f'a load failed: {problem[:160]} (log: {log})')
        self.check_no_mig002(text, log)
        idle = self.ASSETS_IDLE_LINE.search(text)
        if not idle:
            raise StepFailed(f'no "[assets] idle at frame" line: the loads were never idle after BuildWorld (log: {log})')
        _, loaded, data_count, raw_count, material_count, texture_count, model_count, mesh_count, failed, sync = (int(group) for group in idle.groups())
        wrong = [f'{what} {count}, not {expected}' for what, count, expected in
                 (('data', data_count, data), ('raw', raw_count, raw), ('material', material_count, materials),
                  ('texture', texture_count, textures), ('model', model_count, models), ('mesh', mesh_count, meshes), ('failed', failed, 0),
                  ('sync loads', sync, 0)) if expected is not None and count != expected]
        if wrong:
            raise StepFailed(f'{idle.group(0)}: ' + ', '.join(wrong) + f' (log: {log})')
        pool = ''
        if textures_line:
            line = self.ASSETS_TEXTURES_LINE.search(text)
            if not line:
                raise StepFailed(f'no "[assets] textures:" line: the GpuTextures pool did not report at exit (log: {log})')
            claimed, published, _, texture_failed, issue_breaks, claim_breaks = (int(group) for group in line.groups()[:6])
            wrong = [f'{what} {count}, not {expected}' for what, count, expected in
                     (('claimed', claimed, textures if line_textures is None else line_textures),
                      ('published', published, textures if line_textures is None else line_textures), ('failed', texture_failed, 0),
                      ('issue-order breaks', issue_breaks, 0), ('claim-order breaks', claim_breaks, 0 if deterministic else None))
                     if expected is not None and count != expected]
            if wrong:
                raise StepFailed(f'{line.group(0)}: ' + ', '.join(wrong) + f' (log: {log})')
            pool = f'; textures: published {published}, uploaded {line.group(7)} MiB, claim-order breaks {claim_breaks}'
            # M9a decision 44: the GpuGeometry pool's exit line beside it, its Assimp imports the process's (the builds line's
            # when a build service reported one).
            geometry = self.ASSETS_GEOMETRY_LINE.search(text)
            if not geometry:
                raise StepFailed(f'no "[assets] geometry:" line: the GpuGeometry pool did not report at exit (log: {log})')
            builds = self.ASSETS_BUILDS_LINE.search(text)
            if builds and int(geometry['imports']) != int(builds.group(8)):
                raise StepFailed(f'{geometry.group(0)}: imports {geometry["imports"]}, not the builds line\'s {builds.group(8)} (log: {log})')
            self.check_deferred_blas(geometry, log, deferred)
            pool += f'; geometry: used {geometry["used"]}, published {geometry["published"]}, blas built {geometry["blas"]}, imports {geometry["imports"]}'
        if geometry_of is not None:
            pool += '; ' + self.check_geometry_line(text, log, *geometry_of, deferred=deferred)
        ended_line = self.ASSETS_EXIT_LINE.search(text)
        if not ended_line:
            raise StepFailed(f'no "[assets] exit: released" line: the asset stage did not report its exit (log: {log})')
        payloads, leaked = int(ended_line.group(1)), int(ended_line.group(2))
        if leaked or (released is not None and payloads < released):
            raise StepFailed(f'{ended_line.group(0)}: ' + (f'{leaked} leaked' if leaked else f'fewer than {released} released')
                             + f' (log: {log})')
        return (f'loaded {loaded} (data {data_count}, raw {raw_count}, material {material_count}, texture {texture_count}, model {model_count}, '
                f'mesh {mesh_count}), failed 0, sync loads 0, {payloads} released at exit, 0 leaked' + pool)

    def check_geometry_line(self, text, log, name, reloads, deferred=0):
        """M9a decision 44 (piece V9): the GpuGeometry pool's exit line of a run of Name with a renderer that edits nothing (in
        place, read-only; a packaged run's is check_packaged_geometry's) and whose world was built 1 + Reloads times (each
        module reload builds it again, decision 44): every mesh the world draws used and published, each exactly once per
        build, by today's rules - its TEMPLATE_GLTF_MODELS cooked meshes once (a reload uploads none again: their scene entries
        survive, decision 31), its TEMPLATE_DRAWN_TRANSIENT_MESHES transient meshes once per build (registered again by each
        BuildWorld in new slots, M9a decision 34, M9b decision 21; one slot per distinct mesh, M9b decision 19) - so used =
        published = cooked + transient, cooked TEMPLATE_GLTF_MODELS, transient TEMPLATE_DRAWN_TRANSIENT_MESHES x (1 + Reloads),
        replaced 0 (nothing reloads) and released TEMPLATE_DRAWN_TRANSIENT_MESHES x Reloads (each reload's dropped world frees
        its transients' buffers; the hidden portal quad never had any); and one BLAS per BLAS record, which since M9b's C4
        (decision 15: a record per mesh, published version and per-section opacity, shared by the models over one mesh with
        equal opacity) follows the meshes on the templates: blas built = used, its cooked ones TEMPLATE_GLTF_MODELS (Demo with
        one reload: published and blas built 3 + 6 + 6 = 15; 17 before C4, one per drawn model), of them Deferred deferred
        (M9b decision 34: the BLASes built after waiting in the queue; 0 at the default BlasBuildsPerFrame, the
        BLAS_DEFERRED_CAPTURE run's blas_deferred_at_one). Returns a detail text, or raises StepFailed."""
        geometry = self.ASSETS_GEOMETRY_LINE.search(text)
        if not geometry:
            raise StepFailed(f'no "[assets] geometry:" line: the GpuGeometry pool did not report at exit (log: {log})')
        used, cooked, transient, published, replaced, released = (int(geometry[name]) for name in
                                                                  ('used', 'cooked', 'transient', 'published', 'replaced', 'released'))
        blas, blas_cooked = int(geometry['blas']), int(geometry['blas_cooked'])
        models, transients = TEMPLATE_GLTF_MODELS.get(name, 0), TEMPLATE_DRAWN_TRANSIENT_MESHES.get(name, 0) * (1 + reloads)
        drawn = models + transients
        wrong = [f'{what} {count}, not {expected}' for what, count, expected in
                 (('used', used, drawn), ('cooked', cooked, models), ('transient', transient, transients), ('published', published, drawn),
                  ('replaced', replaced, 0), ('released', released, TEMPLATE_DRAWN_TRANSIENT_MESHES.get(name, 0) * reloads),
                  ('blas built', blas, drawn), ('blas built cooked', blas_cooked, models)) if count != expected]
        if wrong:
            raise StepFailed(f'{geometry.group(0)}: ' + ', '.join(wrong) + f' ({name}\'s {models} cooked meshes and {TEMPLATE_DRAWN_TRANSIENT_MESHES.get(name, 0)} '
                             f'drawn transient meshes, one BLAS record each, its world built {1 + reloads} time(s): TEMPLATE_GLTF_MODELS, '
                             f'TEMPLATE_DRAWN_TRANSIENT_MESHES; log: {log})')
        self.check_deferred_blas(geometry, log, deferred)
        return (f'geometry exact for {1 + reloads} world build(s): used {used} (cooked {cooked}, transient {transient}), blas built {blas}'
                + (f' (deferred {deferred})' if deferred else ''))

    @staticmethod
    def check_deferred_blas(geometry, log, expected):
        """M9b decision 34 (sub-piece K2): the geometry line's deferred BLAS builds (Geometry, an ASSETS_GEOMETRY_LINE match) are
        Expected - 0 in every template run at the default BlasBuildsPerFrame (16: no template asks for more BLASes in one Update),
        or the BLAS_DEFERRED_CAPTURE run's derived figure; StepFailed otherwise."""
        if int(geometry['deferred']) != expected:
            raise StepFailed(f'{geometry.group(0)}: deferred {geometry["deferred"]}, not {expected} ('
                             + ('BlasBuildsPerFrame=1 builds one BLAS an Update: every BLAS record of the template but the first waits'
                                if expected else 'at the default BlasBuildsPerFrame no BLAS of a template waits') + f'; log: {log})')

    @staticmethod
    def blas_deferred_at_one(name):
        """M9b decision 43: the deferred BLAS builds of Name's run in place at BlasBuildsPerFrame=1 - its BLAS records (one per drawn
        mesh, decision 15: TEMPLATE_GLTF_MODELS + TEMPLATE_DRAWN_TRANSIENT_MESHES) less the first, built in the Update that asked:
        the world's records are all asked for before the one-a-Update queue runs dry (Demo 3 + 6 - 1 = 8, Blank 0 + 4 - 1 = 3)."""
        return TEMPLATE_GLTF_MODELS.get(name, 0) + TEMPLATE_DRAWN_TRANSIENT_MESHES.get(name, 0) - 1

    def check_sync_loads(self, name, launcher):
        """The synchronous loads of the run run_host started last, a run of Name's game with SYNC_LOAD_ARGUMENTS, over what
        that run alone wrote (host_output: a log may hold more before it, and an earlier run's line must not stand in for one it
        did not print): exactly one "[assets] sync loads:" line, gameplay 0, with BuildWorld among the phases that requested
        something, and BeginPlay when the run is the Launcher's or a package's (Launcher) and the game loads data there
        (TEMPLATE_PLAY_DATA over TEMPLATE_DATA; an editor's Play begins inside its phase EditorCommands). The phases are the
        evidence that the count was taken where the game loads: a run that asked for nothing in BuildWorld would read gameplay
        0 as well. The line's count decides; that no LOAD002 is logged is asked besides, and only that code: a smoke step that
        makes a load fail on purpose logs others. Marks the run checked (host_runs), or raises StepFailed."""
        log, since = self.host_output
        text = Path(log).read_bytes()[since:].decode('utf-8', errors='replace')
        lines = list(self.SYNC_LOADS_LINE.finditer(text))
        if len(lines) != 1:
            raise StepFailed(f'{len(lines)} "[assets] sync loads: gameplay <n>, phases <n> in <ms> ms (<names>)" line(s), not 1: the asset stage did '
                             f'not count its synchronous loads at its teardown (log: {log})')
        line = lines[0]
        reported = self.SYNC_LOAD_IN_GAMEPLAY.search(text)
        if int(line.group(1)) or reported:
            raise StepFailed(f'{line.group(0)}: {line.group(1)} synchronous load(s) outside a loading phase, not 0'
                             + (f'; {reported.group(0)[:200]}' if reported else '') + f' (log: {log})')
        required = ['BuildWorld']
        if launcher and TEMPLATE_PLAY_DATA.get(name, 0) > TEMPLATE_DATA.get(name, 0):
            required.append('BeginPlay')
        phases = [phase.strip() for phase in line.group(4).split(',') if phase.strip()]
        missing = [phase for phase in required if phase not in phases]
        if missing:
            raise StepFailed(f'{line.group(0)}: no {" and no ".join(missing)} among the phases, where {name} loads what its world needs: its loads '
                             f'were not counted where they are made (log: {log})')
        self.host_runs[self.current_host] = (', '.join(phases), line.group(0))

    SYNC_LOADS_STEP = 'captures with SyncLoadPolicy=Fail'

    def sync_load_runs(self, log):
        """Starts nothing: every editor and game run of this verify, the ones its steps had to make (step's Runs) and any other
        they made, left an "[assets] sync loads:" line that check_sync_loads passed. Fails with the runs that left none, or
        when no step of this run makes any. Log lists each run with its line. Returns the runs by their phases."""
        def label(host):
            return f'{host[0]}: {host[1]}' if host[1] else host[0]
        with open(log, 'w', encoding='utf-8') as out:
            for host, checked in self.host_runs.items():
                out.write(f'{label(host)}: {checked[1] if checked else "NO CHECKED LINE"}\n')
        if not self.host_runs:
            raise StepFailed('no editor or game run in this verify, so there is no synchronous load to judge: name the steps that make some too')
        unchecked = [label(host) for host, checked in self.host_runs.items() if not checked]
        if unchecked:
            raise StepFailed(f'{len(unchecked)} of {len(self.host_runs)} editor and game runs left no checked "[assets] sync loads:" line: '
                             + '; '.join(unchecked) + f' (log: {log})')
        by_phases = {}
        for host, (phases, _) in self.host_runs.items():
            by_phases.setdefault(phases, []).append(label(host))
        return (f'{len(self.host_runs)} runs, gameplay 0 in each; '
                + '; '.join(f'{len(hosts)} with the phases {phases}: {" | ".join(hosts)}' for phases, hosts in by_phases.items()))

    def build_counts(self, text, log):
        """(run, ddc hits, state hits, state appends, main-thread state hits, images decoded) of the "[assets] builds:" line
        a dev host's run printed at exit (M7 decision 31; M8 decision 31 added the last two), its output Text; StepFailed
        without one."""
        match = self.ASSETS_BUILDS_LINE.search(text)
        if not match:
            raise StepFailed(f'no "[assets] builds:" line: the dev host\'s build service did not report at exit (log: {log})')
        run_count, ddc_hits, state_hits, main_thread, appends, decoded = (int(group) for group in match.groups()[:6])
        return run_count, ddc_hits, state_hits, appends, main_thread, decoded

    def translate_counts(self, text, log):
        """(translated, imports) of the "[assets] builds:" line (M9a decision 44): the Translate steps the build service ran
        and the scenes Assimp imported in the process; StepFailed without the line."""
        match = self.ASSETS_BUILDS_LINE.search(text)
        if not match:
            raise StepFailed(f'no "[assets] builds:" line: the dev host\'s build service did not report at exit (log: {log})')
        return int(match.group(7)), int(match.group(8))

    def check_read_only_builds(self, text, log):
        """M7 decision 31 (V24, design 16.1 item 2): a dev host's run in place and read-only - a scripted run, or the editor
        with -Assets:ReadOnly=1 - reports its builds at exit with 0 state appends (positive evidence that it wrote no
        BuildState record, which it keeps in memory). Returns its counts (build_counts), or raises StepFailed."""
        counts = self.build_counts(text, log)
        if counts[3]:
            raise StepFailed(f'{self.ASSETS_BUILDS_LINE.search(text).group(0)}: a read-only run appended {counts[3]} BuildState record(s) '
                             f'(log: {log})')
        return counts

    # M8 decision 28 (piece V8): a texture published in another colour space than a slot that claims it (the GPU scene's run-time
    # check), or a material file left behind in a migrated root (validate).
    MIG002_LINE = re.compile(r'\bMIG002\b')

    def check_no_mig002(self, text, log):
        """M8 (piece V8): no MIG002 line in an editor or game run - in place, packaged, from an empty DDC, a smoke: C8's metas give
        every texture the colour space of the slots that claim it. Raises StepFailed with the first such line."""
        line = next((line.strip() for line in text.splitlines() if self.MIG002_LINE.search(line)), None)
        if line:
            raise StepFailed(f'MIG002 logged: {line[:160]} (log: {log})')

    @staticmethod
    def template_builds(name, played):
        """What an editor or game run of Name loads that the build service builds: its materials, data and textures, and
        since M9a its glTF models' Model and Mesh steps (TEMPLATE_MODEL_STEPS); the engine's fonts come on top. Played: the
        game's BeginPlay ran - a launcher's or a packaged run, an editor run that plays - so its data is TEMPLATE_PLAY_DATA,
        not only what BuildWorld loads (TEMPLATE_DATA)."""
        data = TEMPLATE_PLAY_DATA if played else TEMPLATE_DATA
        return (TEMPLATE_MATERIALS.get(name, 0) + data.get(name, 0) + TEMPLATE_TEXTURES.get(name, 0)
                + TEMPLATE_MODEL_STEPS.get(name, 0))

    def check_builds_from(self, warmth, name, text, log, played=True):
        """M8 (decisions 20, 25, 31; piece V8): the "[assets] builds:" line of a run of Name in place from a DDC Warmth
        describes. 'empty' (nothing of Name in it yet): at least the template's materials, data and textures, and since M9a
        its models and meshes, run (template_builds) and at least its TEMPLATE_TEXTURES images decoded. 'warm' (a run of
        Name filled it): 0 run, 0 images decoded (no image is decoded at run time on a warm start), and at least
        template_builds DDC and state hits together. Played (template_builds): false only for an editor run without a Play.
        None: unknown (an earlier run failed, or note_untracked_ddc_run), nothing checked. Returns a detail text, or raises
        StepFailed."""
        run_count, ddc_hits, state_hits, _, main_thread, decoded = self.build_counts(text, log)
        translated, imports = self.translate_counts(text, log)
        line = self.ASSETS_BUILDS_LINE.search(text).group(0)
        least = self.template_builds(name, played)
        textures = TEMPLATE_TEXTURES.get(name, 0)
        models = TEMPLATE_GLTF_MODELS.get(name, 0)
        if warmth == 'empty':
            if run_count < least or decoded < textures:
                raise StepFailed(f'{line}: from a DDC without the values of {name}, fewer than its {least} materials, data, textures, models '
                                 f'and meshes run or its {textures} images decoded (log: {log})')
            if translated != models or imports != models:
                raise StepFailed(f'{line}: from a DDC without the values of {name}, not {models} translated and {models} imports (its glTF '
                                 f'models, TEMPLATE_GLTF_MODELS: each translated once) (log: {log})')
            return f'from an empty DDC: {run_count} run, {decoded} images decoded, {translated} translated, {imports} imports'
        if warmth == 'warm':
            if run_count or decoded or translated or imports or ddc_hits + state_hits < least:
                raise StepFailed(f'{line}: from a warm DDC, not 0 run, 0 images decoded, 0 translated, 0 imports and at least {least} DDC and '
                                 f'state hits (the materials, data, textures, models and meshes of {name}) (log: {log})')
            return f'warm: 0 run, 0 images decoded, 0 translated, 0 imports, {ddc_hits} DDC and {state_hits} state hits ({main_thread} on the main thread)'
        return ('the state of the DDC unknown (an earlier run of the template failed, or a scratch copy\'s, the headless host\'s or a cook\'s '
                'run built into it first)')

    def take_ddc_warmth(self, name):
        """The state of the run's shared DDC for Name (ddc_warmth) before one of its runs, which leaves it unknown until
        check_shared_ddc_builds has seen that run's builds."""
        warmth = self.ddc_warmth.get(name)
        self.ddc_warmth[name] = None
        return warmth

    def check_shared_ddc_builds(self, name, text, log, warmth):
        """check_builds_from for a run over the shared DDC (Warmth from take_ddc_warmth), each of which plays (the launcher's,
        the smoke test's); the DDC is warm for Name after it."""
        detail = self.check_builds_from(warmth, name, text, log)
        self.ddc_warmth[name] = 'warm'
        return detail

    def note_untracked_ddc_run(self, name):
        """Before a run over the shared DDC that loads or cooks Name and whose builds check_builds_from does not judge - the
        scratch copies' (their build keys are the template's: no key depends on where the template lies), the headless host's, a
        package's cook: it may build some or all of Name's values into the DDC, so a DDC still 'empty' for Name becomes unknown
        (None) for the next tracked run; a 'warm' one stays warm. In the full gate's order the tracked in-place smokes come
        first and nothing changes; under --steps a tracked run after such a step no longer expects an empty DDC."""
        if self.ddc_warmth.get(name) == 'empty':
            self.ddc_warmth[name] = None

    # A host's game module loaded (CEngine): the line names the project's module, which a smoke run of the intended project must
    # show (without the template's module the editor falls back to the project manager's smoke, which also exits with 0).
    MODULE_LOADED_LINE = re.compile(r"^\[game\] module '([^']*)' loaded", re.MULTILINE)

    def check_module(self, text, log, module):
        """The run's first "[game] module '<name>' loaded" line names Module (S2 row 26: the log comes from the intended
        project). Raises StepFailed otherwise."""
        loaded = self.MODULE_LOADED_LINE.search(text)
        if not loaded or loaded.group(1) != module:
            raise StepFailed((f"the run loaded the game module '{loaded.group(1)}'" if loaded else 'no "[game] module ... loaded" line')
                             + f", not {module}'s: the log is not of the intended project (log: {log})")

    def note_time_to_idle(self, what, times):
        """M8 (piece V8): the timings' "time to idle" of a run, beside its BuildWorld: from its first frame's end (its "[shader]
        cache:" line) to its "[assets] idle at frame" line, as the run's output showed them (LineTimes)."""
        if times.first_frame is not None and times.idle is not None:
            self.timings.append((f'time to idle, {what}', f'{max(times.idle - times.first_frame, 0.0) * 1000.0:.0f} ms '
                                                         f'(+-{TIMED_POLL * 1000.0:.0f} ms; first frame to the idle line, idle at frame '
                                                         f'{times.idle_frame})'))

    # ---- the shader cache ----

    SHADER_CACHE_LINE = re.compile(r'^\[shader\] cache: (\d+) hits, (\d+) compiled \((\d+) ms\)', re.MULTILINE)

    def check_shader_cache(self, config, what, log):
        """Reads the "[shader] cache: <hits> hits, <compiled> compiled (<ms> ms)" line that a start of Config
        printed to Log after its first frame, and checks the warm start: every process of the run shares one
        DDC (FRT_DDC_DIR, emptied at the start), so the first start of a configuration may compile, and its
        second must compile nothing. Release opens no DDC (its shaders compile at start-up until the cook
        ships DXIL), so its starts are not checked. Returns a detail text, or raises StepFailed."""
        if config == 'Release':
            return ''
        text = Path(log).read_bytes().decode('utf-8', errors='replace')
        match = self.SHADER_CACHE_LINE.search(text)
        if not match:
            raise StepFailed(f'no "[shader] cache:" line: the shader cache did not report (log: {log})')
        hits, compiled, milliseconds = (int(group) for group in match.groups())
        starts = self.shader_starts.setdefault(config, [])
        starts.append((what, hits, compiled, milliseconds))
        if len(starts) <= 2:
            which = 'first' if len(starts) == 1 else 'second'
            self.timings.append((f'shaders at the {which} start ({config}, {what})',
                                 f'{hits} hits, {compiled} compiled, {milliseconds} ms'))
        if len(starts) == 2 and (compiled != 0 or hits == 0):
            raise StepFailed(f'the second start of {config} compiled {compiled} shader(s) ({hits} hits) from a warm '
                             f'DDC ({self.ddc_dir}; the first start, {starts[0][0]}, compiled {starts[0][2]})')
        return f'shaders: {hits} hits, {compiled} compiled'

    # ---- the editor's smoke test ----

    def smoke(self, log, name, config):
        exe = BINARIES / f'Editor-{config}-Default.exe'
        project_dir = ROOT / 'Templates' / name
        output = self.run_dir / 'Smoke' / f'{name}-{config}'
        first_step = []
        remembered = editor_state_files(project_dir)

        def on_line(line, seconds):
            if not first_step and line.startswith(b'[smoke] step:'):
                first_step.append(seconds)

        times = LineTimes(on_line)
        warmth = self.take_ddc_warmth(name)
        code, seconds = self.run_host([exe, f'-Project={project_dir / (name + ".frtproject")}', '-Editor:SmokeTest=1',
                                       f'-Editor:SmokeTestDir={output}', '-Assets:ReadOnly=1', *self.window_arguments],
                                      log, cwd=project_dir, env=self.env_for(log), timeout=SMOKE_TIMEOUT, on_line=times,
                                      startupinfo=engine_startup(), poll=TIMED_POLL)
        if first_step:
            self.timings.append((f'editor start to first frame, {name} ({config})', f'{first_step[0]:.1f} s'))
        self.timings.append((f'editor smoke test, {name} ({config})', f'{seconds:.1f} s'))
        text = Path(log).read_bytes().decode('utf-8', errors='replace')
        checks = len(re.findall(r'^\[smoke\]\s+ok\s', text, re.MULTILINE))
        skips = len(re.findall(r'^\[smoke\]\s+skip\s', text, re.MULTILINE))
        if code != 0:
            failures = re.findall(r'^\[smoke\]\s+FAIL\s+(.*)$', text, re.MULTILINE)
            raise StepFailed(ended(code, log) + (': ' + '; '.join(f.strip() for f in failures[:3]) if failures else ''))
        self.check_module(text, log, name)
        self.check_sync_loads(name, launcher=False)
        self.note_time_to_idle(f'editor, {name} ({config})', times)
        shaders = self.check_shader_cache(config, f'smoke {name}', log)
        registry = self.check_smoke_registry(name, config, text, log)
        stage = self.check_asset_stage(text, log, self.cook_target(config), 'ddc', renderer=True)
        # M9c [15], [72]: a template's run never locates Blender (the stage's teardown line).
        tools = self.check_tools_line(text, log, f'the in-place smoke of {name} ({config})')
        assets = self.check_smoke_assets(name, text, log, scratch=False)
        textures = self.check_smoke_textures(name, text, log, contents=True)
        meshes = self.check_smoke_meshes(name, text, log)
        geometry = self.check_smoke_geometry(name, text, log)
        shares = self.check_play_shares_handles(name, text, log)
        base = self.check_inspector_base(name, text, log)
        builds = self.check_read_only_builds(text, log)
        ddc = self.check_shared_ddc_builds(name, text, log, warmth)
        look = self.check_browser_look(name, text, log)
        self.check_editor_state(f'the in-place smoke of {name}', project_dir, remembered, log)
        return (f'{checks} checks passed' + (f', {skips} skipped' if skips else '') + f'; {shaders}; {registry}; {assets}; {textures}; {meshes}; '
                f'{geometry}; {shares}' + (f'; {base}' if base else '') + f'; builds {builds[0]} run, 0 state appends, {ddc}; {tools}; {look}; '
                + (f'{stage}; ' if stage else '') + f'output in {output}')

    def check_play_shares_handles(self, name, text, log):
        """M9a decision 45 (piece V9): the smoke test's "[smoke] ok play shares handles: models <n>, slots +0, game data +<d>" line - the play world
        (CWorldScene::Clone) after its first rendered frame against the edit world after its first idle: every cloned
        Comp_RenderModel's model handle the edit world's, n of them, which is every model the world holds, one component each
        (TEMPLATE_MODELS: the cooked models, the transients and the portal quad BuildPortalMeshes stored in its entity's
        component at BuildWorld, which the clone copies), and not one slot more but the data the game's BeginPlay loads, d of it
        (what TEMPLATE_PLAY_DATA has over TEMPLATE_DATA). Returns a detail text, or raises StepFailed."""
        line = self.SMOKE_PLAY_SHARES_LINE.search(text)
        if not line or int(line.group(1)) != TEMPLATE_MODELS.get(name):
            raise StepFailed((f'"{line.group(0).strip()}": models {line.group(1)}, not {TEMPLATE_MODELS.get(name)} (TEMPLATE_MODELS)' if line else
                              'no "[smoke] ok play shares handles: models <n>, slots +0, game data +<d>" line: the play world\'s clone was not checked')
                             + f' (log: {log})')
        game_data = TEMPLATE_PLAY_DATA.get(name, 0) - TEMPLATE_DATA.get(name, 0)
        if int(line.group(2)) != game_data:
            raise StepFailed(f'"{line.group(0).strip()}": the game\'s BeginPlay loaded {line.group(2)} data asset(s), not {game_data} '
                             f'(TEMPLATE_PLAY_DATA over TEMPLATE_DATA) (log: {log})')
        return f'play shares handles: {line.group(1)} models, slots +0, game data +{game_data}'

    def check_inspector_base(self, name, text, log):
        """M9a decision 63 (piece V9): over a template with a material document whose base: names a model's material
        (INSPECTOR_BASES), the inspector's line above its fields, "values not set here come from <base mount path>#<label>; greyed
        values show C++ defaults, not the base's, until M11", naming that base. Returns a detail text (empty for a template with
        none), or raises StepFailed."""
        expected = self.INSPECTOR_BASES.get(name)
        if expected is None:
            return ''
        document, base = expected
        line = next((match for match in self.SMOKE_INSPECTOR_BASE_LINE.finditer(text) if match.group(1) == document), None)
        if not line or line.group(2) != base:
            raise StepFailed((f'the inspector shows {document}\'s base as {line.group(2)}, not {base}' if line else
                              f'no "[smoke] ok inspector: {document} shows \'values not set here come from ...\'" line: the inspector\'s base: line '
                              f'(decision 63) was not checked') + f' (log: {log})')
        return f'the inspector names {document}\'s base {base}'

    # M8 decisions 10 and 46 (piece V8): the smoke test's texture checks once the asset manager is idle (EditorSmokeTest.h): the GPU
    # scene's claims (TEXTURE_CLAIMS), one published texture as the Loaded assets window shows it, and in a read-only run every
    # published texture read back from the GPU, a line each, then their count.
    SMOKE_TEXTURE_CLAIMS_LINE = re.compile(r'^\[smoke\]\s+ok\s+texture claims: (\d+) checked, (\d+) stale\s*$', re.MULTILINE)
    SMOKE_TEXTURE_PANEL_LINE = re.compile(r'^\[smoke\]\s+ok\s+the Loaded assets window shows (\S+) as the pool has it: GpuTextures: published; ',
                                          re.MULTILINE)
    SMOKE_TEXTURE_CONTENTS_LINE = re.compile(r'^\[smoke\] texture contents: (\S+) (Srgb|Linear|Normal) ([0-9a-f]{40})\s*$', re.MULTILINE)
    SMOKE_TEXTURE_CONTENTS_DONE = re.compile(r'^\[smoke\]\s+ok\s+texture contents: (\d+) of (\d+) published texture\(s\) read back from the GPU',
                                             re.MULTILINE)

    @staticmethod
    def texture_golden(name):
        """{(mount path, space): BLAKE3-160 of the mips' tight bytes} of Name's TEXTURE_GOLDENS file (lines "<mount path> <space>
        <width>x<height> mips <n> bytes <hash> mean ..."), {} without one; StepFailed when it cannot be read."""
        file = TEXTURE_GOLDENS.get(name)
        if file is None:
            return {}
        try:
            lines = (GOLDEN_DIR / file).read_text(encoding='utf-8').splitlines()
        except OSError as error:
            raise StepFailed(f'the texture golden {file} cannot be read: {error}') from None
        golden = {}
        for line in lines:
            tokens = line.split(' ')
            if not line.strip() or line.startswith('#') or 'mips' not in tokens:
                continue
            index = tokens.index('mips')
            golden[(' '.join(tokens[:index - 2]), tokens[index - 2])] = tokens[index + 3]
        return golden

    def check_smoke_textures(self, name, text, log, contents):
        """What an editor smoke run over Name (its output Text) shows of its textures (M8 decisions 10, 46; piece V8): its "[smoke]
        ok texture claims: <n> checked, 0 stale" line with n Name's TEXTURE_CLAIMS; with textures (TEMPLATE_TEXTURES), the
        Loaded assets window's view of a published one ("GpuTextures: published; SRV ..."); and with Contents (a read-only run),
        one "[smoke] texture contents: <mount path> <space> <hash>" line per published texture, TEMPLATE_TEXTURES of them, each
        equal to its line of TEXTURE_GOLDENS, and the count line after them. Returns a detail text, or raises StepFailed."""
        claims = self.SMOKE_TEXTURE_CLAIMS_LINE.search(text)
        if not claims:
            raise StepFailed(f'no "[smoke] ok texture claims: <n> checked, 0 stale" line: the GPU scene\'s texture claims were not checked '
                             f'(log: {log})')
        checked, stale = int(claims.group(1)), int(claims.group(2))
        expected = TEXTURE_CLAIMS.get(name)
        if stale or (expected is not None and checked != expected):
            raise StepFailed(f'texture claims: {checked} checked, {stale} stale, not {expected} checked (TEXTURE_CLAIMS) and 0 stale (log: {log})')
        detail = f'texture claims {checked} checked, 0 stale'
        textures = TEMPLATE_TEXTURES.get(name, 0)
        if textures:
            panel = self.SMOKE_TEXTURE_PANEL_LINE.search(text)
            if not panel:
                raise StepFailed(f'no "[smoke] ok the Loaded assets window shows ... GpuTextures: published" line: the window\'s texture view '
                                 f'was not seen over the installed pool (log: {log})')
            detail += f'; the Loaded assets window shows {panel.group(1)} published'
        if not contents:
            return detail
        done = self.SMOKE_TEXTURE_CONTENTS_DONE.search(text)
        if not done:
            raise StepFailed(f'no "[smoke] ok texture contents: <n> of <n> published texture(s) read back" line (log: {log})')
        golden = self.texture_golden(name)
        lines = [(match.group(1), match.group(2), match.group(3)) for match in self.SMOKE_TEXTURE_CONTENTS_LINE.finditer(text)]
        missing = [f'{path} {space}' for path, space, _ in lines if (path, space) not in golden]
        differ = [f'{path} {space}' for path, space, hashed in lines if golden.get((path, space), hashed) != hashed]
        if missing or differ or len(lines) != textures or int(done.group(1)) != textures:
            raise StepFailed(f'texture contents: {len(lines)} read back (TEMPLATE_TEXTURES {textures}), {len(differ)} differ from '
                             f'{TEXTURE_GOLDENS.get(name, "no golden")}' + (f' (first {differ[0]})' if differ else '')
                             + (f', {len(missing)} not in it (first {missing[0]})' if missing else '') + f' (log: {log})')
        return detail + f'; texture contents: {len(lines)} checked against {TEXTURE_GOLDENS.get(name, "no golden")}, 0 differ'

    # M9a decision 47 (piece V9): the smoke test's mesh checks once the texture checks are done (EditorSmokeTest.cpp's SMeshSmoke):
    # every mesh the GpuGeometry pool published read back from the GPU, a line each ("transient" for a transient, whose slot names
    # no generator call), then their count; and, at the first idle, the pool's figures.
    MESH_CONTENTS_KEYS = ('vb', 'ib', 'rt', 'sec', 'stats')
    SMOKE_MESH_CONTENTS_LINE = re.compile(r'^\[smoke\] mesh contents: (\S+) vb ([0-9a-f]{40}) ib ([0-9a-f]{40}) rt ([0-9a-f]{40}) '
                                          r'sec ([0-9a-f]{40}) stats ([0-9a-f]{40})\s*$', re.MULTILINE)
    SMOKE_MESH_CONTENTS_DONE = re.compile(r'^\[smoke\]\s+ok\s+mesh contents: (\d+) of (\d+) published mesh\(es\) read back from the GPU '
                                          r'\((\d+) cooked, (\d+) transient\)', re.MULTILINE)
    SMOKE_GEOMETRY_IDLE_LINE = re.compile(r'^\[smoke\]\s+ok\s+geometry at the first idle: used (\d+) \(cooked (\d+), transient (\d+)\), (\d+) '
                                          r'buffers, published (\d+), blas built (\d+) \(cooked (\d+)\)', re.MULTILINE)

    @classmethod
    def mesh_golden(cls):
        """(models, transients) of MESH_GOLDEN (lines "<model mount path> vertices ... vb <h> ib <h> rt <h> sec <h> stats <h>" and
        "transient <generator call> vb <h> ..."): {mount path: its five hashes} and {its five hashes: the call}; StepFailed when it
        cannot be read."""
        try:
            lines = (GOLDEN_DIR / MESH_GOLDEN).read_text(encoding='utf-8').splitlines()
        except OSError as error:
            raise StepFailed(f'the mesh golden {MESH_GOLDEN} cannot be read: {error}') from None
        models, transients = {}, {}
        for line in lines:
            if line.startswith('#') or ' vb ' not in line:
                continue
            tokens = line.split(' ')
            hashes = tuple(tokens[tokens.index(key) + 1] for key in cls.MESH_CONTENTS_KEYS)
            if tokens[0] == 'transient':
                transients[hashes] = ' '.join(tokens[1:tokens.index('vb')])
            else:
                models[tokens[0]] = hashes
        return models, transients

    def check_smoke_meshes(self, name, text, log):
        """M9a decision 47 (piece V9): the GPU's mesh bytes of a read-only smoke run over Name (its output Text), which the captures
        cannot show: one "[smoke] mesh contents:" line per mesh the pool published, each equal to MESH_GOLDEN - a cooked mesh's
        line (vb, ib and rt over the read-back buffers, sec and stats over the live payload) its model's golden line, the
        transients' lines matched by their five hashes to the golden's "transient <call>" lines, exactly the distinct meshes the
        world draws (MESH_CONTENTS: Demo's GenerateSphere(0.3,30,30) once, its Sphere and Light 1 sharing one mesh since M9b's
        deduplication) - checked = the cooked models and transient meshes the world draws, 0 differ, and the count line after
        them. Returns a detail text, or raises StepFailed."""
        cooked, calls = MESH_CONTENTS.get(name, ((), ()))
        done = self.SMOKE_MESH_CONTENTS_DONE.search(text)
        if not done:
            raise StepFailed(f'no "[smoke] ok mesh contents: <n> of <n> published mesh(es) read back" line (log: {log})')
        models, transients = self.mesh_golden()
        lines = [(match.group(1), tuple(match.group(i) for i in range(2, 7))) for match in self.SMOKE_MESH_CONTENTS_LINE.finditer(text)]
        differ = [what for what, hashes in lines if what != 'transient' and models.get(what) != hashes]
        seen_cooked = sorted(what for what, _ in lines if what != 'transient')
        seen_calls = [transients.get(hashes) for what, hashes in lines if what == 'transient']
        differ += [f'a transient whose hashes no golden line has (vb {hashes[0][:12]})' for (what, hashes) in lines
                   if what == 'transient' and hashes not in transients]
        expected = len(cooked) + len(calls)
        counts = tuple(int(group) for group in done.groups())
        if (differ or seen_cooked != sorted(cooked) or sorted(call for call in seen_calls if call) != sorted(calls)
                or counts != (expected, expected, len(cooked), len(calls))):
            raise StepFailed(f'mesh contents: {len(lines)} read back ({len(seen_cooked)} cooked, {len(seen_calls)} transient; MESH_CONTENTS {len(cooked)} and '
                             f'{len(calls)}), {len(differ)} differ from {MESH_GOLDEN}' + (f' (first: {differ[0]})' if differ else '')
                             + (f'; cooked {seen_cooked}, not {sorted(cooked)}' if seen_cooked != sorted(cooked) else '')
                             + (f'; transient calls {sorted(str(c) for c in seen_calls)}, not {sorted(calls)}'
                                if sorted(call for call in seen_calls if call) != sorted(calls) else '')
                             + f'; "{done.group(0).strip()}" (log: {log})')
        return f'mesh contents: {len(lines)} checked against {MESH_GOLDEN} ({len(cooked)} cooked, {len(calls)} transient), 0 differ'

    def check_smoke_geometry(self, name, text, log):
        """M9a decisions 24, 25, 30 (piece V9): the smoke test's "[smoke] ok geometry at the first idle: used <u> (cooked <k>,
        transient <t>), <b> buffers, published <p>, blas built <bb> (cooked <bk>)" line, the GpuGeometry pool's figures once the
        world's first loads settled: every mesh the world draws used and published - its TEMPLATE_GLTF_MODELS cooked meshes and
        TEMPLATE_DRAWN_TRANSIENT_MESHES transient meshes (M9b decision 22: one slot per distinct mesh; the hidden portal quad
        none) - with today's GEOMETRY_BUFFERS_PER_MESH buffers each, and one BLAS per BLAS record (M9b's C4, decision 15: shared
        by the models over one mesh with equal opacity, so on the templates one per drawn mesh; Demo: used 9, 27 buffers,
        published 9, blas built 9 (cooked 3), 10 before C4). Returns a detail text, or raises StepFailed."""
        line = self.SMOKE_GEOMETRY_IDLE_LINE.search(text)
        if not line:
            raise StepFailed(f'no "[smoke] ok geometry at the first idle:" line: the GpuGeometry pool was not checked at the first idle (log: {log})')
        used, cooked, transient, buffers, published, blas, blas_cooked = (int(group) for group in line.groups())
        models, transients = TEMPLATE_GLTF_MODELS.get(name, 0), TEMPLATE_DRAWN_TRANSIENT_MESHES.get(name, 0)
        drawn = models + transients
        wrong = [f'{what} {count}, not {expected}' for what, count, expected in
                 (('used', used, drawn), ('cooked', cooked, models), ('transient', transient, transients),
                  ('buffers', buffers, GEOMETRY_BUFFERS_PER_MESH * drawn), ('published', published, drawn), ('blas built', blas, drawn),
                  ('blas built cooked', blas_cooked, models)) if count != expected]
        if wrong:
            raise StepFailed(f'{line.group(0).strip()}: ' + ', '.join(wrong) + f' (TEMPLATE_GLTF_MODELS, TEMPLATE_DRAWN_TRANSIENT_MESHES, '
                             f'GEOMETRY_BUFFERS_PER_MESH: one BLAS record per drawn mesh; log: {log})')
        return f'geometry at the first idle: {drawn} meshes, {buffers} buffers, {blas} BLASes'

    SMOKE_REGISTRY_LINE = re.compile(r'^\[smoke\]\s+ok\s+registry: (\d+) records, initial scan (\d+) ms', re.MULTILINE)
    SMOKE_BROWSER_LINE = re.compile(r'^\[smoke\]\s+ok\s+the Content Browser finds (\d+) asset\(s\) with type:Texture', re.MULTILINE)
    SMOKE_PROBLEMS_LINE = re.compile(r'^\[smoke\]\s+ok\s+the Asset problems panel lists (\d+) problem\(s\) in (\d+) asset\(s\), '
                                     r'as RunValidation does with its options', re.MULTILINE)
    # The Data Browser's view model lists what the registry answers for type:frt.Texture, with the type's columns (M5, 12.2).
    SMOKE_DATA_BROWSER_LINE = re.compile(r'^\[smoke\]\s+ok\s+the Data Browser shows (\d+) of (\d+) record\(s\) of type:frt\.Texture '
                                         r'with a Width column', re.MULTILINE)
    # A read-only editor's registry runs the meta lifecycle too, reporting only (edit [55]): the in-place run is one.
    SMOKE_READER_LIFECYCLE_LINE = re.compile(r'^\[smoke\]\s+ok\s+the read-only registry runs the meta lifecycle, reporting only',
                                             re.MULTILINE)

    def check_smoke_registry(self, name, config, text, log):
        """The smoke test's registry check: the initial scan completed (its "[smoke] ok registry:" line), the
        editor's Content Browser finds what the registry holds (in SMOKE_TEXTURES templates it finds textures), and its
        Asset problems panel lists what validate does over the same mounts (design 12.8, edit [18]), and the Data
        Browser's view model lists what the registry answers for type:frt.Texture with a Width column (12.2). Records
        the host's "[assets] initial scan:" line, which must come before its first BuildWorld, for the summary. Returns
        a detail text, or raises StepFailed."""
        self.read_initial_scan(f'editor, {name} ({config})', log, required=True)
        registry = self.SMOKE_REGISTRY_LINE.search(text)
        if not registry:
            raise StepFailed('no "[smoke] ok registry:" line: the asset registry check did not pass')
        found = self.SMOKE_BROWSER_LINE.search(text)
        if not found:
            raise StepFailed('no "[smoke] ok the Content Browser finds" line: the Content Browser check did not pass')
        if name in SMOKE_TEXTURES and int(found.group(1)) == 0:
            raise StepFailed(f'the Content Browser of {name} finds no texture (type:Texture)')
        problems = self.SMOKE_PROBLEMS_LINE.search(text)
        if not problems:
            raise StepFailed('no "[smoke] ok the Asset problems panel lists" line: the problems panel did not list what '
                             'RunValidation does with its options')
        browser = self.SMOKE_DATA_BROWSER_LINE.search(text)
        if not browser:
            raise StepFailed('no "[smoke] ok the Data Browser shows" line: the Data Browser check did not pass')
        if name in SMOKE_TEXTURES and int(browser.group(2)) == 0:
            raise StepFailed(f'the Data Browser of {name} lists no texture (type:frt.Texture)')
        if not self.SMOKE_READER_LIFECYCLE_LINE.search(text):
            raise StepFailed('no "[smoke] ok the read-only registry runs the meta lifecycle, reporting only" line: the '
                             'read-only editor runs no meta lifecycle')
        return (f'registry: {registry.group(1)} records, {found.group(1)} textures, {problems.group(1)} problems, '
                f'initial scan {registry.group(2)} ms')

    # Lines of the smoke test's file edits that must have passed: without them the step tested nothing. The material's reload
    # runs through the asset pipeline (M7 decision 23): polled each frame until its Version rose, then its value checked at
    # the same address, the frames it took named.
    SCRATCH_EDIT_CHECKS = (
        ('the material reload', re.compile(r'^\[smoke\]\s+ok\s+\S.* reloaded: version (\d+) -> (\d+), roughness \S+, after (\d+) frames\s*$',
                                           re.MULTILINE)),
        ('the shader rebuild', re.compile(r'^\[smoke\]\s+ok\s+exactly the \d+ program\(s\) that read ', re.MULTILINE)),
        # M5 (12.2): a table whose $rowType is not registered (TYPE001, rows schema-free), listed by rows table:SmokeTable.
        ('the Data Browser table', re.compile(r'^\[smoke\]\s+ok\s+the Data Browser lists 2 row\(s\) of rows table:SmokeTable, ',
                                              re.MULTILINE)),
        # M7 decision 26 (piece V7): the inspector edits the roughness of the copy's loaded material with the second path;
        # each line is a value the live material showed, polled every frame: the unsaved edit through a transient build (the
        # file unchanged), Undo (the document clean), then Redo and Save, the file canonical and changed in that key's line
        # alone (SMOKE_MATERIAL_SAVE_LINE, which the Git run's git diff checks too).
        ("the inspector's material edit", re.compile(r"^\[smoke\]\s+ok\s+material inspector: an unsaved edit of .+?'s roughness \S+ -> \S+ "
                                                     r"shows in the live material through a transient build \(version (\d+) -> (\d+)\) "
                                                     r"after (\d+) frames, and the file is unchanged\s*$", re.MULTILINE)),
        ("its Undo", re.compile(r"^\[smoke\]\s+ok\s+material inspector: Undo restores .+?'s roughness \S+ in the live material "
                                r"\(version (\d+) -> (\d+)\) after (\d+) frames and leaves the document clean\s*$", re.MULTILINE)),
        ("its Redo and Save", re.compile(r"^\[smoke\]\s+ok\s+material inspector: Redo and Save wrote /Project/\S+ canonically: ", re.MULTILINE)),
    )
    SMOKE_MATERIAL_SAVE_LINE = re.compile(r"^\[smoke\]\s+ok\s+material inspector: Redo and Save wrote (/Project/\S+) canonically: it differs "
                                          r"from what it was only in the line '(roughness: [^']+)'", re.MULTILINE)
    # M8 (piece V8): the smoke test's texture edits on a scratch copy of SCRATCH_TEMPLATE (EditorSmokeTest.h), each run of the copy:
    # decision 19's reload of a texture a drawn material uses (polled until the pool published its new version), the leak edits
    # (§16.2, decision 12: ten albedo edits, ending as they began, the open requests and the residency as before) and decision 33
    # (b)'s budget pressure (an entity's textures evicted by the manager below a lowered budget, then loaded again).
    SCRATCH_TEXTURE_CHECKS = (
        ('the texture reload', re.compile(r'^\[smoke\]\s+ok\s+texture reloaded: \S+ version (\d+) -> (\d+), after (\d+) frames; ', re.MULTILINE)),
        ('the texture leak edits', re.compile(r'^\[smoke\]\s+ok\s+texture leak: 10 edits, handles (\d+) -> \1, resident (\d+) \(([\d.]+) MiB\) -> '
                                              r'\2 \(\3 MiB\); ', re.MULTILINE)),
        ('the texture budget pressure', re.compile(r'^\[smoke\]\s+ok\s+texture budget: evicted (\d+), resident [\d.]+ MiB <= budget [\d.]+ MiB, '
                                                   r'reloaded \1; ', re.MULTILINE)),
    )
    # M9a (piece V9): the smoke test's model edits on a scratch copy of SCRATCH_TEMPLATE (EditorSmokeTest.h), each run of the copy:
    # decision 33's model reload - Duck's buffer (Duck0.bin) rewritten with one vertex moved through the copy's asset writer, polled
    # until its mesh's ContentVersion moved and the pool published the replacement: Translate and Assimp once more, the mesh
    # replaced, Duck's BLAS built again, no other mesh's buffers touched - and inside the M8 budget step (decision 33 (b) with
    # models as assets) M9b decision 14's two halves on Sponza (piece GP, sub-piece L), its model's slot the same throughout:
    # (a) its 600 undrawn Updates release its BLAS and its use, its mesh's buffers kept (released +0), and on its return
    # re-used with 0 cooked uploads and its BLAS built once more; (b) destroyed again, after the texture eviction, its kept
    # buffers - the only ones (the step checks it) - released by the GpuGeometry pool's LRU under a budget one byte below the
    # pool's charge (released +1, lru +1, nothing kept after), and on its return written again once (1 cooked upload, its
    # BLAS built once more).
    SCRATCH_MODEL_CHECKS = (
        ('the model reload', re.compile(r'^\[smoke\]\s+ok\s+model reloaded: Duck version (\d+) -> (\d+), after (\d+) frames; translated \+1, imports \+1, '
                                        r'replaced \+1, blas built \+1, cooked mesh uploads \+1, ', re.MULTILINE)),
        ('the geometry kept', re.compile(r'^\[smoke\]\s+ok\s+geometry kept: ([\d.]+) MiB kept at zero use after 600 Updates, re-used on respawn with 0 '
                                         r'uploads, its BLAS rebuilt \(.*?; cooked mesh uploads \+0, cooked blas builds \+1, released \+0, ', re.MULTILINE)),
        ('the geometry budget', re.compile(r'^\[smoke\]\s+ok\s+geometry budget: ([\d.]+) MiB released by the LRU under a ([\d.]+) MiB budget, '
                                           r'nothing else released, re-uploaded on respawn, model handle kept \(the pool\'s charge (\d+) bytes, its '
                                           r'budget (\d+) bytes; released \+1, lru \+1, kept 0\.0 MiB after the release; .*?; cooked mesh uploads \+1, '
                                           r'cooked blas builds \+1, ', re.MULTILINE)),
    )
    # The steps of the Content Browser, the dialogs and the closing of the editor (Editor/Source/SmokeBrowser.cpp), the last of a run,
    # each part's line with what it found. In place, read-only: a folder, a search and two pickers are drawn, an asset is picked
    # and opened, and no file of the project, of what the editor remembers of it, or of the engine's content is new, gone or written.
    SMOKE_BROWSER_LOOK_LINE = re.compile(r'^\[smoke\]\s+ok\s+browser look: (\d+) folder\(s\) and (\d+) material\(s\) of /Project are drawn, two '
                                         r'pickers are drawn, (/Project/\S+) was picked and is open; none of the (\d+) files of the project and the '
                                         r"engine's content changed\s*$", re.MULTILINE)
    # On a scratch copy: (what, whether a copy without a repository does it too, its line). Without a repository the parts whose
    # files go another way there: a rename, a folder's move, a deletion that replaces, a copy.
    SCRATCH_BROWSER_CHECKS = (
        ('a material made, renamed and undone', False, re.compile(
            r'^\[smoke\]\s+ok\s+browser create: (/Project/\S+) was made, renamed to \S+ with its GUID kept, deleted, and is gone after three undos, '
            r'each of which put every file back\s*$', re.MULTILINE)),
        ('an import with a taken name', False, re.compile(
            r'^\[smoke\]\s+ok\s+browser import: of two files the one with a taken name stands beside the first as \S+_1\.png, '
            r'\S+ kept its bytes, and both are gone after an undo, all else as it was\s*$', re.MULTILINE)),
        ('the rename of a texture that a model names by its path', True, re.compile(
            r'^\[smoke\]\s+ok\s+browser rename: the plan for 8773302468495022225\.jpg warned that /Project/Models/Sponza/Sponza\.gltf names it by its '
            r'path; renamed, the model was read [1-9]\d* time\(s\) more and is drawn, without BUILD001; undone, every file has its old '
            r'bytes\s*$', re.MULTILINE)),
        ('the move of a folder and its undo', True, re.compile(
            r'^\[smoke\]\s+ok\s+browser move: (/Project/\S+) with its ([1-9]\d*) assets went to /Project/\S+ and back by undo, each with its GUID and '
            r'its bytes, while the file watcher was on\s*$', re.MULTILINE)),
        ('a deletion with "Replace with"', True, re.compile(
            r'^\[smoke\]\s+ok\s+browser replace: slot \d+ of /Project/\S+ showed a copy of \S+ \([0-9a-f]{16}\) that took its place, and the material again when the copy '
            r'was deleted with "Replace with"; at the end the material\'s meta keeps the copy\'s path, and no other file is changed\s*$', re.MULTILINE)),
        ('a copy of a folder', True, re.compile(
            r'^\[smoke\]\s+ok\s+browser duplicate: /Project/Models/Duck and its ([1-9]\d*) assets were copied to /Project/\S+: [1-9]\d* references stay in '
            r'the copy, \d+ go elsewhere and none to the original\s*$', re.MULTILINE)),
        ('the lists of problems', False, re.compile(
            r"^\[smoke\]\s+ok\s+browser problems: the panel lists by itself the [1-9]\d* problem\(s\) that validate finds, and draws REF001 of \S+; the browser's "
            r'is:problem lists the [1-9]\d* asset\(s\) of /Project that have one ', re.MULTILINE)),
        ('the keys of a rename', False, re.compile(
            r'^\[smoke\]\s+ok\s+browser keys: Ctrl\+F, a name, Down, F2, a name and Enter moved /Project/\S+ to \S+, and Ctrl\+Z moved it back with its '
            r'bytes\s*$', re.MULTILINE)),
        ('the drag onto a folder', False, re.compile(
            r'^\[smoke\]\s+ok\s+browser drag: /Project/\S+ stayed where it was after Esc, and is /Project/\S+ after the drop\s*$', re.MULTILINE)),
        ('Delete beside a dialog', False, re.compile(
            r'^\[smoke\]\s+ok\s+browser dialog: Delete left /Project/\S+ alone while a dialog was open; without one it asked, and '
            r'"Cancel" kept the file\s*$', re.MULTILINE)),
        ('Ctrl+T and a picker', False, re.compile(
            r'^\[smoke\]\s+ok\s+browser open: Ctrl\+T, a name and Enter in the editor\'s own picker opened /Project/\S+\s*$', re.MULTILINE)),
        ('the closing that a refused save stops', False, re.compile(
            r'^\[smoke\]\s+ok\s+browser closing: "Save and close" could not save /Project/\S+ \(.*changed on disk.*\), so the dialog came again; '
            r'after "Cancel" the editor is open\s*$', re.MULTILINE)),
        ('the clean-up', True, re.compile(
            r"^\[smoke\]\s+ok\s+browser clean-up: /Project/\S+ is gone, every other file is as it was before the first step but /Project/\S+\.meta, "
            r"and the [1-9]\d* files that its commands deleted are in the project's Local folder\s*$", re.MULTILINE)),
    )
    # The last line and the last step of a run with a repository: the step answers the closing dialog with "Discard all and
    # close", after "[smoke] PASSED", and the editor ends with exit code 0.
    SCRATCH_BROWSER_DISCARD_LINE = re.compile(r'^\[smoke\]\s+ok\s+browser discard: (/Project/\S+) is open with an edit that is not saved: '
                                              r'"Discard all and close" is to end the run\s*$', re.MULTILINE)
    SCRATCH_BROWSER_CLOSE_LINES = re.compile(r'^\[smoke\] PASSED\s*$(?:\n.*)*?\n\[smoke\] step: browser discard: the editor closes and saves nothing\s*$',
                                             re.MULTILINE)
    # M9b decision 14 (b)'s readback of Sponza's mesh, written again after the LRU's release: the mesh contents step's hashes
    # ("[smoke] geometry budget contents: <model mount path> vb <h> ib <h> rt <h> sec <h> stats <h>"), equal to MESH_GOLDEN's line
    # for SCRATCH_GEOMETRY_MODEL; and the bytes its mesh is charged, derived from that line's vertex and index counts: each
    # stream (GEOMETRY_STREAM_BYTES per vertex, 4 per index) rounded up to the 64 KiB placement alignment (21.5 MiB).
    SCRATCH_GEOMETRY_CONTENTS_LINE = re.compile(r'^\[smoke\] geometry budget contents: (\S+) vb ([0-9a-f]{40}) ib ([0-9a-f]{40}) rt ([0-9a-f]{40}) '
                                                r'sec ([0-9a-f]{40}) stats ([0-9a-f]{40})\s*$', re.MULTILINE)
    SCRATCH_GEOMETRY_MODEL = '/Project/Models/Sponza/Sponza.gltf'
    GEOMETRY_STREAM_BYTES = (72, 28)          # a raster vertex (Vertex72) and an RT vertex (Rt28)
    GEOMETRY_PLACEMENT_BYTES = 64 * 1024      # rhi::GpuBufferPlacementAlignment

    @classmethod
    def golden_geometry_bytes(cls, model):
        """The GpuGeometry charge of Model's mesh as MESH_GOLDEN's line for it gives it: its vertex and index counts, each stream's
        bytes rounded up to GEOMETRY_PLACEMENT_BYTES (M9a decision 23). StepFailed when the line is not there."""
        try:
            lines = (GOLDEN_DIR / MESH_GOLDEN).read_text(encoding='utf-8').splitlines()
        except OSError as error:
            raise StepFailed(f'the mesh golden {MESH_GOLDEN} cannot be read: {error}') from None
        tokens = next((line.split(' ') for line in lines if line.startswith(model + ' vertices ')), None)
        if tokens is None:
            raise StepFailed(f'{MESH_GOLDEN} has no line for {model}')
        vertices, indices = int(tokens[tokens.index('vertices') + 1]), int(tokens[tokens.index('indices') + 1])
        placed = lambda size: -(-size // cls.GEOMETRY_PLACEMENT_BYTES) * cls.GEOMETRY_PLACEMENT_BYTES
        return placed(vertices * cls.GEOMETRY_STREAM_BYTES[0]) + placed(indices * 4) + placed(vertices * cls.GEOMETRY_STREAM_BYTES[1])
    # M8 decision 25 (piece V8): an owner start of the scratch copy, closed through its window once idle (EditorSmokeTest.h,
    # [Editor] SmokeTestOwnerRestart).
    OWNER_RESTART_LINE = re.compile(r'^\[smoke\]\s+ok\s+owner restart: idle at frame (\d+); closing through its window \(WM_CLOSE\)',
                                    re.MULTILINE)

    # The lifecycle's meta for the PNG the smoke test adds, through the provider named (edit [4]).
    SCRATCH_META_LINE = re.compile(r'^\[smoke\]\s+ok\s+the lifecycle created (\S+\.png)\.meta through the (\w+) provider', re.MULTILINE)

    # M6 piece L6 (verification V19, V20, V22): the smoke test's checks of DATA_SMOKE_TEMPLATE's data (Blank's scene, a
    # data asset, and its shapes' table), which every editor smoke over that template must have passed, in place and on a
    # scratch copy: the scene and table resident once the edit world is built, Play, Stop, Play leaving every slot's
    # counts and state as they were, the session's set taking exactly one public ref, at exit only the edit world's set
    # holding the scene, and the exit barrier releasing Blank's game payloads, its scene and table at least, none leaked.
    DATA_SMOKE_CHECKS = (
        ('its scene and table resident after BuildEditWorld',
         re.compile(r"^\[smoke\]\s+ok\s+Blank's scene and table are resident after BuildEditWorld", re.MULTILINE)),
        ("the session's set", re.compile(r"^\[smoke\]\s+ok\s+the session's set holds .+: its public refs rose by exactly 1", re.MULTILINE)),
        ('the first Stop', re.compile(r"^\[smoke\]\s+ok\s+after the first Stop: every slot's counts and state are as before the "
                                      r"first Play \(identical\)", re.MULTILINE)),
        ('the second Play', re.compile(r"^\[smoke\]\s+ok\s+every slot's counts and state at the same point of the second Play are the "
                                       r"first's \(identical\)", re.MULTILINE)),
        ('the second Stop', re.compile(r"^\[smoke\]\s+ok\s+after the second Stop: every slot's counts and state are as before the "
                                       r"first Play \(identical\)", re.MULTILINE)),
        ('the exit', re.compile(r"^\[smoke\]\s+ok\s+at exit only the edit world's set holds ", re.MULTILINE)),
        ("the exit barrier's release", re.compile(r'^\[assets\] exit: released ([2-9]|\d\d+) game payloads, 0 leaked', re.MULTILINE)),
    )
    # M9a decision 44 (piece V9): the smoke test's reading of each module reload once decision 44's line closed (the rebuilt world's
    # fourth rendered frame): no import, no cooked mesh uploaded or given a BLAS again, the transients drawn again and the frames.
    SMOKE_MODULE_RELOAD_LINE = re.compile(r'^\[smoke\]\s+ok\s+module reload: imports 0, cooked mesh uploads 0, cooked blas builds 0, transient meshes '
                                          r'(\d+), frames (\d+)', re.MULTILINE)
    # M9a decision 45 (piece V9): a world clone shares handles - the play world's first rendered frame against the edit world's
    # first idle: every cloned component's model handle the edit world's (n of them), and no slot more but the game's own data.
    SMOKE_PLAY_SHARES_LINE = re.compile(r'^\[smoke\]\s+ok\s+play shares handles: models (\d+), slots \+0, game data \+(\d+)\b', re.MULTILINE)
    # M9a decision 63 (piece V9): the inspector's line above a material document's fields when it names a base: (C9's documents),
    # checked in place over each template's document of INSPECTOR_BASES.
    SMOKE_INSPECTOR_BASE_LINE = re.compile(r"^\[smoke\]\s+ok\s+inspector: (\S+) shows 'values not set here come from (\S+); greyed values show "
                                           r"C\+\+ defaults, not the base's, until M11' above its fields", re.MULTILINE)
    # The material document whose base: line each template's in-place smoke checks (decision 63): Demo's Duck_mat1.frt, whose base is
    # the material Assimp appends to Duck.gltf (C9's content commit); Blank's documents name no base.
    INSPECTOR_BASES = {'Demo': ('Duck_mat1.frt', '/Project/Models/Duck/Duck.gltf#material:#default')}
    # The GPU scene's material entries against the material payloads (CGpuScene::CheckMaterialEntries, M7 decision 24), at the
    # end of the first rendered Update that followed the world's build, each module reload and the material reload: each
    # line's count must be the template's MATERIAL_ENTRIES (positive evidence: the check compared that many entries), and
    # it ends with the live entries left out as not drawn (", <u> undrawn", M8 decision 39), which the detail shows.
    SMOKE_MATERIAL_ENTRIES_LINE = re.compile(r'^\[smoke\]\s+ok\s+material entries: (\d+) checked after (.+?), (\d+) undrawn\s*$',
                                             re.MULTILINE)
    # What the checks must follow (decisions 24 and 37: each event's check seen, not the world's alone): the world's build,
    # the smoke test's two module reloads (its steps at frames 915 and 950) and, on a scratch copy, the material reload. One
    # line names several events when a check was still pending as the next came ("<what> and <what>").
    SMOKE_MATERIAL_ENTRIES_AFTER = ('the world was built', 'a module reload in edit mode', 'a module reload during play')
    SMOKE_MATERIAL_ENTRIES_AFTER_SCRATCH = ('the material reload', "the inspector's material edit")

    # The inspector shows the scene with its fields: read-only in place (-Assets:ReadOnly=1), editable on a scratch copy,
    # whose writer the smoke run is.
    DATA_SMOKE_INSPECTOR = re.compile(r"^\[smoke\]\s+ok\s+the inspector shows \S+ (read-only|editable \(the scratch copy's writer\)) "
                                      r"with its fields CameraTranslation, Shapes", re.MULTILINE)
    # M7 decision 26 (piece V7): the inspector shows Blank's Floor material, a `.frt` document, with every field of
    # frt.Material (MATERIAL_FIELDS), its albedo colour the live material's: read-only in place, editable on a scratch copy.
    DATA_SMOKE_MATERIAL_INSPECTOR = re.compile(r"^\[smoke\]\s+ok\s+inspector: Floor\.frt \(frt\.Material\) "
                                               r"(read-only|editable \(the scratch copy's writer\)), (\d+) fields ", re.MULTILINE)
    # The scratch copy's only (V19, decision 26): an unsaved inspector edit of the scene shows in its payload as a transient
    # build, survives a module reload, is undone, then redone and saved canonically.
    DATA_SCRATCH_CHECKS = (
        ('the unsaved edit', re.compile(r'^\[smoke\]\s+ok\s+an unsaved edit of .+ shows in its payload', re.MULTILINE)),
        ('the unsaved edit across a module reload', re.compile(r'^\[smoke\]\s+ok\s+the unsaved edit survives a module reload', re.MULTILINE)),
        ('Undo', re.compile(r'^\[smoke\]\s+ok\s+Undo restores ', re.MULTILINE)),
        ('Redo and Save', re.compile(r'^\[smoke\]\s+ok\s+Redo and Save wrote .+ canonically', re.MULTILINE)),
    )

    def check_smoke_assets(self, name, text, log, scratch, dcc_textures=0):
        """What one editor smoke run over Name (its output Text; Scratch: on a scratch copy, the copy's writer) shows of the
        asset runtime (M6 pieces K6 and L6, M7): no LOAD00x line; the "[assets] idle at frame" line with the template's data
        (TEMPLATE_DATA), materials (TEMPLATE_MATERIALS) and the engine's fonts (ENGINE_FONTS) loaded, none failed, no
        synchronous load; every "[module] reload: resident <a> -> <b>" line of the smoke test's module reloads with a == b
        and nothing built (a read-only run's reload re-finalizes from the DDC), but at one reload of a scratch copy of
        DATA_SMOKE_TEMPLATE, whose unsaved edit builds in memory (check_reload_builds); the exit line with none leaked and the
        payloads of the template's own types released (TEMPLATE_GAME_PAYLOADS); the GPU scene's material entries checked
        against the material payloads after the world's build, each of the smoke test's two module
        reloads and, on a scratch copy, the material reload and the inspector's material edit (SMOKE_MATERIAL_ENTRIES_AFTER),
        every check with the template's MATERIAL_ENTRIES. Over DATA_SMOKE_TEMPLATE also L6's
        checks of its data: DATA_SMOKE_CHECKS, the inspector read-only in place and editable on a scratch copy, and there
        DATA_SCRATCH_CHECKS; and V7's inspector over Blank's Floor material (DATA_SMOKE_MATERIAL_INSPECTOR: Floor.frt with
        MATERIAL_FIELDS fields, read-only in place, editable on a scratch copy). Dcc_Textures: the distinct textures a scratch
        run's DCC step made the GpuTextures pool claim and publish (M9c piece V: its clean-up line's counts). Returns a detail
        text, or raises StepFailed."""
        # M8: a scratch copy's texture edits claim one texture more than the world draws at its first idle (SCRATCH_TEXTURE_EDITS);
        # M9c: its DCC step's textures more (its files' and its model's).
        extra = SCRATCH_TEXTURE_EDITS.get(name, 0) + dcc_textures if scratch else 0
        reloads = list(self.MODULE_RELOAD_FIGURES_LINE.finditer(text))
        # M9a decision 44: in place (nothing edited) the pool's exit line is exact for a world built once and again at each of the
        # smoke test's module reloads; a scratch copy's edits reload and release meshes on purpose (their own checks).
        loads = self.check_asset_loads(text, log, data=TEMPLATE_DATA.get(name), raw=ENGINE_FONTS,
                                       released=TEMPLATE_GAME_PAYLOADS.get(name) or None, materials=TEMPLATE_MATERIALS.get(name),
                                       textures=TEMPLATE_TEXTURES.get(name), textures_line=True,
                                       line_textures=TEMPLATE_TEXTURES.get(name, 0) + extra if extra else None,
                                       models=TEMPLATE_MODELS.get(name), meshes=TEMPLATE_MESHES.get(name),
                                       geometry_of=None if scratch else (name, len(reloads)))
        entries = [(int(match.group(1)), match.group(2), int(match.group(3))) for match in self.SMOKE_MATERIAL_ENTRIES_LINE.finditer(text)]
        expected_entries = MATERIAL_ENTRIES.get(name)
        events = self.SMOKE_MATERIAL_ENTRIES_AFTER + (self.SMOKE_MATERIAL_ENTRIES_AFTER_SCRATCH if scratch else ())
        unchecked = [event for event in events if not any(event in after for _, after, _ in entries)]
        if unchecked:
            raise StepFailed('no "[smoke] ok material entries: <n> checked after ..., <u> undrawn" line after ' + ', '.join(unchecked)
                             + f': the GPU scene\'s material entries were not checked against the material payloads then (log: {log})')
        wrong_entries = [f'{count} after {after}' for count, after, _ in entries if expected_entries is not None and count != expected_entries]
        if wrong_entries:
            raise StepFailed(f'material entries checked: {", ".join(wrong_entries)}, not {expected_entries} (MATERIAL_ENTRIES; log: {log})')
        if not reloads:
            raise StepFailed(f'no "[module] reload: resident" line: the smoke test\'s module reloads reported no resident counts (log: {log})')
        allowed = self.check_reload_builds(name, reloads, log, scratch)
        for reload in reloads:
            self.check_module_reload_figures(name, reload, log, scratch=allowed)
        # M9a decision 44 (piece V9): the smoke test's own reading of each reload, once its line closed: as many "[smoke] ok module
        # reload:" lines as reloads, each with the template's transient meshes drawn again (TEMPLATE_DRAWN_TRANSIENT_MESHES since
        # M9b's deduplication) and at least MODULE_RELOAD_FRAMES frames.
        smoke_reloads = [(int(match.group(1)), int(match.group(2))) for match in self.SMOKE_MODULE_RELOAD_LINE.finditer(text)]
        if len(smoke_reloads) != len(reloads) or any(transient != TEMPLATE_DRAWN_TRANSIENT_MESHES.get(name, 0) or frames < self.MODULE_RELOAD_FRAMES
                                                      for transient, frames in smoke_reloads):
            raise StepFailed(f'{len(smoke_reloads)} "[smoke] ok module reload: imports 0, cooked mesh uploads 0, cooked blas builds 0, transient meshes '
                             f'<t>, frames <f>" line(s) ({smoke_reloads}) for {len(reloads)} module reload(s): not one per reload with transient '
                             f'meshes {TEMPLATE_DRAWN_TRANSIENT_MESHES.get(name, 0)} (TEMPLATE_DRAWN_TRANSIENT_MESHES) and frames >= '
                             f'{self.MODULE_RELOAD_FRAMES} (log: {log})')
        detail = (f'{loads}; {len(reloads)} module reload(s), each with as many assets resident after it as before, no import, no cooked '
                  f'mesh uploaded or given a BLAS again and {TEMPLATE_DRAWN_TRANSIENT_MESHES.get(name, 0)} transient meshes drawn again; '
                  f'{len(entries)} material entries check(s), {entries[0][0]} each, '
                  f'{"/".join(str(undrawn) for _, _, undrawn in entries)} undrawn')
        if name != DATA_SMOKE_TEMPLATE:
            return detail
        missing = [what for what, pattern in self.DATA_SMOKE_CHECKS + (self.DATA_SCRATCH_CHECKS if scratch else ())
                   if not pattern.search(text)]
        inspector = self.DATA_SMOKE_INSPECTOR.search(text)
        shown = 'editable' if scratch else 'read-only'
        if not inspector or not inspector.group(1).startswith(shown):
            missing.append(f'the inspector showing the scene {shown}')
        material = self.DATA_SMOKE_MATERIAL_INSPECTOR.search(text)
        if not material or not material.group(1).startswith(shown) or int(material.group(2)) != MATERIAL_FIELDS:
            missing.append(f'the inspector showing Floor.frt {shown} with frt.Material\'s {MATERIAL_FIELDS} fields'
                           + (f' (it drew {material.group(2)})' if material else ''))
        if missing:
            raise StepFailed(f'no check of {", ".join(missing)} passed ({name}\'s data; log: {log})')
        return (detail + f'; {name}\'s data checked' + (' (V19: an unsaved edit across a reload, Undo, Redo and Save)' if scratch else '')
                + f'; the inspector showed Floor.frt {shown}, {MATERIAL_FIELDS} fields')

    @staticmethod
    def check_reload_builds(name, reloads, log, scratch):
        """The builds of an editor smoke run's module reloads (Reloads: its MODULE_RELOAD_FIGURES_LINE matches): none, but at the
        one reload of a scratch copy (Scratch) of DATA_SMOKE_TEMPLATE that carries an unsaved edit of its scene (V19: the dirty
        document's transient build runs again for the new module); the smoke test's edit-mode and play-mode reloads build
        nothing, on a scratch copy too (M9a decision 44's "builds 0"; piece V9). Returns whether one reload may build (what
        check_module_reload_figures' Scratch takes), or raises StepFailed."""
        building = [reload.group(0) for reload in reloads if int(reload.group(3))]
        allowed = 1 if scratch and name == DATA_SMOKE_TEMPLATE else 0
        if len(building) > allowed:
            raise StepFailed(f'{len(building)} module reload(s) built something ({building[0]}), at most {allowed}: only the reload of a scratch '
                             f'copy of {DATA_SMOKE_TEMPLATE} with an unsaved edit builds (log: {log})')
        return allowed == 1

    def scratch_smoke_run(self, log, env, config, project, project_dir, shaders, output, provider, root, template=SCRATCH_TEMPLATE, dcc=None):
        """One editor smoke run with file edits over a scratch copy of Template (Env: the user-data directory FRT.bat new
        registered the engine in); the meta it creates goes through Provider. Dcc: the copy's DCC stage (M9c piece V), which the
        run's DCC step reads through [Editor] SmokeTestDcc (none: no DCC step). Returns (its output, the PNG it added)."""
        exe = BINARIES / f'Editor-{config}-Default.exe'
        since = Path(log).stat().st_size if Path(log).exists() else 0
        code, seconds = self.run_host([exe, f'-Project={project}', '-Editor:SmokeTest=1', f'-Editor:SmokeTestDir={output}',
                                       '-Editor:SmokeTestEdits=1', f'-Render:ShaderRoot={shaders}',
                                       *([f'-Editor:SmokeTestDcc={dcc}'] if dcc else []), *self.window_arguments],
                                      log, provider, cwd=project_dir, env=env, timeout=SMOKE_TIMEOUT, startupinfo=engine_startup())
        self.timings.append((f'editor smoke test with file edits, scratch copy of {template} ({config}, {provider})', f'{seconds:.1f} s'))
        text = Path(log).read_bytes()[since:].decode('utf-8', errors='replace')   # this run's lines alone
        if code != 0:
            failures = re.findall(r'^\[smoke\]\s+FAIL\s+(.*)$', text, re.MULTILINE)
            raise StepFailed(ended(code, log, since) + f' ({provider})' +
                             (': ' + '; '.join(f.strip() for f in failures[:3]) if failures else '') +
                             f' (the copy is kept: {root})')
        self.check_sync_loads(template, launcher=False)   # over the DCC step's expected failures too: none of them is a LOAD002
        # M9c (piece V): the textures the DCC step loaded, which the pool's exit line counts beside the template's; and the loads its
        # Unavailable step fails on purpose (LOAD001 naming a DccSmoke asset with IMP010: the held model's reload, then the Failed
        # placeholder of its new request), which leave the run's other checks.
        dcc_textures = 0
        if dcc:
            manifest = json.loads((Path(dcc) / 'dcc.json').read_text(encoding='utf-8'))
            text, expected_failures = self.split_dcc_expected_loads(text, manifest)
            if self.DCC_UNAVAILABLE_FAILED.search(text) and not expected_failures:
                raise StepFailed(f'the DCC step\'s Unavailable step saw its model Failed, but no "[assets] LOAD001 /Project/DccSmoke/... IMP010" line was '
                                 f'logged between its Reconfigure and the model Ready again ({provider}; the copy is kept: {root})')
            dcc_textures = self.check_dcc_pool(text, manifest, f'{provider}; the copy is kept: {root}')
        missing = [what for what, pattern in self.SCRATCH_EDIT_CHECKS if not pattern.search(text)]
        if template == SCRATCH_TEMPLATE:
            missing += [what for what, pattern in self.SCRATCH_TEXTURE_CHECKS + self.SCRATCH_MODEL_CHECKS if not pattern.search(text)]
        if missing:
            raise StepFailed(f'no check of {" or ".join(missing)} passed ({provider}; the copy is kept: {root})')
        if template == SCRATCH_TEMPLATE:
            self.check_browser_edits(text, provider == 'Git', project_dir, f'{provider}; the copy is kept: {root}')
            text = self.split_browser_expected_load(text)
        if template in SCRATCH_BUDGET_EVICTED:
            # Decision 33 (b): the budget step evicted and reloaded exactly the textures only the destroyed entity claims.
            evicted = int(dict(self.SCRATCH_TEXTURE_CHECKS)['the texture budget pressure'].search(text).group(1))
            if evicted != SCRATCH_BUDGET_EVICTED[template]:
                raise StepFailed(f'texture budget: evicted {evicted}, not {SCRATCH_BUDGET_EVICTED[template]} (SCRATCH_BUDGET_EVICTED: the textures only '
                                 f'the destroyed entity\'s materials claim) ({provider}; the copy is kept: {root})')
        self.check_asset_stage(text, log, self.cook_target(config), 'ddc', renderer=True)
        try:
            self.check_module(text, log, SCRATCH_NAME)
            self.check_smoke_assets(template, text, log, scratch=True, dcc_textures=dcc_textures)
            self.check_smoke_textures(template, text, log, contents=False)
        except StepFailed as failure:
            raise StepFailed(f'{failure} ({provider}; the copy is kept: {root})') from None
        metas = [m for m in self.SCRATCH_META_LINE.finditer(text) if m.group(2) == provider]
        if not metas:
            raise StepFailed(f'no "[smoke] ok the lifecycle created ... through the {provider} provider" line (the copy is kept: {root})')
        return text, metas[-1].group(1)

    def scratch_copy(self, log, env, config, template):
        """A new scratch copy of Template (design 13.5, step 3), never the engine checkout: FRT.bat new copies
        Templates/<Template> into a short directory of its own in %TEMP% (the scratch root, emptied first; a git
        repository, as every new project is), FRT.bat build builds its game module in Config, and the shaders are copied
        beside it. Env: the user-data directory the commands share, where FRT.bat new registers this engine for the copy
        to find it. Returns (the project's directory, its project file, the shaders' copy, the build's retries)."""
        root = self.scratch_root
        remove_tree(root)
        root.mkdir(parents=True, exist_ok=True)
        project_dir = root / SCRATCH_NAME
        project = project_dir / f'{SCRATCH_NAME}.frtproject'

        code, seconds = run([FRT, 'new', f'--name={SCRATCH_NAME}', f'--template={template}', f'--location={root}'],
                            log, cwd=ROOT, env=env, timeout=GENERATE_TIMEOUT)
        self.timings.append((f'scratch copy of {template} (FRT.bat new)', f'{seconds:.1f} s'))
        if code != 0 or not project.exists():
            errors = tail(log, lines=3, pattern=r'error|failed|cannot|new:')
            raise StepFailed('FRT.bat new: ' + ('timed out' if code is None else
                                                '; '.join(errors) if errors else f'exit code {code}'))
        # The template's Schemas/Migrations.yml comes along byte for byte (edit [65]): without it the copy would be
        # behind the engine (MIG001) the moment it is made.
        migrations = ROOT / 'Templates' / template / 'Schemas' / 'Migrations.yml'
        copied = project_dir / 'Schemas' / 'Migrations.yml'
        if not migrations.exists() or not copied.exists() or copied.read_bytes() != migrations.read_bytes():
            raise StepFailed(f'FRT.bat new did not carry {template}\'s Schemas/Migrations.yml over unchanged '
                             f'(the copy is kept: {root})')
        retries = self.build(log, f'--project={project}', f'--config={config}', env=env)

        shaders = root / 'Shaders'
        shutil.copytree(ROOT / 'Core' / 'Content' / 'Shaders', shaders, ignore=shutil.ignore_patterns('Bin'))
        # Both providers always run: verify needs git anyway, so a copy without a repository means FRT.bat new regressed.
        if not (project_dir / '.git').exists():
            raise StepFailed(f'FRT.bat new made no git repository in the copy, so the Git provider cannot be proven '
                             f'(the copy is kept: {root})')
        self.check_nothing_stray(project_dir)
        return project_dir, project, shaders, retries

    def check_nothing_stray(self, project_dir):
        """FRT.bat new staged everything of the copy before it generated and built it: git status lists nothing new then, or the
        first "git add" of whoever has the project would take what is only generated (Templates/Common/.gitignore). Raises
        StepFailed otherwise."""
        status = output_of(['git', '-C', str(project_dir), 'status', '--porcelain', '--untracked-files=all'])
        if status is None:
            raise StepFailed(f'git status failed in the copy (the copy is kept: {self.scratch_root})')
        stray = [line[3:] for line in status.decode('utf-8', errors='replace').splitlines() if line.startswith('?? ')]
        if stray:
            raise StepFailed(f'a project that was only made and built has {len(stray)} file(s) that git does not ignore: '
                             f'{", ".join(stray[:4])} (the copy is kept: {self.scratch_root})')

    def check_editor_state(self, run, project_dir, before, log):
        """What the editor remembers of the project at Project_Dir (its panels, its browser's folder) after Run is what it was
        Before (editor_state_files): it writes that when it closes, after its last line, and a scripted run never does. Raises
        StepFailed."""
        now = editor_state_files(project_dir)
        changed = sorted(file for file in {*before, *now} if before.get(file) != now.get(file))
        if changed:
            raise StepFailed(f'{run} wrote what the editor remembers of the project, which is the user\'s: {", ".join(changed[:5])} (log: {log})')

    def check_browser_look(self, name, text, log):
        """The Content Browser and the pickers in place, read-only (SMOKE_BROWSER_LOOK_LINE in the smoke run's output Text): they
        drew folders and materials of Name, and the run left the project's files as they were, none new, gone or written.
        Returns a detail text, or raises StepFailed."""
        look = self.SMOKE_BROWSER_LOOK_LINE.search(text)
        if not look:
            raise StepFailed(f'no "[smoke] ok browser look:" line: the Content Browser and the pickers were not drawn in place, or a file of '
                             f'{name} changed (log: {log})')
        if '0' in look.group(1, 2, 4):
            raise StepFailed(f'"{look.group(0).strip()}": it drew no folder or no material, or looked at no file (log: {log})')
        return f'the browser and two pickers drawn, {look.group(4)} files unchanged'

    # What the loader says of a loaded asset that is deleted: the material that the model shows until it is built again. The
    # step that deletes it with "Replace with" gets it once, before its line, by the number that the part's line gives.
    BROWSER_REPLACED_ID = re.compile(r'^\[smoke\]\s+ok\s+browser replace: slot \d+ of \S+ showed a copy of \S+ \(([0-9a-f]{16})\) ', re.MULTILINE)
    BROWSER_REPLACED_LOAD = re.compile(r'(?<=\n)\[assets\] LOAD001 ([0-9a-f]{16}): its asset changed into one this slot cannot hold \(removed, or now '
                                       r'another type\); the old payload stays until it is released\r?\n')
    BROWSER_REPLACED_STEP = re.compile(r'^\[smoke\] step: browser replace: the copy is deleted, and the material takes its place\s*?$.*?'
                                       r'^\[smoke\]\s+ok\s+browser replace: the copy is deleted, and the material takes its place\s*?$',
                                       re.MULTILINE | re.DOTALL)

    @classmethod
    def split_browser_expected_load(cls, text):
        """Text, a run's output, without the one LOAD001 line that the browser's deletion of a loaded material logs
        (BROWSER_REPLACED_LOAD within BROWSER_REPLACED_STEP, of BROWSER_REPLACED_ID). A second one, another asset's or one elsewhere
        stays in the text for the run's own load checks."""
        step = cls.BROWSER_REPLACED_STEP.search(text)
        copy = cls.BROWSER_REPLACED_ID.search(text)
        loads = cls.BROWSER_REPLACED_LOAD.finditer(text, step.start(), step.end()) if step and copy else ()
        load = next((load for load in loads if load.group(1) == copy.group(1)), None)
        return text[:load.start()] + text[load.end():] if load else text

    def check_browser_edits(self, text, repository, project_dir, where):
        """The steps of the Content Browser on a scratch copy (SCRATCH_BROWSER_CHECKS in the run's output Text; Repository: the
        copy has one, so every part ran, and the run ended through the closing dialog), and what they left of the copy at
        Project_Dir: their folder is gone, and the document that was open with an edit when the editor closed has its bytes of
        the repository's index still. Where: what a failure ends with. Returns a detail text, or raises StepFailed."""
        checks = [(what, pattern) for what, everywhere, pattern in self.SCRATCH_BROWSER_CHECKS if repository or everywhere]
        missing = [what for what, pattern in checks if not pattern.search(text)]
        if missing:
            raise StepFailed(f'no check of {" or ".join(missing)} passed (Editor/Source/SmokeBrowser.cpp; {where})')
        if (project_dir / 'Content' / 'SmokeBrowser').exists():
            raise StepFailed(f'the Content Browser\'s steps left Content/SmokeBrowser in the copy ({where})')
        if remembered := editor_state_files(project_dir):
            raise StepFailed(f'the scripted run wrote what the editor remembers for its user: {", ".join(remembered)} ({where})')
        if not repository:
            return f'{len(checks)} parts of the browser\'s steps'
        discard = self.SCRATCH_BROWSER_DISCARD_LINE.search(text)
        if not discard or not self.SCRATCH_BROWSER_CLOSE_LINES.search(text):
            raise StepFailed(f'the run did not end through "Discard all and close" over an unsaved document ({where})')
        relative = 'Content/' + discard.group(1)[len('/Project/'):]
        changed = output_of(['git', '-C', str(project_dir), 'diff', '--name-only', '--no-ext-diff', '--', relative])
        if changed is None or changed.strip():
            raise StepFailed(f'{relative} is not as it was, though its edit was discarded when the editor closed ({where})')
        return f'{len(checks)} parts of the browser\'s steps, closed over an unsaved {Path(relative).name}, which is as it was'

    def smoke_browser(self, log, config):
        """The Content Browser's steps alone (-Editor:SmokeTestBrowser=1) in Config, on a scratch copy of SCRATCH_TEMPLATE with its
        repository (scratch_copy), which the step deletes when it passes: SCRATCH_CONFIG's scratch run takes them after all its
        other steps."""
        env = self.env_for(log)
        self.note_untracked_ddc_run(SCRATCH_TEMPLATE)
        project_dir, project, shaders, retries = self.scratch_copy(log, env, config, SCRATCH_TEMPLATE)
        detail = self.browser_smoke_run(log, env, config, project, project_dir, shaders, self.scratch_root)
        remove_tree(self.scratch_root)
        return detail + (f'; build {retries}' if retries else '')

    def browser_smoke_run(self, log, env, config, project, project_dir, shaders, root):
        """smoke_browser's one run of the editor. Returns a detail text, or raises StepFailed."""
        output = self.run_dir / 'Smoke' / f'{SCRATCH_NAME}-{config}-Browser'
        since = Path(log).stat().st_size if Path(log).exists() else 0
        code, seconds = self.run_host([BINARIES / f'Editor-{config}-Default.exe', f'-Project={project}', '-Editor:SmokeTest=1',
                                       f'-Editor:SmokeTestDir={output}', '-Editor:SmokeTestEdits=1', '-Editor:SmokeTestBrowser=1',
                                       f'-Render:ShaderRoot={shaders}', *self.window_arguments],
                                      log, cwd=project_dir, env=env, timeout=SMOKE_TIMEOUT, startupinfo=engine_startup())
        self.timings.append((f'the browser\'s smoke steps, scratch copy of {SCRATCH_TEMPLATE} ({config})', f'{seconds:.1f} s'))
        text = Path(log).read_bytes()[since:].decode('utf-8', errors='replace')
        if code != 0:
            failures = re.findall(r'^\[smoke\]\s+FAIL\s+(.*)$', text, re.MULTILINE)
            raise StepFailed(ended(code, log, since) + (': ' + '; '.join(f.strip() for f in failures[:3]) if failures else '')
                             + f' (the copy is kept: {root})')
        self.check_sync_loads(SCRATCH_TEMPLATE, launcher=False)
        self.check_module(text, log, SCRATCH_NAME)
        detail = self.check_browser_edits(text, True, project_dir, f'the copy is kept: {root}')
        problem = next((line.strip() for line in self.split_browser_expected_load(text).splitlines() if self.LOAD_PROBLEM.search(line)), None)
        if problem:
            raise StepFailed(f'a load failed: {problem[:160]} (the copy is kept: {root})')
        return f'{detail}; output in {output}'

    def check_untracked(self, project_dir, added):
        """The copy is a git repository (FRT.bat new: git init, everything staged, nothing committed), so the editor, its
        writer there (Engine/Automation.h), creates the added PNG's meta through Git, which stages nothing: both files
        stay untracked (edit [4]). Raises StepFailed otherwise."""
        status = output_of(['git', '-C', str(project_dir), 'status', '--porcelain', '--untracked-files=all', '--', 'Content'])
        lines = (status or b'').decode('utf-8', errors='replace').splitlines()
        for path in (f'Content/{added}', f'Content/{added}.meta'):
            if f'?? {path}' not in lines:
                raise StepFailed(f'git status does not list {path} as untracked: {"; ".join(lines[:4]) or "nothing"} '
                                 f'(the copy is kept: {self.scratch_root})')

    def check_material_save_diff(self, project_dir, text):
        """M7 decision 26 (piece V7): what the smoke run's inspector saved (SMOKE_MATERIAL_SAVE_LINE in its output, Text), as
        the copy's repository sees it (FRT.bat new staged everything): git diff of that material shows exactly that key's
        line added or changed - one + line, the one the smoke test names, and at most one - line, both of that key - and
        nothing else. Returns a detail text; raises StepFailed otherwise."""
        saved = self.SMOKE_MATERIAL_SAVE_LINE.search(text)
        if not saved:
            raise StepFailed(f'no "[smoke] ok material inspector: Redo and Save wrote" line (the copy is kept: {self.scratch_root})')
        mount_path, line = saved.group(1), saved.group(2)
        relative = 'Content/' + mount_path[len('/Project/'):]
        diff = output_of(['git', '-C', str(project_dir), 'diff', '-U0', '--no-color', '--no-ext-diff', '--', relative])
        changed = [entry for entry in (diff or b'').decode('utf-8', errors='replace').splitlines()
                   if entry[:1] in '+-' and not entry.startswith(('+++', '---'))]
        added = [entry[1:] for entry in changed if entry.startswith('+')]
        removed = [entry[1:] for entry in changed if entry.startswith('-')]
        key = line.split(':', 1)[0] + ':'
        if added != [line] or len(removed) > 1 or any(not entry.startswith(key) for entry in removed):
            raise StepFailed(f'git diff of {relative} in the copy is not that one {key[:-1]} line: ' + ('; '.join(changed[:4]) or 'no change')
                             + f' (the copy is kept: {self.scratch_root})')
        return f'git diff of {relative}: only \'{line}\''

    def drop_repository(self, project_dir):
        """Deletes the copy's .git for a run through None. remove_tree swallows what it cannot delete, and a .git left in
        part would make the run detect Git again: StepFailed then."""
        remove_tree(project_dir / '.git')
        if (project_dir / '.git').exists():
            raise StepFailed(f'{project_dir / ".git"} could not be deleted for the None run (the copy is kept: {self.scratch_root})')

    def smoke_scratch(self, log, config):
        """The smoke steps that edit files, on a scratch copy of SCRATCH_TEMPLATE (scratch_copy), never on the engine
        checkout: the editor's smoke test runs over the copy with -Editor:SmokeTestEdits=1 and
        -Render:ShaderRoot=<the copy of the shaders>. Besides its usual steps it rewrites one of the copy's materials and
        appends a comment to one shader include, and checks through the file watcher (which a scripted run keeps off
        until those steps turn it on) that the material reloads and that exactly the programs including that file are
        rebuilt; it lists a table whose row type is not registered and adds a metaless PNG, whose meta the lifecycle
        creates through Git, both files left untracked. Last come the Content Browser's steps, at whose end the closing dialog
        is answered with "Discard all and close" (check_browser_edits). Then the same copy without its .git, nothing generated or built
        again, through None. The copy is deleted when the step passes, and kept for a look when it fails."""
        env = self.env_for(log)
        self.note_untracked_ddc_run(SCRATCH_TEMPLATE)   # the copy's runs build into the shared DDC
        self.dcc_copy = None
        project_dir, project, shaders, retries = self.scratch_copy(log, env, config, SCRATCH_TEMPLATE)
        root = self.scratch_root
        output = self.run_dir / 'Smoke' / f'{SCRATCH_NAME}-{config}'
        # M9c (piece V): the DCC stage below the copy, which the Git run's DCC step reads (the None run has none: its exports would
        # be DDC hits of the Git run's, and the restart step needs an export in flight).
        stage, manifest, stage_detail = self.dcc_stage(log, project_dir, project, env)
        text, added = self.scratch_smoke_run(log, env, config, project, project_dir, shaders, output, 'Git', root, dcc=stage)
        dcc_detail = self.check_smoke_dcc(text, manifest, log)
        checks = len(re.findall(r'^\[smoke\]\s+ok\s', text, re.MULTILINE))
        skips = len(re.findall(r'^\[smoke\]\s+skip\s', text, re.MULTILINE))
        detail = f'{checks} checks passed' + (f', {skips} skipped' if skips else '')
        self.check_untracked(project_dir, added)
        saved = self.check_material_save_diff(project_dir, text)
        self.drop_repository(project_dir)
        self.scratch_smoke_run(log, env, config, project, project_dir, shaders, self.run_dir / 'Smoke' / f'{SCRATCH_NAME}-{config}-None',
                               'None', root)
        textures = self.scratch_texture_detail(text)
        owner = self.owner_restart(log, env, config, project, project_dir, shaders, root)
        # M9c: the DCC AssetTool steps (V2, V3) run on this copy next, and the step after them deletes it.
        if self.selected(self.DCC_WITHOUT_BLENDER_STEP) or self.selected(self.DCC_DETERMINISM_STEP):
            self.dcc_copy = (project_dir, project, project_dir / DCC_STAGE, manifest, env)
        else:
            remove_tree(root)
        stage = self.expected_backend()[1]
        return (detail + f', the material reloaded, the inspector\'s material edit saved ({saved}), the shader programs rebuilt and '
                f'{added}\'s meta created through Git, then without .git through None; {textures}; {owner}; {dcc_detail} ({stage_detail})'
                + (f'; build {retries}' if retries else '') + (f'; {stage}' if stage else '') + f'; output in {output}')

    # The DCC AssetTool steps on the scratch copy the smoke step leaves (M9c V2, V3), and the step that deletes it after them.
    DCC_WITHOUT_BLENDER_STEP = f'assets without Blender on the scratch copy ({SCRATCH_CONFIG})'
    DCC_DETERMINISM_STEP = f'assets build --determinism-check of a .blend ({SCRATCH_CONFIG})'

    def scratch_texture_detail(self, text):
        """The scratch run's texture and model edits (SCRATCH_TEXTURE_CHECKS, SCRATCH_MODEL_CHECKS) as the step's detail: the texture
        reload's versions and frames, the leak edits' open requests and residency, the budget pressure's evicted textures, the
        model reload's mesh versions and frames, and M9b decision 14's figures (check_scratch_geometry)."""
        reload_line, leak, budget = (pattern.search(text) for _, pattern in self.SCRATCH_TEXTURE_CHECKS)
        model = dict(self.SCRATCH_MODEL_CHECKS)['the model reload'].search(text)
        geometry = self.check_scratch_geometry(text)
        return (f'a texture reloaded (version {reload_line.group(1)} -> {reload_line.group(2)} after {reload_line.group(3)} frames), 10 '
                f'texture edits with {leak.group(1)} open requests and {leak.group(2)} published textures before and after, {budget.group(1)} '
                f'textures evicted under a lowered budget and loaded again; Duck\'s mesh reloaded (version {model.group(1)} -> {model.group(2)} '
                f'after {model.group(3)} frames: translated, imported, replaced and given a BLAS once more), {geometry}')

    def check_scratch_geometry(self, text):
        """M9b decision 14's figures on the scratch run's output Text (piece GP, sub-piece L), beyond what SCRATCH_MODEL_CHECKS'
        lines hold: both halves name SCRATCH_GEOMETRY_MODEL's mesh's charge as MESH_GOLDEN gives it (golden_geometry_bytes, in
        MiB to one place); the LRU's budget is one byte below the pool's charge; and the mesh written again after the LRU's release
        reads back as MESH_GOLDEN's line for its model (SCRATCH_GEOMETRY_CONTENTS_LINE). Returns a detail text, or raises
        StepFailed."""
        checks = dict(self.SCRATCH_MODEL_CHECKS)
        kept, budget = checks['the geometry kept'].search(text), checks['the geometry budget'].search(text)
        if not kept or not budget:
            raise StepFailed('no "[smoke] ok geometry kept:" and "[smoke] ok geometry budget:" lines (M9b decision 14)')
        expected = f'{self.golden_geometry_bytes(self.SCRATCH_GEOMETRY_MODEL) / (1024 * 1024):.1f}'
        charge, limit = int(budget.group(3)), int(budget.group(4))
        wrong = [f'{what} {mib} MiB, not {expected} ({MESH_GOLDEN}\'s {self.SCRATCH_GEOMETRY_MODEL})'
                 for what, mib in (('kept', kept.group(1)), ('released by the LRU', budget.group(1))) if mib != expected]
        if limit + 1 != charge:
            wrong.append(f'the LRU\'s budget {limit} bytes, not one below the pool\'s charge {charge}')
        contents = self.SCRATCH_GEOMETRY_CONTENTS_LINE.search(text)
        models, _ = self.mesh_golden()
        if not contents or contents.group(1) != self.SCRATCH_GEOMETRY_MODEL:
            wrong.append(f'no "[smoke] geometry budget contents: {self.SCRATCH_GEOMETRY_MODEL} ..." line')
        elif tuple(contents.group(i) for i in range(2, 7)) != models.get(self.SCRATCH_GEOMETRY_MODEL):
            wrong.append(f'{self.SCRATCH_GEOMETRY_MODEL}\'s mesh read back after its LRU release differs from {MESH_GOLDEN}')
        if wrong:
            raise StepFailed('geometry budget pressure (M9b decision 14): ' + '; '.join(wrong) + f' (the copy is kept: {self.scratch_root})')
        return (f'Sponza\'s {expected} MiB of geometry kept after 600 undrawn Updates and re-used with no upload, then released by the LRU '
                f'under a budget one byte below the pool\'s {charge} bytes, nothing else, and written again equal to {MESH_GOLDEN}')

    def owner_restart(self, log, env, config, project, project_dir, shaders, root):
        """M8 decision 25's evidence (piece V8): the scratch copy started twice as its owner - the editor with -Editor:SmokeTestEdits=1
        on the copy, its asset writer, and -Editor:SmokeTestOwnerRestart=1, which runs no step and closes through its window once
        the asset manager is idle (EditorSmokeTest.h; decision 6's exit order: the BuildState appends, the exit snapshot) - the
        second after the first closed. Each exits with 0 after its "owner restart: ... closing through its window (WM_CLOSE)"
        line. The copy's earlier runs (owners too, which quit through RequestQuit) left a BuildState entry for every step, so
        start 1 would have nothing to append: its BuildState.log (BUILD_STATE_LOG) is deleted first, which costs key
        recomputation and DDC lookups, never a rebuild (BuildState.h). Start 1 then builds nothing and finds every step it
        serves in the DDC once - the template's materials, data and textures, its glTF models' Model and Mesh steps
        (TEMPLATE_MODEL_STEPS, since M9a's switch) and the engine's fonts (template_builds, ENGINE_FONTS), every one of them
        requested, so exactly that many DDC hits: with the log gone, a step's first decision is a worker's DDC hit, and the
        DDC hits count requested steps only - and appends an entry for each of them and for each step
        built only as their upstream (TEMPLATE_UPSTREAM_STEPS, found in the DDC by the step that needs it and counted in no step
        counter): at least that many appends, since an upstream needed by a step planned after one of the run's registry commits
        runs anew rather than ride a run planned before it (f69b95f0; BuildService.cpp's AppendState) - and its close through the
        window leaves the log there. A state hit in start 1 is a second serving, on the main thread, of an entry start 1
        appended itself: a step planned before one of the run's registry commits (the initial scan's, for a file an earlier run
        changed) and committed after it is decided as of its plan (M9a's oldest-plan rule, BuildService.cpp's MarkCommitted,
        fb417c72), so its next Ensure plans it again and finds that entry current - an engine font, which loads while the scan
        runs, in about one start of three. A hit on an entry start 1 did not append (state that survived the deletion) leaves a
        served step without its DDC hit, and the count is exact, so no DDC hit of a step outside it stands in for the missing
        one (a step the template loads beyond the count fails it as well: it joins the count, derived from the template's
        sources, never recorded from a run); an upstream's surviving entry, which its dependent's worker finds current without
        a counter, leaves its append out (short of the count unless another upstream ran anew in that start); and a worker's
        state hit fails. This holds while no step the template loads is also another's upstream (its own first Ensure could
        find the entry an upstream build of it appended, and a need planned after a registry commit could run it anew: one DDC
        hit more, AppendState's known limit): Demo's model materials are only its documents' bases, never loaded themselves,
        and its Model and Mesh steps read only their record's Translate step (GetIntermediate, itself never requested) and the
        registry (the Model builder's GetSubAssetRemap; its AddReference is no input), so none of them is another step's
        upstream either. The second start's builds
        line shows the warm fast path over those entries: 0 run, 0 images decoded, 0 appends, and a state hit for each of
        those steps, every one of them on the main thread (P8's fast path, not a worker's source read), its TEMPLATE_TEXTURES
        textures among them. M9a (piece V9): neither start translates or imports a scene ("0 translated, 0 imports"): start 1
        finds its Model and Mesh steps' values in the DDC, start 2 serves them from start 1's entries. Returns a detail text,
        or raises StepFailed (the copy is kept)."""
        exe = BINARIES / f'Editor-{config}-Default.exe'
        textures = TEMPLATE_TEXTURES.get(SCRATCH_TEMPLATE, 0)
        served = self.template_builds(SCRATCH_TEMPLATE, played=False) + ENGINE_FONTS   # neither start plays
        upstreams = TEMPLATE_UPSTREAM_STEPS.get(SCRATCH_TEMPLATE, 0)
        state_log = project_dir / BUILD_STATE_LOG
        if not state_log.is_file():
            raise StepFailed(f'no {state_log} after the copy\'s owner runs: they appended no BuildState entry (the copy is kept: {root})')
        state_log.unlink()
        counts = []
        for start in (1, 2):
            output = self.run_dir / 'Smoke' / f'{SCRATCH_NAME}-{config}-owner-{start}'
            since = Path(log).stat().st_size if Path(log).exists() else 0
            code, seconds = self.run_host([exe, f'-Project={project}', '-Editor:SmokeTest=1', '-Editor:SmokeTestEdits=1',
                                           '-Editor:SmokeTestOwnerRestart=1', f'-Editor:SmokeTestDir={output}', f'-Render:ShaderRoot={shaders}',
                                           *self.window_arguments],
                                          log, f'owner start {start}', cwd=project_dir, env=env, timeout=SMOKE_TIMEOUT,
                                          startupinfo=engine_startup())
            self.timings.append((f'owner start {start} of the scratch copy of {SCRATCH_TEMPLATE} ({config}), closed through its window',
                                 f'{seconds:.1f} s'))
            text = Path(log).read_bytes()[since:].decode('utf-8', errors='replace')
            if code != 0:
                failures = re.findall(r'^\[smoke\]\s+FAIL\s+(.*)$', text, re.MULTILINE)
                raise StepFailed(f'owner start {start}: ' + ended(code, log, since) + (': ' + '; '.join(f.strip() for f in failures[:3])
                                                                                     if failures else '') + f' (the copy is kept: {root})')
            if not self.OWNER_RESTART_LINE.search(text):
                raise StepFailed(f'owner start {start}: no "[smoke] ok owner restart: ... closing through its window (WM_CLOSE)" line: it did not '
                                 f'close through its window (the copy is kept: {root})')
            self.check_module(text, log, SCRATCH_NAME)
            self.check_sync_loads(SCRATCH_TEMPLATE, launcher=False)
            self.check_no_mig002(text, log)
            counts.append(self.build_counts(text, log))
            # M9a (decision 44; piece V9): neither start translates or imports a scene - start 1 finds its Model and Mesh steps'
            # values in the DDC (the Translate steps they read are upstreams found there too), start 2 serves them from the
            # state start 1 appended (P9's main-thread fast path).
            translated, imports = self.translate_counts(text, log)
            if translated or imports:
                raise StepFailed(f'owner start {start}: {translated} translated, {imports} imports, not 0 and 0: a step of the copy\'s models ran '
                                 f'Translate or Assimp again (the copy is kept: {root})')
            if start == 1:
                run_count, ddc_hits, state_hits, appends, main_thread, decoded = counts[0]
                if (run_count or decoded or ddc_hits != served or main_thread != state_hits or appends < served + upstreams
                        or not state_log.is_file()):
                    raise StepFailed(f'owner start 1 without a BuildState.log: {run_count} run, {ddc_hits} DDC hits, {state_hits} state hits '
                                     f'({main_thread} on the main thread), {appends} state appends, {decoded} images decoded, {state_log.name} '
                                     + ('written again' if state_log.is_file() else 'not written') + f': not 0 run, 0 decoded, exactly {served} '
                                     f'DDC hits (the template\'s materials, data, textures, models and meshes and the engine\'s fonts, each '
                                     f'served from the DDC once) and at least {served + upstreams} appends (those and the {upstreams} steps built only as their upstreams) left '
                                     f'in its log by the close through its window, and state hits only on the main thread, each a second serving of '
                                     f'an entry it appended (M8 decision 25; the copy is kept: {root})')
        # Every step start 1 appended is a state hit on the main thread: SCRATCH_TEMPLATE's importers (materials, textures, raw
        # fonts) all take P8's fast path, so one step on a worker - a texture whose stamp did not match, say - fails, however many
        # of the non-texture steps fill the count. Nothing to append either: every entry start 1 wrote carries its stamp.
        run_count, ddc_hits, state_hits, appends, main_thread, decoded = counts[1]
        if run_count or decoded or appends or state_hits < served or main_thread != state_hits:
            raise StepFailed(f'owner start 2 after start 1 closed: {run_count} run, {ddc_hits} DDC hits, {state_hits} state hits ({main_thread} on the '
                             f'main thread), {appends} state appends, {decoded} images decoded: not 0 run, 0 decoded, 0 appends and at least '
                             f'{served} state hits, every one on the main thread (the warm fast path for its {textures} textures among them, M8 '
                             f'decision 25; the copy is kept: {root})')
        return (f'owner restart: start 1 without a BuildState.log closed through its window ({counts[0][0]} run, {counts[0][1]} DDC hits, '
                f'{counts[0][2]} state hits on entries it appended, {counts[0][3]} state appends), start 2: 0 run, {state_hits} state hits ({main_thread} on the main thread), 0 images decoded; '
                f'0 translated and 0 imports in both')

    def smoke_scratch_data(self, log, config):
        """The smoke steps that edit DATA_SMOKE_TEMPLATE's data (M6 verification V19, V20, V22; decision 26), on scratch
        copies of Blank made as smoke_scratch makes Demo's, through Git and then through None, each on a fresh copy (the
        Git run saves the scene, and a copy is a project with its repository): besides every scratch run's file edits
        (SCRATCH_EDIT_CHECKS, the PNG's meta through the provider), the inspector's unsaved edit of the scene shows in its
        payload as a transient build, survives a module reload, is undone, then redone and saved canonically through the
        copy's provider (DATA_SCRATCH_CHECKS); Play, Stop, Play leaves every slot as it was; and at exit only the edit
        world's set holds the scene, whose payloads the exit barrier releases with none leaked (DATA_SMOKE_CHECKS). A copy
        is deleted when its run passes, and kept for a look when it fails."""
        env = self.env_for(log)
        self.note_untracked_ddc_run(DATA_SMOKE_TEMPLATE)   # the copies' runs build into the shared DDC
        details = []
        for provider in ('Git', 'None'):
            project_dir, project, shaders, retries = self.scratch_copy(log, env, config, DATA_SMOKE_TEMPLATE)
            if provider == 'None':
                self.drop_repository(project_dir)
            output = self.run_dir / 'Smoke' / f'{SCRATCH_NAME}-{DATA_SMOKE_TEMPLATE}-{config}-{provider}'
            text, added = self.scratch_smoke_run(log, env, config, project, project_dir, shaders, output, provider, self.scratch_root,
                                                 DATA_SMOKE_TEMPLATE)
            saved = ''
            if provider == 'Git':
                self.check_untracked(project_dir, added)
                saved = f'; {self.check_material_save_diff(project_dir, text)}'
            checks = len(re.findall(r'^\[smoke\]\s+ok\s', text, re.MULTILINE))
            skips = len(re.findall(r'^\[smoke\]\s+skip\s', text, re.MULTILINE))
            details.append(f'{provider}: {checks} checks passed' + (f', {skips} skipped' if skips else '')
                           + (f' (build {retries})' if retries else '') + saved)
            remove_tree(self.scratch_root)
        stage = self.expected_backend()[1]
        return ('; '.join(details) + '; each on a fresh copy: the unsaved edit across a module reload, Undo, Redo and Save, '
                'Play-Stop-Play and the exit checked' + (f'; {stage}' if stage else '')
                + f'; output in {self.run_dir / "Smoke"}')

    # ---- M9c: external tools and DCC sources (piece V) ----

    def check_tools_line(self, text, log, what):
        """M9c [15], [72] (decision 14): a run of a template never locates Blender, as no file of its mounts is a `.blend`. Text is
        one host run's output, whose asset stage logs its tools' counters once at its teardown (TOOLS_LINE, CAssetStage): that
        line, once, with located 0 and started 0. Returns a detail text, or raises StepFailed."""
        lines = list(TOOLS_LINE.finditer(text))
        if len(lines) != 1:
            raise StepFailed(f'{len(lines)} "[assets] tools: located <n> started <n> exports <n> retries <n> kills <n>" line(s), not 1: the asset '
                             f'stage of {what} did not count its tools at its teardown (log: {log})')
        located, started = int(lines[0].group(1)), int(lines[0].group(2))
        if located or started:
            raise StepFailed(f'{lines[0].group(0).strip()}: {what} located or started an external tool, though none of its files is a .blend '
                             f'(M9c [15]; log: {log})')
        return 'tools: located 0 started 0'

    @staticmethod
    def check_tools_json(summary, what):
        """The same for an AssetTool JSON summary of a template (M9c decision 41's "tools" counters, AddToolCounters): located 0
        and started 0, or StepFailed."""
        tools = summary.get('tools') if isinstance(summary, dict) else None
        if not isinstance(tools, dict) or tools.get('located') != 0 or tools.get('started') != 0:
            raise StepFailed(f'{what}: its JSON summary\'s "tools" are {json.dumps(tools)}, not located 0 and started 0 (M9c [15]: a template '
                             f'has no .blend, so nothing may locate or start Blender)')

    def assets_json_codes(self, log, command, codes, env=None):
        """assets_json with any of Codes accepted and Env (a step's own: a private DDC) instead of a new one: (exit code, the
        JSON objects of its standard output)."""
        output = Path(log).with_suffix('.stdout')
        code, _ = run(command, log, cwd=ROOT, env=env or self.env_for(log), timeout=BUILD_TIMEOUT, stdout=output)
        text = output.read_bytes().decode('utf-8', errors='replace')
        if code not in codes:
            raise StepFailed(('timed out; ' if code is None else f'exit code {code}, not {" or ".join(map(str, codes))}; ')
                             + '; '.join(tail(log, lines=3) + text.splitlines()[:2]) + f' (log: {log})')
        objects = []
        for line in text.splitlines():
            try:
                value = json.loads(line)
            except ValueError as error:
                raise StepFailed(f'standard output has a line that is no JSON: {line[:80]!r} ({error})')
            objects.append(value)
        return code, objects

    def blender_status(self, log, project, env):
        """What `FRT.bat assets status --json` over Project says of Blender (its "tools" line's entry: name, exe, version,
        available, reason; decision 41), which locates and never starts it. Status always lists Blender, available or not with
        its reason (PrintToolsSection), so an answer without a "tools" line or without Blender in it is a broken status, never
        "no Blender here": StepFailed, so a failing AssetTool cannot turn the .blend steps into a skip. Env: the one FRT.bat new
        registered the copy's engine in (another user-data directory would send FRT.bat to another engine's checkout)."""
        _, lines = self.assets_json_codes(log, [FRT, 'assets', f'-Project={project}', 'status', '--json'], (0, 1), env=env)
        tools = next((o.get('tools') for o in lines if o.get('kind') == 'tools'), None)
        blender = next((tool for tool in tools if isinstance(tool, dict) and tool.get('name') == 'Blender'), None) if isinstance(tools, list) else None
        if blender is None or not isinstance(blender.get('available'), bool):
            raise StepFailed(f'assets status --json lists no Blender with its availability (its tools line: {json.dumps(tools)[:160]}; '
                             f'{len(lines)} JSON line(s)): a broken status, not a machine without Blender (log: {log})')
        return blender

    @staticmethod
    def steam_state(exe):
        """(StateFlags, buildid, the manifest) of the Steam app whose install folder holds Exe (its library's
        steamapps/appmanifest_*.acf naming that folder as its installdir), or None for an executable no Steam library
        installed. StateFlags 4 is "fully installed"; anything else is an update pending or running (the brief's machine
        section: Blender is started only then)."""
        path = Path(exe)
        for parent in path.parents:
            if parent.name.lower() != 'common' or parent.parent.name.lower() != 'steamapps':
                continue
            folder = path.relative_to(parent).parts[0].lower()
            for manifest in sorted(parent.parent.glob('appmanifest_*.acf')):
                text = manifest.read_text(encoding='utf-8', errors='replace')
                installdir = re.search(r'"installdir"\s+"([^"]*)"', text)
                if installdir and installdir.group(1).lower() == folder:
                    flags = re.search(r'"StateFlags"\s+"(\d+)"', text)
                    build = re.search(r'"buildid"\s+"(\d+)"', text)
                    return int(flags.group(1)) if flags else None, build.group(1) if build else '?', manifest
            return None
        return None

    def check_steam_blender(self, exe):
        """Raises StepFailed when Steam is updating the Blender at Exe (steam_state), so no step starts it meanwhile; returns a
        detail text ("Steam build <n>", or "" for a Blender no Steam library installed)."""
        state = self.steam_state(exe) if exe else None
        if state is None:
            return ''
        flags, build, manifest = state
        if flags != 4:
            raise StepFailed(f'Steam is updating Blender ({manifest.name}: StateFlags {flags}, not 4): no Blender is started meanwhile; run the '
                             f'step again once the update is done')
        return f'Steam build {build}'

    def make_blend_fixtures(self, log, exe, out, private, env):
        """Tools/Blender/Tests/make_fixtures.py in one headless Blender run (decision 54, the brief's amendment C3: DccFixtures'
        BLEND_CASES with BLEND_ARGUMENTS) writing below Out: `--background --factory-startup`, its environment the run's
        without BLENDER_*, OCIO*, PYTHON* and TMPDIR, and a private BLENDER_USER_RESOURCES and TEMP below Private (decision 19);
        never a window. Exit code 3, a save refused four times (the %TEMP% refusal), makes the files once more. Env: the step's
        (a copy is changed here). Returns (seconds, runs)."""
        dcc = dcc_fixtures()
        env = dict(env)
        for key in [key for key in env if key.upper().startswith(('BLENDER_', 'OCIO', 'PYTHON')) or key.upper() == 'TMPDIR']:
            env.pop(key)
        user, temp = private / 'BlenderUser', private / 'BlenderTemp'
        command = [str(exe), '--background', '--factory-startup', '--python', str(BLENDER_FIXTURES), '--', str(out), dcc.BLEND_CASES,
                   *dcc.BLEND_ARGUMENTS]
        for attempt in (1, 2):
            remove_tree(out)
            for folder in (out, user, temp):
                folder.mkdir(parents=True, exist_ok=True)
            env.update(BLENDER_USER_RESOURCES=str(user), TEMP=str(temp), TMP=str(temp))
            code, seconds = run(command, log, cwd=out, env=env, timeout=BLENDER_FIXTURES_TIMEOUT)
            if code == 0:
                return seconds, attempt
            if code == BLENDER_REFUSAL_EXIT and attempt == 1:
                print('[verify] make_fixtures.py: the %TEMP% refusal (a save refused four times, exit code 3): the .blend files are made once more',
                      flush=True)
                continue
            raise StepFailed(('make_fixtures.py timed out' if code is None else f'make_fixtures.py exited with {code}'
                              + (' (the %TEMP% refusal, twice)' if code == BLENDER_REFUSAL_EXIT else '')) + ': '
                             + '; '.join(tail(log, lines=3, pattern=r'make_fixtures|Error|error') if Path(log).exists() else []) + f' (log: {log})')
        raise StepFailed(f'make_fixtures.py did not finish (log: {log})')

    def dcc_stage(self, log, project_dir, project, env):
        """M9c piece V: the DCC stage of a scratch copy at Project_Dir (DCC_STAGE, emptied first): DccFixtures.py's A and B of
        Smoke.psd, Smoke.kra and Smoke.ora; then, when `assets status --json` over the copy finds Blender available,
        make_fixtures.py's .blend files below the stage's Blend/ in one run (make_blend_fixtures) - a Blender that Steam is
        updating fails the step instead (check_steam_blender raises StepFailed: no Blender is started meanwhile) - and when it
        finds none, BLENDER_SKIP_NOTICE, printed. Last dcc.json, the manifest the smoke reads (with the .blend part only when
        they were made). Env: the copy's (blender_status). Returns (the stage, the manifest, a detail text)."""
        dcc = dcc_fixtures()
        stage = project_dir / DCC_STAGE
        remove_tree(stage)
        stage.mkdir(parents=True, exist_ok=True)
        blender = self.blender_status(log, project, env)
        part = None
        if blender is None or not blender.get('available'):
            why = (blender or {}).get('reason') or 'assets status says Blender is unavailable'
            print(f'[verify] {BLENDER_SKIP_NOTICE}: {why}', flush=True)
            detail = f'{BLENDER_SKIP_NOTICE} ({why})'
        else:
            steam = self.check_steam_blender(blender.get('exe', ''))
            seconds, runs = self.make_blend_fixtures(log, blender['exe'], stage / dcc.BLEND_DIR, project_dir / 'Local' / 'Smoke', env)
            part = dcc.blender_manifest(stage, blender.get('version', ''))
            self.timings.append(('make_fixtures.py, the scratch copy\'s .blend files (one Blender run)', f'{seconds:.1f} s'
                                 + (' (the second run: the first met the %TEMP% refusal)' if runs > 1 else '')))
            detail = (f'Blender {blender.get("version") or "(its version is learnt at its first export)"} at {blender.get("exe")}' + (f' ({steam})' if steam else '')
                      + f': {", ".join(part["files"][:2])} and {part["determinism"]} made in {seconds:.1f} s')
        manifest = dcc.write_stage(stage, part)
        return stage, manifest, detail

    # The editor smoke's DCC lines (EditorSmokeTest.h's SDccSmoke; the brief's V section, steps 2-9): each file registered with
    # its importer and a meta, loaded and read back, saved as B through its application's sequence and reloaded (V1); the
    # temporary and backup names never registered (§3.5.2); the .blend's library save (V4), its restart mid-export (V5) and
    # its tool made unavailable and available again (V2); the folder cleaned up.
    DCC_REGISTERED_LINE = re.compile(r'^\[smoke\]\s+ok\s+dcc registered: (\S+) as (\S+),', re.MULTILINE)
    DCC_LOADED_LINE = re.compile(r'^\[smoke\]\s+ok\s+dcc loaded: (\S+) ', re.MULTILINE)
    DCC_RELOADED_LINE = re.compile(r'^\[smoke\]\s+ok\s+dcc reloaded: (\S+) version (\d+) -> (\d+), after (\d+) frames', re.MULTILINE)
    DCC_RESTART_LINE = re.compile(r'^\[smoke\]\s+ok\s+dcc restart: killed (\d+), started (\d+) -> (\d+), retries (\d+)', re.MULTILINE)
    DCC_SKIP_LINE = re.compile(r'^\[smoke\]\s+skip\s+dcc: the \.blend steps: Blender not found', re.MULTILINE)
    # The Unavailable step's three milestones: the records ImporterUnavailable after the Reconfigure to a missing Blender, the
    # model's new request the Failed placeholder with IMP010, and the model Ready again after the Reconfigure back.
    DCC_UNAVAILABLE_LINE = re.compile(r'^\[smoke\]\s+ok\s+dcc unavailable: after the Reconfigure to a missing Blender ', re.MULTILINE)
    DCC_UNAVAILABLE_FAILED = re.compile(r'^\[smoke\]\s+ok\s+dcc unavailable: \S+ model requested with Blender missing is the Failed placeholder',
                                        re.MULTILINE)
    DCC_AVAILABLE_LINE = re.compile(r'^\[smoke\]\s+ok\s+dcc unavailable: the model Ready again after the Reconfigure back ', re.MULTILINE)
    # The steps before the Reconfigure: the restart's line, or the library's where the restart is not run.
    DCC_LIBRARY_LINE = re.compile(r'^\[smoke\]\s+ok\s+dcc library: ', re.MULTILINE)

    @classmethod
    def check_dcc_pool(cls, text, manifest, where):
        """The distinct textures the DCC step made the GpuTextures pool claim and publish (its clean-up line, DCC_POOL_LINE),
        which the scratch run's exit line counts beside the template's: exactly the stage's texture files (Manifest's), each
        claimed and published once - the model's own PNGs are not claimed (nothing draws it) - so a texture the step's loads
        claim beyond them fails here rather than being folded into the exit line's count. Returns that count, or StepFailed
        (Where: the run, for the message)."""
        expected = len(manifest['textures'])
        pool = cls.DCC_POOL_LINE.search(text)
        if not pool or not int(pool.group(2)) - int(pool.group(1)) == int(pool.group(4)) - int(pool.group(3)) == expected:
            raise StepFailed(f'no "[smoke] ok dcc clean-up: ... claimed <a> -> <b>, published <c> -> <d> distinct textures" line with the stage\'s '
                             f'{expected} texture file(s) claimed and published ({pool.group(0).strip() if pool else "no such line"}; {where})')
        return expected

    @classmethod
    def split_dcc_expected_loads(cls, text, manifest):
        """The loads the Unavailable step fails on purpose (Blender reconfigured missing), taken out of Text, a scratch run's
        output: LOAD001 lines naming the model of Manifest's .blend part (`<model>: ...` or `<model> → <model>#<sub>: ...`) with
        IMP010 - the held model's reload and the Failed placeholder of its new request - logged after the step before the
        Reconfigure (the restart's line, or the library's) and before the model's "Ready again" line. Any other LOAD001 - of
        another asset, without IMP010, or outside that interval - stays in the text for the run's own load checks. Returns
        (the text without them, the lines taken)."""
        blender = manifest.get('blender')
        if not blender:
            return text, []
        before = list(cls.DCC_RESTART_LINE.finditer(text)) or list(cls.DCC_LIBRARY_LINE.finditer(text))
        after = cls.DCC_AVAILABLE_LINE.search(text)
        if not before or not after:
            return text, []
        start, end = before[-1].end(), after.start()
        model = re.escape(f'/Project/{DCC_CONTENT}/{blender["model"]}')
        pattern = re.compile(rf'^\[assets\] LOAD001 {model}(?::| →)[^\r\n]*\bIMP010\b[^\r\n]*\r?\n?', re.MULTILINE)
        taken = [match for match in pattern.finditer(text) if start <= match.start() < end]
        kept, last = [], 0
        for match in taken:
            kept.append(text[last:match.start()])
            last = match.end()
        kept.append(text[last:])
        return ''.join(kept), [match.group(0) for match in taken]
    DCC_POOL_LINE = re.compile(r'^\[smoke\]\s+ok\s+dcc clean-up: .*?the GpuTextures pool claimed (\d+) -> (\d+), published (\d+) -> (\d+) distinct textures',
                               re.MULTILINE)
    SCRATCH_DCC_CHECKS = (
        ('the excludes', re.compile(r'^\[smoke\]\s+ok\s+dcc excludes: ', re.MULTILINE)),
        ('the clean-up', re.compile(r'^\[smoke\]\s+ok\s+dcc clean-up: ', re.MULTILINE)),
    )
    SCRATCH_DCC_BLEND_CHECKS = (
        ('the library save (V4)', re.compile(r'^\[smoke\]\s+ok\s+dcc library: ', re.MULTILINE)),
        ('the restart mid-export (V5)', DCC_RESTART_LINE),
        ('the .blend records ImporterUnavailable after the Reconfigure to a missing Blender (V2)', DCC_UNAVAILABLE_LINE),
        ('the model requested with Blender missing the Failed placeholder with IMP010 (V2)', DCC_UNAVAILABLE_FAILED),
        ('the model Ready again after the Reconfigure back (V2)', DCC_AVAILABLE_LINE),
        ('the excludes of the .blend saves', re.compile(r'^\[smoke\]\s+ok\s+dcc excludes of the \.blend saves: ', re.MULTILINE)),
    )

    def check_smoke_dcc(self, text, manifest, log):
        """The scratch copy's DCC step in its smoke run's output Text (SCRATCH_DCC_CHECKS), against Manifest (dcc.json): every
        texture file of it - and with its .blend part Smoke.blend - registered with its importer, loaded and read back, and
        reloaded after its B save ("dcc reloaded: <file> version <a> -> <b>, after <n> frames", b > a); the excludes and the
        clean-up; with the .blend part also the library save, the excludes of the .blend saves, the restart (killed exactly 1,
        started +1, its request retried once) and each of the Unavailable step's three milestones (SCRATCH_DCC_BLEND_CHECKS), and
        without it the smoke's skip line. Returns a detail text, or raises StepFailed."""
        blender = manifest.get('blender')
        files = [(entry['file'], entry['importer']) for entry in manifest['textures']] + ([(blender['model'], 'Model.Blender')] if blender else [])
        registered = {match.group(1).rsplit('/', 1)[-1]: match.group(2) for match in self.DCC_REGISTERED_LINE.finditer(text)}
        loaded = {match.group(1).rsplit('/', 1)[-1] for match in self.DCC_LOADED_LINE.finditer(text)}
        reloaded = {match.group(1).rsplit('/', 1)[-1]: match for match in self.DCC_RELOADED_LINE.finditer(text)}
        missing = [f'{name} registered as {importer}' for name, importer in files if registered.get(name) != importer]
        missing += [f'{name} loaded and read back' for name, _ in files if name not in loaded]
        missing += [f'{name} reloaded after its B save' for name, _ in files
                    if name not in reloaded or int(reloaded[name].group(3)) <= int(reloaded[name].group(2))]
        missing += [what for what, pattern in self.SCRATCH_DCC_CHECKS + (self.SCRATCH_DCC_BLEND_CHECKS if blender else ()) if not pattern.search(text)]
        if not blender and not self.DCC_SKIP_LINE.search(text):
            missing.append('the skip line of its .blend steps ("[smoke] skip dcc: the .blend steps: Blender not found ...")')
        restart = self.DCC_RESTART_LINE.search(text) if blender else None
        if restart and (int(restart.group(1)) != 1 or int(restart.group(3)) != int(restart.group(2)) + 1 or int(restart.group(4)) != 1):
            missing.append(f'a restart that killed exactly 1 process mid-export, started 1 more and retried its request once ({restart.group(0).strip()})')
        if missing:
            raise StepFailed(f'the DCC step on the scratch copy: no check of {"; ".join(missing)} passed (log: {log}; the copy is kept: '
                             f'{self.scratch_root})')
        versions = ', '.join(f'{name} {reloaded[name].group(2)} -> {reloaded[name].group(3)} after {reloaded[name].group(4)} frames' for name, _ in files)
        return (f'DCC sources registered, loaded, saved as B and reloaded ({versions}); no record for the save sequences\' temporary names'
                + (f'; the library save, a restart mid-export ({restart.group(0).split(": ", 1)[1].strip()}) and Blender made unavailable and back'
                   if blender else f'; {BLENDER_SKIP_NOTICE}'))

    def dcc_copy_files(self, project_dir, stage, manifest, blend_files, header_only=False):
        """Copies the stage's A files into the copy's Content/DCC_CONTENT (emptied first): Manifest's texture files, and
        Blend_Files (paths below the stage's Blend/) when given, or with Header_Only a header-only Smoke.blend (BLEND_HEADER_ONLY).
        Returns the folder and the mount paths of the .blend files copied."""
        folder = project_dir / 'Content' / DCC_CONTENT
        remove_tree(folder)
        folder.mkdir(parents=True, exist_ok=True)
        for entry in manifest['textures']:
            shutil.copyfile(stage / 'A' / entry['file'], folder / entry['file'])
        blends = []
        blender = manifest.get('blender')
        for relative in blend_files:
            target = folder / relative
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(stage / blender['dir'] / relative, target)
            if relative.endswith('.blend'):
                blends.append(f'/Project/{DCC_CONTENT}/{relative}')
        if header_only:
            (folder / 'Smoke.blend').write_bytes(BLEND_HEADER_ONLY)
            blends.append(f'/Project/{DCC_CONTENT}/Smoke.blend')
        return folder, blends

    def dcc_scan(self, log, env, assets, *extra):
        """One `assets scan --json` (exit 0 or 1) of the copy, in its Env: its summary, or StepFailed."""
        _, lines = self.assets_json_codes(log, [*assets, *extra, 'scan', '--json'], (0, 1), env=env)
        summary = next((o for o in lines if o.get('verb') == 'scan'), None)
        if summary is None:
            raise StepFailed(f'scan {" ".join(extra)}: no summary in {json.dumps(lines)[:160]} (log: {log})')
        return summary

    def dcc_without_blender(self, log):
        """M9c V2 (decisions 15, 37, 38, 41; [3], [57], [68]): AssetTool on the scratch copy the smoke step left (dcc_copy) with
        the stage's A files copied in again - its Smoke.blend and SmokeLib.blend, or a header-only Smoke.blend where Blender is
        not found - their metas made (assets new-meta), and Blender forced missing ("-Tools:BlenderExe=<copy>/Local/NoBlender/
        blender.exe", which does not exist: no fallback to auto-detect): scan registers Smoke.blend ImporterUnavailable with
        IMP010 and its meta, and starts nothing (tools.started 0); status --json lists the record and Blender's reason, which
        names the missing path; validate lists IMP010 for it; build of it fails with IMP010 and builds nothing (built 0,
        translated 0); a second scan keeps the record and its meta; and a third scan without the override analyzes exactly the
        .blend files again, judged on the records (dcc_records before and after it): the .blend records ImporterUnavailable ->
        Analyzed, every other record's GUID and status unchanged (where Blender is not found it is still missing: the .blend
        records stay ImporterUnavailable). The scans' "analyzed" totals are printed, never judged: a document whose game type
        AssetTool cannot load (TYPE001: its module not built for this host) is analyzed again by any scan, a number that moves
        from scan to scan. Then the folder is removed and scanned out. Returns a detail text, or raises StepFailed."""
        if not getattr(self, 'dcc_copy', None):
            raise StepFailed('no scratch copy with its DCC stage: the scratch copy\'s smoke step did not leave one')
        project_dir, project, stage, manifest, env = self.dcc_copy
        blender = manifest.get('blender')
        folder, blends = self.dcc_copy_files(project_dir, stage, manifest, [blender['model'], blender['library']] if blender else [],
                                             header_only=not blender)
        missing_exe = project_dir / NO_BLENDER
        if missing_exe.exists():
            raise StepFailed(f'{missing_exe} exists: the forced-missing executable must not')
        override = f'-Tools:BlenderExe={missing_exe}'
        assets = [FRT, 'assets', f'-Project={project}']
        self.assets_json_codes(log, [*assets, 'new-meta', *[str(folder / Path(path).name) for path in blends], '--json'], (0,), env=env)
        model = blends[0]
        meta = folder / (Path(model).name + '.meta')
        first = self.dcc_scan(log, env, assets, override)
        if (first.get('tools') or {}).get('started') != 0:
            raise StepFailed(f'scan with Blender forced missing started a tool: {json.dumps(first.get("tools"))}')
        _, status = self.assets_json_codes(log, [*assets, override, 'status', '--json'], (0, 1), env=env)
        tool = next((t for o in status if o.get('kind') == 'tools' for t in o.get('tools') or [] if t.get('name') == 'Blender'), None)
        named = str(missing_exe).lower().replace('\\', '/') in str((tool or {}).get('reason', '')).lower().replace('\\', '/')
        if tool is None or tool.get('available') or not named:
            raise StepFailed(f'status with Blender forced missing: its tools line names no unavailable Blender whose reason names {missing_exe} '
                             f'(no fallback to auto-detect): {json.dumps(tool)}')
        unavailable = [o for o in status if o.get('kind') == 'importerUnavailable' and o.get('asset') == model]
        if len(unavailable) != 1 or unavailable[0].get('importer') != 'Model.Blender' or not unavailable[0].get('reason'):
            raise StepFailed(f'status with Blender forced missing does not list {model} as ImporterUnavailable (Model.Blender) with its reason: '
                             f'{json.dumps([o for o in status if o.get("kind") == "importerUnavailable"])[:200]}')
        if not meta.is_file():
            raise StepFailed(f'{model} has no meta after new-meta and the scan')
        _, validate = self.assets_json_codes(log, [*assets, override, 'validate', '--json'], (0, 1), env=env)
        imp010 = [o for o in validate if o.get('kind') == 'problem' and o.get('code') == 'IMP010' and str(o.get('subject', '')).startswith(model)]
        if not imp010:
            raise StepFailed(f'validate with Blender forced missing lists no IMP010 for {model}: '
                             f'{json.dumps([o for o in validate if o.get("kind") == "problem"])[:200]}')
        code, built = self.assets_json_codes(log, [*assets, override, 'build', model, '--json'], (0, 1), env=env)
        summary = next((o for o in built if o.get('kind') == 'summary'), {})
        failure = next((o for o in built if o.get('kind') == 'build' and o.get('asset') == model), None)
        if (code != 1 or failure is None or failure.get('result') != 'failed' or 'IMP010' not in failure.get('message', '')
                or summary.get('built') != 0 or summary.get('translated') != 0 or (summary.get('tools') or {}).get('started') != 0):
            raise StepFailed(f'build {model} with Blender forced missing: exit code {code}, {json.dumps(failure)}, summary {json.dumps(summary)[:200]}: '
                             f'not a failure with IMP010 that built nothing (built 0, translated 0, started 0)')
        second = self.dcc_scan(log, env, assets, override)
        _, status = self.assets_json_codes(log, [*assets, override, 'status', '--json'], (0, 1), env=env)
        if not any(o.get('kind') == 'importerUnavailable' and o.get('asset') == model for o in status) or not meta.is_file():
            raise StepFailed(f'a second scan with Blender forced missing dropped {model} or its meta: never dropped (decision 37)')
        # Decision 38 on the records themselves, never on the scans' "analyzed" totals (a document whose game type AssetTool
        # cannot load is analyzed again by any scan, 1 to 4 a scan here: a total moves by chance): each record's GUID and
        # status before the third scan (still forced missing) and after it (without the override). Where Blender is found the
        # .blend records left ImporterUnavailable for Analyzed (their tool came back, so they were analyzed again); where it is
        # not they stay ImporterUnavailable; every other record keeps its GUID and its status.
        before = self.dcc_records(log, env, assets, override)
        third = self.dcc_scan(log, env, assets)
        after = self.dcc_records(log, env, assets)
        wanted = 'Analyzed' if blender else 'ImporterUnavailable'
        wrong = [f'{path} {before.get(path, ("", "none"))[1]} -> {after.get(path, ("", "none"))[1]}' for path in blends
                 if before.get(path, ('', ''))[1] != 'ImporterUnavailable' or after.get(path, ('', ''))[1] != wanted
                 or before[path][0] != after[path][0]]
        others = [f'{path} {before[path]} -> {after.get(path)}' for path in sorted(before)
                  if path not in blends and before[path] != after.get(path)]
        others += [f'{path} new' for path in sorted(after) if path not in before]
        if wrong or others:
            raise StepFailed(f'a scan without the override: ' + '; '.join(filter(None, (
                f'the .blend record(s) not ImporterUnavailable -> {wanted} with their GUIDs ({", ".join(wrong)})' if wrong else '',
                f'{len(others)} other record(s) changed, e.g. {others[0]}' if others else '')))
                + ' (decision 38: the tool\'s return analyzes exactly its importer\'s files again' + ('' if blender else '; Blender is not found here '
                'either: nothing changes') + f'; scans analyzed {second.get("analyzed")} then {third.get("analyzed")})')
        remove_tree(folder)
        self.dcc_scan(log, env, assets)
        return (f'{model} registered ImporterUnavailable with IMP010 and its meta (started 0), listed by status with the reason naming '
                f'{NO_BLENDER.as_posix()}, IMP010 in validate, its build failed with IMP010 (built 0, translated 0), kept by a second scan; a '
                f'scan without the override: {len(blends)} .blend record(s) ImporterUnavailable -> {wanted}, the {len(before) - len(blends)} other '
                f'record(s) unchanged (scans analyzed {second.get("analyzed")} then {third.get("analyzed")} file(s))'
                + ('' if blender else f' ({BLENDER_SKIP_NOTICE})'))

    def dcc_records(self, log, env, assets, *extra):
        """`assets dump registry --mount=Project --json` of the copy, with Extra's settings (its own initial scan runs with them):
        each record's mount path -> (GUID, import status), or StepFailed when it lists none."""
        _, lines = self.assets_json_codes(log, [*assets, *extra, 'dump', 'registry', '--mount=Project', '--json'], (0, 1), env=env)
        records = {o['path']: (o.get('guid', ''), o.get('status', '')) for o in lines if o.get('kind') == 'record' and o.get('path')}
        if not records:
            raise StepFailed(f'dump registry --mount=Project {" ".join(extra)}: no record (log: {log})')
        return records

    def dcc_determinism(self, log):
        """M9c V3 (decision 24; [57], [58]; XW's note to V): on the scratch copy the smoke step left, with a private DDC
        (FRT_DDC_DIR below the copy, so a verdict never lands in the machine's ToolVerdicts.txt) and Smoke.blend, SmokeLib.blend
        and Determinism.blend copied in, one AssetTool run: `assets build --determinism-check` of Smoke.blend OR Determinism.blend.
        Its pending-label resolution exports each of the three .blend records once first (the fresh DDC holds no label of them),
        so each checked model's first build runs on a process that has exported (no warm-up) and its second in a fresh one: the
        tools' exports are those 3 and 2 a checked file, so the counts are each file's - Determinism.blend's exactly 2 - only
        when the total is 3 + 2 + 2 (a warm-up anywhere would make it 8), and started is 1 + 1 a checked file (at least 2, the
        second builds in fresh processes; `-Tools:BlenderProcesses=1` pins the one process these counts are for). Then exactly
        one of two outcomes: differed 0, exit 0, no failure and no line in the private DDC's ToolVerdicts.txt; or differed >= 1,
        exit 1, failures that are the check's alone (each of a checked file, none naming another code than BUILD002, as many as
        the summary's "failed", one naming the Translate step) and exactly one verdict line, `Blender <version>` with the version
        status reports for the identity used. Anything else fails, and the detail says which outcome happened. Without Blender:
        BLENDER_SKIP_NOTICE. Returns a detail text, or raises StepFailed."""
        if not getattr(self, 'dcc_copy', None):
            raise StepFailed('no scratch copy with its DCC stage: the scratch copy\'s smoke step did not leave one')
        project_dir, project, stage, manifest, copy_env = self.dcc_copy
        blender = manifest.get('blender')
        if not blender:
            print(f'[verify] {BLENDER_SKIP_NOTICE}', flush=True)
            return BLENDER_SKIP_NOTICE
        found = self.blender_status(log, project, copy_env) or {}
        steam = self.check_steam_blender(found.get('exe', ''))
        companions = [path.relative_to(stage / blender['dir']).as_posix() for folder in ('textures', 'caches')
                      for path in sorted((stage / blender['dir'] / folder).glob('*')) if path.is_file()]
        folder, blends = self.dcc_copy_files(project_dir, stage, manifest, [blender['model'], blender['library'], blender['determinism'], *companions])
        ddc = project_dir / 'Local' / 'DdcDeterminism'
        remove_tree(ddc)
        ddc.mkdir(parents=True, exist_ok=True)
        env = dict(copy_env, FRT_DDC_DIR=str(ddc))
        model, determinism = (f'/Project/{DCC_CONTENT}/{name}' for name in (blender['model'], blender['determinism']))
        start = time.monotonic()
        # One Blender process (Engine.ini's default, pinned: a project's or the user data's [Tools] BlenderProcesses=2 would run
        # the pending-label exports on two and make started 4): the counts below hold for one.
        code, lines = self.assets_json_codes(log, [FRT, 'assets', f'-Project={project}', '-Tools:BlenderProcesses=1', 'build', '--determinism-check',
                                                   f'{model} OR {determinism}', '--json'], (0, 1), env=env)
        self.timings.append(('assets build --determinism-check of Smoke.blend and Determinism.blend (private DDC)', f'{time.monotonic() - start:.1f} s'))
        summary = next((o for o in lines if o.get('kind') == 'summary'), None)
        if summary is None:
            raise StepFailed(f'no summary: {json.dumps(lines)[:200]} (log: {log})')
        tools = summary.get('tools') or {}
        pending, files = len(blends), 2
        exports, started, checked, differed = tools.get('exports'), tools.get('started'), summary.get('checked') or 0, summary.get('differed') or 0
        counts = f'checked {checked}, differed {differed}, exports {exports}, started {started}, exit code {code}'
        if exports != pending + 2 * files or started != 1 + files or checked < files:
            raise StepFailed(f'{counts}: not exports {pending + 2 * files} ({pending} pending .blend files exported once each, then 2 a checked '
                             f'file: {blender["determinism"]} 2, its first build after an export and its second in a fresh process), started '
                             f'{1 + files} and at least {files} steps checked (log: {log})')
        verdicts_file = ddc / 'ToolVerdicts.txt'
        verdicts = [line for line in (verdicts_file.read_text(encoding='utf-8').splitlines() if verdicts_file.exists() else []) if line.strip()]
        failures = [o for o in lines if o.get('kind') == 'build' and o.get('result', '').startswith('failed')]
        # The nondeterministic outcome's failures are the check's alone: each of a checked file (or its sub-assets), none naming
        # another code than BUILD002 (an export's BUILD001, a missing tool's IMP010: an unrelated failure is never taken for a
        # verdict), at least one naming BUILD002 and the Translate step, and as many as the summary counts.
        checked_files = (model, determinism)
        unrelated = [o for o in failures if not str(o.get('asset', '')).startswith(checked_files)
                     or set(DIAGNOSTIC_CODE.findall(o.get('message', ''))) - {'BUILD002'}]
        # The verdict names the identity the build used: "Blender <version>" (MakeToolVerdict), the version status learnt at the
        # exports (the private DDC's identity cache); a version status does not know (never seen here) leaves the prefix alone.
        version = (self.blender_status(log, project, env) or {}).get('version', '') if verdicts else ''
        verdict = f'Blender {version}' if version else None
        if differed == 0 and code == 0 and not verdicts and not failures:
            outcome = 'deterministic (differed 0, exit 0, no verdict in the private ToolVerdicts.txt)'
        elif (differed >= 1 and code == 1 and len(verdicts) == 1 and (verdicts[0] == verdict if verdict else verdicts[0].startswith('Blender '))
              and failures and not unrelated and summary.get('failed', len(failures)) == len(failures)
              and any('BUILD002' in o.get('message', '') and 'Translate' in o.get('message', '') for o in failures)):
            outcome = f'not deterministic (differed {differed}, exit 1, BUILD002 on the Translate step, the verdict "{verdicts[0]}")'
        else:
            raise StepFailed(f'{counts}, {len(verdicts)} verdict line(s) {verdicts[:2]}' + (f' (the identity\'s: "{verdict}")' if verdict else '')
                             + f', failures {json.dumps(failures)[:200]}' + (f', {len(unrelated)} of them not the check\'s' if unrelated else '')
                             + ': neither outcome (deterministic: differed 0, exit 0, no verdict; or differed >= 1, exit 1, only BUILD002 '
                             f'failures of the checked files, one naming the Translate step, and one "Blender <identity>" verdict) (log: {log})')
        remove_tree(folder)
        remove_tree(ddc)
        return (f'{counts}: {blender["determinism"]} 2 exports, its second build in a fresh process; the outcome: {outcome}'
                + (f'; {steam}' if steam else ''))

    def dcc_remove_copy(self, log):
        """The scratch copy the smoke step kept for the DCC AssetTool steps, deleted once they ran."""
        self.dcc_copy = None
        remove_tree(self.scratch_root)
        return f'{self.scratch_root} deleted'

    def dcc_package(self, log):
        """M9c decision 42 ([49], [73]): a scratch copy of DATA_SMOKE_TEMPLATE with Smoke.psd, Smoke.kra and, where Blender is
        found, Smoke.blend and SmokeLib.blend (with the model's own PNGs) copied in, and a rule of the copy's Config/Assets.yml
        marking SmokeLib.blend `Cook: EditorOnly`; a cook (assets cook --json) and FRT.bat package: the package holds none of the
        cooked DCC sources (Smoke.psd, Smoke.kra, Smoke.blend: CookedSources.txt names them, so the packager drops them); the
        cook report lists those three cooked, nothing of SmokeLib.blend, and Smoke.blend's "toolVersion" (XW's CookReport.json
        field). SmokeLib.blend, not cooked, is copied raw by today's packager like any uncooked file of a mount: decision 42's
        known limit until M12 stops raw copies, which the detail names (the step's summary in the brief says "none of the four
        source files"; its decision says the raw copy stays). Its seconds are reported apart. Without Blender: the .psd and the
        .kra alone, and BLENDER_SKIP_NOTICE. Returns a detail text, or raises StepFailed."""
        # The copy's cook builds into the shared DDC under Blank's own build keys (no key depends on where the template lies),
        # as a package's cook does: a DDC still "empty" for it becomes unknown for the next tracked Blank run (under --steps).
        self.note_untracked_ddc_run(DATA_SMOKE_TEMPLATE)
        root = self.scratch_root.parent / (self.scratch_root.name + 'p')
        remove_tree(root)
        root.mkdir(parents=True, exist_ok=True)
        start = time.monotonic()
        env = self.env_for(log)
        name = 'DccPackage'
        project_dir, project = root / name, root / name / f'{name}.frtproject'
        code, _ = run([FRT, 'new', f'--name={name}', f'--template={DATA_SMOKE_TEMPLATE}', f'--location={root}'], log, cwd=ROOT, env=env,
                      timeout=GENERATE_TIMEOUT)
        if code != 0 or not project.exists():
            raise StepFailed(f'FRT.bat new of {DATA_SMOKE_TEMPLATE}: exit code {code} (log: {log})')
        self.build(log, f'--project={project}', '--config=Development', env=env)
        stage, manifest, stage_detail = self.dcc_stage(log, project_dir, project, env)
        blender = manifest.get('blender')
        manifest = dict(manifest, textures=[entry for entry in manifest['textures'] if entry['file'] in ('Smoke.psd', 'Smoke.kra')])
        folder, blends = self.dcc_copy_files(project_dir, stage, manifest, list(blender['files']) if blender else [])
        library = f'/Project/{DCC_CONTENT}/{blender["library"]}' if blender else None
        if library:
            rules = project_dir / 'Config' / 'Assets.yml'
            rules.write_text(rules.read_text(encoding='utf-8').rstrip('\n') + f'\nRules:\n  - {{ Match: "{library}", Cook: EditorOnly }}\n',
                             encoding='utf-8', newline='\n')
        # Their metas first, as a project commits them (a cook refuses a file with none: META001).
        self.assets_json_codes(log, [FRT, 'assets', f'-Project={project}', 'fix', '--json'], (0, 1), env=env)
        _, cooked = self.assets_json_codes(log, [FRT, 'assets', f'-Project={project}', 'cook', '--json'], (0,), env=env)
        cook = next((o for o in cooked if o.get('kind') == 'cook'), None)
        if cook is None or not cook.get('succeeded'):
            raise StepFailed(f'the cook of the copy: {json.dumps(cook or cooked[:2])[:200]} (log: {log})')
        output = self.package_root / name
        code, _ = run([FRT, 'package', f'--project={project}', f'--output={output}'], log, cwd=ROOT, env=env, timeout=PACKAGE_TIMEOUT)
        if code != 0:
            raise StepFailed('FRT.bat package of the copy: ' + ('; '.join(tail(log, lines=3, pattern=r'\berror\b|failed|cannot')) or f'exit code {code}'))
        sources = [entry['file'] for entry in manifest['textures']] + ([blender['model']] if blender else [])
        files = [path for path in output.rglob('*') if path.is_file()]
        shipped = sorted(str(path.relative_to(output)) for path in files if path.name in sources)
        if shipped:
            raise StepFailed(f'{len(shipped)} cooked DCC source file(s) in the package, e.g. {shipped[0]}: a cooked source never ships raw')
        library_raw = sorted(str(path.relative_to(output)) for path in files if blender and path.name == blender['library'])
        report_file = project_dir / 'Local' / 'Cooked' / cook.get('target', 'Win64-D3D12') / 'Metadata' / 'CookReport.json'
        try:
            report = json.loads(report_file.read_text(encoding='utf-8'))
        except (OSError, ValueError) as error:
            raise StepFailed(f'the cook\'s report {report_file} cannot be read: {error}') from None
        listed = {asset.get('path'): asset for asset in report.get('assetList', [])}
        expected = [f'/Project/{DCC_CONTENT}/{entry["file"]}' for entry in manifest['textures']] + ([f'/Project/{DCC_CONTENT}/{blender["model"]}'] if blender else [])
        absent = [path for path in expected if path not in listed]
        library_cooked = [path for path in listed if library and path.split('#')[0] == library]
        tool_version = listed.get(expected[-1], {}).get('toolVersion') if blender else None
        if absent or library_cooked or (blender and not tool_version):
            raise StepFailed(f'{report_file.name}: ' + '; '.join(filter(None, (
                f'{", ".join(absent)} not cooked' if absent else '',
                f'{library_cooked[0]} cooked, though its rule says Cook: EditorOnly' if library_cooked else '',
                f'no "toolVersion" for {expected[-1]}' if blender and not tool_version else ''))))
        seconds = time.monotonic() - start
        self.timings.append(('package of a scratch copy of Blank with DCC sources (new, build, stage, cook, package)', f'{seconds:.1f} s'))
        remove_tree(root)
        remove_tree(output)
        return (f'{", ".join(Path(path).name for path in expected)} cooked, none of those {len(sources)} source files in the package'
                + (f', {blender["library"]} not cooked (Cook: EditorOnly) and '
                   + (f'copied raw ({library_raw[0]}: decision 42\'s known limit, until M12 stops raw copies)' if library_raw else 'not in the package')
                   + f', Smoke.blend\'s toolVersion "{tool_version}"' if blender else f'; {BLENDER_SKIP_NOTICE}')
                + f'; {stage_detail}; {seconds:.1f} s')

    def texture_contents(self, log, config, name):
        """M8 decision 46 (piece V8): the GPU's texture bytes, which Demo's gate captures cannot show (about 99% black at the
        recipe's exposure), from an empty and a warm DDC in Config: the editor's smoke test over Name in place, read-only, with
        -Editor:SmokeTestTextures=1 (its texture checks alone: the claims, the Loaded assets window's view, every published
        texture read back through CGpuTexturePool::ReadBackTight; EditorSmokeTest.h), first from a DDC of its own, new and empty
        (its shaders compile, its textures build: check_builds_from), then from that DDC warm (nothing compiles or builds).
        Each run's read-back textures equal their TEXTURE_GOLDENS lines, TEMPLATE_TEXTURES of them (check_smoke_textures), and
        since M9a (decision 47; piece V9) its read-back meshes their MESH_GOLDEN lines (check_smoke_meshes) and the pool's
        figures at its first idle and exit theirs (check_smoke_geometry, check_geometry_line); its loads fail and leak nothing,
        it appends no BuildState record. The DDC goes once both passed."""
        exe = BINARIES / f'Editor-{config}-Default.exe'
        if not exe.exists():
            raise StepFailed(f'no {exe}')
        project_dir = ROOT / 'Templates' / name
        ddc = self.run_dir / 'EmptyDdc' / f'{name}-Textures-{config}'
        remove_tree(ddc)
        ddc.mkdir(parents=True)
        details = []
        for warmth in ('empty', 'warm'):
            output = self.run_dir / 'Smoke' / f'{name}-Textures-{config}-{warmth}'
            since = Path(log).stat().st_size if Path(log).exists() else 0
            env = self.env_for(Path(log).with_name(f'{Path(log).stem}-{warmth}.log'))
            env['FRT_DDC_DIR'] = str(ddc)
            times = LineTimes()
            code, seconds = self.run_host([exe, f'-Project={project_dir / (name + ".frtproject")}', '-Editor:SmokeTest=1',
                                           '-Editor:SmokeTestTextures=1', f'-Editor:SmokeTestDir={output}', '-Assets:ReadOnly=1',
                                           *self.window_arguments],
                                          log, f'{warmth} DDC', cwd=project_dir, env=env, timeout=SMOKE_TIMEOUT, on_line=times,
                                          startupinfo=engine_startup(), poll=TIMED_POLL)
            self.timings.append((f'editor texture checks, {name} ({config}, {warmth} DDC)', f'{seconds:.1f} s'))
            text = Path(log).read_bytes()[since:].decode('utf-8', errors='replace')
            if code != 0:
                failures = re.findall(r'^\[smoke\]\s+FAIL\s+(.*)$', text, re.MULTILINE)
                raise StepFailed(f'{warmth} DDC: ' + ended(code, log, since) + (': ' + '; '.join(f.strip() for f in failures[:3])
                                                                               if failures else '') + f' (the DDC is kept: {ddc})')
            self.check_module(text, log, name)
            self.check_sync_loads(name, launcher=False)
            self.note_time_to_idle(f'editor texture checks, {name} ({config}, {warmth} DDC)', times)
            self.check_asset_stage(text, log, self.cook_target(config), 'ddc', renderer=True)
            hits, compiled = self.shader_counts(text, log)
            if (warmth == 'empty' and not compiled) or (warmth == 'warm' and (compiled or not hits)):
                raise StepFailed(f'{warmth} DDC: {compiled} shader(s) compiled, {hits} hit(s): the DDC was not {warmth} ({ddc})')
            loads = self.check_asset_loads(text, log, data=TEMPLATE_DATA.get(name), raw=ENGINE_FONTS, materials=TEMPLATE_MATERIALS.get(name),
                                           textures=TEMPLATE_TEXTURES.get(name), textures_line=True, models=TEMPLATE_MODELS.get(name),
                                           meshes=TEMPLATE_MESHES.get(name), geometry_of=(name, 0))
            textures = self.check_smoke_textures(name, text, log, contents=True)
            # M9a decision 47 (piece V9): the meshes' GPU bytes too, from the empty DDC (built on first use) and the warm one.
            meshes = self.check_smoke_meshes(name, text, log)
            geometry = self.check_smoke_geometry(name, text, log)
            self.check_read_only_builds(text, log)
            builds = self.check_builds_from(warmth, name, text, log, played=False)   # the texture checks alone: no Play
            details.append(f'{warmth} DDC: {textures}; {meshes}; {geometry}; {builds}' + ('' if details else f'; {loads}'))
        remove_tree(ddc)
        return '; '.join(details)

    # ---- captures ----

    def capture_label(self, name, kind, config, index=1):
        """The label of the captures step's take Index of Name's Kind in Config."""
        return f'{name} {kind} ({config})' + (f' #{index}' if self.record or index > 1 else '')

    def take_capture(self, config, name, exe, arguments, cwd, base, kind_arguments, label, ddc=None, extra_arguments=(),
                     shared_cache=True):
        """Runs one scripted capture of Name's game in Config into Base(.png, .pfm), checks its asset stage
        (check_asset_stage), its synchronous loads (check_sync_loads) and, as a start over the run's shared DDC (Shared
        Cache), its shader cache line (check_shader_cache); returns (the GPU's name, the log). Ddc: a DDC of the capture's
        own instead of the shared one (FRT_DDC_DIR); Extra Arguments follow the recipe's. Label names it in the timings, its
        log and host_runs. No run logs MIG002 (M8, check_no_mig002); its time to idle goes into the timings
        (note_time_to_idle) and its seconds into last_capture_seconds."""
        base.parent.mkdir(parents=True, exist_ok=True)
        for extension in ('.png', '.pfm'):
            base.with_suffix(extension).unlink(missing_ok=True)
        gpu = []

        def on_line(line, _):
            match = re.match(rb'\[renderer\] ([^|\r\n]+)', line)
            if match and not gpu:
                gpu.append(match.group(1).decode('utf-8', errors='replace').strip())

        log = self.logs / f'capture-{log_name(label)}.log'
        env = self.env_for(log)
        if ddc is not None:
            env['FRT_DDC_DIR'] = str(ddc)
        times = LineTimes(on_line)
        code, seconds = self.run_host([exe, *arguments, *CAPTURE_ARGUMENTS, *kind_arguments, *extra_arguments,
                                       f'-Automation:CapturePath={base}', *self.window_arguments],
                                      log, label, cwd=cwd, env=env, timeout=CAPTURE_TIMEOUT, on_line=times,
                                      startupinfo=engine_startup(), poll=TIMED_POLL)
        self.timings.append((f'capture {label}', f'{seconds:.1f} s'))
        self.last_capture_seconds = seconds
        if code != 0:
            raise StepFailed(ended(code, log) + ': ' +
                             '; '.join(tail(log, lines=2, pattern=r'error|fail|\[automation\]')) + f' (log: {log})')
        for extension in ('.png', '.pfm'):
            if not base.with_suffix(extension).exists():
                raise StepFailed(f'no {base.name}{extension} written (log: {log})')
        if shared_cache:
            self.check_shader_cache(config, f'capture {label}', log)
        self.read_initial_scan(f'capture {label}', log, required=config != 'Release')
        text = Path(log).read_bytes().decode('utf-8', errors='replace')
        self.note_time_to_idle(f'capture {label}', times)
        self.check_asset_stage(text, log, self.cook_target(config), 'loose' if config == 'Release' else 'ddc', renderer=True)
        self.check_sync_loads(name, launcher=True)
        self.check_no_mig002(text, log)
        if config != 'Release':
            # A scripted run in place is read-only (M7 decision 31): it appends no BuildState record. Release builds nothing.
            self.check_read_only_builds(text, log)
        return (gpu[0] if gpu else 'unknown GPU'), log

    def capture_targets(self, config):
        """(template, exe, arguments, working directory) of each game captured in Config."""
        if config == 'Release':
            for name in TEMPLATES:
                package = self.package_root / name
                exes = sorted(package.glob('*.exe'))
                yield name, (exes[0] if exes else package / f'{name}.exe'), [], package
        else:
            for name in CAPTURED_IN_PLACE:
                project_dir = ROOT / 'Templates' / name
                yield (name, BINARIES / f'Launcher-{config}-Default.exe',
                       [f'-Project={project_dir / (name + ".frtproject")}'], project_dir)

    def manifest(self, config):
        path = self.baselines / config / 'Baseline.ini'
        values = {}
        if path.exists():
            for line in path.read_text(encoding='utf-8').splitlines():
                key, equals, value = line.partition('=')
                if equals and not line.startswith(';'):
                    values[key.strip()] = value.strip()
        return values

    def write_manifest(self, directory):
        commit = (git('rev-parse', 'HEAD') or b'unknown').decode('utf-8').strip()
        dirty = ' (with uncommitted changes)' if git('status', '--porcelain', '--untracked-files=no') else ''
        lines = [
            '; The baseline captures of FRT.bat verify, recorded by FRT.bat verify --record-baselines. They are',
            '; this machine\'s: a capture depends on the GPU, its driver and the display\'s scaling.',
            '[Baseline]',
            f'Recorded={datetime.datetime.now().isoformat(timespec="seconds")}',
            f'Commit={commit}{dirty}',
            f'Gpu={self.gpu}',
        ]
        for kind, kind_arguments, _ in CAPTURE_KINDS:
            lines.append(f'Recipe.{kind}={" ".join(CAPTURE_ARGUMENTS + kind_arguments)}')
        (directory / 'Baseline.ini').write_text('\n'.join(lines) + '\n', encoding='utf-8')

    def staging(self, config):
        """Where --record-baselines records Config's baselines: beside the ones they replace, which stay as
        they are until every capture of Config recorded (store_baselines)."""
        return self.baselines / f'{config}.new'

    def store_baselines(self, config, complete):
        """Swaps the baselines recorded for Config in, Baseline.ini included, when every capture of Config
        recorded (Complete), and leaves the old ones as they are otherwise. A set of new and old captures
        under a new Baseline.ini - a raster capture recorded, the path-traced one failing - would hold
        images of two commits, perhaps of two renderers, and later runs would compare against that mix
        with nothing to tell, as the recipe would be the same."""
        staging, target = self.staging(config), self.baselines / config
        name = f'baselines ({config})'
        old = f'the old ones in {target} are kept' if target.exists() else f'{target} has none'
        if not complete or not self.gpu:
            shutil.rmtree(staging, ignore_errors=True)
            self.report(name, 'FAILED', None, f'none written, as not every capture of {config} recorded; {old}')
            return
        self.write_manifest(staging)
        previous = self.baselines / f'{config}.old'
        try:
            shutil.rmtree(previous, ignore_errors=True)
            if target.exists():
                target.rename(previous)
            try:
                staging.rename(target)
            except OSError:
                if previous.exists() and not target.exists():
                    previous.rename(target)
                raise
        except OSError as error:
            self.report(name, 'FAILED', None, f'cannot replace {target} ({error}); {old}, the new ones are in '
                                              f'{staging}')
            return
        shutil.rmtree(previous, ignore_errors=True)
        count = len(list(target.glob('*.pfm')))
        self.report(name, 'ok', None, f'{count} capture{"" if count == 1 else "s"} and Baseline.ini in {target}')

    def agree(self, a, b, exact):
        """(whether two captures agree, a detail text)."""
        relative, largest, size = compare_pfm(a.with_suffix('.pfm'), b.with_suffix('.pfm'))
        if exact:
            different = [extension for extension in ('.png', '.pfm')
                         if not same_bytes(a.with_suffix(extension), b.with_suffix(extension))]
            if not different:
                return True, f'{size}, identical'
            verb = 'differs' if len(different) == 1 else 'differ'
            return False, f'{size}, the {" and ".join(different)} {verb} (linear: rel-RMSE {relative:.2e}, ' \
                          f'max abs {largest:.3g}; {RASTER_NEEDS_QUIET_GPU})'
        return relative <= self.tolerance, f'{size}, rel-RMSE {relative:.2e} (max {self.tolerance:.0e}), ' \
                                           f'max abs {largest:.3g}'

    def capture_step(self, log, config, name, exe, arguments, cwd, kind, kind_arguments, exact):
        del log   # each capture has its own log
        if not Path(exe).exists():
            raise StepFailed(f'no {exe}')
        captures = self.run_dir / 'Captures' / config
        baseline = (self.staging(config) if self.record else self.baselines / config) / f'{name}-{kind}'
        notes = [stage for stage in (self.expected_backend()[1],) if stage]
        user_settings = Path(cwd) / 'Local' / 'UserSettings.ini'
        if config != 'Release' and user_settings.exists():
            notes.append(f'note: {user_settings} overrides the project\'s config')
        # Raster must repeat exactly: one disagreement fails. Path tracing gets more attempts.
        attempts = 1 if exact else PATH_TRACED_ATTEMPTS

        loads = []

        def take(index):
            base = captures / f'{name}-{kind}-{index}'
            label = self.capture_label(name, kind, config, index)
            # M8 (piece V8): in place, over the run's shared DDC, a warm run builds and decodes nothing (check_builds_from);
            # every run loads the template's materials and textures, in place with the pool's exit line in deterministic mode.
            warmth = self.take_ddc_warmth(name) if config != 'Release' else None
            gpu, capture_log = self.take_capture(config, name, exe, arguments, cwd, base, kind_arguments, label)
            self.note_gpu(gpu)
            text = Path(capture_log).read_bytes().decode('utf-8', errors='replace')
            # M9a (decisions 44, 52; piece V9): every capture's GpuGeometry exit line exact for a world built once - a packaged
            # Release run's too, which prints the same line - and a packaged one's with imports 0 (check_packaged_geometry: the
            # evidence that packaged Release runs no Assimp, in every packaged smoke and capture run).
            loaded = self.check_asset_loads(text, capture_log, data=TEMPLATE_PLAY_DATA.get(name), raw=ENGINE_FONTS, materials=TEMPLATE_MATERIALS.get(name),
                                            textures=TEMPLATE_TEXTURES.get(name), textures_line=config != 'Release', deterministic=True,
                                            models=TEMPLATE_MODELS.get(name), meshes=TEMPLATE_MESHES.get(name), geometry_of=(name, 0))
            if config == 'Release':
                loaded += '; ' + self.check_packaged_geometry(text, capture_log, name, renderer=True)
            builds = self.check_shared_ddc_builds(name, text, capture_log, warmth) if config != 'Release' else ''
            loads[:] = [loaded + (f'; builds {builds}' if builds else '')]
            return base

        if self.record:
            # Two recordings that agree, the first of them kept.
            taken = [take(1)]
            tried = []
            for index in range(2, attempts + 2):
                taken.append(take(index))
                for earlier in taken[:-1]:
                    ok, detail = self.agree(taken[-1], earlier, exact)
                    if ok:
                        baseline.parent.mkdir(parents=True, exist_ok=True)
                        for extension in ('.png', '.pfm'):
                            shutil.copyfile(earlier.with_suffix(extension), baseline.with_suffix(extension))
                        runs = f'runs {earlier.name[-1]} and {index} of {index}' if index > 2 else 'two runs'
                        return '; '.join([f'recorded, {runs} agree: {detail}'] + loads + notes)
                    tried.append(detail)
            raise StepFailed(f'{len(taken)} recordings disagree, no baseline written: ' + '; '.join(tried[:3]))

        manifest = self.manifest(config)
        if not baseline.with_suffix('.pfm').exists() or not baseline.with_suffix('.png').exists():
            raise StepFailed(f'no baseline in {baseline.parent} (FRT.bat verify --record-baselines)')
        recipe = ' '.join(CAPTURE_ARGUMENTS + kind_arguments)
        if manifest.get(f'Recipe.{kind}', recipe) != recipe:
            raise StepFailed('the baselines were taken with other arguments: record them again')
        tried = []
        for index in range(1, attempts + 1):
            capture = take(index)
            if manifest.get('Gpu') and manifest['Gpu'] != self.gpu:
                raise StepFailed(f'the baselines are from {manifest["Gpu"]}, this is {self.gpu}: record them here')
            ok, detail = self.agree(capture, baseline, exact)
            if ok:
                if tried:
                    detail += f' (attempt {index}; before: ' + '; '.join(t.split(', ', 1)[1] for t in tried) + ')'
                return '; '.join([detail] + loads + notes)
            tried.append(detail)
        raise StepFailed('; '.join([f'differs from the baseline: ' + ' | '.join(tried)] + notes))

    def captures(self, config):
        if self.record:
            shutil.rmtree(self.staging(config), ignore_errors=True)
        complete = True
        for name, exe, arguments, cwd in self.capture_targets(config):
            needs = [(name, config)] if config == 'Release' else [('engine', config), (name, config)]
            for kind, kind_arguments, exact in CAPTURE_KINDS:
                label = f'capture {name} {"raster" if exact else "path traced"} ({config})'
                # A baseline is recorded from two captures at least.
                runs = [self.capture_label(name, kind, config, index) for index in ((1, 2) if self.record else (1,))]
                complete &= self.step(label, self.capture_step, config, name, exe, arguments, cwd, kind,
                                      kind_arguments, exact, needs=needs, runs=runs)
            # M9b decision 43 item 1 (sub-piece K2): the BLAS queue at one build an Update leaves raster's end state at the
            # capture frame as at the default (the waiting frames are GpuSceneKeyTest's; see BLAS_DEFERRED_CAPTURE). Not a
            # baseline: judged against the default capture the step above took in this run.
            if (name, config) == (BLAS_DEFERRED_CAPTURE[0], BLAS_DEFERRED_CAPTURE[2]):
                self.step(f'capture {name} raster at BlasBuildsPerFrame=1 ({config})', self.blas_deferred_capture, config, name, exe,
                          arguments, cwd, needs=needs, runs=[self.blas_deferred_label(name, config)])
        if self.record:
            self.store_baselines(config, complete)

    # The capture line every scripted capture prints (Engine/Automation.cpp): the frame it was taken at and the samples the
    # path tracer had accumulated by then.
    CAPTURE_REQUESTED_LINE = re.compile(r'^\[automation\] capture requested at frame (\d+) \((\d+) spp accumulated\)', re.MULTILINE)

    @staticmethod
    def blas_deferred_label(name, config):
        """The label of the BLAS_DEFERRED_CAPTURE run of Name in Config."""
        return f'{name} {BLAS_DEFERRED_CAPTURE[1]} ({config}) at BlasBuildsPerFrame=1'

    def check_capture_frames(self, default_text, deferred_text, default_log, deferred_log):
        """M9b decision 43 item 1: the BLAS_DEFERRED_CAPTURE run's capture line names the frame of the default capture's of
        the same run (Default Text, Deferred Text: their outputs); its spp count, which each BLAS landing later resets in every
        render mode (a scene change), is reported, never compared. Returns a detail text, or raises StepFailed."""
        lines = [self.CAPTURE_REQUESTED_LINE.search(text) for text in (default_text, deferred_text)]
        for line, log in zip(lines, (default_log, deferred_log)):
            if not line:
                raise StepFailed(f'no "[automation] capture requested at frame" line (log: {log})')
        default, deferred = lines
        if default.group(1) != deferred.group(1):
            raise StepFailed(f'captured at frame {deferred.group(1)} at BlasBuildsPerFrame=1, at frame {default.group(1)} at the default: '
                             f'a capture waits for idle and the frame, never the queue, decides when (logs: {default_log}, {deferred_log})')
        return (f'frame {default.group(1)} in both ({default.group(2)} spp at the default, {deferred.group(2)} at BlasBuildsPerFrame=1, '
                f'not compared)')

    def blas_deferred_capture(self, log, config, name, exe, arguments, cwd):
        """M9b decisions 17 and 43 item 1 (sub-piece K2), BLAS_DEFERRED_CAPTURE: Name's raster capture in place in Config at
        BlasBuildsPerFrame=1 (BLAS_DEFERRED_ARGUMENTS after the recipe), over the run's shared DDC, warm from the captures step's
        runs of Name, judged against that step's default capture of the same run (its first take; when that step left none -
        left out by --steps, or its run failed before writing - this step takes the default capture first), whose geometry line
        must read the default first (check_geometry_line: exact for the template, deferred 0 - so a setting that already defers,
        a project's [Assets] BlasBuildsPerFrame, never compares two capped runs): the PNG and PFM byte for byte (agree's exact
        rule), the capture line's frame equal (check_capture_frames: the spp count reported only), the loads, textures and
        geometry exact as at the default (check_asset_loads, check_geometry_line: blas built unchanged) but deferred
        blas_deferred_at_one(Name), and a warm DDC's builds (check_shared_ddc_builds). Both captures wait for idle, which
        the queue is part of, so this judges the end state once every BLAS has landed, never a frame while one waits (that
        is GpuSceneKeyTest's, see BLAS_DEFERRED_CAPTURE). Returns a detail text, or raises StepFailed."""
        del log   # each capture has its own log
        if not Path(exe).exists():
            raise StepFailed(f'no {exe}')
        kind = BLAS_DEFERRED_CAPTURE[1]
        kind_arguments = next(arguments_ for kind_, arguments_, _ in CAPTURE_KINDS if kind_ == kind)
        captures = self.run_dir / 'Captures' / config
        default = captures / f'{name}-{kind}-1'
        default_log = self.logs / f'capture-{log_name(f"{name} {kind} ({config})")}.log'
        notes = []
        if not all(path.exists() for path in (default.with_suffix('.png'), default.with_suffix('.pfm'), default_log)):
            default = captures / f'{name}-{kind}-default'
            warmth = self.take_ddc_warmth(name)
            gpu, default_log = self.take_capture(config, name, exe, arguments, cwd, default, kind_arguments,
                                                 f'{name} {kind} ({config}) beside BlasBuildsPerFrame=1')
            self.note_gpu(gpu)
            self.check_shared_ddc_builds(name, Path(default_log).read_bytes().decode('utf-8', errors='replace'), default_log, warmth)
            notes.append('the default capture taken by this step (the captures step left none in this run)')
        default_text = Path(default_log).read_bytes().decode('utf-8', errors='replace')
        # The other half must be the default (K2's review): whichever default capture this step compares with, its run's geometry
        # line exact with deferred 0, before this step's own run.
        notes.insert(0, 'the default run\'s ' + self.check_geometry_line(default_text, default_log, name, 0))
        deferred = self.blas_deferred_at_one(name)
        base = captures / f'{name}-{kind}-BlasBuildsPerFrame1'
        warmth = self.take_ddc_warmth(name)
        gpu, deferred_log = self.take_capture(config, name, exe, arguments, cwd, base, kind_arguments, self.blas_deferred_label(name, config),
                                              extra_arguments=BLAS_DEFERRED_ARGUMENTS)
        self.note_gpu(gpu)
        text = Path(deferred_log).read_bytes().decode('utf-8', errors='replace')
        loaded = self.check_asset_loads(text, deferred_log, data=TEMPLATE_PLAY_DATA.get(name), raw=ENGINE_FONTS, materials=TEMPLATE_MATERIALS.get(name),
                                        textures=TEMPLATE_TEXTURES.get(name), textures_line=True, deterministic=True,
                                        models=TEMPLATE_MODELS.get(name), meshes=TEMPLATE_MESHES.get(name), geometry_of=(name, 0),
                                        deferred=deferred)
        builds = self.check_shared_ddc_builds(name, text, deferred_log, warmth)
        frames = self.check_capture_frames(default_text, text, default_log, deferred_log)
        same, detail = self.agree(base, default, True)
        if not same:
            raise StepFailed(f'at BlasBuildsPerFrame=1 the raster capture differs from the default one of this run ({default.name}): {detail}; once '
                             f'every BLAS has landed raster must be as at the default (M9b decisions 17 and 43 item 1; logs: {default_log}, {deferred_log})')
        return '; '.join([f'identical to the default capture ({detail}), {frames}, deferred {deferred}', loaded, f'builds {builds}'] + notes)

    def note_gpu(self, gpu):
        """Every capture of a run comes from one GPU, the one its baselines are judged by."""
        if self.gpu and gpu != self.gpu:
            raise StepFailed(f'{gpu} rendered this, {self.gpu} the other captures')
        self.gpu = gpu

    def shader_counts(self, text, log):
        """(hits, compiled) of the "[shader] cache:" line in Text, Log's output, or StepFailed."""
        match = self.SHADER_CACHE_LINE.search(text)
        if not match:
            raise StepFailed(f'no "[shader] cache:" line: the shader cache did not report (log: {log})')
        return int(match.group(1)), int(match.group(2))

    def baseline_of(self, config, name, kind, kind_arguments):
        """The baseline (path without extension) of Name's Kind capture in Config, which must exist, have been taken with
        the recipe and on this run's GPU, as capture_step judges them; or StepFailed."""
        baseline = self.baselines / config / f'{name}-{kind}'
        if not baseline.with_suffix('.pfm').exists() or not baseline.with_suffix('.png').exists():
            raise StepFailed(f'no baseline in {baseline.parent} (FRT.bat verify --record-baselines)')
        manifest = self.manifest(config)
        if manifest.get(f'Recipe.{kind}', ' '.join(CAPTURE_ARGUMENTS + kind_arguments)) != ' '.join(CAPTURE_ARGUMENTS + kind_arguments):
            raise StepFailed('the baselines were taken with other arguments: record them again')
        if self.gpu and manifest.get('Gpu') and manifest['Gpu'] != self.gpu:
            raise StepFailed(f'the baselines are from {manifest["Gpu"]}, this is {self.gpu}: record them here')
        return baseline

    @staticmethod
    def ddc_capture_label(name, kind, config, ddc):
        """The label of empty_and_warm_ddc's capture of Name's Kind in Config from the DDC Ddc says: empty, warm or damaged warm."""
        return f'{name} {kind} ({config}, {ddc} DDC)'

    def ddc_capture_runs(self, name, kinds, config):
        """The captures empty_and_warm_ddc must take of Name's Kinds in Config (step's Runs)."""
        return [self.ddc_capture_label(name, kind, config, ddc) for kind in kinds
                for ddc in ('empty', 'warm', *(['damaged warm'] if (name, kind, config) == DAMAGED_DDC_CAPTURE else []))]

    def empty_and_warm_ddc(self, log, config, name, kinds):
        """M6 verification V24 (design 16.1 item 3) for Name in Config: each capture kind of Kinds taken in place through
        the launcher twice, as the captures step takes it - from a DDC of its own, new and empty (its shaders compile,
        and the engine's fonts and the template's data build), then from that DDC warm (no shader compiled) - and the
        two must be one image: a raster pair byte for byte. A template with baselines
        (CAPTURED_IN_PLACE) has both captures judged against them as the captures step judges its own; path tracing,
        which varies a little from run to run, takes a pair beyond the tolerance again, from a new empty DDC, up to
        PATH_TRACED_ATTEMPTS times. Every run loads with no failure and no leak, and loads the template's data
        (TEMPLATE_PLAY_DATA), materials (TEMPLATE_MATERIALS) and, M8, textures (TEMPLATE_TEXTURES, the pool's exit line with no
        order break); its "[assets] builds:" line (M7 decision 31) runs at least those materials, data and textures and
        decodes at least the textures' images from the empty DDC, and from the warm one runs and decodes nothing and hits at
        least as many (check_builds_from), and neither run appends a BuildState record. A raster pair that differs fails with
        both runs' seconds and which of the configuration's other captures of it each equals (mismatch_note: the baseline, the
        captures step's, a third capture when there is none). DAMAGED_DDC_CAPTURE's pair is followed by M8 decision 2's fix A
        end to end (damaged_warm_ddc). The DDC goes once its pair passed, and stays for a look otherwise."""
        del log   # each capture has its own log
        exe = BINARIES / f'Launcher-{config}-Default.exe'
        if not exe.exists():
            raise StepFailed(f'no {exe}')
        project_dir = ROOT / 'Templates' / name
        arguments = [f'-Project={project_dir / (name + ".frtproject")}']
        captures = self.run_dir / 'Captures' / f'{config}-EmptyDdc'
        recipes = {kind: (kind_arguments, exact) for kind, kind_arguments, exact in CAPTURE_KINDS}
        details = []
        loads = ''
        for kind in kinds:
            kind_arguments, exact = recipes[kind]
            ddc = self.run_dir / 'EmptyDdc' / f'{name}-{kind}-{config}'
            tried = []
            for attempt in range(1, (1 if exact else PATH_TRACED_ATTEMPTS) + 1):
                remove_tree(ddc)
                ddc.mkdir(parents=True)
                pair = []
                seconds = []
                builds = []
                compiled = 0
                for warmth in ('empty', 'warm'):
                    base = captures / f'{name}-{kind}-{warmth}-{attempt}'
                    label = self.ddc_capture_label(name, kind, config, warmth) + (f' #{attempt}' if attempt > 1 else '')
                    gpu, capture_log = self.take_capture(config, name, exe, arguments, project_dir, base, kind_arguments, label,
                                                         ddc=ddc, shared_cache=False)
                    self.note_gpu(gpu)
                    seconds.append(self.last_capture_seconds)
                    text = Path(capture_log).read_bytes().decode('utf-8', errors='replace')
                    hits, compiled_now = self.shader_counts(text, capture_log)
                    # A run hits programs it compiled itself (one program for several passes): the empty DDC shows as
                    # programs compiled, the warm one as none.
                    if warmth == 'empty' and not compiled_now:
                        raise StepFailed(f'{kind}: no shader compiled from a new DDC ({hits} hits), as if it was not empty ({ddc}; '
                                         f'log: {capture_log})')
                    if warmth == 'warm' and (compiled_now or not hits):
                        raise StepFailed(f'{kind}: {compiled_now} shader(s) compiled, {hits} hit(s) from the DDC the first run filled ({ddc}; '
                                         f'log: {capture_log})')
                    compiled = max(compiled, compiled_now)
                    loads = self.check_asset_loads(text, capture_log, data=TEMPLATE_PLAY_DATA.get(name), materials=TEMPLATE_MATERIALS.get(name),
                                                   textures=TEMPLATE_TEXTURES.get(name), textures_line=True, deterministic=True,
                                                   models=TEMPLATE_MODELS.get(name), meshes=TEMPLATE_MESHES.get(name), geometry_of=(name, 0))
                    # M7 decision 31: the empty DDC builds at least the template's materials, data and (M8) textures, the warm
                    # one nothing (shader counts alone would pass a run that rebuilt every material); take_capture checked 0
                    # appends. M8 decision 20: the empty DDC decodes every texture once, the warm one no image at all, and
                    # finds every value it loads (DDC or state hits).
                    builds.append(self.check_builds_from(warmth, name, text, capture_log))
                    pair.append(base)
                empty, warm = pair
                same, between = self.agree(warm, empty, exact)
                if exact and not same:
                    note = self.mismatch_note(config, name, kind, kind_arguments, exact, pair, seconds, exe, arguments, project_dir, ddc, captures)
                    raise StepFailed(f'{kind}: the capture from the warm DDC differs from the one from the empty DDC: {between}; {note} '
                                     f'(the DDC is kept: {ddc})')
                verdicts = []
                if name in CAPTURED_IN_PLACE:
                    baseline = self.baseline_of(config, name, kind, kind_arguments)
                    for warmth, capture in zip(('empty', 'warm'), pair):
                        ok, detail = self.agree(capture, baseline, exact)
                        verdicts.append((ok, f'{warmth}: {detail}'))
                if all(ok for ok, _ in verdicts):
                    judged = 'the pair identical' if exact else f'the pair apart by {between.split(", ", 1)[1]}'
                    if verdicts:
                        judged += (', equal to the baseline' if exact else
                                   '; against the baseline: ' + '; '.join(detail for _, detail in verdicts))
                    details.append(f'{kind}: {compiled} shader(s) compiled from empty, 0 from warm; {builds[0]}; {builds[1]}; {judged}'
                                   + (f' (attempt {attempt})' if attempt > 1 else ''))
                    if (name, kind, config) == DAMAGED_DDC_CAPTURE:
                        details.append(self.damaged_warm_ddc(config, name, kind, kind_arguments, exe, arguments, project_dir, ddc, warm, captures))
                    break
                tried.append(' | '.join(detail for ok, detail in verdicts if not ok))
            else:
                raise StepFailed(f'{kind}: differs from the baseline: ' + '; '.join(tried) + f' (the DDC is kept: {ddc})')
            remove_tree(ddc)
        stage = self.expected_backend()[1]
        return '; '.join(details + [loads] + ([stage] if stage else []))

    def mismatch_note(self, config, name, kind, kind_arguments, exact, pair, seconds, exe, arguments, project_dir, ddc, captures):
        """Why an empty/warm pair (Pair, taken in Seconds) may differ (S3 section 7: a rare variant of a whole run, not of its
        DDC): each run's seconds and the configuration's other captures of Name's Kind it equals - the baseline, the captures
        step's of this run, this step's earlier attempts - or, with none of them, a third capture from the same DDC, warm,
        taken to tell which of the two is the odd one. Returns the text; never raises."""
        others = []
        baseline = self.baselines / config / f'{name}-{kind}'
        if baseline.with_suffix('.pfm').exists() and baseline.with_suffix('.png').exists():
            others.append(('the baseline', baseline))
        for capture in sorted((self.run_dir / 'Captures' / config).glob(f'{name}-{kind}-*.pfm')):
            others.append((f'the captures step\'s {capture.stem}', capture.with_suffix('')))
        for capture in sorted(captures.glob(f'{name}-{kind}-*.pfm')):
            if capture.with_suffix('') not in pair:
                others.append((capture.stem, capture.with_suffix('')))
        if not others:
            third = captures / f'{name}-{kind}-third'
            try:
                gpu, _ = self.take_capture(config, name, exe, arguments, project_dir, third, kind_arguments,
                                           f'{name} {kind} ({config}, warm DDC, third)', ddc=ddc, shared_cache=False)
                self.note_gpu(gpu)
                others.append((f'a third capture, warm ({self.last_capture_seconds:.1f} s)', third))
            except StepFailed as failure:
                return f'empty {seconds[0]:.1f} s, warm {seconds[1]:.1f} s; no other capture to tell which is odd (a third failed: {failure})'
        notes = []
        for warmth, capture, taken in zip(('empty', 'warm'), pair, seconds):
            equal = [what for what, other in others if self.agree(capture, other, exact)[0]]
            notes.append(f'{warmth} {taken:.1f} s, equal to ' + (', '.join(equal) if equal else 'none of the others'))
        return '; '.join(notes) + f' (the others: {", ".join(what for what, _ in others)})'

    def damaged_warm_ddc(self, config, name, kind, kind_arguments, exe, arguments, project_dir, ddc, warm, captures):
        """M8 decision 2's fix A end to end (piece V8), after Name's empty/warm pair of Kind in Config passed: the largest
        DAMAGED_DDC_FILES texture value files (.val) of the step's own DDC - Demo's largest texture mips, values only Texture
        records name (the DDC's Records/Texture; never the machine's DDC) - are zero-filled at their sizes, as a power loss after
        a durable BuildState append leaves them, and the warm capture is taken again. Its image equals the pair's byte for byte;
        no LOAD00x line and failed 0 (check_asset_loads: each damaged read is a miss that builds again, decision 36); the
        builds line runs as many builds as there are records naming a damaged value - one read failure and one rebuild per
        texture whose values were damaged, between 1 and DAMAGED_DDC_FILES (no host line counts the read failures themselves) -
        and decodes as many images; and every damaged file is whole again (the rebuild's Put overwrites, never trusting a file
        of the right size). Returns a detail text, or raises StepFailed (the DDC is kept)."""
        # Which records name which value: a record holds its external values' raw hashes (each .val file is named by its own).
        records = [(path, path.read_bytes()) for path in (ddc / 'Records').rglob('*.rec') if path.is_file()]
        values = []
        owners = set()
        for path in sorted((path for path in (ddc / 'Values').rglob('*.val') if path.is_file()), key=lambda path: (-path.stat().st_size, str(path))):
            try:
                raw = bytes.fromhex(path.stem)
            except ValueError:
                continue
            named = {record for record, data in records if raw in data}
            if named and all(record.relative_to(ddc / 'Records').parts[0] == 'Texture' for record in named):
                values.append(path)
                owners |= named
                if len(values) == DAMAGED_DDC_FILES:
                    break
        if len(values) < DAMAGED_DDC_FILES:
            raise StepFailed(f'damaged warm DDC: {len(values)} texture value file(s) in {ddc}, fewer than {DAMAGED_DDC_FILES} (the DDC\'s '
                             f'Records/Texture names no more)')
        sizes = [path.stat().st_size for path in values]
        for path, size in zip(values, sizes):
            path.write_bytes(bytes(size))
        base = captures / f'{name}-{kind}-damaged'
        gpu, capture_log = self.take_capture(config, name, exe, arguments, project_dir, base, kind_arguments,
                                             self.ddc_capture_label(name, kind, config, 'damaged warm'), ddc=ddc, shared_cache=False)
        self.note_gpu(gpu)
        text = Path(capture_log).read_bytes().decode('utf-8', errors='replace')
        self.check_asset_loads(text, capture_log, data=TEMPLATE_PLAY_DATA.get(name), materials=TEMPLATE_MATERIALS.get(name),
                               textures=TEMPLATE_TEXTURES.get(name), textures_line=True, deterministic=True)
        run_count, _, _, _, _, decoded = self.build_counts(text, capture_log)
        if run_count != len(owners) or decoded != len(owners) or not 1 <= run_count <= DAMAGED_DDC_FILES:
            raise StepFailed(f'damaged warm DDC: {self.ASSETS_BUILDS_LINE.search(text).group(0)}: not {len(owners)} run and decoded, one per texture '
                             f'whose values were zero-filled (log: {capture_log}; the DDC is kept: {ddc})')
        torn = [path.name for path, size in zip(values, sizes) if not path.is_file() or path.stat().st_size != size
                or not any(path.read_bytes())]
        if torn:
            raise StepFailed(f'damaged warm DDC: {len(torn)} zero-filled value file(s) not written again, first {torn[0]} (the DDC is kept: {ddc})')
        same, between = self.agree(base, warm, True)
        if not same:
            raise StepFailed(f'damaged warm DDC: the capture differs from the warm one: {between} (the DDC is kept: {ddc})')
        hits, compiled = self.shader_counts(text, capture_log)
        return (f'damaged warm DDC: its {DAMAGED_DDC_FILES} largest texture values zero-filled ({", ".join(f"{size / 1048576.0:.1f}" for size in sizes)} '
                f'MiB, {len(owners)} texture(s)), {run_count} build(s) run, {decoded} image(s) decoded, each value written again, no LOAD00x, failed 0, '
                f'the image identical ({compiled} shader(s) compiled, {hits} hit(s))')

    # ---- the launcher's module reload and the headless host (M6) ----

    # Decision 27's lines around a reload the automation asked for (Launcher.cpp, CAssetStage::LogModuleReload).
    SCRIPTED_RELOAD_LINE = re.compile(r"\[launcher\] reloading game module '[^']*' at frame (\d+) "
                                      r"\(\[Automation\] ReloadGameModuleAtFrame\)")
    # M9a decision 44: one line per reload, printed at the end of the rebuilt world's fourth rendered frame (frames 1 in a host
    # without a renderer): what the reload loaded, built, read, imported, uploaded and built BLASes for, the transient meshes
    # its world drew again and the slots resident again.
    MODULE_RELOAD_FIGURES_LINE = re.compile(r'\[module\] reload: resident (\d+) -> (\d+), builds (\d+), reads (\d+), imports (\d+), cooked mesh '
                                            r'uploads (\d+), cooked blas builds (\d+), transient meshes (\d+), slots revived (\d+), frames (\d+)')
    # The frames decision 44's line waits for in a host with a renderer: a compaction requested at the rebuilt world's first
    # Update (frame 1) runs at frame 1 + MaxFramesInFlight + 1 = 4.
    MODULE_RELOAD_FRAMES = 4

    def check_module_reload_figures(self, name, figures, log, scratch=False, renderer=True):
        """M9a decision 44 (piece V9): one "[module] reload:" line (Figures, a MODULE_RELOAD_FIGURES_LINE match) of a run of Name:
        as many assets resident after the reload as before, nothing built (in place; an unsaved edit of a scratch copy builds in
        memory), no Assimp import, no upload and no BLAS build of a cooked mesh (their scene entries and buffers survive the
        world, decision 31), the world's TEMPLATE_DRAWN_TRANSIENT_MESHES transient meshes drawn again (registered again by its
        BuildWorld in new slots, M9a decision 34 and M9b decision 21: one per distinct mesh, M9b decision 19), and at least
        MODULE_RELOAD_FRAMES frames counted with a renderer (1 without). Returns the figures (before, after, builds, reads,
        imports, uploads, blas, transient, revived, frames), or raises StepFailed."""
        values = tuple(int(group) for group in figures.groups())
        before, after, builds, _, imports, uploads, blas, transient, _, frames = values
        transients = TEMPLATE_DRAWN_TRANSIENT_MESHES.get(name, 0) if renderer else 0
        wrong = [what for what, bad in ((f'{after} resident after the reload, {before} before', before != after),
                                        (f'{builds} built', builds != 0 and not scratch), (f'imports {imports}, not 0', imports != 0),
                                        (f'cooked mesh uploads {uploads}, not 0', uploads != 0), (f'cooked blas builds {blas}, not 0', blas != 0),
                                        (f'transient meshes {transient}, not {transients} (TEMPLATE_DRAWN_TRANSIENT_MESHES)', transient != transients),
                                        (f'frames {frames}, not at least {self.MODULE_RELOAD_FRAMES if renderer else 1}',
                                         frames < (self.MODULE_RELOAD_FRAMES if renderer else 1))) if bad]
        if wrong:
            raise StepFailed(f'{figures.group(0)}: ' + ', '.join(wrong) + f' (log: {log})')
        return values
    MODULE_RELOADED_LINE = re.compile(r"\[launcher\] game module '[^']*' reloaded")

    def module_reload(self, log, name, config):
        """M6 verification V21 (decision 27): Name's launcher in Config, in place, reloads its game module at a frame
        ([Automation] ReloadGameModuleAtFrame: the path a newer build takes - EndPlay, the game and the world reset, the
        module's barrier, the load, BuildWorld, BeginPlay - with no file touched) with its data loaded, and exits
        normally. Its "[module] reload: resident <a> -> <b>, builds <n>, reads <m>, ..." line must show as many assets resident
        after the reload as before, the template's data among them (TEMPLATE_PLAY_DATA), and nothing built: the barrier's
        payloads come back without a build. Its loads fail nothing and leak nothing. M9a (decision 44; piece V9): the line
        closes after the rebuilt world's fourth rendered frame (the reload at GAME_SMOKE_FRAMES // 2 leaves as many) with no
        import, no cooked mesh uploaded or given a BLAS again and the world's TEMPLATE_DRAWN_TRANSIENT_MESHES transient meshes
        drawn again (check_module_reload_figures), and, so that those counters are seen to count, the run's exit geometry line
        exact for a world built twice (check_geometry_line: published = the cooked meshes + the transient meshes at start + the
        transient meshes again at the reload, Demo 3 + 6 + 6 = 15, Blank 0 + 4 + 4 = 8; M9b decisions 19-22)."""
        exe = BINARIES / f'Launcher-{config}-Default.exe'
        if not exe.exists():
            raise StepFailed(f'no {exe}')
        project_dir = ROOT / 'Templates' / name
        frame = GAME_SMOKE_FRAMES // 2
        warmth = self.take_ddc_warmth(name)
        code, seconds = self.run_host([exe, f'-Project={project_dir / (name + ".frtproject")}', f'-Automation:ReloadGameModuleAtFrame={frame}',
                                       f'-Automation:ExitFrame={GAME_SMOKE_FRAMES}', '-Display:FullscreenMode=Windowed', *self.window_arguments],
                                      log, cwd=project_dir, env=self.env_for(log), timeout=SMOKE_TIMEOUT, startupinfo=engine_startup())
        self.timings.append((f'launcher with a module reload, {name} ({config})', f'{seconds:.1f} s'))
        if code != 0:
            raise StepFailed(ended(code, log) + ': ' + '; '.join(tail(log, lines=2, pattern=r'error|fail|\[launcher\]')) + f' (log: {log})')
        text = Path(log).read_bytes().decode('utf-8', errors='replace')
        stage = self.check_asset_stage(text, log, self.cook_target(config), 'ddc', renderer=True)
        self.check_sync_loads(name, launcher=True)
        self.read_initial_scan(f'launcher with a module reload, {name} ({config})', log, required=True)
        if not self.SCRIPTED_RELOAD_LINE.search(text):
            raise StepFailed(f'no "[launcher] reloading game module ... at frame {frame}" line: the automation did not reload (log: {log})')
        all_figures = list(self.MODULE_RELOAD_FIGURES_LINE.finditer(text))
        if len(all_figures) != 1:
            raise StepFailed(f'{len(all_figures)} "[module] reload: resident ..., frames <f>" line(s), not 1: decision 44\'s line did not close once '
                             f'after the rebuilt world\'s fourth frame (log: {log})')
        figures = all_figures[0]
        before, after, _, reads, _, _, _, transient, revived, frames = self.check_module_reload_figures(name, figures, log)
        data = TEMPLATE_PLAY_DATA.get(name, 0)
        if before < max(data, 1):
            raise StepFailed(f'{figures.group(0)}: fewer resident than its {data} data asset(s) (log: {log})')
        loads = self.check_asset_loads(text, log, data=TEMPLATE_PLAY_DATA.get(name), materials=TEMPLATE_MATERIALS.get(name),
                                       textures=TEMPLATE_TEXTURES.get(name), textures_line=True, deterministic=True,
                                       models=TEMPLATE_MODELS.get(name), meshes=TEMPLATE_MESHES.get(name), geometry_of=(name, 1))
        if not self.MODULE_RELOADED_LINE.search(text):
            raise StepFailed(f'no "[launcher] game module ... reloaded" line: the reloaded module made no game (log: {log})')
        run_builds = self.check_read_only_builds(text, log)[0]
        ddc = self.check_shared_ddc_builds(name, text, log, warmth)
        # M9c [15], [72]: the launcher's stage counts no tool either, across the module's barrier and its exit.
        tools = self.check_tools_line(text, log, f'the launcher of {name} with a module reload ({config})')
        return (f'reloaded at frame {frame}: resident {before} -> {after}, builds 0, reads {reads}, imports 0, cooked mesh uploads 0, cooked blas '
                f'builds 0, transient meshes {transient}, slots revived {revived}, frames {frames}; {loads}; the run: builds {run_builds} run, 0 state '
                f'appends, {ddc}; {tools}' + (f'; {stage}' if stage else ''))

    def headless_data_load(self, log, name, config):
        """M6 verification V12 (decision 35): Name's launcher in Config (a Development-Headless build, which opens the DDC
        and runs the registry and the build service as Development does), in place, with no renderer: its asset stage
        reads through the CPU-destination I/O backend (check_asset_stage, without a GPU device), loads the template's data
        from the DDC (TEMPLATE_PLAY_DATA), reads no font (no UI), and its loads fail nothing and leak nothing. M9a (piece V9): over a
        shared DDC a run of Name filled (warm: the full gate's in-place runs came first), a warm run - 0 run, 0 images decoded, 0
        translated, 0 imports (check_headless_builds); its materials' and data's build keys name no target (ETargetFacet::None),
        so the renderer's runs warmed them for this target too."""
        exe = BINARIES / f'Launcher-{config}.exe'
        if not exe.exists():
            raise StepFailed(f'no {exe}')
        project_dir = ROOT / 'Templates' / name
        warmth = self.ddc_warmth.get(name)
        self.note_untracked_ddc_run(name)   # it builds Name's materials and data (no texture) into the shared DDC
        code, seconds = self.run_host([exe, f'-Project={project_dir / (name + ".frtproject")}', f'-Automation:ExitFrame={GAME_SMOKE_FRAMES}'],
                                      log, cwd=project_dir, env=self.env_for(log), timeout=SMOKE_TIMEOUT)
        self.timings.append((f'headless launcher, {name} ({config})', f'{seconds:.1f} s'))
        if code != 0:
            raise StepFailed(ended(code, log) + ': ' + '; '.join(tail(log, lines=2, pattern=r'error|fail|\[launcher\]')) + f' (log: {log})')
        text = Path(log).read_bytes().decode('utf-8', errors='replace')
        stage = self.check_asset_stage(text, log, self.cook_target(config), 'ddc', renderer=False)
        self.check_sync_loads(name, launcher=True)
        # M8 decision 34: a headless host installs no GpuTextures pool and claims no texture.
        loads = self.check_asset_loads(text, log, data=TEMPLATE_PLAY_DATA.get(name), raw=0, materials=TEMPLATE_MATERIALS.get(name), textures=0,
                                       models=TEMPLATE_MODELS.get(name), meshes=TEMPLATE_MESHES.get(name))
        self.read_initial_scan(f'headless launcher, {name} ({config})', log, required=True)
        builds = self.check_read_only_builds(text, log)[0]
        warm = self.check_headless_builds(name, text, log) if warmth == 'warm' else 'the state of the DDC unknown'
        return f'{loads}; builds {builds} run, 0 state appends, {warm}; no GPU device' + (f'; {stage}' if stage else '')

    def check_headless_builds(self, name, text, log):
        """M9a (piece V9): the builds line of a headless host's run of Name over a DDC its runs filled: 0 run, 0 images decoded, 0
        translated and 0 imports, and at least the template's materials, data and model steps served as DDC or state hits (what
        a host without a renderer loads that builds: no texture). Returns a detail text, or raises StepFailed."""
        run_count, ddc_hits, state_hits, _, _, decoded = self.build_counts(text, log)
        translated, imports = self.translate_counts(text, log)
        least = TEMPLATE_MATERIALS.get(name, 0) + TEMPLATE_PLAY_DATA.get(name, 0) + TEMPLATE_MODEL_STEPS.get(name, 0)
        if run_count or decoded or translated or imports or ddc_hits + state_hits < least:
            raise StepFailed(f'{self.ASSETS_BUILDS_LINE.search(text).group(0)}: from a warm DDC, not 0 run, 0 images decoded, 0 translated, 0 '
                             f'imports and at least {least} DDC and state hits (the materials, data and model steps of {name}) (log: {log})')
        return f'warm: 0 run, 0 images decoded, 0 translated, 0 imports, {ddc_hits + state_hits} hits'

    # ---- packages ----

    def package_dir(self, name, config='Release-Default'):
        """Where the package of Name in Config goes: <package root>/<Name>, or <Name>-Headless for Release-Headless."""
        return self.package_root / (name if config == 'Release-Default' else f'{name}-{config.split("-", 1)[1]}')

    # FRT.bat package's cook (AssetTool's cook verb), whose time goes into the timings (M6 decision 47).
    COOK_LINE = re.compile(r'cooked (\d+) asset\(s\) for (\S+) into .+? in ([\d.]+) s: .*?; built (\d+), hit (\d+)')
    # Its tools counters, the line after it in the cook's text output (CookCommandlets.cpp's PrintCookResult; M9c's request R-V1).
    COOK_TOOLS_LINE = re.compile(r'^tools: located (\d+) started (\d+) exports \d+ retries \d+ kills \d+\s*$', re.MULTILINE)

    def check_cook_tools_line(self, text, log, name):
        """M9c [15], [72] (decision 14) for FRT.bat package of a template: its own cook (Premake/tools.lua's -Run=Cook, without
        --json) never locates or starts a tool either, as no file of a template is a `.blend`. Text is the package's output,
        whose cook prints its tools counters as text (COOK_TOOLS_LINE): at least one such line, each with located 0 and started
        0. Returns a detail text, or raises StepFailed."""
        counted = [(int(line.group(1)), int(line.group(2))) for line in self.COOK_TOOLS_LINE.finditer(text)]
        if not counted or any(pair != (0, 0) for pair in counted):
            raise StepFailed(f'{name}: the package\'s cook printed {len(counted)} "tools: located <n> started <n> exports <n> retries <n> kills <n>" '
                             f'line(s){" " + str(counted[:2]) if counted else ""}, not located 0 and started 0 (M9c [15]: a template has no .blend) '
                             f'(log: {log})')
        return 'its cook: tools: located 0 started 0'

    def package(self, log, name, config='Release-Default'):
        """FRT.bat package of Name in Config (Release-Default, or Release-Headless with --nightly) into package_dir: it
        builds, cooks (whose time goes into the timings) and copies; the package holds an executable, no meta and nothing
        of a Local/ directory, the licenses of the fonts (FONT_LICENSES), DirectStorage's runtime beside the game whenever
        the engine vendors it (DIRECT_STORAGE_RUNTIME), and the renderer's runtime (RENDERER_RUNTIME: the Agility SDK and
        the shader compiler) exactly when the game has a renderer. M7 (piece V7): its materials ship cooked - no material
        source is in it (check_package_materials) - and a Release-Headless package has no Engine/Content/Shaders
        (check_headless_engine_content, decision 32). M8 (piece V8): its textures ship cooked - the cook converted BASE_COOKED
        plus the template's COOK_TEXTURES for a target with a renderer, no source image is under its Content/, and a
        Release-Headless package holds no texture chunk (check_package_textures, which prints the package's size and its
        texture bytes). M9a (decision 38; pieces R9b, V9): its models and meshes ship cooked - the cook converted the template's
        COOK_MODELS and COOK_MESHES on top, each with its chunk file at its loose path (Content/Chunks/<aa>/<id>.chunk, the one
        a packaged run opens), each mesh's chunks MESH_GOLDEN's bytes (no RtVertices chunk without an RHI), and no model source
        or companion buffer is in it (check_package_models). M9c (request R-V1): its cook located and started no tool, by the
        cook's own "tools: located 0 started 0 ..." line (check_cook_tools_line)."""
        project = ROOT / 'Templates' / name / f'{name}.frtproject'
        output = self.package_dir(name, config)
        headless = config.endswith('-Headless')
        self.note_untracked_ddc_run(name)   # its cook builds into the shared DDC
        code, seconds = run([FRT, 'package', f'--project={project}', *([f'--config={config}'] if headless else []), f'--output={output}'],
                            log, cwd=ROOT, env=self.env_for(log), timeout=PACKAGE_TIMEOUT)
        self.timings.append((f'package {name} ({config if headless else "Release"}, build included)', f'{seconds:.1f} s'))
        if code is None:
            raise StepFailed(f'timed out after {PACKAGE_TIMEOUT / 60:g} min and was killed (a hung compiler, '
                             f'MSBuild node or Premake?)')
        if code != 0:
            errors = tail(log, lines=4, pattern=r'\berror\b|failed|cannot')
            raise StepFailed('; '.join(errors) if errors else f'exit code {code}')
        text = Path(log).read_bytes().decode('utf-8', errors='replace')
        cook = self.COOK_LINE.search(text)
        self.timings.append((f'cook of {name} for {cook.group(2) if cook else self.cook_target(config)} (FRT.bat package)',
                             f'{float(cook.group(3)):.2f} s, {cook.group(1)} asset(s), built {cook.group(4)}, hit {cook.group(5)}'
                             if cook else 'not reported (no "cooked ... asset(s)" line in the log)'))
        tools = self.check_cook_tools_line(text, log, name)
        if not list(output.glob('*.exe')):
            raise StepFailed(f'no executable in {output}')
        # Metas never ship (design §3.2; FRT.bat package skips them), nor anything of a Local/ directory.
        stray = sorted(str(p.relative_to(output)) for p in output.rglob('*')
                       if (p.is_file() and p.name.lower().endswith('.meta')) or (p.is_dir() and p.name == 'Local'))
        if stray:
            raise StepFailed(f'{len(stray)} meta(s) or Local/ in the package, e.g. {stray[0]}')
        # The fonts ship cooked; their licenses ship beside where they were (Core/Content/Fonts/README.md).
        fonts = output / 'Engine' / 'Content' / 'Fonts'
        unlicensed = [license for license in FONT_LICENSES if not (fonts / license).is_file()]
        if unlicensed:
            raise StepFailed(f'no {" or ".join(unlicensed)} in {fonts}: a package ships the licenses of the fonts it ships')
        present = [part for part in RENDERER_RUNTIME if (output / part).exists()]
        if headless and present:
            raise StepFailed(f'{", ".join(present)} in a {config} package: only a renderer uses them')
        if not headless and len(present) != len(RENDERER_RUNTIME):
            raise StepFailed(f'no {", ".join(part for part in RENDERER_RUNTIME if part not in present)} in the package: '
                             f'its renderer needs them')
        if DIRECT_STORAGE_VENDORED.is_dir():
            missing = [part for part in DIRECT_STORAGE_RUNTIME if not (output / part).is_file()]
            if missing:
                raise StepFailed(f'no {", ".join(missing)} beside the game: its asset stage reads through DirectStorage')
        materials = self.check_package_materials(output, name, cook)
        textures = self.check_package_textures(output, name, cook)
        models = self.check_package_models(output, name, cook, log)
        content = self.check_headless_engine_content(output) if headless else ''
        return '; '.join(filter(None, (str(output), tools, materials, textures, models, content)))

    # A material document's type line (M7: `$type: frt.Material`), in every spelling the full parse reads as one, not only
    # the canonical one ScanDocumentHeader trusts: the key or the name quoted (single or double), a trailing comment, any
    # line of the root. A UTF-8 byte order mark before the first line is stripped first (is_material_document), as
    # ParseYaml strips it.
    MATERIAL_TYPE_LINE = re.compile(rb'^(["\']?)\$type\1:[ \t]+(["\']?)frt\.Material\2(?:[ \t]+#[^\r\n]*)?[ \t]*\r?$', re.MULTILINE)

    @classmethod
    def is_material_document(cls, data):
        """True when a document's bytes declare `$type: frt.Material` (MATERIAL_TYPE_LINE, after a leading UTF-8 BOM)."""
        return cls.MATERIAL_TYPE_LINE.search(data[3:] if data.startswith(b'\xef\xbb\xbf') else data) is not None

    def check_package_materials(self, output, name, cook):
        """M7 (decisions 11, 35; piece V7) and M8 (decision 29; piece V8): a package's materials and textures ship cooked.
        Its cook (Cook, the COOK_LINE match of FRT.bat package's log) converted exactly BASE_COOKED (M8's BASE, its materials
        cooked and its textures not) plus the template's COOK_TEXTURES for a target with a renderer (TEXTURE_COOK_TARGETS)
        and, M9a (decision 38), its COOK_MODELS and COOK_MESHES for every target, and no material source and no older input file is
        in the package: no file LEGACY_DOCUMENT finds and no `*.frt` whose `$type` is frt.Material anywhere in it (the
        packager drops what CookedSources.txt lists). Returns a detail text (the count and the `.frt` files looked at), or raises
        StepFailed."""
        if not cook:
            raise StepFailed('no "cooked ... asset(s)" line in the log: the cook\'s count cannot be checked')
        cooked, target = int(cook.group(1)), cook.group(2)
        base = BASE_COOKED.get((name, target))
        textures = COOK_TEXTURES.get(name) if target in TEXTURE_COOK_TARGETS else 0
        models, meshes = COOK_MODELS.get(name), COOK_MESHES.get(name)
        if base is None or textures is None or models is None or meshes is None:
            raise StepFailed(f'no BASE_COOKED, COOK_TEXTURES, COOK_MODELS or COOK_MESHES figure for {name} and {target}')
        if cooked != base + textures + models + meshes:
            raise StepFailed(f'the cook converted {cooked} asset(s) for {target}, not {base + textures + models + meshes}: BASE\'s {base} '
                             f'(BASE_COOKED, its materials among them), {name}\'s {textures} textures (COOK_TEXTURES), its {models} models '
                             f'(COOK_MODELS) and its {meshes} meshes (COOK_MESHES)')
        legacy = sorted(str(p.relative_to(output)) for p in output.rglob('*') if LEGACY_DOCUMENT.search(p.name))
        documents = [p for p in output.rglob('*.frt') if p.is_file()]
        sources = sorted(str(p.relative_to(output)) for p in documents if self.is_material_document(p.read_bytes()))
        if legacy or sources:
            stray = legacy + sources
            raise StepFailed(f'{len(stray)} material or older input source(s) in the package, e.g. {stray[0]}: materials, input maps and actions '
                             f'ship cooked (CookedSources.txt)')
        return (f'cooked {cooked} asset(s) for {target}: BASE\'s {base}, {textures} textures, {models} models and {meshes} meshes; no material '
                f'source among its {len(documents)} .frt file(s), no older input file')

    def check_package_textures(self, output, name, cook):
        """M8 (decisions 29, 30; piece V8): a package's textures ship as cooked chunks. No source image (IMAGE_EXTENSIONS) is
        under its Content/, whose chunk files (Content/Chunks/<aa>/<id>.chunk, one per cooked asset) number exactly the assets
        the cook converted; the cook's
        report (the project's Local/Cooked/<target>/Metadata/CookReport.json, which FRT.bat package's cook wrote) lists
        COOK_TEXTURES frt.Texture assets for a target with a renderer, each with its chunk file in the package, and none for
        a headless one, whose package then holds no texture chunk. Returns a detail text - the chunk files, the package's
        size and its texture bytes - or raises StepFailed."""
        content = output / 'Content'
        images = sorted(str(path.relative_to(output)) for path in content.rglob('*') if path.is_file() and path.suffix.lower() in IMAGE_EXTENSIONS)
        if images:
            raise StepFailed(f'{len(images)} source image(s) under the package\'s Content/, e.g. {images[0]}: textures ship cooked')
        chunks = {path.stem.lower(): path for path in content.rglob('*.chunk') if path.is_file()}
        target = cook.group(2)
        # One chunk file per asset the cook converted, and none besides: no chunk the report does not account for (a texture's
        # in a headless package among them) ships.
        if len(chunks) != int(cook.group(1)):
            raise StepFailed(f'{len(chunks)} chunk file(s) under the package\'s Content/, not the {cook.group(1)} asset(s) the cook converted for '
                             f'{target}')
        report_file, report = self.cook_report(name, target)
        textures = [asset for asset in report.get('assetList', []) if asset.get('assetType') == 'frt.Texture']
        excluded = [entry for entry in report.get('excluded', []) if entry.get('assetType') == 'frt.Texture']
        expected = COOK_TEXTURES.get(name, 0) if target in TEXTURE_COOK_TARGETS else 0
        # M9a (piece V9; R9b's note): at its loose path, the one file a packaged run opens (CLooseChunkSource), as
        # check_package_models looks for a model's - a chunk of the right name elsewhere under Content/ would pass the count.
        unshipped = [(asset.get('path'), self.loose_chunk_path(asset.get('id'))) for asset in textures
                     if not (output / self.loose_chunk_path(asset.get('id'))).is_file()]
        if len(textures) != expected or unshipped:
            raise StepFailed(f'{report_file.name} lists {len(textures)} frt.Texture asset(s) for {target}, not {expected} (COOK_TEXTURES)'
                             + (f'; {len(unshipped)} without its chunk file in the package, e.g. {unshipped[0][0]} (no {unshipped[0][1]})'
                                if unshipped else ''))
        texture_bytes = sum((output / self.loose_chunk_path(asset['id'])).stat().st_size for asset in textures)
        package_bytes = sum(path.stat().st_size for path in output.rglob('*') if path.is_file())
        return (f'{len(chunks)} chunk file(s) under Content/, no source image; {len(textures)} texture chunk(s), {texture_bytes / 1048576.0:.1f} MiB'
                + (f' ({len(excluded)} texture(s) excluded for {target})' if excluded else '')
                + f'; the package {package_bytes / 1048576.0:.1f} MiB ({package_bytes} bytes)')

    @staticmethod
    def cook_report(name, target):
        """(path, parsed JSON) of the cook report FRT.bat package's cook of Name for Target wrote (the project's
        Local/Cooked/<target>/Metadata/CookReport.json), or StepFailed when it cannot be read."""
        report_file = ROOT / 'Templates' / name / 'Local' / 'Cooked' / target / 'Metadata' / 'CookReport.json'
        try:
            return report_file, json.loads(report_file.read_text(encoding='utf-8'))
        except (OSError, ValueError) as error:
            raise StepFailed(f'the cook\'s report {report_file} cannot be read: {error}') from None

    def check_package_models(self, output, name, cook, log):
        """M9a (decision 38; pieces R9b, V9): a package's models and meshes ship cooked. No model source or companion buffer
        (MODEL_SOURCE_EXTENSIONS: .gltf, .glb, .bin) is anywhere in it but the cooked registry (COOKED_REGISTRY_FILE), so
        packaged Release cannot run Assimp on one; the cook's report lists exactly the template's COOK_MODELS frt.Model and
        COOK_MESHES frt.Mesh assets (a model's one cooked mesh, mesh:#flat), each with its chunk file at its loose path
        (loose_chunk_path), the one file a packaged run opens for it; and each mesh's chunk file holds today's bytes, read by
        FRT.bat assets dump chunk (Python's standard library has no BLAKE3): its Vertices, Indices and RtVertices chunks'
        raw hashes (MESH_STREAM_CHUNKS) its model's MESH_GOLDEN line's vb, ib and rt, each chunk matching its hash - for a
        target with no RHI (Win64-Headless) no RtVertices chunk at all (decision 20). Returns a detail text (the counts, the
        meshes checked, their chunk bytes), or raises StepFailed."""
        sources = sorted(str(path.relative_to(output)) for path in output.rglob('*')
                         if path.is_file() and path.suffix.lower() in MODEL_SOURCE_EXTENSIONS and path.relative_to(output) != COOKED_REGISTRY_FILE)
        if sources:
            raise StepFailed(f'{len(sources)} model source(s) or companion buffer(s) in the package, e.g. {sources[0]}: models and meshes '
                             f'ship cooked (CookedSources.txt lists a record\'s companions)')
        target = cook.group(2)
        report_file, report = self.cook_report(name, target)
        assets = report.get('assetList', [])
        models = [asset for asset in assets if asset.get('assetType') == 'frt.Model']
        meshes = [asset for asset in assets if asset.get('assetType') == 'frt.Mesh']
        # A chunk file of the right name in another directory counts in check_package_textures' total, but no packaged run
        # reads it: CLooseChunkSource opens the loose path alone.
        unshipped = [(asset.get('path'), self.loose_chunk_path(asset.get('id'))) for asset in models + meshes
                     if not (output / self.loose_chunk_path(asset.get('id'))).is_file()]
        expected_models, expected_meshes = COOK_MODELS.get(name, 0), COOK_MESHES.get(name, 0)
        if len(models) != expected_models or len(meshes) != expected_meshes or unshipped:
            raise StepFailed(f'{report_file.name} lists {len(models)} frt.Model and {len(meshes)} frt.Mesh asset(s) for {target}, not '
                             f'{expected_models} (COOK_MODELS) and {expected_meshes} (COOK_MESHES)'
                             + (f'; {len(unshipped)} without its chunk file in the package, e.g. {unshipped[0][0]} (no {unshipped[0][1]})'
                                if unshipped else ''))
        rhi = target in TEXTURE_COOK_TARGETS
        golden, _ = self.mesh_golden() if meshes else ({}, {})
        mesh_bytes = 0
        for mesh in meshes:
            file = output / self.loose_chunk_path(mesh.get('id'))
            mesh_bytes += file.stat().st_size
            model = str(mesh.get('path', '')).split('#')[0]
            if model not in golden:
                raise StepFailed(f'{mesh.get("path")} has no line in {MESH_GOLDEN}: its bytes cannot be checked')
            chunks = self.dump_chunk_hashes(log, file)
            wanted = dict(zip(self.MESH_CONTENTS_KEYS, golden[model]))
            wrong = [f'chunk {index} ({key}) ' + ('missing' if index not in chunks else 'does not match its hash' if not chunks[index][1]
                                                  else f'{chunks[index][0][:12]}, not {wanted[key][:12]}')
                     for key, index in MESH_STREAM_CHUNKS if (key != 'rt' or rhi)
                     and (index not in chunks or not chunks[index][1] or chunks[index][0] != wanted[key])]
            if not rhi and 3 in chunks:
                wrong.append(f'an RtVertices chunk (3) for {target}, which has no RHI')
            if wrong:
                raise StepFailed(f'{mesh.get("path")}\'s chunk file {file.relative_to(output)}: ' + ', '.join(wrong) + f' ({MESH_GOLDEN}\'s line of '
                                 f'{model}; log: {log})')
        streams = 'vb, ib and rt' if rhi else 'vb and ib, no RtVertices chunk (no RHI)'
        checked = (f'each mesh\'s {streams} equal to {MESH_GOLDEN} ({mesh_bytes / 1048576.0:.1f} MiB of mesh chunks)' if meshes
                   else 'no mesh chunk to read')
        return f'{len(models)} model(s) and {len(meshes)} mesh(es) cooked, each with its chunk at its loose path; {checked}; no .gltf, .glb or .bin source'

    def dump_chunk_hashes(self, log, file):
        """{chunk index: (raw hash, whether its bytes match it)} of a package's loose chunk file, as FRT.bat assets dump chunk
        --json reads it against the cooked registry beside it (RegistryCommandlets.cpp's DumpChunk); StepFailed when it does
        not run or a chunk does not match (exit 1)."""
        objects = self.assets_json(log, [FRT, 'assets', '--engine', 'dump', 'chunk', file, '--json'], 0)
        return {int(o['index']): (str(o.get('rawHash', '')), bool(o.get('hashMatches'))) for o in objects if o.get('kind') == 'chunk'}

    @staticmethod
    def loose_chunk_path(asset_id):
        """The path in a package of the chunk file of the cooked asset Asset_id (the cook report's 16-digit hex id64), the one
        file CLooseChunkSource opens for it: Content/Chunks/<its first two digits>/<id>.chunk (GetLooseChunkPath,
        CookedRegistry.cpp), with forward slashes."""
        text = str(asset_id or '').lower()
        return f'Content/Chunks/{text[:2]}/{text}.chunk'

    def check_headless_engine_content(self, output):
        """M7 decision 32: a Release-Headless package ships no Engine/Content/Shaders (no renderer compiles them). Returns the
        directories Engine/Content holds, which the detail prints; raises StepFailed when Shaders is among them."""
        content = output / 'Engine' / 'Content'
        found = sorted(p.name for p in content.iterdir() if p.is_dir()) if content.is_dir() else []
        if 'Shaders' in found:
            raise StepFailed(f'Engine/Content/Shaders in a headless package (Engine/Content holds {", ".join(found)}): only a renderer '
                             f'compiles shaders')
        return f'Engine/Content holds {", ".join(found) or "no directory"} (no Shaders)'

    def cooked_queries(self, log, name, config='Release-Default'):
        """The game's queries in the project and in its package of Config, which must answer alike: over Name, `FRT.bat assets
        query --cooked=<target>` (what ships, made from the registry as the cook makes it) and query --cooked-registry over the
        package's own AssetRegistry.bin give the same exit code and the same JSON lines, in the same order, for a query of each
        type of COOKED_TYPES - which must find exactly the assets of it that the cook's report lists, so that two empty answers
        are no parity -, for COOKED_QUERIES, which must each find something, and for REFUSED_COOKED_QUERIES, which must both be
        COOK004. And the report and `dump types --cooked` list just those types, with as many assets and sub-assets
        (check_cooked_types). In place and read-only (--ci); returns a detail text, or raises StepFailed."""
        target = self.cook_target(config)
        registry = self.package_dir(name, config) / COOKED_REGISTRY_FILE
        if not registry.is_file():
            raise StepFailed(f'no {registry}')
        report_file, report = self.cook_report(name, target)
        types = self.check_cooked_types(log, name, target, report_file, report)

        def ask(text):
            """The one answer of the project and the package to Text: (exit code, JSON objects)."""
            project, package = (self.assets_json_codes(log, [FRT, 'assets', f'-Project=Templates/{name}', 'query', text, scope, '--json', '--ci'],
                                                       (0, 2)) for scope in (f'--cooked={target}', f'--cooked-registry={registry}'))
            if project != package:
                pairs = zip([project[0], *project[1], None], [package[0], *package[1], None])
                first = next(pair for pair in pairs if pair[0] != pair[1])
                raise StepFailed(f'{name}: `{text}` is answered otherwise by the package: {json.dumps(first[0])[:200]} in the project, '
                                 f'{json.dumps(first[1])[:200]} in the package (log: {log})')
            return project

        for type_name, (main, sub) in types.items():
            # A query names main records, and the sub-assets of a type that has no others.
            expected = sorted(main or sub)
            code, lines = ask(f'type:{type_name}')
            found = sorted(line['id'] for line in lines if 'id' in line)
            if code != 0 or found != expected:
                raise StepFailed(f'{name}: `type:{type_name}` finds {len(found)} asset(s) (exit code {code}), not the {len(expected)} of {report_file}: '
                                 f'{json.dumps(lines[:1])[:160]} (log: {log})')
        found = []
        for text in COOKED_QUERIES[name]:
            code, lines = ask(text)
            count = sum('id' in line for line in lines)
            if code != 0 or not count:
                raise StepFailed(f'{name}: `{text}` finds {count} asset(s) (exit code {code}): {json.dumps(lines[:1])[:160]} (log: {log})')
            found.append(f'`{text}` {count}')
        for text in REFUSED_COOKED_QUERIES:
            code, lines = ask(text)
            if code != 2 or len(lines) != 1 or not str(lines[0].get('error', '')).startswith('COOK004 '):
                raise StepFailed(f'{name}: `{text}` is not refused with COOK004 (exit code {code}): {json.dumps(lines[:1])[:160]} (log: {log})')
        return (f'{len(types)} cooked types listed as cooked; the project and the package answer alike: '
                + ', '.join(f'type:{type_name} {len(main or sub)}' for type_name, (main, sub) in types.items()) + ', ' + ', '.join(found)
                + ', ' + ' and '.join(f'`{text}`' for text in REFUSED_COOKED_QUERIES) + ' COOK004')

    def check_cooked_types(self, log, name, target, report_file, report):
        """What `FRT.bat assets dump types --cooked` of Name lists as shipped for Target against Report, the package's cook
        report: both the types of COOKED_TYPES, each with as many assets and sub-assets, and the row tables' count the report's
        data tables. Returns {type: (ids of its assets, ids of its sub-assets)} of the report, or raises StepFailed."""
        types = {}
        for asset in report.get('assetList', []):
            types.setdefault(asset['type'], ([], []))['#' in asset['path']].append(asset['id'])
        shipped = COOKED_TYPES.get((name, target), ())
        if set(types) != set(shipped):
            raise StepFailed(f'{name}: {report_file} lists the types {", ".join(sorted(types)) or "of no asset"}, not {", ".join(shipped) or "any"} '
                             f'(COOKED_TYPES)')
        lines = self.assets_json(log, [FRT, 'assets', f'-Project=Templates/{name}', 'dump', 'types', f'--cooked={target}', '--json', '--ci'], 0)
        # A type with a cooked key and nothing shipped is listed too, with zeros.
        listed = {line['name']: (line['assets'], line['subAssets']) for line in lines
                  if line.get('kind') == 'type' and (line.get('assets') or line.get('subAssets'))}
        expected = {type_name: (len(main), len(sub)) for type_name, (main, sub) in types.items()}
        if listed != expected:
            wrong = [f'{type_name} {listed.get(type_name, "not listed")}, not {expected.get(type_name, "there")}'
                     for type_name in sorted({*listed, *expected}) if listed.get(type_name) != expected.get(type_name)]
            raise StepFailed(f'{name}: dump types --cooked against {report_file}, (assets, sub-assets): ' + '; '.join(wrong) + f' (log: {log})')
        tables = sum(line.get('tables', 0) for line in lines if line.get('kind') == 'rowType')
        if tables != expected.get('frt.DataTable', (0, 0))[0]:
            raise StepFailed(f'{name}: dump types --cooked lists the rows of {tables} table(s), not {expected.get("frt.DataTable", (0, 0))[0]} (log: {log})')
        return types

    def packaged_smoke(self, log, name, config):
        """The packaged smoke run (M6 verification V23; design 11.7, 16.1 item 4): Name's package of Config runs with
        automation for GAME_SMOKE_FRAMES frames, in its own directory, and exits with 0. Its asset stage mounts the cook
        (source=loose: "No cooked registry" there means FRT.bat package and the game disagree on the layout), reads
        through the hosts' backend, a GPU device attached exactly when it renders (check_asset_stage); no load fails; it
        reads the engine's fonts when it has a UI (raw ENGINE_FONTS; headless none) and the template's data
        (TEMPLATE_PLAY_DATA), and at exit releases the payloads of the game's own types (TEMPLATE_GAME_PAYLOADS) with none
        leaked."""
        package = self.package_dir(name, config)
        exes = sorted(package.glob('*.exe'))
        if not exes:
            raise StepFailed(f'no executable in {package}')
        headless = config.endswith('-Headless')
        arguments = [f'-Automation:ExitFrame={GAME_SMOKE_FRAMES}']
        if not headless:
            arguments += ['-Display:FullscreenMode=Windowed', *self.window_arguments]
        code, seconds = self.run_host([exes[0], *arguments], log, cwd=package, env=self.env_for(log), timeout=SMOKE_TIMEOUT,
                                      startupinfo=None if headless else engine_startup())
        self.timings.append((f'packaged smoke run, {name} ({config if headless else "Release"})', f'{seconds:.1f} s'))
        text = Path(log).read_bytes().decode('utf-8', errors='replace')
        if code != 0:
            missing = self.NO_COOKED_REGISTRY.search(text)
            raise StepFailed(ended(code, log) + ': ' + (missing.group(0).strip()[:160] if missing else
                                                        '; '.join(tail(log, lines=2, pattern=r'error|fail|LOAD00'))) + f' (log: {log})')
        stage = self.check_asset_stage(text, log, self.cook_target(config), 'loose', renderer=not headless)
        self.check_sync_loads(name, launcher=True)
        # M8: the package's textures load from their cooked chunks (none in a Release-Headless package, which claims none).
        loads = self.check_asset_loads(text, log, data=TEMPLATE_PLAY_DATA.get(name), raw=0 if headless else ENGINE_FONTS,
                                       released=TEMPLATE_GAME_PAYLOADS.get(name) or None,
                                       materials=TEMPLATE_MATERIALS.get(name), textures=0 if headless else TEMPLATE_TEXTURES.get(name),
                                       models=TEMPLATE_MODELS.get(name), meshes=TEMPLATE_MESHES.get(name))
        geometry = self.check_packaged_geometry(text, log, name, renderer=not headless)
        return f'{loads}; {geometry}; source=loose' + ('; no GPU device' if headless else '') + (f'; {stage}' if stage else '')

    def check_packaged_geometry(self, text, log, name, renderer):
        """M9a (decisions 38, 44, 52; piece R9b): a packaged run's GpuGeometry exit line, which every configuration prints
        (zeros where no pool is installed, as in a headless host): imports 0, since packaged Release reads cooked meshes and
        runs no Assimp, and with a renderer the template's cooked meshes used, one per glTF model its world loads
        (TEMPLATE_GLTF_MODELS), none without one, and no deferred BLAS build (M9b decision 34: the default BlasBuildsPerFrame).
        Returns a detail text, or raises StepFailed."""
        geometry = self.ASSETS_GEOMETRY_LINE.search(text)
        if not geometry:
            raise StepFailed(f'no "[assets] geometry:" line: the asset stage did not report its geometry at exit (log: {log})')
        self.check_deferred_blas(geometry, log, 0)
        cooked, transient, imports = int(geometry['cooked']), int(geometry['transient']), int(geometry['imports'])
        expected = TEMPLATE_GLTF_MODELS.get(name, 0) if renderer else 0
        if imports or cooked != expected:
            raise StepFailed(f'{geometry.group(0)}: ' + ', '.join(filter(None, (
                f'imports {imports}, not 0 (a package runs no Assimp)' if imports else '',
                f'cooked {cooked}, not {expected} (TEMPLATE_GLTF_MODELS{"" if renderer else ", none without a renderer"})'
                if cooked != expected else ''))) + f' (log: {log})')
        return f'geometry: used {geometry["used"]} (cooked {cooked}, transient {transient}), imports 0'

    # ---- --nightly: builds and cooks repeat (design 13.5; M6 decision 48) ----

    def determinism_check(self, log):
        """FRT.bat assets build --determinism-check over each template, in place and read-only (--ci): every build step
        of the project's records (the engine's fonts among them) built twice, bypassing the DDC, and the outputs
        compared byte for byte; a difference is BUILD002 and exits with 1. Each must have checked a step, failed none. M8
        (piece V8): the textures too, counted by a second check over type:frt.Texture alone, which must have checked at
        least the template's COOK_TEXTURES steps. M9a (piece V9): and the meshes, by a third check over type:Mesh, which must
        have requested exactly COOK_MESHES mesh assets and checked at least twice as many steps (each mesh's and the Translate
        step it reads)."""
        found = []
        for name in TEMPLATES:
            lines = self.assets_json(log, [FRT, 'assets', f'-Project=Templates/{name}', 'build', '--determinism-check', '--json',
                                           '--ci'], 0)
            summary = next((o for o in lines if o.get('kind') == 'summary'), None)
            if summary is None or summary.get('differed') or summary.get('failed') or not summary.get('checked'):
                raise StepFailed(f'{name}: {json.dumps(summary or lines[:2])[:160]}')
            self.check_tools_json(summary, f'assets build --determinism-check of {name}')   # M9c [15], [72]
            textures = ''
            if COOK_TEXTURES.get(name):
                lines = self.assets_json(log, [FRT, 'assets', f'-Project=Templates/{name}', 'build', '--determinism-check', '--json',
                                               '--ci', 'type:frt.Texture'], 0)
                only = next((o for o in lines if o.get('kind') == 'summary'), None)
                if only is None or only.get('differed') or only.get('failed') or (only.get('checked') or 0) < COOK_TEXTURES[name]:
                    raise StepFailed(f'{name}, its textures (COOK_TEXTURES {COOK_TEXTURES[name]}): {json.dumps(only or lines[:2])[:160]}')
                textures = f' ({only["checked"]} of its textures)'
            meshes = ''
            if COOK_MESHES.get(name):
                # M9a (piece V9; I9's request c2): a query-less check visits asset records only (BuildCommandlets.cpp's
                # ForEachRecord), so it never builds a model's mesh:#flat twice; type:Mesh does (each mesh step and the Translate
                # step it reads, the glTF-native mesh: entries skipped: CookModelVerbTest), at least COOK_MESHES of them. No text
                # query admits a model's material: sub-assets (frt.Material is a main type, QueryEngine.h): their determinism is
                # proven in process (CookModelTest's Duck case, MaterialFromModelTest). The summary's checked count holds the mesh
                # steps and their Translate steps together, so the meshes are counted apart: its assets (the records with a build
                # it requested) exactly COOK_MESHES - each glTF record's mesh:#flat - and checked at least 2 x COOK_MESHES, each
                # mesh step and the one Translate step of its record (one mesh:#flat per glTF record); a pass that visited only
                # half the meshes would reach COOK_MESHES with their Translate steps alone.
                lines = self.assets_json(log, [FRT, 'assets', f'-Project=Templates/{name}', 'build', '--determinism-check', '--json',
                                               '--ci', 'type:Mesh'], 0)
                only = next((o for o in lines if o.get('kind') == 'summary'), None)
                if (only is None or only.get('differed') or only.get('failed') or only.get('assets') != COOK_MESHES[name]
                        or (only.get('checked') or 0) < 2 * COOK_MESHES[name]):
                    raise StepFailed(f'{name}, its meshes (COOK_MESHES {COOK_MESHES[name]} mesh assets, at least {2 * COOK_MESHES[name]} mesh and '
                                     f'Translate steps checked): {json.dumps(only or lines[:2])[:160]}')
                meshes = f' ({only["checked"]} of its mesh and Translate steps, {only["assets"]} meshes)'
            found.append(f'{name} {summary["checked"]}{textures}{meshes}')
        return 'steps built twice, 0 differed: ' + ', '.join(found)

    def cook_verify(self, log):
        """FRT.bat assets cook --verify --target=Win64 over each template, in place and read-only (--ci): for each Win64
        target (COOK_TARGETS), two cooks, each from an empty DDC of its own, whose outputs - every chunk file, the cooked
        registry and the metadata - must be byte-identical (exit 1 and "difference" lines otherwise, both cooks kept in
        Local/Cooked/<Target>.verify). Their times go into the timings: a cook from an empty DDC (M6 decision 47). M8 (piece
        V8): the first cook's assets read back against their DDC values number exactly BASE_COOKED plus, for a target with a
        renderer, COOK_TEXTURES: a headless target converts no texture (decision 34). M9a (decision 38; pieces R9b, V9): plus the
        template's COOK_MODELS and COOK_MESHES for both targets, and each cook from its empty DDC translated and imported each
        cooked glTF record exactly once (COOK_MODELS, I9's per-cook counts)."""
        found = []
        for name in TEMPLATES:
            lines = self.assets_json(log, [FRT, 'assets', f'-Project=Templates/{name}', 'cook', '--verify', '--target=Win64', '--json',
                                           '--ci'], 0)
            verified = {o.get('target'): o for o in lines if o.get('kind') == 'verify'}
            if sorted(verified) != sorted(COOK_TARGETS) or any(o.get('differences') or not o.get('files') for o in verified.values()):
                raise StepFailed(f'{name}: {json.dumps(list(verified.values()) or lines[:2])[:200]}')
            # M9c [15], [72]: every summary of the cooks names its tools' counters, located 0 and started 0.
            counted = [o for o in lines if 'tools' in o]
            if not counted:
                raise StepFailed(f'{name}: no JSON summary of cook --verify names its tools\' counters (M9c decision 41)')
            for o in counted:
                self.check_tools_json(o, f'assets cook --verify of {name} ({o.get("kind")} {o.get("target", "")})')
            # M8 (decisions 2, 29, 34; piece V8): each cook's assets, its textures among them for a target with a renderer, read
            # back against the DDC values they came from (CheckChunksAgainstDdc counts every cooked asset): exactly BASE_COOKED
            # plus COOK_TEXTURES for a target with a renderer, and BASE_COOKED alone for a headless one - Demo's Win64-Headless
            # cook is the gate's one cook of a template with textures for a target without a renderer, so it is what proves that
            # such a cook converts none (the nightly's headless package is HEADLESS_TEMPLATE's, Blank's, which has none).
            wrong = [f'{target} {o.get("assetsChecked")}, not {expected}' for target, o in verified.items()
                     for expected in (BASE_COOKED.get((name, target), 0) + COOK_MODELS.get(name, 0) + COOK_MESHES.get(name, 0)
                                      + (COOK_TEXTURES.get(name, 0) if target in TEXTURE_COOK_TARGETS else 0),)
                     if o.get('assetsChecked') != expected]
            if wrong:
                raise StepFailed(f'{name}: assets checked against their DDC values other than BASE_COOKED, COOK_MODELS and COOK_MESHES and, '
                                 f'for {"/".join(TEXTURE_COOK_TARGETS)}, COOK_TEXTURES: {", ".join(wrong)}')
            # M9a (decision 38; piece V9): each of the two cooks from an empty DDC translates and imports each cooked glTF record
            # exactly once (I9's per-cook "cooks" counts), its COOK_MODELS, for both targets.
            translations = [f'{target} cook {index + 1}: translated {cook.get("translated")}, imports {cook.get("imports")}'
                            for target, o in verified.items() for index, cook in enumerate(o.get('cooks') or [{}, {}])
                            if cook.get('translated') != COOK_MODELS.get(name, 0) or cook.get('imports') != COOK_MODELS.get(name, 0)]
            if translations or any(len(o.get('cooks') or []) != 2 for o in verified.values()):
                raise StepFailed(f'{name}: not {COOK_MODELS.get(name, 0)} translated and {COOK_MODELS.get(name, 0)} imports in each cook from an empty '
                                 f'DDC (COOK_MODELS: each glTF record once): ' + (', '.join(translations) or 'no two "cooks" counts'))
            for target, o in verified.items():
                self.timings.append((f'cook --verify of {name} for {target} (two cooks from empty DDCs)',
                                     f'{o.get("milliseconds", 0) / 1000.0:.2f} s'))
            # M9a (decision 20; piece V9): a Release-Headless package's meshes ship without their RT stream, but the nightly's
            # Release-Headless package is HEADLESS_TEMPLATE's, Blank's, which has no model: a template with meshes is cooked
            # once more for that target, plainly, and the output read as a package's (check_headless_cook).
            headless = f'; {self.check_headless_cook(log, name)}' if COOK_MESHES.get(name) else ''
            found.append(f'{name} {"/".join(str(verified[target]["files"]) for target in COOK_TARGETS)} files, '
                         f'{"/".join(str(verified[target].get("assetsChecked")) for target in COOK_TARGETS)} assets and '
                         f'{"/".join(str(verified[target].get("chunksChecked")) for target in COOK_TARGETS)} chunks checked against the DDC '
                         f'({COOK_TEXTURES.get(name, 0)} textures for {"/".join(TEXTURE_COOK_TARGETS)}, {COOK_MODELS.get(name, 0)} models and '
                         f'{COOK_MESHES.get(name, 0)} meshes for each; {COOK_MODELS.get(name, 0)} translated and imported in each cook){headless}')
        return f'byte-identical cooks for {" and ".join(COOK_TARGETS)}: ' + ', '.join(found)

    # The cook target of a Release-Headless package (Assets/Targets.inl: a game with no renderer), whose meshes have no RT stream.
    HEADLESS_COOK_TARGET = 'Win64-Headless'

    def check_headless_cook(self, log, name):
        """M9a (decision 20; piece V9): FRT.bat assets cook --target=Win64-Headless of Name, a plain cook into the project's
        Local/Cooked/Win64-Headless - the loose layout FRT.bat package's cook writes and a Release-Headless package copies -
        read as a package is: one chunk file per converted asset and no texture chunk (check_package_textures), and the
        template's COOK_MODELS and COOK_MESHES each at its loose path, every mesh's chunk file holding MESH_GOLDEN's vb and ib
        and no RtVertices chunk (check_package_models) - and the project's raw Content/ as a package of that cook would copy it
        (packaged_raw_content: less the metas and every file the cook's Metadata/CookedSources.txt lists) holds no model source,
        companion buffer, image, material source or older input file (check_raw_content), so the files FRT.bat package would ship
        beside the cook are judged too. The nightly's Release-Headless package is HEADLESS_TEMPLATE's, which has no model, so this is the gate's
        one look at a headless mesh chunk. Returns a detail text, or raises StepFailed."""
        target = self.HEADLESS_COOK_TARGET
        project = ROOT / 'Templates' / name
        self.note_untracked_ddc_run(name)   # it builds into the shared DDC, as a package's cook does
        code, _ = run([FRT, 'assets', f'-Project={project}', 'cook', f'--target={target}'], log, cwd=ROOT, env=self.env_for(log),
                      timeout=PACKAGE_TIMEOUT)
        if code != 0:
            errors = tail(log, lines=4, pattern=r'\berror\b|failed|cannot')
            raise StepFailed(f'{name}: the cook for {target}: ' + ('; '.join(errors) if errors else
                                                                   'timed out' if code is None else f'exit code {code}'))
        cooks = list(self.COOK_LINE.finditer(Path(log).read_bytes().decode('utf-8', errors='replace')))
        cook = cooks[-1] if cooks else None
        if cook is None or cook.group(2) != target:
            raise StepFailed(f'{name}: the cook for {target} printed no "cooked <n> asset(s) for {target}" line (log: {log})')
        self.timings.append((f'cook of {name} for {target} (plain, read as a Release-Headless package)',
                             f'{float(cook.group(3)):.2f} s, {cook.group(1)} asset(s), built {cook.group(4)}, hit {cook.group(5)}'))
        output = project / 'Local' / 'Cooked' / target
        textures = self.check_package_textures(output, name, cook)
        models = self.check_package_models(output, name, cook, log)
        raw = self.check_raw_content(project, output, target)
        return f'{name}\'s plain {target} cook read as a package: {textures.split("; the package")[0]}; {models}; {raw}'

    @staticmethod
    def packaged_raw_content(project, cooked):
        """The files of Project's Content/ that FRT.bat package copies beside the cook at Cooked (Premake/tools.lua's package:
        planFiles over the raw Content/ with packageSkippedSuffixes, .meta in any case, and the /Project lines of the cook's
        Metadata/CookedSources.txt, compared in lower case: readCookedSources, cookedSourcesBelow), as paths relative to Content/
        with forward slashes. StepFailed when the cook wrote no CookedSources.txt."""
        sources = cooked / 'Metadata' / 'CookedSources.txt'
        try:
            lines = sources.read_bytes().decode('utf-8').split('\n')
        except (OSError, UnicodeDecodeError) as error:
            raise StepFailed(f'the cook\'s {sources} cannot be read: {error}') from None
        listed = {line[len('/Project/'):].lower() for line in lines if line.startswith('/Project/')}
        content = project / 'Content'
        shipped = []
        for path in sorted(content.rglob('*')):
            relative = path.relative_to(content).as_posix()
            lower = relative.lower()
            if path.is_file() and not (len(lower) > len('.meta') and lower.endswith('.meta')) and lower not in listed:
                shipped.append(relative)
        return shipped

    def check_raw_content(self, project, cooked, target):
        """M9a (decisions 37, 38; piece V9): what a package of Project's cook for Target (at Cooked) would copy of the project's
        raw Content/ (packaged_raw_content) holds no model source or companion buffer (MODEL_SOURCE_EXTENSIONS), no source image
        (IMAGE_EXTENSIONS: a headless cook lists the images too, though it converts none), no material source and no older input
        file (LEGACY_DOCUMENT, or a `*.frt` whose $type is frt.Material): the cook's CookedSources.txt lists each one it
        converted or excluded, and the packager drops what it lists. Returns a detail text, or raises StepFailed."""
        shipped = self.packaged_raw_content(project, cooked)
        content = project / 'Content'
        stray = [relative for relative in shipped if relative.lower().endswith(MODEL_SOURCE_EXTENSIONS + IMAGE_EXTENSIONS)
                 or LEGACY_DOCUMENT.search(relative) or (relative.lower().endswith('.frt') and self.is_material_document((content / relative).read_bytes()))]
        if stray:
            raise StepFailed(f'a package of the {target} cook would copy {len(stray)} source(s) from {content}, e.g. {stray[0]}: not in the cook\'s '
                             f'Metadata/CookedSources.txt, so FRT.bat package keeps it (models, images, materials and input ship cooked)')
        return f'its raw Content/ as a package copies it: {len(shipped)} file(s), no model, image, material or older input source'

    # The shader cache's count of -Ddc:Verify's compiles (Renderer.cpp: "<n> verified, <m> differed (BUILD002)"), and any
    # other BUILD002: a DDC value that differs from a fresh build, shader or asset (BuildService.cpp, ShaderCache.cpp).
    SHADER_VERIFY_LINE = re.compile(r'(\d+) verified, (\d+) differed \(BUILD002\)')
    BUILD002 = re.compile(r'\bBUILD002\b')

    @staticmethod
    def ddc_verify_label(name, kind, config):
        """The label of ddc_verify_captures' capture of Name's Kind in Config."""
        return f'{name} {kind} ({config}, -Ddc:Verify=100)'

    def ddc_verify_captures(self, log, config):
        """The raster captures of CAPTURED_IN_PLACE in Config, in place, from the run's DDC - warm by now - with
        -Ddc:Verify=100: every DDC hit, each shader program and each asset build step, is built again and compared with
        the value the DDC holds (M6 decision 48). No BUILD002 may be logged, the shader cache's line must count the
        programs it verified, the build service's exit line ("[assets] ddc verify: <n> checked, <m> differed", M7 decision
        31) at least the template's materials and, M8, its textures (TEMPLATE_MATERIALS, TEMPLATE_TEXTURES) with none
        differing, and the capture must equal its baseline byte for byte."""
        del log   # each capture has its own log
        exe = BINARIES / f'Launcher-{config}-Default.exe'
        if not exe.exists():
            raise StepFailed(f'no {exe}')
        details = []
        for name in CAPTURED_IN_PLACE:
            project_dir = ROOT / 'Templates' / name
            for kind, kind_arguments, exact in CAPTURE_KINDS:
                if not exact:
                    continue
                base = self.run_dir / 'Captures' / f'{config}-DdcVerify' / f'{name}-{kind}'
                gpu, capture_log = self.take_capture(config, name, exe, [f'-Project={project_dir / (name + ".frtproject")}'], project_dir, base,
                                                     kind_arguments, self.ddc_verify_label(name, kind, config),
                                                     extra_arguments=('-Ddc:Verify=100',), shared_cache=False)
                self.note_gpu(gpu)
                text = Path(capture_log).read_bytes().decode('utf-8', errors='replace')
                # The shader cache's count line and the build service's (M7 decision 31) name BUILD002 with their counts.
                differed = [line.strip() for line in text.splitlines() if self.BUILD002.search(line)
                            and not self.SHADER_VERIFY_LINE.search(line) and not self.ASSETS_DDC_VERIFY_LINE.search(line)]
                counts = self.SHADER_VERIFY_LINE.search(text)
                assets = self.ASSETS_DDC_VERIFY_LINE.search(text)
                differed += [match.group(0) for match in (counts, assets) if match and int(match.group(2))]
                if differed:
                    raise StepFailed(f'{name} {kind}: a DDC value differs from a fresh build: {differed[0][:160]} (log: {capture_log})')
                if not counts or not int(counts.group(1)):
                    raise StepFailed(f'{name} {kind}: no shader verified: -Ddc:Verify=100 did not apply, or the DDC was cold '
                                     f'(log: {capture_log})')
                # M7 decision 31: the asset build steps' line too, at least the template's materials and (M8) textures checked
                # (each a DDC hit), and (M9a, piece V9) its glTF models' Model and Mesh steps.
                least = TEMPLATE_MATERIALS.get(name, 0) + TEMPLATE_TEXTURES.get(name, 0) + TEMPLATE_MODEL_STEPS.get(name, 0)
                if not assets or int(assets.group(1)) < least:
                    raise StepFailed(f'{name} {kind}: ' + (f'{assets.group(0)}: fewer than its {least} materials, textures, models and meshes checked' if assets else
                                     'no "[assets] ddc verify:" line: the build service did not report what -Ddc:Verify=100 rebuilt')
                                     + f' (log: {capture_log})')
                ok, detail = self.agree(base, self.baseline_of(config, name, kind, kind_arguments), True)
                if not ok:
                    raise StepFailed(f'{name} {kind}: differs from the baseline: {detail}')
                details.append(f'{name} {kind}: {counts.group(1)} shader program(s) and {assets.group(1)} asset build(s) verified, no BUILD002; '
                               f'{detail}')
        return '; '.join(details)

    # ---- git ----

    def git_status(self, log, before):
        status = git('status', '--porcelain')
        if status is None:
            return 'not a git checkout: nothing to check'
        Path(log).write_bytes(b'before:\n' + (before or b'') + b'\nafter:\n' + status)
        lines = status.decode('utf-8', errors='replace').splitlines()
        if self.mode == 'quick':
            if status != before:
                raise StepFailed('the run changed tracked files: ' + '; '.join(lines[:3]))
            return 'unchanged by the run' + (f' ({len(lines)} uncommitted change(s) from before)' if lines else '')
        if lines:
            changed = '' if status == before else 'the run changed tracked files; '
            raise StepFailed(f'{changed}{len(lines)} entr{"y" if len(lines) == 1 else "ies"}: ' + '; '.join(lines[:3]))
        return 'clean'

    # ---- the whole run ----

    def empty_run_dir(self):
        """Removes what an earlier verify left in the run directory. A log of it can still be open: a build leaves mspdbsrv or
        an MSBuild node behind that holds the output handle (run), and Windows removes no such file. It is emptied instead,
        for a step appends to its log and reads it whole, so an earlier run's lines would be taken for this one's. Raises
        OSError for a file that cannot even be emptied."""
        remove_tree(self.run_dir)
        for path in self.run_dir.rglob('*'):
            if path.is_file():
                with open(path, 'wb'):
                    pass

    def run(self):
        try:
            self.empty_run_dir()
        except OSError as error:
            print(f'verify FAILED: a file of an earlier run is in use and would be read as this run\'s: {error}', flush=True)
            return 1
        self.logs.mkdir(parents=True, exist_ok=True)
        (self.run_dir / 'UserData').mkdir(parents=True, exist_ok=True)
        status_before = git('status', '--porcelain')
        started = time.monotonic()
        what = {'quick': 'quick (Development, Core-Test, lints, AssetTool)', 'full': 'full', 'nightly': 'nightly'}[self.mode]
        print(f'[verify] {ROOT}: {what}{", recording baselines" if self.record else ""}')
        print(f'[verify] logs and captures: {self.run_dir}')
        print(f'[verify] baselines: {self.baselines}', flush=True)
        if self.only:
            print(f'[verify] --steps: {", ".join(repr(pattern) for pattern in self.only)} (and {", ".join(self.ALWAYS_RUN)})', flush=True)

        configs = ('Development',) if self.mode == 'quick' else CAPTURE_CONFIGS
        self.generate_engine()
        # The templates' game modules in every mode: the golden dumps load them (Blank's documents are of its types).
        for name in TEMPLATES:
            self.generate_template(name)
        for config in configs:
            self.build_engine(config)
        for config in configs:
            for name in TEMPLATES:
                self.build_template(name, config)
        if self.mode != 'quick':
            # The headless host's data load (M6 verification V12).
            self.build_engine(HEADLESS_CONFIG)
            self.build_template(HEADLESS_TEMPLATE, HEADLESS_CONFIG)
        for config in configs:
            self.step(f'Core-Test ({config})', self.core_test, config, needs=[('engine', config)])
        if self.mode != 'quick':
            # M8 decision 40: the GPU tests, under the GpuRun.py lock the caller of every full verify holds.
            self.step(f'Core-Test GPU tests ({GPU_TESTS_CONFIG})', self.core_test_gpu, GPU_TESTS_CONFIG,
                      needs=[('engine', GPU_TESTS_CONFIG)])

        self.step('lint strings', self.lint, 'Tools/Lint/CheckStrings.py')
        # Over the list the build writes (FRT.bat builder-hashes, Core's prebuild step).
        self.step('lint pipeline', self.lint, 'Tools/Lint/CheckPipeline.py')
        self.step('lint pipeline self-test', self.lint, 'Tools/Lint/CheckPipelineTest.py')
        if (ROOT / 'Tools' / 'Lint' / 'CheckPlatform.py').exists():
            self.step('lint platform', self.lint, 'Tools/Lint/CheckPlatform.py')
            self.step('lint platform self-test', self.lint, 'Tools/Lint/CheckPlatformTest.py')
        else:
            self.skip('lint platform', 'skipped (no Tools/Lint/CheckPlatform.py)')
        if git('rev-parse', '--git-dir') is None:
            self.skip('lint style', 'skipped (not a git checkout)')
        else:
            self.step('lint style', self.lint, 'Tools/Lint/Style.py', '--all')
        if git('rev-parse', '--verify', '--quiet', 'main') is None:
            self.skip('lint style names', 'skipped (no branch main)')
        else:
            self.step('lint style names', self.lint, 'Tools/Lint/Style.py', '--base=main')
        self.step('lint style self-test', self.lint, 'Tools/Lint/StyleTest.py')
        self.step('relative perf driver tests', self.lint, 'Tools/Verify/RelativePerfTest.py')
        # This script's own checks that run without a build, and FRT.bat verify's --steps forwarding (M9a).
        self.step('verify self-test', self.lint, 'Tools/Verify/VerifyTest.py')
        if git('rev-parse', '--git-dir') is None:
            self.skip('line endings', 'skipped (not a git checkout)')
        else:
            self.step('line endings', self.line_endings)
        self.step('builder source guard (BUILD003)', self.check_builders)
        self.step('assets newguid --json', self.assets_newguid, needs=[('engine', 'Development')])
        self.step('assets arguments', self.assets_arguments, needs=[('engine', 'Development')])
        self.step('assets registry verbs --json', self.assets_registry_verbs, needs=[('engine', 'Development')])
        # Before the steps that run the editor and games in place: their content as committed.
        self.step('registry golden dumps', self.registry_goldens,
                  needs=[('engine', 'Development'), *((name, 'Development') for name in TEMPLATES)])
        self.step('docs name every verb and code', self.docs_coverage, needs=[('engine', 'Development')])
        self.step('assets schemas and schema-lock', self.assets_schema_check, needs=[('engine', 'Development')])

        if self.mode != 'quick':
            self.step('assets validate --ci', self.assets_validate,
                      needs=[('engine', 'Development'), *((name, 'Development') for name in TEMPLATES)])
            for config in SMOKE_CONFIGS:
                for name in TEMPLATES:
                    self.step(f'smoke {name} in place ({config})', self.smoke, name, config,
                              needs=[('engine', config), (name, config)], runs=('',))
            # M8 decision 46: the GPU's texture bytes from an empty and a warm DDC of their own, in each configuration.
            for config in SMOKE_CONFIGS:
                self.step(f'texture contents from an empty and a warm DDC, {TEXTURE_CONTENTS_TEMPLATE} ({config})', self.texture_contents,
                          config, TEXTURE_CONTENTS_TEMPLATE, needs=[('engine', config), (TEXTURE_CONTENTS_TEMPLATE, config)],
                          runs=('empty DDC', 'warm DDC'))
            self.step(f'smoke on a scratch copy ({SCRATCH_CONFIG})', self.smoke_scratch, SCRATCH_CONFIG,
                      needs=[('engine', SCRATCH_CONFIG)], makes=[('scratch', 'dcc')], runs=('Git', 'None', 'owner start 1', 'owner start 2'))
            # M9c (piece V): AssetTool on that copy without Blender (V2) and the determinism check of a .blend (V3), then the copy
            # deleted, whatever they found (kept when the smoke step failed, for a look).
            self.step(self.DCC_WITHOUT_BLENDER_STEP, self.dcc_without_blender, needs=[('engine', SCRATCH_CONFIG), ('scratch', 'dcc')])
            self.step(self.DCC_DETERMINISM_STEP, self.dcc_determinism, needs=[('engine', SCRATCH_CONFIG), ('scratch', 'dcc')])
            if getattr(self, 'dcc_copy', None):
                self.dcc_remove_copy(None)
            self.step(f'the Content Browser on a scratch copy ({BROWSER_CONFIG})', self.smoke_browser, BROWSER_CONFIG,
                      needs=[('engine', BROWSER_CONFIG)], runs=('',))
            # M6 verification V19 and V20: the smoke test's halves that edit Blank's data run only on a copy of Blank.
            self.step(f'smoke on scratch copies of {DATA_SMOKE_TEMPLATE} ({SCRATCH_CONFIG})', self.smoke_scratch_data, SCRATCH_CONFIG,
                      needs=[('engine', SCRATCH_CONFIG)], runs=('Git', 'None'))
            for config in CAPTURE_CONFIGS:
                self.captures(config)
            # Not a milestone's: a renderer fix first (CAPTURE_ARGUMENTS says which).
            self.skip('capture with auto exposure', 'skipped (needs FrameData.DeltaTime set)')
            for config in CAPTURE_CONFIGS:
                for name, kinds in EMPTY_DDC_CAPTURES:
                    self.step(f'captures from an empty and a warm DDC, {name} ({config})', self.empty_and_warm_ddc, config, name, kinds,
                              needs=[('engine', config), (name, config)], runs=self.ddc_capture_runs(name, kinds, config))
            for config in SMOKE_CONFIGS:
                for name in RELOAD_TEMPLATES:
                    self.step(f'launcher module reload with data, {name} ({config})', self.module_reload, name, config,
                              needs=[('engine', config), (name, config)], runs=('',))
            self.step(f'headless data load, {HEADLESS_TEMPLATE} ({HEADLESS_CONFIG})', self.headless_data_load, HEADLESS_TEMPLATE,
                      HEADLESS_CONFIG, needs=[('engine', HEADLESS_CONFIG), (HEADLESS_TEMPLATE, HEADLESS_CONFIG)], runs=('',))
            for name in TEMPLATES:
                self.step(f'package {name} (Release)', self.package, name, needs=[('generate', name)], makes=[(name, 'Release')])
            # M9c decision 42: DCC sources cooked into a package of a copy of Blank, a library kept out by its rule.
            self.step(f'package a scratch copy of {DATA_SMOKE_TEMPLATE} with DCC sources (Release)', self.dcc_package,
                      needs=[('engine', 'Development')])
            for name in TEMPLATES:
                self.step(f'cooked types and queries of the package, {name} (Release)', self.cooked_queries, name,
                          needs=[('engine', 'Development'), (name, 'Development'), (name, 'Release')])
            self.captures('Release')
            for name in TEMPLATES:
                self.step(f'packaged smoke run, {name} (Release)', self.packaged_smoke, name, 'Release-Default', needs=[(name, 'Release')],
                          runs=('',))
            self.skip('assets docs --check', 'skipped (later: assets docs)')
        if self.mode == 'nightly':
            templates_built = [(name, 'Development') for name in TEMPLATES]
            self.step('assets build --determinism-check', self.determinism_check, needs=[('engine', 'Development'), *templates_built])
            for config in CAPTURE_CONFIGS:
                self.step(f'captures with -Ddc:Verify=100 ({config})', self.ddc_verify_captures, config,
                          needs=[('engine', config), *((name, config) for name in CAPTURED_IN_PLACE)],
                          runs=[self.ddc_verify_label(name, kind, config) for name in CAPTURED_IN_PLACE for kind, _, exact in CAPTURE_KINDS if exact])
            self.step('assets cook --verify', self.cook_verify, needs=[('engine', 'Development'), *templates_built])
            self.step(f'package {HEADLESS_TEMPLATE} (Release-Headless)', self.package, HEADLESS_TEMPLATE, 'Release-Headless',
                      needs=[('generate', HEADLESS_TEMPLATE)], makes=[(HEADLESS_TEMPLATE, 'Release-Headless')])
            self.step(f'cooked types and queries of the package, {HEADLESS_TEMPLATE} (Release-Headless)', self.cooked_queries, HEADLESS_TEMPLATE,
                      'Release-Headless', needs=[('engine', 'Development'), (HEADLESS_TEMPLATE, 'Development'), (HEADLESS_TEMPLATE, 'Release-Headless')])
            self.step(f'packaged smoke run, {HEADLESS_TEMPLATE} (Release-Headless)', self.packaged_smoke, HEADLESS_TEMPLATE,
                      'Release-Headless', needs=[(HEADLESS_TEMPLATE, 'Release-Headless')], runs=('',))
            self.step('10k data assets and the 10k mount (Development, design targets)', self.design_targets,
                      needs=[('engine', 'Development')])
            self.build_engine('Release')
            self.step('registry benchmarks relative to the reference (Release, pinned)', self.nightly_relative,
                      needs=[('engine', 'Release')])
            self.skip('cold-cache start after a reboot', 'skipped (manual)')

        if self.mode != 'quick':
            # After the mode's last editor or game run: it judges what they all left.
            self.step(self.SYNC_LOADS_STEP, self.sync_load_runs)
        self.step('git status', self.git_status, status_before)
        self.unnamed_steps()
        return self.summary(time.monotonic() - started)

    def summary(self, seconds):
        failed = [r for r in self.results if r[1] in ('FAILED', 'not run')]
        print()
        print(f'{"Step":<42} {"Result":<16} {"Time":>9}  Detail')
        print('-' * 120)
        for name, status, step_seconds, detail in self.results:
            time_text = f'{step_seconds:7.1f} s' if step_seconds is not None else ''
            print(f'{name:<42} {status:<16} {time_text:>9}  {detail}')
        print('-' * 120)
        if self.timings:
            print('Timings (for the commit message):')
            for what, text in self.timings:
                print(f'  {what}: {text}')
            for what, files, records, scan_ms, waited_ms in self.initial_scans:
                print(f'  initial scan, {what}: {files} files, {records} records, {scan_ms:.1f} ms; BuildWorld waited {waited_ms:.1f} ms')
            if not self.initial_scans:
                print('  BuildWorld: no host logged "[assets] initial scan:"')
        verdict = 'FAILED' if failed else 'passed'
        counts = f'{len(self.results) - len(failed)} of {len(self.results)} steps ok or skipped'
        print(f'verify {verdict}: {counts}, {seconds / 60.0:.1f} min')
        return 1 if failed else 0


def parse_options(argv=None):
    """The command line's options (default sys.argv)."""
    parser = argparse.ArgumentParser(description='The engine\'s merge gate (FRT.bat verify).')
    group = parser.add_mutually_exclusive_group()
    group.add_argument('--quick', action='store_true', help='build Development, its Core-Test and the lints')
    group.add_argument('--nightly', action='store_true', help='everything, and the long checks')
    group.add_argument('--update-goldens', action='store_true',
                       help='write the registry\'s golden dumps again from FRT.bat assets, show the diff, run nothing else')
    parser.add_argument('--perf-ref', metavar='COMMIT', help='--nightly: the benchmark reference (default: the merge-base with main)')
    parser.add_argument('--perf-cpus', metavar='SET', help='--nightly: the benchmarks\' CPU set (auto, all, 0xFFFF, 0-15)')
    parser.add_argument('--perf-accept', metavar='PATTERNS', action='append',
                        help='--nightly: figures the branch is knowingly slower in, accepted (Figure or Suite.Test.Figure '
                             'fnmatch patterns, comma-separated; quote them in the merge message)')
    parser.add_argument('--record-baselines', action='store_true', help='record the captures as the baselines')
    parser.add_argument('--baselines', metavar='DIR', help='the baselines (default Local/Verify/Baselines)')
    parser.add_argument('--pt-tolerance', metavar='RMSE', type=float, default=PATH_TRACED_TOLERANCE,
                        help=f'the relative RMSE a path-traced capture may differ by ({PATH_TRACED_TOLERANCE:g})')
    parser.add_argument('--visible', action='store_true',
                        help='show the editor and game windows (-Automation:Visible=1), still never activated')
    parser.add_argument('--steps', metavar='PATTERNS', action='append',
                        help='run only the steps of the mode these fnmatch patterns name (case-sensitive, comma-separated or the '
                             'option given again), besides the generates, the builds and git status; a pattern that names no step '
                             'of the mode fails the run; not with --record-baselines or --update-goldens')
    options = parser.parse_args(argv)
    # A recording swaps a configuration's whole baseline directory in once its captures recorded (store_baselines): with some
    # captures left out it would delete the others' baselines, which are this machine's and in no repository. The update
    # mode runs no step, so --steps would be ignored there without a word. Checked first: VerifyTest.py tells by this
    # refusal, beside a tolerance that is refused either way, that FRT.bat verify forwarded every --steps whole, by the
    # patterns it names (repr: a pattern cut, merged or with a caret left in reads differently).
    if options.steps and (options.record_baselines or options.update_goldens):
        parser.error(f'--steps runs some of the gate\'s steps (here {", ".join(repr(p) for p in step_patterns(options.steps))}); '
                     '--record-baselines and --update-goldens need all of theirs')
    # No capture passes under one (nor under a NaN), after all the builds and tests a run makes first.
    if not options.pt_tolerance >= 0.0:
        parser.error(f'--pt-tolerance: {options.pt_tolerance:g} is no relative RMSE (0 or more)')
    return options


def main():
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')
    options = parse_options()
    if options.update_goldens:
        return Gate(options).update_goldens()
    return Gate(options).run()


if __name__ == '__main__':
    sys.exit(main())
