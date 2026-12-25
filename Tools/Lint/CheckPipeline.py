"""Keeps the asset system's builders pure functions (design §7.3, "The builder contract").

A builder is a pure function of its resolved settings, its recorded inputs and its declared target facets:
the derived-data cache keys its outputs by exactly those. Anything else a builder reads - a file it opens on
its own, the config, the engine's paths, the memory pool, state a global keeps from one run to the next, the
order a hash table happens to iterate in - is an input the key does not see, and a cache hit then serves an
output its inputs no longer produce, on this machine or on the next one. The compiler cannot see that. Each
gate below rejects one pattern that causes it, in every file a builder is made of: FRT.bat builder-hashes
lists them in Local/Build/PipelineSources.txt from the builder table (Core/Source/Assets/BuilderVersions.inl),
shared conversion code included, wherever it lives, and every build of Core writes the list again.

    python -I Tools/Lint/CheckPipeline.py [--list=<file>]

Prints every hit, then a count per gate; exit code 1 when there is any, when the list is missing (build the
engine, or run FRT.bat builder-hashes, first) or names a file that is gone. Comments and string literals are
not checked. ALLOWED holds the few legitimate exemptions, each one use in one file with its reason, never a
whole file. The one exception is EXEMPT_TREES: a vendored third-party tree, by name with its reason, whose
listed files are counted and not read (Assimp, M9a decision 18). Besides the list, the files NAMED_SOURCES names
are scanned by name whether or not a builder row lists them yet (the model pipeline's, M9a decision 18), and
they must pass every gate. Before it looks at the sources it checks itself against SELF_TEST (code each gate
must and must not flag) and SELF_TEST_EXEMPTIONS, so a regex that stopped matching fails the lint instead of
passing everything. Standard library only.

The crt-transcendental gate is design §7.7's rule 2 (M8 decision 20): no CRT transcendental - pow, exp, exp2,
log, log2, log10, sin, cos, tan, their f forms, std::, ::std:: or :: spelled, or through a parenthesized name - is
called on an output path, because its last bit is the CRT's and the CPU's choice (FMA3 or not), which no key
records: an output computed through one can differ between two machines with equal keys. A builder that needs
one commits a table instead (the Texture kernel's sRGB tables).

ThirdParty/Stb/stb_image.h is exempted use by use ahead of the Texture row that lists it (M8 decision 20): its two
pow calls are the HDR conversions, compiled out of the kernel's TU by STBI_NO_HDR and STBI_NO_LINEAR; its two
fopen calls are stb's stdio API on compilers other than MSVC, and no builder opens a file through stb (the kernel
decodes from memory); its twelve mutable globals are stb's configuration, which only stbi_set_* and the HDR
setters write and no FRT code calls, a table stb does not declare const, and the failure message a failed decode
writes and reads back on its own thread. The kernel's images-decoded counter (ImagesDecoded, behind
GetImagesDecodedCount) is exempt as the YAML parse counter is: a diagnostic no decode reads.

ThirdParty/assimp/ is exempted as a tree, by name, ahead of the Translate:Model.Gltf row that lists it (M9a decision
18): third-party importer code, not a builder's own. Its file reads go through the one Assimp I/O system,
AssimpRecordingIo, which records every file it opens as a Translate input; ImportGltfScene owns its flags, makes one
Importer per call and leaves Assimp's logger the null one; and its determinism is proven, not assumed - by the model
kernel's golden (MeshKernel-Demo.txt, today's bytes), by assets build --determinism-check, and for its two
output-affecting threshold cosines by ModelKernelTest.AssimpThresholdCosinesAreEqualWithAndWithoutFma3. Its hundreds
of files cannot be exempted use by use as stb_image.h's are. The same row lists ThirdParty/cgltf/cgltf.h, whose one
hit, cgltf_default_file_read's fopen, is exempted use by use: FRT parses glTF JSON from memory (cgltf_parse) and never
calls cgltf's file API. The model pipeline's own files (NAMED_SOURCES: the kernel, the derived mesh data, the
intermediate, the glTF labels, the cooked mesh and model formats, the Mesh and Model builders, Translate's import and
its recording I/O) are FRT code, scanned by name from M9a's stage 0 on, before any row lists them. Rule 2's gate does
not name atan2, sinh, cosh, tanh, cbrt or hypot: at M9a's stage 0 neither these files nor the code they are lifted
from (Graphics/Model.cpp, Graphics/Render/Scene/GpuScene.cpp) call one, and a piece that needs one adds it to
TRANSCENDENTALS. Their one exemption is the model-imports counter (ModelImports in MeshTypes.cpp, behind
GetModelImportsCount), a diagnostic as ImagesDecoded is.

The Translate:Model.Gltf row lists GltfImporter.* and GltfParse.* (M9a decision 48), which hold the importer's Analyze
beside Translate. Analyze's own file probes - FileExists's stat and its path parameter, ResolveUri's folder, GltfParse's
GLB chunk read - are exempted use by use (S0 request 8, orchestrator decision O2): the registry runs them when it records
the file, Translate never calls them (it reads through the build context), and a probe added to Translate is flagged as
any other.

What the gates cannot see: a mutable global reached through a function of a file outside the list, a hash
table iterated through a reference or a function's result, a file opened by a library the builder calls, a
transcendental called through a pointer or a macro. The list grows as builders do; a builder's own sources stay
small and plain so that the patterns suffice. Tools/Lint/CheckPipelineTest.py tests the gates and the exemptions
on text in memory (verify's 'lint pipeline self-test' step).
"""
import glob
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
DEFAULT_LIST = os.path.join(ROOT, 'Local', 'Build', 'PipelineSources.txt')

# The CRT transcendentals rule 2 names (M8 decision 20), with their f forms.
TRANSCENDENTALS = r'(?:pow|exp2?|log(?:2|10)?|sin|cos|tan)f?'

