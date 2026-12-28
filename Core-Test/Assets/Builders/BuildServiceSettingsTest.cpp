// The build service's main-thread fast path for an importer with settings (Assets/Pipeline/BuildService.h; M8 decision 25,
// piece P8), over a scratch project of PNGs with non-ASCII paths and a DDC of its own (never the machine's). The files are
// claimed by a texture-like test importer - frt.TextureSettings, every field Analyze-relevant, Analyze the Texture
// importer's own - whose step is built by a texture-like test builder that keys every setting (so nothing here waits for
// K8's Texture builder), and a model-like one by an importer with frt.GltfSettings (every field Analyze-relevant too since
// M9a decision 11). Invariants:
// - a warm texture-like step, in a new owner service and in a read-only one over the same BuildState, is a main-thread
//   state hit: Ready from Ensure itself, no step on a worker (so no source read), no build, no read hook, no DDC read;
//   every entry carries the record's AnalyzeStamp it was built for; the owner keys it with the KeyBlob read when it
//   started, reading no BuildState record on the main thread;
// - a rule edit of ColorSpace and then a meta edit each give the record another stamp and make the step a worker rebuild
//   with the new value, which records the new stamp, so the next start hits on the main thread again;
// - an entry without a stamp (from before M8: one with stamp 0, or one in a log of format version 2, which a read-only
//   run reads and its owner rewrites in version 3) goes to a worker once - a state hit, no build - appends the stamp,
//   and then hits on the main thread;
// - an entry with the record's stamp whose KeyBlob the log lost goes to a worker once, which records it again, blob and
//   all, and then hits on the main thread;
// - an entry records the stamp of the settings it was keyed with, not the record's when the registry has not analyzed the
//   meta yet: after such a build and a revert of the meta, the step goes to a worker and serves the reverted settings'
//   output, never the edit's from the main thread;
// - a model-like step - an importer with frt.GltfSettings, Model.Gltf's settings type, all relevant since M9a (decision 11) -
//   takes the same fast path: warm, a main-thread state hit with no source read; a meta edit of ScaleFactor or Tangents
//   gives the record another stamp and a worker rebuild with the new value, and the next start hits on the main thread;
// - an importer whose settings are not all Analyze-relevant (a test's own settings type: no Core importer's settings are
//   since M9a made Model.Gltf's all relevant) keeps the worker path;
// - a key holds the RebuildNonce of the file's meta, and without one it has exactly the fields it always had: a new nonce
//   builds the file's step once more, taking it out finds the output of before, and the start after either hits on the main
//   thread. For a file whose importer has no settings the same holds, whatever the registry knew of its meta.
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <span>
#include <system_error>
#include <vector>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Builders/TestBuilders.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Reflect/ScopedTestTypes.h"

#include "Assets/AssetRegistry.h"
#include "Assets/BuildState.h"
#include "Assets/BuildSystem.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/KeyWriter.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Pipeline/BuilderRegistry.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Assets/RecordFrames.h"
#include "Assets/Registry/RegistryTables.h"
#include "Assets/Runtime/AssetHeap.h"
#include "BuildConfig.h"
#include "Hash/Compression.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;


// A settings type whose fields are not all Analyze-relevant: Mode is, Lod is not. Model.Gltf's frt.GltfSettings was this
// case until M9a made every field of it relevant (decision 11), and no Core importer's settings type is one since.
namespace build_settings_test
{
struct SPartlyRelevantSettings
{
	FString Mode = FString("Plain");
	FString Lod;
};
}


FRT_DECLARE_TYPE(build_settings_test::SPartlyRelevantSettings, "SettingsTest.PartlyRelevantSettings");

FRT_REFLECT_STRUCT(build_settings_test::SPartlyRelevantSettings, meta::ImporterSettings)
	FRT_FIELD(Mode, meta::AnalyzeRelevant)
	FRT_FIELD(Lod)
FRT_REFLECT_END()


namespace
{
// ---------------- PNGs ----------------

uint32 Crc32 (std::span<const uint8> Bytes) noexcept
{
	uint32 crc = 0xFFFFFFFFu;
	for (const uint8 byte : Bytes)
	{
		crc ^= byte;
		for (uint32 bit = 0u; bit < 8u; ++bit)
		{
			crc = (crc >> 1u) ^ (0xEDB88320u & (0u - (crc & 1u)));
		}
	}
	return ~crc;
}

void AppendU32BE (std::vector<uint8>& Out, uint32 Value)
{
	Out.insert(Out.end(), { uint8(Value >> 24u), uint8(Value >> 16u), uint8(Value >> 8u), uint8(Value) });
}

void AppendPngChunk (std::vector<uint8>& Out, const char (&Type)[5], std::span<const uint8> Data)
{
	AppendU32BE(Out, static_cast<uint32>(Data.size()));
	const size_t start = Out.size();
	Out.insert(Out.end(), Type, Type + 4);
	Out.insert(Out.end(), Data.begin(), Data.end());
	AppendU32BE(Out, Crc32(std::span<const uint8>(Out).subspan(start)));
}

// A 4x4 RGBA8 PNG whose pixels follow Seed: one stored (uncompressed) deflate block, every CRC and the Adler-32 right.
std::vector<uint8> MakePng (uint8 Seed)
{
	constexpr uint32 Side = 4u;
	std::vector<uint8> pixels;
	for (uint32 y = 0u; y < Side; ++y)
	{
		pixels.push_back(0u);   // filter: none
		for (uint32 x = 0u; x < Side; ++x)
		{
			pixels.insert(pixels.end(), { uint8(Seed + x * 40u), uint8(Seed + y * 40u), uint8(Seed ^ 0x5Au), 255u });
		}
	}
	uint32 a = 1u;
	uint32 b = 0u;
	for (const uint8 byte : pixels)
	{
		a = (a + byte) % 65521u;
		b = (b + a) % 65521u;
	}
	const uint16 length = static_cast<uint16>(pixels.size());
	std::vector<uint8> zlib = {
		0x78u, 0x01u, 0x01u, uint8(length), uint8(length >> 8u), uint8(~length), uint8(~length >> 8u)
	};
	zlib.insert(zlib.end(), pixels.begin(), pixels.end());
	AppendU32BE(zlib, (b << 16u) | a);

	std::vector<uint8> png = { 0x89u, 'P', 'N', 'G', 0x0Du, 0x0Au, 0x1Au, 0x0Au };
	std::vector<uint8> header;
	AppendU32BE(header, Side);
	AppendU32BE(header, Side);
	header.insert(header.end(), { 8u, 6u, 0u, 0u, 0u });   // 8 bits, RGBA
	AppendPngChunk(png, "IHDR", header);
	AppendPngChunk(png, "IDAT", zlib);
	AppendPngChunk(png, "IEND", {});
	return png;
}


// ---------------- The texture-like importer and builder ----------------

constexpr FStringLiteral TextureLikeExtensions[] = { ".tl.png" };
constexpr FStringLiteral ModelLikeExtensions[] = { ".ml.bin" };
constexpr FStringLiteral PartlyRelevantExtensions[] = { ".pr.bin" };
constexpr FStringLiteral kNoSettingsExtensions[] = { ".ns.bin" };
constexpr FStringLiteral TextureLikeBuilderName = "Test.TextureLike";


// Claims Extensions with SettingsType's settings and names the texture-like builder for the main asset. With
// bTextureAnalyze it analyzes as the Texture importer does (a PNG's header: an frt.Texture record with its tags);
// otherwise it records the file and reads nothing.
class CSettingsTestImporter final : public IAssetImporter
{
public:
	CSettingsTestImporter (
		FStringLiteral Name,
		std::span<const FStringLiteral> Extensions,
		FStringView Version,
		EAssetTypeIndex MainType,
		FStringLiteral SettingsType,
		bool bInTextureAnalyze)
		: bTextureAnalyze(bInTextureAnalyze)
	{
		Desc.Name = Name;
		Desc.Extensions = Extensions;
		Desc.AnalyzeVersion = SGuid::Parse(Version).value_or(SGuid {});
		Desc.MainType = MainType;
		Desc.SettingsType = SettingsType;
		Desc.bAvailable = true;
	}

