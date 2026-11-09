"""The nightly's relative benchmark check: the tree under test against a reference build of main, same machine.

Absolute budgets are not a fair gate: every machine times differently, and even the reference PC's two CCDs differ by
up to 1.7x on memory-bound benchmarks. So FRT.bat verify --nightly judges the asset system's benchmarks
(Verify.NIGHTLY_REGISTRY_FILTER) by comparison: the same tests run on the tree under test (the "tip") and on a
reference build of main, on this machine, interleaved (ref, tip, tip, ref, ...), each run a Core-Test process of its own,
both pinned to the same CPU set, over several rounds; a figure fails only when the tip is slower than the reference
beyond a noise-aware threshold, and extra rounds confirm it. Design 5.11's figures stay design targets: every run
prints met / MISSED, the table below reports them for both sides, and they fail nothing (FRT_PERF_STRICT=1 judges them
by hand: one Release test alone, pinned with start /affinity 0xFFFF). Core-Test's loose guards, about twice what a test
takes alone, keep judging every Development Core-Test step of every verify (Debug prints only). Design notes:
Local/Design/Verify/Relative-Perf-Checks.md (not tracked).

    python -I Tools/Verify/RelativePerf.py [--perf-ref=<commit>] [--main=<ref>] [--cpus=auto|all|<mask>|<list>]
                                           [--filter=<gtest filter>] [--tip-exe=<exe>] [--ref-exe=<exe>]
                                           [--no-build-tip] [--lock-held] [--out=<dir>] [--aa] [--plan]
                                           [--perf-accept=<pattern>[,<pattern>...]]...
    python -I Tools/Verify/RelativePerf.py --rejudge=<results.json> [--perf-accept=<pattern>[,<pattern>...]]...

  --perf-ref=<c>  the reference commit (default: on a branch, its merge-base with --main; on main, or a branch with
                  no commit of its own, the first parent HEAD^1 - main before its last merge - or HEAD itself when
                  the tree has uncommitted changes, which are then what is judged: tracked changes, or untracked
                  source files that Premake's globs would build; any other untracked file changes nothing)
  --main=<ref>    the branch a branch is compared with (default main; a stacked branch names its base)
  --cpus=<set>    every benchmark process's CPU set: auto (default: the cores of the largest L3 with the highest
                  efficiency class - CCD0, 0xFFFF, on a Ryzen 9 9950X3D; the P-cores on a hybrid Intel; every CPU on
                  a CPU with one L3 and one core class), all (no pinning), 0xFFFF, or 0-15,32-47
  --filter=<f>    the tests (default Verify.NIGHTLY_REGISTRY_FILTER)
  --tip-exe=<e>   the tip's Release Core-Test.exe (default <this tree>/Binaries/Win64/Core-Test.exe, built first:
                  FRT.bat generate, then MSBuild of the Core-Test target in Release); runs in the tree above it
  --ref-exe=<e>   a prebuilt reference Core-Test.exe, run in the tree above it: no checkout, no build
  --no-build-tip  the tip is built already (Verify has just built Release); warns when the executable is older than
                  one of its C/C++ inputs in its tree (Core, Core-Test, ThirdParty, the AssetTool part Core-Test
                  compiles; by modification time, not the newest commit's; Premake's scripts, the Editor and the rest
                  do not count)
  --lock-held     the caller holds Local/GpuRun.lock (Verify's nightly); alone, the driver takes it itself
  --out=<dir>     logs, figures and results (default Local/Verify/RelativePerf/<timestamp>)
  --aa            A/A self-test: the reference is the tip's own executable and tree; prints a calibration block and
                  writes <out>/noise.json, each figure's noise floor, to merge into Tools/Verify/RelativePerfNoise.json
  --plan          print the reference, the CPU set and the tests, and exit 0
  --rejudge=<f>   judge a results.json again with this driver's constants, run nothing
  --perf-accept=<p>  let a figure the branch is knowingly slower in through: <pattern>[,<pattern>...], also given
                  several times; a pattern matches a figure when fnmatch (case-sensitive) matches its bare name or
                  <Suite>.<Test>.<Figure>, the test with or without its DISABLED_ prefix. A gated figure's SLOWER
                  verdict it matches becomes 'accepted', which fails nothing; every other verdict, a tip failure and
                  "not judged" stay as they are. The summary adds '<n> accepted (<Figure> +x%, ...)' and
                  'unused --perf-accept <pattern>' for each pattern that matched no SLOWER figure (a stale accept; a
                  slower? or a reported figure does not count), which fails nothing. results.json records the
                  patterns and --rejudge uses them, or the ones it is given (--perf-accept= for none). The accepted
                  figures belong in the merge message.

The reference build lives in one reusable detached worktree, <main checkout>/Local/PerfRef/Tree (Local/ is not
tracked), shared by every worktree of the repository and guarded by Local/PerfRef/Run.lock. It is checked out at the
reference (checkout --force, clean -fd, never -x, so the build stays incremental; a tree without a working .git is
removed and added again), generated by its own Premake scripts with the tip's msvc, precision and nopch options only
(third-party code from source, no fatal-warnings), and its Core-Test target built in Release with MSBuild
(FLAKY_COMPILER retried as Verify does). The Release binaries are kept per reference commit and build key in
Local/PerfRef/Bin/<sha>-<key> (the newest BIN_CACHE_ENTRIES; the key hashes the generation options written and the VC
tools version, so a cached build never stands in for one made with another compiler or precision): a later run
against the same commit only checks the tree out (tests read their data from it) and copies them back, without
MSBuild.

Locks, always in this order: Local/GpuRun.lock (the machine, shared with every session's GPU and timing runs; its
modification time refreshed every five minutes while held, as the other sessions' GpuRun.py expects), then
Local/PerfRef/Run.lock (the reference tree). Verify's nightly holds GpuRun.lock already (--lock-held: the driver
checks that it exists and takes it when it does not, or when it is another driver's for a process outside its own
tree, see below), so it takes Run.lock once; with the order kept, another driver
holds Run.lock without the machine only while it builds (LOCK_WAIT). Alone, the driver builds the reference under
Run.lock, releases it, takes GpuRun.lock, then Run.lock again and prepares the reference once more before measuring
(a cache hit: a checkout and a copy, which also restores the tree if another driver moved it meanwhile).

How it measures: the driver pins itself to the CPU set after the builds (every child inherits it) and starts every
test process above normal priority, without a window, with FRT_PERF_JUDGE=0 (no time or rate expectation of its own:
it is judged here; memory keeps its guard), FRT_PERF_FIGURES=<a file per run> (BenchmarkBudget.h: one JSON object per
figure), a new FRT_USER_DATA_DIR per process, and without FRT_PERF_STRICT, FRT_ENGINE_DIR or GTEST_*. A reference that
predates the figure file is read from gtest's JSON properties, joined to the tip's figure names (LEGACY_ALIASES); units,
directions and which figures are gated always come from the tip. Before each pair it waits until the pinned CPUs are
quiet (QUIET_BUSY) and no build, Core-Test, AssetTool, editor or launcher of anyone else runs (FOREIGN_PROCESSES:
any outside its own process tree - its ancestors, FRT.bat's premake5.exe and Verify.py among them, and the processes
it starts - told apart by parent PID and creation time); a pair during which such a process appeared is run again;
past BUSY_BUDGET of waiting it gives up ("machine busy").
Round 1 runs every test once per side, the heavy ones last, after a short settle after the builds. Each test's cost
then sets its screening pairs (SCREENING_PAIRS) and the confirmation pairs a flagged gated figure gets
(CONFIRMATION_PAIRS); the first side alternates per round and test, so every test sees ABBA order. No run outlives the
measuring deadline by more than DEADLINE_GRACE (a run cut by it leaves the plan incomplete, not a tip timeout), and
results.json is written after every pair, so a driver killed from outside still leaves its data for --rejudge.

Tests or figures found on one side only: a test only the tip has and a test only the reference has are paired as a
renamed test when they share figure names (each side runs its own name); within a test, one figure the tip lost and
one gated figure it gained, of the same unit, are paired as a renamed figure. Anything else new or gone is reported
and counted in the summary (gated figures not judged); a gated figure that may have been renamed or moved but cannot
be paired (several candidates, or the reference's unit unknown) leaves the run not judged (exit 2) - pass
--perf-ref=<a commit with the new names> to judge what follows it.

The decision rule, per figure, over its complete pairs (r_i, t_i): q_i = t_i / r_i (lower is better; r_i / t_i for
rates), l_i = ln q_i, Q = exp(median l), S = 1.4826 MAD(l) (n >= 3), F = the figure's noise floor from
RelativePerfNoise.json, thr(z) = max(ln(1 + rel_min), z * 1.2533 * S / sqrt(n), min(z * 1.2533 * F / sqrt(n),
ln(1 + FLOOR_THRESHOLD_CAP))), D = |median t - median r|: a stored floor widens the threshold up to +50% and no
further, so every gated figure can fail at its planned pairs; only noise measured in the run itself widens it more.
Floors come from --aa runs: a figure's spread over n >= NOISE_MIN_PAIRS quiet pairs, the median over the runs kept.
A pair agrees when q_i > 1 + rel_min / 2. Flagged at screening: ln Q > thr(2) and D >= the unit's floor. SLOWER (fails
when gated): n >= 4, ln Q > thr(3), D >= floor, the class's share of pairs agree, and the confirmation pairs alone have
a median q above 1 + rel_min. slower?: flagged, or over thr(2) at the end, but not SLOWER (warned). faster: the mirror
image at thr(2) (unconfirmed below 4 pairs). Classes (CLASSES): time 10%; noisy 25% (heavy tests, multithreaded or
file-bound figures, sub-microsecond figures); extreme 35% with 3/4 agreeing (Worst / Slowest / Longest / Max);
rate 10%; memory 10% (deterministic, and also held by its guard in every run). A figure is gated when the tip reports it
judged with a spec, revision or guard; every other figure is reported, its verdict in parentheses.

Exit code 0: judged, no confirmed slowdown of a gated figure that --perf-accept does not accept, and no tip test
failure; 1: a gated figure SLOWER and not accepted (also when the deadline then cut the plan short), or a tip test
failed, crashed or timed out; 2: not judged (no reference, a failed build, no figures, a locked reference tree past
its wait, a busy machine, the deadline, a gated figure renamed beyond pairing, a bad CPU set, a usage error, any
unexpected error), whatever --perf-accept accepts. The last line of standard output is the one-line summary Verify
shows; when the reference is the tip's own HEAD it says why. Windows, standard library only.
"""
import argparse
import ctypes
import datetime
import fnmatch
import hashlib
import importlib.util
import json
import math
import os
import random
import re
import shutil
import stat
import subprocess
import sys
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
VERIFY_SCRIPT = ROOT / 'Tools' / 'Verify' / 'Verify.py'
NOISE_FILE = ROOT / 'Tools' / 'Verify' / 'RelativePerfNoise.json'
RESULTS_VERSION = 1
FIGURES_SCHEMA = 1

# ---- the decision rule (see the docstring)
Z_SCREEN = 2.0
Z_FINAL = 3.0
MEDIAN_SE = 1.2533    # a median's standard error: about 1.2533 sigma / sqrt(n)
MAD_SIGMA = 1.4826    # sigma from the median absolute deviation
MIN_FINAL_PAIRS = 4
# A stored noise floor widens a threshold up to ln(1 + this) and no further: every gated figure stays able to fail at
# +50% (or less) at its planned pairs, whatever one loaded A/A run measured for it.
FLOOR_THRESHOLD_CAP = 0.5
NOISE_MIN_PAIRS = 5     # a noise floor is estimated only from this many quiet pairs or more
# class: (rel_min, the share of pairs that must agree). Starting points, to be lowered per class only where A/A
# calibration allows it (Tools/Verify/RelativePerfNoise.json holds each figure's measured noise floor).
CLASSES = {
    'time': (0.10, 2.0 / 3.0),
    'noisy': (0.25, 2.0 / 3.0),
    'extreme': (0.35, 3.0 / 4.0),
    'rate': (0.10, 2.0 / 3.0),
    'memory': (0.10, 2.0 / 3.0),
    'unknown': (0.10, 2.0 / 3.0),
}
# The smallest absolute difference that can fail, per unit: well above the timer and what the smallest figures move by.
FLOORS = {'ms': 0.005, 'us': 0.01, 'ns': 1.0, 'ms/MB': 1.0, 'us/file': 0.5, 's': 0.005, 'MB/s': 0.2, 'MB': 0.1, 'frames': 1.0}
TIME_UNITS = ('ms', 'us', 'ns', 'ms/MB', 'us/file', 's')
EXTREME_NAME = re.compile(r'Worst|Slowest|Longest|Max')
# Multithreaded or file-bound figures: worker pools sized from every CPU, Defender's scans of fresh files.
NOISY_NAME = re.compile(r'WarmStart|ColdScan|WarmScan|SixteenThread|Snapshot(Load|Write|Read)|AnalyzeJob|Journal')

# ---- the schedule
LIGHT_SECONDS = 5.0     # a first pair's mean run below this: light
HEAVY_SECONDS = 30.0    # above this: heavy
SCREENING_PAIRS = {'light': 5, 'medium': 3, 'heavy': 1, 'reported': 1, 'none': 1}
CONFIRMATION_PAIRS = {'light': 4, 'medium': 4, 'heavy': 4}
FIRST_TIMEOUT = 3600.0
LATER_TIMEOUT_MIN = 600.0
SETTLE_AFTER_BUILD = 20.0

