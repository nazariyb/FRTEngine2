#!/usr/bin/env python3
"""Work on a workspace through its project model: choose a configuration, build, run.

    HartProject.py show                        configurations, targets, and what is selected
    HartProject.py select [<configuration>]    choose the configuration everything follows
    HartProject.py build [--target <name>]     build the selected configuration
    HartProject.py clean                       clean it
    HartProject.py run [--target <name>] [--under renderdoc|pix] [-- <arguments>]

The workspace is the one whose <Name>.ProjectModel.json is in the current folder or a folder
above it; --model names another. The selection is kept beside the model, in <Name>.Selection.json:
one user's choice, not to be committed. Three things follow it:

  - clangd, through the CompilationDatabase line of the workspace's .clangd, which `select` writes;
  - Hart's debug adapter, for a debug entry that names no configuration;
  - `build`, `clean` and `run` here.

With nothing selected, the model's first configuration and the workspace's start target are used.

`build` ends a debug session that is in its way: when the linker cannot write a program or a
library because it is being debugged with Hart's adapter, that session is asked to end and the
build runs again. So an editor's "run again" works while the program is still stopped at a
breakpoint. A build that has nothing to write leaves a running program alone.

`run --under renderdoc` starts the program from RenderDoc's window, hooked for frame captures
(F12 in the program; the captures show up in RenderDoc). RenderDoc is found where its installer
puts it, or through the environment variable HART_RENDERDOC (the path of qrenderdoc.exe).

`run --under pix` opens PIX and runs the program with HART_PIX_CAPTURER set to the path of PIX's
WinPixGpuCapturer.dll. PIX can capture a process only if that library is in it before its D3D12
device is made, and nothing outside the program can put it there for a session a person drives:
so the program has to load the library the variable names, at start. One that does can be
attached to from PIX's window. PIX is found under Program Files (the newest version), or through
HART_PIX (its folder).

This is one file with no dependencies beyond Python 3.8, so that a project can carry a copy
(Docs/DECISIONS.md, D16). Exit codes: 0 done, 1 the command that was run failed (its own exit
code where there is one), 2 the request could not be understood or carried out.
"""
import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

VERSION = "0.4.0"
MODEL_SUFFIX = ".ProjectModel.json"
SELECTION_SUFFIX = ".Selection.json"


class Problem(Exception):
    """Something the user can put right. The message says how."""


# ---------------------------------------------------------------------------------------------
# The model and the selection
# ---------------------------------------------------------------------------------------------

def find_model(start):
    """The one project model in `start` or the nearest folder above it that has any."""
    folder = Path(start).resolve()
    for candidate in [folder, *folder.parents]:
        models = sorted(candidate.glob("*" + MODEL_SUFFIX))
        if len(models) == 1:
            return models[0]
        if models:
            raise Problem(f"{candidate} has several project models ({', '.join(m.name for m in models)}). Name one with --model.")
    raise Problem(f"No *{MODEL_SUFFIX} in {folder} or above it. Generate the workspace first (the model is written with the "
                  "solution), or name the model with --model.")


