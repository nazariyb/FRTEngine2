"""Unit tests of Tools/Lint/CheckPlatform.py: its gates run over lines in memory under repository-relative paths,
most of them paths of files that do not exist yet (M6 decision 11), so a gate or a scanned glob that stops matching
fails here before the file it guards is written. Verify runs it beside 'lint platform' (the 'lint platform
self-test' step).

    python -I Tools/Lint/CheckPlatformTest.py

Standard library only.
"""
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))   # -I leaves the script's directory off sys.path
sys.dont_write_bytecode = True    # no __pycache__ in the tree (verify's git status)
import CheckPlatform as cp  # noqa: E402
from CheckStrings import strip_comments  # noqa: E402

ASSET_FILE = 'Core/Source/Assets/Runtime/LoadPipeline.cpp'
BLOCKING_BACKEND = 'Core/Source/Platform/BlockingIoBackend.cpp'
DSTORAGE_BACKEND = 'Core/Source/Platform/Windows/DirectStorageIoBackend.cpp'


def gates_hit(relative, text):
    """The names of the gates that hit the text as the lint reads it under the path (comments blanked), sorted."""
    hits, _ = cp.check_lines(relative, strip_comments(text).split('\n'))
    return sorted({name for name, _, _ in hits})


class AssetSystemGates(unittest.TestCase):
    def test_directx_d3d12_include_in_an_asset_file_hits_the_os_header_gate(self):
        # nvrhi's compat/ directory gives every Core user <directx/d3d12.h> (port brief 7.4, F8).
        self.assertIn('os-header', gates_hit(ASSET_FILE, '#include <directx/d3d12.h>\n'))
        self.assertIn('os-header', gates_hit(ASSET_FILE, '#include "DirectX\\d3d12.h"\n'))
        self.assertIn('os-header', gates_hit(ASSET_FILE, '#  include <directx/dxgi1_6.h>\n'))

    def test_dstorage_include_in_an_asset_file_hits_the_os_header_and_dstorage_gates(self):
        found = gates_hit(ASSET_FILE, '#include <dstorage.h>\n')
        self.assertIn('os-header', found)
        self.assertIn('dstorage', found)

    def test_create_file_in_the_blocking_backend_hits_the_win32_call_gate(self):
        # The platform-neutral backend (decision 13) is scanned although Platform/*.cpp otherwise is not.
        self.assertIn('win32-call', gates_hit(BLOCKING_BACKEND, 'void* File = CreateFileW(Path, 0, 0, nullptr, 3, 0, nullptr);\n'))
        self.assertIn('os-header', gates_hit('Core/Source/Platform/BlockingIoBackend.h', '#include <Windows.h>\n'))

    def test_the_asset_system_ui_files_are_scanned_and_their_neighbours_are_not(self):
        for path in ('Core/Source/UI/ReflectedObjectWidgets.cpp', 'Core/Source/UI/ReflectedObjectWidgets.h',
                     'Core/Source/UI/LoadedAssetsPanel.cpp', 'Core/Source/UI/LoadedAssetsPanel.h'):
            with self.subTest(path=path):
                self.assertEqual(gates_hit(path, '#include <Windows.h>\n'), ['os-header'])
        self.assertEqual(gates_hit('Core/Source/UI/ImGuiLayer.cpp', '#include <Windows.h>\n'), [])

    def test_the_blocks_of_the_asset_panels_are_scanned(self):
        for path in ('Core/Source/UI/Assets/AssetStyle.h', 'Core/Source/UI/Assets/AssetPicker.cpp',
                     'Core/Source/UI/Assets/Grid/Clipboard.cpp'):
            with self.subTest(path=path):
                self.assertEqual(gates_hit(path, '#include <Windows.h>\n'), ['os-header'])
                self.assertEqual(gates_hit(path, 'SHFileOperationW(&Operation);\n'), ['win32-call'])
        self.assertEqual(gates_hit('Core/Source/UI/AssetsLegend.cpp', '#include <Windows.h>\n'), [])

    def test_the_key_scopes_are_scanned_and_the_input_beside_them_is_not(self):
        for path in ('Core/Source/Input/KeyScopes.h', 'Core/Source/Input/KeyScopes.cpp'):
            with self.subTest(path=path):
                self.assertEqual(gates_hit(path, 'void OnKey (HWND Window);\n'), ['win32-type'])
        self.assertEqual(gates_hit('Core/Source/Input/Input.cpp', 'void OnKey (HWND Window);\n'), [])

    def test_a_scanned_glob_stays_inside_its_directory(self):
        # Platform/Windows/ is the Win32 implementation's home: Core/Source/Platform/*.h must not reach into it.
        self.assertEqual(gates_hit('Core/Source/Platform/Windows/FileSystemWindows.h', '#include <Windows.h>\n'), [])
        self.assertEqual(gates_hit('Core/Source/Platform/Windows/BlockingIoBackend.cpp', 'CreateFileW(Path);\n'), [])

    def test_a_clean_asset_line_hits_nothing(self):
        text = ('#include "Platform/IoBackend.h"\n'
                '// #include <dstorage.h> and CreateFileW( in a comment are not code.\n'
                'const uint32 StoredSize = Location.StoredSize;\n'
                'std::unique_ptr<platform::IIoBackend> Backend = platform::CreateBlockingIoBackend();\n')
        self.assertEqual(gates_hit(ASSET_FILE, text), [])