# (name, pattern, why): line patterns, matched on code with comments and literals blanked.
LINE_GATES = [
    # The file classes too (M9a: GltfParse's ReadGlbJsonChunk reads through CBlockingFileReader, which the Translate row
    # lists): a reader or a lock opens a file as surely as a call does.
    ('platform-file', r'\bplatform::(?:Read\w*|Stat|GetFileIdentity|EnumerateDirectory|Write\w*|CAppendFile|CBlockingFileReader'
     r'|CExclusiveFileLock|RemoveFile|TouchFile|MoveToTrash|ReplaceFileAtomic|GetLoadedModulePath)\b',
     'file access the key does not record - a read, a probe, a listing, a write: inputs come through the build context'),
    ('raw-file', r'\bstd::[io]?fstream\b|\b_?w?fopen\b|\bCreateFile(?:2|[AW])?\b',
     'file access past the platform layer: the C and C++ libraries, Win32'),
    ('std-filesystem', r'\bstd::filesystem\b', 'paths and file access: a key never holds a path, a builder never opens files'),
    ('config', r'\bCConfig\b', 'config values are inputs only when recorded (GetConfig), never read directly'),
    ('paths', r'\bpaths::', "the engine's and project's directories differ per machine and checkout"),
    ('memory-pool', r'\bCMemoryPool\b', 'TLSF is single-threaded; builders run on workers'),
    ('tarray', r'\bTArray\b', 'allocates from TLSF, which is single-threaded; builders run on workers'),
    ('trefshared', r'\bTRefShared\b', 'allocates from TLSF, which is single-threaded; builders run on workers'),
    # Design §7.7 rule 2 (M8 decision 20): a call of a CRT transcendental, plain, f, std::, ::std:: or :: spelled, also
    # through a parenthesized name ((std::pow)(...)) and right after an operator (x>pow(, a>>exp(, c ? 1 :sin(); never a
    # member (.log(, ->sin(), another namespace's or class's function (log::Info(, math::pow(, T<U>::pow() or a longer
    # name (Dialog(, power(). The four forms: std:: (or ::std::), global ::, plain, parenthesized.
    ('crt-transcendental',
     r'(?:(?<![\w.:])(?<!->)(?:::)?std::' + TRANSCENDENTALS + r'\s*\('
     r'|(?<![\w.:>)\]])::' + TRANSCENDENTALS + r'\s*\('
     r'|(?<![\w.])(?<!->)(?<!::)' + TRANSCENDENTALS + r'\s*\('
     r'|\(\s*(?:(?:::)?std::|::)?' + TRANSCENDENTALS + r'\s*\)\s*\()',
     "rule 2 (design 7.7): a CRT transcendental's last bit is the CRT's and the CPU's (FMA3) choice, which no key "
     'records, so equal keys can give different outputs on two machines: commit a table (M8 decision 20)'),
]
# Computed per file (see check_unordered_iteration and check_mutable_globals).
UNORDERED_GATE = ('unordered-iteration', 'iteration order of a hash table is not part of any key: sort first')
GLOBAL_GATE = ('mutable-global', 'state kept between runs is an input no key records')
GATE_NAMES = [name for name, _, _ in LINE_GATES] + [UNORDERED_GATE[0], GLOBAL_GATE[0]]

