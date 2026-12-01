// Materials in the cook (Assets/Cook/Cooker.h, Assets/Catalog/CookedRegistry.h; AssetManager-Design §5.10, §11.1-§11.3;
// M7 decisions 11, 35 and the stage-1 orchestrator's decision 3, M8 decisions 11, 29; pieces I7, I8), over a scratch project
// with non-ASCII paths, a DDC of its own (never the machine's) and frt.Material documents that reference textures. Dev
// builds only: the cooker drives the build service and the Material builder. Invariants:
// - a material is cooked: one chunk file (its Header, the Material builder's container: the present mask, then the
//   stream, importing its textures), a record of frt.Material, and its file in CookedSources.txt; from M8 its textures
//   are cooked too (every included texture: one nothing imports as well), each a record with its chunks that the
//   material's imports name, its image in CookedSources.txt, and no texture has a raw record (M7 had them raw);
// - raw records keep their test on a kind still copied raw (M8 decision 11: input maps until M10, imported by a
//   CookMaterialTest.Controls data asset's TSoftAssetRef): CookReport.json lists each `raw` with the data asset and field
//   that reference it, CookedSources.txt never names it, and each has a raw record in AssetRegistry.bin: no chunk, its
//   mount path in NAMES (FindRawMountPath) and its own PATHS entry; a map two data assets import has one raw record, and a
//   map nothing cooked imports has none; a raw record's path whose hash another path of the cook has is COOK002, as a
//   cooked record's is;
// - a child process that mounts the cook (no cooking state of its own; the cook is for this build's target, so a
//   *-Headless Core-Test mounts it too) answers FindRawMountPath and ResolvePath for the raw records as the cooking
//   process wrote them, and answers no raw path for a cooked data asset;
// - a material whose build fails fails the cook with BUILD001 and the step's failure text, whether the Material builder
//   failed (a `base:` that names nothing, and since M8 a `base:` naming a texture, whose built header it refuses: M8
//   decision 47) or the scheduler failed the step without running it (a cycle of two material bases - "cycle: <keys>" on
//   one, "its input '<key>' failed" on the other); --keep-going lists every one, without it the
//   first ends the cook, and either way nothing moves into place; once the bases are fixed the same materials cook;
// - an frt.Material record whose importer names no build for it (a `.frtmat.yml` once C7d has Material.Legacy name none:
//   MIG002, a warning) fails no cook: it is excluded, the report saying why, and nothing of it is cooked (decisions 20, 35);
// - two cooks with materials, each from an empty DDC of its own and with no BuildState, are byte-identical (`cook --verify`
//   at unit level), and a warm cook over one of those DDCs builds nothing and writes the same bytes.
// Each case scans a project of a few files and cooks it once or twice: 0.2-0.5 s each in Development.
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Reflect/ScopedTestTypes.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRef.h"
#include "Assets/AssetRegistry.h"
#include "Assets/ByteStream.h"
#include "Assets/Catalog/CookedRegistry.h"
#include "Assets/Cook/CookReport.h"
#include "Assets/Cook/Cooker.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Types/CookedContainer.h"
#include "BuildConfig.h"
#include "Graphics/Render/MaterialData.h"
#include "Hash/Compression.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;


namespace cookmaterialtest
{
// Core's frt.InputActionMap as a reference target (declared, never described: Core registers the type), as TestGame's
// SInputActionMapTarget names it.
struct SInputMapTarget {};

// A data asset that references input maps, a kind the packager copies raw until M10: what keeps raw records under test
// once textures are cooked (M8 decision 11; raw copies go in M12).
struct SControls
{
	assets::TSoftAssetRef<SInputMapTarget> Map;
	assets::TSoftAssetRef<SInputMapTarget> Fallback;
};
}

FRT_DECLARE_TYPE(cookmaterialtest::SInputMapTarget, "frt.InputActionMap");
FRT_DECLARE_TYPE(cookmaterialtest::SControls, "CookMaterialTest.Controls");

FRT_REFLECT_STRUCT(cookmaterialtest::SControls, meta::DataAsset)
	FRT_FIELD(Map)
	FRT_FIELD(Fallback)
FRT_REFLECT_END()


namespace
{
constexpr const char* RockTextureGuid = "0a1b2c3d4e5f4a6b8c7d9e0f1a2b3c4d";
constexpr const char* MossTextureGuid = "1b2c3d4e5f6a4b7c9d8e0f1a2b3c4d5e";
constexpr const char* UnusedTextureGuid = "2c3d4e5f6a7b4c8d8e9f1a2b3c4d5e6f";
constexpr const char* RockMaterialGuid = "3d4e5f6a7b8c4d9e9f0a2b3c4d5e6f7a";
constexpr const char* MossMaterialGuid = "4e5f6a7b8c9d4e0f8a1b3c4d5e6f7a8b";
constexpr const char* CycleXGuid = "5f6a7b8c9d0e4f1a9b2c4d5e6f7a8b9c";
constexpr const char* CycleYGuid = "6a7b8c9d0e1f4a2b8c3d5e6f7a8b9c0d";
constexpr const char* NothingGuid = "7b8c9d0e1f2a4b3c9d4e6f7a8b9c0d1e";
constexpr const char* AbsentGuid = "8c9d0e1f2a3b4c4d8e5f7a8b9c0d1e2f";
constexpr const char* OnTextureGuid = "9d0e1f2a3b4c4d5e9f6a8b9c0d1e2f3a";
constexpr const char* GoodGuid = "0e1f2a3b4c5d4e6f8a7b9c0d1e2f3a4b";
constexpr const char* StrayGuid = "1f2a3b4c5d6e4f7a9b8c0d1e2f3a4b5c";

constexpr const char* PilotMapGuid = "2a3b4c5d6e7f4a8b9c0d1e2f3a4b5c6d";
constexpr const char* EditorMapGuid = "3b4c5d6e7f8a4b9c8d1e2f3a4b5c6d7e";
constexpr const char* UnusedMapGuid = "4c5d6e7f8a9b4c0d9e2f3a4b5c6d7e8f";
constexpr const char* PilotControlsGuid = "5d6e7f8a9b0c4d1e8f3a4b5c6d7e8f9a";
constexpr const char* EditorControlsGuid = "6e7f8a9b0c1d4e2f9a4b5c6d7e8f9a0b";

constexpr FStringLiteral RockTexturePath = "/Project/Текстури/Камінь.png";
constexpr FStringLiteral MossTexturePath = "/Project/Текстури/Мох 苔藓.png";
constexpr FStringLiteral UnusedTexturePath = "/Project/Текстури/Зайва.png";
constexpr FStringLiteral RockMaterialPath = "/Project/Матеріали/Камінь.frt";
constexpr FStringLiteral MossMaterialPath = "/Project/Матеріали/Мох.frt";
constexpr FStringLiteral StrayPath = "/Project/Матеріали/Залишок.cooknobuild";
constexpr FStringLiteral PilotMapPath = "/Project/Input/IAM_Пілот 飞行员.frtinputmap";
constexpr FStringLiteral EditorMapPath = "/Project/Input/IAM_Редактор.frtinputmap";
constexpr FStringLiteral UnusedMapPath = "/Project/Input/IAM_Зайва.frtinputmap";
constexpr FStringLiteral PilotControlsPath = "/Project/Керування/Пілот.frt";
constexpr FStringLiteral EditorControlsPath = "/Project/Керування/Редактор.frt";

// A game importer that records an frt.Material and names no build for it (IAssetImporter::GetBuilds' default): a
// `.frtmat.yml` once C7d has Material.Legacy name none, which a root whose ledger records documents.material reports as
// MIG002 (M7 decisions 20 and 35). Registered for the test that uses it, and gone with it.
class CScopedNoBuildMaterialImporter final : public IAssetImporter
{
public:
	CScopedNoBuildMaterialImporter ()
	{
		Desc.Name = "Test.CookNoBuildMaterial";
		Desc.Extensions = Extensions;
		Desc.AnalyzeVersion = SGuid::Parse("8e4b2f0a6c1d4e93b7a5c9d1e3f5a7b9").value_or(SGuid {});
		Desc.MainType = EAssetTypeIndex::Material;
		Desc.bAvailable = true;
		reflect::SRegisterContext context;
		context.ModuleName = "Core-Test.CookMaterial";
		for (uint8& byte : context.CodeStamp.Bytes)
		{
			byte = 0xC7u;
		}
		bRegistered = RegisterGameImporter(*this, context);
	}

