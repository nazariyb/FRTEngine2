"""Writes the .blend fixtures of FRTEngine2's Blender tests (M9c decision 54; the brief's "Fixtures" section).

Nothing binary is committed: a 4.x Blender cannot open a 5.x file, so the tests make their .blend files at test time with
the Blender they run against, through this script:

    blender --background --factory-startup --python make_fixtures.py -- <out> <cases> [--name [<family>=]<stem> ...]
            [--lib-name <stem>] [--outside-dir <dir>] [--compress]

<cases> is a comma-separated list of the cases below, or "all"; one Blender run writes every case a test suite needs. A
non-library case family's file is named after the family (main, outside, missing, cache, determinism, twin, shared,
alpha, gnimport, webp, udim, names, decoy, alias; main-b and main-c are main's) unless --name renames it: "--name
<stem>" when one family is given, "--name <family>=<stem>" once per family otherwise (the smoke's "--name main=Smoke
--name determinism=Determinism --lib-name SmokeLib"). --lib-name sets the library's stem (default "lib"). Two files
never share a stem. Every file goes below <out>, except the outside image, which goes to --outside-dir (default:
<out>/../outside). Variants are written to <out>/B/ and <out>/C/ with the same stem, their relative paths written as if
they lived in <out>, so a test "saves" a variant by moving it over the file in <out>. --compress saves every .blend
zstd-compressed, as a user's "Compress" preference does (the default is Blender's factory setting: uncompressed).

The cases:
    lib          <lib>.blend: one mesh, "LibMesh" (a cube), on object "LibObject".
    lib-b        B/<lib>.blend: the same with one vertex moved.
    main         <name>.blend, which links lib's mesh (<lib>.blend must exist, or "lib" be given) on "LinkedCube", and
                 holds a material with an external PNG (base colour), a packed PNG (emission), and separate metallic and
                 roughness PNGs that force a composed texture; a Subdivision modifier; a hidden object; a collection
                 "Props" with one object; and a second scene "Second" with one object. Its PNGs are in <out>/textures/.
    main-b       B/<name>.blend: main with only the 3D view moved (a "viewport-only save"); writes main too.
    main-c       C/<name>.blend: main with one vertex of its own mesh moved; writes main too.
    outside      <name>.blend: a material whose image lies outside <out> (an input outside the mount: IMP012).
    missing      <name>.blend: a material whose image file does not exist (yet).
    cache        <name>.blend: a mesh read from an Alembic cache this script writes to <out>/caches/ (USD when this
                 Blender has no Alembic).
    determinism  <name>.blend: main's content, the cache's, and a material that reads two corner attributes (not UV
                 maps) through Attribute nodes, so the exporter's set of attribute names is iterated (decision 13: pinned
                 by PYTHONHASHSEED=0 in the bridge).
    twin         <name>.blend: a material whose base colour is <out>/textures/<name>_twin.png, and two byte-equal copies
                 of that file that nothing uses (kept by a fake user): <out>/backup/<name>_twin.png (the same name in
                 another folder, first by path) and <out>/textures/<name>_copy.png (another name). The export's
                 pass-through must name the file the material uses (decision 21).
    shared       <name>.blend: <out>/textures/<name>_shared.png as one material's base colour (the export copies it) and
                 as another's roughness alone (the export composes an image of it, named after the same stem): the file
                 feeds a written image that is no copy, so it is no pass-through.
    alpha        <name>.blend: <out>/textures/<name>_albedo.png as one material's base colour (copied), and as another's
                 base colour with <out>/textures/<name>_opacity.png as its alpha (one image composed of both, named after
                 the two image datablocks): the albedo is no pass-through either.
    gnimport     <name>.blend: an object whose geometry nodes import <out>/meshes/<name>_rock.obj (an Import OBJ node whose
                 Path is that file, written relative), and an unused Import OBJ node whose Path is linked (computed); and
                 B/meshes/<name>_rock.obj, the OBJ with one vertex moved. Nothing before Blender 4.5, which has no Import
                 nodes (the run's other cases are written all the same).
    webp         <name>.blend: two materials whose base colours are WebP images, "PackedWebp" (packed; its file removed) and
                 "FileWebp" (<out>/textures/<name>_file.webp); B/textures/<name>_file.webp holds other pixels. The export
                 writes a PNG of each as its texture's source (export_compressed_images_fallback) and warns.
    udim         <name>.blend: a UDIM image <out>/textures/<name>_tile.<UDIM>.png (one tile, 1001) as one material's
                 roughness (the export composes that tile), and the tile's file loaded as a plain image as another's base
                 colour (copied): the tile file feeds a composed image, so it is no pass-through.
    names        <name>.blend: images the exporter would name badly on Windows: a generated image "../<name>_escape" (a
                 file name made of the datablock's name, '/' and all), and <out>/textures/<name>_wood.png (a base colour,
                 copied) beside <out>/textures/<name>_WOOD.webp (another's: the PNG the export writes of it would be
                 "<name>_WOOD.png", one file with the first on Windows).
    decoy        <name>.blend: <out>/textures/<name>_rock.webp as a base colour (the export writes a PNG of it named
                 "<name>_rock.png"), and an unused image of <out>/textures/<name>_rock.png, a file that does not exist: a
                 test writes the PNG the export wrote there, a file of its stem with its bytes that fed nothing;
                 B/textures/<name>_rock.webp holds other pixels.
    alias        <name>.blend: <out>/textures/<name>_tex.png and <out>/textures/<name>_link.png, a hard link of it (one
                 file, two names): the first one material's base colour (copied), the second another's roughness
                 (composed). A test that copies the files makes the link again.

Everything is generated from fixed numbers: no time, no random state, no user preference (--factory-startup; run it with
a private BLENDER_USER_RESOURCES and TEMP, decision 19). The tests assert counts and relations, never bytes.

Saves: Blender writes "<file>@" and renames it over the file, and Windows sometimes refuses that rename in a just-written
folder under %TEMP%. A refused save is retried three times, 100 ms apart, each retry printed; the fourth refusal exits
with code 3, which the tests and verify report as "the %TEMP% refusal". Exit codes: 0 done, 1 any other failure, 2 bad
arguments, 3 the refusal.

Python 3 only, standard library and bpy, one file that imports no sibling, and no bytecode written anywhere.
"""
import sys
sys.dont_write_bytecode = True

