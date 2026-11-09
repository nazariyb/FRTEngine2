"""Unit tests of Tools/Verify/RelativePerf.py: the decision rule on synthetic figures, the schedule with an injected
runner, the figure readers, the reference choice in a temporary git repository and the CPU sets. No Core-Test process
runs. Verify runs it in every mode (the 'relative perf driver tests' step).

    python -I Tools/Verify/RelativePerfTest.py

Standard library only.
"""
import contextlib
import copy
import io
import json
import math
import os
import random
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))   # -I leaves the script's directory off sys.path
sys.dont_write_bytecode = True    # no __pycache__ in the tree (verify's git status)
import RelativePerf as rp  # noqa: E402


def noisy(rng, value, sigma):
    return value * math.exp(rng.gauss(0.0, sigma))


def make_pairs(rng, base, ratio, sigma, screen, confirm=0, confirm_ratio=None):
    """Pairs (ref, tip, phase): each side its own lognormal noise; the tip Ratio times slower."""
    pairs = []
    for i in range(screen + confirm):
        phase = 'screen' if i < screen else 'confirm'
        factor = ratio if phase == 'screen' or confirm_ratio is None else confirm_ratio
        pairs.append((noisy(rng, base, sigma), noisy(rng, base * factor, sigma), phase))
    return pairs


def run(status='passed', figures=None, meta=None, seconds=1.0, failures=None, problems=None):
    return {'status': status, 'code': 0 if status == 'passed' else 1, 'seconds': seconds, 'failures': failures or [],
            'figures': figures or {}, 'meta': meta or {}, 'problems': problems or [], 'source': 'figures'}


def line(name, unit='ms', judged=True, guard=1.0, spec=2.0, better='lower', test='Suite.Test'):
    return {'v': 1, 'test': test, 'prefix': 'registry', 'name': name, 'unit': unit, 'better': better, 'spec': spec,
            'revision': None, 'guard': guard, 'target': spec, 'judged': judged, 'build': 'Release'}


def entry(pairs, meta, cls='light', side='both'):
    return {'index': 0, 'side': side, 'cost': 1.0, 'class': cls, 'pairs': pairs, 'meta': meta, 'stopped': None, 'single': None}


def pair(ref_run, tip_run, phase='screen', busy=False):
    return {'round': 0, 'phase': phase, 'first': 'ref', 'ref': ref_run, 'tip': tip_run, 'info': {'busy': busy}}


class DecisionRule(unittest.TestCase):
    def setUp(self):
        self.rng = random.Random(1234)

    def test_01_identical_distributions_are_ok(self):
        verdict = rp.judge(make_pairs(self.rng, 10.0, 1.0, 0.03, 5), 'ms', 'lower', 'time')
        self.assertEqual(verdict['verdict'], 'ok')
        self.assertFalse(verdict['flagged'])

    def test_02_a_quarter_slower_is_flagged_then_slower(self):
        pairs = make_pairs(self.rng, 10.0, 1.25, 0.03, 5)
        self.assertTrue(rp.judge(pairs, 'ms', 'lower', 'time')['flagged'])
        verdict = rp.judge(make_pairs(self.rng, 10.0, 1.25, 0.03, 5, 4), 'ms', 'lower', 'time')
        self.assertEqual(verdict['verdict'], 'SLOWER')
        self.assertEqual(verdict['n'], 9)

    def test_03_below_rel_min_is_ok(self):
        self.assertEqual(rp.judge(make_pairs(self.rng, 10.0, 1.08, 0.01, 5, 4), 'ms', 'lower', 'time')['verdict'], 'ok')

    def test_04_below_the_floor_is_ok(self):
        pairs = [(0.0020, 0.0026, 'screen')] * 5 + [(0.0020, 0.0026, 'confirm')] * 4
        verdict = rp.judge(pairs, 'ms', 'lower', 'time')
        self.assertEqual(verdict['verdict'], 'ok')
        self.assertEqual(verdict['reason'], 'below floor')

    def test_05_one_outlying_pair_is_ok(self):
        pairs = [(0.10, 0.10, 'screen')] * 4 + [(0.10, 3.55, 'screen')]
        verdict = rp.judge(pairs, 'ms', 'lower', 'time')
        self.assertEqual(verdict['verdict'], 'ok')
        self.assertFalse(verdict['flagged'])

    def test_06_a_noisy_figure_slightly_slower_is_not_slower(self):
        verdict = rp.judge(make_pairs(self.rng, 10.0, 1.15, 0.20, 5, 4), 'ms', 'lower', 'time')
        self.assertNotEqual(verdict['verdict'], 'SLOWER')

    def test_07_rates_judge_the_other_way(self):
        slower = rp.judge(make_pairs(self.rng, 15.0, 0.8, 0.02, 5, 4), 'MB/s', 'higher', 'rate')
        self.assertEqual(slower['verdict'], 'SLOWER')
        faster = rp.judge(make_pairs(self.rng, 15.0, 1.2, 0.02, 5), 'MB/s', 'higher', 'rate')
        self.assertEqual(faster['verdict'], 'faster')

    def test_08_faster_and_unconfirmed(self):
        self.assertEqual(rp.judge(make_pairs(self.rng, 10.0, 0.7, 0.02, 5), 'ms', 'lower', 'time')['verdict'], 'faster')
        self.assertEqual(rp.judge([(10.0, 7.0, 'screen')], 'ms', 'lower', 'time')['verdict'], 'faster (unconfirmed)')

    def test_09_flagged_but_clean_in_confirmation_is_a_warning(self):
        pairs = make_pairs(self.rng, 10.0, 1.2, 0.01, 5, 4, confirm_ratio=1.0)
        verdict = rp.judge(pairs, 'ms', 'lower', 'time')
        self.assertTrue(verdict['flagged'])
        self.assertEqual(verdict['verdict'], 'slower?')

    def test_10_memory(self):
        self.assertEqual(rp.judge([(11.82, 13.24, 'screen')] * 5 + [(11.82, 13.24, 'confirm')] * 4, 'MB', 'lower', 'memory')['verdict'], 'SLOWER')
        self.assertEqual(rp.judge([(11.82, 12.40, 'screen')] * 5, 'MB', 'lower', 'memory')['verdict'], 'ok')
        self.assertEqual(rp.judge([(11.82, 11.85, 'screen')] * 5, 'MB', 'lower', 'memory')['verdict'], 'ok')

    def test_11_extreme_figures(self):
        name = 'NewFileBurstSlowestMs'
        self.assertEqual(rp.figure_class(name, 'ms', 'light', 0.8), 'extreme')
        self.assertEqual(rp.judge(make_pairs(self.rng, 0.8, 1.2, 0.02, 5, 4), 'ms', 'lower', 'extreme')['verdict'], 'ok')
        self.assertEqual(rp.judge(make_pairs(self.rng, 0.8, 1.5, 0.02, 1, 3), 'ms', 'lower', 'extreme')['verdict'], 'SLOWER')
        half = [(0.8, 1.2, 'screen'), (0.8, 1.2, 'confirm'), (0.8, 0.8, 'confirm'), (0.8, 0.8, 'confirm')]
        self.assertNotEqual(rp.judge(half, 'ms', 'lower', 'extreme')['verdict'], 'SLOWER')

    def test_12_ties_at_a_deadline_do_not_agree(self):
        # The deferred frame sits at the slice deadline: 1.6512 against 1.6515 is no slowdown.
        pairs = [(1.6512, 1.6515, 'screen')] * 5
        self.assertEqual(rp.judge(pairs, 'ms', 'lower', 'time')['verdict'], 'ok')

    def test_13_noise_floor_widens_the_threshold(self):
        pairs = [(10.0, 12.6, 'screen')] * 5 + [(10.0, 12.6, 'confirm')] * 4
        self.assertEqual(rp.judge(pairs, 'ms', 'lower', 'time')['verdict'], 'SLOWER')
        self.assertNotEqual(rp.judge(pairs, 'ms', 'lower', 'time', noise_floor=0.3)['verdict'], 'SLOWER')

    def test_15_the_confirmation_pairs_must_repeat_the_slowdown(self):
        # Screening at 1.3x, confirmation at 1.08x: the median, the agree share (all above 1.05) and the threshold pass,
        # but the confirmation pairs alone stay below 1 + rel_min (1.1 for 'time'): not SLOWER.
        pairs = [(10.0, 13.0, 'screen')] * 5 + [(10.0, 10.8, 'confirm')] * 4
        verdict = rp.judge(pairs, 'ms', 'lower', 'time')
        self.assertTrue(verdict['flagged'])
        self.assertEqual(verdict['agree'], '9/9')
        self.assertEqual(verdict['verdict'], 'slower?')
        self.assertEqual(verdict['reason'], 'the confirmation pairs did not repeat it')
        # The same at 1.06x, just above the agree level: still not confirmed.
        pairs = [(10.0, 13.0, 'screen')] * 5 + [(10.0, 10.6, 'confirm')] * 4
        self.assertNotEqual(rp.judge(pairs, 'ms', 'lower', 'time')['verdict'], 'SLOWER')
        # Screening alone, however clear, is never SLOWER.
        self.assertEqual(rp.judge([(10.0, 20.0, 'screen')] * 9, 'ms', 'lower', 'time')['verdict'], 'slower?')

    def test_16_three_pairs_are_never_slower(self):
        pairs = [(10.0, 20.0, 'screen'), (10.0, 20.0, 'confirm'), (10.0, 20.0, 'confirm')]
        verdict = rp.judge(pairs, 'ms', 'lower', 'time')
        self.assertEqual(verdict['verdict'], 'slower?')
        self.assertEqual(verdict['reason'], '3 pairs')
        self.assertEqual(rp.judge(pairs + [(10.0, 20.0, 'confirm')], 'ms', 'lower', 'time')['verdict'], 'SLOWER')

    def test_17_a_stored_floor_widens_the_threshold_only_up_to_the_cap(self):
        cap = math.log1p(rp.FLOOR_THRESHOLD_CAP)
        for n in (1, 3, 5, 9):
            self.assertLessEqual(rp.threshold_of(rp.Z_FINAL, n, 0.0, 5.0, 0.25), cap + 1e-12)
            self.assertLessEqual(rp.threshold_of(rp.Z_SCREEN, n, 0.0, 5.0, 0.25), cap + 1e-12)
        # The run's own spread is not capped.
        self.assertGreater(rp.threshold_of(rp.Z_FINAL, 5, 1.0, 0.0, 0.10), cap)
        # A huge floor still lets a heavy test's 1.55x slowdown fail (1 screening pair, 4 confirmation pairs).
        pairs = [(100.0, 155.0, 'screen')] + [(100.0, 155.0, 'confirm')] * 4
        self.assertTrue(rp.judge(pairs[:1], 'ms', 'lower', 'noisy', noise_floor=1.1)['flagged'])
        self.assertEqual(rp.judge(pairs, 'ms', 'lower', 'noisy', noise_floor=1.1)['verdict'], 'SLOWER')
        self.assertNotEqual(rp.judge([(100.0, 145.0, p) for _, _, p in pairs], 'ms', 'lower', 'noisy', noise_floor=1.1)['verdict'], 'SLOWER')

    def test_18_a_reported_figure_is_not_gated(self):
        self.assertFalse(rp.is_gated(line('A', judged=False, guard=1.0, spec=2.0)))
        self.assertTrue(rp.is_gated(line('A', judged=True, guard=None, spec=2.0)))
        self.assertFalse(rp.is_gated(line('A', judged=True, guard=None, spec=None)))

    def test_14_classes(self):
        self.assertEqual(rp.figure_class('GuidLookupNs', 'ns', 'light', 25.0), 'noisy')
        self.assertEqual(rp.figure_class('PathLookupUs', 'us', 'light', 0.1), 'noisy')
        self.assertEqual(rp.figure_class('ParseAndCompileUs', 'us', 'light', 4.2), 'time')
        self.assertEqual(rp.figure_class('ThreePredicateRowMs', 'ms', 'heavy', 2.0), 'noisy')
        self.assertEqual(rp.figure_class('WarmStart20kMs', 'ms', 'medium', 30.0), 'noisy')
        self.assertEqual(rp.figure_class('OneEditCommitMs', 'ms', 'light', 0.04), 'time')
        self.assertEqual(rp.figure_class('ResidentMemoryMB', 'MB', 'light', 11.8), 'memory')
        self.assertEqual(rp.figure_class('FiveThousandRowTableFrames', 'frames', 'light', 6.0), 'unknown')


