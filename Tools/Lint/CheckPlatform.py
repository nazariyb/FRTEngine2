"""Keeps Win32, D3D12, DirectStorage and nvrhi out of the asset system (design §8.15, §15 I27), and native D3D12
inside the renderer's backend (nvrhi port, brief 2.1 rule 2, Q22).

FRT is Windows/D3D12 today and meant to run elsewhere later, so every OS facility the asset system
uses is a frt::platform declaration in Core/Source/Platform/*.h with its Windows implementation in
Core/Source/Platform/Windows/. That holds only if asset code never reaches past the declarations: a
`#include <Windows.h>` or a stray `CreateFileW` compiles today (the precompiled header has Windows.h
anyway) and breaks the first port. Each gate below is a pattern that must not appear in the scanned
sources. Core/Source/Platform/Windows/ is the only home for them, and the public platform headers
are scanned too, so no Win32 type leaks into a platform signature. nvrhi, the renderer's GPU layer,
stays out of them as well: GPU pools are renderer code (AssetManager-Design §8.7).

A second scan, over every source CheckStrings reads (the engine, the editor, the launcher, AssetTool,
Core-Test and the templates' game sources), keeps native D3D12 and DXGI, d3dcommon's D3D_*, nvrhi's
D3D12-only interfaces and the includes of their headers, of the shader compiler's RHI/RHICommon.h shim
and of the backend's RHI/D3D12/ in the files the renderer allows them: the D3D12 backend, the shader
compiler with its shim, the hosts' Engine/HostEntry.h and the platform I/O layer's DirectStorage backend (whose header
includes d3d12.h; it holds the renderer's device since M6, and M8 decision 6 keeps the D3D12 calls of its writes into
GPU resources there and in the backend's RHI/D3D12/, behind void* accessors). An include is matched by the header's own name
through any directory, separator or case the compiler takes: a quoted include is found beside its file
first, and nvrhi's compat/ directory gives every user of Core <directx/d3d12.h>. Two lines elsewhere name
D3D12 by design, CorePch.h's two Agility SDK includes, each allowed by a pattern that must match exactly
one line of its whole stripped file, so a stale allowance reports itself. Since follow-up F1 the display
options come from the backend too (IGpuBackend::GetDisplayOptions), so nothing else is allowed.

A third scan, over the same sources and the renderer's allowed files too, keeps DirectStorage (its headers, its
IDStorage* interfaces, DSTORAGE_* names and DStorage* functions) in the files DSTORAGE_ALLOWED names: the platform
I/O layer's DirectStorage backend alone (AssetManager-Design §8.6, M6 decision 11), so no renderer, editor or
Core-Test file reaches it, not even the D3D12 backend. An allowed file that is not on disk reports itself.

A fourth gate, on two files, keeps the asset system out of the reflected-object widgets (UI/ReflectedObjectWidgets.*):
they draw any reflected object through its accessor, whoever edits it, so they include nothing below Core/Source/Assets
but what WIDGET_GATES names.

    python -I Tools/Lint/CheckPlatform.py

Prints every hit, then a count per gate of the four and one for the allowances; exit code 1 when
there is any. Comments are not checked; string literals are. Standard library only. Later milestones
add their directories to SCANNED (the registry, the DDC, the loader). Which gates apply to a file is a
function of its repository-relative path alone (gate_groups), and check_lines runs them over lines in
memory, so Tools/Lint/CheckPlatformTest.py tests the gates on files that do not exist yet.
"""
import glob
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
# Comment stripping is shared with the string lint. -I keeps this directory off sys.path: add it, and
# write no __pycache__ into the source tree.
sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from CheckStrings import strip_comments  # noqa: E402

# Directories scanned recursively, then single files (globs, whose * stays inside one directory) scanned as they
# are: the asset system (AssetTool, its host, included), the infrastructure it calls (path globs, diagnostics, the
# log, functions, CPU scopes, the memory pool, the worker pool), reflection, and the engine's start-up and game
# module (M5: modules load through Platform/Module.h). M6 (decision 11) adds the platform-neutral blocking I/O
# backend (decision 13) and the asset system's UI outside these directories: the reflected-object widgets of the
# inspector and the Loaded assets window. The blocks that the editor's asset panels are built of (UI/Assets) and the
# rules of which command a key gives (Input/KeyScopes) know no operating system either.
SCANNED_DIRS = ['Core/Source/Assets', 'Core/Source/Hash', 'Core/Source/Diagnostics', 'Core/Source/Log',
                'Core/Source/Functional', 'Core/Source/Jobs', 'AssetTool/Source', 'Core/Source/Engine',
                'Core/Source/Reflect', 'Core/Source/UI/Assets']
