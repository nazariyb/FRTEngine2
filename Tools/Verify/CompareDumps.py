"""Compares two directories of pass dumps, target by target in recording order (nvrhi port brief 4.1 W0b).

    py -3 -I Tools/Verify/CompareDumps.py <reference dump dir> <tested dump dir> [--tolerance X]
    py -3 -I Tools/Verify/CompareDumps.py <reference dump dir> <tested dump dir> --thresholds <ini> --section <name>
    py -3 -I Tools/Verify/CompareDumps.py --self-test

A dump directory is what the renderer writes on the frame FRT_DUMP_FRAME names, into FRT_DUMP_DIR
(CFrameCapture, Core/Source/Graphics/Render/Passes/FrameCapture.h). Its dumps.txt lists one target per line in
recording order: the target's name first (no spaces), then its file; the rest of the line is free, and lines
starting with # or ; are comments. Each file is raw: the header line "FRTRAW <width> <height> <format> <bytes per
pixel>", then the rows top-down without padding; the format is the DXGI format's name without DXGI_FORMAT_.

Both lists must name the same targets in the same order. Each target is compared in that order: its size, its
format, then its payload. One line per target says it is identical (and when it is all zero, as a target the run
never wrote is), or what differs; the last line names the first differing target in recording order.
- With neither option, any byte that differs is a difference.
- --tolerance X: a float target (a format whose name ends in _FLOAT) agrees at a rel-RMSE <= X, provided no value
  that differs is NaN or infinite on either side; every other target must be byte-identical. This is the contract
  PortGate.py (--ab --dump) relies on.
- --thresholds FILE --section NAME: each target is judged by the class a per-target record gives it, in a section of
  an INI file such as Matrix.ini's [Dump.PathTraced] (brief 4.1 W0b: recorded like the matrix from 5 self-runs):
  <target>.Class=exact must be byte-identical; <target>.Class=tolerance must reach a rel-RMSE <= <target>.Threshold
  (a float or a UNORM target; a target of any other format must be byte-identical). The section must give every
  listed target a class, and when it has a Targets key, name the same targets in the same order.

The rel-RMSE of a target is its worst channel's: per channel, sqrt(sum (tested - reference)^2 / sum reference^2)
over the values whose reference is finite. Each channel is judged against its own energy, so a channel of large
values cannot hide an error in the others: in the path-traced targets alpha holds a hit distance up to 1e4 or a
constant 1, and one sum over every channel diluted a radiance error by up to 1e4. (Verify.compare_pfm sums the three
channels of a PFM together; for the same pixels the worst channel is never below that pooled value.) A reference
value of magnitude 1e5 or more is a marker, not a quantity: the 1e6 the path tracer writes into ViewZ where a primary
ray escapes, which would otherwise outweigh every depth. It adds nothing to its channel's reference energy, while a
tested value that differs from it still adds its difference, so a pixel that changes between marker and surface
fails. Only 32-bit floats can hold one: a half float tops out at 65504, and the renderer clamps radiance and hit
distances to 65000. A channel whose reference energy is 0 agrees only when none of its values differs. A UNORM
channel counts code values over the largest code (8 bits: steps of 1/255). A line that compares by rel-RMSE gives
the target's value, each channel's, the max abs difference and how many values differ; a line that compares bytes
gives the differing bytes, and the rel-RMSE as well when the format decodes.

Exit code 0: every target agrees; 1: a target differs; 2: it could not compare (a missing or empty dumps.txt,
different target lists, a missing or malformed file, a record without the targets' classes, bad arguments, an
unexpected error). Standard library only, and it runs under -I.
"""
import argparse
import array
import contextlib
import io
import math
import operator
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

LIST_NAME = 'dumps.txt'
MAGIC = 'FRTRAW'
# Values decoded and compared at a time: bounds the memory a large target needs.
CHUNK_VALUES = 1 << 20
# A reference value of this magnitude or more is a marker (ViewZ's sky marker 1e6), outside the reference energy.
MARKER_MAGNITUDE = 1e5
EXIT_AGREE, EXIT_DIFFER, EXIT_CANNOT = 0, 1, 2


class CannotCompare(Exception):
    """The directories cannot be compared: exit code 2."""


def read_list(directory):
    """[(name, file)] of Directory's dumps.txt in its order; CannotCompare when it is missing or unreadable, lists
    nothing or names a target twice."""
    path = Path(directory) / LIST_NAME
    if not path.is_file():
        raise CannotCompare(f'no {LIST_NAME} in {directory}')
    try:
        text = path.read_text(encoding='utf-8', errors='replace')
    except OSError as error:
        raise CannotCompare(f'cannot read {path}: {error.strerror or error}')
    targets, names = [], set()
    for number, line in enumerate(text.splitlines(), 1):
        stripped = line.strip()
        if not stripped or stripped.startswith(('#', ';')):
            continue
        tokens = stripped.split()
        name = tokens[0]
        if name in names:
            raise CannotCompare(f'{path}:{number}: the target {name} twice')
        names.add(name)
        targets.append((name, tokens[1] if len(tokens) > 1 else f'{name}.raw'))
    if not targets:
        raise CannotCompare(f'{path} lists no target')
    return targets


