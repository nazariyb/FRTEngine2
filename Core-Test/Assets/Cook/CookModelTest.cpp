// Models in the cook (Assets/Cook/Cooker.h, AssetTool's cook, dump and size verbs; AssetManager-Design §5.10, §11.1, §11.3,
// §11.5, §11.7; M9a decisions 9, 10, 14, 16, 20, 21, 38; piece I9), over scratch projects with non-ASCII paths, a DDC of their
// own (never the machine's), the Demo template's Duck folder copied (its .gltf, .bin and image, and since C9 the two
// documents that override its materials: about 120 KB) and synthetic glTFs the tests write (ModelBuildTestSupport.h). Dev
// builds only: the cooker drives the build service, Translate and the builders. Invariants:
// - a model, its mesh `mesh:#flat` and its materials are cooked (frt.Model and frt.Mesh moved from the raw-copied kinds to
//   the cooked ones): one chunk file each, the Header at 0 and each bulk chunk at a 4 KiB boundary; the mesh's Header reads
//   through ReadCookedMesh with its three streams' raw sizes as decision 20 lays them out (72, 4 and 28 bytes a record), and
//   Duck's streams are the bytes MeshKernel-Demo.txt recorded from the runtime's code (vb, ib, rt, sec, stats); the model's
//   Header imports its mesh, then its materials in Assimp's order, each this asset (zero GUID) or, for a label its meta
//   remaps, the document's own GUID (Duck's two since C9); CookedSources.txt lists the .gltf, its .bin companion and
//   its image (and Duck's documents), so a package ships no model source;
// - a cook from an empty DDC translates and imports each cooked glTF record exactly once (Builds.Translated and Imports, the
//   cook summary's `translated` and `imports`), and a warm cook builds, translates and imports nothing;
// - two byte-identical .gltf files in two folders, each beside a buffer of its own, are each translated from their own
//   buffer: a Translate key holds the folder its source's relative URIs resolve in (S1 amendment acbf613a), so the second
//   model's mesh never takes the first's intermediate from the DDC;
// - every model step is deterministic (EBuildCheck::Determinism: `assets build --determinism-check` at unit level), and two
//   cooks from empty DDCs of their own are byte-identical (`cook --verify` at unit level);
// - a data asset that references a model and its mesh cooks, and its references resolve to their cooked records; one that
//   names a mesh and a material by path, their labels in another case than the file's, holds both - the sub-assets, not the
//   file - in the dev catalog, in the package's HARDDEPS and in its Header's imports;
// - a SubAssets.Remap material's model imports the `.frt` document's cooked asset (which is cooked, and a hard dependency of
//   the model's record) while the remapped `material:` sub-asset is cooked too; a Remap target the cook leaves out is one
//   COOK001, on the remapped sub-asset that declares the edge, never a second on the model, whose dependencies are every
//   edge of its file;
// - a package pins what dev pins (G1, orchestrator decision O21): a cooked model's hard dependencies (HARDDEPS, §8.5 step 1)
//   are its mesh:#flat, the materials it builds and each remapped label's target - the Hard edges Model.Gltf's Analyze
//   declares inside the model's file, kept where their target is cooked - equal to the dev catalog's closure and to its
//   Header's imports resolved (Duck's since C9: mesh:#flat and its two documents), never a remapped or a NoBuild
//   material; every record of a cook has the dev catalog's closure; over the mounted cooked registry a manager request of
//   the model alone finds every import Ready and pinned at its Finalize; a Remap of the mesh or of a NoBuild material,
//   Declared alone (the tip's rule, cb455b2f), pins nothing in the package either, and a model with no material holds its
//   mesh and Assimp's default;
// - a Win64-Headless cook after a Win64-D3D12 one into the same DDC cooks the meshes without their RtVertices stream (two
//   bulk chunks, RT layout None, the Vertices and Indices bytes unchanged) from the same intermediate (no Translate), and the
//   model's material imports of its texture, target-excluded there, pass;
// - a reference to a glTF's external `image:#0` entry, to a glTF-native `mesh:#0` entry and to a glTF material Assimp does
//   not import is COOK001 each, naming why (decisions 14, 9 and 10; the image's text names its file, M9c decision 48);
// - a model whose Translate fails (its .bin is missing) fails the cook with BUILD001 naming the buffer, and nothing moves
//   into place;
// - a model's imports inside its own file are judged too: under Types.Exclude [frt.Mesh] the registry holds no mesh:#flat,
//   which the Model builder still imports, and the cook fails with COOK001 on the model instead of shipping it without its
//   mesh; a SubAssets.Remap naming the model's own image:#0 or mesh:#0 is the Model builder's BUILD001 (decision 16), no
//   COOK001;
// - a path "file#label" resolves in the package as in dev, compared label by label: a sub-asset's own label, two labels that
//   differ only in case, a label with a '#' in it, a renamed sub-asset's label and the one it had before, each through the
//   file's path, its other spelling and its former path, and an asset that does not ship to nothing. Labels that are equal
//   under the fold stop no cook, whether both ship or not. The two differences, which the cook's log names: a renamed
//   sub-asset whose label has such a twin does not resolve by it, only by the label it had before; and a label that one which
//   does not ship had before, but for the case, resolves only as written. An image may have the id that another's label gives
//   (renames that follow each other), and what leads to a renamed one that does not ship leads nowhere, as a path and as an id;
// - a buffer a Scan.Exclude rule keeps out of the registry, which Translate still reads, is listed in CookedSources.txt;
// - through AssetTool (a project with Duck): `cook` prints `translated 1, imports 1` from an empty DDC and `translated 0,
//   imports 0` warm; `dump asset` prints Duck's mesh (counts, layouts, its bounds and section row whole, its streams) with
//   each chunk's raw BLAKE3-160 equal to the golden's vb, ib and rt, and Duck's model's imports as one block in order, each
//   named by the registry; `size` totals frt.Model and frt.Mesh, and `size --ddc` lists frt.Mesh, frt.Model and the
//   Translate step's Intermediate, which stays there after the model's file is deleted; `cook --verify` checks every chunk
//   of every cooked asset, the mesh's three streams among them, against its DDC value (the counts exact) and prints each of
//   its two cooks' translated and imports (1 and 1 each); `build --determinism-check type:Mesh` checks the mesh's step and
//   its Translate step from the command line.
// Every cook's waits are bounded (SCookOptions::BuildWaitSeconds, 60 s; decision 57); the AssetTool runs are child processes
// with a 180 s timeout. Each in-process case scans a project of a few small files and cooks it once to three times (the
// manager case then loads the cooked model over a fake chunk source): 0.04-0.18 s in Development, 0.06-0.64 s in Debug.
// The AssetTool case runs nine AssetTool launches, each scanning /Engine, its cooks building the engine's fonts and Duck
// into empty DDCs: 1.0-1.7 s in Development, 3.5-3.9 s in Debug (the Debug AssetTool, Assimp included), over the ~2 s rule
// there for that reason alone. (Seconds of 2026-12-04 and, with Duck's documents after C9, 2026-12-05: the Duck case
// 0.15-0.18 s and 0.43 s, the AssetTool case 1.2-1.3 s and 3.8 s; other worktrees building.)
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <optional>
#include <span>
#include <system_error>
#include <utility>
#include <vector>

#include "Assets/Builders/ModelBuildTestSupport.h"
#include "Assets/Meta/MigrationsTestUtils.h"
#include "Assets/Runtime/FakeCatalog.h"
#include "Assets/Runtime/TestAssetTypes.h"
#include "Log/LogCapture.h"
#include "Reflect/ScopedTestTypes.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRef.h"
#include "Assets/AssetTypes.h"
#include "Assets/ByteStream.h"
#include "Assets/Catalog/CookedRegistry.h"
#include "Assets/Catalog/RegistryCatalog.h"
#include "Assets/Cook/CookReport.h"
#include "Assets/Cook/Cooker.h"
#include "Assets/Pipeline/Importers/GltfLabels.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Runtime/SlotApi.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Types/CookedLayout.h"
#include "Assets/Types/MeshTypes.h"
#include "BuildConfig.h"
#include "EnginePaths.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Reflect/ReflectMacros.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::models;


namespace cookmodeltest
{
// Core's asset types as reference targets (declared, never described: Core registers them), as CookMaterialTest names
// frt.InputActionMap.
struct SModelTarget
{};


struct SMeshTarget
{};


struct STextureTarget
{};


struct SMaterialTarget
{};


// A data asset that references a model and pieces of one.
struct SModelParts
{
	assets::TSoftAssetRef<SModelTarget> Model;
	assets::TSoftAssetRef<SMeshTarget> Mesh;
	assets::TSoftAssetRef<STextureTarget> Image;
	assets::TSoftAssetRef<SMaterialTarget> Material;
};


// A data asset that holds pieces of a model: its hard dependencies.
struct SModelPieces
{
	assets::TAssetRef<SMeshTarget> Mesh;
	assets::TAssetRef<SMaterialTarget> Material;
};
}


FRT_DECLARE_TYPE(cookmodeltest::SModelTarget, "frt.Model");
FRT_DECLARE_TYPE(cookmodeltest::SMeshTarget, "frt.Mesh");
FRT_DECLARE_TYPE(cookmodeltest::STextureTarget, "frt.Texture");
FRT_DECLARE_TYPE(cookmodeltest::SMaterialTarget, "frt.Material");
FRT_DECLARE_TYPE(cookmodeltest::SModelParts, "CookModelTest.Parts");
FRT_DECLARE_TYPE(cookmodeltest::SModelPieces, "CookModelTest.Pieces");

FRT_REFLECT_STRUCT(cookmodeltest::SModelParts, meta::DataAsset)
	FRT_FIELD(Model)
	FRT_FIELD(Mesh)
	FRT_FIELD(Image)
	FRT_FIELD(Material)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(cookmodeltest::SModelPieces, meta::DataAsset)
	FRT_FIELD(Mesh)
	FRT_FIELD(Material)
FRT_REFLECT_END()


