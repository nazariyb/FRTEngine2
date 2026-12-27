// Cook v0 end to end (Assets/Cook/Cooker.h; AssetManager-Design §11.1-§11.5; M6 decisions 32-34, 48; piece I6) over a scratch
// project with non-ASCII paths and a DDC of its own (never the machine's), with the Raw builder and the test builder family
// (TestBuilders.h, behind small test importers of this file). Dev builds only: the cooker drives the build service.
// Invariants:
// - a loose cook writes one chunk file per asset (Header at 0, each bulk chunk at a 4 KiB boundary), AssetRegistry.bin,
//   CookReport.json and CookedSources.txt, through <Target>.tmp; read back through CLooseChunkSource, CIoDispatcher and
//   CBlockingIoBackend, every chunk is exactly the stored bytes of the DDC value the build service located, and a warm
//   cook builds nothing and writes the same bytes; every record is in chunk 0, whatever a meta's Chunk: says
//   (decision 32);
// - V25: a Win64-Headless cook after a Win64-D3D12 one into the same DDC builds no facet-None artifact - its DDC and
//   BuildState hits are the facet-None artifact count, and those chunk files are byte-identical in the two cooks - while
//   the facet-Rhi test builder builds again, once per artifact;
// - two cooks, each from an empty DDC of its own and with no BuildState, are byte-identical (the registry, every chunk file
//   and the metadata): `cook --verify` at unit level;
// - a reference to a texture (copied raw in M6 and M7, cooked from M8: piece I8) is satisfied by the cooked texture and
//   listed `raw` no more; one to a `Cook: Never` asset is COOK001 naming the field, the target, the rule and the instigator;
//   a failed cook moves nothing into place;
// - two paths whose hashes collide (a test seam over PATHS' hash) are COOK002, and that failed cook leaves the last good
//   cook where it was;
// - a path resolves in the cook as dev's FindByPath resolves it: a file at another file's former path takes it over, of two
//   files listing one former path the first in path order wins, and a cooked file's former path that is a live
//   non-cooked file's path resolves to nothing - none of it COOK002.
// - a build that fails now fails the cook even though the build service keeps its last good output in service
//   (decision 54) - BUILD001 from M7 - and the last good cook stays in place.
// - a cook whose new output cannot be moved into place puts the last good one back from <Target>.old; when that fails
//   too, the next cook moves the lone <Target>.old back first, whether it succeeds or not (a seam makes the moves fail).
//   One that a reader of a cooked file keeps from moving waits for the reader.
// - cooks into an output whose chunk files lie past MAX_PATH replace each other and leave no <Target>.tmp or <Target>.old;
//   a leftover <Target>.old that cannot be removed fails the cook before anything moves (I6b).
// - a located DDC value that no longer matches its raw hash is rebuilt once (ReportReadFailure) and cooked as before.
//   When that rebuild fails (its source held open without share-read), the cook fails with BUILD001 and the step's
//   failure text, as any failed build step (stage-1 orchestrator decision 3), and the last good cook stays in place.
// - a cooked asset's Header is read for its imports by the container's one reader
//   (ReadCookedContainer, M8 decisions 23 and 29): a Header of another container version fails the cook with that reader's
//   reason, and nothing moves into place.
// - a cook reads the source code of the project, or of the engine when it cooks that: an FRT_ASSET that names nothing fails
//   it before any build, whatever Validation: says, and one that has a path alone only when the package has no path lookup; a
//   stale path or a former GUID fails nothing.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <system_error>
#include <thread>
#include <vector>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Builders/TestBuilders.h"
#include "Assets/Documents/DocumentTestTypes.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Reflect/ScopedTestTypes.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/ByteStream.h"
#include "Assets/Catalog/CookedRegistry.h"
#include "Assets/Cook/CookReport.h"
#include "Assets/Cook/Cooker.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/Io/LooseChunkSource.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaTypes.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Pipeline/BuilderRegistry.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Types/CookedContainer.h"
#include "BuildConfig.h"
#include "Hash/Compression.h"
#include "Jobs/WorkerPool.h"
#include "Platform/BlockingIoBackend.h"
#include "Platform/FileLock.h"
#include "Platform/FileMove.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"

#include <Windows.h>

using namespace frt;
using namespace frt::assets;


namespace
{
// ---------------- The route from a test file to a test builder ----------------


// A test importer: claims its extension, records frt.Raw and names one builder for the main asset.
class CCookTestImporter final : public IAssetImporter
{
public:
	CCookTestImporter (
		FStringLiteral Name,
		std::span<const FStringLiteral> Extensions,
		FStringLiteral Builder,
		FStringView Version)
		: BuilderName(Builder)
	{
		Desc.Name = Name;
		Desc.Extensions = Extensions;
		Desc.AnalyzeVersion = SGuid::Parse(Version).value_or(SGuid {});
		Desc.MainType = EAssetTypeIndex::Raw;
		Desc.bAvailable = true;
	}

	virtual const SImporterDesc& GetInfo () const noexcept override { return Desc; }

	virtual bool Analyze (const SAnalyzeInput&, const SResolvedSettings&, SAnalyzeResult&) const override
	{
		return true;
	}

	virtual void GetBuilds (const SAnalyzeResult&, std::vector<SBuildRequest>& Out) const override
	{
		Out.push_back(SBuildRequest { BuilderName, 0u });
	}

private:
	SImporterDesc Desc {};
	FStringLiteral BuilderName;
};


/**
 * The one test builder of this file, beside TestBuilders.h's family, which writes no cooked container: its Header is §11.3's
 * container as WriteCookedDataChunk writes it (one import, an empty payload) with ContainerVersion 2, which this build
 * does not read - so the cook's reader of a Header's imports is shown to be the container's one reader (ReadCookedContainer,
 * which refuses it with the same text ReadCookedDataChunk did before M8).
 */
class CForeignContainerTestBuilder final : public test::CTestBuilderBase
{
public:
	CForeignContainerTestBuilder () noexcept
		: CTestBuilderBase(
			test::detail::MakeTestBuilderInfo("Test.CookForeignContainer", "3e9a7c5b1d2f4a68b0c4d6e8f1a3b5c7"))
	{}