import argparse
import os
import shutil
import time
import traceback

import bpy


PREFIX = "[make_fixtures]"
REFUSAL_EXIT = 3
COMPRESS = [False]   # --compress
CASES = ("lib", "lib-b", "main", "main-b", "main-c", "outside", "missing", "cache", "determinism", "twin", "shared", "alpha",
         "gnimport", "webp", "udim", "names", "decoy", "alias")
MAIN_FAMILY = ("main", "main-b", "main-c")
# The non-library case families, each one .blend stem.
FAMILIES = ("main", "outside", "missing", "cache", "determinism", "twin", "shared", "alpha", "gnimport", "webp", "udim",
            "names", "decoy", "alias")


class Refusal(Exception):
    pass


def log(text):
    print(f"{PREFIX} {text}", flush=True)


def is_refusal(error):
    text = str(error).lower()
    return "permission denied" in text or "access is denied" in text or "cannot change old file" in text


def save(path, copy=False):
    """Saves the current file to path (relative paths written as they are); retries a refused save three times."""
    os.makedirs(os.path.dirname(path), exist_ok=True)
    for attempt in range(4):
        try:
            bpy.ops.wm.save_as_mainfile(filepath=path, copy=copy, relative_remap=False, compress=COMPRESS[0], check_existing=False)
            log(f"wrote {path}")
            return
        except RuntimeError as error:
            if not is_refusal(error):
                raise
            if attempt == 3:
                try:
                    os.remove(path + "@")   # Blender's own temporary file, left by the refused rename
                except OSError:
                    pass
                raise Refusal(f"the save of {path} was refused four times: {error}")
            log(f"save of {path} refused ({str(error).strip()}); retry {attempt + 1} of 3 in 100 ms")
            time.sleep(0.1)


def fresh_file():
    """An empty file (no objects), every datablock of the last case gone."""
    bpy.ops.wm.read_homefile(use_empty=True, use_factory_startup=True)
    bpy.context.preferences.filepaths.save_version = 0   # no <file>.blend1 when a case saves twice


# ---------------- Data ----------------

def pixels(width, height, seed):
    """RGBA floats of a fixed pattern: each test image differs from the others by its seed."""
    out = []
    for y in range(height):
        for x in range(width):
            out += [((x * 37 + seed * 11) % 256) / 255.0, ((y * 53 + seed * 29) % 256) / 255.0,
                    (((x + y) * 17 + seed * 71) % 256) / 255.0, 1.0]
    return out


def write_png(path, seed, size=8, file_format='PNG'):
    """A PNG (or file_format) file at path, written by Blender (a generated image saved, then dropped)."""
    os.makedirs(os.path.dirname(path), exist_ok=True)
    image = bpy.data.images.new(f"frt-png-{seed}", width=size, height=size, alpha=True)
    image.pixels.foreach_set(pixels(size, size, seed))
    image.filepath_raw = path
    image.file_format = file_format
    image.save()
    bpy.data.images.remove(image)
    log(f"wrote {path}")


def load_image(path, non_color=False):
    """The image file at path, referenced relative to the saved .blend ("//...") when it is below its folder."""
    image = bpy.data.images.load(path, check_existing=False)
    image.filepath = bpy.path.relpath(path) if is_below(path, os.path.dirname(bpy.data.filepath)) else path
    if non_color:
        image.colorspace_settings.name = 'Non-Color'
    return image