# The exemptions, one use each: (path fragment, gate, pattern, reason, while_unlisted). A line of a file
# whose path contains the fragment is exempt from a line gate when nothing of the gate's match is left
# once every exempt use is cut out of it, so a line that mixes an exempt use with another one is still
# flagged; a hit of a computed gate is exempt when the pattern matches its text. while_unlisted, when
# set, is a path fragment: the exemption lapses as soon as a listed file contains it. Never a whole file:
# a read or a probe added later to an exempt file is flagged like any other.
SHADER_COMPILER = 'Core/Source/Graphics/Render/RHI/ShaderCompiler.'
SHADER_CACHE = 'Core/Source/Graphics/Render/RHI/ShaderCache.'
CSV_IMPORTER = 'Core/Source/Assets/Pipeline/Importers/CsvTableImporter.cpp'
YAML_PARSER = 'Core/Source/Reflect/DataTreeYaml.cpp'
STB_IMAGE = 'ThirdParty/Stb/stb_image.h'
TEXTURE_KERNEL = 'Core/Source/Assets/Pipeline/Builders/TextureKernel.cpp'
MESH_TYPES = 'Core/Source/Assets/Types/MeshTypes.cpp'
CGLTF = 'ThirdParty/cgltf/cgltf.h'
GLTF_IMPORTER = 'Core/Source/Assets/Pipeline/Importers/GltfImporter.cpp'
GLTF_PARSE = 'Core/Source/Assets/Pipeline/GltfParse.'
ALLOWED = [
    # The DXC bridge is the shader step's file access: its include handler plays the build context's
    # ReadFile, and every file it opens is recorded (SShaderBinary::Dependencies), which the shader cache
    # keys by mount path and content hash (§14.5). Shaders stay path-addressed engine code.
    (SHADER_COMPILER, 'std-filesystem', r'\bstd::filesystem::path\b',
     'the path type (parameters, members, path arithmetic): naming a file opens nothing', None),
    (SHADER_COMPILER, 'std-filesystem',
     r'\bstd::filesystem::weakly_canonical\(\s*(?:InShaderRoot|Desc\.SourcePath|resolved)\s*,\s*ec\s*\)',
     'one name for the shader root, the main file and an include that was opened, for the cache to make '
     'mount paths of', None),
    (SHADER_COMPILER, 'platform-file', r'\bplatform::ReadFileText\(\s*Path\b',
     "LoadSourceBlob: the one read of the main file and of each include, every one recorded", None),
    # The include probes: a candidate that exists is read through LoadSourceBlob and recorded with its hash,
    # and one that does not is recorded too, as an "Absent" input (SShaderBinary::FilesMissing), so a header
    # created later at a higher-priority place changes the key instead of being missed (§14.5).
    (SHADER_COMPILER, 'std-filesystem', r'\bstd::filesystem::exists\(\s*candidate\s*,\s*ec\s*\)',
     'include probe whose outcome, found or absent, the cache records as a discovered input', None),
    (SHADER_COMPILER, 'std-filesystem', r'\bstd::filesystem::weakly_canonical\(\s*candidate\s*,\s*ec\s*\)',
     'the one name of an absent candidate, recorded as an "Absent" input', None),
    (SHADER_COMPILER, 'platform-file', r'\bplatform::ReadFileChunksStable\(\s*Path\s*,',
     'hashes what the key records: the bytes of a file DXC read, and the DXC binaries of its identity', None),
    (SHADER_COMPILER, 'platform-file', r'\bplatform::GetLoadedModulePath\(\s*"\s*"\s*\)',
     'GetDxcIdentity: which DXC modules this process loaded, to hash them into the key (the compiler identity)', None),
    (SHADER_COMPILER, 'paths', r'\bpaths::GetEngineDir\(\)',
     "where ThirdParty/Dxc/VERSION.txt is; only its content hash enters the key (the compiler identity)", None),
    # The shader cache: its file access is the build context's bookkeeping - turning paths into mount paths
    # for keys and re-hashing recorded inputs to match a manifest set - never an unrecorded read.
    (SHADER_CACHE, 'std-filesystem', r'\bstd::filesystem::path\b',
     'the path type (parameters, members, path arithmetic): naming a file opens nothing; keys get mount paths',
     None),
    (SHADER_CACHE, 'std-filesystem', r'\bstd::filesystem::weakly_canonical\(\s*Desc\.SourcePath\s*,\s*ec\s*\)',
     'one name for the main file, for ToMountPath', None),
    (SHADER_CACHE, 'platform-file', r'\bplatform::ReadFileChunksStable\(\s*Path\s*,',
     'HashCurrentFile: the race-free re-hash of a recorded input or the main file, to match manifest sets',
     None),
    (SHADER_CACHE, 'platform-file', r'\bplatform::Stat\(\s*Path\s*\)',
     "HashCurrentFile's stats around that re-hash: whether the file is the one a remembered hash was taken of",
     None),
    (SHADER_CACHE, 'platform-file', r'\bplatform::Stat\(\s*\*path\s*\)',
     'IsInputCurrent: whether a recorded "Absent" input is still absent, to match manifest sets', None),
    # The Translate:DataTable.Csv row lists DataTable.Csv's importer, whose Translate shares its file with the importer's
    # Analyze. Analyze's LocateSetting reads the file's .meta, on a settings error only, to put the problem
    # at the meta's line: diagnostics placement for the registry, never reached from Translate, whose settings are the
    # step's resolved ones and whose problems name the setting's field path.
    (CSV_IMPORTER, 'std-filesystem', r'\bstd::filesystem::path\s+metaPath\s*=\s*In\.Path\b',
     "Analyze's LocateSetting: the meta's path beside the analyzed file, for a settings problem's line; Translate never "
     'calls it', None),
    (CSV_IMPORTER, 'platform-file', r'\bplatform::ReadFileBytes\(\s*metaPath\s*\)',
     "Analyze's LocateSetting: reads the meta to place a settings problem at its line; Translate never calls it", None),
    # The parse counter that the tree cache's tests and the importers' timings read (GetYamlParseCount): one relaxed
    # increment per parse, never read by a parse, so no output depends on it.
    (YAML_PARSER, 'mutable-global', r'\bYamlParseCount\b',
     'a diagnostic counter of parses (GetYamlParseCount); no parse reads it', None),
    # stb_image's only CRT transcendentals (M8 decision 20), exempted by name ahead of the Texture row whose globs list the
    # header: the LDR/HDR conversions, which the Texture kernel's TU compiles out (it defines STBI_NO_HDR and
    # STBI_NO_LINEAR before STB_IMAGE_IMPLEMENTATION), which no claimed extension reaches and which no FRT code calls
    # (no stbi_loadf, no stbi_is_hdr).
    (STB_IMAGE, 'crt-transcendental', r'\bpow\(data\[i\*comp\+k\]/255\.0f, stbi__l2h_gamma\)',
     "stbi__ldr_to_hdr, the LDR-to-HDR conversion: compiled out by STBI_NO_LINEAR in the Texture kernel's TU, and no "
     'FRT code calls stbi_loadf', None),
    (STB_IMAGE, 'crt-transcendental', r'\bpow\(data\[i\*comp\+k\]\*stbi__h2l_scale_i, stbi__h2l_gamma_i\)',
     "stbi__hdr_to_ldr, the HDR-to-LDR conversion: compiled out by STBI_NO_HDR in the Texture kernel's TU, and no FRT "
     'code loads an HDR image', None),
    # stb_image's file access and global state (M8 decision 20), exempted use by use ahead of the Texture row too. The file
    # API is stbi__fopen's branch for compilers other than MSVC (MSVC compiles _wfopen_s and fopen_s, which the gate does
    # not name), and no builder reaches it: the Texture kernel decodes from memory (stbi_load_from_memory).
    (STB_IMAGE, 'raw-file', r'\b_wfopen\(wFilename, wMode\)',
     "stbi__fopen's non-MSVC branch (stb's stdio API): no builder opens a file through stb, the Texture kernel decodes "
     'from memory', None),
    (STB_IMAGE, 'raw-file', r'\bfopen\(filename, mode\)',
     "stbi__fopen's non-MSVC branch (stb's stdio API): no builder opens a file through stb, the Texture kernel decodes "
     'from memory', None),
    # Its configuration: written only by the stbi_set_* functions (and their _thread forms) and the HDR setters, which no
    # FRT code calls, so every decode reads the defaults.
    (STB_IMAGE, 'mutable-global', r'\bstbi__stdio_callbacks\b',
     "the stdio API's callback table, never written; no builder calls stb's stdio API", None),
    (STB_IMAGE, 'mutable-global', r'\bstbi__vertically_flip_on_load_global\b',
     'set only by stbi_set_flip_vertically_on_load, which no FRT code calls', None),
    (STB_IMAGE, 'mutable-global', r'\bstbi__vertically_flip_on_load_local\b',
     'set only by stbi_set_flip_vertically_on_load_thread, which no FRT code calls', None),
    (STB_IMAGE, 'mutable-global', r'\bstbi__l2h_gamma\b',
     'the LDR-to-HDR parameters: set only by stbi_ldr_to_hdr_gamma and _scale, which no FRT code calls; compiled out by '
     "STBI_NO_LINEAR in the Texture kernel's TU", None),
    (STB_IMAGE, 'mutable-global', r'\bstbi__h2l_gamma_i\b',
     'the HDR-to-LDR parameters: set only by stbi_hdr_to_ldr_gamma and _scale, which no FRT code calls; compiled out by '
     "STBI_NO_HDR in the Texture kernel's TU", None),
    (STB_IMAGE, 'mutable-global', r'\bstbi__unpremultiply_on_load_global\b',
     'set only by stbi_set_unpremultiply_on_load, which no FRT code calls', None),
    (STB_IMAGE, 'mutable-global', r'\bstbi__de_iphone_flag_global\b',
     'set only by stbi_convert_iphone_png_to_rgb, which no FRT code calls', None),
    (STB_IMAGE, 'mutable-global', r'\bstbi__unpremultiply_on_load_local\b',
     'set only by stbi_set_unpremultiply_on_load_thread, which no FRT code calls', None),
    (STB_IMAGE, 'mutable-global', r'\bstbi__de_iphone_flag_local\b',
     'set only by stbi_convert_iphone_png_to_rgb_thread, which no FRT code calls', None),
    # A constant table the PNG decoder never writes, and the failure message a failed decode writes and reads back on its
    # own thread (stbi_failure_reason): diagnostics, never an output.
    (STB_IMAGE, 'mutable-global', r'\bfirst_row_filter\b',
     'the PNG filter table for the first row: constant, though stb does not declare it const', None),
    (STB_IMAGE, 'mutable-global', r'\bstbi__g_failure_reason\b',
     "the thread's last failure message (stbi_failure_reason), written by a failed decode and read back on its thread: "
     'a diagnostic, never an output', None),
    (STB_IMAGE, 'mutable-global', r'\binvalid_chunk\b',
     "the PNG decoder's message for an unknown critical chunk, which becomes the failure reason: a diagnostic, never an "
     'output', None),
    # The Texture kernel's counter of images decoded (GetImagesDecodedCount, M8 decision 20; host lines and tests read it):
    # one relaxed increment per decode, never read by a decode, as YamlParseCount. Named here ahead of piece K8, which
    # defines it under this name.
    (TEXTURE_KERNEL, 'mutable-global', r'\bImagesDecoded\b',
     'a diagnostic counter of decodes (GetImagesDecodedCount); no decode reads it', None),
    # cgltf's one file access (M9a decision 48), exempted ahead of the Translate:Model.Gltf row whose globs list the header:
    # cgltf_default_file_read, the default file callback of cgltf_parse_file and cgltf_load_buffers, which no FRT code calls -
    # GltfParse.cpp parses JSON from memory (cgltf_parse) and frees it, and Assimp, not cgltf, reads a model's buffers.
    (CGLTF, 'raw-file', r'\bfopen\(path, "\s*"\)',
     "cgltf_default_file_read, the file callback of cgltf_parse_file and cgltf_load_buffers: FRT calls neither (GltfParse "
     'parses from memory, Assimp reads the buffers)', None),
    # The model-imports counter (GetModelImportsCount and NoteModelImport, M9a decision 18; the host lines and tests read it):
    # one process-wide atomic in the cooked formats' file, so that Release links no importer, one relaxed increment per
    # Assimp import (ImportGltfScene), never read by an import or a build, as ImagesDecoded. Named here ahead of piece S0b,
    # which defines it under this name; MeshTypes.cpp is scanned by name (NAMED_SOURCES).
    (MESH_TYPES, 'mutable-global', r'\bModelImports\b',
     'a diagnostic counter of Assimp imports (GetModelImportsCount); no import or build reads it', None),
    # The Model.Gltf importer's file, which the Translate:Model.Gltf row lists (M9a decision 48; S0 request 8, orchestrator
    # decision O2), holds Analyze beside Translate. Analyze's file probes are the registry's reads of the analyzed file, run
    # on the registry's workers when it records the file, never by a build step: Translate reads the source, every buffer
    # and every texture probe through the build context (ReadSource, the recording I/O's ReadInputFile, ResolvePath) and
    # never calls these functions. Each is exempt by its one use, so a probe added to Translate is flagged as any other.
    (GLTF_IMPORTER, 'std-filesystem', r'\bbool\s+FileExists\s*\(\s*const\s+std::filesystem::path\s*&\s*Path\s*\)',
     "Analyze's FileExists, its parameter's type: which form of an image or buffer URI names a file beside the model, for "
     "the record's edges and companions; Translate never calls it (its texture probes are ResolvePath's)", None),
    (GLTF_IMPORTER, 'platform-file', r'\bplatform::Stat\(\s*Path\s*\)',
     "Analyze's FileExists, its one stat: which form of a URI names a file beside the model, for the record's edges; "
     "Translate never calls it (its texture probes are ResolvePath's, its buffer reads the recording I/O's)", None),
    (GLTF_IMPORTER, 'std-filesystem', r'\bconst\s+std::filesystem::path\s+folder\s*=\s*In\.Path\.parent_path\(\)',
     "Analyze's ResolveUri: the analyzed file's folder, where FileExists looks for a URI's file; Translate resolves URIs "
     'against the mount path (ResolveRelativeReference) and never calls it', None),
    # GltfParse's GLB read (the same row lists the file): Analyze's read of a .glb's JSON chunk alone, so that a large GLB's
    # BIN chunk is never read for it. Translate takes the JSON chunk from the source the build context read (ParseGlbHeader
    # over ReadSource's bytes) and never calls ReadGlbJsonChunk.
    (GLTF_PARSE, 'std-filesystem', r'\bReadGlbJsonChunk\s*\(\s*const\s+std::filesystem::path\s*&\s*Path\b',
     "ReadGlbJsonChunk's parameter type: Analyze's read of a .glb's JSON chunk alone; Translate parses the chunk from the "
     'source the build context read and never calls it', None),
    (GLTF_PARSE, 'platform-file', r'\bplatform::CBlockingFileReader\s+reader\b',
     "ReadGlbJsonChunk's reader: Analyze's read of a .glb's headers and JSON chunk alone; Translate never calls it", None),
]