namespace
{
// Duck as the Demo template has it (its GUIDs from its metas), under a non-ASCII folder of the scratch project. Since C9's
// content commit (2ce29430) its folder holds two material documents too, each an override whose `base:` is the material it
// replaces, and Duck's meta remaps both its materials to them (material:blinn3-fx to Duck_mat0.frt, material:#default to
// Duck_mat1.frt); their references' path hints name Demo's folder, and each resolves by its GUID here.
constexpr FStringLiteral DuckFolder = "Моделі/Качка 鸭";
constexpr FStringLiteral DuckPath = "/Project/Моделі/Качка 鸭/Duck.gltf";
constexpr FStringLiteral DuckBinPath = "/Project/Моделі/Качка 鸭/Duck0.bin";
constexpr FStringLiteral DuckImagePath = "/Project/Моделі/Качка 鸭/DuckCM.png";
constexpr FStringLiteral DuckDocumentPath = "/Project/Моделі/Качка 鸭/Duck_mat0.frt";
constexpr FStringLiteral DuckDefaultDocumentPath = "/Project/Моделі/Качка 鸭/Duck_mat1.frt";
constexpr FStringLiteral DuckDocumentGuid = "a5737728d59f41aa91114cc08654f84b";
constexpr FStringLiteral DuckDefaultDocumentGuid = "835eb0dbdb1045eb90a47e76cbc6a92f";
constexpr FStringLiteral DuckGoldenPath = "/Project/Models/Duck/Duck.gltf";   // its MeshKernel-Demo.txt line
// The files of Demo's Models/Duck folder, every one copied.
constexpr FStringView DuckFiles[] = {
	"Duck.gltf", "Duck.gltf.meta", "Duck0.bin", "DuckCM.png", "DuckCM.png.meta", "Duck_mat0.frt", "Duck_mat0.frt.meta",
	"Duck_mat1.frt", "Duck_mat1.frt.meta"
};

// A synthetic model: materials A and B, B drawn first (Assimp's order [B, A], then its default), A with a base colour texture
// (an image beside it, a texture record of its own), C drawn by nothing (Assimp does not import it: NoBuild).
constexpr FStringLiteral ModelRelative = "Моделі/Скеля 岩石.gltf";
constexpr FStringLiteral ModelPath = "/Project/Моделі/Скеля 岩石.gltf";
constexpr FStringLiteral ModelBinPath = "/Project/Моделі/buffer.bin";
constexpr FStringLiteral TileRelative = "Моделі/Плитка.tga";
constexpr FStringLiteral TilePath = "/Project/Моделі/Плитка.tga";
constexpr FStringLiteral ModelGuid = "7a1b2c3d4e5f40618293a4b5c6d7e8f9";
constexpr FStringLiteral TileGuid = "8b2c3d4e5f6a41729384b5c6d7e8f90a";
constexpr FStringLiteral DocumentGuid = "9c3d4e5f6a7b42839495c6d7e8f90a1b";
constexpr FStringLiteral NeverDocumentGuid = "1e5f6a7b8c9d44a5a617e8f90a1b2c3d";
constexpr FStringLiteral PartsGuid = "0d4e5f6a7b8c43949506d7e8f90a1b2c";
constexpr FStringLiteral PartsPath = "/Project/Дані/Частини.frt";
// A material document under `Cook: Never` (NeverRules), and the rules.
constexpr FStringLiteral NeverDocumentRelative = "Ніколи/Камінь.frt";
constexpr FStringLiteral NeverDocumentPath = "/Project/Ніколи/Камінь.frt";
constexpr FStringLiteral DocumentRelative = "Матеріали/Камінь.frt";
constexpr FStringLiteral DocumentPath = "/Project/Матеріали/Камінь.frt";
constexpr FStringLiteral NeverRules = "FormatVersion: 1\nRules:\n  - { Match: \"/Project/Ніколи/**\", Cook: Never }\n";
// The G1 model (ModelClosureTest's scene): materials A, B and C; mesh 0 draws C, mesh 1 draws A and nothing draws B, so
// Assimp imports [C, A], then its default, and B is NoBuild; its meta remaps C to the material document (DocumentGuid).
constexpr FStringLiteral ClosureRelative = "Замкнення/Модель.gltf";
constexpr FStringLiteral ClosurePath = "/Project/Замкнення/Модель.gltf";
// A second material document, a model with no material (Assimp imports only its default), for the Remaps the Model builder
// never applies.
constexpr FStringLiteral OtherDocumentRelative = "Матеріали/Інший.frt";
constexpr FStringLiteral OtherDocumentPath = "/Project/Матеріали/Інший.frt";
constexpr FStringLiteral OtherDocumentGuid = "78a791263dcc49afa16283c35c75e50c";
constexpr FStringLiteral BareRelative = "Замкнення/Голий.gltf";
constexpr FStringLiteral BarePath = "/Project/Замкнення/Голий.gltf";
constexpr FStringLiteral BareGuid = "04edafd95e0240c88472b00efe612c2e";
// Every label the G1 model has, for the test Model's "import-own <label>" lines (TestAssetTypes.h).
constexpr FStringView ClosureLabels[] = {
	FlatMeshLabel, "material:A", "material:B", "material:C", DefaultMaterialLabel
};

constexpr uint32 ChunkAlignment = 4096u;

SGltfDesc MakeClosureDesc ()
{
	SGltfDesc desc;
	desc.Materials.resize(3u);
	desc.Materials[0].Name = "A";
	desc.Materials[1].Name = "B";
	desc.Materials[2].Name = "C";
	desc.Meshes.push_back({ MakeQuad(0.0f, 1.0f, 2) });
	desc.Meshes.push_back({ MakeQuad(2.0f, 1.0f, 0) });
	return desc;
}

SGltfDesc MakeModelDesc ()
{
	SGltfDesc desc;
	desc.Materials.resize(3u);
	desc.Materials[0].Name = "A";
	desc.Materials[0].BaseColorUri = "Плитка.tga";
	desc.Materials[1].Name = "B";
	desc.Materials[2].Name = "C";
	desc.Meshes.push_back({ MakeQuad(0.0f, 1.0f, 1) });
	desc.Meshes.push_back({ MakeQuad(2.0f, 1.0f, 0), MakeQuad(4.0f, 2.0f, 0) });
	return desc;
}

// A 2x2 uncompressed 32-bit TGA (BGRA, top-left origin), which the Texture builder decodes.
std::vector<uint8> MakeTga ()
{
	return {
		0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 0, 2, 0, 32, 0x28, 0x10, 0x20, 0x30, 0xFF, 0x40, 0x50, 0x60, 0xFF, 0x70,
		0x80, 0x90, 0xFF, 0xA0, 0xB0, 0xC0, 0xFF
	};
}

// A material of Desc whose base colour is an embedded image named Image (none when empty), drawn by a quad of its own or by
// nothing. The writer has no field for an image's name: it goes behind the URI.
void AddMaterial (SGltfDesc& Desc, FStringView Name, FStringView Image, bool bDrawn)
{
	constexpr FStringLiteral png =
		"data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNk+M9QDwADhgGAWjR9awAAAABJRU5ErkJggg==";
	if (bDrawn)
	{
		std::vector<SGltfPrimitive>& mesh = Desc.Meshes.empty() ? Desc.Meshes.emplace_back() : Desc.Meshes.front();
		mesh.push_back(
			MakeQuad(static_cast<float>(mesh.size()) * 2.0f, 1.0f, static_cast<int32>(Desc.Materials.size())));
	}
	SGltfMaterialDesc& material = Desc.Materials.emplace_back();
	material.Name = FString(Name);
	material.BaseColorUri = Image.IsEmpty() ? FString() : FString::Format("{}\",\"name\":\"{}", png, Image);
}

FString SubPath (FStringView File, FStringView Label)
{
	return FString::Format("{}#{}", File, Label);
}

// The lines in which a cook names the labels that its package does not resolve in every spelling as dev does.
std::vector<FString> GetLabelLines (const test::CLogCapture& Capture)
{
	std::vector<FString> lines;
	for (const test::CLogCapture::SEntry& entry : Capture.GetEntries())
	{
		if (entry.Text.Contains(": the package resolves "))
		{
			lines.push_back(entry.Text);
		}
	}
	return lines;
}

SAssetId64 IdOfGuid (FStringView Guid, FStringView Label = {})
{
	return MakeAssetId64(SAssetId { SGuid::Parse(Guid).value_or(SGuid {}), Label.IsEmpty() ? 0u : MakeSubId(Label) });
}

SCookedImport Self (FStringView Label)
{
	return SCookedImport { SGuid {}, MakeSubId(Label) };
}

FString DescribeProblems (std::span<const SDiagnostic> Problems)
{
	FString text;
	for (const SDiagnostic& problem : Problems)
	{
		text.AppendFormat(
			"\n  [{}] {} {}: {}", FormatDiagnosticCode(problem.Code), problem.Subject, problem.FieldPath,
			problem.Message);
	}
	return text;
}

const SCookReportAsset* FindAsset (const SCookResult& Result, FStringView Path)
{
	const auto it = std::find_if(
		Result.Report.Assets.begin(), Result.Report.Assets.end(),
		[&] (const SCookReportAsset& Asset) { return Asset.Path == Path; });
	return it != Result.Report.Assets.end() ? &*it : nullptr;
}

std::vector<const SDiagnostic*> FindProblems (const SCookResult& Result, uint32 Code)
{
	std::vector<const SDiagnostic*> found;
	for (const SDiagnostic& problem : Result.Problems)
	{
		if (problem.Code == Code)
		{
			found.push_back(&problem);
		}
	}
	return found;
}

std::vector<uint8> ReadBytes (const std::filesystem::path& Path)
{
	std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(Path);
	return bytes ? std::move(*bytes) : std::vector<uint8>();
}

// Every file below Root as '/'-separated relative paths, sorted by bytes.
std::vector<FString> ListFiles (const std::filesystem::path& Root)
{
	std::vector<FString> files;
	std::error_code ec;
	for (std::filesystem::recursive_directory_iterator it(Root, ec), end; !ec && it != end; it.increment(ec))
	{
		if (it->is_regular_file(ec))
		{
			files.push_back(
				FString(platform::GetRelativePath(it->path(), Root).value_or(FString())).Replace("\\", "/"));
		}
	}
	std::sort(
		files.begin(), files.end(),
		[] (const FString& A, const FString& B) { return binary::CompareBytes(A.View(), B.View()) < 0; });
	return files;
}

// The two directories hold the same files with the same bytes; the first difference named.
::testing::AssertionResult SameFiles (const std::filesystem::path& A, const std::filesystem::path& B)
{
	const std::vector<FString> files = ListFiles(A);
	if (files != ListFiles(B) || files.empty())
	{
		return ::testing::AssertionFailure()
			<< "the file lists differ or are empty: " << files.size() << " and " << ListFiles(B).size() << " files";
	}
	for (const FString& file : files)
	{
		if (ReadBytes(A / file.ToPath()) != ReadBytes(B / file.ToPath()))
		{
			return ::testing::AssertionFailure() << file.CStr() << " differs";
		}
	}
	return ::testing::AssertionSuccess() << files.size() << " files";
}

/**
 * A cooked asset's chunks as the package ships them: each read from its chunk file at the offset CHUNKS gives, decoded to its
 * raw bytes and checked against its raw hash; the Header at offset 0 and every bulk chunk at a 4 KiB boundary (§11.3). Empty,
 * with a failure recorded, when anything does not hold.
 */
std::vector<std::vector<uint8>> ReadCookedChunks (
	const CCookedRegistry& Registry,
	const std::filesystem::path& Content,
	SAssetId64 Id)
{
	std::vector<std::vector<uint8>> chunks;
	const std::optional<uint32> record = Registry.FindRecord(Id);
	if (!record)
	{
		ADD_FAILURE() << "no record " << FString::Format("{:016x}", Id.Value).CStr();
		return {};
	}
	const std::vector<uint8> file = ReadBytes(Content / GetLooseChunkPath(Id).ToPath());
	const auto [first, count] = Registry.GetChunkRange(*record);
	for (uint32 c = first; c < first + count; ++c)
	{
		const SCookedChunk& chunk = Registry.GetChunks()[c];
		const bool bPlaced = c == first ? chunk.Offset == 0u : chunk.Offset % ChunkAlignment == 0u;
		if (!bPlaced || chunk.Offset + chunk.StoredSize > file.size())
		{
			ADD_FAILURE() << "chunk " << chunk.Id.Index << " at " << chunk.Offset << " is misplaced in its file of "
				<< file.size() << " bytes";
			return {};
		}
		const std::span<const uint8> stored(file.data() + chunk.Offset, chunk.StoredSize);
		std::optional<std::vector<uint8>> raw = chunk.Codec == EChunkCodec::Zstd
			? compression::DecompressZstd(stored, chunk.RawSize)
			: std::optional<std::vector<uint8>>(std::vector<uint8>(stored.begin(), stored.end()));
		if (!raw || raw->size() != chunk.RawSize || hash::HashContent(*raw) != chunk.RawHash)
		{
			ADD_FAILURE() << "chunk " << chunk.Id.Index << " does not decode to its raw size and hash";
			return {};
		}
		chunks.push_back(std::move(*raw));
	}
	return chunks;
}

// The golden's Duck line: its counts and mesh contents ("vb <h> ib <h> rt <h> sec <h> stats <h>").
std::optional<SKernelGoldenLine> FindDuckGolden ()
{
	for (SKernelGoldenLine& line : ReadKernelGoldenModels())
	{
		if (!line.bMaterial && line.Model == DuckGoldenPath)
		{
			return std::move(line);
		}
	}
	return std::nullopt;
}

// The hash a mesh-contents line gives Word ("vb", "ib", "rt", "sec", "stats").
FString ContentsHash (FStringView Contents, FStringView Word)
{
	for (FStringView rest = Contents; !rest.IsEmpty();)
	{
		const FStringView word = rest.ConsumeToken(' ');
		const FStringView hash = rest.ConsumeToken(' ');
		if (word == Word)
		{
			return FString(hash);
		}
	}
	return FString();
}

std::vector<SAssetId64> SortedIds (std::vector<SAssetId64> Ids)
{
	std::sort(Ids.begin(), Ids.end(), [] (SAssetId64 X, SAssetId64 Y) { return X.Value < Y.Value; });
	return Ids;
}

// What a catalog lists as Id's hard dependencies (the closure walk's edges, §8.5 step 1), sorted.
std::vector<SAssetId64> ClosureOf (const ICatalog& Catalog, SAssetId64 Id)
{
	std::vector<SAssetId64> ids;
	Catalog.ForEachHardDependency(Id, [&] (SAssetId64 Target, bool /*bRow*/) { ids.push_back(Target); });
	return SortedIds(std::move(ids));
}

// A model's imports as a catalog's canonical ids: a zero GUID the model's own (§4.5), every id through the alias index, as
// the manager resolves a Finalize's imports.
std::vector<SAssetId64> ResolveImports (
	const ICatalog& Catalog,
	FStringView OwnerGuid,
	std::span<const SCookedImport> Imports)
{
	const SGuid owner = SGuid::Parse(OwnerGuid).value_or(SGuid {});
	std::vector<SAssetId64> ids;
	for (const SCookedImport& import : Imports)
	{
		ids.push_back(Catalog.ResolveAlias(
			MakeAssetId64(SAssetId { import.Guid.IsValid() ? import.Guid : owner, import.SubId })));
	}
	return ids;
}

// The test Model's text for a cooked import table (TestAssetTypes.h): its own sub-assets as "import-own <label>" (a label of
// ClosureLabels), another asset as "hard <GUID>".
FString TestModelText (std::span<const SCookedImport> Imports)
{
	FString text("model");
	for (const SCookedImport& import : Imports)
	{
		if (import.Guid.IsValid())
		{
			EXPECT_EQ(import.SubId, 0u) << "the test Model's hard lines name whole assets";
			text.AppendFormat("\nhard {}", import.Guid.ToString());
			continue;
		}
		const FStringView* label = std::find_if(
			std::begin(ClosureLabels), std::end(ClosureLabels),
			[&] (FStringView Label) { return MakeSubId(Label) == import.SubId; });
		EXPECT_NE(label, std::end(ClosureLabels)) << import.SubId;
		text.AppendFormat("\nimport-own {}", label != std::end(ClosureLabels) ? *label : FStringView("?"));
	}
	return text;
}


// The test types at the indices a cooked glTF's records load as (EAssetTypeIndex::Texture, Model, Mesh, Material: a material
// document too), as ModelClosureTest puts them over the dev catalog; 0 and 1 load nothing.
struct SCookedGltfTestTypes
{
	test::CTestAssetType Texture { test::CTestAssetType::EKind::Blob, "Test.TextureBlob" };
	test::CTestAssetType Model { test::CTestAssetType::EKind::Model, "Test.GltfModel" };
	test::CTestAssetType Mesh { test::CTestAssetType::EKind::Blob, "Test.MeshBlob" };
	test::CTestAssetType Material { test::CTestAssetType::EKind::Blob, "Test.MaterialBlob" };
	CAssetTypeRegistry Registry;

