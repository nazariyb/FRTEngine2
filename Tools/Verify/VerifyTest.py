"""Unit tests of Tools/Verify/Verify.py's own checks, where they can run without a build: the material-uses step re-scoped
by M9a decision 40 (every live use one of the frozen golden's by GUID, caller kind and default hash; no live count fixed), the
refusal of --update-material-uses, the docs step's [[ placeholder check, the Core-Test step's gate-list check when a test
failed, the steps --steps selects (a pattern that names none fails the run), FRT.bat verify's forwarding of --steps (M9a
decision 56), the owner restart's builds lines (M8 decision 25) and the package step's cooked models and meshes (M9a
decision 38). No Core-Test, editor or game process runs: the steps run on files this test writes, with Verify's process
runner or its step runner replaced where a step would start one, except the forwarding case, which runs FRT.bat verify
(Premake, then Verify.py, which refuses before it runs anything). Verify runs it in every mode (the 'verify self-test'
step).

    python -I Tools/Verify/VerifyTest.py

Standard library only.
"""
import contextlib
import io
import os
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))   # -I leaves the script's directory off sys.path
sys.dont_write_bytecode = True    # no __pycache__ in the tree (verify's git status)
import Verify as verify  # noqa: E402

HEADER = verify.MATERIAL_USES_HEADER.decode('ascii')
GUID_A = '0174a075301c40e59e0251559ceca35f'
GUID_B = '186096d5de0a4d97bd218ed55f297ac3'
DEFAULT = '{ albedo: { color: [ 1, 1, 1, 1 ], texture: "" }, metallic: 0 }'


def use(guid=GUID_A, path='/Project/Models/Sponza/Sponza_mat6.frtmat.yml', caller='model:/Project/Models/Sponza/Sponza.gltf#6',
        default_hash='e3ed85f0f826ad1f', default=DEFAULT):
    return f'{guid} {path} {caller} {default_hash} {default}'


def recording(*lines):
    return ('\n'.join((HEADER, *lines)) + '\n').encode('utf-8')


def golden_lines(name):
    text = (verify.GOLDEN_DIR / f'MaterialUses-{name}.txt').read_text(encoding='utf-8')
    return [line for line in text.split('\n')[1:] if line]


class MaterialUseLines(unittest.TestCase):
    """material_uses_of: format v1's lines (MaterialUseRecorder.h), keyed by GUID, caller and default hash."""

    def test_both_frozen_goldens_read_whole_with_distinct_keys(self):
        for name, count in (('Demo', 34), ('Blank', 3)):
            with self.subTest(name=name):
                uses, problem = verify.Gate.material_uses_of((verify.GOLDEN_DIR / f'MaterialUses-{name}.txt').read_bytes())
                self.assertIsNone(problem)
                self.assertEqual(len(uses), count)
                self.assertEqual(len({key for key, _ in uses}), count)

    def test_the_key_is_the_guid_the_caller_kind_and_the_hash(self):
        # Decision 40: the caller's kind, not the model's path and Assimp index that follow model:.
        uses, problem = verify.Gate.material_uses_of(recording(use(), use(guid=GUID_B.upper(), path='/Project/Light/light_mat0.frt',
                                                                        caller='standalone', default_hash='a386840526b34507')))
        self.assertIsNone(problem)
        self.assertEqual([key for key, _ in uses], [(GUID_A, 'model', 'e3ed85f0f826ad1f'),
                                                    (GUID_B, 'standalone', 'a386840526b34507')])

    def test_quoted_paths_a_hash_in_a_model_path_and_no_guid(self):
        lines = (use(guid='-', path='""'),
                 use(path='"/Project/My Models/a \\"b\\" \\\\ \\x01.frt"'),
                 use(caller='model:"/Project/My Models/Duck.gltf"#0'),
                 use(caller='model:/Project/Models/A#B.gltf#12'))
        uses, problem = verify.Gate.material_uses_of(recording(*lines))
        self.assertIsNone(problem)
        self.assertEqual([verify.Gate.MATERIAL_USE_LINE.fullmatch(line)['caller'] for _, line in uses],
                         ['model:/Project/Models/Sponza/Sponza.gltf#6'] * 2 +
                         ['model:"/Project/My Models/Duck.gltf"#0', 'model:/Project/Models/A#B.gltf#12'])
        self.assertEqual([key[1] for key, _ in uses], ['model'] * 4)
        self.assertEqual(uses[0][0][0], '-')

    def test_what_is_no_recording_of_format_v1_is_refused_with_its_line(self):
        for recorded, what in ((b'', 'first line'), (b'# FRT material uses v2\n', 'first line'), (b'\xff\xfe', 'UTF-8'),
                               (recording(use(caller='model:/Project/Duck.gltf')), 'line 2'),
                               (recording(use(), use(default_hash='E3ED85F0F826AD1F')), 'line 3'),
                               (recording(use(guid='0174a075')), 'line 2'), (recording(use(default='')), 'line 2'),
                               (recording(use(caller='model:/Project/Duck.gltf#01')), 'line 2'),
                               (recording(use(path='/Project/a b.frt')), 'line 2')):
            with self.subTest(recorded=recorded[:120]):
                uses, problem = verify.Gate.material_uses_of(recorded)
                self.assertEqual(uses, [])
                self.assertIn(what, problem or '')