# The whole trees the lint does not read (M9a decision 18): (path prefix, reason). A listed file under one is counted and
# never scanned. Only vendored third-party code a builder calls, too large to exempt use by use as stb_image.h is, whose
# effect on outputs is proven by other means; never FRT code (self_test checks both).
EXEMPT_TREES = [
    ('ThirdParty/assimp/',
     'Assimp, the importer Translate:Model.Gltf runs (M9a decision 18): third-party code, not a builder\'s own; its file reads '
     'go through the one recording I/O system (AssimpRecordingIo: every file it opens is a recorded input), ImportGltfScene '
     'makes one Importer per call and leaves its logger the null one, and its determinism is proven - the model kernel\'s '
     'golden of today\'s bytes, assets build --determinism-check, and ModelKernelTest.'
     'AssimpThresholdCosinesAreEqualWithAndWithoutFma3 for its two threshold cosines'),
]

# FRT's model-pipeline files (M9a decision 18), scanned by name whether or not a builder row lists them (from M9a's stage
# 0 on: S0b declares them, K9 implements them, K9b's rows list them later): the derived mesh data and the cooked mesh and
# model formats (runtime and builders), the model kernel, the intermediate, the Mesh and Model builders, the glTF labels,
# Translate's Assimp import and its recording I/O. Engine-relative globs, '*' within one directory; a glob that matches no
# file yet is no error. Every one must pass every gate: no EXEMPT_TREES entry may cover one.
NAMED_SOURCES = [
    'Core/Source/Assets/Types/MeshDerived.*',
    'Core/Source/Assets/Types/MeshTypes.*',
    'Core/Source/Assets/Pipeline/Builders/ModelKernel.*',
    'Core/Source/Assets/Pipeline/Builders/ModelIntermediate.*',
    'Core/Source/Assets/Pipeline/Builders/MeshBuilder.*',
    'Core/Source/Assets/Pipeline/Builders/ModelBuilder.*',
    'Core/Source/Assets/Pipeline/Importers/GltfLabels.*',
    'Core/Source/Assets/Pipeline/Importers/GltfTranslate.*',
    'Core/Source/Assets/Pipeline/Importers/AssimpRecordingIo.*',
]

EXTENSIONS = ('.h', '.hpp', '.cpp', '.inl', '.c', '.cc', '.cxx')


def exempt_tree(relative):
    """The EXEMPT_TREES prefix the engine-relative path Relative lies under (in any case, either separator), or None."""
    path = relative.replace('\\', '/').lower()
    return next((prefix for prefix, _ in EXEMPT_TREES if path.startswith(prefix.lower())), None)


def named_sources(root):
    """The engine-relative paths ('/'-separated, sorted) of the files under Root that NAMED_SOURCES names, sources only."""
    found = set()
    for pattern in NAMED_SOURCES:
        for path in glob.glob(os.path.join(glob.escape(root), *pattern.split('/'))):
            if os.path.isfile(path) and path.endswith(EXTENSIONS):
                found.add(os.path.relpath(path, root).replace('\\', '/'))
    return sorted(found)


# ---------------------------------------------------------------------------------------------------------
# Text

