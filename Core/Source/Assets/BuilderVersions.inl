// The engine's builders and their versions (design §7.3): one row per builder, read by C++ (an X-macro:
// Assets/BuilderGuard.cpp) and by Premake's Lua (FRT.bat builder-hashes and check-builders,
// Premake/tools.lua), so there is one table and no copy of it to drift.
//
//   FRT_BUILDER(Name, "VersionGuid", "CommittedSourceHash", "glob;glob")
//
//   Name                 the builder's name as keys write it ("Builder" field), a string literal
//   VersionGuid          32 hex digits: the builder's version (FRT.bat assets newguid). A new GUID
//                        invalidates every output the builder ever made, on every machine; never an
//                        integer, which two branches would bump to the same value
//   CommittedSourceHash  16 hex digits: the hash of the builder's sources when VersionGuid was set,
//                        written by FRT.bat check-builders --update, never by hand. A GUID is paired
//                        with one hash, ever: a later change needs another new GUID
//   globs                the builder's sources, engine-relative, ';'-separated: everything whose
//                        change can change its output. The key infrastructure - the key encoder
//                        (KeyWriter.*, ByteStream.h) and BuilderGuard.h - is a source of every builder
//                        without being listed: FRT.bat adds it to each row (Premake/tools.lua,
//                        keyInfrastructureGlobs), so no row can forget it
//
// Every argument is a string literal; adjacent literals are joined, as in C++, so a long glob list
// splits over lines. Nothing else goes inside a row (no macros, no comments).
//
// The rule (BUILD003): whoever changes a builder's sources gives it a new VersionGuid and then runs
// FRT.bat check-builders --update. Until then the build notices on its own: every build hashes the
// globs' files into Intermediate/Generated/BuilderSourceHashes.gen.h, and a development build whose
// hash differs from the committed one keys that builder's outputs with a local-only discriminator
// (Assets/BuilderGuard.h), so an edited builder never serves or publishes stale values. FRT.bat verify
// fails until the GUID is bumped.
//
// No include guard: an X-macro table, included once per use with FRT_BUILDER defined.

FRT_BUILDER(
	"Shader.Dxil",
	"cf182bb7ba66491b9903f6e9bcaf6446",
	"cf33465ef6da86f5",
	"Core/Source/Graphics/Render/RHI/ShaderCompiler.*;"
	"Core/Source/Graphics/Render/RHI/ShaderCache.*;"
	"Core/Source/Platform/TextDecoding.cpp")

// frt.Raw (fonts, a rule file's Raw list): the file's bytes as Data, its size in the §11.3 Header (M6 piece C6), written
// through the one container codec: its writer, its little-endian encoding and its type ids.
FRT_BUILDER(
	"Raw",
	"f1d9af506da144cab2887f13285458f7",
	"19cf8988e09ffdba",
	"Core/Source/Assets/Pipeline/Builders/RawBuilder.*;"
	"Core/Source/Assets/Types/CookedLayout.*;"
	"Core/Source/Assets/Types/CookedContainer.*")

// frt.DataAsset documents (M6 piece H6): the cooked payload in descriptor order, inline in its §11.3 Header. The sources
// are everything a document's bytes pass through on their way to the payload: the builder and the cooked container
// (CookedContainer's data chunk and import table over CookedLayout's writer), the YAML parser and the text decoding, the
// upgraders and the tree edit, the tree <-> cooked walkers with their per-kind encoders, scalar conversions, reference
// reader and custom value types, the defaults tree (the C++ defaults layer) and the asset ids.
FRT_BUILDER(
	"DataAsset",
	"490715d8e82c4261b7c2eef588b197a9",
	"950744e31eab154d",
	"Core/Source/Assets/Pipeline/Builders/DataAssetBuilder.*;"
	"Core/Source/Assets/Types/CookedLayout.*;"
	"Core/Source/Assets/Types/CookedContainer.*;"
	"Core/Source/Reflect/TreeWalkers.cpp;"
	"Core/Source/Reflect/CookedWriter.*;"
	"Core/Source/Reflect/CustomOps.h;"
	"Core/Source/Reflect/KindConversion.cpp;"
	"Core/Source/Reflect/DataTree.cpp;"
	"Core/Source/Reflect/DataTreeEdit.cpp;"
	"Core/Source/Reflect/DataTreeYaml.cpp;"
	"Core/Source/Reflect/DataTreeArchive.cpp;"
	"Core/Source/Reflect/DataNodeRef.cpp;"
	"Core/Source/Reflect/DefaultsTree.cpp;"
	"Core/Source/Reflect/Upgrade.cpp;"
	"Core/Source/Assets/AssetId.cpp;"
	"Core/Source/Platform/TextDecoding.cpp")

