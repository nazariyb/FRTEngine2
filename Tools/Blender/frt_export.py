r"""FRTEngine2's Blender export script: the Blender side of the external-tool bridge (design 7.12; M9c decisions 19-21).

The engine's bridge (Core/Source/Assets/Tools/ToolBridge.cpp, BlenderTool.cpp) starts Blender as

    blender --background --factory-startup --disable-autoexec --offline-mode --python-use-system-env
            --python-exit-code 1 --python <engine>/Tools/Blender/frt_export.py -- --pipe \\.\pipe\frt-<host pid>-blender-<n>

with PYTHONHASHSEED=0, PYTHONNOUSERSITE=1, a private BLENDER_USER_RESOURCES and a private temporary folder. This script
connects to that pipe, says hello, then serves one export request at a time until the host closes the pipe.

**This file's hash keys every export.** The bridge hashes these bytes (BLAKE3-160) before it starts each Blender, and the
hash is part of the key of every Blender Translate step (decision 23). Any edit, a comment included, re-exports every
.blend of every project on its next build. Edit it only for a change you mean; a change of the command line, the
environment or the export message's fields also bumps BlenderTool.cpp's BridgeVersion.

The protocol (decision 20; Core/Source/Assets/Tools/ToolProtocol.h): frames of a little-endian uint32 length and that
many bytes of UTF-8 JSON (ASCII here: every other character is escaped), one object per frame, at most 64 MiB.
  - hello (first): version_string, build_hash, exporter_version, python, hash_randomization, missing_arguments.
  - export (from the host): id, source, out_dir, settings, and in the engine's dev builds only delay_ms and crash.
  - exported: id, files (written below out_dir, '/'-separated), inputs (path, exists, size, mtime_ns, ino),
    passthrough (file, source), warnings.
  - failed: id, message.
Before each reply the script flushes both streams and writes "[frt-export] end <id>" to each, so the host can tell which
output lines belong to which request.

Per request (decision 21):
  - bpy.ops.wm.open_mainfile(load_ui=False, use_scripts=False) replaces the whole file state, so nothing leaks between
    exports; after the reply, read_homefile(use_empty=True, use_factory_startup=True) drops the file's data again, and
    Blender's memory cache (what Import nodes read, which open_mainfile keeps) is emptied (reset()).
  - It never saves, never unpacks, never writes beside the source: only into out_dir.
  - The settings (by name, as text; names ignore case): Scene (empty: the file's active scene), Collection (empty: the
    whole scene), ApplyModifiers ("true"/"false", default true), IncludeHidden (default false). Any other name fails the
    request: the engine sends exactly these.
  - The exporter's arguments, each for a reason:
      export_format='GLTF_SEPARATE'   a .gltf, a .bin and image files the engine's glTF translation reads; its enum is
                                      dynamic, so it is always passed;
      use_active_scene=True           one scene: the file's active one, or Scene's through a context override (the
                                      exporter's default exports every scene);
      use_active_collection=False,
      collection=<Collection>         the whole scene, or only the named collection's objects (the collection exporter);
      export_apply=<ApplyModifiers>   modifiers applied, as the artist sees the mesh;
      use_visible=not IncludeHidden   hidden objects left out unless asked for;
      export_animations=False         the engine imports no animation yet; skins and morph targets keep the defaults;
      export_yup=True                 glTF's own +Y up, which the engine's glTF translation expects;
      export_extras=False             custom properties are not part of the engine's model;
      will_save_settings=False        nothing is written into the .blend's scene;
      export_image_format='AUTO'      PNG stays PNG and JPEG JPEG: an image's bytes pass through when nothing composes it;
      export_materials='EXPORT'       materials and their textures, which the engine builds;
      export_keep_originals=False     every image written into out_dir: with it on, Blender 5.3 drops missing, packed-only
                                      and other-drive images and turns channel packing off;
      export_compressed_images_fallback=True
                                      a WebP image is also written as a PNG, the texture's source, which the engine
                                      builds: without it the exporter moves the image into EXT_texture_webp and writes
                                      the texture with no source, so the material's slot gets no texture and nothing says
                                      so. (A KTX2 gets a PNG too, but the engine follows KHR_texture_basisu over the
                                      source, as Assimp does, and reads no KTX2: that slot has no texture, with a warning
                                      here and one from the engine.) Older exporters call it
                                      export_image_webp_fallback (5.1's API reference; ARGUMENT_SPELLINGS): either is
                                      passed, and an exporter with neither lacks it.
  - Inputs, from typed data (never bpy.utils.blend_paths, which reports copy-buffer leftovers): libraries (statted right
    after the file is opened), then images (file, sequence and UDIM tiles; not packed ones), fonts, sounds, volumes, cache
    files, geometry-nodes bakes on disk, the files geometry-nodes Import nodes read (OBJ, PLY, STL, CSV, Text, VDB...:
    a geometry node group's GeometryNodeImport* node whose Path is not linked, resolved against the group's file), disk
    point caches and fluid caches (statted right before the export). Each with os.stat's size, st_mtime_ns and the low 64
    bits of st_ino; a missing one with exists false. Blender evaluates the modifiers when it opens the file, so Import
    nodes have read their files before that stat: they read them again after it (reread_imported_files: the memory cache
    emptied, their objects evaluated again by the export), so a file replaced in between exports as it is. A kind it
    cannot follow (a movie; an Import node whose Path is computed) is a warning.
  - Image file names: the exporter names each image file it writes after its file's stem or its image datablocks' names,
    adding "-<n>" while a name is taken. Two of its names go wrong on Windows, so the script names them (adjusted_name, in
    place of ImageData.set_adjusted_name while the export runs): a datablock name's '/', '\\', ':' and the other characters
    no file name holds become '_' (else "../x" is written outside out_dir), a device name ("CON") gets a '_' first, and a
    name taken but for case is taken (else "Wood.png" and the PNG written of "wood.webp" are one file, the second write
    replacing the first). Every other name is the exporter's own. A written image outside out_dir, or two images in one
    file, fail the request (an exporter that names its images otherwise).
  - Pass-through images: a written image that is a byte-equal copy of the existing, unpacked file image it was written
    from is reported with that file, so the engine reads the file itself and never the copy; the .gltf is not changed.
    The exporter names a written image after its file's stem when every channel comes from one PNG or JPEG file, else
    after the image datablocks it is made of (joined by '-'), so the source is the file of the datablock of that name
    (else a file of that stem) with the written bytes; among several, the one an exported material's image node uses; a
    match that stays ambiguous reports nothing, and the image stays a written file (its pixels are the same either way).
    A file that also feeds a written image that is no copy (one the exporter composed from it, alone or with other
    images, or the PNG it wrote for a WebP) is no pass-through: its edits change that image, so the engine must read it
    as an input. A source the exporter's record does not name for that image (a file of its stem that only holds its
    bytes) is no pass-through of it either. Files are compared by identity (volume and file index): two datablocks may
    name one file by two spellings (an 8.3 alias, a link). What fed each written image is the exporter's own record
    (ImageRecord: a user extension's gather_image_hook; a UDIM tile's own file for a tile), shared by the images of one
    texture (its source and its EXT_texture_webp or KHR_texture_basisu image); for an image it did not record, a file
    whose stem, or the name of an image datablock of it, is in the written image's name feeds it.
  - Warnings: scripted drivers left off (--disable-autoexec), images a material uses that the export lacks, each written
    image that is neither PNG nor JPEG (the engine reads neither WebP nor KTX2: the warning names its image datablocks), a
    file saved by a newer Blender, input kinds not followed.
  - hello's missing_arguments lists the arguments above that this Blender's exporter lacks: the engine then reports the
    tool unavailable.

Python 3 only, the standard library and bpy, one file that imports no sibling, ASCII source, and no bytecode written
anywhere (the first statement below).
"""
import sys
sys.dont_write_bytecode = True