def is_below(path, folder):
    try:
        return os.path.commonpath([os.path.abspath(path), os.path.abspath(folder)]) == os.path.abspath(folder)
    except ValueError:
        return False


def mesh(name, vertices, faces, uv=None):
    data = bpy.data.meshes.new(name)
    data.from_pydata(vertices, [], faces)
    if uv is not None:
        layer = data.uv_layers.new(name="UVMap")
        for loop in data.loops:
            layer.data[loop.index].uv = uv[loop.vertex_index]
    data.update()
    return data


def cube_mesh(name):
    vertices = [(-1, -1, -1), (1, -1, -1), (1, 1, -1), (-1, 1, -1), (-1, -1, 1), (1, -1, 1), (1, 1, 1), (-1, 1, 1)]
    faces = [(0, 3, 2, 1), (4, 5, 6, 7), (0, 1, 5, 4), (1, 2, 6, 5), (2, 3, 7, 6), (3, 0, 4, 7)]
    return mesh(name, vertices, faces)


def quad_mesh(name, offset=(0.0, 0.0, 0.0)):
    ox, oy, oz = offset
    vertices = [(ox - 1, oy - 1, oz), (ox + 1, oy - 1, oz), (ox + 1, oy + 1, oz), (ox - 1, oy + 1, oz)]
    uv = [(0.0, 0.0), (1.0, 0.0), (1.0, 1.0), (0.0, 1.0)]
    return mesh(name, vertices, [(0, 1, 2, 3)], uv)


def add_object(name, data, collection):
    obj = bpy.data.objects.new(name, data)
    collection.objects.link(obj)
    return obj


def new_material(name):
    material = bpy.data.materials.new(name)
    if material.node_tree is None:
        material.use_nodes = True   # before Blender 5.0, a new material has no node tree of its own
    tree = material.node_tree
    bsdf = next(node for node in tree.nodes if node.type == 'BSDF_PRINCIPLED')
    return material, tree, bsdf


def image_node(tree, image, socket, location):
    node = tree.nodes.new('ShaderNodeTexImage')
    node.image = image
    node.location = location
    tree.links.new(node.outputs['Color'], socket)
    return node


# ---------------- The cases ----------------

def make_lib(out, lib_stem, variant):
    fresh_file()
    scene = bpy.context.scene
    data = cube_mesh("LibMesh")
    if variant == "B":
        data.vertices[0].co.z += 0.25   # one vertex moved
    add_object("LibObject", data, scene.collection)
    save(os.path.join(out, variant, f"{lib_stem}.blend") if variant else os.path.join(out, f"{lib_stem}.blend"))


def require_lib(out, lib_stem):
    """The library main's content links; checked before a case writes anything."""
    lib_path = os.path.join(out, f"{lib_stem}.blend")
    if not os.path.isfile(lib_path):
        raise RuntimeError(f"{lib_path} does not exist: give the 'lib' case too")
    return lib_path


def build_main(out, stem, lib_stem):
    """Main's content in the current (saved) file: the linked mesh, the textured panel, the hidden object, the collection
    and the second scene."""
    scene = bpy.context.scene
    lib_path = require_lib(out, lib_stem)
    with bpy.data.libraries.load(lib_path, link=True, relative=True) as (source, target):
        target.meshes = ["LibMesh"]
    add_object("LinkedCube", target.meshes[0], scene.collection)

    textures = os.path.join(out, "textures")
    color = os.path.join(textures, f"{stem}_color.png")
    metal = os.path.join(textures, f"{stem}_metal.png")
    rough = os.path.join(textures, f"{stem}_rough.png")
    write_png(color, 1)
    write_png(metal, 2)
    write_png(rough, 3)
    packed = bpy.data.images.new("PackedEmission", width=8, height=8, alpha=True)
    packed.pixels.foreach_set(pixels(8, 8, 4))
    packed.pack()

    material, tree, bsdf = new_material("PanelMaterial")
    image_node(tree, load_image(color), bsdf.inputs['Base Color'], (-600, 300))
    image_node(tree, packed, bsdf.inputs['Emission Color'], (-600, 0))
    bsdf.inputs['Emission Strength'].default_value = 1.0
    image_node(tree, load_image(metal, non_color=True), bsdf.inputs['Metallic'], (-600, -300))
    image_node(tree, load_image(rough, non_color=True), bsdf.inputs['Roughness'], (-600, -600))
    panel_mesh = quad_mesh("PanelMesh", (3.0, 0.0, 0.0))
    panel_mesh.materials.append(material)
    panel = add_object("Panel", panel_mesh, scene.collection)
    subdivision = panel.modifiers.new("Subdivision", 'SUBSURF')
    subdivision.levels = 1
    subdivision.render_levels = 1

    hidden = add_object("Hidden", quad_mesh("HiddenMesh", (0.0, 3.0, 0.0)), scene.collection)
    hidden.hide_set(True, view_layer=scene.view_layers[0])

    props = bpy.data.collections.new("Props")
    scene.collection.children.link(props)
    add_object("Prop", quad_mesh("PropMesh", (0.0, -3.0, 0.0)), props)

    second = bpy.data.scenes.new("Second")
    add_object("SecondObject", mesh("SecondMesh", [(0, 0, 0), (1, 0, 0), (0, 1, 0)], [(0, 1, 2)]), second.collection)


