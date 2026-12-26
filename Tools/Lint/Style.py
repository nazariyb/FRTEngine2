"""Checks and fixes the engine's C++ style (Docs/CodeStyle.md) in the files a change touches, or in all of them.

    python -I Tools/Lint/Style.py [--fix] [--staged | --base=<rev> | --all] [--whole] [--no-naming] [--jobs=<n>]
                                  [<file>...]
    FRT.bat style [--fix] [--staged | --base=<rev> | --all] [--whole] [<file>...]

Four steps over each C++ file in scope:
  1. `virtual` written where a member function says `override` without it (Style.py's own: clang-format cannot);
  2. clang-format 19.1.5 with the repository's .clang-format. What it would spoil is put away meanwhile (Style.py's own):
     the rows of a braced list that breaks right after its `{` (see Rows), string literals side by side (Literals) and
     line comments, so that the code before one is laid out as if it were not there (Comments);
  3. what clang-format wraps as no one here would (Style.py's own): the blanks before parentheses, parameters, conditional
     expressions, braced lists and lambdas of more than one line, lines that go on far to the right, and lines broken
     although what is on them fits; and exactly two blank lines around a class definition and a namespace;
  4. the naming rules (NAME001-NAME011), read with tree-sitter: reported, never fixed, since a rename reaches
     every use and only a person can pick the meaning a name should carry.
Steps 1 to 3 run again until they change nothing (clang-format changes some of its own output), so a check after --fix
finds nothing left. A file that does not settle in MAX_PASSES keeps its layout and is named (STYLE002), and so does one
whose layout would say anything else than the code did (STYLE003; see lost): no fault of a step gets into a file. One that
is no code yet (an unresolved merge conflict, no UTF-8 text) is not checked, and named too (STYLE004).

Which files and lines:
  (default)      the working tree against HEAD: modified, added and untracked C++ files
  --staged       the index against HEAD (the pre-commit hook). Of a merge commit, only what the merge itself made: whole
                 files that differ from every parent's, once whole files are the rule; before that, nothing
  --base=<rev>   HEAD against its merge base with <rev>, but never what is older than these rules (CI); check only
  --all          every tracked C++ file, whole; its names too once the rename pass is made, or with --whole
  --whole        every name in the files, not only the new ones; and whole files wherever changed lines are the rule
  <file>...      only these files, within the scope; without --staged or --base, whole files are checked changed or not. One
                 that is not there or is no C++ file is an error, one that is never checked (EXCLUDED) only a remark

Until the one mass reformat (bWholeFiles below), only the changed lines are laid out and checked, so a commit never
reformats code it did not touch; from then on, whole files. Until the rename pass (bLegacyNames below), a declaration
is checked only when a change touches its line and its name is new: a legacy name (`SFoo`, `CBar`, `EBaz`) that a change
merely edits around, or moves to another file, waits for the rename pass instead of forcing it on whoever touches it.
With both made, every name of a file is checked.

Without --fix, it reports what --fix would change and every naming problem, and exits 1 when there is any. With --fix,
it applies the layout (with --staged: to the index, then to the working file, merged with unstaged edits) and exits 1
only for naming problems and files that keep their layout (STYLE002 to STYLE004, or a working file that could not be
written). Exit 2: the tools could not run. A declaration with NOLINT(naming) beside it, on any of its lines, or
NOLINTNEXTLINE(naming) above it is not checked (a name std or a third-party API fixes).

Many files are shared out among processes (--jobs=<n>: at most n, 1 for none); what is said, and its order, is the same.

Python 3.11 or newer (the pinned tree-sitter needs it) runs it, with the tools of a virtual environment of their own, made
on first use (or by --install, which FRT.bat setup runs) under %LOCALAPPDATA%\\FRTEngine\\StyleTools
(~/.cache/FRTEngine/StyleTools elsewhere; FRT_STYLE_TOOLS_DIR overrides it): clang-format, tree-sitter and
tree-sitter-cpp, pinned below.

--claude-hook: Claude Code's PostToolUse hook (.claude/settings.json). It reads the hook's JSON on standard input and
lays out the changed lines of the C++ file an Edit or a Write touched (a new file whole). While an edit has left the code
half written (a brace open until the next one) it does nothing: all below would move. Names, and the rest of the file,
wait for the commit.
"""
import contextlib
import copy
import hashlib
import itertools
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
import unicodedata
from pathlib import Path

# The tools, pinned: the same clang-format everywhere is the only way two machines agree on a layout. 19.1.5 is the
# one Visual Studio 2022 ships, so what it does while one types agrees, but for this file's own steps.
PINS = ('clang-format==19.1.5', 'tree-sitter==0.27.0', 'tree-sitter-cpp==0.23.4')
CLANG_FORMAT_VERSION = '19.1.5'

# Flip the first after the mass reformat, the second after the rename pass (Docs/CodeStyle.md, "Enforcement").
bWholeFiles = True
bLegacyNames = True

# How often the layout steps run over a file, at the most, until they change nothing. Two or three do, but of macros that
# stand on one line without a semicolon (`FRT_FIELD(A) FRT_FIELD(B)`) each pass gives only one more a line of its own.
MAX_PASSES = 20
# .clang-format's TabWidth and IndentWidth, for the columns of comments (true_comment_columns).
COLUMN_LIMIT = 120
TAB_WIDTH = 4
INDENT_WIDTH = 4
COMMENT_BLANKS = 3      # .clang-format's SpacesBeforeTrailingComments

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

    def since(self, rev):
        """The commit --base compares with: where HEAD left rev or, when that was before these rules, the one that brought them:
        what is older is not theirs to judge."""
        base, own = self.run('merge-base', rev, 'HEAD').decode().strip(), 'Tools/Lint/Style.py'
        if self.run('ls-tree', base, '--', own):
            return base
        brought = self.run('log', '--first-parent', '-m', '--diff-filter=A', '--format=%H', '-1', 'HEAD', '--', own)
        return brought.decode().strip() or base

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


HUNK = re.compile(rb'^@@ -(\d+)(?:,\d+)? \+(\d+)(?:,\d+)? @@')
DIFF_OF = re.compile(rb'^diff --git .*/(\d+)"?$', re.MULTILINE)
SHOWN_LINES = 40


class Difference:
    """What a text has that the one before it did not: its 1-based lines, and the diff to show for them; and where that is in
    the one before: its lines that went, or beside which others came. Together with its lines, those are touched that stayed
    and stand elsewhere now: beside what went with nothing in its place, or deeper in braces than before, or less deep."""

    def __init__(self, lines=(), before=(), shown='', elsewhere=()):
        self.lines = set(lines)
        self.before = set(before)
        self.shown = shown
        self.touched = self.lines | set(elsewhere)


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
        result = subprocess.run(['git', '-c', 'core.autocrlf=false', '-c', 'core.safecrlf=false',
                                 '-c', 'diff.suppressBlankEmpty=false', 'diff', '--no-index', '--text', '--no-color',
                                 '--no-ext-diff', '--no-renames', '-U1', '--diff-algorithm=histogram', '--', *map(str, sides)],
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if result.returncode not in (0, 1):
        raise StyleError('git diff --no-index failed: ' + result.stderr.decode(errors='replace').strip())
    headers = list(DIFF_OF.finditer(result.stdout))
    for header, end in zip(headers, [h.start() for h in headers[1:]] + [len(result.stdout)]):
        found[int(header.group(1))] = read_difference(result.stdout[header.end():end])
    return found


def read_difference(diff):
    """The Difference one file's part of a unified diff tells."""
    lines, gone, beside, elsewhere = set(), set(), set(), set()
    shown = []
    was = number = None
    bGone, deeper = False, 0        # whether the line before went; by how many braces the ones that stayed stand deeper
    for line in diff.split(b'\n'):
        hunk = HUNK.match(line)
        if bGone and line[:1] not in (b'+', b'-'):
            elsewhere.update((max(number - 1, 1), number))
        bGone = number is not None and line[:1] == b'-'
        if number is not None and line[:1] in (b'+', b'-'):
            code = TOKENS.sub(b'', line[1:])
            deeper += (code.count(b'{') - code.count(b'}')) * (1 if line[:1] == b'+' else -1)
        if hunk:
            end = number
            was, number = map(int, hunk.groups())
            elsewhere.update(range(end, number) if deeper else ())
        elif number is None or line[:1] not in (b'+', b'-'):
            if number is not None and line[:1] == b' ':
                elsewhere.update((number,) if deeper else ())
                was, number = was + 1, number + 1
            continue
        elif line[:1] == b'+':
            lines.add(number)
            beside.add(max(was, 1))
            number += 1
        else:
            gone.add(was)
            was += 1
        shown.append(line)
    head = ['    ' + line.decode('utf-8', errors='replace').replace('\t', '→   ') for line in shown[:SHOWN_LINES]]
    if len(shown) > SHOWN_LINES:
        head.append(f'    ... ({len(shown) - SHOWN_LINES} more lines)')
    return Difference(lines, gone or beside, '\n'.join(head), elsewhere)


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

    def without(self, new, old):
        """The same file with these texts, which lack something of its own."""
        item = copy.copy(self)
        item.new, item.old = new, old
        return item


def named_paths(git, paths, bOnDisk):
    """The files named on the command line, as paths from the repository's top; None when none is. bOnDisk: they are read
    there, not from the index or a commit."""
    if not paths:
        return None
    wanted = set()
    for given in paths:
        full = Path(given) if Path(given).is_absolute() else Path.cwd() / given
        try:
            path = full.resolve().relative_to(git.top.resolve()).as_posix()
        except ValueError:
            raise StyleError(f'{given} is not in this repository ({git.top})')
        if bOnDisk and not full.is_file():
            raise StyleError(f'{given} is ' + ('a folder: name the files in it' if full.is_dir() else 'not there'))
        if not path.lower().endswith(CPP_EXTENSIONS):
            raise StyleError(f'{given} is not a C++ file')
        if EXCLUDED.search(path):
            print(f'Style: {given} is not checked, as no third-party, generated or frozen file is', file=sys.stderr)
        wanted.add(path)
    return wanted


def collect(git, args):
    wanted = named_paths(git, args.paths, not (args.staged or args.base))
    # An edit moves no line but its own: the session that made it knows the others by their numbers.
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
        changes = [change for change in git.changes(git.since(args.base), 'HEAD', '--') if chosen(change.path)]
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
# The value of an unnamed pointer (`FString* = nullptr`) or a bit-field (`uint16 A : 15 = 3`), and what stands before `friend`.
UNREAD_VALUE = re.compile(rb'(?<=\*)([ \t]*)=[ \t]*nullptr(?=[ \t]*[,)])|(?<=\w)([ \t]*:[ \t]*\d+)[ \t]*=[ \t]*\w+(?=[ \t]*;)')
BEFORE_FRIEND = re.compile(rb'\[\[\w+\]\](?=[ \t]+(?:constexpr[ \t]+)?friend\b)')
EMPTY_BRACES = re.compile(rb'=[ \t]*\{[ \t]*\}')
DELETED = re.compile(rb'=[ \t]*delete(?=[ \t]*;)')
MACRO_STATEMENT = re.compile(rb'(?:^|(?<=[{};]))[ \t]*([A-Z][A-Z0-9_]{2,}|frt_assert)[ \t]*\(', re.MULTILINE)
PARENTHESES = re.compile(rb'[()]')
NEXT = re.compile(rb'[ \t]*(?://[^\n]*)?\s*')       # behind a comment on the same line too
GOES_ON = re.compile(rb'(?!//|/\*)[^\w{}#\[~\s]|(?:u8|[uUL])?R?"')
SYNTHETIC_FUNCTION = b'__frt_macro'


def blank(data):
    return bytes(c if c == 10 else 32 for c in data)


def prepare(data):
    """The source as tree-sitter can read it, byte for byte the same length, so offsets and lines hold for the real
    text: NOISE, MEMBER_POINTER, UNREAD_VALUE and BEFORE_FRIEND blanked, `->*` made `->`; `= {}` (a default argument
    tree-sitter misreads) made `= 0`; a call of a macro that is a statement without a `;` (FRT_FIELD(...), first on its
    line or in a body) blanked, and one followed by a body (TEST(Suite, Name) { ... }) made a function header, so the body
    parses as a function."""
    out = NOISE.sub(lambda m: MEANS.get(m.group(0), b'').ljust(len(m.group(0))), data)
    if b'::*' in out:
        out = MEMBER_POINTER.sub(lambda m: b' ' * len(m.group(0)), out)
    out = UNREAD_VALUE.sub(lambda m: (m.group(1) or m.group(2) or b'').ljust(len(m.group(0))), out)
    out = BEFORE_FRIEND.sub(lambda m: b' ' * len(m.group(0)), out).replace(b'->*', b'-> ')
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
        if GOES_ON.match(out, after) or out[:start].rstrip().endswith(b','):
            continue        # or it is an element of a list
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
        code = prepare(data)
        tree = self.parser.parse(code)
        if tree.root_node.has_error and DELETED.search(code):       # it knows `= delete` in a class only
            known = {node.start_byte for node in find(tree, 'delete_method_clause')}
            code = DELETED.sub(lambda m: m.group(0) if m.start() in known else b'= 0'.ljust(len(m.group(0))), code)
            tree = self.parser.parse(code)
        return tree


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


def held_by(holders, node):
    """The node, or what it is in, that one of the holders holds itself, or an #if, or the top of the tree: its statement, say.
    The top is an ERROR where tree-sitter could not read enough of a file."""
    while (node.parent.parent is not None and node.parent.type not in holders
           and not node.parent.type.startswith('preproc_')):
        node = node.parent
    return node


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
    edits = set()       # one declaration can hold two functions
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
        # One without a type is a destructor, or a macro before its name is the type: `STDMETHODIMP_(ULONG) Run () override`.
        name = declarator.child_by_field_name('declarator')
        bTyped = node.child_by_field_name('type') is not None or name is not None and name.type == 'destructor_name'
        if first is not None and bTyped and not cut_off(node):
            edits.add(first.start_byte)
    for offset in sorted(edits, reverse=True):
        data = data[:offset] + b'virtual ' + data[offset:]
    return data


def closing_braces(data, tree, changed):
    """The `}` of a braced list that begins below its `{` has a line of its own, before clang-format sees the list: nothing
    would hold the end of the last row otherwise (class Rows), and it would begin the list beside its `{`."""
    lines = data.split(b'\n')
    edits = []
    for node in find(tree, 'initializer_list'):
        closing, (first, _), (last, _) = node.children[-1], node.start_point, node.end_point
        items = [c for c in node.children[1:-1] if c.type not in (',', 'comment')]
        if (len(items) > 1 and not node.has_error and begins_below(node) and touches(changed, first + 1, last + 1)
                and line_before(data, closing.start_byte).strip()):
            edits.append((closing.prev_sibling.end_byte, closing.start_byte, b'\n' + indentation(lines[first])))
    return replaced(data, edits)


def last_arguments_up(data, tree, changed):
    """The last argument of a call that begins its line goes up beside the one before it where it fits, before clang-format
    sees it: that takes a comment behind the call's end, or one of LINE_ENDS, for the last argument's own, and keeps the line
    break before it. Parameters, and arguments one to a line, stay so unless all of them fit on one."""
    edits = []
    for node in find(tree, 'argument_list', 'parameter_list', 'template_argument_list'):
        inside = node.children[1:-1]
        if (node.start_point[0] == node.end_point[0] or node.has_error or len(inside) < 3 or inside[-2].type != ','
                or any(part.type == 'comment' or part.start_point[0] != part.end_point[0] for part in inside[-3:-1])):
            continue
        comma, last = inside[-2:]
        if last.start_point[0] != comma.end_point[0] + 1 or not touches(changed, row(comma), row(last)):
            continue
        start = last.start_byte - len(data[comma.end_byte:last.start_byte].lstrip())    # with a word prepare hid before it
        if node.type == 'parameter_list' or not any(line_before(data, c.start_byte).strip() for c in inside if c.type != ','):
            one = on_one_line(data[node.start_byte:node.end_byte])
            code = one and line_before(data, node.start_byte) + one + line_after(data, node.end_byte)
        else:
            code = line_before(data, comma.end_byte) + b' ' + line_after(data, start)
        if code and fits(code):
            edits.append((comma.end_byte, start, b' '))
    return replaced(data, edits)


def operands_of(node):
    """The operands of a chain of one operator (`A && B && C`), whose last operation the node is, and the operators."""
    sign = node.child_by_field_name('operator').type
    operands, operators = [node], []
    while operands[0].type == 'binary_expression' and operands[0].child_by_field_name('operator').type == sign:
        left, operator, right = map(operands[0].child_by_field_name, ('left', 'operator', 'right'))
        operands[:1], operators[:0] = (left, right), (operator,)
    return operands, operators


def one_below_another(operands):
    """Whether they are three or more, each of which begins below the end of the one before."""
    return len(operands) > 2 and all(b.start_point[0] > a.end_point[0] for a, b in zip(operands, operands[1:]))


def chains_by_line(tree):
    """(operands, operators) of each chain of three operands or more of one operator, each of which begins below the end of
    the one before."""
    for node in find(tree, 'binary_expression'):
        sign, above = node.child_by_field_name('operator').type, node.parent
        if node.has_error or sign in ('<<', '>>') or (
                above.type == 'binary_expression' and above.start_byte == node.start_byte
                and above.child_by_field_name('operator').type == sign):
            continue
        operands, operators = operands_of(node)
        if one_below_another(operands):
            yield operands, operators


def leading_operators(data, tree, changed):
    """An operator at the end of a line leads the next one, where the operands of its chain stand one to a line: so they
    stay (class Rows), and clang-format cannot move it past a line's end. So does one before string literals below one
    another, which keep their lines too."""
    edits = []
    for operands, operators in chains_by_line(tree):
        for before, sign, after in zip(operands, operators, operands[1:]):
            if (row(sign) == before.end_point[0] + 1 and not data[sign.end_byte:after.start_byte].strip()
                    and touches(changed, row(sign), row(after))):
                edits += moved_sign(data, before, sign, after)
    moved = {start for start, _, _ in edits}
    for before, sign, literals in before_literals(tree):
        if (row(sign) == before.end_point[0] + 1 == literals.start_point[0] and before.end_byte not in moved
                and not data[sign.end_byte:literals.start_byte].strip() and touches(changed, row(sign), row(literals))):
            edits += moved_sign(data, before, sign, literals)
    return replaced(data, sorted(edits))


def moved_sign(data, before, sign, after):
    """The edits that put an operator before the operand below it. A comment in front of it stays where it is."""
    return [(before.end_byte, sign.end_byte, data[before.end_byte:sign.start_byte].rstrip()),
            (after.start_byte, after.start_byte, sign.text + b' ')]


def before_literals(tree):
    """What stands before string literals below one another: (the operand, the operator, the literals) of each such place."""
    for literals in find(tree, 'concatenated_string'):
        node = literals
        while node.parent is not None and node.parent.start_byte == node.start_byte:
            node = node.parent
        node = node.parent
        if node is not None and node.type == 'binary_expression' and literals.start_point[0] != literals.end_point[0]:
            before, sign, after = map(node.child_by_field_name, ('left', 'operator', 'right'))
            if after.start_byte == literals.start_byte:
                yield before, sign, literals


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
           rb"|(?:(?<![0-9A-Za-z_])(?:u8|[uUL])?|(?<=\bcase)|(?<=\breturn))'(?:\\.|[^'\\\n])+'")
