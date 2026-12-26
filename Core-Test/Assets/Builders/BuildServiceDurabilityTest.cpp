// Fix A's repair after a failed read (M8 decision 2, critic edit [27]) over the real dev pipeline: CBuildService over a DDC
// of its own (never the machine's), CDdcChunkSource, CIoDispatcher over CBlockingIoBackend, CRegistryCatalog and a
// CStreamableManager over the test asset types, with the counting test builder behind a small test importer of this file.
// The DDC writes its files without a flush, so after a power loss BuildState's durable append can name a value whose
// file - and the record beside it - came back zero-filled, torn or truncated at their sizes, and the state hit publishes
// those locations without reading the record. Invariants (each case failed on BASE 7b323d2, whose rebuild deleted the
// unparsable record alone and then reused the same-size damaged value file):
// - (a) a value file and its record both zero-filled behind a state hit: one load request ends Ready with the builder's
//   bytes - one read failure, Misses 1, one build, no LOAD001, no Failed - and the value file is written again (it hashes
//   correctly afterwards, at the same location);
// - (b) the same with the value torn (its second half random) and with it truncated;
// - (c) the same through the cook: no BUILD001, Retried 1, the package's chunk holds the builder's bytes (the cooker
//   re-hashes every value it copies), and a cook from an empty DDC of its own without BuildState (`cook --verify`) is
//   byte-identical;
// - (d) a zero-filled manifest beside them is a miss: the load ends Ready as in (a), the rebuild writes the manifest again,
//   and a service without BuildState then finds the value through it (a DDC hit, no build);
// - (e) the same damage to an upstream another step reads (as a material's base:): the upstream's state hit hands its
//   summary on without reading its record, so the consumer's step finds it unreadable; the service rebuilds the upstream
//   for it and runs the consumer's request again - the consumer's load ends Ready in one request and its cook has no
//   BUILD001, with the upstream built once and its value file written again (both failed on the S0 tip ef376fe, whose consumer
//   failed every Ensure until the upstream loaded itself);
// - (f) two consumers of that upstream, the second's restart held inside its builder - so its needs keep the upstream's
//   finished step, with the summary the state hit handed on, answering the upstream's key - while the first reads the
//   damaged record and fails: the first's request still runs again with the upstream rebuilt for it, not with that
//   finished step's stale output, and both end Ready with no failure, the upstream built once;
// - (g) the same when the upstream's own request is open on that finished step as the consumer's request commits first
//   (sequence commit order; -Ddc:Verify=100 sends the upstream's Ensure to a step): the repair is armed instead of
//   skipped and that request's commit leaves it armed, so the consumer's request runs once more and ends Ready;
// - (i) a consumer's request made after the repair was armed that still reads the finished step (the upstream's request,
//   behind another consumer's, has not committed): it found the upstream damaged itself, so it runs again although no
//   repair was armed since it was requested;
// - (h) the upstream's own load while a consumer holds that finished step: its rebuild after the failed read gets a step
//   of its own instead of joining the finished one, and the load ends Ready in one request.
//   (f)-(i) failed on the M8 tip d297760: the retried consumer was handed the finished step's output again and failed for
//   good (BUILD001 in a cook, a kept last good output and an error line in a load), and the upstream's own rebuild
//   joined the finished step and published its damaged locations again (LOAD001 after the second read failure).
// - (j) two assets with the same bytes share one step key, record and value file (as Demo's three copies of one JPEG): the
//   rebuild after one's read failed for a moment, its files whole, leaves those files in place for the twin's loads - no
//   delete, no replace, with or without readers holding them as DirectStorage does - and stores, never builds in memory
//   (M8 XF5; failed on db6dff8, whose rebuild deleted and rewrote them, or went to memory beside the held files);
// - (k) but while a handle that refuses DirectStorage's open still holds one of those whole files (write or delete access,
//   kept open past the backend's retries), the rebuild runs in memory and leaves the files as they are: stored, it would
//   publish the same files and the next read would fail on the same holder (M8 XF5's review; failed on 8294a42, whose
//   rebuild kept and published them again).
// - (l) a request whose own step never read the damage, but needs a step that failed on it - a chain, as a material over a
//   material over a model: it runs again with everything below it repaired, whenever it was made and whatever commits first.
//   Made after the repair was armed, it may join a step planned before (still running, or failed already and held by a
//   request that waits its turn, sequence order), and so may a request that is run again; a determinism check too. Before,
//   only a repair armed between its request and its commit counted: such a request failed for good (LOAD001 "its input 'A:...'
//   failed" now and then at a start with an empty DDC beside a kept BuildState);
// - (m) a chain whose stored values are all lost heals from the top down, one level per run: an asset whose rebuild failed on
//   its own upstream is still rebuilt the next time a step needs it, so a chain of three below the asked one ends Ready
//   (before, the rebuild was forgotten once a plan had it, and the chain ran out of runs); the same when a need plans the
//   rebuild of an asset whose own request for it waits to commit;
// - (n) a step that fails for its own reason runs once and says the same, whatever is repaired beside it (before, a repair
//   armed meanwhile ran it again); and an upstream lost again after every repair fails what rests on it after three more
//   runs, not for ever;
// - (o) the rebuild of an asset whose read failed, itself failing on a step it needs - broken, or damaged until its runs were
//   spent: once that is mended, the next plan still rebuilds (before, the settled failure ended the repair, and the asset came
//   back Ready on the value that is gone); one that failed for its own reason is recorded, and not made again.
// Dev builds only (the build service is a dev tool, and only Debug and Development check a value's raw hash on read).
// Every wait is bounded (test::LoadNowWithin, PumpUntil inside EnsureNow, a 60 s registry scan).
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <system_error>
#include <thread>
#include <vector>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Builders/TestBuilders.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Assets/Runtime/BoundedWaits.h"
#include "Assets/Runtime/FakeCatalog.h"
#include "Assets/Runtime/TestAssetTypes.h"
#include "Log/LogCapture.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Catalog/CookedRegistry.h"
#include "Assets/Catalog/RegistryCatalog.h"
#include "Assets/Cook/Cooker.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Pipeline/BuilderRegistry.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Runtime/SlotApi.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Runtime/StreamableManager.h"
#include "BuildConfig.h"
#include "Hash/StableHash.h"
#include "Jobs/WorkerPool.h"
#include "Platform/BlockingIoBackend.h"
#include "Platform/FileSystem.h"
#include "Platform/IoBackend.h"
#include "Platform/Platform.h"
#include "Reflect/TypeRegistry.h"

#include <Windows.h>

using namespace frt;
using namespace frt::assets;