def move_viewport():
    """Moves every 3D view of the file's screens (UI data only: the export loads no UI); the 3D cursor when there is none."""
    moved = 0
    for screen in bpy.data.screens:
        for area in screen.areas:
            for space in area.spaces:
                if space.type == 'VIEW_3D' and space.region_3d is not None:
                    space.region_3d.view_location.x += 1.5
                    space.region_3d.view_distance += 2.0
                    moved += 1
    if moved == 0:
        bpy.context.scene.cursor.location.x += 1.5
        log("no 3D view in this file: the 3D cursor moved instead")
    return moved


def make_main(out, stem, lib_stem, variants):
    require_lib(out, lib_stem)
    fresh_file()
    path = os.path.join(out, f"{stem}.blend")
    save(path)   # saved first, so its paths are written relative to <out>
    build_main(out, stem, lib_stem)
    save(path)
    if "B" in variants:
        move_viewport()
        save(os.path.join(out, "B", f"{stem}.blend"), copy=True)
        bpy.ops.wm.revert_mainfile(use_scripts=False)
    if "C" in variants:
        bpy.data.meshes["PanelMesh"].vertices[0].co.z += 0.1   # one vertex of the file's own mesh moved
        save(os.path.join(out, "C", f"{stem}.blend"), copy=True)


def make_image_case(out, stem, image_path, write):
    fresh_file()
    path = os.path.join(out, f"{stem}.blend")
    save(path)
    if write:
        write_png(image_path, 5)
        image = load_image(image_path)
        image.filepath = os.path.abspath(image_path)   # absolute: outside the mount wherever the .blend is copied
    else:
        image = bpy.data.images.new("MissingImage", width=4, height=4)
        image.source = 'FILE'
        image.filepath = bpy.path.relpath(image_path)
    material, tree, bsdf = new_material("ImageMaterial")
    image_node(tree, image, bsdf.inputs['Base Color'], (-600, 300))
    quad = quad_mesh("ImageMesh")
    quad.materials.append(material)
    add_object("ImageObject", quad, bpy.context.scene.collection)
    save(path)


def write_cache(cache_path):
    """An Alembic (or USD) file holding one mesh, written from a scratch scene."""
    os.makedirs(os.path.dirname(cache_path), exist_ok=True)
    fresh_file()
    add_object("CacheSource", cube_mesh("CacheSourceMesh"), bpy.context.scene.collection)
    if cache_path.endswith(".abc"):
        bpy.ops.wm.alembic_export(filepath=cache_path, start=1, end=1, as_background_job=False)
    else:
        bpy.ops.wm.usd_export(filepath=cache_path)
    log(f"wrote {cache_path}")


def import_cache(cache_path):
    """The cache's mesh, read through a cache file (a MeshSequenceCache modifier) even though it is not animated."""
    if cache_path.endswith(".abc"):
        bpy.ops.wm.alembic_import(filepath=cache_path, as_background_job=False, always_add_cache_reader=True)
    else:
        bpy.ops.wm.usd_import(filepath=cache_path)
    if not bpy.data.cache_files:
        raise RuntimeError(f"importing {cache_path} made no cache file")
    for cache in bpy.data.cache_files:
        cache.filepath = bpy.path.relpath(cache_path)


def cache_extension():
    return ".abc" if hasattr(bpy.ops.wm, "alembic_export") and bpy.ops.wm.alembic_export.poll() else ".usdc"


def make_cache(out, stem):
    cache_path = os.path.join(out, "caches", f"{stem}{cache_extension()}")
    write_cache(cache_path)
    fresh_file()
    path = os.path.join(out, f"{stem}.blend")
    save(path)
    import_cache(cache_path)
    save(path)


