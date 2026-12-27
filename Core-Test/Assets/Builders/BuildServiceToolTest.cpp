// The build service's external tools (Assets/Pipeline/BuildService.h; M9c decisions 16-18, 22-24, 29; §7.12), over a scratch
// project with non-ASCII paths and a DDC of its own (never the machine's). A test importer (".toolmodel", frt.GltfSettings: every
// field Analyze-relevant, as a model importer's) gets a Translate step through the test seam, which names the tool "FakeTool" for
// it; S0's in-process fake (test::CFakeExternalTool, through CExternalTools::SetToolForTest) stands for the tool. Its Translate
// runs the tool through IBuildContext::RunTool and writes "Intermediate" (each written file) and "Labels" (JSON lines, as a tool
// importer's label table); a test builder builds the record from the intermediate. Invariants:
// - the key: a tool step's KeyBlob holds "Tool", which moves with the tool's version string, its script's hash and its bridge's
//   version, never with the executable's path or the export directory; with no identity known (a cold identity cache) the main
//   thread's fast path declines and the worker keys after EnsureIdentity (one start, no export);
// - the step-entry stamp (decision 38) is the record's stamp: a second Ensure is a main-thread BuildState hit;
// - reported inputs: inside a mount a Build:File input with its stamp, whose edit exports again; a missing one an absent input,
//   whose creation exports again; one outside every mount IMP012, and the step fails; a pass-through image a Build:Path input
//   only, so its repaint exports nothing and rebuilds only its own record; a path reported in another case maps to its listed
//   spelling, the registry's mount path;
// - the re-check: the source rewritten inside the run, an input rewritten inside it (reported with its stat from before the
//   write) and an identity change between the key and the result each discard the result, and the step runs again (a DDC
//   lookup afterwards never serves the discarded export); two consecutive discards fail the step;
// - admission: tool steps run at most their tool's process limit at once (1, and 2 for a code-list tool configured so), in
//   priority order, beside other steps; a builder that is not thread-safe runs one step at a time;
// - cancellation: a queued tool step that is cancelled is never sent, nor is one that waits in the pool for a worker when Quiesce
//   comes; a running one a soft cancel lets go of finishes and commits; Quiesce aborts a request still in flight after its
//   window, and that run commits nothing but its journal E line;
//   a module barrier holds the tool requests from its Gate until it ends, so a step a worker starts during its drain sends
//   nothing; an available tool that cannot say its identity fails the step with an IMP010 text that says so;
//   every premise that an export is still running is the fake's latch, which the case opens - never a delay (log decision 22);
// - a crash (both processes) fails the step with the tool's lines and refuses it for the session, without starting a process,
//   until a Retry or a key change; the next service tries once more;
// - determinism: the deterministic fake passes, its second build in a fresh process; the nondeterministic one gives BUILD002, one
//   verdict line however often it is found, and local-only records of that identity from then on; the leaky one gives BUILD002
//   after another export and, through the check's warm-up export, on a fresh process; a source rewritten during the check gives
//   neither BUILD002 nor a verdict; an identity change between the builds voids the check, which passes once checked again;
//   a second build whose fresh process crashed fails the check with the tool's reason, without BUILD002 or a verdict;
//   -Ddc:Verify rebuilds a tool step and compares, and a difference is a verdict too;
// - the tool's log and warnings are the step's diagnostics; a successful commit writes the label index's record (the Labels value
//   and the Build:File stamps, never a pass-through's), a failed one none;
// - RunTool is refused (Missing, BUILD001) outside a Translate step and for an importer that names no tool;
// - new settings (ReconfigureTool) take the waiting requests back and let the running one end: the others, and what had failed,
//   run with the new tool or fail with IMP010.
// Seen failing: see each case. Dev builds only (the build service and the seams are dev tools); every wait bounded.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <thread>
#include <vector>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Builders/BusyWorkers.h"
#include "Assets/Builders/TestBuilders.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Assets/Tools/FakeBlenderChild.h"
#include "Assets/Tools/FakeExternalTool.h"
#include "Log/LogCapture.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/AssetTypes.h"
#include "Assets/BuildState.h"
#include "Assets/BuilderGuard.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/MountPaths.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Pipeline/BuilderRegistry.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Assets/Pipeline/Rules.h"
#include "Assets/Pipeline/TreeCache.h"
#include "Assets/Registry/RegistryTables.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Tools/ExternalTools.h"
#include "Assets/Tools/ToolBridge.h"
#include "Assets/Tools/ToolLabelIndex.h"
#include "BuildConfig.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/ModuleRelease.h"
#include "Reflect/TypeRegistry.h"
#include "Text/JsonWriter.h"

#include <Windows.h>

using namespace frt;
using namespace frt::assets;


namespace
{
// ---------------- What the test pipeline counts ----------------

std::atomic<uint32> GToolTranslates { 0u };    // the tool importer's Translate calls
std::atomic<uint32> GInTool { 0u };            // its RunTool calls in flight: workers blocked in the tool
std::atomic<uint32> GMostInTool { 0u };        // ... the most at once
std::atomic<uint32> GMainBuilds { 0u };        // the record's builder's builds
std::atomic<uint32> GImageBuilds { 0u };       // the image builder's builds
std::atomic<bool> GMainRunsTool { false };     // the record's builder asks RunTool (a Build step: refused)
std::atomic<bool> GRequestBlender { false };   // the importer asks "Blender" instead of "FakeTool"
std::atomic<bool> GLabelsPending { false };    // the importer's Analyze marks its records LabelsPending
std::atomic<bool> gbToolNotFound { false };    // the importer's Analyze marks its records ImporterUnavailable
std::atomic<uint32> GSerialNow { 0u };         // the serial builder's builds at once, and the most
std::atomic<uint32> GSerialMost { 0u };
// Runs after each RunTool call returns, on the worker, with the number of calls so far (1 for the first): a case changes the
// tool between two of a step's requests (an identity change between a determinism check's builds). Null: nothing.
std::atomic<void (*)(uint32 Call)> GAfterRunTool { nullptr };
std::atomic<uint32> GRunToolCalls { 0u };
// RunTool's refusals of a game module's request (a builder's, or a Translate whose importer names no tool) that left the
// result the caller passed as it was: a game module's SToolResult may be of another layout, so a refusal never writes it.
std::atomic<uint32> GUntouchedRefusals { 0u };
constexpr FStringLiteral UntouchedLog = "the caller's own result";
// The Labels value carries each reported input's size as the tool reported it, so the export's bytes follow an input's
// content, as an export that holds a library's meshes or a texture's pixels does.
std::atomic<bool> GLabelsWithInputSizes { false };
// Runs once, on the worker, right before the Translate's next RunTool call (then cleared): a case saves a file between a
// hit's judgement and the tool's stat of it. Null: nothing.
std::atomic<void (*)()> GBeforeRunTool { nullptr };

void ResetCounts ()
{
	for (std::atomic<uint32>* count : {
		&GToolTranslates, &GInTool, &GMostInTool, &GMainBuilds, &GImageBuilds, &GSerialNow, &GSerialMost,
		&GRunToolCalls, &GUntouchedRefusals
	})
	{
		count->store(0u, std::memory_order_release);
	}
	GMainRunsTool.store(false);
	GRequestBlender.store(false);
	GLabelsPending.store(false);
	gbToolNotFound.store(false);
	GAfterRunTool.store(nullptr);
	GLabelsWithInputSizes.store(false);
	GBeforeRunTool.store(nullptr);
}

void NoteMost (std::atomic<uint32>& Now, std::atomic<uint32>& Most)
{
	const uint32 now = Now.fetch_add(1u) + 1u;
	uint32 most = Most.load();
	while (most < now && !Most.compare_exchange_weak(most, now))
	{}
}

FStringView AsText (std::span<const uint8> Bytes)
{
	return FStringView(reinterpret_cast<const char*>(Bytes.data()), static_cast<uint32>(Bytes.size()));
}

std::vector<uint8> ToBytes (FStringView Text)
{
	const std::span<const uint8> bytes = Text.AsBytes();
	return std::vector<uint8>(bytes.begin(), bytes.end());
}


// ---------------- The importers and builders ----------------

constexpr FStringLiteral ToolImporterName = "Test.ToolModelImporter";
constexpr FStringLiteral ToolTranslateBuilderName = "Translate:Test.ToolModelImporter";
constexpr FStringLiteral ToolTranslateVersionGuid = "5a7c9e1b3d5f47a1b3c5d7e9f1a3b5c7";
constexpr FStringLiteral MainBuilderName = "Test.ToolMain";
constexpr FStringLiteral ImageBuilderName = "Test.ToolImage";
constexpr FStringLiteral SerialBuilderName = "Test.ToolSerial";
constexpr FStringLiteral ToolExtensions[] = { ".toolmodel" };
constexpr FStringLiteral ImageExtensions[] = { ".timg" };
constexpr FStringLiteral SerialExtensions[] = { ".tser" };


/**
 * ".toolmodel" files: an frt.Raw record (LabelsPending while GLabelsPending is set, as a tool importer's Analyze leaves one whose
 * labels its export has not given yet), built by the record's builder. Its Translate asks the tool (FakeTool, or Blender while
 * GRequestBlender) for its source with the resolved ScaleFactor as the tool's one setting, and writes "Intermediate" - each file
 * the tool wrote: its name, a line break, its size, a line break, its bytes; then each pass-through image as "texture <mount
 * path>: <the id ResolvePath gives>" (the slot resolver's Build:Path input) - and "Labels" (JSON lines: a "label" per written
 * file, an "input" per reported input with its mount path and whether it exists).
 */
class CToolModelImporter final : public IAssetImporter
{
public:
	CToolModelImporter ()
	{
		Desc.Name = ToolImporterName;
		Desc.Extensions = ToolExtensions;
		Desc.AnalyzeVersion = SGuid::Parse("6b8d0f2a4c6e48b2a4c6e8f0a2b4c6d8").value_or(SGuid {});
		Desc.MainType = EAssetTypeIndex::Raw;
		Desc.SettingsType = "frt.GltfSettings";
		Desc.bAvailable = true;
	}

	virtual const SImporterDesc& GetInfo () const noexcept override { return Desc; }

	virtual bool Analyze (
		const SAnalyzeInput& /*In*/,
		const SResolvedSettings& /*Settings*/,
		SAnalyzeResult& Out) const override
	{
		if (GLabelsPending.load(std::memory_order_acquire))
		{
			Out.Flags |= ERecordFlags::LabelsPending;
		}
		if (gbToolNotFound.load(std::memory_order_acquire))
		{
			Out.Status = EImportStatus::ImporterUnavailable;
		}
		return true;
	}

	virtual void GetBuilds (const SAnalyzeResult& /*Analysis*/, std::vector<SBuildRequest>& Out) const override
	{
		Out.push_back(SBuildRequest { MainBuilderName, 0u });
	}

	virtual EBuildResult Translate (
		IBuildContext& Context,
		const SResolvedSettings& Settings,
		SBuildOutputs& Out) const override
	{
		GToolTranslates.fetch_add(1u, std::memory_order_acq_rel);
		SToolRequest request;
		if (GRequestBlender.load())
		{
			request.Tool = "Blender";
		}
		else
		{
			request.Tool = "FakeTool";
		}
		request.Settings.emplace_back(FString("ScaleFactor"), FString(FindSettingValue(Settings, "ScaleFactor")));
		SToolResult result;
		result.Log = FString(UntouchedLog);
		if (void (*before)() = GBeforeRunTool.exchange(nullptr))
		{
			before();
		}
		NoteMost(GInTool, GMostInTool);
		const EInputResult run = Context.RunTool(request, result);
		GInTool.fetch_sub(1u);
		if (run == EInputResult::Missing && result.Log == UntouchedLog)
		{
			GUntouchedRefusals.fetch_add(1u);
		}
		const uint32 call = GRunToolCalls.fetch_add(1u) + 1u;
		if (void (*hook)(uint32) = GAfterRunTool.load(std::memory_order_acquire))
		{
			hook(call);
		}
		if (run != EInputResult::Ok)
		{
			return EBuildResult::Failed;   // RunTool reported why
		}
		std::vector<uint8>& intermediate = Out.Add("Intermediate");
		FString labels;
		for (const SToolFile& file : result.Files)
		{
			test::detail::AppendText(intermediate, FString::Format("{}\n{}\n", file.Name, file.Bytes.size()).View());
			test::detail::AppendBytes(intermediate, file.Bytes);
			labels.AppendFormat(
				"{}\n",
				json::CJsonObject().AddString("label", FString::Format("part:{}", file.Name).View()).ToString());
		}
		for (const SToolPassThrough& image : result.PassThrough)
		{
			const SAssetId id = Context.ResolvePath(image.MountPath.View(), FStringView());
			test::detail::AppendText(
				intermediate,
				FString::Format(
					"texture {}: {}\n", image.MountPath, id.IsValid() ? id.Guid.ToString() : FString("none")).View());
		}
		for (const SToolInput& input : result.Inputs)
		{
			json::CJsonObject line;
			line.AddString("input", input.MountPath.View()).AddBool("exists", input.bExists);
			if (GLabelsWithInputSizes.load())
			{
				line.AddUInt("size", input.Size);
			}
			labels.AppendFormat("{}\n", line.ToString());
		}
		Out.Add(ToolLabelsValueName) = ToBytes(labels.View());
		return EBuildResult::Ok;
	}

private:
	SImporterDesc Desc {};
};


// The record's step: Header = "main\n" and its intermediate (or, while GMainRunsTool, it asks RunTool, as no builder may).
class CToolMainBuilder final : public test::CTestBuilderBase
{
public:
	CToolMainBuilder () noexcept
		: CTestBuilderBase(test::detail::MakeTestBuilderInfo(MainBuilderName, "7c9e1a3b5d7f49c3b5d7f9a1c3e5a7b9"))
	{}

	virtual EBuildResult Build (
		IBuildContext& Context,
		const SResolvedSettings& /*Settings*/,
		SBuildOutputs& Out) const override
	{
		if (GMainRunsTool.load())
		{
			SToolRequest request;
			request.Tool = "FakeTool";
			SToolResult result;
			result.Log = FString(UntouchedLog);
			if (Context.RunTool(request, result) == EInputResult::Missing && result.Log == UntouchedLog)
			{
				GUntouchedRefusals.fetch_add(1u);
			}
			return EBuildResult::Failed;
		}
		SBlobView blob;
		switch (Context.GetIntermediate("Intermediate", blob))
		{
			case EInputResult::Ok: break;
			case EInputResult::NotReady: return EBuildResult::NeedInputs;
			case EInputResult::Missing:
			case EInputResult::Failed: return EBuildResult::Failed;
		}
		std::vector<uint8>& header = Out.Add("Header");
		test::detail::AppendText(header, "main\n");
		test::detail::AppendBytes(header, blob.Bytes);
		GMainBuilds.fetch_add(1u, std::memory_order_acq_rel);
		return EBuildResult::Ok;
	}
};


// ".timg" files (a stand-in for a texture a .blend uses): an frt.Raw record whose builder copies its source, and reads the
// Header of the asset that a source "over <guid>" names.
class CImageImporter final : public IAssetImporter
{
public:
	CImageImporter ()
	{
		Desc.Name = "Test.ToolImageImporter";
		Desc.Extensions = ImageExtensions;
		Desc.AnalyzeVersion = SGuid::Parse("8d0f2b4c6e8a40d4b6c8e0a2c4e6a8b0").value_or(SGuid {});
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
		Out.push_back(SBuildRequest { ImageBuilderName, 0u });
	}

private:
	SImporterDesc Desc {};
};


class CImageBuilder final : public test::CTestBuilderBase
{
public:
	CImageBuilder () noexcept
		: CTestBuilderBase(test::detail::MakeTestBuilderInfo(ImageBuilderName, "9e1a3c5d7f9b41e5c7d9f1b3d5f7b9c1"))
	{}

	virtual EBuildResult Build (
		IBuildContext& Context,
		const SResolvedSettings& /*Settings*/,
		SBuildOutputs& Out) const override
	{
		const std::span<const uint8> source = Context.ReadSource();
		FStringView under(reinterpret_cast<const char*>(source.data()), static_cast<uint32>(source.size()));
		if (under.RemoveFromStart("over "))
		{
			SBlobView blob;
			switch (Context.GetUpstream(SAssetId { SGuid::Parse(under).value_or(SGuid {}), 0u }, "Header", blob))
			{
				case EInputResult::Ok: break;
				case EInputResult::NotReady: return EBuildResult::NeedInputs;
				case EInputResult::Missing:
				case EInputResult::Failed: return EBuildResult::Failed;
			}
		}
		std::vector<uint8>& header = Out.Add("Header");
		test::detail::AppendText(header, "image\n");
		test::detail::AppendBytes(header, source);
		GImageBuilds.fetch_add(1u, std::memory_order_acq_rel);
		return EBuildResult::Ok;
	}
};


// ".tser" files: an frt.Raw record built by a builder that is not thread-safe (SAssetBuilderInfo::bThreadSafe false), which
// takes 100 ms and counts how many of its builds run at once.
class CSerialImporter final : public IAssetImporter
{
public:
	CSerialImporter ()
	{
		Desc.Name = "Test.ToolSerialImporter";
		Desc.Extensions = SerialExtensions;
		Desc.AnalyzeVersion = SGuid::Parse("0f2b4d6e8a0c42f6d8e0a2c4e6a8c0d2").value_or(SGuid {});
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
		Out.push_back(SBuildRequest { SerialBuilderName, 0u });
	}

private:
	SImporterDesc Desc {};
};


SAssetBuilderInfo MakeSerialInfo ()
{
	SAssetBuilderInfo info = test::detail::MakeTestBuilderInfo(SerialBuilderName, "1a3c5e7f9b1d43a7e9f1b3d5f7b9d1e3");
	info.bThreadSafe = false;
	return info;
}


class CSerialBuilder final : public test::CTestBuilderBase
{
public:
	CSerialBuilder () noexcept
		: CTestBuilderBase(MakeSerialInfo())
	{}

