"""Unit tests of Tools/Lint/CheckPipeline.py: its gates and exemptions run over text in memory under
repository-relative paths, among them files no builder row lists yet (ThirdParty/Stb/stb_image.h before the Texture
row, M8 decision 20), so a gate or an exemption that stops matching fails here before the file it guards is listed.
The lint's own SELF_TEST runs on every invocation; these cover what it cannot: the rule-2 gate's every spelling
(after an operator and through a parenthesized name too), the stb exemptions' reach (each one use in its one file:
the two pow calls, the two fopen calls, the twelve globals, nothing more), the Texture kernel's ImagesDecoded counter
(TextureKernel.cpp only, ahead of piece K8) and the vendored header read whole as the lint reads it, clean in every gate.
Verify runs it beside 'lint pipeline' (the 'lint pipeline self-test' step).

    python -I Tools/Lint/CheckPipelineTest.py

Standard library only.
"""
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))   # -I leaves the script's directory off sys.path
sys.dont_write_bytecode = True    # no __pycache__ in the tree (verify's git status)
import CheckPipeline as cp  # noqa: E402

GATE = 'crt-transcendental'
ROW_FILE = 'Core/Source/Assets/Pipeline/Builders/TextureKernel.cpp'
STB = 'ThirdParty/Stb/stb_image.h'
# stb_image.h's two pow lines as v2.30 has them (lines 1869 and 1895).
STB_LDR_TO_HDR = '         output[i*comp + k] = (float) (pow(data[i*comp+k]/255.0f, stbi__l2h_gamma) * stbi__l2h_scale);'
STB_HDR_TO_LDR = '         float z = (float) pow(data[i*comp+k]*stbi__h2l_scale_i, stbi__h2l_gamma_i) * 255 + 0.5f;'


def hits(text, gate=GATE):
    """The lines (numbers) of Text the gate flags, before exemptions."""
    return [number for number, _ in cp.check_text(text)[gate]]


def flagged_after_exemptions(relative, text, listed=(), gate=GATE):
    """The lines of Text, as the file Relative, that the gate still flags once the lint's ALLOWED is applied."""
    return [number for number, line in cp.check_text(text)[gate]
            if not cp.is_allowed(relative, gate, line, [relative, *listed])]


class RuleTwoGate(unittest.TestCase):
    def test_every_named_function_is_flagged_in_every_spelling(self):
        names = ('pow', 'exp', 'exp2', 'log', 'log2', 'log10', 'sin', 'cos', 'tan')
        for name in names:
            for spelling in (f'{name}(X)', f'{name}f(X)', f'std::{name}(X)', f'std::{name}f(X)', f'::{name}(X)', f'{name} (X)',
                             f'std::{name} (X)', f'::std::{name}(X)', f'({name})(X)', f'(std::{name}f) (X)', f'(::{name})(X)'):
                with self.subTest(spelling=spelling):
                    self.assertEqual(hits(f'const float Y = {spelling};\n'), [1])

    def test_a_call_right_after_an_operator_is_flagged(self):
        # The lookbehind that keeps members (->sin) and other scopes (ns::pow, T<U>::pow) out leaves comparisons, shifts and
        # a ternary's colon written without spaces in.
        for name in ('pow', 'exp', 'log10', 'sinf'):
            for line in (f'if (X>{name}(Y)) {{}}', f'int S = A>>{name}(B);', f'float R = B ? 1.0f :{name}(A);',
                         f'float R = -{name}(A) + !{name}(B);'):
                with self.subTest(line=line):
                    self.assertEqual(hits(line + '\n'), [1])

    def test_calls_of_other_names_members_and_other_namespaces_are_left_alone(self):
        for line in ('log::Info(log::Assets, "x");',            # the engine's log namespace
                     'Curve.sin(A); Curve->cos(B);',             # members
                     'math::pow(A, B); frt::log2(V);',           # another namespace's functions
                     'Traits<float>::pow(A, B); ns::std::exp(A);',  # a class template's, a nested std's
                     'float CKernel::sin (float X);',            # a member's definition
                     'Dialog(); power(X); expected(Y); Exp(Z);',  # longer names, another case
                     'auto Fn = &pow;',                          # not a call
                     'const float Log = 0.0f; float sinValue = Log;'):
            with self.subTest(line=line):
                self.assertEqual(hits(line + '\n'), [])

    def test_comments_and_literals_are_not_code(self):
        text = ('// std::pow(X, 2.4f) as the old code had it\n'
                '/* sin(A) */ const char* Name = "log(x)";\n'
                'const char* Raw = R"(exp2(1))";\n')
        self.assertEqual(hits(text), [])

    def test_the_gate_names_its_rule(self):
        self.assertIn(GATE, cp.GATE_NAMES)
        self.assertIn('rule 2', dict((name, why) for name, _, why in cp.LINE_GATES)[GATE])