class MaterialUsesStep(unittest.TestCase):
    """Gate.material_uses over recordings this test writes, against the committed (frozen) goldens."""

    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.dir = Path(folder.name)
        self.gate = verify.Gate(verify.parse_options(['--quick']))
        self.log = self.dir / 'material-uses.log'

    def record(self, name, label, data):
        path = self.dir / f'MaterialUses-{name}-{label}.txt'
        if data is not None:
            path.write_bytes(data)
        self.gate.material_use_records.append((name, label, path, self.dir / f'{label}.log'))

    def run_step(self):
        return self.gate.material_uses(self.log)

    def test_recordings_equal_to_the_goldens_pass_with_their_counts(self):
        for name in verify.TEMPLATES:
            golden = (verify.GOLDEN_DIR / f'MaterialUses-{name}.txt').read_bytes()
            self.record(name, 'raster', golden)
            self.record(name, 'empty', golden)
        self.assertEqual(self.run_step(), 'Demo: material uses: 34 live of 34 recorded, 0 unseen (2 runs); '
                                          'Blank: material uses: 3 live of 3 recorded, 0 unseen (2 runs)')

    def test_no_live_count_is_fixed_a_header_alone_and_a_subset_pass(self):
        # After R9b's switch Demo records no use, and Blank's three until R9c's merge (decision 40).
        self.record('Demo', 'raster', recording())
        self.record('Demo', 'empty', recording(*golden_lines('Demo')[:5]))
        self.record('Blank', 'raster', recording(*golden_lines('Blank')[1:]))
        self.assertEqual(self.run_step(), 'Demo: material uses: 0-5 live of 34 recorded, 0 unseen (2 runs); '
                                          'Blank: material uses: 2 live of 3 recorded, 0 unseen (1 run)')

    def test_a_live_use_the_golden_lacks_fails_the_step_whichever_key_field_moved(self):
        demo = golden_lines('Demo')
        model_line = next(line for line in demo if line.split(' ')[2].startswith('model:'))
        guid, path, caller, default_hash, default = model_line.split(' ', 4)
        blank_guid, blank_path, blank_caller, blank_hash, blank_default = golden_lines('Blank')[0].split(' ', 4)
        self.assertEqual(blank_caller, 'standalone')
        moved = {'guid': ('Demo', demo, model_line, ' '.join((GUID_B, path, caller, default_hash, default))),
                 'model to standalone': ('Demo', demo, model_line, ' '.join((guid, path, 'standalone', default_hash, default))),
                 'standalone to model': ('Blank', golden_lines('Blank'), golden_lines('Blank')[0],
                                         ' '.join((blank_guid, blank_path, 'model:/Project/Blank.gltf#0', blank_hash, blank_default))),
                 'hash': ('Demo', demo, model_line, ' '.join((guid, path, caller, '0123456789abcdef', default)))}
        for field, (name, lines, replaced, changed) in moved.items():
            with self.subTest(field=field):
                self.gate.material_use_records.clear()
                self.log.unlink(missing_ok=True)
                other = 'Blank' if name == 'Demo' else 'Demo'
                self.record(other, 'raster', recording())
                self.record(name, 'raster', recording(*(line for line in lines if line != replaced), changed))
                with self.assertRaises(verify.StepFailed) as failure:
                    self.run_step()
                self.assertIn(f'{name}: material uses: {len(lines)} live of {len(lines)} recorded, 1 unseen in the run "raster"',
                              str(failure.exception))
                self.assertIn(changed, self.log.read_text(encoding='utf-8'))

    def test_the_requested_path_is_not_part_of_the_key(self):
        guid, path, caller, default_hash, default = golden_lines('Blank')[0].split(' ', 4)
        self.record('Demo', 'raster', recording())
        self.record('Blank', 'raster', recording(' '.join((guid, '/Project/Materials/Elsewhere.frt', caller, default_hash, default))))
        self.assertIn('Blank: material uses: 1 live of 3 recorded, 0 unseen', self.run_step())

    def test_a_models_path_and_index_are_not_part_of_the_key(self):
        # Decision 40 keys by caller kind: a model call site the migrations saw, whose model path the caller scope spells
        # otherwise (a resolved or quoted path) or whose Assimp index moved, is still that call site.
        lines = []
        for number, line in enumerate(golden_lines('Demo')):
            guid, path, caller, default_hash, default = line.split(' ', 4)
            if caller.startswith('model:'):
                caller = ('model:"P:/Engine/Templates/Demo/Content/A Model.gltf"#' if number % 2 else 'model:/Project/Other.gltf#') + str(number)
            lines.append(' '.join((guid, path, caller, default_hash, default)))
        self.record('Demo', 'raster', recording(*lines))
        self.record('Blank', 'raster', recording())
        self.assertIn('Demo: material uses: 34 live of 34 recorded, 0 unseen', self.run_step())

    def test_a_missing_or_malformed_recording_and_a_template_with_none_fail(self):
        cases = {'no file': (None, 'wrote no'),
                 'no header': (b'0174a075301c40e59e0251559ceca35f /P standalone 0123456789abcdef {}\n', 'format v1'),
                 'a bad line': (recording('not a use'), 'line 2 is no use')}
        for what, (data, expected) in cases.items():
            with self.subTest(what=what):
                self.gate.material_use_records.clear()
                self.record('Demo', what.replace(' ', '-'), data)
                self.record('Blank', 'raster', recording())
                with self.assertRaises(verify.StepFailed) as failure:
                    self.run_step()
                self.assertIn(expected, str(failure.exception))
        self.gate.material_use_records.clear()
        self.record('Demo', 'raster', recording())
        with self.assertRaises(verify.StepFailed) as failure:
            self.run_step()
        self.assertIn('Blank: no Development capture run in place recorded', str(failure.exception))


class UpdateMaterialUses(unittest.TestCase):
    def test_the_switch_is_refused_with_the_reason_and_runs_nothing(self):
        for argv, reason in ((['--update-material-uses'], 'frozen migration input since M9a: record into another file'),
                             (['--update-material-uses', '--steps=x, y*', '--steps=,(z)'],
                              "--steps runs some of the gate's steps (here 'x', 'y*', '(z)');")):
            with self.subTest(argv=argv):
                stderr = io.StringIO()
                with contextlib.redirect_stderr(stderr), self.assertRaises(SystemExit) as exit_:
                    verify.parse_options(argv)
                self.assertEqual(exit_.exception.code, 2)
                self.assertIn(reason, stderr.getvalue())
        self.assertFalse(hasattr(verify.Gate, 'update_material_uses'))

    def test_steps_still_parse_and_are_refused_beside_the_modes_that_need_every_step(self):
        options = verify.parse_options(['--quick', '--steps=docs name*,lint *', '--steps=Core-Test (Development)'])
        self.assertEqual(verify.Gate(options).only, ['docs name*', 'lint *', 'Core-Test (Development)'])
        for argv in (['--update-goldens', '--steps=x'], ['--record-baselines', '--steps=x']):
            with self.subTest(argv=argv):
                with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                    verify.parse_options(argv)