// frt.DataTable tables (M6 piece H6): the table payload of §11.3 and §8.13, from a `.frt` document or from the tree a CSV's
// Translate step wrote (the Translate:DataTable.Csv row). The DataAsset builder's sources (it shares the reading and cooking)
// and the table builder; the tree's binary form is DataTree.cpp's. The file's row renames come through the build service.
FRT_BUILDER(
	"DataTable",
	"017701949b1d4f25a6f6eb3f4b1d47fa",
	"012cdb7b6c372da8",
	"Core/Source/Assets/Pipeline/Builders/DataTableBuilder.*;"
	"Core/Source/Assets/Pipeline/Builders/DataAssetBuilder.*;"
	"Core/Source/Assets/Types/CookedLayout.*;"
	"Core/Source/Assets/Types/CookedContainer.*;"
	"Core/Source/Reflect/TreeWalkers.cpp;"
	"Core/Source/Reflect/CookedWriter.*;"
	"Core/Source/Reflect/CustomOps.h;"
	"Core/Source/Reflect/KindConversion.cpp;"
	"Core/Source/Reflect/DataTree.cpp;"
	"Core/Source/Reflect/DataTreeEdit.cpp;"
	"Core/Source/Reflect/DataTreeYaml.cpp;"
	"Core/Source/Reflect/DataTreeArchive.cpp;"
	"Core/Source/Reflect/DataNodeRef.cpp;"
	"Core/Source/Reflect/DefaultsTree.cpp;"
	"Core/Source/Reflect/Upgrade.cpp;"
	"Core/Source/Assets/AssetId.cpp;"
	"Core/Source/Platform/TextDecoding.cpp")

// The DataTable.Csv importer's Translate step: a CSV read by the one codec with the record's settings, its columns mapped to the
// row type's fields, into a table document's tree in its binary form (DDC bucket Intermediate; the build service keys it by
// this row, ImporterTable's TranslateBuilder column), which the DataTable builder cooks. The sources are the importer
// (Translate and the column mapping; Analyze shares the file), the CSV codec, the decoding of a UTF-16 file, and the tree
// with its binary form.
FRT_BUILDER(
	"Translate:DataTable.Csv",
	"aae77916faa44795a31cc995e3004bb9",
	"33087ee565cc26a9",
	"Core/Source/Assets/Pipeline/Importers/CsvTableImporter.*;"
	"Core/Source/Reflect/Csv.cpp;"
	"Core/Source/Reflect/DataTree.cpp;"
	"Core/Source/Platform/TextDecoding.cpp")

