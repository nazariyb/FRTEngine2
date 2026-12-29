// The build service (Assets/Pipeline/BuildService.h; AssetManager-Design §7.2-§7.4, §7.9, §7.13, §9.3; M6 decisions 36,
// 46, 48, 54, 55; piece C6), over a scratch project with non-ASCII paths, a DDC of its own (never the machine's), the Raw
// builder, the test builder family (TestBuilders.h, registered as module builders behind small test importers) and
// Core-TestGame's Test.Blob. Invariants:
// - a cold ensure builds and publishes every value, and each location resolves through the chunk source to the bytes
//   built; a new service over the same BuildState builds nothing, reads no DDC manifest or record and publishes every
//   location from Ensure on the main thread; a source edit rebuilds exactly that asset;
// - a builder whose upstream is not built yet restarts once and completes; a step that needs itself, or two that need
//   each other, fail with the scheduler's cycle error instead of waiting;
// - a transient build (an unsaved edit) and a CRLF source (VCS001) build in memory, publish blocks, and write nothing to
//   the DDC or BuildState; a newer revision replaces an older one and an older one is ignored; the CRLF source's build
//   is journaled (B and E), the unsaved edit's is not; the unsaved build serves until its own file changes, and
//   DrainChanged lists only its publication and its drop, never a stored or VCS001 rebuild; an unsaved edit's build that a
//   registry commit overlapped (an upstream saved, its own file saved) publishes nothing and builds again, so the edit is
//   published once, over what the registry holds (§7.9);
// - a read-only service appends nothing to BuildState.log or BuildJournal.log; beside a live owner it takes the owner's
//   running step (a B line since the owner started, no E yet) for running, not crashed, and an earlier crash for one;
// - a text reference in a §4.4 name form (`DataTable:Table#Row`) resolves through the primary directory as a recorded
//   Build:Path input, which a new service judges current on the main thread;
// - a facet-None step keys alike for Win64-D3D12 and Win64-Headless (a DDC hit across targets), a facet-Rhi step does not;
// - Test.Blob's key carries its module's CodeStamp: another stamp rebuilds it, the same stamp hits;
// - a process killed inside a builder leaves the step Crashed in the next process, which builds it 0 times until Retry
//   and answers Failed without publishing the output from before the edit that crashed;
//   a failed rebuild keeps the previous locations in service, and so does a new service over that state; a failure is
//   recorded with the inputs its builder read, so one caused by an absent upstream ends when that asset appears, and a
//   step that failed only because its input failed is not recorded at all;
// - Quiesce lets a requested step on a worker finish and commits it to BuildState before it closes the logs, and drops a step
//   that waits in the pool for a worker (an asset's, an unsaved edit's, a check's), which neither runs nor holds the exit, and
//   with a waiting request the running step that nothing else needs; after it nothing is
//   appended: a later ensure is refused, and a barrier and the destruction leave both logs byte-unchanged; the
//   destruction waits for a step a worker still holds (its plan points at the service's journal); Quiesce closes the
//   journal only once no worker holds a step, even one its wait for the running steps gave up on, so no B line is left
//   without its E line;
// - --determinism-check and -Ddc:Verify=100 report the nondeterministic builder's BUILD002 and pass the counting builder;
// - a DDC read failure deletes the record and rebuilds once;
// - `assets build` builds a project's Raw file into the DDC and BuildState, and `assets status --json` lists a failed
//   step's diagnostics (two AssetTool launches);
// - a Rebuild runs the builder once over a current output, whether BuildState or the DDC names it, and compares: the same
//   bytes store and record nothing, others are BUILD002 and are served from then on; one that fails changes nothing;
// - the problem list holds what a failed build reported, at the severity its folder gives, while a build would still fail
//   that way: a recorded failure (also at the next start), a crash, one its input's failure caused, an unsaved edit's.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <system_error>
#include <thread>
#include <vector>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Builders/BusyWorkers.h"
#include "Assets/Builders/TestBuilders.h"
#include "Assets/Meta/MigrationsTestUtils.h"
#include "Assets/Types/DataTypesTestTypes.h"
#include "Log/LogCapture.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "TestGame/TestGame.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/BuildState.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Editing/DocumentSnapshot.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/OwnerLock.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Pipeline/BuilderRegistry.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Types/CookedContainer.h"
#include "BuildConfig.h"
#include "EnginePaths.h"
#include "Hash/Compression.h"
#include "Engine/Engine.h"
#include "Engine/GameModule.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/ModuleRelease.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"
#include "Reflect/DataTree.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;


namespace
{
// ---------------- The route from a test file to a test builder ----------------


// A test importer: claims its extensions, records frt.Raw (Analyze reads nothing) and names one builder for the main asset.
class CTestImporter final : public IAssetImporter
{
public:
	CTestImporter (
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


constexpr FStringLiteral CountingExtensions[] = { ".counting", ".counting.yml" };
constexpr FStringLiteral RhiExtensions[] = { ".rhi" };
constexpr FStringLiteral UpstreamExtensions[] = { ".upstream" };
constexpr FStringLiteral NondeterministicExtensions[] = { ".nondet" };
constexpr FStringLiteral ReaderExtensions[] = { ".reader", ".reader.yml" };
constexpr FStringLiteral DocumentExtensions[] = { ".tdoc" };
constexpr FStringLiteral FlakyExtensions[] = { ".flaky" };
constexpr FStringLiteral kReportExtensions[] = { ".report" };


// "Test.Reader" (this suite's own): reads, through ReadInputFile (recorded File inputs), its own meta - a file with no
// record of its own - and the file beside its source named "<source>.side", which no importer claims; then its
// source. Header = "reader:" + the source + "|" + the meta's bytes + "|" + the side file's ("-" for one it cannot read).
// Reading the files before the source puts them before the ReadSource hook, so a held step has read them.
class CReaderTestBuilder final : public test::CTestBuilderBase
{
public:
	CReaderTestBuilder () noexcept
		: CTestBuilderBase(test::detail::MakeTestBuilderInfo("Test.Reader", "c5e8a1f3b7d24c69a0e4b2d6f8a1c3e5"))
	{}

	virtual EBuildResult Build (
		IBuildContext& Context,
		const SResolvedSettings& /*Settings*/,
		SBuildOutputs& Out) const override
	{
		CountBuild();
		const FString path(Context.GetAsset().MountPath);
		std::vector<uint8> files[2];
		const FString names[2] = { GetMetaPath(path.View()), FString::Format("{}.side", path) };
		bool bRead[2] = {};
		for (uint32 i = 0u; i < 2u; ++i)
		{
			bRead[i] = Context.ReadInputFile(names[i].View(), files[i]) == EInputResult::Ok;
		}
		const std::span<const uint8> source = Context.ReadSource();
		std::vector<uint8>& header = Out.Add("Header");
		test::detail::AppendText(header, "reader:");
		test::detail::AppendBytes(header, source);
		for (uint32 i = 0u; i < 2u; ++i)
		{
			test::detail::AppendText(header, "|");
			if (bRead[i])
			{
				test::detail::AppendBytes(header, files[i]);
			}
			else
			{
				test::detail::AppendText(header, "-");
			}
		}
		return EBuildResult::Ok;
	}
};


const CReaderTestBuilder GReaderTestBuilder;


// "Test.Document" (this suite's own): Test.Upstream for a document. Its source - a file's, or an unsaved edit's tree as
// RunTransient writes it, which can hold no "upstream <guid>" line - names an upstream asset (SubId 0) on every line
// "Upstream: <32 hex digits>", whose "Header" value it reads through GetUpstream (NotReady: NeedInputs; Missing or Failed: a
// reported error). Header = "document:" + the source, then each upstream's hash in source order.
class CDocumentTestBuilder final : public test::CTestBuilderBase
{
public:
	CDocumentTestBuilder () noexcept
		: CTestBuilderBase(test::detail::MakeTestBuilderInfo("Test.Document", "e4f5a6b7c8d94e0fa1b2c3d4e5f6a7b8"))
	{}

	virtual EBuildResult Build (
		IBuildContext& Context,
		const SResolvedSettings& /*Settings*/,
		SBuildOutputs& Out) const override
	{
		CountBuild();
		const std::span<const uint8> source = Context.ReadSource();
		std::vector<hash::SContentHash> hashes;
		FStringView rest(reinterpret_cast<const char*>(source.data()), static_cast<uint32>(source.size()));
		while (!rest.IsEmpty())
		{
			FStringView line = rest.ConsumeToken('\n');
			const std::optional<SGuid> guid = line.RemoveFromStart("Upstream: ") ? SGuid::Parse(line) : std::nullopt;
			if (!guid)
			{
				continue;
			}
			SBlobView blob;
			switch (Context.GetUpstream(SAssetId { *guid, 0u }, "Header", blob))
			{
				case EInputResult::Ok: hashes.push_back(blob.Hash); break;
				case EInputResult::NotReady: return EBuildResult::NeedInputs;
				case EInputResult::Missing:
				case EInputResult::Failed:
				{
					SDiagnostic diagnostic;
					diagnostic.Severity = ESeverity::Error;
					diagnostic.Message =
						FString::Format("Test.Document: the upstream {} has no Header value", guid->ToString());
					Context.Report(diagnostic);
					return EBuildResult::Failed;
				}
			}
		}
		std::vector<uint8>& header = Out.Add("Header");
		test::detail::AppendText(header, "document:");
		test::detail::AppendBytes(header, source);
		for (const hash::SContentHash& upstream : hashes)
		{
			header.insert(header.end(), std::begin(upstream.Bytes), std::end(upstream.Bytes));
		}
		return EBuildResult::Ok;
	}
};


const CDocumentTestBuilder GDocumentTestBuilder;

// "Test.Flaky" (this suite's own): Header = "flaky:" + the source, unless GFlakyFails is set, when its build fails (a
// builder's failure, recorded with no input: a later plan finds it again unless it carries a Retry).
std::atomic<bool> GFlakyFails { false };


class CFlakyTestBuilder final : public test::CTestBuilderBase
{
public:
	CFlakyTestBuilder () noexcept
		: CTestBuilderBase(test::detail::MakeTestBuilderInfo("Test.Flaky", "f5a6b7c8d9e04f1ab2c3d4e5f6a7b8c9"))
	{}

	virtual EBuildResult Build (
		IBuildContext& Context,
		const SResolvedSettings& /*Settings*/,
		SBuildOutputs& Out) const override
	{
		CountBuild();
		if (GFlakyFails.load(std::memory_order_acquire))
		{
			SDiagnostic diagnostic;
			diagnostic.Severity = ESeverity::Error;
			diagnostic.Message = "Test.Flaky: asked to fail (GFlakyFails)";
			Context.Report(diagnostic);
			return EBuildResult::Failed;
		}
		std::vector<uint8>& header = Out.Add("Header");
		test::detail::AppendText(header, "flaky:");
		test::detail::AppendBytes(header, Context.ReadSource());
		return EBuildResult::Ok;
	}
};


const CFlakyTestBuilder GFlakyTestBuilder;


// Defined below, with the other holds.
void HoldUntilReleased (const SBuildStepId& Step);


// "Test.Report" (this suite's own) does what the lines of its source say: "<severity>[ <code> <field>]: <message>" reports a
// diagnostic, "read <mount path>" reads a file (a recorded File input), "upstream <guid>" reads that asset's Header, "hold"
// waits for GReleaseHeld, "fail" makes the build fail, and "# ..." is a comment. Header = "report:" + the source without its
// comments + what it read, an upstream as its hash.
class ReportTestBuilder_T final : public test::CTestBuilderBase
{
public:
	ReportTestBuilder_T () noexcept
		: CTestBuilderBase(test::detail::MakeTestBuilderInfo("Test.Report", "a6b7c8d9e0f14a2bb3c4d5e6f7a8b9c0"))
	{}

	virtual EBuildResult Build (
		IBuildContext& Context,
		const SResolvedSettings& /*Settings*/,
		SBuildOutputs& Out) const override
	{
		CountBuild();
		const std::span<const uint8> source = Context.ReadSource();
		FStringView rest(reinterpret_cast<const char*>(source.data()), static_cast<uint32>(source.size()));
		std::vector<uint8> kept;
		std::vector<uint8> sides;
		bool bFail = false;
		while (!rest.IsEmpty())
		{
			FStringView line = rest.ConsumeToken('\n');
			if (line.StartsWith('#'))
			{
				continue;
			}
			test::detail::AppendText(kept, line);
			kept.push_back('\n');
			std::vector<uint8> bytes;
			if (line == "fail")
			{
				bFail = true;
			}
			else if (line == "hold")
			{
				HoldUntilReleased(SBuildStepId {});
			}
			else if (line.RemoveFromStart("upstream "))
			{
				SBlobView blob;
				const SGuid guid = SGuid::Parse(line).value_or(SGuid {});
				const EInputResult read = Context.GetUpstream(SAssetId { guid, 0u }, "Header", blob);
				if (read == EInputResult::NotReady)
				{
					return EBuildResult::NeedInputs;
				}
				bFail = bFail || read != EInputResult::Ok;
				sides.insert(sides.end(), std::begin(blob.Hash.Bytes), std::end(blob.Hash.Bytes));
			}
			else if (line.RemoveFromStart("read "))
			{
				(void)Context.ReadInputFile(line, bytes);
				sides.insert(sides.end(), bytes.begin(), bytes.end());
			}
			else
			{
				FStringView where = line.ConsumeToken(':');
				const FStringView severity = where.ConsumeToken(' ');
				SDiagnostic diagnostic;
				diagnostic.Severity = severity == "warning" ? ESeverity::Warning
					: severity == "info" ? ESeverity::Info
					: ESeverity::Error;
				diagnostic.Code = EncodeDiagnosticCode(where.ConsumeToken(' ')).value_or(0u);
				diagnostic.FieldPath = where;
				diagnostic.Message = line.TrimStart();
				Context.Report(diagnostic);
			}
		}
		std::vector<uint8>& header = Out.Add("Header");
		test::detail::AppendText(header, "report:");
		test::detail::AppendBytes(header, kept);
		test::detail::AppendBytes(header, sides);
		return bFail ? EBuildResult::Failed : EBuildResult::Ok;
	}
};


ReportTestBuilder_T gReportTestBuilder;

const CTestImporter GCountingImporter(
	"Test.CountingImporter",
	CountingExtensions,
	"Test.Counting",
	"1d7e5f0a3b2c4d6e8f9a0b1c2d3e4f50");
const CTestImporter GRhiImporter("Test.RhiImporter", RhiExtensions, "Test.Rhi", "2e8f6a1b4c3d4e7f9a0b1c2d3e4f5061");
const CTestImporter GUpstreamImporter(
	"Test.UpstreamImporter",
	UpstreamExtensions,
	"Test.Upstream",
	"3f9a7b2c5d4e4f80ab1c2d3e4f506172");
const CTestImporter GNondeterministicImporter(
	"Test.NondeterministicImporter",
	NondeterministicExtensions,
	"Test.Nondeterministic",
	"4a0b8c3d6e5f4091bc2d3e4f50617283");
const CTestImporter GReaderImporter(
	"Test.ReaderImporter",
	ReaderExtensions,
	"Test.Reader",
	"6b1d9e4f2a3c4b5d8e7f0a1b2c3d4e5f");
const CTestImporter GDocumentImporter(
	"Test.DocumentImporter",
	DocumentExtensions,
	"Test.Document",
	"7c2e0f5a3b4d4c6e9f8a1b2c3d4e5f60");
const CTestImporter GFlakyImporter(
	"Test.FlakyImporter",
	FlakyExtensions,
	"Test.Flaky",
	"8d3f1a6b4c5e4d7f0a9b2c3d4e5f6071");
const CTestImporter kReportImporter(
	"Test.ReportImporter",
	kReportExtensions,
	"Test.Report",
	"9e4a2b7c5d6f4e8a1b0c3d4e5f607182");

const CTestImporter* const TestImporters[] = {
	&GCountingImporter, &GRhiImporter, &GUpstreamImporter, &GNondeterministicImporter, &GReaderImporter,
	&GDocumentImporter, &GFlakyImporter, &kReportImporter
};
const test::CTestBuilderBase* const TestBuilderList[] = {
	&test::GCountingTestBuilder, &test::GRhiTestBuilder, &test::GUpstreamTestBuilder,
	&test::GNondeterministicTestBuilder, &GReaderTestBuilder, &GDocumentTestBuilder, &GFlakyTestBuilder,
	&gReportTestBuilder
};

// The register context the tests' importers and builders arrive with: no module image, a CodeStamp of their own.
reflect::SRegisterContext MakeTestRegisterContext ()
{
	reflect::SRegisterContext context;
	context.ModuleName = "Core-Test";
	for (uint8& byte : context.CodeStamp.Bytes)
	{
		byte = 0x5Au;
	}
	return context;
}

// Registers the test importers and builders (a child process calls it too, before GoogleTest exists: no assertion here).
bool RegisterTestPipeline ()
{
	static const reflect::SRegisterContext context = MakeTestRegisterContext();
	bool bRegistered = true;
	for (const CTestImporter* importer : TestImporters)
	{
		bRegistered = RegisterGameImporter(*importer, context) && bRegistered;
	}
	for (const test::CTestBuilderBase* builder : TestBuilderList)
	{
		bRegistered = CBuilderRegistry::Get().RegisterModule(*builder, context) && bRegistered;
		const_cast<test::CTestBuilderBase*>(builder)->ResetBuildCount();
	}
	return bRegistered;
}

void UnregisterTestPipeline ()
{
	for (const CTestImporter* importer : TestImporters)
	{
		(void)UnregisterGameImporter(*importer);
	}
	for (const test::CTestBuilderBase* builder : TestBuilderList)
	{
		(void)CBuilderRegistry::Get().Unregister(*builder);
	}
}

// Deterministic bytes that zstd cannot shrink by 5%, so the DDC stores them as they are.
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

std::vector<uint8> ToBytes (FStringView Text)
{
	return std::vector<uint8>(
		reinterpret_cast<const uint8*>(Text.GetData()), reinterpret_cast<const uint8*>(Text.GetData()) + Text.Len());
}

std::vector<uint8> ReadBytes (const std::filesystem::path& Path)
{
	std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(Path);
	return bytes ? std::move(*bytes) : std::vector<uint8>();
}

void WriteBytes (const std::filesystem::path& Path, std::span<const uint8> Bytes)
{
	ASSERT_TRUE(platform::WriteFileBytes(Path, Bytes)) << FString::FromPath(Path).CStr();
}

// A chunk's bytes as a loader would read them: through the chunk source's location, from its file or its block, a zstd
// value decompressed (most test data never compresses; a cooked data asset's header does).
std::optional<std::vector<uint8>> ReadChunk (const CDdcChunkSource& Chunks, SAssetId64 Id, uint16 Index)
{
	SIoChunkLocation location;
	if (!Chunks.Resolve(SIoChunkId::Make(Id, Index, EIoChunkKind::Header), location))
	{
		return std::nullopt;
	}
	if (location.IsMemory())
	{
		const std::span<const uint8> bytes = location.Memory.GetBytes();
		return std::vector<uint8>(bytes.begin(), bytes.end());
	}
	FString path;
	if (!Chunks.OpenFile(location.FileIndex, path))
	{
		return std::nullopt;
	}
	const std::vector<uint8> file = ReadBytes(path.ToPath());
	if (location.Offset + location.StoredSize > file.size())
	{
		return std::nullopt;
	}
	std::vector<uint8> stored(
		file.begin() + static_cast<ptrdiff_t>(location.Offset),
		file.begin() + static_cast<ptrdiff_t>(location.Offset + location.StoredSize));
	if (location.Codec == EChunkCodec::Zstd)
	{
		return compression::DecompressZstd(stored, location.RawSize);
	}
	return location.Codec == EChunkCodec::None ? std::optional<std::vector<uint8>>(std::move(stored)) : std::nullopt;
}

// A chunk's location as the chunk source resolves it: its raw size and the BLAKE3 of its raw bytes, which a zstd-stored
// chunk (Raw's header compresses) is checked by without a decoder.
std::optional<std::pair<uint32, hash::SContentHash>> ResolveRaw (
	const CDdcChunkSource& Chunks,
	SAssetId64 Id,
	uint16 Index)
{
	SIoChunkLocation location;
	if (!Chunks.Resolve(SIoChunkId::Make(Id, Index, EIoChunkKind::Header), location) || location.IsMemory())
	{
		return std::nullopt;
	}
	return std::make_pair(location.RawSize, location.RawHash);
}

std::vector<SBuildStateEntry> ReadEntries (const std::filesystem::path& Root)
{
	std::vector<SBuildStateEntry> entries;
	(void)CBuildStateLog::ReadEntries(
		GetBuildStatePath(Root), [&entries] (const SBuildStateEntry& Entry) { entries.push_back(Entry); });
	return entries;
}

bool Contains (std::span<const uint8> Bytes, FStringView Text)
{
	const FStringView view(reinterpret_cast<const char*>(Bytes.data()), static_cast<uint32>(Bytes.size()));
	return view.Contains(Text);
}


// ---------------- The fixture ----------------


class BuildServiceTest : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
#if !FRT_WITH_DEV_TOOLS
		GTEST_SKIP() << "the build service is a dev tool: Release hosts read cooked chunks and register no builder";
#else
		const ::testing::TestInfo* test = ::testing::UnitTest::GetInstance()->current_test_info();
		Tree = std::make_unique<test::rules::CRulesTree>(FString::Format("Збірка 构建 {}", test->name()).View());
		Tree->WriteEngineRules("FormatVersion: 1\n");
		Tree->WriteProjectRules("FormatVersion: 1\nScan:\n  Raw: [ \"/Project/Bin/*.bin\" ]\n");
		DdcDir = Tree->Tree.Root / FStringView("Кеш DDC 缓存").ToPath();
		FString error;
		ASSERT_TRUE(Ddc.Open(DdcDir, &error)) << error.CStr();
		Pool = std::make_unique<jobs::CWorkerPool>(jobs::SWorkerPoolDesc { .ThreadCount = 4u });
		ASSERT_TRUE(RegisterTestPipeline());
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
		UnregisterTestPipeline();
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
		WriteBytes(ContentPath(Relative), Bytes);
	}

	void WriteContent (FStringView Relative, FStringView Text) const { WriteContent(Relative, ToBytes(Text)); }

	void WriteMeta (FStringView Relative, FStringView Guid) const
	{
		WriteContent(
			FString::Format("{}.meta", Relative).View(), FString::Format("FormatVersion: 1\nGuid: {}\n", Guid).View());
	}