	virtual EBuildResult Build (
		IBuildContext& Context,
		const SResolvedSettings& /*Settings*/,
		SBuildOutputs& Out) const override
	{
		CountBuild();
		if (Context.IsCancelled())
		{
			return EBuildResult::Cancelled;
		}
		const SCookedImport imports[] = { SCookedImport {
			SGuid::Parse("4fab8d6c2e3a4b79a1d5e7f9b2c4d6e8").value_or(SGuid {}), 0u
		} };
		std::vector<uint8>& header = Out.Add("Header");
		WriteCookedDataChunk(SCookedDataHeader {}, imports, {}, header);
		header[4] = 2u;   // u16 ContainerVersion, little endian
		return EBuildResult::Ok;
	}
};


const CForeignContainerTestBuilder GForeignContainerTestBuilder;

constexpr FStringLiteral CountingExtensions[] = { ".cookcount" };
constexpr FStringLiteral RhiExtensions[] = { ".cookrhi" };
constexpr FStringLiteral UpstreamExtensions[] = { ".cookup" };
constexpr FStringLiteral ForeignExtensions[] = { ".cookfrtc" };
const CCookTestImporter GCookCountingImporter(
	"Test.CookCountingImporter",
	CountingExtensions,
	"Test.Counting",
	"5b1e9c7a2d4f4e60a8c3b5d7e9f1a2c4");
const CCookTestImporter GCookRhiImporter(
	"Test.CookRhiImporter",
	RhiExtensions,
	"Test.Rhi",
	"6c2f0d8b3e5a4f71b9d4c6e8f0a2b3d5");
const CCookTestImporter GCookUpstreamImporter(
	"Test.CookUpstreamImporter",
	UpstreamExtensions,
	"Test.Upstream",
	"7d3a1e9c4f6b4a82ac5e7d9f1b3c4e6a");
const CCookTestImporter GCookForeignImporter(
	"Test.CookForeignImporter",
	ForeignExtensions,
	"Test.CookForeignContainer",
	"8e4b2f0d5a7c4b93bd6f8e0a2c4d5f7b");
const CCookTestImporter* const CookImporters[] = {
	&GCookCountingImporter, &GCookRhiImporter, &GCookUpstreamImporter, &GCookForeignImporter
};
const test::CTestBuilderBase* const CookBuilders[] = {
	&test::GCountingTestBuilder, &test::GRhiTestBuilder, &test::GUpstreamTestBuilder, &GForeignContainerTestBuilder
};

bool RegisterCookPipeline ()
{
	static const reflect::SRegisterContext context = [] ()
	{
		reflect::SRegisterContext out;
		out.ModuleName = "Core-Test.Cook";
		for (uint8& byte : out.CodeStamp.Bytes)
		{
			byte = 0xC6u;
		}
		return out;
	}();
	bool bRegistered = true;
	for (const CCookTestImporter* importer : CookImporters)
	{
		bRegistered = RegisterGameImporter(*importer, context) && bRegistered;
	}
	for (const test::CTestBuilderBase* builder : CookBuilders)
	{
		bRegistered = CBuilderRegistry::Get().RegisterModule(*builder, context) && bRegistered;
		const_cast<test::CTestBuilderBase*>(builder)->ResetBuildCount();
	}
	return bRegistered;
}

void UnregisterCookPipeline ()
{
	for (const CCookTestImporter* importer : CookImporters)
	{
		(void)UnregisterGameImporter(*importer);
	}
	for (const test::CTestBuilderBase* builder : CookBuilders)
	{
		(void)CBuilderRegistry::Get().Unregister(*builder);
	}
}

// Deterministic bytes zstd cannot shrink: the DDC stores them as they are.
std::vector<uint8> NoiseBytes (uint32 Size, uint64 Seed)
{
	std::vector<uint8> bytes(Size);
	uint64 state = Seed * 0x9E3779B97F4A7C15ull + 1u;
	for (uint8& byte : bytes)
	{
		state ^= state << 13u;
		state ^= state >> 7u;
		state ^= state << 17u;
		byte = static_cast<uint8>(state >> 32u);
	}
	return bytes;
}

// Bytes that compress well: the DDC stores them as one zstd frame.
std::vector<uint8> RepetitiveBytes (uint32 Size)
{
	std::vector<uint8> bytes(Size);
	for (uint32 i = 0u; i < Size; ++i)
	{
		bytes[i] = static_cast<uint8>('a' + (i / 64u) % 4u);
	}
	return bytes;
}

// An uncompressed 32-bit TGA of Width x Height texels of one colour (rows top to bottom), which stb_image decodes: the
// Texture importer's input, which the Texture builder builds since M8 (a header alone would fail its build).
std::vector<uint8> MakeTga (uint32 Width, uint32 Height)
{
	std::vector<uint8> tga = {
		0u, 0u, 2u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, uint8(Width), uint8(Width >> 8u), uint8(Height),
		uint8(Height >> 8u), 32u, 0x28u
	};
	for (uint32 i = 0u; i < Width * Height; ++i)
	{
		tga.insert(tga.end(), { 0x30u, 0x60u, 0x90u, 0xFFu });   // BGRA
	}
	return tga;
}

std::vector<uint8> ReadBytes (const std::filesystem::path& Path)
{
	std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(Path);
	return bytes ? std::move(*bytes) : std::vector<uint8>();
}

// Every file below Root as '/'-separated relative paths, sorted.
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
	if (files != ListFiles(B))
	{
		return ::testing::AssertionFailure()
			<< "the file lists differ: " << files.size() << " and " << ListFiles(B).size() << " files";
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
	return ::testing::AssertionSuccess();
}

// SCookOptions::MoveForTest: a move whose source ends with one of these suffixes is refused; any other is the real one.
std::vector<FString> GRefusedMoveSources;

bool MoveRefusingSources (const std::filesystem::path& From, const std::filesystem::path& To, FString* OutError)
{
	const FString from = FString::FromPath(From);
	for (const FString& suffix : GRefusedMoveSources)
	{
		if (from.View().EndsWith(suffix.View()))
		{
			if (OutError != nullptr)
			{
				*OutError = FString::Format("the test refuses to move {}", suffix);
			}
			return false;
		}
	}
	return platform::MoveFileNoReplace(From, To, OutError);
}

// A directory below Root whose path is Units UTF-16 units long (unless Root alone is longer), padded with non-ASCII
// components of at most 60 units, with Win64-D3D12 as its last component.
std::filesystem::path MakeDeepOutput (const std::filesystem::path& Root, size_t Units)
{
	// Each letter is one UTF-16 unit (none lies outside the BMP), so a component of N letters is N units long.
	constexpr FStringLiteral letters[] = { "д", "о", "в", "г", "и", "й", "-", "长", "路", "径" };
	const std::filesystem::path name = "Win64-D3D12";
	std::filesystem::path parent = Root;
	while (parent.native().size() + 2u + name.native().size() < Units)   // two separators: the padding's and the name's
	{
		const size_t room = std::min<size_t>(Units - parent.native().size() - 2u - name.native().size(), 60u);
		FString component;
		for (size_t letter = 0u; letter < room; ++letter)
		{
			component.Append(letters[letter % std::size(letters)]);
		}
		parent /= component.ToPath();
	}
	return parent / name;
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


// ---------------- The fixture ----------------


class CookTest : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
#if !FRT_WITH_DEV_TOOLS
		GTEST_SKIP() << "the cooker is a dev tool: Release hosts mount a cook, they never make one";
#else
		// The tree is named after the test's line, not its name, as CookDataTest's is (6908c2c): with a TEMP of 101
		// characters, a name of over 80 put the copies the tests make of their outputs (std::filesystem::copy, no
		// long-path prefix) past MAX_PATH, and five tests failed on the copy, not on the cook.
		const ::testing::TestInfo* test = ::testing::UnitTest::GetInstance()->current_test_info();
		Tree = std::make_unique<test::rules::CRulesTree>(FString::Format("Кукінг 烹饪 {}", test->line()).View());
		Tree->WriteEngineRules("FormatVersion: 1\n");
		Tree->WriteProjectRules(
			FString::Format("FormatVersion: 1\nScan:\n  Raw: [ \"/Project/Bin/*.bin\" ]\n{}", ExtraRules()).View());
		DdcDir = Tree->Tree.Root / FStringView("Кеш DDC 缓存").ToPath();
		FString error;
		ASSERT_TRUE(Ddc.Open(DdcDir, &error)) << error.CStr();
		Pool = std::make_unique<jobs::CWorkerPool>(jobs::SWorkerPoolDesc { .ThreadCount = 4u });
		ASSERT_TRUE(RegisterCookPipeline());
#endif
	}

	virtual void TearDown () override
	{
		GRefusedMoveSources.clear();
		Services.clear();
		Chunks.clear();
		ExtraDdcs.clear();
		StopRegistry();
		Pool.reset();
		UnregisterCookPipeline();
		Ddc.Close();
		Tree.reset();
	}

	// Rule-file lines a test adds below the fixture's (a Rules: block).
	[[nodiscard]] virtual FStringView ExtraRules () const { return {}; }

	[[nodiscard]] std::filesystem::path ProjectDir () const { return Tree->Tree.ProjectDir(); }

	void WriteContent (FStringView Relative, std::span<const uint8> Bytes) const
	{
		const std::filesystem::path path = Tree->Tree.ProjectContent() / Relative.ToPath();
		ASSERT_TRUE(platform::WriteFileBytes(path, Bytes)) << FString::FromPath(path).CStr();
	}

	void WriteContent (FStringView Relative, FStringView Text) const { WriteContent(Relative, Text.AsBytes()); }

	// Relative's meta, with that GUID and those FormerPaths (what a move writes into it), and a Chunk: when given.
	void WriteMeta (
		FStringView Relative,
		FStringView Guid,
		std::vector<FString> FormerPaths = {},
		std::optional<uint16> Chunk = {}) const
	{
		SAssetMeta meta;
		meta.Guid = SGuid::Parse(Guid).value_or(SGuid {});
		ASSERT_TRUE(meta.Guid.IsValid()) << FString(Guid).CStr();
		meta.FormerPaths = std::move(FormerPaths);
		meta.Chunk = Chunk;
		FString text;
		ASSERT_TRUE(EmitMeta(meta, text));
		WriteContent(FString::Format("{}.meta", Relative).View(), text.View());
	}