def build_attributes(out, stem):
    """A quad whose material reads two corner attributes (not UV maps) through Attribute nodes."""
    data = quad_mesh("AttributesMesh", (0.0, 6.0, 0.0))
    for name, scale in (("UVA", 1.0), ("UVB", 0.5)):
        attribute = data.attributes.new(name, 'FLOAT_VECTOR', 'CORNER')
        for loop in data.loops:
            u, v = data.uv_layers["UVMap"].data[loop.index].uv
            attribute.data[loop.index].vector = (u * scale, v * scale, 0.0)
    material, tree, bsdf = new_material("AttributeMaterial")
    textures = os.path.join(out, "textures")
    for name, socket, seed, y in (("UVA", 'Base Color', 6, 300), ("UVB", 'Emission Color', 7, 0)):
        path = os.path.join(textures, f"{stem}_attr_{name.lower()}.png")
        write_png(path, seed)
        node = image_node(tree, load_image(path), bsdf.inputs[socket], (-600, y))
        attribute = tree.nodes.new('ShaderNodeAttribute')
        attribute.attribute_type = 'GEOMETRY'
        attribute.attribute_name = name
        attribute.location = (-900, y)
        tree.links.new(attribute.outputs['Vector'], node.inputs['Vector'])
    bsdf.inputs['Emission Strength'].default_value = 1.0
    data.materials.append(material)
    add_object("Attributes", data, bpy.context.scene.collection)


def make_determinism(out, stem, lib_stem):
    require_lib(out, lib_stem)
    cache_path = os.path.join(out, "caches", f"{stem}{cache_extension()}")
    write_cache(cache_path)
    fresh_file()
    path = os.path.join(out, f"{stem}.blend")
    save(path)
    build_main(out, stem, lib_stem)
    import_cache(cache_path)
    build_attributes(out, stem)
    save(path)


def make_twin(out, stem):
    fresh_file()
    path = os.path.join(out, f"{stem}.blend")
    save(path)
    used = os.path.join(out, "textures", f"{stem}_twin.png")
    write_png(used, 8)
    for copy in (os.path.join(out, "backup", f"{stem}_twin.png"), os.path.join(out, "textures", f"{stem}_copy.png")):
        os.makedirs(os.path.dirname(copy), exist_ok=True)
        shutil.copyfile(used, copy)
        load_image(copy).use_fake_user = True   # in the file, used by nothing
        log(f"wrote {copy}")
    material, tree, bsdf = new_material("TwinMaterial")
    image_node(tree, load_image(used), bsdf.inputs['Base Color'], (-600, 300))
    quad = quad_mesh("TwinMesh")
    quad.materials.append(material)
    add_object("TwinObject", quad, bpy.context.scene.collection)
    save(path)


def add_quads(materials):
    """One quad per (name, material), side by side, in the scene."""
    for n, (name, material) in enumerate(materials):
        quad = quad_mesh(f"{name}Mesh", (3.0 * n, 0.0, 0.0))
        quad.materials.append(material)
        add_object(name, quad, bpy.context.scene.collection)


def make_shared(out, stem):
    """One file copied for a base colour and composed alone for a roughness (the roughness socket fills the image's G from
    the file and its B with white, so the export encodes a new image, named after the file's stem as the copy is)."""
    fresh_file()
    path = os.path.join(out, f"{stem}.blend")
    save(path)
    shared = os.path.join(out, "textures", f"{stem}_shared.png")
    write_png(shared, 9)
    image = load_image(shared)
    direct, tree, bsdf = new_material("SharedDirect")
    image_node(tree, image, bsdf.inputs['Base Color'], (-600, 300))
    rough, tree, bsdf = new_material("SharedRough")
    image_node(tree, image, bsdf.inputs['Roughness'], (-600, 300))
    add_quads((("SharedDirect", direct), ("SharedRough", rough)))
    save(path)


def make_alpha(out, stem):
    """One file copied for a base colour, and composed with a separate alpha image for another base colour (the exporter
    keeps base colour and alpha in one image, named after both image datablocks)."""
    fresh_file()
    path = os.path.join(out, f"{stem}.blend")
    save(path)
    albedo = os.path.join(out, "textures", f"{stem}_albedo.png")
    opacity = os.path.join(out, "textures", f"{stem}_opacity.png")
    write_png(albedo, 10)
    write_png(opacity, 11)
    albedo_image = load_image(albedo)
    direct, tree, bsdf = new_material("AlbedoDirect")
    image_node(tree, albedo_image, bsdf.inputs['Base Color'], (-600, 300))
    alpha, tree, bsdf = new_material("AlbedoAlpha")
    image_node(tree, albedo_image, bsdf.inputs['Base Color'], (-600, 300))
    image_node(tree, load_image(opacity, non_color=True), bsdf.inputs['Alpha'], (-600, 0))
    add_quads((("AlbedoDirect", direct), ("AlbedoAlpha", alpha)))
    save(path)


def write_obj(path, moved):
    """A Wavefront OBJ of one quad (one vertex raised when moved), written as text."""
    os.makedirs(os.path.dirname(path), exist_ok=True)
    vertices = [(0.0, 0.0, 0.0), (1.0, 0.0, 0.0), (1.0, 1.0, 0.5 if moved else 0.0), (0.0, 1.0, 0.0)]
    with open(path, "w", encoding="ascii", newline="\n") as obj:
        obj.write("o Rock\n" + "".join(f"v {x} {y} {z}\n" for x, y, z in vertices) + "f 1 2 3 4\n")
    log(f"wrote {path}")