TOKENS = re.compile(COMMENT + rb'|' + LITERAL, re.DOTALL)
FORMAT_SWITCH = re.compile(rb'(?://|/\*)\s*clang-format (off|on)\b')

BYTE_ORDER_MARK = rb'\A\xef\xbb\xbf'
NUMBER = rb"\.?[0-9](?:'[0-9A-Za-z_]|[eEpP][+-]|[0-9A-Za-z_.])*"
# The signs a blank would part into others. Not `>>`: it may close two templates, with a blank in it or without.
SIGN = rb'<=>|<<=?|->\*?|\.\.\.|\.\*|::|\+\+|--|&&|\|\||##|[-+*/%^&|=!<>]='
# Numbers and words are read whole, so what stands behind one is not a part of it.
PIECES = re.compile(BYTE_ORDER_MARK + rb'|' + COMMENT + rb'|(?:' + LITERAL.replace(rb'(?<![0-9A-Za-z_])', b'')
                    + rb')[0-9A-Za-z_]*|\\\n|\n|' + NUMBER + rb'|[0-9A-Za-z_\x80-\xff]+|' + SIGN + rb'|\S', re.DOTALL)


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
        elif piece != b'\xef\xbb\xbf':
            if bDirective and piece == b'(' and match.start() == end and pieces[-3:-1] == [b'#', b'define']:
                piece = b'define('      # its parameters, which behind a blank would be its body
            elif bDirective and match.start() != end and names_a_file(pieces):
                piece = b' ' + piece    # in a file's name a blank counts
            bDirective = bDirective or bFirst and piece == b'#'
            bFirst = False
        pieces.append(piece)
        starts.append(match.start())
        end = match.end()
    if bDirective:
        pieces.append(b'\n')       # the last line ends its directive too
        starts.append(len(data))
    return pieces, starts


def names_a_file(pieces):
    """Whether what comes next goes on with a file's name, in the directive that these pieces end with."""
    begin = next(number for number in range(len(pieces) - 1, -1, -1) if pieces[number] == b'#')
    return len(pieces) > begin + 2 and pieces[begin + 1] in (b'include', b'include_next', b'import', b'embed')


def lost(old, new, macros=()):
    """The first line (1-based) of old that new no longer says, None when it says all of it. A layout step may move the
    white space between the pieces, and add `virtual` (add_virtual) and braces around a statement (clang-format's
    InsertBraces), nothing else: whatever goes wrong in one, or in clang-format, no file is written that means something
    else. macros: the names of those that are a statement without a semicolon."""
    pieces, starts = pieces_of(old)
    now, _ = pieces_of(new)
    seen = []       # how many of the pieces come before each of now
    added = set()
    at = 0
    for number, piece in enumerate(now):
        seen.append(at)
        if at < len(pieces) and piece == pieces[at]:
            at += 1
        elif piece in (b'virtual', b'}') or piece == b'{' and is_behind_a_head(now, number):
            added.add(number)
        else:
            break
    else:
        begin = {number for number, place in enumerate(seen) if number not in added and 0 < place < len(starts)
                 and b'\n' in old[starts[place - 1]:starts[place]]} if added else ()
        wrong = misplaced_brace(now, added, begin, macros)
        if at == len(pieces) and wrong is None:
            return None
        at = at if at < len(pieces) else seen[wrong] - (now[wrong] == b'{')       # the head that the brace stands behind
    return old.count(b'\n', 0, starts[min(at, len(starts) - 1)] if starts else 0) + 1


BEGINS_A_STATEMENT = re.compile(rb'(?s)[0-9A-Za-z_\x80-\xff"\'].*|[(\[{*~!;#]|::|\+\+|--')


def is_behind_a_head(pieces, number):
    """Whether a `{` that a step added stands behind the head of a statement and before the beginning of another. In
    half-written code (a parenthesis too many in a condition) clang-format puts them anywhere."""
    before, after = (next((pieces[n] for n in numbers if not pieces[n].startswith((b'//', b'/*'))), b'')
                     for numbers in (range(number - 1, -1, -1), range(number + 1, len(pieces))))
    return before in (b')', b']', b'else', b'do') and BEGINS_A_STATEMENT.fullmatch(after) is not None


def misplaced_brace(pieces, added, begin, macros):
    """The first of the added braces that does not stand with its other half around one whole statement of the code as it
    was, in which the pieces in begin were the first on their lines; None when all do. Where only some lines are laid out,
    clang-format gives the `}` of an outer statement to one in it: code leaves a loop, or an `else` goes to another `if`.
    Each configuration of the code has to be right."""
    for kept in configurations(pieces) if any(pieces[number] != b'virtual' for number in added) else ():
        opened, pairs = [], {}
        for number in kept:
            if pieces[number] == b'{':
                opened.append(number)
            elif pieces[number] == b'}' and opened:
                first = opened.pop()
                if first in added:
                    pairs[first] = number
        never_closed = next((number for number in opened if number in added), None)
        if never_closed is not None:
            return never_closed
        # Without those pairs it has to be the code as it was, in which each piece stands at the place noted here.
        without = {*pairs, *pairs.values(), *(number for number in added if pieces[number] == b'virtual')}
        code, places = [], {}
        for number in kept:
            places[number] = len(code)
            if number not in without:
                code.append(pieces[number])
        was = [pieces[number] for number in kept if number not in added]
        if code != was:
            # An added brace closes what another one did: the fault of the last pair that begins above, not in another one.
            wrong = next((at for at, (now, before) in enumerate(zip(code, was)) if now != before), len(was))
            blamed, end = kept[-1], -1
            for first, last in sorted(pairs.items()):
                if first > end and places[first] <= wrong:
                    blamed, end = first, last
            return blamed
        first_ones = {places[number] for number in kept if number in begin}
        for first, last in sorted(pairs.items()):
            if statement_end(code, places[first], first_ones, macros) != places[last]:
                return first
    return None


def configurations(pieces):
    """The numbers of the pieces of each configuration of the code, without comments and directives: as many of them as have
    every branch of each #if in one, and no branch of it in one where it has no #else."""
    around = [[[], [], False]]      # of the code and each #if around: the ways through its branches, the one at hand, an #else
    number = 0
    while number < len(pieces) or len(around) > 1:
        word = pieces[number + 1] if pieces[number:number + 1] == [b'#'] else b'endif' if number >= len(pieces) else None
        if word is None:
            if not pieces[number].startswith((b'//', b'/*')):
                around[-1][1].append(number)
        elif word.startswith(b'if'):
            around.append([[], [], False])
        elif len(around) > 1 and (word.startswith(b'el') or word == b'endif'):
            ways, branch, bElse = around.pop()
            ways = [*ways, *ways_through(branch)]
            if word == b'endif':
                around[-1][1].append(ways if bElse else [*ways, []])
            else:
                around.append([ways, [], word == b'else'])
        if word is not None and number < len(pieces):
            number = next((n for n in range(number, len(pieces)) if pieces[n] == b'\n'), number)
        number += 1
    return ways_through(around[0][1])


def ways_through(branch):
    """The ways through code that is given as the numbers of its pieces and, for each #if in it, a list of the ways through
    that."""
    most = max((len(part) for part in branch if isinstance(part, list)), default=1)
    return [[number for part in branch for number in (part[way % len(part)] if isinstance(part, list) else (part,))]
            for way in range(most)]


OPEN, CLOSED = (b'(', b'[', b'{'), (b')', b']', b'}')
A_WORD = re.compile(rb'(?s)[0-9A-Za-z_\x80-\xff"\'].*')
NO_MACRO = re.compile(rb'return|throw|new|delete|sizeof|decltype|alignas|goto|co_\w+|__\w+')    # goes on behind its parentheses
BEGINS_WITH_A_SIGN = re.compile(rb'\+\+|--|::|[~!*&(\[]')


def behind_bracket(code, at):
    """The place behind the bracket that opens there."""
    depth = 0
    for number in range(at, len(code)):
        depth += (code[number] in OPEN) - (code[number] in CLOSED)
        if depth <= 0:
            return number + 1
    return len(code)


def behind_label(code, at):
    """The place behind the `:` of a label that goes on there: `case A::B:` or a name's."""
    asked = 0
    while at < len(code) and (code[at] != b':' or asked):
        asked += (code[at] == b'?') - (code[at] == b':')
        at = behind_bracket(code, at) if code[at] in OPEN else at + 1
    return at + 1


def statement_end(code, at, begin, macros):
    """The place behind the statement that begins there; None where only its author can tell. The call of a macro with a word
    or a block behind it may be a statement of its own, or a loop and its body. So may one with a sign behind it that can
    begin a statement, and a word alone on its line, for which it counts what was the first on its line (begin)."""
    while at < len(code):
        while code[at:at + 2] == [b'[', b'[']:
            at = behind_bracket(code, at)
        word, rest = b''.join(code[at:at + 1]), at + 1
        if word == b'case' or A_WORD.fullmatch(word) and code[rest:rest + 1] == [b':']:
            at = behind_label(code, rest)
            continue
        if word in (b'if', b'for', b'while', b'switch'):
            while code[rest:rest + 1] in ([b'constexpr'], [b'consteval'], [b'co_await'], [b'!']):
                rest += 1
            at = behind_bracket(code, rest) if code[rest:rest + 1] == [b'('] else rest
            if word == b'if':
                at = statement_end(code, at, begin, macros)
                if at is None or code[at:at + 1] != [b'else']:
                    return at
                at += 1
            continue
        if word == b'do':
            at = statement_end(code, rest, begin, macros)
            return None if at is None else behind_bracket(code, at + 1) + 1     # and `while (...);`
        if word == b'{':
            return behind_bracket(code, at)
        if word == b'try':
            at = behind_bracket(code, rest)
            while code[at:at + 1] == [b'catch']:
                at = behind_bracket(code, behind_bracket(code, at + 1))
            return at
        if code[rest:rest + 1] == [b'('] and A_WORD.fullmatch(word):
            behind = behind_bracket(code, rest)
            after = b''.join(code[behind:behind + 1])
            if word in macros:
                return behind + (after == b';')
            if (after == b'{' or A_WORD.fullmatch(after) or behind in begin and BEGINS_WITH_A_SIGN.fullmatch(after)) and (
                    not NO_MACRO.fullmatch(word)):
                return None
        elif (rest in begin and A_WORD.fullmatch(word) and A_WORD.fullmatch(b''.join(code[rest:rest + 1]))
              and not NO_MACRO.fullmatch(word)):
            return None
        while at < len(code) and code[at] != b';':
            if code[at] in CLOSED:
                return None
            at = behind_bracket(code, at) if code[at] in OPEN else at + 1
        return at + 1 if at < len(code) else None
    return None


def same_lines(new, old, lines):
    """The lines of old that say what these of new do, two texts that differ only in their layout."""
    pieces, starts = pieces_of(old)
    now, places = pieces_of(new)
    found = set()
    at = 0
    for piece, place in zip(now, places):
        if at == len(pieces):
            break
        if new.count(b'\n', 0, place) + 1 in lines:
            found.add(old.count(b'\n', 0, starts[at]) + 1)
        at += piece == pieces[at]
    return found or {1}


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


def switched_off(data):
    """(start, end) of what stands between each `// clang-format off` and the `on` that ends it, their own lines apart."""
    found = []
    off = None
    for match in TOKENS.finditer(data):
        switch = FORMAT_SWITCH.match(match.group(0))
        if switch and switch.group(1) == b'off' and off is None:
            off = data.find(b'\n', match.end()) + 1 or len(data)
        elif switch and switch.group(1) == b'on' and off is not None:
            found.append((off, max(off, data.rfind(b'\n', 0, match.start()) + 1)))
            off = None
    return found + ([(off, len(data))] if off is not None else [])


def off_again(old, new):
    """The new text with what clang-format is switched off for as it was in the old one."""
    if old == new or b'clang-format off' not in old:
        return new
    return replaced(new, [(*now, old[start:end]) for now, (start, end) in zip(switched_off(new), switched_off(old))])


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


MADE_COLUMN = re.compile(rb'[^\s/]  +[^\s/]')     # more than one blank within a row
ROW = re.compile(rb'(?m)^([ \t]*)FrtRow(\d+)x,|FrtRow(\d+)x,')
LINE_ENDS = b'//FrtLineEnds'      # a comment that keeps the end of its line, as any does, and goes again; it may hold blanks
SEEN_COMMENT = re.compile(rb'//\s*(?:clang-format (?:off|on)\b|IWYU pragma:)')      # says something to clang-format
EMPTY_SPLICED = re.compile(rb'//[ \t]*\\(?=\n)')
# `.Name = {` of a list in several lines, for clang-format `.NameFrtIs {`: with the `=` it finds no layout for them.
NAMED_LIST = re.compile(rb'(?<=[0-9A-Za-z_])[ \t]*=[ \t]*\{$')
NAMED_LIST_AWAY = re.compile(rb'FrtIs[ \t]*\{')


