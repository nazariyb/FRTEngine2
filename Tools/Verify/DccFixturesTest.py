"""Unit tests of Tools/Verify/DccFixtures.py (asset-manager M9c piece V): the Python writers of the editor smoke's DCC
fixtures, read back by independent decoders here - the PSD's header, resources, layer count and PackBits composite, every
PNG's chunks and CRCs and its pixels through zlib, the archives through zipfile (each entry's CRC and the order and methods
of Krita's and OpenRaster's entries) - and the manifest dcc.json: each texture's A and B mean colours, apart by far more than
the tolerance, the .blend part when Blender is found and none when it is not. Two runs write the same bytes. VerifyTest.py
runs these cases (verify's 'verify self-test' step); alone:

    py -3 -I -B Tools/Verify/DccFixturesTest.py

Standard library only.
"""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))   # -I leaves the script's directory off sys.path
sys.dont_write_bytecode = True    # no __pycache__ in the tree (verify's git status)

import ast  # noqa: E402
import io  # noqa: E402
import json  # noqa: E402
import re  # noqa: E402
import struct  # noqa: E402
import tempfile  # noqa: E402
import unittest  # noqa: E402
import zipfile  # noqa: E402
import zlib  # noqa: E402

import DccFixtures as dcc  # noqa: E402


def read_png(data):
    """(width, height, RGBA8 texels) of an 8-bit RGBA non-interlaced PNG with filter-none rows, every chunk's CRC checked."""
    assert data[:8] == b'\x89PNG\r\n\x1a\n', 'no PNG signature'
    at = 8
    chunks = []
    while at < len(data):
        length, = struct.unpack_from('>I', data, at)
        kind = data[at + 4:at + 8]
        body = data[at + 8:at + 8 + length]
        crc, = struct.unpack_from('>I', data, at + 8 + length)
        assert crc == zlib.crc32(kind + body) & 0xFFFFFFFF, f'bad CRC of {kind}'
        chunks.append((kind, body))
        at += 12 + length
    assert [kind for kind, _ in chunks] == [b'IHDR', b'IDAT', b'IEND'], [kind for kind, _ in chunks]
    width, height, depth, colour, _, _, interlace = struct.unpack('>IIBBBBB', chunks[0][1])
    assert (depth, colour, interlace) == (8, 6, 0)
    raw = zlib.decompress(chunks[1][1])
    stride = width * 4 + 1
    assert len(raw) == stride * height
    texels = bytearray()
    for y in range(height):
        assert raw[y * stride] == 0, 'a row filter other than none'
        texels += raw[y * stride + 1:(y + 1) * stride]
    return width, height, bytes(texels)


def unpackbits(data, size):
    """PackBits (Photoshop's RLE) decoded to Size bytes."""
    out = bytearray()
    at = 0
    while len(out) < size:
        n = data[at]
        at += 1
        if n < 128:
            out += data[at:at + n + 1]
            at += n + 1
        elif n > 128:
            out += bytes([data[at]]) * (257 - n)
            at += 1
    assert at == len(data) and len(out) == size, (at, len(data), len(out), size)
    return bytes(out)


def read_psd(data):
    """The PSD's header fields, its resources by id, its layer count and its composite as RGBA8 texels (RLE, 8 bits, RGB + a
    fourth channel)."""
    assert data[:4] == b'8BPS'
    version, channels, height, width, depth, mode = struct.unpack_from('>H6xHIIHH', data, 4)
    at = 26
    colour_mode_bytes, = struct.unpack_from('>I', data, at)
    at += 4 + colour_mode_bytes
    resources_bytes, = struct.unpack_from('>I', data, at)
    at += 4
    resources = {}
    end = at + resources_bytes
    while at < end:
        assert data[at:at + 4] == b'8BIM'
        resource_id, name_length = struct.unpack_from('>HB', data, at + 4)
        at += 7 + name_length
        at += (1 + name_length) % 2
        size, = struct.unpack_from('>I', data, at)
        resources[resource_id] = data[at + 4:at + 4 + size]
        at += 4 + size + size % 2
    assert at == end
    layers_bytes, = struct.unpack_from('>I', data, at)
    layer_info_bytes, layer_count = struct.unpack_from('>Ih', data, at + 4)
    at += 4 + layers_bytes
    compression, = struct.unpack_from('>H', data, at)
    at += 2
    counts = struct.unpack_from(f'>{channels * height}H', data, at)
    at += 2 * channels * height
    planes = []
    for channel in range(channels):
        plane = bytearray()
        for y in range(height):
            count = counts[channel * height + y]
            plane += unpackbits(data[at:at + count], width)
            at += count
        planes.append(plane)
    assert at == len(data), 'bytes after the composite'
    texels = bytes(planes[c][i] for i in range(width * height) for c in range(4))
    return {'version': version, 'channels': channels, 'width': width, 'height': height, 'depth': depth, 'mode': mode,
            'resources': resources, 'layer_info_bytes': layer_info_bytes, 'layer_count': layer_count, 'compression': compression,
            'texels': texels}