	~CScopedNoBuildMaterialImporter () override { (void)UnregisterGameImporter(*this); }

	CScopedNoBuildMaterialImporter (const CScopedNoBuildMaterialImporter&) = delete;
	CScopedNoBuildMaterialImporter& operator= (const CScopedNoBuildMaterialImporter&) = delete;

	const SImporterDesc& GetInfo () const noexcept override { return Desc; }
	bool Analyze (const SAnalyzeInput&, const SResolvedSettings&, SAnalyzeResult&) const override { return true; }

	bool bRegistered = false;

private:
	static constexpr FStringLiteral Extensions[] = { ".cooknobuild" };
	SImporterDesc Desc {};
};

SGuid MakeGuid (const char* Text)
{
	return SGuid::Parse(Text).value_or(SGuid {});
}

SAssetId64 IdOfGuid (const char* Guid)
{
	return MakeAssetId64(SAssetId { MakeGuid(Guid), 0u });
}

// A 4x4 RGBA PNG stb_image decodes (one IDAT of stored deflate blocks, the CRCs and the Adler-32 written): the Texture
// importer's input, which the Texture builder builds since M8, so every texture here decodes or its own step would fail.
// Seed changes the texels, so two textures are two values.
std::vector<uint8> MakePng (uint8 Seed = 0u)
{
	constexpr uint32 Side = 4u;
	std::vector<uint8> raw;
	for (uint32 y = 0u; y < Side; ++y)
	{
		raw.push_back(0u);   // filter: none
		for (uint32 x = 0u; x < Side; ++x)
		{
			raw.insert(raw.end(), { uint8(40u * x + Seed), uint8(60u * y), 200u, 255u });
		}
	}
	uint32 a = 1u;
	uint32 b = 0u;
	for (const uint8 byte : raw)
	{
		a = (a + byte) % 65521u;
		b = (b + a) % 65521u;
	}
	std::vector<uint8> zlib = { 0x78, 0x01, 0x01, uint8(raw.size()), uint8(raw.size() >> 8u), uint8(~raw.size()), uint8(~raw.size() >> 8u) };
	zlib.insert(zlib.end(), raw.begin(), raw.end());
	const uint32 adler = (b << 16u) | a;
	zlib.insert(zlib.end(), { uint8(adler >> 24u), uint8(adler >> 16u), uint8(adler >> 8u), uint8(adler) });
	std::vector<uint8> png = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
	const auto u32 = [&] (uint32 Value) { png.insert(png.end(), { uint8(Value >> 24u), uint8(Value >> 16u), uint8(Value >> 8u), uint8(Value) }); };
	const auto chunk = [&] (const char* Type, std::span<const uint8> Data)
	{
		u32(static_cast<uint32>(Data.size()));
		const size_t typeAt = png.size();
		png.insert(png.end(), Type, Type + 4);
		png.insert(png.end(), Data.begin(), Data.end());
		uint32 crc = 0xFFFFFFFFu;
		for (size_t i = typeAt; i < png.size(); ++i)
		{
			crc ^= png[i];
			for (uint32 bit = 0u; bit < 8u; ++bit)
			{
				crc = (crc >> 1u) ^ (0xEDB88320u & (0u - (crc & 1u)));
			}
		}
		u32(~crc);
	};
	const uint8 header[] = { 0, 0, 0, Side, 0, 0, 0, Side, 8u, 6u, 0u, 0u, 0u };
	chunk("IHDR", header);
	chunk("IDAT", zlib);
	chunk("IEND", {});
	return png;
}

// An asset reference as a document writes it: the GUID and the path hint.
FString ReferenceTo (const char* Guid, FStringView Path)
{
	return FString::Format("{{ $asset: {}, path: {} }}", Guid, Path);
}

// A texture reference, as a material document writes it.
FString TextureRef (const char* Guid, FStringView Path)
{
	return ReferenceTo(Guid, Path);
}

FString MaterialDocument (FStringView Body)
{
	return FString::Format("$type: frt.Material\n$version: 4\n{}", Body);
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
			files.push_back(FString(platform::GetRelativePath(it->path(), Root).value_or(FString())).Replace("\\", "/"));
		}
	}
	std::sort(files.begin(), files.end(), [] (const FString& A, const FString& B) { return binary::CompareBytes(A.View(), B.View()) < 0; });
	return files;
}

