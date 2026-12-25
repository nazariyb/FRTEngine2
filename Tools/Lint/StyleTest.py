"""Tests of Tools/Lint/Style.py: the naming rules over a fixture in memory, and the pre-commit, working-tree, CI and
Claude Code flows in throwaway git repositories (fix and continue, unstaged edits, CRLF working files, legacy names,
merge commits).

    python -I Tools/Lint/StyleTest.py

Runs in Style.py's tools environment (it installs it on first use, as Style.py does).
"""
import json
import os
import subprocess
import sys
import tempfile
import textwrap
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))   # -I leaves the script's directory off sys.path
sys.dont_write_bytecode = True    # no __pycache__ in the tree (verify's git status)
import Style  # noqa: E402

STYLE = Path(__file__).resolve().parent / 'Style.py'
CLANG_FORMAT = Style.ENGINE_ROOT / '.clang-format'


def names(source):
    """{name: code or 'ok'} of every declaration in source, as the naming check judges it."""
    data = textwrap.dedent(source).encode()
    result = {}
    for declaration in Style.Namer(data, Style.Parser().parse(data)).declarations():
        result[declaration.name] = declaration.code if declaration.rule else 'ok'
    return result


class Naming(unittest.TestCase):
    def test_types(self):
        found = names('''
            struct Health_D { float Value = 0; };
            struct Comp_Health { float Value; };
            class Renderer_I { public: virtual ~Renderer_I () = default; virtual void Draw () = 0; };
            class Shape_A { public: virtual void Draw () = 0; int Sides; };
            class Plain { };
            class Foo_X { };
            class Bad_Family_T { };
            template <typename T> concept Hashable_C = true;
            using Path_D = std::filesystem::path;
            using uint32 = std::uint32_t;
            ''')
        self.assertEqual(found['Health_D'], 'ok')
        self.assertEqual(found['Comp_Health'], 'ok')
        self.assertEqual(found['Renderer_I'], 'ok')
        self.assertEqual(found['Shape_A'], 'ok')
        self.assertEqual(found['Plain'], 'NAME001')
        self.assertEqual(found['Foo_X'], 'NAME001')
        self.assertEqual(found['Bad_Family_T'], 'NAME001')
        self.assertEqual(found['Hashable_C'], 'ok')
        self.assertEqual(found['Path_D'], 'ok')
        self.assertEqual(found['uint32'], 'ok')

    def test_kinds(self):
        found = names('''
            struct Comp_Bad { virtual void Run (); };
            struct Owner_D { std::unique_ptr<int> Data; };
            struct Base_T {};
            struct Derived_D : public Base_T {};
            struct Copyless_D { Copyless_D (const Copyless_D&) = delete; };
            class Leaky_I { public: virtual void Draw () = 0; int State; };
            class AllPure_A { public: virtual void Draw () = 0; };
            class NoPure_A { public: void Draw (); };
            class Pure_T { public: virtual void Draw () = 0; };
            enum class Mode_T : uint8 { Fast };
            using View_H = Health_D;
            struct Health_D {};
            ''')
        for name in ('Comp_Bad', 'Owner_D', 'Derived_D', 'Copyless_D', 'Leaky_I', 'AllPure_A', 'NoPure_A', 'Pure_T',
                     'Mode_T', 'View_H'):
            self.assertEqual(found[name], 'NAME002', name)

    def test_enums(self):
        found = names('''
            enum class Mode_E : uint8 { Fast, slow_mode };
            // Unscoped: indexes RayCounts[] in a hot loop
            enum RayCounter_E : uint32 { RC_Primary, Secondary };
            enum : uint8 { Anon = 1 };
            ''')
        self.assertEqual(found['Fast'], 'ok')
        self.assertEqual(found['slow_mode'], 'NAME009')
        self.assertEqual(found['RC_Primary'], 'ok')
        self.assertEqual(found['Secondary'], 'NAME009')
        self.assertEqual(found['(anonymous)'], 'NAME009')
        bare = Style.Namer(b'enum Bare_E { B_One };', Style.Parser().parse(b'enum Bare_E { B_One };')).declarations()
        rules = [d.rule for d in bare if d.name == 'Bare_E' and d.rule]
        self.assertEqual(len(rules), 2, rules)   # no // Unscoped: reason, no underlying type

    def test_variables_and_functions(self):
        found = names('''
            constexpr int kLimit = 3;
            constexpr int Limit = 3;
            static bool gbVerbose = false;
            static int Counter = 0;
            template <typename T> inline constexpr bool IsSmall = sizeof(T) < 8;
            template <typename T> struct Traits_D { static constexpr bool bDefined = true; static constexpr bool value = true; };
            template <typename TValue, typename F, int Count, bool bConst, bool Flag> struct Box_D {};
            class Widget_T
            {
            public:
                Widget_T (int InCount, bool visible, int count, HWND hWnd, bool& bOutFound);
                void Run (int X) override;
                void lower_case ();
                int begin ();
                static constexpr uint32 kMax = 4;
                static inline int Next = 0;
                bool Ready = false;
                HWND hWindow = nullptr;
                std::atomic<bool> bStop;
            };
            void Free (int X)
            {
                const int count = 3;
                const int Total = 3;
                static const int kTable[] = { 1 };
                static int calls = 0;
                bool found = false;
                FString text(X);
                auto f = [&] (int Y, int z) { return Y; };
            }
            namespace BadSpace {}
            namespace YAML { template <> struct convert<int> { static bool decode (); }; }
            #define FRT_GOOD 1
            #define BAD_MACRO 2
            #define NOMINMAX
            ''')
        expected = {
            'kLimit': 'ok', 'Limit': 'NAME007', 'gbVerbose': 'ok', 'Counter': 'NAME007', 'IsSmall': 'ok',
            'bDefined': 'ok', 'value': 'ok', 'TValue': 'ok', 'F': 'NAME008', 'Count': 'ok', 'bConst': 'ok',
            'Flag': 'NAME008', 'InCount': 'ok', 'visible': 'NAME004', 'hWnd': 'ok', 'bOutFound': 'ok',
            'lower_case': 'NAME003', 'kMax': 'ok', 'Next': 'NAME005', 'Ready': 'NAME005', 'hWindow': 'ok',
            'bStop': 'ok', 'Free': 'ok', 'count': 'ok', 'Total': 'NAME006', 'kTable': 'ok', 'calls': 'NAME006',
            'found': 'NAME006', 'text': 'ok', 'f': 'ok', 'Y': 'ok', 'z': 'NAME004', 'BadSpace': 'NAME010',
            'FRT_GOOD': 'ok', 'BAD_MACRO': 'NAME011', 'NOMINMAX': 'ok',
        }
        for name, code in expected.items():
            self.assertEqual(found.get(name), code, name)
        self.assertNotIn('Run', found)      # an override: its base names it
        self.assertNotIn('begin', found)    # std's range-for protocol
        self.assertNotIn('decode', found)   # yaml-cpp's own