	virtual EBuildResult Build (
		IBuildContext& Context,
		const SResolvedSettings& /*Settings*/,
		SBuildOutputs& Out) const override
	{
		NoteMost(GSerialNow, GSerialMost);
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		GSerialNow.fetch_sub(1u);
		std::vector<uint8>& header = Out.Add("Header");
		test::detail::AppendText(header, "serial\n");
		test::detail::AppendBytes(header, Context.ReadSource());
		return EBuildResult::Ok;
	}
};


const CToolModelImporter GToolImporter;
const CImageImporter GImageImporter;
const CSerialImporter GSerialImporter;
CToolMainBuilder GMainBuilder;
CImageBuilder GImageBuilder;
CSerialBuilder GSerialBuilder;

reflect::SRegisterContext MakeRegisterContext ()
{
	reflect::SRegisterContext context;
	context.ModuleName = "Core-Test.Tool";
	for (uint8& byte : context.CodeStamp.Bytes)
	{
		byte = 0x3Bu;
	}
	return context;
}

SBuilderKeyVersion MakeSeamVersion ()
{
	SBuilderKeyVersion version;
	version.Version = SGuid::Parse(ToolTranslateVersionGuid).value_or(SGuid {});
	return version;
}

// A KeyBlob's root field of record type named Name, by its encoding (Assets/KeyWriter.h: type 3, the name's length, the name).
bool HasRecordField (std::span<const uint8> Blob, FStringView Name)
{
	std::vector<uint8> field { 3u, static_cast<uint8>(Name.Len()) };
	test::detail::AppendText(field, Name);
	return std::search(Blob.begin(), Blob.end(), field.begin(), field.end()) != Blob.end();
}

bool HasBytes (std::span<const uint8> Blob, FStringView Text)
{
	const std::span<const uint8> bytes = Text.AsBytes();
	return std::search(Blob.begin(), Blob.end(), bytes.begin(), bytes.end()) != Blob.end();
}

constexpr FStringLiteral ModelGuid = "2b4d6f8a0c2e44b8a0c2e4f6a8c0e2f4";
constexpr FStringLiteral ModelPath = "/Project/Моделі/Модель.toolmodel";
constexpr FStringLiteral ModelRelative = "Моделі/Модель.toolmodel";
constexpr FStringLiteral ModelSource = "model, version 1\n";


// ---------------- The fixture ----------------


class BuildServiceToolTest : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
#if !FRT_WITH_DEV_TOOLS
		GTEST_SKIP() << "the build service is a dev tool: Release hosts read cooked chunks and register no builder";
#else
		const ::testing::TestInfo* test = ::testing::UnitTest::GetInstance()->current_test_info();
		Tree = std::make_unique<test::rules::CRulesTree>(FString::Format("Інструмент 工具 {}", test->line()).View());
		Tree->WriteEngineRules("FormatVersion: 1\n");
		Tree->WriteProjectRules("FormatVersion: 1\n");
		FString error;
		ASSERT_TRUE(Ddc.Open(Tree->Tree.Root / FStringView("Кеш DDC 缓存").ToPath(), &error)) << error.CStr();
		Pool = std::make_unique<jobs::CWorkerPool>(jobs::SWorkerPoolDesc { .ThreadCount = 8u, .Name = "FRT Tool" });
		static const reflect::SRegisterContext context = MakeRegisterContext();
		bRegistered = true;
		ASSERT_TRUE(RegisterGameImporter(GToolImporter, context));
		ASSERT_TRUE(RegisterGameImporter(GImageImporter, context));
		ASSERT_TRUE(RegisterGameImporter(GSerialImporter, context));
		ASSERT_TRUE(CBuilderRegistry::Get().RegisterModule(GMainBuilder, context));
		ASSERT_TRUE(CBuilderRegistry::Get().RegisterModule(GImageBuilder, context));
		ASSERT_TRUE(CBuilderRegistry::Get().RegisterModule(GSerialBuilder, context));
		Seam.emplace(ToolImporterName, ToolTranslateBuilderName, MakeSeamVersion(), "FakeTool");
		CExternalTools::Get().SetToolForTest(&Tool);
		ResetCounts();
		WriteContent(ModelRelative, ModelSource);
		WriteMeta(ModelRelative, ModelGuid);
#endif
	}

	virtual void TearDown () override
	{
		// A case that stopped early leaves no request at the fakes' latches: a service's destructor waits for its steps.
		Tool.OpenExports();
		Blender.OpenExports();
		Services.clear();
		Chunks.clear();
		if (Registry)
		{
			Registry->ShutDown();
			Registry.reset();
		}
		Pool.reset();
#if FRT_WITH_DEV_TOOLS
		CExternalTools::Get().ResetForTest();
		Seam.reset();
		if (bRegistered)
		{
			(void)UnregisterGameImporter(GToolImporter);
			(void)UnregisterGameImporter(GImageImporter);
			(void)UnregisterGameImporter(GSerialImporter);
			(void)CBuilderRegistry::Get().Unregister(GMainBuilder);
			(void)CBuilderRegistry::Get().Unregister(GImageBuilder);
			(void)CBuilderRegistry::Get().Unregister(GSerialBuilder);
		}
#endif
		Ddc.Close();
		Tree.reset();
		ResetCounts();
	}

	[[nodiscard]] std::filesystem::path ProjectDir () const { return Tree->Tree.ProjectDir(); }

	[[nodiscard]] std::filesystem::path ContentPath (FStringView Relative) const
	{
		return Tree->Tree.ProjectContent() / Relative.ToPath();
	}

	void WriteContent (FStringView Relative, FStringView Text) const
	{
		std::error_code ec;
		std::filesystem::create_directories(ContentPath(Relative).parent_path(), ec);
		ASSERT_TRUE(platform::WriteFileBytes(ContentPath(Relative), Text.AsBytes())) << FString(Relative).CStr();
	}

	void WriteMeta (FStringView Relative, FStringView Guid) const
	{
		WriteContent(
			FString::Format("{}.meta", Relative).View(), FString::Format("FormatVersion: 1\nGuid: {}\n", Guid).View());
	}

	// ProjectDirSpelled: the project's directory as the mount table is to spell it (another spelling of ProjectDir()).
	void StartRegistry (const std::optional<std::filesystem::path>& ProjectDirSpelled = std::nullopt)
	{
		SAssetRegistryDesc desc;
		if (ProjectDirSpelled)
		{
			SMountRoots roots;
			roots.EngineDir = Tree->Tree.EngineDir();
			roots.EngineContentDir = Tree->Tree.EngineContent();
			roots.EngineConfigDir = Tree->Tree.EngineConfig();
			roots.ProjectDir = *ProjectDirSpelled;
			desc.Mounts = std::make_shared<const CMountTable>(CMountTable::Resolve(roots, nullptr));
		}
		else
		{
			desc.Mounts = std::make_shared<const CMountTable>(Tree->Resolve());
		}
		desc.Pool = Pool.get();
		Registry = std::make_unique<CAssetRegistry>(std::move(desc));
		Registry->Start();
		ASSERT_TRUE(Registry->WaitForInitialScan(60.0));
		ASSERT_TRUE(Settle());
		Model = IdOf(ModelPath);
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

	void Rescan (std::initializer_list<FStringView> MountPaths)
	{
		std::vector<FString> paths;
		for (const FStringView path : MountPaths)
		{
			paths.emplace_back(path);
		}
		ASSERT_TRUE(Registry->ScanPathsSynchronous(paths, 60.0));
		ASSERT_TRUE(Settle());
	}

	// A registry commit that leaves the model as it was: the next Ensure plans again.
	void TouchAnotherFile ()
	{
		static uint32 touches = 0u;
		WriteContent("Інше/Інше.txt", FString::Format("touched {}", ++touches).View());
		Rescan({ "/Project/Інше/Інше.txt" });
	}

	CBuildService& MakeService (bool bWriter = true, float VerifyPercent = 0.0f)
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
		desc.VerifyPercent = VerifyPercent;
		FString error;
		std::unique_ptr<CBuildService> service = CreateBuildService(desc, &error);
		EXPECT_NE(service, nullptr) << error.CStr();
		Services.push_back(std::move(service));
		return *Services.back();
	}

	void EndServices ()
	{
		Services.clear();
		Ddc.ResetCounters();
	}

	/**
	 * Pumps Service, after Ensure calls, until every step that could run has: the pool runs only Running tasks - the tool's
	 * exports held at the fake's latch - with nothing queued and no completion left to pump. Each Ensure's record step was
	 * admitted by the first Tick (a step of no class), ran, and asked for its Translate step (a record step needs it before
	 * its builder runs), whose Need the pumped completion handed to the scheduler: so each of those Translate steps is queued,
	 * waiting for its tool's place (decision 17). An event, never a delay (log decision 22).
	 */
	[[nodiscard]] bool PumpUntilQueuedBehindTheTool (CBuildService& Service, uint32 Running)
	{
		return Service.PumpUntil([&]
		{
			const jobs::SWorkerPoolStats stats = Pool->GetStats();
			return stats.Running == Running && stats.Queued == 0u && stats.CompletionsWaiting == 0u;
		}, 30.0);
	}

	[[nodiscard]] SAssetId64 IdOf (FStringView MountPath) const
	{
		const CRegistryView& view = Registry->Live();
		SAssetData data;
		const std::optional<SRecordId> record = view.FindByPath(MountPath);
		EXPECT_TRUE(record.has_value()) << FString(MountPath).CStr() << " has no record";
		return record && view.GetRecord(*record, data) ? data.Id64 : SAssetId64 {};
	}

	// Another model record (a .toolmodel of its own bytes), before the registry starts.
	void AddModel (FStringView Name, FStringView Guid) const
	{
		const FString relative = FString::Format("Моделі/{}.toolmodel", Name);
		WriteContent(relative.View(), FString::Format("model {}\n", Name).View());
		WriteMeta(relative.View(), Guid);
	}

	[[nodiscard]] std::vector<SBuildStateEntry> ReadEntries () const
	{
		std::vector<SBuildStateEntry> entries;
		(void)CBuildStateLog::ReadEntries(
			GetBuildStatePath(ProjectDir()), [&entries] (const SBuildStateEntry& Entry) { entries.push_back(Entry); },
			nullptr, EBuildStateRead::WithKeyBlob);
		return entries;
	}

	// The latest BuildState entry of Builder's step of the record with Guid.
	[[nodiscard]] std::optional<SBuildStateEntry> EntryOf (FStringView Builder, FStringView Guid = ModelGuid) const
	{
		const SGuid guid = SGuid::Parse(Guid).value_or(SGuid {});
		for (SBuildStateEntry& entry : ReadEntries())
		{
			if (entry.Step.Builder == Builder && entry.Step.Asset.View().StartsWith(guid.ToString().View()))
			{
				return std::move(entry);
			}
		}
		return std::nullopt;
	}

	// The value Name of the Translate step's stored record that Entry names.
	[[nodiscard]] std::vector<uint8> ValueOf (const SBuildStateEntry& Entry, FStringView Name)
	{
		const std::optional<SDdcRecord> record = Ddc.GetRecord("Intermediate", Entry.Key, EDdcRead::Values);
		const SDdcValue* const value = record ? record->FindValue(Name) : nullptr;
		return value != nullptr ? value->Bytes : std::vector<uint8>();
	}

	static FString Failure (CBuildService& Service, SAssetId64 Id)
	{
		FString why;
		(void)Service.GetFailure(Id, why);
		return why;
	}

	/**
	 * The label index's key of the source at MountPath as the tool importer's Analyze computes it (decision 29): its
	 * AnalyzeVersion, the Translate row's version, the tool script's hash, the AnalyzeHash its Analyze sees (the rules' settings
	 * hash alone: the registry hands a tool importer's Analyze the hash without the folder's analyze filter hash, XF3's
	 * unavailable-1), the file's mount path (XF3's labels-1) and its stat now.
	 */
	[[nodiscard]] hash::SContentHash ExpectedLabelKey (FStringView MountPath) const
	{
		const CRulesEngine& rules = Registry->GetRules();
		std::vector<SDiagnostic> ignored;
		const std::shared_ptr<const SScanScope> scope = rules.OpenFolderScope(GetMountPathParent(MountPath), ignored);
		EXPECT_NE(scope, nullptr);
		SFileFacts facts;
		facts.Type = reflect::core_types::Get().Raw;
		const SEffectiveFileSettings settings = rules.ResolveFile(*scope, MountPath, facts, false);
		const uint64 analyzeHash = settings.Settings.AnalyzeHash;
		SBuilderKeyVersion version;
		EXPECT_TRUE(FindTranslateKeyVersion(ToolTranslateBuilderName, version));
		const std::optional<std::filesystem::path> path = Registry->GetMounts().FromMountPath(MountPath);
		const std::optional<platform::SFileStat> stat = path ? platform::Stat(*path) : std::nullopt;
		EXPECT_TRUE(stat.has_value());
		return MakeToolLabelKey(
			GToolImporter.GetInfo().AnalyzeVersion, version, Tool.GetIdentity().ScriptHash, analyzeHash, MountPath,
			stat ? stat->Identity : platform::SFileIdentity {}, stat ? stat->Size : 0u, stat ? stat->LastWriteTime : 0);
	}

	// Relocates the tool after its identity changed (the identity cache's next locate).
	void Relocate ()
	{
#if FRT_WITH_DEV_TOOLS
		CExternalTools::Get().SetToolForTest(&Tool);
#endif
	}

	std::unique_ptr<test::rules::CRulesTree> Tree;
	CDerivedDataCache Ddc;
	CAssetHeap Heap;
	std::unique_ptr<jobs::CWorkerPool> Pool;
	std::unique_ptr<CAssetRegistry> Registry;
	std::vector<std::unique_ptr<CDdcChunkSource>> Chunks;
	std::vector<std::unique_ptr<CBuildService>> Services;
	test::CFakeExternalTool Tool;
	test::CFakeExternalTool Blender { "Blender" };   // a code-list tool's stand-in, for the cases that set it instead of Tool
#if FRT_WITH_DEV_TOOLS
	std::optional<CScopedTranslateRowForTest> Seam;
#endif
	bool bRegistered = false;
	SAssetId64 Model;
};
}


// ---------------- The key (decision 23) ----------------

// A tool step's KeyBlob holds "Tool": a new executable path or export directory keys it alike (the next service publishes it
// from the main thread, no export), while a new version string, script hash or bridge version each key it anew and export
// again. Seen failing with the Tool record left out of the key (every change was a state hit: no export).
TEST_F(BuildServiceToolTest, TheKeyHoldsTheToolAndMovesWithItsVersionScriptAndBridgeOnly)
{
	StartRegistry();
	{
		CBuildService& service = MakeService();
		ASSERT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
			<< Failure(service, Model).CStr();
	}
	const std::optional<SBuildStateEntry> first = EntryOf(ToolTranslateBuilderName);
	ASSERT_TRUE(first.has_value());
	EXPECT_TRUE(HasRecordField(first->KeyBlob, "Tool"));
	EXPECT_TRUE(HasBytes(first->KeyBlob, Tool.GetIdentity().Version.View()));
	ASSERT_EQ(Tool.GetRuns(), 1u);

	std::vector<hash::SContentHash> keys { first->StaticKey };
	const auto change = [&] (FStringView What, bool bExports, auto Edit)
	{
		SCOPED_TRACE(FString(What).CStr());
		EndServices();
		assets::SToolIdentity identity = Tool.GetIdentity();
		Edit(identity);
		Tool.SetIdentity(identity);
		Relocate();
		const uint32 runs = Tool.GetRuns();
		CBuildService& service = MakeService();
		ASSERT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
			<< Failure(service, Model).CStr();
		const std::optional<SBuildStateEntry> entry = EntryOf(ToolTranslateBuilderName);
		ASSERT_TRUE(entry.has_value());
		if (bExports)
		{
			EXPECT_EQ(Tool.GetRuns(), runs + 1u) << "exported again for the new key";
			EXPECT_EQ(std::count(keys.begin(), keys.end(), entry->StaticKey), 0) << "a key seen before";
			keys.push_back(entry->StaticKey);
		}
		else
		{
			EXPECT_EQ(Tool.GetRuns(), runs) << "keyed alike: no export";
			EXPECT_EQ(entry->StaticKey, keys.back());
			EXPECT_GE(service.GetCounters().StateHits, 2u)
				<< "the record's step and its Translate step, from the main thread";
		}
	};
	change(
		"the executable's path", false,
		[] (assets::SToolIdentity& Identity) { Identity.Exe = "D:/Інше місце/FakeTool.exe"; });
	{
		SCOPED_TRACE("the export directory");
		EndServices();
		SToolSettings settings;
		settings.DdcRoot = Tree->Tree.Root / "Інший DDC";
		CExternalTools::Get().Reconfigure(settings);
		const uint32 runs = Tool.GetRuns();
		CBuildService& service = MakeService();
		ASSERT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready);
		EXPECT_EQ(Tool.GetRuns(), runs);
	}
	change(
		"the version string", true,
		[] (assets::SToolIdentity& Identity) { Identity.Version = "1.0.1 111111111111 fake_exporter 1.0.1"; });
	change("the script's hash", true, [] (assets::SToolIdentity& Identity)
	{
		Identity.ScriptHash = hash::HashContent(FStringView("another script").AsBytes());
	});
	change(
		"the bridge's version", true,
		[] (assets::SToolIdentity& Identity) { Identity.BridgeVersion.Bytes[0] ^= 0xFFu; });
}