def blank(text):
    """The text with comments, string and character literals and preprocessor lines replaced by spaces; line
    breaks stay, so line numbers and columns do too. A literal keeps its quotes, an empty shell."""
    out = []
    i = 0
    n = len(text)
    line_start = True
    while i < n:
        c = text[i]
        if line_start and c in ' \t':
            out.append(c)
            i += 1
            continue
        if line_start and c == '#':
            # A preprocessor line, with its continuations.
            j = i
            while j < n:
                end = text.find('\n', j)
                end = n if end < 0 else end
                if end > 0 and text[end - 1] == '\\' and end < n:
                    j = end + 1
                    continue
                j = end
                break
            out.append(re.sub(r'[^\n]', ' ', text[i:j]))
            i = j
            continue
        line_start = False
        if c == '\n':
            line_start = True
            out.append(c)
            i += 1
        elif text.startswith('//', i):
            j = text.find('\n', i)
            j = n if j < 0 else j
            out.append(' ' * (j - i))
            i = j
        elif text.startswith('/*', i):
            j = text.find('*/', i + 2)
            j = n if j < 0 else j + 2
            out.append(re.sub(r'[^\n]', ' ', text[i:j]))
            i = j
        elif c == '"' and i > 0 and text[i - 1] == 'R' and re.match(r'"([^(\s]*)\(', text[i:]):
            delimiter = re.match(r'"([^(\s]*)\(', text[i:]).group(1)
            close = text.find(')' + delimiter + '"', i)
            j = n if close < 0 else close + len(delimiter) + 2
            out.append('"' + re.sub(r'[^\n]', ' ', text[i + 1:j - 1]) + '"')
            i = j
        elif c in '"\'':
            # A digit separator (1'000) starts no character literal.
            if c == '\'' and 0 < i < n - 1 and text[i - 1].isalnum() and text[i + 1].isalnum() and text[i - 1] not in 'uUL8':
                out.append(c)
                i += 1
                continue
            j = i + 1
            while j < n and text[j] != c and text[j] != '\n':
                j += 2 if text[j] == '\\' else 1
            j = min(j, n - 1)
            out.append(c + ' ' * (j - i - 1) + text[j])
            i = j + 1
        else:
            out.append(c)
            i += 1
    return ''.join(out)


def line_of(text, position):
    return text.count('\n', 0, position) + 1


def matching_angle(text, start):
    """The index just past the '>' that closes the '<' at Start, or -1."""
    depth = 0
    for i in range(start, len(text)):
        if text[i] == '<':
            depth += 1
        elif text[i] == '>':
            depth -= 1
            if depth == 0:
                return i + 1
        elif text[i] in ';{}':
            return -1
    return -1


# ---------------------------------------------------------------------------------------------------------
# Gates

UNORDERED_TYPE = re.compile(r'\bstd::unordered_(?:map|set|multimap|multiset)\s*<')


def brace_spans(code):
    """{open index: close index} of every matched brace pair of Code."""
    spans = {}
    stack = []
    for i, c in enumerate(code):
        if c == '{':
            stack.append(i)
        elif c == '}' and stack:
            spans[stack.pop()] = i
    return spans


def visible_range(code, spans, position):
    """Where a name declared at Position can be used: to the end of the innermost function body or block
    around it, or the whole text for a declaration at namespace or class scope (a member is used by every
    member function, which may come anywhere after the class)."""
    innermost = None
    for open_index, close_index in spans.items():
        if open_index < position < close_index and (innermost is None or open_index > innermost):
            innermost = open_index
    if innermost is None:
        return 0, len(code)
    header = ' '.join(code[max(0, innermost - 300):innermost].split())
    header = re.split(r'[;{}]', header)[-1]
    if re.search(r'\b(?:class|struct|union|namespace)\b', header) and not re.search(r'\)\s*(?:const\s*)?$', header):
        return 0, len(code)
    return position, spans[innermost]


def unordered_names(code):
    """(name, first, last) of every name declared in Code with a std::unordered_* type, or an alias of one
    (variables, members, parameters), with the range of Code where it is visible."""
    spans = brace_spans(code)
    declared = []
    aliases = set()
    for match in UNORDERED_TYPE.finditer(code):
        end = matching_angle(code, match.end() - 1)
        if end < 0:
            continue
        alias = re.search(r'\busing\s+(\w+)\s*=\s*$', code[max(0, match.start() - 200):match.start()])
        if alias:
            aliases.add(alias.group(1))
            continue
        name = re.match(r'\s*(?:const\s*)?[&*]*\s*(?:const\s+)?(\w+)\s*[;={(,)\[]', code[end:])
        if name:
            declared.append((name.group(1), match.start()))
    for alias in aliases:
        for name in re.finditer(r'\b' + alias + r'\s*(?:const\s*)?[&*]*\s*(\w+)\s*[;={(,)\[]', code):
            declared.append((name.group(1), name.start()))
    result = []
    for name, position in declared:
        # A parameter: visible in the body that follows its parameter list.
        body = re.match(r'[^;{}]*\)\s*(?:const\s*)?(?:noexcept\s*)?(?:->\s*[\w:<>,\s*&]+)?\{', code[position:])
        if body and position + body.end() - 1 in spans:
            result.append((name, position, spans[position + body.end() - 1]))
        else:
            result.append((name, *visible_range(code, spans, position)))
    return result


def check_unordered_iteration(code, names):
    """(position, text) of every iteration over one of Names (unordered_names) where it is visible: a
    range-for, begin(), std::begin, an algorithm over the whole container."""
    hits = []
    for name, first, last in names:
        name = re.escape(name)
        patterns = [
            r'\bfor\s*\([^;()]*(?:\([^()]*\)[^;()]*)*:\s*(?:\*?\s*\w+\s*(?:\.|->)\s*)*' + name + r'\s*\)',
            r'\b' + name + r'\s*(?:\.|->)\s*c?r?begin\s*\(',
            r'\bstd::(?:ranges::)?(?:c?r?begin|for_each|copy|transform|accumulate|any_of|all_of|none_of|find_if|count_if)'
            r'\s*\(\s*' + name + r'\b',
        ]
        for pattern in patterns:
            for match in re.finditer(pattern, code):
                if first <= match.start() <= last:
                    hits.append((match.start(), match.group(0)))
    return sorted(set(hits))


DECLARATION_SKIP = re.compile(r'^(?:using|typedef|namespace|static_assert|friend|template|class|struct|union|enum|concept'
                              r'|return|case|default|goto|break|continue|delete|throw|co_return|co_yield|public|private'
                              r'|protected|if|else|for|while|do|switch|try|catch)\b')