def make_gnimport(out, stem):
    """An object whose geometry nodes import <out>/meshes/<name>_rock.obj (an Import OBJ node, its Path written relative,
    then Realize Instances), and a second Import OBJ node whose Path is linked from a String node (used by nothing). A
    Blender without that node (geometry nodes' Import nodes came in 4.5; the bridge takes 4.2) writes nothing for the case,
    so the run's other cases still are written, and its tests skip."""
    if not hasattr(bpy.types, "GeometryNodeImportOBJ"):
        log(f"wrote no {stem}.blend: Blender {bpy.app.version_string} has no Import OBJ node (it came in 4.5)")
        return
    fresh_file()
    path = os.path.join(out, f"{stem}.blend")
    save(path)
    rock = os.path.join(out, "meshes", f"{stem}_rock.obj")
    write_obj(rock, False)
    write_obj(os.path.join(out, "B", "meshes", f"{stem}_rock.obj"), True)
    group = bpy.data.node_groups.new("ImportRock", 'GeometryNodeTree')
    group.interface.new_socket("Geometry", in_out='OUTPUT', socket_type='NodeSocketGeometry')
    output = group.nodes.new('NodeGroupOutput')
    importer = group.nodes.new('GeometryNodeImportOBJ')
    importer.name = "Import Rock"
    importer.inputs['Path'].default_value = bpy.path.relpath(rock)
    realize = group.nodes.new('GeometryNodeRealizeInstances')
    group.links.new(importer.outputs[0], realize.inputs[0])
    group.links.new(realize.outputs[0], output.inputs[0])
    computed = group.nodes.new('GeometryNodeImportOBJ')
    computed.name = "Computed Import"
    text = group.nodes.new('FunctionNodeInputString')
    text.string = bpy.path.relpath(rock)
    group.links.new(text.outputs[0], computed.inputs['Path'])
    obj = add_object("Rock", mesh("RockBase", [(0, 0, 0), (1, 0, 0), (0, 1, 0)], [(0, 1, 2)]), bpy.context.scene.collection)
    obj.modifiers.new("ImportRock", 'NODES').node_group = group
    save(path)


def make_webp(out, stem):
    """Two materials whose base colours are WebP images: a packed one ("PackedWebp", its file written, packed, then
    removed) and a file one ("FileWebp", <out>/textures/<name>_file.webp); B/textures/<name>_file.webp is the file with
    other pixels."""
    fresh_file()
    path = os.path.join(out, f"{stem}.blend")
    save(path)
    textures = os.path.join(out, "textures")
    packed_path = os.path.join(textures, f"{stem}_packed.webp")
    file_path = os.path.join(textures, f"{stem}_file.webp")
    write_png(packed_path, 12, file_format='WEBP')
    write_png(file_path, 13, file_format='WEBP')
    write_png(os.path.join(out, "B", "textures", f"{stem}_file.webp"), 14, file_format='WEBP')
    packed = load_image(packed_path)
    packed.name = "PackedWebp"
    packed.pack()
    os.remove(packed_path)
    log(f"packed and removed {packed_path}")
    image = load_image(file_path)
    image.name = "FileWebp"
    materials = []
    for name, datablock in (("PackedWebpMaterial", packed), ("FileWebpMaterial", image)):
        material, tree, bsdf = new_material(name)
        image_node(tree, datablock, bsdf.inputs['Base Color'], (-600, 300))
        materials.append((name.replace("Material", ""), material))
    add_quads(materials)
    save(path)


def make_udim(out, stem):
    """A UDIM image <out>/textures/<name>_tile.<UDIM>.png with one tile, 1001 (a quad's UVs), as one material's roughness:
    the export composes that tile (a channel of it, the others white) under the tile's own name. And the tile's file loaded
    as a plain image, another material's base colour, which the export copies."""
    fresh_file()
    path = os.path.join(out, f"{stem}.blend")
    save(path)
    tile = os.path.join(out, "textures", f"{stem}_tile.1001.png")
    write_png(tile, 15)
    tiled = bpy.data.images.load(tile, check_existing=False)
    tiled.name = "UdimTiles"
    tiled.source = 'TILED'
    tiled.filepath = bpy.path.relpath(os.path.join(out, "textures", f"{stem}_tile.<UDIM>.png"))
    tiled.colorspace_settings.name = 'Non-Color'
    tiled.reload()
    tiles = [entry.number for entry in tiled.tiles]
    if tiles != [1001]:
        raise RuntimeError(f"the UDIM image {tiled.filepath} has the tiles {tiles}, not [1001]")
    direct, tree, bsdf = new_material("UdimDirect")
    image_node(tree, load_image(tile), bsdf.inputs['Base Color'], (-600, 300))
    rough, tree, bsdf = new_material("UdimRough")
    image_node(tree, tiled, bsdf.inputs['Roughness'], (-600, 300))
    add_quads((("UdimDirect", direct), ("UdimRough", rough)))
    save(path)