import contextlib
import ctypes
import importlib
import json
import os
import re
import stat
import struct
import time
import traceback
import types
import urllib.parse

import bpy


FRAME_MAX = 64 * 1024 * 1024
MARKER = "[frt-export] end {}"
INO_MASK = (1 << 64) - 1
RECORD_ADDON = "frt_export_image_record"   # the add-on name the exporter's image record is registered under (ImageRecord)
EXPORTER_ARGUMENTS = ("filepath", "export_format", "use_active_scene", "use_active_collection", "collection", "export_apply",
                      "use_visible", "export_animations", "export_yup", "export_extras", "will_save_settings",
                      "export_image_format", "export_materials", "export_keep_originals", "export_compressed_images_fallback")
# An argument's spellings, newest first: an exporter that knows one of them has the argument (hello), and the export passes
# the first it knows.
ARGUMENT_SPELLINGS = {"export_compressed_images_fallback": ("export_compressed_images_fallback", "export_image_webp_fallback")}
IMAGE_MAGICS = ((b"\x89PNG\r\n\x1a\n", "PNG"), (b"\xff\xd8\xff", "JPEG"), (b"\xabKTX 2", "KTX2"))
# A written image's file name (safe_stem): the characters no Windows file name holds - the path separators among them, so a
# "../" never climbs out of out_dir - and the device names Windows reserves, whatever follows their first '.'.
UNSAFE_NAME = re.compile(r'[<>:"/\\|?*\x00-\x1f]')
RESERVED_NAMES = frozenset(["con", "prn", "aux", "nul"]
                           + [f"{kind}{n}" for kind in ("com", "lpt") for n in "123456789\u00b9\u00b2\u00b3"])
# Where io_scene_gltf2 keeps ImageData, whose set_adjusted_name names every image file it writes (5.3; 4.x).
IMAGE_DATA_MODULES = ("io_scene_gltf2.io.exp.image_data", "io_scene_gltf2.io.exp.gltf2_io_image_data")
SETTINGS = {"scene": "Scene", "collection": "Collection", "applymodifiers": "ApplyModifiers", "includehidden": "IncludeHidden"}
BOOL_SETTINGS = ("ApplyModifiers", "IncludeHidden")
DRIVER_OWNERS = ("objects", "meshes", "materials", "node_groups", "shape_keys", "armatures", "cameras", "lights", "worlds",
                 "scenes", "curves", "textures", "particles", "lattices", "metaballs", "speakers", "volumes", "pointclouds",
                 "hair_curves", "grease_pencils", "grease_pencils_v3", "linestyles")


class ProtocolError(Exception):
    pass


class RequestError(Exception):
    pass


# ---------------- The pipe ----------------

class Pipe:
    """The host's named pipe, opened as a plain binary file: short reads and writes are looped, EOF ends the script."""

    def __init__(self, path):
        self.file = open(path, "r+b", buffering=0)

    def read_exact(self, count):
        chunks = []
        while count > 0:
            chunk = self.file.read(count)
            if not chunk:
                return None
            chunks.append(chunk)
            count -= len(chunk)
        return b"".join(chunks)

    def read_message(self):
        header = self.read_exact(4)
        if header is None:
            return None
        (length,) = struct.unpack("<I", header)
        if length == 0 or length > FRAME_MAX:
            raise ProtocolError(f"a frame of {length} bytes")
        body = self.read_exact(length)
        if body is None:
            return None
        message = json.loads(body.decode("utf-8"))
        if not isinstance(message, dict):
            raise ProtocolError("a frame that is not a JSON object")
        return message

    def write_message(self, message):
        body = json.dumps(message, ensure_ascii=True, separators=(",", ":")).encode("ascii")
        if len(body) > FRAME_MAX:
            raise ProtocolError(f"a reply of {len(body)} bytes")
        view = memoryview(struct.pack("<I", len(body)) + body)
        while view:
            written = self.file.write(view)
            view = view[written:]