class StepsNameSteps(unittest.TestCase):
    """Gate.run with --steps: only the steps a pattern names run (and ALWAYS_RUN), and a pattern that names no step of the
    mode fails the run. Gate.step is replaced by one that asks the real selected() and runs nothing; the run directory is
    a temporary one."""

    def run_gate(self, *argv):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        gate = verify.Gate(verify.parse_options(list(argv)))
        gate.run_dir = Path(folder.name) / 'Last'
        gate.logs = gate.run_dir / 'Logs'
        ran = []

        def fake_step(gate_, name, function, *arguments, needs=(), makes=()):
            if not gate_.selected(name):
                gate_.report(name, 'left out', None, '--steps')
                return False
            ran.append(name)
            gate_.report(name, 'ok', 0.0)
            return True
        with mock.patch.object(verify.Gate, 'step', fake_step), mock.patch.object(verify, 'git', lambda *arguments: ''), \
                contextlib.redirect_stdout(io.StringIO()):
            code = gate.run()
        always = [name for name in ran if any(verify.fnmatch.fnmatchcase(name, pattern) for pattern in gate.ALWAYS_RUN)]
        failed = [(name, detail) for name, status, _, detail in gate.results if status == 'FAILED']
        return code, [name for name in ran if name not in always], always, failed

    def test_only_the_named_steps_run_and_every_pattern_named_one(self):
        code, ran, always, failed = self.run_gate('--steps=capture Demo * (Debug),lint pipeline*', '--steps=assets docs --check')
        self.assertEqual((code, failed), (0, []))
        self.assertEqual(ran, ['lint pipeline', 'lint pipeline self-test', 'capture Demo raster (Debug)',
                               'capture Demo path traced (Debug)'])
        self.assertIn('git status', always)
        self.assertIn('build engine (Debug)', always)

    def test_a_pattern_that_names_no_step_of_the_mode_fails_the_run(self):
        # The brief's own spelling: no step is called "captures", and quick mode has no capture at all; a case slip; an
        # exact name holding the comma that separates patterns.
        cases = ((('--quick', '--steps=captures'), ['captures']),
                 (('--quick', '--steps=capture *'), ['capture *']),
                 (('--steps=Lint strings,lint strings',), ['Lint strings']),
                 (('--steps=captures from an empty and a warm DDC, Demo (Debug)',),
                  ['captures from an empty and a warm DDC', 'Demo (Debug)']))
        for argv, unnamed in cases:
            with self.subTest(argv=argv):
                code, _, _, failed = self.run_gate(*argv)
                self.assertEqual(code, 1)
                self.assertEqual([name for name, _ in failed], [f'--steps {pattern!r}' for pattern in unnamed])
                self.assertIn('names no step of the', failed[0][1])

    def test_a_step_the_mode_skips_is_named(self):
        code, ran, _, failed = self.run_gate('--steps=captures with SyncLoadPolicy=Fail')
        self.assertEqual((code, ran, failed), (0, [], []))


class DocsPlaceholders(unittest.TestCase):
    """The docs step fails on any [[ in Docs/Assets.md, naming its line (M9a decision 56)."""

    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        (self.root / 'Core' / 'Source' / 'Assets').mkdir(parents=True)
        (self.root / 'Docs').mkdir()
        (self.root / 'Core' / 'Source' / 'Assets' / 'AssetDiagnosticCodes.h').write_text(
            'inline constexpr DiagnosticCode Load001 = DiagnosticCode("LOAD001");\n', encoding='utf-8')
        self.gate = verify.Gate(verify.parse_options(['--quick']))
        self.log = self.root / 'docs.log'

    def docs(self, text):
        (self.root / 'Docs' / 'Assets.md').write_text(text, encoding='utf-8')
        with mock.patch.object(verify, 'ROOT', self.root), \
                mock.patch.object(verify.Gate, 'assets_json', lambda gate, log, command, code: [{'verb': 'scan'}]):
            return self.gate.docs_coverage(self.log)

    def test_named_verbs_and_codes_with_no_placeholder_pass(self):
        self.assertEqual(self.docs('# Assets\n`scan` and LOAD001; a list [ [1] ] and a link [x](y)\n'),
                         '1 verbs and 1 codes named, no [[ placeholder')

    def test_a_placeholder_fails_naming_its_line(self):
        with self.assertRaises(verify.StepFailed) as failure:
            self.docs('# Assets\n`scan` and LOAD001\n\nThe first start took [[orchestrator: ms]] ms.\n')
        self.assertIn("holds 1 [[ placeholder(s): line 4 ('The first start took [[orchestrator: ms]] ms.')", str(failure.exception))
        self.assertIn('Docs/Assets.md:4:', self.log.read_text(encoding='utf-8'))

    def test_a_placeholder_and_a_missing_code_are_both_named(self):
        with self.assertRaises(verify.StepFailed) as failure:
            self.docs('`scan` [[x]]\n')
        self.assertIn('does not name the code LOAD001', str(failure.exception))
        self.assertIn('line 1', str(failure.exception))

    def test_the_line_numbers_of_every_placeholder(self):
        self.assertEqual(verify.Gate.docs_placeholders('a\n[[b]]\nc [[d\n'), [(2, '[[b]]'), (3, 'c [[d')])


NIGHTLY_PATTERNS = tuple(verify.NIGHTLY_REGISTRY_FILTER.split(':'))
# Every pattern the Core-Test step checks: a listing of all of them is one where nothing is missing.
LISTED_PATTERNS = (*verify.REGISTRY_GATE_TESTS, *NIGHTLY_PATTERNS)


def listing_of(patterns=LISTED_PATTERNS, drop=(), disable=()):
    """A --gtest_list_tests listing with one test per pattern ('*' as X, '?' as Y), as Core-Test prints it: the patterns
    in Drop left out, those in Disable with their test named DISABLED_."""
    suites = {}
    for pattern in patterns:
        if pattern in drop:
            continue
        suite, _, test = pattern.replace('*', 'X').replace('?', 'Y').partition('.')
        suites.setdefault(suite, []).append(('DISABLED_' if pattern in disable else '') + test)
    return ''.join(f'{suite}.\n' + ''.join(f'  {test}\n' for test in tests) for suite, tests in suites.items())