def holds_statements(node):
    """Whether what tree-sitter takes for a braced list is the block behind an `else` under an #if, or the body of a class
    it cannot read: a `;` stands in it outside of other brackets, or `public:`."""
    pieces, _ = pieces_of(node.text[1:-1])
    depth = 0
    for piece, after in zip(pieces, [*pieces[1:], b'']):
        depth += (piece in OPEN) - (piece in CLOSED)
        if depth == 0 and (piece == b';' or after == b':' and piece in (b'public', b'protected', b'private')):
            return True
    return False


def spaces(width):
    return b'\t' * (width // TAB_WIDTH) + b' ' * (width % TAB_WIDTH)


def columns(line):
    """How wide a line, or the beginning of one, is on the screen."""
    if line.isascii():
        return len(line.expandtabs(TAB_WIDTH))
    line = line.decode('utf-8', errors='replace').expandtabs(TAB_WIDTH)
    return sum(0 if unicodedata.combining(c) else 2 if unicodedata.east_asian_width(c) in 'FW' else 1 for c in line)


class Rows:
    """The rows of a text's braced lists, kept while clang-format lays the text out.

    The rows of a list that breaks right after its `{` are its author's: they say what clang-format cannot know (the three
    indices of a triangle, one case and what it must give). It packs such a list anew or, when a comma ends it, gives each
    element a line of its own. So a list with several elements on a line, with columns made by hand or with comments behind
    its rows is put away row by row: each is one name for clang-format, which places it and the closing brace. Then the
    row stands there again with its own blanks in it, in two lines if it is wider than the limit. Of any other list, of one
    element to a line, only the line ends are held, and so are those around an element that needs more than a line: that one
    is clang-format's. A list tree-sitter cannot read, one with a directive in it say, stays as it is, and so does one with
    `// clang-format off` in it.

    Three operands or more of one operator that stand one to a line, the conditions of a rule or the parts of a sum, stay so
    too: the ends of their lines are held."""

    def __init__(self, data, tree, changed):
        self.kept = []      # (the whitespace the stand-in is written behind, the row's own, the row in pieces, its comment)
        self.lines = data.split(b'\n')
        closed = closed_lines(data)
        spliced = spliced_lines(data)
        # (line, column) behind which a line's end is held, unless there is more on it.
        ends = {operand.end_point for operands, _ in chains_by_line(tree) for operand in operands[:-1]}
        ends.update(before.end_point for before, sign, _ in before_literals(tree) if sign.start_point[0] > before.end_point[0])
        named = set()       # the lines that end in the `{` of a named element's list
        stand_ins = []
        done = 0
        for node in find(tree, 'initializer_list', 'enumerator_list'):
            opening, closing = node.children[0], node.children[-1]
            inside = node.children[1:-1]
            items = [c for c in inside if c.type not in (',', 'comment')]
            if (node.start_byte < done or opening.type != '{' or closing.type != '}' or closing.is_missing or not items
                    or items[0].start_point[0] == opening.start_point[0] or opening.start_point[0] in spliced):
                continue
            bDirective = node.has_error or any(c.type.startswith(('preproc', '#')) for c in inside)
            switch = next(filter(None, (FORMAT_SWITCH.match(c.text) for c in inside)), None)
            if bDirective or switch and switch.group(1) == b'off':
                if not holds_statements(node):
                    done = node.end_byte
                    self.put_away_whole(opening, closing, closed, stand_ins, changed)
                if bDirective or done == node.end_byte:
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
                    or c.type != 'comment' and columns(indent + c.text) >= COLUMN_LIMIT
                    for n in range(c.start_point[0], c.end_point[0] + 1)}
            tall.update(closed.intersection(range(opening.start_point[0], closing.start_point[0] + 1)))
            rows = range(opening.start_point[0] + 1, closing.start_point[0] + 1)
            bOneToALine = all(not self.before(c).strip() for c in items)
            if bOneToALine and not (
                    node.type == 'initializer_list' and any(c.type == 'comment' and self.before(c).strip() for c in inside)
                    or any(MADE_COLUMN.search(TOKENS.sub(b'x', self.lines[n][:end].strip())) for n, end in code.items())):
                rows = []
            bComma = any(c.type == ',' and c.start_byte > items[-1].start_byte for c in inside)
            last = items[-1].end_point[0]
            # A name below a last element that is not put away and has no comma would go on with it: a comment there stays one.
            bGoesOn = last in tall and not bComma
            rows = [n for n in rows if n not in tall
                    and not (bGoesOn and n > last and n not in code and n != closing.start_point[0])]
            if bOneToALine or tall:
                # Each line that ends with an element and its comma, or with the last one; a comma further down goes up.
                ends.update(c.end_point for c in inside if c.type == ',' or c == items[-1] and not bComma)
            if node.parent.type == 'initializer_pair':
                named.add(opening.start_point[0])
            ends.update((n, len(self.lines[n])) for n in rows if n != closing.start_point[0])
            begins = {}     # the columns its elements begin at, by their line
            for item in items:
                begins.setdefault(item.start_point[0], []).append(item.start_point[1])
            for number in rows:
                bLast = number == closing.start_point[0]
                line = self.lines[number][:closing.start_point[1] if bLast else None]
                row = line.strip()
                if not row:
                    continue
                # A row no change touches stays as it is; the others can be broken before each of their elements.
                blanks = line[:line.index(row)]
                bTouched = touches(changed, number + 1, number + 1)
                cuts = [column - len(blanks) for column in begins.get(number, ())][1:] if bTouched else []
                gap = line[len(blanks) + len(row):] if bLast or not bTouched else b''
                stand_ins.append((number, len(line), indent + b'FrtRow%dx,' % len(self.kept) + gap))
                self.kept.append((indent, blanks, [row[a:b] for a, b in zip([0, *cuts], [*cuts, len(row)])],
                                  len(blanks) + len(row) - code.get(number, 0)))
        ends = {n for n, at in ends if n not in spliced and re.fullmatch(rb'\s*(/\*.*\*/\s*)?', self.lines[n][at:])}
        ends.update(n for n, _, _ in stand_ins if self.lines[n])
        for number, end, text in stand_ins:
            rest = self.lines[number][end:]
            self.lines[number] = text + rest
            if rest.strip():
                ends.discard(number)        # the closing brace
        for number in ends:
            line = self.lines[number].rstrip(b' \t')
            bTouched = touches(changed, number + 1, number + 1)
            self.lines[number] = line + b' ' + LINE_ENDS + (b'' if bTouched else self.lines[number][len(line):] + b'.')
        for number in named:
            self.lines[number] = NAMED_LIST.sub(b'FrtIs {', self.lines[number])
        self.text = b'\n'.join(self.lines)

    def put_away_whole(self, opening, closing, closed, stand_ins, changed):
        """All lines of a list, whatever is in them."""
        first, last = opening.start_point[0] + 1, closing.start_point[0]
        lines = {n: self.lines[n][:closing.start_point[1] if n == last else None] for n in range(first, last + 1)}
        own = [n for n, line in lines.items() if line.strip() and not line.lstrip().startswith(b'#')]
        if not own or any(line.endswith(b'\\') for line in lines.values()):
            return
        indent = min((indentation(lines[n]) for n in [n for n in own if n not in closed] or own[:1]), key=columns)
        for number, line in lines.items():
            if line.strip():
                bFixed = number in closed or line.lstrip().startswith(b'#')
                blanks = b'' if bFixed else indentation(line)
                row = line if bFixed else line.strip(b' \t')
                gap = b'' if touches(changed, number + 1, number + 1) and number != last else line[len(blanks) + len(row):]
                stand_ins.append((number, len(line), indent + b'FrtRow%dx,' % len(self.kept) + gap))
                self.kept.append((None if bFixed else indent, blanks, [row], 0))

    def before(self, node):
        return self.lines[node.start_point[0]][:node.start_point[1]]

    def put_back(self, data):
        def row(match):
            if match.group(3) is not None:
                return b''.join(self.kept[int(match.group(3))][2])
            now = match.group(1)
            indent, blanks, pieces, comment = self.kept[int(match.group(2))]
            stood = columns(blanks)
            if now != indent and indent is not None:
                blanks = spaces(columns(now) + max(0, columns(blanks) - columns(indent)))
            further = max(0, columns(blanks) - stood)       # as clang-format has it for now: it goes back (far_right)
            rows = [blanks + pieces[0]]
            for number, piece in enumerate(pieces[1:], 2):
                code = rows[-1] + piece
                if number == len(pieces) and comment > 0:
                    code = code[:-comment]
                if columns(code.rstrip()) - further <= COLUMN_LIMIT:
                    rows[-1] += piece
                else:
                    rows[-1] = rows[-1].rstrip()
                    rows.append(blanks + piece)
            return b'\n'.join(rows)
        data = NAMED_LIST_AWAY.sub(b' = {', data)
        return ROW.sub(row, data)


class Literals:
    """The string literals that stand side by side on a line (`"\\x80" "b"`, a name and its value in hex), kept there while
    clang-format lays the text out: it gives each a line of its own. It sees one literal in their place."""

    PARTED = '⟦·⟧'.encode()       # as wide as what it stands for, `" "`
    PLAIN = re.compile(rb'(u8|[uUL])?"')

    def __init__(self, data, changed):
        self.kept = []
        self.text = data
        if not re.search(rb'"[ \t]+(?:u8|[uUL])?"', data) or self.PARTED in data:
            return
        edits = []
        before = None
        closed = closed_lines(data) if b'clang-format off' in data else ()
        for literal in TOKENS.finditer(data):
            prefix = self.PLAIN.match(literal.group(0))
            between = data[before.end():literal.start()] if before else b''
            if before and prefix and between and not between.strip(b' \t'):
                number = data.count(b'\n', 0, literal.start()) + 1
                bTouched = touches(changed, number, number) and number - 1 not in closed
                edits.append((before.end() - 1, literal.start() + prefix.end(), self.PARTED))
                self.kept.append(b'"' + (b' ' if bTouched else between) + prefix.group(0))
            before = literal if prefix else None
        self.text = replaced(data, edits)

    def put_back(self, data):
        kept = iter(self.kept)
        return re.sub(self.PARTED, lambda match: next(kept), data) if self.kept else data


class AccessComments:
    """The comments behind access specifiers (`private:   // for the tools`), taken away while a text is laid out: where only
    comments follow, clang-format takes the specifier for something else."""

    WORD = re.compile(rb'\b(?:public|protected|private)\b\s*:(?!:)')
    COMMENT = re.compile(rb'([ \t]*)(//[^\n]*(?<!\\))(?=\n|\Z)')

    def __init__(self, data):
        self.kept = {}      # by the number of the specifier: the blanks before the comment, and the comment
        self.text = data
        if not re.search(self.WORD.pattern + rb'[ \t]*//', data):
            return
        edits = []
        for number, word in enumerate(self.words(data)):
            comment = self.COMMENT.match(data, word.end())
            if comment and not SEEN_COMMENT.match(comment.group(2)):
                self.kept[number] = comment.groups()
                edits.append((word.end(), comment.end(), b''))
        self.text = replaced(data, edits)

    def words(self, data):
        """The specifiers in the code, not those in a comment or a string."""
        return self.WORD.finditer(TOKENS.sub(lambda token: blank(token.group(0)), data))

    def put_back(self, data, changed, before):
        """before: those of the text before the change, which has none of what was typed since."""
        edits = []
        known = set(before.kept.values())
        for number, word in enumerate(self.words(data) if self.kept else ()):
            if number in self.kept:
                line = data.count(b'\n', 0, word.start()) + 1
                blanks, comment = self.kept[number]
                if touches(changed, line, line) or self.kept[number] not in known:
                    blanks = b' ' * COMMENT_BLANKS
                edits.append((word.end(), word.end(), blanks + comment))
        return replaced(data, edits)


def taken_along(data, tree, changed):
    """The changed lines and the comments on lines of their own that clang-format lays out along with them: those in a
    statement or an enum that one of them is in, those right below one that ends in a comment, and the rest of a run of such
    comments. As lines it is not to touch they would come out beside the comment above."""
    lines = data.split(b'\n')
    found = set(changed)
    runs = []       # of comments below one another that have their lines to themselves: the first line, the last
    ends = set()
    for node in in_order(find(tree, 'comment')):
        first, last = row(node), node.end_point[0] + 1
        ends.add(last)
        if line_before(data, node.start_byte).strip():
            continue
        part = held_by(HOLDS_STATEMENTS[:5], node)
        if part != node and touches(changed, row(part), part.end_point[0] + 1):
            found.update(range(first, last + 1))
        if runs and runs[-1][1] == first - 1:
            runs[-1][1] = last
        else:
            runs.append([first, last])
    for first, last in runs:
        if touches(found, first, last) or first - 1 in ends and first - 1 in found:
            found.update(range(first, last + 1))
    return found


