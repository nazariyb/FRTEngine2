// Textures in the cook (Assets/Cook/Cooker.h, Assets/Catalog/CookedRegistry.h, Assets/Types/TextureTypes.h;
// AssetManager-Design §5.10, §11.1, §11.3, §11.7; M8 decisions 23, 29; piece I8), over a scratch project with non-ASCII
// paths, a DDC of its own (never the machine's) and TGA images the Texture builder decodes. Dev builds only: the cooker
// drives the build service and the Texture builder. Invariants:
// - a texture is cooked (frt.Texture moved from the raw-copied kinds to the cooked ones): one chunk file per texture, its
//   Header at 0 and each bulk chunk at a 4 KiB boundary, each bulk chunk's raw size the footprint total of its range as
//   PlanTextureChunks lays it out (decision 23); the Header reads through ReadCookedContainer and ReadCookedTexturePayload
//   (the readers the texture type's Decode uses, S0b's), its bulk table naming exactly the registry's chunks; the mips the
//   package ships are the source's texels (mip 0 gathered back from the chunks equals the image); no texture has a raw
//   record; CookedSources.txt lists the images, so the packager drops them; a texture resolves by its path;
// - a texture's `variant:<Space>` sub-asset (decision 26) is cooked as its own asset (decision 29): its own build step,
//   chunk file and record, its own PATHS entry `file#variant:<Space>`, its Header in its own space, the same mip 0 bytes
//   as its image; a material's import of the variant (`sub: "variant:Linear"`) and of the image resolve to those cooked
//   records; the image is listed once in CookedSources.txt;
// - a material that names a texture's variant through a GUID the texture absorbed (its meta's Aliases: a consolidation,
//   §4.6's SAssetId{B,*} -> SAssetId{A,*}) resolves in the package, through ALIASES, to the cooked variant dev resolves
//   it to, and its plain import of that GUID to the cooked image;
// - a Win64-Headless cook after a Win64-D3D12 one into the same DDC cooks no texture and no variant - each is
//   target-excluded (§11.1, the builder needs an RHI), decodes no image, and the material's imports of them pass COOK001;
//   CookedSources.txt lists the image anyway, so no Win64-Headless package ships it (decision 34);
// - CookedSources.txt lists a file for its main asset alone: a file whose main asset the packager copies raw (an
//   frt.InputActionMap, through a test importer: M8 used an frt.Model, cooked from M9a) is listed neither for its cooked
//   texture sub-asset (Win64-D3D12) nor for that
//   sub-asset target-excluded (Win64-Headless);
// - two cooks with textures and a variant, each from an empty DDC of its own and with no BuildState, are byte-identical
//   (`cook --verify` at unit level);
// - a texture whose build fails (an image that does not decode) fails the cook with BUILD001 and the builder's text, and
//   nothing moves into place;
// - a reference to a sub-asset of a cooked kind that nothing builds (a glTF's external `image:`, which has no build) is
//   COOK001 naming why and the image file to reference (M9a decision 14; M9c decision 48);
// - a material's Header import of a texture it inherits through `base:` (no registry edge of its own, so the closure never
//   sees it) is judged as an edge is: COOK001 on the material when the texture is not cooked (its base and the texture under
//   `Cook: Never`), passed when the texture is cooked or target-excluded (Win64-Headless); the base is no import.
// Each case scans a project of a few small files and cooks it once or twice.
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <system_error>
#include <vector>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Rules/RulesTestUtils.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/ByteStream.h"
#include "Assets/Catalog/CookedRegistry.h"
#include "Assets/Catalog/RegistryCatalog.h"
#include "Assets/Cook/CookReport.h"
#include "Assets/Cook/Cooker.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Pipeline/Builders/TextureBuilder.h"
#include "Assets/Pipeline/Builders/TextureKernel.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Types/CookedContainer.h"
#include "Assets/Types/CookedLayout.h"
#include "Assets/Types/TextureTypes.h"
#include "BuildConfig.h"
#include "Hash/Compression.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;