// With no identity known (a cold identity cache: the tool's version unknown until a process says it), the main thread does not
// key a tool step: a warm record's Ensure goes to a worker, which keys after EnsureIdentity - one process started, which says the
// identity, and no export (the entry is current) - and, the identity known from then on, the next Ensure is the main thread's.
// Seen failing with no EnsureIdentity before keying (no process started for the identity: the step failed with IMP010).
TEST_F(BuildServiceToolTest, AColdIdentityKeysAfterEnsureIdentityAndTheFastPathDeclinesMeanwhile)
{
	StartRegistry();
	{
		CBuildService& warm = MakeService();
		ASSERT_EQ(warm.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready);
	}
	EndServices();
	Tool.Shutdown();   // no process runs
	Tool.SetColdCache(true);
	Relocate();
	ASSERT_FALSE(CExternalTools::Get().GetStatus("FakeTool").Identity.has_value()) << "the premise: no identity known";
	const uint32 starts = Tool.GetStarts();
	const uint32 runs = Tool.GetRuns();

	CBuildService& service = MakeService();
	EXPECT_EQ(service.Ensure(Model, EBuildPriority::Visible), EEnsureResult::Building) << "the fast path declined";
	EXPECT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
		<< Failure(service, Model).CStr();
	EXPECT_EQ(Tool.GetStarts(), starts + 1u) << "EnsureIdentity started a process for its hello";
	EXPECT_EQ(Tool.GetRuns(), runs) << "no export: the entry keyed with that identity is current";
	EXPECT_EQ(service.GetCounters().StateHits, 0u);
	EXPECT_EQ(service.GetCounters().Translated, 0u);
	ASSERT_TRUE(CExternalTools::Get().GetStatus("FakeTool").Identity.has_value());

	TouchAnotherFile();
	EXPECT_EQ(service.Ensure(Model, EBuildPriority::Visible), EEnsureResult::Ready) << "the main thread keys it now";
	EXPECT_EQ(Tool.GetStarts(), starts + 1u);
}

// Decision 38: a tool step's BuildState entry is stamped with its record's AnalyzeStamp (MakeRecordAnalyzeStamp at both sites),
// so the next service's Ensure publishes from the main thread - the record's step and its Translate step both state hits - and
// asks the tool nothing. Seen failing with the step's stamp made with another tool term than the record's (MakeAnalyzeStamp(...,
// 1) in ResolveSettings: the second Ensure went to a worker and Building).
TEST_F(BuildServiceToolTest, TheStepEntryStampIsTheRecordsStampSoASecondEnsureIsABuildStateHit)
{
	StartRegistry();
	{
		CBuildService& service = MakeService();
		ASSERT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
			<< Failure(service, Model).CStr();
	}
	const std::optional<SBuildStateEntry> entry = EntryOf(ToolTranslateBuilderName);
	ASSERT_TRUE(entry.has_value());
	const CRegistryView& view = Registry->Live();
	const std::optional<SRecordId> record = view.Find(Model);
	ASSERT_TRUE(record.has_value());
	EXPECT_EQ(entry->AnalyzeStamp, GetTables(view).Assets.AnalyzeStamp[record->Value]);
	EXPECT_NE(entry->AnalyzeStamp, 0u);

	EndServices();
	const uint32 runs = Tool.GetRuns();
	CBuildService& service = MakeService();
	EXPECT_EQ(service.Ensure(Model, EBuildPriority::Visible), EEnsureResult::Ready)
		<< "a BuildState hit on the main thread";
	EXPECT_EQ(service.GetCounters().StateHits, 2u);
	EXPECT_EQ(Tool.GetRuns(), runs);
}


// ---------------- Reported inputs (decision 22) ----------------

// A reported input inside a mount is a Build:File input with its stamp, and its edit exports again (V4 without Blender); a
// missing one is an absent input, which stays current while it is missing and exports again once it is created. The label
// table names each by mount path. Seen failing with RunTool reading no reported input (no File input; the edit exported
// nothing).
TEST_F(BuildServiceToolTest, AReportedInputIsABuildFileInputWhoseEditOrCreationExportsAgain)
{
	WriteContent("Бібліотеки/Ліб.tlib", "library, version 1");
	StartRegistry();
	test::SFakeToolExport canned;
	canned.Files.push_back(SToolFile { FString("export.gltf"), ToBytes("exported") });
	canned.Inputs = { ContentPath("Бібліотеки/Ліб.tlib"), ContentPath("Бібліотеки/Пізніше.tlib") };
	Tool.SetExport(ContentPath(ModelRelative), canned);
	CBuildService& service = MakeService();
	ASSERT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
		<< Failure(service, Model).CStr();
	const std::optional<SBuildStateEntry> entry = EntryOf(ToolTranslateBuilderName);
	ASSERT_TRUE(entry.has_value());
	const auto input = [&entry] (FStringView Name) -> const SDdcInput*
	{
		const auto found = std::find_if(
			entry->Inputs.begin(), entry->Inputs.end(),
			[Name] (const SDdcInput& Input) { return Input.Kind == "File" && Input.Name == Name; });
		return found != entry->Inputs.end() ? &*found : nullptr;
	};
	ASSERT_NE(input("/Project/Бібліотеки/Ліб.tlib"), nullptr);
	EXPECT_TRUE(input("/Project/Бібліотеки/Ліб.tlib")->Hash.IsValid());
	ASSERT_NE(input("/Project/Бібліотеки/Пізніше.tlib"), nullptr) << "the missing input, recorded absent";
	EXPECT_FALSE(input("/Project/Бібліотеки/Пізніше.tlib")->Hash.IsValid());
	EXPECT_TRUE(std::any_of(
		entry->FileStamps.begin(), entry->FileStamps.end(),
		[] (const SBuildFileStamp& Stamp) { return Stamp.Name == "/Project/Бібліотеки/Ліб.tlib"; }));
	const FString labels(AsText(ValueOf(*entry, ToolLabelsValueName)));
	EXPECT_TRUE(labels.Contains("\"input\":\"/Project/Бібліотеки/Ліб.tlib\",\"exists\":true")) << labels.CStr();
	EXPECT_TRUE(labels.Contains("\"input\":\"/Project/Бібліотеки/Пізніше.tlib\",\"exists\":false")) << labels.CStr();
	ASSERT_EQ(Tool.GetRuns(), 1u);

	TouchAnotherFile();
	EXPECT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready);
	EXPECT_EQ(Tool.GetRuns(), 1u) << "nothing changed: no export";

	WriteContent("Бібліотеки/Ліб.tlib", "library, version 2");
	Rescan({ "/Project/Бібліотеки/Ліб.tlib" });
	EXPECT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready);
	EXPECT_EQ(Tool.GetRuns(), 2u) << "the library's edit exported again";

	WriteContent("Бібліотеки/Пізніше.tlib", "created later");
	Rescan({ "/Project/Бібліотеки/Пізніше.tlib" });
	EXPECT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready);
	EXPECT_EQ(Tool.GetRuns(), 3u) << "the missing input's creation exported again";
}

// An input outside every mount is IMP012, with its two fixes, and the step fails (decision 32); its failure writes no label
// index record. Seen failing with the IMP012 code left off the diagnostic (the failure named no IMP012); with the outside path
// merely ignored the step still fails, on the re-check (the read finds no such file), which is why the code is what is checked.
TEST_F(BuildServiceToolTest, AnInputOutsideEveryMountIsImp012AndTheStepFails)
{
	const std::filesystem::path outside = Tree->Tree.Root / "Поза монтуванням" / "Текстура.png";
	ASSERT_TRUE(platform::WriteFileBytes(outside, ToBytes("outside")));
	StartRegistry();
	test::SFakeToolExport canned;
	canned.Files.push_back(SToolFile { FString("export.gltf"), ToBytes("exported") });
	canned.Inputs = { outside };
	Tool.SetExport(ContentPath(ModelRelative), canned);
	CBuildService& service = MakeService();
	ASSERT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Failed);
	const FString why = Failure(service, Model);
	EXPECT_TRUE(why.Contains("IMP012")) << why.CStr();
	EXPECT_TRUE(why.Contains("Pack Resources")) << why.CStr();
	EXPECT_TRUE(why.Contains("move the file into a mount")) << why.CStr();
	EXPECT_EQ(GMainBuilds.load(), 0u);
	SToolLabelRecord record;
	EXPECT_FALSE(ReadToolLabels(Ddc, ExpectedLabelKey(ModelPath), record))
		<< "a failed Translate writes no label record";
}