class Pixels(unittest.TestCase):
    def test_a_and_b_are_opaque_and_their_means_are_far_apart(self):
        a, b = dcc.make_pixels('A'), dcc.make_pixels('B')
        self.assertEqual(len(a), dcc.SIZE * dcc.SIZE * 4)
        self.assertTrue(all(a[i] == 255 and b[i] == 255 for i in range(3, len(a), 4)))
        mean_a, mean_b = dcc.mean_color(a), dcc.mean_color(b)
        self.assertEqual(mean_a[3], 1.0)
        # Every colour channel moves by more than ten times the tolerance a built mean may differ by.
        self.assertTrue(all(abs(x - y) > 10 * dcc.TOLERANCE for x, y in zip(mean_a[:3], mean_b[:3])), (mean_a, mean_b))

    def test_the_mean_is_linear_through_the_srgb_curve(self):
        flat = bytes((128, 0, 255, 255)) * 4
        self.assertEqual(dcc.mean_color(flat), [round(dcc.srgb_to_linear(128), 5), 0.0, 1.0, 1.0])
        self.assertAlmostEqual(dcc.srgb_to_linear(128), 0.21586, places=4)

    def test_rows_have_flat_runs_and_varied_ones(self):
        a = dcc.make_pixels('A')
        row = lambda y: a[y * dcc.SIZE * 4:(y + 1) * dcc.SIZE * 4]
        self.assertEqual(len(set(row(0)[0::4])), 1)
        self.assertGreaterEqual(len(set(row(dcc.SIZE - 1)[0::4])), 8)