namespace
{
constexpr const char* NoiseGuid = "1a2b3c4d5e6f4a7b8c9d0e1f2a3b4c5d";
constexpr const char* TileGuid = "2b3c4d5e6f7a4b8c9d0e1f2a3b4c5d6e";
constexpr const char* MaterialGuid = "3c4d5e6f7a8b4c9d8e1f2a3b4c5d6e7f";
constexpr const char* ModelGuid = "4d5e6f7a8b9c4d0e9f2a3b4c5d6e7f8a";

constexpr const char* BaseGuid = "5e6f7a8b9c0d4e1f8a3b4c5d6e7f8a9b";
constexpr const char* DerivedGuid = "6f7a8b9c0d1e4f2a9b4c5d6e7f8a9b0c";
// A GUID the tile absorbed (its meta's Aliases): a consolidation, or a KeepAliasB repair of a meta with two Guid: lines.
constexpr const char* RetiredGuid = "7a8b9c0d1e2f4a3b8c5d6e7f8a9b0c1d";

constexpr FStringLiteral NoisePath = "/Project/Текстури/Шум 噪声.tga";
constexpr FStringLiteral TilePath = "/Project/Текстури/Плитка.tga";
constexpr FStringLiteral MaterialPath = "/Project/Матеріали/Камінь.frt";
constexpr FStringLiteral ModelPath = "/Project/Моделі/Скеля.gltf";
// A base material under `Cook: Never` (NeverRules), an image beside it, and a material derived from it.
constexpr FStringLiteral BasePath = "/Project/Ніколи/База.frt";
constexpr FStringLiteral NeverTexturePath = "/Project/Ніколи/Альбедо.tga";
constexpr FStringLiteral DerivedPath = "/Project/Матеріали/Похідний.frt";
constexpr FStringLiteral NeverRules = "FormatVersion: 1\nRules:\n  - { Match: \"/Project/Ніколи/**\", Cook: Never }\n";

// The noise image's size: mip 0 (300x200, footprint 255,920 bytes) and mip 1 (150x100, 76,632) have chunks of their own,
// mips 2-8 (75x50 down to 1x1) are the Tail (decision 23's 64 KiB rule).
constexpr uint32 NoiseWidth = 300u;
constexpr uint32 NoiseHeight = 200u;

SGuid MakeGuid (const char* Text)
{
	return SGuid::Parse(Text).value_or(SGuid {});
}

SAssetId64 IdOfGuid (const char* Guid, FStringView Label = {})
{
	return MakeAssetId64(SAssetId { MakeGuid(Guid), Label.IsEmpty() ? 0u : MakeSubId(Label) });
}

// Deterministic RGBA texels, every channel varied (alpha too), so no two texels' mips agree by accident.
std::vector<uint8> MakeNoise (uint32 Width, uint32 Height, uint64 Seed)
{
	std::vector<uint8> texels(static_cast<size_t>(Width) * Height * 4u);
	uint64 state = Seed * 0x9E3779B97F4A7C15ull + 1u;
	for (uint8& byte : texels)
	{
		state ^= state << 13u;
		state ^= state >> 7u;
		state ^= state << 17u;
		byte = static_cast<uint8>(state >> 32u);
	}
	return texels;
}

// An uncompressed 32-bit TGA of Texels (RGBA, rows top to bottom): the image descriptor's 8 alpha bits and top-left origin,
// the texels stored BGRA. stb_image decodes it back to Texels exactly.
std::vector<uint8> MakeTga (uint32 Width, uint32 Height, std::span<const uint8> Texels)
{
	std::vector<uint8> tga = { 0u, 0u, 2u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, uint8(Width), uint8(Width >> 8u), uint8(Height), uint8(Height >> 8u),
		32u, 0x28u };
	for (size_t i = 0u; i < Texels.size(); i += 4u)
	{
		tga.insert(tga.end(), { Texels[i + 2u], Texels[i + 1u], Texels[i], Texels[i + 3u] });
	}
	return tga;
}

// A PNG header as stb_image's info reads it (8-bit RGBA, 4x4) and no image data: the importer's Analyze takes it, the
// builder's decode fails.
std::vector<uint8> MakeUndecodablePng ()
{
	return { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A, 0, 0, 0, 13, 'I', 'H', 'D', 'R', 0, 0, 0, 4, 0, 0, 0, 4, 8, 6, 0, 0, 0,
		0, 0, 0, 0, 0, 0, 0, 0, 'I', 'D', 'A', 'T', 0, 0, 0, 0, 0, 0, 0, 0, 'I', 'E', 'N', 'D', 0, 0, 0, 0 };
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

const SCookReportAsset* FindAsset (const SCookResult& Result, FStringView Path)
{
	const auto it = std::find_if(Result.Report.Assets.begin(), Result.Report.Assets.end(), [&] (const SCookReportAsset& Asset) { return Asset.Path == Path; });
	return it != Result.Report.Assets.end() ? &*it : nullptr;
}

/**
 * A cooked asset's chunks as the package ships them: each read from its chunk file at the offset CHUNKS gives, decoded
 * (zstd) to its raw bytes and checked against its raw hash. Empty, with a failure recorded, when anything does not read.
 */
std::vector<std::vector<uint8>> ReadCookedChunks (const CCookedRegistry& Registry, const std::filesystem::path& Content, SAssetId64 Id)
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
		if (chunk.Offset + chunk.StoredSize > file.size())
		{
			ADD_FAILURE() << "chunk " << chunk.Id.Index << " lies outside its file";
			return {};
		}
		const std::span<const uint8> stored(file.data() + chunk.Offset, chunk.StoredSize);
		std::optional<std::vector<uint8>> raw = chunk.Codec == EChunkCodec::Zstd ? compression::DecompressZstd(stored, chunk.RawSize)
			: std::optional<std::vector<uint8>>(std::vector<uint8>(stored.begin(), stored.end()));
		if (!raw || hash::HashContent(*raw) != chunk.RawHash)
		{
			ADD_FAILURE() << "chunk " << chunk.Id.Index << " does not decode to its raw hash";
			return {};
		}
		chunks.push_back(std::move(*raw));
	}
	return chunks;
}


/**
 * A game importer for `.cookrawtex` files (a TGA image inside): the file's main asset is an frt.InputActionMap (a kind the
 * packager copies raw until M10; M8 used frt.Model, which M9a cooks), with one frt.Texture sub-asset, `variant:Linear`, that
 * the Texture builder builds. Any
 * game module may register such an importer. Registered for the test that uses it, and gone with it.
 */
class CScopedRawFileWithTextureImporter final : public IAssetImporter
{
public:
	CScopedRawFileWithTextureImporter ()
	{
		Desc.Name = "Test.CookRawFileWithTexture";
		Desc.Extensions = Extensions;
		Desc.AnalyzeVersion = SGuid::Parse("9f0a1b2c3d4e4f5a8b6c7d8e9f0a1b2c").value_or(SGuid {});
		Desc.MainType = EAssetTypeIndex::InputActionMap;
		Desc.bAvailable = true;
		reflect::SRegisterContext context;
		context.ModuleName = "Core-Test.CookTexture";
		for (uint8& byte : context.CodeStamp.Bytes)
		{
			byte = 0xC8u;
		}
		bRegistered = RegisterGameImporter(*this, context);
	}

	~CScopedRawFileWithTextureImporter () override { (void)UnregisterGameImporter(*this); }

	CScopedRawFileWithTextureImporter (const CScopedRawFileWithTextureImporter&) = delete;
	CScopedRawFileWithTextureImporter& operator= (const CScopedRawFileWithTextureImporter&) = delete;

	const SImporterDesc& GetInfo () const noexcept override { return Desc; }

	bool Analyze (const SAnalyzeInput&, const SResolvedSettings&, SAnalyzeResult& Out) const override
	{
		SSubEntryDecl& sub = Out.SubEntries.emplace_back();
		sub.Label = FString(Label);
		sub.SubId = MakeLabelSubId(Label);
		sub.Type = reflect::core_types::Get().Texture;
		return true;
	}

	// The Texture builder for the sub-asset alone: the main asset is copied raw.
	void GetBuilds (const SAnalyzeResult& Analysis, std::vector<SBuildRequest>& Out) const override
	{
		for (const SSubEntryDecl& sub : Analysis.SubEntries)
		{
			Out.push_back(SBuildRequest { TextureBuilderName, sub.SubId });
		}
	}

	static constexpr FStringLiteral Label = "variant:Linear";
	bool bRegistered = false;

private:
	static constexpr FStringLiteral Extensions[] = { ".cookrawtex" };
	SImporterDesc Desc {};
};


// ---------------- The fixture ----------------