class RawImage:
    """A raw dump file: its header and payload."""

    def __init__(self, path):
        try:
            data = Path(path).read_bytes()
        except OSError as error:
            raise CannotCompare(f'cannot read {path}: {error.strerror or error}')
        end = data.find(b'\n')
        tokens = data[:end].decode('ascii', errors='replace').split() if 0 <= end <= 256 else []
        if len(tokens) != 5 or tokens[0] != MAGIC:
            raise CannotCompare(f'{path}: not a raw dump (no "{MAGIC} <width> <height> <format> <bytes per pixel>" line)')
        try:
            self.width, self.height, self.bytes_per_pixel = int(tokens[1]), int(tokens[2]), int(tokens[4])
        except ValueError:
            raise CannotCompare(f'{path}: a malformed header: {data[:end].decode("ascii", errors="replace")}')
        self.format = tokens[3]
        if min(self.width, self.height, self.bytes_per_pixel) < 0:
            raise CannotCompare(f'{path}: a malformed header: {data[:end].decode("ascii", errors="replace")}')
        self.payload = data[end + 1:]
        expected = self.width * self.height * self.bytes_per_pixel
        if len(self.payload) != expected:
            raise CannotCompare(f'{path}: {len(self.payload)} bytes of pixels, not {self.width} x {self.height} x '
                                f'{self.bytes_per_pixel} = {expected}')

    def describe(self):
        return f'{self.width}x{self.height} {self.format}'

    def all_zero(self):
        return self.payload.count(0) == len(self.payload)


# ---- formats ----

def channel_layout(format_name):
    """[(letter, bits)] of a format's channels, from its name (R16G16B16A16_FLOAT: R 16, G 16, B 16, A 16)."""
    return [(letter, int(bits)) for letter, bits in re.findall(r'([RGBADX])(\d+)', format_name.split('_', 1)[0])]


def channel_bits(format_name):
    return [bits for _, bits in channel_layout(format_name)]


def format_kind(format_name):
    """'float', 'unorm' or None: how a format's channels become numbers, from the suffix of its name."""
    suffix = format_name.split('_', 1)[1] if '_' in format_name else ''
    return {'FLOAT': 'float', 'UNORM': 'unorm', 'UNORM_SRGB': 'unorm'}.get(suffix)


def is_float_format(format_name):
    return format_kind(format_name) == 'float' and bool(channel_bits(format_name))


def small_float(value, mantissa_bits):
    """An unsigned float of 5 exponent bits and Mantissa bits (R11G11B10_FLOAT's channels)."""
    exponent = value >> mantissa_bits
    mantissa = value & ((1 << mantissa_bits) - 1)
    if exponent == 31:
        return math.inf if mantissa == 0 else math.nan
    if exponent == 0:
        return math.ldexp(mantissa, -14 - mantissa_bits)
    return math.ldexp((1 << mantissa_bits) + mantissa, exponent - 15 - mantissa_bits)


def little_endian(values):
    if sys.byteorder != 'little':
        values.byteswap()
    return values


def decoder(format_name, bytes_per_pixel):
    """A function from payload bytes (whole texels) to a flat list of numbers, the channels of each texel in order, or
    None for a layout it does not know. It knows float formats of 16- or 32-bit channels and R11G11B10_FLOAT, and
    UNORM formats of 8- or 16-bit channels (code over the largest code)."""
    bits = channel_bits(format_name)
    kind = format_kind(format_name)
    if not bits or kind is None or sum(bits) != 8 * bytes_per_pixel:
        return None
    if kind == 'float':
        if all(width == 16 for width in bits):
            return lambda data: memoryview(data).cast('e').tolist()
        if all(width == 32 for width in bits):
            def floats(data):
                values = array.array('f')
                values.frombytes(data)
                return little_endian(values).tolist()
            return floats
        if bits == [11, 11, 10]:
            def packed(data):
                words = array.array('I')
                words.frombytes(data)
                values = []
                for word in little_endian(words):
                    values += (small_float(word & 0x7FF, 6), small_float((word >> 11) & 0x7FF, 6), small_float(word >> 22, 5))
                return values
            return packed
        return None
    if all(width == 8 for width in bits):
        codes = [code / 255.0 for code in range(256)]
        return lambda data: list(map(codes.__getitem__, data))
    if all(width == 16 for width in bits):
        def unorm16(data):
            words = array.array('H')
            words.frombytes(data)
            return [code / 65535.0 for code in little_endian(words)]
        return unorm16
    return None


# ---- the rel-RMSE ----

def sumprod(a, b):
    function = getattr(math, 'sumprod', None)
    return function(a, b) if function else math.fsum(map(operator.mul, a, b))


def reference_energy(values):
    """(the sum of squares of the finite values below the marker magnitude, how many finite values are markers)."""
    total = sumprod(values, values)
    if math.isfinite(total) and (not values or max(map(abs, values)) < MARKER_MAGNITUDE):
        return total, 0
    kept = [y for y in values if math.isfinite(y) and abs(y) < MARKER_MAGNITUDE]
    markers = sum(1 for y in values if math.isfinite(y) and abs(y) >= MARKER_MAGNITUDE)
    return sumprod(kept, kept), markers


