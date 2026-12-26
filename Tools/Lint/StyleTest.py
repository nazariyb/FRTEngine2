"""Tests of Tools/Lint/Style.py: the naming rules and the layout steps over sources in memory, and the pre-commit,
working-tree, CI and Claude Code flows in throwaway git repositories (fix and continue, unstaged edits, CRLF working
files, legacy names, merge commits), once with changed lines as the rule and once with whole files.

    python -I Tools/Lint/StyleTest.py [unittest's options and names, such as Layout.test_blanks]

Without any, all classes run side by side, each in a process of its own. Runs in Style.py's tools environment (it installs
it on first use, as Style.py does).
"""
import json
import os
import re
import stat
import subprocess
import sys
import tempfile
import textwrap
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))   # -I leaves the script's directory off sys.path
sys.dont_write_bytecode = True    # no __pycache__ in the tree (verify's git status)
import Style  # noqa: E402

STYLE = Path(__file__).resolve().parent / 'Style.py'
CLANG_FORMAT = Style.ENGINE_ROOT / '.clang-format'
VARIANTS = tempfile.TemporaryDirectory(prefix='frt-style-variants-')


def variant(**settings):
    """Style.py with some of its settings (bWholeFiles, SHARE_BYTES) as given, whatever the tree's says: a copy."""
    top = Path(VARIANTS.name) / '-'.join(f'{name}-{value}' for name, value in settings.items())
    copy = top / 'Tools/Lint/Style.py'
    if not copy.is_file():
        source = STYLE.read_text(encoding='utf-8')
        for name, value in settings.items():
            source, count = re.subn(rf'(?m)^{name} = \S+', f'{name} = {value}', source)
            assert count == 1, name
        copy.parent.mkdir(parents=True)
        copy.write_text(source, encoding='utf-8')
        (top / '.clang-format').write_bytes(CLANG_FORMAT.read_bytes())
    return copy


def laid_out(source, name='Src/A.h'):
    """source as one run lays out a whole file of that name; it must be right for the next run."""
    return all_laid_out([source], name)[0]


def all_laid_out(sources, name='Src/A.h'):
    """The same of several files at once, which takes no longer than one."""
    with tempfile.TemporaryDirectory(prefix='frt-style-test-') as scratch:
        worker = Style.Worker(Style.ENGINE_ROOT, scratch)
        texts = [textwrap.dedent(source).lstrip('\n').encode() for source in sources]
        for _ in range(2):
            before = texts
            texts, unsettled = worker.settle([Style.Item(f'Src/{n}/{Path(name).name}', None, text)
                                              for n, text in enumerate(texts)])
            assert not any(unsettled), unsettled
        for first, again in zip(before, texts):
            assert first == again, again.decode()
    return [text.decode() for text in texts]


def outcome(source, name='Src/A.cpp'):
    """What a check of a whole file finds out."""
    with tempfile.TemporaryDirectory(prefix='frt-style-test-') as scratch:
        data = textwrap.dedent(source).lstrip('\n').encode()
        return Style.Worker(Style.ENGINE_ROOT, scratch).check([Style.Item(name, None, data)], True, True)[0]