class Scope(unittest.TestCase):
    def test_excluded(self):
        for path in ('Core/Source/A.h', 'Templates/Blank/Source/Blank.cpp', 'Core-Test/A.CPP'):
            self.assertTrue(Style.is_cpp(path), path)
        for path in ('ThirdParty/imgui/imgui.h', 'Core/ThirdParty/A.h', 'Core/Source/Unicode/Tables.generated.inl',
                     'Core-Test/FrozenTemplates/v10/Blank/Source/Blank.cpp', 'Core/Content/Shaders/A.hlsl'):
            self.assertFalse(Style.is_cpp(path), path)


class Repository:
    """A throwaway repository with the engine's .clang-format and CRLF working files (core.autocrlf=true)."""

    def __init__(self, folder):
        self.top = Path(folder)
        self.git('init', '-q')
        for key, value in (('core.autocrlf', 'true'), ('user.email', 'style@test'), ('user.name', 'Style Test'),
                           ('commit.gpgsign', 'false')):
            self.git('config', key, value)
        (self.top / '.clang-format').write_bytes(CLANG_FORMAT.read_bytes())

    def git(self, *args, check=True):
        return subprocess.run(['git', *args], cwd=self.top, capture_output=True, check=check).stdout

    def write(self, path, text):
        file = self.top / path
        file.parent.mkdir(parents=True, exist_ok=True)
        file.write_bytes(textwrap.dedent(text).lstrip('\n').replace('\n', '\r\n').encode())

    def read(self, path):
        return (self.top / path).read_bytes()

    def staged(self, path):
        return self.git('show', f':{path}').decode()

    def style(self, *args, stdin=None):
        result = subprocess.run([sys.executable, '-I', str(STYLE), *args], cwd=self.top, capture_output=True,
                                input=stdin, env=dict(os.environ, FRT_STYLE_IN_TOOLS='1'))
        return result.returncode, result.stdout.decode('utf-8', errors='replace')

    def commit_all(self, message='base'):
        self.git('add', '-A')
        self.git('commit', '-q', '-m', message)