	CAssetRegistry& StartRegistry (EAssetRegistryOwner Owner = EAssetRegistryOwner::Project)
	{
		SAssetRegistryDesc desc;
		desc.Owner = Owner;
		SMountRoots engine;
		engine.EngineDir = Tree->Tree.EngineDir();
		engine.EngineContentDir = Tree->Tree.EngineContent();
		engine.EngineConfigDir = Tree->Tree.EngineConfig();
		desc.Mounts = std::make_shared<const CMountTable>(
			Owner == EAssetRegistryOwner::Engine ? CMountTable::Resolve(engine, nullptr) : Tree->Resolve());
		desc.Pool = Pool.get();
		Registry = std::make_unique<CAssetRegistry>(std::move(desc));
		Registry->Start();
		EXPECT_TRUE(Registry->WaitForInitialScan(60.0));
		EXPECT_TRUE(test::WaitUntil([this]
		{
			Pool->PumpCompletions();
			Registry->Pump();
			return Registry->IsIdle();
		}, std::chrono::seconds(60)));
		return *Registry;
	}

	// The registry sees a changed file now (no watcher wait).
	void Rescan (FStringView MountPath)
	{
		const std::vector<FString> paths { FString(MountPath) };
		ASSERT_TRUE(Registry->ScanPathsSynchronous(paths, 60.0));
	}

	void StopRegistry ()
	{
		Services.clear();
		if (Registry)
		{
			Registry->ShutDown();
			Registry.reset();
		}
	}


	struct SServiceOptions
	{
		ETarget Target = ETarget::Win64_D3D12;
		CDerivedDataCache* Ddc = nullptr;   // null: the fixture's
		bool bState = true;                 // false: no BuildState (an empty-DDC cook of --verify)
	};


	CBuildService& MakeService (const SServiceOptions& Options)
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

	// A DDC of its own below the tree, empty (another --verify cook's).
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

	[[nodiscard]] SAssetId64 IdOf (FStringView MountPath) const
	{
		const CRegistryView& view = Registry->Live();
		SAssetData data;
		const std::optional<SRecordId> record = view.FindByPath(MountPath);
		EXPECT_TRUE(record.has_value()) << FString(MountPath).CStr() << " has no record";
		return record && view.GetRecord(*record, data) ? data.Id64 : SAssetId64 {};
	}

	std::unique_ptr<test::rules::CRulesTree> Tree;
	std::filesystem::path DdcDir;
	CDerivedDataCache Ddc;
	CAssetHeap Heap;
	std::unique_ptr<jobs::CWorkerPool> Pool;
	std::unique_ptr<CAssetRegistry> Registry;
	std::vector<std::unique_ptr<CDerivedDataCache>> ExtraDdcs;
	std::vector<std::unique_ptr<CDdcChunkSource>> Chunks;
	std::vector<std::unique_ptr<CBuildService>> Services;
};
}


TEST_F(CookTest, ALooseCookReadsBackThroughTheLooseChunkSourceAsTheDdcValuesAndAWarmCookBuildsNothing)
{
	const std::vector<uint8> noise = NoiseBytes(9000u, 61u);
	const std::vector<uint8> text = RepetitiveBytes(20000u);
	WriteContent("Bin/Шум.bin", noise);
	WriteContent("Bin/Текст.bin", text);
	WriteContent("Звук.cookcount", "counting source");
	WriteMeta("Звук.cookcount", "6c6a0b2c3d4e4f5a8b6c7d8e9f0a1b2c", {}, uint16 { 3u });   // a Chunk: M6 does not cook into
	StartRegistry();
	CBuildService& service = MakeService({});
	const std::filesystem::path output = GetCookedDir(ProjectDir(), ETarget::Win64_D3D12);
	const SCookResult result = Cook(service, output);
	ASSERT_TRUE(result.bSucceeded) << DescribeProblems(result.Problems).CStr();
	EXPECT_EQ(result.Report.Assets.size(), 3u);
	EXPECT_EQ(result.Builds.Builds, 3u);
	EXPECT_FALSE(std::filesystem::exists(FString::FromPath(output).Append(".tmp").ToPath()))
		<< "the temporary directory was moved into place";

	// The metadata: the converted sources in byte order, the report as written.
	const std::optional<FString> sources =
		platform::ReadFileText(output / "Metadata" / CookedSourcesFileName.ToPath(), ETextFileEncoding::Raw);
	ASSERT_TRUE(sources.has_value());
	EXPECT_EQ(*sources, "/Project/Bin/Текст.bin\n/Project/Bin/Шум.bin\n/Project/Звук.cookcount\n");
	const std::optional<FString> reportText =
		platform::ReadFileText(output / "Metadata" / CookReportFileName.ToPath(), ETextFileEncoding::Raw);
	ASSERT_TRUE(reportText.has_value());
	EXPECT_FALSE(reportText->Contains(FString::FromPath(Tree->Tree.Root))) << "no absolute path in the report";
	SCookReport report;
	FString reportError;
	ASSERT_TRUE(ReadCookReport(*reportText, report, &reportError)) << reportError.CStr();
	ASSERT_EQ(report.Assets.size(), 3u);
	EXPECT_EQ(report.Target, "Win64-D3D12");
	EXPECT_EQ(report.CookId, result.CookId.ToString());
	for (const SCookReportAsset& asset : report.Assets)
	{
		EXPECT_EQ(asset.Instigator, "AllIncluded") << asset.Path.CStr();
		EXPECT_EQ(asset.RuleSource, "default") << asset.Path.CStr();
		EXPECT_EQ(asset.AssetType, "frt.Raw") << asset.Path.CStr();
		EXPECT_EQ(asset.Chunk, 0u) << asset.Path.CStr() << ": cook v0 cooks chunk 0 (decision 32)";
	}

	// The cooked registry mounts for the target; every chunk read through the loose source, the dispatcher and the
	// blocking backend is the stored bytes of the DDC value the build service located.
	const std::filesystem::path content = output / "Content";
	CCookedRegistry registry;
	SDiagnostic mountError;
	ASSERT_TRUE(registry.Mount(content, ETarget::Win64_D3D12, &mountError)) << mountError.Message.CStr();
	ASSERT_EQ(registry.GetRecordCount(), 3u);
	EXPECT_EQ(registry.GetCookId(), result.CookId);
	for (uint32 record = 0u; record < registry.GetRecordCount(); ++record)
	{
		EXPECT_EQ(registry.GetChunkId(record), 0u)
			<< "record " << record << ": chunk 0, whatever its meta's Chunk: says";
	}
	EXPECT_EQ(registry.ResolvePath("/project/ЗВУК.cookcount"), IdOf("/Project/Звук.cookcount")) << "the portable fold";
	CLooseChunkSource source(registry, content);
	platform::CBlockingIoBackend backend;
	std::vector<SIoGroupResult> groups;
	const SAssetId64 assets[] = {
		IdOf("/Project/Bin/Шум.bin"), IdOf("/Project/Bin/Текст.bin"), IdOf("/Project/Звук.cookcount")
	};
	{
		CIoDispatcher dispatcher(backend, source, *Pool, &Heap);
		CIoBatch batch = dispatcher.NewBatch(ELoadPriority::Normal);
		for (uint32 a = 0u; a < std::size(assets); ++a)
		{
			const uint32 count = dispatcher.GetChunkCount(assets[a]);
			EXPECT_EQ(count, assets[a] == assets[2] ? 1u : 2u) << "Raw: Header and Data; the counting builder: Header";
			for (uint32 i = 0u; i < count; ++i)
			{
				batch.Add(
					SIoChunkId::Make(
						assets[a], static_cast<uint16>(i), i == 0u ? EIoChunkKind::Header : EIoChunkKind::Raw),
					{}, HAsset { a + 1u, 1u }, 1u);
			}
		}
		ASSERT_EQ(batch.Issue(), 3u);
		ASSERT_TRUE(test::WaitUntil([&] ()
		{
			Pool->PumpCompletions();
			dispatcher.DrainCompletions([&] (SIoGroupResult& Group) { groups.push_back(std::move(Group)); });
			return dispatcher.IsIdle();
		}, std::chrono::seconds(20)));
	}
	ASSERT_EQ(groups.size(), 3u);
	bool bSawZstd = false;
	for (const SIoGroupResult& group : groups)
	{
		const SAssetId64 asset = assets[group.Slot.Index - 1u];
		SCOPED_TRACE(FString::Format("asset {:016x}", asset.Value).CStr());
		ASSERT_FALSE(group.bFailed) << group.Error.CStr();
		const std::optional<std::vector<SDdcValueLocation>> locations = service.GetLocations(asset);
		ASSERT_TRUE(locations.has_value());
		ASSERT_EQ(group.Chunks.size(), locations->size());
		for (uint32 i = 0u; i < group.Chunks.size(); ++i)
		{
			const SIoChunkResult& chunk = group.Chunks[i];
			const SDdcValueLocation& location = (*locations)[i];
			EXPECT_EQ(chunk.Codec, location.Codec);
			EXPECT_EQ(chunk.StoredSize, location.StoredSize);
			EXPECT_EQ(chunk.RawSize, location.RawSize);
			EXPECT_EQ(chunk.RawHash, location.RawHash);
			const std::vector<uint8> file = ReadBytes(Ddc.GetRoot() / location.File.ToPath());
			ASSERT_LE(location.Offset + location.StoredSize, file.size());
			EXPECT_EQ(0, std::memcmp(chunk.Block.GetData(), file.data() + location.Offset, chunk.StoredSize))
				<< "chunk " << i;
			bSawZstd = bSawZstd || chunk.Codec == EChunkCodec::Zstd;
			SIoChunkLocation where;
			ASSERT_TRUE(source.Resolve(chunk.Chunk, where));
			EXPECT_EQ(where.Offset, i == 0u ? 0u : LooseChunkAlignment)
				<< "a bulk chunk starts at the next 4 KiB boundary";
		}
		if (asset == assets[0])
		{
			const std::span<const uint8> data(
				static_cast<const uint8*>(group.Chunks[1].Block.GetData()), group.Chunks[1].StoredSize);
			EXPECT_TRUE(std::equal(data.begin(), data.end(), noise.begin(), noise.end()))
				<< "Raw's Data is the file, stored as it is";
		}
		if (asset == assets[1])
		{
			const std::span<const uint8> stored(
				static_cast<const uint8*>(group.Chunks[1].Block.GetData()), group.Chunks[1].StoredSize);
			EXPECT_EQ(compression::DecompressZstd(stored, group.Chunks[1].RawSize), text);
		}
	}
	EXPECT_TRUE(bSawZstd) << "the repetitive file's Data must be stored as zstd for this test to cover the codec";

	// A warm cook into the same DDC and BuildState: nothing built, the same bytes.
	const std::filesystem::path first = Tree->Tree.Root / "Перший";
	std::error_code ec;
	std::filesystem::copy(output, first, std::filesystem::copy_options::recursive, ec);
	ASSERT_FALSE(ec);
	const SCookResult warm = Cook(service, output);
	ASSERT_TRUE(warm.bSucceeded) << DescribeProblems(warm.Problems).CStr();
	EXPECT_EQ(warm.Builds.Builds, 0u);
	EXPECT_EQ(warm.CookId, result.CookId);
	EXPECT_TRUE(SameFiles(first, output));
}