namespace
{
// ---------------- The route from a test file to the counting builder ----------------


// Claims its extension, records frt.Raw (which the test asset types load as models) and names one test builder: ".durable"
// the counting builder, whose Header value is "counting:" + the source bytes; ".durup" the upstream builder, whose source
// names the upstreams it reads (TestBuilders.h).
class CDurableTestImporter final : public IAssetImporter
{
public:
	CDurableTestImporter (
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


constexpr FStringLiteral DurableExtensions[] = { ".durable" };
constexpr FStringLiteral DownstreamExtensions[] = { ".durup" };
const CDurableTestImporter GDurableImporter(
	"Test.DurableImporter",
	DurableExtensions,
	"Test.Counting",
	"2af2640037d14bc29a28b1a83ac3f82d");
const CDurableTestImporter GDownstreamImporter(
	"Test.DurableDownstreamImporter",
	DownstreamExtensions,
	"Test.Upstream",
	"5be7a2c1d03f4e8a9b6c7d8e9f0a1b2c");

bool RegisterPipeline ()
{
	static const reflect::SRegisterContext context = [] ()
	{
		reflect::SRegisterContext out;
		out.ModuleName = "Core-Test.Durability";
		for (uint8& byte : out.CodeStamp.Bytes)
		{
			byte = 0xD8u;
		}
		return out;
	}();
	const bool bImporters =
		RegisterGameImporter(GDurableImporter, context) && RegisterGameImporter(GDownstreamImporter, context);
	const bool bBuilders = CBuilderRegistry::Get().RegisterModule(test::GCountingTestBuilder, context)
		&& CBuilderRegistry::Get().RegisterModule(test::GUpstreamTestBuilder, context);
	test::GCountingTestBuilder.ResetBuildCount();
	test::GUpstreamTestBuilder.ResetBuildCount();
	return bImporters && bBuilders;
}

void UnregisterPipeline ()
{
	(void)UnregisterGameImporter(GDurableImporter);
	(void)UnregisterGameImporter(GDownstreamImporter);
	(void)CBuilderRegistry::Get().Unregister(test::GCountingTestBuilder);
	(void)CBuilderRegistry::Get().Unregister(test::GUpstreamTestBuilder);
}

// Deterministic bytes zstd cannot shrink: the DDC stores them as they are, in a .val file of their own (over 64 KiB).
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

std::vector<uint8> ReadBytes (const std::filesystem::path& Path)
{
	std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(Path);
	return bytes ? std::move(*bytes) : std::vector<uint8>();
}

// Every file below Directory, sorted.
std::vector<std::filesystem::path> ListFiles (const std::filesystem::path& Directory)
{
	std::vector<std::filesystem::path> files;
	std::error_code ec;
	for (std::filesystem::recursive_directory_iterator it(Directory, ec), end; !ec && it != end; it.increment(ec))
	{
		if (it->is_regular_file(ec))
		{
			files.push_back(it->path());
		}
	}
	std::sort(files.begin(), files.end());
	return files;
}

// What a power loss can leave of a file that was renamed into place without a flush.
enum class EDamage : uint8
{
	ZeroFilled,   // its size, every byte zero
	Torn,         // its size, the second half random
	Truncated,    // the first half only
};

::testing::AssertionResult Damage (const std::filesystem::path& Path, EDamage How)
{
	std::vector<uint8> bytes = ReadBytes(Path);
	if (bytes.size() < 2u)
	{
		return ::testing::AssertionFailure() << FString::FromPath(Path).CStr() << " has " << bytes.size() << " bytes";
	}
	switch (How)
	{
		case EDamage::ZeroFilled: std::fill(bytes.begin(), bytes.end(), uint8(0u)); break;
		case EDamage::Torn:
		{
			const std::vector<uint8> noise = NoiseBytes(static_cast<uint32>(bytes.size() - bytes.size() / 2u), 0xBADu);
			std::copy(noise.begin(), noise.end(), bytes.begin() + static_cast<ptrdiff_t>(bytes.size() / 2u));
			break;
		}
		case EDamage::Truncated: bytes.resize(bytes.size() / 2u); break;
	}
	FString error;
	if (!platform::WriteFileBytes(Path, bytes, false, &error))
	{
		return ::testing::AssertionFailure() << error.CStr();
	}
	return ::testing::AssertionSuccess();
}

const char* DescribeDamage (EDamage How)
{
	switch (How)
	{
		case EDamage::ZeroFilled: return "zero-filled";
		case EDamage::Torn: return "torn";
		case EDamage::Truncated: return "truncated";
	}
	return "?";
}

FString DescribeProblems (std::span<const SDiagnostic> Problems)
{
	FString text;
	for (const SDiagnostic& problem : Problems)
	{
		text.AppendFormat("\n  [{}] {}: {}", FormatDiagnosticCode(problem.Code), problem.Subject, problem.Message);
	}
	return text;
}

// The two directories hold the same files with the same bytes; the first difference named.
::testing::AssertionResult SameFiles (const std::filesystem::path& A, const std::filesystem::path& B)
{
	const std::vector<std::filesystem::path> files = ListFiles(A);
	const std::vector<std::filesystem::path> other = ListFiles(B);
	if (files.size() != other.size() || files.empty())
	{
		return ::testing::AssertionFailure()
			<< "the file lists differ: " << files.size() << " and " << other.size() << " files";
	}
	for (const std::filesystem::path& file : files)
	{
		const std::filesystem::path relative = file.lexically_relative(A);
		if (ReadBytes(file) != ReadBytes(B / relative))
		{
			return ::testing::AssertionFailure() << FString::FromPath(relative).CStr() << " differs";
		}
	}
	return ::testing::AssertionSuccess();
}

// The holds the tests put on steps: the read-source hook counts the builder runs of each held asset's step and stops one of
// them - of a consumer the second, its restart after the upstream's step finished, so its needs hold that finished step -
// until the hold is released, for 30 s at most so a failed test never hangs. Asset, HeldRun and LostFile are set before
// the hook is installed and only read after. LostFile, when it names one, goes at every run of the asset's builder: a
// stored file that never stays.
constexpr uint32 FirstRun = 0u;
constexpr uint32 SecondRun = 1u;
constexpr uint32 NoRun = ~0u;   // counted, never held


struct SHold
{
	FString Asset;
	uint32 HeldRun = SecondRun;
	std::filesystem::path LostFile;
	std::atomic<uint32> Runs { 0u };
	std::atomic<bool> bHeld { false };
	std::atomic<bool> bRelease { false };
};


SHold GHolds[3];

void HoldTheChosenRun (const SBuildStepId& Step)
{
	for (SHold& hold : GHolds)
	{
		if (hold.Asset.IsEmpty() || Step.Asset != hold.Asset)
		{
			continue;
		}
		if (!hold.LostFile.empty())
		{
			std::error_code ec;
			std::filesystem::remove(hold.LostFile, ec);
		}
		if (hold.Runs.fetch_add(1u, std::memory_order_acq_rel) == hold.HeldRun)
		{
			hold.bHeld.store(true, std::memory_order_release);
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
			while (!hold.bRelease.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline)
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
		}
		return;
	}
}


// ---------------- The fixture ----------------


class BuildServiceDurabilityTest : public ::testing::Test
{
protected:
	static constexpr FStringLiteral AssetPath = "/Project/Data/Значення.durable";
	static constexpr FStringLiteral DownstreamPath = "/Project/Data/Споживач.durup";
	static constexpr FStringLiteral SecondPath = "/Project/Data/Другий споживач.durup";
	static constexpr FStringLiteral TwinPath = "/Project/Data/Близнюк.durable";
	static constexpr FStringLiteral UpstreamGuid = "6c0f3e2d1b4a49588e7d6c5b4a392817";
	static constexpr uint32 SourceBytes = 200u * 1024u;

	virtual void SetUp () override
	{
#if !FRT_WITH_DEV_TOOLS
		GTEST_SKIP() << "the build service is a dev tool, and Release reads no value against its raw hash";
#else
		const ::testing::TestInfo* test = ::testing::UnitTest::GetInstance()->current_test_info();
		Tree = std::make_unique<test::rules::CRulesTree>(FString::Format("Стійкість 耐久 {}", test->line()).View());
		Tree->WriteEngineRules("FormatVersion: 1\n");
		Tree->WriteProjectRules("FormatVersion: 1\n");
		Source = NoiseBytes(SourceBytes, 0xD8u);
		const std::filesystem::path source =
			Tree->Tree.ProjectContent() / FStringView("Data/Значення.durable").ToPath();
		FString error;
		ASSERT_TRUE(platform::WriteFileBytes(source, Source, true, &error)) << error.CStr();
		Expected.assign({ 'c', 'o', 'u', 'n', 't', 'i', 'n', 'g', ':' });
		Expected.insert(Expected.end(), Source.begin(), Source.end());
		if (bWithTwin)
		{
			// The same bytes under another name: the same step key, so one record and one value file for both (Demo ships
			// three copies of one JPEG).
			ASSERT_TRUE(platform::WriteFileBytes(
				Tree->Tree.ProjectContent() / FStringView("Data/Близнюк.durable").ToPath(), Source, true, &error))
				<< error.CStr();
		}
		if (bWithDownstream)
		{
			// The counting asset's GUID fixed by its meta, and an upstream-builder asset that reads its Header value.
			const SGuid guid = SGuid::Parse(UpstreamGuid).value_or(SGuid {});
			const FString meta = FString::Format("FormatVersion: 1\nGuid: {}\n", guid.ToString());
			ASSERT_TRUE(platform::WriteFileBytes(
				FString::Format("{}.meta", FString::FromPath(source)).ToPath(),
				std::span<const uint8>(reinterpret_cast<const uint8*>(meta.CStr()), meta.Len()), true, &error))
				<< error.CStr();
			const FString downstream = FString::Format("upstream {}\n", guid.ToString());
			ASSERT_TRUE(platform::WriteFileBytes(
				Tree->Tree.ProjectContent() / FStringView("Data/Споживач.durup").ToPath(),
				std::span<const uint8>(reinterpret_cast<const uint8*>(downstream.CStr()), downstream.Len()), true,
				&error))
				<< error.CStr();
			DownstreamExpected.assign({ 'u', 'p', 's', 't', 'r', 'e', 'a', 'm', ':' });
			DownstreamExpected.insert(
				DownstreamExpected.end(), downstream.CStr(), downstream.CStr() + downstream.Len());
			const hash::SContentHash upstreamHash = hash::HashContent(Expected);
			DownstreamExpected.insert(
				DownstreamExpected.end(), std::begin(upstreamHash.Bytes), std::end(upstreamHash.Bytes));
			if (bWithSecondConsumer)
			{
				// Another reader of the same upstream, with other bytes of its own (a line the upstream builder skips).
				const FString second = FString::Format("upstream {}\nsecond consumer\n", guid.ToString());
				ASSERT_TRUE(platform::WriteFileBytes(
					Tree->Tree.ProjectContent() / FStringView("Data/Другий споживач.durup").ToPath(),
					std::span<const uint8>(reinterpret_cast<const uint8*>(second.CStr()), second.Len()), true, &error))
					<< error.CStr();
				SecondExpected.assign({ 'u', 'p', 's', 't', 'r', 'e', 'a', 'm', ':' });
				SecondExpected.insert(SecondExpected.end(), second.CStr(), second.CStr() + second.Len());
				SecondExpected.insert(
					SecondExpected.end(), std::begin(upstreamHash.Bytes), std::end(upstreamHash.Bytes));
			}
		}
		ASSERT_NO_FATAL_FAILURE(WriteMoreSources());

		ASSERT_TRUE(RegisterPipeline());
		bRegistered = true;
		ASSERT_TRUE(Ddc.Open(Tree->Tree.Root / FStringView("Кеш DDC 缓存").ToPath(), &error)) << error.CStr();
		Pool = std::make_unique<jobs::CWorkerPool>(
			jobs::SWorkerPoolDesc { .ThreadCount = PoolThreads, .Name = "FRT Durability" });
		SAssetRegistryDesc registryDesc;
		registryDesc.Mounts = std::make_shared<const CMountTable>(Tree->Resolve());
		registryDesc.Pool = Pool.get();
		Registry = std::make_unique<CAssetRegistry>(std::move(registryDesc));
		Registry->Start();
		ASSERT_TRUE(Registry->WaitForInitialScan(60.0));
		ASSERT_TRUE(test::WaitUntil([this]
		{
			Pool->PumpCompletions();
			Registry->Pump();
			return Registry->IsIdle();
		}, std::chrono::seconds(60)));
		Table.StartUp();
		bTableUp = true;
		Backend = platform::CreateBlockingIoBackend();
		Chunks = std::make_unique<CDdcChunkSource>(Ddc.GetRoot());
		Dispatcher = std::make_unique<CIoDispatcher>(*Backend, *Chunks, *Pool, &Heap);
		Catalog = std::make_unique<CRegistryCatalog>(*Registry);
		MakeService();
		Id = IdOf(AssetPath);
		ASSERT_TRUE(Id.IsValid());
		if (bWithDownstream)
		{
			DownstreamId = IdOf(DownstreamPath);
			ASSERT_TRUE(DownstreamId.IsValid());
		}
		if (bWithSecondConsumer)
		{
			SecondId = IdOf(SecondPath);
			ASSERT_TRUE(SecondId.IsValid());
		}
		if (bWithTwin)
		{
			TwinId = IdOf(TwinPath);
			ASSERT_TRUE(TwinId.IsValid());
		}
#endif
	}

	virtual void TearDown () override
	{
		DropManager();
		Writer.reset();
		Services.clear();
		Catalog.reset();
		if (Dispatcher)
		{
			Dispatcher->DrainForBarrier();
			(void)Dispatcher->DrainCompletions([] (SIoGroupResult&) {});
		}
		if (Pool)
		{
			Pool->CancelAllAndDrain();
		}
		Dispatcher.reset();
		Chunks.reset();
		ExtraChunks.clear();
		if (bTableUp)
		{
			(void)Table.ShutDown();
		}
		if (Registry)
		{
			Registry->ShutDown();
			Registry.reset();
		}
		Pool.reset();
		ExtraDdc.Close();
		Ddc.Close();
		if (bRegistered)
		{
			UnregisterPipeline();
		}
		Tree.reset();
	}

	// What a fixture adds to the project before the registry scans it.
	virtual void WriteMoreSources () {}

	// A service over the fixture's DDC and the project's BuildState - the state a start after a power loss finds - as the
	// editor makes it: the chunk source and the dispatcher, whose failed reads it closes. It replaces the previous one (one
	// writer of BuildState at a time), and the manager that used it.
	CBuildService& MakeService ()
	{
		DropManager();
		Writer.reset();
		SBuildServiceDesc desc;
		desc.Ddc = &Ddc;
		desc.Registry = Registry.get();
		desc.Pool = Pool.get();
		desc.ChunkSource = Chunks.get();
		desc.Dispatcher = Dispatcher.get();
		desc.Heap = &Heap;
		desc.StateRoot = Tree->Tree.ProjectDir();
		desc.bWriter = true;
		desc.Target = ETarget::Win64_D3D12;
		desc.VerifyPercent = ServiceVerifyPercent;
		desc.CommitOrder = ServiceCommitOrder;
		FString error;
		Writer = CreateBuildService(desc, &error);
		EXPECT_NE(Writer, nullptr) << error.CStr();
		Service = Writer.get();
		return *Service;
	}

	// A service over another DDC, empty, with no BuildState: the second cook of `cook --verify`, or (Ddc given) a tool
	// that finds steps through the DDC's manifests alone.
	CBuildService& MakeStatelessService (CDerivedDataCache& Over)
	{
		ExtraChunks.push_back(std::make_unique<CDdcChunkSource>(Over.GetRoot()));
		SBuildServiceDesc desc;
		desc.Ddc = &Over;
		desc.Registry = Registry.get();
		desc.Pool = Pool.get();
		desc.ChunkSource = ExtraChunks.back().get();
		desc.Heap = &Heap;
		desc.bWriter = false;
		desc.Target = ETarget::Win64_D3D12;
		FString error;
		Services.push_back(CreateBuildService(desc, &error));
		EXPECT_NE(Services.back(), nullptr) << error.CStr();
		return *Services.back();
	}

	CStreamableManager& MakeManager ()
	{
		DropManager();
		SStreamableDesc desc;
		desc.Catalog = Catalog.get();
		desc.Dispatcher = Dispatcher.get();
		desc.BuildProvider = Service;
		desc.AssetTypes = &Types.Registry;
		desc.WorkerPool = Pool.get();
		desc.Heap = &Heap;
		Manager = std::make_unique<CStreamableManager>(desc);
		test::CStreamableTestAccess::Engine(*Manager).SetDeterministic(false, 0u);
		return *Manager;
	}

	void DropManager ()
	{
		if (Manager)
		{
			test::CStreamableTestAccess::Engine(*Manager).UnloadAll();
			Manager.reset();
		}
	}

	void Pump ()
	{
		++Frame;
		test::CStreamableTestAccess::Engine(*Manager).Pump(SPumpParams { Frame, 1000.0 });
	}

	[[nodiscard]] SAssetId64 IdOf (FStringView MountPath) const
	{
		const CRegistryView& view = Registry->Live();
		SAssetData data;
		const std::optional<SRecordId> record = view.FindByPath(MountPath);
		return record && view.GetRecord(*record, data) ? data.Id64 : SAssetId64 {};
	}

	// The asset its build steps name (SBuildStepId::Asset): its GUID's text.
	[[nodiscard]] FString StepAssetOf (FStringView MountPath) const
	{
		const CRegistryView& view = Registry->Live();
		SAssetData data;
		const std::optional<SRecordId> record = view.FindByPath(MountPath);
		return record && view.GetRecord(*record, data) ? data.Id.Guid.ToString() : FString();
	}

	// The asset built (or found) once, then a new service over the BuildState that build left, as a restart would make:
	// its Ensure publishes the recorded locations without reading the record (the state hit). The one location, of the
	// one Header value, in a .val file of its own.
	SDdcValueLocation BuildThenRestart ()
	{
		EXPECT_EQ(Service->EnsureNow(Id), EEnsureResult::Ready);
		const std::vector<SDdcValueLocation> locations =
			Service->GetLocations(Id).value_or(std::vector<SDdcValueLocation>());
		EXPECT_EQ(locations.size(), 1u);
		MakeService();
		test::GCountingTestBuilder.ResetBuildCount();
		Ddc.ResetCounters();
		return locations.empty() ? SDdcValueLocation {} : locations[0];
	}

	// The one file below the DDC's Dir ("Records", "Manifests"): this project builds one step.
	[[nodiscard]] std::filesystem::path TheFileIn (FStringView Dir) const
	{
		const std::vector<std::filesystem::path> files = ListFiles(Ddc.GetRoot() / Dir.ToPath());
		EXPECT_EQ(files.size(), 1u) << FString(Dir).CStr();
		return files.empty() ? std::filesystem::path() : files[0];
	}

	// What a power loss after the last build left, the state hit's load of it, and what the repair must give: Ready in
	// one request, the builder's bytes, one read failure and one rebuild, no LOAD001, and the value file written again.
	void LoadAfterPowerLoss (EDamage ValueDamage, bool bZeroManifest)
	{
		SCOPED_TRACE(
			::testing::Message() << "the value " << DescribeDamage(ValueDamage)
				<< (bZeroManifest ? ", the manifest zero-filled" : ""));
		const SDdcValueLocation location = BuildThenRestart();
		ASSERT_TRUE(location.File.View().StartsWith("Values/")) << location.File.CStr();
		const std::filesystem::path value = Ddc.GetRoot() / location.File.ToPath();
		const uint64 valueSize = ReadBytes(value).size();
		ASSERT_TRUE(Damage(value, ValueDamage));
		ASSERT_TRUE(Damage(TheFileIn("Records"), EDamage::ZeroFilled));
		if (bZeroManifest)
		{
			ASSERT_TRUE(Damage(TheFileIn("Manifests"), EDamage::ZeroFilled));
		}

		CStreamableManager& manager = MakeManager();
		test::CLogCapture capture;
		const HAsset slot = test::LoadNowWithin(manager, Id, 10.0);
		Pump();
		EXPECT_TRUE(assets::detail::IsReady(slot)) << "Ready in one request";
		const auto* payload = static_cast<const test::STestBlob*>(assets::detail::GetPayload(slot));
		ASSERT_NE(payload, nullptr);
		EXPECT_TRUE(
			payload->Text.View()
			== FStringView(reinterpret_cast<const char*>(Expected.data()), static_cast<uint32>(Expected.size())))
			<< "the builder's bytes (" << payload->Text.Len() << " bytes)";
		EXPECT_EQ(manager.GetStats().ReadFailuresTotal, 1u);
		EXPECT_EQ(manager.GetStats().FailedTotal, 0u);
		EXPECT_EQ(Service->GetCounters().Misses, 1u);
		EXPECT_EQ(test::GCountingTestBuilder.GetBuildCount(), 1u) << "rebuilt once";
		for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
		{
			EXPECT_FALSE(entry.Line.Contains("LOAD001")) << entry.Line.CStr();
		}

		// The value file was written again, not reused: at the same content-addressed location, of its full size, and
		// its bytes hash to its name.
		EXPECT_EQ(Ddc.GetCounters().ValueWrites, 1u);
		EXPECT_EQ(Ddc.GetCounters().ValueWritesSkipped, 0u);
		EXPECT_TRUE(
			Service->GetLocations(Id).value_or(std::vector<SDdcValueLocation>())
			== std::vector<SDdcValueLocation> { location })
			<< "the same content-addressed location";
		EXPECT_EQ(ReadBytes(value).size(), valueSize);
		Ddc.SetVerifyValues(true);
		const std::optional<std::vector<uint8>> bytes = Ddc.ReadValue(location.RawHash, location.RawSize);
		ASSERT_TRUE(bytes.has_value()) << "the value file reads back against its raw hash";
		EXPECT_EQ(hash::HashContent(*bytes), location.RawHash);
		EXPECT_EQ(*bytes, Expected);
		DropManager();
	}

	SCookResult Cook (CBuildService& With, const std::filesystem::path& Output)
	{
		SCookDesc desc;
		desc.Registry = Registry.get();
		desc.Service = &With;
		desc.OutputDir = Output;
		return RunCook(desc);
	}

	std::unique_ptr<test::rules::CRulesTree> Tree;
	std::vector<uint8> Source;
	std::vector<uint8> Expected;   // the Header value the counting builder makes of Source
	bool bRegistered = false;
	CDerivedDataCache Ddc;
	CDerivedDataCache ExtraDdc;
	std::unique_ptr<jobs::CWorkerPool> Pool;
	std::unique_ptr<CAssetRegistry> Registry;
	CAssetHeap Heap;
	CSlotTable Table { 4096u };
	bool bTableUp = false;
	std::unique_ptr<platform::IIoBackend> Backend;
	std::unique_ptr<CDdcChunkSource> Chunks;
	std::vector<std::unique_ptr<CDdcChunkSource>> ExtraChunks;
	std::unique_ptr<CIoDispatcher> Dispatcher;
	std::unique_ptr<CRegistryCatalog> Catalog;
	std::unique_ptr<CBuildService> Writer;                  // MakeService's
	CBuildService* Service = nullptr;                       // Writer
	std::vector<std::unique_ptr<CBuildService>> Services;   // MakeStatelessService's
	test::STestAssetTypes Types;
	std::unique_ptr<CStreamableManager> Manager;
	uint64 Frame = 0u;
	SAssetId64 Id;
	bool bWithDownstream = false;   // (e): the counting asset is the upstream of an upstream-builder asset
	SAssetId64 DownstreamId;
	std::vector<uint8> DownstreamExpected;   // the Header value the upstream builder makes of it
	bool bWithSecondConsumer = false;        // (f)-(h): a second upstream-builder asset reads it too
	SAssetId64 SecondId;
	std::vector<uint8> SecondExpected;
	bool bWithTwin = false;   // (j): an asset with the counting asset's bytes, so its step's key
	SAssetId64 TwinId;
	float ServiceVerifyPercent = 0.0f;                      // MakeService's -Ddc:Verify
	std::optional<jobs::ECommitOrder> ServiceCommitOrder;   // ... and commit order (unset: the pool's)
	static constexpr uint32 PoolThreads = 4u;
};


// (e)'s fixture: the counting asset is the upstream another step reads (as a material's base: is). Its consumers' sources are
// touched before the restart (TouchTheConsumers), so their steps run on a worker and read the upstream (M9a decision 12).
class BuildServiceDurabilityUpstreamTest : public BuildServiceDurabilityTest
{
protected:
	BuildServiceDurabilityUpstreamTest () { bWithDownstream = true; }

	// Both built, the upstream ensured itself too (so its BuildState entry is Ok, as a start that loaded it leaves it), then
	// a new service over that BuildState: the upstream's step is a state hit that hands its summary on without reading
	// its record. Its value file and its record then zero-filled, as a power loss leaves them.
	void BuildThenDamageTheUpstream ()
	{
		ASSERT_EQ(Service->EnsureNow(Id), EEnsureResult::Ready);
		ASSERT_EQ(Service->EnsureNow(DownstreamId), EEnsureResult::Ready);
		if (bWithSecondConsumer)
		{
			ASSERT_EQ(Service->EnsureNow(SecondId), EEnsureResult::Ready);
		}
		const std::vector<SDdcValueLocation> locations =
			Service->GetLocations(Id).value_or(std::vector<SDdcValueLocation>());
		ASSERT_EQ(locations.size(), 1u);
		UpstreamLocation = locations[0];
		ASSERT_TRUE(UpstreamLocation.File.View().StartsWith("Values/")) << UpstreamLocation.File.CStr();
		ASSERT_NO_FATAL_FAILURE(TouchTheConsumers());
		MakeService();
		test::GCountingTestBuilder.ResetBuildCount();
		test::GUpstreamTestBuilder.ResetBuildCount();
		Ddc.ResetCounters();
		ASSERT_TRUE(Damage(Ddc.GetRoot() / UpstreamLocation.File.ToPath(), EDamage::ZeroFilled));
		ASSERT_TRUE(Damage(TheFileIn("Records/Test.Counting"), EDamage::ZeroFilled));
	}

	/**
	 * Each consumer's source written again with its own bytes - a write time two seconds on, the content as it was - and the
	 * registry told, so its step cannot take the main thread's fast path (the test importer hashes nothing, and its BuildState
	 * entry's source stamp is no longer the registry's) and runs on a worker, where it reads the upstream. Since M9a's Upstream rule
	 * (decision 12) a consumer whose own entry is current is a main-thread state hit that reads no upstream at all - rightly:
	 * its output is whole - so the cases of a consumer reading the damaged upstream give it a reason to go to a worker, as a
	 * VCS sync that rewrites unchanged files does.
	 */
	void TouchTheConsumers ()
	{
		std::vector<FString> paths { FString(DownstreamPath) };
		if (bWithSecondConsumer)
		{
			paths.emplace_back(SecondPath);
		}
		TouchSources(paths);
	}

	void TouchSources (const std::vector<FString>& Paths)
	{
		for (const FString& path : Paths)
		{
			const std::vector<uint8> bytes = ReadBytes(FileOf(path.View()));
			ASSERT_FALSE(bytes.empty());
			ASSERT_NO_FATAL_FAILURE(WriteSource(path.View(), bytes));
		}
		ASSERT_NO_FATAL_FAILURE(ScanSources(Paths));
	}

	[[nodiscard]] std::filesystem::path FileOf (FStringView MountPath) const
	{
		EXPECT_TRUE(MountPath.RemoveFromStart("/Project/"));
		return Tree->Tree.ProjectContent() / MountPath.ToPath();
	}

	void WriteSource (FStringView MountPath, const std::vector<uint8>& Bytes)
	{
		const std::filesystem::path file = FileOf(MountPath);
		FString error;
		ASSERT_TRUE(platform::WriteFileBytes(file, Bytes, true, &error)) << error.CStr();
		// The write time moved on explicitly: an in-place rewrite keeps the size and the identity, and NTFS stamps it from
		// the coarse system clock (1 to 15.6 ms ticks), so a fast run could otherwise rewrite within the tick of the
		// stamp BuildState recorded, leaving the consumer current on the main thread.
		std::error_code ec;
		const std::filesystem::file_time_type written = std::filesystem::last_write_time(file, ec);
		ASSERT_FALSE(ec) << ec.message();
		std::filesystem::last_write_time(file, written + std::chrono::seconds(2), ec);
		ASSERT_FALSE(ec) << ec.message();
	}

	void ScanSources (const std::vector<FString>& Paths)
	{
		ASSERT_TRUE(Registry->ScanPathsSynchronous(Paths, 60.0));
		ASSERT_TRUE(test::WaitUntil([this]
		{
			Pool->PumpCompletions();
			Registry->Pump();
			return Registry->IsIdle();
		}, std::chrono::seconds(60)));
	}

	// The upstream's value file was written again: it reads back against its raw hash, with the counting builder's bytes.
	void ExpectTheUpstreamRewritten ()
	{
		Ddc.SetVerifyValues(true);
		const std::optional<std::vector<uint8>> bytes =
			Ddc.ReadValue(UpstreamLocation.RawHash, UpstreamLocation.RawSize);
		ASSERT_TRUE(bytes.has_value()) << "the upstream's value file reads back against its raw hash";
		EXPECT_EQ(*bytes, Expected);
	}

	SDdcValueLocation UpstreamLocation;
};


// (f)-(i)'s fixture: two consumers of the counting asset, whose steps the read-source hook can hold.
class BuildServiceDurabilityTwoConsumersTest : public BuildServiceDurabilityUpstreamTest
{
protected:
	BuildServiceDurabilityTwoConsumersTest () { bWithSecondConsumer = true; }

	virtual void SetUp () override
	{
		for (SHold& hold : GHolds)
		{
			hold.Asset.Clear();
			hold.HeldRun = SecondRun;
			hold.LostFile.clear();
			hold.Runs.store(0u, std::memory_order_release);
			hold.bHeld.store(false, std::memory_order_release);
			hold.bRelease.store(false, std::memory_order_release);
		}
		BuildServiceDurabilityUpstreamTest::SetUp();
	}

	virtual void TearDown () override
	{
		for (SHold& hold : GHolds)
		{
			hold.bRelease.store(true, std::memory_order_release);   // a held step returns, so the service can go
		}
		BuildServiceDurabilityUpstreamTest::TearDown();
	}

	// Hold Which: the second run of MountPath's step - its restart once the upstream's step has finished - waits inside its
	// builder until Release(Which). Installs the hook on the service the test runs now.
	void HoldTheSecondRunOf (FStringView MountPath, uint32 Which = 0u) { HoldTheRunOf(MountPath, SecondRun, Which); }

	// The same for any run of the step's builder (FirstRun, SecondRun), or none (NoRun: they are only counted).
	void HoldTheRunOf (FStringView MountPath, uint32 HeldRun, uint32 Which)
	{
		GHolds[Which].Asset = StepAssetOf(MountPath);
		GHolds[Which].HeldRun = HeldRun;
		ASSERT_FALSE(GHolds[Which].Asset.IsEmpty());
		Service->SetReadSourceHookForTest(&HoldTheChosenRun);
	}

	static void Release (uint32 Which = 0u) { GHolds[Which].bRelease.store(true, std::memory_order_release); }

	// The builder runs of hold Which's step so far, the held one and those after it included.
	[[nodiscard]] static uint32 RunsOf (uint32 Which = 0u)
	{
		return GHolds[Which].Runs.load(std::memory_order_acquire);
	}

	// Pumps the service until Done (20 s at most). A step reaching the hook is no completion, which is what wakes
	// PumpUntil, so it is asked in short rounds.
	template <typename FDone>
	[[nodiscard]] bool PumpInShortRoundsUntil (FDone Done)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
		while (!Done() && std::chrono::steady_clock::now() < deadline)
		{
			(void)Service->PumpUntil(Done, 0.005);
		}
		return Done();
	}

	[[nodiscard]] bool PumpUntilHeld (uint32 Which = 0u)
	{
		return PumpInShortRoundsUntil([Which] { return GHolds[Which].bHeld.load(std::memory_order_acquire); });
	}

	// No failure kept beside its output, and its one published value is Bytes (by its raw hash and size: a consumer's small
	// value lies inside its record, which ReadValue does not read).
	void ExpectBuiltWithoutFailure (SAssetId64 Of, const std::vector<uint8>& Bytes, const char* Name)
	{
		SCOPED_TRACE(Name);
		FString why;
		EXPECT_FALSE(Service->GetFailure(Of, why)) << why.CStr();
		const std::vector<SDdcValueLocation> locations =
			Service->GetLocations(Of).value_or(std::vector<SDdcValueLocation>());
		ASSERT_EQ(locations.size(), 1u);
		EXPECT_EQ(locations[0].RawHash, hash::HashContent(Bytes));
		EXPECT_EQ(locations[0].RawSize, Bytes.size());
	}

	// One upstream repair (beside ReadFailures reported ones), the upstream built once, no step failure and no line of one.
	void ExpectOneRepairAndNoFailure (const test::CLogCapture& Capture, uint32 ReadFailures = 0u)
	{
		EXPECT_EQ(Service->GetCounters().Failed, 0u) << "no failure reached a request";
		EXPECT_EQ(Service->GetCounters().Misses, 1u + ReadFailures) << "one upstream repair";
		EXPECT_EQ(test::GCountingTestBuilder.GetBuildCount(), 1u) << "the upstream rebuilt once";
		for (const test::CLogCapture::SEntry& entry : Capture.GetEntries())
		{
			EXPECT_FALSE(entry.Line.Contains("LOAD00")) << entry.Line.CStr();
			EXPECT_FALSE(entry.Line.Contains("builder failed")) << entry.Line.CStr();
			EXPECT_FALSE(entry.Line.Contains("has no Header value")) << entry.Line.CStr();
		}
		ExpectTheUpstreamRewritten();
	}
};


/**
 * (l)-(o)'s fixture: a chain over the counting asset - the base reads it, the top reads the base, the last reads the top (a
 * material over a material over a material over a model) - beside the consumers above, a step that reads nothing, for a long
 * build, and one whose upstream no record has. The chain's stored values are files of their own (over 64 KiB), so they can be
 * lost behind whole records.
 */
class BuildServiceDurabilityChainTest : public BuildServiceDurabilityTwoConsumersTest
{
protected:
	static constexpr FStringLiteral BasePath = "/Project/Data/Основа.durup";
	static constexpr FStringLiteral TopPath = "/Project/Data/Верх 上.durup";
	static constexpr FStringLiteral LastPath = "/Project/Data/Останній.durup";
	static constexpr FStringLiteral LongPath = "/Project/Data/Довга збірка.durup";
	static constexpr FStringLiteral BrokenPath = "/Project/Data/Без основи.durup";