// frt.Material documents (M7 pieces B7 and C7d): the present mask and SMaterialData's cooked stream, inline in its
// §11.3 Header, a `base:` read back and layered under the document. The sources are the builder, the material's
// reflected data (its descriptors and the mask), the cooked-to-tree reader a base is read with, the colour type (the
// colour fields' layout and C++ defaults) and the canonical number writer (the number text of the tree walkers and the
// reference writer), the DataAsset builder's shared helpers, and the DataAsset row's sources (the document's way to the
// stream). frt.Material's own schema and defaults (EAlphaMode's names in Material.h among them) enter each step's key
// as its recorded Schema input. The legacy conversion and its v1 line reader left the list with the builder's legacy
// input (piece C7d, M7 decision 15): Material.Legacy names no build, so no `.frtmat.yml` is ever built. A model's
// `material:` sub-assets are built from the model's intermediate (M9a piece B9, decisions 17 and 48): its codec joins the
// list (the cooked mesh formats, MeshTypes.*, do not: an edit of a runtime reader moves the Mesh and Model rows only). The
// reading of a base is MaterialBase's, a pure function that the inspector shares. The ids of the model's own sub-assets come
// from the build service by their current labels, each a key input.
FRT_BUILDER(
	"Material",
	"e130069249c949bb929c91290b85bab8",
	"b8c4d816f2b1d3ca",
	"Core/Source/Assets/Pipeline/Builders/MaterialBuilder.*;"
	"Core/Source/Assets/Pipeline/Builders/MaterialBase.*;"
	"Core/Source/Assets/Pipeline/Builders/ModelIntermediate.*;"
	"Core/Source/Graphics/Render/MaterialData.*;"
	"Core/Source/Reflect/CookedTreeReader.cpp;"
	"Core/Source/Graphics/SColor.*;"
	"Core/Source/Reflect/CanonicalEmitter.*;"
	"Core/Source/Assets/Pipeline/Builders/DataAssetBuilder.*;"
	"Core/Source/Assets/Types/CookedLayout.*;"
	"Core/Source/Assets/Types/CookedContainer.*;"
	"Core/Source/Reflect/TreeWalkers.cpp;"
	"Core/Source/Reflect/CookedWriter.*;"
	"Core/Source/Reflect/CustomOps.h;"
	"Core/Source/Reflect/KindConversion.cpp;"
	"Core/Source/Reflect/DataTree.cpp;"
	"Core/Source/Reflect/DataTreeEdit.cpp;"
	"Core/Source/Reflect/DataTreeYaml.cpp;"
	"Core/Source/Reflect/DataTreeArchive.cpp;"
	"Core/Source/Reflect/DataNodeRef.cpp;"
	"Core/Source/Reflect/DefaultsTree.cpp;"
	"Core/Source/Reflect/Upgrade.cpp;"
	"Core/Source/Assets/AssetId.cpp;"
	"Core/Source/Platform/TextDecoding.cpp")

// frt.Texture images (M8 pieces K8a and K8b, decisions 20, 22, 23, 26): the cooked texture header, then its mips in the D3D12
// copy layout, one chunk a mip, a band of one or the tail. The sources are the builder, the texture kernel (the decoder's
// TU and the mip filter, the sRGB tables), the texture formats (the chunk plan, the footprints, the header's codec and the
// variant labels, which decide a variant's space), the cooked container's writer and the decoder itself (stb_image, the
// output-affecting third-party code, §7.3 "Versions are composite"). M9c (piece X, decisions 9-11, 46, 56): the PSD composite
// reader (PsdKernel; stb's PSD path compiled out), the translated image a record with a Translate step builds from
// (TranslatedImage.h: a Krita record's merged image, a model's embedded images in their first use's space), and the cooked
// container's little-endian codec and type ids, which the texture header is written through (M8's carried rule). M9c's
// cross-piece fix XF2 (texture-1): the asset ids, whose MakeSubId finds the step's label in a mount path where the file and
// the label may both hold '#' (`image:#0`, `image:Albedo#2`); and a renamed image's label from the first "#image:" (the
// XF2 review: `image:Panel#image:Detail`).
FRT_BUILDER(
	"Texture",
	"97c55672ccb7450b812573632a121d46",
	"52cd8fc4e0b2164a",
	"Core/Source/Assets/Pipeline/Builders/TextureBuilder.*;"
	"Core/Source/Assets/Pipeline/Builders/TextureKernel.*;"
	"Core/Source/Assets/Pipeline/Builders/PsdKernel.*;"
	"Core/Source/Assets/Pipeline/Builders/TranslatedImage.h;"
	"Core/Source/Assets/Types/TextureTypes.*;"
	"Core/Source/Assets/Types/CookedLayout.*;"
	"Core/Source/Assets/Types/CookedContainer.*;"
	"Core/Source/Assets/AssetId.cpp;"
	"ThirdParty/Stb/stb_image.h")

