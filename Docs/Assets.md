# Assets

FRTEngine2's asset system is being built in milestones (M0-M13). This file describes what exists, briefly and
structurally; every milestone updates it. Today, after **M7 (materials as assets; game module ABI 9 unchanged)**,
shaders are compiled once and served from the derived-data cache, everything that reloads files in dev
builds learns about changes from one file watcher, and the asset registry catalogs every mount - rules, records, typed
tags, dependencies - for queries from `FRT.bat assets` and the editor's Assets, Asset problems and Data Browser panels.
Every included file of the engine and the templates has a committed `.meta` whose GUID is its identity; the editor that
owns a project creates, restores and re-GUIDs metas through each mount's VCS provider, and the meta lifecycle writes
only metas into `Content/` (the input library's create-on-load writes aside, until M10: see below).
Since M5 the engine knows the shape of data: Core and the game module declare reflected types, `.frt` data assets and
data tables (and CSV tables) are gathered into per-type columns whose every field is searchable, rows have stable ids
with pins and an opt-in id ledger, and a committed schema lock and one generated JSON Schema keep files and code honest
("Types and reflection" and the sections after it). Since M6 data assets, tables and raw files (the UI's fonts) build
into the derived-data cache and load at run time through one streamable manager, in the editor and the launcher from
the cache, in a package from the cook's loose chunks, read through DirectStorage in every game and editor host; the
editor edits data in an inspector, `FRT.bat package` cooks, and every exit and module reload runs the barrier with live
payloads ("Loading at run time (M6)" and the sections after it). Since M7 materials are assets too: `frt.Material`
`.frt` documents, built by the `Material` builder and loaded through the streamable manager into the one live
`SMaterial` per material that `CMaterialLibrary`, now a façade, hands out as before; `FRT.bat assets migrate` turned the
engine's and the templates' legacy `.frtmat.yml` files into documents, nothing loads a `.frtmat.yml` any more, nothing at
run time writes a material file, and packages ship materials cooked ("Materials (M7)"). Textures, models and input
files still load by path (M8-M10), and no runtime code or package reads a meta.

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
own files under `Local/`; into `Content/` only the meta lifecycle writes, and only metas (below).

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
  `OnAssetsChanged` as `Moved` (in one commit);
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
  - An edge resolved through an alias or a former path keeps its target, matches `is:redirected` and adds `REF006`
    (info) to its record; `FindByPath` hands a `REF006` notice back. A lost or broken meta's record keeps its
    redirects, as it keeps its GUID.
- **The meta's values** apply last: importer default < rules < meta. Its `Importer:` pin replaces the rules' choice of
  importer (still subject to `Importers.Exclude` and availability; an unknown name pins nothing), its `Cook`, `Chunk`,
  `Settings` and `Targets` override the rules', and `explain`'s provenance names the meta
  (`Content/Rock.png.meta`); its `Labels` are the record's authored labels, which `Label` rule selectors match.
  `SubAssets` applies to the sub-entries: `Renamed` keeps an old label's id for a new label, `Remap` adds a
  `Hard|Declared` edge from the sub-entry to the external asset, `Overrides` only names sub-assets in M4; a label the
  file lacks is a warning, and any `SubAssets` edit re-analyzes the file.
- **Companions**: files a record's importer reads besides its own (a glTF's `.bin` buffers) have class `Companion` and
  no record; they return to `Unclaimed` when no record names them.
- **Importers' Analyze** (cheap facts of the source, never a build): `Texture` (`stbi_info` on a header prefix: Width,
  Height, Channels, HasAlpha), `Model.Gltf` (cgltf on the JSON chunk: counts, `mesh:`/`material:`/`image:` sub-entries,
  external URIs as `Build|Path|Declared` edges, buffers as companions), `Material.Legacy` (`.frtmat.yml`, for the
  migrations and `MIG002` since M7: below), `Input.Legacy` (`.frtinputmap`: Actions, an edge per action, Primary;
  `.frtinputaction`: ValueType), `Raw`; since M5 `Document` (`.frt` data assets and tables, since M7 `frt.Material`
  documents too, "Documents" below) and
  `DataTable.Csv` (a `.csv` a rule or its meta claims, "Data tables" below); since M6 a game module's own importers
  (`SGameTypeRegistrar::Importers`), whose files its module's importer analyzes (`FindAssetImporter` falls back to the
  game rows; they are never recorded `ImporterUnavailable`). A schema-free scan finds `$asset`
  references in any parsed tree, and gathers a document of a type no module registered (`Schemaless | StaleTags`).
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
  `Material`); `DataTable.Csv` → `DataTable`; `Material.Legacy` → none since M7. `Texture`, `Model.Gltf` and
  `Input.Legacy` name none until M8, M9a and M10.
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
- A file with any error is rejected whole (`RULE001` with file, line and column) and its last good rules stay in force;
  a malformed file never stops start-up.
- M3 deviations from the design: `Scan.Quiet` alone makes an unclaimed file quiet - a file of an excluded or
  unavailable importer (`Texture.Psd`, `Texture.Krita`, `Model.Blender`; `Document` and `DataTable.Csv` are available
  since M5) stays `Unclaimed` and raises `RULE002` unless quiet; `Type`/`Label` rules may not set the importer or an
  Analyze-relevant setting; `Validation.Naming`, `Cook` and `PrimaryAssetTypes` are validated and listed, never acted
  on; `Safety` is a mount's own (`CRulesEngine::GetSafety`, `ReadSafetyOfRuleFile` for hosts), read by M4's lifecycle.
  `Types` and `Type` selectors name reflected types (M5), derived types included through `BaseName`; a name no module
  has registered yet is kept and matches nothing until a module registers it, and the semantics hash hashes the names,
  never runtime TypeIds. Importer settings are reflected `ImporterSettings` types (`frt.TextureSettings`,
  `frt.GltfSettings`, `frt.CsvTableSettings`; M5): rules, metas and `explain` read their fields, defaults and enum
  values from the type registry, as rule-file text, so every hash stayed as it was. A field marked
  `meta::AnalyzeRelevant` enters the `AnalyzeHash`: today only the four `frt.CsvTableSettings` fields, so a CSV setting
  edit re-analyzes exactly the files it applies to, and a texture or glTF settings edit still never re-analyzes; an
  `Importer:` or `Scan.Raw` change does. So does a `Types` or `Validation:` edit
  that changes what they filter, for the files under it: a record keeps its sub-entries and Analyze problems as they
  were filtered, so each record's `AnalyzeStamp` covers the effective type filter and Validation overrides of its
  folder (`CRulesEngine::GetAnalyzeFilterHash`; nothing filtered leaves the stamp of the settings alone).
- **Hashes.** A rule file's `RulesHash` covers its normalised entries (comments and formatting change nothing; 0 = no
  file). The *semantics hash* covers what turns those texts into results - the importer table (with each importer's
  availability and asset type names, since M5), the rules engine's version, the target - and the registry always resolves with an empty target, so every host agrees. A snapshot's
  `RulesBasis` is the semantics hash, plus for `AssetRegistry.snapshot` the engine file's `RulesHash` that `/Project`
  and the plugins fall back to; a different basis at load drops the file's RULEFILES rows, and its mounts are
  re-evaluated (in memory: glob matching, Analyze only where the `AnalyzeStamp` changed).
- **`Local/Assets/Rules.cache`**: the rule files as JSON lines (`{"format":"frt.rules.cache","version":1}`, then per
  file `{"kind":"file","mount","folder","file","level","hash","malformed"}` and per entry `{"kind":<section>,"mount",
  "file","line","rule","text"}`), for hooks and Lua that never parse YAML. Only the writer-lock holder writes it.

### Problems