	virtual void WriteMoreSources () override
	{
		// A line the upstream builder skips, which zstd shrinks by a quarter at most.
		const auto filler = [] (uint64 Seed)
		{
			std::vector<uint8> bytes = NoiseBytes(SourceBytes, Seed);
			for (uint8& byte : bytes)
			{
				byte = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"[byte & 63u];
			}
			return bytes;
		};
		constexpr FStringLiteral baseGuid = "a1b2c3d4e5f640718293a4b5c6d7e8f9";
		constexpr FStringLiteral topGuid = "b2c3d4e5f6a74182a3b4c5d6e7f80910";
		struct SSource
		{
			FStringView File;
			FStringView Guid;       // its own, fixed by its meta; empty: a new one
			FStringView Upstream;   // empty: it reads none
		};
		const SSource sources[] = {
			{ "Data/Основа.durup", baseGuid, UpstreamGuid },
			{ "Data/Верх 上.durup", topGuid, baseGuid },
			{ "Data/Останній.durup", "", topGuid },
			{ "Data/Довга збірка.durup", "", "" },
			{ "Data/Без основи.durup", "", "c3d4e5f6a7b84293b4c5d6e7f8091a2b" },
		};
		uint64 seed = 0xC4A1u;
		for (const SSource& source : sources)
		{
			const std::filesystem::path file = Tree->Tree.ProjectContent() / source.File.ToPath();
			const FString line =
				source.Upstream.IsEmpty() ? FString() : FString::Format("upstream {}\n", source.Upstream);
			std::vector<uint8> bytes(line.CStr(), line.CStr() + line.Len());
			const std::vector<uint8> rest = filler(++seed);
			bytes.insert(bytes.end(), rest.begin(), rest.end());
			FString error;
			ASSERT_TRUE(platform::WriteFileBytes(file, bytes, true, &error)) << error.CStr();
			if (!source.Guid.IsEmpty())
			{
				const FString meta = FString::Format("FormatVersion: 1\nGuid: {}\n", source.Guid);
				ASSERT_TRUE(platform::WriteFileBytes(
					FString::Format("{}.meta", FString::FromPath(file)).ToPath(),
					std::span<const uint8>(reinterpret_cast<const uint8*>(meta.CStr()), meta.Len()), true, &error))
					<< error.CStr();
			}
		}
	}

