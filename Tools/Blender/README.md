# Tools/Blender

The engine's side of Blender: the script the asset pipeline's Blender bridge runs (`frt_export.py`), and the script the
tests use to make their `.blend` files (`Tests/make_fixtures.py`). Design: `AssetManager-Design.md` §7.12, "The
external-tool bridge"; M9c decisions 13-21 and 54.

## `frt_export.py`: how the bridge runs it

The bridge (`Core/Source/Assets/Tools/ToolBridge.cpp`, with Blender's facts in `BlenderTool.cpp`) keeps up to
`[Tools] BlenderProcesses` Blender processes per host (1 in the editor and the game dev hosts) and sends each one request
at a time. It starts each process as

```
blender.exe --background --factory-startup --disable-autoexec --offline-mode --python-use-system-env
            --python-exit-code 1 --python <engine>/Tools/Blender/frt_export.py -- --pipe \\.\pipe\frt-<host pid>-blender-<n>
```

- **No window, no GPU, no user preferences.** `--factory-startup` ignores the user's preferences and add-ons;
  `BLENDER_USER_RESOURCES` points into the process's own folder in the DDC (`<DDC>/Tmp/Tools/<host pid>-<start>/p<n>/user`),
  so Blender never reads or writes `%APPDATA%\Blender Foundation`. Its temporary folder (`TEMP`, `TMP`) is the process
  folder's `temp/`, where a crash leaves `<file>.crash.txt`.
- **A pinned Python and colour configuration.** The environment is the host's minus `BLENDER_*` (the user and system
  folders, and `BLENDER_OCIO`), `OCIO*` (OpenColorIO's configuration and its display and colour-space filters: a
  re-encoded image's pixels depend on them), `PYTHON*` and `TMPDIR` (Python's `tempfile` reads it before `TEMP`), plus
  `PYTHONHASHSEED=0` (the glTF exporter iterates a set of attribute names; with a random seed, two processes can export a
  file differently), `PYTHONNOUSERSITE=1` and `BLENDER_USER_RESOURCES`. The seed pins string hashing only. The exporter
  sorts objects by a case-insensitive natural key (`Cube` and `cube`, `Bolt1` and `Bolt01` tie), and ties among the
  objects of an instanced collection's child collections keep the order of a set of Blender structs, which hash by
  pointer: no environment variable pins that, so two processes can export such a file differently.
  `assets build --determinism-check` catches it per file (`BUILD002` and its verdict line).
- **The pipe protocol** (`Core/Source/Assets/Tools/ToolProtocol.h`): frames of a little-endian `uint32` length and that
  many bytes of JSON, at most 64 MiB. The script says `hello` (Blender's version and build, the glTF exporter's version,
  Python's, `hash_randomization`, and the exporter arguments this Blender lacks), then answers each `export` request with
  `exported` (the files it wrote, the files it read with their stats, the written images that are byte-equal copies of
  the file image they were written from - unless that file also feeds an image the exporter composed, which the
  exporter's own record says: then it is an input - and warnings) or `failed`. Before each reply it writes `[frt-export] end <id>` to stdout and stderr, so the host can
  put each output line with its request. When the host closes the pipe, the script and Blender exit.
- **One request**: open the `.blend` (`load_ui=False`, `use_scripts=False`), export glTF (`.gltf`, `.bin` and images) into
  the request's own folder (each image a file of that folder: the script names the files the exporter would write outside
  it, a datablock name's `../`, or over another image whose name differs in case only), report, then load an empty file again and empty Blender's memory cache (what geometry-nodes
  Import nodes read: `open_mainfile` keeps it, keyed by the file's time in whole seconds). Blender evaluates the modifiers
  when it opens the file, before the script stats their files, so in a file with an Import node the script also empties
  that cache after the stats and has the export evaluate the geometry-nodes objects again: each file is read after its
  stat. The script never saves, never
  unpacks, and never writes beside the source. The settings are `Scene`, `Collection`, `ApplyModifiers` and
  `IncludeHidden`; the script's docstring lists every exporter argument and why it is passed.

The script only runs under the bridge (it needs `--pipe`). Its tests are Core-Test's `BlenderBridgeTest` cases: the
`Real*` ones run it in this machine's Blender (and skip, saying "Blender not found (I29)", where there is none), the others
run the bridge against a fake Blender, Core-Test's own `fake-blender` child mode.

### Before you edit it

- **Every edit re-exports every `.blend`.** The bridge hashes `frt_export.py`'s bytes (BLAKE3-160) before it starts each
  Blender, and that hash is part of the key of every Blender Translate step. A changed comment is a changed script: every
  project's `.blend` files export again on their next build. Change it only when you mean to.
- **Bump `BridgeVersion`** (the GUID in `BlenderTool.cpp`, from `FRT.bat assets newguid`) in the same commit as any change
  of the command line, the environment rules, the `export` message's fields or how the settings fill them. Core-Test's
  `ToolProtocolTest.TheBlenderLaunchIsItsGoldenText` pins all of them, and the GUID, in one golden text: such a change
  fails it, and the GUID beside it in that text is the reminder to give it a new one.
- Keep it one file, Python 3, ASCII, standard library and `bpy` only, with `sys.dont_write_bytecode = True` before any
  other import (no `__pycache__` in the engine or in Blender's install).

## `Tests/make_fixtures.py`: the test `.blend` files

Nothing binary is committed: a 4.x Blender cannot open a 5.x file, so tests make their `.blend` files with the Blender
they run against.

```
blender --background --factory-startup --python Tools/Blender/Tests/make_fixtures.py -- <out> <cases>
        [--name [<family>=]<stem> ...] [--lib-name <stem>] [--outside-dir <dir>] [--compress]
```

- `<cases>`: a comma-separated list, or `all`: `lib`, `lib-b`, `main`, `main-b`, `main-c`, `outside`, `missing`, `cache`,
  `determinism`, `twin`, `shared`, `alpha`, `gnimport`, `webp`, `udim`, `names`, `decoy`, `alias`. One run writes every case a test suite needs. The script's
  docstring says what each file holds.
  `B/<main>.blend` (`main-b`) is the viewport-only save; the geometry-moved variant of main is `C/<main>.blend`
  (`main-c`), and the library's is `B/<lib>.blend` (`lib-b`).
- Each case family's file is named after it (`main.blend`, `determinism.blend`, ...) unless `--name` renames it:
  `--name <stem>` when one family is given, else `--name <family>=<stem>` once per family; `--lib-name` names the
  library. The smoke's three files come from one run: `--name main=Smoke --name determinism=Determinism --lib-name
  SmokeLib`. Two files never share a stem. Variants go to `<out>/B/` and `<out>/C/` under the same name, with their
  paths written as if they were in `<out>`: a test "saves" a variant by moving it over the file in `<out>`.
- `--compress` saves zstd-compressed `.blend` files, as the user's "Compress" preference does; the default is Blender's
  factory setting, uncompressed.
- Exit codes: 0 done; 1 any other failure (its traceback printed); 2 bad arguments; **3: Windows refused a save four
  times** (Blender writes `<file>@` and renames it over the file; a just-written folder under `%TEMP%` sometimes refuses
  that). Each refusal is retried three times, 100 ms apart, and printed; callers report exit code 3 as "the %TEMP%
  refusal" and run again.
- Run it by hand with a private `BLENDER_USER_RESOURCES` and `TEMP`, so Blender's own files stay out of your profile, and
  never while Steam is updating Blender.