class Workspace:
    def __init__(self, model_path):
        self.model_path = Path(model_path).resolve()
        if self.model_path.is_dir():
            self.model_path = find_model(self.model_path)
        if not self.model_path.name.endswith(MODEL_SUFFIX):
            raise Problem(f"{self.model_path.name} is not a project model: its name does not end in {MODEL_SUFFIX}.")
        try:
            self.model = json.loads(self.model_path.read_text(encoding="utf-8-sig"))
        except OSError as error:
            raise Problem(f"Cannot read the project model {self.model_path}: {error.strerror}. Generate the workspace first.")
        except ValueError as error:
            raise Problem(f"The project model {self.model_path} is not valid JSON: {error}")
        if self.model.get("schema") != 1:
            raise Problem(f"The project model {self.model_path} has schema {self.model.get('schema')}; this tool reads schema 1.")
        # The folder the model is in, not workspace.root: a checkout may have moved since it was generated.
        self.root = self.model_path.parent
        self.selection_path = self.root / (self.model_path.name[:-len(MODEL_SUFFIX)] + SELECTION_SUFFIX)
        self.configurations = self.model.get("configurations", [])
        self.targets = self.model.get("targets", [])
        if not self.configurations:
            raise Problem(f"The project model {self.model_path} has no configurations.")

    def configuration(self, wanted):
        """The configuration with this id, or with this name when only one has it."""
        matches = [c for c in self.configurations if wanted in (c["id"], c["name"])]
        if len(matches) == 1:
            return matches[0]
        reason = f"There is no configuration '{wanted}'" if not matches else f"The configuration '{wanted}' exists for several platforms"
        raise Problem(f"{reason}. Use one of: {', '.join(c['id'] for c in self.configurations)}.")

    def target(self, name):
        for target in self.targets:
            if target["name"] == name:
                return target
        raise Problem(f"There is no target '{name}'. Targets: {', '.join(t['name'] for t in self.targets) or 'none'}.")

    def runnable(self, configuration):
        return [t["name"] for t in self.targets if isinstance(t.get("configurations", {}).get(configuration["id"], {}).get("run"), dict)]

    def chosen(self):
        """What the selection file says, or None when there is none."""
        try:
            chosen = json.loads(self.selection_path.read_text(encoding="utf-8-sig"))
        except FileNotFoundError:
            return None
        except (OSError, ValueError) as error:
            raise Problem(f"Cannot read the selection {self.selection_path}: {error}. Delete it, or choose again with 'select'.")
        if not isinstance(chosen, dict):
            raise Problem(f"The selection {self.selection_path} is not a JSON object. Delete it, or choose again with 'select'.")
        return chosen

    def selection(self):
        """(configuration, target name or None, whether the user chose the configuration). A choice
        the model no longer has is a Problem: quietly building something else would be worse."""
        start_target = self.model.get("workspace", {}).get("startTarget") or None
        chosen = self.chosen()
        if chosen is None:
            return self.configurations[0], start_target, False
        try:
            configuration = self.configuration(chosen.get("configuration", ""))
        except Problem as problem:
            raise Problem(f"The selection {self.selection_path.name} is out of date. {problem} Choose again with 'select'.")
        return configuration, chosen.get("target") or start_target, True

    def path(self, model_path):
        """A path from the model: relative to the workspace's folder unless it is absolute."""
        path = Path(model_path)
        return path if path.is_absolute() else self.root / path


def write_atomically(path, text):
    """Temp file, flush, rename: a reader sees the old file or the new one, never half of either."""
    temporary = path.with_name(path.name + ".tmp")
    with open(temporary, "w", encoding="utf-8", newline="") as file:
        file.write(text)
        file.flush()
        os.fsync(file.fileno())
    os.replace(temporary, path)


# ---------------------------------------------------------------------------------------------
# clangd
# ---------------------------------------------------------------------------------------------

CLANGD_HEADER = ("# Which configuration's compile_commands.json clangd reads. Written by HartProject.py select;\n"
                 "# the rest of this file is yours. It holds one user's choice: do not commit it.\n")


def point_clangd_at(text, folder):
    """`.clangd` text with CompileFlags.CompilationDatabase set to `folder`, and everything else
    left as it was. Only the file's first YAML document is looked at."""
    wanted = "  CompilationDatabase: " + folder
    if not text.strip():
        return CLANGD_HEADER + "CompileFlags:\n" + wanted + "\n"
    newline = "\r\n" if "\r\n" in text else "\n"
    lines = text.split(newline)
    document_end = next((index for index, line in enumerate(lines) if index > 0 and line.strip() == "---"), len(lines))
    block = next((index for index in range(document_end) if lines[index].split("#")[0].rstrip() == "CompileFlags:"), None)

    if block is None:
        head, tail = lines[:document_end], lines[document_end:]
        while head and not head[-1].strip():
            head.pop()
        return newline.join(head + ["", "CompileFlags:", wanted] + (tail or [""]))

    # The block is the indented lines under the key, up to the next key at the left margin.
    for index in range(block + 1, document_end):
        line = lines[index]
        if line[:1] in (" ", "\t"):
            if line.strip().startswith("CompilationDatabase:"):
                lines[index] = line[:len(line) - len(line.lstrip())] + "CompilationDatabase: " + folder
                return newline.join(lines)
        elif line.strip() and not line.startswith("#"):
            break
    lines.insert(block + 1, wanted)
    return newline.join(lines)