class StbExemption(unittest.TestCase):
    def test_stb_images_two_hdr_conversions_are_exempt_in_its_file(self):
        text = STB_LDR_TO_HDR + '\n' + STB_HDR_TO_LDR + '\n'
        self.assertEqual(hits(text), [1, 2], 'both lines are calls the gate sees')
        self.assertEqual(flagged_after_exemptions(STB, text), [])

    def test_the_exemption_is_two_uses_not_the_whole_file(self):
        # A third call in the header, or the same calls in a builder's own file, are flagged.
        self.assertEqual(flagged_after_exemptions(STB, 'float g = (float) pow(x, 2.2f);\n'), [1])
        self.assertEqual(flagged_after_exemptions(STB, STB_LDR_TO_HDR + ' + (float) exp(y);\n'), [1],
                         'a line that mixes the exempt call with another one')
        self.assertEqual(flagged_after_exemptions(ROW_FILE, STB_LDR_TO_HDR + '\n' + STB_HDR_TO_LDR + '\n'), [1, 2])

    def test_each_exemption_has_its_reason_and_is_one_use(self):
        stb = [entry for entry in cp.ALLOWED if entry[0] == STB and entry[1] == GATE]
        self.assertEqual(len(stb), 2)
        for fragment, gate, pattern, reason, unlisted in stb:
            with self.subTest(pattern=pattern):
                self.assertTrue(pattern.startswith(r'\bpow\('), 'one call, never the file')
                self.assertTrue('STBI_NO_HDR' in reason or 'STBI_NO_LINEAR' in reason)
                self.assertIsNone(unlisted)
        self.assertEqual(cp.check_allowed(cp.ALLOWED), [])

    def test_the_exemption_matches_the_vendored_header(self):
        # The patterns name the calls as stb_image.h v2.30 writes them: a reformatted or updated header shows here.
        header = Path(cp.ROOT) / STB
        if not header.is_file():
            self.skipTest(f'no {STB}')
        text = header.read_text(encoding='utf-8', errors='replace')
        found = hits(text)
        self.assertEqual(len(found), 2, f'stb_image.h has {len(found)} rule-2 calls')
        self.assertEqual(flagged_after_exemptions(STB, text), [])


class StbFileAndGlobalExemptions(unittest.TestCase):
    """The other gates' hits in stb_image.h, exempted use by use ahead of the Texture row (lint pipeline would fail the
    moment K8b's row lists the header): stbi__fopen's two non-MSVC calls and stb's twelve mutable globals."""

    def test_the_vendored_header_passes_every_gate(self):
        header = Path(cp.ROOT) / STB
        if not header.is_file():
            self.skipTest(f'no {STB}')
        text = header.read_text(encoding='utf-8', errors='replace')
        found = cp.check_text(text)
        self.assertEqual(len(found['raw-file']), 2, 'stbi__fopen: _wfopen and fopen')
        self.assertEqual(len(found['mutable-global']), 12)
        for gate in cp.GATE_NAMES:
            with self.subTest(gate=gate):
                self.assertEqual(flagged_after_exemptions(STB, text, gate=gate), [])

    def test_each_is_one_use_with_its_reason(self):
        entries = [entry for entry in cp.ALLOWED if entry[0] == STB and entry[1] != GATE]
        self.assertEqual(sorted(gate for _, gate, _, _, _ in entries), ['mutable-global'] * 12 + ['raw-file'] * 2)
        for fragment, gate, pattern, reason, unlisted in entries:
            with self.subTest(pattern=pattern):
                self.assertTrue(pattern.startswith(r'\b'), 'one name, never the file')
                self.assertTrue(reason)
                self.assertIsNone(unlisted)

    def test_another_file_access_or_global_in_the_header_is_flagged(self):
        self.assertEqual(flagged_after_exemptions(STB, '   f = fopen(other, mode);\n', gate='raw-file'), [1])
        self.assertEqual(flagged_after_exemptions(STB, 'static int stbi__new_flag_global = 0;\n', gate='mutable-global'), [1])
        # The same uses in a builder's own file are flagged.
        self.assertEqual(flagged_after_exemptions(ROW_FILE, '   f = fopen(filename, mode);\n', gate='raw-file'), [1])
        self.assertEqual(flagged_after_exemptions(ROW_FILE, 'static int stbi__vertically_flip_on_load_global = 0;\n',
                                                  gate='mutable-global'), [1])


class KernelCounterExemption(unittest.TestCase):
    """The Texture kernel's images-decoded counter (GetImagesDecodedCount, M8 decision 20), named ahead of piece K8."""

    def test_the_counter_is_exempt_in_the_kernels_file_only(self):
        text = 'namespace frt::assets\n{\nstd::atomic<uint64> ImagesDecoded { 0u };\n}\n'
        self.assertEqual(hits(text, 'mutable-global'), [3])
        self.assertEqual(flagged_after_exemptions(ROW_FILE, text, gate='mutable-global'), [])
        self.assertEqual(flagged_after_exemptions('Core/Source/Assets/Pipeline/Builders/TextureBuilder.cpp', text,
                                                  gate='mutable-global'), [3])
        other = 'namespace frt::assets\n{\nstd::atomic<uint64> DecodedBytes { 0u };\n}\n'
        self.assertEqual(flagged_after_exemptions(ROW_FILE, other, gate='mutable-global'), [3])


class TheLintItself(unittest.TestCase):
    def test_the_self_test_passes(self):
        self.assertEqual(cp.self_test(), [])

    def test_a_builder_file_with_a_transcendental_and_a_table_is_flagged_once(self):
        text = ('namespace frt::assets\n{\n'
                'constexpr float SrgbThresholds[2] = { 0.0f, 1.0f };\n'
                'float ToLinear (float V)\n{\n\treturn V <= 0.04045f ? V / 12.92f : std::pow((V + 0.055f) / 1.055f, 2.4f);\n}\n'
                'uint8 ToSrgb8 (float V)\n{\n\treturn SrgbThresholds[V > 0.5f ? 1 : 0] > 0.0f ? 1u : 0u;\n}\n}\n')
        self.assertEqual(flagged_after_exemptions(ROW_FILE, text), [6])
        self.assertEqual(hits(text, 'mutable-global'), [], 'a constexpr table is no global state')


if __name__ == '__main__':
    result = unittest.main(exit=False, verbosity=1).result
    count = result.testsRun
    if result.wasSuccessful():
        print(f'pipeline lint self-test: {count} tests passed')
        sys.exit(0)
    sys.exit(1)
