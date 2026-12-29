"""Unit tests of Tools/Verify/Verify.py's own checks, where they can run without a build: the docs step's [[
placeholder check, the Core-Test step's gate-list check when a test failed, the command lines it refuses, the steps --steps
selects (a pattern that names none fails the run), FRT.bat verify's forwarding of --steps (M9a decision 56), the owner restart's builds lines (M8 decision 25) and the package step's cooked models and meshes (M9a
decision 38), and V9's M9a checks: the templates' model, mesh and transient counts against their sources, the smoke test's
mesh contents against MeshKernel-Demo.txt, the GpuGeometry pool's exit and first-idle lines, the module reload lines (the
smoke test's and the launcher step's), play shares handles, the inspector's base: line, the scratch copy's model lines, and
the nightly's per-cook Translate counts and mesh determinism pass (the mesh assets counted apart from their Translate steps);
and V9's refix: a packaged capture's geometry line (exact, imports 0), the headless host's run over a warm DDC, the module
reloads' builds, and the raw Content/ a package of the headless cook would copy; and M9c's (piece V): every template host's and
AssetTool summary's tools counters (located 0, started 0), the scratch copy's DCC stage (the notice without Blender, the .blend part
and its one make_fixtures.py run with it, Steam's state), the smoke's DCC lines against dcc.json, and the determinism check of a
.blend (its two outcomes and a malformed third), with Tools/Verify/DccFixturesTest.py's cases of the Python DCC writers; and every
editor and game run's synchronous loads (its line, the step that asks for every run's, which runs each step makes), and a
package's answers to queries beside the project's. No Core-Test, editor or game process runs: the steps run on files this test writes, with Verify's process
runner or its step runner replaced where a step would start one, except the forwarding case, which runs FRT.bat verify
(Premake, then Verify.py, which refuses before it runs anything). Verify runs it in every mode (the 'verify self-test'
step).

    python -I Tools/Verify/VerifyTest.py

Standard library only.
"""
import ast
import contextlib
import io
import json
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


def sync_loads_line(*phases, gameplay=0):
    """The asset stage's teardown line of a run whose loading phases of these names (BuildWorld alone when none is given)
    requested something."""
    phases = phases or ('BuildWorld',)
    return f'[assets] sync loads: gameplay {gameplay}, phases {len(phases)} in 12.3 ms ({", ".join(phases)})\n'


class ParseOptions(unittest.TestCase):
    def test_steps_still_parse_and_are_refused_beside_the_modes_that_need_every_step(self):
        options = verify.parse_options(['--quick', '--steps=docs name*,lint *', '--steps=Core-Test (Development)'])
        self.assertEqual(verify.Gate(options).only, ['docs name*', 'lint *', 'Core-Test (Development)'])
        for argv in (['--update-goldens', '--steps=x'], ['--record-baselines', '--steps=x']):
            with self.subTest(argv=argv):
                with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                    verify.parse_options(argv)

    def test_a_tolerance_no_capture_can_pass_under_is_refused(self):
        self.assertEqual(verify.parse_options(['--pt-tolerance=0']).pt_tolerance, 0.0)
        for value in ('-1', 'nan'):
            with self.subTest(value=value):
                stderr = io.StringIO()
                with contextlib.redirect_stderr(stderr), self.assertRaises(SystemExit) as exit_:
                    verify.parse_options([f'--pt-tolerance={value}'])
                self.assertEqual(exit_.exception.code, 2)
                self.assertIn(f'--pt-tolerance: {value} is no relative RMSE', stderr.getvalue())

    def test_the_material_use_goldens_have_no_switch(self):
        # They are frozen migration input and nothing can record them again.
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
            verify.parse_options(['--update-material-uses'])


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
        self.declared = {}

        def fake_step(gate_, name, function, *arguments, needs=(), makes=(), runs=()):
            if not gate_.selected(name):
                gate_.report(name, 'left out', None, '--steps')
                return False
            ran.append(name)
            if runs:
                self.declared[name] = list(runs)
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

    def test_an_earlier_run_s_log_that_something_holds_open_is_emptied_and_one_that_cannot_be_fails_the_run(self):
        def leave(gate):
            for name in ('Logs/01-build.log', 'Logs/02-smoke.log', 'Captures/Shot.pfm'):
                (gate.run_dir / name).parent.mkdir(parents=True, exist_ok=True)
                (gate.run_dir / name).write_text(sync_loads_line(), encoding='utf-8')
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        gate = verify.Gate(verify.parse_options(['--quick']))
        gate.run_dir = Path(folder.name) / 'Last'
        gate.logs = gate.run_dir / 'Logs'
        leave(gate)
        log = gate.logs / '01-build.log'
        with open(log, 'ab'):   # as mspdbsrv holds it: shared for reading and writing, not for deletion
            gate.empty_run_dir()
            self.assertEqual([(path.name, path.stat().st_size) for path in gate.run_dir.rglob('*') if path.is_file()], [(log.name, 0)])
        gate.empty_run_dir()
        self.assertFalse(gate.run_dir.exists())
        gate.empty_run_dir()   # nothing to remove

        def in_use(gate_):
            raise PermissionError(13, 'Permission denied', str(log))
        output = io.StringIO()
        with mock.patch.object(verify.Gate, 'empty_run_dir', in_use), mock.patch.object(verify.Gate, 'step') as step, contextlib.redirect_stdout(output):
            self.assertEqual(gate.run(), 1)
        step.assert_not_called()
        self.assertIn('01-build.log', output.getvalue())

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

    def test_the_style_of_every_file_and_of_the_branch_s_names_is_in_every_mode(self):
        for mode in ([], ['--quick']):
            code, ran, _, failed = self.run_gate(*mode, '--steps=lint style*')
            self.assertEqual((code, ran, failed), (0, ['lint style', 'lint style names', 'lint style self-test'], []))

    def test_a_step_the_mode_skips_is_named(self):
        code, ran, _, failed = self.run_gate('--steps=capture with auto exposure')
        self.assertEqual((code, ran, failed), (0, [], []))

    # The steps of the full mode that start the editor or a game, each with the runs it must make: what the step after them
    # all asks a checked "[assets] sync loads:" line of.
    FULL_RUNS = {
        **{f'smoke {name} in place ({config})': [''] for config in ('Debug', 'Development') for name in ('Demo', 'Blank')},
        **{f'texture contents from an empty and a warm DDC, Demo ({config})': ['empty DDC', 'warm DDC'] for config in ('Debug', 'Development')},
        'smoke on a scratch copy (Development)': ['Git', 'None', 'owner start 1', 'owner start 2'],
        'the Content Browser on a scratch copy (Debug)': [''],
        'smoke on scratch copies of Blank (Development)': ['Git', 'None'],
        'capture Demo raster (Debug)': ['Demo Raster (Debug)'],
        'capture Demo path traced (Debug)': ['Demo PathTraced (Debug)'],
        'capture Demo raster (Development)': ['Demo Raster (Development)'],
        'capture Demo path traced (Development)': ['Demo PathTraced (Development)'],
        'capture Demo raster at BlasBuildsPerFrame=1 (Development)': ['Demo Raster (Development) at BlasBuildsPerFrame=1'],
        'captures from an empty and a warm DDC, Demo (Debug)': ['Demo Raster (Debug, empty DDC)', 'Demo Raster (Debug, warm DDC)',
                                                                'Demo PathTraced (Debug, empty DDC)', 'Demo PathTraced (Debug, warm DDC)'],
        'captures from an empty and a warm DDC, Blank (Debug)': ['Blank Raster (Debug, empty DDC)', 'Blank Raster (Debug, warm DDC)'],
        'captures from an empty and a warm DDC, Demo (Development)': [
            'Demo Raster (Development, empty DDC)', 'Demo Raster (Development, warm DDC)', 'Demo Raster (Development, damaged warm DDC)',
            'Demo PathTraced (Development, empty DDC)', 'Demo PathTraced (Development, warm DDC)'],
        'captures from an empty and a warm DDC, Blank (Development)': ['Blank Raster (Development, empty DDC)',
                                                                      'Blank Raster (Development, warm DDC)'],
        **{f'launcher module reload with data, {name} ({config})': [''] for config in ('Debug', 'Development') for name in ('Blank', 'Demo')},
        'headless data load, Blank (Development-Headless)': [''],
        **{f'capture {name} {kind} (Release)': [f'{name} {what} (Release)'] for name in ('Demo', 'Blank')
           for kind, what in (('raster', 'Raster'), ('path traced', 'PathTraced'))},
        **{f'packaged smoke run, {name} (Release)': [''] for name in ('Demo', 'Blank')},
    }
    NIGHTLY_RUNS = {
        **{f'captures with -Ddc:Verify=100 ({config})': [f'Demo Raster ({config}, -Ddc:Verify=100)'] for config in ('Debug', 'Development')},
        'packaged smoke run, Blank (Release-Headless)': [''],
    }

    def test_each_mode_names_the_editor_and_game_runs_it_must_make_and_judges_their_loads_after_the_last(self):
        step = verify.Gate.SYNC_LOADS_STEP
        self.assertEqual(step, 'captures with SyncLoadPolicy=Fail')
        for mode, runs in (((), self.FULL_RUNS), (('--nightly',), {**self.FULL_RUNS, **self.NIGHTLY_RUNS})):
            with self.subTest(mode=mode):
                code, ran, _, failed = self.run_gate(*mode)
                self.assertEqual((code, failed), (0, []))
                self.assertEqual(self.declared, runs)
                self.assertGreater(ran.index(step), max(ran.index(name) for name in runs))
        self.assertEqual(sum(map(len, self.FULL_RUNS.values())), 44)
        code, ran, _, failed = self.run_gate('--quick')
        self.assertEqual((code, failed, self.declared), (0, [], {}), 'the quick mode starts no editor and no game')
        self.assertNotIn(step, ran)

    def test_each_package_s_queries_are_compared_after_it_is_made(self):
        for mode, packages in ((('--quick',), []), ((), [('Demo', 'Release'), ('Blank', 'Release')]),
                               (('--nightly',), [('Demo', 'Release'), ('Blank', 'Release'), ('Blank', 'Release-Headless')])):
            with self.subTest(mode=mode):
                _, ran, _, _ = self.run_gate(*mode)
                asked = [name for name in ran if name.startswith('cooked types and queries')]
                self.assertEqual(asked, [f'cooked types and queries of the package, {name} ({config})' for name, config in packages])
                for step, (name, config) in zip(asked, packages):
                    self.assertGreater(ran.index(step), ran.index(f'package {name} ({config})'))

    def test_a_recording_names_two_captures_of_each_kind(self):
        self.run_gate('--record-baselines')
        self.assertEqual(self.declared['capture Demo raster (Debug)'], ['Demo Raster (Debug) #1', 'Demo Raster (Debug) #2'])

    def test_the_blas_deferred_capture_is_a_step_of_the_full_modes_development_captures_alone(self):
        """M9b decision 43 item 1 (sub-piece K2): BLAS_DEFERRED_CAPTURE's step follows its template's captures in its
        configuration, its name holding no comma (which --steps splits at), and no other configuration has one."""
        code, ran, _, failed = self.run_gate('--steps=capture Demo raster*(Development)')
        self.assertEqual((code, failed), (0, []))
        self.assertEqual(ran, ['capture Demo raster (Development)', 'capture Demo raster at BlasBuildsPerFrame=1 (Development)'])
        code, _, _, failed = self.run_gate('--steps=capture Demo raster at BlasBuildsPerFrame=1 (Debug)')
        self.assertEqual(code, 1)
        self.assertEqual([name for name, _ in failed], ["--steps 'capture Demo raster at BlasBuildsPerFrame=1 (Debug)'"])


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


REPORT_SWITCH = '--gtest_output=json:'


def gtest_report(failed=(), passed=('Z.Passes',), outside=()):
    """GoogleTest's JSON report (--gtest_output=json) of a run that completed, shaped as the vendored printer writes it
    (JsonUnitTestResultPrinter; a real one is Core-Test's own): the tests Passed and Failed, Suite.Test names (a typed
    suite's Prefix/N, a parameterized test's /Name included), each failed one with one failure, in that order; then for
    each suite in Outside a failure outside its tests (a SetUpTestSuite's: an entry with no name)."""
    suites = {}
    for name, failures in [(name, False) for name in passed] + [(name, True) for name in failed] + \
            [(suite + '.', True) for suite in outside]:
        suite, _, test = name.partition('.')
        entry = {'name': test, 'file': 'P:\\T.cpp', 'line': 1, 'status': 'RUN', 'result': 'COMPLETED',
                 'timestamp': '2026-12-08T20:00:00Z', 'time': '0s', 'classname': suite}
        if failures:
            entry['failures'] = [{'failure': 'P:\\T.cpp:1\nFailed', 'type': ''}]
        suites.setdefault(suite, []).append(entry)
    return json.dumps({'tests': len(passed) + len(failed), 'failures': len(failed), 'disabled': 0, 'errors': 0,
                       'timestamp': '2026-12-08T20:00:00Z', 'time': '0.1s', 'name': 'AllTests',
                       'testsuites': [{'name': suite, 'tests': len(tests), 'failures': sum('failures' in t for t in tests),
                                       'disabled': 0, 'errors': 0, 'timestamp': '2026-12-08T20:00:00Z', 'time': '0s',
                                       'testsuite': tests} for suite, tests in suites.items()]}, indent=2)


# A child Core-Test's unbriefed output as GeometryPoolListenerTest's failure messages quote it (Core-Test Development at
# 9d39aa49 with FRT_TEST_LEAK_GEOMETRY_POOL=1, its two DISABLED_ helpers under --gtest_also_run_disabled_tests; path
# shortened): test starts and ends, a summary with a failed count and the list of a DISABLED_ helper.
CHILD_CORE_TEST_OUTPUT = (
    'Note: Google Test filter = GeometryPoolListener.DISABLED_LeavesAPoolInstalled:'
    'GeometryPoolListener.DISABLED_StartsWithNoneAndScopesItsOwn\n'
    '[==========] Running 2 tests from 1 test suite.\n'
    '[----------] Global test environment set-up.\n'
    '[----------] 2 tests from GeometryPoolListener\n'
    '[ RUN      ] GeometryPoolListener.DISABLED_LeavesAPoolInstalled\n'
    'P:\\Core-Test\\TestMain.cpp(71): error: Failed\n'
    'GeometryPoolListener.DISABLED_LeavesAPoolInstalled left a geometry pool installed (assets::GetInstalledGeometryPool() '
    '!= nullptr): install one with assets::CScopedGeometryPool\n'
    '\n'
    '[  FAILED  ] GeometryPoolListener.DISABLED_LeavesAPoolInstalled (0 ms)\n'
    '[ RUN      ] GeometryPoolListener.DISABLED_StartsWithNoneAndScopesItsOwn\n'
    '[       OK ] GeometryPoolListener.DISABLED_StartsWithNoneAndScopesItsOwn (0 ms)\n'
    '[----------] 2 tests from GeometryPoolListener (0 ms total)\n'
    '\n'
    '[----------] Global test environment tear-down\n'
    '[==========] 2 tests from 1 test suite ran. (0 ms total)\n'
    '[  PASSED  ] 1 test.\n'
    '[  FAILED  ] 1 test, listed below:\n'
    '[  FAILED  ] GeometryPoolListener.DISABLED_LeavesAPoolInstalled\n'
    '\n'
    ' 1 FAILED TEST\n')


def fake_suite_run(code, output, report=None, commands=None):
    """Verify's run() for a Core-Test run that ends with Code after writing Output to its log and, when Report is not None,
    Report to the file its --gtest_output=json: switch names (a run that completed); each command line into Commands. As
    the vendored GoogleTest does, a switch naming a path with a non-ASCII character gets no report and exit code 3 whatever
    the run did: its posix::FOpen widens the path's UTF-8 bytes one by one, finds no such folder, logs FATAL "Unable to
    open file" after the totals and aborts (seen with Core-Test Development at 6d930548 over a folder named Ігри游戏)."""
    def fake_run(command, log, **_):
        if commands is not None:
            commands.append(command)
        Path(log).write_text(output, encoding='utf-8')
        for part in map(str, command):
            if part.startswith(REPORT_SWITCH) and not part.isascii():
                return 3, 1.0
            if report is not None and part.startswith(REPORT_SWITCH):
                Path(part[len(REPORT_SWITCH):]).write_text(report, encoding='utf-8')
        return code, 1.0
    return fake_run