// A pass-through image (a written copy of a file the source uses unchanged) is read by path only: the Translate's resolver
// records it as a Build:Path input, and RunTool reads it through no ReadInputFile, though the tool reports it among its inputs
// too, as the export script does. So a repaint of it exports nothing (Translated unchanged) and only its own record rebuilds,
// and the label index's stamps hold no pass-through. Seen failing with pass-throughs read as inputs (the repaint exported
// again).
TEST_F(BuildServiceToolTest, APassThroughIsABuildPathInputAndItsRepaintRebuildsOnlyItsOwnRecord)
{
	WriteContent("Текстури/Колір.timg", "colour, painted once");
	WriteMeta("Текстури/Колір.timg", "3c5e7a9b1d3f45c9b1d3f5a7c9e1a3b5");
	StartRegistry();
	const SAssetId64 image = IdOf("/Project/Текстури/Колір.timg");
	test::SFakeToolExport canned;
	canned.Files.push_back(SToolFile { FString("export.gltf"), ToBytes("exported") });
	canned.Files.push_back(SToolFile { FString("Колір.timg"), ToBytes("colour, painted once") });
	canned.PassThrough.push_back(
		SToolPassThrough { FString("Колір.timg"), FString::FromPath(ContentPath("Текстури/Колір.timg")), FString() });
	canned.Inputs = { ContentPath("Текстури/Колір.timg") };
	Tool.SetExport(ContentPath(ModelRelative), canned);
	CBuildService& service = MakeService();
	ASSERT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
		<< Failure(service, Model).CStr();
	ASSERT_EQ(service.EnsureNow(image, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready);
	const std::optional<SBuildStateEntry> entry = EntryOf(ToolTranslateBuilderName);
	ASSERT_TRUE(entry.has_value());
	EXPECT_TRUE(std::any_of(entry->Inputs.begin(), entry->Inputs.end(), [] (const SDdcInput& Input)
	{
		return Input.Kind == "Path" && Input.Name == "/Project/Текстури/Колір.timg";
	})) << "the resolver's Build:Path input";
	EXPECT_FALSE(std::any_of(entry->Inputs.begin(), entry->Inputs.end(), [] (const SDdcInput& Input)
	{
		return Input.Kind == "File" && Input.Name == "/Project/Текстури/Колір.timg";
	})) << "read as a Build:File input";
	EXPECT_TRUE(FString(AsText(ValueOf(*entry, "Intermediate")))
		.Contains("texture /Project/Текстури/Колір.timg: 3c5e7a9b1d3f45c9b1d3f5a7c9e1a3b5"));
	SToolLabelRecord record;
	ASSERT_TRUE(ReadToolLabels(Ddc, ExpectedLabelKey(ModelPath), record));
	EXPECT_TRUE(record.Inputs.empty()) << "a pass-through is no Build:File stamp of the label index";
	const uint64 translated = service.GetCounters().Translated;
	ASSERT_EQ(GImageBuilds.load(), 1u);

	WriteContent("Текстури/Колір.timg", "colour, painted again");
	Rescan({ "/Project/Текстури/Колір.timg" });
	EXPECT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready);
	EXPECT_EQ(service.GetCounters().Translated, translated) << "the repaint exported again";
	EXPECT_EQ(Tool.GetRuns(), 1u);
	EXPECT_EQ(service.EnsureNow(image, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready);
	EXPECT_EQ(GImageBuilds.load(), 2u) << "its own record rebuilt";
}

// A path the tool reports in another case (as the artist typed it) maps to its listed spelling, the registry's mount path: the
// File input and the label table name the record the registry holds. Seen failing with the reported spelling kept (the input
// named "/Project/БІБЛІОТЕКИ/ЛІБ.TIMG", which the registry does not hold).
TEST_F(BuildServiceToolTest, AnInputReportedInAnotherCaseMapsToItsListedSpellingAndTheRegistrysMountPath)
{
	WriteContent("Бібліотеки/Ліб.timg", "a library the registry holds");
	WriteMeta("Бібліотеки/Ліб.timg", "4d6f8b0c2e4a46d0c2e4a6b8d0f2b4c6");
	StartRegistry();
	test::SFakeToolExport canned;
	canned.Files.push_back(SToolFile { FString("export.gltf"), ToBytes("exported") });
	canned.Inputs = { ContentPath("БІБЛІОТЕКИ/ЛІБ.TIMG") };
	Tool.SetExport(ContentPath(ModelRelative), canned);
	CBuildService& service = MakeService();
	ASSERT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
		<< Failure(service, Model).CStr();
	const std::optional<SBuildStateEntry> entry = EntryOf(ToolTranslateBuilderName);
	ASSERT_TRUE(entry.has_value());
	const auto file = std::find_if(
		entry->Inputs.begin(), entry->Inputs.end(), [] (const SDdcInput& Input) { return Input.Kind == "File"; });
	ASSERT_NE(file, entry->Inputs.end());
	EXPECT_EQ(file->Name, "/Project/Бібліотеки/Ліб.timg");
	EXPECT_TRUE(file->Hash.IsValid());
	EXPECT_TRUE(Registry->Live().FindByPath(file->Name.View()).has_value()) << "the registry's mount path";
	EXPECT_TRUE(
		FString(AsText(ValueOf(*entry, ToolLabelsValueName))).Contains("\"input\":\"/Project/Бібліотеки/Ліб.timg\""));
}


namespace
{
// Path's last segment as its 8.3 alias (GetShortPathNameW), or nullopt; equal to its name on a volume that makes none.
std::optional<std::filesystem::path> GetShortName (const std::filesystem::path& Path)
{
	std::filesystem::path::value_type buffer[1024] = {};
	const DWORD length = GetShortPathNameW(Path.c_str(), buffer, static_cast<DWORD>(std::size(buffer)));
	if (length == 0u || length >= std::size(buffer))
	{
		return std::nullopt;
	}
	return std::filesystem::path(buffer).filename();
}

// Path with every segment that has an 8.3 alias spelled by it (GetShortPathNameW), or nullopt.
std::optional<std::filesystem::path> GetShortPath (const std::filesystem::path& Path)
{
	std::filesystem::path::value_type buffer[1024] = {};
	const DWORD length = GetShortPathNameW(Path.c_str(), buffer, static_cast<DWORD>(std::size(buffer)));
	if (length == 0u || length >= std::size(buffer))
	{
		return std::nullopt;
	}
	return platform::NormalizePath(std::filesystem::path(buffer));
}
}


// A path the tool reports through an 8.3 alias of a folder (Blender keeps a path as the artist typed or relinked it,
// "...\БІБЛІ~1\Ліб.timg") maps to the long name the folder's listing gives - platform::GetListedSpelling (FindFirstFileExW)
// finds the long name an alias stands for - and so to the registry's mount path. Seen failing with the build service's own
// listing (its stand-in before log decision 11, which compared names only): the alias matched no listed name, and the input
// kept it, a mount path the registry does not hold. Skipped on a volume that makes no 8.3 names (the scratch tree is under
// %TEMP%, whose volume on PC-ROG makes them).
TEST_F(BuildServiceToolTest, AnInputReportedThroughAnEightDotThreeAliasMapsToItsLongName)
{
	WriteContent("Бібліотеки Довгі/Ліб.timg", "a library the registry holds");
	WriteMeta("Бібліотеки Довгі/Ліб.timg", "5e7f9b1c3d5f47e1b3d5f7a9c1e3a5b7");
	const std::filesystem::path folder = ContentPath("Бібліотеки Довгі");
	const std::optional<std::filesystem::path> alias = GetShortName(folder);
	ASSERT_TRUE(alias.has_value()) << "GetShortPathNameW failed";
	if (*alias == folder.filename())
	{
		GTEST_SKIP() << "the scratch tree's volume makes no 8.3 names: " << FString::FromPath(folder).CStr();
	}
	StartRegistry();
	test::SFakeToolExport canned;
	canned.Files.push_back(SToolFile { FString("export.gltf"), ToBytes("exported") });
	canned.Inputs = { folder.parent_path() / *alias / FStringView("Ліб.timg").ToPath() };
	Tool.SetExport(ContentPath(ModelRelative), canned);
	CBuildService& service = MakeService();
	ASSERT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
		<< Failure(service, Model).CStr();
	const std::optional<SBuildStateEntry> entry = EntryOf(ToolTranslateBuilderName);
	ASSERT_TRUE(entry.has_value());
	const auto file = std::find_if(
		entry->Inputs.begin(), entry->Inputs.end(), [] (const SDdcInput& Input) { return Input.Kind == "File"; });
	ASSERT_NE(file, entry->Inputs.end());
	EXPECT_EQ(file->Name, "/Project/Бібліотеки Довгі/Ліб.timg") << "reported as " << FString::FromPath(*alias).CStr();
	EXPECT_TRUE(Registry->Live().FindByPath(file->Name.View()).has_value()) << "the registry's mount path";
}

// Decision 22 with log decision 11 (XW's review): a mount root spelled through an 8.3 alias - a project opened through a short
// path, or a %TEMP% that is one (a CI runner's C:\Users\RUNNER~1) - still maps what the tool reports below it. Blender reports
// a library relative to the file it opened, so in the root's alias spelling; that path's listed spelling (the long names) is
// matched against the root's own listed spelling, and maps to the registry's mount path. Seen failing with the listed
// spelling given to ToMountPath alone (an alias-spelled root holds no long-named path: IMP012, and the step failed). Skipped
// on a volume that makes no 8.3 names.
TEST_F(BuildServiceToolTest, AnInputBelowAMountRootSpelledThroughAnEightDotThreeAliasMapsToItsMountPath)
{
	WriteContent("Бібліотеки/Ліб.timg", "a library the registry holds");
	WriteMeta("Бібліотеки/Ліб.timg", "6a8c0e2f4b6d48f2a4c6e8b0d2f4a6c8");
	const std::optional<std::filesystem::path> shortProject = GetShortPath(ProjectDir());
	ASSERT_TRUE(shortProject.has_value()) << "GetShortPathNameW failed";
	if (*shortProject == platform::NormalizePath(ProjectDir()))
	{
		GTEST_SKIP() << "the scratch tree's volume makes no 8.3 names: " << FString::FromPath(ProjectDir()).CStr();
	}
	StartRegistry(*shortProject);
	const std::filesystem::path content = *shortProject / "Content";
	const SMount* const project = Registry->GetMounts().Find("Project");
	ASSERT_NE(project, nullptr);
	ASSERT_EQ(platform::NormalizePath(project->ContentDir), content)
		<< "the premise: the mount root as the alias spells it";
	test::SFakeToolExport canned;
	canned.Files.push_back(SToolFile { FString("export.gltf"), ToBytes("exported") });
	canned.Inputs = { content / FStringView("Бібліотеки/Ліб.timg").ToPath() };   // as Blender reports it: by the opened file's path
	Tool.SetExport(content / FStringView(ModelRelative).ToPath(), canned);
	CBuildService& service = MakeService();
	ASSERT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
		<< Failure(service, Model).CStr();
	ASSERT_FALSE(Tool.GetRequests().empty());
	EXPECT_EQ(
		platform::NormalizePath(Tool.GetRequests().back().Source.ToPath()),
		platform::NormalizePath(content / FStringView(ModelRelative).ToPath()))
		<< "the premise: the tool opened the file through the alias";
	const std::optional<SBuildStateEntry> entry = EntryOf(ToolTranslateBuilderName);
	ASSERT_TRUE(entry.has_value());
	const auto file = std::find_if(
		entry->Inputs.begin(), entry->Inputs.end(), [] (const SDdcInput& Input) { return Input.Kind == "File"; });
	ASSERT_NE(file, entry->Inputs.end());
	EXPECT_EQ(file->Name, "/Project/Бібліотеки/Ліб.timg");
	EXPECT_TRUE(Registry->Live().FindByPath(file->Name.View()).has_value()) << "the registry's mount path";
}


// ---------------- The re-check (decision 22) ----------------

// The source rewritten inside the run (the fake's mutate: after it statted the inputs, before it answers) discards the result,
// and the step is planned again on its worker: its source read again, the tool asked again, the new bytes committed. Seen
// failing with no re-check of the source (one export, the earlier bytes committed).
TEST_F(BuildServiceToolTest, TheSourceRewrittenInsideTheRunDiscardsTheResultAndTheStepRunsAgain)
{
	StartRegistry();
	Tool.SetMutate(ContentPath(ModelRelative), 1u);
	CBuildService& service = MakeService();
	ASSERT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
		<< Failure(service, Model).CStr();
	EXPECT_EQ(Tool.GetRuns(), 2u);
	EXPECT_EQ(service.GetCounters().Translated, 2u);
	const std::optional<SBuildStateEntry> entry = EntryOf(ToolTranslateBuilderName);
	ASSERT_TRUE(entry.has_value());
	EXPECT_TRUE(FString(AsText(ValueOf(*entry, "Intermediate")))
		.StartsWith(FString::Format("export.gltf\n{}\n", ModelSource.Len() + 1u).View()))
		<< "the export of the rewritten source";
}

// An input first reported by this run, rewritten inside it (the tool reports the stat it took before the write), discards the
// result; the next run commits the new content, and a DDC lookup afterwards (a service without BuildState) serves the second
// export, never the first, which was never stored (the nondeterministic fake marks each export with its count). Seen failing
// with no re-check of the inputs against the tool's stats (the first export committed).
TEST_F(BuildServiceToolTest, AnInputRewrittenInsideTheRunDiscardsTheResultAndNoLookupServesTheFirstExport)
{
	WriteContent("Бібліотеки/Ліб.tlib", "library, version 1");
	StartRegistry();
	test::SFakeToolExport canned;
	canned.Files.push_back(SToolFile { FString("export.gltf"), ToBytes("exported") });
	canned.Inputs = { ContentPath("Бібліотеки/Ліб.tlib") };
	Tool.SetExport(ContentPath(ModelRelative), canned);
	Tool.SetNondeterministic(true);
	Tool.SetMutate(ContentPath("Бібліотеки/Ліб.tlib"), 1u);
	{
		CBuildService& service = MakeService();
		ASSERT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
			<< Failure(service, Model).CStr();
	}
	ASSERT_EQ(Tool.GetRuns(), 2u);
	const std::optional<SBuildStateEntry> entry = EntryOf(ToolTranslateBuilderName);
	ASSERT_TRUE(entry.has_value());
	const std::vector<uint8> committed = ValueOf(*entry, "Intermediate");
	ASSERT_FALSE(committed.empty());
	EXPECT_EQ(committed.back(), 2u) << "the second export's mark";

	EndServices();
	std::error_code ec;
	std::filesystem::remove(GetBuildStatePath(ProjectDir()), ec);
	Rescan({ "/Project/Бібліотеки/Ліб.tlib" });
	CBuildService& lookup = MakeService();
	ASSERT_EQ(lookup.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready);
	EXPECT_EQ(Tool.GetRuns(), 2u) << "a DDC hit: no export";
	const std::optional<SBuildStateEntry> found = EntryOf(ToolTranslateBuilderName);
	ASSERT_TRUE(found.has_value());
	EXPECT_EQ(ValueOf(*found, "Intermediate"), committed);
}

// The identity a result came from differs from the one the step's key holds (a tool updated between the key and its answer):
// the result is discarded, and the step keys again with the new identity and commits. Seen failing with no identity check (the
// first answer committed under the old identity's key).
TEST_F(BuildServiceToolTest, AnIdentityChangeBetweenTheKeyAndTheResultDiscardsItAndTheStepKeysAgain)
{
	StartRegistry();
	ASSERT_TRUE(CExternalTools::Get().GetStatus("FakeTool").Identity.has_value())
		<< "the premise: located with its first identity";
	assets::SToolIdentity updated = Tool.GetIdentity();
	updated.Version = "1.0.2 222222222222 fake_exporter 1.0.2";
	Tool.SetIdentity(updated);   // the processes' hello says it; the located identity does not yet
	CBuildService& service = MakeService();
	ASSERT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
		<< Failure(service, Model).CStr();
	EXPECT_EQ(Tool.GetRuns(), 2u);
	const std::optional<SBuildStateEntry> entry = EntryOf(ToolTranslateBuilderName);
	ASSERT_TRUE(entry.has_value());
	EXPECT_TRUE(HasBytes(entry->KeyBlob, updated.Version.View())) << "keyed with the identity that answered";
}

// GetTranslateToolVersion (M9c decision 41, [32]: the cook report's toolVersion) reads the Tool record of the record's Translate
// KeyBlob: nothing before the step ran, the fake's version once it committed, and from a new service the version BuildState
// recorded - not the tool's now, after an update that rebuilt nothing yet; nothing for a record whose importer names no tool.
// Seen failing with the record's "Name" field read in place of its "Version" ("FakeTool").
TEST_F(BuildServiceToolTest, GetTranslateToolVersionReadsTheVersionItsTranslateStepWasKeyedWith)
{
	WriteContent("Текстури/Інша.timg", "another record");
	AddModel("Бриг", "5e7a9c1d3f5b47e1d3f5b7c9e1a3c5d7");
	StartRegistry();
	const SAssetId64 brig = IdOf("/Project/Моделі/Бриг.toolmodel");
	const SAssetId64 image = IdOf("/Project/Текстури/Інша.timg");
	const FString built = Tool.GetIdentity().Version;
	{
		CBuildService& service = MakeService();
		EXPECT_FALSE(service.GetTranslateToolVersion(Model).has_value()) << "not built yet";
		ASSERT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
			<< Failure(service, Model).CStr();
		EXPECT_EQ(service.GetTranslateToolVersion(Model).value_or(FString()), built);
		EXPECT_FALSE(service.GetTranslateToolVersion(brig).has_value()) << "its Translate step never ran";
		ASSERT_EQ(service.EnsureNow(image, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready);
		EXPECT_FALSE(service.GetTranslateToolVersion(image).has_value()) << "its importer names no tool";
	}
	EndServices();
	assets::SToolIdentity updated = Tool.GetIdentity();
	updated.Version = "1.0.4 444444444444 fake_exporter 1.0.4";
	Tool.SetIdentity(updated);
	Relocate();
	const CBuildService& next = MakeService();
	EXPECT_EQ(next.GetTranslateToolVersion(Model).value_or(FString()), built)
		<< "the version BuildState recorded, from the log";
}

// Two consecutive discards fail the step with "the source kept changing while the tool ran", which BuildState does not keep
// (the next plan asks the tool again). Seen failing with every discard planned again (a third export, Ready).
TEST_F(BuildServiceToolTest, TwoConsecutiveDiscardsFailTheStepWithTheSourceKeptChanging)
{
	StartRegistry();
	Tool.SetMutate(ContentPath(ModelRelative), 2u);
	CBuildService& service = MakeService();
	ASSERT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Failed);
	EXPECT_TRUE(Failure(service, Model).Contains("the source kept changing while the tool ran"))
		<< Failure(service, Model).CStr();
	EXPECT_EQ(Tool.GetRuns(), 2u);
	EXPECT_FALSE(EntryOf(ToolTranslateBuilderName).has_value()) << "not recorded";
}


// ---------------- Admission (decision 17) ----------------

// With a process limit of 1, three tool steps run one at a time, the queued ones in priority order (Escalated before
// Background), while another record's step runs and finishes beside the one in the tool; never more than one worker blocks in
// the tool. The first export waits at the fake's latch until the other record built and the two others are queued behind it,
// so no premise rests on a delay (log decision 22). Seen failing with tool steps admitted as any other (three in the tool at
// once).
TEST_F(BuildServiceToolTest, ToolStepsOfALimitOfOneRunOneAtATimeInPriorityOrderBesideOtherSteps)
{
	AddModel("Бриг", "5e7a9c1d3f5b47e1d3f5b7c9e1a3c5d7");
	AddModel("Шхуна", "6f8b0d2e4a6c48f2e4a6c8d0f2b4d6e8");
	WriteContent("Текстури/Інша.timg", "another record");
	StartRegistry();
	const SAssetId64 brig = IdOf("/Project/Моделі/Бриг.toolmodel");
	const SAssetId64 schooner = IdOf("/Project/Моделі/Шхуна.toolmodel");
	const SAssetId64 other = IdOf("/Project/Текстури/Інша.timg");
	Tool.HoldExports();
	CBuildService& service = MakeService();
	ASSERT_EQ(service.Ensure(Model, EBuildPriority::Background), EEnsureResult::Building);
	ASSERT_TRUE(service.PumpUntil([this] { return Tool.GetHeld() == 1u; }, 10.0)) << "the first export is in the tool";
	ASSERT_EQ(service.Ensure(brig, EBuildPriority::Background), EEnsureResult::Building);
	ASSERT_EQ(service.Ensure(schooner, EBuildPriority::Escalated), EEnsureResult::Building);
	EXPECT_EQ(service.EnsureNow(other, EBuildPriority::Visible, EBuildCheck::None, 10.0), EEnsureResult::Ready);
	EXPECT_EQ(GInTool.load(), 1u) << "the other record's step finished beside the export";
	ASSERT_TRUE(PumpUntilQueuedBehindTheTool(service, 1u))
		<< "the brig's and the schooner's steps asked for their exports";
	EXPECT_EQ(Tool.GetRuns(), 1u) << "the two others wait for the tool's place";
	Tool.OpenExports();

	for (const SAssetId64 id : { Model, brig, schooner })
	{
		EXPECT_EQ(service.EnsureNow(id, EBuildPriority::Visible, EBuildCheck::None, 30.0), EEnsureResult::Ready)
			<< Failure(service, id).CStr();
	}
	EXPECT_EQ(GMostInTool.load(), 1u);
	const std::vector<SToolRequest> requests = Tool.GetRequests();
	ASSERT_EQ(requests.size(), 3u);
	EXPECT_TRUE(requests[0].Source.View().EndsWith("Модель.toolmodel"));
	EXPECT_TRUE(requests[1].Source.View().EndsWith("Шхуна.toolmodel")) << "the Escalated one before the Background one";
	EXPECT_TRUE(requests[2].Source.View().EndsWith("Бриг.toolmodel"));
}

// With a process limit of 2 (a code-list tool, Blender, configured with [Tools] BlenderProcesses=2), two tool steps run at once
// and the queued ones follow in priority order: the first place that frees goes to the Escalated one, queued after a
// Background one. The two exports are held at the fake's latch until both are in the tool and the two others queued, and one
// is let through to free the place (log decision 22: no delay decides who ends first). Seen failing with the limit taken as 1
// (never two exports at once).
TEST_F(BuildServiceToolTest, ToolStepsOfALimitOfTwoRunTwoAtATimeInPriorityOrder)
{
#if FRT_WITH_DEV_TOOLS
	AddModel("Бриг", "5e7a9c1d3f5b47e1d3f5b7c9e1a3c5d7");
	AddModel("Шхуна", "6f8b0d2e4a6c48f2e4a6c8d0f2b4d6e8");
	AddModel("Тендер", "7a9c1e3f5b7d49a3f5b7d9e1a3c5e7f9");
	Seam.reset();
	Seam.emplace(ToolImporterName, ToolTranslateBuilderName, MakeSeamVersion(), "Blender");
	SToolSettings settings;
	settings.BlenderProcesses = 2u;
	CExternalTools::Get().Configure(settings);
	CExternalTools::Get().SetToolForTest(&Blender);
	GRequestBlender.store(true);
	ASSERT_EQ(CExternalTools::Get().GetStatus("Blender").ProcessLimit, 2u);
	StartRegistry();
	const SAssetId64 brig = IdOf("/Project/Моделі/Бриг.toolmodel");
	const SAssetId64 schooner = IdOf("/Project/Моделі/Шхуна.toolmodel");
	const SAssetId64 tender = IdOf("/Project/Моделі/Тендер.toolmodel");
	Blender.HoldExports();
	CBuildService& service = MakeService();
	ASSERT_EQ(service.Ensure(Model, EBuildPriority::Background), EEnsureResult::Building);
	ASSERT_EQ(service.Ensure(brig, EBuildPriority::Background), EEnsureResult::Building);
	ASSERT_TRUE(service.PumpUntil([this] { return Blender.GetHeld() == 2u; }, 10.0)) << "two exports at once";
	ASSERT_EQ(service.Ensure(schooner, EBuildPriority::Background), EEnsureResult::Building);
	ASSERT_EQ(service.Ensure(tender, EBuildPriority::Escalated), EEnsureResult::Building);
	ASSERT_TRUE(PumpUntilQueuedBehindTheTool(service, 2u))
		<< "the schooner's and the tender's steps asked for their exports";
	ASSERT_EQ(Blender.GetRuns(), 2u) << "the two others wait for a place";
	Blender.ReleaseExports(1u);   // one place frees
	ASSERT_TRUE(service.PumpUntil([this] { return Blender.GetRuns() == 3u && Blender.GetHeld() == 2u; }, 10.0))
		<< "the freed place was taken";
	Blender.OpenExports();
	for (const SAssetId64 id : { Model, brig, schooner, tender })
	{
		EXPECT_EQ(service.EnsureNow(id, EBuildPriority::Visible, EBuildCheck::None, 30.0), EEnsureResult::Ready)
			<< Failure(service, id).CStr();
	}
	EXPECT_EQ(GMostInTool.load(), 2u);
	const std::vector<SToolRequest> requests = Blender.GetRequests();
	ASSERT_EQ(requests.size(), 4u);
	EXPECT_TRUE(requests[2].Source.View().EndsWith("Тендер.toolmodel")) << "the Escalated one first of the queued two";
	EXPECT_TRUE(requests[3].Source.View().EndsWith("Шхуна.toolmodel"));
#endif
}

// A builder that is not thread-safe (bThreadSafe false) runs one step at a time through the serial class, whatever the
// workers free: three records' steps, ensured together on eight workers, never overlap. Seen failing with the flag ignored
// (Most 3).
TEST_F(BuildServiceToolTest, ANonThreadSafeBuildersStepsRunOneAtATime)
{
	static constexpr FStringLiteral Names[] = { "Перший", "Другий", "Третій" };
	for (const FStringLiteral name : Names)
	{
		WriteContent(FString::Format("Послідовні/{}.tser", name).View(), FString::Format("serial {}", name).View());
	}
	StartRegistry();
	std::vector<SAssetId64> ids;
	for (const FStringLiteral name : Names)
	{
		ids.push_back(IdOf(FString::Format("/Project/Послідовні/{}.tser", name).View()));
	}
	CBuildService& service = MakeService();
	for (const SAssetId64 id : ids)
	{
		ASSERT_EQ(service.Ensure(id, EBuildPriority::Visible), EEnsureResult::Building);
	}
	for (const SAssetId64 id : ids)
	{
		EXPECT_EQ(service.EnsureNow(id, EBuildPriority::Visible, EBuildCheck::None, 30.0), EEnsureResult::Ready)
			<< Failure(service, id).CStr();
	}
	EXPECT_EQ(GSerialMost.load(), 1u);
}


// ---------------- Cancellation (decision 18) ----------------

// Quiesce with one tool step in the tool and another queued behind it (limit 1): the queued one is cancelled and never sent,
// and the running one - let go of by the cancel of the request that needed it, a soft cancel - goes on to its end and commits
// (its BuildState entry, its label record, the hook told Ready), Quiesce's window waiting for its request. The running export
// waits at the fake's latch until the brig's step is queued behind it, and is let through right before Quiesce, whose cancels
// come before any Tick could admit the brig (log decision 22). Seen failing with the cancelled run's success discarded (no
// entry, no label record, the hook told nothing).
TEST_F(BuildServiceToolTest, AQueuedToolStepCancelledIsNeverSentAndASoftCancelledRunningOneFinishesAndCommits)
{
	AddModel("Бриг", "5e7a9c1d3f5b47e1d3f5b7c9e1a3c5d7");
	StartRegistry();
	const SAssetId64 brig = IdOf("/Project/Моделі/Бриг.toolmodel");
	Tool.HoldExports();
	CBuildService& service = MakeService();
	std::vector<std::pair<SAssetId64, EEnsureResult>> told;
	service.SetTranslateReadyHook([&told] (SAssetId64 Record, EEnsureResult Result)
	{
		told.emplace_back(Record, Result);
	});
	ASSERT_EQ(service.Ensure(Model, EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_TRUE(service.PumpUntil([this] { return Tool.GetHeld() == 1u; }, 10.0))
		<< "the model's export is in the tool";
	ASSERT_EQ(service.Ensure(brig, EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_TRUE(PumpUntilQueuedBehindTheTool(service, 1u))
		<< "the brig's step asked for its Translate step, which waits for the class";
	ASSERT_EQ(Tool.GetRuns(), 1u) << "the premise: the brig's export waits";

	Tool.OpenExports();   // the model's export ends on its worker; no Tick admits the brig's before Quiesce's cancels
	service.Quiesce();
	ASSERT_EQ(Tool.GetRequests().size(), 1u) << "the queued export was sent";
	EXPECT_TRUE(EntryOf(ToolTranslateBuilderName).has_value())
		<< "the soft-cancelled export's success was not committed";
	EXPECT_FALSE(EntryOf(ToolTranslateBuilderName, "5e7a9c1d3f5b47e1d3f5b7c9e1a3c5d7").has_value());
	SToolLabelRecord record;
	EXPECT_TRUE(ReadToolLabels(Ddc, ExpectedLabelKey(ModelPath), record));
	ASSERT_EQ(told.size(), 1u);
	EXPECT_EQ(told[0].first, Model);
	EXPECT_EQ(told[0].second, EEnsureResult::Ready);
}

// Quiesce while every worker is busy with something else: the host's request for the model's labels (EnsureTranslate) and an
// image's step were handed to the pool, and no worker has started them. Both are cancelled like queued ones: the tool is never
// asked, and the exit does not wait for a worker. Seen failing with a step in the pool taken for a running one: Quiesce waited
// until the workers were let go, and the export ran.
TEST_F(BuildServiceToolTest, AToolStepThatWaitsInThePoolForAWorkerIsNeverSentOnceQuiesceComes)
{
	WriteContent("Текстури/Колір.timg", "colour");
	WriteMeta("Текстури/Колір.timg", "3c5e7a9b1d3f45c9b1d3f5a7c9e1a3b5");
	StartRegistry();
	CBuildService& service = MakeService();
	std::vector<std::pair<SAssetId64, EEnsureResult>> told;
	service.SetTranslateReadyHook([&told] (SAssetId64 Record, EEnsureResult Result)
	{
		told.emplace_back(Record, Result);
	});
	test::CBusyWorkers busy(*Pool);
	ASSERT_TRUE(busy.WaitUntilBusy());
	ASSERT_EQ(service.EnsureTranslate(Model, EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_EQ(service.Ensure(IdOf("/Project/Текстури/Колір.timg"), EBuildPriority::Visible), EEnsureResult::Building);
	service.Tick(EPumpScope::Frame);
	ASSERT_EQ(Pool->GetStats().Queued, 2u) << "the premise: both steps were handed to the pool, and wait there";

	EXPECT_TRUE(busy.IsStillBusyAfter([&] { service.Quiesce(); })) << "Quiesce waited for a worker to take the steps";
	busy.LetGo();
	EXPECT_EQ(Tool.GetRuns(), 0u) << "an export was sent after the exit began";
	EXPECT_EQ(GToolTranslates.load(), 0u);
	EXPECT_EQ(GImageBuilds.load(), 0u);
	EXPECT_TRUE(service.IsIdle());
	EXPECT_TRUE(ReadEntries().empty());
	EXPECT_TRUE(CBuildJournal::ReadCrashedSteps(GetBuildJournalPath(ProjectDir())).empty());
	EXPECT_TRUE(told.empty()) << "told of a step that never ran";
}

// Quiesce with an export that does not answer (held at the fake's latch): after its window (shortened to 1 s through the
// service's seam) it aborts the request - the fake's process ended by its Abort - and returns within the window and 5 s; the
// aborted run commits nothing (no BuildState entry, the hook told nothing) but its journal E line (no crashed step at the
// next start). Seen failing with no abort after the window (Quiesce waited for the held request until the latch's 60 s
// bound let it through).
TEST_F(BuildServiceToolTest, QuiesceAbortsAToolRequestStillInFlightAfterItsWindowAndTheRunCommitsNothing)
{
	StartRegistry();
	Tool.HoldExports();
	CBuildService& service = MakeService();
#if FRT_WITH_DEV_TOOLS
	service.SetQuiesceWindowForTest(1.0);
#endif
	std::vector<std::pair<SAssetId64, EEnsureResult>> told;
	service.SetTranslateReadyHook([&told] (SAssetId64 Record, EEnsureResult Result)
	{
		told.emplace_back(Record, Result);
	});
	ASSERT_EQ(service.EnsureTranslate(Model, EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_TRUE(service.PumpUntil([this] { return Tool.GetHeld() == 1u; }, 10.0)) << "the export is in the tool";
	ASSERT_TRUE(Tool.IsProcessRunning());

	const auto start = std::chrono::steady_clock::now();
	service.Quiesce();
	const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
	EXPECT_LT(seconds, 6.0) << "Quiesce waited for the export";
	EXPECT_EQ(Tool.GetHeld(), 0u) << "the abort ended the held request";
	EXPECT_FALSE(Tool.IsProcessRunning()) << "the request was not aborted (AbortRunning)";
	EXPECT_EQ(GToolTranslates.load(), 1u);
	EXPECT_FALSE(EntryOf(ToolTranslateBuilderName).has_value()) << "the aborted run committed";
	EXPECT_TRUE(told.empty());
	EXPECT_TRUE(CBuildJournal::ReadCrashedSteps(GetBuildJournalPath(ProjectDir())).empty()) << "its B line has no E";
}

// Quiesce while a determinism check's first build is held in the tool before its warm-up export (a fresh process: the request
// asks for the warm-up, bWarmUpIfFresh): its hard cancel ends that request, and nothing more is sent - not the check's second
// build (an abort ends only the Runs blocked when it comes, so a request sent after it would run to its end and hold the exit)
// - and Quiesce returns within its window and 5 s, with no BUILD002, no verdict and every B line ended. Seen failing with
// Quiesce's AbortRunning removed (Quiesce waited for the held request until the latch's 60 s bound let it through).
TEST_F(BuildServiceToolTest, QuiesceDuringADeterminismChecksWarmUpSendsNothingAfterItsAbort)
{
	StartRegistry();
	{
		CBuildService& service = MakeService();
		ASSERT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
			<< Failure(service, Model).CStr();
	}
	EndServices();
	Tool.Shutdown();   // the check's first build takes a fresh process: its request warms up first
	const uint32 runs = Tool.GetRuns();
	const uint32 exports = Tool.GetExports();
	Tool.HoldExports();   // the request waits before its warm-up export until the abort ends it
	CBuildService& service = MakeService();
#if FRT_WITH_DEV_TOOLS
	service.SetQuiesceWindowForTest(1.0);
#endif
	ASSERT_EQ(service.Ensure(Model, EBuildPriority::Visible, EBuildCheck::Determinism), EEnsureResult::Building);
	ASSERT_TRUE(service.PumpUntil([this] { return Tool.GetHeld() == 1u; }, 10.0))
		<< "the check's first build is in the tool";
	ASSERT_EQ(Tool.GetRuns(), runs + 1u) << "the premise: the check's first build is in flight";
	ASSERT_TRUE(Tool.GetRequests().back().bWarmUpIfFresh) << "the premise: it asks for the warm-up";
	ASSERT_FALSE(Tool.GetRequests().back().bFreshProcess);
	ASSERT_EQ(Tool.GetExports(), exports) << "the premise: its warm-up export has not run";

	const auto start = std::chrono::steady_clock::now();
	service.Quiesce();
	const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
	EXPECT_LT(seconds, 6.0) << "Quiesce waited for an export sent after its abort";
	EXPECT_EQ(Tool.GetRuns(), runs + 1u) << "a request was sent after the warm-up's abort";
	EXPECT_EQ(Tool.GetExports(), exports) << "the aborted request exported";
	EXPECT_FALSE(Tool.IsProcessRunning());
	EXPECT_EQ(service.GetCounters().DeterminismMismatches, 0u);
	EXPECT_TRUE(Ddc.ReadToolVerdicts().empty());
	EXPECT_TRUE(CBuildJournal::ReadCrashedSteps(GetBuildJournalPath(ProjectDir())).empty()) << "a B line has no E";
}


namespace
{
std::atomic<bool> GAtRunTool { false };      // a Translate step's worker waits right before RunTool (WaitBeforeRunTool)
std::atomic<bool> GLetRunToolGo { false };   // ... until the case lets it go

// Runs on the worker right before the Translate's RunTool call: waits there (at most 30 s) until the case lets it go - a tool
// step a worker has picked up and that is about to ask its tool.
void WaitBeforeRunTool ()
{
	GAtRunTool.store(true, std::memory_order_release);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
	while (!GLetRunToolGo.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
}
}


// R's note to T2 and S (log decision 32): a module barrier holds the tool requests from its Gate until it ends, so a tool step
// that a worker picks up between the barrier's AbortRunning and the pool's drain sends nothing - the barrier as
// CGameModule::LoadFrom runs it before a first load (an empty image: the scheduler cancels no request), with the Translate's
// worker let go right after the abort and the drain begun only once its RunTool decided (it answered, or its request reached
// the tool) - and the drain does not wait for an export (the fake holds any request at its latch). After the barrier the
// step runs again in the new epoch, and the tool serves it. Seen failing without the hold (the request was sent after the
// abort: the fake ran 1, and the drain waited for it until the latch's 60 s bound).
TEST_F(BuildServiceToolTest, AModuleBarrierHoldsToolRequestsSoAStepAWorkerStartsDuringItsDrainSendsNothing)
{
	StartRegistry();
	GAtRunTool.store(false);
	GLetRunToolGo.store(false);
	Tool.HoldExports();
	CBuildService& service = MakeService();
	GBeforeRunTool.store(&WaitBeforeRunTool);
	ASSERT_EQ(service.Ensure(Model, EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_TRUE(service.PumpUntil([] { return GAtRunTool.load(); }, 10.0))
		<< "the Translate step is on a worker, about to ask the tool";
	platform::SModuleReleaseSteps steps;
	steps.DrainPool = [this]
	{
		CExternalTools::Get().AbortRunning();   // the barrier's hard cancel (CGameModule's drain), then the worker goes on
		GLetRunToolGo.store(true, std::memory_order_release);
		// The worker's RunTool decides before the drain begins: it refused (it returned), or its request reached the tool.
		(void)test::WaitUntil(
			[this] { return GRunToolCalls.load() >= 1u || Tool.GetHeld() >= 1u; }, std::chrono::seconds(10));
		Pool->CancelAllAndDrain();
	};
	const auto start = std::chrono::steady_clock::now();
	platform::RunModuleRelease(platform::SModuleImage {}, steps);
	const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
	platform::NotifyModuleLoaded(platform::SModuleLoadInfo {});
	EXPECT_LT(seconds, 10.0) << "the drain waited for an export sent after the barrier's abort";
	EXPECT_EQ(Tool.GetRuns(), 0u) << "a request reached the tool during the barrier";

	Tool.OpenExports();
	EXPECT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
		<< Failure(service, Model).CStr();
	EXPECT_EQ(Tool.GetRuns(), 1u) << "the step ran again after the barrier, and the tool served it";
}

#if FRT_WITH_DEV_TOOLS
namespace
{
// A tool request that reaches the bridge late (log decision 32 with decision 18; XW's review): the bridge's OnRunEntered hook
// holds the next Run once armed - before the Run takes its abort epoch, so no abort ends this wait: a worker stalled between
// RunTool's look at the gate and the bridge - until bRelease (at most 30 s).
struct SLateRequest
{
	std::atomic<bool> bArmed { false };
	std::atomic<bool> bEntered { false };
	std::atomic<bool> bRelease { false };
};


// Lets the late request go when it leaves scope (a case that stopped early must not leave a worker held).
struct SLetTheLateRequestGo
{
	std::shared_ptr<SLateRequest> Late;
	~SLetTheLateRequestGo () { Late->bRelease.store(true); }
};


/**
 * The code list's Blender through its real bridge, the fake Blender behind it (Fake), with the scratch directory Ddc: its
 * identity known through one hello (so a Translate step asks for nothing but its export), every export held at the fake
 * (hold-exports=all: an export that began is in flight until the case lets it go), and the bridge's OnRunEntered hook holding
 * the first Run after it (SLateRequest).
 */
std::shared_ptr<SLateRequest> HoldTheNextBlenderRunAtTheBridge (
	test::CFakeBlender& Fake,
	const std::filesystem::path& Ddc)
{
	CExternalTools::Get().SetToolForTest(nullptr);
	SToolSettings settings;
	settings.DdcRoot = Ddc;
	CExternalTools::Get().Configure(settings);
	CExternalTools::Get().SetLocatorRootsForTest(Fake.MakeRoots());
	const auto late = std::make_shared<SLateRequest>();
	SToolBridgeTestHooks hooks;
	hooks.ExitWaitMs = 3000u;
	hooks.OnRunEntered = [late] ()
	{
		if (!late->bArmed.exchange(false))
		{
			return;
		}
		late->bEntered.store(true);
		(void)test::WaitUntil([&late] { return late->bRelease.load(); }, std::chrono::seconds(30));
	};
	SetToolBridgeTestHooks(std::move(hooks));
	EXPECT_TRUE(CExternalTools::Get().EnsureIdentity("Blender").has_value()) << "the fake Blender's hello";
	Fake.Set("hold-exports", "all");
	late->bArmed.store(true);
	return late;
}
}
#endif

// Log decision 32 with decision 18 (XW's review): a module barrier's hard cancel goes on aborting until no tool request is
// counted in flight, however late a counted request reaches the bridge - a worker that passed RunTool's look at the hold and
// stalled before the bridge took its abort epoch (held there past the cancel's 0.2 s warning, through the service's seam) is
// aborted once it gets there, so the barrier's drain never meets an export; after the barrier the step runs again and the tool
// serves it. Seen failing with the hard cancel ending at its warning (the request began its export after the barrier's last
// abort, and the drain found it running: the case had to let the held export go).
TEST_F(BuildServiceToolTest, AModuleBarrierAbortsAToolRequestThatReachesTheBridgeAfterItsWarning)
{
#if FRT_WITH_DEV_TOOLS
	Seam.reset();
	Seam.emplace(ToolImporterName, ToolTranslateBuilderName, MakeSeamVersion(), "Blender");
	GRequestBlender.store(true);
	test::CFakeBlender fake(Tree->Tree.Root / "fake-blender");
	const std::shared_ptr<SLateRequest> late = HoldTheNextBlenderRunAtTheBridge(fake, Tree->Tree.Root / "tool-ddc");
	const SLetTheLateRequestGo letGo { late };
	StartRegistry();
	CBuildService& service = MakeService();
	service.SetToolAbortWarningForTest(0.2);
	ASSERT_EQ(service.Ensure(Model, EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_TRUE(service.PumpUntil([&late] { return late->bEntered.load(); }, 10.0))
		<< "the step's request is held at the bridge";

	std::atomic<bool> bDrainBegan = false;
	// Lets the held Run go once the drain began (the hard cancel gave up) or 1 s passed (the hard cancel still aborts, past its
	// 0.2 s warning).
	std::jthread releaser([&late, &bDrainBegan] ()
	{
		(void)test::WaitUntil([&bDrainBegan] { return bDrainBegan.load(); }, std::chrono::seconds(1));
		late->bRelease.store(true);
	});
	bool bInFlightAtTheDrain = false;
	platform::SModuleReleaseSteps steps;
	steps.DrainPool = [this, &fake, &bDrainBegan, &bInFlightAtTheDrain]
	{
		CExternalTools::Get().AbortRunning();   // CGameModule's, before its drain
		bDrainBegan.store(true);
		// The step's RunTool has returned, or its request is still in flight (its export held at the fake): let it go then, so
		// the drain does not wait for it.
		bInFlightAtTheDrain = !test::WaitUntil([] { return GInTool.load() == 0u; }, std::chrono::seconds(3));
		fake.ReleaseAll();
		Pool->CancelAllAndDrain();
	};
	platform::RunModuleRelease(platform::SModuleImage {}, steps);
	platform::NotifyModuleLoaded(platform::SModuleLoadInfo {});
	releaser.join();
	EXPECT_FALSE(bInFlightAtTheDrain)
		<< "a request reached the tool after the barrier's last abort, and its export ran into the drain";

	fake.ReleaseAll();
	EXPECT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
		<< Failure(service, Model).CStr();
	EXPECT_GE(fake.GetExports(), 1u) << "the step ran again after the barrier, and the tool served it";
#endif
}

// Decision 18 (XW's review): Quiesce's hard cancel goes on aborting until no tool request is counted in flight, as the
// barrier's does - a request that reaches the bridge after the cancel's 0.2 s warning is aborted there, so the exit never
// waits for its export - and the aborted run commits nothing. Seen failing with the hard cancel ending at its warning (the
// request began its export, and Quiesce's wait for the live steps found it running: the case had to let the held export go).
TEST_F(BuildServiceToolTest, QuiesceAbortsAToolRequestThatReachesTheBridgeAfterItsWarning)
{
#if FRT_WITH_DEV_TOOLS
	Seam.reset();
	Seam.emplace(ToolImporterName, ToolTranslateBuilderName, MakeSeamVersion(), "Blender");
	GRequestBlender.store(true);
	test::CFakeBlender fake(Tree->Tree.Root / "fake-blender");
	const std::shared_ptr<SLateRequest> late = HoldTheNextBlenderRunAtTheBridge(fake, Tree->Tree.Root / "tool-ddc");
	const SLetTheLateRequestGo letGo { late };
	StartRegistry();
	CBuildService& service = MakeService();
	service.SetQuiesceWindowForTest(0.1);
	service.SetToolAbortWarningForTest(0.2);
	ASSERT_EQ(service.Ensure(Model, EBuildPriority::Visible), EEnsureResult::Building);
	ASSERT_TRUE(service.PumpUntil([&late] { return late->bEntered.load(); }, 10.0))
		<< "the step's request is held at the bridge";

	// Lets the held Run go 1 s on - the window (0.1 s) and the cancel's warning (0.2 s) long past - then looks whether its
	// request is still in flight 3 s later (its export held at the fake: Quiesce would wait for it), and lets that go.
	std::atomic<bool> bInFlightAfterTheCancel = false;
	std::jthread releaser([&late, &fake, &bInFlightAfterTheCancel] ()
	{
		std::this_thread::sleep_for(std::chrono::seconds(1));
		late->bRelease.store(true);
		bInFlightAfterTheCancel.store(!test::WaitUntil([] { return GInTool.load() == 0u; }, std::chrono::seconds(3)));
		fake.ReleaseAll();
	});
	service.Quiesce();
	releaser.join();
	EXPECT_FALSE(bInFlightAfterTheCancel.load())
		<< "a request reached the tool after Quiesce's last abort, and the exit waited for its export";
	EXPECT_FALSE(EntryOf(ToolTranslateBuilderName).has_value()) << "the aborted run committed";
	EXPECT_TRUE(CBuildJournal::ReadCrashedSteps(GetBuildJournalPath(ProjectDir())).empty()) << "its B line has no E";
#endif
}

// T-Result request C5 (log decision 32): a tool that stays available but cannot say its identity - the code list's Blender,
// located (the fake Blender's executable) but configured with no DDC root, so its bridge starts no process ("no scratch
// directory") and its identity stays unknown - fails the step with IMP010 and a text that says so, not an empty one
// (DescribeToolUnavailable is empty for an available tool). Seen failing without the fallback (the failure's IMP010 text
// was empty).
TEST_F(BuildServiceToolTest, AnAvailableToolThatCannotSayItsIdentityFailsWithAnImp010ThatSaysSo)
{
#if FRT_WITH_DEV_TOOLS
	Seam.reset();
	Seam.emplace(ToolImporterName, ToolTranslateBuilderName, MakeSeamVersion(), "Blender");
	GRequestBlender.store(true);
	CExternalTools::Get().SetToolForTest(nullptr);   // the code list's Blender, through its bridge
	const test::CFakeBlender fake(Tree->Tree.Root / "fake-blender");
	CExternalTools::Get().Configure(SToolSettings {});   // no DdcRoot
	CExternalTools::Get().SetLocatorRootsForTest(fake.MakeRoots());
	const SToolStatus status = CExternalTools::Get().GetStatus("Blender");
	ASSERT_TRUE(status.bAvailable) << status.Reason.CStr();
	ASSERT_FALSE(status.Identity.has_value())
		<< "the premise: no identity known (no identity cache without a DDC root)";
	StartRegistry();
	CBuildService& service = MakeService();
	ASSERT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Failed);
	const FString why = Failure(service, Model);
	EXPECT_TRUE(
		why.Contains("IMP010: Blender could not report its identity (its process did not start; the log says why)"))
		<< why.CStr();
	EXPECT_EQ(fake.GetStarts(), 0u) << "no process starts without a scratch directory";
	EXPECT_TRUE(CExternalTools::Get().GetStatus("Blender").bAvailable);
#endif
}


// ---------------- Crashed (decision 18) ----------------

// A request that ended two processes fails the step with both processes' lines; the service refuses it from then on without
// starting a process (its refusal names the tool's lines again), lists it as Crashed, until a Retry - and a key change (a
// source edit) builds it too; BuildState does not keep the crash: the next service tries once more. Seen failing with the
// crash not entered in the Crashed map (the second Ensure asked the tool again), and with the Translate step's refusal not
// counted (CrashedRefusals 0: only a requested step's commit counted one).
TEST_F(BuildServiceToolTest, ACrashedToolStepIsRefusedForTheSessionUntilARetryOrAKeyChange)
{
	StartRegistry();
	Tool.SetOutcome(test::EFakeToolOutcome::Crashed, 1u);
	CBuildService& service = MakeService();
	ASSERT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Failed);
	const FString why = Failure(service, Model);
	EXPECT_TRUE(why.Contains("crashed while it exported")) << why.CStr();
	EXPECT_TRUE(why.Contains("the process crashed during the request, and so did the retry's")) << why.CStr();
	const uint32 starts = Tool.GetStarts();
	const uint32 runs = Tool.GetRuns();

	TouchAnotherFile();
	EXPECT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Failed);
	EXPECT_EQ(Tool.GetStarts(), starts) << "a process started for a refused step";
	EXPECT_EQ(Tool.GetRuns(), runs);
	const FString refused = Failure(service, Model);
	EXPECT_TRUE(refused.Contains("crashed its process when it last ran")) << refused.CStr();
	EXPECT_TRUE(refused.Contains("and so did the retry's")) << refused.CStr();
	EXPECT_EQ(service.GetCounters().CrashedRefusals, 1u) << "the refusal was not counted";
	const std::vector<SBuildStepProblem> problems = service.GetProblems();
	EXPECT_TRUE(std::any_of(problems.begin(), problems.end(), [] (const SBuildStepProblem& Problem)
	{
		return Problem.Status == EBuildStatus::Crashed && Problem.Step.Builder == FStringView(ToolTranslateBuilderName);
	}));

	service.Retry(Model);
	EXPECT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
		<< Failure(service, Model).CStr();
	EXPECT_EQ(Tool.GetRuns(), runs + 1u);

	// A crash again after a source edit - the record's step keeps its last good output (decision 54: Ready, the crash its
	// failure) - then another edit: the key change builds without a Retry.
	Tool.SetOutcome(test::EFakeToolOutcome::Crashed, 1u);
	WriteContent(ModelRelative, "model, version 2\n");
	Rescan({ ModelPath });
	EXPECT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready);
	EXPECT_TRUE(Failure(service, Model).Contains("crashed while it exported")) << Failure(service, Model).CStr();
	const uint32 crashedRuns = Tool.GetRuns();
	WriteContent(ModelRelative, "model, version 3\n");
	Rescan({ ModelPath });
	EXPECT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
		<< Failure(service, Model).CStr();
	EXPECT_EQ(Tool.GetRuns(), crashedRuns + 1u) << "the new key built";
	EXPECT_FALSE(Failure(service, Model).Contains("crashed")) << Failure(service, Model).CStr();

	// The session's only: a crash, then the next service tries once more.
	Tool.SetOutcome(test::EFakeToolOutcome::Crashed, 1u);
	WriteContent(ModelRelative, "model, version 4\n");
	Rescan({ ModelPath });
	(void)service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0);
	ASSERT_TRUE(Failure(service, Model).Contains("crashed while it exported")) << Failure(service, Model).CStr();
	EndServices();
	const uint32 before = Tool.GetRuns();
	CBuildService& next = MakeService();
	EXPECT_EQ(next.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
		<< Failure(next, Model).CStr();
	EXPECT_EQ(Tool.GetRuns(), before + 1u) << "the next service tried once more";
	EXPECT_FALSE(Failure(next, Model).Contains("crashed")) << Failure(next, Model).CStr();
}

// A tool that cannot start (both starts failed: IMP010) fails the step, and BuildState does not keep that failure under the
// step's key: it is the tool's, not the file's (decision 18), so once the tool starts again - the next service, after the tool
// was mended and located again - the step exports. Seen failing with the failure recorded (the next service answered the
// recorded IMP010 from BuildState without asking the tool).
TEST_F(BuildServiceToolTest, AToolThatCannotStartFailsTheStepWithImp010AndTheNextStartTriesAgain)
{
	StartRegistry();
	Tool.SetOutcome(test::EFakeToolOutcome::StartFailure, 1u);
	{
		CBuildService& service = MakeService();
		ASSERT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Failed);
		EXPECT_TRUE(Failure(service, Model).Contains("IMP010")) << Failure(service, Model).CStr();
	}
	EndServices();
	const std::optional<SBuildStateEntry> recorded = EntryOf(ToolTranslateBuilderName);
	EXPECT_FALSE(recorded.has_value() && recorded->Status == EBuildStatus::Failed)
		<< "BuildState kept the tool's start failure";

	Tool.SetFound();
	Relocate();
	const uint32 runs = Tool.GetRuns();
	CBuildService& next = MakeService();
	EXPECT_EQ(next.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
		<< Failure(next, Model).CStr();
	EXPECT_EQ(Tool.GetRuns(), runs + 1u) << "the next start did not ask the tool";
}


// ---------------- Determinism (decision 24) ----------------

// The deterministic fake passes the check with no BUILD002 and no verdict; the check's first build asks for the tool's warm-up
// (bWarmUpIfFresh) and follows the Translate step's export in the same process, which has served one already, so it exports
// once; its second runs in a fresh one (the fake's starts). Seen failing with no fresh process asked for (one start, no request
// with bFreshProcess).
TEST_F(BuildServiceToolTest, TheDeterministicFakePassesItsSecondBuildInAFreshProcess)
{
	StartRegistry();
	CBuildService& service = MakeService();
	ASSERT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::Determinism, 30.0), EEnsureResult::Ready)
		<< Failure(service, Model).CStr();
	EXPECT_EQ(service.GetCounters().DeterminismMismatches, 0u);
	EXPECT_TRUE(Ddc.ReadToolVerdicts().empty());
	const std::vector<SToolRequest> requests = Tool.GetRequests();
	ASSERT_EQ(requests.size(), 3u) << "the Translate step and the check's two builds";
	EXPECT_FALSE(requests[0].bWarmUpIfFresh);
	EXPECT_TRUE(requests[1].bWarmUpIfFresh);
	EXPECT_FALSE(requests[1].bFreshProcess);
	EXPECT_FALSE(requests[2].bWarmUpIfFresh);
	EXPECT_TRUE(requests[2].bFreshProcess);
	EXPECT_EQ(Tool.GetExports(), 3u) << "no warm-up: the first build's process had served the Translate step's export";
	EXPECT_EQ(Tool.GetStarts(), 2u) << "the first process, and the fresh one of the second build";
}

// The nondeterministic fake gives BUILD002 and one verdict line - "<Name> <Version>" - however often its check finds it; from
// then on a tool step of that identity writes local-only records. Seen failing with no verdict appended (ToolVerdicts.txt
// absent, the records shareable).
TEST_F(BuildServiceToolTest, TheNondeterministicFakeGivesBuild002OneVerdictAndLocalOnlyRecords)
{
	StartRegistry();
	Tool.SetNondeterministic(true);
	for (uint32 round = 0u; round < 2u; ++round)
	{
		SCOPED_TRACE(round);
		EndServices();
		CBuildService& service = MakeService();
		ASSERT_EQ(
			service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::Determinism, 30.0), EEnsureResult::Failed);
		EXPECT_EQ(service.GetCounters().DeterminismMismatches, 1u);
		EXPECT_TRUE(Failure(service, Model).Contains("BUILD002")) << Failure(service, Model).CStr();
		EXPECT_EQ(
			Ddc.ReadToolVerdicts(),
			std::vector<FString> { FString::Format("FakeTool {}", Tool.GetIdentity().Version) });
	}
	std::optional<std::vector<uint8>> file = platform::ReadFileBytes(Ddc.GetRoot() / "ToolVerdicts.txt");
	ASSERT_TRUE(file.has_value());
	EXPECT_EQ(std::count(file->begin(), file->end(), static_cast<uint8>('\n')), 1) << "one line";

	WriteContent(ModelRelative, "model, version 2\n");
	Rescan({ ModelPath });
	CBuildService& service = MakeService();
	ASSERT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready);
	const std::optional<SBuildStateEntry> entry = EntryOf(ToolTranslateBuilderName);
	ASSERT_TRUE(entry.has_value());
	const std::optional<SDdcRecord> record = Ddc.GetRecord("Intermediate", entry->Key, EDdcRead::MetadataOnly);
	ASSERT_TRUE(record.has_value());
	EXPECT_FALSE(record->bDeterministic) << "a verdict-listed identity's record";
}

// The leaky fake (each export's bytes carry how many its process served before it) gives BUILD002 when another export preceded
// the check's first build in its process - after the record's own export - and, through the tool's warm-up export inside the
// first build's request (bWarmUpIfFresh: one request, two exports), on a fresh process too. Seen failing with no warm-up asked
// for (RunTool not setting bWarmUpIfFresh: the fresh case passed, its first build its process's first export).
TEST_F(BuildServiceToolTest, TheLeakyFakeGivesBuild002AfterAnotherExportAndTheWarmUpMakesItSoOnAFreshProcess)
{
	StartRegistry();
	Tool.SetLeaky(true);
	{
		CBuildService& service = MakeService();
		ASSERT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready);
	}
	{
		SCOPED_TRACE("after the record's own export");
		EndServices();
		CBuildService& service = MakeService();
		EXPECT_EQ(
			service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::Determinism, 30.0), EEnsureResult::Failed);
		EXPECT_EQ(service.GetCounters().DeterminismMismatches, 1u);
	}
	{
		SCOPED_TRACE("on a fresh process");
		EndServices();
		Tool.Shutdown();
		const size_t before = Tool.GetRequests().size();
		const uint32 exports = Tool.GetExports();
		CBuildService& service = MakeService();
		EXPECT_EQ(
			service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::Determinism, 30.0), EEnsureResult::Failed);
		EXPECT_EQ(service.GetCounters().DeterminismMismatches, 1u);
		EXPECT_EQ(Tool.GetRequests().size(), before + 2u) << "the two builds (the Translate step a state hit)";
		EXPECT_EQ(Tool.GetExports(), exports + 3u)
			<< "the first build's request exported twice: its warm-up, then its answer";
	}
}

// A source rewritten while the check runs (the fake's mutate on every export) gives neither BUILD002 nor a verdict: the check
// is "changed while checked", checked again once, then failed. Seen failing with no re-check of the source (the two builds over
// the rewritten source compared: BUILD002).
TEST_F(BuildServiceToolTest, ASourceRewrittenDuringTheCheckGivesNeitherBuild002NorAVerdict)
{
	StartRegistry();
	{
		CBuildService& service = MakeService();
		ASSERT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready);
	}
	EndServices();
	Tool.SetMutate(ContentPath(ModelRelative), 100u);
	CBuildService& service = MakeService();
	EXPECT_EQ(
		service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::Determinism, 30.0), EEnsureResult::Failed);
	EXPECT_TRUE(Failure(service, Model).Contains("changed while checked")) << Failure(service, Model).CStr();
	EXPECT_EQ(service.GetCounters().DeterminismMismatches, 0u);
	EXPECT_TRUE(Ddc.ReadToolVerdicts().empty());
}


namespace
{
// Atomic and read once, as GCrashTool below: a worker may still run the hook when a timed-out EnsureNow returns and the case
// clears it. The fake it names is the fixture's, alive until its services are ended.
std::atomic<test::CFakeExternalTool*> GSwitchTool { nullptr };

// After the check's first build (its warm-up and first export, one RunTool call after the record's own), the tool reports
// another identity (an update between the two builds).
void SwitchIdentityAfterTheFirstBuild (uint32 Call)
{
	test::CFakeExternalTool* const tool = GSwitchTool.load(std::memory_order_acquire);
	if (Call == 1u && tool != nullptr)
	{
		assets::SToolIdentity identity = tool->GetIdentity();
		identity.Version = "1.0.3 333333333333 fake_exporter 1.0.3";
		tool->SetIdentity(identity);
	}
}
}


// An identity change between the check's two builds voids it: no BUILD002 and no verdict, and checked again (with the identity
// of now) it passes. Seen failing with the identities compared nowhere, in RunTool's re-check or the check's (it passed on its
// first two builds, never checked again).
TEST_F(BuildServiceToolTest, AnIdentityChangeBetweenTheTwoBuildsVoidsTheCheck)
{
	StartRegistry();
	{
		CBuildService& service = MakeService();
		ASSERT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready);
	}
	EndServices();
	GSwitchTool.store(&Tool, std::memory_order_release);
	GRunToolCalls.store(0u);
	GAfterRunTool.store(&SwitchIdentityAfterTheFirstBuild);
	CBuildService& service = MakeService();
	EXPECT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::Determinism, 30.0), EEnsureResult::Ready)
		<< Failure(service, Model).CStr();
	GAfterRunTool.store(nullptr);
	GSwitchTool.store(nullptr, std::memory_order_release);
	EXPECT_EQ(service.GetCounters().DeterminismMismatches, 0u);
	EXPECT_TRUE(Ddc.ReadToolVerdicts().empty());
	EXPECT_GE(GRunToolCalls.load(), 4u) << "checked again: two builds, twice";
}