// The Texture.Krita importer's Translate step (M9c piece X, decisions 5-8): a `.kra` or `.ora` archive's root mergedimage.png,
// extracted byte for byte (its CRC-32 checked) into the record's translated image `Image`, which its Texture steps decode
// with the record's settings (DDC bucket Intermediate; the build service keys it by this row, ImporterTable's TranslateBuilder
// column). The sources are the step (KritaTranslate.*: the importer's Analyze and its reads are KritaImporter.cpp's, in no
// row), the zip reader, the CRC, the translated image's format and the inflate (stb_image's zlib, the output-affecting
// third-party code, §7.3 "Versions are composite"). M9c's cross-piece fix XF2 (formats-1): the zip reader's refusals from the
// directory alone are one check (CheckZipEntryExtractable), which Analyze's bounded prefix and whole-entry read share (no
// extracted byte changes).
FRT_BUILDER(
	"Translate:Texture.Krita",
	"eb67699b72c5458c837ae0aa31f194df",
	"815ebe46eebeff4f",
	"Core/Source/Assets/Pipeline/Importers/KritaTranslate.*;"
	"Core/Source/Assets/Pipeline/ZipRead.*;"
	"Core/Source/Hash/Crc32.*;"
	"Core/Source/Assets/Pipeline/Builders/TranslatedImage.h;"
	"ThirdParty/Stb/stb_image.h")

// The Model.Gltf importer's Translate step (M9a piece K9b, decisions 10-15, 18, 48): Assimp once per source change through
// the one import function and the one recording I/O system, then the model kernel, into the intermediate the Mesh, Model and
// Material builders read (DDC bucket Intermediate; the build service keys it by this row, ImporterTable's TranslateBuilder
// column). The sources are the importer (Translate and its helpers, its own copy of the relative-path rule among them;
// Analyze shares the file), the import and its I/O, the label and material-order functions, the JSON parse, the kernel, the
// intermediate's codec, the URI decoding, and the output-affecting third-party code - cgltf and the whole vendored Assimp
// tree, its contrib headers included (rapidjson parses every number Assimp reads from the JSON), so an unannounced edit of
// either moves this GUID (§7.3 "Versions are composite", as the Texture row lists stb_image.h). Since M9c (piece G, decisions
// 26, 45-47) the translation is TranslateGltf, shared with Model.Blender's Translate, and it also writes each embedded image a
// built material uses as a value `Image:<label>` in TranslatedImage.h's format, the intermediate being FRMI v2.
FRT_BUILDER(
	"Translate:Model.Gltf",
	"ef97fd04cd9b45dc9753c96e6bfb8c66",
	"bde680d4656ad2b4",
	"Core/Source/Assets/Pipeline/Importers/GltfImporter.*;"
	"Core/Source/Assets/Pipeline/Importers/GltfTranslate.*;"
	"Core/Source/Assets/Pipeline/Importers/AssimpRecordingIo.*;"
	"Core/Source/Assets/Pipeline/Importers/GltfLabels.*;"
	"Core/Source/Assets/Pipeline/GltfParse.*;"
	"Core/Source/Assets/Pipeline/Builders/ModelKernel.*;"
	"Core/Source/Assets/Pipeline/Builders/ModelIntermediate.*;"
	"Core/Source/Assets/Pipeline/Builders/TranslatedImage.h;"
	"Core/Source/Text/Uri.*;"
	"ThirdParty/cgltf/**;"
	"ThirdParty/assimp/VERSION.txt;"
	"ThirdParty/assimp/code/**;"
	"ThirdParty/assimp/contrib/**;"
	"ThirdParty/assimp/include/**")