class GateListWhenATestFailed(unittest.TestCase):
    """The Core-Test step checks REGISTRY_GATE_TESTS and NIGHTLY_REGISTRY_FILTER whether or not the suite passed (M9a
    decision 56, N8's request; the brief's gate-list hygiene), against one listing of the executable's tests; a listing
    that fails is named once. And what both Core-Test steps say of a run that failed: a completed run's failed tests and
    their number are its JSON report's, never a child Core-Test's quoted in a failure message; one that ended without its
    summary (no report) says so with its exit code and names what its own lines say failed before. Where GoogleTest could
    write no report (a log folder whose path is not ASCII) the step asks for none and the log's own lines say both."""

    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.binaries = Path(folder.name)
        (self.binaries / 'Core-Test-Development-Default.exe').write_bytes(b'')
        self.gate = verify.Gate(verify.parse_options(['--quick']))
        self.log = self.binaries / 'core-test.log'

    def needs_report(self):
        """Skips a case that needs the steps to ask for GoogleTest's report when this machine's temporary folder, which holds
        the case's log, has a path GoogleTest cannot write to (not ASCII): the steps ask for none there (Gate.gtest_report),
        which test_a_log_folder_googletest_cannot_write_to_gets_no_report_switch covers on every machine."""
        if not str(self.log).isascii():
            self.skipTest(f'the temporary folder {self.log.parent} is not ASCII: GoogleTest could write no report there')

    def core_test(self, code, output, listing=None, listing_code=0, report=None, commands=None):
        """Core-Test's step with the suite's run answering Code and Output (and writing Report, when not None, as its JSON
        report: a run that completed), and its listing Listing (by default every pattern named) and ListingCode; returns
        (the detail or StepFailed, the listing command lines). The suite's command lines go into Commands."""
        listings = []
        suite_run = fake_suite_run(code, output, report, commands)

        def fake_run(command, log, **arguments):
            if '--gtest_list_tests' in command:
                listings.append(command)
                Path(log).write_text(listing_of() if listing is None else listing, encoding='utf-8')
                return listing_code, 0.5
            return suite_run(command, log, **arguments)
        # env_for would make a user-data directory under the tree's Local/Verify/Last: none is needed here.
        with mock.patch.object(verify, 'BINARIES', self.binaries), mock.patch.object(verify, 'run', fake_run), \
                mock.patch.object(verify.Gate, 'env_for', lambda gate, log: {}):
            try:
                return self.gate.core_test(self.log, 'Development'), listings
            except verify.StepFailed as failure:
                return failure, listings

    def core_test_gpu(self, code, output, listed, report=None, commands=None):
        """The GPU tests' step with the filter's listing Listed and its run answering as core_test's does; returns the
        detail or StepFailed."""
        with mock.patch.object(verify, 'BINARIES', self.binaries), \
                mock.patch.object(verify, 'run', fake_suite_run(code, output, report, commands)), \
                mock.patch.object(verify.Gate, 'env_for', lambda gate, log: {}), \
                mock.patch.object(verify.Gate, 'list_tests', staticmethod(lambda exe, gtest_filter: list(listed))):
            try:
                return self.gate.core_test_gpu(self.log, 'Development')
            except verify.StepFailed as failure:
                return failure

    def test_a_failing_suite_also_names_the_gate_tests_it_lost(self):
        self.needs_report()
        result, listings = self.core_test(1, '[  PASSED  ] 10 tests.\n[  FAILED  ] 1 test, listed below:\n[  FAILED  ] A.B\n',
                                          listing_of(drop={'MaterialTypeTest.*'}), report=gtest_report(['A.B']))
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
        self.needs_report()
        result, listings = self.core_test(1, '[  FAILED  ] 1 test, listed below:\n[  FAILED  ] A.B\n', report=gtest_report(['A.B']))
        self.assertEqual(len(listings), 1)
        self.assertTrue(str(result).startswith('0 passed, 1 failed: '), str(result))
        self.assertNotIn(';', str(result))

    def test_a_completed_runs_failed_tests_and_their_number_are_its_reports(self):
        # xf4-refix-4: the brief printer writes one line per failed test and no failed count or list; GoogleTest's report
        # names every failure: a typed test as its suite's Prefix/<n>, a parameterized one with its /<name>, and one outside
        # a suite's tests (a SetUpTestSuite's, which the brief log shows only as its message). More than five: the count is
        # all of them, the names the first five. A step that failed keeps the report beside its log.
        self.needs_report()
        totals = '[==========] 14 tests from 5 test suites ran. (9 ms total)\n[  PASSED  ] 10 tests.\n'
        brief = ('[  FAILED  ] A.B (5 ms)\n[  FAILED  ] Typed/0.C, where TypeParam = int (1 ms)\n'
                 '[  FAILED  ] Checks/D.E/Inline, where GetParam() = false (2 ms)\n'
                 "P:\\Core-Test\\S.cpp(3): error: Failed\nthe suite's set-up failed\n" + totals)
        passed = [f'P.Q{i}' for i in range(10)]
        result, _ = self.core_test(1, brief, report=gtest_report(['A.B', 'Typed/0.C', 'Checks/D.E/Inline'], passed, outside=['S']))
        self.assertEqual(str(result), '10 passed, 4 failed: A.B, Typed/0.C, Checks/D.E/Inline, S (outside its tests)')
        self.assertTrue(self.log.with_suffix('.json').exists())
        many = [f'M.T{i}' for i in range(7)]
        result, _ = self.core_test(1, ''.join(f'[  FAILED  ] {name} (1 ms)\n' for name in many) + totals,
                                   report=gtest_report(many, passed))
        self.assertEqual(str(result), '10 passed, 7 failed: M.T0, M.T1, M.T2, M.T3, M.T4')

    def test_a_childs_output_in_a_failure_message_is_neither_counted_nor_named(self):
        # xf4-refix-4: GeometryPoolListenerTest (TexturePoolListenerTest alike) streams its child Core-Test's unbriefed output
        # into its failure messages: the child's test ends, its "[  FAILED  ] 1 test, listed below:" and its list name a
        # DISABLED_ helper the run never ran. Neither the count nor any name comes from there, whether the run completed
        # (the report's) or crashed later (its own lines: an end whose "[ RUN      ]" start the log holds is the child's).
        parent = 'GeometryPoolListener.ATestThatLeavesAPoolInstalledFailsAndTheNextStartsWithNone'
        failing = ('P:\\Core-Test\\Assets\\Types\\GeometryPoolListenerTest.cpp(82): error: Value of: '
                   'result.Output.Contains("[  FAILED  ] 2 tests,")\n  Actual: false\nExpected: true\n'
                   + CHILD_CORE_TEST_OUTPUT + f'[  FAILED  ] {parent} (41 ms)\n[  FAILED  ] X.Y (1 ms)\n')
        completed = failing + '[==========] 12 tests from 3 test suites ran. (90 ms total)\n[  PASSED  ] 10 tests.\n'
        crashed = failing + 'ASSERT FAILED: LoadOf(Slot) == &load && load.bActive\n'
        report = gtest_report([parent, 'X.Y'], [f'P.Q{i}' for i in range(10)])
        listed = [parent, 'X.Y', *(f'P.Q{i}' for i in range(10))]
        for step, completed_says in (('Core-Test', '10 passed'), ('GPU tests', '10 of 12 GPU test(s) passed')):
            for code, output, run_report, says in (
                    (1, completed, report, f'{completed_says}, 2 failed: {parent}, X.Y'),
                    (0x80000003, crashed, None, f'ended without its summary (exit code 2147483651); 2 failed before that: '
                                                f'{parent}, X.Y')):
                with self.subTest(step=step, code=code):
                    if step == 'Core-Test':
                        result, _ = self.core_test(code, output, report=run_report)
                    else:
                        result = self.core_test_gpu(code, output, listed, report=run_report)
                    self.assertEqual(str(result), says)

    def test_a_run_that_crashes_after_an_earlier_failure_ended_without_its_summary_and_keeps_its_exit_code(self):
        # xf4-refix-3: A.B fails an EXPECT, then C.D's frt_assert breaks into an unhandled EXCEPTION_BREAKPOINT (0x80000003):
        # the brief printer never prints the totals and GoogleTest never writes the report, so the step says the process
        # ended without its summary, keeps the exit code and names only what failed before it - no count, no "N passed".
        # A report an earlier run left beside the log is not this run's.
        self.needs_report()
        crashed = ('[  FAILED  ] A.B (5 ms)\nP:\\Core-Test\\C.cpp(10): error: Expected equality\n'
                   'ASSERT FAILED: LoadOf(Slot) == &load && load.bActive\n')
        expected = 'ended without its summary (exit code 2147483651); 1 failed before that: A.B'
        for step in ('Core-Test', 'GPU tests'):
            with self.subTest(step=step):
                self.log.with_suffix('.json').write_text(gtest_report(['X.Y']), encoding='utf-8')
                commands = []
                if step == 'Core-Test':
                    result, _ = self.core_test(0x80000003, crashed, commands=commands)
                else:
                    result = self.core_test_gpu(0x80000003, crashed, ['A.B', 'C.D'], commands=commands)
                self.assertIsInstance(result, verify.StepFailed)
                self.assertEqual(str(result), expected)
                self.assertIn(REPORT_SWITCH + str(self.log.with_suffix('.json')), commands[0])
        result, _ = self.core_test(None, '[  FAILED  ] A.B (5 ms)\n')
        self.assertEqual(str(result), 'timed out; ended without its summary (killed); 1 failed before that: A.B')

    def test_a_run_that_crashes_after_its_summary_keeps_its_exit_code(self):
        # The run completed (its totals, its report), then the process died on its way out (0xC0000005): the failures are
        # the report's, and the exit code says more than RUN_ALL_TESTS' 1.
        summary = '[  FAILED  ] A.B (5 ms)\n[==========] 11 tests from 2 test suites ran. (9 ms total)\n[  PASSED  ] 10 tests.\n'
        report = gtest_report(['A.B'], passed=[f'P.Q{i}' for i in range(10)])
        result, _ = self.core_test(0xC0000005, summary, report=report)
        self.assertEqual(str(result), '10 passed, 1 failed: A.B; exit code 3221225477')
        result, _ = self.core_test(1, summary, report=report)
        self.assertEqual(str(result), '10 passed, 1 failed: A.B')

    def test_a_green_run_says_its_totals_and_leaves_no_report(self):
        # Both steps ask GoogleTest for its report beside the log; a run that passed needs none and leaves none there.
        self.needs_report()
        report = self.log.with_suffix('.json')
        totals = ('[==========] 15 tests from 4 test suites ran. (9 ms total)\n[  PASSED  ] 10 tests.\n'
                  '[  SKIPPED ] 3 tests.\n\n  YOU HAVE 2 DISABLED TESTS\n\n')
        commands = []
        result, _ = self.core_test(0, totals, report=gtest_report(passed=[f'P.Q{i}' for i in range(10)]), commands=commands)
        self.assertEqual(result, '10 passed, 3 skipped, 2 disabled')
        self.assertEqual(commands, [[self.binaries / 'Core-Test-Development-Default.exe', '--gtest_brief=1',
                                     REPORT_SWITCH + str(report)]])
        self.assertFalse(report.exists())
        result = self.core_test_gpu(0, '[==========] 1 test from 1 test suite ran. (9 ms total)\n[  PASSED  ] 1 test.\n',
                                    ['A.BGpuTest'], report=gtest_report(passed=['A.BGpuTest']), commands=commands)
        self.assertEqual(result, '1 of 1 GPU test(s) passed')
        self.assertEqual(commands[1], [self.binaries / 'Core-Test-Development-Default.exe', '--gtest_brief=1',
                                       f'--gtest_filter={verify.GPU_TESTS_FILTER}', REPORT_SWITCH + str(report)])
        self.assertFalse(report.exists())

    def test_a_log_folder_googletest_cannot_write_to_gets_no_report_switch(self):
        # Review finding xf7-1: a checkout under a non-ASCII path (README: FRT.bat takes any path, D:\Ігри 游戏) puts the
        # steps' logs there. GoogleTest cannot open a report at such a path (fake_suite_run: no report and exit code 3 after
        # the totals), so a green suite would fail as "ended without its summary (exit code 3)". The steps ask for no
        # report there, and a green run passes as it did before the report; one an earlier run left there is still removed.
        self.log = self.binaries / 'Ігри 游戏 😀' / 'core-test.log'
        self.log.parent.mkdir()
        exe = self.binaries / 'Core-Test-Development-Default.exe'
        commands = []
        totals = ('[==========] 15 tests from 4 test suites ran. (9 ms total)\n[  PASSED  ] 10 tests.\n'
                  '[  SKIPPED ] 3 tests.\n\n  YOU HAVE 2 DISABLED TESTS\n\n')
        self.log.with_suffix('.json').write_text(gtest_report(['X.Y']), encoding='utf-8')
        result, _ = self.core_test(0, totals, commands=commands)
        self.assertEqual(result, '10 passed, 3 skipped, 2 disabled')
        self.assertFalse(self.log.with_suffix('.json').exists())
        result = self.core_test_gpu(0, '[==========] 1 test from 1 test suite ran. (9 ms total)\n[  PASSED  ] 1 test.\n',
                                    ['A.BGpuTest'], commands=commands)
        self.assertEqual(result, '1 of 1 GPU test(s) passed')
        self.assertEqual(commands, [[exe, '--gtest_brief=1'], [exe, '--gtest_brief=1', f'--gtest_filter={verify.GPU_TESTS_FILTER}']])

    def test_without_a_report_a_runs_own_lines_say_whether_it_completed_and_what_failed(self):
        # Where the steps ask for no report (above), the log alone says it. The run completed when it holds the brief
        # printer's totals, "[==========] <n> tests from <m> test suites ran.", that no "[==========] Running <n> tests from
        # <m> test suites." of the same counts opens: the unbriefed printer starts every run with that line (a child
        # Core-Test's output a failure message quotes), the brief one never. Its failed tests are its own lines'
        # (own_failed_names). So a child's totals quoted by a test the run then crashed in are not the run's, and a crashed
        # child's start, quoted with no totals, does not take the run's own.
        self.log = self.binaries / 'Ігри 游戏 😀' / 'core-test.log'
        self.log.parent.mkdir()
        parent = 'GeometryPoolListener.ATestThatLeavesAPoolInstalledFailsAndTheNextStartsWithNone'
        message = ('P:\\Core-Test\\Assets\\Types\\GeometryPoolListenerTest.cpp(82): error: Value of: '
                   'result.Output.Contains("[  FAILED  ] 2 tests,")\n  Actual: false\nExpected: true\n')
        failing = message + CHILD_CORE_TEST_OUTPUT + f'[  FAILED  ] {parent} (41 ms)\n[  FAILED  ] X.Y (1 ms)\n'
        totals = '[==========] 12 tests from 3 test suites ran. (90 ms total)\n[  PASSED  ] 10 tests.\n'
        crashed_child = ('[==========] Running 2 tests from 1 test suite.\n[----------] 2 tests from GeometryPoolListener\n'
                         '[ RUN      ] GeometryPoolListener.DISABLED_LeavesAPoolInstalled\n')
        listed = [parent, 'X.Y', *(f'P.Q{i}' for i in range(10))]
        for step, counts in (('Core-Test', '10 passed'), ('GPU tests', '10 of 12 GPU test(s) passed')):
            for code, output, says in (
                    (1, failing + totals, f'{counts}, 2 failed: {parent}, X.Y'),
                    (0xC0000005, failing + totals, f'{counts}, 2 failed: {parent}, X.Y; exit code 3221225477'),
                    (1, message + crashed_child + f'[  FAILED  ] {parent} (41 ms)\n' + totals, f'{counts}, 1 failed: {parent}'),
                    (0x80000003, failing + 'ASSERT FAILED: LoadOf(Slot) == &load && load.bActive\n',
                     f'ended without its summary (exit code 2147483651); 2 failed before that: {parent}, X.Y'),
                    (0xC00000FD, message + CHILD_CORE_TEST_OUTPUT, 'ended without its summary (exit code 3221225725)'),
                    (None, '[  FAILED  ] X.Y (1 ms)\n', 'timed out; ended without its summary (killed); 1 failed before that: X.Y')):
                with self.subTest(step=step, code=code, says=says):
                    if step == 'Core-Test':
                        result, _ = self.core_test(code, output)
                    else:
                        result = self.core_test_gpu(code, output, listed)
                    self.assertIsInstance(result, verify.StepFailed)
                    self.assertEqual(str(result), says)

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

    def test_each_of_m9as_mesh_benchmarks_is_a_nightly_pattern_the_step_requires(self):
        # M9a decision 46's figures (piece N9): a rename of any of the three fails every Debug and Development Core-Test
        # step, as the texture pool's do, so the nightly that judges them never meets a missing name.
        for name in ('SixtyFourCookedMeshesFinalizeThroughThePool', 'OneLargeCookedMeshFinalizesWithoutACopy',
                     'IdlePumpWithTwoHundredResidentMeshes'):
            pattern = 'MeshStreamingBenchmarkTest.' + name
            with self.subTest(name=name):
                self.assertIn(pattern, NIGHTLY_PATTERNS)
                result, _ = self.core_test(0, '[  PASSED  ] 10 tests.\n', listing_of(drop={pattern}))
                self.assertIsInstance(result, verify.StepFailed)
                self.assertTrue(str(result).endswith(f"; the nightly's benchmark patterns name no test: {pattern} "
                                                     "(NIGHTLY_REGISTRY_FILTER)"), str(result))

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

    def test_a_brief_runs_own_failed_tests(self):
        # What a run that ended before its report names: its own test ends, each once, a typed or parameterized test's
        # comment dropped; never a quoted child's end (its "[ RUN      ]" start precedes it: K.L is the child's alone, P.Q
        # the run then fails itself), never a summary's list line or count, never a DISABLED_ test.
        text = ('[  FAILED  ] A.B (5 ms)\n[ RUN      ] K.L\n[  FAILED  ] K.L (2 ms)\n'
                '[ RUN      ] P.Q\n[  FAILED  ] P.Q (1 ms)\n[ RUN      ] C.D\n[       OK ] C.D (0 ms)\n'
                '[ RUN      ] G.H\n[  SKIPPED ] G.H (0 ms)\n'
                '[  FAILED  ] 2 tests, listed below:\n[  FAILED  ] P.Q\n[  FAILED  ] Typed/0.E, where TypeParam = int\n\n'
                ' 2 FAILED TESTS\n'
                '[  FAILED  ] P.Q (9 ms)\r\n[  FAILED  ] C.D (3 ms)\n[  FAILED  ] Typed/0.E, where TypeParam = int (1 ms)\n'
                '[  FAILED  ] S.DISABLED_F (1 ms)\n[  FAILED  ] A.B (5 ms)\n')
        self.assertEqual(verify.Gate.own_failed_names(text), ['A.B', 'P.Q', 'C.D', 'Typed/0.E'])

    def test_a_brief_runs_own_totals(self):
        # Whether a run's own lines hold its totals (a run that completed, where no report was asked for): the brief
        # printer's "ran." line, singular or plural, with or without its time; never one a quoted child's "Running" line of
        # the same counts opens, nor one quoted inside an expression; a crashed child's start of other counts takes none.
        own = '[==========] 12 tests from 3 test suites ran. (90 ms total)\n[  PASSED  ] 10 tests.\n'
        child_start = '[==========] Running 2 tests from 1 test suite.\n'
        child_totals = '[==========] 2 tests from 1 test suite ran. (0 ms total)\n[  PASSED  ] 1 test.\n'
        for text, holds in ((own, True),
                            ('[==========] 1 test from 1 test suite ran.\r\n[  PASSED  ] 1 test.\n', True),
                            (child_start + child_totals, False),
                            (child_start + '[ RUN      ] A.B\n', False),
                            (child_start + '[ RUN      ] A.B\n[  FAILED  ] P.Q (1 ms)\n' + own, True),
                            (child_start + child_totals + '[  FAILED  ] P.Q (1 ms)\n' + own, True),
                            ('Value of: Contains("[==========] 2 tests from 1 test suite ran.")\n', False),
                            ('', False)):
            with self.subTest(text=text):
                self.assertEqual(verify.Gate.own_totals(text), holds)

    def test_the_disabled_rule(self):
        for name, disabled in (('A.B', False), ('A.DISABLED_B', True), ('DISABLED_A.B', True), ('P/DISABLED_A.B/0', True),
                               ('A.B/DISABLED_0', True), ('A.NOT_DISABLED_B', False)):
            with self.subTest(name=name):
                self.assertEqual(verify.Gate.gtest_disabled(name), disabled)


class FrtBatForwardsSteps(unittest.TestCase):
    """FRT.bat verify (Premake/tools.lua) hands every --steps=<patterns> to Verify.py whole. With --update-goldens and a
    tolerance below zero, which Verify.py refuses whatever comes with it, the refusal names --steps only when --steps
    arrived, with the patterns it got: one split at its space stops argparse earlier, at an unrecognized argument, all
    dropped leave the tolerance's refusal, and one dropped or altered (only the last forwarded, a caret left in) changes
    the patterns named. Every outcome runs nothing - the test first checks, in this process, that this Verify.py refuses
    both command lines, so that it never starts a run that would write a golden, build or start the engine."""

    REFUSED = ('--update-goldens', '--pt-tolerance=-1')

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
        code, output = self.frt_verify(*self.REFUSED, '--steps=capture Demo (Debug)*',
                                       '--steps=lint *,captures with -Ddc:Verify=100 (*)')
        self.assertNotEqual(code, 0)
        self.assertNotIn('unrecognized arguments', output)
        # Every pattern as given, in order, and nothing else: only the last --steps, a pattern cut at a space or a caret
        # left in reads otherwise.
        self.assertIn("--steps runs some of the gate's steps (here 'capture Demo (Debug)*', 'lint *', "
                      "'captures with -Ddc:Verify=100 (*)');", output)

    def test_the_command_line_the_other_case_adds_steps_to_is_refused_through_frt_bat(self):
        if not verify.FRT.is_file() or os.name != 'nt':
            self.skipTest('no FRT.bat')
        code, output = self.frt_verify(*self.REFUSED)
        self.assertNotEqual(code, 0)
        self.assertIn('--pt-tolerance: -1 is no relative RMSE', output)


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

    SERVED = verify.Gate.template_builds(verify.SCRATCH_TEMPLATE, played=False) + verify.ENGINE_FONTS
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

    def restart(self, start_1, start_2, translations=((0, 0), (0, 0))):
        """owner_restart with each start's builds line (run, DDC hits, state hits, main-thread state hits, appends, images
        decoded; translated and imports from Translations, 0 and 0 by default) as given, each start closing through its window
        (start 1 writing the log again); returns the detail text or the StepFailed."""
        starts = iter(zip((start_1, start_2), translations))

        def fake_run(command, log, **_):
            (run_count, ddc_hits, state_hits, main_thread, appends, decoded), (translated, imports) = next(starts)
            with open(log, 'a', encoding='utf-8') as out:
                out.write(f"[game] module '{verify.SCRATCH_NAME}' loaded\n"
                          '[smoke]   ok    owner restart: idle at frame 22; closing through its window (WM_CLOSE)\n'
                          f'[assets] builds: {run_count} run, {ddc_hits} ddc hits, {state_hits} state hits ({main_thread} main thread), '
                          f'{appends} state appends, {decoded} images decoded, {translated} translated, {imports} imports\n'
                          + sync_loads_line())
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

    def test_a_start_that_translates_or_imports_fails(self):
        # M9a (piece V9): neither start runs Translate or Assimp - start 2 serves the Model and Mesh steps from start 1's entries,
        # start 1 finds them in the DDC.
        start_1 = (0, self.SERVED, 0, 0, self.SERVED + self.UPSTREAMS, 0)
        self.assertIn('0 translated and 0 imports in both', self.restart(start_1, self.warm()))
        for translations, start in ((((0, 0), (1, 1)), 2), (((0, 0), (0, 3)), 2), (((3, 3), (0, 0)), 1)):
            with self.subTest(translations=translations):
                result = self.restart(start_1, self.warm(), translations)
                self.assertIsInstance(result, verify.StepFailed)
                self.assertIn(f'owner start {start}: {translations[start - 1][0]} translated, {translations[start - 1][1]} imports', str(result))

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
        constant = re.compile(r'constexpr assets::SAssetRefConst (\w+) =\s+FRT_ASSET\("[0-9a-f]{32}", "([^"]+)"\);')
        edge = re.compile(r'^    edge (?:\{[0-9a-f]{32}\} )?(\S+) sub=([0-9a-f]{16}) flags=(\S+) field=(\S+)')
        for name in verify.TEMPLATES:
            source = (verify.ROOT / 'Templates' / name / 'Source' / f'{name}Game.cpp').read_text(encoding='utf-8')
            paths = dict(constant.findall(source))
            preload = re.search(r'Preload\(\s*\{([^}]*)\}\s*\)', source)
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


class TemplateData(unittest.TestCase):
    """TEMPLATE_DATA, TEMPLATE_PLAY_DATA and TEMPLATE_GAME_PAYLOADS as each template's sources give them, never a run, and the
    checks that take each: an editor run reports what BuildWorld loads, a run of the game what BeginPlay loads too."""

    @staticmethod
    def data_of(name):
        """(the data documents Name's world loads by the end of BuildWorld, the same after BeginPlay, those of the latter of the
        game module's own types): the FRT_ASSET constants each of the two preloads (Templates/<T>/Source/<T>Game.cpp) and what
        their records in Registry-<T>.txt reach through hard edges, less the kinds other constants count."""
        source = (verify.ROOT / 'Templates' / name / 'Source' / f'{name}Game.cpp').read_text(encoding='utf-8')
        guids = dict(re.findall(r'constexpr assets::SAssetRefConst (\w+) =\s+FRT_ASSET\("([0-9a-f]{32})", "[^"]+"\);', source))
        bodies = dict(re.findall(r'^void \w+::(\w+) \([^\n]*\n\{\n(.*?)^\}', source, re.MULTILINE | re.DOTALL))
        types, edges = {}, {}
        current = None
        for line in (verify.GOLDEN_DIR / f'Registry-{name}.txt').read_text(encoding='utf-8').splitlines():
            if record := re.match(r'    record guid=([0-9a-f]{32}) type=(\S+)(?: rowtype=(\S+))?', line):
                current = record.group(1)
                types[current] = record.group(3) or record.group(2)
                edges[current] = []
            elif (edge := re.match(r'    edge \{([0-9a-f]{32})\} .*?flags=(\S+)', line)) and 'Hard' in edge.group(2).split('|'):
                edges[current].append(edge.group(1))

        def closure(functions):
            pending = [guids[ref.strip()] for function in functions for preload in re.findall(r'Preload\(\s*\{([^}]*)\}\s*\)', bodies.get(function, ''))
                       for ref in preload.split(',') if ref.strip()]
            reached = set()
            while pending:
                guid = pending.pop()
                if guid not in reached:
                    reached.add(guid)
                    pending += edges.get(guid, [])
            return {guid for guid in reached if types[guid] not in ('frt.Model', 'frt.Mesh', 'frt.Material', 'frt.Texture', 'frt.Raw')}

        played = closure(('BuildWorld', 'BeginPlay'))
        return closure(('BuildWorld',)), played, {guid for guid in played if not types[guid].startswith('frt.')}

    def test_the_counts_follow_the_game_modules_and_the_registry_goldens(self):
        for name in verify.TEMPLATES:
            built, played, own = self.data_of(name)
            with self.subTest(name=name):
                self.assertEqual(verify.TEMPLATE_DATA[name], len(built))
                self.assertEqual(verify.TEMPLATE_PLAY_DATA[name], len(played))
                self.assertEqual(verify.TEMPLATE_GAME_PAYLOADS[name], len(own))
        self.assertGreater(verify.TEMPLATE_PLAY_DATA['Demo'], verify.TEMPLATE_DATA['Demo'], 'a template whose BeginPlay loads')

    def test_a_run_that_plays_builds_what_begin_play_loads_too(self):
        gate = verify.Gate(verify.parse_options(['--quick']))
        for name in verify.TEMPLATES:
            still, played = verify.Gate.template_builds(name, played=False), verify.Gate.template_builds(name, played=True)
            self.assertEqual(played - still, verify.TEMPLATE_PLAY_DATA[name] - verify.TEMPLATE_DATA[name], name)

            def line(hits):
                return (f'[assets] builds: 0 run, {hits} ddc hits, 0 state hits (0 main thread), 0 state appends, 0 images decoded, 0 translated, '
                        '0 imports\n')
            with self.subTest(name=name):
                self.assertIn('warm: 0 run', gate.check_builds_from('warm', name, line(still), 'log', played=False))
                self.assertIn('warm: 0 run', gate.check_builds_from('warm', name, line(played), 'log'))
                with self.assertRaises(verify.StepFailed) as failure:
                    gate.check_builds_from('warm', name, line(played - 1), 'log')
                self.assertIn(f'at least {played} DDC and state hits', str(failure.exception))