class WidgetGate(unittest.TestCase):
    WIDGETS = 'Core/Source/UI/ReflectedObjectWidgets.cpp'

    def test_the_widgets_include_no_header_of_the_asset_system(self):
        for header in ('Assets/AssetRegistry.h', 'Assets/Registry/RegistryView.h', 'Assets/Meta/AssetRepairs.h',
                       'Assets/Meta/AssetCommandsExtra.h', 'Assets/ArchiveNodes.h', 'assets\\assetid.h',
                       '../Assets/AssetId.h'):
            for path in (self.WIDGETS, 'Core/Source/UI/ReflectedObjectWidgets.h'):
                with self.subTest(header=header, path=path):
                    self.assertEqual(gates_hit(path, f'#include "{header}"\n'), ['widget-asset-header'])
        self.assertEqual(gates_hit(self.WIDGETS, '#  include <Assets/AssetId.h>\n'), ['widget-asset-header'])

    def test_the_two_headers_they_need_are_allowed(self):
        text = ('#include "Assets/Archive.h"\n'
                '#include "Assets/Meta/AssetCommands.h"\n')
        self.assertEqual(gates_hit(self.WIDGETS, text), [])

    def test_the_blocks_of_the_asset_panels_are_not_the_asset_system(self):
        self.assertEqual(gates_hit(self.WIDGETS, '#include "UI/Assets/ReferenceCell.h"\n'), [])

    def test_no_other_file_has_the_gate(self):
        for path in ('Core/Source/UI/LoadedAssetsPanel.cpp', 'Core/Source/UI/Assets/ReferenceCell.cpp',
                     'Core/Source/UI/ReflectedObjectWidgetsExtra.cpp', 'Core/Source/Assets/AssetRegistry.cpp'):
            with self.subTest(path=path):
                self.assertEqual(gates_hit(path, '#include "Assets/AssetRegistry.h"\n'), [])


