"""Checks and fixes the engine's C++ style (Docs/CodeStyle.md) on the lines a change touches, or in whole files.

    python -I Tools/Lint/Style.py [--fix] [--staged | --base=<rev> | --all] [--whole] [--no-naming] [--jobs=<n>]
                                  [<file>...]
    FRT.bat style [--fix] [--staged | --base=<rev> | --all] [--whole] [<file>...]

Four steps over each C++ file in scope:
  1. `virtual` written where a member function says `override` without it (Style.py's own: clang-format cannot);
  2. clang-format 19.1.5 with the repository's .clang-format, but the rows of a braced list that breaks right after its
     `{` stay as they were written (Style.py's own: see Rows);
  3. what clang-format wraps as no one here would (Style.py's own): conditional expressions, braced lists and lambdas of
     more than one line, and lines that go on far to the right; and exactly two blank lines around a class definition and
     a namespace;
  4. the naming rules (NAME001-NAME011), read with tree-sitter: reported, never fixed, since a rename reaches
     every use and only a person can pick the meaning a name should carry.
Steps 1 to 3 run again until they change nothing (clang-format changes some of its own output), so a check after --fix
finds nothing left. A file that does not settle in MAX_PASSES keeps its layout and is named (STYLE002), and so does one
whose layout would say anything else than the code did (STYLE003; see lost): no fault of a step gets into a file.

Which files and lines:
  (default)      the working tree against HEAD: modified, added and untracked C++ files
  --staged       the index against HEAD (the pre-commit hook). Of a merge commit, only what the merge itself made: whole
                 files that differ from every parent's, once whole files are the rule; before that, nothing
  --base=<rev>   HEAD against its merge base with <rev> (CI); check only
  --all          every tracked C++ file, whole; its names too once the rename pass is made, or with --whole
  --whole        whole files instead of the changed lines, and every name in them
  <file>...      only these files, within the scope; without --staged or --base, whole files are checked changed or not

Until the one mass reformat (bWholeFiles below), only the changed lines are laid out and checked, so a commit never
reformats code it did not touch; from then on, whole files. Until the rename pass (bLegacyNames below), a declaration
is checked only when a change touches its line and its name is new: a legacy name (`SFoo`, `CBar`, `EBaz`) that a change
merely edits around, or moves to another file, waits for the rename pass instead of forcing it on whoever touches it.
With both made, every name of a file is checked.

Without --fix, it reports what --fix would change and every naming problem, and exits 1 when there is any. With --fix,
it applies the layout (with --staged: to the index, then to the working file, merged with unstaged edits) and exits 1
only for naming problems and files that keep their layout (STYLE002, STYLE003). Exit 2: the tools could not run. A declaration whose line says
NOLINT(naming), or whose line above says NOLINTNEXTLINE(naming), is not checked (a name std or a third-party API fixes).

Many files are shared out among processes (--jobs=<n>: at most n, 1 for none); what is said, and its order, is the same.

Python 3.11 or newer (the pinned tree-sitter needs it) runs it, with the tools of a virtual environment of their own, made
on first use (or by --install, which FRT.bat setup runs) under %LOCALAPPDATA%\\FRTEngine\\StyleTools
(~/.cache/FRTEngine/StyleTools elsewhere; FRT_STYLE_TOOLS_DIR overrides it): clang-format, tree-sitter and
tree-sitter-cpp, pinned below.

--claude-hook: Claude Code's PostToolUse hook (.claude/settings.json). It reads the hook's JSON on standard input and
lays out the changed lines of the C++ file an Edit or a Write touched, never the whole file: the code may be half
written (a brace open until the next edit), and all below it would move. Names, and the rest of the file, wait for the
commit.
"""
import contextlib
import copy
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

# The tools, pinned: the same clang-format everywhere is the only way two machines agree on a layout. 19.1.5 is the
# one Visual Studio 2022 ships, so its Format Document agrees too.
PINS = ('clang-format==19.1.5', 'tree-sitter==0.27.0', 'tree-sitter-cpp==0.23.4')
CLANG_FORMAT_VERSION = '19.1.5'

# Flip the first after the mass reformat, the second after the rename pass (Docs/CodeStyle.md, "Enforcement").
bWholeFiles = False
bLegacyNames = True

# How often the layout steps run over a file, at the most, until they change nothing. Two or three do, but of macros that
# stand on one line without a semicolon (`FRT_FIELD(A) FRT_FIELD(B)`) each pass gives only one more a line of its own.
MAX_PASSES = 40
# .clang-format's TabWidth and IndentWidth, for the columns of comments (true_comment_columns).
COLUMN_LIMIT = 120
TAB_WIDTH = 4
INDENT_WIDTH = 4

ENGINE_ROOT = Path(__file__).resolve().parents[2]
CPP_EXTENSIONS = ('.h', '.hpp', '.hh', '.hxx', '.cpp', '.cc', '.cxx', '.c', '.inl', '.ipp')
# Never laid out nor checked: third-party code, generated files, and the templates frozen as they were at an older game
# module ABI (Core-Test/FrozenTemplates), which are kept to show that code written then still builds.
EXCLUDED = re.compile(r'(^|/)(ThirdParty|FrozenTemplates)/|\.generated\.(h|inl)$', re.IGNORECASE)
EMPTY_TREE = '4b825dc642cb6eb9a060e54bf8d69288fbee4904'

# Families (prefixes that carry a cross-feature role) and the kind each implies when no suffix is written.
FAMILIES = {'Comp': 'D', 'Sys': 'T'}
KINDS = {
    'T': 'a type with behavior or identity',
    'D': 'data with value semantics',
    'I': 'an interface',
    'A': 'an abstract class',
    'H': 'a non-owning reference (handle, view, span, function ref, iterator)',
    'E': 'an enum',
    'C': 'a concept',
}
# Names std requires of a type's members, and functions its protocols call by name (range-for, structured bindings,
# swap, hashing, allocators, coroutines): never checked.
STD_TYPE_NAMES = {
    'value_type', 'size_type', 'difference_type', 'reference', 'const_reference', 'pointer', 'const_pointer',
    'iterator', 'const_iterator', 'reverse_iterator', 'const_reverse_iterator', 'iterator_category', 'iterator_concept',
    'element_type', 'key_type', 'mapped_type', 'allocator_type', 'hasher', 'key_equal', 'key_compare', 'value_compare',
    'is_transparent', 'char_type', 'traits_type', 'int_type', 'pos_type', 'off_type', 'promise_type', 'type',
    'result_type', 'argument_type', 'first_type', 'second_type', 'propagate_on_container_move_assignment',
    'propagate_on_container_copy_assignment', 'propagate_on_container_swap', 'is_always_equal', 'handle_type',
}
STD_FUNCTION_NAMES = {
    'begin', 'end', 'cbegin', 'cend', 'rbegin', 'rend', 'crbegin', 'crend', 'size', 'ssize', 'empty', 'data', 'swap',
    'get', 'hash', 'allocate', 'deallocate', 'max_size', 'select_on_container_copy_construction', 'push_back',
    'push_front', 'emplace_back', 'insert', 'reserve', 'resize', 'clear', 'front', 'back', 'await_ready',
    'await_suspend', 'await_resume', 'get_return_object', 'initial_suspend', 'final_suspend', 'return_value',
    'return_void', 'yield_value', 'unhandled_exception', 'main', 'wmain', 'WinMain', 'wWinMain', 'DllMain',
}
# Namespaces of std and third-party libraries, which the engine reopens only to specialize their templates.
FOREIGN_NAMESPACES = {'std', 'YAML', 'ImGui', 'nvrhi', 'fmt', 'glm', 'nlohmann', 'tinygltf', 'testing', 'tracy',
                      'Microsoft', 'DirectX', 'winrt'}
# Macros whose names a third-party header or the platform reads: they keep those names.
FOREIGN_MACROS = re.compile(
    r'^(_[A-Za-z0-9_]*|NOMINMAX|WIN32_LEAN_AND_MEAN|VC_EXTRALEAN|NO[A-Z]+|UNICODE|WINVER|NTDDI_[A-Z0-9_]+|OEMRESOURCE'
    r'|STRICT|STB[A-Z0-9_]*|IMGUI_[A-Z0-9_]+|IMPLOT_[A-Z0-9_]+|VULKAN_HPP_[A-Z0-9_]+|VK_[A-Z0-9_]+|CGLTF_[A-Z0-9_]+'
    r'|TINYGLTF_[A-Z0-9_]+|GLM_[A-Z0-9_]+|JSON_[A-Z0-9_]+|YAML_CPP_[A-Z0-9_]+|NVRHI_[A-Z0-9_]+|D3D12_[A-Z0-9_]+'
    r'|DSTORAGE_[A-Z0-9_]+|USE_PIX|PIX_[A-Z0-9_]+|TRACY_[A-Z0-9_]+|FMT_[A-Z0-9_]+|SPDLOG_[A-Z0-9_]+|ASSIMP_[A-Z0-9_]+'
    r'|GTEST_[A-Z0-9_]+|DOCTEST_[A-Z0-9_]+)$')
OWNING_MEMBER = re.compile(r'\b(unique_ptr|UniquePtr|mutex|shared_mutex|recursive_mutex|timed_mutex|atomic|atomic_flag'
                           r'|condition_variable|condition_variable_any|thread|jthread)\b')

PASCAL = re.compile(r'^[A-Z][A-Za-z0-9]*$')
LOWER_CAMEL = re.compile(r'^[a-z][A-Za-z0-9]*$')
NAMESPACE = re.compile(r'^[a-z][a-z0-9_]*$')
MACRO = re.compile(r'^FRT_[A-Z0-9_]+$')
SUPPRESS = b'NOLINT(naming)'
SUPPRESS_NEXT = b'NOLINTNEXTLINE(naming)'


class StyleError(Exception):
    """A tool could not run: exit 2, with this said."""


@contextlib.contextmanager
def scratch_folder(parent=None):
    """A folder for as long as it is used. A file in it that cannot be deleted then (a virus scanner reads each new one)
    goes with the folder's parent, or stays in the temporary files: no reason to fail."""
    folder = tempfile.mkdtemp(prefix='frt-style-', dir=parent)
    try:
        yield Path(folder)
    finally:
        shutil.rmtree(folder, ignore_errors=True)


# ----------------------------------------------------------------------------------------------------------------------
# The tools' virtual environment
# ----------------------------------------------------------------------------------------------------------------------

def tools_dir():
    override = os.environ.get('FRT_STYLE_TOOLS_DIR')
    if override:
        return Path(override)
    local = os.environ.get('LOCALAPPDATA')
    base = Path(local) / 'FRTEngine' if local else Path(os.environ.get('XDG_CACHE_HOME') or Path.home() / '.cache') / 'FRTEngine'
    key = hashlib.sha256('\n'.join(PINS).encode()).hexdigest()[:10]
    return base / 'StyleTools' / f'py{sys.version_info[0]}{sys.version_info[1]}-{key}'


def tools_python(venv):
    return venv / ('Scripts/python.exe' if os.name == 'nt' else 'bin/python')


def tools_packages(venv):
    return venv / ('Lib/site-packages' if os.name == 'nt' else
                   f'lib/python{sys.version_info[0]}.{sys.version_info[1]}/site-packages')


def clang_format_exe():
    name = 'clang-format.exe' if os.name == 'nt' else 'clang-format'
    exe = tools_packages(tools_dir()) / 'clang_format/data/bin' / name
    if not exe.is_file():
        raise StyleError(f'the clang-format package has no {exe}')
    return exe


def load_tools():
    """Whether the installed tools load into this process. The environment is one of this Python's version, so they do,
    unless a Python of another architecture made it."""
    packages = str(tools_packages(tools_dir()))
    sys.path.insert(0, packages)
    try:
        import tree_sitter  # noqa: F401
        import tree_sitter_cpp  # noqa: F401
        return True
    except ImportError:
        sys.path.remove(packages)
        return False


def tools_stamp(venv):
    return venv / 'frt-style.txt'


def tools_ready():
    venv = tools_dir()
    stamp = tools_stamp(venv)
    return tools_python(venv).is_file() and stamp.is_file() and stamp.read_text(encoding='utf-8') == '\n'.join(PINS)


def lock_open_file(handle, bLock):
    """Locks the open file for this process, or lets go of it; False when another process holds it. The system lets go of
    it when the process ends, however it ends, so an install that was stopped (Claude Code ends a hook that takes too long,
    a person closes the window) leaves nothing the next one would wait for."""
    try:
        if os.name == 'nt':
            import msvcrt
            os.lseek(handle, 0, os.SEEK_SET)
            msvcrt.locking(handle, msvcrt.LK_NBLCK if bLock else msvcrt.LK_UNLCK, 1)
        else:
            import fcntl
            fcntl.flock(handle, fcntl.LOCK_EX | fcntl.LOCK_NB if bLock else fcntl.LOCK_UN)
        return True
    except OSError:
        return False


def ensure_tools():
    """The tools' Python, installing the pinned tools first when they are not there. One process installs at a time;
    the others wait for it (two commits in two worktrees at once)."""
    venv = tools_dir()
    if tools_ready():
        return tools_python(venv)
    venv.parent.mkdir(parents=True, exist_ok=True)
    lock = venv.with_name(venv.name + '.lock')
    deadline = time.time() + 600
    handle = os.open(str(lock), os.O_CREAT | os.O_RDWR)
    bLocked = False
    try:
        while not bLocked:
            bLocked = lock_open_file(handle, True)
            if not bLocked and time.time() > deadline:
                raise StyleError(f'another process has been installing the style tools for ten minutes ({lock})')
            if not bLocked:
                time.sleep(1)
        if tools_ready():
            return tools_python(venv)
        print(f'Style: installing {", ".join(PINS)} into {venv} (once)...', file=sys.stderr)
        for command in ([sys.executable, '-m', 'venv', '--clear', str(venv)],
                        [str(tools_python(venv)), '-m', 'pip', 'install', '--disable-pip-version-check', '--no-input',
                         '--quiet', *PINS]):
            result = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            if result.returncode != 0:
                tail = result.stdout.decode(errors='replace').strip().splitlines()[-3:]
                raise StyleError('could not install the style tools (' + ' '.join(command[:4]) + '): ' +
                                 ' / '.join(tail) + '. Offline? FRT.bat setup installs them once there is a network.')
        version = subprocess.run([str(clang_format_exe()), '--version'], stdout=subprocess.PIPE).stdout.decode()
        if f'version {CLANG_FORMAT_VERSION}' not in version:
            raise StyleError(f'clang-format is {version.strip()}, not {CLANG_FORMAT_VERSION} (Style.py pins it)')
        tools_stamp(venv).write_text('\n'.join(PINS), encoding='utf-8')
        return tools_python(venv)
    finally:
        # The file stays: were it removed, two processes could each lock a file of that name.
        if bLocked:
            lock_open_file(handle, False)
        os.close(handle)