class PackagedModels(unittest.TestCase):
    """The package step's M9a checks (decision 38, pieces R9b and V9) over a package directory this test writes and a cook
    report it gives, FRT.bat package and assets dump chunk replaced: the cook converted BASE_COOKED, COOK_TEXTURES for a target
    with a renderer and the template's COOK_MODELS and COOK_MESHES (check_package_materials), no .gltf, .glb or .bin is in the
    package but the cooked registry, and the report lists COOK_MODELS cooked models and COOK_MESHES meshes, each with its chunk
    at its loose path, and each mesh's chunk file holds its model's MESH_GOLDEN bytes - its Vertices, Indices and (with an RHI)
    RtVertices chunks' raw hashes the golden's vb, ib and rt, each matching its bytes, no RtVertices chunk without an RHI
    (check_package_models); a texture chunk is looked for at its loose path too (check_package_textures); a packaged run's
    geometry line shows imports 0 and, with a renderer, one cooked mesh per glTF model the world loads
    (check_packaged_geometry); and COOK_MODELS and COOK_MESHES are each template's registry golden's counts."""

    NAME = 'Demo'
    TARGET = 'Win64-D3D12'

    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.output = Path(folder.name) / self.NAME
        self.gate = verify.Gate(verify.parse_options(['--quick']))
        golden, _ = verify.Gate.mesh_golden()
        self.pairs = verify.COOK_MODELS[self.NAME]
        self.assertEqual(self.pairs, verify.COOK_MESHES[self.NAME])
        self.assertGreater(self.pairs, 0)
        self.assertLessEqual(self.pairs, len(golden))
        self.assets = []
        self.chunks = {}   # chunk file stem: {chunk index: (raw hash, matches)}, what dump chunk reads of it
        for model in sorted(golden)[:self.pairs]:
            for kind, label in (('frt.Model', ''), ('frt.Mesh', '#mesh:#flat')):
                asset_id = f'{len(self.assets) + 1:016x}'
                self.assets.append({'assetType': kind, 'id': asset_id, 'path': f'{model}{label}'})
                self.write(f'Content/Chunks/{asset_id[:2]}/{asset_id}.chunk')
                if kind == 'frt.Mesh':
                    hashes = dict(zip(verify.Gate.MESH_CONTENTS_KEYS, golden[model]))
                    self.chunks[asset_id] = {0: ('0' * 40, True), **{index: (hashes[key], True) for key, index in verify.MESH_STREAM_CHUNKS}}
        self.write(str(verify.COOKED_REGISTRY_FILE))

    def write(self, relative):
        path = self.output / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(b'\0')

    def cook(self, count, target=TARGET):
        return verify.Gate.COOK_LINE.search(f'cooked {count} asset(s) for {target} into X in 1.25 s: 1 chunk-file bytes; built {count}, hit 0')

    def models(self, assets=None, target=TARGET):
        report = {'assetList': self.assets if assets is None else assets}
        dumped = []

        def dump(_, log, file):
            dumped.append(Path(file).stem)
            return self.chunks[Path(file).stem]
        with mock.patch.object(verify.Gate, 'cook_report', staticmethod(lambda name, target: (Path('CookReport.json'), report))), \
                mock.patch.object(verify.Gate, 'dump_chunk_hashes', dump):
            try:
                return self.gate.check_package_models(self.output, self.NAME, self.cook(len(self.assets), target), 'log')
            except verify.StepFailed as failure:
                return failure
            finally:
                self.dumped = dumped

    def mesh_ids(self):
        return [asset['id'] for asset in self.assets if asset['assetType'] == 'frt.Mesh']

    def test_cooked_models_and_meshes_with_their_chunks_and_only_the_cooked_registry_pass(self):
        result = self.models()
        self.assertNotIsInstance(result, verify.StepFailed, result)
        self.assertIn(f'{self.pairs} model(s) and {self.pairs} mesh(es) cooked', result)
        self.assertIn(f'each mesh\'s vb, ib and rt equal to {verify.MESH_GOLDEN}', result)
        self.assertEqual(sorted(self.dumped), sorted(self.mesh_ids()), 'every mesh\'s chunk file read, and no model\'s')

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

    def test_a_report_other_than_the_cooked_models_and_meshes_or_a_model_without_its_chunk_fails(self):
        meshes = [asset for asset in self.assets if asset['assetType'] == 'frt.Mesh']
        models = [asset for asset in self.assets if asset['assetType'] == 'frt.Model']
        for what, assets in (('a mesh missing', self.assets[:-1]), ('a mesh for a model', models + meshes[:-1] + models[:1]),
                             ('a model for a mesh', models[:-1] + meshes + meshes[:1]), ('no model or mesh', [])):
            with self.subTest(what=what):
                result = self.models(assets)
                self.assertIsInstance(result, verify.StepFailed)
                self.assertIn('(COOK_MODELS) and', str(result))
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

    def test_a_meshs_chunk_other_than_its_goldens_bytes_fails_naming_the_stream(self):
        """Each mesh's Vertices, Indices and RtVertices chunks against its model's MESH_GOLDEN line: a chunk with another hash,
        one whose bytes do not match its hash (dump chunk's MISMATCH), a missing stream and a mesh with no golden line fail."""
        mesh = self.mesh_ids()[0]
        for key, index in verify.MESH_STREAM_CHUNKS:
            for what, value in (('another hash', ('f' * 40, True)), ('bytes not matching', (self.chunks[mesh][index][0], False)), ('missing', None)):
                with self.subTest(stream=key, what=what):
                    kept = dict(self.chunks[mesh])
                    if value is None:
                        del self.chunks[mesh][index]
                    else:
                        self.chunks[mesh][index] = value
                    result = self.models()
                    self.chunks[mesh] = kept
                    self.assertIsInstance(result, verify.StepFailed)
                    self.assertIn(f'chunk {index} ({key})', str(result))
        stranger = [dict(asset) for asset in self.assets]
        next(asset for asset in stranger if asset['id'] == mesh)['path'] = '/Project/Models/Other/Other.gltf#mesh:#flat'
        result = self.models(stranger)
        self.assertIsInstance(result, verify.StepFailed)
        self.assertIn(f'has no line in {verify.MESH_GOLDEN}', str(result))
        self.assertNotIsInstance(self.models(), verify.StepFailed, 'the golden bytes again')

    def test_a_target_without_an_rhi_has_meshes_without_an_rt_vertices_chunk(self):
        """Decision 20: a Win64-Headless cook's meshes have no RtVertices stream - Vertices and Indices still the golden's, and an
        RtVertices chunk there fails."""
        target = next(target for target in verify.COOK_TARGETS if target not in verify.TEXTURE_COOK_TARGETS)
        with_rt = self.models(target=target)
        self.assertIsInstance(with_rt, verify.StepFailed)
        self.assertIn(f'an RtVertices chunk (3) for {target}', str(with_rt))
        for chunks in self.chunks.values():
            del chunks[3]
        result = self.models(target=target)
        self.assertNotIsInstance(result, verify.StepFailed, result)
        self.assertIn('vb and ib, no RtVertices chunk (no RHI)', result)
        self.assertIsInstance(self.models(), verify.StepFailed, 'a renderer\'s target needs its RtVertices')

    def test_a_plain_headless_cook_is_read_as_a_package(self):
        """check_headless_cook (the nightly's one headless cook of a template with meshes, the Release-Headless package being
        Blank's): FRT.bat assets cook --target=Win64-Headless of the template by its absolute path, then the project's
        Local/Cooked/Win64-Headless read as a package - its meshes' vb and ib the golden's with no RtVertices chunk, no texture
        chunk. An RtVertices chunk, a texture in the cook's report, a cook line of another target and a failed cook fail it."""
        target = verify.Gate.HEADLESS_COOK_TARGET
        self.assertNotIn(target, verify.TEXTURE_COOK_TARGETS)
        root = self.output.parent / 'Root'
        output = root / 'Templates' / self.NAME / 'Local' / 'Cooked' / target
        output.parent.mkdir(parents=True)
        self.output.rename(output)
        self.output = output
        for chunks in self.chunks.values():
            del chunks[3]
        # The project's raw Content/ beside the cook (V9's refix): what FRT.bat package would copy of it is everything but the metas
        # and the files the cook's CookedSources.txt lists (packaged_raw_content), and none of that may be a model source, a
        # companion buffer, an image, a material source or an older input file (check_raw_content).
        content = root / 'Templates' / self.NAME / 'Content'
        sources = {'Models/Duck/Duck.gltf': b'{}', 'Models/Duck/Duck0.bin': b'\0', 'Models/Duck/DuckCM.png': b'\0',
                   'Materials/floor_mat0.frt': b'$type: frt.Material\n', 'Models/Duck/Duck.gltf.meta': b'{}', 'Data/Notes.txt': b'kept',
                   'Input/IAM_Old.frtinputmap': b'version: 1\n', 'Input/IA_Old.FrtInputAction': b'version: 1\n',
                   'Input/IA_Move.frtinputaction.old': b'version: 1\n'}
        for relative, data in sources.items():
            (content / relative).parent.mkdir(parents=True, exist_ok=True)
            (content / relative).write_bytes(data)
        listed = ['Models/Duck/Duck.gltf', 'Models/Duck/Duck0.bin', 'Models/Duck/DuckCM.png', 'Materials/floor_mat0.frt', 'Input/IAM_Old.frtinputmap',
                  'Input/IA_Old.FrtInputAction', 'Input/IA_Move.frtinputaction.old']
        cooked_sources = output / 'Metadata' / 'CookedSources.txt'
        cooked_sources.parent.mkdir(parents=True, exist_ok=True)

        def list_sources(lines):
            cooked_sources.write_bytes(''.join(f'/Project/{line}\n' for line in lines).encode('utf-8'))
        list_sources([line.lower() if 'Duck0' in line else line for line in listed])   # compared in lower case, as the packager does
        log = root / 'cook.log'
        report = {'assetList': self.assets}
        commands = []

        def check(cooked_for=target, code=0):
            def run(command, log, **_):
                commands.append([str(part) for part in command])
                with open(log, 'a', encoding='utf-8') as out:
                    out.write(f'cooked {len(self.assets)} asset(s) for {cooked_for} into X in 0.50 s: 1 chunk-file bytes, registry 1 bytes, '
                              f'cook id 1; built 0, hit {len(self.assets)}\n')
                return code, 0.5
            with mock.patch.object(verify, 'ROOT', root), mock.patch.object(verify, 'run', run), \
                    mock.patch.object(verify.Gate, 'env_for', lambda self, log: {}), \
                    mock.patch.object(verify.Gate, 'cook_report', staticmethod(lambda name, target: (Path('CookReport.json'), report))), \
                    mock.patch.object(verify.Gate, 'dump_chunk_hashes', lambda _, log, file: self.chunks[Path(file).stem]):
                try:
                    return self.gate.check_headless_cook(log, self.NAME)
                except verify.StepFailed as failure:
                    return failure
        result = check()
        self.assertNotIsInstance(result, verify.StepFailed, result)
        self.assertIn('vb and ib, no RtVertices chunk (no RHI)', result)
        self.assertIn('0 texture chunk(s)', result)
        self.assertEqual(commands[-1][1:], ['assets', f'-Project={root / "Templates" / self.NAME}', 'cook', f'--target={target}'])
        mesh = self.mesh_ids()[0]
        self.chunks[mesh][3] = ('f' * 40, True)
        self.assertIn(f'an RtVertices chunk (3) for {target}', str(check()))
        del self.chunks[mesh][3]
        report['assetList'] = self.assets + [{'assetType': 'frt.Texture', 'id': 'ab' + '0' * 14, 'path': '/Project/T.png'}]
        self.assertIn(f'lists 1 frt.Texture asset(s) for {target}, not 0', str(check()))
        report['assetList'] = self.assets
        self.assertIn(f'printed no "cooked <n> asset(s) for {target}" line', str(check(cooked_for='Win64-D3D12')))
        self.assertIn(f'the cook for {target}', str(check(code=1)))
        self.assertIn('its raw Content/ as a package copies it: 1 file(s), no model, image, material or older input source', str(check()))
        for unlisted in listed:
            with self.subTest(unlisted=unlisted):
                list_sources([line for line in listed if line != unlisted])
                self.assertIn(f'would copy 1 source(s) from {content}, e.g. {unlisted}', str(check()))
        list_sources(listed)
        cooked_sources.unlink()
        self.assertIn('CookedSources.txt cannot be read', str(check()))
        list_sources(listed)
        self.assertNotIsInstance(check(), verify.StepFailed, 'the golden cook again')

    def test_the_packages_own_cook_must_print_located_0_and_started_0(self):
        """M9c request R-V1: package() reads the package's own cook's "tools: located <n> started <n> ..." text line
        (CookCommandlets.cpp's PrintCookResult; FRT.bat package cooks without --json): located 0 and started 0 passes, and a
        cook that located or started a tool, or printed no such line - an asset stage's "[assets] tools:" line is not one -
        fails the step. FRT.bat package and the package's other checks are replaced."""
        output = self.output.parent / 'Package'
        for part in (f'{self.NAME}.exe', *(f'Engine/Content/Fonts/{name}' for name in verify.FONT_LICENSES), 'dxcompiler.dll', 'dxil.dll',
                     'D3D12/D3D12Core.dll'):
            (output / part).parent.mkdir(parents=True, exist_ok=True)
            (output / part).write_bytes(b'\0')
        log = self.output.parent / 'package.log'

        def package(tools):
            def run(command, log, **_):
                Path(log).write_text(f'Cooking {self.NAME} for {self.TARGET}...\ncooked 9 asset(s) for {self.TARGET} into X in 0.03 s: 1 '
                                     f'chunk-file bytes, registry 1 bytes, cook id 1; built 0, hit 9 (DDC 0, BuildState 9); translated 0, '
                                     f'imports 0\n{tools}Building {self.NAME} (Release-Default)...\n', encoding='utf-8')
                return 0, 1.0
            with mock.patch.object(verify, 'run', run), mock.patch.object(verify, 'DIRECT_STORAGE_VENDORED', output / 'none'), \
                    mock.patch.object(verify.Gate, 'env_for', lambda self, log: {}), \
                    mock.patch.object(verify.Gate, 'note_untracked_ddc_run', lambda self, name: None), \
                    mock.patch.object(verify.Gate, 'package_dir', lambda self, name, config='Release-Default': output), \
                    mock.patch.object(verify.Gate, 'check_package_materials', lambda self, output, name, cook: 'materials'), \
                    mock.patch.object(verify.Gate, 'check_package_textures', lambda self, output, name, cook: 'textures'), \
                    mock.patch.object(verify.Gate, 'check_package_models', lambda self, output, name, cook, log: 'models'):
                try:
                    return self.gate.package(log, self.NAME)
                except verify.StepFailed as failure:
                    return failure
        result = package('tools: located 0 started 0 exports 0 retries 0 kills 0\r\n')
        self.assertNotIsInstance(result, verify.StepFailed, result)
        self.assertIn('its cook: tools: located 0 started 0', result)
        self.assertIn('materials; textures; models', result, 'the package\'s other checks ran after it')
        for what, tools in (('located', 'tools: located 1 started 0 exports 0 retries 0 kills 0\n'),
                            ('started', 'tools: located 1 started 1 exports 1 retries 0 kills 0\n'),
                            ('no line', ''),
                            ('only an asset stage\'s line', '[assets] tools: located 0 started 0 exports 0 retries 0 kills 0\n')):
            with self.subTest(what=what):
                result = package(tools)
                self.assertIsInstance(result, verify.StepFailed, what)
                self.assertIn(f'{self.NAME}: the package\'s cook printed', str(result))
                self.assertIn('not located 0 and started 0', str(result))
        self.assertIn('printed 1 "tools: located <n> started <n> exports <n> retries <n> kills <n>" line(s) [(1, 1)]',
                      str(package('tools: located 1 started 1 exports 1 retries 0 kills 0\n')))
        self.assertIn('printed 0 "tools: located', str(package('')))
        self.assertNotIsInstance(package('tools: located 0 started 0 exports 0 retries 0 kills 0\n'), verify.StepFailed, 'zero again')

    def test_a_texture_chunk_is_looked_for_at_its_loose_path(self):
        """check_package_textures finds a texture's chunk at its loose path alone, as check_package_models a model's (R9b's note):
        moved elsewhere under Content/, the count of chunk files holds and the step still fails."""
        output = self.output.parent / 'Textures'
        texture_id = 'ab' + '0' * 13 + '1'
        report = {'assetList': [{'assetType': 'frt.Texture', 'id': texture_id, 'path': '/Project/T.png'}]}
        loose = output / verify.Gate.loose_chunk_path(texture_id)
        loose.parent.mkdir(parents=True)
        loose.write_bytes(b'\0' * 7)
        with mock.patch.object(verify.Gate, 'cook_report', staticmethod(lambda name, target: (Path('CookReport.json'), report))), \
                mock.patch.dict(verify.COOK_TEXTURES, {self.NAME: 1}):
            self.assertIn('1 texture chunk(s)', self.gate.check_package_textures(output, self.NAME, self.cook(1)))
            moved = output / 'Content' / loose.name
            loose.replace(moved)
            with self.assertRaises(verify.StepFailed) as failure:
                self.gate.check_package_textures(output, self.NAME, self.cook(1))
        self.assertIn(f'(no {verify.Gate.loose_chunk_path(texture_id)})', str(failure.exception))

    def test_the_cooks_count_holds_the_models_and_meshes_for_both_targets(self):
        self.output.mkdir(parents=True, exist_ok=True)
        for target in verify.COOK_TARGETS:
            textures = verify.COOK_TEXTURES[self.NAME] if target in verify.TEXTURE_COOK_TARGETS else 0
            base = verify.BASE_COOKED[(self.NAME, target)] + textures
            with self.subTest(target=target):
                detail = self.gate.check_package_materials(self.output, self.NAME, self.cook(base + 2 * self.pairs, target))
                self.assertIn(f'{self.pairs} models and {self.pairs} meshes', detail)
                for short, named in ((2 * self.pairs, 'COOK_MODELS'), (1, 'COOK_MESHES')):
                    with self.assertRaises(verify.StepFailed) as failure:
                        self.gate.check_package_materials(self.output, self.NAME, self.cook(base + 2 * self.pairs - short, target))
                    self.assertIn(f'({named})', str(failure.exception))

    def test_a_material_source_or_an_older_input_file_anywhere_in_a_package_fails(self):
        cook = self.cook(verify.BASE_COOKED[(self.NAME, self.TARGET)] + verify.COOK_TEXTURES[self.NAME] + 2 * self.pairs)
        content = self.output / 'Content'
        (content / 'Input').mkdir(parents=True, exist_ok=True)
        (content / 'Input' / 'IAM_Fly.frt').write_bytes(b'$type: frt.InputActionMap\n')
        self.assertIn('no older input file', self.gate.check_package_materials(self.output, self.NAME, cook))
        for name, data in (('Input/IAM_Old.frtinputmap', b'version: 1\n'), ('Input/IA_Old.FRTINPUTACTION', b'version: 1\n'),
                           ('Input/IA_Move.frtinputaction.old', b'version: 1\n'), ('Input/IAM.FrtInputLayout', b'version: 1\n'),
                           ('Input/Old.frtmat.yml', b'{}'), ('Input/Rock.frt', b'$type: frt.Material\n')):
            with self.subTest(name=name):
                (content / name).write_bytes(data)
                with self.assertRaises(verify.StepFailed) as failure:
                    self.gate.check_package_materials(self.output, self.NAME, cook)
                self.assertIn(f'1 material or older input source(s) in the package, e.g. {Path("Content") / name}', str(failure.exception))
                (content / name).unlink()

    def test_a_packaged_run_that_imported_or_used_another_count_of_cooked_meshes_fails(self):
        def line(cooked, imports):
            return (f'[assets] geometry: used {cooked + 7} (cooked {cooked}, transient 7), published {cooked + 7}, replaced 0, released 0 '
                    f'(lru 0), kept 0.0 MiB, uploaded 9.5 MiB, wait 1.2 ms total, 0.4 ms max, blas built {cooked + 7} (cooked {cooked}, deferred 0), '
                    f'compacted 10, blas 3.1 MiB, imports {imports}, heaps 1 (16.0 MiB placed)\n')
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

    def test_the_counts_follow_the_registry_goldens(self):
        """COOK_MODELS and COOK_MESHES from each template's Core-Test/Assets/Golden/Registry-<T>.txt, never a run: every frt.Model
        record the cook converts (cook=Auto), and its mesh:#flat sub-entry, the one mesh the Mesh builder makes of it."""
        record = re.compile(r'^    record guid=[0-9a-f]{32} type=(\S+) importer=\S+ status=\S+ stamp=[0-9a-f]+ cook=(\S+)')
        for name in verify.TEMPLATES:
            models, meshes, kind = 0, 0, None
            for line in (verify.GOLDEN_DIR / f'Registry-{name}.txt').read_text(encoding='utf-8').splitlines():
                if match := record.match(line):
                    kind = match.group(1) if match.group(2) == 'Auto' else None
                    models += kind == 'frt.Model'
                elif line.startswith('    sub mesh:#flat ') and kind == 'frt.Model':
                    meshes += 1
                elif line.startswith('  file '):
                    kind = None
            self.assertEqual(verify.COOK_MODELS[name], models, name)
            self.assertEqual(verify.COOK_MESHES[name], meshes, name)


def geometry_line(used, cooked, transient, published=None, replaced=0, released=0, blas=None, blas_cooked=None, imports=0, lru=0, kept=0.0,
                  deferred=0):
    """An "[assets] geometry:" exit line (CAssetStage, M9a decision 44; M9b decision 34's lru, kept and deferred) with the counts
    given."""
    published = used if published is None else published
    blas = used if blas is None else blas
    blas_cooked = cooked if blas_cooked is None else blas_cooked
    return (f'[assets] geometry: used {used} (cooked {cooked}, transient {transient}), published {published}, replaced {replaced}, released '
            f'{released} (lru {lru}), kept {kept:.1f} MiB, uploaded 23.9 MiB, wait 35.5 ms total, 35.5 ms max, blas built {blas} (cooked '
            f'{blas_cooked}, deferred {deferred}), compacted {blas}, blas 9.5 MiB, imports {imports}, heaps 1 (25.3 MiB placed)\n')


def reload_line(before=135, after=135, builds=0, reads=0, imports=0, uploads=0, blas=0, transient=7, revived=117, frames=4):
    """A "[module] reload:" line (CAssetStage::LogModuleReload, M9a decision 44) with the figures given."""
    return (f'[module] reload: resident {before} -> {after}, builds {builds}, reads {reads}, imports {imports}, cooked mesh uploads {uploads}, '
            f'cooked blas builds {blas}, transient meshes {transient}, slots revived {revived}, frames {frames}\n')


class TemplateCounts(unittest.TestCase):
    """The M9a and M9b counts V9 checks runs against, as the templates' sources give them, never a run: TEMPLATE_DRAWN_TRANSIENTS
    (one model per SRenderModel::FromMesh call each BuildWorld makes: Demo's calls in DemoGame.cpp outside comments, Blank's one
    per BlankShapes.frt row), TEMPLATE_DRAWN_TRANSIENT_MESHES (M9b decision 22: one mesh slot per distinct mesh those calls make -
    Demo's distinct first arguments of FromMesh, Blank's distinct rows once their material and placement are left out),
    TEMPLATE_PORTAL_QUADS (the portals each BuildWorld spawns), TEMPLATE_MODELS and TEMPLATE_MESHES (the idle line's: cooked +
    drawn transient models or meshes + portal quads), and MESH_CONTENTS (the cooked meshes drawn: the preloaded glTFs; the
    transient meshes' generator calls, one per distinct mesh, as many as TEMPLATE_DRAWN_TRANSIENT_MESHES, each a "transient
    <call>" line of MESH_GOLDEN)."""

    def source(self, name):
        text = (verify.ROOT / 'Templates' / name / 'Source' / f'{name}Game.cpp').read_text(encoding='utf-8')
        return '\n'.join(line for line in text.splitlines() if not line.lstrip().startswith('//'))

    @staticmethod
    def from_mesh_meshes(source):
        """The first argument of each FromMesh( call in Source, its whitespace dropped: the mesh expression, which names the
        generator call (M9b decision 22: equal calls give equal streams and sections, so one mesh slot)."""
        meshes = []
        for match in re.finditer(r'FromMesh\(', source):
            depth, index, argument = 0, match.end(), []
            while index < len(source):
                char = source[index]
                if char in '([{':
                    depth += 1
                elif char in ')]}':
                    if depth == 0:
                        break
                    depth -= 1
                elif char == ',' and depth == 0:
                    break
                argument.append(char)
                index += 1
            meshes.append(re.sub(r'\s+', '', ''.join(argument)))
        return meshes

    def blank_rows(self):
        """BlankShapes.frt's rows, each {field: value text}."""
        rows, row = {}, None
        for line in (verify.ROOT / 'Templates' / 'Blank' / 'Content' / 'Data' / 'BlankShapes.frt').read_text(encoding='utf-8').splitlines():
            if match := re.match(r'^  (\w+):$', line):
                row = rows.setdefault(match.group(1), {})
            elif row is not None and (match := re.match(r'^    (\w+): (.*)$', line)):
                row[match.group(1)] = match.group(2).strip()
        return rows

    def test_the_drawn_transients_and_portal_quads_follow_the_game_modules(self):
        demo = self.source('Demo')
        self.assertEqual(verify.TEMPLATE_DRAWN_TRANSIENTS['Demo'], demo.count('FromMesh('))
        self.assertEqual(verify.TEMPLATE_PORTAL_QUADS['Demo'], len(re.findall(r'->Portal = ', demo)))
        blank = self.source('Blank')
        self.assertEqual(blank.count('FromMesh('), 1, 'Blank spawns one model per row of its shapes table, in one loop')
        rows = re.findall(r'^  (\w+):$', (verify.ROOT / 'Templates' / 'Blank' / 'Content' / 'Data' / 'BlankShapes.frt').read_text(encoding='utf-8'),
                          re.MULTILINE)
        self.assertEqual(verify.TEMPLATE_DRAWN_TRANSIENTS['Blank'], len(rows), rows)
        self.assertEqual(verify.TEMPLATE_PORTAL_QUADS['Blank'], len(re.findall(r'->Portal = ', blank)))
        for name in verify.TEMPLATES:
            self.assertEqual(verify.TEMPLATE_MODELS[name], verify.TEMPLATE_GLTF_MODELS[name] + verify.TEMPLATE_DRAWN_TRANSIENTS[name]
                             + verify.TEMPLATE_PORTAL_QUADS[name], name)
            self.assertEqual(verify.TEMPLATE_MESHES[name], verify.TEMPLATE_GLTF_MODELS[name] + verify.TEMPLATE_DRAWN_TRANSIENT_MESHES[name]
                             + verify.TEMPLATE_PORTAL_QUADS[name], name)

    def test_the_drawn_transient_meshes_are_the_distinct_meshes_of_the_game_modules_calls(self):
        """M9b decision 22: RegisterTransient shares an identical mesh still held, so a world's transient meshes are its distinct
        FromMesh meshes - Demo's Sphere and Light 1 both GenerateSphere(.3f, 30u, 30u), one slot - and Blank's distinct rows
        (Mesh and its shape fields; a row's Material and Translation do not make another mesh)."""
        demo = self.from_mesh_meshes(self.source('Demo'))
        self.assertEqual(len(demo), verify.TEMPLATE_DRAWN_TRANSIENTS['Demo'], demo)
        self.assertEqual(verify.TEMPLATE_DRAWN_TRANSIENT_MESHES['Demo'], len(set(demo)), demo)
        self.assertEqual(demo.count('mesh::GenerateSphere(.3f,30u,30u)'), 2, 'the Sphere and Light 1 share their mesh')
        rows = self.blank_rows()
        self.assertEqual(len(rows), verify.TEMPLATE_DRAWN_TRANSIENTS['Blank'], rows)
        shapes = {tuple(sorted((key, value) for key, value in row.items() if key not in ('Material', 'Translation'))) for row in rows.values()}
        self.assertEqual(verify.TEMPLATE_DRAWN_TRANSIENT_MESHES['Blank'], len(shapes), shapes)

    def test_the_mesh_contents_follow_the_game_modules_and_the_golden(self):
        models, transients = verify.Gate.mesh_golden()
        constant = re.compile(r'constexpr assets::SAssetRefConst (\w+) =\s+FRT_ASSET\("[0-9a-f]{32}", "([^"]+)"\);')
        for name in verify.TEMPLATES:
            cooked, calls = verify.MESH_CONTENTS[name]
            paths = dict(constant.findall(self.source(name)))
            preload = re.search(r'Preload\(\s*\{([^}]*)\}\s*\)', self.source(name))
            gltfs = sorted(paths[ref.strip()] for ref in preload.group(1).split(',') if paths.get(ref.strip(), '').endswith('.gltf'))
            self.assertEqual(sorted(cooked), gltfs, name)
            self.assertEqual(len(cooked), verify.TEMPLATE_GLTF_MODELS[name], name)
            self.assertEqual(len(calls), verify.TEMPLATE_DRAWN_TRANSIENT_MESHES[name], name)
            self.assertEqual(len(set(calls)), len(calls), f'{name}: one line per distinct transient mesh (M9b decision 22)')
            for path in cooked:
                self.assertIn(path, models, f'{name}: {path} has a golden line')
            for call in calls:
                self.assertIn(call, transients.values(), f'{name}: {call} has a golden transient line')


