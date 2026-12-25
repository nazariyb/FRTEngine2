"""Checks and fixes the engine's C++ style (Docs/CodeStyle.md) on the lines a change touches.

    python -I Tools/Lint/Style.py [--fix] [--staged | --base=<rev> | --all] [--whole] [--no-naming] [<file>...]
    FRT.bat style [--fix] [--staged | --base=<rev> | --all] [--whole] [<file>...]

Four steps, in this order, over each C++ file in scope:
  1. `virtual` written where a member function says `override` without it (Style.py's own: clang-format cannot);
  2. clang-format 19.1.5 with the repository's .clang-format;
  3. exactly two blank lines around a class definition and a namespace (Style.py's own);
  4. the naming rules (NAME001-NAME011), read with tree-sitter: reported, never fixed, since a rename reaches
     every use and only a person can pick the meaning a name should carry.

Which files and lines:
  (default)      the working tree against HEAD: modified, added and untracked C++ files
  --staged       the index against HEAD (the pre-commit hook); a merge commit is not checked
  --base=<rev>   HEAD against its merge base with <rev> (CI); check only
  --all          every tracked C++ file, whole (after the mass reformat)
  --whole        whole files instead of the changed lines
  <file>...      only these files, within the scope

Until the one mass reformat (bWholeFiles below), only the changed lines are laid out and checked, so a commit never
reformats code it did not touch. Until the rename pass (bLegacyNames below), a declaration on a changed line is
checked only when its name is new: a legacy name (`SFoo`, `CBar`, `EBaz`) that a change merely edits around, or
moves to another file, waits for the rename pass instead of forcing it on whoever touches it.

Without --fix, it reports what --fix would change and every naming problem, and exits 1 when there is any. With --fix,
it applies the layout (with --staged: to the index, then to the working file, merged with unstaged edits) and exits 1
only for naming problems. Exit 2: the tools could not run. A declaration whose line says NOLINT(naming), or whose line
above says NOLINTNEXTLINE(naming), is not checked (a name std or a third-party API fixes).

Python 3.9 or newer runs it; the tools run in a virtual environment of their own, made on first use (or by --install,
which FRT.bat setup runs) under %LOCALAPPDATA%\\FRTEngine\\StyleTools (~/.cache/FRTEngine/StyleTools elsewhere;
FRT_STYLE_TOOLS_DIR overrides it): clang-format, tree-sitter and tree-sitter-cpp, pinned below.

--claude-hook: Claude Code's PostToolUse hook (.claude/settings.json). It reads the hook's JSON on standard input and
lays out the changed lines of the C++ file an Edit or a Write touched; naming waits for the commit.
"""
import hashlib
import json
import os
import re
import subprocess
import sys
import tempfile
import time
from pathlib import Path

# The tools, pinned: the same clang-format everywhere is the only way two machines agree on a layout. 19.1.5 is the
# one Visual Studio 2022 ships, so its Format Document agrees too.
PINS = ('clang-format==19.1.5', 'tree-sitter==0.27.0', 'tree-sitter-cpp==0.23.4')
CLANG_FORMAT_VERSION = '19.1.5'

# Flip both after the mass reformat and the rename pass (Docs/CodeStyle.md, "Enforcement").
bWholeFiles = False
bLegacyNames = True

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


def ensure_tools():
    """The tools' Python, installing the pinned tools first when they are not there. One process installs at a time;
    the others wait for it (two commits in two worktrees at once)."""
    venv = tools_dir()
    stamp = venv / 'frt-style.txt'
    wanted = '\n'.join(PINS)

    def ready():
        return tools_python(venv).is_file() and stamp.is_file() and stamp.read_text(encoding='utf-8') == wanted

    if ready():
        return tools_python(venv)
    venv.parent.mkdir(parents=True, exist_ok=True)
    lock = venv.with_name(venv.name + '.lock')
    deadline = time.time() + 600
    while True:
        try:
            handle = os.open(str(lock), os.O_CREAT | os.O_EXCL | os.O_WRONLY)
            break
        except FileExistsError:
            if ready():
                return tools_python(venv)
            try:
                if time.time() - lock.stat().st_mtime > 600:
                    lock.unlink()
                    continue
            except OSError:
                continue
            if time.time() > deadline:
                raise StyleError(f'another process has been installing the style tools for ten minutes ({lock})')
            time.sleep(1)
    try:
        if ready():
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
        stamp.write_text(wanted, encoding='utf-8')
        return tools_python(venv)
    finally:
        os.close(handle)
        try:
            lock.unlink()
        except OSError:
            pass