namespace
{
// Atomic and read once: a worker may still run the hook when a timed-out EnsureNow returns and the case clears it. The fake it
// names is the fixture's, alive until its services are ended.
std::atomic<test::CFakeExternalTool*> GCrashTool { nullptr };

// After the check's first build (one RunTool call after the record's own), the tool's next request crashes: the second build's,
// in its fresh process, and its retry's (the fake's Crashed outcome).
void CrashTheSecondBuild (uint32 Call)
{
	test::CFakeExternalTool* const tool = GCrashTool.load(std::memory_order_acquire);
	if (Call == 1u && tool != nullptr)
	{
		tool->SetOutcome(test::EFakeToolOutcome::Crashed, 1u);
	}
}
}


// A second build that fails - its fresh process crashed, and so did the retry's - fails the check with the tool's reason, as a
// first build's failure does: the check's failure carries RunTool's crash text beside "failed its second build", and there is
// no BUILD002 and no verdict. (Seen failing with RunCheck not passing the second build's diagnostics on, as before M's request
// (i): the failure named the second build and nothing of the crash.)
TEST_F(BuildServiceToolTest, ASecondBuildThatCrashesFailsTheCheckWithTheToolsReason)
{
	StartRegistry();
	{
		CBuildService& service = MakeService();
		ASSERT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready);
	}
	EndServices();
	GCrashTool.store(&Tool, std::memory_order_release);
	GRunToolCalls.store(0u);
	GAfterRunTool.store(&CrashTheSecondBuild);
	CBuildService& service = MakeService();
	EXPECT_EQ(
		service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::Determinism, 30.0), EEnsureResult::Failed);
	GAfterRunTool.store(nullptr);
	GCrashTool.store(nullptr, std::memory_order_release);
	const FString why = Failure(service, Model);
	EXPECT_TRUE(why.Contains("failed its second build")) << why.CStr();
	EXPECT_TRUE(why.Contains("crashed while it exported")) << why.CStr();
	EXPECT_EQ(service.GetCounters().DeterminismMismatches, 0u);
	EXPECT_TRUE(Ddc.ReadToolVerdicts().empty());
	EXPECT_EQ(GRunToolCalls.load(), 2u) << "the check's two builds, checked once";
	const std::vector<SToolRequest> requests = Tool.GetRequests();
	ASSERT_FALSE(requests.empty());
	EXPECT_TRUE(requests.back().bFreshProcess) << "the request that crashed was the second build's";
}

