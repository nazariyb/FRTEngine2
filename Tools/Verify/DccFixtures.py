"""The DCC source fixtures FRT.bat verify writes (asset-manager M9c piece V; decision 54, the brief's "Fixtures" section): a
Photoshop file and Krita and OpenRaster archives, made by Python's standard library alone, for the editor smoke's DCC step on
a scratch copy (Editor/Source/EditorSmokeTest.cpp, SDccSmoke) and verify's AssetTool steps over it. Nothing binary is
committed: verify writes them at run time into <copy>/Local/Smoke/Dcc/.

It is a second, independent writer beside Core-Test's C++ one (Core-Test/Assets/DccFixtures.h: MakePsd, MakeZip, MakeKra,
MakeOra), so the engine's readers - the PSD composite reader (Builders/PsdKernel.h) and the zip reader (Pipeline/ZipRead.h)
- also read files another encoder made: the archives go through zipfile, whose deflate is zlib's (dynamic Huffman blocks,
which the C++ writer never emits), and the PNGs through zlib.compress. The shapes are the C++ fixtures' ones that the
importers read (Texture.Psd, Texture.Krita):
  - the .psd: version 1, RGB, 8 bits, 4 channels, the layer section's layer count -1 (the fourth channel is the composite's
    merged transparency, every alpha 255 here, so nothing is un-matted), image resources 0x03ED (resolution) and 0x0421
    (version info, hasRealMergedData 1), the composite PackBits RLE - MakePsd's "RGBA8 RLE with merged transparency";
  - the .kra: mimetype "application/x-krita" stored first, maindoc.xml, documentinfo.xml and a layer deflated, the root
    mergedimage.png deflated, preview.png stored - MakeKraEntries' entries;
  - the .ora: mimetype "image/openraster" stored first, stack.xml deflated, data/layer0.png, the root mergedimage.png and
    Thumbnails/thumbnail.png - MakeOra's entries.
Each file has an A and a B version of the same size and different colours (SIZE x SIZE RGBA texels of a pattern with flat
runs and varied ones), so a save from A to B moves its texture's mean colour, which dcc.json gives for each: the mean the
Texture builder writes for an sRGB texture (TextureKernel.cpp's BuildTextureMips: the box chain filtered in linear space,
its last mip's texel through the sRGB table), here the linear mean of every texel, within TOLERANCE of the built one (each
mip level rounds to bytes).

The .blend files are not this file's: verify makes them with Tools/Blender/Tests/make_fixtures.py in one Blender run, when
Blender is found, and write_stage records them in dcc.json (blender_manifest: what the smoke's B saves move, the numbers
make_fixtures.py uses).

    py -3 -I -B Tools/Verify/DccFixtures.py <stage directory>      (writes A/, B/ and dcc.json without .blend files)

Standard library only (struct, zlib, zipfile); deterministic (no time, no random state: two runs write the same bytes);
imported by Verify.py and VerifyTest.py after sys.dont_write_bytecode is set, and run with -I -B: no __pycache__.
"""
import sys
sys.dont_write_bytecode = True

import io
import json
import struct
import zipfile
import zlib
from pathlib import Path

SIZE = 64                    # every texture fixture is SIZE x SIZE
FORMAT = 1                   # dcc.json's format
TOLERANCE = 0.02             # how far a built texture's mean colour may be from dcc.json's (linear, each channel)
MANIFEST = 'dcc.json'
STEM = 'Smoke'
TEXTURES = (                 # (file, its importer)
    (f'{STEM}.psd', 'Texture.Psd'),
    (f'{STEM}.kra', 'Texture.Krita'),
    (f'{STEM}.ora', 'Texture.Krita'),
)
# The A and B base colours (sRGB bytes): A reddish, B bluish, so every channel's mean moves between them by far more than
# TOLERANCE.
BASES = {'A': (200, 60, 40), 'B': (40, 160, 210)}
# The .blend files of the smoke and verify's AssetTool steps, made by make_fixtures.py in one run (the brief's V section,
# after the orchestrator's amendment C3): the smoke's B of Smoke.blend is make_fixtures.py's C/Smoke.blend (case main-c,
# one vertex of the file's own mesh PanelMesh moved by 0.1), the library's B is B/SmokeLib.blend (case lib-b, one vertex of
# LibMesh moved by 0.25); Determinism.blend is the determinism case.
BLEND_DIR = 'Blend'           # below the stage: make_fixtures.py's <out>
BLEND_MODEL = f'{STEM}.blend'
BLEND_LIBRARY = f'{STEM}Lib.blend'
BLEND_DETERMINISM = 'Determinism.blend'
BLEND_CASES = 'lib,lib-b,main,main-c,determinism'
BLEND_ARGUMENTS = ('--name', 'main=Smoke', '--name', 'determinism=Determinism', '--lib-name', 'SmokeLib')
BLEND_MODEL_MOVE = 0.1       # make_fixtures.py's main-c: PanelMesh's vertex 0, z + 0.1 (the export's Subdivision spreads it: no
                             # position of the exported mesh moves further; 0.067 the most with Blender 5.3.1)