# ----------------------------------------------------------------------------------------------------------------------
# git
# ----------------------------------------------------------------------------------------------------------------------

class Git:
    def __init__(self, top):
        self.top = top

    def run(self, *args, data=None, ok=(0,)):
        result = subprocess.run(['git', '-c', 'core.quotepath=false', *args], cwd=self.top, input=data,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        if result.returncode not in ok:
            raise StyleError('git ' + ' '.join(args[:3]) + ' failed: ' + result.stderr.decode(errors='replace').strip())
        return result.stdout

    def has(self, rev):
        return subprocess.run(['git', 'rev-parse', '-q', '--verify', rev + '^{commit}'], cwd=self.top,
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0

    def blob(self, spec):
        return self.run('cat-file', 'blob', spec)

    def name_status(self, *args):
        """(status, old path, new path) for each entry of a -z --name-status diff, renames followed."""
        fields = self.run('diff', '--name-status', '-z', '-M', '--no-ext-diff', '--diff-filter=ACMR', *args).split(b'\0')
        entries = []
        i = 0
        while i < len(fields) - 1:
            status = fields[i].decode()
            if status[:1] in 'RC':
                entries.append((status[0], fields[i + 1].decode(), fields[i + 2].decode()))
                i += 3
            else:
                entries.append((status[0], fields[i + 1].decode(), fields[i + 1].decode()))
                i += 2
        return entries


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


HUNK = re.compile(rb'^@@ -\d+(?:,\d+)? \+(\d+)(?:,(\d+))? @@', re.MULTILINE)


def changed_lines(old, new, scratch):
    """The 1-based lines of new that are not in old (git's histogram diff, the one people read)."""
    if old is None:
        return set(range(1, line_count(new) + 1))
    if old == new:
        return set()
    a = Path(scratch) / 'old'
    b = Path(scratch) / 'new'
    a.write_bytes(old)
    b.write_bytes(new)
    result = subprocess.run(['git', '-c', 'core.autocrlf=false', '-c', 'core.safecrlf=false', 'diff', '--no-index',
                             '--no-color', '--no-ext-diff', '-U0', '--diff-algorithm=histogram', '--', str(a), str(b)],
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if result.returncode not in (0, 1):
        raise StyleError('git diff --no-index failed: ' + result.stderr.decode(errors='replace').strip())
    lines = set()
    for match in HUNK.finditer(result.stdout):
        start = int(match.group(1))
        count = int(match.group(2)) if match.group(2) is not None else 1
        lines.update(range(start, start + count))
    return lines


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
# What to check: (path, old bytes or None for "all new", new bytes, how to write a fix)
# ----------------------------------------------------------------------------------------------------------------------

class Item:
    def __init__(self, path, old, new, write):
        self.path = path
        self.old = old
        self.new = new
        self.write = write  # 'index', 'worktree' or None


def collect(git, args):
    bHead = git.has('HEAD')
    wanted = None
    if args.paths:
        wanted = set()
        for given in args.paths:
            full = Path(given) if Path(given).is_absolute() else Path.cwd() / given
            try:
                wanted.add(full.resolve().relative_to(git.top.resolve()).as_posix())
            except ValueError:
                raise StyleError(f'{given} is not in this repository ({git.top})')

    def chosen(path):
        return bool(path) and is_cpp(path) and (wanted is None or path in wanted)

    items = []
    if args.all:
        for path in git.run('ls-files', '-z').decode().split('\0'):
            if chosen(path) and (git.top / path).is_file():
                items.append(Item(path, None, (git.top / path).read_bytes(), 'worktree'))
    elif args.staged:
        base = 'HEAD' if bHead else EMPTY_TREE
        modes = {}
        for line in git.run('ls-files', '-s', '-z').decode().split('\0'):
            if line:
                info, path = line.split('\t', 1)
                modes[path] = info.split()[0]
        for status, old_path, path in git.name_status('--cached', base, '--'):
            if not chosen(path) or modes.get(path) not in ('100644', '100755'):
                continue
            old = git.blob(f'{base}:{old_path}') if status in 'MRC' and bHead else None
            items.append(Item(path, old, git.blob(f':{path}'), 'index'))
    elif args.base:
        if not git.has(args.base):
            raise StyleError(f'--base={args.base} is not a commit here (a shallow clone? fetch more history)')
        base = git.run('merge-base', args.base, 'HEAD').decode().strip()
        for status, old_path, path in git.name_status(base, 'HEAD', '--'):
            if chosen(path):
                old = git.blob(f'{base}:{old_path}') if status in 'MRC' else None
                items.append(Item(path, old, git.blob(f'HEAD:{path}'), None))
    else:
        if bHead:
            for status, old_path, path in git.name_status('HEAD', '--'):
                if chosen(path) and (git.top / path).is_file():
                    old = git.blob(f'HEAD:{old_path}') if status in 'MRC' else None
                    items.append(Item(path, old, (git.top / path).read_bytes(), 'worktree'))
        listed = {item.path for item in items}
        others = git.run('ls-files', '-z', '--others', '--exclude-standard') + (
            b'' if bHead else git.run('ls-files', '-z', '--cached'))
        for path in others.decode().split('\0'):
            if chosen(path) and path not in listed and (git.top / path).is_file():
                items.append(Item(path, None, (git.top / path).read_bytes(), 'worktree'))
    if args.whole or bWholeFiles:
        for item in items:
            item.old = None
    return items


# ----------------------------------------------------------------------------------------------------------------------
# Parsing (tree-sitter), with the macros it cannot read blanked out first
# ----------------------------------------------------------------------------------------------------------------------

EXPORT_MACROS = re.compile(rb'\b[A-Z][A-Z0-9_]*_API\b|\bFRT_[A-Z0-9_]+\b(?=[ \t]+[A-Za-z_~])')
EMPTY_BRACES = re.compile(rb'=[ \t]*\{[ \t]*\}')
MACRO_STATEMENT = re.compile(rb'^[ \t]*([A-Z][A-Z0-9_]{2,})[ \t]*\(', re.MULTILINE)
SYNTHETIC_FUNCTION = b'__frt_macro'


def blank(data):
    return bytes(c if c == 10 else 32 for c in data)


def prepare(data):
    """The source as tree-sitter can read it, byte for byte the same length, so offsets and lines hold for the real
    text: export and qualifier macros (FRT_CORE_API, FRT_GPU_CONST) blanked; `= {}` (a default argument tree-sitter
    misreads) made `= 0`; a statement-like macro (FRT_FIELD(...), EXPECT_EQ(...) alone on its line) blanked, and one
    followed by a body (TEST(Suite, Name) { ... }) made a function header, so the body parses as a function."""
    out = bytearray(EXPORT_MACROS.sub(lambda m: b' ' * len(m.group(0)), data))
    out = bytearray(EMPTY_BRACES.sub(lambda m: b'=' + b' ' * (len(m.group(0)) - 2) + b'0', bytes(out)))
    for match in MACRO_STATEMENT.finditer(bytes(out)):
        start = match.start(1)
        end = match.end()
        depth = 1
        while end < len(out) and depth:
            if out[end] == 0x28:
                depth += 1
            elif out[end] == 0x29:
                depth -= 1
            end += 1
        if depth:
            continue
        rest = end
        while rest < len(out) and out[rest] in b' \t':
            rest += 1
        if rest < len(out) and out[rest] not in b'\r\n{' and out[rest:rest + 2] != b'//':
            continue
        after = rest
        while after < len(out) and out[after] in b' \t\r\n':
            after += 1
        header = b'void ' + SYNTHETIC_FUNCTION + b'()'
        if after < len(out) and out[after] == 0x7B and end - start >= len(header) and b'\n' not in out[start:end]:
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


def walk(node):
    stack = [node]
    while stack:
        current = stack.pop()
        yield current
        stack.extend(reversed(current.children))


def broken(node):
    """Inside or around a part tree-sitter could not read: nothing about it is reported or changed."""
    if node.has_error:
        return True
    parent = node.parent
    while parent is not None:
        if parent.type == 'ERROR':
            return True
        parent = parent.parent
    return False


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

def add_virtual(data, tree, changed):
    edits = []
    for node in walk(tree.root_node):
        if node.type not in ('field_declaration', 'function_definition', 'declaration'):
            continue
        if node.parent is None or node.parent.type != 'field_declaration_list' or broken(node):
            continue
        declarator = function_declarator(node)
        if declarator is None or row(declarator) not in changed:
            continue
        if not any(c.type == 'virtual_specifier' and text(c) == 'override' for c in declarator.children):
            continue
        if any(c.type == 'virtual' for c in node.children):
            continue
        first = next((c for c in node.children if c.type not in ('attribute_declaration', 'comment')), None)
        if first is not None:
            edits.append(first.start_byte)
    for offset in sorted(edits, reverse=True):
        data = data[:offset] + b'virtual ' + data[offset:]
    return data


# ----------------------------------------------------------------------------------------------------------------------
# 2. clang-format
# ----------------------------------------------------------------------------------------------------------------------

class ClangFormat:
    def __init__(self):
        import clang_format
        name = 'clang-format.exe' if os.name == 'nt' else 'clang-format'
        self.exe = Path(clang_format.__file__).parent / 'data' / 'bin' / name
        if not self.exe.is_file():
            raise StyleError(f'the clang-format package has no {self.exe}')
        version = subprocess.run([str(self.exe), '--version'], stdout=subprocess.PIPE).stdout.decode(errors='replace')
        if f'version {CLANG_FORMAT_VERSION}' not in version:
            raise StyleError(f'clang-format is {version.strip()}, not {CLANG_FORMAT_VERSION} (Style.py pins it)')

    def style_file(self, top, path):
        folder = (top / path).parent
        while True:
            for name in ('.clang-format', '_clang-format'):
                if (folder / name).is_file():
                    return folder / name
            if folder == top or folder.parent == folder:
                break
            folder = folder.parent
        return ENGINE_ROOT / '.clang-format'

    def format(self, data, top, path, lines):
        """data with the given lines laid out; bottom chunk first, so the lines of the chunks above stay put."""
        chunks = ranges(lines)
        style = self.style_file(top, path)
        for index in range(len(chunks), 0, -200):
            part = chunks[max(0, index - 200):index]
            command = [str(self.exe), f'--style=file:{style}', '--fallback-style=none', '--sort-includes=0',
                       f'--assume-filename={top / path}'] + [f'--lines={a}:{b}' for a, b in part]
            result = subprocess.run(command, input=data, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            if result.returncode != 0:
                raise StyleError(f'clang-format failed on {path}: ' + result.stderr.decode(errors='replace').strip())
            data = result.stdout
        return data


# ----------------------------------------------------------------------------------------------------------------------
# 3. Two blank lines around a class definition and a namespace
# ----------------------------------------------------------------------------------------------------------------------

ACCESS = re.compile(rb'^(public|protected|private)\s*:')


def comment_start(lines, index):
    """The first line of the comment block that ends right above lines[index] (the one that belongs to it)."""
    start = index
    i = index - 1
    while i >= 0:
        stripped = lines[i].strip()
        if stripped.startswith(b'//'):
            start = i
            i -= 1
        elif stripped.endswith(b'*/'):
            while i >= 0 and b'/*' not in lines[i]:
                i -= 1
            if i < 0:
                break
            start = i
            i -= 1
        else:
            break
    return start


def two_blank_lines(data, tree, changed):
    lines = data.split(b'\n')
    gaps = {}  # first line index after the gap -> (index of the line before it, wanted blank lines)
    for node in walk(tree.root_node):
        if node.type in ('class_specifier', 'struct_specifier', 'union_specifier'):
            if node.child_by_field_name('body') is None:
                continue
            unit = node
            if unit.parent is not None and unit.parent.type in ('template_declaration', 'declaration',
                                                                 'field_declaration'):
                unit = unit.parent
        elif node.type == 'namespace_definition':
            unit = node
        else:
            continue
        if broken(unit):
            continue
        # Local classes in a function body keep their spacing.
        ancestor = unit.parent
        bLocal = False
        while ancestor is not None:
            if ancestor.type in ('compound_statement', 'lambda_expression'):
                bLocal = True
                break
            ancestor = ancestor.parent
        if bLocal:
            continue
        first = comment_start(lines, unit.start_point[0])
        last = unit.end_point[0]
        sibling = unit.next_sibling
        if sibling is not None and sibling.type == ';' and sibling.start_point[0] == last:
            last = sibling.end_point[0]
        # A new or re-declared one (its first line changed) gets both gaps; otherwise a gap is fixed when a change
        # touches it or the lines beside it. A diff can pair a new `};` with an old one, so the last line alone
        # cannot tell.
        bNew = (unit.start_point[0] + 1) in changed
        # Before: from the previous line that is not blank.
        previous = first - 1
        while previous >= 0 and not lines[previous].strip():
            previous -= 1
        if previous >= 0:
            before = lines[previous].strip()
            bScopeStart = before.endswith(b'{') or ACCESS.match(before) or before.startswith((b'#if', b'#else',
                                                                                              b'#elif'))
            if not bScopeStart and (bNew or changed & set(range(previous + 1, first + 2))):
                gaps[first] = (previous, 2)
        # After: to the next line that is not blank.
        following = last + 1
        while following < len(lines) and not lines[following].strip():
            following += 1
        if following < len(lines):
            after = lines[following].strip()
            bScopeEnd = after.startswith(b'}') or after.startswith((b'#endif', b'#else', b'#elif'))
            if not bScopeEnd and (bNew or changed & set(range(last + 1, following + 2))):
                gaps[following] = (last, 2)
    for start in sorted(gaps, reverse=True):
        previous, wanted = gaps[start]
        if start - previous - 1 != wanted:
            lines[previous + 1:start] = [b''] * wanted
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
        for node in walk(self.tree.root_node):
            handler = getattr(self, 'on_' + node.type, None)
            if handler is not None and not broken(node) and not self.in_std(node):
                result = handler(node)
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


def legacy_names(parser, old):
    """(category, name) of every declaration in the old text: the names a change did not introduce."""
    if not old:
        return set()
    return {(d.category, d.name) for d in Namer(old, parser.parse(old)).declarations()}


# How a type, a macro and a namespace are declared, to find one that already exists elsewhere in the sources.
DECLARED_ELSEWHERE = {
    'type': r'(class|struct|union|enum|concept|using)[[:space:]]+([A-Z0-9_]+[[:space:]]+)*({names})([^A-Za-z0-9_]|$)',
    'macro': r'#[[:space:]]*define[[:space:]]+({names})([^A-Za-z0-9_]|$)',
    'namespace': r'namespace[[:space:]]+([A-Za-z0-9_]+::)*({names})([^A-Za-z0-9_]|$)',
}


def declared_elsewhere(git, rev, declarations):
    """(category, name) of the types, macros and namespaces among declarations that rev already declares in some C++
    file: moved, not new."""
    if rev is None:
        return set()
    found = set()
    for category, pattern in DECLARED_ELSEWHERE.items():
        names = sorted({d.name for d in declarations if d.category == category and re.match(r'^\w+$', d.name)})
        for start in range(0, len(names), 50):
            batch = names[start:start + 50]
            output = git.run('grep', '-h', '-o', '-E', '--no-color', '-e', pattern.format(names='|'.join(batch)), rev,
                             '--', *[f'*{e}' for e in CPP_EXTENSIONS], ok=(0, 1))
            tokens = set(re.findall(r'\w+', output.decode(errors='replace')))
            found.update((category, name) for name in batch if name in tokens)
    return found


def check_names(parser, git, item, data, changed, rev):
    declarations = Namer(data, parser.parse(data)).declarations()
    problems = []
    lines = data.split(b'\n')
    for declaration in declarations:
        if declaration.rule is None:
            continue
        line = row(declaration.node)
        if line not in changed or SUPPRESS in lines[line - 1] or line > 1 and SUPPRESS_NEXT in lines[line - 2]:
            continue
        problems.append(declaration)
    if problems and bLegacyNames:
        # A name the old version of this file declared is legacy; so is a type, macro or namespace that another file
        # already declares (moved here).
        if item.old is not None:
            old = legacy_names(parser, to_lf(item.old)[0])
            problems = [d for d in problems if (d.category, d.name) not in old]
        elsewhere = declared_elsewhere(git, rev, problems)
        problems = [d for d in problems if (d.category, d.name) not in elsewhere]
    return problems


# ----------------------------------------------------------------------------------------------------------------------
# Running
# ----------------------------------------------------------------------------------------------------------------------

def lay_out(item, data, old, cf, parser, git, scratch):
    """Steps 1-3 on the changed lines of data; the result."""
    changed = changed_lines(old, data, scratch)
    if not changed:
        return data
    data = add_virtual(data, parser.parse(data), changed)
    data = cf.format(data, git.top, item.path, changed)
    after = changed_lines(old, data, scratch)
    return two_blank_lines(data, parser.parse(data), after)


def write_index(git, item, data, bCrlf):
    blob = from_lf(data, bCrlf)
    sha = git.run('hash-object', '-w', '--no-filters', '--stdin', data=blob).decode().strip()
    mode = git.run('ls-files', '-s', '--', item.path).decode().split()[0]
    git.run('update-index', '--cacheinfo', f'{mode},{sha},{item.path}')
    # git commit <paths> runs the hook on a temporary index (next-index-*.lock) and commits that, while the index the
    # clone keeps is the index.lock beside it, written before the hook: without the same entry there, the clone would
    # be left with the old layout staged, undoing the commit's.
    index = os.environ.get('GIT_INDEX_FILE', '')
    if Path(index).name.startswith('next-index-'):
        kept = Path(index).with_name('index.lock')
        if kept.is_file():
            subprocess.run(['git', 'update-index', '--cacheinfo', f'{mode},{sha},{item.path}'], cwd=git.top,
                           env=dict(os.environ, GIT_INDEX_FILE=str(kept)), stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL)


def write_worktree_after_index(git, item, staged_before, staged_after, scratch):
    """Carries the layout of the staged lines into the working file: written outright when the file holds just what
    was staged, merged (git merge-file) when it has unstaged edits too. Returns a warning, or None."""
    file = git.top / item.path
    if not file.is_file():
        return None
    current, bCrlf = to_lf(file.read_bytes())
    if current == staged_after:
        return None
    if current == staged_before:
        file.write_bytes(from_lf(staged_after, bCrlf))
        return None
    paths = [Path(scratch) / name for name in ('current', 'base', 'other')]
    for path, content in zip(paths, (current, staged_before, staged_after)):
        path.write_bytes(content)
    result = subprocess.run(['git', 'merge-file', '-p', '--quiet', *map(str, paths)], stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE)
    if result.returncode != 0:
        return (f'{item.path}: the laid-out lines are staged, but they do not merge into the unstaged edits of the '
                'working file, which keeps its old layout there (FRT.bat style --fix after the commit)')
    file.write_bytes(from_lf(result.stdout, bCrlf))
    return None


def show_diff(before, after, path, scratch):
    a = Path(scratch) / 'before'
    b = Path(scratch) / 'after'
    a.write_bytes(before)
    b.write_bytes(after)
    result = subprocess.run(['git', '-c', 'core.autocrlf=false', 'diff', '--no-index', '--no-color', '-U1',
                             f'--src-prefix=a/{path}#', f'--dst-prefix=b/{path}#', '--', str(a), str(b)],
                            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    lines = result.stdout.decode('utf-8', errors='replace').splitlines()
    body = [line for line in lines if line.startswith(('@@', '+', '-')) and not line.startswith(('+++', '---'))]
    shown = body[:40]
    text = '\n'.join('    ' + line.replace('\t', '→   ') for line in shown)
    return text + (f'\n    ... ({len(body) - 40} more lines)' if len(body) > 40 else '')


def run(args):
    top_text = subprocess.run(['git', 'rev-parse', '--show-toplevel'], cwd=args.root or None, stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE)
    if top_text.returncode != 0:
        raise StyleError('not in a git repository')
    git = Git(Path(top_text.stdout.decode().strip()))
    if args.staged and git.has('MERGE_HEAD'):
        return 0
    items = collect(git, args)
    if not items:
        return 0
    cf = ClangFormat()
    parser = Parser()
    rev = None if args.all else (args.base and git.run('merge-base', args.base, 'HEAD').decode().strip()) or (
        'HEAD' if git.has('HEAD') else None)
    formatted = []
    unformatted = []
    warnings = []
    naming = []
    with tempfile.TemporaryDirectory(prefix='frt-style-') as scratch:
        for item in items:
            try:
                new, bCrlf = to_lf(item.new)
                old = to_lf(item.old)[0] if item.old is not None else None
                result = lay_out(item, new, old, cf, parser, git, scratch)
            except UnicodeDecodeError:
                continue
            if result != new:
                lines = changed_lines(new, result, scratch)
                if args.fix and item.write == 'index':
                    write_index(git, item, result, bCrlf)
                    warning = write_worktree_after_index(git, item, new, result, scratch)
                    if warning:
                        warnings.append(warning)
                    formatted.append((item.path, lines))
                elif args.fix and item.write == 'worktree':
                    (git.top / item.path).write_bytes(from_lf(result, bCrlf))
                    formatted.append((item.path, lines))
                else:
                    unformatted.append((item.path, lines, show_diff(new, result, item.path, scratch)))
            if args.naming:
                final = result if args.fix else new
                changed = changed_lines(old, final, scratch)
                for declaration in check_names(parser, git, item, final, changed, rev):
                    naming.append((item.path, declaration))
    return report(args, formatted, unformatted, warnings, naming)


def report(args, formatted, unformatted, warnings, naming):
    if args.claude_hook:
        if formatted:
            context = 'Tools/Lint/Style.py laid out ' + '; '.join(
                f'{path} (lines {describe_lines(lines)})' for path, lines in formatted) + \
                ' after this edit (Docs/CodeStyle.md); read the file again before the next edit of those lines.'
            print(json.dumps({'hookSpecificOutput': {'hookEventName': 'PostToolUse', 'additionalContext': context}}))
        return 0
    for path, lines in formatted:
        where = ' and staged' if args.staged else ''
        print(f'Style: laid out{where} {path} (lines {describe_lines(lines)})')
    for warning in warnings:
        print(f'Style: warning: {warning}')
    for path, lines, diff in unformatted:
        print(f'STYLE001 {path}: lines {describe_lines(lines)} are not laid out as Docs/CodeStyle.md says '
              '(FRT.bat style --fix):')
        print(diff)
    for path, declaration in naming:
        hint = f' (e.g. {declaration.hint})' if declaration.hint else ''
        print(f'{declaration.code} {path}:{row(declaration.node)}: {declaration.what}: {declaration.rule}{hint}')
    if naming:
        print(f'Style: {len(naming)} name(s) break the naming rules (Docs/CodeStyle.md, "Naming"). A name std or a '
              'third-party API fixes takes // NOLINT(naming) on its line, or // NOLINTNEXTLINE(naming) above it.')
    return 1 if naming or unformatted else 0


class Arguments:
    def __init__(self, argv):
        self.fix = self.staged = self.all = self.whole = self.install = self.claude_hook = False
        self.naming = True
        self.base = None
        self.root = None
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


def claude_hook_arguments(arguments):
    """The file a Claude Code Edit/Write touched, from the hook's JSON, as the files to fix; None to do nothing."""
    try:
        event = json.load(sys.stdin)
    except ValueError:
        return None
    path = (event.get('tool_input') or {}).get('file_path')
    if not path or not is_cpp(path.replace('\\', '/')):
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
        if os.environ.get('FRT_STYLE_IN_TOOLS') != '1':
            python = ensure_tools()
            if arguments.install:
                print(f'Style: the style tools are ready ({", ".join(PINS)}) in {tools_dir()}.')
                return 0
            environment = dict(os.environ, FRT_STYLE_IN_TOOLS='1')
            return subprocess.run([str(python), '-I', str(Path(__file__).resolve()), *argv],
                                  env=environment).returncode
        if arguments.claude_hook:
            arguments = claude_hook_arguments(arguments)
            if arguments is None:
                return 0
        return run(arguments)
    except StyleError as error:
        print(f'Style: {error}', file=sys.stderr)
        return 0 if '--claude-hook' in argv else 2


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