def make_names(out, stem):
    """Images whose file names the exporter would get wrong on Windows: a generated image named "../<name>_escape" (the
    exporter names a file after the datablock when no PNG or JPEG file is its source, '/' and all), and
    <out>/textures/<name>_wood.png, one material's base colour, beside <out>/textures/<name>_WOOD.webp, another's (the PNG
    the exporter writes of a WebP is named as the WebP, "<name>_WOOD.png", which differs from "<name>_wood.png" in case
    only)."""
    fresh_file()
    path = os.path.join(out, f"{stem}.blend")
    save(path)
    escape = bpy.data.images.new(f"../{stem}_escape", width=8, height=8)
    escape.generated_type = 'COLOR_GRID'
    if escape.name != f"../{stem}_escape":
        raise RuntimeError(f"the generated image is named '{escape.name}', not '../{stem}_escape'")
    wood = os.path.join(out, "textures", f"{stem}_wood.png")
    webp = os.path.join(out, "textures", f"{stem}_WOOD.webp")
    write_png(wood, 16)
    write_png(webp, 17, file_format='WEBP')
    materials = []
    for name, image in (("Escape", escape), ("Wood", load_image(wood)), ("WoodWebp", load_image(webp))):
        material, tree, bsdf = new_material(f"{name}Material")
        image_node(tree, image, bsdf.inputs['Base Color'], (-600, 300))
        materials.append((name, material))
    add_quads(materials)
    save(path)


def make_decoy(out, stem):
    """<out>/textures/<name>_rock.webp as a base colour, under its default datablock name "<name>_rock.webp" (the exporter
    writes it and a PNG of it, both named "<name>_rock"); and an unused image "<name>_rock.png" (a fake user) of
    <out>/textures/<name>_rock.png, which does not exist. B/textures/<name>_rock.webp is the WebP with other pixels."""
    fresh_file()
    path = os.path.join(out, f"{stem}.blend")
    save(path)
    rock = os.path.join(out, "textures", f"{stem}_rock.webp")
    write_png(rock, 19, file_format='WEBP')
    write_png(os.path.join(out, "B", "textures", f"{stem}_rock.webp"), 20, file_format='WEBP')
    decoy = bpy.data.images.new(f"{stem}_rock.png", width=4, height=4)
    decoy.source = 'FILE'
    decoy.filepath = bpy.path.relpath(os.path.join(out, "textures", f"{stem}_rock.png"))
    decoy.use_fake_user = True
    material, tree, bsdf = new_material("DecoyMaterial")
    image_node(tree, load_image(rock), bsdf.inputs['Base Color'], (-600, 300))
    add_quads((("Decoy", material),))
    save(path)


def make_alias(out, stem):
    """One file under two names: <out>/textures/<name>_tex.png, one material's base colour (the export copies it), and
    <out>/textures/<name>_link.png, a hard link of it, another's roughness (the export composes an image of it)."""
    fresh_file()
    path = os.path.join(out, f"{stem}.blend")
    save(path)
    tex = os.path.join(out, "textures", f"{stem}_tex.png")
    link = os.path.join(out, "textures", f"{stem}_link.png")
    write_png(tex, 18)
    if os.path.exists(link):
        os.remove(link)
    os.link(tex, link)
    log(f"linked {link} to {tex}")
    direct, tree, bsdf = new_material("AliasDirect")
    image_node(tree, load_image(tex), bsdf.inputs['Base Color'], (-600, 300))
    rough, tree, bsdf = new_material("AliasRough")
    image_node(tree, load_image(link, non_color=True), bsdf.inputs['Roughness'], (-600, 300))
    add_quads((("AliasDirect", direct), ("AliasRough", rough)))
    save(path)


# ---------------- Arguments ----------------

def is_stem(stem):
    return bool(stem) and not any(c in stem for c in '/\\:*?"<>|')