class GateListWhenATestFailed(unittest.TestCase):
    """The Core-Test step checks REGISTRY_GATE_TESTS and NIGHTLY_REGISTRY_FILTER whether or not the suite passed (M9a
    decision 56, N8's request; the brief's gate-list hygiene), against one listing of the executable's tests; a listing
    that fails is named once."""

    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.binaries = Path(folder.name)
        (self.binaries / 'Core-Test-Development-Default.exe').write_bytes(b'')
        self.gate = verify.Gate(verify.parse_options(['--quick']))
        self.log = self.binaries / 'core-test.log'

    def core_test(self, code, output, listing=None, listing_code=0):
        """Core-Test's step with the suite's run answering Code and Output, and its listing Listing (by default every
        pattern named) and ListingCode; returns (the detail or StepFailed, the listing command lines)."""
        listings = []

        def fake_run(command, log, **_):
            if '--gtest_list_tests' in command:
                listings.append(command)
                Path(log).write_text(listing_of() if listing is None else listing, encoding='utf-8')
                return listing_code, 0.5
            Path(log).write_text(output, encoding='utf-8')
            return code, 1.0
        # env_for would make a user-data directory under the tree's Local/Verify/Last: none is needed here.
        with mock.patch.object(verify, 'BINARIES', self.binaries), mock.patch.object(verify, 'run', fake_run), \
                mock.patch.object(verify.Gate, 'env_for', lambda gate, log: {}):
            try:
                return self.gate.core_test(self.log, 'Development'), listings
            except verify.StepFailed as failure:
                return failure, listings

    def test_a_failing_suite_also_names_the_gate_tests_it_lost(self):
        result, listings = self.core_test(1, '[  PASSED  ] 10 tests.\n[  FAILED  ] 1 test, listed below:\n[  FAILED  ] A.B\n',
                                          listing_of(drop={'MaterialTypeTest.*'}))
        self.assertIsInstance(result, verify.StepFailed)
        self.assertEqual(len(listings), 1)
        self.assertTrue(str(result).startswith('10 passed, 1 failed: '), str(result))
        self.assertIn('A.B', str(result))
        self.assertTrue(str(result).endswith("; the gate's tests are missing or disabled: MaterialTypeTest.*"), str(result))

    def test_a_timed_out_suite_is_listed_too(self):
        result, listings = self.core_test(None, '', listing_of(drop={'CoreSchemaLockTest.*'}))
        self.assertEqual(len(listings), 1)
        self.assertTrue(str(result).startswith('timed out; '))
        self.assertIn('missing or disabled: CoreSchemaLockTest.*', str(result))

    def test_a_failing_suite_with_every_gate_test_says_only_what_failed(self):
        result, listings = self.core_test(1, '[  FAILED  ] 1 test, listed below:\n[  FAILED  ] A.B\n')
        self.assertEqual(len(listings), 1)
        self.assertTrue(str(result).startswith('0 passed, 1 failed: '), str(result))
        self.assertNotIn(';', str(result))

    def test_a_passing_suite_fails_on_a_lost_or_disabled_gate_test_and_passes_without(self):
        gate = "; the gate's tests are missing or disabled: "
        nightly = "; the nightly's benchmark patterns name no test: {} (NIGHTLY_REGISTRY_FILTER)"
        for listing, lost in ((listing_of(drop={'WarpBackendTest.*', 'DeterministicStreaming.*'}),
                               gate + 'DeterministicStreaming.*, WarpBackendTest.*'),
                              (listing_of(disable={'CookedLayoutTest.*'}), gate + 'CookedLayoutTest.*'),
                              (listing_of(drop={'AnalyzeBenchmarkTest.*', 'TextureKernelTest.DISABLED_LinearToSrgbTableEqualsPowForEveryFloat'}),
                               nightly.format('AnalyzeBenchmarkTest.*, TextureKernelTest.DISABLED_LinearToSrgbTableEqualsPowForEveryFloat')),
                              ('', gate + ', '.join(verify.REGISTRY_GATE_TESTS) + nightly.format(', '.join(NIGHTLY_PATTERNS)))):
            with self.subTest(lost=lost[:80]):
                result, _ = self.core_test(0, '[  PASSED  ] 10 tests.\n', listing)
                self.assertEqual(str(result), f'10 passed{lost}')
        result, listings = self.core_test(0, '[  PASSED  ] 10 tests.\n')
        self.assertEqual(result, '10 passed')
        self.assertEqual(listings, [[self.binaries / 'Core-Test-Development-Default.exe', '--gtest_list_tests']])

    def test_a_suite_that_cannot_start_is_listed_once_and_blames_no_pattern(self):
        # A DLL not found (0xC0000135) or a crash in a static initializer fails the listing as it failed the suite; a
        # deadlock there times it out. Either is one problem, after one listing, not one per gate pattern.
        for listing_code, said in ((-1073741515, 'exit code -1073741515'), (None, f'timed out after {verify.LIST_TIMEOUT} s')):
            with self.subTest(listing_code=listing_code):
                result, listings = self.core_test(None if listing_code is None else listing_code, '', '', listing_code)
                self.assertEqual(len(listings), 1)
                self.assertIn(f'; its test list could not be read (--gtest_list_tests: {said}; ', str(result))
                self.assertNotIn('missing or disabled', str(result))
                self.assertFalse([pattern for pattern in LISTED_PATTERNS if pattern in str(result)], str(result))

    def test_a_lost_nightly_benchmark_fails_the_step_whether_or_not_the_suite_passed(self):
        # A stage's piece renames a benchmark NIGHTLY_REGISTRY_FILTER names: the stage's gate fails, not the nightly.
        for code, output in ((0, '[  PASSED  ] 10 tests.\n'), (1, '[  FAILED  ] 1 test, listed below:\n[  FAILED  ] A.B\n')):
            with self.subTest(code=code):
                result, listings = self.core_test(code, output, listing_of(drop={'TextureStreamingBenchmarkTest.SixtyFourCooked*'}))
                self.assertEqual(len(listings), 1)
                self.assertIsInstance(result, verify.StepFailed)
                self.assertTrue(str(result).endswith("; the nightly's benchmark patterns name no test: "
                                                     "TextureStreamingBenchmarkTest.SixtyFourCooked* (NIGHTLY_REGISTRY_FILTER)"),
                                str(result))
                self.assertNotIn('missing or disabled', str(result))

    def test_a_disabled_nightly_benchmark_counts_as_named(self):
        # The nightly runs DISABLED_ benchmarks (--gtest_also_run_disabled_tests); only the gate's own tests must be enabled.
        result, _ = self.core_test(0, '[  PASSED  ] 10 tests.\n', listing_of(disable={'AnalyzeBenchmarkTest.*', 'RulesScan.*Budget*'}))
        self.assertEqual(result, '10 passed')