class CookTextureTest : public ::testing::Test
{
protected:
	void SetUp () override
	{
#if !FRT_WITH_DEV_TOOLS
		GTEST_SKIP() << "the cooker and the Texture builder are dev tools: Release hosts mount a cook, they never make one";
#else
		// Named after the test's line, as CookTest's trees are: the copies stay well inside MAX_PATH.
		const ::testing::TestInfo* test = ::testing::UnitTest::GetInstance()->current_test_info();
		Tree = std::make_unique<test::rules::CRulesTree>(FString::Format("Текстури кук 纹理 {}", test->line()).View());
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

	// A file at Mount path /Project/<Relative> with its meta: that GUID, MetaLines (a `FormerPaths:` line) and Settings' lines
	// under `Settings:` when given.
	void WriteAsset (FStringView MountPath, const char* Guid, std::span<const uint8> Bytes, FStringView Settings = {},
		FStringView MetaLines = {}) const
	{
		ASSERT_TRUE(MountPath.StartsWith("/Project/"));
		const std::filesystem::path path = Tree->Tree.ProjectContent() / MountPath.RightChop(9u).ToPath();
		ASSERT_TRUE(platform::WriteFileBytes(path, Bytes)) << FString::FromPath(path).CStr();
		FString meta = FString::Format("FormatVersion: 1\nGuid: {}\n{}", Guid, MetaLines);
		if (!Settings.IsEmpty())
		{
			meta.Append("Settings:\n");
			for (const FStringView line : Settings.Lines())
			{
				meta.AppendFormat("  {}\n", line);
			}
		}
		std::filesystem::path metaPath = path;
		metaPath += ".meta";
		ASSERT_TRUE(platform::WriteFileText(metaPath, meta)) << FString::FromPath(metaPath).CStr();
	}

	// The noise image (with Settings and NoiseMetaLines for its meta), the 4x4 tile, and when bMaterial the material: its
	// albedo the noise image, its metallic-roughness the noise image's variant:Linear (when Settings lists it, else the
	// image), its normal the tile.
	void WriteTexturedProject (FStringView Settings, bool bMaterial, FStringView NoiseMetaLines = {}) const
	{
		WriteAsset(NoisePath, NoiseGuid, MakeTga(NoiseWidth, NoiseHeight, MakeNoise(NoiseWidth, NoiseHeight, 7u)), Settings, NoiseMetaLines);
		WriteAsset(TilePath, TileGuid, MakeTga(4u, 4u, MakeNoise(4u, 4u, 8u)));
		if (bMaterial)
		{
			const FString variant = Settings.Contains("Linear") ? FString(", sub: \"variant:Linear\"") : FString();
			WriteAsset(MaterialPath, MaterialGuid, FString::Format("$type: frt.Material\n$version: 4\nalbedo: {{ texture: {{ $asset: {}, path: {} }} }}\n"
				"metallicRoughnessTexture: {{ $asset: {}{}, path: {} }}\nnormal: {{ texture: {{ $asset: {}, path: {} }} }}\n", NoiseGuid, NoisePath,
				NoiseGuid, variant, NoisePath, TileGuid, TilePath).View().AsBytes());
		}
	}

	// Under NeverRules: the 4x4 tile image at TexturePath, the base material (Cook: Never) whose albedo is that image, and the
	// material derived from it, which sets no texture of its own: its Header imports the image through `base:` alone.
	void WriteBaseAndDerived (FStringView TexturePath) const
	{
		Tree->WriteProjectRules(NeverRules);
		WriteAsset(TexturePath, TileGuid, MakeTga(4u, 4u, MakeNoise(4u, 4u, 8u)));
		WriteAsset(BasePath, BaseGuid, FString::Format("$type: frt.Material\n$version: 4\nalbedo: {{ texture: {{ $asset: {}, path: {} }} }}\n", TileGuid,
			TexturePath).View().AsBytes());
		WriteAsset(DerivedPath, DerivedGuid, FString::Format("$type: frt.Material\n$version: 4\nbase: {{ $asset: {}, path: {} }}\nroughness: 0.5\n",
			BaseGuid, BasePath).View().AsBytes());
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

/**
 * Checks the cooked texture Id against Width x Height in Space: its Header through ReadCookedContainer and
 * ReadCookedTexturePayload, its bulk chunks at 4 KiB boundaries with PlanTextureChunks' sizes (the bulk table and CHUNKS
 * agreeing), and its mip 0 gathered back from them equal to Texels. Returns the mip 0 tight bytes read back.
 */
std::vector<uint8> ExpectCookedTexture (const CCookedRegistry& Registry, const std::filesystem::path& Content, SAssetId64 Id, uint32 Width,
	uint32 Height, ETextureColorSpace Space, std::span<const uint8> Texels)
{
	const std::optional<uint32> record = Registry.FindRecord(Id);
	if (!record)
	{
		ADD_FAILURE() << "no record " << FString::Format("{:016x}", Id.Value).CStr();
		return {};
	}
	EXPECT_EQ(Registry.Find(Id)->AssetType, EAssetTypeIndex::Texture);
	EXPECT_EQ(Registry.GetRecordFlags(*record) & cooked_registry::RecordFlagRaw, 0u) << "a cooked texture has no raw record";
	STexturePlan plan;
	FString error;
	EXPECT_TRUE(PlanTextureChunks(Width, Height, ComputeTextureMipCount(Width, Height), plan, &error)) << error.CStr();
	const auto [first, count] = Registry.GetChunkRange(*record);
	EXPECT_EQ(count, 1u + plan.Chunks.size()) << "its Header and one chunk per planned range";
	for (uint32 c = 1u; c < count && c - 1u < plan.Chunks.size(); ++c)
	{
		const SCookedChunk& chunk = Registry.GetChunks()[first + c];
		EXPECT_EQ(chunk.Id.Kind, EIoChunkKind::Bulk) << "chunk " << c;
		EXPECT_EQ(chunk.Offset % LooseChunkAlignment, 0u) << "chunk " << c << " starts at a 4 KiB boundary";
		EXPECT_EQ(chunk.RawSize, plan.Chunks[c - 1u].RawSize) << "chunk " << c << " (" << GetTextureChunkName(plan.Chunks[c - 1u]).CStr()
			<< ") is its range's footprint total";
	}
	const std::vector<std::vector<uint8>> chunks = ReadCookedChunks(Registry, Content, Id);
	if (chunks.size() != count || chunks.empty())
	{
		ADD_FAILURE() << "the chunks do not read back";
		return {};
	}
	SCookedContainerView container;
	EXPECT_TRUE(ReadCookedContainer(chunks[0], container, error)) << error.CStr();
	SCookedTexture texture;
	EXPECT_TRUE(ReadCookedTexturePayload(container, texture, error)) << error.CStr();
	EXPECT_EQ(texture.Width, Width);
	EXPECT_EQ(texture.Height, Height);
	EXPECT_EQ(texture.ColorSpace, Space);
	EXPECT_EQ(texture.GetMipCount(), plan.MipCount);
	EXPECT_EQ(texture.FootprintBytes, plan.FootprintBytes);
	EXPECT_EQ(container.BulkCount, count - 1u);
	for (uint32 b = 0u; b < container.BulkCount && b + 1u < count; ++b)
	{
		const SCookedBulkEntry entry = container.GetBulk(b);
		EXPECT_EQ(entry.Index, b + 1u);
		EXPECT_EQ(entry.Destination, CookedDestinationGpuTexture);
		EXPECT_EQ(entry.RawSize, Registry.GetChunks()[first + 1u + b].RawSize) << "the bulk table names the chunk CHUNKS has";
	}
	std::vector<std::span<const uint8>> bulk;
	for (uint32 c = 1u; c < chunks.size(); ++c)
	{
		bulk.emplace_back(chunks[c]);
	}
	std::vector<uint8> mip0;
	EXPECT_TRUE(ReadTextureMipTight(plan, 0u, bulk, mip0));
	EXPECT_TRUE(std::equal(mip0.begin(), mip0.end(), Texels.begin(), Texels.end())) << "mip 0 as shipped is the image's texels";
	return mip0;
}
}


TEST_F(CookTextureTest, TexturesAreCookedChunksWithFootprintSizesReadableHeadersAndTheSourceTexelsAndNoRawRecord)
{
	WriteTexturedProject({}, false);
	StartRegistry();
	CBuildService& service = MakeService();
	const std::filesystem::path output = GetCookedDir(ProjectDir(), ETarget::Win64_D3D12);
	const SCookResult result = Cook(service, output);
	ASSERT_TRUE(result.bSucceeded) << DescribeProblems(result.Problems).CStr();

	// Both images cooked as frt.Texture, raw and stored bytes reported (the per-type totals include them).
	for (const FStringView path : { FStringView(NoisePath), FStringView(TilePath) })
	{
		const SCookReportAsset* asset = FindAsset(result, path);
		ASSERT_NE(asset, nullptr) << FString(path).CStr();
		EXPECT_EQ(asset->AssetType, "frt.Texture");
		EXPECT_GT(asset->RawBytes, 0u);
		EXPECT_GT(asset->StoredBytes, 0u);
	}
	const std::vector<SCookReportTotal> totals = GetCookReportTypeTotals(result.Report);
	const auto texturesTotal = std::find_if(totals.begin(), totals.end(), [] (const SCookReportTotal& Total) { return Total.Name == "frt.Texture"; });
	ASSERT_NE(texturesTotal, totals.end());
	EXPECT_EQ(texturesTotal->Assets, 2u);
	EXPECT_EQ(texturesTotal->RawBytes, FindAsset(result, NoisePath)->RawBytes + FindAsset(result, TilePath)->RawBytes);
	EXPECT_TRUE(result.Report.Raw.empty());
	EXPECT_EQ(result.RawRecords, 0u);
	EXPECT_EQ(result.CookedSources, (std::vector<FString> { FString(TilePath), FString(NoisePath) })) << "the images, in byte order";

	CCookedRegistry registry;
	SDiagnostic error;
	ASSERT_TRUE(registry.Mount(output / "Content", ETarget::Win64_D3D12, &error)) << error.Message.CStr();
	for (uint32 record = 0u; record < registry.GetRecordCount(); ++record)
	{
		EXPECT_EQ(registry.GetRecordFlags(record) & cooked_registry::RecordFlagRaw, 0u) << "no raw record";
	}
	const std::vector<uint8> noise = MakeNoise(NoiseWidth, NoiseHeight, 7u);
	(void)ExpectCookedTexture(registry, output / "Content", IdOfGuid(NoiseGuid), NoiseWidth, NoiseHeight, ETextureColorSpace::Srgb, noise);
	(void)ExpectCookedTexture(registry, output / "Content", IdOfGuid(TileGuid), 4u, 4u, ETextureColorSpace::Srgb, MakeNoise(4u, 4u, 8u));
	EXPECT_EQ(registry.GetChunkRange(*registry.FindRecord(IdOfGuid(NoiseGuid))).second, 4u) << "Header, Mip0, Mip1, Tail";
	EXPECT_EQ(registry.ResolvePath(NoisePath), IdOfGuid(NoiseGuid));
	EXPECT_EQ(registry.ResolvePath(TilePath), IdOfGuid(TileGuid));
}

TEST_F(CookTextureTest, AVariantIsCookedAsItsOwnAssetWithItsOwnChunkFileAndPathAndAMaterialsImportsResolveToTheCookedTextures)
{
	// The image was moved here from Старі/ (its meta keeps the old path): dev resolves the old path, and with the label its
	// variant, to them; so does the cook.
	WriteTexturedProject("Variants: Linear", true, "FormerPaths: [ /Project/Старі/Шум.tga ]\n");
	StartRegistry();
	CBuildService& service = MakeService();
	const std::filesystem::path output = GetCookedDir(ProjectDir(), ETarget::Win64_D3D12);
	const SCookResult result = Cook(service, output);
	ASSERT_TRUE(result.bSucceeded) << DescribeProblems(result.Problems).CStr();

	// The report: the image, its variant (its path "file#variant:Linear"), the tile and the material; the image once in
	// CookedSources.txt with the material and the tile.
	const FString variantPath = FString::Format("{}#variant:Linear", NoisePath);
	const SCookReportAsset* variant = FindAsset(result, variantPath.View());
	ASSERT_NE(variant, nullptr) << "the variant is cooked";
	EXPECT_EQ(variant->AssetType, "frt.Texture");
	EXPECT_EQ(variant->Id, FString::Format("{:016x}", IdOfGuid(NoiseGuid, "variant:Linear").Value));
	EXPECT_EQ(variant->Instigator, "AllIncluded");
	EXPECT_EQ(result.Report.Assets.size(), 4u);
	EXPECT_EQ(result.CookedSources, (std::vector<FString> { FString(MaterialPath), FString(TilePath), FString(NoisePath) }));
	EXPECT_EQ(result.RawRecords, 0u);

	CCookedRegistry registry;
	SDiagnostic error;
	ASSERT_TRUE(registry.Mount(output / "Content", ETarget::Win64_D3D12, &error)) << error.Message.CStr();
	EXPECT_EQ(registry.GetRecordCount(), 4u);
	const SAssetId64 image = IdOfGuid(NoiseGuid);
	const SAssetId64 linear = IdOfGuid(NoiseGuid, "variant:Linear");
	const std::vector<uint8> noise = MakeNoise(NoiseWidth, NoiseHeight, 7u);
	const std::vector<uint8> imageMip0 = ExpectCookedTexture(registry, output / "Content", image, NoiseWidth, NoiseHeight, ETextureColorSpace::Srgb, noise);
	const std::vector<uint8> linearMip0 = ExpectCookedTexture(registry, output / "Content", linear, NoiseWidth, NoiseHeight, ETextureColorSpace::Linear,
		noise);
	EXPECT_EQ(imageMip0, linearMip0) << "the same mip 0 bytes in either space";
	EXPECT_TRUE(std::filesystem::exists(output / "Content" / GetLooseChunkPath(linear).ToPath())) << "its own chunk file";
	EXPECT_NE(GetLooseChunkPath(linear), GetLooseChunkPath(image));
	EXPECT_EQ(registry.GetAssetId(*registry.FindRecord(linear)), (SAssetId { MakeGuid(NoiseGuid), MakeSubId("variant:Linear") }));
	EXPECT_EQ(registry.ResolvePath(variantPath.View()), linear) << "its own PATHS entry, file#label";
	EXPECT_EQ(registry.ResolvePath(NoisePath), image);
	EXPECT_EQ(registry.ResolvePath("/Project/Старі/Шум.tga#variant:Linear"), linear) << "its file's former path, with the label";
	EXPECT_EQ(registry.ResolvePath("/project/старі/шум.TGA#variant:Linear"), linear) << "under the portable fold";
	EXPECT_EQ(registry.ResolvePath("/Project/Старі/Шум.tga"), image);
	const CRegistryView& view = Registry->Live();
	const std::optional<SRecordId> devRecord = view.FindByPath("/Project/Старі/Шум.tga#variant:Linear");
	SAssetData dev;
	ASSERT_TRUE(devRecord.has_value() && view.GetRecord(*devRecord, dev)) << "the premise: dev resolves it";
	EXPECT_EQ(dev.Id64, linear);
	EXPECT_FALSE(registry.ResolvePath(FString::Format("{}#variant:Normal", NoisePath).View()).has_value());

	// The material's Header imports the image, its variant and the tile: each a cooked texture record of the package.
	const std::vector<std::vector<uint8>> material = ReadCookedChunks(registry, output / "Content", IdOfGuid(MaterialGuid));
	ASSERT_EQ(material.size(), 1u);
	SCookedContainerView container;
	FString readError;
	ASSERT_TRUE(ReadCookedContainer(material[0], container, readError)) << readError.CStr();
	std::vector<SAssetId64> imports;
	for (uint32 i = 0u; i < container.ImportCount; ++i)
	{
		const SCookedImport import = container.GetImport(i);
		imports.push_back(MakeAssetId64(SAssetId { import.Guid, import.SubId }));
	}
	std::sort(imports.begin(), imports.end(), [] (SAssetId64 A, SAssetId64 B) { return A.Value < B.Value; });
	std::vector<SAssetId64> expected { image, linear, IdOfGuid(TileGuid) };
	std::sort(expected.begin(), expected.end(), [] (SAssetId64 A, SAssetId64 B) { return A.Value < B.Value; });
	EXPECT_EQ(imports, expected);
	for (const SAssetId64 id : imports)
	{
		const std::optional<SCatalogEntry> entry = registry.Find(id);
		ASSERT_TRUE(entry.has_value()) << FString::Format("{:016x}", id.Value).CStr();
		EXPECT_EQ(entry->AssetType, EAssetTypeIndex::Texture);
		EXPECT_GT(registry.GetChunkRange(*registry.FindRecord(id)).second, 1u) << "cooked, with its mips";
	}
}

TEST_F(CookTextureTest, AVariantNamedThroughItsTexturesConsolidatedGuidResolvesInThePackageToTheCookedVariantAsInDev)
{
	// The tile absorbed RetiredGuid (a consolidation, or a KeepAliasB repair: its meta lists the GUID under Aliases), and the
	// material still names that GUID, once for the image and once with the variant's label. Builders keep imports as
	// authored, so the material's Header imports {Retired, 0} and {Retired, variant:Linear}, and a payload's ids are
	// ResolveAlias of those. Dev resolves both (a whole-GUID alias covers every sub-entry, §4.6's SAssetId{B,*});
	// the package must resolve both to the same cooked records.
	WriteAsset(TilePath, TileGuid, MakeTga(4u, 4u, MakeNoise(4u, 4u, 8u)), "Variants: Linear",
		FString::Format("Aliases: [ {} ]\n", RetiredGuid).View());
	WriteAsset(MaterialPath, MaterialGuid, FString::Format("$type: frt.Material\n$version: 4\nalbedo: {{ texture: {{ $asset: {}, path: {} }} }}\n"
		"metallicRoughnessTexture: {{ $asset: {}, sub: \"variant:Linear\", path: {} }}\n", RetiredGuid, TilePath, RetiredGuid, TilePath).View().AsBytes());
	StartRegistry();
	CBuildService& service = MakeService();
	const std::filesystem::path output = GetCookedDir(ProjectDir(), ETarget::Win64_D3D12);
	const SCookResult result = Cook(service, output);
	ASSERT_TRUE(result.bSucceeded) << DescribeProblems(result.Problems).CStr();

	const SAssetId64 image = IdOfGuid(TileGuid);
	const SAssetId64 linear = IdOfGuid(TileGuid, "variant:Linear");
	const SAssetId64 retiredImage = IdOfGuid(RetiredGuid);
	const SAssetId64 retiredLinear = IdOfGuid(RetiredGuid, "variant:Linear");
	// The premise: dev resolves the retired GUID, with and without the label, to the tile and its variant.
	const CRegistryCatalog dev(*Registry);
	ASSERT_EQ(dev.ResolveAlias(retiredImage), image);
	ASSERT_EQ(dev.ResolveAlias(retiredLinear), linear);

	CCookedRegistry registry;
	SDiagnostic error;
	ASSERT_TRUE(registry.Mount(output / "Content", ETarget::Win64_D3D12, &error)) << error.Message.CStr();
	ASSERT_TRUE(registry.FindRecord(image).has_value());
	ASSERT_TRUE(registry.FindRecord(linear).has_value()) << "the variant is cooked";
	EXPECT_EQ(registry.ResolveAlias(retiredImage), image) << "the consolidated GUID";
	EXPECT_EQ(registry.ResolveAlias(retiredLinear), linear) << "the consolidated GUID with the variant's label: the cooked variant, as in dev";
	EXPECT_FALSE(registry.ResolveAlias(IdOfGuid(RetiredGuid, "variant:Normal")).IsValid()) << "a variant the texture does not have";
	EXPECT_FALSE(registry.FindRecord(retiredLinear).has_value()) << "an alias is no record";

	// Every import of the material's Header resolves in the package to the cooked record dev resolves it to.
	const std::vector<std::vector<uint8>> material = ReadCookedChunks(registry, output / "Content", IdOfGuid(MaterialGuid));
	ASSERT_EQ(material.size(), 1u);
	SCookedContainerView container;
	FString readError;
	ASSERT_TRUE(ReadCookedContainer(material[0], container, readError)) << readError.CStr();
	std::vector<SAssetId64> imports;
	for (uint32 i = 0u; i < container.ImportCount; ++i)
	{
		const SCookedImport import = container.GetImport(i);
		imports.push_back(MakeAssetId64(SAssetId { import.Guid, import.SubId }));
	}
	std::sort(imports.begin(), imports.end(), [] (SAssetId64 A, SAssetId64 B) { return A.Value < B.Value; });
	std::vector<SAssetId64> expected { retiredImage, retiredLinear };
	std::sort(expected.begin(), expected.end(), [] (SAssetId64 A, SAssetId64 B) { return A.Value < B.Value; });
	ASSERT_EQ(imports, expected) << "the Header keeps the authored ids";
	for (const SAssetId64 id : imports)
	{
		const SAssetId64 canonical = registry.ResolveAlias(id);
		EXPECT_EQ(canonical, dev.ResolveAlias(id)) << FString::Format("{:016x}", id.Value).CStr();
		const std::optional<SCatalogEntry> entry = registry.Find(canonical);
		ASSERT_TRUE(entry.has_value()) << FString::Format("{:016x}", id.Value).CStr();
		EXPECT_EQ(entry->AssetType, EAssetTypeIndex::Texture);
	}
}

TEST_F(CookTextureTest, AHeadlessCookAfterAD3D12CookCooksNoTextureDecodesNoImageAndPassesCook001ForTheMaterialsImports)
{
	WriteTexturedProject("Variants: Linear", true);
	StartRegistry();
	{
		CBuildService& service = MakeService({ .Target = ETarget::Win64_D3D12 });
		const SCookResult d3d12 = Cook(service, GetCookedDir(ProjectDir(), ETarget::Win64_D3D12));
		ASSERT_TRUE(d3d12.bSucceeded) << DescribeProblems(d3d12.Problems).CStr();
		EXPECT_EQ(d3d12.Report.Assets.size(), 4u);
		Services.clear();   // its BuildState is committed and closed before the next service reads it
	}
	const uint64 decodedBefore = GetImagesDecodedCount();
	CBuildService& service = MakeService({ .Target = ETarget::Win64_Headless });
	const std::filesystem::path output = GetCookedDir(ProjectDir(), ETarget::Win64_Headless);
	const SCookResult result = Cook(service, output);
	ASSERT_TRUE(result.bSucceeded) << "the material's texture imports are target-excluded, which passes COOK001:" << DescribeProblems(result.Problems).CStr();
	EXPECT_EQ(GetImagesDecodedCount(), decodedBefore) << "no texture is built for Win64-Headless";

	// The material alone is cooked; the image, its variant and the tile are excluded by the target, each saying why.
	ASSERT_EQ(result.Report.Assets.size(), 1u);
	EXPECT_EQ(result.Report.Assets[0].Path, MaterialPath);
	for (const FString& path : { FString(NoisePath), FString::Format("{}#variant:Linear", NoisePath), FString(TilePath) })
	{
		const auto excluded = std::find_if(result.Report.Excluded.begin(), result.Report.Excluded.end(), [&] (const SCookReportExcluded& Entry)
		{
			return Entry.Path == path;
		});
		ASSERT_NE(excluded, result.Report.Excluded.end()) << path.CStr();
		EXPECT_EQ(excluded->AssetType, "frt.Texture");
		EXPECT_EQ(excluded->Reason, "the Texture builder needs an RHI, and target Win64-Headless has none");
	}
	EXPECT_EQ(result.Report.Excluded.size(), 3u);
	// CookedSources.txt lists the images with the material: the target needs them in no form, so the packager copies none.
	EXPECT_EQ(result.CookedSources, (std::vector<FString> { FString(MaterialPath), FString(TilePath), FString(NoisePath) }));

	CCookedRegistry registry;
	SDiagnostic error;
	ASSERT_TRUE(registry.Mount(output / "Content", ETarget::Win64_Headless, &error)) << error.Message.CStr();
	EXPECT_EQ(registry.GetRecordCount(), 1u) << "the material only: no texture record, raw or cooked";
	for (const SAssetId64 id : { IdOfGuid(NoiseGuid), IdOfGuid(NoiseGuid, "variant:Linear"), IdOfGuid(TileGuid) })
	{
		EXPECT_FALSE(registry.FindRecord(id).has_value());
		EXPECT_FALSE(std::filesystem::exists(output / "Content" / GetLooseChunkPath(id).ToPath()));
	}
	EXPECT_EQ(result.RawRecords, 0u);
}

TEST_F(CookTextureTest, TwoCooksWithTexturesAndAVariantEachFromItsOwnEmptyDdcAreByteIdentical)
{
	WriteTexturedProject("Variants: Linear", true);
	StartRegistry();
	const std::filesystem::path outA = Tree->Tree.Root / "Кук A" / "Win64-D3D12";
	const std::filesystem::path outB = Tree->Tree.Root / "Кук B" / "Win64-D3D12";
	const SCookResult a = Cook(MakeService({ &MakeEmptyDdc("Порожній A"), false }), outA);
	ASSERT_TRUE(a.bSucceeded) << DescribeProblems(a.Problems).CStr();
	const SCookResult b = Cook(MakeService({ &MakeEmptyDdc("Порожній B"), false }), outB);
	ASSERT_TRUE(b.bSucceeded) << DescribeProblems(b.Problems).CStr();
	EXPECT_EQ(a.Builds.Builds, 4u) << "the image, its variant, the tile and the material, each into its empty DDC";
	EXPECT_EQ(b.Builds.Builds, 4u);
	EXPECT_EQ(a.CookId, b.CookId);
	EXPECT_TRUE(SameFiles(outA, outB));
}

TEST_F(CookTextureTest, ATextureWhoseImageDoesNotDecodeFailsTheCookWithBuild001AndMovesNothingIntoPlace)
{
	WriteAsset("/Project/Текстури/Зламана.png", NoiseGuid, MakeUndecodablePng());
	StartRegistry();
	CBuildService& service = MakeService();
	const std::filesystem::path output = GetCookedDir(ProjectDir(), ETarget::Win64_D3D12);
	const SCookResult result = Cook(service, output);
	EXPECT_FALSE(result.bSucceeded);
	ASSERT_EQ(result.Problems.size(), 1u) << DescribeProblems(result.Problems).CStr();
	EXPECT_EQ(result.Problems[0].Code, Build001);
	EXPECT_EQ(result.Problems[0].Subject, "/Project/Текстури/Зламана.png");
	EXPECT_TRUE(result.Problems[0].Message.View().StartsWith("its build failed: ")) << result.Problems[0].Message.CStr();
	EXPECT_TRUE(result.Problems[0].Message.Contains("stb_image cannot decode the image")) << "the builder's text: " << result.Problems[0].Message.CStr();
	EXPECT_FALSE(std::filesystem::exists(output)) << "a failed cook moves nothing into place";
}

// Decision 29: a sub-asset of a cooked kind joins the cook set only when its importer names a build for it. A glTF's
// external `image:` sub-asset (an frt.Texture) has none (M9a decision 14: its image file has a texture record of its own, and
// a reference names that), so a material that references it is COOK001 naming why and the file to reference (M9c decision
// 48) (the glTF holds no scene, so from M9a,
// which cooks models, its model's Translate fails too: a BUILD001 the case does not look at), where
// a reference to a texture's variant is satisfied (the case above). An embedded `image:` entry with no build - here a KTX2,
// which no texture builds from (M9c decision 46), in a glTF no material of which is built - has no file to name, and its
// COOK001 names every reason it can have (the registry does not tell them apart).
TEST_F(CookTextureTest, AReferenceToASubAssetOfACookedKindThatNothingBuildsIsCook001)
{
	WriteAsset("/Project/Моделі/Пісок.tga", TileGuid, MakeTga(4u, 4u, MakeNoise(4u, 4u, 9u)));
	WriteAsset(ModelPath, ModelGuid, FStringView(R"({"asset":{"version":"2.0"},"images":[{"name":"Sand","uri":"Пісок.tga"},)"
		R"({"name":"Packed","uri":"data:image/ktx2;base64,q0tUWCAyMLsNChoK"}]})").AsBytes());
	WriteAsset(MaterialPath, MaterialGuid, FString::Format("$type: frt.Material\n$version: 4\nalbedo: {{ texture: {{ $asset: {}, sub: \"image:Sand\", "
		"path: {} }} }}\nnormal: {{ texture: {{ $asset: {}, sub: \"image:Packed\", path: {} }} }}\n", ModelGuid, ModelPath, ModelGuid, ModelPath)
		.View().AsBytes());
	StartRegistry();
	ASSERT_TRUE(Registry->Live().Find(IdOfGuid(ModelGuid, "image:Sand")).has_value()) << "the premise: the model's image sub-entry";
	ASSERT_TRUE(Registry->Live().Find(IdOfGuid(ModelGuid, "image:Packed")).has_value()) << "the premise: the model's embedded image's sub-entry";
	CBuildService& service = MakeService();
	const std::filesystem::path output = GetCookedDir(ProjectDir(), ETarget::Win64_D3D12);
	SCookOptions options;
	options.bKeepGoing = true;
	const SCookResult result = Cook(service, output, options);
	EXPECT_FALSE(result.bSucceeded);
	const auto cook001At = [&result] (FStringView FieldPath)
	{
		return std::find_if(result.Problems.begin(), result.Problems.end(), [FieldPath] (const SDiagnostic& Problem)
		{
			return Problem.Code == Cook001 && Problem.FieldPath.View() == FieldPath;
		});
	};
	const auto cook001 = cook001At("albedo.texture");
	ASSERT_NE(cook001, result.Problems.end()) << DescribeProblems(result.Problems).CStr();
	EXPECT_EQ(cook001->Subject, MaterialPath);
	EXPECT_TRUE(cook001->Message.Contains(FString::Format("{}#image:Sand: reference the image file /Project/Моделі/Пісок.tga (its texture record)",
		ModelPath).View()))
		<< cook001->Message.CStr();
	const auto embedded = cook001At("normal.texture");
	ASSERT_NE(embedded, result.Problems.end()) << DescribeProblems(result.Problems).CStr();
	EXPECT_EQ(embedded->Subject, MaterialPath);
	EXPECT_TRUE(embedded->Message.Contains(FString::Format("{}#image:Packed: image:Packed has no build: an image embedded in the model that no "
		"built material uses or that is no PNG or JPEG, or a file no importer claims", ModelPath).View()))
		<< embedded->Message.CStr();
	EXPECT_EQ(FindAsset(result, FString::Format("{}#image:Sand", ModelPath).View()), nullptr) << "no member of the cook set";
	EXPECT_EQ(FindAsset(result, FString::Format("{}#image:Packed", ModelPath).View()), nullptr) << "no member of the cook set";
	EXPECT_NE(FindAsset(result, "/Project/Моделі/Пісок.tga"), nullptr) << "the image file itself is cooked";
	EXPECT_FALSE(std::filesystem::exists(output));
}

// The packager drops every file CookedSources.txt names, so the cook lists a file for its main asset alone - cooked, or
// target-excluded - never for a sub-asset's sake. A file whose main asset is copied raw (an frt.InputActionMap here, through a game
// importer) stays out of the list whether its built frt.Texture sub-asset is cooked (Win64-D3D12) or target-excluded
// (Win64-Headless, the builder needs an RHI), while a texture's image is listed in both (decision 34: a Win64-Headless
// package ships no image).
TEST_F(CookTextureTest, AFileWhoseMainAssetIsCopiedRawIsInCookedSourcesNeitherForItsCookedNorForItsTargetExcludedSubAsset)
{
	const CScopedRawFileWithTextureImporter importer;
	ASSERT_TRUE(importer.bRegistered);
	constexpr FStringLiteral rawPath = "/Project/Моделі/Скеля.cookrawtex";
	const std::vector<uint8> texels = MakeNoise(4u, 4u, 9u);
	WriteAsset(rawPath, ModelGuid, MakeTga(4u, 4u, texels));
	WriteAsset(TilePath, TileGuid, MakeTga(4u, 4u, MakeNoise(4u, 4u, 8u)));
	StartRegistry();
	const CRegistryView& view = Registry->Live();
	const std::optional<SRecordId> file = view.FindByPath(rawPath);
	const std::optional<SRecordId> sub = view.Find(SAssetId { MakeGuid(ModelGuid), MakeLabelSubId(CScopedRawFileWithTextureImporter::Label) });
	SAssetData fileData;
	SAssetData subData;
	ASSERT_TRUE(file && view.GetRecord(*file, fileData) && sub && view.GetRecord(*sub, subData)) << "the premise: the file and its sub-entry";
	ASSERT_EQ(fileData.AssetType, EAssetTypeIndex::InputActionMap);
	ASSERT_EQ(subData.AssetType, EAssetTypeIndex::Texture);
	const FString subPath = FString::Format("{}#{}", rawPath, CScopedRawFileWithTextureImporter::Label);

	// Win64-D3D12: the sub-asset is cooked (its own chunk file and record), the file is not listed.
	{
		CBuildService& service = MakeService({ .Target = ETarget::Win64_D3D12 });
		const std::filesystem::path output = GetCookedDir(ProjectDir(), ETarget::Win64_D3D12);
		const SCookResult result = Cook(service, output);
		ASSERT_TRUE(result.bSucceeded) << DescribeProblems(result.Problems).CStr();
		EXPECT_NE(FindAsset(result, subPath.View()), nullptr) << "the premise: the sub-asset is cooked";
		EXPECT_EQ(FindAsset(result, rawPath), nullptr) << "the main asset is no member of the cook set";
		EXPECT_EQ(result.CookedSources, (std::vector<FString> { FString(TilePath) })) << "the tile's image, not the file the packager copies raw";
		CCookedRegistry registry;
		SDiagnostic error;
		ASSERT_TRUE(registry.Mount(output / "Content", ETarget::Win64_D3D12, &error)) << error.Message.CStr();
		(void)ExpectCookedTexture(registry, output / "Content", IdOfGuid(ModelGuid, CScopedRawFileWithTextureImporter::Label), 4u, 4u,
			ETextureColorSpace::Linear, texels);
		Services.clear();   // its BuildState is committed and closed before the next service reads it
	}

	// Win64-Headless: the sub-asset is target-excluded, the file still not listed.
	CBuildService& service = MakeService({ .Target = ETarget::Win64_Headless });
	const SCookResult result = Cook(service, GetCookedDir(ProjectDir(), ETarget::Win64_Headless));
	ASSERT_TRUE(result.bSucceeded) << DescribeProblems(result.Problems).CStr();
	const auto excluded = std::find_if(result.Report.Excluded.begin(), result.Report.Excluded.end(), [&] (const SCookReportExcluded& Entry)
	{
		return Entry.Path == subPath;
	});
	ASSERT_NE(excluded, result.Report.Excluded.end()) << "the premise: the sub-asset is target-excluded";
	EXPECT_EQ(excluded->Reason, "the Texture builder needs an RHI, and target Win64-Headless has none");
	EXPECT_EQ(result.CookedSources, (std::vector<FString> { FString(TilePath) })) << "the tile's image, not the file the packager copies raw";
}

// A material's Header imports the textures it inherits through `base:` as well as its own (the Material builder merges the
// base's surviving imports into its output's), but it has no registry edge to them - only the Build edge to its base, which
// the closure does not follow - so the closure never sees them. A base under `Cook: Never` with its texture beside it
// builds anyway (as the derived material's upstream): the derived material's import of that texture is COOK001 on the
// derived material, naming the texture and why it is not cooked, where a package would hold an import of an id its cooked
// registry lacks and render the material without its albedo (M7 shipped such a texture raw, through a raw record).
TEST_F(CookTextureTest, AMaterialsTextureImportThroughItsBaseIsCook001WhenTheTextureIsNotCooked)
{
	WriteBaseAndDerived(NeverTexturePath);
	StartRegistry();
	CBuildService& service = MakeService();
	const std::filesystem::path output = GetCookedDir(ProjectDir(), ETarget::Win64_D3D12);
	SCookOptions options;
	options.bKeepGoing = true;
	const SCookResult result = Cook(service, output, options);
	EXPECT_FALSE(result.bSucceeded);
	ASSERT_EQ(result.Problems.size(), 1u) << DescribeProblems(result.Problems).CStr();
	EXPECT_EQ(result.Problems[0].Code, Cook001);
	EXPECT_EQ(result.Problems[0].Subject, DerivedPath);
	EXPECT_TRUE(result.Problems[0].Message.Contains(FString::Format("{} → {}: Cook: Never (", DerivedPath, NeverTexturePath).View()))
		<< result.Problems[0].Message.CStr();
	EXPECT_TRUE(result.Problems[0].Message.Contains("base:")) << "it says where the import comes from: " << result.Problems[0].Message.CStr();
	EXPECT_NE(FindAsset(result, DerivedPath), nullptr) << "the derived material itself is cooked";
	EXPECT_EQ(FindAsset(result, NeverTexturePath), nullptr);
	EXPECT_FALSE(std::filesystem::exists(output)) << "a failed cook moves nothing into place";
}

// The same import of a texture that is cooked passes, and so does it for Win64-Headless, where the texture is
// target-excluded; the base itself, under `Cook: Never`, is no import of the derived material (its values are merged in).
TEST_F(CookTextureTest, AMaterialsTextureImportThroughItsBasePassesWhenTheTextureIsCookedOrTargetExcluded)
{
	WriteBaseAndDerived(TilePath);
	StartRegistry();
	{
		CBuildService& service = MakeService({ .Target = ETarget::Win64_D3D12 });
		const std::filesystem::path output = GetCookedDir(ProjectDir(), ETarget::Win64_D3D12);
		const SCookResult result = Cook(service, output);
		ASSERT_TRUE(result.bSucceeded) << DescribeProblems(result.Problems).CStr();
		EXPECT_NE(FindAsset(result, TilePath), nullptr);
		EXPECT_EQ(FindAsset(result, BasePath), nullptr) << "the base is not cooked";
		CCookedRegistry registry;
		SDiagnostic error;
		ASSERT_TRUE(registry.Mount(output / "Content", ETarget::Win64_D3D12, &error)) << error.Message.CStr();
		const std::vector<std::vector<uint8>> derived = ReadCookedChunks(registry, output / "Content", IdOfGuid(DerivedGuid));
		ASSERT_EQ(derived.size(), 1u);
		SCookedContainerView container;
		FString readError;
		ASSERT_TRUE(ReadCookedContainer(derived[0], container, readError)) << readError.CStr();
		std::vector<SAssetId64> imports;
		for (uint32 i = 0u; i < container.ImportCount; ++i)
		{
			imports.push_back(MakeAssetId64(SAssetId { container.GetImport(i).Guid, container.GetImport(i).SubId }));
		}
		EXPECT_EQ(imports, std::vector<SAssetId64> { IdOfGuid(TileGuid) }) << "the premise: the derived material imports its base's texture alone";
		EXPECT_TRUE(registry.FindRecord(IdOfGuid(TileGuid)).has_value());
		Services.clear();   // its BuildState is committed and closed before the next service reads it
	}
	CBuildService& service = MakeService({ .Target = ETarget::Win64_Headless });
	const SCookResult headless = Cook(service, GetCookedDir(ProjectDir(), ETarget::Win64_Headless));
	ASSERT_TRUE(headless.bSucceeded) << "the texture is target-excluded:" << DescribeProblems(headless.Problems).CStr();
	EXPECT_NE(FindAsset(headless, DerivedPath), nullptr);
	EXPECT_EQ(FindAsset(headless, TilePath), nullptr);
}