TEST_F(CookTest, AHeadlessCookAfterAD3D12CookIntoTheSameDdcRebuildsOnlyTheFacetRhiArtifacts)
{
	// V25: two facet-None test-builder assets, two Raw files (facet None) and two facet-Rhi test-builder assets.
	WriteContent("Лічильник А.cookcount", "a");
	WriteContent("Лічильник Б.cookcount", "b");
	WriteContent("Bin/Перший.bin", NoiseBytes(3000u, 1u));
	WriteContent("Bin/Другий.bin", NoiseBytes(5000u, 2u));
	WriteContent("Рендер А.cookrhi", "render a");
	WriteContent("Рендер Б.cookrhi", "render b");
	StartRegistry();
	constexpr uint32 FacetNoneArtifacts = 4u;
	constexpr uint32 FacetRhiArtifacts = 2u;

	const std::filesystem::path d3d12 = GetCookedDir(ProjectDir(), ETarget::Win64_D3D12);
	const std::filesystem::path headless = GetCookedDir(ProjectDir(), ETarget::Win64_Headless);
	{
		CBuildService& service = MakeService({ .Target = ETarget::Win64_D3D12 });
		const SCookResult result = Cook(service, d3d12);
		ASSERT_TRUE(result.bSucceeded) << DescribeProblems(result.Problems).CStr();
		EXPECT_EQ(result.Builds.Builds, FacetNoneArtifacts + FacetRhiArtifacts);
		Services.clear();   // its BuildState is committed and closed before the next service reads it
	}
	test::GCountingTestBuilder.ResetBuildCount();
	test::GRhiTestBuilder.ResetBuildCount();
	CBuildService& service = MakeService({ .Target = ETarget::Win64_Headless });
	const SCookResult result = Cook(service, headless);
	ASSERT_TRUE(result.bSucceeded) << DescribeProblems(result.Problems).CStr();
	EXPECT_EQ(test::GCountingTestBuilder.GetBuildCount(), 0u) << "no facet-None artifact builds again";
	EXPECT_EQ(test::GRhiTestBuilder.GetBuildCount(), FacetRhiArtifacts)
		<< "the facet-Rhi builder builds once per artifact";
	EXPECT_EQ(result.Builds.Builds, FacetRhiArtifacts);
	EXPECT_EQ(result.Builds.DdcHits + result.Builds.StateHits + result.Builds.WorkerStateHits, FacetNoneArtifacts);

	// The facet-None chunk files are byte-identical in the two cooks; the facet-Rhi ones are not.
	for (const FStringView path : {
		FStringView("/Project/Лічильник А.cookcount"), FStringView("/Project/Лічильник Б.cookcount"),
		FStringView("/Project/Bin/Перший.bin"), FStringView("/Project/Bin/Другий.bin")
	})
	{
		const std::filesystem::path file = GetLooseChunkPath(IdOf(path)).ToPath();
		const std::vector<uint8> a = ReadBytes(d3d12 / "Content" / file);
		EXPECT_FALSE(a.empty()) << FString(path).CStr();
		EXPECT_EQ(a, ReadBytes(headless / "Content" / file)) << FString(path).CStr();
	}
	for (const FStringView path :
		{ FStringView("/Project/Рендер А.cookrhi"), FStringView("/Project/Рендер Б.cookrhi") })
	{
		const std::filesystem::path file = GetLooseChunkPath(IdOf(path)).ToPath();
		EXPECT_NE(ReadBytes(d3d12 / "Content" / file), ReadBytes(headless / "Content" / file)) << FString(path).CStr();
	}
	CCookedRegistry registry;
	EXPECT_TRUE(registry.Mount(headless / "Content", ETarget::Win64_Headless));
	EXPECT_FALSE(registry.Mount(headless / "Content", ETarget::Win64_D3D12)) << "a cook mounts for its own target only";
}

TEST_F(CookTest, TwoCooksEachFromItsOwnEmptyDdcAreByteIdentical)
{
	WriteContent("Bin/Шум.bin", NoiseBytes(7000u, 9u));
	WriteContent("Bin/Текст.bin", RepetitiveBytes(30000u));
	WriteContent("Bin/Порожній.bin", std::span<const uint8>());
	WriteContent("Звук.cookcount", "counting");
	WriteContent("Рендер.cookrhi", "render");
	StartRegistry();
	const std::filesystem::path outA = Tree->Tree.Root / "Кук А";
	const std::filesystem::path outB = Tree->Tree.Root / "Кук Б";
	CBuildService& serviceA = MakeService({ .Ddc = &MakeEmptyDdc("DDC А"), .bState = false });
	const SCookResult a = Cook(serviceA, outA);
	ASSERT_TRUE(a.bSucceeded) << DescribeProblems(a.Problems).CStr();
	CBuildService& serviceB = MakeService({ .Ddc = &MakeEmptyDdc("DDC Б"), .bState = false });
	const SCookResult b = Cook(serviceB, outB);
	ASSERT_TRUE(b.bSucceeded) << DescribeProblems(b.Problems).CStr();
	EXPECT_EQ(a.Builds.Builds, 5u);
	EXPECT_EQ(b.Builds.Builds, 5u) << "the second cook's DDC is empty too";
	EXPECT_EQ(a.CookId, b.CookId);
	EXPECT_TRUE(SameFiles(outA, outB));
	EXPECT_EQ(ListFiles(outA).size(), 5u + 3u) << "five chunk files, the registry, the report and the sources";
}