	virtual const SImporterDesc& GetInfo () const noexcept override { return Desc; }

	virtual bool Analyze (
		const SAnalyzeInput& In,
		const SResolvedSettings& Settings,
		SAnalyzeResult& Out) const override
	{
		if (!bTextureAnalyze)
		{
			return true;
		}
		const IAssetImporter* const texture = FindAssetImporter("Texture");
		return texture != nullptr && texture->Analyze(In, Settings, Out);
	}

	virtual void GetBuilds (const SAnalyzeResult&, std::vector<SBuildRequest>& Out) const override
	{
		Out.push_back(SBuildRequest { TextureLikeBuilderName, 0u });
	}

private:
	SImporterDesc Desc {};
	bool bTextureAnalyze = false;
};


const CSettingsTestImporter GTextureLikeImporter(
	"Test.TextureLikeImporter",
	TextureLikeExtensions,
	"5b1c9d2e3f4a4b5c8d6e7f8091a2b3c4",
	EAssetTypeIndex::Texture,
	"frt.TextureSettings",
	true);
const CSettingsTestImporter GModelLikeImporter(
	"Test.ModelLikeImporter",
	ModelLikeExtensions,
	"6c2d0e3f4a5b4c6d9e7f8091a2b3c4d5",
	EAssetTypeIndex::Raw,
	"frt.GltfSettings",
	false);
// Registered by the one test that needs it, with its settings type (SetSettingsTypeForTest).
const CSettingsTestImporter GPartlyRelevantImporter(
	"Test.PartlyRelevantImporter",
	PartlyRelevantExtensions,
	"8e4f2a5b6c7d4e8fb09102a3b4c5d6e7",
	EAssetTypeIndex::Raw,
	"SettingsTest.PartlyRelevantSettings",
	false);
// Registered by the one test that needs it: an importer without settings.
const CSettingsTestImporter kNoSettingsImporter(
	"Test.NoSettingsImporter",
	kNoSettingsExtensions,
	"9f503b6c7d8e4f90a1b2c3d4e5f60718",
	EAssetTypeIndex::Raw,
	"",
	false);


/**
 * A texture-like builder (facet Rhi, as Texture's): it keys every resolved setting by its field name - over Texture's
 * settings that is ColorSpace, Mips, Compression, MaxSize and Variants - and writes Header = "texture-like" and each
 * setting as name=value, then the source bytes. Counts its builds (CTestBuilderBase).
 */
class CTextureLikeTestBuilder final : public test::CTestBuilderBase
{
public:
	CTextureLikeTestBuilder () noexcept
		: CTestBuilderBase(test::detail::MakeTestBuilderInfo(
			TextureLikeBuilderName,
			"7d3e1f4a5b6c4d7eaf8091a2b3c4d5e6",
			ETargetFacet::Rhi))
	{}

	virtual void WriteKeySettings (
		const SResolvedSettings& Settings,
		const STargetView& /*Target*/,
		CKeyWriter& Writer) const override
	{
		for (const SSettingValue& value : Settings.Values)
		{
			if (Settings.Table != nullptr && value.Field < Settings.Table->Fields.size())
			{
				Writer.WriteStr(Settings.Table->Fields[value.Field].Name, value.Text);
			}
		}
	}