def flush_streams():
    """Python's and the C runtime's buffered output, so a marker follows every line of its request."""
    sys.stdout.flush()
    sys.stderr.flush()
    if sys.platform == "win32":
        try:
            ctypes.cdll.ucrtbase.fflush(None)
        except (OSError, AttributeError):
            pass


def write_marker(request_id):
    flush_streams()
    marker = MARKER.format(request_id)
    print(marker, file=sys.stdout, flush=True)
    print(marker, file=sys.stderr, flush=True)


# ---------------- hello ----------------

def ensure_exporter():
    if not hasattr(bpy.types, "EXPORT_SCENE_OT_gltf"):
        import addon_utils
        addon_utils.enable("io_scene_gltf2", default_set=False, persistent=False)


def exporter_version():
    module = sys.modules.get("io_scene_gltf2")
    if module is None:
        import addon_utils
        module = next((m for m in addon_utils.modules() if m.__name__.split(".")[-1] == "io_scene_gltf2"), None)
    version = getattr(module, "bl_info", {}).get("version") if module is not None else None
    return ".".join(str(part) for part in version) if version else ""


def exporter_arguments():
    """The names of the glTF exporter operator's arguments (empty when they cannot be read)."""
    try:
        return set(bpy.ops.export_scene.gltf.get_rna_type().properties.keys())
    except (AttributeError, KeyError, RuntimeError):
        return set()


def spelling(name, known):
    """The spelling of exporter argument name that known holds (ARGUMENT_SPELLINGS), or None."""
    return next((alias for alias in ARGUMENT_SPELLINGS.get(name, (name,)) if alias in known), None)


def hello():
    known = exporter_arguments()
    return {
        "type": "hello",
        "version_string": bpy.app.version_string,
        "build_hash": bpy.app.build_hash.decode("ascii", errors="replace"),
        "exporter_version": exporter_version(),
        "python": sys.version.split()[0],
        "hash_randomization": int(sys.flags.hash_randomization),
        "missing_arguments": [name for name in EXPORTER_ARGUMENTS if spelling(name, known) is None],
    }


# ---------------- Paths and inputs ----------------

def resolve(path, library):
    """A datablock's file path as an absolute path: "//" is relative to the file the datablock comes from."""
    if path.startswith("//"):
        base = os.path.dirname(library_path(library)) if library is not None else os.path.dirname(bpy.data.filepath)
        path = os.path.join(base, path[2:])
    return os.path.normpath(os.path.abspath(path))


def library_path(library):
    """A library's absolute path. Blender rewrites every library's filepath relative to the opened file when it loads it,
    indirect ones too (seen on 5.3.1: "//..\\l2.blend" in l1.blend reads "//deep\\l2.blend" in the main file), so it
    resolves against the main file, never its parent."""
    return resolve(library.filepath, None)


class Inputs:
    """The reported inputs, each path once (the first stat taken counts), in path order when written."""

    def __init__(self):
        self.records = {}

    def add(self, path):
        key = os.path.normcase(path)
        if key in self.records:
            return
        record = {"path": path, "exists": False, "size": 0, "mtime_ns": 0, "ino": 0}
        try:
            info = os.stat(path)
            if stat.S_ISREG(info.st_mode):
                record.update(exists=True, size=info.st_size, mtime_ns=info.st_mtime_ns, ino=info.st_ino & INO_MASK)
        except OSError:
            pass
        self.records[key] = record

    def add_files_below(self, folder, recursive=True):
        if not os.path.isdir(folder):
            return
        for root, folders, files in os.walk(folder):
            folders.sort()
            for name in sorted(files):
                self.add(os.path.join(root, name))
            if not recursive:
                break

    def add_sequence(self, path):
        """path and every existing frame of its numbered sequence (the digits before the extension vary)."""
        self.add(path)
        folder, name = os.path.split(path)
        stem, extension = os.path.splitext(name)
        digits = len(stem) - len(stem.rstrip("0123456789"))
        if digits == 0 or not os.path.isdir(folder):
            return
        head = stem[:-digits]
        for entry in sorted(os.listdir(folder)):
            entry_stem, entry_extension = os.path.splitext(entry)
            if (os.path.normcase(entry_extension) == os.path.normcase(extension) and os.path.normcase(entry_stem[:len(head)]) == os.path.normcase(head)
                    and entry_stem[len(head):].isdigit()):
                self.add(os.path.join(folder, entry))

    def as_list(self):
        return [self.records[key] for key in sorted(self.records)]


def identity(path):
    """What two spellings of one file share, to compare the files of images: its volume and file index when it exists (an
    8.3 alias, as the engine maps one to its long name, and a link or a hard link of it compare equal to it), else its
    path as Windows compares paths."""
    try:
        info = os.stat(path)
        if info.st_ino:
            return (info.st_dev, info.st_ino)
    except OSError:
        pass
    return os.path.normcase(path)


def is_packed(datablock):
    return getattr(datablock, "packed_file", None) is not None or len(getattr(datablock, "packed_files", ())) > 0


def add_library_inputs(inputs):
    for library in bpy.data.libraries:
        if not is_packed(library):
            inputs.add(library_path(library))


def tile_path(path, number):
    u, v = (number - 1001) % 10 + 1, (number - 1001) // 10 + 1
    return path.replace("<UDIM>", str(number)).replace("<UVTILE>", f"u{u}_v{v}")