class Png(unittest.TestCase):
    def test_a_png_reads_back_to_its_texels_with_every_crc_right(self):
        texels = dcc.make_pixels('B')
        self.assertEqual(read_png(dcc.make_png(dcc.SIZE, dcc.SIZE, texels)), (dcc.SIZE, dcc.SIZE, texels))

    def test_its_idat_is_a_compressed_zlib_stream(self):
        png = dcc.make_png(dcc.SIZE, dcc.SIZE, dcc.make_pixels('A'))
        idat_length, = struct.unpack_from('>I', png, 33)
        self.assertEqual(png[37:41], b'IDAT')
        self.assertLess(idat_length, dcc.SIZE * dcc.SIZE * 4 // 2, 'not compressed: a stored stream would be as long as its rows')


class Psd(unittest.TestCase):
    def test_the_header_resources_and_layer_count_are_the_cpp_fixtures_merged_transparency_shape(self):
        texels = dcc.make_pixels('A')
        psd = read_psd(dcc.make_psd(dcc.SIZE, dcc.SIZE, texels))
        self.assertEqual((psd['version'], psd['channels'], psd['width'], psd['height'], psd['depth'], psd['mode']), (1, 4, dcc.SIZE, dcc.SIZE, 8, 3))
        self.assertEqual(sorted(psd['resources']), [0x03ED, 0x0421])
        info = psd['resources'][0x0421]
        self.assertEqual(struct.unpack_from('>IB', info, 0), (1, 1), 'version info 1, hasRealMergedData 1')
        self.assertEqual((psd['layer_info_bytes'], psd['layer_count']), (4, -1), 'the layer count -1: merged transparency')
        self.assertEqual(psd['compression'], 1)

    def test_the_composite_decodes_to_the_texels(self):
        for version in ('A', 'B'):
            with self.subTest(version=version):
                texels = dcc.make_pixels(version)
                self.assertEqual(read_psd(dcc.make_psd(dcc.SIZE, dcc.SIZE, texels))['texels'], texels)

    def test_packbits_runs_are_capped_at_128_and_literals_cut_before_a_repeat(self):
        row = bytes([7]) * 300 + bytes(range(200)) + bytes([9]) * 3
        packed = dcc.packbits(row)
        self.assertEqual(unpackbits(packed, len(row)), row)
        self.assertEqual(packed[:2], bytes((257 - 128, 7)))
        self.assertEqual(packed[-2:], bytes((257 - 3, 9)))


class Archives(unittest.TestCase):
    def entries(self, data):
        with zipfile.ZipFile(io.BytesIO(data)) as archive:
            self.assertIsNone(archive.testzip(), 'a CRC does not match')
            return [(info.filename, info.compress_type, archive.read(info)) for info in archive.infolist()]

    def test_a_kra_holds_krita_s_entries_with_the_merged_png_deflated(self):
        png = dcc.make_png(dcc.SIZE, dcc.SIZE, dcc.make_pixels('A'))
        entries = self.entries(dcc.make_kra(png))
        self.assertEqual([name for name, _, _ in entries], ['mimetype', 'maindoc.xml', 'documentinfo.xml', 'Smoke/layers/layer1', 'mergedimage.png',
                                                           'preview.png'])
        self.assertEqual(entries[0][1:], (zipfile.ZIP_STORED, b'application/x-krita'))
        self.assertEqual(entries[4][1:], (zipfile.ZIP_DEFLATED, png))

    def test_an_ora_holds_openraster_s_entries(self):
        png = dcc.make_png(dcc.SIZE, dcc.SIZE, dcc.make_pixels('B'))
        entries = self.entries(dcc.make_ora(png))
        self.assertEqual([name for name, _, _ in entries], ['mimetype', 'stack.xml', 'data/layer0.png', 'mergedimage.png', 'Thumbnails/thumbnail.png'])
        self.assertEqual(entries[0][1:], (zipfile.ZIP_STORED, b'image/openraster'))
        self.assertEqual(entries[3][1:], (zipfile.ZIP_DEFLATED, png))
        self.assertIn(b'src="data/layer0.png"', entries[1][2])

    def test_no_time_and_no_data_descriptor_enters_an_archive(self):
        data = dcc.make_kra(dcc.make_png(4, 4, bytes(64)))
        with zipfile.ZipFile(io.BytesIO(data)) as archive:
            for info in archive.infolist():
                self.assertEqual(info.date_time, (1980, 1, 1, 0, 0, 0))
                self.assertEqual(info.flag_bits & 0x08, 0, f'{info.filename} has a data descriptor')

    def test_the_deflated_merged_png_is_no_stored_stream(self):
        # zipfile's deflate is zlib's: compressed blocks, the shape the C++ writer never makes (an independent encoder).
        with zipfile.ZipFile(io.BytesIO(dcc.make_kra(dcc.make_png(dcc.SIZE, dcc.SIZE, dcc.make_pixels('A'))))) as archive:
            info = archive.getinfo('maindoc.xml')
            self.assertLess(info.compress_size, info.file_size)


class Stage(unittest.TestCase):
    def test_the_stage_holds_a_and_b_of_each_file_and_their_means(self):
        with tempfile.TemporaryDirectory(prefix='frt-dcc-') as root:
            manifest = dcc.write_stage(root)
            written = json.loads((Path(root) / dcc.MANIFEST).read_text(encoding='utf-8'))
            self.assertEqual(written, manifest)
            self.assertEqual((written['format'], written['size'], written['tolerance'], written['blender']), (1, dcc.SIZE, dcc.TOLERANCE, None))
            self.assertEqual([(entry['file'], entry['importer']) for entry in written['textures']],
                             [('Smoke.psd', 'Texture.Psd'), ('Smoke.kra', 'Texture.Krita'), ('Smoke.ora', 'Texture.Krita')])
            for entry in written['textures']:
                with self.subTest(file=entry['file']):
                    a, b = ((Path(root) / version / entry['file']).read_bytes() for version in ('A', 'B'))
                    self.assertNotEqual(a, b)
                    self.assertEqual(len(a) > 0 and len(b) > 0, True)
                    self.assertEqual(entry['a'], dcc.mean_color(dcc.make_pixels('A')))
                    self.assertEqual(entry['b'], dcc.mean_color(dcc.make_pixels('B')))

    def test_the_blender_part_names_the_files_and_the_moves(self):
        with tempfile.TemporaryDirectory(prefix='frt-dcc-') as root:
            textures = Path(root) / dcc.BLEND_DIR / 'textures'
            textures.mkdir(parents=True)
            for name in ('Smoke_rough.png', 'Smoke_color.png', 'Determinism_attr_uva.png'):
                (textures / name).write_bytes(b'png')
            manifest = dcc.write_stage(root, dcc.blender_manifest(root, '5.3.1 6dba84d904e6 io_scene_gltf2 5.3.43'))
            blender = json.loads((Path(root) / dcc.MANIFEST).read_text(encoding='utf-8'))['blender']
            self.assertEqual(blender, manifest['blender'])
            self.assertEqual((blender['dir'], blender['model'], blender['library'], blender['determinism']),
                             ('Blend', 'Smoke.blend', 'SmokeLib.blend', 'Determinism.blend'))
            # The model's own PNGs travel with it, sorted; the determinism case's do not (the smoke copies no Determinism.blend).
            self.assertEqual(blender['files'], ['Smoke.blend', 'SmokeLib.blend', 'textures/Smoke_color.png', 'textures/Smoke_rough.png'])
            self.assertEqual(blender['b'], {'model': 'C/Smoke.blend', 'modelMove': 0.1, 'library': 'B/SmokeLib.blend', 'libraryMove': 0.25})
            self.assertEqual(blender['a'], {'positions': 21, 'boundsMin': [-1.0, -1.0, -1.0], 'boundsMax': [4.0, 1.0, 4.0], 'boundsTolerance': 0.1})

    def test_the_a_shape_is_make_fixtures_scene(self):
        # BLEND_MODEL_POSITIONS and BLEND_MODEL_BOUNDS worked out again from make_fixtures.py's own text (build_main's objects,
        # cube_mesh's corners, quad_mesh's half size 1), so a change of the scene there fails here before a smoke run does.
        text = (Path(__file__).resolve().parents[1] / 'Blender' / 'Tests' / 'make_fixtures.py').read_text(encoding='utf-8')
        corners = re.search(r'def cube_mesh\(name\):\s+vertices = (\[[^\]]*\])', text)
        self.assertIsNotNone(corners)
        cube = ast.literal_eval(corners.group(1))
        main = text[text.index('def build_main('):]
        main = main[:main.index('\ndef ')]   # build_main's body: the smoke's Smoke.blend (the determinism case adds its own)
        quads = {name: ast.literal_eval(offset) for name, offset in re.findall(r'quad_mesh\("(\w+)", (\([^)]*\))\)', main)}
        self.assertEqual(sorted(quads), ['HiddenMesh', 'PanelMesh', 'PropMesh'])
        self.assertIn('hidden.hide_set(True', main)                     # the hidden quad: not exported
        self.assertIn('add_object("Prop", quad_mesh("PropMesh"', main)  # in the Props collection: exported
        self.assertIn('subdivision.levels = 1', main)                    # the panel's quad: a 3 x 3 grid
        self.assertIn('second = bpy.data.scenes.new("Second")', main)    # its triangle: not the active scene
        exported = [tuple(corner) for corner in cube]
        for name in ('PanelMesh', 'PropMesh'):
            ox, oy, oz = quads[name]
            exported += [(ox + dx, oy + dy, oz) for dx in (-1, 1) for dy in (-1, 1)]
        positions = len(cube) + 9 + 4
        engine = [(x, z, -y) for x, y, z in exported]   # Blender's z up, the glTF import's y up
        low = tuple(min(p[i] for p in engine) for i in range(3))
        high = tuple(max(p[i] for p in engine) for i in range(3))
        self.assertEqual(positions, dcc.BLEND_MODEL_POSITIONS)
        self.assertEqual((low, high), dcc.BLEND_MODEL_BOUNDS)

    def test_the_make_fixtures_arguments_name_every_blend_file_the_stage_needs(self):
        # The brief's one run (amendment C3): the library and its B, main and its geometry-moved C, and the determinism case.
        self.assertEqual(dcc.BLEND_CASES.split(','), ['lib', 'lib-b', 'main', 'main-c', 'determinism'])
        self.assertEqual(dcc.BLEND_ARGUMENTS, ('--name', 'main=Smoke', '--name', 'determinism=Determinism', '--lib-name', 'SmokeLib'))

    def test_two_runs_write_the_same_bytes(self):
        with tempfile.TemporaryDirectory(prefix='frt-dcc-') as first, tempfile.TemporaryDirectory(prefix='frt-dcc-') as second:
            dcc.write_stage(first)
            dcc.write_stage(second)
            files = sorted(path.relative_to(first) for path in Path(first).rglob('*') if path.is_file())
            self.assertEqual(len(files), 7)
            for relative in files:
                self.assertEqual((Path(first) / relative).read_bytes(), (Path(second) / relative).read_bytes(), str(relative))


if __name__ == '__main__':
    sys.stdout.reconfigure(encoding='utf-8')
    unittest.main(verbosity=1)