	virtual EBuildResult Build (
		IBuildContext& Context,
		const SResolvedSettings& Settings,
		SBuildOutputs& Out) const override
	{
		CountBuild();
		if (Context.IsCancelled())
		{
			return EBuildResult::Cancelled;
		}
		std::vector<uint8>& header = Out.Add("Header");
		test::detail::AppendText(header, "texture-like");
		for (const SSettingValue& value : Settings.Values)
		{
			if (Settings.Table != nullptr && value.Field < Settings.Table->Fields.size())
			{
				test::detail::AppendText(
					header, FString::Format(" {}={}", Settings.Table->Fields[value.Field].Name, value.Text).View());
			}
		}
		test::detail::AppendText(header, "\n");
		test::detail::AppendBytes(header, Context.ReadSource());
		return EBuildResult::Ok;
	}
};


CTextureLikeTestBuilder GTextureLikeBuilder;

// The register context the importers and the builder arrive with: no module image, a CodeStamp of their own.
reflect::SRegisterContext MakeRegisterContext ()
{
	reflect::SRegisterContext context;
	context.ModuleName = "Core-Test";
	for (uint8& byte : context.CodeStamp.Bytes)
	{
		byte = 0x6Bu;
	}
	return context;
}

// The builder's ReadSource calls (BuildService.h's read hook), from any worker.
std::atomic<uint32> GSourceReads { 0u };

void CountSourceRead (const SBuildStepId& /*Step*/)
{
	GSourceReads.fetch_add(1u, std::memory_order_acq_rel);
}

std::vector<uint8> ReadBytes (const std::filesystem::path& Path)
{
	std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(Path);
	return bytes ? std::move(*bytes) : std::vector<uint8>();
}

bool Contains (std::span<const uint8> Bytes, FStringView Text)
{
	return FStringView(reinterpret_cast<const char*>(Bytes.data()), static_cast<uint32>(Bytes.size())).Contains(Text);
}

// A version-3 BuildState.log as a version-2 host (M6, M7) writes it: each step record without its AnalyzeStamp (its last
// 8 bytes here), framed again, under the version-2 header (Assets/BuildState.h). Empty, with a failure, if a record does
// not read.
std::vector<uint8> ToVersion2 (std::span<const uint8> Bytes)
{
	if (Bytes.size() < 8u)
	{
		ADD_FAILURE() << "no header";
		return {};
	}
	std::vector<uint8> version2(Bytes.begin(), Bytes.begin() + 8);
	version2[7] = '2';
	for (size_t offset = 8u; offset < Bytes.size();)
	{
		const std::optional<record_frames::SFrame> frame = record_frames::ReadFrame(Bytes, offset);
		if (!frame || frame->Payload.size() < 8u)
		{
			ADD_FAILURE() << "no record at " << offset;
			return {};
		}
		record_frames::AppendFrame(
			version2, frame->Kind,
			frame->Kind == 1u ? frame->Payload.first(frame->Payload.size() - 8u) : frame->Payload);
		offset += frame->Size;
	}
	return version2;
}

// Zeroes every KeyBlob record of the BuildState.log at Path in place, through a handle of its own (an owner service may
// hold the log open: it shares reading and writing), as a crash leaves a log's last-written bytes on this machine.
// Returns how many it zeroed.
size_t ZeroKeyBlobRecords (const std::filesystem::path& Path)
{
	const std::vector<uint8> bytes = ReadBytes(Path);
	std::vector<std::pair<size_t, size_t>> blobs;
	for (size_t offset = 8u; offset < bytes.size();)
	{
		const std::optional<record_frames::SFrame> frame = record_frames::ReadFrame(bytes, offset);
		if (!frame)
		{
			ADD_FAILURE() << "no record at " << offset;
			return 0u;
		}
		if (frame->Kind == 2u)
		{
			blobs.emplace_back(offset, frame->Size);
		}
		offset += frame->Size;
	}
	std::fstream file(Path, std::ios::in | std::ios::out | std::ios::binary);
	EXPECT_TRUE(file.is_open());
	for (const auto& [offset, size] : blobs)
	{
		const std::vector<char> zeros(size, '\0');
		file.seekp(static_cast<std::streamoff>(offset));
		file.write(zeros.data(), static_cast<std::streamsize>(zeros.size()));
	}
	file.flush();
	EXPECT_TRUE(file.good());
	return blobs.size();
}

constexpr FStringLiteral RockGuid = "a1b2c3d4e5f647a8b9c0d1e2f3a4b5c6";
constexpr FStringLiteral MossGuid = "b2c3d4e5f6a748b9c0d1e2f3a4b5c6d7";


// ---------------- The fixture ----------------


class BuildServiceSettingsTest : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
#if !FRT_WITH_DEV_TOOLS
		GTEST_SKIP() << "the build service is a dev tool: Release hosts read cooked chunks and register no builder";
#else
		const ::testing::TestInfo* test = ::testing::UnitTest::GetInstance()->current_test_info();
		Tree = std::make_unique<test::rules::CRulesTree>(FString::Format("Налаштування 设置 {}", test->name()).View());
		Tree->WriteEngineRules("FormatVersion: 1\n");
		Tree->WriteProjectRules("FormatVersion: 1\n");
		FString error;
		ASSERT_TRUE(Ddc.Open(Tree->Tree.Root / FStringView("Кеш DDC 缓存").ToPath(), &error)) << error.CStr();
		Pool = std::make_unique<jobs::CWorkerPool>(jobs::SWorkerPoolDesc { .ThreadCount = 4u });
		static const reflect::SRegisterContext context = MakeRegisterContext();
		bRegistered = true;   // TearDown unregisters whatever did register (an unregistered one is refused harmlessly)
		ASSERT_TRUE(RegisterGameImporter(GTextureLikeImporter, context));
		ASSERT_TRUE(RegisterGameImporter(GModelLikeImporter, context));
		ASSERT_TRUE(CBuilderRegistry::Get().RegisterModule(GTextureLikeBuilder, context));
		GTextureLikeBuilder.ResetBuildCount();
		GSourceReads.store(0u, std::memory_order_release);
		// Two textures with metas (their ids stay whatever the metas say), one model-like file.
		WriteContent("Текстури/Rock.tl.png", MakePng(10u));
		WriteContent("Текстури/Moss.tl.png", MakePng(90u));
		WriteMeta("Текстури/Rock.tl.png", RockGuid);
		WriteMeta("Текстури/Moss.tl.png", MossGuid);
		WriteContent("Моделі/Ship.ml.bin", std::vector<uint8> { 's', 'h', 'i', 'p' });
#endif
	}

	virtual void TearDown () override
	{
		Services.clear();
		Chunks.clear();
		if (Registry)
		{
			Registry->ShutDown();
			Registry.reset();
		}
		Pool.reset();
		if (bRegistered)
		{
			(void)UnregisterGameImporter(GTextureLikeImporter);
			(void)UnregisterGameImporter(GModelLikeImporter);
			(void)CBuilderRegistry::Get().Unregister(GTextureLikeBuilder);
		}
		Ddc.Close();
		Tree.reset();
	}

	[[nodiscard]] std::filesystem::path ProjectDir () const { return Tree->Tree.ProjectDir(); }

	[[nodiscard]] std::filesystem::path ContentPath (FStringView Relative) const
	{
		return Tree->Tree.ProjectContent() / Relative.ToPath();
	}

	void WriteContent (FStringView Relative, std::span<const uint8> Bytes) const
	{
		std::error_code ec;
		std::filesystem::create_directories(ContentPath(Relative).parent_path(), ec);
		ASSERT_TRUE(platform::WriteFileBytes(ContentPath(Relative), Bytes)) << FString(Relative).CStr();
	}

	void WriteMeta (FStringView Relative, FStringView Guid, FStringView Rest = {}) const
	{
		const FString text = FString::Format("FormatVersion: 1\nGuid: {}\n{}", Guid, Rest);
		WriteContent(FString::Format("{}.meta", Relative).View(), text.View().AsBytes());
	}

	void StartRegistry ()
	{
		SAssetRegistryDesc desc;
		desc.Mounts = std::make_shared<const CMountTable>(Tree->Resolve());
		desc.Pool = Pool.get();
		Registry = std::make_unique<CAssetRegistry>(std::move(desc));
		Registry->Start();
		ASSERT_TRUE(Registry->WaitForInitialScan(60.0));
		ASSERT_TRUE(Settle());
	}

	bool Settle ()
	{
		return test::WaitUntil([this]
		{
			Pool->PumpCompletions();
			Registry->Pump();
			return Registry->IsIdle();
		}, std::chrono::seconds(60));
	}

	// The registry analyzes the textures' folder again (a rule file or a meta edited); returns how many files it analyzed.
	uint64 RescanTextures ()
	{
		const uint64 before = Registry->GetCounters().Analyzed;
		const FString paths[] = { FString("/Project/Текстури") };
		EXPECT_TRUE(Registry->ScanPathsSynchronous(paths, 60.0));
		EXPECT_TRUE(Settle());
		return Registry->GetCounters().Analyzed - before;
	}

	CBuildService& MakeService (bool bWriter = true)
	{
		Chunks.push_back(std::make_unique<CDdcChunkSource>(Ddc.GetRoot()));
		SBuildServiceDesc desc;
		desc.Ddc = &Ddc;
		desc.Registry = Registry.get();
		desc.Pool = Pool.get();
		desc.ChunkSource = Chunks.back().get();
		desc.Heap = &Heap;
		desc.StateRoot = ProjectDir();
		desc.bWriter = bWriter;
		desc.Target = ETarget::Win64_D3D12;
		FString error;
		std::unique_ptr<CBuildService> service = CreateBuildService(desc, &error);
		EXPECT_NE(service, nullptr) << error.CStr();
		service->SetReadSourceHookForTest(&CountSourceRead);
		Services.push_back(std::move(service));
		return *Services.back();
	}

	// Ends every service (its logs closed) and zeroes what the next one is judged by.
	void EndServices ()
	{
		Services.clear();
		Ddc.ResetCounters();
		GTextureLikeBuilder.ResetBuildCount();
		GSourceReads.store(0u, std::memory_order_release);
	}

	[[nodiscard]] SAssetId64 IdOf (FStringView MountPath) const
	{
		const CRegistryView& view = Registry->Live();
		SAssetData data;
		const std::optional<SRecordId> record = view.FindByPath(MountPath);
		EXPECT_TRUE(record.has_value()) << FString(MountPath).CStr() << " has no record";
		return record && view.GetRecord(*record, data) ? data.Id64 : SAssetId64 {};
	}

	// The record's AnalyzeStamp as the registry holds it now.
	[[nodiscard]] uint64 StampOf (FStringView MountPath) const
	{
		const CRegistryView& view = Registry->Live();
		const std::optional<SRecordId> record = view.FindByPath(MountPath);
		EXPECT_TRUE(record.has_value()) << FString(MountPath).CStr() << " has no record";
		return record ? GetTables(view).Assets.AnalyzeStamp[record->Value] : 0u;
	}

	// The step's latest BuildState entry, as a read-only run reads the owner's log.
	[[nodiscard]] std::optional<SBuildStateEntry> EntryOf (CBuildService& Service, SAssetId64 Id) const
	{
		const std::optional<SBuildStepId> step = Service.FindStep(Id);
		EXPECT_TRUE(step.has_value());
		std::optional<SBuildStateEntry> found;
		(void)CBuildStateLog::ReadEntries(GetBuildStatePath(ProjectDir()), [&] (const SBuildStateEntry& Entry)
		{
			if (step && Entry.Step == *step)
			{
				found = Entry;
			}
		}, nullptr, EBuildStateRead::WithKeyBlob);
		return found;
	}

	// The published Header's bytes, read through the chunk source as a loader reads a stored value.
	[[nodiscard]] std::vector<uint8> HeaderOf (SAssetId64 Id) const
	{
		SIoChunkLocation location;
		if (!Chunks.back()->Resolve(SIoChunkId::Make(Id, 0u, EIoChunkKind::Header), location) || location.IsMemory())
		{
			return {};
		}
		FString path;
		if (!Chunks.back()->OpenFile(location.FileIndex, path))
		{
			return {};
		}
		const std::vector<uint8> file = ReadBytes(path.ToPath());
		if (location.Offset + location.StoredSize > file.size())
		{
			return {};
		}
		std::vector<uint8> stored(
			file.begin() + static_cast<ptrdiff_t>(location.Offset),
			file.begin() + static_cast<ptrdiff_t>(location.Offset + location.StoredSize));
		if (location.Codec == EChunkCodec::Zstd)
		{
			return compression::DecompressZstd(stored, location.RawSize).value_or(std::vector<uint8>());
		}
		return location.Codec == EChunkCodec::None ? stored : std::vector<uint8>();
	}

	static FString Failure (CBuildService& Service, SAssetId64 Id)
	{
		FString why;
		(void)Service.GetFailure(Id, why);
		return why;
	}

	// The textures built cold by an owner service, then that service ended.
	void BuildCold ()
	{
		CBuildService& cold = MakeService();
		for (const FStringView path :
			{ FStringView("/Project/Текстури/Rock.tl.png"), FStringView("/Project/Текстури/Moss.tl.png") })
		{
			const SAssetId64 id = IdOf(path);
			ASSERT_EQ(cold.EnsureNow(id), EEnsureResult::Ready) << Failure(cold, id).CStr();
		}
		EXPECT_EQ(cold.GetCounters().Builds, 2u);
		EndServices();
	}

	std::unique_ptr<test::rules::CRulesTree> Tree;
	CDerivedDataCache Ddc;
	CAssetHeap Heap;
	std::unique_ptr<jobs::CWorkerPool> Pool;
	std::unique_ptr<CAssetRegistry> Registry;
	std::vector<std::unique_ptr<CDdcChunkSource>> Chunks;
	std::vector<std::unique_ptr<CBuildService>> Services;
	bool bRegistered = false;
};


