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
compiler with its shim, the hosts' Engine/HostEntry.h and GraphicsUtility.*. An include is matched by
the header's own name through any directory, separator or case the compiler takes: a quoted include is
found beside its file first, and nvrhi's compat/ directory gives every user of Core <directx/d3d12.h>.
A few lines elsewhere name D3D12 by design (CorePch.h's two Agility SDK includes; CRenderer::GetAdapter()
until follow-up F1), each allowed by a pattern that must match exactly one line of its whole stripped file,
so a stale allowance reports itself.

    python -I Tools/Lint/CheckPlatform.py

Prints every hit, then a count per gate of both scans and one for the allowances; exit code 1 when
there is any. Comments are not checked; string literals are. Standard library only. Later milestones
add their directories to SCANNED (the registry, the DDC, the loader).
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

# Directories scanned recursively, then single files (globs) scanned as they are: the asset system
# (AssetTool, its host, included), the infrastructure it calls (path globs, diagnostics, the log,
# functions, CPU scopes, the memory pool, the worker pool), reflection, and the engine's start-up and
# game module (M5: modules load through Platform/Module.h).
SCANNED_DIRS = ['Core/Source/Assets', 'Core/Source/Hash', 'Core/Source/Diagnostics', 'Core/Source/Log',
                'Core/Source/Functional', 'Core/Source/Jobs', 'AssetTool/Source', 'Core/Source/Engine',
                'Core/Source/Reflect']
SCANNED_FILES = ['Core/Source/Platform/*.h', 'Core/Source/Containers/PathGlob.*', 'Core/Source/Profiler/CpuProfiler.*',
                 'Core/Source/Memory/MemoryPool.*']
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
    ('os-header', r'#\s*include\s*[<"](' + HEADERS + r')(\.h)?[>"]', re.IGNORECASE),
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
RENDERER_ALLOWED = ('Core/Source/Graphics/Render/RHI/D3D12/', 'Core/Source/Graphics/Render/RHI/ShaderCompiler.',
                    'Core/Source/Graphics/Render/RHI/ShaderCache.', 'Core/Source/Graphics/Render/RHI/RHICommon.h',
                    'Core/Source/Engine/HostEntry.h', 'Core/Source/Graphics/Render/GraphicsUtility.')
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
# that a stale one reports itself: CorePch.h's two Agility SDK includes; CRenderer::GetAdapter() with its header's
# DXGI include and Renderer.cpp's include of the backend for its cast, until follow-up F1 (brief 7.4).
RENDERER_LINE_ALLOWANCES = [
    ('Core/Source/CorePch.h', 'd3d12-header', r'^#\s*include\s*<d3d12\.h>$'),
    ('Core/Source/CorePch.h', 'd3d12-header', r'^#\s*include\s*<dxgi1_6\.h>$'),
    ('Core/Source/Graphics/Render/Renderer.h', 'd3d12-header', r'^#\s*include\s*<dxgi1_6\.h>$'),
    ('Core/Source/Graphics/Render/Renderer.h', 'd3d12-token', r'^IDXGIAdapter1\s*\*\s*GetAdapter\s*\(\s*\)\s*;$'),
    ('Core/Source/Graphics/Render/Renderer.cpp', 'd3d12-token',
     r'^IDXGIAdapter1\s*\*\s*CRenderer::GetAdapter\s*\(\s*\)\s*\{\s*return\s+NativeBackend\s*\(\s*\*\s*Backend\s*\)'
     r'\s*\.\s*GetAdapter\s*\(\s*\)\s*;\s*\}$'),
    ('Core/Source/Graphics/Render/Renderer.cpp', 'backend-header',
     r'^#\s*include\s*"Graphics/Render/RHI/D3D12/D3D12Backend\.h"$'),
]


def scanned_files():
    """Repository-relative paths of every file the gates apply to, sorted."""
    files = set()
    for directory in SCANNED_DIRS:
        for base, _, names in os.walk(os.path.join(ROOT, directory)):
            for name in names:
                if name.endswith(EXTENSIONS):
                    files.add(os.path.relpath(os.path.join(base, name), ROOT).replace(os.sep, '/'))
    for pattern in SCANNED_FILES:
        for path in glob.glob(os.path.join(ROOT, pattern)):
            if path.endswith(EXTENSIONS):
                files.add(os.path.relpath(path, ROOT).replace(os.sep, '/'))
    return sorted(files - EXEMPT_FILES)


def renderer_files():
    """Repository-relative paths of every file the renderer gates apply to, sorted: the sources under RENDERER_ROOTS
    (the templates' through glob), less the files RENDERER_ALLOWED gives the native API."""
    roots = []
    for root in RENDERER_ROOTS:
        path = os.path.join(ROOT, *root.split('/'))
        roots.extend(sorted(glob.glob(path)) if '*' in root else [path])
    files = set()
    for directory in roots:
        for base, _, names in os.walk(directory):
            for name in names:
                if name.endswith(EXTENSIONS):
                    relative = os.path.relpath(os.path.join(base, name), ROOT).replace(os.sep, '/')
                    if not relative.startswith(RENDERER_ALLOWED):
                        files.add(relative)
    return sorted(files)


def stripped_lines(relative):
    """The file's lines with their comments blanked (line count kept)."""
    with open(os.path.join(ROOT, relative), 'r', encoding='utf-8', errors='replace') as source:
        return strip_comments(source.read()).split('\n')


def main():
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')
    hits = {name: 0 for name, _, _ in GATES}
    files = scanned_files()
    for relative in files:
        lines = stripped_lines(relative)
        for name, pattern, flags in GATES:
            for number, line in enumerate(lines, 1):
                if re.search(pattern, line, flags):
                    hits[name] += 1
                    print(f'{name:12} {relative}:{number}: {line.strip()[:160]}')

    # The renderer scan. A line that an allowance of its file and gate matches counts for that allowance instead of
    # as a hit; an allowance that did not count exactly once is a hit of its own.
    renderer_hits = {name: 0 for name, _, _ in RENDERER_GATES}
    allowance_counts = [0] * len(RENDERER_LINE_ALLOWANCES)
    renderer = renderer_files()
    for relative in renderer:
        lines = stripped_lines(relative)
        for name, pattern, flags in RENDERER_GATES:
            for number, line in enumerate(lines, 1):
                if not re.search(pattern, line, flags):
                    continue
                allowed = False
                for index, (path, gate, allowance) in enumerate(RENDERER_LINE_ALLOWANCES):
                    if path == relative and gate == name and re.search(allowance, line.strip()):
                        allowance_counts[index] += 1
                        allowed = True
                if not allowed:
                    renderer_hits[name] += 1
                    print(f'{name:12} {relative}:{number}: {line.strip()[:160]}')
    allowance_hits = 0
    for (path, gate, allowance), count in zip(RENDERER_LINE_ALLOWANCES, allowance_counts):
        if count != 1:
            allowance_hits += 1
            print(f'allowance   {path}: /{allowance}/ under {gate} matched {count} line(s), not 1')

    for name, count in list(hits.items()) + list(renderer_hits.items()) + [('allowance', allowance_hits)]:
        print(f'gate {name:12} {count} hit(s)')
    total = sum(hits.values()) + sum(renderer_hits.values()) + allowance_hits
    print(f'total {total} hit(s) in {len(set(files) | set(renderer))} file(s)')
    return 1 if total else 0


if __name__ == '__main__':
    sys.exit(main())