class Comments:
    """The line comments of a text, kept while clang-format lays the text out: it sees each as two characters. It would
    break the code before a comment that does not fit behind it, and end a column of comments at one."""

    def __init__(self, data, changed):
        self.kept = []
        self.below = {}     # of comments below a directive's: whether each stands in that one's column, and its blanks
        self.changed = changed
        self.code = []          # what stands before each
        self.numbers = []       # and in which line of the text, from 0
        self.runs = []      # the comments clang-format gave one column, and whether some of LINE_ENDS were among them
        self.order = []     # which of ours each line comment of the text is, None for one clang-format did not see so
        self.moved = set()      # the lines of those moved for clang-format (apart)
        self.own = {}       # see on_their_own
        self.untouched = []     # the line of each, None where a change touches it
        self.text = data
        if b'//' in data and not EMPTY_SPLICED.search(data):
            self.text = TOKENS.sub(self.put_away, data)
            places = list(comment_places(self.text, b'//'))
            lines = data.split(b'\n')
            self.untouched = [None if touches(changed, number + 1, number + 1) else lines[number] for number, _ in places]
            self.code = [lines[number][:at] for number, at in places]
            self.numbers = [number for number, _ in places]
            self.own = dict(self.on_their_own(self.text, places))
            self.text = self.apart(self.text, places)

    def put_away(self, match):
        comment = match.group(0)
        if not comment.startswith(b'//') or b'\n' in comment or SEEN_COMMENT.match(comment):
            return comment
        whole = comment.rstrip()
        self.kept.append(comment if whole.endswith(b'\\') else whole)      # at the line's end it would join the next line
        return b'//' + comment[len(self.kept[-1]):]

    def apart(self, data, places):
        """clang-format takes a comment below a directive's own for a part of the directive, and joins the two with a
        backslash, unless it stands further left than the directive."""
        lines = data.split(b'\n')
        above = None        # the column of the directive's comment
        for index, (number, at) in enumerate(places):
            code = lines[number][:at]
            if code.lstrip().startswith(b'#'):
                above = number, columns(code)
            elif above is not None and number == above[0] + 1 and not code.strip():
                self.below[index] = columns(code) == above[1], code
                lines[number] = lines[number][at:]
                self.moved.add(number + 1)
                above = number, above[1]
            else:
                above = None
        return b'\n'.join(lines) if self.below else data

    @staticmethod
    def on_their_own(data, places):
        """The comments on lines of their own right below one behind code, a run of them by its first: how many they are, whether
        they go on with that one, how much further in than the code below them they stand, and where that stands. Those that
        stand where code does, or one tab in from it, do not go on with the one above."""
        lines = data.split(b'\n')
        runs, first = {}, None
        for index, (number, at) in enumerate(places):
            above, end = places[index - 1] if index else (None, 0)
            if above != number - 1 or lines[number][:at].strip():
                first = None
            elif first is not None:
                runs[first] += 1
            elif lines[above][:end].strip():
                first = index
                runs[first] = 1
        if runs:
            code = TOKENS.sub(lambda m: blank(m.group(0)) if m.group(0).startswith((b'//', b'/*')) else m.group(0), data)
            code = code.split(b'\n')
        for index, count in runs.items():
            number, at = places[index]
            below = next((line for line in code[number + count:] if line.strip() and not line.lstrip().startswith(b'#')), b'')
            stands, inner = columns(lines[number][:at]), columns(indentation(below))
            bBeside = stands not in (inner, inner + INDENT_WIDTH, columns(indentation(lines[number - 1])))
            yield index, (count, bBeside, stands - inner, inner)

    def put_back(self, data, rows, moving):
        """The comments at their places again, but those of LINE_ENDS. moving: the lines of the text that clang-format may have
        laid out anew, None for all."""
        if not self.kept:
            return data
        lines = data.split(b'\n')
        places = list(comment_places(data, b'//'))
        if len(places) != len(self.kept):
            raise RuntimeError('clang-format lost a comment')
        given = [columns(lines[number][:at]) for number, at in places]      # before a line is whole again and moves one
        if self.whole_again(lines, places, moving):
            places = list(comment_places(b'\n'.join(lines), b'//'))
        for index, (bAligned, blanks) in self.below.items():
            number, _ = places[index]
            bTouched = self.untouched[index] is None
            if bAligned and bTouched:
                blanks = spaces(columns(lines[number - 1][:places[index - 1][1]]))
            elif bTouched:
                continue
            lines[number] = blanks + b'//'
            places[index], given[index] = (number, len(blanks)), columns(blanks)
        now = dict(self.on_their_own(b'\n'.join(lines), places)) if self.own else {}
        for index, (count, bBeside, further, _) in self.own.items():
            bWrong = index in now and (now[index][1] != bBeside if index not in self.below
                                       else not bBeside and self.untouched[index] is None)
            if not bWrong:
                continue
            number, _ = places[index]
            column = columns(lines[number - 1][:places[index - 1][1]]) if bBeside else max(0, now[index][3] + further)
            for each in range(index, index + count):
                number, _ = places[each]
                lines[number] = spaces(column) + b'//'
                places[each], given[each] = (number, len(spaces(column))), column
        self.find_runs(lines, places, given)
        for (number, at), comment, before in zip(places, self.kept, self.code):
            code = lines[number][:at]
            if not comment.startswith(LINE_ENDS):
                lines[number] = code + comment
            elif code.strip() or not before.strip():
                lines[number] = code.rstrip() + comment[len(LINE_ENDS):-1]
            else:
                lines[number] = None    # it had no room behind a `}`, and got a line that was not there
        ours = iter(index for index, comment in enumerate(self.kept) if not comment.startswith(LINE_ENDS))
        data = b'\n'.join(line for line in lines if line is not None)
        for match in re.finditer(TOKENS.pattern + rb'|FrtRow(\d+)x,', data, re.DOTALL):
            if match.group(2):
                self.order += [None for _ in comment_places(b''.join(rows.kept[int(match.group(2))][2]))]
            elif match.group(0).startswith(b'//'):
                bSeen = b'\n' in match.group(0) or SEEN_COMMENT.match(match.group(0))
                self.order.append(None if bSeen else next(ours))
        return data

    def whole_again(self, lines, places, moving):
        """Code that clang-format broke only because the two characters behind it need room, on one line again; whether there
        was any. It may stand further right than it will (far_right)."""
        found = len(lines)
        room = COMMENT_BLANKS + len(b'//')
        for (number, at), comment, before, given in reversed(list(zip(places, self.kept, self.code, self.numbers))):
            if not touches(moving, given + 1, given + 1):
                continue
            was, now, first = b''.join(before.split()), lines[number][:at], number
            while first > 0 and len(b''.join(now.split())) < len(was):
                first -= 1
                now = lines[first] + b'\n' + now
            # An element of a list may hold a lambda of one statement; else a body has its lines.
            ends = rb';(?s:.*);' if comment.startswith(LINE_ENDS) else rb';\n|\n[ \t]*\{\n'
            if (first == number or b''.join(now.split()) != was
                    or re.search(rb'^[ \t]*template\b|/\*|R"|\\\n|\n[ \t]*#|' + ends, now)):
                if comment.startswith(LINE_ENDS) or now.strip() != before.strip():      # else it had this line before
                    self.last_argument_up(lines, number, at, room, before)
                continue
            code = re.sub(rb'(?<=[(\[<])\n[ \t]*|(?<![{,])\n[ \t]*(?=[.,;)\]]|->)', b'', now.rstrip())
            code = re.sub(rb'\n[ \t]*', b' ', code)
            further = max(0, columns(indentation(code)) - columns(indentation(before)))
            # What follows in a bracket it leaves open is the reason for the break behind that one.
            bOpen = sum(map(code.count, OPEN)) > sum(map(code.count, CLOSED))
            if not bOpen and columns(code) - further <= COLUMN_LIMIT < columns(code) + room:
                lines[first:number + 1] = [code + b' ' * COMMENT_BLANKS + lines[number][at:]]
            else:
                self.last_argument_up(lines, number, at, room, before)
        return len(lines) != found

    @staticmethod
    def last_argument_up(lines, number, at, room, before):
        """The same for the last argument alone, where it fits beside those above it."""
        above, last = lines[number - 1], lines[number][:at].rstrip()
        if (number and above.endswith(b',') and last and indentation(above) == indentation(last)
                and not re.search(rb'//|/\*|R"', above)):
            code = above + b' ' + last.lstrip()
            further = max(0, columns(indentation(last)) - columns(indentation(before)))
            if columns(code) - further <= COLUMN_LIMIT < columns(code) + room:
                lines[number - 1:number + 1] = [code + b' ' * COMMENT_BLANKS + lines[number][at:]]

    def find_runs(self, lines, places, given):
        """The comments that clang-format put in one column. given: the columns it gave them, before the steps above."""
        following = column = None       # the line after the last one, or where a string of several lines in it ends
        inside = closed_lines(b'\n'.join(lines))
        for index, (number, at) in enumerate(places):
            if number != following or given[index] != column:
                self.runs.append([False, []])
                column = given[index]
            if not self.kept[index].startswith(LINE_ENDS):
                self.runs[-1][1].append(index)
            else:
                self.runs.append([True, []])
                self.runs[-2][0] = True
            following = number + 1
            while following + 1 in inside:
                following += 1

    def in_columns(self, data):
        """The comments that go together, in one column again after the steps that moved code."""
        found = list(comment_places(data))
        if len(found) != len(self.order):
            return data
        places = {index: place for index, place in zip(self.order, found) if index is not None}
        lines = data.split(b'\n')
        for bHeld, indices in self.runs:
            run = [places[index] for index in indices]
            now = {columns(lines[number][:at]) for number, at in run}
            code = [lines[number][:at].rstrip() for number, at in run]
            if len(run) == 0 or not bHeld and (len(now) == 1 or not any(code)):
                continue
            fixed = [columns(lines[number][:at]) for index, (number, at) in zip(indices, run)
                     if lines[number] == self.untouched[index]]
            column = max((columns(each) + COMMENT_BLANKS for each in code if each), default=None)
            for (number, at), each in zip(run, code):
                if column is None:      # it stood below what was held, and stands with the next element
                    before = indentation(lines[number - 1])
                else:
                    width = max(fixed[0], columns(each) + 1) if fixed else column
                    before = each + b' ' * (width - columns(each)) if each else spaces(width)
                lines[number] = before + lines[number][at:]
        return b'\n'.join(lines)


def comment_places(data, comment=None):
    """The (0-based line, offset in it) of each line comment, or of each that is this one and nothing more."""
    number = start = 0
    for match in TOKENS.finditer(data):
        found = match.group(0)
        if found.startswith(b'//') and (comment is None or found.strip() == comment):
            at = match.start()
            number += data.count(b'\n', start, at)
            start = at
            yield number, at - data.rfind(b'\n', 0, at) - 1


class ClangFormatStopped(Exception):
    """It ended with an error, out of memory say, at some file."""


class ClangFormat:
    def __init__(self, top, scratch):
        self.exe = clang_format_exe()
        self.top = top
        self.scratch = scratch
        self.styles = {}
        self.macros = {}

    def statement_macros(self, path):
        """The macros the style of a file says are statements without a semicolon."""
        style = self.style_file(path)
        if style not in self.macros:
            listed = re.search(rb'(?m)^StatementMacros:.*(?:\n[ \t]*-.*)*', style.read_bytes())
            self.macros[style] = set(re.findall(rb'\w+', listed.group(0))) if listed else set()
        return self.macros[style]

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

    def run_or_stop(self, style, *args, data=None):
        """What it writes. An error is the text's fault only if it can lay out an empty one."""
        result = self.run(style, *args, data=data)
        if result.returncode != 0:
            said = result.stderr.decode(errors='replace').strip()
            if self.run(style, data=b'').returncode != 0:
                raise StyleError(f'clang-format failed: {said}')
            raise ClangFormatStopped(next((line for line in said.splitlines() if 'error' in line.lower()), said[:200]))
        return result.stdout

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
        self.run_or_stop(style, '-i', f'--files={listing}')
        for number, copy in copies.items():
            results[number] = copy.read_bytes()

    def format_lines(self, data, path, lines):
        """data with the given lines laid out; bottom chunk first, so the lines of the chunks above stay put."""
        chunks = ranges(lines)
        style = self.style_file(path)
        for index in range(len(chunks), 0, -200):
            part = chunks[max(0, index - 200):index]
            data = self.run_or_stop(style, f'--assume-filename={(self.top / path).with_suffix(".cpp")}',
                                    *[f'--lines={a}:{b}' for a, b in part], data=data)
        return data


# ----------------------------------------------------------------------------------------------------------------------
# 3. What clang-format wraps as no one here would; two blank lines around a class definition and a namespace
# ----------------------------------------------------------------------------------------------------------------------

def indentation(line):
    return line[:len(line) - len(line.lstrip(b' \t'))]


def replaced(data, edits):
    """The text with (start, end, new text) put in; none of them may overlap."""
    for start, end, new in sorted(edits, reverse=True):
        data = data[:start] + new + data[end:]
    return data


MACRO_NAME = re.compile(rb'[A-Z][A-Z0-9]*_[A-Z0-9_]*|[A-Z]{3,}[0-9]*')
MACRO_FIRST = re.compile(rb'(?m)^[ \t]*(' + MACRO_NAME.pattern + rb')([ \t]+)\(')
OPERATOR_CALL = re.compile(rb'operator[ \t]*(?:new|delete|\W+)(?:[ \t]*\[\])?$')


def blanks_of_macros(data, tree, changed):
    """No blank stands before the parentheses of a macro's call: clang-format takes one in a class for a declaration, and
    so does the parser once there is one, with all that is around it."""
    calls = [call for call in MACRO_FIRST.finditer(data) if call.group(1) not in class_names(tree)]
    closed = closed_lines(data) if calls else ()
    lines = [data.count(b'\n', 0, call.start(1)) for call in calls]
    return replaced(data, [(*call.span(2), b'') for call, line in zip(calls, lines)
                           if line not in closed and touches(changed, line + 1, line + 1)])


def class_names(tree):
    names = (node.child_by_field_name('name') for node in find(tree, 'class_specifier', 'struct_specifier'))
    return {name.text for name in names if name is not None}


def mended_blanks(data, tree, changed):
    """A blank stands before the parentheses of a declared function and none before those of a call. clang-format takes a
    declaration for a call when a macro stands before its name or little tells that it is one (constructors outside their
    class, `operator->`), and `::operator new (Size)` for a declaration. And the `&&` of `{ bFirst && Second(), ... }` is
    no reference."""
    edits = []
    classes = class_names(tree)

    def place(parentheses, bBlank):
        at = parentheses.start_byte
        before = data[:at].rstrip(b' \t')
        wanted = b' ' if bBlank else b''
        if data[len(before):at] != wanted and not before.endswith(b'\n') and touches(changed, row(parentheses), row(parentheses)):
            edits.append((len(before), at, wanted))

    for node in find(tree, 'function_declarator'):
        name, parameters = node.child_by_field_name('declarator'), node.child_by_field_name('parameters')
        if (name is None or parameters is None or name.text == SYNTHETIC_FUNCTION or in_error(node)
                or data[name.end_byte:parameters.start_byte].strip()        # a word it could not read
                or name.type in ('parenthesized_declarator', 'pointer_declarator', 'reference_declarator',
                                 'function_declarator')):
            continue
        if MACRO_NAME.fullmatch(name.text) and name.text not in classes:
            place(parameters, False)
        elif is_declared_function(node):
            place(parameters, True)
    for node in find(tree, 'parenthesized_declarator'):     # `float (&Out)[4]`, a parameter of a lambda or a local too
        if node.parent.type == 'array_declarator' and not in_error(node):
            place(node, True)
    for node in find(tree, 'call_expression'):
        function = node.child_by_field_name('function')
        if function is not None and OPERATOR_CALL.search(function.text):
            place(node.child_by_field_name('arguments'), False)
    for node in find(tree, 'binary_expression'):
        sign = node.child_by_field_name('operator')
        if (sign.text == b'&&' and node.parent.type in ('initializer_list', 'conditional_expression') and not in_error(node)
                and not data[sign.start_byte - 1:sign.start_byte].isspace() and touches(changed, row(sign), row(sign))):
            edits.append((sign.start_byte, sign.start_byte, b' '))
    return replaced(data, edits)


def is_declared_function(node):
    """Whether a function_declarator is one: `CFoo foo(Bar);` in a body or a namespace reads like the declaration of a
    function, and makes an object. One that is deleted, returns `void`, has no type (a specialized constructor, a deduction
    guide) or a parameter no expression could be (`int A`, `const T&`) makes none."""
    scope = node.parent
    while scope.type.endswith('_declarator'):
        scope = scope.parent
    if scope.type == 'function_definition' or scope.type == 'field_declaration':
        return True
    holder = scope.parent
    while holder is not None and (holder.type.startswith('preproc_') or holder.type == 'template_declaration'):
        holder = holder.parent
    if scope.type != 'declaration' or holder is None:
        return False
    kind = scope.child_by_field_name('type')
    return (holder.type == 'field_declaration_list' or node.parent.type == 'init_declarator' or kind is None
            or node.parent == scope and kind.text == b'void'
            or any(part.type in ('identifier', 'type_qualifier') for parameter in node.child_by_field_name('parameters').children
                   if parameter.type == 'parameter_declaration' for part in parameter.children))


def in_order(nodes):
    """Nodes in the order of the source, an outer one before those in it."""
    return sorted(nodes, key=lambda node: (node.start_byte, -node.end_byte))


def wrapped_conditionals(data, tree, changed):
    """In a conditional expression of more than one line `?` and `:` both lead theirs, one tab in; in a chain of them
    (`a ? b : c ? d : e`) each `:` does, and a `?` that does not fit behind its condition stands one tab further in.
    clang-format aligns the `:` with a `?` far to the right, and fills the lines of one inside another."""
    lines = data.split(b'\n')
    edits = []
    breaks = []         # where lines will begin that do not now, and what they are indented by
    unwrapped = []      # (start, end) of what goes on one line
    for node in in_order(find(tree, 'conditional_expression')):
        first, last = node.start_point[0], node.end_point[0]
        if (first == last or node.has_error or not touches(changed, first + 1, last + 1)
                or any(start <= node.start_byte < end for start, end in unwrapped)):
            continue
        parent = node.parent
        if parent.type == 'conditional_expression' and parent.children[-1] == node:
            continue        # a link of a chain
        chain = [node]
        while chain[-1].children[-1].type == 'conditional_expression':
            chain.append(chain[-1].children[-1])
        line_starts = data.rfind(b'\n', 0, node.start_byte) + 1
        begins, outer = max((b for b in breaks if line_starts < b[0] <= node.start_byte),
                            default=(line_starts, indentation(lines[first])))
        indent = outer + b'\t'
        before = outer + data[begins:node.start_byte].lstrip()
        for number, link in enumerate(chain):
            condition, question, value, colon, _ = [c for c in link.children if c.type != 'comment']
            whole = on_one_line(data[condition.start_byte:question.start_byte].rstrip() + b' ? '
                                + data[question.end_byte:value.end_byte].strip())
            if len(chain) > 1 and whole is not None and columns((indent + b': ' if number else before) + whole) <= COLUMN_LIMIT:
                edits.append((condition.start_byte, value.end_byte, whole))
                unwrapped.append((condition.start_byte, value.end_byte))
                operators = [(colon, indent)]
            else:
                operators = [(question, indent + b'\t' if len(chain) > 1 else indent), (colon, indent)]
            for operator, at in operators:
                edits.append((len(data[:operator.start_byte].rstrip()), operator.start_byte, b'\n' + at))
                breaks.append((operator.start_byte, at))
                part = operator.next_sibling
                if part.start_point[0] != operator.end_point[0] and part.type not in ('comment', 'conditional_expression'):
                    edits.append((operator.end_byte, part.start_byte, b' '))       # it ended its line
                if part.type == 'conditional_expression' or part.start_point[0] == part.end_point[0]:
                    continue
                # It may have had less room behind the condition.
                after = line_after(data, part.end_byte) if operator == colon else b''
                one = on_one_line(data[part.start_byte:part.end_byte])
                if one is not None and columns(at + b'? ' + one + after) <= COLUMN_LIMIT:
                    edits.append((part.start_byte, part.end_byte, one))
                    unwrapped.append((part.start_byte, part.end_byte))
    return replaced(data, edits)