SCANNED_FILES = ['Core/Source/Platform/*.h', 'Core/Source/Containers/PathGlob.*', 'Core/Source/Profiler/CpuProfiler.*',
                 'Core/Source/Memory/MemoryPool.*', 'Core/Source/Platform/BlockingIoBackend.*',
                 'Core/Source/UI/ReflectedObjectWidgets.*', 'Core/Source/UI/LoadedAssetsPanel.*',
                 'Core/Source/Input/KeyScopes.*']
EXTENSIONS = ('.h', '.hpp', '.cpp', '.inl')
# Files inside the scanned directories that are not engine code but part of an executable, each with why.
EXEMPT_FILES = {
    # The hosts' entry header (the launcher's and the editor's .exe include it, nothing in Core does): the D3D12
    # Agility SDK exports must come from the executable itself, and its start-up error goes to the console or a
    # message box before anything of the engine runs.
    'Core/Source/Engine/HostEntry.h',
}

# OS, graphics and storage headers. Matched case-insensitively: Windows.h and windows.h are one file.
HEADERS = (r'windows|winbase|winnt|winuser|wingdi|winreg|winerror|winternl|winioctl|minwindef|minwinbase|fileapi'
           r'|handleapi|processthreadsapi|synchapi|memoryapi|sysinfoapi|libloaderapi|ioapiset|errhandlingapi'
           r'|shellapi|shlobj|shlobj_core|shobjidl|shobjidl_core|shlwapi|objbase|combaseapi|unknwn|comdef|comip|atlbase'
           r'|wrl|wrl/client|wrl/wrappers/corewrappers|bcrypt|ntstatus|cfapi|ioringapi|winsock2?|ws2tcpip|dbghelp|psapi|tlhelp32'
           r'|d3d12\w*|d3dcompiler|d3dx12\w*|dxgi\w*|dxcapi|dstorage\w*|pix3|wincodec|propvarutil|knownfolders')