Each problem has a `Subject` (the mount path of the file or folder, as spelled on disk), a `File` (the rule or source
file relative to the mount's owner root: `Config/Assets.yml`, `Core/Config/Assets.yml`, `Content/Art/Assets.yml`),
line and column; absolute paths appear only in messages. They are kept per subject and source: `Scan` (PATH001-003,
unlistable folders, skipped links), `Rules` (RULE001), `Analyze` (importer diagnostics, REF007, a failed Analyze with
code 0; since M5 the documents' and CSV tables' TYPE, DATA and ROW problems, at a `FieldPath` such as
`Rows.Rifle556.Damage`), `Unclaimed` (RULE002, recomputed once companions are known), `Registry` (REF006 and PATH001 of
edges; since M5 also REF002-004, REF009, DATA005 and NAME001, computed at each commit and again after a snapshot load,
never stored in a snapshot) and `Lifecycle` (what the meta lifecycle reports: META*, VCS00x, and the hosts' MIG001).
A rule file's `Validation:` overrides the severity of every source but `Rules` (a file cannot silence its own RULE001)
and `Registry`, whose severities are fixed.

| Code | Rule | Severity | Source |
|---|---|---|---|
| `PATH001` | two files or folders whose names differ only in case (portable fold) in one folder (so, at the first differing folder, any two paths of a mount); an edge whose path matches two records | error (a warning before M4) | Scan, Registry |
| `PATH002` | a name illegal on a supported platform, or not valid UTF-8 | error (a warning before M4) | Scan |
| `PATH003` | a mount-relative path longer than 180 UTF-8 bytes | warning | Scan |
| `RULE001` | a rule file error: unknown key, wrong type, bad glob, unknown importer, setting, preset or target, a mount-level section in a folder file | error | Rules |
| `RULE002` | an unclaimed file not in `Scan.Quiet`, once per folder and extension | warning | Unclaimed |
| `REF006` | a reference that resolved through an alias (a meta's `Aliases`, a renamed sub-asset's new label), a former path (`FormerPaths`), or a path spelled differently from the file on disk | info | Registry |
| `REF007` | a legacy path reference in data: a `.frtmat.yml` material's texture path that `migrate material-refs` has not converted (a project behind; the engine and the templates have none since M7) | info | Analyze (`Material.Legacy`) |
| `META001` | an included file without a `.meta` after the creation delay | error with `--ci`, guests or `Safety.AutoRepairMetas: false`, or when its content cannot be read to derive its GUID (in use, access denied: only that file waits); otherwise the owner creates the meta | Lifecycle |
| `META002` | an orphan `.meta`: its source is gone | warning | Lifecycle |
| `META003` | a duplicate GUID | error; with `Safety.AutoResolveDuplicates` the owner re-GUIDs the losers | Lifecycle |
| `META004` | a broken meta: a parse error, conflict markers, two `Guid:` lines | error | Lifecycle |
| `META005` | a meta that parses and is not canonical (`resave --metas` rewrites it); never one a newer engine wrote, which this build reads and does not rewrite | warning | `validate` |
| `META006` | a meta whose case differs from its source's | error | Lifecycle |
| `META007` | a meta beside a file the rules exclude (a rule file too), or beside one of a class that takes no meta (a companion, an unclaimed file) | warning | `validate` |
| `META008` | `MissingMeta`: a lost meta that no repair will restore (no verified copy, its GUID live in another meta, a read-only file or `Safety.AutoRepairMetas: false`), or a new file that an orphan meta matches and that is not paired automatically (ambiguous, read-only, or `Safety.OrphanPairing: false`) | error | Lifecycle |
| `META009` | an orphan meta that matches a new file and is not paired with it automatically: by content outside the move window, or a match that `META008` reports (relink suggestion) | info | Lifecycle |
| `VCS001` | CRLF in a hashed FRT text file; since M6 such a source builds Transient (in memory, never written to the DDC or `BuildState`) and still loads | error | Lifecycle (metas), `validate` (rule files; `.yml`, `.frt`, `.csv`, `.ini`, `.frtinputmap`, `.frtinputaction` sources), the build service (a source it builds) |
| `VCS002` | the VCS refused a write (`CheckOut`, `Move` or `Delete` failed); the command wrote nothing | error | the command |
| `VCS003` | an asset and its meta tracked differently ("generated locally: commit it") | warning | Lifecycle (a meta this process created), `validate` (every pair, one `StatusOf` per provider) |
| `VCS004` | a Git LFS pointer file where a source is expected; never imported or hashed into a GUID | error | Lifecycle |
| `MIG001` | a repository behind the engine: its `Schemas/Migrations.yml` is missing, malformed or lacks a step this engine requires (since M7 also `material-refs` and `documents.material`); or ahead of it, the file a newer engine's `FormatVersion` (open it with that engine) | error | `validate`; the hosts' gate (`scan`, `status`, a refused AssetTool run, `CEngine`) |
| `MIG002` | a leftover legacy pattern: from M7 a `.frtmat.yml` asset in a repository root whose `Schemas/Migrations.yml` records `documents.material` (one merged from an old branch, say); from M9a `<stem>_mat<N>` beside a model without `SubAssets.Remap`; from M8, in a root whose file records `texture-colorspaces`, a material document's texture field (albedo and emissive `Srgb`, metallic-roughness `Linear`, normal `Normal`; occlusion has no slot) whose reference names a texture built in another space than the slot's: the main asset's effective `ColorSpace` (rules plus meta), or the variant's space for `sub: "variant:<Space>"` (on the document, `FieldPath` the field); at run time the GPU scene logs the same code once per texture and slot space when a claim's texture is published in another space (a default-string use no document shows) | warning; the message is the fix-it: run `FRT.bat assets migrate material-refs`, then `FRT.bat assets migrate documents` (`documents` alone for a file at the legacy header's `version: 4`, the only one it takes; `--engine` on `/Engine`); for a colour space, run `FRT.bat assets migrate texture-colorspaces` (for a texture of another repository root, whose own step counts only that root's uses: list the slot's space in its meta's `Settings.Variants` and claim it with `sub: "variant:<Space>"`, or use a texture of this root) | `validate` (not `--quick`, but for the paths asked for), the Asset problems panel; the GPU scene (run time) |
| `TYPE001` | a missing or unknown `$type`, a registered type of a role other than `DataAsset` that no asset type names as its document type (`frt.InputActionMap` and `frt.InputAction`, whose documents arrive in M10; `frt.Material` is a document type since M7), or a `$rowType` that is missing, unknown or not of role `TableRow`; the data is preserved | error | Analyze (`Document`, `DataTable.Csv` at `Settings.RowType`); `validate`'s one info per project whose game module is not loaded ("N document(s) not checked") |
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
| `DATA007` | a `meta::Validate` function failed | the validator's; error by default | Analyze (on the worker, or the registry's main-thread step for a type no worker may construct) |
| `DATA008` | a CSV format problem: BOM, delimiter or decimal mismatch, quoting, Excel mangling | warning; error for a ragged row | Analyze (at the cell, or at `Settings.<field>`) |
| `DATA009` | a value its field cannot hold: text in a number or bool field, a number past the field's width, a malformed reference map or a reference text of the wrong form (since M7 also a material's root `base:` that is no reference map to an asset), a struct, string map, keyed array or row that is not a map, an array that is not a sequence, a custom value its type cannot read; the field keeps its default, and the text is preserved | error | Analyze (at the value, with its field path; for a CSV table at the cell) |
| `ROW001` | a row key's format, a case-only duplicate key, a RowId collision, a key whose id equals another row's pin | error | Analyze (the gatherer, the CSV codec and the schema-free scan) |
| `REF002` | a dangling row reference, with a "did `Rifle` become `Rifle556`?" candidate: a key that appeared in the change that lost the row | warning; error at cook | Registry. The pin fix-it (`fix`, the problems panel's Apply) exists only where a candidate is named: in the process that committed that change, or from the id ledger for an id it holds (one once pinned). Once a hand rename is committed and the snapshot written, a later process still reports `REF002`, with no candidate and no fix-it: the ledger holds a row's id only once it was pinned, so write the `$id` pin by hand or update the references |
| `REF003` | a reference whose target's type is not the one its field expects | error | Registry |
| `REF004` | a hard reference cycle | error | Registry (on every record of the cycle) |
| `REF009` | a hard reference in a `TableRow` type, or a hard `TRowRef` in a `Primary` type, with its closure size | warning | Registry |
| `NAME001` | two primary assets with one `Alias:Name`; neither resolves by name | error | Registry (at commit, on both assets) |
| `META010` | the id ledger (`Schemas/Ids.lock.yml`, `Safety.IdLedger`) is behind the live row pins and aliases; `fix` appends the missing entries | warning | `validate` (`fix` appends the missing entries; the owner editor appends them when idle) |
| `LOAD001` | a load failed and its placeholder was published: a failed build or decode, a DDC read that missed twice in one load, a type gone after a module reload (or no runtime loader for it), an asset gone or now of another type while its slot loads, an unknown id or name once the initial scan is complete (dev), a typed handle of the wrong type; the line says which. Since M7 also a material the façade cannot load - not found (a standalone caller's; a model's missing material is one `[assets]` Info line instead), a record that is no material, a failed build or reload, a `.frtmat.yml` (which has no build) - which keeps the caller's default or its last good values | error (logged once, with the instigator chain) | the streamable manager and the slot API at run time (M6); the material façade (M7) |
| `LOAD002` | a synchronous load outside a loading phase (since M7 also the material façade's wait for a material requested outside one) | warning; error with `SyncLoadPolicy=Fail` | the streamable manager at run time (M6) |
| `LOAD003` | an asset not in the package: the cooked catalog does not hold the id or name, or a loose chunk failed to read | error | the streamable manager over a cooked catalog (M6) |
| `LOAD004` | a cooked stream that does not read: an import index outside the cooked import table, or bytes the type cannot take (an import the catalog cannot resolve is no failure: it keeps its authored id) | error | the data, table and raw decoders (M6) |
| `LOAD005` | a loose cook's cooked registry does not match the executable: a missing file, a registry of an older format (format 1, before M7's raw records: package again), an unknown type name, a `TypeVersion`, `SchemaHash`, `DefaultsHash` or (rows loaded in place) `LayoutHash` mismatch, a bad header or section hash, `CookId` or `Target`, a malformed section | fatal | the cooked-registry mount at start-up (Release, M6) |
| `COOK001` | a cooked asset references an uncooked or `Never` asset, with the instigator chain (`<instigator> → <referrer>.<field> → <target>: <reason>`); since M7 also a record whose importer names no build (a leftover `.frtmat.yml`) and a model's `material:` sub-asset (cooked from M9a) | error | `cook` (M6) |
| `COOK002` | an `SAssetId64` or path-hash collision in the cook (two different texts with one hash) | error | `cook` (M6) |
| `BUILD001` | a build step failed or crashed; the builder or the scheduler says why (a material's `base:` that names nothing, is no material, is a model's material sub-asset before M9a, or whose output the build service cannot hand over (built in memory only, or gone from the DDC); a cycle; an input with no build step) | error | the build service and its builders (M6; material bases M7); `cook`: every failed build step of a cooked asset, the builder's or the scheduler's (`cycle: ...`, `its input '...' failed`, `needs '...', and there is no build step for it`), as `its build failed: <the step's failure text>`, a failed rebuild after a DDC value that could not be copied included, and an importer this build does not have (M7); `--keep-going` lists every one |
| `DATA010` | a cross-asset validator (`IDataValidator`) reported a problem; the message starts with the validator's name | the validator's; error by default (a folder's `Validation:` list applies) | `validate`, the Asset problems panel and `cook` (M6; never the editor's commit path) |

The engine and the templates are clean of PATH001-003, RULE001-002 and errors, since M7 of `REF007` and `MIG002` too,
and every file of theirs that takes a meta has its committed one: the golden dumps assert it (Core-Test runs them with the lifecycle reporting, so a
metaless file is a `META001` error there), and `FRT.bat verify` runs `validate --ci` on each, with each template's game
module built and loaded.

### Queries (`Assets/Registry/AssetQuery.h`, `QueryEngine.h`)

One text syntax serves `FRT.bat assets query`, the Assets panel and the Data Browser (design §5.8): `rifle "assault
rifle"` (substring of name or path), `type:Texture` / `t:` / `type=frt.Texture`, `dir:/Project/Data` (recursive; `dir=`
that folder), `label:Boss` / `-label:Debug`, `Width>=1024 Name:Rif` (`:` is a prefix for text, equality otherwise),
`Key in (a,b)`, `ref:X` / `ref:~X` / `dep:X` (referencers, transitive referencers, dependencies; X is a mount path with
an optional `#label`, an `Alias:Name`, an `Alias:Name#Row`, or a unique name), `is:<predicate>`, `or`, `( )`,
`order:Key [asc|desc]`, `limit:N`, `rows` / `table:X`. Errors carry the column of the term at fault.

- **Types** (M5): `type:X` (`t:`, `$Type`) looks `X` up among the reflected types first (matching `$Type`, derived types
  included; `type=` exact), then among the asset types (`type:frt.DataAsset` lists every data asset). A short name
  (`type:WeaponData`, `type:Texture`) is the segment after the last dot and must name one type across both registries;
  otherwise a positioned error lists the candidates.
- **Rows** (M5): `rows` matches the rows of data tables instead of assets (`rows type:AmmoRow Damage>10`), `table:Ammo`
  the rows of one table (`DataTable:Ammo` first, then a mount path); a row's `$Name` is its key and its `$Path`
  `<table>#<key>`. Enum tags compare by name (`DamageType=Fire`); result columns show enum names and units. A query's
  enum literal, like settings text, matches an entry's name byte for byte, then in any case, then a former name byte for
  byte, then in any case (M6), so a former name never shadows an entry's name.

- `is:` with data: `broken-ref`, `unused`, `legacy-ref`, `excluded`, `problem`, `stale-tags`, `primary`,
  `redirected` (an edge of its own resolved through an alias or a former path) and `pending-meta` (its file gets a
  meta and has none yet; a type-excluded file never gets one); since M5 `redirected` also lists records loaded through
  a former name, a former type name or an upgrader (`LoadedThroughRedirect`) and rows resolved through a pin or a CSV
  rename, and `broken-ref` a row reference whose table lacks the row. `unsaved` parses and matches nothing until M11 (a
  note says so): M6 runs an open document's unsaved edits as transient builds, and the registry's overlay of them is
  M11's.
- System columns, for predicates, `order:` and result columns: `$Type`, `$Name`, `$Path`, `$Folder`, `$Labels`,
  `$Size`, `$ImportStatus`, `$Problems`, `$Referencers` (distinct referencing files), `$Dependencies`, `$CookRule`,
  `$Chunk`, `$PrimaryName`; tag keys per type (`frt.Texture`: Width, Height, Channels, HasAlpha; `frt.Model`:
  MeshCount, MaterialCount, ImageCount, VertexCount, TriangleCount; `frt.Mesh`: VertexCount, TriangleCount;
  `frt.InputActionMap`: Actions; `frt.InputAction`: ValueType; since M5 these come from Core's import-facts reflected
  types, key for key as before, and a reflected data or row type adds a key per searchable field path, see "Types and
  reflection"; since M7 `frt.Material` is such a data type, a key per field path - `roughness`, `alpha.mode`,
  `albedo.texture` - so `type:frt.Material roughness>0.5` works and its texture fields are reference tags).
- Sub-assets: a query returns main records, plus the imported sub-assets of a type that exists only as a sub-asset
  when a `type:` term names it (`type:Mesh` finds a glTF's meshes; `type:Texture` lists texture files, not the images
  a glTF names).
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
| `<root>/Local/Assets/OpJournal.log` | the planned steps of the meta operation in progress (checksummed frames, flushed before the first file is touched; removed when it ends), each write with what its file held when it was planned; rolled forward at the next start | the root's writer: the lifecycle's repairs and the meta verbs |

A snapshot is sections with their own layout versions and checksums; a bad section is dropped alone and only what it
held is rebuilt (design §5.3). Every section other than `ASSETS` and `DEPS` is at layout 4: M4 filled `ALIASES`,
`FORMERPATHS`, `METAS` and `TOMBSTONES` at layout 2, layout 3 writes a meta's `FILES` entry as its source's index, and
layout 4 writes `METAS` as its blocks (each copy naming its block and its source file), so an older snapshot is not
used: one cold start (M6 moved `TYPETABLES` to layout 5 and the journal to format 7: see "First start after M6"). M5 moved `ASSETS` and `DEPS` to layout 5 (two type columns, type names in one `TYPES` table
indexed by both, `TYPETABLES` keyed by name, an edge's expected type and name targets), then `ASSETS` to 6 and `ALIASES`
to 5 so that no snapshot of an unmerged M5 build is used, and the journal to format 6 (M4's identity state of format 4,
plus a record's type names, an edge's expected type and name targets, the computed tags of a deferred step, and the
revision a delta's validators looked things up in); see
"First start after M5". In memory a meta's row shares its source's path bytes (the path plus `.meta`) and interns no name. Losing
`METAS`, `ALIASES` or `FORMERPATHS` re-evaluates the file's mounts, which reads the metas again; losing `TOMBSTONES`
forgets them. The journal is replayed only beside its own snapshot. The journal holds the deltas committed since the snapshot (one checksummed frame per
commit; a torn tail is dropped) and is replayed when its header names the snapshot. The **loss contract**: losing any
of these files costs time, never correctness - a missing or rejected snapshot is a cold scan, a lost journal a rescan
of what it held, a lost ProjectId a cold start; the scan, rules and Analyze rebuild everything from `Content/`.
Snapshots are written from a view on a worker after 1000 records, after 60 s idle and at a clean exit.

### Registry service (`Assets/AssetRegistry.h`)

`CAssetRegistry` keeps the registry store (`Assets/Registry/RegistryStore.h`) current from the disk. The asset stage
(`CAssetStage`, M6; "Loading at run time (M6)") owns one in Debug and Development hosts with a project, headless too
(Development-Headless opens the DDC and builds like Development since M6), and `CEngine::GetAssetRegistry()` forwards
to it (null in Release, in tool hosts, in the project manager and with `[Assets] Registry=0`, where the stage runs a
private, read-only registry of `/Engine` for the fonts); game code never reaches it. Start-up (design §5.4): `CEngine` resolves
the mounts once (`CMountTable`: `/Engine`, `/Project`, `/Plugin.<Name>`), adds every mount's content and rule-file
directory to the watcher and installs the table for `paths::ToMountPath`; the registry reads the mount rule files,
subscribes to the watcher (changes are buffered until the initial scan is complete), loads the snapshots on a worker
while every mount is stat-scanned, and turns each scan into deltas of at most 256 files on a worker. A file is analyzed when it is new or
changed, has no record or a `StaleTags` one, or its `AnalyzeStamp` or importer changed; a file whose rule chain changed
(its folder's or an ancestor's `Assets.yml`, its mount's `Config/Assets.yml`, the engine's for every other mount, or a
snapshot whose `RulesBasis` differs) is re-evaluated in memory; anything else costs a stat. `RULE002` is computed per
folder once companions are known; a record that starts or stops naming a companion in a folder its scan did not cover
queues a scan of that folder, which recomputes its `RULE002`. The editor and the dev Launcher wait for the initial scan before their first
`BuildWorld` (since M6 `CAssetStage::WaitBeforeBuildWorld`, the streamable manager's `PumpUntil(IsInitialScanComplete)`,
so the scan wait and the asset loads share one wait) and log `[assets] initial scan: <files> files, <records> records,
<ms> ms; BuildWorld waited <ms> ms (analyzed <a>, hashed <h>)`. `Pump` (in `BeginFrame`; since M6 the registry catalog's
tick in the stage's `Pump`) commits at most 2 ms of deltas per frame, and a wait commits whole deltas; panels poll
`GetRevision()`, engine systems may subscribe to `OnAssetsChanged`. At exit `Quiesce()` (M6, decision 6) stops repairs
and the watcher, finishes the deferred computed tags, commits what is queued, writes the exit snapshot while the game's
types are bound and closes the journal; after it the registry writes nothing, its scan state never moves (a scan it cut
short stays incomplete), and `ShutDown()` writes no second snapshot.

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
when such an operation waits, so an ordinary start spawns no git there); one it cannot finish is named. A process
without the lock rolls nothing forward and says one waits (`DescribeUnfinishedOperations`: every root, whatever the role).
Both hosts hand the governing rule file's `Safety.BuilderSourceGuard` to the builder guard at start-up
(`ApplySafetyOfRuleFile`): the opened project's, the engine's for `--engine` or with no project.

**Engine-owner mode (M4, §4.7).** `/Engine` is owner-writable when the opened project lies inside the engine checkout
(`Templates/*`), with `FRT.bat assets <verb> --engine` (no project: that run owns `<engine>/Local/Registry`), or in the
editor with `-Assets:EngineWritable=1`; it stays read-only for an engine that external projects use. The project's
writer in that mode (its lifecycle repairs: `ClaimsEngineOwnership`) takes `<engine>/Local/Assets/Owner.lock`
best-effort, after its project's, so while it is open a writing `--engine` run exits with 4: without it (another
in-engine editor has it) `/Engine` is read-only for this process, one line says who holds it, and the project still opens; only the
project's own lock makes a second writer exit. With it the editor passes `SAssetRegistryDesc::bEngineMetasWritable`,
and the lifecycle repairs metas in `/Engine` through a second `CAssetWriter` on the engine root, with that root's own
`OpJournal.log` (rolled forward at start-up), and nothing more: no `Engine.snapshot`, no journal of `/Engine`, no fences
there, so `/Engine`'s `METAS` copies are as fresh as the last `--engine` run. AssetTool never owns both: `--engine` runs
act on `/Engine` alone, other runs on `/Project` and its plugins.

### The editor's Assets panel

`Editor/Source/AssetsPanel.h`: a search box in the query syntax, the positioned error when the text does not parse or
compile, and a table of the matches (Name, Type, Path, Size, Problems) with a default limit of 500. It polls
`GetRevision()` once per frame and runs its query again when the text changed, or when the revision moved while it is
visible; its rows are copied text, never record ids. It only reads. The default layout docks it beside Stats; View >
Assets toggles it. The smoke test checks it against the registry's own answer for `type:Texture`.

### The editor's Asset problems panel (M4)

`Editor/Source/AssetProblemsPanel.h` draws, and `Assets/Meta/ProblemList.h` (Core, so Core-Test checks it) makes, one list
(design §12.8): `RunValidation`'s, the function `validate` prints, over every mount of the editor's registry (`validate` and
`validate --engine` together), on a worker over a view the registry handed out - when the panel first draws, when the
revision or the lifecycle's fix-its and providers (`SAssetRepairsStats::Changes`) moved while it shows (at most once a
second), and while an applied fix waits for a list, shown or not. Its options are `validate`'s but for the providers: the
lifecycle's, so no VCS is asked (no `VCS003`) in a process that writes nothing (a read-only editor, a guest: they detect
no provider) or before detection settles. Each problem gets its asset
(a meta's problem goes with its source, a sub-entry's with its file) and that asset's type; the list is grouped by asset
in the registry's order and filtered by severity, code (its start, any case), type and folder (under the fold). Each
entry has **Go to** (the Assets panel lists the asset by `$Path=`, a folder or mount root by `dir:`, a file without a record
by its folder; since M6 a data asset or a `.frt` table row also opens in the inspector), **Open** (the file the problem names, relative to its mount's owner root,
else the asset; disabled while it does not exist, and **Show** in Explorer instead for a file the shell would run) and **Copy line** when it has a line. Fix-its are not stored on diagnostics: `GetProblemFixIts` asks
`CAssetRepairs::GetFixIts`, so a button applies the lifecycle's own action through `ApplyFix` - create a meta, restore the
verified copy, relink an orphan, rename a meta to its source's case, re-GUID a copy (with its whole set), keep A alias B,
retry what the VCS refused (VCS002), and for a lost meta "create it again" (its GUID) or, after a meta swap, "a new GUID".
An action is disabled, with the reason, in a mount the process does not write (read-only, a guest, `/Engine` outside
engine-owner mode). Shown and copied, never run: the provider's restore command for a lost meta (Git: `git checkout --
<meta>`; never after a meta swap or for a new file an orphan matches, where it would duplicate a GUID or name a file the VCS
never had), its add command for the untracked half of a `VCS003` (`File` names that half; absent under None, since FRT never
stages), and `"<engine>\FRT.bat" assets fix --engine` for a `META001` on `/Engine` in a process that does not own it.
`VCS004` is a message (`git lfs pull`). In the live editor `ApplyFix` only queues and returns a ticket: the lifecycle says
when the fix ran and whether it was refused or not applied (`CAssetRepairs::GetFixResult`; a queued fix never times out),
and once it ran the lists after it say fixed (the problem is gone) or no change (still there in a list made 30 s later).
In a process that writes nothing (read-only, a guest) the panel lists and offers commands, and applies nothing. PATH
renames, reference relinks, hints and aliases are M11's. The smoke test checks that the panel lists exactly what
`RunValidation` returns with the same options (`[smoke] ok the Asset problems panel lists ...`, which `FRT.bat verify`
requires), that a `META001` on `/Engine` offers the `assets fix --engine` command, that a read-only editor can apply none
of its fix-its, that it draws its rows, the code filter, and Go to; it captures the panel.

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
  `frt.AlphaMode`: "Materials (M7)"), and the importer-settings types), config, memory, worker pool, then the game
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
  enter the gather hash.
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
- **Hashes.** Per type a schema record: SchemaHash (dev and cook: names, kinds, versions, targets, enum entries and
  their former names), LayoutHash (plus offsets and sizes), DefaultsHash (the cooked default value image) and, for game
  types with functions (upgraders, computed tags, `meta::Validate`; an `IDataValidator` does not count), the module's
  CodeStamp (its PDB GUID and age). A type table follows its TagSchemaHash (keys, defaults, enum values, what gathering
  reads; no CodeStamp from M6) and keeps one CodeStamp per configuration (Debug, Development, Debug-Headless,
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
  `Schemas/frt.schema.json` (Core's types: `frt.DataTable` and, since M7, `frt.Material` with its six groups,
  `frt.AlphaMode`, `frt.Color` and the reserved `base` key as a reference map), a project's `Local/Schemas/frt.schema.json`
  (Core's and the module's, regenerated by the owner editor after a reload that changed a schema). Enums by name, Range
  as minimum/maximum, Tooltip as description, keyed arrays as objects; unknown keys stay legal, and `null` is accepted
  wherever a file may hold a tombstone. It needs editor data, so only a tool build writes or checks it. Since M7
  materials are `.frt` documents of this schema, and the separate `.frtmat.yml` schema is gone. `FRT.bat setup` (and
  `new`) writes the IDE hints: VS Code's `.vscode/settings.json` (`*.frt` as YAML, `yaml.schemas` to the schema) and JetBrains'
  `jsonSchemas.xml` under `.idea/`; a project's point at its `Local/Schemas/frt.schema.json`, copied from the engine's
  until `assets schemas` writes its own. `.vscode/` is git-ignored.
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
  (`frt.DataTable`; since M7 `frt.Material`), else to `frt.DataAsset` for a registered type of role `DataAsset`;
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
  asset, a row or a tag, read-only.
- **No module, or a type it does not register**: the schema-free scan (edges by `$asset`, generic rows, the old tags
  kept as `StaleTags`); the document is analyzed again when a module load registers the type. A type released by a
  reload keeps its records' tags as `StaleTags` until it returns.
- **Writing.** Documents are edited only through `CDataTreeEdit` (`Reflect/DataTreeEdit.h`) and written only by
  `EmitDocument` (`Reflect/DocumentIO.h`): canonical numbers for fields with a descriptor (a scalar without one, an
  unknown key or `$note`, keeps its source text), fields in declared order and then unknown keys as written, rows,
  keyed arrays and string maps sorted, enums by name. Three writers use it in M5, each through the VCS and the op
  journal: `assets resave --type|--redirected`, the dedupe's `$asset` rewrite of a re-GUIDed copy, and the `REF002` pin
  fix-it; M6 adds the inspector's Save ("The inspector (M6)"), and M7 the two material migrations (`migrate
  material-refs`, which writes the canonical body under a legacy header, and `migrate documents`; "The meta verbs")
  and the inspector's Save of a material document. None rewrites a `TYPE005` document, and each leaves every other reference as read. The canonical emitter
  never re-texts a number in a meta either.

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
  `DataTable:Ammo#Rifle556`) resolve through them and follow every change of the names and rows they name. Each row counts
  its referrers (`CRegistryView::GetRowReferrerCount`).