namespace
{
class CookReferencesTest : public CookTest
{
protected:
	[[nodiscard]] virtual FStringView ExtraRules () const override
	{
		return "Rules:\n  - { Match: \"/Project/Data/Never.frt\", Cook: Never }\n";
	}
};
}


// M8 (decision 29): the texture is cooked, so a reference to it is satisfied by the cooked texture.
TEST_F(CookReferencesTest, AReferenceToATextureIsSatisfiedByTheCookedTextureAndOneToANeverAssetIsCook001)
{
	const test::CScopedTestTypes types {
		test::TypeDescOf<test::documents::SAmmoRow>(), test::TypeDescOf<test::documents::SWeaponData>()
	};
	ASSERT_TRUE(types.IsRegistered());
	WriteContent("Textures/Камінь.tga", MakeTga(4u, 4u));
	WriteContent(
		"Data/Rifle.frt",
		"$type: DocTest.Weapon\nDisplayName: Rifle\nIcon: /Project/Textures/Камінь.tga\nUpgrade: /Project/Data/Never.frt\n");
	WriteContent("Data/Never.frt", "$type: DocTest.Weapon\nDisplayName: Never\n");
	StartRegistry();
	CBuildService& service = MakeService({});
	const std::filesystem::path output = GetCookedDir(ProjectDir(), ETarget::Win64_D3D12);
	SCookOptions options;
	options.bKeepGoing = true;
	const SCookResult result = Cook(service, output, options);
	EXPECT_FALSE(result.bSucceeded);
	EXPECT_FALSE(std::filesystem::exists(output)) << "a failed cook moves nothing into place";

	std::vector<const SDiagnostic*> cook001;
	for (const SDiagnostic& problem : result.Problems)
	{
		if (problem.Code == Cook001)
		{
			cook001.push_back(&problem);
		}
	}
	ASSERT_EQ(cook001.size(), 1u) << DescribeProblems(result.Problems).CStr();
	EXPECT_EQ(cook001[0]->Subject, "/Project/Data/Rifle.frt");
	EXPECT_EQ(cook001[0]->FieldPath, "Upgrade");
	EXPECT_TRUE(cook001[0]->Message.Contains(
		"AllIncluded → /Project/Data/Rifle.frt.Upgrade → /Project/Data/Never.frt: Cook: Never (Config/Assets.yml"))
		<< cook001[0]->Message.CStr();
	const auto texture = std::find_if(
		result.Report.Assets.begin(), result.Report.Assets.end(),
		[] (const SCookReportAsset& Asset) { return Asset.Path == "/Project/Textures/Камінь.tga"; });
	ASSERT_NE(texture, result.Report.Assets.end()) << "the texture the field names is in the cook set";
	EXPECT_EQ(texture->AssetType, "frt.Texture");
	EXPECT_EQ(texture->Instigator, "AllIncluded");
	ASSERT_EQ(result.Report.Excluded.size(), 1u);
	EXPECT_EQ(result.Report.Excluded[0].Path, "/Project/Data/Never.frt");
	EXPECT_TRUE(result.Report.Excluded[0].Reason.Contains("Cook: Never")) << result.Report.Excluded[0].Reason.CStr();
	StopRegistry();
}

TEST_F(CookTest, TwoPathsWithOneHashAreCook002AndTheFailedCookLeavesTheLastGoodOne)
{
	WriteContent("Bin/Шум.bin", NoiseBytes(2000u, 4u));
	WriteContent("Звук.cookcount", "counting");
	StartRegistry();
	CBuildService& service = MakeService({});
	const std::filesystem::path output = GetCookedDir(ProjectDir(), ETarget::Win64_D3D12);
	const SCookResult good = Cook(service, output);
	ASSERT_TRUE(good.bSucceeded) << DescribeProblems(good.Problems).CStr();
	const std::filesystem::path kept = Tree->Tree.Root / "Збережений";
	std::error_code ec;
	std::filesystem::copy(output, kept, std::filesystem::copy_options::recursive, ec);
	ASSERT_FALSE(ec);

	SCookOptions options;
	options.PathHashForTest = [] (FStringView) -> uint64 { return 0xC00C002ull; };
	const SCookResult collided = Cook(service, output, options);
	EXPECT_FALSE(collided.bSucceeded);
	ASSERT_EQ(collided.Problems.size(), 1u)
		<< "without --keep-going the first failure ends the cook" << DescribeProblems(collided.Problems).CStr();
	EXPECT_EQ(collided.Problems[0].Code, Cook002);
	EXPECT_TRUE(collided.Problems[0].Message.Contains("have one hash")) << collided.Problems[0].Message.CStr();
	EXPECT_TRUE(SameFiles(kept, output)) << "the last good cook stays in place";
	EXPECT_FALSE(std::filesystem::exists(FString::FromPath(output).Append(".tmp").ToPath()));
}

TEST_F(CookTest, APathResolvesInTheCookAsInDevWhenAFileTakesOverAnotherFilesFormerPath)
{
	// Брила.bin was moved from Камінь.bin (its meta keeps the old path) and a new file sits at the old path now; А.bin and
	// Б.bin both list Старий.bin; Плитка.bin lists the current path of a version 1 input map, which no cook converts. None of
	// it is a collision: each path goes to the record dev's FindByPath answers it with, or nowhere when that record is not
	// cooked.
	WriteContent("Bin/Брила.bin", NoiseBytes(1000u, 21u));
	WriteMeta("Bin/Брила.bin", "1c6a0b2c3d4e4f5a8b6c7d8e9f0a1b2c", { "/Project/Bin/Камінь.bin" });
	WriteContent("Bin/Камінь.bin", NoiseBytes(1000u, 22u));
	WriteMeta("Bin/Камінь.bin", "2c6a0b2c3d4e4f5a8b6c7d8e9f0a1b2c");
	WriteContent("Bin/А.bin", NoiseBytes(1000u, 23u));
	WriteMeta("Bin/А.bin", "3c6a0b2c3d4e4f5a8b6c7d8e9f0a1b2c", { "/Project/Bin/Старий.bin" });
	WriteContent("Bin/Б.bin", NoiseBytes(1000u, 24u));
	WriteMeta("Bin/Б.bin", "4c6a0b2c3d4e4f5a8b6c7d8e9f0a1b2c", { "/Project/Bin/Старий.bin" });
	WriteContent("Input/Плитка.frtinputmap", "version: 1\n");
	WriteContent("Bin/Плитка.bin", NoiseBytes(1000u, 25u));
	WriteMeta("Bin/Плитка.bin", "5c6a0b2c3d4e4f5a8b6c7d8e9f0a1b2c", { "/Project/Input/Плитка.frtinputmap" });
	StartRegistry();
	CBuildService& service = MakeService({});
	const std::filesystem::path output = GetCookedDir(ProjectDir(), ETarget::Win64_D3D12);
	const SCookResult result = Cook(service, output);
	ASSERT_TRUE(result.bSucceeded) << DescribeProblems(result.Problems).CStr();
	CCookedRegistry registry;
	ASSERT_TRUE(registry.Mount(output / "Content", ETarget::Win64_D3D12));

	const CRegistryView& view = Registry->Live();
	const auto devAnswer = [&] (FStringView Path) -> std::optional<SAssetId64>
	{
		SAssetData data;
		const std::optional<SRecordId> record = view.FindByPath(Path);
		return record && view.GetRecord(*record, data) && registry.Find(data.Id64).has_value()
			? std::optional<SAssetId64>(data.Id64)
			: std::nullopt;
	};
	EXPECT_EQ(registry.ResolvePath("/Project/Bin/Камінь.bin"), IdOf("/Project/Bin/Камінь.bin"))
		<< "the file now at the old path";
	EXPECT_EQ(registry.ResolvePath("/Project/Bin/Брила.bin"), IdOf("/Project/Bin/Брила.bin"));
	EXPECT_EQ(devAnswer("/Project/Bin/Старий.bin"), IdOf("/Project/Bin/А.bin"))
		<< "dev's pick: the first file in path order";
	EXPECT_EQ(registry.ResolvePath("/Project/Bin/старий.bin"), IdOf("/Project/Bin/А.bin"));
	EXPECT_FALSE(registry.ResolvePath("/Project/Input/Плитка.frtinputmap").has_value())
		<< "dev answers the input map, which no cook holds";
	for (const FStringView path : {
		FStringView("/Project/Bin/Камінь.bin"), FStringView("/Project/Bin/Брила.bin"),
		FStringView("/Project/Bin/Старий.bin"), FStringView("/Project/Input/Плитка.frtinputmap"),
		FStringView("/Project/Bin/Плитка.bin")
	})
	{
		EXPECT_EQ(registry.ResolvePath(path), devAnswer(path)) << FString(path).CStr();
	}
}