BLEND_LIBRARY_MOVE = 0.25    # make_fixtures.py's lib-b: LibMesh's vertex 0, z + 0.25
# What Smoke.blend's A export holds, worked out from make_fixtures.py's scene (build_main: cube_mesh, quad_mesh and their
# offsets) and frt_export.py's defaults (the active scene only, hidden objects left out, modifiers applied), so the smoke's
# loads are judged against the scene rather than against an earlier run:
# - its distinct positions: the linked cube's 8, the panel's 9 (one quad, Subdivision level 1: a 3 x 3 grid) and the Props
#   collection's quad's 4; the hidden quad (4 more) and the second scene's triangle (3 more) are not exported;
# - its bounds, in the engine's axes as the glTF import gives them (Blender's x, z, -y): the cube's -1 .. 1 on every axis; the
#   panel (Blender x 2 .. 4) reaches x 4, less what the Subdivision's limit surface rounds off its outer edge (3.917 with Blender
#   5.3.1: within the tolerance); the Props quad (Blender y -4 .. -2) reaches z 4. The hidden quad would reach z -4.
# No save of the smoke changes them: the panel's vertex and the cube's corner move inside those bounds.
BLEND_MODEL_POSITIONS = 8 + 9 + 4
BLEND_MODEL_BOUNDS = ((-1.0, -1.0, -1.0), (4.0, 1.0, 4.0))
BLEND_BOUNDS_TOLERANCE = 0.1


# ---------------- Pixels ----------------