def parse_arguments(argv):
    parser = argparse.ArgumentParser(prog="make_fixtures.py", description="Writes FRTEngine2's .blend test fixtures.")
    parser.add_argument("out", help="the folder every file goes below")
    parser.add_argument("cases", help="comma-separated cases, or 'all': " + ", ".join(CASES))
    parser.add_argument("--name", action="append", default=[],
                        help="<stem>: the stem of the one non-library case family given; or <family>=<stem>, once per family "
                             "(" + ", ".join(FAMILIES) + ")")
    parser.add_argument("--lib-name", default="lib", help="the library's stem (default: lib)")
    parser.add_argument("--outside-dir", help="where the outside case's image goes (default: <out>/../outside)")
    parser.add_argument("--compress", action="store_true", help="save every .blend zstd-compressed")
    args = parser.parse_args(argv)
    cases = list(CASES) if args.cases == "all" else [case.strip() for case in args.cases.split(",") if case.strip()]
    unknown = [case for case in cases if case not in CASES]
    if unknown or not cases:
        parser.error(f"unknown case(s) {', '.join(unknown) or '(none given)'}; the cases are: {', '.join(CASES)}")
    families = sorted({("main" if case in MAIN_FAMILY else case) for case in cases if case not in ("lib", "lib-b")})
    names = {}
    for value in args.name:
        family, separator, stem = value.partition("=")
        if not separator:
            stem = value
            if len(args.name) > 1 or len(families) != 1:
                parser.error(f"--name {value} without a family names the only case family, but the cases give "
                             f"{len(families)} ({', '.join(families) or 'none'}) and --name is given {len(args.name)} "
                             "time(s): use --name <family>=<stem>")
            family = families[0]
        elif family not in FAMILIES:
            parser.error(f"--name {value}: '{family}' is not a case family ({', '.join(FAMILIES)})")
        elif family not in families:
            parser.error(f"--name {value}: no case of the family '{family}' was given")
        elif family in names:
            parser.error(f"--name names the family '{family}' twice")
        if not is_stem(stem):
            parser.error(f"'{stem}' is not a file stem")
        names[family] = stem
    if not is_stem(args.lib_name):
        parser.error(f"'{args.lib_name}' is not a file stem")
    stems = {family: names.get(family, family) for family in families}
    for family, stem in stems.items():
        clash = [other for other, other_stem in stems.items() if other != family and other_stem.casefold() == stem.casefold()]
        if clash or stem.casefold() == args.lib_name.casefold():
            parser.error(f"the {family} case's stem '{stem}' is also the {clash[0] if clash else 'library'}'s: one file "
                         "would overwrite the other")
    args.cases = cases
    args.names = stems
    args.out = os.path.abspath(args.out)
    args.outside_dir = os.path.abspath(args.outside_dir or os.path.join(args.out, os.pardir, "outside"))
    return args


def main():
    argv = sys.argv[sys.argv.index("--") + 1:] if "--" in sys.argv else []
    try:
        args = parse_arguments(argv)
    except SystemExit as exit:
        return 2 if exit.code else 0
    log(f"Blender {bpy.app.version_string} ({bpy.app.build_hash.decode(errors='replace')}), Python {sys.version.split()[0]}; "
        f"writing {', '.join(args.cases)} to {args.out}")
    cases = set(args.cases)
    COMPRESS[0] = args.compress
    lib = args.lib_name
    stem = args.names.get
    try:
        # A fixed order: the library before every case that links it.
        if "lib" in cases:
            make_lib(args.out, lib, "")
        if "lib-b" in cases:
            make_lib(args.out, lib, "B")
        if cases & set(MAIN_FAMILY):
            variants = ({"B"} if "main-b" in cases else set()) | ({"C"} if "main-c" in cases else set())
            make_main(args.out, stem("main"), lib, variants)
        if "outside" in cases:
            name = stem("outside")
            make_image_case(args.out, name, os.path.join(args.outside_dir, f"{name}_outside.png"), write=True)
        if "missing" in cases:
            name = stem("missing")
            make_image_case(args.out, name, os.path.join(args.out, "textures", f"{name}_missing.png"), write=False)
        if "cache" in cases:
            make_cache(args.out, stem("cache"))
        if "determinism" in cases:
            make_determinism(args.out, stem("determinism"), lib)
        if "twin" in cases:
            make_twin(args.out, stem("twin"))
        if "shared" in cases:
            make_shared(args.out, stem("shared"))
        if "alpha" in cases:
            make_alpha(args.out, stem("alpha"))
        if "gnimport" in cases:
            make_gnimport(args.out, stem("gnimport"))
        if "webp" in cases:
            make_webp(args.out, stem("webp"))
        if "udim" in cases:
            make_udim(args.out, stem("udim"))
        if "names" in cases:
            make_names(args.out, stem("names"))
        if "decoy" in cases:
            make_decoy(args.out, stem("decoy"))
        if "alias" in cases:
            make_alias(args.out, stem("alias"))
    except Refusal as refusal:
        log(f"the %TEMP% refusal: {refusal}")
        return REFUSAL_EXIT
    except Exception:
        traceback.print_exc()
        sys.stderr.flush()
        log("failed")
        return 1
    log("done")
    return 0


if __name__ == "__main__":
    code = main()
    sys.stdout.flush()
    sys.stderr.flush()
    sys.exit(code)