	virtual void SetUp () override
	{
		BuildServiceDurabilityTwoConsumersTest::SetUp();
		if (Registry)
		{
			BaseId = IdOf(BasePath);
			TopId = IdOf(TopPath);
			LastId = IdOf(LastPath);
			LongId = IdOf(LongPath);
			BrokenId = IdOf(BrokenPath);
			ASSERT_TRUE(
				BaseId.IsValid() && TopId.IsValid() && LastId.IsValid() && LongId.IsValid() && BrokenId.IsValid());
		}
	}

	// These built, their sources Touched (TouchSources: their steps run on a worker and read their upstreams), then a new
	// service over that BuildState, as a restart makes.
	void BuildThenRestart (std::initializer_list<SAssetId64> Built, const std::vector<FString>& Touched)
	{
		for (const SAssetId64 id : Built)
		{
			ASSERT_EQ(Service->EnsureNow(id), EEnsureResult::Ready);
			if (id != SecondId)   // whose small value lies inside its record
			{
				ExpectStored(id);
			}
		}
		const std::vector<SDdcValueLocation> locations =
			Service->GetLocations(Id).value_or(std::vector<SDdcValueLocation>());
		ASSERT_EQ(locations.size(), 1u);
		UpstreamLocation = locations[0];
		if (!Touched.empty())
		{
			ASSERT_NO_FATAL_FAILURE(TouchSources(Touched));
		}
		MakeService();
		test::GCountingTestBuilder.ResetBuildCount();
		test::GUpstreamTestBuilder.ResetBuildCount();
		Ddc.ResetCounters();
	}

	void DamageTheUpstream ()
	{
		ASSERT_TRUE(Damage(Ddc.GetRoot() / UpstreamLocation.File.ToPath(), EDamage::ZeroFilled));
		ASSERT_TRUE(Damage(TheFileIn("Records/Test.Counting"), EDamage::ZeroFilled));
	}

	// Every file below the DDC's Dir gone: "Values" alone leaves them behind whole records.
	void LoseTheFilesIn (FStringView Dir)
	{
		const std::vector<std::filesystem::path> files = ListFiles(Ddc.GetRoot() / Dir.ToPath());
		ASSERT_FALSE(files.empty());
		for (const std::filesystem::path& file : files)
		{
			std::error_code ec;
			ASSERT_TRUE(std::filesystem::remove(file, ec)) << ec.message();
		}
	}

	// Of's stored value gone behind its whole record and its current BuildState entry, whose location is published.
	void LoseTheValueOf (SAssetId64 Of)
	{
		ASSERT_EQ(Service->EnsureNow(Of), EEnsureResult::Ready);
		const std::vector<SDdcValueLocation> locations =
			Service->GetLocations(Of).value_or(std::vector<SDdcValueLocation>());
		ASSERT_EQ(locations.size(), 1u);
		ASSERT_TRUE(locations[0].File.View().StartsWith("Values/")) << locations[0].File.CStr();
		std::error_code ec;
		ASSERT_TRUE(std::filesystem::remove(Ddc.GetRoot() / locations[0].File.ToPath(), ec)) << ec.message();
	}

	// MountPath's source saved with a line that names an upstream no record has: its builder fails.
	void BreakTheSource (FStringView MountPath)
	{
		const std::vector<uint8> bytes = ReadBytes(FileOf(MountPath));
		const FStringView line = "upstream c3d4e5f6a7b84293b4c5d6e7f8091a2b\n";
		std::vector<uint8> broken(line.GetData(), line.GetData() + line.Len());
		broken.insert(broken.end(), bytes.begin(), bytes.end());
		ASSERT_NO_FATAL_FAILURE(WriteSource(MountPath, broken));
		ASSERT_NO_FATAL_FAILURE(ScanSources({ FString(MountPath) }));
	}