constexpr FStringLiteral RockPath = "/Project/Текстури/Rock.tl.png";
constexpr FStringLiteral MossPath = "/Project/Текстури/Moss.tl.png";
constexpr FStringLiteral kNonceA = "1c7e0a9b33d24f1e9a6b0c1d2e3f4a5b";
constexpr FStringLiteral kNonceB = "2d8f1bac44e350ff0b7c1d2e3f405b6c";

/**
 * The key of the texture-like step of a source with the bytes Source, with default settings, written here field by field:
 * the builder, its version and the build system, its module's code stamp, the target, the settings and the source. Nonce,
 * when not empty, beside the code stamp.
 */
std::vector<uint8> MakeExpectedKey (std::span<const uint8> Source, FStringView Nonce)
{
	const reflect::SRegisterContext context = MakeRegisterContext();
	hash::SContentHash stamp;
	std::copy(std::begin(context.CodeStamp.Bytes), std::end(context.CodeStamp.Bytes), std::begin(stamp.Bytes));
	CKeyWriter key;
	key.WriteStr("Builder", TextureLikeBuilderName);
	key.WriteGuid("Version", GTextureLikeBuilder.GetInfo().Version);
	key.WriteGuid("BuildSystem", BuildSystemVersion);
	key.BeginRecord("Discriminators");
	key.WriteHash160("ModuleCodeStamp", stamp);
	if (!Nonce.IsEmpty())
	{
		key.WriteGuid("RebuildNonce", SGuid::Parse(Nonce).value_or(SGuid {}));
	}
	key.EndRecord();
	key.BeginRecord("Target");
	key.WriteStr("Rhi", "D3D12");
	key.EndRecord();
	key.BeginRecord("Settings");
	key.WriteStr("ColorSpace", "Srgb");
	key.WriteStr("Mips", "Box");
	key.WriteStr("Compression", "None");
	key.WriteStr("MaxSize", "0");
	key.WriteStr("Variants", "");
	key.EndRecord();
	key.BeginRecord("Source");
	key.WriteHash160("Hash", hash::HashContent(Source));
	key.WriteU64("Size", Source.size());
	key.EndRecord();
	FString error;
	std::optional<std::vector<uint8>> blob = key.Finish(&error);
	EXPECT_TRUE(blob.has_value()) << error.CStr();
	return blob.value_or(std::vector<uint8>());
}
}


TEST_F(BuildServiceSettingsTest, AWarmTextureStepIsAMainThreadStateHitWithNoSourceRead)
{
	StartRegistry();
	const SAssetId64 ids[] = { IdOf(RockPath), IdOf(MossPath) };
	ASSERT_TRUE(FindImporter("Test.TextureLikeImporter")->GetSettings()->bAllAnalyzeRelevant);
	std::vector<std::vector<SDdcValueLocation>> built;
	{
		CBuildService& cold = MakeService();
		for (const SAssetId64 id : ids)
		{
			ASSERT_EQ(cold.EnsureNow(id), EEnsureResult::Ready) << Failure(cold, id).CStr();
			built.push_back(cold.GetLocations(id).value_or(std::vector<SDdcValueLocation>()));
			// The entry carries the record's stamp, the one its settings were resolved under.
			const std::optional<SBuildStateEntry> entry = EntryOf(cold, id);
			ASSERT_TRUE(entry.has_value());
			EXPECT_NE(entry->AnalyzeStamp, 0u);
		}
		EXPECT_EQ(EntryOf(cold, ids[0]).value_or(SBuildStateEntry()).AnalyzeStamp, StampOf(RockPath));
		EXPECT_EQ(EntryOf(cold, ids[1]).value_or(SBuildStateEntry()).AnalyzeStamp, StampOf(MossPath));
		EXPECT_EQ(cold.GetCounters().Builds, 2u);
		EXPECT_EQ(GSourceReads.load(), 2u);
		EXPECT_TRUE(
			Contains(HeaderOf(ids[0]), "texture-like ColorSpace=Srgb Mips=Box Compression=None MaxSize=0 Variants=\n"))
			<< "every texture setting keyed and built with";
		EndServices();
	}

	// A new owner and a read-only run over the same BuildState: each step Ready from Ensure itself, on the main thread.
	for (const bool bWriter : { true, false })
	{
		SCOPED_TRACE(bWriter ? "owner" : "read-only");
		const std::vector<uint8> logBefore = ReadBytes(GetBuildStatePath(ProjectDir()));
		CBuildService& warm = MakeService(bWriter);
		for (size_t i = 0u; i < std::size(ids); ++i)
		{
			EXPECT_EQ(warm.Ensure(ids[i], EBuildPriority::Visible), EEnsureResult::Ready)
				<< i << ": " << Failure(warm, ids[i]).CStr();
			EXPECT_EQ(warm.GetLocations(ids[i]), std::optional<std::vector<SDdcValueLocation>>(built[i])) << i;
		}
		const SBuildServiceCounters counters = warm.GetCounters();
		EXPECT_EQ(counters.StateHits, 2u) << "the main thread's fast path";
		EXPECT_EQ(counters.WorkerStateHits, 0u);
		EXPECT_EQ(counters.Steps, 0u) << "no step on a worker: no source read and hashed";
		EXPECT_EQ(counters.Builds, 0u);
		EXPECT_EQ(counters.StateAppends, 0u);
		EXPECT_EQ(GSourceReads.load(), 0u) << "the read hook counts no source read";
		EXPECT_EQ(GTextureLikeBuilder.GetBuildCount(), 0u);
		const SDdcCounters ddc = Ddc.GetCounters();
		EXPECT_EQ(ddc.ManifestHits + ddc.ManifestMisses + ddc.RecordHits + ddc.RecordMisses, 0u) << "no DDC read";
		EXPECT_TRUE(warm.IsIdle());
		EXPECT_TRUE(Contains(HeaderOf(ids[0]), "texture-like ColorSpace=Srgb"));
		EndServices();
		EXPECT_EQ(ReadBytes(GetBuildStatePath(ProjectDir())), logBefore) << "nothing appended";
	}
}