def update_clangd(workspace, configuration):
    """Returns the folder clangd now reads, as written (relative to the workspace when it is inside)."""
    commands = configuration.get("compileCommands")
    if not commands:
        return None
    folder = workspace.path(commands).parent
    try:
        shown = folder.relative_to(workspace.root).as_posix()
    except ValueError:
        shown = folder.as_posix()
    path = workspace.root / ".clangd"
    old = path.read_text(encoding="utf-8") if path.exists() else ""
    new = point_clangd_at(old, shown)
    if new != old:
        write_atomically(path, new)
    return shown


# ---------------------------------------------------------------------------------------------
# Commands
# ---------------------------------------------------------------------------------------------

def command_show(workspace, arguments):
    configuration, target, chosen = workspace.selection()
    if arguments.json:
        print(json.dumps({
            "model": str(workspace.model_path),
            "workspace": workspace.model.get("workspace", {}).get("name"),
            "selection": {"configuration": configuration["id"], "target": target, "chosen": chosen,
                          "file": str(workspace.selection_path)},
            "configurations": [c["id"] for c in workspace.configurations],
            "targets": [{"name": t["name"], "runs": t["name"] in workspace.runnable(configuration)} for t in workspace.targets],
        }, indent=2))
        return 0
    print(f"Workspace {workspace.model.get('workspace', {}).get('name', '?')}  ({workspace.model_path})")
    print("Configurations:")
    for item in workspace.configurations:
        mark = "*" if item is configuration else " "
        print(f"  {mark} {item['id']}")
    print(f"Selected: {configuration['id']}" + ("" if chosen else "  (the default: nothing was chosen yet)"))
    print(f"Target:   {target or 'none'}")
    print(f"Targets that run in it: {', '.join(workspace.runnable(configuration)) or 'none'}")
    return 0


def someone_to_ask():
    """Whether the input is a person at a console."""
    if not sys.stdin or not sys.stdin.isatty():
        return False
    if os.name == "nt":
        # NUL passes for a terminal on Windows. A console is what has a console mode.
        import ctypes
        import msvcrt
        mode = ctypes.c_ulong()
        return bool(ctypes.windll.kernel32.GetConsoleMode(ctypes.c_void_p(msvcrt.get_osfhandle(sys.stdin.fileno())), ctypes.byref(mode)))
    return True


def ask_for_configuration(workspace, current):
    print("Configurations:")
    for number, item in enumerate(workspace.configurations, 1):
        print(f"  {number}. {item['id']}" + ("   (selected)" if item is current else ""))
    try:
        answer = input("Number or name (Enter keeps the selection): ").strip()
    except EOFError:
        answer = ""
    if not answer:
        return current
    if answer.isdigit() and 1 <= int(answer) <= len(workspace.configurations):
        return workspace.configurations[int(answer) - 1]
    return workspace.configuration(answer)