# ---- the machine
QUIET_BUSY = 0.15          # the pinned CPUs' mean busy share a pair waits to fall below (the desktop alone: a few %)
QUIET_SAMPLE = 0.5         # seconds per load sample
QUIET_WAIT = 120.0         # how long a pair waits for a quiet machine before it runs anyway, marked busy
BUSY_BUDGET = 45 * 60.0    # seconds of waiting and of busy pairs run again; past it busy pairs are kept, marked
PAIR_ATTEMPTS = 3          # a busy pair (not quiet before, or a foreign process after) runs up to this often
BUSY_SHARE_LIMIT = 0.25    # more kept busy pairs than this share: not judged (exit 2, "machine busy")
FOREIGN_PROCESSES = re.compile(r'^(cl|link|lib|Core-Test.*|AssetTool.*|Editor.*|Launcher.*|FrozenTemplate.*|premake5)\.exe$', re.IGNORECASE)
BUILD_DEADLINE = 75 * 60.0     # the reference and tip builds together, retries included
MEASURE_DEADLINE = 100 * 60.0  # the measuring: screening plus confirmation
DEADLINE = BUILD_DEADLINE + MEASURE_DEADLINE
DEADLINE_GRACE = 5 * 60.0      # how far past the measuring deadline a run started before it may go
# Local/PerfRef/Run.lock, taken after Local/GpuRun.lock (see Locks above): another driver then holds it without the
# machine only while it builds. Alone, the first take (before the machine, to build) may also wait out a driver
# that is measuring.
LOCK_WAIT = BUILD_DEADLINE + 15 * 60.0
LOCK_WAIT_BEFORE_MACHINE = DEADLINE + 30 * 60.0
GPU_LOCK_WAIT = 60 * 60.0      # alone: how long to wait for Local/GpuRun.lock (another session's GPU or timing run)
LOCK_REFRESH = 300.0           # a held lock's modification time is refreshed this often (GpuRun.py's protocol)
LOCK_BUSY = 30.0               # a lock file Windows is still deleting (PermissionError) is retried this long
# Verify's timeout for the whole step: the lock wait, the deadlines, and the most a pair can run past the measuring
# deadline (two runs, each cut at DEADLINE_GRACE past it at the latest, a quiet wait) with room to write the results.
STEP_TIMEOUT = LOCK_WAIT + DEADLINE + 2 * (60.0 + DEADLINE_GRACE) + QUIET_WAIT + 10 * 60.0
BIN_CACHE_ENTRIES = 4
BUILD_ATTEMPTS = 4

# Legacy references (before the figure file): gtest JSON properties that name a figure differently, per test.
LEGACY_ALIASES = {
    ('DataTreeYamlTest.FiveThousandRowTableParsesAtTheBudgetRate', 'MegabytesPerSecond'): 'ParseRateMBps5k',
    ('DataTreeYamlTest.FiveThousandRowTableParsesAtTheBudgetRate', 'SerializeMilliseconds'): 'TreeSerializeMs5k',
    ('DataTreeYamlTest.FiveThousandRowTableParsesAtTheBudgetRate', 'DeserializeMilliseconds'): 'TreeDeserializeMs5k',
    ('DataTreeYamlTest.DISABLED_FiftyThousandRowTableParseRate', 'MegabytesPerSecond'): 'ParseRateMBps50k',
    ('MountScannerTest.AWarmScanOf20kFilesStaysWithinItsBudget', 'WarmScanMilliseconds'): 'WarmScan20kFilesMs',
    ('RulesScan.AFolderRuleEditReevaluatesAThousandFilesWithinTheBudget', 'FolderEditMilliseconds'): 'FolderRuleReevaluate1kMs',
    ('RulesScan.AFolderRuleEditReevaluatesAThousandFilesWithinTheBudget', 'FolderEditWithProvenanceMilliseconds'): 'FolderRuleReevaluate1kProvenanceMs',
}
GTEST_FIELDS = {'name', 'file', 'line', 'status', 'result', 'timestamp', 'time', 'classname', 'failures', 'value_param', 'type_param'}
# A failure message of a reference that still judged its own guards (before FRT_PERF_JUDGE): not a broken reference.
GUARD_FAILURE = re.compile(r'\(regression guard\)|FRT_PERF_STRICT|twice the budget|half the budget|the budget\b')


class NotJudged(Exception):
    """Exit code 2: the run cannot judge (the message says why)."""


# ---------------------------------------------------------------------------------------------------------
# The decision rule

def _positive(value):
    return isinstance(value, (int, float)) and math.isfinite(value) and value > 0.0


def _median(values):
    ordered = sorted(values)
    n = len(ordered)
    if n == 0:
        return float('nan')
    middle = n // 2
    return ordered[middle] if n % 2 else 0.5 * (ordered[middle - 1] + ordered[middle])


def figure_class(name, unit, cost, value=None):
    """The class (CLASSES) of a figure: by unit, name, its test's cost class and its size (the reference's median)."""
    if unit == 'MB':
        return 'memory'
    if unit == 'MB/s':
        return 'noisy' if cost == 'heavy' or NOISY_NAME.search(name) else 'rate'
    if unit in TIME_UNITS:
        if EXTREME_NAME.search(name):
            return 'extreme'
        sub_microsecond = unit == 'ns' or (value is not None and ((unit == 'us' and value < 1.0) or (unit == 'ms' and value < 0.001)))
        if cost == 'heavy' or NOISY_NAME.search(name) or sub_microsecond:
            return 'noisy'
        return 'time'
    return 'unknown'


def threshold_of(z, n, spread, noise_floor, rel_min):
    """The log-ratio threshold at Z with N pairs: rel_min, the run's own spread, or the stored noise floor - the floor's
    part capped at ln(1 + FLOOR_THRESHOLD_CAP)."""
    root = math.sqrt(n)
    from_floor = min(z * MEDIAN_SE * noise_floor / root, math.log1p(FLOOR_THRESHOLD_CAP)) if noise_floor > 0.0 else 0.0
    return max(math.log1p(rel_min), z * MEDIAN_SE * spread / root, from_floor)


def judge(pairs, unit, better, cls, noise_floor=0.0):
    """The verdict of one figure. Pairs: [(reference value, tip value, 'screen' | 'confirm')]; values that are not
    positive and finite drop out. Returns a dict: verdict ('SLOWER', 'slower?', 'faster', 'faster (unconfirmed)', 'ok',
    'no data'), flagged (at screening), n, ratio (Q), thr (the final threshold as a fraction), spread (S), agree
    ('k/n'), reference and tip medians, difference (D), reason."""
    rel_min, share = CLASSES[cls]
    floor = FLOORS.get(unit, 0.0)
    good = [(r, t, phase) for r, t, phase in pairs if _positive(r) and _positive(t)]
    result = {'class': cls, 'rel_min': rel_min, 'floor': floor, 'noise_floor': noise_floor, 'n': len(good), 'flagged': False}
    if not good:
        result.update(verdict='no data', ratio=None, thr=None, spread=None, agree='0/0', ref_median=None, tip_median=None,
                      difference=None, reason='no complete pair')
        return result

    def log_ratio(r, t):
        return math.log(t / r) if better != 'higher' else math.log(r / t)

    def stats(selection):
        logs = [log_ratio(r, t) for r, t, _ in selection]
        n = len(logs)
        center = _median(logs)
        spread = MAD_SIGMA * _median([abs(x - center) for x in logs]) if n >= 3 else 0.0
        difference = abs(_median([t for _, t, _ in selection]) - _median([r for r, _, _ in selection]))
        return logs, n, center, spread, difference

    def threshold(z, n, spread):
        return threshold_of(z, n, spread, noise_floor, rel_min)

    screen = [p for p in good if p[2] != 'confirm']
    confirm = [p for p in good if p[2] == 'confirm']
    if screen:
        _, ns, ls, ss, ds = stats(screen)
        result['flagged'] = ls > threshold(Z_SCREEN, ns, ss) and ds >= floor
    logs, n, center, spread, difference = stats(good)
    final = threshold(Z_FINAL, n, spread)
    loose = threshold(Z_SCREEN, n, spread)
    slow_agree = sum(1 for x in logs if x > math.log1p(rel_min / 2.0))
    fast_agree = sum(1 for x in logs if x < -math.log1p(rel_min / 2.0))
    needed = math.ceil(share * n - 1e-9)
    confirmed = bool(confirm) and _median([log_ratio(r, t) for r, t, _ in confirm]) > math.log1p(rel_min)
    reason = ''
    if n >= MIN_FINAL_PAIRS and center > final and difference >= floor and slow_agree >= needed and confirmed:
        verdict = 'SLOWER'
    elif (result['flagged'] or center > loose) and difference >= floor:
        verdict = 'slower?'
        if not confirm:
            reason = 'not confirmed'
        elif not confirmed:
            reason = 'the confirmation pairs did not repeat it'
        elif n < MIN_FINAL_PAIRS:
            reason = f'{n} pairs'
        elif slow_agree < needed:
            reason = f'only {slow_agree}/{n} pairs agree'
        else:
            reason = f'within the final threshold {math.expm1(final):.3f}'
    elif center < -loose and difference >= floor and fast_agree >= needed:
        verdict = 'faster' if n >= MIN_FINAL_PAIRS else 'faster (unconfirmed)'
    else:
        verdict = 'ok'
        if abs(center) > math.log1p(rel_min) and difference < floor:
            reason = 'below floor'
    result.update(verdict=verdict, ratio=math.exp(center), thr=math.expm1(final), spread=spread,
                  agree=f'{fast_agree if verdict.startswith("faster") else slow_agree}/{n}',
                  ref_median=_median([r for r, _, _ in good]), tip_median=_median([t for _, t, _ in good]),
                  difference=difference, reason=reason)
    return result


# ---------------------------------------------------------------------------------------------------------
# Figures: the JSON Lines file, and gtest's JSON for a reference without it

def read_figure_lines(path):
    """(figures {name: value}, meta {name: line dict}, problems) of a FRT_PERF_FIGURES file. A truncated last line (a
    crash) is skipped with a problem; a name reported twice keeps its first value and is a problem ('repeated')."""
    figures, meta, problems = {}, {}, []
    try:
        text = Path(path).read_bytes().decode('utf-8', errors='replace')
    except OSError:
        return figures, meta, problems
    lines = text.split('\n')
    for number, line in enumerate(lines, 1):
        if not line.strip():
            continue
        try:
            record = json.loads(line)
        except ValueError:
            problems.append(f'line {number} is not JSON' + (' (truncated: the process ended while writing it)' if number == len(lines) else ''))
            continue
        if not isinstance(record, dict) or record.get('v') != FIGURES_SCHEMA or not isinstance(record.get('name'), str):
            problems.append(f'line {number}: not a schema v{FIGURES_SCHEMA} figure')
            continue
        name = record['name']
        if name in figures:
            problems.append(f'repeated: {name} (each name must be unique within its test)')
            continue
        value = record.get('value')
        figures[name] = float(value) if isinstance(value, (int, float)) else float('nan')
        meta[name] = record
    return figures, meta, problems


def read_gtest_json(path, test):
    """(status, failures, properties {name: text}) of one test in a --gtest_output=json file; status None when the
    file is missing or does not hold the test (a crash)."""
    try:
        data = json.loads(Path(path).read_bytes().decode('utf-8', errors='replace'))
    except (OSError, ValueError):
        return None, [], {}
    suite_name, _, test_name = test.partition('.')
    for suite in data.get('testsuites', []):
        if suite.get('name') != suite_name:
            continue
        for case in suite.get('testsuite', []):
            if case.get('name') != test_name:
                continue
            failures = [f.get('failure', '') for f in case.get('failures', []) if isinstance(f, dict)]
            properties = {k: v for k, v in case.items() if k not in GTEST_FIELDS and isinstance(v, str)}
            if case.get('result') == 'SKIPPED' or case.get('status') == 'NOTRUN':
                status = 'skipped'
            else:
                status = 'failed' if failures else 'passed'
            return status, failures, properties
    return None, [], {}


def legacy_figures(test, properties, names):
    """Figures of a reference without the figure file: its gtest JSON properties, those of Names (the tip's figures of
    the test) directly or through LEGACY_ALIASES."""
    figures = {}
    for key, text in properties.items():
        name = LEGACY_ALIASES.get((test, key), key)
        if name not in names:
            continue
        try:
            figures[name] = float(text)
        except ValueError:
            continue
    return figures


def guard_only_failure(failures):
    """A failed reference run whose every failure is an absolute guard or budget (a reference that judged its own)."""
    return bool(failures) and all(GUARD_FAILURE.search(f) for f in failures)


def parse_test_listing(text):
    """Suite.Test names of a --gtest_list_tests listing."""
    tests, suite = [], None
    for line in text.splitlines():
        name = line.split('#', 1)[0].rstrip()
        if not name:
            continue
        if not line.startswith(' ') and name.endswith('.'):
            suite = name
        elif line.startswith('  ') and suite:
            tests.append(suite + name.strip())
    return tests


# ---------------------------------------------------------------------------------------------------------
# The schedule (a runner is injected: the tests run it without processes)

def cost_class(seconds):
    return 'light' if seconds < LIGHT_SECONDS else ('medium' if seconds <= HEAVY_SECONDS else 'heavy')


def is_gated(meta):
    return bool(meta.get('judged')) and any(meta.get(k) is not None for k in ('spec', 'revision', 'guard'))


def first_side(round_index, test_index):
    """Reference first when (round + test) is even: over the rounds every test sees ABBA order."""
    return 'ref' if (round_index + test_index) % 2 == 0 else 'tip'


class DeadlineReached(Exception):
    pass


class MachineBusy(Exception):
    pass


def match_renamed_tests(new, gone):
    """{tip test: reference test} of the tests found on one side only that are one test renamed: each reference-only
    test goes to the tip-only test sharing the most figure names with it (at least one; each tip test taken once).
    New, Gone: {test: set of figure names}."""
    matches = {}
    for old in sorted(gone):
        candidates = [(len(gone[old] & names), test) for test, names in new.items() if test not in matches and gone[old] & names]
        if candidates:
            matches[max(candidates)[1]] = old
    return matches


def strip_values(meta):
    return {n: {k: v for k, v in line.items() if k not in ('value', 'v')} for n, line in (meta or {}).items()}