class GtestNames(unittest.TestCase):
    """The listing's names, GoogleTest's filter match and its disabled rule, as the gate-list check applies them."""

    def test_names_of_plain_typed_and_parameterized_tests(self):
        listing = ('$ Core-Test.exe --gtest_list_tests\nA.\n  B\n  DISABLED_C\nTyped/0.  # TypeParam = int\n  D\n'
                   'Prefix/Param.\n  E/0  # GetParam() = 1\n# exit code 0 after 0.5 s\n')
        self.assertEqual(verify.Gate.test_names(listing), ['A.B', 'A.DISABLED_C', 'Typed/0.D', 'Prefix/Param.E/0'])

    def test_the_filter_match(self):
        match = lambda pattern, name: bool(verify.Gate.gtest_pattern(pattern).fullmatch(name))  # noqa: E731
        self.assertTrue(match('DocumentGatherBenchmark.FiveThousandRowTable*', 'DocumentGatherBenchmark.FiveThousandRowTableX'))
        self.assertTrue(match('SnapshotTest.*AndJournal*', 'SnapshotTest.SnapshotAndJournalMeetTheirBudgets'))
        self.assertTrue(match('A.B?', 'A.B1'))
        self.assertFalse(match('A.B?', 'A.B'))
        self.assertFalse(match('A.B', 'A.BC'))
        self.assertFalse(match('A.B', 'XA.B'))
        self.assertFalse(match('A.[B]', 'A.B'))
        self.assertTrue(match('A.[B]', 'A.[B]'))
        self.assertFalse(match('A.B', 'AxB'))

    def test_the_disabled_rule(self):
        for name, disabled in (('A.B', False), ('A.DISABLED_B', True), ('DISABLED_A.B', True), ('P/DISABLED_A.B/0', True),
                               ('A.B/DISABLED_0', True), ('A.NOT_DISABLED_B', False)):
            with self.subTest(name=name):
                self.assertEqual(verify.Gate.gtest_disabled(name), disabled)


class FrtBatForwardsSteps(unittest.TestCase):
    """FRT.bat verify (Premake/tools.lua) hands every --steps=<patterns> to Verify.py whole. With --update-material-uses,
    which Verify.py refuses whatever comes with it, the refusal names --steps only when --steps arrived, with the patterns
    it got: one split at its space stops argparse earlier, at an unrecognized argument, all dropped leave the
    frozen-goldens refusal, and one dropped or altered (only the last forwarded, a caret left in) changes the patterns
    named. Every outcome runs nothing - the test first checks, in this process, that this Verify.py refuses both command
    lines, so that it never starts a run that would build, start the engine and record."""

    def frt_verify(self, *arguments):
        for argv in (list(arguments), [argument for argument in arguments if not argument.startswith('--steps')]):
            with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit, msg=f'{argv} would run'):
                verify.parse_options(argv)
        # As Verify runs FRT.bat (run): the batch file itself, which Windows starts through cmd.exe.
        process = subprocess.run([str(verify.FRT), 'verify', *arguments], cwd=verify.ROOT, stdin=subprocess.DEVNULL,
                                 stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=120)
        return process.returncode, process.stdout.decode('utf-8', errors='replace')

    def test_steps_reach_verify_whole(self):
        if not verify.FRT.is_file() or os.name != 'nt':
            self.skipTest('no FRT.bat')
        # Spaces, '*', parentheses, a second '=' and a ':' (step names hold them all), the option given twice and a comma.
        code, output = self.frt_verify('--update-material-uses', '--steps=capture Demo (Debug)*',
                                       '--steps=lint *,captures with -Ddc:Verify=100 (*)')
        self.assertNotEqual(code, 0)
        self.assertNotIn('unrecognized arguments', output)
        # Every pattern as given, in order, and nothing else: only the last --steps, a pattern cut at a space or a caret
        # left in reads otherwise.
        self.assertIn("--steps runs some of the gate's steps (here 'capture Demo (Debug)*', 'lint *', "
                      "'captures with -Ddc:Verify=100 (*)');", output)

    def test_update_material_uses_is_refused_through_frt_bat(self):
        if not verify.FRT.is_file() or os.name != 'nt':
            self.skipTest('no FRT.bat')
        code, output = self.frt_verify('--update-material-uses')
        self.assertNotEqual(code, 0)
        self.assertIn('frozen migration input since M9a: record into another file', output)