// Decision 25's fast path does no I/O: an owner keeps every entry's KeyBlob from the read that loaded its BuildState.log,
// so keying a warm texture step reads no log record on the main thread - here it stays a main-thread hit although every
// KeyBlob record in the file was zeroed after the owner started.
TEST_F(BuildServiceSettingsTest, TheOwnersFastPathReadsNoBuildStateRecord)
{
	StartRegistry();
	BuildCold();
	const SAssetId64 ids[] = { IdOf(RockPath), IdOf(MossPath) };
	CBuildService& warm = MakeService();
	ASSERT_EQ(ZeroKeyBlobRecords(GetBuildStatePath(ProjectDir())), 2u);
	for (const SAssetId64 id : ids)
	{
		EXPECT_EQ(warm.Ensure(id, EBuildPriority::Visible), EEnsureResult::Ready)
			<< "keyed with the blob read at the start";
	}
	const SBuildServiceCounters counters = warm.GetCounters();
	EXPECT_EQ(counters.StateHits, 2u);
	EXPECT_EQ(counters.Steps, 0u);
	EXPECT_EQ(GSourceReads.load(), 0u);
}

// An entry built for the record's stamp whose KeyBlob the log lost (its blob record damaged: zeroed here, as a crash
// leaves a log's last-written bytes on this machine) cannot key the fast path, so its step goes to a worker. That worker's
// state hit - nothing built - records the entry again with its blob, and the next start hits on the main thread: the step
// does not read and hash its source on every start until its source or settings change.
TEST_F(BuildServiceSettingsTest, AnEntryWhoseKeyBlobIsLostGoesToAWorkerOnceAndIsRecordedAgain)
{
	StartRegistry();
	BuildCold();
	const SAssetId64 ids[] = { IdOf(RockPath), IdOf(MossPath) };
	ASSERT_EQ(ZeroKeyBlobRecords(GetBuildStatePath(ProjectDir())), 2u);
	{
		CBuildService& first = MakeService();
		for (const SAssetId64 id : ids)
		{
			EXPECT_EQ(first.Ensure(id, EBuildPriority::Visible), EEnsureResult::Building) << "no blob to key it with";
			ASSERT_EQ(first.EnsureNow(id), EEnsureResult::Ready) << Failure(first, id).CStr();
		}
		const SBuildServiceCounters counters = first.GetCounters();
		EXPECT_EQ(counters.StateHits, 0u);
		EXPECT_EQ(counters.WorkerStateHits, 2u);
		EXPECT_EQ(counters.Builds, 0u);
		EXPECT_EQ(counters.StateAppends, 2u) << "each entry recorded again, its blob with it";
		EndServices();
	}
	CBuildService& second = MakeService();
	for (const SAssetId64 id : ids)
	{
		EXPECT_EQ(second.Ensure(id, EBuildPriority::Visible), EEnsureResult::Ready) << Failure(second, id).CStr();
	}
	EXPECT_EQ(second.GetCounters().StateHits, 2u);
	EXPECT_EQ(second.GetCounters().Steps, 0u);
	EXPECT_EQ(GSourceReads.load(), 0u);
}

TEST_F(BuildServiceSettingsTest, ARuleEditAndAMetaEditOfColorSpaceEachMakeItAWorkerRebuild)
{
	StartRegistry();
	BuildCold();
	const SAssetId64 rock = IdOf(RockPath);
	const SAssetId64 moss = IdOf(MossPath);

	// One rule edit, then one meta edit (the meta beats the rule): each a new stamp for Rock alone, and a worker rebuild
	// with the new value that records it; Moss stays a main-thread hit; the start after each hits on the main thread.
	struct SEdit
	{
		const char* What;
		const char* ColorSpace;
	};
	for (const SEdit edit : { SEdit { "rule", "Linear" }, SEdit { "meta", "Normal" } })
	{
		SCOPED_TRACE(edit.What);
		const uint64 before = StampOf(RockPath);
		if (FStringView(edit.What) == "rule")
		{
			Tree->WriteProjectContent(
				"Текстури/Assets.yml",
				"FormatVersion: 1\nRules:\n  - { Match: \"Rock.tl.png\", For: Texture, Settings: { ColorSpace: Linear } }\n");
		}
		else
		{
			WriteMeta("Текстури/Rock.tl.png", RockGuid, "Settings:\n  ColorSpace: Normal\n");
		}
		EXPECT_EQ(RescanTextures(), 1u) << "Rock alone analyzed again";
		const uint64 after = StampOf(RockPath);
		EXPECT_NE(after, before) << "every texture setting is Analyze-relevant: the stamp moved";

		CBuildService& service = MakeService();
		EXPECT_EQ(service.Ensure(rock, EBuildPriority::Visible), EEnsureResult::Building)
			<< "not current on the main thread";
		EXPECT_EQ(service.Ensure(moss, EBuildPriority::Visible), EEnsureResult::Ready)
			<< "Moss's settings did not change";
		ASSERT_EQ(service.EnsureNow(rock), EEnsureResult::Ready) << Failure(service, rock).CStr();
		const SBuildServiceCounters counters = service.GetCounters();
		EXPECT_EQ(counters.StateHits, 1u) << "Moss";
		EXPECT_EQ(counters.Steps, 1u);
		EXPECT_EQ(counters.Builds, 1u) << "Rock, with its new ColorSpace";
		EXPECT_EQ(counters.StateAppends, 1u);
		EXPECT_EQ(GSourceReads.load(), 1u);
		EXPECT_TRUE(Contains(HeaderOf(rock), FString::Format("texture-like ColorSpace={} ", edit.ColorSpace).View()))
			<< "built with the new value";
		const std::optional<SBuildStateEntry> entry = EntryOf(service, rock);
		ASSERT_TRUE(entry.has_value());
		EXPECT_EQ(entry->AnalyzeStamp, after) << "the worker recorded the stamp it built for";
		EndServices();

		CBuildService& next = MakeService();
		EXPECT_EQ(next.Ensure(rock, EBuildPriority::Visible), EEnsureResult::Ready) << Failure(next, rock).CStr();
		EXPECT_EQ(next.GetCounters().StateHits, 1u);
		EXPECT_EQ(next.GetCounters().Steps, 0u);
		EXPECT_TRUE(Contains(HeaderOf(rock), FString::Format("texture-like ColorSpace={} ", edit.ColorSpace).View()));
		EndServices();
	}
}