	SCookedGltfTestTypes ()
	{
		for (const FStringView name : { FStringView("Test.Unknown"), FStringView("Test.Raw") })
		{
			SAssetTypeInfo none;
			none.Name = name;
			(void)Registry.Register(none);
		}
		for (const test::CTestAssetType* type : { &Texture, &Model, &Mesh, &Material })
		{
			(void)Registry.Register(type->GetInfoRef());
		}
	}

	[[nodiscard]] bool IsRegistered () const noexcept
	{
		return Registry.GetCount() == 6u && Registry.Get(EAssetTypeIndex::Texture).Runtime == &Texture
			&& Registry.Get(EAssetTypeIndex::Model).Runtime == &Model
			&& Registry.Get(EAssetTypeIndex::Mesh).Runtime == &Mesh
			&& Registry.Get(EAssetTypeIndex::Material).Runtime == &Material;
	}
};


class CookModelTest : public CModelProjectTest
{
protected:
	void CopyDuck ()
	{
		for (const FStringView file : DuckFiles)
		{
			CopyDemo(FString::Format("Models/Duck/{}", file).View(), FString::Format("{}/{}", DuckFolder, file).View());
		}
	}

	// The synthetic model (MakeModelDesc) with its texture, its meta naming Guid and MetaRest.
	void WriteModel (FStringView MetaRest = {}) const
	{
		WriteGltf(ModelRelative, MakeModelDesc());
		WriteMeta(ModelRelative, ModelGuid, MetaRest);
		const std::vector<uint8> tga = MakeTga();
		WriteBytes(TileRelative, tga);
		WriteMeta(TileRelative, TileGuid);
	}

	void WriteMaterialDocument (FStringView Relative, FStringView Guid) const
	{
		WriteContent(Relative, "$type: frt.Material\n$version: 4\nroughness: 0.25\n");
		WriteMeta(Relative, Guid);
	}

	// A cook of the project into <root>/<Name>/Local/Cooked/<Target>, its waits bounded (decision 57: 60 s for the builds,
	// 60 s for a rebuild after a DDC miss, as CModelProjectTest's EnsureNow).
	SCookResult Cook (CBuildService& Service, FStringView Name, bool bKeepGoing = false)
	{
		SCookDesc desc;
		desc.Registry = Registry.get();
		desc.Service = &Service;
		desc.OutputDir = OutputOf(Name, Service.GetTarget());
		desc.Options.bKeepGoing = bKeepGoing;
		desc.Options.BuildWaitSeconds = 60.0;
		return RunCook(desc);
	}

	[[nodiscard]] std::filesystem::path OutputOf (FStringView Name, ETarget Target) const
	{
		return GetCookedDir(Tree->Tree.Root / Name.ToPath(), Target);
	}

	// The cook's registry mounted for Target (types remapped onto this process's).
	::testing::AssertionResult Mount (CCookedRegistry& Out, FStringView Name, ETarget Target) const
	{
		SDiagnostic error;
		if (!Out.Mount(OutputOf(Name, Target) / "Content", Target, &error))
		{
			return ::testing::AssertionFailure() << error.Message.CStr();
		}
		return ::testing::AssertionSuccess();
	}
};
}


// Duck cooked as Demo has it since C9: the model, its mesh, its two materials (its glTF one and Assimp's default, each
// remapped and cooked all the same, decision 38) and the two documents that replace them are cooked chunks; the mesh's
// streams are the golden's bytes; the model imports its mesh, then the documents in its materials' places, and those are its
// hard dependencies; CookedSources.txt lists the .gltf, its .bin, its image and the documents; the empty-DDC cook
// translated and imported Duck once, a warm one nothing; every model step and each document builds twice to the same
// bytes.
TEST_F(CookModelTest, DucksModelMeshAndMaterialsAreCookedChunksWithTheGoldensBytesAndItsSourcesAreListed)
{
	const std::optional<SKernelGoldenLine> golden = FindDuckGolden();
	ASSERT_TRUE(golden.has_value()) << "MeshKernel-Demo.txt names Duck";
	CopyDuck();
	StartRegistry();
	CBuildService& service = MakeService();
	const SCookResult result = Cook(service, "Кук");
	ASSERT_TRUE(result.bSucceeded) << DescribeProblems(result.Problems).CStr();
	EXPECT_EQ(result.Builds.Translated, 1u) << "an empty DDC: Duck translated once";
	EXPECT_EQ(result.Imports, 1u) << "and imported by Assimp once";

	const FString mesh = SubPath(DuckPath, FlatMeshLabel);
	const FString material = SubPath(DuckPath, "material:blinn3-fx");
	const FString defaultMaterial = SubPath(DuckPath, DefaultMaterialLabel);
	const auto expectAsset = [&] (FStringView MountPath, FStringView AssetType, uint32 ChunkCount)
	{
		const SCookReportAsset* asset = FindAsset(result, MountPath);
		ASSERT_NE(asset, nullptr) << FString(MountPath).CStr() << " is cooked";
		EXPECT_EQ(asset->AssetType, AssetType) << FString(MountPath).CStr();
		EXPECT_EQ(asset->Chunks, ChunkCount) << FString(MountPath).CStr();
	};
	expectAsset(DuckPath, "frt.Model", 1u);
	expectAsset(mesh.View(), "frt.Mesh", 4u);
	expectAsset(material.View(), "frt.Material", 1u);
	expectAsset(defaultMaterial.View(), "frt.Material", 1u);
	expectAsset(DuckDocumentPath, "frt.Material", 1u);
	expectAsset(DuckDefaultDocumentPath, "frt.Material", 1u);
	EXPECT_NE(FindAsset(result, DuckImagePath), nullptr) << "its image's texture";
	EXPECT_EQ(
		result.CookedSources,
		(std::vector<FString> {
			FString(DuckPath), FString(DuckBinPath), FString(DuckImagePath), FString(DuckDocumentPath),
			FString(DuckDefaultDocumentPath)
		}))
		<< "the .gltf, its .bin companion, its image and the two documents: the packager drops all five";
	const std::optional<FString> sources = platform::ReadFileText(
		OutputOf("Кук", ETarget::Win64_D3D12) / "Metadata" / CookedSourcesFileName.ToPath(), ETextFileEncoding::Raw);
	EXPECT_EQ(
		sources,
		std::optional<FString>(FString::Format(
			"{}\n{}\n{}\n{}\n{}\n", DuckPath, DuckBinPath, DuckImagePath, DuckDocumentPath, DuckDefaultDocumentPath)));

	CCookedRegistry registry;
	ASSERT_TRUE(Mount(registry, "Кук", ETarget::Win64_D3D12));
	const std::filesystem::path content = OutputOf("Кук", ETarget::Win64_D3D12) / "Content";
	for (const FStringView path : {
		FStringView(DuckPath), mesh.View(), material.View(), defaultMaterial.View(), FStringView(DuckDocumentPath),
		FStringView(DuckDefaultDocumentPath)
	})
	{
		const std::optional<SAssetId64> id = registry.ResolvePath(path);
		ASSERT_TRUE(id.has_value()) << FString(path).CStr() << " resolves in the cook";
		EXPECT_EQ(*id, IdOf(path));
		EXPECT_TRUE(registry.FindRecord(*id).has_value()) << FString(path).CStr();
	}
	// Its hard dependencies (G1): its mesh, the Hard edge its record declares inside its file, and each remapped label's
	// document, the Hard edge its Remap declares, in that material's place, as the dev catalog lists them, so a package's
	// request of the model alone pins them before its Finalize; a remapped material is none of them.
	const std::vector<SAssetId64> closure = ClosureOf(registry, IdOf(DuckPath));
	EXPECT_EQ(closure, SortedIds({ IdOf(mesh.View()), IdOfGuid(DuckDocumentGuid), IdOfGuid(DuckDefaultDocumentGuid) }))
		<< "mesh:#flat, Duck_mat0.frt, Duck_mat1.frt";
	EXPECT_EQ(closure, ClosureOf(CRegistryCatalog(*Registry), IdOf(DuckPath))) << "the dev catalog's closure";

	// The mesh: Header, Vertices, Indices, RtVertices, each of decision 20's size, and the golden's bytes.
	const std::vector<std::vector<uint8>> meshChunks = ReadCookedChunks(registry, content, IdOf(mesh.View()));
	ASSERT_EQ(meshChunks.size(), 4u);
	SCookedMeshView view;
	FString error;
	ASSERT_TRUE(ReadCookedMesh(meshChunks[0], view, error)) << error.CStr();
	EXPECT_EQ(view.VertexCount, 2399u);
	EXPECT_EQ(view.IndexCount, 12636u);
	EXPECT_EQ(view.SectionCount, 1u);
	EXPECT_EQ(view.RtLayout, ERtVertexLayout::Rt28);
	EXPECT_TRUE(view.HasRtStream());
	EXPECT_EQ(meshChunks[1].size(), size_t(view.VertexCount) * SVertexBytes);
	EXPECT_EQ(meshChunks[2].size(), size_t(view.IndexCount) * 4u);
	EXPECT_EQ(meshChunks[3].size(), size_t(view.VertexCount) * SRtVertexBytes);
	FString counts;
	EXPECT_EQ(MeshContentsOf(meshChunks, &counts), golden->Contents)
		<< "the cooked streams are the runtime's bytes (MeshKernel-Demo.txt)";
	EXPECT_TRUE(golden->Counts.View().StartsWith(counts.View())) << golden->Counts.CStr() << " / " << counts.CStr();

	// The model: a Header importing its mesh (this asset), then its materials in Assimp's order, each remapped label's document
	// (its own GUID, a main asset) in its place.
	const std::vector<std::vector<uint8>> modelChunks = ReadCookedChunks(registry, content, IdOf(DuckPath));
	ASSERT_EQ(modelChunks.size(), 1u);
	SCookedModel model;
	ASSERT_TRUE(ReadCookedModel(modelChunks[0], model, error)) << error.CStr();
	EXPECT_EQ(
		model.Imports,
		(std::vector<SCookedImport> {
			Self(FlatMeshLabel),
			SCookedImport { *SGuid::Parse(DuckDocumentGuid), 0u },
			SCookedImport { *SGuid::Parse(DuckDefaultDocumentGuid), 0u }
		}));
	EXPECT_EQ(model.MaterialImports, (std::vector<uint32> { 1u, 2u }));
	// Each material and each document a Header of its own (a container of frt.Material).
	for (const FStringView path : {
		material.View(), defaultMaterial.View(), FStringView(DuckDocumentPath), FStringView(DuckDefaultDocumentPath)
	})
	{
		const std::vector<std::vector<uint8>> chunks = ReadCookedChunks(registry, content, IdOf(path));
		ASSERT_EQ(chunks.size(), 1u) << FString(path).CStr();
		SCookedContainerView container;
		ASSERT_TRUE(ReadCookedContainer(chunks[0], container, error)) << error.CStr();
		EXPECT_EQ(container.TypeId, cooked_registry::HashTypeName("frt.Material")) << FString(path).CStr();
	}

	// Warm: nothing builds, translates or imports.
	EndServices();
	const SCookResult warm = Cook(MakeService(), "Кук");
	ASSERT_TRUE(warm.bSucceeded) << DescribeProblems(warm.Problems).CStr();
	EXPECT_EQ(warm.Builds.Builds, 0u);
	EXPECT_EQ(warm.Builds.Translated, 0u);
	EXPECT_EQ(warm.Imports, 0u);

	// `assets build --determinism-check` over the model's steps and the documents': each built twice without the DDC, the same
	// bytes.
	EndServices();
	CBuildService& checker = MakeService();
	for (const FStringView path : {
		FStringView(DuckPath), mesh.View(), material.View(), defaultMaterial.View(), FStringView(DuckDocumentPath),
		FStringView(DuckDefaultDocumentPath)
	})
	{
		FString failure;
		EXPECT_EQ(Build(checker, IdOf(path), &failure, EBuildCheck::Determinism), EEnsureResult::Ready)
			<< FString(path).CStr() << ": " << failure.CStr();
	}
	const SBuildServiceCounters counters = checker.GetCounters();
	EXPECT_GE(counters.DeterminismChecks, 6u);
	EXPECT_EQ(counters.DeterminismMismatches, 0u);
	EXPECT_GE(counters.Translated, 2u) << "the Translate step checked too: Assimp ran twice";
}

// Two cooks of a model with a texture, each from an empty DDC of its own with no BuildState, write the same bytes: the
// registry, every chunk file (the mesh's streams among them) and the metadata (`cook --verify` at unit level).
TEST_F(CookModelTest, TwoCooksOfAModelFromEmptyDdcsAreByteIdentical)
{
	WriteModel();
	StartRegistry();
	CDerivedDataCache other;
	ASSERT_TRUE(other.Open(Tree->Tree.Root / FStringView("Кеш Б").ToPath()));
	const SCookResult a = Cook(MakeService(ETarget::Win64_D3D12, 0.0f, false), "Кук А");
	const SCookResult b = Cook(MakeService(ETarget::Win64_D3D12, 0.0f, false, &other), "Кук Б");
	ASSERT_TRUE(a.bSucceeded) << DescribeProblems(a.Problems).CStr();
	ASSERT_TRUE(b.bSucceeded) << DescribeProblems(b.Problems).CStr();
	EXPECT_EQ(a.Builds.Translated, 1u);
	EXPECT_EQ(b.Builds.Translated, 1u);
	EXPECT_NE(FindAsset(a, SubPath(ModelPath, FlatMeshLabel).View()), nullptr);
	EXPECT_EQ(a.CookId, b.CookId);
	EXPECT_TRUE(SameFiles(OutputOf("Кук А", ETarget::Win64_D3D12), OutputOf("Кук Б", ETarget::Win64_D3D12)));
	EndServices();
	other.Close();
}