class MonteCarlo(unittest.TestCase):
    """The rule's error rates over the full screen-then-confirm sequence, with noise like the reference PC's on CCD0
    (M5: the 100k warm start 257-342 ms over 5 processes, lookups 0.10-0.17 us, one process in 5-10 an outlier)."""

    def simulate(self, cls, screen, confirm, sigma, ratio, trials, outlier=0.15, outlier_factor=1.35, seed=7, floor=0.0):
        rng = random.Random(seed)

        def process(value):
            v = noisy(rng, value, sigma)
            return v * outlier_factor if rng.random() < outlier else v

        slower = 0
        for _ in range(trials):
            pairs = [(process(100.0), process(100.0 * ratio), 'screen') for _ in range(screen)]
            if rp.judge(pairs, 'ms', 'lower', cls, floor)['flagged']:
                pairs += [(process(100.0), process(100.0 * ratio), 'confirm') for _ in range(confirm)]
            slower += rp.judge(pairs, 'ms', 'lower', cls, floor)['verdict'] == 'SLOWER'
        return slower / trials

    def test_false_failures_are_rare_and_real_slowdowns_are_caught(self):
        # Heavy tests: 1 screening pair, 4 confirmation pairs, the warm start's spread (about 10% a process).
        self.assertLessEqual(self.simulate('noisy', 1, 4, 0.10, 1.0, 4000), 0.003)
        self.assertGreaterEqual(self.simulate('noisy', 1, 4, 0.10, 2.0, 1000), 0.93)
        self.assertGreaterEqual(self.simulate('noisy', 1, 4, 0.10, 1.6, 1000, outlier=0.0), 0.93)
        # Light, sub-microsecond lookups: 5 + 4 pairs, about 15% a process.
        self.assertLessEqual(self.simulate('noisy', 5, 4, 0.15, 1.0, 4000), 0.003)
        self.assertGreaterEqual(self.simulate('noisy', 5, 4, 0.15, 2.0, 1000), 0.95)
        # Medium, quiet figures (about 3%): 3 + 4 pairs; a 25% slowdown is caught, nearly always without outliers.
        self.assertLessEqual(self.simulate('time', 3, 4, 0.03, 1.0, 4000, outlier=0.1), 0.001)
        self.assertGreaterEqual(self.simulate('time', 3, 4, 0.03, 1.25, 1000, outlier=0.0), 0.98)
        self.assertGreaterEqual(self.simulate('time', 3, 4, 0.03, 1.25, 1000, outlier=0.1), 0.80)

    def test_with_the_largest_shipped_floors(self):
        # The largest floor RelativePerfNoise.json holds: a 2x slowdown of a noisy lookup (5 + 4 pairs) or of a medium
        # test (3 + 4) is still caught, and A/A runs still pass. A heavy test (1 + 4) with such a floor screens at the
        # cap (+50%) on its single pair, so a reference-side outlier hides a 2x slowdown about one time in ten.
        largest = max(rp.load_noise().values())
        self.assertGreaterEqual(self.simulate('noisy', 5, 4, 0.15, 2.0, 1000, floor=largest), 0.95)
        self.assertGreaterEqual(self.simulate('noisy', 3, 4, 0.10, 2.0, 1000, floor=largest), 0.93)
        self.assertGreaterEqual(self.simulate('noisy', 1, 4, 0.10, 2.0, 1000, floor=largest), 0.87)
        self.assertLessEqual(self.simulate('noisy', 5, 4, 0.15, 1.0, 2000, floor=largest), 0.003)
        self.assertLessEqual(self.simulate('noisy', 1, 4, 0.10, 1.0, 2000, floor=largest), 0.003)


class NoiseFile(unittest.TestCase):
    def test_every_gated_figure_can_fail_at_its_planned_pairs(self):
        # Each figure of the shipped file, at every plan (light 5 + 4, medium 3 + 4, heavy 1 + 4) and every time class:
        # a steady 1.55x slowdown is flagged at screening and SLOWER after confirmation.
        noise = rp.load_noise()
        self.assertTrue(noise, 'Tools/Verify/RelativePerfNoise.json holds no floor')
        for key, floor in noise.items():
            for cls in ('time', 'noisy', 'extreme', 'rate'):
                for plan in ('light', 'medium', 'heavy'):
                    screen = rp.SCREENING_PAIRS[plan]
                    pairs = [(10.0, 15.5, 'screen')] * screen
                    self.assertTrue(rp.judge(pairs, 'ms', 'lower', cls, floor)['flagged'], (key, cls, plan))
                    pairs += [(10.0, 15.5, 'confirm')] * rp.CONFIRMATION_PAIRS[plan]
                    self.assertEqual(rp.judge(pairs, 'ms', 'lower', cls, floor)['verdict'], 'SLOWER', (key, cls, plan))

    def test_merging_takes_the_median(self):
        data = rp.merge_noise({}, {'T|A': 0.10, 'T|B': 0.50}, 'one')
        data = rp.merge_noise(data, {'T|A': 0.12}, 'two')
        data = rp.merge_noise(data, {'T|A': 0.90, 'T|B': 0.20}, 'three (loaded)')
        self.assertEqual(data['figures'], {'T|A': 0.12, 'T|B': 0.35})
        self.assertEqual(data['samples']['T|A'], [0.10, 0.12, 0.90])
        self.assertEqual(data['sources'], ['one', 'two', 'three (loaded)'])
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / 'noise.json'
            path.write_text(json.dumps(data), encoding='utf-8')
            self.assertEqual(rp.load_noise(path), {'T|A': 0.12, 'T|B': 0.35})

    def test_calibration_uses_quiet_pairs_only_and_enough_of_them(self):
        meta = {'A': line('A')}
        values = [1.0, 1.1, 0.9, 1.05, 0.95, 1.2]
        quiet = [pair(run(figures={'A': 1.0}), run(figures={'A': v}, meta=meta)) for v in values]
        busy = [pair(run(figures={'A': 1.0}), run(figures={'A': 3.0}, meta=meta), busy=True) for _ in range(3)]
        _, floors, _ = rp.calibration({'tests': {'S.T': entry(quiet + busy, meta)}})
        expected = rp.judge([(1.0, v, 'screen') for v in values], 'ms', 'lower', 'time')['spread']
        self.assertAlmostEqual(floors['S.T|A'], round(expected, 4))
        _, floors, _ = rp.calibration({'tests': {'S.T': entry(quiet[:4] + busy, meta)}})
        self.assertNotIn('S.T|A', floors)