# ----------------------------------------------------------------------------------------------------------------------
# git
# ----------------------------------------------------------------------------------------------------------------------

class Change:
    """One file a diff adds or changes: its path, the blobs before (None: it is new) and after, and its mode."""

    def __init__(self, path, old, new, mode):
        self.path = path
        self.old = old
        self.new = new
        self.mode = mode


class Git:
    """The repository: its top folder, whether it has a commit yet, and the commits a merge being made brings in."""

    def __init__(self, folder):
        # One process answers all three: HEAD comes last, as git stops at it in a repository without a commit.
        result = subprocess.run(['git', 'rev-parse', '--show-toplevel', '--git-path', 'MERGE_HEAD', 'HEAD', '--'],
                                cwd=folder or None, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        lines = result.stdout.decode().splitlines()
        if len(lines) < 2:
            raise StyleError('not in a git repository')
        self.top = Path(lines[0])
        self.bHead = result.returncode == 0
        merging = Path(folder or '.') / lines[1]
        self.merged = merging.read_text(encoding='ascii').split() if merging.is_file() else []

    def run(self, *args, data=None, ok=(0,)):
        result = subprocess.run(['git', '-c', 'core.quotepath=false', *args], cwd=self.top, input=data,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        if result.returncode not in ok:
            raise StyleError('git ' + ' '.join(args[:3]) + ' failed: ' + result.stderr.decode(errors='replace').strip())
        return result.stdout

    def has(self, rev):
        return subprocess.run(['git', 'rev-parse', '-q', '--verify', rev + '^{commit}'], cwd=self.top,
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0

    def merge_base(self, rev):
        return self.run('merge-base', rev, 'HEAD').decode().strip()

    def blobs(self, names):
        """{name: contents} of these blobs, all read by one process."""
        names = list(dict.fromkeys(names))
        output = self.run('cat-file', '--batch', data='\n'.join(names).encode() + b'\n') if names else b''
        found = {}
        at = 0
        for name in names:
            end = output.index(b'\n', at)
            header = output[at:end].split()
            if len(header) != 3 or header[1] != b'blob':
                raise StyleError(f'git cat-file has no blob {name}: ' + output[at:end].decode(errors='replace'))
            size = int(header[2])
            found[name] = output[end + 1:end + 1 + size]
            at = end + 1 + size + 1
        return found

    def changes(self, *args):
        """A Change for each regular file a diff adds or changes, renames followed (links and submodules left out)."""
        fields = self.run('diff', '--raw', '-z', '-M', '--no-abbrev', '--no-ext-diff', '--diff-filter=ACMR',
                          *args).split(b'\0')
        found = []
        i = 0
        while i < len(fields) - 1:
            _, mode, old, new, status = fields[i].decode().split(' ')
            bMoved = status[0] in 'RC'
            path = fields[i + (2 if bMoved else 1)].decode()
            i += 3 if bMoved else 2
            if mode in ('100644', '100755'):
                found.append(Change(path, None if status[0] == 'A' else old, new, mode))
        return found

    def stage(self, files, scratch):
        """Writes (path, mode, contents) of each file into the index."""
        names = []
        for number, (_, _, contents) in enumerate(files):
            names.append(Path(scratch) / f'staged-{number}')
            names[-1].write_bytes(contents)
        shas = self.run('hash-object', '-w', '--no-filters', '--stdin-paths',
                        data=''.join(f'{name.as_posix()}\n' for name in names).encode()).decode().split()
        entries = ''.join(f'{mode} {sha} 0\t{path}\0' for (path, mode, _), sha in zip(files, shas)).encode()
        self.run('update-index', '-z', '--index-info', data=entries)
        # git commit <paths> runs the hook on a temporary index (next-index-*.lock) and commits that, while the index
        # the clone keeps is the index.lock beside it, written before the hook: without the same entries there, the
        # clone would be left with the old layout staged, undoing the commit's.
        index = os.environ.get('GIT_INDEX_FILE', '')
        if Path(index).name.startswith('next-index-'):
            kept = Path(index).with_name('index.lock')
            if kept.is_file():
                subprocess.run(['git', 'update-index', '-z', '--index-info'], cwd=self.top, input=entries,
                               env=dict(os.environ, GIT_INDEX_FILE=str(kept)), stdout=subprocess.DEVNULL,
                               stderr=subprocess.DEVNULL)


def is_cpp(path):
    return path.lower().endswith(CPP_EXTENSIONS) and not EXCLUDED.search(path)


def to_lf(data):
    """The text with LF line ends, and whether it had CRLF ones (to give them back when writing a working file)."""
    if b'\r\n' in data:
        return data.replace(b'\r\n', b'\n'), True
    return data, False


def from_lf(data, bCrlf):
    return data.replace(b'\n', b'\r\n') if bCrlf else data


def line_count(data):
    return data.count(b'\n') + (1 if data and not data.endswith(b'\n') else 0)


HUNK = re.compile(rb'^@@ -\d+(?:,\d+)? \+(\d+)(?:,\d+)? @@')
DIFF_OF = re.compile(rb'^diff --git .*/(\d+)"?$', re.MULTILINE)
SHOWN_LINES = 40


class Difference:
    """What a text has that the one before it did not: its 1-based lines, and the diff to show for them."""

    def __init__(self, lines=(), shown=''):
        self.lines = set(lines)
        self.shown = shown


def compare(pairs, scratch):
    """The Difference of each (old, new) pair of texts, by one git process for all of them (its histogram diff, the one
    people read). An old of None: every line of new."""
    found = [Difference(range(1, line_count(new) + 1)) if old is None else Difference() for old, new in pairs]
    numbers = [number for number, (old, new) in enumerate(pairs) if old is not None and old != new]
    if not numbers:
        return found
    with scratch_folder(scratch) as folder:
        sides = [folder / name for name in ('old', 'new')]
        for index, side in enumerate(sides):
            side.mkdir()
            for number in numbers:
                (side / str(number)).write_bytes(pairs[number][index])
        result = subprocess.run(['git', '-c', 'core.autocrlf=false', '-c', 'core.safecrlf=false', 'diff', '--no-index',
                                 '--text', '--no-color', '--no-ext-diff', '--no-renames', '-U1',
                                 '--diff-algorithm=histogram', '--', *map(str, sides)],
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if result.returncode not in (0, 1):
        raise StyleError('git diff --no-index failed: ' + result.stderr.decode(errors='replace').strip())
    headers = list(DIFF_OF.finditer(result.stdout))
    for header, end in zip(headers, [h.start() for h in headers[1:]] + [len(result.stdout)]):
        found[int(header.group(1))] = read_difference(result.stdout[header.end():end])
    return found


def read_difference(diff):
    """The Difference one file's part of a unified diff tells."""
    lines = set()
    shown = []
    number = None
    for line in diff.split(b'\n'):
        hunk = HUNK.match(line)
        if hunk:
            number = int(hunk.group(1))
        elif number is None or line[:1] not in (b'+', b'-'):
            number = number + 1 if number is not None and line[:1] == b' ' else number
            continue
        elif line[:1] == b'+':
            lines.add(number)
            number += 1
        shown.append(line)
    head = ['    ' + line.decode('utf-8', errors='replace').replace('\t', '→   ') for line in shown[:SHOWN_LINES]]
    if len(shown) > SHOWN_LINES:
        head.append(f'    ... ({len(shown) - SHOWN_LINES} more lines)')
    return Difference(lines, '\n'.join(head))


def ranges(lines):
    result = []
    for line in sorted(lines):
        if result and line == result[-1][1] + 1:
            result[-1][1] = line
        else:
            result.append([line, line])
    return result


def describe_lines(lines):
    return ', '.join(f'{a}' if a == b else f'{a}-{b}' for a, b in ranges(lines))


# ----------------------------------------------------------------------------------------------------------------------
# What to check
# ----------------------------------------------------------------------------------------------------------------------

class Item:
    """One file to check: its text now and before the change, both with LF line ends (old is None when every line is
    new, or counts as new); whether all of it is laid out or only the lines old does not have; whether its names are
    judged; and where a fix goes: 'index', 'worktree' or None."""

    def __init__(self, path, old, new, write=None, mode=None, bWhole=False, bNames=True):
        self.path = path
        self.old = to_lf(old)[0] if old is not None else None
        self.new, self.bCrlf = to_lf(new)
        self.write = write
        self.mode = mode
        self.bWhole = bWhole or old is None
        self.bNames = bNames


def named_paths(git, paths):
    """The files named on the command line, as paths from the repository's top; None when none is."""
    if not paths:
        return None
    wanted = set()
    for given in paths:
        full = Path(given) if Path(given).is_absolute() else Path.cwd() / given
        try:
            wanted.add(full.resolve().relative_to(git.top.resolve()).as_posix())
        except ValueError:
            raise StyleError(f'{given} is not in this repository ({git.top})')
    return wanted


def collect(git, args):
    wanted = named_paths(git, args.paths)
    # An edit may leave the code half written (a brace open until the next one): only its lines are laid out then.
    bWhole = (bWholeFiles or args.whole) and not args.claude_hook

    def chosen(path):
        return bool(path) and is_cpp(path) and (wanted is None or path in wanted)

    def on_disk(path, old):
        return Item(path, None if args.whole else old, (git.top / path).read_bytes(), 'worktree', bWhole=bWhole)

    if args.all:
        tracked = git.run('ls-files', '-z').decode().split('\0')
        # No change here to tell the names it brings: until the rename pass, all are legacy, listed when asked for.
        return [Item(path, None, (git.top / path).read_bytes(), 'worktree', bNames=args.whole or not bLegacyNames)
                for path in tracked if chosen(path) and (git.top / path).is_file()]
    if args.staged:
        base = 'HEAD' if git.bHead else EMPTY_TREE
        if git.merged and not bWhole:
            return []
        changes = [change for change in git.changes('--cached', base, '--') if chosen(change.path)]
        # Of a merge commit, what the merge itself made: a file equal to one parent's is that parent's, checked by the
        # commits that wrote it. Its names came with the branches too.
        for head in git.merged:
            theirs = {change.path for change in git.changes('--cached', head, '--')}
            changes = [change for change in changes if change.path in theirs]
        write, bNames = 'index', not git.merged
    elif args.base:
        if not git.has(args.base):
            raise StyleError(f'--base={args.base} is not a commit here (a shallow clone? fetch more history)')
        changes = [change for change in git.changes(git.merge_base(args.base), 'HEAD', '--') if chosen(change.path)]
        write, bNames = None, True
    else:
        return collect_working_tree(git, wanted, chosen, on_disk, bWhole)
    blobs = git.blobs([blob for change in changes for blob in (change.old, change.new) if blob])
    return [Item(change.path, blobs[change.old] if change.old and not args.whole else None, blobs[change.new], write,
                 change.mode, bWhole, bNames) for change in changes]


def collect_working_tree(git, wanted, chosen, on_disk, bWhole):
    """The working tree against HEAD, untracked files whole; and each file named, changed or not, when whole files are
    checked."""
    # A few files named (the Claude Code hook names one): git looks at those alone, not at the whole tree. But a file
    # that is new there may be an old one renamed, which git sees only when it looks at both.
    only = [f':(literal){path}' for path in sorted(wanted)] if wanted is not None and len(wanted) <= 20 else []
    changes = []
    if git.bHead:
        changes = git.changes('HEAD', '--', *only)
        if only and any(change.old is None for change in changes):
            changes = git.changes('HEAD', '--')
    changes = [change for change in changes if chosen(change.path) and (git.top / change.path).is_file()]
    blobs = git.blobs([change.old for change in changes if change.old])
    items = [on_disk(change.path, blobs.get(change.old)) for change in changes]
    listed = {item.path for item in items}
    others = git.run('ls-files', '-z', '--others', '--exclude-standard', '--', *only) + (
        b'' if git.bHead else git.run('ls-files', '-z', '--cached'))
    for path in others.decode().split('\0'):
        if chosen(path) and path not in listed and (git.top / path).is_file():
            items.append(on_disk(path, None))
            listed.add(path)
    if bWhole and wanted is not None:
        items += [on_disk(path, (git.top / path).read_bytes()) for path in sorted(wanted - listed)
                  if chosen(path) and (git.top / path).is_file()]
    return items


# ----------------------------------------------------------------------------------------------------------------------
# Parsing (tree-sitter), with the macros it cannot read blanked out first
# ----------------------------------------------------------------------------------------------------------------------

# Macros that say something about a declaration (export, qualifiers, Windows' calling conventions and annotations), or
# stand alone on a line (FRT_GPU_NAMESPACE_END); and the class of a pointer to a member (`bool SWeapon::*`).
NOISE = re.compile(rb'(?<!#define )\b(?=[A-Z_])(?:[A-Z][A-Z0-9_]*_API|FRT_[A-Z0-9_]+(?=[ \t]+[A-Za-z_~])'
                   rb'|FRT_LIFETIMEBOUND|STDMETHODCALLTYPE|STDAPICALLTYPE|WINAPI|APIENTRY|CALLBACK|VKAPI_ATTR'
                   rb'|VKAPI_CALL|_ACRTIMP|__(?:stdcall|cdecl|fastcall|vectorcall)|_(?:In|Out|Inout|Outptr)_(?:opt_)?'
                   rb'|_Printf_format_string_)\b'
                   rb'|^[ \t]*(?:NAMESPACE_)?FRT_[A-Z0-9_]+[ \t]*$|^[A-Z][A-Z0-9]*_[A-Z0-9_]+[ \t]*$(?=\n\s*\n)',
                   re.MULTILINE)
MEANS = {b'FRT_GPU_CONST': b'constexpr'}    # what one of them says that the naming rules ask for
MEMBER_POINTER = re.compile(rb'(?:\b[A-Za-z_]\w*::)+(?=\*)')
EMPTY_BRACES = re.compile(rb'=[ \t]*\{[ \t]*\}')
MACRO_STATEMENT = re.compile(rb'(?:^|(?<=[{};]))[ \t]*([A-Z][A-Z0-9_]{2,}|frt_assert)[ \t]*\(', re.MULTILINE)
PARENTHESES = re.compile(rb'[()]')
NEXT = re.compile(rb'\s*')
GOES_ON = re.compile(rb'(?!//|/\*)[^\w{}#\[~\s]')
SYNTHETIC_FUNCTION = b'__frt_macro'


def blank(data):
    return bytes(c if c == 10 else 32 for c in data)


def prepare(data):
    """The source as tree-sitter can read it, byte for byte the same length, so offsets and lines hold for the real
    text: NOISE and MEMBER_POINTER blanked; `= {}` (a default argument tree-sitter misreads) made `= 0`; a call of a
    macro that is a statement without a `;` (FRT_FIELD(...), first on its line or in a body) blanked, and one followed
    by a body (TEST(Suite, Name) { ... }) made a function header, so the body parses as a function."""
    out = NOISE.sub(lambda m: MEANS.get(m.group(0), b'').ljust(len(m.group(0))), data)
    if b'::*' in out:
        out = MEMBER_POINTER.sub(lambda m: b' ' * len(m.group(0)), out)
    out = bytearray(EMPTY_BRACES.sub(lambda m: b'=' + b' ' * (len(m.group(0)) - 2) + b'0', out))
    for match in MACRO_STATEMENT.finditer(bytes(out)):
        start = match.start(1)
        depth = 1
        for parenthesis in PARENTHESES.finditer(out, match.end()):
            depth += 1 if parenthesis.group() == b'(' else -1
            if depth == 0:
                break
        if depth:
            continue
        end = parenthesis.end()
        # What comes next, on its line and below it: an operator goes on with the call (EXPECT_EQ(A, B) << "why").
        after = NEXT.match(out, end).end()
        if GOES_ON.match(out, after):
            continue
        header = b'void ' + SYNTHETIC_FUNCTION + b'()'
        if out[after:after + 1] == b'{' and end - start >= len(header) and b'\n' not in out[start:end]:
            out[start:end] = header + b' ' * (end - start - len(header))
        else:
            out[start:end] = blank(bytes(out[start:end]))
    return bytes(out)


class Parser:
    def __init__(self):
        import tree_sitter
        import tree_sitter_cpp
        self.parser = tree_sitter.Parser(tree_sitter.Language(tree_sitter_cpp.language()))

    def parse(self, data):
        return self.parser.parse(prepare(data))


QUERIES = {}


def find(tree, *kinds):
    """The nodes of these kinds in the tree, in the order of the source, an outer one before those in it."""
    import tree_sitter
    if kinds not in QUERIES:
        QUERIES[kinds] = tree_sitter.Query(tree.language, '[' + ' '.join(f'({kind})' for kind in kinds) + '] @node')
    return tree_sitter.QueryCursor(QUERIES[kinds]).captures(tree.root_node).get('node', [])


def in_error(node):
    """Inside a part tree-sitter could not read."""
    parent = node.parent
    while parent is not None:
        if parent.type == 'ERROR':
            return True
        parent = parent.parent
    return False


def broken(node):
    """Inside or around a part tree-sitter could not read: nothing about it is reported or changed."""
    return node.has_error or in_error(node)


def text(node):
    return node.text.decode('utf-8', errors='replace')


def row(node):
    return node.start_point[0] + 1


def function_declarator(node):
    """The function_declarator a declaration's declarator holds (through pointer and reference return types)."""
    current = node.child_by_field_name('declarator')
    while current is not None:
        if current.type == 'function_declarator':
            return current
        if current.type in ('pointer_declarator', 'reference_declarator', 'parenthesized_declarator',
                            'attributed_declarator'):
            inner = current.child_by_field_name('declarator')
            if inner is None:
                inner = next((c for c in current.named_children if c.type.endswith('declarator')), None)
            current = inner
            continue
        return None
    return None


def declared_name(declarator):
    """The identifier a (possibly nested) declarator declares, or None."""
    current = declarator
    while current is not None:
        if current.type in ('identifier', 'field_identifier', 'type_identifier'):
            return current
        if current.type in ('init_declarator', 'pointer_declarator', 'reference_declarator', 'array_declarator',
                            'parenthesized_declarator', 'attributed_declarator', 'bitfield_clause'):
            inner = current.child_by_field_name('declarator')
            if inner is None:
                inner = next((c for c in current.named_children
                              if c.type.endswith('declarator') or c.type in ('identifier', 'field_identifier')), None)
            current = inner
            continue
        return None
    return None


def specifiers(node):
    """The keywords of a declaration: storage, qualifiers, virtual."""
    words = set()
    for child in node.children:
        if child.type in ('storage_class_specifier', 'type_qualifier'):
            words.add(text(child))
        elif child.type in ('virtual', 'static', 'const', 'constexpr', 'inline', 'extern', 'thread_local'):
            words.add(child.type)
    return words


# ----------------------------------------------------------------------------------------------------------------------
# 1. `virtual` beside `override`
# ----------------------------------------------------------------------------------------------------------------------

def touches(changed, first, last):
    """Whether any of the lines first to last (1-based) is among the changed ones; changed is None for all of them."""
    return changed is None or any(line in changed for line in range(first, last + 1))


def add_virtual(data, tree, changed):
    edits = []
    for word in find(tree, 'virtual_specifier'):
        declarator = word.parent
        if text(word) != 'override' or declarator is None or declarator.type != 'function_declarator':
            continue
        node = declarator.parent
        while node is not None and node.type.endswith('_declarator'):
            node = node.parent
        if node is None or node.type not in ('field_declaration', 'function_definition', 'declaration'):
            continue
        scope = node.parent
        while scope is not None and scope.type.startswith('preproc_'):
            scope = scope.parent  # under an #if in the class
        # Its head has to be read right, not its body.
        head = [c for c in node.children if c.type != 'compound_statement']
        if scope is None or scope.type != 'field_declaration_list' or in_error(node) or any(c.has_error for c in head):
            continue
        if not touches(changed, row(declarator), row(declarator)) or any(c.type == 'virtual' for c in node.children):
            continue
        first = next((c for c in node.children if c.type not in ('attribute_declaration', 'comment')), None)
        if first is not None and not cut_off(node):
            edits.append(first.start_byte)
    for offset in sorted(edits, reverse=True):
        data = data[:offset] + b'virtual ' + data[offset:]
    return data


def cut_off(node):
    """Whether a declaration begins further up than tree-sitter says. It may go on after a macro it does not know by
    ending a declaration there: `HRESULT SOME_CALL Run () override { ... }` is then a field SOME_CALL of type HRESULT,
    its `;` missing, and a function Run without a type; `virtual` before that Run does not compile."""
    before = node.prev_sibling
    while before is not None and before.type == 'comment':
        before = before.prev_sibling
    return before is not None and (before.type == 'ERROR' or bool(before.children) and before.children[-1].is_missing)


# ----------------------------------------------------------------------------------------------------------------------
# 2. clang-format
# ----------------------------------------------------------------------------------------------------------------------

# What can hold a line end or a comment's or a string's beginning: comments, raw strings, strings, characters.
COMMENT = rb'//(?:\\\n|[^\n])*|/\*.*?(?:\*/|\Z)'
LITERAL = (rb'(?<![0-9A-Za-z_])(?:u8|[uUL])?R"([^()\\\s]{0,16})\(.*?\)\1"'
           rb'|(?:(?<![0-9A-Za-z_])(?:u8|[uUL]))?"(?:\\.|[^"\\\n])*"'
           rb"|(?<![0-9A-Za-z_])(?:u8|[uUL])?'(?:\\.|[^'\\\n])+'")
TOKENS = re.compile(COMMENT + rb'|' + LITERAL, re.DOTALL)
FORMAT_SWITCH = re.compile(rb'(?://|/\*)\s*clang-format (off|on)\b')

NUMBER = rb"\.?[0-9](?:'[0-9A-Za-z_]|[eEpP][+-]|[0-9A-Za-z_.])*"
# The signs a blank would part into others. Not `>>`: it may close two templates, with a blank in it or without.
SIGN = rb'<=>|<<=?|->\*?|\.\.\.|\.\*|::|\+\+|--|&&|\|\||##|[-+*/%^&|=!<>]='
PIECES = re.compile(COMMENT + rb'|(?:' + LITERAL + rb')[0-9A-Za-z_]*|\\\n|\n|' + NUMBER + rb'|[0-9A-Za-z_\x80-\xff]+|'
                    + SIGN + rb'|\S', re.DOTALL)
MAY_ADD = (b'virtual', b'{', b'}')      # what the layout steps write: add_virtual, and InsertBraces around one-line bodies


def pieces_of(data):
    """What a text says, without how it is laid out: its words, signs and literals, its comments without the blanks in
    them, and where each directive ends; and at which byte each of them begins."""
    pieces, starts = [], []
    bFirst, bDirective = True, False        # on its line; the line is a directive's
    end = 0
    for match in PIECES.finditer(data):
        piece = match.group(0)
        if piece == b'\\\n':
            continue
        if piece == b'\n':
            bFirst = True
            if not bDirective:
                continue
            bDirective = False
        elif piece.startswith((b'//', b'/*')):
            piece = b''.join(piece.replace(b'\\\n', b'').split())
        else:
            if bDirective and piece == b'(' and match.start() == end and pieces[-3:-1] == [b'#', b'define']:
                piece = b'define('      # its parameters, which behind a blank would be its body
            bDirective = bDirective or bFirst and piece == b'#'
            bFirst = False
        pieces.append(piece)
        starts.append(match.start())
        end = match.end()
    if bDirective:
        pieces.append(b'\n')       # the last line ends its directive too
        starts.append(len(data))
    return pieces, starts


def lost(old, new):
    """The first line (1-based) of old that new no longer says, None when it says all of it. A layout step may move the
    white space between the pieces and add those of MAY_ADD, nothing else: whatever goes wrong in one, or in
    clang-format, no file is written that means something else."""
    pieces, starts = pieces_of(old)
    now, _ = pieces_of(new)
    at = braces = 0
    for piece in now:
        if at < len(pieces) and piece == pieces[at]:
            at += 1
        elif piece in MAY_ADD:
            braces += (piece == b'{') - (piece == b'}')
        else:
            break
    else:
        if at == len(pieces) and braces == 0:
            return None
    return old.count(b'\n', 0, starts[min(at, len(starts) - 1)] if starts else 0) + 1


def closed_lines(data):
    """The 0-based lines that begin inside a string or a comment, or where clang-format is switched off: text that is
    not laid out."""
    found = set()
    off = None
    line = at = 0
    for match in TOKENS.finditer(data):
        first = line + data.count(b'\n', at, match.start())
        line = first + match.group(0).count(b'\n')
        at = match.end()
        found.update(range(first + 1, line + 1))
        switch = FORMAT_SWITCH.match(match.group(0))
        if switch and switch.group(1) == b'off':
            off = first if off is None else off
        elif switch and off is not None:
            found.update(range(off, line + 1))
            off = None
    if off is not None:
        found.update(range(off, data.count(b'\n') + 1))
    return found


def spliced_lines(data):
    """The 0-based lines a backslash joins with another: a macro's. clang-format lays them out, but where it breaks one a
    backslash has to stand, so Style.py's own steps leave them alone."""
    lines = data.split(b'\n') if b'\\\n' in data else ()
    return {number + n for number, line in enumerate(lines) if line.endswith(b'\\') for n in (0, 1)}


def true_comment_columns(data, changed):
    """data with the whitespace before some comments spelled another way, their columns the same.

    A comment on a line of its own, below a line that ends in one, goes on with that one or belongs to the code after
    it. clang-format tells by where it stands: at the column of the next line's code, or one indent further in, it is
    that code's, and stays there; else it is aligned with the comment above. But it counts a tab as one column there
    (WhitespaceManager::alignTrailingComments). So a comment aligned at three tabs and a space passes for one that
    stands one indent in from the `}` below, and is moved there; the next run finds it there and moves it back. And one
    that does stand one indent in from the `}` does not pass, and is moved beside the comment above. Behind the
    whitespace of the next code, then spaces, a comment is as many characters further in as it is columns."""
    lines = data.split(b'\n')
    if not any(miscounted(lines, None)):
        return data
    for index, below, further in miscounted(lines, closed_lines(data)):
        if not touches(changed, index + 1, index + 1):
            continue
        spelled = [below + b' ' * further]
        if further < 0:
            # Further out than the next code, which clang-format never leaves: any spelling that does not pass will do.
            column = len(below.expandtabs(TAB_WIDTH)) + further
            spelled = [b'\t' * tabs + b' ' * (column - tabs * TAB_WIDTH) for tabs in range(column // TAB_WIDTH, -1, -1)]
        for indent in spelled:
            if (len(indent) - len(below) in (0, INDENT_WIDTH)) == (further in (0, INDENT_WIDTH)):
                lines[index] = indent + lines[index].lstrip(b' \t')
                break
    return b'\n'.join(lines)


def miscounted(lines, closed):
    """The comments on lines of their own that stand where clang-format, counting characters, takes them for the next
    code's and they are not, or the other way round: (0-based line, the whitespace before the next code, how many
    columns further in than it), from the last line up. closed is closed_lines(), or None for a quick look, which knows
    a comment of several lines by how it ends."""
    below = None
    bInside = False
    for index in range(len(lines) - 1, -1, -1):
        code = lines[index].lstrip(b' \t')
        if closed is None:
            bInside = b'/*' not in code and (bInside or code.rstrip().endswith(b'*/'))
        if not code or (bInside if closed is None else index in closed):
            continue
        indent = lines[index][:len(lines[index]) - len(code)]
        bBlock = code.startswith(b'/*') and (b'*/' not in code or code.rstrip().endswith(b'*/'))
        if not code.startswith(b'//') and not bBlock:
            below = indent
        elif below is not None and indent != below and (b'\t' in indent or b'\t' in below):
            further = len(indent.expandtabs(TAB_WIDTH)) - len(below.expandtabs(TAB_WIDTH))
            if (further in (0, INDENT_WIDTH)) != (len(indent) - len(below) in (0, INDENT_WIDTH)):
                yield index, below, further


# A braced list that breaks right after its `{`, for a quick look before the tree is asked.
BREAKS_AFTER_BRACE = re.compile(rb'\{[ \t]*(?://[^\n]*|/\*[^\n]*?\*/[ \t]*)?\n')
MADE_COLUMN = re.compile(rb'[^\s/]  +[^\s/]')     # more than one blank within a row
STAND_IN = 70     # characters: no two fit on one line
ROW = re.compile(rb'(?m)^([ \t]*)FrtRow(\d+)x_*,|FrtRow(\d+)x_*,')
LAST = re.compile(rb',\s*FrtLast(\d+)x_*,')


def stand_in(kind, number):
    return b'%s%dx' % (kind, number) + b'_' * (STAND_IN - len(kind) - len(str(number)) - 1) + b','


def spaces(width):
    return b'\t' * (width // TAB_WIDTH) + b' ' * (width % TAB_WIDTH)


def columns(line):
    return len(line.expandtabs(TAB_WIDTH))


class Rows:
    """The rows of a text's braced lists, kept while clang-format lays the text out.

    The rows of a list that breaks right after its `{` are its author's: they say what clang-format cannot know (the three
    indices of a triangle, one case and what it must give). It packs such a list anew or, when a comma ends it, gives each
    element a line of its own. So a list with several elements on a line, with columns made by hand or with comments behind
    its rows is put away row by row: each is one name for clang-format, which places it and the closing brace. Then the
    row stands there again with its own blanks in it, in two lines if it is wider than the limit. Any other list, of one
    element to a line, gets a comma behind the last for that time, which makes clang-format keep it so. An element that
    needs more than a line is clang-format's, with all of its list if that has several elements on a line; and so is a
    list with a directive in it."""

    def __init__(self, data, tree, changed):
        self.kept = []      # (the whitespace the stand-in is written behind, the row's own, the row in pieces, its comment)
        self.lines = data.split(b'\n')
        closed = closed_lines(data)
        spliced = spliced_lines(data)
        lasts = []
        stand_ins = []
        for node in find(tree, 'initializer_list', 'enumerator_list'):
            opening, closing = node.children[0], node.children[-1]
            inside = node.children[1:-1]
            items = [c for c in inside if c.type not in (',', 'comment')]
            if (node.has_error or opening.type != '{' or closing.type != '}' or not items
                    or items[0].start_point[0] == opening.start_point[0] or opening.start_point[0] in spliced
                    or any(c.type.startswith(('preproc', '#')) for c in inside)):
                continue
            code = {}       # where the code of a row ends, by its line
            for part in inside:
                if part.type != 'comment':
                    code[part.end_point[0]] = part.end_point[1]
            # The list's own indentation: where its elements stand, or, with a comment before each of them, those.
            indents = ([self.before(c) for c in items if not self.before(c).strip()]
                       or [self.before(c) for c in inside if not self.before(c).strip()])
            if not indents:
                continue
            indent = min(indents, key=columns)
            tall = {n for c in inside if c.start_point[0] != c.end_point[0]
                    or c.type != 'comment' and columns(indent) + c.end_byte - c.start_byte >= COLUMN_LIMIT
                    for n in range(c.start_point[0], c.end_point[0] + 1)}
            tall.update(closed.intersection(range(opening.start_point[0], closing.start_point[0] + 1)))
            rows = range(opening.start_point[0] + 1, closing.start_point[0] + 1)
            if all(not self.before(c).strip() for c in items):
                bComments = node.type == 'initializer_list' and any(
                    c.type == 'comment' and self.before(c).strip() for c in inside)
                bKeep = bComments or any(MADE_COLUMN.search(self.lines[n][:end].strip()) for n, end in code.items())
                rows = [n for n in rows if n not in tall and (n in code or not tall)] if bKeep else []
                bComma = any(c.type == ',' and c.start_byte > items[-1].start_byte for c in inside)
                if not bComma and items[-1].start_point[0] not in rows:
                    lasts.append(items[-1].end_point)
            elif tall:
                continue
            for number in rows:
                bLast = number == closing.start_point[0]
                line = self.lines[number][:closing.start_point[1] if bLast else None]
                row = line.strip()
                if not row:
                    continue
                # A row no change touches stays as it is; the others can be broken before each of their elements.
                blanks = line[:line.index(row)]
                bTouched = touches(changed, number + 1, number + 1)
                cuts = [c.start_point[1] - len(blanks) for c in items if c.start_point[0] == number][1:] if bTouched else []
                gap = line[len(blanks) + len(row):] if bLast or not bTouched else b''
                stand_ins.append((number, len(line), indent + stand_in(b'FrtRow', len(self.kept)) + gap))
                self.kept.append((indent, blanks, [row[a:b] for a, b in zip([0, *cuts], [*cuts, len(row)])],
                                  len(blanks) + len(row) - code.get(number, 0)))
        # From the end of a line to its beginning: two lists can end on one, and a row can stand before them.
        for count, (number, at) in enumerate(sorted(lasts, reverse=True)):
            line = self.lines[number]
            self.lines[number] = line[:at] + b', ' + stand_in(b'FrtLast', count) + line[at:]
        for number, end, text in stand_ins:
            self.lines[number] = text + self.lines[number][end:]
        self.bLasts = bool(lasts)
        self.text = b'\n'.join(self.lines)

    def before(self, node):
        return self.lines[node.start_point[0]][:node.start_point[1]]

    def put_back(self, data):
        def row(match):
            if match.group(3) is not None:
                return b''.join(self.kept[int(match.group(3))][2])
            now = match.group(1)
            indent, blanks, pieces, comment = self.kept[int(match.group(2))]
            if now != indent:
                blanks = spaces(columns(now) + max(0, columns(blanks) - columns(indent)))
            rows = [blanks + pieces[0]]
            for number, piece in enumerate(pieces[1:], 2):
                code = rows[-1] + piece
                if number == len(pieces) and comment > 0:
                    code = code[:-comment]
                if columns(code.rstrip()) <= COLUMN_LIMIT:
                    rows[-1] += piece
                else:
                    rows[-1] = rows[-1].rstrip()
                    rows.append(blanks + piece)
            return b'\n'.join(rows)
        if self.bLasts:
            data = LAST.sub(b'', data)
        return ROW.sub(row, data) if self.kept else data


class ClangFormat:
    def __init__(self, top, scratch):
        self.exe = clang_format_exe()
        self.top = top
        self.scratch = scratch
        self.styles = {}

    def style_file(self, path):
        """The .clang-format nearest to the file, up to the repository's top; the engine's where there is none."""
        folder = (self.top / path).parent
        if folder not in self.styles:
            within = [folder, *folder.parents][:len(Path(path).parts)]
            found = (place / name for place in within for name in ('.clang-format', '_clang-format'))
            self.styles[folder] = next((file for file in found if file.is_file()), ENGINE_ROOT / '.clang-format')
        return self.styles[folder]

    def run(self, style, *args, data=None):
        command = [str(self.exe), f'--style=file:{style}', '--fallback-style=none', '--sort-includes=0', *args]
        return subprocess.run(command, input=data, stdout=subprocess.PIPE, stderr=subprocess.PIPE)

    def format(self, files):
        """The layout of each (path, text, changed lines or None for all): the whole files by one process."""
        results = [true_comment_columns(data, changed) for _, data, changed in files]
        for number, (path, _, changed) in enumerate(files):
            if changed is not None:
                results[number] = self.format_lines(results[number], path, changed)
        whole = [number for number, (_, _, changed) in enumerate(files) if changed is None]
        by_style = {}
        for number in whole:
            by_style.setdefault(self.style_file(files[number][0]), []).append(number)
        if whole:
            with scratch_folder(self.scratch) as folder:
                for style, numbers in by_style.items():
                    self.format_whole(style, numbers, files, results, folder)
        return results

    def format_whole(self, style, numbers, files, results, folder):
        # Named .cpp whatever they are: what a header holds can make clang-format take it for Objective-C, and stop.
        copies = {number: folder / f'{number}.cpp' for number in numbers}
        for number, copy in copies.items():
            copy.write_bytes(results[number])
        listing = folder / 'files.txt'
        listing.write_text(''.join(f'{copy.as_posix()}\n' for copy in copies.values()), encoding='utf-8')
        result = self.run(style, '-i', f'--files={listing}')
        if result.returncode != 0:
            said = result.stderr.decode(errors='replace').strip()
            for number, copy in copies.items():
                said = said.replace(str(copy), files[number][0]).replace(copy.as_posix(), files[number][0])
            raise StyleError(f'clang-format failed: {said}')
        for number, copy in copies.items():
            results[number] = copy.read_bytes()

    def format_lines(self, data, path, lines):
        """data with the given lines laid out; bottom chunk first, so the lines of the chunks above stay put."""
        chunks = ranges(lines)
        style = self.style_file(path)
        for index in range(len(chunks), 0, -200):
            part = chunks[max(0, index - 200):index]
            result = self.run(style, f'--assume-filename={(self.top / path).with_suffix(".cpp")}',
                              *[f'--lines={a}:{b}' for a, b in part], data=data)
            if result.returncode != 0:
                raise StyleError(f'clang-format failed on {path}: ' + result.stderr.decode(errors='replace').strip())
            data = result.stdout
        return data


# ----------------------------------------------------------------------------------------------------------------------
# 3. What clang-format wraps as no one here would; two blank lines around a class definition and a namespace
# ----------------------------------------------------------------------------------------------------------------------

ONE_TO_A_LINE = ('initializer_pair', 'initializer_list', 'compound_literal_expression')    # elements of a braced list


def indentation(line):
    return line[:len(line) - len(line.lstrip(b' \t'))]


def replaced(data, edits):
    """The text with (start, end, new text) put in; none of them may overlap."""
    for start, end, new in sorted(edits, reverse=True):
        data = data[:start] + new + data[end:]
    return data


def wrapped_conditionals(data, tree, changed):
    """In a conditional expression of more than one line `?` and `:` both lead theirs, one tab in; in a chain of them
    (`a ? b : c ? d : e`) each `:` does. clang-format aligns the `:` with a `?` far to the right."""
    lines = data.split(b'\n')
    edits = []
    done = 0
    for node in sorted(find(tree, 'conditional_expression'), key=lambda n: (n.start_byte, -n.end_byte)):
        first, last = node.start_point[0], node.end_point[0]
        if node.start_byte < done or first == last or node.has_error or not touches(changed, first + 1, last + 1):
            continue
        done = node.end_byte
        chain = [node]
        while chain[-1].children[-1].type == 'conditional_expression':
            chain.append(chain[-1].children[-1])
        indent = indentation(lines[first]) + b'\t'
        for operator in (c for link in chain for c in link.children if c.type in ('?', ':')):
            before = data[:operator.start_byte].rstrip()
            bStays = operator.type == '?' and len(chain) > 1 and b'\n' not in data[len(before):operator.start_byte]
            edits.append((len(before), operator.start_byte, b' ' if bStays else b'\n' + indent))
            value = operator.next_sibling
            if value.start_point[0] != value.end_point[0] and value.type != 'conditional_expression' and not bStays:
                # It had less room behind the condition.
                after = data[value.end_byte:data.index(b'\n', value.end_byte)] if operator.type == ':' else b''
                one = on_one_line(data[value.start_byte:value.end_byte])
                if one is not None and columns(indent + b'? ' + one + after) <= COLUMN_LIMIT:
                    edits.append((value.start_byte, value.end_byte, one))
    return replaced(data, edits)


def on_one_line(code):
    """Code that clang-format wrapped, unwrapped; None if a line of it has to end where it does."""
    if re.search(rb'//|/\*|R"|\\\n|[{;]\n|\n[ \t]*#', code):
        return None
    return re.sub(rb'\n[ \t]*', b' ', re.sub(rb'(?<=[(\[<])\n[ \t]*|\n[ \t]*(?=\.|->)', b'', code))


def wrapped_lists(data, tree, changed):
    """A braced list that does not fit behind its `{` begins below it: elements with a name and those that are lists stand
    one to a line, others as many to a line as fit. clang-format goes on under the first element, far to the right. From
    then on the list has rows, which stay (class Rows). The two braces of `{ {` stay together when what is in them begins
    below."""
    lines = data.split(b'\n')
    edits = []
    done = 0
    for node in sorted(find(tree, 'initializer_list'), key=lambda n: n.start_byte):
        opening, closing = node.children[0], node.children[-1]
        items = [c for c in node.children[1:-1] if c.type not in (',', 'comment')]
        first, last = node.start_point[0], node.end_point[0]
        if (node.start_byte < done or first == last or not items or items[0].start_point[0] != first or node.has_error
                or any(c.type.startswith(('preproc', '#')) for c in node.children)
                or len(items) == 1 and lines[first].endswith(b'{') or not touches(changed, first + 1, last + 1)):
            continue
        done = node.end_byte    # those in it are the next pass's: they may fit then
        outer = indentation(lines[first])
        if any(c.type == 'comment' for c in node.children):
            rows = data[opening.end_byte:closing.start_byte].strip()
            if closed_lines(rows):
                continue        # a string or a comment of several lines, whose blanks are its own
            rows = rows.split(b'\n')
        else:
            starts = [c.start_byte for c in items]
            rows = [data[a:b].strip() for a, b in zip(starts, [*starts[1:], closing.start_byte])]
            if not any(b'\n' in row for row in rows) and not any(c.type in ONE_TO_A_LINE for c in items):
                pieces, rows = rows, rows[:1]
                for piece in pieces[1:]:
                    if columns(outer + b'\t' + rows[-1] + b' ' + piece) <= COLUMN_LIMIT:
                        rows[-1] += b' ' + piece
                    else:
                        rows.append(piece)
        edits.append((opening.end_byte, closing.start_byte,
                      b''.join(b'\n' + outer + b'\t' + row.strip() for row in rows) + b'\n' + outer))
    return replaced(data, edits)


def wrapped_lambdas(data, tree, changed):
    """Where clang-format breaks a line no one would: a lambda's body alone on the line below its head
    (`{ return x; }`) gets three lines, and what stands before such a body (the call, its other arguments, the lambda's
    head) one line where it fits, as does the beginning of a condition: clang-format breaks after the parenthesis of
    whatever goes on below."""
    lines = data.split(b'\n')
    for node in sorted(find(tree, 'lambda_expression', 'condition_clause'), key=lambda n: n.start_byte, reverse=True):
        if node.type == 'condition_clause':
            join(lines, node.start_point[0] + 1, {node.start_point}, changed)
            continue
        body = node.child_by_field_name('body')
        (number, opening), (last, end) = body.start_point, body.end_point
        if body.has_error or lines[number][:opening].strip():
            continue
        if number == last and touches(changed, number + 1, number + 1) and any(
                c.type not in ('{', '}', 'comment') for c in body.children):
            line, indent = lines[number], lines[number][:opening]
            lines[number:number + 1] = [indent + b'{', indent + b'\t' + line[opening + 1:end - 1].strip(),
                                        indent + line[end - 1:]]
        if len(body.children) > 2:
            calls = set()
            outer = node.parent
            while outer is not None and outer.type not in ('compound_statement', 'field_declaration_list'):
                if outer.type == 'argument_list':
                    calls.add(outer.start_point)
                outer = outer.parent
            join(lines, number - 1, calls, changed)
    return b'\n'.join(lines)


WORD = re.compile(rb'[()\[\]{},;]|[^\s()\[\]{},;]+')


class Bracket:
    """An open bracket, and what the lines in it go on with."""

    def __init__(self, line, bBlock):
        self.line = line
        self.bBlock = bBlock        # the braces of a body, a class or a namespace: statements stand in it
        self.bNext = True           # the next word begins an element (a statement, an argument, an operand of a list)
        self.contents = [line]      # the line the lines in it are measured from, then those that begin an element
        self.rest = [line]          # the line the element at hand begins on, then those that go on with it


def far_right(data, tree, changed):
    """No line stands further right than one tab from the line it goes on with: what is in a bracket from the line of the
    bracket, the rest of an argument or a statement from its first line. clang-format counts from the column where a call,
    an operand or a brace stands within a line. Lines only move to the left, and those that belong together do so
    together: what stands deeper among them still does. A lambda's body is no part of what is around it."""
    lines = data.split(b'\n')
    closed = closed_lines(data)
    spliced = spliced_lines(data)
    code = TOKENS.sub(lambda m: blank(m.group(0)) if m.group(0).startswith((b'//', b'/*')) else
                      re.sub(rb'[^\n]', b'x', m.group(0)), data).split(b'\n')
    stack = [Bracket(-1, True)]
    branches = []       # the brackets open at each #if around
    groups = []
    comments = {}       # the lines of comments, by the group they move with
    waiting = []        # those since the last line of code
    for number, line in enumerate(code):
        if line.lstrip().startswith(b'#') and number not in closed:
            directive = line.lstrip(b' \t#')
            if directive.startswith(b'if'):
                branches.append([copy.copy(bracket) for bracket in stack])
            elif directive.startswith(b'el') and branches:
                stack = [copy.copy(bracket) for bracket in branches[-1]]
            elif directive.startswith(b'endif') and branches:
                branches.pop()
            continue
        if number in spliced:
            continue
        words = WORD.findall(line)
        top = stack[-1]
        if not words:
            if lines[number].strip() and number not in closed:
                waiting.append(number)
            continue
        if waiting:
            bGoesOn = not top.bNext and words[0] not in b')]}'
            comments.setdefault(id(top.rest if bGoesOn else top.contents), []).extend(waiting)
            waiting = []
        if number not in closed:
            if words[0] in b')]}':
                if not top.bBlock:
                    groups.append([top.line, number])
            elif not top.bNext and words[0] in b',;':
                groups.append([top.rest[0], number])        # behind a comment
            elif not top.bNext and words[0] != b'{':
                top.rest.append(number)
            elif top.bNext and not top.bBlock:
                top.contents.append(number)
        for count, word in enumerate(words):
            top = stack[-1]
            if word in b')]}':
                if len(stack) > 1:
                    bBody = stack.pop().bBlock
                    stack[-1].bNext = bBody and stack[-1].bBlock
                continue
            bBody = word == b'{' and count == 0 and (top.bBlock or not top.bNext)
            if top.bNext and word not in b',;':
                top.bNext = False
                top.rest = [number]
                groups.append(top.rest)
            if word in b'([{':
                stack.append(Bracket(number, bBody))
                groups.append(stack[-1].contents)
            elif word == b';' or word == b',' and not top.bBlock:
                top.bNext = True
        if words[-1].endswith(b':') and stack[-1].bBlock:
            stack[-1].bNext = True      # a label
    now = {}
    was = [columns(indentation(line)) for line in lines]
    for group in sorted((g for g in groups if len(g) > 1), key=lambda g: g[1]):
        start, *others = group
        bCloses = code[others[0]].lstrip()[:1] in (b')', b']', b'}')
        wanted = now.get(start, was[start]) + (0 if bCloses else TAB_WIDTH)
        shift = wanted - min(was[number] for number in others)
        if shift < 0:
            for number in others + comments.get(id(group), []):
                now[number] = max(0, was[number] + shift)
    for number, width in now.items():
        if touches(changed, number + 1, number + 1):
            lines[number] = spaces(width) + lines[number].lstrip(b' \t')
    return b'\n'.join(lines)


def lambdas_in_lists(data, tree, changed):
    """The body of a lambda in a braced list stands under the element that holds it. clang-format puts it under the
    statement, for a table far to the left, and counts its columns from there: a line in it can be that much too wide."""
    lines = data.split(b'\n')
    moves = {}
    for node in find(tree, 'lambda_expression'):
        body = node.child_by_field_name('body')
        (first, opening), last = body.start_point, body.end_point[0]
        if body.has_error or lines[first][:opening].strip() or not touches(changed, first + 1, last + 1):
            continue
        part, holder = node, node.parent
        while holder is not None and holder.type != 'compound_statement':
            above = lines[part.start_point[0]]
            if holder.type == 'initializer_list' and not above[:part.start_point[1]].strip():
                for number in range(first, last + 1):
                    moves[number] = (moves.get(number, 0) + columns(indentation(above)) - columns(lines[first][:opening]))
                break
            part, holder = holder, holder.parent
    for text in find(tree, 'raw_string_literal'):
        for number in range(text.start_point[0] + 1, text.end_point[0] + 1):
            moves.pop(number, None)
    for number, further in moves.items():
        line = lines[number].lstrip()
        if further and line and not line.startswith(b'#'):
            lines[number] = spaces(columns(indentation(lines[number])) + further) + line
    return b'\n'.join(lines)


def join(lines, number, parentheses, changed):
    """Moves a line up behind the parenthesis that ends the line above, one of those given, for as long as it fits."""
    while number > 0 and (number - 1, len(lines[number - 1]) - 1) in parentheses and (
            touches(changed, number, number + 1) and not lines[number].lstrip().startswith(b'#')
            and columns(lines[number - 1] + lines[number].lstrip()) <= COLUMN_LIMIT):
        lines[number - 1:number + 1] = [lines[number - 1] + lines[number].lstrip()]
        number -= 1


def comments_whole(old, new):
    """new, an old text laid out, with the further lines of each block comment as far from its first line as they were:
    clang-format moves the first one only."""
    blocks = [[match for match in TOKENS.finditer(text) if match.group(0).startswith(b'/*') and b'\n' in match.group(0)]
              for text in (old, new)]
    edits = []
    if old != new and len(blocks[0]) == len(blocks[1]):
        for was, now in zip(*blocks):
            first, *others = was.group(0).split(b'\n')
            further = columns(line_before(new, now.start())) - columns(line_before(old, was.start()))
            if further:
                others = [spaces(max(0, columns(indentation(line)) + further)) + line.lstrip(b' \t') if line.strip() else line
                          for line in others]
            text = b'\n'.join([first, *others])
            if text != now.group(0) and b'\\\n' not in text:
                edits.append((now.start(), now.end(), text))
    return replaced(new, edits)


def line_before(data, offset):
    """What stands before the offset in its line."""
    return data[data.rfind(b'\n', 0, offset) + 1:offset]


ACCESS = re.compile(rb'^(public|protected|private)\s*:')
OPENING = re.compile(rb'^\{\s*(//|/\*|$)|\{$')


def own_comments(lines, tree):
    """{last line: first line} (0-based) of each comment that has its lines to itself. Read from the tree: the text of a
    block comment may hold another `/*` (a path like Fonts/*.ttf)."""
    found = {}
    for node in find(tree, 'comment'):
        (first, column), (last, end) = node.start_point, node.end_point
        if not lines[first][:column].strip() and not lines[last][end:].strip():
            found[last] = first
    return found


def comment_start(comments, index):
    """The first line of the comments that end right above the line index: they belong to it."""
    while index - 1 in comments:
        index = comments[index - 1]
    return index


def braces_match(body):
    """Whether a body closes on the line it opens on, or right below: then it was read as it is, even with something in
    it that tree-sitter could not read."""
    opening, closing = body.children[0], body.children[-1]
    return opening.type == '{' and closing.type == '}' and not closing.is_missing and (
        opening.start_point[0] == closing.start_point[0] or opening.start_point[1] == closing.start_point[1])


def in_function(node):
    """Whether a class is local to a function: those keep their spacing. One that is indented, among what could not be
    read, may be."""
    parent = node.parent
    while parent is not None:
        if parent.type in ('compound_statement', 'lambda_expression') or (
                parent.type == 'ERROR' and node.start_point[1] != 0):
            return True
        parent = parent.parent
    return False


def two_blank_lines(data, tree, changed):
    lines = data.split(b'\n')
    comments = own_comments(lines, tree)
    gaps = {}  # first line index after the gap -> index of the line before it
    for node in find(tree, 'class_specifier', 'struct_specifier', 'union_specifier', 'namespace_definition'):
        unit = node
        if node.type != 'namespace_definition':
            if node.child_by_field_name('body') is None:
                continue
            if unit.parent is not None and unit.parent.type in ('template_declaration', 'declaration',
                                                                 'field_declaration'):
                unit = unit.parent
        if not braces_match(node.child_by_field_name('body')) or in_function(unit):
            continue
        first = comment_start(comments, unit.start_point[0])
        last = unit.end_point[0]
        sibling = unit.next_sibling
        if sibling is not None and sibling.type == ';' and sibling.start_point[0] == last:
            last = sibling.end_point[0]
        # A new or re-declared one (its first line changed) gets both gaps; otherwise a gap is fixed when a change
        # touches it or the lines beside it. A diff can pair a new `};` with an old one, so the last line alone
        # cannot tell.
        bNew = touches(changed, unit.start_point[0] + 1, unit.start_point[0] + 1)
        # Before: from the previous line that is not blank.
        previous = first - 1
        while previous >= 0 and not lines[previous].strip():
            previous -= 1
        if previous >= 0:
            before = lines[previous].strip()
            bScopeStart = OPENING.search(before) or ACCESS.match(before) or before.startswith((b'#if', b'#else',
                                                                                               b'#elif'))
            if not bScopeStart and (bNew or touches(changed, previous + 1, first + 1)):
                gaps[first] = previous
        # After: to the next line that is not blank.
        following = last + 1
        while following < len(lines) and not lines[following].strip():
            following += 1
        if following < len(lines):
            after = lines[following].strip()
            bScopeEnd = after.startswith((b'}', b'#endif', b'#else', b'#elif'))
            if not bScopeEnd and (bNew or touches(changed, last + 1, following + 1)):
                gaps[following] = last
    for start in sorted(gaps, reverse=True):
        if start - gaps[start] - 1 != 2:
            lines[gaps[start] + 1:start] = [b'', b'']
    return b'\n'.join(lines)


# ----------------------------------------------------------------------------------------------------------------------
# 4. Naming
# ----------------------------------------------------------------------------------------------------------------------

ANONYMOUS_ENUM = re.compile(rb'^\s*enum\s*:\s*[\w:]+\s*(\{|$)')


class Spot:
    """Where a declaration found by its text is: what row() reads of a tree-sitter node."""

    def __init__(self, index):
        self.start_point = (index, 0)


class Declaration:
    def __init__(self, category, name, node, what, rule=None, hint=None, code='NAME001'):
        self.category = category  # type, function, param, field, local, global, tparam, enumerator, namespace, macro
        self.name = name
        self.node = node
        self.what = what
        self.rule = rule  # None: the name is fine
        self.hint = hint
        self.code = code


def parse_type_name(name):
    """(family, core, kind, problem) of a type name: [Family_]Core[_Kind]."""
    if not name[:1].isupper():
        return None, None, None, 'a type name is [Family_]Name[_Kind], each part PascalCase'
    parts = name.split('_')
    kind = family = None
    if len(parts) >= 2 and len(parts[-1]) == 1 and parts[-1].isupper():
        kind = parts.pop()
    if len(parts) >= 2:
        family = parts.pop(0)
    if len(parts) != 1 or not parts[0]:
        return family, None, kind, 'a type name is [Family_]Name[_Kind], with no other underscore'
    core = parts[0]
    if family is not None and family not in FAMILIES:
        return family, core, kind, (f'{family}_ is not a family ({", ".join(f + "_" for f in FAMILIES)}; a new one '
                                    'goes into FAMILIES in Tools/Lint/Style.py and Docs/CodeStyle.md)')
    if kind is not None and kind not in KINDS:
        return family, core, kind, f'_{kind} is not a kind ({" ".join("_" + k for k in KINDS)})'
    if not PASCAL.match(core):
        return family, core, kind, f'its name part {core} is PascalCase'
    if family is None and kind is None:
        return family, core, kind, 'a type name carries a kind suffix (_T, _D, _I, _A, _H, _E, _C) or a family prefix'
    return family, core, kind, None


def effective_kind(name):
    family, core, kind, problem = parse_type_name(name)
    if problem is not None:
        return None
    return kind or FAMILIES.get(family)


def base_name(node):
    """The last identifier of a type reference: frt::Foo_D, Box_D<int> -> Foo_D, Box_D."""
    if node.type == 'template_type':
        inner = node.child_by_field_name('name')
        return base_name(inner) if inner is not None else None
    if node.type == 'qualified_identifier':
        inner = node.child_by_field_name('name')
        return base_name(inner) if inner is not None else None
    if node.type in ('type_identifier', 'identifier'):
        return text(node)
    return None


def is_bool_type(node):
    type_node = node.child_by_field_name('type')
    if type_node is None:
        return False
    spelled = re.sub(r'\s+', '', text(type_node))
    return spelled in ('bool', 'std::atomic<bool>', 'atomic<bool>')


class Namer:
    """Finds the declarations of a file and judges their names."""

    def __init__(self, data, tree):
        self.data = data
        self.lines = data.split(b'\n')
        self.tree = tree

    def declarations(self):
        found = []
        for node in find(self.tree, *(name[3:] for name in dir(self) if name.startswith('on_'))):
            if not broken(node) and not self.in_std(node):
                result = getattr(self, 'on_' + node.type)(node)
                if result:
                    found.extend(result)
        # tree-sitter cannot read an anonymous enum with an underlying type (enum : uint8 { ... }): found by its text.
        for index, line in enumerate(self.lines):
            if ANONYMOUS_ENUM.match(line):
                found.append(Declaration('type', '(anonymous)', Spot(index), 'an anonymous enum', code='NAME009',
                                         rule='an anonymous enum names no type: a constant is static constexpr kName'))
        return found

    # -- context ------------------------------------------------------------------------------------------------------

    @staticmethod
    def in_std(node):
        """In std's namespace or a third-party one, reopened to specialize its templates (std::hash, YAML::convert),
        whose names it fixes."""
        parent = node if node.type == 'namespace_definition' else node.parent
        while parent is not None:
            if parent.type == 'namespace_definition':
                name = parent.child_by_field_name('name')
                if name is not None and text(name).split('::')[0] in FOREIGN_NAMESPACES:
                    return True
            parent = parent.parent
        return False

    @staticmethod
    def scope(node):
        """'local', 'member', 'namespace' or 'param' for where a declaration node is."""
        parent = node.parent
        while parent is not None:
            if parent.type in ('compound_statement', 'for_range_loop', 'condition_clause', 'for_statement',
                               'catch_clause', 'lambda_capture_specifier'):
                return 'local'
            if parent.type == 'field_declaration_list':
                return 'member'
            if parent.type in ('declaration_list', 'translation_unit', 'linkage_specification'):
                return 'namespace'
            parent = parent.parent
        return 'namespace'

    @staticmethod
    def enclosing_class(node):
        parent = node.parent
        while parent is not None:
            if parent.type in ('class_specifier', 'struct_specifier', 'union_specifier'):
                name = parent.child_by_field_name('name')
                return base_name(name) if name is not None else None
            if parent.type in ('compound_statement', 'translation_unit'):
                return None
            parent = parent.parent
        return None

    @staticmethod
    def in_template(node):
        return node.parent is not None and node.parent.type == 'template_declaration'

    @staticmethod
    def in_trait(node):
        """A member of a class template, or of a specialization (template<> struct TFoo<int>)."""
        parent = node.parent
        while parent is not None and parent.type not in ('class_specifier', 'struct_specifier', 'union_specifier'):
            parent = parent.parent
        if parent is None:
            return False
        name = parent.child_by_field_name('name')
        return (parent.parent is not None and parent.parent.type == 'template_declaration') or (
            name is not None and name.type == 'template_type')

    @staticmethod
    def in_extern_c(node):
        parent = node.parent
        while parent is not None:
            if parent.type == 'linkage_specification':
                return True
            parent = parent.parent
        return False

    # -- types --------------------------------------------------------------------------------------------------------

    def record(self, node):
        name = node.child_by_field_name('name')
        body = node.child_by_field_name('body')
        if name is None or body is None or name.type != 'type_identifier':
            return []  # anonymous, a forward declaration, Outer::Inner, a specialization
        spelled = text(name)
        what = node.type.split('_')[0]
        declaration = Declaration('type', spelled, name, f'{what} {spelled}', code='NAME001')
        family, core, kind, problem = parse_type_name(spelled)
        if problem is not None:
            declaration.rule = problem
            declaration.hint = f'{spelled}_T or {spelled}_D' if (
                family is None and kind is None and PASCAL.match(spelled)) else None
            return [declaration]
        effective = kind or FAMILIES.get(family)
        problem = self.kind_problem(node, body, spelled, effective)
        if problem is not None:
            declaration.rule = problem
            declaration.code = 'NAME002'
        return [declaration]

    on_class_specifier = record
    on_struct_specifier = record
    on_union_specifier = record

    def kind_problem(self, node, body, spelled, kind):
        if kind in ('E', 'C'):
            return f'_{kind} is {KINDS[kind]}, and this is a {node.type.split("_")[0]}'
        members = self.members(body, spelled)
        pure = [m for m in members['functions'] if m['bPure']]
        bases = []
        clause = next((c for c in node.children if c.type == 'base_class_clause'), None)
        if clause is not None:
            for child in clause.named_children:
                spelled_base = base_name(child)
                if spelled_base:
                    bases.append((spelled_base, effective_kind(spelled_base)))
        if kind == 'D':
            if any(m['bVirtual'] for m in members['functions']):
                return 'a _D type has no virtual functions (it is data: a copy is an equal, independent value)'
            if members['destructor'] is not None and not members['destructor']['bDefault']:
                return 'a _D type has no user-written destructor'
            if members['bCopyDeleted']:
                return 'a _D type copies: its copy constructor and copy assignment are not deleted'
            for field_name, field_type in members['fields']:
                match = OWNING_MEMBER.search(field_type)
                if match:
                    return f'a _D type holds no owning or sync members: {field_name} is a {match.group(1)}'
            for spelled_base, base_kind in bases:
                if base_kind is not None and base_kind != 'D':
                    return f'a _D type derives only from _D types, not {spelled_base}'
        elif kind == 'I':
            for member in members['functions']:
                if not member['bPure'] and not member['bSpecial']:
                    return (f'an interface (_I) has only pure virtual functions, and {member["name"]} is not one '
                            '(_A for an abstract class with code or state)')
            if members['fields']:
                return f'an interface (_I) holds no data, and it has {members["fields"][0][0]} (_A instead)'
            for spelled_base, base_kind in bases:
                if base_kind is not None and base_kind != 'I':
                    return f'an interface (_I) derives only from interfaces, not {spelled_base}'
        elif kind == 'A':
            if not pure:
                return 'an abstract class (_A) declares a pure virtual function (= 0); _T without one'
            if not members['fields'] and all(m['bPure'] or m['bSpecial'] for m in members['functions']):
                return 'all its functions are pure virtual and it holds no data: an interface, _I'
        elif kind == 'T':
            if pure:
                return (f'{pure[0]["name"]} is pure virtual: _A for an abstract class, or _I when every function '
                        'is pure and it holds no data')
        return None

    def members(self, body, class_name):
        found = {'functions': [], 'fields': [], 'destructor': None, 'bCopyDeleted': False}
        for child in body.named_children:
            node = child.named_children[-1] if child.type == 'template_declaration' and child.named_children else child
            if node.type not in ('field_declaration', 'function_definition', 'declaration'):
                continue
            declarator = function_declarator(node)
            if declarator is None:
                if node.type == 'field_declaration' and 'static' not in specifiers(node):
                    type_node = node.child_by_field_name('type')
                    for each in node.children_by_field_name('declarator'):
                        name = declared_name(each)
                        if name is not None:
                            found['fields'].append((text(name), text(type_node) if type_node is not None else ''))
                continue
            inner = declarator.child_by_field_name('declarator')
            name = text(inner) if inner is not None else ''
            bDefault = any(c.type == 'default_method_clause' for c in node.children)
            bDelete = any(c.type == 'delete_method_clause' for c in node.children)
            bPure = any(c.type == '=' for c in node.children) and any(
                c.type == 'number_literal' and text(c) == '0' for c in node.children)
            bVirtual = any(c.type == 'virtual' for c in node.children) or any(
                c.type == 'virtual_specifier' for c in declarator.children)
            bDestructor = inner is not None and inner.type == 'destructor_name'
            bConstructor = inner is not None and inner.type == 'identifier' and name == class_name
            bAssign = inner is not None and inner.type == 'operator_name' and re.sub(r'\s+', '', name) == 'operator='
            if bDestructor:
                found['destructor'] = {'bDefault': bDefault}
            if (bConstructor or bAssign) and bDelete:
                parameters = declarator.child_by_field_name('parameters')
                spelled = re.sub(r'\s+', '', text(parameters)) if parameters is not None else ''
                if class_name in spelled and '&&' not in spelled and '&' in spelled:
                    found['bCopyDeleted'] = True
            # Special: what an interface may have besides pure virtual functions (a destructor, and constructors and
            # assignments it only defaults or deletes).
            bSpecial = bDestructor or ((bConstructor or bAssign) and (bDefault or bDelete))
            found['functions'].append({'name': name, 'bPure': bPure, 'bVirtual': bVirtual, 'bSpecial': bSpecial})
        return found

    def on_enum_specifier(self, node):
        name = node.child_by_field_name('name')
        body = node.child_by_field_name('body')
        if body is None:
            return []
        bScoped = any(c.type in ('class', 'struct') for c in node.children)
        result = []
        if name is None:
            declaration = Declaration('type', '(anonymous)', node, 'an anonymous enum', code='NAME009',
                                      rule='an anonymous enum names no type: a constant is static constexpr kName')
            return [declaration]
        spelled = text(name)
        declaration = Declaration('type', spelled, name, f'enum {spelled}')
        family, core, kind, problem = parse_type_name(spelled)
        if problem is not None:
            declaration.rule = problem
            declaration.hint = f'{spelled}_E' if family is None and kind is None and PASCAL.match(spelled) else None
        elif (kind or FAMILIES.get(family)) != 'E':
            declaration.rule = 'an enum is _E'
            declaration.code = 'NAME002'
        result.append(declaration)
        if not bScoped:
            start = node.start_point[0]
            above = start - 1
            bReason = False
            while above >= 0 and self.lines[above].strip().startswith(b'//'):
                if re.match(rb'//\s*Unscoped:\s*\S', self.lines[above].strip()):
                    bReason = True
                above -= 1
            if not bReason:
                result.append(Declaration('type', spelled, name, f'enum {spelled}', code='NAME009',
                                          rule='a plain enum says why it is not an enum class: '
                                               '// Unscoped: <why> on the line above'))
            if node.child_by_field_name('base') is None:
                result.append(Declaration('type', spelled, name, f'enum {spelled}', code='NAME009',
                                          rule='a plain enum states its underlying type (: uint8)'))
        prefix = ''.join(c for c in (core or spelled) if c.isupper()) + '_' if not bScoped else ''
        for enumerator in body.named_children:
            if enumerator.type != 'enumerator':
                continue
            value = enumerator.child_by_field_name('name')
            if value is None:
                continue
            spelled_value = text(value)
            item = Declaration('enumerator', spelled_value, value, f'enum value {spelled_value}', code='NAME009')
            if bScoped:
                if not PASCAL.match(spelled_value):
                    item.rule = 'an enum class value is PascalCase'
            elif not (spelled_value.startswith(prefix) and PASCAL.match(spelled_value[len(prefix):])):
                item.rule = f'a plain enum value starts with the enum\'s initials: {prefix}Name'
                rest = spelled_value.split('_', 1)[-1]
                item.hint = prefix + (rest[:1].upper() + rest[1:])
            result.append(item)
        return result

    def on_alias_declaration(self, node):
        name = node.child_by_field_name('name')
        return self.alias(node, name, node.child_by_field_name('type'))

    def on_type_definition(self, node):
        result = []
        for declarator in node.children_by_field_name('declarator'):
            name = declared_name(declarator) if declarator.type != 'type_identifier' else declarator
            if name is not None:
                result.extend(self.alias(node, name, node.child_by_field_name('type')))
        return result

    def alias(self, node, name, target):
        if name is None:
            return []
        spelled = text(name)
        if spelled in STD_TYPE_NAMES and self.scope(node) == 'member':
            return []
        declaration = Declaration('type', spelled, name, f'alias {spelled}')
        inner = target.child_by_field_name('type') if target is not None and target.type == 'type_descriptor' else \
            target
        # A fundamental type keeps a fundamental spelling: uint32 for std::uint32_t, float4 for HLSL's float4.
        bFundamental = inner is not None and (inner.type in ('primitive_type', 'sized_type_specifier') or re.match(
            r'^(::)?(std::)?u?int\d+_t$', text(inner))) or re.match(
            r'^(bool|int|uint|float|half|double|min16(float|int|uint))[1-4](x[1-4])?$', spelled)
        if bFundamental and re.match(r'^[a-z][a-z0-9]*$', spelled):
            return [declaration]
        family, core, kind, problem = parse_type_name(spelled)
        if problem is not None:
            declaration.rule = problem
            return [declaration]
        mine = kind or FAMILIES.get(family)
        if target is not None:
            inner = target.child_by_field_name('type') if target.type == 'type_descriptor' else target
            target_name = base_name(inner) if inner is not None else None
            target_kind = effective_kind(target_name) if target_name else None
            if target_kind is not None and mine is not None and target_kind != mine:
                declaration.rule = f'an alias takes its target\'s kind: {target_name} is _{target_kind}'
                declaration.code = 'NAME002'
        return [declaration]

    def on_concept_definition(self, node):
        name = node.child_by_field_name('name')
        if name is None:
            return []
        spelled = text(name)
        declaration = Declaration('type', spelled, name, f'concept {spelled}')
        family, core, kind, problem = parse_type_name(spelled)
        if problem is not None:
            declaration.rule = problem
            declaration.hint = f'{spelled}_C' if family is None and kind is None and PASCAL.match(spelled) else None
        elif kind != 'C':
            declaration.rule = 'a concept is _C'
            declaration.code = 'NAME002'
        return [declaration]

    # -- functions ----------------------------------------------------------------------------------------------------

    def function(self, node):
        declarator = function_declarator(node)
        if declarator is None:
            return []
        inner = declarator.child_by_field_name('declarator')
        if inner is None or inner.type not in ('identifier', 'field_identifier'):
            return []  # out of line (Foo::Bar), an operator, a destructor, a specialization
        spelled = text(inner)
        if spelled == SYNTHETIC_FUNCTION.decode() or spelled in STD_FUNCTION_NAMES or self.in_extern_c(node):
            return []
        if any(c.type == 'virtual_specifier' for c in declarator.children):
            return []  # an override: its base names it
        if spelled == self.enclosing_class(node) or (node.parent is not None and node.parent.type == 'friend_declaration'):
            return []
        declaration = Declaration('function', spelled, inner, f'function {spelled}', code='NAME003')
        if not PASCAL.match(spelled):
            declaration.rule = 'a function name is PascalCase'
            declaration.hint = spelled[:1].upper() + spelled[1:] if re.match(r'^[a-z][A-Za-z0-9]*$', spelled) else None
        return [declaration]

    def on_function_definition(self, node):
        return self.function(node)

    def on_field_declaration(self, node):
        if function_declarator(node) is not None:
            return self.function(node)
        return self.variables(node)

    def on_declaration(self, node):
        if function_declarator(node) is not None and self.scope(node) != 'local':
            return self.function(node)
        return self.variables(node)

    # -- variables ----------------------------------------------------------------------------------------------------

    def variables(self, node):
        words = specifiers(node)
        bBool = is_bool_type(node)
        scope = self.scope(node)
        bStatic = 'static' in words or 'thread_local' in words
        result = []
        declarators = node.children_by_field_name('declarator')
        if scope == 'local' and function_declarator(node) is not None:
            # `T name(Argument)` in a function body: a variable tree-sitter reads as a function declaration.
            inner = function_declarator(node).child_by_field_name('declarator')
            if inner is not None and inner.type == 'identifier':
                return [self.judge_storage(inner, 'const' in words or 'constexpr' in words, bBool, 'local')
                        if bStatic else self.judge_local(inner, bBool)]
            return []
        for declarator in declarators:
            if declarator.type == 'structured_binding_declarator' or (
                    declarator.type == 'init_declarator' and declarator.child_by_field_name('declarator') is not None
                    and declarator.child_by_field_name('declarator').type == 'structured_binding_declarator'):
                binding = declarator if declarator.type == 'structured_binding_declarator' else \
                    declarator.child_by_field_name('declarator')
                for name in binding.named_children:
                    if name.type == 'identifier':
                        result.append(self.judge_local(name, False))
                continue
            name = declared_name(declarator)
            if name is None:
                continue
            bConst = 'constexpr' in words or ('const' in words and not self.pointer_to_const(declarator))
            if scope == 'local':
                if bStatic:
                    result.append(self.judge_storage(name, bConst, bBool, 'local'))
                else:
                    result.append(self.judge_local(name, bBool))
            elif scope == 'member':
                if bStatic and bConst and self.in_trait(node):
                    # A constant of a class template or a specialization answers something about a type, like a
                    # variable template: PascalCase (b + PascalCase for a bool), no k; `value` is std's own name.
                    spelled = text(name)
                    declaration = Declaration('field', spelled, name, f'trait constant {spelled}', code='NAME005')
                    pattern = r'^b[A-Z][A-Za-z0-9]*$' if bBool else r'^[A-Z][A-Za-z0-9]*$'
                    if spelled != 'value' and not re.match(pattern, spelled):
                        declaration.rule = 'a constant of a class template or specialization is ' + (
                            'b + ' if bBool else '') + 'PascalCase'
                    result.append(declaration)
                elif bStatic:
                    result.append(self.judge_storage(name, bConst, bBool, 'field'))
                else:
                    result.append(self.judge_field(name, bBool))
            else:
                if self.in_template(node):
                    declaration = Declaration('global', text(name), name, f'variable template {text(name)}',
                                              code='NAME007')
                    if not PASCAL.match(text(name)):
                        declaration.rule = 'a variable template is a compile-time function: PascalCase, a question'
                    result.append(declaration)
                else:
                    result.append(self.judge_storage(name, bConst, bBool, 'global'))
        return result

    @staticmethod
    def pointer_to_const(declarator):
        """`const T* Name`: the const is the pointee's, and the variable itself changes."""
        current = declarator.child_by_field_name('declarator') if declarator.type == 'init_declarator' else declarator
        if current is None or current.type != 'pointer_declarator':
            return False
        return not any(c.type == 'type_qualifier' and text(c) == 'const' for c in current.children)

    @staticmethod
    def judge_local(name, bBool):
        spelled = text(name)
        declaration = Declaration('local', spelled, name, f'local {spelled}', code='NAME006')
        if spelled == '_':
            return declaration
        if bBool:
            if not re.match(r'^b[A-Z][A-Za-z0-9]*$', spelled):
                declaration.rule = 'a bool is b + PascalCase'
                declaration.hint = 'b' + spelled[:1].upper() + spelled[1:]
        elif not LOWER_CAMEL.match(spelled):
            declaration.rule = 'a local is lowerCamelCase'
            declaration.hint = spelled[:1].lower() + spelled[1:] if PASCAL.match(spelled) else None
        return declaration

    @staticmethod
    def judge_field(name, bBool):
        spelled = text(name)
        declaration = Declaration('field', spelled, name, f'field {spelled}', code='NAME005')
        if bBool:
            if not re.match(r'^b[A-Z][A-Za-z0-9]*$', spelled):
                declaration.rule = 'a bool is b + PascalCase'
                declaration.hint = 'b' + spelled[:1].upper() + spelled[1:]
        elif not (PASCAL.match(spelled) or re.match(r'^[bh][A-Z][A-Za-z0-9]*$', spelled)):
            declaration.rule = 'a field is PascalCase (h + PascalCase for a raw OS handle)'
            declaration.hint = spelled[:1].upper() + spelled[1:] if LOWER_CAMEL.match(spelled) else None
        return declaration

    @staticmethod
    def judge_storage(name, bConst, bBool, where):
        """Static storage: k for a constant, g for a mutable one, then b for a bool."""
        spelled = text(name)
        letter = 'k' if bConst else 'g'
        content = 'b' if bBool else 'h?'
        code = {'global': 'NAME007', 'field': 'NAME005', 'local': 'NAME006'}[where]
        what = {'global': 'variable', 'field': 'static member', 'local': 'static local'}[where]
        declaration = Declaration(where if where != 'local' else 'local', spelled, name, f'{what} {spelled}', code=code)
        if not re.match(rf'^{letter}{content}[A-Z][A-Za-z0-9]*$', spelled):
            meaning = 'a constant with static storage is k' if bConst else \
                'mutable state with static storage (shared by every caller) is g'
            declaration.rule = meaning + (' + b' if bBool else '') + ' + PascalCase'
            bare = re.sub(r'^[gk]?b?(?=[A-Z])', '', spelled)
            bare = re.sub(r'^[A-Z0-9_]+$', lambda m: ''.join(w.capitalize() for w in m.group(0).split('_')), bare)
            declaration.hint = letter + ('b' if bBool else '') + bare[:1].upper() + bare[1:]
        return declaration

    def on_for_range_loop(self, node):
        declarator = node.child_by_field_name('declarator')
        if declarator is None:
            return []
        if declarator.type == 'structured_binding_declarator':
            return [self.judge_local(n, False) for n in declarator.named_children if n.type == 'identifier']
        name = declared_name(declarator)
        return [self.judge_local(name, is_bool_type(node))] if name is not None else []

    def on_lambda_capture_initializer(self, node):
        name = node.child_by_field_name('left') or next((c for c in node.named_children if c.type == 'identifier'),
                                                        None)
        return [self.judge_local(name, False)] if name is not None else []

    # -- parameters ---------------------------------------------------------------------------------------------------

    def parameter(self, node):
        parent = node.parent
        if parent is None:
            return []
        name = declared_name(node.child_by_field_name('declarator'))
        if name is None:
            return []
        spelled = text(name)
        bBool = is_bool_type(node)
        if parent.type == 'template_parameter_list':
            declaration = Declaration('tparam', spelled, name, f'template parameter {spelled}', code='NAME008')
            pattern = r'^b[A-Z][A-Za-z0-9]*$' if bBool else r'^[A-Z][A-Za-z0-9]*$'
            if not re.match(pattern, spelled):
                declaration.rule = 'a non-type template parameter is ' + ('b + ' if bBool else '') + 'PascalCase'
            return [declaration]
        if parent.type != 'parameter_list':
            return []
        if parent.parent is not None and parent.parent.type == 'catch_clause':
            return [self.judge_local(name, bBool)]
        declaration = Declaration('param', spelled, name, f'parameter {spelled}', code='NAME004')
        if bBool:
            if not re.match(r'^b[A-Z][A-Za-z0-9]*$', spelled):
                declaration.rule = 'a bool is b + PascalCase (bOutFound for an out parameter)'
                declaration.hint = 'b' + spelled[:1].upper() + spelled[1:]
        elif not (PASCAL.match(spelled) or re.match(r'^[bh][A-Z][A-Za-z0-9]*$', spelled)):
            declaration.rule = 'a parameter is PascalCase (In/Out + PascalCase, h + PascalCase for a raw OS handle)'
            declaration.hint = spelled[:1].upper() + spelled[1:] if LOWER_CAMEL.match(spelled) else None
        return [declaration]

    on_parameter_declaration = parameter
    on_optional_parameter_declaration = parameter
    on_variadic_parameter_declaration = parameter

    def type_parameter(self, node):
        name = node.child_by_field_name('name') or next(
            (c for c in node.named_children if c.type == 'type_identifier'), None)
        if name is None:
            return []
        spelled = text(name)
        declaration = Declaration('tparam', spelled, name, f'template parameter {spelled}', code='NAME008')
        if not re.match(r'^T([A-Z][A-Za-z0-9]*)?$', spelled):
            declaration.rule = 'a type template parameter is T, or T + PascalCase (TValue)'
            declaration.hint = 'T' + spelled[:1].upper() + spelled[1:] if spelled[:1] != 'T' else None
        return [declaration]

    on_type_parameter_declaration = type_parameter
    on_optional_type_parameter_declaration = type_parameter
    on_variadic_type_parameter_declaration = type_parameter

    # -- namespaces and macros ----------------------------------------------------------------------------------------

    def on_namespace_definition(self, node):
        name = node.child_by_field_name('name')
        if name is None:
            return []
        parts = [name] if name.type == 'namespace_identifier' else [
            c for c in name.named_children if c.type == 'namespace_identifier']
        result = []
        for part in parts:
            spelled = text(part)
            declaration = Declaration('namespace', spelled, part, f'namespace {spelled}', code='NAME010')
            if not NAMESPACE.match(spelled) and spelled != 'std':
                declaration.rule = 'a namespace is lowercase'
                declaration.hint = re.sub(r'(?<!^)(?=[A-Z])', '_', spelled).lower()
            result.append(declaration)
        return result

    def on_namespace_alias_definition(self, node):
        name = node.child_by_field_name('name')
        if name is None:
            return []
        spelled = text(name)
        declaration = Declaration('namespace', spelled, name, f'namespace alias {spelled}', code='NAME010')
        if not NAMESPACE.match(spelled):
            declaration.rule = 'a namespace is lowercase'
        return [declaration]

    def macro(self, node):
        name = node.child_by_field_name('name')
        if name is None:
            return []
        spelled = text(name)
        declaration = Declaration('macro', spelled, name, f'macro {spelled}', code='NAME011')
        if not MACRO.match(spelled) and not FOREIGN_MACROS.match(spelled):
            declaration.rule = 'an engine macro is FRT_ + ALL_CAPS'
            declaration.hint = 'FRT_' + re.sub(r'(?<=[a-z0-9])(?=[A-Z])', '_', spelled).upper().lstrip('_')
        return [declaration]

    on_preproc_def = macro
    on_preproc_function_def = macro


class Problem:
    """A name that breaks a rule, as plain data: a worker process hands it over."""

    def __init__(self, declaration):
        self.line = row(declaration.node)
        self.category = declaration.category
        self.name = declaration.name
        self.code = declaration.code
        self.what = declaration.what
        self.rule = declaration.rule
        self.hint = declaration.hint


# How a type, a macro and a namespace are declared, to find one that already exists elsewhere in the sources.
DECLARED_ELSEWHERE = {
    'type': r'(class|struct|union|enum|concept|using)[[:space:]]+([A-Z0-9_]+[[:space:]]+)*({names})([^A-Za-z0-9_]|$)',
    'macro': r'#[[:space:]]*define[[:space:]]+({names})([^A-Za-z0-9_]|$)',
    'namespace': r'namespace[[:space:]]+([A-Za-z0-9_]+::)*({names})([^A-Za-z0-9_]|$)',
}


def declared_elsewhere(git, rev, problems):
    """(category, name) of the types, macros and namespaces among the problems that rev already declares in some C++
    file: moved, not new."""
    found = set()
    for category, pattern in DECLARED_ELSEWHERE.items():
        names = sorted({p.name for p in problems if p.category == category and re.match(r'^\w+$', p.name)})
        for start in range(0, len(names), 50):
            batch = names[start:start + 50]
            output = git.run('grep', '-h', '-o', '-E', '--no-color', '-e', pattern.format(names='|'.join(batch)), rev,
                             '--', *[f'*{e}' for e in CPP_EXTENSIONS], ok=(0, 1))
            tokens = set(re.findall(r'\w+', output.decode(errors='replace')))
            found.update((category, name) for name in batch if name in tokens)
    return found


def name_problems(parser, data):
    """Every name in data that breaks a rule, but for those its line, or the one above, excuses."""
    lines = data.split(b'\n')
    problems = [Problem(d) for d in Namer(data, parser.parse(data)).declarations() if d.rule is not None]
    return [p for p in problems if SUPPRESS not in lines[p.line - 1]
            and not (p.line > 1 and SUPPRESS_NEXT in lines[p.line - 2])]


# ----------------------------------------------------------------------------------------------------------------------
# Running
# ----------------------------------------------------------------------------------------------------------------------

# Files go to a worker in groups, one clang-format and one git process for all of a group; more processes than this one
# only when there is this much to do (a process costs about as much as a dozen files).
GROUP_BYTES = 300_000
SHARE_BYTES = 1_200_000
FILE_BYTES = 10_000     # what a file costs beside its text


class Outcome:
    """What a worker found out about an item: the text its layout should be (None: it is right as it is) and how that
    differs, the lines that do not settle (None: they do), the first line the layout would lose something of (None: it
    keeps all), and the names that break a rule."""

    def __init__(self, text=None, unsettled=None, lost=None):
        self.text = text
        self.difference = None
        self.unsettled = unsettled
        self.lost = lost
        self.problems = []


class Worker:
    """What one process needs to check files: the parser, clang-format and a scratch folder of its own."""

    def __init__(self, top, scratch):
        self.scratch = tempfile.mkdtemp(dir=scratch)
        self.clang_format = ClangFormat(Path(top), self.scratch)
        self.parser = Parser()
        self.trees = {}     # of the texts in hand: most of the own steps change nothing in most of them
        self.compared = None, None

    def tree(self, text):
        if text not in self.trees:
            self.trees[text] = self.parser.parse(text)
        return self.trees[text]

    def check(self, items, bFix, bNaming):
        """The Outcome of each item. It writes nothing outside the scratch folder."""
        texts, unsettled = self.settle(items)
        missed = [lost(item.new, text) if text != item.new else None for item, text in zip(items, texts)]
        texts = [text if line is None else item.new for item, text, line in zip(items, texts, missed)]
        outcomes = [Outcome(text if text != item.new else None, lines, line)
                    for item, text, lines, line in zip(items, texts, unsettled, missed)]
        # The names are read where the line numbers will be true: in the laid-out text once a fix writes it.
        finals = [text if bFix else item.new for item, text in zip(items, texts)]
        if bNaming:
            for item, outcome, final in zip(items, outcomes, finals):
                outcome.problems = name_problems(self.parser, final) if item.bNames else []
        # Two questions to one git process: what the layout changed, and which lines a name must be on to be new.
        changed = [n for n, outcome in enumerate(outcomes) if outcome.text is not None]
        named = [n for n, outcome in enumerate(outcomes) if outcome.problems and items[n].old is not None
                 and (bLegacyNames or not items[n].bWhole)]
        pairs = [(items[n].new, outcomes[n].text) for n in changed] + [(items[n].old, finals[n]) for n in named]
        found = compare(pairs, self.scratch)
        for number, difference in zip(changed, found):
            outcomes[number].difference = difference
        for number, difference in zip(named, found[len(changed):]):
            outcomes[number].problems = self.new_names(items[number].old, outcomes[number].problems, difference.lines)
        return outcomes

    def new_names(self, old, problems, changed):
        """The problems on the changed lines; until the rename pass, only those of names the old text did not have."""
        problems = [problem for problem in problems if problem.line in changed]
        if problems and bLegacyNames:
            legacy = {(d.category, d.name) for d in Namer(old, self.parser.parse(old)).declarations()}
            problems = [problem for problem in problems if (problem.category, problem.name) not in legacy]
        return problems

    def settle(self, items):
        """The layout steps over the items until they change nothing: the text of each, and None, or for one that comes back
        to a layout it had, or still changes after MAX_PASSES, its own text and the lines that do."""
        self.trees = {}
        texts = [item.new for item in items]
        had = [{text} for text in texts]
        moving = list(range(len(items)))
        fights = {}     # what the pass before the last made of each item that does not settle
        for count in range(1, MAX_PASSES + 1):
            before = {number: texts[number] for number in moving}
            self.trees = {text: self.trees[text] for text in before.values() if text in self.trees}
            for number, text in zip(moving, self.lay_out([items[n] for n in moving], [texts[n] for n in moving])):
                texts[number] = text
            moving = [number for number in moving if texts[number] != before[number]]
            fights.update((n, before[n]) for n in moving if texts[n] in had[n] or count == MAX_PASSES)
            moving = [number for number in moving if number not in fights]
            if not moving:
                break
            for number in moving:
                had[number].add(texts[number])
        unsettled = [None] * len(items)
        for number, difference in zip(fights, compare([(fights[n], texts[n]) for n in fights], self.scratch)):
            unsettled[number] = difference.lines
            texts[number] = items[number].new
        return texts, unsettled

    def lay_out(self, items, texts):
        """Steps 1 to 3, once, on the whole text of each item or on the lines its old text does not have."""
        given = texts
        lines = self.changed_lines(items, texts)
        texts = self.own_step(add_virtual, texts, lines)
        away = [Rows(text, self.tree(text), changed) if BREAKS_AFTER_BRACE.search(text) else None
                for text, changed in zip(texts, lines)]
        texts = self.clang_format.format([(item.path, text if rows is None else rows.text, changed)
                                          for item, text, rows, changed in zip(items, texts, away, lines)])
        texts = [text if rows is None else rows.put_back(text) for text, rows in zip(texts, away)]
        for step in (wrapped_conditionals, wrapped_lists, wrapped_lambdas, far_right, lambdas_in_lists, two_blank_lines):
            texts = self.own_step(step, texts, self.changed_lines(items, texts))
        return [comments_whole(old, new) for old, new in zip(given, texts)]

    def changed_lines(self, items, texts):
        """For each text the lines to lay out, None for all of them."""
        pairs = [(item.old, text) for item, text in zip(items, texts) if not item.bWhole]
        if pairs != self.compared[0]:
            self.compared = pairs, compare(pairs, self.scratch)
        found = iter(self.compared[1])
        return [None if item.bWhole else next(found).lines for item in items]

    def own_step(self, step, texts, lines):
        """One of Style.py's own steps over the texts. It keeps off macros of several lines and what clang-format is switched
        off for."""
        results = []
        for text, changed in zip(texts, lines):
            kept = spliced_lines(text) | (closed_lines(text) if b'clang-format off' in text else set())
            if kept:
                changed = set(range(1, line_count(text) + 1) if changed is None else changed)
                changed -= {line + 1 for line in kept}
            bNothing = changed is not None and not changed
            results.append(text if bNothing else step(text, self.tree(text), changed))
        return results


WORKER = None   # a worker process's own


def start_worker(top, scratch):
    global WORKER
    import signal
    signal.signal(signal.SIGINT, signal.SIG_IGN)    # Ctrl+C is the first process's to answer: it cancels the rest
    WORKER = Worker(top, scratch)


def check_group(items, bFix, bNaming):
    return WORKER.check(items, bFix, bNaming)


def cost(item):
    return len(item.new) + FILE_BYTES


def grouped(items):
    """The items in groups of about GROUP_BYTES, in their order."""
    groups = []
    room = 0
    for item in items:
        if cost(item) > room:
            groups.append([])
            room = GROUP_BYTES
        groups[-1].append(item)
        room -= cost(item)
    return groups


def outcomes(git, items, args, scratch):
    """The Outcome of each item, in their order, as they come: from this process, or for many files from several."""
    groups = grouped(items)
    jobs = min(args.jobs or default_jobs(), len(groups))
    if jobs < 2 or sum(map(cost, items)) < SHARE_BYTES:
        worker = Worker(git.top, scratch)
        for group in groups:
            yield from worker.check(group, args.fix, args.naming)
        return
    from concurrent.futures import ProcessPoolExecutor
    from itertools import repeat
    pool = ProcessPoolExecutor(jobs, initializer=start_worker, initargs=(str(git.top), scratch))
    try:
        for found in pool.map(check_group, groups, repeat(args.fix), repeat(args.naming)):
            yield from found
    finally:
        pool.shutdown(cancel_futures=True)


def default_jobs():
    """Half the processors, for a machine that stays usable; all of a small one's (CI's)."""
    count = usable_processors()
    return min(max(count // 2, min(count, 4)), 16)


def usable_processors():
    """The processors this process may run on: fewer than there are where someone keeps the machine quiet."""
    if hasattr(os, 'sched_getaffinity'):
        return len(os.sched_getaffinity(0))
    if os.name == 'nt':
        import ctypes
        mine, all_there_are = ctypes.c_size_t(), ctypes.c_size_t()
        this_process = ctypes.c_void_p(-1)
        if ctypes.windll.kernel32.GetProcessAffinityMask(this_process, ctypes.byref(mine), ctypes.byref(all_there_are)):
            return bin(mine.value).count('1') or 1
    return os.cpu_count() or 1


def write_worktree_after_index(git, item, staged_after, scratch):
    """Carries the layout of what was staged into the working file: written outright when the file holds just what was
    staged, merged (git merge-file) when it has unstaged edits too. Returns a warning, or None."""
    file = git.top / item.path
    if not file.is_file():
        return None
    current, bCrlf = to_lf(file.read_bytes())
    if current == staged_after:
        return None
    if current == item.new:
        file.write_bytes(from_lf(staged_after, bCrlf))
        return None
    paths = [Path(scratch) / name for name in ('current', 'base', 'other')]
    for path, content in zip(paths, (current, item.new, staged_after)):
        path.write_bytes(content)
    result = subprocess.run(['git', 'merge-file', '-p', '--quiet', *map(str, paths)], stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE)
    if result.returncode != 0:
        return (f'{item.path}: the laid-out lines are staged, but they do not merge into the unstaged edits of the '
                'working file, which keeps its old layout there (FRT.bat style --fix after the commit)')
    file.write_bytes(from_lf(result.stdout, bCrlf))
    return None


def write_worktree(git, item, text):
    """The laid-out text into the working file, unless it changed since it was read (an editor saved it meanwhile).
    Returns a warning, or None."""
    file = git.top / item.path
    if to_lf(file.read_bytes())[0] != item.new:
        return f'{item.path}: it changed while it was laid out, so it stays as it is now (run this again)'
    file.write_bytes(from_lf(text, item.bCrlf))
    return None


def run(args):
    git = Git(args.root)
    items = collect(git, args)
    if not items:
        return 0
    formatted = []
    unformatted = []
    unsettled = []
    refused = []
    warnings = []
    naming = []
    staged = []
    with scratch_folder() as scratch:
        for item, outcome in zip(items, outcomes(git, items, args, scratch)):
            naming += [(item.path, problem) for problem in outcome.problems]
            if outcome.unsettled is not None:
                unsettled.append((item.path, outcome.unsettled))
            elif outcome.lost is not None:
                refused.append((item.path, outcome.lost))
            elif outcome.text is None:
                continue
            elif not args.fix or item.write is None:
                unformatted.append((item.path, outcome.difference))
            elif item.write == 'index':
                staged.append((item, outcome.text))
                formatted.append((item.path, outcome.difference))
            else:
                warning = write_worktree(git, item, outcome.text)
                if warning:
                    warnings.append(warning)
                else:
                    formatted.append((item.path, outcome.difference))
        if staged:
            git.stage([(item.path, item.mode, from_lf(text, item.bCrlf)) for item, text in staged], scratch)
            warnings += filter(None, [write_worktree_after_index(git, item, text, scratch) for item, text in staged])
    if bLegacyNames and not args.all and not git.bHead:
        # A repository's first commit holds what FRT.bat new copied from a template, legacy names included, and nothing says
        # which names in it a person chose: none is judged until the rename pass.
        naming = []
    if naming and bLegacyNames and not args.all:
        # A type, macro or namespace that another file already declares was moved here: legacy too.
        known = declared_elsewhere(git, git.merge_base(args.base) if args.base else 'HEAD', [p for _, p in naming])
        naming = [(path, problem) for path, problem in naming if (problem.category, problem.name) not in known]
    return report(args, formatted, unformatted, unsettled, refused, warnings, naming)


def report(args, formatted, unformatted, unsettled, refused, warnings, naming):
    if args.claude_hook:
        if formatted:
            context = 'Tools/Lint/Style.py laid out ' + '; '.join(
                f'{path} (lines {describe_lines(difference.lines)})' for path, difference in formatted) + \
                ' after this edit (Docs/CodeStyle.md); read the file again before the next edit of those lines.'
            print(json.dumps({'hookSpecificOutput': {'hookEventName': 'PostToolUse', 'additionalContext': context}}))
        return 0
    for path, difference in formatted:
        where = ' and staged' if args.staged else ''
        print(f'Style: laid out{where} {path} (lines {describe_lines(difference.lines)})')
    for warning in warnings:
        print(f'Style: warning: {warning}')
    fix = 'FRT.bat style --fix' + ''.join(f' --{each}' for each in ('staged', 'all', 'whole') if getattr(args, each))
    # A file is named to fix it where it was named to check it, and in a commit already made, where nothing is changed.
    bNamed = bool(args.paths) or bool(args.base) and bWholeFiles
    for path, difference in unformatted:
        print(f'STYLE001 {path}: lines {describe_lines(difference.lines)} are not laid out as Docs/CodeStyle.md says '
              f'({fix}{" " + path if bNamed else ""}):')
        print(difference.shown)
    for path, lines in unsettled:
        print(f'STYLE002 {path}: lines {describe_lines(lines)} change on every run of the layout, so the file keeps '
              'the one it has: write them another way (a comment after code that goes on below it does this at times).')
    for path, line in refused:
        print(f'STYLE003 {path}:{line}: the layout would change what the code says from this line on, so the file keeps the '
              'one it has: a fault of Tools/Lint/Style.py, to be mended there. Until then, write the line another way.')
    for path, problem in naming:
        hint = f' (e.g. {problem.hint})' if problem.hint else ''
        print(f'{problem.code} {path}:{problem.line}: {problem.what}: {problem.rule}{hint}')
    if naming:
        print(f'Style: {len(naming)} name(s) break the naming rules (Docs/CodeStyle.md, "Naming"). A name std or a '
              'third-party API fixes takes // NOLINT(naming) on its line, or // NOLINTNEXTLINE(naming) above it.')
    return 1 if naming or unformatted or unsettled or refused else 0


class Arguments:
    def __init__(self, argv):
        self.fix = self.staged = self.all = self.whole = self.install = self.claude_hook = False
        self.naming = True
        self.base = None
        self.root = None
        self.jobs = None
        self.paths = []
        for argument in argv:
            if argument == '--fix':
                self.fix = True
            elif argument == '--check':
                self.fix = False
            elif argument == '--staged':
                self.staged = True
            elif argument == '--all':
                self.all = True
            elif argument == '--whole':
                self.whole = True
            elif argument == '--no-naming':
                self.naming = False
            elif argument == '--install':
                self.install = True
            elif argument == '--claude-hook':
                self.claude_hook = True
            elif argument.startswith('--base='):
                self.base = argument[len('--base='):]
            elif argument.startswith('--root='):
                self.root = argument[len('--root='):]
            elif re.match(r'^--jobs=[1-9][0-9]*$', argument):
                self.jobs = int(argument[len('--jobs='):])
            elif argument in ('-h', '--help'):
                print(__doc__)
                sys.exit(0)
            elif argument.startswith('-'):
                raise StyleError(f'unknown option {argument} (--help lists them)')
            else:
                self.paths.append(argument)
        if sum(map(bool, (self.staged, self.all, self.base))) > 1:
            raise StyleError('--staged, --base and --all each choose what to check: give one')
        if self.base and self.fix:
            raise StyleError('--base checks commits that are already made: it takes no --fix')


def follows_the_style(path):
    """Whether the file is in a tree these rules are for: a checkout of the engine that has this tool (the .clang-format of
    an older one lays code out by other rules), or a project of the engine. A session edits other files too: an older
    worktree's, another repository's."""
    bProject = False
    for folder in Path(path).resolve().parents:
        if (folder / 'Engine.frtengine').is_file():
            return (folder / 'Tools/Lint/Style.py').is_file()
        bProject = bProject or any(folder.glob('*.frtproject'))
        if (folder / '.git').exists():
            break
    return bProject


def claude_hook_arguments(arguments, event):
    """The file a Claude Code Edit/Write touched, from the hook's JSON, as the files to fix; None to do nothing."""
    try:
        path = (json.loads(event).get('tool_input') or {}).get('file_path')
    except (ValueError, AttributeError):
        return None
    if not path or not is_cpp(path.replace('\\', '/')) or not follows_the_style(path):
        return None
    arguments.paths = [path]
    arguments.fix = True
    arguments.naming = False
    arguments.root = str(Path(path).parent) if Path(path).parent.is_dir() else None
    return arguments


def main(argv):
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, 'reconfigure'):
            stream.reconfigure(encoding='utf-8', errors='replace')
    try:
        arguments = Arguments(argv)
        if sys.version_info < (3, 11) and not arguments.claude_hook:
            raise StyleError('this is Python ' + sys.version.split()[0] + ': the style tools need Python 3.11 or newer')
        event = None
        bInTools = os.environ.get('FRT_STYLE_IN_TOOLS') == '1'
        if arguments.claude_hook:
            # First of all: most edits are of other files, and an edit never waits for an install.
            event = sys.stdin.buffer.read()
            arguments = claude_hook_arguments(arguments, event)
            if arguments is None or not (bInTools or tools_ready()):
                return 0
        if not bInTools:
            python = ensure_tools()
            if arguments.install:
                print(f'Style: the style tools are ready ({", ".join(PINS)}) in {tools_dir()}.')
                return 0
            if not load_tools():
                environment = dict(os.environ, FRT_STYLE_IN_TOOLS='1')
                return subprocess.run([str(python), '-I', str(Path(__file__).resolve()), *argv], input=event,
                                      env=environment).returncode
        return run(arguments)
    except StyleError as error:
        print(f'Style: {error}', file=sys.stderr)
        return 0 if '--claude-hook' in argv else 2


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