class ValueStats:
    """The comparison of two decoded payloads, channel by channel: each channel's squared error and reference energy;
    over every value the max abs difference, how many values differ, how many of those are NaN or infinite on a side
    (they have no rel-RMSE to agree within) and how many reference values are markers."""

    def __init__(self, names):
        self.names = names
        self.error = [0.0] * len(names)
        self.reference = [0.0] * len(names)
        self.largest = 0.0
        self.values = 0
        self.differing = 0
        self.non_finite = 0
        self.markers = 0

    def add_same(self, reference):
        """Values both sides hold byte for byte: nothing differs, but the reference energy counts."""
        self.values += len(reference)
        count = len(self.names)
        for channel in range(count):
            energy, markers = reference_energy(reference[channel::count])
            self.reference[channel] += energy
            self.markers += markers

    def add(self, tested, reference):
        self.values += len(reference)
        count = len(self.names)
        for channel in range(count):
            t, r = tested[channel::count], reference[channel::count]
            difference = list(map(operator.sub, t, r))
            error = sumprod(difference, difference)
            if math.isfinite(error):
                energy, markers = reference_energy(r)
                self.error[channel] += error
                self.reference[channel] += energy
                self.markers += markers
                self.largest = max(self.largest, max(map(abs, difference), default=0.0))
                self.differing += len(difference) - difference.count(0.0)
                continue
            # Infinities or NaNs: value by value. A pair that is the same value (both NaN included) agrees, and only
            # finite references below the marker magnitude count towards the reference energy.
            for x, y in zip(t, r):
                if math.isfinite(y):
                    if abs(y) < MARKER_MAGNITUDE:
                        self.reference[channel] += y * y
                    else:
                        self.markers += 1
                if x == y or (x != x and y != y):
                    continue
                self.differing += 1
                if not (math.isfinite(x) and math.isfinite(y)):
                    self.non_finite += 1
                    continue
                d = x - y
                self.error[channel] += d * d
                self.largest = max(self.largest, abs(d))

    def channel_relative(self):
        return [math.sqrt(error / energy) if energy > 0.0 else (0.0 if error == 0.0 else math.inf)
                for error, energy in zip(self.error, self.reference)]

    def relative(self):
        return max(self.channel_relative(), default=0.0)

    def describe_relative(self):
        """'rel-RMSE 1.234e-03', with each channel's value after it when there are several."""
        text = f'rel-RMSE {self.relative():.3e}'
        if len(self.names) > 1:
            text += ' (' + ', '.join(f'{name} {value:.2e}' for name, value in zip(self.names, self.channel_relative())) + ')'
        return text