- **Reference checks** (Registry problems, at commit): `REF002`, a reference to a row its table lost, a warning that
  names the key that appeared in the same change and offers the pin as a fix-it (`fix`, the problems panel's Apply; only
  in the process that saw the row go, or from the ledger); `REF003`, a target that is not of the field's type or a
  derived one; `DATA005` (tool builds), a target the field's `AllowedTypes` does not name; `REF004`, a cycle of hard
  references (on each record in it); `REF009`, a hard reference in a row type or a hard row reference in a primary type,
  with its hard closure size.
- **The id ledger** (`Assets/Meta/IdLedger.h`, opt-in with `Safety.IdLedger: true`): `Schemas/Ids.lock.yml` beside the
  project (the engine checkout for `/Engine`) records every alias, row pin and consolidated GUID, `{ Retired, Canonical,
  Kind: Alias|Pin|FormerName|Consolidation }`, sorted, one line each, append-only. The owner editor appends missing
  entries when idle and `assets fix` appends them; guests, `--ci`, read-only and scripted runs never do. A ledger behind
  the live redirects is `META010`. The registry reads it at start and when it changes, so a retired id keeps resolving
  after its alias or pin is pruned, and a row id the ledger holds that no row has any more is `REF002` even with no
  referrer. The engine and the templates keep it off and commit no ledger.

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
materials load through it too, into the live objects the material façade hands out ("Materials (M7)"); textures, models
and input still load by path (M8-M10).