TEST_F(CookTest, ABuildThatFailsNowFailsTheCookThoughTheServiceKeepsItsLastGoodOutput)
{
	// Decision 54: once the source names an upstream no record has, Test.Upstream fails and the service keeps the last good
	// output in service (Ensure: Ready, GetFailure: why). The cook must not ship it.
	WriteContent("Збірка.cookup", "plain\n");
	WriteContent("Bin/Шум.bin", NoiseBytes(1500u, 31u));
	StartRegistry();
	CBuildService& service = MakeService({});
	const std::filesystem::path output = GetCookedDir(ProjectDir(), ETarget::Win64_D3D12);
	const SCookResult good = Cook(service, output);
	ASSERT_TRUE(good.bSucceeded) << DescribeProblems(good.Problems).CStr();
	const std::filesystem::path kept = Tree->Tree.Root / "Збережений";
	std::error_code ec;
	std::filesystem::copy(output, kept, std::filesystem::copy_options::recursive, ec);
	ASSERT_FALSE(ec);
	const SAssetId64 id = IdOf("/Project/Збірка.cookup");
	const std::optional<std::vector<SDdcValueLocation>> lastGood = service.GetLocations(id);
	ASSERT_TRUE(lastGood.has_value());

	WriteContent("Збірка.cookup", "upstream 0123456789abcdef0123456789abcdef\n");
	Rescan("/Project/Збірка.cookup");
	const SCookResult stale = Cook(service, output);
	EXPECT_FALSE(stale.bSucceeded);
	ASSERT_EQ(stale.Problems.size(), 1u) << DescribeProblems(stale.Problems).CStr();
	EXPECT_EQ(stale.Problems[0].Subject, "/Project/Збірка.cookup");
	EXPECT_EQ(stale.Problems[0].Code, DiagnosticCode("BUILD001"))
		<< "a failed build step (M7, stage-1 orchestrator decision 3)";
	EXPECT_TRUE(stale.Problems[0].Message.Contains("its build failed")) << stale.Problems[0].Message.CStr();
	EXPECT_TRUE(SameFiles(kept, output)) << "the last good cook stays in place";
	EXPECT_FALSE(std::filesystem::exists(FString::FromPath(output).Append(".tmp").ToPath()));
	// The scenario is decision 54's: the service still answers Ready with the old locations, and says why it failed.
	FString why;
	EXPECT_EQ(service.Ensure(id, EBuildPriority::Cook), EEnsureResult::Ready);
	EXPECT_TRUE(service.GetFailure(id, why));
	EXPECT_EQ(service.GetLocations(id), lastGood);
}

// A scanner or another reader with a file of the cook open keeps Windows from moving the cook's folder: it is waited for.
TEST_F(CookTest, ACookWaitsForAReaderOfTheCookItReplaces)
{
	WriteContent("Bin/Шум.bin", NoiseBytes(2500u, 43u));
	StartRegistry();
	CBuildService& service = MakeService({});
	const std::filesystem::path output = GetCookedDir(ProjectDir(), ETarget::Win64_D3D12);
	const SCookResult first = Cook(service, output);
	ASSERT_TRUE(first.bSucceeded) << DescribeProblems(first.Problems).CStr();
	const std::filesystem::path report = output / "Metadata" / CookReportFileName.ToPath();
	const HANDLE holder = CreateFileW(
		report.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
		FILE_ATTRIBUTE_NORMAL, nullptr);
	ASSERT_NE(holder, INVALID_HANDLE_VALUE);

	std::atomic<bool> bReleased = false;
	std::thread release([&]
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(1500));
		bReleased = true;
		CloseHandle(holder);
	});
	const SCookResult second = Cook(service, output);
	const bool bReleasedOnReturn = bReleased;
	release.join();
	EXPECT_TRUE(second.bSucceeded) << DescribeProblems(second.Problems).CStr();
	EXPECT_TRUE(bReleasedOnReturn) << "the premise: the reader keeps the last cook where it is";
	EXPECT_FALSE(std::filesystem::exists(FString::FromPath(output).Append(".tmp").ToPath()));
	EXPECT_FALSE(std::filesystem::exists(FString::FromPath(output).Append(".old").ToPath()));
}

TEST_F(CookTest, ACookThatCannotMoveIntoPlacePutsTheLastGoodOneBackAndTheNextCookRecoversALoneOldOne)
{
	WriteContent("Bin/Шум.bin", NoiseBytes(2500u, 41u));
	WriteContent("Звук.cookcount", "counting");
	StartRegistry();
	CBuildService& service = MakeService({});
	const std::filesystem::path output = GetCookedDir(ProjectDir(), ETarget::Win64_D3D12);
	const std::filesystem::path temp = FString::FromPath(output).Append(".tmp").ToPath();
	const std::filesystem::path old = FString::FromPath(output).Append(".old").ToPath();
	const SCookResult good = Cook(service, output);
	ASSERT_TRUE(good.bSucceeded) << DescribeProblems(good.Problems).CStr();
	const std::filesystem::path kept = Tree->Tree.Root / "Збережений";
	std::error_code ec;
	std::filesystem::copy(output, kept, std::filesystem::copy_options::recursive, ec);
	ASSERT_FALSE(ec);
	SCookOptions options;
	options.MoveForTest = &MoveRefusingSources;

	// The new cook cannot go in: the last good one is moved back from <Target>.old.
	GRefusedMoveSources = { ".tmp" };
	const SCookResult refused = Cook(service, output, options);
	EXPECT_FALSE(refused.bSucceeded);
	ASSERT_EQ(refused.Problems.size(), 1u) << DescribeProblems(refused.Problems).CStr();
	EXPECT_TRUE(refused.Problems[0].Message.Contains("cannot be moved into place"))
		<< refused.Problems[0].Message.CStr();
	EXPECT_TRUE(SameFiles(kept, output)) << "the last good cook is back in place";
	EXPECT_FALSE(std::filesystem::exists(temp));
	EXPECT_FALSE(std::filesystem::exists(old));

	// The move back fails too (as if the process had died between the moves): the last good cook stays in <Target>.old...
	GRefusedMoveSources = { ".tmp", ".old" };
	const SCookResult stranded = Cook(service, output, options);
	EXPECT_FALSE(stranded.bSucceeded);
	ASSERT_EQ(stranded.Problems.size(), 1u) << DescribeProblems(stranded.Problems).CStr();
	EXPECT_TRUE(stranded.Problems[0].Message.Contains("the previous cook stays in"))
		<< stranded.Problems[0].Message.CStr();
	EXPECT_FALSE(std::filesystem::exists(output));
	EXPECT_TRUE(SameFiles(kept, old));
	GRefusedMoveSources.clear();

	// ...and the next cook moves it back before anything else, even one that fails (COOK002 through the hash seam)...
	SCookOptions collide;
	collide.PathHashForTest = [] (FStringView) -> uint64 { return 0xC00C002ull; };
	const SCookResult collided = Cook(service, output, collide);
	EXPECT_FALSE(collided.bSucceeded);
	EXPECT_TRUE(SameFiles(kept, output)) << "the lone .old is the last good cook again";
	EXPECT_FALSE(std::filesystem::exists(old));

	// ...and a good cook replaces it as usual.
	const SCookResult next = Cook(service, output);
	ASSERT_TRUE(next.bSucceeded) << DescribeProblems(next.Problems).CStr();
	EXPECT_TRUE(SameFiles(kept, output)) << "nothing changed, so the same bytes";
	EXPECT_FALSE(std::filesystem::exists(old));
	EXPECT_FALSE(std::filesystem::exists(temp));
}