def command_select(workspace, arguments):
    try:
        current, _, _ = workspace.selection()
        earlier = workspace.chosen() or {}
    except Problem:
        # An out-of-date or broken selection is what this command is here to replace.
        current, earlier = workspace.configurations[0], {}
    if arguments.configuration:
        configuration = workspace.configuration(arguments.configuration)
    elif someone_to_ask() and not arguments.json:
        configuration = ask_for_configuration(workspace, current)
    else:
        raise Problem("Name the configuration: select <configuration>. One of: "
                      + ", ".join(c["id"] for c in workspace.configurations) + ".")

    # The target: the one named now, or the one chosen earlier while it still runs here.
    runnable = workspace.runnable(configuration)
    target = arguments.target or earlier.get("target")
    if arguments.target:
        workspace.target(arguments.target)
        if arguments.target not in runnable:
            raise Problem(f"The target '{arguments.target}' has nothing to run in {configuration['id']}. Targets that can: "
                          + (", ".join(runnable) or "none") + ".")
    elif target not in runnable:
        target = None

    selection = {"schema": 1, "configuration": configuration["id"]}
    if target:
        selection["target"] = target
    write_atomically(workspace.selection_path, json.dumps(selection, indent=2) + "\n")
    clangd = update_clangd(workspace, configuration)
    target = target or workspace.model.get("workspace", {}).get("startTarget") or None

    if arguments.json:
        print(json.dumps({"configuration": configuration["id"], "target": target, "clangd": clangd,
                          "file": str(workspace.selection_path)}, indent=2))
        return 0
    print(f"Selected {configuration['id']}" + (f", target {target}" if target else "") + ".")
    if clangd:
        present = (workspace.root / clangd / "compile_commands.json").exists()
        print(f"clangd reads {clangd}" + ("." if present else ", which has no compile_commands.json yet: generate the workspace."))
        print("If the editor still shows the old configuration's errors, restart its language server.")
    print("Build, run and debug entries that name no configuration follow.")
    return 0


def filled(arguments, configuration, target=None):
    values = {"{configuration}": configuration["name"], "{platform}": configuration.get("platform", ""),
              "{target}": (target or {}).get("buildId", "")}
    result = []
    for argument in arguments:
        for placeholder, value in values.items():
            argument = argument.replace(placeholder, value)
        result.append(argument)
    return result


def run_command(argv, cwd, environment=None):
    print("> " + subprocess.list2cmdline(argv), flush=True)
    try:
        return subprocess.run(argv, cwd=cwd, env=environment).returncode
    except FileNotFoundError:
        raise Problem(f"Cannot start {argv[0]}: no such program. The project model may be out of date: generate the workspace again.")
    except KeyboardInterrupt:
        return 130


# What the MSVC linker says when it cannot write a program, a library or their symbols because
# something has them open: a program that is running, most often.
LINKER_COULD_NOT_WRITE = re.compile(rb"\bLNK(?:1104|1168|1201)\b")
AN_ERROR = re.compile(rb":\s*(?:fatal\s+)?error\b")
A_WARNING = re.compile(rb":\s*warning\b")