# (name, pattern, flags)
GATES = [
    # nvrhi's compat/ directory is on every Core user's include path and gives <directx/d3d12.h>: the optional
    # directory takes it, as the renderer's d3d12-header gate does (nvrhi port brief 7.4, F8).
    ('os-header', r'#\s*include\s*[<"](directx[/\\])?(' + HEADERS + r')(\.h)?[>"]', re.IGNORECASE),
    # The Windows implementation's own headers include <Windows.h>: the same hole one step removed.
    ('platform-impl', r'#\s*include\s*[<"][^>"]*Platform/Windows/', re.IGNORECASE),
    # Win32 calls that have a frt::platform equivalent, or that asset code has no business making.
    ('win32-call', r'\b(CreateFile(2|[AW])?|_w(fopen|open)|ReadFile(Ex)?|WriteFile(Ex)?|CloseHandle|DeviceIoControl|GetFileAttributes(Ex)?[AW]?'
                   r'|SetFileAttributes[AW]?|GetFileInformationByHandle(Ex)?|GetFileInformationByName|SetFileInformationByHandle'
                   r'|GetFileSizeEx?|NtQueryInformationFile|NtCreateFile'
                   r'|FindFirstFile(Ex)?[AW]?|FindNextFile[AW]?|FindClose|MoveFile(Ex)?[AW]?|ReplaceFile[AW]?|CopyFile(Ex|2)?[AW]?'
                   r'|DeleteFile[AW]?|RemoveDirectory[AW]?|CreateDirectory[AW]?|FlushFileBuffers|LockFileEx?|GetVolumeInformation\w*'
                   r'|GetDriveType[AW]?|GetFinalPathNameByHandle[AW]?|ReadDirectoryChanges(Ex)?W|CreateIoCompletionPort'
                   r'|GetQueuedCompletionStatus(Ex)?|VirtualAlloc(Ex)?|VirtualFree(Ex)?|VirtualProtect(Ex)?|VirtualQuery(Ex)?'
                   r'|HeapAlloc|HeapFree|HeapCreate|GetProcessHeap|LocalAlloc|GlobalAlloc|CreateThread|_beginthreadex'
                   r'|SetThreadPriority|SetThreadDescription|SetThreadAffinityMask|WaitForSingleObject(Ex)?|WaitForMultipleObjects(Ex)?'
                   r'|CreateEvent(Ex)?[AW]?|SetEvent|ResetEvent|CreateMutex(Ex)?[AW]?|CreateSemaphore(Ex)?[AW]?|Sleep(Ex)?'
                   r'|QueryPerformanceCounter|QueryPerformanceFrequency|GetTickCount(64)?|GetSystemTimeAsFileTime|GetLastError'
                   r'|SetLastError|FormatMessage[AW]?|LoadLibrary(Ex)?[AW]?|GetProcAddress|FreeLibrary|GetModuleHandle(Ex)?[AW]?'
                   r'|CreateProcess[AW]?|TerminateProcess|CreateJobObject[AW]?|CreateNamedPipe[AW]?|ConnectNamedPipe'
                   r'|CoInitialize(Ex)?|CoUninitialize|CoCreateInstance|SHFileOperation[AW]?|SHCreateItemFromParsingName'
                   r'|OutputDebugString[AW]?|MessageBox[AW]?|GetEnvironmentVariable[AW]?|BCryptGenRandom|RegGetValue[AW]?'
                   r'|RegOpenKey(Ex)?[AW]?|CfGetSyncRootInfoBy\w+)\s*\(', 0),
    # Win32 and COM types and constants in code: a platform type in a signature or a handle kept in a struct.
    ('win32-type', r'\b(HANDLE|HMODULE|HINSTANCE|HWND|HRESULT|DWORD|BOOL|WORD|LPCWSTR|LPWSTR|LPCSTR|LPSTR|LPVOID'
                   r'|LARGE_INTEGER|ULARGE_INTEGER|FILETIME|OVERLAPPED|SECURITY_ATTRIBUTES|INVALID_HANDLE_VALUE'
                   r'|MAX_PATH|WIN32_FIND_DATA[AW]?|BY_HANDLE_FILE_INFORMATION|FILE_ID_\w+|IFileOperation\w*|IShellItem'
                   r'|ComPtr|IUnknown|REFIID|CRITICAL_SECTION|SRWLOCK|CONDITION_VARIABLE)\b', 0),
    # The graphics and storage APIs belong to the RHI and the I/O backend (§8.15 "What is not abstracted").
    ('gpu-api', r'\b(ID3D12\w+|IDXGI\w+|IDStorage\w+|D3D12_\w+|DXGI_\w+|DSTORAGE_\w+|D3D12CreateDevice|DStorageGetFactory)\b', 0),
    # Q22 (a), from W11: nvrhi is the renderer's (GPU pools are renderer code, AssetManager-Design §8.7): its headers
    # through any separator or case, its names, and a namespace declaration, using-directive or alias that reaches them.
    ('nvrhi', r'#\s*include\s*[<"](?i:nvrhi)[/\\]|\bnvrhi::|\bnamespace\s+(\w+\s*=\s*)?nvrhi\b', 0),
]

# Q22 (b), from W11: native D3D12 and DXGI, d3dcommon's D3D_* and nvrhi's D3D12-only interfaces only in the files of
# brief 2.1 rule 2, over every source CheckStrings reads (Tools/NvrhiSpike, the D3D12 conformance program, is none).
RENDERER_ROOTS = ['Core/Source', 'Editor/Source', 'Launcher/Source', 'AssetTool/Source', 'Core-Test',
                  'Templates/*/Source']
# An entry that is a whole file name (it ends in one of EXTENSIONS) allows that file alone; a directory ('/' at the end)
# or a file stem ('.' at the end) allows every file it starts.
RENDERER_ALLOWED = ('Core/Source/Graphics/Render/RHI/D3D12/', 'Core/Source/Graphics/Render/RHI/ShaderCompiler.',
                    'Core/Source/Graphics/Render/RHI/ShaderCache.', 'Core/Source/Graphics/Render/RHI/RHICommon.h',
                    'Core/Source/Engine/HostEntry.h',
                    # M6 decision 11: the one D3D12- and DirectStorage-aware file of the platform I/O layer (no header).
                    'Core/Source/Platform/Windows/DirectStorageIoBackend.cpp')