class Scheduler:
    """Runs the pairs. RunPair(test, round, phase, first side, reference's test name) -> (reference run, tip run,
    info); RunSingle(side, test) -> run. A run is a dict: status ('passed', 'failed', 'skipped', 'crashed', 'timeout'),
    seconds, failures, figures {name: value}, meta {name: figure line}, problems. Checkpoint(results), when given, is
    called after every pair."""

    def __init__(self, ref_tests, tip_tests, run_pair, run_single, rng, cost_hint=None, deadline=None,
                 clock=time.monotonic, say=print, noise=None, checkpoint=None):
        self.ref_tests, self.tip_tests = list(ref_tests), list(tip_tests)
        self.run_pair, self.run_single = run_pair, run_single
        self.rng = rng
        self.cost_hint = cost_hint or {}
        self.deadline = deadline
        self.clock = clock
        self.say = say
        self.noise = noise or {}
        self.checkpoint = checkpoint
        self.results = {'version': RESULTS_VERSION, 'tests': {}, 'incomplete': None}

    def _check_deadline(self):
        if self.deadline is not None and self.clock() > self.deadline:
            raise DeadlineReached()

    def _order(self, tests):
        def key(test):
            known = self.cost_hint.get(test)
            if known is None:
                known = 1e5 if '.DISABLED_' in test else 0.0
            return (known, test)
        return sorted(tests, key=key)

    def _pair(self, test, round_index, phase):
        self._check_deadline()
        entry = self.results['tests'][test]
        first = first_side(round_index, entry['index'])
        ref_run, tip_run, info = self.run_pair(test, round_index, phase, first, entry.get('ref_test', test))
        pair = {'round': round_index, 'phase': phase, 'first': first, 'ref': ref_run, 'tip': tip_run, 'info': info or {}}
        entry['pairs'].append(pair)
        for name, line in strip_values(tip_run.get('meta')).items():
            entry['meta'].setdefault(name, line)
        for name, line in strip_values(ref_run.get('meta')).items():
            entry.setdefault('ref_meta', {}).setdefault(name, line)
        if tip_run['status'] not in ('passed', 'skipped'):
            entry['stopped'] = f'tip {tip_run["status"]}'
        if self.checkpoint:
            self.checkpoint(self.results)
        return pair

    def _flagged(self, test):
        entry = self.results['tests'][test]
        for name, meta in entry['meta'].items():
            if not is_gated(meta):
                continue
            pairs = figure_pairs(entry, name)
            ref_values = [r for r, _, _ in pairs]
            cls = figure_class(name, meta.get('unit', ''), entry['class'], _median(ref_values) if ref_values else None)
            verdict = judge(pairs, meta.get('unit', ''), meta.get('better', 'lower'), cls, self.noise.get(f'{test}|{name}', 0.0))
            if verdict['flagged']:
                return True
        return False

    def run(self):
        tip_set, ref_set = set(self.tip_tests), set(self.ref_tests)
        tests = self.results['tests']
        try:
            # Tests on one side only: one run each, then a renamed test (shared figure names) is paired like any other.
            singles = {}
            for test in [t for t in self.tip_tests if t not in ref_set] + [t for t in self.ref_tests if t not in tip_set]:
                self._check_deadline()
                side = 'tip' if test in tip_set else 'ref'
                singles[test] = (side, self.run_single(side, test))
            renamed = match_renamed_tests({t: set(r.get('figures') or {}) for t, (s, r) in singles.items() if s == 'tip'},
                                          {t: set(r.get('figures') or {}) for t, (s, r) in singles.items() if s == 'ref'})
            for test, (side, run) in singles.items():
                if test in renamed or test in renamed.values():
                    continue
                meta = strip_values(run.get('meta'))
                tests[test] = {'index': -1, 'side': 'new' if side == 'tip' else 'gone', 'cost': run['seconds'], 'class': None,
                               'pairs': [], 'meta': meta if side == 'tip' else {}, 'ref_meta': meta if side == 'ref' else {},
                               'stopped': None, 'single': run}
            for test, old in sorted(renamed.items()):
                self.say(f'[perf] {test}: the reference\'s {old}, renamed (they share figure names): paired')
            common = self._order([t for t in self.tip_tests if t in ref_set] + list(renamed))
            for index, test in enumerate(common):
                tests[test] = {'index': index, 'side': 'both', 'ref_test': renamed.get(test, test), 'cost': None, 'class': None,
                               'pairs': [], 'meta': {}, 'ref_meta': {}, 'stopped': None, 'single': None}
            # Round 1: every test once per side; its cost sets the rest.
            for test in common:
                pair = self._pair(test, 0, 'screen')
                entry = self.results['tests'][test]
                entry['cost'] = 0.5 * (pair['ref']['seconds'] + pair['tip']['seconds'])
                has_figures = bool(pair['ref'].get('figures')) or bool(pair['tip'].get('figures'))
                if not has_figures:
                    entry['class'] = 'none'
                elif not any(is_gated(m) for m in entry['meta'].values()):
                    entry['class'] = 'reported'
                else:
                    entry['class'] = cost_class(entry['cost'])
                self.say(f'[perf] round 1: {test}: {entry["class"]}, {entry["cost"]:.1f} s a run')
            # Screening.
            for round_index in range(1, max(SCREENING_PAIRS.values())):
                due = [t for t in common if not self.results['tests'][t]['stopped']
                       and SCREENING_PAIRS[self.results['tests'][t]['class']] > round_index]
                self.rng.shuffle(due)
                for test in due:
                    self._pair(test, round_index, 'screen')
            # Confirmation of the tests with a flagged gated figure, after all screening.
            flagged = [t for t in common if not self.results['tests'][t]['stopped']
                       and self.results['tests'][t]['class'] in CONFIRMATION_PAIRS and self._flagged(t)]
            for test in flagged:
                self.results['tests'][test]['confirmed'] = True
            if flagged:
                self.say(f'[perf] confirming {len(flagged)} test(s): ' + ', '.join(flagged))
            for step in range(max(CONFIRMATION_PAIRS.values())):
                due = [t for t in flagged if not self.results['tests'][t]['stopped']
                       and CONFIRMATION_PAIRS[self.results['tests'][t]['class']] > step]
                self.rng.shuffle(due)
                for test in due:
                    self._pair(test, SCREENING_PAIRS[self.results['tests'][test]['class']] + step, 'confirm')
        except DeadlineReached:
            self.results['incomplete'] = 'the deadline was reached before the plan finished'
        except MachineBusy as busy:
            self.results['incomplete'] = f'machine busy: {busy}'
        return self.results


def run_usable(run, side):
    """Whether a run's figures count: the tip's always (its failure fails the step anyway); the reference's when it
    passed, or failed only on its own absolute guards."""
    if side == 'tip':
        return run is not None and bool(run.get('figures'))
    return run is not None and (run['status'] == 'passed' or (run['status'] == 'failed' and guard_only_failure(run.get('failures', []))))


def figure_pairs(entry, name, ref_name=None, quiet_only=False):
    """(reference, tip, phase) of a figure over a test's usable pairs; Ref_name: the reference's name of a renamed
    figure; Quiet_only: without the pairs that ran busy (noise floors)."""
    pairs = []
    for pair in entry['pairs']:
        if not run_usable(pair['ref'], 'ref') or not run_usable(pair['tip'], 'tip'):
            continue
        if quiet_only and (pair.get('info') or {}).get('busy'):
            continue
        r = pair['ref'].get('figures', {}).get(ref_name or name)
        t = pair['tip'].get('figures', {}).get(name)
        if r is not None and t is not None:
            pairs.append((r, t, pair['phase']))
    return pairs


# ---------------------------------------------------------------------------------------------------------
# Judging the results (pure: --rejudge runs only this)

SEVERITY = {'SLOWER': 0, 'tip failed': 0, 'accepted': 1, 'slower?': 2, '(SLOWER)': 3, '(slower?)': 4, 'no reference': 5,
            'faster': 6, 'faster (unconfirmed)': 7, '(faster)': 8, '(faster (unconfirmed))': 8, 'new': 9, 'gone': 9,
            'no data': 10, '(no data)': 10, 'ok': 11, '(ok)': 12}


def parse_accept(values):
    """The patterns of --perf-accept, given any number of times, each <pattern>[,<pattern>...]: a list without empty
    ones, or None when the option was not given at all (--perf-accept= gives [], none)."""
    if values is None:
        return None
    patterns = []
    for value in values:
        for pattern in value.split(','):
            if pattern.strip() and pattern.strip() not in patterns:
                patterns.append(pattern.strip())
    return patterns


def accept_matches(pattern, test, name):
    """Whether a --perf-accept pattern names figure Name of Test (Suite.Test): fnmatch, case-sensitive, on the bare
    figure name or on Suite.Test.Figure, the test written with or without its DISABLED_ prefix."""
    suite, _, case = test.partition('.')
    shown = case[len('DISABLED_'):] if case.startswith('DISABLED_') else case
    return any(fnmatch.fnmatchcase(text, pattern) for text in (name, f'{suite}.{case}.{name}', f'{suite}.{shown}.{name}'))


def accept_patterns(results, accept=None):
    """The --perf-accept patterns a judgement uses: Accept when given (--rejudge's override), else those results.json
    recorded (none in results from before the option)."""
    return list(results.get('accept') or []) if accept is None else list(accept)


def target_status(meta, value):
    target = meta.get('target')
    if target is None or value is None or not math.isfinite(value):
        return None
    met = value >= target if meta.get('better') == 'higher' else value <= target
    return 'met' if met else 'MISSED'


def renamed_figures(entry, ref_names):
    """({tip name: reference name} of a figure renamed within a test, [unpaired possible renames]): one figure the tip
    lost and one gated figure it gained, of the same unit, are a rename; when the tip lost figures and gained gated ones
    in any other way (several, or the reference's unit unknown), each gained gated figure is a possible rename that
    cannot be paired."""
    gone = sorted(ref_names - set(entry['meta']))
    gained = sorted(n for n, m in entry['meta'].items() if n not in ref_names and is_gated(m))
    if not gone or not gained:
        return {}, []
    ref_meta = entry.get('ref_meta') or {}
    if len(gone) == 1 and len(gained) == 1:
        ref_unit = (ref_meta.get(gone[0]) or {}).get('unit')
        if ref_unit is not None and ref_unit == entry['meta'][gained[0]].get('unit'):
            return {gained[0]: gone[0]}, []
    return {}, [f'{entry.get("name", "?")}: {", ".join(gained)} gained, {", ".join(gone)} lost']