	// Its one published value is a whole file of the DDC, so its load reads it.
	void ExpectStored (SAssetId64 Of)
	{
		const std::vector<SDdcValueLocation> locations =
			Service->GetLocations(Of).value_or(std::vector<SDdcValueLocation>());
		ASSERT_EQ(locations.size(), 1u);
		ASSERT_TRUE(locations[0].File.View().StartsWith("Values/")) << locations[0].File.CStr();
		EXPECT_TRUE(Ddc.ReadValue(locations[0].RawHash, locations[0].RawSize).has_value())
			<< locations[0].File.CStr() << " does not read back";
	}

	// Asked for again (once at most: the answer is Building until its request commits), Ready, stored, and no failure kept.
	void ExpectReadyAndStored (SAssetId64 Of, const char* Name)
	{
		SCOPED_TRACE(Name);
		EXPECT_EQ(Service->EnsureNow(Of, EBuildPriority::Visible, EBuildCheck::None, 20.0), EEnsureResult::Ready);
		FString why;
		EXPECT_FALSE(Service->GetFailure(Of, why)) << why.CStr();
		ExpectStored(Of);
	}

	/**
	 * Everything the pool's Free workers (the others are held) were given has run to its end and reached its owner, and what
	 * that started too, some steps deep: Free tasks behind all of it, at the pool's lowest priority, that wait for each
	 * other - so every free worker is at one of them, and whatever it ran before has returned - several times over.
	 */
	void Settle (uint32 Free)
	{
		for (uint32 round = 0u; round < 12u; ++round)
		{
			struct SMeeting
			{
				std::atomic<uint32> Arrived { 0u };
				std::atomic<uint32> Delivered { 0u };
			};
			const auto meeting = std::make_shared<SMeeting>();
			for (uint32 i = 0u; i < Free; ++i)
			{
				Pool->Submit(jobs::EWorkPriority::Low, jobs::NoCancelGroup, [meeting, Free] ()
				{
					meeting->Arrived.fetch_add(1u);
					const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
					while (meeting->Arrived.load() < Free && std::chrono::steady_clock::now() < deadline)
					{
						std::this_thread::yield();
					}
				}, [meeting] () { meeting->Delivered.fetch_add(1u); });
			}
			ASSERT_TRUE(PumpInShortRoundsUntil([&] { return meeting->Delivered.load() == Free; }));
			ASSERT_EQ(meeting->Arrived.load(), Free);
		}
	}

	/**
	 * (l), as a start with an empty DDC meets it: a consumer finds the upstream damaged and has it rebuilt - held - while the
	 * base's step, planned before, still holds the damaged output's summary; the top, asked for only now, joins that step.
	 * The base then fails on the damage, and the top with it, with no repair armed since its request and none found by its own.
	 */
	void AskForTheTopWhileTheBaseRestsOnTheDamage (EBuildCheck Check)
	{
		ASSERT_NO_FATAL_FAILURE(
			BuildThenRestart({ Id, SecondId, BaseId, TopId }, { FString(SecondPath), FString(BasePath) }));
		ASSERT_NO_FATAL_FAILURE(DamageTheUpstream());
		ASSERT_NO_FATAL_FAILURE(HoldTheRunOf(BasePath, SecondRun, 0u));
		ASSERT_NO_FATAL_FAILURE(HoldTheRunOf(AssetPath, FirstRun, 1u));
		ASSERT_NO_FATAL_FAILURE(HoldTheRunOf(TopPath, NoRun, 2u));
		test::CLogCapture capture;
		EXPECT_EQ(Service->Ensure(BaseId, EBuildPriority::Visible), EEnsureResult::Building);
		ASSERT_TRUE(PumpUntilHeld(0u)) << "the base's restart is held";
		EXPECT_EQ(Service->Ensure(SecondId, EBuildPriority::Visible), EEnsureResult::Building);
		ASSERT_TRUE(PumpUntilHeld(1u)) << "the upstream's rebuild is held";
		ASSERT_EQ(Service->GetCounters().Misses, 1u) << "its repair is armed";

		// A load of the top whose read failed (nothing of it may serve until it is built again), or its determinism check.
		const bool bLoad = Check == EBuildCheck::None;
		EXPECT_EQ(
			bLoad ? Service->ReportReadFailure(TopId) : Service->Ensure(TopId, EBuildPriority::Visible, Check),
			EEnsureResult::Building);
		ASSERT_NO_FATAL_FAILURE(Settle(2u));
		ASSERT_EQ(RunsOf(2u), 1u) << "the top's step waits for the base's";

		// The base fails, and in the same round the top; the base's own request has run again once its builder has.
		Release(0u);
		ASSERT_TRUE(PumpInShortRoundsUntil([] { return RunsOf(0u) >= 3u; })) << "the base's request ran again";
		Release(1u);
		EXPECT_EQ(Service->EnsureNow(TopId, EBuildPriority::Visible, Check, 20.0), EEnsureResult::Ready);
		FString why;
		EXPECT_FALSE(Service->GetFailure(TopId, why)) << why.CStr();
		if (bLoad)
		{
			ExpectReadyAndStored(TopId, "the top");
		}
		else
		{
			EXPECT_EQ(Service->GetCounters().DeterminismChecks, 1u) << "one verdict";
			EXPECT_EQ(Service->GetCounters().DeterminismMismatches, 0u);
		}
		ExpectReadyAndStored(BaseId, "the base");
		EXPECT_EQ(Service->EnsureNow(SecondId, EBuildPriority::Visible, EBuildCheck::None, 20.0), EEnsureResult::Ready);
		ExpectBuiltWithoutFailure(SecondId, SecondExpected, "the consumer");
		ExpectOneRepairAndNoFailure(capture, bLoad ? 1u : 0u);
	}