def outdented(line, width):
    return spaces(columns(indentation(line)) - width) + line.lstrip(b' \t') if width else line


def fits(line):
    """Whether a line's code does; a comment behind it may not."""
    if columns(line) <= COLUMN_LIMIT:
        return True
    comment = next((match for match in TOKENS.finditer(line) if match.group(0).startswith(b'//')), None)
    return comment is not None and columns(line[:comment.start()].rstrip()) <= COLUMN_LIMIT


# String literals below one another: their author's lines.
LITERAL_BELOW = re.compile(rb'"\n[ \t]*(?:u8|[uUL])?"')


def on_one_line(code):
    """Code that clang-format wrapped, unwrapped; None if a line of it has to end where it does."""
    if re.search(rb'//|/\*|R"|\\\n|[{;]\n|\n[ \t]*#', code) or LITERAL_BELOW.search(code):
        return None
    return re.sub(rb'\n[ \t]*', b' ', re.sub(rb'(?<=[(\[<])\n[ \t]*|\n[ \t]*(?=\.|->)', b'', code))


def has_parts(node):
    """Whether an element of a braced list has a name or is a list with something in it."""
    if node.type == 'compound_literal_expression':
        node = node.children[-1]
    return node.type == 'initializer_pair' or node.type == 'initializer_list' and len(node.children) > 2


def begins_below(node):
    """Whether the first element of a braced list stands on a line below its `{`."""
    first = next((c for c in node.children[1:-1] if c.type not in (',', 'comment')), None)
    return first is not None and first.start_point[0] != node.start_point[0]


def wrapped_lists(data, tree, changed, opened):
    """A braced list that does not fit behind its `{` begins below it, and its `}` has a line of its own. What is in it stands
    on one line if it fits there, unless an element has a name or all of them are lists, a table: then one stands to a line. If
    it does not fit, one stands to a line if any is a list with something in it, else as many as fit, but one of several lines
    by itself. clang-format goes on under the first element, far to the right, or fills the lines below the `{`: opened are
    the lists where it did. From then on the list has rows, which stay (class Rows). The two braces of `{ {` stay together
    when what is in them begins below."""
    lines = data.split(b'\n')
    edits = []
    done = 0
    for number, node in enumerate(in_order(find(tree, 'initializer_list'))):
        opening, closing = node.children[0], node.children[-1]
        items = [c for c in node.children[1:-1] if c.type not in (',', 'comment')]
        first, last = node.start_point[0], node.end_point[0]
        if (node.start_byte < done or first == last or not items or node.has_error or not touches(changed, first + 1, last + 1)
                or any(c.type.startswith(('preproc', '#')) for c in node.children)):
            continue
        if begins_below(node) and (number not in opened or len(items) == 1):
            if lines[first].endswith(b'{') and line_before(data, closing.start_byte).strip():
                edits.append((closing.prev_sibling.end_byte, closing.start_byte, b'\n' + indentation(lines[first])))
            continue
        if len(items) == 1 and lines[first].endswith(b'{'):
            continue
        done = node.end_byte    # those in it are the next pass's: they may fit then
        outer = indentation(lines[first])
        if any(c.type == 'comment' for c in node.children):
            rows = data[opening.end_byte:closing.start_byte].strip()
            if closed_lines(rows) or any(c.type == ',' and c.prev_sibling.text.startswith(b'//') for c in node.children):
                continue        # a string or a comment of several lines, whose blanks are its own; a comma below a comment
            rows = rows.split(b'\n') if not any(map(has_parts, items)) else one_to_a_line(data, node)
        else:
            starts = [c.start_byte for c in items]
            rows = [data[a:b].strip() for a, b in zip(starts, [*starts[1:], closing.start_byte])]
            one = b' '.join(rows)
            bParts = any(map(has_parts, items))
            bTable = bParts and (any(c.type == 'initializer_pair' for c in items)
                                 or all(c.type in ('initializer_list', 'compound_literal_expression') for c in items))
            if not bTable and b'\n' not in one and columns(outer + b'\t' + one) <= COLUMN_LIMIT:
                rows = [one]
            elif not bParts:
                pieces, rows = rows, rows[:1]
                for piece in pieces[1:]:
                    row = rows[-1] + b' ' + piece
                    if b'\n' not in row and columns(outer + b'\t' + row) <= COLUMN_LIMIT:
                        rows[-1] = row
                    else:
                        rows.append(piece)
        edits.append((opening.end_byte, closing.start_byte,
                      b''.join(b'\n' + outer + b'\t' + row.strip() for row in rows) + b'\n' + outer))
    return replaced(data, edits)


def one_to_a_line(data, node):
    """The rows of a braced list with one element in each. A comment behind an element stays behind it, lined up with those of
    the rows beside it, any other has a row of its own."""
    rows = []       # its code, and the `//` comment behind it
    for part in node.children[1:-1]:
        before, text = part.prev_sibling, data[part.start_byte:part.end_byte]
        if part.type == ',':
            rows[-1][0] += text
        elif part.type != 'comment' or before.type == '{' or part.start_point[0] != before.end_point[0]:
            rows.append([text, b''])
        elif text.startswith(b'//'):
            rows[-1][1] = text
        else:
            rows[-1][0] += data[before.end_byte:part.end_byte]
    for bLinedUp, beside in itertools.groupby(rows, lambda row: bool(row[1]) and b'\n' not in row[0]):
        beside = list(beside)
        width = max(columns(code) for code, _ in beside) if bLinedUp else 0
        for row in beside:
            row[0] += b' ' * (max(0, width - columns(row[0])) + COMMENT_BLANKS) if row[1] else b''
    return [code + comment for code, comment in rows]


def short_members(data, tree, changed):
    """A function of one statement in its class stands on one line where it fits, below the line of its `template <...>` or
    its attribute too: clang-format looks only at the first line of the whole declaration."""
    lines = data.split(b'\n')
    edits = []
    for node in find(tree, 'function_definition'):
        body, whole = node.child_by_field_name('body'), node
        while whole.parent is not None and whole.parent.type == 'template_declaration':
            whole = whole.parent
        if (body is None or body.type != 'compound_statement' or len(body.children) != 3 or body.children[1].type == 'comment'
                or whole.parent is None or whole.parent.type != 'field_declaration_list' or node.has_error
                or not touches(changed, body.start_point[0], body.end_point[0] + 1)):
            continue
        opening, last = body.start_point[0], body.end_point[0]
        begins = next((c for c in node.children if c.type != 'attribute_declaration'), node).start_point[0]
        behind = lines[last][body.end_point[1]:].strip()
        if (last != opening + 2 or lines[opening].strip() != b'{' or lines[last][:body.end_point[1]].strip() != b'}'
                or behind and not behind.startswith(b'//')
                or whole.start_point[0] == opening - 1 or begins != opening - 1):       # only the head's last line is above it
            continue
        head, statement = lines[opening - 1].rstrip(), b' { %s }' % lines[opening + 1].strip()
        if fits(head + statement) and not re.search(rb'//|/\*', head + statement):
            edits.append((data.rfind(b'\n', 0, body.start_byte), body.end_byte, statement))
    return replaced(data, edits)


def requirements(data, tree, changed):
    """The braces of a requires-expression in several lines stand on lines of their own, as a lambda's do; clang-format
    leaves its `{` at the end of a line, and opens a `{ expression };` in it that would fit."""
    lines = data.split(b'\n')
    edits = []
    for node in find(tree, 'requirement_seq'):
        first, last = node.start_point[0], node.end_point[0]
        if node.has_error or first == last or not touches(changed, first + 1, last + 1):
            continue
        before = data[:node.start_byte].rstrip()
        if line_before(data, node.start_byte).strip():
            edits.append((len(before), node.start_byte, b'\n' + indentation(lines[last])))
        for part in node.children:
            opening, closing = part.start_point[0], part.end_point[0]
            if part.type != 'compound_requirement' or closing != opening + 2 or lines[opening].strip() != b'{':
                continue
            one, end = b'{ %s }' % lines[opening + 1].strip(), lines[closing].index(b'}') + 1
            if fits(indentation(lines[opening]) + one + lines[closing][end:]):
                line = data.rfind(b'\n', 0, part.end_byte) + 1
                edits.append((part.start_byte, line + end, one))
    return replaced(data, sorted(edits))


def wrapped_lambdas(data, tree, changed):
    """The braces of a lambda's body that does not fit behind its head, or whose head takes several lines, have lines of
    their own. clang-format leaves the code beside them when it is one statement."""
    lines = data.split(b'\n')
    closed = closed_lines(data)
    edits = []
    done = 0
    for node in in_order(find(tree, 'lambda_expression')):
        body = node.child_by_field_name('body')
        (first, opening), last = body.start_point, body.end_point[0]
        inside = data[body.start_byte + 1:body.end_byte - 1].strip()
        head = lines[first][:opening]
        if (body.start_byte < done or body.has_error or not inside or head.strip() and node.start_point[0] == first
                or not lines[first][opening + 1:].strip() or inside.startswith((b'//', b'/*'))
                or not touches(changed, first + 1, last + 1) or closed.intersection(range(first + 1, last + 1))):
            continue
        done = body.end_byte    # those in it, or in its captures, are the next pass's
        indent = indentation(lines[node.start_point[0]]) if head.strip() else head
        one = on_one_line(inside) if len(body.named_children) == 1 else None
        if one is not None and columns(indent + b'\t' + one) <= COLUMN_LIMIT:
            inside = one
        else:
            inside = inside.replace(b'\n', b'\n\t')
        start = body.start_byte - len(head) + len(head.rstrip())
        above = b'\n' if head.strip() else b''
        edits.append((start, body.end_byte, b'%s%s{\n%s\t%s\n%s}' % (above, indent, indent, inside, indent)))
    return replaced(data, edits)


class Joined:
    """The lines of a text, some of which are to be one."""

    def __init__(self, data, changed):
        self.lines = data.split(b'\n')
        self.changed = changed
        self.fixed = closed_lines(data) | spliced_lines(data)
        self.commented = {number for number, _ in comment_places(data)}
        self.with_next = set()      # the lines that end no more

    def join(self, first, last, further=0):
        """Makes the lines first to last one, where it fits with what is one with them already; the first of them will stand
        this many columns further out."""
        while first - 1 in self.with_next:
            first -= 1
        while last in self.with_next:
            last += 1
        numbers = range(first, last + 1)
        if (not touches(self.changed, first + 1, last + 1) or self.fixed.intersection(numbers)
                or self.commented.intersection(numbers[:-1])
                or any(not line or line.startswith((b'#', b'//', b'/*')) for line in map(bytes.strip, self.lines[first:last + 1]))
                or any(line.endswith((b'{', b';', b'*/')) for line in self.lines[first:last])
                or LITERAL_BELOW.search(b'\n'.join(self.lines[first:last + 1]))
                or not fits(outdented(self.one(first, last), further))):
            return False
        self.with_next.update(numbers[:-1])
        return True

    def one(self, first, last):
        code = b'\n'.join(self.lines[first:last + 1])
        return re.sub(rb'\n[ \t]*', b' ', re.sub(rb'(?<=[(\[<])\n[ \t]*|\n[ \t]*(?=[.,;)\]]|->)', b'', code))

    def text(self):
        out = []
        first = 0
        for number in range(len(self.lines)):
            if number not in self.with_next:
                out.append(self.one(first, number) if first < number else self.lines[number])
                first = number + 1
        return b'\n'.join(out)


# What holds statements, or parts of one that are laid out like them; and the statements with a head of their own.
HOLDS_STATEMENTS = ('compound_statement', 'field_declaration_list', 'declaration_list', 'translation_unit', 'case_statement',
                    'initializer_list', 'field_initializer_list')
HAS_A_HEAD = ('if_statement', 'while_statement', 'for_statement', 'for_range_loop', 'switch_statement', 'do_statement')
STATEMENTS = ('expression_statement', 'declaration', 'field_declaration', 'return_statement', 'co_return_statement',
              'throw_statement', 'function_definition', 'alias_declaration', 'field_initializer_list', *HAS_A_HEAD)
COMPARISONS = ('==', '!=', '<', '>', '<=', '>=', '<=>')
LEAD_THEIR_LINE = ('&&', '||', '<<', '>>')
BEGINS_WITH_STRING = re.compile(rb'[ \t]*(?:u8|[uUL])?"')
CHAIN = ('field_expression', 'call_expression', 'subscript_expression')


def whole_statements(tree, changed):
    """The changed lines and the others of the statements they are in, but for what a block in one holds: clang-format lays a
    statement out as a whole, so those of its lines that came out where they were are not at their final place yet either."""
    found = set(changed)
    for node in find(tree, *STATEMENTS):
        first, last = row(node), node.end_point[0] + 1
        if first == last or not touches(changed, first, last):
            continue
        own = set(range(first, last + 1))
        parts = list(node.children)
        while parts:
            part = parts.pop()
            if part.type in ('compound_statement', 'field_declaration_list', 'declaration_list'):
                own.difference_update(range(row(part) + 1, part.end_point[0] + 1))
            elif part.start_point[0] != part.end_point[0]:
                parts += part.children
        if not own.isdisjoint(changed):
            found |= own
    return found


def statement_of(node):
    while node.parent is not None and node.type not in STATEMENTS:
        node = node.parent
    return node


def ends_in_a_call(node):
    while node.type == 'binary_expression':
        node = node.child_by_field_name('right')
    return node.type == 'call_expression'


