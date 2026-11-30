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
//   failed every Ensure until the upstream loaded itself).
// Dev builds only (the build service is a dev tool, and only Debug and Development check a value's raw hash on read).
// Every wait is bounded (test::LoadNowWithin, PumpUntil inside EnsureNow, a 60 s registry scan).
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
	CDurableTestImporter (FStringLiteral Name, std::span<const FStringLiteral> Extensions, FStringLiteral Builder, FStringView Version)
		: BuilderName(Builder)
	{
		Desc.Name = Name;
		Desc.Extensions = Extensions;
		Desc.AnalyzeVersion = SGuid::Parse(Version).value_or(SGuid {});
		Desc.MainType = EAssetTypeIndex::Raw;
		Desc.bAvailable = true;
	}

	const SImporterDesc& GetInfo () const noexcept override { return Desc; }
	bool Analyze (const SAnalyzeInput&, const SResolvedSettings&, SAnalyzeResult&) const override { return true; }
	void GetBuilds (const SAnalyzeResult&, std::vector<SBuildRequest>& Out) const override { Out.push_back(SBuildRequest { BuilderName, 0u }); }

private:
	SImporterDesc Desc {};
	FStringLiteral BuilderName;
};
constexpr FStringLiteral DurableExtensions[] = { ".durable" };
constexpr FStringLiteral DownstreamExtensions[] = { ".durup" };
const CDurableTestImporter GDurableImporter("Test.DurableImporter", DurableExtensions, "Test.Counting", "2af2640037d14bc29a28b1a83ac3f82d");
const CDurableTestImporter GDownstreamImporter("Test.DurableDownstreamImporter", DownstreamExtensions, "Test.Upstream",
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
	const bool bImporters = RegisterGameImporter(GDurableImporter, context) && RegisterGameImporter(GDownstreamImporter, context);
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
		case EDamage::ZeroFilled:
			std::fill(bytes.begin(), bytes.end(), uint8(0u));
			break;
		case EDamage::Torn:
		{
			const std::vector<uint8> noise = NoiseBytes(static_cast<uint32>(bytes.size() - bytes.size() / 2u), 0xBADu);
			std::copy(noise.begin(), noise.end(), bytes.begin() + static_cast<ptrdiff_t>(bytes.size() / 2u));
			break;
		}
		case EDamage::Truncated:
			bytes.resize(bytes.size() / 2u);
			break;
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
		return ::testing::AssertionFailure() << "the file lists differ: " << files.size() << " and " << other.size() << " files";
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


// ---------------- The fixture ----------------

class BuildServiceDurabilityTest : public ::testing::Test
{
protected:
	static constexpr FStringLiteral AssetPath = "/Project/Data/Значення.durable";
	static constexpr FStringLiteral DownstreamPath = "/Project/Data/Споживач.durup";
	static constexpr FStringLiteral UpstreamGuid = "6c0f3e2d1b4a49588e7d6c5b4a392817";
	static constexpr uint32 SourceBytes = 200u * 1024u;

	void SetUp () override
	{
#if !FRT_WITH_DEV_TOOLS
		GTEST_SKIP() << "the build service is a dev tool, and Release reads no value against its raw hash";
#else
		const ::testing::TestInfo* test = ::testing::UnitTest::GetInstance()->current_test_info();
		Tree = std::make_unique<test::rules::CRulesTree>(FString::Format("Стійкість 耐久 {}", test->line()).View());
		Tree->WriteEngineRules("FormatVersion: 1\n");
		Tree->WriteProjectRules("FormatVersion: 1\n");
		Source = NoiseBytes(SourceBytes, 0xD8u);
		const std::filesystem::path source = Tree->Tree.ProjectContent() / FStringView("Data/Значення.durable").ToPath();
		FString error;
		ASSERT_TRUE(platform::WriteFileBytes(source, Source, true, &error)) << error.CStr();
		Expected.assign({ 'c', 'o', 'u', 'n', 't', 'i', 'n', 'g', ':' });
		Expected.insert(Expected.end(), Source.begin(), Source.end());
		if (bWithDownstream)
		{
			// The counting asset's GUID fixed by its meta, and an upstream-builder asset that reads its Header value.
			const SGuid guid = SGuid::Parse(UpstreamGuid).value_or(SGuid {});
			const FString meta = FString::Format("FormatVersion: 1\nGuid: {}\n", guid.ToString());
			ASSERT_TRUE(platform::WriteFileBytes(FString::Format("{}.meta", FString::FromPath(source)).ToPath(),
				std::span<const uint8>(reinterpret_cast<const uint8*>(meta.CStr()), meta.Len()), true, &error)) << error.CStr();
			const FString downstream = FString::Format("upstream {}\n", guid.ToString());
			ASSERT_TRUE(platform::WriteFileBytes(Tree->Tree.ProjectContent() / FStringView("Data/Споживач.durup").ToPath(),
				std::span<const uint8>(reinterpret_cast<const uint8*>(downstream.CStr()), downstream.Len()), true, &error)) << error.CStr();
			DownstreamExpected.assign({ 'u', 'p', 's', 't', 'r', 'e', 'a', 'm', ':' });
			DownstreamExpected.insert(DownstreamExpected.end(), downstream.CStr(), downstream.CStr() + downstream.Len());
			const hash::SContentHash upstreamHash = hash::HashContent(Expected);
			DownstreamExpected.insert(DownstreamExpected.end(), std::begin(upstreamHash.Bytes), std::end(upstreamHash.Bytes));
		}

		ASSERT_TRUE(RegisterPipeline());
		bRegistered = true;
		ASSERT_TRUE(Ddc.Open(Tree->Tree.Root / FStringView("Кеш DDC 缓存").ToPath(), &error)) << error.CStr();
		Pool = std::make_unique<jobs::CWorkerPool>(jobs::SWorkerPoolDesc { .ThreadCount = 4u, .Name = "FRT Durability" });
		SAssetRegistryDesc registryDesc;
		registryDesc.Mounts = std::make_shared<const CMountTable>(Tree->Resolve());
		registryDesc.Pool = Pool.get();
		Registry = std::make_unique<CAssetRegistry>(std::move(registryDesc));
		Registry->Start();
		ASSERT_TRUE(Registry->WaitForInitialScan(60.0));
		ASSERT_TRUE(test::WaitUntil([this] { Pool->PumpCompletions(); Registry->Pump(); return Registry->IsIdle(); }, std::chrono::seconds(60)));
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
#endif
	}

	void TearDown () override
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

	// The asset built (or found) once, then a new service over the BuildState that build left, as a restart would make:
	// its Ensure publishes the recorded locations without reading the record (the state hit). The one location, of the
	// one Header value, in a .val file of its own.
	SDdcValueLocation BuildThenRestart ()
	{
		EXPECT_EQ(Service->EnsureNow(Id), EEnsureResult::Ready);
		const std::vector<SDdcValueLocation> locations = Service->GetLocations(Id).value_or(std::vector<SDdcValueLocation>());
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
		SCOPED_TRACE(::testing::Message() << "the value " << DescribeDamage(ValueDamage) << (bZeroManifest ? ", the manifest zero-filled" : ""));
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
		EXPECT_TRUE(payload->Text.View() == FStringView(reinterpret_cast<const char*>(Expected.data()), static_cast<uint32>(Expected.size())))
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
		EXPECT_TRUE(Service->GetLocations(Id).value_or(std::vector<SDdcValueLocation>()) == std::vector<SDdcValueLocation> { location })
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
	bool bWithDownstream = false;              // (e): the counting asset is the upstream of an upstream-builder asset
	SAssetId64 DownstreamId;
	std::vector<uint8> DownstreamExpected;     // the Header value the upstream builder makes of it
};

// (e)'s fixture: the counting asset is the upstream another step reads (as a material's base: is).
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
		const std::vector<SDdcValueLocation> locations = Service->GetLocations(Id).value_or(std::vector<SDdcValueLocation>());
		ASSERT_EQ(locations.size(), 1u);
		UpstreamLocation = locations[0];
		ASSERT_TRUE(UpstreamLocation.File.View().StartsWith("Values/")) << UpstreamLocation.File.CStr();
		MakeService();
		test::GCountingTestBuilder.ResetBuildCount();
		test::GUpstreamTestBuilder.ResetBuildCount();
		Ddc.ResetCounters();
		ASSERT_TRUE(Damage(Ddc.GetRoot() / UpstreamLocation.File.ToPath(), EDamage::ZeroFilled));
		ASSERT_TRUE(Damage(TheFileIn("Records/Test.Counting"), EDamage::ZeroFilled));
	}

	// The upstream's value file was written again: it reads back against its raw hash, with the counting builder's bytes.
	void ExpectTheUpstreamRewritten ()
	{
		Ddc.SetVerifyValues(true);
		const std::optional<std::vector<uint8>> bytes = Ddc.ReadValue(UpstreamLocation.RawHash, UpstreamLocation.RawSize);
		ASSERT_TRUE(bytes.has_value()) << "the upstream's value file reads back against its raw hash";
		EXPECT_EQ(*bytes, Expected);
	}

	SDdcValueLocation UpstreamLocation;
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
	EXPECT_NE(std::search(chunk.begin(), chunk.end(), Expected.begin(), Expected.end()), chunk.end()) << chunk.size() << " bytes";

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
	EXPECT_TRUE(payload->Text.View()
		== FStringView(reinterpret_cast<const char*>(DownstreamExpected.data()), static_cast<uint32>(DownstreamExpected.size())))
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
	EXPECT_NE(std::search(upstream.begin(), upstream.end(), Expected.begin(), Expected.end()), upstream.end()) << upstream.size() << " bytes";
	const std::vector<uint8> consumer = ReadBytes(output / "Content" / GetLooseChunkPath(DownstreamId).ToPath());
	EXPECT_NE(std::search(consumer.begin(), consumer.end(), DownstreamExpected.begin(), DownstreamExpected.end()), consumer.end())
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