class Evaluation(unittest.TestCase):
    def results(self, tests, **extra):
        data = {'version': 1, 'tests': tests, 'incomplete': None, 'reference': {'short': 'abc1234'}}
        data.update(extra)
        return data

    def test_reported_figure_slower_does_not_fail(self):
        meta = {'Reported': line('Reported', judged=False, guard=None, spec=None)}
        pairs = [pair(run(figures={'Reported': 1.0}), run(figures={'Reported': 2.0}, meta=meta), phase) for phase in ['screen'] * 5 + ['confirm'] * 4]
        rows, _, code, _ = rp.evaluate(self.results({'S.T': entry(pairs, meta)}))
        self.assertEqual(rows[0]['verdict'], '(SLOWER)')
        self.assertEqual(code, 0)

    def test_gated_slower_fails(self):
        meta = {'Gated': line('Gated')}
        pairs = [pair(run(figures={'Gated': 1.0}), run(figures={'Gated': 2.0}, meta=meta), phase) for phase in ['screen'] * 5 + ['confirm'] * 4]
        rows, _, code, summary = rp.evaluate(self.results({'S.T': entry(pairs, meta)}))
        self.assertEqual(rows[0]['verdict'], 'SLOWER')
        self.assertEqual(code, 1)
        self.assertIn('1 slower (Gated +100%)', summary)

    def test_new_gone_broken_failed_and_empty(self):
        meta = {'A': line('A'), 'B': line('B')}
        # The tip lost C and gained the gated B, and the reference's unit of C is unknown: a rename that cannot be
        # paired, so the run is not judged (a renamed and slower figure must not pass unseen).
        ok_pairs = [pair(run(figures={'A': 1.0, 'C': 1.0}), run(figures={'A': 1.0, 'B': 1.0}, meta=meta)) for _ in range(5)]
        rows, problems, code, summary = rp.evaluate(self.results({'S.T': entry(ok_pairs, meta)}))
        verdicts = {r['name']: r['verdict'] for r in rows}
        self.assertEqual(verdicts, {'A': 'ok', 'B': 'new', 'C': 'gone'})
        self.assertEqual(code, 2)
        self.assertIn('renamed or moved beyond pairing', summary)
        self.assertIn('1 gated figure(s) not judged', summary)
        self.assertTrue(any(p.startswith('possible rename: S.T') for p in problems))
        # The reference reports C in the same unit: one lost, one gained, paired as a rename and judged.
        ref_meta = {'C': line('C')}
        renamed = [pair(run(figures={'A': 1.0, 'C': 1.0}, meta=ref_meta), run(figures={'A': 1.0, 'B': 2.0}, meta=meta), phase)
                   for phase in ['screen'] * 5 + ['confirm'] * 4]
        test_entry = entry(renamed, meta)
        test_entry['ref_meta'] = rp.strip_values(ref_meta)
        rows, _, code, summary = rp.evaluate(self.results({'S.T': test_entry}))
        self.assertEqual({r['name']: (r['verdict'], r.get('renamed_from')) for r in rows}, {'A': ('ok', None), 'B': ('SLOWER', 'C')})
        self.assertEqual(code, 1)
        # Another unit: not a rename.
        test_entry['ref_meta'] = {'C': dict(rp.strip_values(ref_meta)['C'], unit='us')}
        self.assertEqual(rp.evaluate(self.results({'S.T': test_entry}))[2], 2)
        # Only gained, or only lost: judged, the figures counted as not judged.
        gained = [pair(run(figures={'A': 1.0}), run(figures={'A': 1.0, 'B': 1.0}, meta=meta)) for _ in range(5)]
        rows, _, code, summary = rp.evaluate(self.results({'S.T': entry(gained, meta)}))
        self.assertEqual(code, 0)
        self.assertIn('1 gated figure(s) not judged', summary)
        lost = entry([pair(run(figures={'A': 1.0, 'C': 1.0}), run(figures={'A': 1.0}, meta={'A': line('A')})) for _ in range(5)], {'A': line('A')})
        lost['ref_meta'] = rp.strip_values(ref_meta)
        rows, _, code, summary = rp.evaluate(self.results({'S.T': lost}))
        self.assertEqual(code, 0)
        self.assertIn('1 gated figure(s) not judged', summary)
        clean = [pair(run(figures={'A': 1.0}), run(figures={'A': 1.0}, meta={'A': line('A')})) for _ in range(5)]
        # A broken reference: no reference, not the tip's fault.
        broken = [pair(run('failed', failures=['Expected equality']), run(figures={'A': 1.0}, meta=meta))]
        rows, problems, code, _ = rp.evaluate(self.results({'S.T': entry(broken, meta), 'S.U': entry(clean, {'A': line('A')})}))
        self.assertIn('no reference', [r['verdict'] for r in rows])
        self.assertTrue(any('reference failed' in p for p in problems))
        self.assertEqual(code, 0)
        # A legacy reference that failed only on its own guard counts.
        guarded = [pair(run('failed', figures={'A': 1.0}, failures=['A (regression guard)']), run(figures={'A': 1.0}, meta=meta))]
        rows, _, _, _ = rp.evaluate(self.results({'S.T': entry(guarded, meta)}))
        self.assertEqual([r['verdict'] for r in rows if r['name'] == 'A'], ['ok'])
        # Tip failures and timeouts fail the step.
        for status in ('failed', 'timeout', 'crashed'):
            failed = [pair(run(figures={'A': 1.0}), run(status, figures={'A': 1.0}, meta=meta))]
            self.assertEqual(rp.evaluate(self.results({'S.T': entry(failed, meta)}))[2], 1, status)
        # A name repeated by the tip is the tip's bug.
        repeated = [pair(run(figures={'A': 1.0}), run(figures={'A': 1.0}, meta=meta, problems=['repeated: A (each name ...)']))]
        self.assertEqual(rp.evaluate(self.results({'S.T': entry(repeated, meta)}))[2], 1)
        # No figure at all: not judged.
        empty = [pair(run(), run())]
        self.assertEqual(rp.evaluate(self.results({'S.T': entry(empty, {}, cls='none')}))[2], 2)
        # A new test and a test gone.
        new = entry([], meta, side='new')
        new['single'] = run(figures={'A': 1.0}, meta=meta)
        gone = entry([], {}, side='gone')
        gone['single'] = run(figures={'A': 1.0})
        rows, _, code, summary = rp.evaluate(self.results({'S.New': new, 'S.Gone': gone, 'S.T': entry(clean, {'A': line('A')})}))
        self.assertIn('new', [r['verdict'] for r in rows if r['test'] == 'S.New'])
        self.assertIn('gone', [r['verdict'] for r in rows if r['test'] == 'S.Gone'])
        self.assertEqual(code, 0)
        self.assertIn('2 gated figure(s) not judged', summary)
        # A gated figure of a test that is gone, reported as new by another test: moved, not judged.
        gone['ref_meta'] = {'A': rp.strip_values({'A': line('A')})['A']}
        moved = entry([], {'A': line('A')}, side='new')
        moved['single'] = run(figures={'A': 1.0}, meta={'A': line('A')})
        rows, _, code, summary = rp.evaluate(self.results({'S.Moved': moved, 'S.Gone': gone, 'S.T': entry(clean, {'A': line('A')})}))
        self.assertEqual(code, 2)
        self.assertIn('S.Gone: A gone, reported as new elsewhere', summary)

    def test_slower_fails_even_when_the_deadline_cut_the_plan(self):
        meta = {'Gated': line('Gated')}
        pairs = [pair(run(figures={'Gated': 1.0}), run(figures={'Gated': 2.0}, meta=meta), phase) for phase in ['screen'] * 5 + ['confirm'] * 4]
        rows, _, code, summary = rp.evaluate(self.results({'S.T': entry(pairs, meta)}, incomplete='the deadline was reached'))
        self.assertEqual(code, 1)
        self.assertIn('not judged: the deadline was reached', summary)
        same = [pair(run(figures={'Gated': 1.0}), run(figures={'Gated': 1.0}, meta=meta)) for _ in range(5)]
        self.assertEqual(rp.evaluate(self.results({'S.T': entry(same, meta)}, incomplete='the deadline was reached'))[2], 2)

    def test_the_summary_says_when_the_reference_is_the_tip_itself(self):
        meta = {'A': line('A')}
        same = [pair(run(figures={'A': 1.0}), run(figures={'A': 1.0}, meta=meta)) for _ in range(5)]
        data = self.results({'S.T': entry(same, meta)}, reference={'sha': 'a' * 40, 'short': 'aaaaaaa', 'why': 'HEAD: uncommitted changes judged'},
                            tip={'sha': 'a' * 40})
        self.assertTrue(rp.evaluate(data)[3].startswith('vs aaaaaaa (HEAD: uncommitted changes judged): '))
        data['tip']['sha'] = 'b' * 40
        self.assertTrue(rp.evaluate(data)[3].startswith('vs aaaaaaa: '))

    def test_a_busy_machine_is_not_judged(self):
        meta = {'A': line('A')}
        pairs = [pair(run(figures={'A': 1.0}), run(figures={'A': 1.0}, meta=meta), busy=i < 2) for i in range(5)]
        self.assertEqual(rp.evaluate(self.results({'S.T': entry(pairs, meta)}))[2], 2)
        pairs[1]['info']['busy'] = False
        self.assertEqual(rp.evaluate(self.results({'S.T': entry(pairs, meta)}))[2], 0)


def slower_results(accept=None, warned=False, **extra):
    """S.DISABLED_T: A gated and twice as slow, B gated and the same, R reported and twice as slow; with Warned, W gated,
    twice as slow in screening only (slower?)."""
    meta = {'A': line('A'), 'B': line('B'), 'R': line('R', judged=False, guard=None, spec=None)}
    if warned:
        meta['W'] = line('W')

    def figures(a, b, r, w):
        return dict({'A': a, 'B': b, 'R': r}, **({'W': w} if warned else {}))

    pairs = [pair(run(figures=figures(1.0, 1.0, 1.0, 1.0)), run(figures=figures(2.0, 1.0, 2.0, 2.0 if phase == 'screen' else 1.0), meta=meta), phase)
             for phase in ['screen'] * 5 + ['confirm'] * 4]
    data ={'version': 1, 'tests': {'S.DISABLED_T': entry(pairs, meta)}, 'incomplete': None, 'reference': {'short': 'abc1234'}}
    if accept is not None:
        data['accept'] = accept
    data.update(extra)
    return data