// A data asset that references a model and its mesh: both are cooked, and the references resolve to the cooked records.
TEST_F(CookModelTest, ADataAssetsReferencesToAModelAndItsMeshResolveToTheirCookedRecords)
{
	const test::CScopedTestTypes types({ test::TypeDescOf<cookmodeltest::SModelParts>() }, "Core-Test.CookModel");
	ASSERT_TRUE(types.IsRegistered());
	WriteModel();
	WriteContent(
		"Дані/Частини.frt",
		FString::Format(
			"$type: CookModelTest.Parts\nModel: {{ $asset: {}, path: {} }}\nMesh: {{ $asset: {}, sub: \"{}\", "
			"path: {} }}\n",
			ModelGuid, ModelPath, ModelGuid, FlatMeshLabel, ModelPath).View());
	WriteMeta("Дані/Частини.frt", PartsGuid);
	StartRegistry();
	const SCookResult result = Cook(MakeService(), "Кук");
	ASSERT_TRUE(result.bSucceeded) << DescribeProblems(result.Problems).CStr();
	EXPECT_NE(FindAsset(result, PartsPath), nullptr);
	EXPECT_NE(FindAsset(result, ModelPath), nullptr);
	EXPECT_NE(FindAsset(result, SubPath(ModelPath, FlatMeshLabel).View()), nullptr);
	CCookedRegistry registry;
	ASSERT_TRUE(Mount(registry, "Кук", ETarget::Win64_D3D12));
	EXPECT_EQ(registry.ResolvePath(ModelPath), IdOfGuid(ModelGuid));
	EXPECT_EQ(registry.ResolvePath(SubPath(ModelPath, FlatMeshLabel).View()), IdOfGuid(ModelGuid, FlatMeshLabel));
	EXPECT_EQ(registry.ResolvePath(ModelBinPath), std::nullopt) << "a companion is no record";
}

// Hard references by path whose labels are in another case than the file's: what the data asset holds is the mesh and the
// material, for the dev catalog (what a load pins), for the package (HARDDEPS) and in the Header its builder wrote. Seen
// failing with an edge's label compared byte for byte: both catalogs named the model's file instead, once for the two, while
// the Header imported the mesh and the material.
TEST_F(CookModelTest, AHardReferenceByALabelInAnotherCaseHoldsTheSubAssetInDevAndInThePackage)
{
	const test::CScopedTestTypes types({ test::TypeDescOf<cookmodeltest::SModelPieces>() }, "Core-Test.CookModel");
	ASSERT_TRUE(types.IsRegistered());
	WriteModel();
	WriteContent(
		"Дані/Частини.frt",
		FString::Format(
			"$type: CookModelTest.Pieces\nMesh: \"{}#Mesh:#FLAT\"\nMaterial: \"{}#material:b\"\n", ModelPath, ModelPath)
			.View());
	WriteMeta("Дані/Частини.frt", PartsGuid);
	StartRegistry();
	const std::vector<SAssetId64> held =
		SortedIds({ IdOfGuid(ModelGuid, FlatMeshLabel), IdOfGuid(ModelGuid, "material:B") });
	EXPECT_EQ(ClosureOf(CRegistryCatalog(*Registry), IdOfGuid(PartsGuid)), held) << "dev";
	const SCookResult result = Cook(MakeService(), "Кук");
	ASSERT_TRUE(result.bSucceeded) << DescribeProblems(result.Problems).CStr();
	CCookedRegistry registry;
	ASSERT_TRUE(Mount(registry, "Кук", ETarget::Win64_D3D12));
	EXPECT_EQ(ClosureOf(registry, IdOfGuid(PartsGuid)), held) << "the package";
	const std::vector<std::vector<uint8>> chunks =
		ReadCookedChunks(registry, OutputOf("Кук", ETarget::Win64_D3D12) / "Content", IdOfGuid(PartsGuid));
	ASSERT_EQ(chunks.size(), 1u);
	SCookedContainerView header;
	FString error;
	ASSERT_TRUE(ReadCookedContainer(chunks[0], header, error)) << error.CStr();
	std::vector<SCookedImport> imports;
	for (uint32 i = 0u; i < header.ImportCount; ++i)
	{
		imports.push_back(header.GetImport(i));
	}
	EXPECT_EQ(SortedIds(ResolveImports(registry, PartsGuid, imports)), held) << "the Header's imports";
}

// SubAssets.Remap (decision 16): the model's import of the remapped material is the document's id, and the document is a
// cooked asset of the package and a hard dependency of the model's record; the remapped `material:A` is cooked too
// (decision 38). With the document under `Cook: Never`, the cook fails with exactly one COOK001: on material:A, whose Remap
// edge it is, at SubAssets.Remap.material:A - not a second time on the model, whose dependencies are every edge of its file.
TEST_F(CookModelTest, ARemappedMaterialsModelImportsTheDocumentsCookedAssetAndAnUncookedTargetIsOneCook001)
{
	Tree->WriteProjectRules(NeverRules);
	WriteModel(FString::Format("SubAssets:\n  Remap:\n    \"material:A\": {{ $asset: {} }}\n", DocumentGuid).View());
	WriteMaterialDocument(DocumentRelative, DocumentGuid);
	WriteMaterialDocument(NeverDocumentRelative, NeverDocumentGuid);
	StartRegistry();
	{
		const SCookResult result = Cook(MakeService(), "Кук");
		ASSERT_TRUE(result.bSucceeded) << DescribeProblems(result.Problems).CStr();
		EXPECT_NE(FindAsset(result, DocumentPath), nullptr) << "the Remap target is cooked";
		EXPECT_NE(FindAsset(result, SubPath(ModelPath, "material:A").View()), nullptr)
			<< "and so is the remapped sub-asset (decision 38)";
		CCookedRegistry registry;
		ASSERT_TRUE(Mount(registry, "Кук", ETarget::Win64_D3D12));
		const std::filesystem::path content = OutputOf("Кук", ETarget::Win64_D3D12) / "Content";
		const std::vector<std::vector<uint8>> chunks = ReadCookedChunks(registry, content, IdOfGuid(ModelGuid));
		ASSERT_EQ(chunks.size(), 1u);
		SCookedModel model;
		FString error;
		ASSERT_TRUE(ReadCookedModel(chunks[0], model, error)) << error.CStr();
		const std::vector<SCookedImport> expected {
			Self(FlatMeshLabel),
			Self("material:B"),
			SCookedImport { *SGuid::Parse(DocumentGuid), 0u },
			Self(DefaultMaterialLabel)
		};
		EXPECT_EQ(model.Imports, expected) << "the mesh, B, the document for A, the default";
		EXPECT_TRUE(registry.FindRecord(IdOfGuid(DocumentGuid)).has_value())
			<< "the import names a record of the package";
		bool bHard = false;
		registry.ForEachHardDependency(
			IdOfGuid(ModelGuid), [&] (SAssetId64 Target, bool) { bHard = bHard || Target == IdOfGuid(DocumentGuid); });
		EXPECT_TRUE(bHard) << "the model's record holds the document among its hard dependencies";
		EndServices();
	}

	// The Remap re-pointed at a document the cook leaves out (`Cook: Never`).
	WriteMeta(
		ModelRelative, ModelGuid,
		FString::Format("SubAssets:\n  Remap:\n    \"material:A\": {{ $asset: {} }}\n", NeverDocumentGuid).View());
	Rescan({ "/Project/Моделі" });
	const SCookResult result = Cook(MakeService(), "Кук без документа", true);
	EXPECT_FALSE(result.bSucceeded);
	const std::vector<const SDiagnostic*> cook001 = FindProblems(result, Cook001);
	ASSERT_EQ(cook001.size(), 1u) << "one COOK001 for one edge:" << DescribeProblems(result.Problems).CStr();
	EXPECT_EQ(cook001[0]->Subject, SubPath(ModelPath, "material:A"));
	EXPECT_EQ(cook001[0]->FieldPath, "SubAssets.Remap.material:A");
	EXPECT_TRUE(cook001[0]->Message.Contains(FString::Format("{}: Cook: Never", NeverDocumentPath).View()))
		<< cook001[0]->Message.CStr();
}

// A Win64-Headless cook after a Win64-D3D12 one into the same DDC: the mesh is cooked without RtVertices (two bulk chunks, RT
// layout None, no RT flag), its Vertices and Indices the D3D12 cook's bytes; the intermediate is reused (no Translate, no
// import); the model's Header is the same; the texture is target-excluded and the model material's import of it passes.
TEST_F(CookModelTest, AWin64HeadlessCookAfterAWin64D3D12OneCooksTheMeshWithoutRtVertices)
{
	WriteModel();
	StartRegistry();
	const FString mesh = SubPath(ModelPath, FlatMeshLabel);
	std::vector<std::vector<uint8>> d3d12Mesh;
	std::vector<std::vector<uint8>> d3d12Model;
	{
		const SCookResult result = Cook(MakeService(ETarget::Win64_D3D12), "Кук");
		ASSERT_TRUE(result.bSucceeded) << DescribeProblems(result.Problems).CStr();
		CCookedRegistry registry;
		ASSERT_TRUE(Mount(registry, "Кук", ETarget::Win64_D3D12));
		const std::filesystem::path content = OutputOf("Кук", ETarget::Win64_D3D12) / "Content";
		d3d12Mesh = ReadCookedChunks(registry, content, IdOf(mesh.View()));
		d3d12Model = ReadCookedChunks(registry, content, IdOf(ModelPath));
		ASSERT_EQ(d3d12Mesh.size(), 4u) << "Header, Vertices, Indices, RtVertices";
		EndServices();
	}
	const SCookResult result = Cook(MakeService(ETarget::Win64_Headless), "Кук");
	ASSERT_TRUE(result.bSucceeded) << DescribeProblems(result.Problems).CStr();
	EXPECT_EQ(result.Builds.Translated, 0u) << "the intermediate has no target facet: the D3D12 cook's serves";
	EXPECT_EQ(result.Imports, 0u);
	const auto excluded = std::find_if(
		result.Report.Excluded.begin(), result.Report.Excluded.end(),
		[] (const SCookReportExcluded& Entry) { return Entry.Path == TilePath; });
	EXPECT_NE(excluded, result.Report.Excluded.end())
		<< "the texture is target-excluded, and the materials' imports of it pass";
	CCookedRegistry registry;
	ASSERT_TRUE(Mount(registry, "Кук", ETarget::Win64_Headless));
	const std::filesystem::path content = OutputOf("Кук", ETarget::Win64_Headless) / "Content";
	const std::vector<std::vector<uint8>> headless = ReadCookedChunks(registry, content, IdOf(mesh.View()));
	ASSERT_EQ(headless.size(), 3u) << "Header, Vertices, Indices: no RtVertices without an RHI";
	SCookedMeshView view;
	FString error;
	ASSERT_TRUE(ReadCookedMesh(headless[0], view, error)) << error.CStr();
	EXPECT_EQ(view.RtLayout, ERtVertexLayout::None);
	EXPECT_FALSE(view.HasRtStream());
	EXPECT_EQ(view.GetBulkCount(), 2u);
	EXPECT_EQ(headless[1], d3d12Mesh[1]) << "the same vertices";
	EXPECT_EQ(headless[2], d3d12Mesh[2]) << "the same indices";
	EXPECT_EQ(ReadCookedChunks(registry, content, IdOf(ModelPath)), d3d12Model)
		<< "the model's Header has no target facet";
	EXPECT_EQ(
		result.CookedSources, (std::vector<FString> { FString(ModelBinPath), FString(TilePath), FString(ModelPath) }))
		<< "the model and its companion, and the image a headless package ships in no form";
}