BASE = '''
    namespace frt
    {
    struct SLegacy
    {
    	int Count;
    };
    class CWidget : public CBase
    {
    public:
    	void Run(int X) override;
    };
    void Free(int X)
    {
    	if (X) return;
    }
    }
    '''


class Flows(unittest.TestCase):
    def setUp(self):
        self.folder = tempfile.TemporaryDirectory(prefix='frt-style-test-')
        self.repo = Repository(self.folder.name)
        self.repo.write('Src/A.h', BASE)
        self.repo.commit_all()

    def tearDown(self):
        self.folder.cleanup()

    def edit(self):
        text = self.repo.read('Src/A.h').decode()
        text = text.replace('\tint Count;\r\n', '\tint Count;  int  Other;\r\n')
        text = text.replace('\tvoid Run(int X) override;\r\n', '\tvoid Run(int X) override;\r\n\tvoid Stop(int  Y)   override;\r\n')
        text = text.replace('void Free(int X)\r\n', 'struct Fresh_D { bool bReady; };\r\nvoid Free(int X)\r\n')
        (self.repo.top / 'Src/A.h').write_bytes(text.encode())

    def test_staged_fix_and_continue(self):
        self.edit()
        self.repo.git('add', 'Src/A.h')
        with open(self.repo.top / 'Src/A.h', 'ab') as file:
            file.write(b'// unstaged tail\r\n')
        code, output = self.repo.style('--staged')
        self.assertEqual(code, 1, output)
        self.assertIn('STYLE001 Src/A.h', output)
        code, output = self.repo.style('--staged', '--fix')
        self.assertEqual(code, 0, output)
        staged = self.repo.staged('Src/A.h')
        self.assertIn('\tint Count;\n\tint Other;\n', staged)
        self.assertIn('\tvirtual void Stop (int Y) override;\n', staged)
        self.assertIn('\tvoid Run(int X) override;\n', staged)           # an untouched line keeps its layout
        self.assertIn('};\n\n\nstruct Fresh_D\n{\n\tbool bReady;\n};\n\n\nvoid Free(int X)\n', staged)
        self.assertIn('\tif (X) return;\n', staged)                      # untouched
        working = self.repo.read('Src/A.h')
        self.assertIn(b'\r\n', working)                                  # CRLF stays
        self.assertTrue(working.endswith(b'// unstaged tail\r\n'))       # the unstaged edit stays, unstaged
        self.assertEqual(working.replace(b'\r\n', b'\n').decode(), staged + '// unstaged tail\n')
        code, output = self.repo.style('--staged')
        self.assertEqual((code, output), (0, ''))                        # idempotent

    def test_naming_legacy_and_new(self):
        self.edit()
        text = self.repo.read('Src/A.h').decode().replace('struct Fresh_D { bool bReady; };',
                                                          'struct Fresh { bool ready; };')
        (self.repo.top / 'Src/A.h').write_bytes(text.encode())
        self.repo.write('Src/Moved.h', '''
            struct SLegacy;
            struct CMovedHere { int count; };
            ''')
        self.repo.git('add', '-A')
        code, output = self.repo.style('--staged', '--fix')
        self.assertEqual(code, 1, output)
        self.assertIn('NAME001 Src/A.h', output)                         # Fresh: new, no kind
        self.assertIn('field ready', output)
        self.assertNotIn('SLegacy', output)                              # legacy: the change only edits around it
        self.assertNotIn('field Count', output)
        self.assertIn('CMovedHere', output)                              # new nowhere else: checked
        self.assertIn('Style: laid out and staged Src/A.h', output)      # the layout is fixed all the same

    def test_moved_legacy_type(self):
        self.repo.write('Src/B.h', '''
            struct SLegacy
            {
            	int Count;
            };
            ''')
        self.repo.git('add', '-A')
        code, output = self.repo.style('--staged')
        self.assertNotIn('SLegacy', output)

    def test_suppressed(self):
        self.repo.write('Src/C.h', '''
            // NOLINTNEXTLINE(naming): the name a third-party template looks up
            struct hash_like
            {
            	int Value; // NOLINT(naming)
            };
            ''')
        self.repo.git('add', '-A')
        code, output = self.repo.style('--staged')
        self.assertEqual((code, output), (0, ''))

    def test_worktree_and_untracked(self):
        self.edit()
        self.repo.write('Src/New.cpp', '''
            void Make(int  X) { if (X) return; }
            ''')
        code, output = self.repo.style('--fix')
        self.assertEqual(code, 0, output)
        self.assertEqual(self.repo.read('Src/New.cpp'), b'void Make (int X)\r\n{\r\n\tif (X)\r\n\t{\r\n\t\treturn;\r\n'
                                                        b'\t}\r\n}\r\n')
        self.assertIn(b'\tvirtual void Stop (int Y) override;\r\n', self.repo.read('Src/A.h'))
        self.assertEqual(self.repo.git('diff', '--cached', '--name-only'), b'')   # the index untouched

    def test_base_check(self):
        self.repo.git('checkout', '-q', '-b', 'topic')
        self.edit()
        self.repo.commit_all('topic')
        main = self.repo.git('rev-parse', 'HEAD~1').decode().strip()
        code, output = self.repo.style(f'--base={main}')
        self.assertEqual(code, 1, output)
        self.assertIn('STYLE001 Src/A.h', output)
        code, output = self.repo.style(f'--base={main}', '--fix')
        self.assertEqual(code, 2)

    def test_merge_commit_is_not_checked(self):
        self.repo.git('checkout', '-q', '-b', 'topic')
        self.edit()
        self.repo.commit_all('topic')
        self.repo.git('checkout', '-q', '-')
        self.repo.write('Src/Other.h', 'int  Unrelated;\n')
        self.repo.commit_all('other')
        self.repo.git('merge', '--no-commit', '--no-ff', '-q', 'topic')
        code, output = self.repo.style('--staged')
        self.assertEqual((code, output), (0, ''))

    def test_claude_hook(self):
        self.edit()
        event = json.dumps({'tool_name': 'Edit', 'tool_input': {'file_path': str(self.repo.top / 'Src/A.h')}})
        code, output = self.repo.style('--claude-hook', stdin=event.encode())
        self.assertEqual(code, 0, output)
        context = json.loads(output)['hookSpecificOutput']['additionalContext']
        self.assertIn('Src/A.h', context)
        self.assertIn(b'\tvirtual void Stop (int Y) override;\r\n', self.repo.read('Src/A.h'))
        event = json.dumps({'tool_name': 'Write', 'tool_input': {'file_path': str(self.repo.top / 'README.md')}})
        self.assertEqual(self.repo.style('--claude-hook', stdin=event.encode()), (0, ''))


if __name__ == '__main__':
    if os.environ.get('FRT_STYLE_IN_TOOLS') != '1':
        try:
            python = Style.ensure_tools()
        except Style.StyleError as error:
            print(f'StyleTest: {error}', file=sys.stderr)
            sys.exit(2)
        sys.exit(subprocess.run([str(python), '-I', str(Path(__file__).resolve()), *sys.argv[1:]],
                                env=dict(os.environ, FRT_STYLE_IN_TOOLS='1')).returncode)
    unittest.main()