def add_inputs(inputs, warnings):
    for image in bpy.data.images:
        if image.source == 'MOVIE' and image.filepath:
            warnings.append(f"not tracked as an input: movie image {resolve(image.filepath, image.library)}")
            continue
        if image.source not in ('FILE', 'SEQUENCE', 'TILED') or is_packed(image) or not image.filepath:
            continue
        path = resolve(image.filepath, image.library)
        if image.source == 'TILED':
            for tile in image.tiles:
                inputs.add(tile_path(path, tile.number))
        elif image.source == 'SEQUENCE':
            inputs.add_sequence(path)
        else:
            inputs.add(path)
    for font in bpy.data.fonts:
        if font.filepath and font.filepath != "<builtin>" and not is_packed(font):
            inputs.add(resolve(font.filepath, font.library))
    for sound in bpy.data.sounds:
        if sound.filepath and not is_packed(sound):
            inputs.add(resolve(sound.filepath, sound.library))
    for volume in bpy.data.volumes:
        if volume.filepath and not is_packed(volume):
            path = resolve(volume.filepath, volume.library)
            inputs.add_sequence(path) if getattr(volume, "is_sequence", False) else inputs.add(path)
    for cache in bpy.data.cache_files:
        if cache.filepath:
            path = resolve(cache.filepath, cache.library)
            inputs.add_sequence(path) if getattr(cache, "is_sequence", False) else inputs.add(path)
    for clip in bpy.data.movieclips:
        if clip.filepath:
            warnings.append(f"not tracked as an input: movie clip {resolve(clip.filepath, clip.library)}")
    add_import_node_inputs(inputs, warnings)
    for obj in bpy.data.objects:
        for modifier in obj.modifiers:
            if modifier.type == 'NODES':
                for bake in getattr(modifier, "bakes", ()):
                    target = getattr(bake, "bake_target", "DISK")
                    if target == 'INHERIT':
                        target = getattr(modifier, "bake_target", "DISK")
                    folder = bake.directory if getattr(bake, "use_custom_path", False) else getattr(modifier, "bake_directory", "")
                    if target == 'DISK' and folder:
                        inputs.add_files_below(resolve(folder, obj.library))
            elif modifier.type == 'FLUID' and getattr(modifier, "fluid_type", "") == 'DOMAIN':
                folder = modifier.domain_settings.cache_directory
                if folder:
                    inputs.add_files_below(resolve(folder, obj.library))
            cache = getattr(modifier, "point_cache", None)
            if cache is not None:
                add_point_cache(inputs, cache, obj)
        for system in obj.particle_systems:
            add_point_cache(inputs, system.point_cache, obj)
    for scene in bpy.data.scenes:
        world = scene.rigidbody_world
        if world is not None and world.point_cache is not None:
            add_point_cache(inputs, world.point_cache, scene)


def add_import_node_inputs(inputs, warnings):
    """The files geometry-nodes Import nodes (GeometryNodeImportOBJ, ...PLY, ...STL, ...CSV, ...Text, ...VDB and the rest)
    read while the modifiers evaluate, which export_apply bakes into the mesh. Every node group of geometry nodes (each
    NODES modifier's group is one of bpy.data.node_groups, a linked one too), used or not, as every image is: an unlinked
    Path is the file, "//" relative to the group's own file (a library's, for a linked group); a linked one is computed
    while the modifiers evaluate, so it is a warning. Other trees' Import nodes (the compositor's Import Text) never reach
    the export."""
    for group in bpy.data.node_groups:
        if getattr(group, "type", "") != 'GEOMETRY':
            continue
        for node in group.nodes:
            if not node.bl_idname.startswith("GeometryNodeImport"):
                continue
            socket = node.inputs.get("Path")
            if socket is None or socket.is_linked or not isinstance(getattr(socket, "default_value", None), str):
                warnings.append(f"not tracked as an input: geometry-nodes import node {group.name}/{node.name}")
            elif socket.default_value:
                inputs.add(resolve(socket.default_value, group.library))


def empty_memory_cache():
    """Blender's process-wide memory cache emptied (its limit set to 0 and back): it holds what geometry-nodes Import nodes
    read, keyed by the path and the file's time in whole seconds."""
    system = bpy.context.preferences.system
    limit = system.memory_cache_limit
    system.memory_cache_limit = 0
    system.memory_cache_limit = limit


def reread_imported_files():
    """Blender evaluates a file's modifiers when it opens it, so its Import nodes read their files before add_inputs stats
    them: a file replaced in between exported its old geometry under the new file's stat, which a rebuild then finds
    current (seen on 5.3.1). So when a geometry node group holds an Import node, the memory cache that keeps what they read
    is emptied and every object with a geometry-nodes modifier is tagged for evaluation: the export evaluates them again,
    each Import node reading its file after the stat. A file with no Import node costs nothing."""
    if not any(node.bl_idname.startswith("GeometryNodeImport") for group in bpy.data.node_groups
               if getattr(group, "type", "") == 'GEOMETRY' for node in group.nodes):
        return
    empty_memory_cache()
    for obj in bpy.data.objects:
        if any(modifier.type == 'NODES' for modifier in obj.modifiers):
            obj.update_tag(refresh={'DATA'})


def add_point_cache(inputs, cache, owner):
    if not cache.use_disk_cache:
        return
    if cache.use_external and cache.filepath:
        folder = resolve(cache.filepath, owner.library)
    else:
        stem = os.path.splitext(os.path.basename(bpy.data.filepath))[0]
        folder = os.path.join(os.path.dirname(bpy.data.filepath), f"blendcache_{stem}")
    inputs.add_files_below(folder, recursive=False)