def joined_lines(data, tree, changed):
    """What clang-format breaks although no one would. The call that takes a lambda in several lines, its other arguments and
    the lambda's head stand on one line where they fit, and what follows goes on behind the lambda's `}`; clang-format
    breaks after the parenthesis of whatever goes on below. A condition begins beside its parenthesis, and two bases of a
    class stand beside its name, where they fit. A conditional expression that fits on one line stands on one, and then the
    call it is an argument of where that does: clang-format breaks a chain of them whenever the statement breaks. A member
    or a comparison behind a call of several lines (`...).View()`, `...) != 0`) stays behind its parenthesis. And what takes
    several lines anyway begins behind what comes before it: a value behind its `=` or `return`, an operand behind its
    operator and that behind the one before, the one call of an object behind its name, and a variable behind its type."""
    out = Joined(data, changed)
    lines = out.lines
    for node in find(tree, 'conditional_expression'):
        parent = node.parent
        bLink = parent.type == 'conditional_expression' and parent.children[-1] == node
        bOne = node.start_point[0] != node.end_point[0] and not bLink and out.join(node.start_point[0], node.end_point[0])
        while bOne and parent.type == 'argument_list':
            first, last = parent.start_point[0], parent.end_point[0]
            bOne = out.join(first, last) or out.join(first + 1, last)
            parent = parent.parent.parent
    for node in find(tree, 'base_class_clause'):
        if node.start_point[0] != node.end_point[0]:
            out.join(node.parent.start_point[0], node.end_point[0])
    for node in find(tree, 'condition_clause'):
        number = node.start_point[0]
        if node.start_point[1] + 1 == len(lines[number]) and number < node.end_point[0]:
            out.join(number, number + 1)
    chains = {}
    operands = {}
    for node in find(tree, 'field_expression', 'binary_expression'):
        operator = node.child_by_field_name('operator')
        number, column = operator.start_point
        if lines[number][:column].strip():
            continue
        if node.type == 'field_expression':
            outer = node        # of all members and calls that begin with the same expression
            while outer.parent is not None and outer.parent.type in CHAIN and outer.parent.start_byte == node.start_byte:
                outer = outer.parent
            chains.setdefault(outer.id, []).append((number, node))
            continue
        left = node.child_by_field_name('left')
        if operator.type in LEAD_THEIR_LINE:
            if operator.type == '<<' and lines[number - 1].startswith(indentation(lines[row(statement_of(node)) - 1]) + b'}'):
                out.join(number - 1, number)        # a message behind the last line of a call that holds a lambda
            continue
        if operator.type in COMPARISONS or ends_in_a_call(left):
            behind_a_bracket(out, left, number, number)
        outer = node            # of all operands and operators that begin with the same one
        while (outer.parent.type == 'binary_expression' and outer.parent.start_byte == node.start_byte
               and outer.parent.child_by_field_name('operator').type not in LEAD_THEIR_LINE):
            outer = outer.parent
        operands.setdefault(outer.id, []).append((number, node))
    for number, node in (links[0] for links in operands.values() if len(links) == 1):
        after = node.child_by_field_name('right').start_byte
        if (node.start_point[0] == number - 1 and node.end_point[0] > number
                and not (BEGINS_WITH_STRING.match(data, after) and BEGINS_WITH_STRING.match(lines[number + 1]))):
            out.join(number - 1, number)
    for links in chains.values():
        links.sort(key=lambda link: link[0])
        (number, node), last = links[0], links[-1][0]
        before = node.child_by_field_name('argument')
        behind_a_bracket(out, before, number, last)
        if before.start_point[0] != number - 1:
            continue
        if len(links) == 1 and node.parent.end_point[0] > number:
            out.join(number - 1, number)
        elif len(links) == 2:       # the second a member, or a call without arguments, of what the first one returns
            member, call = links[1][1].parent, links[1][1].child_by_field_name('argument')
            if (call.child_by_field_name('function') == node and call.end_point[0] == last - 1 > number
                    and (member.type != 'call_expression' or not member.child_by_field_name('arguments').named_children)
                    and out.join(number - 1, number)):
                behind_a_bracket(out, call, last, last)
    for node in find(tree, 'initializer_list'):
        for element in node.named_children:
            if element.type == 'call_expression' and element.start_point[0] != element.end_point[0]:
                out.join(element.start_point[0], element.end_point[0])
    for node in find(tree, 'init_declarator', 'assignment_expression', 'initializer_pair', 'return_statement', 'declaration',
                     'field_declaration'):
        # What the line above ends with, and what begins below it.
        if node.type.endswith('declaration'):
            before, after = node.child_by_field_name('type'), node.child_by_field_name('declarator')
            bAnyway = before is not None and before.start_point[0] != before.end_point[0]
        else:
            before = next((c for c in node.children if c.type.endswith('=') or c.type == 'return'), None)
            after = node.children[-1] if node.children[-1].type != ';' else node.children[-2]
            number = after.start_point[0]
            bAnyway = number != after.end_point[0] and not (
                BEGINS_WITH_STRING.match(lines[number]) and BEGINS_WITH_STRING.match(lines[number + 1]))
        if bAnyway and before is not None and after is not None and after.start_point[0] == before.end_point[0] + 1:
            out.join(before.end_point[0], after.start_point[0])
    for node in find(tree, 'lambda_expression'):
        body = node.child_by_field_name('body')
        (number, opening), last = body.start_point, body.end_point[0]
        if body.has_error or number == last or lines[number][:opening].strip():
            continue
        part, holder = node, node.parent
        while holder is not None and holder.type not in HOLDS_STATEMENTS + HAS_A_HEAD:
            part, holder = holder, holder.parent
        head = number - 1
        first = (holder if holder is not None and holder.type in HAS_A_HEAD else part).start_point[0]
        for above in range(head, first, -1):
            if lines[above].lstrip().startswith((b'{', b'}')):      # the end of another lambda, which this one follows
                first = above + (not lines[above].lstrip().startswith((b'},', b'})')))
                break
        if first < head and not out.join(first, head):
            head = max(first, node.start_point[0])      # its parameters stay where they are
            while head > first and lines[head - 1].endswith((b'(', b',', b'=')) and out.join(head - 1, head):
                head -= 1
        while last < part.end_point[0] and lines[last].endswith((b',', b'(')) and out.join(last, last + 1):
            last += 1
        if (body.end_point[0] < last < part.end_point[0] and lines[last + 1].lstrip().startswith(b'<<')
                and ends_statement_of(node, lines)):
            out.join(last, last + 1)        # a message behind it
    return out.text() if out.with_next else data


def ends_statement_of(node, lines):
    """Whether the last line of a node stands no further in than the statement it is in, and begins with a `}`."""
    return lines[node.end_point[0]].startswith(indentation(lines[row(statement_of(node)) - 1]) + b'}')


def behind_a_bracket(out, node, first, last):
    """Puts the lines first to last behind the end of the expression above them, if a bracket of several lines ends it, or a
    call on its last line of what it returns (`}).View()`). What is in that bracket will stand one tab in, or two when more
    follows on the line below (see Bracket.bMore)."""
    while node is not None and node.children:
        function = node.parent.child_by_field_name('function')
        if node.children[-1].type not in (')', ']', '}'):
            node = node.children[-1]
        elif node.start_point[0] == first - 1 and function is not None and function.type == 'field_expression':
            node = function.child_by_field_name('argument')
        else:
            break
    if node is None or not node.children or node.end_point[0] != first - 1 or node.start_point[0] >= first - 1:
        return
    start = node.start_point[0]
    around = node.parent
    while around is not None and around.start_point[0] == start and (
            around.children[-1].type not in (')', ']', '}') or around.end_point[0] == last):
        around = around.parent
    bMore = around is not None and around.start_point[0] == start and around.type not in HAS_A_HEAD + HOLDS_STATEMENTS
    begins = columns(indentation(out.lines[start]))
    inside = columns(indentation(out.lines[start + 1]))
    bCloses = columns(indentation(out.lines[first - 1])) <= begins
    out.join(first - 1, last, 0 if bCloses else max(0, inside - begins - (2 if bMore else 1) * TAB_WIDTH))


def lambda_heads(data, tree, changed):
    """The head of a lambda that does not fit behind its `=` stands below that where it fits there. If the lambda has a
    return type, clang-format goes on within its captures instead."""
    edits = []
    for node in find(tree, 'lambda_expression'):
        captures, body = node.child_by_field_name('captures'), node.child_by_field_name('body')
        first, last = captures.start_point[0], captures.end_point[0]
        if first == last or body.has_error or not touches(changed, first + 1, last + 1):
            continue
        before, head = data[:node.start_byte].rstrip(), data[node.start_byte:body.start_byte].rstrip()
        below = indentation(before[before.rfind(b'\n') + 1:]) + b'\t'
        one = on_one_line(head) if before.endswith(b'=') else None
        if one is not None and columns(below + one) <= COLUMN_LIMIT:
            edits.append((len(before), node.start_byte + len(head), b'\n' + below + one))
    return replaced(data, edits)


def filled_arguments(data, tree, changed):
    """The arguments below the parenthesis of a call, as many to a line as fit, where that saves a line: clang-format filled
    their lines from further right than far_right put them. Those that stand one to a line stay, but where it gave them each
    a line for a conditional expression that took several (see joined_lines)."""
    lines = data.split(b'\n')
    kept = closed_lines(data) | spliced_lines(data) | {number for number, _ in comment_places(data)}
    edits = []
    for node in find(tree, 'argument_list'):
        (first, column), last = node.start_point, node.end_point[0]
        arguments = node.named_children
        if (last < first + 2 or column + 1 != len(lines[first]) or node.has_error or not touches(changed, first + 1, last + 1)
                or len({a.start_point[0] for a in arguments}) == len(arguments)
                and not any(a.type == 'conditional_expression' for a in arguments)
                or any(a.type == 'comment' or a.start_point[0] != a.end_point[0] for a in arguments)
                or any(n in kept or lines[n].lstrip().startswith(b'#') for n in range(first, last + 1))):
            continue
        behind = lines[last][node.end_point[1] - 1:]        # the closing parenthesis and what follows it on its line
        texts = [data[a.start_byte:a.end_byte] for a in arguments]
        texts = [b' %s,' % text for text in texts[:-1]] + [b' ' + texts[-1] + behind]
        indent = indentation(lines[first + 1])
        rows = [b'']
        for text in texts:
            if fits(indent + rows[-1][1:] + text):
                rows[-1] += text
            else:
                rows.append(text)
        if len(rows) < last - first:
            edits.append((node.start_byte + 1, node.end_byte - 1 + len(behind), b''.join(b'\n' + indent + r[1:] for r in rows)))
    return replaced(data, edits)


def conditions_beside(data, tree, changed):
    """A condition of more than one line begins beside its parenthesis and goes on below at its last operator that has room
    above. clang-format puts one behind `else if (` below it when all of it fits on that line."""
    lines = data.split(b'\n')
    edits = []
    for node in find(tree, 'condition_clause'):
        (first, column), part = node.start_point, node.child_by_field_name('value')
        if (column + 1 != len(lines[first]) or node.end_point[0] != first + 1 or node.has_error
                or not touches(changed, first + 1, first + 2)):
            continue
        operator = kind = None
        while part is not None and part.type == 'binary_expression' and kind in (None, part.child_by_field_name('operator').type):
            operator = part.child_by_field_name('operator')
            kind = operator.type
            head = data[node.start_byte + 1:operator.start_byte].strip()
            if fits(lines[first] + head):
                edits.append((node.start_byte + 1, operator.start_byte, head + b'\n' + indentation(lines[first + 1])))
                break
            part = part.child_by_field_name('left')
    return replaced(data, edits)


def conditions_below(data, tree, changed):
    """A condition of several lines behind a declaration (`if (T X = F(); X && ...)`) begins below the `;`, as one does that
    fits there, its operands as many to a line as fit. clang-format leaves the first of them beside the `;`."""
    lines = data.split(b'\n')
    edits = []
    for node in find(tree, 'condition_clause'):
        before, value = node.child_by_field_name('initializer'), node.child_by_field_name('value')
        first, last = node.start_point[0], node.end_point[0]
        if (before is None or value is None or value.type != 'binary_expression' or node.has_error
                or before.end_point[0] != value.start_point[0] or value.start_point[0] == value.end_point[0]
                or b'//' in data[node.start_byte:node.end_byte] or not touches(changed, first + 1, last + 1)):
            continue
        operands, operators = operands_of(value)
        sign = operators[0].type.encode()
        if (data[before.end_byte:operands[0].start_byte].strip()
                or any(data[a.end_byte:b.start_byte].strip() != sign for a, b in zip(operands, operands[1:]))):
            continue        # a comment between two of them
        if sign not in (b'&&', b'||') or operands[0].start_point[0] != operands[0].end_point[0]:
            continue
        bEach = one_below_another(operands)
        end = node.end_byte + len(line_after(data, node.end_byte))
        indent = indentation(lines[first]) + b'\t'
        out = [indent + data[operands[0].start_byte:operands[0].end_byte]]
        for operand in operands[1:]:
            text = sign + b' ' + data[operand.start_byte:end if operand == operands[-1] else operand.end_byte]
            if bEach or b'\n' in out[-1] + text or not fits(out[-1] + b' ' + text):
                out.append(indent + text)
            else:
                out[-1] += b' ' + text
        edits.append((before.end_byte, end, b'\n' + b'\n'.join(out)))
    return replaced(data, edits)


QUALIFIER = re.compile(rb'\s*\n\s*(?=(?:const|volatile|noexcept|override|final)\b|=|&)')
VALUE_BELOW = re.compile(rb' *= *(\n\s*)')
LINE_END = re.compile(rb'\s*\n\s*')


def wrapped_parameters(data, tree, changed):
    """The parameters of a function or a lambda whose head does not fit on one line stand one to a line below its
    parenthesis, with what follows them (`const override`) behind the last. clang-format leaves them where they are and puts
    a `const` that does not fit on a line of its own, and fills the lines of a lambda's, and of those of a pointer to a function
    in a body. In such a pointer it breaks the name (`(\\n*Fn)(int A)`), or the line before its value."""
    lines = data.split(b'\n')
    edits = []
    for node in find(tree, 'function_declarator', 'abstract_function_declarator', 'lambda_expression'):
        bLambda = node.type == 'lambda_expression'
        parameters = (node.child_by_field_name('declarator') if bLambda else node)
        parameters = parameters.child_by_field_name('parameters') if parameters is not None else None
        if parameters is None or parameters.has_error or len(parameters.children) == 2:
            continue
        number, last = parameters.start_point[0], parameters.end_point[0]
        after = QUALIFIER.match(data, parameters.end_byte)
        name = None if bLambda else node.child_by_field_name('declarator')
        torn, bFilled = [], False
        if name is not None and name.type.endswith('parenthesized_declarator') and b'/' not in name.text:
            bFilled = last > number and len({c.start_point[0] for c in parameters.named_children}) < parameters.named_child_count
            number = name.start_point[0]
            torn = [(m.start(), m.end(), b'') for m in LINE_END.finditer(data, name.start_byte, name.end_byte)]
            value = VALUE_BELOW.match(data, node.end_byte) if node.parent.type == 'field_declaration' else None
            torn += [(*value.span(1), b' ')] if value is not None else []
        if bLambda:     # it may not fit since mended_blanks, where the line will stand (far_right)
            call = node.parent
            further = max(0, columns(indentation(lines[number])) - columns(indentation(lines[call.start_point[0]])) - TAB_WIDTH)
            further = further if call.start_point[0] < number else 0
            bWraps = number != last or (not fits(outdented(lines[number], further))
                                        and fits(outdented(line_before(data, parameters.start_byte), further)))
        else:
            bWraps = torn or bFilled or number == last and after is not None
        if (not bWraps or not touches(changed, number + 1, last + 2)
                or any(c.type.startswith('preproc') or c.type == 'comment' and c.text.startswith(b'//')
                       for c in parameters.children)):
            continue
        below = b'\n' + indentation(lines[number]) + b'\t'
        ends = [c for c in parameters.children[1:] if c.type in (',', ')')]
        items = [data[a.end_byte:b.start_byte].strip() for a, b in zip([parameters.children[0], *ends], ends)]
        edits.append((parameters.start_byte + 1, parameters.end_byte - 1, below + (b',' + below).join(items)))
        edits += torn
        if after is not None:
            edits.append((*after.span(), b' '))
    return replaced(data, sorted(edits))


# The words of a line, and the brackets, those of a template's arguments written as OPENS and CLOSES.
OPENS, CLOSES = b'\x01', b'\x02'
OPENING, CLOSING = (*OPEN, OPENS), (*CLOSED, CLOSES)
WORD = re.compile(rb'[()\[\]{},;\x01\x02]|[^\s()\[\]{},;\x01\x02]+')


class Group:
    """Lines that go on with another, the one they are measured from: what a bracket holds, or the rest of an element."""

    def __init__(self, start, bracket):
        self.start = start
        self.bracket = bracket      # the one it is in
        self.lines = []


class Bracket:
    """An open bracket, and what the lines in it go on with."""

    def __init__(self, line, sign, kind=None, around=()):
        self.line = line
        self.closing = CLOSING[OPENING.index(sign)]
        self.bBlock = sign == b'{' and kind is None         # of a body, a class or a namespace: statements stand in it
        self.bRows = kind in ('initializer_list', 'enumerator_list')
        self.bNext = True           # the next word begins an element (a statement, an argument, an operand of a list)
        self.contents = Group(line, self)       # the lines that begin an element
        self.rest = Group(line, self)           # those that go on with the element at hand
        self.around = around            # the groups of the bracket around it that lines after this one join
        self.closes = None

    def bMore(self):
        """Whether others follow its lines in the bracket around that begins on its line: it stands one more tab in then."""
        return self.closes is not None and any(n > self.closes for group in self.around for n in group.lines)


def closed_by(sign, stack):
    """How many of the open brackets a closing one closes: the last of its kind and what half-written code left open in it."""
    return next((count for count, bracket in enumerate(reversed(stack[1:]), 1) if bracket.closing == sign), 0)