class MeshContents(unittest.TestCase):
    """check_smoke_meshes (M9a decision 47) over smoke output this test writes from MESH_GOLDEN itself: a run that read back
    exactly the template's MESH_CONTENTS - each cooked mesh's line its model's golden line, the transients' lines the golden's
    transient lines of the distinct meshes the world draws, one each (M9b decision 22) - passes; a hash moved, a mesh missing or
    one too many (the hidden portal quad, say, or M9a's second sphere), another call in a transient's place and a count line that
    disagrees fail."""

    def setUp(self):
        self.gate = verify.Gate(verify.parse_options(['--quick']))
        self.models, self.transients = verify.Gate.mesh_golden()
        self.calls = {call: hashes for hashes, call in self.transients.items()}

    def line(self, what, hashes):
        return f'[smoke] mesh contents: {what} ' + ' '.join(f'{key} {value}' for key, value in zip(verify.Gate.MESH_CONTENTS_KEYS, hashes)) + '\n'

    def output(self, name, cooked=None, calls=None, done=None):
        expected_cooked, expected_calls = verify.MESH_CONTENTS[name]
        cooked = expected_cooked if cooked is None else cooked
        calls = expected_calls if calls is None else calls
        text = ''.join(self.line(path, self.models[path]) for path in cooked) + ''.join(self.line('transient', self.calls[call]) for call in calls)
        count = len(cooked) + len(calls) if done is None else done
        return text + (f'[smoke]   ok    mesh contents: {count} of {count} published mesh(es) read back from the GPU ({len(cooked)} cooked, '
                       f'{count - len(cooked)} transient)\n')

    def check(self, name, text):
        try:
            return self.gate.check_smoke_meshes(name, text, 'log')
        except verify.StepFailed as failure:
            return failure

    def test_each_templates_meshes_equal_to_the_golden_pass(self):
        for name in verify.TEMPLATES:
            with self.subTest(name=name):
                cooked, calls = verify.MESH_CONTENTS[name]
                result = self.check(name, self.output(name))
                self.assertNotIsInstance(result, verify.StepFailed, result)
                self.assertIn(f'mesh contents: {len(cooked) + len(calls)} checked against {verify.MESH_GOLDEN} ({len(cooked)} cooked, {len(calls)} '
                              f'transient), 0 differ', result)

    def test_a_moved_hash_a_missing_or_extra_mesh_another_call_or_a_wrong_count_fails(self):
        name = 'Demo'
        cooked, calls = verify.MESH_CONTENTS[name]
        text = self.output(name)
        portal = next(call for call in self.calls if call.startswith('BuildPortalQuad'))
        other = next(call for call in self.calls if call not in calls)
        for what, broken in (('a cooked vb moved', text.replace(f'vb {self.models[cooked[0]][0]}', f'vb {"0" * 40}', 1)),
                             ('a transient sec moved', text.replace(f'sec {self.calls[calls[0]][3]}', f'sec {"0" * 40}', 1)),
                             ('a cooked mesh missing', self.output(name, cooked=cooked[1:])),
                             ('a transient missing', self.output(name, calls=calls[1:])),
                             ('the hidden portal quad read back', self.output(name, calls=calls + (portal,))),
                             ('another call in a transient\'s place', self.output(name, calls=calls[:-1] + (other,))),
                             ('M9a\'s two spheres for the one shared mesh', self.output(name, calls=calls + tuple(call for call in calls if 'Sphere' in call))),
                             ('a count line that disagrees', self.output(name, done=len(cooked) + len(calls) + 1)),
                             ('no count line', text.split('[smoke]   ok')[0])):
            with self.subTest(what=what):
                self.assertIsInstance(self.check(name, broken), verify.StepFailed)


class SmokeRegistryLines(unittest.TestCase):
    """check_smoke_registry over smoke output this test writes: every panel's line has to be there, and in a template of
    SMOKE_TEXTURES the Content Browser and the Data Browser have to find textures."""
    LINES = ('[smoke]   ok    registry: 40 records, initial scan 12 ms\n',
             '[smoke]   ok    the Content Browser finds 9 asset(s) with type:Texture\n',
             '[smoke]   ok    the Asset problems panel lists 2 problem(s) in 1 asset(s), as RunValidation does with its options\n',
             '[smoke]   ok    the Data Browser shows 9 of 9 record(s) of type:frt.Texture with a Width column\n',
             '[smoke]   ok    the read-only registry runs the meta lifecycle, reporting only\n')

    def check(self, name, text):
        gate = verify.Gate(verify.parse_options(['--quick']))
        with mock.patch.object(gate, 'read_initial_scan'):
            return gate.check_smoke_registry(name, 'Development', text, 'log')

    def test_a_run_with_every_line_passes_and_names_what_was_found(self):
        for name in verify.TEMPLATES:
            with self.subTest(name=name):
                self.assertEqual('registry: 40 records, 9 textures, 2 problems, initial scan 12 ms', self.check(name, ''.join(self.LINES)))

    def test_a_run_without_one_of_the_lines_fails(self):
        for left_out in self.LINES:
            with self.subTest(left_out=left_out), self.assertRaises(verify.StepFailed):
                self.check('Demo', ''.join(line for line in self.LINES if line != left_out))

    def test_a_browser_that_finds_no_texture_fails_where_the_template_has_some(self):
        text = ''.join(self.LINES).replace('finds 9', 'finds 0')
        self.assertIn('0 textures', self.check('Blank', text))
        with self.assertRaisesRegex(verify.StepFailed, 'the Content Browser of Demo finds no texture'):
            self.check('Demo', text)


class SmokeBrowserLines(unittest.TestCase):
    """The lines of the Content Browser's steps (Editor/Source/SmokeBrowser.cpp) that the smoke steps ask for: in place
    (check_browser_look), and on a scratch copy with and without a repository (check_browser_edits), as an editor wrote them."""
    LOOK = ('[smoke]   ok    browser look: 6 folder(s) and 12 material(s) of /Project are drawn, two pickers are drawn, '
            "/Project/Models/Duck/Duck_mat0.frt was picked and is open; none of the 129 files of the project and the engine's content changed\n")
    # By part, the lines of a run with a repository, in its order; those of EVERYWHERE are a run's without one.
    PARTS = {
        'create': 'browser create: /Project/SmokeBrowser/M_Made.frt was made, renamed to M_Renamed.frt with its GUID kept, deleted, and is gone after three undos, '
                  'each of which put every file back',
        'import': 'browser import: of two files the one with a taken name stands beside the first as T_Taken_1.png, T_Taken.png kept its bytes, and '
                  'both are gone after an undo, all else as it was',
        'rename': 'browser rename: the plan for 8773302468495022225.jpg warned that /Project/Models/Sponza/Sponza.gltf names it by its path; renamed, '
                  'the model was read 1 time(s) more and is drawn, without BUILD001; undone, every file has its old bytes',
        'move': 'browser move: /Project/Models/Duck with its 5 assets went to /Project/SmokeBrowser/Duck and back by undo, each with its GUID and '
                'its bytes, while the file watcher was on',
        'replace': 'browser replace: slot 0 of /Project/Models/Duck/Duck.gltf showed a copy of Duck_mat0.frt (75a86c00290311dc) that took its place, and the material '
                   'again when the copy was deleted with "Replace with"; at the end the material\'s meta keeps the copy\'s path, and no other file is changed',
        'duplicate': 'browser duplicate: /Project/Models/Duck and its 5 assets were copied to /Project/SmokeBrowser/Copied: 6 references stay in the '
                     'copy, 0 go elsewhere and none to the original',
        'problems': "browser problems: the panel lists by itself the 3 problem(s) that validate finds, and draws REF001 of M_Broken.frt; the browser's "
                    'is:problem lists the 1 asset(s) of /Project that have one (2 problem(s) are of no such asset)',
        'keys': 'browser keys: Ctrl+F, a name, Down, F2, a name and Enter moved /Project/SmokeBrowser/M_Keys.frt to M_Typed.frt, and Ctrl+Z moved it '
                'back with its bytes',
        'drag': 'browser drag: /Project/SmokeBrowser/M_Keys.frt stayed where it was after Esc, and is /Project/SmokeBrowser/Box/M_Keys.frt after the '
                'drop',
        'dialog': 'browser dialog: Delete left /Project/SmokeBrowser/M_Picked.frt alone while a dialog was open; without one it asked, and '
                  '"Cancel" kept the file',
        'open': "browser open: Ctrl+T, a name and Enter in the editor's own picker opened /Project/SmokeBrowser/Box/M_Keys.frt",
        'closing': 'browser closing: "Save and close" could not save /Project/SmokeBrowser/M_Picked.frt (it changed on disk since it was read), so the '
                   'dialog came again; after "Cancel" the editor is open',
        'clean-up': 'browser clean-up: /Project/SmokeBrowser is gone, every other file is as it was before the first step but '
                    "/Project/Models/Duck/Duck_mat0.frt.meta, and the 9 files that its commands deleted are in the project's Local "
                    'folder',
    }
    EVERYWHERE = ('rename', 'move', 'replace', 'duplicate', 'clean-up')
    DISCARD = ('[smoke]   ok    browser discard: /Project/Models/Duck/Duck_mat0.frt is open with an edit that is not saved: "Discard all and close" is '
               'to end the run\n')
    CLOSE = '[smoke] PASSED\n[smoke] step: browser discard: the editor closes and saves nothing\n'

    def setUp(self):
        self.gate = verify.Gate(verify.parse_options(['--quick']))
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.project = Path(folder.name)

    def edits(self, parts, repository, end=DISCARD + CLOSE, diff=b''):
        text = ''.join(f'[smoke]   ok    {self.PARTS[part]}\n' for part in parts) + end
        with mock.patch.object(verify, 'output_of', lambda command: diff):
            return self.gate.check_browser_edits(text, repository, self.project, 'the copy is kept')

    def test_the_look_in_place(self):
        self.assertEqual(self.gate.check_browser_look('Demo', self.LOOK, 'log'), 'the browser and two pickers drawn, 129 files unchanged')
        for broken in ('', self.LOOK.replace('ok   ', 'FAIL '), self.LOOK.replace(' 6 folder', ' 0 folder'), self.LOOK.replace(' 12 mat', ' 0 mat'),
                       self.LOOK.replace(' 129 files', ' 0 files'), self.LOOK.replace(' changed', ' changed; a file of the project is new'),
                       self.LOOK.replace(" and the engine's content", '')):
            with self.subTest(broken=broken), self.assertRaises(verify.StepFailed):
                self.gate.check_browser_look('Demo', broken, 'log')

    def test_a_run_leaves_what_the_editor_remembers_alone(self):
        before = verify.editor_state_files(self.project)
        self.assertEqual(before, {})
        self.gate.check_editor_state('the run', self.project, before, 'log')
        state = self.project / 'Local' / 'Editor' / 'AssetEditor.yml'
        state.parent.mkdir(parents=True)
        state.write_text('panels: {}\n', encoding='utf-8')
        for what, change in (('new', lambda: None), ('written', lambda: state.write_text('panels: { Assets: true }\n', encoding='utf-8')),
                             ('gone', state.unlink)):
            with self.subTest(what=what):
                before = verify.editor_state_files(self.project) if what != 'new' else {}
                change()
                with self.assertRaisesRegex(verify.StepFailed, r'^the run wrote what the editor remembers of the project, .*: AssetEditor\.yml '):
                    self.gate.check_editor_state('the run', self.project, before, 'log')
        (self.project / 'Local' / 'Launcher').mkdir()
        (self.project / 'Local' / 'Launcher' / 'log.txt').write_text('x', encoding='utf-8')
        self.assertEqual(verify.editor_state_files(self.project), {}, 'the rest of Local is the runs\' own')

    def test_a_run_with_every_line_passes(self):
        self.assertEqual(self.edits(self.PARTS, True), "13 parts of the browser's steps, closed over an unsaved Duck_mat0.frt, which is as it was")
        self.assertEqual(self.edits(self.EVERYWHERE, False, end=''), "5 parts of the browser's steps")
        self.assertEqual(len(self.PARTS), len(verify.Gate.SCRATCH_BROWSER_CHECKS))

    def test_a_part_without_its_line_fails(self):
        for repository, parts in ((True, tuple(self.PARTS)), (False, self.EVERYWHERE)):
            for left_out in parts:
                with self.subTest(repository=repository, left_out=left_out), self.assertRaisesRegex(verify.StepFailed, '^no check of '):
                    self.edits([part for part in parts if part != left_out], repository)

    def test_a_line_that_says_something_else_is_no_line_of_its_part(self):
        for part, old, new in (
                ('create', 'is gone after three undos', 'is there after three undos'), ('create', 'deleted, ', ''), ('create', 'put every file back', 'left a file'),
                ('import', '_1.png', '.png'), ('import', 'all else as it was', 'something else gone too'), ('rename', 'its old bytes', 'other bytes'),
                ('rename', '8773302468495022225', 'Another'), ('rename', 'Sponza/Sponza.gltf', 'Duck/Duck.gltf'), ('rename', 'read 1 time', 'read 0 time'),
                ('rename', 'without BUILD001', 'with BUILD001'), ('move', 'its 5 assets', 'its 0 assets'), ('move', 'and back by undo', 'and stayed'),
                ('move', ' and its bytes', ''),
                ('replace', 'no other file is changed', 'another file is changed'), ('duplicate', 'its 5 assets', 'its 0 assets'), ('duplicate', ' 6 references', ' 0 references'),
                ('duplicate', 'none to the original', 'one to the original'), ('problems', 'the 3 problem', 'the 0 problem'),
                ('problems', 'the 1 asset', 'the 0 asset'), ('problems', 'REF001', 'REF002'), ('problems', ' by itself', ''),
                ('problems', 'draws REF001', 'lists REF001'), ('keys', 'Ctrl+Z moved it back', 'Ctrl+Z did nothing'),
                ('keys', ' with its bytes', ''),
                ('drag', 'stayed where it was', 'moved'), ('dialog', 'alone', 'gone'), ('dialog', '; without one it asked, and "Cancel" kept the file', ''),
                ('dialog', 'kept the file', 'deleted the file'), ('open', "the editor's own picker opened", "a picker of the run's own opened"),
                ('closing', 'changed on disk', 'is read-only'), ('closing', 'the editor is open', 'the editor is closed'),
                ('clean-up', 'is gone', 'is there'), ('clean-up', 'every other file is', 'not every other file is'), ('clean-up', 'the 9 files', 'the 0 files')):
            with self.subTest(part=part, new=new):
                self.assertIn(old, self.PARTS[part])
                with mock.patch.dict(self.PARTS, {part: self.PARTS[part].replace(old, new)}), self.assertRaisesRegex(verify.StepFailed, '^no check of '):
                    self.edits(self.PARTS, True)

    def test_the_one_load_that_the_replaced_material_fails_leaves_the_text(self):
        step = 'browser replace: the copy is deleted, and the material takes its place'
        begins, ends = f'[smoke] step: {step}\n', f'[smoke]   ok    {step}\n'
        load = ('[assets] LOAD001 75a86c00290311dc: its asset changed into one this slot cannot hold (removed, or now another type); the old '
                'payload stays until it is released\n')
        light = '[lights] selection: sun 0.210\n'
        line = f'[smoke]   ok    {self.PARTS["replace"]}\n'
        another = load.replace('75a86c00290311dc', '85a86c00290311dc')

        def split(text):
            return self.gate.split_browser_expected_load(text + line).removesuffix(line)

        self.assertEqual(split(begins + load + ends + light), begins + ends + light)
        self.assertEqual(split(begins + light + load.replace('\n', '\r\n') + ends), begins + light + ends)
        self.assertEqual(split(begins + load + load + ends), begins + load + ends, 'one of them alone')
        self.assertEqual(split(begins + another + load + ends), begins + another + ends, 'not another asset\'s')
        self.assertEqual(self.gate.split_browser_expected_load(begins + load + ends), begins + load + ends, 'whose it was is not said')
        for other in (begins + ends, load + begins + ends, begins + ends + load, begins + load, load, begins + load.replace('LOAD001', 'LOAD002') + ends,
                      begins + another + ends, begins + load.replace('75a86c00290311dc', '/Project/Models/Duck/Duck.gltf') + ends,
                      begins + load.replace('its asset changed into one this slot cannot hold (removed, or now another type)', 'its reload failed') + ends):
            with self.subTest(other=other):
                self.assertEqual(split(other), other)

    def test_a_run_that_did_not_end_through_the_dialog_fails(self):
        for what, end in (('no line', self.CLOSE), ('another end', self.DISCARD + '[smoke] PASSED\n'), ('the other way round', self.DISCARD + self.CLOSE.split('\n')[1] + '\n'
                                                                                                  + self.CLOSE.split('\n')[0] + '\n'),
                          ('a failed run', self.DISCARD + self.CLOSE.replace('PASSED', 'FAILED: 1 check(s)'))):
            with self.subTest(what=what), self.assertRaisesRegex(verify.StepFailed, 'did not end through "Discard all and close"'):
                self.edits(self.PARTS, True, end=end)

    def test_what_the_steps_left_behind_fails(self):
        for diff in (b'Content/Models/Duck/Duck_mat0.frt\n', None):
            with self.subTest(diff=diff), self.assertRaisesRegex(verify.StepFailed, 'Content/Models/Duck/Duck_mat0.frt is not as it was'):
                self.edits(self.PARTS, True, diff=diff)
        folder = self.project / 'Content' / 'SmokeBrowser'
        folder.mkdir(parents=True)
        for repository in (True, False):
            with self.subTest(repository=repository), self.assertRaisesRegex(verify.StepFailed, 'left Content/SmokeBrowser'):
                self.edits(self.PARTS, repository)
        folder.rmdir()
        state = self.project / 'Local' / 'Editor' / 'AssetEditor.yml'
        state.parent.mkdir(parents=True)
        state.touch()
        with self.assertRaisesRegex(verify.StepFailed, 'remembers for its user: AssetEditor.yml'):
            self.edits(self.PARTS, True)


class GeometryLines(unittest.TestCase):
    """The GpuGeometry pool's counts in place (M9a decisions 25, 44; M9b decisions 15, 22): check_geometry_line - a run that
    edits nothing has used = published = the world's cooked meshes once plus its drawn transient meshes once per build, replaced
    0, the reloads' transient meshes released, and blas built = used (since M9b's C4 one BLAS per record, shared by the models
    over one mesh with equal opacity: on the templates one per drawn mesh), cooked ones once - check_smoke_geometry (the smoke
    test's first-idle line: 3 buffers and one BLAS per drawn mesh), the idle line's model and mesh counts (check_asset_loads)
    and the module reload line (check_module_reload_figures)."""

    def setUp(self):
        self.gate = verify.Gate(verify.parse_options(['--quick']))

    def test_an_exact_line_passes_and_every_count_off_by_one_fails(self):
        for name in verify.TEMPLATES:
            cooked, meshes, models = (verify.TEMPLATE_GLTF_MODELS[name], verify.TEMPLATE_DRAWN_TRANSIENT_MESHES[name],
                                      verify.TEMPLATE_DRAWN_TRANSIENTS[name])
            for reloads in (0, 1, 2):
                transient = meshes * (1 + reloads)
                used = cooked + transient
                blas = cooked + meshes * (1 + reloads)   # one record per drawn mesh (M9b decision 15)
                with self.subTest(name=name, reloads=reloads):
                    good = dict(used=used, cooked=cooked, transient=transient, released=meshes * reloads, blas=blas)
                    self.assertIn(f'used {used} (cooked {cooked}, transient {transient}), blas built {blas}',
                                  self.gate.check_geometry_line(geometry_line(**good), 'log', name, reloads))
                    for field in ('used', 'cooked', 'transient', 'published', 'replaced', 'released', 'blas', 'blas_cooked'):
                        broken = dict(good)
                        broken[field] = {'published': used, 'replaced': 0, 'blas_cooked': cooked}.get(field, broken.get(field, 0)) + 1
                        with self.assertRaises(verify.StepFailed, msg=f'{field} off by one'):
                            self.gate.check_geometry_line(geometry_line(**broken), 'log', name, reloads)
                    if models != meshes:
                        # M9a's line: one mesh slot per model (no deduplication), so used = published = blas built.
                        m9a = models * (1 + reloads)
                        with self.assertRaises(verify.StepFailed, msg='M9a\'s counts'):
                            self.gate.check_geometry_line(geometry_line(cooked + m9a, cooked, m9a, released=models * reloads), 'log', name, reloads)
                        # M9b's C2 alone: one mesh per distinct mesh, but one BLAS per drawn model (no shared records).
                        with self.assertRaises(verify.StepFailed, msg='C2\'s BLAS count'):
                            self.gate.check_geometry_line(geometry_line(**dict(good, blas=cooked + models * (1 + reloads))), 'log', name, reloads)
        with self.assertRaises(verify.StepFailed):
            self.gate.check_geometry_line('[assets] exit: released 0 game payloads, 0 leaked\n', 'log', 'Demo', 0)

    def test_the_geometry_line_parses_every_field_by_name_and_the_m9a_form_no_longer_matches(self):
        """M9b decision 34's extended exit line (CAssetStage's format, AssetStageTest's pinned text): every field is read by its
        group's name, the three new ones (lru, kept, deferred) between the M9a fields they follow; the M9a form, which lacks
        them, is no geometry line any more."""
        line = ('[assets] geometry: used 10 (cooked 3, transient 7), published 17, replaced 1, released 2 (lru 1), kept 2.0 MiB, uploaded '
                '3.0 MiB, wait 4.5 ms total, 1.5 ms max, blas built 10 (cooked 3, deferred 4), compacted 9, blas 0.5 MiB, imports 6, heaps 1 '
                '(4.0 MiB placed)\n')
        match = verify.Gate.ASSETS_GEOMETRY_LINE.search(line)
        self.assertIsNotNone(match)
        self.assertEqual(match.groupdict(), {
            'used': '10', 'cooked': '3', 'transient': '7', 'published': '17', 'replaced': '1', 'released': '2', 'lru': '1', 'kept': '2.0',
            'uploaded': '3.0', 'wait': '4.5', 'wait_max': '1.5', 'blas': '10', 'blas_cooked': '3', 'deferred': '4', 'compacted': '9',
            'blas_mib': '0.5', 'imports': '6', 'heaps': '1', 'placed': '4.0'})
        self.assertEqual(len(match.groups()), len(match.groupdict()), 'every group named')
        built = verify.Gate.ASSETS_GEOMETRY_LINE.search(geometry_line(10, 3, 7, released=2, lru=1, kept=2.0, deferred=4, imports=6))
        self.assertEqual((built['released'], built['lru'], built['kept'], built['deferred'], built['imports']), ('2', '1', '2.0', '4', '6'))
        m9a = ('[assets] geometry: used 10 (cooked 3, transient 7), published 17, replaced 0, released 2, uploaded 3.0 MiB, wait 0.0 ms total, '
               '0.0 ms max, blas built 10 (cooked 3), compacted 10, blas 0.0 MiB, imports 0, heaps 1 (4.0 MiB placed)\n')
        self.assertIsNone(verify.Gate.ASSETS_GEOMETRY_LINE.search(m9a))

    def test_the_smoke_tests_first_idle_line(self):
        for name in verify.TEMPLATES:
            drawn = verify.TEMPLATE_GLTF_MODELS[name] + verify.TEMPLATE_DRAWN_TRANSIENT_MESHES[name]
            models = verify.TEMPLATE_GLTF_MODELS[name] + verify.TEMPLATE_DRAWN_TRANSIENTS[name]

            def line(used=drawn, cooked=verify.TEMPLATE_GLTF_MODELS[name], transient=verify.TEMPLATE_DRAWN_TRANSIENT_MESHES[name],
                     buffers=verify.GEOMETRY_BUFFERS_PER_MESH * drawn, published=drawn, blas=drawn, blas_cooked=verify.TEMPLATE_GLTF_MODELS[name]):
                return (f'[smoke]   ok    geometry at the first idle: used {used} (cooked {cooked}, transient {transient}), {buffers} buffers, '
                        f'published {published}, blas built {blas} (cooked {blas_cooked}); compacted 0; drawn models {models}\n')
            with self.subTest(name=name):
                self.assertIn(f'{verify.GEOMETRY_BUFFERS_PER_MESH * drawn} buffers', self.gate.check_smoke_geometry(name, line(), 'log'))
                if name == 'Demo':
                    self.assertIn('9 meshes, 27 buffers, 9 BLASes', self.gate.check_smoke_geometry(name, line(), 'log'))
                    with self.assertRaises(verify.StepFailed, msg='M9a\'s first idle: 10 meshes, 30 buffers'):
                        self.gate.check_smoke_geometry(name, line(used=10, transient=7, buffers=30, published=10, blas=10), 'log')
                    with self.assertRaises(verify.StepFailed, msg='C2 alone: one BLAS per drawn model, 10'):
                        self.gate.check_smoke_geometry(name, line(blas=models), 'log')
                for field in ('used', 'cooked', 'transient', 'buffers', 'published', 'blas', 'blas_cooked'):
                    defaults = line.__defaults__
                    index = line.__code__.co_varnames.index(field)
                    arguments = list(defaults)
                    arguments[index] += 1
                    with self.assertRaises(verify.StepFailed, msg=field):
                        self.gate.check_smoke_geometry(name, line(*arguments), 'log')
                with self.assertRaises(verify.StepFailed):
                    self.gate.check_smoke_geometry(name, '', 'log')

    def test_the_idle_lines_models_and_meshes(self):
        def run_text(models, meshes):
            return (f'[assets] idle at frame 7: loaded 133 (data 0, raw 4, material 34, texture 73, model {models}, mesh {meshes}), failed 0, sync loads 0\n'
                    '[assets] exit: released 0 game payloads, 0 leaked\n')
        expected, expected_meshes = verify.TEMPLATE_MODELS['Demo'], verify.TEMPLATE_MESHES['Demo']
        self.assertEqual((expected, expected_meshes), (11, 10), 'M9b decision 22: Demo\'s Sphere and Light 1 are two models of one mesh')
        self.assertIn(f'model {expected}, mesh {expected_meshes}', self.gate.check_asset_loads(run_text(expected, expected_meshes), 'log',
                                                                                                models=expected, meshes=expected_meshes))
        for models, meshes in ((expected - 1, expected_meshes), (expected, expected_meshes + 1)):
            with self.subTest(models=models, meshes=meshes), self.assertRaises(verify.StepFailed):
                self.gate.check_asset_loads(run_text(models, meshes), 'log', models=expected, meshes=expected_meshes)

    def test_a_module_reload_line_with_any_cooked_work_or_another_transient_count_fails(self):
        for name in verify.TEMPLATES:
            transients = verify.TEMPLATE_DRAWN_TRANSIENT_MESHES[name]
            good = dict(transient=transients)
            match = verify.Gate.MODULE_RELOAD_FIGURES_LINE.search(reload_line(**good))
            self.assertEqual(self.gate.check_module_reload_figures(name, match, 'log')[7], transients)
            for field, value in (('imports', 1), ('uploads', 1), ('blas', 1), ('transient', transients + 1), ('frames', 3), ('builds', 1),
                                 ('after', 134)):
                with self.subTest(name=name, field=field), self.assertRaises(verify.StepFailed):
                    self.gate.check_module_reload_figures(name, verify.Gate.MODULE_RELOAD_FIGURES_LINE.search(reload_line(**dict(good, **{field: value}))),
                                                          'log')
            scratch = verify.Gate.MODULE_RELOAD_FIGURES_LINE.search(reload_line(builds=2, transient=transients))
            self.assertEqual(self.gate.check_module_reload_figures(name, scratch, 'log', scratch=True)[2], 2, 'a scratch copy\'s unsaved edit builds')