RENDERER_GATES = [
    # The headers by their own names, nvrhi's compat <directx/d3d12.h> among them.
    ('d3d12-header', r'#\s*include\s*[<"](directx[/\\])?(d3d12\w*|d3dx12\w*|d3dcommon|d3dcompiler|dxgi\w*'
                     r'|nvrhi[/\\]d3d12)(\.h)?[>"]', re.IGNORECASE),
    # Q21: the shader compiler's shim, which brings d3d12.h and dxgi1_6.h, stays the shader compiler's.
    ('shim-header', r'#\s*include\s*[<"]([^>"]*[/\\])?RHICommon\.h[>"]', re.IGNORECASE),
    ('backend-header', r'#\s*include\s*[<"]([^>"]*[/\\])?D3D12[/\\]', re.IGNORECASE),
    # \b before D3D12_ keeps the hosts' FRT_D3D12_AGILITY_EXPORTS (Engine/HostEntry.h) out; the last alternative
    # takes the D3D12 and DXGI functions the list does not name (D3D12GetInterface, DXGIDeclareAdapterRemovalSupport).
    ('d3d12-token', r'\b(ID3D12\w+|IDXGI\w+|D3D12_\w+|DXGI_\w+|D3D_\w+|D3D12CreateDevice|D3D12GetDebugInterface'
                    r'|D3D12SerializeVersionedRootSignature|CreateDXGIFactory\w*|DXGIGetDebugInterface\w*'
                    r'|Nvrhi_D3D12_\w+)\b|\bnvrhi::d3d12\b|\b(D3D12|DXGI)[A-Z]\w*\s*\(', 0),
]
# Lines elsewhere that name D3D12 by design, each to match exactly one stripped line of its file under its gate, so
# that a stale one reports itself: CorePch.h's two Agility SDK includes. The four lines CRenderer::GetAdapter() needed
# (its declaration and definition, Renderer.h's DXGI include, Renderer.cpp's include of the backend for its cast) went
# with follow-up F1 (brief 7.4), which put the display options behind the backend.
RENDERER_LINE_ALLOWANCES = [
    ('Core/Source/CorePch.h', 'd3d12-header', r'^#\s*include\s*<d3d12\.h>$'),
    ('Core/Source/CorePch.h', 'd3d12-header', r'^#\s*include\s*<dxgi1_6\.h>$'),
]

# M6 decision 11: DirectStorage only in the platform I/O layer's DirectStorage backend, over every source under
# RENDERER_ROOTS, the RENDERER_ALLOWED ones included. Its allowed files are exact paths, each one that must exist: the
# backend's .cpp alone (it has no header; HostIoBackendWindows.cpp declares its factory, so no SDK type leaves it).
DSTORAGE_ALLOWED = ('Core/Source/Platform/Windows/DirectStorageIoBackend.cpp',)
DSTORAGE_GATES = [
    # The headers through any directory, separator or case (dstorage.h, dstorageerr.h); the names in code: the
    # interfaces, the structs, enums and macros, and the functions (DStorageGetFactory, DStorageSetConfiguration).
    ('dstorage', r'(?i:#\s*include\s*[<"]([^>"]*[/\\])?dstorage\w*(\.h)?[>"])'
                 r'|\b(IDStorage\w+|DSTORAGE_\w+|DStorage\w+\s*\()', 0),
]

# The widgets that draw a reflected object. Of the asset system they know the archive, whose types reflection's own
# headers name, and the asset commands, for MakeDefaultEditValue. Any directory above, separator or case counts, as the
# compiler takes it; UI/Assets is not the asset system.
WIDGET_FILES = 'Core/Source/UI/ReflectedObjectWidgets.*'
WIDGET_GATES = [
    ('widget-asset-header', r'#\s*include\s*[<"]([^>"]*[/\\])?(?<!UI/)(?<!UI\\)Assets[/\\]'
                            r'(?!(Archive|Meta[/\\]AssetCommands)\.h[>"])', re.IGNORECASE),
]


def glob_regex(pattern):
    """A repository-relative glob (* and ? stay inside one directory) as a regular expression without its anchors."""
    return ''.join('[^/]*' if c == '*' else '[^/]' if c == '?' else re.escape(c) for c in pattern)


def is_scanned(relative):
    """Whether the asset-system gates (GATES) apply to the repository-relative path."""
    if not relative.endswith(EXTENSIONS) or relative in EXEMPT_FILES:
        return False
    return (any(relative.startswith(directory + '/') for directory in SCANNED_DIRS)
            or any(re.fullmatch(glob_regex(pattern), relative) for pattern in SCANNED_FILES))


def is_under_renderer_roots(relative):
    """Whether the repository-relative path is a source under RENDERER_ROOTS (the templates' through glob)."""
    return relative.endswith(EXTENSIONS) and any(re.match(glob_regex(root) + '/', relative) for root in RENDERER_ROOTS)


def is_renderer_allowed(relative):
    """Whether RENDERER_ALLOWED gives the repository-relative path the native API: a whole file name exactly, a
    directory or file stem as a prefix."""
    return any(relative == entry if entry.endswith(EXTENSIONS) else relative.startswith(entry) for entry in RENDERER_ALLOWED)