	SAssetId64 BaseId;
	SAssetId64 TopId;
	SAssetId64 LastId;
	SAssetId64 LongId;
	SAssetId64 BrokenId;
};
}


TEST_F(BuildServiceDurabilityTest, AZeroFilledValueAndRecordBehindAStateHitLoadReadyInOneRequest)
{
	LoadAfterPowerLoss(EDamage::ZeroFilled, false);
}

TEST_F(BuildServiceDurabilityTest, ATornOrTruncatedValueBehindAZeroFilledRecordLoadsReadyInOneRequest)
{
	LoadAfterPowerLoss(EDamage::Torn, false);
	LoadAfterPowerLoss(EDamage::Truncated, false);
}

TEST_F(BuildServiceDurabilityTest, AZeroFilledValueAndRecordBehindAStateHitCookWithOneRetryAndTheRightChunk)
{
	const std::filesystem::path output = GetCookedDir(Tree->Tree.ProjectDir(), ETarget::Win64_D3D12);
	const SCookResult good = Cook(*Service, output);
	ASSERT_TRUE(good.bSucceeded) << DescribeProblems(good.Problems).CStr();
	ASSERT_EQ(good.Retried, 0u);

	const SDdcValueLocation location = BuildThenRestart();
	ASSERT_TRUE(Damage(Ddc.GetRoot() / location.File.ToPath(), EDamage::ZeroFilled));
	ASSERT_TRUE(Damage(TheFileIn("Records"), EDamage::ZeroFilled));

	const SCookResult retried = Cook(*Service, output);
	ASSERT_TRUE(retried.bSucceeded) << DescribeProblems(retried.Problems).CStr();
	EXPECT_TRUE(retried.Problems.empty()) << "no BUILD001: " << DescribeProblems(retried.Problems).CStr();
	EXPECT_EQ(retried.Retried, 1u);
	EXPECT_EQ(retried.Builds.Misses, 1u) << "one ReportReadFailure";
	EXPECT_EQ(retried.Builds.Builds, 1u) << "the counting builder ran again for it";

	// The package's chunk holds the builder's bytes: the cooker re-hashed the value it copied from the rewritten file.
	const std::vector<uint8> chunk = ReadBytes(output / "Content" / GetLooseChunkPath(Id).ToPath());
	EXPECT_NE(std::search(chunk.begin(), chunk.end(), Expected.begin(), Expected.end()), chunk.end())
		<< chunk.size() << " bytes";

	// `cook --verify`: a cook from an empty DDC of its own, without BuildState, is byte-identical.
	FString error;
	ASSERT_TRUE(ExtraDdc.Open(Tree->Tree.Root / FStringView("Порожній DDC").ToPath(), &error)) << error.CStr();
	const std::filesystem::path verify = Tree->Tree.Root / FStringView("Кук перевірки").ToPath();
	const SCookResult fresh = Cook(MakeStatelessService(ExtraDdc), verify);
	ASSERT_TRUE(fresh.bSucceeded) << DescribeProblems(fresh.Problems).CStr();
	EXPECT_EQ(fresh.CookId, retried.CookId);
	EXPECT_TRUE(SameFiles(output, verify));
}

TEST_F(BuildServiceDurabilityTest, AZeroFilledManifestBesideThemIsAMissAndIsWrittenAgain)
{
	LoadAfterPowerLoss(EDamage::ZeroFilled, true);
	EXPECT_EQ(Ddc.GetCounters().CorruptFilesDeleted, 1u) << "the manifest, found by the rebuild's AddToManifest";

	// A service without BuildState over the same DDC finds the step through the manifest the rebuild wrote: a DDC hit.
	CBuildService& stateless = MakeStatelessService(Ddc);
	test::GCountingTestBuilder.ResetBuildCount();
	EXPECT_EQ(stateless.EnsureNow(Id), EEnsureResult::Ready);
	EXPECT_EQ(stateless.GetCounters().DdcHits, 1u);
	EXPECT_EQ(test::GCountingTestBuilder.GetBuildCount(), 0u);
}

TEST_F(BuildServiceDurabilityUpstreamTest, AConsumerOfAZeroFilledUpstreamBehindAStateHitLoadsReadyInOneRequest)
{
	ASSERT_NO_FATAL_FAILURE(BuildThenDamageTheUpstream());

	CStreamableManager& manager = MakeManager();
	test::CLogCapture capture;
	const HAsset slot = test::LoadNowWithin(manager, DownstreamId, 10.0);
	Pump();
	EXPECT_TRUE(assets::detail::IsReady(slot)) << "Ready in one request";
	const auto* payload = static_cast<const test::STestBlob*>(assets::detail::GetPayload(slot));
	ASSERT_NE(payload, nullptr);
	EXPECT_TRUE(
		payload->Text.View() == FStringView(
			reinterpret_cast<const char*>(DownstreamExpected.data()), static_cast<uint32>(DownstreamExpected.size())))
		<< "the consumer's bytes (" << payload->Text.Len() << " bytes)";
	EXPECT_EQ(manager.GetStats().FailedTotal, 0u);
	EXPECT_EQ(manager.GetStats().ReadFailuresTotal, 0u) << "the consumer's own value was never damaged";
	EXPECT_EQ(Service->GetCounters().Failed, 0u) << "no failure reached the request";
	EXPECT_EQ(Service->GetCounters().Misses, 1u) << "one upstream repair";
	EXPECT_EQ(test::GCountingTestBuilder.GetBuildCount(), 1u) << "the upstream rebuilt once";
	for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
	{
		EXPECT_FALSE(entry.Line.Contains("LOAD00")) << entry.Line.CStr();
		EXPECT_FALSE(entry.Line.Contains("builder failed")) << entry.Line.CStr();
	}
	EXPECT_EQ(Ddc.GetCounters().ValueWritesSkipped, 0u) << "the rebuild overwrote the damaged value file";
	ExpectTheUpstreamRewritten();
	DropManager();
}

TEST_F(BuildServiceDurabilityUpstreamTest, AConsumerOfAZeroFilledUpstreamBehindAStateHitCooksWithoutBuild001)
{
	ASSERT_NO_FATAL_FAILURE(BuildThenDamageTheUpstream());

	const std::filesystem::path output = GetCookedDir(Tree->Tree.ProjectDir(), ETarget::Win64_D3D12);
	const SCookResult cooked = Cook(*Service, output);
	ASSERT_TRUE(cooked.bSucceeded) << DescribeProblems(cooked.Problems).CStr();
	EXPECT_TRUE(cooked.Problems.empty()) << "no BUILD001: " << DescribeProblems(cooked.Problems).CStr();
	EXPECT_EQ(cooked.Builds.Misses, 1u) << "one repair: the consumer's upstream read, or the upstream's own copy";
	EXPECT_EQ(test::GCountingTestBuilder.GetBuildCount(), 1u) << "the upstream rebuilt once";
	ExpectTheUpstreamRewritten();

	// Both chunks hold their builders' bytes (the cooker re-hashed every value it copied).
	const std::vector<uint8> upstream = ReadBytes(output / "Content" / GetLooseChunkPath(Id).ToPath());
	EXPECT_NE(std::search(upstream.begin(), upstream.end(), Expected.begin(), Expected.end()), upstream.end())
		<< upstream.size() << " bytes";
	const std::vector<uint8> consumer = ReadBytes(output / "Content" / GetLooseChunkPath(DownstreamId).ToPath());
	EXPECT_NE(
		std::search(consumer.begin(), consumer.end(), DownstreamExpected.begin(), DownstreamExpected.end()),
		consumer.end())
		<< consumer.size() << " bytes";

	// `cook --verify`: a cook from an empty DDC of its own, without BuildState, is byte-identical.
	FString error;
	ASSERT_TRUE(ExtraDdc.Open(Tree->Tree.Root / FStringView("Порожній DDC").ToPath(), &error)) << error.CStr();
	const std::filesystem::path verify = Tree->Tree.Root / FStringView("Кук перевірки").ToPath();
	const SCookResult fresh = Cook(MakeStatelessService(ExtraDdc), verify);
	ASSERT_TRUE(fresh.bSucceeded) << DescribeProblems(fresh.Problems).CStr();
	EXPECT_EQ(fresh.CookId, cooked.CookId);
	EXPECT_TRUE(SameFiles(output, verify));
}

TEST_F(
	BuildServiceDurabilityTwoConsumersTest,
	AConsumerRetriedWhileAnotherHoldsTheUpstreamsStaleStepGetsTheRebuiltUpstream)
{
	ASSERT_NO_FATAL_FAILURE(BuildThenDamageTheUpstream());
	ASSERT_NO_FATAL_FAILURE(HoldTheSecondRunOf(SecondPath));
	test::CLogCapture capture;

	// The second consumer first: the upstream's state hit hands on the summary of its damaged record, and the consumer's
	// restart is held inside its builder, so its needs keep that finished step answering the upstream's key.
	EXPECT_EQ(Service->Ensure(SecondId, EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_TRUE(PumpUntilHeld()) << "the second consumer's restart is held";

	// The first consumer finds that record damaged and fails; its request runs again, and must get the upstream rebuilt
	// rather than the held step's output a second time.
	EXPECT_EQ(Service->EnsureNow(DownstreamId, EBuildPriority::Visible, EBuildCheck::None, 20.0), EEnsureResult::Ready);
	ExpectBuiltWithoutFailure(DownstreamId, DownstreamExpected, "the first consumer");

	// The held one reads the upstream's record, rebuilt at the same key by then.
	Release();
	EXPECT_EQ(Service->EnsureNow(SecondId, EBuildPriority::Visible, EBuildCheck::None, 20.0), EEnsureResult::Ready);
	ExpectBuiltWithoutFailure(SecondId, SecondExpected, "the second consumer");
	ExpectOneRepairAndNoFailure(capture);
}

TEST_F(BuildServiceDurabilityTwoConsumersTest, AConsumerWhoseRequestCommitsBeforeTheUpstreamsOwnIsRunAgainWithItRebuilt)
{
	// -Ddc:Verify=100 sends the upstream's own Ensure to a step (its fast path is refused), and the sequence commit order
	// commits the consumer's earlier request before the upstream's.
	ServiceVerifyPercent = 100.0f;
	ServiceCommitOrder = jobs::ECommitOrder::Sequence;
	ASSERT_NO_FATAL_FAILURE(BuildThenDamageTheUpstream());
	ASSERT_NO_FATAL_FAILURE(HoldTheSecondRunOf(DownstreamPath));
	test::CLogCapture capture;

	// The consumer's restart is held after the upstream's step handed the damaged record's summary on; the upstream's own
	// request then joins that finished step, and waits to commit after the consumer's.
	EXPECT_EQ(Service->Ensure(DownstreamId, EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_TRUE(PumpUntilHeld()) << "the consumer's restart is held";
	EXPECT_EQ(Service->Ensure(Id, EBuildPriority::Visible), EEnsureResult::Building);

	// The consumer fails on the damaged record while the upstream's request is still open: the repair is armed then, and
	// that request's commit leaves it armed, so the consumer's request runs once more and gets the upstream rebuilt.
	Release();
	EXPECT_EQ(Service->EnsureNow(DownstreamId, EBuildPriority::Visible, EBuildCheck::None, 20.0), EEnsureResult::Ready);
	EXPECT_EQ(Service->EnsureNow(Id, EBuildPriority::Visible, EBuildCheck::None, 20.0), EEnsureResult::Ready);
	ExpectBuiltWithoutFailure(DownstreamId, DownstreamExpected, "the consumer");
	ExpectBuiltWithoutFailure(Id, Expected, "the upstream");
	// Its step's builder ran four times: needs, the failed read, and once more after the repair (needs, then -Ddc:Verify's
	// build of the state hit). A repair skipped or ended by the upstream's commit costs a second retry: six.
	EXPECT_EQ(RunsOf(), 4u);
	EXPECT_EQ(Service->GetCounters().VerifyMismatches, 0u);
	ExpectOneRepairAndNoFailure(capture);
}

TEST_F(BuildServiceDurabilityTwoConsumersTest, AConsumerRequestedAfterTheRepairThatStillReadsTheStaleStepRunsAgain)
{
	// As the case above, with the second consumer's restart held too: its request, made before the upstream's, keeps that
	// one from committing (sequence order) while the first consumer's request runs again.
	ServiceVerifyPercent = 100.0f;
	ServiceCommitOrder = jobs::ECommitOrder::Sequence;
	ASSERT_NO_FATAL_FAILURE(BuildThenDamageTheUpstream());
	ASSERT_NO_FATAL_FAILURE(HoldTheSecondRunOf(DownstreamPath, 0u));
	ASSERT_NO_FATAL_FAILURE(HoldTheSecondRunOf(SecondPath, 1u));
	test::CLogCapture capture;

	// Requested in this order: the first consumer, the second, the upstream, whose request joins the finished step both
	// consumers' held restarts read.
	EXPECT_EQ(Service->Ensure(DownstreamId, EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_TRUE(PumpUntilHeld(0u)) << "the first consumer's restart is held";
	EXPECT_EQ(Service->Ensure(SecondId, EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_TRUE(PumpUntilHeld(1u)) << "the second consumer's restart is held";
	EXPECT_EQ(Service->Ensure(Id, EBuildPriority::Visible), EEnsureResult::Building);

	// The first consumer fails and commits, which arms the repair; its request runs again while the upstream's own still
	// holds the finished step, so that run reads the stale output too and fails (in the microseconds after its builder
	// passes the hook; the settle leaves it far more). It commits after the others, with no repair armed since it was
	// requested: it runs again because it found the upstream damaged itself.
	Release(0u);
	ASSERT_TRUE(PumpInShortRoundsUntil([] { return RunsOf(0u) >= 4u; })) << "the first consumer's request ran again";
	const auto settled = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
	(void)PumpInShortRoundsUntil([settled] { return std::chrono::steady_clock::now() >= settled; });
	Release(1u);
	EXPECT_EQ(Service->EnsureNow(DownstreamId, EBuildPriority::Visible, EBuildCheck::None, 20.0), EEnsureResult::Ready);
	EXPECT_EQ(Service->EnsureNow(SecondId, EBuildPriority::Visible, EBuildCheck::None, 20.0), EEnsureResult::Ready);
	EXPECT_EQ(Service->EnsureNow(Id, EBuildPriority::Visible, EBuildCheck::None, 20.0), EEnsureResult::Ready);
	ExpectBuiltWithoutFailure(DownstreamId, DownstreamExpected, "the first consumer");
	ExpectBuiltWithoutFailure(SecondId, SecondExpected, "the second consumer");
	ExpectBuiltWithoutFailure(Id, Expected, "the upstream");
	ExpectOneRepairAndNoFailure(capture);
}

TEST_F(BuildServiceDurabilityTwoConsumersTest, AnUpstreamLoadedWhileAConsumerHoldsItsStaleStepIsRebuiltInOneRequest)
{
	ASSERT_NO_FATAL_FAILURE(BuildThenDamageTheUpstream());
	ASSERT_NO_FATAL_FAILURE(HoldTheSecondRunOf(DownstreamPath));
	CStreamableManager& manager = MakeManager();
	test::CLogCapture capture;

	// A consumer's restart is held, so its needs keep the upstream's finished step (the stale summary) answering its key.
	EXPECT_EQ(Service->Ensure(DownstreamId, EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_TRUE(PumpUntilHeld()) << "the consumer's restart is held";

	// The upstream's own load: its state hit's read fails, and the rebuild after it must not join that finished step.
	const HAsset slot = test::LoadNowWithin(manager, Id, 10.0);
	Pump();
	EXPECT_TRUE(assets::detail::IsReady(slot)) << "Ready in one request";
	const auto* payload = static_cast<const test::STestBlob*>(assets::detail::GetPayload(slot));
	ASSERT_NE(payload, nullptr);
	EXPECT_TRUE(
		payload->Text.View()
		== FStringView(reinterpret_cast<const char*>(Expected.data()), static_cast<uint32>(Expected.size())))
		<< "the builder's bytes (" << payload->Text.Len() << " bytes)";
	EXPECT_EQ(manager.GetStats().ReadFailuresTotal, 1u);
	EXPECT_EQ(manager.GetStats().FailedTotal, 0u);

	Release();
	EXPECT_EQ(Service->EnsureNow(DownstreamId, EBuildPriority::Visible, EBuildCheck::None, 20.0), EEnsureResult::Ready);
	ExpectBuiltWithoutFailure(DownstreamId, DownstreamExpected, "the consumer");
	ExpectOneRepairAndNoFailure(capture);
	DropManager();
}

TEST_F(BuildServiceDurabilityChainTest, ALoadAskedForAfterTheRepairThatJoinsAStepRestingOnTheDamageRunsAgain)
{
	AskForTheTopWhileTheBaseRestsOnTheDamage(EBuildCheck::None);
}

TEST_F(
	BuildServiceDurabilityChainTest, ADeterminismCheckAskedForAfterTheRepairThatJoinsAStepRestingOnTheDamageRunsAgain)
{
	AskForTheTopWhileTheBaseRestsOnTheDamage(EBuildCheck::Determinism);
}

TEST_F(BuildServiceDurabilityChainTest, ARequestRunAgainDoesNotFailOnTheFailedStepAnotherRequestStillHolds)
{
	// The sequence order: the top commits first, then a long build, then the base, which the top's step made and the base's
	// own request joined. The top's request runs again while the long build still keeps the failed base's request waiting.
	ServiceCommitOrder = jobs::ECommitOrder::Sequence;
	ASSERT_NO_FATAL_FAILURE(BuildThenRestart({ Id, BaseId, TopId }, { FString(BasePath), FString(TopPath) }));
	ASSERT_NO_FATAL_FAILURE(DamageTheUpstream());
	ASSERT_NO_FATAL_FAILURE(HoldTheRunOf(BasePath, SecondRun, 0u));
	ASSERT_NO_FATAL_FAILURE(HoldTheRunOf(LongPath, FirstRun, 1u));
	ASSERT_NO_FATAL_FAILURE(HoldTheRunOf(TopPath, NoRun, 2u));
	test::CLogCapture capture;
	EXPECT_EQ(Service->Ensure(TopId, EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_TRUE(PumpUntilHeld(0u)) << "the base's restart is held";
	EXPECT_EQ(Service->Ensure(LongId, EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_TRUE(PumpUntilHeld(1u)) << "the long build is held";
	EXPECT_EQ(Service->Ensure(BaseId, EBuildPriority::Visible), EEnsureResult::Building);

	Release(0u);
	ASSERT_TRUE(PumpInShortRoundsUntil([] { return RunsOf(2u) >= 2u; })) << "the top's request ran again";
	ASSERT_NO_FATAL_FAILURE(Settle(3u));
	Release(1u);
	ExpectReadyAndStored(TopId, "the top");
	ExpectReadyAndStored(LongId, "the long build");
	ExpectReadyAndStored(BaseId, "the base");
	ExpectOneRepairAndNoFailure(capture);
}

TEST_F(BuildServiceDurabilityChainTest, ARequestMadeAfterTheRepairDoesNotFailOnAStepThatHasFailedAlready)
{
	// The sequence order: a consumer commits first and has the repair armed; the base has failed on the damage by then, and
	// its request waits behind a long build. The top is asked for after all that.
	ServiceCommitOrder = jobs::ECommitOrder::Sequence;
	ASSERT_NO_FATAL_FAILURE(BuildThenRestart(
		{ Id, SecondId, BaseId, TopId }, { FString(SecondPath), FString(BasePath), FString(TopPath) }));
	ASSERT_NO_FATAL_FAILURE(DamageTheUpstream());
	ASSERT_NO_FATAL_FAILURE(HoldTheRunOf(SecondPath, SecondRun, 0u));
	ASSERT_NO_FATAL_FAILURE(HoldTheRunOf(LongPath, FirstRun, 1u));
	test::CLogCapture capture;
	EXPECT_EQ(Service->Ensure(SecondId, EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_TRUE(PumpUntilHeld(0u)) << "the consumer's restart is held";
	EXPECT_EQ(Service->Ensure(LongId, EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_TRUE(PumpUntilHeld(1u)) << "the long build is held";
	EXPECT_EQ(Service->Ensure(BaseId, EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_NO_FATAL_FAILURE(Settle(2u));   // the base has failed on the damage
	EXPECT_EQ(Service->GetCounters().Misses, 0u) << "no commit has armed a repair yet";
	Release(0u);
	ASSERT_TRUE(PumpInShortRoundsUntil([this] { return Service->GetCounters().Misses == 1u; }))
		<< "the consumer's commit arms it";

	EXPECT_EQ(Service->Ensure(TopId, EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_NO_FATAL_FAILURE(Settle(3u));
	Release(1u);
	ExpectReadyAndStored(TopId, "the top");
	ExpectReadyAndStored(BaseId, "the base");
	EXPECT_EQ(Service->EnsureNow(SecondId, EBuildPriority::Visible, EBuildCheck::None, 20.0), EEnsureResult::Ready);
	ExpectBuiltWithoutFailure(SecondId, SecondExpected, "the consumer");
	ExpectReadyAndStored(LongId, "the long build");
	ExpectOneRepairAndNoFailure(capture);
}

TEST_F(BuildServiceDurabilityChainTest, AChainOfThreeLostValuesBelowALoadHealsWithinItsRuns)
{
	// Every value file is gone behind records that are whole, so each step of the chain is a state hit until the one above
	// it reads its value: the last reads the top's, whose rebuild reads the base's, whose rebuild reads the counting asset's.
	ASSERT_NO_FATAL_FAILURE(BuildThenRestart({ Id, BaseId, TopId, LastId }, {}));
	ASSERT_NO_FATAL_FAILURE(LoseTheFilesIn("Values"));
	test::CLogCapture capture;
	EXPECT_EQ(Service->ReportReadFailure(LastId), EEnsureResult::Building);
	ExpectReadyAndStored(LastId, "the last");
	EXPECT_EQ(Service->GetCounters().Misses, 4u) << "the reported one, and one repair a level";
	EXPECT_EQ(test::GCountingTestBuilder.GetBuildCount(), 1u);
	ExpectReadyAndStored(TopId, "the top");
	ExpectReadyAndStored(BaseId, "the base");
	ExpectReadyAndStored(Id, "the counting asset");
	EXPECT_EQ(Service->GetCounters().Misses, 4u) << "nothing was left to repair";
	EXPECT_EQ(test::GCountingTestBuilder.GetBuildCount(), 1u) << "nothing was built again";
	EXPECT_EQ(Service->GetCounters().Failed, 0u);
	for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
	{
		EXPECT_FALSE(entry.Line.Contains("has no Header value")) << entry.Line.CStr();
	}
}

TEST_F(BuildServiceDurabilityChainTest, AnAssetsRebuildThatANeedPlansWhileItsOwnRequestWaitsIsNotLost)
{
	// An empty DDC beside a kept BuildState, the sequence order: behind a long build wait the rebuild of the base, whose read
	// failed and whose step failed on its own lost upstream, and that of the top, whose need of the base plans the base's
	// rebuild once more. The base's request, run again, must still rebuild it: its BuildState entry names a value that is gone.
	ServiceCommitOrder = jobs::ECommitOrder::Sequence;
	ASSERT_NO_FATAL_FAILURE(BuildThenRestart({ Id, BaseId, TopId }, {}));
	for (const FStringView dir : { FStringView("Records"), FStringView("Values"), FStringView("Manifests") })
	{
		ASSERT_NO_FATAL_FAILURE(LoseTheFilesIn(dir));
	}
	ASSERT_NO_FATAL_FAILURE(HoldTheRunOf(LongPath, FirstRun, 0u));
	EXPECT_EQ(Service->Ensure(LongId, EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_TRUE(PumpUntilHeld(0u)) << "the long build is held";
	EXPECT_EQ(Service->ReportReadFailure(BaseId), EEnsureResult::Building);
	ASSERT_NO_FATAL_FAILURE(Settle(3u));
	EXPECT_EQ(Service->ReportReadFailure(TopId), EEnsureResult::Building);
	ASSERT_NO_FATAL_FAILURE(Settle(3u));
	Release(0u);
	ExpectReadyAndStored(BaseId, "the base");
	ExpectReadyAndStored(TopId, "the top");
	ExpectReadyAndStored(Id, "the counting asset");
	EXPECT_EQ(test::GCountingTestBuilder.GetBuildCount(), 1u);
	EXPECT_EQ(Service->GetCounters().Failed, 0u);
}

TEST_F(BuildServiceDurabilityChainTest, AStepThatFailsForItsOwnReasonWhileARepairIsArmedRunsOnce)
{
	ASSERT_NO_FATAL_FAILURE(BuildThenRestart({ Id, SecondId }, { FString(SecondPath) }));
	ASSERT_NO_FATAL_FAILURE(DamageTheUpstream());
	ASSERT_NO_FATAL_FAILURE(HoldTheRunOf(BrokenPath, FirstRun, 0u));
	EXPECT_EQ(Service->Ensure(BrokenId, EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_TRUE(PumpUntilHeld(0u)) << "the broken asset's step is held";
	EXPECT_EQ(Service->EnsureNow(SecondId, EBuildPriority::Visible, EBuildCheck::None, 20.0), EEnsureResult::Ready);
	EXPECT_EQ(Service->GetCounters().Misses, 1u) << "a repair of what the broken asset never reads";

	Release(0u);
	EXPECT_EQ(Service->EnsureNow(BrokenId, EBuildPriority::Visible, EBuildCheck::None, 20.0), EEnsureResult::Failed);
	EXPECT_EQ(RunsOf(0u), 1u) << "its failure is its own: nothing to run it again for";
	EXPECT_EQ(Service->GetCounters().Failed, 1u);
	FString why;
	ASSERT_TRUE(Service->GetFailure(BrokenId, why));
	EXPECT_TRUE(why.Contains("the upstream c3d4e5f6a7b84293b4c5d6e7f8091a2b has no Header value")) << why.CStr();
	EXPECT_FALSE(why.Contains("its input '")) << why.CStr();
}

TEST_F(BuildServiceDurabilityChainTest, AnUpstreamLostAgainAfterEveryRepairFailsTheChainAfterThreeMoreRuns)
{
	// The base and the top were never built, so no entry of theirs answers for them; the upstream's record goes at every run
	// of the base's builder, its rebuild's too.
	ASSERT_NO_FATAL_FAILURE(BuildThenRestart({ Id }, {}));
	GHolds[0].LostFile = TheFileIn("Records/Test.Counting");
	ASSERT_NO_FATAL_FAILURE(HoldTheRunOf(BasePath, NoRun, 0u));
	ASSERT_NO_FATAL_FAILURE(HoldTheRunOf(TopPath, NoRun, 1u));
	EXPECT_EQ(Service->EnsureNow(TopId, EBuildPriority::Visible, EBuildCheck::None, 20.0), EEnsureResult::Failed);
	EXPECT_EQ(RunsOf(1u), 4u) << "the top asked for its base once, and three times more";
	EXPECT_EQ(RunsOf(0u), 8u) << "the base's builder: its need, then the read that failed, each time";
	EXPECT_EQ(Service->GetCounters().Failed, 1u);
	FString why;
	ASSERT_TRUE(Service->GetFailure(TopId, why));
	EXPECT_TRUE(why.Contains(FString::Format("its input 'A:{:016x}' failed", BaseId.Value).View())) << why.CStr();
	EXPECT_TRUE(why.Contains("has no Header value")) << "the base's own words: " << why.CStr();

	// Settled: asked again it answers so, and nothing runs.
	EXPECT_EQ(Service->Ensure(TopId, EBuildPriority::Visible), EEnsureResult::Failed);
	ASSERT_NO_FATAL_FAILURE(Settle(PoolThreads));
	EXPECT_EQ(RunsOf(1u), 4u);
}

TEST_F(BuildServiceDurabilityChainTest, ARebuildThatFailedOnABrokenUpstreamIsMadeOnceTheUpstreamIsMended)
{
	ASSERT_NO_FATAL_FAILURE(BuildThenRestart({ Id, BaseId, TopId }, {}));
	ASSERT_NO_FATAL_FAILURE(LoseTheValueOf(TopId));
	const std::vector<uint8> whole = ReadBytes(FileOf(BasePath));
	ASSERT_NO_FATAL_FAILURE(BreakTheSource(BasePath));
	EXPECT_EQ(Service->ReportReadFailure(TopId), EEnsureResult::Building);
	EXPECT_EQ(Service->EnsureNow(TopId, EBuildPriority::Visible, EBuildCheck::None, 20.0), EEnsureResult::Failed);
	FString why;
	ASSERT_TRUE(Service->GetFailure(TopId, why));
	EXPECT_TRUE(why.Contains(FString::Format("its input 'A:{:016x}' failed", BaseId.Value).View())) << why.CStr();
	EXPECT_EQ(Service->GetCounters().Failed, 1u) << "settled in one run: nothing was damaged below it";

	// The base's source as it was: the top's BuildState entry is current again, and still names the value that is gone.
	ASSERT_NO_FATAL_FAILURE(WriteSource(BasePath, whole));
	ASSERT_NO_FATAL_FAILURE(ScanSources({ FString(BasePath) }));
	ExpectReadyAndStored(TopId, "the top");
	EXPECT_EQ(Service->GetCounters().Misses, 1u) << "the reported one: no second read had to fail for it";
}

TEST_F(BuildServiceDurabilityChainTest, ARebuildWhoseRunsWereUsedUpIsMadeWhenItIsAskedForAgain)
{
	// The base's value is gone too, so it must be rebuilt, and the counting asset's record goes at every run of its builder:
	// the top's rebuild fails on the damage below it until its runs are spent. Then the loss stops, and the base is built for a
	// load of its own: the top's entry is current again.
	ASSERT_NO_FATAL_FAILURE(BuildThenRestart({ Id, BaseId, TopId }, {}));
	ASSERT_NO_FATAL_FAILURE(LoseTheValueOf(TopId));
	ASSERT_NO_FATAL_FAILURE(LoseTheValueOf(BaseId));
	GHolds[0].LostFile = TheFileIn("Records/Test.Counting");
	ASSERT_NO_FATAL_FAILURE(HoldTheRunOf(BasePath, NoRun, 0u));
	ASSERT_NO_FATAL_FAILURE(HoldTheRunOf(TopPath, NoRun, 1u));
	EXPECT_EQ(Service->ReportReadFailure(TopId), EEnsureResult::Building);
	EXPECT_EQ(Service->EnsureNow(TopId, EBuildPriority::Visible, EBuildCheck::None, 20.0), EEnsureResult::Failed);
	EXPECT_EQ(RunsOf(1u), 5u)
		<< "it asked for the base once, and three times more; once it got the base, and found its value gone";
	FString why;
	ASSERT_TRUE(Service->GetFailure(TopId, why));
	EXPECT_TRUE(why.Contains(FString::Format("its input 'A:{:016x}' failed", BaseId.Value).View())) << why.CStr();

	Service->SetReadSourceHookForTest(nullptr);
	EXPECT_EQ(Service->ReportReadFailure(BaseId), EEnsureResult::Building);
	ExpectReadyAndStored(BaseId, "the base");
	Service->Retry(TopId);
	ExpectReadyAndStored(TopId, "the top");
}

TEST_F(BuildServiceDurabilityChainTest, ARebuildThatFailedForItsOwnReasonIsNotMadeAgain)
{
	ASSERT_NO_FATAL_FAILURE(BuildThenRestart({ Id, BaseId }, {}));
	ASSERT_NO_FATAL_FAILURE(LoseTheValueOf(BaseId));
	ASSERT_NO_FATAL_FAILURE(BreakTheSource(BasePath));
	ASSERT_NO_FATAL_FAILURE(HoldTheRunOf(BasePath, NoRun, 0u));
	EXPECT_EQ(Service->ReportReadFailure(BaseId), EEnsureResult::Building);
	EXPECT_EQ(Service->EnsureNow(BaseId, EBuildPriority::Visible, EBuildCheck::None, 20.0), EEnsureResult::Failed);
	const uint32 runs = RunsOf(0u);

	// Planned again after a registry commit that leaves it as it was: the failure BuildState keeps answers.
	ASSERT_NO_FATAL_FAILURE(TouchSources({ FString(LongPath) }));
	EXPECT_EQ(Service->EnsureNow(BaseId, EBuildPriority::Visible, EBuildCheck::None, 20.0), EEnsureResult::Failed);
	EXPECT_EQ(RunsOf(0u), runs) << "its builder ran again";
	EXPECT_FALSE(Service->GetLocations(BaseId).has_value()) << "nothing is published of what the read failed on";
}


// (j)'s fixture: a twin of the counting asset, with its bytes.
class BuildServiceDurabilityTwinTest : public BuildServiceDurabilityTest
{
protected:
	BuildServiceDurabilityTwinTest () { bWithTwin = true; }
};


// (j) M8 XF5: two assets with the same bytes share one step key, one record and one value file, as Demo's three copies of
// one JPEG do. The rebuild after one's read failed for a moment - another handle refused its open past the backend's
// retries, its files whole - rebuilds it (the repair, M8 decision 2) and leaves those files as they are: no delete and no
// replace, since the twin's loads read them - its DirectStorage reads, which share reading only, fail beside a delete's or
// a rename's handle and keep both from going through. Whether such readers hold the files or not, the asset ends with the
// twin's stored locations, not a build kept in memory, and the twin, loaded afterwards, reads them with no failure. Failed
// on db6dff8: with the files held the rebuild went to memory (DeleteRecord could not delete the held value file), and
// without them DeleteRecord deleted both and the put wrote them again under new identities.
TEST_F(BuildServiceDurabilityTwinTest, TheRebuildAfterAReadThatFailedForAMomentLeavesTheWholeFilesItsTwinReads)
{
	ASSERT_EQ(Service->EnsureNow(Id), EEnsureResult::Ready);
	ASSERT_EQ(Service->EnsureNow(TwinId), EEnsureResult::Ready);
	const std::vector<SDdcValueLocation> locations =
		Service->GetLocations(Id).value_or(std::vector<SDdcValueLocation>());
	ASSERT_EQ(locations.size(), 1u);
	ASSERT_TRUE(locations[0].File.View().StartsWith("Values/")) << locations[0].File.CStr();
	ASSERT_TRUE(Service->GetLocations(TwinId).value_or(std::vector<SDdcValueLocation>()) == locations)
		<< "one key, one value file";
	const std::filesystem::path value = Ddc.GetRoot() / locations[0].File.ToPath();
	const std::filesystem::path record = TheFileIn("Records");
	const auto identity = [] (const std::filesystem::path& Path)
	{
		return platform::Stat(Path).value_or(platform::SFileStat {}).Identity;
	};
	const platform::SFileIdentity valueIdentity = identity(value);
	const platform::SFileIdentity recordIdentity = identity(record);
	ASSERT_TRUE(valueIdentity.IsValid() && recordIdentity.IsValid());

	for (const bool bHeld : { true, false })
	{
		SCOPED_TRACE(bHeld ? "the twin's DirectStorage reads hold both files" : "nothing holds them");
		MakeService();   // a restart: both are state hits, their locations published without a read
		test::GCountingTestBuilder.ResetBuildCount();
		Ddc.ResetCounters();
		ASSERT_EQ(Service->EnsureNow(TwinId), EEnsureResult::Ready);
		ASSERT_EQ(Service->EnsureNow(Id), EEnsureResult::Ready);
		std::vector<HANDLE> holders;
		if (bHeld)
		{
			for (const std::filesystem::path& path : { value, record })
			{
				holders.push_back(CreateFileW(
					path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
					nullptr));
				ASSERT_NE(holders.back(), INVALID_HANDLE_VALUE);
			}
		}
		const EEnsureResult repair = Service->ReportReadFailure(Id);
		const EEnsureResult rebuilt = Service->EnsureNow(Id);
		for (const HANDLE holder : holders)
		{
			CloseHandle(holder);
		}
		EXPECT_NE(repair, EEnsureResult::Failed);
		EXPECT_EQ(rebuilt, EEnsureResult::Ready);
		EXPECT_EQ(test::GCountingTestBuilder.GetBuildCount(), 1u) << "the repair rebuilt it";
		EXPECT_EQ(Service->GetCounters().TransientBuilds, 0u) << "stored, not kept in memory";
		EXPECT_TRUE(Service->GetLocations(Id).value_or(std::vector<SDdcValueLocation>()) == locations)
			<< "the twin's stored value";
		EXPECT_EQ(Ddc.GetCounters().ValueWrites, 0u);
		EXPECT_EQ(Ddc.GetCounters().RecordWrites, 0u);
		EXPECT_TRUE(identity(value) == valueIdentity) << "the value file the twin reads was deleted or replaced";
		EXPECT_TRUE(identity(record) == recordIdentity) << "the record the twin reads was deleted or replaced";
	}

	CStreamableManager& manager = MakeManager();
	test::CLogCapture capture;
	const HAsset slot = test::LoadNowWithin(manager, TwinId, 10.0);
	Pump();
	EXPECT_TRUE(assets::detail::IsReady(slot));
	const auto* payload = static_cast<const test::STestBlob*>(assets::detail::GetPayload(slot));
	ASSERT_NE(payload, nullptr);
	EXPECT_TRUE(
		payload->Text.View()
		== FStringView(reinterpret_cast<const char*>(Expected.data()), static_cast<uint32>(Expected.size())))
		<< "the builder's bytes (" << payload->Text.Len() << " bytes)";
	EXPECT_EQ(manager.GetStats().ReadFailuresTotal, 0u);
	EXPECT_EQ(manager.GetStats().FailedTotal, 0u);
	for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
	{
		EXPECT_FALSE(entry.Line.Contains("LOAD001")) << entry.Line.CStr();
	}
	DropManager();
}

// (k) M8 XF5's review: the read failed because a handle refuses DirectStorage's open of the twins' whole files - write access
// on the record, delete access (a rename's handle kept open) on the value file, both past the backend's retries - and that
// holder is still there when the repair runs. A rebuild stored in the DDC would keep and publish the same files, and the
// load's second read would fail on the same holder (LOAD001), so the repair builds in memory: the asset is Ready with a
// transient build, its locations not the DDC's, and the files stay as they are for the twin. Once the holder lets go the
// twin loads them with no failure. Failed on 8294a42: the rebuild kept and published the held files again.
TEST_F(BuildServiceDurabilityTwinTest, TheRebuildAfterAReadAHandleStillRefusesRunsInMemoryAndLeavesTheFiles)
{
	ASSERT_EQ(Service->EnsureNow(Id), EEnsureResult::Ready);
	ASSERT_EQ(Service->EnsureNow(TwinId), EEnsureResult::Ready);
	const std::vector<SDdcValueLocation> locations =
		Service->GetLocations(Id).value_or(std::vector<SDdcValueLocation>());
	ASSERT_EQ(locations.size(), 1u);
	ASSERT_TRUE(locations[0].File.View().StartsWith("Values/")) << locations[0].File.CStr();
	const std::filesystem::path value = Ddc.GetRoot() / locations[0].File.ToPath();
	const std::filesystem::path record = TheFileIn("Records");
	const auto identity = [] (const std::filesystem::path& Path)
	{
		return platform::Stat(Path).value_or(platform::SFileStat {}).Identity;
	};
	const platform::SFileIdentity valueIdentity = identity(value);
	const platform::SFileIdentity recordIdentity = identity(record);
	ASSERT_TRUE(valueIdentity.IsValid() && recordIdentity.IsValid());

	MakeService();   // a restart: both are state hits, their locations published without a read
	test::GCountingTestBuilder.ResetBuildCount();
	Ddc.ResetCounters();
	ASSERT_EQ(Service->EnsureNow(TwinId), EEnsureResult::Ready);
	ASSERT_EQ(Service->EnsureNow(Id), EEnsureResult::Ready);
	const HANDLE writer = CreateFileW(
		record.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	const HANDLE renamer = CreateFileW(
		value.c_str(), DELETE | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
		OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	EXPECT_NE(writer, INVALID_HANDLE_VALUE);
	EXPECT_NE(renamer, INVALID_HANDLE_VALUE);
	const EEnsureResult repair = Service->ReportReadFailure(Id);
	const EEnsureResult rebuilt = Service->EnsureNow(Id);
	const std::vector<SDdcValueLocation> rebuiltLocations =
		Service->GetLocations(Id).value_or(std::vector<SDdcValueLocation>());
	for (const HANDLE holder : { writer, renamer })
	{
		if (holder != INVALID_HANDLE_VALUE)
		{
			CloseHandle(holder);
		}
	}
	EXPECT_NE(repair, EEnsureResult::Failed);
	EXPECT_EQ(rebuilt, EEnsureResult::Ready);
	EXPECT_EQ(test::GCountingTestBuilder.GetBuildCount(), 1u) << "the repair rebuilt it";
	EXPECT_EQ(Service->GetCounters().TransientBuilds, 1u) << "built in memory, not stored beside the holder";
	EXPECT_FALSE(rebuiltLocations == locations) << "the held DDC files were published again";
	EXPECT_EQ(Ddc.GetCounters().ValueWrites, 0u);
	EXPECT_EQ(Ddc.GetCounters().RecordWrites, 0u);
	EXPECT_TRUE(identity(value) == valueIdentity) << "the value file the twin reads was deleted or replaced";
	EXPECT_TRUE(identity(record) == recordIdentity) << "the record the twin reads was deleted or replaced";

	CStreamableManager& manager = MakeManager();
	test::CLogCapture capture;
	const HAsset slot = test::LoadNowWithin(manager, TwinId, 10.0);
	Pump();
	EXPECT_TRUE(assets::detail::IsReady(slot));
	EXPECT_EQ(manager.GetStats().ReadFailuresTotal, 0u);
	EXPECT_EQ(manager.GetStats().FailedTotal, 0u);
	for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
	{
		EXPECT_FALSE(entry.Line.Contains("LOAD001")) << entry.Line.CStr();
	}
	DropManager();
}