// Decisions 14, 9 and 10: a reference to a glTF's external `image:#0` entry (no build: its image file has a texture record of
// its own, which the text names, M9c decision 48), to its glTF-native `mesh:#0` entry (built only under Hierarchy: Preserve)
// and to a glTF material Assimp does not import (used by no mesh Assimp imports) is COOK001 each, naming why, at its field;
// none of them is a member of the cook set.
TEST_F(CookModelTest, AReferenceToAnImageAGltfNativeMeshOrAnUnimportedMaterialIsCook001NamingWhy)
{
	const test::CScopedTestTypes types({ test::TypeDescOf<cookmodeltest::SModelParts>() }, "Core-Test.CookModel");
	ASSERT_TRUE(types.IsRegistered());
	WriteModel();
	WriteContent(
		"Дані/Частини.frt",
		FString::Format(
			"$type: CookModelTest.Parts\nModel: {{ $asset: {}, path: {} }}\n"
			"Mesh: {{ $asset: {}, sub: \"mesh:#0\", path: {} }}\nImage: {{ $asset: {}, sub: \"image:#0\", path: {} }}\n"
			"Material: {{ $asset: {}, sub: \"material:C\", path: {} }}\n",
			ModelGuid, ModelPath, ModelGuid, ModelPath, ModelGuid, ModelPath, ModelGuid, ModelPath).View());
	WriteMeta("Дані/Частини.frt", PartsGuid);
	StartRegistry();
	const CRegistryView& view = Registry->Live();
	for (const FStringView label : { FStringView("mesh:#0"), FStringView("image:#0"), FStringView("material:C") })
	{
		ASSERT_TRUE(view.FindByPath(SubPath(ModelPath, label).View()).has_value())
			<< "the premise: the sub-entry " << FString(label).CStr();
	}
	const SCookResult result = Cook(MakeService(), "Кук", true);
	EXPECT_FALSE(result.bSucceeded);
	const std::vector<const SDiagnostic*> cook001 = FindProblems(result, Cook001);
	ASSERT_EQ(cook001.size(), 3u) << DescribeProblems(result.Problems).CStr();
	const auto expect = [&] (FStringView Field, FStringView Text)
	{
		const auto it = std::find_if(
			cook001.begin(), cook001.end(), [&] (const SDiagnostic* Problem) { return Problem->FieldPath == Field; });
		ASSERT_NE(it, cook001.end()) << FString(Field).CStr();
		EXPECT_EQ((*it)->Subject, PartsPath);
		EXPECT_TRUE((*it)->Message.Contains(Text)) << (*it)->Message.CStr();
	};
	expect(
		"Image",
		FString::Format(
			"{}: reference the image file {} (its texture record)", SubPath(ModelPath, "image:#0"), TilePath).View());
	expect(
		"Mesh",
		FString::Format("{}: mesh:#0 is built only under Hierarchy: Preserve", SubPath(ModelPath, "mesh:#0")).View());
	expect(
		"Material",
		FString::Format("{}: material:C is used by no mesh Assimp imports", SubPath(ModelPath, "material:C")).View());
	for (const FStringView label : { FStringView("mesh:#0"), FStringView("image:#0"), FStringView("material:C") })
	{
		EXPECT_EQ(FindAsset(result, SubPath(ModelPath, label).View()), nullptr)
			<< "no member of the cook set: " << FString(label).CStr();
	}
	EXPECT_NE(FindAsset(result, ModelPath), nullptr) << "the model itself is a member, its reference satisfied";
	EXPECT_FALSE(std::filesystem::exists(OutputOf("Кук", ETarget::Win64_D3D12)))
		<< "a failed cook moves nothing into place";
}

// A model whose Translate fails - its buffer is missing - fails the cook with BUILD001 and the step's text naming the buffer;
// nothing moves into place.
TEST_F(CookModelTest, AModelWhoseTranslateFailsFailsTheCookWithBuild001)
{
	std::vector<uint8> buffer;
	WriteContent(ModelRelative, WriteGltfJson(MakeModelDesc(), buffer).View());
	WriteMeta(ModelRelative, ModelGuid);
	WriteBytes(TileRelative, MakeTga());
	WriteMeta(TileRelative, TileGuid);
	StartRegistry();
	const SCookResult result = Cook(MakeService(), "Кук");
	EXPECT_FALSE(result.bSucceeded);
	ASSERT_EQ(result.Problems.size(), 1u)
		<< "the first failure alone, without --keep-going:" << DescribeProblems(result.Problems).CStr();
	EXPECT_EQ(result.Problems[0].Code, Build001) << DescribeProblems(result.Problems).CStr();
	EXPECT_EQ(result.Problems[0].Subject, ModelPath) << "the model, first in path order";
	EXPECT_TRUE(result.Problems[0].Message.Contains("its build failed: ")) << result.Problems[0].Message.CStr();
	EXPECT_TRUE(result.Problems[0].Message.Contains("buffer.bin"))
		<< "the Translate step's text names the missing buffer: " << result.Problems[0].Message.CStr();
	EXPECT_FALSE(std::filesystem::exists(OutputOf("Кук", ETarget::Win64_D3D12)));
}

// A model's imports inside its own file (zero GUIDs), which the closure passes over, are judged too: under Types.Exclude
// [frt.Mesh] the registry holds no mesh:#flat while the Model builder still imports it, so the cook fails with one COOK001
// on the model naming that import, and never publishes a model whose package lacks its mesh. Its materials, cooked, pass.
TEST_F(CookModelTest, AModelWhoseOwnMeshATypesRuleExcludesIsCook001)
{
	Tree->WriteProjectRules("FormatVersion: 1\nTypes:\n  Exclude: [ frt.Mesh ]\n");
	WriteModel();
	StartRegistry();
	ASSERT_FALSE(Registry->Live().FindByPath(SubPath(ModelPath, FlatMeshLabel).View()).has_value())
		<< "the premise: the registry drops the mesh";
	ASSERT_TRUE(Registry->Live().FindByPath(SubPath(ModelPath, "material:A").View()).has_value());
	const SCookResult result = Cook(MakeService(), "Кук", true);
	EXPECT_FALSE(result.bSucceeded);
	const std::vector<const SDiagnostic*> cook001 = FindProblems(result, Cook001);
	ASSERT_EQ(cook001.size(), 1u) << "one COOK001, for the mesh alone:" << DescribeProblems(result.Problems).CStr();
	EXPECT_EQ(cook001[0]->Subject, ModelPath);
	EXPECT_TRUE(cook001[0]->Message.Contains(
		FString::Format(
			"{}#{:016x}: its Header imports a sub-asset of its own file that the registry does "
			"not hold",
			ModelPath, MakeSubId(FlatMeshLabel)).View()))
		<< cook001[0]->Message.CStr();
	EXPECT_TRUE(FindProblems(result, Build001).empty())
		<< "the model builds: only the cook knows its mesh is not there" << DescribeProblems(result.Problems).CStr();
	EXPECT_FALSE(std::filesystem::exists(OutputOf("Кук", ETarget::Win64_D3D12)))
		<< "a failed cook moves nothing into place";
}

// Two byte-identical .gltf files in two folders, each beside a buffer of its own (the same length and positions, other
// texture coordinates): each model's mesh is built from its own buffer, though the first's Translate step filled the DDC
// before the second's ran - the DDC judges a recorded File input by its mount path, which names the first model's buffer,
// so the Translate key holds the folder the source's relative URIs resolve in.
TEST_F(CookModelTest, TwoByteIdenticalModelsInTwoFoldersAreEachTranslatedFromTheirOwnBuffer)
{
	SGltfDesc first;
	first.Meshes.push_back({ MakeQuad(0.0f, 1.0f, -1) });
	SGltfDesc second = first;
	second.Meshes[0][0].Uvs = { 0.5f, 0.5f, 1.0f, 0.5f, 1.0f, 0.0f, 0.5f, 0.0f };
	std::vector<uint8> firstBuffer;
	std::vector<uint8> secondBuffer;
	const FString json = WriteGltfJson(first, firstBuffer);
	ASSERT_EQ(WriteGltfJson(second, secondBuffer), json) << "the premise: the two .gltf files are byte-identical";
	ASSERT_NE(firstBuffer, secondBuffer);
	WriteContent("Перша/Модель.gltf", json.View());
	WriteBytes("Перша/buffer.bin", firstBuffer);
	WriteMeta("Перша/Модель.gltf", ModelGuid);
	WriteContent("Друга/Модель.gltf", json.View());
	WriteBytes("Друга/buffer.bin", secondBuffer);
	WriteMeta("Друга/Модель.gltf", DocumentGuid);
	StartRegistry();
	CBuildService& service = MakeService();
	const SAssetId64 firstMesh = IdOf(SubPath("/Project/Перша/Модель.gltf", FlatMeshLabel).View());
	const SAssetId64 secondMesh = IdOf(SubPath("/Project/Друга/Модель.gltf", FlatMeshLabel).View());
	FString failure;
	ASSERT_EQ(Build(service, firstMesh, &failure), EEnsureResult::Ready) << failure.CStr();
	ASSERT_EQ(Build(service, secondMesh, &failure), EEnsureResult::Ready) << failure.CStr();
	const std::vector<std::vector<uint8>> firstValues = ValuesOf(service, firstMesh);
	const std::vector<std::vector<uint8>> secondValues = ValuesOf(service, secondMesh);
	ASSERT_EQ(firstValues.size(), 4u);
	ASSERT_EQ(secondValues.size(), 4u);
	EXPECT_NE(firstValues[1], secondValues[1]) << "the second model's vertices are its own buffer's, not the first's";
	EXPECT_EQ(service.GetCounters().Translated, 2u) << "each model translated, each from its own buffer";
}

// The cook's wait for its builds is bounded when its options say so (decision 57, the bound every cook of these tests has): a
// cook from an empty DDC given no time at all ends with its model's steps still building, each BUILD001 "it did not finish",
// and moves nothing into place.
TEST_F(CookModelTest, ACookWhoseBuildsOutlastItsWaitFailsWithBuild001)
{
	WriteModel();
	StartRegistry();
	SCookDesc desc;
	desc.Registry = Registry.get();
	desc.Service = &MakeService();
	desc.OutputDir = OutputOf("Кук", ETarget::Win64_D3D12);
	desc.Options.BuildWaitSeconds = 0.0;
	const SCookResult result = RunCook(desc);
	EXPECT_FALSE(result.bSucceeded);
	ASSERT_EQ(result.Problems.size(), 1u) << "the first failure alone:" << DescribeProblems(result.Problems).CStr();
	EXPECT_EQ(result.Problems[0].Code, Build001);
	EXPECT_TRUE(result.Problems[0].Message.Contains("its build failed: it did not finish"))
		<< result.Problems[0].Message.CStr();
	EXPECT_FALSE(std::filesystem::exists(OutputOf("Кук", ETarget::Win64_D3D12)));
}

// A companion a rule keeps out of the registry (Scan.Exclude on the model's buffer) is still read by its Translate step, so
// CookedSources.txt lists it with its model, and the packager ships no model source.
TEST_F(CookModelTest, ABufferAScanRuleExcludesIsListedWithItsModel)
{
	Tree->WriteProjectRules(FString::Format("FormatVersion: 1\nScan:\n  Exclude: [ \"{}\" ]\n", ModelBinPath).View());
	WriteModel();
	StartRegistry();
	SFileData file;
	const std::optional<uint32> row = Registry->Live().FindFile(ModelBinPath);
	ASSERT_FALSE(row && Registry->Live().GetFile(*row, file) && file.Class == EFileClass::Companion)
		<< "the premise: the scan keeps it out";
	const SCookResult result = Cook(MakeService(), "Кук");
	ASSERT_TRUE(result.bSucceeded) << DescribeProblems(result.Problems).CStr();
	EXPECT_EQ(result.Builds.Translated, 1u) << "Translate read the buffer from its mount";
	EXPECT_EQ(
		result.CookedSources, (std::vector<FString> { FString(ModelBinPath), FString(TilePath), FString(ModelPath) }))
		<< "the model, its excluded buffer and its texture's image";
}

// SubAssets.Remap naming a sibling that is no material - the model's own `image:#0` or glTF-native `mesh:#0` - is the Model
// builder's BUILD001 at SubAssets.Remap.<label> (decision 16; S1's F2: the target's type from the registry), so the cook
// fails on the model's build and publishes nothing; the closure, which passes over edges inside their own file, adds no
// COOK001 (the reference is a type error, not a sub-asset left out).
TEST_F(CookModelTest, ARemapToAnImageOrAMeshOfItsOwnFileFailsTheModelsBuild)
{
	WriteModel(FString::Format(
		"SubAssets:\n  Remap:\n    \"material:A\": {{ $asset: {}, sub: \"image:#0\" }}\n"
		"    \"material:B\": {{ $asset: {}, sub: \"mesh:#0\" }}\n",
		ModelGuid, ModelGuid).View());
	StartRegistry();
	const SCookResult result = Cook(MakeService(), "Кук", true);
	EXPECT_FALSE(result.bSucceeded);
	EXPECT_TRUE(FindProblems(result, Cook001).empty()) << DescribeProblems(result.Problems).CStr();
	const std::vector<const SDiagnostic*> build001 = FindProblems(result, Build001);
	ASSERT_EQ(build001.size(), 1u) << "the model's step alone:" << DescribeProblems(result.Problems).CStr();
	EXPECT_EQ(build001[0]->Subject, ModelPath);
	EXPECT_TRUE(build001[0]->Message.Contains(
		"the Remap target of material:A is no frt.Material (the registry holds it as frt.Texture)"))
		<< build001[0]->Message.CStr();
	EXPECT_FALSE(std::filesystem::exists(OutputOf("Кук", ETarget::Win64_D3D12)));
}