class OwnerRestart(unittest.TestCase):
    """Gate.owner_restart (M8 decision 25) over the two owner starts' builds lines, the editor's runs replaced: start 1,
    its BuildState.log deleted, finds every step it serves in the DDC once, exactly the served count of DDC hits, and
    appends an entry for each and for each step built only as their upstream (TEMPLATE_UPSTREAM_STEPS); a state hit there
    is only a second serving, on the main thread, of an entry start 1 appended itself (a step planned before one of the
    run's registry commits is planned again at its next Ensure: M9a's oldest-plan rule), never a hit on state that survived
    the deletion, which takes a served step's DDC hit away (and no DDC hit of a step outside the count stands in for it) or
    an upstream's append. The builds lines carry the Translate counts R9b's switch adds (M9a decision 44), which the
    pattern before it does not read; since the switch the served steps hold the template's Model and Mesh steps
    (TEMPLATE_MODEL_STEPS), and the counts are checked against the template's sources."""

    SERVED = verify.Gate.template_builds(verify.SCRATCH_TEMPLATE) + verify.ENGINE_FONTS
    UPSTREAMS = verify.TEMPLATE_UPSTREAM_STEPS[verify.SCRATCH_TEMPLATE]

    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.project_dir = Path(folder.name) / verify.SCRATCH_NAME
        self.state_log = self.project_dir / verify.BUILD_STATE_LOG
        self.state_log.parent.mkdir(parents=True)
        self.state_log.write_bytes(b'')
        self.gate = verify.Gate(verify.parse_options(['--quick']))
        self.log = Path(folder.name) / 'smoke.log'

    def restart(self, start_1, start_2):
        """owner_restart with each start's builds line (run, DDC hits, state hits, main-thread state hits, appends, images
        decoded; 0 translated and 0 imports) as given, each start closing through its window (start 1 writing the log
        again); returns the detail text or the StepFailed."""
        starts = iter((start_1, start_2))

        def fake_run(command, log, **_):
            run_count, ddc_hits, state_hits, main_thread, appends, decoded = next(starts)
            with open(log, 'a', encoding='utf-8') as out:
                out.write(f"[game] module '{verify.SCRATCH_NAME}' loaded\n"
                          '[smoke]   ok    owner restart: idle at frame 22; closing through its window (WM_CLOSE)\n'
                          f'[assets] builds: {run_count} run, {ddc_hits} ddc hits, {state_hits} state hits ({main_thread} main thread), '
                          f'{appends} state appends, {decoded} images decoded, 0 translated, 0 imports\n')
            self.state_log.write_bytes(b'')
            return 0, 1.6
        with mock.patch.object(verify, 'run', fake_run), mock.patch.object(verify, 'engine_startup', lambda: None):
            try:
                return self.gate.owner_restart(self.log, {}, 'Development', self.project_dir / f'{verify.SCRATCH_NAME}.frtproject',
                                               self.project_dir, self.project_dir.parent / 'Shaders', self.project_dir.parent)
            except verify.StepFailed as failure:
                return failure

    def warm(self):
        """Start 2 over the entries start 1 appended: every one a main-thread state hit."""
        return 0, 0, self.SERVED + self.UPSTREAMS, self.SERVED + self.UPSTREAMS, 0, 0

    def test_a_start_1_with_no_state_hit_passes(self):
        result = self.restart((0, self.SERVED, 0, 0, self.SERVED + self.UPSTREAMS, 0), self.warm())
        self.assertIsInstance(result, str, str(result))
        self.assertIn(f'0 run, {self.SERVED} DDC hits, 0 state hits on entries it appended, {self.SERVED + self.UPSTREAMS} state appends',
                      result)

    def test_a_second_serving_of_an_entry_start_1_appended_passes(self):
        # The stage-3 gate's start 1 (2ce29430): an engine font planned before the initial scan's registry commit and
        # committed after it, planned again and found current on the main thread; every served step still a DDC hit.
        result = self.restart((0, self.SERVED, 1, 1, self.SERVED + self.UPSTREAMS, 0), self.warm())
        self.assertIsInstance(result, str, str(result))
        self.assertIn(f'0 run, {self.SERVED} DDC hits, 1 state hits on entries it appended, {self.SERVED + self.UPSTREAMS} state appends',
                      result)

    def test_an_upstream_run_anew_after_a_registry_commit_passes(self):
        # An upstream needed by a step planned after the scan's commit runs anew instead of riding the run planned before
        # it: one more append, in no counter (f69b95f0).
        result = self.restart((0, self.SERVED, 0, 0, self.SERVED + self.UPSTREAMS + 1, 0), self.warm())
        self.assertIsInstance(result, str, str(result))

    def test_a_hit_on_an_entry_start_1_did_not_append_fails(self):
        # A step served from state that survived the deletion has no DDC hit and no append of start 1's.
        result = self.restart((0, self.SERVED - 1, 1, 1, self.SERVED - 1 + self.UPSTREAMS, 0), self.warm())
        self.assertIsInstance(result, verify.StepFailed)
        self.assertIn(f'owner start 1 without a BuildState.log: 0 run, {self.SERVED - 1} DDC hits, 1 state hits (1 on the main thread)',
                      str(result))
        self.assertIn(f'exactly {self.SERVED} DDC hits', str(result))

    def test_surplus_ddc_hits_do_not_stand_in_for_a_hit_on_surviving_state(self):
        # The review of C9's fix: three more requested steps served from the DDC (R9b's models, say) and a font served from
        # state that survived the deletion still come to at least the count; the exact count fails them.
        result = self.restart((0, self.SERVED - 1 + 3, 1, 1, self.SERVED - 1 + 3 + self.UPSTREAMS, 0), self.warm())
        self.assertIsInstance(result, verify.StepFailed)
        self.assertIn(f'{self.SERVED + 2} DDC hits, 1 state hits (1 on the main thread)', str(result))
        self.assertIn(f'exactly {self.SERVED} DDC hits', str(result))

    def test_a_requested_step_beyond_the_count_fails(self):
        # A step the template loads that the count leaves out fails the run until it joins the count, derived.
        result = self.restart((0, self.SERVED + 1, 0, 0, self.SERVED + 1 + self.UPSTREAMS, 0), self.warm())
        self.assertIsInstance(result, verify.StepFailed)
        self.assertIn(f'exactly {self.SERVED} DDC hits', str(result))

    def test_an_upstream_served_from_surviving_state_fails(self):
        # Its dependent's worker finds the surviving entry current, which no counter counts, and start 1 appends nothing
        # for it: one append short.
        result = self.restart((0, self.SERVED, 0, 0, self.SERVED + self.UPSTREAMS - 1, 0), self.warm())
        self.assertIsInstance(result, verify.StepFailed)
        self.assertIn(f'{self.SERVED + self.UPSTREAMS - 1} state appends', str(result))
        self.assertIn(f'at least {self.SERVED + self.UPSTREAMS} appends', str(result))

    def test_a_worker_state_hit_in_start_1_fails(self):
        result = self.restart((0, self.SERVED, 1, 0, self.SERVED + self.UPSTREAMS, 0), self.warm())
        self.assertIsInstance(result, verify.StepFailed)
        self.assertIn('1 state hits (0 on the main thread)', str(result))

    def test_models_and_meshes_served_from_surviving_state_fail(self):
        # R9b's switch (stage 4): the template's Model and Mesh steps are requested steps, each a DDC hit of start 1's. A start
        # 1 with only the old runtime's DDC hits (its materials, data, textures and the fonts: Demo's 111) and the model and
        # mesh steps found current on the main thread, from entries that survived the deletion, fails.
        name = verify.SCRATCH_TEMPLATE
        before = verify.TEMPLATE_MATERIALS[name] + verify.TEMPLATE_DATA[name] + verify.TEMPLATE_TEXTURES[name] + verify.ENGINE_FONTS
        steps = verify.TEMPLATE_MODEL_STEPS[name]
        self.assertGreater(steps, 0)
        result = self.restart((0, before, steps, steps, before + self.UPSTREAMS, 0), self.warm())
        self.assertIsInstance(result, verify.StepFailed)
        self.assertIn(f'{before} DDC hits, {steps} state hits ({steps} on the main thread)', str(result))
        self.assertIn(f'exactly {before + steps} DDC hits', str(result))

    def test_the_counts_follow_the_game_modules_and_the_registry_goldens(self):
        """TEMPLATE_GLTF_MODELS, TEMPLATE_MODEL_STEPS and TEMPLATE_UPSTREAM_STEPS as each template's sources give them,
        never a run: the FRT_ASSET constants its BuildWorld preloads (Templates/<T>/Source/<T>Game.cpp) and its records in
        Core-Test/Assets/Golden/Registry-<T>.txt. A preloaded glTF is the Model step of its record, and each Hard own-file
        edge of that record one more requested step (its mesh:#flat; a material: label no Remap replaces), while a Remap
        edge's target is a document the model loads instead. The documents loaded (Remap targets, preloaded .frt files)
        name their bases, each a step built only as an upstream, which must be no step the world loads (the owner
        restart's exact count rests on it), and every glTF record whose intermediate is read - a loaded model's, a base's -
        is one Translate step built only as an upstream."""
        constant = re.compile(r'constexpr assets::SAssetRefConst (\w+) = FRT_ASSET\("[0-9a-f]{32}", "([^"]+)"\);')
        edge = re.compile(r'^    edge (?:\{[0-9a-f]{32}\} )?(\S+) sub=([0-9a-f]{16}) flags=(\S+) field=(\S+)')
        for name in verify.TEMPLATES:
            source = (verify.ROOT / 'Templates' / name / 'Source' / f'{name}Game.cpp').read_text(encoding='utf-8')
            paths = dict(constant.findall(source))
            preload = re.search(r'Preload\(\{([^}]*)\}\)', source)
            self.assertIsNotNone(preload, name)
            loaded = [paths[ref.strip()] for ref in preload.group(1).split(',') if ref.strip()]
            edges = {}
            current = None
            for line in (verify.GOLDEN_DIR / f'Registry-{name}.txt').read_text(encoding='utf-8').splitlines():
                if line.startswith('  file '):
                    current = line.split()[1]
                    edges[current] = []
                elif current is not None and (match := edge.match(line)):
                    edges[current].append(match.groups())
            whole = '0' * 16
            models = [path for path in loaded if path.endswith('.gltf')]
            documents = {path for path in loaded if path.endswith('.frt')}
            requested = {(model, whole) for model in models}
            for model in models:
                for target, sub, flags, field in edges[model]:
                    if 'Hard' in flags.split('|'):
                        if field.startswith('SubAssets.Remap.'):
                            documents.add(target)
                        else:
                            requested.add((target.split('#')[0], sub))
            steps = len(requested)
            requested |= {(document, whole) for document in documents}
            bases = {(target, sub) for document in documents for target, sub, _, field in edges[document] if field == 'base'}
            self.assertFalse(bases & requested, f'{name}: a base is also a step the world loads')
            translated = set(models) | {target for target, _ in bases if target.endswith('.gltf')}
            self.assertEqual(verify.TEMPLATE_GLTF_MODELS[name], len(models), name)
            self.assertEqual(verify.TEMPLATE_MODEL_STEPS[name], steps, name)
            self.assertEqual(verify.TEMPLATE_UPSTREAM_STEPS[name], len(bases) + len(translated), name)