TEST_F(CookTest, CooksIntoAnOutputWhoseChunkFilesPassMaxPathReplaceEachOtherAndLeaveNoTmpOrOld)
{
	// I6b: a project root of about 190 characters puts Local/Cooked/<Target>'s chunk files past MAX_PATH. The cook writes
	// them through the long-path-aware file layer, so it has to look at, move and delete <Target>.tmp and <Target>.old
	// through it too: with std::filesystem's deletes the second cook left a partial <Target>.old behind, and from the third
	// on every cook failed. The output here is about 220 UTF-16 units long, so its chunk files lie past MAX_PATH while every
	// directory the cook makes stays below 248 units, the most CreateDirectoryW takes without the extended-length prefix
	// (the file layer adds it from MAX_PATH on).
	constexpr size_t MaxPath = 260u;
	WriteContent("Bin/Шум.bin", NoiseBytes(2500u, 61u));
	WriteContent("Звук.cookcount", "counting");
	StartRegistry();
	CBuildService& service = MakeService({});
	const std::filesystem::path output = MakeDeepOutput(Tree->Tree.Root, 220u);
	if (output.native().size() > 225u)
	{
		GTEST_SKIP() << "the temporary directory's path is too long for this test: its output would be "
			<< output.native().size()
			<< " units, and a directory of the cook's between 248 and 259 units cannot be made";
	}
	const std::filesystem::path temp = FString::FromPath(output).Append(".tmp").ToPath();
	const std::filesystem::path old = FString::FromPath(output).Append(".old").ToPath();
	const std::filesystem::path chunk = output / "Content" / GetLooseChunkPath(IdOf("/Project/Bin/Шум.bin")).ToPath();
	ASSERT_GE(chunk.native().size(), MaxPath) << "the premise: a chunk file past MAX_PATH";

	// Three cooks in a row: each replaces the last and leaves neither directory behind.
	for (uint32 cook = 1u; cook <= 3u; ++cook)
	{
		const SCookResult result = Cook(service, output);
		ASSERT_TRUE(result.bSucceeded) << "cook " << cook << ":" << DescribeProblems(result.Problems).CStr();
		EXPECT_TRUE(platform::Stat(chunk).has_value()) << "cook " << cook;
		EXPECT_FALSE(platform::Stat(old).has_value()) << "cook " << cook << " left " << FString::FromPath(old).CStr();
		EXPECT_FALSE(platform::Stat(temp).has_value()) << "cook " << cook << " left " << FString::FromPath(temp).CStr();
	}

	// An earlier cook's <Target>.old that cannot be removed (a file in it held open without FILE_SHARE_DELETE) fails the cook
	// before anything moves: the last good cook stays in place, and the cook's own <Target>.tmp goes.
	FString holder;
	FString error;
	std::optional<platform::CExclusiveFileLock> held = platform::TryLockFileExclusive(
		old / FStringView("Content/Тримаю.lock").ToPath(), "the test holds it", &holder, &error);
	ASSERT_TRUE(held.has_value()) << error.CStr();
	const SCookResult blocked = Cook(service, output);
	EXPECT_FALSE(blocked.bSucceeded);
	ASSERT_EQ(blocked.Problems.size(), 1u) << DescribeProblems(blocked.Problems).CStr();
	EXPECT_TRUE(blocked.Problems[0].Message.Contains("cannot be removed")) << blocked.Problems[0].Message.CStr();
	EXPECT_TRUE(platform::Stat(chunk).has_value()) << "the last good cook stays in place";
	EXPECT_FALSE(platform::Stat(temp).has_value());

	// Let go, the leftover goes with the next cook.
	held.reset();
	const SCookResult next = Cook(service, output);
	ASSERT_TRUE(next.bSucceeded) << DescribeProblems(next.Problems).CStr();
	EXPECT_TRUE(platform::Stat(chunk).has_value());
	EXPECT_FALSE(platform::Stat(old).has_value());
	EXPECT_FALSE(platform::Stat(temp).has_value());
}

TEST_F(CookTest, AValueWhoseDdcBytesNoLongerMatchIsRebuiltOnceAndCookedAsBefore)
{
	// Decision 36 under the cooker: a located value that fails its raw hash is a DDC miss; the service rebuilds it and the
	// copy is tried once more.
	WriteContent("Bin/Шум.bin", NoiseBytes(3000u, 51u));
	StartRegistry();
	CBuildService& service = MakeService({});
	const std::filesystem::path output = GetCookedDir(ProjectDir(), ETarget::Win64_D3D12);
	const SCookResult good = Cook(service, output);
	ASSERT_TRUE(good.bSucceeded) << DescribeProblems(good.Problems).CStr();
	EXPECT_EQ(good.Retried, 0u);
	const std::filesystem::path kept = Tree->Tree.Root / "Збережений";
	std::error_code ec;
	std::filesystem::copy(output, kept, std::filesystem::copy_options::recursive, ec);
	ASSERT_FALSE(ec);

	// One byte of the Data value flipped where the DDC stores it (inline in its record: 3000 bytes zstd cannot shrink).
	const std::optional<std::vector<SDdcValueLocation>> locations = service.GetLocations(IdOf("/Project/Bin/Шум.bin"));
	ASSERT_TRUE(locations.has_value());
	ASSERT_EQ(locations->size(), 2u);
	const SDdcValueLocation& data = (*locations)[1];
	ASSERT_EQ(data.Codec, EChunkCodec::None);
	const std::filesystem::path file = Ddc.GetRoot() / data.File.ToPath();
	std::vector<uint8> bytes = ReadBytes(file);
	ASSERT_LE(data.Offset + data.StoredSize, bytes.size());
	bytes[static_cast<size_t>(data.Offset + data.StoredSize / 2u)] ^= 0xFFu;
	FString error;
	ASSERT_TRUE(platform::WriteFileBytes(file, bytes, false, &error)) << error.CStr();

	const SCookResult retried = Cook(service, output);
	ASSERT_TRUE(retried.bSucceeded) << DescribeProblems(retried.Problems).CStr();
	EXPECT_EQ(retried.Retried, 1u);
	EXPECT_EQ(retried.Builds.Misses, 1u) << "one ReportReadFailure";
	EXPECT_EQ(retried.Builds.Builds, 1u) << "the Raw builder ran again for it";
	EXPECT_TRUE(SameFiles(kept, output)) << "the rebuilt value is cooked byte for byte as before";
}