TEST_F(BuildServiceSettingsTest, ANonceBuildsTheStepOnceMoreAndTakingItOutFindsTheOutputOfBefore)
{
	StartRegistry();
	const SAssetId64 rock = IdOf(RockPath);
	const SAssetId64 moss = IdOf(MossPath);
	const uint64 stamp = StampOf(RockPath);
	const std::vector<uint8> source = MakePng(10u);
	std::vector<uint8> header;
	{
		CBuildService& cold = MakeService();
		ASSERT_EQ(cold.EnsureNow(rock), EEnsureResult::Ready) << Failure(cold, rock).CStr();
		ASSERT_EQ(cold.EnsureNow(moss), EEnsureResult::Ready) << Failure(cold, moss).CStr();
		EXPECT_EQ(EntryOf(cold, rock).value_or(SBuildStateEntry()).KeyBlob, MakeExpectedKey(source, ""))
			<< "without a nonce the key is what it was before there was one";
		header = HeaderOf(rock);
		EndServices();
	}

	for (const FStringView nonce : { kNonceA.View(), kNonceB.View() })
	{
		SCOPED_TRACE(FString(nonce).CStr());
		const uint64 before = StampOf(RockPath);
		WriteMeta("Текстури/Rock.tl.png", RockGuid, FString::Format("RebuildNonce: {}\n", nonce).View());
		EXPECT_EQ(RescanTextures(), 1u) << "Rock alone is analyzed again";
		EXPECT_NE(StampOf(RockPath), before);
		{
			CBuildService& service = MakeService();
			EXPECT_EQ(service.Ensure(rock, EBuildPriority::Visible), EEnsureResult::Building);
			EXPECT_EQ(service.Ensure(moss, EBuildPriority::Visible), EEnsureResult::Ready) << "no other file is built";
			ASSERT_EQ(service.EnsureNow(rock), EEnsureResult::Ready) << Failure(service, rock).CStr();
			EXPECT_EQ(service.GetCounters().Builds, 1u);
			const SBuildStateEntry entry = EntryOf(service, rock).value_or(SBuildStateEntry());
			EXPECT_EQ(entry.KeyBlob, MakeExpectedKey(source, nonce));
			EXPECT_EQ(entry.AnalyzeStamp, StampOf(RockPath));
			EXPECT_EQ(HeaderOf(rock), header) << "the nonce is in the key alone, never in what is built";
			EndServices();
		}
		CBuildService& next = MakeService();
		EXPECT_EQ(next.Ensure(rock, EBuildPriority::Visible), EEnsureResult::Ready)
			<< "the main thread's fast path, keyed with the nonce of the recorded key";
		EXPECT_EQ(next.GetCounters().Steps, 0u);
		EndServices();
	}

	WriteMeta("Текстури/Rock.tl.png", RockGuid);
	EXPECT_EQ(RescanTextures(), 1u);
	EXPECT_EQ(StampOf(RockPath), stamp) << "the stamp of before";
	CBuildService& undone = MakeService();
	ASSERT_EQ(undone.EnsureNow(rock), EEnsureResult::Ready) << Failure(undone, rock).CStr();
	EXPECT_EQ(undone.GetCounters().Builds, 0u) << "the DDC holds the output of before";
	EXPECT_EQ(undone.GetCounters().DdcHits, 1u);
	EXPECT_EQ(EntryOf(undone, rock).value_or(SBuildStateEntry()).KeyBlob, MakeExpectedKey(source, ""));
}

// An importer without settings has no settings whose stamp could answer for the nonce, and most of its files have no meta. One
// that has none hits on the main thread as ever; one with a nonce is built with it, whether or not the registry has read the
// meta, hits on the main thread afterwards, and goes to a worker once when the log lost its key.
TEST_F(BuildServiceSettingsTest, AFileWhoseImporterHasNoSettingsIsKeyedWithItsNonceToo)
{
	// Withdrawn on every exit, an ASSERT's early return included, once the services and the registry that name it are gone.
	struct WithdrawOnExit_H
	{
		std::vector<std::unique_ptr<CBuildService>>& Services;
		std::unique_ptr<CAssetRegistry>& Registry;

		~WithdrawOnExit_H ()
		{
			Services.clear();
			if (Registry)
			{
				Registry->ShutDown();
				Registry.reset();
			}
			(void)UnregisterGameImporter(kNoSettingsImporter);
		}
	} const withdrawOnExit { Services, Registry };
	static const reflect::SRegisterContext context = MakeRegisterContext();
	ASSERT_TRUE(RegisterGameImporter(kNoSettingsImporter, context));
	constexpr FStringLiteral kShipPath = "/Project/Моделі/Ship.ns.bin";
	constexpr FStringLiteral kShipGuid = "d4e5f6a7b8c94ad1b2c3d4e5f6a7b8c9";
	WriteContent("Моделі/Ship.ns.bin", std::vector<uint8> { 's', 'h', 'i', 'p' });
	WriteMeta("Моделі/Ship.ns.bin", kShipGuid);
	StartRegistry();
	const SAssetId64 ship = IdOf(kShipPath);
	ASSERT_EQ(FindImporter("Test.NoSettingsImporter")->GetSettings(), nullptr);
	const uint64 stamp = StampOf(kShipPath);
	const auto start = [&] (const char* What, uint32 Builds, uint32 MainThreadHits)
	{
		SCOPED_TRACE(What);
		CBuildService& service = MakeService();
		ASSERT_EQ(service.EnsureNow(ship), EEnsureResult::Ready) << Failure(service, ship).CStr();
		EXPECT_EQ(service.GetCounters().Builds, Builds);
		EXPECT_EQ(service.GetCounters().StateHits, MainThreadHits);
	};
	start("first", 1u, 0u);
	const std::vector<uint8> plainKey = EntryOf(*Services.back(), ship).value_or(SBuildStateEntry()).KeyBlob;
	EndServices();
	start("without a nonce", 0u, 1u);
	EndServices();

	// The nonce written and the registry not told yet: a step that runs now keys with it, and its entry has the stamp that it
	// gives, not the record's of before.
	WriteMeta("Моделі/Ship.ns.bin", kShipGuid, FString::Format("RebuildNonce: {}\n", kNonceA).View());
	std::error_code ec;
	ASSERT_TRUE(std::filesystem::remove(GetBuildStatePath(ProjectDir()), ec))
		<< FString::FromUtf8Lossy(ec.message()).CStr();
	start("the registry does not know the nonce", 1u, 0u);
	{
		const SBuildStateEntry entry = EntryOf(*Services.back(), ship).value_or(SBuildStateEntry());
		EXPECT_NE(entry.KeyBlob, plainKey);
		EXPECT_EQ(StampOf(kShipPath), stamp);
		EXPECT_NE(entry.AnalyzeStamp, stamp) << "else this entry would answer once the nonce is taken out again";
		EndServices();
	}
	const FString paths[] = { FString("/Project/Моделі") };
	ASSERT_TRUE(Registry->ScanPathsSynchronous(paths, 60.0));
	ASSERT_TRUE(Settle());
	EXPECT_NE(StampOf(kShipPath), stamp);
	start("the registry has read the nonce", 0u, 1u);
	EndServices();
	ASSERT_GT(ZeroKeyBlobRecords(GetBuildStatePath(ProjectDir())), 0u);
	start("its key is lost", 0u, 0u);
	EXPECT_EQ(Services.back()->GetCounters().StateAppends, 1u) << "recorded again with its key";
	EndServices();
	start("its key is there again", 0u, 1u);
	EndServices();

	WriteMeta("Моделі/Ship.ns.bin", kShipGuid);
	ASSERT_TRUE(Registry->ScanPathsSynchronous(paths, 60.0));
	ASSERT_TRUE(Settle());
	EXPECT_EQ(StampOf(kShipPath), stamp);
	start("the nonce taken out", 0u, 0u);
	EXPECT_EQ(EntryOf(*Services.back(), ship).value_or(SBuildStateEntry()).KeyBlob, plainKey);
}