def add_driver_warnings(warnings):
    for collection in DRIVER_OWNERS:
        for datablock in getattr(bpy.data, collection, ()):
            for owner in (datablock, getattr(datablock, "node_tree", None)):
                animation = getattr(owner, "animation_data", None) if owner is not None else None
                if animation is None:
                    continue
                for curve in animation.drivers:
                    driver = curve.driver
                    if driver.type == 'SCRIPTED' and not driver.is_simple_expression:
                        warnings.append(f"scripted driver left off (--disable-autoexec): {datablock.name} "
                                        f"{curve.data_path}[{curve.array_index}] = {driver.expression}")


# ---------------- One export ----------------

def read_settings(raw):
    if not isinstance(raw, dict):
        raise RequestError("the settings are not an object")
    values = {"Scene": "", "Collection": "", "ApplyModifiers": True, "IncludeHidden": False}
    for name, text in raw.items():
        key = SETTINGS.get(str(name).casefold())
        if key is None:
            raise RequestError(f"unknown setting '{name}' (the script takes {', '.join(SETTINGS.values())})")
        if not isinstance(text, str):
            raise RequestError(f"the setting {key} is not text")
        if key in BOOL_SETTINGS:
            if text.casefold() not in ("true", "false"):
                raise RequestError(f"the setting {key} is '{text}', not true or false")
            values[key] = text.casefold() == "true"
        else:
            values[key] = text
    return values


def written_files(out_dir):
    files = []
    for root, folders, names in os.walk(out_dir):
        folders.sort()
        for name in sorted(names):
            files.append(os.path.relpath(os.path.join(root, name), out_dir).replace(os.sep, "/"))
    return sorted(files)


def file_images():
    """The unpacked file images whose file exists: (datablock name, absolute path), in path order."""
    images = set()
    for image in bpy.data.images:
        if image.source == 'FILE' and not is_packed(image) and image.filepath:
            path = resolve(image.filepath, image.library)
            if os.path.isfile(path):
                images.add((image.name, path))
    return sorted(images, key=lambda entry: (os.path.normcase(entry[1]), entry[0]))


def same_bytes(a, b):
    if os.path.getsize(a) != os.path.getsize(b):
        return False
    with open(a, "rb") as first, open(b, "rb") as second:
        return first.read() == second.read()


def material_image_paths(document):
    """The files (identity) of the image nodes of the materials the .gltf names: the images the export used."""
    paths = set()
    for entry in document.get("materials", ()):
        material = bpy.data.materials.get(entry.get("name", ""))
        if material is None or material.node_tree is None:
            continue
        for node in material.node_tree.nodes:
            image = getattr(node, "image", None) if node.type == 'TEX_IMAGE' else None
            if image is not None and image.source == 'FILE' and not is_packed(image) and image.filepath:
                paths.add(identity(resolve(image.filepath, image.library)))
    return paths


def written_stems(name):
    """A written image's stem, and the stem without the "-<n>" the exporter adds when two images would share a name
    (io_scene_gltf2's set_adjusted_name), casefolded."""
    stem = os.path.splitext(name.rsplit("/", 1)[-1])[0]
    return {stem.casefold(), re.sub(r"-\d+$", "", stem).casefold()}


def file_key(name):
    """A file name as Windows compares names: case aside."""
    return name.upper().casefold()


def safe_stem(name):
    """name as the stem of one file of out_dir: each character no Windows file name holds as '_' (the path separators among
    them, so "../x" stays in out_dir), and a device name Windows reserves ("CON", "COM1") after a '_'."""
    stem = UNSAFE_NAME.sub("_", name)
    return "_" + stem if stem.split(".", 1)[0].rstrip(" ").casefold() in RESERVED_NAMES else stem


def adjusted_name(image_data, names):
    """io_scene_gltf2's ImageData.set_adjusted_name, which names the file of each image the exporter writes: the image's
    name, "-<n>" added while that name is taken (names: the files named so far), then its extension. With two changes for
    this file system: the name is one file of out_dir (safe_stem: the exporter keeps a datablock name's '/' and "..", so
    "../x" was written outside the folder), and taken is taken as Windows compares names (the exporter compares case, so
    "Wood.png" and the PNG it writes of "wood.webp", "wood.png", were one file, the second write replacing the first). A name
    that is safe, and taken by no name but one that differs in case, is the exporter's own."""
    taken = {file_key(name) for name in names}
    extension = image_data.file_extension
    name = safe_stem(image_data.name)
    count = 1
    while file_key(name + extension) in taken:
        name = re.sub(r"-\d+$", f"-{count}", name) if re.search(r"-\d+$", name) else f"{name}-{count}"
        count += 1
    image_data._adjusted_name = name + extension
    return image_data._adjusted_name


@contextlib.contextmanager
def safe_image_names():
    """While the block runs, adjusted_name names the image files the exporter writes: it names each through
    ImageData.set_adjusted_name (image.py's set_real_uri, for an image it gathers and for the PNG it writes of a WebP or a
    KTX2 image alike). An exporter whose ImageData has no such method keeps its own names; check_written_images then
    refuses an image written outside the folder or over another."""
    classes = []
    for module_name in IMAGE_DATA_MODULES:
        try:
            module = importlib.import_module(module_name)
        except ImportError:
            continue
        image_data = getattr(module, "ImageData", None)
        if image_data is not None and "set_adjusted_name" in vars(image_data) and all(image_data is not c for c, _ in classes):
            classes.append((image_data, vars(image_data)["set_adjusted_name"]))
    for image_data, _ in classes:
        image_data.set_adjusted_name = adjusted_name
    try:
        yield
    finally:
        for image_data, original in classes:
            image_data.set_adjusted_name = original


