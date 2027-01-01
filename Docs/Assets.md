# Assets

FRTEngine2's asset system is being built in milestones (M0-M13). This file describes what exists, briefly and
structurally; every milestone updates it. Today, after **M10 (the asset manager layer, input as data; game module ABI
11)**, shaders are compiled once and served from the derived-data cache, everything that reloads files in dev builds
learns about changes from one file watcher, and the asset registry catalogs every mount - rules, records, typed tags,
dependencies - for queries from `FRT.bat assets` and the editor's Content Browser, Asset problems, References and Data
Browser panels. Every included file of the engine and the templates has a committed `.meta` whose GUID is its identity;
the editor that owns a project creates, restores and re-GUIDs metas through each mount's VCS provider, and into a
document of `Content/` this meta lifecycle writes by itself only the new GUIDs of assets that were copied together.
Whatever a person changes there - a file moved, copied, deleted or imported, a reference replaced, a document saved - is
an asset command, given in the editor or by a verb of AssetTool; "What each command writes" says which of them the
editor can undo. Since M5 the engine knows the shape of data: Core and the game module declare reflected types, `.frt`
data assets and data tables (and CSV tables) are gathered into per-type columns whose every field is searchable, rows
have stable ids with pins and an opt-in id ledger, and a committed schema lock and one generated JSON Schema keep files
and code honest ("Types and reflection" and the sections after it). Since M6 data assets, tables and raw files (the UI's
fonts) build into the derived-data cache and load at run time through one streamable manager, in the editor and the
launcher from the cache, in a package from the cook's loose chunks, read through DirectStorage in every game and editor
host; the editor edits data in an inspector, `FRT.bat package` cooks, and every exit and module reload runs the barrier
with live payloads ("Loading at run time (M6)" and the sections after it). Since M7 materials are assets too:
`frt.Material` `.frt` documents, built by the `Material` builder and loaded through the streamable manager into the one
live `SMaterial` per material; `FRT.bat assets migrate` turned the engine's and the templates' legacy `.frtmat.yml`
files into documents, nothing loads a `.frtmat.yml` any more, nothing at run time writes a material file, and packages
ship materials cooked ("Materials (M7)"). Since M8 textures are assets as well: every image is a `frt.Texture`, built
once by the `Texture` builder into RGBA8 mip chains in the D3D12 copy layout, loaded through the streamable manager and
written by DirectStorage, from memory, into the renderer's `GpuTextures` pool, which replaced `CTextureManager`; a
texture's colour space is its asset's (`FRT.bat assets migrate texture-colorspaces` wrote the templates' into their
metas), no host decodes an image on a warm start, and packages ship textures cooked instead of their images ("Textures
(M8)"). Since M9a models are assets too: a glTF is a `Model.Gltf` record whose Translate step runs Assimp once per
source change into an intermediate in the cache, from which the `Mesh`, `Model` and `Material` builders make the model's
cooked mesh, its import table and its materials; the streamable manager loads them like any asset, the renderer's
`GpuGeometry` pool has DirectStorage write each drawn mesh into placed buffers, components and payloads hold asset
handles (game module ABI 10, README's "ABI version 10"), no host imports a model at run time and no package ships a
`.gltf` or `.bin` ("Models (M9a)"). Since M9b a mesh's GPU buffers stay when nothing draws it, until budget pressure
releases them, least recently used first, by the one eviction order that the manager's walk uses too, or the mesh is
unloaded or replaced; `CpuData` judges one figure, every slot's CPU bytes, and its walk takes meshes too; identical
transients share one slot; the models that draw one mesh with equal opacity share one BLAS, built from one queue at most
`[Assets] BlasBuildsPerFrame` an Update, and a model whose BLAS waits is drawn in raster meanwhile; portal quads are
made at `BuildWorld`, and extraction only reads the world. No builder, golden, cook or package changed, and at the
defaults no captured pixel moved ("Geometry behaviour (M9b)"). Since M9c the files artists save are assets too: a
Photoshop `.psd` and a Krita `.kra` or OpenRaster `.ora` are textures, read by the engine's own PSD and zip readers (no
third-party library), and a Blender `.blend` is a model that Blender itself exports, headless, through one bridge per
host, keyed by Blender's version, with its sub-assets looked up from the last export so Analyze never starts Blender; a
`.blend` on a machine without Blender stays registered as `ImporterUnavailable` (`IMP010`), never built and never
dropped, and embedded glTF images build as textures; no captured pixel, no cooked file of a template's package and no
golden but six registry stamps moved ("DCC sources (M9c)"). Since M10 a game asks for assets by name, by bundle and by
query: a primary asset has a name (`Weapon:Rifle`) that survives a rename, loads with the bundles the caller names, and
a load set can hand over to the next one without holding both ("Primary assets and bundles at run time (M10)"); a query
over what the package ships answers in Play as it does in the package ("Runtime queries (M10)"); a game registers assets
it makes itself (`RegisterTransient`); input actions and maps are `.frt` documents that load like any data asset ("Input
actions and maps (M10)"). The façades that loaded a model, a material or an input file by its path are gone with game
module ABI 11 (README's "ABI version 11"), so everything a game loads is an asset. No runtime code and no package reads
a meta.

## Where it is going

- **Identity.** Every asset has a 128-bit GUID in a `<file>.meta` sidecar next to its source. The path is a hint, never
  the key, so moves and renames break nothing.
- **Truth.** Source files plus their `.meta` files are the truth. Everything else (the registry, the derived-data cache,
  cooked paks) can be deleted and rebuilt.
- **Registry.** A fast in-memory database of asset metadata (types, typed tags, data-table rows, dependencies) answers
  queries without loading anything.
- **Runtime.** Loads are asynchronous, through generational handles and reference-counted pointers, with deterministic
  publication so scripted captures stay byte-exact.
- **Packages.** A cook turns content into paks of final, GPU-ready data plus a runtime registry.

## Registry (M3-M5)

The registry is an in-memory catalog of every file in the mounts, kept current from the disk and persisted as a cache
that may always be deleted (design §5). It reads `Content/`, the rule files, the metas and the snapshots, and writes its
own files under `Local/`; into `Content/` write the meta lifecycle (metas, and in a document the GUIDs of copies and the
pin of a row) and the asset commands, both below.

### Mounts, records and ids

| Mount | Content | Rules | Owner root (Local/, diagnostics' `File`) |
|---|---|---|---|
| `/Engine` | `Core/Content` | `Core/Config/Assets.yml` | the engine checkout |
| `/Project` | `<project>/Content` | `<project>/Config/Assets.yml` | the project |
| `/Plugin.<Name>` | `<project>/Plugins/<Name>/Content` (mounted when it exists) | `<project>/Plugins/<Name>/Config/Assets.yml` | the project |

A mount path is `/<Mount>/<relative path>` in the on-disk spelling; a sub-asset is `<file>#<label>`
(`/Project/Models/Box.gltf#mesh:Body`). `CMountTable` (`Assets/Discovery/Mounts.h`) is the one place that turns disk
paths into mount paths and back; `paths::ToMountPath` and `paths::FromMountPath` answer from the table a Debug or
Development `CEngine` installs (nullopt in tool hosts, which resolve their own table, and in Release).

- **FILES** has a row per file a scan kept: class (`Asset` claimed by an importer, `Raw`, `Unclaimed`, `Companion`,
  `Excluded`, `Meta`), size, mtime, file identity, a content hash once something read the bytes, and the meta columns
  (`MetaState`, `MetaHash` = XXH3 of the meta's raw bytes). A file excluded by a rule is never in FILES. A `.meta` stays
  a built-in exclude, so no rule classifies it: the scanner splits metas out of each listing before the rules see it and
  pairs each with its source (byte-exact, else under the portable fold). A meta has a row of its own, class `Meta`
  (`Paired`, `Orphan` or `Broken`), that no file count, `files` field or dump line shows.
- **Records**: every claimed file has one record - type, importer, Analyze stamp and status, cook rule, chunk, labels,
  typed tags, edges, companions, and sub-entries (a glTF's meshes, materials and images).
- **Ids** (M4). A record's GUID is its meta's (a broken meta's salvaged one: the record's own while the broken bytes
  still name it, whichever side of a conflict git wrote first, else the first); else the stored record's once its file
  had a meta, since a lost meta never changes identity; else, for a file with no meta yet (`PendingMeta`) or whose first
  meta is broken and salvages no GUID, `MakeProvisionalGuid(<mount path>)` (`MakeDerivedGuid(0, "path", path)`):
  internal, never written to a meta or a content file, never handed to runtime code, and no identity (never tombstoned;
  that broken meta deleted, the file is a new file again). A meta is read on a worker only when it changed or when its
  file is analyzed or re-evaluated; an unchanged meta of an unchanged file is never opened. A meta that changes while it
  is read (git or an editor writing it) leaves its file out of that conversion, keeping what is committed of it, rather
  than committing a record made without it; the pass reads it again after the settle window (`RetryDelayMs`), up to
  `SourceChangedRetries` times, so a host without a watcher registers it in the same run, then reports an error on the
  meta. A meta that cannot be opened (no access, an I/O error, a cloud file not fetched) is an error on the meta at
  once: a new file is not registered without it, a record keeps what was registered of it, and the scan that reads the
  meta clears the error. A meta edit is re-evaluated in memory and re-analyzes only when the `AnalyzeStamp` changes.
  Two records with one GUID (a copy, until the lifecycle re-GUIDs it) are kept, and every lookup by id answers the one
  whose path sorts first under the portable fold. A rename or a move inside one scan pass, with its meta, reaches
  `OnAssetsChanged` as `Moved` (in one commit), also when the whole folder went: the old folder goes after the last of its
  files that moved. The scans of a mount run one after another; when more than 16 folders wait, those nearest to each other
  are scanned together. Folders that files came to are scanned before those that files left, so an asset that goes from one
  to the other is an addition first, then a removal, and its id leads to it all the time. Folders that files both left
  and came to are scanned together, from the folder that has them all, which can be the whole mount;
  within one broadcast, an id that left a path and holds another at its end is a `Moved`, while a record added and
  removed again or a path that went and came back stays a removal and an addition. A file without a meta has a
  path-derived id, so its move is a removal and an addition, and a record whose id changes in place (its meta appears, a
  GUID is edited) is a removal of the old id and an addition of the new one. Every host's registry runs the meta
  lifecycle (`SAssetRegistryDesc::Lifecycle`, below); with it null (tests and benchmarks that predate it) metas are
  read, nothing is written and no `META` problem is reported.
- **Identity state** (M4, design §5.2, §5.3), all keyed by GUID and travelling in the same deltas, journal and snapshot
  as the records:
  - `METAS`: the raw bytes of each meta's last Ok parse, one copy per GUID, kept only when they hash to the copy's
    `MetaHash` (checked again at every load and every read), for the lifecycle's verified restore. The bytes are kept
    compressed: copies fill blocks of about 64 KiB, each compressed once full (a commit compresses about one block per
    650 new copies), and a read decompresses the block it needs; a snapshot keeps the blocks as they are. A
    re-evaluation (a changed rule chain) and a pinned file's class take an unchanged meta's values from its copy, never
    from the disk; a meta that changed is read from the file and its copy replaced. A broken meta, and a lost one, keep
    the values of the copy its file last wrote while the record keeps that copy's GUID (Importer pin, settings, targets,
    cook rule, chunk, labels, sub-asset renames and remaps), and the copy is never replaced by broken bytes. A broken
    meta with no such copy blocks its record's import until it is fixed: the record is neither analyzed nor re-evaluated
    nor removed, and its file row keeps the stat the record was made from, so an edit made meanwhile is analyzed once
    the meta is fixed. A file first seen with a broken meta has nothing better than the rules: it is registered once,
    under the salvaged GUID with the rules' values, so references to that GUID resolve. From then on it is a broken meta
    with no copy like any other, so its import is blocked: a later rule edit reaches it only once the meta is fixed,
    when it is analyzed again.
  - `TOMBSTONES`: a record with a meta-given GUID whose file is removed, or whose GUID is edited by hand, leaves
    `{GUID, last path, content hash, file identity, time}`; a record that registers the GUID again (a move, a restore)
    clears it, a provisional id never leaves one, and a snapshot written more than 30 days later drops it. While
    another live record holds the GUID (a copy of the asset, a pass on another mount that committed first) neither a
    tombstone nor the removal of its copy applies: the store decides at commit, so the order commits arrive in never
    changes the result.
  - The **alias index**: a meta's `Aliases` resolve to its record (`{B, s}` to `{A, s}`), and a sub-asset renamed with
    `SubAssets.Renamed` keeps its old label's id while its new label's id resolves to it. `Find` and id edges try the
    canonical id first.
  - **Former paths**: a meta's `FormerPaths` answer `FindByPath` and path edges when no file has the path under the
    portable fold, so a file created at an old path takes the references over.
  - A path's **`#label`** means the same to an edge as to `FindByPath`: the sub-asset whose id the label gives (a renamed one
    by its old label), else the one with that label, else the single one equal to it under the portable fold; several that
    differ only in case are none of them. A table row's key counts byte for byte. A label the file does not have leaves the
    edge at the file's own record until a sub-asset gets it.
  - **Former names** (M10): a primary asset's meta may list the names it had (`FormerNames: [Rifle]`). `Alias:Name`
    finds the asset that has the name now; when none has it, the one asset that lists it. One step, no chains: a former
    name of an asset that is itself called by a former name finds nothing. Two assets that list one name both lose it,
    and a listed name equal to the asset's current one is ignored; names compare without case. The rule looks at every
    record, shipped or not, and is one function (`ResolvePrimaryName`, `Assets/Registry/RegistryTables.h`) for
    `FindPrimary`, name references, the catalog and the cook. The metas are asked first. The `FormerName` entries of an
    id ledger count only for a name that no meta has, while `Safety.IdLedger` is on, and for the asset that the named
    one was made into when it is gone: the ledger keeps every asset that ever had the name, and the metas say which has
    it now. What a primary asset is called is likewise decided in one place, `GetPrimaryName`
    (`Assets/Registry/RegistryRecords.h`).
  - An edge resolved through an alias, a former path, a former name or a row's former key keeps its target, matches
    `is:redirected` and adds `REF006` (info) to its record; `FindByPath` and `FindPrimary` hand a `REF006` notice back. A
    lost or broken meta's record keeps its redirects, as it keeps its GUID.
- **The meta's values** apply last: importer default < rules < meta. Its `Importer:` pin replaces the rules' choice of
  importer (still subject to `Importers.Exclude` and availability; an unknown name pins nothing), its `Cook`, `Chunk`,
  `Settings` and `Targets` override the rules', and `explain`'s provenance names the meta
  (`Content/Rock.png.meta`); its `Labels` are the record's authored labels, which `Label` rule selectors match.
  `SubAssets` applies to the sub-entries: `Renamed` keeps an old label's id for a new label, `Remap` adds an edge from
  the sub-entry to the external asset (`Hard|Declared` until M9a; since M9a `Hard|Declared` only where it replaces the
  record's own edge to a material Assimp imports, which it then drops, else `Declared`: the `Model` builder alone applies
  a remap, "Models (M9a)"), `Overrides` only names sub-assets in M4; a label the file lacks is a warning (since M9c only
  while the record's labels are known: not while a `.blend` is `LabelsPending`, or `ImporterUnavailable` with no
  export's labels, "DCC sources (M9c)"), and any `SubAssets` edit re-analyzes the file.
- **Companions**: files a record's importer reads besides its own (a glTF's `.bin` buffers) have class `Companion` and
  no record; they return to `Unclaimed` when no record names them.
- **Importers' Analyze** (cheap facts of the source, never a build): `Texture` (`stbi_info` on a header prefix: Width,
  Height, Channels, HasAlpha; since M8 a `variant:<Space>` sub-entry, typed `frt.Texture`, per name its
  `Settings.Variants` lists: "Textures (M8)"), `Model.Gltf` (cgltf on the JSON chunk: counts,
  `mesh:`/`material:`/`image:` sub-entries, external URIs as `Build|Path|Declared` edges, buffers as companions; since
  M9a `mesh:#flat` and `material:#default` first, a glTF material Assimp does not import flagged `NoBuild`, and
  `Hard|Declared` edges from the record to what its model imports, `<file>#<label>` in import order: "Models (M9a)"),
  `Material.Legacy` (`.frtmat.yml`, for the migrations and `MIG002` since M7: below), `Input.Legacy` (the version 1 input
  files, for the migration and `MIG002` since M10; `.frtinputmap`: `Actions.Name`, an edge per action, Primary;
  `.frtinputaction`: `Kind`), `Raw`; since M5 `Document` (`.frt` data assets and tables, since M7 `frt.Material` and since
  M10 `frt.InputActionMap` and `frt.InputAction` documents too, "Documents" below) and
  `DataTable.Csv` (a `.csv` a rule or its meta claims, "Data tables" below); since M9c `Texture.Psd` (`.psd`: its header
  sections, the Texture importer's record), `Texture.Krita` (`.kra`, `.ora`: the zip directory and the start of the
  merged PNG) and `Model.Blender` (`.blend`: its header, and its sub-entries from the label index of its last export,
  else `LabelsPending`; `ImporterUnavailable` with `IMP010` where Blender is missing: "DCC sources (M9c)"); since M6 a
  game module's own importers (`SGameTypeRegistrar::Importers`), whose files its module's importer analyzes
  (`FindAssetImporter` falls back to the game rows; they are never recorded `ImporterUnavailable`). A schema-free scan
  finds `$asset` references in any parsed tree, and gathers a document of a type no module registered (`Schemaless |
  StaleTags`).
- **Legacy materials** (M7 decisions 15, 16, 20; `Pipeline/Importers/LegacyMaterialTree.h`). `Material.Legacy` claims
  `.frtmat.yml` (versions 1-3, and the v4 body under a legacy header that `migrate material-refs` leaves), converts the
  file with `ConvertLegacyMaterialTree` and gathers it as the `frt.Material` document it becomes: its fields are tags, a
  v4 body's `$asset` maps are Soft edges, and each remaining legacy texture path is a `Build|Path` edge with a `REF007`
  notice (a machine path: a warning, no edge). In versions 2 and 3 a null value decides nothing and is left out, as the
  legacy runtime's reader skipped it; a v4 body under a legacy header may carry its own `$type: frt.Material` and
  `$version: 4`. A file the conversion refuses (a malformed colour, a texture that is not text, an unknown version), and
  one outside FRT's YAML subset (a duplicate key, an alias: both migrations refuse it too), keep their records with an
  error. Since M7 the importer names no build, so nothing builds or loads a `.frtmat.yml`:
  its records list what the material migrations convert and what `MIG002` reports ("Materials (M7)"). The engine and
  the templates have none since M7's content migrations.
- **Builds** (M7 decision 21). Every importer names its own builds (`IAssetImporter::GetBuilds`), game and Core
  importers alike: `Raw` → `Raw`; `Document` → the routed asset type's `DocumentBuilder` (`DataAsset`, `DataTable`,
  `Material`); `DataTable.Csv` → `DataTable`; `Material.Legacy` → none since M7; `Texture` → `Texture` since M8, for
  the file and for each of its `variant:<Space>` sub-assets (a target without an RHI, `Win64-Headless`, has no texture
  build: M8 decision 29); `Model.Gltf` since M9a `Model` for the file, `Mesh` for its `mesh:#flat` and `Material` for
  its `material:#default` and each glTF material Assimp imports, every one fed by the record's Translate step (none for
  an `image:` or a glTF-native `mesh:` entry, or a material flagged `NoBuild`: "Models (M9a)"). `Input.Legacy` names
  none: the `.frt` documents of the two input types use `DataAsset` (M10).
- **Two types per record** (M5): an asset type (how it loads: `CAssetTypeRegistry`, `Assets/AssetTypes.h`, indexed by
  `EAssetTypeIndex`: `frt.Unknown`, `frt.Raw`, `frt.Texture`, `frt.Model`, `frt.Mesh`, `frt.Material`,
  `frt.InputActionMap`, `frt.InputAction`, `frt.DataAsset`, `frt.DataTable`) and a reflected type (what its data is: the
  type table that holds its tags). Core's asset types other than `frt.DataAsset` share their reflected type's name, so
  the dump prints ` assetType=` only where the two differ (data assets: `type=Game.WeaponData assetType=frt.DataAsset`).

### Rules (`Assets.yml`, `Assets/Pipeline/Rules.h`)

Each mount's `Config/Assets.yml` and any folder's `Assets.yml` (FormatVersion 1) say what is scanned and how files are
imported (design §3.5). A file's chain is its folder's file, each ancestor folder's up to the content root, the mount's
`Config/Assets.yml`, then - for every mount but `/Engine` - the engine's `Core/Config/Assets.yml`; no other mount's
rules ever apply. Per field, the deepest file that sets it wins, and within a file the first matching rule.

- `Scan.Include` narrows (every chain file that lists patterns must match), `Scan.Exclude` accumulates and always
  wins (an excluded folder is not descended, its rule files are never read), `Scan.Raw` makes files `Raw`,
  `Scan.Quiet` keeps an unclaimed file out of `RULE002`. Built-in excludes cover dot-names (watcher fences
  among them), `~$*`, `*.tmp`, `*.orig`, `*.meta` (split out as metas, see above), Blender's and Krita's backups, `Thumbs.db` and
  `desktop.ini`; symlinks and junctions are never descended.
- `Importers.Exclude`, `Types.Include`/`Types.Exclude`, `Presets` (`<Importer>/<Name>`, typed by the importer's
  reflected settings type, the innermost definition wins), `Rules` (`Match`, `Type`, `Label`, `Preset`, `For`, `Settings`,
  `Importer`, `Labels`, `Cook: Auto|Always|Never|EditorOnly|DevelopmentOnly`, `Chunk`, `Targets`, `Final`),
  `Validation:` (code -> `Error|Warning|Info` under that scope).
- A rule's or a preset's settings apply to the files whose importer's settings type is the rule's or derives from it
  through `BaseName` (`IsSettingsSchemaOf`, M9c): `frt.BlenderSettings` derives from `frt.GltfSettings`, so a
  `Model.Gltf/*` preset and a `For: Model.Gltf` rule apply to a `.blend`, while a field of `Model.Blender`'s own
  (`Scene`, `Collection`, `ApplyModifiers`, `IncludeHidden`) never reaches a `.gltf` (under `For: Model.Gltf` it is an
  unknown setting, `RULE001`). Beside `Importer:`, `For:` names that importer's table or a base of it (`Importer:
  Model.Blender` with `For: Model.Gltf`); any other table is `RULE001`. The normalised text keeps a `For:` that names
  another table than the importer's own, a base included, so the two rules hash apart: with the base's `For:` the rule's
  settings reach every file of a derived table, not only its importer's.
- A file with any error is rejected whole (`RULE001` with file, line and column) and its last good rules stay in force;
  a malformed file never stops start-up.
- M3 deviations from the design: `Scan.Quiet` alone makes an unclaimed file quiet - a file of an excluded importer, or
  of one with no implementation in this build (none of Core's since M9c: `Document` and `DataTable.Csv` came in M5,
  `Texture.Psd`, `Texture.Krita` and `Model.Blender` in M9c), stays `Unclaimed` and raises `RULE002` unless quiet; a
  tool this machine lacks never makes a file `Unclaimed`: a `.blend` is `Model.Blender`'s whether or not Blender is
  found, and its record is `ImporterUnavailable` with `IMP010` (M9c decision 36); `Type`/`Label` rules may not set the
  importer or an Analyze-relevant setting (since M8 every texture setting is one, and since M9a every glTF setting, so a
  `Type` or `Label` rule that sets a texture or `Model.Gltf` setting, inline or through a preset, is `RULE001`, as one
  that sets a CSV setting); `Cook`'s keys but the two below are validated and listed, never acted on
  (`Validation.Naming` is acted on by `validate` and the Asset problems panel alone, `NAME002`); `Safety` is a mount's
  own (`CRulesEngine::GetSafety`, `ReadSafetyOfRuleFile` for hosts), read by M4's lifecycle. Since M10 a package and its
  queries follow three of the mount-level keys. `Cook.CookedTags` lists, per type, keys that runtime queries can name
  besides those the code marks: an engine type's keys, and `$Labels` for any type. `Cook.PathLookup: false` keeps mount
  paths out of the package: a query names none then, in dev either (`COOK004`), and a load by path finds nothing in the
  package, though dev still resolves it. `PrimaryAssetTypes` is a list of `{ Type, Directories, Cook }`: `Cook` is the
  cook rule of the type's records, derived types' too, where no rule and no meta gives one, and below its `Directories`
  only when it names any; `validate` warns with `RULE003` about a primary asset outside its type's `Directories`. The
  mount's own file is asked first, then the engine's. `Types` and `Type` selectors name reflected types (M5), derived
  types included through `BaseName`; a name no module has registered yet is kept and matches nothing until a module
  registers it, and the semantics hash hashes the names, never runtime TypeIds. Importer settings are reflected
  `ImporterSettings` types (`frt.TextureSettings`, `frt.GltfSettings`, `frt.CsvTableSettings`; M5; since M9c
  `frt.BlenderSettings`, `Model.Blender`'s, derived from `frt.GltfSettings` with its base's fields first, at the base's
  indices): rules, metas and `explain` read their fields, defaults and enum values from the type registry, as rule-file
  text, so every hash stayed as it was. A field marked `meta::AnalyzeRelevant` enters the `AnalyzeHash`: the four
  `frt.CsvTableSettings` fields, since M8 every `frt.TextureSettings` field (`ColorSpace`, `Mips`, `Compression`,
  `MaxSize`, `Variants`; M8 decision 25) and since M9a every `frt.GltfSettings` field (`Hierarchy`, `Tangents`,
  `ScaleFactor`; M9a decision 11), and since M9c every `frt.BlenderSettings` field (the three and `Scene`, `Collection`,
  `ApplyModifiers`, `IncludeHidden`), so a CSV, texture or glTF setting edit re-analyzes exactly the files it applies to
  (for a texture a `stbi_info` over its header prefix, since M9c also over a `.kra`'s or `.ora`'s merged PNG, and the
  engine's own header read for a `.psd`, which reaches the catalog's `InputsOf`, so a loaded texture reloads; for a glTF
  a cgltf parse of its JSON, after which its warm steps take the main thread's fast path); an `Importer:` or `Scan.Raw`
  change does too. So does a `Types` or `Validation:` edit that changes what they filter, for the files under it: a
  record keeps its sub-entries and Analyze problems as they were filtered, so each record's `AnalyzeStamp` covers the
  effective type filter and Validation overrides of its folder (`CRulesEngine::GetAnalyzeFilterHash`; nothing filtered
  leaves the stamp of the settings alone).
- **Hashes.** A rule file's `RulesHash` covers its normalised entries (comments and formatting change nothing; 0 = no
  file). The *semantics hash* covers what turns those texts into results - the importer table (with each importer's
  availability and asset type names, since M5, and since M9a each importer's `AnalyzeVersion`, so an importer upgrade
  re-evaluates every mount once in memory and analyzes that importer's records again), the rules engine's version (3
  since M9c: which tables a rule's settings reach; 4 since M10: a `PrimaryAssetTypes` entry's `Cook`), the target - and the
  registry always resolves with an empty target,
  so every host agrees. A snapshot's `RulesBasis` is the semantics hash, plus for `AssetRegistry.snapshot` the engine
  file's `RulesHash` that `/Project` and the plugins fall back to; a different basis at load drops the file's RULEFILES
  rows, and its mounts are re-evaluated (in memory: glob matching, Analyze only where the `AnalyzeStamp` changed), so an
  M9c build's first start re-evaluates every mount once.
- **`Local/Assets/Rules.cache`**: the rule files as JSON lines (`{"format":"frt.rules.cache","version":1}`, then per
  file `{"kind":"file","mount","folder","file","level","hash","malformed"}` and per entry `{"kind":<section>,"mount",
  "file","line","rule","text"}`), for hooks and Lua that never parse YAML. Only the writer-lock holder writes it.

### Problems

Each problem has a `Subject` (the mount path of the file or folder, as spelled on disk), a `File` (the rule or source
file relative to the mount's owner root: `Config/Assets.yml`, `Core/Config/Assets.yml`, `Content/Art/Assets.yml`), line
and column; absolute paths appear only in messages. They are kept per subject and source: `Scan` (PATH001-003,
unlistable folders, skipped links), `Rules` (RULE001), `Analyze` (importer diagnostics, REF007, a failed Analyze with
code 0; since M5 the documents' and CSV tables' TYPE, DATA and ROW problems, at a `FieldPath` such as
`Rows.Rifle556.Damage`), `Unclaimed` (RULE002, recomputed once companions are known), `Registry` (REF006 and PATH001 of
edges; since M5 also REF002-004, REF009, DATA005 and NAME001, since M10 NAME003, computed at each commit and again after
a snapshot load, and REF001 and REF005, from the end of the initial scan on; none of them is stored in a snapshot),
`Lifecycle` (what the meta lifecycle reports: META*, VCS00x, and the hosts' MIG001) and `Build` (the build service's,
for as long as a step fails: listed beside the registry's problems, never in the registry and never stored). What the
source code names (`REF006`, `REF008`, `REF010`) and which half of a pair is not tracked (`VCS003`) come from the source
scanner and from the status table of version control; the registry holds neither. A rule file's `Validation:` overrides
the severity of every source but `Rules` (a file cannot silence its own RULE001) and `Registry`, whose severities are
fixed.

| Code | Rule | Severity | Source |
|---|---|---|---|
| `PATH001` | two files or folders whose names differ only in case (portable fold) in one folder (so, at the first differing folder, any two paths of a mount); an edge whose path matches two records | error (a warning before M4) | Scan, Registry |
| `PATH002` | a name illegal on a supported platform, or not valid UTF-8 | error (a warning before M4) | Scan |
| `PATH003` | a mount-relative path longer than 180 UTF-8 bytes | warning | Scan |
| `RULE001` | a rule file error: unknown key, wrong type, bad glob, unknown importer, setting, preset or target, a mount-level section in a folder file | error | Rules |
| `RULE002` | an unclaimed file not in `Scan.Quiet`, once per folder and extension; for `.csv` files the message has the rule that makes them tables ("A CSV file as a table") | warning | Unclaimed |
| `RULE003` | a primary asset outside the `Directories` that `PrimaryAssetTypes` lists for its type; move the file, or add its folder (M10) | warning | `validate` |
| `REF001` | a declared reference that resolves to nothing: the message says where the asset last was and names the first candidate; and a file that a model needs beside its own (a glTF's `.bin` or image) and that is not there: "it needs /Project/Props/Duck.bin, which is not there". Not for a build input, which its importer reports, and not before the initial scan is complete | warning (a cook that meets one stops with `COOK001`) | Registry; the files that a model needs: `validate`, the editor |
| `REF005` | a reference to a sub-asset whose label its asset no longer has, or to a model's `image:` entry whose image lives in a file of its own (refer to the file); silent while the labels are pending or the importer is unavailable or failed | error | Registry |
| `REF006` | a reference that resolved through an alias (a meta's `Aliases`, a renamed sub-asset's new label), a former path (`FormerPaths`), a primary asset's former name (`FormerNames` or the id ledger, M10), a row's former key, or a path, or a sub-asset's label, spelled differently from the file's; and an `FRT_ASSET` with a former GUID or with a path beside its GUID that is not the asset's | info | Registry; for the source code its scanner: `validate`, the editor |
| `REF007` | a legacy path reference in data: a `.frtmat.yml` material's texture path that `migrate material-refs` has not converted (a project behind; the engine and the templates have none since M7) | info | Analyze (`Material.Legacy`) |
| `REF008` | an `FRT_ASSET` in the source code that names no asset: no asset has its GUID or took it over (whatever its path leads to), or it has a path alone, and that is no current and no former one | warning; error at cook, whatever `Validation:` says | the source scanner: `validate`, the editor, the cook |
| `META001` | an included file without a `.meta` after the creation delay | error with `--ci`, guests or `Safety.AutoRepairMetas: false`, or when its content cannot be read to derive its GUID (in use, access denied: only that file waits); otherwise the owner creates the meta | Lifecycle |
| `META002` | an orphan `.meta`: its source is gone. Where an asset with its GUID lies somewhere else, the message names that place, and in `validate` and the editor it says whether the two metas have the same settings | warning | Lifecycle |
| `META003` | a duplicate GUID | error; with `Safety.AutoResolveDuplicates` the owner re-GUIDs the losers, once the file that keeps the GUID can be read and is seen to hold it | Lifecycle |
| `META004` | a broken meta: a parse error, conflict markers, two `Guid:` lines | error | Lifecycle |
| `META005` | a meta that parses and is not canonical (`resave --metas` rewrites it); never one a newer engine wrote, which this build reads and does not rewrite | warning | `validate` |
| `META006` | a meta whose case differs from its source's | error | Lifecycle |
| `META007` | a meta beside a file the rules exclude (a rule file too), or beside one of a class that takes no meta (a companion, an unclaimed file); a file that no scan has come to yet gives no row | warning | `validate` |
| `META008` | `MissingMeta`: a lost meta that no repair will restore (no verified copy, its GUID live in another meta, a read-only file or `Safety.AutoRepairMetas: false`), or a new file that an orphan meta matches and that is not paired automatically (ambiguous, read-only, or `Safety.OrphanPairing: false`) | error | Lifecycle |
| `META009` | an orphan meta that matches a new file and is not paired with it automatically: by content outside the move window, or a match that `META008` reports (relink suggestion) | info | Lifecycle |
| `VCS001` | CRLF in a hashed FRT text file; since M6 such a source builds Transient (in memory, never written to the DDC or `BuildState`; a `.csv`'s Translate step and its table both, M10) and still loads | error | Lifecycle (metas), `validate` (rule files; `.yml`, `.frt`, `.csv`, `.ini`, `.frtinputmap`, `.frtinputaction` sources), the build service (a source it builds) |
| `VCS002` | the VCS refused a write (`CheckOut`, `Move` or `Delete` failed); its operation wrote nothing, unless the message says otherwise. The message names every file that could not be checked out, or the one that stood in the way of a move or a deletion | error | the command, the lifecycle's repair |
| `VCS003` | an asset and its meta tracked differently ("generated locally: commit it"), or new files that the VCS did not add after a command, which is done all the same: the first by name, how many others, and the VCS's own message | warning | in the editor the status table of version control (every pair, "Version control status"); `validate` (every pair, one `StatusOf` per provider); Lifecycle in a tool host (a meta this process created); the command |
| `VCS004` | a Git LFS pointer file where a source is expected; never imported or hashed into a GUID | error | Lifecycle |
| `MIG001` | a repository behind the engine: its `Schemas/Migrations.yml` is missing, malformed or lacks a step this engine requires (since M7 also `material-refs` and `documents.material`, since M10 `documents.input`); or ahead of it, the file a newer engine's `FormatVersion` (open it with that engine) | error | `validate`; the hosts' gate (`scan`, `status`, a refused AssetTool run, `CEngine`) |
| `MIG002` | a leftover legacy pattern: from M7 a `.frtmat.yml` asset in a repository root whose `Schemas/Migrations.yml` records `documents.material` (one merged from an old branch, say); since M9a, in a root whose file records `model-materials`, a `<stem>_mat<N>.frt` material document beside a `<stem>.gltf` or `.glb` whose meta has a `SubAssets.Remap` map and a label for N (Assimp's appended default included), when neither sibling's `Remap` names the document and its `base:` names no sub-asset of either sibling (a `_mat<N>` file beside a model with no `Remap` map is standalone by evidence and not reported); from M10 a `.frtinputmap` or `.frtinputaction` in a repository root whose file records `documents.input`; for a texture's colour space, in a root whose file records `texture-colorspaces`, a material document's texture field (albedo and emissive `Srgb`, metallic-roughness `Linear`, normal `Normal`; occlusion has no slot) whose reference names a texture built in another space than the slot's: the main asset's effective `ColorSpace` (rules plus meta), or the variant's space for `sub: "variant:<Space>"` (on the document, `FieldPath` the field); at run time the GPU scene logs the same code once per texture and slot space when a claim's texture is published in another space (a default-string use no document shows) | warning; the message is the fix-it: run `FRT.bat assets migrate material-refs`, then `FRT.bat assets migrate documents` (`documents` alone for a file at the legacy header's `version: 4`, the only one it takes; `--engine` on `/Engine`); for a colour space, run `FRT.bat assets migrate texture-colorspaces` (for a texture of another repository root, whose own step counts only that root's uses: list the slot's space in its meta's `Settings.Variants` and claim it with `sub: "variant:<Space>"`, or use a texture of this root); for a `_mat<N>` document, run `FRT.bat assets migrate model-materials --material-uses=<file>` (`--engine` on `/Engine`) to make it the model material's override, or rename it if it is standalone; for a version 1 input file, run `FRT.bat assets migrate documents` (`--engine` on `/Engine`), or delete it with its `.meta` where the input document it became is beside it | `validate` (not `--quick`, but for the paths asked for), the Asset problems panel; the GPU scene (run time) |
| `TYPE001` | a missing or unknown `$type`, a registered type of a role other than `DataAsset` that no asset type names as its document type, or a `$rowType` that is missing, unknown or not of role `TableRow`; the data is preserved | error | Analyze (`Document`, `DataTable.Csv` at `Settings.RowType`); `validate`'s one info per project whose game module is not loaded ("N document(s) not checked") |
| `TYPE002` | the schema lock does not match the code: a serialized name gone without a FormerName or upgrader, a kind changed outside the built-in conversions without a version bump, a former name reused, or an enum entry's former name reused (another entry's name or former name) | error | `schema-lock`, `validate` (the project's lock), Core-Test (Core's, `CoreSchemaLockTest`) |
| `TYPE003` | unknown fields in a data file, preserved and written back | warning | Analyze (once per CSV column, at its header cell) |
| `TYPE004` | `$type` is not the first key of a `.frt` document: not canonical, the next save moves it first | warning | Analyze |
| `TYPE005` | a `$version` or `$rowVersion` above the registered type's: written by a newer build, gathered by the fields that match and never rewritten | warning | Analyze; `resave` skips such a document |
| `DATA001` | a `Required` field is empty: a reference unset, a string or an array empty | error | Analyze |
| `DATA002` | a value outside its `Range` | error | Analyze (tool builds: `Range` is editor data) |
| `DATA003` | a `Unique` row field repeated within its table | error | Analyze |
| `DATA004` | an enum value that names no enumerator | error | Analyze |
| `DATA005` | a reference to a type its field's `AllowedTypes` does not list | error | Registry (tool builds: `AllowedTypes` is editor data) |
| `DATA006` | a CSV column that cannot hold its field (an array, keyed array, string map, a struct without a dotted column, a flag set or a custom value: use a `.frt` table) | error | Analyze (once per column, at its header cell) |
| `DATA007` | a `meta::Validate` function failed; since M10 also an input map's binding that does not parse, an empty one however it is written (`""`, `~`, a dash alone) included (error), or whose options count for nothing: unknown, without a value that parses, a `scale` or `deadzone` that is not finite (one warning per binding, naming them all) | the validator's; error by default | Analyze (on the worker, or the registry's main-thread step for a type no worker may construct) |
| `DATA008` | a CSV format problem: BOM, delimiter or decimal mismatch, quoting, Excel mangling | warning; error for a ragged row | Analyze (at the cell, or at `Settings.<field>`) |
| `DATA009` | a value its field cannot hold: text in a number or bool field, a number past the field's width, a malformed reference map or a reference text of the wrong form (since M7 also a material's root `base:` that is no reference map to an asset), a struct, string map, keyed array or row that is not a map (a keyed array written as a list or a single value is reported when the document is read since M10, as the cook refuses it), an array that is not a sequence, a custom value its type cannot read; the field keeps its default, and the text is preserved | error | Analyze (at the value, with its field path; for a CSV table at the cell) |
| `ROW001` | a row key's format, a case-only duplicate key, a RowId collision, a key whose id equals another row's pin | error | Analyze (the gatherer, the CSV codec and the schema-free scan) |
| `REF002` | a dangling row reference, with a "did `Rifle` become `Rifle556`?" candidate: a key that appeared in the change that lost the row | warning; error at cook | Registry. The pin fix-it (`fix`, "Pin row" in the Asset problems panel) exists only where a candidate is named: in the process that committed that change, or from the id ledger for an id it holds (one once pinned). Once a hand rename is committed and the snapshot written, a later process still reports `REF002`, with no candidate and no pin to offer: the ledger holds a row's id only once it was pinned, so write the `$id` pin by hand, or clear or update the references |
| `REF003` | a reference whose target's type is not the one its field expects | error | Registry |
| `REF004` | a hard reference cycle | error | Registry (on every record of the cycle) |
| `REF009` | a hard reference in a `TableRow` type, or a hard `TRowRef` in a `Primary` type, with its closure size | warning | Registry |
| `REF010` | an `FRT_ASSET` with a path alone, also behind a GUID of zeros: a move made outside the editor breaks it, and a package without the path table (`Cook.PathLookup: false`) cannot find it | warning; error at cook with `Cook.PathLookup: false`, whatever `Validation:` says | the source scanner: `validate`, the editor, the cook |
| `NAME001` | two primary assets with one `Alias:Name`; neither resolves by name. Where one is a version 1 input file beside the document that replaced it, the message says to carry over what a branch changed and delete the old file with its `.meta` (as `MIG002`) | error | Registry (at commit, on both assets) |
| `NAME002` | a name that `Validation.Naming` does not allow for its type | warning | `validate`, the Asset problems panel |
| `NAME003` | a primary asset's former name (its meta's `FormerNames:`) that resolves to nothing: two assets claim it, or a live asset has it as its current name; in `validate` also, as information, a former name no reference in data uses (M10) | warning; info for an unused one | Registry (at commit); `validate` |
| `META010` | the id ledger (`Schemas/Ids.lock.yml`, `Safety.IdLedger`) is behind the live row pins, aliases and former names; `fix` appends the missing entries | warning | `validate` (`fix` appends the missing entries; the owner editor appends them when idle) |
| `LOAD001` | a load failed and its placeholder was published: a failed build or decode, a DDC read that missed twice in one load, a type gone after a module reload (or no runtime loader for it), an asset gone or now of another type while its slot loads, an unknown id or name once the initial scan is complete (dev), a typed handle of the wrong type; the line says which, and for a transient, which has no file, it names the generator, the id and the code that registered it. Since M7 also a material: a failed build or reload, or a `.frtmat.yml` (which has no build). Since game module ABI 11 (M10) no game call takes a file's path: a mount path the catalog does not hold is an unknown name (`the path <path> names no asset the catalog holds`), its pointer empty, and no file is created for it. Since M8 also a texture whose GPU writes failed or were refused (dev builds answer it with the generated checker, and the GPU scene adds a line per claiming material and slot; a reload's failure keeps the texture published before) and a texture that finalizes where no GPU pool is installed ("frt.Texture has no GPU pool in this host"; a headless host never gets that far: its texture has no build, or is not cooked); a texture whose build, read or decode failed answers the dev checker too once a material claims it, with a line per claiming material and slot. Since M9a also a mesh whose GPU buffers could not be created or whose writes failed or were refused (`<mesh> (the mesh of <model>): its GPU buffers could not be created: <why>`; its model draws nothing until a replacement publishes), a model or mesh that does not decode or finalize, a `FromMesh` mesh no loader takes, and a failed reload of a model's companion (one line per listed slot of its loaded closure: "Models (M9a)") | error (logged once, with the instigator chain) | the streamable manager and the slot API at run time (M6) |
| `LOAD002` | a synchronous load outside a loading phase: a `LoadNow` in any form, one of a resident asset too (`TryGet` gives a resident asset without a load), or since M10 a handle's or a load set's `WaitUntilComplete` on something that is not complete yet ("Loading at run time (M6)", loading phases) | warning; error with `SyncLoadPolicy=Fail` | the streamable manager at run time (M6) |
| `LOAD003` | an asset not in the package: the cooked catalog does not hold the id or name, or a loose chunk failed to read; since M8 also a packaged texture whose GPU writes failed or were refused, or one that finalizes where no GPU pool is installed, and since M9a a packaged mesh or model that fails to decode or finalize, or a mesh whose GPU writes failed (as `LOAD001` in dev) | error | the streamable manager over a cooked catalog (M6) |
| `LOAD004` | a cooked stream that does not read: an import index outside the cooked import table, or bytes the type cannot take (an import the catalog cannot resolve is no failure: it keeps its authored id) | error | the data, table and raw decoders (M6) |
| `LOAD005` | a loose cook's cooked registry does not match the executable: a missing file, a registry of an older format (since M10 format 2, from before the tables of queries, too: package again), a type whose cooked query keys are not this executable's, or which has some here and no table in the file (since M10; package again), an unknown type name, a `TypeVersion`, `SchemaHash`, `DefaultsHash` or (rows loaded in place) `LayoutHash` mismatch, a bad header or section hash, `CookId` or `Target`, a malformed section | fatal | the cooked-registry mount at start-up (Release, M6) |
| `COOK001` | a cooked asset references an uncooked or `Never` asset, with the instigator chain (`<instigator> → <referrer>.<field> → <target>: <reason>`); since M7 also a record whose importer names no build (a leftover `.frtmat.yml`) and until M9a a model's `material:` sub-asset (cooked since: "Models (M9a)"); since M8 a sub-asset of a cooked kind that nothing builds - a glTF's external `image:` entry ("reference the image file <path> (its texture record)"; until M9c "no build in M9a: reference the image file") or since M9c an embedded one with no build ("image:<label> has no build: an image embedded in the model that no built material uses or that is no PNG or JPEG, or a file no importer claims"), and since M9a a glTF-native `mesh:<name>` entry ("built only under Hierarchy: Preserve") and a glTF material Assimp does not import ("material:<label> is used by no mesh Assimp imports", from any file, its own model's included) -, and an import of a cooked Header that no reference of the asset makes (a material's textures from its `base:`) and that is neither cooked nor target-excluded, reported on the importer with the import and why | error | `cook` (M6) |
| `COOK002` | an `SAssetId64` or path-hash collision in the cook (two different texts with one hash), two different bundle names with one hash (of one type or of two), two live redirects that give one id to two assets, or a meta's `Aliases:` entry that is the id of another cooked asset; never the id ledger's entries, never sub-asset labels that differ only in case, and never a renamed sub-asset's label whose id another sub-asset of its file keeps | error | `cook` (M6) |
| `COOK004` | a runtime query, or a tag read by a game, names something a package does not have: a field without `meta::CookTag` (the message names the type and the field), rows of a type without `meta::CookRowTags`, an editor scope such as `$Folder` or an unlisted label; the query does not compile, in dev exactly as in a package (M10) | error | where a query is compiled: `CAssetManager` at run time |
| `BUILD001` | a build step failed or crashed; the builder or the scheduler says why (a material's `base:` that names nothing, is no material, names a sub-asset by a native id (`sub: $hex`; name a model material by its label), names a label its model no longer has (at `base`, since M9a), or whose output the build service cannot hand over (built in memory only, or gone from the DDC); since M9a a glTF's Translate step - Assimp's error, `Hierarchy: Preserve` (at `Settings.Hierarchy`), an unknown setting name or a non-positive `ScaleFactor` at its field, a missing `.bin` (naming its URI), Assimp's material count or a named material differing from the glTF's, a colliding label -, a `SubAssets.Remap` target that is no `frt.Material` (at `SubAssets.Remap.<label>`), and a Translate step that asks for an upstream (`GetUpstream`, `GetIntermediate`) or returns `NeedInputs`; since M8 a `base:` that names a texture, whose Header the Material builder refuses ("base: the output of <id> is no cooked Header: a reflected payload has bulk chunks"), an image that does not decode, and one whose sides pass 16384 once `MaxSize` is applied; a cycle; an input with no build step) | error | the build service and its builders (M6; material bases M7); `cook`: every failed build step of a cooked asset, the builder's or the scheduler's (`cycle: ...`, `its input '...' failed`, `needs '...', and there is no build step for it`), as `its build failed: <the step's failure text>`, a failed rebuild after a DDC value that could not be copied included, and an importer this build does not have (M7); `--keep-going` lists every one |
| `BUILD002` | two builds of one step with one key gave different bytes: the builder is not deterministic (`build --determinism-check`, `-Ddc:Verify`, and the editor's Rebuild, which stores the new output) | error | the build service |
| `IMP010` | an importer unavailable on this machine: the external tool it needs is missing, too old or cannot start (a `.blend` without Blender: "Blender not found: set `[Tools] BlenderExe=` in `Local/UserSettings.ini`", or the precise reason); the file stays registered as `ImporterUnavailable`, keeps its meta and identity, is never built and never dropped, and it and the sub-assets the registry holds resolve to the Failed placeholder with the text; so does a sub-asset id that the registry never held, where a document in the project names it (M9c) | warning; error for an asset in a cook set or an `assets build` | Analyze; `cook`, `assets build` |
| `IMP011` | a layered texture without a usable flattened image: a `.psd` saved without "Maximize Compatibility" or whose composite the reader cannot take, a `.kra` or `.ora` without its `mergedimage.png` (M9c) | error | Analyze; the build service |
| `IMP012` | a DCC source uses an input outside every mount (a `.blend` that links `C:\Users\<name>\Desktop\wood.png`): pack it into the `.blend` (File > External Data > Pack Resources), or move the file into a mount (M9c) | error, whatever `Validation:` says | the build service (the tool's Translate step) |
| `DATA010` | a cross-asset validator (`IDataValidator`) reported a problem; the message starts with the validator's name. Since M10 also `Input.ActionKinds`: an input map's `KindOverride` that differs from the kind its action has, or repeats it (a warning, `validate` and the Asset problems panel only, not the cook) | the validator's; error by default (a folder's `Validation:` list applies) | `validate`, the Asset problems panel and `cook` (M6; never the editor's commit path) |

The engine and the templates are clean of PATH001-003, RULE001-002 and errors, since M7 of `REF007` and `MIG002` too
(since M8 of `MIG002`'s colour-space pattern as well, statically and in every run, and since M9a of its `_mat<N>` and
caller-default patterns), and every file of theirs that takes
a meta has its committed one: the golden dumps assert it (Core-Test runs them with the lifecycle reporting, so a
metaless file is a `META001` error there), and `FRT.bat verify` runs `validate --ci` on each, with each template's game
module built and loaded.

### Queries (`Assets/Registry/AssetQuery.h`, `QueryEngine.h`)

One text syntax serves `FRT.bat assets query`, the Content Browser, the asset pickers and the Data Browser (design
§5.8): `rifle "assault rifle"` (substring of name or path), `type:Texture` / `t:` / `type=frt.Texture`,
`dir:/Project/Data` (recursive; `dir=` that folder), `label:Boss` / `-label:Debug`, `vcs:modified` / `-vcs:clean` (the
state in version control, which only the editor knows), `Width>=1024 Name:Rif` (`:` is a prefix for text, equality
otherwise), `Key in (a,b)`, `ref:X` / `ref:~X` / `dep:X` (referencers, transitive referencers, dependencies; X is a
mount path with an optional `#label`, an `Alias:Name`, an `Alias:Name#Row`, or a unique name), `is:<predicate>`, `or`,
`( )`, `order:Key [asc|desc]`, `limit:N`, `rows` / `table:X`. Errors carry the column of the term at fault.

- **Types** (M5): `type:X` (`t:`, `$Type`) looks `X` up among the reflected types first (matching `$Type`, derived types
  included; `type=` exact), then among the asset types (`type:frt.DataAsset` lists every data asset). A short name
  (`type:WeaponData`, `type:Texture`) is the segment after the last dot and must name one type across both registries;
  otherwise a positioned error lists the candidates.
- **Rows** (M5): `rows` matches the rows of data tables instead of assets (`rows type:AmmoRow Damage>10`), `table:Ammo`
  the rows of one table (`DataTable:Ammo` first, then a mount path); a row's `$Name` is its key and its `$Path`
  `<table>#<key>`. Enum tags compare by name (`DamageType=Fire`); result columns show enum names and units. A query's
  enum literal, like settings text, matches an entry's name byte for byte, then in any case, then a former name byte for
  byte, then in any case (M6), so a former name never shadows an entry's name.

- **Former names** (M10). A reference literal `Alias:Name` finds an asset by a name it had before (its meta's
  `FormerNames`, else the id ledger), after the names assets have now; a name that two metas list finds neither
  (`NAME003`). Its row, `Alias:Name#Row`, is found by the key it had before too.
- `is:` with data: `broken-ref`, `unused`, `legacy-ref`, `excluded`, `problem`, `stale-tags`, `primary`, `redirected` (an
  edge of its own resolved through an alias, a former path, a former name or a row's former key) and `pending-meta` (its
  file gets a meta and has none yet; a type-excluded file never gets one); since M5 `redirected` also lists records loaded through
  a former name, a former type name or an upgrader (`LoadedThroughRedirect`) and rows resolved through a pin or a CSV
  rename, and `broken-ref` a row reference whose table lacks the row and a model whose own file needs another one that is
  gone (a glTF's `.bin` or image). `unsaved` parses and matches nothing until M11 (a note says so): M6 runs an open
  document's unsaved edits as transient builds, and the registry's overlay of them is M11's.
- System columns, for predicates, `order:` and result columns: `$Type`, `$Name`, `$Path`, `$Folder`, `$Labels`, `$Size`,
  `$ImportStatus`, `$Problems`, `$Referencers` (distinct referencing files), `$Dependencies`, `$CookRule`, `$Chunk`,
  `$PrimaryName`, `$Vcs` (the state in version control of the file and its meta, "Version control status"); tag keys per
  type (`frt.Texture`: Width, Height, Channels, HasAlpha - its colour space, mips and mean colour are its build's and
  its payload's, `graphics::STexture` since M8, not tags; `MeanColor` waits for a first reader; `frt.Model`: MeshCount,
  MaterialCount, ImageCount, VertexCount, TriangleCount; `frt.Mesh`: VertexCount, TriangleCount, a glTF-native
  `mesh:<name>` entry's facts - the built `mesh:#flat` (M9a) has no tag, its facts being its build's; since M5 these
  come from Core's import-facts reflected types, key for key as before, and a reflected data or row type adds a key per
  searchable field path, see "Types and reflection"; since M7 `frt.Material` is such a data type, a key per field path -
  `roughness`, `alpha.mode`, `albedo.texture` - so `type:frt.Material roughness>0.5` works and its texture fields are
  reference tags; since M10 the input types are too: `frt.InputActionMap`: `Actions.Name`, `Actions.Action`, the latter
  of documents only, as a version 1 file names its actions by path; `frt.InputAction`: `Kind`, an enum, compared by its
  whole name and ordered by its value).
- Sub-assets: a query returns main records, plus the imported sub-assets of a type that exists only as a sub-asset
  when a `type:` term names it (`type:Mesh` finds a glTF's meshes, its `mesh:#flat` included since M9a; `type:Texture`
  lists texture files, not the images a glTF names).
- Result order is deterministic: the `order:` key (absent values last), then the file's mount path (portable fold,
  then bytes), then the sub-entry label.
- C++: `CRegistryView::Compile`, `Run` and `RunText`; `ForEachColumnValue` and `FormatColumnValues` give a result
  table's cells. A compiled query belongs to one revision. Typed (M5, `Assets/Registry/TypedQuery.h`):
  `SAssetQuery().OfType<T>().Where(&T::Field, ECompare::Ge, 20.f)` and `CRegistryView::GetTag(record, &T::Field, out)`;
  a value that cannot compare with the field does not compile.

### Snapshots, journals and the writer

| File | Holds | Written by |
|---|---|---|
| `<engine>/Local/Registry/Engine.snapshot` (+ `Engine.journal`) | `/Engine` | the engine's owner: `<engine>/FRT.bat assets scan --engine` |
| `<project>/Local/Assets/AssetRegistry.snapshot` (+ `.journal`) | `/Project` and its plugins | the project's writer: the editor holding `Owner.lock`, `FRT.bat assets scan` |
| `<root>/Local/Assets/ProjectId` | a random id, so a copied snapshot is never taken for this root's | the root's writer, once |
| `<root>/Local/Assets/Rules.cache` | the rule files as JSON lines | the root's writer |
| `<root>/Local/Assets/OpJournal.log` | the planned steps of the operation in progress (checksummed frames, flushed before the first file is touched; emptied when it ends): files written, copied, moved and deleted, folders made and removed, each with what the file held when it was planned; rolled forward at the next start | the root's writer: the lifecycle's repairs, the asset commands and AssetTool's verbs |
| `<root>/Local/Assets/Undo/<operation>/` | the files that a command of the editor replaced or deleted, for its undo, and under git a second name of every file that an operation moves or copies ("An operation of the journal"); emptied when the process that owns the root starts or ends | the root's writer |
| `<project>/Local/Editor/AssetEditor.yml` | what the asset panels remember of the user: the folder, the open folders, the size of the tiles, the order, the recent assets, which panels are open, the signs for CSV files | the editor, never in a scripted run |

A snapshot is sections with their own layout versions and checksums; a bad section is dropped alone and only what it
held is rebuilt (design §5.3). `ASSETS` is at layout 7, `DEPS` at 6, `ALIASES` and `TYPETABLES` at 5 and every other section
at 4: M4 filled `ALIASES`,
`FORMERPATHS`, `METAS` and `TOMBSTONES` at layout 2, layout 3 writes a meta's `FILES` entry as its source's index, and
layout 4 writes `METAS` as its blocks (each copy naming its block and its source file), so an older snapshot is not
used: one cold start (M6 moved `TYPETABLES` to layout 5 and the journal to format 7: see "First start after M6"). M5 moved `ASSETS` and `DEPS` to layout 5 (two type columns, type names in one `TYPES` table
indexed by both, `TYPETABLES` keyed by name, an edge's expected type and name targets), then `ASSETS` to 6 and `ALIASES`
to 5 so that no snapshot of an unmerged M5 build is used, and the journal to format 6 (M4's identity state of format 4,
plus a record's type names, an edge's expected type and name targets, the computed tags of a deferred step, and the
revision a delta's validators looked things up in); see
"First start after M5". M10 moved `ASSETS` to layout 7 (a table's row type, and the former names), `DEPS` to 6 (the bundle
members) and the journal to format 8 (all three): an older snapshot loses both sections and what depends on them, an older
journal is not replayed, and the records are analyzed again. Since M10 a start says so: one line at Info for what a snapshot
file could not give (`AssetRegistry.snapshot is loaded in part, dropped: ...`) and one for its journal, none when all was
used. A type whose fields give no search key but references has a type table without keys since M10, so a reference moved
to another bundle while the engine was not running is noticed for it too. In memory a meta's row shares its source's path bytes (the path plus `.meta`) and interns no name. Losing
`METAS`, `ALIASES` or `FORMERPATHS` re-evaluates the file's mounts, which reads the metas again; losing `TOMBSTONES`
forgets them. The journal is replayed only beside its own snapshot. The journal holds the deltas committed since the snapshot (one checksummed frame per
commit; a torn tail is dropped) and is replayed when its header names the snapshot. The **loss contract**: losing any
of these files costs time, never correctness - a missing or rejected snapshot is a cold scan, a lost journal a rescan
of what it held, a lost ProjectId a cold start; the scan, rules and Analyze rebuild everything from `Content/`.
Snapshots are written from a view on a worker after 1000 records, after 60 s idle and at a clean exit.

### Registry service (`Assets/AssetRegistry.h`)

`CAssetRegistry` keeps the registry store (`Assets/Registry/RegistryStore.h`) current from the disk. The asset stage
(`CAssetStage`, M6; "Loading at run time (M6)") owns one in Debug and Development hosts with a project, headless too
(Development-Headless opens the DDC and builds like Development since M6), and `CEngine::GetAssetRegistry()` forwards to
it (null in Release, in tool hosts, in the project manager and with `[Assets] Registry=0`, where the stage runs a
private, read-only registry of `/Engine` for the fonts); game code never reaches it. Start-up (design §5.4): `CEngine`
resolves the mounts once (`CMountTable`: `/Engine`, `/Project`, `/Plugin.<Name>`), adds every mount's content and
rule-file directory to the watcher and installs the table for `paths::ToMountPath`; the registry reads the mount rule
files, subscribes to the watcher (changes are buffered until the initial scan is complete), loads the snapshots on a
worker while every mount is stat-scanned, and turns each scan into deltas of at most 256 files on a worker. A file is
changed when its size, its time or its identity in the file system is not the one recorded, a source like a meta: a file
that took another one's place can have its size and time. So a project that was copied together with its caches is
scanned once as if it were new, though what was built stays in the cache. A file is analyzed when it is new or changed,
has no record or a `StaleTags` one, or its `AnalyzeStamp` or importer changed; a file whose rule chain changed (its
folder's or an ancestor's `Assets.yml`, its mount's `Config/Assets.yml`, the engine's for every other mount, or a
snapshot whose `RulesBasis` differs) is re-evaluated in memory; anything else costs a stat. `RULE002` is computed per
folder once companions are known; a record that starts or stops naming a companion in a folder its scan did not cover
queues a scan of that folder, which recomputes its `RULE002`. The editor and the dev Launcher wait before their first
`BuildWorld` for the initial scan (since M6 `CAssetStage::WaitBeforeBuildWorld`, the streamable manager's
`PumpUntil(IsInitialScanComplete)`, so the scan wait and the asset loads share one wait) and since M10 for every
record's computed tags ("Settled records" below), and log `[assets] initial scan: <files> files, <records> records, <ms>
ms; BuildWorld waited <ms> ms (analyzed <a>, hashed <h>)`, the last time being both waits'. `Pump` (in `BeginFrame`;
since M6 the registry catalog's tick in the stage's `Pump`) commits at most 2 ms of deltas per frame, and a wait commits
whole deltas; panels poll `GetRevision()`, engine systems may subscribe to `OnAssetsChanged`. At exit `Quiesce()` (M6,
decision 6) stops repairs and the watcher, finishes the deferred computed tags, commits what is queued, writes the exit
snapshot while the game's types are bound and closes the journal; after it the registry writes nothing, its scan state
never moves (a scan it cut short stays incomplete), and `ShutDown()` writes no second snapshot.

Writes are the lock holder's alone. The editor (`SEngineDesc::bAssetWriter`) takes `<project>/Local/Assets/Owner.lock`
unless the run is read-only; holding it, the registry writes `Local/Assets/AssetRegistry.snapshot` (`/Project` and its
plugins) with its journal, `Rules.cache` and `ProjectId`, the snapshot after 1000 records, after 60 s idle and at a clean
exit, and its lifecycle repairs metas (below). Without the lock nothing is written at all. `/Engine` lives in `<engine>/Local/Registry/Engine.snapshot`, written
only by an engine-owner registry (`--engine`); an editor analyzes engine files changed since then in memory at every
start and says so once. A writer's `Flush` fences the watcher only in the mounts it owns, so the editor writes no fence
file into `/Engine` either; of `/Engine` it waits only for what the watcher reported already. AssetTool's `scan` takes
the lock like any writing verb, and its other registry verbs never take it and write nothing.

**A second process (M4, §5.9).** Who writes is decided once, before a registry exists, by
`assets::ClaimAssetOwnership` (`Assets/Meta/AssetRepairs.h`), which the editor (`CEngine::StartUp`) and AssetTool share.
A run that is read-only by request (`--ci`, `-Assets:ReadOnly=1`, `migrate --dry-run`, every scripted run but the smoke
test's file edits on a scratch copy, the runtime and the dev Launcher) never asks for the lock and always runs. The
scratch copy's smoke run (`-Editor:SmokeTest=1 -Editor:SmokeTestEdits=1` with a project and a `-Render:ShaderRoot` both
outside the engine checkout, `CAutomation::IsScratchEditRun` in `Engine/Automation.h`) is that copy's writer, never
`/Engine`'s, and exits at once, with no dialog, when another process owns the copy. Any other takes the owner root's
`Owner.lock`; while another process holds it, a second writer does not start: the editor shows one message naming the holder ("close it, or set
`Safety.GuestProcesses: true`") and quits, and AssetTool exits with code 4. With the opened project's `Safety.GuestProcesses: true` (the engine's file for `--engine`
runs; the switch governs a process, so no other file sets it) the second process runs as a **read-only guest** instead:
it loads, scans and reports like a read-only run, writes no meta, snapshot, journal or `BuildState`, says so (the
editor in its title, AssetTool on stderr), and a `META001` it reports names the owner, who creates the meta. `lock` is
never a guest. A writer rolls an operation its roots' `OpJournal.log` holds unfinished forward as soon as it has the lock
(`TakeOwnership`), before anything is scanned, through the mounts' providers, which it detects for that alone (only
when such an operation waits, so an ordinary start spawns no git there); one it cannot finish is named, and so is one that
waits for a person ("An operation of the journal", below). A process
without the lock rolls nothing forward and says one waits (`DescribeUnfinishedOperations`: every root, whatever the role).
Both hosts hand the governing rule file's `Safety.BuilderSourceGuard` to the builder guard at start-up
(`ApplySafetyOfRuleFile`): the opened project's, the engine's for `--engine` or with no project.

**Engine-owner mode (M4, §4.7).** `/Engine` is owner-writable when the opened project lies inside the engine checkout
(`Templates/*`), with `FRT.bat assets <verb> --engine` (no project: that run owns `<engine>/Local/Registry`), or in the
editor with `-Assets:EngineWritable=1`; it stays read-only for an engine that external projects use. In such a project
File > Edit engine content writes `[Assets] EngineWritable` into the project's `Local/UserSettings.ini`, which counts
from the next start on; take the line out to end it. The project's writer in that mode (its lifecycle repairs:
`ClaimsEngineOwnership`) takes `<engine>/Local/Assets/Owner.lock` best-effort, after its project's, so while it is open
a writing `--engine` run exits with 4: without it (another in-engine editor has it) `/Engine` is read-only for this
process, one line says who holds it, and the project still opens; only the project's own lock makes a second writer
exit. With it the editor passes `SAssetRegistryDesc::bEngineMetasWritable`, and the lifecycle repairs metas in
`/Engine`, and the asset commands change its files, through a second `CAssetWriter` on the engine root, with that root's
own `OpJournal.log` (rolled forward at start-up), and nothing more: no `Engine.snapshot`, no journal of the registry's
of `/Engine`, no fences there, so `/Engine`'s `METAS` copies are as fresh as the last `--engine` run. AssetTool never
owns both: `--engine` runs act on `/Engine` alone, other runs on `/Project` and its plugins.

### The editor's panels

The Content Browser, Asset problems, References and the Data Browser show what the registry holds, and need no asset
loaded. Each polls `GetRevision()` once a frame, asks again when the revision moved while it is visible, and keeps copies,
never record ids that outlive a view. The first three have their chapters in "The editor's Content Browser and commands",
the last one in "Data Browser".

## Types and reflection (M5, `Reflect/`)

Core and the game module declare reflected types with macros (`Reflect/ReflectMacros.h`); `reflect::CTypeRegistry`
(`Reflect/TypeRegistry.h`) holds them, and everything that knows the shape of data - gathering, validation, the
emitter, the schema lock, the JSON Schema, the Data Browser - reads the registry, never a descriptor it cached.

```cpp
struct SAmmoRow { int32 Damage = 5; FString Caliber; };
struct SWeaponData { int32 Damage = 24; float Spread = 1.5f; assets::TSoftRowRef<SAmmoRow> Ammo; };

FRT_DECLARE_TYPE(SAmmoRow, "Game.AmmoRow");
FRT_DECLARE_TYPE(SWeaponData, "Game.WeaponData");
FRT_REFLECT_STRUCT(SAmmoRow, meta::TableRow)
	FRT_FIELD(Damage)
	FRT_FIELD(Caliber, meta::Unique, meta::TagAsName)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(SWeaponData, meta::Primary("Weapon"), meta::ComputedTag<&ComputeDps>("DPS"))
	FRT_FIELD(Damage)
	FRT_FIELD(Spread, meta::Range(0.0, 10.0))
	FRT_FIELD(Ammo)
FRT_REFLECT_END()

// The game class (GameInstance): optional since ABI 8; ABI 9 adds the registrar's AssetTypes (refused until ABI 10),
// Importers, Builders and Validators members, each Add(object) (null in Release but Types).
static void RegisterTypes (SGameTypeRegistrar& Registrar) { FRT_REGISTER_TYPES(Registrar.Types, SWeaponData, SAmmoRow); }
```

- **Declaring.** `FRT_DECLARE_TYPE(T, "Name")` is the one naming macro (structs, enums with `FRT_DECLARE_ENUM_REFLECTION`,
  and runtime payload types used only as reference targets: Core names `graphics::STexture` `frt.Texture` and so on);
  `FRT_REFLECT_STRUCT` / `FRT_FIELD` / `FRT_TRANSIENT` / `FRT_REFLECT_END` describe a struct, flat `constexpr` data in
  `.rdata` that allocates nothing. Type attributes: a role (`meta::DataAsset`, `meta::TableRow`,
  `meta::ImporterSettings`, `meta::Role(...)`; `meta::Primary("Alias")` makes a primary data asset), `meta::Version`,
  `meta::Upgrade`, `meta::FormerTypeNames`, `meta::ComputedTag`, `meta::Validate`; field attributes such as `Range`,
  `Required`, `Unique`, `AllowedTypes`, `Keyed`, `Bundle`, `FormerNames`, `Searchable` / `NotSearchable`, `TagAsName`,
  `CookTag`, `EditorOnly`, `AnalyzeRelevant`, `Tooltip`. Field kinds: bool, integers, floats, `FString`, reflected enums
  and flag enums, nested structs, `TArray` (keyed with `meta::Keyed("Name")`), `TStringMap`, `std::optional`, the
  reference value types and the custom value types (`frt.Color`, `frt.Vector2f`, `frt.Vector3f`, `frt.Transform`,
  `frt.Guid`). `EntityRef`, `GameplayTag` and `GameplayTagContainer` and the `Component` role are reserved in ABI 8 for
  the gameplay milestone: a field of a reserved kind is refused at registration, naming the type and field.
- **Registering.** `CEngine::StartUp` (every host, Release included): components, `RegisterCoreTypes()` (the builtins,
  the custom value types, `frt.DataTable`, one import-facts type per M4 record type, whose fields reproduce M4's tag keys
  (since M7 `frt.Material` takes its slot as `graphics::SMaterialData`, a `DataAsset` type with its six groups and
  `frt.AlphaMode`: "Materials (M7)"; since M10 `frt.InputActionMap` and `frt.InputAction` take theirs, `DataAsset` types
  too: "Input actions and maps (M10)"), and the importer-settings types), config, memory, worker pool, then the game
  module: load, ABI check,
  `FrtRegisterGameTypes` (`FRT_REGISTER_TYPES` registers each listed type and the same-image types its fields reach;
  builtins resolve to Core's entries), `FinalizeRegistrations()` (derived data: tag keys, reference fields, the default
  value image, the schema record), then the asset stage. A type's TypeId is a process-local number; files, snapshots and
  journals name types by name. The registry copies names, fields and enum tables into fixed storage, so after a module
  release only stubs remain, which the next registration rebinds under the same TypeId (by name or `FormerTypeNames`).
- **The module barrier** (`Platform/ModuleRelease.h`, design §6.7): `CGameModule::Unload` (a reload, shutdown) runs every
  module-release listener through Gate, the worker pool's drain, Discard, Callbacks, ReleaseImage, ReleaseTypes,
  ReleaseModule, (Debug) a scan that no registry keeps a pointer into the image, the unload, and the pool epoch is
  bumped, so work and results made before a reload are dropped and done again. The asset registry is a listener: after
  a reload it gathers again only the types whose tag schema changed. Since M6 the streamable manager is one too, with
  live payloads, and every exit runs the barrier ("Module reload with data").
- **Enum former names** (M6): `FRT_ENUM_FORMER_NAMES(EnumType, Entry, "Old", ...)`, next to the enum after its
  `FRT_DECLARE_ENUM_REFLECTION`, gives an entry former names: documents, CSV cells, gathered tags, queries and importer
  settings (a rule file's settings, presets and `Targets` blocks, a meta's `Settings` and `Targets`, `validate`) accept
  one in any case as the entry, and the record is `is:redirected` (for settings, until the meta or the rule file says
  the name); every writer writes, and settings hash, the entry's current name, and `resave --redirected` rewrites
  documents. Text matches an entry's name in any case before any former name. Registration refuses a former name that
  is empty, the entry's own name, listed twice, or equal in any case to another entry's name or former name, naming the
  type, both entries and the name (a former name that differs from its own entry's name only in case is a case-only
  rename, and allowed). The schema lock (FormatVersion 3, `EntryFormerNames`) accepts an entry renamed through one and
  reports `TYPE002` when another entry takes a former name; the JSON Schema lists them after the names; former names
  enter the gather hash, and since M10 the keys of the data assets and tables that read the enum, so a name given after
  the rename builds them again.
- **References in C++ defaults** (M6, decision 7): a reference field's C++ default must be null. Finalize refuses a type
  whose default holds a reference at any depth, naming the field path: set references in documents or a table's
  `Defaults:`, and name assets in code with `FRT_ASSET`. A type's C++ default must also have a faithful text form, in
  both variants (EditorOnly fields count): no enum value or flag bits outside the entries, no null reference in an
  engaged optional or as a string-map entry, because builders cook on workers from the defaults tree
  (`CTypeRegistry::GetDefaultsTree`, `Reflect/DefaultsTree.h`), never from a typed instance.
- **Cross-asset validators** (§6.8 layer 3, M6). A game registers an `IDataValidator` in `RegisterTypes` with
  `Registrar.Validators.Add(MyValidator)` (dev builds; the member is null in Release). It names the type whose records it
  validates, and runs once per `assets validate`, the Asset problems panel and the cook, over the registry, with
  read-only lookups: `QueryIds` (a text query returning ids in the view's order; rows with `rows` or `table:`),
  `FindPrimary`, `FindRow`, `GetTagValue` and `GetPath`. Each report is a `DATA010` whose message starts with the
  validator's name, on the record it names, with the severity it gave; a row's `DATA010` names its table's file, and a
  report on an id the registry does not hold is shown on the project's root. A result about several records is reported
  once, on the first outside `/Engine` when they span roots: `validate` lists only results on records of its run's
  mounts, while the cook fails on every error. A folder's `Validation: { DATA010: Warning }` changes that severity in
  `validate` and the cook. `validate --staged` or a run on named paths lists a `DATA010` when one of the paths lies in
  the record's repository root. Validators run outside gathering, never on the editor's commit path, register and run
  on the main thread or a pool worker the barrier drains, and go with their module at the reload barrier.
- **What is searchable.** Every field of a `DataAsset` or `TableRow` type is a tag key by default (nested structs by
  dotted path, arrays as multi-value keys, keyed arrays by key, `TagAsName` strings as names), unless `NotSearchable`;
  `Plain`, `Component` and settings types opt fields in with `Searchable`. A computed tag (`meta::ComputedTag<&Fn>("Key")`)
  is a column of its result type.
- **Hashes.** Per type a schema record: SchemaHash (dev and cook: names, kinds, versions, targets and enum entries, never
  a former name), LayoutHash (plus offsets and sizes), DefaultsHash (the cooked default value image) and, for game
  types with functions (upgraders, computed tags, `meta::Validate`; an `IDataValidator` does not count), the module's
  CodeStamp (its PDB GUID and age). A type table follows its TagSchemaHash (keys, defaults, enum values, what gathering
  reads; no CodeStamp from M6; since M10 also which fields are `RuntimeIndex`, which gathering does not read but a cooked
  table lists the values of, so a module reload finds the type changed) and keeps one CodeStamp per configuration (Debug, Development, Debug-Headless,
  Development-Headless; decision 9): a changed default re-gathers that type's records, a rebuilt game module re-gathers
  its types with functions once in each configuration as each runs the new build, switching between the Debug editor
  and the Development AssetTool re-gathers nothing, and a Core.dll rebuild re-gathers nothing.
- **The schema lock** (`Reflect/SchemaLock.h`, design §6.6): each module's serialized shape is committed in
  `Schemas/<Module>.types.lock.yml` (the engine's `Schemas/Core.types.lock.yml`, a project's
  `<project>/Schemas/<Module>.types.lock.yml`; a module without named types has none): every named type with its kind,
  role, version and former names, its enum entries with their former names (FormatVersion 3, `EntryFormerNames`; a
  version-2 lock still reads), and per field its serialized name, kind chain, type name, key field and former names, all
  sorted by name so reordering members changes nothing. `assets schema-lock --update` writes it;
  `assets schema-lock`, `validate` and Core-Test check it and report `TYPE002` when a serialized name disappears without
  a FormerName or upgrader, a kind changes outside the built-in conversions without a version bump, or a former name
  (of a field, a type or an enum entry) is reused. `FRT.bat verify` requires the engine's to hold and list every Core
  type.
- **The JSON Schema** (`Reflect/JsonSchemaWriter.h`, design §6.8): `assets schemas` writes one draft-07 schema for every
  `.frt` document type, discriminated by `$type` (and by `$rowType` for `frt.DataTable`): the engine's committed
  `Schemas/frt.schema.json` (Core's types: `frt.DataTable`; since M7 `frt.Material` with its six groups,
  `frt.AlphaMode`, `frt.Color` and the reserved `base` key as a reference map; since M10 `frt.InputAction` and
  `frt.InputActionMap` with their entry and kind), a project's `Local/Schemas/frt.schema.json`
  (Core's and the module's, regenerated by the owner editor after a reload that changed a schema). Enums by name, Range
  as minimum/maximum, Tooltip as description, keyed arrays as objects; unknown keys stay legal, and `null` is accepted
  wherever a file may hold a tombstone. It needs editor data, so only a tool build writes or checks it. Since M7
  materials are `.frt` documents of this schema, and the separate `.frtmat.yml` schema is gone. `FRT.bat setup` (and
  `new`) writes the IDE hints: VS Code's `.vscode/settings.json` (`*.frt` as YAML, `yaml.schemas` to the schema) and JetBrains'
  `jsonSchemas.xml` under `.idea/`; a project's point at its `Local/Schemas/frt.schema.json`, copied from the engine's
  until `assets schemas` writes its own. `.vscode/` is git-ignored. Zed needs no step: its hints are a committed file,
  `.zed/settings.json` (the engine's, and `Templates/Common`'s, which every project gets).
- **Archives** (C5): `Assets/Archive.h` is the hand-written visitors' interface (wide numbers, arrays, data-keyed maps,
  base64 blobs, raw subtrees, §4.4 references, diagnostics with field paths); `CTreeReadArchive` and
  `CTreeWriteArchive` (`Reflect/DataTreeArchive.h`) are its tree backends. M7 deleted the material serializers with
  `Serializer.h`, `AssetFormat.h` and the yaml-cpp `YamlArchive`: the one hand-written reader left is
  `LegacyMaterialReader` (`Assets/Meta/LegacyMaterialReader.h`, dev builds), the legacy runtime's read of a
  `.frtmat.yml`, over FRT's YAML parser and `CTreeReadArchive`, which the material migrations and the field golden
  compare with ("Materials (M7)"). Custom value types read and write trees directly, never through an archive.

## Documents (`.frt`, M5)

A `.frt` file is a YAML document whose first key is `$type`: a data asset of a reflected `DataAsset` type, or a data
table (`$type: frt.DataTable`, its rows of the `TableRow` type `$rowType`). Reserved keys come first, in the order
`$type`, `$version`, `$rowType`, `$rowVersion`, `$rowIdMode`, `$note`, and `$`-keys may sit in any map (a row's `$id`).
Since M7 `base` is a reserved root key too (decision 14), written after the `$`-keys and before the fields in every
document and read on a `frt.Material` document alone (below).

```yaml
$type: frt.DataTable
$rowType: Game.AmmoRow
Defaults: { Damage: 10 }
Rows:
  Rifle556: { $id: $9c2f6a1e04b7d3a8, Caliber: "5.56" }
  Pistol9: { Damage: 8, Caliber: 9mm }
```

- **Analyze** (`Pipeline/Importers/DocumentImporter.h`). The Document importer reads and hashes the file in one pass and
  routes it by its header alone (`Reflect/DocumentHeader.h`: `$type` first, as a plain name on one line, then the
  following `$`-keys while they are plain scalars): to the asset type that names the type as its document type
  (`frt.DataTable`; since M7 `frt.Material`; since M10 `frt.InputActionMap` and `frt.InputAction`), else to
  `frt.DataAsset` for a registered type of role `DataAsset`;
  anything else is `TYPE001`. A
  document a `Types` filter excludes is registered `TypeExcluded` without a parse; `$type` not first is `TYPE004` and a
  full parse. Parsed trees are cached in the DDC's `Intermediate` bucket, keyed by content hash and parser version
  (`Assets/Pipeline/TreeCache.h`), so gathering again after a type change parses nothing. The type's upgraders run on the
  tree first; a `$version` above the type's is `TYPE005`, gathered by the fields that match.
- **Gathering** (`Pipeline/Gather.h`): a tag per searchable field path, and an edge per reference with its field path,
  flags (`Hard` or soft, `Row`, `Bundle`, `EditorOnly`) and expected type. A field the document leaves out gets its C++
  default's tags, single-value and multi-value alike (containers, flag sets, the sub-fields a keyed entry leaves out), so
  a query on a default matches files that never wrote it; no problem, edge or `Unique` value comes from a default. The
  effective value of a field is C++ default < table `Defaults:` < its own key; `~` removes an inherited key; keyed arrays
  and string maps merge per key (over the default's entries too), plain arrays and structs replace whole
  (`meta::Instanceable` structs and structs of role `Component` merge per field).
  For a table, one row sub-entry per key in the row type's table.
  Problems: `TYPE003` (unknown keys, kept), `TYPE004`, `ROW001`, `DATA001`-`004` (`Range` only in a tool build),
  `DATA009` (a value its field cannot hold) and `DATA007` from `meta::Validate`, all in `$Problems`, so `is:problem`
  finds them with nothing opened.
- **Material documents** (M7; "Materials (M7)"). A `frt.Material` document has `$type: frt.Material`, `$version: 4` and
  no `name:`; a group overrides per leaf, a colour is an `[r, g, b, a]` sequence and a texture an `$asset` map
  (Demo's `Models/Duck/Duck_mat0.frt`):

  ```yaml
  $type: frt.Material
  $version: 4
  albedo:
    texture: { $asset: 66d6cc786ffc48999852aeab007e9eee, path: /Project/Models/Duck/DuckCM.png }
  roughness: 0.9
  ```

  A material may name one base, `base: { $asset: <GUID>, path: <hint> }`: one `Build|Declared` edge to the base (field
  `base`, no `Path`, no tag; no cook closure follows it, as the base's values are built into each dependent's cooked
  payload and no cooked material needs its base at run time, though cook v0 still cooks every included material, a
  base among them); null names none;
  anything that is not a reference map to an asset is `DATA009`, and on any other type the key is `TYPE003` (data-asset
  inheritance stays design §16.4's). The keys a material writes, its own or its `base:` chain's, are its **present
  mask**, which its cooked form carries: a key whose value is null or `~` counts (Sponza's `metallicRoughnessTexture:
  null` overrides an imported texture), a null group (`albedo: ~`) decides every leaf of it with their C++ defaults, and
  an empty map decides nothing. The mask is never authored, never a field and never in the editor's model.
- **Computed tags and validators** run on a temporary typed instance built from the tree: on the worker when a worker
  may construct the type (it holds no `TArray`), otherwise in the registry's main-thread step after the commit, sliced
  at about 1 ms per frame, which publishes a follow-up. Until then the record is `TagsPending` and its computed columns
  are absent, never stale; the flag is never persisted. `SValidateContext::Lookup` lets a validator look up a primary
  asset, a row or a tag, read-only; an id leads there where the registry resolves a reference by it, a consolidated GUID and
  a line of the id ledger included (`REF006`), and a row's key where a reference by name does.
  A record whose validators looked before a commit changed what one of its references leads to is flagged `StaleTags` and
  analyzed again, also when both come in one commit, and when a scan evaluates the record again by its meta or rules in
  between: a record that passed, when what the reference led to went, moved or is another row or sub-asset now; one with a
  `DATA007`, when it came too. What a validator looks up that no reference of the record names is not followed. A start that
  replays a journal flags what the process that wrote it had flagged; a record whose validators looked before the snapshot
  beneath that journal, or that a process with other mounts wrote (a plugin was away then, or is now), is analyzed again when
  it has any reference.
- **No module, or a type it does not register**: the schema-free scan (edges by `$asset`, generic rows, the old tags
  kept as `StaleTags`); the document is analyzed again when a module load registers the type. A type released by a
  reload keeps its records' tags as `StaleTags` until it returns.
- **Writing.** Documents are edited only through `CDataTreeEdit` (`Reflect/DataTreeEdit.h`) and written only by
  `EmitDocument` (`Reflect/DocumentIO.h`): canonical numbers for fields with a descriptor (a scalar without one, an
  unknown key or `$note`, keeps its source text), fields in declared order and then unknown keys as written, rows, keyed
  arrays and string maps sorted, enums by name. Three writers use it in M5, each through the VCS and the op journal:
  `assets resave --type|--redirected`, the dedupe's `$asset` rewrite of a re-GUIDed copy, and the `REF002` pin fix-it;
  M6 adds the inspector's Save ("The inspector (M6)"), and M7 the two material migrations (`migrate material-refs`,
  which writes the canonical body under a legacy header, and `migrate documents`, since M10 for input files too; "The
  meta verbs") and the inspector's Save of a material document. The asset commands that make a document or change a
  reference in one write through it too. None rewrites a `TYPE005` document, and each leaves every other reference as
  read. The canonical emitter never re-texts a number in a meta either. Since M10 colours, vectors and transforms read
  each finite number as a float field does, straight from its decimal text, so a float's shortest text always reads back
  bit for bit (through a double, a few read back one step off).

## Data tables, rows and the id ledger (M5)

- **Rows.** A row's id is its `$id` pin when it has one, else `XXH3("row:" + key)`, so a table's rows keep their ids
  across edits that do not rename them. A row whose key is renamed keeps its id with a `$id` pin: references that still
  name the old key, by id or as `DataTable:T#Old`, resolve to it, and references written with the new key alone resolve
  through the alias index (`REF006`, `is:redirected`). `$rowIdMode` (`Derived`, `Random`) is read and kept; the editor
  writing random ids is M11's.
- **CSV tables** (`DataTable.Csv`, `Pipeline/Importers/CsvTableImporter.h`). CSV is generic, so a `.csv` is a table only
  where a rule (`Importer: DataTable.Csv`) or its meta says so. Its settings (`frt.CsvTableSettings`, in the meta or a
  rule's `Settings`) are `Delimiter` (default `,`), `DecimalSeparator` (`.` or `,`), `KeyColumn` (default: the first
  column) and `RowType` (a reflected `TableRow` type); all four are Analyze-relevant, so an edit re-analyzes exactly the
  files it applies to, and a `Type` or `Label` rule cannot set them. Columns map to the row type's fields by serialized
  name (`FormerNames` too); a dotted column (`Recoil.Pitch`) fills a field of a nested struct. A column a cell cannot hold
  (an array, keyed array, string map, struct, flag set or custom value) is `DATA006`: write that table as a `.frt`
  document; a column that names no field is `TYPE003`; each is reported once, at its header cell. Missing columns and
  empty cells mean the default. Number cells follow the `DecimalSeparator`, enum cells hold names, and reference cells
  hold a mount path, `Alias:Name` or `DataTable:T#Row`. Format problems (BOM, delimiter or decimal mismatch, quoting,
  ragged rows, Excel mangling, text that is not UTF-8) are `DATA008`, key problems `ROW001`; a missing or unknown
  `RowType` is `TYPE001` and the rows are kept schema-free. A CSV gathers exactly as an equal `.frt` table (the same
  RowIds, tags and edges). Its rows take no `$id`, so a renamed row keeps its id through the meta's
  `SubAssets.Renamed: { "row:NewKey": "row:OldKey" }` (`validate` warns about a key without `row:`).
- **Names.** An asset's name is its file name up to the first dot (`Ammo.table.csv` is `Ammo`). Primary assets are
  addressed as `Alias:Name`: the alias is the asset type's (`DataTable`, `InputMap`) or the reflected type's
  `meta::Primary` alias, the name the stem (or the importer's primary name), both case-insensitive.
  `CRegistryView::FindPrimary` and `FindRow` (by key or RowId) answer from per-commit indices; two assets with one
  `Alias:Name` are `NAME001` on both and neither resolves by name. Name references (`Weapon:Rifle`,
  `DataTable:Ammo#Rifle556`) resolve through them and follow every change of the names and rows they name. A name no asset
  has now may be a former one ("Former names" above), and a key no row has now finds the row whose id is that key's hash:
  the row that had it before its rename (`FindRowRedirected`, the catalog's `ResolveRow`, `CDataTable::FindByKey`). Each row
  counts its referrers (`CRegistryView::GetRowReferrerCount`).
- **A table's row type** (M10) is part of its record (`CRegistryView::GetRowType`), so an empty table answers it too, and a
  row type this process lacks stays by its name until it registers.
- **Bundle members** (M10): the soft references a primary asset's fields declare in a bundle (`meta::Bundle`) are listed with
  the bundle's name beside its edges (`CRegistryView::ForEachBundleMember`; the edges keep their one `Bundle` flag). They
  are gathered with the record: a field moved to another bundle changes the type's gather hash, and its assets are analyzed
  again with no file saved. Names compare without case and show the type's first spelling. Which field a member belongs to is
  read from its path as the gatherer writes it (`FindReferenceField`): a map's, a keyed array's or a row's key is never
  taken for a field, also when it is spelled like one or holds dots; a dotted map key that leaves two readings gets the one
  with the fewest characters in keys. The catalog visits the direct members of a bundle that ship, by id, and apart from
  them those that do not (`ForEachOmittedBundleMember`), among them a member whose sub-asset its file no longer has: the
  file's main asset is not loaded in its place. A row that is gone still loads its table. A change of a record's bundles
  alone names that record in the change feed, and none of those built from it.
- **Settled records** (M10): the computed tags of a type no worker may construct follow the record's commit in main-thread
  slices (`TagsPending`). What reads the tags of the whole registry waits with `CAssetRegistry::WaitUntilSettled`: the
  initial scan, then until the registry is idle, for a record found stale while it waited is completed by a later scan and
  not by its step. It logs `waited <ms> ms for the computed tags of <n> record(s)` when it had any to run, or `waited <ms>
  ms for the scans still owed after the initial one`, and names the records nothing will complete. `AreRecordsSettled` asks
  without waiting; while the snapshots load it is false and `GetPendingRecords` names nothing.
- **A primary alias changed by a module reload** (M10) files the type's records under the new one in the refresh after the
  load, current and former names, though no schema hash changed and nothing is analyzed again.
- **Reference checks** (Registry problems, at commit): `REF002`, a reference to a row its table lost, a warning that
  names the key that appeared in the same change and offers the pin as a fix-it (`fix`, "Pin row" in the Asset problems
  panel; only in the process that saw the row go, or from the ledger); `REF003`, a target that is not of the field's
  type or a derived one; `DATA005` (tool builds), a target the field's `AllowedTypes` does not name; `REF004`, a cycle
  of hard references (on each record in it); `REF009`, a hard reference in a row type or a hard row reference in a
  primary type, with its hard closure size.
- **The id ledger** (`Assets/Meta/IdLedger.h`, opt-in with `Safety.IdLedger: true`): `Schemas/Ids.lock.yml` beside the
  project (the engine checkout for `/Engine`) records every alias, row pin, former name and consolidated GUID, `{ Retired, Canonical,
  Kind: Alias|Pin|FormerName|Consolidation }`, sorted, one line each, append-only. The owner editor appends missing
  entries when idle and `assets fix` appends them; a command that takes an id or a name away ("Replace with", dropping a
  former name, `consolidate`, `prune-aliases`) appends what is missing first and is refused when it cannot. Guests, `--ci`,
  read-only and scripted runs never do. A ledger behind
  the live redirects is `META010`. The registry reads it at start and when it changes, so a retired id keeps resolving
  after its alias or pin is pruned, and a row id the ledger holds that no row has any more is `REF002` even with no
  referrer, on the table that answers for the id's GUID (a model's sub-asset that is gone is none). A live redirect (a meta's or a table's own) wins over the ledger's entries for the same retired id; without
  one, the last entry whose canonical asset, sub-asset or row is there counts ("last" by the file's sorted order, so by
  the canonical id, not by age), in dev and in a package alike. An entry whose row or sub-asset is gone decides nothing
  while its GUID as a whole is an alias of another asset: the one of the same id there answers. A reference by a retired id
  counts for the row or sub-asset that the id leads to, in the referrer counts, the queries and the reference checks as in
  a lookup by id. The engine and the templates keep it off and commit no ledger.

### A CSV file as a table

A `.csv` may hold anything, so no importer takes one by itself: the file lies in the project, no list of assets has it, and
`RULE002` names it. A rule that names its row type makes it a data table. A whole example, with three files. The table,
`Content/Data/Props.csv`:

```csv
Name,Price,Title
Chair,12,Wooden chair
Lamp,30,Desk lamp
```

The row type, in the game's code. The first column holds the keys of the rows; each other column is a field of its name. In
the header of the game's data types, `Source/<Name>Data.h` of a new project:

```cpp
struct PropRow_D
{
	int32 Price = 0;
	frt::FString Title;
};


FRT_DECLARE_TYPE(PropRow_D, "Game.PropRow");
```

In the `.cpp` beside it, the one place where a module describes its types:

```cpp
FRT_REFLECT_STRUCT(PropRow_D, meta::TableRow)
	FRT_FIELD(Price)
	FRT_FIELD(Title)
FRT_REFLECT_END()
```

And its name in the list that the game's `RegisterTypes` hands on: `FRT_REGISTER_TYPES(Registrar.Types, ..., PropRow_D);`.

And the rule, in `Content/Data/Assets.yml`, which holds for the `.csv` files of this folder and of those below it ("Open
folder rules" in the Content Browser makes the file where there is none):

```yaml
FormatVersion: 1
Rules:
  - { Match: "*.csv", Importer: DataTable.Csv, Settings: { RowType: Game.PropRow } }
```

As soon as the rule is saved, the project has the data table `Props` with the rows `Chair` and `Lamp`, in the Content Browser
and the Data Browser, and references find them (`DataTable:Props#Chair`). While no loaded module has the row type, the table
is there with `TYPE001`, and its cells are text. The other settings stand beside `RowType`: `Delimiter: ";"` and
`DecimalSeparator: ","` for what many spreadsheets write, `KeyColumn` for keys in another column. The cells are changed in a
spreadsheet or a text editor, and the table is read again when the file is saved.

## Data Browser (M5, `Editor/Source/DataBrowserPanel.h`)

View > Data Browser shows the registry as a read-only spreadsheet with nothing loaded; its view model is Core's
`assets::CDataView` (`Assets/Registry/DataView.h`), so Core-Test checks it. Its rows are what the query bar's text
query matches (`type:WeaponData`, `table:Ammo`, `rows type:AmmoRow Level>10 order:XP desc`), and the Types menu opens
the data assets of a type or the rows of every table of a row type. Its columns are `$Name`, `$Path`, `$Problems`,
`$Referencers` and the rows' tag keys (enum names, units, a reference as its target's name; "pending" while a record's
computed tags are not in). The Columns menu adds Hidden tag keys and slow columns: fields no tag holds (`NotSearchable`),
read from the documents' parsed trees in the DDC (a parse on a miss), held in a 64 MB cache and counted as "slow column:
N files read"; a CSV table's rows read the mapped tree its importer cached there, since a CSV is never parsed as YAML.
When the DDC has no such tree (`assets ddc gc` trimmed it, a tree-cache version bump, a row type whose fields changed,
a table analyzed with no DDC) the browser asks the registry to analyze the table again and shows "..." until it has;
with no DDC at all its slow cells say "?". A filter row appends a predicate per column; clicking a header sorts,
which partial-sorts the rows fetched so far; rows are virtualized. A reference cell opens its target, and a row's menu
opens its referencers (`ref:...`). Views (query, columns, filters, sort) are saved in `Local/Editor/DataViews.yml` only
with Save, never in a scripted run. A selected data asset or `.frt` table row opens in the inspector (M6), and since
M7 a material (`frt.Material` is a `DataAsset` type, so its records are listed; a legacy one opens read-only); no inline
edit and no CSV export until M11. The smoke test checks it against the
registry's own answer for `type:frt.Texture`, and on the scratch copy lists the rows of a table whose row type is not
registered.

## Loading at run time (M6)

From M6 data assets, tables and raw files (the engine's fonts) load at run time through one streamable manager, in every
host and configuration: in Debug, Development and Development-Headless from the values the build service puts in the
derived-data cache, in a package from the cook's loose chunks, through the same decoders (design §8). Since M7
materials load through it too ("Materials (M7)"), since M8 textures, into the renderer's `GpuTextures` pool ("Textures
(M8)"), and since M9a models and meshes, a mesh's GPU data into the renderer's `GpuGeometry` pool ("Models (M9a)"). Input
actions and maps are data assets like a game's own since M10
("Input actions and maps (M10)"), so no kind is left that loads another way. What a game asks for by name, by bundle and by query is
in "Primary assets and bundles at run time (M10)" and "Runtime queries (M10)".

- **The asset stage** (`CAssetStage`, `Engine/AssetStage.{h,cpp}`) owns the asset runtime of a host: the registry (dev),
  the build service (dev), the I/O backend, the dispatcher and its chunk source, the streamable manager, the asset
  manager, the `CpuData` pool, the data, table, raw, (M7) material, (M8) texture and (M9a) mesh and model asset types
  (the texture and mesh types' pools are the renderer's, installed at its attach), the transient registration
  (`CAssetStage::RegisterTransient`, M9a decision 34: the engine's own; a game's is `CAssetManager::RegisterTransient`,
  M10) and the Global and `ModuleAssets` sets (from M7 until M9a also the material bridge it installed). `CEngine` holds
  one; its accessors keep their signatures (`GetAssetRegistry` forwards to the stage, null where the stage has no project
  registry) and add `GetAssets()` (`CAssetManager&`), `GetModuleAssets()` and `GetAssetStage()`. It runs in one of three
  modes:
  - **dev** (Debug, Development and, since M6, Development-Headless, which opens the DDC and runs the registry and the
    build service as Development does; decision 35): the project registry, the build service and `CDdcChunkSource`;
  - **dev without a project registry** (the project manager, `[Assets] Registry=0`): a private, read-only registry of
    `/Engine` alone (no lock, writes nothing), so the engine's fonts resolve the one way; `GetAssetRegistry()` stays null
    there;
  - **cooked** (Release, Release-Headless): it mounts `<exe dir>/Content/AssetRegistry.bin` ("Cooking and packages
    (M6)") with `CLooseChunkSource`, and every record's slot is made at its record index. Without that file the host
    stops with "No cooked registry at ...: this build reads cooked data only. Make a package with FRT.bat package."; a
    file it refuses stops it with its `LOAD005`.

  `CEngine::StartUp` brings it up after the game module and `FinalizeRegistrations`, with the DDC, the watcher and the
  mounts, before the clock, the window and the renderer: the renderer then attaches (below), and the UI reads its fonts.
- **Game code** reaches it through `SGameContext` (ABI 9): `Assets` (the asset manager), `WorldAssets` (the load set of
  the world being built or played) and `ModuleAssets` (the module's own set, cleared by the barrier). Since ABI 11 (M10)
  that is the one way to an asset: the context's `Materials` and `InputActions` are gone.
  `SGameTypeRegistrar` gains `AssetTypes`, `Importers`, `Builders` and `Validators`, each registering one object with
  `Add` (`Importers`, `Builders` and `Validators` are null in Release; `AssetTypes` refused every registration until ABI
  10). Since ABI 10 (M9a decisions 7, 8) `IAssetType` is module ABI, frozen at v10, and a game module registers its own
  asset type with `Registrar.AssetTypes.Add(GMyType)` (`CAssetTypeRegistry::RegisterModuleType`): its
  `GetInfo().Runtime` must be the object itself, its `GetPool()` must return null (its slots are `CpuData`; a game
  reaches GPU data only by importing `frt.Texture` or `frt.Mesh` assets), and its name may not be a Core asset type's
  name or former name. A refused type logs one warning (`<module>: game asset type '<name>' refused: <why>`) and never
  fails the module load. A hot reload's barrier unloads every payload of the type with the old code
  (`SUnloadContext::bReleasingImage`) and leaves its slots Unbound; when the reloaded module registers the same name (or
  a former one), the same index loads them again through the new object (`Reloaded`); a renamed or dropped type leaves
  them Unbound, with one `LOAD001`: "its type is gone after the module load". Game asset types have no cook path: they
  load in dev hosts only (a type without a `Runtime` is refused, so never in Release). It can
  request, wait, read and query, never pump or reconfigure: `Pump`, `TickGpu`, `RegisterPool`, `AttachGpuDevice`,
  `SetDeterministic` and the barrier hooks are on `CStreamableManager::CEngineAccess`, which only `CAssetStage`,
  `CRenderer` and the tests construct.
- **Handles** (`Assets/Runtime/`; module ABI since 9, 8 bytes each). `HAsset` is a slot index and generation;
  `TAssetPtr<T>`
  (`AssetPtr.h`) is the strong live handle over it: a copy is an atomic increment from at least one, legal on any
  thread, a destruction that drops the last public ref only enqueues the slot, and `Get()` returns the payload when
  Ready, else the type's placeholder, never null for a valid handle of a bound type; raw pointers from `Get()` are valid
  until the next full `Pump`. `Clone()` gives a `TAssetClone<T>`, the game's mutable copy. A typed handle is made on the
  main thread, where its slot's type is checked once: a slot of an unrelated type gives an empty handle (Debug asserts;
  Development and Release log `LOAD001`). `TAssetPtr` is `{ HAsset }` and calls exported slot functions
  (`Assets/Runtime/SlotApi.h`), so no inline code touches a slot column and the slot table's layout is not module ABI.
- **The reference types' run-time half** (`Assets/AssetRef.h`; design §8.3): `TSoftAssetRef<T>::TryGet` (resident or
  Cached only, never a load), `TAssetRef<T>::Get` (the owner's private ref keeps a hard target resident), `TRowRef::Get`
  and `GetTable` (a soft table: resident or Cached only), `TAssetHandle::Resolve` and `CStreamableHandle::Get` resolve
  through the slot table's id map, so they assert the main thread (decision 21); a payload's references hold canonical
  ids (aliases, renamed labels and row pins resolve at load). `FRT_ASSET("<32 hex digits>", "/Engine/...")`
  (`Assets/AssetRefConst.h`) is a `constexpr` `SAssetRefConst` whose GUID is parsed at compile time (a malformed literal
  does not compile): it resolves to its id with no lookup; the path-only form is one path lookup (the registry in dev,
  the cooked `PATHS` in a package, which has none under `Cook.PathLookup: false`), and dev builds check a constant's path
  hint once and log a stale one.
  `Assets/BuiltinAssets.h` holds the engine's constants (the four fonts, with the GUIDs of their committed metas).
- **`CAssetManager`** (`Assets/Manager/AssetManager.h`), the front door over the stage's catalog and streamable manager,
  with no index of its own: `Resolve` (a constant, or the three text forms: a mount path with an optional `#label`,
  `Alias:Name`, `DataTable:Name#Row`; since M10 an `SPrimaryAssetId`), `LoadNow<T>` and `LoadNowSlot` (both forms),
  `TryGet`, `ReadRaw` (a raw asset's bytes, copied), `GetStreamableManager`, `GetCatalog`, `IsIdle`, `DumpLoaded`,
  `ExplainResidency`; since M10 the primary directory, the bundle requests, `RegisterTransient` and the runtime queries (the
  next two sections). Text resolves the same
  in dev and in a package. A text `LoadNow` waits as decision 52 says: a mount path waits for its record, `Alias:Name`
  and `DataTable:Name#Row` wait for the initial scan, and a name still unknown after it logs `LOAD001` (dev) or
  `LOAD003` (cooked) once per name and returns an empty handle.
- **`CStreamableManager`** (`Assets/Runtime/StreamableManager.h`; its state, `SImpl`, is in the internal
  `LoadPipeline.h`) loads through an `ICatalog` - `CRegistryCatalog` over the live registry in dev hosts,
  `CCookedRegistry` in packages - and the `IIoBackend` below. `Request(ids, priority)` returns a `CStreamableHandle`
  (move-only; destroying it releases): `IsComplete`, `HasFailures` (the requested ids only, not their dependencies; false
  again, without a second callback, once everything that failed has loaded after all; an asset that was loaded and fails on
  a reload does not set it), `GetProgress` (bytes-weighted), `SetPriority` (work not yet issued), `Release` (no longer
  needed: pins and refs drop, pending callbacks go), `Cancel` (the same now, and the reads and builds nobody else pins
  stop), `WaitUntilComplete`, `Get<T>(i)`, `OnComplete` (runs once, inside the full `Pump`, in the frame the request
  completes; a callback that has not run when its request ends is dropped as the last thing the request does, so it may own
  the request's handle), `Combine` (one request over what its sources hold at that moment: the same slots, a transient's
  too, the closures that still load and what was not worked out yet; a later change of a source does not change it). An
  empty request is a completed handle, never null. `LoadNow` is an explicit, accounted synchronous load; `TryGet` never does
  I/O; `GetChanges()` lists what the last full `Pump` published (`Published`, `Reloaded`, `Failed`, `Unloaded`,
  `Unbound`, each with its `ContentVersion`): the one notification, §9.1's `OnAssetsReloaded`. The request walks the hard
  closure through the catalog with no I/O and pins every slot of it, one I/O group per asset (the Header chunk first);
  every wait escalates its requests to High; failures publish in issue order; an owner holds a private ref on each direct
  hard dependency from the start of its load; and a revived owner whose dependency went while it was Cached waits in
  `WaitingDeps` while that dependency loads again. One Failed slot serves each unknown path; a released transient, or an
  asset that changed while it was held, is freed rather than Cached; while a scan moves assets no change is taken in, as a
  model and what it reads are committed one after the other, and a build that failed for want of a file that has another
  path now is made again; an asset removed or retyped while its slot loads
  fails once (`LOAD001`), and the next request after release loads it anew. In dev an id or path the initial scan has
  not reached yet keeps its request `Queued` (no `LOAD001`) until the scan commits it; `CRegistryCatalog` reports the scan
  complete once the registry is quiesced. A record committed inside a wait does not mark what that wait loads from it
  as changed.
- **Load states:** `Registered`, `Queued` (admission, the initial scan, a barrier's gate), `Building` (dev: the build
  service ensures the asset's values), `Reading`, `Decoding` (on a worker), `WaitingDeps`, `Finalizing` (main thread;
  `Continue` keeps a big table here across pumps), `Ready`, `Cached` (Ready with no public refs: the soft cache),
  `Failed` (a real error, its placeholder serving, logged once as `LOADxxx` with the instigator chain), `Unloading`,
  `Unbound` (its type's module was released). Cancel and Release never fail a slot. A Failed slot loads again after its
  asset changes, or after the build service's Retry for a failed build. A DDC read failure (a failed group, a short read,
  a raw-hash mismatch, checked in Debug and Development) is a miss, rebuilt once per load: a second miss is `LOAD001`.
- **`Pump` and the one wait.** `Pump` runs once per frame (`CAssetStage::Pump`, from `CEngine::BeginFrame`): zero-ref
  drain, registry and build commits (the catalog's tick pumps the registry), new requests, deterministic wait, I/O and
  decode completions, finalize in issue order under `[Assets] FinalizeBudgetMs`, reload swaps, pool ticks, callbacks,
  `GetChanges`. Every wait is `PumpUntil(Done, timeout, scope)`: `LoadNow`, `WaitUntilComplete`, a load set's wait, a
  loading phase's end, the hosts' scan wait and deterministic step 4. It blocks on one event, the worker pool's
  completion event, which the dispatcher's sink also signals from the I/O thread (`CWorkerPool::NotifyExternal()`, any
  thread); its timeout is the nearest of the caller's, the registry's next retry and the scheduler's. When nothing can
  progress it returns false at once with one `[assets] wait cannot progress` line and `DumpLoaded`. A Wait-scope wait
  (nested, the default) publishes nothing, evicts nothing and runs no callback; `LoadNow` or `WaitUntilComplete` inside an
  `OnComplete` callback is allowed. `PumpUntil(..., EPumpScope::Frame)` is the outermost wait: its rounds are full
  pumps, so `IsIdle` can hold after the exit barrier (the renderer's detach waits that way). `IsIdle`: nothing queued,
  building, reading, decoding, unpublished or reloading.
- **Loading phases and sync loads.** `BeginLoadingPhase(name)` returns an RAII scope whose end waits for the requests
  made in it. The hosts wrap the UI's start-up (the fonts), `BuildWorld`, `BeginPlay`, `ApplyCommands` and a module
  reload in phases. A synchronous load outside a phase is counted (`SyncLoadsInGameplay`) and logged once per place as
  `LOAD002`; `[Assets] SyncLoadPolicy=Fail` makes it an error (`FRT.bat verify` gives it to every editor and game it
  starts). One `LoadNow`, by id, by path or by text, counts one. A handle's or a load set's `WaitUntilComplete` counts one
  since M10 when what it waits for is not complete yet, and names the place where that request was made. A wait on something
  complete, a wait inside a phase and a phase's own end count nothing. `CEngineAccess::GetLoadingPhaseTotals()` has the
  ended phases that held a request: how many, their seconds together and their names.
- **Load sets** (`CLoadSet`, `Assets/Manager/LoadSet.h`): `Preload(ids or FRT_ASSET constants)`, `Add(handle or
  pointer)`, `WaitUntilComplete`, `GetProgress`, `GetResidentBytes`, `Clear`. Who owns which: each host's world has
  one, `SGameContext::WorldAssets`, so `BuildWorld`'s loads live as long as the world (the editor's edit world, the
  Launcher's game world); a play session has its own (`CPlaySession`, cleared at Stop); `ModuleAssets` is the stage's,
  one per loaded module, cleared by the barrier; the Global set is the engine's (empty in M6; from M7 until M9a it held
  the material façade's materials for the stage's life, M7 decision 6, which left it with the bridge, M9a decision 35;
  the exit barrier clears it beside the module's set, so what it holds is no leak). Two sets that share assets
  keep them loaded once (GEA Table 7.2: `Y.Preload` before `X.Clear` reloads nothing they share); `CLoadSet::Transition`
  goes from one to the other without the peak of holding both (M10: the next section). What a dropped callback loads into a
  set while `Clear` runs is the set's and stays; a set that is destroyed clears that too.
- **Deterministic mode** (`[Automation] DeterministicStreaming`, on by default in automation runs; set at stage start, so
  the fonts and the first world load deterministically too): loads publish in request order, closures in post-order
  (dependencies first), `Pump` step 4 waits until everything issued up to `Frame - LatencyFrames` (0) is decoded, a
  table finalizes in the `Pump` that starts it, and what publishes in which frame depends only on the requests, not on
  I/O timing or the backend. Since M8 the `GpuTextures` pool follows the same mode (`CTextureManager::SetDeterministic`
  is gone): it publishes in issue order and, after each tick's writes, waits until the backend reported them (M8
  decision 9, "Textures (M8)"). The capture gate is `CGpuScene::IsStreamingIdle()`, which is `Assets.IsIdle()` (every
  registered pool's `IsIdle` folded in) once the first frame ran. Since M9c's cross-piece fixes (XF1's codex-1): a load
  whose record changes while it loads (a first-import `.blend` model whose re-analysis gives it its mesh and materials,
  inside a blocking load's wait or in a frame) starts again in its own place in issue order: its new dependencies order
  right before it, and it stays before every load that waits for it, such as a parent that hard-references the model;
  the keys of its entry stay what they were up to the first new one, whatever had finalized meanwhile. In deterministic
  streaming, a load that starts again while a load keyed before it waits for it (a Failed load retried after its asset
  changed or once its build may succeed, by a reload, a new request or another load's restart, or an `Unbound` load the
  module barrier's resume loads again) moves, with the dependencies it now has, right before the earliest load waiting
  for it. So deterministic streaming (every scripted run) finalizes them in one order and never stops at a load that
  waits for a later one. A hard dependency the catalog cannot describe (`LOAD001`) fails in its own walk's place in
  issue order.
- **Placeholders** (design §8.9): a data asset's Loading and Failed placeholder is its type's default instance; a
  table's is an engine-owned empty table of its row type (made on first use); a raw asset's is an empty span; a
  material's (M7) is one engine-owned `SMaterial` whose GPU table values equal the GPU scene's slot 0; a texture's (M8)
  is `graphics::STexture{}`, and on the GPU a loading texture has no SRV (its material renders the factors) and a failed
  one, in dev builds, the pool's generated checker ("Textures (M8)"); a mesh's (M9a) is an empty mesh and a model's a
  model with no mesh, Loading and Failed alike, so extraction draws a model only once it is Ready ("Models (M9a)").
  `Payload` is always valid: a payload, a placeholder or, after a module release, the Unbound sentinel.
- **The `CpuData` pool** (`Assets/Runtime/CpuDataPool.h`), the manager's first residency pool: it charges each slot with
  the TLSF bytes its `Finalize` allocated plus its decode output's `CAssetHeap` bytes, keeps Cached slots as a soft cache
  and evicts them by load priority, last-used frame, reload cost and id when the budget is exceeded (budget and
  high-water trims ignore `SoftCacheMinFrames`; the high-water callback, at 90% of the engine's 2 GB TLSF arena, only
  notes, and the next `Pump` trims). A Background or Normal request made over budget is held without pins (a reserved
  `Queued` slot for a new id) and admitted in issue order once under budget or escalated; a request whose assets are
  all Ready or already loading is admitted at once (one naming a Cached, Failed or unloaded asset waits); High and
  Critical are admitted over budget with one line each. Since M9a (decision 23) every slot's CPU bytes are charged in
  the slot table, a texture's or a mesh's too. Since M9b (decision 9) that sum is the pool's one figure,
  `GetResidentBytes`, which its budget, its eviction and admission judge and the exit line's `cpu data charged` and the
  Loaded assets window print (M9a's second figure, over `CpuData` slots alone, and `GetChargedBytes` are gone); its walk
  orders by the one eviction order (`Assets/Runtime/EvictionOrder.h`: the keys above, then slot index and generation)
  and also takes other pools' Cached slots that keep heap bytes, meshes ("Geometry behaviour (M9b)").
- **The `[Assets]` keys** (read once at stage start; decision 38): `CpuDataBudgetMB` (512), `FinalizeBudgetMs` (2;
  ignored in deterministic mode), `SoftCacheMinFrames` (120), `SyncLoadPolicy` (`Count`, or `Fail`), `GpuDecompression`
  (`Off`, or `Auto`; `Off` until M12), `IoStagingMB` (128); with `Registry`, `ReadOnly` and `Watch` from earlier milestones
  (`RecordMaterialUses`, M7's, is gone with the material library since M10: "Materials (M7)"). Since M8 (decision 35) the `GpuTextures` pool's: `UploadBudgetMB` (96: the tight bytes the pool
  writes per frame, at least one texture), `DeterministicGpuBudgetMB` (2048: the GPU total in every mode until M13) and
  `GpuTextureShare` (0.7, clamped to 0..1: the pool's share of that total less `IoStagingMB`), which the stage puts in
  `SStreamableDesc::Gpu` for the renderer; a host with a GPU pool warns once at start-up when `IoStagingMB` is below 16
  (a texture chunk may be 16 MiB, and a larger write than the staging buffer takes is refused). Since M9a no key is new
  (decision 50): the `GpuGeometry` pool's budget is `ComputeGpuPoolBudgets`' `Geometry`, the rest of the GPU total after
  the texture pool's share (576 MiB at the defaults, so 1344 + 576 = 2048 - 128), `UploadBudgetMB` stays the texture
  pool's alone, and placement's heap and alignment are code constants (`GpuHeapBlockBytes`, 64 MiB;
  `GpuBufferPlacementAlignment`, 64 KiB: "Models (M9a)"). Since M9b one key is new (decisions 16, 33):
  `BlasBuildsPerFrame` (16; 0 = unlimited), the BLAS builds per Update through the `GpuGeometry` pool's one queue,
  which `SStreamableDesc::Gpu` carries to the renderer's pools with M8's (`-Assets:BlasBuildsPerFrame=1` on a command
  line too: "Geometry behaviour (M9b)"); the geometry LRU and its pressure threshold have no key. `GpuMemoryFraction` is
  M13's (the DXGI budget). Since M9c no `[Assets]` key is new; the external tools have a section of their own, `[Tools]`
  (`BlenderExe`, per user in `Local/UserSettings.ini`; `BlenderProcesses`, AssetTool's alone; `ToolIdleExitSec`;
  `ToolTimeoutSec`: "DCC sources (M9c)"), which `Core/Config/Engine.ini` holds with its defaults.
  `Core/Config/Engine.ini` has no `[Assets]` section: every key has its code default. M7's
  `Loader` key (the material bypass) is gone since M8.
- **Fonts** (design §14.6): the UI's four fonts are `frt.Raw` assets, `CImGuiLayer::StartUp(Window, Renderer,
  CAssetManager&, IniPath)` reads them with `ReadRaw` in its "UI start-up" loading phase (`CFontSet::AddTo` takes their
  bytes), and on a cold start they wait for their own records. Without a DDC in dev or a cook in Release no font
  reads, and the UI falls back to ImGui's built-in font (a missing fallback is left out).
- **The renderer's attach point** (`CRenderer::AttachAssets(CAssetManager*)`, decisions 6, 10, 40; M8 decisions 5, 10,
  16): it hands the backend's native device (`IGpuBackend::GetNativeDeviceForIo`) to the manager's I/O backend, makes
  `CGpuScene::Update` call the manager's GPU residency tick, and since M8 registers the scene's `GpuTextures` pool with
  the manager, attaches it to the manager's dispatcher and GPU settings, installs it for the texture type and lets the
  scene claim material textures through the manager; since M9a it does the same with the scene's `GpuGeometry` pool,
  after the texture pool, for the mesh type, and the detach drains both. `AttachAssets(nullptr)` has the scene drop its
  claims, drains the
  pool (M8), waits up to 10 s for the manager to be idle (a Frame-scope wait), then uninstalls and empties the pool,
  flushes the queue and detaches the device; a wait that times out logs `[assets] exit: not idle after 10 s` with
  `DumpLoaded`, one that cannot progress `[assets] exit: not idle, the wait cannot progress (<s> s)`. Headless hosts
  attach nothing.
- **The slot table and the heap** (design §8.2): `CSlotTable` (`Assets/Runtime/SlotTable.h`) reserves 4M slots and
  commits each column in 64 KiB steps; a drop of a slot's counts to zero only enqueues it, and the next `Pump` decides;
  after `CAssetStage::ShutDown` every exported slot function is a no-op. `CAssetHeap` (`Assets/Runtime/AssetHeap.h`)
  holds I/O, decode and payload blocks: blocks of 1 MiB or more get their own virtual range; Debug poisons freed small
  blocks with 0xDD and decommits freed large ranges at once (a 64-range quarantine).
- **Stable log lines** (for smoke runs and verify): `[assets] stage: backend=<DirectStorage|Blocking> target=<T>
  source=<ddc|loose>` at start-up; `[assets] gpu device: attached` where a renderer runs; the registry's `[assets] initial
  scan: ...` before the first `BuildWorld` (dev); `[assets] idle at frame <f>: loaded <n> (data <d>, raw <r>, material
  <m>, texture <t>, model <o>, mesh <s>), failed <x>, sync loads <k>` once, when the loads are first idle after the first
  `BuildWorld` (since M7 `m` counts the world's materials loaded through the manager: Demo 34, Blank 3; since M8 `t` the
  textures the world's materials claim: Demo 73, Blank 0; since M9a `o` and `s` its models and meshes, transients
  included: Demo 11 models, its 3 glTF models, 7 drawn transients and the portal quad, and since M9b 10 meshes, its
  Sphere and Light 1 sharing one (11 at M9a: decision 22), Blank 4 and 4; the line waits for the second `Pump` after the
  world's build, since the renderer's first frame takes the claims (the portal quad is registered at `BuildWorld` since
  M9b, decision 23);
  `[module] reload: resident <a> -> <b>, builds <n>, reads <m>` after every module reload (since M9a with its counters
  and closed after the rebuilt world's fourth rendered frame: "Module reload with data"); `[assets] exit: released <n>
  game payloads, <m> leaked` once per run (since M9a `, cpu data charged <c> MiB` after it); a leak as `[assets] leaked
  <k> public ref(s) of <name> (first requested at
  <file>:<line>...)`, a warning (a primary asset is named by its alias and name, `InputMap:IAM_Editor`,
  `DataTable:BlankShapes`, in dev as in a package since M10, here as in every line that names an asset by its debug name);
  and since M7, from every dev stage with a build service at its `ShutDown`, `[assets]
  builds: <b> run, <d> ddc hits, <s> state hits (<m> main thread), <a> state appends, <i> images decoded, <t> translated,
  <im> imports` (the parenthesis and the decode count since M8: `<m>` the main thread's fast path, "Builders and
  BuildState (M6)", and `<i>` the texture kernel's count, 0 on a warm start; since M9a `<t>` the Translate runs and
  `<im>` the process's Assimp imports, equal, 0 on a warm start) and, with `-Ddc:Verify` above 0, `[assets] ddc verify:
  <n> checked, <m>
  differed (BUILD002)` (decision 31: verify's evidence that a warm run built nothing and a read-only run appended no
  `BuildState` record); since M10, from every host in every configuration at its `ShutDown`, `[assets] sync loads:
  gameplay <k>, phases <n> in <ms> ms (<names>)`: the whole run's synchronous loads outside a loading phase (the idle
  line's `sync loads` ends at the first idle frame), then the phases that held a request, their time together and their
  names in the order they first ended (a phase inside another counts in both, so the ms are a sum, not time spent); since M8, from a dev host whose renderer installed the `GpuTextures` pool, `[assets] textures:
  claimed <c> (distinct), published <p> (distinct), replaced <r>, failed <f>, issue-order breaks <o>, claim-order breaks
  <k>, uploaded <u> MiB, peak staging <s> MiB` at exit ("Textures (M8)"); since M9a, from every host in every
  configuration (Release and headless ones too, zeros where no pool is installed), `[assets] geometry: used <c> (cooked
  <k>, transient <t>), published <p>, replaced <r>, released <l> (lru <lr>), kept <kb> MiB, uploaded <u> MiB, wait <w> ms
  total, <wm> ms max, blas built <b> (cooked <bk>, deferred <bd>), compacted <cp>, blas <bb> MiB, imports <im>, heaps <h>
  (<hb> MiB placed)` at exit ("Models (M9a)"; M9b decision 34 added `(lru <lr>)`, `kept <kb> MiB` and `deferred <bd>`,
  every older field keeping its text and order: "Geometry behaviour (M9b)"); and since M9b two log lines, not codes
  (decision 35): `[assets] warning: CpuData is over its budget with nothing evictable (<h> MiB held, of which meshes <m>
  MiB): Background and Normal requests wait; raise [Assets] CpuDataBudgetMB`, once per crossing, and in dev builds
  `[assets] transient identity collision: <generator> <id>: registered apart`.
- **`[Automation] ReloadGameModuleAtFrame=<n>`** (decision 27): at frame n the Launcher reloads its game module as a
  newer build would (`EndPlay`, the game and the world reset, the barrier, the load, `BuildWorld`, `BeginPlay`), with no
  file touched, logs `[launcher] reloading game module '<name>' at frame <n> ([Automation] ReloadGameModuleAtFrame)` and
  the reload line. It makes a run scripted, so read-only; builds without hot reload ignore it with a line.

## Primary assets and bundles at run time (M10)

A game asks for few assets by name, a weapon, a level, an input map, and wants what belongs to them, but not all of it at
once: a menu needs a weapon's icon and not its model. So a type of data asset may be *primary* (`meta::Primary("Weapon")`:
its assets are `Weapon:<file stem>`), and its soft references may be in named *bundles*; a request names an asset and the
bundles it wants, and holds all of that until its handle goes. In a game's code, without its includes (`Assets/AssetRef.h`
and `Reflect/ReflectMacros.h` for the type; `Assets/Manager/AssetManager.h`, `Assets/Manager/LoadSet.h`,
`Graphics/Render/TextureAsset.h` and `Hash/StableHash.h` for the calls), its `using namespace frt`, the declarations of its
two classes and its own `DrawCard`:

```cpp
// Weapons.h
enum class ERarity : uint8 { Common, Rare, Epic };

struct SWeaponData
{
	frt::FString DisplayName;
	ERarity Rarity = ERarity::Common;
	float Damage = 10.f;
	float RoundsPerSecond = 2.f;
	frt::assets::TSoftAssetRef<frt::graphics::STexture> Icon;
	frt::assets::TSoftAssetRef<frt::graphics::SMaterial> Skin;
};

FRT_DECLARE_ENUM_REFLECTION(ERarity,
	FRT_ENUM_ENTRY(ERarity, Common),
	FRT_ENUM_ENTRY(ERarity, Rare),
	FRT_ENUM_ENTRY(ERarity, Epic));
FRT_DECLARE_TYPE(ERarity, "Arms.Rarity");
FRT_DECLARE_TYPE(SWeaponData, "Arms.WeaponData");
// The game's RegisterTypes makes the engine know the type: FRT_REGISTER_TYPES(Registrar.Types, SWeaponData).

// Weapons.cpp
float ComputeDps (const SWeaponData& Weapon) { return Weapon.Damage * Weapon.RoundsPerSecond; }

FRT_REFLECT_STRUCT(SWeaponData, meta::Primary("Weapon"), meta::ComputedTag<&ComputeDps>("DPS", meta::CookTag))
	FRT_FIELD(DisplayName)
	FRT_FIELD(Rarity, meta::CookTag)
	FRT_FIELD(Damage)
	FRT_FIELD(RoundsPerSecond)
	FRT_FIELD(Icon, meta::Bundle("UI"))
	FRT_FIELD(Skin, meta::Bundle("World"))
FRT_REFLECT_END()

// WeaponMenu.cpp; Weapons is a std::vector<assets::SAssetId64>, Selected an assets::CStreamableHandle.
// The epic weapons, the strongest first, from what the registry knows of them; then the first one, for a menu.
void CWeaponMenu::Open (assets::CAssetManager& Assets)
{
	Assets.Query(assets::SAssetQuery().OfType<SWeaponData>()
		.Where(&SWeaponData::Rarity, assets::ECompare::Eq, ERarity::Epic)
		.OrderBy("DPS", false), Weapons);                   // no I/O, and the same answer in a package
	if (!Weapons.empty())
	{
		Selected = Assets.LoadPrimary(Weapons[0], { "UI" });   // the weapon and its icon, not its skin
	}
}

void CWeaponMenu::Draw ()
{
	if (!Selected.IsValid() || !Selected.IsComplete())
	{
		return;
	}
	const assets::TAssetPtr<SWeaponData> weapon = Selected.Get<SWeaponData>();   // entry 0 is the weapon itself
	DrawCard(weapon->DisplayName, weapon->Icon.TryGet());   // no load: "UI" holds the icon; empty if it failed, or after Equip
}

// The same request, now for the world: the weapon stays loaded, the skin comes, then the icon goes.
void CWeaponMenu::Equip (assets::CAssetManager& Assets)
{
	if (Selected.IsValid())
	{
		Assets.ChangeBundles(Selected, { "World" }, { "UI" });
	}
}

void CWeaponMenu::Close ()
{
	Selected.Release();
}

// ArmsGame.cpp
// A weapon made at run time: an asset like any other, without a file, alive while something holds it. Its identity names
// all it is made from, the weapon as it is loaded now and the seed: the same twin made again shares the slot.
void ArmsGame::ForgeTwin (const SGameContext& Context, const assets::TAssetPtr<SWeaponData>& Weapon, uint32 Seed)
{
	SWeaponData twin = *Weapon;
	twin.Damage *= 1.f + 0.1f * static_cast<float>(Seed % 5u);
	const uint64 madeFrom[] = { Weapon.GetId().Value, Weapon.GetContentVersion(), Seed };
	const uint64 paramsHash = hash::Xxh3_64(std::span(reinterpret_cast<const uint8*>(madeFrom), sizeof(madeFrom)));
	Twin = Context.Assets.RegisterTransient(std::move(twin), { "Arms.Forge", paramsHash });
}

// The next level: what both levels use stays loaded, the rest of the old one leaves before the new one is read.
void ArmsGame::EnterLevel (std::span<const assets::SAssetId64> LevelWeapons)
{
	assets::CLoadSet::Transition(Level, NextLevel, LevelWeapons, { "World" });
}
```

- **Names** (`Assets/PrimaryAssetId.h`). `SPrimaryAssetId::Parse("Weapon:Rifle")` gives an id of an alias some type has
  registered; `CAssetManager::Resolve` answers whether an asset of that name exists, by its name now or by a former one
  ("Former names" under "Registry"), and `TryGet` takes one too. `GetPrimaryAssetIds("Weapon", out)` lists the primary
  assets of an alias that the cook ships, by folded name, then id. Names are for code, config and people; a save or a
  message holds an `SAssetId64`, which no rename changes.
- **The requests.** `LoadPrimary(id or name, { bundles }, priority)` loads one primary asset and what the named bundles of
  it list; `LoadPrimaries(ids, { bundles })` does it for many in one request; `LoadByQuery(query)` loads a query's answer
  as of the moment the request is worked out; `LoadRows(rows)` loads the tables the rows are in, each table once. All
  return a `CStreamableHandle`, start at priority Normal and never wait. What a primary asset's or a query's request holds
  is worked out when the catalog can answer: not before the initial scan has ended, and not while a module is being
  replaced. Until then the request is not complete.
- **What a request holds.** The primary assets come first, in the caller's order and each at its own place (`Get<T>(i)` is
  the i-th id's). The members follow breadth first, by id, each asset once. A member that is a primary asset itself adds
  its own bundle of the same name. Bundle names compare without case. Admission control looks at the whole result. Each
  request holds its own references, so releasing or changing one never unloads what another asked for. The bundles of an
  asset are what `FRT.bat assets dump bundles <asset>` lists.
- **What is not there.** An id or a name the catalog does not have is `LOAD001` (dev) or `LOAD003` (cooked), once per id or
  name, and that place of the request has failed. An id that is not a primary asset, or a null one, is one error per
  request and a failed place. A member the cook does not ship is left out with one line per request; a member id without a
  record is left out with one warning. A bundle name that no type of the primary assets declares is one warning per
  request. A query that does not compile is one error (`COOK004` when a package lacks what it names, else without a
  code), and the request completes with a failure. A failed place 0 of
  `LoadPrimary` has no members, for as long as somebody holds that entry, also when the asset appears: release every handle
  on it and ask again. The same holds for a failed asset whose record names another type now, and for a member that is a
  primary asset itself: it is listed as failed and brings none of its own.
- **`ChangeBundles(handle, { add }, { remove })`** changes what a `LoadPrimary` or `LoadPrimaries` request holds. The
  handle stays the same and is not complete until the added assets have loaded or failed. What both states need is never
  without a reference. What is no longer wanted and had loaded is held until everything added has settled, by this change
  or by an earlier one that still loads, then goes to the soft cache; what was still loading is let go at once. When
  admission control holds the added part, the old part goes first, so a swap cannot wait for itself. A change that changes
  nothing does nothing; one that changes what a worked-out request loads gives it the place of the call in the load order,
  also while it waits for admission. An `OnComplete` callback runs once, while
  the request is complete: when a callback changes the bundles, those after it wait until the new part is there. A query's
  request, a combined one, a plain one and an empty handle are refused with one error.
- **Requests and the catalog's changes.** A live request follows its primary assets: when their bundles change in the
  catalog, or a module comes back with other bundles, it is worked out again in the next full `Pump`, in issue order.
  While a module is being replaced a `ChangeBundles` changes only the names. It takes effect, and requests made in that
  time read the catalog, once the module is back and the records of its changed types have been gathered again; a request
  that admission held all the time is worked out anew too. When the new build does not load, a request is answered without
  the module's types, so a query that names one fails; it is asked again when a build has loaded, and the handle is then
  not complete for a moment.
- **`CLoadSet::Transition(old, new, ids, { bundles })`** goes from one set to the next without holding both. It keeps what
  the closures of the two share, clears `old`, takes the rest of `old`'s closure out of its pools at once, owners first,
  whatever `SoftCacheMinFrames` says, and then preloads `ids` in `new` at High. With bundles every id is a primary asset.
  Without ids it only clears and evicts: nothing is asked for, and `new` stays as it was. It evicts only what `old` alone
  held. It waits for nothing but an unfinished initial scan. On return, raw pointers into an asset only `old` held are
  dead; the ids passed in may lie in one, they are copied first. It may not be called inside Finalize, Unload, a pool or
  registry tick, another wait or a module's replacement (asserted).
- **Assets a game makes** (`RegisterTransient<T>(payload, { generator, paramsHash })`). It takes a value of a reflected
  `DataAsset` type or a `graphics::SMaterial` and returns a Ready handle: a slot of its own, with a derived id and no file,
  that lives while something holds it (a type that is not reflected does not compile, geometry goes through
  `SRenderModel::FromMesh`, and a reflected type of another role is refused with one error). After a successful call the
  payload is a default object, and what the slot serves never changes. The identity names the content: `paramsHash` is a
  hash of everything the payload depends on. The same identity with equal content gives the slot that is still held, with
  other content the payload registers apart and logs one `transient identity collision`, so a wrong identity costs a share
  and never gives a wrong asset. Each hard reference in the payload must name an asset with a file that is loaded now and
  of the type the field names; the slot holds it. Any other is refused with one `LOAD001` that names the field's path and
  the caller's line, and the payload stays as it was. A soft reference that names no asset with a file is empty in the
  slot: with a warning in a data asset, silently for a material's texture. Transient and EditorOnly fields have their defaults, and a hard reference in a NoCook field is not
  held. A transient's first requester is the place that registered it, so the leak report and `DumpLoaded` name it. What a
  module reload does to one is in "Module reload with data".
- `ExplainResidency` and `DumpLoaded` name the bundle and the primary asset through which a request holds a slot; the
  Loaded assets window lists the requests ("The Loaded assets window").

## Runtime queries (M10, `Assets/Catalog/CatalogQuery.h`)

`CAssetManager::Query`, `QueryRows` and `GetTag` read a view of what the cook ships (`SCatalogView`), so a query that works
in Play works in the package. The query is the editor's `SAssetQuery` ("Queries" under "Registry"), and what it means -
types, operators, literals, comparison - is written once for both (`Assets/Registry/QueryValues.h`); what it may name is
less, because a package holds less.

- **What a query may name:** `$Type`, `$Name`, `$PrimaryName`, `$Chunk` (0 until M12), the keys the code marks with
  `meta::CookTag` - a field, or a computed tag (`meta::ComputedTag<&Fn>("DPS", meta::CookTag)`) - and what a rule file
  lists in `Cook.CookedTags`: engine types' keys, and `$Labels` for any type. Rows need `meta::CookRowTags` on their type
  besides; without it a row can be loaded by its key and not found by a query. `$PrimaryName` is the asset's name as
  `Alias:Name` finds it: its file's stem, or the name its importer stored.
- **Anything else does not compile**, in dev exactly as in a package. What a package lacks is `COOK004`, and the message
  says what to add (``
  `Damage` is not cooked for `Arms.WeaponData`: add `meta::CookTag` ``); an EditorOnly key can't be added, and a folder, a
  label that is not listed, free text, `ref:`, `is:` and `vcs:` are the editor's. Of several types in the scope, one that
  lacks the key drops out, as in the editor, and one that has it and does not cook it is an error. The scope is this
  executable's types, so the same query compiles or fails alike in dev and in a package; a query without a type term is about the types
  that assets can have, so a key that only a nested struct or an importer's settings have is unknown to it. A query that is
  wrong in itself (an unknown key, a value of another type, rows asked of `Query`) has no code. One that
  does not compile returns 0, empties the result, fills `OutError` and is logged once per message.
- **References** in a query are a mount path or `Alias:Name`, and a row of a data table is either of them with `#Row`
  behind it, by the row's key or by one it was renamed from; a data table may go by its bare name where a query names a
  table. Such a literal must name something that ships, and a path works only where the package keeps its paths
  (`Cook.PathLookup`). An id from code may be one the asset or row had before: under the GUID of a table that was
  consolidated into another, an entry of the id ledger or a redirect for the row itself decides, and without one it is the
  row of that id in the table it became, and so on when that table was consolidated in its turn.
- **Order.** By the order key, then the asset's id, then the row's, since a package has no paths; the editor's queries go by
  path. An absent value sorts last, and so does NaN.
- **`GetTag(id, &SWeaponData::Rarity, out)`** reads one cooked value without loading the asset, as the field's own type; a
  field that is not cooked is `COOK004`, said once.
- **In dev** the view is made at the first query after a change, from the records the cook would ship for the target the
  host would package, and a commit remakes only the tables of the types it touched. Consolidated GUIDs and renamed ids are
  resolved in it, on both sides of a comparison. The editor's own queries keep a reference as the data stores it, and look
  for the target under every id that leads to it: a document that still names a GUID consolidated into another asset, or a
  row's id of before a rename, is found by a term that names that asset or row (`Upgrade=/Project/W/Carbine.frt`), as
  `ref:` and `dep:` find it.
- **From the command line:** `FRT.bat assets query --cooked[=<target>] "<text>"` runs a query as a package would,
  `--cooked-registry=<AssetRegistry.bin>` runs it over a package's own file, and `dump types --cooked` lists the types and
  keys that ship. `query`, `query --cooked` and `dump types --cooked` wait for every record's computed tags and fail with
  the name of a record that will not get them.

## I/O (M6)

- **Two backends implement `platform::IIoBackend`** (`Platform/IoBackend.h`): `CDirectStorageIoBackend`
  (`Platform/Windows/DirectStorageIoBackend.cpp`, no header; `platform::CreateHostIoBackend(desc, &error)`) serves every
  game and editor host, Development-Headless included; `CBlockingIoBackend` (`Platform/BlockingIoBackend.h`;
  `CreateBlockingIoBackend`) serves AssetTool, the cooker and Core-Test: one `CBlockingFileReader` per open file, no
  cache, every group reported before `Issue` returns. Both read stored bytes into CPU memory, and the decoders
  decompress zstd (decompression has one site, the decoder). Since M8 DirectStorage also writes GPU textures from
  memory (memory-source, GPU-destination requests: "Queues and thread" below), and since M9a GPU buffers
  (`SubresourceCount` 0: `Size` bytes at `BufferOffset`, DirectStorage's buffer destination; M9a decision 27), which
  `CBlockingIoBackend` refuses, as
  both refuse GDeflate (M12): a refused group carries `SIoGroupStatus::bRefused`, and the manager fails its load at once
  (`LOAD001`, `LOAD003` in a package) instead of rebuilding it as a DDC miss (M8 decision 17). `Issue` takes per-asset
  groups (each group, one asset, reports on its own) and per-request cancel
  tags (`(LoadEpoch << 32) | Slot`); the sink posts to the dispatcher and wakes the owner's wait.
- **`CIoDispatcher`** (`Assets/Io/IoTypes.h`) resolves chunks through one `IChunkSource` - `CDdcChunkSource` (dev: the
  DDC value locations the build service publishes; a DDC read failure is a miss, never a failure) or `CLooseChunkSource`
  (a package's `Content/Chunks/`; a failed read is `LOAD003`) - opens files with worker open tasks through one 64-file
  LRU that never closes a file with a read in flight (a group waits for places before its opens, all or nothing, and a
  group reading more than 64 files fails at `Issue`), issues one backend batch per priority, adopts a transient build's
  blocks without a copy, and hands every finished group back to the main thread through `DrainCompletions`, cancelled
  and stale ones included, for the manager to discard; `DrainForBarrier` returns only once the backend has reported
  everything it was given. `CDerivedDataCache::LocateValue` gives a value's on-disk location for the runtime, and
  `DeleteRecordIfDamaged` removes what of a record and its value files is damaged (the miss path, decision 36; since M8
  XF5 whole files stay for the loads that read them). Since M8 the dispatcher is also
  the one door for GPU writes: `IssueGpuWrites` hands the backend one batch of `platform::SIoRead`s with a memory
  source and a native GPU resource (the `GpuTextures` pool's tick: one group a texture, one write a chunk), and
  `GetGpuFence` names the fence and value a reported GPU batch reached (the latest 4096 batches), which the renderer's
  queue waits on. Since M9a a batch may mix texture and buffer writes: the `GpuGeometry` pool's tick issues one group a
  mesh, a write per stream piece.
- **Distribution.** DirectStorage 1.3.0 is vendored in `ThirdParty/DirectStorage/`. The prebuild copies `dstorage.dll`
  and `dstoragecore.dll` beside every executable, with `NOTICES.txt` as `DirectStorage-NOTICES.txt`; a package ships all
  three beside the game. The backend loads `<exe dir>/dstorage.dll` by full path and takes its entry points through
  `GetProcAddress`: nothing links `dstorage.lib` or delay-loads it, so no image imports it and AssetTool starts without
  it. The DLLs cannot sit in a subdirectory: `dstorage.dll` loads `DStorageCore.dll` from System32 when Windows ships one
  there, else from the executable's directory, never from its own (FRT exports no `DStorageSDKPath`); the backend's
  Verbose start-up line names the core it mapped. A missing DLL or entry point stops a host at start-up with a message
  naming it: DirectStorage is not optional and has no fallback. `Tools/Lint/CheckPlatform.py`'s `dstorage` gate keeps
  every DirectStorage name out of every other file, the renderer's included.
- **`[Assets] GpuDecompression=Off`** sets DirectStorage's `DisableGpuDecompression`, process-wide and before the
  factory. Both decompression paths are lossless, so captures do not depend on it, and nothing FRT reads is GDeflate
  before M12's paks. `Off` is the default until then: with `Auto`, DirectStorage sets up GPU decompression when it makes
  a device's first GPU queue, about 50 ms of Demo's first texture batch on an RTX 4080, which that frame waits out
  (M8's stage-3 measurement). M12 makes `Auto` the default again. Telemetry is always off. Dev hosts (editor, dev Launcher) set `ForceFileBuffering` with `DisableBypassIO`, so
  the OS cache serves the DDC's small files.
- **`[Assets] IoStagingMB`** (default 128, 1-4095) sizes DirectStorage's staging buffer. DirectStorage fails a read
  larger than it, so the dispatcher splits every chunk into reads of at most 16 MiB (§8.6's `MaxRequestBytes`) or the
  staging buffer, whichever is smaller: a DDC value or cooked chunk loads into memory under any setting, short of a group
  of more than about 4093 reads (one slice's entries; a value near the 4 GiB importer cap at `IoStagingMB=1`), which
  DirectStorage refuses and decision 36's delete-and-rebuild path then handles. A GPU write is never split by the
  dispatcher or a backend: one larger than `GetMaxReadBytes()` is refused (M8 decisions 3, 17; M9a decision 27). A
  texture's write is still never split: each of its chunks goes from memory into its resource in one request, and a
  chunk may be 16 MiB, so below `IoStagingMB=16` a texture with a chunk larger than the staging buffer fails (`LOAD001`
  in dev builds, `LOAD003` in Release, naming the key), which the host's start-up warning announces (the `[Assets]`
  keys, above). A mesh's stream is split by its caller, the `GpuGeometry` pool, into writes of at most
  `GetMaxReadBytes()` at increasing `BufferOffset`, covering the buffer exactly, all in the mesh's one group (M9a).
- **Queues and thread.** Four file queues (Background..Critical, mapped to Low..Realtime) of 8192 entries each, with
  CPU destinations. One thread, "FRT I/O", submits slices of whole groups below the auto-submit point; each group gets
  its own status entry, so a failure fails one asset. A cancelled group always fails, and its destination stays the
  caller's until its status has completed. Since M8 (decisions 3, 9, 17) the backend also makes, on the device the
  renderer attached, a memory-source queue with GPU destinations per priority, when its first GPU batch arrives. Each
  GPU write is checked before DirectStorage sees it - a 2D texture of the attached device, a subresource range inside
  it, a band (a `TEXTURE_REGION` of whole rows) inside its subresource, the size its footprint total - and one that
  fails fails its group alone without `bRefused` (one bad GPU request makes DirectStorage fail every later GPU write of
  the factory). Since M9a a buffer write is refused (`bRefused`, its group alone) unless it names a buffer of the
  attached device (a buffer of another device removed the device in D9's test), has a size above 0 (DirectStorage is
  never given an empty request) and ends inside the buffer; a texture write into a buffer, or a buffer write into a
  texture, is refused too. A GPU batch is reported only once its fence has reached the batch's value and every status
  entry
  completed (the backend enqueues a signal and a set-event after the batch), so the pool may publish it at once; cancels
  reach file queues only (a queued GPU write lands whole); a removed device fails its batches within 10 s. DirectStorage
  1.3.0 races when a device's first GPU queue is made while file reads are in flight (it registers its staging buffers
  on the file-read ring and can take a read's completion as its own, which crashed `dstoragecore.dll`): the backend
  therefore holds new file slices until the reads in flight drained, then makes the queue. `AttachGpuDevice(nullptr)`
  waits until every GPU batch reported (about 12 s at most) and destroys the GPU queues.
- **Share mode.** A DirectStorage handle shares reading only, so while it is open nothing can replace or delete the
  file. Under DirectStorage the dispatcher therefore closes a DDC file as soon as its groups have reported: it keeps no
  idle DDC handle, and every load pass opens every file it reads. Loose cooked chunks, and every source under the
  blocking backend, keep the 64-file LRU. The other way round, DirectStorage cannot open a file while any handle with
  delete access is open on it - a DDC writer's rename handle, which names the file after its rename until it closes, or
  a delete's - and gets a sharing violation, or access denied while a delete is pending. Each window is one call long,
  so `OpenFile` of either backend tries such an open again, sleeping 1, 2, 4 ... ms, for at most
  `IoOpenRetryBudgetMs` (100 ms) of wall time before it fails it as a read failure (M8 XF5); a missing file fails at
  once. Opening a file through DirectStorage costs more than through the blocking
  reader; the warm-DDC benchmarks print the open tasks' total time (`OpenTaskMs`) and the files opened per pass, so a
  miss of §8.6's figure can be attributed.
- **One publish sequence through either backend.** In deterministic mode what `GetChanges` publishes in which frame
  depends only on the requests and their frames. `DirectStorageIoBackendTest` loads 105 small DDC values through the
  streamable manager (separate value files and values inside records, stored and zstd, a three-level model-like
  closure, a failing decode, a request cancelled at once) and gets the same sequence - frames, changes, content versions
  and every published payload's XXH3-64 - through `CBlockingIoBackend` and through `CDirectStorageIoBackend` directly
  under the dispatcher (10 runs each, every configuration, no raw-hash rebuild), and again through a `CFakeIoBackend`
  that wraps DirectStorage and delays and reorders its completions (seeds 1-100; 1-20 in Debug). The runs execute in
  child processes with a timeout, because the manager's waits have no deadline. In interactive mode publication follows
  completion order, which differs between backends and runs.
- **The 10k figure.** §8.6's "10k small data assets from a warm DDC in ≤ 300 ms" names DirectStorage:
  `DirectStorageIoBackendTest.DISABLED_TenThousandSmallDataAssetsLoadFromAWarmDdc` measures it with N6's method and
  fixture (a warm-up pass, then the median of 5, each a new manager over a warm BuildState and DDC), the twin of
  `StreamableBenchmarkTest.DISABLED_TenThousandSmallDataAssetsLoadFromAWarmDdc` (`CBlockingIoBackend`), with the same
  figures. Both are the dev hosts' path and run in Development (Release's Core-Test skips them): run both in one
  process, pinned to CCD0 (`start /affinity 0xFFFF`), and the 10k set is built cold only once. `verify --nightly` runs
  both and the 10k cooked-registry mount and prints their figures as design targets.

## Builders and BuildState (M6)

- **One build service** (`CBuildService`, `Assets/Pipeline/BuildService.h`; `CreateBuildService`) builds asset outputs
  into the DDC for every host: the editor, the dev Launcher, AssetTool's `build` and `cook`. It is the manager's build
  provider (`IBuildProvider`: `Ensure`, `Escalate`, `ReportReadFailure`, `Retry`), on the worker pool over
  `CBuildScheduler`; build steps commit only in its `Tick`, which the manager runs in every `Pump` and wait round. A
  step's key is the StaticKey of its builder, version, target facets, settings, source hash and the cook `SchemaHash`,
  `DefaultsHash` and `LayoutHash` of the record's type (and a table's row type), with the former names and `RuntimeIndex`
  fields a build reads the type by, which those hashes leave out (M10: a former name added after a rename, or an index
  moved, builds again), then its discovered inputs (`NeedInputs` restarts the step, at
  most 3 times). Since M9a a step of a record that has a Translate step keys no source: it keys the Translate values
  it reads by their output hash and size (`"Translate:<value>"` entries; content only, so early cutoff holds). Since M10 a
  data asset's and a table's step also keys its record's id, as an embedded image's does: its import of itself is cooked
  self-relative, so its bytes say which asset it is, and byte-identical CSVs keep a manifest each.
  Builders run on workers and never create a typed instance: `WriteCookedFromTree` cooks from the
  registry's defaults tree (decision 15).
- **Builders and importers register at run time** (`CBuilderRegistry`, `Assets/Pipeline/BuilderRegistry.h`): Core's
  (`Raw`, `DataAsset`, `DataTable`, since M7 `Material`, since M8 `Texture` and since M9a `Mesh` and `Model`; each with
  a `BuilderVersions.inl` row whose GUID equals its version, as have the Translate steps, `Translate:Model.Gltf` (M9a),
  `Translate:Texture.Krita` and `Translate:Model.Blender` (M9c) and `Translate:DataTable.Csv` (M10)) and a
  game's through `SGameTypeRegistrar::Builders` and `Importers` (dev builds; null
  in Release), released with their module. A game importer's files are analyzed by its module's importer
  (`FindAssetImporter` falls back to the game rows), never
  recorded `ImporterUnavailable`; a game builder's key always carries its module's CodeStamp for the running
  configuration (decision 55), so its outputs rebuild after every module rebuild and are never shared: after a hot
  reload under another CodeStamp the build service names those outputs to the streamable manager (`DrainChanged`),
  which reloads a held one through a shadow and frees a soft-cached one; a reload of the same image rebuilds nothing.
  Typed access to an unknown id or path gives an empty handle (or null), with only the failure's own `LOAD001`. Targets
  (`Assets/Targets.inl`: `Win64-D3D12`, `Win64-Headless`) give each facet only its part: a facet-`None` step keys alike
  for both targets.
- **`BuildState` live** (`Local/Assets/BuildState.log`, format 3, `FRTBSLG3`, since M8; format 2 from M6): each
  step's entry holds its KeyBlob, inputs, Key, status, diagnostics, the DDC value locations of its outputs
  (`SDdcValueLocation`: DDC-relative file, offset, sizes, codec, raw hash; in chunk order, Values[0] the Header), its
  source's stamp (hash, size, write time, file identity) and, since M8, the AnalyzeStamp of the settings it was keyed
  with (M8 decision 25). A warm start resolves a load with no record parse on the main thread: it recomputes the
  StaticKey, compares the recorded inputs and publishes the recorded locations into `CDdcChunkSource`. That fast path
  skipped every importer with settings until M8; since M8 it also takes a step whose importer's settings are all
  Analyze-relevant (`SSettingsSchema::bAllAnalyzeRelevant`: textures and CSV tables) when the record's AnalyzeStamp
  equals the entry's, recomputing the StaticKey with the entry's own Settings record, with no I/O (the KeyBlobs come
  from the one read that loads the index); an entry without a stamp goes to a worker once and is recorded again with
  one. The builds line's `(<m> main thread)` counts these hits. A version-2 log is read with every stamp 0, and its
  owner rewrites it in version 3, keeping each step's latest record; a version-1 log is started anew with an Info line.
  A step record may grow at its end (a later field must be optional): a version-3 reader skips bytes it does not know.
  Since M9a a Translate step's record has two such optional lists after its AnalyzeStamp, `ValueNames` and `FileStamps`
  (sorted by name): the registry never hashes a companion (a glTF's `.bin`), so the main thread judges Translate's File
  inputs by the stat recorded here; every other record stays byte-identical to M8's, and an M8 host reads past them.
  A pre-M8 build cannot read version 3 ("First start after M8"). Only the `Owner.lock` holder appends to
  `BuildState.log` and `BuildJournal.log`; read-only, guest and scripted runs keep their additions in memory.
- **Crashed and failed builds** (decision 54). Every build step appends `B <step>` (with its StaticKey) before it runs and
  `E <step> <result>` after it, so a `B` with no `E` at start-up marks the step crashed: `Ensure` answers Failed with an
  error naming it until a Retry or a source change. A Retry (`IBuildProvider::Retry`) is "Retry build" in the Content
  Browser's menu and in the Asset problems panel, the Loaded assets window's Retry, or `assets build --retry`.
  A guest or read-only run (and `assets status`) reading the journal while the owner is alive (its
  `Owner.lock` names a running process) counts only the `B` lines from before the owner started: a later one without its
  `E` is a step still running there. A failed step writes nothing to the DDC and keeps the last good output and
  locations in service, except the rebuild after a failed read (M9c decision 52, O-MC-1's fix A): when that rebuild
  fails in its builder, the output the read failed on is not published again and nothing is recorded beside the failure;
  the asset ends Failed with the builder's message, and the chunk source forgets the asset's location from the failed
  read on (a step that failed because a step it needed failed appends that step's own failure); its diagnostics stay in
  its `BuildState` entry, recorded with the inputs the builder read (an absent upstream is an "Asset" input that stays
  current only while the id is still absent), and `assets status` lists them in a "builds" section. Scheduler-level,
  DDC-I/O and in-memory failures are not recorded, so `status` lists builder failures only.
- **The Translate step and Upstream inputs** (M9a decision 12; amendments O28-O32). For a Core importer whose row names a
  Translate builder (`SImporterTableRow::TranslateBuilder`, not ABI; `Model.Gltf` alone in M9a, since M9c also
  `Texture.Krita` and `Model.Blender`, since M10 `DataTable.Csv`) the build service runs
  the importer's `Translate` as a step of its own, DDC bucket `Intermediate`, keyed by that row's version, the source's
  content, its mount path (since M9c; its folder's until then: the intermediate stores mount paths, its own among them
  for an embedded image's slot, so two byte-identical glTFs translate apart wherever they are, and a model renamed or
  moved translates again once) and the resolved settings record (defaults left out, enums by name, one generic writer),
  followed since M9c by a tool step's `Tool` record ("DCC sources (M9c)"); its discovered inputs are a `Build:File` per
  file it reads and a `Build:Path` per name it probes. Builders read its values through
  `IBuildContext::GetIntermediate`, recorded as a `Build:Upstream` input by content, so a step needs its record's
  Translate step before its builder runs and Assimp runs once per source change for a model, its mesh and every material
  alike (the builds line's `translated`, `SBuildServiceCounters::Translated`). A Translate step reads only its source
  and the files it names: `GetUpstream` and `GetIntermediate` answer it `Missing` with `BUILD001`, and a Translate that
  returns `NeedInputs` fails with `BUILD001`, so every Translate run that is not cancelled ends in a commit (a game
  importer needs no edit: it never gets the step, and a builder that calls its importer's `Translate` itself hands it
  the builder's own context). `DataTable.Csv`'s intermediate is the table document's tree in binary form, with each cell's
  line and column; the four parse settings and the row type's schema key that step, not the table. An `Upstream` input is
  judged
  on the main thread: current when the upstream step's own entry is current by the same rule (recursively, memoised per
  `Pump`) and the output hash that entry records for the named value is the input's, so a warm `base:` chain or
  Translate-fed step is a main-thread state hit, which ends M7's known limit of a warm chain running each dependent
  once. A step built only as another's upstream (a Translate step, a `base:` nobody requested) commits its entry like a
  requested one, and counts as a state hit only when a step resting on it is published from the main thread, once per
  `Pump` (so warm checks ask for "at least"). `assets build --determinism-check` translates each Translate-fed record
  twice and compares (`D:I:<record>`, nothing stored; both runs count in `translated`), and `-Ddc:Verify` covers
  Translate steps too. The scheduler dedupes by step identity (`A:<asset>`, `I:<record>`, `T:<asset>:<revision>`,
  `C:<asset>`, `D:I:<record>`), never by content, which only the DDC dedupes (StaticKey and manifest); a request or a
  need never takes a finished step older than the registry revision it was planned at, and a running one is joined,
  never run twice at once. There is no cancel flag: a superseded step runs to its end, and its commit is decided as of
  the oldest plan it rests on (its request's, a step it joined, every step its result consumed), so the next `Ensure`
  after a registry commit landed during it plans the asset again; so an owner start whose step was planned before its
  one registry commit (the initial scan's) serves that step a second time on the main thread from the entry it just
  appended (verify's owner restart allows it). A step that fails because a stored upstream output is unreadable has that
  upstream rebuilt, and every request that failed because of it, directly or through the steps it needs and whenever it
  was made, runs again, three times in a row at most; a step that fails for its own reason runs once (M10). A failure
  keeps, as its last good output, the newest good output
  recorded for its step. `assets build --retry --determinism-check` arms the Retry of the checked assets in the checks'
  upstream plans too, so a retried upstream is rebuilt past its recorded failure (a change from 85547b83's bytes,
  kept as serving `--retry` better). Before it plans an upstream (an `I:` Translate step, or an `A:` step only
  another step needs) the service records the ended upstream runs whose commits are still queued, so a step
  planned after a failed run released its key, but before that run's commit was taken, finds the failure recorded
  and runs nothing: no second failure entry in `BuildState.log` and no second `BuildJournal.log` pair, which
  85547b83 wrote when its plan came first (timing-dependent there, now always the common case; a change from
  85547b83's bytes too, kept, O32). Known limits (M9a, O31): **K1** after a registry commit lands while a step runs,
  a step with a main-thread fast path is judged at once, one without (VCS001 in memory, a Transient builder, an entry
  `-Ddc:Verify` selects, recorded settings gone, or resting on such an upstream or a failed one) runs again on a
  worker, so while commits land faster than such a step runs (the initial scan, a long copy into the project, a tool
  rewriting a scanned file) its load stays Building and settles at the first attempt no commit overlaps; **K2** a
  step's latest entry is the one recorded last, so a request that rode a finished step may record after a newer run of
  that step and its older entry stays latest until the step is planned again (one worker DDC hit, here or at the next
  start; never current for newer inputs, as entries are keyed by what their run read; `assets status` and the problem
  list read that latest entry, so they may show an older failure until then); **K3** a Retry is answered by a success,
  by a failure of a run planned with it or, for a step that failed on its record's Translate step, by that failure when
  the latest of the record's Translate runs since one took the Retry failed, and an asset's armed Retry rides every
  run of its step planned until its own request or fast path answers it (a deterministic failure is then rebuilt on
  each such plan); **K4** an unsaved edit's build is published only when no registry commit landed since the oldest
  plan it rests on, else the same edit builds again at once (the previous publication, or the stored output, serving
  meanwhile); **K5** a rewrite that keeps a file's size, write time and identity is not seen, as the registry scan and
  the fast path do not see it; **K6** when the value files are lost behind whole records, one level of a `base:` chain is
  found per run, so a load over more than three such levels ends Failed. `EnsureNow` and `PumpUntil` default to no
  timeout: a caller bounds its waits. At exit
  `Quiesce` cancels every step that no worker has started, the ones that wait in the pool for a worker included, and
  starts none in between. A requested step on a worker finishes and commits (for up to 60 s, then it is cancelled too);
  one that only a cancelled request needed is let go with it: its result is dropped and it runs again at the next start,
  but for a tool's step, whose success commits.
- **Transient builds** (`ECachePolicy::Transient`, in memory, never written to the DDC or `BuildState`): an open
  document's unsaved edits (decision 25, "The inspector (M6)"), a source flagged `VCS001` (CRLF in a hashed text file:
  it builds in memory and still loads) and a builder that always builds transient. A dependent of such an upstream
  fails with an error naming it, since a stored build never depends on bytes no DDC record holds; but for a table whose
  CSV has CRLF line endings (M10): its Translate step hands the values on in memory and the table builds in memory from
  them.
- **Determinism checks** (decision 48): `assets build --determinism-check` builds each matching step twice with the DDC
  bypassed and compares the bytes, a difference being `BUILD002`; `-Ddc:Verify=<percent>` rebuilds that share of the DDC
  hits (shader programs and asset steps alike) and compares them, a mismatch logging `BUILD002` at Error and making
  `assets build` exit 1 while the DDC value keeps serving. `verify --nightly` runs both, and `assets cook --verify`.
- **External tools in the build service** (M9c decisions 16-18, 22-24, 29, 30, 38, 52). A Translate step whose importer
  names an external tool (`Model.Blender`: Blender) is a tool step: its key holds a `Tool` record, every path the tool
  reports is mapped once to a mount path (`IMP012` outside every mount), its result is checked again against the source,
  its inputs and the tool's identity, its determinism check runs across two processes and remembers a failing tool
  version in `ToolVerdicts.txt`, and each success writes the label index Analyze reads. Tool steps are admitted by the
  scheduler's per-tool queue, at most the tool's `SToolStatus::ProcessLimit` at once (`[Tools] BlenderProcesses` in
  AssetTool, 1 in every other host), each at High on the pool; a tool step that nothing needs any more while its
  request runs finishes, and a success commits (a failure is dropped, as any cancelled run's); a hard cancel (`Quiesce`
  after its window, a module barrier) ends it and commits nothing. "DCC sources (M9c)" has the rules.
- **The data builders** (`Assets/Pipeline/Builders/{DataAssetBuilder,DataTableBuilder}.h`) build data assets and tables
  into one Header chunk (§11.3; `Assets/Types/CookedContainer.h`): the payload inline, imports as authored with a zero
  GUID for the asset itself, resolved to canonical ids at load. They read the `.frt` source (a CSV table its Translate
  step's intermediate, since M10) and run the type's upgraders; a table row keeps its old id when its file's meta
  `SubAssets.Renamed` renames it, and is then pinned (`IBuildContext::GetSubAssetRenames`, which records that section
  alone, a `MetaSection` input: another edit of the `.meta` rebuilds no table); a CSV's codec errors (a missing, repeated
  or case-only key, a
  ragged row) and a `DATA009` fail the build. The `Raw` builder writes Raw's §11.3 Header and the bytes unchanged as
  chunk 1.
- **The Material builder** (`Assets/Pipeline/Builders/MaterialBuilder.h`; M7 decisions 12, 13; dev builds): facet `None`
  (one output for every target), bucket `Material`. It reads a `frt.Material` `.frt` tree (the tree cache, else a parse)
  and writes the Header of "Materials (M7)": the present mask, then `WriteCookedFromTree` of the effective tree, the
  textures as soft imports; frt.Material's schema and defaults enter its key as a recorded Schema input. No
  `.frtmat.yml` is built: `Material.Legacy` names no build since M7 (decision 15), and the builder's legacy input went
  with it. **`base:`** is the first `Build:Upstream` user, built generically: the builder calls
  `IBuildContext::GetUpstream(base)`, so a base not built yet gives `NeedInputs` once and the step restarts after the
  base has built (a cold chain C → B → A built for C runs C's and B's builders twice each, `NeedInputs` then built,
  and A's once, while the service's `Restarts` counts the requested step's restart alone, C's, so 1; until M9a a warm
  one still restarted each dependent once, which M9a's main-thread `Upstream` rule ended, above). It reads the base's
  payload back into a tree with
  `reflect::ReadCookedTree` (`Reflect/CookedTreeReader.cpp`, the inverse of `WriteCookedFromTree`: worker-safe, no typed
  instance; references come back as `{ $asset, sub? }` without path hints, a row reference as its table with its RowId
  pinned as `id`; `dump asset` uses it too), keeps the leaves the base's mask decides and layers the document over them
  per leaf - `albedo: { color: ... }` keeps the base's albedo texture, `albedo: ~` resets the whole group to the C++
  defaults. The output's mask is the base's plus the document's own keys, and the base's surviving textures join its
  imports. `BUILD001`: a base that names nothing (it builds again by itself when the asset appears), whose output is no
  `frt.Material` or cannot be handed over by the build service, or a cycle (the scheduler's); until M9a also a model's
  `material:` sub-asset. Since M9a (decisions 16, 17; piece B9) a model's `material:` sub-assets build from the model's
  intermediate (`GetIntermediate`; the builder never reads the source), with every field decided, so every present-mask
  bit is set: the factors as Translate stored them, each slot's texture resolved by its mount path (the slot space's
  `variant:<Space>` first, then the main asset; occlusion takes the main asset only, having no space), `normal.scale`
  and `occlusion.strength` from the C++ defaults layer, colour channels written as the shortest text of their exact
  double. A document's `base:` may name one, `base: { $asset: <model>, sub: "material:<label>" }`, and overrides it per
  field (Demo's 30 migrated documents do, "Models (M9a)"); a `base:` naming a mesh, image or texture variant is `BUILD001`
  "names the sub-asset <id> (<label>), not a material", one naming a sub-asset by native id (`sub: $hex`) is `BUILD001`
  at `base` before anything is asked, and one naming a label the model no longer has is `BUILD001` at `base` ("names no
  sub-asset <label> of <model>", the model as its GUID and path hint). When `GetIntermediate` answers Missing or Failed
  the builder adds one uncoded error worded per answer, the service's `BUILD001` being the coded one. An edit of a base
  rebuilds its dependents (early cutoff by output hash), and in dev hosts the
  catalog's reverse notes reload the loaded ones (`CRegistryCatalog`: every record that reaches a changed record through
  declared `Build` edges without `Path`, transitively, with the `InputsOf` of those edges' targets folded in). Analyze
  declares nothing new: the `base:` edge is the declaration. A base built by a game module's builder is not ensured
  again after a CodeStamp change (M6's limit on `GetUpstream`; the first content with a `base:` is Demo's 30
  migrated model-material documents, M9a, whose bases are Core-built).

## Data at run time

- **Data assets** (`frt.DataAsset`, `Assets/Types/DataAssetType.h`) load as their reflected type's instance: built on a
  worker when the type is `bWorkerConstructible` and reference-free, otherwise in `Finalize` on the main thread.
- **Tables** (`frt.DataTable`, `Assets/Types/DataTable.h`): `CDataTable` holds the rows in key order with their ids
  (`FindById`, a binary search; `FindByRowRef`, which also finds a pinned row by its key's hash through the pinned-alias
  array; `GetRowType`, the registry's `STypeInfo`, and `GetRowTypeId`), and `TDataTable<TRow>` is its typed view (a
  handle checks the row type once). POD row types (numbers, bool, enums, nested POD structs; no reference, EditorOnly or
  transient field; alignment ≤ 16) load in place; other rows are constructed once, on a worker when bWorkerConstructible
  and reference-free, otherwise in `Finalize` with `Continue`. In interactive mode a table whose rows are built in
  `Finalize` spreads over frames under `[Assets] FinalizeBudgetMs`, its row type's empty table serving meanwhile; in
  deterministic mode it finalizes in one `Pump`. `meta::RuntimeIndex` indexes numbers, bool, enums and strings
  (`FindAll` is an `equal_range`). An empty table has its row type in the registry catalog since M10, so a
  `TAssetPtr<TDataTable<T>>` to one loads.
- **Raw files** (`frt.Raw`, `Assets/Types/RawType.h`) load as `SRawPayload { std::span<const uint8> Bytes; }` over the
  data chunk, without a copy; `CAssetManager::ReadRaw` copies from it.
- **`LOAD004`** means a cooked stream that does not read: an import index outside the cooked import table, or bytes the
  type cannot take. An import the catalog cannot resolve does not fail the asset: it keeps the id of its authored GUID,
  so a soft reference to a missing asset resolves to nothing.
- **Blank's world is built from data** (decision 42): `Blank.SceneData` (`Content/Data/BlankScene.frt`: the camera's
  translation and `Shapes`, hard row references in spawn order) and `Blank.ShapeRow` (`Content/Data/BlankShapes.frt`:
  Floor, Cube, Sphere, Light). `BuildWorld` preloads the scene into `WorldAssets` (`FRT_ASSET` with its GUID), waits
  once, then spawns from the payload; every value equals the old literals bit for bit, so captures are unchanged
  (`BlankDataTest`). A row whose divisions are outside 2..1024 is refused by `Range` and skipped with one `[game]` line.
  Since M9a (decision 43; piece R9c) `Blank.ShapeRow` is version 2: its `Material` is a
  `TSoftAssetRef<graphics::SMaterial>` (soft, since `REF009` forbids a hard reference in a `TableRow` type), and its
  `Upgrade(1)` maps the old enum's `Floor`, `Shape` and `Light` to the three committed materials (`BlankShapes.frt` was
  re-emitted at version 2 through the one document writer); `BuildWorld` waits twice - the scene, then the spawned
  rows' materials, preloaded into `WorldAssets` in spawn order - and hands `FromMesh` each row's
  `Material.TryGet()` (it is the worked example of a data row naming a material).

## Input actions and maps (M10)

An action is a thing a player can do and the kind of value it gives; a map says which controls do it, and under which name
the game asks for it. Both are `.frt` data assets of Core's types (`Input/InputActionData.h`): `frt.InputAction`
(`SInputActionData`: `Kind`, `Button` or `Axis`) and `frt.InputActionMap` (`SInputActionMapData`), a primary asset found
as `InputMap:<file stem>`:

```yaml
$type: frt.InputActionMap
$version: 2
Actions:
  IA_EnableMove:
    Action: { $asset: a78fae121a544458b39998b4a0757a74, path: /Project/Input/IA_EnableMove.frt }
    Bindings:
      - MouseButton Right
  IA_MoveForward:
    Action: { $asset: 69260ebe9b61454a892f65cea0e6bcc5, path: /Project/Input/IA_MoveForward.frt }
    Bindings:
      - Key W scale=1
      - Key S scale=-1
```

- **They load like any data asset**: the `DataAsset` builder cooks them, a map holds its actions by hard references, and a
  handle to one is `TAssetPtr<input::SInputActionMapData>`. The engine keeps no library of them, creates none that is
  missing and evaluates none by itself.
- **An entry** is keyed by the name the game asks for. Its value's kind is the action's; `KindOverride` gives this map
  another one (`Input.ActionKinds`, a `DATA010` warning of `validate`, asks whether it is meant). Entries are kept in name
  order, as every keyed array.
- **A binding** is a line `<device> <control> [option=value ...]` (`Input/InputBindingText.h`, the one grammar for the
  evaluator, the import and the migration): `Key`, `MouseButton`, `GamepadButton` or `GamepadAxis`, a control's name, and
  the options `scale`, `deadzone`, `gamepad` and `mods`. Names ignore case, `_` and `-`. What does not parse is `DATA007`
  at its own line, and counts for nothing at run time.
- **Whoever reads the actions evaluates them** (`input::CInputMapEvaluator`, `Input/InputMapEvaluator.h`): a game, or each
  local player, owns one, made from the map's handle, and calls `Evaluate(device)` once per tick, without a device too,
  which releases what was held. `FindActionState(name)` gives `bDown`, `bPressed`, `bReleased` and `Value`: a `Button` is
  down while any of its bindings is; an `Axis` has the sum of its bindings' values, clamped to [-1, 1]. Names, kinds and
  bindings are resolved once and again when the map's or an action's content changes, so an edited file takes effect at the
  next `Evaluate`, and an action held through such a change stays held. Demo's `BeginPlay` and `Tick`
  (`Templates/Demo/Source/DemoGame.cpp`) show the whole of it: the map, preloaded into `WorldAssets`, then `LoadNow` for
  its handle. `LoadNow` waits for nothing there; unlike `TryGet` it also gives the handle of a map that did not load, whose
  actions come once its file is repaired.
- **A map made in code** is registered with `CAssetManager::RegisterTransient<SInputActionMapData>` ("Primary assets and
  bundles at run time (M10)"), with every action it names loaded. The evaluator then treats it as a file's map: it keeps
  the actions loaded and follows their edits.
- **The version 1 files** (`.frtinputaction`, `.frtinputmap`: line formats, never documents) are read by `Input.Legacy`
  for the migration alone: nothing builds or loads one. `FRT.bat assets migrate documents` turns them into documents ("The
  meta verbs", part `documents.input`); a project that has not run it is `MIG001`, and one left behind afterwards `MIG002`.

## Materials (M7)

Since M7 a material is an asset: a `frt.Material` `.frt` document ("Documents (`.frt`, M5)"), built by the `Material`
builder ("Builders and BuildState (M6)") into a cooked stream in the derived-data cache (dev) or a loose cooked chunk (a
package), and loaded through the streamable manager into one live `graphics::SMaterial` per material GUID, which
`CMaterialLibrary`, now a façade, handed out unchanged as `TRefShared<SMaterial>` (design §14.1; M7 decisions 1-13,
22-27, 48). Since game module ABI 10 (M9a decisions 4, 5, 35) the material's slot payload is the `SMaterial` itself,
in its v10 layout (textures named by id), and the bridge below is gone; since game module ABI 11 (M10 decision 39) the
façade is gone too, and a game asks for a material by reference. The bullets describe M7's design and say where M9a and
M10 changed it.

- **The type** (`Graphics/Render/MaterialData.h`; decisions 2, 22). `frt.Material` is `graphics::SMaterialData`, role
  `DataAsset`, `meta::Version(4)`, no upgraders, registered with Core's types in every host: `albedo { color, texture }`,
  `metallic`, `roughness`, `emissive { color, intensity, texture }`, `metallicRoughnessTexture`,
  `normal { texture, scale }`, `occlusion { texture, strength }`, `alpha { mode, cutoff }`, `doubleSided`,
  `specular { factor, ior, transmission }`: 18 leaves, each C++ default bit-equal to `SMaterial`'s member. Every group (`frt.MaterialAlbedo` and so on) is
  `meta::Instanceable`, so a document overrides per leaf (Duck's `albedo: { texture }` keeps the default colour); colours
  are `frt.Color` sequences, textures soft references to `frt.Texture`, alpha modes `frt.AlphaMode` (`opaque`, `mask`,
  `blend`). The fields are searchable and the texture fields are reference tags. Its asset type
  (`Assets/Types/MaterialType.h`; pool `CpuData`, no GPU part) names `frt.Material` as its document type and `Material`
  as its document builder, so every host, the headless ones included, loads materials the one way.
- **The cooked form** (decision 12): a §11.3 Header (`TypeVersion` = `MaterialTypeVersion` 1, payload inline) whose
  payload is a u64 present mask (little endian; bit *i* is leaf *i* in the order above, set when the asset decides the
  leaf by its own key or its `base:` chain) followed by `SMaterialData`'s cooked stream; textures are soft imports.
- **Asking for a material.** A game names it with an `FRT_ASSET` constant or a mount path, preloads it into
  `Context.WorldAssets`, waits there, and holds what `Context.Assets.LoadNow<graphics::SMaterial>` gives, which waits for
  nothing after that and, unlike `TryGet`, is also the handle of a material that did not load, so its repaired file shows: a
  `TAssetPtr<SMaterial>`, the material's one slot, whatever spelling named it (a former `.frtmat.yml` path resolves
  through `FormerPaths`). Inside a loading phase a request returns at once, the pointer valid and not yet ready, and the
  phase's end completes it, so every material is final before `BuildWorld`, `BeginPlay` or a module reload returns; outside
  one `LoadNow` waits, a counted synchronous load (`LOAD002` under `SyncLoadPolicy=Fail`; the templates' runs print `sync
  loads 0`). A material with no file is a transient (`Context.Assets.RegisterTransient<graphics::SMaterial>`). A field a
  document leaves undecided holds `SMaterial{}`'s value; no caller default exists.
- **The façade** (M7 to M9c; deleted by game module ABI 11, M10 decision 39). `CMaterialLibrary::LoadOrCreateMaterial(path,
  default)` (`SGameContext::Materials`) kept its signature from the engine before assets: it turned the absolute path into a
  mount path, resolved it through the catalog and gave the live object, with the caller's default for what the document did
  not decide (M7, M8) and, from ABI 10, a `TAssetPtr` with `MIG002` for a default no longer applied. The model façade,
  `SRenderModel::LoadFromFile`, resolved through the same attached library. README's "ABI version 11" has the edits that
  replace both, which `MigrationNoteV11Test` compiles and runs as written; the frozen v10 templates
  (`Core-Test/FrozenTemplates/v10`), whose Demo `GameModule.FrozenV10DemoPlaysTheSameWorld` builds and plays beside today's,
  were the last to use the input library, and no template used the material or model façade after M9a.
- **The bridge** (M7 and M8; deleted in M9a, decision 35: its `CMaterialBridge` in `Assets/Types/MaterialType.h`,
  `CScopedMaterialBridge` and the Global-set materials are gone with it; decisions 3, 4). The asset stage owned one,
  installed it
  (`assets::SetMaterialBridge`) and puts back the one it found installed at `ShutDown`; a test installs its own
  (`CScopedMaterialBridge`), and Core-Test fails a test that leaves one installed. The bridge keeps one live `SMaterial`
  per GUID for the stage's life, shared by the façade and `TAssetPtr<graphics::SMaterial>` (a material slot's payload is
  that object), so no material address is ever reused within a stage and the GPU scene's pointer keys stay valid until
  M9a re-keys them. Each Finalize recomputes the live object from scratch: the first registered caller default (else
  `SMaterial{}`) overlaid with every leaf the asset decides, then the derived `Flags`, and `Version` + 1; `Version`,
  `SourcePath` and `LastWriteTime` are always the live object's own. So a key deleted from a file falls back to the
  caller's default. Destroying the bridge drops only its references: a material a model still holds stays valid. Since
  M9a a material's payload is the `graphics::SMaterial` its own slot finalizes (`MaterialType`'s Finalize: the leaves
  the asset decides over `SMaterial{}`'s values, then the derived `Flags`), one slot per id; its `Version` is the slot's
  `ContentVersion`, a reload is a payload swap (M8 decision 19's reload contexts), and the GPU scene keys its entries by
  the slot's `HAsset` (decision 31).
- **Never writes; missing materials** (decision 8). Nothing at run time writes a material file, and a missing one is never
  created. A path that resolves to nothing is one `LOAD001` and an empty pointer; a path of another type gives an empty
  pointer; a failed build and a `.frtmat.yml` (which has no build) give the Failed placeholder with `LOAD001` once.
  (Until M10 the façade gave the caller's default for each, and before M9a a model's materials went through it by their
  derived `<stem>_mat<N>.frtmat.yml` spellings; a model's materials are its imports since.)
- **Reload** (decisions 13, 23). A material file's save, an edit of its `base:` chain (the catalog's reverse notes,
  "Builders and BuildState (M6)") and an inspector edit (a transient build) reload through the pipeline (decision 37 of
  M6): the type's Finalize wrote the recomputed values into the live object and bumped its `Version` (since M9a the new
  payload finalizes beside the old one and swaps in, and a rebuild of the same bytes swaps nothing: the reload cutoff,
  "Models (M9a)"); a failed rebuild keeps the live values with one `LOAD001`. `CGpuScene::Update` reports an existing
  material whose `Version` (since M9a its slot's `ContentVersion`) changed, and `CRenderer::PrepareScene` then restarts
  every view's accumulation, as it does for a rebuilt shader program. The
  material library's own watcher and its per-frame poll are gone, and scripted runs keep `[Assets] Watch=0`, so no file
  event can change a capture.
- **Placeholders and the GPU check** (decision 24). A handle to a material that is loading or failed gets one
  engine-owned `SMaterial` whose GPU table values equal the GPU scene's slot 0. Dev builds have `CGpuScene::CheckMaterialEntries()`
  (read-only): for each live bridge material whose GPU entry that update drew, the entry's `Version` must equal the
  material's and its table row what `WriteMaterialData` writes of the current values (texture indices aside); an entry
  of a material no longer drawn keeps its last `Version` and is counted apart as undrawn, not compared. The editor smoke
  test runs it on the first frame after a rendered update that followed the world's build, each module reload and the
  material reload, and prints `[smoke] ok material entries: <n> checked after <what>, <u> undrawn` (the undrawn count
  since M8), whose count, the entries compared, verify requires to be every drawn material (`MATERIAL_ENTRIES`). Since
  M9a the check walks the scene's `HAsset`-keyed entries, whose recorded `ContentVersion` must be the slot's, transients
  included: Demo 35 (its 34 material assets and the default material `FromMesh` gives the sphere made without one),
  Blank 3.
- **Textures by id since M8** (decision 10 of M7; M8 decisions 10, 11). In M8, for each texture the asset decided,
  Finalize wrote an empty string into `SMaterial`'s texture field: the texture was the bridge entry's id, which the GPU
  scene claims through the streamable manager ("Textures (M8)"), a null reference or an id nothing resolves claiming
  nothing (the factors render alone, as a missing file did). A field it did not decide kept the default's string, which
  the façade first made absolute against the folder of the path the caller asked for (a model's defaults relative to
  the model's folder), and which the GPU scene resolved as a mount path (its `variant:<Space>` of the slot's space
  first); `SourcePath` (the material's current file in dev, the requested path in a package) decided no texture.
  `Flags`' `UseBaseColorTexture` was derived as before: set when the base colour field named a texture that resolves (a
  decided id that had a record at the material's last Finalize, or a non-empty default string: `ApplyMaterialData`'s
  `TextureExists`), so every material field and capture stayed as it was. `assets::IRawFilePaths`, which turned ids back
  into files until M8, is gone with `CTextureManager`; ABI 9's layout was unchanged. Since ABI 10 (M9a decision 4)
  `SMaterial`'s five texture fields are `assets::TSoftAssetRef<STexture>` ids (null: no texture), claimed at first use;
  its texture paths, `SourcePath`, `Version`, `RuntimeIndex`, `LastWriteTime`, shader names and raster-state members are
  gone, the default strings and their resolver with them; `UseBaseColorTexture` is set when the base-colour id has a
  record in the catalog, so every material field and capture stayed as it was.
- **The package mount table** (decision 7). Release installs `CMountTable::ForPackage` at start-up (`/Engine` at
  `<package>/Engine/Content`, `/Project` at `<package>/Content`; no rule files, no plugins, no disk access), so
  `paths::ToMountPath` and `FromMountPath` work in every host; `CEngine::ShutDown` uninstalls the table in every
  configuration.
- **The material-use recordings** (decision 9; dev builds). The dev hosts of M7 to M9c, started with
  `-Assets:RecordMaterialUses=<file>`, recorded every distinct call of the material library and wrote the file at shutdown;
  game module ABI 11 removed the recorder with the library (M10 decision 40), so a project below version 9 records its uses
  on the M7 or M8 engine, with its unedited module, before it moves here (README, version 10's note, step (a)). What reads
  the recordings stays: `Graphics/Render/MaterialUseReader.h` has the format (`# FRT material uses v1`, then one sorted line
  per use, `<GUID|-> <requested mount path> <standalone|model:<model mount path>#<Assimp index>> <XXH3-64 of the default, 16
  hex> <default>`, the default being the caller's as the canonical flow map of the 18 authored fields), with
  `ReadMaterialUses` and `MakeRecordedDefault`, its one reader; `migrate --material-uses=<file>[,...]` reads them ("The meta
  verbs"). The templates' recordings are the goldens `Core-Test/Assets/Golden/MaterialUses-{Blank,Demo}.txt` (Demo 34 uses of
  34 materials, Blank 3 of 3: no material has two defaults, which `MaterialFieldGoldenTest` holds): frozen migration input
  since M9a (decision 40), like `MaterialFields.txt`, which nothing can record again; verify's step "material uses
  (Development)" and its `--update-material-uses`, refused since M9a, went with the recorder. `ToMaterialFields` (M9a
  decision 61) gives a payload's 18 fields for the tests that compare one with a recorded default (`SMaterial{}`'s keeps
  v9's text and hash).
  `Core-Test/Graphics/Golden/MaterialFields.txt` holds the compared fields (decision 36: the 18 authored fields, the
  resolved texture files and `Flags`) of every committed material per recorded use, as the legacy runtime read them; its
  test wrote it from the `.frtmat.yml` files and keeps it as a frozen record since the migrations, and
  `MaterialFieldEqualTest` (verification V1) requires every material, built by the builder, decoded and finalized by the
  material asset type (until M9a through the bridge), to give those fields bit for bit for each recorded use (since M8 a
  decided texture field is read from an id, since M9a the payload's, and the present mask, and turned into its file's mount
  path through the template's registry, which is what the golden's resolved file is).
- **Legacy materials.** After M7 nothing loads a `.frtmat.yml` ("Mounts, records and ids"): a project made before M7 is
  `MIG001` and opens read-only until `FRT.bat assets migrate --all` ("The meta verbs"), and until then its legacy
  materials are the Failed placeholder, with one `LOAD001` each; a `.frtmat.yml` left in a migrated root is `MIG002`.
  The inspector opens one read-only ("The inspector (M6)").
- **The game ABI** (decision 1; until M9a): no game-facing layout changes, and `FRT_GAME_API_VERSION` stayed 9.
  `SMaterial` keeps its
  layout, deprecated members included, and `CMaterialLibrary` reaches game code by reference only, every member out of
  line and its state behind one pointer: its public surface is `LoadOrCreateMaterial` and `ForEachMaterial` (tools),
  engine plumbing goes through `CEngineAccess`, and `GameModuleAbiTest` pins `SMaterial`'s offsets and
  `LoadOrCreateMaterial`'s type. It was a façade until ABI 11 (M10) deleted it. The deleted members (`GetSerializers`,
  `SetFileWatcher`, `ReloadModifiedMaterials`) were engine plumbing no game called. ABI 10 (M9a decisions 1, 4, 5) gives
  `SMaterial` its v10 layout and `LoadOrCreateMaterial` its `TAssetPtr` return, deletes `ForEachMaterial`, and
  `GameModuleAbiTest` pins the new layout and signatures (README's "ABI version 10").
- **Tests and the benchmark.** `MaterialBridgeTest` (since M9a `MaterialTypeTest`, its cases moved), `MaterialLoadTest`
  (`MaterialLibraryTest` until M10: spellings, phases, missing materials), `MaterialAbaTest` (verification V3: no live object's address reused, with a
  control run in which the bridge drops its objects and the check fails; since M9a re-expressed over `HAsset` keys,
  beside `GpuSceneKeyTest`), `MaterialFieldEqualTest`, `MaterialFieldGoldenTest`, `WatchedReloadTest`'s and
  `AssetStageTest`'s material cases; `MaterialBenchmarkTest.HundredMaterialsLoadInAPhaseFromAWarmDdc` (normal
  suite, dev builds) requests 100 materials with two textures each from a warm DDC in one loading phase,
  each pass a new stage, and guards `LoadMs`, `MainThreadUsPerMaterial` and `FinalizeUsPerMaterial` in Development
  (decision 41; ported off the bridge in M9a).

## Textures (M8)

Since M8 a texture is an asset: every image a material uses is a `frt.Texture` (the `Texture` importer, its settings from
rules and metas), built once by the `Texture` builder into RGBA8 mips in the D3D12 copy layout - DDC values in dev, loose
cooked chunks in a package - loaded through the streamable manager like any asset, and written by DirectStorage from
memory into the renderer's `GpuTextures` pool, which replaced `CTextureManager` with its decode, worker and path map
(design §14.2; M8 decisions 3-35). A warm start decodes no image, and a package none at all. Game code was unchanged
(ABI 9); since ABI 10 a material names its textures by id, and game code reaches a texture only as an id, never its
`graphics::STexture` ("Models (M9a)").

- **The kernel** (`Assets/Pipeline/Builders/TextureKernel.h`; decision 20): the one image decoder and mip filter, pure
  (spans in, `std::vector` out). `DecodeTextureImage` is stb_image's `stbi_load_from_memory` with 4 channels
  (`TextureKernel.cpp` holds stb's implementation, with `STBI_NO_HDR`, `STBI_NO_LINEAR` and `STBI_NO_STDIO`, and since
  M9c `STBI_NO_PSD`: bytes starting with `8BPS` go to the engine's PSD composite reader, `Builders/PsdKernel.h`'s
  `DecodePsdComposite`, one decoder per format, and the Texture importer analyzes them as `Texture.Psd` does, so a
  `.psd` pinned to `Texture` by a rule or a meta, or PSD bytes under another extension, still import: "DCC sources
  (M9c)"; the clang `__cpuid` workaround sits around stb's include there too). Since M10 a PNG whose chunk claims more
  bytes than the file has, that ends before its image data, or that holds a critical chunk stb does not know is refused
  before stb sees it, with the chunk's name and offset; every PNG that decoded before still decodes. Decodes are counted by
  `GetImagesDecodedCount` (the builds line's `images decoded`); `BuildTextureMips` is the pre-M8 runtime's box chain
  (colour filtered in linear space, normals renormalised, alpha linear; `min(ComputeTextureMipCount, 16)` mips), its mean
  colour (the 1x1 mip: `Srgb` through the sRGB table, `Linear` and `Normal` raw / 255), then the `MaxSize` and `Mips`
  cut. The sRGB conversions are committed tables (256 floats, and 256 thresholds, each the smallest float the pre-M8
  `std::pow` formula maps to its byte), so no CRT transcendental lies on an output path (design §7.7 rule 2;
  `CheckPipeline.py` gates `pow`, `exp`, `log`, `sin` and the rest in every builder row's sources): `TextureKernelTest`
  checks every threshold with the 64 floats on either side and every table entry in every configuration, and its
  `DISABLED_LinearToSrgbTableEqualsPowForEveryFloat` every float of [0, 1] (`verify --nightly` runs it in Release).
  `Core-Test/Assets/Golden/TextureKernel-Demo.txt` is a frozen record of the pre-M8 runtime's decode, written once at
  810fe8d: one line per Demo image and colour space (size, mips, the BLAKE3-160 of the tight mips, the mean colour's
  bits; 237 lines for 79 images). `TextureKernelGoldenTest` reproduces it through the kernel in every configuration;
  with `FRT_UPDATE_GOLDENS=1` it fails by design and writes nothing, since the kernel cannot vouch for itself.
- **Settings and variants** (`frt.TextureSettings`; decisions 21, 25, 26): `ColorSpace` (`Srgb`, `Linear`, `Normal`:
  the one enum, `assets::ETextureColorSpace` in `Assets/Types/TextureTypes.h`, reflected as `frt.TextureColorSpace`;
  the engine's preset `Texture/Color` gives every image `Srgb`), `Mips` (`Box`, or `None`: mip 0 alone), `Compression`
  (`None`; BCn is M13's), `MaxSize` (0; above 0, whole top mips are dropped until mip 0 fits on both axes - no resize
  filter) and `Variants`, a string of space-separated colour spaces besides `ColorSpace` (`Variants: Linear`,
  `Variants: "Linear Normal"`; its one parser, `ParseTextureVariants`, refuses an unknown, repeated or main name as an
  Analyze error naming the setting). Each name declares a sub-asset `variant:<Space>`, typed `frt.Texture` and built in
  that space; a material document claims one as `{ $asset: <guid>, sub: "variant:Linear", path }`, and a default string
  by the slot's space. Identical chunks are one content-addressed DDC value (a variant's mip 0 is its main asset's, when
  it has a chunk of its own); each variant is its own cooked asset with its own chunk file.
  Every field is Analyze-relevant ("Rules"): a rule or meta edit re-analyzes the file and reloads a loaded texture. The
  templates have no texture used in two spaces.
- **The `Texture` builder** (`Assets/Pipeline/Builders/TextureBuilder.h`; decisions 22, 23, 47; registered in dev hosts
  and AssetTool): name and bucket `Texture`, facet `Rhi` (a target without an RHI, `Win64-Headless`, builds none: `assets
  build` skips it and `dump asset` says it has no build), deterministic, thread-safe, cache `Store`. It reads the source
  bytes through its context (the build hashes exactly the bytes it decodes), runs the kernel in the main asset's resolved
  `ColorSpace` or the variant's space, lays the mips out and writes the values `Header`, then in chunk order `Mip<k>`,
  `Mip<k>Band<b>` and `Tail`, each bulk value an `EOutputDestination::GpuTexture`. Its key settings (baseline omission,
  enums by name): `ColorSpace` (`Srgb`), `Mips` (`Box`), `MaxSize` (0), `Compression` (`None`); `Variants` decides which
  steps exist and is no key field, and a variant step is keyed by its label (`variant:<Space>`) and carries the file's
  `ColorSpace` in its Settings record, so a main colour space edit rebuilds a variant into the same bytes. An image that
  does not decode, or whose sides pass 16384 once `MaxSize` is applied, is `BUILD001` (checked before the kernel runs
  when `MaxSize` leaves the source at its own size; when `MaxSize` cuts the chain, on the cut chain after the kernel).
  `TextureBuilderGoldenTest` builds every Demo image in each space through the real build service against the kernel's
  golden, and `TextureFootprintWarpTest` checks every planned range against WARP's `GetCopyableFootprints`.
- **The cooked format** (`TextureTypes.h`, `Assets/Types/CookedLayout.h`; decision 23): a §11.3 container (`'FRTC'`,
  container version 1, `TypeVersion` 1, no imports) whose bulk table lists one `GpuTexture` chunk per entry, then the
  payload `SCookedTexture` - FRT's own format enum (`Rgba8Unorm` = 1, never a DXGI value), colour space, mip count, size,
  the mean colour's four float bit patterns, `TightBytes` and `FootprintBytes` - and a 32-byte `SCookedTextureMip` per
  mip (size, row pitch, rows, first chunk, chunk count, rows per band, offset in its chunk), little endian, fixed width.
  Each mip is in the D3D12 copy layout (rows padded to 256 bytes, subresources at 512-byte offsets within a chunk); the
  mips whose footprint is under 64 KiB share the `Tail`, one chunk from offset 0; a mip over 16 MiB is cut into bands of
  whole rows (Demo has none: its largest mip, 2048², is 16 MiB exactly); each chunk's size is its range's footprint
  total, as DirectStorage requires. `ReadCookedContainer` and `WriteCookedContainer` (`CookedLayout.h`) are the generic
  container reader and writer: the builder writes through them, the texture type, `dump asset` and the cooker read
  through them, since M9a the cooked mesh and model formats too, and since M10 every cooked header: the data containers'
  and Raw's functions are wrappers that add only their own promises (no bulk and an aligned payload; Raw's unpadded payload
  at 68). Hence a material whose `base:` names a texture fails with `BUILD001` ("base: the output of <id> is no
  cooked Header: a reflected payload has bulk chunks").
- **The texture type** (`Assets/Types/TextureType.h`; decision 4): `frt.Texture` registers with Core's asset types in
  every host. Its header and bulk are read together into CPU memory by the load pipeline, decompressed by the decoder and
  hash-checked in dev (decision 3: the integrity rule fix A rests on, "Derived-data cache"). `Decode` (a worker) checks
  the cooked header against the layout rules and passes the bulk blocks through; `Finalize` makes the payload,
  `graphics::STexture` (`Graphics/Render/TextureAsset.h`: size, mips, colour space, format, mean colour, tight and
  footprint bytes; no GPU object, so Ready means CPU-finalized), charges its footprint bytes to the slot table's
  `GpuTextures` column and hands the mip table and the bulk blocks to the installed pool (`ITexturePool::Admit`, under
  the load's owner slot and issue order). With no pool installed it fails with `LOAD001` (`LOAD003` in a package),
  "frt.Texture has no GPU pool in this host". A texture's bulk waits in CPU memory for its upload turn, counted in the
  pool's staging figure (Demo about 500 MiB at start-up, as the pre-M8 decoded mips were), and is freed once written.
- **The pool** (`CGpuTexturePool`, `Graphics/Render/Scene/GpuTexturePool.h`; decisions 5-7): owned by the GPU scene,
  keyed by the owner slot's `HAsset`, registered, attached and installed by `CRenderer::AttachAssets`; asset code, the
  asset stage and the Loaded assets window see it only as `assets::ITexturePool`. Its GPU tick, where `CGpuScene::Update`
  ticked the texture manager, walks its queue in first-claim order, which is the loads' issue order: it charges each
  texture its tight bytes against `[Assets] UploadBudgetMB` (96), always takes the first and stops at the first that
  does not fit; creates each texture in `COMMON` (RGBA8 typeless, an `SRGBA8` SRV for `Srgb` and `RGBA8` otherwise,
  named after its mount path; since M9a placed in the pool's `"GpuTextures"` heaps: "Models (M9a)", placement) and has
  the dispatcher write its chunks from memory (`IssueGpuWrites`: one batch a tick at
  Normal priority, one group a texture, so a failed texture fails alone). It publishes in issue order once the backend
  reported a batch, which it does only after the batch's fence was reached: the direct queue waits on that fence
  (`IGpuBackend::QueueWaitExternal`, before the frame's `executeCommandList`), `CBarrierBatch` moves the texture to
  `ShaderResource`, and then its SRV and mean colour become visible and the residency epoch moves. A write a barrier
  cancelled (`bCancelled`) goes back into the queue at its place with its blocks; any other failure fails the texture.
  `CDevice::UploadTexture` stays for ImGui and the dev checker; no asset texture takes it.
- **Budgets** (decisions 8, 33, 49): until M13 the GPU total is `[Assets] DeterministicGpuBudgetMB` (2048) in every
  mode, and the pool's budget is (that − `IoStagingMB`) × `GpuTextureShare` = (2048 − 128) × 0.7 = 1344 MiB, against
  Demo's about 500 MiB (since M9a `ComputeGpuPoolBudgets`' `Textures`, the same figure, the rest being the `GpuGeometry`
  pool's). A texture is charged its footprint bytes from `Finalize` until its unload. The streamable manager,
  not the pool, evicts Cached textures while the pool is over budget, in design §8.7's order (load priority, last-used
  frame, footprint bytes smallest first, id) and as a real slot unload (the resource goes through `DeferRelease`, since
  M9a `CDevice::Destroy`, its heap range returning with the frame's fence, in the next tick; a request later loads it
  again from the DDC), and it holds a Normal or Background request for a texture
  while the pool is over budget (a deterministic wait escalates it to High, which is admitted with one overrun line).
  There is no opportunistic trim. Known limits until M13: no DXGI budget, so a GPU with less memory than the fixed
  total is not protected, and when every claimed texture is referenced and the total is passed, held claims render
  their factors until admitted.
- **Deterministic mode** (decision 9): the pool takes the manager's mode. A texture claimed in frame N is issued by
  `Pump(N+1)`, finalized in its step 4 and written and published by that frame's tick, as the pre-M8 runtime made it
  resident. After issuing, the tick waits on the CPU until every batch it issued this frame is reported, at most 30 s a
  batch: past that, `[assets] error: GPU texture writes not reported after 30 s: batch <n> of <t> texture(s), ...` once,
  the batch publishes whenever it reports, and a scripted run ends with exit code 1 (`STexturePoolStats::ReportTimeouts`
  counts these timeouts alone, never a detach's drain, and starts at 0 at each attach).
  The wait depends only on the I/O thread, which waits only on DirectStorage. In interactive mode the tick publishes at
  its start every reported batch in issue order and stops at the first that is not.
- **Claims** (`CGpuScene::EnsureMaterial`; decisions 10-13): when a material entry is new, its slot's `ContentVersion`
  moved (in M8 its `Version`) or its claims were released, the scene claims its textures in slot order and space -
  base colour `Srgb`, normal `Normal`, metallic-roughness `Linear`, emissive `Srgb`; occlusion has no slot - each a
  `CStreamableHandle` of
  `Request(id, Normal)` the entry holds: since M9a (decision 32) the id the material payload holds in that field (in M8,
  for a field the material asset decided, the bridge entry's id, `CMaterialBridge::FindByLive`, and otherwise the
  field's default string, resolved as a mount path with `#variant:<slot space>` first, then without, and tried again in
  every Update while it resolved to nothing: the strings, their resolver and that retry went with the bridge). A null
  reference is no claim (no SRV and a white mean colour: the factors render). After a `ContentVersion` change (a
  reload's payload swap; in M8 a `Version` change) the new handles are taken before the old ones go (an unchanged
  id stays
  resident; a superseded texture is Cached), and an entry not drawn for 600 Updates releases its claims and takes the
  same ids again silently when drawn: so the textures of the scene's unused models become evictable. A claim the budget
  holds has no slot until admitted, and its row follows. Rows follow the pool's residency epoch, which moves with every
  publication, replacement and removal of a published resource (and in dev builds when a failed texture starts answering
  the checker), never with a claim released to Cached; it replaced the resident count in the emissive-light hash, so
  captures stay byte-exact.
- **The colour space is the asset's** (decisions 27, 28): a texture is built in its own space, which `migrate
  texture-colorspaces` wrote into the templates' metas from their material documents and recorded uses ("The meta
  verbs"). When a claim's texture is published in another space than its slot's (a use no document shows), the GPU
  scene logs `MIG002` once per texture and slot space, so a wrong space never shades silently; no template run logs one.
- **Placeholders and failures** (decision 18): a texture loading has no SRV (its material renders the factors); a failed
  one answers, in dev builds, a generated 8x8 magenta and black checker (an engine object, made through
  `CDevice::UploadTexture` at the first failure, so runs where nothing fails take no extra bindless slot), and no SRV in
  Release; the mean colour stays white for both. A failure is one `LOAD001` (`LOAD003` in a package) with the texture's
  first requester, and dev builds add one line per claiming material and slot (`texture <path>, whose GPU writes failed,
  is claimed by material '<name>' for <slot> ...`). A texture whose build, read or decode fails, before the pool ever
  sees it, also answers the dev checker once a material claims it, with the line `texture <path>, whose load failed, is
  claimed by material '<name>' for <slot> ...`. A write larger than the I/O backend takes in one request is refused
  and fails its texture, the line naming its size and "[Assets] IoStagingMB must be at least 16".
- **Reload** (decision 19): a saved image reloads through the pipeline (the registry's change, a shadow load at High,
  `Finalize`, the swap at `Pump` step 7). The shadow admits under its owner slot, which the pool treats as a
  replacement: the old texture stays published until the new one is written under the upload budget and published, then
  the SRV switches, the epoch moves (every row follows) and the old resource goes through `DeferRelease` (since M9a
  `CDevice::Destroy`). Since M9a a replacement is written only once its shadow swapped in (a shadow finalized in a wait
  waits for the next full `Pump`, as a mesh's does), in deterministic mode a held replacement holds every later texture
  until that swap (M8 decision 31's claim order), and a rebuild of the same bytes replaces nothing (the reload cutoff,
  "Models (M9a)"). A shadow
  superseded or failed before its swap cancels its replacement (`ITexturePool::CancelReplacement`), and a failed rebuild
  keeps the published texture with one `LOAD001`.
- **Idle, detach and exit** (decisions 15, 16): the pool is idle when nothing is queued, being written or reported and
  unpublished; `CGpuScene::IsStreamingIdle()` is `Assets.IsIdle()` once the first frame ran, and the capture gate is that
  check alone (texture bytes no longer pass through the frame's upload pool, so its trim, which no gate or smoke run
  fired before M8, still never fires: no `[rhi] upload pool replaced` line). `CRenderer::AttachAssets(nullptr)` first
  has the scene drop every claim, then drains the pool (queued writes dropped, issued batches waited for up to 10 s,
  `Admit` refused from then on), waits up to 10 s for the manager to be idle, unregisters and uninstalls the pool,
  releases every resource, flushes the queue and only then detaches the I/O backend's device.
  `CEngine::UnloadGameModuleForExit` calls
  `CRenderer::ReleaseAssetClaims()` first, so the renderer's claims are no leak. A detach is final for the manager's
  textures in M8: attached again, its Ready and Cached textures would render factors until loaded anew, which the scene
  names in one `[assets] error` line; every host attaches once.
- **Headless** (decisions 29, 34): `Development-Headless` and `Release-Headless` install no pool and claim nothing, and
  materials still load; a texture a headless host's data references hard fails once (it has no build there, or is not
  cooked). A `Win64-Headless` cook converts no texture and its package ships no image ("Cooking and packages (M6)").
- **Host lines** (decision 31; dev hosts): the builds line's `(<m> main thread)` and `<i> images decoded`, the idle
  line's `texture <t>` and the exit's `[assets] textures: claimed <c> (distinct), published <p> (distinct), replaced
  <r>, failed <f>, issue-order breaks <o>, claim-order breaks <k>, uploaded <u> MiB, peak staging <s> MiB`
  ("Loading at run time (M6)"), its figures from `ITexturePool::GetStats`: `claimed` and `published` count distinct
  textures (a module reload's re-claims and a reload's re-publication do not count twice; `replaced` counts the
  latter), `uploaded` the tight bytes of writes that landed (a failed write counts none); `issue-order breaks`
  (publications below an earlier one's issue order) is 0 by construction, and `claim-order breaks` (issues below an
  earlier one's first claim) is 0 in deterministic mode and informational in interactive runs, where a texture not yet
  finalized is legitimately passed by. Dev builds' `CGpuScene::CheckTextureClaims()` compares each drawn entry's claims,
  their requests and slots, and its row with decision 10's rule and the pool: `[assets] texture claims: <n> checked,
  <s> stale` (the smoke's check).
- **Tests and benchmarks.** `TextureKernelTest`, `TextureKernelGoldenTest`, `TextureBuilderTest`,
  `TextureBuildServiceTest` (the real build service: cached values, variants, the warm step as a main-thread state hit
  with no source read), `TextureBuilderGoldenTest`, `TextureFootprintWarpTest`, `TextureTypesTest`, `CookedLayoutTest`,
  `TextureImporterTest`, `TextureTypeTest`, `GpuTexturePoolTest` (the pool over `Core-Test/Graphics/FakeTextureDevice.h`,
  no GPU: budgets, order, replacements, the detach, the budget pressure of decision 33), `IoDispatcherGpuWriteTest`,
  `DirectStorageIoBackendTest`'s GPU cases (WARP, normal suite) and the hardware pair `DirectStorageGpuTest`
  (`FRT_GPU_TESTS=1`, verify's `Core-Test GPU tests` step), `MaterialBridgeTest`'s (since M9a `MaterialTypeTest`'s),
  `AssetStageTest`'s and
  `WatchedReloadTest`'s texture cases, `MigrateTextures`, `CookTextureTest`. `TextureStreamingBenchmarkTest`:
  `SixtyFourTexturesLoadThroughThePoolFromAWarmDdc` (dev builds: `LoadMs`, `MainThreadUsPerTexture`,
  `FinalizeUsPerTexture`, `IssueUsPerTexture`), and `SixtyFourCookedTexturesLoadThroughThePool` and
  `IdlePumpWithTwoHundredResidentTextures` (Release-capable, over loose cooked chunks and the fake device; in the nightly,
  new figures judged from M9a) are guarded by decision 42's rule from runs on the merged tip (10 alone, 3 whole-suite
  runs per build): the warm-DDC case in Development (`LoadMs` 35 ms, `MainThreadUsPerTexture` 150 us,
  `FinalizeUsPerTexture` and `IssueUsPerTexture` 8 us), the cooked case's `FinalizeUsPerTexture` (8 us in Development,
  6 us in Release) and `IssueUsPerTexture` (6 us), and `IdlePumpUs` (5 us); the cooked case's `LoadMs` and
  `DeviceUsPerTexture` and the warm case's `DoublesUsPerTexture` are reported only.
  `TextureBuildBenchmarkTest.BuildsDemoSizedTexturesAtAFixedRate` (`DecodeMipsMsPerMiB`) is guarded in Development (10
  ms/MiB). `FinalizeUsPerTexture` is reported against the design target of 200 us.

## Models (M9a)

Since M9a a model is an asset: a `.gltf` (or `.glb`) is a `Model.Gltf` record whose Translate step runs Assimp once per
source change into an intermediate, from which the `Mesh`, `Model` and `Material` builders make the model's cooked mesh,
its import table and its materials - DDC values in dev, loose cooked chunks in a package - which the streamable manager
loads like any asset; the renderer's `GpuGeometry` pool has DirectStorage write each drawn mesh, from its resident CPU
blocks, into placed buffers. No host imports a model at run time, no package ships a `.gltf` or a `.bin`, and game code
holds asset handles (module ABI 10, README's "ABI version 10"; design §14.3; M9a decisions 1-63). Every capture and
template byte stayed as it was: the kernel reproduces the pre-M9a import bit for bit.

- **Labels and Assimp's material order** (`Assets/Pipeline/Importers/GltfLabels.h`; decisions 9, 10). Under `Hierarchy:
  Flatten` a model has exactly one built mesh, the sub-asset `mesh:#flat` (`frt.Mesh`), holding every section in
  Assimp's `aiMesh` order; Assimp's glTF importer always appends a default material after the imported ones, the
  sub-asset `material:#default`. Analyze declares both first, so a glTF mesh named `#flat` or a material named
  `#default` collides (`CLabelMaker`'s error, no entry) and never takes a reserved label. A glTF material's label is its
  glTF name (`material:<name>`; `material:#<index>` unnamed; `#2`, `#3` for duplicates in document order), while its
  Assimp index is Assimp's retrieval order, not the document's: the default scene's nodes depth first, each node's
  children before its own mesh, each mesh's primitives in order, then skins and animations (`GltfAssimpMaterialOrder`:
  Sponza's Assimp materials 1-12 are its glTF materials `#3`, `#1`, `#4` ... `#12`, `#2`). A glTF material Assimp does
  not import (nothing it retrieves uses it) keeps its entry, flagged `NoBuild`, and has no build; a reference to it is
  `COOK001`, and it claims no texture. The glTF-native `mesh:<name>` entries stay registry facts (their tags) with no
  build until `Hierarchy: Preserve` builds them under the same labels. An external `image:` entry has no build: its file
  has a texture record of its own (a file no importer claims is the model's companion instead), which the model's
  materials name and a reference must name (`COOK001` names the file through the entry's path edge, and gives a
  companion's entry the text of an image with no build; `REF005` reports the reference before a cook does). Since M9c an
  embedded `image:` entry that a built material uses through one of the five stored slots, and whose media type (its
  `data:` URI's or `mimeType`) is PNG or JPEG, or that a Blender export wrote as a PNG or JPEG, is flagged `Embedded`
  and builds as a texture from the Translate's `Image:<label>` value, in the colour space of its first use; an embedded
  image that is no PNG or JPEG (KTX2, WebP) gives its slot no texture and one warning naming the type ("DCC sources
  (M9c)", embedded images; until M9c every embedded image's slot got no texture and one `[assets]` warning). Analyze
  also declares what the model imports as `Hard|Declared` edges from the record to `<file>#mesh:#flat`, each material
  Assimp imports in its order and `<file>#material:#default` (a `Remap` replaces the remapped material's edge), so `refs
  <model>` and `why` show a model's mesh and materials (fields `meshes` and `materials`), the closure walk pins them
  before the model's `Finalize`, and the cook keeps them in `HARDDEPS`.
- **Settings** (`frt.GltfSettings`; decision 11): `Hierarchy` (`Flatten`; `Preserve` is `BUILD001` at
  `Settings.Hierarchy`, "Hierarchy: Preserve arrives with node hierarchies"), `Tangents` (`Generate`: Assimp's
  `CalcTangentSpace` fills a mesh without tangents; `Import`: such a mesh takes the kernel's default tangent frame) and
  `ScaleFactor` (1: multiplies positions in the kernel, so area, centroid and bounds follow; normals untouched). Every
  field is Analyze-relevant ("Rules"), and defaults are left out of every key, so the templates' keys and bytes did not
  move.
- **Translate** (decisions 12, 13, 15, 18; `GltfTranslate.h`, `AssimpRecordingIo.h`, `Builders/ModelKernel.h`,
  `Builders/ModelIntermediate.h`): the cached step "Builders and BuildState (M6)" describes, keyed by the row
  `Translate:Model.Gltf`. `ImportGltfScene` is the one Assimp import (the pre-M9a runtime's flags; one
  `Assimp::Importer` per call and no Assimp logger, so steps import on several workers at once; counted by
  `GetModelImportsCount`), through `CAssimpRecordingIo`, the one Assimp I/O system, which opens a `.bin` by its name as
  written, else its URI escapes decoded, and records every file it reads. Texture URIs resolve through the registry,
  not the disk: the raw URI's mount path relative to the model's folder if a record answers, else the decoded one's,
  else none. The pure model kernel (`ConvertModel`, `ConvertMaterial`; no CRT transcendental, scanned by name by
  `CheckPipeline.py`) turns the scene into the flattened 72-byte `SVertex` and `uint32` index streams, the sections and
  per Assimp material its label, its glTF index, its factors as the pre-M9a import read them and each slot's texture
  mount path, which `WriteModelIntermediate` stores as one little-endian value (`FRMI`). Translate checks that Assimp's
  material count is the retrieval order's plus the default and that each named glTF material's name is Assimp's;
  that, an Assimp error, a missing `.bin` (naming its URI), an unknown setting name and a non-positive `ScaleFactor`
  are `BUILD001`. Translate keeps its own copy of the relative-path rule, which `GltfTranslateDirectTest` holds equal to
  Analyze's (the row does not glob the registry's sources).
- **The builders and the cooked formats** (decisions 17, 19-21, 48; dev builds, `Assets/Types/MeshTypes.h`). `Mesh`
  (`Builders/MeshBuilder.h`, facet `Rhi`) writes the cooked mesh: a §11.3 container (`'FRTC'`, `TypeVersion` 1, no
  import) whose payload is a 44-byte header (counts, layouts, `MeshFlagHasRtStream`, bounds) and a 64-byte record per
  section (index and vertex ranges, material index, area, centroid, bounds), and whose bulk chunks are `Vertices`
  (`SVertex` records), `Indices` (section-local) and, for a target with an RHI, `RtVertices` (28-byte records, a
  `GpuBuffer` destination); the RT stream and each section's area (accumulated in double), centroid and bounds come
  from `ComputeMeshDerived` (`Assets/Types/MeshDerived.h`), the one function the pre-M9a upload used. `Model`
  (`Builders/ModelBuilder.h`, facet `None`) writes a Header only: the import table (the mesh as `{zero GUID, the id of
  mesh:#flat}`, zero GUID being this asset, then each material in Assimp's order as `{zero GUID, the id of its label}` or
  its `SubAssets.Remap` target's id) and the indices into it. The registry says these ids
  (`IBuildContext::GetSubAssetId`): a renamed part keeps the id of an older label. The `Material` builder builds the
  `material:` sub-assets ("Builders and BuildState (M6)"). Each row's sources are in `BuilderVersions.inl`; an edit of
  the runtime's reader, `MeshTypes.*`, moves the `Mesh` and `Model` rows only.
  `Core-Test/Assets/Golden/MeshKernel-Demo.txt` is the
  frozen record of the pre-M9a import (per Demo model its mesh, `vb ib rt sec stats`, and its materials; per template
  generator call its transient mesh), which `ModelKernelGoldenTest` (Debug, Development and Release) and
  `MeshBuilderGoldenTest` (every Demo glTF through the real build service) reproduce; nothing regenerates it.
- **At run time** (decisions 2, 3, 22, 23, 36). `frt.Mesh` (`Assets/Types/MeshType.h`) decodes the cooked mesh on a
  worker and finalizes `graphics::SMesh`, whose streams and sections are `TAssetSpan`s over the decoded `CAssetHeap`
  blocks, adopted without a copy, and with the geometry pool installed admits them there (no GPU object yet).
  `frt.Model` (`ModelType.h`, `CpuData`) finalizes `graphics::SRenderModel { TAssetHandle<SMesh> Mesh;
  TAssetSpan<TAssetHandle<SMaterial>> Materials; }`, weak handles in Assimp's order (a null one is an import that
  resolved to nothing: the GPU scene draws the default material for it); the model's slot holds private refs to them,
  so a Cached model does not pin them, and a Cached model whose mesh or material was evicted meanwhile loads again in
  its own slot instead of reviving (decision 2). A mesh's streams, the RT one included, stay CPU-resident with the
  payload, charged to its slot, until M12's file-source writes let the pool write a GPU-only stream from its chunk
  instead (M9b decision 26: the copy stays through M9b). Placeholders: an empty mesh, and a model with no mesh.
- **The `GpuGeometry` pool** (`CGpuGeometryPool`, `Graphics/Render/Scene/GpuGeometryPool.h`; decisions 24-27, 30): owned
  by the GPU scene, keyed by the mesh slot's `HAsset`, registered after `GpuTextures`, attached and installed by
  `CRenderer::AttachAssets`; asset code sees it as `assets::IGeometryPool`. A mesh gets buffers when something first
  draws it: `CGpuScene::Update`'s geometry-use pass adds a GPU use of each newly drawn model's mesh in instance order (one
  per mesh per model entry), and the pool's GPU tick creates its three buffers (the RT stream, the raster vertices, the
  indices: the pre-M9a order, so bindless indices follow) in `COMMON`, has the dispatcher write them from the resident
  CPU blocks (one batch a tick, one group a mesh, each stream split into writes covering it exactly, never an empty one),
  waits on the CPU until the backend reports the batch and publishes in use order, in the same tick: the direct queue
  waits on the batch's fence, `CBarrierBatch` moves the buffers to their final states, and a model is drawn in the frame
  it first appears, as before M9a; since M9b it is ray traced from the Update its BLAS is built, which at the default
  `BlasBuildsPerFrame` is that same Update on the templates (decisions 16, 17). Past 30 s a batch logs `[assets] error:
  GPU geometry writes not reported after 30 s` once (`ReportTimeouts`, and a scripted run's exit code 1, as for
  textures). The scene reads only a mesh's published version (its buffers, sections and CPU streams), so a mesh whose
  payload swapped draws from its old version until the new one publishes. `EnsureModel` then asks for the model's BLAS
  over that version; at M9a it built it at once, unlimited per frame, and since M9b the pool's one queue builds it, a
  record shared by the models over one mesh with equal opacity ("Geometry behaviour (M9b)"): the pre-M9a flags
  (`PreferFastTrace | AllowCompaction`), its compaction tried once at its build frame + 3, committed (the exit line's
  `blas` MiB, in no slot's charge). An entry undrawn for 600 Updates (since M9b one Update while the pool is over
  budget) releases its BLAS, then its use; at M9a the buffers went with the mesh's last use, and since M9b they stay,
  kept at zero uses, until the pool's LRU takes them under budget pressure (or the mesh is unloaded or replaced), so a
  model drawn again re-uses them with no write and builds its BLAS anew. The budget is `ComputeGpuPoolBudgets`'
  `Geometry` (576 MiB at the defaults). Same-tick publication costs the main thread a wait on DirectStorage in frame 1
  (Demo and Blank about 33-38 ms in Development, most of it the device's first GPU queue) and at every later tick that
  writes buffers (a mesh used for the first time, a replacement, and since M9b buffers the LRU released and a use asked
  for again; a use of kept buffers writes nothing and waits for nothing), interactive runs included: the exit line's
  `wait <w> ms total, <wm> ms max`.
- **Placement** (decisions 28, 29; `Graphics/Render/RHI/GpuHeapAllocator.h`). Asset buffers and textures are placed:
  `CDevice::CreateBuffer` and `CreateTexture` take an `SGpuPlacement` naming a `CGpuHeapAllocator` the device owns
  (`CDevice::CreateHeapAllocator`: the texture pool's `"GpuTextures"`, the geometry pool's `"GpuGeometry"`, one per
  `Initialize`), which places them in 64 MiB heaps (`GpuHeapBlockBytes`; a larger resource gets a heap of its own),
  buffers at 64 KiB (`GpuBufferPlacementAlignment`); a placed resource leaves through `CDevice::Destroy` (the public
  `DeferRelease` logs an `[rhi]` error for one), its range returning with the frame's release fence, and
  `CDevice::GetHeapAllocatorStats()` sums every allocator (the geometry exit line's `heaps` counts the geometry pool's
  own). Placed memory is not zeroed:
  every write covers its resource whole, and a range is placed again only after its previous resource's fence was
  reached on the CPU, so no aliasing barrier is needed. Acceleration structures and engine targets stay committed. A
  device of resource-heap tier 1 refuses placement with one `[rhi]` line, and every resource asked to be placed is then
  created committed (nvrhi logs its own errors first: the tier is found by a probe after a failed bind).
- **The GPU scene's keys** (decisions 31-33). Model and material entries are keyed by the slot's `HAsset` and record its
  `ContentVersion`, refreshing in place when it moves; a slot freed and reused at its index gets a new entry, and the
  freed one is never read again (`GpuSceneKeyTest`). Entries survive a world rebuild, so a module reload uploads and
  builds nothing for an unchanged cooked mesh. `EnsureMaterial` claims each texture by the id the material payload
  holds ("Textures (M8)"). An undrawn material entry releases its claims and keeps its row: rows are not recycled (as
  M8's were not; recycling would move table indices, which captures see).
- **Transients and `MakeMesh`** (decision 34; `Graphics/Mesh.h`, `Graphics/Model.h`). `MakeMesh(vertices, indices)` is
  the one way to make an `SMesh` (each stream copied into one heap block, one section), and every generator
  (`MeshGeneration.h`, `GeometryScript.h`) returns through it. `SRenderModel::FromMesh(SMesh&&, TAssetPtr<SMaterial> =
  {})`
  completes the mesh through `ComputeMeshDerived` and registers it, a transient `frt.Model` and, with no material, a
  transient default `SMaterial{}`, as transient assets (`CAssetStage::RegisterTransient`): at M9a one slot per call,
  never deduplicated, and since M9b a registration identical to one still held gets that slot (decisions 19-22), so
  Demo's `Sphere` and `Light 1` share one mesh slot and one set of GPU buffers (two models, their materials differing;
  one BLAS since C4) and every default `SMaterial{}` is one slot ("Geometry behaviour (M9b)"); Ready on return through
  the same Decode and Finalize as a cooked asset, never Cached, freed at the next `Pump` once nothing holds it. A
  transient's identity is derived from its bytes, so a leak line names it by that id. The portal quad was made lazily
  in extraction until M9b, which makes it at `BuildWorld` (decision 23); one never shown gets no GPU use.
  `MeshContentsLine`'s `Format*Call` functions name the templates' generator calls by their argument values
  (`GenerateCube((0.65,1.8,0.65),1)`), as the golden and the smoke's `mesh contents` lines do.
- **Overriding a model's material** (decision 16). `SubAssets.Remap` is applied in one place, the `Model` builder's
  import table: for a remapped label the model imports the target material instead of its own `material:` sub-asset.
  `base:`, `$asset` references and the alias index never follow `Remap`, so a document can be a model's override and be
  based on the material it replaces. "Extract materials..." in the Content Browser makes both sides; by hand they are a
  material document with `base: { $asset: <the model's GUID>, sub: "material:<label>", path: <the model's mount path> }`
  and only the keys it changes, and in the model's meta `SubAssets: { Remap: { "material:<label>": { $asset: <the
  document's GUID>, path: <its mount path> } } }`. A `Remap` edit re-analyzes the record and rebuilds only the `Model`
  step. A `Remap` key that names no label of the file keeps the importer's warning and changes nothing; a target that is
  no `frt.Material` (by the asset type the registry holds for it) is `BUILD001` at `SubAssets.Remap.<label>`; a missing
  one leaves its material handle null. A `<stem>_mat<N>.frt` name means nothing from M9a on: a model reads its materials
  from its glTF, and only `Remap` overrides one (`migrate model-materials` turned Demo's 30 such documents into
  overrides: "The meta verbs").
- **What game code sees** (decisions 1-7; README's "ABI version 10"). `Comp_RenderModel::Model` is a
  `TAssetPtr<SRenderModel>` (a copy is one AddRef, so a world clone shares handles and makes no slot); payloads are
  read-only, and a new mesh is `FromMesh(MakeMesh(...), material)`. A material made in code (v9's `NewShared<SMaterial>`
  handed to `FromMesh`) is registered with `CAssetManager::RegisterTransient` since ABI 11 ("Primary assets and bundles at
  run time (M10)"); version 10 had no form for it. `BuildWorld` preloads its models and materials into
  `Context.WorldAssets` and then takes each handle with `Assets.LoadNow`, which waits for nothing there; unlike `TryGet`
  it also gives the handle of one that did not load: a broken model appears once its file is repaired, and a mesh whose
  material is broken wears a neutral grey until then.
  `graphics::STexture` is not readable by game code: a game reaches a texture only as an 8-byte
  `TSoftAssetRef`/`TAssetRef<STexture>` id; `STexture`'s layout is not pinned, and game code must not dereference one
  (`TryGet` compiles, nothing vouches for what it reads). Game asset types: "Loading at run time (M6)".
- **Reload** (decision 33; amendments G3, G4). A saved `.gltf` or `.bin` (a declared companion's change reaches its
  loaded owners through the dev catalog) translates once and reloads only what changed: the reload cutoff drops a
  loaded slot's reload when its rebuilt values equal, by raw hash and size, the ones its payload was decoded from (dev
  hosts, stored values, `SwapPayload` types, the same hard closure and resolutions, no module barrier since, and its
  pool saying its copy is current: `IAssetType::Finalize`'s contract in `AssetType.h`). So a material edited in the
  `.gltf` reloads that material alone, and a buffer edit the mesh alone. A mesh reload is a replacement: the new
  version is written once its shadow swapped in and published as the old one is released, and the model's entry
  follows the mesh's published `ContentVersion` (its BLAS rebuilt); a save of the same bytes retries a replacement
  whose write failed. A failed rebuild keeps what is published and logs `LOAD001` once per listed slot of the owner's
  loaded closure (Duck's model, mesh and two materials: 4 lines), besides the build service's `BUILD001` per failed
  step. After a module reload the first such edit also swaps the model and its materials once (the barrier moved the
  worker pool's epoch, so the cutoff doubts every payload decoded before it). A known limit (M9a's G4-17; M9b decision
  30): a declared companion that a `Scan.Exclude` rule keeps out of the scan has no file row, since Exclude means "not
  an asset" and the scanner does not descend into an excluded folder, so neither the build service nor the companion
  feed sees its edits and its owner does not reload while the host runs (M9a's review: a restart picks the edit up,
  as the build service stats a Translate step's companions itself). The cook still lists such a companion, when it is a
  file, with its converted owner in `Metadata/CookedSources.txt`, so a package leaves it out as it does every model
  source ("Cooking and packages (M6)"). Nothing warns when a declared companion resolves under `Scan.Exclude`.
- **Headless** (decision 37): `Development-Headless` and `Release-Headless` install no geometry pool; a mesh finalizes
  CPU-only and models load. A `Win64-Headless` cook writes its meshes without `RtVertices`.
- **Host lines** (decision 44): the builds line's `translated` and `imports`, the idle line's `model` and `mesh`, the
  exit geometry line ("Loading at run time (M6)", stable log lines; `imports 0` in every packaged run), and the module
  reload line's counters ("Module reload with data").
- **Known limits**: a small mesh takes three 64 KiB ranges (one per buffer) until M13's mesh-stream sub-allocation (M9b
  decision 28); a mesh's streams, the RT one included, stay CPU-resident beside their GPU copy until M12's file-source
  writes (M9b decision 26); same-tick publication and its wait in interactive mode (asynchronous publication was
  declined, M9b decision 27); Release still links Assimp until M12's link check (registered in dev only, never called
  by a Release runtime path); and since M9b's read-only extraction a portal added after `BuildWorld` (by gameplay or an
  editor edit) has no quad until the next `BuildWorld` (nothing in the editor adds one yet), an ECS
  `Comp_Portal` has none (both affect only the debug visualization), and `STransform`'s mutable matrix scratch, which
  reads write, is outside the extraction digest (a limit for any later extraction off the main thread). M9b's other
  limits: "Geometry behaviour (M9b)".
- **Tests and benchmarks.** `ModelKernelTest`, `ModelKernelGoldenTest`, `GltfLabelsTest`, `GltfImporterTest`'s label,
  build and edge cases, `GltfTranslateTest`, `GltfTranslateDirectTest`, `BuildServiceTranslateTest`, `MeshBuilderTest`,
  `MeshBuilderGoldenTest`, `ModelBuilderTest`, `MaterialFromModelTest`, `MaterialFromModelGoldenTest`, `AssetSpanTest`,
  `MeshTypesTest`, `ModelIntermediateTest`, `MeshTypeTest`, `ModelTypeTest`, `ModelClosure`, `StreamableSelfImport`,
  `AssetRegistry`'s and `RulesEngine`'s importer-upgrade cases, `RegistryCatalog`'s former-GUID case,
  `StreamableTransient`, `TransientMeshGoldenTest`, `GpuRangeAllocatorTest`, `GpuPlacementWarpTest`, `GpuGeometryPoolTest`
  (over `Core-Test/Graphics/FakeGeometryDevice.h`, no GPU), `GpuGeometryPoolWarpTest`, the hardware `GpuPlacementGpuTest`
  and `GpuGeometryPoolGpuTest` (`FRT_GPU_TESTS=1`), `GpuSceneKeyTest`, `ModelLoadTest` (`ModelFacadeTest` until M10), `WorldClone`,
  `GameAssetTypeTest`,
  `CompanionReload`, `StreamableReloadCutoff`, `WatchedReloadTest`'s model cases, `CookModelTest`, `CookModelVerbTest`,
  `MigrateModels`. `MeshStreamingBenchmarkTest` (Release-capable, over loose cooked chunks and the fake device; in the
  nightly, new figures at M9a): `SixtyFourCookedMeshesFinalizeThroughThePool` (`FinalizeUsPerMesh`, `IssueUsPerMesh`,
  `DeviceUsPerMesh`), `OneLargeCookedMeshFinalizesWithoutACopy` (`FinalizeUsLargeMesh`, 192k vertices) and
  `IdlePumpWithTwoHundredResidentMeshes` (`IdlePumpUs`), the Finalize figures reported against design §8.5's 0.2 ms
  per mesh (a design target, failing nothing). Decision 59's guards, from runs on the merged tip (10 alone, 3
  whole-suite runs per build), in Development and Release: `FinalizeUsPerMesh` 2 us, `IssueUsPerMesh` 4 us,
  `FinalizeUsLargeMesh` 12 us, `IdlePumpUs` 3 us; `DeviceUsPerMesh` (the fake device's cost) is reported only.
  `ModelBuildBenchmarkTest.TranslatesAndBuildsAMeshOfTwoHundredThousandVerticesAtAFixedRate` (dev builds) guards
  `TranslateMsPerMVertex` (1500 ms) and `MeshBuildMsPerMVertex` (300 ms) in Development, confirmed by the merge's runs.

## Geometry behaviour (M9b)

M9b changes how geometry behaves at run time, not what an asset is (design §8.5, §8.7, §8.14, §16.2; M9b decisions
1-45). No builder row, cooked format, schema, golden, cook or package changed (decision 32; "First start after M9b"),
the game module ABI stays 10 (decision 31: `ExtractRenderScene`, `SGpuResidencyDesc` and `EvictionOrder.h` are
host-side), and one `[Assets]` key is new, `BlasBuildsPerFrame` ("Loading at run time (M6)"). It came as five changes,
each merged and compared on its own: C1 portal quads at `BuildWorld` and read-only extraction, C2 transient
deduplication, C3 the geometry LRU and the cross-pool rule, C4 shared BLAS records and the one BLAS queue, C5 the BLAS
count and inactive TLAS instances. Every comparison (raster byte for byte in Debug and Development from an empty and
three warm DDCs, the lit capture, path tracing between IEEE-strict builds in both orders, a motion run, GPU-based
validation for C4 and C5, and the capture-frame, scene-statistics, idle, exit and module-reload lines) found every judged
image identical at the defaults (plain path tracing, which the driver varies from run to run, is reported only); only the
counts below moved, each as derived. C5 at `BlasBuildsPerFrame=1`, judged against converged
references, was accepted with the limit under "Known limits".

- **Kept buffers** (decisions 4, 6, 8; `Graphics/Render/Scene/GpuGeometryPool.h`). A mesh's buffers stay when its last
  GPU use goes: `RemoveGpuUse` releases nothing, and the published version stays published and charged ("kept"),
  stamped with the pool's tick at that call (its kept tick). A version still being written when its last use goes is
  kept once it publishes, with that tick; one waiting in the write queue is taken out of it. A new use of a kept mesh
  re-uses its buffers with no write. Its model's BLAS is built again, because a kept version holds no BLAS: the GPU scene
  releases a model's BLAS before dropping its mesh use, both when the model goes undrawn and when the model's mesh
  changes. A replacement admitted over a kept version releases it at once (decision 8); one admitted while the mesh is
  in use leaves the published version drawn until it is written, so should the last use go first, that version is kept
  until a use writes the replacement. `Remove` (the mesh unloaded) and the detach release everything, as before.
- **The LRU and the one eviction order** (decision 5; `Assets/Runtime/EvictionOrder.h`). The pool's LRU releases kept
  buffers only under pressure: in `TickCpu` while the pool is over its budget, and in `Trim` until the bytes asked are
  freed, a whole kept version at a time, so it may free more (a Shutdown trim releases every kept version). It goes
  least recently used first, by the one comparator `assets::EvictsBefore`: load priority (Background for a kept copy),
  last used (its kept tick), cost (its charge), the owner's id, then its slot's index and generation, each ascending, so
  the order is a function of frames and data only. The manager's walk over Cached slots sorts through it too, nothing
  else orders evictions, and `assets::IsOverBudget` (resident bytes above the budget) is the one over-budget test. An
  LRU release drops the charge at once and hands the buffers to the device at the next GPU tick, which destroys them
  behind the frame's fence. It leaves the mesh's slot as it was, with its CPU streams, from which the next use writes
  them again: Ready while something holds the mesh, or Cached (a kept mesh whose model went Cached: the GPU scene's use
  is by handle, not a ref), which the manager's walks may then evict. Over budget with nothing kept costs one comparison
  more, never a sort.
- **One pressure sequence** (decision 5). The pool's LRU first (`TickCpu`, among Pump step 8's pool ticks), then the
  manager's walk over the pool's Cached mesh slots (`EvictCachedOf`: a mesh's unload frees its buffers and BLAS records
  with its CPU charge); `Trim` through `CEngineAccess::TrimPool` (dev) runs the same order, the pool's `Trim` first, then
  the walk for the rest.
- **The pressure override** (decision 7). While the geometry pool is over its budget, the GPU scene drops a model's BLAS
  and mesh use as soon as the model goes undrawn for one Update (an entry this Update did not draw goes at once, one it
  drew never) instead of after 600 (`CGpuScene::ReleaseUndrawnModels`). The budget is read at the end of `Update`, after
  that Update's publications.
- **`CpuData`: one figure, and the cross-pool rule** (decisions 9-11; `Assets/Runtime/CpuDataPool.h`). Its resident bytes
  are every slot's CPU charge, whatever the slot's pool, a mesh's decoded streams and a texture's CPU part included, and
  its soft cache is every Cached slot's charge: that one figure is what its budget, its walk and admission judge. Over
  its budget it holds Background and Normal requests of any type, but for one whose assets are all Ready or already
  loading, as every pool does; High and Critical pass, with its one overrun line each. Its walk (for its budget and
  `Trim`; the high-water trim keeps to its own slots, whose eviction lowers the TLSF count) evicts, in the one order,
  its own Cached slots and other pools' Cached slots that keep heap bytes (`HeapBytes > 0`: meshes, whose decode output
  keeps their streams), and counts the CPU bytes it frees, so a mesh's GPU bytes never end it early. A texture keeps no
  heap bytes and is never evicted for `CpuData`, and a GPU pool's walk still takes only its own slots.
- **G4-2** (decision 13). When a slot is freed, each Cached owner whose payload named it is marked (one bit beside its
  state in the slot table, `CSlotTable::SetDependencyGone`, read with the state in one load): it answers `IsReady` false
  and `TryGet` and `FindResident` empty until a request revives it (a new Finalize, `ContentVersion` + 1, the mark
  cleared, as any change of state and a free clear it). One level only ("Known limits").
- **Shared BLAS records** (decision 15). A model's BLAS is a record of the pool, keyed by its mesh, the mesh's published
  version and the per-section opacity under the model's materials. The opacity signature (a hash of those flags) finds the
  record and the flags confirm it, so the models that draw one mesh with equal opacity share one BLAS: Demo's `Sphere`
  and `Light 1` have one. A record is built once, its compaction tried once, at the first Update from its build frame +
  3 on (the compacted copy kept only when it is smaller), and committed (the exit line's `blas` MiB, in no slot's
  charge), with the pre-M9a flags (`PreferFastTrace | AllowCompaction`). It goes with its last model or with its mesh
  (`Remove`). Its last model goes when an entry undrawn for 600 Updates (one Update under geometry budget pressure)
  releases its BLAS and then its use, or when the model's key changes (another mesh, a reload's new version, other
  opacity), which lets the record go at once. The renderer's settings' Scene section ("BLAS <x> MB (<n> compacted)",
  `SSceneStats::BlasCompacted`) counts the pool's live records past that try (`CountCompactedBlases`, whether or not it
  shrank them; Demo 9), not the models that name them; the exit line's `compacted` counts the tries that shrank a record
  (Demo 9 too).
- **The one BLAS queue and `BlasBuildsPerFrame`** (decisions 16, 18). `EnsureModel` only asks: `EnsureBlas` finds the
  model's record, or appends a new one to the pool's first-in-first-out queue, and never builds. Right after its loop the
  GPU scene's `Update` serves the queue (`ServeBlasQueue`, the one place a BLAS is built, in first-ask order, which is
  instance order), then reads each drawn model's BLAS from the pool (`FindBlas`), so a BLAS built in an Update is in that
  Update's TLAS. `ServeBlasQueue` builds at most `[Assets] BlasBuildsPerFrame` records an Update (16 by default; 0
  unlimited) from the queue's head; what is left goes first the next Update. Every build tried counts, a failed one too;
  a compaction does not, nor does a record dropped unbuilt. A record still queued when its mesh's version went (removed,
  released by the LRU, replaced) or its last model let it go leaves the queue unbuilt; no BLAS is built over a mesh with
  no GPU use (a kept version never has one: the scene always lets a model's record go before its use), and such a
  record rejoins the queue when it is asked for again once a use is back. A failed build is logged once per record and
  not tried again while the record lives; the record goes with its last model, so a model drawn again after its entry
  was released asks for a new record, which is tried once more. The pool is idle when no write is queued or in
  flight and no record in the queue would be built, so records the count left hold the idle and a scripted capture waits
  for them; a failed build is settled, a pending compaction is not work, and M9a's per-Update count of drawn models
  (G4-6) is gone. The detach drain drops the BLAS queue with the write queue (its records go unbuilt), so the renderer's
  wait for an idle manager ends. The exit line's `deferred` counts the BLASes built after waiting at least one Update (a
  failed build counts in neither `blas built` nor `deferred`). At the default no template defers a build (Demo builds 9
  BLASes, Blank 4, in the Updates that ask for them).
- **Inactive TLAS instances** (decision 17). A model whose mesh is published is drawn in raster from that Update,
  whatever its BLAS. Until its BLAS is built, or when its build failed, its TLAS instance names no BLAS: an inactive
  instance (nvrhi's `AllowEmptyInstances` at the build call only, `CGpuScene::TlasBuildCallFlags`; D3D12
  `AccelerationStructure` 0), which no ray hits and which keeps its index, so `InstanceIndex()` still addresses the
  instance buffer. Meanwhile path tracing sees no surface of the model. Its emissive triangles stay in the light tables,
  which follow the draw list, so next-event estimation may sample an emitter its rays cannot hit yet. A model over a mesh
  with no RT stream (a cook for a target without an RHI) is drawn in raster the same way, never gets a BLAS and
  registers no emitter triangle, as the light tables read an emitter's triangle through the RT vertex buffer it lacks
  (`CGpuScene::BuildGeometryRows`). A failed build logs `[assets] error: the BLAS of <model> over <mesh> could not be
  built (<why>): its model is drawn but not ray traced` (the parenthesis when the device gave a reason; M9a's line said
  the model was not drawn at all). At `-Assets:BlasBuildsPerFrame=1` Demo defers 8 builds and Blank 3, idle comes at
  frame 10 instead of 7 (Blank 5 instead of 2), and Demo's raster capture equals the default one byte for byte: the full
  verify's step `capture Demo raster at BlasBuildsPerFrame=1 (Development)`, which also reads `deferred 8` and
  `blas built` unchanged. That step judges only the end state: a capture waits for idle, which the queue is part of, so
  by the capture frame every BLAS has landed, and a model left out of raster while its BLAS waits would still pass it.
  That the waiting frames draw every model in raster is held by the unit test
  `GpuSceneKeyTest.AModelWhoseBlasWaitsInTheQueueIsDrawnAndItsTlasInstanceNamesNoBlas` (and
  `TheQueueMovesNoTlasInstanceOnlyWhichOfThemNameABlas`), and was judged in decision 43's one-off judged runs by its
  raster frame dumps at frames 1, 2 and the idle frame, byte-equal to the default's. The hardware test
  `GpuGeometryPoolGpuTest.OnTheHardwareAdapterATlasInstanceWithNoBlasIsInactiveKeepsItsIndexAndRaisesNoDebugLayerMessage`
  builds a TLAS with an inactive instance with `BuildTlas`'s own flags under nvrhi's validation layer, the D3D12 debug
  layer and GPU-based validation.
- **The landing restart** (decision 43 item 6). A BLAS built in an Update changes the scene, so it resets the path
  tracer's accumulation like any scene change. A model that was drawn in raster as an inactive TLAS instance (its BLAS
  waiting in the queue, or failed) also restarts the real-time state that gathered light without its surfaces, in the
  Update its TLAS instance first names a BLAS and in path-traced views only (`CGpuScene::HasDeferredBlasLanded`, read by
  `CRenderer::RecordRaytracing`). The denoiser's temporal history and the temporal upscaler's history start over. The
  world-space radiance cache is not cleared: it keeps its cells, and every cell an update path samples in that Update
  restarts its running mean (its resolve blends with a one-frame window). Such a cell's weight drops to that Update's
  sample count, so, like a new cell, it answers no query until its weight is back at the cache's minimum sample weight
  (`MinSampleWeight`, 8 by default). That gate is part of the restart: with it lowered to 4, Demo showed a bright wall
  again right after the landings. The restart is partial: the landing Update's samples can still carry stale light
  through update paths that end on a warm cell, and a cell no update path reaches in that Update keeps its light and goes
  on answering until a path reaches it, after which the light fades over the cache's accumulation window (16 frames by
  default), or until it is evicted after `StaleFrames` (128) frames with no sample. A cleared cache would drop all of
  it, but it left Demo's dark, multiply-bounced corners about 3% darker for tens of frames, with or without a landing.
  The restart follows the model: a model whose BLAS record changed key while it waited restarts them when its new record
  is built, and a record built while its model was not drawn restarts them when the model is drawn again. Models that
  land in consecutive Updates (one an Update at `BlasBuildsPerFrame=1`) restart them in each, so the path-traced image
  stays noisier and darker until the last one has landed. Raster views and auto exposure keep their histories, because
  raster reads no acceleration structure. A model whose BLAS is built in the Update it is first drawn restarts none of
  them, so on the templates at the default 16 nothing restarts, and at `BlasBuildsPerFrame=0` only a model drawn without
  a BLAS for another reason (its build failed, or its mesh has no RT stream) restarts them, once a new version of its
  mesh gets one.
- **The RT stream** (decision 18). Whether a mesh has an RT stream is `SMesh::Flags`' `HasRtStream`
  (`SGeometryStreams::bHasRtStream`, copied into the pool's version at Admit), never its CPU copy: the pool reads the
  flag wherever it asks (serving and the idle test, `EnsureBlas`, the RT buffer's size). The pool sizes the RT buffer
  from the vertex count and writes it from the CPU copy until M12's file-source writes; a mesh with the flag but no CPU
  copy of that size fails at Issue in one line, `LOAD001` (`LOAD003` in Release) `<mesh> (the mesh of <model>, first
  requested at <file>:<line>): its RT stream (<n> bytes) has no CPU copy of its size to be written from (<m> bytes
  resident)`, the parenthesis the referrer chain every geometry failure names (shorter, or none, when the slot table
  knows less); a reload's replacement that fails so adds `; the mesh loaded before stays`, and the version before it
  goes on being drawn ("Known limits").
- **Transient deduplication** (decisions 19-22; `StreamableManager.h`'s `RegisterTransient`). A registration identical
  to one still held - the same derived identity, asset and reflected type, chunk bytes and imports (authored id and
  slot, in order) - gets a new handle to that slot, found through the manager's one transient index (transients stay
  out of the slot table's id map, so no id lookup finds one). Held means a public or in-flight ref, or a private ref
  from a held transient that imports it, followed up a chain of any length. So Demo's `Sphere` and `Light 1` share one
  mesh slot and one set of GPU buffers (two models, their materials differing; one BLAS since C4), and every
  `SMaterial{}` default is one slot (the portal quad's shares the `Sphere`'s). A `Now` registration shares only a Ready
  or Failed slot, as its handle is complete on return: identical to a slot still loading, it registers apart, outside
  the index, with no line. A `Pump` one also shares a slot still loading, pinning it and its imports as they stand
  (nothing starts or restarts). A doomed transient (its holders released, waiting for the next `Pump`) is never shared:
  the new registration takes its identity over, so a world dropped and built again registers its transients anew,
  `Pump` or no `Pump` between. Equal streams with another section table, or a hash collision, register apart, with one
  dev-build line per indexed slot, `[assets] transient identity collision: <generator> <id>: registered apart`; a
  registration that differs only by an import that is itself another slot of its identity registers apart with none.
  A registration under the identity of a slot that a module reload left Unbound never logs a collision (M10): the same
  content brings that slot back and shares it, other content gets its own slot and the identity. The same content
  registered while the reload is loading the slot again ends that load and shares the slot.
  A transient keeps its registration for its life (for `FromMesh`, the mesh's and the model's Header blocks, about 230
  bytes a call for a one-section mesh, and their records' chunk and import lists, about 280 bytes more: one run under
  load); its chunks are handed over and never written again, and its payload never changes. It is never Cached and freed
  at the next `Pump` once nothing holds it, or by `UnloadAll`, which gives its registration back too. On the templates
  (decision 22): Demo's world draws 7 transient models over 6 transient meshes (the idle line's `model 11, mesh 10`; at
  the first idle 9 meshes, 27 buffers and 9 BLASes; a module reload's `transient meshes 6` and `published 15`), and
  Blank's 4 transient meshes are all distinct.
- **Portal quads at `BuildWorld`** (decision 23). `graphics::BuildPortalMeshes(CWorldScene&)` (`WorldExtraction.h`) gives
  every legacy entity with a `Comp_Portal`, enabled or not, and a render model with no model a
  `FromMesh(BuildPortalQuad(Edge1, Edge2, Normal))` model; an entity that has a model keeps it, so a second call makes
  nothing. Both hosts call it inside the "BuildWorld" loading phase, right after the game's `BuildWorld`: the editor's
  `BuildEditWorld`, the Launcher's `buildGame`, and a module reload's world too. Headless hosts build none, as they
  never extract. A play world is a clone and shares the quad's slot. While hidden the quad is no instance: one never
  shown gets no GPU use, and one hidden after it was drawn lets its use go as any undrawn model does.
- **Read-only extraction** (decisions 24, 25). `ExtractRenderScene(const CWorldScene&, const SRenderExtractOptions&,
  CGpuScene&)` reads only. The rule is one function, `graphics::IsLegacyInstance(const CEntity&, const
  SRenderExtractOptions&)`, which extraction reads: a legacy entity is an instance when its model is Ready and, for an
  entity with a portal, the portal is enabled and `bShowPortalMeshes` is set (the Renderer panel's "Show portal meshes"
  checkbox) - its `RenderModel->bVisible` is not read, and a disabled portal's quad is never shown - and, for every other
  entity, its `bVisible` is set. The ECS helpers `ExtractLights`, `ExtractPortals` and `ExtractMeshInstances` take a
  `const CWorld&` and read through `CWorld::View() const`: every component type must be const, a missing pool is an
  empty iteration and no pool is created, and `TView::Exclude` skips a missing pool instead of creating it, with the
  same iteration. Dev builds open `assets::SNoTransientScope("ExtractRenderScene")` around the body, so a `FromMesh`
  there asserts and names the scope on stderr; Release has none of it. With assertions (Debug, Development) a world
  digest is asserted equal before and after extraction, a mismatch named on stderr ("world digest"); it covers the legacy
  entity count, per entity its render model, model handle, `bVisible`, portal and `bEnabled`, the ECS pool count with
  each pool's id, size, and value and structural versions (until game module ABI 11 gave `IComponentPool` its `GetVersion`
  and `GetStructuralVersion`, each pool's last dense entity, and the versions of the four pools extraction reads alone). Its
  dev test seam is
  `graphics::detail::SetExtractionTestHook` (called after the body, before the second digest, inside the scope); tests
  read the instances extraction adds from the scene's frame instances (Core-Test's `CGpuSceneTestAccess::FrameInstances`),
  in every configuration. Both digests cost about 3-4 µs a frame of about 9-11 µs for the whole extraction (Demo,
  Development, on a shared machine).
- **The geometry line** (decision 34). The exit line reads `[assets] geometry: used <c> (cooked <k>, transient <t>),
  published <p>, replaced <r>, released <l> (lru <lr>), kept <kb> MiB, uploaded <u> MiB, wait <w> ms total, <wm> ms max,
  blas built <b> (cooked <bk>, deferred <bd>), compacted <cp>, blas <bb> MiB, imports <im>, heaps <h> (<hb> MiB
  placed)`: `released` counts the buffer sets released, `lru` those the LRU released, `kept` the buffers held published
  at zero uses at exit, and `deferred` the BLASes built after waiting at least one Update. Every older field keeps its
  text and order, and verify reads the line by named groups; their values follow M9b's behaviour (a shared BLAS record
  is built once, and kept buffers count in `released` only when they go). On the templates `lru 0`, `kept 0.0 MiB` and
  `deferred 0` (their geometry is far under its 576 MiB budget); Demo reads `blas built 9`, `compacted 9`, and with one
  module reload `published 15`, `blas built 15` (17 at M9a).
- **The Loaded assets window** (decisions 8, 9, 34): one `CpuData` figure, a mesh slot's `kept since tick <t>`, and the
  geometry pool's kept MiB, queued BLAS records, LRU releases and deferred builds ("The Loaded assets window").
- **The editor smoke's geometry steps** (decision 14; the scratch copy of Demo, on Sponza, its model's slot the same
  throughout). Two lines replace M9a's release after 600 Updates: `[smoke] ok geometry kept: 21.5 MiB kept at zero use
  after 600 Updates, re-used on respawn with 0 uploads, its BLAS rebuilt (...)`, and, after the texture eviction,
  `[smoke] ok geometry budget: 21.5 MiB released by the LRU under a <b> MiB budget, nothing else released,
  re-uploaded on respawn, model handle kept (the pool's charge <c> bytes, its budget <c - 1> bytes; ...)` with
  `[smoke] geometry budget contents: /Project/Models/Sponza/Sponza.gltf vb <h> ib <h> rt <h> sec <h> stats <h>`, its
  mesh read back after the second upload. The budget comes from the pool's dev seam `SetBudgetBytesForTest`, one byte
  below the pool's charge. Verify checks Sponza's MiB (derived from `MeshKernel-Demo.txt`: 22544384 bytes, each stream
  rounded up to 64 KiB), the budget at the charge less one byte, +0 cooked uploads and released +0 on the re-use and +1
  of each after the release, `lru +1`, nothing kept after it, and the readback's hashes against the golden.
- **Known limits**:
  - held mesh CPU bytes count against `CpuDataBudgetMB` (decision 12): if `CpuData` is over its budget with nothing
    evictable (held bytes, meshes in use included), it logs once per crossing `[assets] warning: CpuData is over its
    budget with nothing evictable (<h> MiB held, of which meshes <m> MiB): Background and Normal requests wait; raise
    [Assets] CpuDataBudgetMB`, and every pool's Background and Normal requests (but one whose assets are all Ready or
    already loading) wait while it stays over its budget, until held bytes go or the key is raised; a walk that ends at
    or under the budget arms the line again;
  - G4-2 is one level deep: an owner over a Cached dependency whose own dependency went still answers Ready;
  - the portal and `STransform` limits of extraction are under "Models (M9a)";
  - at a small `BlasBuildsPerFrame` (C5 at 1, judged against converged references): models whose BLAS waits are
    missing from path tracing until it lands, and each landing restarts the path-traced histories, partly in the cache
    as said above, in every landing Update. Judged at 1, Demo's early-motion scene (captured at frame 64) accepts on its
    threshold: its worst 64x64 block, on the dark red tapestry, is 1.83% darker than without the wait, and judged pair by
    pair at the noise band's other three motion shifts 1.66%, 1.98% and 2.17%, the last over the 2% threshold (a mean of
    1.91%), invisible at 1:1. Unpaused at frame 400 about 10 pixels of a sunlit curtain rod (x 1232-1249, y 526-529) still
    differ, carrying almost all of Demo's difference, and agree when paused; their cause is not found. The default (16)
    defers nothing on the templates;
  - a mesh with the RT-stream flag but no CPU copy of that size fails at Issue and is not drawn even in raster (a
    reload's replacement leaves the version before it drawn); unreachable before M12's file-source writes, which no
    engine mesh needs today;
  - a transient type whose Decode copied its chunks rather than adopting them would keep them twice for its slot's
    life, uncharged; Core's types adopt the streams, so only Headers (and the default material's chunk) stay;
  - BLAS bytes stay uncharged (the exit line's `blas` MiB) until M13 subtracts them from the GPU total, the CPU copies
    stay until M12 and the 64 KiB ranges until M13 ("Models (M9a)").
- **Tests and figures.** `WorldExtractionReadOnly` (13 cases, 6 in Release; six see the assert fire in a child process),
  the `WorldView` const-view cases and `SceneExtraction.AConstWorldMissingThePoolsGivesNothingAndCreatesNothing` (C1);
  `TransientDedupeTest` and `StreamableTransient`'s held-rule cases (C2); `EvictionOrder`, `GeometryBudgetPressureTest`
  and `CpuDataCrossPoolTest` (Core-Test's pressure cases use a small `SGpuResidencyDesc` and `Trim`, never the dev
  seam, so they run in Release), `SlotTable`'s bit cases and `GpuGeometryPoolTest`'s kept cases (C3); `BlasQueueTest`,
  `GpuSceneKeyTest`'s inactive-instance, failed-BLAS and no-RT-stream cases and `GpuGeometryPoolTest`'s per-record
  compaction case (C4, C5); `AssetStageTest`'s key case; and on the hardware adapter `GpuGeometryPoolGpuTest`'s LRU
  release and re-placement and its inactive-instance TLAS (the `*GpuTest*` step). Verify's gate list names the new
  suites ("Line endings and verification"). No benchmark or guard is new (decision 37): the one-off figures
  `TransientDedupeTest.DISABLED_RegistrationCost` (the dedupe's µs and kept bytes per `FromMesh`) and
  `MeshStreamingBenchmarkTest.DISABLED_IdlePumpWithTwoHundredResidentMeshesOverTheGeometryBudget` (the idle `Pump`
  with the pool over budget) are run by name.

## DCC sources (M9c)

Since M9c the files artists save in their own applications are assets: a Photoshop `.psd` is `Texture.Psd`'s, a Krita
`.kra` or OpenRaster `.ora` is `Texture.Krita`'s, both `frt.Texture` records, and a Blender `.blend` is
`Model.Blender`'s, an `frt.Model` record exported by Blender itself, run headless through the engine's tool bridge, and
then translated by the glTF code `Model.Gltf` uses. Membership never depends on a tool (decision 36): every one of these
files is claimed and registered on every machine, and a `.blend` where Blender is missing is `ImporterUnavailable` with
`IMP010`, registered, explained, never built and never dropped. `ImporterUnavailable`'s other meaning, a row with no
implementation in this build, is kept for future rows; no Core row has it since M9c. Release runs no importer and starts
no tool (no Release host uses the tool registry); the importers, the readers and the tool code still compile into every
configuration, as every importer does (M12's link check is to keep them out of Release).

### Photoshop and Krita files

- **The records.** Both importers take `frt.TextureSettings` and make the Texture importer's record, through one helper
  (`Importers/TextureImport.h`, whose `GetImageInfo` is the engine's one PNG-header reader): every `Texture/*` preset,
  `For: Texture` setting and meta texture setting applies alike, `Rock_n.psd` matches `*_n.*`, and the tags are Width,
  Height, Channels and HasAlpha, plus the `variant:<Space>` sub-assets ("Textures (M8)").
- **PSD, Analyze** (`Importers/PsdImporter.cpp`): it reads the header sections field by field in bounded ranges (the
  file's first 64 KiB, then 4 KiB at each field past the range in hand, at most 16 MiB of reads in all): the image
  resources are walked block header by block header, so a resource of any size (a thumbnail, an ICC profile, Photoshop's
  XMP) is passed over unread, and no read is made for anything past the composite's compression field (the ranges it
  reads may still hold some pixels). It decodes nothing. It stats the file before its first read and after its last: a
  file that changed between them (a save still writing it), or a read shorter than its size, is "changing" and is read
  again once the watcher settles. Channels is the colour channels, plus one when the composite carries merged
  transparency; HasAlpha is true only then.
- **PSD, the build.** The Texture builder decodes the composite with the engine's own reader (`Builders/PsdKernel.h`,
  `DecodePsdComposite`): version 1; RGB or Grayscale (expanded to RGB); 8 or 16 bits per channel (16 to 8 by `>> 8`);
  raw or PackBits RLE. The channel after the colours (an RGB composite's fourth, a Grayscale one's second) is
  transparency only when the layer count is negative (the layer info's, or an `Lr16`/`Lr32` block's), and is then
  un-matted against white exactly as stb_image does; otherwise alpha is 255 and further channels are ignored.
  stb_image's PSD path is compiled out (`STBI_NO_PSD`, `TextureKernel.cpp`) because it
  refuses Grayscale, decodes 16-bit RLE wrongly and always takes a fourth channel as transparency, which in a PSD is
  often a saved selection (decision 9): one decoder per format, and bytes starting with `8BPS` go to `PsdKernel`
  whatever the file's extension; the Texture importer analyzes them as `Texture.Psd` does, so a `.psd` pinned to
  `Texture` by a rule or a meta still imports. An 8-bit RGB or RGBA composite decodes to stb's bytes (`PsdKernelTest`
  compares them with stb's own PSD path, compiled into the test alone).
- **PSD, `IMP011`**, the same text from Analyze and the build (`CheckPsdSupported`): `hasRealMergedData` 0 in resource
  `0x0421`, or a compression other than raw and RLE: "re-save with Maximize Compatibility"; Bitmap, Indexed, CMYK,
  Multichannel, Duotone or Lab: "convert to RGB"; another depth, 32-bit float included: "convert to 8 or 16 bits per
  channel"; version 2 in a `.psd`: "large document format: save as PSD". A missing `0x0421` means a real composite
  (Photoshop always writes it; GIMP and Krita often do not). `.psb` stays unclaimed. A PSD truncated or damaged in its
  header sections, or an RGB or Grayscale header with fewer channels than its colours, is `AnalyzeFailed`, naming the
  offset or the count; so is a layer section whose global mask info or a tagged block before the layer count passes the
  section's end. Analyze looks at no pixel data, so a composite cut short passes it, and the build fails it in any
  channel the header counts, the ones it does not use included.
- **Krita and OpenRaster** (`Importers/KritaImporter.cpp`): the file is a zip archive whose root `mergedimage.png` is
  the image. Analyze reads the archive's tail, the optional `mimetype` and the merged PNG's first 64 KiB: stored, or a
  bounded inflate into 64 KiB + 65535 bytes from at most 256 KiB of the entry's data, whatever its blocks. It reads the
  entry whole (CRC checked, under the 1 GiB cap) only when the prefix decides nothing: a PNG or JPEG whose header facts
  lie past it (a paletted PNG's `PLTE` or `tRNS` after large chunks, a JPEG's frame header after large segments), or
  a stream that fails or ends within those 256 KiB before its first 64 KiB. A central directory, or a ZIP64 end record,
  that starts before the first tail read is read from a longer tail (twice at most; at most 64 MiB of directory). Every
  range goes through one helper that stats the file before and after: a fault while the file changed is "changing" (read
  again once the watcher settles); with a stable stat it is "the archive is damaged: ..." (`AnalyzeFailed`), and the
  record recovers at the next save.
- **Krita, `IMP011` and damage.** A well-formed archive without a root `mergedimage.png` is `IMP011` (13 of the 32
  templates Krita 5.3.5 ships have none). Two root merged images make a damaged archive, as does a central directory
  holding records its end record does not count (which could hide a second one), an empty merged image, and a stored
  merged image whose two sizes differ. A `mimetype` other than Krita's or OpenRaster's, one over 256 bytes, or one FRT
  cannot read (encrypted, another method), is a warning; a damaged one makes a damaged archive.
- **Krita, the build.** The record has a Translate step, `Translate:Texture.Krita`, which extracts the PNG, checks its
  CRC-32 and writes it as the record's translated image `Image`. Entries over 1 GiB, or with 2 GiB or more of compressed
  data, are refused before any allocation, and so is a deflated entry claiming more than 1032 bytes per byte of its data
  and one byte's worth more (deflate's limit, `(compressed + 1) x 1032`); encrypted entries and methods other than stored and deflated are refused. These refusals come from
  the directory alone, so Analyze makes them too, through the same check (`CheckZipEntryExtractable`), whether it reads
  the bounded prefix or the whole entry: an entry past the cap is `AnalyzeFailed` with `the archive's mergedimage.png is
  too large to extract: ... FRT extracts at most 1024 MiB`, and one claiming more than deflate allows, or a stored one
  whose two sizes differ, is `the archive is damaged: ...`. A merged image at the cap whose deflate data passes 1 GiB
  (an incompressible image in stored blocks) is read and extracted. The record's Texture steps decode the PNG with the
  record's settings, so a save that keeps the PNG's bytes (a selection, a guide, a layer rename) rebuilds no texture;
  whether Krita writes identical PNG bytes for identical pixels is Krita's behaviour, not checked.
- **The zip reader is Core's own** (`Assets/Pipeline/ZipRead.h`; pure, span-based, no I/O of its own): its inflate is
  stb_image's zlib decoder, its CRC `Hash/Crc32.h`, ZIP64 included. No third-party zip library: the design's miniz (I28)
  was replaced by this reader at the user's word (2026-12-15, decision 5).
- **The Texture builder's input** (decision 11): the source when the record has no Translate step; otherwise its
  translated image, read through `ReadTranslatedImage` (`Builders/TranslatedImage.h`: `'FRIM'`, a version byte (1), a
  colour-space byte, two zero bytes, then the image's bytes as stored): `Image` for the record's image and its variants,
  `Image:<label>` for an `image:` sub-asset (embedded images, below). An image whose header says `FromSettings`
  (Krita's) builds with the record's settings; one that names its space (an embedded image's) builds with the Texture
  defaults in that space. The step's label is the suffix of the sub-asset's mount path whose id is the sub-asset's. A
  file name and a label may both hold `#`: an unnamed glTF image is `image:#0`, and a name's second use is
  `image:Albedo#2`, including the PNG Blender's exporter writes for a WebP. A sub-asset renamed with `SubAssets.Renamed`
  keeps its old id; its label is then the first suffix that starts with `image:` (a mount path's file holds no `:`), so
  it reads its current label's `Image:<label>`, even one holding `#image:` of its own, unless a suffix of its label has
  that old id: a label ending in `#` and the old label (`image:Detail` renamed to `image:Panel#image:Detail`) reads the
  old label's `Image:Detail`, which the export no longer writes, and its build fails (a corner the cross-piece fix
  left). A material asks for its image, and a model for its material, by the id that the registry gives the part with
  that label now (`IBuildContext::GetSubAssetId`), so names may move on in a chain (`"image:X": "image:Old"` and
  `"image:Y": "image:X"`) or change places.
- **Builder rows.** `Texture` has a new GUID and four more globs (`PsdKernel.*`, `TranslatedImage.h` and
  `CookedContainer.*` with piece X, M8's carried rule, and `Assets/AssetId.cpp` with the cross-piece fix XF2, for the
  label's id), and the new row `Translate:Texture.Krita` globs `KritaTranslate.*`, `ZipRead.*`, `Hash/Crc32.*`,
  `TranslatedImage.h` and `stb_image.h` ("Builder versions and the source guard"). The cross-piece fixes gave
  `Texture`, `Translate:Texture.Krita` and `Translate:Model.Blender` new GUIDs once more.

### The Blender bridge (`Assets/Tools/`)

- **Finding Blender** (decision 15). `[Tools] BlenderExe=<path>` in `Local/UserSettings.ini` (or `-Tools:BlenderExe=` on
  a command line) chooses it and is used as given: if it names no file, Blender is unavailable (`IMP010`, "Blender not
  found at <path> ([Tools] BlenderExe)"), with no fallback, which is how a machine with Blender tests the missing case.
  Without the setting the engine looks in exactly two kinds of place, `Blender Foundation\Blender *\blender.exe`
  under each Program Files folder (`%ProgramFiles%`, then `%ProgramFiles(x86)%` when it is another folder:
  `platform::GetProgramFilesDirs`) and `steamapps\common\Blender\blender.exe` in every Steam library
  (`libraryfolders.vdf` under the Steam folder), and takes the highest file version, Program Files before Steam on a tie
  (`Assets/Tools/ToolLocate.h`). The search never looks at PATH or the `.blend` file association, and never takes
  `blender-launcher.exe` (the setting may name any file). Blender older than 4.2 is unavailable
  ("Blender <v> is older than 4.2 (<path>)"); an executable without a version resource is judged by the version its
  `hello` says, and an older one fails to start. Nothing found: "Blender not found: set `[Tools] BlenderExe=` in
  `Local/UserSettings.ini`". Locating stats and reads small files, never starts Blender (`CExternalTools::GetStatus`,
  any thread; the first call locates).
- **The identity and its cache** (decision 16). Each process says its version first; `"<version> <build> io_scene_gltf2
  <exporter version>"` (`5.3.1 6dba84d904e6 io_scene_gltf2 5.3.43` on this machine at M9c's gates; the key's `Version`,
  the cook report's `toolVersion` and, after the tool's name, the verdict line hold this string) is Blender's
  identity (`<build>`: the build hash's first 12 characters). `<DDC>/ToolIdentity.cache`, a text file beside
  `ToolVerdicts.txt`, remembers the last version each executable said, keyed by the tool's name, the executable's path,
  size and write time, and its glTF exporter's size and write time
  (`<major>.<minor>/scripts/addons_core/io_scene_gltf2/__init__.py` beside the executable, when its version resource
  gives the version), for the last 32 executables, so a host keys a step without starting Blender; a Steam update misses
  and starts Blender once to ask again. Deleting the file only costs that one start.
- **The processes** (decisions 14, 17, 19). A host runs Blender through one bridge (`CToolBridge`): at most `[Tools]
  BlenderProcesses` processes (1 by default, read by AssetTool only; the editor and every game dev host run one), each
  started as `blender --background --factory-startup --disable-autoexec --offline-mode --python-use-system-env
  --python-exit-code 1 --python Tools/Blender/frt_export.py -- --pipe <pipe>` through `platform::SpawnToolProcess`, in a
  kill-on-close job ("Platform layer"). Each gets the host's environment without `BLENDER_*`, `OCIO*`, `PYTHON*` and
  `TMPDIR` (Blender's folders, the colour configuration and Python's own settings never come from the host), plus
  `PYTHONHASHSEED=0`, `PYTHONNOUSERSITE=1` and its own user-resources (`BLENDER_USER_RESOURCES`) and temporary folders:
  the user's preferences and add-ons are never loaded. A process serves one request at a time and stays open between
  them; tool steps are admitted by the scheduler's per-tool queue, at most as many at once as the bridge runs processes
  (`SToolStatus::ProcessLimit`), in priority order, and an admitted one runs at High on the pool while other steps run
  beside it ("Tool steps in the build service and their keys").
- **Where its files go.** Its folders live under the DDC: `Tmp/Tools/<host pid>-<start, hex>/p<n>/`, with `temp/` and
  `user/` per process and `export/<n>/` per request. A request's folder is deleted when the request ends, a process's
  when the process ends; what a crashed host leaves is collected by `assets ddc gc`, which never enters a live host's
  directory ("Derived-data cache").
- **The protocol** (decision 20; `Assets/Tools/ToolProtocol.h`): frames of a little-endian `uint32` length and that many
  bytes of UTF-8 JSON over a duplex pipe the host makes (`platform::CreateToolPipe`), one object per frame, at most 64
  MiB. Four messages: `hello` (tool to host, once: the version string, the build, the exporter's version, Python's hash
  randomization and `missing_arguments`), `export` (host to tool: the request's id, the source, a fresh output folder
  and the settings by name), `exported` (the files written, the inputs with their stats, the pass-through images and the
  warnings) and `failed`. The script writes a marker line after each request's output, so the step's log holds that
  request's lines and no other's; the bridge keeps the last 2000 lines of each stream and a reply waits at most 2 s for
  its marker, so a log can lack lines. `BridgeVersion` (a GUID in `Assets/Tools/BlenderTool.cpp`) covers the command
  line, the environment rules and the export message; it is bumped with any change of them (`Tools/Blender/README.md`).
- **`Tools/Blender/frt_export.py`** (decision 21). Per request: `bpy.ops.wm.open_mainfile(load_ui=False,
  use_scripts=False)`, then the glTF exporter with `export_format='GLTF_SEPARATE'`, `use_active_scene=True` (the file's
  active scene, or `Scene`'s through a context override), `collection` from `Collection` (empty: the whole scene),
  `export_apply` from `ApplyModifiers`, `use_visible = not IncludeHidden`, `export_animations=False` (skins and morph
  targets keep the exporter's defaults), `export_yup=True`, `export_extras=False`, `will_save_settings=False`,
  `export_image_format='AUTO'`, `export_materials='EXPORT'`, `export_keep_originals=False` (with it on, Blender 5.3
  drops missing, packed-only and other-drive images and turns channel packing off) and
  `export_compressed_images_fallback=True` (`export_image_webp_fallback` in older exporters, as 5.1's API reference
  names it, which no run here tried; either spelling counts), so a WebP base
  colour builds from the PNG the exporter writes of it. A KTX2 image in a `.blend` has no pixels in Blender 5.3; the
  exporter writes a packed `.ktx2` as it is. The script never saves or unpacks anything, writes no bytecode, and after
  each reply loads an empty factory file and empties Blender's memory cache, which otherwise keeps what geometry-nodes
  Import nodes read across files, keyed by the file's time in whole seconds; so no user file's data stays in the idle
  process. A `hello` whose `missing_arguments` is not empty (an exporter that lacks one of those arguments, the fallback
  under both its spellings included) is a start failure: such a Blender is unavailable (`IMP010`, "... could not start:
  this Blender's glTF exporter lacks ...").
- **What the export reports.** Its inputs come from typed data, not `bpy.utils.blend_paths` (which reports copy-buffer
  weak references): linked libraries (indirect ones too; packed libraries are no inputs), unpacked `FILE`,
  `SEQUENCE` and `TILED` images (UDIM tiles, and a sequence's frames on disk), unpacked fonts, sounds and volumes with a
  file, cache files, the files in each Geometry Nodes bake folder, fluid cache folder and disk point cache folder on
  disk, and the files geometry-nodes Import nodes read (every `GeometryNodeImport*` node: OBJ, PLY, STL, CSV, Text, VDB
  and the rest; in every geometry node group, used or not, a node whose `Path` is a text that is not linked and not
  empty, resolved against the group's own file); a library's path is taken as Blender rewrote it when it loaded the file (relative to the opened
  file, an indirect library's too), any other path is resolved against the file its datablock comes from, a missing file
  a datablock names is included (`exists: false`; a sequence's named frame too, while its other frames and a folder's
  files are only the ones it holds), and the
  libraries are statted right after `open_mainfile` has read them (a known limit below), every other input right before
  the exporter runs. Blender evaluates the modifiers when it opens the file, before the script stats their files, so in
  a file with an Import node the script empties Blender's memory cache after the stats and has the export evaluate the
  geometry-nodes objects again: each imported file is read after its stat. A kind it cannot enumerate is a warning ("not
  tracked as an input: ..."), and so is an Import node whose `Path` is computed (linked), or that has no `Path` socket
  holding a text (`not tracked as an input: geometry-nodes import node <group>/<node>`), each scripted driver left off (`--disable-autoexec`), each image a
  material uses that the export lacks, a file saved by a newer Blender than this one, and each written image that is
  neither PNG nor JPEG, naming its image datablocks: `image '<datablock>' is written as <WebP|KTX2> (<file>), which the
  engine does not read: convert it to PNG or JPEG`; a WebP's adds `(its texture is the PNG the exporter wrote of it,
  <png>)`, a KTX2's no such note (the engine follows its `KHR_texture_basisu` image).
- **The written images' names.** The export names each image file inside the request's own folder. The exporter names a
  file after its source file's stem or its image datablocks' names; the script, through the exporter's
  `ImageData.set_adjusted_name` while the export runs, keeps those names but for two things Windows cannot take: a
  character no Windows file name holds (`/`, `\`, `:`, `*`, `?`, `"`, `<`, `>`, `|`, control characters) becomes `_`,
  so a datablock named `../x` writes `.._x.png` in the folder, and a reserved device name (`CON`, `COM1`, ...) gets a
  `_` first; and a name taken but for case counts as taken, so the PNG the exporter writes of `wood.webp` is
  `wood-1.png` beside `Wood.png`, never the same file. An exporter without that method keeps its own names, and a check
  after the export fails the request when the `.gltf` names an image with a `/`, `\` or `:` in it (a file outside the
  folder, for all the script knows) or names two images by spellings that differ only in case (one file on Windows).
- **Pass-through images.** A written image that is a byte-equal copy of the existing, unpacked `FILE` image it was
  written from (by the exporter's naming; an ambiguous match is none) is reported as passed through: the model uses that
  file's own texture record (below). Not so when that file also feeds an image the export wrote anew (one the exporter
  composed from it, alone or with other images such as a separate alpha image, a UDIM image's tile, or the PNG it writes
  for a WebP), as the exporter's own record says (a user extension's `gather_image_hook`, registered for the export's
  duration): then it is an input of the export, and its copy is an embedded image of the model. When the exporter
  records the image, a pass-through's source is a file that record names for it, never a file that merely holds its
  bytes. An image the exporter does not record (one that never calls the hook) is judged by names: its source is a file
  of its datablock's name or of its file name's stem that holds its bytes (among several, the one a material's image
  node uses; still ambiguous, none), and a file whose stem or datablock name is in a written image's name counts as
  composed into it (a false match costs a pass-through, never an input). Files are compared by identity (volume and
  file index), so an 8.3 alias or a link of a file counts as the file.
- **When it stops** (decision 18). A process idle for `[Tools] ToolIdleExitSec` (300 s) is closed (its pipe; Blender
  exits on EOF) and has 10 s to exit before it is killed; Blender never decides to exit by itself. A request unanswered
  for `[Tools] ToolTimeoutSec` (600 s) is killed and fails without a retry (a hang is likely the file's); the next
  request starts a fresh process. Both settings take 1 to 4294967 seconds: 0 (which would mean at once, not never) or a
  larger value is refused with a warning, `[Tools] <setting>=<value> is refused (it must be 1 to 4294967 seconds); the
  default <n> s is used`, and the default is used (`ValidateToolTimeSettings`, which every dev host calls where it reads
  `[Tools]`).
- **How long a tool step holds its worker.** Each export the bridge sends is killed `ToolTimeoutSec` after it was sent:
  the wait for the reply starts once the request is written, and the write itself has no deadline of its own (it ends
  when Blender reads the request, when the process dies, or when a hard cancel closes the pipe). A process start (up to
  60 s to connect and 60 s for the `hello`, a failed start retried once), the determinism check's warm-up export, a
  crash's retry in a fresh process and the 10 s exit waits of the processes it ends all add to that, so one run can
  hold its worker several times `ToolTimeoutSec`. A hard cancel (`AbortRunning`: `Quiesce`'s window, the module
  barriers, exit) ends it at once (below).
- **A process its kill cannot end** (stuck in the kernel: the platform's kill gives up after 30 s) is left running with
  the error `Blender: its process <pid> did not end when it was killed (stuck in the system); it is left running and the
  bridge goes on without it`. The worker, the idle thread or `Shutdown` that was ending it does not wait for it: the
  process's lines and crash reports are read as for any process, its exit watcher, which waits in one-second slices,
  stops (so joining it takes a second at most), and its directory's removal is tried. Its kill-on-close job ends it when
  the host exits.
- **Crashes.** If Blender ends during an export, the export is tried once more in a fresh process; a second crash fails
  the step with both processes' last 50 output lines and Blender's crash reports (`<file>.crash.txt`, their first
  lines). Killing Blender once mid-export therefore loses nothing. A process found dead before the request was written
  to it (killed while idle) is replaced without counting a crash; when its replacement is found dead too, the request
  fails, never as a crash (so the step is not refused for the session). A process that ends after a determinism check's
  warm-up, before its request is sent to it again, is the request's crash: retried once in a fresh process.
- **When it cannot start.** A start fails when the process does not connect to its pipe within 60 s, says no `hello`
  within 60 s more, breaks the protocol, ends before a valid `hello`, or says a `hello` the bridge refuses (its exporter
  lacks an argument the export passes, it names no Blender version, build or exporter, a Blender older than 4.2, or
  Python's hash randomization on); and before any process runs, when its directories or its pipe cannot be made, the
  script cannot be read or the process cannot be spawned, and when its exit watcher thread cannot be made. A process
  whose start failed is killed at once if it is still running, and the kill counted, except one that ends on its own:
  one whose `hello` was refused, which exits on its pipe's EOF, and one whose pipe closed before its `hello`
  (`frt_export.py` failed before it, and Blender is running its exit). Those get the 10 s exit wait and are killed, the
  kill counted, only if still running past it. A start that an `AbortRunning` meets is not killed by the start itself:
  the abort kills its process once the start has published it, and the start's clean-up kills one the abort came
  before. A failed start is tried
  once more; if Blender fails to start twice in a row, it is unavailable for the host's session (`IMP010`, "Blender at
  <exe> could not start: ...", with its last lines) until the next host start or a `Reconfigure`; the step that met it
  fails `IMP010`, never as a crash, and queued requests fail fast with `IMP010`. A tool that is available but could not
  say its identity (no DDC root, or its start was aborted) gives "IMP010: Blender could not report its identity (its
  process did not start; the log says why)".
- **Soft and hard cancels.** A queued tool step that is cancelled never reaches Blender. A request already sent survives
  a soft cancel (a superseded or unneeded step): it finishes, and a success commits (a failure is dropped, as any
  cancelled step's result is). A hard cancel (`CExternalTools::AbortRunning`) kills every process serving a request,
  with no retry, and makes every blocked run return at once: `CBuildService::Quiesce` after its 60 s window, the module
  barrier before the pool's drain, and `Shutdown`. A module barrier holds the build service's tool requests from its
  Gate until it ends: a request in flight is aborted at the Gate, and a tool step a worker starts during the barrier
  sends nothing and runs again after it. The barrier's abort, and `Quiesce`'s at exit, repeat until no request is in
  flight, so one that reaches the tool late is aborted too; an error names any still running 5 s on. An aborted run
  commits nothing but its journal `E` line and is asked for again by whatever still needs it (a pending record's export
  by the host's resolver at its next tick), so no export holds an exit or a module reload for
  `ToolTimeoutSec`. The kill-on-close job ends any Blender a crashed host leaves.
- **One Blender version per project, by convention** (R23). Every key holds Blender's identity, so a version change (a
  Steam update included) exports every `.blend` again, once, through the `Tool` key record (below); a team keeps to one
  version. A file saved by a newer Blender than the located one is a warning of Analyze ("saved by
  Blender <v>, newer than the located <v>: the export may lose data") and of the export ("saved by Blender <v>, newer
  than this Blender <v>: the export may lose data").
- **What the hosts log.** Every dev host (editor, Launcher, game dev hosts) prints `[assets] tools: Blender <exe>
  <version>` (`(its version is learnt at its first export)` while no identity is known), or `[assets] tools: Blender
  unavailable (IMP010): <why>`, once, when the first record of an importer that runs the tool commits; `[assets] tools:
  Blender is available|unavailable now: <n> file(s) of Model.Blender analyzed again` when the tool's availability, or
  the reason it is unavailable, changes under a running host (a new reason prints `unavailable now` again; below); and
  at exit `[assets] tools: located <n>
  started <n> exports <n> retries <n> kills <n>` (a project without `.blend` files: located 0 started 0). A determinism
  check's warm-up export counts in `exports`.

### Tool steps in the build service and their keys

- **A tool step** is a Translate step whose importer names an external tool (`Model.Blender`: Blender;
  `GetExternalTool`, a Core-only column of the importer table, not ABI). `IBuildContext::RunTool` runs it; it is refused
  outside a Translate step and for an importer without a tool (`BUILD001`).
- **Its admission** (decision 17). A step of an admission class (a tool's export, or the serial class of a builder that
  is not thread-safe) goes to the worker pool at High, whatever its build priority. Its class's place is taken when the
  scheduler hands it to the pool, not when a worker starts it, and every queued step of its class waits for it; at High,
  the holder waits behind no Normal or Low work, only for a free worker and behind the High work handed to the pool
  before it (the pool's queues are first in, first out: an Escalated step, another admitted step, the file watcher's
  checks). So a Background export (the pending-label resolver's) does not keep the editor's one Blender place while it
  sits behind the registry's Analyze batches or Visible builds, and an Escalated export (a blocking load, decision 30)
  waits for the export that holds its tool's place. Like every step, it also waits for room under the scheduler's
  in-flight limit (`MaxInFlight`, by default the pool's thread count; "Build scheduler"), but takes the place of a less
  urgent build that still waits in the pool at Normal or Low. The admitted steps at High are at most the class limits
  added together; Escalated steps go to the pool at High as well.
- **Its key** holds a `Tool` record after its settings: the tool's name, its whole version string, the host platform
  (`Win64`: Blender's output is not proven equal across operating systems), the export script's hash and the bridge's
  version (`BridgeVersion`). A new Blender build, an edit of `Tools/Blender/frt_export.py` or a bridge change therefore
  rebuilds every tool step once; moving the executable or the export folder does not. A host takes the identity and the
  script's hash when it locates the tool (its first status, a `Reconfigure`, a failed run) and from an export's answer,
  so a host that is already running keeps its main-thread hits over an edited script or an updated Blender until one of
  those happens; a Blender process that read another script is replaced at its next request. The tool's version is not
  in the row's GUID: it changes per machine at run time. The main thread's `BuildState` fast path declines a tool step
  while the tool's identity is unknown, and the worker asks for it first (one start, which the export then uses). The
  step's entry carries its record's stamp, so a second `Ensure` is a `BuildState` hit.
- **Every path the tool reports** is mapped once, in C++: normalized, spelled as its directories list it
  (`platform::GetListedSpelling`: an 8.3 alias becomes its long name, and below a mount root spelled through an alias
  the path maps through that root's own listed spelling; a UNC or `\\?\` path keeps its volume as typed), then given its
  mount path. A path in no mount is `IMP012` and fails the step: "<file> reads <path>, which is in no mount: pack it
  into the .blend (File > External Data > Pack Resources), or move the file into a mount". A pass-through image is the
  Translate's `Build:Path` input: a repaint rebuilds only its own texture and exports nothing. Every other input (a
  library, an image whose pixels entered the export, a font, sound, volume, cache or bake file, a file an Import node
  read) is a `Build:File` input with its stamp, absent when missing, so creating the file rebuilds. The tool's log is an info diagnostic of the step,
  and its warnings are warnings.
- **The re-check** (decision 22). After the tool answers, the source, every input but a pass-through image's source
  (against the stat the script took, a library's after `open_mainfile` and any other input's before the export, and the
  stat taken before sending for an input the step's last `BuildState` entry recorded) and the tool's identity are
  checked again; a result that changed meanwhile is discarded and the step runs again, and a second discard in a row
  fails it with "the source kept changing while the tool ran".
- **A request that ended two processes** fails the step with both processes' last lines; the step is then refused for
  the session, with no process started, until a Retry (in the editor "Retry build", at the problem) or a key change
  (a source edit). It is not recorded in `BuildState`, so the next host start tries once more. A refusal counts in
  `CrashedRefusals`. A tool that cannot start (`IMP010`) fails the step, and `BuildState` does not keep that failure:
  once the tool starts again (a setting changed, the next start) the step exports.
- **Determinism** (§7.7 rule 5; decision 24). `assets build --determinism-check` builds a tool step twice with the DDC
  bypassed: first in a process that has already exported (on a process that has served nothing, the tool exports the
  same source once first and drops it, the warm-up, `SToolRequest::bWarmUpIfFresh`; the build's log says so), then in a
  fresh process, so both a leak between exports and a difference between processes show. The source's and every input's
  stamps must be equal between the two builds: a change makes the check "changed while checked", tried once more, then
  failed without `BUILD002` and without a verdict. A different tool identity between the builds (an update between them)
  voids the check, which is tried once more; a second void fails it ("run the check again"), without `BUILD002` and
  without a verdict. When the second build fails, the check's failure says why, as a failed first build's does (the
  tool's crash with its last lines, a timeout, or `IMP010`). Only a difference with equal stamps and identities is
  `BUILD002`, and it appends the tool's verdict, `<Name> <Version>` with the whole identity string, once to the DDC's
  `ToolVerdicts.txt`. A `-Ddc:Verify` difference of a tool step does the same, and only when the rebuild read its inputs
  at the stamps its hit was judged with. A tool whose verdict is listed, or that declares itself non-deterministic,
  writes its records with `bDeterministic = false`: local-only. In v1 there is one store, the local DDC, so local-only
  means that a future shared store never shares them; no new discriminator kind is made.
- **The label index.** Each successful tool step (a build or a hit) writes the label index's record (its `Labels` value
  and its `Build:File` stamps; `Assets/Tools/ToolLabelIndex.h`, the DDC's `Intermediate` bucket, builder
  `frt.tool-labels`, local-only) before the translate-ready hook hears of it. A hit whose stored `Labels` value no
  longer reads back is no hit: the step exports again. A record that cannot be written makes the step's commit a failure
  for the hook and for `EnsureTranslate`, with why. Garbage collection may evict a record, which costs one more
  re-analysis after the next export.

### `Model.Blender`

- **One Translate step** (decisions 25-27). `Translate:Model.Blender` (`Importers/BlenderTranslate.cpp`) runs Blender
  through `RunTool`, then the glTF translation `Model.Gltf`'s Translate runs (`TranslateGltf`) over the exported files
  in memory, and writes the same values: `Intermediate` (FRMI v2) and one `Image:<label>` per embedded image a built
  material uses, plus `Labels`, the label table (JSON lines, format 1: the sub-entries `DescribeGltfLabels` makes of the
  export, each reported input with its mount path and kind, and the model facts), which no builder reads. Early cutoff
  happens at those values, so a viewport-only save exports again and rebuilds nothing downstream. An image Blender
  passed through from a file in a mount is that file's own texture record: the material's slot names its mount path, so
  a repaint rebuilds that texture alone, with no export, and presets such as `*_n.*` apply; while no record answers the
  file (a scan or type rule leaves it out), the slot has no texture, as a `.gltf`'s external image with no record, and
  the export's copy is never embedded. A file that also feeds an image the export composed (a UDIM tile's file included)
  is no pass-through: its copy is embedded too, and its repaint exports again. Any other image the export wrote (packed,
  generated or composed) is an embedded image of the model when it is a PNG or a JPEG (by its first bytes). A written
  image of another format, such as a packed `.ktx2` (written as it is, and named by a texture's `KHR_texture_basisu`,
  which the engine follows), is no image: its slots have no texture, Analyze does not flag it `Embedded`, and no Texture
  build is named for it. The Translate warns once per such image: `a material uses the image '<uri>' Blender's export of
  <model> wrote as a texture, but it is no PNG or JPEG (its first bytes <up to 8, in hex>), which a texture builds from:
  the slot has no texture`. The row globs `BlenderTranslate.*`, the glTF translation's files (`Translate:Model.Gltf`'s
  globs without the glTF importer's own file) and `Text/JsonWriter.*`.
- **What each step keys** (the cross-piece review's texture-2). A model's steps key only the Translate values they read:
  an embedded image's Texture step (`image:<x>`) its `Image:<x>`, every other step every value but the `Image:` ones and
  `Labels` (a Krita texture's steps its `Image`); no step keys `Labels`; and a step that keys no `Intermediate` keys its
  record's id too, so the same image in several models (or in several Krita files) keeps a DDC entry per record. So
  repainting one composed or embedded image rebuilds only that texture, a geometry or material edit rebuilds no embedded
  texture, and a change to the label table alone rebuilds nothing.
- **Analyze is a lookup, never a run** (decisions 28, 29; `Importers/BlenderImporter.cpp`). It reads the file's first
  `BlenderHeaderReadBytes` (128 KiB + 64) only (`Importers/BlenderHeader.h`): the 12-byte header of Blender 2.x to 4.x
  (`BLENDER-v279`), the 17-byte one of 5.x (`BLENDER17-01v0501`), either inside a zstd frame (its first 64 decoded
  bytes, `compression::DecompressZstdPrefix`), or a gzip member (no version, no `BlenderVersion` tag). Anything else is
  `AnalyzeFailed`, "not a .blend file: ..." with the reason, whatever the tool's state. It publishes the
  `BlenderVersion` tag (`5.1`, `2.79`), asks `CExternalTools` for Blender's status (which locates and never starts it),
  and looks up the label index under the key the build service writes at the Translate's commit: the label format, the
  importer's `AnalyzeVersion`, the Translate row's version (with its local discriminator when the row is local-only),
  the export script's hash, the settings' own `AnalyzeHash` (without the folder's analyze-filter hash,
  `CRulesEngine::GetAnalyzeFilterHash`, which the record's stamp still folds in: the `Types` filter and `Validation:`
  act on Analyze's result, never on the labels, so editing either, `Validation: { IMP010: Info }` included, keeps the
  index's key: the labels are still found and nothing exports again, and the `Types` filter still drops the sub-entries
  of the types it leaves out, as for any file), the file's mount path (case-folded) and the file's stat
  (identity, size, write time). It never hashes the `.blend`. A hit gives the last export's sub-entries (`mesh:`,
  `material:`, `image:`), edges, companions, model facts (`MeshCount`, `MaterialCount`, `ImageCount`, `VertexCount`,
  `TriangleCount`) and diagnostics, and holds only while each recorded input keeps the stat it was exported with and
  each missing one is still missing (a folder at its path counts as missing). Pass-through images are not checked at
  all: their content does not change the labels. Every other input is checked through the registry's own mount table, in
  every host (the editor, the game dev hosts, AssetTool, the cook), so an input in another mount than the model's (a
  library or cache in `/Engine` or a plugin) is checked too, and an input in a mount the registry no longer has (a
  plugin removed since the export) is a miss: the model is exported again. The key holds the `.blend`'s mount path
  because the export resolves the file's relative references (Blender's `//` paths) against its folder and the table
  holds its inputs as resolved: a moved or renamed `.blend` is `LabelsPending` and exported again, keeping its GUID and
  its sub-assets while it waits (below; a rename in letter case alone keeps the key, which holds the path case-folded,
  so its labels are found); without Blender, a moved `.blend` has no sub-assets until Blender is back.
- **The inputs' edges** (piece M's review; decision 28's `Build|Path|Declared` edge from the record alone reloaded no held
  model, since the catalog notes dependents through upstream edges only). For each input Blender reported whose file
  name an available importer claims by its extension (`FindImporterForFile`: a linked `.blend`, a texture whose pixels
  entered the export) a hit declares an upstream `Build|Declared` edge (`Blender.Inputs.<n>`) from the record and from
  each sub-entry with a build (not `NoBuild`; an `image:` only when `Embedded`), so the input's edit reloads what is
  held of the model; a missing input of a claimed kind gets the edge too, unresolved until the file exists. Any other
  input (one whose extension no importer claims: a cache or a bake file, for example) is a companion. A pass-through
  image's source is neither: its image entry names it by a path edge. A linked library is a record of its own.
- **`LabelsPending`** (decision 30; `ERecordFlags::LabelsPending`, persisted like `NoBuild`, so a snapshot `assets scan`
  writes carries it to the editor). A miss commits the record `LabelsPending`, and the registry keeps the sub-entries
  the record had, their edges, the model's own edges to them (its meshes and materials stay its hard dependencies) and
  their problems until the export's re-analysis replaces them, also when the file and its meta were moved and the file
  saved in one go; a file replaced by another asset (another GUID) keeps nothing. So a re-save never removes the labels
  of a model in use, and only a first import has none. The hosts own a pending-label resolver (`CPendingLabels`,
  `Assets/Pipeline/PendingLabels.h`; the stage for the editor and the game dev hosts, AssetTool's build and cook): it
  asks for the export of each pending file whose tool is available, in the background, once per file state (its stat and
  its `AnalyzeStamp`, which holds the settings and the tool's availability); a Ready export re-analyzes the record (the
  translate-ready hook, inside any pump, so a blocking wait sees it commit within the same wait); a failed export is not
  asked again until that state changes or, in a running host, an input it read changes (below); a file saved again during its export is exported again for its new state; an
  export a reload or the exit ended is asked again. A load of a `LabelsPending` record without labels answers `Building`
  and asks for its Translate step at the request's priority (escalation: a blocking `LoadNow`, or a first `BuildWorld`
  that references the model, raises the export from Background); once that step has failed, the load fails with its
  message, so an `IMP012` or a crash is the model's message. A blocking load of a `.blend` imported for the first time
  restarts, under the load's own issue order, once the record has its labels, and finalizes the new mesh and materials
  within the same wait, in deterministic streaming too ("Loading at run time (M6)", deterministic mode). A Retry of such
  a record asks for its Translate step again, and drops the failure a load settled on. `assets build` and `assets cook`
  resolve labels before they plan (`CPendingLabels::ResolveNow`). Every `.blend` record is first analyzed again (a
  header read and its inputs' stats, never Blender: about 0.7 to 0.9 ms a `.blend` in Development, XF3-rq's figures,
  taken beside other work), so a `.blend` whose labels came from the snapshot is pending too when an input of its export
  (a linked library, a composed or embedded texture's file, a cache) has changed or gone since, and gets its new labels
  from its Translate step before any plan (an export, unless the step's recorded inputs still hold the same bytes, as
  after a save that changed nothing). Then every pending `.blend` is exported and analyzed again (`build --retry`
  retries first, so that resolution retries a failed export). A cook does so for a `Cook: EditorOnly` `.blend` too,
  once per change of its inputs (a known limit below), and its first target's summary counts that resolution's
  Translate runs, Assimp imports and time. A cook of a project without a `.blend` makes no build service for this and
  prints `tools: located 0 started 0 ...` as before; one with a `.blend` locates Blender (as its scan already did) and
  starts it only when a label is pending or stale. `cook --verify` resolves labels too: its two cooks keep no
  `BuildState`, so when the run's build service cannot be made (its `BuildState` cannot be opened) the resolution runs
  on a service of its own over the run's DDC, with `BuildState` in memory; a cook without `--verify` then fails with
  `cook: <why>`, exit 3, as before. `assets scan` resolves nothing, and the flag persists.
- **A label miss that persists** (the cross-piece review's N1). When a `.blend`'s export succeeds and its re-analysis
  still finds no labels while the file, its settings and every input that export read are as they were, the host logs
  once `<path>: its export succeeded but its labels were not found by its re-analysis; it is exported again when the
  file or its settings change`, and the `.blend`'s loads, `assets build` (FAILED, exit 1) and the cook fail with
  `<path>: its export succeeded but its labels were not found by its re-analysis` instead of waiting, also when the
  `.blend` kept the labels of an earlier export. An input saved meanwhile is no such case: the `.blend` is exported
  again. The judgement is the build service's that committed the export (in AssetTool, the service of the resolution,
  which the cook's first target uses): the services of a cook's later targets and of `--verify`'s two cooks, made after
  it, do not carry it, so there such a `.blend` without labels fails as one still waiting for them, and one that kept
  an earlier export's labels is built from those. A Retry of the `.blend` ("Crashed and failed builds" lists the ways to
  ask for one) drops the judgement and asks for its Translate step once more: a build of it that is still current
  (its `BuildState` entry, or a DDC hit) answers without Blender and writes the labels again; otherwise it exports.
- **A broken meta** (§4.6: a broken meta blocks the import until it is fixed). A `.blend` whose labels are pending, with
  no sub-assets kept, whose meta gave its record's GUID and is broken, with no last good copy (`IsImportBlockedByMeta`:
  the `METAS` copy of that GUID, which this file's meta wrote, that reads and parses Ok with that GUID; any other counts
  as none), fails its loads, `assets build` and the cook with `its labels are pending, but its meta <path>.meta is
  broken and has no last good copy, which blocks its re-analysis until the meta is fixed`, instead of waiting. A record
  whose GUID is still provisional (no meta gave it one) is not blocked: it is analyzed under the rules as before. While a
  file's meta is broken or gone and the registry keeps a last good copy of it, its builds use that copy's settings, as
  its record's Analyze does (before the cross-piece fixes they used the folder's rules alone, for every importer with
  settings): a `.blend`'s export asks Blender with the settings its record was analyzed with, and its labels are found.
  So is a meta the registry has paired but a build cannot read at that moment, as another program holds it (M10).
- **Inputs that change later, in a running host** (the cross-piece review's labels-2). In the editor and the game dev
  hosts a `.blend` is analyzed again (and, its label index entry missing, made pending and exported again in the
  background; a held one reloads through the catalog's upstream edges as before) when a linked library or a composed
  texture it read is committed or removed, when a cache or another file it read that no importer claims (a companion) is
  edited or removed, and after a change window the registry cannot list (every `.blend` is analyzed again then). A
  committed input asks its readers once per stat of its file, and a reader whose export failed, or whose re-analysis
  found no labels, is asked for again although its own stat did not move. A pass-through image's source (a path edge)
  asks nothing: its repaint never changes the labels. The resolver keeps, per input, the `.blend` records whose last
  commit read it, and per companion the records that named it, so a removed input still finds its readers.
- **Meta `SubAssets` entries** (Renamed, Remap, Overrides) that name no sub-asset are warnings ("the file has no
  sub-asset ...") only while the record's labels are known, as Analyze knew them before the folder's `Types` filter
  (`AreLabelsUnknown`, taken before `RemoveSubEntries`). While a `.blend` waits for its labels (`LabelsPending`), or
  Blender is missing and no export's labels are known (`ImporterUnavailable`), the entries stay and none is reported as
  naming no sub-asset (a malformed entry still warns, and `Remap`'s references are still checked); once the export gives
  the labels, they are checked against them, with Blender found or missing. With Blender missing and a label index hit,
  an entry naming a sub-asset the record does not hold warns as with Blender found: the entries are matched against
  the sub-entries the `Types` filter left, so one naming a label the filter removed warns too, even when it removes
  every sub-entry.
- **Settings** (decision 31). `frt.BlenderSettings` derives from `frt.GltfSettings` (`BaseName`), so every `Model.Gltf`
  setting applies (a `Model.Gltf/*` preset, a `For: Model.Gltf` rule: "Rules"), and adds `Scene` (empty: the file's
  active scene), `Collection` (empty: the whole scene), `ApplyModifiers` (true) and `IncludeHidden` (false); all seven
  are Analyze-relevant, and the four of its own are sent to Blender by name, defaults included. The builders of a
  Blender record's `Mesh`, `Model` and `Material` steps read no glTF setting, as for a glTF.
- **`IMP012`** (decision 32): an input outside every mount fails the export (above). The design's branch where a project
  lowers the severity and gets the export keyed by the absolute path is not built: a rule file's `Validation:` sets the
  severity of the other build problems, never of this one, since a failed export has no output to go on with.
- **Builds and labels** are the glTF ones (`GetGltfBuilds`, `DescribeGltfLabels`; "Models (M9a)"): the model, its
  `mesh:#flat`, each material Assimp imports, and each `Embedded` `image:` entry's texture.

### `ImporterUnavailable` and `IMP010`

- **What a machine without Blender shows** (decisions 37, 40). Analyze sets `ImporterUnavailable` and reports `IMP010`,
  a warning, with `DescribeToolUnavailable`'s text; the record keeps its meta and identity, no scan or repair drops it,
  and a watcher Modified re-analyzes it (still unavailable) and requests no build. Its sub-entries are the label index's
  when it has a hit (an export of these very bytes at this path made on this machine: the index's key holds the file's
  identity and mount path, never Blender's version), else none. Its plan (`GetRecordBuildPlan`,
  `Pipeline/RecordBuildPlan.h`, the one function the build service and the cook ask) is no build, `IMP010`, for the
  model and every sub-asset the registry holds: each resolves to the Failed placeholder with that message (`LOAD001`
  once; `frt.Model` and `frt.Mesh` load empty until M11's cube). The editor shows the record's status and `IMP010` in
  the Asset problems panel, where all such files are one group with one "Set Blender location...", as a badge on the tile
  in the Content Browser, in the Failed placeholder's message, and in the stage's `[assets] tools:` line.
- **`assets status`** (decision 41) prints, after its builds section, `Tools:` and one line per tool, ` Blender: <exe>
  <version>` (or `(its version is learnt at its first export)` when no export has run since the identity cache went
  cold), or ` Blender: unavailable (IMP010): <reason>`; then `Importer unavailable: none`, or one ` <path> <importer>:
  IMP010 <text>` per record, the text the record's plan gives (`GetRecordBuildPlan`, the cook's `IMP010` error and a
  load's `LOAD001` too): while Blender is missing, the tool's reason; once it is found and the record still waits,
  `analyzed while Blender was unavailable; Blender is available now, and the record waits for its re-analysis`; when the
  file's meta, which gave the record's GUID, is broken and has no last good copy (as in "A broken meta" above),
  `analyzed while Blender was unavailable; Blender is available now, but its meta <path>.meta is broken and has no last
  good copy, which blocks its re-analysis until the meta is fixed`; `not available in this build` for an importer this
  build lacks. Status locates a tool and never starts one. Every JSON summary of `build`, `cook`, `scan`, `status` and
  `validate` carries `"translated"` (Translate runs; 0 for verbs that build nothing; a cook's counts the Translate runs
  of its label resolution, once, in the first target's summary, whose time counts that resolution too, and a cook
  without `--verify` its Assimp imports as well) and
  `"tools": {"located","started","exports","retries","kills"}`, so a step proves whether a Translate or a Blender start
  happened; `status` locates once per tool it lists.
- **The run's DDC.** `build`, `cook` and `dump asset` need the run's DDC; `scan`, `status`, `validate` (and `--fix`), `new-meta`,
  `migrate`, `resave` and the verbs that make an asset command ("The commands as verbs") read it when it opens, its tree
  cache and a `.blend`'s label index, so a `.blend` analyzed there gets the sub-entries the index holds, as in the
  editor; when it cannot open they run without it and print
  `<verb>: no label index of a tool importer is read (<why>)`. The read verbs (`query`, `refs`, the other
  `dump`s, ...) read none; `dump asset` builds through it, and its registry reads no label index.
- **`assets validate` and the pre-commit hook** (§13.3 item 6). `IMP010` is a warning, so `assets validate --ci` (and
  the pre-commit hook, which runs `validate --staged --quick --ci`) fails on a staged `.blend` where Blender is
  missing. A team whose members do not all have Blender lowers it in `Config/Assets.yml`: `Validation: { IMP010: Info
  }`.
- **Build and cook.** `IMP010` is an error for a cook-set member: the cook fails and nothing of that record is built.
  `assets build` of such a `.blend` (or a sub-asset of it) fails the same way, `FAILED <path>: IMP010: <why>`, exit 1,
  nothing built: the verb plans a (sub)asset through the record it belongs to (`GetAssetBuildPlan`, as the build service
  plans it), so a query naming only sub-assets of an `ImporterUnavailable` `.blend` (for example `type:Mesh`) fails
  each one with `FAILED <path>#<label>: IMP010: <why>`.
- **Only a tool's importer is unavailable** (the cross-piece review's layering-2). An importer that runs no external
  tool cannot leave a record `ImporterUnavailable`: a game importer that sets that status is recorded `Analyzed` when
  its Analyze returns true, and `AnalyzeFailed` when it returns false (with what it reported, a warning or an error, or
  `the <name> importer could not analyze the file`, an error, when it reported neither). `ImporterUnavailable` is otherwise only a tool's missing-on-this-machine
  status, or a row with no implementation.
- **The availability watch** (decision 38). A record's `AnalyzeStamp` holds a tool term for an importer with a tool,
  never its version: 1 available; unavailable, 2 for the plain "not found" and 2 plus half a hash of the reason
  otherwise (the cross-piece review's unavailable-2). So a scan analyzes a `.blend` again when Blender appears or goes,
  or is missing for another reason, and no other file, and the Asset problems panel and `assets validate` show the
  current `IMP010` text; while Blender stays missing, each `ImporterUnavailable` `.blend` costs a rules resolution per
  scan, and Analyze only when the reason changed. The rules' semantics hash keeps the rows' compile-time availability
  only, so installing Blender re-evaluates nothing else. A running host compares the tools' generation in its asset tick
  (one integer); on a change, each tool whose availability, or reason for being unavailable, differs from what the
  resolver last saw has every record of its importers analyzed again: a `CExternalTools::Reconfigure` (which "Set
  Blender location..." in the Asset problems panel makes through `CBuildService::ReconfigureTool`) and a tool that
  cannot start twice change it while a host runs. A `.blend` whose record commits with the other availability's status
  (analyzed while Blender was there, committed after it went, or the reverse) is analyzed again by itself. A hand edit
  of `Local/UserSettings.ini`, and installing Blender, take effect at the next start; AssetTool runs one command per
  process.
- **The `[Tools]` keys** (`Core/Config/Engine.ini`'s `[Tools]` section): every dev host reads `BlenderExe`
  (`Local/UserSettings.ini`, or `-Tools:BlenderExe=`, which wins), `ToolIdleExitSec` (300 s) and `ToolTimeoutSec` (600
  s), each 1 to 4294967 seconds ("The Blender bridge"); `BlenderProcesses` (1) is AssetTool's alone.

### The cook, embedded images and the excludes

- **The cook** (decisions 41, 42). Under the default `Cook: Auto` a `.psd`, `.kra`, `.ora` or `.blend` in a mount is a
  cook member as any asset of its kind is (not when a rule or its meta excludes it: `Never`, `EditorOnly`,
  `DevelopmentOnly` without `--development-content`, a type excluded; and `Win64-Headless` excludes every texture,
  embedded ones included), and a member ships cooked, never raw: `.psd`, `.kra` and `.ora` as textures (cooked since
  M8), `.blend` as a model (cooked since M9a), each listed in `CookedSources.txt` (as a target-excluded texture is), so
  the packager drops the source. Linked libraries and work files are members too, so a library's data ships twice
  (inside the referencing model and as its own model), and on a machine without Blender every `.blend` that is a member
  fails the cook with `IMP010`. A project keeps libraries and work files out with a rule, for example the item
  `- { Match: "**/Lib/**/*.blend", Cook: EditorOnly }` in `Config/Assets.yml`'s `Rules:` list (a `**` is a whole path
  segment: `**.blend` is refused). Each cooked main asset of an importer that runs a tool (a `.blend`'s model) carries
  `"toolVersion"` in `CookReport.json`: the version string its Translate step was keyed with, read from the `Tool`
  record `BuildState` keeps; no other entry has the key, so a report without such an asset is byte-identical to one
  written before M9c.
- **Embedded images** (decisions 45-47; piece G). An `image:` entry of a glTF, or of a Blender export, is flagged
  `Embedded` (`ERecordFlags::Embedded`) and has a `Texture` build when a material Assimp imports uses it through one of
  the five stored slots and it is either a glTF's embedded PNG or JPEG (a base64 `data:` URI, or a buffer view as the
  images in a `.glb`'s binary chunk are, whose `data:` media type or `mimeType` is `image/png` or `image/jpeg`; a `.glb`
  may also name image files, which are external images) or an image a Blender export wrote whose first bytes are a PNG's
  or a JPEG's (the export's resolver says which; another, such as a packed `.ktx2`, is no image of the model, above).
  Translate writes it as the value `Image:<label>` in the colour space of its first use, in Assimp's material order and
  then slot order: base colour and emissive `Srgb`, normal `Normal`, metallic-roughness and occlusion `Linear`; a later
  use in another space is one `[assets]` warning. It builds with the Texture defaults (`Mips: Box`, `MaxSize: 0`,
  `Compression: None`) in that space; the model's own settings do not apply, and `SubAssets.Overrides["image:<label>"]`
  applies only from M11. The slot names the model's own `image:<label>`. An embedded image no built material uses keeps
  its entry with no flag and no build (an unused image, one only a `NoBuild` material uses, one used only through an
  extension texture), and so does one that is no PNG or JPEG (KTX2, WebP), whose slot gets no texture and one warning
  naming the type. Each `Embedded` `image:` sub-asset of a cooked model is a cook member (a texture: not for
  `Win64-Headless`), with its own `Id64` chunk file, a `RECORDS` row and a `PATHS` entry `file#image:<label>`. An
  external `image:` entry has no build: its file has a texture record of its own (a file no importer claims is the
  model's companion instead), which the model's materials name and a reference must name; a reference to the entry is
  `COOK001`, naming the file through the entry's path edge ("reference the image file <path> (its texture record)"), or
  for a companion's entry with the text of an image with no build (the `COOK001` row). `REF005` reports such a reference
  before a cook does, and "Use the file" in the Asset problems panel makes it one to the file.
- **FRMI v2** (decision 47). The model intermediate names each slot's texture by a mount path and a label: per slot,
  after the path, a `u32` LabelBytes and the UTF-8 label, zero-padded to a multiple of 4. An empty label means the
  file's main asset; an embedded image's slot holds the model's path and `image:<label>`. The reader refuses v1. For a
  labelled slot the Material builder asks the registry for the id that the model's sub-asset with this label has now
  (`IBuildContext::GetSubAssetId`, a key input), with no variant probe, and writes `{ $asset, sub: image:<label>, path }`,
  for a renamed image its native id as `sub`; an unlabelled slot keeps the variant-first rule. Demo's intermediates
  differ from M9b's only by the version word and an empty label per slot.
- **The excludes** (decision 44). M9c adds no built-in exclude; the ones since M2 (`IsBuiltinExcludedName`: `*~`, `~$*`,
  `*.tmp`, `*.blend@`, `*.blend<n>` and `*.blend<nn>`, `*-autosave.kra`, dot-names) cover what the DCC applications
  leave beside a file while saving. Blender's save (write `<f>@`, rename `f` to `f.blend1`, rename `f@` over `f`) keeps
  the asset's identity: the record, its GUID and its meta stay on `f` (`BlenderSaveSequenceTest`, watcher and registry).
  Verify's smoke replays each application's save sequence on a scratch copy (below). Photoshop's and Krita's sequences
  on a real save were never measured, and no agent may start either application, so they stay the user's manual checks,
  with a Krita-saved `.ora` (none exists on the development machine): save a `.psd` from Photoshop and a `.kra` and an
  `.ora` from Krita into a project's `Content/` while the editor runs, and check that each asset updates, keeps its GUID
  and leaves no record or `RULE002` for a temporary name. A temporary name that is not excluded would raise one
  `RULE002` between its Added and Removed at worst.

### Verifying DCC sources

`FRT.bat verify` checks the DCC importers in four places.

- **The scratch copy's smoke.** Before Demo's scratch copy runs, verify writes a stage under `<copy>/Local/Smoke/Dcc/`.
  It holds the A and B versions of `Smoke.psd`, `Smoke.kra` and `Smoke.ora`, written by `Tools/Verify/DccFixtures.py`
  with Python's standard library only, and `dcc.json`. Where `assets status --json` finds Blender, one headless
  `make_fixtures.py` run adds `Smoke.blend`, `SmokeLib.blend` and `Determinism.blend`, and
  `dcc.json` then carries the model's expected shape: its distinct positions and bounds, worked out from the fixture
  scene; a Blender that Steam is updating fails the step instead, before any Blender starts ("run the step again once
  the update is done"). Where status finds none, verify prints "Blender not found: the .blend steps are skipped (I29)".
  A status answer that lists no Blender at all fails the step; it is never read as "no Blender".
- **The smoke's DCC step** (`-Editor:SmokeTestDcc=<stage>`) saves the files into `Content/DccSmoke` the way each
  application does: Photoshop writes a temporary file and renames it over the original; Krita makes a `~` backup,
  deletes the file and writes it in two halves; Blender writes `<name>@`, then renames the old file to `<name>1`. It
  checks that each file registers with its importer and loads (within 0.02 of `dcc.json`'s mean colour for an image, at
  `dcc.json`'s shape for the model), and reloads as B with its GUID kept. No record or `RULE002` exists for any
  temporary or backup name, each present on disk; a stand-in stays at each name the save renamed away. With Blender it
  also checks a linked library's save, a restart while an export is in flight (killed once and retried once), and
  Blender reconfigured to a missing executable (`ImporterUnavailable`, `IMP010`, the Failed placeholder) and back to
  exactly the model it was. A failure or a closed window undoes the step's changes to the process.
- **AssetTool on the same copy.** With Blender forced missing (`-Tools:BlenderExe=<missing>`), the `.blend` is
  `ImporterUnavailable` with `IMP010` and keeps its meta; status, validate and build report it, and a rescan keeps it.
  The next scan with Blender analyzes the `.blend` records again (`ImporterUnavailable` to `Analyzed`) and changes no
  other record. `assets build --determinism-check` of a `.blend` runs with a private DDC and one Blender process; the
  outcome is either deterministic, or not with only `BUILD002` failures of the checked files and one `Blender <version>`
  verdict.
- **A packaged copy of Blank**: `Smoke.psd`, `Smoke.kra` and `Smoke.blend` ship cooked, never raw (without Blender the
  copy holds the two textures alone), and `CookReport.json` carries `Smoke.blend`'s `toolVersion`; `SmokeLib.blend`,
  marked `Cook: EditorOnly`, is not cooked (its raw copy in the package, a known limit below, is reported, not failed).

Every template's in-place smoke, every launcher module reload, the template AssetTool summaries verify reads (`scan`,
`validate`, `build --determinism-check` and `cook --verify`; `status` locates the tools it lists by design) and the
templates' own package cooks must show `tools: located 0 started 0`, because a template has no `.blend`: the steps
`package Demo (Release)` and `package Blank (Release)` (and the nightly's Release-Headless package) read the text line
`tools: located <n> started <n> exports <n> retries <n> kills <n>` that `FRT.bat package`'s cook prints (`-Run=Cook`
runs without `--json`), and fail unless there is one and each says located 0 started 0. Core-Test's `KritaSampleTest`
reads the 32 templates Krita ships, in place, from the Steam libraries, each judged alone: it skips with "Krita not
found" without Krita, which fails the stage gates on a machine that has Krita, and with "Steam is updating Krita (...)"
while an update runs. `BlenderBridgeTest.Real*` and `BlenderEndToEndTest` run the Blender the engine's search finds
(Program Files, then the Steam libraries: they read no `[Tools] BlenderExe`, so where that setting names another Blender
they run the one the search finds, or skip), headless, over the files `Tools/Blender/Tests/make_fixtures.py` writes at
test time (no `.blend` is committed: a 4.x Blender cannot open a 5.x file), and skip with "Blender not found (I29): ..."
without one. Since XF3's request piece XF3-rq, `AssetToolRealBlenderTest` runs AssetTool's cooks with the Blender
AssetTool's status finds, headless, on a scratch project of `make_fixtures.py`'s `main.blend` and `lib.blend` whose
snapshot labels an input's removal made stale (a plain cook, and a `--verify` whose `BuildState` cannot be opened): it
skips only where status says Blender is unavailable ("Blender not found (I29): ..."), on a headless target and in
Release (no AssetTool). Verify's
gate list names every new M9c suite but the `DISABLED_` `PsdCorpusTest` ("Line endings and verification"). Since the cross-piece fix XF2 the fixtures `make_fixtures.py` writes include `shared`, `alpha`,
`gnimport`, `webp`, `udim`, `names`, `decoy` and `alias` (composed, written and imported images and files); a Blender
without geometry-nodes Import nodes (before 4.5) writes no `gnimport` file, and the two end-to-end cases that read it
skip.

### Known limits

- A step `Crashed` (a request that ended two processes) is refused for the host's session only: a restart tries once
  more (decision 18).
- **The file-sharing window** (decision 21): while an export loads a `.blend`, its linked libraries and its images,
  Blender holds them open without delete sharing, so a save of one of them in that window can fail in the saving
  application ("cannot change old file"); saving again succeeds. The export starts only after the watcher settles. The
  window is the file's load time: `open_mainfile` of the largest test fixture (`determinism.blend`, 635 KB) took 10.9 to
  12.6 ms at M9c's stage-2 gate (Blender 5.3.1, alone).
- A linked library is read while Blender opens the `.blend` and statted right after it (decision 22); a library
  replaced within those milliseconds of a first export is exported as it was, under the new file's stat, until the
  `.blend` or the library changes again (the cross-piece fix XF2's XF2-11: a library is not loaded twice per export).
  The files geometry-nodes Import nodes read have no such window: the export reads them again after their stat.
- A bake, cache or sequence folder adds only the files it holds at the export: a file that appears there later (a bake
  or disk point cache written after the export, a sequence frame rendered later) changes no recorded input, so the
  model does not export again until the `.blend` is saved or a recorded input changes (the cross-piece review's
  recheck-4, log decision 47). A sequence's named frame is the exception: it is recorded missing, so its creation is a
  recorded input's change.
- A cook exports a `Cook: EditorOnly` `.blend` whose labels are pending or stale, though it cooks none of it: decision
  30 resolves every waiting label before the plan, whatever the cook set (XF3-rq's review, Codex 2, a known cost). That
  happens once per change of its inputs (about a second with Blender's start), and the label index then holds the labels
  the editor would otherwise export for.
- Blender's exporter sorts objects by a case-insensitive natural key, and ties among the objects of an instanced
  collection's child collections keep a set's order of Blender structs, which hash by pointer and which no environment
  variable pins (`PYTHONHASHSEED=0` pins only the exporter's set of attribute names). Two processes can export such a
  file differently; `assets build --determinism-check` catches it per file (`BUILD002` and its verdict line).
- The engine, as Assimp, follows a texture's `KHR_texture_basisu` image over its source, so a KTX2 with a PNG fallback
  (a `.glb`, or a Blender export of a packed `.ktx2`) gives that slot no texture, with a warning.
- A hard cancel kills a busy process on the owner thread while its worker kills it too: one process stuck in the kernel
  holds both for the kill's 30 s and counts two kills.
- A request by a sub-asset id that the registry has never held (a fresh clone without Blender, or a first import still
  `LabelsPending`) waits for the labels or fails with `IMP010`'s text, where a document in the project names the
  id; one that only code names (a constant with a GUID, a console command) is an unknown id until the file's first export.
- `IMP012` has no lowered-severity branch (decision 32).
- A linked library is cooked twice by default (inside the model and as its own model) unless a rule keeps it out
  (decision 42); and an uncooked file under the project's `Content/` (a library marked `EditorOnly`, say) is copied raw
  into the package by today's packager, which copies the project's `Content/` but for the sources `CookedSources.txt`
  lists, until M12 stops raw copies.
- An embedded image builds in the colour space of its first use, at full size, until M11 applies `SubAssets.Overrides`
  (decision 46).
- Assimp's glTF reader refuses one Blender 5.3.1 export among Khronos' sample `.blend` files (`SpecularTest.blend`:
  "Member "texCoord" was not of type "uint""), which is `BUILD001`.
- Blender's exporter caches by image, so no export writes two images of one URI.
- Photoshop's and Krita's real save sequences are unmeasured (above).

## Cooking and packages (M6)

- **Cook v0** (design §11; `Assets/Cook/Cooker.h`; `assets cook`) cooks `frt.DataAsset`, `frt.DataTable`, `frt.Raw`
  (the engine's fonts), since M7 `frt.Material`, since M8 `frt.Texture`, since M9a `frt.Model` and `frt.Mesh` (M9a
  decision 38) and since M10 `frt.InputActionMap` and `frt.InputAction`, with every sub-asset of a cooked kind that its importer names a build for (M8 decision 29: a texture's
  `variant:<Space>`; since M9a a model's `mesh:#flat` and its `material:` sub-assets, each a cooked asset with its own
  chunk file), into `Local/Cooked/<Target>/`:
  - `Content/Chunks/<aa>/<AssetId64>.chunk`, one file per asset (a cooked sub-asset's its own), the Header chunk at 0 and
    each bulk chunk at a 4 KiB boundary, the DDC's stored bytes unchanged (a texture's mips as the builder stored them,
    zstd where that saves 5% or more); every asset in chunk 0 (M6);
  - `Content/AssetRegistry.bin`, the cooked registry, format 3 since M10 (below);
  - `Metadata/CookReport.json` (per asset its sizes and first instigator; totals, since M10 the
    entries and bytes of each section of the registry too; no time, no absolute path) and `Metadata/CookedSources.txt` (for the packager: the mount paths of every file whose main asset the cook
    converted or the target excludes - since M7 the materials', since M8 the images, and for `Win64-Headless`, which
    builds no texture, every image as excluded, since M9a each cooked model's `.gltf` and its companions, the `.bin`
    buffers its record declares, a companion a scan rule excludes included, since M10 the input maps' and actions', and with them any
    `.frtinputmap` or `.frtinputaction` still there, which nothing is cooked from - so no material source, image, model
    source or input file ships; a file whose main asset nothing builds is never listed for a sub-asset cooked from it,
    so it ships).
    The cook summary and `cook --verify` print each cook's `translated <t>, imports <i>` (`SCookResult::Imports` is the
    process's Assimp imports during the cook).

  Everything is written into `<Target>.tmp` and moved into place only when the whole cook succeeds. A failed cook moves
  nothing. If the move into place fails, the last good cook is put back; if even that fails, or the cook stopped between
  the moves, the next cook moves `<Target>.old` back before doing anything else. A leftover `<Target>.old` beside
  the last good cook that cannot be deleted fails the cook before anything moves. The cook deletes its directories
  through `platform::RemoveTree`, which takes paths of any length: a long project root puts the chunk files past
  `MAX_PATH`.
- **What it cooks** (decision 32): every included asset of those kinds minus `Cook: Never`, `EditorOnly`, without
  `--development-content` `DevelopmentOnly`, and target-excluded ones (the target's `Targets:` blocks and the meta
  applied). A reference to anything but a cooked or target-excluded asset is `COOK001` with its instigator chain (since
  M10 no kind is copied raw: a document that still names a version 1 input file is one, with why), and so, since
  M8, is a reference to a sub-asset of a cooked kind that nothing builds (a glTF's external `image:` entry, whose text
  names the image file, or since M9c an embedded one with no build: no built material uses it, or it is no PNG or JPEG;
  since M9a a glTF-native `mesh:<name>` entry and a glTF material Assimp does not import, from any file, its own
  included: one `COOK001` per edge) and an import of a cooked Header that no reference of the asset makes (a material's
  textures from its `base:`) unless it is cooked or target-excluded: reported on the importer, with the import and why
  it is not cooked; an import some reference of the asset reaches stays the closure's, so a `meta::NoCook` field's
  reference is never required cooked. A model's imports of its own mesh and materials (zero GUIDs, M9a) are judged as
  cooked siblings: one the cook set lacks (a model's mesh under `Types.Exclude [frt.Mesh]`, which the `Model` builder
  still imports) is `COOK001` on the model; a cooked model's own-file `Hard` edges to cooked siblings are kept in
  `HARDDEPS`, so a packaged model pins its mesh and materials before its `Finalize`. An id or path-hash
  collision is `COOK002`. A cooked asset's error-severity problem fails the cook, and so does a build that fails, even when
  the build service keeps the asset's last good output for the editor (decision 54). The cook fails on every
  error-severity `DATA010`, whichever record it is reported on (a result about several records is reported on one of
  them; one about an id the registry does not hold, on none), with the severity `validate` gives it: a folder's
  `Validation:` list applies (the project's root's for an id the registry does not hold). Unlike `validate --ci`, a
  warning does not fail the cook. Since M7 (decisions 11, 35) every failed build step of a cooked asset is `BUILD001`
  with the step's failure text, the scheduler's failures included (a cycle of material bases), and so is a rebuild that
  fails after a DDC value could not be copied. A record whose importer this build has and which names no build for it (a
  leftover `.frtmat.yml`, `.frtinputmap` or `.frtinputaction`) is excluded, the report saying why; a `.frtmat.yml` ships
  raw, where nothing loads it, and an input file does not ship at all (`CookedSources.txt` lists it); a record whose
  importer this build lacks is not excluded and fails with `BUILD001`. A `MIG002` warning or a `REF007` info fails no
  cook (a `.frtinputmap` beside the document it became does, through the document: both have its primary name, `NAME001`,
  until the old file is deleted), and the cooker adds no `MIG001` check of its own in M7: AssetTool's gate still refuses a writing cook of a
  project behind, as it refuses every writing verb ("The meta verbs"), so `FRT.bat assets cook` and `FRT.bat package`
  stop there while the gate is on; a cook that runs anyway (`--ci`, `-Assets:ReadOnly=1`, or the gate off) excludes
  the root's `.frtmat.yml` and version 1 input records as above. Since M10 `cook` waits until every record has its
  computed tags and fails with the name of one that will not get them.
- **`AssetRegistry.bin`** (design §5.10; format 3 since M10): a header with its XXH3 and a 15-entry section table, each
  section 16-byte aligned with its own XXH3: `IDS`, `RECORDS`, `REMOVES`, `HARDDEPS`, `CLOSURE`, `ALIASES`, `PATHS`,
  `PRIMARY`, `BUNDLES`, `TYPES`, `TYPETABLES`, `ROWTABLES`, `NAMES`, `STRINGS`, `CHUNKS`. `CookId` is the BLAKE3-160 of
  `CHUNKS` alone, so two cooks are the same only when their `AssetRegistry.bin` are too. `REMOVES` is empty until M12;
  `CLOSURE` stays empty: `HARDDEPS`, which lists cooked targets only, gives every closure (M10). `PATHS`: a path
  resolves in a package as in dev - each record's own path unless another file's path differs from it only in case, each
  `FormerPath` only where dev resolves it to that record, and `path#key` through the table's path and its row key.
  `ALIASES`: every retired id that dev resolves, to what dev resolves it to (since M10 both sides take the id ledger's
  entries): the live aliases and, with `Safety.IdLedger` on, the ledger's entries ("Data tables, rows and the id ledger
  (M5)" says which wins); a consolidated GUID's also for each cooked sub-asset and each row of a table, `{A, s}` → `{B,
  s}`, unless an alias names exactly that id; then each table's row-key aliases (a pinned or renamed row's derived id →
  its id). An id that the project has an asset, a sub-asset or a row for is no alias, whether that ships or not: of two
  rows that swapped their keys, each keeps its own id. An entry whose canonical id is gone is left out, and so is one
  that leads to an asset or a sub-asset that does not ship. Redirects are followed through each other, in dev and in a
  package alike ("References that lead nowhere": an asset that was consolidated twice). `PRIMARY` holds each primary
  asset's name and since M10 the names it had before, as further entries whose text is the name it has now; a former
  name that dev resolves to nothing (`NAME003`) has no entry. Debug names are always written.
- **What queries, bundles and names read in it** (M10). The cook writes the view that a game's runtime queries read in dev
  (`BuildCatalogView`, `Assets/Catalog/CatalogViewBuilder.h`), built when every record has its computed tags, and the mount
  makes the same `SCatalogView` of the file's bytes: one executor answers both, so a game's query gives in a package the
  answers it gave in Play. The editor's own queries (the panels, `assets query`) run on another executor, over the registry
  ("Runtime queries (M10)"). The view's texts are `STRINGS` from its first byte on, unchanged; every other section's texts
  follow.
  - `BUNDLES`: for each bundle of each shipped primary asset the direct members that ship, by id, ordered by (asset, hash
    of the bundle's name). A member that does not ship is left out, with a line in the cook's log for each. One that names no
    asset fails the cook like any other reference that does not resolve (`COOK001`). Two different bundle names with one
    hash, of one type or of two, are `COOK002`.
  - `TYPETABLES`: per reflected type that has a shipped record or a cooked key, by name, the ids of its assets and
    sub-assets, a column for `$Name`, for a primary type's `$PrimaryName` and for `$Labels` where it is cooked, and one per
    cooked key (`meta::CookTag`, `Cook.CookedTags`): the cells, which rows have a value, and a list key's ranges and items.
  - `ROWTABLES`: per table, by id, its row type - of an empty table too -, its rows' ids, for each key whose
    row's id is not the key's hash (a pinned or a renamed row's) that hash with the id, and for
    a row type with `meta::CookRowTags` the same kind of columns; any other table's rows ship as ids alone. A cooked
    `ResolveRow` looks a key's hash up among these first, then among the row ids (every other row's key, and a renamed row's
    old one), and answers nothing for a key the table lacks, as dev does; `path#key` likewise.

  Every array lies at a multiple of 8 from the section's start, and the mount reads them where they are, without a copy. It
  checks every hash, bound, order and text, the target, the `CookId` and every `TYPES` entry by name (`TypeVersion`, the
  cook `SchemaHash` and `DefaultsHash`; `LayoutHash` only for rows that load in place, none in M6), and since M10 that the
  keys of every table are the ones this executable cooks for the type, in kind and flags: a `CookTag` added to or taken
  from a field is `LOAD005` ("... was cooked with other query keys of <type> than this executable's: ...") until the game
  is packaged again, and so is a type with such a key here and no table in the file. A type in the file that this executable
  does not have at all (a dev tool's, with a `CookTag`: its table is written without an asset too) is passed over as long as no
  record names it. A file of an older format is `LOAD005` naming `FRT.bat package`.
  `Cook.PathLookup: false` leaves `PATHS` empty, and a query with a path in it does not compile then, in dev either
  (`COOK004`).

  Until M10 (format 2, M7 decision 11) `RECORDS` also held a raw record, with a mount path and no chunk, for each file that a
  cooked asset imported and the cook copied raw; no kind is copied raw any more, and the format has none.
  `dump cooked-registry <file>` prints the tables, their keys and the bundles; `query --cooked-registry=<file>` runs a query
  over a cook's file as the package would; `size` prints the bytes of each section.
- **Cooked sub-assets** (M8 decision 29). A cooked sub-asset (a texture's `variant:<Space>`) is a record of its
  own with its own chunks, its file's cook rule and flags, and a `PATHS` entry `file#label` for each of its file's paths
  (a former path dev resolves to the file included), so a package resolves `path#variant:Linear` as dev does. For a label
  with a `:` the reader takes the file's record and the id that the label gives (`MakeSubId`) first, so every label resolves
  as written, and so does the label that a renamed sub-asset had before; the entry answers another spelling and a renamed
  sub-asset's present label. The cook writes no entry for a label that has a twin but for the case: another sub-asset of the
  file, shipped or not, that has it, or one that does not ship and had it before a rename. There a sub-asset resolves only by
  its label as written, and a renamed one only by the label it had before, not by its present one, which dev finds too; the
  cook's log names these labels.
- **`FRT.bat package`** (design §11.7) builds the game module and AssetTool in Development, cooks the project with
  `AssetTool -Project=<p> -Run=Cook -Target=<T> --loose` (`Win64-D3D12`; `Win64-Headless` for Release-Headless; any exit
  code but 0 ends the package before anything is written, and a failed Development build says to close the editor,
  Launcher or AssetTool running the Development build), builds Release, and only then copies. Every copy is planned
  first: a missing source or two files for one path fail while the old package is still whole. The package holds the
  exe, `dxcompiler.dll`/`dxil.dll` (until M12) and `D3D12/` (a Release-Headless package has no renderer and ships none
  of the three), DirectStorage's `dstorage.dll`, `dstoragecore.dll` and `DirectStorage-NOTICES.txt` beside the exe
  (whenever the checkout vendors `ThirdParty/DirectStorage/`), the cook's `Content/Chunks/` and `Content/AssetRegistry.bin`,
  the raw `Content/` and the engine's shaders (a Release-Headless package has no renderer and, since M7, no
  `Engine/Content/Shaders`) without metas and without every source in the cook's `Metadata/CookedSources.txt` (Lua
  copies the list C++ wrote; since M7 the materials', since M8 the images, since M9a the models', since M10 the input maps'
  and actions'), `Config/`, `Engine/Config/Engine.ini`,
  `Engine/Content/Fonts/` without the fonts, which ship cooked (`OFL.txt`, `Roboto-LICENSE.txt` and `README.md`: the
  fonts' licenses), and the `.frtpackage` marker. Nothing of `Local/` is copied, and an `--output` inside
  `Local/Cooked` is refused. A packaged run mounts the cook (`[assets] stage: ... source=loose`), installs the package's
  mount table ("Materials (M7)") and reads the data assets, tables, materials, textures (M8), models and meshes (M9a),
  input maps and actions (M10) and fonts from its chunks; it decodes no image and runs no Assimp (its geometry exit line says `imports 0`; Release
  still links Assimp until M12). Until M9a packaged Release ran Assimp on `.gltf` sources, and a model's default
  texture strings resolved through the cooked `PATHS`; a model's mount path resolves through the cooked `PATHS` too, so
  the source need not exist.
- **Package size** (M8 decision 30; design §18 D4). Since M8 a package ships each texture's cooked RGBA8 mip chain in
  place of its image: Demo's 79 textures are about 500 MiB raw and about 186 MiB stored, where its images were about
  56 MB, so packages grow until BCn (M13). Since M9a Demo's package ships its six models' cooked meshes (about 9.5 MiB
  of mesh chunks for `Win64-D3D12`, without the RT streams for `Win64-Headless`) in place of their `.gltf` and `.bin`
  sources; Blank's is unchanged. `FRT.bat assets size` renders `CookReport.json` (bytes per asset type and chunk, and
  the largest assets, textures and since M9a meshes among them), and `assets size --ddc` the DDC values a project's
  `BuildState` points at, per asset type, each value once (design §11.7's DDC half; since M9a a Translate step's values
  under `Intermediate`, found by the step's builder). Verify's package step prints each package's size and texture
  bytes.

## The editor's Content Browser and commands

Folders and assets are changed in the Content Browser: by the menu that a right click opens, by its buttons "+ Create"
and "Import...", by a drag, and by the keys that the README's table "Asset panels" lists. "Undo" and "Redo" are in the
Edit menu and name what they would take back or do again. A dialog comes only where there is something to ask, and the
line at the foot of the browser says what was done, or what was refused and why. The table in "What each command writes"
has every command.

Whatever changes an asset is an **asset command**: one `SAssetCommand` (`Assets/Meta/AssetCommands.h`: a kind, the items
it is about, its options), made alike by a menu, a key, a dialog, the smoke test and an AssetTool verb, and handed to
one runner, `AssetCommands_T` (`Assets/Meta/AssetCommandRunner.h`, dev builds only). `RequestPlan` has it planned on a
worker: who uses what it touches, what stays behind, what refuses it, which files it would write. A plan writes nothing;
a dialog and `--dry-run` show it. `Submit` plans it again and runs it. A kind that a build does not plan or run is
refused by its name.

### The queue of commands and their undo

- **From the plan to the file.** A plan lists files and asks for their size and time. It reads the metas and documents
  that it would write, but it neither hashes nor copies what would be moved, copied or deleted: that is done when the
  command runs. A command that has nothing to ask runs at once, else a dialog shows who uses what goes, what stays
  behind, which documents are unsaved and which lines wait for an answer. `Submit` never trusts a plan that somebody was
  shown: it plans again, and at most twice more when files change meanwhile, then it is refused. What a plan had to say
  is told with the outcome too, for whoever saw no dialog. A question that is open while one of its files changes names that
  file: "Changed since you asked: Rock.png".
- **One line says what the commands do**, on the toolbar and at the foot of the Content Browser: what is at work, for
  eight seconds what went well, with "Undo", and in red what was refused, with "Details", until it is dismissed or the
  next command ends. What the start finished for an editor that had been interrupted stays as long: "Finished what was
  interrupted: Rename Bulk to BulkA (400 files)." It has no undo. That is done before the editor has a window: where it takes
  longer than a second, a small window of the system says so and counts, "Finishing what was interrupted: Rename Bulk to BulkA
  (400 files), 120 of 400", until that is over (`platform::NoticeWindow_T`; it takes no focus, and a scripted or hidden start
  has none).
  A command whose plan takes longer than a moment stands there
  too, "Preparing: Delete 1 folder: Tiles (3,000 assets)", until its question is there; after a second a dialog says it, with
  "Cancel". No button of that one has the keyboard, so an Enter or a space that was meant for the question does nothing, and
  the question comes into the same dialog. Its usual button gets the keyboard when it can be pressed, so not while the
  question is planned once more because the project changed meanwhile. Escape gives the command up, and the line says so,
  beside what is at work if anything is: "Not deleted: cancelled". A refusal that names something which passes by itself goes
  when that is over: "Git is changing the files right now", or "another program has '/Project/Rock.png' open", for which a
  worker asks once a second. A refusal begins with what was not done: "Not moved: ...", "Not deleted: ...", "Not undone: ...".
  A deletion with "Replace with" is called what its button says: "Replaced and deleted M_Slot.frt.", in the undo history
  "Replace and delete M_Slot.frt", and "Not replaced: ..." when it is refused.
- **What writes files runs in the order it was given**, a save included. An edit of an open document waits for no
  operation, so work goes on during an import; an edit of a document whose file is about to move, go or be rewritten is
  refused with the command's name. While git rewrites the tree, commands are refused, a check-out and "Edit source" too.
  One command changes files of the project or of the engine, never of both; only "Save all" and "Fix all safe" go over
  both, each file and each repair as an operation of its own.
- **Open documents.** A command about the file of an unsaved document asks for a save first. An open document follows
  its file and keeps its edits and its steps; the document of a deleted asset closes; one that a command rewrote is read
  again, and its own steps start empty. A document that is edited while its save waits stays unsaved.
- **Undo.** There is one history for the project and the session, of up to 1000 entries, whichever panel has the focus
  (`Assets/Meta/CommandHistory.h`). The undo of a command that still runs waits for it and then undoes that one. An
  entry whose files somebody changed since is refused with its reason. Where nothing was written it stays once more, so
  that you can take what is in the way out of it and press the key again; refused a second time in a row, it leaves the
  list, and so does one at once of which a part is done, or whose identity another file has by now. One that a lock, the
  version control system or a busy tree refused stays, however often. The refused undo of a deletion says that the
  deleted files are in the Recycle Bin, while they are there. Reverting or closing a document takes its steps out of the
  history. The history ends with the editor.
- **A command of which only a part was done**, because somebody changed a file meanwhile, says so behind what it did not
  do: "A part of it is done". Its undo takes back what nobody else has changed. Where nothing of that kind is left, the
  line says that the part "cannot be undone" and why, and the history has no entry for it. One that stopped halfway (a
  full disk, a crash) has to be finished or ended first, with "Retry" or "Abandon" in the Asset problems panel. The
  edits that were made to an open document since then stay.
- **During Play** the edits of assets are kept when you stop; the changes of the world are not. The editor says so once.
- **Closing the editor** waits until no command waits or runs: "Finishing: Moving 3,000 assets: 1,200 of 3,000". "Close
  now" drops what has not begun, the other files of a "Save all" or a "Fix all safe" too: no journal has it, so the next
  start does not do it either. Unsaved documents are asked about all the same. Then the editor waits only for the operation
  that is writing at that moment, however long that takes. It goes on drawing meanwhile, with the same line without the
  button, and ends when the operation has. Nothing else keeps it, not a build, an import or a scan either. Nor does an
  operation that waits for git at that moment: it stops where it is, and the next start goes on with it, as with one that
  did not end because of a crash ("An operation of the journal").

### What each command writes

Every file is written, moved or deleted together with its `.meta`, as one operation of the journal ("An operation of the
journal"). "Undo" says whether the command is an entry of the history. A **part** of a file, in the menus, the messages
("part of Sponza.gltf") and here, is a sub-asset of it: a mesh, a material or an image of a model.

| Command | What it writes | What refuses it | Undo |
|---|---|---|---|
| **Create**: a material, a data asset, a data table, an input action, an input action map; "Open folder rules" in a folder that has none | the `.frt` document with its `.meta`; the folder's `Assets.yml` | a name that is taken there, in any case; one that not every platform takes, that is too long, or under which the file would be no asset | yes |
| **New folder** | the folder | the same | yes |
| **Import...**, and files dropped from the Explorer | copies of files and folders from outside the mounts, a glTF with the files that it names beside it, each asset with a `.meta`. A `.meta` that lies beside the file outside comes along; a GUID in it that is known here, or that the id ledger has retired, is replaced by a new one. A file that nothing imports is copied all the same, and named afterwards, since it is no asset | a taken name, until somebody chooses "Keep both", "Replace its contents" or "Skip"; for its line alone a URI that leaves the glTF's folder, or a broken `.meta`. Nothing is replaced behind a link | yes |
| **Rename**, **Move** | the files at their new place, with their metas, companions and rule files. A meta keeps the old path (`FormerPaths`), a primary asset's also the old name (`FormerNames`); a path or name that comes back leaves its list. No referrer by GUID is written | a taken name; a folder that would change in case alone; a move to another mount (duplicate it there); a place where the asset would be none | yes |
| **Duplicate** | copies with GUIDs of their own, under the next free name (`Rifle_1`). What the copied files say of one another, by GUID, path or name, they say of the copies | a place that this process does not write | yes |
| **Delete...** | nothing: the files go to the Recycle Bin with their metas. A file beside an asset, or in a folder below it, that is no asset and that nothing else uses goes too, as a glTF's `.bin` does, and the dialog names it. A folder stands there with the number of its assets. Assets stay, also those that only the deleted one used, as a model's textures. Who uses what goes is named and left as it is: a reference leads to nothing then (`REF001`), and so does a use in the source code (`REF008`); of an image that a glTF names, its importer reports it. Where the id ledger leads on from what goes, or another asset had its name or path before, a reference leads to the asset that the dialog names | a file that somebody holds open, or that the Recycle Bin does not take | yes |
| **Delete...** with "Replace with" | the second asset's `.meta`, which takes over all by which the first was found: its GUID and `Aliases`, its path and `FormerPaths`, its primary name and `FormerNames`. The first goes to the Recycle Bin. No referrer is written | two types; a part or a row that somebody refers to and that the second asset lacks or has under another id; a source file that cannot be read, since it may name what goes | yes |
| **Replace references...** | the referrers that are ticked, each reference to the first asset now to the second. The first stays | a CSV cell, the source code, a glTF's URI and a bare path or name, each listed with its line and with where it is changed | yes |
| **Refresh references** | the `path` beside each GUID, the GUID of an asset that took another one over, a row's former key: today's, in the asset and in what refers to it | an asset or a folder that is not there any more, or a selection in both engine and project. One file does not stop the others: one that cannot be read or written, that has changed since it was read, that a newer engine wrote, or that lies where this command does not write stays as it is and is named. A bare former path or name is listed, since only a person can say what it shall be | yes |
| **Extract materials...** | for each ticked `material:` part of a model a `.frt` material that holds only its `base:`, and `SubAssets.Remap` in the model's meta. The model looks the same until somebody changes the file. A material without a name gets its number (`Sponza_3.frt`) | a part that has its file already, the material that the engine adds to a model without one, a model whose parts are not known yet | yes |
| **Confirm rename...** | `SubAssets.Renamed` in the meta of a model or a CSV table: the old label leads to the new one, and the part's lines in `SubAssets.Remap` and `SubAssets.Overrides` go along. A part that has its first name again needs no line, and its line goes | a `.frt` table: its rows keep their id with a `$id` pin | yes |
| **Rebuild every time** | a new `RebuildNonce` in the meta | a meta that a newer engine wrote | yes |
| **`Drop <name>`**, the fix-it of `NAME003` | the asset's `.meta`, without that former name | a name by which a file still finds the asset, that a file or the source code still says, or that a file which cannot be read may say. The message names the file | yes |
| An **edit** of a field, in the inspector or by a fix-it of the Asset problems panel ("Clear", "Drop the field") | nothing before the document is saved. A fix-it saves it at once, unless the document has other unsaved changes | a document that is read-only ("The inspector") | yes, in the open document: the file changes with the next save |
| **Save**, **Save all** | the canonical bytes of the document | a file that changed on disk since it was read: "Revert" in the inspector takes that version | no |
| A repair of the lifecycle in the Asset problems panel: those of `META001`-`META009` and `VCS002`, "Pin row"; "Fix all safe" | what the lifecycle writes ("The meta lifecycle's runtime") | what the version control system refuses | no |
| A repair of a use in the source code | the GUID and the path in the `FRT_ASSET`, no other byte of the file | a file that changed since the scan, a read-only one, a use that no GUID can name | no |
| **Rebuild**, **Retry build** | nothing under a content folder: the build's output in the derived-data cache | an asset that nothing builds here | no |
| **Edit source**; a check-out | nothing: both ask the file's own version control system, and add the half of a pair that is not tracked. Edit source then opens the file with the program that the system has for it | the refusal of version control, in its words, and then nothing is opened; a program file, which would be started | no |

More on some of them:

- **A file that the engine writes keeps no `#` comment**, whether it is a `.frt` or a `.meta`: a rename or a move takes
  them out of an asset's `.meta`, where the old path is noted. A command, as a verb too, names the files that lose
  comments, in its dialog or with what came of it; a save does not. What shall stay in a document stands under
  `$note`. An undo brings back the file that was replaced, with its comments; that of an edit does not.
- **Moving what is used by its path.** Whatever names a moved file by its GUID goes on finding it, and so does a file
  that names it by its path, as a glTF does its images: the old path leads to the asset, whose `.meta` keeps it
  (`FormerPaths`). It is a glTF that moves without its images that loses them, since it looks for them from its new
  place. The dialog of a move names both: the files that use by its path what moves, and those that would stay behind.
  "Move together" takes all of them along, what those name in turn, and so on, and it says beforehand how many files
  that is; "Move anyway" moves only what was chosen, and stands alone where nothing but the source code uses it. The
  dialog of a rename names the users too, and has "Rename anyway" alone: they keep working through the old path.
- **Copying what uses files by their path**, as a glTF, into another folder asks the same, with "Copy together" and "Copy
  anyway": the copy looks from its new place for what it names. A file that is no asset, as the glTF's `.bin`, is copied
  with it in any case, as a move takes it along, and one that is there with the same bytes already will do: for that alone
  the plan reads such files, where their sizes are the same. A copy beside its original shares those files with it, also
  one of several that are taken to a folder where it lies already, and what uses the original goes on using that.
- **What can come along**, with a copy or a move, keeps its place to the rest of it. So nothing does into a folder that
  holds a part of it already, nor where a folder would go into itself, nor what is found only by a path that it had before
  it was moved: a note names the file, and `--together` is refused with the same words. Where everything is found without
  it, nothing has to come along and nothing is asked, and `--together` does what the verb does without it: an image that
  had been moved away goes back beside its model alone.
- **In the middle of a merge** a `.meta` or a `.frt` document has the lines of both sides, and either may be right. No command
  writes or moves it, nor the asset that it belongs to, nor a folder around the two: "Rock.png.meta has merge conflicts:
  resolve them first". Of a document in that state the `.meta` can still be edited.
  What else was chosen goes on, the command is called by it, and a note names what was left out; a verb ends with exit code 1
  then. "Replace with" does nothing at all while one of its assets is in that state. "Delete..." takes such a file too. A
  document or a rule file in that state is reported with the line, "has merge conflicts (line 12)", and not with what its
  parser makes of it.
- **What cannot be read** may use anything: a document in the middle of a merge or with a mistake in it. "Delete...",
  "Replace with" and "Replace references..." name such documents beside the users that are known ("1 document cannot be read,
  so what it uses is not known: Chimney.frt"), and "Delete..." says no more than "Nothing that can be read uses it" then. So
  do the verbs, `refs` and `referencers`.
- **"Replace its contents"** on an import leaves the asset that is here who it is, and what comes with the file refers to
  that one.
- **Rebuild** builds an asset once more from the inputs of now, a model's import first, and compares every value with the
  stored one: "identical", with the time in the builders, or `BUILD002` and the new output, which takes the place of the
  stored one for everything that read it, or that there was nothing to compare with. A Rebuild that fails changes nothing,
  and one that cannot start says why. Several parts of one file that are rebuilt together share one import.
- **Rebuild every time** puts the nonce into the key of every step of the file; taking it out finds the earlier output.
- **Two extracted materials of one model** can replace each other.
- **Confirm rename** applies `SubAssets.Renamed: { <new>: <old> }` as one map: names may move on or change places, and the
  order of the entries means nothing.
- **A command that takes an id or a name away** ("Replace with", dropping a former name, `prune-aliases`) waits while a
  source file cannot be read or while an open document is unsaved that may still say it. Its redo looks again who uses
  what would go, and is refused while somebody does. With `Safety.IdLedger` on, a former name that only the ledger keeps
  goes with its asset: it finds the one that took over, and after an undo the old one again. An undo takes nothing out of
  the ledger, and the names lead home all the same, since the metas are asked first.
- **An old GUID or path of an asset that another one took over** is good for references, not for commands: "Delete",
  "Move" and the like say what it was made into and do nothing.

### An operation of the journal

Every change of files that belongs together is one operation (`Assets/Meta/OpJournal.h`): its steps are planned first,
written to `Local/Assets/OpJournal.log` and flushed, and only then run. A step writes a file (its bytes are in the
journal), copies one, moves one, sends one to the Recycle Bin, makes a folder, or removes a folder that is empty. After
a crash the next start finishes the operation; each step can run twice without harm.

- **What a start does not finish.** The journal notes each step that was done. When one of them is undone at the next start
  (a file that was moved is back at its old place, one that was deleted is there again, one that was written holds what it
  held before, or a new file is gone), somebody has put the tree back in the meantime, by `git reset --hard`,
  `git clean` or a switch of branches, and finishing the operation would undo that. So the operation waits for a person:
  "Retry" and "Abandon" in the Asset problems panel, or `assets fix --retry` and `assets fix --abandon`. A moved or copied file
  that is gone may still have its second name in `Local/Assets/Undo/<operation>/` (below), and what the operation has written
  is in the journal. An undo that was interrupted looks for such a file in the folder of the operation that it takes back as
  well. No start and no later operation puts such a file back, since you may have deleted it yourself; "Retry"
  and "Abandon" both do, with the folder that it was in, unless git has it in a stash. A file that somebody else has put in
  its place stays.
  Whether a file is back at its old place may be seen only by its contents, and files are large. So a start compares them
  once: the reason stays in the journal, and the operation waits for "Retry" or "Abandon" also when somebody has put the
  files right since. One whose files are only gone, and in no stash, is finished by the first start that finds them all again.
  An operation that only writes the metas of new files asks nobody: what is gone of it is made again where its file is still
  there.
  A file that was only saved since is no such sign: it stays as you have saved it, a copied or imported one with its `.meta`.
  The notes are not flushed, so a power cut may lose the last ones: then
  the operation is finished, as is one of an engine that notes nothing.
- **A deletion that was interrupted.** A file that it had not come to, and that somebody has taken away since (`git clean`),
  is put back from what is kept for the undo, with its folder, and goes to the Recycle Bin like the others, at the next start
  too. So does one that is taken away, or replaced, while the deletion is at work. "Abandon" puts it back and leaves it there,
  a `.meta` only beside its asset: that of an asset which is in the Recycle Bin already goes there too, and one that was
  deleted comes back when git has brought back its asset alone. When the Recycle Bin does not take a file, it stays at its
  place and is named.
  While a stash has such a file, the operation waits for `git stash pop` like any other. When any file is again where the
  deletion had taken one away, whatever it holds (`git reset --hard`), nothing is deleted a second time: the operation waits
  for a person. A file that is at its place with other bytes stays there, and what was kept of the deleted one goes to the
  Recycle Bin: "3 files that had changed are in the Recycle Bin as they were before" (in the log when the editor closes
  meanwhile). A start that finished an operation and
  left files as they were says so as a warning, whose "Details" name them.
- **A copy that was interrupted.** A copy is written into a file of its own beside its place first,
  `.<operation>-<step>.tmp`, and gets its name when it is whole. The `.gitignore` of a project names such files, so the
  `git clean` that takes an original git does not know leaves the copy of it alone. Before a start, "Retry" or "Abandon" does
  anything else it looks at these files. One that is whole, while the original is gone or holds something else, is the last
  of its kind and gets the place that it was made for, and a second name in `Local/Assets/Undo/<operation>/` before that, so
  that it comes back when a command which is still at work takes it from there. When there is another file at that place by
  now, that one stays, and the copy is kept in that folder and named, like every file that is nowhere else (below). While the
  original is there as it was, or a stash has it, "Retry" copies it anew and "Abandon" deletes the copy, as both do with one
  that is not whole. "Abandon" looks once more for that when no command is at work any longer.
  An operation that gives up before its first file, since another program holds what it was to replace, keeps such a copy in
  the same way.
- **What a step expects.** A write or a copy says what its target holds (nothing, or bytes of a hash), a move or a
  deletion which bytes the file has. What is different is left as it is. When that shows before the first write, the
  whole operation is planned again. At the very moment when a file is replaced it still has to be the one whose
  bytes were compared, by its identity, size and time (`platform::WriteFileIfUnchanged`), and one that another program is
  writing is waited for about a second.
- **What is asked before the first write.** Whether each file that is moved, replaced or deleted can be opened for that
  now; whether the volume of each deleted file has a Recycle Bin and the file fits into it; whether a new path is short
  enough for the Recycle Bin (259 characters on Windows); whether the operation fits into the journal. One "no" refuses
  the operation and names the file. A file whose path is past the limit already may be moved, and gets its meta.
- **While it writes** no scan of the registry begins, since one would find assets gone that are only on their way. The
  operation asks for a scan of all its folders when it is over, and those that waited are put in order with them. So the
  browser shows nothing of a long operation, nor of another change on disk, before its end; the status bar counts its
  files, one by one. Before the first step it looks at every file that the operation is about: "checking 3,000 files".
  Behind its last file an operation writes the `.meta` files that change, those of moved assets with their former paths, and
  a copy writes those of the new files before its first one. Each is on the disk before the next one begins, so thousands of
  them take as long as the files do. When they take longer than a second, the line says so: "Renaming Tiles to Bricks: 3,000
  of 3,000, writing .meta files: 812 of 3,000".
- **A git command beside a running operation.** `git stash -u` lists the files that git does not know, stores them and then
  deletes every such file that is there by then, also one that an operation has moved in the meantime and that is not in the
  stash. So the operation looks at git before each file. While git is at work it waits, for half a minute at most. If its
  files are as it left them afterwards, it goes on without a word: most often it was only the `git status` of a code
  editor. If git has changed them, it stops where it is. It moves nothing back, and nothing goes on with it by itself:
  "Retry" goes on with what is there then, "Abandon" ends it. The line of the commands says in numbers what is where ("Git
  changed files while they were being moved. 149 of 400 files are in RockX, 5 that Git had removed were put back"), "Details"
  has the names of the files that git took, and the row in the Asset problems panel begins with a sentence that fits a narrow
  panel ("Git changed files of a move"). A deletion that git overtook before its first file has done nothing and is over: "Git
  changed files while they were being deleted: nothing was deleted; 400 files are in Git's stash".
  No file is lost: one that git deleted without having it gets its place back from a
  second name that every moved or copied file has in `Local/Assets/Undo/<operation>/`, one that the operation has written is
  written again, and what is in the stash comes back with `git stash pop`. An asset and its `.meta` get their second names
  together, before the first of the two moves, and come back
  together: an asset without its `.meta` would be a new one to everything that refers to it. Where git has put the asset
  back at its old place, its `.meta` belongs there too, as it was before the move. A `.meta` that the operation has made where
  none was, for a copy or an import, comes back only beside its asset. Only a file whose very bytes the stash has
  counts as being there, whether git took it with `-u` or after `git add`, as GitHub Desktop does: one that git stored before
  you changed it is put back. So is a file that git knows and
  that you had changed since the last commit: git has put the committed one at the old place, where it stays, and yours comes
  to the new one. A file that the operation has written where none was counts by its name: whatever the stash has of it
  is that file, or what you have made of it since. What you delete while the operation waits stays deleted. If git was
  at work within the last second before an operation, or during it, the operation waits for another second at its end,
  in which such a command would show itself, however often a code editor asks for the status meanwhile, and in any case
  it looks at its files once more behind the last one. Only the metas that new files get are not waited for: each is an
  operation of its own, and one that git takes is made again. A file that another program saves during the operation, in
  place or anew, is no reason to stop.
  When a move fails and goes back, it is looked after in the same way. What this cannot cover: a disk without second names
  (FAT, some network shares), and a tree so large that git needs longer than a second to list it. Nor `git clean -x` and
  `git stash -a`: they take ignored files as well, and so the folder with the second names. And a git that runs in WSL on this
  drive is seen only by its lock files, so the last files that it takes may go after the operation has ended.
- **While the stash holds files of an operation**, "Retry" is refused, since it would finish without them: "150 of 400
  files are in Git's stash: take them out first (git stash pop), then retry". Also where nothing seems to be missing: of
  files that you had committed, git has put the committed ones back at their old place, or where the operation had written,
  and to do that work anew would keep `git stash pop` from giving back what it has. And of files that a move had not come to
  yet: once it was finished without them, a half of an asset would come back alone. Once the stash was popped or dropped,
  "Retry" goes on with what is there. When nobody was there to see it, because the editor had been closed beside that
  command or had crashed, the next start looks once. The row in the Asset problems panel says that files were in the stash
  "when it was looked at last", without a number, since it stands there while files come and go; "Retry" looks again.
  "Abandon" waits until git has come to rest, too, and says "Git is still changing files: try again when it is done"
  when that takes longer than half a minute.
- **A lock that git left behind.** A git that crashed leaves its `index.lock`, and nothing tells that one from the lock of a
  command that is at work. When it stays for longer than half a minute, or for as long as a start waits, the reason names it:
  "If no git is running, delete 'P:/Game/.git/index.lock'". The engine never deletes it.
  A round of repairs that had to wait for so long ends there, and
  what is left of it comes with the next one.
- **A version control system that does not add the new files** does not stop the operation: it is done, and `VCS003` names
  the first file and the number of the others, with the system's own message.
- **An operation that cannot be finished** is listed in the Asset problems panel with its reason. "Retry" puts back what git
  took of its files and runs the rest of it. When something else keeps it from the end, a file that another program has
  open, the row gives that reason from then on.
  A file that is gone, or that somebody has changed, is left as it is and named. "Abandon"
  ends the operation where it stands: it puts back files that got lost on the way, writes nothing else and lists the steps
  that were not done. A file that has no place to go back to is named with the reason and with its second name, and the
  operation goes on waiting. What is in a stash cannot be joined: "After "git stash pop", 2 assets will stand apart from their .meta"
  says how many that will be, and whoever takes the files out first and abandons then has none.
  Afterwards the line of the commands names the operation, and says in numbers what is not as it
  wanted it: "Finished: Import 200 files into Bulk. 3 files are missing.", "Ended: Rename Rock to RockX (400 files). 2 files
  are both at their old place and at their new one, 251 were not moved." The verb `assets fix --retry` says "Finished the move
  of /Project/Rock to /Project/RockX (400 files): 3 files were left as they are".
  While one waits, nothing else is written in that root. A journal that a newer engine wrote is left alone, and nothing is written in
  that root until that engine has finished it. A journal that is damaged in the middle (whole records behind one that
  does not read) stops the writing too: look at the files, then abandon the operation. Nobody can list what it had not
  done.
- **An asset and its `.meta` at the end.** However an operation ends that was interrupted or that something came between, it
  looks at each of its assets once more. A `.meta` goes to where its asset is: from the other place of the move, or as the
  operation had written or kept it. When the asset is at neither place, or whole at the other one, a `.meta` that the operation
  had written, moved or put back goes to the Recycle Bin, and "Details" name it: "3 .meta files are in the Recycle Bin, because
  their files are gone". A `.meta` that you have saved since stays, a file that you have made where a moved one had been does
  not get its `.meta`, and where the stash has the one half nothing is done to the other. An operation that is abandoned, or
  that refuses with nothing written, makes no new `.meta` for a file that it had not made.
- **Finished later.** A file that somebody saved or put there in the meantime stays as it is, and the outcome names it
  with the reason. When the meta that was to take an identity over is one of them, the file whose identity it is stays
  too, in a redo as well. An operation that was refused with nothing done is never run later.
- **The files kept for an undo.** Before a command of the editor replaces or deletes a file, it keeps the file in
  `Local/Assets/Undo/<operation>/`, as a second name of the same file where the file system can, which costs no space,
  else as a copy. The undo is an operation like any other, so a crash in the middle of it is finished too. It never
  takes later work away: a file that was saved since makes the undo refuse, by name, with nothing written. What is kept
  goes when the process that owns the project starts or ends, but for what an unfinished operation needs. A folder that has
  the only copy of a file stays as well, however the operation ended that git or somebody else had disturbed: `only-here.txt`
  in it names the file and its place, and every start says so, in the log and as a warning among what it has left, until the
  file is somewhere else or the folder is deleted; `validate` and `fix` print the same row. It names a file before a `.meta`
  and says how many of each there are: "'Local/Assets/Undo/<operation>' stays: it has the only copy of
  'Content/Rock/a.png' and 3 more, 2 files and 2 .metas in all". A copy that somebody has saved over is no such file while
  the original is there. Nor is a `.meta` whose asset has one that says all of it: the same GUID, the same settings, and
  every place, name and GUID that the asset had before; that it was where it is, or was called what it is called, does not
  count. A comment in the kept one does count. The line of the command says
  it too, "1 file as it was before is nowhere but in 'Local/Assets/Undo/<operation>'", and its "Details" name each
  file. An undo that is asked for a second time keeps its files in a new folder and leaves that one as it is. A
  program that writes into the file in place changes the kept one with it; the undo finds that by the hash and
  refuses. When that is then the only copy, it is named with its place like the others, and the words are "as it was
  saved last". Of what an operation was to copy they are "1 file that was to be copied is nowhere but in ...", since the file
  that it was to replace may be at its place as it always was.

### References that lead nowhere

- **The three codes.** `REF001` is a declared reference that resolves to nothing. `REF005` is one whose asset is there
  without the sub-asset it names. `REF006` says that a reference still leads to its asset, but through a former id, path
  or name, or through a key that a row had once. All three are the registry's, made at the commit that breaks the
  reference and taken back by the one that repairs it. They stand on the record that refers, at the field that does.
- **Not before the initial scan is over.** Until then a missing file may only be unread, so the registry holds the three
  back and computes them once, at the scan's end (`CRegistryStore::CompleteInitialScan`): one revision when there are any,
  none otherwise. A start from a snapshot does the same, since no snapshot stores a registry problem. A row that its table
  lacks (`REF002`) does not wait: the table is there.
- **What gets no `REF001`:** what an importer reads by path itself (`Build | Path`, a material's old texture path; the
  importer reports it), and text in a file without a schema that only looks like a reference. A reference by a primary name
  waits while records are there whose type is not known, because the game's module is not loaded or does not build, and no
  type that is known gives names of its kind: it is judged when the types are back.
- **What a model needs beside its own file**, a glTF's buffers and images, is no reference that somebody can point somewhere
  else, but the model cannot be built without it. `validate` and the Asset problems panel look for these files on the disk
  (`FindMissingCompanions`, `Assets/Meta/Validation.h`) and give the model a `REF001` for each that is gone, before anything is
  built. The failed build of the same model then has no row of its own for that file.
- **Where it was.** For a reference by id the message names the place that the asset's tombstone keeps, and beside it the
  path that the reference holds when that is another one: a move rewrites no reference. With no tombstone the path in the
  reference is all there is, and the message says that it comes from there.
- **By a primary name** the message says when several assets have the name (`NAME001`) or had it before (`NAME003`): then it
  leads to none of them.
- **What gets no `REF005`:** a sub-asset of a file whose labels are not known, because its export has not run
  (`LabelsPending`), its importer is not available or its import failed. The reference is checked when the labels come. The
  registry keeps an id as the hash alone, so for a reference by id the message has the label only while the editor that saw
  the sub-asset go runs; else it points to the label that the document holds beside the id (`sub`).
- **An image of a glTF that lives in a file of its own** has an `image:` entry in the model without a build. A reference to
  that entry is `REF005`, and the message names the image file: refer to the file, or, when it is missing or no importer
  takes it, there is nothing to refer to yet, which the message says. An image embedded in the model is an
  asset of the model's like any other.
- **Candidates.** `FindReferenceCandidates` (`Assets/Registry/ReferenceCandidates.h`, dev builds) says what a reference
  may have meant: another asset at its very path, then one that was there once (`FormerPaths`), then one with the bytes
  of the file that is gone (its tombstone keeps their hash), then one with its file name; only assets of the type the
  field takes, and for a sub-asset or a row the one of that id, label or key. A name or bytes that more than eight such
  assets have (an `albedo.png` in every folder), or more than a hundred files of any type, give no candidate. The
  message of `REF001` names the first of them, and is made again when an edit changes which one that is. For another
  asset at the very path it asks after the `.meta`: the file has another id than the reference holds, as after a `.meta`
  that was not committed.
- **An id of a sub-asset that the registry does not know waits.** A reference by id carries a hash, so the engine finds
  the file through the documents that name the id. While that file's labels are pending, a request for the sub-asset
  stays Loading and asks for the export, and so does an asset with a hard reference to it; a blocking load waits for all
  of it. When the importer is unavailable (`IMP010`) or the export fails, the load fails with that text. A bundle never
  fails for one of its members: a request for primary assets leaves such a sub-asset out, says why in the log, asks for
  the export and takes the sub-asset in when it comes. An id that no document in the project names (a constant in the
  code, a console command) is an unknown id at once.
- **An asset that was consolidated twice.** An id that leads to an asset which was itself consolidated away leads on to the
  one that is there, through metas and the id ledger alike, in the editor and in a package: at most 32 steps, and a circle
  leads to nothing. A sub-asset or row goes with its asset, from one to the next: it is the one with the same part of the id
  in the asset that its own was made into, unless a line of the ledger says what became of it there, and then that one. An id
  of an asset that is there is always that asset's: when it lacks the row, nothing else answers.
- **Naming** (`NAME002`). `Validation.Naming` in a rule file lists `{ Type: <type>, Pattern: <glob> }`, matched against the
  file's name without its extension, in any case. The deepest rule file above an asset that names its type decides, then the
  project's or plugin's own, then the engine's; in one file an entry for the asset's own type goes before one for a base of
  it, and several for one type are alternatives. Sub-assets and rows are not asked. Only `validate` and the Asset problems
  panel check it.

Known limits of the registry:

1. For each target the graph keeps one path hint, and which of several depends on the order of the edits.
2. A record that passed its checks without the thing it names is not looked at again when that thing appears.
3. A record that failed on an id which the id ledger leads to a missing row is analyzed at every start. A reference to a row
   that its table never had, and an entry of the ledger beside an alias in a meta, each cost one needless analysis.
4. No journal holds the id ledger, and the engine's and the project's journals are replayed one after the other. After a
   crash a record may therefore keep a pass that no longer holds until it is analyzed again.
5. A record that passed in the snapshot itself is not analyzed again when the plugin of what it names is missing at the next
   start.
6. Of two files with one GUID (`META003`) a lookup finds only what the first one has.
7. A validator's lookup by primary name returns 64 bits of an id, and one that finds nothing reads every alias.
8. Two files whose paths differ only in case (`PATH001`) may resolve differently after another order of the same edits.

### Build problems, and building once more

- **Build problems** are listed for as long as the build fails, with the severity that the folder's `Validation:` gives
  them, each at the asset that it is about: an asset that fails on an input says which, and the input says why. They end
  when the source, an input or an input's output changes, and are never stored on their own; `validate` does not list
  them. An unsaved edit that does not build is one too while the last good output is used; it is built again when
  something else is mended. No rule changes the severity of `IMP012`. A document in the middle of a merge has the one row that
  names the line of the conflict, and no "Retry build": nothing can be built of it before the merge is done.
- **"Retry build"** builds what failed or crashed once more; a step that crashed is not tried again by itself.
- **Another Blender.** "Set Blender location..." checks the program first (its name, a version that the bridge takes, the
  glTF exporter), then saves it in `Local/UserSettings.ini`, and it is used without a restart. Exports that wait or have
  failed run with the new one, or fail with `IMP010`. The one that runs ends under the old one, and if it fails, the new
  one is asked.
- **A renamed part of a model builds under its new label**, a `material:` part too, however its line in
  `SubAssets.Renamed` chains with others.

### What the source code names

Game code names an asset with `FRT_ASSET` (`Assets/AssetRefConst.h`), and no registry edge says so: the source scanner
(`Assets/Meta/CodeUseScan.h`, dev builds only) reads the C++ files of the project's `Source/`, or of the engine's
`Core/Source/` for the engine (`--engine`; the editor's table has both when it may write the engine's metas). It reads
tokens, not C++: a use in a comment, a string or a raw string is none, one in an `#if 0` is one, and an argument that is
no string literal (a named array, a macro's parameter) is not found. **Neither is a path in a plain string literal**:
whoever deletes or renames an asset is told so. No link is followed, and a file in UTF-16 that has the macro in it
counts as one that cannot be read. `Assets/Meta/CodeUses.h` says which asset a use leads to and what is wrong with it:

- `REF008`: nothing. No asset has the GUID, or took one over that had it (whatever the path beside it leads to: at run time
  a constant with a GUID resolves by it alone), or a path alone is no asset's and was none's;
- `REF010`: an asset, by its path alone, also behind a GUID of zeros;
- `REF006` (info): an asset, by a GUID that it took over or beside a path that is not its own any more.

The messages have the GUID to write, or say why there is none yet: the asset has no `.meta`, two files have one GUID
(`META003`), or it is a sub-asset or a row, which the macro cannot name by a GUID.

In the editor `CodeUses_T` keeps the table (`CAssetStage::GetCodeUses`): the files are read on a worker, one again only
when its size or time changed or another file took its place, one that is being written a little later, and nothing is
cached on disk. `validate` and `fix` report the three codes and warn of each source file that they cannot read, and so does
the Asset problems panel, of a file that a second scan could not read either; `validate --staged` those of the source files
the commit holds and of the assets it changes. The cook stops on `REF008`, on `REF010` when `Cook.PathLookup` is false, and
on a source file it cannot read, whatever `Validation:` says; everywhere else that list sets the severities.

The fix-it of `REF010` and `REF006` (`AssetCommandKind_E::PinCodeUse`, `scan-code --fix`) writes the right GUID and path
into the macro and no other byte of the file, while the file still has the content that the scan read; a read-only file is
refused. Where the GUID is right already, only the path is written, and the button and the line of the commands say so. It is no operation of the journal and has no undo here: undo it in your code editor. A use that no GUID can name
(yet) stays as it is, and so does one of `REF008`: what that shall name only a person can say.

### How a reference is rewritten

The one rewriter of references is `RewriteReferences` (`Assets/Meta/ReferenceRewriter.h`). Whatever changes a reference
in a YAML asset or a meta uses it: the dedupe's new GUIDs (in a document's `$asset` and a meta's `SubAssets.Remap`), the
hints that `migrate` refreshes, and every command on references. It works on the document's tree, without the types: a map
with `$asset`, and its `sub`, `row`, `id` and `path`. A change is of one reference (this GUID with this sub-asset or row
becomes that) or of every reference to an asset; a reference is changed once, so two assets can change places; a hint is
refreshed where there is one and never added; a `$note` is not looked into. It names what it had to leave: a malformed
reference to the asset, a new target that no reference can say, or a hint that is no text.

### Version control status (`Assets/Vcs/VcsStatusTable.h`)

The editor knows the state in version control of every file of every mount whose provider is not None: `clean`,
`modified`, `added`, `deleted`, `untracked`, `conflicted`, `openedbyother`, `locked` (by somebody else) and `outofdate`.
Git gives the first six; the last three are for a server that knows who works on what. `VcsStatusTable_T` keeps them
(`CAssetStage::GetVcsStatusTable`), a state for the source and one for its meta.

- **When it asks:** once when a mount's provider is found, then after a settled batch of the file watcher, when the
  window gets the focus, and after a command of the editor wrote. It waits until the registry has looked at what changed,
  so a new file is asked about too, and asks at most once per `[AssetsEditor] VcsSettleMs` (1500) and mount. While git
  rewrites the tree (a checkout, a step of a rebase) it waits until that is over. A commit made in a terminal changes no
  file of the content, so its letters go when the window next gets the focus after the commit has ended, or a file changes.
- **What it asks:** one `StatusOf` per mount with all its files: sources, metas, rule files in the folders of the content,
  and the files that went away lately (those alone can be `deleted`). The mount's own `Config/Assets.yml` lies outside of
  the content and has no state here. The engine's files are asked of the engine's own repository, a submodule too.
- **It never waits.** The question runs on a worker, and until the first answer nothing is known and nothing shown. An
  answer that a newer request has overtaken is dropped and the question put again, but never two in a row; one that comes
  while git rewrites the tree always is. When the provider refuses, one warning in the log says why, what was known stays,
  and the question is put again by itself: after 2 times `VcsSettleMs`, then 4, 8 and so on up to 64.
- **`VCS003`**, one half of a pair tracked and the other not, comes from the same answer, so the Asset problems panel asks
  no provider itself. `assets validate` has no table and asks once.

**The state of an asset** (`VcsStatusTable_T::FindAsset`) is that of its source and its meta together, since an import
setting or a label changes the meta alone: a conflict, a lock or a file open elsewhere in either half, else the source's
state, and `modified` while the source is clean and its meta was changed. A meta that is not tracked beside a source that
is does not count here: that is `VCS003`. `Find` gives the state of one file.

**In a query** `$Vcs` is that state, for a sub-asset or a row its file's, and `vcs:modified` and `-vcs:modified` are other
spellings of `$Vcs=modified` and `$Vcs!=modified`. A file whose state is not known matches neither of the two. A query
lists what is there, so `vcs:deleted` does not find the files that are gone, and a note says so. `$Vcs in (added,
modified)`, `order:$Vcs` (by the state's name) and the column `$Vcs` work as with any system column. Where nothing is
known - in `FRT.bat assets query`, which asks no version control, and in a mount without one - the term matches nothing,
and a note says so. A runtime query and `query --cooked` refuse it with `COOK004`: a package has no version control.
`vcs` is a reserved key, as `ref` and `label` are: a text cannot name a tag called so.

Code gives the states beside the view: `CompileQuery(view, query, table->GetSnapshot(), compiled)`. The compiled query
keeps the snapshot, so whoever shows its result compiles again when `UsesVcsStatus(compiled)` and
`VcsStatusTable_T::GetRevision` moved.

**The terms of a query text**, for whoever draws them (`Assets/Registry/AssetQuery.h`): `SAssetQuery::Parse` with a list
fills it with one `QueryTermRange_D` per term, option and group, in the text's order: its bytes, the group it lies in and
which `or` alternative of it. `CutQueryTerms` gives the text without some of them, together with an `or` or a group that
has nothing left, and the others as they were written.

### The Content Browser

`Editor/Source/ContentBrowserPanel.h` puts it into the editor; what it draws is `UI/Assets/AssetBrowser.h`
(`ui::AssetBrowser_T`), and what it decides without drawing is `Assets/Browsing/` (`FolderTree.h`, `BrowserList.h`,
`BrowserActions.h`), so Core-Test checks both without an editor. Left is the tree of all mounts and folders, each with
the number of assets below it; right are the folders and assets of the folder that the breadcrumb names, as tiles or, at
the slider's left end, as a list. The README's table of the editor's keys has its keys.

- **The folder stands in the breadcrumb alone.** An empty search field asks for `dir=<folder>`: that folder, with its own
  folders first. Any text searches it and everything below (`dir:<folder>`), and each match says where it lies. A `dir:`
  that is typed as a term of its own moves into the breadcrumb with Enter, or when the field is left (an `or` may come
  after any word, so not while it is typed); one inside `or` or in brackets stays, the breadcrumb says "several folders",
  and nothing can be made there. "All" is above the mounts. While a search cannot be read, what the last one found stays
  listed.
- **What opens.** Enter or a double click goes into a folder, opens a data asset or a material in the inspector, and
  lists the rows of a table in the Data Browser. A file without a panel of its own, such as a texture or a model, does
  not open: "its settings are in its .meta file for now".
- **The order** is the list's own, until a search names one: `order:` comes first, and a click on a column takes it out
  of the text again. A saved search brings its order as such a term, so the list's own order is there again after it.
- **Selection is shared** with the inspector and the Data Browser (`Assets/Browsing/AssetSelection.h`). The release of
  the mouse selects, not the press, so an asset can be dragged into a field of the inspector while that shows something
  else. Keys and menus act on the pane with the focus, and only on what is shown: "3 selected (1 elsewhere, not
  touched)". The same line ends with ", files are changing on the disk..." while a checkout or another flood of changes
  goes on, which is shown once it is quiet. A command for several assets is judged by all of them, never by the one with
  the focus. Opening a folder selects nothing in it.
- **Every change of files is an asset command**: Create, Import, Rename, Duplicate, Delete, Move and the rest go to the
  command runner, which plans, asks where there is something to ask, runs them and can undo them. What cannot be done is
  grey and says why, and a key that does nothing says why too. A name is checked with every letter by the rules that the
  command applies later, and that of an asset which is found by its name (`Weapon:Rifle`) by all assets of its alias,
  wherever they lie. What a command made is selected when it is there, a new or copied folder as one thing
  (`AssetCommandOutcome_D::Assets` and `Folders`); a command that ended while the browser was hidden changes no selection.
- **Folders are known by their path alone**, so the browser follows them: a move by a command, an undo and a redo through
  what the command says it moves (`AssetCommandOutcome_D::Moved`, there from `Submit` on and true once it is `Applied`),
  one that was made in the Explorer or by version control through an asset that was in the folder
  (`Assets/Browsing/FolderTrails.h`; the folder tree names one for each folder). A folder that was there for more than a
  minute is nobody's new name. The folder that is shown, the open ones, the selected ones, a name that is being typed and
  the folder for which files are being picked go along (`FollowStep` in `Assets/Browsing/FolderSteps.h`).
- **Drags** say what the release would do ("Move 3 assets to /Project/Props", with Ctrl "Duplicate ..."), or why it does
  nothing. Nothing is moved between the project and the engine: such a drag is refused without Ctrl, and with Ctrl it
  copies. Into a folder that is read-only neither works. A copy comes to where it was let go, under its own name or the
  next free one. More than 20 assets, or a folder, go through the Move dialog; where files that the asset uses by path
  would stay behind, it names them and says how many "Move together" takes along, with Ctrl "Copy together". Files from the
  Explorer are imported; those that already lie in the project are moved.
- **The letter on a tile** is the state of the source and its `.meta` together, as `$Vcs` says it. It comes with the next
  answer of version control, at most one in `VcsSettleMs`, so after a command, and longer after a row of them, it can be
  the one from before.
- **Saved searches** are the Data Browser's views without columns, in the same `Local/Editor/DataViews.yml`.
- **What is remembered** is in `Local/Editor/AssetEditor.yml` (`EditorAssetState_D`; the table in "Snapshots, journals
  and the writer" lists it all). The folder `/` stands for "All". Folders that are gone are forgotten at the end of the
  first scan. Nothing of it is written in a scripted run.
- **"Explain settings"** shows where each import setting of a file comes from: the engine's default, a rule with its file
  and line, or the `.meta` (`Assets/Browsing/SettingsReport.h`; `FRT.bat assets explain` prints the same).
- **"Copy C++ reference (with GUID)"** gives the `FRT_ASSET` for the source code. "Copy C++ reference (path only)" gives
  the one with the path alone, which `REF010` then warns about.

The folder tree and its counts are made on a worker, once for a revision (`FolderTreeFeed_T`); the panel draws the last
one until the next is there. It polls `GetRevision()` once a frame, and its lines are copies, never record ids that
outlive a view. Content Browser, Data Browser and References are tabs beside Asset problems, also in a layout that was
saved before one of them existed. The smoke test checks what the browser finds with `type:Texture` against the
registry's own answer (`[smoke] ok the Content Browser finds ...`).

### Picking an asset, and references in the inspector

- **Ctrl+T opens any asset**: type a part of its name, Enter opens it, Ctrl+Enter shows it in the Content Browser, and
  so does Enter for one without a panel of its own. The picker (`UI/Assets/AssetPicker.h`) takes the same text as every
  other search field and lists the assets that were picked last above all others.
- **A reference is one line** in the inspector (`UI/Assets/ReferenceCell.h`): the picture, the name and the type of what
  it leads to. A click opens the picker, with only what the field takes; the arrow goes to the asset, the cross clears
  the field. An asset can be dropped on it, Ctrl+C and Ctrl+V copy and paste a reference, and Ctrl+click turns the line
  into a field for a typed name: a mount path with an optional `#label`, `Alias:Name` or `DataTable:T#Row`; "None" or
  nothing for no asset. What the field does not take changes nothing and says why.
- **A reference to something that is gone** stands in red with the path it had, "Locate", which opens the picker at what
  may have become of it, and "Clear".

### The Asset problems panel

`Editor/Source/AssetProblemsPanel.h` draws, and `Assets/Meta/ProblemList.h` (Core, so Core-Test checks it) makes, the
list: what `validate` lists (`RunValidation`, over every mount of the editor's registry, `validate` and `validate
--engine` together), and beside it what fails to build now, what the last cook left out, and operations that did not
end. A cook in a terminal is noticed within some seconds.

- **The list** is made on a worker when something that it depends on changed while the panel shows, at most once a second.
  Failed builds are asked for at most four times a second, and only while the panel shows or a fix of one is under way.
  `VCS003` comes from the status table of version control, so the panel asks no provider itself. "Run validators" makes
  the whole list again, with what the project's own validators say; a file that changed does it by itself.
- **It filters** by text (what a line says, its field, its code, the name or path of its asset or file), severity, type
  and the browser's folder, and groups by asset, or by cause where one fix helps many files ("Blender is not available",
  137 files; "Metas of the unfinished operation: Retry clears them", for the `META002` of such an operation). An operation
  that did not end stands first, then the groups with an error, with a warning, and the rest;
  within each by path, those of a cause last. A group stays open or closed as the user left it, whatever the filter
  leaves of it.
- **The buttons of a line stand whole.** Its text gives way with its end, and the tooltip has all of it. Where a narrow panel
  leaves less than about twelve letters of the text beside them, they are on lines of their own under it. Only a button
  whose file name is longer than such a line is cut, in the middle of the name, and its tooltip names the file.
- **"Go to"** (Enter, a double click) opens the asset or the row of the problem in the inspector, a table as a list of
  its rows in the Data Browser, and a source or rule file in the program that the system has for it. The inspector does
  not scroll to the field: the line of the problem names it. A Content Browser that is on the screen goes to the folder of
  what is opened. It comes to the front only for what has no panel of its own: a texture, a folder (that one is opened), a
  file that is gone (its folder). "Show in the browser" and all buttons of the line are in its menu too.
- **Each fix-it is a command** of the table in "What each command writes", so it can be undone where that says so:
  "Clear" is an edit, `Rename to <name>` a move, "Pin row" a repair (`GetProblemFixIts`; nothing is stored on a
  diagnostic). One that asks nothing is submitted at once; the line says "fixing..." until a newer list no longer has
  the problem, or the reason stands under it. A fix in a document is saved at once, unless the document has other
  unsaved changes. Several fixes of one document are made and saved one after another. A fix is refused where the field
  has another value by now, where the project no longer has the problem, where the asset that it names is gone, and
  while another file with the same id is open. When the document cannot be saved, the change is taken back, unless
  somebody edits the document as well. A broken reference that a row has from the defaults of its table is changed in
  the row. A grey button says why, and what to do about it: in a mount the process does not write (read-only, a guest,
  `/Engine` outside engine-owner mode) every command is grey. Why nothing is written there is said in the same words
  everywhere: `CAssetStage::StartUp` puts them into `SLifecycleDesc::WhyReadOnly`.
- **"Fix all safe"** does what `validate --fix` does.

| Code | What is offered |
|---|---|
| `REF001` | `Use <name>` or "Use the asset at that path", up to three assets that the reference may have meant and that the field takes; "Clear" |
| `REF005` | "Confirm rename...", or for a model's image that lives in a file of its own "Use the file". The rename of a part that the settings of the file make (`variant:`) cannot be confirmed |
| `REF002` | "Pin row", or "Clear" where the row is gone for good; for a CSV table "Confirm rename..." |
| `REF006`, `REF010` | "Refresh its references"; for a reference by a path without an id "Write its id and path"; in the source code "Write its GUID", or "Write its path" where the GUID is right |
| `TYPE003` | "Drop the field", or "Copy the line for the code" (`meta::FormerNames`) |
| `NAME003` | `Drop <name>`, the former name |
| `META002`, the asset of the lone `.meta` lies somewhere else | "Use its settings": the asset's `.meta` gets what this one says, but keeps its own former paths, names and aliases, and this one is deleted. "Delete it" where the two have the same settings, and only if they still do when it is pressed |
| `PATH001`, `PATH002` | `Rename to <name>`, a free one that every platform takes |
| `IMP010` | "Set Blender location...", once for all files that need it |
| a failed build | "Retry build", also of a part of a model alone |
| an operation that did not end | "Retry" or "Abandon". It has one row, which also names the files that wait for it to get their `.meta` or their repair |
| `META001`-`META009`, `VCS002` | the lifecycle's own repairs: create a meta, restore the verified copy, relink an orphan, rename a meta to its source's case, give a copy a new GUID (with its whole set), keep A alias B, try again what the VCS refused; for a lost meta "create it again" with its GUID or, after a meta swap, a new GUID |
| `VCS003` | "Check out", which adds the half that is not tracked. Under Git nothing is staged from the editor: the command that adds it is offered to be copied |

Shown and copied, never run: the provider's restore command for a lost meta (Git: `git checkout -- <meta>`; never after a
meta swap or for a new file an orphan matches, where it would duplicate a GUID or name a file the VCS never had), its add
command for the untracked half of a `VCS003`, and `"<engine>\FRT.bat" assets fix --engine` for a `META001` on `/Engine` in
a process that does not own it. `VCS004` is a message (`git lfs pull`).

The smoke test checks that the panel lists exactly what `RunValidation` returns with the same options (`[smoke] ok the
Asset problems panel lists ...`, which `FRT.bat verify` requires), that a `META001` on `/Engine` offers the `assets fix
--engine` command, that a read-only editor can apply none of its fix-its, that it draws its rows, the code filter, and "Go
to"; it captures the panel.

### References

View > References (`Editor/Source/ReferenceViewerPanel.h`; what it shows is `Assets/Browsing/ReferenceView.h`), or "Show
in reference viewer" in the menu of an asset in the Content Browser, has an asset in the middle, what uses it on the
left (assets and source code) and what it uses on the right, each with the field and the kind: hard, soft, row, build,
editor only, code. Entries of one file are one group. It follows the selection unless it is pinned; a double click makes
that asset the middle, and Enter opens the line that has the keyboard, a use in code in its file. Until the first scan
is complete the counts are "...", and until the source code is read a grey line says so: no use shown is no proof of
none then. "Find references" in the same menu lists the assets that use one in the Content Browser itself, as the search
`ref:<path>`, without the source code.

### The commands as verbs

`FRT.bat assets move`, `duplicate`, `delete`, `replace`, `consolidate`, `fix-hints`, `fix-references` and
`prune-aliases` make the commands that the browser's menus make ("AssetTool and `FRT.bat assets`" has their rows). An
asset or folder is named by its mount path, its path on disk or, an asset, its GUID. Where something goes is a folder
when it is one, ends in `/` or is a mount, and what comes keeps its name in it; else it is the new path, which only one
thing can have: for several, a folder that is not there yet has to end in `/`, or the verb ends with exit code 2. A path
may be typed in another case than the disk has: what is there is meant, and keeps the names that it has. Only a new path of
an asset that differs from the old one in the case of its name renames it so. An
asset goes nowhere where it would be none, as under a name without its extension, which a folder that is not there yet
has when the `/` is forgotten.

Each verb plans the command and names what a dialog would show: who uses a file that goes, what stays behind although
one that moves names it by its path, the copies that get another name. That holds nothing up: `--dry-run`, which lists
the steps too and writes nothing, is for whoever wants to see it first. It takes the writer lock like the verb itself,
so neither runs beside an open editor or with `--ci`, and an operation that an earlier run left unfinished is finished
first, before a dry run too, which a line on stderr says beforehand ("Finishing the move of /Project/Bulk to
/Project/Stock (400 files) that an earlier run left unfinished"). One that waits for a person refuses the verb; a dry run
lists its steps all the same, says that the command would be refused now and ends with 1. There is
no verb for the undo: do the reverse, or ask the version control system. Exit 0 done, 1 refused, not applied or done
without some of what was named (an asset in the middle of a merge), with the reasons, 2 for arguments that name no such
command or nothing that it can use (a GUID that nothing has or that another asset took over, which is named then, a path
where nothing is, a file of a mount that the run does not write), 4 while another process owns the mount.

`move` and `delete` say once that paths which the code has as plain text are not found, where the project has code ("What the
source code names").

Where a verb is not like the editor:

- `consolidate` is the Delete dialog's "Replace with", and `replace` is "Replace references...". `consolidate` does not
  print who uses the asset that goes; `referencers` does.
- "N file(s) changed" counts the metas and what goes to the Recycle Bin; the editor counts the files that a person sees.
- `duplicate --to` refuses a name that is taken, where a copy that is dropped in the browser gets the next free one.
- `prune-aliases` without an asset looks at every asset with `Aliases`, not at those that have former names alone.
- "Extract materials..." and "Confirm rename..." have no verb.

### Known limits

- A path in a plain string of the source code is not found, neither by a command nor by `scan-code`.
- A name written with decomposed letters (an `й` made of two characters) is not found by its composed spelling.
- "Waiting for Git" stands in the line about the commands with every version control system.
- The letters of version control may be some seconds old after a row of commands.
- `new-meta` ends with 0 when version control did not take a meta it wrote; it prints a warning.
- A document whose check-out was refused stays read-only until "Revert" in the inspector.
- A `base:` does not take a part by its native id (`sub: $<id>`): name it by its label.
- An asset that is asked for in the moment in which the registry takes in a move from outside the editor, and which is at
  no place then (a folder renamed in case alone, a move between mounts), may end in `LOAD001`.
- A `.blend` in a project that was copied together with its caches loses its parts on a machine without Blender, until a
  machine with Blender has built it.
- A lost reference has no candidate when more than eight fitting assets have the name or the bytes, or more than a hundred
  files of any type ("References that lead nowhere", which has the registry's own limits too).
- When build results are lost from the derived-data cache, an open document over a chain of lost values heals one level
  per edit; a rebuild that could not be written, on a full disk for example, ends the repair; and a step that ran only
  for another one goes on naming its last good output although that is lost.
- The static code of a game module runs before its ABI is checked, so a module of another ABI can end the host where it
  should be refused.

<!-- M11, D: open documents: interactions, groups, snapshots, metas as documents -->
<!-- M11, D: end -->

<!-- M11, H: thumbnails -->
<!-- M11, H: end -->

<!-- M11, Z: the AddressSanitizer build, the stress test -->
<!-- M11, Z: end -->

<!-- M11, A: the asset audit: eviction order, bytes by type, Unload, the placeholder cube -->
<!-- M11, A: end -->

<!-- M11, L: live tuning: the overlay of unsaved documents, `is:unsaved` -->
<!-- M11, L: end -->

<!-- M11, I: the inspector on source files, bases and sub-assets' overrides -->
<!-- M11, I: end -->

<!-- M11, T: the table editor, the Data Browser's editing, CSV. The rows of `rename-row` and `csv` go after `schema-lock`'s in both tables -->
<!-- M11, T: end -->

<!-- M11, VB: what the smoke test shows of live tuning -->
<!-- M11, VB: end -->

## The inspector (M6)

View > Inspector (`Editor/Source/InspectorPanel.h`; closed by default, docked beside the Renderer panel) or a Data
Browser row (a data asset or a `.frt` table row) opens it. So does an asset that it shows, wherever the user opens one:
in the Content Browser (Enter, a double click), in "Open an asset" (Ctrl+T), in the reference viewer (Enter, "Open"),
with the arrow of a reference and with "Go to" in the Asset problems panel. It draws the value through
`ui::DrawReflectedObject` (`UI/ReflectedObjectWidgets.h`) over a document accessor (`Assets/Editing/DataDocument.h`).

- **Edits are asset commands** of the kind `Edit` (`SAssetCommand::Target` and `Edit`, a `reflect::SReflectedEdit`: Set,
  Reset, AddKey, RemoveKey, MoveItem; `Assets/Meta/AssetCommands.h`), applied at the next frame's start. Undo
  (Ctrl+Z) and Redo (Ctrl+Y) go over the one history of all asset commands ("The queue of commands and their undo").
  Save (Ctrl+S) writes the canonical bytes as an operation of the same queue (check-out, atomic write, the operation
  journal) and never the meta; Revert reads the file again (also for a read-only document, so a refused check-out can be
  retried). A dot and a bold label mark a value the document holds; Reset deletes it so it inherits again; inherited
  values are greyed. An edit inside a whole value (a nested struct that is not `Instanceable`, a list, a keyed entry)
  writes that whole value, reduced to what differs from its C++ default.
- **Check-out.** The first edit checks the file out (on a worker); a refused check-out makes the document read-only and
  names who holds it. It stays so until Revert. A save waits for its turn behind the operations that were given before it,
  and a document that is edited in the meantime stays unsaved.
- **Read-only**: `-Assets:ReadOnly=1` and scripted runs except a smoke scratch copy, guests, `/Engine` outside
  engine-owner mode, a document a newer build wrote (`TYPE005`), a failed upgrade, a legacy material (below). CSV rows
  are read-only until M11.
- **On disk.** A clean open document whose file changes on disk is read again; a dirty one says so. One whose file a
  command moves follows it, and one whose asset is deleted closes.
- **Unsaved edits run** (decision 25): every applied edit publishes the document's tree as a transient build, which the
  running editor loads in place of the file's; it never reaches the DDC or `BuildState`, survives a game-module reload
  (re-run for every dirty document), is undone with Undo (a clean document that was built before rebuilds when its
  revision moves) and goes once the file's own build replaces it. The registry's `unsaved` overlay is M11's.
- **Materials** (M7 decision 26). A material document opens like any data asset: an edit runs the `Material` builder
  transiently and reloads the live material through the pipeline ("Materials (M7)"), and Save writes its canonical
  bytes and never its meta. A `Material.Legacy` record (a `.frtmat.yml`, whose record type is `frt.Material` too) opens
  read-only, read as that importer reads it, with "legacy material: run `FRT.bat assets migrate material-refs`, then
  `FRT.bat assets migrate documents`, to edit it" (named steps: `--all` runs neither in a root that records both);
  an edit and Save are refused and nothing is written, so a `.frt`-shaped text never lands in a `.frtmat.yml`. The smoke
  test opens Blank's `Floor.frt` (by its GUID) and checks that the inspector draws every field of `frt.Material` (10),
  read-only in place, with the live material's albedo colour (`[smoke] ok inspector: Floor.frt (frt.Material) read-only,
  10 fields ...`). On a scratch copy it edits the roughness of the second material it loaded: the unsaved edit shows in
  the live material through a transient build while the file is unchanged, Undo restores it and leaves the document
  clean, and Redo and Save write the canonical file, changed only in that key, which the Git run's `git diff` confirms.
- **A document's `base:`** (M9a decision 63). The inspector does not read `base:` layers until M11: it greys C++
  defaults as the inherited values. So over a material document whose `base:` names an asset (Demo's 30 migrated model
  materials) it shows one line above the fields, "values not set here come from <base mount path>#<label>; greyed
  values show C++ defaults, not the base's, until M11", the label read as the builder reads it; a document with no
  `base:`, a null one or one that is no reference shows no line. The smoke test checks the line over `Duck_mat1.frt`
  (`[smoke] ok inspector: Duck_mat1.frt shows 'values not set here come from ...' above its fields`) and, in every
  project, the line's reader over four in-memory documents the Material builder reads as having no base (`base: null`,
  `base: { $asset: null }`, a text base, none: no line) and over a base whose GUID no record has (the line names its
  path hint and label): `[smoke] ok inspector: no base line over 4 of the 4 documents with no base ...`.

## The Loaded assets window

The Loaded assets window (`Core/Source/UI/LoadedAssetsPanel.{h,cpp}`; the debug tools' Stats panel opens it with its
"Loaded assets" button, in the editor and the Launcher) shows the streamable manager: slots per state, open requests,
reads and bytes in flight, decodes, `CpuData` resident and budget, the soft cache, evictions, admission waits, serial
`LoadNow` calls and sync loads in gameplay with each one's first location; the load sets that hold slots with their
resident bytes; every live slot (debug name, type, state, public and private refs and pins, bytes, `ContentVersion`,
first requester), filtered by name or Failed only and sorted by slot, name, state or bytes, of which only the visible
rows are formatted; and for the selected slot its `ExplainResidency`, Retry on a slot whose build failed (the build
service's Retry, then the asset loaded again inside a loading phase; a Retry whose wait times out stops a load nothing
else holds) and, where editor data is compiled, its payload read-only (a data asset's fields, a table's selected row, a
raw file's size, a material's bridge entry (since M9a its payload), since M8 a texture's payload and its state in the
GPU pool, since M9a a mesh's and a model's; a placeholder is named as one). "Dump loaded" writes `DumpLoaded` to the
log.
The Requests section (M10) lists the open requests in issue order: number, primary assets and bundles, how many assets,
priority, state (loading with its percentage, waiting for the asset scan, waiting for a module to come back, held by
admission control, complete, complete with failures), how many assets an unfinished change is about to let go, the load
set and where the request was made. An opened request lists its assets, each with its state and the bundle and primary
asset it came by; a click selects the slot.
The window holds no request or ref of the manager between frames, only its link. The Stats panel itself shows one line:
"Streaming: N slot(s), N ready, N failed; CpuData x of y MiB". M9a's window showed the charged total (every slot's CPU
charge, a texture's or mesh's too) beside the resident figure the budget judged; since M9b (decision 9) they are one
figure, the one the budget judges: `CpuData: <x> of <y> MiB charged (every slot's CPU bytes); soft cache <n> slot(s),
<s> MiB; evictions <e>`, and the Stats panel's line shows the same.

A material slot (`frt.Material`; since M9a, decision 4) shows the material payload the slot holds: its 18 authored fields,
its texture ids with their mount paths (a renamed texture named again by its new path), `Flags` and the slot's
`ContentVersion`; the payload keeps no present mask, so the view lists the leaves that differ from `SMaterial{}`'s
defaults instead of the leaves the asset decides.

A texture slot (`frt.Texture`, M8; editor-data builds) shows a note of two lines: its `graphics::STexture` payload
(`frt.Texture: 256x128, 9 mip(s), Srgb, Rgba8Unorm, mean colour (0.027, 0.250, 0.500, 1.000); 174764 tight bytes, 180228
footprint bytes`, the mean colour also drawn as a swatch) and the installed pool's state for it, read through
`assets::ITexturePool::GetSlotState` (`GpuTextures: published; SRV 1000; 180228 bytes charged`, or `queued`, `written`,
`failed; no SRV; 0 bytes charged`, `no entry for it`, `no GPU pool is installed in this host`); a reload's shadow shows
the payload its load finalized and says whose replacement it is. The view is rebuilt when the pool's state for the slot,
the installed pool or the payload changes. The stats add the pool's figures: published textures and bytes, pending,
staging and its peak, the charge against the budget, claimed, published, replaced, failed, uploaded, the order breaks
and report timeouts, or a greyed line when no GPU pool is installed.

A mesh slot (`frt.Mesh`, M9a; editor-data builds) shows its `graphics::SMesh` payload (counts, sections, bounds, the
vertex and RT layouts, whether it has an RT stream, its CPU bytes) and the installed `GpuGeometry` pool's state for it,
read through `assets::IGeometryPool::GetSlotState` (`GpuGeometry: admitted, 1 GPU use(s), published from content
version 2; 393216 GPU bytes charged; ...`: GPU uses, queued, the `ContentVersion` its buffers were written from,
failed, the raw SRVs; since M9b, while its buffers are kept at zero uses, `kept since tick <t>` with its kept tick,
decision 8; a reload's shadow asks for its owner's entry); a model slot (`frt.Model`) shows its mesh and its materials
as buttons that select their slots, named as they are now (a link follows a rename), and a material's view links its
textures the same way. The stats add the geometry pool's figures (published meshes and bytes, pending, its charge
against the budget, heaps, placed and BLAS bytes, the counts since attach, the geometry wait and report timeouts), or a
greyed line when none is installed; since M9b (decision 34) they read `GpuGeometry: <n> published (<x> MiB, of which
kept <k> MiB), <p> pending; charged <c> of <b> MiB; <h> heap(s), <pl> MiB placed; BLASes <bb> MiB, <q> queued` and
`Meshes since attach: used <u> (cooked <k>, transient <t>), published <p>, replaced <r>, released <l> (lru <lr>), failed
<f>; uploaded <m> MiB (<cu> cooked uploads); BLAS built <b> (cooked <bk>, deferred <bd>), compacted <cp>; geometry wait
<w> ms total, <wm> ms max; report timeouts <rt>`: `kept` the bytes published at zero uses, `queued` the BLAS records in
the queue that serving would build (those `BlasBuildsPerFrame` left for a later Update; 0 between Updates while nothing
waits), `lru` the LRU's releases and `deferred` the BLASes built after waiting ("Geometry behaviour (M9b)").
`LoadedAssetsPanelTest` covers both views, a kept mesh's line among them, and the texture view's "no entry for it"
line.

`StreamableBenchmarkTest` (`Core-Test/Assets/Runtime/DataAssetFixture.h`'s set, built cold once per Core-Test process)
measures the warm-DDC load of 1k small data assets (normal suite, Development; its figures guarded) and of 10k (nightly,
§8.6's 300 ms), and the idle `Pump` at 10k Ready slots; `DISABLED_LaysTheTenThousandSetOutAsAProjectForTheEditorStartFigure`
writes the 10k set into `$FRT_N6_PROJECT_DIR` (a `FRT.bat new` copy), whose game module it makes register the fixture's
type (generate and build the project afterwards).

## Module reload with data

Every game-module reload and every exit runs the module barrier (design §6.7) with live payloads:

- **The barrier's steps, as the streamable manager takes them** (`Assets/Runtime/Unbound.cpp`, a module-release
  listener): Gate (new requests queue; nothing is issued, decoded or finalized); the worker pool's drain and Discard
  (the dispatcher's `DrainForBarrier`; reads, decodes, waits for dependencies and finalizes in flight start again under a
  new `LoadEpoch`; reload shadows are dropped; a discarded worker-built output is destroyed through its type while the
  image is mapped); Callbacks (those whose code is in the image are destroyed, `ModuleAssets` is cleared, and in Debug a
  Global-set request made from the image asserts); ReleaseImage (payloads of the image's types are unloaded with the old
  code, and each such slot, its placeholders and never-loaded cooked slots included, points at the Unbound sentinel:
  `[assets] module barrier: <n> slot(s) unbound, <m> load(s) to issue again`); then the type registry and the core
  listener release (the image row types' empty tables go). An empty-image barrier (a first module load) is like any
  other. The resume, at the next module load (`CEngineAccess::OnModuleLoaded`, before the dirty-documents hook) or the
  next `Pump` or wait round after a barrier no load follows, frees unheld Unbound slots, reloads held ones whose type is
  back (Reloaded if they had published), and logs `LOAD001` once for a type gone after a module load. Since M10 a held
  transient loads again too, from the chunks and imports it was registered with, after its imports (Reloaded). When its
  type has another schema, or an import is gone (in no catalog, or its asset was removed), it stays Unbound with one
  `LOAD001` that names its generator and the code that registered it.
- **What reloads**: a type whose schema record is unchanged re-finalizes from the DDC with no build; a changed default
  rebuilds that type's assets; a renamed type keeps its slots through `FormerTypeNames`; dirty documents re-run their
  transient builds. The hosts log `[module] reload: resident <a> -> <b>, builds <n>, reads <m>`; verify requires
  `a == b` and no build for Blank's reload by automation. Since M9a (decision 44) the line reads `[module] reload:
  resident <a> -> <b>, builds <n>, reads <m>, imports <i>, cooked mesh uploads <u>, cooked blas builds <bb>, transient
  meshes <t>, slots revived <v>, frames <f>` and is printed not right after `BuildWorld`, which comes before any
  rendered frame, but at the end of the rebuilt world's fourth rendered frame (its first `CGpuScene::Update` counting
  as frame 1, so a compaction requested there has run), the deltas running from before the world was dropped and
  `resident <b>` read then (a host without a renderer prints it after the reload's first frame, `frames 1`; an exit
  before the fourth frame prints it with the frames so far). Verify requires, in the editor smoke and the Launcher's
  `ReloadGameModuleAtFrame` run of Blank and Demo: `frames` 4 or more, `imports 0, cooked mesh uploads 0, cooked blas
  builds 0`, `transient meshes` the template's distinct transient meshes (since M9b's deduplication Demo 6, Blank 4;
  Demo 7 at M9a: `BuildWorld` registers them again in new slots, the dropped world's being no longer held, so they upload
  again), resident before = after and builds 0, and the run's exit geometry line with `published` and `blas built`
  exactly cooked meshes + transient meshes at start + transient meshes again (Demo 3 + 6 + 6 = 15 since M9b, one BLAS
  record per drawn mesh; 3 + 7 + 7 = 17 at M9a; Blank 8) and `deferred 0`, so the counters are shown to count. Game
  asset types (M9a) unload with their module at `ReleaseImage` and rebind when it registers them again ("Loading at run
  time (M6)").
- **Asset reload** (decision 37): a committed registry change to a resident slot's source or key loads it again through
  a hidden shadow slot at High, pinning its new closure, and swaps it in at `Pump` step 7 (`Reloaded`, `ContentVersion`
  + 1); a failed reload keeps the old payload with one `LOAD001`, a reload whose build fails while its last good output
  stays in service (decision 54) included: a first load takes that output, a reload lists no change. An asset whose
  type changed cannot swap: `LOAD001`, the old payload kept until released.
- **The exit order** (decision 6): `CAssetStage::UnloadGameModuleForExit` first - since M8 `CEngine` has the
  renderer's GPU scene drop its texture claims before it (`CRenderer::ReleaseAssetClaims`), so they are no leak, and the
  stage prints the `GpuTextures` pool's textures line while the pool is still installed (dev) - the build service
  quiesces, then the registry (the exit snapshot written while the game's types are bound), the stage's module set and,
  since M7, its
  Global set are cleared, the leak report names what a game-module static still
  holds, and the module unloads through the barrier, so soft-cached game payloads never outlive their
  code - then the UI, input, the renderer (`AttachAssets(nullptr)`: since M8 the pool's drain, then its idle wait,
  "Textures (M8)") and the window, and last
  `CAssetStage::ShutDown` (once, idempotent; it quiesces the build service and the registry if no exit barrier did):
  the stage's sets cleared, the leak report, the drains, every remaining slot unloaded (dependents first; in Release the
  only release of game payloads, as monolithic Release runs no barrier), in M7 and M8 the material bridge (the one found
  installed at start-up put back), then the managers, the build counts' host lines (M7), the build service, the
  dispatcher, the chunk source and the backend, the registry and the owner locks. (From M7 to M9c `CEngine` also
  detached the material library before the stage shut down.) Since M9a the renderer's detach drains the `GpuGeometry` pool beside the texture pool, and the stage prints the
  geometry line while the pool is installed. The next start analyzes nothing.

## First start after M5

The first start of an M5 build over a snapshot of an earlier build re-analyzes each record once and re-evaluates every
mount's rules once, with no separate hash pass (the importers that read a whole file in Analyze - documents, CSV
tables, legacy materials, legacy input, a glTF's JSON - hash as they read): the TagSchemaHash formula changed
(defaults, CodeStamp, enum tables), `ASSETS` moved to layout 6 and `DEPS` to 5, and importer availability (`DataTable.Csv`,
with a settings type) entered the rules semantics hash. From the second start on nothing is analyzed or hashed
(`DocumentRestartTest`). Measured over snapshots written by the M4 build, b601924 (Development AssetTool `scan`, its
`totalMs`, median of 3 on a quiet machine): Demo analyzed 125 records and hashed 46 in 34 ms (the second start: 0 and
0 in 4 ms); the 20k-file fixture analyzed 16,000 and hashed 2,000 in 462 ms (the second start: 0 and 0 in 88 ms).
Snapshots written by unmerged M5 builds are handled the same way: their `ASSETS` and `ALIASES` layouts are older, so
their records are analyzed once again.

## First start after M6

A snapshot's `TYPETABLES` moved to layout 5 (one CodeStamp per build configuration, decision 9) and the journal to
format 7, and an older layout is refused whole, so the first start of an M6 build over a snapshot of an earlier build
analyzes once every record whose type table it dropped - the records with tags - and re-evaluates the rest of the
mount's rules in memory; `BuildState.log`'s new format (`FRTBSLG2`) costs nothing, since no host used the old one. From
the second start on nothing is analyzed or hashed (decision 43). Measured over a project snapshot written by the BASE
build (f326e97's Development AssetTool, M5 with the quiet-windows merge) on a fresh copy of Demo's 265 tracked files,
with the M6 Development AssetTool's `scan` (asset-manager-m6 at a933447; its `--json` summary; five rounds, unpinned, other worktrees
possibly building, so the times are indications only): the first start analyzed 90 of Demo's 129 records and hashed
11, re-evaluated 35, in 11-12 ms (`loadMs` 3-4); the second start analyzed and hashed nothing, in 4-5 ms; BASE's own
cold scan of the same copy analyzed 129 and hashed 46 in 172-190 ms. The same method on the 20k-file fixture
(AssetRegistryBenchmarkTest's `WriteSyntheticProject` of 20,000 files laid out as a project, as M5's was: 200 folders
of 70 PNG headers, 10 legacy materials and 20 unclaimed text files each, no metas, so every scan exits 1 with 16,000
`META001` errors; a new fixture per round, medians of five): the first start analyzed the 14,000 textures, the records
with tags, hashed nothing and re-evaluated the 2,000 materials, in 339 ms (321-363; `loadMs` 75, wall 0.68 s); the
second start analyzed and hashed nothing, in 84 ms (78-88; `loadMs` 79); BASE's own cold scan of the same fixture
analyzed all 16,000 records (and `/Engine`'s 4: BASE's tree had no engine snapshot) and hashed 2,000, in 1560 ms (wall
4.5 s). BASE's scan ran first on each new fixture, so the M6 starts found its files in the OS cache: the times are not
a ratio of first start to cold scan. Figures taken alone on a quiet machine are the orchestrator's (the merge report).

## First start after M7

M7 changes what Analyze makes of materials and documents, and no snapshot layout (M7 decision 30): the `Document` and
`Material.Legacy` importers have new versions (decision 21: they name their own builds, and `Material.Legacy` converts
the file to the `frt.Material` document it becomes), and `frt.Material` became a `DataAsset` type whose type table holds
its fields (decision 2). So the first start of an M7 build over a snapshot an earlier build wrote for the same files
analyzes once every material record, every `.frt` document record and every record with a `material:` sub-entry (the
glTF models: frt.Material's tag schema changed, so the records that use the type are analyzed again), and gathers
frt.Material's type table; nothing else is analyzed and nothing is re-evaluated, and from the second start on nothing is
analyzed or hashed. A snapshot used with files whose size or modification time differ from the ones it recorded
(another checkout, a copy) analyzes every such file, as any start does. On the build side the DataTable builder's new version (decision 49)
rebuilds each table once, and each material builds once on its first load, the `Material` builder being new. A project
made before M7 is behind (`MIG001`: its `Schemas/Migrations.yml` lacks `material-refs` and `documents.material`): it
opens read-only until `FRT.bat assets migrate --all`, and until then its legacy materials are the Failed placeholder, with
one `LOAD001` each (before game module ABI 11 they rendered the caller's defaults);
the migration renames its materials to `.frt`, whose records are then analyzed once more.

Measured on Demo (`FRT.bat assets -Project=Templates/Demo scan --json`, Development, 9950X3D), with the snapshot a BASE
(pre-M7) scan wrote and the unchanged files keeping the stats it recorded, as a checkout from that build to M7 leaves
them: the first M7 scan analyzed 41 of 129 records (Demo's 35 materials, renamed to `.frt` by the migration, and its 6
glTF models), hashed 41 and re-evaluated none, in 19 ms; the second analyzed and hashed 0, in 5 ms. A BASE scan with no
state analyzes all 129, in 28 ms. Over the same snapshot in another checkout (every modification time differing) the
first M7 scan analyzed 125 records (every project record; `/Engine`'s had its own snapshot) and hashed 46, in 25 ms:
textures are analyzed without being hashed.

## First start after M8

M8 changes what Analyze makes of textures and no snapshot layout (M8 decisions 25, 37): the `Texture` importer has a
new version (its Analyze declares variants) and every texture setting became Analyze-relevant, so the first start of an
M8 build over a snapshot an earlier build wrote analyzes every texture record once again (a `stbi_info` over a header
prefix each; Demo: 79); no tag schema moved, so nothing else is analyzed or re-gathered, but the project's other records
are re-evaluated once in memory (the rules' semantics hash, which a snapshot stores in its RulesBasis, covers the
importer table's settings, which M8 changed: glob matching, no file read; Demo: 46), and from the second start on
nothing is analyzed, hashed or re-evaluated. `BuildState.log` moved to format 3 (`FRTBSLG3`, "Builders and BuildState
(M6)"): the first owner start reads an M7 log (format 2) with every AnalyzeStamp 0 and rewrites it in format 3, keeping
each step's latest record, so each step with settings (a CSV table's; an M7 log has no texture step, since the
`Texture` importer named no build before M8) goes to a worker once (a state hit, no rebuild) while every other keeps the
main-thread fast path; a read-only run over a log not yet rewritten does that on every run and writes nothing. A pre-M8
build (M7, or `main` before M8's merge) cannot read format 3: its owner starts that log anew, and its `assets ddc gc`
keeps none of that log's values, so a pre-M8 `ddc gc` must not run while M8 trees hold format-3 logs. On the build side
every texture builds once on its first claim (Demo about 73 builds, each a decode, its mips, zstd and a store), where an
M7 build decoded every image at every start; a texture whose settings M8's content migration changed (Demo: 48, 45 by
`migrate texture-colorspaces` and 3 by hand) has a new key, so a DDC warmed before the migration builds it again.

A project made before M8 is behind (`MIG001`: its `Schemas/Migrations.yml` lacks `texture-colorspaces`): it opens
read-only until `FRT.bat assets migrate --all`, and, while it holds a glTF model, the step needs `--material-uses`
(record the uses with `-Assets:RecordMaterialUses=<file>` in a run of the project on the M7 or M8 engine, since M10's
records none, then `FRT.bat assets migrate --all --material-uses=<file>`): the project manager's Migrate and Open runs `migrate --all` without it, which the step refuses
for such a project, naming the models and this remedy, so the project stays `MIG001`. Until it is migrated its textures
load in the colour spaces its rules and metas give (`Srgb` from the engine's rules), so a normal or metallic-roughness
map shades wrongly and the GPU scene logs a run-time `MIG002` for each.

Measured on Demo (decision 37; Development) in one tree: a scratch copy of Demo given an M7 build's state (the snapshot,
a format-2 `BuildState.log` of 39 steps - Demo's 35 materials and the engine's 4 fonts - and their DDC values, written
by M7's `assets scan` and `assets build`), then M8's 48 changed metas and its `Schemas/Migrations.yml`, as a checkout
from M7 to M8 leaves them; the counts are N8's runs, the times the orchestrator's, taken alone (medians of three
rounds, each from the saved M7 state, pinned to CCD0). The first M8 `assets scan` analyzed the 79 texture records, hashed
none and re-evaluated the other 46, in 13 ms (`totalMs`; 69 ms with the AssetTool's start); the second analyzed, hashed
and re-evaluated none, in 4 ms (59 ms). The first M8 owner start over that state (the editor
on the copy, closed through its window once idle, as verify's owner restart runs it) analyzed the same 79 records,
rewrote the log's 39 steps in format 3 and printed `builds: 73 run, 0 ddc hits, 38 state hits (34 main thread), 77
state appends, 73 images decoded`: each of the 73 textures the world claims built once, the 34 materials it loads were
state hits on the main thread, and the engine's 4 fonts were state hits on a worker, recorded again, only because the
copy's M7 records named the other checkout's font files (in one checkout they keep the main thread); start to first
frame 4.7 s (its initial scan, 2.1-2.2 s with the 79 analyses, ran beside compiling the 39 shaders the M7 cache had no
entry for, 3.6 s), time to idle 0.57 s. The second owner start analyzed nothing and printed `builds: 0 run, 0 ddc hits,
111 state hits (111 main thread), 0 state appends, 0 images decoded`; start to first frame 0.98 s (initial scan 0.5 s,
44 shader cache hits), time to idle 0.32 s.

## First start after M9a

M9a changes what Analyze makes of glTFs and three builder rows, and no snapshot or `BuildState` layout (decision 51; a
Translate step's two optional lists are read past by an M8 host): `Model.Gltf` has a new `AnalyzeVersion` (decisions
9-11, the `NoBuild` flag and the own edges), every `frt.GltfSettings` field became Analyze-relevant, and the rules'
semantics hash now covers each importer's `AnalyzeVersion`, so the first start of an M9a build over a snapshot an
earlier build wrote analyzes every glTF record once again (a cgltf parse of its JSON each; Demo 6) and re-evaluates the
project's other records once in memory (glob matching, no file read): record rule resolution re-runs once, and a `Type`
or `Label` rule that sets a glTF setting is `RULE001` from then on. A checkout from M8 also brings M9a's content (Demo:
30 migrated documents, `Remap` in 3 model metas, the ledger's `model-materials`), whose changed files are analyzed as
on any start. From the second start on nothing is analyzed, hashed or re-evaluated. On the build side the `Material`
row's new GUID builds every material once on its first use (Demo 34 in its world, 35 in a cook; Blank 3), and the new
`Translate:Model.Gltf`, `Mesh` and `Model` rows build each model used once: one Translate per glTF (Demo 3 in its world,
6 in a cook), then its mesh, its model and, for Demo's migrated documents, the 30 imported materials their `base:`
names (built as upstreams); textures keep their keys, and no image is decoded again.

Measured on Demo (decision 51; Development) in one tree, by M8's method: a scratch copy of Demo made by M9a's `FRT.bat
new`, the 35 files M9a changed in `Templates/Demo` put back to BASE's (636a397) with BASE's game module, BASE's AssetTool
writing an M8 state (`assets scan`, then `assets build`: 118 assets built, then `assets scan`) and its DDC, then M9a's
files and module, as a checkout from M8 to M9a leaves them; at the merge, two runs of five rounds alone, each round from
the saved M8 state, pinned to CCD0 (each figure gives the two runs' medians, then the range over all ten rounds; N9's
provisional figures, taken under load before the merge, were 13 ms, 4.99 s and 0.34 s). The first M9a `assets scan`
analyzed 36 records (the 6 glTFs and the 30 changed documents), hashed 36 and re-evaluated the other 89, in 17 and
23 ms (`totalMs`; 13-25); the second analyzed, hashed and re-evaluated none, in 4 ms (3-7). The first M9a owner start
over that state (the editor on the copy, closed through its window once idle, as verify's owner restart runs it)
analyzed the same 36 records and printed `builds: 40 run, 0 ddc hits, 77 state hits (73 main thread), 77 state
appends, 0 images decoded, 3 translated, 3 imports` (78 and 74 in three of the ten rounds: one step served a second
time, "Builders and BuildState (M6)"): the 34 materials its world loads, its 3 meshes and its 3 models built once, the
3 glTFs translated once and the 30 `base:` materials built as upstreams (appended, not counted as runs), the 73
textures it claims state hits on the main thread, and the engine's 4 fonts state hits on a worker, recorded again
because the copy's M8 records named the other checkout's font files (as in M8's measurement); start to first frame
6.18 and 6.03 s (5.25-7.58; its initial scan, with the 36 analyses, ran beside compiling the 39 shaders the restored M8
DDC had no entry for, 3.4-3.7 s), time to idle 0.76 and 0.51 s (0.44-1.83). In 3 of the ten rounds `BuildWorld` took
1.24-1.33 s instead of 0.37-0.55 s with the same counts, and in 2 of them idle came at frame 101-107 instead of 18-26:
outliers whose cause the logs do not show (the M9a report, "Merge checks"). The second owner start analyzed nothing and
printed `builds: 0 run, 0 ddc hits, 150 state hits (150 main thread), 0 state appends, 0 images decoded, 0 translated,
0 imports`; start to first frame 1.04 and 1.15 s (0.95-1.18; 44 shader cache hits), time to idle 0.27 and 0.32 s
(0.26-0.33).

## First start after M9b: nothing rebuilds

M9b changes no importer, builder row, cooked format, snapshot or `BuildState` layout, schema, rule or template file
(decision 32: `FRT.bat check-builders`, the registry goldens, `assets schemas --check --engine` and `assets schema-lock
--engine` are unchanged), so the first start of an M9b build over a state an M9a build wrote analyzes, hashes,
re-evaluates and builds nothing that an M9a build's own start would not. From the second start on, as before, nothing is
hashed, re-evaluated or built, and nothing is analyzed but, in a tree whose engine has no `Engine.snapshot`, the
engine's 4 fonts, which every scan there analyzes.

Measured once on Demo (Development) in one tree, by M9a's method: a scratch copy of Demo made by M9b's `FRT.bat new`
(M9b changes no file under `Templates/Demo`) with BASE's (`ed6c2297`) game module, BASE's AssetTool writing an M9a
state (`assets scan`, then `assets build`: 123 assets built for `Win64-D3D12`, then `assets scan`) and its DDC, then
M9b's module, as a checkout from M9a to M9b leaves them. The first M9b `assets scan` over that state analyzed 4 records,
hashed none and re-evaluated none, in 6 ms (`totalMs`), and the second the same in 5 ms, as BASE's own second scan had:
the 4 are `/Engine`'s fonts, which every scan of a tree without an `Engine.snapshot` analyzes (only the engine's owner,
`FRT.bat assets scan --engine`, writes one). The first M9b owner start over the state (the editor on the copy, closed
through its window once idle, as verify's owner restart runs it) analyzed the same 4 and printed `builds: 3 run, 0 ddc
hits, 148 state hits (144 main thread), 7 state appends, 0 images decoded, 0 translated, 0 imports`; BASE's own first
owner start over the same saved state printed `builds: 3 run, 0 ddc hits, 147 state hits (147 main thread), 3 state
appends, 0 images decoded, 0 translated, 0 imports`, and both ran the same three steps, Demo's three `Mesh` steps for
the D3D12 facet, which the AssetTool's `assets build` had not run (its journal holds no `Mesh` step). The one state hit
more and the 4 appends (the engine's 4 fonts, served on a worker and recorded again) follow the checkout that wrote the
state, whose records name its own font files, as in M9a's measurement: with the roles swapped, the state written by
M9b's AssetTool, BASE's start printed `148 state hits (144 main thread), 7 state appends` and M9b's `147 state hits (147
main thread), 3 state appends`. The second M9b owner start analyzed only the same 4 fonts again (`no usable
Engine.snapshot (4 /Engine files analyzed)`), hashed nothing and printed `builds: 0 run, 0 ddc hits, 150 state hits (150
main thread), 0 state appends, 0 images decoded, 0 translated, 0 imports`, the line of M9a's second start. Its idle line
read `loaded 132 (..., model 11, mesh 10)` where BASE's read 133 (`mesh 11`): C2's one sphere mesh less ("Geometry
behaviour (M9b)"). One run, under GpuRun but not alone, so the times are indications only: start to first frame 6.78 s
for the first owner start (its initial scan, 3.6 s with the 4 analyses, ran beside compiling the 39 shaders the copy's
DDC had no entry for) and 1.13 s for the second (44 shader cache hits), time to idle 0.38 and 0.29 s.

## First start after M9c

M9c moves on purpose (decision 56): the `Texture` row's GUID, so every texture builds once again (a decode and its
mips); the `Translate:Model.Gltf`, `Mesh`, `Model` and `Material` rows' GUIDs, so every glTF translates once again and
every mesh, model and material builds once again; `Model.Gltf`'s `AnalyzeVersion`, so the glTF records are analyzed once
again (Demo's six, whose `stamp=` lines alone move in `Registry-Demo.txt`); `frt.Model`'s tag keys, which gain
`BlenderVersion`, so a snapshot or journal an earlier build wrote drops `frt.Model`'s type table and every `frt.Model`
record is analyzed once again; and the rules' semantics hash (`Model.Blender`'s settings type, the three DCC rows'
availability, the rules engine's version 3), so every mount is re-evaluated once in memory. The outputs are identical:
the textures, meshes and materials read back equal to their frozen goldens, and Demo's intermediates differ from M9b's
only by FRMI v2's version word and empty labels. A `.psd`, `.kra`, `.ora` or `.blend` of a user project, `Unclaimed`
until M9c, is claimed, gets a meta from the project's owner (after `META001`'s creation delay) and builds when something
needs it (a `.blend` where Blender is found, its labels exported first); no template holds one. From the second
start on a template analyzes, re-evaluates and builds nothing more.

Measured at M9c's stage-2 gate (Development, alone, pinned to CCD0) by the orchestrator's first-start run on each
template, against the gate base (M9b's tip): one fresh DDC per template, filled by the base's launcher from empty, then
used by M9c's launcher for its first start, then by each again warm; each tree keeps its own registry state (launcher
runs are read-only), so the figures are the DDC rebuild's, and the registry's re-analyses above are not in them. Demo:
the base's empty start reached idle in 3358.6 ms (`BuildWorld` 404.6 ms; `builds: 176 run, 0 ddc hits, 151 state hits
(151 main thread), 0 state appends, 73 images decoded, 3 translated, 3 imports`) and its warm start in 437.2 ms; M9c's
first start over the base's DDC in 3112.3 ms (`BuildWorld` 413.7 ms; `builds: 173 run, 0 ddc hits, 150 state hits (150
main thread), 0 state appends, 73 images decoded, 3 translated, 3 imports`, `tools: located 0 started 0`), and its warm
start in 415.4 ms (`builds: 0 run`). So every texture Demo's world loads (73) was decoded again and each of the three
glTFs it uses translated again with its Assimp import, its meshes, models and materials rebuilt; the launcher's line
does not split the runs by builder, nor say which 3 steps more the base's empty start ran. Blank: the base's empty start
2062.6 ms (`9 run`), warm 185.1 ms; M9c's first start 2080.3 ms (`builds: 3 run`: its 3 materials, the `Material` row's
new GUID; its fonts and data keep their keys), warm 173.5 ms. So a first start after M9c costs what a start from an
empty DDC costs. The stage-1 gate's run of the same script measured Demo 3165 ms and Blank 2061.6 ms with the same
counts.

**A cold registry scan writes trees.** Since M9c an `assets scan` (and `status`, `validate`, the meta verbs and those
that make an asset command) of a
project opens the run's DDC as its tree cache's store, so `Model.Blender`'s Analyze finds the label index; a cold scan
therefore writes each analyzed document's parsed tree into the DDC, as the editor, `build` and `cook` already did. On
this machine that adds about 2.7 ms to Blank's cold scan and about 7 ms to Demo's (`totalMs` 30 to 37 at the stage-2
gate); a warm scan reads nothing new and is unchanged.

## First start after M10

M10 moves on purpose: `ASSETS` to layout 7, `DEPS` to 6 and the journal to format 8, so an older snapshot or journal loses
its records and every file is analyzed once again; the rules' semantics hash (the rules engine's version 4 and the input
types), so every mount is re-evaluated once in memory; and the GUIDs of the `Raw`, `DataAsset`, `DataTable`, `Material`,
`Texture`, `Mesh` and `Model` rows, so each of their outputs builds once again. `Translate:Model.Gltf` and the DCC
translations keep theirs: a glTF or `.blend` is not translated or imported again, its meshes and materials build from the
intermediates the DDC has. The images, textures, meshes and materials are what they were; what differs is a data asset's
or a table's manifest, which its record's id keys now.

A project that still has `.frtinputaction` or `.frtinputmap` files opens read-only with `MIG001` first: `FRT.bat assets
migrate --all` (or Migrate and Open) turns them into documents, one commit of the project's own ("The meta verbs"). A
package made before M10 does not start with a new executable (`LOAD005`): package again.

The time to idle of the first start over a DDC that M9c filled, by the orchestrator's first-start run (Development, alone,
pinned to CCD0; launcher runs are read-only, so the figures are the DDC rebuild's, without the registry's re-analyses):

| Template | M9c from an empty DDC | M9c again, warm | M10's first start | M10 again, warm |
|---|---|---|---|---|
| Demo | 2947.1 ms (177 builds) | 397.8 ms | 3136.8 ms (152 builds, 73 images decoded, 0 translated, 0 imports) | 406.1 ms (0 builds) |
| Blank | 2098.5 ms (9 builds) | 188.9 ms | 2134.5 ms (9 builds) | 203.3 ms (0 builds) |

So the first start after M10 costs somewhat more than a start from an empty DDC did (one run each: Demo 6 %, Blank 2 %; an
earlier run of the same comparison gave 17 % and 4 %), and every later one about what it cost before.

## First start with the asset commands

Two builder rows moved with the asset commands, those of `Material` and `Model`: a part that was renamed in the DCC
application now builds under its new label. So each material and each model is built once more when it is next used, by
the first start those that it loads and the others later or by a cook, from the intermediates and textures that the
cache has: no file is translated, imported or decoded again for it. The materials and models are what they were. The
registry's snapshot and journal keep their formats.

The time to idle of that first start, by the orchestrator's first-start run over a DDC and a project that the engine
from before had filled (Development, alone, pinned to CCD0, one run each):

| Template | Before, from an empty DDC | Before, warm | The first start | The one after it, warm |
|---|---|---|---|---|
| Demo | 3017.0 ms (122 builds) | 402.1 ms | 2578.9 ms (37 builds, 0 images decoded, 0 translated, 0 imports) | 369.8 ms (0 builds) |
| Blank | 2278.6 ms (9 builds) | 186.3 ms | 2149.2 ms (3 builds) | 195.3 ms (0 builds) |

Most of the first start's time here is not the assets': 42 of the 47 shaders were compiled again too, since a
Development build's shaders carry the folder of their engine, and the two engines of the run lay in two folders. Where
the new engine takes the old one's place they come from the cache, as no shader has changed, and the first start takes
less.

## Version control (M4, `Assets/Vcs/`)

FRT is not a version-control client: it never commits, syncs or reverts. `IVcsProvider` (`Assets/Vcs/VcsProvider.h`) is
what it needs from one: writes the VCS accepts, an asset and its meta kept together in every move and delete, and
knowing when the VCS is rewriting the tree. One instance per mount, from `MakeVcsProvider` (`[AssetsEditor]
VcsProvider=Auto|None|Git`); `CVcsProviderSet` (`Assets/Vcs/VcsProviderSet.h`) detects and owns one per mount, at once
in a tool host or on a worker in a live one, and the queue of `CAssetRepairs` (below) is their only writer: the
lifecycle's repairs and the operations of the asset commands go through it one after another. Others ask them and write
no file: the status table ("Version control status"), a document at its first edit and the command runner, for a
check-out, and `validate`. The editor that owns its project detects one per mount, `/Engine` included, on a worker at
start-up (`CEngine`); AssetTool's `status`, its meta verbs and the verbs of the asset commands (`move`, `duplicate`,
`delete`, `replace`, `consolidate`, `fix-hints`, `fix-references`, `prune-aliases`; with `--dry-run` too) create them for
their own run (below). A read-only editor, a guest, a scripted run (but the smoke test's scratch copy, its writer), the dev
Launcher and every other verb create none and spawn no git: a mount without a provider is `None` to them. A host rolling
an unfinished operation forward at start-up detects its providers on its own thread, and only once it holds that root's
lock (`SAssetOwnershipRequest::DetectProviders`): a refused second writer or a guest spawns no git for it.

| Call | `CNoneVcsProvider` | `CGitVcsProvider` |
|---|---|---|
| `Detect` | always | `git rev-parse` from the mount root, so worktrees, submodules and `.git` files resolve to their own git dir; a `.git` without `git` on `PATH`, or one git refuses (dubious ownership), gives `None` and one warning quoting git (or saying it timed out); the look for a `.git` behind that warning stops at `GIT_CEILING_DIRECTORIES` as git's own discovery does (Core-Test sets it to the temporary folder, so no repository above that is found from a scratch folder). A mount root that does not exist (a project without `Content/`) is in the repository of the nearest folder above it, and git runs from there until the root appears |
| `IsBusy` | never | stats only, what `git status` calls an operation in progress: `index.lock`, `HEAD.lock`, `MERGE_HEAD`, `CHERRY_PICK_HEAD`, `REVERT_HEAD`, `rebase-merge/`, `rebase-apply/`, `sequencer/todo` in that git dir. Not `REBASE_HEAD` alone, which git can leave behind after a rebase ended |
| `IsRewritingTree` | never | `index.lock`, `HEAD.lock` or a stash that goes on only, so an open merge holds repairs but never hot reload. A stash is seen by `index.stash.<process>`, its own index, and after that by its process, until it has ended. Not an `index.lock` with a `COMMIT_EDITMSG` no older than it: `git commit -a` or `git commit <paths>` waiting for its message, which writes no working file (`IsBusy` still counts it, so repairs wait for the commit). A lock held 30 s without a break logs one warning naming the file (and saying when it is a commit waiting for its message); it is never deleted |
| `PeekBusy`, `PeekRewritingTree` | never | the same two for the frame, which waits for no drive: `nullopt` while it is not known. A thread of the provider's own, started by the first peek, looks for it and for the nested repositories; an answer is good for 250 ms from when it came. Who asks a second time, to learn what has happened since, says since when (`NotBefore`) and gets nothing that was seen earlier: the repairs right before they write, the letters of the browser before they take a status. Whoever holds something back takes "not known" for busy (the watcher, the repairs, the letters of the browser), and a command or an operation waits for the answer; who asks once and goes on (`Settle`, a verb, a hook) asks the two above |
| `Look` | tells nothing | for a running operation: quiet, locked or a stash, how long ago anything was written, and a stamp that changes with it, from the write time of the git dir. Stats, and a listing of the git dir when that time has changed. The nested repositories that are known are looked at too |
| `PrepareLook` | nothing | finds the nested repositories of the files that an operation is about, so that the first `Look` includes them |
| `FindLockFile` | none | `index.lock` or `HEAD.lock`, of this or of a nested repository, when there is one now |
| `FindPutAway` | none | which files a stash made since a given time holds, by their bytes, or by their names where whoever asks has none: `git log -g refs/stash`, then `git ls-tree` of the stash and of its untracked files, and the ids that `git hash-object` gives the last bytes of each file, as they are and as git would store them. Without an answer within 20 s no file counts as put away, and the operation puts it back from its second name. Closing the editor ends the question, and then nothing is put back: the next start looks again |
| `CheckOut` | a read-only file fails with `ReadOnly`, naming every read-only file of the call; the attribute is never cleared | the same |
| `Add` | nothing | nothing: new files are left for the user to stage |
| `Move` | `platform::MoveFileNoReplace`, and one warning on a case-only rename | the same, with `git mv` for a case-only rename of a tracked file, which `core.ignorecase=true` would hide (a file below a submodule's gitlink by that submodule's git); refused over `index.lock` it returns `Busy` |
| `Delete` | `platform::MoveToTrash`; asked first of every file are its path's length, its size and whether somebody holds it open, and one "no" moves none | the same |
| `GetCommittedFacts` | all false | `git ls-tree -r -z --full-name HEAD`; an unborn HEAD (`FRT.bat new` commits nothing) means nothing is committed |
| `StatusOf` | all `Untracked` | `git --no-optional-locks status --porcelain=v2 -z --no-renames --untracked-files=all --ignored --ignore-submodules=none -- .`; an ignored file is `Untracked`. A file below a gitlink of the index (a submodule, clean or not, whatever its `ignore` setting) is asked of that submodule's own git |
| `GetStaged` | empty | `git diff --cached --name-only -z --no-renames --relative` |

A `Move` batch moves as one: what would be refused anyway refuses before anything moves, and what moved moves back if a later
file fails. An operation has both done with a watch (`MoveWatched`, `DeleteWatched`), which looks at git before each file
and may stop the batch where it is. Git commands list the mount once and look the batch up, so a command line never grows with a batch. Each runs
through `platform::RunToolProcess`, blocking, on a worker; only `IsBusy` and `IsRewritingTree` run on the owner thread. The
long-lived `SpawnToolProcess` and `IToolPipe` (M9c) serve the Blender bridge; one spawn routine starts both kinds of
tool.

**The pre-commit hook** (`Tools/GitHooks/pre-commit`, bash under Git for Windows) is on in every clone `FRT.bat setup` ran
in: setup, or `setup --hooks` alone, sets `core.hooksPath` (relative for an engine inside the clone, absolute for a shared
one), `--hooks=off` clears it and keeps it off (`frt.hooks=off` in the clone's config, which a later setup respects until
`setup --hooks`), `FRT.bat new` only prints the hint, and `git commit --no-verify` skips it once. A `core.hooksPath` that
is not FRT's (husky, a team's folder) is never replaced or cleared: setup refuses and names it, since git runs the hooks
of one folder only; a plain setup leaves a person's global one on too. That folder
would silence the clone's own `.git/hooks`, so `Tools/GitHooks` also holds `pre-push`, `post-checkout`, `post-commit`,
`post-merge`, `prepare-commit-msg`, `commit-msg` (Gerrit's `Change-Id`), `pre-merge-commit`, `pre-rebase` and
`post-rewrite`, which only pass on (`Tools/GitHooks/chain`): to the clone's own hook of that name (Git LFS's, the person's;
the common git dir's, so a worktree reaches the clone's), else, for the four LFS installs, in a clone that uses Git LFS (its
filter configured and a `.gitattributes` in the index naming it), to `git lfs <hook>`, which is all LFS's hook files do. Any
other hook the clone has (`reference-transaction`, which would start a bash on every ref update, or a rare one) does not run
while `core.hooksPath` is FRT's, and `setup --hooks` names each one it finds as well as those that do run. A push still
carries its LFS objects whether `git lfs install` ran before `setup --hooks` or after, and LFS, which writes the hooks it
misses into `core.hooksPath`, finds them there and writes nothing into the engine's folder. An explicit `git lfs install`
after `setup --hooks` therefore says "Hook already exists: pre-push" and exits 2: that is expected (FRT's hooks already call
`git lfs`, and LFS's filter is configured all the same). Never follow its advice to run `git lfs update --force`, which
overwrites the engine's tracked `Tools/GitHooks` (the shared engine every project uses, for a shared one) and drops the
pass-through to the clone's own hooks; `setup --hooks` says so in a clone whose LFS filter is configured. `pre-commit` runs
the clone's own `pre-commit` once its checks passed. It parses no YAML and reports everything at once:

1. pairs: a staged meta whose source is neither staged nor tracked, and a staged delete or rename of a source whose tracked
   meta did not go along (`META002`). A new source without a meta is left to check 6, which knows the rules and companions;
2. duplicate GUIDs in the index (`META003`) within one owner root: the deepest folder above a meta holding a `.frtproject`
   or an `Engine.frtengine` in the index, else the top (a plugin counts with its project). A template an engine holds and a
   project made from it share GUIDs, which is fine, and a submodule is never read, whatever `submodule.recurse` says. It
   reads every meta: one git cannot read (a sparse, blobless partial clone offline) refuses the commit and says so, never
   passes as no duplicates;
3. exactly one valid `Guid:` line per staged meta, and no conflict markers (`META004`), reading only the staged metas,
   whose blobs are always local;
4. on staged names, case-only collisions in the index and between index and disk (`PATH001`), and illegal names (`PATH002`);
5. `FRT.bat check-builders`, in an engine checkout, when a staged path is under `Core/Source` or, since M8, `ThirdParty`
   (`BUILD003`): a builder's sources lie wherever its code is (the shader builder's are in `Core/Source/Graphics`, and
   the Texture builder's decoder is `ThirdParty/Stb/stb_image.h`), and the check is one process;
6. `validate --staged --quick --ci` through `AssetTool-Development-Default.exe` when it is built, never `FRT.bat assets`,
   which may start a build. Skipped with a message when the tool is not built, or was built before it knew the verb; any
   other refusal of the tool, a usage error included (a project it cannot use), refuses the commit. It validates
   the `.frtproject` at the top of the work tree, else the engine in an engine checkout together with each `.frtproject`
   in the index that has a staged path below its folder (a template: its content is committed there, and `--engine`
   validates the engine's mounts alone), else each `.frtproject` in the index (a project in a folder of its repository),
   one run each. The tool inherits git's `GIT_INDEX_FILE`, so it sees
   what `git commit -a` is about to commit; the hook names the committing repository in `FRT_HOOK_TOPLEVEL`, and the Git
   provider of any other repository (an `Engine/` submodule, a shared engine) runs its git without that variable, which
   would otherwise read as an empty index there, and lists nothing staged (`GetStaged`): what is staged in a plugin's
   submodule is not in its parent's commit, which records at most the gitlink, and that submodule's own hook checks it;
7. the C++ style, when a C++ file is staged: `Tools/Lint/Style.py --staged --fix` lays out the staged files, whole,
   stages the result and carries it into the working files, and refuses a new name that breaks the naming rules and a file
   it cannot lay out ([Code style](CodeStyle.md)).
   It runs before check 5, whose hash of a builder's source it can change: run `FRT.bat style --fix` before
   `check-builders --update`, or the GUID just recorded is one with another hash.

A file name is always quoted in the commands a person is shown to paste (`GetRestoreCommand`, `GetAddCommand`), so a name
with `&` in it stays one argument. A case-only rename of a tracked file is `git mv -f`, since git's own same-file test folds
ASCII only; the batch has already made sure the target is that very file. A repository nested in the mount and never
committed there is one untracked entry to git, and every file below it is `Untracked`. One committed there (a submodule
under `Content/`, a gitlink) is its own repository: git lists the gitlink and never a file below it, so committed facts
(from the gitlinks `ls-tree` lists) and status (from the submodule entries `status` lists, `S` in their `<sub>` field) of
the files below it are asked of a provider of that submodule, made on first use, whose locks then hold the mount too. A
clean submodule is not in `status`, and its files are `Clean`; one that is not checked out is one warning, and its files
are not committed.

## The meta lifecycle's runtime (M4, `Assets/Meta/AssetRepairs.h`)

`CAssetRepairs` drives the pure lifecycle (`Assets/Meta/Lifecycle.h`) from a registry: `SAssetRegistryDesc::Lifecycle`
(`SLifecycleDesc`) gives it one, owned by the registry (`GetRepairs()`). Every host passes one: `CEngine` a live one
(`bLive`, its settings from `[AssetsEditor]`, the project's salt), repairing for the project's writer and reporting
for every other host (a read-only editor, a guest, whose `META001` names the owner, every scripted run but the smoke
test's scratch copy, the dev Launcher); each AssetTool run its own (below). Null, in tests and benchmarks that predate
it, means none at all. With one:

- **When it runs.** Every finished pass hands it the paths its deltas touched; the time of the next tick after that is
  the path's event time (kept in memory only, so a restart counts from then). Of the initial scan's passes only the
  paths whose time decides something are kept: files without a settled pair, metas spelled in another case and the
  members of a duplicate group, never every `Paired` file of the tree. A run starts when something was touched, a pass
  read changed rule files or re-evaluated a mount (a `Safety:` switch changes no row), a delay ran out (the last
  result's `WakeAtMs`) or a VCS hold ended, and only while the registry is quiet: the initial scan complete, nothing
  queued, scanning or analyzing. It runs on a worker against an acquired view, one mount at a time:
  the facts as `Lifecycle.h`'s contract asks (only the rows not `Paired`, those touched, metas whose case differs and
  duplicate groups; orphans and broken metas are read from their files, a hash the lifecycle asks for is computed then
  and committed into the file's row, committed facts are asked of the provider only when a run needs them). Its states,
  hashes and `Lifecycle` problems (with their `File` and the rule files' `Validation:` severities) come back as one
  delta against that view, committed only if the registry is still at that revision; otherwise the run is dropped and
  made again. A `SLifecycleDesc::bLive` registry ticks from `Pump` with the wall clock; otherwise a caller ticks
  (`Tick`, `Settle` with its own clock: tests) or runs a command.
- **Repairs.** A writer with `bRepairs` (only on the mounts it owns: `/Project` and its plugins, and `/Engine` too in
  engine-owner mode through a writer of the engine root; or `/Engine` for an engine owner) plans each repair into one
  op, and every re-GUID of one result into a single op (`PlanRepairOp`: the losers' `SubAssets` `$asset`s rewritten
  through the batch's map, their `Aliases`, `FormerPaths` and `FormerNames` left to the winner, which keeps the GUID
  they redirect to; the plan names the winner's meta, and it has to be read and to hold the GUID, else what was copied
  together waits together: `META003` stands with its fix-it, and the plan is made again after 1 s, then after twice as
  long each time while the waiting is in vain, up to 16 min; random GUIDs minted for the stand-ins when
  `Safety.DerivedAutoGuids` is off; a restore writes the verified `METAS` bytes as they were; a relink and a case fix
  are moves). The ops of one result join the queue that all operations of the process go through, the asset commands'
  too (`SubmitOp`), and run in one worker job through a `CAssetWriter` on the owner root, after `IsBusy` is asked once
  more and their expected writes are registered with the watcher (`ExpectWrite`); the touched folders are then
  rescanned. It is level-triggered: the rescan of a repair's own write proposes nothing. Each write carries what its
  planner read (nothing, for a create; the bytes, for a rewrite), and the writer checks it right before writing, on the
  first run and in a roll-forward alike: a meta that a sync delivered or a person edited after the plan is never written
  over. A whole op whose file changed is then given back unwritten, a step that changed during a run or before a
  roll-forward is skipped with a warning and never added to the VCS, and a create cannot replace a meta that lands at
  the last moment. No write makes a folder (a command's `MakeFolder` step does), and a meta whose source is gone is not
  created (an orphan meta is still rewritten). An op left half done, or planned before the writer finished an earlier
  one, is planned again by the next run rather than run over what the roll-forward wrote; none of these is a refusal. A
  meta beside a file the rules exclude is no asset's, so it takes part in no duplicate group.
- **Who keeps a GUID that two metas have.** A meta whose file is there wins over one whose file is not, whatever Git says of
  the two; then the committed one; then the one with the smaller path. While a file has been gone for less than
  `RemoveGraceMs`, nothing is decided: it may be a save, or git may be half through. So a `git pull` that writes the old `.meta` of an asset
  again which you have moved and not committed takes nothing from the asset: that meta is an orphan (`META002`), its message
  says where the asset is, and nothing is done with it by itself, since it may hold settings that a colleague changed and that
  are nowhere else. Where Git brought the old file back too, or somebody copied both in the Explorer, there are two assets,
  and the committed one keeps the GUID.
  `SAssetRegistryCounters::RepairsApplied` and `RepairsRefused` count them.
- **Holding for the VCS** (`[AssetsEditor] WaitForVcs`, default on): no automatic repair while the provider of a mount
  the process repairs `IsBusy`, and for `VcsSettleMs` after (another mount's VCS, a read-only `/Engine`'s checkout, holds
  nothing); `PeekBusy` is asked every 100 ms only while something waits on that hold. Whatever the switch,
  nothing automatic is written while the watcher holds events back (a burst, an overflow's rescan): the registry looks
  quiet then, but its tree is not the final one. A person's fix is a command, held by neither. A live host that
  detects its providers on a worker sets `bProvidersPending` and holds everything until the last `SetProvider`. The
  watcher's own hold (`SetVcsBusyQuery`) is the narrower `PeekRewritingTree` of every mount, so an open merge holds repairs
  but never hot reload; with `WaitForVcs=0` it is left unset.
- **What it remembers.** A repair the VCS refused stays a proposal with `VCS002` and is not tried again until an event
  on its path or an explicit fix, so a read-only file cannot spin. Every repair of a refused op shows its own `VCS002`
  (the losers of a dedupe set alike), and they are retried together: an event on any one of them, or the fix-it of any
  one, proposes the whole set again. A meta created beside a source `StatusOf` calls tracked, when the meta itself is
  untracked, is `VCS003` ("generated locally: commit it", with the provider's add command). In the editor the status
  table of version control says it, of every pair and alone ("Version control status"); a tool host has no table, and
  there the lifecycle asks once, in one `StatusOf` per provider, for the metas it made. A refusal ends with an event on
  its path or on a folder above it (a removal). A meta whose bytes hold CRLF is `VCS001`, checked once over every
  `METAS` copy and then on each meta touched.
- **For verbs and the panel.** `RunNow(SRepairOptions)` runs without delays and blocks until it has applied (the
  options' `Kinds`, `Paths` and `bDryRun`; the run's mounts by default), rescanning after each round. A repair of a kind
  the run leaves out is reported as one this process cannot make, with its fix-it, never dropped. `GetFixIts` gives the
  fix-its of a problem (the last run's, and the refused repair of a `VCS002`). `GroupRepairs` puts those that belong
  together into groups (a re-GUID with the other losers of its batch), and each group is one operation of the queue
  (`SubmitOp`): the editor gives them with its Repair command, a tool host with `ApplyRepairs` (`MetaVerbs.h`), which
  waits for them and lets the lifecycle look once more. `PlanRepairs` says which repairs an operation holds. "Keep A,
  alias B" reads the meta again first and rewrites it only while it is still the broken meta it was offered for.
- **Start-up.** The registry's `Start` rolls an operation the owner root's `OpJournal.log` holds unfinished forward
  before anything is scanned. `TakeOwnership(Root, Mounts, Providers)` is the hosts' form of it, which `CEngine` and
  AssetTool use through `ClaimAssetOwnership`: the `Owner.lock`, then the roll-forward, through providers detected then
  only when `HasUnfinishedOperation` says one waits; a process that does not get the lock rolls nothing forward and
  reports the unfinished operation. Neither finishes one that waits for a person (`CAssetWriter::FinishByItself`,
  `SOwnership::Waits`). A process that ended in the middle of a write leaves a file such as `.Rock.png.meta.4711-40.tmp`,
  which no version control system shows; whoever goes on with the operation or ends it deletes those beside the files that
  it writes, unless the process with that number still runs, and one that is ended also takes the folders with it that it
  had made for its files and that are empty. The editor's writer then detects its providers on a worker (`bProvidersPending`),
  and the Stats panel shows each mount's provider and `RepairsApplied` / `RepairsRefused`.

Nothing at run time creates a content file: `CMaterialLibrary`'s create-on-load writes went with M7, and
`CInputActionLibrary`'s, the last that did not go through the provider, with the library in M10.

## The meta verbs (M4, `Assets/Meta/Validation.h`, `MetaVerbs.h`, `Migrations.h`)

`validate`, `fix`, `new-meta`, `migrate` and `resave` (the verb table below) are thin AssetTool callers of Core: each
opens its registry with a lifecycle of its own (`SLifecycleDesc`, providers detected for the run's mounts, no live
ticks) and acts through `CAssetRepairs::RunNow`, so a meta a verb writes is derived, journalled and checked out exactly as
an automatic repair's. They are commands a person runs: no creation delay, no VCS hold, `AutoRepairMetas` and
`OrphanPairing` ignored; `DerivedAutoGuids` still picks the GUID kind and `AutoResolveDuplicates` whether `fix` dedupes.
Each acts on the run's own mount set, `/Project` and its plugins, or `/Engine` with `--engine`, never both. Every other
registry verb (`scan`, `status`, `query`, `refs`, `referencers`, `explain`, `list-rules`, `dump`) runs the lifecycle
once after its scan, over every mount and reporting only, with no provider but `status`'s, so it sees the `META`
problems gathering raises (a metaless file is a `META001` error: `scan` and `status` exit with 1); `scan` writes no
meta.

- **Who runs.** All five take the mount's writer lock unless the run is read-only, so beside another owner they exit with
  4. Only `validate` runs as a read-only guest when `Safety.GuestProcesses` says so (§5.9), reporting, and its META001s
  name the owner. The others, and `validate --fix`, exist to write: as a guest they exit with 4, and with `--ci` or
  `-Assets:ReadOnly=1` they are a usage error, as is `validate --fix --quick` (a meta's GUID needs its content's hash).
  `migrate --dry-run` is read-only by request itself: no lock, so it runs beside an owner.
- **`RunValidation`** is the one list `validate` prints and the Asset problems panel shows: every problem the registry
  holds in scope (Scan, Rules, Unclaimed, Analyze, Registry, and the Lifecycle's as the verb's report-only or repairing
  run committed them), plus the rules only it runs: `META005`; `META007`; a meta's unknown keys, a newer
  `FormatVersion`, settings its effective importer has no field for or no value of, and an `Importer:` pin this build
  does not know (warnings with no code, which `ResolveFile` ignores: the rules' value stands); `VCS001` for rule files
  and text sources (`--quick` reads none but the paths asked for); `VCS003` over every pair, one `StatusOf` per provider
  (its `File` the half the VCS does not track); `NAME002`; what the source code names, `REF006`, `REF008` and `REF010`,
  and a warning for each source file that cannot be read; since M10 `RULE003` for a primary asset outside its type's
  `Directories`, and, except in a `--quick` run, `NAME003` as information for a former name that no reference in the
  data uses, and `DATA010` from `Input.ActionKinds`, a warning per input map entry whose `KindOverride` it questions
  (for the paths asked for with `--quick` too); `MIG001` per repository root, and since M7 `MIG002` per `.frtmat.yml`
  asset of a root whose file records `documents.material`, since M8 per texture field of a material document whose
  texture is built in another space than its slot's, in a root whose file records `texture-colorspaces`, since M9a per
  `_mat<N>` material document left beside a remapped model in a root whose file records `model-materials`, and since M10
  per `.frtinputmap` or `.frtinputaction` asset of a root whose file records `documents.input` (the codes table's
  pattern). The rule files' `Validation:` severities apply to these too. `--ci` is clean with no error and no warning,
  so the code-0 warnings of a meta fail it as well; infos pass (`REF007`, which since M7 only a project behind has, and
  an unused former name's `NAME003`).
- **`--staged`** takes the paths from `IVcsProvider::GetStaged` (Git: what the pre-commit hook is committing, through
  the inherited `GIT_INDEX_FILE`); a problem is in when its subject is at or below one of them, or is its meta or source.
  `MIG001` is the root's: it is in when something staged lies in one of that root's mounts, so a commit of code alone is
  never refused for it, and content committed into a repository behind is. What the mounts' providers cannot list,
  being outside their content, is asked of a provider at each repository root: a staged mount rule file
  (`Config/Assets.yml`, the engine's `Core/Config/Assets.yml`) brings in that file's problems (`VCS001`, `RULE001`, named
  by the mount root), and a staged `Schemas/Migrations.yml` (a deletion too) that root's `MIG001`.
- **`migrate metas`** creates a meta for every file of class Asset or Raw that has none (a broken meta counts as one: it
  is never reminted), with `MakeCreateMetaGuid` over the mount's salt, its folded mount path and its content: two people
  who migrate one commit write the same bytes. It records itself only when no such file is left without a meta (a
  read-only file, a Git LFS pointer, a file an orphan meta matches, a lost meta: `fix` or `new-meta` settles each), so a
  run that crashed, or left one, is run again: it skips what exists and then records. A root whose file it cannot read
  (malformed, or a newer engine's `FormatVersion`) is refused before any meta is planned, as the step could never record
  itself there. `Schemas/Migrations.yml` lies
  outside every mount, so it is written after the op, through `AddToSharedFile`: after the provider's `CheckOut` of an
  existing file, and over what the file holds by then, so that the steps which others recorded meanwhile stay
  (`WriteFileIfUnchanged`; `WriteFileNew` where there is no file yet). Its format, through the canonical emitter, with
  no date, user or engine version so it merges as text:

  ```yaml
  FormatVersion: 1
  Applied:
    - documents.material
    - material-refs
    - metas
  ```

  (the engine's and both templates' file since M7; since M8 also `texture-colorspaces`, since M9a `model-materials`, since
  M10 `documents.input`).
  `validate` reports a root whose file lacks a required step as
  `MIG001`, and so do the hosts' gate below.
- **The step table** (M7; `Migrations.h`, Core's `PlanMigrations` and `RunMigrations` in `MetaVerbs.h`; decision 19).
  `migrate` runs the table's steps, each a function: `metas` (M4), `material-refs` and `documents` (M7),
  `texture-colorspaces` (M8), `model-materials` (M9a, available since its availability commit, which followed its
  content commit, M7 decision 19: `--all` runs it last). A step that migrates per kind is recorded by its parts,
  `documents.material` (M7) and `documents.input` (M10), each on its own, so a part left for a person holds no other
  back; a part counts only while its step is available. The gate and `validate`'s `MIG001` ask for each available
  step's name, or for its available parts' names; a recorded step this engine marks unavailable is kept and is not
  behind. A step is recorded once it is complete (nothing refused, no error; its problems alone decide nothing), never by
  a dry run, and a step left incomplete does not stop the next one. While the root's journal holds an operation that no
  start could finish (a file another program holds, a name the volume does not take), no step runs and none is recorded;
  each one's error names the operation and the journal (M10). A dry run previews no step after one that would
  write files, since each would run over what that step writes. The names a dry run's earlier complete steps would
  record count as recorded for the steps after it (`SMigrateContext::DryRunRecorded`). `--all` runs the pending steps in order and names the
  ones the root records already, and of a step with parts only the parts the root lacks (`documents.material: already
  recorded`); a named step runs whatever the root records, with every part (`migrate material-refs`, then `migrate
  documents`, also migrate a stray that `MIG002` names; `documents` alone takes one whose legacy header says
  `version: 4`). A part has a line of its own: `<part>: <n> file(s) written, <m> refused, recorded` (`recorded before`,
  `not recorded`; in a dry run `to write` and `a dry run: nothing written`).
  `--material-uses=<file>[,<file>...]` names the material-use recordings ("Materials (M7)") that the
  material steps compare over (and `model-materials` takes its call sites from). `resave --references` is gone:
  `migrate material-refs` converts legacy material references. The material steps are dev builds'
  (`Assets/Meta/MigrateMaterials.h`, `MigrateModels.h`); Release has no AssetTool.
- **`migrate material-refs`** (M7 decision 17). Every `.frtmat.yml` below v4 is read twice, by `LegacyMaterialReader`
  (the legacy runtime's read, over FRT's YAML parser since M7, yaml-cpp's null spellings and boolean words kept) and by
  the conversion with the registry's path index as resolver, read as the Material builder and the material asset type
  (until M9a the bridge) read a document. The two reads are compared with `DiffMaterialFields` over `SMaterial{}` and every
  default the `--material-uses` recordings record for the material's GUID (without the option, over `SMaterial{}` alone,
  which the output says); texture fields are compared as the files they open. Any difference aborts the
  root with nothing written. A file with comments, one whose texture path resolves to no asset with a meta, one that one of the two reads fails on (a value frt.Material's
  typed read does not take, such as a quoted number or a boolean word other than `true` or `false`; the field is named),
  and, without recordings, one with a partial colour are refused and printed for a person, and the others are
  converted. Completed colours and a dropped `blend.enable: true` are listed. The file becomes `version: 4`, `name:
  <name>`, then the canonical frt.Material document (its `$type` and `$version` included), so `migrate documents` only
  drops the header; until then such a file is `MIG001` for `documents.material`.
- **`migrate documents`** (part `documents.material`; decision 18). Each v4-header `.frtmat.yml` and its meta become
  `X.frt` and `X.frt.meta` in one journalled `Move`: the GUID stays and the old path joins `FormerPaths`. The canonical
  `.frt` is written where the `Move` puts it, after the two reads of each file compared as above. The path hints of
  `$asset` references to a renamed material in the root's `.frt` documents are refreshed (`fix-hints`
  writes all others); a referrer whose rewrite would pass the operation journal's 16 MiB step keeps its old hints, with a
  warning (the GUIDs still resolve). It refuses a file below v4, one with comments, one a read fails on, one whose `.frt`
  exists (naming both paths), and a material whose `.frt` would pass the 16 MiB step; it lists a `name:` that is not the
  file's stem. A `Move` the VCS refuses is `VCS002` and writes nothing. Both material steps write through one operation
  per root and print each file they migrated (`converted`, `renamed`, `refreshed`) only once the root's operation is
  written, or the plan with `--dry-run` (`would convert`, `would rename`, `would refresh`); an aborted root or a refused
  operation prints none, and a second run changes nothing. M7's content migrations converted the templates' 38
  materials this way (Blank 3, Demo 35), each step's content in a commit of its own before the commit that made the step
  available.
- **`migrate documents`** (part `documents.input`, M10; `Assets/Meta/MigrateInput.h`, dev builds). Every
  `.frtinputaction`, then every `.frtinputmap`, of the root becomes a `.frt` document ("Input actions and maps (M10)")
  in one journalled operation: the GUID stays, the old path joins `FormerPaths`, and the path hints that documents of
  the root have to a moved file are refreshed. Each document is read back and compared with what `Input.Legacy` read of
  the old file before anything is written; a difference aborts the root, and so does a document past the journal's 16
  MiB step. An action's name is its file's stem, whatever the file says inside; a map's entry is keyed by the name the
  map writes and references the action at the path that name gave it. The old code never opened that file, so a project
  may lack it: then the run makes it, with the kind of the first map (by path) that names it and the GUID `migrate
  metas` would give it, in the folder that is on the disk however the map spells it, and never where the rules or a link
  keep a scan out. The map's kind is what counted, so an entry whose kind is not its action's gets a `KindOverride`. It
  refuses, each with its line, the other files going on: a file without a meta (`migrate metas` first) or whose GUID
  another asset has too (`FRT.bat assets newguid` prints one, a person writes it into the copy's `.meta`), one with a
  line nobody can read, one whose new path would be too long for the Recycle Bin (the message has its length and the
  limit), one whose `.frt` exists already, would be another legacy file's too or no document under the project's rules,
  and a map with an empty or repeated action name or an action that cannot be settled. What a document does not keep of
  its old file (comments, unknown keys, options that count for nothing, an action's own name, a map's order of actions)
  is listed before anything is written, what the run did to a file once it is done. M10's content commits ran it on Demo
  (one map, four actions), then set the three movement actions to `Axis` in place of the overrides it wrote; the engine
  and Blank, no file.
- **`migrate texture-colorspaces`** (M8 decision 27; `Assets/Meta/MigrateTextures.h`, dev builds). Each texture of the
  root takes the colour space its uses need, so the material slot no longer decides it at run time. A use is a texture at
  a slot's space, the GPU scene's table: albedo and emissive `Srgb`, metallic-roughness `Linear`, normal `Normal`;
  occlusion has no slot and decides nothing. The uses are every texture field of every `frt.Material` document of the
  root whose `$asset` reference is non-null, in the document's effective tree (a field a `base:` decides is a use of the
  base and of each document that inherits it, and is rewritten in the base), and, with `--material-uses`, every recorded use whose material is in the
  root or missing (`-`): each texture leaf the material leaves undecided (through its `base:` chain) whose recorded
  default string is non-empty, anchored against the requested path's folder (`AnchorTextureMountPath`,
  `Assets/MountPaths.h`, equal to the runtime's claim for every recorded use of both templates). One space: the meta's
  `Settings.ColorSpace` is written where the effective space (rules plus meta) differs, with `SettingsVersion: 1` when the
  meta had no `Settings`. Two or more: the main space is the effective one if used, else the most used (ties `Srgb`,
  `Linear`, `Normal`), written likewise; `Settings.Variants` lists the other used spaces (and any variant the texture had,
  never the main space), and each document field that used a non-main space is rewritten to claim
  `{ $asset, sub: "variant:<Space>", path }` (a default-string use needs no edit: the GPU scene picks the variant by slot
  space). Since M9a (decision 41) its uses also hold every texture slot of every material with a build (Assimp imports it
  and Analyze declares its label: a `NoBuild` material claims no texture) of every `Model.Gltf` record of the root, read
  from the glTF's JSON through cgltf as Analyze reads it, each slot's image URI resolved to a texture record by the
  registry probe (as written, then decoded), at the slot's space, and the summary counts the glTF slots; a `base:`
  naming a model material ends a document's chain with every leaf decided. So `--material-uses` is optional (recorded
  default strings of standalone calls), and a root with glTF models is no longer refused without it; a glTF that does
  not parse is refused, leaving the step unrecorded, and a slot whose texture's image is a `basisu` one counts the image
  Assimp imports. It refuses the root, writing nothing, while `Schemas/Migrations.yml` does not record `material-refs`
  and while a `REF007` remains (in M8 also while the root held a glTF model and no `--material-uses`). It refuses a used
  texture without a meta (`META001` first), with a broken or newer meta, or whose
  meta sets a colour space per target. Before anything is written each use's claim is checked against the planned metas
  (resolved as the rules engine will) and the planned documents (their emitted bytes read back): any mismatch aborts the
  root. Metas and documents are written as one journalled operation of the root (one `CheckOut` of every file), printed
  as `wrote` (`would write` with `--dry-run`, which writes nothing), with a summary of the textures used, written and
  already right; a second run changes nothing. M8's content migration ran it on the engine, Blank and Demo, in a commit
  of its own before the commit that made the step available: Demo 45 metas (25 `Normal`, 20 `Linear`: 44 Sponza images
  and Skull's normal map, the one use only a recorded default string shows; 73 textures used, 28 already `Srgb`), no
  variant and no document; the engine and Blank, no file. The step sees a glTF model's materials only through the
  recordings: Demo's `Lantern.gltf` and `Cube.gltf`, which no world loads, got their three normal and
  metallic-roughness maps' spaces by hand from their glTF material slots (so Demo has 48 non-`Srgb` textures); since
  M9a the step reads glTF slots directly, and finds 0 metas to write on Demo.
- **`migrate model-materials`** (M9a decision 39; `Assets/Meta/MigrateModels.h`, dev builds). A model's
  `<stem>_mat<N>.frt` documents, which the pre-M9a runtime asked the material library for by name for each Assimp
  material index N, become what M9a's models read: each document the override of the model's imported material N - its
  `base:` names that material (`{ $asset: <model>, sub: "material:<label>", path: <model> }`, the label by Assimp's
  retrieval order, "Models (M9a)"; a native-id `base:` the document had is rewritten by label) and the model's meta lists
  it in `SubAssets.Remap` (`"<label>": { $asset: <document>, path: <document> }`), in Assimp index order. Ownership
  comes from the material-use recordings alone, by GUID: a document migrates when every recorded use of it is a model
  call of one model and one Assimp index; one used by several models or indices, or also standalone, is refused for a
  person; one used only standalone (Demo's `cube_mat0`) is left as it is. Without recordings, a document counts as
  migrated only when both its `base:` and the model's `Remap` name each other. The step refuses the root, writing
  nothing, while its file does not record `material-refs` and `documents.material`, and while the root holds a glTF
  model with a `_mat<N>.frt` document beside it (a `.glb` sibling counts) that is not migrated yet, no `--material-uses`
  names a recording and the root does not record `model-materials`: no runtime asks for a `_mat<N>` name after M9a, so
  only the uses recorded with the engine the project ran on before M9a (M7 or M8, `main`'s M6 having no recorder), its
  unedited version-9 module and `-Assets:RecordMaterialUses=<file>` (read-only is fine) say which documents a model used;
  a project made from the Demo template whose `BuildWorld` loads Demo's models as Demo does may pass this engine's
  `Core-Test/Assets/Golden/MaterialUses-Demo.txt` instead. Per file it refuses, the root's other files going on: a
  document or model meta with comments (compared first; the planned bytes are printed for a merge by hand), a model
  without a meta, a glTF that does not parse, an index with no label, a document with a `base:` of its own or one the
  model's `Remap` gives another document, a lost call site of a model not yet settled, a document without a paired
  meta, and a recorded model call site whose requested `_mat<N>` resolves to nothing while its recorded default differs
  from the imported material (the runtime gave that call a texture override no document held): its message says to
  create the empty document, which the next run then owns, writing the override as `albedo.texture`. Each document to
  write is compared per recorded call site: old(N), the recorded default overlaid with the document's keys, against
  new(N), the planned document built through the real pipeline (a transient `Material` build, whose `base:` runs the
  model's Translate step and the builder from the intermediate) and read back as the migrations read a built material
  (`DiffMaterialFields` over the migrations' record, M9a decision 61); any difference aborts the root with nothing
  written, printing per field `migrate model-materials: <document> (<model> <label>, call site model:<model>#<N>,
  default <hash>): <key path> was <old> and would be <new>`, then once the remedy (write `<key path>: <old value>` into
  the document to keep the old value, or edit the model's material in its source to take the imported one). A
  document whose `base:` is already in place is built and compared before its `Remap` entry is written. Its builds run
  in a build service of the step's own over the run's registry and the machine's DDC and never read or append the
  root's `BuildState` (a DDC value that does not read back is rebuilt; a refusal names the build's failure). The writes
  are one journalled operation of the root (each document through the canonical document writer, each meta through the
  meta writer, same GUIDs, LF); a second run (in a new registry) skips each document whose `base:` already names its
  label and each `Remap` entry already naming its document and writes nothing, and `--dry-run` prints the plan and the
  comparison and writes nothing. M9a's content commit ran it on the engine, Blank and Demo: Demo's 30 owned documents
  (Sponza 26, Duck 2, Skull 2) and 3 model metas, Duck's and Skull's `#default` documents gaining `albedo.texture`
  (`DuckCM.png`, `defaultMat_baseColor.jpeg`), 4 standalone documents left; the engine and Blank, no file.
- **The `MIG001` gate** (design §14.8; `FindMigrationGap`, `IsMigrationGateOn` in `Migrations.h`). A root behind the
  engine (its file missing, malformed, or without a step this engine has) is written by nothing but its migration.
  `CEngine::StartUp` opens a project behind read-only, as `[Assets] ReadOnly=1` does (no lock, no registry file, no
  meta; nothing at run time writes a material file since M7, nor an input file since M10), says so in an asset writer's
  window title, logs `MIG001`, and keeps engine-owner mode out of an engine behind. Only the interactive editor asks, in a
  blocking
  dialog: Yes opens the project manager with Migrate and Open (`FRT.bat assets migrate --all`, then the editor), No
  opens the project read-only; a scripted run, a headless host and the launcher only log. In M8 a project behind that
  held a glTF model could not be brought current that way (`texture-colorspaces` refused it without
  `--material-uses`); since M9a that step reads glTF slots itself, so Migrate and Open brings a project current unless
  it has a `<stem>_mat<N>.frt` beside a glTF model: then `model-materials` refuses it with decision 39's remedy (record
  the uses with the engine the project ran on before M9a and its unedited version-9 module, then `FRT.bat assets
  migrate --all --material-uses=<file>`), which the project manager shows, and the project stays behind. Until
  `model-materials` has run, such a project's models draw their imported materials, not their `_mat<N>` files.
  The project manager marks
  each project of this engine that is behind and offers Migrate and Open for it. AssetTool, for the run's own root
  (the project's, the engine's with `--engine`): a run that would write ends before the lock with exit code 1 and
  `MIG001` (`{"error":...,"exitCode":1,"code":"MIG001",...}` with `--json`); `migrate` runs, and so does `lock`, which
  writes nothing; a run that writes nothing (`--ci`, `-Assets:ReadOnly=1`, `migrate --dry-run`, `validate` without
  `--fix`) runs, and `scan` and `status` count `MIG001` as an error among their problems (exit 1): `scan` in its one
  object (`migration`), `status` as one more problem by code. A project that
  `FRT.bat new` makes has its template's `Schemas/Migrations.yml`, so it is not behind. A root whose file a newer
  engine wrote is `MIG001` and read-only the same way, but it is ahead, not behind: its message says to open it with
  that engine and names no migration, the editor's dialog only tells (no Migrate), its window title says "content of a
  newer engine", and the project manager marks it without offering Migrate and Open. The gate is `[Assets]
  MigrationGate`, default `MigrationGateDefault`, **on** since the engine and both templates commit their files (M4);
  `-Assets:MigrationGate=0` turns it off for one run. A test's scratch project that runs a writing verb carries a
  current file (`Core-Test/Assets/Meta/MigrationsTestUtils.h`).
- **`resave --metas`** rewrites in ops of at most 256 metas each, through the writer of the mount; a canonical meta is not
  touched or checked out.

## One file watcher (M2)

Every system that reloads files in dev builds learns about changes from one watcher instead of polling timestamps:
the asset registry (and through it, since M6, the streamable manager's asset reloads, which reload materials since M7 and
input actions and maps since M10), shader programs and the editor's input files. Release builds watch nothing.

### `platform::IFileWatcher` (`Platform/FileWatcher.h`)

Reports what the OS says happened under armed roots as portable events: root, path relative to it (UTF-8, `/`),
kind (`Added`, `Removed`, `Modified`, `RenamedOld`, `RenamedNew`, `Overflow`, `RootLost`), entry type and file identity
(the bytes `platform::Stat` reports, for pairing moves). It decides nothing. Windows: one I/O completion port thread
for all roots with `ReadDirectoryChangesExW` (extended information, 64 KiB double buffers), which only re-arms, parses
and queues; a completion with 0 bytes is an `Overflow`, the leading `REMOVED` of a case-only rename is dropped, a
deleted or renamed root is `RootLost` and is armed again once it is back. Opening directories and asking for a root's
final path - calls that block on a share whose server is gone - run on a second, low-priority poll thread (and Arm's on
the caller's thread), never on the completion thread. `platform::ProbeFileWriters` tells whether a writer still holds
a file.

### `assets::CFileWatcherService` (`Assets/FileWatcherService.h`)

Portable, on the owner thread (the engine's main thread). **Level-triggered**: an event only marks a path dirty; when
the path has settled, its state on disk decides what subscribers are told, so a lost event costs a rescan and never a
wrong answer.

| Rule | |
|---|---|
| Settling | a path is told after 200 ms without events, at most 2 s after its first; a removal waits `[AssetsEditor] RemoveGraceMs` (1000) longer |
| Coalescing | `Removed` then `Added` is `Modified` (git's unlink and write, atomic saves), `Added` then `Removed` is nothing |
| Moves | the two halves pair by identity within 150 ms into one `Moved`; a case-only rename is a `Moved` |
| Directories | one moved or copied in is enumerated once it settles (every file `Added`); one renamed is one directory `Moved` from where it was when the window began; one removed is one directory `Removed` (then an `Added` if a file took its place); without entry types (FAT, ReFS, shares) the disk is asked, a directory's own `Modified` is dropped, and a removal is told as a directory `Removed` |
| Bursts | more than 256 events without a pause hold everything until `[AssetsEditor] VcsSettleMs` (1500) of quiet, then one batch. While git rewrites the tree (`SetVcsBusyQuery`) everything is held too, and nothing is told while that is not known yet. What this process writes itself neither counts nor starts the wait again: the paths of `ExpectWrite` and of `ExpectPaths` until their deadline, its temporary files, its fences |
| Overflow, lost root | one `Rescan` of the root: compare what you hold with the disk, reload only what differs |
| Writers | a file a writer still holds waits (back-off up to 2 s, a warning after 10 s) |
| Self-writes | `ExpectWrite(path, hash, size, deadline)`: an echo with exactly those bytes is not told. `ExpectPaths(paths, deadline)` names the other paths of an operation (`AddOwnPaths`: both ends of a move, copies, what goes to the Recycle Bin, folders), which are told as ever and are no burst. What an operation that stopped halfway has left to do is named again with every later job, which may finish it |
| Verification off the frame | with a worker pool (`SetWorkerPool`; `CEngine` passes its own) the disk checks of settled paths - stat, writer probe, the self-write hash, and the stat that names an entry where the platform gives no entry types - run on the workers at High priority, one group per `Pump`, and a later `Pump` applies each group whole, so a burst's batch stays one batch; a path that changed meanwhile is checked again, a group the pool's drain drops is sent again, and `Flush` sends the checks it covers as a group of its own, waits at most 0.1 s for that group alone (not for older ones) and resolves inline what the pool has not got to by then. Without a pool (tests, tool hosts) they run inline |
| Subscriptions that do not verify | `SWatchFilter::bVerify = false` (for a subscriber that compares with the disk itself, such as the asset registry): told each settled path at once with the kind its events say - no writer probe, no self-write check, and a `Rescan` where a removed directory has something back in its place |
| Cap | at most `MaxChangesPerPump` (4096) settled paths are resolved per `Pump`, oldest first; a held release, a `Flush` and the files found below one directory that appeared are never split. With a pool the cap counts the checks a `Pump` applies and those still in flight: finished groups are applied only up to the cap (never split), and no new checks are sent while the pool holds a cap's worth |

`AddMount(directory)` before anything subscribes: a subscription inside a mount is watched from one root at the mount
(`CEngine` mounts every mount's content and rule-file directory, plugins included), since an open directory handle
keeps every folder above it from being renamed or moved, and a root per loaded file's folder would pin them all.
`Subscribe(directory, { Prefix, Extensions }, callback)` (the directory need not exist yet), `Unsubscribe`, `Pump()`
(once per frame: `CEngine::BeginFrame`), `Flush(directory)` (a fence file `.frt-fence-<pid>-<n>` in every root that
watches the directory - roots overlap when a directory was subscribed before one above it: everything older is told
now, and a root that loses events meanwhile is told its `Rescan` at once; for tests and scripted steps), `SetEnabled(on, onlyUnder)` (optionally for the roots in or above some directories
only), `GetStats`. `IsFileAffected(change, file)` is the rule loaders share: a change of the file's path, or of a
directory above it, and never a removal; `CAffectedFiles(changes).Contains(file)` answers the same for many files in
one lookup each. Paths compare as NTFS compares names (`MakePathKey`, `Containers/StringMap.h`: its upcase table, not
Unicode folding), through `platform::NormalizePath` and `platform::GetRelativePath` (`Platform/FileSystem.h`). `CEngine::GetFileWatcher()` owns one in Debug and Development (headless too;
null in Release and in tool hosts), its disk checks on `CEngine::GetWorkerPool()`. `[Assets] Watch` (default 1) turns it off.

### Subscribers

| Subscriber | Watches | On a change |
|---|---|---|
| `CPipelineLibrary` | the shader root, and the directory of any file a build read outside it | marks every program that read the file; `RebuildChangedPrograms` (the renderer) builds them again |
| `CEditorInput` | `Editor/Config/EditorInput.ini` and `Local/Editor/EditorInput.ini` | both read again on the next frame |
| `CAssetRegistry` | the content folder and the rule file (`Config/Assets.yml`) of every mount, and each root's `Schemas/Ids.lock.yml`; in a host with asset commands also the source folders (`GetSourceDirs`: the project's `Source/`, and `Core/Source/` where the process may write the engine's metas) | scans what changed, reads a changed rule file or id ledger again, and has the status table of version control ask again; a changed source file is read again for its `FRT_ASSET` (`CodeUses_T`) |

A removed file keeps what was loaded. The game module's DLL keeps its own exclusive-open "linker done" probe.
`CMaterialLibrary` and `CInputActionLibrary` were passed to game modules then (until ABI 11) and changed layout, so the
game module ABI became 7.
Since M7 the material library subscribes to nothing: its watcher, `SetFileWatcher` and the renderer's per-frame
`ReloadModifiedMaterials` are gone, and a material's file reaches it through the registry (`Pump`'s asset reload,
"Materials (M7)"), with no game-facing layout change (ABI 9). Since M10 the input action library is gone as well: an edited
action or map reloads through the registry like any asset, and `CInputMapEvaluator` follows its map's slot at the next
`Evaluate`.

### Scripted runs

Automation runs (an `[Automation]` key that makes a run scripted) and the editor's smoke tests are scripted:
`CEngine::StartUp` forces `[Assets] Watch=0` (nothing reloads behind a capture's back) and `[Assets] ReadOnly=1`
(the asset system writes nothing: no writer lock, so no registry file and no meta; its lifecycle only reports)
(`CAutomation::IsScriptedRun`, `ApplyScriptedRunRules`). The one exception is `-Editor:SmokeTestEdits=1` on a project
outside the engine checkout, which is that copy's writer. A
smoke step that needs the watcher turns it on for its own directories only (the input overrides' `Local/SmokeTest`; the
scratch copy and its shader copy) and flushes it after writing, so its result never depends on timing and nothing of the
checkout it runs in reloads behind its back. With `-Editor:SmokeTestEdits=1` the smoke test also edits files - a
material, which must reload (since M7 through the pipeline, polled every frame until its `Version`, since M9a its
slot's `ContentVersion`, rises:
`[smoke] ok <file> reloaded: version <a> -> <b>, roughness <r>, after <n> frames`), and a shader include, which must
rebuild exactly the programs that read it - and adds a
metaless 1x1 PNG, `Content/SmokeTest<Provider>.png`, whose meta the lifecycle must create through the copy's provider
and pair with its record (`[smoke] ok the lifecycle created ... through the <Provider> provider`), but only on a
project outside the engine checkout and with the shaders read from a copy, `-Render:ShaderRoot=<dir>` (dev builds).
`FRT.bat verify` runs it on a scratch copy of `Templates/Demo` made with `FRT.bat new` in `%TEMP%` (a git repository:
Git, and `git status` must list the PNG and its meta untracked, since FRT never stages), then once more on the same
copy with its `.git` deleted and nothing rebuilt (None). Since M6 it also runs it on scratch copies of `Templates/Blank`,
through Git and then through None, each on a fresh copy: there the smoke test also edits Blank's scene in the inspector
(the unsaved edit in its payload, across a module reload, Undo, then Redo and Save, canonical bytes through the copy's
provider), plays, stops and plays again, and exits with its payloads released (verification V19, V20, V22). Since M7
every scratch run also edits a material in the inspector ("The inspector (M6)"): the unsaved edit, Undo, then Redo and
Save, which the Git run's `git diff` confirms.

After its other steps the smoke test works in the Content Browser (`Editor/Source/SmokeBrowser.cpp`). In a project that
is only read it draws a folder, a search and two pickers, opens an asset, and checks that no file of the project, of
what the editor remembers of it (`Local/Editor`) or of the engine's content is new, gone or written. On a scratch copy
with `-Editor:SmokeTestEdits=1` it creates, imports, renames, moves, replaces, duplicates, deletes and undoes by
commands whose dialogs get their answers beforehand, and compares the bytes of every file of the project's content after
each undo. With a broken material in the project it brings the problems panel to the front and waits until the panel, by its
own refresh, lists what `validate` finds and draws the material's row. It then renames, drags and opens by keys and mouse
messages posted to the editor's own window. Delete does nothing to the selected asset while a dialog is open, and without one
it asks. The run closes the editor twice: a save that is refused keeps it open, and "Discard all and close" ends it with
exit code 0.
`-Editor:SmokeTestBrowser=1` runs these steps alone, and fails when the run may not write the copy or
`Content/SmokeBrowser` is there already. What the commands delete goes to the copy's `Local/SmokeTest/Trash`, not to the
Recycle Bin. A step that is not done in time says how things stand: the commands, the dialog, the mouse and the
keyboard, what the browser shows, what is selected, and what is in the run's folder.

## Tool host, worker pool, derived-data cache, shader cache (M1)

### AssetTool and `FRT.bat assets`

`AssetTool.exe` is the asset system's command line, a console host beside the editor and the launcher (Debug,
Development, Development-Headless; Release cannot load a game module, so it never runs tools). Since M5 it loads the
project's game module like the editor, so the module's reflected types are known: with `--engine`, without a project,
or when the module is not built it runs with Core's types alone, and a built module that does not load is one warning
line. `FRT.bat assets <verb>`
runs it (building it first when it is missing or stale) for the current project, or for `/Engine` with `--engine` -
run from the engine checkout's own `FRT.bat`: a project's `FRT.bat` always names its project, and AssetTool refuses
`--engine` with a project (exit code 2).

| Verb | Does |
|---|---|
| `help [verb]` | lists the verbs, or explains one |
| `newguid [n]` | fresh GUIDs for builder versions and built-in assets, as text and as a C++ initializer |
| `lock` | holds the mount's writer lock until Enter (for tests and scripts) |
| `ddc stats`, `ddc gc [--max-gb=<n>]`, `ddc verify [--ddc=<dir>]` | the derived-data cache: counts, LRU trim (a dry run with `--ci`), re-check and delete corrupt files |
| `scan [--engine]` | scans the mounts into the registry and, under the writer lock, writes the snapshot (`--engine`: `Engine.snapshot`); with `--ci` writes nothing. It never writes a meta: its lifecycle only reports, so a metaless file is a `META001` error and stays `PendingMeta` (the meta verbs below write them). Exit 1 on an error-severity problem |
| `status` | problems by code, severity and source; each mount's VCS provider (detected, so git runs once per mount) and its files waiting for a meta (`PendingMeta`); unclaimed files by folder and extension; the scan state; the DDC's size; since M6 a "builds" section, the build steps `BuildState` holds as failed or crashed (decision 54), each an error with its diagnostics; since M9c a "Tools:" section, each tool's executable and version (or "(its version is learnt at its first export)") or `unavailable (IMP010): <reason>`, located and never started, then `Importer unavailable: none` or one line per `ImporterUnavailable` record with its importer and reason ("DCC sources (M9c)"). An unfinished operation that waits for a person is one of the errors, with its text. Exit 1 on an error-severity problem |
| `query "<text>" [--columns=a,b] [--limit=<n>] [--rows] [--cooked[=<target>]\|--cooked-registry=<file>]` | the records a query matches (default columns `$Name,$Type,$Path,$Size,$Problems`; several arguments are one text; a term with one dash is text, so `query -label:Debug` and `query "-label:Debug type:Model"` work, and after `--` every argument is; `--rows` matches the rows of data tables instead, as the text's `rows` does (`query "table:Ammo Damage>10" --rows`), with default columns `$Name` (the row's key), `$Path` (`<table>#<key>`) and every tag key of the rows' types that is not Hidden, in column order, enums by name and numbers with their units, as the Data Browser shows them). `--cooked`: the query as `CAssetManager::Query` (with `--rows` or `rows` as `QueryRows`) runs it in a package of that target (without one: of this build's), over what a cook ships and in a package's order (the order key, then the asset's id, then the row's): `COOK004` for what a package has not, default columns `$Name`, `$Type`, `$Path` and each cooked key of the results' types; exit 1, once it has printed, when a record that ships is not settled. `--cooked-registry=<file>`: the same over the `AssetRegistry.bin` of a cook or a package, whatever its target, with no registry of the project's; exit 1 with `LOAD005` for a file this executable does not mount |
| `refs <asset>` | the edges an asset declares, with flags and field paths (`<asset>`: a mount path, `#label` for a sub-asset, or a unique name, resolved as `dep:` resolves it) |
| `referencers <asset> [--transitive]` | the edges that reach an asset; with `--transitive` every record that reaches it (`ref:~X`) |
| `explain <file>` | a file's importer, class, settings, cook rule, chunk and labels (the meta's marked authored), each with the rule file and line or the meta that set it (`Content/Art/Assets.yml:4 (rule 2)`, `Content/Art/Rock.png.meta:5`), the rule files consulted, notes, its meta (file, state, GUID), the aliases and former paths that resolve to its record, and the names it had as a primary asset (its meta's `FormerNames`, the id ledger's), those that find nothing or another asset marked `NAME003`; `<file>` is a mount path or a disk path (absolute or relative to the working directory). Where no file is, the first line says so, the rest is what the rules would make of one, and the exit code is 2 |
| `list-rules` | every rule file of the mounts with its normalised entries; with `--json` exactly Rules.cache's lines (it writes no Rules.cache: an M3 deviation, only the lock holder writes it) |
| `dump registry [--text\|--json] [--mount=<name>,...]` | the deterministic registry dump (design §5.3; the golden files), of every mount or the ones named |
| `dump bundles <asset>` | the bundles of a primary asset: each name its type declares, the members a package holds of it, what a request for that bundle loads besides the asset (a member that is a primary asset brings its own members under the same name), and the members the package leaves out. An asset that is not primary is a usage error (exit 2) |
| `dump types [--cooked[=<target>]]` | the types a record can have, by name: the asset type, the primary alias, the bundles, and every tag key with its value type, the cooked ones marked. `--cooked`: what ships of them for that target (without one: this build's): how many assets and sub-assets of each type and which keys a runtime query can name, then the rows of the shipped tables by row type, one without `meta::CookRowTags` saying that no runtime query reads its rows; exit 1, once it has printed, when a record that ships is not settled |
| `dump asset <asset> [--target=<T>]`, `dump chunk <file>`, `dump cooked-registry <file>` | (M6) an asset built through the build service, each chunk read back from the DDC and checked against its raw hash, with its §11.3 container (versions, type id, imports, bulk values) and, for a data asset, its payload read back through the reflected cooked reader and written as its document (since M7 a material's as `present mask <hex>: <the decided leaves' key paths>` and then its stream read back with `ReadCookedTree` and written as its document, its texture references by GUID; since M8 a texture's header - format, size, colour space, mip count, mean colour as floats and bit patterns, tight and footprint bytes - and its mip table: each mip's size, row pitch, rows, its chunk or its bands' chunks with the rows a band holds, and its offset there; since M9a a mesh's header - counts, vertex and RT layouts, flags, bounds as floats and bits - each section and each stream's chunk (a target without an RHI: no RT stream), and a model's import table - its mesh import and each material import with the id it names; every container is read through `ReadCookedContainer`, which refuses one of another version with its reason, and a texture for a target without an RHI is one with no build); a loose cook's chunk file (`Content/Chunks/<aa>/<id>.chunk`), each chunk checked against the `CHUNKS` entry of the cooked registry beside it; a cooked registry's deterministic dump (header, sections with their hashes, types, records with their chunks and hard dependencies, aliases, paths, primary names - an earlier one as `(by a former name, <hash>)` -, bundles with their members, and the tables runtime queries read: rows, columns with their types and how many values each has, key ids) and whether this executable would mount it (`LOAD005` otherwise). Exit 1 when a chunk does not match its hash or the file is no cooked registry |
| `validate [paths] [--staged] [--quick] [--fix] [--ci]` | design §13.4 over the run's own mounts (below): the registry's problems, the lifecycle's, and the rules only it runs. `--staged`: the files the VCS has staged (Git), a mount under `None` whole; `--quick`: the lifecycle hashes nothing (no new file is paired or given a meta by content) and no text source is read but the paths asked for; the scan still analyzes, and so hashes, new and changed files; `--fix`: `fix` first. Since M5 also the documents' and tables' problems (`TYPE001`-`005`, `DATA001`-`009`, `ROW001`, `REF002`-`004`, `REF009`, `NAME001`), `META010` (a root whose mounts have `Safety.IdLedger` on and whose `Schemas/Ids.lock.yml` lacks a live redirect), a table meta's `SubAssets.Renamed` written without `row:` (a warning), since M10 `RULE003` (a primary asset outside its type's `Directories`), `NAME003` (a former name that resolves to nothing, and, without `--quick`, as information one that no reference in the data uses) and `DATA010` from `Input.ActionKinds` (a `KindOverride` of an input map that differs from its action's kind or repeats it; with `--quick` only for the paths asked for), what the source code names (`REF006`, `REF008`, `REF010`, and a warning for each source file that cannot be read), `NAME002`, and the project's schema lock against the game module's types (`TYPE002`; in a whole-project run, or with `--staged` when the lock itself is staged). Without the game module (not built, or it does not load) a document or table whose type is not registered is not reported: one `TYPE001` info on `/Project` says how many were not checked and that the lock was not either, so a fresh clone passes `--ci`. An unfinished operation that waits for a person is an error of every run, `--staged` too. A path that leads to no file, no folder and nothing that the registry knows is a usage error: "there is no /Project/Nowhere", exit 2. Exit 1 on an error, with `--ci` also on a warning (infos pass) |
| `fix [paths]`, `fix --retry`, `fix --abandon` | `validate --fix` under another name: the safe repairs (create a missing meta, restore a verified copy, fix a meta's case, re-GUID duplicates while `Safety.AutoResolveDuplicates` is on; a `.frt` copy's `$asset` references to the other copies of its batch follow their new GUIDs, in the same op), then (M5) the row pin of each `REF002` that names the row which took the lost id's place (`$id` written into that row of the `.frt` table, as "Pin row" in the Asset problems panel does), and the id ledger of each root whose mounts have `Safety.IdLedger` on gets the redirects it lacks (exit 1 when one could not be written); then what remains. Never a relink, "keep A, alias B" or a canonical rewrite. With `--retry` or `--abandon` it is about the operation that an earlier run left unfinished and nothing else, as the two buttons of the Asset problems panel are: `--retry` goes on with the files that are there now, `--abandon` ends it where it stands, puts back files that got lost on the way and leaves every other file as it is. `--retry` is refused while git's stash holds files of the operation. Exit 0 when it is done or when nothing is unfinished, 1 when it could not be ended or left files as they were, which it names |
| `scan-code [--fix] [--dry-run]` | every use of `FRT_ASSET` in the project's `Source/` (with `--engine`, in `Core/Source/`) with its place, its form and the asset it names, then the problems, with the severities that the rule files' `Validation:` gives them. `--fix` writes the right GUID and path into the uses of `REF010` and `REF006` and lists those it left, each with the reason; with `--dry-run` it only says so. It takes no writer lock, so it runs beside an open editor. Exit 1 for an error, a `REF008` unless the rules make it an info, a whole asset's use that could not be fixed and a file that could not be read; with `--ci` for any warning |
| `new-meta <file...>` | a meta now for each file named, with the GUID automatic creation derives (not gated by `Safety.AutoRepairMetas`); a file that has a meta, or takes none, is an error, and then nothing is written. Exit 1 then |
| `move <asset\|folder>... <to> [--together] [--dry-run]` | moves or renames files and folders with their metas, companions and rule files. Whatever names them by their GUID goes on finding them, and a file's meta keeps the path, a primary asset's also the name, that it had (`FormerPaths`, `FormerNames`). So does what names a moved file by its path, as a glTF does its images; a glTF that moves without its images loses them. `--together` takes along what uses a moved file by its path and what a moved file so uses, if one of them would be lost else, to a folder that holds none of them only: with it such a rename, or a move within the folder, is refused |
| `duplicate <asset\|folder>... [--to=<path>] [--together] [--dry-run]` | copies with GUIDs of their own, beside the original under the next free name (`Rifle_1`) or to `--to`; what a copied folder's files say of one another they say of the copies. With `--to` the original may lie in a mount that the run only reads, as `/Engine` for a project's. A copy in another folder looks from there for what it names by its path, as a glTF does: what it would not find is listed as left behind, with the file of that name that it would find there instead, if there is one or the same command brings one, and `--together` copies that along, to a folder that holds none of it only |
| `delete <asset\|folder>... [--dry-run]` | to the Recycle Bin, through the version control system, with the metas and with each file beside or below an asset that is none itself and that nothing else uses (a glTF's `.bin`); the assets that it used stay. Whoever refers to them is named and then has a reference to nothing (`REF001`), or, where the id ledger leads on from what goes (it was consolidated once, and that was undone) or another asset had the name or the path before, to the asset that a note names: `consolidate` puts another asset in the place of one that is still used |
| `migrate <step>\|--all [--dry-run] [--material-uses=<file>[,<file>...]]` | content migrations (design §14.8) through the step table (`Migrations.h`; M7 decisions 17-19): `metas`, `material-refs`, `documents`, `texture-colorspaces`, `model-materials`, in that order, each a function; a step this engine cannot run yet is refused naming the milestone that brings it (exit 2). A step records itself in the root's `Schemas/Migrations.yml` once it is complete (nothing refused, no error); `documents` records each of its available parts instead (`documents.material` from M7, `documents.input` from M10). A named step runs whatever the root records; `--all` runs every pending step (one whose names the file lacks) in order and names the ones it records already. `metas`: a meta for every included file that has none, with reproducible GUIDs; recorded once no file is left without one (exit 1 until then). `texture-colorspaces` (M8): each used texture's colour space written into its meta (`Settings.ColorSpace`, and `Settings.Variants` for a texture used in two or more spaces, whose documents' fields then claim `sub: "variant:<Space>"`), from the material documents' texture fields, since M9a the glTF models' material slots, and with `--material-uses` the recorded default-string uses; refused while the root does not record `material-refs` and while a `REF007` remains (until M9a also in a root with a glTF model but no `--material-uses`). `model-materials` (M9a): each `<stem>_mat<N>.frt` document a recorded model call used becomes the override of the model's imported material (its `base:`, and the model meta's `SubAssets.Remap`), compared per recorded call site through the real pipeline first; it needs `--material-uses` while such a document is not migrated and the root does not record the step ("The meta verbs"). `--material-uses` names the material-use recordings (§14.1; comma-separated, each relative to the working directory unless absolute) that the material steps compare over and from which `texture-colorspaces` takes the default-string uses; an empty list or a missing file is a usage error. `--dry-run` writes nothing, neither content nor the registry's own `Local/Assets` files: it is read-only by request, as `--ci` is, so it takes no lock and runs beside an open editor. Its preview is the run's: a file or meta with the read-only attribute, which the run leaves without a meta, is listed as refused. A dry run previews each step over the tree as it is, so once one step would write files the steps after it are not previewed (`not previewed`: each waits for that step, whose run they would build on, and counts neither way); run that step, then preview again. A step that would write no file but would record itself counts as recorded for the steps after it, so `texture-colorspaces` previews after a `material-refs` that has nothing to convert, as the run records `material-refs` first; `migrate texture-colorspaces --dry-run` alone still refuses a root that does not record it. A root whose `Schemas/Migrations.yml` cannot be read (malformed, or a newer engine's) runs no step (exit 1). Exit 0 when every step that ran is complete, 1 when one left a file for a person or failed (its problems alone decide neither its record nor the exit code), 2 for a usage error, 3 for an internal error |
| `resave --metas` | every meta that parses and is not canonical (`META005`), rewritten as the emitter writes it, as its own commit; a broken meta is left alone, and so is one a newer engine wrote (a `FormatVersion` past this build's). There is no `--references`: `migrate material-refs` converts legacy material references (M7 decision 17) |
| `resave --type=<T>\|--redirected [--drop-unknown=Type.Field]` | the `.frt` documents of a reflected type (a data asset of `T`, a table whose `$rowType` is `T`, every table for `frt.DataTable`; the name or a former name in any case, or a unique short name: decision 28), or those `is:redirected` lists, brought to their type's current version and names (upgraders, `FormerTypeNames`, `FormerNames`) and written through the one document writer (canonical bytes; references kept as read), only where those bytes differ, through the VCS and the op journal, as their own commit: a second run writes nothing. `--drop-unknown` (comma-separated) removes a key that is no field of `Type` any more from every object of that type; it never takes a `$`-key (`$id`, `$note`). Only assets are read: a `.frt` the rules exclude is never written. A document a newer build wrote (`TYPE005`) and one the importer reports as `TYPE001` (its type or row type not registered, e.g. without the game module; no `$type` or `$rowType`; a type that is no document type, such as a row type written as `$type`) are left as they are and listed; a rewrite past the op journal's 16 MiB per step is refused alone (exit 1) and the others are written; a CSV table `is:redirected` lists is a person's edit |
| `replace <asset> <with> [--skip-unwritable] [--dry-run]` | every reference to the first asset becomes one to the second, which has to have what is referred to, of the type that the referrer wants; the first asset stays as it is. An asset is a mount path (with `#label` for a sub-asset or a row), a path on disk or a GUID, also one that nothing has any more (`REF001`). A GUID or a path that another asset took over is refused, with the name of that one: what was meant for the one that went is not done to the other (as `<with>` and `<into>` it is taken). Refused before the first write, with a line for each, where a referrer cannot be rewritten: a cell of a CSV table and the source code (each with its line), a glTF's URI, a bare path or name; `--skip-unwritable` leaves those as they are and changes the rest. A file that has changed since the registry read it waits: nobody has looked at what it refers to now |
| `consolidate <asset> <into> [--dry-run]` | the first asset goes to the Recycle Bin, and the second takes over all by which it was found: its GUID and `Aliases`, its path and `FormerPaths`, its primary name and `FormerNames`. No referrer is written. Refused for two types, for a meta that is broken or a newer engine's, and where somebody refers to a sub-asset or row that the second does not have, or has under another id, or by an id that a row had before which does not lead to it there: replace those references first (the first five are named). Does not run while a source file cannot be read: it may name what goes |
| `fix-hints [paths] [--dry-run]` | the `path` beside each GUID becomes the asset's of today, in the files and folders named (default: every mount of the run) and in what refers to them; a second run changes nothing |
| `fix-references [paths] [--dry-run]` | `fix-hints`, and whoever refers by a GUID that another asset took over, or by a row's former key, refers by today's (`REF006`). A bare path or name that is a former one is listed: only a person can say what it shall be |
| `prune-aliases [assets] [--dry-run]` | takes out of a meta's `Aliases` what no file of the mounts and no `FRT_ASSET` says any more (default: of every asset that has some), and says of each that stays who still has it, or cannot be read and may, or to which other asset the id ledger would lead without it. Does not run while a source file cannot be read. With `Safety.IdLedger` on the id ledger gets what it lacks first, and nothing is pruned when that fails |
| `types [--markdown]` | every named reflected type (structs, enums, flag enums, custom value types: Core's, and the game module's when it loads) with its kind, role, version, module, base, former names, fields (type, flags, former names), enum entries and computed tags, then the asset types; `--markdown` writes the same as a Markdown reference. Without the module it lists Core's types and says so on stderr. No writer lock |
| `schemas [--check]` | the one JSON Schema of `.frt` documents (design §6.8): with `--engine` Core's types into the committed `Schemas/frt.schema.json` (through the VCS provider: `CheckOut`, then an atomic write); for a project Core's and the game module's types into `Local/Schemas/frt.schema.json` (Core's only, with a warning, when the module is not built or does not load). Written only when its bytes change. `--check` writes nothing and exits 1 when the file is missing or differs from what the code gives (CRLF in the working copy is no difference); for a project without its module it says what it did not check and exits 0. Needs a build with editor data (not Release); no writer lock; with `--ci` (a read-only run) a write is a usage error (exit 2), `--check` is allowed |
| `schema-lock [--update]` | the module's schema lock (design §6.6): with `--engine` `Schemas/Core.types.lock.yml`, for a project `Schemas/<Module>.types.lock.yml`. Without `--update` it checks the committed lock against the code and exits 1 on `TYPE002` (a missing lock of a module with types included); a lock that holds but does not list types or fields added since says so and passes. `--update` writes the code's lock through the VCS provider (and removes it, through the provider, for a module with no named types), noting each `TYPE002` it writes over; it refuses (exit 1), writing nothing, without the game module, over a lock with merge conflicts (resolve them first: the check names the line), when the type registry refused one of the module's types (at registration or at finalize), or while the code itself breaks a lock rule (a former type name that a live type has, or that two types share: `TYPE002`, which no lock fixes); with `--ci` (a read-only run) it is a usage error (exit 2). A project's check without its module says so and exits 0. No writer lock |
| `build [--target=<T>] [--determinism-check] [--retry] [query]` | the outputs of the assets a query matches (the search syntax of `query`; every record without one) built into the derived-data cache through the build service every host shares (M6), for this build's target or the one named (`Win64-D3D12`, `Win64-Headless`); a record with no build is skipped: one whose importer names none (a table's row, a `.frtmat.yml` since M7; a texture until M8), and since M8 a texture for a target without an RHI (`Win64-Headless`), whose builder needs one. Prints each failure (a step that failed again while its last good output stays in service too), then the counts: built (builder runs), hit (DDC and `BuildState` hits), failed, skipped. `--retry` clears crashed and failed steps first; `--determinism-check` builds each step twice with the DDC bypassed and compares the bytes, a difference being `BUILD002`, and stores neither build (the upstream steps a check needs, a Translate-fed record's ordinary Translate step among them, build and store as any build's do; since M9c the run's pending-label exports are stored too, and a tool step's `BUILD002` appends the tool's verdict to `ToolVerdicts.txt`); `-Ddc:Verify=<percent>` rebuilds that share of the DDC hits and compares them (`BUILD002`). Since M9c it first analyzes every `.blend` again (a header read and its inputs' stats) and resolves the run's pending labels (a `.blend` analyzed before its export, or whose input changed since the snapshot, gets its sub-assets; after `--retry`'s clearing), a tool step's `--determinism-check` runs across two Blender processes, a `.blend` without Blender, or a sub-asset of one, fails `FAILED <path>: IMP010: <why>`, and a `.blend` whose successful export left its labels unfound fails with `its export succeeded but its labels were not found by its re-analysis` ("DCC sources (M9c)"). Appends `Local/Assets/BuildState.log` and `BuildJournal.log` only under the writer lock; `--ci` and a guest keep them in memory. Exit 1 on a failed step or `BUILD002`, 2 on an unknown target or a query that does not parse |
| `cook [--target=<T>] [--loose] [--development-content] [--keep-going] [--verify]` | (M6, cook v0, design §11) the data assets, tables, materials (M7), input maps and actions (M10), textures (M8: every included image, and each `variant:<Space>` sub-asset as its own asset with its own chunk file and `PATHS` entry `file#variant:<Space>`), models and meshes (M9a: each `Model.Gltf` record's model, its `mesh:#flat` and its `material:` sub-assets, each its own asset; a `.gltf`'s companions listed in `CookedSources.txt`; since M9c each `Embedded` `image:` sub-asset as its own texture, `PATHS` entry `file#image:<label>`, and `.psd`, `.kra`, `.ora` and `.blend` sources like their kinds' others, every `.blend` analyzed again and its pending labels resolved first, and a `Model.Blender` record without Blender an `IMP010` error; `CookReport.json`'s `toolVersion` per tool-built model: "DCC sources (M9c)") and raw files (fonts) of the run's mounts, cooked for each target named (a target, or a platform: `Win64` is every target of it; default this build's own) into `Local/Cooked/<Target>/`: `Content/Chunks/<aa>/<AssetId64>.chunk` (one file per asset, the Header chunk first and each bulk chunk at a 4 KiB boundary, the DDC's stored bytes unchanged), `Content/AssetRegistry.bin` (the cooked registry, with its `CHUNKS` section; since M10 format 3), `Metadata/CookReport.json` (per asset its sizes and first instigator; totals; no time, no absolute path) and `Metadata/CookedSources.txt` (for the packager: the mount paths of every file whose main asset the cook converted or the target excludes - for `Win64-Headless`, which builds no texture, every image, which it needs in no form -; since M10 a version 1 input file too, which nothing is cooked from; a file whose main asset nothing builds is never listed for a sub-asset cooked from it or excluded by the target, so it ships). Everything is written into `<Target>.tmp` and moved into place only when the whole cook succeeds. The cook set is every included asset of those kinds minus `Cook: Never`, `EditorOnly` and, without `--development-content`, `DevelopmentOnly` (the target's `Targets:` blocks and the meta applied) and target-excluded ones; a reference that reaches anything but a cooked or target-excluded asset is `COOK001` with its instigator chain, and so is one to a sub-asset of a cooked kind that nothing builds (a glTF's external `image:` entry, naming the image file, or since M9c an embedded one with no build, and since M9a a glTF-native `mesh:<name>` entry or a material Assimp does not import) and (M8) an import of a cooked Header that no reference of the asset makes - a material imports the textures its `base:` gives it - unless it is cooked or target-excluded, named on the importer with the import and why (an import some reference reaches stays the closure's: a `meta::NoCook` field's reference is imported and never required cooked); an id or path-hash collision is `COOK002`, and a cooked asset's error (its record's problems, a validator's `DATA010`) or failed build (`BUILD001`, with the step's failure text, the scheduler's failures included) fails the cook; a record whose importer names no build (a leftover `.frtmat.yml`, `.frtinputmap` or `.frtinputaction`) is excluded, with the reason. Prints (M9a) its `translated` and `imports` counts and (M10) how many assets it excluded, and since M9c, after the cooked (or failed) line, `tools: located <n> started <n> exports <n> retries <n> kills <n>` in text mode too (the JSON summary's `tools`), which `FRT.bat package`'s cook (`-Run=Cook`, no `--json`) prints and verify's package steps check. `--keep-going` lists every failure instead of the first; `--verify` cooks twice into `Local/Cooked/<Target>.verify/`, each from an empty DDC of its own, and compares the bytes (kept when they differ; an earlier verify's directory is deleted first), and since M8 reads every chunk of the first cook back from its chunk file and checks it against the raw hash and size of the DDC value the build service located for it (M8 decision 2's package-side check; a failure is a difference), and since M9a prints each cook's `translated` and `imports` (from an empty DDC, each cooked glTF record's once). `--loose` is M6's only layout (the `.frtpak` container is M12's). Builds append `BuildState` only under the writer lock. Exit 1 on a failed cook or a `--verify` difference, 2 on an unknown target, 3 when an earlier verify's directory cannot be deleted |
| `why <asset>` | (M6) what the last builds and cooks know of an asset: each `BuildState` step (status, key, inputs, diagnostics), then per target its first instigator chain and rule source in the last cook (`CookReport.json`), or why that cook left it out |
| `size [--target=<T>] [--top=N]`, `size --ddc` | (M6) each cook's size from its `CookReport.json`: assets, raw, stored and chunk-file bytes, totals per asset type and per chunk (textures among them from M8: raw, their RGBA8 mip chains; stored, after zstd), the N largest assets (default 20), and the bytes of each section of the cooked registry (M10), which a package keeps in memory whole. `--ddc` (M8, design §11.7's DDC half) prints instead, per asset type, the derived-data-cache values the mount's `BuildState` points at - every step's latest record, a failed step's last good values included, whichever target built it - each value once by its raw hash (count, stored and raw bytes), then their total (since M9a a Translate step's values as `Intermediate`, found by the step's builder); it takes no `--target` or `--top` (exit 2), and with no `BuildState.log` yet it says so and exits 0 |

The registry verbs need a project or `--engine`. Each builds its own registry (snapshots read, an incremental scan,
deltas committed strictly in sequence order, the lifecycle run once, reporting, unless the verb runs its own) and writes
nothing unless it is `scan` holding the lock, a meta verb (below) or one of the verbs that make an asset command ("The
commands as verbs"). A query that does not parse or compile, and an `<asset>` that names no record or several, exit with
2 and the positioned message. Their `--json` lines (stable fields):

| Verb | Lines and fields |
|---|---|
| `scan` | one: `verb`, `mounts`, `owner` (`Project`/`Engine`), `writer`, `files`, `records`, `subEntries`, `folders`, `analyzed`, `hashed`, `reEvaluated`, `scanned`, `committed`, `loadMs`, `totalMs`, `errors`, `warnings`, `infos` (`errors` counts `MIG001`), `snapshot` (the file written, else ""), `migration` (while the `MIG001` gate is on and the root is behind the engine: its message, else ""); since M9c `translated` (0) and `tools` (`located`, `started`, `exports`, `retries`, `kills`) |
| `status` | `{"kind":"scan"}` (`mounts`, `state`, `files`, `records`, `subEntries`, `folders`, `totalMs`, `analyzed`, `hashed`), one `{"kind":"mount"}` per mount (`mount`, `provider`: `Git` or `None`, `pendingMetas`), one `{"kind":"problems"}` per (`code`, `severity`, `source`) with `count` (a root behind the engine while the `MIG001` gate is on: `MIG001`, `error`, `Lifecycle`, 1), `{"kind":"operation"}` for an unfinished operation that waits for a person (`outcome`: `waits`, `message`), one `{"kind":"unclaimed"}` per (`folder`, `extension`) with `count`, `{"kind":"ddc"}` (`ddc`, `exists`, `error`, `contentBytes`, `totalBytes`, `files`), one `{"kind":"build"}` per failed or crashed step (`status`: `Failed` or `Crashed`, `step`, `asset`, `builder`, `label`, `target`, `diagnostics`), since M9c `{"kind":"tools"}` (`tools`: one `{name, exe, version, available, reason}` per tool) and one `{"kind":"importerUnavailable"}` per record (`asset`, `importer`, `reason`), `{"kind":"summary"}` (`errors`, `warnings`, `infos`; since M9c `translated` and `tools`) |
| `build` | one `{"kind":"build"}` per asset whose step failed (`asset`, `result`: `failed`, or `failed-kept-last-good` when its last good output stays in service, `message`), then `{"kind":"summary"}` (`target`, `assets`, `built`, `hit`, `ddcHits`, `stateHits`, `failed`, `skipped`, `checked` and `differed` of `--determinism-check`, `verifyMismatches` of `-Ddc:Verify`, `writer`; since M9c `translated` and `tools`) |
| `cook` | one `{"kind":"problem"}` per failure (as `validate`'s; a failed build has `"code":""` in M6 and `"code":"BUILD001"` since M7), then per target `{"kind":"cook"}` (`target`, `succeeded`, `output`, `assets`, `problems`, `chunkFileBytes`, `registryBytes`, `cookId`, `built`, `hit`, `ddcHits`, `stateHits`, `retried`, `translated` and `imports` (M9a), `excluded`, `milliseconds`); `--verify`: one `{"kind":"difference"}` per difference (`target`, `message`; a failed package-side check's message starts "the first cook's") and per target `{"kind":"verify"}` (`target`, `files`, `differences`, `cookId`, `milliseconds`, and since M8 `assetsChecked` and `chunksChecked`, the first cook's assets and chunks read back against their DDC values; since M9a each cook's `translated` and `imports`); since M9c every cook summary also carries `tools` (`located`, `started`, `exports`, `retries`, `kills`), and a cook's first target's `translated` and `milliseconds` count its label resolution's Translate runs and time too (`--verify`'s summary's `translated`, not each cook's), as `imports` counts its Assimp imports without `--verify` |
| `why` | one `{"kind":"step"}` per `BuildState` step of the asset (`asset`, `builder`, `label`, `target`, `status`, `key`, `inputs`, `diagnostics`), one `{"kind":"cook"}` per target (`asset`, `target`, `state`, `chain`) |
| `size` | per cook `{"kind":"cook"}` (`target`, `assets`, `rawBytes`, `storedBytes`, `fileBytes`, `cookId`), one `{"kind":"type"}` per asset type and one `{"kind":"chunk"}` per chunk (`target`, `assetType` or `chunk`, `assets`, `rawBytes`, `storedBytes`), one `{"kind":"asset"}` per largest asset (`target`, `path`, `assetType`, `storedBytes`, `rawBytes`), one `{"kind":"registrySection"}` per section of the cooked registry (`target`, `section`, `entries`, `bytes`); `--ddc`: `{"kind":"ddc"}` (`buildState`, `steps`, `values`, `storedBytes`, `rawBytes`: the total, each value once) and one `{"kind":"ddcType"}` per asset type (`assetType`, `values`, `storedBytes`, `rawBytes`; `(no record)` for steps of assets the registry no longer has) |
| `dump asset`, `dump chunk`, `dump cooked-registry` | `asset`: one `{"kind":"chunk"}` per chunk (`index`, `codec`, `offset`, `storedBytes`, `rawBytes`, `rawHash`, `decoded`, `hashMatches`) and, for a reflected payload, `{"kind":"payload"}` (`type`, `document`; a material's also `presentMask`, 16 hex, and `decided`, its leaves' key paths); for a texture (M8) `{"kind":"texture"}` (`format`, `width`, `height`, `colorSpace`, `mips`, `meanColor` as four floats, `meanColorBits` as four 8-digit hex words, `tightBytes`, `footprintBytes`, `chunks`) and one `{"kind":"mip"}` per mip (`mip`, `width`, `height`, `rowPitch`, `rowCount`, `firstChunk`, `chunks`, `rowsPerBand`, `offset`, `chunkNames`); for a mesh (M9a) `{"kind":"mesh"}`, one `{"kind":"meshSection"}` per section and one `{"kind":"meshStream"}` per stream, for a model `{"kind":"model"}` and one `{"kind":"modelImport"}` per import; `cooked-registry`: `{"kind":"cooked-registry"}` (`target`, `cookId`, `records`, `types`, `chunks`, `bytes`, `mountsHere`, `refusal`) and one `{"kind":"record"}` per record (`id`, `guid`, `assetType`, `type`, `name`, `chunks`) |
| `query` | one per record: a field per column (`$Size` -> `size`, `$ImportStatus` -> `importStatus`, a tag key as named; counts as numbers, `$Labels` and multi-value tags as arrays), then `{"matched","shown"}`; `--cooked` and `--cooked-registry`: `id` (16 hex) and a field per column, each as text (`$Labels` and multi-value tags as arrays), then `{"shown"}` |
| `dump bundles`, `dump types` | `bundles`: one `{"kind":"bundle"}` per bundle (`asset`, `primaryId`, `bundle`, `members`, `omitted`, `expansion`: names); `types`: one `{"kind":"type"}` per type (`name`, `row`, `alias`, `bundles`, `keys`: `{"name","type","multiValue","cooked"}` each); `types --cooked`: one `{"kind":"type"}` per type (`name`, `assets`, `subAssets`, `keys`) and one `{"kind":"rowType"}` per row type (`name`, `tables`, `rows`, `keys`) |
| `refs`, `referencers` | one per edge: `from`, `target` (as written), `resolved` (the record reached, else ""), `flags` (array), `field`, `state` (`Resolved`, `Unresolved`, `Ambiguous`, `Companion`); `referencers --transitive`: one per record, `path`, `type` |
| `explain` | one: `path`, `exists` (false: no file is there, and the rest is what the rules would make of one), `excluded`, `excludedBy`, `importer`, `class`, `quiet`, `cook`, `chunk`, each source as `{"file","line","rule"}` (`importerSource`, `cookSource`, `chunkSource`), `labels` (with `source` and `authored`) and `settings` (with `source`), `settingsTable`, `typeIncluded`, `chain`, `notes`, `record`, `recordType`, `meta` (`state`; with a meta also `file`, `path`, `guid`, `parses`), `aliases`, `formerPaths`, `formerNames` |
| `validate`, `fix` | `fix`: one `{"kind":"repair"}` per planned repair (`action`, `path`, `to`, `outcome`: `applied`, `refused` (the VCS refused it, `VCS002`, or its operation failed, perhaps with a part written: its problem says which) or `not-run`, `guid` of a meta it created, "" unless applied, `reason` of a refused one, else ""); the text line of one not applied says so; both: one `{"kind":"problem"}` per problem (`code`, `severity`, `subject`, `file`, `line`, `column`, `field`, `message`), then `{"kind":"summary"}` (`verb`, `errors`, `warnings`, `infos`, `clean`, `staged`, `quick`, `repaired`, `refused`; since M9c `translated` (0) and `tools`); `fix` also: `{"kind":"repair","action":"PinRow"}` per row pin (`path`, `row`, `pin`, `outcome`, `reason` of one not applied; the pins of one table go in as one op) and `{"kind":"ledger"}` per id ledger (`file`, `added`, `written`, `error`); `fix --retry` and `fix --abandon` instead: one `{"kind":"operation"}` (`outcome`: `finished`, `abandoned` or `none`; but for the last also `operation`, which one it was, and `left`, how many files it left as they were) |
| `scan-code` | with `--fix`, one `{"kind":"left"}` per use left (`file`, `line`, `column`, `why`) and one `{"kind":"fix"}` per use written (`file`, `line`, `column`: where it was; `guid`, `path`: what it says now; `dryRun`), then one `{"kind":"use"}` per use (`file`, `line`, `column`, `form`: `guid` or `path`, `guid`, `path`: as written; `asset`: the mount path of what it names, else ""; `code`), one `{"kind":"problem"}` per problem (as `validate`'s; `field` is the whole place), `{"kind":"summary"}` (`verb`, `files`, `uses`, `dead`, `pathOnly`, `stale`, `fixed`, `refused`, `unread`, `dryRun`, `clean`) |
| `new-meta` | one `{"kind":"meta"}` per meta created (`path` of the source, `meta`, `guid`), the problems, `{"kind":"summary"}` (`verb`, `created`, `refused`) |
| `move`, `duplicate`, `delete` | with `--dry-run`, one `{"kind":"step"}` per step (`step`: `Move`, `CopyFile`, `WriteFile`, `MakeFolder`, `Trash` or `RemoveEmptyFolder`; `path`, `to`); one `{"kind":"use"}` per user of what goes (`use`: `reference`, `path`, `row` or `code`; `path`, `where`: the field, or the line and column); one `{"kind":"left"}` per file that stays behind (`path`; `instead`: the file of its name that is at the new place already and is used from then on, else ""), `{"kind":"renamed"}` per primary asset whose copy gets another name (`name`, `to`), `{"kind":"note"}` per remark (`text`), `{"kind":"asset"}` per asset made or moved (`path`, `guid`), `{"kind":"problem"}` per reason it was not done (as `validate`'s), then `{"kind":"summary"}` (`verb`, `files`: the plan's steps; `dryRun`, `done`, `text`, for `move` and `delete` in a project with code `note`: that paths in plain text are not found; and, where some of what was named was left out, `leftOut`: how much, with `done` false) |
| `migrate` | per step, its own lines (`metas`: one `{"kind":"meta"}` per meta created or, with `--dry-run`, to create: `path`, `meta`, `guid`: `random` with `Safety.DerivedAutoGuids: false`, `dryRun`; `material-refs`: one `{"kind":"material"}` per file converted or to convert: `step`, `path`, `guid`, `from` (its version), `compared` (the defaults the reads agreed over), `completedColours`, `blendEnabled`, `dryRun`; `documents.material`: one `{"kind":"material"}` per file renamed or to rename: `step`, `path`, `to`, `guid`, `compared`, `name`, `nameIsStem`, `dryRun`, and one `{"kind":"hints"}` per referrer whose hints it refreshed: `step`, `path`, `dryRun`; `documents.input` (M10): one `{"kind":"omits"}` per file of which something is left out: `step`, `path`, `lines` (`"3: ..."`), `dryRun`, one `{"kind":"action"}` per action renamed or made: `step`, `path`, `to`, `guid`, `inputKind`, `name`, `nameIsStem`, `created`, `dryRun`, one `{"kind":"map"}` per map: `step`, `path`, `to`, `guid`, `actions`, `overrides`, `reordered`, `dryRun`, and its `hints` lines; `texture-colorspaces` (M8): one `{"kind":"texture"}` per meta written or to write: `step`, `path`, `meta`, `from` (its effective space before), `colorSpace`, `variants`, `dryRun`, and one `{"kind":"document"}` per document rewritten or to rewrite: `step`, `path`, `fields`, `dryRun`), then one `{"kind":"refused"}` per file it left for a person (`step`, `path`; for `metas` a file still without a meta), its problems, and `{"kind":"summary"}` (`step`, `root`: `/Project` or `/Engine`, `changed`: files written or to write, `refused`, `complete`, `recorded`, `skipped`, `waitsFor`, `dryRun`, and since M10 `parts`: one `{part, changed, refused, complete, recorded, skipped}` per part of `documents`, `[]` for every other step); with `--all`, a step the root records already is one summary with `skipped` true; a step a dry run did not preview is one summary with `skipped` true, `complete` false and `waitsFor` the step that would write first (`""` on every other summary) |
| `resave` | `--metas`: one `{"kind":"meta"}` per meta rewritten, left broken or left newer (`path`, `rewritten`, `broken`, `newer`), the problems, `{"kind":"summary"}` (`verb`, `rewritten`, `canonical`, `broken`, `newer`); `--type`/`--redirected`: one `{"kind":"document"}` per document rewritten or left newer (`path`, `rewritten`, `newer`), a `{"kind":"problem"}` per document left as it is, then `{"kind":"summary"}` (`verb`, `mode`, `rewritten`, `canonical`, `newer`, `skipped`, `dropped`) |
| `replace`, `consolidate`, `fix-hints`, `fix-references`, `prune-aliases` | one `{"kind":"step"}` per file that changes (`step`: `WriteFile`, `Trash`; `path`), for `replace` one `{"kind":"referrer"}` per referrer (`path`, `uses`, `refusal`: why it stays), one `{"kind":"left"}` per file that the one which goes was read with (`path`), one `{"kind":"note"}` per remark (`text`), one `{"kind":"problem"}` per reason of a refusal, `{"kind":"summary"}` (`verb`, `files`, `dryRun`, `done`, `text`) |
| `list-rules` | Rules.cache's lines (see Rules above) |
| `dump registry` | one per mount, rule file, folder, file, record and problem, `kind` first: `mount`; `rules` (`folder`, `level`, `hash`: the file named by folder and level as Rules.cache names it - a mount's `Config/Assets.yml` is the mount root with level `Mount` - since the registry knows no disk layout; `list-rules` gives its `file`); `folder` (`path`); `file` (`path`, `class`, `size`, and `meta` unless PendingMeta); `record` (`path`, `guid` when a meta gave it, `type`, `importer`, `status`, `stamp`, `cook`, `chunk`, `flags`, `primary`, `rowType` of a table, `labels`, `tags`, `subEntries`, `edges` - `redirected` when resolved through an alias, a former path, a former name or a row's former key; `bundles` of a primary asset's bundle member -, `companions`); `redirects` after a record that has any (`path`, `aliases`, `formerPaths`, `formerNames`); `problem` (`code`, `severity`, `source`, `subject`, `file`, `line`, `column`, `field`, `message`) |

Options: `--json` (one object per line), `--ci` or `-Assets:ReadOnly=1` (read-only, never takes the writer lock),
`--project=<file>`, `--engine`, and the verb's own; any other argument that starts with `-` is a usage error, except a
`query` term with one dash (`-label:Debug`). `--` ends the options: every argument after it is the verb's, whatever it
starts with (`refs -- -Odd`, `query -- -json`). Exit codes: 0 success, 1 problems found, 2 usage error, 3 internal error, 4 the mount is
owned by another process. **One writer per mount**: a writing run takes `<mount>/Local/Assets/Owner.lock` (an exclusive
handle the OS releases when the process dies; its text names the holder), and a second writer exits with code 4 naming
the owner, unless the project's `Safety.GuestProcesses` (the engine's with `--engine`) lets it run as a read-only guest,
which warns on stderr and writes nothing (`lock` exits with 4 even then). The editor takes the same lock (see "A second
process" above).

The registry's golden dumps, `Core-Test/Assets/Golden/Registry-{Engine,Demo,Blank}.txt` (`/Engine`, and each
template's `/Project`), are compared by Core-Test (temp copies) and by `FRT.bat verify` (in place, on a tree git says
is unchanged there). A content change that changes a dump commits its golden file: `FRT.bat verify --update-goldens`
writes them again from `dump registry --text --ci` and shows the diff.

### Worker pool (`Jobs/WorkerPool.h`)

`CWorkerPool` runs on engine-owned threads (`cores - 2`, at least 1, named through `platform::ConfigureThread`), with
three priorities, 64-bit cancel groups and an MPSC completion queue. Completions run on the owner thread, in batch or
strict submission order, when it pumps (`PumpCompletions`, `PumpUntil`); a wait is always a pump loop, never a bare
block. `BumpEpoch` discards completions of older work; `CancelAllAndDrain` is the barrier a game-module reload uses.
`NotifyExternal()` (M6) wakes a waiting owner from any thread: the I/O dispatcher's sink calls it, so the streamable
manager's one wait (`PumpUntil`) also wakes for a finished read.
`CEngine` owns one pool (`GetWorkerPool()`, pumped in `BeginFrame`); the build service's steps (the Texture builder's
decodes among them) and the loads' decodes run on it, and since M8 no host decodes an image at run time. Workers never
touch
TLSF, `TArray` or `TRefShared`: in Debug, `CMemoryPool` asserts when another thread uses it.

### Derived-data cache (`Assets/DerivedDataCache.h`)

A machine-wide, content-addressed store: `FRT_DDC_DIR`, else `[DerivedDataCache] Path=`, else
`%LOCALAPPDATA%\FRTEngine\DerivedDataCache` (`FRT_USER_DATA_DIR` moves it for tests). Every process, project and
worktree on the machine shares it, without locks.

- **Keys: two steps.** The StaticKey hashes everything known before a build (`CKeyWriter`'s KeyBlob: builder, version,
  target facets, settings, source hash). The discovered inputs (for shaders, every include, and every place an include
  was looked for and not found) are known only after it: `Manifests/<StaticKey>` keeps up to four input sets with the
  Key each gave, so editing an include misses and reverting it hits again. `Key = BLAKE3-160(StaticKey ‖ inputs)`.
- **Layout.** `Manifests/`, `Records/<Bucket>/` (small values inlined, up to 64 KiB each and 256 KiB per record),
  `Values/` (large values, zstd when it saves 5% or more), `Tmp/`, `Access/` logs for LRU. Writes go to `Tmp/` and are
  renamed into place in order: large values, record, manifest, so a crash leaves only unreferenced files. Since M8
  (decision 2, "fix A") they are written by `platform::WriteFileAtomicVia` with `EWriteDurability::Fast`: an atomic
  rename with no flush (`FORMAT` alone is written durably), as UE's file cache store does, so a store is a page-cache
  copy (Demo's empty-DDC `BuildWorld` fell from about 355 ms to about 68 ms at M8's S0 gate). Without the flushes a power
  loss can leave a renamed file zero-filled or torn, which costs a rebuild, never a bad hit: every record and manifest
  ends in a checksum, and every value's raw hash is checked when it is read in a dev build (the load pipeline's decoder,
  the DDC's own reads, the cooker's chunk writer), so anything that fails is a miss and is deleted. Since M9c
  `Tmp/Tools/` holds the external-tool bridge's process and export folders, one per host, `<host pid>-<start time,
  hex>`; a collection also removes the folders below `Tmp/` that its leftover rule leaves empty, once their own last
  change is over an hour old, deepest first, and never enters a live host's folder (`Tmp/` itself stays, and a dry run
  counts them). `ToolVerdicts.txt` holds one verdict per line, `<Name> <Version>` with the whole identity string
  (`Blender 5.3.1 6dba84d904e6 io_scene_gltf2 5.3.43`); the reader takes a duplicate line once, and an older
  hand-written `Blender 4.2.3` matches nothing. `ToolIdentity.cache` remembers each tool executable's version ("DCC
  sources (M9c)"). After a failed read the build service trusts no value file on disk: it deletes the value files that
  fail a read-back check (`DeleteValueFileIfDamaged`), and the rebuild deletes what of the record is damaged
  (`DeleteRecordIfDamaged`) and stores with `EPutValues::Overwrite`, so a same-size damaged file is rewritten, never
  skipped; an upstream a step finds unreadable gets the same repair. It stays armed until a run planned with it has built,
  or failed for a reason of its own: a rebuild that failed on a step it needs is made by the asset's next plan (M10). What
  reads back whole stays where it is (M8 XF5):
  assets with the same inputs share their key's files - Demo's Sponza ships two JPEGs three times each - and their loads
  may be reading them, which a delete or a rename would fail. So a put leaves in place a value file that reads back with
  its bytes (`SkipExisting`: one of the expected size) and a record that equals it but for its build time, and replaces
  only what differs; it keeps such a file only while it is still there once touched, and writes it after all when a
  collection or another repair deleted it in between. The repair deletes a file it judged damaged only while the name
  still holds that file (`platform::RemoveFileIfSame`, by the identity taken before the read), so the whole files
  another repair of the key or a second process stored in between stay. When everything reads back whole but a handle
  still refuses a reader that shares only reading on one of the files (write or delete access, no shared reading, a
  pending delete: `platform::ProbeOpenSharingReadOnly`), the rebuild runs in memory, as beside a damaged file that is
  held: stored, it would publish the same files, and its read would fail on the same holder. A value or record whose
  replace fails, past its retries, because another writer stored the same bytes counts as stored.
- **Never in a key:** disk paths, timestamps, machine names, and, where the output does not depend on them, an asset's mount
  path and identity: a Translate step's key holds its source's mount path, and the step of a data asset, a table, or an
  embedded or layered image its record's id ("Builders and BuildState (M6)").
- **Per-project state**: `Local/Assets/BuildState.log` (append-only, checksummed step records: KeyBlob, inputs, Key,
  status; since M6 format 2 with each step's value locations and source stamp, since M8 format 3 with the AnalyzeStamp
  each step was keyed with) and `Local/Assets/BuildJournal.log` (a
  step that began and never ended is reported as crashed). Only the writer-lock holder writes them ("Builders and
  BuildState (M6)").
- **For the runtime** (M6, decision 36): `LocateValue` gives a value's on-disk location (`SDdcValueLocation`: the record
  or `.val` file, offset, sizes, codec, raw hash), which the build service publishes for the streamable manager to read
  through `CDdcChunkSource`; a read that misses rebuilds once, and that rebuild's `DeleteRecordIfDamaged` deletes what
  of the record and its value files is damaged (`DeleteRecord` deletes a record and all its value files).

### Shader cache (`Graphics/Render/RHI/ShaderCache.h`)

`CShaderCache` sits between `CPipelineLibrary` and DXC in dev builds: a warm editor start compiles no shader. Its key
holds the DXC identity (hashes of `dxcompiler.dll`, `dxil.dll` and `ThirdParty/Dxc/VERSION.txt`), entry, profile,
defines, arguments with every path written as a mount path (`/Engine/Shaders/...`), the source hash, and `Rhi: D3D12`
(DXIL depends on the shader model, never on the GPU). Debug information embeds absolute paths, so that variant adds a
hash of the shader root and never leaves this machine. Hot reload goes through the file watcher (M2). The startup log
prints `[shader] cache: <hits> hits, <compiled> compiled`; the Stats panel shows the counters. Switch:
`-Ddc:Verify=<percent>` (recompile that share of hits and compare; a difference is `BUILD002`). Release builds still
compile at run time until the cook ships DXIL (M12).

### Builder versions and the source guard

A builder is a pure function of its key, so its version GUID must change whenever its code could change its output.
`Core/Source/Assets/BuilderVersions.inl` lists every builder: name, version GUID, the hash of its sources when that GUID
was set, and the globs of those sources. Every build regenerates the current hashes (`FRT.bat builder-hashes`, a
prebuild step). A builder whose sources changed while its GUID did not keeps working, but local-only: its keys carry a
`LocalSource` discriminator and its outputs never leave this machine. `FRT.bat check-builders` fails (`BUILD003`) until
the GUID is bumped: `FRT.bat assets newguid`, paste it into the row, then `FRT.bat check-builders --update`, which pairs
each new GUID with exactly one source hash. `python -I Tools/Lint/CheckPipeline.py` keeps builder sources pure: no
file access, config or paths outside the recorded inputs, no TLSF types, no hash-table iteration, no mutable globals.
A GUID comes with every hash change, never a re-hash alone (M7 decision 49): M7 gave `DataTable` a new GUID with
`DataTable.Csv`'s builds, added the `Material` row (its sources: the builder, `MaterialData.*`, the cooked-to-tree
reader, `SColor.*`, the canonical number writer and the DataAsset row's sources) and gave it another when its legacy
input was deleted; a material's schema and defaults enter its key as a recorded Schema input instead of a glob. M8 added
the `Texture` row (decisions 22, 47): its sources are the builder, the kernel, `Assets/Types/TextureTypes.*`,
`Assets/Types/CookedLayout.*` and `ThirdParty/Stb/stb_image.h`, the decoder being output-affecting third-party code, so
the pre-commit hook runs `check-builders` for a staged `ThirdParty` path too; M8 edits no file another row lists, so no
other GUID moved. A later change to any of those sources, `TextureKernel.h` and `TextureBuilder.h` included, comes with
a new Texture GUID. M9a (decision 48) added three rows - `Translate:Model.Gltf` (the importer, the Translate import and
its recording I/O, the labels, the JSON parse, the model kernel, the intermediate's codec, the URI decoding, and the
output-affecting third-party code: `ThirdParty/cgltf/**` and the vendored Assimp tree, `contrib/**` included), `Mesh`
(the builder, `MeshDerived.*`, the cooked mesh format `MeshTypes.*`, the intermediate and the container layouts) and
`Model` (the builder, `MeshTypes.*`, the intermediate, the container layouts and `AssetId.cpp`) - and gave `Material` a
new GUID (B9's intermediate input: it globs `ModelIntermediate.*` too, so an edit of the intermediate moves the
`Material` row with the model rows). A comment edit in a globbed file moves its row's GUID too (every glTF translates
again on the next first start), so such edits wait for a row bump that has a reason of its own. M9c (decision 56) gave
`Texture` a new GUID and three more globs (`PsdKernel.*`, `TranslatedImage.h` and M8's carried `CookedContainer.*`),
gave `Translate:Model.Gltf`, `Mesh`, `Model` and `Material` new GUIDs (the shared glTF translation, embedded images and
FRMI v2; `MeshTypes.h`'s comment), and added two rows, each right after its sibling: `Translate:Texture.Krita`
(`KritaTranslate.*`, `ZipRead.*`, `Hash/Crc32.*`, `TranslatedImage.h`, `stb_image.h`) after `Texture`, and
`Translate:Model.Blender` (`BlenderTranslate.*`, `Translate:Model.Gltf`'s globs but the glTF importer's own file, and
`Text/JsonWriter.*`) after `Translate:Model.Gltf`. The cross-piece fixes then gave `Texture` another GUID and the glob
`Assets/AssetId.cpp` (XF2's texture-1: the step's label found by its id), and `Translate:Texture.Krita` (XF2: the zip
reader's shared extraction check) and `Translate:Model.Blender` (XF2's written-image check, then ND2's comments in
`BlenderTranslate.h`) new GUIDs. A tool's version is never in a GUID: it is the step key's `Tool` record.
M10 added `Translate:DataTable.Csv` (`CsvTableImporter.*`, `Csv.cpp`, `DataTree.cpp`, `TextDecoding.cpp`), took the CSV
sources and `MetaPaths.h` out of `DataTable`, added `CookedLayout.*` to `Raw`, `DataAsset`, `DataTable` and `Material`
and `CookedContainer.*` to `Raw`, and gave these and `Texture`, `Mesh` and `Model` new GUIDs: an edit of
`CookedLayout.*` moves seven rows, one of `DataTree.cpp` four. `check-builders` lists 12 rows. The mass reformat touched
every row's sources and gave all twelve new GUIDs for the same outputs; a later change of `.clang-format` or of the pinned
clang-format does the same.

### Build scheduler (`Assets/BuildScheduler.h`)

`CBuildScheduler` is the skeleton later milestones build on: requests with a priority (`Escalated`, `Visible`,
`Background`, `Cook`) and a sequence, steps on the worker pool, a step that needs other steps first is restarted at most
3 times (then a cycle error), cancellation, and the pool's commit-order modes. A step's run can say that its failure is
one a repair mends (`SBuildStepResult::bRepairable`): what waits for it fails the same way (`SBuildOutcome::bRepairable`),
and the step stops answering its key, so whoever asks next gets a new one. Since M6 the build service runs on it
("Builders and BuildState (M6)"); the streamable manager's load priorities map onto it, onto the I/O priorities and onto
the worker pool's through one table (`Assets/Runtime/Priorities.h`).
Since M9c its one admission mechanism is a queue per tool: steps of a builder with `bThreadSafe = false` run one at a
time, and the tool steps of one external tool at most `SToolStatus::ProcessLimit` at once (`[Tools] BlenderProcesses` in
AssetTool, 1 in every other host), in priority order, while other steps run beside them; an admitted step goes to the
pool at High, whatever its build priority, so the place it holds never waits behind Normal or Low work ("DCC sources
(M9c)", "Its admission").
At most `MaxInFlight` step functions run at once (by default the pool's thread count). A run takes a place when it is
handed to the pool, but one that no worker has started yet does not hold up a more urgent step that the pool would start
before it: the least urgent such run is taken back, its step returns to the scheduler's queue, and the urgent step goes to
the pool in its place, at once, also when a request is escalated. So an Escalated load waits for running steps only, never
for Background builds that sit behind the registry's Analyze batches. A step raised while its run waits in the pool is
handed over again at its new priority; a run that a worker has started is never stopped for a more urgent step. With
`jobs::ECommitOrder::Sequence` (AssetTool's reproducible verbs) no run is taken back, since whether a worker has started
one is a matter of speed: a more urgent step waits for a place there, and a raised one keeps its turn in the pool.
A running step that nothing needs any more is cancelled and drains: until its function has returned it keeps its place
under the limit and its class's place, it counts as `Running` in `GetStats`, and a new step for its key waits in the queue
while steps of other keys pass it. So two runs of one key never run at once, and `CBuildService::Quiesce` waits for the
draining runs too. No completion announces the end of such a run, nor of one from before a module barrier:
an owner that pumps between the scheduler's `Tick` and its own sleep asks `WaitsForUnannouncedEnd` and then sleeps only
briefly.

## Identity and hashing (`Assets/AssetId.h`, `Hash/StableHash.h`, `Assets/KeyWriter.h`)

| Type / function | What it is |
|---|---|
| `assets::SGuid` | 16 bytes in RFC 9562 order. `NewRandom()` is a UUIDv4 from the OS CSPRNG; text is 32 lowercase hex digits; `Parse` also accepts dashed, braced and uppercase spellings. Text that would read as a number is re-rolled. |
| `assets::MakeDerivedGuid(Parent, Generator, Label)` | deterministic UUIDv8 for identities nobody commits (BLAKE3 derive_key "FRT derived GUID v1") |
| `assets::MakeAutoGuid(Salt, Generator, Input)` | reproducible UUIDv4 for metas a tool creates on its own, so two machines that see the same commit agree (derive_key "FRT auto GUID v1") |
| `assets::SAssetId { Guid, SubId }` | an asset or a sub-asset; `SubId == 0` is the main asset |
| `assets::MakeSubId(Label)` | `XXH3_64("kind:name")` for importer labels and table rows (`"row:" + key`) |
| `assets::SAssetId64`, `MakeAssetId64` | the 64-bit runtime, cooked, save-game and network key: `XXH3_64` with the seed `"FRTASSET"` over `Guid ‖ le64(SubId)` |
| `hash::Xxh3_64` | XXH3, 64-bit (output frozen since xxHash 0.8.0): ids and lookups |
| `hash::SContentHash`, `CContentHasher`, `HashContent`, `DeriveKey` | BLAKE3 truncated to 160 bits: content, cache keys and integrity |
| `assets::CKeyWriter`, `MakeStaticKey` | the canonical KeyBlob that derived-data keys hash: records of fields sorted by name, each `(u8 type, varint name length, name, value)`; floats as raw bits, enums by stable name |
| `compression::CompressZstd`, `DecompressZstd` | zstd frames |
| `compression::DecompressZstdPrefix(Frame, MaxBytes)` | (M9c) the first bytes, at most `MaxBytes`, of the content of the zstd frame a buffer starts with (the start of a file, which may end inside the frame), for file headers (a zstd `.blend`'s); buffer-less: it allocates the result and one 128 KiB block, never the window a frame claims |

The byte formats are frozen: Core-Test's known-answer tests (`Core-Test/Hash`, `Core-Test/Assets`) are their normative
values. `hash::HashBytes` (wyhash) stays in-memory only: it is never written to disk.

## Platform layer (`Platform/*.h`, Windows in `Platform/Windows/`)

Asset code never calls the OS directly; `python -I Tools/Lint/CheckPlatform.py` enforces it (no `<windows.h>`, Win32 call,
D3D12 or DirectStorage header in asset code; DirectStorage names only in `Platform/Windows/DirectStorageIoBackend.cpp`;
`Tools/Lint/CheckPlatformTest.py` is its self-test). v1 implements Windows only.

| Function | Use |
|---|---|
| `Stat`, `GetFileIdentity` | size, write time and an opaque file identity (NTFS FileId + volume serial) for move and atomic-save detection |
| `EnumerateDirectory` | one listing call with name, size, times and identity per entry |
| `WriteFileAtomic`, `ReplaceFileAtomic` | temp file in the same directory, flushed, then replaced: a crash never leaves a torn file; `WriteFileAtomicVia` writes through a temp file the caller names and, with `EWriteDurability::Fast` (M8 decision 2; the derived-data cache alone), skips both flushes and the write-through rename: still atomic for every reader and across a crash of the writing process, but a power loss can lose or zero the file. The settings go through `WriteFileAtomic` too (`CIniFile::SaveToFile`: `Local/UserSettings.ini`, the project file, the lists of engines and projects), and one that cannot be written is named in the log |
| `WriteFileBytes` | the one in-place writer (`WriteFileText` forwards to it) |
| `ReadFileChunksStable` | streams a file and reports `Changed` if it changed while being read, so a hash is never recorded for bytes that are gone |
| `CBlockingFileReader` | synchronous ranged reads, files over 2 GB included; the per-file reader of `BuildState`, `ReadFileChunksStable` and `ReadFileBytes` |
| `IIoBackend` (`Platform/IoBackend.h`, M6) | the asset runtime's reads: per-asset groups of ranged reads into CPU memory, per-request cancel tags, a completion sink; `CreateHostIoBackend` gives a game or editor host's (DirectStorage), `CreateBlockingIoBackend` the tools' and tests' (`CBlockingIoBackend`, `Platform/BlockingIoBackend.h`); see "I/O (M6)" |
| `MoveToTrash` | the Recycle Bin, so editor deletes can be undone |
| `RemoveTree` | deletes a file, or a directory with everything below it, for good: links as links (never their targets), read-only files too, at any path length; for FRT's own output trees (the cook's `<Target>.tmp` and `<Target>.old`, `cook --verify`'s directory) |
| `MoveFileNoReplace` (`Platform/FileMove.h`) | a durable rename that fails if its target exists, unless that is the same file in another case; `ReplaceFileAtomic` and `std::filesystem::rename` both overwrite |
| `MoveFolderNoReplace` (`Platform/FileMove.h`) | the same for a folder, for the cook's moves into and out of place: Windows moves no folder while a file in it is open, as a virus scanner has each new one, so it waits up to about ten seconds for that |
| `WriteFileNew`, `WriteFileIfUnchanged` (`Platform/FileMove.h`) | `WriteFileAtomic` that never destroys what it was not to replace: the first fails if anything is there, the second unless the file still has the identity, size and write time that the caller saw. Who holds the file is waited for about a second; neither creates a folder |
| `CopyFileNew`, `LinkOrCopyFile`, `MakeFolder`, `RemoveEmptyFolder` (`Platform/FileMove.h`) | a copy hashed on its way, which arrives only with the bytes that the caller named and replaces only the file that he saw; a second name for a file, or a copy where the file system has none to give; a folder with those above it; a folder that is empty, never a link |
| `CanOpenForDelete`, `GetTrashPathLimit`, `GetTrashCapacity` (`Platform/FileMove.h`) | what is asked before a file is moved, replaced or sent to the Recycle Bin: whether somebody holds it, the longest path the bin takes (259 characters on Windows), the largest file that the bin of that volume takes, or that it has none |
| `RunToolProcess`, `FindOnPath` (`Platform/Process.h`) | a console tool run to its end with both streams captured and a timeout: no shell, no window, killed with its host (a job object); the executable found on `PATH` alone, never in the working directory; the descriptor's environment is this process's without `UnsetEnvironment`'s variables (a name in any case; an entry ending in `*` is a prefix), plus `SetEnvironment`'s, with `TempDir` as `TEMP` and `TMP`; the tool is created in its job when the OS gives one, and its timeout holds however busy its streams are |
| `SpawnToolProcess`, `IToolProcess` (`Platform/Process.h`, M9c) | a long-lived console tool, created suspended inside a job (`PROC_THREAD_ATTRIBUTE_JOB_LIST`) and then resumed. The job ends it and everything it started when its host goes (`KILL_ON_JOB_CLOSE`), and ends it at once on an unhandled exception, never at a crash dialog (`DIE_ON_UNHANDLED_EXCEPTION`). No window; stdin is the null device. One thread drains both streams, a buffer of each and a look at the exit per turn, into rings of the newest `OutputLines` lines. A line over 64 KiB comes as lines of 64 KiB at most, cut by its bytes alone and never inside a UTF-8 sequence. When the tool exits, its job ends, and `WaitExit` returns once its last lines are in (moments; about a second when a process outside the job holds its output). `Kill` ends the job. It shares `RunToolProcess`'s spawn routine and environment; without a job the spawn fails (`RunToolProcess` alone runs without one) |
| `CreateToolPipe`, `IToolPipe` (M9c) | a local duplex byte pipe named by its whole `\\.\pipe\<name>` path. It has one instance and is made only if no pipe of that name exists; remote clients, the SMB loopback's included, are refused. `WaitForClient` takes only the expected process, a client that connected before the wait included. `ReadExact` waits with a deadline. `Close`, from any thread, ends a waiting call and gives the child what was written, then EOF; a `Close` during another returns once that one is done, so a reader whose wait a `Close` ended may destroy the pipe at once |
| `FindSteamRoot`, `GetProgramFilesDirs`, `GetExecutableVersion`, `GetExecutableSuffix` (M9c) | locate a tool without starting it: Steam's folder (`HKCU\Software\Valve\Steam\SteamPath`, normalized; none if it names no folder), the Program Files folders (`FOLDERID_ProgramFiles`, then `FOLDERID_ProgramFilesX86` when distinct), an executable's file version from its version resource, and `.exe` |
| `GetListedSpelling` (`Platform/FileSystem.h`, M9c) | a path as its directories list it: normalized lexically, each existing segment spelled as its parent's listing spells it (in any case; an 8.3 alias as its long name), no link followed. Kept as given: the volume (a drive, a UNC path's server and share, a `\\?\` or `\\.\` prefix and its volume), a segment with a wildcard, and every segment from the first missing one |
| `QueryVolumeInfo` | case sensitivity (per volume and per directory), remote and cloud volumes |
| `ReserveVirtual`, `CommitVirtual`, `DecommitVirtual`, `ReleaseVirtual` | virtual memory |
| `FillRandomBytes`, `GetCurrentThreadId`, `ReadTimestamp`, `GetModuleImage` | randomness, thread ids, a monotonic clock, a loaded module's address range |

Paths of any length work: every path the Windows layer hands to Win32 is prefixed for long paths when needed.

## Rule globs (`Containers/PathGlob.h`)

`CPathGlob` is what asset rules will match files with. `/` separates folders; `*` never crosses a `/`; `**` matches
any depth, including none; `?`, `{a,b}`, `[abc]` and `[0-9]` work as usual. Matching ignores case under Unicode simple
case folding, the same on every machine. Anchoring and folders follow gitignore: a pattern without `/` (other than a
trailing one) matches a name in any folder, a `/` at its start or in its middle anchors it to the base (the mount, or the
folder of a folder rule file), a pattern that matches a folder covers everything below it, and a trailing `/` names
folders only. Invalid patterns are reported, never guessed at.

## Callbacks, log and diagnostics

- `TFunctionRef` (a callable passed down a call), `TUniqueFunction` (a stored callable, small buffer, CRT heap) and
  `TMulticastDelegate` (handles, safe add and remove while broadcasting, `ReleaseModule` for a game module's image).
  `CEvent` is retired; window and input events are delegates (game module ABI 6; 7 since M2).
- `log::` (`Log/Log.h`): categories (`assets`, `platform`, `memory`, `game`) and levels (`Error`, `Warning`, `Info`,
  `Verbose`), written as `[category] message` to stderr and the debugger.
- `SDiagnostic` and `CDiagnosticStore` (`Diagnostics/Diagnostics.h`): structured problems with stable codes such as
  `META001`, stored per subject, each printed once as `[assets] <subject>: <message>`.

## Profiling and memory

- `FRT_CPU_SCOPE("Area.Name")` records a CPU scope; the Stats panel shows the last frame's scopes.
- `CMemoryPool` counts allocated bytes (current and peak), can call back at a high-water mark, and logs once per thread
  any use from a thread other than its owner: the pool (TLSF) is single-threaded.

## Line endings and verification

- Hashed text formats (`.meta`, `.yml`, `.frt`, `.csv`, `.ini`, shaders) are LF in every working tree, so content hashes
  are the same on every machine. `.gitattributes` says which; `FRT.bat setup` checks out again any file whose working
  copy has the wrong line endings, and `FRT.bat check-line-endings` only checks.
- `FRT.bat new` copies a template with its metas: the template's name in a path becomes the project's, so `X.png` and
  `X.png.meta` are renamed alike (a name that contains the template's name too), and a meta's bytes are copied as they
  are but for LF (`.meta` is no templated extension: its GUID is never rewritten, so projects from one template share
  asset GUIDs, design §13.3). `Schemas/` comes along. `--no-generate` makes the project and its repository and no
  solution (`AssetsCommandTest` pins the pairs with it). `Cook.ContentId` is not written: that is M12's.
- `FRT.bat package` ships no meta: every tree it copies (`Content`, `Config`, the engine's shaders and the fonts'
  directory) skips a file whose name ends in `.meta`, in any case, and nothing of `Local/` is copied. No runtime reads a
  meta: since M6 the cook gives every asset it converts its id in `Content/AssetRegistry.bin`, and since M10 no kind
  loads by its file's path any more ("Cooking and packages (M6)"). Verify's package step fails on a `.meta` or a `Local`
  directory in a package, on a package without the fonts' licenses (`OFL.txt`, `Roboto-LICENSE.txt`), on a renderer's
  runtime in a Release-Headless package or its lack in a Release one, on a package without DirectStorage's runtime
  while the checkout vendors it, and since M7 on a material source in a package (a `*.frtmat.yml`, or a `*.frt` whose
  `$type` is `frt.Material` in any spelling the parser reads) and on `Engine/Content/Shaders` in a Release-Headless
  one; since M8 also on a source image under a package's `Content/`, on chunk files other than one per converted asset,
  and on a texture chunk in a Release-Headless package.
- `FRT.bat verify` is the merge gate: builds (the frozen templates of the previous game module ABI among them),
  Core-Test, lints, the registry verbs with `--json`, the registry's golden dumps, a check that this file names every
  `FRT.bat assets` verb and every diagnostic code, the committed schema and Core lock (`schemas --check --engine`,
  `schema-lock --engine`), `validate --ci` of the engine and both templates with their game modules (full mode), the
  editor's smoke tests (in place, read-only, with the registry, Content Browser and Asset problems panel checks and the
  Data Browser's, and with file edits, a table of an unregistered row type and a meta created on a scratch copy, through
  Git and then None; since M6 the same on scratch copies of Blank, whose data the inspector edits), automation captures
  against baselines (raster byte for byte, path tracing within a tolerance), the Release package's captures, and a clean
  `git status` at the end; the summary lists each host's initial scan and BuildWorld wait. From M6 verify also takes
  Demo's captures and Blank's raster capture from an empty DDC and again from that DDC warm (identical; Demo's equal to
  its baselines); reloads Blank's game module in the launcher by automation (`[Automation] ReloadGameModuleAtFrame`: as
  many assets resident after as before, no build); loads Blank's data in the Development-Headless launcher
  (DirectStorage, no GPU device); checks every host's `[assets] stage:` line (`backend=DirectStorage`; `source=ddc` in
  place, `loose` in a package) and `[assets] gpu device: attached` where a renderer runs, and in every editor smoke the
  fonts and the template's data loaded, none failed, the resident counts kept across each module reload and none leaked
  at exit (over Blank also its data's checks); runs each package with automation (`source=loose`, no `LOAD` line, raw 4,
  Blank's data 2 released at exit, none leaked); checks each package holds `OFL.txt` and `Roboto-LICENSE.txt`, and
  reports each template's cook time. M7 adds: `validate --ci` reports no `MIG002` or `REF007`, and counts each
  template's `frt.Material` records, all `.frt` (Demo 35, Blank 3); every host run that reads the idle line requires
  `material` equal to the template's materials (`TEMPLATE_MATERIALS`: Demo 34, Blank 3) and `sync loads 0`, and every
  material entries line `MATERIAL_ENTRIES` (Demo 34, Blank 3; since M9a Demo 35, with its sphere's default material);
  every dev host's `[assets] builds:` exit line appends no `BuildState` record in an in-place read-only run, an
  empty-DDC capture builds at least the template's materials and data, a warm one nothing; until M10 each in-place
  Development capture run's material-use recording was held against its golden ("material uses (Development)"); the
  scratch smoke's material reload is polled ("after <n> frames") and the inspector's material steps run in place and on
  the scratch copies ("The inspector (M6)"); a package's cook converts BASE's count plus the template's materials (Demo
  4 + 35, Blank 6 + 3), no material source ships, and the packaged smokes load the materials from the cook. The gate's
  own tests (`REGISTRY_GATE_TESTS`) include M6's state-machine, GEA, publish-sequence, asset-stage and
  cook-reproducibility tests and its normal-suite runtime benchmarks, and M7's material tests (the field-equal check and
  its goldens, the ABA check, the material asset type (until M9a the bridge), the loads by reference and the reloads,
  the builder, `base:` and the cooked-to-tree reader, the legacy reader and conversion, the migrations and the step
  table, the cook's materials, the package mount table, the inspector's and the Loaded assets window's material cases,
  and `MaterialBenchmarkTest`). M8 adds (decisions 31, 33, 40, 46): the `Core-Test GPU tests (Development)` step of
  every full verify (the hardware `*GpuTest*` tests with `FRT_GPU_TESTS=1`, under the caller's GPU lock; a skip fails
  it); `validate --ci` counts each template's `frt.Texture` records (Demo 79, Blank 0); every run that reads the idle
  line requires `texture` equal to the textures the template's world claims (`TEMPLATE_TEXTURES`: Demo 73, Blank 0),
  every run with a renderer the textures line with that many claimed and published, failed 0 and issue-order breaks 0
  (claim-order breaks 0 too in every deterministic capture run), and no run a `MIG002` line; each editor smoke checks
  the GPU scene's texture claims once the loads are idle (`[smoke] ok texture claims: <n> checked, 0 stale`) and reads
  every published texture back from the GPU (`ReadBackTight`), each `[smoke] texture contents: <mount path> <space>
  <BLAKE3-160>` line equal to its line of `TextureKernel-Demo.txt` (Demo 73 checked, 0 differ), as the step "texture
  contents from an empty and a warm DDC" does again from a DDC of its own in Debug and Development; the in-place runs
  build from the run's shared DDC as its state says (the first run of a template builds its textures and decodes their
  images, every later one builds nothing and decodes none); the scratch copy's smoke reloads a texture a drawn material
  uses, switches a material's albedo between two textures ten times with no handle or residency leaked, evicts the
  textures only Sponza claims under a lowered budget and loads them again (`[smoke] ok texture budget: evicted <e>,
  resident <r> MiB <= budget <b> MiB, reloaded <e>`), then restarts the copy twice as its owner, the second start
  building nothing, decoding no image and finding every texture through the main thread's fast path (`state hits` and
  `main thread` at least its textures); the empty/warm DDC captures require at least the template's textures built and
  decoded from the empty DDC, none from the warm one, and after Demo's raster pair the largest texture values of the
  pair's DDC are zero-filled and the warm capture taken again: the same image, those textures built again (fix A end to
  end); each capture and editor run's time to idle goes into the timings; a package's cook converts M8's BASE count plus
  the template's textures (Demo 39 + 79, Blank 9 + 0) and its size and texture bytes are printed; the nightly's
  `-Ddc:Verify=100` captures check the textures too, its `cook --verify` reads every chunk back against the DDC (a
  `Win64-Headless` cook converts no texture), and its determinism check runs again over each template's textures. The
  gate's own tests gain M8's (`REGISTRY_GATE_TESTS`: the kernel, its golden and the builder, the cooked format and the
  texture type, the pool, the importer's settings and variants, the migration, textures in the cook, fix A, the GPU
  writes, refusals, eviction and admission for every pool, the reload contexts and the texture benchmarks), and the
  nightly's filter the pool's two Release-capable benchmarks and the kernel's exhaustive sRGB proof. M9a adds (decisions
  40, 44-47, 56; pieces S0a, R9b, V9): every host run that reads the idle line requires `model` and `mesh` equal to the
  template's (`TEMPLATE_MODELS`, `TEMPLATE_MESHES`: models Demo 11 = 3 glTF models + 7 drawn transients + the portal
  quad, Blank 4; meshes the same at M9a, and since M9b's deduplication Demo 10 = 3 + 6 distinct transient meshes + the
  quad's, `TEMPLATE_DRAWN_TRANSIENT_MESHES`), the builds line's `translated` equal to its `imports` (from an empty DDC
  the template's glTF models, Demo 3, Blank 0; 0 warm, and in both owner starts), every run's exit geometry line exact
  for a world built N times (used = published = BLASes built = cooked meshes + drawn transient meshes × N, since M9b one
  mesh slot per distinct mesh and one BLAS record per mesh and opacity, drawn transients × N at M9a; cooked BLASes =
  cooked meshes, replaced 0; every Release capture's and packaged run's with `imports 0`) and no `MIG002` line; each
  editor smoke's geometry at the first idle (3 buffers and one BLAS per drawn mesh: Demo 27 and 9 since M9b, 30 and 10
  at M9a, Blank 12 and 4), its `mesh contents` (every published mesh read back from the GPU against its
  `MeshKernel-Demo.txt` line, Demo 9 = 3 cooked + 6 transient since M9b, 10 = 3 + 7 at M9a, Blank 4, 0 differ; again
  from an empty and a warm DDC of its own in Debug and Development through the texture-contents step), `play shares
  handles` (read once the play world has rendered, two GPU scene Updates after Play: the play world's models are the
  edit world's handles, slots +0 against the edit world's first idle), each module reload line (`imports 0, cooked mesh
  uploads 0, cooked blas builds 0`, the drawn transient meshes again, `frames` 4 or more, resident before = after, no
  build but a scratch copy's reload with an unsaved edit; `RELOAD_TEMPLATES` is Blank and Demo, whose launcher runs'
  exit lines show `published` exactly cooked + transient meshes × 2: Demo 15 since M9b, 17 at M9a, Blank 8) and the
  inspector's `base:` line over `Duck_mat1.frt` (the smoke itself checks the line's absence over four in-memory
  documents with no base); the scratch copy's smoke reloads Duck through a `.bin` edit (`translated +1, imports +1,
  replaced +1, blas built +1, cooked mesh uploads +1`, the other published meshes untouched, both its materials
  reloaded) and, with Sponza's entity gone, at M9a held its BLAS and buffers through 600 Updates, released them and
  uploaded them again on respawn; since M9b it keeps the buffers at zero use through 600 Updates (its BLAS released) and
  re-uses them on respawn with no upload, then, destroyed again, has them released by the LRU under a budget one byte
  below the pool's charge and written again on respawn, read back equal to the golden ("Geometry behaviour (M9b)": the
  smoke's two geometry lines), its model held by the World set and its slot and content versions unchanged throughout;
  the owner restart's start 1 needs 0 run, 0 decoded, exactly as many DDC hits as the steps it serves (Demo 117 = 34
  materials + 73 textures + 3 models + 3 meshes + 4 fonts) and at least that plus its upstream-only steps in appends
  (`TEMPLATE_UPSTREAM_STEPS`: Demo 33 = 30 `base:` materials + 3 Translate steps), every state hit on the main thread
  (each a second serving of an entry it appended, "Builders and BuildState (M6)"), and start 2 every step a main-thread
  state hit. A package's cook converts BASE's count, the template's textures and, since M9a, its models and meshes
  (`COOK_MODELS`, `COOK_MESHES`: Demo 6 and 6, Blank 0; Demo 166 for `Win64-D3D12`, 87 for `Win64-Headless`), each
  cooked model's and mesh's chunk (and texture's) at the loose path `CLooseChunkSource` opens
  (`Content/Chunks/<aa>/<id>.chunk`), each mesh's `vb`, `ib` and `rt` the golden's (`assets dump chunk`), and no
  `.gltf`, `.glb` or `.bin` ships but `Content/AssetRegistry.bin`; a headless load's warm run builds nothing. The
  nightly adds each cook's `translated` and `imports` (Demo 6 and 6), the determinism check's mesh and Translate steps
  counted apart, `-Ddc:Verify`'s Model and Mesh steps (at least 113 asset builds on Demo), Demo's plain `Win64-Headless`
  cook read as a package (`check_headless_cook`: no texture chunk, each mesh's `vb` and `ib` the golden's and no
  `RtVertices` chunk, no source image or model source in its raw `Content/`) and the mesh streaming benchmarks in its
  filter. The gate's own tests gain M9a's (`REGISTRY_GATE_TESTS`: the formats and the kernel, the labels, Translate and
  the build service's step, the builders and their goldens, placement, buffer writes, the geometry pool, the mesh and
  model types and the revive rule, closures and zero-GUID imports, an importer's new `AnalyzeVersion` reaching a warm
  registry, a `Remap` that replaces no edge, a former GUID handed to another record, transients, loads by reference, the
  GPU scene's keys, companion reloads and the cutoff, world clones, game asset types, the migration and models in the
  cook; the hardware placement and pool tests are the GPU step's). M9b adds (decisions 14, 17, 34, 43; pieces S0, PQ,
  DT, L, K1, K2, ND): verify reads the geometry line by named groups (S0), every run's `deferred 0` at the default; the
  full verify's step `capture Demo raster at BlasBuildsPerFrame=1 (Development)` (`BLAS_DEFERRED_CAPTURE`, decision 43
  item 1): Demo's raster capture once more at `-Assets:BlasBuildsPerFrame=1` over the run's warm DDC, equal byte for
  byte to that run's default capture at the same frame (the spp count, which each landing resets, is reported, not
  compared), its geometry line exact with `deferred 8` and `blas built` unchanged and the default capture's with
  `deferred 0` - the end state once every BLAS has landed, as a capture waits for idle; decision 17's waiting frames are
  `GpuSceneKeyTest`'s; the scratch smoke's kept and LRU steps above with their readback; and the gate's own tests gain
  M9b's (`REGISTRY_GATE_TESTS`: `WorldExtractionReadOnly`, `TransientDedupeTest`, `EvictionOrder`,
  `GeometryBudgetPressureTest`, `CpuDataCrossPoolTest` and `BlasQueueTest`; its hardware cases are
  `GpuGeometryPoolGpuTest`'s, which the GPU step runs by its filter); the nightly's filter is unchanged (no new
  benchmark, decision 37). M9c adds (pieces V and ND, and the cross-piece fix XF1) the DCC steps of "DCC sources (M9c)":
  the scratch copy's smoke runs its DCC step (`-Editor:SmokeTestDcc`, its lines checked by `SCRATCH_DCC_CHECKS`), then
  `assets without Blender on the scratch copy`, `assets build --determinism-check of a .blend` and `package a scratch
  copy of Blank with DCC sources (Release)`; every template's in-place smoke, launcher module reload, the AssetTool
  summaries it reads (not `status`'s, which locates) and, since XF1, the templates' own package cooks (the text line
  `tools: located <n> started <n> exports <n> retries <n> kills <n>` that `package Demo (Release)` and `package Blank
  (Release)` read) must show `tools: located 0 started 0`; and the gate's own tests gain M9c's (`REGISTRY_GATE_TESTS`:
  the zip, CRC and PSD readers, the two texture importers and `KritaSampleTest`, the translated image, embedded images,
  the build plan, the statuses and labels, the tool steps (`BuildServiceToolTest`), the bridge (`BlenderBridgeTest`,
  `ToolProtocolTest`, `ToolLocateTest`, `ToolIdentityCacheTest`, `ExternalToolsTest`, `FakeExternalToolTest`) and
  `BlenderHeaderTest`, `BlenderImporterTest`, `BlenderSaveSequenceTest` and `BlenderEndToEndTest`, and since the
  cross-piece fixes (log decision 46.1) M9c's nine other new suites: the platform's `SpawnToolProcessTest`,
  `ToolProcessPipeTest`, `ListedSpellingTest` and `ToolLocateHelpersTest`, and `ToolLocateVersionTest`,
  `ToolIdentityCacheBridgeTest`, `BlenderBridgeDeathTest`, `BlenderImporterLoadTest` and `AssetToolToolRecordsTest`, and
  since XF3's request piece XF3-rq `AssetToolRealBlenderTest` (the cook's re-check of tool records through AssetTool),
  so every new M9c suite is in the list but `PsdCorpusTest`, whose one case is `DISABLED_` and reads personal files;
  `BlenderBridgeTest.Real*`, `BlenderEndToEndTest` and `AssetToolRealBlenderTest` start the Blender the engine's search
  finds (never `[Tools] BlenderExe`'s; the last through AssetTool's status on a scratch project) and `KritaSampleTest`
  reads Krita's install, each skipping without it, and the stage gates fail on such a skip in Debug or Development on a
  machine that has them); the nightly's filter is unchanged (`AnalyzeBenchmarkTest.*` holds the new K9-K11). M10 adds:
  every editor and game run gets `-Assets:SyncLoadPolicy=Fail` and must itself leave one `sync loads` line with gameplay
  0, `BuildWorld` among its phases (`BeginPlay` too for Demo in the launcher and in a package) and no `LOAD002`; the
  step `captures with SyncLoadPolicy=Fail` starts nothing and fails unless every run the steps had to make left such a
  line. Runs that play load the data of the game's `BeginPlay` too (`TEMPLATE_PLAY_DATA`: Demo 5, its input map and four
  actions; `play shares handles` says `game data +5`), and Demo's cooks convert those five (171 for `Win64-D3D12`, 92
  for `Win64-Headless`). The step `cooked types and queries of the package` asks each package, the nightly's headless
  one included, what it asks the project: `dump types --cooked` and the cook report list exactly the types of
  `COOKED_TYPES`, `query --cooked` in the project and `query --cooked-registry` over the package give equal output to a
  query of each type, to names, orders and limits, and both refuse what a package cannot answer (`COOK004`). A package
  holds no `.frtmat.yml` and no `.frtinput*` file, whatever follows the extension. The gate's own tests gain every suite
  M10 added (`REGISTRY_GATE_TESTS`: primary names, bundles, requests, transitions, transients and their reload, runtime
  queries and the view under them, dev against the cooked file, input documents and their migration, the CSV Translate
  step), the nightly's filter the runtime queries' benchmark, which reports and is never judged. Since M9a's S0a
  (decision 56) `FRT.bat verify --steps=<patterns>` runs the named steps only (fnmatch, case-sensitive; the option again
  or commas for several; a comma in a step's name is matched by `*`; a pattern that names no step of the mode fails the
  run, so `--steps` with `--quick` names quick steps), the docs step also fails on an unfilled placeholder in this file
  (two opening square brackets), every Core-Test step checks `REGISTRY_GATE_TESTS` (every pattern must name an enabled
  test) and `NIGHTLY_REGISTRY_FILTER` (every pattern must name a test, `DISABLED_` ones included) against one listing of
  its executable whether or not the suite passed, and every mode runs `verify self-test` (`Tools/Verify/VerifyTest.py`).
  `--quick` runs the pre-commit subset (it builds the templates' game modules too, for the golden dumps);
  `--record-baselines` records new baselines in `Local/Verify/Baselines`, which belong to the machine that took them;
  `--update-goldens` rewrites the golden dumps and runs nothing else (`--update-material-uses`, M7's, is gone since
  M10); `--nightly` adds the registry's benchmark suites (100k, 100k + 500k, 1M, the D7 YAML gate) in Release,
  **compared with a reference build of main** (`Tools/Verify/RelativePerf.py`: the merge-base, or main's first parent on
  main; `--perf-ref` overrides), each test a process of its own, interleaved with the reference's and pinned to one CPU
  set (`--perf-cpus`; by default the cores of the largest L3, CCD0 on the reference PC), over several rounds: a figure
  fails only when the tip is slower than the reference beyond a noise-aware threshold, confirmed by extra rounds. A
  branch that is knowingly slower in a figure goes through with `--perf-accept=<pattern>[,...]` (fnmatch,
  case-sensitive, on the figure's name or `Suite.Test.Figure`, the test with or without its `DISABLED_` prefix): that
  figure's SLOWER verdict becomes `accepted`, which fails nothing and which the step's summary counts with its ratio,
  naming any pattern that matched no confirmed SLOWER figure as unused (a `slower?` or reported figure does not count;
  an unused pattern fails nothing); a tip test failure or a run not judged stays as it is. Patterns go comma-separated
  or with the option given again. The accepted figures belong in the merge message. The reference is built once per
  commit in a reusable worktree, `Local/PerfRef`. Design §5.11's figures are design targets measured on the reference
  PC: every run prints them met / MISSED, the relative step's table reports them for both sides, and they fail nothing;
  `FRT_PERF_STRICT=1` holds them in a manual run of one Release test alone, pinned. Core-Test's own guards, about twice
  what a test takes alone, judge every Development Core-Test step (Debug prints only). `--nightly` also builds the
  frozen templates' Release executables, and since M6 adds `assets build --determinism-check` and `assets cook --verify
  --target=Win64` over both templates (materials included since M7), Demo's raster captures with `-Ddc:Verify=100` (no
  `BUILD002`; since M7 the `[assets] ddc verify:` line must have checked at least Demo's 34 materials, 0 differed), a
  Release-Headless package of Blank (no Agility SDK, no DXC, no `Engine/Content/Shaders`) that runs, and the 10k design
  targets in Development's Core-Test (the warm-DDC load of 10k small data assets through the blocking backend and
  through DirectStorage, and the 10k cooked-registry mount): printed against §8.6's and §5.10's figures and each load's
  peak / resident ratio against §8.7's 1.1. A missed target fails nothing, since the figures that count are taken alone
  on CCD0; the step fails when a test fails, is skipped (it measured nothing) or is no longer listed (renamed or
  removed). Its benchmark filter adds `StreamableBenchmarkTest`'s benchmarks (the warm-DDC loads and the idle `Pump`,
  not the tool that lays the 10k set out as a project) and the 10k mount.