TEST_F(BuildServiceSettingsTest, AnEntryWithoutAStampGoesToAWorkerOnceAndThenHits)
{
	StartRegistry();
	BuildCold();
	const SAssetId64 rock = IdOf(RockPath);
	const SAssetId64 moss = IdOf(MossPath);
	const std::filesystem::path logPath = GetBuildStatePath(ProjectDir());

	// Entries without the stamp, as a host before M8 wrote them: each texture's latest entry appended again with 0.
	{
		CBuildStateLog log;
		FString error;
		ASSERT_TRUE(log.Open(logPath, &error)) << error.CStr();
		std::vector<SBuildStateEntry> entries;
		log.ForEachStep([&entries] (const SBuildStateEntry& Entry) { entries.push_back(Entry); });
		ASSERT_EQ(entries.size(), 2u);
		for (SBuildStateEntry& entry : entries)
		{
			entry.AnalyzeStamp = 0u;
			ASSERT_TRUE(log.Append(entry, &error)) << error.CStr();
		}
	}
	// And then a log of format version 2 (M6, M7), whose entries have no stamp (below).
	const auto expectOnceThenHit = [&] (FStringView Case, uint64 ExpectedStateHits)
	{
		SCOPED_TRACE(FString(Case).CStr());
		CBuildService& first = MakeService();
		EXPECT_EQ(first.Ensure(rock, EBuildPriority::Visible), EEnsureResult::Building)
			<< "no stamp: a worker judges it";
		ASSERT_EQ(first.EnsureNow(rock), EEnsureResult::Ready) << Failure(first, rock).CStr();
		ASSERT_EQ(first.EnsureNow(moss), EEnsureResult::Ready) << Failure(first, moss).CStr();
		const SBuildServiceCounters counters = first.GetCounters();
		EXPECT_EQ(counters.StateHits, 0u);
		EXPECT_EQ(counters.WorkerStateHits + counters.DdcHits, 2u);
		EXPECT_EQ(counters.WorkerStateHits, ExpectedStateHits);
		EXPECT_EQ(counters.Builds, 0u) << "a state or DDC hit: nothing builds";
		EXPECT_EQ(counters.StateAppends, 2u) << "each appends the stamp it was built for";
		EXPECT_EQ(EntryOf(first, rock).value_or(SBuildStateEntry()).AnalyzeStamp, StampOf(RockPath));
		EndServices();

		CBuildService& second = MakeService();
		EXPECT_EQ(second.Ensure(rock, EBuildPriority::Visible), EEnsureResult::Ready) << Failure(second, rock).CStr();
		EXPECT_EQ(second.Ensure(moss, EBuildPriority::Visible), EEnsureResult::Ready) << Failure(second, moss).CStr();
		EXPECT_EQ(second.GetCounters().StateHits, 2u);
		EXPECT_EQ(second.GetCounters().Steps, 0u);
		EXPECT_EQ(GSourceReads.load(), 0u);
		EndServices();
	};
	expectOnceThenHit("stamp 0", 2u);

	// The log as an M7 host wrote it. A read-only run reads its entries (stamp 0): each texture is a worker's state hit,
	// nothing built, nothing written. Its owner then rewrites it in version 3 with the entries kept.
	const std::vector<uint8> version2 = ToVersion2(ReadBytes(logPath));
	ASSERT_FALSE(version2.empty());
	ASSERT_TRUE(platform::WriteFileBytes(logPath, version2));
	{
		SCOPED_TRACE("format version 2, read-only");
		CBuildService& readOnly = MakeService(false);
		EXPECT_EQ(readOnly.Ensure(rock, EBuildPriority::Visible), EEnsureResult::Building)
			<< "no stamp: a worker judges it";
		ASSERT_EQ(readOnly.EnsureNow(rock), EEnsureResult::Ready) << Failure(readOnly, rock).CStr();
		ASSERT_EQ(readOnly.EnsureNow(moss), EEnsureResult::Ready) << Failure(readOnly, moss).CStr();
		const SBuildServiceCounters counters = readOnly.GetCounters();
		EXPECT_EQ(counters.StateHits, 0u);
		EXPECT_EQ(counters.WorkerStateHits, 2u) << "the version-2 entries were read";
		EXPECT_EQ(counters.DdcHits, 0u);
		EXPECT_EQ(counters.Builds, 0u);
		EndServices();
		EXPECT_EQ(ReadBytes(logPath), version2) << "a read-only run writes no BuildState";
	}
	expectOnceThenHit("format version 2, owner", 2u);
}

TEST_F(BuildServiceSettingsTest, AnEntryRecordsTheStampOfTheSettingsItWasKeyedWithNotTheRecordsOfBefore)
{
	StartRegistry();
	BuildCold();
	const SAssetId64 rock = IdOf(RockPath);
	const uint64 recordStamp = StampOf(RockPath);
	const std::vector<uint8> srgbHeader = [&]
	{
		CBuildService& service = MakeService();
		EXPECT_EQ(service.Ensure(rock, EBuildPriority::Visible), EEnsureResult::Ready);
		std::vector<uint8> header = HeaderOf(rock);
		EndServices();
		return header;
	}();
	ASSERT_TRUE(Contains(srgbHeader, "ColorSpace=Srgb"));

	// The meta edited and the registry not yet told (the watcher's settle window): a step that runs now - here because its
	// entry is gone - resolves the edit from disk and builds it, while the record still has the stamp of before.
	WriteMeta("Текстури/Rock.tl.png", RockGuid, "Settings:\n  ColorSpace: Linear\n");
	std::error_code ec;
	ASSERT_TRUE(std::filesystem::remove(GetBuildStatePath(ProjectDir()), ec))
		<< FString::FromUtf8Lossy(ec.message()).CStr();
	{
		CBuildService& service = MakeService();
		ASSERT_EQ(service.EnsureNow(rock), EEnsureResult::Ready) << Failure(service, rock).CStr();
		EXPECT_EQ(service.GetCounters().Builds, 1u);
		EXPECT_TRUE(Contains(HeaderOf(rock), "ColorSpace=Linear"));
		const std::optional<SBuildStateEntry> entry = EntryOf(service, rock);
		ASSERT_TRUE(entry.has_value());
		EXPECT_EQ(StampOf(RockPath), recordStamp) << "the registry has not analyzed the edit";
		EXPECT_NE(entry->AnalyzeStamp, recordStamp) << "the entry's stamp is its settings', not the record's";
		EXPECT_NE(entry->AnalyzeStamp, 0u);
		EndServices();
	}

	// The meta reverted before the registry saw the edit: the record's stamp is the Srgb settings' again. The entry keyed
	// with Linear must not answer for it from the main thread: a worker resolves Srgb and serves its output.
	WriteMeta("Текстури/Rock.tl.png", RockGuid);
	CBuildService& service = MakeService();
	EXPECT_EQ(service.Ensure(rock, EBuildPriority::Visible), EEnsureResult::Building)
		<< "never Linear's output from the main thread";
	ASSERT_EQ(service.EnsureNow(rock), EEnsureResult::Ready) << Failure(service, rock).CStr();
	EXPECT_EQ(service.GetCounters().StateHits, 0u);
	EXPECT_EQ(service.GetCounters().Builds, 0u) << "Srgb's output is in the DDC";
	EXPECT_EQ(HeaderOf(rock), srgbHeader);
	EXPECT_EQ(EntryOf(service, rock).value_or(SBuildStateEntry()).AnalyzeStamp, recordStamp);
}