// -Ddc:Verify=100 over a tool step rebuilds its stored output and compares (§7.7 rule 5): the deterministic fake matches; the
// nondeterministic one is BUILD002 and its verdict. Seen failing with no verdict on a -Ddc:Verify difference.
TEST_F(BuildServiceToolTest, DdcVerifyRebuildsAToolStepAndADifferenceIsAVerdict)
{
	StartRegistry();
	{
		CBuildService& service = MakeService();
		ASSERT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready);
	}
	{
		EndServices();
		const uint32 runs = Tool.GetRuns();
		CBuildService& verify = MakeService(true, 100.0f);
		ASSERT_EQ(verify.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready);
		EXPECT_GE(verify.GetCounters().VerifyChecks, 1u);
		EXPECT_EQ(verify.GetCounters().VerifyMismatches, 0u);
		EXPECT_EQ(Tool.GetRuns(), runs + 1u) << "the tool step rebuilt";
	}
	EndServices();
	Tool.SetNondeterministic(true);
	CBuildService& verify = MakeService(true, 100.0f);
	(void)verify.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0);
	EXPECT_GE(verify.GetCounters().VerifyMismatches, 1u);
	EXPECT_EQ(
		Ddc.ReadToolVerdicts(), std::vector<FString> { FString::Format("FakeTool {}", Tool.GetIdentity().Version) });
}