def declared_variable(statement):
    """Whether Statement (one declaration statement, without its ';') declares a mutable variable: the
    declared name's type is neither const nor constexpr. Functions (a '(' before any '='), type and alias
    declarations, and anything that is no declaration are not variables."""
    text = re.sub(r'\[\[.*?\]\]', ' ', statement).strip()
    text = re.sub(r'^(?:__declspec\s*\([^)]*\)\s*|FRT_\w+_API\s+)+', '', text)
    if not text or DECLARATION_SKIP.match(text):
        return False
    # Array bounds may call functions (Values[std::size(Table)]): they make no function declaration.
    head = re.sub(r'\[[^\]]*\]', '[]', re.split(r'=|\{', text, maxsplit=1)[0])
    if '(' in head or '::~' in head or 'operator' in head:
        return False
    if not re.match(r'^(?:(?:static|thread_local|inline|extern|constinit|mutable|volatile|const|constexpr)\s+)*'
                    r'[\w:<>,\s*&\[\]]+$', head):
        return False
    words = re.findall(r'\w+|\*|&', head)
    if len(words) < 2 or not re.match(r'^[A-Za-z_]\w*$', words[-1]):
        return False   # "x;" or an expression statement
    if 'constexpr' in words or 'consteval' in words:
        return False
    # The declarator's own constness: after the last '*' when it is a pointer ("const char* P" is mutable).
    last_star = max((i for i, word in enumerate(words) if word == '*'), default=-1)
    return 'const' not in words[last_star + 1:]


def check_mutable_globals(code):
    """(position, text) of every mutable variable at namespace scope, and of every static or thread_local
    mutable variable anywhere (class members and function-local statics are globals too)."""
    hits = []
    stack = ['namespace']     # the kind of each open brace: namespace, class, block, init
    statement_start = 0
    paren_depth = 0
    i = 0
    n = len(code)

    def statement_text(end):
        return code[statement_start:end]

    while i < n:
        c = code[i]
        if c == '(':
            paren_depth += 1
        elif c == ')':
            paren_depth = max(0, paren_depth - 1)
        elif c == '{' and paren_depth == 0:
            header = statement_text(i)
            flat = ' '.join(header.split())
            if stack[-1] == 'init':
                stack.append('init')
            elif re.search(r'\bnamespace\b[\w\s:]*$', flat) or re.search(r'\bextern\s*"\s*"\s*$', flat):
                stack.append('namespace')
                statement_start = i + 1
            elif re.search(r'\b(?:class|struct|union|enum)\b', flat) and '=' not in flat and not re.search(r'\)\s*(?:const\s*)?$', flat):
                stack.append('class')
                statement_start = i + 1
            elif stack[-1] in ('namespace', 'class') and ('=' in flat or re.search(r'[\w\]>]\s*$', flat)) and \
                    not re.search(r'\)\s*(?:const|noexcept|override|final|\s)*(?:->\s*[\w:<>]+\s*)?$', flat):
                stack.append('init')   # a braced initializer: the declaration goes on after it
            else:
                stack.append('block')
                statement_start = i + 1
        elif c == '}' and paren_depth == 0:
            kind = stack.pop() if len(stack) > 1 else 'namespace'
            if kind != 'init':
                statement_start = i + 1
        elif c == ';' and paren_depth == 0 and stack[-1] != 'init':
            statement = statement_text(i)
            flat = ' '.join(statement.split())
            scope = stack[-1]
            is_static = re.match(r'^(?:\[\[.*?\]\]\s*)*(?:inline\s+)?(?:static|thread_local)\b', flat)
            if (scope == 'namespace' or (scope in ('class', 'block') and is_static)) and declared_variable(flat):
                offset = len(statement) - len(statement.lstrip())
                hits.append((statement_start + offset, flat))
            statement_start = i + 1
        i += 1
    return hits


def opening_lines(lines):
    """For each of the blanked Lines, the line that opened the innermost parenthesis it starts in; '' outside of any. A
    brace in the first column starts afresh, whatever an #if left open."""
    openers = []
    stack = []
    for line in lines:
        if line[:1] in ('{', '}'):
            stack = []
        openers.append(stack[-1] if stack else '')
        for c in line:
            if c == '(':
                stack.append(line.strip())
            elif c == ')' and stack:
                stack.pop()
    return openers


def check_text(text):
    """{gate: [(line, text)]} of one file's text, before exemptions. A line that goes on inside a parenthesis is given
    behind the line that opened it: an exemption names a function with its argument, and a long call or declaration is
    laid out over two lines."""
    code = blank(text)
    lines = code.split('\n')
    openers = opening_lines(lines)
    hits = {name: [] for name in GATE_NAMES}
    for name, pattern, _ in LINE_GATES:
        for number, line in enumerate(lines, 1):
            if re.search(pattern, line):
                hits[name].append((number, f'{openers[number - 1]} {line.strip()}'.strip()))
    for position, snippet in check_unordered_iteration(code, unordered_names(code)):
        hits[UNORDERED_GATE[0]].append((line_of(code, position), ' '.join(snippet.split())))
    for position, snippet in check_mutable_globals(code):
        hits[GLOBAL_GATE[0]].append((line_of(code, position), snippet))
    return hits


LINE_GATE_PATTERNS = {name: pattern for name, pattern, _ in LINE_GATES}


def is_allowed(relative, gate, line, listed, allowed=None):
    """Whether the hit of Gate on Line (of the file Relative; Listed: every listed path) is exempt."""
    patterns = []
    for fragment, allowed_gate, pattern, _, unlisted in ALLOWED if allowed is None else allowed:
        lapsed = unlisted is not None and any(unlisted in other for other in listed)
        if fragment in relative and gate == allowed_gate and not lapsed:
            patterns.append(pattern)
    if not patterns:
        return False
    if gate not in LINE_GATE_PATTERNS:
        return any(re.search(pattern, line) for pattern in patterns)
    rest = line
    for pattern in patterns:
        rest = re.sub(pattern, ' ', rest)
    return not re.search(LINE_GATE_PATTERNS[gate], rest)


def check_allowed(allowed):
    """Problems with an exemption list, as text lines: an unknown gate, a pattern that is empty or does not
    compile, or no reason."""
    problems = []
    for entry in allowed:
        if len(entry) != 5:
            problems.append(f'not (fragment, gate, pattern, reason, while_unlisted): {entry!r}')
            continue
        fragment, gate, pattern, reason, _ = entry
        if gate not in GATE_NAMES:
            problems.append(f'unknown gate {gate!r} for {fragment}')
        if not pattern:
            problems.append(f'{fragment} {gate}: no pattern (an exemption names one use, never a whole file)')
        else:
            try:
                re.compile(pattern)
            except re.error as error:
                problems.append(f'{fragment} {gate}: {pattern!r} does not compile: {error}')
        if not reason:
            problems.append(f'{fragment} {gate}: no reason')
    return problems


# ---------------------------------------------------------------------------------------------------------
# Self-test: what each computed gate must flag (first) and must leave alone (second)