class Accept(unittest.TestCase):
    """--perf-accept: a gated figure the branch is knowingly slower in, let through visibly."""

    def results(self, accept=None, **extra):
        return slower_results(accept, **extra)

    def verdicts(self, rows):
        return {r['name']: r['verdict'] for r in rows}

    def test_an_accepted_figure_passes_and_is_reported(self):
        rows, _, code, summary = rp.evaluate(self.results(), accept=['A'])
        self.assertEqual(self.verdicts(rows), {'A': 'accepted', 'B': 'ok', 'R': '(SLOWER)'})
        self.assertEqual(code, 0)
        self.assertIn('0 slower, 1 accepted (A +100%), 0 warned', summary)
        self.assertNotIn('unused', summary)
        self.assertIn('accepted [--perf-accept A]', '\n'.join(rp.format_table(rows)))
        # Without it: SLOWER, exit 1, and no accept part in the summary.
        rows, _, code, summary = rp.evaluate(self.results())
        self.assertEqual(self.verdicts(rows)['A'], 'SLOWER')
        self.assertEqual(code, 1)
        self.assertNotIn('accepted', summary)
        # Accepted sorts right after SLOWER, before the warnings.
        self.assertLess(rp.SEVERITY['SLOWER'], rp.SEVERITY['accepted'])
        self.assertLess(rp.SEVERITY['accepted'], rp.SEVERITY['slower?'])

    def test_a_pattern_that_matches_no_slower_figure_is_unused(self):
        for patterns in (['Z*'], ['B'], ['R'], ['a']):    # nothing, a figure that is ok, a reported one, another case
            rows, _, code, summary = rp.evaluate(self.results(), accept=patterns)
            self.assertEqual(self.verdicts(rows)['A'], 'SLOWER', patterns)
            self.assertEqual(code, 1, patterns)
            self.assertIn(f'1 slower (A +100%), 0 accepted, unused --perf-accept {patterns[0]}, 0 warned', summary)
        rows, _, code, summary = rp.evaluate(self.results(), accept=rp.parse_accept(['A,Z', ' B ,', 'A']))
        self.assertEqual(code, 0)
        self.assertIn('1 accepted (A +100%), unused --perf-accept Z, unused --perf-accept B', summary)
        self.assertEqual(rp.parse_accept(['A,Z', ' B ,', 'A']), ['A', 'Z', 'B'])
        self.assertEqual(rp.parse_accept(['']), [])
        self.assertIsNone(rp.parse_accept(None))

    def test_a_warned_figure_stays_warned_and_two_patterns_on_one_figure_are_both_used(self):
        # W is slower in screening only: slower?, which a pattern does not accept - the pattern is unused, W still warned.
        rows, _, code, summary = rp.evaluate(self.results(warned=True), accept=['A', 'W'])
        self.assertEqual(self.verdicts(rows), {'A': 'accepted', 'B': 'ok', 'R': '(SLOWER)', 'W': 'slower?'})
        self.assertEqual(code, 0)
        self.assertIn('0 slower, 1 accepted (A +100%), unused --perf-accept W, 1 warned', summary)
        rows, _, code, summary = rp.evaluate(self.results(warned=True), accept=['W'])    # an unused pattern fails nothing
        self.assertEqual((self.verdicts(rows)['A'], code), ('SLOWER', 1))
        self.assertIn('1 slower (A +100%), 0 accepted, unused --perf-accept W, 1 warned', summary)
        # Both patterns that match A count as used.
        rows, _, code, summary = rp.evaluate(self.results(), accept=['A', 'S.T.A'])
        self.assertEqual((self.verdicts(rows)['A'], code), ('accepted', 0))
        self.assertIn('[--perf-accept A]', '\n'.join(rp.format_table(rows)))
        self.assertIn('0 slower, 1 accepted (A +100%), 0 warned', summary)
        self.assertNotIn('unused', summary)

    def test_the_disabled_prefix_is_optional_and_wildcards_match(self):
        for pattern in ('S.T.A', 'S.DISABLED_T.A', 'S.*.A', 'S.T.*', '*', 'A*', '?', 'S.[DT]*.A'):
            rows, _, code, _ = rp.evaluate(self.results(), accept=[pattern])
            self.assertEqual((self.verdicts(rows)['A'], code), ('accepted', 0), pattern)
        for pattern in ('S.Other.A', 'S.T.B', 's.t.a', 'T.A', 'S.DISABLED_T', 'DISABLED_T.A'):
            self.assertEqual(rp.evaluate(self.results(), accept=[pattern])[2], 1, pattern)
        self.assertTrue(rp.accept_matches('Suite.Case.Fig', 'Suite.Case', 'Fig'))
        self.assertFalse(rp.accept_matches('Suite.DISABLED_Case.Fig', 'Suite.Case', 'Fig'))    # the prefix the test lacks

    def test_accept_never_masks_a_tip_failure_or_a_run_not_judged(self):
        meta = {'A': line('A')}
        failed = self.results()
        failed['tests']['S.U'] = entry([pair(run(figures={'A': 1.0}), run('crashed', figures={'A': 1.0}, meta=meta))], meta)
        rows, _, code, summary = rp.evaluate(failed, accept=['*'])
        self.assertEqual(code, 1)
        self.assertIn('1 tip test(s) failed (S.U: crashed)', summary)
        # Not judged stays exit 2: the deadline (a SLOWER would have given 1, an accepted figure does not), a busy machine.
        self.assertEqual(rp.evaluate(self.results(incomplete='the deadline was reached'))[2], 1)
        rows, _, code, summary = rp.evaluate(self.results(incomplete='the deadline was reached'), accept=['A'])
        self.assertEqual(code, 2)
        self.assertIn('1 accepted (A +100%)', summary)
        self.assertIn('not judged: the deadline was reached', summary)
        busy = self.results()
        for p in busy['tests']['S.DISABLED_T']['pairs'][:3]:
            p['info']['busy'] = True
        self.assertEqual(rp.evaluate(busy, accept=['A'])[2], 2)

    def test_rejudge_keeps_the_recorded_patterns_unless_given_others(self):
        def rejudge(data, *arguments):
            with tempfile.TemporaryDirectory() as folder:
                path = Path(folder) / 'results.json'
                path.write_text(json.dumps(data), encoding='utf-8')
                out = io.StringIO()
                with contextlib.redirect_stdout(out):
                    code = rp.main(['--rejudge', str(path), *arguments])
            return code, out.getvalue().strip().splitlines()

        code, lines = rejudge(self.results(accept=['A']))
        self.assertEqual(code, 0)
        self.assertIn('1 accepted (A +100%)', lines[-1])
        self.assertIn('[perf] --perf-accept: A', lines)
        code, lines = rejudge(self.results(accept=['A']), '--perf-accept=')    # overridden with none
        self.assertEqual(code, 1)
        self.assertIn('[perf] --perf-accept: none (instead of the recorded A)', lines)
        self.assertNotIn('accepted', lines[-1])
        code, lines = rejudge(self.results(accept=['A']), '--perf-accept=Z', '--perf-accept=B')
        self.assertEqual(code, 1)
        self.assertIn('0 accepted, unused --perf-accept Z, unused --perf-accept B', lines[-1])
        code, lines = rejudge(self.results(), '--perf-accept=S.T.*')    # results from before the option
        self.assertEqual(code, 0)
        code, lines = rejudge(self.results())
        self.assertEqual(code, 1)
        self.assertFalse(any(line.startswith('[perf] --perf-accept') for line in lines))


class Schedule(unittest.TestCase):
    def test_heavy_light_and_abba(self):
        order = []
        meta = {'Heavy': line('Heavy', test='S.Heavy'), 'Light': line('Light', test='S.Light')}

        def run_pair(test, round_index, phase, first, ref_test=None):
            order.append((test, round_index, phase, first))
            seconds = 40.0 if test == 'S.Heavy' else 1.0
            name = 'Heavy' if test == 'S.Heavy' else 'Light'
            tip_value = 1.5 if test == 'S.Heavy' else 1.0
            figures = {} if test == 'S.Functional' else {name: 1.0}
            tip_figures = {} if test == 'S.Functional' else {name: tip_value}
            tip_meta = {} if test == 'S.Functional' else {name: dict(meta[name], value=tip_value)}
            return run(figures=figures, seconds=seconds), run(figures=tip_figures, meta=tip_meta, seconds=seconds), {'busy': False}

        def run_single(side, test):
            name = 'X' if side == 'tip' else 'Y'    # no shared figure name: not a rename
            return run(figures={name: 1.0}, meta={name: line(name)})

        scheduler = rp.Scheduler(['S.Heavy', 'S.Light', 'S.Functional', 'S.Gone'], ['S.Heavy', 'S.Light', 'S.Functional', 'S.New'],
                                 run_pair, run_single, random.Random(3), cost_hint={'S.Heavy': 40.0}, say=lambda *_: None)
        results = scheduler.run()
        heavy = [o for o in order if o[0] == 'S.Heavy']
        self.assertEqual([o[2] for o in heavy], ['screen', 'confirm', 'confirm', 'confirm', 'confirm'])
        self.assertEqual(results['tests']['S.Heavy']['class'], 'heavy')
        light = [o for o in order if o[0] == 'S.Light']
        self.assertEqual(len(light), 5)
        self.assertEqual(len([o for o in order if o[0] == 'S.Functional']), 1)
        self.assertEqual(results['tests']['S.Functional']['class'], 'none')
        # ABBA: the first side alternates per round for each test.
        firsts = [o[3] for o in light]
        self.assertEqual(firsts, ['ref', 'tip', 'ref', 'tip', 'ref'] if firsts[0] == 'ref' else ['tip', 'ref', 'tip', 'ref', 'tip'])
        self.assertEqual([o[3] for o in heavy], ['tip', 'ref', 'tip', 'ref', 'tip'] if heavy[0][3] == 'tip' else ['ref', 'tip', 'ref', 'tip', 'ref'])
        # Heavy tests run last in round 1.
        self.assertEqual(order[2][0], 'S.Heavy')
        self.assertEqual(results['tests']['S.New']['side'], 'new')
        self.assertEqual(results['tests']['S.Gone']['side'], 'gone')
        rows, _, code, _ = rp.evaluate(results)
        self.assertEqual([r['verdict'] for r in rows if r['name'] == 'Heavy'], ['SLOWER'])
        self.assertEqual(code, 1)
        # --rejudge: the stored results give the same verdicts again.
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / 'results.json'
            path.write_text(json.dumps(results), encoding='utf-8')
            again = rp.evaluate(json.loads(path.read_text(encoding='utf-8')))
        self.assertEqual([(r['test'], r['name'], r['verdict']) for r in rows], [(r['test'], r['name'], r['verdict']) for r in again[0]])

    def test_a_renamed_test_is_paired(self):
        calls, saved = [], []

        def run_pair(test, round_index, phase, first, ref_test=None):
            calls.append((test, ref_test))
            return run(figures={'A': 1.0, 'B': 1.0}), run(figures={'A': 2.0}, meta={'A': line('A')}), {}

        def run_single(side, test):
            return run(figures={'A': 1.0, 'B': 1.0} if side == 'ref' else {'A': 2.0}, meta={'A': line('A')})

        results = rp.Scheduler(['S.Old', 'S.Other'], ['S.New', 'S.Other'], run_pair, run_single, random.Random(1), say=lambda *_: None,
                               checkpoint=lambda r: saved.append(len(r['tests']))).run()
        self.assertEqual(results['tests']['S.New']['side'], 'both')
        self.assertEqual(results['tests']['S.New']['ref_test'], 'S.Old')
        self.assertNotIn('S.Old', results['tests'])
        self.assertIn(('S.New', 'S.Old'), calls)
        self.assertIn(('S.Other', 'S.Other'), calls)
        self.assertEqual(len(saved), len(calls))    # a checkpoint after every pair
        rows, _, code, summary = rp.evaluate(results)
        self.assertEqual([r['verdict'] for r in rows if r['test'] == 'S.New' and r['name'] == 'A'], ['SLOWER'])
        self.assertIn('1 renamed test(s) paired', summary)
        self.assertEqual(code, 1)
        self.assertEqual(rp.match_renamed_tests({'N1': {'A', 'B'}, 'N2': {'A'}}, {'O1': {'A', 'B', 'C'}, 'O2': {'Z'}}), {'N1': 'O1'})

    def test_a_failed_tip_test_stops(self):
        calls = []

        def run_pair(test, round_index, phase, first, ref_test=None):
            calls.append(test)
            return run(figures={'A': 1.0}), run('failed', figures={'A': 1.0}, meta={'A': line('A')}), {}

        results = rp.Scheduler(['S.T'], ['S.T'], run_pair, None, random.Random(1), say=lambda *_: None).run()
        self.assertEqual(calls, ['S.T'])
        self.assertEqual(rp.evaluate(results)[2], 1)

    def test_the_deadline_stops_the_plan(self):
        clock = iter(range(100))
        results = rp.Scheduler(['S.T'], ['S.T'], lambda *a: (run(figures={'A': 1.0}), run(figures={'A': 1.0}, meta={'A': line('A')}), {}),
                               None, random.Random(1), deadline=2, clock=lambda: next(clock), say=lambda *_: None).run()
        self.assertTrue(results['incomplete'])
        self.assertEqual(rp.evaluate(results)[2], 2)