def gate_groups(relative):
    """The gate lists that apply to the repository-relative path: GATES for the asset system, WIDGET_GATES for
    WIDGET_FILES, RENDERER_GATES outside the files RENDERER_ALLOWED gives the native API, DSTORAGE_GATES outside
    DSTORAGE_ALLOWED."""
    groups = []
    if is_scanned(relative):
        groups.append(GATES)
    if relative.endswith(EXTENSIONS) and re.fullmatch(glob_regex(WIDGET_FILES), relative):
        groups.append(WIDGET_GATES)
    if is_under_renderer_roots(relative):
        if not is_renderer_allowed(relative):
            groups.append(RENDERER_GATES)
        if relative not in DSTORAGE_ALLOWED:
            groups.append(DSTORAGE_GATES)
    return groups


def check_lines(relative, lines):
    """Runs every gate that applies to the repository-relative path over its lines (comments already blanked).
    Returns (hits, allowed): each hit (gate, line number, line), and the index into RENDERER_LINE_ALLOWANCES of each
    line an allowance of its file and gate matched, which counts for that allowance instead of as a hit."""
    hits, allowed = [], []
    for gates in gate_groups(relative):
        for name, pattern, flags in gates:
            for number, line in enumerate(lines, 1):
                if not re.search(pattern, line, flags):
                    continue
                matched = [index for index, (path, gate, allowance) in enumerate(RENDERER_LINE_ALLOWANCES)
                           if path == relative and gate == name and re.search(allowance, line.strip())]
                if matched:
                    allowed.extend(matched)
                else:
                    hits.append((name, number, line))
    return hits, allowed


def checked_files():
    """Repository-relative paths of every file on disk that at least one gate applies to, sorted."""
    directories = list(SCANNED_DIRS)
    for root in RENDERER_ROOTS:
        if '*' in root:
            directories.extend(sorted(os.path.relpath(path, ROOT).replace(os.sep, '/')
                                      for path in glob.glob(os.path.join(ROOT, *root.split('/')))))
        else:
            directories.append(root)
    # Walk each tree once: a scanned directory inside a renderer root is in it already.
    directories = [directory for directory in set(directories)
                   if not any(directory.startswith(other + '/') for other in directories)]
    candidates = set()
    for directory in directories:
        for base, _, names in os.walk(os.path.join(ROOT, *directory.split('/'))):
            for name in names:
                candidates.add(os.path.relpath(os.path.join(base, name), ROOT).replace(os.sep, '/'))
    for pattern in SCANNED_FILES:
        for path in glob.glob(os.path.join(ROOT, pattern)):
            candidates.add(os.path.relpath(path, ROOT).replace(os.sep, '/'))
    return sorted(relative for relative in candidates if gate_groups(relative))


def stripped_lines(relative):
    """The file's lines with their comments blanked (line count kept)."""
    with open(os.path.join(ROOT, relative), 'r', encoding='utf-8', errors='replace') as source:
        return strip_comments(source.read()).split('\n')


def main():
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')
    hits = {name: 0 for gates in (GATES, WIDGET_GATES, RENDERER_GATES, DSTORAGE_GATES) for name, _, _ in gates}
    allowance_counts = [0] * len(RENDERER_LINE_ALLOWANCES)
    files = checked_files()
    for relative in files:
        found, allowed = check_lines(relative, stripped_lines(relative))
        for name, number, line in found:
            hits[name] += 1
            print(f'{name:12} {relative}:{number}: {line.strip()[:160]}')
        for index in allowed:
            allowance_counts[index] += 1

    # An allowance that did not count exactly once is a hit of its own, and so is an allowed DirectStorage file that
    # is not a source on disk under RENDERER_ROOTS.
    allowance_hits = 0
    for (path, gate, allowance), count in zip(RENDERER_LINE_ALLOWANCES, allowance_counts):
        if count != 1:
            allowance_hits += 1
            print(f'allowance   {path}: /{allowance}/ under {gate} matched {count} line(s), not 1')
    for path in DSTORAGE_ALLOWED:
        if not (is_under_renderer_roots(path) and os.path.isfile(os.path.join(ROOT, *path.split('/')))):
            allowance_hits += 1
            print(f'allowance   {path}: allowed under dstorage, but no such source under RENDERER_ROOTS')

    for name, count in list(hits.items()) + [('allowance', allowance_hits)]:
        print(f'gate {name:12} {count} hit(s)')
    total = sum(hits.values()) + allowance_hits
    print(f'total {total} hit(s) in {len(files)} file(s)')
    return 1 if total else 0


if __name__ == '__main__':
    sys.exit(main())