def evaluate(results, noise=None, accept=None):
    """(figure rows, test problems, exit code, summary line) of a results dict. Accept: the --perf-accept patterns
    (default: those the results recorded); a gated figure's SLOWER verdict they match becomes 'accepted'."""
    noise = noise or {}
    patterns = accept_patterns(results, accept)
    rows, failures, broken, unpaired = [], [], [], []
    gone_gated = []          # (test, figure) of gated figures the tip no longer reports
    renamed_tests = []
    for test, entry in sorted(results['tests'].items()):
        runs = [p['tip'] for p in entry['pairs']] + ([entry['single']] if entry.get('single') and entry['side'] == 'new' else [])
        for run in runs:
            if run and run['status'] not in ('passed', 'skipped'):
                detail = '; '.join((run.get('failures') or [])[:2]).replace('\n', ' ')[:300]
                failures.append(f'{test}: {run["status"]}' + (f' ({detail})' if detail else ''))
                break
        for run in runs:
            repeated = [p for p in (run or {}).get('problems', []) if p.startswith('repeated')]
            if repeated:
                failures.append(f'{test}: {repeated[0]}')
                break
        if entry['side'] == 'new':
            for name, meta in entry['meta'].items():
                value = (entry['single'] or {}).get('figures', {}).get(name)
                rows.append(dict(test=test, name=name, unit=meta.get('unit', ''), gated=is_gated(meta), verdict='new',
                                 ref_median=None, tip_median=value, ratio=None, thr=None, n=0, agree='', tip_target=target_status(meta, value),
                                 ref_target=None, target=meta.get('target'), cls='', reason='a new test'))
            continue
        if entry['side'] == 'gone':
            rows.append(dict(test=test, name='(test)', unit='', gated=False, verdict='gone', ref_median=None, tip_median=None, ratio=None,
                             thr=None, n=0, agree='', tip_target=None, ref_target=None, target=None, cls='', reason='a test the tip lacks'))
            gone_gated += [(test, n) for n, m in (entry.get('ref_meta') or {}).items() if is_gated(m)]
            continue
        if entry.get('ref_test', test) != test:
            renamed_tests.append(f'{entry["ref_test"]} -> {test}')
        ref_ok = any(run_usable(p['ref'], 'ref') for p in entry['pairs'])
        if entry['pairs'] and not ref_ok:
            first = entry['pairs'][0]['ref']
            broken.append(f'{test}: reference {first["status"]}')
        ref_names = set()
        for pair in entry['pairs']:
            if run_usable(pair['ref'], 'ref'):
                ref_names.update(pair['ref'].get('figures', {}).keys())
        renames, possible = renamed_figures(dict(entry, name=test), ref_names) if ref_ok else ({}, [])
        unpaired += possible
        for name, meta in entry['meta'].items():
            unit = meta.get('unit', '')
            gated = is_gated(meta)
            ref_name = renames.get(name)
            pairs = figure_pairs(entry, name, ref_name)
            ref_values = [r for r, _, _ in pairs]
            cls = figure_class(name, unit, entry['class'], _median(ref_values) if ref_values else None)
            if not ref_ok:
                verdict = {'verdict': 'no reference', 'ratio': None, 'thr': None, 'n': 0, 'agree': '', 'ref_median': None,
                           'tip_median': _median([p['tip']['figures'][name] for p in entry['pairs'] if name in p['tip'].get('figures', {})]),
                           'reason': 'the reference test failed'}
            elif name not in ref_names and not ref_name:
                tip_values = [p['tip']['figures'][name] for p in entry['pairs'] if name in p['tip'].get('figures', {})]
                verdict = {'verdict': 'new', 'ratio': None, 'thr': None, 'n': 0, 'agree': '', 'ref_median': None,
                           'tip_median': _median(tip_values) if tip_values else None, 'reason': 'a new figure'}
            else:
                verdict = judge(pairs, unit, meta.get('better', 'lower'), cls, noise.get(f'{test}|{name}', 0.0))
            shown = verdict['verdict']
            if not gated and shown not in ('new', 'no reference'):
                shown = f'({shown})'
            rows.append(dict(test=test, name=name, unit=unit, gated=gated, verdict=shown, ref_median=verdict.get('ref_median'),
                             tip_median=verdict.get('tip_median'), ratio=verdict.get('ratio'), thr=verdict.get('thr'), n=verdict.get('n', 0),
                             agree=verdict.get('agree', ''), tip_target=target_status(meta, verdict.get('tip_median')) if gated else None,
                             ref_target=target_status(meta, verdict.get('ref_median')) if gated else None, target=meta.get('target'),
                             cls=cls, reason=verdict.get('reason', ''), spread=verdict.get('spread'), flagged=verdict.get('flagged', False),
                             renamed_from=ref_name))
        paired = set(renames.values())
        for name in sorted(ref_names - set(entry['meta']) - paired):
            rows.append(dict(test=test, name=name, unit='', gated=False, verdict='gone', ref_median=None, tip_median=None, ratio=None,
                             thr=None, n=0, agree='', tip_target=None, ref_target=None, target=None, cls='', reason='a figure the tip lacks'))
            if is_gated((entry.get('ref_meta') or {}).get(name) or {}):
                gone_gated.append((test, name))
    # A gated figure of a test the tip lacks that the tip now reports as a new figure elsewhere: moved, not judged.
    new_gated = {r['name'] for r in rows if r['verdict'] == 'new' and r['gated']}
    unpaired += [f'{test}: {name} gone, reported as new elsewhere' for test, name in gone_gated
                 if results['tests'].get(test, {}).get('side') == 'gone' and name in new_gated]
    # --perf-accept: a gated figure the branch is knowingly slower in. Only SLOWER becomes accepted; every other verdict,
    # a reported figure's (SLOWER) among them, stays as it is.
    used = set()
    for r in rows:
        hits = [p for p in patterns if accept_matches(p, r['test'], r['name'])] if r['verdict'] == 'SLOWER' else []
        if hits:
            r['verdict'], r['reason'] = 'accepted', f'--perf-accept {hits[0]}'
            used.update(hits)
    rows.sort(key=lambda r: (SEVERITY.get(r['verdict'], 11), r['test'], r['name']))
    slower = [r for r in rows if r['verdict'] == 'SLOWER']
    accepted = [r for r in rows if r['verdict'] == 'accepted']
    warned = [r for r in rows if r['verdict'] == 'slower?']
    faster = [r for r in rows if r['verdict'].strip('()').startswith('faster') and r['gated']]
    judged_rows = [r for r in rows if r['n'] > 0]
    not_judged = sum(1 for r in rows if r['gated'] and r['verdict'] in ('new', 'no reference')) + len(gone_gated)
    pairs = [p for entry in results['tests'].values() for p in entry['pairs']]
    busy = sum(1 for p in pairs if (p.get('info') or {}).get('busy'))
    too_busy = bool(pairs) and busy > BUSY_SHARE_LIMIT * len(pairs)
    if failures:
        code = 1
    elif not judged_rows or too_busy:
        code = 2
    elif slower:
        code = 1    # confirmed, even when the deadline then cut the plan short
    elif results.get('incomplete') or unpaired:
        code = 2
    else:
        code = 0
    targets = [r for r in rows if r['gated'] and r['tip_target']]
    tip_met = sum(1 for r in targets if r['tip_target'] == 'met')
    ref_met = sum(1 for r in targets if r['ref_target'] == 'met')
    parts = []
    if failures:
        parts.append(f'{len(failures)} tip test(s) failed ({failures[0]})')
    names = ', '.join(f'{r["name"]} {100.0 * (r["ratio"] - 1.0):+.0f}%' for r in slower[:3])
    parts.append(f'{len(slower)} slower' + (f' ({names}{", ..." if len(slower) > 3 else ""})' if slower else ''))
    if patterns:
        names = ', '.join(f'{r["name"]} {100.0 * (r["ratio"] - 1.0):+.0f}%' for r in accepted[:3])
        parts.append(f'{len(accepted)} accepted' + (f' ({names}{", ..." if len(accepted) > 3 else ""})' if accepted else ''))
        parts += [f'unused --perf-accept {p}' for p in patterns if p not in used]
    parts.append(f'{len(warned)} warned')
    parts.append(f'{len(faster)} faster')
    if not_judged:
        parts.append(f'{not_judged} gated figure(s) not judged (new, gone or no reference)')
    if renamed_tests:
        parts.append(f'{len(renamed_tests)} renamed test(s) paired')
    if broken:
        parts.append(f'{len(broken)} reference test(s) broken')
    parts.append(f'targets {tip_met}/{len(targets)} met (ref {ref_met})')
    if busy:
        parts.append(f'{busy} of {len(pairs)} pairs ran busy')
    if results.get('incomplete'):
        parts.append(f'not judged: {results["incomplete"]}')
    elif not judged_rows:
        parts.append('not judged: no figure was measured on both sides')
    elif too_busy and not failures:
        parts.append(f'not judged: machine busy (more than {100 * BUSY_SHARE_LIMIT:.0f}% of the pairs)')
    elif unpaired and not failures and not slower:
        parts.append(f'not judged: gated figure(s) renamed or moved beyond pairing ({unpaired[0]}{"; ..." if len(unpaired) > 1 else ""}); '
                     f'--perf-ref=<a commit with the new names> judges what follows it')
    reference = results.get('reference', {})
    shown = reference.get('short', '?')
    if reference.get('sha') and reference.get('sha') == results.get('tip', {}).get('sha'):
        shown += f' ({reference.get("why", "the tip itself")})'
    minutes = results.get('measure_seconds')
    summary = f'vs {shown}: ' + ', '.join(parts) + (f'; {minutes / 60.0:.1f} min' if minutes else '')
    return rows, failures + broken + [f'possible rename: {u}' for u in unpaired], code, summary


def short_test(test):
    suite, _, name = test.partition('.')
    name = name.replace('DISABLED_', '')
    return f'{suite}.{name}' if len(suite) + len(name) < 60 else f'{suite[:20]}.{name[:39]}'


def format_value(value):
    if value is None or not isinstance(value, (int, float)) or not math.isfinite(value):
        return '-'
    return f'{value:.4g}' if abs(value) < 1000 else f'{value:.1f}'


def format_table(rows):
    lines = [f'{"Test":<60} {"Figure":<44} {"unit":<6} {"ref med":>10} {"tip med":>10} {"ratio":>6} {"thr":>6} {"n":>3} '
             f'{"agree":>6}  {"verdict":<22} target (tip)']
    for r in rows:
        target = ''
        if r.get('tip_target'):
            target = f'{format_value(r["target"])} {r["tip_target"]}'
            if r.get('ref_target') and r['ref_target'] != r['tip_target']:
                target += f' (ref {r["ref_target"]})'
        verdict = r['verdict'] + (f' [{r["reason"]}]' if r.get('reason') and r['verdict'] not in ('ok', '(ok)') else '')
        if r.get('renamed_from'):
            verdict += f' [was {r["renamed_from"]}]'
        lines.append(f'{short_test(r["test"]):<60} {r["name"][:44]:<44} {r["unit"][:6]:<6} {format_value(r["ref_median"]):>10} '
                     f'{format_value(r["tip_median"]):>10} {format_value(r["ratio"]) if r["ratio"] else "-":>6} '
                     f'{format_value(r["thr"]) if r["thr"] is not None else "-":>6} {r["n"]:>3} {r["agree"]:>6}  {verdict:<22} {target}')
    return lines


def calibration(results):
    """Per class: the 95th percentile and maximum of |ln Q| and of S over an A/A run's figures, the screening flags,
    and each figure's noise floor: the robust spread of its log ratios over its quiet pairs, when there are at least
    NOISE_MIN_PAIRS of them (a MAD of three or four values says little)."""
    per_class, floors, flags = {}, {}, 0
    for test, entry in results['tests'].items():
        for name, meta in entry.get('meta', {}).items():
            pairs = figure_pairs(entry, name)
            if not pairs:
                continue
            ref_values = [r for r, _, _ in pairs]
            cls = figure_class(name, meta.get('unit', ''), entry['class'], _median(ref_values))
            verdict = judge(pairs, meta.get('unit', ''), meta.get('better', 'lower'), cls)
            flags += 1 if verdict['flagged'] else 0
            item = per_class.setdefault(cls, {'q': [], 's': []})
            item['q'].append(abs(math.log(verdict['ratio'])))
            if verdict['n'] >= 3:
                item['s'].append(verdict['spread'])
            quiet = figure_pairs(entry, name, quiet_only=True)
            if len(quiet) >= NOISE_MIN_PAIRS:
                floors[f'{test}|{name}'] = round(judge(quiet, meta.get('unit', ''), meta.get('better', 'lower'), cls)['spread'], 4)
    summary = {}
    for cls, item in per_class.items():
        def p95(values):
            ordered = sorted(values)
            return ordered[min(len(ordered) - 1, int(math.ceil(0.95 * len(ordered))) - 1)] if ordered else None
        summary[cls] = {'figures': len(item['q']), 'abs_lnq_p95': p95(item['q']), 'abs_lnq_max': max(item['q']) if item['q'] else None,
                        's_p95': p95(item['s']), 's_max': max(item['s']) if item['s'] else None}
    return summary, floors, flags


def load_noise(path=NOISE_FILE):
    try:
        data = json.loads(Path(path).read_text(encoding='utf-8'))
        return {k: float(v) for k, v in data.get('figures', {}).items()}
    except (OSError, ValueError, AttributeError, TypeError):
        return {}


def merge_noise(data, floors, source):
    """RelativePerfNoise.json's data with one more A/A run's floors: every run's value is kept per figure ('samples')
    and a figure's floor is their median, so one loaded run cannot raise a floor for good."""
    data = data if isinstance(data, dict) else {}
    samples = {k: list(v) for k, v in (data.get('samples') or {}).items() if isinstance(v, list)}
    for key, value in floors.items():
        samples.setdefault(key, []).append(value)
    sources = list(data.get('sources') or []) + [source]
    return {'version': 2, 'about': NOISE_ABOUT, 'sources': sources,
            'figures': {k: round(_median(v), 4) for k, v in sorted(samples.items())},
            'samples': dict(sorted(samples.items()))}


NOISE_ABOUT = ('Each figure\'s noise floor for RelativePerf.py: the robust spread (1.4826 MAD) of its log ratios over '
               f'n >= {NOISE_MIN_PAIRS} quiet pairs of an A/A run (--aa writes noise.json; copy it here), the median '
               'over the runs in samples. A floor widens a figure\'s threshold up to +50% and no further.')


# ---------------------------------------------------------------------------------------------------------
# git and the reference

def git(cwd, *arguments, check=True):
    result = subprocess.run(['git', '-C', str(cwd), *arguments], stdin=subprocess.DEVNULL, capture_output=True,
                            creationflags=_no_window())
    if check and result.returncode != 0:
        raise NotJudged(f'git {" ".join(arguments)} failed: {result.stderr.decode("utf-8", errors="replace").strip()[:300]}')
    return result.stdout.decode('utf-8', errors='replace').strip() if result.returncode == 0 else None


SOURCE_SUFFIXES = ('.h', '.hpp', '.cpp', '.inl', '.c', '.lua', '.ixx')

# The files of a tree whose change a Release build of Core-Test.exe compiles or links (Premake/Projects/core-test.lua
# and core.lua): Core's and Core-Test's C and C++ files, the third-party code built with them, and the part of AssetTool
# that Core-Test compiles (its headers, which the tests include, and CommandletContext.cpp). Not Premake's scripts, the
# Editor, AssetTool's verbs, the Launcher or the templates: a change there leaves Core-Test.exe as it is.
CORE_TEST_INPUTS = ('Core/*', 'Core-Test/*', 'ThirdParty/*', 'AssetTool/Source/*.h', 'AssetTool/Source/CommandletContext.cpp')
CPP_SUFFIXES = tuple(suffix for suffix in SOURCE_SUFFIXES if suffix != '.lua')


def is_dirty(tree):
    """Whether the tree holds changes a build would judge: tracked changes, or untracked source files (Premake adds
    sources by glob). A stray untracked note or log does not count: it would turn main's nightly into an A/A run."""
    if git(tree, 'status', '--porcelain', '--untracked-files=no'):
        return True
    untracked = (git(tree, 'ls-files', '--others', '--exclude-standard', check=False) or '').splitlines()
    return any(Path(path.strip().strip('"')).suffix.lower() in SOURCE_SUFFIXES for path in untracked)


def choose_reference(tree, main='main', perf_ref=None, dirty=None):
    """(sha, why) of the reference commit (see --perf-ref). Raises NotJudged when there is none."""
    if perf_ref:
        sha = git(tree, 'rev-parse', '--verify', '--quiet', f'{perf_ref}^{{commit}}', check=False)
        if not sha:
            raise NotJudged(f'--perf-ref={perf_ref} names no commit')
        return sha, '--perf-ref'
    main_sha = git(tree, 'rev-parse', '--verify', '--quiet', f'{main}^{{commit}}', check=False)
    if not main_sha:
        raise NotJudged(f'no branch {main} to compare with (--main)')
    head = git(tree, 'rev-parse', 'HEAD')
    dirty = is_dirty(tree) if dirty is None else dirty
    first_parent_line = (git(tree, 'rev-list', '--first-parent', main_sha, check=False) or '').split()
    on_main = head == main_sha or head in first_parent_line
    if not on_main:
        base = git(tree, 'merge-base', 'HEAD', main_sha, check=False)
        if not base:
            raise NotJudged(f'HEAD has no merge-base with {main}')
        if base != head:
            return base, f'merge-base with {main}'
    if dirty:
        return head, 'HEAD: uncommitted changes judged'
    parent = git(tree, 'rev-parse', '--verify', '--quiet', 'HEAD^1', check=False)
    if not parent:
        raise NotJudged('HEAD is a root commit: no first parent to compare with')
    return parent, f'first parent of {"main " if on_main else ""}{head[:7]}'