namespace
{
std::filesystem::path GSavedDuringVerify;   // the file AppendOneByte saves

void AppendOneByte ()
{
	std::vector<uint8> bytes = platform::ReadFileBytesUncached(GSavedDuringVerify).value_or(std::vector<uint8> {});
	bytes.push_back(static_cast<uint8>('+'));
	(void)platform::WriteFileBytes(GSavedDuringVerify, bytes);
}
}


// -Ddc:Verify follows the determinism check's rules for a tool step (decision 24): a library the export reads, saved between
// the hit's judgement and the rebuild's export, makes the comparison "changed while verified" - no BUILD002 and no verdict,
// though the rebuild's bytes differ from the stored ones (the export follows the library's content). Seen failing with the
// rebuild's stamps not compared with the hit's (BUILD002 and the verdict line, which makes every later record of the
// identity local-only).
TEST_F(BuildServiceToolTest, DdcVerifyOfAToolStepWhoseInputWasSavedMeanwhileComparesNothing)
{
	WriteContent("Бібліотеки/Ліб.tlib", "library");
	StartRegistry();
	GLabelsWithInputSizes.store(true);
	test::SFakeToolExport canned;
	canned.Files.push_back(SToolFile { FString("export.gltf"), ToBytes("exported") });
	canned.Inputs = { ContentPath("Бібліотеки/Ліб.tlib") };
	Tool.SetExport(ContentPath(ModelRelative), canned);
	{
		CBuildService& service = MakeService();
		ASSERT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
			<< Failure(service, Model).CStr();
	}
	EndServices();
	const uint32 runs = Tool.GetRuns();
	GSavedDuringVerify = ContentPath("Бібліотеки/Ліб.tlib");
	GBeforeRunTool.store(&AppendOneByte);
	CBuildService& verify = MakeService(true, 100.0f);
	(void)verify.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0);
	EXPECT_EQ(Tool.GetRuns(), runs + 1u) << "the premise: -Ddc:Verify rebuilt the tool step";
	EXPECT_TRUE(GBeforeRunTool.load() == nullptr) << "the premise: the library was saved before the rebuild's export";
	EXPECT_EQ(verify.GetCounters().VerifyMismatches, 0u);
	EXPECT_TRUE(Ddc.ReadToolVerdicts().empty()) << "a verdict for a library saved meanwhile";
}


// ---------------- Log, warnings, the label index, refusals ----------------

// The tool's log for the request is an info diagnostic of the step and each of its warnings a warning diagnostic; a successful
// commit writes the label index's record - the Labels value and the step's Build:File stamps - under the key the tool
// importer's Analyze computes. Seen failing with the label index written by nobody (ReadToolLabels missed).
TEST_F(BuildServiceToolTest, TheLogAndWarningsAreTheStepsDiagnosticsAndACommitWritesTheLabelIndex)
{
	WriteContent("Бібліотеки/Ліб.tlib", "library");
	StartRegistry();
	test::SFakeToolExport canned;
	canned.Files.push_back(SToolFile { FString("export.gltf"), ToBytes("exported") });
	canned.Inputs = { ContentPath("Бібліотеки/Ліб.tlib") };
	canned.Warnings.push_back(FString("a scripted driver was left off: Body.location"));
	Tool.SetExport(ContentPath(ModelRelative), canned);
	CBuildService& service = MakeService();
	ASSERT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
		<< Failure(service, Model).CStr();
	const std::optional<SBuildStateEntry> entry = EntryOf(ToolTranslateBuilderName);
	ASSERT_TRUE(entry.has_value());
	const auto has = [&entry] (FStringView Text)
	{
		return std::any_of(
			entry->Diagnostics.begin(), entry->Diagnostics.end(),
			[Text] (const FString& Line) { return Line.Contains(Text); });
	};
	EXPECT_TRUE(has("warning: a scripted driver was left off: Body.location"));
	EXPECT_TRUE(has("info: FakeTool log for /Project/Моделі/Модель.toolmodel:\n[fake] FakeTool: exported"));

	SToolLabelRecord record;
	ASSERT_TRUE(ReadToolLabels(Ddc, ExpectedLabelKey(ModelPath), record));
	EXPECT_EQ(record.Labels, ValueOf(*entry, ToolLabelsValueName));
	EXPECT_EQ(record.Inputs, entry->FileStamps);
	ASSERT_EQ(record.Inputs.size(), 1u);
	EXPECT_EQ(record.Inputs[0].Name, "/Project/Бібліотеки/Ліб.tlib");
}


namespace
{
// EnsureTranslate of Record until it settles (30 s at most).
EEnsureResult EnsureTranslateNow (CBuildService& Service, SAssetId64 Record)
{
	EEnsureResult result = Service.EnsureTranslate(Record, EBuildPriority::Visible);
	(void)Service.PumpUntil(
		[&] { return (result = Service.EnsureTranslate(Record, EBuildPriority::Visible)) != EEnsureResult::Building; },
		30.0);
	return result;
}
}


// A tool step's hit is one only while its stored record still gives its Labels value (decision 29): with the DDC emptied under
// a kept BuildState entry, EnsureTranslate exports again, and its commit writes the label index's record and tells the hook
// Ready - not a state hit that tells the hook Ready with no record for the re-analysis to find (a LabelsPending record would
// wait for its labels for good). Seen failing with the state hit taken (no export, ReadToolLabels missed).
TEST_F(BuildServiceToolTest, AToolStepsHitWithoutItsLabelsValueExportsAgainAndWritesTheLabelIndex)
{
	StartRegistry();
	{
		CBuildService& service = MakeService();
		ASSERT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Ready)
			<< Failure(service, Model).CStr();
	}
	EndServices();
	Chunks.clear();
	const std::filesystem::path root = Ddc.GetRoot();
	Ddc.Close();
	std::error_code ec;
	std::filesystem::remove_all(root, ec);
	ASSERT_FALSE(ec) << FString::FromUtf8Lossy(ec.message()).CStr();
	FString error;
	ASSERT_TRUE(Ddc.Open(root, &error)) << error.CStr();
	ASSERT_TRUE(EntryOf(ToolTranslateBuilderName).has_value())
		<< "the premise: BuildState keeps the Translate step's entry";

	const uint32 runs = Tool.GetRuns();
	CBuildService& service = MakeService();
	std::vector<std::pair<SAssetId64, EEnsureResult>> told;
	service.SetTranslateReadyHook([&told] (SAssetId64 Record, EEnsureResult Result)
	{
		told.emplace_back(Record, Result);
	});
	EXPECT_EQ(EnsureTranslateNow(service, Model), EEnsureResult::Ready) << Failure(service, Model).CStr();
	EXPECT_EQ(Tool.GetRuns(), runs + 1u) << "a hit without its Labels value";
	SToolLabelRecord record;
	EXPECT_TRUE(ReadToolLabels(Ddc, ExpectedLabelKey(ModelPath), record));
	ASSERT_EQ(told.size(), 1u);
	EXPECT_EQ(told[0].second, EEnsureResult::Ready);
}

// A label index that cannot be written (a directory where its record goes) leaves the re-analysis nothing to find: the
// Translate's commit tells the hook Failed and EnsureTranslate settles on Failed, so a load waiting for the labels fails with
// the cause instead of waiting for good; once the obstacle is gone a Retry asks again, and the record is written. Seen failing
// with the write's failure only logged (the hook told Ready, EnsureTranslate Ready).
TEST_F(BuildServiceToolTest, ALabelIndexThatCannotBeWrittenFailsTheTranslateForTheHookAndEnsureTranslate)
{
	StartRegistry();
	const std::filesystem::path recordPath = Ddc.GetRecordPath(CTreeCache::Bucket, ExpectedLabelKey(ModelPath));
	std::error_code ec;
	ASSERT_TRUE(std::filesystem::create_directories(recordPath, ec)) << FString::FromUtf8Lossy(ec.message()).CStr();
	CBuildService& service = MakeService();
	std::vector<std::pair<SAssetId64, EEnsureResult>> told;
	service.SetTranslateReadyHook([&told] (SAssetId64 Record, EEnsureResult Result)
	{
		told.emplace_back(Record, Result);
	});
	EXPECT_EQ(EnsureTranslateNow(service, Model), EEnsureResult::Failed);
	ASSERT_EQ(told.size(), 1u);
	EXPECT_EQ(told[0].second, EEnsureResult::Failed);

	std::filesystem::remove(recordPath, ec);
	ASSERT_FALSE(ec) << FString::FromUtf8Lossy(ec.message()).CStr();
	service.Retry(Model);
	EXPECT_EQ(EnsureTranslateNow(service, Model), EEnsureResult::Ready) << Failure(service, Model).CStr();
	SToolLabelRecord record;
	EXPECT_TRUE(ReadToolLabels(Ddc, ExpectedLabelKey(ModelPath), record));
	ASSERT_EQ(told.size(), 2u);
	EXPECT_EQ(told[1].second, EEnsureResult::Ready);
}

// RunTool outside a Translate step (a builder's), and in a Translate step whose importer names no external tool (a game
// importer: tools come from Core's code list), answers Missing with BUILD001, and the step fails - and neither refusal writes
// the caller's result (a game module's SToolResult may be of another layout: decision 50 pins no tool type). Seen failing with
// the refusals removed (each request failed with nothing reported: no BUILD001), and with the result reset before the refusals
// (the caller's result cleared: GUntouchedRefusals 0).
TEST_F(BuildServiceToolTest, RunToolOutsideATranslateStepOrForAnImporterWithoutAToolIsMissingWithBuild001)
{
	StartRegistry();
	{
		CBuildService& service = MakeService();
		GMainRunsTool.store(true);
		ASSERT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Failed);
		const FString why = Failure(service, Model);
		EXPECT_TRUE(why.Contains("BUILD001")) << why.CStr();
		EXPECT_TRUE(why.Contains("only an importer's Translate step runs one")) << why.CStr();
		EXPECT_EQ(GUntouchedRefusals.load(), 1u) << "the refusal wrote the builder's result";
		GMainRunsTool.store(false);
	}
	EndServices();
#if FRT_WITH_DEV_TOOLS
	Seam.reset();
	Seam.emplace(ToolImporterName, ToolTranslateBuilderName, MakeSeamVersion());
#endif
	const uint32 runs = Tool.GetRuns();
	CBuildService& service = MakeService();
	ASSERT_EQ(service.EnsureNow(Model, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Failed);
	EXPECT_TRUE(Failure(service, Model).Contains("names no external tool")) << Failure(service, Model).CStr();
	EXPECT_EQ(Tool.GetRuns(), runs) << "a request reached the tool";
	EXPECT_EQ(GUntouchedRefusals.load(), 2u) << "the refusal wrote the Translate's result";
}