// G1 (orchestrator decision O21): a package pins what dev pins. The cooked registry's hard dependencies of a model (HARDDEPS,
// §8.5 step 1) are its mesh:#flat, the materials it builds and the remapped label's target - the Hard edges Model.Gltf's
// Analyze declares inside the model's file, which the closure keeps where their target is cooked - exactly the dev catalog's
// closure and the model's Header imports (a zero GUID the model's, through the cooked aliases); never the remapped C nor the
// NoBuild B. Every record of the cook has the dev catalog's closure (C's own: its Remap target).
TEST_F(CookModelTest, ACookedModelsHardDependenciesAreItsDevClosureAndItsHeadersImports)
{
	WriteGltf(ClosureRelative, MakeClosureDesc());
	WriteMeta(
		ClosureRelative, ModelGuid,
		FString::Format("SubAssets:\n  Remap:\n    \"material:C\": {{ $asset: {} }}\n", DocumentGuid).View());
	WriteMaterialDocument(DocumentRelative, DocumentGuid);
	StartRegistry();
	const SAssetId64 model = IdOf(ClosurePath);
	const SAssetId64 b = IdOf(SubPath(ClosurePath, "material:B").View());
	const SAssetId64 c = IdOf(SubPath(ClosurePath, "material:C").View());
	{
		SAssetData data;
		const std::optional<SRecordId> record = Registry->Live().FindByPath(SubPath(ClosurePath, "material:B").View());
		ASSERT_TRUE(
			record && Registry->Live().GetRecord(*record, data) && HasAnyFlags(data.Flags, ERecordFlags::NoBuild))
			<< "the premise: Assimp does not import B";
	}
	const SCookResult result = Cook(MakeService(), "Кук");
	ASSERT_TRUE(result.bSucceeded) << DescribeProblems(result.Problems).CStr();
	EXPECT_NE(FindAsset(result, SubPath(ClosurePath, "material:C").View()), nullptr)
		<< "the remapped C is cooked (decision 38)";
	EXPECT_EQ(FindAsset(result, SubPath(ClosurePath, "material:B").View()), nullptr) << "B has no build";
	CCookedRegistry registry;
	ASSERT_TRUE(Mount(registry, "Кук", ETarget::Win64_D3D12));
	const CRegistryCatalog catalog(*Registry);

	const std::vector<SAssetId64> closure = ClosureOf(registry, model);
	EXPECT_EQ(
		closure,
		SortedIds({
			IdOf(SubPath(ClosurePath, FlatMeshLabel).View()), IdOf(SubPath(ClosurePath, "material:A").View()),
			IdOf(SubPath(ClosurePath, DefaultMaterialLabel).View()), IdOfGuid(DocumentGuid)
		}))
		<< "its mesh, A, the default and the document in C's place";
	EXPECT_EQ(std::count(closure.begin(), closure.end(), c), 0) << "the remapped material is not loaded with the model";
	EXPECT_EQ(std::count(closure.begin(), closure.end(), b), 0) << "nor the one Assimp does not import";
	EXPECT_EQ(closure, ClosureOf(catalog, model)) << "the dev catalog's closure (ModelClosure's first case)";

	const std::vector<std::vector<uint8>> chunks =
		ReadCookedChunks(registry, OutputOf("Кук", ETarget::Win64_D3D12) / "Content", model);
	ASSERT_EQ(chunks.size(), 1u);
	SCookedModel header;
	FString error;
	ASSERT_TRUE(ReadCookedModel(chunks[0], header, error)) << error.CStr();
	ASSERT_EQ(header.Imports.size(), 4u) << "the mesh, the document in C's place, A, the default";
	EXPECT_EQ(SortedIds(ResolveImports(registry, ModelGuid, header.Imports)), closure)
		<< "the closure is the Header's import table";

	for (uint32 record = 0u; record < registry.GetRecordCount(); ++record)
	{
		const SAssetId64 id { registry.GetIds()[record] };
		EXPECT_EQ(ClosureOf(registry, id), ClosureOf(catalog, id))
			<< FString::Format("{:016x} {}", id.Value, registry.GetDebugNameOf(record)).CStr();
	}
	std::vector<SAssetId64> fromC;
	registry.ForEachHardDependency(c, [&] (SAssetId64 Target, bool) { fromC.push_back(Target); });
	EXPECT_EQ(fromC, std::vector<SAssetId64> { IdOfGuid(DocumentGuid) }) << "C's own Remap edge, as in dev";
}

// The same with a chain of renames in the model's meta (what was A is B now, and what was B is C): the package pins both.
// Fails when: the cook follows a use to the material that has the id of its label.
TEST_F(CookModelTest, ACookedModelPinsTheMaterialsWhoseLabelsHaveTakenEachOthersIds)
{
	SGltfDesc desc = MakeClosureDesc();
	desc.Materials[0].Name = "B";
	desc.Materials[1].Name = "D";
	WriteGltf(ClosureRelative, desc);
	WriteMeta(
		ClosureRelative, ModelGuid,
		"SubAssets:\n  Renamed:\n    \"material:B\": \"material:A\"\n    \"material:C\": \"material:B\"\n");
	StartRegistry();
	const SAssetId64 model = IdOf(ClosurePath);
	const SCookResult result = Cook(MakeService(), "Кук");
	ASSERT_TRUE(result.bSucceeded) << DescribeProblems(result.Problems).CStr();
	CCookedRegistry registry;
	ASSERT_TRUE(Mount(registry, "Кук", ETarget::Win64_D3D12));
	const SGuid guid = *SGuid::Parse(ModelGuid);
	const auto idOf = [&guid] (FStringView Label) { return MakeAssetId64(SAssetId { guid, MakeSubId(Label) }); };
	const std::vector<SAssetId64> closure = ClosureOf(registry, model);
	EXPECT_EQ(
		closure,
		SortedIds({ idOf(FlatMeshLabel), idOf("material:A"), idOf("material:B"), idOf(DefaultMaterialLabel) }));
	const std::vector<std::vector<uint8>> chunks =
		ReadCookedChunks(registry, OutputOf("Кук", ETarget::Win64_D3D12) / "Content", model);
	ASSERT_EQ(chunks.size(), 1u);
	SCookedModel header;
	FString error;
	ASSERT_TRUE(ReadCookedModel(chunks[0], header, error)) << error.CStr();
	EXPECT_EQ(SortedIds(ResolveImports(registry, ModelGuid, header.Imports)), closure);
}

// The package's side of ModelClosure's manager case: over the mounted cooked registry (the test types at the indices of
// frt.Model, frt.Mesh and frt.Material; the model's text written from its cooked import table), a request of the model alone
// loads its mesh and materials first - at its Finalize every import names a Ready slot the model then holds (strict
// FindSlot: only what the load pinned through HARDDEPS) - and the remapped C and the NoBuild B never get a slot.
TEST_F(CookModelTest, AManagerRequestOfACookedModelPinsItsMeshAndMaterialsBeforeItsFinalize)
{
	WriteGltf(ClosureRelative, MakeClosureDesc());
	WriteMeta(
		ClosureRelative, ModelGuid,
		FString::Format("SubAssets:\n  Remap:\n    \"material:C\": {{ $asset: {} }}\n", DocumentGuid).View());
	WriteMaterialDocument(DocumentRelative, DocumentGuid);
	StartRegistry();
	{
		const SCookResult result = Cook(MakeService(), "Кук");
		ASSERT_TRUE(result.bSucceeded) << DescribeProblems(result.Problems).CStr();
		EndServices();
	}
	CCookedRegistry registry;
	ASSERT_TRUE(Mount(registry, "Кук", ETarget::Win64_D3D12));
	const SAssetId64 model = IdOf(ClosurePath);
	const std::vector<std::vector<uint8>> chunks =
		ReadCookedChunks(registry, OutputOf("Кук", ETarget::Win64_D3D12) / "Content", model);
	ASSERT_EQ(chunks.size(), 1u);
	SCookedModel header;
	FString error;
	ASSERT_TRUE(ReadCookedModel(chunks[0], header, error)) << error.CStr();
	const std::vector<SAssetId64> expected = SortedIds(ResolveImports(registry, ModelGuid, header.Imports));
	ASSERT_EQ(expected.size(), 4u);

	SCookedGltfTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	test::SStreamableWorldDesc desc;
	desc.Catalog = &registry;
	desc.AssetTypes = &types.Registry;
	desc.Name = "CookModelClosure";
	test::CStreamableTestWorld world(desc);
	world.AddChunks(model, { TestModelText(header.Imports) });
	for (uint32 record = 0u; record < registry.GetRecordCount(); ++record)
	{
		const SAssetId64 id { registry.GetIds()[record] };
		if (id != model)
		{
			world.AddChunks(id, { FString::Format("blob {:016x}", id.Value) });
		}
	}
	CStreamableHandle handle = world.Get().Request(std::span<const SAssetId64>(&model, 1u), ELoadPriority::High);
	ASSERT_TRUE(handle.WaitUntilComplete(10.0));
	EXPECT_FALSE(handle.HasFailures());
	const HAsset slot = handle.GetSlot(0u);
	ASSERT_EQ(world.StateOf(slot), EAssetState::Ready);
	EXPECT_EQ(types.Model.Finalizes, 1u);
	const test::STestModel& payload = *static_cast<const test::STestModel*>(assets::detail::GetPayload(slot));
	EXPECT_TRUE(payload.bDepsSettled) << "every import named a settled slot when the model finalized";
	std::vector<SAssetId64> deps;
	for (const HAsset dep : payload.Deps)
	{
		if (!dep.IsValid())
		{
			ADD_FAILURE() << "an import named no slot its load pinned";
			continue;
		}
		deps.push_back(world.Table.GetId64(dep));
		EXPECT_EQ(world.StateOf(dep), EAssetState::Ready);
		EXPECT_GE(world.CountOf(dep, ESlotCount::Private), 1u) << "the model holds what it imports (§8.7)";
	}
	EXPECT_EQ(SortedIds(std::move(deps)), expected) << "its mesh, A, the default and the document";
	EXPECT_EQ(types.Mesh.Finalizes, 1u);
	EXPECT_EQ(types.Material.Finalizes, 3u) << "A, the default and the document";
	EXPECT_FALSE(world.Table.Find(IdOf(SubPath(ClosurePath, "material:C").View())).IsValid())
		<< "the remapped material is never loaded";
	EXPECT_FALSE(world.Table.Find(IdOf(SubPath(ClosurePath, "material:B").View())).IsValid())
		<< "nor the one Assimp does not import";
	handle.Release();
	world.ShutDown();
	EXPECT_EQ(world.LeakedSlots, 0u);
}

// The tip's Remap rule in the package (S1 amendment cb455b2f): a SubAssets.Remap edge is Hard only where it replaces the
// model's use of a material Assimp imports. A Remap of its mesh:#flat (here to its own material A) or of the NoBuild B (to
// another document, cooked all the same) is Declared alone, which the Model builder never applies: no record of the cook
// holds its target as a hard dependency, the model's is still its mesh and the three materials it imports, and every record
// has the dev catalog's closure. A model with no material holds its mesh and Assimp's default.
TEST_F(CookModelTest, ARemapOfItsMeshOrOfAMaterialAssimpDoesNotImportPinsNothingInThePackageEither)
{
	WriteGltf(ClosureRelative, MakeClosureDesc());
	WriteMeta(
		ClosureRelative, ModelGuid,
		FString::Format(
			"SubAssets:\n  Remap:\n    \"mesh:#flat\": {{ $asset: {}, sub: \"material:A\" }}\n"
			"    \"material:B\": {{ $asset: {} }}\n",
			ModelGuid, OtherDocumentGuid).View());
	WriteMaterialDocument(OtherDocumentRelative, OtherDocumentGuid);
	SGltfDesc bare;
	bare.Meshes.push_back({ MakeQuad(0.0f, 1.0f, -1) });
	bare.BufferUri = "bare.bin";
	WriteGltf(BareRelative, bare);
	WriteMeta(BareRelative, BareGuid);
	StartRegistry();
	const SCookResult result = Cook(MakeService(), "Кук");
	ASSERT_TRUE(result.bSucceeded) << DescribeProblems(result.Problems).CStr();
	EXPECT_NE(FindAsset(result, SubPath(ClosurePath, FlatMeshLabel).View()), nullptr);
	EXPECT_NE(FindAsset(result, OtherDocumentPath), nullptr)
		<< "the document is cooked (AllIncluded), only nothing pins it";
	CCookedRegistry registry;
	ASSERT_TRUE(Mount(registry, "Кук", ETarget::Win64_D3D12));
	const CRegistryCatalog catalog(*Registry);
	const SAssetId64 model = IdOf(ClosurePath);
	const SAssetId64 mesh = IdOf(SubPath(ClosurePath, FlatMeshLabel).View());
	const SAssetId64 a = IdOf(SubPath(ClosurePath, "material:A").View());
	const std::vector<SAssetId64> closure = ClosureOf(registry, model);
	EXPECT_EQ(
		closure,
		SortedIds({
			mesh, IdOf(SubPath(ClosurePath, "material:C").View()), a,
			IdOf(SubPath(ClosurePath, DefaultMaterialLabel).View())
		}))
		<< "its mesh and the three materials it imports; never a Remap's target";
	const std::vector<std::vector<uint8>> chunks =
		ReadCookedChunks(registry, OutputOf("Кук", ETarget::Win64_D3D12) / "Content", model);
	ASSERT_EQ(chunks.size(), 1u);
	SCookedModel header;
	FString error;
	ASSERT_TRUE(ReadCookedModel(chunks[0], header, error)) << error.CStr();
	ASSERT_EQ(header.Imports.size(), 4u) << "the mesh, C, A, the default: neither Remap is applied";
	EXPECT_EQ(SortedIds(ResolveImports(registry, ModelGuid, header.Imports)), closure)
		<< "the closure is the Header's import table";
	EXPECT_TRUE(ClosureOf(registry, mesh).empty()) << "the mesh's Remap to A is Declared alone";

	const SAssetId64 bareModel = IdOf(BarePath);
	const std::vector<SAssetId64> bareClosure = ClosureOf(registry, bareModel);
	EXPECT_EQ(
		bareClosure,
		SortedIds(
			{ IdOf(SubPath(BarePath, FlatMeshLabel).View()), IdOf(SubPath(BarePath, DefaultMaterialLabel).View()) }));
	const std::vector<std::vector<uint8>> bareChunks =
		ReadCookedChunks(registry, OutputOf("Кук", ETarget::Win64_D3D12) / "Content", bareModel);
	ASSERT_EQ(bareChunks.size(), 1u);
	SCookedModel bareHeader;
	ASSERT_TRUE(ReadCookedModel(bareChunks[0], bareHeader, error)) << error.CStr();
	EXPECT_EQ(SortedIds(ResolveImports(registry, BareGuid, bareHeader.Imports)), bareClosure)
		<< "the mesh and Assimp's default";

	for (uint32 record = 0u; record < registry.GetRecordCount(); ++record)
	{
		const SAssetId64 id { registry.GetIds()[record] };
		const std::vector<SAssetId64> cooked = ClosureOf(registry, id);
		EXPECT_EQ(cooked, ClosureOf(catalog, id))
			<< FString::Format("{:016x} {}", id.Value, registry.GetDebugNameOf(record)).CStr();
		EXPECT_EQ(std::count(cooked.begin(), cooked.end(), IdOfGuid(OtherDocumentGuid)), 0)
			<< "nothing pins the Remap's target";
	}
}