def check_written_images(gltf_path):
    """Fails the request when an image the .gltf names by a URI lies outside out_dir, or when two of them are one file as
    Windows compares names: what an exporter that names its images otherwise than adjusted_name may do."""
    with open(gltf_path, "rb") as gltf:
        document = json.loads(gltf.read().decode("utf-8"))
    seen = {}
    for image in document.get("images", ()):
        uri = image.get("uri", "")
        if not uri or uri.startswith("data:"):
            continue
        name = urllib.parse.unquote(uri)
        if "/" in name or "\\" in name or ":" in name:
            raise RequestError(f"the exporter wrote the image '{image.get('name', '')}' as '{name}', outside the export's "
                               "folder: rename its image datablock")
        first = seen.setdefault(file_key(name), name)
        if first != name:
            raise RequestError(f"the exporter wrote the images '{first}' and '{name}' to one file (their names differ only in "
                               "case): rename one")


class ImageRecord:
    """The exporter's own record of what each image it writes is made of. io_scene_gltf2 calls each user extension's
    gather_image_hook(image, export_image, sockets, export_settings) once for each image it gathers (image.py's
    gather_image), when image.uri is the ImageData whose uri names the written file and export_image's fills (and stored
    images, and original) are the Blender images its channels come from; a UDIM tile's fill names its tile too, so its
    file is the tile's (the image's path with its <UDIM> token replaced, as the exporter reads it), never the "<UDIM>" path
    no file has. The hook only reads, so recording changes no exported byte; an exporter that never calls it, or calls it
    otherwise, leaves an image unrecorded."""

    def __init__(self):
        self.images = {}   # written file name (relative, '/'-separated) -> {(image datablock name, file identity or "")}

    def gather_image_hook(self, image, *rest):
        export_image = next((argument for argument in rest if hasattr(argument, "fills")), None)
        uri = getattr(getattr(image, "uri", None), "uri", None)
        if export_image is None or not isinstance(uri, str):
            return
        parts = list(export_image.fills.values()) + list(getattr(export_image, "stored", {}).values())
        made_of = self.images.setdefault(urllib.parse.unquote(uri), set())
        sources = [(getattr(part, "image", None), getattr(part, "tile", None)) for part in parts]
        for datablock, tile in sources + [(getattr(export_image, "original", None), None)]:
            if isinstance(datablock, bpy.types.Image):
                path = resolve(datablock.filepath, datablock.library) if datablock.filepath and not is_packed(datablock) else ""
                if path and str(tile).isdigit():
                    path = tile_path(path, int(tile))   # a UDIM tile's part: that tile's own file, as the exporter reads it
                made_of.add((datablock.name, identity(path) if path else ""))


@contextlib.contextmanager
def recording_images():
    """An ImageRecord the exporter fills while the block runs: io_scene_gltf2's execute builds its user extensions from
    the add-ons in bpy.context.preferences.addons whose module has glTF2ExportUserExtension, so this adds one such entry
    and module (an add-on in name only; the preferences are never saved: --factory-startup) and removes both after. A
    Blender that cannot add the entry records nothing."""
    record = ImageRecord()
    module = types.ModuleType(RECORD_ADDON)
    module.glTF2ExportUserExtension = lambda: record   # the exporter calls it once per export
    addons = bpy.context.preferences.addons
    sys.modules[RECORD_ADDON] = module
    try:
        try:
            addons.new().module = RECORD_ADDON
        except (AttributeError, RuntimeError, TypeError):
            pass
        yield record
    finally:
        while RECORD_ADDON in addons:
            addons.remove(addons[RECORD_ADDON])
        sys.modules.pop(RECORD_ADDON, None)


def spellings(name):
    """A name as io_scene_gltf2 spells it in a written file's name (__gather_name: an image extension dropped), casefolded:
    as it is (5.3's set_adjusted_name), as adjusted_name makes it one file (safe_stem), and as an older exporter's
    ImageData.adjusted_name spelled it ('.' as '_', no URI punctuation)."""
    stem, extension = os.path.splitext(name)
    if extension.casefold() in (".png", ".jpg", ".jpeg", ".webp", ".ktx2"):
        name = stem
    older = "".join(c for c in name.replace(".", "_") if c not in "!#$&'()*+,/:;<>?@[\\]^`{|}~")
    return {spelling.casefold() for spelling in (name, safe_stem(name), older)}


def made_of(document, files, record):
    """Each written image's file name and what it is made of: the record's {(datablock, file identity)}, or None when
    unrecorded. The images of one texture are one texture's pixels (the exporter writes the PNG it puts in place of a
    WebP or KTX2 image from that image, and records only the one it gathered), so they share their records."""
    images = document.get("images", ())
    names = [urllib.parse.unquote(image.get("uri", "")) for image in images]
    result = {name: (set(record.images[name]) if name in record.images else None) for name in names if name in files}
    for texture in document.get("textures", ()):
        extensions = texture.get("extensions") or {}
        indices = [texture.get("source")] + [entry.get("source") for entry in extensions.values() if isinstance(entry, dict)]
        group = [names[i] for i in indices if isinstance(i, int) and 0 <= i < len(names) and names[i] in result]
        recorded = [result[name] for name in group if result[name] is not None]
        if len(group) > 1 and recorded:
            shared = set().union(*recorded)
            for name in group:
                result[name] = shared
    return result


def composed_sources(document, files, copies, sources, record):
    """The files (identity) that feed a written image that is no pass-through copy: by the exporter's record (made_of);
    for an image it did not record, each file whose stem, or the name of an image datablock of it, is in that image's
    name as the exporter spells it (conservative: a false match costs a pass-through, never an input)."""
    fed = set()
    for name, parts in made_of(document, files, record).items():
        if name in copies:
            continue
        if parts is not None:
            fed |= {path for _, path in parts if path}
            continue
        stem = os.path.splitext(name.rsplit("/", 1)[-1])[0].casefold()
        for datablock, path in sources:
            if any(part and part in stem for part in spellings(datablock) | spellings(os.path.basename(path))):
                fed.add(identity(path))
    return fed