class BlasDeferredCapture(unittest.TestCase):
    """M9b decisions 17, 34 and 43 (sub-piece K2): the geometry line's deferred BLAS builds are 0 in every template run at the
    default BlasBuildsPerFrame (check_asset_loads' geometry line, check_geometry_line, check_packaged_geometry), and the full
    verify's BLAS_DEFERRED_CAPTURE step - Demo's raster capture in place at BlasBuildsPerFrame=1, byte-equal to the default
    capture of the same run - reads the derived deferred count (blas_deferred_at_one: the template's BLAS records less one)
    with blas built unchanged, and the default capture's frame (check_capture_frames), its spp count never compared."""

    def setUp(self):
        self.gate = verify.Gate(verify.parse_options(['--quick']))

    @staticmethod
    def counts(name):
        cooked, meshes = verify.TEMPLATE_GLTF_MODELS[name], verify.TEMPLATE_DRAWN_TRANSIENT_MESHES[name]
        return cooked, meshes, cooked + meshes

    def run_text(self, name, deferred, blas=None):
        """A dev host's run of Name with a renderer (its idle, textures, geometry and exit lines), the world built once."""
        cooked, meshes, drawn = self.counts(name)
        return ('[assets] idle at frame 7: loaded 133 (data 0, raw 4, material 34, texture 73, model 11, mesh 10), failed 0, sync loads 0\n'
                '[assets] textures: claimed 73 (distinct), published 73 (distinct), replaced 0, failed 0, issue-order breaks 0, '
                'claim-order breaks 0, uploaded 120.0 MiB, peak staging 64.0 MiB\n'
                + geometry_line(drawn, cooked, meshes, blas=blas, deferred=deferred)
                + '[assets] exit: released 0 game payloads, 0 leaked\n')

    def test_the_step_has_its_own_constant_and_the_derived_figure_is_the_blas_records_less_one(self):
        self.assertEqual(verify.BLAS_DEFERRED_CAPTURE, ('Demo', 'Raster', 'Development'))
        self.assertEqual(verify.BLAS_DEFERRED_ARGUMENTS, ('-Assets:BlasBuildsPerFrame=1',))
        self.assertIn(verify.BLAS_DEFERRED_CAPTURE[0], verify.CAPTURED_IN_PLACE)
        self.assertIn(verify.BLAS_DEFERRED_CAPTURE[2], verify.CAPTURE_CONFIGS)
        self.assertIn((verify.BLAS_DEFERRED_CAPTURE[1], True), [(kind, exact) for kind, _, exact in verify.CAPTURE_KINDS], 'a byte-exact kind')
        self.assertFalse(any('BlasBuildsPerFrame' in argument for argument in verify.CAPTURE_ARGUMENTS), 'decision 40: the one recipe stays')
        self.assertEqual((verify.Gate.blas_deferred_at_one('Demo'), verify.Gate.blas_deferred_at_one('Blank')), (8, 3))
        for name in verify.TEMPLATES:
            self.assertEqual(verify.Gate.blas_deferred_at_one(name), self.counts(name)[2] - 1, name)

    def test_deferred_is_zero_at_the_default_in_every_geometry_check(self):
        for name in verify.TEMPLATES:
            cooked, meshes, drawn = self.counts(name)
            with self.subTest(name=name):
                self.assertNotIn('deferred', self.gate.check_geometry_line(geometry_line(drawn, cooked, meshes), 'log', name, 0))
                self.assertIn('blas built', self.gate.check_asset_loads(self.run_text(name, 0), 'log', textures_line=True))
                self.assertIn('imports 0', self.gate.check_packaged_geometry(geometry_line(drawn, cooked, meshes), 'log', name, renderer=True))
                with self.assertRaises(verify.StepFailed) as failure:
                    self.gate.check_geometry_line(geometry_line(drawn, cooked, meshes, deferred=1), 'log', name, 0)
                self.assertIn('deferred 1, not 0', str(failure.exception))
                with self.assertRaises(verify.StepFailed):
                    self.gate.check_asset_loads(self.run_text(name, 1), 'log', textures_line=True)
                with self.assertRaises(verify.StepFailed):
                    self.gate.check_packaged_geometry(geometry_line(drawn, cooked, meshes, deferred=1), 'log', name, renderer=True)

    def test_the_deferred_run_reads_the_derived_count_with_blas_built_unchanged(self):
        for name in verify.TEMPLATES:
            cooked, meshes, drawn = self.counts(name)
            deferred = verify.Gate.blas_deferred_at_one(name)
            with self.subTest(name=name):
                self.assertIn(f'blas built {drawn} (deferred {deferred})',
                              self.gate.check_geometry_line(geometry_line(drawn, cooked, meshes, deferred=deferred), 'log', name, 0, deferred=deferred))
                self.assertIn(f'blas built {drawn}', self.gate.check_asset_loads(self.run_text(name, deferred), 'log', textures_line=True,
                                                                                 geometry_of=(name, 0), deferred=deferred))
                for wrong in (0, deferred - 1, deferred + 1):
                    with self.subTest(deferred=wrong), self.assertRaises(verify.StepFailed) as failure:
                        self.gate.check_asset_loads(self.run_text(name, wrong), 'log', textures_line=True, geometry_of=(name, 0), deferred=deferred)
                    self.assertIn(f'deferred {wrong}, not {deferred}', str(failure.exception))
                with self.assertRaises(verify.StepFailed, msg='blas built moved'):
                    self.gate.check_asset_loads(self.run_text(name, deferred, blas=drawn - 1), 'log', textures_line=True, geometry_of=(name, 0),
                                                deferred=deferred)

    def test_the_capture_frames_must_be_equal_and_the_spp_count_is_reported_only(self):
        def line(frame, spp):
            return (f'[automation] capture requested at frame {frame} ({spp} spp accumulated) camera 4.900000,2.200000,-1.500000 '
                    f'rotation 0.000000,0.000000,0.000000\n')
        detail = self.gate.check_capture_frames(line(400, 401), line(400, 393), 'default.log', 'deferred.log')
        self.assertIn('frame 400 in both', detail)
        self.assertIn('401 spp at the default, 393 at BlasBuildsPerFrame=1, not compared', detail)
        with self.assertRaises(verify.StepFailed) as failure:
            self.gate.check_capture_frames(line(400, 401), line(401, 401), 'default.log', 'deferred.log')
        self.assertIn('captured at frame 401 at BlasBuildsPerFrame=1, at frame 400 at the default', str(failure.exception))
        for default, deferred in ((line(400, 1), ''), ('', line(400, 1))):
            with self.assertRaises(verify.StepFailed):
                self.gate.check_capture_frames(default, deferred, 'default.log', 'deferred.log')

    # A capture line, as every scripted capture prints it.
    CAPTURE_LINE = ('[automation] capture requested at frame 400 (1 spp accumulated) camera 4.900000,2.200000,-1.500000 '
                    'rotation 0.000000,0.000000,0.000000\n')

    def capture_text(self, name, deferred):
        """A scripted capture run of Name in place (its idle, textures, geometry, exit and capture lines), the world built once,
        its geometry line reading Deferred deferred builds."""
        cooked, meshes, drawn = self.counts(name)
        textures = verify.TEMPLATE_TEXTURES[name]
        return (f'[assets] idle at frame 7: loaded 133 (data {verify.TEMPLATE_PLAY_DATA[name]}, raw {verify.ENGINE_FONTS}, material '
                f'{verify.TEMPLATE_MATERIALS[name]}, texture {textures}, model {verify.TEMPLATE_MODELS[name]}, mesh '
                f'{verify.TEMPLATE_MESHES[name]}), failed 0, sync loads 0\n'
                f'[assets] textures: claimed {textures} (distinct), published {textures} (distinct), replaced 0, failed 0, issue-order '
                'breaks 0, claim-order breaks 0, uploaded 1.0 MiB, peak staging 1.0 MiB\n'
                + geometry_line(drawn, cooked, meshes, deferred=deferred)
                + '[assets] exit: released 0 game payloads, 0 leaked\n' + self.CAPTURE_LINE)

    def run_step(self, default_deferred, default_from_captures_step):
        """Gate.blas_deferred_capture over captures this test writes (take_capture replaced; the DDC's builds not judged): the
        =1 run reads the derived deferred count, and the default capture it compares with - the captures step's, left in the run
        directory, or else its own - reads Default Deferred. Returns (the step's detail or its StepFailed, the labels taken)."""
        gate = verify.Gate(verify.parse_options(['--quick']))
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        root = Path(folder.name)
        gate.run_dir, gate.logs = root / 'Last', root / 'Last' / 'Logs'
        gate.logs.mkdir(parents=True)
        exe = root / 'Launcher-Development-Default.exe'
        exe.write_bytes(b'')
        name, kind, config = verify.BLAS_DEFERRED_CAPTURE
        taken = []

        def write(base, log, text):
            base.parent.mkdir(parents=True, exist_ok=True)
            base.with_suffix('.png').write_bytes(b'the same PNG')
            base.with_suffix('.pfm').write_bytes(b'PF\n1 1\n-1.0\n' + bytes(12))
            log.write_text(text, encoding='utf-8')
            return log

        def take_capture(config_, name_, exe_, arguments, cwd, base, kind_arguments, label, extra_arguments=()):
            del config_, name_, exe_, arguments, cwd, kind_arguments
            taken.append(label)
            deferred = verify.Gate.blas_deferred_at_one(name) if 'BlasBuildsPerFrame=1' in ' '.join(extra_arguments) else default_deferred
            return 'the GPU', write(base, gate.logs / f'capture-{verify.log_name(label)}.log', self.capture_text(name, deferred))

        if default_from_captures_step:
            write(gate.run_dir / 'Captures' / config / f'{name}-{kind}-1', gate.logs / f'capture-{verify.log_name(f"{name} {kind} ({config})")}.log',
                  self.capture_text(name, default_deferred))
        with mock.patch.object(gate, 'take_capture', take_capture), \
                mock.patch.object(gate, 'check_shared_ddc_builds', lambda *_: 'not judged here'):
            try:
                return gate.blas_deferred_capture(gate.logs / 'step.log', config, name, exe, [], root), taken
            except verify.StepFailed as failure:
                return failure, taken

    def test_the_step_compares_with_a_default_run_that_reads_deferred_zero_and_fails_on_two_capped_runs(self):
        """K2's review: whichever default capture the step compares with - the captures step's or its own - must read the default
        (check_geometry_line: deferred 0), so a setting that already defers (a project's [Assets] BlasBuildsPerFrame=1: both runs
        deferred 8, both images equal) fails instead of comparing two capped runs. Seen failing before the check: both passed."""
        name = verify.BLAS_DEFERRED_CAPTURE[0]
        capped = verify.Gate.blas_deferred_at_one(name)
        for from_step in (True, False):
            with self.subTest(default_from_captures_step=from_step):
                result, taken = self.run_step(0, from_step)
                self.assertIsInstance(result, str, str(result))
                self.assertIn(f'deferred {capped}', result)
                self.assertIn("the default run's geometry exact for 1 world build(s)", result)
                self.assertEqual(len(taken), 1 if from_step else 2, taken)
                result, taken = self.run_step(capped, from_step)
                self.assertIsInstance(result, verify.StepFailed, 'two capped runs compared')
                self.assertIn(f'deferred {capped}, not 0', str(result))
                self.assertEqual(len(taken), 0 if from_step else 1, f'no run at BlasBuildsPerFrame=1 once the default is wrong: {taken}')


class ModuleReloadStep(unittest.TestCase):
    """Gate.module_reload (M6 V21, M9a decision 44) over a launcher run this test writes, the launcher replaced: one reload line
    with no cooked work and the world's transient meshes drawn again, and the run's exit geometry line exact for a world built
    twice - published = cooked + 2 x transient meshes (Demo 15, Blank 8; M9b decision 22), and so blas built (one record per
    drawn mesh since M9b's C4, decision 15; Demo 17 before it) - the counters seen to count."""

    def run_step(self, name, reload, geometry, tools='[assets] tools: located 0 started 0 exports 0 retries 0 kills 0\n',
                 sync_loads=sync_loads_line('BuildWorld', 'BeginPlay')):
        gate = verify.Gate(verify.parse_options(['--quick']))
        gate.ddc_warmth[name] = 'warm'
        textures = verify.TEMPLATE_TEXTURES[name]
        models = verify.TEMPLATE_MODELS[name]
        meshes = verify.TEMPLATE_MESHES[name]
        hits = verify.Gate.template_builds(name, played=True) + verify.ENGINE_FONTS

        def fake_run(command, log, **_):
            with open(log, 'a', encoding='utf-8') as out:
                out.write(f'[assets] stage: backend={verify.Gate.expected_backend()[0]} target=Win64-D3D12 source=ddc\n'
                          '[assets] gpu device: attached\n'
                          '[assets] initial scan: 10 files, 10 records, 1.0 ms; BuildWorld waited 1.0 ms\n'
                          f'[assets] idle at frame 7: loaded 133 (data {verify.TEMPLATE_PLAY_DATA[name]}, raw 4, material {verify.TEMPLATE_MATERIALS[name]}, '
                          f'texture {textures}, model {models}, mesh {meshes}), failed 0, sync loads 0\n'
                          f"[launcher] reloading game module '{name}' at frame 60 ([Automation] ReloadGameModuleAtFrame)\n"
                          + reload +
                          f"[launcher] game module '{name}' reloaded\n"
                          f'[assets] textures: claimed {textures} (distinct), published {textures} (distinct), replaced 0, failed 0, issue-order breaks 0, '
                          'claim-order breaks 0, uploaded 1.0 MiB, peak staging 1.0 MiB\n'
                          + geometry +
                          f'[assets] builds: 0 run, 0 ddc hits, {hits} state hits ({hits} main thread), 0 state appends, 0 images decoded, 0 '
                          'translated, 0 imports\n[assets] exit: released 2 game payloads, 0 leaked\n' + tools + sync_loads)
            return 0, 2.0
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        with mock.patch.object(verify, 'run', fake_run), mock.patch.object(verify, 'engine_startup', lambda: None), \
                mock.patch.object(verify, 'BINARIES', Path(folder.name)):
            (Path(folder.name) / 'Launcher-Development-Default.exe').write_bytes(b'')
            try:
                return gate.module_reload(Path(folder.name) / 'reload.log', name, 'Development')
            except verify.StepFailed as failure:
                return failure

    def test_a_reload_with_no_cooked_work_and_an_exact_geometry_line_passes_and_each_slip_fails(self):
        for name in verify.TEMPLATES:
            cooked, transients = verify.TEMPLATE_GLTF_MODELS[name], verify.TEMPLATE_DRAWN_TRANSIENT_MESHES[name]
            blas = cooked + 2 * transients   # one BLAS record per drawn mesh (M9b decision 15): Demo 15
            resident = 135 if name == 'Demo' else 17
            reload = reload_line(before=resident, after=resident, transient=transients)
            geometry = geometry_line(cooked + 2 * transients, cooked, 2 * transients, released=transients, blas=blas)
            with self.subTest(name=name):
                result = self.run_step(name, reload, geometry)
                self.assertIsInstance(result, str, str(result))
                self.assertIn(f'transient meshes {transients}', result)
                self.assertIn(f'used {cooked + 2 * transients}', result)
                slips = [
                    ('a cooked upload at the reload', (reload_line(before=resident, after=resident, transient=transients, uploads=1), geometry)),
                    ('the line closed before the fourth frame', (reload_line(before=resident, after=resident, transient=transients, frames=2), geometry)),
                    ('no reload line', ('', geometry)),
                    ('two reload lines', (reload + reload, geometry)),
                    ('the transients not drawn again', (reload, geometry_line(cooked + transients, cooked, transients, blas=cooked + transients))),
                    ('a cooked mesh uploaded twice', (reload, geometry_line(cooked + 2 * transients, cooked, 2 * transients, released=transients,
                                                                             blas=blas + 1, blas_cooked=cooked + 1)))]
                if verify.TEMPLATE_DRAWN_TRANSIENTS[name] != transients:
                    # Demo before M9b's C4: one BLAS per drawn model (17), not per shared record.
                    slips.append(('a BLAS per drawn model', (reload, geometry_line(cooked + 2 * transients, cooked, 2 * transients, released=transients,
                                                                                    blas=cooked + 2 * verify.TEMPLATE_DRAWN_TRANSIENTS[name]))))
                for what, (bad_reload, bad_geometry) in slips:
                    with self.subTest(name=name, what=what):
                        self.assertIsInstance(self.run_step(name, bad_reload, bad_geometry), verify.StepFailed)
                # M9c [15], [72]: the launcher's stage counts its tools once at exit, and a template's locates none.
                self.assertIn('tools: located 0 started 0', result)
                for what, tools in (('no tools line', ''), ('Blender located', '[assets] tools: located 1 started 0 exports 0 retries 0 kills 0\n')):
                    with self.subTest(name=name, what=what):
                        self.assertIsInstance(self.run_step(name, reload, geometry, tools=tools), verify.StepFailed)


class SmokeLines(unittest.TestCase):
    """The smoke test's M9a lines V9's steps read: play shares handles (decision 45: models TEMPLATE_MODELS, slots +0, the game's own data), the
    inspector's base: line over INSPECTOR_BASES' document (decision 63), and the model and module reload lines on a scratch
    copy and in place (SCRATCH_MODEL_CHECKS, SMOKE_MODULE_RELOAD_LINE)."""

    def setUp(self):
        self.gate = verify.Gate(verify.parse_options(['--quick']))

    def test_play_shares_handles(self):
        for name in verify.TEMPLATES:
            models = verify.TEMPLATE_MODELS[name]
            data = {'Demo': 5, 'Blank': 0}[name]   # what the game's BeginPlay loads
            with self.subTest(name=name):
                self.assertIn(f'{models} models', self.gate.check_play_shares_handles(
                    name, f'[smoke]   ok    play shares handles: models {models}, slots +0, game data +{data}; the edit world idle at frame 7\n', 'log'))
                for text in (f'[smoke]   ok    play shares handles: models {models - 1}, slots +0, game data +{data}\n',
                             f'[smoke]   ok    play shares handles: models {models}, slots +1, game data +{data}\n',
                             f'[smoke]   ok    play shares handles: models {models}, slots +0, game data +{data + 1}\n',
                             f'[smoke]   ok    play shares handles: models {models}, slots +0\n',
                             f'[smoke]   FAIL  play shares handles: models {models}, slots +3, game data +{data}\n', ''):
                    with self.assertRaises(verify.StepFailed):
                        self.gate.check_play_shares_handles(name, text, 'log')

    def test_the_inspectors_base_line(self):
        document, base = verify.Gate.INSPECTOR_BASES['Demo']
        line = (f"[smoke]   ok    inspector: {document} shows 'values not set here come from {base}; greyed values show C++ defaults, not the base's, "
                f"until M11' above its fields\n")
        self.assertIn(base, self.gate.check_inspector_base('Demo', line, 'log'))
        self.assertEqual(self.gate.check_inspector_base('Blank', '', 'log'), '', 'Blank\'s documents name no base')
        for broken in (line.replace(base, '/Project/Models/Duck/Duck.gltf#material:blinn3-fx'), line.replace(document, 'Duck_mat0.frt'),
                       line.replace('ok   ', 'FAIL '), ''):
            with self.subTest(broken=broken[:60]), self.assertRaises(verify.StepFailed):
                self.gate.check_inspector_base('Demo', broken, 'log')

    def test_the_model_and_geometry_lines_on_a_scratch_copy(self):
        reload_text = ('[smoke]   ok    model reloaded: Duck version 1 -> 2, after 9 frames; translated +1, imports +1, replaced +1, blas built +1, '
                       'cooked mesh uploads +1, the other 2 published meshes untouched\n')
        model, kept, budget = (pattern for _, pattern in verify.Gate.SCRATCH_MODEL_CHECKS)
        self.assertTrue(model.search(reload_text))
        for broken in (reload_text.replace('translated +1', 'translated +0'), reload_text.replace('replaced +1', 'replaced +2'),
                       reload_text.replace('ok   ', 'FAIL ')):
            self.assertFalse(model.search(broken), broken)
        # M9b decision 14 (piece GP, sub-piece L): (a) kept and re-used with no upload, (b) released by the LRU and written again.
        kept_text = ("[smoke]   ok    geometry kept: 21.5 MiB kept at zero use after 600 Updates, re-used on respawn with 0 uploads, its BLAS rebuilt "
                     "(Sponza's model slot 12: Ready with 1 public ref(s), 2 before, held by the World set once its entity let it go; kept tick 640; "
                     "cooked mesh uploads +0, cooked blas builds +1, released +0, translated +0, imports +0; content versions: model 1 -> 1, mesh 1 -> 1; "
                     "the pool's published bytes 31.2 -> 31.2 MiB)\n")
        budget_text = ("[smoke]   ok    geometry budget: 21.5 MiB released by the LRU under a 31.2 MiB budget, nothing else released, re-uploaded on "
                       "respawn, model handle kept (the pool's charge 32768000 bytes, its budget 32767999 bytes; released +1, lru +1, kept 0.0 MiB after "
                       "the release; resident 31.2 -> 9.7 -> 31.2 MiB; cooked mesh uploads +1, cooked blas builds +1, translated +0, imports +0; Sponza's "
                       "model slot 12: Ready with 1 public ref(s), 2 before, held by the World set once its entity let it go (Ready throughout: no Cached "
                       "revive here); content versions: model 1 -> 1, mesh 1 -> 1; /Project/Models/Sponza/Sponza.gltf read back)\n")
        self.assertTrue(kept.search(kept_text))
        self.assertTrue(budget.search(budget_text))
        for broken in (kept_text.replace('with 0 uploads', 'with 1 uploads'), kept_text.replace('uploads +0', 'uploads +1'),
                       kept_text.replace('released +0', 'released +1'), kept_text.replace('ok   ', 'FAIL ')):
            self.assertFalse(kept.search(broken), broken)
        for broken in (budget_text.replace('lru +1', 'lru +0'), budget_text.replace('released +1', 'released +2'),
                       budget_text.replace('kept 0.0 MiB', 'kept 9.7 MiB'), budget_text.replace('uploads +1', 'uploads +0'),
                       budget_text.replace('nothing else released', 'more released'), budget_text.replace('ok   ', 'FAIL ')):
            self.assertFalse(budget.search(broken), broken)

    def test_the_geometry_budget_figures_on_a_scratch_copy(self):
        """M9b decision 14's figures (check_scratch_geometry): Sponza's charge derived from MESH_GOLDEN's line (its vertex and index
        counts, each stream rounded up to 64 KiB: 21.5 MiB) in both halves, the LRU's budget one byte below the pool's charge, and
        the readback after the LRU's release equal to MESH_GOLDEN's line for Sponza."""
        gate = verify.Gate(verify.parse_options(['--quick']))
        self.assertEqual(verify.Gate.golden_geometry_bytes(verify.Gate.SCRATCH_GEOMETRY_MODEL), 22544384, 'Sponza: 192496 vertices, 786801 indices')
        models, _ = verify.Gate.mesh_golden()
        hashes = models[verify.Gate.SCRATCH_GEOMETRY_MODEL]
        contents = f'[smoke] geometry budget contents: {verify.Gate.SCRATCH_GEOMETRY_MODEL} ' + ' '.join(
            f'{key} {value}' for key, value in zip(verify.Gate.MESH_CONTENTS_KEYS, hashes)) + '\n'
        kept = ("[smoke]   ok    geometry kept: 21.5 MiB kept at zero use after 600 Updates, re-used on respawn with 0 uploads, its BLAS rebuilt "
                "(kept tick 640; cooked mesh uploads +0, cooked blas builds +1, released +0, translated +0, imports +0)\n")
        budget = ("[smoke]   ok    geometry budget: 21.5 MiB released by the LRU under a 31.2 MiB budget, nothing else released, re-uploaded on respawn, "
                  "model handle kept (the pool's charge 32768000 bytes, its budget 32767999 bytes; released +1, lru +1, kept 0.0 MiB after the release; "
                  "resident 31.2 -> 9.7 -> 31.2 MiB; cooked mesh uploads +1, cooked blas builds +1, translated +0, imports +0)\n")
        self.assertIn('21.5 MiB', gate.check_scratch_geometry(kept + budget + contents))
        other = models['/Project/Models/Duck/Duck.gltf']
        for what, text in (('another MiB kept', kept.replace('21.5 MiB kept', '21.9 MiB kept') + budget + contents),
                           ('another MiB released', kept + budget.replace('21.5 MiB released', '9.7 MiB released') + contents),
                           ('a budget not one byte below the charge', kept + budget.replace('32767999 bytes', '32767000 bytes') + contents),
                           ('no contents line', kept + budget),
                           ('another model read back', kept + budget + contents.replace('Sponza/Sponza.gltf', 'Duck/Duck.gltf')),
                           ('bytes that differ', kept + budget + contents.replace(hashes[0], other[0])),
                           ('no kept line', budget + contents)):
            with self.subTest(what=what), self.assertRaises(verify.StepFailed):
                gate.check_scratch_geometry(text)

    def test_the_smoke_tests_module_reload_lines(self):
        line = '[smoke]   ok    module reload: imports 0, cooked mesh uploads 0, cooked blas builds 0, transient meshes 7, frames 4 (in edit mode)\n'
        self.assertEqual([m.groups() for m in verify.Gate.SMOKE_MODULE_RELOAD_LINE.finditer(line)], [('7', '4')])
        for broken in (line.replace('imports 0', 'imports 1'), line.replace('uploads 0', 'uploads 3'), line.replace('ok   ', 'FAIL ')):
            self.assertFalse(verify.Gate.SMOKE_MODULE_RELOAD_LINE.search(broken), broken)