def run_build(argv, cwd):
    """Runs a build command and passes on what it says, line by line. Returns its exit code, and
    whether the linker could not write a file."""
    print("> " + subprocess.list2cmdline(argv), flush=True)
    try:
        process = subprocess.Popen(argv, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    except FileNotFoundError:
        raise Problem(f"Cannot start {argv[0]}: no such program. The project model may be out of date: generate the workspace again.")
    # A build tool colours its errors only when it writes to a console itself. Here they come
    # through a pipe, so the colour is put back for a person who is watching.
    colours = sys.stdout.isatty()
    if colours and os.name == "nt":
        os.system("")  # turns on the console's handling of colour codes
    out = sys.stdout.buffer
    held = False
    with process:
        try:
            for line in process.stdout:
                held = held or bool(LINKER_COULD_NOT_WRITE.search(line))
                colour = b"\x1b[91m" if AN_ERROR.search(line) else b"\x1b[93m" if A_WARNING.search(line) else b""
                if colours and colour:
                    text = line.rstrip(b"\r\n")
                    line = colour + text + b"\x1b[0m" + line[len(text):]
                out.write(line)
                out.flush()
            return process.wait(), held
        except KeyboardInterrupt:
            process.wait()
            return 130, False


def outputs(workspace, configuration):
    """The programs and libraries a build of the configuration writes."""
    files = []
    for target in workspace.targets:
        output = target.get("configurations", {}).get(configuration["id"], {}).get("output")
        if isinstance(output, dict) and output.get("file"):
            files.append(str(workspace.path(output["file"])))
    return files


def end_debug_sessions(files, why="build"):
    """Asks every session of Hart's debug adapter on this machine to end its program if the
    program, or a module it has loaded, is one of the files. Returns (program, process id) for
    each that did; they are gone by then, and the files can be written.

    A session listens on the pipe \\\\.\\pipe\\HartDbgEng-session-<its process id> for one line of
    JSON and answers with one (the adapter's Control.h; `HartDbgEng --end-sessions` asks the same).
    """
    if os.name != "nt":
        return []
    folder = "\\\\.\\pipe\\"
    try:
        names = [name for name in os.listdir(folder) if name.startswith("HartDbgEng-session-")]
    except OSError:
        return []
    request = (json.dumps({"op": "end", "files": [os.path.abspath(file) for file in files], "why": why}) + "\n").encode("utf-8")
    ended = []
    for name in names:
        try:
            # A session that ended since the list was made, or is busy with another question, is passed over.
            with open(folder + name, "r+b", buffering=0) as pipe:
                pipe.write(request)
                line = b""
                while not line.endswith(b"\n"):
                    more = pipe.read(4096)
                    if not more:
                        break
                    line += more
            answer = json.loads(line.decode("utf-8"))
        except (OSError, ValueError):
            continue
        if isinstance(answer, dict) and answer.get("ended"):
            ended.append((answer.get("program", "?"), answer.get("processId", 0)))
    return ended


def command_build(workspace, arguments):
    configuration, _, _ = workspace.selection()
    build = workspace.model.get("workspace", {}).get("build")
    if not isinstance(build, dict):
        raise Problem("The project model says nothing about how to build the workspace (workspace.build).")
    target = workspace.target(arguments.target) if getattr(arguments, "target", None) else None
    kind = "clean" if arguments.command == "clean" else "target" if target else "all"
    if not build.get(kind):
        raise Problem(f"The project model has no '{kind}' build command.")
    print(f"{'Cleaning' if kind == 'clean' else 'Building'} {target['name'] + ' in ' if target else ''}{configuration['id']}", flush=True)
    argv, cwd = filled(build[kind], configuration, target), workspace.path(build.get("cwd", "."))
    if kind == "clean":
        return run_command(argv, cwd)

    code, held = run_build(argv, cwd)
    if code != 0 and held:
        # A program that is being debugged cannot be written. Its session ends when asked, and
        # only now that the build has shown it is in the way: a build that writes none of a
        # running program's files leaves it running.
        ended = end_debug_sessions(outputs(workspace, configuration))
        if ended:
            for program, process in ended:
                print(f"{Path(program).name} was being debugged (process {process}), so its files could not be written. The debug session was ended.")
            print("Building again.", flush=True)
            code, _ = run_build(argv, cwd)
        else:
            print("The linker could not write a file that something has open, and no debug session of Hart's is holding it. "
                  "Is the program still running?", flush=True)
    return code


def find_renderdoc():
    """qrenderdoc.exe: where HART_RENDERDOC says, where the installer registered it, in Program Files, on PATH."""
    looked = []
    named = os.environ.get("HART_RENDERDOC")
    if named:
        if Path(named).is_file():
            return Path(named)
        raise Problem(f"HART_RENDERDOC names {named}, which does not exist. It is the path of qrenderdoc.exe.")
    if os.name == "nt":
        import winreg
        try:
            with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"SOFTWARE\Microsoft\Windows\CurrentVersion\App Paths\qrenderdoc.exe") as key:
                registered = Path(winreg.QueryValueEx(key, None)[0])
            if registered.is_file():
                return registered
            looked.append(str(registered))
        except OSError:
            pass
        for variable in ("ProgramFiles", "ProgramW6432"):
            candidate = Path(os.environ.get(variable, r"C:\Program Files")) / "RenderDoc" / "qrenderdoc.exe"
            if candidate.is_file():
                return candidate
            if str(candidate) not in looked:
                looked.append(str(candidate))
    on_path = shutil.which("qrenderdoc")
    if on_path:
        return Path(on_path)
    raise Problem("RenderDoc was not found (looked in " + ", ".join(looked + ["PATH"]) + "). Install it from renderdoc.org, "
                  "or set the environment variable HART_RENDERDOC to the path of qrenderdoc.exe.")