class PackagedModels(unittest.TestCase):
    """The package step's M9a checks (decision 38, piece R9b) over a package directory this test writes and a cook report
    it gives, FRT.bat package replaced: the cook converted BASE_COOKED, COOK_TEXTURES for a target with a renderer and the
    template's COOK_MODELS_AND_MESHES (check_package_materials), no .gltf, .glb or .bin is in the package but the cooked
    registry, and the report lists as many cooked models as meshes, COOK_MODELS_AND_MESHES in all, each with its chunk at its
    loose path (check_package_models); a packaged run's geometry line shows imports 0 and, with a renderer, one cooked mesh per glTF
    model the world loads (check_packaged_geometry); and COOK_MODELS_AND_MESHES is each template's registry golden's count."""

    NAME = 'Demo'
    TARGET = 'Win64-D3D12'

    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.output = Path(folder.name) / self.NAME
        self.gate = verify.Gate(verify.parse_options(['--quick']))
        self.pairs = verify.COOK_MODELS_AND_MESHES[self.NAME] // 2
        self.assertGreater(self.pairs, 0)
        self.assets = []
        for index in range(self.pairs):
            for kind, label in (('frt.Model', ''), ('frt.Mesh', '#mesh:#flat')):
                asset_id = f'{len(self.assets) + 1:016x}'
                self.assets.append({'assetType': kind, 'id': asset_id, 'path': f'/Project/Models/M{index}/M{index}.gltf{label}'})
                self.write(f'Content/Chunks/{asset_id[:2]}/{asset_id}.chunk')
        self.write(str(verify.COOKED_REGISTRY_FILE))

    def write(self, relative):
        path = self.output / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(b'\0')

    def cook(self, count, target=TARGET):
        return verify.Gate.COOK_LINE.search(f'cooked {count} asset(s) for {target} into X in 1.25 s: 1 chunk-file bytes; built {count}, hit 0')

    def models(self, assets=None):
        report = {'assetList': self.assets if assets is None else assets}
        with mock.patch.object(verify.Gate, 'cook_report', staticmethod(lambda name, target: (Path('CookReport.json'), report))):
            try:
                return self.gate.check_package_models(self.output, self.NAME, self.cook(len(self.assets)))
            except verify.StepFailed as failure:
                return failure

    def test_cooked_models_and_meshes_with_their_chunks_and_only_the_cooked_registry_pass(self):
        result = self.models()
        self.assertNotIsInstance(result, verify.StepFailed, result)
        self.assertIn(f'{self.pairs} model(s) and {self.pairs} mesh(es) cooked', result)

    def test_a_model_source_or_companion_buffer_anywhere_in_the_package_fails(self):
        for stray in ('Content/Models/Duck/Duck.gltf', 'Content/Models/Duck/Duck0.bin', 'Content/Models/Fox/Fox.GLB', 'AssetRegistry.bin',
                      'Engine/Content/Fonts/stray.bin'):
            with self.subTest(stray=stray):
                self.write(stray)
                result = self.models()
                (self.output / stray).unlink()
                self.assertIsInstance(result, verify.StepFailed)
                self.assertIn('model source(s) or companion buffer(s) in the package', str(result))
                self.assertIn(str(Path(stray)), str(result))

    def test_a_report_other_than_one_mesh_per_model_or_a_model_without_its_chunk_fails(self):
        meshes = [asset for asset in self.assets if asset['assetType'] == 'frt.Mesh']
        models = [asset for asset in self.assets if asset['assetType'] == 'frt.Model']
        for what, assets in (('a mesh missing', self.assets[:-1]), ('a mesh for a model', models + meshes[:-1] + models[:1]),
                             ('no model or mesh', [])):
            with self.subTest(what=what):
                self.assertIsInstance(self.models(assets), verify.StepFailed)
        chunk = next((self.output / 'Content' / 'Chunks').rglob(f'{models[0]["id"]}.chunk'))
        chunk.unlink()
        result = self.models()
        self.assertIsInstance(result, verify.StepFailed)
        self.assertIn(f'without its chunk file in the package, e.g. {models[0]["path"]}', str(result))

    def test_a_chunk_file_of_the_right_name_outside_its_loose_path_fails(self):
        """A packaged run opens a cooked asset's chunk at Content/Chunks/<aa>/<id>.chunk alone (CLooseChunkSource): a mesh's
        chunk moved to another directory keeps every count and name the package holds, and still fails, naming that path."""
        mesh = next(asset for asset in self.assets if asset['assetType'] == 'frt.Mesh')
        loose = f'Content/Chunks/{mesh["id"][:2]}/{mesh["id"]}.chunk'
        self.assertEqual(verify.Gate.loose_chunk_path(mesh['id'].upper()), loose)
        home = self.output / loose
        self.assertTrue(home.is_file())
        for elsewhere in ('Content/Chunks/ff', 'Content/Chunks', 'Content', 'Content/Models/M0'):
            with self.subTest(elsewhere=elsewhere):
                self.assertNotEqual(f'{elsewhere}/{home.name}', loose)
                moved = self.output / elsewhere / home.name
                moved.parent.mkdir(parents=True, exist_ok=True)
                home.replace(moved)
                result = self.models()
                moved.replace(home)
                self.assertIsInstance(result, verify.StepFailed)
                self.assertIn(f'without its chunk file in the package, e.g. {mesh["path"]} (no {loose})', str(result))
        self.assertNotIsInstance(self.models(), verify.StepFailed, 'back at its loose path')

    def test_the_cooks_count_holds_the_models_and_meshes_for_both_targets(self):
        self.output.mkdir(parents=True, exist_ok=True)
        for target in verify.COOK_TARGETS:
            textures = verify.COOK_TEXTURES[self.NAME] if target in verify.TEXTURE_COOK_TARGETS else 0
            base = verify.BASE_COOKED[(self.NAME, target)] + textures
            with self.subTest(target=target):
                detail = self.gate.check_package_materials(self.output, self.NAME, self.cook(base + 2 * self.pairs, target))
                self.assertIn(f'{2 * self.pairs} models and meshes', detail)
                with self.assertRaises(verify.StepFailed) as failure:
                    self.gate.check_package_materials(self.output, self.NAME, self.cook(base, target))
                self.assertIn('(COOK_MODELS_AND_MESHES)', str(failure.exception))

    def test_a_packaged_run_that_imported_or_used_another_count_of_cooked_meshes_fails(self):
        def line(cooked, imports):
            return (f'[assets] geometry: used {cooked + 7} (cooked {cooked}, transient 7), published {cooked + 7}, replaced 0, released 0, '
                    f'uploaded 9.5 MiB, wait 1.2 ms total, 0.4 ms max, blas built {cooked + 7} (cooked {cooked}), compacted 10, blas 3.1 MiB, '
                    f'imports {imports}, heaps 1 (16.0 MiB placed)\n')
        models = verify.TEMPLATE_GLTF_MODELS[self.NAME]
        self.assertIn('imports 0', self.gate.check_packaged_geometry(line(models, 0), 'log', self.NAME, renderer=True))
        self.assertIn('cooked 0', self.gate.check_packaged_geometry(line(0, 0), 'log', self.NAME, renderer=False))
        for cooked, imports, renderer, expected in ((models, 1, True, 'imports 1, not 0'), (models - 1, 0, True, f'cooked {models - 1}, not {models}'),
                                                    (models, 0, False, f'cooked {models}, not 0')):
            with self.subTest(cooked=cooked, imports=imports, renderer=renderer):
                with self.assertRaises(verify.StepFailed) as failure:
                    self.gate.check_packaged_geometry(line(cooked, imports), 'log', self.NAME, renderer=renderer)
                self.assertIn(expected, str(failure.exception))
        with self.assertRaises(verify.StepFailed):
            self.gate.check_packaged_geometry('[assets] exit: released 0 game payloads, 0 leaked\n', 'log', self.NAME, renderer=True)

    def test_the_count_follows_the_registry_goldens(self):
        """COOK_MODELS_AND_MESHES from each template's Core-Test/Assets/Golden/Registry-<T>.txt, never a run: every frt.Model
        record the cook converts (cook=Auto) and its mesh:#flat sub-entry, the one mesh the Mesh builder makes of it."""
        record = re.compile(r'^    record guid=[0-9a-f]{32} type=(\S+) importer=\S+ status=\S+ stamp=[0-9a-f]+ cook=(\S+)')
        for name in verify.TEMPLATES:
            count, kind = 0, None
            for line in (verify.GOLDEN_DIR / f'Registry-{name}.txt').read_text(encoding='utf-8').splitlines():
                if match := record.match(line):
                    kind = match.group(1) if match.group(2) == 'Auto' else None
                    count += kind == 'frt.Model'
                elif line.startswith('    sub mesh:#flat ') and kind == 'frt.Model':
                    count += 1
                elif line.startswith('  file '):
                    kind = None
            self.assertEqual(verify.COOK_MODELS_AND_MESHES[name], count, name)


if __name__ == '__main__':
    result = unittest.main(exit=False, verbosity=1).result
    count = result.testsRun
    if result.wasSuccessful():
        print(f'verify self-test: {count} tests passed')
        sys.exit(0)
    sys.exit(1)