def far_right(data, tree, changed):
    """What goes on below stands one tab from the line it goes on with: what is in a bracket from the line of the bracket,
    the rest of an argument or a statement from its first line. clang-format counts from the column where a call, an operand
    or a brace stands within a line. Where the rest has parts of its own (the calls behind a branch of a conditional
    expression) they stand another tab in, and so does what is in a bracket when more follows it in the one around it that
    begins on the same line. The rows of a table and what stands below its first line (further string literals) keep their
    places to each other. A lambda's body is no part of what is around it."""
    lines = data.split(b'\n')
    closed = closed_lines(data)
    spliced = spliced_lines(data)
    lists = {tuple(node.start_point): node.type for node in find(tree, 'initializer_list', 'enumerator_list', 'requirement_seq')
             if node.type == 'requirement_seq' or not node.has_error or not holds_statements(node)}
    code = bytearray(TOKENS.sub(lambda m: blank(m.group(0)) if m.group(0).startswith((b'//', b'/*')) else
                                re.sub(rb'[^\n]', b'x', m.group(0)), data))
    for node in find(tree, 'template_argument_list', 'template_parameter_list'):
        first, last = node.children[0], node.children[-1]
        if node.start_point[0] != node.end_point[0] and not last.is_missing:
            code[first.start_byte:first.end_byte] = OPENS
            code[last.start_byte:last.end_byte] = CLOSES
    code = bytes(code).split(b'\n')
    stack = [Bracket(-1, b'{')]
    branches = []       # the brackets open at each #if around
    ends = []           # of brackets: the line of one, and the line its end is on
    groups = []
    comments = []       # (the lines of comments, the line of code above, the one they stand before and the group of that)
    waiting = []        # those since the last line of code
    strays = []         # those between the end of a block and a directive: clang-format puts them inside the block
    above = None
    for number, line in enumerate(code):
        if line.lstrip().startswith(b'#') and number not in closed:
            if waiting and above is not None and code[above].lstrip().startswith(b'}'):
                strays.append((waiting, above))
                waiting = []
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
        words = [(match.group(0), match.start()) for match in WORD.finditer(line)]
        top = stack[-1]
        if not words:
            if lines[number].strip() and number not in closed:
                waiting.append(number)
            continue
        leads, column = words[0]
        closes = closed_by(leads, stack)
        if waiting:
            comments.append((waiting, above, number, stack[-closes].contents if closes else None))
            waiting = []
        above = number
        if number not in closed:
            if leads in CLOSING:
                if closes and not stack[-closes].bBlock:
                    ends.append((number, stack[-closes].line))
            elif not top.bNext and (leads != b'{' or (number, column) in lists):
                top.rest.lines.append(number)
            elif top.bNext and not top.bBlock:
                top.contents.lines.append(number)
        for word, column in words:
            top = stack[-1]
            if word in CLOSING:
                closes = closed_by(word, stack)
                if closes:
                    top = stack[-closes]
                    top.closes = number
                    del stack[-closes:]
                    stack[-1].bNext = top.bBlock and stack[-1].bBlock
                continue
            if top.bNext and word not in b',;':
                top.bNext = False
                top.rest = Group(number, top)
                groups.append(top.rest)
            if word in OPENING:
                around = () if top.bBlock or top.line != number else [
                    g for g in (top.contents, top.rest) if g.start == number]
                stack.append(Bracket(number, word, lists.get((number, column)), around))
                groups.append(stack[-1].contents)
            elif word == b';' or word == b',' and not top.bBlock:
                top.bNext = True
        if words[-1][0].endswith(b':') and stack[-1].bBlock:
            stack[-1].bNext = True      # a label
    now = {}
    was = [columns(indentation(line)) for line in lines]
    steps = [(number, start, None) for number, start in ends] + [(g.lines[0], g.start, g) for g in groups if g.lines]
    for number, start, group in sorted(steps, key=lambda step: step[0]):
        column = now.get(start, was[start])
        if group is None:
            now[number] = column
            continue
        bracket = group.bracket
        further = 1
        if not bracket.bBlock and not bracket.bRows and start == bracket.line and bracket.bMore():
            width = column + 2 * TAB_WIDTH
            further += all(columns(code[n].rstrip()) + width - was[n] <= COLUMN_LIMIT for n in group.lines)
        if group is not bracket.contents and bracket.bBlock and min(was[n] for n in group.lines) < was[start]:
            continue
        if group is not bracket.contents:
            now.update((n, column + (level + further - 1) * TAB_WIDTH if level else column)
                       for n, level in levels(group.lines, was, was[start]))
        elif bracket.bRows:
            shift = column + TAB_WIDTH - min(was[n] for n in group.lines)
            now.update((n, was[n] + shift) for n in group.lines)
        else:
            now.update((n, column + further * TAB_WIDTH) for n in group.lines)
    for numbers, before, after, group in comments:
        # Beside a comment behind code, or with what comes next: at the end of a bracket, with the last thing in it.
        after = group.lines[-1] if group is not None and group.lines and group.lines[-1] < after else after
        other = after
        for number in numbers:
            if comment_column(lines, code, number - 1) != was[number]:
                other = after
            elif number - 1 == before:
                other = before
            now[number] = max(0, was[number] + now.get(other, was[other]) - was[other])
    now.update((n, was[above]) for numbers, above in strays for n in numbers if was[n] > was[above])
    for number, width in now.items():
        if touches(changed, number + 1, number + 1):
            lines[number] = spaces(width) + lines[number].lstrip(b' \t')
    return b'\n'.join(lines)


def levels(numbers, was, start):
    """(line, how many tabs in) for lines that go on with one that stood at start: those furthest left one tab in, or none
    if they stood right below it, and the ones between two of them one more, and so on."""
    left = min(was[n] for n in numbers)
    level = 0 if left <= start else 1
    part = []
    for number in [*numbers, None]:
        if number is not None and was[number] > left:
            part.append(number)
            continue
        if part:
            yield from ((n, level + deeper) for n, deeper in levels(part, was, left))
            part = []
        if number is not None:
            yield number, level


def comment_column(lines, code, number):
    """The column of the comment behind a line's code, or on a line of its own."""
    length = len(code[number].rstrip()) if number >= 0 else 0
    comment = lines[number][length:].lstrip(b' \t') if number >= 0 else b''
    return columns(lines[number][:len(lines[number]) - len(comment)]) if comment else None


def moved_lambdas(data, tree, changed):
    """The body of a lambda in a braced list, or in what a constructor initializes a member with, stands under the element
    that holds it, and one in the head of an `if` or a loop a tab further in than that, so that no one takes it for the body of
    that statement. clang-format puts it under the statement, for a table far to the left, and counts its columns from there:
    a line in it can be that much too wide."""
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
            if holder.type in HAS_A_HEAD:
                wanted = columns(indentation(lines[holder.start_point[0]])) + TAB_WIDTH
            elif (holder.type in ('initializer_list', 'field_initializer_list')
                    and above[:part.start_point[1]].strip() in (b'', b':', b',')):
                wanted = columns(indentation(above))
            else:
                part, holder = holder, holder.parent
                continue
            for number in range(first, last + 1):
                moves[number] = moves.get(number, 0) + wanted - columns(lines[first][:opening])
            break
    for text in find(tree, 'raw_string_literal'):
        for number in range(text.start_point[0] + 1, text.end_point[0] + 1):
            moves.pop(number, None)
    for number, further in moves.items():
        line = lines[number].lstrip()
        if further and line and not line.startswith(b'#'):
            lines[number] = spaces(columns(indentation(lines[number])) + further) + line
    return b'\n'.join(lines)


LEFT_OPEN = re.compile(rb'\s/\*')       # it goes on to the end of the next one; not a path (Fonts/*.ttf)


def comments_whole(old, new):
    """new, an old text laid out, with the further lines of each block comment as far from its first line as they were:
    clang-format moves the first one only. Not of a comment that an edit left open: it holds all that is below."""
    blocks = [[match for match in TOKENS.finditer(text) if match.group(0).startswith(b'/*') and b'\n' in match.group(0)]
              for text in (old, new)]
    edits = []
    if old != new and len(blocks[0]) == len(blocks[1]):
        for was, now in zip(*blocks):
            if not was.group(0).endswith(b'*/') or LEFT_OPEN.search(was.group(0)):
                continue
            first, *others = was.group(0).split(b'\n')
            before = [line_before(text, comment.start()) for text, comment in ((new, now), (old, was))]
            further = columns(before[0]) - columns(before[1])
            if before[0] != before[1]:
                others = [spaces(max(0, columns(indentation(line)) + further)) + line.lstrip(b' \t') if line.strip() else line
                          for line in others]
            text = b'\n'.join([first, *others])
            if text != now.group(0) and b'\\\n' not in text:
                edits.append((now.start(), now.end(), text))
    return replaced(new, edits)


def stars_in_line(data, tree, changed):
    """The lines of a block comment that each begin with a `*` have it below that of the first one, or below its `/`: where
    they stood elsewhere, the comment having been pasted with only its first line in place, moving them along keeps them there."""
    lines = data.split(b'\n')
    for node in find(tree, 'comment'):
        first, last = node.start_point[0], node.end_point[0]
        if first == last or line_before(data, node.start_byte).strip() or not touches(changed, first + 1, last + 1):
            continue
        rest = [number for number in range(first + 1, last + 1) if lines[number].strip()]
        indent = indentation(lines[first])
        if (all(lines[number].lstrip().startswith(b'*') for number in rest)
                and not {columns(indentation(lines[number])) - columns(indent) for number in rest} <= {0, 1}):
            for number in rest:
                lines[number] = indent + b' ' + lines[number].lstrip()
    return b'\n'.join(lines)


FILE_NAMED = re.compile(rb'(?m)^[ \t]*#[ \t]*(?:include|include_next|import|embed)\b[ \t]*(\S[^\n]*?)[ \t]*(?=//|/\*|$)')


def files_named(old, new):
    """new, an old text laid out, with the files its directives name as they were: a blank counts in a name that a macro makes
    (`#include TEXT_OF(Dir/A.h)`), and clang-format puts some there."""
    names = [list(FILE_NAMED.finditer(text)) for text in (old, new)]
    pairs = zip(*names) if len(names[0]) == len(names[1]) else ()
    return replaced(new, [(*now.span(1), was.group(1)) for was, now in pairs if was.group(1) != now.group(1)])


def line_before(data, offset):
    """What stands before the offset in its line."""
    return data[data.rfind(b'\n', 0, offset) + 1:offset]


def line_after(data, offset):
    """What stands behind it. The last line of a file may have no end."""
    return data[offset:data.find(b'\n', offset) % (len(data) + 1)]


ACCESS = re.compile(rb'^(public|protected|private)\s*:')
SCOPE_START = re.compile(rb'^\{\s*(//|/\*|$)|\{$')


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


DECLARES = ('function_definition', 'declaration', 'field_declaration', 'alias_declaration', 'using_declaration',
            'friend_declaration', 'type_definition', 'concept_definition', 'enum_specifier')


def one_blank_line(data, tree, changed):
    """A function or an enum that takes several lines has a blank line between it and what is declared beside it: those of
    one line may stand together, and clang-format, which opens the ones that do not fit, leaves them so."""
    lines = data.split(b'\n')
    comments = own_comments(lines, tree)
    below = set()
    for scope in find(tree, *HOLDS_STATEMENTS[1:4], 'preproc_if', 'preproc_ifdef', 'preproc_else', 'preproc_elif'):
        parts = [(part, declared(part)) for part in scope.children if part.type not in ('comment', ';')]
        for (before, one), (after, other) in zip(parts, parts[1:]):
            last, first = before.end_point[0], comment_start(comments, after.start_point[0])
            if (first == last + 1 and one.type in DECLARES and other.type in DECLARES and (takes_lines(one) or takes_lines(other))
                    and touches(changed, last + 1, first + 1) and not in_function(scope)):
                below.add(first)
    for number in sorted(below, reverse=True):
        lines.insert(number, b'')
    return b'\n'.join(lines)


def declared(node):
    """What a template, an `extern "C"`, a `friend` with a body or a declaration of an enum declares."""
    while node.type in ('template_declaration', 'linkage_specification') or (
            node.type == 'friend_declaration' and node.children[-1].type == 'function_definition'):
        node = node.children[-1]
    kind = node.child_by_field_name('type') if node.type in ('declaration', 'field_declaration') else None
    return kind if kind is not None and kind.type == 'enum_specifier' else node


def takes_lines(node):
    """Whether it is a function or an enum with a body, in several lines."""
    body = node.child_by_field_name('body')
    return (node.type in ('function_definition', 'enum_specifier') and body is not None
            and node.start_point[0] != body.end_point[0] and braces_match(body))


MACRO_BEGINS = re.compile(rb'[A-Z][A-Z0-9_]{2,}\($')
HAS_ITS_LINE = re.compile(rb'\t(?:[A-Z][A-Z0-9_]{2,}\(|")')


def arguments_of_macros(data, tree, changed):
    """The arguments of a macro at namespace scope that do not fit beside its parenthesis stand on one line below it where
    they fit there, else one to a line: clang-format takes them for the parameters of a declaration, and gives each a line.
    So does its author where one is a macro's call or a string literal (the entries of an enum, the sources of a builder)."""
    out = Joined(data, changed)
    lines = out.lines
    for number, line in enumerate(lines):
        if MACRO_BEGINS.fullmatch(line) is None:
            continue
        last = number + 1
        while last < len(lines) and lines[last].startswith(b'\t') and lines[last].endswith(b','):
            last += 1
        rows = lines[number + 1:last + 1]
        bCloses = sum(row.count(b')') - row.count(b'(') for row in rows) == 1
        if last < len(lines) and bCloses and all(re.match(rb'\t[^\t]', row) and not HAS_ITS_LINE.match(row) for row in rows):
            out.join(number + 1, last)
    return out.text() if out.with_next else data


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
            bScopeStart = SCOPE_START.search(before) or ACCESS.match(before) or before.startswith(
                (b'#if', b'#else', b'#elif', b'template'))      # a template's head too, in code that could not be read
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
            if (not members['fields'] and all(m['bPure'] or m['bSpecial'] for m in members['functions'])
                    and all(base_kind == 'I' for _, base_kind in bases)):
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
            bare = re.sub(r'(?<=[a-z0-9])(?=[A-Z])', '_', spelled).upper().lstrip('_')
            declaration.hint = 'FRT_' + bare.removeprefix('FRT_')
        return [declaration]

    on_preproc_def = macro
    on_preproc_function_def = macro


# What no name can be: a parameter `Default` would make a local `default`.
KEYWORDS = set('and asm auto bool break case catch char class concept const continue default delete do double else enum '
               'explicit export extern false final float for friend goto if import inline int long module mutable namespace '
               'new not operator or override private protected public register requires return short signed sizeof static '
               'struct switch template this throw true try typedef typename union unsigned using virtual void volatile '
               'while xor'.split())


class Problem:
    """A name that breaks a rule, as plain data: a worker process hands it over."""

    def __init__(self, declaration):
        self.line = row(declaration.node)
        self.category = declaration.category
        self.name = declaration.name
        self.code = declaration.code
        self.what = declaration.what
        self.rule = declaration.rule
        self.hint = declaration.hint if declaration.hint not in (*KEYWORDS, declaration.name) else None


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
    """Every name in data that breaks a rule, but for those a comment beside their declaration excuses."""
    lines = data.split(b'\n')
    problems = []
    for declaration in Namer(data, parser.parse(data)).declarations():
        if declaration.rule is not None:
            places = declared_on(declaration.node) if SUPPRESS in data or SUPPRESS_NEXT in data else ()
            if not any(SUPPRESS in lines[n] or n > 0 and SUPPRESS_NEXT in lines[n - 1] for n in places):
                problems.append(Problem(declaration))
    return problems


BODIES = ('compound_statement', 'field_declaration_list', 'enumerator_list', 'declaration_list')