def run_under_renderdoc(name, program, program_arguments, cwd, environment):
    """RenderDoc's window opens and starts the program at once: it takes a capture-settings file
    that says what to launch, and "autoStart" makes it do so without a click."""
    renderdoc = find_renderdoc()
    settings = {
        "rdocCaptureSettings": 1,
        "settings": {
            "autoStart": True,
            "executable": str(program),
            "workingDir": str(cwd),
            "commandLine": subprocess.list2cmdline(program_arguments),
            "environment": [],
            "inject": False,
            "numQueuedFrames": 0,
            "queuedFrameCap": 0,
            # RenderDoc's own defaults, but for one: a program that starts another copy of itself
            # (an editor opening a project) is followed into it.
            "options": {"allowFullscreen": True, "allowVSync": True, "apiValidation": False, "captureAllCmdLists": False,
                        "captureCallstacks": False, "captureCallstacksOnlyDraws": False, "debugOutputMute": True,
                        "delayForDebugger": 0, "hookIntoChildren": True, "refAllResources": False, "verifyBufferAccess": False},
        },
    }
    folder = Path(tempfile.gettempdir()) / "Hart" / "RenderDoc"
    folder.mkdir(parents=True, exist_ok=True)
    file = folder / (name + ".cap")
    write_atomically(file, json.dumps(settings, indent=2) + "\n")
    print("> " + subprocess.list2cmdline([str(renderdoc), str(file)]), flush=True)
    # On its own: the window outlives this command and the terminal it ran in.
    flags = (subprocess.DETACHED_PROCESS | subprocess.CREATE_NEW_PROCESS_GROUP) if os.name == "nt" else 0
    subprocess.Popen([str(renderdoc), str(file)], cwd=str(cwd), env=environment, creationflags=flags, stdin=subprocess.DEVNULL,
                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, close_fds=True)
    print(f"RenderDoc is starting {program.name}. F12 or PrtScr in the program captures a frame; the captures show up in RenderDoc's window.")
    return 0


def find_pix():
    """The folder of the newest PIX: where HART_PIX says, or under Program Files, where "Microsoft
    PIX" and "Microsoft PIX Preview" each hold a folder a version."""
    named = os.environ.get("HART_PIX")
    if named:
        candidates = [Path(named)]
    else:
        candidates = []
        for variable in ("ProgramFiles", "ProgramW6432"):
            for product in ("Microsoft PIX", "Microsoft PIX Preview"):
                parent = Path(os.environ.get(variable, r"C:\Program Files")) / product
                if parent.is_dir():
                    candidates += [folder for folder in parent.iterdir() if folder.is_dir() and folder not in candidates]

        def version(folder):
            return [int(part) for part in "".join(c if c.isdigit() else " " for c in folder.name).split()]
        candidates.sort(key=version, reverse=True)
    for folder in candidates:
        if (folder / "WinPix.exe").is_file() and (folder / "WinPixGpuCapturer.dll").is_file():
            return folder
    if named:
        raise Problem(f"HART_PIX names {named}, which has no WinPix.exe and WinPixGpuCapturer.dll in it. It is PIX's own folder.")
    raise Problem("PIX was not found under Program Files (\"Microsoft PIX\" or \"Microsoft PIX Preview\"). Install it "
                  "(search for \"PIX on Windows\"), or set the environment variable HART_PIX to its folder.")


def run_under_pix(program, program_arguments, cwd, environment):
    """PIX's window is opened, and the program runs here with HART_PIX_CAPTURER naming PIX's
    capture library, for the program to load. PIX offers no way to start a program from a command
    line and capture it later: its pixtool keeps a program only while pixtool itself runs."""
    pix = find_pix()
    environment = {**(environment or os.environ), "HART_PIX_CAPTURER": str(pix / "WinPixGpuCapturer.dll")}
    running = os.name == "nt" and "WinPix.exe" in subprocess.run(["tasklist", "/FI", "IMAGENAME eq WinPix.exe", "/FO", "CSV", "/NH"],
                                                                 capture_output=True, text=True).stdout
    if not running:
        flags = (subprocess.DETACHED_PROCESS | subprocess.CREATE_NEW_PROCESS_GROUP) if os.name == "nt" else 0
        subprocess.Popen([str(pix / "WinPix.exe")], cwd=str(pix), creationflags=flags, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                         stderr=subprocess.DEVNULL, close_fds=True)
    print(f"PIX ({pix.name}) is {'already open' if running else 'opening'}. In its window: Select Target Process > Attach, pick "
          f"{program.name}, Attach; then GPU Capture takes a frame.")
    print("The program must load the library HART_PIX_CAPTURER names before it creates its D3D12 device. "
          "If PIX can't attach, the program does not do that.", flush=True)
    return run_command([str(program), *program_arguments], cwd, environment)