def find_pass_through(out_dir, gltf_path, files, record):
    """Each written image that is a byte-equal copy of the file image it was written from. io_scene_gltf2 names an image
    after its file's stem when every channel comes from one PNG or JPEG file, else after its image datablocks' names
    (image.py's __gather_name; the .gltf image's "name"); so a source is the file of the datablock of that name (else a
    file of that stem) with the written bytes, and one the exporter's record says the image was written from (made_of,
    when it recorded the image: so never a file that only holds the same bytes, such as a PNG of a WebP's stem beside the
    PNG the exporter wrote of that WebP); among several, the one an image node of an exported material uses. A match that
    stays ambiguous reports nothing: never another file that only has the same bytes, whose texture record would then
    stand in for the image the .blend uses. A source that also feeds a written image that is no copy (composed_sources) is
    no pass-through: the engine reads no pass-through's source, so its edits would leave that image stale; its copy is
    then an image the export wrote. Files are compared by identity: an image datablock that names the file by another
    spelling (an 8.3 alias, which the engine maps to the same mount path, or a link) feeds it all the same."""
    with open(gltf_path, "rb") as gltf:
        document = json.loads(gltf.read().decode("utf-8"))
    sources = file_images()
    used = material_image_paths(document)
    recorded = made_of(document, files, record)
    result = []
    for image in document.get("images", ()):
        uri = image.get("uri", "")
        if not uri or uri.startswith("data:"):
            continue
        name = urllib.parse.unquote(uri)
        if name not in files or any(entry["file"] == name for entry in result):
            continue
        written = os.path.join(out_dir, *name.split("/"))
        image_name = image.get("name", "")
        named = [path for datablock, path in sources if image_name and datablock == image_name]
        if not named:
            stems = written_stems(name) | ({image_name.casefold()} if image_name else set())
            named = [path for _, path in sources if os.path.splitext(os.path.basename(path))[0].casefold() in stems]
        candidates = sorted({path for path in named if same_bytes(written, path)}, key=os.path.normcase)
        if recorded.get(name) is not None:
            candidates = [path for path in candidates if identity(path) in {file for _, file in recorded[name]}]
        if len(candidates) > 1:
            candidates = [path for path in candidates if identity(path) in used]
        if len(candidates) == 1:
            result.append({"file": name, "source": candidates[0]})
    fed = composed_sources(document, files, {entry["file"] for entry in result}, sources, record)
    return [entry for entry in result if identity(entry["source"]) not in fed]


def image_format(path):
    """A written image's format by its first bytes: "PNG", "JPEG", "WebP", "KTX2", or None for anything else."""
    with open(path, "rb") as image:
        head = image.read(12)
    if head[:4] == b"RIFF" and head[8:12] == b"WEBP":
        return "WebP"
    return next((kind for magic, kind in IMAGE_MAGICS if head.startswith(magic)), None)


def add_format_warnings(warnings, out_dir, gltf_path, files, record):
    """Each written image that is neither PNG nor JPEG, which no texture is built from (the engine decodes those two),
    named by the image datablocks it is made of (the record's, else the .gltf image's name); with the PNG the exporter
    wrote in its place as its texture's source, when there is one and the engine reads it: a WebP's (EXT_texture_webp,
    which the engine does not follow), never a KTX2's (the engine follows KHR_texture_basisu over the source, as
    Assimp does, so that slot has no texture: the engine warns too)."""
    with open(gltf_path, "rb") as gltf:
        document = json.loads(gltf.read().decode("utf-8"))
    parts = made_of(document, files, record)
    images = document.get("images", ())
    names = [urllib.parse.unquote(image.get("uri", "")) for image in images]
    stand_ins = {}
    for texture in document.get("textures", ()):
        source = texture.get("source")
        for extension, entry in (texture.get("extensions") or {}).items():
            other = entry.get("source") if isinstance(entry, dict) and extension == "EXT_texture_webp" else None
            if isinstance(source, int) and isinstance(other, int) and 0 <= source < len(names) and 0 <= other < len(names):
                stand_ins.setdefault(names[other], names[source])
    for name in sorted(parts):
        kind = image_format(os.path.join(out_dir, *name.split("/")))
        if kind in ("PNG", "JPEG"):
            continue
        datablocks = sorted({datablock for datablock, _ in parts[name] or ()})
        if not datablocks:
            datablocks = [next((image.get("name", "") for image, uri in zip(images, names) if uri == name), "") or name]
        stand_in = stand_ins.get(name)
        meanwhile = f" (its texture is the PNG the exporter wrote of it, {stand_in})" if stand_in in parts else ""
        warnings.append(f"image '{', '.join(datablocks)}' is written as {kind or 'neither PNG nor JPEG'} ({name}), which the engine "
                        f"does not read{meanwhile}: convert it to PNG or JPEG")


def add_image_warnings(warnings, files, pass_through, gltf_path):
    """An image that a material of the export uses (an image node whose output is linked) and whose pixels are in no
    written file, by the exporter's naming (a file named after the image's file or name, as written or as safe_stem made it
    one file, or a pass-through of it)."""
    with open(gltf_path, "rb") as gltf:
        names = [entry.get("name", "") for entry in json.loads(gltf.read().decode("utf-8")).get("materials", ())]
    written = [os.path.splitext(name.rsplit("/", 1)[-1])[0].casefold() for name in files]
    sources = {identity(entry["source"]) for entry in pass_through}
    for name in sorted(set(names)):
        material = bpy.data.materials.get(name)
        if material is None or material.node_tree is None:
            continue
        for node in material.node_tree.nodes:
            image = getattr(node, "image", None) if node.type == 'TEX_IMAGE' else None
            if image is None or not any(output.is_linked for output in node.outputs):
                continue
            names = [os.path.splitext(image.name)[0], image.name]
            if image.filepath:
                path = resolve(image.filepath, image.library)
                names.append(os.path.splitext(os.path.basename(path))[0])
                if identity(path) in sources:
                    continue
            stems = {spelling.casefold() for name in names for spelling in (name, safe_stem(name))}
            if not any(stem and stem in name for stem in stems for name in written):
                warnings.append(f"image '{image.name}' of material '{material.name}' is not in the export")