def declared_on(node):
    """The 0-based lines of the declaration a name stands in, but for what its body holds: the layout may part them, and
    puts a comment behind the last."""
    first = last = node.start_point[0]
    if isinstance(node, Spot):
        return [first]
    outer = held_by(BODIES, node)
    first, last, end = outer.start_point[0], outer.end_point[0], outer.end_point[0]
    parts = [outer]
    while parts:
        part = parts.pop()
        if part.type not in BODIES:
            parts += part.children
        elif part.end_byte <= node.start_byte:
            first = max(first, part.end_point[0])
        elif part.start_byte >= node.end_byte:
            last = min(last, part.start_point[0])
    return [*range(first, last + 1), end]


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
    keeps all), the names that break a rule; or why it was not checked at all, and on which line."""

    def __init__(self, text=None, unsettled=None, lost=None, unread=None):
        self.text = text
        self.difference = None
        self.unsettled = unsettled
        self.lost = lost
        self.unread = unread
        self.problems = []


CONFLICT = re.compile(rb'(?m)^(?:<<<<<<<|>>>>>>>)(?: |$)')


IF_OR_ENDIF = re.compile(rb'(?m)^[ \t]*#[ \t]*(if|endif)')
MAX_IFS = 12        # one within another: each doubles what clang-format takes, 1 GB and 8 s at 16


def unreadable(data):
    """(line, why) for a file that is no code yet, or none for clang-format, else None."""
    if b'\0' in data:
        return 1, 'it is not UTF-8 text'
    depth = 0
    for mark in IF_OR_ENDIF.finditer(data):
        depth += 1 if mark.group(1) == b'if' else -1
        if depth > MAX_IFS:
            return data.count(b'\n', 0, mark.start()) + 1, f'more than {MAX_IFS} `#if` are open there'
    closed = closed_lines(data) if CONFLICT.search(data) else ()
    numbers = (data.count(b'\n', 0, mark.start()) for mark in CONFLICT.finditer(data))
    return next(((n + 1, 'a merge conflict is not resolved there') for n in numbers if n not in closed), None)


# .clang-format's MacroBlockBegin and MacroBlockEnd: braces to clang-format, which moves all that follows one without the other.
BLOCK_MACROS = b'FRT_REFLECT_STRUCT', b'FRT_REFLECT_END'


def left_open(data):
    """How many more brackets of each kind every configuration of the code opens than it closes, and how many `#if` have no
    end."""
    pieces, _ = pieces_of(data)
    words = [pieces[number + 1] for number, piece in enumerate(pieces[:-1]) if piece == b'#']
    ends = sum(word.startswith(b'if') for word in words) - words.count(b'endif')
    codes = [[pieces[number] for number in kept] for kept in configurations(pieces)]
    pairs = [*zip(OPEN, CLOSED), BLOCK_MACROS]
    return [[*(code.count(opening) - code.count(closing) for opening, closing in pairs), ends] for code in codes]


def open_since(item, some=any):
    """(line, why) for a file in which more brackets are open than in its old text, or too many closed, else None: all that
    follows would move. In some of its configurations, or in all: they can join branches that no compiler does."""
    counts = left_open(item.new)
    if not some(map(any, counts)):
        return None
    before = left_open(item.old or b'')
    if all(count in before for count in counts if any(count)):
        return None
    return bracket_alone(item.new), 'a bracket, an `#if` or an FRT_REFLECT_STRUCT there has no end, or an end no beginning'


def bracket_alone(data):
    """The line of a bracket without its other one: of the first `{` and `}` that stand under different columns, the one
    further in."""
    pieces, starts = pieces_of(data)
    lines = data.split(b'\n')
    pairs = {**dict(zip(CLOSED, OPEN)), BLOCK_MACROS[1]: BLOCK_MACROS[0], b'#endif': b'#if'}

    def line(number):
        return data.count(b'\n', 0, starts[number])

    directives = [(number, b'#endif' if word == b'endif' else b'#if') for number, (piece, word)
                  in enumerate(zip(pieces, pieces[1:])) if piece == b'#' and (word == b'endif' or word.startswith(b'if'))]
    for kept in [directives, *([(number, pieces[number]) for number in kept] for kept in configurations(pieces))]:
        opened = []
        for number, piece in kept:
            if piece in pairs.values():
                opened.append((number, piece))
            elif piece in pairs:
                beginning, opening = opened.pop() if opened else (number, None)
                if opening != pairs[piece]:
                    return line(number if opening == b'{' else beginning) + 1
                if piece == b'}':
                    begins, ends = (columns(indentation(lines[line(n)])) for n in (beginning, number))
                    if begins != ends and lines[line(number)].lstrip().startswith(b'}'):
                        return line(beginning if begins > ends else number) + 1
        if opened:
            return line(opened[-1][0]) + 1
    return 1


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
        unread = [unreadable(item.new) or open_since(item, all) for item in items]
        try:
            checked = iter(self.check_code([item for item, why in zip(items, unread) if why is None], bFix, bNaming))
        except StyleError:
            raise
        except Exception as error:      # a fault of this program or of clang-format: the other files are checked all the same
            if len(items) > 1:
                return [outcome for item in items for outcome in self.check([item], bFix, bNaming)]
            why = (f'clang-format stopped at it ({error})' if isinstance(error, ClangFormatStopped)
                   else f'Tools/Lint/Style.py stopped at it ({type(error).__name__}: {error})')
            return [Outcome(unread=(1, why))]
        return [next(checked) if why is None else Outcome(unread=why) for why in unread]

    def check_code(self, items, bFix, bNaming):
        texts, unsettled = self.settle(items)
        missed = [lost(item.new, text, self.clang_format.statement_macros(item.path)) if text != item.new else None
                  for item, text in zip(items, texts)]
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
        given, access, were = items, [AccessComments(item.new) for item in items], [AccessComments(item.old or b'') for item in items]
        items = [item.without(kept.text, old.text) if kept.kept else item for item, kept, old in zip(items, access, were)]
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
            unsettled[number] = same_lines(fights[number], items[number].new, difference.before)
        lines = self.changed_lines(items, texts) if any(each.kept for each in access) else [None] * len(items)
        texts = [kept.put_back(text, changed, old) for kept, text, changed, old in zip(access, texts, lines, were)]
        return [item.new if lines else text for item, text, lines in zip(given, texts, unsettled)], unsettled

    def lay_out(self, items, texts):
        """Steps 1 to 3, once, on the whole text of each item or on the lines its old text does not have."""
        given = texts
        lines = self.changed_lines(items, texts)
        texts = self.own_step(add_virtual, texts, lines)
        texts = self.own_step(leading_operators, texts, lines)
        texts = self.own_step(closing_braces, texts, lines)
        texts = self.own_step(last_arguments_up, texts, self.changed_lines(items, texts))
        lines = self.changed_lines(items, texts)
        before = texts
        away = [Rows(text, self.tree(text), changed) for text, changed in zip(texts, lines)]
        literals = [Literals(rows.text, changed) for rows, changed in zip(away, lines)]
        comments = [Comments(kept.text, changed) for kept, changed in zip(literals, lines)]
        # And those moved to column 0: clang-format takes the indentation of what is below from a line it does not lay out.
        along = [changed and taken_along(kept.text, self.tree(kept.text), changed) | kept.moved
                 for kept, changed in zip(comments, lines)]
        texts = self.clang_format.format([(item.path, kept.text, changed)
                                          for item, kept, changed in zip(items, comments, along)])
        moving = [changed and whole_statements(self.tree(text), changed) for text, changed in zip(before, along)]
        texts = [kept.put_back(text, rows, changed) for text, kept, rows, changed in zip(texts, comments, away, moving)]
        texts = [kept.put_back(text) for text, kept in zip(texts, literals)]
        texts = [rows.put_back(text) for text, rows in zip(texts, away)]
        texts = [off_again(old, new) for old, new in zip(before, texts)]    # a list put away can hold the `off`
        opened = [self.opened_lists(old, new) for old, new in zip(given, texts)]
        for step in (blanks_of_macros, mended_blanks, wrapped_parameters, wrapped_conditionals, short_members,
                     wrapped_lists, requirements, wrapped_lambdas, far_right, lambda_heads, joined_lines, far_right,
                     filled_arguments, conditions_beside, conditions_below, moved_lambdas, arguments_of_macros,
                     one_blank_line, two_blank_lines):
            more = (opened,) if step == wrapped_lists else ()
            lines = self.changed_lines(items, texts)
            if step in (far_right, joined_lines):
                lines = [changed and whole_statements(self.tree(text), changed) for text, changed in zip(texts, lines)]
            texts = self.own_step(step, texts, lines, *more)
        texts = [files_named(old, comments_whole(old, kept.in_columns(new))) for old, new, kept in zip(given, texts, comments)]
        return self.own_step(stars_in_line, texts, self.changed_lines(items, texts))

    def opened_lists(self, old, new):
        """Which braced lists, by their order, began behind their `{` in the old text and do below it in the new one: its
        rows are then clang-format's, not their author's."""
        below = [[begins_below(node) for node in in_order(find(self.tree(text), 'initializer_list'))] for text in (old, new)]
        return {n for n, (was, now) in enumerate(zip(*below)) if now and not was} if len(below[0]) == len(below[1]) else set()

    def changed_lines(self, items, texts):
        """For each text the lines to lay out, None for all of them."""
        pairs = [(item.old, text) for item, text in zip(items, texts) if not item.bWhole]
        if pairs != self.compared[0]:
            self.compared = pairs, compare(pairs, self.scratch)
        found = iter(self.compared[1])
        return [None if item.bWhole else next(found).touched for item in items]

    def own_step(self, step, texts, lines, *more):
        """One of Style.py's own steps over the texts. It keeps off macros of several lines and what clang-format is switched
        off for: a lambda's body moves without that, too."""
        results = []
        for text, changed, *others in zip(texts, lines, *more):
            bOff = b'clang-format off' in text
            kept = spliced_lines(text) | (closed_lines(text) if bOff else set())
            if kept:
                changed = set(range(1, line_count(text) + 1) if changed is None else changed)
                changed -= {line + 1 for line in kept}
            new = text if changed is not None and not changed else step(text, self.tree(text), changed, *others)
            results.append(off_again(text, new))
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
    try:
        current, bCrlf = to_lf(file.read_bytes())
    except OSError as error:
        return not_written(item.path, error)
    if current == staged_after:
        return None
    if current == item.new:
        return written(file, item.path, from_lf(staged_after, bCrlf))
    paths = [Path(scratch) / name for name in ('current', 'base', 'other')]
    for path, content in zip(paths, (current, item.new, staged_after)):
        path.write_bytes(content)
    result = subprocess.run(['git', 'merge-file', '-p', '--quiet', *map(str, paths)], stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE)
    if result.returncode != 0:
        return (f'{item.path}: the laid-out lines are staged, but they do not merge into the unstaged edits of the '
                'working file, which keeps its old layout there (FRT.bat style --fix after the commit)')
    return written(file, item.path, from_lf(result.stdout, bCrlf))


def written(file, path, data):
    """Writes a working file. Returns a warning, or None."""
    try:
        file.write_bytes(data)
    except OSError as error:
        return not_written(path, error)
    return None


def not_written(path, error):
    return f'{path}: the working file could not be written ({error.strerror}), so it keeps its old layout'


def write_worktree(git, item, text):
    """The laid-out text into the working file, unless it changed since it was read (an editor saved it meanwhile).
    Returns a warning, or None."""
    file = git.top / item.path
    try:
        bChanged = to_lf(file.read_bytes())[0] != item.new
    except OSError as error:
        return not_written(item.path, error)
    if bChanged:
        return f'{item.path}: it changed while it was laid out, so it stays as it is now (run this again)'
    return written(file, item.path, from_lf(text, item.bCrlf))


def run(args):
    git = Git(args.root)
    items = collect(git, args)
    formatted = []
    unformatted = []
    unsettled = []
    refused = []
    unread = []
    warnings = []
    naming = []
    staged = []
    bLeft = False       # a working file that had to stay as it was
    if args.claude_hook:
        # An edit may leave a bracket open: the next one closes it.
        items = [item for item in items if open_since(item) is None]
        unread = [(item.path, *why) for item in items if (why := unread_since(item)) is not None]
        items = [item for item in items if item.path not in {path for path, *_ in unread}]
    if not items and not unread:
        return 0
    with scratch_folder() as scratch:
        for item, outcome in zip(items, outcomes(git, items, args, scratch)):
            naming += [(item.path, problem) for problem in outcome.problems]
            if outcome.unread is not None:
                unread.append((item.path, *outcome.unread))
            elif outcome.unsettled is not None:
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
                    bLeft = True
                else:
                    formatted.append((item.path, outcome.difference))
        if staged:
            git.stage([(item.path, item.mode, from_lf(text, item.bCrlf)) for item, text in staged], scratch)
            warnings += filter(None, [write_worktree_after_index(git, item, text, scratch) for item, text in staged])
    if bLegacyNames and not args.all and not git.bHead:
        # A repository's first commit holds what FRT.bat new copied from a template, legacy names included, and nothing says
        # which names in it a person chose: none is judged until the rename pass.
        naming = []
    if naming and bLegacyNames and not (args.all or args.whole):
        # A type, macro or namespace that another file already declares was moved here: legacy too.
        known = declared_elsewhere(git, git.since(args.base) if args.base else 'HEAD', [p for _, p in naming])
        naming = [(path, problem) for path, problem in naming if (problem.category, problem.name) not in known]
    return max(report(args, formatted, unformatted, unsettled, refused, unread, warnings, naming),
               bLeft and not args.claude_hook)


def unread_since(item):
    """(line, why) if more of the code cannot be read than of its old text: half an edit, which the next one ends, or C++ that
    tree-sitter does not know."""
    parser = Parser()
    unread, before = ([] if text is None else [(text[node.start_byte:node.end_byte], node.start_point[0] + 1)
                                               for node in unread_parts(parser.parse(text).root_node)]
                      for text in (item.new, item.old))
    if len(unread) <= len(before):
        return None
    known = {text for text, _ in before if text}
    return next((line for text, line in unread if text not in known), unread[0][1]), 'the code cannot be read there'


def unread_parts(node):
    if node.type == 'ERROR' or node.is_missing:
        yield node
    elif node.has_error:
        for child in node.children:
            yield from unread_parts(child)


def report(args, formatted, unformatted, unsettled, refused, unread, warnings, naming):
    if args.claude_hook:
        said = []
        if formatted:
            said.append('laid out ' + '; '.join(
                f'{path} (lines {describe_lines(difference.lines or difference.before)})' for path, difference in formatted)
                + ' after this edit (Docs/CodeStyle.md); read the file again before the next edit of those lines.')
        for path, line, why in [*unread, *((path, line, 'the layout would change what the code says') for path, line in refused),
                                *((path, lines[0], 'every run lays the code out anew') for path, lines in unsettled)]:
            said.append(f'left {path} as it is: {why}, at line {line}. If no other edit of it is to come, see what '
                        f'`FRT.bat style --fix {path}` says.')
        if said:
            context = 'Tools/Lint/Style.py ' + ' It '.join(said)
            print(json.dumps({'hookSpecificOutput': {'hookEventName': 'PostToolUse', 'additionalContext': context}}))
        return 0
    for path, difference in formatted:
        where = ' and staged' if args.staged else ''
        print(f'Style: laid out{where} {path} (lines {describe_lines(difference.lines or difference.before)})')
    for warning in warnings:
        print(f'Style: warning: {warning}')
    fix = 'FRT.bat style --fix' + ''.join(f' --{each}' for each in ('staged', 'all', 'whole') if getattr(args, each))
    # A file is named to fix it where it was named to check it, and in a commit already made, where nothing is changed.
    bNamed = bool(args.paths) or bool(args.base) and bWholeFiles
    for path, difference in unformatted:
        print(f'STYLE001 {path}: lines {describe_lines(difference.before)} are not laid out as Docs/CodeStyle.md says '
              f'({fix}{" " + path if bNamed else ""}):')
        print(difference.shown)
    for path, lines in unsettled:
        print(f'STYLE002 {path}: lines {describe_lines(lines)} change on every run of the layout, so the file keeps '
              'the one it has: write them another way (a comment after code that goes on below it does this at times).')
    for path, line in refused:
        print(f'STYLE003 {path}:{line}: the layout would change what the code says from this line on, so the file keeps the '
              'one it has. Look for a slip above or on it (a parenthesis too many, an `if` without braces around a macro and '
              'what follows it); if there is none, Tools/Lint/Style.py is at fault: write the line another way until that is '
              'mended.')
    for path, line, why in unread:
        print(f'STYLE004 {path}:{line}: {why}, so the file was not checked')
    for path, problem in naming:
        hint = f' (e.g. {problem.hint})' if problem.hint else ''
        print(f'{problem.code} {path}:{problem.line}: {problem.what}: {problem.rule}{hint}')
    if naming:
        print(f'Style: {len(naming)} name(s) break the naming rules (Docs/CodeStyle.md, "Naming"). A name std or a '
              'third-party API fixes takes // NOLINT(naming) beside its declaration, or // NOLINTNEXTLINE(naming) above it.')
    return 1 if naming or unformatted or unsettled or refused or unread else 0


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
    except (StyleError, OSError) as error:      # OSError: a file another program keeps to itself, say; it names it
        print(f'Style: {error}', file=sys.stderr)
        return 0 if '--claude-hook' in argv else 2


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