def column(text, part):
    """The column part stands at in its line, tabs counted as they show."""
    start = text.index(part)
    return len(text[text.rfind('\n', 0, start) + 1:start].expandtabs(Style.TAB_WIDTH))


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
            FRT_GPU_CONST uint kBins = 256u;
            FRT_GPU_CONST uint Bins = 256u;
            ''')
        expected = {
            'kLimit': 'ok', 'Limit': 'NAME007', 'gbVerbose': 'ok', 'Counter': 'NAME007', 'IsSmall': 'ok',
            'bDefined': 'ok', 'value': 'ok', 'TValue': 'ok', 'F': 'NAME008', 'Count': 'ok', 'bConst': 'ok',
            'Flag': 'NAME008', 'InCount': 'ok', 'visible': 'NAME004', 'hWnd': 'ok', 'bOutFound': 'ok',
            'lower_case': 'NAME003', 'kMax': 'ok', 'Next': 'NAME005', 'Ready': 'NAME005', 'hWindow': 'ok',
            'bStop': 'ok', 'Free': 'ok', 'count': 'ok', 'Total': 'NAME006', 'kTable': 'ok', 'calls': 'NAME006',
            'found': 'NAME006', 'text': 'ok', 'f': 'ok', 'Y': 'ok', 'z': 'NAME004', 'BadSpace': 'NAME010',
            'FRT_GOOD': 'ok', 'BAD_MACRO': 'NAME011', 'NOMINMAX': 'ok', 'kBins': 'ok', 'Bins': 'NAME007',
        }
        for name, code in expected.items():
            self.assertEqual(found.get(name), code, name)
        self.assertNotIn('Run', found)      # an override: its base names it
        self.assertNotIn('begin', found)    # std's range-for protocol
        self.assertNotIn('decode', found)   # yaml-cpp's own

    def test_an_abstract_class_over_another(self):
        # All it adds is pure virtual, but it is no interface: its base holds state.
        found = names('''
            class Pool_A { public: virtual void Drop () = 0; int Count; };
            class Textures_A : public Pool_A { public: virtual void Bind () = 0; };
            class Reader_I { public: virtual void Read () = 0; };
            class More_A : public Reader_I { public: virtual void ReadMore () = 0; };
            ''')
        self.assertEqual((found['Textures_A'], found['More_A']), ('ok', 'NAME002'))

    def test_a_name_suggested_can_be_used(self):
        problems = Style.name_problems(Style.Parser(), textwrap.dedent('''
            #define frt_assert(X) (X)
            namespace _private { }
            void Run ()
            {
            	int Case = 1;
            	int Count = 2;
            }
            ''').encode())
        self.assertEqual({problem.name: problem.hint for problem in problems},
                         {'frt_assert': 'FRT_ASSERT', '_private': None, 'Case': None, 'Count': 'count'})


class Layout(unittest.TestCase):
    def check(self, *cases):
        """Each (source, wanted): how the source is to be laid out."""
        for (source, wanted), text in zip(cases, all_laid_out([source for source, _ in cases], 'Src/A.cpp')):
            with self.subTest(source=source):
                self.assertEqual(text, textwrap.dedent(wanted).lstrip('\n'))

    def check_edits(self, old, *edits):
        """Each (part of old, what an edit makes of it, how that is to be laid out), with changed lines as the rule: nothing
        else moves. old is laid out."""
        old = textwrap.dedent(old).lstrip('\n')
        self.assertEqual(laid_out(old, 'Src/A.cpp'), old)
        with tempfile.TemporaryDirectory(prefix='frt-style-test-') as scratch:
            found = Style.Worker(Style.ENGINE_ROOT, scratch).check(
                [Style.Item(f'Src/{n}.cpp', old.encode(), old.replace(part, new).encode())
                 for n, (part, new, _) in enumerate(edits)], True, False)
        for (part, new, wanted), outcome in zip(edits, found):
            with self.subTest(edit=new):
                self.assertIn(part, old)
                self.assertEqual((outcome.unsettled, outcome.lost), (None, None))
                self.assertEqual((outcome.text or old.replace(part, new).encode()).decode(), old.replace(part, wanted))

    def test_reads_what_the_engine_writes(self):
        for source in ('class A : public B { HRESULT STDMETHODCALLTYPE Run (_In_opt_ void* X) override; };',
                       'struct A { FString (const char* Text FRT_LIFETIMEBOUND); const char* Get () const FRT_LIFETIMEBOUND; };',
                       'struct A { FRT_FIELDS(10) int Weight = 5; };',
                       'FRT_GPU_NAMESPACE_BEGIN\nstruct A { FRT_REFLECT_BODY() };\nFRT_GPU_NAMESPACE_END\n',
                       'VULKAN_HPP_DEFAULT_DISPATCH_LOADER_DYNAMIC_STORAGE\n\nnamespace a\n{\n}\n',
                       'void F (int X)\n{\n\tfrt_assert(X > 0)\n\tUse(X);\n\tEXPECT_TRUE(X == 0)\n\t\t<< "why";\n}\n',
                       'TEST(Suite, Name)\n{\n\tEXPECT_EQ(1, 1);\n}\n',
                       'static_assert(TIsField<bool SWeapon::*>);\n#define FRT_CORE_API\nstatic void CALLBACK F (int X);\n',
                       'struct A { [[nodiscard]] friend bool operator== (A X, A Y) { return true; } uint16 Height : 15 = 3; };',
                       'bool Move (const A& From, FString* = nullptr);\nA Make (const char*, int) = delete;\n',
                       'void F () { (Object->*Method)(1); }\n'):
            self.assertFalse(Style.Parser().parse(source.encode()).root_node.has_error, source)

    def test_virtual(self):
        text = laid_out('''
            class CWatcher : public IProgress
            {
            public:
            	ULONG STDMETHODCALLTYPE AddRef() override;
            	HRESULT STDMETHODCALLTYPE PreDelete(DWORD Flags) override
            	{
            		Use(Flags);
            		return S_OK;
            	}
            	HRESULT SOME_CALLING_CONVENTION Unknown(int X) override;
            	HRESULT SOME_CALLING_CONVENTION
            	Below(int X) override
            	{
            		Use(X);
            		return S_OK;
            	}
            	STDMETHODIMP_(ULONG) Release() override;
            	~CWatcher() override;
            	[[nodiscard]] std::unique_ptr<int> Make() const noexcept override;
            #if FRT_WITH_DEV_TOOLS
            	void Under() override;
            #endif
            	virtual void Has() override;
            	void Final() final;
            };
            ''')
        for line in ('\tvirtual ULONG STDMETHODCALLTYPE AddRef () override;\n',
                     '\tvirtual HRESULT STDMETHODCALLTYPE PreDelete (DWORD Flags) override\n',
                     '\tHRESULT SOME_CALLING_CONVENTION Unknown (int X) override;\n',    # not known where they begin: left alone
                     '\tHRESULT SOME_CALLING_CONVENTION Below (int X) override\n',
                     '\tSTDMETHODIMP_(ULONG) Release () override;\n',                  # the macro is its type
                     '\tvirtual ~CWatcher () override;\n',
                     '\t[[nodiscard]] virtual std::unique_ptr<int> Make () const noexcept override;\n',
                     '\tvirtual void Under () override;\n', '\tvirtual void Has () override;\n', '\tvoid Final () final;\n'):
            self.assertIn(line, text)

    def test_two_blank_lines(self):
        text = laid_out('''
            int Counted; /* what it counts */
            /** Every `Texture/*` preset: a comment with another one's beginning in it. */
            struct SPreset { int X; };
            /**
             * A glob ("/Engine/Fonts/*.ttf" in a mount file)
             * of two lines.
             */
            class CGlob
            {
            public:
            	class CInner
            	{
            		int Y;
            	};
            	int Z;
            };
            void Free()
            {
            	struct SLocal { int X; };
            	SLocal local;
            	Use(local);
            	// An operator below a macro's call goes on with it: everything around it is still read.
            	EXPECT_TRUE(local.X == 0)
            		<< "why";
            }
            ''')
        self.assertRegex(text, r'^int Counted; */\* what it counts \*/\n\n\n/\*\* Every')
        self.assertIn('in it. */\nstruct SPreset\n{\n\tint X;\n};\n\n\n/**\n * A glob', text)
        self.assertIn(' * of two lines.\n */\nclass CGlob\n{\npublic:\n\tclass CInner\n\t{\n\t\tint Y;\n\t};\n\n\n\tint Z;\n};'
                      '\n\n\nvoid Free ()\n', text)
        self.assertNotIn('\n\n\n\tSLocal local;\n', text)     # a function's own class keeps its spacing

    def test_comments_after_code(self):
        # clang-format counts a tab as one column where it asks what a comment on its own line belongs to: unaided, it
        # moves the second line of RootLost's comment to and fro on every run, and Kept's own comment beside Other's.
        text = laid_out('''
            enum class EKind : uint8
            {
            	Overflow,     // events of the root were lost
            	RootLost,     // the root went away. Nothing more is
            	              // reported until it is back
            };
            struct SKept
            {
            	int Other; // of Other
            	// Of what follows, which is nothing.
            };
            ''')
        self.assertEqual(column(text, '// reported until'), column(text, '// the root went away'))
        self.assertEqual(column(text, '// the root went away'), column(text, '// events of the root'))
        self.assertEqual(column(text, '// Of what follows'), column(text, 'int Other'))

    def test_text_is_not_code(self):
        # The same comments in a raw string, where nothing may move.
        source = 'const char* kShader = R"(\n{\n\tfloat A; // one\n\t\t\t // two\n};\n)";\n'
        self.assertEqual(laid_out(source, 'Src/A.cpp'), source)
        # And where clang-format is switched off, nothing of Style.py's own rules either.
        source = ('int A;\n// clang-format off\nint  B; // one\n\t\t // two\nstruct C { int  X; };\n'
                  'struct D : C { void Run() override; };\nint  E;\n// clang-format on\nint F;\n')
        self.assertEqual(laid_out(source, 'Src/A.cpp'), source)
        self.assertEqual(laid_out('', 'Src/A.cpp'), '')

    def test_settles(self):
        # clang-format changes its own output here: it adds the space before the parentheses, and then, once the macro
        # or the type stands on a line of its own, takes it away. laid_out runs it again and wants the same text.
        text = laid_out('''
            struct SWeapon { FRT_WEAPON_MEMBERS(10) };
            D3D12_STATIC_SAMPLER_DESC MakeStaticSampler(UINT Register, D3D12_FILTER Filter, D3D12_TEXTURE_ADDRESS_MODE Address, UINT Anisotropy = 1u);
            ''')
        self.assertIn('struct SWeapon\n{\n\tFRT_WEAPON_MEMBERS(10)\n};\n', text)

    def test_lambda_in_several_lines(self):
        head = 'std::any_of(Batches.begin(), Batches.end(), [] (const std::unique_ptr<SBatch>& Batch)'
        body = 'return !Batch->bProcessed && Batch->ReportedCount == Batch->Statuses.size();'
        text = laid_out(f'''
            void F()
            {{
            	const auto twice = [] (int X)
            	{{
            		return 2 * X;
            	}};
            	const bool bAny = {head} {{ {body} }});
            	Run(Batches.size(), [&]
            	{{
            		return {head}
            		{{
            			{body}
            		}});
            	}}, Last);
            	RunAllOfThem(FirstArgument, SecondArgument, ThirdArgument, TheLastArgument, [&FirstCapture, &SecondCapture] (int X, int Y)
            	{{
            		Use(X, Y);
            		Use(Y, X);
            	}});
            }}
            ''')
        self.assertIn('\tconst auto twice = [] (int X) { return 2 * X; };\n', text)
        self.assertIn(f'\tconst bool bAny = {head}\n\t{{\n\t\t{body}\n\t}});\n', text)
        self.assertIn(f'\tRun(Batches.size(), [&]\n\t{{\n\t\treturn {head}\n\t\t{{\n\t\t\t{body}\n\t\t}});\n\t}}, Last);\n',
                      text)
        # Its head does not fit on the line of the call.
        self.assertIn('\tRunAllOfThem(\n\t\tFirstArgument, SecondArgument, ThirdArgument, TheLastArgument, [&FirstCapture, &SecondCapture] '
                      '(int X, int Y)\n\t{\n\t\tUse(X, Y);\n\t\tUse(Y, X);\n\t});\n', text)

    def test_lambda_in_a_braced_list(self):
        self.assertEqual(laid_out('''
            static const SCase Cases[] = {
            	{ "moved", [] (SWorld& W) { W.Add(1); W.Add([&] { return 2; }); Text = R"(
            as
            	it is)"; } },
            	{ "short", [] (SWorld& W) { W.Add(1); } }
            };
            '''), '''static const SCase Cases[] = {
\t{
\t\t"moved",
\t\t[] (SWorld& W)
\t\t{
\t\t\tW.Add(1);
\t\t\tW.Add([&] { return 2; });
\t\t\tText = R"(
as
\tit is)";
\t\t}
\t},
\t{ "short", [] (SWorld& W) { W.Add(1); } }
};
''')

    def test_blanks(self):
        self.check(('''
            class CPool
            {
            public:
            	CPool(int X);
            	T* operator->() const;
            	[[nodiscard]] float FRT_CORE_API GetTotalSeconds() const;
            	HRESULT SOME_CALLING_CONVENTION Unknown(int X);
            	FRT_DELETE_COPY_OPS(CPool);
            };
            struct SPadded { FRT_STRUCT_PADDING(1); };
            struct SWeapon { FRT_WEAPON_MEMBERS(10) int Weight = 5; };
            class TLSF { public: TLSF(); TLSF(int Size); };
            void* F() { return ::operator new(Size); }
            void Run(const float(&Mean)[4]) { const auto Any = [] (const char(&Type)[5]) { return Type[0]; }; }
            // Not of a type, a reference.
            const bool Values[] = { bFirst && Second(Argument), !bFirst&&bSecond };
            ''', '''
            class CPool
            {
            public:
            	CPool (int X);
            	T* operator-> () const;
            	[[nodiscard]] float FRT_CORE_API GetTotalSeconds () const;
            	HRESULT SOME_CALLING_CONVENTION Unknown (int X);
            	FRT_DELETE_COPY_OPS(CPool);
            };


            struct SPadded
            {
            	FRT_STRUCT_PADDING(1);
            };


            struct SWeapon
            {
            	FRT_WEAPON_MEMBERS(10) int Weight = 5;
            };


            class TLSF
            {
            public:
            	TLSF ();
            	TLSF (int Size);
            };


            void* F ()
            {
            	return ::operator new(Size);
            }

            void Run (const float (&Mean)[4])
            {
            	const auto Any = [] (const char (&Type)[5]) { return Type[0]; };
            }

            // Not of a type, a reference.
            const bool Values[] = { bFirst && Second(Argument), !bFirst && bSecond };
            '''))

    def test_a_function_declared_in_a_namespace_or_a_body(self):
        # clang-format takes many of them for objects. What could be one stays without the blank.
        self.check(('''
            extern "C" _ACRTIMP void __cdecl _wassert(wchar_t const* Message, unsigned Line);
            void Set(EMode);
            FString Read(std::string_view) = delete;
            template <typename T>
            TBox(T) -> TBox<T>;
            template <>
            CPool<int>::CPool(int Size);
            const FString kName(Other);

            void F ()
            {
            	extern LRESULT Handle(HWND Window, UINT Message);
            	CFoo foo(Bar);
            	CFoo area(Width * Height);
            	CFoo moved(std::move(Other));
            	void* memory(Pool);
            }
            ''', '''
            extern "C" _ACRTIMP void __cdecl _wassert (wchar_t const* Message, unsigned Line);
            void Set (EMode);
            FString Read (std::string_view) = delete;
            template <typename T>
            TBox (T) -> TBox<T>;
            template <>
            CPool<int>::CPool (int Size);
            const FString kName(Other);

            void F ()
            {
            	extern LRESULT Handle (HWND Window, UINT Message);
            	CFoo foo(Bar);
            	CFoo area(Width * Height);
            	CFoo moved(std::move(Other));
            	void* memory(Pool);
            }
            '''))

    def test_a_comment_may_stand_out(self):
        # What stands in front of it is laid out as if it were not there, and it goes on below in its own column.
        long = 'the same bytes the heap counts for them, summed only when the panel asks for them, and that is not often'
        self.check((f'''
            struct SAny
            {{
            	uint64 ResidentBytes = 0u; // {long}
            	bool bShort = false; // {long}
            	                     // or never
            	int Last;
            }};
            void F()
            {{
            	Desc.Pool.store(MakePool(First, Second)); // {long}
            	return; // why
            }}
            void G()
            {{
            	Copies.push_back(SCopy {{ copy.Guid, copy.Hash, std::move(copy.Bytes), std::move(sourcePathOfTheCopy), copy.Dim }}); // why
            	// Logs go to C:\\Temp\\ 
            	int A;
            }}
            #define FRT_MAX_LIGHTS 64 // keep in step with Lights.hlsl:
                                      // its array is as long
            ''', f'''
            struct SAny
            {{
            	uint64 ResidentBytes = 0u;   // {long}
            	bool bShort = false;         // {long}
            								 // or never
            	int Last;
            }};


            void F ()
            {{
            	Desc.Pool.store(MakePool(First, Second));   // {long}
            	return;                                     // why
            }}

            void G ()
            {{
            	Copies.push_back(SCopy {{ copy.Guid, copy.Hash, std::move(copy.Bytes), std::move(sourcePathOfTheCopy), copy.Dim }});   // why
            	// Logs go to C:\\Temp\\ 
            	int A;
            }}
            #define FRT_MAX_LIGHTS 64 // keep in step with Lights.hlsl:
            						  // its array is as long
            '''))

    def test_rows_stay_whatever_ends_the_list(self):
        for ending in ('3', '3,', '3 // three', '3, // three', '3,\n\t// 4', '3\n\t// 4,\n\t// 5'):
            with self.subTest(ending=ending):
                text = laid_out(f'const int A[] = {{\n\t1,\n\t2,\n\t{ending}\n}};\n')
                self.assertEqual([line.split('//')[0].strip() for line in text.splitlines()],
                                 ['const int A[] = {', '1,', '2,', '3' + ',' * ('3,' in ending)] + [''] * ending.count('\n') + ['};'])
        self.check(('''
            // Five short ones: clang-format would make columns of them.
            const SOption Options[] = {
            	{ "Run", true },
            	{ "json", false },
            	{ "ci", false },
            	{ "x", false },
            	{ "y", false },
            };
            const ImU32 Colors[] = {
            	IM_COL32(255, 0, 0, 255),
            	IM_COL32(0, 255, 0, 255)
            };
            const SDesc Desc = {
            	.Name = "a",
            #if FRT_WITH_DEV_TOOLS
            	.DebugName = "b",
            #endif
            	.Count = 1
            };
            const SVertex Vertex = {
            	.Position = {
            		1,
            		2
            	},
            	.Uv={ 1, 2 }
            };
            enum class EKind
            {
            	First, // one
            	LongName, // two
            	Last // three
            };
            ''', '''
            // Five short ones: clang-format would make columns of them.
            const SOption Options[] = {
            	{ "Run", true },
            	{ "json", false },
            	{ "ci", false },
            	{ "x", false },
            	{ "y", false },
            };
            const ImU32 Colors[] = {
            	IM_COL32(255, 0, 0, 255),
            	IM_COL32(0, 255, 0, 255)
            };
            const SDesc Desc = {
            	.Name = "a",
            #if FRT_WITH_DEV_TOOLS
            	.DebugName = "b",
            #endif
            	.Count = 1
            };
            const SVertex Vertex = {
            	.Position = {
            		1,
            		2
            	},
            	.Uv = { 1, 2 }
            };

            enum class EKind
            {
            	First,      // one
            	LongName,   // two
            	Last        // three
            };
            '''))

    def test_a_width_is_counted_in_characters(self):
        row = '\t"Перший рядок таблиці, довгий", "Другий рядок таблиці, довгий", "Третій", "Четвертий",\n'
        self.assertGreater(len(row.encode()), 120)
        text = f'const char* const Rows[] = {{\n{row}\t"a", "b", "c"\n}};\n'
        self.assertEqual(laid_out(text), text)

    def test_a_list_opened_for_its_length(self):
        # On one line below its brace where it fits. One element to a line if they are named or a table's rows, or if they
        # do not fit and one of them has parts; else they fill the lines.
        self.check(('''
            const SInput input = { .Kind = FString("Content"), .Name = FString("Document"), .Hash = ContentHash, .Size = 0u, .Is = 1u };
            const SCase c { "a size no texture has", png, MakeSettings("MaxSize", "-1"), {}, "Settings.MaxSize", "MaxSize '-1' is no size" };
            const SCase d { "a size no texture has", { 1, 2 }, MakeSettings("MaxSize", "-1"), {}, "Settings.MaxSize", "MaxSize '-1' is no size, at all" };
            const SCase Table[] = { { "the first of all the empty ones", {} }, { "the second of all the empty ones", {} }, { "a third", { 3 } } };
            const FString Names[] = { "one name that is long enough", "another name that is long enough", "a third name, long enough", "and a fourth one, too" };
            void F()
            {
            	for (const FStringView path : { FStringView("/Project/Materials/A.cookrhi"), FStringView("/Project/Materials/B.cookrhi") }) { Use(path); }
            }
            ''', '''
            const SInput input = {
            	.Kind = FString("Content"),
            	.Name = FString("Document"),
            	.Hash = ContentHash,
            	.Size = 0u,
            	.Is = 1u
            };
            const SCase c {
            	"a size no texture has", png, MakeSettings("MaxSize", "-1"), {}, "Settings.MaxSize", "MaxSize '-1' is no size"
            };
            const SCase d {
            	"a size no texture has",
            	{ 1, 2 },
            	MakeSettings("MaxSize", "-1"),
            	{},
            	"Settings.MaxSize",
            	"MaxSize '-1' is no size, at all"
            };
            const SCase Table[] = {
            	{ "the first of all the empty ones", {} },
            	{ "the second of all the empty ones", {} },
            	{ "a third", { 3 } }
            };
            const FString Names[] = {
            	"one name that is long enough", "another name that is long enough", "a third name, long enough",
            	"and a fourth one, too"
            };

            void F ()
            {
            	for (const FStringView path :
            		{ FStringView("/Project/Materials/A.cookrhi"), FStringView("/Project/Materials/B.cookrhi") })
            	{
            		Use(path);
            	}
            }
            '''))

    def test_comments_in_an_opened_list(self):
        # A comment stays behind its element and lines up with the one below; one between two elements has a line of its own.
        self.check(('''
            void F()
            {
            	const std::vector<SKey> Keys { { "MeshCount", ETagType::Int64, ETagFlags::None }, { "Count", ETagType::Int64, ETagFlags::None }, // one
            		{ "ImageCount", ETagType::Int64, ETagFlags::None }, // two
            		{ "Path", ETagType::Name, ETagFlags::None }, /* all of them */ { "Hash", ETagType::Name, ETagFlags::None } /* old */,
            		// The last of them.
            		{ "Version", ETagType::Name, ETagFlags::None } // three
            	};
            	const std::vector<FString> Names { "one name that is long enough", "another name that is long enough", // two
            		"a third name, long enough", "and a fourth one, too" };
            }
            ''', '''
            void F ()
            {
            	const std::vector<SKey> Keys {
            		{ "MeshCount", ETagType::Int64, ETagFlags::None },
            		{ "Count", ETagType::Int64, ETagFlags::None },        // one
            		{ "ImageCount", ETagType::Int64, ETagFlags::None },   // two
            		{ "Path", ETagType::Name, ETagFlags::None },
            		/* all of them */
            		{ "Hash", ETagType::Name, ETagFlags::None } /* old */,
            		// The last of them.
            		{ "Version", ETagType::Name, ETagFlags::None }   // three
            	};
            	const std::vector<FString> Names {
            		"one name that is long enough", "another name that is long enough",   // two
            		"a third name, long enough", "and a fourth one, too"
            	};
            }
            '''))

    def test_the_last_argument_where_a_comment_needs_room(self):
        # The code fits, the two characters of the comment behind it do not: an argument that clang-format moves down for them
        # goes up again, in a list that it puts further in for a while too.
        self.check(('''
            void F()
            {
            	for (const FString& Line : {
            		FString::Format("  TestRelic:%s -> {:016x} (by a former name, {:016x})\\n", Relic.Value, HashCookedText("Old_Name")),
            		FString::Format("  {:016x} UI", Relic.Value) })
            	{
            		Check(Line);
            	}
            }
            ''' % ('x' * 8), '''
            void F ()
            {
            	for (const FString& Line : {
            		FString::Format(
            			"  TestRelic:%s -> {:016x} (by a former name, {:016x})\\n", Relic.Value, HashCookedText("Old_Name")),
            		FString::Format("  {:016x} UI", Relic.Value)
            	})
            	{
            		Check(Line);
            	}
            }
            ''' % ('x' * 8)))
        # But only in a statement that a change touches.
        old = ('void F ()\n{\n\tRun(1);\n\tCall(\n\t\t"a text that is quite long, so that all of them fit on this one line without the comment",\n'
               '\t\tSecond, TheLast);   // why\n}\n')
        self.assertIn('without the comment", Second, TheLast);   // why\n', laid_out(old, 'Src/A.cpp'))
        with tempfile.TemporaryDirectory(prefix='frt-style-test-') as scratch:
            new = old.replace('Run(1)', 'Run( 2 )')
            [found] = Style.Worker(Style.ENGINE_ROOT, scratch).check([Style.Item('Src/A.cpp', old.encode(), new.encode())], True, False)
        self.assertEqual(found.text.decode(), old.replace('Run(1)', 'Run(2)'))

    def test_lambdas_within_calls(self):
        # The head stands behind whatever holds it, the rest of the calls behind the closing brace.
        self.check(('''
            void F()
            {
            	Service->PumpUntil([&] { return (translated = Service->EnsureTranslate(ship.Id64, EBuildPriority::Visible)) != EEnsureResult::Building; }, 30.0);
            	scheduler.Request(MakeStep("A", [&] (CBuildStepContext& Context) { ++Count; return Row.bDead; }), EBuildPriority::Visible, nullptr);
            	Rows.erase(std::remove_if(Rows.begin(), Rows.end(), [&] (const SRow& Row) { ++Count; return Row.bDead; }), Rows.end());
            	std::sort(Rows.begin(), Rows.end(), [] (const SRow& A, const SRow& B)
            	{
            		return A.Rank != B.Rank ? A.Rank < B.Rank : A.Name != B.Name ? A.Name < B.Name : A.Path < B.Path;
            	});
            	Submit({ .Name = "scan", .Run = [this] () { Open(Path); bOpen = true; } });
            }
            CFoo::CFoo(CRegistry& InRegistry) : Registry(InRegistry), Callback([this] (const SEvent& Event) { Handle(Event); bDirty = true; }), Count(0u)
            {
            	Registry.Add(this);
            }
            ''', '''
            void F ()
            {
            	Service->PumpUntil([&]
            	{
            		return (translated = Service->EnsureTranslate(ship.Id64, EBuildPriority::Visible)) != EEnsureResult::Building;
            	}, 30.0);
            	scheduler.Request(MakeStep("A", [&] (CBuildStepContext& Context)
            	{
            		++Count;
            		return Row.bDead;
            	}), EBuildPriority::Visible, nullptr);
            	Rows.erase(std::remove_if(Rows.begin(), Rows.end(), [&] (const SRow& Row)
            	{
            		++Count;
            		return Row.bDead;
            	}), Rows.end());
            	std::sort(Rows.begin(), Rows.end(), [] (const SRow& A, const SRow& B)
            	{
            		return A.Rank != B.Rank ? A.Rank < B.Rank : A.Name != B.Name ? A.Name < B.Name : A.Path < B.Path;
            	});
            	Submit({
            		.Name = "scan",
            		.Run = [this] ()
            		{
            			Open(Path);
            			bOpen = true;
            		}
            	});
            }

            CFoo::CFoo (CRegistry& InRegistry)
            	: Registry(InRegistry)
            	, Callback([this] (const SEvent& Event)
            	{
            		Handle(Event);
            		bDirty = true;
            	})
            	, Count(0u)
            {
            	Registry.Add(this);
            }
            '''))

    def test_a_last_parameter_behind_an_annotation(self):
        # The parser does not see the `_In_`.
        for source in ('_In_ LPWSTR,\n\t_In_ int)', '_In_ LPWSTR, _In_\n\tint)'):
            self.assertEqual(laid_out(f'int APIENTRY wWinMain (_In_ HINSTANCE, _In_opt_ HINSTANCE, {source}\n{{\n\tRun();\n}}\n'),
                             'int APIENTRY wWinMain (_In_ HINSTANCE, _In_opt_ HINSTANCE, _In_ LPWSTR, _In_ int)\n{\n\tRun();\n}\n')

    def test_parameters_that_do_not_fit(self):
        # One to a line, those of a lambda too; its body's braces then have lines of their own.
        self.check(('''
            void CRulesEngine::AppendMountRootDiagnostics(FStringView FolderMountPath, std::vector<SDiagnostic>& OutDiagnostics, int32 Count) const { Run(); }
            void F()
            {
            	const auto describe = [&Context, &Report] (const SAssetRecord& TheRecord, FStringView TheProblem, std::vector<SDiagnostic>& OutDiagnostics) { Run(); };
            }
            ''', '''
            void CRulesEngine::AppendMountRootDiagnostics (
            	FStringView FolderMountPath,
            	std::vector<SDiagnostic>& OutDiagnostics,
            	int32 Count) const
            {
            	Run();
            }

            void F ()
            {
            	const auto describe = [&Context, &Report] (
            		const SAssetRecord& TheRecord,
            		FStringView TheProblem,
            		std::vector<SDiagnostic>& OutDiagnostics)
            	{
            		Run();
            	};
            }
            '''))

    def test_what_goes_on_behind_a_bracket(self):
        # A member, a comparison and an operand stand behind what comes before them where they fit, and a value behind its
        # `=` or `return`. Literals side by side stay side by side.
        self.check(('''
            bool F()
            {
            	const FString text = FString::Format("the first line of a text that says {} and goes on for quite a while until the second", Name, Other).View();
            	const FString Message = FString::Format("  deleted {} corrupt manifest(s), and what goes on for a while, " "{} corrupt record(s)", A, B);
            	Golden += "01074275696c646572" "084d6174657269616c";
            	const bool bAny = std::ranges::find_if(Items, [&] (const SItem& Item) { ++Count; return Item.bAny; }).base() != Items.end();
            	return DeviceIoControl(Handle.Get(), FSCTL_GET_COMPRESSION, nullptr, 0u, &Compression, sizeof(Compression), &Returned, nullptr) != 0;
            }
            class CWriteGate final : public platform::IIoBackend, private platform::IIoCompletionSink { int A; };
            ''', '''
            bool F ()
            {
            	const FString text = FString::Format(
            		"the first line of a text that says {} and goes on for quite a while until the second", Name, Other).View();
            	const FString Message = FString::Format(
            		"  deleted {} corrupt manifest(s), and what goes on for a while, " "{} corrupt record(s)", A, B);
            	Golden += "01074275696c646572" "084d6174657269616c";
            	const bool bAny = std::ranges::find_if(Items, [&] (const SItem& Item)
            	{
            		++Count;
            		return Item.bAny;
            	}).base() != Items.end();
            	return DeviceIoControl(
            		Handle.Get(), FSCTL_GET_COMPRESSION, nullptr, 0u, &Compression, sizeof(Compression), &Returned, nullptr) != 0;
            }


            class CWriteGate final : public platform::IIoBackend, private platform::IIoCompletionSink
            {
            	int A;
            };
            '''))

    def test_what_goes_up_behind_a_call(self):
        # What follows the last bracket of a call goes up behind it, and so does what stands before it.
        self.check(('''
            void F ()
            {
            	EXPECT_TRUE(Service.PumpUntil([&Pool, &Labels] { Pool->PumpCompletions(); return Labels->IsIdle(); },
            		30.0)) << "the hook did not tell of the export";
            	EXPECT_EQ(Labels->GetCountersOfThisModule().Asked, CDerivedDataCache::ComputeKey(MakeStaticKey(1u),
            		2u)) << "once per stat";
            	Check(FString::Format("FindRowByIdUs{}", At).CStr(), TimeLookups(static_cast<uint32>(Rows.size()), [&] (
            		uint32 I) { return View->FindRow(Rows[I].Table, Rows[I].RowId).has_value(); }) / 1000.0, Row, "us");
            	const uint64 NowMs = static_cast<uint64>(std::chrono::duration_cast<std::chrono::milliseconds>(
            		std::chrono::steady_clock::now().time_since_epoch()).count()) + 1u;
            	EXPECT_EQ(Tree.Writer->Run(MakeOp({ PathStep(EAssetOpStep::Move, "/Project/x.png", "/Project/X.png"),
            		PathStep(EAssetOpStep::Move, "/Project/x.png.meta", "/Project/X.png.meta") })).Error,
            		EVcsError::None);
            	Record.Edges = { MakePathEdge("/Project/hero.BIN",
            		EDepFlags::Build | EDepFlags::Path | EDepFlags::Declared, "buffers.0.uri") };
            }
            ''', '''
            void F ()
            {
            	EXPECT_TRUE(Service.PumpUntil([&Pool, &Labels]
            	{
            		Pool->PumpCompletions();
            		return Labels->IsIdle();
            	}, 30.0)) << "the hook did not tell of the export";
            	EXPECT_EQ(Labels->GetCountersOfThisModule().Asked, CDerivedDataCache::ComputeKey(MakeStaticKey(1u), 2u))
            		<< "once per stat";
            	Check(
            		FString::Format("FindRowByIdUs{}", At).CStr(),
            		TimeLookups(
            			static_cast<uint32>(Rows.size()),
            			[&] (uint32 I) { return View->FindRow(Rows[I].Table, Rows[I].RowId).has_value(); }) / 1000.0,
            		Row, "us");
            	const uint64 NowMs = static_cast<uint64>(std::chrono::duration_cast<std::chrono::milliseconds>(
            		std::chrono::steady_clock::now().time_since_epoch()).count()) + 1u;
            	EXPECT_EQ(
            		Tree.Writer->Run(MakeOp({
            			PathStep(EAssetOpStep::Move, "/Project/x.png", "/Project/X.png"),
            			PathStep(EAssetOpStep::Move, "/Project/x.png.meta", "/Project/X.png.meta")
            		})).Error,
            		EVcsError::None);
            	Record.Edges = {
            		MakePathEdge("/Project/hero.BIN", EDepFlags::Build | EDepFlags::Path | EDepFlags::Declared, "buffers.0.uri")
            	};
            }
            '''))

    def test_arguments_filled_again(self):
        # clang-format fills their lines from further right than they stand in the end. One bracket on a line is no
        # reason for a second tab, whatever follows it.
        self.check(('''
            bool F ()
            {
            	Tree.Write("Weapons/Rifle.frt", FString::Format(
            		"$type: DocTest.Weapon\\nDisplayName: Rifle\\nDamage: 31\\nAmmo: {{ $asset: {}, row: Rifle556 }}\\n",
            		Ammo).View());
            	return bFound ? FString::Format(
            		"`{}` of `{}` is EditorOnly, so a package does not have it: narrow the query with `OfType`", Key,
            		Type) : FString::Format("`{}`", Key);
            }
            ''', '''
            bool F ()
            {
            	Tree.Write(
            		"Weapons/Rifle.frt",
            		FString::Format(
            			"$type: DocTest.Weapon\\nDisplayName: Rifle\\nDamage: 31\\nAmmo: {{ $asset: {}, row: Rifle556 }}\\n", Ammo)
            			.View());
            	return bFound
            		? FString::Format(
            			"`{}` of `{}` is EditorOnly, so a package does not have it: narrow the query with `OfType`", Key, Type)
            		: FString::Format("`{}`", Key);
            }
            '''))

    def test_a_condition_begins_beside_its_parenthesis(self):
        # Also behind `else if (`, where clang-format puts one that then fits below it.
        self.check(('''
            void F ()
            {
            	if (A)
            	{
            		Run();
            	}
            	else if (Outcome.Outcome == EBuildOutcome::Succeeded && Outcome.bSucceeded &&
            		Revision > Transient.PublishedRevisionOf())
            	{
            		Run();
            	}
            	else if (std::find(After->Variants.begin(), After->Variants.end(),
            		Use.SpaceOfThisVariant()) == After->Variants.end())
            	{
            		Run();
            	}
            }
            ''', '''
            void F ()
            {
            	if (A)
            	{
            		Run();
            	}
            	else if (Outcome.Outcome == EBuildOutcome::Succeeded && Outcome.bSucceeded
            		&& Revision > Transient.PublishedRevisionOf())
            	{
            		Run();
            	}
            	else if (std::find(After->Variants.begin(), After->Variants.end(), Use.SpaceOfThisVariant())
            		== After->Variants.end())
            	{
            		Run();
            	}
            }
            '''))

    def test_pointers_to_functions(self):
        # Nothing breaks within the name or before the value, and the parameters stand as a function's.
        self.check(('''
            struct SContext
            {
            	bool (*FindRow)(void* Context, SAssetId64 Table, FStringView Key, uint64 RowId,
            		uint64* OutRowId) = nullptr;
            	void (*ReportFn)(void* Context, ESeverity Severity, SAssetId64 Subject, FStringView FieldPath,
            		FStringView Message) = nullptr;
            	bool (*GetTag)(void* Context, SAssetId64 Asset, uint64 RowId, FStringView Key,
            		SComputedValue* OutTheValue) = nullptr;
            	void (*// why
            		Release)(void* Context) = nullptr;
            };
            void F ()
            {
            	void (*reportEverything)(void* Context, ESeverity Severity, SAssetId64 Subject, FStringView FieldPath, FStringView Message) = nullptr;
            }
            static_assert(std::is_same_v<decltype(&IAssetImporter::Translate), EBuildResult (IAssetImporter::*)(
            	IBuildContext& Context, const SResolvedSettings& Settings, SBuildOutputs& Outputs) const>);
            uint64 (*const HashPath)(FStringView) = Options.PathHashForTest != nullptr ?
            	Options.PathHashForTest : &cooked_registry::HashCookedText;
            ''', '''
            struct SContext
            {
            	bool (*FindRow)(void* Context, SAssetId64 Table, FStringView Key, uint64 RowId, uint64* OutRowId) = nullptr;
            	void (*ReportFn)(
            		void* Context,
            		ESeverity Severity,
            		SAssetId64 Subject,
            		FStringView FieldPath,
            		FStringView Message) = nullptr;
            	bool (*GetTag)(
            		void* Context,
            		SAssetId64 Asset,
            		uint64 RowId,
            		FStringView Key,
            		SComputedValue* OutTheValue) = nullptr;
            	void (*   // why
            		Release)(void* Context) = nullptr;
            };


            void F ()
            {
            	void (*reportEverything)(
            		void* Context,
            		ESeverity Severity,
            		SAssetId64 Subject,
            		FStringView FieldPath,
            		FStringView Message) = nullptr;
            }
            static_assert(std::is_same_v<
            	decltype(&IAssetImporter::Translate),
            	EBuildResult (IAssetImporter::*)(
            		IBuildContext& Context,
            		const SResolvedSettings& Settings,
            		SBuildOutputs& Outputs) const>);
            uint64 (*const HashPath)(FStringView) = Options.PathHashForTest != nullptr
            	? Options.PathHashForTest
            	: &cooked_registry::HashCookedText;
            '''))

    def test_a_lambda_in_the_head_of_a_statement(self):
        # Its body is not taken for the statement's.
        self.check(('''
            void F ()
            {
            	if (Path.has_value() && ReadFileChunksStable(*Path, [&Bytes] (std::span<const uint8> Chunk) {
            		Bytes += FStringView(Chunk); Count += Chunk.size(); }) == EStableRead::Stable)
            	{
            		Parse(Bytes);
            	}
            	for (const FString& Name : CollectNames([&] (const FString& Name) { Seen.push_back(Name);
            		return Name != Other; }))
            	{
            		Use(Name);
            	}
            	while (!Pump([&] { Pool->PumpCompletions(); return Service.IsIdle(); }))
            	{
            		Wait();
            	}
            	Pump([&] { Pool->PumpCompletions(); return Service.IsIdle(); });
            }
            ''', '''
            void F ()
            {
            	if (Path.has_value() && ReadFileChunksStable(*Path, [&Bytes] (std::span<const uint8> Chunk)
            		{
            			Bytes += FStringView(Chunk);
            			Count += Chunk.size();
            		}) == EStableRead::Stable)
            	{
            		Parse(Bytes);
            	}
            	for (const FString& Name : CollectNames([&] (const FString& Name)
            		{
            			Seen.push_back(Name);
            			return Name != Other;
            		}))
            	{
            		Use(Name);
            	}
            	while (!Pump([&]
            		{
            			Pool->PumpCompletions();
            			return Service.IsIdle();
            		}))
            	{
            		Wait();
            	}
            	Pump([&]
            	{
            		Pool->PumpCompletions();
            		return Service.IsIdle();
            	});
            }
            '''))

    def test_operands_one_to_a_line(self):
        # Three or more of one operator keep their lines, and the operator leads each.
        self.check(('''
            bool F()
            {
            	const bool bBoth = A.First == B.First
            		&& A.Second == B.Second;
            	const float Sum = A.X * B.X
            	    + A.Y * B.Y
            	    + A.Z * B.Z;
            	return A.First == B.First ||
            	       A.Second == B.Second || // so
            	       A.Third == B.Third;
            }
            ''', '''
            bool F ()
            {
            	const bool bBoth = A.First == B.First && A.Second == B.Second;
            	const float Sum = A.X * B.X
            		+ A.Y * B.Y
            		+ A.Z * B.Z;
            	return A.First == B.First
            		|| A.Second == B.Second ||   // so
            		A.Third == B.Third;
            }
            '''))

    def test_literals_below_one_another(self):
        self.check(('''
            void F()
            {
            	Report(bRenamed ? FString::Format("{} of them were "
            		"renamed", Count) : FString());
            	Log << "what stands behind the sign, "
            		"and what goes on below";
            	Run("one "
            		"two", [&] (int X) { Use(X); Stop(); });
            }
            ''', '''
            void F ()
            {
            	Report(
            		bRenamed
            			? FString::Format(
            				"{} of them were "
            				"renamed",
            				Count)
            			: FString());
            	Log << "what stands behind the sign, "
            		"and what goes on below";
            	Run("one "
            		"two", [&] (int X)
            	{
            		Use(X);
            		Stop();
            	});
            }
            '''))

    def test_members_of_one_statement(self):
        # On one line below the line of its template or its attribute too. One of several lines has a blank line on either
        # side, as an enum has; those of one line may stand together.
        self.check(('''
            class CPool
            {
            public:
            	template <typename T>
            	T* Get() { return static_cast<T*>(Find()); } // or null
            	[[nodiscard]]
            	int Count() const { return Number; }
            	int First() const { return 1; }
            	int Second() const { return 2; }
            	void Reset(FStringView Why, const SPoolSettings& Settings, std::vector<SPoolEntry>& OutEntries) { Entries.clear(); }
            	int Third;
            	// What it drops.
            	void Drop() { Entries.clear(); Third = 0; }
            	enum class EKind { First, Second, TheThirdOfThem, TheFourthOfThem, TheFifthOfThem, TheSixthOfThem, TheSeventhOfThem };
            	EKind Kind;
            };
            extern "C" int Free() { return 0; }
            extern "C" int Another();
            static_assert(sizeof(CPool) == 8);
            ''', '''
            class CPool
            {
            public:
            	template <typename T>
            	T* Get () { return static_cast<T*>(Find()); }   // or null

            	[[nodiscard]]
            	int Count () const { return Number; }

            	int First () const { return 1; }
            	int Second () const { return 2; }

            	void Reset (FStringView Why, const SPoolSettings& Settings, std::vector<SPoolEntry>& OutEntries)
            	{
            		Entries.clear();
            	}

            	int Third;

            	// What it drops.
            	void Drop ()
            	{
            		Entries.clear();
            		Third = 0;
            	}

            	enum class EKind
            	{
            		First,
            		Second,
            		TheThirdOfThem,
            		TheFourthOfThem,
            		TheFifthOfThem,
            		TheSixthOfThem,
            		TheSeventhOfThem
            	};

            	EKind Kind;
            };


            extern "C" int Free ()
            {
            	return 0;
            }

            extern "C" int Another ();
            static_assert(sizeof(CPool) == 8);
            '''))

    def test_requirements(self):
        self.check(('''
            template <typename T>
            concept CShort = requires (T X) { X.Run(); };
            template <typename T>
            concept CReader = std::is_class_v<T> && requires (const T& Reader, FString* OutError) {
            	{ Reader.Read(OutError) } -> std::same_as<bool>;
            	{ Reader.Name() };
            	typename T::Type;
            };
            ''', '''
            template <typename T>
            concept CShort = requires (T X) { X.Run(); };
            template <typename T>
            concept CReader = std::is_class_v<T> && requires (const T& Reader, FString* OutError)
            {
            	{ Reader.Read(OutError) } -> std::same_as<bool>;
            	{ Reader.Name() };
            	typename T::Type;
            };
            '''))

    def test_arguments_of_a_macro(self):
        # At namespace scope: on one line below its parenthesis where they fit, else one to a line; so always where one is a
        # macro's call or a literal.
        self.check(('''
            FRT_REFLECT_STRUCT(frt::test::datatypes::SWeapon, meta::DataAsset, meta::Version(3), meta::Upgrade(1, &frt::UpgradeWeapon))
            FRT_REFLECT_END()
            FRT_REFLECT_STRUCT(frt::test::datatypes::SWeapon, meta::DataAsset, meta::Version(3), meta::Upgrade(1, &frt::UpgradeWeapon), meta::Upgrade(2, &F))
            FRT_REFLECT_END()
            FRT_DECLARE_ENUM_REFLECTION(EMetaState, FRT_ENUM_ENTRY(EMetaState, Ok), FRT_ENUM_ENTRY(EMetaState, Broken), FRT_ENUM_ENTRY(EMetaState, Newer));
            ''', '''
            FRT_REFLECT_STRUCT(
            	frt::test::datatypes::SWeapon, meta::DataAsset, meta::Version(3), meta::Upgrade(1, &frt::UpgradeWeapon))
            FRT_REFLECT_END()
            FRT_REFLECT_STRUCT(
            	frt::test::datatypes::SWeapon,
            	meta::DataAsset,
            	meta::Version(3),
            	meta::Upgrade(1, &frt::UpgradeWeapon),
            	meta::Upgrade(2, &F))
            FRT_REFLECT_END()
            FRT_DECLARE_ENUM_REFLECTION(
            	EMetaState,
            	FRT_ENUM_ENTRY(EMetaState, Ok),
            	FRT_ENUM_ENTRY(EMetaState, Broken),
            	FRT_ENUM_ENTRY(EMetaState, Newer));
            '''))

    def test_a_block_is_no_list(self):
        # The parser takes the one behind an `else` that an #if holds for a braced list, and the body of such a class.
        self.check(('''
            void F()
            {
            	if (A) { Stop(); }
            #if FRT_X
            	else
            	{
            		if (B) Run(1);
            		Run(2);
            	}
            #endif
            }
            ''', '''
            void F ()
            {
            	if (A)
            	{
            		Stop();
            	}
            #if FRT_X
            	else
            	{
            		if (B)
            		{
            			Run(1);
            		}
            		Run(2);
            	}
            #endif
            }
            '''), ('''
            class FRT_API(Core) CThing final : public CBase { public: CThing(int A); private: int A; };
            ''', '''
            class FRT_API(Core) CThing final : public CBase
            {
            public:
            	CThing (int A);

            private:
            	int A;
            };
            '''))

    def test_the_file_a_directive_names(self):
        # The blanks in it count: clang-format puts some where a macro makes the name.
        source = '#include TEXT_OF(Dir/A-B.h)   // why\n#include <Dir/A.h>\n#embed <Data/Table.bin>\nint A;\n'
        self.assertEqual(laid_out(source.replace('int A', 'int  A').replace('#include', '#  include  ')), source)
        self.assertIsNone(Style.lost(source.encode(), source.replace('#include', '# include').encode()))
        self.assertEqual(Style.lost(source.encode(), source.replace('Dir/A-B', 'Dir / A-B').encode()), 1)
        self.assertEqual(Style.lost(source.encode(), source.replace('Data/', 'Data / ').encode()), 3)
        # A byte order mark does not hide that the first line is a directive.
        self.assertEqual(Style.lost('\ufeff#define A (B)\nint C;\n'.encode(), '\ufeff#define A (B) int C;\n'.encode()), 1)

    def test_conditional_expressions_in_others(self):
        self.check(('''
            void F()
            {
            	why = found != report.Problems.end() ? (found->Code != 0u ? FString::Format("{}: {}", FormatDiagnosticCode(found->Code), found->Message) : found->Message) : FString();
            	const char* text = Row.Origin == SEntryOrigin::Kept ? "kept by the panel that shows it" : Row.Origin == SEntryOrigin::Dropped ? "dropped by the one that held it" : "neither of them";
            	Json = bLarge ? CJsonObject().AddString("kind", "redirects").AddString("mount", Mount).AddString("path", File).AddString("to", Target) : CJsonObject();
            	const auto Values = bLarge ? std::vector<int> {
            		1,
            		2
            	} : std::vector<int> {};
            }
            ''', '''
            void F ()
            {
            	why = found != report.Problems.end()
            		? (found->Code != 0u
            			? FString::Format("{}: {}", FormatDiagnosticCode(found->Code), found->Message)
            			: found->Message)
            		: FString();
            	const char* text = Row.Origin == SEntryOrigin::Kept ? "kept by the panel that shows it"
            		: Row.Origin == SEntryOrigin::Dropped ? "dropped by the one that held it"
            		: "neither of them";
            	Json = bLarge
            		? CJsonObject()
            			.AddString("kind", "redirects")
            			.AddString("mount", Mount)
            			.AddString("path", File)
            			.AddString("to", Target)
            		: CJsonObject();
            	const auto Values = bLarge
            		? std::vector<int> {
            			1,
            			2
            		}
            		: std::vector<int> {};
            }
            '''))

    def test_a_conditional_expression_that_fits_on_one_line(self):
        # In a statement of several lines clang-format breaks a chain of them, and at times one alone, and gives each argument
        # beside it a line.
        self.check(('''
            void F ()
            {
            	EXPECT_EQ(one.Deferred[update], update <= published ? 0u : update == published + 1u ? 1u : 2u) << "Update " << update << " at one byte of the budget";
            	if (Enabled) { if (ImGui::Button(FailedTask == ETask::Migrate ? "Close, Build and Migrate in a Console" : "Close and Build in a Console")) { Run(); } }
            	Report(First, bA ? 1 : bB ? 2 : 3, "a text that is long enough to break the line of this call at its hundred", 12345);
            	Report(NameOfTheFirstArgumentOfThisCall, bA ? 1 : bB ? 2 : 3, NameOfTheSecondArgumentOfThisCall(Other), TheThirdOfThem);
            	Report(NameOfTheFirstArgumentOfThisCall, Inner(bA ? 1 : bB ? 2 : 3, NameOfTheSecondArgumentOfThisCall), TheThirdOfThem, 4);
            	Copy.Kind = Index == 0u ? EIoChunkKind::Header : Asset.Data.AssetType == EAssetTypeIndex::Raw ? EIoChunkKind::Raw : EIoChunkKind::Bulk;
            }
            ''', '''
            void F ()
            {
            	EXPECT_EQ(one.Deferred[update], update <= published ? 0u : update == published + 1u ? 1u : 2u)
            		<< "Update " << update << " at one byte of the budget";
            	if (Enabled)
            	{
            		if (ImGui::Button(
            			FailedTask == ETask::Migrate ? "Close, Build and Migrate in a Console" : "Close and Build in a Console"))
            		{
            			Run();
            		}
            	}
            	Report(
            		First, bA ? 1 : bB ? 2 : 3, "a text that is long enough to break the line of this call at its hundred", 12345);
            	Report(
            		NameOfTheFirstArgumentOfThisCall, bA ? 1 : bB ? 2 : 3, NameOfTheSecondArgumentOfThisCall(Other),
            		TheThirdOfThem);
            	Report(
            		NameOfTheFirstArgumentOfThisCall, Inner(bA ? 1 : bB ? 2 : 3, NameOfTheSecondArgumentOfThisCall), TheThirdOfThem,
            		4);
            	Copy.Kind = Index == 0u ? EIoChunkKind::Header
            		: Asset.Data.AssetType == EAssetTypeIndex::Raw ? EIoChunkKind::Raw
            		: EIoChunkKind::Bulk;
            }
            '''))

    def test_the_head_of_a_lambda_below_its_sign(self):
        # Where it does not fit behind the `=`; with a return type clang-format goes on within the captures instead.
        self.check(('''
            void F ()
            {
            	request.DetectProviders = [&Stage, &rollProviders, &mounts] () -> std::span<const std::pair<assets::MountId, assets::IVcsProvider*>> { Roll(); return rollProviders; };
            	const std::function<bool()> run = [&Stage, &rollProviders, &mountsOfTheProject, &aThirdThing, &aFourthThing] () -> bool { return true; };
            	step.Run = [&Stage, &rollProviders, &mountsOfTheProject, &aThirdThing, &aFourthThing, &aFifthThing, &aSixthOfThem] () -> bool { Roll(); return true; };
            }
            ''', '''
            void F ()
            {
            	request.DetectProviders =
            		[&Stage, &rollProviders, &mounts] () -> std::span<const std::pair<assets::MountId, assets::IVcsProvider*>>
            	{
            		Roll();
            		return rollProviders;
            	};
            	const std::function<bool()> run =
            		[&Stage, &rollProviders, &mountsOfTheProject, &aThirdThing, &aFourthThing] () -> bool
            	{
            		return true;
            	};
            	step.Run = [&Stage, &rollProviders, &mountsOfTheProject, &aThirdThing, &aFourthThing, &aFifthThing,
            		&aSixthOfThem] () -> bool
            	{
            		Roll();
            		return true;
            	};
            }
            '''))

    def test_condition(self):
        condition = 'Node->State == EBuildStepState::Running && Node->Run != nullptr && Priority < Node->Run->WorkPriority'
        text = laid_out(f'void F() {{ if (bFirst) {{ Use(1); }} else if ({condition} && Order == 0) {{ Use(2); }} }}')
        self.assertIn(f'\telse if ({condition}\n\t\t&& Order == 0)\n\t{{\n', text)

    def test_a_condition_behind_a_declaration(self):
        # Below the `;` where it takes several lines, too: clang-format leaves the first operand beside it.
        self.check(('''
            void F ()
            {
            	if (const std::optional<FString> value = platform::FindCommandLineValue(CommandLine, "Project"); value && !value->IsEmpty() && !value->StartsWith('-') && project::HasProjectFileExtension(value->ToPath()) && bAllowNamed)
            	{
            		Run();
            	}
            	else if (const STypeLayout* layout = GetLayout(data.Type); layout != nullptr && std::any_of(layout->ComputedKeys.begin(), layout->ComputedKeys.end(), [&] (const FString& Key) { return EqualKey(Key.View(), column.Key.View()); }))
            	{
            		Run();
            	}
            	if (const std::optional<FString> value = platform::FindCommandLineValue(CommandLine, "Project"); value && Ok)
            	{
            		Run();
            	}
            }
            ''', '''
            void F ()
            {
            	if (const std::optional<FString> value = platform::FindCommandLineValue(CommandLine, "Project");
            		value && !value->IsEmpty() && !value->StartsWith('-') && project::HasProjectFileExtension(value->ToPath())
            		&& bAllowNamed)
            	{
            		Run();
            	}
            	else if (const STypeLayout* layout = GetLayout(data.Type);
            		layout != nullptr
            		&& std::any_of(layout->ComputedKeys.begin(), layout->ComputedKeys.end(),
            			[&] (const FString& Key) { return EqualKey(Key.View(), column.Key.View()); }))
            	{
            		Run();
            	}
            	if (const std::optional<FString> value = platform::FindCommandLineValue(CommandLine, "Project"); value && Ok)
            	{
            		Run();
            	}
            }
            '''))

    def test_a_conditional_sign_at_the_end_of_its_line(self):
        # What it brings goes along, though it takes several lines.
        self.assertEqual(laid_out('''
            void F ()
            {
            	Section.Centroid = Area > 0.0 ?
            		SVector {
            			1.0f,
            			2.0f,
            		} :
            		SVector {};
            }
            '''), '''void F ()
{
	Section.Centroid = Area > 0.0
		? SVector {
			1.0f,
			2.0f,
		}
		: SVector {};
}
''')

    def test_a_changed_comment_above_a_held_line(self):
        # clang-format puts it in one column with what holds that line's end, though no change touches the line.
        old = '''void F ()
{
	Released.store(true);   // the request
	ASSERT_TRUE(Service.PumpUntil(First, Second, Third, 10.0))
		<< "the request was "
			"recorded";
}
'''
        with tempfile.TemporaryDirectory(prefix='frt-style-test-') as scratch:
            worker = Style.Worker(Style.ENGINE_ROOT, scratch)
            new = old.replace('// the request', '// the requests').encode()
            self.assertEqual(worker.settle([Style.Item('Src/A.cpp', old.encode(), new)]), ([new], [None]))

    def test_a_comment_below_a_last_element_of_several_lines(self):
        # Without a comma behind that one, a name in the comment's place would go on with it.
        source = '''void F ()
{
	return {
		First, Second,
		Implementation->CookRulesOfTheProject->GetResolvedCount() + Implementation->GetCountWithoutThem()
			+ Implementation->GetLast()
		// The rest is zero.
	};
}
'''
        self.assertEqual(laid_out(source), source)

    def test_comments_behind_access_specifiers(self):
        # clang-format alone moves them on every run, or breaks before the colon, where only comments follow.
        source = '''class CFoo
{
public:   // for the tools
	// void Stop ();
protected:   // what they need
	// is here
#if FRT_X
	int B;
#endif
	const char* const Name = "private: // no";

private:   // for later
	// Nothing yet.
};
'''
        self.assertEqual(laid_out(source), source)
        self.assertEqual(laid_out(source.replace('public:', 'public\n:')), source)
        self.assertEqual(laid_out(source.replace(':   //', ' : //').replace('int B', 'int  B')), source)
        # A line no change touches keeps its blanks.
        old = source.replace(':   // for', ': // for').encode()
        with tempfile.TemporaryDirectory(prefix='frt-style-test-') as scratch:
            worker = Style.Worker(Style.ENGINE_ROOT, scratch)
            texts, _ = worker.settle([Style.Item('Src/A.h', old, old.replace(b'int B', b'int  C')),
                                      Style.Item('Src/B.h', old, old.replace(b'// for later', b'// for now'))])
        self.assertEqual(texts, [old.replace(b'int B', b'int C'), old.replace(b' // for later', b'   // for now')])

    def test_a_literal_behind_the_call_of_a_macro(self):
        # The parser cannot read the two as one, and no more takes the call for a statement if the literal has a prefix.
        rows = [f'const SRow kRows[] = {{\n\t{{ FRT_TEXT(X) {literal}\n\t\t"a comma",\n\t\t9 }},\n}};\n'
                for literal in ('"two"', 'L"two"', 'u8"two"', 'LR"(two)"')]
        self.assertEqual(all_laid_out(rows, 'Src/A.cpp'), rows)

    def test_literals_where_clang_format_is_off(self):
        source = '''// clang-format off