def compare_values(reference, tested, decode):
    """ValueStats of two payloads of one format that Decode decodes, a chunk of whole texels at a time."""
    stats = ValueStats([letter for letter, _ in channel_layout(reference.format)])
    step = max(1, CHUNK_VALUES // len(stats.names)) * reference.bytes_per_pixel
    for start in range(0, len(reference.payload), step):
        a = reference.payload[start:start + step]
        b = tested.payload[start:start + step]
        if a == b:
            stats.add_same(decode(a))
        else:
            stats.add(decode(b), decode(a))
    return stats


# ---- the comparison ----

def compare_target(name, reference, tested, tolerance=None, kinds=('float',)):
    """(differs, line) for one target. It agrees when byte-identical, or, with a Tolerance and a format whose kind is
    one of Kinds and that decodes, at a rel-RMSE <= Tolerance with no NaN or infinite value differing."""
    if (reference.width, reference.height) != (tested.width, tested.height):
        return True, (f'{name}: size {tested.width}x{tested.height} against {reference.width}x{reference.height} in the '
                      f'reference: DIFFERS')
    if (reference.format, reference.bytes_per_pixel) != (tested.format, tested.bytes_per_pixel):
        return True, (f'{name}: format {tested.format} ({tested.bytes_per_pixel} bytes per pixel) against '
                      f'{reference.format} ({reference.bytes_per_pixel}) in the reference: DIFFERS')
    if reference.payload == tested.payload:
        return False, f'{name}: {reference.describe()}, identical' + (' (all zero)' if reference.all_zero() else '')
    decode = decoder(reference.format, reference.bytes_per_pixel)
    stats = compare_values(reference, tested, decode) if decode else None
    by_value = stats is not None and (format_kind(reference.format) == 'float' or (tolerance is not None and
                                                                                  format_kind(reference.format) in kinds))
    if not by_value or tolerance is None or format_kind(reference.format) not in kinds:
        if by_value:
            line = f'{name}: {reference.describe()}, {describe_values(stats)}'
        else:
            differences = [abs(x - y) for x, y in zip(reference.payload, tested.payload) if x != y]
            line = (f'{name}: {reference.describe()}, {len(differences)} of {len(reference.payload)} bytes differ (by up to '
                    f'{max(differences)})' + (f', {stats.describe_relative()}' if stats else ''))
        return True, line + ': DIFFERS' + (' (compared byte for byte)' if tolerance is not None else '')
    line = f'{name}: {reference.describe()}, {describe_values(stats)}'
    if not stats.non_finite and stats.relative() <= tolerance:
        return False, f'{line}: within {tolerance:.3g}'
    return True, f'{line}: DIFFERS (tolerance {tolerance:.3g})'


def describe_values(stats):
    text = f'{stats.describe_relative()}, max abs {stats.largest:.4g}, {stats.differing} of {stats.values} values differ'
    if stats.non_finite:
        text += f', {stats.non_finite} of them NaN or infinite on a side'
    if stats.markers:
        text += f', {stats.markers} reference values at markers (|v| >= {MARKER_MAGNITUDE:g}) left out of the energy'
    return text


def read_thresholds(path, section, names):
    """{target: (class, threshold)} for every target of Names, from Section of the INI file Path (Matrix.ini's
    [Dump.<kind>]: <target>.Class, <target>.Threshold, Targets); CannotCompare when the file or the section is
    missing, a target has no class or one other than exact or tolerance, a tolerance has no positive threshold, or
    the section's Targets name other targets than the dumps."""
    try:
        text = Path(path).read_text(encoding='utf-8', errors='replace')
    except OSError as error:
        raise CannotCompare(f'cannot read {path}: {error.strerror or error}')
    values, current = None, None
    for number, line in enumerate(text.splitlines(), 1):
        stripped = line.strip()
        if not stripped or stripped.startswith((';', '#')):
            continue
        if stripped.startswith('[') and stripped.endswith(']'):
            current = stripped[1:-1].strip()
            if current == section and values is None:
                values = {}
            continue
        if current == section:
            key, equals, value = stripped.partition('=')
            if not equals:
                raise CannotCompare(f'{path}:{number}: not a key=value line: {stripped[:80]}')
            values[key.strip()] = value.strip()
    where = f'[{section}] of {path}'
    if values is None:
        raise CannotCompare(f'{path} has no [{section}] section')
    if 'Targets' in values:
        recorded = [target.strip() for target in values['Targets'].split(',') if target.strip()]
        if recorded != names:
            first = next((i for i, (a, b) in enumerate(zip(recorded, names)) if a != b), min(len(recorded), len(names)))
            raise CannotCompare(f'{where} records {len(recorded)} targets and the dumps list {len(names)}; target #{first + 1} '
                                f'is {recorded[first] if first < len(recorded) else "(none)"} against '
                                f'{names[first] if first < len(names) else "(none)"}: record the section again')
    classes = {}
    for name in names:
        klass = values.get(f'{name}.Class', '').strip().lower()
        if klass == 'exact':
            classes[name] = ('exact', None)
            continue
        if klass != 'tolerance':
            raise CannotCompare(f'{where} gives the target {name} ' + (f'the class {klass!r}, neither exact nor tolerance'
                                                                       if klass else 'no class'))
        try:
            threshold = float(values.get(f'{name}.Threshold', ''))
        except ValueError:
            threshold = math.nan
        if not (math.isfinite(threshold) and threshold > 0.0):
            raise CannotCompare(f'{where} gives the tolerance target {name} no positive Threshold')
        classes[name] = ('tolerance', threshold)
    return classes


def compare(reference_dir, tested_dir, tolerance=None, thresholds=None, out=print):
    """Compares the two directories, printing through Out; returns the exit code. Thresholds, when given, is (the INI
    file, its section): each target is judged by its recorded class instead of one Tolerance."""
    try:
        reference_list = read_list(reference_dir)
        tested_list = read_list(tested_dir)
        names = [name for name, _ in reference_list]
        if names != [name for name, _ in tested_list]:
            theirs_all = [name for name, _ in tested_list]
            first = next((i for i, (a, b) in enumerate(zip(names, theirs_all)) if a != b), min(len(names), len(theirs_all)))
            mine = names[first] if first < len(names) else '(none)'
            theirs = theirs_all[first] if first < len(theirs_all) else '(none)'
            raise CannotCompare(f'the dumps list different targets: {len(names)} in the reference, {len(theirs_all)} in the '
                                f'tested directory; target #{first + 1} is {mine} against {theirs}')
        classes = read_thresholds(*thresholds, names) if thresholds else None
        first_difference = None
        counts = {'identical': 0, 'within': 0, 'differ': 0}
        for (name, reference_file), (_, tested_file) in zip(reference_list, tested_list):
            reference = RawImage(Path(reference_dir) / reference_file)
            tested = RawImage(Path(tested_dir) / tested_file)
            if classes is None:
                differs, line = compare_target(name, reference, tested, tolerance)
            elif classes[name][0] == 'exact':
                differs, line = compare_target(name, reference, tested)
                line += ' (exact in the record)' if differs else ''
            else:
                differs, line = compare_target(name, reference, tested, classes[name][1], kinds=('float', 'unorm'))
            out(line)
            if differs:
                counts['differ'] += 1
                first_difference = first_difference or name
            elif reference.payload == tested.payload:
                counts['identical'] += 1
            else:
                counts['within'] += 1
    except CannotCompare as error:
        out(f'cannot compare: {error}')
        return EXIT_CANNOT
    within = (', {} within their thresholds' if classes is not None else
              f', {{}} within {tolerance:.3g}' if tolerance is not None else '')
    summary = (f'{len(reference_list)} targets: {counts["identical"]} identical' + within.format(counts['within'])
               + f', {counts["differ"]} differ')
    if first_difference:
        out(f'first differing target: {first_difference} ({summary})')
        return EXIT_DIFFER
    out(f'every target agrees ({summary})')
    return EXIT_AGREE


# ---- offline tests (--self-test) ----

def pack_halves(values):
    data = bytearray(2 * len(values))
    view = memoryview(data).cast('e')
    for index, value in enumerate(values):
        view[index] = value
    return bytes(data)


def pack_floats(values):
    return little_endian(array.array('f', values)).tobytes()


class CompareDumpsTest(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix='frt-comparedumps-')
        self.root = Path(self.temporary.name)

    def tearDown(self):
        self.temporary.cleanup()

    def write_dir(self, name, targets, listing=None):
        """A dump directory: Targets [(name, width, height, format, bpp, payload)], dumps.txt as the renderer writes it
        unless Listing gives its text."""
        directory = self.root / name
        directory.mkdir()
        lines = ['# Pass dumps of frame 400, in recording order: name, file, width, height, format, bytes per pixel']
        for index, (target, width, height, format_name, bpp, payload) in enumerate(targets, 1):
            file = f'{index:03}-{target}.raw'
            (directory / file).write_bytes(f'{MAGIC} {width} {height} {format_name} {bpp}\n'.encode('ascii') + payload)
            lines.append(f'{target} {file} {width} {height} {format_name} {bpp}')
        (directory / LIST_NAME).write_text(listing if listing is not None else '\n'.join(lines) + '\n', encoding='utf-8')
        return directory

    def write_record(self, text):
        path = self.root / 'Matrix.ini'
        path.write_text(text, encoding='utf-8')
        return path

    def run_cli(self, *arguments):
        result = subprocess.run([sys.executable, '-I', str(Path(__file__).resolve()), *map(str, arguments)],
                                capture_output=True, text=True)
        return result.returncode, result.stdout + result.stderr

    def basic_targets(self, color=None, ao=None):
        color = color if color is not None else pack_halves([1.0, 0.5, 0.25, 1.0] * 4)
        ao = ao if ao is not None else bytes([10, 20, 30, 40])
        return [('Raster.Color', 2, 2, 'R16G16B16A16_FLOAT', 8, color), ('Raster.AO', 2, 2, 'R8_UNORM', 1, ao)]

    def test_identical_directories_agree(self):
        a = self.write_dir('a', self.basic_targets())
        b = self.write_dir('b', self.basic_targets())
        code, output = self.run_cli(a, b)
        self.assertEqual(code, EXIT_AGREE, output)
        self.assertIn('Raster.Color: 2x2 R16G16B16A16_FLOAT, identical', output)
        self.assertIn('every target agrees', output)

    def test_an_all_zero_target_is_named(self):
        targets = self.basic_targets(ao=bytes(4))
        code, output = self.run_cli(self.write_dir('a', targets), self.write_dir('b', targets))
        self.assertEqual(code, EXIT_AGREE, output)
        self.assertIn('Raster.AO: 2x2 R8_UNORM, identical (all zero)', output)
        self.assertNotIn('Raster.Color: 2x2 R16G16B16A16_FLOAT, identical (all zero)', output)

    def test_missing_list_cannot_compare(self):
        a = self.write_dir('a', self.basic_targets())
        (self.root / 'b').mkdir()
        code, output = self.run_cli(a, self.root / 'b')
        self.assertEqual(code, EXIT_CANNOT, output)
        self.assertIn('no dumps.txt', output)

    def test_an_unreadable_list_cannot_compare(self):
        a = self.write_dir('a', self.basic_targets())
        with mock.patch.object(Path, 'read_text', side_effect=PermissionError(13, 'Permission denied')):
            with self.assertRaises(CannotCompare) as caught:
                read_list(a)
        self.assertIn('cannot read', str(caught.exception))

    def test_an_unexpected_error_cannot_compare(self):
        a = self.write_dir('a', self.basic_targets())
        printed = io.StringIO()
        with mock.patch.object(sys.modules[__name__], 'compare', side_effect=RuntimeError('boom')), \
                contextlib.redirect_stdout(printed):
            code = main([str(a), str(a)])
        self.assertEqual(code, EXIT_CANNOT, printed.getvalue())
        self.assertIn('cannot compare: an unexpected RuntimeError: boom', printed.getvalue())

    def test_empty_lists_cannot_compare(self):
        a = self.write_dir('a', [], listing='# nothing\n; nothing either\n\n')
        b = self.write_dir('b', [], listing='')
        code, output = self.run_cli(a, b)
        self.assertEqual(code, EXIT_CANNOT, output)
        self.assertIn('lists no target', output)

    def test_different_lists_cannot_compare(self):
        a = self.write_dir('a', self.basic_targets())
        b = self.write_dir('b', self.basic_targets()[:1])
        code, output = self.run_cli(a, b)
        self.assertEqual(code, EXIT_CANNOT, output)
        self.assertIn('different targets', output)
        c = self.write_dir('c', list(reversed(self.basic_targets())))
        code, output = self.run_cli(a, c)
        self.assertEqual(code, EXIT_CANNOT, output)
        self.assertIn('target #1 is Raster.Color against Raster.AO', output)

    def test_a_target_named_twice_cannot_compare(self):
        targets = self.basic_targets()
        a = self.write_dir('a', targets, listing='Raster.Color 001-Raster.Color.raw\nRaster.Color 002-Raster.AO.raw\n')
        b = self.write_dir('b', targets)
        code, output = self.run_cli(a, b)
        self.assertEqual(code, EXIT_CANNOT, output)
        self.assertIn('twice', output)

    def test_comments_and_free_text_are_ignored(self):
        targets = self.basic_targets()
        a = self.write_dir('a', targets, listing='; a comment\n#another\n\nRaster.Color 001-Raster.Color.raw anything at all\n'
                                                 '  Raster.AO 002-Raster.AO.raw\n')
        b = self.write_dir('b', targets)
        code, output = self.run_cli(a, b)
        self.assertEqual(code, EXIT_AGREE, output)

    def test_size_difference_differs(self):
        a = self.write_dir('a', self.basic_targets())
        targets = self.basic_targets()
        targets[1] = ('Raster.AO', 4, 1, 'R8_UNORM', 1, bytes([10, 20, 30, 40]))
        b = self.write_dir('b', targets)
        code, output = self.run_cli(a, b, '--tolerance', '1')
        self.assertEqual(code, EXIT_DIFFER, output)
        self.assertIn('Raster.AO: size 4x1 against 2x2', output)
        self.assertIn('first differing target: Raster.AO', output)

    def test_format_difference_differs(self):
        a = self.write_dir('a', self.basic_targets())
        targets = self.basic_targets()
        targets[0] = ('Raster.Color', 2, 2, 'R16G16B16A16_UNORM', 8, targets[0][5])
        b = self.write_dir('b', targets)
        code, output = self.run_cli(a, b, '--tolerance', '1')
        self.assertEqual(code, EXIT_DIFFER, output)
        self.assertIn('format R16G16B16A16_UNORM', output)

    def test_unorm_payload_must_be_identical_even_with_a_tolerance(self):
        a = self.write_dir('a', self.basic_targets())
        b = self.write_dir('b', self.basic_targets(ao=bytes([10, 21, 30, 40])))
        code, output = self.run_cli(a, b, '--tolerance', '0.5')
        self.assertEqual(code, EXIT_DIFFER, output)
        # The rel-RMSE is reported (code values over 255: sqrt(1 / (100 + 400 + 900 + 1600))), not judged.
        self.assertIn('Raster.AO: 2x2 R8_UNORM, 1 of 4 bytes differ (by up to 1), rel-RMSE 1.826e-02: DIFFERS '
                      '(compared byte for byte)', output)

    def test_float_tolerance_is_per_channel(self):
        a = self.write_dir('a', self.basic_targets(color=pack_halves([1.0] * 16)))
        b = self.write_dir('b', self.basic_targets(color=pack_halves([1.0] * 15 + [1.5])))
        # The 16th value is the 4th texel's alpha: sqrt(0.25 / 4) = 0.25 in alpha (one sum over all 16 values would
        # have said 0.125), 0 in the others.
        code, output = self.run_cli(a, b)
        self.assertEqual(code, EXIT_DIFFER, output)
        self.assertIn('rel-RMSE 2.500e-01 (R 0.00e+00, G 0.00e+00, B 0.00e+00, A 2.50e-01), max abs 0.5, 1 of 16 values '
                      'differ: DIFFERS', output)
        code, output = self.run_cli(a, b, '--tolerance', '0.25')
        self.assertEqual(code, EXIT_AGREE, output)
        self.assertIn('within 0.25', output)
        self.assertIn('1 within 0.25', output)
        code, output = self.run_cli(a, b, '--tolerance', '0.24')
        self.assertEqual(code, EXIT_DIFFER, output)
        self.assertIn('first differing target: Raster.Color', output)

    def test_a_large_alpha_cannot_hide_a_color_error(self):
        # A hit distance of 1000 in alpha beside a radiance of 0.1: one sum over all channels would put a 1% radiance
        # error near 1e-6 and pass it; per channel it is 1e-2.
        reference = pack_halves([0.1, 0.1, 0.1, 1000.0] * 64)
        tested = pack_halves([0.101, 0.101, 0.101, 1000.0] * 64)
        a = self.write_dir('a', [('PathTracer.Diffuse', 8, 8, 'R16G16B16A16_FLOAT', 8, reference)])
        b = self.write_dir('b', [('PathTracer.Diffuse', 8, 8, 'R16G16B16A16_FLOAT', 8, tested)])
        code, output = self.run_cli(a, b, '--tolerance', '1e-3')
        self.assertEqual(code, EXIT_DIFFER, output)
        self.assertRegex(output, r'rel-RMSE 1\.0\d\de-02 \(R 1\.0\de-02, G 1\.0\de-02, B 1\.0\de-02, A 0\.00e\+00\)')

    def test_a_constant_alpha_cannot_hide_a_dark_color_error(self):
        # Alpha 1 beside a dark radiance of 0.001: a 5% radiance error, which one sum would put below 1e-4.
        reference = pack_halves([0.001, 0.001, 0.001, 1.0] * 16)
        tested = pack_halves([0.00105, 0.00105, 0.00105, 1.0] * 16)
        a = self.write_dir('a', [('Upscaler.DisplayColor', 4, 4, 'R16G16B16A16_FLOAT', 8, reference)])
        b = self.write_dir('b', [('Upscaler.DisplayColor', 4, 4, 'R16G16B16A16_FLOAT', 8, tested)])
        code, output = self.run_cli(a, b, '--tolerance', '1e-3')
        self.assertEqual(code, EXIT_DIFFER, output)
        self.assertRegex(output, r'rel-RMSE [45]\.\d{3}e-02 \(R [45]\.\d\de-02, G [45]\.\d\de-02, B [45]\.\d\de-02, A 0\.00e\+00\)')

    def test_a_marker_cannot_hide_a_depth_error(self):
        depths = [1.0 + 0.1 * i for i in range(95)]
        reference = depths + [1e6] * 5
        a = self.write_dir('a', [('PathTracer.ViewZ', 100, 1, 'R32_FLOAT', 4, pack_floats(reference))])
        # Every depth 1.5 times as far: the five sky markers would carry 1e12 x 5 of energy against about 2e3.
        farther = self.write_dir('farther', [('PathTracer.ViewZ', 100, 1, 'R32_FLOAT', 4,
                                              pack_floats([1.5 * d for d in depths] + [1e6] * 5))])
        code, output = self.run_cli(a, farther, '--tolerance', '1e-4')
        self.assertEqual(code, EXIT_DIFFER, output)
        self.assertIn('rel-RMSE 5.000e-01', output)
        self.assertIn('5 reference values at markers (|v| >= 100000) left out of the energy', output)
        # A sky pixel that becomes a surface differs by about the marker itself.
        surfaced = self.write_dir('surfaced', [('PathTracer.ViewZ', 100, 1, 'R32_FLOAT', 4,
                                                pack_floats(depths + [5.0] + [1e6] * 4))])
        code, output = self.run_cli(a, surfaced, '--tolerance', '1')
        self.assertEqual(code, EXIT_DIFFER, output)
        # A surface that becomes sky likewise.
        escaped = self.write_dir('escaped', [('PathTracer.ViewZ', 100, 1, 'R32_FLOAT', 4,
                                              pack_floats([1e6] + depths[1:] + [1e6] * 5))])
        code, output = self.run_cli(a, escaped, '--tolerance', '1')
        self.assertEqual(code, EXIT_DIFFER, output)
        # Noise far below the tolerance on the depths, the markers unchanged: within.
        noisy = self.write_dir('noisy', [('PathTracer.ViewZ', 100, 1, 'R32_FLOAT', 4,
                                          pack_floats([d * (1.0 + 1e-6) for d in depths] + [1e6] * 5))])
        code, output = self.run_cli(a, noisy, '--tolerance', '1e-4')
        self.assertEqual(code, EXIT_AGREE, output)

    def test_float32_and_packed_formats(self):
        reference = [('ViewZ', 2, 1, 'R32_FLOAT', 4, pack_floats([2.0, 4.0])),
                     ('Aux', 1, 1, 'R11G11B10_FLOAT', 4, (0x3C0 | (0x3C0 << 11) | (0x1E0 << 22)).to_bytes(4, 'little'))]
        tested = [('ViewZ', 2, 1, 'R32_FLOAT', 4, pack_floats([2.0, 5.0])),
                  ('Aux', 1, 1, 'R11G11B10_FLOAT', 4, (0x3C0 | (0x400 << 11) | (0x1E0 << 22)).to_bytes(4, 'little'))]
        a = self.write_dir('a', reference)
        b = self.write_dir('b', tested)
        code, output = self.run_cli(a, b)
        self.assertEqual(code, EXIT_DIFFER, output)
        # sqrt(1 / 20)
        self.assertIn('ViewZ: 2x1 R32_FLOAT, rel-RMSE 2.236e-01, max abs 1', output)
        # (1, 1, 1) against (1, 2, 1): G is 1 off a reference of 1
        self.assertIn('Aux: 1x1 R11G11B10_FLOAT, rel-RMSE 1.000e+00 (R 0.00e+00, G 1.00e+00, B 0.00e+00), max abs 1', output)
        self.assertEqual(decoder('R11G11B10_FLOAT', 4)((0x3C0 | (0x3C0 << 11) | (0x1E0 << 22)).to_bytes(4, 'little')),
                         [1.0, 1.0, 1.0])

    def test_non_finite_values(self):
        same = pack_floats([math.inf, 1.0, 2.0, 3.0])
        a = self.write_dir('a', [('ViewZ', 4, 1, 'R32_FLOAT', 4, same)])
        b = self.write_dir('b', [('ViewZ', 4, 1, 'R32_FLOAT', 4, pack_floats([math.inf, 1.0, 2.0, 3.000001]))])
        code, output = self.run_cli(a, b, '--tolerance', '1e-3')
        self.assertEqual(code, EXIT_AGREE, output)
        c = self.write_dir('c', [('ViewZ', 4, 1, 'R32_FLOAT', 4, pack_floats([math.nan, 1.0, 2.0, 3.0]))])
        code, output = self.run_cli(a, c, '--tolerance', '1')
        self.assertEqual(code, EXIT_DIFFER, output)
        self.assertIn('1 of them NaN or infinite on a side', output)

    def test_missing_or_malformed_files_cannot_compare(self):
        a = self.write_dir('a', self.basic_targets())
        b = self.write_dir('b', self.basic_targets())
        (b / '002-Raster.AO.raw').unlink()
        code, output = self.run_cli(a, b)
        self.assertEqual(code, EXIT_CANNOT, output)
        (b / '002-Raster.AO.raw').write_bytes(b'PF\n2 2\n-1.0\n' + bytes(4))
        code, output = self.run_cli(a, b)
        self.assertEqual(code, EXIT_CANNOT, output)
        self.assertIn('not a raw dump', output)
        (b / '002-Raster.AO.raw').write_bytes(f'{MAGIC} 2 2 R8_UNORM 1\n'.encode('ascii') + bytes(3))
        code, output = self.run_cli(a, b)
        self.assertEqual(code, EXIT_CANNOT, output)
        self.assertIn('3 bytes of pixels, not 2 x 2 x 1 = 4', output)

    def test_first_differing_target_is_the_first_in_recording_order(self):
        targets = self.basic_targets() + [('Post.ViewOutput', 1, 1, 'R8G8B8A8_UNORM', 4, bytes([1, 2, 3, 255]))]
        a = self.write_dir('a', targets)
        changed = self.basic_targets(ao=bytes([0, 0, 0, 0])) + [('Post.ViewOutput', 1, 1, 'R8G8B8A8_UNORM', 4, bytes([9, 2, 3, 255]))]
        b = self.write_dir('b', changed)
        code, output = self.run_cli(a, b)
        self.assertEqual(code, EXIT_DIFFER, output)
        self.assertIn('first differing target: Raster.AO (3 targets: 1 identical, 2 differ)', output)

    def test_bad_arguments_cannot_compare(self):
        a = self.write_dir('a', self.basic_targets())
        for bad in ('-1', 'nan', 'inf', 'x'):
            code, output = self.run_cli(a, a, f'--tolerance={bad}')
            self.assertEqual(code, EXIT_CANNOT, f'--tolerance {bad}: {output}')
        code, output = self.run_cli(a)
        self.assertEqual(code, EXIT_CANNOT, output)
        record = self.write_record('[Dump.Test]\nRaster.Color.Class=exact\nRaster.AO.Class=exact\n')
        for arguments in (('--thresholds', record), ('--section', 'Dump.Test'),
                          ('--thresholds', record, '--section', 'Dump.Test', '--tolerance', '0.1')):
            code, output = self.run_cli(a, a, *arguments)
            self.assertEqual(code, EXIT_CANNOT, f'{arguments}: {output}')

    def test_large_chunked_target(self):
        count = CHUNK_VALUES + 12345
        values = [float(i % 97) for i in range(count)]
        changed = list(values)
        changed[-1] += 1.0
        a = self.write_dir('a', [('Big', count, 1, 'R32_FLOAT', 4, pack_floats(values))])
        b = self.write_dir('b', [('Big', count, 1, 'R32_FLOAT', 4, pack_floats(changed))])
        code, output = self.run_cli(a, b)
        self.assertEqual(code, EXIT_DIFFER, output)
        expected = math.sqrt(1.0 / math.fsum(v * v for v in values))
        self.assertIn(f'rel-RMSE {expected:.3e}, max abs 1, 1 of {count} values differ', output)

    def test_thresholds_judge_each_target_by_its_recorded_class(self):
        record = self.write_record('; a comment\n[Matrix]\nRecipe=x\n\n[Dump.Test]\nTargets=Raster.Color, Raster.AO\n'
                                   'Raster.Color.Class=exact\nRaster.Color.Threshold=0\n'
                                   'Raster.AO.Class=tolerance\nRaster.AO.Threshold=0.02\n')
        a = self.write_dir('a', self.basic_targets())
        # An exact target differs at the smallest float change, which any tolerance would let through.
        color = self.write_dir('color', self.basic_targets(color=pack_halves([1.0, 0.5, 0.25, 1.0] * 3 + [1.0, 0.5, 0.25,
                                                                                                    0.99951171875])))
        code, output = self.run_cli(a, color, '--thresholds', record, '--section', 'Dump.Test')
        self.assertEqual(code, EXIT_DIFFER, output)
        self.assertIn('DIFFERS (exact in the record)', output)
        code, output = self.run_cli(a, color, '--tolerance', '0.01')
        self.assertEqual(code, EXIT_AGREE, output)
        # A UNORM tolerance target is judged by its rel-RMSE (1.826e-02 here) against its own threshold.
        ao = self.write_dir('ao', self.basic_targets(ao=bytes([10, 21, 30, 40])))
        code, output = self.run_cli(a, ao, '--thresholds', record, '--section', 'Dump.Test')
        self.assertEqual(code, EXIT_AGREE, output)
        self.assertIn('Raster.AO: 2x2 R8_UNORM, rel-RMSE 1.826e-02, max abs 0.003922, 1 of 4 values differ: within 0.02', output)
        self.assertIn('every target agrees (2 targets: 1 identical, 1 within their thresholds, 0 differ)', output)
        far = self.write_dir('far', self.basic_targets(ao=bytes([10, 25, 30, 40])))
        code, output = self.run_cli(a, far, '--thresholds', record, '--section', 'Dump.Test')
        self.assertEqual(code, EXIT_DIFFER, output)
        self.assertIn('DIFFERS (tolerance 0.02)', output)

    def test_thresholds_that_do_not_cover_the_dumps_cannot_compare(self):
        a = self.write_dir('a', self.basic_targets())
        cases = {
            'has no [Dump.Test] section': '[Dump.Other]\nRaster.Color.Class=exact\nRaster.AO.Class=exact\n',
            'no class': '[Dump.Test]\nRaster.Color.Class=exact\n',
            'neither exact nor tolerance': '[Dump.Test]\nRaster.Color.Class=exact\nRaster.AO.Class=differs\n',
            'no positive Threshold': '[Dump.Test]\nRaster.Color.Class=exact\nRaster.AO.Class=tolerance\nRaster.AO.Threshold=none\n',
            'records 1 targets': '[Dump.Test]\nTargets=Raster.Color\nRaster.Color.Class=exact\nRaster.AO.Class=exact\n',
        }
        for expected, text in cases.items():
            record = self.write_record(text)
            code, output = self.run_cli(a, a, '--thresholds', record, '--section', 'Dump.Test')
            self.assertEqual(code, EXIT_CANNOT, f'{expected}: {output}')
            self.assertIn(expected, output)
        code, output = self.run_cli(a, a, '--thresholds', self.root / 'missing.ini', '--section', 'Dump.Test')
        self.assertEqual(code, EXIT_CANNOT, output)


def self_test():
    suite = unittest.defaultTestLoader.loadTestsFromTestCase(CompareDumpsTest)
    result = unittest.TextTestRunner(verbosity=2, stream=sys.stdout).run(suite)
    return EXIT_AGREE if result.wasSuccessful() else EXIT_DIFFER


def main(argv=None):
    if hasattr(sys.stdout, 'reconfigure'):
        sys.stdout.reconfigure(encoding='utf-8', errors='replace')
    if argv is None:
        argv = sys.argv[1:]
    if argv == ['--self-test']:
        return self_test()
    parser = argparse.ArgumentParser(description='Compares two directories of pass dumps (see the docstring).')
    parser.add_argument('reference', type=Path, help='the reference dump directory')
    parser.add_argument('tested', type=Path, help='the tested dump directory')
    parser.add_argument('--tolerance', type=float, help='the rel-RMSE a float target may reach')
    parser.add_argument('--thresholds', type=Path, metavar='INI', help='a per-target record (Matrix.ini), with --section')
    parser.add_argument('--section', metavar='NAME', help='the record\'s section (Dump.PathTraced)')
    options = parser.parse_args(argv)   # exits with code 2 on bad arguments
    if options.tolerance is not None and not (math.isfinite(options.tolerance) and options.tolerance >= 0.0):
        print(f'cannot compare: --tolerance wants a finite number from 0, not {options.tolerance}')
        return EXIT_CANNOT
    if (options.thresholds is None) != (options.section is None):
        print('cannot compare: --thresholds and --section go together')
        return EXIT_CANNOT
    if options.thresholds is not None and options.tolerance is not None:
        print('cannot compare: --tolerance or --thresholds, not both')
        return EXIT_CANNOT
    try:
        return compare(options.reference, options.tested, options.tolerance,
                       (options.thresholds, options.section) if options.thresholds is not None else None)
    except Exception as error:   # a fault of this tool or of its input is no difference: 2, never 1
        print(f'cannot compare: an unexpected {type(error).__name__}: {error}')
        return EXIT_CANNOT


if __name__ == '__main__':
    sys.exit(main())