	CAssetRegistry& StartRegistry ()
	{
		SAssetRegistryDesc desc;
		desc.Mounts = std::make_shared<const CMountTable>(Tree->Resolve());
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

	void Rescan (FStringView MountPath)
	{
		const std::vector<FString> paths { FString(MountPath) };
		ASSERT_TRUE(Registry->ScanPathsSynchronous(paths, 60.0));
	}


	struct SServiceOptions
	{
		bool bWriter = true;
		bool bState = true;   // false: no StateRoot, every entry in memory
		ETarget Target = ETarget::Win64_D3D12;
		float VerifyPercent = 0.0f;
		std::optional<jobs::ECommitOrder> CommitOrder;   // the scheduler's commit order (none: the pool's)
	};


	CBuildService& MakeService (const SServiceOptions& Options)
	{
		Chunks.push_back(std::make_unique<CDdcChunkSource>(Ddc.GetRoot()));
		SBuildServiceDesc desc;
		desc.Ddc = &Ddc;
		desc.Registry = Registry.get();
		desc.Pool = Pool.get();
		desc.ChunkSource = Chunks.back().get();
		desc.Heap = &Heap;
		desc.StateRoot = Options.bState ? ProjectDir() : std::filesystem::path();
		desc.bWriter = Options.bWriter;
		desc.Target = Options.Target;
		desc.VerifyPercent = Options.VerifyPercent;
		desc.CommitOrder = Options.CommitOrder;
		FString error;
		std::unique_ptr<CBuildService> service = CreateBuildService(desc, &error);
		EXPECT_NE(service, nullptr) << error.CStr();
		Services.push_back(std::move(service));
		return *Services.back();
	}

	CBuildService& MakeService () { return MakeService(SServiceOptions {}); }
	[[nodiscard]] CDdcChunkSource& LastChunks () const { return *Chunks.back(); }

	[[nodiscard]] SAssetId64 IdOf (FStringView MountPath) const
	{
		const CRegistryView& view = Registry->Live();
		SAssetData data;
		const std::optional<SRecordId> record = view.FindByPath(MountPath);
		EXPECT_TRUE(record.has_value()) << FString(MountPath).CStr() << " has no record";
		return record && view.GetRecord(*record, data) ? data.Id64 : SAssetId64 {};
	}

	[[nodiscard]] SGuid GuidOf (FStringView MountPath) const
	{
		const CRegistryView& view = Registry->Live();
		SAssetData data;
		const std::optional<SRecordId> record = view.FindByPath(MountPath);
		return record && view.GetRecord(*record, data) ? data.Id.Guid : SGuid {};
	}

	static FString Failure (CBuildService& Service, SAssetId64 Id)
	{
		FString why;
		(void)Service.GetFailure(Id, why);
		return why;
	}

	std::unique_ptr<test::rules::CRulesTree> Tree;
	std::filesystem::path DdcDir;
	CDerivedDataCache Ddc;
	CAssetHeap Heap;
	std::unique_ptr<jobs::CWorkerPool> Pool;
	std::unique_ptr<CAssetRegistry> Registry;
	std::vector<std::unique_ptr<CDdcChunkSource>> Chunks;
	std::vector<std::unique_ptr<CBuildService>> Services;
};


#if FRT_WITH_DEV_TOOLS
// Problems as text, a line for each: "<severity> <code> <subject> [<field>]: <message>".
FString DescribeProblems (std::span<const SDiagnostic> Problems)
{
	FString text;
	for (const SDiagnostic& problem : Problems)
	{
		text.AppendFormat(
			"{} {} {} [{}]: {}\n", FStringView(GetSeverityName(problem.Severity)), FormatDiagnosticCode(problem.Code),
			problem.Subject, problem.FieldPath, problem.Message);
	}
	return text;
}

FString DescribeProblems (const std::shared_ptr<const std::vector<SDiagnostic>>& Problems)
{
	return Problems ? DescribeProblems(std::span<const SDiagnostic>(*Problems)) : FString();
}
#endif


// ---------------- The crashing child ----------------

void ExitInsideTheBuilder (const SBuildStepId& /*Step*/)
{
	std::_Exit(7);   // as a crashing builder takes its process down: no destructor, no E line
}

// A builder that takes a while: the hook holds each build for HoldMilliseconds inside its ReadSource, counting who entered
// and who left.
std::atomic<uint32> GHeldEntered { 0u };
std::atomic<uint32> GHeldLeft { 0u };
constexpr uint32 HoldMilliseconds = 150u;

void HoldInsideTheBuilder (const SBuildStepId& /*Step*/)
{
	GHeldEntered.fetch_add(1u, std::memory_order_acq_rel);
	std::this_thread::sleep_for(std::chrono::milliseconds(HoldMilliseconds));
	GHeldLeft.fetch_add(1u, std::memory_order_acq_rel);
}

void ResetHeld ()
{
	GHeldEntered.store(0u, std::memory_order_release);
	GHeldLeft.store(0u, std::memory_order_release);
}

// Spins until a held build has entered its hook (10 s at most).
bool WaitUntilHeld ()
{
	return test::WaitUntil([] { return GHeldEntered.load(std::memory_order_acquire) > 0u; }, std::chrono::seconds(10));
}

// A builder the test lets go of: the hook holds each build until GReleaseHeld (10 s at most, so a failed test never hangs).
std::atomic<bool> GReleaseHeld { false };

void HoldUntilReleased (const SBuildStepId& /*Step*/)
{
	GHeldEntered.fetch_add(1u, std::memory_order_acq_rel);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while (!GReleaseHeld.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	GHeldLeft.fetch_add(1u, std::memory_order_acq_rel);
}

// HoldUntilReleased for the step of one asset only (its Step.Asset, a GUID's text, in GHeldAsset), from its GHoldFromRead-th
// ReadSource call on (counted in GChosenReads; 1: every call): every other step and call passes. GHeldAsset is written before
// the hook is installed (SetReadSourceHookForTest publishes it to the workers).
FString GHeldAsset;
std::atomic<uint32> GHoldFromRead { 1u };
std::atomic<uint32> GChosenReads { 0u };

void HoldOnlyTheChosenAsset (const SBuildStepId& Step)
{
	if (Step.Asset == GHeldAsset
		&& GChosenReads.fetch_add(1u, std::memory_order_acq_rel) + 1u >= GHoldFromRead.load(std::memory_order_acquire))
	{
		HoldUntilReleased(Step);
	}
}

// The chosen asset's runs one after another, each let go on its own: its n-th ReadSource call (counted in GChosenReads) waits
// until GReadsLetGo reaches n, or until GReleaseHeld (10 s at most); every other step passes.
std::atomic<uint32> GReadsLetGo { 0u };

void HoldEachReadOfTheChosenAsset (const SBuildStepId& Step)
{
	if (Step.Asset != GHeldAsset)
	{
		return;
	}
	const uint32 read = GChosenReads.fetch_add(1u, std::memory_order_acq_rel) + 1u;
	GHeldEntered.fetch_add(1u, std::memory_order_acq_rel);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while (GReadsLetGo.load(std::memory_order_acquire) < read && !GReleaseHeld.load(std::memory_order_acquire)
		&& std::chrono::steady_clock::now() < deadline)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	GHeldLeft.fetch_add(1u, std::memory_order_acq_rel);
}

// HoldOnlyTheChosenAsset, and beside it a second asset (GSecondAsset) let go on its own: its step from its GSecondFromRead-th
// ReadSource call on (counted in GSecondReads) waits until GReleaseSecond (10 s at most), counted in GSecondEntered.
FString GSecondAsset;
std::atomic<uint32> GSecondFromRead { 1u };
std::atomic<uint32> GSecondReads { 0u };
std::atomic<uint32> GSecondEntered { 0u };
std::atomic<bool> GReleaseSecond { true };

void HoldTheChosenAssetAndASecond (const SBuildStepId& Step)
{
	HoldOnlyTheChosenAsset(Step);
	if (Step.Asset != GSecondAsset
		|| GSecondReads.fetch_add(1u, std::memory_order_acq_rel) + 1u < GSecondFromRead.load(std::memory_order_acquire))
	{
		return;
	}
	GSecondEntered.fetch_add(1u, std::memory_order_acq_rel);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while (!GReleaseSecond.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
}


// A case's hold of the second asset (written before the hook is installed), released however the case ends.
struct SHoldASecondAsset
{
	SHoldASecondAsset (const SGuid& Asset, uint32 FromRead)
	{
		GSecondAsset = Asset.ToString();
		GSecondReads.store(0u, std::memory_order_release);
		GSecondEntered.store(0u, std::memory_order_release);
		GSecondFromRead.store(FromRead, std::memory_order_release);
		GReleaseSecond.store(false, std::memory_order_release);
	}

	~SHoldASecondAsset () { GReleaseSecond.store(true, std::memory_order_release); }

	SHoldASecondAsset (const SHoldASecondAsset&) = delete;
	SHoldASecondAsset& operator= (const SHoldASecondAsset&) = delete;
};


// Holds the chosen asset's step again (from its FromRead-th ReadSource call after this) until released.
void HoldTheChosenAssetAgain (uint32 FromRead = 1u)
{
	ResetHeld();
	GChosenReads.store(0u, std::memory_order_release);
	GHoldFromRead.store(FromRead, std::memory_order_release);
	GReadsLetGo.store(0u, std::memory_order_release);
	GReleaseHeld.store(false, std::memory_order_release);
}


// A case's hold of one asset's step: counters reset, nothing released until the case lets go, and released however it ends.
struct SHoldTheChosenAsset
{
	explicit SHoldTheChosenAsset (const SGuid& Asset, uint32 FromRead = 1u)
	{
		GHeldAsset = Asset.ToString();
		HoldTheChosenAssetAgain(FromRead);
	}

	~SHoldTheChosenAsset () { GReleaseHeld.store(true, std::memory_order_release); }

	SHoldTheChosenAsset (const SHoldTheChosenAsset&) = delete;
	SHoldTheChosenAsset& operator= (const SHoldTheChosenAsset&) = delete;
};


// "Core-Test --frt-test-child=build-service-crash <engine> <engine content> <engine config> <project> <ddc> <mount path>":
// builds the asset at <mount path> through an owner's build service whose test builder dies inside its Build.
int RunBuildServiceCrash (std::span<const FString> Arguments)
{
	if (Arguments.size() < 6u || !RegisterTestPipeline())
	{
		return 2;
	}
	SMountRoots roots;
	roots.EngineDir = Arguments[0].ToPath();
	roots.EngineContentDir = Arguments[1].ToPath();
	roots.EngineConfigDir = Arguments[2].ToPath();
	roots.ProjectDir = Arguments[3].ToPath();
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	SAssetRegistryDesc registryDesc;
	registryDesc.Mounts = std::make_shared<const CMountTable>(CMountTable::Resolve(roots, nullptr));
	registryDesc.Pool = &pool;
	CAssetRegistry* registry = new CAssetRegistry(std::move(registryDesc));   // never deleted: the process dies holding it
	registry->Start();
	if (!registry->WaitForInitialScan(60.0))
	{
		return 3;
	}
	CDerivedDataCache* ddc = new CDerivedDataCache();
	if (!ddc->Open(Arguments[4].ToPath()))
	{
		return 4;
	}
	SBuildServiceDesc desc;
	desc.Ddc = ddc;
	desc.Registry = registry;
	desc.Pool = &pool;
	desc.StateRoot = roots.ProjectDir;
	desc.bWriter = true;
	std::unique_ptr<CBuildService> service = CreateBuildService(desc);
	if (!service)
	{
		return 5;
	}
	service->SetReadSourceHookForTest(&ExitInsideTheBuilder);
	SAssetData data;
	const std::optional<SRecordId> record = registry->Live().FindByPath(Arguments[5]);
	if (!record || !registry->Live().GetRecord(*record, data))
	{
		return 6;
	}
	(void)service->EnsureNow(data.Id64);
	return 8;   // the builder returned: the hook never ran
}

const bool bBuildServiceCrashRegistered = test::RegisterChildMode("build-service-crash", &RunBuildServiceCrash);
}


// ---------------- Building and publishing ----------------

TEST_F(BuildServiceTest, AColdEnsureBuildsAndPublishesEveryValue)
{
	const std::vector<uint8> font = NoiseBytes(3000u, 11u);
	WriteContent("Bin/Font.bin", font);
	WriteContent("Data/A.counting", "alpha");
	StartRegistry();
	CBuildService& service = MakeService();
	const SAssetId64 fontId = IdOf("/Project/Bin/Font.bin");
	const SAssetId64 countingId = IdOf("/Project/Data/A.counting");

	EXPECT_EQ(service.Ensure(fontId, EBuildPriority::Visible), EEnsureResult::Building)
		<< "nothing is current yet: a step builds it";
	EXPECT_EQ(service.EnsureNow(fontId), EEnsureResult::Ready) << Failure(service, fontId).CStr();
	EXPECT_EQ(service.EnsureNow(countingId), EEnsureResult::Ready) << Failure(service, countingId).CStr();
	const SBuildServiceCounters counters = service.GetCounters();
	EXPECT_EQ(counters.Builds, 2u);
	EXPECT_EQ(counters.Steps, 2u);
	EXPECT_EQ(counters.DdcHits, 0u);
	EXPECT_EQ(counters.StateAppends, 2u);
	EXPECT_EQ(counters.JournalAppends, 4u) << "B and E around each build";

	// Raw's two values, as a loader reads them through the chunk source.
	SBuildOutputs raw;
	WriteRawOutputs(font, raw);
	EXPECT_EQ(LastChunks().GetChunkCount(fontId), 2u);
	const auto header = ResolveRaw(LastChunks(), fontId, 0u);
	ASSERT_TRUE(header.has_value());
	EXPECT_EQ(header->first, raw.Values[0].Bytes.size());
	EXPECT_EQ(header->second, hash::HashContent(raw.Values[0].Bytes));
	EXPECT_EQ(ReadChunk(LastChunks(), fontId, 1u), std::optional<std::vector<uint8>>(font)) << "noise: stored as it is";
	EXPECT_EQ(ReadChunk(LastChunks(), countingId, 0u), std::optional<std::vector<uint8>>(ToBytes("counting:alpha")));
	EXPECT_EQ(test::GCountingTestBuilder.GetBuildCount(), 1u);

	// BuildState holds both steps with the published locations and the source's stamp.
	const std::vector<SBuildStateEntry> entries = ReadEntries(ProjectDir());
	ASSERT_EQ(entries.size(), 2u);
	for (const SBuildStateEntry& entry : entries)
	{
		EXPECT_EQ(entry.Status, EBuildStatus::Ok);
		EXPECT_TRUE(entry.Source.Hash.IsValid());
		EXPECT_TRUE(entry.Source.Identity.IsValid()) << "hashed at the registry's stat";
		const SAssetId64 id = entry.Step.Builder == "Raw" ? fontId : countingId;
		EXPECT_EQ(service.GetLocations(id), std::optional<std::vector<SDdcValueLocation>>(entry.Locations));
		EXPECT_EQ(service.FindStep(id), std::optional<SBuildStepId>(entry.Step));
		EXPECT_TRUE(entry.Step.Target.IsEmpty()) << "facet None: no target in the step";
	}
	// A second ensure answers at once.
	EXPECT_EQ(service.Ensure(countingId, EBuildPriority::Visible), EEnsureResult::Ready);
	EXPECT_EQ(service.GetCounters().Steps, 2u);
}

TEST_F(BuildServiceTest, ANewServiceOverTheSameBuildStateBuildsNothingReadsNoRecordAndPublishesEveryLocation)
{
	WriteContent("Bin/Font.bin", NoiseBytes(2000u, 21u));
	WriteContent("Data/A.counting", "alpha");
	WriteContent("Data/B.counting", "beta");
	StartRegistry();
	const SAssetId64 ids[] = {
		IdOf("/Project/Bin/Font.bin"), IdOf("/Project/Data/A.counting"), IdOf("/Project/Data/B.counting")
	};
	std::vector<std::vector<SDdcValueLocation>> built;
	{
		CBuildService& first = MakeService();
		for (const SAssetId64 id : ids)
		{
			ASSERT_EQ(first.EnsureNow(id), EEnsureResult::Ready) << Failure(first, id).CStr();
			built.push_back(first.GetLocations(id).value_or(std::vector<SDdcValueLocation>()));
		}
		Services.clear();
	}
	Ddc.ResetCounters();
	test::GCountingTestBuilder.ResetBuildCount();

	CBuildService& second = MakeService();
	for (size_t i = 0u; i < std::size(ids); ++i)
	{
		// Ready from Ensure itself, on the main thread: no step, no I/O.
		EXPECT_EQ(second.Ensure(ids[i], EBuildPriority::Visible), EEnsureResult::Ready) << i;
		EXPECT_EQ(second.GetLocations(ids[i]), std::optional<std::vector<SDdcValueLocation>>(built[i])) << i;
		EXPECT_EQ(LastChunks().GetChunkCount(ids[i]), built[i].size()) << i;
		for (uint16 chunk = 0u; chunk < built[i].size(); ++chunk)
		{
			SIoChunkLocation location;
			EXPECT_TRUE(LastChunks().Resolve(SIoChunkId::Make(ids[i], chunk, EIoChunkKind::Header), location))
				<< i << "/" << chunk;
		}
	}
	const SBuildServiceCounters counters = second.GetCounters();
	EXPECT_EQ(counters.StateHits, 3u);
	EXPECT_EQ(counters.Steps, 0u);
	EXPECT_EQ(counters.Builds, 0u);
	EXPECT_EQ(test::GCountingTestBuilder.GetBuildCount(), 0u);
	const SDdcCounters ddc = Ddc.GetCounters();
	EXPECT_EQ(ddc.ManifestHits + ddc.ManifestMisses, 0u) << "no manifest read";
	EXPECT_EQ(ddc.RecordHits + ddc.RecordMisses, 0u) << "no record read";
	EXPECT_TRUE(second.IsIdle());
}

TEST_F(BuildServiceTest, ANameFormTextReferenceResolvesThroughThePrimaryDirectoryAndStaysCurrentOnTheMainThread)
{
	FRT_TEST_MEMORY_POOL();
	const test::datatypes::STypes types;
	ASSERT_TRUE(types.Scope.IsRegistered());
	WriteContent("Data/Ammo.frt", "$type: frt.DataTable\n$rowType: H6Test.PodRow\nRows:\n  Heavy: { Damage: 40 }\n");
	WriteContent("Data/Rifle.frt", "$type: H6Test.Weapon\n$version: 3\nAmmo: DataTable:Ammo#Heavy\n");
	StartRegistry();
	const SAssetId64 rifle = IdOf("/Project/Data/Rifle.frt");
	{
		// DataTable:Ammo#Heavy is the §4.4 name form (Alias:Name#Row): the primary directory, then the row.
		CBuildService& first = MakeService();
		ASSERT_EQ(first.EnsureNow(rifle), EEnsureResult::Ready) << Failure(first, rifle).CStr();
		const std::optional<std::vector<uint8>> header = ReadChunk(LastChunks(), rifle, 0u);
		ASSERT_TRUE(header.has_value());
		SCookedDataView view;
		ASSERT_TRUE(ReadCookedDataChunk(*header, view));
		ASSERT_EQ(view.ImportCount, 1u);
		EXPECT_EQ(view.GetImport(0u), (SCookedImport { GuidOf("/Project/Data/Ammo.frt"), 0u }))
			<< "the row's table, as authored";
		Services.clear();
	}
	// The recorded Path input is the name form; a new service judges it current on the main thread.
	CBuildService& second = MakeService();
	EXPECT_EQ(second.Ensure(rifle, EBuildPriority::Visible), EEnsureResult::Ready);
	EXPECT_EQ(second.GetCounters().StateHits, 1u);
	EXPECT_EQ(second.GetCounters().Builds, 0u);
}

TEST_F(BuildServiceTest, ASourceEditRebuildsExactlyThatAsset)
{
	WriteContent("Data/A.counting", "alpha");
	WriteContent("Data/B.counting", "beta");
	WriteContent("Data/C.counting", "gamma");
	StartRegistry();
	CBuildService& service = MakeService();
	const SAssetId64 a = IdOf("/Project/Data/A.counting");
	const SAssetId64 b = IdOf("/Project/Data/B.counting");
	const SAssetId64 c = IdOf("/Project/Data/C.counting");
	for (const SAssetId64 id : { a, b, c })
	{
		ASSERT_EQ(service.EnsureNow(id), EEnsureResult::Ready);
	}
	const std::optional<std::vector<SDdcValueLocation>> before = service.GetLocations(b);

	WriteContent("Data/B.counting", "beta, edited");
	Rescan("/Project/Data/B.counting");
	service.ResetCounters();
	test::GCountingTestBuilder.ResetBuildCount();
	for (const SAssetId64 id : { a, b, c })
	{
		EXPECT_EQ(service.EnsureNow(id), EEnsureResult::Ready) << Failure(service, id).CStr();
	}
	const SBuildServiceCounters counters = service.GetCounters();
	EXPECT_EQ(counters.Builds, 1u);
	EXPECT_EQ(test::GCountingTestBuilder.GetBuildCount(), 1u);
	EXPECT_EQ(counters.StateHits, 2u) << "A and C still current, judged on the main thread";
	EXPECT_NE(service.GetLocations(b), before);
	EXPECT_EQ(ReadChunk(LastChunks(), b, 0u), std::optional<std::vector<uint8>>(ToBytes("counting:beta, edited")));
	std::set<SAssetId64> changed;
	service.DrainChanged([&changed] (SAssetId64 Id) { changed.insert(Id); });
	EXPECT_TRUE(changed.empty())
		<< "a source edit reaches the manager through the catalog, not DrainChanged (BuildProvider.h)";
}

// §7.9 "Cancellation": a file saved again while its build runs is a newer request, and the newer one wins. The step that
// read the earlier bytes commits after the registry committed the later ones; its output serves until then, but the next
// Ensure plans again (the commit decided as of the revision its plan was made at) and builds the bytes the registry holds,
// instead of answering Ready over the earlier bytes until some later commit happens to move the registry again. Without a
// commit in between, an Ensure after the build answers at once (no plan, no state hit).
TEST_F(BuildServiceTest, ASourceSavedAgainWhileItsBuildRunsIsBuiltAgainAtTheNextEnsureNotServedFromTheEarlierBytes)
{
	WriteContent("Data/A.counting", "first");
	WriteContent("Data/B.counting", "untouched");
	StartRegistry();
	const SAssetId64 a = IdOf("/Project/Data/A.counting");
	const SAssetId64 b = IdOf("/Project/Data/B.counting");
	ResetHeld();
	GReleaseHeld.store(false, std::memory_order_release);
	struct SReleaseOnExit
	{
		~SReleaseOnExit () { GReleaseHeld.store(true, std::memory_order_release); }
	} releaseOnExit;
	CBuildService& service = MakeService();
	ASSERT_EQ(service.EnsureNow(b), EEnsureResult::Ready);
	service.SetReadSourceHookForTest(&HoldUntilReleased);
	ASSERT_EQ(service.Ensure(a, EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_TRUE(WaitUntilHeld()) << "the step read the first bytes and waits inside its builder";

	// Saved again and committed while the step runs; then the step ends and commits what it built from the first bytes.
	WriteContent("Data/A.counting", "second, saved mid-build");
	Rescan("/Project/Data/A.counting");
	GReleaseHeld.store(true, std::memory_order_release);
	ASSERT_TRUE(service.PumpUntil([&service] { return service.IsIdle(); }, 10.0));
	service.SetReadSourceHookForTest(nullptr);
	ASSERT_EQ(ReadChunk(LastChunks(), a, 0u), std::optional<std::vector<uint8>>(ToBytes("counting:first")))
		<< "the premise: "
			"the step published what it read";

	service.ResetCounters();
	test::GCountingTestBuilder.ResetBuildCount();
	EXPECT_EQ(service.Ensure(a, EBuildPriority::Visible), EEnsureResult::Building)
		<< "planned again: the registry moved while "
			"its step ran";
	EXPECT_EQ(service.EnsureNow(a), EEnsureResult::Ready) << Failure(service, a).CStr();
	EXPECT_EQ(
		ReadChunk(LastChunks(), a, 0u), std::optional<std::vector<uint8>>(ToBytes("counting:second, saved mid-build")));
	EXPECT_EQ(test::GCountingTestBuilder.GetBuildCount(), 1u);
	EXPECT_EQ(service.GetCounters().StateHits, 0u);

	// B's decision predates the save too: planned again, its entry is found current on the main thread, nothing built.
	EXPECT_EQ(service.Ensure(b, EBuildPriority::Visible), EEnsureResult::Ready);
	EXPECT_EQ(service.GetCounters().StateHits, 1u);
	// With no commit since, the next Ensure answers from the decision: no plan, no state hit, no build.
	EXPECT_EQ(service.Ensure(a, EBuildPriority::Visible), EEnsureResult::Ready);
	EXPECT_EQ(service.Ensure(b, EBuildPriority::Visible), EEnsureResult::Ready);
	EXPECT_EQ(service.GetCounters().StateHits, 1u);
	EXPECT_EQ(test::GCountingTestBuilder.GetBuildCount(), 1u);
}

// The same through a join (§7.9; the scheduler keys a step by its asset, not by what its plan read): D's step needs X, whose
// step is planned for it as an upstream and reads X's first bytes; X is saved; X's own Ensure finds X not current and joins
// that running step (one run of a key at once). Its commit is decided as of the plan that step ran, not the Ensure's, so the
// next Ensure plans again and builds the saved bytes, instead of answering Ready over the first.
TEST_F(BuildServiceTest, AnEnsureThatJoinsAStepPlannedBeforeASaveIsDecidedAsOfThatPlanAndBuildsTheSavedBytesNext)
{
	WriteContent("Data/X.counting", "first");
	WriteContent("Data/D.upstream", "placeholder");
	StartRegistry();
	const SGuid xGuid = GuidOf("/Project/Data/X.counting");
	WriteContent("Data/D.upstream", FString::Format("upstream {}\n", xGuid.ToString()).View());
	Rescan("/Project/Data/D.upstream");
	const SAssetId64 x = IdOf("/Project/Data/X.counting");
	const SAssetId64 d = IdOf("/Project/Data/D.upstream");
	const SHoldTheChosenAsset hold(xGuid);
	CBuildService& service = MakeService();
	service.SetReadSourceHookForTest(&HoldOnlyTheChosenAsset);
	ASSERT_EQ(service.Ensure(d, EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_TRUE(service.PumpUntil([] { return GHeldEntered.load(std::memory_order_acquire) > 0u; }, 10.0))
		<< "X's step, planned as D's "
			"upstream, read the first bytes and waits inside its builder";

	WriteContent("Data/X.counting", "second, saved mid-build");
	Rescan("/Project/Data/X.counting");
	EXPECT_EQ(service.Ensure(x, EBuildPriority::Visible), EEnsureResult::Building)
		<< "X's own request joins the running step";
	GReleaseHeld.store(true, std::memory_order_release);
	ASSERT_TRUE(service.PumpUntil([&service] { return service.IsIdle(); }, 10.0));
	service.SetReadSourceHookForTest(nullptr);
	ASSERT_EQ(ReadChunk(LastChunks(), x, 0u), std::optional<std::vector<uint8>>(ToBytes("counting:first")))
		<< "the premise: the "
			"joined step published what it read";
	ASSERT_EQ(test::GCountingTestBuilder.GetBuildCount(), 1u);

	EXPECT_EQ(service.Ensure(x, EBuildPriority::Visible), EEnsureResult::Building)
		<< "planned again: decided as of the joined plan";
	EXPECT_EQ(service.EnsureNow(x), EEnsureResult::Ready) << Failure(service, x).CStr();
	EXPECT_EQ(
		ReadChunk(LastChunks(), x, 0u), std::optional<std::vector<uint8>>(ToBytes("counting:second, saved mid-build")));
	EXPECT_EQ(test::GCountingTestBuilder.GetBuildCount(), 2u);
}

// The same through a finished step a dependent still holds: D needs X, then Y; Y's step waits inside its builder while D
// holds X's finished step. X is saved, and X's Ensure must not take that finished step, planned before the save, but build
// the saved bytes. D, decided as of the plans it rests on, then builds again over them.
TEST_F(BuildServiceTest, AnEnsureAfterASaveNeverTakesAFinishedStepADependentStillHolds)
{
	WriteContent("Data/X.counting", "first");
	WriteContent("Data/Y.counting", "why");
	WriteContent("Data/D.upstream", "placeholder");
	StartRegistry();
	const SGuid xGuid = GuidOf("/Project/Data/X.counting");
	const SGuid yGuid = GuidOf("/Project/Data/Y.counting");
	WriteContent(
		"Data/D.upstream", FString::Format("upstream {}\nupstream {}\n", xGuid.ToString(), yGuid.ToString()).View());
	Rescan("/Project/Data/D.upstream");
	const SAssetId64 x = IdOf("/Project/Data/X.counting");
	const SAssetId64 d = IdOf("/Project/Data/D.upstream");
	const SHoldTheChosenAsset hold(yGuid);
	CBuildService& service = MakeService();
	ASSERT_EQ(service.EnsureNow(x), EEnsureResult::Ready) << Failure(service, x).CStr();
	ASSERT_EQ(ReadChunk(LastChunks(), x, 0u), std::optional<std::vector<uint8>>(ToBytes("counting:first")));
	service.SetReadSourceHookForTest(&HoldOnlyTheChosenAsset);
	ASSERT_EQ(service.Ensure(d, EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_TRUE(service.PumpUntil([] { return GHeldEntered.load(std::memory_order_acquire) > 0u; }, 10.0))
		<< "Y's step waits inside "
			"its builder, D holding X's finished step";

	const FStringView saved = "second, saved while D holds X";
	WriteContent("Data/X.counting", saved);
	Rescan("/Project/Data/X.counting");
	EXPECT_EQ(service.EnsureNow(x), EEnsureResult::Ready) << Failure(service, x).CStr();
	const FString expected = FString::Format("counting:{}", saved);
	EXPECT_EQ(ReadChunk(LastChunks(), x, 0u), std::optional<std::vector<uint8>>(ToBytes(expected.View())))
		<< "not the finished step D "
			"holds";
	EXPECT_EQ(GHeldLeft.load(std::memory_order_acquire), 0u)
		<< "built while D still held the finished step, not once it let go";

	GReleaseHeld.store(true, std::memory_order_release);
	ASSERT_EQ(service.EnsureNow(d), EEnsureResult::Ready) << Failure(service, d).CStr();
	service.SetReadSourceHookForTest(nullptr);
	const std::optional<std::vector<uint8>> header = ReadChunk(LastChunks(), d, 0u);
	ASSERT_TRUE(header.has_value());
	const hash::SContentHash xHash = hash::HashContent(ToBytes(expected.View()));
	ASSERT_GE(header->size(), 2u * sizeof(xHash.Bytes));
	EXPECT_TRUE(std::equal(
		std::begin(xHash.Bytes), std::end(xHash.Bytes),
		header->end() - 2 * static_cast<ptrdiff_t>(sizeof(xHash.Bytes))))
		<< "D read the saved X";
}

// The failure flavour: X's step, planned as D's upstream while X names an asset no record has, fails; X is fixed and saved
// while it runs, and X's own Ensure joined it. That failure is decided as of the plan it ran, so the next Ensure plans again
// and builds the fixed X, instead of answering Failed until the registry moves.
TEST_F(BuildServiceTest, AFailureOfAJoinedStepPlannedBeforeItsSourceWasFixedIsPlannedAgainAndBuildsTheFix)
{
	constexpr FStringView missingGuid = "fedcba9876543210fedcba9876543210";
	WriteContent("Data/X.upstream", "placeholder");
	WriteContent("Data/D.upstream", "placeholder");
	StartRegistry();
	const SGuid xGuid = GuidOf("/Project/Data/X.upstream");
	WriteContent("Data/X.upstream", FString::Format("upstream {}\n", missingGuid).View());
	WriteContent("Data/D.upstream", FString::Format("upstream {}\n", xGuid.ToString()).View());
	Rescan("/Project/Data");
	const SAssetId64 x = IdOf("/Project/Data/X.upstream");
	const SAssetId64 d = IdOf("/Project/Data/D.upstream");
	const SHoldTheChosenAsset hold(xGuid);
	CBuildService& service = MakeService();
	service.SetReadSourceHookForTest(&HoldOnlyTheChosenAsset);
	ASSERT_EQ(service.Ensure(d, EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_TRUE(service.PumpUntil([] { return GHeldEntered.load(std::memory_order_acquire) > 0u; }, 10.0));

	WriteContent("Data/X.upstream", "fixed: no upstream any more\n");
	Rescan("/Project/Data/X.upstream");
	EXPECT_EQ(service.Ensure(x, EBuildPriority::Visible), EEnsureResult::Building)
		<< "X's own request joins the running step";
	GReleaseHeld.store(true, std::memory_order_release);
	ASSERT_TRUE(service.PumpUntil([&service] { return service.IsIdle(); }, 10.0));
	service.SetReadSourceHookForTest(nullptr);
	ASSERT_TRUE(Failure(service, x).Contains("has no Header value"))
		<< "the premise: the joined step failed: " << Failure(service, x).CStr();

	EXPECT_EQ(service.Ensure(x, EBuildPriority::Visible), EEnsureResult::Building)
		<< "planned again: decided as of the joined plan";
	EXPECT_EQ(service.EnsureNow(x), EEnsureResult::Ready) << Failure(service, x).CStr();
	EXPECT_EQ(
		ReadChunk(LastChunks(), x, 0u),
		std::optional<std::vector<uint8>>(ToBytes("upstream:fixed: no upstream any more\n")));
	EXPECT_EQ(service.EnsureNow(d), EEnsureResult::Ready) << Failure(service, d).CStr();
}

// A Retry is served only by a run planned with it: X's step, planned as D's upstream before the Retry, waits inside its
// builder; X is retried and its Ensure joins that step, which then fails. Its failure does not answer the Retry: the next
// Ensure plans with the Retry and builds X again (its recorded failure is not taken as current), once.
TEST_F(BuildServiceTest, ARetryWhoseEnsureJoinedAStepPlannedWithoutItBuildsTheStepAgainOnce)
{
	constexpr FStringView missingGuid = "0f1e2d3c4b5a69788796a5b4c3d2e1f0";
	WriteContent("Data/X.upstream", "placeholder");
	WriteContent("Data/D.upstream", "placeholder");
	StartRegistry();
	const SGuid xGuid = GuidOf("/Project/Data/X.upstream");
	WriteContent("Data/X.upstream", FString::Format("upstream {}\n", missingGuid).View());
	WriteContent("Data/D.upstream", FString::Format("upstream {}\n", xGuid.ToString()).View());
	Rescan("/Project/Data");
	const SAssetId64 x = IdOf("/Project/Data/X.upstream");
	const SAssetId64 d = IdOf("/Project/Data/D.upstream");
	const SHoldTheChosenAsset hold(xGuid);
	CBuildService& service = MakeService();
	service.SetReadSourceHookForTest(&HoldOnlyTheChosenAsset);
	ASSERT_EQ(service.Ensure(d, EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_TRUE(service.PumpUntil([] { return GHeldEntered.load(std::memory_order_acquire) > 0u; }, 10.0));
	ASSERT_EQ(test::GUpstreamTestBuilder.GetBuildCount(), 2u) << "D's first run (X not ready), then X's, waiting";

	service.Retry(x);
	EXPECT_EQ(service.Ensure(x, EBuildPriority::Visible), EEnsureResult::Building)
		<< "X's own request joins the running step";
	GReleaseHeld.store(true, std::memory_order_release);
	ASSERT_TRUE(service.PumpUntil([&service] { return service.IsIdle(); }, 10.0));
	service.SetReadSourceHookForTest(nullptr);
	ASSERT_EQ(test::GUpstreamTestBuilder.GetBuildCount(), 2u)
		<< "the premise: D failed on its input without running again";

	EXPECT_EQ(service.Ensure(x, EBuildPriority::Visible), EEnsureResult::Building)
		<< "the Retry is not served yet: planned with it";
	EXPECT_EQ(service.EnsureNow(x), EEnsureResult::Failed);
	EXPECT_TRUE(Failure(service, x).Contains("has no Header value")) << Failure(service, x).CStr();
	EXPECT_EQ(test::GUpstreamTestBuilder.GetBuildCount(), 3u) << "X built again for the Retry, once";
	EXPECT_EQ(service.Ensure(x, EBuildPriority::Visible), EEnsureResult::Failed)
		<< "served: its failure answers from now on";
	EXPECT_EQ(test::GUpstreamTestBuilder.GetBuildCount(), 3u);
}

// An armed Retry rides every run of the asset's step planned until its own request or fast path answers it, a run planned
// only for a step that needs the asset included: X's builder failure is recorded; X is retried (its cause gone); D, which
// needs X, is ensured before X is. X's run, planned for D, carries the Retry and builds X again instead of finding the
// recorded failure, so D is Ready. (Seen failing on the previous commit: X's run for D found the failure again, D Failed.)
TEST_F(BuildServiceTest, AnUpstreamRunOfARetriedAssetPlannedForADependentCarriesTheRetry)
{
	struct SFlakyOff
	{
		~SFlakyOff () { GFlakyFails.store(false, std::memory_order_release); }
	} flakyOff;
	WriteContent("Data/X.flaky", "flaky");
	WriteContent("Data/D.upstream", "placeholder");
	StartRegistry();
	const SGuid xGuid = GuidOf("/Project/Data/X.flaky");
	WriteContent("Data/D.upstream", FString::Format("upstream {}\n", xGuid.ToString()).View());
	Rescan("/Project/Data/D.upstream");
	const SAssetId64 x = IdOf("/Project/Data/X.flaky");
	const SAssetId64 d = IdOf("/Project/Data/D.upstream");
	CBuildService& service = MakeService();
	GFlakyFails.store(true, std::memory_order_release);
	ASSERT_EQ(service.EnsureNow(x), EEnsureResult::Failed);
	ASSERT_EQ(GFlakyTestBuilder.GetBuildCount(), 1u) << "the premise: X's failure recorded";
	GFlakyFails.store(false, std::memory_order_release);

	service.Retry(x);
	EXPECT_EQ(service.EnsureNow(d), EEnsureResult::Ready) << Failure(service, d).CStr();
	EXPECT_EQ(GFlakyTestBuilder.GetBuildCount(), 2u) << "X built once more, for D, with the Retry";
	EXPECT_EQ(service.EnsureNow(x), EEnsureResult::Ready) << Failure(service, x).CStr();
	EXPECT_EQ(ReadChunk(LastChunks(), x, 0u), std::optional<std::vector<uint8>>(ToBytes("flaky:flaky")));
	EXPECT_EQ(GFlakyTestBuilder.GetBuildCount(), 2u)
		<< "X's own Ensure answers its Retry from the entry its run for D recorded";
}

// A step with no main-thread fast path (-Ddc:Verify=100 selects every entry, so each plan goes to a worker) whose commits
// see the registry move during each step: a file it never read is saved while each of its steps runs. Its commit is decided
// as of the oldest plan it rests on, so each Ensure after such a save plans it again - on a worker - and the load stays
// Building while the saves keep coming (§7.9's known limit); the first step no save overlaps makes it Ready.
TEST_F(
	BuildServiceTest,
	AStepWithNoMainThreadPathIsPlannedAgainWhileFilesItNeverReadAreSavedDuringItsStepsAndBecomesReadyOnceTheyStop)
{
	WriteContent("Data/A.counting", "alpha");
	WriteContent("Data/Unrelated.counting", "unrelated");
	StartRegistry();
	const SAssetId64 a = IdOf("/Project/Data/A.counting");
	const SHoldTheChosenAsset hold(GuidOf("/Project/Data/A.counting"));
	CBuildService& service = MakeService(SServiceOptions { .VerifyPercent = 100.0f });
	service.SetReadSourceHookForTest(&HoldOnlyTheChosenAsset);

	uint32 steps = 0u;
	EEnsureResult result = service.Ensure(a, EBuildPriority::Visible);
	while (result == EEnsureResult::Building && steps < 3u)
	{
		++steps;
		ASSERT_TRUE(service.PumpUntil([] { return GHeldEntered.load(std::memory_order_acquire) > 0u; }, 10.0)) << steps;
		WriteContent("Data/Unrelated.counting", FString::Format("unrelated, saved during step {}", steps).View());
		Rescan("/Project/Data/Unrelated.counting");
		GReleaseHeld.store(true, std::memory_order_release);
		ASSERT_TRUE(service.PumpUntil([&service] { return service.IsIdle(); }, 10.0)) << steps;
		HoldTheChosenAssetAgain();
		result = service.Ensure(a, EBuildPriority::Visible);
	}
	EXPECT_EQ(result, EEnsureResult::Building) << "a registry commit overlapped each step: planned again on a worker";
	EXPECT_EQ(steps, 3u);

	// A step no save overlaps: Ready, after exactly one more step.
	const uint64 before = service.GetCounters().Steps;
	ASSERT_TRUE(service.PumpUntil([] { return GHeldEntered.load(std::memory_order_acquire) > 0u; }, 10.0));
	GReleaseHeld.store(true, std::memory_order_release);
	ASSERT_TRUE(service.PumpUntil([&service] { return service.IsIdle(); }, 10.0));
	EXPECT_EQ(service.Ensure(a, EBuildPriority::Visible), EEnsureResult::Ready);
	EXPECT_EQ(service.GetCounters().Steps, before + 1u);
	EXPECT_EQ(ReadChunk(LastChunks(), a, 0u), std::optional<std::vector<uint8>>(ToBytes("counting:alpha")));
}

// The same step's own source saved while it runs: its commit is decided as of its plan, and the next Ensure builds the saved
// bytes, never Ready over the first (decided as of the registry's revision now, it would be).
TEST_F(BuildServiceTest, AStepWithNoMainThreadPathWhoseSourceIsSavedWhileItRunsBuildsAgain)
{
	WriteContent("Data/A.counting", "first");
	StartRegistry();
	const SAssetId64 a = IdOf("/Project/Data/A.counting");
	const SHoldTheChosenAsset hold(GuidOf("/Project/Data/A.counting"));
	CBuildService& service = MakeService(SServiceOptions { .VerifyPercent = 100.0f });
	service.SetReadSourceHookForTest(&HoldOnlyTheChosenAsset);
	ASSERT_EQ(service.Ensure(a, EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_TRUE(service.PumpUntil([] { return GHeldEntered.load(std::memory_order_acquire) > 0u; }, 10.0));
	WriteContent("Data/A.counting", "second, saved mid-build");
	Rescan("/Project/Data/A.counting");
	GReleaseHeld.store(true, std::memory_order_release);
	ASSERT_TRUE(service.PumpUntil([&service] { return service.IsIdle(); }, 10.0));
	service.SetReadSourceHookForTest(nullptr);
	ASSERT_EQ(ReadChunk(LastChunks(), a, 0u), std::optional<std::vector<uint8>>(ToBytes("counting:first")))
		<< "the premise";

	EXPECT_EQ(service.Ensure(a, EBuildPriority::Visible), EEnsureResult::Building)
		<< "what it read changed: planned again";
	EXPECT_EQ(service.EnsureNow(a), EEnsureResult::Ready) << Failure(service, a).CStr();
	EXPECT_EQ(
		ReadChunk(LastChunks(), a, 0u), std::optional<std::vector<uint8>>(ToBytes("counting:second, saved mid-build")));
}

// And down an upstream chain: D (no fast path, -Ddc:Verify=100) reads X's Header through X's step; while D's step runs with
// that value in hand, a file neither read is saved: D is decided as of its plan, so it is planned again and, on a worker,
// Ready over the same X; then X's own source is saved while D's next step runs: what D consumed rests on it, so D is planned
// again and builds over the saved X.
TEST_F(BuildServiceTest, AStepWithNoMainThreadPathIsPlannedAgainWhenAFileItsUpstreamReadIsSavedWhileItRuns)
{
	WriteContent("Data/X.counting", "first");
	WriteContent("Data/D.upstream", "placeholder");
	WriteContent("Data/Unrelated.counting", "unrelated");
	StartRegistry();
	const SGuid xGuid = GuidOf("/Project/Data/X.counting");
	const SGuid dGuid = GuidOf("/Project/Data/D.upstream");
	WriteContent("Data/D.upstream", FString::Format("upstream {}\n", xGuid.ToString()).View());
	Rescan("/Project/Data/D.upstream");
	const SAssetId64 d = IdOf("/Project/Data/D.upstream");
	CBuildService& service = MakeService(SServiceOptions { .VerifyPercent = 100.0f });
	ASSERT_EQ(service.EnsureNow(d), EEnsureResult::Ready) << Failure(service, d).CStr();
	// D's next step: its first run finds X's value not handed yet and needs X's step; its second, holding X's value, waits.
	const SHoldTheChosenAsset hold(dGuid, 2u);
	service.SetReadSourceHookForTest(&HoldOnlyTheChosenAsset);
	const auto runD = [&] (FStringView SavedPath, FStringView SavedText)
	{
		WriteContent("Data/Unrelated.counting", "unrelated, moved before the step");   // the registry moves: D is planned again
		Rescan("/Project/Data/Unrelated.counting");
		ASSERT_EQ(service.Ensure(d, EBuildPriority::Visible), EEnsureResult::Building);
		ASSERT_TRUE(service.PumpUntil([] { return GHeldEntered.load(std::memory_order_acquire) > 0u; }, 10.0));
		WriteContent(SavedPath, SavedText);
		Rescan(FString::Format("/Project/{}", SavedPath).View());
		GReleaseHeld.store(true, std::memory_order_release);
		ASSERT_TRUE(service.PumpUntil([&service] { return service.IsIdle(); }, 10.0));
	};

	runD("Data/Unrelated.counting", "unrelated, saved during D's step");
	EXPECT_EQ(service.Ensure(d, EBuildPriority::Visible), EEnsureResult::Building)
		<< "a registry commit overlapped D's step: planned "
			"again on a worker";
	EXPECT_EQ(service.EnsureNow(d), EEnsureResult::Ready) << Failure(service, d).CStr();
	{
		const std::optional<std::vector<uint8>> header = ReadChunk(LastChunks(), d, 0u);
		ASSERT_TRUE(header.has_value());
		const hash::SContentHash firstHash = hash::HashContent(ToBytes("counting:first"));
		ASSERT_GE(header->size(), sizeof(firstHash.Bytes));
		EXPECT_TRUE(std::equal(
			std::begin(firstHash.Bytes), std::end(firstHash.Bytes),
			header->end() - static_cast<ptrdiff_t>(sizeof(firstHash.Bytes))))
			<< "over the same X";
	}

	HoldTheChosenAssetAgain(2u);
	runD("Data/X.counting", "second, saved during D's step");
	EXPECT_EQ(service.Ensure(d, EBuildPriority::Visible), EEnsureResult::Building)
		<< "X's source, which D's input rests on, changed";
	EXPECT_EQ(service.EnsureNow(d), EEnsureResult::Ready) << Failure(service, d).CStr();
	service.SetReadSourceHookForTest(nullptr);
	const std::optional<std::vector<uint8>> header = ReadChunk(LastChunks(), d, 0u);
	ASSERT_TRUE(header.has_value());
	const hash::SContentHash xHash = hash::HashContent(ToBytes("counting:second, saved during D's step"));
	ASSERT_GE(header->size(), sizeof(xHash.Bytes));
	EXPECT_TRUE(std::equal(
		std::begin(xHash.Bytes), std::end(xHash.Bytes), header->end() - static_cast<ptrdiff_t>(sizeof(xHash.Bytes))))
		<< "D read the saved X";
}

// An upstream whose rebuild fails while its dependent runs: D (no fast path, -Ddc:Verify=100) reads X's Header, built while
// X's upstream B was there; while D's step runs with that value in hand, B goes and X's own rebuild fails on it, its last
// good Header kept in service. D's commit is decided as of the oldest plan it rests on - its own and X's, both made before
// B went - so it is not current now: the next Ensure plans D again, and it fails on X's failure (its own last good output
// kept), instead of answering Ready over the Header of an X that no longer builds.
TEST_F(BuildServiceTest, AStepThatConsumedAnUpstreamWhoseRebuildFailedWhileItRanIsPlannedAgainAndFailsOnIt)
{
	WriteContent("Data/B.counting", "bee");
	WriteContent("Data/X.upstream", "placeholder");
	WriteContent("Data/D.upstream", "placeholder");
	WriteContent("Data/Unrelated.counting", "unrelated");
	StartRegistry();
	const SGuid bGuid = GuidOf("/Project/Data/B.counting");
	const SGuid xGuid = GuidOf("/Project/Data/X.upstream");
	const SGuid dGuid = GuidOf("/Project/Data/D.upstream");
	WriteContent("Data/X.upstream", FString::Format("upstream {}\n", bGuid.ToString()).View());
	WriteContent("Data/D.upstream", FString::Format("upstream {}\n", xGuid.ToString()).View());
	Rescan("/Project/Data");
	const SAssetId64 x = IdOf("/Project/Data/X.upstream");
	const SAssetId64 d = IdOf("/Project/Data/D.upstream");
	CBuildService& service = MakeService(SServiceOptions { .VerifyPercent = 100.0f });
	ASSERT_EQ(service.EnsureNow(d), EEnsureResult::Ready) << Failure(service, d).CStr();

	// D's next step (the registry moved: planned again): its first run needs X's step; its second, holding X's value, waits.
	WriteContent("Data/Unrelated.counting", "unrelated, moved before D's step");
	Rescan("/Project/Data/Unrelated.counting");
	const SHoldTheChosenAsset hold(dGuid, 2u);
	service.SetReadSourceHookForTest(&HoldOnlyTheChosenAsset);
	ASSERT_EQ(service.Ensure(d, EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_TRUE(service.PumpUntil([] { return GHeldEntered.load(std::memory_order_acquire) > 0u; }, 10.0));

	// B goes; X's own request (its upstream changed) rebuilds X, which fails on it and keeps its last good Header in service.
	std::error_code ec;
	ASSERT_TRUE(std::filesystem::remove(ContentPath("Data/B.counting"), ec)) << ec.message();
	Rescan("/Project/Data");
	EXPECT_EQ(service.EnsureNow(x), EEnsureResult::Ready) << Failure(service, x).CStr();
	ASSERT_TRUE(Failure(service, x).Contains("has no Header value"))
		<< "the premise: X's rebuild failed: " << Failure(service, x).CStr();

	GReleaseHeld.store(true, std::memory_order_release);
	ASSERT_TRUE(service.PumpUntil([&service] { return service.IsIdle(); }, 10.0));
	service.SetReadSourceHookForTest(nullptr);
	EXPECT_EQ(service.Ensure(d, EBuildPriority::Visible), EEnsureResult::Building)
		<< "decided as of D's plan, made before B went: "
			"planned again";
	EXPECT_EQ(service.EnsureNow(d), EEnsureResult::Ready) << Failure(service, d).CStr();
	EXPECT_TRUE(Failure(service, d).Contains(FString::Format("its input 'A:{:016x}' failed", x.Value).View()))
		<< "D fails on X, its "
			"last good output kept: "
		<< Failure(service, d).CStr();
}

// The same on the in-memory path (its source has CRLF, VCS001: no main-thread fast path), for a step that reads files that
// have neither a record nor a companion row - its own meta and a file no importer claims: another file saved during each of
// its steps plans it again, in memory again, so it stays Building while the saves keep coming (§7.9's known limit); the
// first step no save overlaps makes it Ready over the same bytes.
TEST_F(
	BuildServiceTest,
	AStepThatReadsItsMetaAndAFileNoImporterClaimsIsPlannedAgainWhileAnotherFileIsSavedDuringItsStepsAndBecomesReadyOnceTheyStop)
{
	constexpr FStringView guid = "5a4b3c2d1e0f49a8b7c6d5e4f3a2b1c0";
	const FString meta = FString::Format("FormatVersion: 1\nGuid: {}\n", guid);
	WriteContent("Data/T.reader.yml", "a table\r\n");
	WriteContent("Data/T.reader.yml.meta", meta.View());
	WriteContent("Data/T.reader.yml.side", "side");
	WriteContent("Data/Unrelated.counting", "unrelated");
	StartRegistry();
	const SAssetId64 t = IdOf("/Project/Data/T.reader.yml");
	for (const FStringView path :
		{ FStringView("/Project/Data/T.reader.yml.meta"), FStringView("/Project/Data/T.reader.yml.side") })
	{
		const std::optional<uint32> row = Registry->Live().FindFileExact(path);
		SFileData file;
		ASSERT_TRUE(row && Registry->Live().GetFile(*row, file))
			<< "the premise: the registry has a row of " << FString(path).CStr();
		ASSERT_FALSE(file.Record.IsValid()) << FString(path).CStr();
		ASSERT_NE(file.Class, EFileClass::Companion) << FString(path).CStr();
	}
	const SHoldTheChosenAsset hold(GuidOf("/Project/Data/T.reader.yml"));
	CBuildService& service = MakeService();
	service.SetReadSourceHookForTest(&HoldOnlyTheChosenAsset);

	uint32 steps = 0u;
	EEnsureResult result = service.Ensure(t, EBuildPriority::Visible);
	while (result == EEnsureResult::Building && steps < 3u)
	{
		++steps;
		ASSERT_TRUE(service.PumpUntil([] { return GHeldEntered.load(std::memory_order_acquire) > 0u; }, 10.0)) << steps;
		WriteContent("Data/Unrelated.counting", FString::Format("unrelated, saved during step {}", steps).View());
		Rescan("/Project/Data/Unrelated.counting");
		GReleaseHeld.store(true, std::memory_order_release);
		ASSERT_TRUE(service.PumpUntil([&service] { return service.IsIdle(); }, 10.0)) << steps;
		HoldTheChosenAssetAgain();
		result = service.Ensure(t, EBuildPriority::Visible);
	}
	EXPECT_EQ(result, EEnsureResult::Building) << "a registry commit overlapped each step: planned again, in memory";
	EXPECT_EQ(steps, 3u);

	// A step no save overlaps: Ready, after exactly one more step.
	const uint64 before = service.GetCounters().Steps;
	ASSERT_TRUE(service.PumpUntil([] { return GHeldEntered.load(std::memory_order_acquire) > 0u; }, 10.0));
	GReleaseHeld.store(true, std::memory_order_release);
	ASSERT_TRUE(service.PumpUntil([&service] { return service.IsIdle(); }, 10.0));
	EXPECT_EQ(service.Ensure(t, EBuildPriority::Visible), EEnsureResult::Ready);
	EXPECT_EQ(service.GetCounters().Steps, before + 1u);
	SIoChunkLocation location;
	ASSERT_TRUE(LastChunks().Resolve(SIoChunkId::Make(t, 0u, EIoChunkKind::Header), location));
	EXPECT_TRUE(location.IsMemory()) << "VCS001: in memory";
	EXPECT_EQ(
		ReadChunk(LastChunks(), t, 0u),
		std::optional<std::vector<uint8>>(ToBytes(FString::Format("reader:a table\r\n|{}|side", meta).View())));
}

// The file no importer claims, saved while the step runs with what it read of it: the commit is decided as of its plan, and
// the next Ensure builds the saved bytes, never Ready over the first (decided as of the registry's revision now, it would be).
TEST_F(BuildServiceTest, AStepThatReadsAFileNoImporterClaimsIsPlannedAgainWhenThatFileIsSavedDuringItsStep)
{
	WriteContent("Data/T.reader.yml", "a table\r\n");
	WriteContent("Data/T.reader.yml.side", "side, first");
	StartRegistry();
	const SAssetId64 t = IdOf("/Project/Data/T.reader.yml");
	const SHoldTheChosenAsset hold(GuidOf("/Project/Data/T.reader.yml"));
	CBuildService& service = MakeService();
	service.SetReadSourceHookForTest(&HoldOnlyTheChosenAsset);
	ASSERT_EQ(service.Ensure(t, EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_TRUE(service.PumpUntil([] { return GHeldEntered.load(std::memory_order_acquire) > 0u; }, 10.0))
		<< "the step read the side "
			"file and waits";
	WriteContent("Data/T.reader.yml.side", "side, saved mid-build");
	Rescan("/Project/Data/T.reader.yml.side");
	GReleaseHeld.store(true, std::memory_order_release);
	ASSERT_TRUE(service.PumpUntil([&service] { return service.IsIdle(); }, 10.0));
	service.SetReadSourceHookForTest(nullptr);
	ASSERT_EQ(
		ReadChunk(LastChunks(), t, 0u), std::optional<std::vector<uint8>>(ToBytes("reader:a table\r\n|-|side, first")))
		<< "the premise";

	EXPECT_EQ(service.Ensure(t, EBuildPriority::Visible), EEnsureResult::Building)
		<< "what it read changed: planned again";
	EXPECT_EQ(service.EnsureNow(t), EEnsureResult::Ready) << Failure(service, t).CStr();
	EXPECT_EQ(
		ReadChunk(LastChunks(), t, 0u),
		std::optional<std::vector<uint8>>(ToBytes("reader:a table\r\n|-|side, saved mid-build")));
}

// In the deterministic commit order a request commits only once every earlier one has: X's own request rides a step that
// finished and waits behind E's; X is saved; D, planned after the save, needs X: the finished step is older than D's plan,
// so X runs anew for D, and that run's upstream commit records the saved bytes. X's request then commits what it rode, the
// first bytes, and records that entry after the newer run's: the latest entry is the one recorded last (§7.5's known
// limit). It is keyed by what its run read, so it is never taken as current for the saved bytes: the next Ensure of X
// plans again and finds the newer run's output in the DDC - no builder, one DDC hit - and records it again as the latest.
// (Seen failing with the commit decided as of now: Ready over the first bytes.)
TEST_F(BuildServiceTest, ARequestCommittingAfterANewerRunOfItsStepRecordedIsNeverTakenAsCurrentForTheNewerBytes)
{
	WriteContent("Data/E.counting", "earlier");
	WriteContent("Data/X.counting", "first");
	WriteContent("Data/D.upstream", "placeholder");
	StartRegistry();
	const SGuid xGuid = GuidOf("/Project/Data/X.counting");
	WriteContent("Data/D.upstream", FString::Format("upstream {}\n", xGuid.ToString()).View());
	Rescan("/Project/Data/D.upstream");
	const SAssetId64 e = IdOf("/Project/Data/E.counting");
	const SAssetId64 x = IdOf("/Project/Data/X.counting");
	const SAssetId64 d = IdOf("/Project/Data/D.upstream");
	const SHoldTheChosenAsset hold(GuidOf("/Project/Data/E.counting"));
	CBuildService& service = MakeService(SServiceOptions { .CommitOrder = jobs::ECommitOrder::Sequence });
	service.SetReadSourceHookForTest(&HoldOnlyTheChosenAsset);
	Ddc.ResetCounters();
	ASSERT_EQ(service.Ensure(e, EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_TRUE(service.PumpUntil([] { return GHeldEntered.load(std::memory_order_acquire) > 0u; }, 10.0));
	ASSERT_EQ(service.Ensure(x, EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_TRUE(service.PumpUntil([this] { return Ddc.GetCounters().RecordWrites == 1u; }, 10.0))
		<< "X's step built the first bytes";
	(void)service.PumpUntil([] { return false; }, 0.5);   // its run's end is handled; its request waits behind E's

	const FStringView saved = "second, saved before X's request committed";
	WriteContent("Data/X.counting", saved);
	Rescan("/Project/Data/X.counting");
	ASSERT_EQ(service.Ensure(d, EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_TRUE(service.PumpUntil([this] { return Ddc.GetCounters().RecordWrites == 3u; }, 10.0))
		<< "X ran anew for D, which built "
			"over it";
	(void)service.PumpUntil([] { return false; }, 0.5);   // X's new run's upstream commit is recorded
	GReleaseHeld.store(true, std::memory_order_release);
	ASSERT_TRUE(service.PumpUntil([&service] { return service.IsIdle(); }, 10.0));
	service.SetReadSourceHookForTest(nullptr);
	ASSERT_EQ(ReadChunk(LastChunks(), x, 0u), std::optional<std::vector<uint8>>(ToBytes("counting:first")))
		<< "the premise: X's request "
			"committed what it rode";
	ASSERT_EQ(test::GCountingTestBuilder.GetBuildCount(), 3u) << "E, X, and X again for D";

	const std::optional<SBuildStepId> step = service.FindStep(x);
	ASSERT_TRUE(step.has_value());
	const auto lastLineOfX = [this, &step]
	{
		std::optional<SBuildStateEntry> last;
		for (const SBuildStateEntry& entry : ReadEntries(ProjectDir()))
		{
			if (entry.Step == *step)
			{
				last = entry;
			}
		}
		return last;
	};
	const std::optional<SBuildStateEntry> before = lastLineOfX();
	ASSERT_TRUE(before.has_value());
	ASSERT_EQ(before->Source.Hash, hash::HashContent(ToBytes("first")))
		<< "the premise: the request's older entry was recorded last";

	service.ResetCounters();
	test::GCountingTestBuilder.ResetBuildCount();
	Ddc.ResetCounters();
	EXPECT_EQ(service.Ensure(x, EBuildPriority::Visible), EEnsureResult::Building)
		<< "decided as of its plan: planned again, and the "
			"latest entry, the first bytes', is not current";
	EXPECT_EQ(service.EnsureNow(x), EEnsureResult::Ready) << Failure(service, x).CStr();
	EXPECT_EQ(
		ReadChunk(LastChunks(), x, 0u),
		std::optional<std::vector<uint8>>(ToBytes(FString::Format("counting:{}", saved).View())));
	EXPECT_EQ(test::GCountingTestBuilder.GetBuildCount(), 0u) << "the newer run's output, from the DDC";
	EXPECT_EQ(service.GetCounters().DdcHits, 1u);
	const std::optional<SBuildStateEntry> after = lastLineOfX();
	ASSERT_TRUE(after.has_value());
	EXPECT_EQ(after->Source.Hash, hash::HashContent(ToBytes(saved)))
		<< "BuildState.log's last line for X is the saved bytes' again";
	EXPECT_EQ(service.EnsureNow(d), EEnsureResult::Ready) << Failure(service, d).CStr();
	const std::optional<std::vector<uint8>> header = ReadChunk(LastChunks(), d, 0u);
	ASSERT_TRUE(header.has_value());
	const hash::SContentHash xHash = hash::HashContent(ToBytes(FString::Format("counting:{}", saved).View()));
	ASSERT_GE(header->size(), sizeof(xHash.Bytes));
	EXPECT_TRUE(std::equal(
		std::begin(xHash.Bytes), std::end(xHash.Bytes), header->end() - static_cast<ptrdiff_t>(sizeof(xHash.Bytes))))
		<< "D over the saved X";
}

// The deterministic commit order again: X's own request rides a step that built X over its upstream B and waits behind E's;
// B goes, so X now fails in its builder; D, planned after that, needs X, runs it anew and records that failure - with no
// last good output, as X's success is not recorded yet. X's request then records its success after the failure: the
// latest entry, so X's next failure keeps that success's output as its last good one (§7.9), in this service and the next.
// (Seen failing on 85547b83, which left the older success out: Failed, with nothing to serve.)
TEST_F(BuildServiceTest, ANewerFailureRecordedBeforeAnOlderRequestsSuccessKeepsThatSuccessAsLastGood)
{
	WriteContent("Data/E.counting", "earlier");
	WriteContent("Data/B.counting", "bee");
	WriteContent("Data/X.upstream", "placeholder");
	WriteContent("Data/D.upstream", "placeholder");
	StartRegistry();
	const SGuid bGuid = GuidOf("/Project/Data/B.counting");
	const SGuid xGuid = GuidOf("/Project/Data/X.upstream");
	WriteContent("Data/X.upstream", FString::Format("upstream {}\n", bGuid.ToString()).View());
	WriteContent("Data/D.upstream", FString::Format("upstream {}\n", xGuid.ToString()).View());
	Rescan("/Project/Data");
	const SAssetId64 e = IdOf("/Project/Data/E.counting");
	const SAssetId64 x = IdOf("/Project/Data/X.upstream");
	const SAssetId64 d = IdOf("/Project/Data/D.upstream");
	std::vector<uint8> first = ToBytes(FString::Format("upstream:upstream {}\n", bGuid.ToString()).View());
	const hash::SContentHash bHash = hash::HashContent(ToBytes("counting:bee"));
	first.insert(first.end(), std::begin(bHash.Bytes), std::end(bHash.Bytes));
	{
		const SHoldTheChosenAsset hold(GuidOf("/Project/Data/E.counting"));
		CBuildService& service = MakeService(SServiceOptions { .CommitOrder = jobs::ECommitOrder::Sequence });
		service.SetReadSourceHookForTest(&HoldOnlyTheChosenAsset);
		Ddc.ResetCounters();
		ASSERT_EQ(service.Ensure(e, EBuildPriority::Visible), EEnsureResult::Building);
		ASSERT_TRUE(service.PumpUntil([] { return GHeldEntered.load(std::memory_order_acquire) > 0u; }, 10.0));
		ASSERT_EQ(service.Ensure(x, EBuildPriority::Visible), EEnsureResult::Building);
		ASSERT_TRUE(service.PumpUntil([this] { return Ddc.GetCounters().RecordWrites == 2u; }, 10.0))
			<< "B, then X over it";
		(void)service.PumpUntil([] { return false; }, 0.5);   // X's run's end is handled; its request waits behind E's

		std::error_code ec;
		ASSERT_TRUE(std::filesystem::remove(ContentPath("Data/B.counting"), ec)) << ec.message();
		Rescan("/Project/Data");
		ASSERT_EQ(service.Ensure(d, EBuildPriority::Visible), EEnsureResult::Building);
		// X's request's run built twice (before and after B was built), D once (it needs X), and X's run for D once.
		ASSERT_TRUE(service.PumpUntil([] { return test::GUpstreamTestBuilder.GetBuildCount() >= 4u; }, 10.0))
			<< "X ran anew for D";
		(void)service.PumpUntil([] { return false; }, 0.5);   // its failure is recorded
		GReleaseHeld.store(true, std::memory_order_release);
		ASSERT_TRUE(service.PumpUntil([&service] { return service.IsIdle(); }, 10.0));
		service.SetReadSourceHookForTest(nullptr);
		ASSERT_EQ(ReadChunk(LastChunks(), x, 0u), std::optional<std::vector<uint8>>(first))
			<< "the premise: X's request committed what "
				"it rode";

		EXPECT_EQ(service.EnsureNow(x), EEnsureResult::Ready) << Failure(service, x).CStr();
		EXPECT_TRUE(Failure(service, x).Contains("has no Header value")) << Failure(service, x).CStr();
		EXPECT_EQ(ReadChunk(LastChunks(), x, 0u), std::optional<std::vector<uint8>>(first))
			<< "its last good output serves";
		Services.clear();
	}
	CBuildService& warm = MakeService();
	EXPECT_EQ(warm.EnsureNow(x), EEnsureResult::Ready) << Failure(warm, x).CStr();
	EXPECT_TRUE(Failure(warm, x).Contains("has no Header value")) << Failure(warm, x).CStr();
	EXPECT_EQ(ReadChunk(LastChunks(), x, 0u), std::optional<std::vector<uint8>>(first)) << "and in the next service";
}

// The mirror: X's run planned anew for D (with no last good output: X's success is not recorded yet) is held until X's
// request has recorded its success, then fails. The failure, recorded after the success, keeps it as its last good output -
// the newest good output recorded for the step, not the entry its plan saw (FindLastGood) - in this service and the next.
// (Seen failing with the fallback taken from the run's plan only, and on 85547b83: Failed, with nothing to serve.)
TEST_F(BuildServiceTest, AFailurePlannedBeforeTheSuccessItFollowsKeepsThatSuccessAsLastGood)
{
	WriteContent("Data/E.counting", "earlier");
	WriteContent("Data/B.counting", "bee");
	WriteContent("Data/X.upstream", "placeholder");
	WriteContent("Data/D.upstream", "placeholder");
	StartRegistry();
	const SGuid bGuid = GuidOf("/Project/Data/B.counting");
	const SGuid xGuid = GuidOf("/Project/Data/X.upstream");
	WriteContent("Data/X.upstream", FString::Format("upstream {}\n", bGuid.ToString()).View());
	WriteContent("Data/D.upstream", FString::Format("upstream {}\n", xGuid.ToString()).View());
	Rescan("/Project/Data");
	const SAssetId64 e = IdOf("/Project/Data/E.counting");
	const SAssetId64 x = IdOf("/Project/Data/X.upstream");
	const SAssetId64 d = IdOf("/Project/Data/D.upstream");
	std::vector<uint8> first = ToBytes(FString::Format("upstream:upstream {}\n", bGuid.ToString()).View());
	const hash::SContentHash bHash = hash::HashContent(ToBytes("counting:bee"));
	first.insert(first.end(), std::begin(bHash.Bytes), std::end(bHash.Bytes));
	{
		const SHoldTheChosenAsset hold(GuidOf("/Project/Data/E.counting"));
		// X's third read: its run for D (its own request's run reads twice, before and after B is built).
		const SHoldASecondAsset holdX(xGuid, 3u);
		CBuildService& service = MakeService(SServiceOptions { .CommitOrder = jobs::ECommitOrder::Sequence });
		service.SetReadSourceHookForTest(&HoldTheChosenAssetAndASecond);
		Ddc.ResetCounters();
		ASSERT_EQ(service.Ensure(e, EBuildPriority::Visible), EEnsureResult::Building);
		ASSERT_TRUE(service.PumpUntil([] { return GHeldEntered.load(std::memory_order_acquire) > 0u; }, 10.0));
		ASSERT_EQ(service.Ensure(x, EBuildPriority::Visible), EEnsureResult::Building);
		ASSERT_TRUE(service.PumpUntil([this] { return Ddc.GetCounters().RecordWrites == 2u; }, 10.0))
			<< "B, then X over it";
		(void)service.PumpUntil([] { return false; }, 0.5);   // X's run's end is handled; its request waits behind E's

		std::error_code ec;
		ASSERT_TRUE(std::filesystem::remove(ContentPath("Data/B.counting"), ec)) << ec.message();
		Rescan("/Project/Data");
		ASSERT_EQ(service.Ensure(d, EBuildPriority::Visible), EEnsureResult::Building);
		ASSERT_TRUE(service.PumpUntil([] { return GSecondEntered.load(std::memory_order_acquire) > 0u; }, 10.0))
			<< "X's run for D, planned "
				"before X's success was recorded, waits";
		GReleaseHeld.store(true, std::memory_order_release);   // E's request, then X's, commit
		ASSERT_TRUE(service.PumpUntil([this, x] { return ReadChunk(LastChunks(), x, 0u).has_value(); }, 10.0))
			<< "X's request recorded "
				"and published its success";
		GReleaseSecond.store(true, std::memory_order_release);
		ASSERT_TRUE(service.PumpUntil([&service] { return service.IsIdle(); }, 10.0));
		service.SetReadSourceHookForTest(nullptr);
		ASSERT_EQ(test::GUpstreamTestBuilder.GetBuildCount(), 4u)
			<< "the premise: X's request's run twice, D once, X's run for D once";

		EXPECT_EQ(service.EnsureNow(x), EEnsureResult::Ready) << Failure(service, x).CStr();
		EXPECT_TRUE(Failure(service, x).Contains("has no Header value")) << Failure(service, x).CStr();
		EXPECT_EQ(ReadChunk(LastChunks(), x, 0u), std::optional<std::vector<uint8>>(first))
			<< "its last good output serves";
		Services.clear();
	}
	CBuildService& warm = MakeService();
	EXPECT_EQ(warm.EnsureNow(x), EEnsureResult::Ready) << Failure(warm, x).CStr();
	EXPECT_TRUE(Failure(warm, x).Contains("has no Header value")) << Failure(warm, x).CStr();
	EXPECT_EQ(ReadChunk(LastChunks(), x, 0u), std::optional<std::vector<uint8>>(first)) << "and in the next service";
}

TEST_F(BuildServiceTest, TheNotReadyOnceBuilderRestartsAndCompletesAndACycleIsReported)
{
	WriteContent("Data/B.counting", "base");
	WriteContent("Data/C.upstream", "placeholder");
	WriteContent("Data/D.upstream", "placeholder");
	WriteContent("Data/Self.upstream", "placeholder");
	WriteContent("Data/A.upstream", "placeholder");
	StartRegistry();
	const SGuid b = GuidOf("/Project/Data/B.counting");
	const SGuid c = GuidOf("/Project/Data/C.upstream");
	const SGuid d = GuidOf("/Project/Data/D.upstream");
	const SGuid self = GuidOf("/Project/Data/Self.upstream");
	WriteContent("Data/A.upstream", FString::Format("upstream {}\n", b.ToString()).View());
	WriteContent("Data/C.upstream", FString::Format("upstream {}\n", d.ToString()).View());
	WriteContent("Data/D.upstream", FString::Format("upstream {}\n", c.ToString()).View());
	WriteContent("Data/Self.upstream", FString::Format("upstream {}\n", self.ToString()).View());
	Rescan("/Project/Data");
	CBuildService& service = MakeService();

	const SAssetId64 a = IdOf("/Project/Data/A.upstream");
	ASSERT_EQ(service.EnsureNow(a), EEnsureResult::Ready) << Failure(service, a).CStr();
	EXPECT_EQ(test::GUpstreamTestBuilder.GetBuildCount(), 2u) << "NotReady once, then built";
	EXPECT_GE(service.GetCounters().Restarts, 1u);
	EXPECT_EQ(test::GCountingTestBuilder.GetBuildCount(), 1u) << "the upstream built through the restart";
	std::vector<uint8> expected = ToBytes(FString::Format("upstream:upstream {}\n", b.ToString()).View());
	const hash::SContentHash upstreamHash = hash::HashContent(ToBytes("counting:base"));
	expected.insert(expected.end(), std::begin(upstreamHash.Bytes), std::end(upstreamHash.Bytes));
	EXPECT_EQ(ReadChunk(LastChunks(), a, 0u), std::optional<std::vector<uint8>>(expected));

	const SAssetId64 selfId = IdOf("/Project/Data/Self.upstream");
	EXPECT_EQ(service.EnsureNow(selfId, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Failed);
	EXPECT_TRUE(Failure(service, selfId).Contains("cycle")) << Failure(service, selfId).CStr();
	const SAssetId64 cId = IdOf("/Project/Data/C.upstream");
	EXPECT_EQ(service.EnsureNow(cId, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Failed)
		<< "C and D need each other";
	EXPECT_FALSE(Failure(service, cId).IsEmpty());
	EXPECT_TRUE(service.IsIdle());
}

// ---------------- In memory only ----------------

TEST_F(BuildServiceTest, ATransientBuildWritesNothingToTheDdcOrBuildStateAndTheNewestRevisionWins)
{
	WriteContent("Data/A.counting", "alpha");
	StartRegistry();
	CBuildService& service = MakeService();
	const SAssetId64 a = IdOf("/Project/Data/A.counting");
	ASSERT_EQ(service.EnsureNow(a), EEnsureResult::Ready);
	service.DrainChanged([] (SAssetId64) {});
	const std::vector<uint8> logBefore = ReadBytes(GetBuildStatePath(ProjectDir()));
	const std::vector<uint8> journalBefore = ReadBytes(GetBuildJournalPath(ProjectDir()));
	Ddc.ResetCounters();

	reflect::CDataTree edit;
	ASSERT_TRUE(reflect::ParseYaml("Value: 7\n", edit));
	service.RunTransient(a, DocumentSnapshot_D::FromTree(edit), 1u);
	ASSERT_TRUE(service.PumpUntil([&service] { return service.IsIdle(); }, 30.0));
	std::set<SAssetId64> changed;
	service.DrainChanged([&changed] (SAssetId64 Id) { changed.insert(Id); });
	EXPECT_EQ(changed, std::set<SAssetId64>({ a }));
	SIoChunkLocation location;
	ASSERT_TRUE(LastChunks().Resolve(SIoChunkId::Make(a, 0u, EIoChunkKind::Header), location));
	EXPECT_TRUE(location.IsMemory());
	const std::optional<std::vector<uint8>> header = ReadChunk(LastChunks(), a, 0u);
	ASSERT_TRUE(header.has_value());
	EXPECT_TRUE(Contains(*header, "counting:")) << "the asset's own builder ran";
	EXPECT_TRUE(Contains(*header, "Value: 7"));
	EXPECT_EQ(service.GetCounters().TransientBuilds, 1u);

	// An older or equal revision is ignored; a newer one replaces it.
	const uint64 builds = service.GetCounters().Builds;
	service.RunTransient(a, DocumentSnapshot_D::FromTree(edit), 1u);
	EXPECT_TRUE(service.IsIdle());
	EXPECT_EQ(service.GetCounters().Builds, builds);
	reflect::CDataTree newer;
	ASSERT_TRUE(reflect::ParseYaml("Value: 8\n", newer));
	service.RunTransient(a, DocumentSnapshot_D::FromTree(newer), 2u);
	ASSERT_TRUE(service.PumpUntil([&service] { return service.IsIdle(); }, 30.0));
	EXPECT_TRUE(Contains(ReadChunk(LastChunks(), a, 0u).value_or(std::vector<uint8>()), "Value: 8"));

	const SDdcCounters ddc = Ddc.GetCounters();
	EXPECT_EQ(ddc.RecordWrites + ddc.ValueWrites + ddc.ManifestWrites, 0u) << "nothing written to the DDC";
	EXPECT_EQ(ReadBytes(GetBuildStatePath(ProjectDir())), logBefore) << "nothing appended to BuildState.log";
	EXPECT_EQ(ReadBytes(GetBuildJournalPath(ProjectDir())), journalBefore);
}

TEST_F(BuildServiceTest, AnUnsavedBuildServesUntilItsFileChangesAndOnlyTransientChangesAreListed)
{
	// Decision 25 and BuildProvider.h's DrainChanged: an unsaved edit's build stays in service while the registry moves
	// on for other files, and is dropped (and listed) only when its own file changes.
	WriteContent("Data/A.counting", "alpha");
	StartRegistry();
	CBuildService& service = MakeService();
	const SAssetId64 a = IdOf("/Project/Data/A.counting");
	ASSERT_EQ(service.EnsureNow(a), EEnsureResult::Ready);
	std::set<SAssetId64> changed;
	const auto drain = [&]
	{
		changed.clear();
		service.DrainChanged([&changed] (SAssetId64 Id) { changed.insert(Id); });
		return changed;
	};
	EXPECT_TRUE(drain().empty()) << "a first publication answers the load that asked for it";

	reflect::CDataTree edit;
	ASSERT_TRUE(reflect::ParseYaml("Value: 7\n", edit));
	service.RunTransient(a, DocumentSnapshot_D::FromTree(edit), 1u);
	ASSERT_TRUE(service.PumpUntil([&service] { return service.IsIdle(); }, 30.0));
	EXPECT_EQ(drain(), std::set<SAssetId64>({ a })) << "a transient build published";

	// Another file changes: the registry's revision moves, so Ensure plans again - and keeps the unsaved build.
	WriteContent("Data/Other.counting", "other");
	Rescan("/Project/Data/Other.counting");
	const uint64 steps = service.GetCounters().Steps;
	EXPECT_EQ(service.Ensure(a, EBuildPriority::Escalated), EEnsureResult::Ready);
	EXPECT_EQ(service.GetCounters().Steps, steps) << "no step: nothing replaces it";
	EXPECT_TRUE(Contains(ReadChunk(LastChunks(), a, 0u).value_or(std::vector<uint8>()), "Value: 7"))
		<< "still the unsaved build";
	EXPECT_TRUE(drain().empty());

	// Its file changes (a save): the stored output of the new file replaces it, and that drop is listed once.
	WriteContent("Data/A.counting", "alpha, saved");
	Rescan("/Project/Data/A.counting");
	EXPECT_EQ(service.EnsureNow(a), EEnsureResult::Ready) << Failure(service, a).CStr();
	SIoChunkLocation location;
	ASSERT_TRUE(LastChunks().Resolve(SIoChunkId::Make(a, 0u, EIoChunkKind::Header), location));
	EXPECT_FALSE(location.IsMemory());
	EXPECT_EQ(ReadChunk(LastChunks(), a, 0u), std::optional<std::vector<uint8>>(ToBytes("counting:alpha, saved")));
	EXPECT_EQ(drain(), std::set<SAssetId64>({ a })) << "the transient dropped for the stored output";

	// A later source edit rebuilds and republishes without being listed: the catalog tells the manager about it.
	WriteContent("Data/A.counting", "alpha, edited");
	Rescan("/Project/Data/A.counting");
	EXPECT_EQ(service.EnsureNow(a), EEnsureResult::Ready);
	EXPECT_EQ(ReadChunk(LastChunks(), a, 0u), std::optional<std::vector<uint8>>(ToBytes("counting:alpha, edited")));
	EXPECT_TRUE(drain().empty());
}

// §7.9 for an unsaved edit (decision 25), without a join: D's edit builds in memory, and X's step, planned for it at the
// edit's own revision, reads X's first bytes and waits; X is saved. The edit's build rests on that plan and a registry commit
// landed since, so it publishes nothing and the same edit builds again at once, over the saved X: one publication, never one
// over the first X. (Seen failing under "rebuild only when the outcome's stamp is older than the edit's own plan": published
// over the first X; and on 85547b83, which published first and then rebuilt: 2 publications.)
TEST_F(BuildServiceTest, AnUnsavedEditWhoseUpstreamIsSavedDuringItsBuildIsPublishedOnlyOverTheSavedUpstream)
{
	constexpr FStringView xGuid = "c3d4e5f6a7b84c9d8e0f1a2b3c4d5e6f";
	WriteContent("Data/X.counting", "first");
	WriteContent("Data/X.counting.meta", FString::Format("FormatVersion: 1\nGuid: {}\n", xGuid).View());
	WriteContent("Data/D.tdoc", FString::Format("Upstream: {}\n", xGuid).View());
	StartRegistry();
	const SAssetId64 d = IdOf("/Project/Data/D.tdoc");
	const SHoldTheChosenAsset hold(GuidOf("/Project/Data/X.counting"));
	CBuildService& service = MakeService();
	service.SetReadSourceHookForTest(&HoldEachReadOfTheChosenAsset);
	reflect::CDataTree edit;
	ASSERT_TRUE(reflect::ParseYaml(FString::Format("Upstream: {}\nValue: 7\n", xGuid).View(), edit));
	service.RunTransient(d, DocumentSnapshot_D::FromTree(edit), 1u);
	ASSERT_TRUE(service.PumpUntil([] { return GHeldEntered.load(std::memory_order_acquire) > 0u; }, 10.0))
		<< "X's step, planned for "
			"the edit, read the first bytes and waits";

	const FStringView saved = "second, saved during the edit's build";
	WriteContent("Data/X.counting", saved);
	Rescan("/Project/Data/X.counting");
	GReleaseHeld.store(true, std::memory_order_release);
	ASSERT_TRUE(service.PumpUntil([&service] { return service.IsIdle(); }, 30.0));
	service.SetReadSourceHookForTest(nullptr);
	EXPECT_EQ(service.GetCounters().TransientBuilds, 1u) << "published once: the build over the first X never was";
	EXPECT_EQ(test::GCountingTestBuilder.GetBuildCount(), 2u)
		<< "X for the edit's first build, then over its saved bytes";
	const std::optional<std::vector<uint8>> header = ReadChunk(LastChunks(), d, 0u);
	ASSERT_TRUE(header.has_value());
	EXPECT_TRUE(Contains(*header, "Value: 7")) << "the edit's build";
	const hash::SContentHash xHash = hash::HashContent(ToBytes(FString::Format("counting:{}", saved).View()));
	ASSERT_GE(header->size(), sizeof(xHash.Bytes));
	EXPECT_TRUE(std::equal(
		std::begin(xHash.Bytes), std::end(xHash.Bytes), header->end() - static_cast<ptrdiff_t>(sizeof(xHash.Bytes))))
		<< "over the saved X";
	EXPECT_EQ(service.Ensure(d, EBuildPriority::Visible), EEnsureResult::Ready) << "the unsaved edit serves";
}

// The same with X saved again while the edit builds again: each build that a registry commit overlapped publishes nothing,
// and the edit is published once, over the last save, when a build ends with no commit since its oldest plan. (Seen failing
// on 85547b83, which published each build and armed its rebuild again: 3 publications.)
TEST_F(BuildServiceTest, AnUnsavedEditWhoseUpstreamIsSavedDuringEachOfTwoBuildsPublishesOnceOverTheLastSave)
{
	constexpr FStringView xGuid = "c3d4e5f6a7b84c9d8e0f1a2b3c4d5e6f";
	WriteContent("Data/X.counting", "first");
	WriteContent("Data/X.counting.meta", FString::Format("FormatVersion: 1\nGuid: {}\n", xGuid).View());
	WriteContent("Data/D.tdoc", FString::Format("Upstream: {}\n", xGuid).View());
	StartRegistry();
	const SAssetId64 d = IdOf("/Project/Data/D.tdoc");
	const SHoldTheChosenAsset hold(GuidOf("/Project/Data/X.counting"));
	CBuildService& service = MakeService();
	service.DrainChanged([] (SAssetId64) {});
	service.SetReadSourceHookForTest(&HoldEachReadOfTheChosenAsset);
	reflect::CDataTree edit;
	ASSERT_TRUE(reflect::ParseYaml(FString::Format("Upstream: {}\nValue: 7\n", xGuid).View(), edit));
	service.RunTransient(d, DocumentSnapshot_D::FromTree(edit), 1u);
	ASSERT_TRUE(service.PumpUntil([] { return GHeldEntered.load(std::memory_order_acquire) >= 1u; }, 10.0));
	WriteContent("Data/X.counting", "second, saved during the edit's first build");
	Rescan("/Project/Data/X.counting");
	GReadsLetGo.store(1u, std::memory_order_release);
	ASSERT_TRUE(service.PumpUntil([] { return GHeldEntered.load(std::memory_order_acquire) >= 2u; }, 10.0))
		<< "the edit builds again: "
			"X's step, planned anew, read the second bytes and waits";
	EXPECT_EQ(service.GetCounters().TransientBuilds, 0u) << "the first build published nothing";

	const FStringView last = "third, saved during the edit's second build";
	WriteContent("Data/X.counting", last);
	Rescan("/Project/Data/X.counting");
	GReleaseHeld.store(true, std::memory_order_release);
	ASSERT_TRUE(service.PumpUntil([&service] { return service.IsIdle(); }, 30.0));
	service.SetReadSourceHookForTest(nullptr);
	EXPECT_EQ(service.GetCounters().TransientBuilds, 1u) << "published once, over the last save";
	EXPECT_EQ(test::GCountingTestBuilder.GetBuildCount(), 3u);
	const std::optional<std::vector<uint8>> header = ReadChunk(LastChunks(), d, 0u);
	ASSERT_TRUE(header.has_value());
	const hash::SContentHash xHash = hash::HashContent(ToBytes(FString::Format("counting:{}", last).View()));
	ASSERT_GE(header->size(), sizeof(xHash.Bytes));
	EXPECT_TRUE(std::equal(
		std::begin(xHash.Bytes), std::end(xHash.Bytes), header->end() - static_cast<ptrdiff_t>(sizeof(xHash.Bytes))))
		<< "over the last save of X";
	std::set<SAssetId64> changed;
	service.DrainChanged([&changed] (SAssetId64 Id) { changed.insert(Id); });
	EXPECT_EQ(changed, std::set<SAssetId64>({ d }));
}

// An unsaved document's own file saved while its edit builds (an external save of a dirty document) is a registry commit
// too: the build publishes nothing and the edit builds again, then publishes once, with the stamp its file has at that
// publication, so the edit stays in service over the save (decision 25). (Seen failing on 85547b83, which published and
// then rebuilt for a change of a file the edit's build never reads: 2 publications.)
TEST_F(BuildServiceTest, AnUnsavedDocumentSavedWhileItsEditBuildsIsPublishedOnceAndStaysInService)
{
	constexpr FStringView xGuid = "c3d4e5f6a7b84c9d8e0f1a2b3c4d5e6f";
	WriteContent("Data/X.counting", "first");
	WriteContent("Data/X.counting.meta", FString::Format("FormatVersion: 1\nGuid: {}\n", xGuid).View());
	WriteContent("Data/D.tdoc", FString::Format("Upstream: {}\n", xGuid).View());
	StartRegistry();
	const SAssetId64 d = IdOf("/Project/Data/D.tdoc");
	const SHoldTheChosenAsset hold(GuidOf("/Project/Data/X.counting"));
	CBuildService& service = MakeService();
	service.DrainChanged([] (SAssetId64) {});
	service.SetReadSourceHookForTest(&HoldEachReadOfTheChosenAsset);
	reflect::CDataTree edit;
	ASSERT_TRUE(reflect::ParseYaml(FString::Format("Upstream: {}\nValue: 7\n", xGuid).View(), edit));
	service.RunTransient(d, DocumentSnapshot_D::FromTree(edit), 1u);
	ASSERT_TRUE(service.PumpUntil([] { return GHeldEntered.load(std::memory_order_acquire) > 0u; }, 10.0));

	WriteContent("Data/D.tdoc", FString::Format("Upstream: {}\nSaved: 1\n", xGuid).View());
	Rescan("/Project/Data/D.tdoc");
	GReleaseHeld.store(true, std::memory_order_release);
	ASSERT_TRUE(service.PumpUntil([&service] { return service.IsIdle(); }, 30.0));
	service.SetReadSourceHookForTest(nullptr);
	EXPECT_EQ(service.GetCounters().TransientBuilds, 1u) << "published once";
	std::set<SAssetId64> changed;
	service.DrainChanged([&changed] (SAssetId64 Id) { changed.insert(Id); });
	EXPECT_EQ(changed, std::set<SAssetId64>({ d }));
	EXPECT_EQ(service.Ensure(d, EBuildPriority::Visible), EEnsureResult::Ready) << "the edit serves over the save";
	SIoChunkLocation location;
	ASSERT_TRUE(LastChunks().Resolve(SIoChunkId::Make(d, 0u, EIoChunkKind::Header), location));
	EXPECT_TRUE(location.IsMemory()) << "the edit's build, in memory";
	EXPECT_TRUE(Contains(ReadChunk(LastChunks(), d, 0u).value_or(std::vector<uint8>()), "Value: 7"));
	changed.clear();
	service.DrainChanged([&changed] (SAssetId64 Id) { changed.insert(Id); });
	EXPECT_TRUE(changed.empty()) << "nothing more";
}

TEST_F(BuildServiceTest, ACrlfSourceBuildsInMemoryAndStillPublishes)
{
	WriteContent("Data/Crlf.counting.yml", "first\r\nsecond\r\n");
	WriteContent("Data/Lf.counting.yml", "first\nsecond\n");
	StartRegistry();
	CBuildService& service = MakeService();
	const SAssetId64 crlf = IdOf("/Project/Data/Crlf.counting.yml");
	const SAssetId64 lf = IdOf("/Project/Data/Lf.counting.yml");
	Ddc.ResetCounters();
	ASSERT_EQ(service.EnsureNow(crlf), EEnsureResult::Ready) << Failure(service, crlf).CStr();
	SIoChunkLocation location;
	ASSERT_TRUE(LastChunks().Resolve(SIoChunkId::Make(crlf, 0u, EIoChunkKind::Header), location));
	EXPECT_TRUE(location.IsMemory()) << "VCS001: built in memory (decision 46)";
	EXPECT_EQ(
		ReadChunk(LastChunks(), crlf, 0u), std::optional<std::vector<uint8>>(ToBytes("counting:first\r\nsecond\r\n")));
	EXPECT_EQ(Ddc.GetCounters().RecordWrites, 0u);
	EXPECT_TRUE(ReadEntries(ProjectDir()).empty()) << "never recorded in BuildState";
	EXPECT_EQ(service.GetCounters().TransientBuilds, 1u);
	EXPECT_EQ(service.GetCounters().JournalAppends, 2u)
		<< "journaled like any build, so a crash in it is refused at the next start";
	EXPECT_TRUE(CBuildJournal::ReadCrashedSteps(GetBuildJournalPath(ProjectDir())).empty());

	// The same text with LF is stored as usual: the control.
	ASSERT_EQ(service.EnsureNow(lf), EEnsureResult::Ready);
	ASSERT_TRUE(LastChunks().Resolve(SIoChunkId::Make(lf, 0u, EIoChunkKind::Header), location));
	EXPECT_FALSE(location.IsMemory());
	EXPECT_EQ(Ddc.GetCounters().RecordWrites, 1u);
	EXPECT_EQ(ReadEntries(ProjectDir()).size(), 1u);

	// A build that needs the CRLF asset's output cannot read it from any record: it fails naming VCS001, not a summary it
	// could not decode; the LF asset serves as an upstream as usual.
	WriteContent(
		"Data/OnCrlf.upstream",
		FString::Format("upstream {}\n", GuidOf("/Project/Data/Crlf.counting.yml").ToString()).View());
	WriteContent(
		"Data/OnLf.upstream",
		FString::Format("upstream {}\n", GuidOf("/Project/Data/Lf.counting.yml").ToString()).View());
	Rescan("/Project/Data");
	const SAssetId64 onCrlf = IdOf("/Project/Data/OnCrlf.upstream");
	EXPECT_EQ(service.EnsureNow(onCrlf), EEnsureResult::Failed);
	EXPECT_TRUE(Failure(service, onCrlf).Contains("VCS001")) << Failure(service, onCrlf).CStr();
	EXPECT_TRUE(Failure(service, onCrlf).Contains("built in memory only")) << Failure(service, onCrlf).CStr();
	const SAssetId64 onLf = IdOf("/Project/Data/OnLf.upstream");
	EXPECT_EQ(service.EnsureNow(onLf), EEnsureResult::Ready) << Failure(service, onLf).CStr();

	// The registry moved on (the rescan above): the CRLF asset builds in memory again, and like every first or stored
	// publication here it answers a load, so DrainChanged lists nothing (no shadow reload of unchanged content).
	ASSERT_EQ(service.EnsureNow(crlf), EEnsureResult::Ready);
	EXPECT_EQ(service.GetCounters().TransientBuilds, 2u);
	std::set<SAssetId64> changed;
	service.DrainChanged([&changed] (SAssetId64 Id) { changed.insert(Id); });
	EXPECT_TRUE(changed.empty());
}

TEST_F(BuildServiceTest, AReadOnlyRunAppendsNothingToBuildStateOrTheJournal)
{
	WriteContent("Data/A.counting", "alpha");
	StartRegistry();
	const SAssetId64 a = IdOf("/Project/Data/A.counting");
	{
		CBuildService& owner = MakeService();
		ASSERT_EQ(owner.EnsureNow(a), EEnsureResult::Ready);
		Services.clear();
	}
	const std::vector<uint8> log = ReadBytes(GetBuildStatePath(ProjectDir()));
	const std::vector<uint8> journal = ReadBytes(GetBuildJournalPath(ProjectDir()));
	ASSERT_FALSE(log.empty());

	WriteContent("Data/B.counting", "beta");
	Rescan("/Project/Data/B.counting");
	SServiceOptions readOnly;
	readOnly.bWriter = false;
	CBuildService& guest = MakeService(readOnly);
	EXPECT_FALSE(guest.IsWriter());
	EXPECT_EQ(guest.Ensure(a, EBuildPriority::Visible), EEnsureResult::Ready) << "the owner's entries are read";
	const SAssetId64 b = IdOf("/Project/Data/B.counting");
	ASSERT_EQ(guest.EnsureNow(b), EEnsureResult::Ready) << Failure(guest, b).CStr();
	EXPECT_EQ(guest.GetCounters().Builds, 1u);
	EXPECT_EQ(guest.GetCounters().StateAppends, 0u);
	EXPECT_EQ(guest.GetCounters().JournalAppends, 0u);
	EXPECT_EQ(guest.Ensure(b, EBuildPriority::Visible), EEnsureResult::Ready) << "its own entry lives in memory";
	guest.Quiesce();
	Services.clear();
	EXPECT_EQ(ReadBytes(GetBuildStatePath(ProjectDir())), log);
	EXPECT_EQ(ReadBytes(GetBuildJournalPath(ProjectDir())), journal);
}

TEST_F(BuildServiceTest, AGuestBesideALiveOwnerTakesTheOwnersRunningStepForRunningAndAnEarlierCrashForACrash)
{
	// The owner appends B before each builder runs and E after it, and a guest or read-only run (a guest editor, `assets
	// cook --ci`, `assets status`) reads that journal while the owner builds: a B without its E is a crash only once its
	// writer is gone. Here this process owns the project (its Owner.lock) and its writer service is inside A's builder,
	// and the journal also holds a B line of C from long before the owner started (an earlier owner died in C's builder).
	WriteContent("Data/A.counting", "alpha");
	WriteContent("Data/C.counting", "gamma");
	StartRegistry();
	const SAssetId64 a = IdOf("/Project/Data/A.counting");
	const SAssetId64 c = IdOf("/Project/Data/C.counting");
	std::optional<SBuildStepId> cStep;
	{
		CBuildService& first = MakeService();
		ASSERT_EQ(first.EnsureNow(c), EEnsureResult::Ready);
		cStep = first.FindStep(c);
		Services.clear();
	}
	ASSERT_TRUE(cStep.has_value());
	const std::filesystem::path journal = GetBuildJournalPath(ProjectDir());
	ASSERT_TRUE(platform::WriteFileText(journal, FString::Format("B {} 2020-01-01T00:00:00Z\n", cStep->ToString())));
	FString holder;
	FString error;
	std::optional<platform::CExclusiveFileLock> lock = TryTakeOwnerLock(ProjectDir(), &holder, &error);
	ASSERT_TRUE(lock.has_value()) << error.CStr() << holder.CStr();

	ResetHeld();
	GReleaseHeld.store(false, std::memory_order_release);
	struct SReleaseOnExit
	{
		~SReleaseOnExit () { GReleaseHeld.store(true, std::memory_order_release); }
	} releaseOnExit;
	CBuildService& owner = MakeService();
	owner.SetReadSourceHookForTest(&HoldUntilReleased);
	EXPECT_EQ(owner.Ensure(a, EBuildPriority::Background), EEnsureResult::Building);
	ASSERT_TRUE(WaitUntilHeld());
	ASSERT_EQ(CBuildJournal::ReadCrashedSteps(journal).size(), 2u)
		<< "the premise: neither A's nor C's B line has its E";

	SServiceOptions readOnly;
	readOnly.bWriter = false;
	CBuildService& guest = MakeService(readOnly);
	const std::vector<SBuildStepProblem> problems = guest.GetProblems();
	ASSERT_EQ(problems.size(), 1u) << "C's crash, and not A's running step";
	EXPECT_EQ(problems[0].Step, *cStep);
	EXPECT_EQ(problems[0].Status, EBuildStatus::Crashed);
	const std::vector<SBuildStepProblem> status = ReadBuildStepProblems(ProjectDir());
	ASSERT_EQ(status.size(), 1u) << "assets status lists the same";
	EXPECT_EQ(status[0].Step, *cStep);
	EXPECT_EQ(guest.EnsureNow(a), EEnsureResult::Ready) << "the guest builds A itself: " << Failure(guest, a).CStr();
	EXPECT_EQ(guest.GetCounters().CrashedRefusals, 0u);
	EXPECT_EQ(guest.EnsureNow(c), EEnsureResult::Failed) << "and still refuses C";
	EXPECT_TRUE(Failure(guest, c).Contains("crashed")) << Failure(guest, c).CStr();

	// The owner lets go of its lock, as the OS does when it dies: now its open B line is a crash for a reader too.
	lock.reset();
	EXPECT_EQ(ReadBuildStepProblems(ProjectDir()).size(), 2u);

	GReleaseHeld.store(true, std::memory_order_release);
	ASSERT_TRUE(owner.PumpUntil([&owner] { return owner.IsIdle(); }, 10.0));
	owner.SetReadSourceHookForTest(nullptr);
	EXPECT_EQ(ReadBuildStepProblems(ProjectDir()).size(), 1u) << "A's E line is in the journal";
}

// ---------------- Keys ----------------

TEST_F(BuildServiceTest, AFacetNoneStepKeysAlikeForBothTargetsAndAFacetRhiStepDoesNot)
{
	WriteContent("Data/A.counting", "alpha");
	WriteContent("Data/R.rhi", "shader");
	StartRegistry();
	const SAssetId64 a = IdOf("/Project/Data/A.counting");
	const SAssetId64 r = IdOf("/Project/Data/R.rhi");
	SServiceOptions d3d12;
	d3d12.bState = false;
	CBuildService& client = MakeService(d3d12);
	ASSERT_EQ(client.EnsureNow(a), EEnsureResult::Ready);
	ASSERT_EQ(client.EnsureNow(r), EEnsureResult::Ready);
	EXPECT_EQ(client.GetCounters().Builds, 2u);
	EXPECT_EQ(client.FindStep(a)->Target, FString());
	EXPECT_EQ(client.FindStep(r)->Target, FString("D3D12"));
	EXPECT_EQ(ReadChunk(LastChunks(), r, 0u), std::optional<std::vector<uint8>>(ToBytes("rhi:D3D12:shader")));

	SServiceOptions headless = d3d12;
	headless.Target = ETarget::Win64_Headless;
	CBuildService& server = MakeService(headless);
	ASSERT_EQ(server.EnsureNow(a), EEnsureResult::Ready);
	EXPECT_EQ(server.GetCounters().DdcHits, 1u) << "the same key: Win64-D3D12's output serves Win64-Headless";
	EXPECT_EQ(server.GetCounters().Builds, 0u);
	EXPECT_EQ(server.GetLocations(a), client.GetLocations(a));
	ASSERT_EQ(server.EnsureNow(r), EEnsureResult::Ready);
	EXPECT_EQ(server.GetCounters().Builds, 1u) << "facet Rhi: another key per RHI";
	EXPECT_EQ(server.FindStep(r)->Target, FString("None"));
	EXPECT_NE(server.GetLocations(r), client.GetLocations(r));
	EXPECT_EQ(ReadChunk(LastChunks(), r, 0u), std::optional<std::vector<uint8>>(ToBytes("rhi:None:shader")));
}

#if FRT_MONOLITHIC

TEST_F(BuildServiceTest, TestBlobsKeyChangesWithItsModulesCodeStampAndNotOtherwise)
{
	GTEST_SKIP()
		<< "Release is monolithic: Core-TestGame, Core-TestGameStale and the frozen templates' DLLs exist in Debug and "
			"Development only, so the tests that load them run there";
}

#else

TEST_F(BuildServiceTest, TestBlobsKeyChangesWithItsModulesCodeStampAndNotOtherwise)
{
	const std::filesystem::path file = test_game::GetModuleFile(test_game::GetTestBinariesDir(), test_game::ModuleName);
	std::error_code ec;
	ASSERT_TRUE(std::filesystem::is_regular_file(file, ec)) << FString::FromPath(file).CStr() << " is missing";
	const CCoreModuleReleaseListener core;
	CGameModule game(Pool.get());
	game.SetQuiet(true);
	ASSERT_TRUE(game.Load(test_game::ModuleName, test_game::GetTestBinariesDir())) << game.GetLoadError().CStr();
	const std::vector<uint8> blob = NoiseBytes(1500u, 31u);
	WriteContent("Data/Sample.testblob", blob);
	StartRegistry();
	const SAssetId64 id = IdOf("/Project/Data/Sample.testblob");
	SServiceOptions inMemory;
	inMemory.bState = false;

	CBuildService& first = MakeService(inMemory);
	ASSERT_EQ(first.EnsureNow(id), EEnsureResult::Ready) << Failure(first, id).CStr();
	EXPECT_EQ(first.GetCounters().Builds, 1u);
	EXPECT_EQ(
		ReadChunk(LastChunks(), id, 1u),
		std::optional<std::vector<uint8>>(std::vector<uint8>(blob.rbegin(), blob.rend())))
		<< "Test.Blob ran: Data is the source reversed";
	EXPECT_EQ(first.FindStep(id)->Builder, FString(test_game::BlobBuilderName));

	CBuildService& same = MakeService(inMemory);
	ASSERT_EQ(same.EnsureNow(id), EEnsureResult::Ready);
	EXPECT_EQ(same.GetCounters().DdcHits, 1u) << "the same stamp keys alike";
	EXPECT_EQ(same.GetCounters().Builds, 0u);

	// The module rebuilt: its builder registers under another CodeStamp.
	const IAssetBuilder* builder = CBuilderRegistry::Get().Find(test_game::BlobBuilderName)->Builder;
	reflect::SRegisterContext context;
	context.Image = game.GetImage();
	context.CodeStamp = game.GetCodeStamp();
	context.ModuleName = test_game::ModuleName;
	context.CodeStamp.Bytes[0] ^= 0xFFu;
	ASSERT_TRUE(CBuilderRegistry::Get().Unregister(*builder));
	ASSERT_TRUE(CBuilderRegistry::Get().RegisterModule(*builder, context));
	CBuildService& rebuilt = MakeService(inMemory);
	ASSERT_EQ(rebuilt.EnsureNow(id), EEnsureResult::Ready);
	EXPECT_EQ(rebuilt.GetCounters().Builds, 1u) << "another stamp, another key (decision 55)";
	EXPECT_EQ(rebuilt.GetCounters().DdcHits, 0u);
	EXPECT_NE(rebuilt.GetLocations(id), first.GetLocations(id)) << "its record is another, under another key";

	// Back to the module's own stamp: its first key, a hit.
	context.CodeStamp = game.GetCodeStamp();
	ASSERT_TRUE(CBuilderRegistry::Get().Unregister(*builder));
	ASSERT_TRUE(CBuilderRegistry::Get().RegisterModule(*builder, context));
	CBuildService& again = MakeService(inMemory);
	ASSERT_EQ(again.EnsureNow(id), EEnsureResult::Ready);
	EXPECT_EQ(again.GetCounters().DdcHits, 1u);
	EXPECT_EQ(again.GetCounters().Builds, 0u);
	EXPECT_EQ(again.GetLocations(id), first.GetLocations(id));

	Services.clear();
	Chunks.clear();
	Registry->ShutDown();
	Registry.reset();
	game.Unload();
}

#endif

// ---------------- Crashed and failed steps ----------------

TEST_F(BuildServiceTest, AProcessKilledInsideABuilderLeavesTheStepCrashedUntilRetry)
{
	// A good output first, under the old source: the crash under the edited source must not bring it back (decision 54).
	WriteContent("Data/A.counting", "alpha");
	StartRegistry();
	{
		CBuildService& first = MakeService();
		ASSERT_EQ(first.EnsureNow(IdOf("/Project/Data/A.counting")), EEnsureResult::Ready);
		Services.clear();
	}
	Registry->ShutDown();
	Registry.reset();
	test::GCountingTestBuilder.ResetBuildCount();
	WriteContent("Data/A.counting", "alpha, edited");

	const std::vector<FString> arguments = {
		FString(test::ChildModeSwitch) + "build-service-crash", FString::FromPath(Tree->Tree.EngineDir()),
		FString::FromPath(Tree->Tree.EngineContent()), FString::FromPath(Tree->Tree.EngineConfig()),
		FString::FromPath(ProjectDir()), FString::FromPath(DdcDir), "/Project/Data/A.counting"
	};
	const test::SProcessResult child = test::RunProcess(platform::GetExecutablePath(), arguments);
	ASSERT_EQ(child.ExitCode, 7) << child.Errors.CStr();
	const std::vector<SCrashedBuildStep> crashed = CBuildJournal::ReadCrashedSteps(GetBuildJournalPath(ProjectDir()));
	ASSERT_EQ(crashed.size(), 1u);
	EXPECT_EQ(crashed[0].Step.Builder, FString("Test.Counting"));
	EXPECT_TRUE(crashed[0].StaticKey.has_value());

	StartRegistry();
	CBuildService& service = MakeService();
	const SAssetId64 a = IdOf("/Project/Data/A.counting");
	EXPECT_EQ(service.EnsureNow(a), EEnsureResult::Failed) << "Failed, not the last good output";
	EXPECT_TRUE(Failure(service, a).Contains("crashed")) << Failure(service, a).CStr();
	EXPECT_EQ(test::GCountingTestBuilder.GetBuildCount(), 0u) << "a crashed step is refused, not run";
	EXPECT_EQ(service.GetCounters().CrashedRefusals, 1u);
	EXPECT_FALSE(service.GetLocations(a).has_value()) << "the output from before the edit is not published";
	EXPECT_EQ(LastChunks().GetChunkCount(a), 0u);
	const std::vector<SBuildStepProblem> problems = service.GetProblems();
	ASSERT_EQ(problems.size(), 1u);
	EXPECT_EQ(problems[0].Status, EBuildStatus::Crashed);
	EXPECT_EQ(problems[0].Step, crashed[0].Step);
#if FRT_WITH_DEV_TOOLS
	EXPECT_EQ(
		DescribeProblems(service.GetBuildProblems()),
		FString(
			"error BUILD001 /Project/Data/A.counting []: it crashed its process when it last ran; skipped until it is "
			"retried or its source changes\n"));
#endif

#if FRT_WITH_DEV_TOOLS
	const uint64 ticket = service.Rebuild(a);
	EXPECT_TRUE(service.PumpUntil([&] { return service.GetRebuildResult(ticket).bDone; }, 30.0));
	EXPECT_EQ(DescribeProblems(service.GetRebuildResult(ticket).Problems), DescribeProblems(service.GetBuildProblems()))
		<< "a rebuild is no Retry, and says it in the same words";
	EXPECT_EQ(test::GCountingTestBuilder.GetBuildCount(), 0u);
#endif

	service.Retry(a);
#if FRT_WITH_DEV_TOOLS
	EXPECT_EQ(service.GetBuildProblems(), nullptr);
#endif
	EXPECT_EQ(service.EnsureNow(a), EEnsureResult::Ready) << Failure(service, a).CStr();
	EXPECT_EQ(test::GCountingTestBuilder.GetBuildCount(), 1u);
	EXPECT_EQ(ReadChunk(LastChunks(), a, 0u), std::optional<std::vector<uint8>>(ToBytes("counting:alpha, edited")));
	EXPECT_TRUE(service.GetProblems().empty());
	service.Quiesce();
	EXPECT_TRUE(CBuildJournal::ReadCrashedSteps(GetBuildJournalPath(ProjectDir())).empty())
		<< "its end cleared the crash";
}

TEST_F(BuildServiceTest, AFailedRebuildKeepsThePreviousLocationsInService)
{
	WriteContent("Data/U.upstream", "plain\n");
	StartRegistry();
	const SAssetId64 u = IdOf("/Project/Data/U.upstream");
	std::optional<std::vector<SDdcValueLocation>> good;
	hash::SContentHash goodStaticKey;
	{
		CBuildService& service = MakeService();
		ASSERT_EQ(service.EnsureNow(u), EEnsureResult::Ready) << Failure(service, u).CStr();
		good = service.GetLocations(u);
		goodStaticKey = ReadEntries(ProjectDir()).at(0).StaticKey;

		// Now it names an upstream no record has: the rebuild fails, the last good output stays.
		WriteContent("Data/U.upstream", "upstream 0123456789abcdef0123456789abcdef\n");
		Rescan("/Project/Data/U.upstream");
		EXPECT_EQ(service.EnsureNow(u), EEnsureResult::Ready) << "the last good output stays in service";
		EXPECT_FALSE(Failure(service, u).IsEmpty());
		EXPECT_EQ(service.GetLocations(u), good);
		EXPECT_EQ(ReadChunk(LastChunks(), u, 0u), std::optional<std::vector<uint8>>(ToBytes("upstream:plain\n")));
		const std::vector<SBuildStateEntry> entries = ReadEntries(ProjectDir());
		ASSERT_EQ(entries.size(), 1u);
		EXPECT_EQ(entries[0].Status, EBuildStatus::Failed);
		EXPECT_NE(entries[0].StaticKey, goodStaticKey) << "recorded under the key it failed with";
		EXPECT_EQ(std::optional<std::vector<SDdcValueLocation>>(entries[0].Locations), good);
		EXPECT_FALSE(entries[0].Diagnostics.empty());
		Services.clear();
	}

	// A new service keeps it so without building, until a Retry.
	test::GUpstreamTestBuilder.ResetBuildCount();
	CBuildService& next = MakeService();
	EXPECT_EQ(next.Ensure(u, EBuildPriority::Visible), EEnsureResult::Ready);
	EXPECT_FALSE(Failure(next, u).IsEmpty());
	EXPECT_EQ(next.GetLocations(u), good);
	EXPECT_EQ(test::GUpstreamTestBuilder.GetBuildCount(), 0u);
	ASSERT_EQ(next.GetProblems().size(), 1u);
	EXPECT_EQ(next.GetProblems()[0].Status, EBuildStatus::Failed);
	next.Retry(u);
	EXPECT_EQ(next.EnsureNow(u), EEnsureResult::Ready);
	EXPECT_EQ(test::GUpstreamTestBuilder.GetBuildCount(), 1u) << "a Retry builds it again (and it fails again)";
	EXPECT_EQ(next.GetLocations(u), good);
}

TEST_F(BuildServiceTest, AFailureCausedByAnUpstreamEndsWhenThatUpstreamAppears)
{
	// X needs Y, and Y needs an asset no record has. Y's builder fails and is recorded with an "Asset" input that holds
	// only while that asset is absent; X fails because its input failed, which is Y's failure and not recorded under X's
	// key. When the asset appears, both build without a Retry.
	constexpr FStringView lateGuid = "0123456789abcdef0123456789abcdef";
	WriteContent("Data/X.upstream", "placeholder");
	WriteContent("Data/Y.upstream", "placeholder");
	StartRegistry();
	const SGuid y = GuidOf("/Project/Data/Y.upstream");
	WriteContent("Data/X.upstream", FString::Format("upstream {}\n", y.ToString()).View());
	WriteContent("Data/Y.upstream", FString::Format("upstream {}\n", lateGuid).View());
	Rescan("/Project/Data");
	const SAssetId64 x = IdOf("/Project/Data/X.upstream");
	const SAssetId64 yId = IdOf("/Project/Data/Y.upstream");
	CBuildService& service = MakeService();

	EXPECT_EQ(service.EnsureNow(x), EEnsureResult::Failed);
	EXPECT_EQ(service.EnsureNow(yId), EEnsureResult::Failed);
	std::vector<SBuildStateEntry> entries = ReadEntries(ProjectDir());
	ASSERT_EQ(entries.size(), 1u) << "Y's failure only";
	EXPECT_EQ(entries[0].Status, EBuildStatus::Failed);
	EXPECT_EQ(std::optional<SBuildStepId>(entries[0].Step), service.FindStep(yId));
	ASSERT_EQ(entries[0].Inputs.size(), 1u);
	EXPECT_EQ(entries[0].Inputs[0].Kind, FString("Asset"));
	EXPECT_FALSE(entries[0].Inputs[0].Hash.IsValid());

	// Unchanged, Y's recorded failure holds (judged on the main thread): no build.
	test::GUpstreamTestBuilder.ResetBuildCount();
	WriteContent("Data/Unrelated.counting", "unrelated");
	Rescan("/Project/Data/Unrelated.counting");
	EXPECT_EQ(service.Ensure(yId, EBuildPriority::Visible), EEnsureResult::Failed);
	EXPECT_EQ(test::GUpstreamTestBuilder.GetBuildCount(), 0u);

	// The asset appears (its meta gives it that GUID).
	WriteContent("Data/Late.counting", "late");
	WriteContent("Data/Late.counting.meta", FString::Format("FormatVersion: 1\nGuid: {}\n", lateGuid).View());
	Rescan("/Project/Data");
	EXPECT_EQ(service.EnsureNow(x), EEnsureResult::Ready) << Failure(service, x).CStr();
	EXPECT_EQ(service.EnsureNow(yId), EEnsureResult::Ready) << Failure(service, yId).CStr();
	EXPECT_TRUE(service.GetProblems().empty());
}

// ---------------- What the editor asks for: rebuilds, the problem list, unsaved edits ----------------

#if FRT_WITH_DEV_TOOLS
void RunEdit (CBuildService& Service, SAssetId64 Id, FStringView Yaml, uint64 Revision)
{
	reflect::CDataTree tree;
	EXPECT_TRUE(reflect::ParseYaml(Yaml, tree));
	Service.RunTransient(Id, DocumentSnapshot_D::FromTree(tree), Revision);
}

bool PumpUntilIdle (CBuildService& Service)
{
	return Service.PumpUntil([&Service] { return Service.IsIdle(); }, 30.0);
}

RebuildResult_D RebuildNow (CBuildService& Service, SAssetId64 Id)
{
	const uint64 ticket = Service.Rebuild(Id);
	EXPECT_NE(ticket, 0u);
	EXPECT_FALSE(Service.GetRebuildResult(ticket).bDone) << "its builder runs on a worker";
	EXPECT_TRUE(Service.PumpUntil([&] { return Service.GetRebuildResult(ticket).bDone; }, 30.0));
	return Service.GetRebuildResult(ticket);
}

// Decision 19. A rebuild runs the builder once, over a current output that BuildState or the DDC alone names, says how long
// that took, and leaves no trace of itself.
// Fails when: a current output answers the rebuild (no build), or the same bytes are stored or recorded again.
TEST_F(BuildServiceTest, ARebuildThatGivesTheSameBytesSaysSoAndStoresNothing)
{
	WriteContent("Data/A.counting", "alpha");
	StartRegistry();
	const SAssetId64 a = IdOf("/Project/Data/A.counting");
	CBuildService& service = MakeService();
	ASSERT_EQ(service.EnsureNow(a), EEnsureResult::Ready);
	const std::optional<std::vector<SDdcValueLocation>> locations = service.GetLocations(a);
	const std::vector<uint8> log = ReadBytes(GetBuildStatePath(ProjectDir()));
	test::GCountingTestBuilder.ResetBuildCount();
	service.ResetCounters();
	Ddc.ResetCounters();
	ResetHeld();
	service.SetReadSourceHookForTest(&HoldInsideTheBuilder);
	const RebuildResult_D result = RebuildNow(service, a);
	service.SetReadSourceHookForTest(nullptr);
	EXPECT_TRUE(result.bIdentical);
	EXPECT_TRUE(result.Problems.empty());
	EXPECT_GE(result.Milliseconds, HoldMilliseconds - 20u) << "the time in the builder";
	EXPECT_LT(result.Milliseconds, 30000u);
	EXPECT_EQ(test::GCountingTestBuilder.GetBuildCount(), 1u);
	EXPECT_EQ(service.GetCounters().Builds, 1u);
	EXPECT_EQ(service.GetCounters().VerifyChecks, 1u);
	EXPECT_EQ(service.GetCounters().VerifyMismatches, 0u);
	EXPECT_EQ(service.GetCounters().StateAppends, 0u);
	const SDdcCounters ddc = Ddc.GetCounters();
	EXPECT_EQ(ddc.RecordWrites + ddc.ValueWrites + ddc.ManifestWrites, 0u);
	EXPECT_EQ(ReadBytes(GetBuildStatePath(ProjectDir())), log);
	EXPECT_EQ(service.GetLocations(a), locations);
	service.DrainChanged([] (SAssetId64) { ADD_FAILURE() << "nothing changed for the manager"; });
	EXPECT_EQ(service.Ensure(a, EBuildPriority::Visible), EEnsureResult::Ready);

	// The DDC alone has the output.
	SServiceOptions inMemory;
	inMemory.bState = false;
	CBuildService& other = MakeService(inMemory);
	const RebuildResult_D second = RebuildNow(other, a);
	EXPECT_TRUE(second.bIdentical);
	EXPECT_TRUE(second.Problems.empty());
	EXPECT_EQ(test::GCountingTestBuilder.GetBuildCount(), 2u);
	EXPECT_EQ(Ddc.GetCounters().RecordWrites, 0u);
}

// Decision 19. Other bytes are BUILD002, and they are what is stored and served from then on, here and at the next start. What
// reads the output builds again over them, and so does what reads that: the manager is told of each.
// Fails when: the stored bytes keep their place, the mismatch is not reported, or a reader waits for a registry commit.
TEST_F(BuildServiceTest, ARebuildThatGivesOtherBytesReportsBuild002AndItsBytesAreServed)
{
	constexpr FStringView noiseGuid = "11111111111111111111111111111111";
	constexpr FStringView readerGuid = "22222222222222222222222222222222";
	WriteContent("Data/N.nondet", "noise");
	WriteMeta("Data/N.nondet", noiseGuid);
	WriteContent("Data/U.upstream", FString::Format("upstream {}\n", noiseGuid).View());
	WriteMeta("Data/U.upstream", readerGuid);
	WriteContent("Data/V.upstream", FString::Format("upstream {}\n", readerGuid).View());
	WriteContent("Data/Other.counting", "reads nothing of it");
	StartRegistry();
	const SAssetId64 n = IdOf("/Project/Data/N.nondet");
	const SAssetId64 u = IdOf("/Project/Data/U.upstream");
	const SAssetId64 v = IdOf("/Project/Data/V.upstream");
	std::optional<std::vector<uint8>> rebuilt;
	{
		CBuildService& service = MakeService();
		for (const SAssetId64 id : { v, u, n, IdOf("/Project/Data/Other.counting") })
		{
			ASSERT_EQ(service.EnsureNow(id), EEnsureResult::Ready) << Failure(service, id).CStr();
		}
		const std::optional<std::vector<uint8>> stored = ReadChunk(LastChunks(), n, 0u);
		const std::optional<std::vector<uint8>> storedReader = ReadChunk(LastChunks(), u, 0u);
		const std::optional<std::vector<uint8>> storedNext = ReadChunk(LastChunks(), v, 0u);
		ASSERT_TRUE(stored.has_value());
		service.ResetCounters();
		const RebuildResult_D result = RebuildNow(service, n);
		EXPECT_FALSE(result.bIdentical);
		ASSERT_EQ(result.Problems.size(), 1u);
		EXPECT_EQ(result.Problems[0].Code, kBuild002);
		EXPECT_EQ(result.Problems[0].Severity, ESeverity::Error);
		EXPECT_EQ(result.Problems[0].Subject, FString("/Project/Data/N.nondet"));
		EXPECT_EQ(
			result.Problems[0].Message,
			FString("a second build of the same inputs gave other bytes, which are stored now: the "
				"Test.Nondeterministic builder is not deterministic"));
		EXPECT_EQ(service.GetCounters().VerifyMismatches, 1u);
		EXPECT_EQ(service.GetBuildProblems(), nullptr) << "it did not fail";

		std::set<SAssetId64> changed;
		service.DrainChanged([&changed] (SAssetId64 Id) { changed.insert(Id); });
		EXPECT_EQ(changed, std::set<SAssetId64>({ n, u, v })) << "the manager loads them again";
		EXPECT_EQ(service.Ensure(n, EBuildPriority::Visible), EEnsureResult::Ready);
		EXPECT_EQ(service.GetCounters().Builds, 1u);
		rebuilt = ReadChunk(LastChunks(), n, 0u);
		ASSERT_TRUE(rebuilt.has_value());
		EXPECT_NE(rebuilt, stored);

		EXPECT_EQ(service.EnsureNow(v), EEnsureResult::Ready) << Failure(service, v).CStr();
		EXPECT_NE(ReadChunk(LastChunks(), v, 0u), storedNext);
		EXPECT_EQ(service.EnsureNow(u), EEnsureResult::Ready) << Failure(service, u).CStr();
		EXPECT_NE(ReadChunk(LastChunks(), u, 0u), storedReader) << "it holds the new output's hash";
		Services.clear();
	}
	CBuildService& next = MakeService();
	EXPECT_EQ(next.Ensure(n, EBuildPriority::Visible), EEnsureResult::Ready);
	EXPECT_EQ(ReadChunk(LastChunks(), n, 0u), rebuilt);
}

// A build that read the old output before the rebuild stored another one, and ends after it, is no answer: its asset is built
// over the new one.
// Fails when: the reader's request, open while the rebuild ends, settles on what it read.
TEST_F(BuildServiceTest, AReaderThatRunsBesideTheRebuildOfItsInputIsBuiltOverTheNewOutput)
{
	constexpr FStringView noiseGuid = "11111111111111111111111111111111";
	WriteContent("Data/N.nondet", "noise");
	WriteMeta("Data/N.nondet", noiseGuid);
	WriteContent("Data/R.report", FString::Format("upstream {}\nhold\n", noiseGuid).View());
	StartRegistry();
	const SAssetId64 n = IdOf("/Project/Data/N.nondet");
	const SAssetId64 r = IdOf("/Project/Data/R.report");
	CBuildService& service = MakeService();
	ASSERT_EQ(service.EnsureNow(n), EEnsureResult::Ready);
	ResetHeld();
	GReleaseHeld.store(false, std::memory_order_release);
	EXPECT_EQ(service.Ensure(r, EBuildPriority::Visible), EEnsureResult::Building);
	EXPECT_TRUE(service.PumpUntil([] { return GHeldEntered.load(std::memory_order_acquire) > 0u; }, 30.0))
		<< "it has read the old output";
	EXPECT_FALSE(RebuildNow(service, n).bIdentical);
	GReleaseHeld.store(true, std::memory_order_release);
	EXPECT_EQ(service.EnsureNow(r), EEnsureResult::Ready) << Failure(service, r).CStr();
	EXPECT_EQ(service.EnsureNow(n), EEnsureResult::Ready);
	const std::optional<std::vector<uint8>> output = ReadChunk(LastChunks(), n, 0u);
	ASSERT_TRUE(output.has_value());
	std::vector<uint8> expected = ToBytes(FString::Format("report:upstream {}\nhold\n", noiseGuid).View());
	const hash::SContentHash hash = hash::HashContent(*output);
	expected.insert(expected.end(), std::begin(hash.Bytes), std::end(hash.Bytes));
	EXPECT_EQ(ReadChunk(LastChunks(), r, 0u), std::optional<std::vector<uint8>>(expected));
}

// Two files with the same bytes have one key and one stored output, which a rebuild of either replaces: the other serves it
// too, from where it is stored now.
// Fails when: the other asset goes on naming the place of the old output, where its next read finds other bytes.
TEST_F(BuildServiceTest, ARebuildReplacesTheOutputOfEveryAssetThatHasItsKey)
{
	WriteContent("Data/One.nondet", "the same noise");
	WriteContent("Data/Two.nondet", "the same noise");
	StartRegistry();
	const SAssetId64 one = IdOf("/Project/Data/One.nondet");
	const SAssetId64 two = IdOf("/Project/Data/Two.nondet");
	{
		CBuildService& service = MakeService();
		ASSERT_EQ(service.EnsureNow(one), EEnsureResult::Ready);
		ASSERT_EQ(service.EnsureNow(two), EEnsureResult::Ready);
		ASSERT_EQ(service.GetLocations(one), service.GetLocations(two)) << "the premise";
		EXPECT_FALSE(RebuildNow(service, one).bIdentical);
		std::set<SAssetId64> changed;
		service.DrainChanged([&changed] (SAssetId64 Id) { changed.insert(Id); });
		EXPECT_EQ(changed, std::set<SAssetId64>({ one, two }));
		EXPECT_EQ(service.Ensure(one, EBuildPriority::Visible), EEnsureResult::Ready);
		EXPECT_EQ(service.Ensure(two, EBuildPriority::Visible), EEnsureResult::Ready);
		EXPECT_EQ(service.GetLocations(two), service.GetLocations(one));
		Services.clear();
	}
	CBuildService& next = MakeService();
	EXPECT_EQ(next.Ensure(one, EBuildPriority::Visible), EEnsureResult::Ready);
	EXPECT_EQ(next.Ensure(two, EBuildPriority::Visible), EEnsureResult::Ready);
	EXPECT_EQ(next.GetLocations(two), next.GetLocations(one));
	EXPECT_EQ(next.GetCounters().Builds, 0u);
}

// A rebuild that fails says why to who asked, and what is stored, served and recorded stays: the output is still the one of
// its inputs. A rebuild of a step whose failure is recorded that builds now ends that failure.
// Fails when: the failure is recorded, listed or served, or a recorded failure answers the rebuild.
TEST_F(BuildServiceTest, ARebuildThatFailsChangesNothingAndOneThatBuildsEndsARecordedFailure)
{
	WriteContent("Data/F.flaky", "phi");
	WriteContent("Data/G.flaky", "gamma");
	StartRegistry();
	CBuildService& service = MakeService();
	const SAssetId64 f = IdOf("/Project/Data/F.flaky");
	const SAssetId64 g = IdOf("/Project/Data/G.flaky");
	ASSERT_EQ(service.EnsureNow(f), EEnsureResult::Ready);
	GFlakyFails.store(true);
	ASSERT_EQ(service.EnsureNow(g), EEnsureResult::Failed);
	const std::vector<uint8> log = ReadBytes(GetBuildStatePath(ProjectDir()));
	const std::shared_ptr<const std::vector<SDiagnostic>> listed = service.GetBuildProblems();
	const RebuildResult_D failed = RebuildNow(service, f);
	GFlakyFails.store(false);
	EXPECT_FALSE(failed.bIdentical);
	ASSERT_EQ(failed.Problems.size(), 1u) << "without \"the Test.Flaky builder failed\", which says less";
	EXPECT_EQ(failed.Problems[0].Subject, FString("/Project/Data/F.flaky"));
	EXPECT_EQ(failed.Problems[0].Message, FString("Test.Flaky: asked to fail (GFlakyFails)"));
	EXPECT_EQ(ReadBytes(GetBuildStatePath(ProjectDir())), log);
	EXPECT_EQ(service.GetBuildProblems(), listed);
	EXPECT_EQ(service.Ensure(f, EBuildPriority::Visible), EEnsureResult::Ready);
	EXPECT_TRUE(Failure(service, f).IsEmpty()) << Failure(service, f).CStr();
	service.DrainChanged([] (SAssetId64) { ADD_FAILURE() << "nothing changed for the manager"; });

	const RebuildResult_D built = RebuildNow(service, g);
	EXPECT_TRUE(built.Problems.empty());
	EXPECT_FALSE(built.bIdentical) << "there was no output to compare with";
	EXPECT_EQ(service.GetBuildProblems(), nullptr);
	std::set<SAssetId64> changed;
	service.DrainChanged([&changed] (SAssetId64 Id) { changed.insert(Id); });
	EXPECT_EQ(changed, std::set<SAssetId64>({ g }));
	EXPECT_EQ(service.Ensure(g, EBuildPriority::Visible), EEnsureResult::Ready);
	EXPECT_EQ(ReadChunk(LastChunks(), g, 0u), std::optional<std::vector<uint8>>(ToBytes("flaky:gamma")));

	// The DDC alone has the output: the failure is not taken for the asset's own.
	SServiceOptions inMemory;
	inMemory.bState = false;
	CBuildService& other = MakeService(inMemory);
	GFlakyFails.store(true);
	const RebuildResult_D second = RebuildNow(other, f);
	GFlakyFails.store(false);
	EXPECT_EQ(second.Problems.size(), 1u);
	EXPECT_EQ(other.GetBuildProblems(), nullptr);
	EXPECT_EQ(other.EnsureNow(f), EEnsureResult::Ready);
	EXPECT_TRUE(Failure(other, f).IsEmpty()) << Failure(other, f).CStr();
}

// Decision 19. A file that the builder reads, saved while the rebuild runs, makes the output the next version of the asset and
// no mismatch: it is stored without a BUILD002, and it is what a load gets.
// Fails when: the bytes are compared whatever they were made of.
TEST_F(BuildServiceTest, ARebuildOverAnInputSavedMeanwhileIsTheNextVersionAndNoMismatch)
{
	WriteContent("Data/R.report", "read /Project/Data/R.side\n");
	WriteContent("Data/R.side", "one");
	StartRegistry();
	const SAssetId64 r = IdOf("/Project/Data/R.report");
	CBuildService& service = MakeService();
	ASSERT_EQ(service.EnsureNow(r), EEnsureResult::Ready);
	ResetHeld();
	GReleaseHeld.store(false, std::memory_order_release);
	service.SetReadSourceHookForTest(&HoldUntilReleased);
	const uint64 ticket = service.Rebuild(r);
	EXPECT_NE(ticket, 0u);
	EXPECT_TRUE(WaitUntilHeld()) << "it judged the stored output, and has not read the file yet";
	WriteContent("Data/R.side", "two, saved meanwhile");
	GReleaseHeld.store(true, std::memory_order_release);
	ASSERT_TRUE(service.PumpUntil([&] { return service.GetRebuildResult(ticket).bDone; }, 30.0));
	service.SetReadSourceHookForTest(nullptr);
	const RebuildResult_D result = service.GetRebuildResult(ticket);
	EXPECT_FALSE(result.bIdentical);
	EXPECT_TRUE(result.Problems.empty());
	EXPECT_EQ(service.GetCounters().VerifyMismatches, 0u);
	Rescan("/Project/Data/R.side");
	EXPECT_EQ(service.EnsureNow(r), EEnsureResult::Ready);
	EXPECT_EQ(
		ReadChunk(LastChunks(), r, 0u),
		std::optional<std::vector<uint8>>(ToBytes("report:read /Project/Data/R.side\ntwo, saved meanwhile")));
}

// Nothing starts for an id without a build, and after Quiesce; an open rebuild ends with Quiesce, which waits for no worker to
// take it. An output that is kept in memory has nothing stored to compare with, and the result says that.
// Fails when: Quiesce leaves the rebuild's request open (it waits for the busy workers), or the CRLF source's rebuild stores.
TEST_F(BuildServiceTest, ARebuildThatCannotRunOrCompareSaysSo)
{
	WriteContent("Data/A.counting", "alpha");
	WriteContent("Data/C.counting.yml", "Value: 1\r\n");
	StartRegistry();
	CBuildService& service = MakeService();
	const SAssetId64 a = IdOf("/Project/Data/A.counting");
	ASSERT_EQ(service.EnsureNow(a), EEnsureResult::Ready);
	EXPECT_EQ(service.Rebuild(SAssetId64 { 0x1234u }), 0u);
	EXPECT_FALSE(service.GetRebuildResult(0u).bDone);
	EXPECT_FALSE(service.GetRebuildResult(77u).bDone);
	EXPECT_TRUE(service.GetRebuildResult(77u).bUnknown);

	const RebuildResult_D inMemory = RebuildNow(service, IdOf("/Project/Data/C.counting.yml"));
	EXPECT_FALSE(inMemory.bIdentical);
	ASSERT_EQ(inMemory.Problems.size(), 1u);
	EXPECT_TRUE(inMemory.Problems[0].Message.Contains("nothing of it is stored to compare a rebuild with: VCS001"))
		<< inMemory.Problems[0].Message.CStr();

	test::CBusyWorkers busy(*Pool);
	ASSERT_TRUE(busy.WaitUntilBusy());
	const uint64 open = service.Rebuild(a);
	ASSERT_NE(open, 0u);
	service.Tick(EPumpScope::Frame);
	EXPECT_TRUE(busy.IsStillBusyAfter([&] { service.Quiesce(); })) << "Quiesce waited for a worker to take the rebuild";
	busy.LetGo();
	const RebuildResult_D cancelled = service.GetRebuildResult(open);
	EXPECT_TRUE(cancelled.bDone);
	EXPECT_FALSE(cancelled.bIdentical);
	ASSERT_EQ(cancelled.Problems.size(), 1u);
	EXPECT_EQ(cancelled.Problems[0].Message, FString("cancelled"));
	EXPECT_EQ(service.Rebuild(a), 0u);
}

// Who asked for a rebuild may read its result after many others have ended: none is forgotten before that.
// Fails when: the results are counted without regard to who has read them.
TEST_F(BuildServiceTest, TheResultOfARebuildIsKeptUntilItWasRead)
{
	WriteContent("Data/A.counting", "alpha");
	StartRegistry();
	CBuildService& service = MakeService();
	const SAssetId64 a = IdOf("/Project/Data/A.counting");
	ASSERT_EQ(service.EnsureNow(a), EEnsureResult::Ready);
	std::vector<uint64> tickets;
	for (uint32 i = 0u; i < 200u; ++i)
	{
		tickets.push_back(service.Rebuild(a));
		ASSERT_NE(tickets.back(), 0u);
	}
	ASSERT_TRUE(PumpUntilIdle(service));
	EXPECT_EQ(
		std::ranges::count_if(tickets, [&] (uint64 Ticket) { return service.GetRebuildResult(Ticket).bIdentical; }),
		static_cast<ptrdiff_t>(tickets.size()));

	// Once read it goes soon, and so does one that nobody reads when more than a thousand of them are left.
	EXPECT_TRUE(RebuildNow(service, a).bIdentical);
	EXPECT_TRUE(service.GetRebuildResult(tickets.front()).bUnknown);
	EXPECT_TRUE(service.GetRebuildResult(tickets.back()).bDone);
	const uint64 unread = service.Rebuild(a);
	EXPECT_FALSE(service.GetRebuildResult(unread).bUnknown) << "it is not done yet";
	for (uint32 i = 0u; i < 1024u; ++i)
	{
		(void)service.Rebuild(a);
	}
	ASSERT_TRUE(PumpUntilIdle(service));
	EXPECT_TRUE(service.GetRebuildResult(unread).bUnknown);
	EXPECT_TRUE(service.GetRebuildResult(unread + 1u).bDone);
}

// Decision 27. What a builder reported is listed with its asset, code, field and severity, the errors first, from the failure
// to the next good build, in this service and in the next one, which builds nothing for it; a registry commit that changes
// nothing of it hands out the same list, and an edit of the source ends it before anything is built.
// Fails when: the failure is forgotten with the service, the edit leaves it listed, or a warning stands before the reason.
TEST_F(BuildServiceTest, AFailedBuildIsListedWithWhatItsBuilderReportedForAsLongAsItFails)
{
	WriteContent(
		"Data/Скеля.report",
		"info MESH003 Bounds: large\nwarning MESH002 Uv: stretched\nerror MESH009 Scale.X: must not be 0\n"
		"error: no code, no field\nfail\n");
	WriteContent("Data/A.counting", "alpha");
	StartRegistry();
	const SAssetId64 rock = IdOf("/Project/Data/Скеля.report");
	const FString expected(
		"error  /Project/Data/Скеля.report []: no code, no field\n"
		"error MESH009 /Project/Data/Скеля.report [Scale.X]: must not be 0\n"
		"warning MESH002 /Project/Data/Скеля.report [Uv]: stretched\n"
		"info MESH003 /Project/Data/Скеля.report [Bounds]: large\n");
	{
		CBuildService& service = MakeService();
		EXPECT_EQ(service.GetBuildProblems(), nullptr);
		ASSERT_EQ(service.EnsureNow(rock), EEnsureResult::Failed);
		ASSERT_EQ(service.EnsureNow(IdOf("/Project/Data/A.counting")), EEnsureResult::Ready);
		const std::shared_ptr<const std::vector<SDiagnostic>> problems = service.GetBuildProblems();
		EXPECT_EQ(DescribeProblems(problems), expected);
		EXPECT_EQ(service.GetBuildProblems(), problems);
		const RebuildResult_D rebuilt = RebuildNow(service, rock);
		EXPECT_EQ(
			DescribeProblems(rebuilt.Problems),
			FString("error MESH009 /Project/Data/Скеля.report [Scale.X]: must not be 0\n"
				"error  /Project/Data/Скеля.report []: no code, no field\n"
				"warning MESH002 /Project/Data/Скеля.report [Uv]: stretched\n"
				"info MESH003 /Project/Data/Скеля.report [Bounds]: large\n"));
		WriteContent("Data/Other.counting", "a registry commit");
		Rescan("/Project/Data/Other.counting");
		EXPECT_EQ(service.GetBuildProblems(), problems) << "the same list, not an equal one";
		Services.clear();
	}
	gReportTestBuilder.ResetBuildCount();
	CBuildService& next = MakeService();
	EXPECT_EQ(DescribeProblems(next.GetBuildProblems()), expected);
	EXPECT_EQ(gReportTestBuilder.GetBuildCount(), 0u);

	WriteContent("Data/Скеля.report", "error MESH001 Scale.X: reported, but it builds\n");
	Rescan("/Project/Data/Скеля.report");
	EXPECT_EQ(next.GetBuildProblems(), nullptr) << "another file";
	ASSERT_EQ(next.EnsureNow(rock), EEnsureResult::Ready) << Failure(next, rock).CStr();
	EXPECT_EQ(next.GetBuildProblems(), nullptr) << "it built";
}

// Decision 27. The folder's `Validation:` gives the severity, also one written after the failure, with no build and as the
// registry read it (the list reads no file); none lowers IMP012.
// Fails when: the builder's severity is listed as it is, the list reads the rule file, or IMP012 follows it.
TEST_F(BuildServiceTest, TheSeverityOfABuildProblemIsTheOneItsFolderGives)
{
	WriteContent("Data/R.report", "error MESH001 Scale: must not be 0\nerror IMP012 : outside every mount\nfail\n");
	StartRegistry();
	CBuildService& service = MakeService();
	ASSERT_EQ(service.EnsureNow(IdOf("/Project/Data/R.report")), EEnsureResult::Failed);
	EXPECT_EQ(
		DescribeProblems(service.GetBuildProblems()),
		FString("error IMP012 /Project/Data/R.report []: outside every mount\n"
			"error MESH001 /Project/Data/R.report [Scale]: must not be 0\n"));
	gReportTestBuilder.ResetBuildCount();
	const FString before = DescribeProblems(service.GetBuildProblems());
	WriteContent("Data/Assets.yml", "FormatVersion: 1\nValidation: { MESH001: Warning, IMP012: Info }\n");
	WriteContent("Elsewhere/O.counting", "a registry commit that has not seen the rules");
	Rescan("/Project/Elsewhere");
	EXPECT_EQ(DescribeProblems(service.GetBuildProblems()), before);
	Rescan("/Project/Data");
	EXPECT_EQ(
		DescribeProblems(service.GetBuildProblems()),
		FString("error IMP012 /Project/Data/R.report []: outside every mount\n"
			"warning MESH001 /Project/Data/R.report [Scale]: must not be 0\n"));
	EXPECT_EQ(gReportTestBuilder.GetBuildCount(), 0u);
}

// Decision 27. A build that fails because an input failed is a problem of its own asset, which names the other by its path and
// ends with it; a file the build read that appears ends the failure, and so does the asset that an absent one was.
// Fails when: only recorded failures are listed (X's is not), or X outlives Y's failure.
TEST_F(BuildServiceTest, ABuildProblemEndsWithTheInputThatCausedIt)
{
	constexpr FStringView lateGuid = "0123456789abcdef0123456789abcdef";
	WriteContent("Data/X.upstream", "placeholder");
	WriteContent("Data/Y.upstream", FString::Format("upstream {}\n", lateGuid).View());
	WriteContent("Data/R.report", "read /Project/Data/R.side\nerror: it needs R.side\nfail\n");
	StartRegistry();
	WriteContent(
		"Data/X.upstream", FString::Format("upstream {}\n", GuidOf("/Project/Data/Y.upstream").ToString()).View());
	Rescan("/Project/Data/X.upstream");
	CBuildService& service = MakeService();
	EXPECT_EQ(service.EnsureNow(IdOf("/Project/Data/X.upstream")), EEnsureResult::Failed);
	EXPECT_EQ(service.EnsureNow(IdOf("/Project/Data/R.report")), EEnsureResult::Failed);
	const FString read = "error  /Project/Data/R.report []: it needs R.side\n";
	const FString upstream = FString::Format(
		"error  /Project/Data/Y.upstream []: Test.Upstream: the upstream {} has no Header value\n", lateGuid);
	const FString needing = "error BUILD001 /Project/Data/X.upstream []: its input '/Project/Data/Y.upstream' failed\n";
	EXPECT_EQ(DescribeProblems(service.GetBuildProblems()), read + needing + upstream);

	WriteContent("Data/Unrelated.counting", "a registry commit");
	Rescan("/Project/Data/Unrelated.counting");
	EXPECT_EQ(DescribeProblems(service.GetBuildProblems()), read + needing + upstream);

	WriteContent("Data/R.side", "there");
	Rescan("/Project/Data");
	EXPECT_EQ(DescribeProblems(service.GetBuildProblems()), needing + upstream);

	WriteContent("Data/Late.counting", "late");
	WriteContent("Data/Late.counting.meta", FString::Format("FormatVersion: 1\nGuid: {}\n", lateGuid).View());
	Rescan("/Project/Data");
	EXPECT_EQ(DescribeProblems(service.GetBuildProblems()), FString());
	EXPECT_EQ(service.EnsureNow(IdOf("/Project/Data/X.upstream")), EEnsureResult::Ready);
	EXPECT_EQ(service.EnsureNow(IdOf("/Project/Data/R.report")), EEnsureResult::Failed) << "it fails whatever it reads";
	EXPECT_EQ(DescribeProblems(service.GetBuildProblems()), read);
}

// Decision 27. An asset that fails because an input of its input does is a problem for as long as that one is, and so is the
// input between them, which nobody loaded: a registry commit that changes none of the three changes nothing.
// Fails when: the step that the scheduler failed in turn is not known, so nothing says that its reader fails still.
TEST_F(BuildServiceTest, AChainOfFailedInputsIsListedUntilItsEndIsMended)
{
	constexpr FStringView baseGuid = "11111111111111111111111111111111";
	constexpr FStringView middleGuid = "22222222222222222222222222222222";
	WriteContent("Data/Base.report", "error MESH001 Scale.X: must not be 0\nfail\n");
	WriteMeta("Data/Base.report", baseGuid);
	WriteContent("Data/Middle.upstream", FString::Format("upstream {}\n", baseGuid).View());
	WriteMeta("Data/Middle.upstream", middleGuid);
	WriteContent("Data/Top.upstream", FString::Format("upstream {}\n", middleGuid).View());
	StartRegistry();
	CBuildService& service = MakeService();
	const SAssetId64 top = IdOf("/Project/Data/Top.upstream");
	EXPECT_EQ(service.EnsureNow(top), EEnsureResult::Failed);
	const FString expected(
		"error MESH001 /Project/Data/Base.report [Scale.X]: must not be 0\n"
		"error BUILD001 /Project/Data/Middle.upstream []: its input '/Project/Data/Base.report' failed\n"
		"error BUILD001 /Project/Data/Top.upstream []: its input '/Project/Data/Middle.upstream' failed\n");
	EXPECT_EQ(DescribeProblems(service.GetBuildProblems()), expected);
	WriteContent("Data/Other.counting", "a registry commit");
	Rescan("/Project/Data/Other.counting");
	EXPECT_EQ(DescribeProblems(service.GetBuildProblems()), expected);

	WriteContent("Data/Base.report", "info: mended\n");
	Rescan("/Project/Data/Base.report");
	EXPECT_EQ(service.GetBuildProblems(), nullptr) << DescribeProblems(service.GetBuildProblems()).CStr();
	EXPECT_EQ(service.EnsureNow(top), EEnsureResult::Ready) << Failure(service, top).CStr();
	EXPECT_EQ(service.GetBuildProblems(), nullptr);
}

// Decision 27. A problem stands at the asset that it is about: what an input reported, a field of that input, is no problem of
// the asset that needs it, whether a load, an unsaved edit or a rebuild asked.
// Fails when: the lines of all the inputs are given to the asset that was asked for.
TEST_F(BuildServiceTest, WhatAnInputReportedIsAProblemOfThatInput)
{
	constexpr FStringView baseGuid = "11111111111111111111111111111111";
	constexpr FStringView middleGuid = "22222222222222222222222222222222";
	WriteContent("Data/Base.report", "error MESH001 Scale.X: must not be 0\nfail\n");
	WriteMeta("Data/Base.report", baseGuid);
	WriteContent("Data/Middle.upstream", FString::Format("upstream {}\n", baseGuid).View());
	WriteMeta("Data/Middle.upstream", middleGuid);
	WriteContent("Data/D.tdoc", "Value: 0\n");
	WriteContent("Data/U.upstream", FString::Format("upstream {}\n", middleGuid).View());
	StartRegistry();
	CBuildService& service = MakeService();
	const SAssetId64 d = IdOf("/Project/Data/D.tdoc");
	const SAssetId64 u = IdOf("/Project/Data/U.upstream");
	const FString base = "error MESH001 /Project/Data/Base.report [Scale.X]: must not be 0\n";
	const FString middle =
		"error BUILD001 /Project/Data/Middle.upstream []: its input '/Project/Data/Base.report' failed\n";
	const FString reader =
		"error BUILD001 /Project/Data/U.upstream []: its input '/Project/Data/Middle.upstream' failed\n";
	const FString editOnBase = "error BUILD001 /Project/Data/D.tdoc []: its input '/Project/Data/Base.report' failed\n";

	RunEdit(service, d, FString::Format("Upstream: {}\n", baseGuid).View(), 1u);
	ASSERT_TRUE(PumpUntilIdle(service));
	EXPECT_EQ(DescribeProblems(service.GetTransientStatus(d).Problems), editOnBase + base);
	EXPECT_EQ(DescribeProblems(service.GetBuildProblems()), base + editOnBase);

	EXPECT_EQ(service.EnsureNow(IdOf("/Project/Data/Middle.upstream")), EEnsureResult::Failed);
	EXPECT_EQ(service.EnsureNow(u), EEnsureResult::Failed);
	EXPECT_EQ(DescribeProblems(RebuildNow(service, u).Problems), reader + middle + base);
	EXPECT_EQ(DescribeProblems(service.GetBuildProblems()), base + editOnBase + middle + reader);
}

// Decision 27. A failure over what another asset gave stands while that output is the same, however often that asset is built,
// and ends when a rebuild gives another one; the list says so without a registry commit or a build of the failed asset.
// Fails when: only the failures' own changes make the list anew.
TEST_F(BuildServiceTest, TheProblemOfAReaderFollowsTheOutputThatItRead)
{
	constexpr FStringView baseGuid = "11111111111111111111111111111111";
	constexpr FStringView noiseGuid = "22222222222222222222222222222222";
	WriteContent("Data/Base.report", "# one\ninfo: the output\n");
	WriteMeta("Data/Base.report", baseGuid);
	WriteContent("Data/Noise.nondet", "noise");
	WriteMeta("Data/Noise.nondet", noiseGuid);
	WriteContent("Data/A.report", FString::Format("upstream {}\nerror: the base is bad\nfail\n", baseGuid).View());
	WriteContent("Data/B.report", FString::Format("upstream {}\nerror: the noise is bad\nfail\n", noiseGuid).View());
	StartRegistry();
	CBuildService& service = MakeService();
	const SAssetId64 base = IdOf("/Project/Data/Base.report");
	const SAssetId64 noise = IdOf("/Project/Data/Noise.nondet");
	const SAssetId64 b = IdOf("/Project/Data/B.report");
	EXPECT_EQ(service.EnsureNow(IdOf("/Project/Data/A.report")), EEnsureResult::Failed);
	EXPECT_EQ(service.EnsureNow(b), EEnsureResult::Failed);
	ASSERT_EQ(service.EnsureNow(noise), EEnsureResult::Ready) << Failure(service, noise).CStr();
	const FString ofA = "error  /Project/Data/A.report []: the base is bad\n";
	const FString ofB = "error  /Project/Data/B.report []: the noise is bad\n";
	EXPECT_EQ(DescribeProblems(service.GetBuildProblems()), ofA + ofB);

	WriteContent("Data/Base.report", "# two\ninfo: the output\n");
	Rescan("/Project/Data/Base.report");
	EXPECT_EQ(DescribeProblems(service.GetBuildProblems()), ofB) << "the base may give another output now";
	ASSERT_EQ(service.EnsureNow(base), EEnsureResult::Ready) << Failure(service, base).CStr();
	EXPECT_EQ(DescribeProblems(service.GetBuildProblems()), ofA + ofB) << "it gives the same";

	EXPECT_FALSE(RebuildNow(service, noise).bIdentical);
	EXPECT_EQ(DescribeProblems(service.GetBuildProblems()), ofA);
	EXPECT_EQ(service.EnsureNow(b), EEnsureResult::Failed) << "it fails whatever it reads";
	EXPECT_EQ(DescribeProblems(service.GetBuildProblems()), ofA + ofB);
}

// Decision 27. An unsaved edit that does not build is a problem beside the good stored output, which goes on serving: its
// status says so, the log says it once for each other text, and the next edit that builds ends it.
// Fails when: GetTransientStatus answers for the stored output (as GetFailure does), or each edit logs the same failure.
TEST_F(BuildServiceTest, AFailedUnsavedEditIsAProblemUntilTheNextOneBuilds)
{
	WriteContent("Data/D.tdoc", "Value: 0\n");
	StartRegistry();
	CBuildService& service = MakeService();
	const SAssetId64 d = IdOf("/Project/Data/D.tdoc");
	ASSERT_EQ(service.EnsureNow(d), EEnsureResult::Ready) << Failure(service, d).CStr();
	EXPECT_EQ(service.GetTransientStatus(d).State, TransientState_E::None);
	EXPECT_EQ(service.GetTransientStatus(d).Revision, 0u);

	test::CLogCapture capture;
	const auto countWarnings = [&capture]
	{
		const std::vector<test::CLogCapture::SEntry>& entries = capture.GetEntries();
		return std::count_if(entries.begin(), entries.end(), [] (const test::CLogCapture::SEntry& Entry)
		{
			return Entry.Level == log::ELevel::Warning
				&& Entry.Line.Contains("transient build of /Project/Data/D.tdoc");
		});
	};
	const auto edit = [&] (FStringView Yaml, uint64 Revision)
	{
		reflect::CDataTree tree;
		EXPECT_TRUE(reflect::ParseYaml(Yaml, tree));
		service.RunTransient(d, DocumentSnapshot_D::FromTree(tree), Revision);
		EXPECT_EQ(service.GetTransientStatus(d).State, TransientState_E::Building);
		EXPECT_EQ(service.GetTransientStatus(d).Revision, Revision);
		EXPECT_TRUE(service.PumpUntil([&service] { return service.IsIdle(); }, 30.0));
		return service.GetTransientStatus(d);
	};
	constexpr FStringView missing = "0123456789abcdef0123456789abcdef";
	const FString why = FString::Format("Test.Document: the upstream {} has no Header value", missing);
	const TransientStatus_D failed = edit(FString::Format("Upstream: {}\n", missing), 1u);
	EXPECT_EQ(failed.State, TransientState_E::Failed);
	EXPECT_EQ(failed.Revision, 1u);
	ASSERT_EQ(failed.Problems.size(), 1u);
	EXPECT_EQ(failed.Problems[0].Message, why);
	EXPECT_EQ(failed.Problems[0].Subject, FString("/Project/Data/D.tdoc"));
	const FString listed = FString::Format("error  /Project/Data/D.tdoc []: {}\n", why);
	EXPECT_EQ(DescribeProblems(service.GetBuildProblems()), listed);
	EXPECT_EQ(service.Ensure(d, EBuildPriority::Visible), EEnsureResult::Ready);
	EXPECT_EQ(ReadChunk(LastChunks(), d, 0u), std::optional<std::vector<uint8>>(ToBytes("document:Value: 0\n")));
	const auto warnings = countWarnings();
	EXPECT_GT(warnings, 0);

	// The same failure of the next edit is not logged again; another one is.
	EXPECT_EQ(edit(FString::Format("Upstream: {}\nValue: 2\n", missing), 2u).State, TransientState_E::Failed);
	EXPECT_EQ(countWarnings(), warnings);
	EXPECT_EQ(DescribeProblems(service.GetBuildProblems()), listed);
	constexpr FStringView other = "fedcba9876543210fedcba9876543210";
	EXPECT_EQ(edit(FString::Format("Upstream: {}\n", other), 3u).State, TransientState_E::Failed);
	EXPECT_GT(countWarnings(), warnings);

	EXPECT_EQ(edit("Value: 4\n", 4u).State, TransientState_E::Published);
	EXPECT_EQ(service.GetBuildProblems(), nullptr);

	// A save of the document ends what the edits before it said.
	EXPECT_EQ(edit(FString::Format("Upstream: {}\n", missing), 5u).State, TransientState_E::Failed);
	EXPECT_NE(service.GetBuildProblems(), nullptr);
	WriteContent("Data/D.tdoc", "Value: 5, saved\n");
	Rescan("/Project/Data/D.tdoc");
	EXPECT_EQ(service.GetTransientStatus(d).State, TransientState_E::None);
	EXPECT_EQ(service.GetTransientStatus(d).Revision, 0u);
	EXPECT_EQ(service.GetBuildProblems(), nullptr);

	// ... and an edit after it that fails as they did is a problem again.
	EXPECT_EQ(edit(FString::Format("Upstream: {}\n", missing), 6u).State, TransientState_E::Failed);
	EXPECT_EQ(DescribeProblems(service.GetBuildProblems()), listed);
}

// Decision 27: "until the next good build". Nobody edits a document again because another file was mended, so the service
// builds the failed edit once more itself: after a registry commit and after a Retry, of a chain too, and once for each.
// Fails when: only the next edit builds, or a failure that is found again asks for the next build.
TEST_F(BuildServiceTest, AFailedUnsavedEditBuildsAgainWhenWhatItFailedOnMayBeMended)
{
	constexpr FStringView baseGuid = "11111111111111111111111111111111";
	constexpr FStringView middleGuid = "22222222222222222222222222222222";
	constexpr FStringView flakyGuid = "33333333333333333333333333333333";
	WriteContent("Data/Base.report", "error MESH001 Scale: must not be 0\nfail\n");
	WriteMeta("Data/Base.report", baseGuid);
	WriteContent("Data/Middle.upstream", FString::Format("upstream {}\n", baseGuid).View());
	WriteMeta("Data/Middle.upstream", middleGuid);
	WriteContent("Data/F.flaky", "phi");
	WriteMeta("Data/F.flaky", flakyGuid);
	WriteContent("Data/D.tdoc", "Value: 0\n");
	StartRegistry();
	CBuildService& service = MakeService();
	const SAssetId64 d = IdOf("/Project/Data/D.tdoc");
	ASSERT_EQ(service.EnsureNow(d), EEnsureResult::Ready) << Failure(service, d).CStr();

	const FString onMiddle = FString::Format("Upstream: {}\n", middleGuid);
	RunEdit(service, d, onMiddle, 1u);
	ASSERT_TRUE(PumpUntilIdle(service));
	EXPECT_EQ(service.GetTransientStatus(d).State, TransientState_E::Failed);
	EXPECT_TRUE(DescribeProblems(service.GetBuildProblems()).Contains("/Project/Data/D.tdoc"));

	// A commit that mends nothing: it fails again, once.
	service.ResetCounters();
	WriteContent("Data/Other.counting", "a registry commit");
	Rescan("/Project/Data/Other.counting");
	EXPECT_TRUE(PumpUntilIdle(service)) << "a failure asks for no other build";
	EXPECT_EQ(service.GetTransientStatus(d).State, TransientState_E::Failed);
	EXPECT_EQ(service.GetCounters().Failed, 1u);

	WriteContent("Data/Base.report", "warning MESH002 Scale: small\n");
	Rescan("/Project/Data/Base.report");
	EXPECT_TRUE(PumpUntilIdle(service));
	EXPECT_EQ(service.GetTransientStatus(d).State, TransientState_E::Published);
	EXPECT_EQ(service.GetTransientStatus(d).Revision, 1u);
	EXPECT_EQ(service.GetBuildProblems(), nullptr) << DescribeProblems(service.GetBuildProblems()).CStr();
	const std::optional<std::vector<uint8>> unsaved = ReadChunk(LastChunks(), d, 0u);
	ASSERT_TRUE(unsaved.has_value());
	EXPECT_TRUE(Contains(*unsaved, onMiddle.View()));

	GFlakyFails.store(true);
	RunEdit(service, d, FString::Format("Upstream: {}\n", flakyGuid).View(), 2u);
	ASSERT_TRUE(PumpUntilIdle(service));
	GFlakyFails.store(false);
	EXPECT_EQ(service.GetTransientStatus(d).State, TransientState_E::Failed);
	service.Retry(IdOf("/Project/Data/F.flaky"));
	EXPECT_TRUE(PumpUntilIdle(service));
	EXPECT_EQ(service.GetTransientStatus(d).State, TransientState_E::Published);
	EXPECT_EQ(service.GetTransientStatus(d).Revision, 2u);
	EXPECT_EQ(service.GetBuildProblems(), nullptr) << DescribeProblems(service.GetBuildProblems()).CStr();
}

// ... and an edit that is saved as it failed is the stored build's problem from then on, though nothing loads the document.
// Fails when: the save ends the edit's problem and nothing builds the file.
TEST_F(BuildServiceTest, AFailedEditThatIsSavedStaysAProblem)
{
	WriteContent("Data/D.tdoc", "Value: 0\n");
	StartRegistry();
	CBuildService& service = MakeService();
	const SAssetId64 d = IdOf("/Project/Data/D.tdoc");
	constexpr FStringView broken = "Upstream: 0123456789abcdef0123456789abcdef\n";
	RunEdit(service, d, broken, 1u);
	ASSERT_TRUE(PumpUntilIdle(service));
	const FString listed = DescribeProblems(service.GetBuildProblems());
	EXPECT_FALSE(listed.IsEmpty());
	WriteContent("Data/D.tdoc", broken);
	Rescan("/Project/Data/D.tdoc");
	EXPECT_TRUE(PumpUntilIdle(service));
	EXPECT_EQ(service.GetTransientStatus(d).State, TransientState_E::None);
	EXPECT_EQ(DescribeProblems(service.GetBuildProblems()), listed);
	WriteContent("Data/D.tdoc", "Value: 1\n");
	Rescan("/Project/Data/D.tdoc");
	EXPECT_TRUE(PumpUntilIdle(service));
	EXPECT_EQ(service.GetBuildProblems(), nullptr);
}

// A save that the registry commits while an edit builds: the edit builds again over the file of now, and its status is that
// build's.
// Fails when: the status is judged by the file as it was when the edit was given.
TEST_F(BuildServiceTest, TheStatusOfAnEditIsThatOfItsBuildOverTheFileOfNow)
{
	WriteContent("Data/D.tdoc", "Value: 0\n");
	StartRegistry();
	CBuildService& service = MakeService();
	const SAssetId64 d = IdOf("/Project/Data/D.tdoc");
	ASSERT_EQ(service.EnsureNow(d), EEnsureResult::Ready) << Failure(service, d).CStr();
	ResetHeld();
	GReleaseHeld.store(false, std::memory_order_release);
	service.SetReadSourceHookForTest(&HoldUntilReleased);
	RunEdit(service, d, "Value: 2\n", 1u);
	EXPECT_TRUE(service.PumpUntil([] { return GHeldEntered.load(std::memory_order_acquire) > 0u; }, 30.0));
	WriteContent("Data/D.tdoc", "Value: 1\n");
	Rescan("/Project/Data/D.tdoc");
	GReleaseHeld.store(true, std::memory_order_release);
	EXPECT_TRUE(PumpUntilIdle(service));
	service.SetReadSourceHookForTest(nullptr);
	EXPECT_EQ(service.GetTransientStatus(d).State, TransientState_E::Published);
	EXPECT_EQ(service.GetTransientStatus(d).Revision, 1u);
	EXPECT_EQ(ReadChunk(LastChunks(), d, 0u), std::optional<std::vector<uint8>>(ToBytes("document:Value: 2\n")));
}
#endif

// ---------------- Exit ----------------

TEST_F(BuildServiceTest, AfterQuiesceNothingIsAppendedAndTheBarrierAndTheDestructionLeaveTheLogsUnchanged)
{
	WriteContent("Data/A.counting", "alpha");
	WriteContent("Data/B.counting", "beta");
	WriteContent("Data/C.counting", "gamma");
	StartRegistry();
	CBuildService& service = MakeService();
	const SAssetId64 a = IdOf("/Project/Data/A.counting");
	const SAssetId64 b = IdOf("/Project/Data/B.counting");
	const SAssetId64 c = IdOf("/Project/Data/C.counting");
	ASSERT_EQ(service.EnsureNow(a), EEnsureResult::Ready);
	ASSERT_EQ(service.EnsureNow(a, EBuildPriority::Visible, EBuildCheck::None), EEnsureResult::Ready);
	// B's step is running when the exit begins (held 150 ms inside its builder): it finishes and commits before the logs
	// close (decision 6).
	ResetHeld();
	service.SetReadSourceHookForTest(&HoldInsideTheBuilder);
	EXPECT_EQ(service.Ensure(b, EBuildPriority::Background), EEnsureResult::Building);
	ASSERT_TRUE(WaitUntilHeld());
	service.Quiesce();
	service.SetReadSourceHookForTest(nullptr);
	EXPECT_TRUE(service.IsQuiesced());
	EXPECT_TRUE(service.IsIdle());
	EXPECT_EQ(GHeldLeft.load(std::memory_order_acquire), 1u);
	const std::vector<uint8> log = ReadBytes(GetBuildStatePath(ProjectDir()));
	const std::vector<uint8> journal = ReadBytes(GetBuildJournalPath(ProjectDir()));
	const std::vector<SBuildStateEntry> entries = ReadEntries(ProjectDir());
	ASSERT_EQ(entries.size(), 2u) << "B's entry, committed while Quiesce let its step finish";
	EXPECT_TRUE(std::any_of(entries.begin(), entries.end(), [&] (const SBuildStateEntry& Entry)
	{
		return Entry.Status == EBuildStatus::Ok && service.FindStep(b) == std::optional<SBuildStepId>(Entry.Step);
	}));
	EXPECT_EQ(service.Ensure(b, EBuildPriority::Escalated), EEnsureResult::Ready) << "and published";

	EXPECT_EQ(service.Ensure(c, EBuildPriority::Escalated), EEnsureResult::Failed) << "no new step after Quiesce";
	EXPECT_TRUE(Failure(service, c).Contains("quiesced")) << Failure(service, c).CStr();
	EXPECT_EQ(service.Ensure(a, EBuildPriority::Escalated), EEnsureResult::Ready)
		<< "what is current is still published";
	reflect::CDataTree edit;
	ASSERT_TRUE(reflect::ParseYaml("Value: 1\n", edit));
	const SBuildServiceCounters beforeEdit = service.GetCounters();
	service.RunTransient(a, DocumentSnapshot_D::FromTree(edit), 1u);
	EXPECT_TRUE(service.IsIdle()) << "an unsaved edit starts no step after Quiesce either";
	(void)service.PumpUntil([&service] { return service.IsIdle(); }, 10.0);
	EXPECT_EQ(service.GetCounters().Builds, beforeEdit.Builds);
	EXPECT_EQ(service.GetCounters().TransientBuilds, beforeEdit.TransientBuilds);

	static const uint8 fakeImage[64] = {};
	platform::RunModuleRelease(
		platform::SModuleImage { fakeImage, fakeImage + sizeof(fakeImage) }, platform::SModuleReleaseSteps {});
	service.Tick(EPumpScope::Frame);
	Services.clear();
	EXPECT_EQ(ReadBytes(GetBuildStatePath(ProjectDir())), log);
	EXPECT_EQ(ReadBytes(GetBuildJournalPath(ProjectDir())), journal);
	// Quiesce compacted the log: one record per step.
	CBuildStateLog reopened;
	ASSERT_TRUE(reopened.Open(GetBuildStatePath(ProjectDir())));
	EXPECT_EQ(reopened.GetStats().Records, static_cast<uint32>(entries.size() * 2u))
		<< "each step's record and its KeyBlob";
	EXPECT_EQ(reopened.GetStats().DeadBytes, 0u);
}

// Every worker is busy with something else when the exit begins: the steps of an asset, of an unsaved edit and of a check are
// in the pool, and no worker has started one. Quiesce drops them and does not wait for the workers. Seen failing with every
// step that was handed to the pool taken for a running one: Quiesce waited for the workers, and the asset and the edit built.
TEST_F(BuildServiceTest, QuiesceDropsTheStepsThatWaitInThePoolForAWorker)
{
	WriteContent("Data/A.counting", "alpha");
	WriteContent("Data/B.counting", "beta");
	WriteContent("Data/C.counting", "gamma");
	StartRegistry();
	CBuildService& service = MakeService();
	const SAssetId64 a = IdOf("/Project/Data/A.counting");
	const SAssetId64 b = IdOf("/Project/Data/B.counting");
	const SAssetId64 c = IdOf("/Project/Data/C.counting");
	test::CBusyWorkers busy(*Pool);
	ASSERT_TRUE(busy.WaitUntilBusy());
	const SBuildServiceCounters before = service.GetCounters();
	EXPECT_EQ(service.Ensure(a, EBuildPriority::Escalated), EEnsureResult::Building);
	reflect::CDataTree edit;
	ASSERT_TRUE(reflect::ParseYaml("Value: 1\n", edit));
	service.RunTransient(b, DocumentSnapshot_D::FromTree(edit), 1u);
	EXPECT_EQ(service.Ensure(c, EBuildPriority::Visible, EBuildCheck::Determinism), EEnsureResult::Building);
	service.Tick(EPumpScope::Frame);
	ASSERT_EQ(Pool->GetStats().Queued, 3u) << "the premise: each step was handed to the pool, and waits there";

	EXPECT_TRUE(busy.IsStillBusyAfter([&] { service.Quiesce(); })) << "Quiesce waited for a worker to take the steps";
	busy.LetGo();
	EXPECT_TRUE(service.IsIdle());
	EXPECT_EQ(Pool->GetStats().Queued, 0u);
	EXPECT_EQ(service.GetCounters().Builds, before.Builds);
	EXPECT_EQ(service.GetCounters().TransientBuilds, before.TransientBuilds);
	EXPECT_TRUE(ReadEntries(ProjectDir()).empty());
	EXPECT_EQ(service.Ensure(a, EBuildPriority::Escalated), EEnsureResult::Failed) << "nothing of it was published";
	EXPECT_TRUE(CBuildJournal::ReadCrashedSteps(GetBuildJournalPath(ProjectDir())).empty());
	Services.clear();
	CBuildService& next = MakeService();
	EXPECT_EQ(next.EnsureNow(a), EEnsureResult::Ready) << "the next start builds it: " << Failure(next, a).CStr();
}

TEST_F(BuildServiceTest, DestroyingTheServiceWaitsForAStepStillOnAWorker)
{
	// The step's plan points at the service's journal and hook: the destructor returns only once the worker let go of it.
	WriteContent("Data/A.counting", "alpha");
	StartRegistry();
	CBuildService& service = MakeService();
	const SAssetId64 a = IdOf("/Project/Data/A.counting");
	ResetHeld();
	service.SetReadSourceHookForTest(&HoldInsideTheBuilder);
	EXPECT_EQ(service.Ensure(a, EBuildPriority::Escalated), EEnsureResult::Building);
	ASSERT_TRUE(WaitUntilHeld());
	const auto start = std::chrono::steady_clock::now();
	Services.clear();
	EXPECT_EQ(GHeldLeft.load(std::memory_order_acquire), 1u) << "the builder left its hook before the service went";
	EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(10));
	EXPECT_TRUE(CBuildJournal::ReadCrashedSteps(GetBuildJournalPath(ProjectDir())).empty())
		<< "its B line got its E line";
}

TEST_F(BuildServiceTest, QuiesceClosesTheJournalOnlyOnceNoWorkerHoldsAStep)
{
	// X needs Y. When the exit begins, X waits for its input (not running), and Y's step is inside its builder (held 150 ms).
	// Quiesce cancels X's request, and with it Y, the last step that needed it, while Y's worker is still in the builder. Its
	// wait for the running steps gives up on Y (10 ms here, 60 s for a host whose builder runs longer), and the journal may
	// close only once Y has returned, or Y's E line is lost and the next start refuses Y as crashed although nothing crashed.
	WriteContent("Data/X.upstream", "placeholder");
	WriteContent("Data/Y.upstream", "plain\n");
	StartRegistry();
	const SGuid y = GuidOf("/Project/Data/Y.upstream");
	WriteContent("Data/X.upstream", FString::Format("upstream {}\n", y.ToString()).View());
	Rescan("/Project/Data");
	const SAssetId64 x = IdOf("/Project/Data/X.upstream");
	const SAssetId64 yId = IdOf("/Project/Data/Y.upstream");
	CBuildService& service = MakeService();
	ResetHeld();
	service.SetReadSourceHookForTest(&HoldInsideTheBuilder);
	EXPECT_EQ(service.Ensure(x, EBuildPriority::Escalated), EEnsureResult::Building);
	// Pumped by hand, not by PumpUntil, which would wait for Y's completion and go on to X's second run.
	ASSERT_TRUE(test::WaitUntil([&] ()
	{
		Pool->PumpCompletions();
		service.Tick(EPumpScope::Frame);
		return GHeldEntered.load(std::memory_order_acquire) >= 2u;
	}, std::chrono::seconds(10))) << "X's first run asked for Y, and Y's step entered its builder";
	ASSERT_EQ(GHeldLeft.load(std::memory_order_acquire), 1u) << "the premise: Y is inside its builder";
#if FRT_WITH_DEV_TOOLS
	service.SetQuiesceWindowForTest(0.01);   // else the wait for the running steps covers Y, and the wait after it shows nothing
#endif
	service.Quiesce();
	EXPECT_EQ(GHeldLeft.load(std::memory_order_acquire), GHeldEntered.load(std::memory_order_acquire))
		<< "Quiesce returned only once no builder was left inside its hook";
	service.SetReadSourceHookForTest(nullptr);
	Services.clear();
	EXPECT_TRUE(CBuildJournal::ReadCrashedSteps(GetBuildJournalPath(ProjectDir())).empty())
		<< "every B line got its E line";
	CBuildService& next = MakeService();
	EXPECT_EQ(next.EnsureNow(yId), EEnsureResult::Ready)
		<< "Y is not refused as crashed: " << Failure(next, yId).CStr();
}

// ---------------- Determinism ----------------

TEST_F(BuildServiceTest, NothingIsReadOfTheOutcomeOfACheckThatQuiesceCancelsWhileItsBuilderRuns)
{
	// Quiesce cancels a running check, and its request commits while the worker may still write the run's outcome: the count of
	// its builds and its lines. So nothing of that outcome is read. (Seen failing with it read: the check's two builds counted.)
	WriteContent("Data/A.counting", "alpha");
	StartRegistry();
	const SAssetId64 a = IdOf("/Project/Data/A.counting");
	SServiceOptions inMemory;
	inMemory.bState = false;
	CBuildService& service = MakeService(inMemory);
	ResetHeld();
	service.SetReadSourceHookForTest(&HoldInsideTheBuilder);
	EXPECT_EQ(service.Ensure(a, EBuildPriority::Escalated, EBuildCheck::Determinism), EEnsureResult::Building);
	ASSERT_TRUE(
		test::WaitUntil([] { return GHeldEntered.load(std::memory_order_acquire) >= 2u; }, std::chrono::seconds(10)));
	ASSERT_EQ(GHeldLeft.load(std::memory_order_acquire), 1u) << "the premise: the check is inside its second build";
	service.Quiesce();
	service.SetReadSourceHookForTest(nullptr);
	EXPECT_EQ(service.GetCounters().Builds, 0u);
	EXPECT_TRUE(Failure(service, a).Contains("cancelled")) << Failure(service, a).CStr();
}

TEST_F(BuildServiceTest, TheNondeterministicBuilderFailsBothDeterminismChecksAndTheCountingBuilderPasses)
{
	WriteContent("Data/N.nondet", "noise");
	WriteContent("Data/A.counting", "alpha");
	StartRegistry();
	const SAssetId64 n = IdOf("/Project/Data/N.nondet");
	const SAssetId64 a = IdOf("/Project/Data/A.counting");
	SServiceOptions inMemory;
	inMemory.bState = false;

	// assets build --determinism-check: two builds with the DDC bypassed, nothing written.
	CBuildService& check = MakeService(inMemory);
	EXPECT_EQ(check.EnsureNow(n, EBuildPriority::Escalated, EBuildCheck::Determinism), EEnsureResult::Failed);
	EXPECT_TRUE(Failure(check, n).Contains("BUILD002")) << Failure(check, n).CStr();
	EXPECT_EQ(check.EnsureNow(a, EBuildPriority::Escalated, EBuildCheck::Determinism), EEnsureResult::Ready)
		<< Failure(check, a).CStr();
	EXPECT_EQ(check.GetCounters().DeterminismChecks, 2u);
	EXPECT_EQ(check.GetCounters().DeterminismMismatches, 1u);
	EXPECT_EQ(check.GetCounters().Builds, 4u);
	EXPECT_EQ(Ddc.GetCounters().RecordWrites, 0u) << "a check writes nothing";
	EXPECT_FALSE(check.GetLocations(n).has_value());

	// -Ddc:Verify=100: every DDC hit is built again and compared.
	CBuildService& store = MakeService(inMemory);
	ASSERT_EQ(store.EnsureNow(n), EEnsureResult::Ready);
	ASSERT_EQ(store.EnsureNow(a), EEnsureResult::Ready);
	SServiceOptions verify = inMemory;
	verify.VerifyPercent = 100.0f;
	CBuildService& verifier = MakeService(verify);
	ASSERT_EQ(verifier.EnsureNow(n), EEnsureResult::Ready) << "the DDC's output still serves";
	ASSERT_EQ(verifier.EnsureNow(a), EEnsureResult::Ready);
	const SBuildServiceCounters counters = verifier.GetCounters();
	EXPECT_EQ(counters.DdcHits, 2u);
	EXPECT_EQ(counters.VerifyChecks, 2u);
	EXPECT_EQ(counters.VerifyMismatches, 1u) << "BUILD002 for the nondeterministic builder only";

	SServiceOptions none = inMemory;
	none.VerifyPercent = 0.0f;
	CBuildService& plain = MakeService(none);
	ASSERT_EQ(plain.EnsureNow(n), EEnsureResult::Ready);
	EXPECT_EQ(plain.GetCounters().VerifyChecks, 0u) << "-Ddc:Verify=0 rebuilds no hit";

	// -Ddc:Verify=100 over a current BuildState (a warm start, or a scripted run reading the owner's): the entries Ensure
	// would publish at once are verified on a worker too, so a nightly capture run with it checks something.
	CBuildService& owner = MakeService();
	ASSERT_EQ(owner.EnsureNow(n), EEnsureResult::Ready);
	ASSERT_EQ(owner.EnsureNow(a), EEnsureResult::Ready);
	Services.clear();
	SServiceOptions warm;
	warm.bWriter = false;
	warm.VerifyPercent = 100.0f;
	CBuildService& warmVerifier = MakeService(warm);
	ASSERT_EQ(warmVerifier.EnsureNow(n), EEnsureResult::Ready);
	ASSERT_EQ(warmVerifier.EnsureNow(a), EEnsureResult::Ready);
	const SBuildServiceCounters warmCounters = warmVerifier.GetCounters();
	EXPECT_EQ(warmCounters.StateHits, 0u) << "not published from the main thread unverified";
	EXPECT_EQ(warmCounters.WorkerStateHits, 2u);
	EXPECT_EQ(warmCounters.VerifyChecks, 2u);
	EXPECT_EQ(warmCounters.VerifyMismatches, 1u);
}

// ---------------- A DDC read failure (decision 36) ----------------

TEST_F(BuildServiceTest, AReadFailureDeletesTheRecordAndRebuildsOnce)
{
	WriteContent("Data/A.counting", "alpha");
	StartRegistry();
	CBuildService& service = MakeService();
	const SAssetId64 a = IdOf("/Project/Data/A.counting");
	ASSERT_EQ(service.EnsureNow(a), EEnsureResult::Ready);
	const std::vector<SDdcValueLocation> before = service.GetLocations(a).value_or(std::vector<SDdcValueLocation>());
	ASSERT_EQ(before.size(), 1u);
	const std::filesystem::path record = Ddc.GetRoot() / before[0].File.ToPath();
	ASSERT_TRUE(std::filesystem::exists(record));
	// The loader read garbage there: the bytes changed under the DDC.
	std::vector<uint8> bytes = ReadBytes(record);
	bytes[static_cast<size_t>(before[0].Offset)] ^= 0xFFu;
	WriteBytes(record, bytes);

	EXPECT_EQ(service.ReportReadFailure(a), EEnsureResult::Building);
	ASSERT_TRUE(service.PumpUntil(
		[&] { return service.Ensure(a, EBuildPriority::Escalated) != EEnsureResult::Building; }, 30.0));
	EXPECT_EQ(service.Ensure(a, EBuildPriority::Escalated), EEnsureResult::Ready) << Failure(service, a).CStr();
	EXPECT_EQ(service.GetCounters().Misses, 1u);
	EXPECT_EQ(test::GCountingTestBuilder.GetBuildCount(), 2u) << "rebuilt once, not served from BuildState or the DDC";
	EXPECT_EQ(service.GetLocations(a), std::optional<std::vector<SDdcValueLocation>>(before))
		<< "the same key, written anew";
	EXPECT_EQ(ReadChunk(LastChunks(), a, 0u), std::optional<std::vector<uint8>>(ToBytes("counting:alpha")));
}


// ---------------- The verb (two AssetTool launches) ----------------

TEST(BuildServiceVerbTest, AssetsBuildBuildsARawFileAndStatusListsAFailedStep)
{
#if FRT_BUILD_RELEASE
	GTEST_SKIP() << "Release builds no AssetTool";
#else
	const FString suffix = [] ()
	{
		const FString stem = FString::FromPath(platform::GetExecutablePath().stem());
		constexpr FStringLiteral prefix = "Core-Test";
		return FString(stem.View().RightChop(stem.StartsWith(prefix) ? prefix.Len() : stem.Len()));
	}();
	const std::filesystem::path exe =
		platform::GetExecutablePath().parent_path() / ("AssetTool" + suffix + ".exe").ToPath();
	ASSERT_TRUE(std::filesystem::exists(exe)) << FString::FromPath(exe).CStr();
	const std::filesystem::path dir = std::filesystem::temp_directory_path()
		/ FString::Format("FRT Збірка AssetTool 构建 {}", platform::GetCurrentProcessId()).ToPath();
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	const std::filesystem::path project = dir / FStringView("Гра 游戏").ToPath();
	ASSERT_TRUE(std::filesystem::create_directories(project / "Content" / "Bin", ec));
	const std::filesystem::path projectFile = project / "BuildVerb.frtproject";
	ASSERT_TRUE(platform::WriteFileText(
		projectFile,
		FString::Format("[Project]\nName=BuildVerb\nEngine={}\n", FString::FromPath(paths::GetEngineDir()))));
	test::meta::WriteCurrentMigrations(project);
	ASSERT_TRUE(platform::WriteFileText(
		project / "Config" / "Assets.yml", "FormatVersion: 1\nScan:\n  Raw: [ \"/Project/Bin/*.bin\" ]\n"));
	const std::vector<uint8> font = NoiseBytes(4000u, 41u);
	WriteBytes(project / "Content" / "Bin" / "Font.bin", font);
	const std::filesystem::path previousUserData = platform::GetEnvironmentPath("FRT_USER_DATA_DIR");
	const std::filesystem::path previousDdc = platform::GetEnvironmentPath("FRT_DDC_DIR");
	ASSERT_TRUE(platform::SetEnvironmentPath("FRT_USER_DATA_DIR", dir / "UserData"));
	ASSERT_TRUE(platform::SetEnvironmentPath("FRT_DDC_DIR", dir / FStringView("Кеш DDC").ToPath()));

	// Launch 1: the project's Raw file (the query leaves the engine's fonts out) built into the DDC, BuildState written.
	const std::vector<FString> buildArguments {
		"build", "-Project=" + FString::FromPath(projectFile), "--json", "dir:/Project"
	};
	const test::SProcessResult build = test::RunProcess(exe, buildArguments, project, std::chrono::seconds(120));
	EXPECT_EQ(build.ExitCode, 0) << build.Output.CStr() << build.Errors.CStr();
	EXPECT_TRUE(build.Output.Contains("\"kind\":\"summary\"")) << build.Output.CStr();
	EXPECT_TRUE(build.Output.Contains("\"built\":1")) << build.Output.CStr();
	EXPECT_TRUE(build.Output.Contains("\"failed\":0")) << build.Output.CStr();
	EXPECT_TRUE(build.Output.Contains("\"writer\":true")) << build.Output.CStr();
	std::vector<SBuildStateEntry> entries = ReadEntries(project);
	ASSERT_EQ(entries.size(), 1u) << "the Raw file's step";
	EXPECT_EQ(entries[0].Step.Builder, FString("Raw"));
	EXPECT_EQ(entries[0].Status, EBuildStatus::Ok);
	EXPECT_EQ(entries[0].Locations.size(), 2u);

	// A failed step, as a builder leaves one, then launch 2: status lists it with its diagnostic.
	{
		CBuildStateLog log;
		ASSERT_TRUE(log.Open(GetBuildStatePath(project)));
		SBuildStateEntry failed = entries[0];
		failed.Step.Asset = "0123456789abcdef0123456789abcdef";
		failed.Status = EBuildStatus::Failed;
		failed.Diagnostics = { "error: build step X: the builder could not read its input" };
		ASSERT_TRUE(log.Append(failed));
	}
	const std::vector<FString> statusArguments { "status", "-Project=" + FString::FromPath(projectFile), "--json" };
	const test::SProcessResult status = test::RunProcess(exe, statusArguments, project, std::chrono::seconds(120));
	EXPECT_EQ(status.ExitCode, 1) << "a failed step is an error" << status.Output.CStr() << status.Errors.CStr();
	EXPECT_TRUE(status.Output.Contains("\"kind\":\"build\",\"status\":\"Failed\"")) << status.Output.CStr();
	EXPECT_TRUE(status.Output.Contains("the builder could not read its input")) << status.Output.CStr();
	EXPECT_TRUE(status.Output.Contains("\"asset\":\"0123456789abcdef0123456789abcdef\"")) << status.Output.CStr();

	platform::SetEnvironmentPath("FRT_USER_DATA_DIR", previousUserData);
	platform::SetEnvironmentPath("FRT_DDC_DIR", previousDdc);
	std::filesystem::remove_all(dir, ec);
#endif
}