def make_pixels(version, size=SIZE):
    """SIZE x SIZE RGBA8 texels (rows top to bottom) of version 'A' or 'B': its base colour in the first quarter of the rows
    (flat runs, PackBits' repeats), then the base plus a small pattern of each texel's position (literal runs); alpha 255."""
    base = BASES[version]
    out = bytearray()
    for y in range(size):
        for x in range(size):
            if y < size // 4:
                out += bytes((*base, 255))
                continue
            delta = (x * 7 + y * 13) % 24 - 12
            out += bytes((*(max(0, min(255, c + delta * (i + 1) // 3)) for i, c in enumerate(base)), 255))
    return bytes(out)


def srgb_to_linear(byte):
    """An sRGB byte as the engine's table reads it (the sRGB transfer function)."""
    c = byte / 255.0
    return c / 12.92 if c <= 0.04045 else ((c + 0.055) / 1.055) ** 2.4


def mean_color(rgba):
    """The linear mean colour of RGBA8 texels as an sRGB texture's (r, g, b in linear space, a / 255), rounded to 5 places."""
    count = len(rgba) // 4
    sums = [0.0, 0.0, 0.0, 0.0]
    for i in range(count):
        for channel in range(3):
            sums[channel] += srgb_to_linear(rgba[4 * i + channel])
        sums[3] += rgba[4 * i + 3] / 255.0
    return [round(value / count, 5) for value in sums]


# ---------------- PNG ----------------

def make_png(width, height, rgba):
    """An RGBA PNG (8 bits a channel, no interlace, filter none) of Rgba, its IDAT zlib-compressed at level 9."""
    raw = bytearray()
    stride = width * 4
    for y in range(height):
        raw.append(0)
        raw += rgba[y * stride:(y + 1) * stride]

    def chunk(kind, data):
        return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data) & 0xFFFFFFFF)

    header = struct.pack('>IIBBBBB', width, height, 8, 6, 0, 0, 0)
    return b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', header) + chunk(b'IDAT', zlib.compress(bytes(raw), 9)) + chunk(b'IEND', b'')


# ---------------- Photoshop ----------------

def packbits(row):
    """A PackBits row (Photoshop's RLE), as DccFixtures.cpp's PackBits writes it: runs of three or more equal bytes as
    repeats, the rest as literals, at most 128 bytes a run."""
    def run_at(at):
        end = at + 1
        while end < len(row) and row[end] == row[at] and end - at < 128:
            end += 1
        return end - at

    out = bytearray()
    at = 0
    while at < len(row):
        run = run_at(at)
        if run >= 3:
            out += bytes((257 - run, row[at]))
            at += run
            continue
        end = at
        while end < len(row) and end - at < 128 and (end == at or run_at(end) < 3):
            end += 1
        out.append(end - at - 1)
        out += row[at:end]
        at = end
    return bytes(out)


def psd_resource(resource_id, data):
    """One image resource block: "8BIM", the id, an empty Pascal name (two bytes), the size, the data padded to even."""
    return b'8BIM' + struct.pack('>HBBI', resource_id, 0, 0, len(data)) + data + (b'\0' if len(data) % 2 else b'')


def psd_unicode(text):
    return struct.pack('>I', len(text)) + text.encode('utf-16-be')


def make_psd(width, height, rgba):
    """A Photoshop file of Rgba: RGB, 8 bits, 4 channels, the layer count -1 (merged transparency), the composite PackBits
    RLE (the byte counts of every row of every channel, then the rows), resources 0x03ED and 0x0421 (hasRealMergedData 1)."""
    channels = 4
    header = b'8BPS' + struct.pack('>H6xHIIHH', 1, channels, height, width, 8, 3)
    resources = psd_resource(0x03ED, bytes((0, 72, 0, 0, 0, 1, 0, 1, 0, 72, 0, 0, 0, 1, 0, 1)))
    info = struct.pack('>IB', 1, 1) + psd_unicode('Adobe Photoshop') + psd_unicode('Adobe Photoshop 2027') + struct.pack('>I', 1)
    resources += psd_resource(0x0421, info)
    # The layer and mask section: the layer info (its length 4, the count -1, padding: no layer records, which the readers do
    # not read), then an empty global layer mask info.
    layers = struct.pack('>IhHI', 4, -1, 0, 0)
    counts = bytearray()
    rows = bytearray()
    for channel in range(channels):
        for y in range(height):
            row = bytes(rgba[(y * width + x) * 4 + channel] for x in range(width))
            packed = packbits(row)
            counts += struct.pack('>H', len(packed))
            rows += packed
    return (header + struct.pack('>I', 0) + struct.pack('>I', len(resources)) + resources + struct.pack('>I', len(layers)) + layers
            + struct.pack('>H', 1) + bytes(counts) + bytes(rows))


# ---------------- Krita and OpenRaster ----------------

def zip_archive(entries):
    """A zip archive of Entries ((name, bytes, deflated) in order) through zipfile, every entry dated 1980-01-01 (no time
    enters the bytes) with the same system and attributes on every platform."""
    buffer = io.BytesIO()
    with zipfile.ZipFile(buffer, 'w') as archive:
        for name, data, deflated in entries:
            info = zipfile.ZipInfo(name, date_time=(1980, 1, 1, 0, 0, 0))
            info.create_system = 0
            info.external_attr = 0
            info.compress_type = zipfile.ZIP_DEFLATED if deflated else zipfile.ZIP_STORED
            archive.writestr(info, data, compresslevel=9 if deflated else None)
    return buffer.getvalue()


def make_kra(png, size=SIZE):
    """A Krita document whose root mergedimage.png is Png: mimetype stored first, maindoc.xml, documentinfo.xml and a layer
    deflated, mergedimage.png deflated, preview.png stored."""
    maindoc = ('<?xml version="1.0" encoding="UTF-8"?>\n<DOC xmlns="http://www.calligra.org/DTD/krita" syntaxVersion="2.0" '
               f'kritaVersion="5.3.5"><IMAGE width="{size}" height="{size}" mime="application/x-kra" name="Smoke"/></DOC>\n')
    preview = make_png(4, 4, bytes(range(64)))
    return zip_archive([
        ('mimetype', b'application/x-krita', False),
        ('maindoc.xml', maindoc.encode('utf-8'), True),
        ('documentinfo.xml', b'<document-info/>\n', True),
        ('Smoke/layers/layer1', bytes([0x5A]) * 300, True),
        ('mergedimage.png', png, True),
        ('preview.png', preview, False),
    ])


def make_ora(png, size=SIZE):
    """An OpenRaster image whose root mergedimage.png is Png: mimetype stored first, stack.xml deflated, data/layer0.png (the
    same PNG), mergedimage.png deflated and Thumbnails/thumbnail.png stored."""
    stack = (f"<?xml version='1.0' encoding='UTF-8'?>\n<image version=\"0.0.5\" w=\"{size}\" h=\"{size}\"><stack><layer name=\"Layer 1\" "
             'src="data/layer0.png"/></stack></image>\n')
    thumbnail = make_png(4, 4, bytes(range(64, 128)))
    return zip_archive([
        ('mimetype', b'image/openraster', False),
        ('stack.xml', stack.encode('utf-8'), True),
        ('data/layer0.png', png, True),
        ('mergedimage.png', png, True),
        ('Thumbnails/thumbnail.png', thumbnail, False),
    ])


# ---------------- The stage ----------------

def make_texture_file(name, version):
    """The bytes of fixture Name (Smoke.psd, Smoke.kra or Smoke.ora) in Version ('A' or 'B'), and its texels."""
    rgba = make_pixels(version)
    suffix = Path(name).suffix.lower()
    if suffix == '.psd':
        return make_psd(SIZE, SIZE, rgba), rgba
    png = make_png(SIZE, SIZE, rgba)
    if suffix == '.kra':
        return make_kra(png), rgba
    if suffix == '.ora':
        return make_ora(png), rgba
    raise ValueError(f'no fixture is named {name}')


def blender_manifest(stage, version):
    """dcc.json's .blend part, once make_fixtures.py wrote BLEND_CASES with BLEND_ARGUMENTS below Stage/BLEND_DIR: the files the
    smoke copies into the project as A (the model, its library and the model's own PNGs - Blender keeps paths below the
    .blend's folder relative, so they keep theirs), the A export's shape (its distinct positions and bounds: BLEND_MODEL_POSITIONS,
    BLEND_MODEL_BOUNDS), each one's B below BLEND_DIR, and how far each save moves a vertex (by make_fixtures.py's numbers: the
    library's cube corner exactly, the model's panel vertex at most, as the export's Subdivision spreads it); Version is
    Blender's (`assets status --json`'s, empty while its identity is not known)."""
    folder = Path(stage) / BLEND_DIR
    textures = sorted(f'textures/{path.name}' for path in (folder / 'textures').glob(f'{STEM}_*.png'))
    return {
        'version': version,
        'dir': BLEND_DIR,
        'model': BLEND_MODEL,
        'library': BLEND_LIBRARY,
        'determinism': BLEND_DETERMINISM,
        'files': [BLEND_MODEL, BLEND_LIBRARY, *textures],
        'a': {'positions': BLEND_MODEL_POSITIONS, 'boundsMin': list(BLEND_MODEL_BOUNDS[0]), 'boundsMax': list(BLEND_MODEL_BOUNDS[1]),
              'boundsTolerance': BLEND_BOUNDS_TOLERANCE},
        'b': {'model': f'C/{BLEND_MODEL}', 'modelMove': BLEND_MODEL_MOVE, 'library': f'B/{BLEND_LIBRARY}', 'libraryMove': BLEND_LIBRARY_MOVE},
    }


def write_stage(root, blender=None):
    """Writes Root/A/ and Root/B/ with Smoke.psd, Smoke.kra and Smoke.ora, and Root/dcc.json, the manifest the smoke reads:
    each texture's importer and its A and B mean colours (mean_color), TOLERANCE, the texture size, and Blender's part (None:
    no .blend files; else blender_manifest's dict, the .blend files themselves already below Root/BLEND_DIR). Returns the
    manifest."""
    root = Path(root)
    textures = []
    for name, importer in TEXTURES:
        entry = {'file': name, 'importer': importer}
        for version in ('A', 'B'):
            data, rgba = make_texture_file(name, version)
            folder = root / version
            folder.mkdir(parents=True, exist_ok=True)
            (folder / name).write_bytes(data)
            entry[version.lower()] = mean_color(rgba)
        textures.append(entry)
    manifest = {'format': FORMAT, 'size': SIZE, 'tolerance': TOLERANCE, 'textures': textures, 'blender': blender}
    (root / MANIFEST).write_text(json.dumps(manifest, indent=1) + '\n', encoding='utf-8', newline='\n')
    return manifest


def main(argv):
    if len(argv) != 1:
        print('usage: DccFixtures.py <stage directory>', file=sys.stderr)
        return 2
    manifest = write_stage(argv[0])
    print(f'[dcc] wrote {", ".join(entry["file"] for entry in manifest["textures"])} (A and B) and {MANIFEST} to {argv[0]}')
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