def export(request):
    source = request.get("source")
    out_dir = request.get("out_dir")
    if not isinstance(source, str) or not isinstance(out_dir, str):
        raise RequestError("the request has no source or out_dir")
    settings = read_settings(request.get("settings", {}))

    bpy.ops.wm.open_mainfile(filepath=source, load_ui=False, use_scripts=False)
    inputs = Inputs()
    add_library_inputs(inputs)   # known only now, statted at once

    warnings = []
    if tuple(bpy.data.version) > tuple(getattr(bpy.app, "version_file", bpy.app.version)):
        warnings.append("saved by Blender {}, newer than this Blender {}: the export may lose data".format(
            ".".join(str(part) for part in bpy.data.version[:2]), ".".join(str(part) for part in bpy.app.version[:2])))
    scene = bpy.context.scene
    if settings["Scene"]:
        scene = bpy.data.scenes.get(settings["Scene"])
        if scene is None:
            raise RequestError(f"the file has no scene '{settings['Scene']}'")
    if settings["Collection"] and bpy.data.collections.get(settings["Collection"]) is None:
        raise RequestError(f"the file has no collection '{settings['Collection']}'")
    add_driver_warnings(warnings)

    delay_ms = request.get("delay_ms", 0)
    if delay_ms:
        time.sleep(delay_ms / 1000.0)
    if request.get("crash"):
        flush_streams()
        # The engine's dev builds only: an access violation, as a crash in Blender would be. Not ctypes.string_at(0):
        # ctypes guards its foreign calls and raises that one as OSError. An int read at address 0 is unguarded (a
        # c_char's is not a read: ctypes copies nothing from a null address).
        ctypes.c_int.from_address(0).value

    add_inputs(inputs, warnings)   # right before the exporter reads them
    reread_imported_files()        # which Import nodes read already, when the file opened
    os.makedirs(out_dir, exist_ok=True)
    gltf_path = os.path.join(out_dir, "export.gltf")
    arguments = dict(
        filepath=gltf_path,
        export_format='GLTF_SEPARATE',
        use_active_scene=True,
        use_active_collection=False,
        collection=settings["Collection"],
        export_apply=settings["ApplyModifiers"],
        use_visible=not settings["IncludeHidden"],
        export_animations=False,
        export_yup=True,
        export_extras=False,
        will_save_settings=False,
        export_image_format='AUTO',
        export_materials='EXPORT',
        export_keep_originals=False,
    )
    fallback = spelling("export_compressed_images_fallback", exporter_arguments())
    if fallback is not None:   # else hello reported it missing, and the engine sends no request
        arguments[fallback] = True
    with recording_images() as record, safe_image_names(), bpy.context.temp_override(scene=scene):
        result = bpy.ops.export_scene.gltf(**arguments)
    if 'FINISHED' not in result or not os.path.isfile(gltf_path):
        raise RequestError(f"the glTF exporter did not finish ({', '.join(sorted(result))})")
    check_written_images(gltf_path)

    files = written_files(out_dir)
    pass_through = find_pass_through(out_dir, gltf_path, files, record)
    add_image_warnings(warnings, files, pass_through, gltf_path)
    add_format_warnings(warnings, out_dir, gltf_path, files, record)
    return {
        "type": "exported",
        "id": request["id"],
        "files": files,
        "inputs": inputs.as_list(),
        "passthrough": pass_through,
        "warnings": warnings,
    }


def describe(error):
    text = str(error).strip() or type(error).__name__
    return text if isinstance(error, RequestError) else f"{type(error).__name__}: {text}"


def reset():
    """No user file's data stays in the idle process: an empty file, and Blender's process-wide memory cache emptied (its
    limit set to 0 and back). That cache holds what geometry-nodes Import nodes read, keyed by the path and the file's
    time in whole seconds, and open_mainfile keeps it: on 5.3.1 an OBJ rewritten within the second of the version the
    process had exported exported the old geometry again, while the engine recorded the new file as the input."""
    bpy.ops.wm.read_homefile(use_empty=True, use_factory_startup=True)
    empty_memory_cache()


# ---------------- The loop ----------------

def pipe_argument():
    arguments = sys.argv[sys.argv.index("--") + 1:] if "--" in sys.argv else []
    if len(arguments) != 2 or arguments[0] != "--pipe":
        raise ProtocolError("frt_export.py runs from the engine's bridge: -- --pipe \\\\.\\pipe\\<name>")
    return arguments[1]


def main():
    pipe = Pipe(pipe_argument())
    ensure_exporter()
    pipe.write_message(hello())
    while True:
        request = pipe.read_message()
        if request is None:
            return 0   # the host closed the pipe: the process ends
        if request.get("type") != "export" or not isinstance(request.get("id"), int):
            raise ProtocolError(f"expected an export request, got {str(request)[:200]}")
        try:
            reply = export(request)
        except Exception as error:
            traceback.print_exc()
            reply = {"type": "failed", "id": request["id"], "message": describe(error)}
        write_marker(request["id"])
        pipe.write_message(reply)
        reset()


if __name__ == "__main__":
    sys.exit(main())