// A model whose sub-assets' labels meet each other: two materials that differ only in case, a third beside one that nothing
// draws, one with a '#' in its name; and embedded images (a renamed material of a model does not build): two renamed in the
// meta, the second to a label that has a twin. Each text that names one of them, as "<file>#<label>" in each spelling of the
// file's path and of the label, resolves in the package to what it is in dev, or to nothing when that does not ship.
TEST_F(CookModelTest, EachLabelOfAModelResolvesInThePackageAsInDevAndLabelsThatDifferOnlyInCaseStopNoCook)
{
	SGltfDesc desc;
	AddMaterial(desc, "Metal", "Body", true);
	AddMaterial(desc, "metal", "Eyes", true);
	AddMaterial(desc, "Кора", "eyes", true);
	AddMaterial(desc, "Скло#1", {}, true);
	AddMaterial(desc, "КОРА", {}, false);
	WriteGltf(ModelRelative, desc);
	WriteMeta(
		ModelRelative, ModelGuid,
		"FormerPaths:\n  - /Project/Старі/Скеля.gltf\nSubAssets:\n  Renamed:\n    \"image:Body\": \"image:Skin\"\n"
		"    \"image:Eyes\": \"image:Iris\"\n");
	StartRegistry();
	SCookResult result;
	std::vector<FString> said;
	{
		const test::CLogCapture capture;
		result = Cook(MakeService(), "Кук");
		said = GetLabelLines(capture);
	}
	ASSERT_TRUE(result.bSucceeded) << DescribeProblems(result.Problems).CStr();
	EXPECT_EQ(
		said,
		std::vector<FString> {
			FString::Format(
				"the cook of {}: the package resolves image:eyes, material:Metal, material:metal, material:Кора only as "
				"written, and the renamed image:Eyes only by the label each had before, as other sub-assets of the file have or had these labels too, but for "
				"the case",
				ModelPath)
		})
		<< "one line for the file";

	CCookedRegistry package;
	ASSERT_TRUE(Mount(package, "Кук", ETarget::Win64_D3D12));
	const CRegistryCatalog dev(*Registry);
	uint32 answered = 0u;
	uint32 inDevAlone = 0u;
	for (const FStringView file : {
		FStringView(ModelPath), FStringView("/PROJECT/моделі/СКЕЛЯ 岩石.GLTF"), FStringView("/Project/Старі/Скеля.gltf")
	})
	{
		EXPECT_EQ(package.ResolvePath(file), std::optional<SAssetId64>(IdOfGuid(ModelGuid))) << FString(file).CStr();
		for (const FStringView label : {
			FStringView("material:Metal"), FStringView("material:metal"), FStringView("material:METAL"),
			FStringView("material:Кора"), FStringView("material:КОРА"), FStringView("material:кора"),
			FStringView("material:Скло#1"), FStringView("material:скло#1"), FStringView("material:Скло"),
			FStringView("material:#default"), FStringView("material:Нема"), FStringView("mesh:#flat"),
			FStringView("mesh:#FLAT"), FStringView("image:Body"), FStringView("image:body"), FStringView("image:Skin"),
			FStringView("image:skin"), FStringView("image:Eyes"), FStringView("image:eyes"), FStringView("image:EYES"),
			FStringView("image:Iris"), FStringView("Metal")
		})
		{
			const FString path = SubPath(file, label);
			const std::optional<SAssetId64> inDev = dev.ResolvePath(path);
			const std::optional<SAssetId64> inPackage = package.ResolvePath(path);
			if (label == "image:Eyes")
			{
				EXPECT_EQ(inDev, std::optional<SAssetId64>(IdOfGuid(ModelGuid, "image:Iris"))) << path.CStr();
				EXPECT_FALSE(inPackage.has_value()) << path.CStr() << ": never its twin; the log says so";
				++inDevAlone;
				continue;
			}
			const bool bShips = inDev && package.FindRecord(*inDev).has_value();
			EXPECT_EQ(inPackage, bShips ? inDev : std::nullopt) << path.CStr();
			answered += inPackage ? 1u : 0u;
			inDevAlone += inDev && !bShips ? 1u : 0u;
		}
	}
	EXPECT_EQ(answered, 3u * 13u)
		<< "Metal, metal, Кора, Скло#1 twice, the default material, the mesh twice, Body twice, Skin, eyes, Iris: each in three paths";
	EXPECT_EQ(inDevAlone, 3u * 2u) << "КОРА, which nothing draws, and Eyes";
	// What dev finds, so that the comparison compares something.
	EXPECT_EQ(
		dev.ResolvePath(SubPath(ModelPath, "material:Metal")),
		std::optional<SAssetId64>(IdOfGuid(ModelGuid, "material:Metal")));
	EXPECT_EQ(
		dev.ResolvePath(SubPath(ModelPath, "material:metal")),
		std::optional<SAssetId64>(IdOfGuid(ModelGuid, "material:metal")));
	EXPECT_FALSE(dev.ResolvePath(SubPath(ModelPath, "material:METAL")).has_value()) << "two match it";
	EXPECT_EQ(dev.ResolvePath(SubPath(ModelPath, "image:Skin")), dev.ResolvePath(SubPath(ModelPath, "image:Body")));
}

// Renames in a meta that follow each other: the image Щит was renamed Меч, and then Старий was renamed Щит, each keeping its id.
// So the label image:Щит gives the id of Меч; and the label image:Лук that of Тин, where nothing draws Лук, so that it does not
// ship. An id is that of the image that has it, whatever a label gives, in dev and in the package, and no reason to stop the cook.
TEST_F(CookModelTest, AnImageThatHasTheIdOfAnothersLabelStopsNoCookAndEachLabelAndIdOfBothAnswersAsInDev)
{
	SGltfDesc desc;
	AddMaterial(desc, "А", "Щит", true);
	AddMaterial(desc, "Б", "Меч", true);
	AddMaterial(desc, "В", "Тин", true);
	AddMaterial(desc, "Г", "Лук", false);
	WriteGltf(ModelRelative, desc);
	WriteMeta(
		ModelRelative, ModelGuid,
		"SubAssets:\n  Renamed:\n    \"image:Щит\": \"image:Старий\"\n    \"image:Меч\": \"image:Щит\"\n"
		"    \"image:Лук\": \"image:Стріла\"\n    \"image:Тин\": \"image:Лук\"\n");
	StartRegistry();
	const SCookResult result = Cook(MakeService(), "Кук");
	ASSERT_TRUE(result.bSucceeded) << DescribeProblems(result.Problems).CStr();
	CCookedRegistry package;
	ASSERT_TRUE(Mount(package, "Кук", ETarget::Win64_D3D12));
	const CRegistryCatalog dev(*Registry);
	// Each label, and the label whose id it leads to: as a path, and as the id it gives. No asset has the id that another spelling
	// of a label gives (bHasId false).
	struct SCase
	{
		FStringView Label;
		FStringView Id;
		bool bShips;
		bool bHasId;
	};
	for (const SCase& test : {
		SCase { "image:Щит", "image:Щит", true, true },
		{ "image:щит", "image:Старий", true, false },
		{ "image:Меч", "image:Щит", true, true },
		{ "image:МЕЧ", "image:Щит", true, false },
		{ "image:Старий", "image:Старий", true, true },
		{ "image:Тин", "image:Лук", true, true },
		{ "image:Лук", "image:Лук", true, true },
		{ "image:лук", "image:Стріла", false, false },
		{ "image:Стріла", "image:Стріла", false, true }
	})
	{
		const FString label(test.Label);
		const SAssetId64 id = IdOfGuid(ModelGuid, test.Id);
		const FString path = SubPath(ModelPath, test.Label);
		EXPECT_EQ(package.FindRecord(id).has_value(), test.bShips) << label.CStr();
		EXPECT_EQ(dev.ResolvePath(path), std::optional<SAssetId64>(id)) << label.CStr();
		EXPECT_EQ(package.ResolvePath(path), test.bShips ? std::optional<SAssetId64>(id) : std::nullopt)
			<< label.CStr();
		EXPECT_EQ(dev.ResolveAlias(IdOfGuid(ModelGuid, test.Label)), test.bHasId ? id : SAssetId64 {}) << label.CStr();
		EXPECT_EQ(
			package.ResolveAlias(IdOfGuid(ModelGuid, test.Label)), test.bHasId && test.bShips ? id : SAssetId64 {})
			<< label.CStr();
	}
}

// An image that nothing draws, and which was called кут before its meta renamed it Дах, beside one called Кут. Дах does not
// ship: what leads to it in dev leads nowhere in the package, neither to its id, which has no record, nor to Кут, which the
// text image:кут names too when the case does not count.
TEST_F(CookModelTest, WhatLeadsToARenamedImageThatDoesNotShipLeadsNowhereInThePackage)
{
	SGltfDesc desc;
	AddMaterial(desc, "А", "Кут", true);
	AddMaterial(desc, "Б", "Дах", false);
	WriteGltf(ModelRelative, desc);
	WriteMeta(ModelRelative, ModelGuid, "SubAssets:\n  Renamed:\n    \"image:Дах\": \"image:кут\"\n");
	StartRegistry();
	SCookResult result;
	std::vector<FString> said;
	{
		const test::CLogCapture capture;
		result = Cook(MakeService(), "Кук");
		said = GetLabelLines(capture);
	}
	ASSERT_TRUE(result.bSucceeded) << DescribeProblems(result.Problems).CStr();
	CCookedRegistry package;
	ASSERT_TRUE(Mount(package, "Кук", ETarget::Win64_D3D12));
	const CRegistryCatalog dev(*Registry);
	const SAssetId64 corner = IdOfGuid(ModelGuid, "image:Кут");
	const SAssetId64 roof = IdOfGuid(ModelGuid, "image:кут");
	ASSERT_TRUE(package.FindRecord(corner).has_value());
	ASSERT_FALSE(package.FindRecord(roof).has_value());
	for (const FStringView label : { FStringView("image:Дах"), FStringView("image:кут") })
	{
		EXPECT_EQ(dev.ResolveAlias(IdOfGuid(ModelGuid, label)), roof) << FString(label).CStr();
		EXPECT_FALSE(package.ResolveAlias(IdOfGuid(ModelGuid, label)).IsValid()) << FString(label).CStr();
		EXPECT_EQ(dev.ResolvePath(SubPath(ModelPath, label)), std::optional<SAssetId64>(roof)) << FString(label).CStr();
		EXPECT_FALSE(package.ResolvePath(SubPath(ModelPath, label)).has_value()) << FString(label).CStr();
	}
	EXPECT_EQ(dev.ResolvePath(SubPath(ModelPath, "image:Кут")), std::optional<SAssetId64>(corner));
	EXPECT_EQ(package.ResolvePath(SubPath(ModelPath, "image:Кут")), std::optional<SAssetId64>(corner));
	// The package keeps no text that differs only in case from one that is Дах's, so it does not tell this one from that.
	EXPECT_EQ(dev.ResolvePath(SubPath(ModelPath, "image:КУТ")), std::optional<SAssetId64>(corner));
	EXPECT_FALSE(package.ResolvePath(SubPath(ModelPath, "image:КУТ")).has_value());
	EXPECT_EQ(
		said,
		std::vector<FString> {
			FString::Format(
				"the cook of {}: the package resolves image:Кут only as written, as other sub-assets of the "
				"file have or had these labels too, but for the case",
				ModelPath)
		});
}


namespace
{
// FRT_USER_DATA_DIR and FRT_DDC_DIR pointed into Dir for the AssetTool runs, and on any exit put back as they were, with Dir
// removed (as CookVerbTest's environment does).
class CScopedCookModelEnvironment
{
public:
	explicit CScopedCookModelEnvironment (std::filesystem::path InDir)
		: Dir(std::move(InDir))
		, PreviousUserData(platform::GetEnvironmentPath("FRT_USER_DATA_DIR"))
		, PreviousDdc(platform::GetEnvironmentPath("FRT_DDC_DIR"))
	{}

	~CScopedCookModelEnvironment ()
	{
		platform::SetEnvironmentPath("FRT_USER_DATA_DIR", PreviousUserData);
		platform::SetEnvironmentPath("FRT_DDC_DIR", PreviousDdc);
		(void)platform::RemoveTree(Dir);
	}

	CScopedCookModelEnvironment (const CScopedCookModelEnvironment&) = delete;
	CScopedCookModelEnvironment& operator= (const CScopedCookModelEnvironment&) = delete;

	[[nodiscard]] bool Set (const std::filesystem::path& UserData, const std::filesystem::path& Ddc) const
	{
		return platform::SetEnvironmentPath("FRT_USER_DATA_DIR", UserData)
			&& platform::SetEnvironmentPath("FRT_DDC_DIR", Ddc);
	}

private:
	std::filesystem::path Dir;
	std::filesystem::path PreviousUserData;
	std::filesystem::path PreviousDdc;
};
}