class NightlyModels(unittest.TestCase):
    """The nightly's M9a halves over FRT.bat assets' JSON this test gives, AssetTool replaced: cook --verify's two cooks each
    translating and importing COOK_MODELS (each cooked glTF record once) beside BASE_COOKED, COOK_TEXTURES, COOK_MODELS and
    COOK_MESHES checked against the DDC (cook_verify); and the determinism check's type:Mesh pass, at least COOK_MESHES steps
    checked, none differing (determinism_check, I9's request c2)."""

    def setUp(self):
        self.gate = verify.Gate(verify.parse_options(['--quick']))

    def cook_lines(self, name, translated=None):
        lines = []
        for target in verify.COOK_TARGETS:
            count = verify.COOK_MODELS[name] if translated is None else translated
            checked = (verify.BASE_COOKED[(name, target)] + verify.COOK_MODELS[name] + verify.COOK_MESHES[name]
                       + (verify.COOK_TEXTURES[name] if target in verify.TEXTURE_COOK_TARGETS else 0))
            lines.append({'kind': 'verify', 'target': target, 'files': 3, 'differences': 0, 'assetsChecked': checked, 'chunksChecked': checked,
                          'milliseconds': 10, 'cooks': [{'translated': count, 'imports': count}, {'translated': count, 'imports': verify.COOK_MODELS[name]}],
                          'tools': {'located': 0, 'started': 0, 'exports': 0, 'retries': 0, 'kills': 0}})
        return lines

    def run_cook_verify(self, by_template):
        def fake(log, command, code, timeout=None):
            name = next(arg.split('/')[-1] for arg in map(str, command) if arg.startswith('-Project='))
            return by_template[name]
        with mock.patch.object(verify.Gate, 'assets_json', lambda self, log, command, code, timeout=None: fake(log, command, code)), \
                mock.patch.object(verify.Gate, 'check_headless_cook', lambda self, log, name: f'{name}\'s headless cook read'):
            try:
                return self.gate.cook_verify('log')
            except verify.StepFailed as failure:
                return failure

    def test_each_cook_translates_each_gltf_record_once(self):
        result = self.run_cook_verify({name: self.cook_lines(name) for name in verify.TEMPLATES})
        self.assertIsInstance(result, str, str(result))
        self.assertIn(f'{verify.COOK_MODELS["Demo"]} translated and imported in each cook', result)
        # check_headless_cook (PackagedModels) for each template with meshes alone: Demo, not Blank.
        self.assertEqual([name for name in verify.TEMPLATES if f'{name}\'s headless cook read' in result],
                         [name for name in verify.TEMPLATES if verify.COOK_MESHES[name]])
        broken = self.run_cook_verify({**{name: self.cook_lines(name) for name in verify.TEMPLATES}, 'Demo': self.cook_lines('Demo', translated=5)})
        self.assertIsInstance(broken, verify.StepFailed)
        self.assertIn('translated 5', str(broken))
        no_counts = self.cook_lines('Demo')
        for line in no_counts:
            del line['cooks']
        self.assertIsInstance(self.run_cook_verify({**{name: self.cook_lines(name) for name in verify.TEMPLATES}, 'Demo': no_counts}), verify.StepFailed)
        # M9c [15], [72]: a cook of a template that located Blender, or whose summaries name no tools, fails.
        located = self.cook_lines('Demo')
        located[0]['tools']['located'] = 1
        uncounted = self.cook_lines('Blank')
        for line in uncounted:
            del line['tools']
        for what, lines in (('located', {'Demo': located}), ('no tools', {'Blank': uncounted})):
            with self.subTest(what=what):
                self.assertIsInstance(self.run_cook_verify({**{name: self.cook_lines(name) for name in verify.TEMPLATES}, **lines}), verify.StepFailed)

    def test_the_determinism_checks_mesh_pass(self):
        def summary(checked, assets=None):
            return [{'kind': 'summary', 'checked': checked, 'differed': 0, 'failed': 0, **({} if assets is None else {'assets': assets}),
                     'tools': {'located': 0, 'started': 0, 'exports': 0, 'retries': 0, 'kills': 0}}]

        def run(mesh_checked, mesh_assets=verify.COOK_MESHES['Demo']):
            def fake(log, command, code, timeout=None):
                query = str(command[-1])
                if query == 'type:Mesh':
                    return summary(mesh_checked, mesh_assets)
                return summary(verify.COOK_TEXTURES['Demo'] if query == 'type:frt.Texture' else 300)
            with mock.patch.object(verify.Gate, 'assets_json', lambda self, log, command, code, timeout=None: fake(log, command, code)):
                try:
                    return self.gate.determinism_check('log')
                except verify.StepFailed as failure:
                    return failure
        meshes = verify.COOK_MESHES['Demo']
        self.assertIn(f'({2 * meshes} of its mesh and Translate steps, {meshes} meshes)', run(2 * meshes))
        # The summary counts the mesh steps and their Translate steps together: half the meshes with their Translate steps reach
        # COOK_MESHES checks, which must not pass (V9's refix: the requested mesh assets are counted apart).
        for checked, assets in ((meshes - 1, meshes), (meshes, meshes), (2 * meshes - 1, meshes), (2 * meshes, meshes // 2), (2 * meshes, None)):
            with self.subTest(checked=checked, assets=assets):
                failure = run(checked, assets)
                self.assertIsInstance(failure, verify.StepFailed)
                self.assertIn(f'its meshes (COOK_MESHES {meshes} mesh assets', str(failure))


class RefixRunChecks(unittest.TestCase):
    """V9's refix of the review's verify findings, over runs this test writes, the processes replaced: a packaged Release capture's
    GpuGeometry line exact for a world built once and with imports 0 (decision 52: every packaged smoke and capture run); the
    headless host's run warm when the shared DDC is warm for its template (0 run, 0 images decoded, 0 translated, 0 imports);
    and the editor smoke's module reloads building nothing but the one reload of a scratch copy of DATA_SMOKE_TEMPLATE with an
    unsaved edit."""

    def capture(self, name, geometry):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        root = Path(folder.name)
        baselines = root / 'Baselines'
        (baselines / 'Release').mkdir(parents=True)
        for extension in ('.png', '.pfm'):
            (baselines / 'Release' / f'{name}-Raster{extension}').write_bytes(b'')
        (root / 'Game.exe').write_bytes(b'')
        gate = verify.Gate(verify.parse_options(['--quick', f'--baselines={baselines}']))
        gate.run_dir = root / 'Last'
        log = root / 'capture.log'
        models, meshes = verify.TEMPLATE_MODELS[name], verify.TEMPLATE_MESHES[name]
        log.write_text(f'[assets] idle at frame 7: loaded 133 (data {verify.TEMPLATE_PLAY_DATA[name]}, raw {verify.ENGINE_FONTS}, material '
                       f'{verify.TEMPLATE_MATERIALS[name]}, texture {verify.TEMPLATE_TEXTURES[name]}, model {models}, mesh {meshes}), failed 0, sync '
                       f'loads 0\n{geometry}[assets] exit: released 2 game payloads, 0 leaked\n', encoding='utf-8')
        with mock.patch.object(verify.Gate, 'take_capture', lambda self, *args, **kwargs: ('GPU', str(log))), \
                mock.patch.object(verify.Gate, 'agree', lambda self, a, b, exact: (True, '1902x1033, identical')):
            try:
                return gate.capture_step(None, 'Release', name, root / 'Game.exe', [], root, 'Raster', (), True)
            except verify.StepFailed as failure:
                return failure

    def test_a_packaged_capture_checks_its_geometry_line(self):
        for name in verify.TEMPLATES:
            cooked, transients = verify.TEMPLATE_GLTF_MODELS[name], verify.TEMPLATE_DRAWN_TRANSIENT_MESHES[name]
            blas = cooked + transients   # one BLAS record per drawn mesh (M9b decision 15)
            with self.subTest(name=name):
                result = self.capture(name, geometry_line(cooked + transients, cooked, transients, blas=blas))
                self.assertIsInstance(result, str, str(result))
                self.assertIn(f'geometry exact for 1 world build(s): used {cooked + transients}', result)
                self.assertIn(f'(cooked {cooked}, transient {transients}), imports 0', result)
                for what, geometry, expected in (('Assimp ran', geometry_line(cooked + transients, cooked, transients, blas=blas, imports=1),
                                                  'imports 1, not 0'),
                                                 ('no geometry line', '', 'no "[assets] geometry:" line'),
                                                 ('a mesh more', geometry_line(cooked + transients + 1, cooked, transients + 1, blas=blas), 'used')):
                    with self.subTest(name=name, what=what):
                        failure = self.capture(name, geometry)
                        self.assertIsInstance(failure, verify.StepFailed)
                        self.assertIn(expected, str(failure))

    def headless(self, warmth, builds):
        name = verify.HEADLESS_TEMPLATE
        gate = verify.Gate(verify.parse_options(['--quick']))
        gate.ddc_warmth[name] = warmth
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)

        def fake_run(command, log, **_):
            with open(log, 'a', encoding='utf-8') as out:
                out.write(f'[assets] stage: backend={verify.Gate.expected_backend()[0]} target=Win64-Headless source=ddc\n'
                          '[assets] initial scan: 10 files, 10 records, 1.0 ms; BuildWorld waited 1.0 ms\n'
                          f'[assets] idle at frame 3: loaded 13 (data {verify.TEMPLATE_PLAY_DATA[name]}, raw 0, material {verify.TEMPLATE_MATERIALS[name]}, '
                          f'texture 0, model {verify.TEMPLATE_MODELS[name]}, mesh {verify.TEMPLATE_MESHES[name]}), failed 0, sync loads 0\n'
                          + builds + '[assets] exit: released 2 game payloads, 0 leaked\n' + sync_loads_line())
            return 0, 1.0
        with mock.patch.object(verify, 'run', fake_run), mock.patch.object(verify, 'BINARIES', Path(folder.name)):
            (Path(folder.name) / f'Launcher-{verify.HEADLESS_CONFIG}.exe').write_bytes(b'')
            try:
                return gate.headless_data_load(Path(folder.name) / 'headless.log', name, verify.HEADLESS_CONFIG)
            except verify.StepFailed as failure:
                return failure

    def test_a_headless_run_over_a_warm_ddc_builds_nothing(self):
        name = verify.HEADLESS_TEMPLATE
        least = verify.TEMPLATE_MATERIALS[name] + verify.TEMPLATE_PLAY_DATA[name] + verify.TEMPLATE_MODEL_STEPS[name]

        def builds(run=0, hits=least, decoded=0, translated=0, imports=0):
            return (f'[assets] builds: {run} run, 0 ddc hits, {hits} state hits ({hits} main thread), 0 state appends, {decoded} images decoded, '
                    f'{translated} translated, {imports} imports\n')
        warm = self.headless('warm', builds())
        self.assertIsInstance(warm, str, str(warm))
        self.assertIn(f'warm: 0 run, 0 images decoded, 0 translated, 0 imports, {least} hits', warm)
        for field, value in (('run', 1), ('decoded', 1), ('translated', 1), ('imports', 1), ('hits', least - 1)):
            with self.subTest(field=field):
                failure = self.headless('warm', builds(**{field: value}))
                self.assertIsInstance(failure, verify.StepFailed)
                self.assertIn('from a warm DDC', str(failure))
        for warmth in ('empty', None):
            with self.subTest(warmth=warmth):
                self.assertIn('the state of the DDC unknown', str(self.headless(warmth, builds(run=5, hits=0))))

    def test_only_a_scratch_copy_of_the_data_template_has_a_reload_that_builds(self):
        def reloads(*builds):
            return list(verify.Gate.MODULE_RELOAD_FIGURES_LINE.finditer(''.join(reload_line(builds=count) for count in builds)))
        data = verify.DATA_SMOKE_TEMPLATE
        other = next(name for name in verify.TEMPLATES if name != data)
        self.assertFalse(verify.Gate.check_reload_builds(other, reloads(0, 0), 'log', scratch=True))
        self.assertFalse(verify.Gate.check_reload_builds(data, reloads(0, 0), 'log', scratch=False))
        self.assertTrue(verify.Gate.check_reload_builds(data, reloads(0, 0, 2), 'log', scratch=True))
        for name, scratch, counts in ((other, True, (0, 2)), (data, False, (0, 0, 2)), (data, True, (2, 0, 2)), (other, False, (1,))):
            with self.subTest(name=name, scratch=scratch, counts=counts), self.assertRaises(verify.StepFailed):
                verify.Gate.check_reload_builds(name, reloads(*counts), 'log', scratch=scratch)


# ---- M9c (piece V): the tools lines, the DCC stage, the smoke's DCC lines, V2 and V3 ----

TOOLS_ZERO = '[assets] tools: located 0 started 0 exports 0 retries 0 kills 0\n'


class ToolsCounters(unittest.TestCase):
    """M9c [15], [72]: a template's host never locates Blender - its asset stage's teardown line (check_tools_line) once with
    located 0 and started 0 - and nor does a template's AssetTool run (check_tools_json over its JSON summary)."""

    def test_one_line_of_zeros_passes_and_each_slip_fails(self):
        self.assertEqual(verify.Gate.check_tools_line(None, f'[assets] stage: up\n{TOOLS_ZERO}', 'log', 'Demo'), 'tools: located 0 started 0')
        for what, text in (('no line', '[assets] exit: released 2 game payloads, 0 leaked\n'),
                           ('two lines', TOOLS_ZERO + TOOLS_ZERO),
                           ('located', '[assets] tools: located 1 started 0 exports 0 retries 0 kills 0\n'),
                           ('started', '[assets] tools: located 1 started 1 exports 1 retries 0 kills 0\n')):
            with self.subTest(what=what), self.assertRaises(verify.StepFailed):
                verify.Gate.check_tools_line(None, text, 'log', 'Demo')

    def test_a_summary_s_tools_must_be_zeros(self):
        verify.Gate.check_tools_json({'tools': {'located': 0, 'started': 0, 'exports': 0, 'retries': 0, 'kills': 0}}, 'scan')
        for tools in (None, {}, {'located': 1, 'started': 0}, {'located': 0, 'started': 2}, {'located': '0', 'started': 0}):
            with self.subTest(tools=tools), self.assertRaises(verify.StepFailed):
                verify.Gate.check_tools_json({} if tools is None else {'tools': tools}, 'scan')


class DccStage(unittest.TestCase):
    """Gate.dcc_stage over a copy this test makes, AssetTool and Blender replaced: without Blender the notice is printed and
    dcc.json has no .blend part; with it make_fixtures.py runs once (its exit code 3 once more) and dcc.json names its files;
    Steam's state is read from the library's appmanifest (steam_state): an update stops every Blender start."""

    def setUp(self):
        self.gate = verify.Gate(verify.parse_options(['--quick']))
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.project_dir = self.root / 'Scratch'
        self.project_dir.mkdir()

    def stage(self, blender, fixtures=None):
        printed = io.StringIO()
        with mock.patch.object(verify.Gate, 'blender_status', lambda gate, log, project, env: blender), \
                mock.patch.object(verify.Gate, 'make_blend_fixtures', fixtures or (lambda gate, log, exe, out, private, env: self.fail('Blender ran'))), \
                contextlib.redirect_stdout(printed):
            stage, manifest, detail = self.gate.dcc_stage(self.root / 'log', self.project_dir, self.project_dir / 'Scratch.frtproject', {'FRT_USER_DATA_DIR': 'x'})
        return stage, manifest, detail, printed.getvalue()

    def test_without_blender_the_notice_is_printed_and_the_manifest_has_no_blend_part(self):
        for blender in (None, {'name': 'Blender', 'available': False, 'reason': 'Blender not found: set [Tools] BlenderExe='}):
            with self.subTest(blender=blender):
                stage, manifest, detail, printed = self.stage(blender)
                self.assertEqual(stage, self.project_dir / 'Local' / 'Smoke' / 'Dcc')
                self.assertIn(verify.BLENDER_SKIP_NOTICE, printed)
                self.assertIn(verify.BLENDER_SKIP_NOTICE, detail)
                self.assertIsNone(manifest['blender'])
                self.assertEqual(json.loads((stage / 'dcc.json').read_text(encoding='utf-8')), manifest)
                self.assertEqual(sorted(path.name for path in (stage / 'A').iterdir()), ['Smoke.kra', 'Smoke.ora', 'Smoke.psd'])

    def test_with_blender_one_fixture_run_and_the_manifest_names_its_files(self):
        runs = []

        def fixtures(gate, log, exe, out, private, env):
            runs.append((exe, out))
            (out / 'textures').mkdir(parents=True)
            for name in ('Smoke.blend', 'SmokeLib.blend', 'Determinism.blend', 'textures/Smoke_color.png'):
                (out / name).write_bytes(b'x')
            return 1.5, 1
        blender = {'name': 'Blender', 'available': True, 'exe': str(self.root / 'blender.exe'), 'version': '5.3.1 6dba84d904e6 io_scene_gltf2 5.3.43'}
        _, manifest, detail, printed = self.stage(blender, fixtures)
        self.assertEqual(len(runs), 1)
        self.assertEqual(runs[0][1], self.project_dir / 'Local' / 'Smoke' / 'Dcc' / 'Blend')
        self.assertNotIn(verify.BLENDER_SKIP_NOTICE, printed)
        self.assertEqual(manifest['blender']['files'], ['Smoke.blend', 'SmokeLib.blend', 'textures/Smoke_color.png'])
        self.assertEqual(manifest['blender']['version'], blender['version'])
        self.assertIn('Smoke.blend, SmokeLib.blend and Determinism.blend made in 1.5 s', detail)

    def test_make_fixtures_is_run_headless_once_more_after_the_refusal_and_fails_after_two(self):
        commands = []
        codes = [3, 0]

        def fake_run(command, log, cwd=None, env=None, timeout=None, **_):
            commands.append((command, env))
            return codes.pop(0), 0.5
        with mock.patch.object(verify, 'run', fake_run), contextlib.redirect_stdout(io.StringIO()):
            seconds, runs = self.gate.make_blend_fixtures(self.root / 'log', 'blender.exe', self.root / 'out', self.root / 'private',
                                                          {'BLENDER_USER_SCRIPTS': 'x', 'OCIO': 'y', 'TMPDIR': 'z', 'FRT_USER_DATA_DIR': 'w'})
        self.assertEqual(runs, 2)
        command, env = commands[0]
        self.assertEqual(command[:5], ['blender.exe', '--background', '--factory-startup', '--python', str(verify.BLENDER_FIXTURES)])
        self.assertEqual(command[6:], [str(self.root / 'out'), 'lib,lib-b,main,main-c,determinism', '--name', 'main=Smoke', '--name',
                                       'determinism=Determinism', '--lib-name', 'SmokeLib'])
        self.assertEqual((env['BLENDER_USER_RESOURCES'], env['TEMP']), (str(self.root / 'private' / 'BlenderUser'), str(self.root / 'private' / 'BlenderTemp')))
        # The step's environment, without Blender's, OpenColorIO's and Python's own settings (decision 19), and the copy's user data.
        self.assertEqual({key for key in ('BLENDER_USER_SCRIPTS', 'OCIO', 'TMPDIR') if key in env}, set())
        self.assertEqual(env['FRT_USER_DATA_DIR'], 'w')
        codes[:] = [3, 3]
        with mock.patch.object(verify, 'run', fake_run), contextlib.redirect_stdout(io.StringIO()), self.assertRaises(verify.StepFailed) as raised:
            self.gate.make_blend_fixtures(self.root / 'log', 'blender.exe', self.root / 'out', self.root / 'private', {})
        self.assertIn('the %TEMP% refusal, twice', str(raised.exception))

    def test_a_broken_status_fails_and_never_reads_as_no_blender(self):
        # assets status always lists Blender, available or not (PrintToolsSection): no tools line, no Blender in it, or no
        # availability is a failed AssetTool, never a machine without Blender (which would skip every .blend step).
        answers = {
            'an empty answer': [],
            'no tools line': [{'kind': 'summary'}],
            'no Blender in it': [{'kind': 'tools', 'tools': []}],
            'no availability': [{'kind': 'tools', 'tools': [{'name': 'Blender'}]}],
        }
        for what, lines in answers.items():
            with self.subTest(what=what), mock.patch.object(verify.Gate, 'assets_json_codes', lambda gate, log, command, codes, env=None: (1, lines)), \
                    self.assertRaises(verify.StepFailed) as raised:
                self.gate.blender_status('log', 'Scratch.frtproject', {})
            self.assertIn('a broken status', str(raised.exception))
        unavailable = {'name': 'Blender', 'available': False, 'reason': 'Blender not found: set [Tools] BlenderExe='}
        with mock.patch.object(verify.Gate, 'assets_json_codes', lambda gate, log, command, codes, env=None: (0, [{'kind': 'tools', 'tools': [unavailable]}])):
            self.assertEqual(self.gate.blender_status('log', 'Scratch.frtproject', {}), unavailable)

    def test_steam_s_state_is_the_appmanifest_of_the_library_that_installed_blender(self):
        library = self.root / 'SteamLibrary' / 'steamapps'
        exe = library / 'common' / 'Blender' / 'blender.exe'
        exe.parent.mkdir(parents=True)
        manifest = library / 'appmanifest_365670.acf'
        manifest.write_text('"AppState"\n{\n\t"appid"\t\t"365670"\n\t"StateFlags"\t\t"4"\n\t"installdir"\t\t"Blender"\n\t"buildid"\t\t"27227549"\n}\n')
        (library / 'appmanifest_280680.acf').write_text('"AppState"\n{\n\t"StateFlags"\t\t"6"\n\t"installdir"\t\t"Krita"\n}\n')
        self.assertEqual(verify.Gate.steam_state(exe), (4, '27227549', manifest))
        self.assertEqual(self.gate.check_steam_blender(str(exe)), 'Steam build 27227549')
        self.assertIsNone(verify.Gate.steam_state(self.root / 'Blender Foundation' / 'Blender 5.3' / 'blender.exe'))
        manifest.write_text(manifest.read_text().replace('"4"', '"1030"'))
        with self.assertRaises(verify.StepFailed) as raised:
            self.gate.check_steam_blender(str(exe))
        self.assertIn('StateFlags 1030', str(raised.exception))


def dcc_smoke_text(blender=True, restart='killed 1, started 1 -> 2, retries 1', drop=()):
    """A scratch run's DCC lines as EditorSmokeTest.cpp's SDccSmoke prints them, the lines named in Drop left out."""
    files = [('Smoke.psd', 'Texture.Psd'), ('Smoke.kra', 'Texture.Krita'), ('Smoke.ora', 'Texture.Krita')] + ([('Smoke.blend', 'Model.Blender')] if blender else [])
    lines = []
    for name, importer in files:
        lines += [f'[smoke] ok    dcc registered: /Project/DccSmoke/{name} as {importer}, meta 0123456789abcdef0123456789abcdef',
                  f'[smoke] ok    dcc loaded: /Project/DccSmoke/{name} mean [0.5, 0.04, 0.02, 1] (dcc.json A)',
                  f'[smoke] ok    dcc reloaded: /Project/DccSmoke/{name} version 2 -> 3, after 14 frames; its read-back is B\'s']
    lines.append('[smoke] ok    dcc excludes: no record and no RULE002 for any of the 5 name(s) the saves make beside the files of DccSmoke, 5 of them on disk')
    if blender:
        lines += ['[smoke] ok    dcc library: SmokeLib.blend saved as its B, Smoke.blend\'s model version 3 -> 4 after 20 frames',
                  f'[smoke] ok    dcc restart: {restart}; /Project/DccSmoke/Smoke.blend saved back as A with its export in flight',
                  '[smoke] ok    dcc unavailable: after the Reconfigure to a missing Blender /Project/DccSmoke/Smoke.blend is ImporterUnavailable with IMP010',
                  '[smoke] ok    dcc unavailable: /Project/DccSmoke/Smoke.blend\'s model requested with Blender missing is the Failed placeholder: IMP010',
                  '[smoke] ok    dcc unavailable: the model Ready again after the Reconfigure back (8 frames): the availability watch analyzed 2 record(s)',
                  '[smoke] ok    dcc excludes of the .blend saves: no record and no RULE002 for any of the 4 name(s), 4 of them on disk']
    else:
        lines.append('[smoke] skip  dcc: the .blend steps: Blender not found (I29)')
    lines.append('[smoke] ok    dcc clean-up: Content/DccSmoke deleted, its records, metas and slots gone after 3 frames, the watcher off; the '
                 'GpuTextures pool claimed 74 -> 77, published 74 -> 77 distinct textures, resident 73 again')
    return '\n'.join(line for line in lines if not any(word in line for word in drop)) + '\n'


class SmokeDccLines(unittest.TestCase):
    """Gate.check_smoke_dcc (SCRATCH_DCC_CHECKS) over a scratch run's output this test writes, against dcc.json's manifest: every
    file registered with its importer, loaded, reloaded after its B save; with Blender the library save, a restart that killed
    exactly 1, and the Unavailable step; without it the smoke's skip line and the notice."""

    def setUp(self):
        self.gate = verify.Gate(verify.parse_options(['--quick']))
        dcc = verify.dcc_fixtures()
        textures = [{'file': name, 'importer': importer} for name, importer in dcc.TEXTURES]
        self.with_blender = {'textures': textures, 'blender': {'model': 'Smoke.blend', 'library': 'SmokeLib.blend'}}
        self.without = {'textures': textures, 'blender': None}

    def test_only_the_unavailable_steps_imp010_loads_of_the_model_are_expected(self):
        reload = ('[assets] LOAD001 /Project/DccSmoke/Smoke.blend: its reload failed and the old payload stays: its build failed: /Project/DccSmoke/'
                  'Smoke.blend: IMP010: Blender not found at C:/x/NoBlender/blender.exe ([Tools] BlenderExe)\n')
        placeholder = '[assets] LOAD001 /Project/DccSmoke/Smoke.blend → /Project/DccSmoke/Smoke.blend#mesh:#flat: its build failed: IMP010: Blender not found\n'
        others = ('[assets] LOAD001 /Project/DccSmoke/Smoke.psd: its build failed: BUILD001: the PSD cannot be read\n'
                  '[assets] LOAD001 /Project/DccSmoke/SmokeLib.blend: its build failed: IMP010: Blender not found\n'
                  '[assets] LOAD001 /Project/Models/Duck/Duck.gltf: its build failed: IMP010: Blender not found\n')
        lines = dcc_smoke_text().splitlines(keepends=True)
        restart = next(i for i, line in enumerate(lines) if 'dcc restart:' in line)
        ready = next(i for i, line in enumerate(lines) if 'Ready again' in line)
        # The model's IMP010 loads between the restart's line and the Ready again line are the step's; the same line before the
        # restart, after Ready again, or of another asset or another code stays for the run's own load checks.
        text = ''.join(lines[:restart] + [reload] + lines[restart:restart + 1] + [reload, others] + lines[restart + 1:ready]
                       + [placeholder] + lines[ready:] + [placeholder])
        left, taken = verify.Gate.split_dcc_expected_loads(text, self.with_blender)
        self.assertEqual(taken, [reload, placeholder])
        self.assertEqual(left.count('LOAD001'), 5)   # the reload before the restart, the three others, the placeholder after
        self.assertEqual(left.count(reload), 1)
        self.assertEqual(left.count(placeholder), 1)
        # Without the .blend part, or without the interval's lines, nothing is taken.
        self.assertEqual(verify.Gate.split_dcc_expected_loads(text, self.without)[1], [])
        self.assertEqual(verify.Gate.split_dcc_expected_loads(text.replace('Ready again', 'ready'), self.with_blender)[1], [])

    def test_the_pool_counts_of_the_clean_up_line(self):
        pool = verify.Gate.DCC_POOL_LINE.search(dcc_smoke_text())
        self.assertEqual(pool.groups(), ('74', '77', '74', '77'))
        # Exactly the stage's three texture files claimed and published: one more claimed (the model's PNG, a placeholder) fails.
        self.assertEqual(verify.Gate.check_dcc_pool(dcc_smoke_text(), self.with_blender, 'run'), 3)
        for old, new in (('claimed 74 -> 77, published 74 -> 77', 'claimed 74 -> 78, published 74 -> 78'),
                         ('claimed 74 -> 77, published 74 -> 77', 'claimed 74 -> 78, published 74 -> 77'),
                         ('claimed 74 -> 77, published 74 -> 77', 'claimed 74 -> 76, published 74 -> 76')):
            with self.subTest(new=new), self.assertRaises(verify.StepFailed):
                verify.Gate.check_dcc_pool(dcc_smoke_text().replace(old, new), self.with_blender, 'run')

    def test_every_line_passes_with_blender_and_without(self):
        detail = self.gate.check_smoke_dcc(dcc_smoke_text(), self.with_blender, 'log')
        self.assertIn('Smoke.blend 2 -> 3 after 14 frames', detail)
        self.assertIn('killed 1, started 1 -> 2, retries 1', detail)
        detail = self.gate.check_smoke_dcc(dcc_smoke_text(blender=False), self.without, 'log')
        self.assertIn(verify.BLENDER_SKIP_NOTICE, detail)

    def test_each_missing_line_fails(self):
        for word in ('Smoke.kra as', 'loaded: /Project/DccSmoke/Smoke.ora', 'reloaded: /Project/DccSmoke/Smoke.blend', 'excludes:', 'library',
                     'restart', 'to a missing Blender', 'the Failed placeholder', 'Ready again', 'excludes of the .blend saves', 'clean-up'):
            with self.subTest(word=word), self.assertRaises(verify.StepFailed):
                self.gate.check_smoke_dcc(dcc_smoke_text(drop=(word,)), self.with_blender, 'log')
        with self.assertRaises(verify.StepFailed):
            self.gate.check_smoke_dcc(dcc_smoke_text(blender=False, drop=('skip',)), self.without, 'log')

    def test_a_restart_that_killed_no_export_in_flight_or_retried_nothing_fails(self):
        for restart in ('killed 0, started 1 -> 1, retries 0', 'killed 1, started 1 -> 1, retries 1', 'killed 2, started 1 -> 2, retries 1',
                        'killed 1, started 1 -> 2, retries 0', 'killed 1, started 1 -> 2, retries 2'):
            with self.subTest(restart=restart), self.assertRaises(verify.StepFailed):
                self.gate.check_smoke_dcc(dcc_smoke_text(restart=restart), self.with_blender, 'log')

    def test_a_wrong_importer_or_a_version_that_did_not_rise_fails(self):
        for old, new in (('Smoke.psd as Texture.Psd', 'Smoke.psd as Texture'), ('Smoke.ora version 2 -> 3', 'Smoke.ora version 3 -> 3')):
            with self.subTest(new=new), self.assertRaises(verify.StepFailed):
                self.gate.check_smoke_dcc(dcc_smoke_text().replace(old, new), self.with_blender, 'log')


class DccDeterminism(unittest.TestCase):
    """Gate.dcc_determinism (V3) over AssetTool's JSON this test gives, on a copy and stage it makes: the two outcomes -
    deterministic (differed 0, exit 0, no verdict) and not (differed >= 1, exit 1, BUILD002 naming the Translate step, one
    `Blender <identity>` verdict) - pass and say which; a malformed third (a BUILD002 without its verdict) and counts that a
    warm-up or a missing fresh process would make (exports 8, started 2) fail; without Blender the notice."""

    def setUp(self):
        self.gate = verify.Gate(verify.parse_options(['--quick']))
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.project_dir = Path(folder.name) / 'Scratch'
        stage = self.project_dir / verify.DCC_STAGE
        dcc = verify.dcc_fixtures()
        blend = stage / dcc.BLEND_DIR
        (blend / 'textures').mkdir(parents=True)
        for name in ('Smoke.blend', 'SmokeLib.blend', 'Determinism.blend', 'textures/Smoke_color.png'):
            (blend / name).write_bytes(b'x')
        manifest = dcc.write_stage(stage, dcc.blender_manifest(stage, '5.3.1'))
        self.gate.dcc_copy = (self.project_dir, self.project_dir / 'Scratch.frtproject', stage, manifest, {'FRT_USER_DATA_DIR': 'copy'})

    def run_step(self, code, summary, failures=(), verdicts=None, version=''):
        def fake(gate, log, command, codes, env=None):
            self.assertEqual(env['FRT_USER_DATA_DIR'], 'copy', 'the copy\'s user data, where FRT.bat new registered its engine')
            self.assertIn('-Tools:BlenderProcesses=1', command, 'the one process the counts are for')
            if verdicts is not None:
                (Path(env['FRT_DDC_DIR']) / 'ToolVerdicts.txt').write_text(''.join(f'{line}\n' for line in verdicts), encoding='utf-8')
            return code, [*failures, {'kind': 'summary', 'failed': len(failures), **summary}]
        with mock.patch.object(verify.Gate, 'assets_json_codes', fake), \
                mock.patch.object(verify.Gate, 'blender_status', lambda gate, log, project, env: {'name': 'Blender', 'available': True, 'exe': '',
                                                                                                  'version': version}):
            try:
                return self.gate.dcc_determinism(Path(self.project_dir.parent) / 'log')
            except verify.StepFailed as failure:
                return failure

    @staticmethod
    def counts(differed=0, exports=7, started=3, checked=12):
        return {'checked': checked, 'differed': differed, 'tools': {'located': 1, 'started': started, 'exports': exports, 'retries': 0, 'kills': 0}}

    def test_the_deterministic_outcome(self):
        result = self.run_step(0, self.counts())
        self.assertIsInstance(result, str, str(result))
        self.assertIn('the outcome: deterministic', result)
        self.assertIn('Determinism.blend 2 exports', result)

    def test_the_nondeterministic_outcome(self):
        failure = {'kind': 'build', 'asset': '/Project/DccSmoke/Determinism.blend', 'result': 'failed',
                   'message': 'BUILD002: Translate:Model.Blender built twice gave different bytes'}
        identity = '5.3.1 6dba84d904e6 io_scene_gltf2 5.3.43'
        for version in ('', identity):
            with self.subTest(version=version):
                result = self.run_step(1, self.counts(differed=1), [failure], [f'Blender {identity}'], version)
                self.assertIsInstance(result, str, str(result))
                self.assertIn('not deterministic (differed 1, exit 1, BUILD002 on the Translate step', result)
        # A sub-asset of a checked file failing with it (its message naming the check, or no code at all) is the check's too.
        sub = {'kind': 'build', 'asset': '/Project/DccSmoke/Determinism.blend#mesh:#flat', 'result': 'failed', 'message': 'its upstream failed'}
        self.assertIsInstance(self.run_step(1, self.counts(differed=1), [failure, sub], [f'Blender {identity}'], identity), str)

    def test_a_malformed_outcome_and_wrong_counts_fail(self):
        failure = {'kind': 'build', 'asset': '/Project/DccSmoke/Determinism.blend', 'result': 'failed', 'message': 'BUILD002: Translate:Model.Blender'}
        cases = {
            'BUILD002 without its verdict': (1, self.counts(differed=1), [failure], []),
            'two verdicts': (1, self.counts(differed=1), [failure], ['Blender 5.3.1', 'Blender 5.3.1 x']),
            'a verdict without BUILD002': (0, self.counts(), [], ['Blender 5.3.1']),
            'differed but exit 0': (0, self.counts(differed=1), [failure], ['Blender 5.3.1']),
            'a warm-up somewhere': (0, self.counts(exports=8), [], None),
            'no fresh second process': (0, self.counts(started=2), [], None),
            'nothing checked': (0, self.counts(checked=1), [], None),
            'an unrelated failure beside it': (1, self.counts(differed=1), [failure, {'kind': 'build', 'asset': '/Project/DccSmoke/Smoke.blend',
                                                                                     'result': 'failed', 'message': 'BUILD001: the export failed'}],
                                               ['Blender 5.3.1']),
            'a failure of another asset': (1, self.counts(differed=1), [failure, {'kind': 'build', 'asset': '/Project/Data/Other.frt',
                                                                                  'result': 'failed', 'message': 'BUILD002'}], ['Blender 5.3.1']),
            'a failure the summary does not count': (1, {**self.counts(differed=1), 'failed': 2}, [failure], ['Blender 5.3.1']),
            'a failure in the deterministic outcome': (0, self.counts(), [failure], []),
        }
        for what, (code, summary, failures, verdicts) in cases.items():
            with self.subTest(what=what):
                self.assertIsInstance(self.run_step(code, summary, failures, verdicts), verify.StepFailed)
        # The verdict must name the identity status reports for the build.
        self.assertIsInstance(self.run_step(1, self.counts(differed=1), [failure], ['Blender 5.3.0'], '5.3.1'), verify.StepFailed)

    def test_without_blender_the_notice(self):
        project_dir, project, stage, manifest, env = self.gate.dcc_copy
        self.gate.dcc_copy = (project_dir, project, stage, dict(manifest, blender=None), env)
        with contextlib.redirect_stdout(io.StringIO()) as printed:
            self.assertEqual(self.gate.dcc_determinism('log'), verify.BLENDER_SKIP_NOTICE)
        self.assertIn(verify.BLENDER_SKIP_NOTICE, printed.getvalue())


class DccWithoutBlender(unittest.TestCase):
    """Gate.dcc_without_blender (V2) over AssetTool's JSON this test gives, with a stage it makes: the third scan, without the
    override, is judged on the records (dump registry before and after it), never on the scans' "analyzed" totals, which a
    document whose game type AssetTool cannot load moves by chance: the .blend records ImporterUnavailable -> Analyzed with their
    GUIDs, every other record unchanged; without Blender the .blend records stay ImporterUnavailable."""

    def setUp(self):
        self.gate = verify.Gate(verify.parse_options(['--quick']))
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.project_dir = Path(folder.name) / 'Scratch'
        stage = self.project_dir / verify.DCC_STAGE
        dcc = verify.dcc_fixtures()
        blend = stage / dcc.BLEND_DIR
        (blend / 'textures').mkdir(parents=True)
        for name in ('Smoke.blend', 'SmokeLib.blend', 'Determinism.blend', 'textures/Smoke_color.png'):
            (blend / name).write_bytes(b'x')
        self.manifest = dcc.write_stage(stage, dcc.blender_manifest(stage, '5.3.1'))
        self.stage = stage

    def records(self, blends, blend_status, other=None):
        """A dump's records: the .blend files at Blend_Status, two others (one at Other's status when given)."""
        rows = {path: ('g-' + path.rsplit('/', 1)[-1], blend_status) for path in blends}
        rows['/Project/Data/Scene.frt'] = ('g-scene', 'Analyzed')
        rows['/Project/Data/Game.frt'] = ('g-game', other or 'AnalyzeFailed')   # its game type not loadable: analyzed again by any scan
        return rows

    def run_step(self, after, analyzed=(5, 1, 3), blender=True):
        """After: the records the dump after the third scan lists (the one before lists the .blend files ImporterUnavailable);
        Analyzed: the three scans' totals (printed only)."""
        manifest = self.manifest if blender else dict(self.manifest, blender=None)
        self.gate.dcc_copy = (self.project_dir, self.project_dir / 'Scratch.frtproject', self.stage, manifest, {'FRT_USER_DATA_DIR': 'copy'})
        model = '/Project/DccSmoke/Smoke.blend'
        missing = str(self.project_dir / verify.NO_BLENDER)
        scans = iter([*analyzed, 0])
        blends = [model, '/Project/DccSmoke/SmokeLib.blend'] if blender else [model]
        dumps = iter([self.records(blends, 'ImporterUnavailable'), after(blends)])

        def fake(gate, log, command, codes, env=None):
            self.assertEqual(env['FRT_USER_DATA_DIR'], 'copy')
            verb = next(word for word in command if word in ('new-meta', 'scan', 'status', 'validate', 'build', 'dump'))
            if verb == 'new-meta':
                for path in command[command.index('new-meta') + 1:-1]:
                    Path(path + '.meta').write_text('FormatVersion: 1\n', encoding='utf-8')
                return 0, []
            if verb == 'scan':
                return 1, [{'verb': 'scan', 'analyzed': next(scans), 'tools': {'located': 1, 'started': 0}}]
            if verb == 'dump':
                # The dump before the third scan keeps Blender missing (its own initial scan would analyze the .blend files).
                overridden = any(str(word).startswith('-Tools:BlenderExe=') for word in command)
                self.assertEqual(overridden, self.dump_override_expected.pop(0), 'only the dump before the third scan keeps Blender missing')
                records = next(dumps)
                return 0, [{'kind': 'mount', 'mount': '/Project'}] + [{'kind': 'record', 'mount': '/Project', 'path': path, 'guid': guid, 'status': status}
                                                                      for path, (guid, status) in records.items()]
            if verb == 'status':
                return 1, [{'kind': 'tools', 'tools': [{'name': 'Blender', 'available': False, 'exe': '', 'reason': f'IMP010: not found at {missing}'}]},
                           {'kind': 'importerUnavailable', 'asset': model, 'importer': 'Model.Blender', 'reason': 'IMP010'}]
            if verb == 'validate':
                return 1, [{'kind': 'problem', 'code': 'IMP010', 'subject': model}]
            return 1, [{'kind': 'build', 'asset': model, 'result': 'failed', 'message': 'IMP010: Blender not found'},
                       {'kind': 'summary', 'built': 0, 'translated': 0, 'tools': {'located': 1, 'started': 0}}]
        self.dump_override_expected = [True, False]
        with mock.patch.object(verify.Gate, 'assets_json_codes', fake):
            try:
                return self.gate.dcc_without_blender(Path(self.project_dir.parent) / 'log')
            except verify.StepFailed as failure:
                return failure

    def test_the_blend_records_analyzed_again_and_nothing_else_changed(self):
        for analyzed in ((5, 1, 3), (5, 2, 2), (6, 4, 2)):   # the totals move by chance: never judged
            with self.subTest(analyzed=analyzed):
                result = self.run_step(lambda blends: self.records(blends, 'Analyzed'), analyzed)
                self.assertIsInstance(result, str, str(result))
                self.assertIn('2 .blend record(s) ImporterUnavailable -> Analyzed, the 2 other record(s) unchanged', result)

    def test_a_blend_record_left_unavailable_or_another_record_changed_fails(self):
        def one_left(blends):
            rows = self.records(blends, 'Analyzed')
            rows[blends[1]] = (rows[blends[1]][0], 'ImporterUnavailable')
            return rows

        def new_guid(blends):
            rows = self.records(blends, 'Analyzed')
            rows[blends[0]] = ('g-other', 'Analyzed')
            return rows

        def added(blends):
            return {**self.records(blends, 'Analyzed'), '/Project/DccSmoke/Smoke.blend1': ('g-backup', 'Analyzed')}
        cases = {
            'a .blend record left ImporterUnavailable': one_left,
            'a .blend record with another GUID': new_guid,
            'another record changed its status': lambda blends: self.records(blends, 'Analyzed', other='Analyzed'),
            'a record added': added,
        }
        for what, after in cases.items():
            with self.subTest(what=what):
                self.assertIsInstance(self.run_step(after), verify.StepFailed)

    def test_without_blender_the_blend_record_stays_unavailable(self):
        self.assertIsInstance(self.run_step(lambda blends: self.records(blends, 'ImporterUnavailable'), blender=False), str)
        self.assertIsInstance(self.run_step(lambda blends: self.records(blends, 'Analyzed'), blender=False), verify.StepFailed)


class SyncLoads(unittest.TestCase):
    """The synchronous loads of every editor and game run: Gate.check_sync_loads over the asset stage's teardown line, each
    place that starts such a run asking it of the run's output, and Gate.sync_load_runs, which asks it of every run a step had
    to make."""

    LAUNCHED = ('UI start-up', 'BuildWorld', 'BeginPlay')
    exe = 'Game.exe'

    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.gate = verify.Gate(verify.parse_options([]))
        self.gate.run_dir, self.gate.logs = self.root / 'Last', self.root / 'Last' / 'Logs'
        self.gate.logs.mkdir(parents=True)

    def run_one(self, output, part=''):
        """run_host over a process that writes Output into the step's one log, below its command line, as run does."""
        def fake_run(command, log, **_):
            with open(log, 'a', encoding='utf-8', newline='') as out:
                out.write(f'$ {" ".join(map(str, command))}\n{output}# exit code 0 after 1.0 s\n\n')
            return 0, 1.0
        with mock.patch.object(verify, 'run', fake_run):
            self.gate.run_host([self.exe], self.root / 'one.log', part)

    def check(self, text, name='Demo', launcher=True):
        self.gate.host_runs.clear()
        self.run_one(text)
        try:
            self.gate.check_sync_loads(name, launcher)
        except verify.StepFailed as failure:
            self.assertIsNone(self.gate.host_runs[self.gate.current_host], 'a run that failed the check is not a checked one')
            return str(failure)
        self.assertTrue(self.gate.host_runs[self.gate.current_host])
        return None

    def test_no_load_in_gameplay_and_the_worlds_phases_pass(self):
        self.assertIsNone(self.check('[assets] stage: up\n' + sync_loads_line(*self.LAUNCHED)))
        self.assertIsNone(self.check(sync_loads_line('UI start-up', 'BuildWorld', 'EditorCommands'), launcher=False), 'an editor has no BeginPlay')
        self.assertIsNone(self.check(sync_loads_line('UI start-up', 'BuildWorld'), 'Blank'), "Blank's game loads nothing more in BeginPlay")
        # A smoke step that makes a load fail on purpose logs other codes.
        self.assertIsNone(self.check('[assets] LOAD001 /Project/DccSmoke/Smoke.blend: IMP010\n' + sync_loads_line(*self.LAUNCHED)))
        # The code in a path, of the command line too, is no load.
        self.exe = 'C:/LOAD002/Game.exe'
        self.assertIsNone(self.check('[assets] LOAD001 /Project/LOAD002 test.png: no such file\n' + sync_loads_line(*self.LAUNCHED)))
        self.assertIsNone(self.check(sync_loads_line(*self.LAUNCHED).replace('\n', '\r\n')))

    def test_a_run_is_judged_by_its_own_output_whatever_its_log_holds_before(self):
        good = sync_loads_line(*self.LAUNCHED)
        self.assertIsNone(self.check(good))
        self.assertIn('0 "[assets] sync loads:', self.check('[assets] exit: released 2 game payloads, 0 leaked\n'), 'the line before is another run\'s')
        self.assertIsNone(self.check(good), 'and no second line of this one')
        self.assertIn('1 synchronous load(s)', self.check(sync_loads_line(*self.LAUNCHED, gameplay=1)))
        self.assertIsNone(self.check(good))

    def test_each_slip_fails(self):
        good = sync_loads_line(*self.LAUNCHED)
        for what, text, name, expected in (
                ('no line', '[assets] exit: released 2 game payloads, 0 leaked\n', 'Demo', '0 "[assets] sync loads:'),
                ('the idle line\'s count is another', '[assets] idle at frame 7: loaded 1 (data 1), failed 0, sync loads 0\n', 'Demo',
                 '0 "[assets] sync loads:'),
                ('two lines', good + good, 'Demo', '2 "[assets] sync loads:'),
                ('a line a game quotes', '[game] the last run: ' + good, 'Demo', '0 "[assets] sync loads:'),
                ('a line that goes on', good.strip() + ' so far\n', 'Demo', '0 "[assets] sync loads:'),
                ('a load in gameplay', sync_loads_line(*self.LAUNCHED, gameplay=1), 'Demo', '1 synchronous load(s) outside a loading phase'),
                ('a load in gameplay the line does not count', '[assets] LOAD002 a synchronous load outside a loading phase at Game.cpp:12\n' + good, 'Demo',
                 '; [assets] LOAD002 a synchronous load outside a loading phase at Game.cpp:12 (log: '),
                ('no BuildWorld', sync_loads_line('UI start-up', 'BeginPlay'), 'Demo', 'no BuildWorld among the phases'),
                ('no phase', '[assets] sync loads: gameplay 0, phases 0 in 0.0 ms ()\n', 'Blank', 'no BuildWorld among the phases'),
                ('a name that only holds it', sync_loads_line('BuildWorldLater'), 'Blank', 'no BuildWorld among the phases'),
                ('no BeginPlay where the game loads its input', sync_loads_line('UI start-up', 'BuildWorld'), 'Demo', 'no BeginPlay among the phases')):
            with self.subTest(what=what):
                failure = self.check(text, name)
                self.assertIsNotNone(failure)
                self.assertIn(expected, failure)

    def hosts(self):
        """{which run: (a call that makes it, the output it must have before its loads are judged)}, for each place that
        starts an editor or a game."""
        gate, root = self.gate, self.root
        log = root / 'step.log'
        project = root / 'Copy'
        (project / verify.BUILD_STATE_LOG).parent.mkdir(parents=True, exist_ok=True)
        (project / verify.BUILD_STATE_LOG).write_bytes(b'')
        (root / 'Game.exe').write_bytes(b'')
        for exe in ('Editor-Development-Default.exe', 'Launcher-Development-Default.exe', f'Launcher-{verify.HEADLESS_CONFIG}.exe'):
            (root / exe).write_bytes(b'')

        def module(name):
            return f"[game] module '{name}' loaded\n"

        def stage(source='ddc', target='Win64-D3D12', renderer=True):
            return (f'[assets] stage: backend={verify.Gate.expected_backend()[0]} target={target} source={source}\n'
                    + ('[assets] gpu device: attached\n' if renderer else '')
                    + ('[assets] initial scan: 10 files, 10 records, 1.0 ms; BuildWorld waited 1.0 ms\n' if source == 'ddc' else ''))
        return {
            'the editor smoke': (lambda: gate.smoke(log, 'Demo', 'Development'), module('Demo')),
            'a scratch copy\'s smoke': (lambda: gate.scratch_smoke_run(log, {}, 'Development', project, project, root, root, 'Git', root),
                                       ''),
            'the browser\'s steps': (lambda: gate.browser_smoke_run(log, {}, 'Debug', project, project, root, root), ''),
            'an owner start': (lambda: gate.owner_restart(log, {}, 'Development', project, project, root, root),
                               '[smoke]   ok    owner restart: idle at frame 22; closing through its window (WM_CLOSE)\n'
                               + module(verify.SCRATCH_NAME)),
            'the texture contents': (lambda: gate.texture_contents(log, 'Development', 'Demo'), module('Demo')),
            'a capture': (lambda: gate.take_capture('Development', 'Demo', root / 'Game.exe', [], root, root / 'Shot', (), 'Demo Raster',
                                                    shared_cache=False), stage()),
            'a packaged capture': (lambda: gate.take_capture('Release', 'Demo', root / 'Game.exe', [], root, root / 'Shot', (), 'Demo Raster'),
                                   stage('loose')),
            'a module reload': (lambda: gate.module_reload(log, 'Demo', 'Development'), stage()),
            'the headless host': (lambda: gate.headless_data_load(log, 'Blank', verify.HEADLESS_CONFIG),
                                  stage(target='Win64-Headless', renderer=False)),
            'a packaged run': (lambda: gate.packaged_smoke(log, 'Demo', 'Release-Default'), stage('loose')),
        }

    def start(self, what, line=''):
        """hosts' What, the one run it starts writing the output the checks before that of the loads ask for, then Line (and a
        capture's images), and exiting with 0; returns (the command of the run, how the call failed: nothing is written for the
        checks after it)."""
        call, output = self.hosts()[what]
        commands = []
        for log in (self.root / 'step.log', *self.gate.logs.glob('*.log')):
            log.unlink(missing_ok=True)

        def fake_run(command, log, **_):
            commands.append([str(part) for part in command])
            for extension in ('.png', '.pfm'):
                (self.root / f'Shot{extension}').write_bytes(b'')
            with open(log, 'a', encoding='utf-8') as out:
                out.write(output + line)
            return 0, 1.0
        self.gate.host_runs.clear()
        with mock.patch.object(verify, 'run', fake_run), mock.patch.object(verify, 'BINARIES', self.root), \
                mock.patch.object(verify, 'engine_startup', lambda: None), mock.patch.object(verify.Gate, 'env_for', lambda gate, log: {}), \
                mock.patch.object(verify.Gate, 'package_dir', lambda gate, name, config='Release-Default': self.root):
            try:
                call()
                failure = ''
            except verify.StepFailed as error:
                failure = str(error)
        return commands[0], failure

    def test_every_run_is_told_to_fail_and_asked_for_its_line(self):
        for what in self.hosts():
            with self.subTest(what=what):
                command, failure = self.start(what)
                self.assertEqual([part for part in command if 'SyncLoadPolicy' in part], ['-Assets:SyncLoadPolicy=Fail'])
                self.assertIn('"[assets] sync loads:', failure)
                self.assertEqual(list(self.gate.host_runs.values()), [None])
                _, failure = self.start(what, sync_loads_line('UI start-up', 'BeginPlay'))
                self.assertIn('no BuildWorld among the phases', failure)
                _, failure = self.start(what, sync_loads_line(*self.LAUNCHED))
                self.assertNotIn('sync loads', failure)
                checked = next(iter(self.gate.host_runs.values()))
                self.assertEqual(checked, (', '.join(self.LAUNCHED), sync_loads_line(*self.LAUNCHED).strip()))

    def test_no_editor_or_game_starts_beside_run_host(self):
        """In Verify.py's source: run itself is called for tools alone, never with what only an editor or a game takes."""
        source = (Path(verify.__file__)).read_text(encoding='utf-8')
        host = re.compile(r'-Automation:|-Editor:|engine_startup|exes\[0\]')
        calls = [node for node in ast.walk(ast.parse(source)) if isinstance(node, ast.Call)]
        own = [node for node in calls if isinstance(node.func, ast.Name) and node.func.id == 'run']
        through = [node for node in calls if isinstance(node.func, ast.Attribute) and node.func.attr == 'run_host']
        self.assertEqual([node.lineno for node in own if host.search(ast.unparse(node))], [])
        self.assertEqual(len(through), 9)
        self.assertTrue(all(host.search(ast.unparse(node)) for node in through))

    def test_a_capture_s_recipe_does_not_name_it(self):
        self.gate.gpu = 'the GPU'
        with mock.patch.object(verify, 'git', lambda *arguments: b''):
            self.gate.write_manifest(self.root)
        self.assertNotIn('SyncLoadPolicy', (self.root / 'Baseline.ini').read_text(encoding='utf-8'))

    def judge(self):
        """sync_load_runs as a step: (its status, its detail)."""
        with contextlib.redirect_stdout(io.StringIO()):
            self.gate.step(self.gate.SYNC_LOADS_STEP, self.gate.sync_load_runs)
        return self.gate.results[-1][1], self.gate.results[-1][3]

    def host_step(self, name, parts, output=sync_loads_line(*LAUNCHED), started=None):
        """A step that declares Parts and starts Started of them (all by default), each run's output Output."""
        def make(log):
            del log
            for part in parts if started is None else started:
                self.run_one(output, part)
                self.gate.check_sync_loads('Demo', launcher=True)
            return ''
        with contextlib.redirect_stdout(io.StringIO()):
            return self.gate.step(name, make, runs=parts)

    def test_every_run_a_step_must_make_is_listed_once_it_left_a_checked_line(self):
        self.host_step('smoke', ('',))
        self.host_step('captures', ('empty DDC', 'warm DDC'))
        status, detail = self.judge()
        self.assertEqual((status, detail), ('ok', '3 runs, gameplay 0 in each; 3 with the phases UI start-up, BuildWorld, BeginPlay: smoke | '
                                                  'captures: empty DDC | captures: warm DDC'))
        log = next(self.gate.logs.glob('*SyncLoadPolicy*.log')).read_text(encoding='utf-8')
        self.assertEqual(log.splitlines()[1], 'captures: empty DDC: ' + sync_loads_line(*self.LAUNCHED).strip())

    def test_a_run_that_never_started_or_left_no_checked_line_fails_the_step(self):
        self.host_step('smoke', ('',))
        self.host_step('captures', ('empty DDC', 'warm DDC'), started=('empty DDC',))   # it passed, and made one run less
        self.assertEqual(self.judge()[0], 'FAILED')
        self.assertIn('1 of 3 editor and game runs left no checked "[assets] sync loads:" line: captures: warm DDC (log: ', self.judge()[1])
        self.host_step('captures', ('empty DDC', 'warm DDC'))
        self.assertEqual(self.judge()[0], 'ok')
        self.host_step('reload', ('',), output=sync_loads_line(gameplay=2))
        self.assertIn('1 of 4 editor and game runs left no checked "[assets] sync loads:" line: reload (log: ', self.judge()[1])

    def test_a_run_no_step_declared_is_asked_for_its_line_too(self):
        self.host_step('smoke', (), started=('a second attempt',), output=sync_loads_line(gameplay=1))
        self.assertIn('smoke: a second attempt', self.judge()[1])

    def test_a_step_that_could_not_run_still_expects_its_runs_and_one_left_out_does_not(self):
        self.gate.broken.add(('engine', 'Debug'))
        with contextlib.redirect_stdout(io.StringIO()):
            self.gate.step('smoke (Debug)', lambda log: '', needs=[('engine', 'Debug')], runs=('',))
        self.assertIn('smoke (Debug)', self.judge()[1])
        gate = self.gate = verify.Gate(verify.parse_options(['--steps=smoke Demo,captures with SyncLoadPolicy=Fail']))
        gate.run_dir, gate.logs = self.root / 'Last', self.root / 'Last' / 'Logs'
        self.host_step('smoke Demo', ('',))
        self.host_step('smoke Blank', ('',))
        self.assertEqual(self.judge(), ('ok', '1 runs, gameplay 0 in each; 1 with the phases UI start-up, BuildWorld, BeginPlay: smoke Demo'))

    def test_with_no_run_there_is_nothing_to_judge(self):
        status, detail = self.judge()
        self.assertEqual(status, 'FAILED')
        self.assertIn('no editor or game run in this verify', detail)


class CookedQueries(unittest.TestCase):
    """Gate.cooked_queries over a cook's report and AssetTool's answers this test writes: the project (query --cooked) and the
    package (query --cooked-registry) answer alike, what the report lists, and the report and dump types --cooked list the
    types COOKED_TYPES names."""

    NAME = 'Demo'
    SHIPPED = dict.fromkeys(((NAME, 'Win64-D3D12'), (NAME, 'Win64-Headless')), ('frt.DataTable', 'frt.Material', 'frt.Mesh', 'frt.Texture'))
    REPORT = {'assetList': [{'id': 'a1', 'path': '/Project/Textures/A.png', 'type': 'frt.Texture'},
                            {'id': 'a2', 'path': '/Project/Textures/B.png', 'type': 'frt.Texture'},
                            {'id': 'b1', 'path': '/Project/Models/Duck/Duck.gltf#mesh:#flat', 'type': 'frt.Mesh'},
                            {'id': 'c1', 'path': '/Project/Materials/M.frt', 'type': 'frt.Material'},
                            {'id': 'c2', 'path': '/Project/Models/Duck/Duck.gltf#material:M', 'type': 'frt.Material'},
                            {'id': 'd1', 'path': '/Project/Data/T.csv', 'type': 'frt.DataTable'}]}

    def types(self):
        return [{'kind': 'type', 'name': 'frt.Texture', 'assets': 2, 'subAssets': 0}, {'kind': 'type', 'name': 'frt.Mesh', 'assets': 0, 'subAssets': 1},
                {'kind': 'type', 'name': 'frt.Material', 'assets': 1, 'subAssets': 1}, {'kind': 'type', 'name': 'frt.DataTable', 'assets': 1, 'subAssets': 0},
                {'kind': 'type', 'name': 'Game.Unused', 'assets': 0, 'subAssets': 0}, {'kind': 'rowType', 'name': 'Game.Row', 'tables': 1, 'rows': 4}]

    def answer(self, text, package):
        """What both sides say, unless a test changes it."""
        del package
        if text in verify.REFUSED_COOKED_QUERIES:
            return 2, [{'error': f'COOK004 {text}', 'exitCode': 2, 'column': 1}]
        ids = {'type:frt.Texture': ['a1', 'a2'], 'type:frt.Mesh': ['b1'], 'type:frt.Material': ['c1'], 'type:frt.DataTable': ['d1']}.get(text, ['a2', 'a1'])
        return 0, [{'id': id_, 'name': id_} for id_ in ids] + [{'shown': len(ids)}]

    def run_step(self, change=None, types=None, packaged=True, report=None, config=None):
        """The step with Change(text, whether of the package, the answer) in place of an answer, over the package of Config (none:
        the step's own default); its detail or its StepFailed. self.asked: the scopes each text was asked in."""
        target = 'Win64-Headless' if config == 'Release-Headless' else 'Win64-D3D12'
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        package = Path(folder.name)
        if packaged:
            (package / 'Content').mkdir()
            (package / verify.COOKED_REGISTRY_FILE).write_bytes(b'')
        self.asked = {}

        def query(gate, log, command, codes, env=None):
            text, scope = command[command.index('query') + 1:command.index('query') + 3]
            self.asked.setdefault(text, []).append(scope)
            in_package = scope == f'--cooked-registry={package / verify.COOKED_REGISTRY_FILE}'
            self.assertTrue(in_package or scope == f'--cooked={target}', scope)
            answer = self.answer(text, in_package)
            code, lines = change(text, in_package, answer) if change else answer
            self.assertIn(code, codes)
            return code, lines

        def dump(gate, log, command, code):
            self.assertIn(f'--cooked={target}', command)
            return self.types() if types is None else types

        def package_dir(gate, name, of='Release-Default'):
            self.assertEqual(of, config or 'Release-Default')
            return package

        def cook_report(name, of):
            self.assertEqual(of, target)
            return Path('CookReport.json'), report or self.REPORT
        gate = verify.Gate(verify.parse_options([]))
        with mock.patch.object(verify.Gate, 'assets_json_codes', query), mock.patch.object(verify.Gate, 'assets_json', dump), \
                mock.patch.object(verify.Gate, 'package_dir', package_dir), mock.patch.object(verify, 'COOKED_TYPES', self.SHIPPED), \
                mock.patch.object(verify.Gate, 'cook_report', staticmethod(cook_report)):
            try:
                return gate.cooked_queries(Path('log'), self.NAME, *([config] if config else []))
            except verify.StepFailed as failure:
                return failure

    def test_equal_answers_pass_and_every_type_and_text_is_asked_of_both(self):
        result = self.run_step()
        self.assertIsInstance(result, str, str(result))
        self.assertIn('4 cooked types', result)
        self.assertIn('type:frt.Texture 2, type:frt.Mesh 1, type:frt.Material 1, type:frt.DataTable 1', result)
        self.assertEqual(set(self.asked), {'type:frt.Texture', 'type:frt.Mesh', 'type:frt.Material', 'type:frt.DataTable',
                                           *verify.COOKED_QUERIES[self.NAME], *verify.REFUSED_COOKED_QUERIES})
        self.assertTrue(all(len(scopes) == 2 and scopes[0] != scopes[1] for scopes in self.asked.values()))

    def test_a_headless_package_is_asked_for_its_own_target(self):
        result = self.run_step(config='Release-Headless')
        self.assertIsInstance(result, str, str(result))
        self.assertIn('4 cooked types', result)

    def test_every_template_asks_for_a_name_a_primary_name_an_order_and_a_limit_and_two_refusals(self):
        self.assertEqual(set(verify.COOKED_QUERIES), set(verify.TEMPLATES))
        for name, texts in verify.COOKED_QUERIES.items():
            for part in ('$Name:', '$PrimaryName=', 'order:$PrimaryName', ' desc ', 'limit:'):
                self.assertTrue(any(part in text for text in texts), f'{name}: {part}')
        self.assertEqual(len(verify.REFUSED_COOKED_QUERIES), 2)

    def test_each_slip_fails(self):
        name = '$PrimaryName=IAM_Editor'
        refused = verify.REFUSED_COOKED_QUERIES[0]

        def only_package(text_, change):
            return lambda text, package, answer: change(answer) if package and text == text_ else answer

        def both(text_, change):
            return lambda text, package, answer: change(answer) if text == text_ else answer
        for what, change, expected in (
                ('another order in the package', only_package(name, lambda a: (a[0], [a[1][1], a[1][0], a[1][2]])), 'answered otherwise by the package'),
                ('a line less in the package', only_package(name, lambda a: (a[0], a[1][:-1])), 'answered otherwise by the package'),
                ('a column in one of them alone', only_package(name, lambda a: (a[0], [{**a[1][0], 'primaryName': 'x'}, *a[1][1:]])),
                 'answered otherwise by the package'),
                ('another exit code', only_package(name, lambda a: (2, a[1])), 'answered otherwise by the package'),
                ('a type found in neither', both('type:frt.Texture', lambda a: (0, [{'shown': 0}])), 'finds 0 asset(s)'),
                ('a type found in part by both', both('type:frt.Texture', lambda a: (0, [a[1][0], {'shown': 1}])), 'not the 2 of'),
                ('nothing found by either', both(name, lambda a: (0, [{'shown': 0}])), 'finds 0 asset(s)'),
                ('an editor scope answered by both', both(refused, lambda a: (0, [{'id': 'a1'}, {'shown': 1}])), 'not refused with COOK004'),
                ('refused for another reason', both(refused, lambda a: (2, [{'error': "no type has a tag 'dir'", 'exitCode': 2, 'column': 1}])),
                 'not refused with COOK004')):
            with self.subTest(what=what):
                failure = self.run_step(change)
                self.assertIsInstance(failure, verify.StepFailed, str(failure))
                self.assertIn(expected, str(failure))
        self.assertIsInstance(self.run_step(packaged=False), verify.StepFailed)

    def test_the_listed_types_are_the_report_s(self):
        types = self.types()
        for what, listed, expected in (
                ('a type not listed', types[1:], 'frt.Texture not listed, not (2, 0)'),
                ('an asset too few', [{**types[0], 'assets': 1}, *types[1:]], 'frt.Texture (1, 0), not (2, 0)'),
                ('its sub-assets not counted', [*types[:2], {**types[2], 'subAssets': 0}, *types[3:]], 'frt.Material (1, 0), not (1, 1)'),
                ('a type that ships nothing', [*types, {'kind': 'type', 'name': 'frt.Raw', 'assets': 1, 'subAssets': 0}], 'frt.Raw (1, 0), not there'),
                ('no rows', types[:-1], 'the rows of 0 table(s), not 1')):
            with self.subTest(what=what):
                failure = self.run_step(types=listed)
                self.assertIsInstance(failure, verify.StepFailed, str(failure))
                self.assertIn(expected, str(failure))

    def test_a_type_missing_from_the_report_and_the_dump_alike_fails_and_so_does_one_more(self):
        assets = self.REPORT['assetList']
        self.assertIsInstance(self.run_step(report={'assetList': assets}), str)
        for what, report, listed, expected in (
                ('one less', assets[2:], self.types()[1:], 'lists the types frt.DataTable, frt.Material, frt.Mesh, not frt.DataTable, frt.Material, '
                                                           'frt.Mesh, frt.Texture (COOKED_TYPES)'),
                ('one more', [*assets, {'id': 'e1', 'path': '/Engine/Font.ttf', 'type': 'frt.Raw'}],
                 [*self.types(), {'kind': 'type', 'name': 'frt.Raw', 'assets': 1, 'subAssets': 0}], 'frt.Raw, frt.Texture, not frt.DataTable'),
                ('no asset', [], [], 'lists the types of no asset, not frt.DataTable')):
            with self.subTest(what=what):
                failure = self.run_step(types=listed, report={'assetList': report})
                self.assertIsInstance(failure, verify.StepFailed, str(failure))
                self.assertIn(expected, str(failure))
                self.assertEqual(self.asked, {})

    def test_every_package_that_is_asked_has_its_types(self):
        self.assertEqual(set(verify.COOKED_TYPES), {(name, 'Win64-D3D12') for name in verify.TEMPLATES} | {(verify.HEADLESS_TEMPLATE, 'Win64-Headless')})
        for (name, _), types in verify.COOKED_TYPES.items():
            self.assertEqual(list(types), sorted(set(types)), name)


# Tools/Verify/DccFixturesTest.py's cases run here too (the 'verify self-test' step): the Python DCC writers.
from DccFixturesTest import Archives as DccArchives, Pixels as DccPixels, Png as DccPng, Psd as DccPsd, Stage as DccStageFiles  # noqa: E402,F401


class NewProjectIgnores(unittest.TestCase):
    """Templates/Common/.gitignore, which every new project gets, and the check of the scratch copy that reads git's answer
    (check_nothing_stray), in a repository of the test's own."""
    # Written by FRT.bat generate, by Tools/Hart/HartProject.py, by platform::WriteFileAtomic and GetCopyTempPath (AssetWriter.cpp),
    # and by the file watcher.
    STRAY = ('Lava.sln', 'Lava.ProjectModel.json', 'Lava.Selection.json', '.clangd', '.clangd.tmp', 'Local/Editor/AssetEditor.yml',
             'Content/Materials/.Lava.frt.126448-2.tmp', 'Content/Materials/.Lava.frt.meta.126448-3.tmp',
             'Content/.0123456789abcdef0123456789abcdef-4.tmp', 'Config/.Game.ini.7-1.tmp', 'Content/.frt-fence-126448-7')
    KEPT = ('Lava.frtproject', '.gitattributes', 'Source/.clangd', 'Content/Data/Old.ProjectModel.json', 'Content/Materials/Lava.frt',
            'Content/Materials/Lava.frt.meta', 'Content/Textures/A.tmp.png', 'Content/Textures/tmp.png')

    def setUp(self):
        folder = tempfile.TemporaryDirectory(prefix='frt-ignores-')
        self.addCleanup(folder.cleanup)
        self.project = Path(folder.name).resolve() / 'Lava'
        self.project.mkdir()
        self.git('init', '--quiet')
        self.assertEqual(Path(self.git('rev-parse', '--show-toplevel').strip()).resolve(), self.project)
        (self.project / '.gitignore').write_bytes((verify.ROOT / 'Templates' / 'Common' / '.gitignore').read_bytes())
        self.gate = verify.Gate.__new__(verify.Gate)
        self.gate.scratch_root = self.project.parent

    def git(self, *arguments):
        answer = verify.output_of(['git', '-C', str(self.project), *arguments])
        self.assertIsNotNone(answer, f'git {arguments}')
        return answer.decode('utf-8')

    def write(self, names):
        for name in names:
            (self.project / name).parent.mkdir(parents=True, exist_ok=True)
            (self.project / name).write_text(name, encoding='utf-8')

    def test_git_takes_what_a_person_made_and_nothing_else(self):
        self.write(self.STRAY + self.KEPT)
        self.git('add', '--all')
        self.assertEqual(set(self.git('ls-files').splitlines()), {'.gitignore', *self.KEPT})

    def test_a_copy_with_a_file_that_git_would_take_fails_the_check(self):
        self.write(self.KEPT)
        self.git('add', '--all')
        self.write(self.STRAY)
        self.gate.check_nothing_stray(self.project)
        self.write(['Lava.compile.json'])
        with self.assertRaisesRegex(verify.StepFailed, r'has 1 file\(s\) that git does not ignore: Lava\.compile\.json'):
            self.gate.check_nothing_stray(self.project)


if __name__ == '__main__':
    result = unittest.main(exit=False, verbosity=1).result
    count = result.testsRun
    if result.wasSuccessful():
        print(f'verify self-test: {count} tests passed')
        sys.exit(0)
    sys.exit(1)
