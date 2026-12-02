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

FRT_BUILDER("Shader.Dxil", "6356584acd9c41a18b7b695fe38ea7e2", "3afe533586cc96fe",
	"Core/Source/Graphics/Render/RHI/ShaderCompiler.*;"
	"Core/Source/Graphics/Render/RHI/ShaderCache.*;"
	"Core/Source/Platform/TextDecoding.cpp")

// frt.Raw (fonts, a rule file's Raw list): the file's bytes as Data, its size in the §11.3 Header (M6 piece C6).
FRT_BUILDER("Raw", "519a1b62d6604ec58ff6b19abb540b04", "26a9ca8e77df3fd5",
	"Core/Source/Assets/Pipeline/Builders/RawBuilder.*")

// frt.DataAsset documents (M6 piece H6): the cooked payload in descriptor order, inline in its §11.3 Header. The sources
// are everything a document's bytes pass through on their way to the payload: the builder and the cooked container, the
// YAML parser and the text decoding, the upgraders and the tree edit, the tree <-> cooked walkers with their per-kind
// encoders, scalar conversions, reference reader and custom value types, the defaults tree (the C++ defaults layer) and
// the asset ids.
FRT_BUILDER("DataAsset", "16051f287d4f4453a94a55ec6ec90233", "8b8c4c55ad8f201b",
	"Core/Source/Assets/Pipeline/Builders/DataAssetBuilder.*;"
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

// frt.DataTable tables, `.frt` documents and CSV through DataTable.Csv's Translate (M6 piece H6): the table payload of §11.3
// and §8.13. The DataAsset builder's sources (it shares the reading and cooking), the table builder, the CSV importer's
// Translate and the CSV codec, and the meta's path (the builder reads the file's .meta for SubAssets.Renamed).
FRT_BUILDER("DataTable", "6066f56bcb3c406fb530f37117b4ee22", "a9ae87c09adfa04a",
	"Core/Source/Assets/Pipeline/Builders/DataTableBuilder.*;"
	"Core/Source/Assets/Pipeline/Builders/DataAssetBuilder.*;"
	"Core/Source/Assets/Pipeline/Importers/CsvTableImporter.*;"
	"Core/Source/Reflect/Csv.cpp;"
	"Core/Source/Assets/Meta/MetaPaths.h;"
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

// frt.Material documents (M7 pieces B7 and C7d): the present mask and SMaterialData's cooked stream, inline in its
// §11.3 Header, a `base:` read back and layered under the document. The sources are the builder, the material's
// reflected data (its descriptors and the mask), the cooked-to-tree reader a base is read with, the colour type (the
// colour fields' layout and C++ defaults) and the canonical number writer (the number text of the tree walkers and the
// reference writer), the DataAsset builder's shared helpers, and the DataAsset row's sources (the document's way to the
// stream). frt.Material's own schema and defaults (EAlphaMode's names in Material.h among them) enter each step's key
// as its recorded Schema input. The legacy conversion and its v1 line reader left the list with the builder's legacy
// input (piece C7d, M7 decision 15): Material.Legacy names no build, so no `.frtmat.yml` is ever built. A model's
// `material:` sub-assets are built from the model's intermediate (M9a piece B9, decisions 17 and 48): its codec joins the
// list (the cooked mesh formats, MeshTypes.*, do not: an edit of a runtime reader moves the Mesh and Model rows only).
FRT_BUILDER("Material", "b26903fb84aa4f23994872e3f0c90075", "a206b9ba83ab37f9",
	"Core/Source/Assets/Pipeline/Builders/MaterialBuilder.*;"
	"Core/Source/Assets/Pipeline/Builders/ModelIntermediate.*;"
	"Core/Source/Graphics/Render/MaterialData.*;"
	"Core/Source/Reflect/CookedTreeReader.cpp;"
	"Core/Source/Graphics/SColor.*;"
	"Core/Source/Reflect/CanonicalEmitter.*;"
	"Core/Source/Assets/Pipeline/Builders/DataAssetBuilder.*;"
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
// output-affecting third-party code, §7.3 "Versions are composite").
FRT_BUILDER("Texture", "012d1e6b09804181bb184f8e6b414db1", "61dc80188a98e2e6",
	"Core/Source/Assets/Pipeline/Builders/TextureBuilder.*;"
	"Core/Source/Assets/Pipeline/Builders/TextureKernel.*;"
	"Core/Source/Assets/Types/TextureTypes.*;"
	"Core/Source/Assets/Types/CookedLayout.*;"
	"ThirdParty/Stb/stb_image.h")