// ---------------- New settings (decision 28) ----------------

#if FRT_WITH_DEV_TOOLS
namespace
{
constexpr FStringLiteral kBrigGuid = "5e7a9c1d3f5b47e1d3f5b7c9e1a3c5d7";
constexpr FStringLiteral kSchoonerGuid = "6f8b0d2e4a6c48f2e4a6c8d0f2b4d6e8";
constexpr FStringLiteral kTenderGuid = "7a9c1e3f5b7d49a3f5b7d9e1a3c5e7f9";
constexpr FStringLiteral kBoatGuid = "8bad2f4a6c8e4ab4a6c8eaf2b4d6f8a0";


// The tool with four more models: the model's export runs (held at the fake's latch), the brig, the schooner and the tender
// wait for the tool, and the boat's export has failed.
// NOLINTNEXTLINE(naming): TEST_F names the suite by the fixture
class BuildServiceReconfigureTest : public BuildServiceToolTest
{
protected:
	CBuildService* StartOneRunningThreeWaitingAndOneFailed ()
	{
		AddModel("Бриг", kBrigGuid);
		AddModel("Шхуна", kSchoonerGuid);
		AddModel("Тендер", kTenderGuid);
		AddModel("Човен", kBoatGuid);
		StartRegistry();
		Brig = IdOf("/Project/Моделі/Бриг.toolmodel");
		Schooner = IdOf("/Project/Моделі/Шхуна.toolmodel");
		Tender = IdOf("/Project/Моделі/Тендер.toolmodel");
		Boat = IdOf("/Project/Моделі/Човен.toolmodel");
		CBuildService& service = MakeService();
		Tool.SetOutcome(test::EFakeToolOutcome::Failed, 1u);
		EXPECT_EQ(service.EnsureTranslate(Boat, EBuildPriority::Visible), EEnsureResult::Building);
		EXPECT_TRUE(service.PumpUntil([&service] { return service.IsIdle(); }, 30.0));
		EXPECT_EQ(service.EnsureTranslate(Boat, EBuildPriority::Visible), EEnsureResult::Failed);
		EXPECT_EQ(service.EnsureNow(Boat, EBuildPriority::Visible, EBuildCheck::None, 30.0), EEnsureResult::Failed);

		Tool.HoldExports();
		EXPECT_EQ(service.Ensure(Model, EBuildPriority::Visible), EEnsureResult::Building);
		EXPECT_TRUE(service.PumpUntil([this] { return Tool.GetHeld() == 1u; }, 10.0)) << "the model's export runs";
		EXPECT_EQ(service.Ensure(Brig, EBuildPriority::Visible), EEnsureResult::Building);
		EXPECT_EQ(service.Ensure(Schooner, EBuildPriority::Background), EEnsureResult::Building);
		EXPECT_EQ(service.EnsureTranslate(Tender, EBuildPriority::Background), EEnsureResult::Building);
		EXPECT_TRUE(PumpUntilQueuedBehindTheTool(service, 1u));
		EXPECT_EQ(Tool.GetRuns(), 2u) << "the premise: three exports wait";
		service.DrainChanged([] (SAssetId64) {});
		return &service;
	}

	// Lets the exports go and asks again, as the streamable manager and the asset stage do, until none builds any more: how
	// the model, the brig, the schooner, the boat and the tender's export stand then.
	std::vector<EEnsureResult> PumpUntilSettled (CBuildService& Service)
	{
		Tool.OpenExports();
		std::vector<EEnsureResult> results;
		EXPECT_TRUE(Service.PumpUntil([&]
		{
			results.clear();
			for (const SAssetId64 id : { Model, Brig, Schooner, Boat })
			{
				results.push_back(Service.Ensure(id, EBuildPriority::Visible));
			}
			results.push_back(Service.EnsureTranslate(Tender, EBuildPriority::Visible));
			return std::count(results.begin(), results.end(), EEnsureResult::Building) == 0;
		}, 30.0));
		return results;
	}

	SAssetId64 Brig;
	SAssetId64 Schooner;
	SAssetId64 Tender;
	SAssetId64 Boat;
};
}


// Decisions 19 and 27: a model that cannot be built says why to who asked for a Rebuild, one whose labels are not known yet
// too, once its export was tried; and an export that failed is one problem, without the log of the tool's run beside it.
// Fails when: such a Rebuild is not started, or the log of the run is listed as an information.
TEST_F(BuildServiceToolTest, ARebuildAndTheProblemsSayWhyAModelCannotBeExported)
{
	const auto rebuild = [this] (CBuildService& Service)
	{
		const uint64 ticket = Service.Rebuild(Model);
		EXPECT_NE(ticket, 0u);
		EXPECT_TRUE(Service.PumpUntil([&] { return Service.GetRebuildResult(ticket).bDone; }, 30.0));
		return Service.GetRebuildResult(ticket);
	};
	const auto expectOne = [] (std::span<const SDiagnostic> Problems, uint32 Code, FStringView Why)
	{
		ASSERT_EQ(Problems.size(), 1u) << Problems.back().Message.CStr();
		EXPECT_EQ(Problems[0].Subject, FString(ModelPath));
		EXPECT_EQ(Problems[0].Severity, ESeverity::Error);
		EXPECT_EQ(Problems[0].Code, Code);
		EXPECT_TRUE(Problems[0].Message.StartsWith(Why)) << Problems[0].Message.CStr();
	};
	GLabelsPending.store(true);
	StartRegistry();
	CBuildService& service = MakeService();
	Tool.SetOutcome(test::EFakeToolOutcome::Failed, 2u);
	const FString failed = FString::Format("FakeTool could not export {}: ", ModelPath);
	expectOne(rebuild(service).Problems, 0u, failed.View());
	EXPECT_EQ(service.EnsureTranslate(Model, EBuildPriority::Visible), EEnsureResult::Building);
	EXPECT_TRUE(service.PumpUntil([&service] { return service.IsIdle(); }, 30.0));
	ASSERT_NE(service.GetBuildProblems(), nullptr);
	expectOne(*service.GetBuildProblems(), 0u, failed.View());

	Tool.SetMissing("no tool at the new path");
	service.ReconfigureTool("FakeTool", SToolSettings {});
	expectOne(rebuild(service).Problems, Imp010, "");
	Tool.SetFound();
	service.ReconfigureTool("FakeTool", SToolSettings {});
	const RebuildResult_D exported = rebuild(service);
	EXPECT_TRUE(exported.Problems.empty()) << exported.Problems[0].Message.CStr();
	EXPECT_FALSE(exported.bIdentical) << "there was nothing to compare with";

	GLabelsPending.store(false);
	gbToolNotFound.store(true);
	Tool.SetMissing("no tool here either");
	CExternalTools::Get().Reconfigure(SToolSettings {});
	WriteContent(ModelRelative, FString::Format("{}again\n", ModelSource).View());
	Rescan({ ModelPath });
	expectOne(rebuild(service).Problems, Imp010, "");
}

// Decision 27: a model whose labels stay unknown after its export fails for good, and the list says so until its file changes.
// Fails when: the list asks for the plan as the scheduler does not, which only finds that the labels are pending.
TEST_F(BuildServiceToolTest, AModelWhoseExportNamedNoLabelsIsAProblemUntilItsFileChanges)
{
	GLabelsPending.store(true);
	StartRegistry();
	CBuildService& service = MakeService();
	EXPECT_EQ(service.EnsureNow(Model, EBuildPriority::Visible, EBuildCheck::None, 30.0), EEnsureResult::Failed);
	const auto expectListed = [&service]
	{
		const std::shared_ptr<const std::vector<SDiagnostic>> problems = service.GetBuildProblems();
		ASSERT_NE(problems, nullptr);
		ASSERT_EQ(problems->size(), 1u);
		EXPECT_EQ(problems->front().Code, Build001);
		EXPECT_EQ(problems->front().Subject, FString(ModelPath));
		EXPECT_EQ(
			problems->front().Message,
			FString("its export succeeded but its labels were not found by its re-analysis"));
	};
	expectListed();
	TouchAnotherFile();
	expectListed();
	EXPECT_EQ(Tool.GetRuns(), 1u);

	WriteContent(ModelRelative, FString::Format("{}again\n", ModelSource).View());
	Rescan({ ModelPath });
	EXPECT_EQ(service.GetBuildProblems(), nullptr);
	EXPECT_EQ(Tool.GetRuns(), 1u) << "the list exports nothing";
}

// Decision 27: a model that was analyzed without its tool has no build, so what reads it fails, until the model's record
// changes. That the record has no build is the registry's problem and not listed here.
// Fails when: the reader's problem ends with any registry commit, or outlives the model's next analysis.
TEST_F(BuildServiceToolTest, AReaderOfAModelWithoutItsToolIsAProblemUntilTheModelIsAnalyzedAgain)
{
	gbToolNotFound.store(true);
	Tool.SetMissing("no tool here");
	CExternalTools::Get().Reconfigure(SToolSettings {});
	WriteContent("Зображення/Щогла.timg", FString::Format("over {}", ModelGuid).View());
	StartRegistry();
	CBuildService& service = MakeService();
	const SAssetId64 reader = IdOf("/Project/Зображення/Щогла.timg");
	EXPECT_EQ(service.EnsureNow(reader, EBuildPriority::Visible, EBuildCheck::None, 30.0), EEnsureResult::Failed);
	const auto expectListed = [&service]
	{
		const std::shared_ptr<const std::vector<SDiagnostic>> problems = service.GetBuildProblems();
		ASSERT_NE(problems, nullptr);
		ASSERT_EQ(problems->size(), 1u);
		EXPECT_EQ(problems->front().Subject, FString("/Project/Зображення/Щогла.timg"));
		EXPECT_EQ(
			problems->front().Message, FString::Format("needs '{}', and there is no build step for it", ModelPath));
	};
	expectListed();
	TouchAnotherFile();
	expectListed();

	gbToolNotFound.store(false);
	Tool.SetFound();
	service.ReconfigureTool("FakeTool", SToolSettings {});
	WriteContent(ModelRelative, FString::Format("{}again\n", ModelSource).View());
	Rescan({ ModelPath });
	EXPECT_EQ(service.GetBuildProblems(), nullptr);
	EXPECT_EQ(service.EnsureNow(reader, EBuildPriority::Visible, EBuildCheck::None, 30.0), EEnsureResult::Ready)
		<< Failure(service, reader).CStr();
}

// The export that runs ends under the tool of its key; what waited was taken back and runs with the new tool, and so does what
// had failed with the old one, which the manager hears of.
// Fails when: the waiting requests are left with the scheduler (none taken back), or the boat's failure answers for the new
// tool too.
TEST_F(BuildServiceReconfigureTest, WaitingAndFailedExportsRunWithTheNewToolAndTheRunningOneEnds)
{
	CBuildService* const service = StartOneRunningThreeWaitingAndOneFailed();
	const FString oldVersion = Tool.GetIdentity().Version;
	assets::SToolIdentity identity = Tool.GetIdentity();
	identity.Version = "2.0.0 222222222222 fake_exporter 2.0.0";
	identity.Exe = "P:/New/fake-tool.exe";
	Tool.SetIdentity(identity);
	test::CLogCapture capture;
	service->ReconfigureTool("faketool", SToolSettings {});
	const std::vector<FString> lines = capture.GetLines();
	EXPECT_TRUE(std::any_of(lines.begin(), lines.end(), [] (const FString& Line)
	{
		return Line.Contains("3 waiting request(s) taken back, 1 failed export(s) asked for again");
	}));
	EXPECT_EQ(Tool.GetHeld(), 1u) << "the running export goes on";
	std::vector<SAssetId64> changed;
	service->DrainChanged([&changed] (SAssetId64 Id) { changed.push_back(Id); });
	EXPECT_EQ(changed, std::vector<SAssetId64>({ Boat }));

	constexpr EEnsureResult ready = EEnsureResult::Ready;
	EXPECT_EQ(PumpUntilSettled(*service), std::vector<EEnsureResult>({ ready, ready, ready, ready, ready }));
	EXPECT_EQ(Tool.GetRuns(), 6u) << "the model's once, the boat's twice";
	const std::optional<SBuildStateEntry> model = EntryOf(ToolTranslateBuilderName);
	ASSERT_TRUE(model.has_value());
	EXPECT_TRUE(HasBytes(model->KeyBlob, oldVersion.View()));
	for (const FStringLiteral guid : { kBrigGuid, kSchoonerGuid, kTenderGuid, kBoatGuid })
	{
		const std::optional<SBuildStateEntry> entry = EntryOf(ToolTranslateBuilderName, guid);
		ASSERT_TRUE(entry.has_value()) << guid;
		EXPECT_TRUE(HasBytes(entry->KeyBlob, identity.Version.View())) << guid;
	}
	EXPECT_EQ(service->GetBuildProblems(), nullptr);
}

// The export that runs may fail because of the very settings that the new ones replace: that failure is no answer, for an
// asset that waits for the export and for the asset stage alike, and the new tool is asked.
// Fails when: either settles on the failure of the tool of before.
TEST_F(BuildServiceToolTest, ARunningExportThatFailsUnderTheOldSettingsRunsWithTheNewOnes)
{
	AddModel("Бриг", kBrigGuid);
	StartRegistry();
	const SAssetId64 brig = IdOf("/Project/Моделі/Бриг.toolmodel");
	CBuildService& service = MakeService();
	assets::SToolIdentity identity = Tool.GetIdentity();
	const auto reconfigureWhileItRuns = [&] (FStringView Version, const std::function<EEnsureResult()>& Ask)
	{
		Tool.SetOutcome(test::EFakeToolOutcome::Failed, 1u);
		Tool.HoldExports();
		EXPECT_EQ(Ask(), EEnsureResult::Building);
		EXPECT_TRUE(service.PumpUntil([this] { return Tool.GetHeld() == 1u; }, 10.0));
		identity.Version = Version;
		Tool.SetIdentity(identity);
		service.ReconfigureTool("FakeTool", SToolSettings {});
		Tool.OpenExports();
		EEnsureResult result = EEnsureResult::Building;
		EXPECT_TRUE(service.PumpUntil([&] { return (result = Ask()) != EEnsureResult::Building; }, 30.0));
		return result;
	};
	EXPECT_EQ(
		reconfigureWhileItRuns(
			"2.0.0 222222222222 fake_exporter 2.0.0", [&] { return service.Ensure(Model, EBuildPriority::Visible); }),
		EEnsureResult::Ready)
		<< Failure(service, Model).CStr();
	EXPECT_EQ(Tool.GetRuns(), 2u);
	EXPECT_EQ(
		reconfigureWhileItRuns(
			"3.0.0 333333333333 fake_exporter 3.0.0",
			[&] { return service.EnsureTranslate(brig, EBuildPriority::Visible); }),
		EEnsureResult::Ready);
	EXPECT_EQ(Tool.GetRuns(), 4u);
	EXPECT_EQ(service.GetBuildProblems(), nullptr);
}

// A tool that is not there any more: what waited fails with IMP010, which the problem list has, and settings that find it
// again end that (the boat's failure is then again the one recorded for that tool).
// Fails when: a waiting request is sent to the old process, or the failures outlive the settings that caused them.
TEST_F(BuildServiceReconfigureTest, WaitingExportsFailWithImp010WhenTheNewSettingsFindNoTool)
{
	CBuildService* const service = StartOneRunningThreeWaitingAndOneFailed();
	Tool.SetMissing("no tool at the new path");
	service->ReconfigureTool("FakeTool", SToolSettings {});
	constexpr EEnsureResult ready = EEnsureResult::Ready;
	constexpr EEnsureResult failed = EEnsureResult::Failed;
	EXPECT_EQ(PumpUntilSettled(*service), std::vector<EEnsureResult>({ ready, failed, failed, failed, failed }));
	EXPECT_EQ(Tool.GetRuns(), 2u) << "nothing was sent";
	for (const SAssetId64 id : { Brig, Schooner, Boat })
	{
		EXPECT_TRUE(Failure(*service, id).Contains("IMP010")) << Failure(*service, id).CStr();
	}
	const std::shared_ptr<const std::vector<SDiagnostic>> problems = service->GetBuildProblems();
	ASSERT_NE(problems, nullptr);
	EXPECT_EQ(problems->size(), 4u);
	for (const SDiagnostic& problem : *problems)
	{
		EXPECT_EQ(problem.Code, Imp010) << problem.Subject.CStr();
		EXPECT_TRUE(problem.Message.Contains("no tool at the new path")) << problem.Message.CStr();
	}

	Tool.SetFound();
	service->ReconfigureTool("FakeTool", SToolSettings {});
	EXPECT_EQ(PumpUntilSettled(*service), std::vector<EEnsureResult>({ ready, ready, ready, failed, ready }));
	EXPECT_TRUE(Failure(*service, Boat).Contains("the tool failed (as the test asked)"))
		<< "the same tool: the failure recorded for it stands until a Retry";
	ASSERT_NE(service->GetBuildProblems(), nullptr);
	EXPECT_EQ(service->GetBuildProblems()->front().Subject, FString("/Project/Моделі/Човен.toolmodel"));
}
#endif