// The verbs over a project with Duck: the cook summary's translated and imports, dump asset of the mesh and of the model,
// size --ddc's Mesh, Model and Intermediate rows, and cook --verify's chunk check over every chunk (the counts exact). The
// target is this configuration's own (an AssetTool of the same suffix cooks for it by default): for Win64-Headless the mesh
// has no RT stream and the image is excluded.
TEST(CookModelVerbTest, CookDumpAndSizePrintAModelItsMeshAndTheTranslateStep)
{
#if FRT_BUILD_RELEASE
	GTEST_SKIP() << "Release builds no AssetTool";
#else
	const FString stem = FString::FromPath(platform::GetExecutablePath().stem());
	constexpr FStringLiteral prefix = "Core-Test";
	const FString suffix(stem.View().RightChop(stem.StartsWith(prefix) ? prefix.Len() : stem.Len()));
	const std::filesystem::path exe =
		platform::GetExecutablePath().parent_path() / ("AssetTool" + suffix + ".exe").ToPath();
	ASSERT_TRUE(std::filesystem::exists(exe)) << FString::FromPath(exe).CStr();
	const std::optional<SKernelGoldenLine> golden = FindDuckGolden();
	ASSERT_TRUE(golden.has_value());
	const std::filesystem::path dir = std::filesystem::temp_directory_path()
		/ FString::Format("FRT Модель AssetTool 模型 {}", platform::GetCurrentProcessId()).ToPath();
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	const CScopedCookModelEnvironment environment(dir);
	const std::filesystem::path project = dir / FStringView("Гра 游戏").ToPath();
	const std::filesystem::path projectFile = project / "CookModel.frtproject";
	ASSERT_TRUE(platform::WriteFileText(
		projectFile,
		FString::Format("[Project]\nName=CookModel\nEngine={}\n", FString::FromPath(paths::GetEngineDir()))));
	test::meta::WriteCurrentMigrations(project);
	ASSERT_TRUE(platform::WriteFileText(project / "Config" / "Assets.yml", "FormatVersion: 1\n"));
	for (const FStringView file : DuckFiles)
	{
		const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(
			paths::GetEngineDir() / "Templates" / "Demo" / "Content" / "Models" / "Duck" / file.ToPath());
		ASSERT_TRUE(bytes.has_value()) << FString(file).CStr();
		ASSERT_TRUE(platform::WriteFileBytes(project / "Content" / DuckFolder.ToPath() / file.ToPath(), *bytes));
	}
	ASSERT_TRUE(environment.Set(dir / "UserData", dir / FStringView("Кеш DDC").ToPath()));
	const ETarget target = GetCurrentTarget();
	const bool bRhi = FStringView(GetTargetDesc(target).Rhi) != "None";
	const FString projectOption = "-Project=" + FString::FromPath(projectFile);
	const auto run = [&] (std::vector<FString> Arguments)
	{
		Arguments.push_back(projectOption);
		test::SProcessResult result = test::RunProcess(exe, Arguments, project, std::chrono::seconds(180));
		result.Output = result.Output.Replace("\r\n", "\n");
		return result;
	};

	// cook from the empty DDC: Duck translated and imported once; then warm: nothing.
	const test::SProcessResult cook = run({ "cook" });
	ASSERT_EQ(cook.ExitCode, 0) << cook.Output.CStr() << cook.Errors.CStr();
	EXPECT_TRUE(cook.Output.Contains(
		bRhi
			? FStringView("; translated 1, imports 1; 0 excluded; ")
			: FStringView("; translated 1, imports 1; 1 excluded; ")))
		<< "without an RHI its image is excluded: " << cook.Output.CStr();
	const test::SProcessResult warm = run({ "cook", "--json" });
	ASSERT_EQ(warm.ExitCode, 0) << warm.Output.CStr() << warm.Errors.CStr();
	EXPECT_TRUE(warm.Output.Contains("\"built\":0,")) << warm.Output.CStr();
	EXPECT_TRUE(warm.Output.Contains("\"translated\":0,\"imports\":0,")) << warm.Output.CStr();

	// dump asset of the mesh: its counts, layouts, bounds, section table and streams, each chunk's raw hash the golden's.
	const FString meshPath = SubPath(DuckPath, FlatMeshLabel);
	const test::SProcessResult mesh = run({ "dump", "asset", meshPath });
	EXPECT_EQ(mesh.ExitCode, 0) << mesh.Output.CStr() << mesh.Errors.CStr();
	EXPECT_TRUE(mesh.Output.Contains(
		bRhi
			? FStringView(
				"\n    mesh: 2399 vertices, 12636 indices, 1 section(s), vertex layout Vertex72, RT layout Rt28, flags 00000001\n")
			: FStringView(
				"\n    mesh: 2399 vertices, 12636 indices, 1 section(s), vertex layout Vertex72, RT layout None, flags 00000000\n")))
		<< mesh.Output.CStr();
	// Duck's bounds and its one section (area, centroid, bounds) whole, as the runtime's code computes them (the in-process
	// Duck case proves the Header's section bytes are MeshKernel-Demo.txt's sec and stats); the floats' shortest text, the
	// bounds' bits too. No target facet: a Win64-Headless cook's are the same.
	EXPECT_TRUE(mesh.Output.Contains(
		"\n    mesh bounds: min -0.692985 0.099293694 -0.61328197, max 0.96179897 1.6396999 0.539252 (bits bf316777 "
		"3dcb5a7e bf1d000c 3f763875 3fd1e1b0 3f0a0c6b)\n"))
		<< mesh.Output.CStr();
	EXPECT_TRUE(mesh.Output.Contains(
		"\n    mesh section 0: indices 0 +12636, vertices 0 +2399, material 0, area 7.023517, centroid 0.17203863 "
		"0.7268048 -0.044209536, bounds -0.692985 0.099293694 -0.61328197 .. 0.96179897 1.6396999 0.539252\n"))
		<< mesh.Output.CStr();
	EXPECT_TRUE(mesh.Output.Contains("\n    mesh stream Vertices: chunk 1, 172728 raw bytes (2399 x 72)\n"))
		<< mesh.Output.CStr();
	EXPECT_TRUE(mesh.Output.Contains("\n    mesh stream Indices: chunk 2, 50544 raw bytes (12636 x 4)\n"))
		<< mesh.Output.CStr();
	EXPECT_TRUE(mesh.Output.Contains(
		bRhi
			? FStringView("\n    mesh stream RtVertices: chunk 3, 67172 raw bytes (2399 x 28)\n")
			: FStringView("\n    mesh stream RtVertices: none (no RT stream: its target has no RHI)\n")))
		<< mesh.Output.CStr();
	EXPECT_TRUE(mesh.Output.Contains(
		FString::Format(" 172728 raw, hash {} (matches)\n", ContentsHash(golden->Contents.View(), "vb")).View()))
		<< "the Vertices chunk is the golden's vb: " << mesh.Output.CStr();
	EXPECT_TRUE(mesh.Output.Contains(
		FString::Format(" 50544 raw, hash {} (matches)\n", ContentsHash(golden->Contents.View(), "ib")).View()))
		<< "the Indices chunk is the golden's ib: " << mesh.Output.CStr();
	EXPECT_EQ(
		mesh.Output.Contains(
			FString::Format(" 67172 raw, hash {} (matches)\n", ContentsHash(golden->Contents.View(), "rt")).View()),
		bRhi)
		<< "the RtVertices chunk is the golden's rt: " << mesh.Output.CStr();

	// dump asset of the model: its imports in order (one block: the mesh, then the materials in Assimp's order, since C9 each
	// remapped label's document in its place), each named by the registry.
	const test::SProcessResult model = run({ "dump", "asset", FString(DuckPath) });
	EXPECT_EQ(model.ExitCode, 0) << model.Output.CStr() << model.Errors.CStr();
	EXPECT_TRUE(model.Output.Contains(
		FString::Format(
			"\n    model: mesh import 0, 2 material(s), 0 node(s)\n    model mesh: import 0 = {}\n"
			"    model material 0: import 1 = {}\n    model material 1: import 2 = {}\n",
			meshPath, DuckDocumentPath, DuckDefaultDocumentPath).View()))
		<< model.Output.CStr();

	// size: the cook report's per-type totals hold the model and its mesh.
	const FStringView targetName = GetTargetDesc(target).Name;
	const test::SProcessResult size = run({ "size", "--json" });
	EXPECT_EQ(size.ExitCode, 0) << size.Output.CStr() << size.Errors.CStr();
	EXPECT_TRUE(size.Output.Contains(
		FString::Format("{{\"kind\":\"type\",\"target\":\"{}\",\"assetType\":\"frt.Mesh\",\"assets\":1,", targetName)
			.View()))
		<< size.Output.CStr();
	EXPECT_TRUE(size.Output.Contains(
		FString::Format("{{\"kind\":\"type\",\"target\":\"{}\",\"assetType\":\"frt.Model\",\"assets\":1,", targetName)
			.View()))
		<< size.Output.CStr();

	// size --ddc: the mesh's values (Header and its streams), the model's Header, and the Translate step's intermediate in
	// the Intermediate bucket, each once.
	const test::SProcessResult ddc = run({ "size", "--ddc", "--json" });
	EXPECT_EQ(ddc.ExitCode, 0) << ddc.Output.CStr() << ddc.Errors.CStr();
	EXPECT_TRUE(ddc.Output.Contains("{\"kind\":\"ddcType\",\"assetType\":\"Intermediate\",\"values\":1,"))
		<< ddc.Output.CStr();
	EXPECT_TRUE(ddc.Output.Contains("{\"kind\":\"ddcType\",\"assetType\":\"frt.Model\",\"values\":1,"))
		<< ddc.Output.CStr();
	EXPECT_TRUE(ddc.Output.Contains(
		bRhi
			? FStringView("{\"kind\":\"ddcType\",\"assetType\":\"frt.Mesh\",\"values\":4,")
			: FStringView("{\"kind\":\"ddcType\",\"assetType\":\"frt.Mesh\",\"values\":3,")))
		<< ddc.Output.CStr();

	// cook --verify: byte-identical cooks, and every chunk of every cooked asset of the first - the mesh's streams among them -
	// is its DDC value's bytes; the counts are the cook report's exactly.
	const std::optional<FString> reportText = platform::ReadFileText(
		GetCookedDir(project, target) / "Metadata" / CookReportFileName.ToPath(), ETextFileEncoding::Raw);
	ASSERT_TRUE(reportText.has_value());
	SCookReport report;
	ASSERT_TRUE(ReadCookReport(reportText->View(), report));
	uint64 chunks = 0u;
	for (const SCookReportAsset& asset : report.Assets)
	{
		chunks += asset.Chunks;
		if (asset.Path == meshPath)
		{
			EXPECT_EQ(asset.Chunks, bRhi ? 4u : 3u) << "the mesh's chunks are among those checked";
		}
	}
	const test::SProcessResult verify = run({ "cook", "--verify", "--json" });
	EXPECT_EQ(verify.ExitCode, 0) << verify.Output.CStr() << verify.Errors.CStr();
	EXPECT_TRUE(verify.Output.Contains("\"kind\":\"verify\"") && verify.Output.Contains("\"differences\":0"))
		<< verify.Output.CStr();
	EXPECT_TRUE(verify.Output.Contains(
		FString::Format("\"assetsChecked\":{},\"chunksChecked\":{},", report.Assets.size(), chunks).View()))
		<< verify.Output.CStr();
	// Each of its two cooks from an empty DDC translated and imported Duck exactly once (decision 38; what V9's nightly
	// checks per cook).
	EXPECT_TRUE(
		verify.Output.Contains("\"cooks\":[{\"translated\":1,\"imports\":1},{\"translated\":1,\"imports\":1}],"))
		<< verify.Output.CStr();

	// build --determinism-check from the command line reaches the model's sub-assets through a query (the default, every
	// asset record, holds no sub-asset): type:Mesh names Duck's mesh:#flat, built twice with its Translate step (2 checks), and
	// its glTF-native mesh, which nothing builds (skipped).
	const test::SProcessResult determinism = run({ "build", "--determinism-check", "--json", "type:Mesh" });
	EXPECT_EQ(determinism.ExitCode, 0) << determinism.Output.CStr() << determinism.Errors.CStr();
	EXPECT_TRUE(determinism.Output.Contains("\"failed\":0,\"skipped\":1,\"checked\":2,\"differed\":0,"))
		<< determinism.Output.CStr();

	// size --ddc after the model's file is gone: its Translate step's value, which BuildState still points at, stays under
	// Intermediate (known by the step's builder, though the registry has no record of the model any more), and the model's
	// own steps count under "(no record)".
	std::filesystem::remove(project / "Content" / DuckFolder.ToPath() / "Duck.gltf", ec);
	std::filesystem::remove(project / "Content" / DuckFolder.ToPath() / "Duck.gltf.meta", ec);
	const test::SProcessResult gone = run({ "size", "--ddc", "--json" });
	EXPECT_EQ(gone.ExitCode, 0) << gone.Output.CStr() << gone.Errors.CStr();
	EXPECT_TRUE(gone.Output.Contains("{\"kind\":\"ddcType\",\"assetType\":\"Intermediate\",\"values\":1,"))
		<< gone.Output.CStr();
	EXPECT_TRUE(gone.Output.Contains("{\"kind\":\"ddcType\",\"assetType\":\"(no record)\",")) << gone.Output.CStr();
	EXPECT_FALSE(gone.Output.Contains("\"assetType\":\"frt.Model\"")) << gone.Output.CStr();
#endif
}