- **The asset stage** (`CAssetStage`, `Engine/AssetStage.{h,cpp}`) owns the asset runtime of a host: the registry (dev),
  the build service (dev), the I/O backend, the dispatcher and its chunk source, the streamable manager, the asset
  manager, the `CpuData` pool, the data, table, raw and (M7) material asset types, the material bridge it installs, and
  the Global and `ModuleAssets` sets. `CEngine` holds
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
  the world being built or played) and `ModuleAssets` (the module's own set, cleared by the barrier), and
  `SGameTypeRegistrar` gains `AssetTypes`, `Importers`, `Builders` and `Validators`, each registering one object with
  `Add` (`Importers`, `Builders` and `Validators` are null in Release; `AssetTypes` refuses every registration until ABI
  10, since `IAssetType` changes in M8 and M9a: game importers and builders make records of Core's asset types). It can
  request, wait, read and query, never pump or reconfigure: `Pump`, `TickGpu`, `RegisterPool`, `AttachGpuDevice`,
  `SetDeterministic` and the barrier hooks are on `CStreamableManager::CEngineAccess`, which only `CAssetStage`,
  `CRenderer` and the tests construct.
- **Handles** (`Assets/Runtime/`; module ABI 9, 8 bytes each). `HAsset` is a slot index and generation; `TAssetPtr<T>`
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
  the cooked `PATHS` in a package), and dev builds check a constant's path hint once and log a stale one.
  `Assets/BuiltinAssets.h` holds the engine's constants (the four fonts, with the GUIDs of their committed metas).
- **`CAssetManager`** (`Assets/Manager/AssetManager.h`), the front door over the stage's catalog and streamable manager,
  with no index of its own: `Resolve` (a constant, or the three text forms: a mount path with an optional `#label`,
  `Alias:Name`, `DataTable:Name#Row`), `LoadNow<T>` and `LoadNowSlot` (both forms), `TryGet`, `ReadRaw` (a raw asset's
  bytes, copied), `GetStreamableManager`, `GetCatalog`, `IsIdle`, `DumpLoaded`, `ExplainResidency`. Text resolves the same
  in dev and in a package. A text `LoadNow` waits as decision 52 says: a mount path waits for its record, `Alias:Name`
  and `DataTable:Name#Row` wait for the initial scan, and a name still unknown after it logs `LOAD001` (dev) or
  `LOAD003` (cooked) once per name and returns an empty handle.
- **`CStreamableManager`** (`Assets/Runtime/StreamableManager.h`; its state, `SImpl`, is in the internal
  `LoadPipeline.h`) loads through an `ICatalog` - `CRegistryCatalog` over the live registry in dev hosts,
  `CCookedRegistry` in packages - and the `IIoBackend` below. `Request(ids, priority)` returns a `CStreamableHandle`
  (move-only; destroying it releases): `IsComplete`, `HasFailures` (the requested ids only, not their dependencies),
  `GetProgress` (bytes-weighted), `SetPriority` (work not yet issued), `Release` (no longer needed: pins and refs drop,
  pending callbacks go), `Cancel` (the same now, and the reads and builds nobody else pins stop), `WaitUntilComplete`,
  `Get<T>(i)`, `OnComplete` (runs inside the full `Pump`, in the frame the request completes), `Combine`. An empty
  request is a completed handle, never null. `LoadNow` is an explicit, accounted synchronous load; `TryGet` never does
  I/O; `GetChanges()` lists what the last full `Pump` published (`Published`, `Reloaded`, `Failed`, `Unloaded`,
  `Unbound`, each with its `ContentVersion`): the one notification, §9.1's `OnAssetsReloaded`. The request walks the hard
  closure through the catalog with no I/O and pins every slot of it, one I/O group per asset (the Header chunk first);
  every wait escalates its requests to High; failures publish in issue order; an owner holds a private ref on each direct
  hard dependency from the start of its load; and a revived owner whose dependency went while it was Cached waits in
  `WaitingDeps` while that dependency loads again. One Failed slot serves each unknown path; a released transient, or an
  asset that changed while it was held, is freed rather than Cached; an asset removed or retyped while its slot loads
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
  reload in phases. A synchronous load outside a phase is counted (`SyncLoadsInGameplay`, with its first location) and
  logged once as `LOAD002`; `[Assets] SyncLoadPolicy=Fail` makes it an error (the captures that hold it are M10's).
- **Load sets** (`CLoadSet`, `Assets/Manager/LoadSet.h`): `Preload(ids or FRT_ASSET constants)`, `Add(handle or
  pointer)`, `WaitUntilComplete`, `GetProgress`, `GetResidentBytes`, `Clear`. Who owns which: each host's world has
  one, `SGameContext::WorldAssets`, so `BuildWorld`'s loads live as long as the world (the editor's edit world, the
  Launcher's game world); a play session has its own (`CPlaySession`, cleared at Stop); `ModuleAssets` is the stage's,
  one per loaded module, cleared by the barrier; the Global set is the engine's (empty in M6; since M7 it holds the
  material façade's materials for the stage's life, M7 decision 6, and the exit barrier clears it beside the module's
  set, so what it holds is no leak). Two sets that share assets
  keep them loaded once (GEA Table 7.2: `Y.Preload` before `X.Clear` reloads nothing they share).
- **Deterministic mode** (`[Automation] DeterministicStreaming`, on by default in automation runs; set at stage start, so
  the fonts and the first world load deterministically too): loads publish in request order, closures in post-order
  (dependencies first), `Pump` step 4 waits until everything issued up to `Frame - LatencyFrames` (0) is decoded, a
  table finalizes in the `Pump` that starts it, and what publishes in which frame depends only on the requests, not on
  I/O timing or the backend. Textures keep `CTextureManager::SetDeterministic` until M8. The capture gate also waits
  for `Assets.IsIdle()`.
- **Placeholders** (design §8.9): a data asset's Loading and Failed placeholder is its type's default instance; a
  table's is an engine-owned empty table of its row type (made on first use); a raw asset's is an empty span; a
  material's (M7) is one engine-owned `SMaterial` whose GPU table values equal the GPU scene's slot 0.
  `Payload` is always valid: a payload, a placeholder or, after a module release, the Unbound sentinel.
- **The `CpuData` pool** (`Assets/Runtime/CpuDataPool.h`), the manager's first residency pool: it charges each slot with
  the TLSF bytes its `Finalize` allocated plus its decode output's `CAssetHeap` bytes, keeps Cached slots as a soft cache
  and evicts them by load priority, last-used frame, reload cost and id when the budget is exceeded (budget and
  high-water trims ignore `SoftCacheMinFrames`; the high-water callback, at 90% of the engine's 2 GB TLSF arena, only
  notes, and the next `Pump` trims). A Background or Normal request made over budget is held without pins (a reserved
  `Queued` slot for a new id) and admitted in issue order once under budget or escalated; a request whose assets are
  already resident is admitted at once; High and Critical are admitted over budget with one line each.
- **The `[Assets]` keys** (read once at stage start; decision 38): `CpuDataBudgetMB` (512), `FinalizeBudgetMs` (2;
  ignored in deterministic mode), `SoftCacheMinFrames` (120), `SyncLoadPolicy` (`Count`, or `Fail`), `GpuDecompression`
  (`Off`, or `Auto`; `Off` until M12), `IoStagingMB` (128); with `Registry`, `ReadOnly` and `Watch` from earlier milestones, and since M7,
  in dev hosts only (Release ignores it with one line), `RecordMaterialUses=<file>` (the material-use recording, in
  "Materials (M7)"). M7's `Loader` key (the material bypass) is gone since M8.
- **Fonts** (design §14.6): the UI's four fonts are `frt.Raw` assets, `CImGuiLayer::StartUp(Window, Renderer,
  CAssetManager&, IniPath)` reads them with `ReadRaw` in its "UI start-up" loading phase (`CFontSet::AddTo` takes their
  bytes), and on a cold start they wait for their own records. Without a DDC in dev or a cook in Release no font
  reads, and the UI falls back to ImGui's built-in font (a missing fallback is left out).
- **The renderer's attach point** (`CRenderer::AttachAssets`, decisions 6, 10, 40): it hands the backend's native device
  (`IGpuBackend::GetNativeDeviceForIo`) to the manager's I/O backend and makes `CGpuScene::Update` call the manager's GPU
  residency tick (empty until M8). `AttachAssets(nullptr)` waits up to 10 s for the manager to be idle (a Frame-scope
  wait), then detaches; a wait that times out logs `[assets] exit: not idle after 10 s` with `DumpLoaded`, one that
  cannot progress `[assets] exit: not idle, the wait cannot progress (<s> s)`. Headless hosts attach nothing.
- **The slot table and the heap** (design §8.2): `CSlotTable` (`Assets/Runtime/SlotTable.h`) reserves 4M slots and
  commits each column in 64 KiB steps; a drop of a slot's counts to zero only enqueues it, and the next `Pump` decides;
  after `CAssetStage::ShutDown` every exported slot function is a no-op. `CAssetHeap` (`Assets/Runtime/AssetHeap.h`)
  holds I/O, decode and payload blocks: blocks of 1 MiB or more get their own virtual range; Debug poisons freed small
  blocks with 0xDD and decommits freed large ranges at once (a 64-range quarantine).
- **Stable log lines** (for smoke runs and verify): `[assets] stage: backend=<DirectStorage|Blocking> target=<T>
  source=<ddc|loose>` at start-up; `[assets] gpu device: attached` where a renderer runs; the registry's `[assets] initial
  scan: ...` before the first `BuildWorld` (dev); `[assets] idle at frame <f>: loaded <n> (data <d>, raw <r>, material
  <m>), failed <x>, sync loads <k>` once, when the loads are first idle after the first `BuildWorld` (since M7 `m` counts
  the façade's materials loaded through the manager: Demo 34, Blank 3);
  `[module] reload: resident <a> -> <b>, builds <n>, reads <m>` after every module reload; `[assets] exit: released <n>
  game payloads, <m> leaked` once per run; a leak as `[assets] leaked <k> public ref(s) of <name> (first requested at
  <file>:<line>...)`, a warning; and since M7, from every dev stage with a build service at its `ShutDown`, `[assets]
  builds: <b> run, <d> ddc hits, <s> state hits, <a> state appends` and, with `-Ddc:Verify` above 0, `[assets] ddc
  verify: <n> checked, <m> differed (BUILD002)` (decision 31: verify's evidence that a warm run built nothing and a
  read-only run appended no `BuildState` record).
- **`[Automation] ReloadGameModuleAtFrame=<n>`** (decision 27): at frame n the Launcher reloads its game module as a
  newer build would (`EndPlay`, the game and the world reset, the barrier, the load, `BuildWorld`, `BeginPlay`), with no
  file touched, logs `[launcher] reloading game module '<name>' at frame <n> ([Automation] ReloadGameModuleAtFrame)` and
  the reload line. It makes a run scripted, so read-only; builds without hot reload ignore it with a line.

## I/O (M6)

- **Two backends implement `platform::IIoBackend`** (`Platform/IoBackend.h`): `CDirectStorageIoBackend`
  (`Platform/Windows/DirectStorageIoBackend.cpp`, no header; `platform::CreateHostIoBackend(desc, &error)`) serves every
  game and editor host, Development-Headless included; `CBlockingIoBackend` (`Platform/BlockingIoBackend.h`;
  `CreateBlockingIoBackend`) serves AssetTool, the cooker and Core-Test: one `CBlockingFileReader` per open file, no
  cache, every group reported before `Issue` returns. Both read stored bytes into CPU memory, and the decoders
  decompress zstd (decompression has one site, the decoder); GPU destinations and memory sources (M8) and GDeflate (M12)
  fail their group. `Issue` takes per-asset groups (each group, one asset, reports on its own) and per-request cancel
  tags (`(LoadEpoch << 32) | Slot`); the sink posts to the dispatcher and wakes the owner's wait.
- **`CIoDispatcher`** (`Assets/Io/IoTypes.h`) resolves chunks through one `IChunkSource` - `CDdcChunkSource` (dev: the
  DDC value locations the build service publishes; a DDC read failure is a miss, never a failure) or `CLooseChunkSource`
  (a package's `Content/Chunks/`; a failed read is `LOAD003`) - opens files with worker open tasks through one 64-file
  LRU that never closes a file with a read in flight (a group waits for places before its opens, all or nothing, and a
  group reading more than 64 files fails at `Issue`), issues one backend batch per priority, adopts a transient build's
  blocks without a copy, and hands every finished group back to the main thread through `DrainCompletions`, cancelled
  and stale ones included, for the manager to discard; `DrainForBarrier` returns only once the backend has reported
  everything it was given. `CDerivedDataCache::LocateValue` gives a value's on-disk location for the runtime, and
  `DeleteRecord` removes a record with its value files (the miss path, decision 36).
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
  staging buffer, whichever is smaller: a DDC value or cooked chunk loads under any setting, short of a group of more
  than about 4093 reads (one slice's entries; a value near the 4 GiB importer cap at `IoStagingMB=1`), which DirectStorage
  refuses and decision 36's delete-and-rebuild path then handles.
- **Queues and thread.** Four file queues (Background..Critical, mapped to Low..Realtime) of 8192 entries each, with
  CPU destinations and no D3D12 device: the renderer's device (`AttachAssets`) is only stored until M8. One thread, "FRT
  I/O", submits slices of whole groups below the auto-submit point; each group gets its own status entry, so a failure
  fails one asset. A cancelled group always fails, and its destination stays the caller's until its status has
  completed.
- **Share mode.** A DirectStorage handle shares reading only, so while it is open nothing can replace or delete the
  file. Under DirectStorage the dispatcher therefore closes a DDC file as soon as its groups have reported: it keeps no
  idle DDC handle, and every load pass opens every file it reads. Loose cooked chunks, and every source under the
  blocking backend, keep the 64-file LRU. Opening a file through DirectStorage costs more than through the blocking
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
  `DefaultsHash` and `LayoutHash` of the record's type, then its discovered inputs (`NeedInputs` restarts the step, at
  most 3 times). Builders run on workers and never create a typed instance: `WriteCookedFromTree` cooks from the
  registry's defaults tree (decision 15).
- **Builders and importers register at run time** (`CBuilderRegistry`, `Assets/Pipeline/BuilderRegistry.h`): Core's
  (`Raw`, `DataAsset`, `DataTable` and, since M7, `Material`; each with a `BuilderVersions.inl` row whose GUID equals its
  version) and a game's
  through `SGameTypeRegistrar::Builders` and `Importers` (dev builds; null in Release), released with their module. A
  game importer's files are analyzed by its module's importer (`FindAssetImporter` falls back to the game rows), never
  recorded `ImporterUnavailable`; a game builder's key always carries its module's CodeStamp for the running
  configuration (decision 55), so its outputs rebuild after every module rebuild and are never shared: after a hot
  reload under another CodeStamp the build service names those outputs to the streamable manager (`DrainChanged`),
  which reloads a held one through a shadow and frees a soft-cached one; a reload of the same image rebuilds nothing.
  Typed access to an unknown id or path gives an empty handle (or null), with only the failure's own `LOAD001`. Targets
  (`Assets/Targets.inl`: `Win64-D3D12`, `Win64-Headless`) give each facet only its part: a facet-`None` step keys alike
  for both targets.
- **`BuildState` live** (`Local/Assets/BuildState.log`, format 2, `FRTBSLG2`): each step's entry holds its KeyBlob,
  inputs, Key, status, diagnostics, the DDC value locations of its outputs (`SDdcValueLocation`: DDC-relative file,
  offset, sizes, codec, raw hash; in chunk order, Values[0] the Header) and its source's stamp (hash, size, write time,
  file identity). A warm start resolves a load with no record parse on the main thread: it recomputes the StaticKey,
  compares the recorded inputs and publishes the recorded locations into `CDdcChunkSource`. A version-1 log is started
  anew with an Info line (no host used it before M6). Only the `Owner.lock` holder appends to `BuildState.log` and
  `BuildJournal.log`; read-only, guest and scripted runs keep their additions in memory.
- **Crashed and failed builds** (decision 54). Every build step appends `B <step>` (with its StaticKey) before it runs and
  `E <step> <result>` after it, so a `B` with no `E` at start-up marks the step crashed: `Ensure` answers Failed with an
  error naming it until a Retry (`IBuildProvider::Retry`: the Loaded assets window's Retry, `assets build --retry`) or a
  source change. A guest or read-only run (and `assets status`) reading the journal while the owner is alive (its
  `Owner.lock` names a running process) counts only the `B` lines from before the owner started: a later one without its
  `E` is a step still running there. A failed step writes nothing to the DDC and keeps the last good output and
  locations in service; its diagnostics stay in its `BuildState` entry, recorded with the inputs the builder read (an
  absent upstream is an "Asset" input that stays current only while the id is still absent), and `assets status` lists
  them in a "builds" section. Scheduler-level, DDC-I/O and in-memory failures are not recorded, so `status` lists
  builder failures only.
- **Transient builds** (`ECachePolicy::Transient`, in memory, never written to the DDC or `BuildState`): an open
  document's unsaved edits (decision 25, "The inspector (M6)"), a source flagged `VCS001` (CRLF in a hashed text file:
  it builds in memory and still loads) and a builder that always builds transient. A dependent of such an upstream
  fails with an error naming it: a stored build never depends on bytes no DDC record holds.
- **Determinism checks** (decision 48): `assets build --determinism-check` builds each matching step twice with the DDC
  bypassed and compares the bytes, a difference being `BUILD002`; `-Ddc:Verify=<percent>` rebuilds that share of the DDC
  hits (shader programs and asset steps alike) and compares them, a mismatch logging `BUILD002` at Error and making
  `assets build` exit 1 while the DDC value keeps serving. `verify --nightly` runs both, and `assets cook --verify`.
- **The data builders** (`Assets/Pipeline/Builders/{DataAssetBuilder,DataTableBuilder}.h`) build data assets and tables
  into one Header chunk (§11.3; `Assets/Types/CookedContainer.h`): the payload inline, imports as authored with a zero
  GUID for the asset itself, resolved to canonical ids at load. They read the `.frt` source (a CSV table through
  `DataTable.Csv`'s `Translate`) and run the type's upgraders; a table row keeps its old id when its file's meta
  `SubAssets.Renamed` renames it, and is then pinned; a CSV's codec errors (a missing, repeated or case-only key, a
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
  and A's once, while the service's `Restarts` counts the requested step's restart alone, C's, so 1; a warm one still
  restarts each dependent once, a known limit of M7 that builds nothing again). It reads the base's payload back into a
  tree with
  `reflect::ReadCookedTree` (`Reflect/CookedTreeReader.cpp`, the inverse of `WriteCookedFromTree`: worker-safe, no typed
  instance; references come back as `{ $asset, sub? }` without path hints, a row reference as its table with its RowId
  pinned as `id`; `dump asset` uses it too), keeps the leaves the base's mask decides and layers the document over them
  per leaf - `albedo: { color: ... }` keeps the base's albedo texture, `albedo: ~` resets the whole group to the C++
  defaults. The output's mask is the base's plus the document's own keys, and the base's surviving textures join its
  imports. `BUILD001`: a base that names nothing (it builds again by itself when the asset appears), whose output is no
  `frt.Material` or cannot be handed over by the build service, a model's `material:` sub-asset (until M9a), or a cycle
  (the scheduler's). An edit of a base rebuilds its dependents (early cutoff by output hash), and in dev hosts the
  catalog's reverse notes reload the loaded ones (`CRegistryCatalog`: every record that reaches a changed record through
  declared `Build` edges without `Path`, transitively, with the `InputsOf` of those edges' targets folded in). Analyze
  declares nothing new: the `base:` edge is the declaration. A base built by a game module's builder is not ensured
  again after a CodeStamp change (M6's limit on `GetUpstream`; no content has a `base:` before M9a's imported bases).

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
  (`FindAll` is an `equal_range`). An empty table has no row type in the registry catalog, so a `TAssetPtr<TDataTable<T>>`
  to one is `LOAD001` (with `ROWTABLES` in M10: M7 decision 38).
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

## Materials (M7)

Since M7 a material is an asset: a `frt.Material` `.frt` document ("Documents (`.frt`, M5)"), built by the `Material`
builder ("Builders and BuildState (M6)") into a cooked stream in the derived-data cache (dev) or a loose cooked chunk (a
package), and loaded through the streamable manager into one live `graphics::SMaterial` per material GUID, which
`CMaterialLibrary`, now a façade, hands out unchanged as `TRefShared<SMaterial>` (design §14.1; M7 decisions 1-13,
22-27, 48).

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
- **The façade** (`Graphics/Render/MaterialLibrary.h`; decisions 1, 5, 7, 48). `LoadOrCreateMaterial(path, default)`
  keeps its signature and `SGameContext::Materials` its type. `CEngine` attaches the library (the renderer's, or a
  headless host's `HeadlessMaterials`) through `CMaterialLibrary::CEngineAccess` with the asset manager, the stage's
  Global set and the stage's material bridge, and detaches it before the stage shuts down. Attached, a call turns the
  absolute path into a mount path and resolves it through the catalog (the registry in dev, the cooked `PATHS` in a
  package): a former `.frtmat.yml` spelling resolves through `FormerPaths` and is logged once per spelling as a Verbose
  `REF006` notice, and a path that resolves to nothing before the registry's initial scan is complete waits for the
  scan and is resolved once more. A cache hit by GUID returns the live object; otherwise the caller's default is
  registered with the bridge (the first caller's default per GUID wins) and the material is requested in the Global
  set. Inside a loading phase the call returns at once and the phase's end completes the material, so every material
  is final before `BuildWorld`, `BeginPlay` or a module reload returns, and before any frame; outside one it waits,
  counted as a synchronous load (`LOAD002` under `SyncLoadPolicy=Fail`; the templates' runs print `sync loads 0`).
  Until its phase ends a returned material holds the caller's default. The façade is attached while the bridge its attach named is installed and has not been uninstalled
  since: a stage shut down without a detach leaves it detached for good, whatever later stages install, and destroying
  it touches no stage. Detached (never attached, or after `Attach({})`: tools and tests without a stage) it hands out a
  transient of the caller's default, cached by path, and reads, writes, records and reports nothing.
- **The bridge** (`CMaterialBridge`, `Assets/Types/MaterialType.h`; decisions 3, 4). The asset stage owns one, installs it
  (`assets::SetMaterialBridge`) and puts back the one it found installed at `ShutDown`; a test installs its own
  (`CScopedMaterialBridge`), and Core-Test fails a test that leaves one installed. The bridge keeps one live `SMaterial`
  per GUID for the stage's life, shared by the façade and `TAssetPtr<graphics::SMaterial>` (a material slot's payload is
  that object), so no material address is ever reused within a stage and the GPU scene's pointer keys stay valid until
  M9a re-keys them. Each Finalize recomputes the live object from scratch: the first registered caller default (else
  `SMaterial{}`) overlaid with every leaf the asset decides, then the derived `Flags`, and `Version` + 1; `Version`,
  `SourcePath` and `LastWriteTime` are always the live object's own. So a key deleted from a file falls back to the
  caller's default. Destroying the bridge drops only its references: a material a model still holds stays valid.
- **Never writes; missing materials** (decision 8). Nothing at run time writes a material file. For a path that resolves
  to nothing, a standalone caller gets `LOAD001` once ("material not found; the caller's default renders") and a
  transient of its default, cached under that path; a model's caller (`SRenderModel::LoadFromFile`, whose derived
  `<stem>_mat<N>.frtmat.yml` spellings resolve through `FormerPaths` until M9a) gets one `[assets]` Info line, and the
  model renders its imported values. A record that is no material, a failed build and a `.frtmat.yml` (which has no
  build) keep the caller's default with `LOAD001` once.
- **Reload** (decisions 13, 23). A material file's save, an edit of its `base:` chain (the catalog's reverse notes,
  "Builders and BuildState (M6)") and an inspector edit (a transient build) reload through the pipeline (decision 37 of
  M6): the type's Finalize writes the recomputed values into the live object and bumps its `Version`; a failed rebuild
  keeps the live values with one `LOAD001`. `CGpuScene::Update` reports an existing material whose `Version` changed,
  and `CRenderer::PrepareScene` then restarts every view's accumulation, as it does for a rebuilt shader program. The
  material library's own watcher and its per-frame poll are gone, and scripted runs keep `[Assets] Watch=0`, so no file
  event can change a capture.
- **Placeholders and the GPU check** (decision 24). A handle to a material that is loading or failed gets one
  engine-owned `SMaterial` whose GPU table values equal the GPU scene's slot 0; the façade never hands one out (its live
  object keeps the caller's default, or its last good values). Dev builds have `CGpuScene::CheckMaterialEntries()`
  (read-only): for each live bridge material whose GPU entry that update drew, the entry's `Version` must equal the
  material's and its table row what `WriteMaterialData` writes of the current values (texture indices aside); an entry
  of a material no longer drawn keeps its last `Version` and is counted apart as undrawn, not compared. The editor smoke
  test runs it on the first frame after a rendered update that followed the world's build, each module reload and the
  material reload, and prints `[smoke] ok material entries: <n> checked after <what>`, whose count, the entries
  compared, verify requires to be every drawn bridge material (Demo 34, Blank 3 today: each template draws all of its
  bridge materials).
- **Texture paths until M8** (decision 10). `SMaterial`'s texture strings still feed `CTextureManager` by path: for each
  texture the asset decides, Finalize writes the referenced texture's absolute file path (empty for a null reference or
  an id nothing resolves, which renders the factors alone, as a missing file did); a field it does not decide keeps the
  default's string, which the façade first makes absolute against the folder of the path the caller asked for (a
  model's defaults are relative to the model's folder), so dev and a package open the same file even after the
  material's document moved through its FormerPaths; `SourcePath` (the material's current file in dev, the requested
  path in a package) no longer decides a texture. Ids become paths through `assets::IRawFilePaths` (`Assets/Catalog/RawFilePaths.h`), which the stage installs
  into the bridge: in dev the registry's record and the mount table, in a package the cooked registry's raw records and
  the package's mount table ("Cooking and packages (M6)"). It exists for the raw-copied kinds alone, until M8 claims
  textures by handle.
- **The package mount table** (decision 7). Release installs `CMountTable::ForPackage` at start-up (`/Engine` at
  `<package>/Engine/Content`, `/Project` at `<package>/Content`; no rule files, no plugins, no disk access), so
  `paths::ToMountPath` and `FromMountPath` work in every host; `CEngine::ShutDown` uninstalls the table in every
  configuration.
- **The material-use recordings** (decision 9; dev builds). `SRenderModel::LoadFromFile` marks its calls with
  `graphics::SMaterialCallerScope` (`Graphics/Render/MaterialUseRecorder.h`); any other call is standalone. Dev hosts
  started with `-Assets:RecordMaterialUses=<file>` (`[Assets] RecordMaterialUses`) record every distinct call of the
  material library, cache hits included; Release ignores the switch with one log line. The library writes the file when
  it detaches at shutdown: `# FRT material uses v1`, then one sorted line per use, `<GUID|-> <requested mount path>
  <standalone|model:<model mount path>#<Assimp index>> <XXH3-64 of the default, 16 hex> <default>`, the default being
  the caller's as the canonical flow map of the 18 authored fields. `ReadMaterialUses` and `MakeRecordedDefault` are its
  one reader. The templates' recordings are the goldens `Core-Test/Assets/Golden/MaterialUses-{Blank,Demo}.txt` (Demo 34
  uses of 34 materials, Blank 3 of 3: no material has two defaults, which `MaterialFieldGoldenTest` holds). Every full
  verify compares each in-place Development capture run's recording with them byte for byte (step "material uses
  (Development)"); `FRT.bat verify --update-material-uses`, run under the GPU lock, records them again, and
  `--update-goldens` never does. `migrate --material-uses=<file>[,...]` reads them ("The meta verbs").
  `Core-Test/Graphics/Golden/MaterialFields.txt` holds the compared fields (decision 36: the 18 authored fields, the
  resolved texture files and `Flags`) of every committed material per recorded use, as the legacy runtime read them; its
  test wrote it from the `.frtmat.yml` files and keeps it as a frozen record since the migrations, and
  `MaterialFieldEqualTest` (verification V1) requires every material, built and loaded through the builder, the decode
  and the bridge, to give those fields bit for bit for each recorded use.
- **Legacy materials.** After M7 nothing loads a `.frtmat.yml` ("Mounts, records and ids"): a project made before M7 is
  `MIG001` and opens read-only until `FRT.bat assets migrate --all` ("The meta verbs"), and until then its legacy
  materials render the caller's defaults, with one `LOAD001` each; a `.frtmat.yml` left in a migrated root is `MIG002`.
  The inspector opens one read-only ("The inspector (M6)").
- **The game ABI** (decision 1): no game-facing layout changes, and `FRT_GAME_API_VERSION` stays 9. `SMaterial` keeps its
  layout, deprecated members included, and `CMaterialLibrary` reaches game code by reference only, every member out of
  line and its state behind one pointer: its public surface is `LoadOrCreateMaterial` and `ForEachMaterial` (tools),
  engine plumbing goes through `CEngineAccess`, and `GameModuleAbiTest` pins `SMaterial`'s offsets and
  `LoadOrCreateMaterial`'s type. It stays a façade until ABI 11 (M10). The deleted members (`GetSerializers`,
  `SetFileWatcher`, `ReloadModifiedMaterials`) were engine plumbing no game called.