// The two directories hold the same files with the same bytes; the first difference named.
::testing::AssertionResult SameFiles (const std::filesystem::path& A, const std::filesystem::path& B)
{
	const std::vector<FString> files = ListFiles(A);
	if (files != ListFiles(B))
	{
		return ::testing::AssertionFailure() << "the file lists differ: " << files.size() << " and " << ListFiles(B).size() << " files";
	}
	if (files.empty())
	{
		return ::testing::AssertionFailure() << "no file in " << FString::FromPath(A).CStr();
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

FString DescribeProblems (std::span<const SDiagnostic> Problems)
{
	FString text;
	for (const SDiagnostic& problem : Problems)
	{
		text.AppendFormat("\n  [{}] {} {}: {}", FormatDiagnosticCode(problem.Code), problem.Subject, problem.FieldPath, problem.Message);
	}
	return text;
}

// The Header chunk of an asset's loose chunk file (its first chunk: at offset 0, inflated when the DDC stored it as zstd).
std::optional<std::vector<uint8>> ReadHeader (const CCookedRegistry& Registry, const std::filesystem::path& Content, SAssetId64 Id)
{
	const std::optional<uint32> record = Registry.FindRecord(Id);
	if (!record || Registry.GetChunkRange(*record).second == 0u)
	{
		return std::nullopt;
	}
	const SCookedChunk& header = Registry.GetChunks()[Registry.GetChunkRange(*record).first];
	const std::vector<uint8> file = ReadBytes(Content / GetLooseChunkPath(Id).ToPath());
	if (header.Offset + header.StoredSize > file.size())
	{
		return std::nullopt;
	}
	const std::span<const uint8> stored(file.data() + header.Offset, header.StoredSize);
	if (header.Codec == EChunkCodec::Zstd)
	{
		return compression::DecompressZstd(stored, header.RawSize);
	}
	return std::vector<uint8>(stored.begin(), stored.end());
}


// "Core-Test --frt-test-child=cook-material-raw-paths <content dir> <id hex>...": registers CookMaterialTest.Controls (the
// cooked data assets' type, which the mount's TYPES remap needs), mounts the loose cook's registry in <content dir> for
// this build's target and prints one line per id, "<id> raw=<FindRawMountPath, or -> path=<ResolvePath of that path, or
// ->"; exit 0 when it mounted, 3 (the diagnostic printed) when it was refused, 2 on a malformed command line, 4 when the
// type does not register.
int RunCookMaterialRawPaths (std::span<const FString> Arguments)
{
	if (Arguments.size() < 2u)
	{
		return 2;
	}
	const test::CScopedTestTypes types({ test::TypeDescOf<cookmaterialtest::SControls>() }, "Core-Test.CookMaterial");
	if (!types.IsRegistered())
	{
		return 4;
	}
	CCookedRegistry registry;
	SDiagnostic error;
	if (!registry.Mount(Arguments[0].ToPath(), GetCurrentTarget(), &error))
	{
		std::printf("%s %s\n", FormatDiagnosticCode(error.Code).CStr(), error.Message.CStr());
		return 3;
	}
	FString out;
	for (const FString& argument : Arguments.subspan(1u))
	{
		const std::optional<uint64> id = argument.View().TryParse<uint64>(16u);
		if (!id)
		{
			return 2;
		}
		const std::optional<FStringView> raw = registry.FindRawMountPath(SAssetId64 { *id });
		const std::optional<SAssetId64> resolved = raw ? registry.ResolvePath(*raw) : std::nullopt;
		out.AppendFormat("{:016x} raw={} path={}\n", *id, raw ? *raw : FStringView("-"),
			resolved ? FString::Format("{:016x}", resolved->Value) : FString("-"));
	}
	std::fwrite(out.CStr(), 1u, out.Len(), stdout);
	return 0;
}

const bool GRawPathsChildRegistered = test::RegisterChildMode("cook-material-raw-paths", &RunCookMaterialRawPaths);


// ---------------- The fixture ----------------

class CookMaterialTest : public ::testing::Test
{
protected:
	void SetUp () override
	{
#if !FRT_WITH_DEV_TOOLS
		GTEST_SKIP() << "the cooker and the Material builder are dev tools: Release hosts mount a cook, they never make one";
#else
		// Named after the test's line, as CookTest's trees are: the copies stay well inside MAX_PATH.
		const ::testing::TestInfo* test = ::testing::UnitTest::GetInstance()->current_test_info();
		Tree = std::make_unique<test::rules::CRulesTree>(FString::Format("Матеріали кук 材质 {}", test->line()).View());
		Tree->WriteEngineRules("FormatVersion: 1\n");
		Tree->WriteProjectRules("FormatVersion: 1\n");
		FString error;
		ASSERT_TRUE(Ddc.Open(Tree->Tree.Root / FStringView("Кеш DDC 缓存").ToPath(), &error)) << error.CStr();
		Pool = std::make_unique<jobs::CWorkerPool>(jobs::SWorkerPoolDesc { .ThreadCount = 4u });
#endif
	}

	void TearDown () override
	{
		Services.clear();
		Chunks.clear();
		ExtraDdcs.clear();
		if (Registry)
		{
			Registry->ShutDown();
			Registry.reset();
		}
		Pool.reset();
		Ddc.Close();
		Tree.reset();
	}

	[[nodiscard]] std::filesystem::path ProjectDir () const { return Tree->Tree.ProjectDir(); }

	// A file at Mount path /Project/<Relative> with its meta, whose GUID is Guid.
	void WriteAsset (FStringView MountPath, const char* Guid, std::span<const uint8> Bytes) const
	{
		ASSERT_TRUE(MountPath.StartsWith("/Project/"));
		const std::filesystem::path path = Tree->Tree.ProjectContent() / MountPath.RightChop(9u).ToPath();
		ASSERT_TRUE(platform::WriteFileBytes(path, Bytes)) << FString::FromPath(path).CStr();
		std::filesystem::path meta = path;
		meta += ".meta";
		ASSERT_TRUE(platform::WriteFileText(meta, FString::Format("FormatVersion: 1\nGuid: {}\n", Guid))) << FString::FromPath(meta).CStr();
	}

	void WriteMaterial (FStringView MountPath, const char* Guid, FStringView Body) const
	{
		WriteAsset(MountPath, Guid, MaterialDocument(Body).View().AsBytes());
	}

	// Three textures, two materials: Камінь imports Камінь.png and Мох.png, Мох imports Мох.png; Зайва.png nothing imports.
	// Every texture is cooked from M8 (decision 29), Зайва.png too: the cook set is every included texture.
	void WriteTexturedProject () const
	{
		WriteAsset(RockTexturePath, RockTextureGuid, MakePng(0u));
		WriteAsset(MossTexturePath, MossTextureGuid, MakePng(1u));
		WriteAsset(UnusedTexturePath, UnusedTextureGuid, MakePng(2u));
		WriteMaterial(RockMaterialPath, RockMaterialGuid, FString::Format("albedo: {{ texture: {} }}\nroughness: 0.5\nnormal: {{ texture: {} }}\n",
			TextureRef(RockTextureGuid, RockTexturePath), TextureRef(MossTextureGuid, MossTexturePath)).View());
		WriteMaterial(MossMaterialPath, MossMaterialGuid, FString::Format("metallicRoughnessTexture: {}\nmetallic: 1\n",
			TextureRef(MossTextureGuid, MossTexturePath)).View());
	}

	// Three input maps (raw until M10) and two CookMaterialTest.Controls data assets: Пілот references the pilot's map and,
	// as its fallback, the editor's; Редактор references the editor's; IAM_Зайва nothing references. Needs the Controls type
	// registered (CScopedTestTypes).
	void WriteControlsProject () const
	{
		for (const auto& [path, guid] : { std::pair(PilotMapPath, PilotMapGuid), std::pair(EditorMapPath, EditorMapGuid),
			std::pair(UnusedMapPath, UnusedMapGuid) })
		{
			WriteAsset(path, guid, FStringView("version: 1\n").AsBytes());
		}
		WriteAsset(PilotControlsPath, PilotControlsGuid, FString::Format("$type: CookMaterialTest.Controls\nMap: {}\nFallback: {}\n",
			ReferenceTo(PilotMapGuid, PilotMapPath), ReferenceTo(EditorMapGuid, EditorMapPath)).View().AsBytes());
		WriteAsset(EditorControlsPath, EditorControlsGuid, FString::Format("$type: CookMaterialTest.Controls\nMap: {}\n",
			ReferenceTo(EditorMapGuid, EditorMapPath)).View().AsBytes());
	}

	CAssetRegistry& StartRegistry ()
	{
		SAssetRegistryDesc desc;
		desc.Mounts = std::make_shared<const CMountTable>(Tree->Resolve());
		desc.Pool = Pool.get();
		Registry = std::make_unique<CAssetRegistry>(std::move(desc));
		Registry->Start();
		EXPECT_TRUE(Registry->WaitForInitialScan(60.0));
		EXPECT_TRUE(test::WaitUntil([this] { Pool->PumpCompletions(); Registry->Pump(); return Registry->IsIdle(); }, std::chrono::seconds(60)));
		return *Registry;
	}

	void Rescan (FStringView MountPath)
	{
		const std::vector<FString> paths { FString(MountPath) };
		ASSERT_TRUE(Registry->ScanPathsSynchronous(paths, 60.0));
	}

	struct SServiceOptions
	{
		CDerivedDataCache* Ddc = nullptr;   // null: the fixture's
		bool bState = true;                 // false: no BuildState (an empty-DDC cook of --verify)
		ETarget Target = ETarget::Win64_D3D12;
	};

	CBuildService& MakeService (const SServiceOptions& Options = {})
	{
		CDerivedDataCache& ddc = Options.Ddc != nullptr ? *Options.Ddc : Ddc;
		Chunks.push_back(std::make_unique<CDdcChunkSource>(ddc.GetRoot()));
		SBuildServiceDesc desc;
		desc.Ddc = &ddc;
		desc.Registry = Registry.get();
		desc.Pool = Pool.get();
		desc.ChunkSource = Chunks.back().get();
		desc.Heap = &Heap;
		desc.StateRoot = Options.bState ? ProjectDir() : std::filesystem::path();
		desc.bWriter = Options.bState;
		desc.Target = Options.Target;
		FString error;
		std::unique_ptr<CBuildService> service = CreateBuildService(desc, &error);
		EXPECT_NE(service, nullptr) << error.CStr();
		Services.push_back(std::move(service));
		return *Services.back();
	}

	CDerivedDataCache& MakeEmptyDdc (FStringView Name)
	{
		ExtraDdcs.push_back(std::make_unique<CDerivedDataCache>());
		FString error;
		EXPECT_TRUE(ExtraDdcs.back()->Open(Tree->Tree.Root / Name.ToPath(), &error)) << error.CStr();
		return *ExtraDdcs.back();
	}

	SCookResult Cook (CBuildService& Service, const std::filesystem::path& Output, const SCookOptions& Options = {})
	{
		SCookDesc desc;
		desc.Registry = Registry.get();
		desc.Service = &Service;
		desc.OutputDir = Output;
		desc.Options = Options;
		return RunCook(desc);
	}

	std::unique_ptr<test::rules::CRulesTree> Tree;
	CDerivedDataCache Ddc;
	CAssetHeap Heap;
	std::unique_ptr<jobs::CWorkerPool> Pool;
	std::unique_ptr<CAssetRegistry> Registry;
	std::vector<std::unique_ptr<CDerivedDataCache>> ExtraDdcs;
	std::vector<std::unique_ptr<CDdcChunkSource>> Chunks;
	std::vector<std::unique_ptr<CBuildService>> Services;
};
}


// M8 (decision 29): a material and the textures it imports are all cooked - M7's case had the textures raw with raw
// records; those records now belong to the kinds still copied raw, which the input-map case below keeps under test.
TEST_F(CookMaterialTest, AMaterialAndItsTexturesAreCookedWithNoRawRecordAndCookedSourcesListsBoth)
{
	WriteTexturedProject();
	StartRegistry();
	CBuildService& service = MakeService();
	const std::filesystem::path output = GetCookedDir(ProjectDir(), ETarget::Win64_D3D12);
	const SCookResult result = Cook(service, output);
	ASSERT_TRUE(result.bSucceeded) << DescribeProblems(result.Problems).CStr();

	// The materials are cooked: frt.Material records with one chunk each, the Material builder's output; so are the three
	// textures, Зайва.png too (every included texture), each its Header and one bulk chunk (a 4x4 image's mips are all its
	// Tail).
	std::vector<const SCookReportAsset*> materials;
	std::vector<FString> textures;
	for (const SCookReportAsset& asset : result.Report.Assets)
	{
		if (asset.AssetType == "frt.Material")
		{
			materials.push_back(&asset);
			EXPECT_EQ(asset.Type, "frt.Material");
			EXPECT_EQ(asset.Chunks, 1u) << asset.Path.CStr() << ": its Header, the payload inline";
			EXPECT_EQ(asset.Instigator, "AllIncluded");
		}
		else if (asset.AssetType == "frt.Texture")
		{
			textures.push_back(asset.Path);
			EXPECT_EQ(asset.Chunks, 2u) << asset.Path.CStr() << ": its Header and its Tail";
			EXPECT_EQ(asset.Instigator, "AllIncluded");
		}
	}
	ASSERT_EQ(materials.size(), 2u);
	EXPECT_EQ(materials[0]->Path, RockMaterialPath);
	EXPECT_EQ(materials[1]->Path, MossMaterialPath);
	EXPECT_EQ(textures, (std::vector<FString> { FString(UnusedTexturePath), FString(RockTexturePath), FString(MossTexturePath) }));
	EXPECT_TRUE(result.Report.Raw.empty()) << "no reference reaches a kind copied raw: " << result.Report.Raw.front().Path.CStr();

	// CookedSources.txt: the materials and the images (the packager drops all their sources), in byte order.
	const std::optional<FString> sources = platform::ReadFileText(output / "Metadata" / CookedSourcesFileName.ToPath(), ETextFileEncoding::Raw);
	ASSERT_TRUE(sources.has_value());
	EXPECT_EQ(*sources, FString::Format("{}\n{}\n{}\n{}\n{}\n", RockMaterialPath, MossMaterialPath, UnusedTexturePath, RockTexturePath, MossTexturePath))
		<< sources->CStr();
	EXPECT_EQ(result.CookedSources, (std::vector<FString> { FString(RockMaterialPath), FString(MossMaterialPath), FString(UnusedTexturePath),
		FString(RockTexturePath), FString(MossTexturePath) }));

	// AssetRegistry.bin: the materials and the textures with their chunks, no raw record.
	EXPECT_EQ(result.RawRecords, 0u);
	CCookedRegistry registry;
	SDiagnostic error;
	ASSERT_TRUE(registry.Mount(output / "Content", ETarget::Win64_D3D12, &error)) << error.Message.CStr();
	EXPECT_EQ(registry.GetRecordCount(), 5u);
	for (const auto& [guid, path, type, chunks] : { std::tuple(RockMaterialGuid, RockMaterialPath, EAssetTypeIndex::Material, 1u),
		std::tuple(MossMaterialGuid, MossMaterialPath, EAssetTypeIndex::Material, 1u), std::tuple(RockTextureGuid, RockTexturePath, EAssetTypeIndex::Texture, 2u),
		std::tuple(MossTextureGuid, MossTexturePath, EAssetTypeIndex::Texture, 2u), std::tuple(UnusedTextureGuid, UnusedTexturePath, EAssetTypeIndex::Texture, 2u) })
	{
		const SAssetId64 id = IdOfGuid(guid);
		const std::optional<uint32> record = registry.FindRecord(id);
		ASSERT_TRUE(record.has_value()) << guid;
		EXPECT_EQ(registry.Find(id)->AssetType, type) << guid;
		EXPECT_EQ(registry.GetRecordFlags(*record) & cooked_registry::RecordFlagRaw, 0u) << guid;
		EXPECT_EQ(registry.GetChunkRange(*record).second, chunks) << guid;
		EXPECT_FALSE(registry.FindRawMountPath(id).has_value()) << "a cooked asset has no raw path: " << guid;
		EXPECT_TRUE(std::filesystem::exists(output / "Content" / GetLooseChunkPath(id).ToPath())) << guid;
		EXPECT_EQ(registry.ResolvePath(path), id) << FString(path).CStr();
	}

	// The material's Header, as the package ships it: §11.3's container importing both textures - each now a cooked record
	// with chunks - its payload the mask of the leaves the document decides (albedo.texture, roughness, normal.texture),
	// then the stream.
	const std::optional<std::vector<uint8>> header = ReadHeader(registry, output / "Content", IdOfGuid(RockMaterialGuid));
	ASSERT_TRUE(header.has_value());
	SCookedDataView view;
	FString readError;
	ASSERT_TRUE(ReadCookedDataChunk(*header, view, &readError)) << readError.CStr();
	EXPECT_EQ(view.Header.TypeVersion, graphics::MaterialTypeVersion);
	EXPECT_EQ(view.Header.TypeId, GetCookedTypeId("frt.Material"));
	std::vector<SGuid> imported;
	for (uint32 i = 0u; i < view.ImportCount; ++i)
	{
		imported.push_back(view.GetImport(i).Guid);
		const std::optional<uint32> record = registry.FindRecord(MakeAssetId64(SAssetId { view.GetImport(i).Guid, view.GetImport(i).SubId }));
		ASSERT_TRUE(record.has_value()) << "import " << i << " is a record of the cook";
		EXPECT_GT(registry.GetChunkRange(*record).second, 0u) << "import " << i << " is cooked";
	}
	EXPECT_NE(std::find(imported.begin(), imported.end(), MakeGuid(RockTextureGuid)), imported.end());
	EXPECT_NE(std::find(imported.begin(), imported.end(), MakeGuid(MossTextureGuid)), imported.end());
	ASSERT_GE(view.Payload.size(), 8u);
	using graphics::EMaterialLeaf;
	EXPECT_EQ(ReadCookedLe(view.Payload, 0u, 8u), graphics::GetMaterialLeafBit(EMaterialLeaf::AlbedoTexture)
		| graphics::GetMaterialLeafBit(EMaterialLeaf::Roughness) | graphics::GetMaterialLeafBit(EMaterialLeaf::NormalTexture));
}

// Raw records (M7 decision 11) keep a test once textures are cooked (M8 decision 11): CookMaterialTest.Controls data assets
// import input maps, a kind the packager copies raw until M10. Each imported map has a raw record in AssetRegistry.bin -
// no chunk, its mount path in NAMES (FindRawMountPath), its own PATHS entry - once, though two data assets import
// IAM_Редактор; IAM_Зайва, which nothing cooked imports, has none; CookReport.json lists each reference `raw` with the
// data asset and field; CookedSources.txt names the data assets only. A child process that mounts the cook (no cooking
// state of its own) answers FindRawMountPath and ResolvePath as the cooking process wrote them, and no raw path for a cooked
// data asset. The cook is for this build's own target, so a *-Headless Core-Test's child mounts it too (M7's texture case
// cooked for Win64-D3D12 and its child refused it there with LOAD005: S1 hand-off row 8).
TEST_F(CookMaterialTest, AnInputMapADataAssetImportsHasARawRecordThatAChildProcessMountingTheCookResolves)
{
	const test::CScopedTestTypes types({ test::TypeDescOf<cookmaterialtest::SControls>() }, "Core-Test.CookMaterial");
	ASSERT_TRUE(types.IsRegistered());
	WriteControlsProject();
	StartRegistry();
	const ETarget target = GetCurrentTarget();
	CBuildService& service = MakeService({ .Target = target });
	const std::filesystem::path output = GetCookedDir(ProjectDir(), target);
	const SCookResult result = Cook(service, output);
	ASSERT_TRUE(result.bSucceeded) << DescribeProblems(result.Problems).CStr();

	// The data assets are cooked; no input map is.
	std::vector<FString> cooked;
	for (const SCookReportAsset& asset : result.Report.Assets)
	{
		cooked.push_back(asset.Path);
		EXPECT_EQ(asset.AssetType, "frt.DataAsset") << asset.Path.CStr();
	}
	EXPECT_EQ(cooked, (std::vector<FString> { FString(PilotControlsPath), FString(EditorControlsPath) }));

	// The report lists the maps raw, each with the data asset and field that reference it.
	const auto hasRaw = [&] (FStringView Path, FStringView From, FStringView Field)
	{
		return std::any_of(result.Report.Raw.begin(), result.Report.Raw.end(), [&] (const SCookReportRaw& Raw)
		{
			return Raw.Path == Path && Raw.AssetType == "frt.InputActionMap" && Raw.From == From && Raw.Field == Field;
		});
	};
	EXPECT_TRUE(hasRaw(PilotMapPath, PilotControlsPath, "Map"));
	EXPECT_TRUE(hasRaw(EditorMapPath, PilotControlsPath, "Fallback"));
	EXPECT_TRUE(hasRaw(EditorMapPath, EditorControlsPath, "Map"));
	EXPECT_EQ(result.Report.Raw.size(), 3u);

	// CookedSources.txt: the data assets (the packager drops their sources), never a map.
	EXPECT_EQ(result.CookedSources, (std::vector<FString> { FString(PilotControlsPath), FString(EditorControlsPath) }));

	// AssetRegistry.bin: the data assets with their chunks; one raw record per imported map (IAM_Редактор once, though two
	// data assets import it), none for IAM_Зайва.
	EXPECT_EQ(result.RawRecords, 2u);
	CCookedRegistry registry;
	SDiagnostic error;
	ASSERT_TRUE(registry.Mount(output / "Content", target, &error)) << error.Message.CStr();
	EXPECT_EQ(registry.GetRecordCount(), 4u);
	for (const char* guid : { PilotControlsGuid, EditorControlsGuid })
	{
		const SAssetId64 id = IdOfGuid(guid);
		const std::optional<uint32> record = registry.FindRecord(id);
		ASSERT_TRUE(record.has_value()) << guid;
		EXPECT_EQ(registry.GetRecordFlags(*record) & cooked_registry::RecordFlagRaw, 0u);
		EXPECT_EQ(registry.GetChunkRange(*record).second, 1u);
		EXPECT_FALSE(registry.FindRawMountPath(id).has_value()) << "a cooked data asset has no raw path";
	}
	for (const auto& [guid, path] : { std::pair(PilotMapGuid, PilotMapPath), std::pair(EditorMapGuid, EditorMapPath) })
	{
		const SAssetId64 id = IdOfGuid(guid);
		const std::optional<uint32> record = registry.FindRecord(id);
		ASSERT_TRUE(record.has_value()) << guid;
		EXPECT_EQ(registry.GetRecordFlags(*record), cooked_registry::RecordFlagRaw);
		EXPECT_EQ(registry.GetChunkRange(*record).second, 0u);
		EXPECT_EQ(registry.Find(id)->AssetType, EAssetTypeIndex::InputActionMap);
		EXPECT_EQ(registry.FindRawMountPath(id), std::optional<FStringView>(path));
		EXPECT_EQ(registry.ResolvePath(path), id) << "its own PATHS entry";
		EXPECT_FALSE(std::filesystem::exists(output / "Content" / GetLooseChunkPath(id).ToPath())) << "no chunk file";
	}
	EXPECT_FALSE(registry.FindRecord(IdOfGuid(UnusedMapGuid)).has_value());
	EXPECT_FALSE(registry.ResolvePath(UnusedMapPath).has_value());

	// A child process that mounts the cook answers the raw paths as written (and none for a data asset).
	ASSERT_TRUE(GRawPathsChildRegistered);
	const std::vector<FString> arguments = { FString(test::ChildModeSwitch) + "cook-material-raw-paths", FString::FromPath(output / "Content"),
		FString::Format("{:016x}", IdOfGuid(PilotMapGuid).Value), FString::Format("{:016x}", IdOfGuid(EditorMapGuid).Value),
		FString::Format("{:016x}", IdOfGuid(PilotControlsGuid).Value) };
	const test::SProcessResult child = test::RunProcess(platform::GetExecutablePath(), arguments, {}, std::chrono::seconds(60));
	ASSERT_EQ(child.ExitCode, 0) << child.Output.CStr() << child.Errors.CStr();
	const FString lines = child.Output.Replace("\r\n", "\n");
	EXPECT_TRUE(lines.Contains(FString::Format("{:016x} raw={} path={:016x}\n", IdOfGuid(PilotMapGuid).Value, PilotMapPath,
		IdOfGuid(PilotMapGuid).Value).View())) << lines.CStr();
	EXPECT_TRUE(lines.Contains(FString::Format("{:016x} raw={} path={:016x}\n", IdOfGuid(EditorMapGuid).Value, EditorMapPath,
		IdOfGuid(EditorMapGuid).Value).View())) << lines.CStr();
	EXPECT_TRUE(lines.Contains(FString::Format("{:016x} raw=- path=-\n", IdOfGuid(PilotControlsGuid).Value).View())) << lines.CStr();
}

// Stage-1 orchestrator decision 3: BUILD001 is "failed or crashed build step" (§13.4), so the cook reports every failed step
// of a cooked asset as BUILD001 with the step's failure text - the Material builder's own (a base naming nothing, and a
// base naming a texture, its diagnostic quoted) and the scheduler's, which runs no builder (a cycle of two bases). A base
// naming a texture builds the texture since M8 (piece K8b), and the Material builder refuses its header, a cooked texture
// with bulk chunks (M8 decision 47), where M7's scheduler found no build step: so the texture here decodes (a 4x4 PNG,
// stored deflate), or its own step would fail first.
TEST_F(CookMaterialTest, AMaterialWhoseBuildFailsFailsTheCookWithBuild001AndKeepGoingListsEveryOneACycleOfTwoBasesIncluded)
{
	WriteAsset(RockTexturePath, RockTextureGuid, MakePng());
	const auto baseLine = [] (const char* Guid, FStringView Path) { return FString::Format("base: {{ $asset: {}, path: {} }}\n", Guid, Path); };
	WriteMaterial("/Project/Цикл/X.frt", CycleXGuid, (baseLine(CycleYGuid, "/Project/Цикл/Y.frt") + "roughness: 0.25\n").View());
	WriteMaterial("/Project/Цикл/Y.frt", CycleYGuid, (baseLine(CycleXGuid, "/Project/Цикл/X.frt") + "metallic: 1\n").View());
	WriteMaterial("/Project/Матеріали/Ніщо.frt", NothingGuid, (baseLine(AbsentGuid, "/Project/Матеріали/Пізній.frt") + "metallic: 1\n").View());
	WriteMaterial("/Project/Матеріали/На текстурі.frt", OnTextureGuid, baseLine(RockTextureGuid, RockTexturePath).View());
	WriteMaterial("/Project/Матеріали/Добрий.frt", GoodGuid, FString::Format("albedo: {{ texture: {} }}\n", TextureRef(RockTextureGuid,
		RockTexturePath)).View());
	StartRegistry();
	CBuildService& service = MakeService();
	const std::filesystem::path output = GetCookedDir(ProjectDir(), ETarget::Win64_D3D12);

	const SCookResult first = Cook(service, output);
	EXPECT_FALSE(first.bSucceeded);
	ASSERT_EQ(first.Problems.size(), 1u) << "without --keep-going the first failure ends the cook" << DescribeProblems(first.Problems).CStr();
	EXPECT_EQ(first.Problems[0].Code, Build001) << DescribeProblems(first.Problems).CStr();
	EXPECT_FALSE(std::filesystem::exists(output)) << "a failed cook moves nothing into place";

	SCookOptions options;
	options.bKeepGoing = true;
	const SCookResult all = Cook(service, output, options);
	EXPECT_FALSE(all.bSucceeded);
	EXPECT_FALSE(std::filesystem::exists(output));
	const auto build001 = [&] (FStringView Subject) -> const SDiagnostic*
	{
		const auto it = std::find_if(all.Problems.begin(), all.Problems.end(), [&] (const SDiagnostic& Problem)
		{
			return Problem.Code == Build001 && Problem.Subject == Subject;
		});
		return it != all.Problems.end() ? &*it : nullptr;
	};
	const FString described = DescribeProblems(all.Problems);
	const auto key = [] (const char* Guid) { return FString::Format("A:{:016x}", IdOfGuid(Guid).Value); };
	// The cycle: the scheduler fails the step it finds closing it with "cycle: <keys>", the other with "its input '<key>'
	// failed" (which one depends on the order it planned them in); either way no builder ran, and each is BUILD001.
	uint32 cycles = 0u;
	for (const auto& [path, other] : { std::pair(FStringView("/Project/Цикл/X.frt"), CycleYGuid), std::pair(FStringView("/Project/Цикл/Y.frt"), CycleXGuid) })
	{
		const SDiagnostic* problem = build001(path);
		ASSERT_NE(problem, nullptr) << FString(path).CStr() << described.CStr();
		EXPECT_TRUE(problem->Message.Contains("its build failed: ")) << problem->Message.CStr();
		if (problem->Message.Contains("cycle: "))
		{
			++cycles;
			EXPECT_TRUE(problem->Message.Contains(FString::Format("{} -> ", key(CycleXGuid)).View())
				&& problem->Message.Contains(FString::Format("{} -> ", key(CycleYGuid)).View())) << "the chain named: " << problem->Message.CStr();
		}
		else
		{
			EXPECT_TRUE(problem->Message.Contains(FString::Format("its input '{}' failed", key(other)).View())) << problem->Message.CStr();
		}
	}
	EXPECT_GE(cycles, 1u) << "the scheduler's cycle error reaches the cook" << described.CStr();
	const SDiagnostic* nothing = build001("/Project/Матеріали/Ніщо.frt");
	ASSERT_NE(nothing, nullptr) << described.CStr();
	EXPECT_TRUE(nothing->Message.Contains("base: names nothing")) << "the builder's BUILD001, quoted: " << nothing->Message.CStr();
	const SDiagnostic* onTexture = build001("/Project/Матеріали/На текстурі.frt");
	ASSERT_NE(onTexture, nullptr) << described.CStr();
	EXPECT_TRUE(onTexture->Message.Contains(FString::Format("base: the output of {} is no cooked Header: a reflected payload has bulk chunks",
		MakeGuid(RockTextureGuid).ToString()).View())) << "the Material builder's BUILD001, quoted: " << onTexture->Message.CStr();
	EXPECT_FALSE(onTexture->Message.Contains("no build step")) << onTexture->Message.CStr();
	EXPECT_EQ(build001(RockTexturePath), nullptr) << "the texture itself builds" << described.CStr();
	EXPECT_EQ(build001("/Project/Матеріали/Добрий.frt"), nullptr) << described.CStr();
	EXPECT_EQ(std::count_if(all.Problems.begin(), all.Problems.end(), [] (const SDiagnostic& Problem) { return Problem.Code == Build001; }), 4)
		<< described.CStr();

	// Fixed - the cycle broken, the bases removed - the same materials cook.
	WriteMaterial("/Project/Цикл/Y.frt", CycleYGuid, "metallic: 1\n");
	WriteMaterial("/Project/Матеріали/Ніщо.frt", NothingGuid, "metallic: 1\n");
	WriteMaterial("/Project/Матеріали/На текстурі.frt", OnTextureGuid, "roughness: 0.75\n");
	Rescan("/Project/Цикл");
	Rescan("/Project/Матеріали");
	const SCookResult fixed = Cook(service, output);
	ASSERT_TRUE(fixed.bSucceeded) << DescribeProblems(fixed.Problems).CStr();
	EXPECT_EQ(std::count_if(fixed.Report.Assets.begin(), fixed.Report.Assets.end(), [] (const SCookReportAsset& Asset)
	{
		return Asset.AssetType == "frt.Material";
	}), 5);
	// M8 (decision 29): the texture Добрий imports is cooked, so it has no raw record (M7's expectation was 1).
	EXPECT_EQ(std::count_if(fixed.Report.Assets.begin(), fixed.Report.Assets.end(), [] (const SCookReportAsset& Asset)
	{
		return Asset.AssetType == "frt.Texture" && Asset.Path == RockTexturePath;
	}), 1);
	EXPECT_EQ(fixed.RawRecords, 0u) << "a cooked texture has no raw record";
}

// Decisions 20 and 35: a record of a cooked kind that nothing builds - its importer names no build for it, as
// Material.Legacy does for a `.frtmat.yml` from C7d, a MIG002 warning in a migrated root - fails no cook: it is left out with
// the reason in the report, never a BUILD001, and the cook writes nothing of it.
TEST_F(CookMaterialTest, AMaterialRecordWhoseImporterNamesNoBuildIsExcludedWithTheReasonAndFailsNoCook)
{
	const CScopedNoBuildMaterialImporter importer;
	ASSERT_TRUE(importer.bRegistered);
	WriteTexturedProject();
	WriteAsset(StrayPath, StrayGuid, FStringView("albedo: [1, 0, 0]\n").AsBytes());
	StartRegistry();
	CBuildService& service = MakeService();

	// The premise: an frt.Material record the build service has no build for.
	const CRegistryView& view = Registry->Live();
	const std::optional<SRecordId> stray = view.Find(IdOfGuid(StrayGuid));
	ASSERT_TRUE(stray.has_value());
	SAssetData data;
	ASSERT_TRUE(view.GetRecord(*stray, data));
	EXPECT_EQ(data.AssetType, EAssetTypeIndex::Material);
	EXPECT_EQ(view.GetImporterName(*stray), "Test.CookNoBuildMaterial");
	EXPECT_FALSE(service.HasBuild(IdOfGuid(StrayGuid)));

	const std::filesystem::path output = GetCookedDir(ProjectDir(), ETarget::Win64_D3D12);
	const SCookResult result = Cook(service, output);
	ASSERT_TRUE(result.bSucceeded) << DescribeProblems(result.Problems).CStr();
	EXPECT_EQ(result.Builds.Failed, 0u);
	const auto excluded = std::find_if(result.Report.Excluded.begin(), result.Report.Excluded.end(), [] (const SCookReportExcluded& Entry)
	{
		return Entry.Path == StrayPath;
	});
	ASSERT_NE(excluded, result.Report.Excluded.end());
	EXPECT_EQ(excluded->AssetType, "frt.Material");
	EXPECT_EQ(excluded->Reason, "its importer Test.CookNoBuildMaterial names no build for it, so it is never built");

	// Nothing of it is cooked; the two materials are, as without it, and (M8) the three textures.
	EXPECT_TRUE(std::none_of(result.Report.Assets.begin(), result.Report.Assets.end(), [] (const SCookReportAsset& Asset)
	{
		return Asset.Path == StrayPath;
	}));
	EXPECT_EQ(result.CookedSources, (std::vector<FString> { FString(RockMaterialPath), FString(MossMaterialPath), FString(UnusedTexturePath),
		FString(RockTexturePath), FString(MossTexturePath) }));
	CCookedRegistry registry;
	SDiagnostic error;
	ASSERT_TRUE(registry.Mount(output / "Content", ETarget::Win64_D3D12, &error)) << error.Message.CStr();
	EXPECT_FALSE(registry.FindRecord(IdOfGuid(StrayGuid)).has_value());
	EXPECT_FALSE(registry.ResolvePath(StrayPath).has_value());
	EXPECT_TRUE(registry.FindRecord(IdOfGuid(RockMaterialGuid)).has_value());
	EXPECT_TRUE(registry.FindRecord(IdOfGuid(MossMaterialGuid)).has_value());
	EXPECT_FALSE(std::filesystem::exists(output / "Content" / GetLooseChunkPath(IdOfGuid(StrayGuid)).ToPath()));
}

TEST_F(CookMaterialTest, TwoCooksWithMaterialsEachFromItsOwnEmptyDdcAreByteIdenticalAndAWarmCookBuildsNothing)
{
	WriteTexturedProject();
	StartRegistry();
	CDerivedDataCache& ddcA = MakeEmptyDdc("Порожній A");
	CDerivedDataCache& ddcB = MakeEmptyDdc("Порожній B");
	const std::filesystem::path outA = Tree->Tree.Root / "Кук A" / "Win64-D3D12";
	const std::filesystem::path outB = Tree->Tree.Root / "Кук B" / "Win64-D3D12";
	const SCookResult a = Cook(MakeService({ &ddcA, false }), outA);
	ASSERT_TRUE(a.bSucceeded) << DescribeProblems(a.Problems).CStr();
	const SCookResult b = Cook(MakeService({ &ddcB, false }), outB);
	ASSERT_TRUE(b.bSucceeded) << DescribeProblems(b.Problems).CStr();
	// M8: and its three textures (M7: two builds, two raw records).
	EXPECT_EQ(a.Builds.Builds, 5u) << "each cook builds its two materials and three textures into its empty DDC";
	EXPECT_EQ(b.Builds.Builds, 5u);
	EXPECT_EQ(a.CookId, b.CookId);
	EXPECT_EQ(a.RawRecords, 0u);
	EXPECT_TRUE(SameFiles(outA, outB));

	// Warm: a new service over A's DDC builds nothing and writes the same bytes.
	const std::filesystem::path outWarm = Tree->Tree.Root / "Кук теплий" / "Win64-D3D12";
	const SCookResult warm = Cook(MakeService({ &ddcA, false }), outWarm);
	ASSERT_TRUE(warm.bSucceeded) << DescribeProblems(warm.Problems).CStr();
	EXPECT_EQ(warm.Builds.Builds, 0u);
	EXPECT_TRUE(SameFiles(outA, outWarm));
}

// A raw record's PATHS entry is checked as a cooked record's is: a raw path whose hash another path of the cook has (a test
// seam over PATHS' hash; the project's only cooked path is the data asset's, so only the input map's raw path can collide)
// is COOK002 naming both, and nothing moves into place. M7 built this on a texture's raw record; textures are cooked from M8,
// so an input map (raw until M10) imported by a data asset stands in.
TEST_F(CookMaterialTest, ARawRecordsPathWhoseHashAnotherPathHasIsCook002NamingBoth)
{
	const test::CScopedTestTypes types({ test::TypeDescOf<cookmaterialtest::SControls>() }, "Core-Test.CookMaterial");
	ASSERT_TRUE(types.IsRegistered());
	WriteAsset(EditorMapPath, EditorMapGuid, FStringView("version: 1\n").AsBytes());
	WriteAsset(EditorControlsPath, EditorControlsGuid, FString::Format("$type: CookMaterialTest.Controls\nMap: {}\n",
		ReferenceTo(EditorMapGuid, EditorMapPath)).View().AsBytes());
	StartRegistry();
	CBuildService& service = MakeService();
	const std::filesystem::path output = GetCookedDir(ProjectDir(), ETarget::Win64_D3D12);
	SCookOptions options;
	options.PathHashForTest = [] (FStringView) -> uint64 { return 0x7A1C002ull; };
	const SCookResult result = Cook(service, output, options);
	EXPECT_FALSE(result.bSucceeded);
	ASSERT_EQ(result.Problems.size(), 1u) << DescribeProblems(result.Problems).CStr();
	EXPECT_EQ(result.Problems[0].Code, Cook002);
	EXPECT_EQ(result.Problems[0].Subject, EditorMapPath);
	EXPECT_TRUE(result.Problems[0].Message.Contains(FString::Format("the paths {} ({}) and {} ({}) have one hash", EditorControlsPath, EditorControlsPath,
		EditorMapPath, EditorMapPath).View())) << result.Problems[0].Message.CStr();
	EXPECT_FALSE(std::filesystem::exists(output));
}
