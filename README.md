# FRTEngine2

A small experimental 3D engine built on Direct3D 12 and DirectX Raytracing (DXR). The project is Windows-only and targets 64-bit builds.

---

## Systems

| System | Description |
|---|---|
| **Renderer** | D3D12 renderer on NVIDIA's nvrhi, with a raytracing pipeline (DXR). A D3D12 backend owns the device, the swap chain and the back buffers; `CDevice`, `CBarrierBatch` and `CPipelineLibrary` add bindless slots, uploads, barriers and every program on nvrhi (see *Renderer on nvrhi* below). |
| **Raytracing** | Path-traced direct + indirect lighting. Next-event estimation (NEE) over a unified light list (Point, Directional, AreaQuad, Sky) with multiple importance sampling (balance heuristic) against BRDF samples. Emissive surfaces are lit via the bounce path. Russian-roulette termination; runtime-tunable samples-per-pixel and max-bounce depth. |
| **Portal pre-filter** | Analytic ray-vs-quad test (rectangular and ellipse portals) that rejects sky-NEE shadow rays before any TLAS dispatch. Portals are placed in the scene as a `Comp_Portal` entity component (with `GeometryScript`-generated visualization quads). The pre-filter is toggleable at runtime; per-portal counters and a thesis E[K] metric track its effectiveness. |
| **World / Entity** | Scene graph built around a `CWorld` that owns a flat list of `CEntity` objects. Worlds drive per-frame `Tick` and `Present` calls. Entities carry names and a transform editor is available in-game. |
| **Acceleration Structures** | Automatic bottom- and top-level AS construction and update for raytracing, driven by the world each frame. A multi-section model's BLAS holds one geometry per section, every geometry hit through the one hit group (the shader finds the section by its geometry index), and since asset manager M9b the models that draw one mesh with equal opacity share one BLAS, built from one queue at most `[Assets] BlasBuildsPerFrame` a frame. |
| **Camera** | First-person camera with view/projection matrix management. |
| **Materials & Shaders** | Materials are `frt.Material` assets (`.frt` documents, built and loaded by the asset manager since M7; a model's imported materials too since M9a) that game code asks for like any other asset, by an `FRT_ASSET` constant, and their images are `frt.Texture` assets (built, cooked and written into the GPU through DirectStorage since M8); HLSL shaders are compiled at runtime via the in-process `IDxcCompiler`. |
| **Model / Mesh** | Models are `frt.Model` assets since M9a: a glTF's Translate step runs Assimp once per source change in the asset pipeline, the `Mesh`, `Model` and `Material` builders cook the result, and the renderer's `GpuGeometry` pool has DirectStorage write each drawn mesh into placed buffers; since M9c a Blender `.blend` is a model too, exported by Blender itself, headless, and translated by the same glTF code (and a Photoshop `.psd` or a Krita `.kra` or `.ora` is a texture); plus a procedural **GeometryScript** path for runtime mesh generation (used for portal visualization and test scenes), whose meshes (`MakeMesh`, `SRenderModel::FromMesh`) are transient assets. |
| **Input** | Platform-abstracted input system (Win32 backend). Raw key and mouse events, plus input actions and maps as assets (`frt.InputAction`, `frt.InputActionMap`) that a game evaluates with `CInputMapEvaluator`. |
| **Math** | `Vector2`, `Vector3`, `Transform`, and general math utilities on top of DirectXMath. |
| **Memory** | TLSF-based general allocator, a pool allocator, and reference-counted smart pointers (`TRefShared` / `TRefWeak`). The pool counts its bytes (current, peak, a high-water callback) and logs use from a thread that does not own it. |
| **Strings** | UTF-8 text throughout: `FString` (owned, 22 bytes inline), `FStringView` (borrowed) and `FStringLiteral` (static names) share one read-only API for searching, comparison (exact, Unicode case-folded or ASCII-only), splitting and parsing; `FString` adds editing and formatting. `FWideString` is only a UTF-16 buffer for the call into the OS. `frt::unicode` holds the codecs and the character tables generated from the Unicode Character Database; `frt::platform` gives the command line, environment and files in UTF-8. See [Strings and text](#strings-and-text). |
| **Assets** | Data is reflected `.frt` YAML documents, read and written through one parser and one canonical emitter (`Reflect/DataTreeYaml.h`, `Reflect/DocumentIO.h`); materials are such documents since M7, and the generated JSON Schema under `Schemas/` gives IDEs auto-completion for every `.frt` type, materials included. The legacy readers (`.frtmat.yml`, `.frtinputmap`, `.frtinputaction`) survive only to migrate old projects (`FRT.bat assets migrate`). `EnginePaths` centralizes well-known directory lookups (content, profiling output, etc.). |
| **Asset foundations** | The base of the asset manager being built (milestone M0; [Docs/Assets.md](Docs/Assets.md)): asset GUIDs and 64-bit ids, frozen hashes (XXH3 for ids, BLAKE3-160 for content and cache keys), the canonical key writer, zstd, segment-aware path globs (`CPathGlob`), and the `frt::platform` file layer - file identities, directory listings, atomic writes, stable reads for hashing, the Recycle Bin, volume info, virtual memory - implemented for Windows behind interfaces. M1 added `AssetTool` (the asset system's command line), an engine-owned worker pool, the machine-wide derived-data cache with per-project build state, and its first client: compiled shaders are cached, so a warm start compiles none. M2 added one file watcher, M3 the asset registry (a catalog of every mount for queries). Since M4 every asset's identity is the GUID in its committed `<file>.meta`: the editor that owns a project creates, restores and re-GUIDs metas through each mount's VCS provider (Git or None), and `Schemas/Migrations.yml` records the content migrations a repository has had. M5 added reflection: Core and the game module declare reflected types, which the engine registers before the asset stage (game module ABI 8); `.frt` data assets and data tables (CSV tables too) are gathered into per-type columns with every field searchable; rows keep stable ids (pins, aliases, an opt-in id ledger); a schema lock and a generated JSON Schema keep files and code honest; and the editor's read-only Data Browser shows it all with nothing loaded. |
| **Delegates, log, diagnostics** | `TFunctionRef`, `TUniqueFunction` and `TMulticastDelegate` (handles, safe changes while broadcasting, release of a game module's subscriptions); window and input events use them. A minimal `log::` with categories and levels, and structured `SDiagnostic`s with stable codes. |
| **ImGui** | Dear ImGui is integrated for debug UI in non-headless builds. Includes live raytracing sliders, transform editor, stats panel, and frame-stat overlays. Press `I` to toggle the entire UI on/off. |
| **Profiling** | GPU timestamps via PIX-named scopes (`CGpuProfiler`), wave-coalesced ray counters via a UAV ring (`CRayCounters`), an analytic scene-descriptor snapshot (per-portal world area + screen coverage), and a rolling per-frame metrics aggregator. A profiling-session driver sweeps a cartesian product of render settings (spp × bounces × Russian-roulette depth × portal on/off) and exports one `.txt` (settings + scene snapshot) and one `.csv` (every measured frame) per configuration under `<project>/Local/Profiling/<session>/`. A Python analysis package (`Tools/Analysis/` — see its own README) parses the output for plots, summary tables, and cost-model validation. CPU scopes (`FRT_CPU_SCOPE`) record per thread; the Stats panel shows the last frame's. |

### Architecture

```
Editor.exe / Launcher.exe   hosts: own the loop, the worlds, the views
        │  load a project's game module (-Project=<.frtproject>); Release links it in
        ▼
MyGame.dll (game module)    GameInstance: BuildWorld, BeginPlay, Tick, EndPlay
        │  both link
        ▼
Core.dll                    CEngine (window, renderer, input, UI, config),
                            CWorldScene, CRenderer + CRenderView, CDebugTools
```

- **`CEngine`** starts and stops every subsystem explicitly, in dependency order, and provides the frame (`BeginFrame` … `RenderFrame`). It knows nothing about worlds or games: the hosts own those and call the game as a service.
- **Games are modules, in projects of their own.** A game lives in its own directory and repository, outside the engine (see [Projects](#projects)). `FRT_IMPLEMENT_GAME_MODULE(MyGame)` turns its DLL into a game module; `CGameModule` loads it and checks its ABI. Neither host is built per game: in Release a game is its own executable instead, the launcher's code with the game and the engine linked in.
  - **ABI version 8** (`FRT_GAME_API_VERSION`, asset manager M5) adds reflection: a game registers its data types in an optional `static void RegisterTypes (SGameTypeRegistrar&)` on its game class, and the reflection descriptors and reference types (`TAssetRef`, `TRowRef`, ...) join the module ABI. **Migration from 7: rebuild your game module; `RegisterTypes` is optional**, and nothing in a version-7 game's sources needs an edit (the frozen v7 templates, built with the engine until version 9, proved it). A module built for 7 is refused at load with a message asking for that rebuild.
  - **ABI version 9** (asset manager M6) opens the asset runtime to game code: `SGameContext` gains `Assets` (the asset manager), `WorldAssets` (the load set of the world being built or played) and `ModuleAssets` (the module's own set), and `SGameTypeRegistrar` gains `AssetTypes`, `Importers`, `Builders` and `Validators`, each registering one object with `Add` (game asset types are refused until version 10). **Migration from 8: rebuild your game module; `SGameContext` gained `Assets`, `WorldAssets` and `ModuleAssets`; nothing to edit** (the frozen v8 templates, built with the engine until version 10, proved it). A module built for 8 is refused at load with a message asking for that rebuild.
  - **ABI version 10** (asset manager M9a): models, meshes and materials are assets in game code. `Comp_RenderModel::Model` (so `CEntity::RenderModel->Model`) is an `assets::TAssetPtr<graphics::SRenderModel>`; payloads are read-only (`TAssetPtr` hands out `const` payloads): `SRenderModel` is `{ TAssetHandle<SMesh> Mesh; TAssetSpan<TAssetHandle<SMaterial>> Materials; }`, `SMesh` holds `TAssetSpan` streams and its `Sections`, and `SMaterial` names its textures by id (`TSoftAssetRef<STexture>`); its texture paths, `SourcePath`, `Version`, `RuntimeIndex` and raster-state members are gone. `SGameTypeRegistrar::AssetTypes` accepts game asset types (their slots are CpuData) and `IAssetType` joins the ABI.
  - **Migration from 9: source edits** (the frozen v9 templates, built with the engine until version 11, proved the first two): (1) drop `memory::NewShared<SRenderModel>(...)` around `SRenderModel::FromMesh` and `LoadFromFile`: both return the handle; (2) drop `LoadFromFile`'s texture-override argument (`LoadFromFile(path, Context.Materials)`): the content step below writes the override into the model's material document; (3) code that read or changed a model's `Vertices`/`Indices`/`Sections`/`GeometryVersion`, changed a material it was handed, or set a texture path: payloads are read-only; make a new mesh with `FromMesh(MakeMesh(vertices, indices), material)` and author materials as `.frt` documents (a material made in code: version 11's edit 3); (4) `CMaterialLibrary::ForEachMaterial` is removed. A game importer's `Translate` needs no edit: the build service runs `Translate` as a step of its own, where `IBuildContext::GetUpstream` answers `Missing` with `BUILD001` (as `GetIntermediate` does) and a returned `NeedInputs` fails with `BUILD001`, only for an engine importer whose row names one (`Model.Gltf`); a game builder that calls its importer's `Translate` itself hands it the builder's own context, whose `GetUpstream` answers as any builder's (no layout or vtable changed).
  - `LoadOrCreateMaterial` and `LoadFromFile` kept working in version 10, returning `TAssetPtr`s, and are gone in version 11: inside `BuildWorld` they loaded with the world, anywhere else each was one synchronous load (`LOAD002` under `SyncLoadPolicy=Fail`); a path outside the project's and the engine's `Content/` mounts loaded nothing (`LOAD001`); a non-empty caller default for a material that exists was no longer applied: `MIG002` named the fields to write into its document. The version-10 way: `FRT_ASSET` constants, `Context.WorldAssets.Preload({...})`, `WaitUntilComplete()`, then the handle; version 11's note says how to take it (`Context.Assets.LoadNow<SRenderModel>(...)`, which `Templates/Demo` shows).
  - **Content, in this order:** (a) record the material uses on the engine you have now (M7 or M8), with your unedited version-9 module (`-Assets:RecordMaterialUses=<file>`; a project made from the Demo template whose `BuildWorld` loads Demo's models as Demo does may use this engine's `Core-Test/Assets/Golden/MaterialUses-Demo.txt` instead); (b) on this engine, `FRT.bat assets migrate --all --material-uses=<file>`; (c) the source edits and a rebuild. Until `model-materials` has run, the project opens read-only (`MIG001`) and its models draw their imported materials, not their `_mat<N>` files.
  - A module built for 9 is refused at load with a message naming the current version's note; that note says to follow this one first.
  - **Within version 10, M9c appended**, and version 11 keeps, additions to what Core hands game code, with no rebuild of a version-10 module needed: `IBuildContext::RunTool` and `HasTranslate` at the end of its vtable (a version-10 module never calls them; a game builder that calls `RunTool` gets `Missing` with `BUILD001`, since the external tools are Core's), and `SAnalyzeContext::Mounts` (the registry's mount table) after `Timings` (40 to 48 bytes), as the ABI's rule lets a context Core hands game code grow: by appending members a game type may ignore, each pinned at its offset (`Core-Test/Engine/GameModuleAbiTest.cpp`). The registry makes every context a game importer reads, so a module built before M9c finds every member where it was. Game code passes the context it is handed on by pointer (`In.Context`) and never copies one or makes its own. M10 appended the same way: `IBuildContext::GetSubAssetRenames`, and at the end of `ICatalog`'s vtable `ForEachBundleMember`, `ForEachPrimary`, `GetPrimaryId`, `GetView`, `ForEachOmittedBundleMember` and `HasPathLookup`; the first four are pure, so a class of your own that implements `ICatalog` (a test's) must define them.
  - **ABI version 11** (asset manager M10): the last path-based façades are gone. `SGameContext` loses `Materials` and `InputActions`; `CMaterialLibrary`, `LoadOrCreateMaterial`, `SRenderModel::LoadFromFile`, `CInputActionLibrary`, `LoadOrCreateAction`, `LoadOrCreateActionMap`, `CInputActionMap` and `ReadFlyCameraInput` are removed. Input actions and maps are assets (`.frt` documents of `frt.InputAction` and `frt.InputActionMap`).
  - **Migration from 10.** *Content first:* on this engine run `FRT.bat assets migrate --all`. It turns every `.frtinputaction` and `.frtinputmap` into a `.frt` with the same GUID. Until it has run, the project opens read-only (`MIG001`) and its input maps do not load. Review each `KindOverride` it reports: the map and the action disagreed about Button or Axis, and the map's kind was kept. An action that had no file gets one. Actions are now listed in name order.
  - *Then the source edits:*
    1. `Context.InputActions.LoadOrCreateActionMap(path)`: name the map with `FRT_ASSET("<guid from its .meta>", "/Project/Input/<Name>.frt")`, load it in `BeginPlay` with `Context.WorldAssets.Preload({ Map })` and `Context.WorldAssets.WaitUntilComplete()`, keep an `input::CInputMapEvaluator` made from `Context.Assets.LoadNow<input::SInputActionMapData>(Map)` (it waits for nothing after the preload, and unlike `TryGet` it also gives a map that did not load, whose actions then come once its file is repaired), and call its `Evaluate(Frame.Input.Device)` once per `Tick` before reading it: the engine no longer evaluates maps, and a missing map is no longer created. Call it in a `Tick` whose `Frame.Input.Device` is null as well: that releases every held action. `OnActionEvent` is gone: read `bPressed` and `bReleased` from the action's state. `ReadFlyCameraInput` is now game code: copy it, with its include of `Input/InputSystem.h`, from `Templates/Demo/Source`. Includes: `Input/InputActionData.h`, `Input/InputMapEvaluator.h`, `Assets/AssetRefConst.h`, `Assets/Manager/AssetManager.h`, `Assets/Manager/LoadSet.h`.
    2. `SRenderModel::LoadFromFile(path, Context.Materials)`: an `FRT_ASSET` constant, `Context.WorldAssets.Preload({ ... })`, `WaitUntilComplete()`, `Context.Assets.LoadNow<graphics::SRenderModel>(Ref)`. As with the map, `LoadNow` also gives a model that did not load, as `LoadFromFile` did: its entity shows it once its file is repaired. `TryGet` gives an empty handle then, and the entity stays without its model until the world is built again; a version-10 game that takes its models or materials with `TryGet`, as version 10's Demo did, compiles as it is and is better changed too.
    3. `Context.Materials.LoadOrCreateMaterial(path, default)`: the same with `Context.Assets.LoadNow<graphics::SMaterial>(Ref)`; until a material that did not load is repaired, its meshes are drawn in a neutral grey. Write a non-default caller default into the material's `.frt` (`MIG002` named the fields in version 10). For a material with no file use `Context.Assets.RegisterTransient<graphics::SMaterial>(std::move(Material), { "<your generator>", <hash of its inputs> })`.
    4. Drop the includes of `Input/InputActionLibrary.h` and `Graphics/Render/MaterialLibrary.h`; a file that names `graphics::SMaterial` without `Graphics/Model.h` includes `Graphics/Render/Material.h` itself. Then rebuild.
  - A module built for 10 is refused at load with a message naming this note. From an older version, follow each version's note in order; material uses are recorded on the M7 or M8 engine (version 10's note, step (a)): this engine cannot record them.
- **Views.** The renderer draws any number of `CRenderView`s per frame — each with its own histories, size and render mode — from one shared scene. The launcher draws one straight into the swap chain; the editor draws its viewports into textures shown by ImGui.
- **Editor frame.** Queued commands are applied first; panels then draw and report what happened as plain data, from which the editor routes camera and game input; the world updates; the visible viewports render. Play mode runs the game on a clone of the edited world with a fresh game instance, dropped on Stop.

### Build configurations

Each configuration is a build type and a target, e.g. `Development-Default`:

| Build type | Code | Linking | Asserts, developer tools | For |
|---|---|---|---|---|
| **Debug** | unoptimized, debug runtime, Edit and Continue | DLLs: Core, the game module and every third-party library | on | stepping through code |
| **Development** | optimized, full debug information | DLLs, like Debug | on | day-to-day work |
| **Release** | optimized | one executable: Core, the game and every library built from source statically linked, static runtime. Only DXC, the D3D12 Agility SDK runtime and DirectStorage's runtime (`dstorage.dll`, `dstoragecore.dll`) ship beside it; a Release-Headless package carries DirectStorage's alone | off | shipping and profiling; no Editor |

- **Default / Headless** — `Default` includes the full rendering stack; `Headless` strips the window and renderer (useful for server or unit-test builds).
- The engine's binaries land in the engine's `Binaries/Win64`, a game's in its project's: named `<Project>-<Configuration>` (plain names for `Release-Default`, the shipping build) and `<Library>-<BuildType>` for third-party libraries, so configurations never overwrite each other. Every project using an engine checkout shares its binaries.
- In Debug and Development each module is its own DLL, so changing one rebuilds and relinks only that module. Hosts load the game module from a copy (`<project>/Binaries/Win64/HotReload/`), so it can be rebuilt while the editor or launcher runs - and both reload it: build the game project (in Visual Studio, or `FRT.bat build` in the project) and within a quarter of a second the editor stops play, has the new build rebuild the edit world and carries on (the launcher rebuilds its world and begins play again). A build that does not load leaves the host running without a game until one that does. Code can also be patched in place: Visual Studio's Hot Reload in Debug (it needs Edit and Continue information), Live++ in Debug and Development.
- The D3D12 debug layer is on by default in Debug only; `FRT_D3D_DEBUG=1` (or `0`) in the environment turns it on (or off) in Debug and Development.
- For GPU captures in PIX, Debug and Development load PIX's capturer before the device is made when `HART_PIX_CAPTURER` in the environment names it (the full path of `WinPixGpuCapturer.dll`); PIX's window then attaches to the running process. The Zed task "FRT: run Editor under PIX" sets it (`Tools/Hart/HartProject.py run --under pix`).
- Code tests the build type through `Core/Source/BuildConfig.h` (`FRT_BUILD_DEBUG`, `FRT_BUILD_DEVELOPMENT`, `FRT_BUILD_RELEASE`, `FRT_MONOLITHIC` and the switches derived from them), never `_DEBUG` or `NDEBUG`.

### Strings and text

Text is UTF-8 everywhere: the engine and every game build with `/utf-8`, and every executable runs with the UTF-8 process code page, so a narrow literal is UTF-8 text. UTF-16 exists only at the call into the OS. The types are in `Core/Source/Containers/` (`String.h`, `StringView.h`, `WideString.h`):

| Type | For |
|---|---|
| `FString` | owned text: members, return values, anything built at run time. 22 bytes inline, longer text on the heap; `FString::Format` takes `std::format` syntax |
| `FStringView` | parameters, and text borrowed while a call runs: pointer and length, not NUL-terminated (`%.*s` in printf-style calls, never `%s`) |
| `FStringLiteral` | names that outlive their users and are read as C strings: profiler scopes, component and enum names, archive keys |
| `FWideString` | a UTF-16 temporary for one OS, D3D12 or DXC call: `Object->SetName(ToWide(Name).CStr())`. Never stored, never in an API |

- **At the OS.** `ToWide(Text)` into a `*W` function, `FString::FromWide(...)` out of one. Paths stay `std::filesystem::path`, which is UTF-16 already: `Text.ToPath()` (`TryToPath()` for text from hand-edited files) and `FString::FromPath(Path)`, never `path.string()` or `path(Text.CStr())`. `frt::platform` (`Platform/Platform.h`) already wraps the common calls in UTF-8 - command line, environment, `ReadFileText` / `ReadFileBytes` / `WriteFileText`, system error messages - so prefer it to calling Win32 yourself, and never call an `*A` function.
- **Byte indices.** Lengths and positions are bytes, as UTF-8 stores them; a position inside a code point's UTF-8 sequence asserts in Debug and Development. `CodePoints()` iterates code points and `CountCodePoints()` counts them, which is not always what a reader sees as characters: an emoji with a skin tone, a flag or a letter with a combining accent is several code points, and a position between them is a valid boundary. `Truncate(MaxBytes)` cuts without splitting such a sequence.
- **Case.** Every function that looks for or compares text takes an `ESearchCase` template argument (the few that are exact by design, such as the character-set functions `FindFirstOf` and `SplitAny`, are listed at `ESearchCase` in `Containers/StringFwd.h`): `CaseSensitive` (the default; byte-exact), `IgnoreCase` (Unicode simple case folding, the same in every locale) or `IgnoreCaseAscii` (A-Z only: INI keys, command-line switches and enum names, matched as Premake's scripts match them): `Key.Equals<ESearchCase::IgnoreCaseAscii>("Name")`. Maps keyed by text are in `Containers/StringMap.h`: `TStringMap<T>`, `TStringMapIgnoreCase<T>`, and `TPathMap<T>`, which ignores case as NTFS does (each BMP letter upper-cased with the OS's own table, as `CompareStringOrdinal` compares; neither Unicode's case folding nor its uppercase, so `ı`/`I` and `ς`/`Σ` stay apart) but compares everything else as written, `/` and `\`, `.` and `..` included, so every key and every name looked up must be what `FString::FromPath(Path.lexically_normal(), EPathStyle::Generic)` makes of its path; a lookup by view or literal does not allocate.
- **Unicode.** Bytes are UTF-8 by contract, not checked on construction: every decoder reads an ill-formed sequence as U+FFFD. Text from Windows is kept as WTF-8, so even a file name with an unpaired surrogate survives the round trip. `frt::unicode` (`Unicode/Unicode.h`) has the codecs and the character properties and case mappings, generated from the Unicode Character Database by `Tools/Unicode/GenerateUnicodeTables.py`; [its README](Tools/Unicode/README.md) describes moving to a new Unicode version.
- **Third-party text.** ImGui and yaml-cpp are UTF-8 already: `UI/ImGuiString.h` edits an `FString` in place, `Assets/Yaml/YamlString.h` converts nodes. Assimp opens models and their side files through `AssimpRecordingIo`'s I/O system (only Translate imports a model), stb its images through `_wfopen_s`, so neither depends on the code page. The debugger shows all four types as text (`Core/Debugger/Visualizers/StringTypesVisualizer.natvis`).
- **Tooling.** `FRT.bat` and the Premake scripts take any path - a project in `D:\Ігри 游戏`, a user name in any language, `FRT_USER_DATA_DIR` anywhere - because the vendored `premake5.exe` runs with the same UTF-8 code page ([its VERSION.txt](ThirdParty/premake-5.0.0-beta2-windows/VERSION.txt) says how it was given it; do the same to a newer one). Premake's Lua strings are UTF-8 bytes, so `string.lower` and the patterns' `%a` and `%w` know only ASCII, as `IgnoreCaseAscii` does: `Premake/project.lua` reads and writes the INI files exactly as `Config/IniFile.h` does. While `FRT.bat` runs, its console is switched to UTF-8, so that its output and the tools it starts show paths as written.
- **On screen.** The UI font (`UI/ImGuiFonts.h`) is Roboto - Latin, Greek, Cyrillic - with fallbacks merged into the same ImGui font: Noto Sans CJK (every CJK Unified Ideograph, kana, Hangul, and the CJK sets' symbols), Noto Emoji (monochrome) and Noto Sans Symbols 2, each drawn at Roboto's em size. ImGui rasterises a glyph when it is first drawn, so the atlas holds only what has been on screen; a character no font has shows as U+FFFD. ImGui places glyph by glyph and shapes nothing: scripts that need shaping (Arabic, the Indic scripts), right-to-left text and emoji sequences (flags, skin tones, ZWJ families) show as their separate parts. [`Core/Content/Fonts/README.md`](Core/Content/Fonts/README.md) lists what each font covers and how `Tools/Fonts/SubsetFonts.py` cut the fallbacks from their releases.
- **Checking.** What the compiler cannot catch - narrow text into a std, Win32 or third-party call that opens a file (`YAML::LoadFile(Path.string())`, `stbi_load(Name.CStr(), ...)`), `std::string` or `wchar_t` outside the boundary code, the CRT's locale-dependent parsing - `python -I Tools/Lint/CheckStrings.py` finds, in every engine, editor, launcher, template and Core-Test source. It lists the files allowed each exception and why; run it before committing code that handles text.

---

## Requirements

- **OS:** Windows 10 / 11 (64-bit)
- **Compiler / IDE:** Any toolchain [supported by Premake5](https://premake.github.io/docs/using-premake) will work. A convenience script is provided for **Visual Studio 2022** (with the *Desktop development with C++* workload); scripts for other targets do not exist yet.
- **MSBuild / MSVC**_(if applicable)_**:** Toolset **v143** (ships with VS 2022) or later; the code uses **C++20** features.
- **Windows SDK:** **10.0.19041.0** or later — the minimum version that defines `D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_STRUCTURE` (Windows 10 SDK 2004, May 2020). This is enforced in the generated project files.
- **GPU:** Any D3D12-capable adapter; DXR (raytracing) requires a GPU that supports DirectX Raytracing Tier 1.0 or higher (e.g. NVIDIA Turing / AMD RDNA2 and later)
- **Python 3.11 or newer** for the tools: `FRT.bat verify` and the code style check ([Docs/CodeStyle.md](Docs/CodeStyle.md)), which installs its pinned clang-format and tree-sitter once, into a per-user virtual environment: the one download.
- **Nothing else.** Every dependency the engine builds with is vendored in `ThirdParty/`, and the libraries it links are built from source as part of the solution: no package manager, submodules, network or install step.

---

## Setup

### 1. Set up the engine

Once per checkout, run **`Setup.bat`** (double-click is fine), the same as `FRT.bat setup`. It registers the checkout for this user under the name in `Engine.frtengine` (`FRTEngine2`), which is how projects find a shared engine, and generates `FRTEngine2.sln`: the engine's own projects, no game. It also turns on the pre-commit hook, which checks asset metas and lays out and checks the C++ style of what you commit ([Docs/CodeStyle.md](Docs/CodeStyle.md)).

Open it, build **Development-Default | Win64** and start the **Editor** (the startup project). Without a project it opens the **project manager**: your recent projects, **Open Other...** for any `.frtproject` file, and **New Project** to create one from a template. Opening a project builds it if it has not been built, starts an editor for it - its own engine's, which need not be this one - and closes the manager; **File → Switch Project** in the editor comes back to it. A build that would have to relink the engine the manager itself runs from (after pulling engine changes, say) cannot happen while it runs: the manager then offers to close and finish the build in a console, which opens the project when done.

### 2. Projects

A project is a game in a directory of its own - its own git repository, never inside the engine's:

```
MyGame/
  MyGame.frtproject     [Project] Name=MyGame, Engine=<which engine>: committed, nothing machine-specific in it
  Source/               the game module's code
  Content/              its assets, each with its committed .meta (its GUID)
  Schemas/Migrations.yml
                        the content migrations it has had (FRT.bat assets migrate --all)
  Config/Game.ini       its configuration (over the engine's Core/Config/Engine.ini)
  FRT.bat               runs its engine's FRT.bat for it
  GenerateProjectFiles.bat
  MyGame.sln            generated; with Binaries/, Intermediate/ and Local/, not committed
  .gitignore            the engine's Templates/Common/.gitignore, as it was when the project was made
```

`FRT.bat new` makes the repository and adds all files; the first commit is yours. What is generated (`MyGame.ProjectModel.json`, `.clangd`) and what the editor writes beside a file for a moment (`.*.tmp`) belongs in no commit. An older project may lack the lines for them: take them over from the engine's `Templates/Common/.gitignore`, and `git rm --cached` takes out what is committed already.

Its engine is one of two, chosen when it is created:

| Layout | `Engine=` | For |
|---|---|---|
| **Shared** (default) | the engine's registered name, `FRTEngine2` | one engine checkout for any number of projects; everyone working on the game registers their own checkout under that name (`Setup.bat`) |
| **Embedded** | `Engine`: a git submodule in `MyGame/Engine/` | a game that pins, or changes, its own engine; clones with `git clone --recursive` |

A project kept inside an engine checkout (like the templates in `Templates/`) needs no `Engine=`: it uses the engine it is in. `FRT_ENGINE_DIR` in the environment overrides all of these (CI, scripts).

A project's solution, `MyGame.sln`, has two run targets next to the engine's projects (in an **Engine** folder), and the game, the engine and the editor are debugged as one:

- **Editor MyGame**, the startup project, builds nothing itself and opens the game in the editor. Headless configurations have no editor, so there it runs the game in the launcher; in Release it runs the game itself, `MyGame/Binaries/Win64/MyGame.exe`.
- **MyGame**, the game, runs the game: in the launcher, or in Release as its own executable.

Each builds what it runs first. The engine's project files stay in the engine and are the same for every solution, so moving between projects never rebuilds the engine.

Code shared between projects is not supported yet; `Core/Source/Project/Project.h` describes the descriptor key reserved for it.

### 3. The command line

`FRT.bat` in the engine does everything the project manager does; a project's own `FRT.bat` runs its engine's for that project. `FRT.bat --help` lists every command and option.

| Command | Does |
|---|---|
| `FRT.bat setup` | registers the engine, turns on the pre-commit hook (unless `--hooks=off` turned it off) and installs the style tools, gives hashed text files LF in this working tree (checking out again only files whose line endings alone differ; it refuses on uncommitted changes), and generates `FRTEngine2.sln`. It also writes the IDE hints for `.frt` files: VS Code's `.vscode/settings.json` (`files.associations` `*.frt` -> `yaml`, `yaml.schemas` -> the schema) and JetBrains' `jsonSchemas.xml` (`.idea/` and Rider's `.idea/.idea.<Solution>/.idea/`); the engine's point at `Schemas/frt.schema.json`. `FRT.bat setup` in a project (its `FRT.bat` passes `--project`) and `FRT.bat new` write the project's, pointing at `Local/Schemas/frt.schema.json`, copied from the engine's committed schema until `FRT.bat assets schemas` writes the project's own. JetBrains IDEs need `*.frt` mapped to YAML once per installation |
| `FRT.bat setup --hooks` | only turns on the pre-commit hook for this clone or `--project`'s (`core.hooksPath`; `--hooks=off` turns it off, and a later setup leaves it off; another tool's `core.hooksPath` is left alone): asset and meta pairs, duplicate GUIDs, portable names, `BUILD003`, a quick validate, and the C++ style of the staged files, laid out whole and staged again, with new names checked ([Docs/CodeStyle.md](Docs/CodeStyle.md)). The clone's own `pre-commit`, `pre-push`, `post-checkout`, `post-commit`, `post-merge`, `prepare-commit-msg`, `commit-msg`, `pre-merge-commit`, `pre-rebase` and `post-rewrite` and Git LFS still run; setup names any other hook of the clone, which does not. A later `git lfs install` says "Hook already exists" and exits 2, which is expected: never run `git lfs update --force`, which overwrites the engine's `Tools/GitHooks` |
| `FRT.bat check-line-endings` | only checks those line endings (`git ls-files --eol`) |
| `FRT.bat style` | checks the C++ style of the files the working tree changed (`--fix` lays them out; `--staged` what the hook checks, `--base=<rev>` what CI checks, `<file>...` these files, changed or not, `--all` every file): [Docs/CodeStyle.md](Docs/CodeStyle.md) |
| `FRT.bat assets <verb>` | runs `AssetTool` for the project (or `/Engine` with `--engine`): `help`, `newguid`, `lock`, `ddc stats\|gc\|verify`, the asset registry's `scan`, `status`, `query "<text>" [--cooked[=<target>]\|--cooked-registry=<file>]`, `refs <asset>`, `referencers <asset>`, `explain <file>`, `list-rules`, `dump registry\|asset\|chunk\|cooked-registry\|bundles\|types`, and the meta verbs `validate [paths] [--staged] [--quick] [--fix]`, `fix [paths]`, `scan-code [--fix] [--dry-run]` (what the source code names with `FRT_ASSET`, M11), `new-meta <file...>`, `migrate <step>\|--all [--dry-run]` (what a project behind the engine, `MIG001`, runs first; since M7 its steps include `material-refs` and `documents`, which turn legacy materials (since M10 input actions and maps too) into `.frt` documents, since M8 `texture-colorspaces`, which writes each texture's colour space into its meta (since M9a also from a glTF's material slots), and since M9a `model-materials`, which turns a model's `<stem>_mat<N>.frt` files into overrides of its imported materials, with `--material-uses=<file>` while such files are not migrated) and `resave --metas` (and, for `.frt` documents, `resave --type=<T>\|--redirected [--drop-unknown=Type.Field]`), the verbs about whole files (M11, each with `--dry-run`) `move <asset\|folder>... <to> [--together]`, `duplicate <asset\|folder>... [--to=<path>]` and `delete <asset\|folder>...`, the verbs that change what refers to what (M11, each with `--dry-run`) `replace <asset> <with> [--skip-unwritable]`, `consolidate <asset> <into>`, `fix-hints [paths]`, `fix-references [paths]` and `prune-aliases [assets]`, the type verbs `types [--markdown]`, `schemas [--check]` and `schema-lock [--update]`, `build [--target=<T>] [--determinism-check] [--retry] [query]` (the build service, M6), and cook v0's `cook [--target=<T>] [--loose] [--development-content] [--keep-going] [--verify]`, `why <asset>` and `size [--top=N]` (M6; `size --ddc` since M8); `--json`, `--ci`; see [Docs/Assets.md](Docs/Assets.md) |
| `FRT.bat check-builders` | fails when a builder's sources changed without a new version GUID (`--update` records the hash of a freshly bumped GUID) |
| `FRT.bat verify` | the merge gate: builds, Core-Test, lints, `assets validate --ci` of the engine and both templates, the editor's smoke tests (in place, and with file edits on scratch copies of Demo and of Blank, whose data the inspector edits), automation captures against this machine's baselines, the captures again from an empty and from a warm derived-data cache (identical), the launcher's module reload with Blank's data, Blank's data loaded headless, the Release packages' captures and their smoke runs from the cook, the templates' materials loaded, inspected and cooked (M7), their textures claimed, read back from the GPU against the kernel's golden, reloaded, evicted under budget pressure and cooked, and an owner restart that builds nothing (M8), their models' and meshes' counts, contents read back from the GPU against the kernel's golden, module reloads that upload no cooked mesh again (the rebuilt world's transient meshes are written anew), a model reload and models cooked with no model source in a package (M9a), a mesh's buffers kept through 600 undrawn frames and re-used, then released by the geometry LRU under a lowered budget and written again, and a raster capture at one BLAS build per frame identical to the default (M9b), the DCC importers: `.psd`, `.kra`, `.ora` and `.blend` files saved into a scratch copy of Demo the way Photoshop, Krita and Blender save them, a `.blend` without Blender, a `.blend`'s determinism check and a package with DCC sources cooked (M9c), no synchronous load outside a loading phase in any run, and each package's cooked types and its answers to queries equal to the project's (M10), Core-Test's GPU tests, a clean `git status` (`--quick` for the pre-commit subset, `--nightly` for the long checks: build and cook determinism, `-Ddc:Verify=100` captures, a Release-Headless package, the 10k-asset design targets and the benchmarks against `main`, `--record-baselines` to record new baselines in `Local/Verify/Baselines`, `--update-goldens` to rewrite the registry's golden dumps after a content change, `--steps=<patterns>` to run only the named steps (a pattern naming no step fails), `--visible` to watch the editor and game windows, which are off screen and never take the focus otherwise) |
| `FRT.bat new --name=MyGame` | creates a project in the current directory (`--location=<dir>`) from a template (`--template=Blank` or `Demo`), with a git repository; `--layout=embedded` adds the engine as a submodule (`--engine-url=<repository>` to follow another remote than the engine's `origin`); `--build` builds it as well, `--no-generate` leaves out its solution |
| `FRT.bat generate` | (re)generates the solution - after adding or removing source files |
| `FRT.bat build` | builds the engine, or in a project the game and the hosts (`--config=Debug`, `Release`, `Development-Headless`...; default `Development-Default`) |
| `FRT.bat open` | opens the solution |
| `FRT.bat package` | cooks the project (the game module and AssetTool built in Development, then `assets cook --loose` for the package's target), builds the game in Release and writes it, with everything it runs with, to a directory that runs on any machine - no engine checkout, no sources (`--output=<dir>`; default `<project>\Local\Packaged\MyGame-Win64`; `--config=Release-Headless` for the console build). A failed cook or build ends it before anything is written, so the last package stays whole |
| `FRT.bat clean-compiled`, `clean-all` | removes the binaries and intermediate files; `clean-all` the generated project files too |

In the engine, a command acts on a project given with `--project=<.frtproject file or its directory>`, e.g. `FRT.bat build --project=Templates\Demo`. A command for a project that uses another engine checkout is handed to that engine's `FRT.bat`.

What is written while running is never committed and lives in a `Local/` folder: a project's holds its game's settings, captures, profiling sessions and smoke-test output; the engine checkout's holds the remembered generation options, the editor's layout, input overrides and project manager settings, and what runs without a project write. Only what every checkout on the machine shares is outside them, in `%LOCALAPPDATA%\FRTEngine` (`FRT_USER_DATA_DIR` overrides it): `Engines.ini` (registered engines) and `Projects.ini` (recent projects).

A package is the game and what it reads, and nothing else:

```
MyGame-Win64/
  MyGame.exe, dxcompiler.dll, dxil.dll, D3D12/   the Release executable and its runtime libraries
  dstorage.dll, dstoragecore.dll,                DirectStorage's runtime, which the asset system reads through
  DirectStorage-NOTICES.txt
  MyGame.frtpackage                              marks the package: the game finds everything beside it
  Content/AssetRegistry.bin, Content/Chunks/     the cook's output: the data assets, input maps, tables, materials, textures, models and fonts, cooked
  Content/, Config/                              the project's, without the sources the cook converted
  Engine/Content/Shaders                         the engine's shader sources (compiled at run time until M12)
  Engine/Content/Fonts                           the fonts' licenses (the fonts themselves ship cooked)
  Engine/Config/Engine.ini                       and configuration
```

A Release-Headless package (`--config=Release-Headless`) has no renderer, so it carries no `dxcompiler.dll`, `dxil.dll`, `D3D12/` or `Engine/Content/Shaders`, and its cook is for the `Win64-Headless` target.

Packaging again replaces what the packager wrote and keeps anything else in the directory; it refuses a non-empty directory that is not a package. A packaged game never writes to its directory - it may be read-only, and every user shares it: what a game writes to `Local\` elsewhere (settings, captures, profiling) goes to `%LOCALAPPDATA%\MyGame` instead (`FRT_USER_DATA_DIR\MyGame` when that is set).

### Generation options

After the command: `FRT.bat generate --nopch`, `FRT.bat vs2022 --project=... --precision=double`.

| Option | Effect |
|---|---|
| `--thirdparty=prebuilt` | Link prebuilt third-party libraries instead of building them (see below) |
| `--nopch` | No precompiled headers: checks that every file includes what it uses |
| `--fatal-warnings` | Warnings in engine code are errors (`/WX`) |
| `--msvc=<version>` | Build with that MSVC version, e.g. `14.44.35207` (default: whatever the v143 toolset defaults to, which an installed side-by-side toolset can pin to an older one) |
| `--precision=double` | 64-bit `frt::Real` for positions and measurements |

An engine checkout's binaries and project files are shared by its projects, so these options are remembered per checkout (in `Local/GenerationOptions.ini`): given once to `setup`, `generate`, `new` or `vs2022`, an option holds for every later generation of the engine and its projects until given again. Switches are turned off with `=off` (`--nopch=off`). Generation is Visual Studio 2022 only for now (`FRT.bat vs2022` is the Premake action underneath).

From the command line, build through a solution - `MSBuild FRTEngine2.sln -p:Configuration=Development-Default -p:Platform=Win64 -m`, with `-t:Editor` (or `-t:ThirdParty\assimp` and the like) for a single project; in a project's solution the engine's projects are under `Engine\`. Building a project file directly fails with MSB8013: third-party projects only have one configuration per build type, which the solution maps.

### Third-party libraries

Dear ImGui, assimp (glTF importers only), yaml-cpp, GoogleTest, xxHash, BLAKE3, zstd and nvrhi are vendored in `ThirdParty/` (each directory's `VERSION.txt` says which version and what was left out) and are projects of the solution, in its `ThirdParty` folder. They build once per build type - Default and Headless share them - in a few seconds, with the same compiler, runtime and settings as the engine. The D3D12 Agility SDK, DXC and DirectStorage (1.3.0, `ThirdParty/DirectStorage`) are vendored as shipped binaries: the build copies `dstorage.dll` and `dstoragecore.dll` (with `DirectStorage-NOTICES.txt`) beside every executable, where the asset system's I/O backend loads them by full path; nothing links or imports them, so AssetTool runs without them.

To skip building them, use prebuilt binaries:

```bat
FRT.bat package-thirdparty
FRT.bat fetch-thirdparty --thirdparty-archive=<path or URL> --thirdparty-sha256=<hash>
FRT.bat generate --thirdparty=prebuilt
```

`package-thirdparty` builds the libraries in every build type and writes `Binaries/FRTEngine2-ThirdParty-Win64-<stamp>.zip`, printing its SHA-256 and the MSVC version it needs (that version or newer). `fetch-thirdparty` downloads or takes such an archive, verifies it and unpacks it into `ThirdParty/Prebuilt/`. Once an archive is published, set `prebuiltThirdParty.url` and `.sha256` in `Premake/thirdparty.lua` and `fetch-thirdparty` needs no options. An archive only fits the third-party sources it was built from; fetching or generating with a mismatched one fails.

### Updating a checkout from before the vendored libraries

`ThirdParty/Imgui` and `ThirdParty/vcpkg` used to be git submodules. Before pulling or merging, remove their working trees - `ThirdParty/Imgui` is now ordinary files at the same path - then rebuild from clean:

```bat
git submodule deinit -f ThirdParty/Imgui ThirdParty/vcpkg
rmdir /s /q ThirdParty\Imgui ThirdParty\vcpkg
git pull
FRT.bat clean-all
Setup.bat
```

`deinit -f` also deletes `ThirdParty/vcpkg/installed`, which older commits need to build: move it aside first if you still build those. The submodules' history stays in `.git/modules/ThirdParty` (about 900 MB). Delete it only when nothing uses it any more: no worktree or branch you still build from before this change, and no clone that borrows its objects (`git submodule update --reference`).

---

## Controls

### Editor

The editor shows the world twice, as Unity does: the **Scene** view through the editor's own camera, the **Game** view through the game's. Both are panels like any other - dock, tab, float and resize them freely; **View → Reset Layout** brings back the default arrangement.

Along the bottom are the panels for assets, as tabs:

- **Content Browser**: the folders and assets of the project and the engine, as tiles or a list, with one search field. It creates, imports, renames, moves, duplicates and deletes them, each file together with its `.meta`, and a drag moves them. All of that can be undone.
- **Asset problems**: what `FRT.bat assets validate` would list, and what fails to build now, by asset or by cause, with **Go to** and the fixes as buttons. Commands for other tools (`git checkout -- ...`, `FRT.bat assets fix --engine`) are shown and copied, never run.
- **References**: what uses an asset, the source code included, and what it uses.
- **Data Browser**: every data asset and table row of a type, column by column.

The last two are closed until you open them from the **View** menu.

[Docs/Assets.md](Docs/Assets.md) ("The editor's Content Browser and commands") says what each command writes and what it refuses.

The Scene view's camera navigates exactly like Unreal Engine's level viewport (same controls, speeds and sensitivities):

| Scene view | Action |
|---|---|
| **RMB** drag | Look around. While held: **W A S D** move, **E / Q** up / down, **R / F** up / down along the view, **Z / C** widen / narrow the view (it springs back on release), **wheel** changes the camera speed |
| **LMB** drag | Move along the ground and turn |
| **LMB+RMB** drag | Pan sideways and up / down |
| **MMB** drag | Pan along the view |
| **Wheel** | Move forward / back |
| **Alt + LMB / RMB / MMB** drag | Orbit / dolly / track around the point ahead |
| **Arrows, PageUp / PageDown, numpad** | Move while the Scene view has focus, no mouse button needed |

The camera speed is in the Scene view's toolbar (and changed by the wheel during a drag).

| Editor | Default |
|---|---|
| Maximize the viewport under the cursor over the editor / restore (or double-click its tab) | **Shift+Space** |
| Fullscreen that viewport (borderless, the whole screen) / back | **F11**, back also **Esc** |
| Path tracing / raster preview for that viewport | **F2** |
| Play / stop | **Ctrl+P** |
| Pause / resume (in edit mode: start the next session paused) | **Ctrl+Shift+P** |
| Step one game frame | **Ctrl+Alt+P** |
| Undo / redo what was done to assets | **Ctrl+Z** / **Ctrl+Y** or **Ctrl+Shift+Z** |
| Save the asset in the inspector / everything that is not saved | **Ctrl+S** / **Ctrl+Shift+S** |
| Open any asset by its name; one without a panel of its own, such as a texture, is shown in the Content Browser | **Ctrl+T** |

These work while a panel that shows assets has the focus, on what is selected there. Two commands may share a key: that of the panel with the focus runs, so **F2** renames in the Content Browser.

| Asset panels | Default | Works in |
|---|---|---|
| Open; of a problem, go to what it is about | **Enter** (or double-click; in References that puts the asset in the middle) | Content Browser, Asset problems, References |
| Rename / duplicate / delete | **F2** / **Ctrl+D** / **Delete** | Content Browser |
| Copy a reference to the asset; of a problem, its text | **Ctrl+C** | Content Browser, Asset problems, References, a reference in the inspector |
| Copy the `FRT_ASSET` for the source code | **Ctrl+Shift+C** | Content Browser |
| Paste a reference | **Ctrl+V** | a reference in the inspector |
| To the search field | **Ctrl+F** | Content Browser, Asset problems, References |
| Back / forward to what the panel showed before | **Alt+Left** / **Alt+Right**, in the Content Browser also mouse buttons 4 and 5 | Content Browser, References |
| The folder above | **Backspace** | Content Browser |

The arrow keys, **Ctrl+A**, **Tab** and **Escape** do in these panels what they do in any list, whatever else is bound to them, and copy and paste in the inspector are always **Ctrl+C** and **Ctrl+V**. A text field keeps every key but **Ctrl+S**, **Ctrl+Shift+S** and the function keys, and while something is dragged or a menu or dialog is open no key runs a command.

Every other key above is a binding in [`Editor/Config/EditorInput.ini`](Editor/Config/EditorInput.ini), along with the camera's settings (speed, sensitivity, inversions). To change one, put the same section and key with your value in `Local/Editor/EditorInput.ini` in the engine checkout (not a project's `Local/`); the editor re-reads both files while it runs and reports anything it cannot read in its toolbar. Mouse navigation itself is fixed, as in Unreal.

**Play mode** runs the game on a copy of the edited world, so nothing a session does survives Stop, and each session starts from the same state with a fresh game instance. Both viewports show the running copy; the editor's chrome turns blue as a reminder. The game receives input only while the Game view has focus (a right-drag there captures the mouse for it); the Scene view stays free to fly around.

### Launcher

Camera movement is only active while **Right Mouse Button** is held.

| Input | Action |
|---|---|
| **RMB** (hold) | Enable camera movement |
| **Mouse move** | Look around (yaw / pitch) |
| **W / S** | Move forward / backward |
| **A / D** | Move left / right |
| **Space / Ctrl** | Move up / down (while RMB held) |
| **Space** | Toggle pause (while RMB **not** held) |
| **I** | Toggle the ImGui debug UI |
| **F2** | Cycle through render modes (debug builds) |

---

## Project layout

```
Engine.frtengine  — marks the engine checkout: its name and version
FRT.bat           — the engine's command line (Premake/tools.lua); Setup.bat runs its setup
Core/             — engine library (DLL; static library in Release)
Core-Test/        — unit tests (GoogleTest)
Editor/           — editor host: opens a project's world for editing, or the project manager
Launcher/         — runtime host: runs a project's game standalone
AssetTool/        — the asset system's command line (FRT.bat assets)
Templates/        — what new projects start from: Blank, and Demo (the sample game: Sponza and other models);
                    each is a project in place too. Common/ is what every project gets
Schemas/          — the JSON Schema for IDE auto-completion and checks (frt.schema.json for .frt documents, materials
                    included; generated), Core's schema lock (Core.types.lock.yml) and the engine's Migrations.yml
Docs/             — short structured docs of systems in progress (Assets.md)
Tools/Analysis/   — Python package + Jupyter notebook for profiling-session analysis
Tools/Blender/    — frt_export.py, the Blender export script the asset bridge runs (README.md: what BridgeVersion covers), and Tests/make_fixtures.py, which writes the test .blend files (blender --background --factory-startup --python Tools/Blender/Tests/make_fixtures.py -- <out> <cases> [--name [<family>=]<stem> ...] [--lib-name <stem>] [--outside-dir <dir>] [--compress])
Tools/Lint/       — CheckStrings.py (text and path rules), CheckPlatform.py (no OS calls or <windows.h> outside Platform/, no GPU API in the asset system, native D3D12 only in the renderer's backend, DirectStorage only in Platform/Windows/DirectStorageIoBackend.cpp) and its self-test CheckPlatformTest.py, CheckPipeline.py (builders stay pure)
Tools/NvrhiSpike/ — a program that checks nvrhi's local patches and the binding model on the GPU
Tools/Verify/     — Verify.py, behind FRT.bat verify; RelativePerf.py, the nightly's relative benchmark check; CompareDumps.py, two pass-dump directories compared
ThirdParty/       — vendored libraries, built from source (ImGui, assimp, yaml-cpp, GoogleTest, xxHash, BLAKE3, zstd, nvrhi) or as shipped (Stb, D3D12 Agility SDK, DXC, DirectStorage, Vulkan-Headers, Premake); see each VERSION.txt
Premake/          — Premake5 scripts (configurations: workspace.lua; projects and the registry: project.lua; commands: tools.lua; third-party: thirdparty.lua)
Binaries/         — the engine's DLLs / EXEs
Intermediate/     — compiled object files
Local/            — what runs write, never committed: the editor's layout and input overrides (Local/Editor/), generation options; a project's own Local/ holds its game's settings, captures, profiling sessions (Local/Profiling/<session>/, one .txt + .csv per configuration), smoke-test output, and what the asset panels remember (Local/Editor/) and keep for an undo (Local/Assets/Undo/)
```

---

## Asset manager M10: assets by name, bundle and query; input; game module ABI 11

[Docs/Assets.md](Docs/Assets.md) ("Primary assets and bundles at run time (M10)", "Runtime queries (M10)", "Input actions and maps (M10)" and the sections they name) has the details. No picture changed: raster captures are byte-identical, path tracing equal between IEEE-strict builds.

- **Primary assets and bundles.** A data asset type may be primary (`meta::Primary("Weapon")`), its assets found as `Weapon:Rifle`, under a former name too after a rename, and its soft references may be in bundles (`meta::Bundle("UI")`). `CAssetManager::LoadPrimary`, `LoadPrimaries`, `LoadByQuery` and `LoadRows` give one handle over an asset and the bundles asked for, `ChangeBundles` swaps them under the same handle without a gap, and `CLoadSet::Transition` goes from one level's set to the next without holding both.
- **Runtime queries.** `CAssetManager::Query`, `QueryRows` and `GetTag` answer from the registry without I/O, over the fields the code marks with `meta::CookTag` (computed tags too), with the same answers in Play and in a package; a field that does not ship is a compile error of the query in both (`COOK004`). The cooked registry (format 3) carries the tables.
- **Assets a game makes.** `CAssetManager::RegisterTransient` registers a data asset or a material made in code: Ready at once, shared by equal content, alive while held, and loaded again after a module reload.
- **Input actions and maps are `.frt` documents** (`frt.InputAction`, `frt.InputActionMap`): validated bindings, hard references from a map to its actions, cooked like any data. A game owns its evaluator (`input::CInputMapEvaluator`). `FRT.bat assets migrate --all` converts the `.frtinputaction` and `.frtinputmap` files.
- **Game module ABI 11.** The path-based façades are gone (`CMaterialLibrary`, `CInputActionLibrary`, `SRenderModel::LoadFromFile`): everything is named by reference, by name or by query. See *Architecture* above for the note and the migration from 10.
- **No hidden stalls.** A synchronous load outside a loading phase is counted and logged (`LOAD002`), every host prints its total at exit, and `FRT.bat verify` allows none in any run.
- **The first start of an M10 build** analyzes every file once and rebuilds raw files, data assets, tables, materials, textures, meshes and models once; shaders and the translations of glTF, Krita and `.blend` files are kept. See "First start after M10" in [Docs/Assets.md](Docs/Assets.md). A package made before M10 must be made again.
- **Known limits** until later milestones: chunks and their mounting (M12: `$Chunk` is 0).

---

## Asset manager M9c: DCC source importers

[Docs/Assets.md](Docs/Assets.md) ("DCC sources (M9c)" and the sections it names) has the details. M9c imports the files artists save in their own applications, and changes nothing a template shows: no template holds such a file, every capture, statistics and module reload line compared identical, and only Demo's six glTF records' registry stamps moved. Game module ABI stays 10 (appends within it, above).

- **Photoshop and Krita files are textures.** A `.psd` (`Texture.Psd`: the flattened composite, read by the engine's own PSD reader, RGB or Grayscale, 8 or 16 bits, raw or RLE) and a `.kra` or `.ora` (`Texture.Krita`: the archive's `mergedimage.png`, through Core's own zip reader over stb_image's zlib, no third-party library) take the `Texture` settings and presets; a file without a usable flattened image is `IMP011`.
- **Blender files are models.** A `.blend` (`Model.Blender`) is exported by Blender itself, headless, through one bridge per host (`[Tools] BlenderExe`, else the newest Blender under Program Files or in a Steam library; one process in the editor, `[Tools] BlenderProcesses` in AssetTool), then translated by `Model.Gltf`'s code. Analyze never starts Blender: it reads the header and looks the sub-assets up from the last export of the file at its path (else the record waits, `LabelsPending`, and the hosts export it in the background; `assets build` and `assets cook` first analyze every `.blend` again, and a running host does when an input a `.blend` read changes). Blender's version, the export script and the bridge are in every key, so one Blender version per project is the convention; linked libraries, images, caches, bakes and the files geometry-nodes Import nodes read are inputs, and an input outside every mount is `IMP012`. A killed export is retried once; a second crash, a hang (`ToolTimeoutSec`) or a tool that cannot start fails the step.
- **Without Blender** a `.blend` stays registered as `ImporterUnavailable` (`IMP010`), keeps its meta, is never built and never dropped, and resolves to the Failed placeholder; `assets status` names the tool and the records, `validate --ci` fails on it unless a project lowers it (`Validation: { IMP010: Info }`), and a cook that includes it fails.
- **Embedded glTF images build** as textures (`Image:<label>` values of the Translate, in the colour space of their first use), and so do the PNG and JPEG images a Blender export writes anew (an image it copies unchanged from a file in a mount uses that file's own texture); the model intermediate names each slot's texture by path and label (FRMI v2).
- **The first start of an M9c build** rebuilds every texture, mesh, model and material once and re-analyzes the glTFs, with identical outputs; see "First start after M9c" in [Docs/Assets.md](Docs/Assets.md).
- **Known limits** until later milestones: a linked library cooked twice unless a rule keeps it out, and raw copies of uncooked content until M12; embedded images at their first use's colour space until M11; Photoshop's and Krita's real save sequences are the user's manual checks. And Blender's own: its exporter orders tied objects of an instanced collection's child collections by pointer, which `PYTHONHASHSEED=0` does not pin, so two processes can export such a file differently (`assets build --determinism-check` catches it per file); a KTX2 image gives its slot no texture; a file that appears later in a bake, cache or sequence folder (but for the sequence's named frame) exports nothing again until the `.blend` or a recorded input changes; a cook exports a `Cook: EditorOnly` `.blend` whose labels are pending or stale, though it cooks none of it.

---

## Asset manager M9b: geometry behaviour

[Docs/Assets.md](Docs/Assets.md) ("Geometry behaviour (M9b)" and the sections it names) has the details. M9b changes how geometry behaves at run time, in five changes each compared on its own, and at the defaults no captured pixel moved: raster byte for byte, path tracing between IEEE-strict builds, and every capture, statistics and module reload line as before, only the counts below as derived. No builder, golden, cook, package or game-facing type changed: game module ABI stays 10.

- **Kept mesh buffers and a geometry LRU.** A mesh no longer drawn keeps its GPU buffers, charged; drawn again it re-uses them with no upload. Under budget pressure the `GpuGeometry` pool releases kept buffers least recently used first, by the one eviction order the asset manager's walk uses too, and while the pool is over budget an undrawn model lets go of its mesh after one frame instead of 600.
- **One CPU figure.** `CpuData`'s budget, eviction and admission judge every slot's CPU bytes, meshes' and textures' included, and its eviction can take a cached mesh; with nothing evictable it warns once per crossing (`[assets] warning: CpuData is over its budget with nothing evictable ...`). A cached model whose dependency was evicted answers not ready until it is loaded again.
- **Identical transients share one slot.** A `FromMesh` (or a default material) identical to one still held gets its slot, so Demo's `Sphere` and `Light 1` share one mesh and one set of buffers (Demo's world: 10 meshes, 11 models).
- **Shared BLASes from one queue.** Models that draw one mesh with equal opacity share one BLAS, built once from one queue at most `[Assets] BlasBuildsPerFrame` (16; 0 unlimited) an Update; a model whose BLAS waits, or failed, is drawn in raster and missing from ray tracing meanwhile, and its landing restarts the path-traced histories. At the default no template waits; at `BlasBuildsPerFrame=1` Demo's raster capture, taken once every BLAS has landed, stays byte-identical with `deferred 8` and `blas built` unchanged (a permanent verify step); that a waiting model is drawn in raster meanwhile is held by `GpuSceneKeyTest.AModelWhoseBlasWaitsInTheQueueIsDrawnAndItsTlasInstanceNamesNoBlas`.
- **Portal quads at `BuildWorld`, read-only extraction.** When the world is built the hosts build the visualization quad of every `CEntity` portal whose render model names no model yet, enabled or not (an ECS `Comp_Portal` gets none), and render extraction only reads the world (a dev-build assert checks it).
- **The first start of an M9b build** rebuilds nothing an M9a build would not; see "First start after M9b" in [Docs/Assets.md](Docs/Assets.md).
- **Known limits** until later milestones: CPU copies of mesh streams until M12, mesh-stream sub-allocation in M13, BLAS bytes outside the GPU budget until M13; a small `BlasBuildsPerFrame` leaves models out of path tracing until their BLAS lands, each landing restarting the path-traced histories.

---

## Asset manager M9a: models as assets

[Docs/Assets.md](Docs/Assets.md) ("Models (M9a)" and the sections it names) has the details.

- **Models are assets.** A `.gltf` is a `Model.Gltf` record whose Translate step runs Assimp once per source change (one import function, one recording I/O system) and turns the scene, through one pure kernel, into an intermediate in the derived-data cache; the new `Mesh` and `Model` builders and the `Material` builder make from it the model's one flattened mesh (`mesh:#flat`), its import table and its materials (labelled by the glTF, ordered as Assimp imports them, `material:#default` last). The streamable manager loads them like any asset: no host imports a model at run time, a warm start translates nothing (`0 translated, 0 imports`), and every byte matches the pre-M9a import (`MeshKernel-Demo.txt`).
- **The GPU geometry pool.** The renderer's `GpuGeometry` pool creates a drawn mesh's three buffers placed in heaps the device owns (textures are placed too) and has DirectStorage write them from the mesh's resident CPU blocks, published in the same frame, so every model is drawn in the frame it first appears; at M9a it was ray traced in that frame too, with BLAS builds and their compaction as before, and since M9b a model's BLAS is a record shared by the models over one mesh with equal opacity, built from one queue at most `[Assets] BlasBuildsPerFrame` an Update (16 by default: the same frame on the templates), the model drawn in raster meanwhile. The GPU scene keys models and materials by asset handle, so a module reload uploads and builds nothing for an unchanged cooked model (the rebuilt world's transient meshes are registered and written again). Same-tick publication costs about 35 ms of main-thread wait in frame 1 (the first DirectStorage GPU queue).
- **Handles in game code: game module ABI 10.** `Comp_RenderModel::Model` is a `TAssetPtr<SRenderModel>`, payloads are read-only, `SMaterial` names its textures by id, `MakeMesh` and `FromMesh` make transient meshes, game asset types are accepted, and `IAssetType` joins the ABI; see *Architecture* above for the full note. **Migration from 9 needs source edits and content, in this order: (a) record the material uses on the engine you have now (M7 or M8) with your unedited version-9 module (`-Assets:RecordMaterialUses=<file>`; a project made from the Demo template whose `BuildWorld` loads Demo's models as Demo does may use `Core-Test/Assets/Golden/MaterialUses-Demo.txt`); (b) on this engine, `FRT.bat assets migrate --all --material-uses=<file>`; (c) the source edits and a rebuild.** M8's remedy ("record one with `-Assets:RecordMaterialUses`" on the current engine) no longer finds the model calls: an M9a engine's models call no material façade. Until `model-materials` has run, the project opens read-only (`MIG001`) and its models draw their imported materials, not their `_mat<N>` files.
- **The content migration.** `FRT.bat assets migrate model-materials` turned Demo's 30 `<stem>_mat<N>.frt` files into documents whose `base:` is the model's imported material, with `SubAssets.Remap` in the three model metas, compared call site by call site through the real pipeline before anything was written, in a commit of its own; `migrate texture-colorspaces` now reads glTF material slots itself. A `<stem>_mat<N>` name means nothing from M9a on: a model's material is overridden by a `Remap` in the model's `.meta`, which "Extract materials..." in the Content Browser writes.
- **Models ship cooked.** `FRT.bat assets cook` cooks models, meshes and their materials; packaged Release reads them from the cook and runs no Assimp (`imports 0`), and no `.gltf` or `.bin` ships (Demo gains its cooked meshes instead).
- **The first start of an M9a build** re-analyzes every glTF once and re-evaluates the other records once in memory, rebuilds every material once (the `Material` builder's new version) and translates each model used once; see "First start after M9a" in [Docs/Assets.md](Docs/Assets.md).
- **Known limits** until later milestones: a mesh's streams stay in CPU memory beside their GPU copy until M12's file-source writes, and a small mesh takes three 64 KiB ranges until M13's mesh-stream sub-allocation (M9b kept both and brought the geometry budget's eviction: kept buffers released by an LRU under budget pressure).

---

## Asset manager M8: textures as assets

[Docs/Assets.md](Docs/Assets.md) ("Textures (M8)" and the sections it names) has the details.

- **Textures are assets.** Every image is a `frt.Texture`, built once by the new `Texture` builder (stb_image decode and box mips through one pure kernel, the pre-M8 runtime's bytes bit for bit) into RGBA8 mip chains in the D3D12 copy layout, stored in the derived-data cache and loaded through the streamable manager like any asset. A warm start decodes no image; the builds line says so (`0 images decoded`).
- **The GPU pool.** The renderer's `GpuTextures` pool replaced `CTextureManager`: DirectStorage writes each texture's mips from memory straight into its resource, published in issue order once the GPU fence is reached, under the same per-frame upload budget (`[Assets] UploadBudgetMB=96`) and deterministic order as before, so every raster capture is byte-identical. Its GPU budget is a fixed 1344 MiB until M13; under budget pressure the asset manager evicts textures no drawn material claims and loads them back from the cache when they are claimed again.
- **Claimed by the materials.** The GPU scene claims each material's textures through the asset manager (decided textures by id, default strings by mount path until M9a), releases them when a material changes or is not drawn for 600 frames, and logs `MIG002` if a texture is built in another colour space than its slot needs. A saved image hot-reloads, keeping the old texture visible until the new one is published.
- **Colour spaces from the asset.** A texture's colour space (`Srgb`, `Linear`, `Normal`) is its own setting, and `Settings.Variants` builds it in more spaces (`variant:<Space>` sub-assets). `FRT.bat assets migrate texture-colorspaces` wrote Demo's 45 normal and metallic-roughness spaces into their metas from the material documents and the recorded material uses, in a commit of its own; every texture setting is now Analyze-relevant.
- **Packages ship cooked textures.** `FRT.bat assets cook` cooks textures (and their variants) instead of copying images, a Release game reads them from the cook and decodes nothing, and `FRT.bat assets size --ddc` reports the derived-data cache per asset type. Packages grow by the uncompressed mip chains until BCn arrives (M13; Demo's textures are about 186 MiB stored against about 56 MB of images).
- **A faster, safe derived-data cache.** Cache files are written without flushes (an atomic rename; values are hash-checked when read, so a power loss costs a rebuild, never a bad hit): Demo's `BuildWorld` from an empty cache dropped from about 355 ms to about 68 ms.
- **The first start of an M8 build** re-analyzes every texture once and rewrites `BuildState.log` in its new format (a pre-M8 build cannot read it), and every texture builds once on its first use; see "First start after M8" in [Docs/Assets.md](Docs/Assets.md).
- **Game module ABI 9, unchanged: no game edit.** `SMaterial`'s texture strings now hold only the caller's default strings (a texture the material asset decides is its id). **A project made before M8 opens read-only (`MIG001`) until `FRT.bat assets migrate --all` (with `--material-uses=<recording>` when it has glTF models: record one with `-Assets:RecordMaterialUses=<file>` on the M7 or M8 engine: since game module ABI 11 this one has no recorder); packages grow until M13 (D4).**

---

## Asset manager M7: materials as assets

[Docs/Assets.md](Docs/Assets.md) ("Materials (M7)" and the sections it names) has the details.

- **Materials are assets.** Every material is a `frt.Material` `.frt` document (`$type: frt.Material`, `$version: 4`; colours as `[r, g, b, a]`, textures as `$asset` references, groups that override per field), read by the `Document` importer, built by the `Material` builder into the derived-data cache and loaded through the streamable manager into one live `SMaterial` per material. `CMaterialLibrary` became a façade over them, which resolved a path through the asset catalog (old `.frtmat.yml` spellings included), until game module ABI 11 removed it: code asks for a material as for any asset. Nothing at run time writes a material file: a missing material is a diagnostic.
- **Reload through the pipeline.** A material file's save, an edit of its `base:` (one material layered on another, per field), or an inspector edit reloads the live material, and the renderer restarts its accumulation. The editor's inspector edits material documents (a legacy `.frtmat.yml` opens read-only); the Loaded assets window shows a material's decided fields and live version.
- **The content migrations.** `FRT.bat assets migrate material-refs` and `migrate documents` turned the templates' 38 legacy `.frtmat.yml` materials (Blank 3, Demo 35; the engine has none, and records both steps) into `.frt` documents, keeping every GUID (the old paths in each meta's `FormerPaths`), each step compared field for field against the legacy runtime's read over the defaults the templates' runs recorded (`--material-uses`), each in a commit of its own. `resave --references` is gone; `migrate --all` runs every pending step.
- **Materials ship cooked.** `FRT.bat assets cook` cooks materials, the cooked registry (format 2) records the raw-copied textures they use, and a Release game reads its materials from the cook, through the package's mount table; no material source ships.
- **Material-use recordings.** The dev hosts of M7 to M9c record every material call with `-Assets:RecordMaterialUses=<file>`; game module ABI 11 removed the recorder with the façade it listened to. The migrations still read recordings (`--material-uses=<file>`), and the templates' two are committed goldens, frozen migration input.
- **The first start of an M7 build** over an older registry snapshot re-analyzes every material, every `.frt` document and every glTF model once (both importers and frt.Material's tag schema changed); see "First start after M7" in [Docs/Assets.md](Docs/Assets.md).
- **Game module ABI 9, unchanged: no game edit.** `SMaterial` and `CMaterialLibrary`'s game-facing surface kept their layout and signatures (the façade was reached by reference only). **A project made before M7 opens read-only (`MIG001`) until `FRT.bat assets migrate --all`, and until then its legacy materials are the Failed placeholder, with one `LOAD001` each (before game module ABI 11 they rendered the caller's defaults).**

---

## Asset manager M6: data at run time, first cooked packages

[Docs/Assets.md](Docs/Assets.md) ("Loading at run time (M6)" and the sections after it) has the details.

- **One streamable manager loads data at run time.** Data assets, tables and raw files (the UI's fonts) load through `CStreamableManager` behind `CAssetManager`, in the editor and the launcher from derived-data-cache values the build service makes on demand, in a package from the cook's loose chunks, through the same decoders: handles (`TAssetPtr`, `CStreamableHandle`), load sets (`SGameContext::WorldAssets`, `ModuleAssets`, a play session's set), one wait (`PumpUntil`), deterministic mode for captures, placeholders, a soft cache under a `CpuData` budget, and asset reload when a file changes. Game code reaches it through `SGameContext::Assets`; the engine's fonts are `FRT_ASSET` constants read with `Assets.ReadRaw`.
- **DirectStorage.** Every game and editor host, Development-Headless included, reads through DirectStorage 1.3.0 (CPU destinations; its two DLLs beside each executable); AssetTool, the cooker and Core-Test read through a blocking backend. Development-Headless now opens the derived-data cache and loads data.
- **Builds and the cook.** Data assets and tables build on workers into the derived-data cache, with `BuildState` live (a warm start publishes the recorded locations), crashed and failed builds kept until Retry, and determinism checks (`assets build --determinism-check`, `-Ddc:Verify=<percent>`). `FRT.bat assets cook` writes a loose cook (`Local/Cooked/<Target>/`: a chunk file per asset and the cooked registry, `AssetRegistry.bin`), `why` and `size` explain it, and `FRT.bat package` packages through it: a Release game reads its data assets, tables and fonts only from the cook.
- **The editor edits data.** View > Inspector edits a data asset or a `.frt` table row through commands with undo and redo, saves canonically through the VCS, and shows unsaved edits in the running editor as transient builds that survive a game-module reload. The debug tools' Loaded assets window shows what the manager holds. Game-defined cross-asset validators (`Registrar.Validators`, `DATA010`) run in `validate`, the problems panel and the cook.
- **Blank builds its world from data**: its camera and shapes come from `Content/Data/BlankScene.frt` and `BlankShapes.frt` (types `Blank.SceneData` and `Blank.ShapeRow`), bit for bit as its old literals, so captures are unchanged.
- **Every exit and module reload runs the barrier with live payloads**: the build service and the registry quiesce, then game payloads are destroyed with the old code; reloads keep resident assets and rebuild nothing (`[module] reload: resident <a> -> <b>, builds <n>, reads <m>`).
- **The first start of an M6 build** over an older registry snapshot analyzes every record that has tags once (the snapshot's type tables now keep one CodeStamp per build configuration; Demo: 90 of 129 records; a 20,000-file project: 14,000 of 16,000); from the second start on nothing is analyzed again. See "First start after M6" in [Docs/Assets.md](Docs/Assets.md).
- **Game module ABI 9** (see *Architecture* above for the migration note: rebuild, nothing to edit).

---

## Asset manager M5: reflection, data assets and tables

[Docs/Assets.md](Docs/Assets.md) ("Types and reflection" and the sections after it) has the details.

- **Reflected types.** Core and a game module declare data types with macros (`FRT_DECLARE_TYPE`, `FRT_REFLECT_STRUCT`, `FRT_FIELD`, `Core/Source/Reflect/ReflectMacros.h`); a game registers its own in its game class's optional `RegisterTypes` (`FRT_REGISTER_TYPES`). The engine now owns the game module and registers its types before the asset registry starts, in every host and configuration; AssetTool loads the project's module too.
- **Data assets and tables.** `.frt` documents (a data asset of a reflected type, or a table of rows of a row type) and CSV tables claimed by a rule are gathered into the registry: every field searchable by default, rows with stable ids (`$id` pins), computed tags and validation (`TYPE`, `DATA`, `ROW`, `REF` and `NAME` problems). The editor's View > Data Browser shows them read-only, with nothing loaded; M6 loads them at run time (above).
- **Files and code kept honest.** `Schemas/Core.types.lock.yml` locks the serialized shape of Core's types (a game's lock is `<project>/Schemas/<Module>.types.lock.yml`, `FRT.bat assets schema-lock --update`), and `Schemas/frt.schema.json` is the JSON Schema of `.frt` documents (`FRT.bat assets schemas`). `FRT.bat setup` and `FRT.bat new` also write the IDE hints for `.frt` files: VS Code's `.vscode/settings.json` (`*.frt` as YAML, validated by the schema) and JetBrains' `jsonSchemas.xml` under `.idea/`; a project's hints point at its `Local/Schemas/frt.schema.json`, copied from the engine's until `FRT.bat assets schemas` writes its own. JetBrains IDEs need `*.frt` mapped to YAML once per installation.
- **New `FRT.bat assets` verbs and modes:** `types [--markdown]`, `schemas [--check]`, `schema-lock [--update]`, `query --rows`, `resave --type=<T>|--redirected [--drop-unknown=Type.Field]`; `validate` reports the documents' problems and checks the project's schema lock, and `fix` pins renamed rows and appends the opt-in id ledger (`Safety.IdLedger`).
- **The first start of an M5 build** over an older registry snapshot analyzes every record once and evaluates every rule file once (Demo: 125 records; a 20,000-file project: 16,000); from the second start on nothing is analyzed again.

**Game module ABI 8, migration from 7: rebuild your game module; `RegisterTypes` is optional.** No source edit is needed; the frozen v7 templates (the templates' game code as it was at version 7, built with the engine until version 9) proved it. Version 8 as released also includes two changes made during M5, neither of which needs a source edit: `SFieldDesc` gained `KeyField` (88 bytes, `KeyField` at offset 72; `SFieldMeta` is 136 bytes), and `ETypeRole::Component` and the kinds `EKind::EntityRef`, `GameplayTag` and `GameplayTagContainer` are reserved for the gameplay milestone (refused at registration until then).

---

## Renderer on nvrhi

The renderer records on NVIDIA's nvrhi (`ThirdParty/nvrhi`: bf0bbd9 with the local `FRT:` patches its `VERSION.txt` lists; a DLL in Debug and Development, a static library in Release). Textures, buffers, compute, graphics and ray-tracing pipelines, acceleration structures, framebuffers and timer queries are nvrhi objects, and the passes record on `nvrhi::ICommandList`.

Engine types exist only where they add policy nvrhi lacks: `CDevice` (bindless slots in one 65,536-slot descriptor table at heap index 0, uploads, fence-keyed releases), `CGlobalBindings` (b0 push constants, b1 and b2 volatile constant buffers, the samplers s0-s5, t0 the scene's TLAS), `CBarrierBatch` (the engine's resource states replayed into nvrhi's tracker, with automatic barriers off and legacy barriers), `CPipelineLibrary` (every program, with hot reload), `CRenderContext` and `ui::CImGuiRenderer`.

`IGpuBackend` (`Core/Source/Graphics/Render/RHI/GpuBackend.h`), implemented by `CD3D12Backend` (`RHI/D3D12/` beside it), owns the device, the queue, the fence, the swap chain and the back buffers' framebuffers, the caps, the display options (`GetDisplayOptions`: the outputs, resolutions and refresh rates the display settings offer), DRED and the debug layer's messages; a Vulkan backend would be its sibling. In the engine's sources, D3D12 and DXGI appear only there, in the shader compiler with its `RHICommon.h` shim, in `Engine/HostEntry.h` and in `CorePch.h`'s two includes. `Tools/Lint/CheckPlatform.py` enforces that, as it keeps nvrhi out of the asset system.

Debugging: in Debug, or with `FRT_D3D_DEBUG=1`, nvrhi's validation layer wraps the device (`FRT_NVRHI_VALIDATION=0` turns it off for triage) and the debug layer's messages reach the log as `[rhi] D3D12 ...`. `FRT_DUMP_FRAME=<n>` with `FRT_DUMP_DIR=<dir>` writes every pass output of frame n raw, and `Tools/Verify/CompareDumps.py` compares two such directories. `Tools/NvrhiSpike` checks nvrhi's patches and the binding model on the GPU.