- **Tests and the benchmark.** `MaterialBridgeTest`, `MaterialLibraryTest` (spellings, phases, missing materials),
  `MaterialAbaTest` (verification V3: no live object's address reused, with a control run in which the bridge
  drops its objects and the check fails), `MaterialFieldEqualTest`, `MaterialFieldGoldenTest`, `WatchedReloadTest`'s and
  `AssetStageTest`'s material cases; `MaterialBenchmarkTest.HundredMaterialsLoadThroughTheFacadeFromAWarmDdc` (normal
  suite, dev builds) loads 100 materials with two textures each through the façade from a warm DDC in one loading phase,
  each pass a new stage, and guards `LoadMs`, `MainThreadUsPerMaterial` and `FinalizeUsPerMaterial` in Development
  (decision 41).

## Cooking and packages (M6)

- **Cook v0** (design §11; `Assets/Cook/Cooker.h`; `assets cook`) cooks `frt.DataAsset`, `frt.DataTable`, `frt.Raw`
  (the engine's fonts) and, since M7, `frt.Material` into `Local/Cooked/<Target>/`:
  - `Content/Chunks/<aa>/<AssetId64>.chunk`, one file per asset, the Header chunk at 0 and each bulk chunk at a 4 KiB
    boundary, the DDC's stored bytes unchanged; every asset in chunk 0 (M6);
  - `Content/AssetRegistry.bin`, the cooked registry, format 2 since M7 (raw records, below);
  - `Metadata/CookReport.json` (per asset its sizes and first instigator; raw references; totals; no time, no absolute
    path) and `Metadata/CookedSources.txt` (the converted sources' mount paths, for the packager; since M7 the
    materials', so no material source ships).

  Everything is written into `<Target>.tmp` and moved into place only when the whole cook succeeds. A failed cook moves
  nothing. If the move into place fails, the last good cook is put back; if even that fails, or the cook stopped between
  the moves, the next cook moves `<Target>.old` back before doing anything else. A leftover `<Target>.old` beside
  the last good cook that cannot be deleted fails the cook before anything moves. The cook deletes its directories
  through `platform::RemoveTree`, which takes paths of any length: a long project root puts the chunk files past
  `MAX_PATH`.
- **What it cooks** (decision 32): every included asset of those kinds minus `Cook: Never`, `EditorOnly`, without
  `--development-content` `DevelopmentOnly`, and target-excluded ones (the target's `Targets:` blocks and the meta
  applied). A reference to anything but a cooked, target-excluded or raw-copied asset (textures, models, meshes and
  input still ship raw, `raw` in the report) is `COOK001` with its instigator chain, an id or path-hash collision
  `COOK002`. A cooked asset's error-severity problem fails the cook, and so does a build that fails, even when
  the build service keeps the asset's last good output for the editor (decision 54). The cook fails on every
  error-severity `DATA010`, whichever record it is reported on (a result about several records is reported on one of
  them; one about an id the registry does not hold, on none), with the severity `validate` gives it: a folder's
  `Validation:` list applies (the project's root's for an id the registry does not hold). Unlike `validate --ci`, a
  warning does not fail the cook. Since M7 (decisions 11, 35) every failed build step of a cooked asset is `BUILD001`
  with the step's failure text, the scheduler's failures included (a cycle of material bases), and so is a rebuild that
  fails after a DDC value could not be copied. A record whose importer this build has and which names no build for it (a
  leftover `.frtmat.yml`) is excluded, the report saying why, and ships raw, where nothing loads it; a record whose
  importer this build lacks is not excluded and fails with `BUILD001`. A `MIG002` warning or a `REF007` info fails no
  cook, and the cooker adds no `MIG001` check of its own in M7: AssetTool's gate still refuses a writing cook of a
  project behind, as it refuses every writing verb ("The meta verbs"), so `FRT.bat assets cook` and `FRT.bat package`
  stop there while the gate is on; a cook that runs anyway (`--ci`, `-Assets:ReadOnly=1`, or the gate off) excludes
  the root's `.frtmat.yml` records as above.
- **`AssetRegistry.bin`** (design §5.10; format 2 since M7): a header with its XXH3 and a 15-entry section table, each section
  16-byte aligned with its own XXH3: `IDS`, `RECORDS`, `REMOVES`, `HARDDEPS`, `CLOSURE`, `ALIASES`, `PATHS`, `PRIMARY`,
  `BUNDLES`, `TYPES`, `TYPETABLES`, `ROWTABLES`, `NAMES`, `STRINGS`, `CHUNKS`. `CookId` is the BLAKE3-160 of `CHUNKS`.
  `REMOVES`, `CLOSURE`, `BUNDLES`, `TYPETABLES` and `ROWTABLES` are empty until M10/M12. `HARDDEPS` lists cooked targets
  only. `PATHS`: a path resolves in a package as in dev - each record's own path unless another file's path differs from
  it only in case, each `FormerPath` only where dev resolves it to that record, and `path#key` through the table's path
  and its row key. `ALIASES`: live aliases, the id ledger's entries when `Safety.IdLedger` is on, then each table's
  row-key aliases (a pinned or renamed row's derived id → its id). Debug names are always written. The mount checks
  every hash, the target, the `CookId` and every `TYPES` entry by name (`TypeVersion`, the cook `SchemaHash` and
  `DefaultsHash`; `LayoutHash` only for rows that load in place, none in M6), and refuses with `LOAD005`. Until M10's
  `ROWTABLES` a cooked `ResolveRow` or `path#key` answers the derived id of a key the table lacks, where dev answers
  nothing; for a renamed row's old key that is the row itself (its `$id` pin).
- **Raw records** (M7 decision 11; format 2). A package cannot turn an id back into a path for a kind the cook copies
  raw, so `RECORDS` also holds a raw record for every asset of a raw-copied kind (Texture, Model, Mesh, InputActionMap,
  InputAction, until their milestones) that a cooked asset's Header imports (its `SCookedImport` table: one generic
  rule, no type check): no chunk (`FirstChunk` ~0), its asset and reflected types, `Flags` bit 2 (`RecordFlagRaw`), its
  mount path in `NAMES` whatever the debug-names switch says (a sub-asset's as `file#label`), and its own `PATHS` entry
  (left out when the owner file's path is ambiguous); aliases are kept for raw records too. The writer and the mount
  refuse a raw record with a chunk or without its mount path, and a registry of format 1 is `LOAD005` naming `FRT.bat
  package`. `CCookedRegistry::FindRawMountPath` reads a raw record, and the cooked `IRawFilePaths`
  (`CreateCookedRawFilePaths`) resolves an alias, then the raw record - a sub-asset to its file where its label gives
  its SubId, a renamed one to the longest file part the package ships - then the package's mount table, which is how a
  cooked material's textures become the package's files. `dump cooked-registry` prints `raw <mount path>` and the
  record count's `(N raw)`; the cook prints its raw record count.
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
  copies the list C++ wrote; since M7 the materials'), `Config/`, `Engine/Config/Engine.ini`,
  `Engine/Content/Fonts/` without the fonts, which ship cooked (`OFL.txt`, `Roboto-LICENSE.txt` and `README.md`: the
  fonts' licenses), and the `.frtpackage` marker. Nothing of `Local/` is copied, and an `--output` inside
  `Local/Cooked` is refused. A packaged run mounts the cook (`[assets] stage: ... source=loose`), installs the package's
  mount table ("Materials (M7)") and reads the data assets, tables, materials and fonts from its chunks.

## The inspector (M6)

View > Inspector (`Editor/Source/InspectorPanel.h`; closed by default, docked beside the Renderer panel), a Data Browser
row (a data asset or a `.frt` table row) or the Asset problems panel's Go to opens it. It draws the value through
`ui::DrawReflectedObject` (`UI/ReflectedObjectWidgets.h`) over a document accessor (`Assets/Editing/DataDocument.h`).

- **Edits are commands** (`SAssetCommand { SAssetId Target; reflect::SReflectedEdit Edit; }`, `Assets/Meta/AssetCommands.h`:
  Set, Reset, AddKey, RemoveKey, MoveItem) applied at the next frame's start, with Undo and Redo per document (Ctrl+Z,
  Ctrl+Y). Save (Ctrl+S) writes the canonical bytes through the asset writer (check-out, atomic write, the operation
  journal) and never the meta; Revert reads the file again (also for a read-only document, so a refused check-out can be
  retried). A dot and a bold label mark a value the document holds; Reset deletes it so it inherits again; inherited
  values are greyed. An edit inside a whole value (a nested struct that is not `Instanceable`, a list, a keyed entry)
  writes that whole value, reduced to what differs from its C++ default.
- **Check-out.** The first edit checks the file out (on a worker); a refused check-out makes the document read-only and
  names who holds it. A save waits a frame while the meta lifecycle's writer is busy.
- **Read-only**: `-Assets:ReadOnly=1` and scripted runs except a smoke scratch copy, guests, `/Engine` in a project
  editor, a document a newer build wrote (`TYPE005`), a failed upgrade, a legacy material (below). CSV rows are
  read-only until M11.
- **On disk.** A clean open document whose file changes on disk is read again; a dirty one says so.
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
raw file's size, a material's bridge entry; a placeholder is named as one). "Dump loaded" writes `DumpLoaded` to the log.
The window holds no request or ref of the manager between frames, only its link. The Stats panel itself shows one line:
"Streaming: N slot(s), N ready, N failed; CpuData x of y MiB".

A material slot (`frt.Material`, M7 decision 27) shows the material bridge's entry: a copy of the decoded
`SMaterialData`'s fields, and a note with the live `SMaterial`'s `Version` and address, the leaves its present mask
decides by key path (`albedo.texture, roughness`) and where the other fields come from (the first caller's default, or
`SMaterial`'s). A material that is not resident says handles get the placeholder and still shows its entry; one the
façade registered that no Finalize filled says nothing is decoded yet. The view follows the live `Version` and the
installed bridge, so a late default's re-apply shows.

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
  back (Reloaded if they had published), and logs `LOAD001` once for a type gone after a module load; a held transient
  whose type is back stays Unbound silently and goes when released.
- **What reloads**: a type whose schema record is unchanged re-finalizes from the DDC with no build; a changed default
  rebuilds that type's assets; a renamed type keeps its slots through `FormerTypeNames`; dirty documents re-run their
  transient builds. The hosts log `[module] reload: resident <a> -> <b>, builds <n>, reads <m>`; verify requires
  `a == b` and no build for Blank's reload by automation.
- **Asset reload** (decision 37): a committed registry change to a resident slot's source or key loads it again through
  a hidden shadow slot at High, pinning its new closure, and swaps it in at `Pump` step 7 (`Reloaded`, `ContentVersion`
  + 1); a failed reload keeps the old payload with one `LOAD001`, a reload whose build fails while its last good output
  stays in service (decision 54) included: a first load takes that output, a reload lists no change. An asset whose
  type changed cannot swap: `LOAD001`, the old payload kept until released.
- **The exit order** (decision 6): `CAssetStage::UnloadGameModuleForExit` first - the build service quiesces, then the
  registry (the exit snapshot written while the game's types are bound), the stage's module set and, since M7, its
  Global set (the material façade's materials) are cleared, the leak report names what a game-module static still
  holds, and the module unloads through the barrier, so soft-cached game payloads never outlive their
  code - then the UI, input, the renderer (`AttachAssets(nullptr)` after its idle wait) and the window, and last
  `CAssetStage::ShutDown` (once, idempotent; it quiesces the build service and the registry if no exit barrier did):
  the stage's sets cleared, the leak report, the drains, every remaining slot unloaded (dependents first; in Release the
  only release of game payloads, as monolithic Release runs no barrier), the material bridge (M7; the one found
  installed at start-up put back), then the managers, the build counts' host lines (M7), the build service, the
  dispatcher, the chunk source and the backend, the registry and the owner locks. Since M7 `CEngine` detaches the
  material library (`Attach({})`, which writes a material-use recording) before the stage shuts down, beside the
  renderer's `AttachAssets(nullptr)`; every `TRefShared` it handed out stays valid. The next start analyzes nothing.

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
opens read-only until `FRT.bat assets migrate --all`, and its legacy materials render the caller's defaults until then;
the migration renames its materials to `.frt`, whose records are then analyzed once more.

Measured on Demo (`FRT.bat assets -Project=Templates/Demo scan --json`, Development, 9950X3D), with the snapshot a BASE
(pre-M7) scan wrote and the unchanged files keeping the stats it recorded, as a checkout from that build to M7 leaves
them: the first M7 scan analyzed 41 of 129 records (Demo's 35 materials, renamed to `.frt` by the migration, and its 6
glTF models), hashed 41 and re-evaluated none, in 19 ms; the second analyzed and hashed 0, in 5 ms. A BASE scan with no
state analyzes all 129, in 28 ms. Over the same snapshot in another checkout (every modification time differing) the
first M7 scan analyzed 125 records (every project record; `/Engine`'s had its own snapshot) and hashed 46, in 25 ms:
textures are analyzed without being hashed.

## Version control (M4, `Assets/Vcs/`)

FRT is not a version-control client: it never commits, syncs or reverts. `IVcsProvider` (`Assets/Vcs/VcsProvider.h`) is what
it needs from one: writes the VCS accepts, an asset and its meta kept together in every move and delete, and knowing when
the VCS is rewriting the tree. One instance per mount, from `MakeVcsProvider` (`[AssetsEditor] VcsProvider=Auto|None|Git`); `CVcsProviderSet`
(`Assets/Vcs/VcsProviderSet.h`) detects and owns one per mount, at once in a tool host or on a worker in a live one, and
the meta lifecycle's repairs (below) are their only writer. The editor that owns its project detects one per mount, `/Engine`
included, on a worker at start-up (`CEngine`); AssetTool's `status` and meta verbs create them for their own run (below).
A read-only editor, a guest, a scripted run (but the smoke test's scratch copy, its writer), the dev Launcher and every
other verb create none and spawn no git: a mount without a provider is `None` to them. A host rolling an unfinished
operation forward at start-up detects its providers on its own thread, and only once it holds that root's lock
(`SAssetOwnershipRequest::DetectProviders`): a refused second writer or a guest spawns no git for it.

| Call | `CNoneVcsProvider` | `CGitVcsProvider` |
|---|---|---|
| `Detect` | always | `git rev-parse` from the mount root, so worktrees, submodules and `.git` files resolve to their own git dir; a `.git` without `git` on `PATH`, or one git refuses (dubious ownership), gives `None` and one warning quoting git (or saying it timed out); the look for a `.git` behind that warning stops at `GIT_CEILING_DIRECTORIES` as git's own discovery does (Core-Test sets it to the temporary folder, so no repository above that is found from a scratch folder). A mount root that does not exist (a project without `Content/`) is in the repository of the nearest folder above it, and git runs from there until the root appears |
| `IsBusy` | never | stats only, what `git status` calls an operation in progress: `index.lock`, `HEAD.lock`, `MERGE_HEAD`, `CHERRY_PICK_HEAD`, `REVERT_HEAD`, `rebase-merge/`, `rebase-apply/`, `sequencer/todo` in that git dir. Not `REBASE_HEAD` alone, which git can leave behind after a rebase ended |
| `IsRewritingTree` | never | `index.lock` or `HEAD.lock` only, so an open merge holds repairs but never hot reload. Not an `index.lock` with a `COMMIT_EDITMSG` no older than it: `git commit -a` or `git commit <paths>` waiting for its message, which writes no working file (`IsBusy` still counts it, so repairs wait for the commit). A lock held 30 s without a break logs one warning naming the file (and saying when it is a commit waiting for its message); it is never deleted |
| `CheckOut` | a read-only file fails with `ReadOnly`, naming it; the attribute is never cleared | the same |
| `Add` | nothing | nothing: new files are left for the user to stage |
| `Move` | `platform::MoveFileNoReplace`, and one warning on a case-only rename | the same, with `git mv` for a case-only rename of a tracked file, which `core.ignorecase=true` would hide (a file below a submodule's gitlink by that submodule's git); refused over `index.lock` it returns `Busy` |
| `Delete` | `platform::MoveToTrash` | the same |
| `GetCommittedFacts` | all false | `git ls-tree -r -z --full-name HEAD`; an unborn HEAD (`FRT.bat new` commits nothing) means nothing is committed |
| `StatusOf` | all `Untracked` | `git --no-optional-locks status --porcelain=v2 -z --no-renames --untracked-files=all --ignored --ignore-submodules=none -- .`; an ignored file is `Untracked`. A file below a gitlink of the index (a submodule, clean or not, whatever its `ignore` setting) is asked of that submodule's own git |
| `GetStaged` | empty | `git diff --cached --name-only -z --no-renames --relative` |

A `Move` batch moves as one: what would be refused anyway refuses before anything moves, and what moved moves back if a later
file fails. Git commands list the mount once and look the batch up, so a command line never grows with a batch. Each runs
through `platform::RunToolProcess`, blocking, on a worker; only `IsBusy` and `IsRewritingTree` run on the owner thread. The
design's long-lived `SpawnToolProcess` and `IToolPipe` wait for their first client, the Blender bridge (M9c).

**The pre-commit hook** (`Tools/GitHooks/pre-commit`, bash under Git for Windows) is opt-in per clone: `FRT.bat setup --hooks`
sets `core.hooksPath` (relative for an engine inside the clone, absolute for a shared one), `--hooks=off` clears it, `FRT.bat
new` only prints the hint, and `git commit --no-verify` skips it once. A `core.hooksPath` that is not FRT's (husky, a team's
folder) is never replaced or cleared: setup refuses and names it, since git runs the hooks of one folder only. That folder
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
5. `FRT.bat check-builders`, in an engine checkout, when a staged path is under `Core/Source` (`BUILD003`): a builder's
   sources lie wherever its code is (the shader builder's are in `Core/Source/Graphics`), and the check is one process;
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
   submodule is not in its parent's commit, which records at most the gitlink, and that submodule's own hook checks it.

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
  engine-owner mode through a writer of the engine root; or `/Engine` for an engine owner) plans each repair into one op, and every re-GUID of one result into a single op (`PlanRepairOp`: the
  losers' `SubAssets` `$asset`s rewritten through the batch's map, their `Aliases`, `FormerPaths` and `FormerNames` left to
  the winner, which keeps the GUID they redirect to; random GUIDs minted for the stand-ins
  when `Safety.DerivedAutoGuids` is off; a restore writes the verified `METAS` bytes as they were; a relink and a case
  fix are moves). The ops of one result run in one worker job through a `CAssetWriter` on the owner root, after
  `IsBusy` is asked once more and their expected writes are registered with the watcher (`ExpectWrite`); the touched
  folders are then rescanned. It is level-triggered: the rescan of a repair's own write proposes nothing. Each write
  carries what its planner read (nothing, for a create; the bytes, for a rewrite), and the writer checks it right before
  writing, on the first run and in a roll-forward alike: a meta that a sync delivered or a person edited after the plan
  is never written over. A whole op whose file changed is then given back unwritten, a step that changed during a run
  or before a roll-forward is skipped with a warning and never added to the VCS, and a create cannot replace a meta
  that lands at the last moment. No write makes a folder, and a meta whose source is gone is not created (an orphan meta is still rewritten). An op left
  half done, or planned before the writer finished an earlier one, is planned again by the next run rather than run
  over what the roll-forward wrote; none of these is a refusal. A meta beside
  a file the rules exclude is no asset's, so it takes part in no duplicate group.
  `SAssetRegistryCounters::RepairsApplied` and `RepairsRefused` count them.
- **Holding for the VCS** (`[AssetsEditor] WaitForVcs`, default on): no automatic repair while the provider of a mount
  the process repairs `IsBusy`, and for `VcsSettleMs` after (another mount's VCS, a read-only `/Engine`'s checkout, holds
  nothing); `IsBusy` is polled every 100 ms only while something waits on that hold. Whatever the switch,
  nothing automatic is written while the watcher holds events back (a burst, an overflow's rescan): the registry looks
  quiet then, but its tree is not the final one. A person's fix is a command, held by neither. A live host that
  detects its providers on a worker sets `bProvidersPending` and holds everything until the last `SetProvider`. The
  watcher's own hold (`SetVcsBusyQuery`) is the narrower `IsRewritingTree` of every mount, so an open merge holds repairs
  but never hot reload; with `WaitForVcs=0` it is left unset.
- **What it remembers.** A repair the VCS refused stays a proposal with `VCS002` and is not tried again until an event on
  its path or an explicit fix, so a read-only file cannot spin. Every repair of a refused op shows its own `VCS002` (the
  losers of a dedupe set alike), and they are retried together: an event on any one of them, or the fix-it of any one,
  proposes the whole set again. A meta created beside a source `StatusOf` calls tracked,
  when the meta itself is untracked, is `VCS003` ("generated locally: commit it", with the provider's add command), asked
  in one `StatusOf` per provider for all the metas of a round; adding or committing it changes no file here, so the kept
  pairs are asked again after 30 s, then twice as long each time (up to 16 min), until the VCS tracks them alike or the
  source goes. A refusal ends with an event on its path or on a folder above it (a removal). A meta whose bytes hold CRLF is `VCS001`, checked once over every `METAS` copy and then
  on each meta touched.
- **For verbs and the panel.** `RunNow(SRepairOptions)` runs without delays and blocks until it has applied (the
  options' `Kinds`, `Paths` and `bDryRun`; the run's mounts by default), rescanning after each round. A repair of a kind
  the run leaves out is reported as one this process cannot make, with its fix-it, never dropped. `GetFixIts`
  gives the fix-its of a problem (the last run's, and the refused repair of a `VCS002`), `ApplyFix` applies one (a re-GUID
  together with the other losers of its batch), blocking in a tool host and queued in a live one. "Keep A, alias B" reads
  the meta again first and rewrites it only while it is still the broken meta it was offered for.
- **Start-up.** The registry's `Start` rolls an operation the owner root's `OpJournal.log` holds unfinished forward
  before anything is scanned. `TakeOwnership(Root, Mounts, Providers)` is the hosts' form of it, which `CEngine` and
  AssetTool use through `ClaimAssetOwnership`: the `Owner.lock`, then the roll-forward, through providers detected then
  only when `HasUnfinishedOperation` says one waits; a process that does not get the lock rolls nothing forward and
  reports the unfinished operation. The editor's writer then detects its providers on a worker (`bProvidersPending`),
  and the Stats panel shows each mount's provider and `RepairsApplied` / `RepairsRefused`.

Known exception until M10: the create-on-load writes of `CInputActionLibrary` do not go through the provider
(`CMaterialLibrary`'s went with M7: nothing at run time writes a material file). The file it creates is an ordinary new
file to the lifecycle, which gives it a meta on the owner like any other.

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
- **`RunValidation`** is the one list `validate` prints and the Asset problems panel shows: every problem the
  registry holds in scope (Scan, Rules, Unclaimed, Analyze, Registry, and the Lifecycle's as the verb's report-only or
  repairing run committed them), plus the rules only it runs: `META005`; `META007`; a meta's unknown keys, a newer
  `FormatVersion`, settings its effective importer has no field for or no value of, and an `Importer:` pin this build
  does not know (warnings with no code, which `ResolveFile` ignores: the rules' value stands); `VCS001` for rule files and
  text sources (`--quick` reads none but the paths asked for); `VCS003` over every pair, one `StatusOf` per provider (its
  `File` the half the VCS does not track);
  `MIG001` per repository root, and since M7 `MIG002` per `.frtmat.yml` asset of a root whose file records
  `documents.material`, since M8 per texture field of a material document whose texture is built in another space
  than its slot's, in a root whose file records `texture-colorspaces`. The rule files' `Validation:` severities apply to these too. `--ci` is clean with no error and no
  warning, so the code-0 warnings of a meta fail it as well; infos pass (`REF007`, which since M7 only a project behind
  has).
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
  outside every mount, so it is written after the op with `WriteFileAtomic`, after the provider's `CheckOut` of an
  existing file. Its format, through the canonical emitter, with no date, user or engine version so it merges as text:

  ```yaml
  FormatVersion: 1
  Applied:
    - documents.material
    - material-refs
    - metas
  ```

  (the engine's and both templates' file since M7). `validate` reports a root whose file lacks a required step as
  `MIG001`, and so do the hosts' gate below.
- **The step table** (M7; `Migrations.h`, Core's `PlanMigrations` and `RunMigrations` in `MetaVerbs.h`; decision 19).
  `migrate` runs the table's steps, each a function: `metas` (M4), `material-refs` and `documents` (M7),
  `texture-colorspaces` (M8), `model-materials` (M9a). A step that migrates per kind is recorded by its parts,
  `documents.material` (M7) and `documents.input` (M10), each on its own, so a part left for a person holds no other
  back; a part counts only while its step is available. The gate and `validate`'s `MIG001` ask for each available
  step's name, or for its available parts' names; a recorded step this engine marks unavailable is kept and is not
  behind. A step is recorded once it is complete (nothing refused, no error; its problems alone decide nothing), never by
  a dry run, and a step left incomplete does not stop the next one. A dry run previews no step after one that would
  write files, since each would run over what that step writes. `--all` runs the pending steps in order and names the
  ones the root records already; a named step runs whatever the root records (`migrate material-refs`, then `migrate
  documents`, also migrate a stray that `MIG002` names; `documents` alone takes one whose legacy header says
  `version: 4`). `--material-uses=<file>[,<file>...]` names the material-use recordings ("Materials (M7)") that the
  material steps compare over. `resave --references` is gone: `migrate material-refs` converts legacy material
  references. The material steps are dev builds' (`Assets/Meta/MigrateMaterials.h`); Release has no AssetTool.
- **`migrate material-refs`** (M7 decision 17). Every `.frtmat.yml` below v4 is read twice, by `LegacyMaterialReader`
  (the legacy runtime's read, over FRT's YAML parser since M7, yaml-cpp's null spellings and boolean words kept) and by
  the conversion with the registry's path index as resolver, read as the builder and the bridge read a document. The two
  reads are compared with `DiffMaterialFields` over `SMaterial{}` and every default the `--material-uses` recordings
  record for the material's GUID (without the option, over `SMaterial{}` alone, which the output says); texture fields
  are compared as the files they open. Any difference aborts the root with nothing written. A file with comments, one
  whose texture path resolves to no asset with a meta, one that one of the two reads fails on (a value frt.Material's
  typed read does not take, such as a quoted number or a boolean word other than `true` or `false`; the field is named),
  and, without recordings, one with a partial colour are refused and printed for a person, and the others are
  converted. Completed colours and a dropped `blend.enable: true` are listed. The file becomes `version: 4`, `name:
  <name>`, then the canonical frt.Material document (its `$type` and `$version` included), so `migrate documents` only
  drops the header; until then such a file is `MIG001` for `documents.material`.
- **`migrate documents`** (part `documents.material`; decision 18). Each v4-header `.frtmat.yml` and its meta become
  `X.frt` and `X.frt.meta` in one journalled `Move`: the GUID stays and the old path joins `FormerPaths`. The canonical
  `.frt` is written where the `Move` puts it, after the two reads of each file compared as above. The path hints of
  `$asset` references to a renamed material in the root's `.frt` documents are refreshed (other hints are M11's
  `fix-hints`'); a referrer whose rewrite would pass the operation journal's 16 MiB step keeps its old hints, with a
  warning (the GUIDs still resolve). It refuses a file below v4, one with comments, one a read fails on, one whose `.frt`
  exists (naming both paths), and a material whose `.frt` would pass the 16 MiB step; it lists a `name:` that is not the
  file's stem. A `Move` the VCS refuses is `VCS002` and writes nothing. Both material steps write through one operation
  per root and print each file they migrated (`converted`, `renamed`, `refreshed`) only once the root's operation is
  written, or the plan with `--dry-run` (`would convert`, `would rename`, `would refresh`); an aborted root or a refused
  operation prints none, and a second run changes nothing. M7's content migrations converted the templates' 38
  materials this way (Blank 3, Demo 35), each step's content in a commit of its own before the commit that made the step
  available.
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
  space). It refuses the root, writing nothing, while `Schemas/Migrations.yml` does not record `material-refs`, while a
  `REF007` remains, and while the root holds a glTF model and no `--material-uses` (the textures its imported materials
  use are seen only through recorded defaults: record with `-Assets:RecordMaterialUses=<file>`, then pass
  `--material-uses`). It refuses a used texture without a meta (`META001` first), with a broken or newer meta, or whose
  meta sets a colour space per target. Before anything is written each use's claim is checked against the planned metas
  (resolved as the rules engine will) and the planned documents (their emitted bytes read back): any mismatch aborts the
  root. Metas and documents are written as one journalled operation of the root (one `CheckOut` of every file), printed
  as `wrote` (`would write` with `--dry-run`, which writes nothing), with a summary of the textures used, written and
  already right; a second run changes nothing. Expected on Demo with its golden recordings: about 45 metas (`Normal` and
  `Linear`), no variant and no document; on the engine and Blank, no file.
- **The `MIG001` gate** (design §14.8; `FindMigrationGap`, `IsMigrationGateOn` in `Migrations.h`). A root behind the
  engine (its file missing, malformed, or without a step this engine has) is written by nothing but its migration.
  `CEngine::StartUp` opens a project behind read-only, as `[Assets] ReadOnly=1` does (no lock, no registry file, no
  meta; since M7 nothing at run time writes a material file either, the input library's create-on-load writes aside
  until M10), says so in an asset writer's window title, logs `MIG001`, and keeps engine-owner mode out of an engine
  behind. Only the interactive editor asks, in a blocking
  dialog: Yes opens the project manager with Migrate and Open (`FRT.bat assets migrate --all`, then the editor), No
  opens the project read-only; a scripted run, a headless host and the launcher only log. The project manager marks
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
the asset registry (and through it, since M6, the streamable manager's asset reloads, which since M7 reload materials),
input actions and maps, shader programs and the editor's input files. Release builds watch nothing.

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
| Bursts | more than 256 events without a pause hold everything until `[AssetsEditor] VcsSettleMs` (1500) of quiet, then one batch; `SetVcsBusyQuery` is the seam for M4's VCS provider |
| Overflow, lost root | one `Rescan` of the root: compare what you hold with the disk, reload only what differs |
| Writers | a file a writer still holds waits (back-off up to 2 s, a warning after 10 s) |
| Self-writes | `ExpectWrite(path, hash, size, deadline)`: an echo with exactly those bytes is not told |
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
| `CInputActionLibrary` | the directories of the actions and maps it loaded | reads them again inside `Pump`, before the frame's maps are evaluated |
| `CPipelineLibrary` | the shader root, and the directory of any file a build read outside it | marks every program that read the file; `RebuildChangedPrograms` (the renderer) builds them again |
| `CEditorInput` | `Editor/Config/EditorInput.ini` and `Local/Editor/EditorInput.ini` | both read again on the next frame |

A removed file keeps what was loaded. The game module's DLL keeps its own exclusive-open "linker done" probe.
`CMaterialLibrary` and `CInputActionLibrary` are passed to game modules and changed layout, so the game module ABI was 7.
Since M7 the material library subscribes to nothing: its watcher, `SetFileWatcher` and the renderer's per-frame
`ReloadModifiedMaterials` are gone, and a material's file reaches it through the registry (`Pump`'s asset reload,
"Materials (M7)"), with no game-facing layout change (ABI 9).

### Scripted runs

Automation runs (an `[Automation]` key that makes a run scripted) and the editor's smoke tests are scripted:
`CEngine::StartUp` forces `[Assets] Watch=0` (nothing reloads behind a capture's back) and `[Assets] ReadOnly=1`
(the asset system writes nothing: no writer lock, so no registry file and no meta; its lifecycle only reports)
(`CAutomation::IsScriptedRun`, `ApplyScriptedRunRules`). The one exception is `-Editor:SmokeTestEdits=1` on a project
outside the engine checkout, which is that copy's writer. A
smoke step that needs the watcher turns it on for its own directories only (the input overrides' `Local/SmokeTest`; the
scratch copy and its shader copy) and flushes it after writing, so its result never depends on timing and nothing of the
checkout it runs in reloads behind its back. With `-Editor:SmokeTestEdits=1` the smoke test also edits files - a
material, which must reload (since M7 through the pipeline, polled every frame until its `Version` rises:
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
| `status` | problems by code, severity and source; each mount's VCS provider (detected, so git runs once per mount) and its files waiting for a meta (`PendingMeta`); unclaimed files by folder and extension; the scan state; the DDC's size; since M6 a "builds" section, the build steps `BuildState` holds as failed or crashed (decision 54), each an error with its diagnostics. Exit 1 on an error-severity problem |
| `query "<text>" [--columns=a,b] [--limit=<n>] [--rows]` | the records a query matches (default columns `$Name,$Type,$Path,$Size,$Problems`; several arguments are one text; a term with one dash is text, so `query -label:Debug` and `query "-label:Debug type:Model"` work, and after `--` every argument is; `--rows` matches the rows of data tables instead, as the text's `rows` does (`query "table:Ammo Damage>10" --rows`), with default columns `$Name` (the row's key), `$Path` (`<table>#<key>`) and every tag key of the rows' types that is not Hidden, in column order, enums by name and numbers with their units, as the Data Browser shows them) |
| `refs <asset>` | the edges an asset declares, with flags and field paths (`<asset>`: a mount path, `#label` for a sub-asset, or a unique name, resolved as `dep:` resolves it) |
| `referencers <asset> [--transitive]` | the edges that reach an asset; with `--transitive` every record that reaches it (`ref:~X`) |
| `explain <file>` | a file's importer, class, settings, cook rule, chunk and labels (the meta's marked authored), each with the rule file and line or the meta that set it (`Content/Art/Assets.yml:4 (rule 2)`, `Content/Art/Rock.png.meta:5`), the rule files consulted, notes, its meta (file, state, GUID), and the aliases and former paths that resolve to its record; `<file>` is a mount path or a disk path (absolute or relative to the working directory) |
| `list-rules` | every rule file of the mounts with its normalised entries; with `--json` exactly Rules.cache's lines (it writes no Rules.cache: an M3 deviation, only the lock holder writes it) |
| `dump registry [--text\|--json] [--mount=<name>,...]` | the deterministic registry dump (design §5.3; the golden files), of every mount or the ones named |
| `dump asset <asset> [--target=<T>]`, `dump chunk <file>`, `dump cooked-registry <file>` | (M6) an asset built through the build service, each chunk read back from the DDC and checked against its raw hash, with its §11.3 container (versions, type id, imports, bulk values) and, for a data asset, its payload read back through the reflected cooked reader and written as its document (since M7 a material's as `present mask <hex>: <the decided leaves' key paths>` and then its stream read back with `ReadCookedTree` and written as its document, its texture references by GUID); a loose cook's chunk file (`Content/Chunks/<aa>/<id>.chunk`), each chunk checked against the `CHUNKS` entry of the cooked registry beside it; a cooked registry's deterministic dump (header, sections with their hashes, types, records with their chunks and hard dependencies - since M7 a raw record as `raw <mount path>`, and the record count with `(N raw)` -, aliases, paths, primary names) and whether this executable would mount it (`LOAD005` otherwise). Exit 1 when a chunk does not match its hash or the file is no cooked registry |
| `validate [paths] [--staged] [--quick] [--fix] [--ci]` | design §13.4 over the run's own mounts (below): the registry's problems, the lifecycle's, and the rules only it runs. `--staged`: the files the VCS has staged (Git), a mount under `None` whole; `--quick`: the lifecycle hashes nothing (no new file is paired or given a meta by content) and no text source is read but the paths asked for; the scan still analyzes, and so hashes, new and changed files; `--fix`: `fix` first. Since M5 also the documents' and tables' problems (`TYPE001`-`005`, `DATA001`-`009`, `ROW001`, `REF002`-`004`, `REF009`, `NAME001`), `META010` (a root whose mounts have `Safety.IdLedger` on and whose `Schemas/Ids.lock.yml` lacks a live redirect), a table meta's `SubAssets.Renamed` written without `row:` (a warning), and the project's schema lock against the game module's types (`TYPE002`; in a whole-project run, or with `--staged` when the lock itself is staged). Without the game module (not built, or it does not load) a document or table whose type is not registered is not reported: one `TYPE001` info on `/Project` says how many were not checked and that the lock was not either, so a fresh clone passes `--ci`. Exit 1 on an error, with `--ci` also on a warning (infos pass) |
| `fix [paths]` | `validate --fix` under another name: the safe repairs (create a missing meta, restore a verified copy, fix a meta's case, re-GUID duplicates while `Safety.AutoResolveDuplicates` is on; a `.frt` copy's `$asset` references to the other copies of its batch follow their new GUIDs, in the same op), then (M5) the row pin of each `REF002` that names the row which took the lost id's place (`$id` written into that row of the `.frt` table: the problems panel's Apply), and the id ledger of each root whose mounts have `Safety.IdLedger` on gets the redirects it lacks; then what remains. Never a relink, "keep A, alias B" or a canonical rewrite |
| `new-meta <file...>` | a meta now for each file named, with the GUID automatic creation derives (not gated by `Safety.AutoRepairMetas`); a file that has a meta, or takes none, is an error, and then nothing is written. Exit 1 then |
| `migrate <step>\|--all [--dry-run] [--material-uses=<file>[,<file>...]]` | content migrations (design §14.8) through the step table (`Migrations.h`; M7 decisions 17-19): `metas`, `material-refs`, `documents`, `texture-colorspaces`, `model-materials`, in that order, each a function; a step this engine cannot run yet is refused naming the milestone that brings it (exit 2). A step records itself in the root's `Schemas/Migrations.yml` once it is complete (nothing refused, no error); `documents` records each of its available parts instead (`documents.material` from M7, `documents.input` from M10). A named step runs whatever the root records; `--all` runs every pending step (one whose names the file lacks) in order and names the ones it records already. `metas`: a meta for every included file that has none, with reproducible GUIDs; recorded once no file is left without one (exit 1 until then). `texture-colorspaces` (M8; available from C8's commit): each used texture's colour space written into its meta (`Settings.ColorSpace`, and `Settings.Variants` for a texture used in two or more spaces, whose documents' fields then claim `sub: "variant:<Space>"`), from the material documents' texture fields and, with `--material-uses`, the recorded default-string uses; refused while the root does not record `material-refs`, while a `REF007` remains, and in a root with a glTF model but no `--material-uses`. `--material-uses` names the material-use recordings (§14.1; comma-separated, each relative to the working directory unless absolute) that the material steps compare over and from which `texture-colorspaces` takes the default-string uses; an empty list or a missing file is a usage error. `--dry-run` writes nothing, neither content nor the registry's own `Local/Assets` files: it is read-only by request, as `--ci` is, so it takes no lock and runs beside an open editor. Its preview is the run's: a file or meta with the read-only attribute, which the run leaves without a meta, is listed as refused. A dry run previews each step over the tree as it is, so once one step would write files the steps after it are not previewed (`not previewed`: each waits for that step, whose run they would build on, and counts neither way); run that step, then preview again. A root whose `Schemas/Migrations.yml` cannot be read (malformed, or a newer engine's) runs no step (exit 1). Exit 0 when every step that ran is complete, 1 when one left a file for a person or failed (its problems alone decide neither its record nor the exit code), 2 for a usage error, 3 for an internal error |
| `resave --metas` | every meta that parses and is not canonical (`META005`), rewritten as the emitter writes it, as its own commit; a broken meta is left alone, and so is one a newer engine wrote (a `FormatVersion` past this build's). There is no `--references`: `migrate material-refs` converts legacy material references (M7 decision 17) |
| `resave --type=<T>\|--redirected [--drop-unknown=Type.Field]` | the `.frt` documents of a reflected type (a data asset of `T`, a table whose `$rowType` is `T`, every table for `frt.DataTable`; the name or a former name in any case, or a unique short name: decision 28), or those `is:redirected` lists, brought to their type's current version and names (upgraders, `FormerTypeNames`, `FormerNames`) and written through the one document writer (canonical bytes; references kept as read), only where those bytes differ, through the VCS and the op journal, as their own commit: a second run writes nothing. `--drop-unknown` (comma-separated) removes a key that is no field of `Type` any more from every object of that type; it never takes a `$`-key (`$id`, `$note`). Only assets are read: a `.frt` the rules exclude is never written. A document a newer build wrote (`TYPE005`) and one the importer reports as `TYPE001` (its type or row type not registered, e.g. without the game module; no `$type` or `$rowType`; a type that is no document type, such as a row type written as `$type`) are left as they are and listed; a rewrite past the op journal's 16 MiB per step is refused alone (exit 1) and the others are written; a CSV table `is:redirected` lists is a person's edit |
| `types [--markdown]` | every named reflected type (structs, enums, flag enums, custom value types: Core's, and the game module's when it loads) with its kind, role, version, module, base, former names, fields (type, flags, former names), enum entries and computed tags, then the asset types; `--markdown` writes the same as a Markdown reference. Without the module it lists Core's types and says so on stderr. No writer lock |
| `schemas [--check]` | the one JSON Schema of `.frt` documents (design §6.8): with `--engine` Core's types into the committed `Schemas/frt.schema.json` (through the VCS provider: `CheckOut`, then an atomic write); for a project Core's and the game module's types into `Local/Schemas/frt.schema.json` (Core's only, with a warning, when the module is not built or does not load). Written only when its bytes change. `--check` writes nothing and exits 1 when the file is missing or differs from what the code gives (CRLF in the working copy is no difference); for a project without its module it says what it did not check and exits 0. Needs a build with editor data (not Release); no writer lock; with `--ci` (a read-only run) a write is a usage error (exit 2), `--check` is allowed |
| `schema-lock [--update]` | the module's schema lock (design §6.6): with `--engine` `Schemas/Core.types.lock.yml`, for a project `Schemas/<Module>.types.lock.yml`. Without `--update` it checks the committed lock against the code and exits 1 on `TYPE002` (a missing lock of a module with types included); a lock that holds but does not list types or fields added since says so and passes. `--update` writes the code's lock through the VCS provider (and removes it, through the provider, for a module with no named types), noting each `TYPE002` it writes over; it refuses (exit 1), writing nothing, without the game module, when the type registry refused one of the module's types (at registration or at finalize), or while the code itself breaks a lock rule (a former type name that a live type has, or that two types share: `TYPE002`, which no lock fixes); with `--ci` (a read-only run) it is a usage error (exit 2). A project's check without its module says so and exits 0. No writer lock |
| `build [--target=<T>] [--determinism-check] [--retry] [query]` | the outputs of the assets a query matches (the search syntax of `query`; every record without one) built into the derived-data cache through the build service every host shares (M6), for this build's target or the one named (`Win64-D3D12`, `Win64-Headless`); a record whose importer names no build (a texture until M8, a table's row, a `.frtmat.yml` since M7) is skipped. Prints each failure (a step that failed again while its last good output stays in service too), then the counts: built (builder runs), hit (DDC and `BuildState` hits), failed, skipped. `--retry` clears crashed and failed steps first; `--determinism-check` builds each step twice with the DDC bypassed and compares the bytes, a difference being `BUILD002`, and writes nothing; `-Ddc:Verify=<percent>` rebuilds that share of the DDC hits and compares them (`BUILD002`). Appends `Local/Assets/BuildState.log` and `BuildJournal.log` only under the writer lock; `--ci` and a guest keep them in memory. Exit 1 on a failed step or `BUILD002`, 2 on an unknown target or a query that does not parse |
| `cook [--target=<T>] [--loose] [--development-content] [--keep-going] [--verify]` | (M6, cook v0, design §11) the data assets, tables, materials (M7) and raw files (fonts) of the run's mounts, cooked for each target named (a target, or a platform: `Win64` is every target of it; default this build's own) into `Local/Cooked/<Target>/`: `Content/Chunks/<aa>/<AssetId64>.chunk` (one file per asset, the Header chunk first and each bulk chunk at a 4 KiB boundary, the DDC's stored bytes unchanged), `Content/AssetRegistry.bin` (the cooked registry, with its `CHUNKS` section; since M7 format 2, with a raw record for each raw-copied asset a cooked asset imports), `Metadata/CookReport.json` (per asset its sizes and first instigator; raw references; totals; no time, no absolute path) and `Metadata/CookedSources.txt` (the converted sources' mount paths, for the packager). Everything is written into `<Target>.tmp` and moved into place only when the whole cook succeeds. The cook set is every included asset of those kinds minus `Cook: Never`, `EditorOnly` and, without `--development-content`, `DevelopmentOnly` (the target's `Targets:` blocks and the meta applied) and target-excluded ones; a reference that reaches anything but a cooked, target-excluded or raw-copied asset (textures, models, meshes and input still ship raw) is `COOK001` with its instigator chain, an id or path-hash collision `COOK002`, and a cooked asset's error (its record's problems, a validator's `DATA010`) or failed build (`BUILD001`, with the step's failure text, the scheduler's failures included) fails the cook; a record whose importer names no build (a leftover `.frtmat.yml`) is excluded, with the reason. Prints the raw record count. `--keep-going` lists every failure instead of the first; `--verify` cooks twice into `Local/Cooked/<Target>.verify/`, each from an empty DDC of its own, and compares the bytes (kept when they differ; an earlier verify's directory is deleted first). `--loose` is M6's only layout (the `.frtpak` container is M12's). Builds append `BuildState` only under the writer lock. Exit 1 on a failed cook or a `--verify` difference, 2 on an unknown target, 3 when an earlier verify's directory cannot be deleted |
| `why <asset>` | (M6) what the last builds and cooks know of an asset: each `BuildState` step (status, key, inputs, diagnostics), then per target its first instigator chain and rule source in the last cook (`CookReport.json`), or why that cook left it out (excluded, copied raw) |
| `size [--target=<T>] [--top=N]`, `size --ddc` | (M6) each cook's size from its `CookReport.json`: assets, raw, stored and chunk-file bytes, totals per asset type and per chunk (textures among them from M8: raw, their RGBA8 mip chains; stored, after zstd), the N largest assets (default 20). `--ddc` (M8, design §11.7's DDC half) prints instead, per asset type, the derived-data-cache values the mount's `BuildState` points at - every step's latest record, a failed step's last good values included, whichever target built it - each value once by its raw hash (count, stored and raw bytes), then their total; it takes no `--target` or `--top` (exit 2), and with no `BuildState.log` yet it says so and exits 0 |

The registry verbs need a project or `--engine`. Each builds its own registry (snapshots read, an incremental scan,
deltas committed strictly in sequence order, the lifecycle run once, reporting, unless the verb runs its own) and
writes nothing unless it is `scan` holding the lock, or a meta verb (below). A query that does
not parse or compile, and an `<asset>` that names no record or several, exit with 2 and the positioned message. Their
`--json` lines (stable fields):

| Verb | Lines and fields |
|---|---|
| `scan` | one: `verb`, `mounts`, `owner` (`Project`/`Engine`), `writer`, `files`, `records`, `subEntries`, `folders`, `analyzed`, `hashed`, `reEvaluated`, `scanned`, `committed`, `loadMs`, `totalMs`, `errors`, `warnings`, `infos` (`errors` counts `MIG001`), `snapshot` (the file written, else ""), `migration` (while the `MIG001` gate is on and the root is behind the engine: its message, else "") |
| `status` | `{"kind":"scan"}` (`mounts`, `state`, `files`, `records`, `subEntries`, `folders`, `totalMs`, `analyzed`, `hashed`), one `{"kind":"mount"}` per mount (`mount`, `provider`: `Git` or `None`, `pendingMetas`), one `{"kind":"problems"}` per (`code`, `severity`, `source`) with `count` (a root behind the engine while the `MIG001` gate is on: `MIG001`, `error`, `Lifecycle`, 1), one `{"kind":"unclaimed"}` per (`folder`, `extension`) with `count`, `{"kind":"ddc"}` (`ddc`, `exists`, `error`, `contentBytes`, `totalBytes`, `files`), one `{"kind":"build"}` per failed or crashed step (`status`: `Failed` or `Crashed`, `step`, `asset`, `builder`, `label`, `target`, `diagnostics`), `{"kind":"summary"}` (`errors`, `warnings`, `infos`) |
| `build` | one `{"kind":"build"}` per asset whose step failed (`asset`, `result`: `failed`, or `failed-kept-last-good` when its last good output stays in service, `message`), then `{"kind":"summary"}` (`target`, `assets`, `built`, `hit`, `ddcHits`, `stateHits`, `failed`, `skipped`, `checked` and `differed` of `--determinism-check`, `verifyMismatches` of `-Ddc:Verify`, `writer`) |
| `cook` | one `{"kind":"problem"}` per failure (as `validate`'s; a failed build has `"code":""` in M6 and `"code":"BUILD001"` since M7), then per target `{"kind":"cook"}` (`target`, `succeeded`, `output`, `assets`, `problems`, `chunkFileBytes`, `registryBytes`, `cookId`, `built`, `hit`, `ddcHits`, `stateHits`, `retried`, `raw`, `rawRecords` (M7), `excluded`, `milliseconds`); `--verify`: one `{"kind":"difference"}` per difference (`target`, `message`) and per target `{"kind":"verify"}` (`target`, `files`, `differences`, `cookId`, `milliseconds`) |
| `why` | one `{"kind":"step"}` per `BuildState` step of the asset (`asset`, `builder`, `label`, `target`, `status`, `key`, `inputs`, `diagnostics`), one `{"kind":"cook"}` per target (`asset`, `target`, `state`, `chain`) |
| `size` | per cook `{"kind":"cook"}` (`target`, `assets`, `rawBytes`, `storedBytes`, `fileBytes`, `cookId`), one `{"kind":"type"}` per asset type and one `{"kind":"chunk"}` per chunk (`target`, `assetType` or `chunk`, `assets`, `rawBytes`, `storedBytes`), one `{"kind":"asset"}` per largest asset (`target`, `path`, `assetType`, `storedBytes`, `rawBytes`); `--ddc`: `{"kind":"ddc"}` (`buildState`, `steps`, `values`, `storedBytes`, `rawBytes`: the total, each value once) and one `{"kind":"ddcType"}` per asset type (`assetType`, `values`, `storedBytes`, `rawBytes`; `(no record)` for steps of assets the registry no longer has) |
| `dump asset`, `dump chunk`, `dump cooked-registry` | `asset`: one `{"kind":"chunk"}` per chunk (`index`, `codec`, `offset`, `storedBytes`, `rawBytes`, `rawHash`, `decoded`, `hashMatches`) and, for a reflected payload, `{"kind":"payload"}` (`type`, `document`; a material's also `presentMask`, 16 hex, and `decided`, its leaves' key paths); `cooked-registry`: `{"kind":"cooked-registry"}` (`target`, `cookId`, `records`, `types`, `chunks`, `bytes`, `mountsHere`, `refusal`) and one `{"kind":"record"}` per record (`id`, `guid`, `assetType`, `type`, `name`, `chunks`, `raw`: true for a raw record, whose `name` is its mount path) |
| `query` | one per record: a field per column (`$Size` -> `size`, `$ImportStatus` -> `importStatus`, a tag key as named; counts as numbers, `$Labels` and multi-value tags as arrays), then `{"matched","shown"}` |
| `refs`, `referencers` | one per edge: `from`, `target` (as written), `resolved` (the record reached, else ""), `flags` (array), `field`, `state` (`Resolved`, `Unresolved`, `Ambiguous`, `Companion`); `referencers --transitive`: one per record, `path`, `type` |
| `explain` | one: `path`, `excluded`, `excludedBy`, `importer`, `class`, `quiet`, `cook`, `chunk`, each source as `{"file","line","rule"}` (`importerSource`, `cookSource`, `chunkSource`), `labels` (with `source` and `authored`) and `settings` (with `source`), `settingsTable`, `typeIncluded`, `chain`, `notes`, `record`, `recordType`, `meta` (`state`; with a meta also `file`, `path`, `guid`, `parses`), `aliases`, `formerPaths` |
| `validate`, `fix` | `fix`: one `{"kind":"repair"}` per planned repair (`action`, `path`, `to`, `outcome`: `applied`, `refused` (the VCS or the writer refused it: `VCS002`, nothing written) or `not-run`, `guid` of a meta it created, "" unless applied); the text line of one not applied says so; both: one `{"kind":"problem"}` per problem (`code`, `severity`, `subject`, `file`, `line`, `column`, `field`, `message`), then `{"kind":"summary"}` (`verb`, `errors`, `warnings`, `infos`, `clean`, `staged`, `quick`, `repaired`, `refused`); `fix` also: `{"kind":"repair","action":"PinRow"}` per row pin (`path`, `row`, `pin`, `outcome`, `reason` of one not applied; the pins of one table go in as one op) and `{"kind":"ledger"}` per id ledger (`file`, `added`, `written`, `error`) |
| `new-meta` | one `{"kind":"meta"}` per meta created (`path` of the source, `meta`, `guid`), the problems, `{"kind":"summary"}` (`verb`, `created`, `refused`) |
| `migrate` | per step, its own lines (`metas`: one `{"kind":"meta"}` per meta created or, with `--dry-run`, to create: `path`, `meta`, `guid`: `random` with `Safety.DerivedAutoGuids: false`, `dryRun`; `material-refs`: one `{"kind":"material"}` per file converted or to convert: `step`, `path`, `guid`, `from` (its version), `compared` (the defaults the reads agreed over), `completedColours`, `blendEnabled`, `dryRun`; `documents.material`: one `{"kind":"material"}` per file renamed or to rename: `step`, `path`, `to`, `guid`, `compared`, `name`, `nameIsStem`, `dryRun`, and one `{"kind":"hints"}` per referrer whose hints it refreshed: `step`, `path`, `dryRun`), then one `{"kind":"refused"}` per file it left for a person (`step`, `path`; for `metas` a file still without a meta), its problems, and `{"kind":"summary"}` (`step`, `root`: `/Project` or `/Engine`, `changed`: files written or to write, `refused`, `complete`, `recorded`, `skipped`, `waitsFor`, `dryRun`); with `--all`, a step the root records already is one summary with `skipped` true; a step a dry run did not preview is one summary with `skipped` true, `complete` false and `waitsFor` the step that would write first (`""` on every other summary) |
| `resave` | `--metas`: one `{"kind":"meta"}` per meta rewritten, left broken or left newer (`path`, `rewritten`, `broken`, `newer`), the problems, `{"kind":"summary"}` (`verb`, `rewritten`, `canonical`, `broken`, `newer`); `--type`/`--redirected`: one `{"kind":"document"}` per document rewritten or left newer (`path`, `rewritten`, `newer`), a `{"kind":"problem"}` per document left as it is, then `{"kind":"summary"}` (`verb`, `mode`, `rewritten`, `canonical`, `newer`, `skipped`, `dropped`) |
| `list-rules` | Rules.cache's lines (see Rules above) |
| `dump registry` | one per mount, rule file, folder, file, record and problem, `kind` first: `mount`; `rules` (`folder`, `level`, `hash`: the file named by folder and level as Rules.cache names it - a mount's `Config/Assets.yml` is the mount root with level `Mount` - since the registry knows no disk layout; `list-rules` gives its `file`); `folder` (`path`); `file` (`path`, `class`, `size`, and `meta` unless PendingMeta); `record` (`path`, `guid` when a meta gave it, `type`, `importer`, `status`, `stamp`, `cook`, `chunk`, `flags`, `primary`, `labels`, `tags`, `subEntries`, `edges` - `redirected` when resolved through an alias or a former path -, `companions`); `redirects` after a record that has any (`path`, `aliases`, `formerPaths`); `problem` (`code`, `severity`, `source`, `subject`, `file`, `line`, `column`, `field`, `message`) |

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
`CEngine` owns one pool (`GetWorkerPool()`, pumped in `BeginFrame`); texture decoding runs on it. Workers never touch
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
  `Values/` (large values, zstd when it saves 5% or more), `Tmp/`, `Access/` logs for LRU. Writes go to `Tmp/`, are
  flushed, then renamed: large values, record, manifest, so a crash leaves only unreferenced files. Every record and
  manifest ends in a checksum, every value's raw hash is checked on read: anything that fails is a miss and is deleted.
- **Never in a key:** paths, the asset's own GUID, timestamps, machine names.
- **Per-project state**: `Local/Assets/BuildState.log` (append-only, checksummed step records: KeyBlob, inputs, Key,
  status; since M6 format 2 with each step's value locations and source stamp) and `Local/Assets/BuildJournal.log` (a
  step that began and never ended is reported as crashed). Only the writer-lock holder writes them ("Builders and
  BuildState (M6)").
- **For the runtime** (M6, decision 36): `LocateValue` gives a value's on-disk location (`SDdcValueLocation`: the record
  or `.val` file, offset, sizes, codec, raw hash), which the build service publishes for the streamable manager to read
  through `CDdcChunkSource`; `DeleteRecord` deletes a record and its value files (a read that misses rebuilds once).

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
input was deleted; a material's schema and defaults enter its key as a recorded Schema input instead of a glob.

### Build scheduler (`Assets/BuildScheduler.h`)

`CBuildScheduler` is the skeleton later milestones build on: requests with a priority (`Escalated`, `Visible`,
`Background`, `Cook`) and a sequence, steps on the worker pool, a step that needs other steps first is restarted at most
3 times (then a cycle error), cancellation, and the pool's commit-order modes. Since M6 the build service runs on it
("Builders and BuildState (M6)"); the streamable manager's load priorities map onto it, onto the I/O priorities and onto
the worker pool's through one table (`Assets/Runtime/Priorities.h`).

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
| `WriteFileAtomic`, `ReplaceFileAtomic` | temp file in the same directory, flushed, then replaced: a crash never leaves a torn file |
| `WriteFileBytes` | the one in-place writer (`WriteFileText` forwards to it) |
| `ReadFileChunksStable` | streams a file and reports `Changed` if it changed while being read, so a hash is never recorded for bytes that are gone |
| `CBlockingFileReader` | synchronous ranged reads, files over 2 GB included; the per-file reader of `BuildState`, `ReadFileChunksStable` and `ReadFileBytes` |
| `IIoBackend` (`Platform/IoBackend.h`, M6) | the asset runtime's reads: per-asset groups of ranged reads into CPU memory, per-request cancel tags, a completion sink; `CreateHostIoBackend` gives a game or editor host's (DirectStorage), `CreateBlockingIoBackend` the tools' and tests' (`CBlockingIoBackend`, `Platform/BlockingIoBackend.h`); see "I/O (M6)" |
| `MoveToTrash` | the Recycle Bin, so editor deletes can be undone |
| `RemoveTree` | deletes a file, or a directory with everything below it, for good: links as links (never their targets), read-only files too, at any path length; for FRT's own output trees (the cook's `<Target>.tmp` and `<Target>.old`, `cook --verify`'s directory) |
| `MoveFileNoReplace` (`Platform/FileMove.h`) | a durable rename that fails if its target exists, unless that is the same file in another case; `ReplaceFileAtomic` and `std::filesystem::rename` both overwrite |
| `RunToolProcess`, `FindOnPath` (`Platform/Process.h`) | a console tool run to its end with both streams captured and a timeout: no shell, no window, killed with its host (a job object); the executable found on `PATH` alone, never in the working directory |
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
  meta: since M6 the cook gives every asset it converts its id in `Content/AssetRegistry.bin`, and the kinds it does not
  convert yet still load by path ("Cooking and packages (M6)"). Verify's package step fails on a `.meta` or a `Local`
  directory in a package, on a package without the fonts' licenses (`OFL.txt`, `Roboto-LICENSE.txt`), on a renderer's
  runtime in a Release-Headless package or its lack in a Release one, on a package without DirectStorage's runtime
  while the checkout vendors it, and since M7 on a material source in a package (a `*.frtmat.yml`, or a `*.frt` whose
  `$type` is `frt.Material` in any spelling the parser reads) and on `Engine/Content/Shaders` in a Release-Headless
  one.
- `FRT.bat verify` is the merge gate: builds (the frozen templates of the previous game module ABI among them),
  Core-Test, lints, the registry verbs with `--json`, the registry's golden dumps, a check that this file names every
  `FRT.bat assets` verb and every diagnostic code, the committed schema and Core lock (`schemas --check --engine`,
  `schema-lock --engine`), `validate --ci` of the engine and both templates with their game modules (full mode), the editor's smoke tests (in place, read-only, with the registry, Assets panel
  and Asset problems panel checks and the Data Browser's, and with file edits, a table of an unregistered row type and a
  meta created on a scratch copy, through Git and then None; since M6 the same on scratch copies of Blank, whose data
  the inspector edits), automation
  captures against baselines (raster byte for byte, path tracing within a tolerance), the Release package's captures,
  and a clean `git status` at the end; the summary lists each host's initial scan and BuildWorld wait. From M6 verify
  also takes Demo's captures and Blank's raster capture from an empty DDC and again from that DDC warm (identical;
  Demo's equal to its baselines); reloads Blank's game module in the launcher by automation (`[Automation]
  ReloadGameModuleAtFrame`: as many assets resident after as before, no build); loads Blank's data in the
  Development-Headless launcher (DirectStorage, no GPU device); checks every host's `[assets] stage:` line
  (`backend=DirectStorage`; `source=ddc` in place, `loose` in a package) and `[assets] gpu device: attached` where a
  renderer runs, and in every editor smoke the fonts and the template's data loaded, none failed, the resident counts
  kept across each module reload and none leaked at exit (over Blank also its data's checks); runs each package with
  automation (`source=loose`, no `LOAD` line, raw 4, Blank's data 2 released at exit, none leaked); checks each package
  holds `OFL.txt` and `Roboto-LICENSE.txt`, and reports each template's cook time. M7 adds: `validate --ci` reports no
  `MIG002` or `REF007`, and counts each template's `frt.Material` records, all `.frt` (Demo 35, Blank 3); every host run
  that reads the idle line requires `material` equal to the template's materials (`TEMPLATE_MATERIALS`: Demo 34, Blank
  3) and `sync loads 0`, and every material entries line `MATERIAL_ENTRIES` (Demo 34, Blank 3); every dev host's
  `[assets] builds:` exit line appends no `BuildState` record in an in-place read-only run, an empty-DDC capture builds
  at least the template's materials and data, a warm one nothing; each in-place Development capture run's material-use
  recording equals its golden ("material uses (Development)"); the scratch smoke's material reload is polled ("after
  <n> frames") and the inspector's material steps run in place and on the scratch copies ("The inspector (M6)"); a
  package's cook converts BASE's count plus the template's materials (Demo 4 + 35, Blank 6 + 3), no material source
  ships, and the packaged smokes load the materials from the cook. The gate's own tests (`REGISTRY_GATE_TESTS`) include
  M6's state-machine, GEA, publish-sequence, asset-stage and cook-reproducibility tests and its normal-suite runtime
  benchmarks, and M7's material tests (the field-equal check and its goldens, the ABA check, the bridge, the façade and
  the reloads, the builder, `base:` and the cooked-to-tree reader, the legacy reader and conversion, the migrations and
  the step table, the cook's materials, the package mount table, the inspector's and the Loaded assets window's material
  cases, and `MaterialBenchmarkTest`). `--quick` runs
  the pre-commit subset (it builds the templates' game modules too, for the golden dumps); `--record-baselines` records new baselines in `Local/Verify/Baselines`, which belong to the
  machine that took them; `--update-goldens` rewrites the golden dumps and runs nothing else; `--update-material-uses`
  (M7) records the templates' material uses again into their goldens, under the GPU lock, and runs nothing else (it is
  refused with `--quick`, `--nightly`, `--record-baselines` or `--update-goldens`); `--nightly` adds the
  registry's benchmark suites (100k, 100k + 500k, 1M, the D7 YAML gate) in Release, **compared with a reference build
  of main** (`Tools/Verify/RelativePerf.py`: the merge-base, or main's first parent on main; `--perf-ref` overrides),
  each test a process of its own, interleaved with the reference's and pinned to one CPU set (`--perf-cpus`; by default
  the cores of the largest L3, CCD0 on the reference PC), over several rounds: a figure fails only when the tip is
  slower than the reference beyond a noise-aware threshold, confirmed by extra rounds. A branch that is knowingly slower
  in a figure goes through with `--perf-accept=<pattern>[,...]` (fnmatch, case-sensitive, on the figure's name or
  `Suite.Test.Figure`, the test with or without its `DISABLED_` prefix): that figure's SLOWER verdict becomes
  `accepted`, which fails nothing and which the step's summary counts with its ratio, naming any pattern that matched no
  confirmed SLOWER figure as unused (a `slower?` or reported figure does not count; an unused pattern fails nothing); a
  tip test failure or a run not judged stays as it is. Patterns go comma-separated or with the option given again. The
  accepted figures belong in the merge message. The reference is built once per commit in a reusable worktree, `Local/PerfRef`. Design §5.11's figures are design targets measured on the reference
  PC: every run prints them met / MISSED, the relative step's table reports them for both sides, and they fail nothing;
  `FRT_PERF_STRICT=1` holds them in a manual run of one Release test alone, pinned. Core-Test's own guards, about twice
  what a test takes alone, judge every Development Core-Test step (Debug prints only). `--nightly` also builds the
  frozen templates' Release executables, and since M6 adds `assets build --determinism-check` and `assets cook --verify
  --target=Win64` over both templates (materials included since M7), Demo's raster captures with `-Ddc:Verify=100` (no
  `BUILD002`; since M7 the `[assets] ddc verify:` line must have checked at least Demo's 34 materials, 0 differed), a
  Release-Headless package of Blank (no Agility SDK, no DXC, no `Engine/Content/Shaders`) that runs, and the 10k design targets in Development's
  Core-Test (the warm-DDC load of 10k small data assets through the blocking backend and through DirectStorage, and the
  10k cooked-registry mount): printed against §8.6's and §5.10's figures and each load's peak / resident ratio against
  §8.7's 1.1. A missed target fails nothing, since the figures that count are taken alone on CCD0; the step fails when
  a test fails, is skipped (it measured nothing) or is no longer listed (renamed or removed). Its benchmark filter adds
  `StreamableBenchmarkTest`'s benchmarks (the warm-DDC loads and the idle `Pump`, not the tool that lays the 10k set
  out as a project) and the 10k mount.