SELF_TEST = [
    ('platform-file', 'auto Text = platform::ReadFileText(Path);', 'auto Text = Context.ReadFile(Name); // platform::ReadFileText'),
    ('platform-file', 'if (platform::Stat(Probe)) {}', 'const platform::SFileStat Stat = Recorded.Stat;'),
    ('platform-file', 'platform::EnumerateDirectory(Dir, OnEntry);', 'platform::EStableRead Read = Result;'),
    ('platform-file', 'platform::WriteFileAtomic(Path, Bytes);', 'platform::OutputDebugText(Log);'),
    ('platform-file', 'platform::CAppendFile Log;', 'CAppendFileLike Log;'),
    ('platform-file', 'platform::CBlockingFileReader reader;', 'platform::CBlockingFileReaderStats Stats;'),
    ('platform-file', 'platform::CExclusiveFileLock Lock(Path);', 'const SBlockingRead& Read = Recorded;'),
    ('platform-file', 'platform::RemoveFile(Path);', 'RemoveFileFrom(List);'),
    ('platform-file', 'auto Id = platform::GetFileIdentity(Path);', 'platform::SFileIdentity Id;'),
    ('platform-file', 'auto Dll = platform::GetLoadedModulePath("x.dll");', 'auto Dll = Context.ModulePath;'),
    ('raw-file', 'std::ifstream In(Path);', 'std::stringstream Text;'),
    ('raw-file', 'FILE* F = _wfopen(Name, L"rb");', 'const char* Doc = "fopen";'),
    ('raw-file', 'HANDLE H = CreateFileW(Name, 0, 0, nullptr, 0, 0, nullptr);', 'CreateFileLike(Name);'),
    ('std-filesystem', 'std::filesystem::path P;', 'const char* Doc = "std::filesystem";'),
    ('config', 'const CConfig& C = GetConfig();', 'CConfigLike X;'),
    ('paths', 'auto Dir = paths::GetEngineDir();', 'auto Dir = mypaths::Get();'),
    ('memory-pool', 'CMemoryPool& Pool = CMemoryPool::Get();', 'CMemoryPoolStats Stats;'),
    ('tarray', 'TArray<int> Values;', 'TArrayView<int> Values;'),
    ('trefshared', 'TRefShared<SThing> Thing;', 'TRefSharedLike Thing;'),
    ('crt-transcendental', 'const float Y = std::pow(X, 1.0f / 2.4f);', 'const float Y = Table[X]; // std::pow(X, 1.0f / 2.4f)'),
    ('crt-transcendental', 'double L = log2(V) + ::expf(A);', 'log::Info(log::Assets, "pow(2)"); Dialog(); auto P = power(X);'),
    ('crt-transcendental', 'float S = sinf (A) * cos(B) + tan(C);', 'float S = Math.sin(A) + Curve->cos(B) + math::pow(A, B);'),
    ('crt-transcendental', 'if (X>pow(Y, 2.0f)) {}', 'float P = Traits<float>::pow(A, B) + ns::std::pow(A, B);'),
    ('crt-transcendental', 'int S = A>>exp(B);', 'auto Fn = &exp; auto P = Curve -> sin;'),
    ('crt-transcendental', 'float R = B ? 1.0f :sin(A);', 'float R = B ? Lerp::sin(A) : C;'),
    ('crt-transcendental', 'float P = ::std::pow(A, B);', 'float P = T::std_pow(A, B);'),
    ('crt-transcendental', 'float P = (std::pow)(A, B);', 'float P = (Power)(A, B) + (pow) + Call(sin);'),
    ('unordered-iteration',
     'std::unordered_map<FString, int> Counts;\nvoid F () { for (const auto& [k, v] : Counts) {} }',
     'std::unordered_map<FString, int> Counts;\nvoid F () { auto It = Counts.find(K); std::vector<int> V; for (int x : V) {} }'),
    ('unordered-iteration',
     'struct S { std::unordered_set<uint64, SHash> Seen; };\nvoid G (S& s) { auto it = s.Seen.begin(); }',
     'struct S { std::unordered_set<uint64, SHash> Seen; };\nvoid G (S& s) { bool b = s.Seen.contains(1); }'),
    ('unordered-iteration',
     'using TMap = std::unordered_map<int, std::vector<int>>;\nTMap Index;\nvoid H () { for (auto& e : Index) {} }',
     'using TMap = std::unordered_map<int, std::vector<int>>;\nTMap Index;\nvoid H () { Index[1].push_back(2); }'),
    ('mutable-global', 'namespace frt\n{\nint Counter = 0;\n}', 'namespace frt\n{\nconstexpr int Counter = 0;\n}'),
    ('mutable-global', 'namespace\n{\nstd::vector<int> Cache;\n}', 'namespace\n{\nconst std::vector<int> Table = { 1, 2 };\n}'),
    ('mutable-global', 'const char* Name = "x";', 'const char* const Name = "x";'),
    ('mutable-global', 'int F ()\n{\n\tstatic int Calls = 0;\n\treturn ++Calls;\n}',
     'int F ()\n{\n\tstatic constexpr int Limit = 3;\n\tint local = 0;\n\treturn local + Limit;\n}'),
    ('mutable-global', 'struct S\n{\n\tstatic int Count;\n};', 'struct S\n{\n\tstatic bool Parse (int X);\n\tint Count = 0;\n};'),
    ('mutable-global', 'extern int Shared;',
     'struct SField { FString Name; };\nnamespace a::b\n{\nvoid F (int X);\nclass C;\nusing T = int;\n'
     'template <typename X> struct Y { X Value; };\nenum class E : uint8 { A, B };\nconstexpr FStringLiteral K = "k";\n'
     'bool G (FStringView A, FStringView B) noexcept\n{\n\treturn A < B;\n}\n'
     'CKeyWriter::CKeyWriter ()\n{\n\tStack.emplace_back();\n}\n'
     'static constexpr std::array<int, 2> Pair = { 1, 2 };\nvoid H () { for (int i = 0; i < 3; ++i) {} }\n}'),
]


# What a hit is given with (opening_lines): (text, the hit's line, its text). All of the gate std-filesystem.
SELF_TEST_WRAPPED = [
    ('bool F (std::filesystem::path P);', 1, 'bool F (std::filesystem::path P);'),
    ('bool F (\n\tint N,\n\tstd::filesystem::path P);', 3, 'bool F ( std::filesystem::path P);'),
    ('Run(Name, [&]\n\t{\n\t\tif (A &&\n\t\t\tstd::filesystem::exists(P)) {}\n\t});', 4,
     'if (A && std::filesystem::exists(P)) {}'),
    ('Run("(", ")(");\nstd::filesystem::path P;', 2, 'std::filesystem::path P;'),
    ('#if A\nvoid F (int N,\n#endif\n{\n\tstd::filesystem::path P;\n}', 5, 'std::filesystem::path P;'),
]