def main_checkout(tree):
    common = git(tree, 'rev-parse', '--path-format=absolute', '--git-common-dir')
    return Path(common).parent


def read_generation_options(tree):
    """The tip's msvc, precision and nopch options (Local/GenerationOptions.ini) - not thirdparty (a reference has no
    prebuilt archive) and not fatal-warnings (an older commit may warn about what today's compiler finds)."""
    options = {}
    try:
        text = (Path(tree) / 'Local' / 'GenerationOptions.ini').read_text(encoding='utf-8')
    except OSError:
        return options
    section = None
    for line in text.splitlines():
        line = line.strip()
        if line.startswith('[') and line.endswith(']'):
            section = line[1:-1]
        elif section == 'Options' and '=' in line:
            name, _, value = line.partition('=')
            if name.strip() in ('msvc', 'precision', 'nopch'):
                options[name.strip()] = value.strip()
    return options


def generation_options_text(options):
    lines = ['[Options]', 'thirdparty=source', 'fatal-warnings=off'] + [f'{k}={v}' for k, v in sorted(options.items())]
    return '\n'.join(lines) + '\n'


def write_generation_options(tree, options):
    path = Path(tree) / 'Local' / 'GenerationOptions.ini'
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(generation_options_text(options), encoding='utf-8')


def vc_tools_version(options):
    """The MSVC toolset a build with these options uses: the msvc option (Premake's toolsversion), else Visual Studio's
    default (VC/Auxiliary/Build/Microsoft.VCToolsVersion.default.txt), else '?'."""
    if options.get('msvc'):
        return options['msvc']
    try:
        vswhere = Path(os.environ.get('ProgramFiles(x86)', r'C:\Program Files (x86)')) / 'Microsoft Visual Studio' / 'Installer' / 'vswhere.exe'
        result = subprocess.run([str(vswhere), '-utf8', '-latest', '-products', '*', '-version', '[17.0,18.0)', '-property', 'installationPath'],
                                capture_output=True, creationflags=_no_window(), timeout=60)
        lines = result.stdout.decode('utf-8', errors='replace').splitlines()
        if lines:
            default = Path(lines[0].strip()) / 'VC' / 'Auxiliary' / 'Build' / 'Microsoft.VCToolsVersion.default.txt'
            return default.read_text(encoding='utf-8').strip() or '?'
    except (OSError, subprocess.SubprocessError):
        pass
    return '?'


def build_key(options, toolset):
    """The reference cache's key besides the commit: the generation options written and the toolset."""
    return hashlib.sha256((generation_options_text(options) + '\ntoolset=' + toolset).encode('utf-8')).hexdigest()[:10]


def engine_tree_of(exe):
    """The engine tree an executable runs in: the nearest directory above it that holds FRT.bat."""
    for parent in Path(exe).resolve().parents:
        if (parent / 'FRT.bat').exists():
            return parent
    raise NotJudged(f'{exe} is not inside an engine tree (no FRT.bat above it)')


RELEASE_BINARY = re.compile(r'^(?!.*-(Debug|Development)(-|\.)).*\.(exe|dll)$', re.IGNORECASE)


def release_binaries(binaries):
    """The files a Release Core-Test.exe loads from Binaries/Win64: itself, the DLLs of no other build, D3D12/."""
    files = [p for p in Path(binaries).iterdir() if p.is_file() and RELEASE_BINARY.match(p.name)]
    if (Path(binaries) / 'D3D12').is_dir():
        files += [p for p in (Path(binaries) / 'D3D12').rglob('*') if p.is_file()]
    return files


# ---------------------------------------------------------------------------------------------------------
# Windows: CPU sets, load, processes

def _no_window():
    return getattr(subprocess, 'CREATE_NO_WINDOW', 0)


def parse_cpus(text, machine_mask):
    """(mask or None for all, description) of --cpus; auto is resolved by the caller. Raises NotJudged."""
    text = text.strip()
    if text == 'all':
        return None, 'all (not pinned)'
    try:
        if text.lower().startswith('0x'):
            mask = int(text, 16)
        else:
            mask = 0
            for part in text.split(','):
                low, _, high = part.strip().partition('-')
                for cpu in range(int(low), int(high or low) + 1):
                    mask |= 1 << cpu
    except ValueError:
        raise NotJudged(f'--cpus={text}: not auto, all, a hex mask or a list such as 0-15,32-47')
    if mask == 0:
        raise NotJudged(f'--cpus={text}: no CPU')
    if mask & ~machine_mask:
        raise NotJudged(f'--cpus={text} names CPUs this machine lacks (it has {machine_mask:#x})')
    return mask, f'{mask:#x}'


def choose_auto(cores, caches, machine_mask):
    """(mask or None, description) for --cpus=auto. Cores: [(mask, efficiency class)]; caches: the L3s [(mask, bytes)]."""
    if not cores:
        return None, 'all (topology unknown)'
    classes = {c for _, c in cores}
    if len(caches) <= 1 and len(classes) <= 1:
        return None, 'all (one L3, one core class)'
    group = max(caches, key=lambda c: (c[1], -c[0])) if caches else (machine_mask, 0)
    inside = [(m, c) for m, c in cores if m & group[0]]
    best = max(c for _, c in inside) if inside else 0
    mask = 0
    for m, c in inside:
        if c == best:
            mask |= m
    mask &= machine_mask
    if mask == machine_mask:
        return None, 'all (the largest L3 and its fastest cores are every CPU)'
    logical = bin(mask).count('1')
    return mask, f'{mask:#x} (auto: L3 {group[1] // 1048576} MB, {logical} logical, efficiency class {best})'


def read_topology():
    """(cores [(mask, efficiency class)], L3s [(mask, bytes)]) of processor group 0, or ([], []) when unknown."""
    if sys.platform != 'win32':
        return [], []
    kernel = ctypes.windll.kernel32
    size = ctypes.c_ulong(0)
    kernel.GetLogicalProcessorInformationEx(0xFFFF, None, ctypes.byref(size))
    buffer = ctypes.create_string_buffer(size.value)
    if not kernel.GetLogicalProcessorInformationEx(0xFFFF, buffer, ctypes.byref(size)):
        return [], []
    data = buffer.raw[:size.value]
    cores, caches, offset = [], [], 0
    while offset + 8 <= len(data):
        relation, record = int.from_bytes(data[offset:offset + 4], 'little'), int.from_bytes(data[offset + 4:offset + 8], 'little')
        if record <= 0:
            break
        body = data[offset + 8:offset + record]
        if relation == 0 and len(body) >= 40:   # RelationProcessorCore: Flags, EfficiencyClass, ..., GROUP_AFFINITY at 24
            mask, group = int.from_bytes(body[24:32], 'little'), int.from_bytes(body[32:34], 'little')
            if group == 0:
                cores.append((mask, body[1]))
        elif relation == 2 and len(body) >= 42:  # RelationCache: Level, ..., CacheSize at 4, Type at 8, GROUP_AFFINITY at 32
            level, cache_bytes = body[0], int.from_bytes(body[4:8], 'little')
            mask, group = int.from_bytes(body[32:40], 'little'), int.from_bytes(body[40:42], 'little')
            if level == 3 and group == 0:
                caches.append((mask, cache_bytes))
        offset += record
    return cores, caches


def machine_mask():
    if sys.platform != 'win32':
        return (1 << (os.cpu_count() or 1)) - 1
    process, system = ctypes.c_size_t(0), ctypes.c_size_t(0)
    kernel = ctypes.windll.kernel32
    kernel.GetCurrentProcess.restype = ctypes.c_void_p
    kernel.GetProcessAffinityMask(ctypes.c_void_p(kernel.GetCurrentProcess()), ctypes.byref(process), ctypes.byref(system))
    return system.value or ((1 << min(64, os.cpu_count() or 1)) - 1)


def pin_self(mask):
    if mask is None or sys.platform != 'win32':
        return True
    kernel = ctypes.windll.kernel32
    kernel.GetCurrentProcess.restype = ctypes.c_void_p
    return bool(kernel.SetProcessAffinityMask(ctypes.c_void_p(kernel.GetCurrentProcess()), ctypes.c_size_t(mask)))