// The Model.Blender importer's Translate step (M9c piece M, decisions 25-27, 56): Blender's export through IBuildContext::RunTool
// (the Tool record of the step's key stands for Blender, its export script and the bridge, decision 23), then the same glTF
// translation as Translate:Model.Gltf over the export in memory, into the same values - the intermediate (FRMI v2) and the
// embedded images' `Image:<label>` - and the label table `Labels`, which the build service copies into the label index. The
// sources are the step itself (BlenderTranslate.*: the request's settings, the export's file source and slot resolver, the label
// table's writer), the Translate:Model.Gltf row's sources but the glTF importer's own file (the shared translation, its labels,
// the import and its I/O, the JSON parse, the kernel, the intermediate's codec, the URI decoding, cgltf and Assimp) and the JSON
// writer the label table's bytes go through. M9c's cross-piece fix XF2 (texture-3): a written image is embedded only when it
// is a PNG or a JPEG.
FRT_BUILDER(
	"Translate:Model.Blender",
	"0161871b16e54a408eb17a9f91eb1993",
	"d9aaa650614ad665",
	"Core/Source/Assets/Pipeline/Importers/BlenderTranslate.*;"
	"Core/Source/Assets/Pipeline/Importers/GltfTranslate.*;"
	"Core/Source/Assets/Pipeline/Importers/AssimpRecordingIo.*;"
	"Core/Source/Assets/Pipeline/Importers/GltfLabels.*;"
	"Core/Source/Assets/Pipeline/GltfParse.*;"
	"Core/Source/Assets/Pipeline/Builders/ModelKernel.*;"
	"Core/Source/Assets/Pipeline/Builders/ModelIntermediate.*;"
	"Core/Source/Assets/Pipeline/Builders/TranslatedImage.h;"
	"Core/Source/Text/Uri.*;"
	"Core/Source/Text/JsonWriter.*;"
	"ThirdParty/cgltf/**;"
	"ThirdParty/assimp/VERSION.txt;"
	"ThirdParty/assimp/code/**;"
	"ThirdParty/assimp/contrib/**;"
	"ThirdParty/assimp/include/**")

// A model's mesh:#flat (M9a piece K9b, decisions 9, 18, 20, 48): the intermediate's streams and the derived RT records,
// bounds and section fields, as the cooked mesh (a Header with its bulk table, then Vertices, Indices and, with an RHI,
// RtVertices). The sources are the builder, the derived data (the one function the runtime's transient meshes use too), the
// cooked mesh format, the intermediate's codec and the cooked container layouts (CookedLayout's writer and
// CookedContainer's little-endian codec and type ids, which the format writes through). An edit of a runtime reader
// (MeshTypes.*) moves this row and the Model row only.
FRT_BUILDER(
	"Mesh",
	"a53a7d3a76254f14877900fa57c13992",
	"f7d23984ded9edf6",
	"Core/Source/Assets/Pipeline/Builders/MeshBuilder.*;"
	"Core/Source/Assets/Types/MeshDerived.*;"
	"Core/Source/Assets/Types/MeshTypes.*;"
	"Core/Source/Assets/Pipeline/Builders/ModelIntermediate.*;"
	"Core/Source/Assets/Types/CookedLayout.*;"
	"Core/Source/Assets/Types/CookedContainer.*")

// A Model.Gltf record's model (M9a piece K9b, decisions 10, 16, 21, 48): the import table - the mesh, then each material in
// Assimp's order or its SubAssets.Remap target (checked to be a frt.Material by the asset type the registry holds for it,
// which the Remap input records; the target is never built for it) - and the payload indexing it, a Header only. The sources
// are the builder, the cooked model format, the intermediate's codec, the cooked container layouts (CookedLayout's writer and
// CookedContainer's little-endian codec and type ids, which the format writes through) and the asset ids. The id of each label
// in the import table comes from the build service, a key input: MakeSubId of the label, or of the older one that a renamed
// sub-asset keeps the id of.
FRT_BUILDER(
	"Model",
	"41cee25007e6435ba32daf900bbac2a8",
	"5a442054b1d4a826",
	"Core/Source/Assets/Pipeline/Builders/ModelBuilder.*;"
	"Core/Source/Assets/Types/MeshTypes.*;"
	"Core/Source/Assets/Pipeline/Builders/ModelIntermediate.*;"
	"Core/Source/Assets/Types/CookedLayout.*;"
	"Core/Source/Assets/Types/CookedContainer.*;"
	"Core/Source/Assets/AssetId.cpp")