# The exemption rules (is_allowed), against an exemption list of their own: (file, gate, line, other listed
# files, whether exempt).
SELF_TEST_ALLOWED = [
    ('Bridge.', 'std-filesystem', r'\bstd::filesystem::path\b', 'the type', None),
    ('Bridge.', 'std-filesystem', r'\bstd::filesystem::exists\(\s*probe\s*\)', 'a probe', 'Cache.'),
    ('Bridge.', 'mutable-global', r'\bCalls\b', 'a counter', None),
]
SELF_TEST_EXEMPTIONS = [
    ('Src/Bridge.cpp', 'std-filesystem', 'void F (const std::filesystem::path& P);', [], True),
    ('Src/Bridge.cpp', 'std-filesystem', 'std::filesystem::path P = std::filesystem::current_path();', [], False),
    ('Src/Bridge.cpp', 'std-filesystem', 'if (std::filesystem::exists(probe))', [], True),
    ('Src/Bridge.cpp', 'std-filesystem', 'if (std::filesystem::exists(probe))', ['Src/Cache.cpp'], False),
    ('Src/Bridge.cpp', 'std-filesystem', 'if (std::filesystem::exists(other))', [], False),
    ('Src/Bridge.cpp', 'platform-file', 'std::filesystem::path P = platform::ReadFileText(Q);', [], False),
    ('Src/Other.cpp', 'std-filesystem', 'std::filesystem::path P;', [], False),
    ('Src/Bridge.cpp', 'mutable-global', 'static int Calls = 0', [], True),
    ('Src/Bridge.cpp', 'mutable-global', 'static int Runs = 0', [], False),
]


# The tree exemption (exempt_tree): (engine-relative path, whether it lies under an exempt tree).
SELF_TEST_TREES = [
    ('ThirdParty/assimp/code/AssetLib/glTF2/glTF2Importer.cpp', True),
    ('ThirdParty/assimp/include/assimp/Importer.hpp', True),
    ('ThirdParty\\assimp\\code\\Common\\DefaultIOSystem.cpp', True),
    ('ThirdParty/assimp-tools/x.cpp', False),
    ('ThirdParty/cgltf/cgltf.h', False),
    ('ThirdParty/Stb/stb_image.h', False),
    ('Core/Source/Assets/Pipeline/Importers/AssimpRecordingIo.cpp', False),
    ('Core/Source/ThirdParty/assimp/x.cpp', False),
]


def check_trees(trees):
    """Problems with an exempt-tree list, as text lines: a tree outside ThirdParty/, one without its reason, one that
    would cover a file NAMED_SOURCES names (those pass every gate)."""
    problems = []
    for prefix, reason in trees:
        if not prefix.startswith('ThirdParty/') or not prefix.endswith('/') or prefix.count('/') < 2:
            problems.append(f'{prefix!r}: an exempt tree is a vendored directory under ThirdParty/, ending in /')
        if not reason:
            problems.append(f'{prefix}: no reason')
        for pattern in NAMED_SOURCES:
            if pattern.lower().startswith(prefix.lower()):
                problems.append(f'{prefix} covers {pattern}, which must pass every gate')
    return problems


def self_test():
    """Failures of the gates against SELF_TEST, of the exemption rules and of ALLOWED itself, as text
    lines; empty when every case behaves."""
    failures = []
    for relative, expected in SELF_TEST_TREES:
        if (exempt_tree(relative) is not None) != expected:
            failures.append(f'exempt tree: {relative} should be {"exempt" if expected else "scanned"}')
    failures += [f'EXEMPT_TREES: {problem}' for problem in check_trees(EXEMPT_TREES)]
    for gate, flagged, clean in SELF_TEST:
        if not check_text(flagged)[gate]:
            failures.append(f'{gate} misses: {flagged!r}')
        found = check_text(clean)[gate]
        if found:
            failures.append(f'{gate} wrongly flags {found} in: {clean!r}')
    for text, number, expected in SELF_TEST_WRAPPED:
        found = check_text(text)['std-filesystem']
        if found != [(number, expected)]:
            failures.append(f'a hit is given as {found}, not as {(number, expected)}, in: {text!r}')
    for relative, gate, line, listed, expected in SELF_TEST_EXEMPTIONS:
        if is_allowed(relative, gate, line, [relative] + listed, SELF_TEST_ALLOWED) != expected:
            failures.append(f'exemption: {gate} on {line!r} in {relative} (listed with {listed}) should be '
                            f'{"exempt" if expected else "flagged"}')
    failures += [f'ALLOWED: {problem}' for problem in check_allowed(SELF_TEST_ALLOWED + ALLOWED)]
    return failures


# ---------------------------------------------------------------------------------------------------------

def main():
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')
    list_file = DEFAULT_LIST
    for argument in sys.argv[1:]:
        if argument.startswith('--list='):
            list_file = os.path.abspath(argument[len('--list='):])
        else:
            print(f'unknown argument {argument!r}: python -I Tools/Lint/CheckPipeline.py [--list=<file>]')
            return 2

    failures = self_test()
    if failures:
        print('the lint itself is broken (SELF_TEST):')
        for failure in failures:
            print(f'  {failure}')
        return 1

    if not os.path.isfile(list_file):
        print(f'no {list_file}: build the engine, or run FRT.bat builder-hashes, first')
        return 1
    with open(list_file, 'r', encoding='utf-8') as f:
        files = [line.strip() for line in f if line.strip() and not line.startswith('#')]
    return lint(files, ROOT)


def lint(listed, root, say=print):
    """Checks the files Listed (engine-relative, the builder-hashes list) and NAMED_SOURCES' under Root: says every hit,
    each missing listed file and the counts; returns the exit code (1 for a hit or a missing file)."""
    named = [relative for relative in named_sources(root) if relative not in listed]
    files = list(listed) + named
    hits = {name: 0 for name in GATE_NAMES}
    exempt = 0
    trees = {}
    missing = []
    for relative in files:
        path = os.path.join(root, relative)
        if not os.path.isfile(path):
            missing.append(relative)
            continue
        tree = exempt_tree(relative)
        if tree is not None:
            trees[tree] = trees.get(tree, 0) + 1
            continue
        if not relative.endswith(EXTENSIONS):
            continue
        with open(path, 'r', encoding='utf-8', errors='replace') as source:
            found = check_text(source.read())
        for gate in GATE_NAMES:
            for number, line in found[gate]:
                if is_allowed(relative, gate, line, files):
                    exempt += 1
                    continue
                hits[gate] += 1
                say(f'{gate:20} {relative}:{number}: {line[:240]}')
    for relative in missing:
        say(f'{"missing":20} {relative}: listed, but not there (a stale list: build the engine, or run FRT.bat builder-hashes)')
    for gate in GATE_NAMES:
        say(f'gate {gate:20} {hits[gate]} hit(s)')
    total = sum(hits.values())
    scanned = len(files) - sum(trees.values())
    say(f'total {total} hit(s) in {scanned} pipeline file(s) ({len(named)} by name only), {exempt} allowed'
        + ''.join(f', {count} file(s) of {tree} not read (exempt tree)' for tree, count in sorted(trees.items())))
    return 1 if total or missing else 0


if __name__ == '__main__':
    sys.exit(main())