class Parsing(unittest.TestCase):
    def test_figure_lines(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / 'f.jsonl'
            first = json.dumps(line('A'))
            second = json.dumps(dict(line('B', unit='MB/s', better='higher', spec=None, guard=None), value=15.8))
            path.write_text(first.replace('"name"', '"value": 0.0412, "name"') + '\n' + second + '\n' + first.replace('"name"', '"value": 9, "name"')
                            + '\n{"v":1,"test":"S.T","na', encoding='utf-8')
            figures, meta, problems = rp.read_figure_lines(path)
        self.assertEqual(figures, {'A': 0.0412, 'B': 15.8})
        self.assertIsNone(meta['B']['spec'])
        self.assertEqual(meta['B']['better'], 'higher')
        self.assertTrue(any(p.startswith('repeated: A') for p in problems))
        self.assertTrue(any('truncated' in p for p in problems))

    def test_legacy_reference_from_gtest_json(self):
        data = {'testsuites': [
            {'name': 'RegistryBenchmarkTest', 'testsuite': [{'name': 'TheStoreMeetsItsBudgetsAt10kAssets', 'status': 'RUN',
                                                             'result': 'COMPLETED', 'time': '1.2s', 'OneEditCommitMs': '0.0412',
                                                             'GuidLookupNs': '27.6000', 'Unknown': 'x'}]},
            {'name': 'DataTreeYamlTest', 'testsuite': [{'name': 'FiveThousandRowTableParsesAtTheBudgetRate', 'status': 'RUN',
                                                        'result': 'COMPLETED', 'Bytes': '738648', 'MegabytesPerSecond': '13.56',
                                                        'SerializeMilliseconds': '1.14', 'failures': [{'failure': 'x (regression guard)'}]}]}]}
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / 'g.json'
            path.write_text(json.dumps(data), encoding='utf-8')
            status, failures, properties = rp.read_gtest_json(path, 'RegistryBenchmarkTest.TheStoreMeetsItsBudgetsAt10kAssets')
            self.assertEqual(status, 'passed')
            figures = rp.legacy_figures('RegistryBenchmarkTest.TheStoreMeetsItsBudgetsAt10kAssets', properties,
                                        {'OneEditCommitMs', 'GuidLookupNs', 'PathLookupUs'})
            self.assertEqual(figures, {'OneEditCommitMs': 0.0412, 'GuidLookupNs': 27.6})
            test = 'DataTreeYamlTest.FiveThousandRowTableParsesAtTheBudgetRate'
            status, failures, properties = rp.read_gtest_json(path, test)
            self.assertEqual(status, 'failed')
            self.assertTrue(rp.guard_only_failure(failures))
            self.assertEqual(rp.legacy_figures(test, properties, {'ParseRateMBps5k', 'TreeSerializeMs5k'}),
                             {'ParseRateMBps5k': 13.56, 'TreeSerializeMs5k': 1.14})
            self.assertEqual(rp.read_gtest_json(path, 'Missing.Test')[0], None)

    def test_listing(self):
        text = 'Suite.\n  First\n  DISABLED_Second  # GetParam() = x\nOther.\n  Third\n'
        self.assertEqual(rp.parse_test_listing(text), ['Suite.First', 'Suite.DISABLED_Second', 'Other.Third'])


class TemporaryRepository:
    """A unittest.TestCase's temporary git repository (self.repo in self.root), independent of the machine's git
    configuration."""

    def setUp(self):
        self.folder = tempfile.TemporaryDirectory()
        self.root = Path(self.folder.name)
        empty = self.root / 'empty.gitconfig'
        empty.write_text('', encoding='utf-8')
        self.saved = {k: os.environ.get(k) for k in ('GIT_CONFIG_GLOBAL', 'GIT_CONFIG_NOSYSTEM', 'GIT_DIR', 'GIT_WORK_TREE')}
        os.environ['GIT_CONFIG_GLOBAL'] = str(empty)
        os.environ['GIT_CONFIG_NOSYSTEM'] = '1'
        os.environ.pop('GIT_DIR', None)
        os.environ.pop('GIT_WORK_TREE', None)
        self.repo = self.root / 'repo'
        self.repo.mkdir()
        self.git('init', '-q', '-b', 'main')

    def tearDown(self):
        for key, value in self.saved.items():
            if value is None:
                os.environ.pop(key, None)
            else:
                os.environ[key] = value
        self.folder.cleanup()

    def git(self, *arguments):
        result = subprocess.run(['git', '-c', 'user.name=t', '-c', 'user.email=t@t', '-c', 'core.hooksPath=', '-c', 'commit.gpgsign=false',
                                 '-c', 'core.autocrlf=false', '-C', str(self.repo), *arguments], capture_output=True)
        self.assertEqual(result.returncode, 0, result.stderr.decode('utf-8', errors='replace'))
        return result.stdout.decode('utf-8').strip()

    def commit(self, name):
        (self.repo / name).write_text(name, encoding='utf-8')
        self.git('add', name)
        self.git('commit', '-q', '-m', name)
        return self.git('rev-parse', 'HEAD')


class Reference(TemporaryRepository, unittest.TestCase):
    """The reference choice in a temporary repository."""

    def test_choices(self):
        a = self.commit('a')
        with self.assertRaises(rp.NotJudged):
            rp.choose_reference(self.repo, dirty=False)    # a root commit has no parent
        b = self.commit('b')
        self.git('checkout', '-q', '-b', 'feature')
        self.commit('c')
        self.git('checkout', '-q', 'main')
        self.git('merge', '-q', '--no-ff', '-m', 'merge', 'feature')
        m = self.git('rev-parse', 'HEAD')
        self.assertEqual(rp.choose_reference(self.repo, dirty=False), (b, f'first parent of main {m[:7]}'))
        self.assertEqual(rp.choose_reference(self.repo, dirty=True)[0], m)    # uncommitted changes on main: HEAD
        self.assertEqual(rp.choose_reference(self.repo, perf_ref=a, dirty=False), (a, '--perf-ref'))
        with self.assertRaises(rp.NotJudged):
            rp.choose_reference(self.repo, perf_ref='no-such-commit', dirty=False)
        with self.assertRaises(rp.NotJudged):
            rp.choose_reference(self.repo, main='no-such-branch', dirty=False)
        self.git('checkout', '-q', '-b', 'fresh')    # a branch at main's tip, no commit of its own
        self.assertEqual(rp.choose_reference(self.repo, dirty=False)[0], b)
        (self.repo / 'b').write_text('changed', encoding='utf-8')
        self.assertEqual(rp.choose_reference(self.repo)[0], m)    # dirty, detected
        self.git('checkout', '-q', '--', 'b')
        self.commit('d')
        self.assertEqual(rp.choose_reference(self.repo, dirty=False), (m, 'merge-base with main'))
        self.assertEqual(rp.choose_reference(self.repo, dirty=True)[0], m)    # a branch with commits keeps its merge-base
        self.git('checkout', '-q', '--detach', b)    # detached on main's first-parent line
        self.assertEqual(rp.choose_reference(self.repo, dirty=False)[0], a)

    def test_only_changes_a_build_sees_make_the_tree_dirty(self):
        self.commit('a')
        b = self.commit('b')
        m_parent = b
        self.commit('c')
        self.assertFalse(rp.is_dirty(self.repo))
        (self.repo / 'notes.txt').write_text('a stray note', encoding='utf-8')
        self.assertFalse(rp.is_dirty(self.repo))
        self.assertEqual(rp.choose_reference(self.repo)[0], m_parent)    # still judges the last commit
        (self.repo / 'Fresh.cpp').write_text('int x;', encoding='utf-8')    # Premake's globs would build it
        self.assertTrue(rp.is_dirty(self.repo))
        (self.repo / 'Fresh.cpp').unlink()
        (self.repo / 'b').write_text('changed', encoding='utf-8')
        self.assertTrue(rp.is_dirty(self.repo))

    def test_the_stale_tip_warning_goes_by_core_tests_inputs_times(self):
        # Built after its sources were written, then committed (and a commit touching no source): the executable holds
        # the tip, though it is older than the newest commit - no warning.
        old = time.time() - 3600.0
        inputs = ('Core/Source/a.cpp', 'Core-Test/b.h', 'ThirdParty/lib/c.c', 'AssetTool/Source/TypeCommandlets.h',
                  'AssetTool/Source/CommandletContext.cpp')
        others = ('Premake/tools.lua', 'premake5.lua', 'Editor/Source/e.cpp', 'AssetTool/Source/Commandlets.cpp', 'Launcher/l.cpp',
                  'Templates/Blank/Source/g.cpp', 'Core/Config/Engine.ini', 'ThirdParty/premake/p.lua')
        for name in inputs + others:
            path = self.repo / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(name, encoding='utf-8')
            os.utime(path, (old, old))
        exe = self.root / 'Core-Test.exe'
        exe.write_bytes(b'x')
        os.utime(exe, (old + 60.0, old + 60.0))
        self.git('add', '.')
        self.git('commit', '-q', '-m', 'sources')
        self.commit('notes.txt')
        self.assertIsNone(rp.stale_tip_warning(exe, self.repo))
        # Anything Core-Test.exe is not built from, written after the build (Premake's scripts, the Editor, AssetTool's
        # verbs, ...): MSBuild relinks nothing, no warning.
        for name in others:
            (self.repo / name).write_text('changed', encoding='utf-8')
            self.assertIsNone(rp.stale_tip_warning(exe, self.repo), name)
            os.utime(self.repo / name, (old, old))
        # One of its inputs written after the build (a checkout, an edit): warned, by name.
        for name in inputs:
            (self.repo / name).write_text('changed', encoding='utf-8')
            self.assertIn(f'older than {name}:', rp.stale_tip_warning(exe, self.repo) or '', name)
            os.utime(self.repo / name, (old, old))
        fresh = self.repo / 'Core' / 'Source' / 'Fresh.cpp'
        fresh.write_text('int x;', encoding='utf-8')    # untracked, Premake's globs build it
        self.assertIn('Fresh.cpp', rp.stale_tip_warning(exe, self.repo) or '')
        fresh.unlink()
        # A tracked input deleted after the build counts at its directory's time; deleted before the build, it does not.
        (self.repo / 'Core-Test' / 'b.h').unlink()
        self.assertIn('older than the deletion of Core-Test/b.h:', rp.stale_tip_warning(exe, self.repo) or '')
        os.utime(self.repo / 'Core-Test', (old, old))
        self.assertIsNone(rp.stale_tip_warning(exe, self.repo))
        self.assertIsNone(rp.stale_tip_warning(self.root / 'missing.exe', self.repo))

    def test_the_reference_tree_repairs_itself(self):
        a = self.commit('a')
        b = self.commit('b')
        tree = self.root / 'PerfRef' / 'Tree'
        said = []
        rp.checkout_reference_tree(tree, a, self.repo, said.append)
        self.assertEqual(rp.git(tree, 'rev-parse', 'HEAD'), a)
        # Left dirty at the right commit: cleaned without a manual fix.
        (tree / 'a').write_text('modified', encoding='utf-8')
        (tree / 'stray.txt').write_text('left over', encoding='utf-8')
        rp.checkout_reference_tree(tree, a, self.repo, said.append)
        self.assertEqual(rp.git(tree, 'status', '--porcelain'), '')
        self.assertFalse((tree / 'stray.txt').exists())
        # Moved to another commit.
        rp.checkout_reference_tree(tree, b, self.repo, said.append)
        self.assertEqual(rp.git(tree, 'rev-parse', 'HEAD'), b)
        # A tree without its .git (a partial delete): removed and added again.
        (tree / '.git').unlink()
        rp.checkout_reference_tree(tree, a, self.repo, said.append)
        self.assertEqual(rp.git(tree, 'rev-parse', 'HEAD'), a)
        # The directory gone while still registered: added again (worktree add --force, no global prune).
        rp.remove_tree(tree)
        rp.checkout_reference_tree(tree, b, self.repo, said.append)
        self.assertEqual(rp.git(tree, 'rev-parse', 'HEAD'), b)


class DriverRun(TemporaryRepository, unittest.TestCase):
    """main from its command line to results.json and its exit code in a temporary engine tree (FRT.bat, a stand-in
    Core-Test.exe given as tip and reference), the test processes and the schedule stubbed: no Core-Test runs, and its
    locks are the temporary tree's."""

    def setUp(self):
        super().setUp()
        (self.repo / 'FRT.bat').write_text('rem a stand-in\n', encoding='utf-8')
        (self.repo / 'Local').mkdir()
        (self.repo / 'Local' / 'GenerationOptions.ini').write_text('[Options]\nmsvc=14.38\n', encoding='utf-8')    # no vswhere
        (self.repo / '.gitignore').write_text('Local/\nBinaries/\n', encoding='utf-8')
        self.exe = self.repo / 'Binaries' / 'Win64' / 'Core-Test.exe'
        self.exe.parent.mkdir(parents=True)
        self.exe.write_bytes(b'x')
        self.git('add', '.')
        self.git('commit', '-q', '-m', 'tree')
        self.lock = self.repo / 'Local' / 'GpuRun.lock'
        self.out = self.root / 'out'

    def drive(self, *arguments):
        tests = slower_results()['tests']

        class Machine:
            def __init__(self, *_, **__):
                self.discarded, self.busy_seconds = 0, 0.0

            def list_tests(self, side, gtest_filter):
                return sorted(tests)

        class Scheduler:
            def __init__(self, *_, **__):
                pass

            def run(self):
                return {'version': 1, 'tests': copy.deepcopy(tests), 'incomplete': None}

        out = io.StringIO()
        with mock.patch.object(rp, 'Machine', Machine), mock.patch.object(rp, 'Scheduler', Scheduler), contextlib.redirect_stdout(out):
            code = rp.main(['--tip-exe', str(self.exe), '--ref-exe', str(self.exe), '--no-build-tip', '--lock-held', '--cpus=all',
                            '--filter=S.*', f'--out={self.out}', *arguments])
        recorded = json.loads((self.out / 'results.json').read_text(encoding='utf-8'))
        return code, out.getvalue().strip().splitlines(), recorded

    def test_perf_accept_reaches_the_verdict_and_results_json(self):
        code, lines, recorded = self.drive('--perf-accept=A')
        self.assertEqual(code, 0, '\n'.join(lines))
        self.assertEqual(recorded['accept'], ['A'])
        self.assertIn('1 accepted (A +100%)', lines[-1])
        self.assertIn('accepted [--perf-accept A]', (self.out / 'results.txt').read_text(encoding='utf-8'))
        code, lines, recorded = self.drive('--perf-accept=A,Z', '--perf-accept=B')
        self.assertEqual(code, 0, '\n'.join(lines))
        self.assertEqual(recorded['accept'], ['A', 'Z', 'B'])
        self.assertIn('1 accepted (A +100%), unused --perf-accept Z, unused --perf-accept B', lines[-1])
        code, lines, recorded = self.drive()
        self.assertEqual(code, 1, '\n'.join(lines))
        self.assertEqual(recorded['accept'], [])
        self.assertIn('1 slower (A +100%)', lines[-1])
        # --rejudge reads them back from results.json.
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(rp.main(['--rejudge', str(self.out / 'results.json'), '--perf-accept=S.T.A']), 0)

    def test_lock_held_takes_gpurun_lock_unless_the_caller_holds_it(self):
        # No lock: taken for the run, released at its end.
        code, lines, _ = self.drive('--perf-accept=A')
        self.assertEqual(code, 0, '\n'.join(lines))
        self.assertTrue(any('does not exist: taking it' in line for line in lines), lines)
        self.assertFalse(self.lock.exists())
        # The caller's: left alone.
        self.lock.write_text('nvrhi-port session; W4 tooling; 2026-11-09T13:06:03\n', encoding='utf-8')
        code, lines, _ = self.drive('--perf-accept=A')
        self.assertEqual(code, 0, '\n'.join(lines))
        self.assertTrue(any('held by the caller (nvrhi-port session' in line for line in lines), lines)
        self.assertEqual(self.lock.read_text(encoding='utf-8'), 'nvrhi-port session; W4 tooling; 2026-11-09T13:06:03\n')
        # Another driver's, which died holding it, from a worktree whose path runs past a display line's 200 characters:
        # not the caller's - cleared, taken, released.
        finished = subprocess.Popen([sys.executable, '-c', 'pass'])
        finished.wait()
        self.lock.write_text(json.dumps({'pid': finished.pid, 'since': '2026-11-09T12:00:00',
                                         'what': 'RelativePerf.py timing run from P:/' + 'w' * 250}) + '\n', encoding='utf-8')
        code, lines, _ = self.drive('--perf-accept=A')
        self.assertEqual(code, 0, '\n'.join(lines))
        self.assertTrue(any('is another driver\'s' in line for line in lines), lines)
        self.assertTrue(any(f'PID {finished.pid} is gone' in line for line in lines), lines)
        self.assertFalse(self.lock.exists())


class MachineAndLocks(unittest.TestCase):
    def test_a_busy_pair_is_not_run_again_past_the_deadline(self):
        class Stub(rp.Machine):
            calls = 0

            def wait_quiet(self):
                return {'busy': 0.9, 'peak': 1.0, 'waited': 0.0, 'quiet': False, 'foreign': ['cl.exe']}

            def run(self, side, test, names_hint=None):
                Stub.calls += 1
                self.deadline = time.monotonic() - 1.0    # the deadline passes during the first pair
                return run(figures={'A': 1.0})

        machine = Stub({}, tempfile.gettempdir(), {}, None, say=lambda *_: None, deadline=time.monotonic() + 1000.0)
        ref_run, tip_run, info = machine.run_pair('S.T', 0, 'screen', 'ref')
        self.assertEqual(Stub.calls, 2)
        self.assertTrue(info['busy'])
        with self.assertRaises(rp.DeadlineReached):
            machine.run_pair('S.T', 1, 'screen', 'ref')

    def test_the_quiet_check_and_the_check_after_a_pair_leave_out_the_drivers_own_tree(self):
        # The live process table, as under FRT.bat verify --nightly: this process (the driver) below FRT.bat's premake5.
        # Made-up PIDs, none of them this process's or its real parent's.
        me = os.getpid()
        fake = (pid for pid in range(4000000, 4100000, 4) if pid not in (me, os.getppid()))
        shell, premake, other, cl, stale = (next(fake) for _ in range(5))
        own = [(4, 0, 'System'), (shell, 4, 'cmd.exe'), (premake, shell, 'premake5.exe'), (me, premake, 'python.exe')]
        others = [(other, 4, 'premake5.exe'), (cl, other, 'cl.exe')]
        created = {shell: 100, premake: 200, me: 300, other: 400, cl: 450, stale: 50}
        table = list(own)
        appear = []    # what starts during the next pair

        class Stub(rp.Machine):
            def run(self, side, test, names_hint=None):
                table.extend(appear)
                return run(figures={'A': 1.0})

        machine = Stub({}, tempfile.gettempdir(), {}, None, say=lambda *_: None, busy_budget=0.0)
        with mock.patch.object(rp, 'process_list', lambda: list(table)), mock.patch.object(rp, 'process_created', created.get), \
                mock.patch.object(rp, 'busy_share', lambda mask, seconds=rp.QUIET_SAMPLE: (0.01, 0.02)):
            before = machine.wait_quiet()
            self.assertEqual((before['quiet'], before['foreign']), (True, []))
            _, _, info = machine.run_pair('S.T', 0, 'screen', 'ref')
            self.assertEqual((info['busy'], info['after_foreign'], info['before']['foreign']), (False, [], []))
            # Another session's build starts during a pair: busy after it, and before the next one.
            appear.extend(others)
            _, _, info = machine.run_pair('S.T', 1, 'screen', 'ref')
            self.assertEqual((info['busy'], info['before']['foreign'], info['after_foreign']), (True, [], ['cl.exe', 'premake5.exe']))
            before = machine.wait_quiet()
            self.assertEqual((before['quiet'], before['foreign']), (False, ['cl.exe', 'premake5.exe']))
            # A "child" of this process created before it: an earlier process with its PID was the parent - foreign, by
            # the live creation times.
            table[:] = own + [(stale, me, 'cl.exe')]
            before = machine.wait_quiet()
            self.assertEqual((before['quiet'], before['foreign']), (False, ['cl.exe']))

    def test_the_lock_protocol(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / 'GpuRun.lock'
            lock = rp.Lock(path, 'test', say=lambda *_: None, refresh=0.05)
            lock.acquire(1.0)
            os.utime(path, (1000000000, 1000000000))
            time.sleep(0.4)
            self.assertGreater(path.stat().st_mtime, 1000000000 + 3600)    # refreshed while held
            self.assertTrue(lock.owns())
            lock.release()
            self.assertFalse(path.exists())
            # Held by a live process (this one, as another holder): gives up past its wait with NotJudged.
            path.write_text(json.dumps({'pid': os.getpid(), 'what': 'someone'}) + '\n', encoding='utf-8')
            with self.assertRaises(rp.NotJudged):
                rp.Lock(path, 'test', say=lambda *_: None).acquire(0.0)
            # A holder whose process is gone: removed, then taken.
            finished = subprocess.Popen([sys.executable, '-c', 'pass'])
            finished.wait()
            path.write_text(json.dumps({'pid': finished.pid, 'what': 'gone'}) + '\n', encoding='utf-8')
            lock = rp.Lock(path, 'test', say=lambda *_: None)
            lock.acquire(0.0)
            self.assertTrue(lock.owns())
            # Someone else's line by release time (the lock was taken over): left alone.
            path.write_text('nvrhi-port session; a capture; 2026-11-09T12:00:00\n', encoding='utf-8')
            lock.release()
            self.assertTrue(path.exists())
            self.assertEqual(rp.lock_holder(path), 'nvrhi-port session; a capture; 2026-11-09T12:00:00')
            path.unlink()
            self.assertIsNone(rp.lock_holder(path))

    def test_the_binary_cache(self):
        with tempfile.TemporaryDirectory() as folder:
            bins = Path(folder)
            now = time.time()
            for index in range(6):
                entry = bins / f'{index:040d}-key'
                entry.mkdir()
                (entry / 'manifest.json').write_text('{}', encoding='utf-8')
                os.utime(entry / 'manifest.json', (now - 100 * index, now - 100 * index))
            for name, age in (('partial-old', 7200), ('partial-new', 60)):
                (bins / name).mkdir()
                os.utime(bins / name, (now - age, now - age))
            rp.prune_bin_cache(bins, keep=4, now=now)
            self.assertEqual(sorted(p.name for p in bins.iterdir()),
                             sorted([f'{i:040d}-key' for i in range(4)] + ['partial-new']))
        options = {'msvc': '14.38'}
        self.assertNotEqual(rp.build_key(options, '14.38'), rp.build_key({'msvc': '14.38', 'precision': 'double'}, '14.38'))
        self.assertNotEqual(rp.build_key({}, '14.44.35207'), rp.build_key({}, '14.38.33130'))
        self.assertEqual(rp.build_key({}, '14.44.35207'), rp.build_key({}, '14.44.35207'))
        self.assertEqual(rp.vc_tools_version(options), '14.38')

    def test_the_driver_never_exits_1_on_its_own_trouble(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = rp.main(['--rejudge', str(Path(tempfile.gettempdir()) / 'no-such-results-file.json')])
        self.assertEqual(code, 2)
        self.assertTrue(out.getvalue().strip().splitlines()[-1].startswith('not judged: FileNotFoundError'))


class ProcessTree(unittest.TestCase):
    """The quiet check's foreign processes, from an injected process table [(pid, parent pid, name)] and creation
    times: the driver's own tree (FRT.bat's premake5.exe above it under FRT.bat verify --nightly, the Core-Test
    processes below it) is never foreign."""

    # explorer > cmd (FRT.bat) > premake5 > cmd > python (Verify.py) > python (the driver, 50); another session's
    # FRT.bat build beside it; the System processes.
    TABLE = [(0, 0, '[System Process]'), (4, 0, 'System'), (1, 4, 'explorer.exe'), (10, 1, 'cmd.exe'), (20, 10, 'premake5.exe'),
             (30, 20, 'cmd.exe'), (40, 30, 'python.exe'), (50, 40, 'python.exe'), (60, 1, 'premake5.exe'), (61, 60, 'cl.exe')]

    def test_an_ancestor_premake5_is_not_foreign_and_an_unrelated_one_is(self):
        self.assertEqual(rp.ancestors(self.TABLE, 50, None), [40, 30, 20, 10, 1, 4, 0])
        self.assertEqual(rp.foreign_processes(50, self.TABLE, None), ['cl.exe', 'premake5.exe'])
        alone = [row for row in self.TABLE if row[0] not in (60, 61)]
        self.assertEqual(rp.foreign_processes(50, alone, None), [])
        # Seen from the other session's premake5, the driver's ancestors are the foreign ones.
        self.assertEqual(rp.foreign_processes(61, self.TABLE, None), ['premake5.exe'])

    def test_the_processes_the_driver_starts_are_its_own(self):
        table = self.TABLE + [(70, 50, 'Core-Test.exe'), (71, 70, 'link.exe'), (72, 40, 'Core-Test-Development-Default.exe')]
        self.assertEqual(rp.own_process_tree(table, 50, None), {0, 1, 4, 10, 20, 30, 40, 50, 70, 71})
        # 72 is Verify.py's other child, not the driver's: an ancestor's other descendants stay foreign.
        self.assertEqual(rp.foreign_processes(50, table, None), ['Core-Test-Development-Default.exe', 'cl.exe', 'premake5.exe'])

    def test_a_reused_pid_is_not_an_ancestor_or_a_child(self):
        # The driver's parent is gone and its PID now belongs to another session's premake5, created after the driver.
        table = [(1, 0, 'explorer.exe'), (40, 1, 'premake5.exe'), (50, 40, 'python.exe')]
        self.assertEqual(rp.foreign_processes(50, table, {1: 10, 40: 900, 50: 500}.get), ['premake5.exe'])
        self.assertEqual(rp.foreign_processes(50, table, {1: 10, 40: 400, 50: 500}.get), [])
        self.assertEqual(rp.ancestors(table, 50, {1: 10, 40: 400, 50: 500}.get), [40, 1])    # 0 is not in the table: gone
        # An unknown time is trusted; the youngest known time below still bounds the processes above it.
        self.assertEqual(rp.foreign_processes(50, table, {1: 10, 50: 500}.get), [])
        deeper = [(1, 0, 'explorer.exe'), (30, 1, 'premake5.exe'), (40, 30, 'cmd.exe'), (50, 40, 'python.exe')]
        self.assertEqual(rp.ancestors(deeper, 50, {1: 10, 30: 700, 50: 500}.get), [40])
        self.assertEqual(rp.foreign_processes(50, deeper, {1: 10, 30: 700, 50: 500}.get), ['premake5.exe'])
        # A "child" older than the driver had an earlier process with the driver's PID as its parent.
        children = table + [(55, 50, 'cl.exe'), (56, 50, 'Core-Test.exe')]
        self.assertEqual(rp.foreign_processes(50, children, {1: 10, 40: 400, 50: 500, 55: 100, 56: 600}.get), ['cl.exe'])

    def test_each_ancestor_bounds_the_one_above_it_and_each_child_its_own_children(self):
        # 30 took a dead parent's PID: created after its recorded child 40, though before the driver - not an ancestor.
        table = [(1, 0, 'explorer.exe'), (30, 1, 'premake5.exe'), (40, 30, 'cmd.exe'), (50, 40, 'python.exe')]
        times = {1: 10, 30: 300, 40: 200, 50: 500}.get
        self.assertEqual(rp.ancestors(table, 50, times), [40])
        self.assertEqual(rp.foreign_processes(50, table, times), ['premake5.exe'])
        # 71 is older than its recorded parent 70, a Core-Test the driver started, though younger than the driver: its
        # parent was an earlier process with 70's PID, and it is not the driver's.
        table = [(1, 0, 'explorer.exe'), (50, 1, 'python.exe'), (70, 50, 'Core-Test.exe'), (71, 70, 'cl.exe')]
        times = {1: 10, 50: 500, 70: 900, 71: 700}.get
        self.assertEqual(rp.own_process_tree(table, 50, times), {1, 50, 70})
        self.assertEqual(rp.foreign_processes(50, table, times), ['cl.exe'])

    def test_a_cycle_in_the_parent_pids_ends(self):
        cycle = [(50, 40, 'python.exe'), (40, 30, 'premake5.exe'), (30, 50, 'cmd.exe'), (99, 99, 'premake5.exe')]
        self.assertEqual(rp.ancestors(cycle, 50, None), [40, 30])
        self.assertEqual(rp.own_process_tree(cycle, 50, None), {30, 40, 50})
        self.assertEqual(rp.foreign_processes(50, cycle, None), ['premake5.exe'])
        self.assertEqual(rp.own_process_tree(cycle, 99, None), {99})
        self.assertEqual(rp.ancestors([(50, 50, 'python.exe')], 50, None), [])

    def test_the_lock_held_check_tells_another_driver_from_the_caller(self):
        own = {50, 40, 20}
        driver = json.dumps({'pid': 77, 'since': '2026-11-09T12:00:00', 'what': 'RelativePerf.py timing run from P:/x'})
        self.assertTrue(rp.another_drivers_lock(driver, own))
        self.assertFalse(rp.another_drivers_lock(driver.replace('77', '40'), own))    # an ancestor took it: the caller
        self.assertFalse(rp.another_drivers_lock('asset-manager session (nightly e2e) pid 275564 2026-11-09T11:32:45', own))
        self.assertFalse(rp.another_drivers_lock('nvrhi-port session; W4 tooling; 2026-11-09T13:06:03', own))
        self.assertFalse(rp.another_drivers_lock(json.dumps({'pid': 77, 'what': 'someone else'}), own))
        self.assertFalse(rp.another_drivers_lock(None, own))

    def test_the_lock_held_decision_reads_the_lock_once_and_whole(self):
        own = {50, 40, 20}
        said = []
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / 'GpuRun.lock'
            self.assertFalse(rp.lock_held_by_caller(path, own, said.append, wait=0.0))
            self.assertIn('does not exist: taking it', said[-1])
            # Another driver's, from a worktree whose path runs past the 200 characters a display line is cut at.
            line = json.dumps({'pid': 77, 'since': '2026-11-09T12:00:00', 'what': 'RelativePerf.py timing run from P:/' + 'w' * 250})
            path.write_text(line + '\n', encoding='utf-8')
            self.assertFalse(rp.lock_held_by_caller(path, own, said.append, wait=0.0))
            self.assertIn('is another driver\'s', said[-1])
            self.assertIn(line[:200], said[-1])
            self.assertNotIn(line, said[-1])
            path.write_text(line.replace('"pid": 77', '"pid": 40') + '\n', encoding='utf-8')    # an ancestor's: the caller
            self.assertTrue(rp.lock_held_by_caller(path, own, said.append, wait=0.0))
            self.assertIn('held by the caller', said[-1])
            path.write_text('nvrhi-port session; W4 tooling; 2026-11-09T13:06:03\n', encoding='utf-8')
            self.assertTrue(rp.lock_held_by_caller(path, own, said.append, wait=0.0))
            # Just created, its line written a moment later: read again until it is there.
            path.write_text('', encoding='utf-8')
            writer = threading.Timer(0.3, lambda: path.write_text(line + '\n', encoding='utf-8'))
            writer.start()
            try:
                self.assertFalse(rp.lock_held_by_caller(path, own, said.append, wait=10.0))
            finally:
                writer.join()
            path.write_text('', encoding='utf-8')
            self.assertEqual(rp.lock_holder(path), '(empty)')
            self.assertEqual(rp.lock_holder(Path(folder)), '(unreadable)')    # a directory: cannot be read

    @unittest.skipUnless(sys.platform == 'win32', 'Toolhelp and GetProcessTimes')
    def test_this_process_tree_live(self):
        table = rp.process_list()
        self.assertTrue(table)
        self.assertIsNotNone(rp.process_created(os.getpid()))
        own = rp.own_process_tree(table, os.getpid())
        self.assertIn(os.getppid(), own)    # the parent was created before this process
        child = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(30)'], creationflags=rp._no_window())
        try:
            self.assertIn(child.pid, rp.own_process_tree(rp.process_list(), os.getpid()))
        finally:
            child.kill()
            child.wait()


class VerifyForwarding(unittest.TestCase):
    """Verify.py --nightly's command line for the driver (Gate.relative_perf_command): its own options reach it."""

    def test_every_perf_option_reaches_the_driver(self):
        verify = rp.load_verify()
        options = verify.parse_options(['--nightly', '--perf-ref=origin/main', '--perf-cpus=0-15', '--perf-accept=A,B',
                                        '--perf-accept=C'])
        command = verify.Gate(options).relative_perf_command(Path('X') / 'Core-Test.exe', Path('X') / 'out')
        self.assertEqual(command[1:3], ['-I', str(verify.RELATIVE_PERF)])
        for argument in ('--no-build-tip', '--lock-held', f'--tip-exe={Path("X") / "Core-Test.exe"}', f'--out={Path("X") / "out"}',
                         '--perf-ref=origin/main', '--cpus=0-15', '--perf-accept=A,B', '--perf-accept=C'):
            self.assertIn(argument, command)
        given = [argument.partition('=')[2] for argument in command if argument.startswith('--perf-accept=')]
        self.assertEqual(rp.parse_accept(given), ['A', 'B', 'C'])
        bare = verify.Gate(verify.parse_options(['--nightly'])).relative_perf_command(Path('Core-Test.exe'), Path('out'))
        self.assertFalse([argument for argument in bare if argument.startswith(('--perf', '--cpus'))])


class CpuSets(unittest.TestCase):
    def test_parsing(self):
        machine = (1 << 32) - 1
        self.assertEqual(rp.parse_cpus('all', machine)[0], None)
        self.assertEqual(rp.parse_cpus('0xFFFF', machine)[0], 0xFFFF)
        self.assertEqual(rp.parse_cpus('0-15', machine)[0], 0xFFFF)
        self.assertEqual(rp.parse_cpus('0-3,8-11', machine)[0], 0x0F0F)
        for bad in ('0-40', '0x1FFFFFFFF', 'fast', '0x0'):
            with self.assertRaises(rp.NotJudged, msg=bad):
                rp.parse_cpus(bad, machine)

    def test_auto(self):
        machine = (1 << 32) - 1
        cores_x3d = [(0b11 << (2 * i), 0) for i in range(16)]
        caches_x3d = [(0xFFFF, 96 << 20), (0xFFFF0000, 32 << 20)]
        self.assertEqual(rp.choose_auto(cores_x3d, caches_x3d, machine)[0], 0xFFFF)
        self.assertEqual(rp.choose_auto(cores_x3d, [(0xFFFF0000, 32 << 20), (0xFFFF, 32 << 20)], machine)[0], 0xFFFF)
        hybrid_machine = (1 << 24) - 1
        hybrid = [(0b11 << (2 * i), 1) for i in range(8)] + [(1 << (16 + i), 0) for i in range(8)]
        self.assertEqual(rp.choose_auto(hybrid, [(hybrid_machine, 30 << 20)], hybrid_machine)[0], 0xFFFF)
        uniform = [(0b11 << (2 * i), 0) for i in range(8)]
        self.assertEqual(rp.choose_auto(uniform, [((1 << 16) - 1, 32 << 20)], (1 << 16) - 1)[0], None)
        self.assertEqual(rp.choose_auto([], [], machine)[0], None)


class Options(unittest.TestCase):
    def test_generation_options_copied(self):
        with tempfile.TemporaryDirectory() as folder:
            tip, ref = Path(folder) / 'tip', Path(folder) / 'ref'
            (tip / 'Local').mkdir(parents=True)
            (tip / 'Local' / 'GenerationOptions.ini').write_text(
                '[Options]\nthirdparty=prebuilt\nmsvc=14.38\nfatal-warnings=on\nnopch=on\nprecision=double\nnvrhi=on\n', encoding='utf-8')
            options = rp.read_generation_options(tip)
            self.assertEqual(options, {'msvc': '14.38', 'nopch': 'on', 'precision': 'double'})
            rp.write_generation_options(ref, options)
            text = (ref / 'Local' / 'GenerationOptions.ini').read_text(encoding='utf-8')
            self.assertIn('thirdparty=source', text)
            self.assertIn('fatal-warnings=off', text)
            self.assertIn('msvc=14.38', text)

    def test_release_binaries(self):
        with tempfile.TemporaryDirectory() as folder:
            binaries = Path(folder)
            for name in ('Core-Test.exe', 'Core-TestModule.dll', 'dxil.dll', 'Core-Test-Debug-Default.exe', 'Core-Debug-Default.dll',
                         'Core-TestModule-Development-Default.dll', 'Core-Test.pdb', 'Core.lib'):
                (binaries / name).write_bytes(b'x')
            (binaries / 'D3D12').mkdir()
            (binaries / 'D3D12' / 'D3D12Core.dll').write_bytes(b'x')
            names = sorted(p.relative_to(binaries).as_posix() for p in rp.release_binaries(binaries))
        self.assertEqual(names, ['Core-Test.exe', 'Core-TestModule.dll', 'D3D12/D3D12Core.dll', 'dxil.dll'])


if __name__ == '__main__':
    result = unittest.main(exit=False, verbosity=1).result
    count = result.testsRun
    if result.wasSuccessful():
        print(f'relative perf driver: {count} tests passed')
        sys.exit(0)
    sys.exit(1)