def cpu_times():
    """[(idle, total)] in 100 ns units per logical CPU of group 0 (NtQuerySystemInformation), or None."""
    if sys.platform != 'win32':
        return None
    count = min(64, os.cpu_count() or 1)
    buffer = ctypes.create_string_buffer(48 * count)
    returned = ctypes.c_ulong(0)
    if ctypes.windll.ntdll.NtQuerySystemInformation(8, buffer, 48 * count, ctypes.byref(returned)) != 0:
        return None
    times = []
    for cpu in range(returned.value // 48):
        idle, kernel, user = (int.from_bytes(buffer.raw[cpu * 48 + 8 * i:cpu * 48 + 8 * i + 8], 'little', signed=True) for i in range(3))
        times.append((idle, kernel + user))   # kernel time includes idle time
    return times


def busy_share(mask, seconds=QUIET_SAMPLE):
    """(mean, max) busy share of the CPUs in Mask (None: all) over Seconds."""
    before = cpu_times()
    time.sleep(seconds)
    after = cpu_times()
    if not before or not after:
        return 0.0, 0.0
    shares = []
    for cpu, ((i0, t0), (i1, t1)) in enumerate(zip(before, after)):
        if mask is not None and not (mask >> cpu) & 1:
            continue
        total = t1 - t0
        shares.append(0.0 if total <= 0 else max(0.0, min(1.0, 1.0 - (i1 - i0) / total)))
    return (sum(shares) / len(shares), max(shares)) if shares else (0.0, 0.0)


class _ProcessEntry(ctypes.Structure):
    _fields_ = [('dwSize', ctypes.c_ulong), ('cntUsage', ctypes.c_ulong), ('th32ProcessID', ctypes.c_ulong),
                ('th32DefaultHeapID', ctypes.c_size_t), ('th32ModuleID', ctypes.c_ulong), ('cntThreads', ctypes.c_ulong),
                ('th32ParentProcessID', ctypes.c_ulong), ('pcPriClassBase', ctypes.c_long), ('dwFlags', ctypes.c_ulong),
                ('szExeFile', ctypes.c_wchar * 260)]


def process_list():
    """[(pid, parent pid, exe name)] of every process (Toolhelp), or [] when unknown."""
    if sys.platform != 'win32':
        return []
    kernel = ctypes.windll.kernel32
    kernel.CreateToolhelp32Snapshot.restype = ctypes.c_void_p
    snapshot = kernel.CreateToolhelp32Snapshot(2, 0)
    if not snapshot or snapshot == ctypes.c_void_p(-1).value:
        return []
    processes = []
    try:
        entry = _ProcessEntry()
        entry.dwSize = ctypes.sizeof(_ProcessEntry)
        ok = kernel.Process32FirstW(ctypes.c_void_p(snapshot), ctypes.byref(entry))
        while ok:
            processes.append((entry.th32ProcessID, entry.th32ParentProcessID, entry.szExeFile))
            ok = kernel.Process32NextW(ctypes.c_void_p(snapshot), ctypes.byref(entry))
    finally:
        kernel.CloseHandle(ctypes.c_void_p(snapshot))
    return processes


def process_created(pid):
    """A process's creation time (100 ns units since 1601, GetProcessTimes), or None when it cannot be read (gone,
    protected, the system's own processes, not Windows)."""
    if sys.platform != 'win32' or pid <= 0:
        return None
    kernel = ctypes.windll.kernel32
    kernel.OpenProcess.restype = ctypes.c_void_p
    handle = kernel.OpenProcess(0x1000, False, pid)    # PROCESS_QUERY_LIMITED_INFORMATION
    if not handle:
        return None
    try:
        created, exited, in_kernel, in_user = (ctypes.c_ulonglong(0) for _ in range(4))
        if not kernel.GetProcessTimes(ctypes.c_void_p(handle), ctypes.byref(created), ctypes.byref(exited), ctypes.byref(in_kernel),
                                      ctypes.byref(in_user)):
            return None
        return created.value or None
    finally:
        kernel.CloseHandle(ctypes.c_void_p(handle))


def ancestors(table, pid, created=process_created):
    """The PIDs above process Pid in a process table [(pid, parent pid, name)], its parent first: under FRT.bat
    verify, Verify.py, the shell premake5.exe started it with, premake5.exe itself (FRT.bat), and the shells above.
    Created(pid) gives a creation time or None (unknown, trusted). A real ancestor is older than every process below
    it: a recorded parent created after the youngest known process below it is another process that took a dead
    parent's PID, and the chain ends there. A cycle in the recorded parents ends it too."""
    parent_of = {p: parent for p, parent, _ in table}
    chain, seen = [], {pid}
    bound = created(pid) if created else None
    child = pid
    while True:
        parent = parent_of.get(child)
        if parent is None or parent in seen or parent not in parent_of:    # a cycle, or a parent that is gone
            return chain
        born = created(parent) if created else None
        if born is not None and bound is not None and born > bound:
            return chain
        chain.append(parent)
        seen.add(parent)
        child, bound = parent, (born if born is not None else bound)


def own_process_tree(table, pid, created=process_created):
    """The PIDs of process Pid's own tree in a process table [(pid, parent pid, name)]: Pid, its ancestors (see
    ancestors) and its descendants. A recorded child created before its parent took the PID of an earlier process and
    is not one; unknown creation times are trusted; a cycle in the recorded parents ends the walk."""
    own = {pid, *ancestors(table, pid, created)}
    children = {}
    for p, parent, _ in table:
        if p != parent:
            children.setdefault(parent, []).append(p)
    stack = [(pid, created(pid) if created else None)]
    while stack:
        parent, born = stack.pop()
        for child in children.get(parent, ()):
            if child in own:
                continue
            child_born = created(child) if created else None
            if child_born is not None and born is not None and child_born < born:
                continue
            own.add(child)
            stack.append((child, child_born if child_born is not None else born))
    return own


def foreign_processes(pid=None, table=None, created=None):
    """The names of the builds, tests and engine processes of others running now (FOREIGN_PROCESSES): those outside
    the own process tree (own_process_tree) of Pid (default: this driver), read from one snapshot: Table, whose
    creation times Created(pid) gives (None: none known), or by default the live process_list() with process_created.
    The driver's ancestors are never foreign - under FRT.bat verify --nightly, FRT.bat's premake5.exe waits for
    Verify.py, which waits for the driver, for the whole run - nor are the processes it starts. Another session's
    premake5, cl, link, lib, Core-Test and the rest are."""
    if table is None:
        table, created = process_list(), process_created
    own = own_process_tree(table, os.getpid() if pid is None else pid, created)
    return sorted({name for p, _, name in table if p not in own and FOREIGN_PROCESSES.match(name)})


def another_drivers_lock(line, own):
    """Whether GpuRun.lock's Line is another RelativePerf.py driver's (its JSON names its PID; for GpuRun.lock its
    'what' starts with RelativePerf.py) for a PID outside Own, this driver's own process tree: then --lock-held's
    caller cannot hold it - another driver is measuring, or one died holding it. Any other line (GpuRun.py's text, a
    session's own) is taken for the caller's, as --lock-held says."""
    try:
        data = json.loads(line)
    except (TypeError, ValueError):
        return False
    return (isinstance(data, dict) and isinstance(data.get('pid'), int) and str(data.get('what', '')).startswith('RelativePerf.py')
            and data['pid'] not in own)


def pid_alive(pid):
    if sys.platform != 'win32':
        try:
            os.kill(pid, 0)
            return True
        except OSError:
            return False
    kernel = ctypes.windll.kernel32
    kernel.OpenProcess.restype = ctypes.c_void_p
    handle = kernel.OpenProcess(0x1000, False, pid)
    if not handle:
        return False
    code = ctypes.c_ulong(0)
    kernel.GetExitCodeProcess(ctypes.c_void_p(handle), ctypes.byref(code))
    kernel.CloseHandle(ctypes.c_void_p(handle))
    return code.value == 259


def kill_tree(process):
    subprocess.run(['taskkill', '/T', '/F', '/PID', str(process.pid)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                   creationflags=_no_window())


def remove_file(path, wait=LOCK_BUSY):
    """Deletes a file, retrying while another process (Defender, an indexer) holds it open; NotJudged past Wait."""
    deadline = time.monotonic() + wait
    while True:
        try:
            Path(path).unlink()
            return
        except FileNotFoundError:
            return
        except OSError as error:
            if time.monotonic() > deadline:
                raise NotJudged(f'cannot delete {path}: {error}')
            time.sleep(0.5)


def remove_tree(path):
    def make_writable_and_retry(function, failed, *_):
        try:
            os.chmod(failed, stat.S_IWRITE)
            function(failed)
        except OSError:
            pass
    if Path(path).exists():
        if sys.version_info >= (3, 12):
            shutil.rmtree(path, onexc=make_writable_and_retry)
        else:
            shutil.rmtree(path, onerror=make_writable_and_retry)


# ---------------------------------------------------------------------------------------------------------
# Locks

class Lock:
    """A lock file taken by exclusive create (GpuRun.py's protocol): while held, its modification time is refreshed
    every LOCK_REFRESH seconds, and release deletes it only while it still holds the line this run wrote. Waits up to
    Wait seconds while another live process holds it; a lock whose recorded PID is gone is removed (when it records
    one); a file Windows is still deleting is retried for LOCK_BUSY seconds."""

    def __init__(self, path, what, say=print, refresh=LOCK_REFRESH):
        self.path, self.what, self.say, self.held = Path(path), what, say, False
        self.line = None
        self.refresh = refresh
        self._stop = threading.Event()
        self._refresher = None

    def acquire(self, wait=LOCK_WAIT):
        self.path.parent.mkdir(parents=True, exist_ok=True)
        start, reported, busy_since = time.monotonic(), False, None
        while True:
            try:
                fd = os.open(self.path, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
                line = json.dumps({'pid': os.getpid(), 'since': datetime.datetime.now().isoformat(timespec='seconds'), 'what': self.what})
                with os.fdopen(fd, 'w', encoding='utf-8') as f:
                    f.write(line + '\n')
                self.line, self.held = line, True
                self._start_refresher()
                return
            except PermissionError as error:
                # Windows refuses to create a file that is still being deleted: try again in a moment.
                busy_since = busy_since or time.monotonic()
                if time.monotonic() - busy_since > LOCK_BUSY:
                    raise NotJudged(f'cannot create {self.path}: {error}')
                time.sleep(1.0)
                continue
            except FileExistsError:
                busy_since = None
                holder = self._holder()
                pid = holder.get('pid') if isinstance(holder, dict) else None
                if isinstance(pid, int) and not pid_alive(pid):
                    self.say(f'[perf] removing the stale lock {self.path} (PID {pid} is gone)')
                    try:
                        self.path.unlink()
                    except OSError:
                        pass
                    continue
                if time.monotonic() - start > wait:
                    raise NotJudged(f'{self.path} held by {holder or "another process"} for more than {wait / 60:.0f} min')
                if not reported:
                    self.say(f'[perf] waiting for {self.path} (held by {holder or "another process"})', )
                    reported = True
                time.sleep(15)

    def _holder(self):
        try:
            text = self.path.read_text(encoding='utf-8', errors='replace').strip()
        except OSError:
            return None
        try:
            return json.loads(text.splitlines()[0]) if text else None
        except ValueError:
            return text[:120]

    def owns(self):
        try:
            text = self.path.read_text(encoding='utf-8', errors='replace').strip()
        except OSError:
            return False
        return self.line is not None and text.splitlines()[:1] == [self.line]

    def _start_refresher(self):
        self._stop.clear()

        def refresh():
            while not self._stop.wait(self.refresh):
                try:
                    if self.owns():
                        os.utime(self.path)
                except OSError:
                    pass    # the next round tries again; the lock only looks older meanwhile

        self._refresher = threading.Thread(target=refresh, name=f'lock-refresh {self.path.name}', daemon=True)
        self._refresher.start()

    def release(self):
        if not self.held:
            return
        self.held = False
        self._stop.set()
        if self._refresher is not None:
            self._refresher.join(timeout=10.0)
            self._refresher = None
        if not self.owns():
            self.say(f'[perf] {self.path} no longer holds this run\'s line: left alone')
            return
        deadline = time.monotonic() + LOCK_BUSY
        while True:
            try:
                self.path.unlink()
                return
            except FileNotFoundError:
                return
            except OSError:
                if time.monotonic() > deadline:
                    self.say(f'[perf] could not delete {self.path}')
                    return
                time.sleep(0.5)


def lock_holder(path, limit=200, wait=0.0):
    """The first line of a lock file (cut at Limit characters), or None when there is none. A file that cannot be read
    (Windows refuses to open one that is being deleted) or is empty (just created, its line not yet written) is read
    again for up to Wait seconds, then is '(unreadable)' or '(empty)'."""
    deadline = time.monotonic() + wait
    while True:
        try:
            text = Path(path).read_text(encoding='utf-8', errors='replace').strip()
        except FileNotFoundError:
            return None
        except OSError:
            text = None
        if text or time.monotonic() >= deadline:
            break
        time.sleep(0.5)
    if text is None:
        return '(unreadable)'
    return text.splitlines()[0][:limit] if text else '(empty)'


def lock_held_by_caller(path, own, say=print, wait=LOCK_BUSY):
    """--lock-held: whether GpuRun.lock (Path), read once (lock_holder, Wait), is the caller's. Not when it does not
    exist - a caller that holds no lock, such as a hand-run verify --nightly - nor when it is another RelativePerf.py
    driver's for a PID outside Own, this driver's own process tree (another_drivers_lock): then the driver takes it
    itself, after that driver or at once when its process is gone. Any other line is the caller's. Says which."""
    line = lock_holder(path, limit=None, wait=wait)
    if line is None:
        say(f'[perf] --lock-held, but {path} does not exist: taking it')
        return False
    shown = line[:200]
    if another_drivers_lock(line, own):
        say(f'[perf] --lock-held, but {path} is another driver\'s ({shown}): taking it after that one')
        return False
    say(f'[perf] the machine: {path} held by the caller ({shown})')
    return True


# ---------------------------------------------------------------------------------------------------------
# Builds

def msbuild_exe():
    vswhere = Path(os.environ.get('ProgramFiles(x86)', r'C:\Program Files (x86)')) / 'Microsoft Visual Studio' / 'Installer' / 'vswhere.exe'
    if not vswhere.exists():
        raise NotJudged('no vswhere.exe: no Visual Studio 2022 to build with')
    result = subprocess.run([str(vswhere), '-utf8', '-latest', '-products', '*', '-version', '[17.0,18.0)', '-requires',
                             'Microsoft.Component.MSBuild', 'Microsoft.VisualStudio.Component.VC.Tools.x86.x64', '-property',
                             'installationPath'], capture_output=True, creationflags=_no_window())
    lines = result.stdout.decode('utf-8', errors='replace').splitlines()
    exe = Path(lines[0].strip()) / 'MSBuild' / 'Current' / 'Bin' / 'amd64' / 'MSBuild.exe' if lines else None
    if not exe or not exe.exists():
        raise NotJudged('no Visual Studio 2022 with MSBuild and the v143 C++ toolset found (vswhere)')
    return exe


def run_logged(command, log, cwd, env, timeout):
    """(exit code or None when killed after Timeout, seconds); output appended to Log."""
    start = time.monotonic()
    with open(log, 'ab') as out:
        out.write(f'$ {subprocess.list2cmdline([str(c) for c in command])}\n'.encode('utf-8'))
        out.flush()
        process = subprocess.Popen([str(c) for c in command], cwd=cwd, env=env, stdin=subprocess.DEVNULL, stdout=out,
                                   stderr=subprocess.STDOUT, creationflags=_no_window())
        try:
            code = process.wait(timeout=max(1.0, timeout))
        except subprocess.TimeoutExpired:
            kill_tree(process)
            process.wait()
            code = None
        seconds = time.monotonic() - start
        out.write(f'# exit code {code} after {seconds:.1f} s\n\n'.encode('utf-8'))
    return code, seconds


def build_core_test(tree, log, env, flaky, deadline, say):
    """FRT.bat generate in Tree, then MSBuild of its Core-Test target in Release (FLAKY_COMPILER retried). Seconds."""
    start = time.monotonic()
    code, _ = run_logged([Path(tree) / 'FRT.bat', 'generate'], log, tree, env, max(60.0, deadline - time.monotonic()))
    if code != 0:
        raise NotJudged(f'FRT.bat generate failed in {tree} (log: {log})')
    exe = msbuild_exe()
    command = [exe, 'FRTEngine2.sln', '-t:Core-Test', '-p:Configuration=Release-Default', '-p:Platform=Win64', '-m', '-nr:false',
               '-nologo', '-v:minimal']
    for attempt in range(BUILD_ATTEMPTS):
        since = Path(log).stat().st_size
        code, _ = run_logged(command, log, tree, env, deadline - time.monotonic())
        if code == 0:
            return time.monotonic() - start
        if code is None:
            raise NotJudged(f'the build in {tree} ran past the build deadline (log: {log})')
        with open(log, 'rb') as f:
            f.seek(since)
            text = f.read()
        if not flaky.search(text) or attempt + 1 == BUILD_ATTEMPTS:
            errors = [l for l in text.decode('utf-8', errors='replace').splitlines() if re.search(r'\berror\b', l)][:3]
            raise NotJudged(f'the build in {tree} failed: ' + ('; '.join(e.strip() for e in errors) or f'exit code {code}') + f' (log: {log})')
        say(f'[perf] the compiler crashed ({flaky.search(text).group(1).decode()}): building again')
    return time.monotonic() - start


def checkout_reference_tree(tree, sha, tip_tree, say):
    """Local/PerfRef/Tree checked out clean at Sha. The tree belongs to the driver: one without a working .git (a
    partial delete, its admin entry gone) is removed and added again; one not clean is checked out and cleaned again."""
    head = git(tree, 'rev-parse', 'HEAD', check=False) if (tree / '.git').exists() else None
    if head is None:
        if tree.exists():
            say(f'[perf] the reference worktree {tree} has no working .git: removing it')
            remove_tree(tree)
            if tree.exists():
                raise NotJudged(f'could not remove the broken reference worktree {tree} (a file in use?)')
        say(f'[perf] creating the reference worktree {tree} at {sha[:10]}')
        # --force also takes a path still registered for a worktree whose directory is gone (no global prune).
        git(tip_tree, 'worktree', 'add', '--detach', '--force', str(tree), sha)
        head = git(tree, 'rev-parse', 'HEAD')
    if head != sha:
        say(f'[perf] checking the reference worktree out at {sha[:10]}')
    for attempt in range(2):
        if head != sha or attempt:
            git(tree, 'checkout', '--detach', '--force', '-q', sha)
            git(tree, 'clean', '-fd', '-q')
        status = git(tree, 'status', '--porcelain')
        if not status:
            return
        if attempt == 0:
            say(f'[perf] the reference worktree is not clean ({status.splitlines()[0]}): checking it out again')
    raise NotJudged(f'the reference worktree {tree} is not clean after its checkout: {status.splitlines()[0]}')


def prune_bin_cache(bin_dir, keep=BIN_CACHE_ENTRIES, now=None):
    """Keeps the newest Keep complete cache entries; removes the others, and entries left without a manifest (a crash
    while caching) once they are an hour old."""
    now = time.time() if now is None else now
    if not bin_dir.is_dir():
        return
    complete, partial = [], []
    for entry in bin_dir.iterdir():
        if entry.is_dir():
            (complete if (entry / 'manifest.json').exists() else partial).append(entry)
    complete.sort(key=lambda p: (p / 'manifest.json').stat().st_mtime, reverse=True)
    for old in complete[keep:]:
        remove_tree(old)
    for old in partial:
        try:
            if now - old.stat().st_mtime > 3600.0:
                remove_tree(old)
        except OSError:
            continue


def prepare_reference(sha, tip_tree, main_root, out, env, flaky, deadline, say):
    """Checks Local/PerfRef/Tree out at Sha and builds (or restores) its Release Core-Test.
    (exe, tree, seconds, how, toolset)."""
    perf = Path(main_root) / 'Local' / 'PerfRef'
    tree = perf / 'Tree'
    start = time.monotonic()
    checkout_reference_tree(tree, sha, tip_tree, say)
    options = read_generation_options(tip_tree)
    toolset = vc_tools_version(options)
    key = build_key(options, toolset)
    binaries = tree / 'Binaries' / 'Win64'
    cache = perf / 'Bin' / f'{sha}-{key}'
    manifest = cache / 'manifest.json'
    if manifest.exists():
        try:
            data = json.loads(manifest.read_text(encoding='utf-8'))
            if data.get('sha') != sha or data.get('key') != key:
                raise ValueError(f'the manifest is for {data.get("sha")}-{data.get("key")}')
            for relative in data['files']:
                target = binaries / relative
                target.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(cache / relative, target)
            os.utime(manifest)
            return binaries / 'Core-Test.exe', tree, time.monotonic() - start, f'binaries of {sha[:10]} from {cache}', toolset
        except (OSError, ValueError, KeyError) as error:
            say(f'[perf] the cached binaries of {sha[:10]} are unusable ({error}): building')
    write_generation_options(tree, options)
    build_core_test(tree, out / 'build-ref.log', env, flaky, deadline, say)
    exe = binaries / 'Core-Test.exe'
    if not exe.exists():
        raise NotJudged(f'the reference build made no {exe}')
    try:
        remove_tree(cache)
        files = []
        for path in release_binaries(binaries):
            relative = path.relative_to(binaries)
            (cache / relative).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(path, cache / relative)
            files.append(relative.as_posix())
        manifest.write_text(json.dumps({'sha': sha, 'key': key, 'toolset': toolset, 'options': options, 'files': files}, indent=1),
                            encoding='utf-8')
        prune_bin_cache(perf / 'Bin')
    except OSError as error:
        say(f'[perf] could not cache the reference binaries: {error}')
    return exe, tree, time.monotonic() - start, 'built', toolset


def stale_tip_warning(exe, tree):
    """A warning when the tip's Release Core-Test.exe is older than one of its inputs in its tree (CORE_TEST_INPUTS
    with CPP_SUFFIXES, tracked, or untracked and not ignored), by modification time: a checkout writes the files it
    changes with its own time. A tracked input deleted and not yet committed counts at the time its directory last
    changed (its deletion's, or later). Not the newest commit's time, and not every source of the tree: FRT.bat verify
    --nightly builds Release just before, and after a commit made once that build was done, or a change to nothing
    Core-Test.exe is built from (Premake's scripts, the Editor, ...), MSBuild links nothing new and the executable,
    which holds the tip, stays older. Not seen: a deleted input git no longer lists (a checkout's, or a staged
    deletion). A file of those directories that Core-Test.exe does not compile (Core-Test's test game modules, a
    third-party library it does not link) can warn for nothing."""
    try:
        built = Path(exe).stat().st_mtime
    except OSError:
        return None
    newest, changed = 0.0, ''
    for name in (git(tree, 'ls-files', '-z', '--cached', '--others', '--exclude-standard', check=False) or '').split('\0'):
        if Path(name).suffix.lower() not in CPP_SUFFIXES or not any(fnmatch.fnmatchcase(name, p) for p in CORE_TEST_INPUTS):
            continue
        path, modified = Path(tree) / name, None
        while modified is None:
            try:
                modified = path.stat().st_mtime
            except OSError:    # deleted and not yet committed: when its directory changed
                if path == Path(tree) or path.parent == path:
                    break
                path = path.parent
        if modified is not None and modified > newest:
            newest, changed = modified, name if path == Path(tree) / name else f'the deletion of {name}'
    if built < newest:
        return f'{exe} is older than {changed}: it may not hold what is judged (build Release first, or drop --no-build-tip)'
    return None


# ---------------------------------------------------------------------------------------------------------
# Running the tests

class Machine:
    """Runs Core-Test processes for both sides, pinned (inherited), and pairs with the quiet check."""

    def __init__(self, sides, out, base_env, mask, say=print, busy_budget=BUSY_BUDGET, deadline=None):
        self.sides = sides          # side -> (exe, tree)
        self.out = Path(out)
        self.base_env = base_env
        self.mask = mask
        self.say = say
        self.busy_budget = busy_budget
        self.deadline = deadline    # the measuring deadline (time.monotonic), or None
        self.busy_seconds = 0.0
        self.discarded = 0
        self.first_seconds = {}
        self.counter = {}

    def list_tests(self, side, gtest_filter):
        exe, tree = self.sides[side]
        try:
            result = subprocess.run([str(exe), '--gtest_list_tests', '--gtest_also_run_disabled_tests', f'--gtest_filter={gtest_filter}'],
                                    cwd=tree, env=self.base_env, stdin=subprocess.DEVNULL, capture_output=True, creationflags=_no_window(),
                                    timeout=300)
        except subprocess.TimeoutExpired:
            raise NotJudged(f'{exe} --gtest_list_tests ran longer than 5 min')
        if result.returncode != 0:
            raise NotJudged(f'{exe} --gtest_list_tests failed (exit code {result.returncode})')
        return parse_test_listing(result.stdout.decode('utf-8', errors='replace'))

    def run(self, side, test, names_hint=None):
        exe, tree = self.sides[side]
        k = self.counter[(side, test)] = self.counter.get((side, test), 0) + 1
        stem = f'{re.sub(r"[^A-Za-z0-9_.-]+", "-", test)}-{k}'
        figures_file = self.out / 'figures' / side / f'{stem}.jsonl'
        gtest_file = self.out / 'gtest' / side / f'{stem}.json'
        log = self.out / 'logs' / side / f'{stem}.log'
        user_data = self.out / 'UserData' / side / stem
        for path in (figures_file, gtest_file, log):
            path.parent.mkdir(parents=True, exist_ok=True)
            remove_file(path)
        user_data.mkdir(parents=True, exist_ok=True)
        env = dict(self.base_env, FRT_PERF_FIGURES=str(figures_file), FRT_PERF_JUDGE='0', FRT_USER_DATA_DIR=str(user_data))
        first = self.first_seconds.get((side, test))
        timeout = FIRST_TIMEOUT if first is None else max(LATER_TIMEOUT_MIN, 10.0 * first)
        cut_by_deadline = False
        if self.deadline is not None:
            remaining = max(60.0, self.deadline - time.monotonic()) + DEADLINE_GRACE
            if remaining < timeout:
                timeout, cut_by_deadline = remaining, True
        command = [str(exe), '--gtest_brief=1', '--gtest_also_run_disabled_tests', f'--gtest_filter={test}',
                   f'--gtest_output=json:{gtest_file}']
        start = time.monotonic()
        with open(log, 'wb') as out:
            process = subprocess.Popen(command, cwd=tree, env=env, stdin=subprocess.DEVNULL, stdout=out, stderr=subprocess.STDOUT,
                                       creationflags=_no_window() | getattr(subprocess, 'ABOVE_NORMAL_PRIORITY_CLASS', 0))
            try:
                code = process.wait(timeout=timeout)
            except subprocess.TimeoutExpired:
                kill_tree(process)
                process.wait()
                code = None
        seconds = time.monotonic() - start
        remove_tree(user_data)
        if code is None and cut_by_deadline:
            raise DeadlineReached(f'{side} {test} was stopped at the measuring deadline')
        if first is None:
            self.first_seconds[(side, test)] = seconds
        status, failures, properties = read_gtest_json(gtest_file, test)
        if code is None:
            status = 'timeout'
        elif status is None:
            status = 'crashed' if code != 0 else 'passed'
        elif code != 0 and status == 'passed':
            status = 'crashed'
        figures, meta, problems = read_figure_lines(figures_file)
        source = 'figures' if figures else 'none'
        if not figures and properties and names_hint:
            figures = legacy_figures(test, properties, names_hint)
            source = 'legacy' if figures else 'none'
        if meta and any(line.get('build') != 'Release' for line in meta.values()):
            raise NotJudged(f'{exe} reports {next(iter(meta.values())).get("build")} figures: the comparison needs Release builds')
        return {'status': status, 'code': code, 'seconds': round(seconds, 3), 'failures': failures, 'figures': figures,
                'meta': meta, 'problems': problems, 'source': source, 'log': str(log)}

    def wait_quiet(self):
        """Waits up to QUIET_WAIT (while the busy budget lasts) until the pinned CPUs are quiet and no foreign process
        runs. The load seen: busy share, busiest CPU, seconds waited, quiet or not, the foreign processes."""
        start = time.monotonic()
        while True:
            foreign = foreign_processes()
            mean, peak = busy_share(self.mask)
            waited = time.monotonic() - start
            quiet = not foreign and mean <= QUIET_BUSY
            if quiet or waited >= QUIET_WAIT or self.busy_seconds + waited >= self.busy_budget:
                self.busy_seconds += max(0.0, waited - QUIET_SAMPLE)
                return {'busy': round(mean, 3), 'peak': round(peak, 3), 'waited': round(waited, 1), 'quiet': quiet, 'foreign': foreign}
            time.sleep(2.0)

    def run_pair(self, test, round_index, phase, first, names_hint=None, ref_test=None):
        """A pair; a busy one (not quiet before, or a foreign process right after) runs again while the busy budget
        lasts, up to PAIR_ATTEMPTS, and not past the measuring deadline. The pair kept says how busy it was (info)."""
        kept = None
        for attempt in range(1, PAIR_ATTEMPTS + 1):
            if self.deadline is not None and time.monotonic() > self.deadline:
                if kept is None:
                    raise DeadlineReached('the measuring deadline')
                return kept    # the busy pair, marked: no time is left to run it again
            before = self.wait_quiet()
            start = time.monotonic()
            runs = {}
            for side in (first, 'tip' if first == 'ref' else 'ref'):
                runs[side] = self.run(side, ref_test or test if side == 'ref' else test, names_hint)
            foreign = foreign_processes()
            info = {'before': before, 'after_foreign': foreign, 'attempt': attempt, 'busy': bool(foreign) or not before['quiet']}
            kept = (runs['ref'], runs['tip'], info)
            if info['busy'] and attempt < PAIR_ATTEMPTS and self.busy_seconds < self.busy_budget:
                self.discarded += 1
                self.busy_seconds += time.monotonic() - start
                self.say(f'[perf]   busy ({", ".join(sorted(set(before["foreign"] + foreign))) or f"{100 * before['busy']:.0f}% on the set"}): '
                         f'running the pair again')
                continue
            return kept
        return kept


# ---------------------------------------------------------------------------------------------------------
# The whole run

def base_environment(user_data_root):
    env = dict(os.environ)
    env.pop('FRT_PERF_STRICT', None)
    env.pop('FRT_ENGINE_DIR', None)
    for key in [key for key in env if key.upper().startswith('GTEST_')]:
        env.pop(key)
    env['FRT_USER_DATA_DIR'] = str(user_data_root)
    return env


def load_verify():
    sys.dont_write_bytecode = True    # no __pycache__ in the tree
    spec = importlib.util.spec_from_file_location('frt_verify_for_relative_perf', VERIFY_SCRIPT)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def print_results(results, noise, say=print, out_dir=None, accept=None):
    rows, problems, code, summary = evaluate(results, noise, accept)
    lines = format_table(rows)
    reference, tip = results.get('reference', {}), results.get('tip', {})
    header = [f'[perf] tip {tip.get("describe", "?")}  vs  ref {reference.get("short", "?")} ({reference.get("why", "?")})',
              f'[perf] CPU set {results.get("cpus", "?")}, priority above normal, seed {results.get("seed")}; toolsets: tip '
              f'{tip.get("toolset", "?")}, ref {reference.get("toolset", "?")}',
              f'[perf] {len(results["tests"])} tests, {len(rows)} figures ({sum(1 for r in rows if r["gated"])} gated); '
              f'{sum(len(t["pairs"]) for t in results["tests"].values())} pairs ({results.get("discarded", 0)} run again) in '
              f'{(results.get("measure_seconds") or 0) / 60:.1f} min (+ builds {(results.get("build_seconds") or 0) / 60:.1f} min)']
    patterns = accept_patterns(results, accept)
    if patterns or accept is not None:
        header.append('[perf] --perf-accept: ' + (', '.join(patterns) or 'none') +
                      (f' (instead of the recorded {", ".join(results.get("accept") or []) or "none"})' if accept is not None else ''))
    text = header + lines + [f'[perf] problem: {p}' for p in problems]
    for line in text:
        say(line)
    if out_dir:
        Path(out_dir, 'results.txt').write_text('\n'.join(text + [summary]) + '\n', encoding='utf-8')
    return rows, code, summary


def main(argv=None):
    if hasattr(sys.stdout, 'reconfigure'):
        sys.stdout.reconfigure(encoding='utf-8', errors='replace', line_buffering=True)
    parser = argparse.ArgumentParser(description='The nightly\'s relative benchmark check (see the module docstring).')
    parser.add_argument('--perf-ref', metavar='COMMIT')
    parser.add_argument('--main', default='main', metavar='REF')
    parser.add_argument('--cpus', default='auto', metavar='SET')
    parser.add_argument('--filter', metavar='GTEST_FILTER')
    parser.add_argument('--tip-exe', metavar='EXE')
    parser.add_argument('--ref-exe', metavar='EXE')
    parser.add_argument('--no-build-tip', action='store_true')
    parser.add_argument('--lock-held', action='store_true')
    parser.add_argument('--out', metavar='DIR')
    parser.add_argument('--aa', action='store_true')
    parser.add_argument('--plan', action='store_true')
    parser.add_argument('--rejudge', metavar='RESULTS_JSON')
    parser.add_argument('--perf-accept', metavar='PATTERNS', action='append')
    options = parser.parse_args(argv)
    accept = parse_accept(options.perf_accept)
    noise = load_noise()

    locks = []
    try:
        if options.rejudge:
            results = json.loads(Path(options.rejudge).read_text(encoding='utf-8'))
            _, code, summary = print_results(results, noise, accept=accept)
            print(summary)
            return code
        verify = load_verify()
        gtest_filter = options.filter or verify.NIGHTLY_REGISTRY_FILTER
        tip_exe = Path(options.tip_exe).resolve() if options.tip_exe else ROOT / 'Binaries' / 'Win64' / 'Core-Test.exe'
        tip_tree = engine_tree_of(tip_exe) if options.tip_exe else ROOT
        main_root = main_checkout(tip_tree)
        stamp = datetime.datetime.now().strftime('%Y%m%d-%H%M%S')
        out = Path(options.out).resolve() if options.out else tip_tree / 'Local' / 'Verify' / 'RelativePerf' / stamp
        head = git(tip_tree, 'rev-parse', 'HEAD')
        dirty = is_dirty(tip_tree)
        branch = git(tip_tree, 'rev-parse', '--abbrev-ref', 'HEAD', check=False) or '?'
        tip_describe = f'{head[:7]} ({branch}' + (' + uncommitted changes)' if dirty else ')')
        if options.aa:
            ref_sha, why = head, 'A/A: the tip itself'
        elif options.ref_exe:
            ref_tree = engine_tree_of(options.ref_exe)
            ref_sha, why = git(ref_tree, 'rev-parse', 'HEAD'), f'--ref-exe {options.ref_exe}'
        else:
            ref_sha, why = choose_reference(tip_tree, options.main, options.perf_ref, dirty)
        mask_all = machine_mask()
        if options.cpus == 'auto':
            cores, caches = read_topology()
            mask, cpus = choose_auto(cores, caches, mask_all)
        else:
            mask, cpus = parse_cpus(options.cpus, mask_all)
        print(f'[perf] tip {tip_describe}: {tip_exe}')
        print(f'[perf] ref {ref_sha[:10]} ({why})')
        print(f'[perf] CPU set {cpus}; output {out}')
        if accept:
            print(f'[perf] --perf-accept: {", ".join(accept)} (a SLOWER verdict these match is accepted)')
        table = process_list()
        exe_names = {p: name for p, _, name in table}
        above = [exe_names.get(p, '?') for p in ancestors(table, os.getpid())]
        if above:
            print('[perf] never foreign, its own process tree: this driver < ' + ' < '.join(above[:8]) + (' < ...' if len(above) > 8 else ''))
        if options.plan:
            mean, peak = busy_share(mask, 1.0)
            print(f'[perf] load now on that set: {100 * mean:.0f}% (busiest CPU {100 * peak:.0f}%); foreign processes: '
                  f'{", ".join(foreign_processes()) or "none"}')
            if tip_exe.exists():
                env = base_environment(Path(os.environ.get('TEMP', '.')) / 'frt-relative-perf-plan')
                tests = Machine({'tip': (tip_exe, tip_tree)}, out, env, None).list_tests('tip', gtest_filter)
                costs = {}
                try:
                    costs = json.loads((main_root / 'Local' / 'PerfRef' / 'Costs.json').read_text(encoding='utf-8'))
                except (OSError, ValueError):
                    pass
                total = 0.0
                for test in tests:
                    cost = costs.get(test)
                    pairs = (SCREENING_PAIRS[cost_class(cost)] if cost is not None else None)
                    total += 2.0 * cost * pairs if cost is not None else 0.0
                    print(f'  {test}: ' + (f'{cost:.1f} s a run, {cost_class(cost)}, {pairs} screening pair(s)' if cost is not None else 'cost unknown'))
                print(f'[perf] {len(tests)} tests; screening about {total / 60:.0f} min where costs are known, plus confirmations')
            else:
                print(f'[perf] no {tip_exe} yet: build Release first')
            return 0

        out.mkdir(parents=True, exist_ok=True)
        env = base_environment(out / 'UserData' / 'builds')
        flaky = verify.FLAKY_COMPILER
        build_seconds, built = 0.0, False
        tip_toolset = vc_tools_version(read_generation_options(tip_tree))
        if not options.no_build_tip and not options.tip_exe:
            print('[perf] building the tip\'s Core-Test (Release)')
            build_seconds += build_core_test(tip_tree, out / 'build-tip.log', env, flaky, time.monotonic() + BUILD_DEADLINE, print)
            built = True
        elif options.no_build_tip:
            warning = stale_tip_warning(tip_exe, tip_tree)
            if warning:
                print(f'[perf] warning: {warning}')
        if not tip_exe.exists():
            raise NotJudged(f'no {tip_exe}')
        if tip_exe.name.lower() != 'core-test.exe':
            raise NotJudged(f'{tip_exe.name} is not the Release Core-Test.exe')
        gpu_lock_path = main_root / 'Local' / 'GpuRun.lock'
        ref_lock_path = main_root / 'Local' / 'PerfRef' / 'Run.lock'
        ref_toolset = tip_toolset

        def take(path, what, wait):
            lock = Lock(path, what)
            lock.acquire(wait)
            locks.append(lock)
            return lock

        def take_machine():
            # Always before Run.lock (see Locks in the docstring). With --lock-held the caller holds it; a caller that
            # does not (a hand-run verify --nightly), or another driver's lock, gets it taken here.
            if options.lock_held and lock_held_by_caller(gpu_lock_path, own_process_tree(process_list(), os.getpid())):
                return
            take(gpu_lock_path, f'RelativePerf.py timing run from {tip_tree}', GPU_LOCK_WAIT)

        def reference(deadline):
            nonlocal build_seconds, built, ref_toolset
            exe, tree, seconds, how, ref_toolset = prepare_reference(ref_sha, tip_tree, main_root, out, env, flaky, deadline, print)
            build_seconds += seconds
            built = built or how == 'built'
            print(f'[perf] reference: {how} in {seconds / 60:.1f} min')
            return exe, tree, how

        if options.aa:
            ref_exe, ref_tree, how = tip_exe, tip_tree, 'the tip\'s own'
            take_machine()
        elif options.ref_exe:
            ref_exe, ref_tree, how = Path(options.ref_exe).resolve(), engine_tree_of(options.ref_exe), 'given'
            ref_toolset = '?'
            take_machine()
        elif options.lock_held:
            take_machine()
            take(ref_lock_path, f'reference {ref_sha[:10]} for {tip_tree}', LOCK_WAIT)
            ref_exe, ref_tree, how = reference(time.monotonic() + max(60.0, BUILD_DEADLINE - build_seconds))
        else:
            # Alone: build under Run.lock without the machine, then machine first, Run.lock again, and the reference
            # prepared once more (a cache hit) in case another driver moved the tree meanwhile.
            first = take(ref_lock_path, f'reference {ref_sha[:10]} for {tip_tree} (building)', LOCK_WAIT_BEFORE_MACHINE)
            reference(time.monotonic() + max(60.0, BUILD_DEADLINE - build_seconds))
            first.release()
            locks.remove(first)
            take_machine()
            take(ref_lock_path, f'reference {ref_sha[:10]} for {tip_tree}', LOCK_WAIT)
            ref_exe, ref_tree, how = reference(time.monotonic() + max(60.0, BUILD_DEADLINE - build_seconds))
        if built:
            time.sleep(SETTLE_AFTER_BUILD)

        if not pin_self(mask):
            raise NotJudged(f'could not pin this process to {cpus}')
        measure_start = time.monotonic()
        machine = Machine({'ref': (ref_exe, ref_tree), 'tip': (tip_exe, tip_tree)}, out, base_environment(out / 'UserData'), mask,
                          deadline=measure_start + MEASURE_DEADLINE)
        tip_tests = machine.list_tests('tip', gtest_filter)    # also the warm-up: Defender scans a fresh executable once
        ref_tests = machine.list_tests('ref', gtest_filter)
        if not tip_tests:
            raise NotJudged(f'{tip_exe} lists no test for {gtest_filter}')
        costs_file = main_root / 'Local' / 'PerfRef' / 'Costs.json'
        try:
            costs = json.loads(costs_file.read_text(encoding='utf-8'))
        except (OSError, ValueError):
            costs = {}
        seed = random.SystemRandom().randrange(1, 100000)
        names = {}
        about = dict(reference={'sha': ref_sha, 'short': ref_sha[:7], 'why': why, 'exe': str(ref_exe), 'how': how, 'toolset': ref_toolset},
                     tip={'sha': head, 'describe': tip_describe, 'exe': str(tip_exe), 'toolset': tip_toolset}, cpus=cpus, mask=mask, seed=seed,
                     accept=accept or [],
                     constants={'classes': CLASSES, 'floors': FLOORS, 'z': [Z_SCREEN, Z_FINAL], 'screening': SCREENING_PAIRS,
                                'confirmation': CONFIRMATION_PAIRS, 'quiet_busy': QUIET_BUSY, 'floor_threshold_cap': FLOOR_THRESHOLD_CAP})
        print(f'[perf] toolsets: tip {tip_toolset}, ref {ref_toolset}' + ('' if tip_toolset == ref_toolset else '  (they differ!)'))

        def save(results):
            """results.json after every pair (written aside, then moved over), so a killed driver leaves its data."""
            data = dict(results, **about, discarded=machine.discarded, busy_seconds=round(machine.busy_seconds, 1),
                        measure_seconds=round(time.monotonic() - measure_start, 1), build_seconds=round(build_seconds, 1))
            try:
                partial = out / 'results.json.partial'
                partial.write_text(json.dumps(data, indent=1), encoding='utf-8')
                os.replace(partial, out / 'results.json')
            except OSError as error:
                print(f'[perf] could not write results.json: {error}')
            return data

        def run_pair(test, round_index, phase, first, ref_test):
            ref_run, tip_run, info = machine.run_pair(test, round_index, phase, first, names.get(test), ref_test)
            names.setdefault(test, set()).update(tip_run.get('figures', {}).keys())
            if not ref_run.get('figures') and ref_run['status'] in ('passed', 'failed') and names.get(test):
                # A legacy reference run before the tip's names were known: read its properties again.
                _, _, properties = read_gtest_json(Path(machine.out) / 'gtest' / 'ref' / Path(ref_run['log']).with_suffix('.json').name, ref_test)
                ref_run['figures'] = legacy_figures(ref_test, properties, names[test])
                ref_run['source'] = 'legacy' if ref_run['figures'] else 'none'
            print(f'[perf]   r{round_index + 1} {phase[:6]} {test}: ref {ref_run["seconds"]:.1f} s {ref_run["status"]}, '
                  f'tip {tip_run["seconds"]:.1f} s {tip_run["status"]}, busy {100 * info["before"]["busy"]:.0f}%'
                  + (f' (waited {info["before"]["waited"]:.0f} s)' if info['before']['waited'] > 5 else ''))
            return ref_run, tip_run, info

        def run_single(side, test):
            run = machine.run(side, test)
            print(f'[perf]   {side} only: {test}: {run["seconds"]:.1f} s {run["status"]}')
            return run

        scheduler = Scheduler(ref_tests, tip_tests, run_pair, run_single, random.Random(seed), costs,
                              deadline=measure_start + MEASURE_DEADLINE, noise=noise, checkpoint=save)
        results = save(scheduler.run())
        for test, entry in results['tests'].items():
            if entry.get('cost') is not None:
                costs[test] = round(entry['cost'], 2)
        try:
            costs_file.parent.mkdir(parents=True, exist_ok=True)
            costs_file.write_text(json.dumps(costs, indent=1, sort_keys=True), encoding='utf-8')
        except OSError:
            pass
        _, code, summary = print_results(results, noise, out_dir=out)
        if options.aa:
            per_class, floors, flags = calibration(results)
            print(f'[perf] A/A calibration: {flags} screening flag(s); {len(floors)} noise floors (n >= {NOISE_MIN_PAIRS} quiet pairs)')
            for cls, item in sorted(per_class.items()):
                print(f'[perf]   {cls:<8} {item["figures"]:>4} figures: |ln Q| p95 {format_value(item["abs_lnq_p95"])} max '
                      f'{format_value(item["abs_lnq_max"])}; S p95 {format_value(item["s_p95"])} max {format_value(item["s_max"])}')
            try:
                existing = json.loads(NOISE_FILE.read_text(encoding='utf-8'))
            except (OSError, ValueError):
                existing = {}
            merged = merge_noise(existing, floors, f'A/A {stamp}, {tip_describe}, on {cpus}, {results.get("busy_seconds", 0):.0f} s busy')
            (out / 'noise.json').write_text(json.dumps(merged, indent=1), encoding='utf-8')
            print(f'[perf] noise floors merged with {NOISE_FILE.name}: {out / "noise.json"} (copy it over to keep them)')
        print(summary)
        return code
    except NotJudged as error:
        print(f'[perf] not judged: {error}')
        print(f'not judged: {error}')
        return 2
    except Exception as error:    # never exit 1 (a regression) on the driver's own trouble
        import traceback
        traceback.print_exc(file=sys.stdout)
        print(f'not judged: {type(error).__name__}: {error}')
        return 2
    finally:
        for lock in reversed(locks):
            lock.release()


if __name__ == '__main__':
    sys.exit(main())