// M9a decision 11: frt.GltfSettings - Model.Gltf's settings type - is all Analyze-relevant, so a model-like step takes the
// main thread's fast path through P8's AnalyzeStamp rule as a texture's does (P9: the rule admits Model.Gltf's steps, its
// Translate steps among them, BuildServiceTranslateTest): a warm one is a state hit with no source read; a meta edit of
// ScaleFactor and then one of Tangents each give the record another stamp and make it a worker rebuild with the new value,
// which records that stamp, so the next start hits on the main thread again. (A settings type with a field that is not
// relevant, as frt.GltfSettings was until M9a's S0b, keeps the worker path: the case after this one.)
TEST_F(BuildServiceSettingsTest, AModelStepWithGltfSettingsTakesTheFastPathAndAStampEditMakesItAWorkerRebuild)
{
	constexpr FStringLiteral shipPath = "/Project/Моделі/Ship.ml.bin";
	WriteMeta("Моделі/Ship.ml.bin", "c3d4e5f6a7b849c0d1e2f3a4b5c6d7e8");   // its id stays the meta's through the edits below
	StartRegistry();
	const SAssetId64 ship = IdOf(shipPath);
	ASSERT_TRUE(FindImporter("Model.Gltf")->GetSettings()->bAllAnalyzeRelevant);
	ASSERT_EQ(FindImporter("Test.ModelLikeImporter")->GetSettings(), FindImporter("Model.Gltf")->GetSettings())
		<< "frt.GltfSettings";
	{
		CBuildService& cold = MakeService();
		ASSERT_EQ(cold.EnsureNow(ship), EEnsureResult::Ready) << Failure(cold, ship).CStr();
		EXPECT_EQ(cold.GetCounters().Builds, 1u);
		EXPECT_TRUE(Contains(HeaderOf(ship), "texture-like Hierarchy=Flatten Tangents=Generate ScaleFactor=1\n"))
			<< "every setting keyed";
		EXPECT_EQ(EntryOf(cold, ship).value_or(SBuildStateEntry()).AnalyzeStamp, StampOf(shipPath));
		EndServices();
	}
	{
		CBuildService& warm = MakeService();
		EXPECT_EQ(warm.Ensure(ship, EBuildPriority::Visible), EEnsureResult::Ready) << "the main thread's fast path";
		EXPECT_EQ(warm.GetCounters().StateHits, 1u);
		EXPECT_EQ(warm.GetCounters().Steps, 0u);
		EXPECT_EQ(GSourceReads.load(), 0u);
		EndServices();
	}

	struct SEdit
	{
		const char* Settings;
		const char* Expected;
	};
	for (const SEdit edit :
		{ SEdit { "ScaleFactor: 0.5", "ScaleFactor=0.5" }, SEdit { "Tangents: Import", "Tangents=Import" } })
	{
		SCOPED_TRACE(edit.Settings);
		const uint64 before = StampOf(shipPath);
		WriteMeta(
			"Моделі/Ship.ml.bin", "c3d4e5f6a7b849c0d1e2f3a4b5c6d7e8",
			FString::Format("Settings:\n  {}\n", edit.Settings).View());
		const FString paths[] = { FString("/Project/Моделі") };
		ASSERT_TRUE(Registry->ScanPathsSynchronous(paths, 60.0));
		ASSERT_TRUE(Settle());
		const uint64 after = StampOf(shipPath);
		EXPECT_NE(after, before) << "every Model.Gltf setting is Analyze-relevant: the stamp moved";
		{
			CBuildService& service = MakeService();
			EXPECT_EQ(service.Ensure(ship, EBuildPriority::Visible), EEnsureResult::Building)
				<< "not current on the main thread";
			ASSERT_EQ(service.EnsureNow(ship), EEnsureResult::Ready) << Failure(service, ship).CStr();
			EXPECT_EQ(service.GetCounters().Builds, 1u);
			EXPECT_TRUE(Contains(HeaderOf(ship), edit.Expected)) << "built with the new value";
			EXPECT_EQ(EntryOf(service, ship).value_or(SBuildStateEntry()).AnalyzeStamp, after)
				<< "the worker recorded the stamp it built for";
			EndServices();
		}
		CBuildService& next = MakeService();
		EXPECT_EQ(next.Ensure(ship, EBuildPriority::Visible), EEnsureResult::Ready) << Failure(next, ship).CStr();
		EXPECT_EQ(next.GetCounters().StateHits, 1u);
		EXPECT_EQ(next.GetCounters().Steps, 0u);
		EXPECT_TRUE(Contains(HeaderOf(ship), edit.Expected));
		EndServices();
	}
}

TEST_F(BuildServiceSettingsTest, AnImporterWhoseSettingsAreNotAllAnalyzeRelevantKeepsTheWorkerPath)
{
	const test::CScopedTestTypes types { test::TypeDescOf<build_settings_test::SPartlyRelevantSettings>() };
	// What the test registers is withdrawn on every exit, an ASSERT's early return included, and before `types` releases the
	// settings type: the services and the registry that resolved settings with it end first (TearDown would end them only
	// after the type went), then the settings type's schema and the importer, so no later test meets either.
	struct SWithdrawOnExit
	{
		std::vector<std::unique_ptr<CBuildService>>& Services;
		std::unique_ptr<CAssetRegistry>& Registry;

		~SWithdrawOnExit ()
		{
			Services.clear();
			if (Registry)
			{
				Registry->ShutDown();
				Registry.reset();
			}
			SetSettingsTypeForTest(FStringView());
			(void)UnregisterGameImporter(GPartlyRelevantImporter);
		}
	} const withdrawOnExit { Services, Registry };
	ASSERT_TRUE(RegisterGameImporter(GPartlyRelevantImporter, types.GetContext()));
	SetSettingsTypeForTest("SettingsTest.PartlyRelevantSettings", "Test.PartlyRelevantImporter");
	WriteContent("Моделі/Ship.pr.bin", std::vector<uint8> { 's', 'h', 'i', 'p' });
	StartRegistry();
	const SAssetId64 ship = IdOf("/Project/Моделі/Ship.pr.bin");
	ASSERT_FALSE(FindImporter("Test.PartlyRelevantImporter")->GetSettings()->bAllAnalyzeRelevant);
	{
		CBuildService& cold = MakeService();
		ASSERT_EQ(cold.EnsureNow(ship), EEnsureResult::Ready) << Failure(cold, ship).CStr();
		EXPECT_EQ(cold.GetCounters().Builds, 1u);
		EXPECT_TRUE(Contains(HeaderOf(ship), "texture-like Mode=Plain Lod=")) << "its settings keyed";
		EXPECT_EQ(
			EntryOf(cold, ship).value_or(SBuildStateEntry()).AnalyzeStamp, StampOf("/Project/Моделі/Ship.pr.bin"));
		EndServices();
	}
	CBuildService& warm = MakeService();
	EXPECT_EQ(warm.Ensure(ship, EBuildPriority::Visible), EEnsureResult::Building)
		<< "a stamp does not cover its settings";
	ASSERT_EQ(warm.EnsureNow(ship), EEnsureResult::Ready) << Failure(warm, ship).CStr();
	const SBuildServiceCounters counters = warm.GetCounters();
	EXPECT_EQ(counters.StateHits, 0u);
	EXPECT_EQ(counters.WorkerStateHits, 1u)
		<< "its worker reads the meta and the rules, hashes the source and finds the entry current";
	EXPECT_EQ(counters.Steps, 1u);
	EXPECT_EQ(counters.Builds, 0u);
	EXPECT_EQ(counters.StateAppends, 0u) << "nothing new to record";
}