static const SRow kRows[] = {
	{ "first"     "one",       1 },
	{ "second"    "two",      10 },
};
// clang-format on
const char* const kText = "first" "one";
'''
        self.assertEqual(laid_out(source.replace('"first" "one"', '"first"     "one"')), source)

    def test_where_clang_format_is_off_nothing_moves(self):
        # Not with the body of the lambda it stands in, which clang-format lays out too far to the left, nor away from the
        # end of a type whose head is above it. A list with such a part in it keeps all its lines: clang-format has the
        # comment around a row somewhere else on every run, and a comment below a last row without a comma behind that.
        self.check(*[(source, source) for source in ('''
            static const SStep kSteps[] = {
            	{
            		190u, "playing",
            		[] (CEditor& E)
            		{
            			const SContext context = E.MakeContext();
            			// clang-format off
            			const SAssetId64 shapes[] = { GetIdOf( Shapes ) };
            	const  int  kFar = 1;
            			// clang-format on
            			context.Preload(shapes);
            		}
            	},
            };
            ''', '''
            template <typename T>
            // clang-format off
            struct THandle
            {
                HAsset  Handle;
            };
            // clang-format on
            int B;
            ''', '''
            const SRow kRows[] = {
            	{ 1, "one", true },
            	{ 22, "two", false },
            	// clang-format off
            	{ 333,   "three", true    },
            	// clang-format on
            };
            ''', '''
            constexpr SGuid kVersion {
            	// clang-format off
            	{ 0x93, 0xa4,   0x77, 0xe6,   0x29, 0x87 }
            	// clang-format on
            };
            ''', '''
            const SRow kRows[] = {
            	// clang-format off
            	{ 1,   2 }, { 33, 4 },
            };
            const SRow kNamed[] = {
            	{ "Position",   1,  EFormat::A },
            	{ "Normal",    22,  EFormat::B },
            };
            const int   kFar   = 1;
            // clang-format on
            int B;
            ''')])
        # Where the `on` stands in a list, what follows is laid out.
        self.check(('''
            // clang-format off
            const int   kFar   = 1;
            const SRow kRows[] = {
            	{ 1,   2 },
            	// clang-format on
            	{ 33, 4 },
            };
            int   B;
            ''', '''
            // clang-format off
            const int   kFar   = 1;
            const SRow kRows[] = {
            	{ 1,   2 },
            	// clang-format on
            	{ 33, 4 },
            };
            int B;
            '''))

    def test_a_friend_with_a_body(self):
        # One of several lines is a function like any other.
        self.check(('''
            class CFoo
            {
            	bool A () const { return true; }
            	[[nodiscard]] friend bool operator== (const CFoo& Lhs, const CFoo& Rhs) { Run(); return true; }
            	friend class CBar;
            	friend void Other (CFoo& Lhs);
            	void Last () override, First () override;
            };
            ''', '''
            class CFoo
            {
            	bool A () const { return true; }

            	[[nodiscard]] friend bool operator== (const CFoo& Lhs, const CFoo& Rhs)
            	{
            		Run();
            		return true;
            	}

            	friend class CBar;
            	friend void Other (CFoo& Lhs);
            	virtual void Last () override, First () override;
            };
            '''))

    def test_conditional_expression(self):
        self.assertEqual(laid_out('''
            void F()
            {
            	const int Short = bFirst ? 1 : 2;
            	const FString Name = Number.has_value() && std::isfinite(*Number) ? FString::FromNumber(*Number, 10) : FString("it is no number, not at all");
            	Copy.Kind = Index == 0u ? EIoChunkKind::Header : Asset.Data.AssetType == EAssetTypeIndex::Raw ? EIoChunkKind::Raw : EIoChunkKind::Bulk;
            	Out.Error = bEmitted ? FString::Format("{}: its document reads back with {}; nothing in {} was written", ToText(File.NewPath), Difference, Path) : FString::Format("{} cannot be written: {}", ToText(File.NewPath), Problem);
            	const SVector Size = bLarge ? SVector { .First = SomeLongExpression(1, 2, 3), .Second = AnotherLongExpression(1, 2, 3), .Third = OneMoreExpression(1) } : SVector {};
            }
            '''), '''void F ()
{
\tconst int Short = bFirst ? 1 : 2;
\tconst FString Name = Number.has_value() && std::isfinite(*Number)
\t\t? FString::FromNumber(*Number, 10)
\t\t: FString("it is no number, not at all");
\tCopy.Kind = Index == 0u ? EIoChunkKind::Header
\t\t: Asset.Data.AssetType == EAssetTypeIndex::Raw ? EIoChunkKind::Raw
\t\t: EIoChunkKind::Bulk;
\tOut.Error = bEmitted
\t\t? FString::Format(
\t\t\t"{}: its document reads back with {}; nothing in {} was written", ToText(File.NewPath), Difference, Path)
\t\t: FString::Format("{} cannot be written: {}", ToText(File.NewPath), Problem);
\tconst SVector Size = bLarge
\t\t? SVector {
\t\t\t.First = SomeLongExpression(1, 2, 3),
\t\t\t.Second = AnotherLongExpression(1, 2, 3),
\t\t\t.Third = OneMoreExpression(1)
\t\t}
\t\t: SVector {};
}
''')

    def test_braced_list_that_does_not_fit(self):
        self.assertEqual(laid_out('''
            void F()
            {
            	const int Short[] = { 1, 2, 3 };
            	ExpectNames(std::array<FStringView, 7u> { "CreateMeta", "RestoreMeta", "MoveMeta", "FixMetaCase", "ReGuid", "KeepAliasB", "PinRow",
            		"AndOneMore" });
            	Desc.Version = SGuid { { 0x2e, 0x7c, 0x45, 0x91, 0x0a, 0xb3, 0x4d, 0x68, 0x86, 0x1f, 0xd2, 0x5e, 0x73, 0x09, 0xc4, 0xa1, 0x00 } };
            	Record.SubEntries.push_back(SSubEntryDecl { .Name = "mesh:Body", .Type = CoreTypes::Get().Mesh, .Tags = { MakeTag("MeshCount", 1), MakeTag("Vertices", 3) } });
            	const SHeader Headers[2] = { SHeader { 1u, 0x0123456789ABCDEFull, 0xFEDCBA9876543210ull }, SHeader { 2u, 0x0123456789ABCDEFull, 0xFEDCBA9876543210ull } };
            	const int Told[] = { SomeLongExpression(1, 2, 3), SomeLongExpression(4, 5, 6),   // the first two
            		AnotherLongExpression(7, 8, 9) };
            }
            '''), '''void F ()
{
\tconst int Short[] = { 1, 2, 3 };
\tExpectNames(std::array<FStringView, 7u> {
\t\t"CreateMeta", "RestoreMeta", "MoveMeta", "FixMetaCase", "ReGuid", "KeepAliasB", "PinRow", "AndOneMore"
\t});
\tDesc.Version = SGuid {
\t\t{ 0x2e, 0x7c, 0x45, 0x91, 0x0a, 0xb3, 0x4d, 0x68, 0x86, 0x1f, 0xd2, 0x5e, 0x73, 0x09, 0xc4, 0xa1, 0x00 }
\t};
\tRecord.SubEntries.push_back(SSubEntryDecl {
\t\t.Name = "mesh:Body",
\t\t.Type = CoreTypes::Get().Mesh,
\t\t.Tags = { MakeTag("MeshCount", 1), MakeTag("Vertices", 3) }
\t});
\tconst SHeader Headers[2] = {
\t\tSHeader { 1u, 0x0123456789ABCDEFull, 0xFEDCBA9876543210ull },
\t\tSHeader { 2u, 0x0123456789ABCDEFull, 0xFEDCBA9876543210ull }
\t};
\tconst int Told[] = {
\t\tSomeLongExpression(1, 2, 3), SomeLongExpression(4, 5, 6),   // the first two
\t\tAnotherLongExpression(7, 8, 9)
\t};
}
''')

    def test_no_line_stands_far_to_the_right(self):
        self.assertEqual(laid_out('''
            void F()
            {
            	for (const FStringView File : { FStringView(DuckModel), FStringView("Models/Duck/Duck0.bin"), FStringView("Models/Duck/DuckCM.png"), FStringView("Models/Duck.meta") })
            	{
            		Context.PrintJson(CJsonObject().AddString("kind", "redirects").AddString("mount", Mount).AddString("path", File).AddString("to", Target));
            	}
            	EXPECT_FALSE(Tree.GetRoot().FindChild("$version").IsValid()) << "the root's `$version: 1` is dropped:\\n" << Emitted.CStr();
            	const auto Deadline = std::chrono::steady_clock::now() + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(std::max(Seconds, 0.0)));
            	const bool bKnown = Reference.Bundle.IsEmpty() || std::any_of(Entry.Names.begin(), Entry.Names.end(), [&] (const FString& Name) { return Equal(Name, Reference.Bundle); });
            	return Fail(FString::Format("the build state of {} cannot be opened: {}, and that is that", FString::FromPath(Desc.StateRoot), Error).View());
            }
            '''), '''void F ()
{
\tfor (const FStringView File : {
\t\tFStringView(DuckModel), FStringView("Models/Duck/Duck0.bin"), FStringView("Models/Duck/DuckCM.png"),
\t\tFStringView("Models/Duck.meta")
\t})
\t{
\t\tContext.PrintJson(CJsonObject()
\t\t\t.AddString("kind", "redirects")
\t\t\t.AddString("mount", Mount)
\t\t\t.AddString("path", File)
\t\t\t.AddString("to", Target));
\t}
\tEXPECT_FALSE(Tree.GetRoot().FindChild("$version").IsValid()) << "the root's `$version: 1` is dropped:\\n"
\t\t<< Emitted.CStr();
\tconst auto Deadline = std::chrono::steady_clock::now()
\t\t+ std::chrono::duration_cast<std::chrono::steady_clock::duration>(
\t\t\tstd::chrono::duration<double>(std::max(Seconds, 0.0)));
\tconst bool bKnown = Reference.Bundle.IsEmpty()
\t\t|| std::any_of(Entry.Names.begin(), Entry.Names.end(),
\t\t\t[&] (const FString& Name) { return Equal(Name, Reference.Bundle); });
\treturn Fail(
\t\tFString::Format(
\t\t\t"the build state of {} cannot be opened: {}, and that is that", FString::FromPath(Desc.StateRoot), Error)
\t\t\t.View());
}
''')
        # Each branch of an #if goes on from what was open before it: what follows is not taken for the rest of a call.
        source = ('''void F ()
{
#if FRT_X
\tFoo(a,
#else
\tBar(b,
#endif
\t\tc);
\tif (a)
\t{
\t\tif (b)
\t\t{
\t\t\tUse(1);
\t\t}
\t}
}
''')
        self.assertEqual(laid_out(source), source)

    def test_macros_stay_as_they_are(self):
        # What a macro stands for, that is: clang-format takes the braces of a value in one for a block of code.
        macros = '''
            #define FRT_BUILDER(Name, Version, Hash, Globs) SBuilder{ FStringLiteral(Name), GuidFromTable(FStringLiteral(Version)),\\
            	CheckedHash(FStringLiteral(Hash)), bRelease ? FStringLiteral(Hash) : CurrentHash(FStringLiteral(Name), FStringLiteral(Hash)),\\
            	FStringLiteral(Globs) },
            #define FRT_ENTRY(Name)\\
            SEntry{ FStringLiteral(#Name),  &Name }
            #define FRT_CHECK(X) if (!(X)) {} else { Stop( 1 ); }
            #define FRT_LIST(X) const int X[] = { \\
            	1, 2, \\
            	3 };
            '''
        self.check((macros + 'void  F();\n', macros + 'void F ();\n'))

    def test_rows_of_a_braced_list(self):
        # Several elements on a line, columns made by hand, comments behind the rows: they stay, one indent in.
        self.assertEqual(laid_out('''
            const uint32 Indices[] =
            {
                1u, 4u, 0u,    4u,9u,0u,

                // the lower half
                3u, 10u,7u,   10u,6u,7u,   
            };
            enum class ECategory : uint8
            {
              Unassigned = 0,                     // Cn (the default)
              UppercaseLetter, LowercaseLetter,   // Lu Ll
              Count
            };
            const SCase Cases[] = {
            	{ "a",      1 },
            	{ "longer", 2 } };
            const SCase Told[] = {
            	{ "a", 1 },
            	{ "b", 2 },     // two
            	{ "c", 3 },
            };
            '''), '''const uint32 Indices[] = {
\t1u, 4u, 0u,    4u,9u,0u,

\t// the lower half
\t3u, 10u,7u,   10u,6u,7u,
};

enum class ECategory : uint8
{
\tUnassigned = 0,                     // Cn (the default)
\tUppercaseLetter, LowercaseLetter,   // Lu Ll
\tCount
};

const SCase Cases[] = {
\t{ "a",      1 },
\t{ "longer", 2 }
};
const SCase Told[] = {
\t{ "a", 1 },
\t{ "b", 2 },     // two
\t{ "c", 3 },
};
''')
        # One element to a line, with a comma behind the last or without: so it stays, and each is laid out.
        self.assertEqual(laid_out('''
            const SKey Key = {
                .Name="a",
                .Value = F( 3 )
            };
            const std::array<float3, 2> Rows = { {
            	{ 1.f, 0.f },
            	{ 0.f, 1.f }
            } };
            '''), '''const SKey Key = {
\t.Name = "a",
\t.Value = F(3)
};
const std::array<float3, 2> Rows = { {
\t{ 1.f, 0.f },
\t{ 0.f, 1.f }
} };
''')
        # A row further right than its list's first one stays so by whole tabs, wherever the list goes.
        self.assertEqual(laid_out('''
            void F()
            {
            	for (const int A : {
            			1, 2,
            				3, 4 })
            	{
            		G(A);
            	}
            }
            '''), '''void F ()
{
\tfor (const int A : {
\t\t1, 2,
\t\t\t3, 4
\t})
\t{
\t\tG(A);
\t}
}
''')
        # A comment may begin a row.
        rows = 'const int A[] = {\n\t/* the first */ 1, 2,\n\t/* the second */ 3, 4\n};\n'
        self.assertEqual(laid_out(rows.replace('\n\t', '\n  ')), rows)
        # A list that begins beside its brace has no rows to keep.
        self.assertEqual(laid_out('int A[] = { 1,\n\t2, 3 };\n'), 'int A[] = { 1, 2, 3 };\n')

    def test_rows_wider_than_the_limit(self):
        numbers = [f'{n}' * 9 for n in range(1, 10)] * 2
        text = laid_out('int A[] = {\n\t' + ', '.join(numbers) + ',   // all\n\t1, 2,   // ' + 'x' * 120 + '\n};\n')
        rows = text.split('\n')[1:-2]
        self.assertEqual(rows, ['\t' + ', '.join(numbers[:10]) + ',', '\t' + ', '.join(numbers[10:]) + ',   // all',
                                '\t1, 2,   // ' + 'x' * 120])
        # An element that needs more than a line has its lines to itself; the rows around it stay.
        named = f'{{ .Position = {{ 1, 2 }}, .Name = "{"x" * 60}", .Text = "{"y" * 20}", .Uv = {{ 7, 8 }} }}'
        self.assertEqual(laid_out(f'const S A[] = {{\n\t1.f, 0.f,   0.f,\n\t{named}, 5.f,\n\t0.f, 0.f,   1.f\n}};\n'),
                         'const S A[] = {\n\t1.f, 0.f,   0.f,\n\t{\n\t\t.Position = { 1, 2 },\n\t\t.Name = "' + 'x' * 60 + '",\n'
                         '\t\t.Text = "' + 'y' * 20 + '",\n\t\t.Uv = { 7, 8 }\n\t},\n\t5.f,\n\t0.f, 0.f,   1.f\n};\n')
        x, y = '"' + 'x' * 60 + '"', '"' + 'y' * 60 + '"'
        self.assertEqual(laid_out(f'const S A[] = {{\n\t{{ "a", "b" }},   // one\n\t{{ {x}, {y} }},\n\t{{ "c", "d" }}\n}};\n'),
                         f'const S A[] = {{\n\t{{ "a", "b" }},   // one\n\t{{\n\t\t{x},\n\t\t{y}\n\t}},\n\t{{ "c", "d" }}\n}};\n')

    def test_a_change_within_a_wrapped_statement(self):
        # What was laid out stays so, whichever of its lines changes.
        old = laid_out('''
            void F()
            {
            	const bool bAny = std::any_of(A.begin(), A.end(), [] (const std::unique_ptr<SBatch>& Batch) { return !Batch->bProcessed && Batch->ReportedCount == 0u; });
            	const FString Name = Number.has_value() && std::isfinite(*Number) ? FString::FromNumber(*Number, 10) : FString("it is no number, not at all");
            	Record.SubEntries.push_back(SSubEntryDecl { .Name = "mesh:Body", .Type = CoreTypes::Get().Mesh, .Tags = { MakeTag("MeshCount", 1), MakeTag("Vertices", 3) } });
            	const SCase Cases[] = { { "one", [] (SWorld& W) { W.Add(1); W.Add(2); } }, { "two", [] (SWorld& W) { W.Add(3); W.Add(4); } } };
            }
            ''')
        self.assertIn('\n\t\t{\n\t\t\t"one",\n\t\t\t[] (SWorld& W)\n\t\t\t{\n\t\t\t\tW.Add(1);\n', old)
        self.check_edits(old, *((part, new, new.replace('( )', '()').replace('( 5 )', '(5)')) for part, new in (
            ('bAny', 'bSome'), ('bProcessed', 'bReported'), ('A.end(),', 'A.end( ),'), ('isfinite', 'isnormal'),
            ('it is no number, not at all', 'there is no number, not at all'), ('mesh:Body', 'mesh:Arm'),
            ('CoreTypes::Get().Mesh', 'MeshType'), ('W.Add(1);', 'W.Add( 5 );'), ('W.Add(4);', 'W.Add(5);'), ('"two"', '"three"'))))
        self.check_edits('''
            void F ()
            {
            	const int code = Run(
            		{
            			"config", "core.hooksPath",
            			"--type", "path"
            		},
            		Folder).ExitCode;
            	const FString text = FString::Format(
            		"the first line of a text that says {} and goes on for quite a while until the next", Name, Other).View();
            }
            ''', ('hooksPath', 'hooksPaths', 'hooksPaths'), ('"path"', '"paths"  ', '"paths"'), ('Name, Other', 'Name,First', 'Name, First'))

    def test_a_change_beside_comments(self):
        # Those on lines of their own stay where they are; those behind code keep one column.
        self.check_edits('''
            enum class EKind : uint8
            {
            	First,    // one
            	Second,   // two
            	// The ones below are the tool's.
            	Third,   // three
            	Last
            };
            ''', ('First,    // one\n\tSecond,', 'First,    // one\n\tAnother,', 'First,     // one\n\tAnother,'),
            ('First,    // one', 'First1,    // one', 'First1,   // one'),
            ('\tThird,', '\tNew, // new\n\tThird,', '\tNew,     // new\n\tThird,'), ('Third,   //', 'TheThird,//', 'TheThird,   //'))
        self.check_edits('''
            void F (int X)
            {
            	switch (X)
            	{
            		case 1:
            			Load();   // the module first
            			// Then what needs it.
            			Start();
            			break;
            		case 2:
            			Load();
            			Stop();   // the last one
            			// and so on
            	}
            }
            ''', ('Load();   // the', 'Load( 1 );   // the', 'Load(1);   // the'), ('Stop();', 'Stop( 1 );', 'Stop(1);'))
        self.check_edits('''
            #if FRT_WITH_DEV_TOOLS   // as the tools are
            // What only the tools need.
            void F ();
            #endif   // FRT_WITH_DEV_TOOLS
            // What all need.
            void G ();


            class CFoo
            {
            #if FRT_X   // one
            	// goes on
            	int A;
            #endif
            	int B;   // why
            			 // and more
            	int C;
            };
            ''', ('void F ();', 'void  F ();', 'void F ();'), ('void G ();', 'void  G ();', 'void G ();'),
            ('// What all need.', '// What all do need.', '// What all do need.'), ('int A;', 'int  A;', 'int A;'),
            ('#endif   // FRT_WITH', '#endif // FRT_WITH', '#endif   // FRT_WITH'), ('int B;', 'int  B;', 'int B;'),
            ('// and more', '// and so on', '// and so on'))

    def test_a_file_without_a_last_line_end(self):
        for given in ('void F (int First,\n\tint Second);', 'FRT_REGISTER(First,\n\tSecond)', 'constexpr int A = B\n\t? 1\n\t: 2;',
                      'void F () { if (T X = G(); X && ' + 'Something(X) && ' * 7 + 'H(X)) { Run(); } }',
                      'const int kRows[] = { 1,\n\t2 };', 'struct A : B,\n\tC {};', 'enum class E { A,\n\tB };',
                      'static_assert(sizeof(int) == 4,\n\t"one"\n\t"two");', 'void F () { Run([&]\n{ A(); B(); },\n1); }', '// the end'):
            with self.subTest(given=given):
                self.assertEqual(laid_out(given), laid_out(given + '\n'))

    def test_an_edit_above_a_last_line_without_an_end(self):
        old = b'int  A;\nint  B;\nconst FString kText = Name\n\t+ "x";'
        with tempfile.TemporaryDirectory(prefix='frt-style-test-') as scratch:
            [found] = Style.Worker(Style.ENGINE_ROOT, scratch).check([Style.Item('Src/A.cpp', old, old.replace(b'B', b'C'))], True, False)
        self.assertEqual((found.unread, found.text), (None, old.replace(b'int  B', b'int C')))

    def test_a_comment_between_operands(self):
        # What moves an operator, or a condition below the declaration before it, loses none.
        self.check(('''
            void F ()
            {
            	const bool bAny = First /* one */ &&
            		Second /* two */ &&
            		Third;
            	const FString text = Prefix /* one */ +
            		"abc"
            		"def";
            	if (const SRow* row = FindTheRowOfThatNameOrNothing(Table, Name);
            		row != nullptr && row->IsAliveAndNotYetRead(/*bWait=*/true)
            		/* the same but for its case */ && row->Name.FoldCase() == Name.FoldCase())
            	{
            		Run();
            	}
            	if (const SRow* row = FindTheRowOfThatNameOrNothing(Table, Name); row != nullptr && row->IsAliveAndNotYetRead(/*bWait=*/true) && row->Name.FoldCase() == Name.FoldCase())
            	{
            		Run();
            	}
            }
            ''', '''
            void F ()
            {
            	const bool bAny = First /* one */
            		&& Second /* two */
            		&& Third;
            	const FString text = Prefix /* one */
            		+ "abc"
            		"def";
            	if (const SRow* row = FindTheRowOfThatNameOrNothing(Table, Name); row != nullptr
            		&& row->IsAliveAndNotYetRead(/*bWait=*/true)
            		/* the same but for its case */
            		&& row->Name.FoldCase() == Name.FoldCase())
            	{
            		Run();
            	}
            	if (const SRow* row = FindTheRowOfThatNameOrNothing(Table, Name);
            		row != nullptr && row->IsAliveAndNotYetRead(/*bWait=*/true) && row->Name.FoldCase() == Name.FoldCase())
            	{
            		Run();
            	}
            }
            '''))

    def test_a_brace_one_directive_opens_and_another_closes(self):
        # With more branches in the one than in the other, some ways through them are none a compiler takes.
        for source in ('#ifdef __cplusplus\n#if __cplusplus < 202002L\n#error "C++20 is needed"\n#endif\nextern "C"\n{\n#endif\n\n'
                       '\tint  Run (int A);\n\n#ifdef __cplusplus\n}\n#endif\n',
                       '#if defined(_WIN32)\nnamespace frt::win\n{\n#elif defined(__linux__)\nnamespace frt::nix\n{\n#endif\nint  A;\n'
                       '#if defined(_WIN32) || defined(__linux__)\n}\n#endif\n',
                       'void F ()\n{\n#if FRT_A\n#if FRT_B\n\tPrepare();\n#endif\n\tif (Run())\n\t{\n#endif\n\t\tint  A;\n#if FRT_A\n'
                       '\t}\n#endif\n}\n'):
            with self.subTest(source=source):
                found = outcome(source)
                self.assertEqual((found.unread, found.text), (None, source.replace('int  ', 'int ').encode()))

    def test_a_message_behind_a_lambda_that_is_not_last(self):
        self.check(('''
            void F()
            {
            	EXPECT_EQ(Commit([&] (SDelta& Delta) { Delta.Add("/Project/Sword.frt"); Delta.Remove("/Project/Bow.frt"); }), Expected) << "the sword lists it again\\n" << Text;
            	EXPECT_EQ(std::count_if(Asked.begin(), Asked.end(), [] (const SAsk& Ask) { ++Count; return Ask.bAgain; }), 1)
            		<< "it asks for its main asset only";
            }
            ''', '''
            void F ()
            {
            	EXPECT_EQ(Commit([&] (SDelta& Delta)
            	{
            		Delta.Add("/Project/Sword.frt");
            		Delta.Remove("/Project/Bow.frt");
            	}), Expected) << "the sword lists it again\\n"
            		<< Text;
            	EXPECT_EQ(std::count_if(Asked.begin(), Asked.end(), [] (const SAsk& Ask)
            	{
            		++Count;
            		return Ask.bAgain;
            	}), 1) << "it asks for its main asset only";
            }
            '''))

    def test_a_name_keeps_its_scope(self):
        self.check(('''
            static_assert(typed_query::CanWhere<SWeapon, assets::TSoftAssetRef<graphics::STexture>, assets::TSoftAssetRef<graphics::STexture>>);
            ''', '''
            static_assert(typed_query::CanWhere<
            	SWeapon,
            	assets::TSoftAssetRef<graphics::STexture>,
            	assets::TSoftAssetRef<graphics::STexture>>);
            '''))

    def test_a_comment_put_behind_code(self):
        # It stands three blanks behind the code, not where a row of the list in the call ends, or one of the operands below,
        # and nothing else moves: not the last of the parameters above it, nor a macro's call that goes on below.
        self.check_edits('''
            void F ()
            {
            	EXPECT_TRUE(test::WaitUntil([&] (int32 Count)
            	{
            		Pump(Count);
            		return IsIdle();
            	}, std::chrono::seconds(10)))
            		<< "a message that has a line of its own, since it does not fit behind what closes the call";
            	Take(Join({
            		{ Rifle },
            		ById({ "Parts/Mesh.frt", "Parts/Decal.frt", "Parts/Sticker.frt", "Heroes/Hero.frt", "Tables/Ammo.frt", "a" })
            	}));
            	Out.Look = Look;
            	Out.Move = Vector3f::ForwardVector * AxisValue(Input, "IA_MoveForward")
            		+ Vector3f::RightVector * AxisValue(Input, "IA_MoveRight")
            		+ Vector3f::UpVector * AxisValue(Input, "IA_MoveUp");
            }

            void Load (
            	std::span<const SAssetId64> NewIds,
            	std::initializer_list<FStringView> AllBundles = {},
            	std::source_location Where = std::source_location::current());

            // The last argument stays below the first one, where the two do not fit on one line, in a list one to a line too.
            void Check ()
            {
            	EXPECT_EQ(
            		AssetsOf(All),
            		(std::vector<FString> { "/Engine", "/Project", Path("Other/c.png"), Path("Textures/a.png"), Path("Text/b") }));
            }

            static_assert(std::is_same_v<
            	decltype(&assets::ICatalog::ResolveAlias),
            	assets::SAssetId64 (assets::ICatalog::*)(assets::SAssetId64) const>);

            // Nor does the head of a lambda fall apart, whose line clang-format puts too far to the right for a while.
            bool Any (const TList* List)
            {
            	return List != nullptr
            		&& std::any_of(
            			List->begin(), List->end(), [] (const SDiagnostic& Diagnostic) { return Diagnostic.Code == Data0000007; });
            }
            ''',
            ('(10)))\n', '(10)))   // so\n', '(10)))   // so\n'),
            ('\t}));\n', '\t}));   // so\n', '\t}));   // so\n'),
            ('= Look;', '= Look;   // so', '= Look;   // so'),
            ('::current());', '::current());   // so', '::current());   // so'),
            ('b") }));', 'b") }));   // so', 'b") }));   // so'), ('const>);', 'const>);   // so', 'const>);   // so'),
            ('07; });', '07; });   // so', '07; });   // so'))

    def test_a_comment_in_a_lambda_of_a_table(self):
        # clang-format lays out the table along with the comments in it: its other rows stay, which end near the last column.
        self.check_edits('''
            const SPhase kPhases[] = {
            	{ 1021u, "the second such name, by id", [] (CSmokeTest& T, CEditor& E, CEngine&) { T.SelectNamed(E, 1u, true); } },
            	{
            		1030u, "the module is loaded",
            		[] (CSmokeTest& T, CEditor&, CEngine& G)
            		{
            			T.Expect(G.IsLoaded(), "a newer build of the game module is loaded");
            			T.Next();
            		}
            	},
            	// The material's reload is polled each frame from here.
            	{ 1051u, "edit a material", [] (CSmokeTest& T, CEditor&, CEngine& G) { T.EditMaterial(G); } },
            };
            ''',
            ('is loaded");', 'is loaded");   // so', 'is loaded");   // so'))

    def test_rows_no_change_touches(self):
        # With changed lines as the rule, a list stays byte for byte, unless the statement around it moves.
        old = 'void F ()\n{\n\tRun({\n\t\t  1,2,  3, \n\t\t4, 5 }, A);\n\tint B;\n}\n'
        with tempfile.TemporaryDirectory(prefix='frt-style-test-') as scratch:
            worker = Style.Worker(Style.ENGINE_ROOT, scratch)
            for new, wanted in ((old.replace('int B;', 'int  C;'), old.replace('int B;', 'int C;')),
                                (old.replace('5 }, A)', '5 },A,  C)'), 'void F ()\n{\n\tRun(\n\t\t{\n\t\t\t  1,2,  3,\n'
                                 '\t\t\t4, 5\n\t\t},\n\t\tA, C);\n\tint B;\n}\n')):
                (text,), (unsettled,) = worker.settle([Style.Item('Src/A.cpp', old.encode(), new.encode())])
                self.assertIsNone(unsettled)
                self.assertEqual(text.decode(), wanted)

    def test_a_comment_moves_as_a_whole(self):
        self.assertEqual(laid_out('''
            struct SAny
            {
                    /** One line,
                     *  and another. */
                    int A;
              /*
                 a) one
                    a detail
              */
                    int B;   /* also
                                here */
            };
            void F()
            {
            	for (const FStringView path : {
            			"/Project/a", "/Project/b",
            			/* "/Project/c" is
            			   none */
            			"/Project/d", "/Project/e"
            			/* and so on */
            	})
            	{
            		Use(path);
            	}
            }
            '''), '''struct SAny
{
\t/** One line,
\t *  and another. */
\tint A;
\t/*
\t   a) one
\t\t  a detail
\t*/
\tint B; /* also
\t\t\t  here */
};


void F ()
{
\tfor (const FStringView path : {
\t\t"/Project/a", "/Project/b",
\t\t/* "/Project/c" is
\t\t   none */
\t\t"/Project/d", "/Project/e"
\t\t/* and so on */
\t})
\t{
\t\tUse(path);
\t}
}
''')

    def test_a_comment_left_open_moves_nothing(self):
        # Half an edit: all below is a part of it until the next one closes it, the text of a string too.
        source = ('void F ()\n{\n/*\n\tRun(1);\n\tconst char* text = R"(\n\tone\n)";\n}\n', 'void G ()\n{\n\tRun(2);   /* why */\n}\n')
        for text in source[0], source[0] + source[1]:
            found = outcome(text)
            self.assertIn('"(\n\tone\n)"', (found.text or text.encode()).decode())

    def test_macros_without_a_semicolon(self):
        fields = ''.join(f'\tFRT_FIELD(Field{n}, meta::Name("Of {n}"))\n' for n in range(12))
        text = f'FRT_REFLECT_STRUCT(A)\n{fields}FRT_REFLECT_END()\n'
        self.assertEqual(laid_out(text.replace(')\n\tFRT_FIELD(Field1,', ') FRT_FIELD(Field1,')), text)
        self.assertEqual(laid_out(text.replace(', meta::Name("Of 3")', ',\n\tmeta::Name( "Of 3" )')), text)

    def test_settles_late(self):
        # Of macros .clang-format does not name (StatementMacros) each pass gives one more a line of its own.
        entries = ''.join(f'\tMAKE_THE_NAME_OF_THE_ERROR(E_THE_NUMBER_{n}_OF_ALL_THE_ERRORS)\n' for n in range(12))
        text = f'void F ()\n{{\n{entries}}}\n'
        joined = text.replace(')\n\tMAKE_THE_NAME_OF_THE_ERROR(E_THE_NUMBER_1_', ') MAKE_THE_NAME_OF_THE_ERROR(E_THE_NUMBER_1_')
        self.assertNotEqual(joined, text)
        self.assertEqual(laid_out(joined), text)

    def test_does_not_settle(self):
        class Fighting(Style.Worker):
            def lay_out(self, items, texts):
                return [text.replace(b'A', b'B') if b'A' in text else text.replace(b'B', b'A') for text in texts]

        with tempfile.TemporaryDirectory(prefix='frt-style-test-') as scratch:
            items = [Style.Item('Src/Fine.h', None, b'int C;\n'), Style.Item('Src/Fights.h', None, b'int C;\nint A;\n')]
            fine, fights = Fighting(Style.ENGINE_ROOT, scratch).check(items, True, False)
        self.assertIsNone(fine.unsettled)
        self.assertEqual(fights.unsettled, {2})
        self.assertIsNone(fights.text)      # it keeps the layout it had

    def test_a_fault_changes_no_code(self):
        class Faulty(Style.Worker):
            def lay_out(self, items, texts):
                return [super(Faulty, self).lay_out([item], [text.replace(b'Lost();', b'')])[0]
                        for item, text in zip(items, texts)]

        class Stopping(Style.Worker):
            def lay_out(self, items, texts):
                if any(b'Stop' in text for text in texts):
                    raise KeyError(7)
                return super().lay_out(items, texts)

        with tempfile.TemporaryDirectory(prefix='frt-style-test-') as scratch:
            items = [Style.Item('Src/Fine.cpp', None, b'void F() {\n  Kept();\n}\n'),
                     Style.Item('Src/Faulty.cpp', None, b'void F() {\n  Kept();\n  Lost();\n}\n')]
            fine, faulty = Faulty(Style.ENGINE_ROOT, scratch).check(items, True, False)
            items[1].new = b'void F() { Stop(); }\n'
            stopped = Stopping(Style.ENGINE_ROOT, scratch).check(items, True, False)
        self.assertEqual((fine.text, fine.lost), (b'void F ()\n{\n\tKept();\n}\n', None))
        self.assertEqual((faulty.text, faulty.unsettled, faulty.lost), (None, None, 3))
        # Where the program itself stops, the other files are laid out all the same.
        self.assertEqual((stopped[0].text, stopped[1].text), (fine.text, None))
        self.assertEqual(stopped[1].unread, (1, 'Tools/Lint/Style.py stopped at it (KeyError: 7)'))

    def test_a_file_clang_format_stops_at(self):
        run = Style.ClangFormat.run

        def run_on_some(self, style, *args, data=None):
            listed = [Path(arg[len('--files='):]) for arg in args if arg.startswith('--files=')]
            texts = [data or b'', *(Path(name).read_bytes() for listing in listed for name in listing.read_text().splitlines())]
            if any(b'Stop' in text for text in texts):
                return subprocess.CompletedProcess(args, 1, b'', b'Clang-formating 1 files\nLLVM ERROR: out of memory\n')
            return run(self, style, *args, data=data)

        def run_on_none(self, style, *args, data=None):
            return subprocess.CompletedProcess(args, 1, b'', b'.clang-format:3:1: error: unknown key')

        for old in (None, b'int A;\n'):
            items = [Style.Item(f'Src/{name}.cpp', old, b'int A;\nint   %s;\n' % name.encode()) for name in ('Fine', 'Stop', 'Last')]
            with tempfile.TemporaryDirectory(prefix='frt-style-test-') as scratch:
                with mock.patch.object(Style.ClangFormat, 'run', run_on_some):
                    fine, stopped, last = Style.Worker(Style.ENGINE_ROOT, scratch).check(items, True, False)
                self.assertEqual((fine.text, last.text), (b'int A;\nint Fine;\n', b'int A;\nint Last;\n'))
                self.assertEqual(stopped.unread, (1, 'clang-format stopped at it (LLVM ERROR: out of memory)'))
                # Where it stops at everything, no file is at fault.
                with mock.patch.object(Style.ClangFormat, 'run', run_on_none):
                    with self.assertRaisesRegex(Style.StyleError, 'unknown key'):
                        Style.Worker(Style.ENGINE_ROOT, scratch).check(items, True, False)

    def test_what_a_layout_may_change(self):
        old = (b'#define TWICE(X) \\\n\t((X) + (X))\n#if FRT_X\nstruct A : B { void F () override; };\n#endif\n'
               b'void G ()\n{\n\tif (a) Run("a  b", 1);   // why  so\n}\n')
        same = (b'#define TWICE(X) ((X) + (X))\n#if FRT_X\nstruct A : B\n{\n\tvirtual void F () override;\n};\n#endif\n'
                b'void G ()\n{\n\tif (a)\n\t{\n\t\tRun(\n\t\t\t"a  b", 1);   // why so\n\t}\n}\n')
        self.assertIsNone(Style.lost(old, old))
        self.assertIsNone(Style.lost(old, same))
        for part, wrong, line in ((b'"a  b"', b'"a b"', 8), (b'// why so', b'// why', 8), (b'\n\t}\n}', b'\n}', 8),
                                  (b'void G', b'voidG', 6), (b', 1);', b', 1)', 8), (b'"a  b", 1)', b'1, "a  b")', 8),
                                  (b'(X))\n#if', b'(X)) #if', 2), (b'#endif\nvoid G ()', b'#endif void G ()', 5),
                                  (b'#if FRT_X\n', b'#if FRT_X\n#if FRT_Y\n', 4), (b'(X) + (X)', b'(X) +\n(X)', 2),
                                  (b'"a  b", 1);   // why so', b'"a  b",   // why so\n1);', 8), (b'Run(', b'Run(Run(', 8)):
            with self.subTest(wrong=wrong):
                self.assertEqual(same.count(part), 1)
                self.assertEqual(Style.lost(old, same.replace(part, wrong)), line)

    def test_a_brace_only_around_a_statement(self):
        # clang-format puts braces around the body of an `if` that has none. Of code it cannot read, half an edit or a
        # macro it does not know, it gets the wrong part between them, and the text would mean something else. A bracket too
        # many is seen before.
        for body, line in (
                ('for (int A : B)\n\t\tif (A)\n\t\t\tRun(1);\n#if FRT_EDITOR\n\t\telse\n\t\t\tRun(2);\n#endif', 3),
                ('if (A)\n\t\tRun(1,\n#if FRT_EDITOR\n\t\t\t2);\n#else\n\t\t\t3);\n#endif', 3),
                ('if (A)\n\t\tFRT_SUPPRESS_WARNING(4996)\n\t\tRun(1);', 3),
                ('if (A)\n\t\tFRT_SUPPRESS_WARNING(4996)   // or a loop\n\t{\n\t\tRun(1);\n\t}', 3),
                ('if (A & EFlag::Shown) != EFlag::None)\n\t{\n\t\tRun(1);\n\t}', 3),
                ('if (A && Has(B)))\n\t{\n\t\tRun(1);\n\t}', 3),
                ('if (A) && (B)\n\t{\n\t\tRun(1);\n\t}', 3),
                ('if (A)\n\t\tcheck_it(B)\n\tRun(1);', 3),
                ('if (A)\n\t\t// clang-format off\n\t\tRun(1,  2);\n\t\t// clang-format on', 3),
                ('if A:\n\t\tRun(1);', 3)):
            with self.subTest(body=body):
                found = outcome(f'void F ()\n{{\n\t{body}\n\tRun(3);\n}}\n')
                self.assertEqual((found.text, found.unsettled, found.lost or found.unread[0]), (None, None, line))
        braced = '\t{\n\t\tRun(1);\n\t}\n'
        self.check(*((f'void F ()\n{{\n{given}}}\n', f'void F ()\n{{\n{wanted}}}\n') for given, wanted in (
            ('\tif (A)\n\t\tRun({\n\t\t// clang-format off\n\t\t\t1,  2\n\t\t// clang-format on\n\t\t});\n',
             '\tif (A)\n\t{\n\t\tRun({\n\t\t// clang-format off\n\t\t\t1,  2\n\t\t// clang-format on\n\t\t});\n\t}\n'),
            ('\tif (A) Run(1); else if (B) Run(1); else Run(1);\n',
             f'\tif (A)\n{braced}\telse if (B)\n{braced}\telse\n{braced}'),
            ('\tdo Run(1); while (A);\n\tif (B) [[likely]] Run(1);\n',
             f'\tdo\n{braced}\twhile (A);\n\tif (B) [[likely]]\n{braced}'),
            ('\tif (A)   // why\n\t\tRun(1);\n#pragma warning(pop)\n', f'\tif (A)   // why\n{braced}#pragma warning(pop)\n'),
            ('\tif (A) frt_assert(B)\n\tRun(1);\n', '\tif (A)\n\t{\n\t\tfrt_assert(B)\n\t}\n\tRun(1);\n'),
            ('\tif (A) FRT_RUN(B);\n\t{ Run(1); }\n', '\tif (A)\n\t{\n\t\tFRT_RUN(B);\n\t}\n' + braced),
            ('#if FRT_X\n\tif (A) Run(1);\n#else\n\tif (B) Run(1);\n#endif\n',
             f'#if FRT_X\n\tif (A)\n{braced}#else\n\tif (B)\n{braced}#endif\n'))))

    def test_a_brace_given_to_another_statement(self):
        # Where only the lines above are laid out, clang-format gives the `}` of an outer statement to an `if` in it that has
        # no braces: `++count` would leave the loop, and the `else` go to the other `if`.
        loop = 'void F ()\n{\n\tfor (const SItem& item : Items)\n\t{\n\t\tif (item.bFree) continue;\n\t\t++count;\n\t}\n}\n'
        choice = 'void F ()\n{\n\tif (B) Run(1);\n\telse Run(2);\n}\n'
        with tempfile.TemporaryDirectory(prefix='frt-style-test-') as scratch:
            for old, new in ((loop, loop.replace('\tfor', '\tif (bAll)\n\tfor')), (choice, choice.replace('\tif', '\tif (A)\n\tif')),
                             (choice, choice.replace('\tif', '\tfor (int A : C)\n\tif'))):
                with self.subTest(new=new):
                    found, = Style.Worker(Style.ENGINE_ROOT, scratch).check([Style.Item('Src/A.cpp', old.encode(), new.encode())], True, False)
                    self.assertEqual((found.text, found.unsettled, found.lost), (None, None, 3))

    def test_a_file_the_parser_gives_up_on(self):
        # Half an edit: its tree has an error for a root, and nothing in it holds the comment.
        half = b'\tif constexpr (A)\n\t\tdo\n\t\t// why\nelse if constexpr (B) if constexpr (C)\n\tif (D) [[likely]]\n\tif (E)\n\tRun(%d)'
        self.assertEqual(Style.Parser().parse(half % 1).root_node.type, 'ERROR')
        with tempfile.TemporaryDirectory(prefix='frt-style-test-') as scratch:
            for old in (None, half % 2):
                [found] = Style.Worker(Style.ENGINE_ROOT, scratch).check([Style.Item('Src/A.cpp', old, half % 1)], True, True)
                self.assertIsNone(found.unread)

    def test_steps_that_met_a_comment_or_each_other(self):
        for source, line in (
                # A lambda within the captures of another: both bodies are opened.
                ('Pool.Submit([this, guard = CGuard([this// line\n, PassId]  { OnLost(PassId); })] () mutable\n\t{\n\t\tRun();\n\t});',
                 '\t\tRun();\n'),
                # A comma below the comment of what it follows, in a list that would stand one to a line.
                ('for (const auto& [a, b] : { std::pair { A, B }// line\n, std::pair { B, A } })\n\t{\n\t\tUse(a);\n\t}',
                 '\t\tUse(a);\n')):
            [found] = Style.Worker(Style.ENGINE_ROOT, tempfile.gettempdir()).check(
                [Style.Item('Src/A.cpp', None, b'void F ()\n{\n\t%s\n}\n' % source.encode())], True, False)
            self.assertEqual((found.lost, found.unsettled), (None, None), source)
            self.assertIn(line, found.text.decode())

    def test_a_last_argument_on_a_line_of_its_own(self):
        # clang-format takes a comment behind the call for that argument's own, and keeps the line break before it.
        self.assertEqual(laid_out('''
            void F ()
            {
            \tRun(First,
            \t\tSecond);   // why
            \tRun(First,   // the first
            \t\tSecond);
            }
            void Run (int First,
            \tint Second);   // why
            '''), '''\
void F ()
{
\tRun(First, Second);   // why
\tRun(First,            // the first
\t\tSecond);
}

void Run (int First, int Second);   // why
''')

    def test_an_operator_before_literals_below_one_another(self):
        self.assertEqual(laid_out('''
            void F ()
            {
            \tLog(Text + Name +
            \t\t"one"
            \t\t"two" + Other);
            \tconst FString text = Text +
            \t\t"one"
            \t\t"two";
            \tstd::cout << Text <<
            \t\t"one"
            \t\t"two";
            }
            '''), '''\
void F ()
{
\tLog(Text + Name
\t\t+ "one"
\t\t"two" + Other);
\tconst FString text = Text
\t\t+ "one"
\t\t"two";
\tstd::cout << Text
\t\t<< "one"
\t\t\t"two";
}
''')

    def test_the_stars_of_a_comment(self):
        # Pasted with only its first line in place, or its other lines; what stands behind a star stays.
        right = '''\
struct FThing
{
\t/** What it is,
\t *   - in two lines.
\t */
\tint A;
\t/*
\t* Below the slash.
\t*/
\tint B;
\t/* No star
\t\there. */
\tint C;
};
'''
        self.assertEqual(laid_out(right), right)
        for first, others in (('', '\t *'), ('\t', '*'), ('\t\t\t', '\t *'), ('\t', '\t\t\t*')):
            wrong = right.replace('\t/** What', first + '/** What').replace('\t *   -', others + '   -').replace('\t */', others + '/')
            self.assertEqual(laid_out(wrong), right, (first, others))

    def test_a_brace_behind_a_label(self):
        # A label belongs to the statement behind it, and the `else` to the `if` within.
        for body, right, wrong in (
                ('if (A) Again: if (B) Run(1); else Run(2);', '{ Again: if (B) Run(1); else Run(2); }', '{ Again: if (B) Run(1); } else Run(2);'),
                ('switch (A) case C::D: Run(1); Run(2);', '{ case C::D: Run(1); } Run(2);', '{ case C::D: Run(1); Run(2); }'),
                ('while (A) case B ? 1 : 2: default: Run(1); Run(2);', '{ case B ? 1 : 2: default: Run(1); } Run(2);',
                 '{ case B ? 1 : 2: } default: Run(1); Run(2);')):
            head = body[:body.index(')') + 2]
            with self.subTest(body=body):
                self.assertIsNone(Style.lost(body.encode(), (head + right).encode()))
                self.assertEqual(Style.lost(body.encode(), (head + wrong).encode()), 1)

    def test_a_macro_without_a_semicolon(self):
        # A statement of its own, as its author's lines say: what begins the next one does not go on with it.
        for call, after in (('check_it(B)', '++i;'), ('trace_step(i)', '*Result = 1;'), ('halt', 'Run(3);'), ('check_it(B)', 'Run(1);')):
            old, wrong = f'if (A)\n\t{call}\n{after}\n', f'if (A)\n{{\n\t{call} {after}\n}}\n'
            with self.subTest(old=old):
                self.assertEqual(Style.lost(old.encode(), wrong.encode()), 1)
                self.assertEqual(outcome('void F ()\n{\n' + old + '}\n').lost, 3)
        for old in ('if (A)\n\tGet(B)++;\n', 'if (A)\n\tGet(B)(C);\n', 'if (A)\n\treturn\n\t\tB;\n', 'if (A)\n\tRun(B)\n\t\t.Then(C);\n'):
            head, body = old.split('\n', 1)
            with self.subTest(old=old):
                self.assertIsNone(Style.lost(old.encode(), f'{head}\n{{\n{body}}}\n'.encode()))

    def test_a_blank_that_parts_or_joins(self):
        old = (b'#define BOTH(A) (A)\n#define NONE (A)\nint F (int* A)\n{\n\treturn B - -1 + +C & &D | E->*F ? G::H : "%" PRIx64 L"x"sv;\n}\n'
               b'std::vector<std::vector<int>> V;\n')
        self.assertIsNone(Style.lost(old, old.replace(b'>>', b'> >').replace(b' - -1', b'\n\t\t- -1').replace(b'int* A', b'int *A')))
        self.assertEqual(Style.lost(b"case'a': return'x' + 1'000;", b"case 'a': return 'x' + 1' 000;"), 1)
        self.assertIsNone(Style.lost(b"case'a': return'x' + 1'000;", b"case 'a':\n\treturn 'x' + 1'000;"))
        for part, wrong, line in ((b'BOTH(A)', b'BOTH (A)', 1), (b'NONE (A)', b'NONE(A)', 2), (b'- -1', b'--1', 5), (b'+ +C', b'++C', 5),
                                  (b'& &D', b'&&D', 5), (b'->*', b'-> *', 5), (b'::H', b': :H', 5), (b'"%" P', b'"%"P', 5),
                                  (b'L"x"', b'L "x"', 5), (b'"sv', b'" sv', 5)):
            with self.subTest(wrong=wrong):
                self.assertEqual(old.count(part), 1)
                self.assertEqual(Style.lost(old, old.replace(part, wrong)), line)

    def test_a_number_is_one_piece(self):
        # Its digit separators open no character literal, so a blank among the digits is seen.
        old = b"const int64 A = 1'000'000ll + 0x1p-2 + .5e-3f + F ('a');\n"
        self.assertIsNone(Style.lost(old, old.replace(b' + ', b' +\n\t')))
        for wrong in (old.replace(b"1'000'", b"1' 000'"), old.replace(b'p-2', b'p - 2'), old.replace(b'.5', b'. 5')):
            self.assertEqual(Style.lost(old, wrong), 1, wrong)

    def test_a_header_is_cpp_whatever_it_holds(self):
        # Half a subscript looks like a message of Objective-C to clang-format, which then refuses a header.
        self.assertEqual(laid_out('int F()\n{\n\treturn Values[ns:\n}\n'), 'int F ()\n{\n\treturn Values[ns:\n}\n')

    def test_strings_of_several_lines_keep_their_blanks(self):
        source = 'const char* const Texts[] = { R"(first\n        second)", // why\n\t"third" };\n'
        self.assertIn('R"(first\n        second)"', laid_out(source))


class Scope(unittest.TestCase):
    def test_excluded(self):
        for path in ('Core/Source/A.h', 'Templates/Blank/Source/Blank.cpp', 'Core-Test/A.CPP'):
            self.assertTrue(Style.is_cpp(path), path)
        for path in ('ThirdParty/imgui/imgui.h', 'Core/ThirdParty/A.h', 'Core/Source/Unicode/Tables.generated.inl',
                     'Core-Test/FrozenTemplates/v10/Blank/Source/Blank.cpp', 'Core/Content/Shaders/A.hlsl'):
            self.assertFalse(Style.is_cpp(path), path)


class Repository:
    """A throwaway repository with the engine's .clang-format and CRLF working files (core.autocrlf=true), checked by a
    Style.py with the given settings."""

    def __init__(self, folder, **settings):
        self.top = Path(folder)
        self.tool = variant(**settings)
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
        result = subprocess.run([sys.executable, '-I', str(self.tool), *args], cwd=self.top, capture_output=True,
                                input=stdin, env=dict(os.environ, FRT_STYLE_IN_TOOLS='1'))
        self.errors = result.stderr.decode('utf-8', errors='replace')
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
    """The rule until the mass reformat: changed lines."""

    def setUp(self):
        self.folder = tempfile.TemporaryDirectory(prefix='frt-style-test-')
        self.repo = Repository(self.folder.name, bWholeFiles=False)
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

    def test_whatever_git_shows(self):
        # An empty line of a diff may come without its blank.
        self.repo.git('config', 'diff.suppressBlankEmpty', 'true')
        self.repo.write('Src/B.h', 'void Run ();\n\nvoid Stop ();\n')
        self.repo.commit_all()
        self.repo.write('Src/B.h', 'void Run ();\n\nvoid  Go ();\n')
        code, output = self.repo.style('--fix')
        self.assertEqual(code, 0, output)
        self.assertEqual(self.repo.read('Src/B.h'), b'void Run ();\r\n\r\nvoid Go ();\r\n')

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
        # Wherever the layout puts the comment: it stays beside the declaration, whose head may take several lines.
        self.repo.write('Src/C.h', '''
            // NOLINTNEXTLINE(naming): the name a third-party template looks up
            struct hash_like
            {
            	int Value; // NOLINT(naming)
            };
            struct short_one { int A; }; // NOLINT(naming)
            // NOLINTNEXTLINE(naming)
            template <typename T>
            struct is_looked_up { static constexpr bool bValue = false; };
            enum bare_kind { }; // NOLINT(naming)
            void Free(int first_of_them, int second_of_them, int the_third_of_them, int the_fourth_of_them, int and_the_last_one_of_all); // NOLINT(naming)
            ''')
        self.repo.git('add', '-A')
        for _ in range(2):
            code, output = self.repo.style('--staged', '--fix')
            self.assertNotIn('NAME', output)
            self.assertEqual(code, 0, output)
        self.assertIn('\tint and_the_last_one_of_all);   // NOLINT(naming)\n', self.repo.staged('Src/C.h'))
        # A member's own does not speak for its class.
        self.repo.write('Src/D.h', 'struct Plain\n{\n\tint Value;   // NOLINT(naming)\n};\n')
        self.repo.git('add', '-A')
        code, output = self.repo.style('--staged', '--fix')
        self.assertEqual(code, 1, output)
        self.assertIn('NAME001 Src/D.h:1: struct Plain', output)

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

    def test_base_from_before_the_rules(self):
        self.repo.write('Src/Old.cpp', 'void Free(int X){ }\n')
        self.repo.commit_all('before the rules')
        self.repo.write('Tools/Lint/Style.py', '# they came\n')
        self.repo.commit_all('the rules')
        self.repo.write('Src/New.cpp', 'void Free(int Y){ }\n')
        self.repo.commit_all('after')
        for base in ('HEAD~3', 'HEAD~1'):       # what is older than they are is not theirs to judge
            code, output = self.repo.style(f'--base={base}')
            self.assertEqual(code, 1, output)
            self.assertIn('Src/New.cpp', output)
            self.assertNotIn('Src/Old.cpp', output)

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

    def test_first_commit_names_are_a_templates(self):
        # What FRT.bat new made: no commit yet, a template's legacy names. It is laid out, and no name refuses it.
        with tempfile.TemporaryDirectory(prefix='frt-style-test-') as folder:
            fresh = Repository(folder)
            fresh.write('Source/Game.h', BASE)
            fresh.git('add', '-A')
            code, output = fresh.style('--staged', '--fix')
            self.assertEqual(code, 0, output)
            self.assertIn('laid out and staged Source/Game.h', output)
            self.assertNotIn('NAME', output)
            fresh.git('commit', '-q', '-m', 'first')
            fresh.write('Source/New.h', 'struct Fresh { int Value; };\n')
            fresh.git('add', '-A')
            code, output = fresh.style('--staged')
            self.assertEqual(code, 1, output)
            self.assertIn('NAME001 Source/New.h', output)

    def test_claude_hook_leaves_other_trees_alone(self):
        self.edit()
        before = self.repo.read('Src/A.h')
        event = json.dumps({'tool_name': 'Edit', 'tool_input': {'file_path': str(self.repo.top / 'Src/A.h')}}).encode()
        # Another project's repository, then an engine checkout older than the tool, whose .clang-format is another.
        self.assertEqual(self.repo.style('--claude-hook', stdin=event), (0, ''))
        self.repo.write('Engine.frtengine', '[Engine]\nName=Older\n')
        self.repo.write('Src/Game.frtproject', '[Project]\nName=Game\n')
        self.assertEqual(self.repo.style('--claude-hook', stdin=event), (0, ''))
        self.assertEqual(self.repo.read('Src/A.h'), before)
        # A project of the engine, in a repository of its own.
        (self.repo.top / 'Engine.frtengine').unlink()
        code, output = self.repo.style('--claude-hook', stdin=event)
        self.assertEqual(code, 0, output)
        self.assertIn('Src/A.h', output)

    def test_claude_hook_installs_nothing(self):
        self.repo.write('Game.frtproject', '[Project]\nName=Game\n')
        self.edit()
        event = json.dumps({'tool_name': 'Edit', 'tool_input': {'file_path': str(self.repo.top / 'Src/A.h')}}).encode()
        tools = self.repo.top / 'tools'
        environment = dict(os.environ, FRT_STYLE_TOOLS_DIR=str(tools))
        environment.pop('FRT_STYLE_IN_TOOLS', None)
        result = subprocess.run([sys.executable, '-I', str(STYLE), '--claude-hook'], cwd=self.repo.top, capture_output=True,
                                input=event, env=environment, timeout=60)
        self.assertEqual((result.returncode, result.stdout, result.stderr), (0, b'', b''))
        self.assertFalse(tools.exists())

    def test_claude_hook(self):
        self.repo.write('Engine.frtengine', '[Engine]\nName=Test\n')
        self.repo.write('Tools/Lint/Style.py', '# the engine has the tool\n')
        self.edit()
        event = json.dumps({'tool_name': 'Edit', 'tool_input': {'file_path': str(self.repo.top / 'Src/A.h')}})
        code, output = self.repo.style('--claude-hook', stdin=event.encode())
        self.assertEqual(code, 0, output)
        context = json.loads(output)['hookSpecificOutput']['additionalContext']
        self.assertIn('Src/A.h', context)
        self.assertIn(b'\tvirtual void Stop (int Y) override;\r\n', self.repo.read('Src/A.h'))
        event = json.dumps({'tool_name': 'Write', 'tool_input': {'file_path': str(self.repo.top / 'README.md')}})
        self.assertEqual(self.repo.style('--claude-hook', stdin=event.encode()), (0, ''))


# A file as the mass reformat leaves it, legacy names and all; and one that got past the hook (--no-verify).
LAID_OUT = '''
    namespace frt
    {
    void First (int X)
    {
    	Begin();
    	Use(X);
    }

    void Middle (int count)
    {
    	Begin();
    	Use(count);
    }

    void Last (int X)
    {
    	Begin();
    	Use(X);
    }
    }
    '''
PAST_THE_HOOK = LAID_OUT.replace('void Middle (int count)', 'void Middle(int  count)')


class WholeFiles(unittest.TestCase):
    """The rule from the mass reformat on: whole files, while legacy names still wait for the rename pass."""

    def setUp(self):
        self.folder = tempfile.TemporaryDirectory(prefix='frt-style-test-')
        self.repo = Repository(self.folder.name, bWholeFiles=True)
        self.repo.write('Src/A.h', LAID_OUT)
        self.repo.write('Src/B.h', PAST_THE_HOOK)
        self.repo.commit_all()

    def tearDown(self):
        self.folder.cleanup()

    def edit(self, path, *changes):
        text = self.repo.read(path).decode()
        for old, new in changes:
            self.assertEqual(text.count(old), 1, old)
            text = text.replace(old, new)
        (self.repo.top / path).write_bytes(text.encode())

    def test_hook_with_a_partly_staged_file(self):
        self.edit('Src/B.h', ('\tUse(X);\r\n}\r\n\r\nvoid Middle', '\tUse( X );\r\n}\r\n\r\nvoid Middle'))
        self.repo.git('add', 'Src/B.h')
        self.edit('Src/B.h', ('void Last (int X)', 'void Last(int  X, int  Unstaged)'))
        code, output = self.repo.style('--staged', '--fix')
        self.assertEqual(code, 0, output)
        self.assertIn('laid out and staged Src/B.h', output)
        self.assertEqual(self.repo.staged('Src/B.h'), textwrap.dedent(LAID_OUT).lstrip('\n'))   # all of it, not the edit alone
        self.assertEqual(self.repo.read('Src/B.h').decode().replace('\r\n', '\n'), self.repo.staged('Src/B.h').replace(
            'void Last (int X)', 'void Last(int  X, int  Unstaged)'))     # what is not staged stays as it is
        self.assertEqual(self.repo.style('--staged'), (0, ''))
        self.assertEqual(self.repo.git('diff', '--cached', '--name-only').split(), [b'Src/B.h'])

    def test_hook_when_an_unstaged_edit_is_in_the_way(self):
        self.edit('Src/B.h', ('Use(count);', 'Use( count );'))
        self.repo.git('add', 'Src/B.h')
        self.edit('Src/B.h', ('void Middle(int  count)', 'void Middle(int  count, int  Unstaged)'))
        before = self.repo.read('Src/B.h')
        code, output = self.repo.style('--staged', '--fix')
        self.assertEqual(code, 0, output)
        self.assertIn('Style: warning: Src/B.h', output)
        self.assertEqual(self.repo.staged('Src/B.h'), textwrap.dedent(LAID_OUT).lstrip('\n'))
        self.assertEqual(self.repo.read('Src/B.h'), before)

    def test_names_are_still_those_a_change_brings(self):
        self.edit('Src/A.h', ('Use(X);\r\n}\r\n\r\nvoid Middle', 'int Total = X;\r\n\tUse(Total);\r\n}\r\n\r\nvoid Middle'))
        self.repo.git('add', 'Src/A.h')
        code, output = self.repo.style('--staged', '--fix')
        self.assertEqual(code, 1, output)
        self.assertIn('NAME006 Src/A.h:6: local Total', output)
        self.assertNotIn('count', output)       # a legacy name elsewhere in the file

    def test_every_name_after_the_rename_pass(self):
        self.repo.tool = variant(bWholeFiles=True, bLegacyNames=False)
        self.edit('Src/A.h', ('void Last (int X)', 'void Last (int Y)'))
        self.repo.git('add', 'Src/A.h')
        code, output = self.repo.style('--staged', '--fix')
        self.assertEqual(code, 1, output)
        self.assertIn('NAME004 Src/A.h:9: parameter count', output)
        self.assertIn('NAME004 Src/B.h:9: parameter count', self.repo.style('--all')[1])

    def test_working_tree_and_named_files(self):
        self.edit('Src/A.h', ('void Last (int X)', 'void Last(int  X)'))
        code, output = self.repo.style()
        self.assertEqual(code, 1, output)
        self.assertIn('STYLE001 Src/A.h', output)
        self.assertNotIn('Src/B.h', output)     # not changed, so not looked at
        code, output = self.repo.style('Src/B.h')
        self.assertEqual(code, 1, output)
        self.assertIn('STYLE001 Src/B.h: lines 9 ', output)     # changed or not: it is named
        self.assertIn('(FRT.bat style --fix Src/B.h)', output)
        self.assertNotIn('Src/A.h', output)
        self.assertEqual(self.repo.style('--fix')[0], 0)
        self.assertEqual(self.repo.style('--fix', 'Src/B.h')[0], 0)
        self.assertEqual(self.repo.style('Src/A.h', 'Src/B.h'), (0, ''))
        self.assertEqual(self.repo.style('--all'), (0, ''))

    def test_base_checks_whole_files(self):
        self.edit('Src/B.h', ('void Last (int X)', 'void Last (int Y)'))
        self.repo.commit_all('topic')
        code, output = self.repo.style('--base=HEAD~1')
        self.assertEqual(code, 1, output)
        self.assertIn('STYLE001 Src/B.h: lines 9 ', output)
        self.assertIn('(FRT.bat style --fix Src/B.h)', output)
        self.assertNotIn('NAME', output)
        self.assertEqual(self.repo.style('--fix', 'Src/B.h')[0], 0)
        self.repo.commit_all('laid out')
        self.assertEqual(self.repo.style('--base=HEAD~2'), (0, ''))

    def test_merge_commit(self):
        # Topic changes the first function of A.h, and leaves B.h, its own file, as the hook would not; the other branch
        # changes the last function of A.h and gets it past the hook. The merge makes A.h anew out of both.
        self.repo.git('checkout', '-q', '-b', 'topic')
        self.edit('Src/A.h', ('void First (int X)', 'void First (int Y)'))
        self.edit('Src/B.h', ('void First (int X)', 'void First (int Y)'))
        self.repo.commit_all('topic')
        self.repo.git('checkout', '-q', '-')
        self.edit('Src/A.h', ('void Last (int X)', 'void Last(int  Y)'))
        self.repo.commit_all('other')
        self.repo.git('merge', '--no-commit', '--no-ff', '-q', 'topic')
        code, output = self.repo.style('--staged')
        self.assertEqual(code, 1, output)
        self.assertIn('STYLE001 Src/A.h', output)
        self.assertNotIn('Src/B.h', output)     # the topic's alone
        code, output = self.repo.style('--staged', '--fix')
        self.assertEqual(code, 0, output)
        self.assertIn('void Last (int Y)\n', self.repo.staged('Src/A.h'))
        self.assertIn('void First (int Y)\n', self.repo.staged('Src/A.h'))
        self.assertIn('void Middle(int  count)\n', self.repo.staged('Src/B.h'))

    def said(self, path):
        """What the edit hook tells after an edit of the file."""
        self.repo.write('Game.frtproject', '[Project]\nName=Game\n')
        event = json.dumps({'tool_name': 'Edit', 'tool_input': {'file_path': str(self.repo.top / path)}})
        code, output = self.repo.style('--claude-hook', stdin=event.encode())
        self.assertEqual(code, 0, output)
        return json.loads(output)['hookSpecificOutput']['additionalContext'] if output else ''

    def hook(self, path):
        self.said(path)
        return self.repo.read(path).decode().replace('\r\n', '\n')

    def test_claude_hook_waits_for_the_other_half_of_an_edit(self):
        # The brace it opens is closed by the next one: laid out now, all below would move in, and some of it stay there.
        self.edit('Src/B.h', ('\tUse(X);\r\n}\r\n\r\nvoid Middle', '\tif( X )\r\n\t{\r\n\tUse(X);\r\n}\r\n\r\nvoid Middle'))
        self.assertIn('\tif( X )\n\t{\n\tUse(X);\n}\n', self.hook('Src/B.h'))
        self.edit('Src/B.h', ('\t{\r\n\tUse(X);\r\n}', '\t{\r\n\tUse(X);\r\n\t}\r\n}'))
        text = self.hook('Src/B.h')
        self.assertIn('\tif (X)\n\t{\n\t\tUse(X);\n\t}\n}\n', text)
        self.assertIn('\nvoid Middle(int  count)\n', text)       # and nothing the edits left alone
        # So too in a file the parser cannot read in full.
        self.repo.write('Src/C.h', 'extern template class TList<int>;\nvoid F ()\n{\n\tRun();\n}\n')
        self.assertTrue(any(Style.unread_parts(Style.Parser().parse(self.repo.read('Src/C.h')).root_node)))
        self.repo.commit_all('C')
        self.edit('Src/C.h', ('\tRun();', '\tif( X )\r\n\t{\r\n\tRun();'))
        self.assertIn('\tif( X )\n\t{\n\tRun();\n}\n', self.hook('Src/C.h'))
        self.edit('Src/C.h', ('\tRun();', '\tRun();\r\n\t}'))
        self.assertIn('\tif (X)\n\t{\n\t\tRun();\n\t}\n}\n', self.hook('Src/C.h'))
        # A reflected type is a block too: without its end all below would be one of its fields.
        self.repo.write('Src/D.cpp', 'void F ()\n{\n\tRun();\n}\n')
        self.repo.commit_all('D')
        self.edit('Src/D.cpp', ('void F', 'FRT_REFLECT_STRUCT( SThing )\r\n\tFRT_FIELD(Name)\r\n\r\nvoid F'))
        self.assertEqual(self.hook('Src/D.cpp'), 'FRT_REFLECT_STRUCT( SThing )\n\tFRT_FIELD(Name)\n\nvoid F ()\n{\n\tRun();\n}\n')
        self.edit('Src/D.cpp', ('FRT_FIELD(Name)\r\n', 'FRT_FIELD(Name)\r\nFRT_REFLECT_END()\r\n'))
        self.assertEqual(self.hook('Src/D.cpp'),
                         'FRT_REFLECT_STRUCT(SThing)\n\tFRT_FIELD(Name)\nFRT_REFLECT_END()\n\nvoid F ()\n{\n\tRun();\n}\n')
        # A new file is laid out whole, once it can be read.
        self.repo.write('Src/New.h', 'template <typename T>\nstruct SNew { int  A;\n')
        self.assertEqual(self.hook('Src/New.h'), 'template <typename T>\nstruct SNew { int  A;\n')
        self.repo.write('Src/New.h', 'template <typename T>\nstruct SNew { int  A; };\n')
        self.assertEqual(self.hook('Src/New.h'), 'template <typename T>\nstruct SNew\n{\n\tint A;\n};\n')

    def test_claude_hook_says_why_it_did_nothing(self):
        # Not of a bracket, which the next edit closes.
        self.repo.write('Src/B.h', self.repo.read('Src/B.h').decode().replace('\r\n', '\n') + 'void Open ()\n{\n')
        self.assertEqual(self.said('Src/B.h'), '')
        # C++ the parser does not know: this file is laid out by hand, in all else.
        self.edit('Src/A.h', ('void Last (int X)', 'extern  template class TList<int>;\r\nvoid Last(int  X)'))
        before = self.repo.read('Src/A.h')
        self.assertIn('left Src/A.h as it is: the code cannot be read there, at line 15. ', self.said('Src/A.h'))
        self.assertIn('`FRT.bat style --fix Src/A.h`', self.said('Src/A.h'))
        self.assertEqual(self.repo.read('Src/A.h'), before)
        self.assertEqual(self.repo.style('--fix', 'Src/A.h')[0], 0)
        self.assertIn(b'extern template class TList<int>;\r\nvoid Last (int X)', self.repo.read('Src/A.h'))
        # What the layout would change, or changes for ever.
        self.repo.write('Src/New.h', 'void F ()\n{\n\tif (X)\n\t\tRUN(1)\n\tNext();\n}\n')
        self.assertIn('left Src/New.h as it is: the layout would change what the code says, at line 3.', self.said('Src/New.h'))
        # And a deleted function is known.
        self.repo.write('Src/New.h', 'FString Make(const char*,  int) = delete;\nbool Has(const TList<int>&) = delete;\n')
        self.assertIn('laid out Src/New.h (lines 1-2)', self.said('Src/New.h'))

    def test_claude_hook_lays_out_what_an_edit_put_elsewhere(self):
        # Deeper in braces, or less deep, or beside another function; and nothing else.
        rest = '\nvoid Last(int  X)\n{\n}\n'
        self.repo.write('Src/E.cpp', 'void F ()\n{\n\tBegin();\n\tUse(1);\n\t// Two.\n\tUse(2);\n\tUse(3);\n\tEnd();\n}\n\n'
                                     'void G ()\n{\n\tUse(4);\n\tUse(5);\n}\n\nvoid H ()\n{\n\tUse(6);\n\tUse(7);\n}\n' + rest)
        self.repo.commit_all('E')
        before = self.repo.read('Src/E.cpp').decode().replace('\r\n', '\n')
        self.edit('Src/E.cpp', ('\tBegin();\r\n', '\tBegin();\r\n\tif (X)\r\n\t{\r\n'), ('\tEnd();', '\t}\r\n\tEnd();'))
        self.assertEqual(self.hook('Src/E.cpp'), before.replace(
            '\tUse(1);\n\t// Two.\n\tUse(2);\n\tUse(3);\n',
            '\tif (X)\n\t{\n\t\tUse(1);\n\t\t// Two.\n\t\tUse(2);\n\t\tUse(3);\n\t}\n'))
        self.repo.commit_all('wrapped')
        self.edit('Src/E.cpp', ('\tif (X)\r\n\t{\r\n', ''), ('\t}\r\n\tEnd();', '\tEnd();'),
                  ('\r\nvoid G ()\r\n{\r\n\tUse(4);\r\n\tUse(5);\r\n}\r\n\r\n', ''))
        self.assertEqual(self.hook('Src/E.cpp'), before.replace('void G ()\n{\n\tUse(4);\n\tUse(5);\n}\n\n', ''))

    def test_the_lines_named_are_the_files(self):
        self.edit('Src/A.h', ('\tBegin();\r\n\tUse(X);\r\n}\r\n\r\nvoid Middle',
                              '\tBegin(); Use(X);\r\n\r\n\r\n\r\n}\r\n\r\nvoid Middle'),
                  ('void Last (int X)', 'void Last(int  X)'))
        code, output = self.repo.style('Src/A.h')
        self.assertEqual(code, 1, output)
        self.assertIn('STYLE001 Src/A.h: lines 5-8, 17 are not', output)
        # Blank lines too many are lines of the file, though none takes their place.
        self.repo.write('Src/B.h', 'int A;\n\n\n\n\nint B;\n')
        self.assertIn('STYLE001 Src/B.h: lines 4-5 are not', self.repo.style('Src/B.h')[1])
        self.assertIn('laid out Src/B.h (lines 4-5)', self.repo.style('--fix', 'Src/B.h')[1])

    def test_a_file_that_is_no_code_yet(self):
        # It is named, and the others are checked.
        self.repo.write('Src/New.h', 'int  A;\n<<<<<<< HEAD\nint B;\n=======\nint C;\n>>>>>>> topic\n')
        self.repo.write('Src/Text.h', 'const char* const kText = R"(\n<<<<<<< HEAD\n)";\n')
        (self.repo.top / 'Src/resource.h').write_bytes('int  A;\r\n'.encode('utf-16'))
        self.edit('Src/A.h', ('void Last (int X)', 'void Last(int  X)'))
        self.repo.git('add', '-A')
        code, output = self.repo.style('--staged', '--fix')
        self.assertEqual(code, 1, output)
        self.assertIn('STYLE004 Src/New.h:2: a merge conflict is not resolved there', output)
        self.assertIn('STYLE004 Src/resource.h:1: it is not UTF-8 text', output)
        # Not what would take all of the machine's memory either.
        deep = ''.join(f'#if A{n}\n#else\n' for n in range(40)) + '#endif\n' * 40
        self.assertEqual(Style.unreadable(deep.encode()), (25, 'more than 12 `#if` are open there'))
        self.assertIn('laid out and staged Src/A.h', output)
        self.assertNotIn('Src/Text.h', output)
        self.assertEqual(self.hook('Src/New.h'), 'int  A;\n<<<<<<< HEAD\nint B;\n=======\nint C;\n>>>>>>> topic\n')

    def test_a_bracket_without_an_end(self):
        # All below it would move in, and out again with the next commit.
        for name, slip, line in (
                ('Brace', ('\tif (X)\r\n\t{\r\n\t\tRun();\r\n\t}\r\n', '\tif (X)\r\n\t{\r\n\t\tRun();\r\n'), 6),
                ('Twice', ('\t\tRun();\r\n\t}\r\n', '\t\tRun();\r\n\t}\r\n\t}\r\n'), 9),
                ('Parenthesis', ('Use((X));', 'Use((X);'), 9),
                ('Closed', ('Use((X));', 'Use((X)));'), 9),
                ('If', ('#endif\r\n', ''), 12),
                ('Reflected', ('\r\nvoid G', '\r\nFRT_REFLECT_STRUCT(SThing)\r\n\r\nvoid G'), 15)):
            path = f'Src/{name}.cpp'
            self.repo.write(path, 'namespace frt\n{\nvoid F ()\n{\n\tif (X)\n\t{\n\t\tRun();\n\t}\n\tUse((X));\n}\n\n#if 1\n#endif\n'
                                  '\nvoid G ()\n{\n\tRun();\n}\n}\n')
            self.repo.git('add', '-A')
            self.edit(path, slip)
            before = self.repo.read(path)
            code, output = self.repo.style('--fix', path)
            self.assertEqual(code, 1, output)
            self.assertIn(f'STYLE004 {path}:{line}: a bracket, an `#if` or an FRT_REFLECT_STRUCT there has no end', output)
            self.assertEqual(self.repo.read(path), before)
            self.repo.git('checkout', '--', path)
        # One another file closes keeps being checked, once it is there.
        self.repo.write('Src/Begin.inl', 'namespace frt\n{\n')
        self.repo.commit_all('Begin')
        self.repo.write('Src/Begin.inl', 'namespace frt\n{\nint  A;\n')
        self.assertIn('laid out Src/Begin.inl', self.repo.style('--fix', 'Src/Begin.inl')[1])

    def test_a_working_file_that_cannot_be_written(self):
        file = self.repo.top / 'Src/A.h'
        self.edit('Src/A.h', ('void Last (int X)', 'void Last(int  X)'))
        self.repo.write('Src/New.h', 'void  Free ();\n')
        before = file.read_bytes()
        os.chmod(file, stat.S_IREAD)
        try:
            code, output = self.repo.style('--fix')
            self.assertEqual(code, 1, output)
            self.assertIn('Style: warning: Src/A.h: the working file could not be written', output)
            self.assertEqual(self.repo.read('Src/New.h'), b'void Free ();\r\n')
            self.repo.git('add', '-A')
            code, output = self.repo.style('--staged', '--fix')
            self.assertEqual(code, 0, output)       # what is committed is laid out
            self.assertIn('Style: warning: Src/A.h: the working file could not be written', output)
            self.assertIn('void Last (int X)', self.repo.staged('Src/A.h'))
            self.assertEqual(file.read_bytes(), before)
        finally:
            os.chmod(file, stat.S_IREAD | stat.S_IWRITE)

    @unittest.skipUnless(os.name == 'nt', 'a file is not held against others elsewhere')
    def test_a_working_file_another_program_holds(self):
        import ctypes
        for path in ('Src/A.h', 'Src/B.h'):
            self.edit(path, ('void Last (int X)', 'void Last(int  X)'))
        self.repo.git('add', '-A')
        create = ctypes.windll.kernel32.CreateFileW
        create.restype = ctypes.c_void_p
        held = create(str(self.repo.top / 'Src/A.h'), 0x80000000, 0, None, 3, 0, None)     # to read, shared with none
        try:
            code, output = self.repo.style('--staged', '--fix')
        finally:
            ctypes.windll.kernel32.CloseHandle(ctypes.c_void_p(held))
        self.assertEqual(code, 0, output + self.repo.errors)
        self.assertIn('Style: warning: Src/A.h: the working file could not be written', output)
        self.assertIn('void Last (int X)', self.repo.staged('Src/A.h'))
        self.assertIn(b'void Last (int X)', self.repo.read('Src/B.h'))

    def test_files_that_cannot_be_checked(self):
        self.repo.write('README.md', 'text\n')
        for path, why in (('Src/Typo.h', 'is not there'), ('Src', 'is a folder'), ('README.md', 'is not a C++ file')):
            with self.subTest(path=path):
                self.assertEqual(self.repo.style(path), (2, ''))
                self.assertIn(f'{path} {why}', self.repo.errors)
                self.assertEqual(self.repo.style('--fix', '--whole', path)[0], 2)

    def test_whole_lists_every_name(self):
        code, output = self.repo.style('--whole', 'Src/A.h')
        self.assertEqual(code, 1, output)
        self.assertIn('NAME004 Src/A.h:9: parameter count', output)

    def test_frozen_templates(self):
        path = 'Core-Test/FrozenTemplates/v10/Blank/Source/Blank.cpp'
        self.repo.write(path, 'void Run(int  X) { if (X) return; }\n')
        self.repo.git('add', '-A')
        for arguments in (['--staged'], [], ['--all', path], ['--whole', path]):
            self.assertEqual(self.repo.style(*arguments), (0, ''), arguments)
        event = json.dumps({'tool_name': 'Write', 'tool_input': {'file_path': str(self.repo.top / path)}})
        self.assertEqual(self.repo.style('--claude-hook', stdin=event.encode()), (0, ''))
        self.assertIn(b'void Run(int  X)', self.repo.read(path))


class ManyFiles(unittest.TestCase):
    def test_default_jobs(self):
        self.assertTrue(1 <= Style.usable_processors() <= os.cpu_count())
        self.assertTrue(1 <= Style.default_jobs() <= 16)

    def test_same_with_several_processes(self):
        with tempfile.TemporaryDirectory(prefix='frt-style-test-') as folder:
            # Every file a group of its own, shared out however few there are.
            repo = Repository(folder, bWholeFiles=True, SHARE_BYTES=0, GROUP_BYTES=1)
            for number in range(9):
                repo.write(f'Src/{number}.h', PAST_THE_HOOK if number % 3 else LAID_OUT)
            repo.write('Src/Names.h', 'struct Plain\n{\n\tint Value;\n};\n')
            repo.commit_all()
            alone = repo.style('--all', '--whole', '--jobs=1')
            self.assertEqual(alone[0], 1, alone[1])
            self.assertEqual([line.split()[1] for line in alone[1].splitlines() if line.startswith('STYLE001')],
                             [f'Src/{number}.h:' for number in range(9) if number % 3])
            self.assertIn('NAME001 Src/Names.h:1', alone[1])
            self.assertEqual(repo.style('--all', '--whole', '--jobs=4'), alone)
            code, output = repo.style('--all', '--fix', '--jobs=4')      # the names are for the rename pass
            self.assertEqual(code, 0, output)
            self.assertEqual(output.count('laid out'), 6)
            self.assertEqual(repo.style('--all', '--jobs=4'), (0, ''))
            self.assertEqual(repo.read('Src/1.h'), repo.read('Src/0.h'))


def run_side_by_side():
    """Every class in a process of its own, as most of their time is a wait for git and clang-format. The last line says it all."""
    names = [name for name, value in globals().items() if isinstance(value, type) and issubclass(value, unittest.TestCase)]
    running = [subprocess.Popen([sys.executable, '-I', str(Path(__file__).resolve()), name], stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT) for name in names]
    failed, count = [], 0
    for name, process in zip(names, running):
        output = process.communicate()[0].decode(errors='replace').replace('\r\n', '\n')
        ran = re.search(r'(?m)^Ran (\d+) tests? in ', output)
        count += int(ran.group(1)) if ran else 0
        failed += [name] if process.returncode or not ran else []
        print(f'{name}: {output.strip()}\n', flush=True)
    print(f'{count} tests, ' + (f'FAILED in {", ".join(failed)}' if failed else 'all passed'))
    return 1 if failed else 0


if __name__ == '__main__':
    if os.environ.get('FRT_STYLE_IN_TOOLS') != '1':
        try:
            python = Style.ensure_tools()
        except Style.StyleError as error:
            print(f'StyleTest: {error}', file=sys.stderr)
            sys.exit(2)
        sys.exit(subprocess.run([str(python), '-I', str(Path(__file__).resolve()), *sys.argv[1:]],
                                env=dict(os.environ, FRT_STYLE_IN_TOOLS='1')).returncode)
    if len(sys.argv) == 1:
        sys.exit(run_side_by_side())
    unittest.main()