class RendererAndDirectStorageGates(unittest.TestCase):
    def test_the_dstorage_gate_covers_the_renderers_allowed_files(self):
        # The D3D12 backend may name D3D12 but not DirectStorage (decision 11).
        backend = 'Core/Source/Graphics/Render/RHI/D3D12/D3D12Backend.cpp'
        self.assertEqual(gates_hit(backend, 'ID3D12Device* Device = nullptr;\n'), [])
        self.assertEqual(gates_hit(backend, 'IDStorageFactory* Factory = nullptr;\n'), ['dstorage'])
        self.assertEqual(gates_hit('Core/Source/Engine/HostEntry.h', '#include "DirectStorage/dstorage.h"\n'), ['dstorage'])

    def test_the_dstorage_gate_covers_every_renderer_root(self):
        cases = [('Editor/Source/Editor.cpp', 'DStorageGetFactory(Iid, &Factory);'),
                 ('Launcher/Source/Launcher.cpp', 'DSTORAGE_REQUEST Request = {};'),
                 ('Core-Test/Platform/BlockingIoBackendTest.cpp', 'DStorageSetConfiguration (&Configuration);'),
                 ('Templates/Blank/Source/BlankGame.cpp', '#include <DStorageErr.h>'),
                 ('Core/Source/Graphics/Render/Renderer.cpp', 'IDStorageQueue2* Queue = nullptr;')]
        for path, line in cases:
            with self.subTest(path=path):
                self.assertEqual(gates_hit(path, line + '\n'), ['dstorage'])

    def test_the_dstorage_gate_leaves_engine_names_alone(self):
        text = ('class CDirectStorageIoBackend;\n'
                'FRT_DSTORAGE_STAGING_MB = 32;\n'
                'Desc.bDisableGpuDecompression = true;\n')
        self.assertEqual(gates_hit('Core/Source/Engine/Engine.cpp', text), [])

    def test_directx_d3d12_include_outside_the_asset_system_hits_only_the_renderer_gate(self):
        self.assertEqual(gates_hit('Editor/Source/Editor.cpp', '#include <directx/d3d12.h>\n'), ['d3d12-header'])

    def test_the_dstorage_gate_admits_only_the_direct_storage_backends_cpp(self):
        # Decision 11 (D6b): the backend's .cpp alone, by its exact path - not a header beside it, not its neighbours,
        # not a longer name that starts with it, not its test.
        self.assertEqual(cp.DSTORAGE_ALLOWED, (DSTORAGE_BACKEND,))
        text = ('#include <dstorage.h>\n'
                'IDStorageFactory* Factory = nullptr;\n'
                'DSTORAGE_QUEUE_DESC Desc {};\n'
                'Runtime.GetFactory(IID_PPV_ARGS(&Factory)); DStorageGetFactory (Iid, &Factory);\n')
        self.assertEqual(gates_hit(DSTORAGE_BACKEND, text), [])
        for path in ('Core/Source/Platform/Windows/DirectStorageIoBackend.h',
                     'Core/Source/Platform/Windows/DirectStorageIoBackend.cpp.inl',
                     'Core/Source/Platform/Windows/HostIoBackendWindows.cpp',
                     'Core/Source/Platform/DirectStorageIoBackend.cpp',
                     'Core-Test/Platform/DirectStorageIoBackendTest.cpp'):
            with self.subTest(path=path):
                self.assertIn('dstorage', gates_hit(path, text))
        # The same exact entry in RENDERER_ALLOWED lets it name D3D12 (it holds the renderer's device, and M8 decision 6
        # keeps the D3D12 calls of its GPU-destination writes there); its neighbours and a longer name starting with its own
        # may not.
        d3d12 = '#include <d3d12.h>\nID3D12Device* Device = nullptr;\n'
        self.assertEqual(gates_hit(DSTORAGE_BACKEND, d3d12), [])
        for path in ('Core/Source/Platform/Windows/HostIoBackendWindows.cpp',
                     'Core/Source/Platform/Windows/DirectStorageIoBackend.cpp.inl'):
            with self.subTest(path=path):
                self.assertEqual(gates_hit(path, d3d12), ['d3d12-header', 'd3d12-token'])

    def test_a_line_allowance_counts_instead_of_a_hit(self):
        hits, allowed = cp.check_lines('Core/Source/CorePch.h', ['#include <d3d12.h>', '#include <dxgi1_6.h>'])
        self.assertEqual(hits, [])
        self.assertEqual(sorted(allowed), [0, 1])


if __name__ == '__main__':
    result = unittest.main(exit=False, verbosity=1).result
    count = result.testsRun
    if result.wasSuccessful():
        print(f'platform lint self-test: {count} tests passed')
        sys.exit(0)
    sys.exit(1)