TEST_F(CookTest, AValueWhoseDdcBytesNoLongerMatchAndWhoseRebuildFailsFailsTheCookWithBuild001AndTheFailureText)
{
	WriteContent("Bin/Шум.bin", NoiseBytes(3000u, 52u));
	StartRegistry();
	CBuildService& service = MakeService({});
	const std::filesystem::path output = GetCookedDir(ProjectDir(), ETarget::Win64_D3D12);
	const SCookResult good = Cook(service, output);
	ASSERT_TRUE(good.bSucceeded) << DescribeProblems(good.Problems).CStr();
	const std::filesystem::path kept = Tree->Tree.Root / "Збережений";
	std::error_code ec;
	std::filesystem::copy(output, kept, std::filesystem::copy_options::recursive, ec);
	ASSERT_FALSE(ec);

	// One byte of the Data value flipped where the DDC stores it, as in the case above; then the source held open without
	// share-read, so the rebuild the miss starts cannot read it (the service's state still answers the first Ensure).
	const std::optional<std::vector<SDdcValueLocation>> locations = service.GetLocations(IdOf("/Project/Bin/Шум.bin"));
	ASSERT_TRUE(locations.has_value());
	ASSERT_EQ(locations->size(), 2u);
	const SDdcValueLocation& data = (*locations)[1];
	ASSERT_EQ(data.Codec, EChunkCodec::None);
	const std::filesystem::path file = Ddc.GetRoot() / data.File.ToPath();
	std::vector<uint8> bytes = ReadBytes(file);
	ASSERT_LE(data.Offset + data.StoredSize, bytes.size());
	bytes[static_cast<size_t>(data.Offset + data.StoredSize / 2u)] ^= 0xFFu;
	FString error;
	ASSERT_TRUE(platform::WriteFileBytes(file, bytes, false, &error)) << error.CStr();
	const std::filesystem::path source = Tree->Tree.ProjectContent() / FStringView("Bin/Шум.bin").ToPath();
	const HANDLE holder =
		CreateFileW(source.c_str(), GENERIC_READ, 0u, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	ASSERT_NE(holder, INVALID_HANDLE_VALUE);
	const SCookResult failed = Cook(service, output);
	CloseHandle(holder);

	EXPECT_FALSE(failed.bSucceeded);
	EXPECT_EQ(failed.Retried, 1u);
	ASSERT_EQ(failed.Problems.size(), 1u) << DescribeProblems(failed.Problems).CStr();
	const SDiagnostic& problem = failed.Problems[0];
	EXPECT_EQ(problem.Code, DiagnosticCode("BUILD001")) << DescribeProblems(failed.Problems).CStr();
	EXPECT_EQ(problem.Subject, "/Project/Bin/Шум.bin");
	EXPECT_TRUE(problem.Message.View().StartsWith("its build failed: ")) << problem.Message.CStr();
	EXPECT_TRUE(problem.Message.Contains("its source /Project/Bin/Шум.bin cannot be read"))
		<< "the step's failure text: " << problem.Message.CStr();
	EXPECT_TRUE(problem.Message.Contains("it was built again because its DDC value could not be copied"))
		<< problem.Message.CStr();
	EXPECT_TRUE(SameFiles(kept, output)) << "the last good cook stays in place";
}

TEST_F(CookTest, AHeaderOfAContainerVersionThisBuildDoesNotReadFailsTheCookWithTheContainerReadersReason)
{
	WriteContent("Чужий.cookfrtc", "a container of version 2");
	StartRegistry();
	CBuildService& service = MakeService({});
	const std::filesystem::path output = GetCookedDir(ProjectDir(), ETarget::Win64_D3D12);
	const SCookResult result = Cook(service, output);
	EXPECT_FALSE(result.bSucceeded);
	ASSERT_EQ(result.Problems.size(), 1u) << DescribeProblems(result.Problems).CStr();
	EXPECT_EQ(result.Problems[0].Subject, "/Project/Чужий.cookfrtc");
	EXPECT_TRUE(result.Problems[0].Message.Contains(
		"its Header's imports cannot be read: its Header is no cooked container this build reads: "
		"cooked container version 2, this build reads 1"))
		<< result.Problems[0].Message.CStr();
	EXPECT_EQ(GForeignContainerTestBuilder.GetBuildCount(), 1u);
	EXPECT_FALSE(std::filesystem::exists(output)) << "a failed cook moves nothing into place";
}

TEST_F(CookTest, AConstantOfTheSourceCodeThatThePackageCannotResolveFailsTheCookBeforeItBuilds)
{
	const FStringView guid = "6c6a0b2c3d4e4f5a8b6c7d8e9f0a1b2c";
	WriteContent("Bin/Шум.bin", "noise");
	WriteMeta("Bin/Шум.bin", guid, { FString("/Project/Старе.bin") });
	const std::filesystem::path source = ProjectDir() / "Source" / FStringView("Гра.cpp").ToPath();
	const std::filesystem::path output = GetCookedDir(ProjectDir(), ETarget::Win64_D3D12);
	const auto cook = [&] (FStringView Uses, bool bPathLookup, FStringView MoreRules = {})
	{
		StopRegistry();
		Tree->WriteProjectRules(FString::Format(
			"FormatVersion: 1\nScan:\n  Raw: [ \"/Project/Bin/*.bin\" ]\n{}{}",
			bPathLookup ? "" : "Cook:\n  PathLookup: false\n", MoreRules));
		test::rules::WriteFile(source, Uses);
		StartRegistry();
		SCookOptions options;
		options.bKeepGoing = true;
		return Cook(MakeService({}), output, options);
	};
	const FString good = FString::Format("FRT_ASSET(\"{}\", \"/Project/Bin/Шум.bin\");\n", guid);
	const FString stale = FString::Format("FRT_ASSET(\"{}\", \"/Project/Старе.bin\");\n", guid);
	const FString byPath = "FRT_ASSET(\"/Project/Bin/Шум.bin\");\n";
	const FString dead = "FRT_ASSET(\"/Project/Нема.bin\");\n";

	const SCookResult fine = cook(good + stale + byPath, true);
	EXPECT_TRUE(fine.bSucceeded) << DescribeProblems(fine.Problems).CStr();
	const SCookResult pathless = cook(good + stale + byPath, false);
	EXPECT_FALSE(pathless.bSucceeded);
	ASSERT_EQ(pathless.Problems.size(), 1u) << DescribeProblems(pathless.Problems).CStr();
	EXPECT_EQ(pathless.Problems[0].Code, kRef010);
	EXPECT_EQ(pathless.Problems[0].Severity, ESeverity::Error);
	EXPECT_EQ(pathless.Problems[0].File, "Source/Гра.cpp");
	EXPECT_EQ(pathless.Problems[0].Line, 3u);
	EXPECT_TRUE(pathless.Problems[0].Message.Contains("Cook.PathLookup")) << pathless.Problems[0].Message.CStr();
	EXPECT_TRUE(cook(good + stale, false).bSucceeded);

	const SCookResult broken = cook(dead + byPath + dead, true);
	EXPECT_FALSE(broken.bSucceeded);
	ASSERT_EQ(broken.Problems.size(), 2u) << DescribeProblems(broken.Problems).CStr();
	EXPECT_EQ(broken.Problems[0].Code, kRef008);
	EXPECT_EQ(broken.Problems[0].Severity, ESeverity::Error);
	EXPECT_EQ(broken.Problems[1].Line, 3u);
	const SCookResult asInfo = cook(dead, true, "Validation: { REF008: Info }\n");
	EXPECT_FALSE(asInfo.bSucceeded) << "a package without the asset is broken, whatever validate calls it";
	ASSERT_EQ(asInfo.Problems.size(), 1u) << DescribeProblems(asInfo.Problems).CStr();
	EXPECT_EQ(asInfo.Problems[0].Severity, ESeverity::Error);

	// Without --keep-going it stops there, with nothing built, and the last good cook stays.
	WriteContent("Bin/Новий.bin", "another one");
	StopRegistry();
	StartRegistry();
	const SCookResult stopped = Cook(MakeService({}), output);
	EXPECT_FALSE(stopped.bSucceeded);
	EXPECT_EQ(stopped.Problems.size(), 1u) << DescribeProblems(stopped.Problems).CStr();
	EXPECT_EQ(stopped.Builds.Builds, 0u);
	EXPECT_TRUE(std::filesystem::exists(output / "Content" / "AssetRegistry.bin"));

	// Nobody knows what a file names that cannot be read.
	test::rules::WriteFile(source, good);
	const HANDLE busy = ::CreateFileW(
		source.c_str(), GENERIC_READ | GENERIC_WRITE, 0u, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	ASSERT_NE(busy, INVALID_HANDLE_VALUE);
	const SCookResult unread = Cook(MakeService({}), output);
	::CloseHandle(busy);
	EXPECT_FALSE(unread.bSucceeded);
	ASSERT_EQ(unread.Problems.size(), 1u) << DescribeProblems(unread.Problems).CStr();
	EXPECT_EQ(unread.Problems[0].Severity, ESeverity::Error);
	EXPECT_TRUE(unread.Problems[0].File.EndsWith("Source/Гра.cpp")) << unread.Problems[0].File.CStr();
	EXPECT_TRUE(Cook(MakeService({}), output).bSucceeded);
}

TEST_F(CookTest, ACookOfTheEngineReadsTheEnginesSourceCode)
{
	Tree->WriteEngineRules("FormatVersion: 1\nScan:\n  Raw: [ \"/Engine/Bin/*.bin\" ]\n");
	Tree->WriteEngineContent("Bin/Шум.bin", "noise");
	const std::filesystem::path source = Tree->Tree.EngineDir() / "Core" / "Source" / FStringView("Рушій.h").ToPath();
	const std::filesystem::path output = Tree->Tree.Root / "Cooked";
	StartRegistry(EAssetRegistryOwner::Engine);
	test::rules::WriteFile(source, "FRT_ASSET(\"/Engine/Bin/Нема.bin\");\n");
	const SCookResult broken = Cook(MakeService({}), output);
	EXPECT_FALSE(broken.bSucceeded);
	ASSERT_EQ(broken.Problems.size(), 1u) << DescribeProblems(broken.Problems).CStr();
	EXPECT_EQ(broken.Problems[0].Code, kRef008);
	EXPECT_EQ(broken.Problems[0].Subject, "/Engine");
	EXPECT_EQ(broken.Problems[0].File, "Core/Source/Рушій.h");
	test::rules::WriteFile(source, "FRT_ASSET(\"/Engine/Bin/Шум.bin\");\n");
	const SCookResult fine = Cook(MakeService({}), output);
	EXPECT_TRUE(fine.bSucceeded) << DescribeProblems(fine.Problems).CStr();
}