def command_run(workspace, arguments):
    configuration, selected_target, _ = workspace.selection()
    name = arguments.target or selected_target
    if not name:
        raise Problem("Name what to run: run --target <name>. Targets that can run: "
                      + (", ".join(workspace.runnable(configuration)) or "none") + ".")
    run = workspace.target(name).get("configurations", {}).get(configuration["id"], {}).get("run")
    if not isinstance(run, dict):
        raise Problem(f"The target '{name}' has nothing to run in {configuration['id']}. Targets that can: "
                      + (", ".join(workspace.runnable(configuration)) or "none") + ".")
    program = workspace.path(run["command"])
    if not program.exists():
        raise Problem(f"{program} does not exist. Build first: HartProject.py build.")
    environment = {**os.environ, **run.get("env", {})} if run.get("env") else None
    extra = arguments.arguments[1:] if arguments.arguments[:1] == ["--"] else arguments.arguments
    program_arguments = [*run.get("args", []), *extra]
    cwd = workspace.path(run.get("cwd", "."))
    if arguments.under == "renderdoc":
        return run_under_renderdoc(f"{workspace.model.get('workspace', {}).get('name', 'Workspace')}-{name}-{configuration['name']}",
                                   program, program_arguments, cwd, environment)
    if arguments.under == "pix":
        return run_under_pix(program, program_arguments, cwd, environment)
    return run_command([str(program), *program_arguments], cwd, environment)


def main(argv=None):
    parser = argparse.ArgumentParser(prog="HartProject.py", description=__doc__.split("\n\n")[0],
                                     epilog="The whole story: the text at the top of this file.")
    parser.add_argument("--version", action="version", version=f"HartProject {VERSION}")
    parser.add_argument("--model", default=None, help=f"a *{MODEL_SUFFIX} file, or the folder it is in (default: found from the current folder)")
    commands = parser.add_subparsers(dest="command", metavar="<command>")
    show = commands.add_parser("show", help="configurations, targets, and what is selected")
    show.add_argument("--json", action="store_true", help="as JSON")
    select = commands.add_parser("select", help="choose the configuration everything follows")
    select.add_argument("configuration", nargs="?", help="its id (\"Debug-Default|Win64\") or name; asked for when left out")
    select.add_argument("--target", help="also choose what `run` and a debug entry start")
    select.add_argument("--json", action="store_true", help="answer as JSON, and never ask")
    build = commands.add_parser("build", help="build the selected configuration")
    build.add_argument("--target", help="one target instead of everything")
    commands.add_parser("clean", help="clean the selected configuration")
    run = commands.add_parser("run", help="run a target of the selected configuration")
    run.add_argument("--target", help="default: the selected target, or the workspace's start target")
    run.add_argument("--under", choices=["renderdoc", "pix"], help="run it ready for a graphics debugger to capture frames")
    run.add_argument("arguments", nargs=argparse.REMAINDER, help="after --: more arguments for the program")
    arguments = parser.parse_args(argv)
    if not arguments.command:
        parser.print_help()
        return 2

    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(encoding="utf-8", errors="replace")
    try:
        workspace = Workspace(arguments.model) if arguments.model else Workspace(find_model(Path.cwd()))
        handler = {"show": command_show, "select": command_select, "build": command_build, "clean": command_build,
                   "run": command_run}[arguments.command]
        return handler(workspace, arguments)
    except Problem as problem:
        print(f"HartProject: {problem}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
