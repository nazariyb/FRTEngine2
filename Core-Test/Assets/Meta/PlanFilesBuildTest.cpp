// What the build makes of files that a command moved or copied (Assets/Meta/PlanFiles.cpp), over the real registry and build
// service with a DDC of the test's own (CModelProjectTest). Invariants:
// - a model whose texture got another name is planned again and cooks to the same bytes: the texture's meta remembers the name
//   that the glTF still says;
// - a copy of a folder with such a model builds by itself, from its own files;
// - the old name of a renamed primary asset finds it in the editor and in a package, and what names it so cooks as before.
// Seen failing: see the cases. Dev builds only (the build service is a dev tool); every wait bounded.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

#include "Assets/Builders/ModelBuildTestSupport.h"
#include "Assets/Builders/TestBuilders.h"
#include "Assets/DccFixtures.h"
#include "Assets/Meta/FileCommandsTestUtils.h"
#include "Assets/Vcs/RecordingVcsProvider.h"

#include "Assets/Catalog/CookedRegistry.h"
#include "Assets/Catalog/RegistryCatalog.h"
#include "Assets/Cook/Cooker.h"
#include "Assets/Meta/AssetCommandRunner.h"
#include "Assets/Meta/AssetCommands.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Pipeline/BuilderRegistry.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Containers/String.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::models;


#if FRT_WITH_DEV_TOOLS
namespace
{
using Values_D = std::vector<std::vector<uint8>>;

constexpr FStringLiteral kNondeterministicExtensions[] = { ".nondet" };

// How many builders are held where they read their source, and whether they may go on.
std::atomic<uint32> gReadsHeld = 0u;
std::atomic<bool> gbReadsLetGo = true;


// Files whose build gives other bytes every time (TestBuilders.h's "Test.Nondeterministic").
class NondeterministicImporter_T final : public IAssetImporter
{
public:
	NondeterministicImporter_T ()
	{
		Desc.Name = "Test.PlanFilesNondeterministic";
		Desc.Extensions = kNondeterministicExtensions;
		Desc.AnalyzeVersion = SGuid::Parse("3c5d7e9f1a2b4c6d8e0f1a2b3c4d5e6f").value_or(SGuid {});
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
		Out.push_back(SBuildRequest { "Test.Nondeterministic", 0u });
	}

private:
	SImporterDesc Desc;
};


// That importer and its builder, registered while this is there.
class TestPipeline_T
{
public:
	TestPipeline_T ()
	{
		Context.ModuleName = "Core-Test";
		std::ranges::fill(Context.CodeStamp.Bytes, uint8(0x5Au));
		const bool bImporter = RegisterGameImporter(Importer, Context);
		bRegistered = CBuilderRegistry::Get().RegisterModule(test::GNondeterministicTestBuilder, Context) && bImporter;
	}

	~TestPipeline_T ()
	{
		(void)UnregisterGameImporter(Importer);
		(void)CBuilderRegistry::Get().Unregister(test::GNondeterministicTestBuilder);
	}

	TestPipeline_T (const TestPipeline_T&) = delete;
	TestPipeline_T& operator= (const TestPipeline_T&) = delete;

	bool bRegistered = false;

private:
	reflect::SRegisterContext Context;
	NondeterministicImporter_T Importer;
};


// CModelProjectTest with a lifecycle that writes, and the commands over it.
class PlanFilesBuildTest_T : public CModelProjectTest
{
protected:
	virtual void TearDown () override
	{
		Commands.reset();
		CModelProjectTest::TearDown();
	}

	void StartCommands ()
	{
		std::error_code ec;
		std::filesystem::create_directories(Tree->Tree / "Кошик", ec);
		Vcs.SetTrashFolder(Tree->Tree / "Кошик");
		Lifecycle.Providers = { { ProjectMountId, &Vcs } };
		Lifecycle.ProjectSalt = "Builds";
		Lifecycle.bRepairs = true;
		SAssetRegistryDesc desc;
		desc.Mounts = std::make_shared<const CMountTable>(Tree->Resolve());
		desc.Pool = Pool.get();
		desc.bWriter = true;
		desc.bLoadSnapshots = false;
		desc.bSnapshotAtShutDown = false;
		desc.Lifecycle = &Lifecycle;
		Registry = std::make_unique<CAssetRegistry>(std::move(desc));
		Registry->Start();
		ASSERT_TRUE(Registry->WaitForInitialScan(60.0));
		ASSERT_TRUE(Registry->GetRepairs()->Settle(GetLifecycleNowMs(), 60.0));
		AssetCommandsDesc_D commands;
		commands.Registry = Registry.get();
		commands.WorkerPool = Pool.get();
		commands.Repairs = Registry->GetRepairs();
		Commands = std::make_unique<AssetCommands_T>(commands);
	}

	void Do (AssetCommandKind_E Kind, FStringView From, FStringView To = {})
	{
		SAssetCommand command;
		command.Kind = Kind;
		command.Items.push_back(AssetCommandItem_D { .From = FString(From), .To = FString(To) });
		const AssetCommandOutcome_D outcome = Commands->WaitFor(Commands->Submit(std::move(command)));
		ASSERT_EQ(outcome.State, AssetCommandState_E::Applied) << outcome.Text.CStr();
		ASSERT_TRUE(Settle());
	}

	// What each part of the model at Path builds to, by its label; "" is the file's own asset. A part that builds nothing is
	// not in it.
	[[nodiscard]] std::map<FString, Values_D> BuildParts (FStringView Path)
	{
		CBuildService& service = MakeService();
		std::vector<std::pair<FString, SAssetId64>> parts { { FString(), IdOf(Path) } };
		const std::shared_ptr<const CRegistryView> view = Registry->Acquire();
		const std::optional<SRecordId> record = view->FindByPath(Path);
		EXPECT_TRUE(record.has_value());
		view->ForEachSubEntry(*record, [&] (SRecordId Part)
		{
			SAssetData data;
			if (view->GetRecord(Part, data))
			{
				parts.emplace_back(data.Name, data.Id64);
			}
		});
		std::map<FString, Values_D> values;
		for (const auto& [label, id] : parts)
		{
			FString failure;
			if (Build(service, id, &failure) == EEnsureResult::Ready)
			{
				values[label] = ValuesOf(service, id);
			}
			else if (label.IsEmpty() || label.StartsWith("material:"))
			{
				ADD_FAILURE() << label.CStr() << ": " << failure.CStr();
			}
		}
		EndServices();
		return values;
	}

	// The path of each file that the model at Path looks for by a URI which finds it only under an older name.
	[[nodiscard]] std::vector<FString> FindRedirected (FStringView Path) const
	{
		std::vector<FString> found;
		const std::shared_ptr<const CRegistryView> view = Registry->Acquire();
		const std::optional<SRecordId> record = view->FindByPath(Path);
		view->ForEachDependency(*record, EDepFlags::Path, EDepFlags {}, [&] (const SDependencyView& Edge)
		{
			SAssetData data;
			if (Edge.bRedirected && view->GetRecord(Edge.To, data))
			{
				found.push_back(data.MountPath);
			}
		});
		return found;
	}

	test::CRecordingVcsProvider Vcs;
	SLifecycleDesc Lifecycle;
	std::unique_ptr<AssetCommands_T> Commands;
};
}


// The plan names the model, which is planned again, and every byte that it cooks to stays. (Fails when FormerPaths is not
// written: the material of that texture loses it.)
TEST_F(PlanFilesBuildTest_T, ARenamedTextureStillBuildsItsModel)
{
	const std::filesystem::path demo = paths::GetEngineDir() / "Templates" / "Demo" / "Content" / "Models" / "Sponza";
	std::error_code ec;
	for (const auto& entry : std::filesystem::directory_iterator(demo, ec))
	{
		const FString name = FString::FromPath(entry.path().filename());
		CopyDemo(FString::Format("Models/Sponza/{}", name), FString::Format("Models/Sponza/{}", name));
	}
	ASSERT_FALSE(ec);
	StartCommands();
	constexpr FStringView kModel = "/Project/Models/Sponza/Sponza.gltf";
	constexpr FStringView kTexture = "/Project/Models/Sponza/5061699253647017043.png";
	constexpr FStringView kRenamed = "/Project/Models/Sponza/Цегла.png";
	const std::map<FString, Values_D> before = BuildParts(kModel);
	EXPECT_GE(before.size(), 26u) << "the model and its materials";

	SAssetCommand rename;
	rename.Kind = AssetCommandKind_E::Move;
	rename.Items.push_back(AssetCommandItem_D { .From = FString(kTexture), .To = FString(kRenamed) });
	const uint64 ticket = Commands->RequestPlan(rename);
	(void)Commands->WaitFor(ticket);
	const AssetCommandPlan_D* const plan = Commands->GetPlan(ticket);
	ASSERT_NE(plan, nullptr);
	ASSERT_EQ(plan->Uses.size(), 1u) << "its material names it by its id, which stays";
	EXPECT_EQ(plan->Uses[0].UserPath, kModel);

	const uint64 analyzed = Registry->GetCounters().Analyzed;
	Do(AssetCommandKind_E::Move, kTexture, kRenamed);
	EXPECT_GE(Registry->GetCounters().Analyzed, analyzed + 1u);
	EXPECT_EQ(FindRedirected(kModel), std::vector<FString> { FString(kRenamed) });
	const std::map<FString, Values_D> after = BuildParts(kModel);
	ASSERT_EQ(after.size(), before.size());
	for (const auto& [label, values] : before)
	{
		EXPECT_TRUE(after.contains(label) && after.at(label) == values) << label.CStr();
	}
}

// The copy's texture is found by the old name too, in the copy's own folder. (Fails when a copy keeps no former path: the
// material of the copied model has no texture.)
TEST_F(PlanFilesBuildTest_T, ACopyOfAModelWhoseTextureWasRenamedBuildsFromItsOwnFiles)
{
	SGltfDesc model;
	model.Meshes = { { MakeQuad(0.0f, 1.0f, 0) } };
	model.Materials = { SGltfMaterialDesc { .Name = "Дошка", .BaseColorUri = "Кора.png" } };
	WriteGltf("Стіл/Стіл.gltf", model);
	const std::vector<uint8> texels(16u, 0x80u);
	WriteBytes("Стіл/Кора.png", test::MakePng(2u, 2u, texels));
	WriteMeta("Стіл/Кора.png", "6b000000000040008000000000000001");
	WriteMeta("Стіл/Стіл.gltf", "6b000000000040008000000000000002");
	StartCommands();
	Do(AssetCommandKind_E::Move, "/Project/Стіл/Кора.png", "/Project/Стіл/Дуб.png");
	const std::map<FString, Values_D> original = BuildParts("/Project/Стіл/Стіл.gltf");
	Do(AssetCommandKind_E::Duplicate, "/Project/Стіл");
	EXPECT_EQ(FindRedirected("/Project/Стіл_1/Стіл.gltf"), std::vector<FString> { "/Project/Стіл_1/Дуб.png" });
	const std::map<FString, Values_D> copy = BuildParts("/Project/Стіл_1/Стіл.gltf");
	EXPECT_EQ(copy.size(), original.size());
	EXPECT_NE(copy.at("material:Дошка"), original.at("material:Дошка")) << "it names the copied texture";
	EXPECT_EQ(BuildParts("/Project/Стіл/Стіл.gltf"), original);
	CBuildService& service = MakeService();
	EXPECT_EQ(Build(service, IdOf("/Project/Стіл_1/Дуб.png")), EEnsureResult::Ready);
}

// (Fails when FormerNames is not written: nobody finds "Rifle" any more, and the bow has lost its twin.)
TEST_F(PlanFilesBuildTest_T, ARenamedPrimaryAssetIsFoundByItsOldNameInAPackageToo)
{
	const test::CScopedTestTypes types { test::TypeDescOf<test::files::Weapon_D>() };
	ASSERT_TRUE(types.IsRegistered());
	Tree->WriteProjectRules("FormatVersion: 1\nRules:\n  - { Match: \"/Project/Зброя/**\", Cook: Always }\n");
	WriteContent("Зброя/Rifle.frt", "$type: FilesTest.Weapon\nDamage: 30\n");
	WriteMeta("Зброя/Rifle.frt", "6b000000000040008000000000000002");
	WriteContent("Зброя/Bow.frt", "$type: FilesTest.Weapon\nTwin: FileWeapon:Rifle\n");
	WriteMeta("Зброя/Bow.frt", "6b000000000040008000000000000003");
	StartCommands();
	const SAssetId64 rifle = IdOf("/Project/Зброя/Rifle.frt");
	const std::map<FString, Values_D> before = BuildParts("/Project/Зброя/Bow.frt");
	Do(AssetCommandKind_E::Move, "/Project/Зброя/Rifle.frt", "/Project/Зброя/Musket.frt");
	EXPECT_EQ(IdOf("/Project/Зброя/Musket.frt"), rifle);
	EXPECT_EQ(BuildParts("/Project/Зброя/Bow.frt"), before);

	const CRegistryCatalog dev(*Registry);
	EXPECT_EQ(dev.ResolvePrimary("FileWeapon", "Rifle"), rifle);
	EXPECT_EQ(dev.ResolvePrimary("FileWeapon", "Musket"), rifle);

	CBuildService& service = MakeService();
	SCookDesc cook;
	cook.Registry = Registry.get();
	cook.Service = &service;
	cook.OutputDir = Tree->Tree.Root / "Cooked";
	cook.Options.bKeepGoing = true;
	cook.Options.BuildWaitSeconds = 60.0;
	const SCookResult result = RunCook(cook);
	ASSERT_TRUE(result.bSucceeded) << test::rules::DescribeDiagnostics(result.Problems).CStr();
	CCookedRegistry package;
	SDiagnostic error;
	ASSERT_TRUE(package.Mount(cook.OutputDir / "Content", ETarget::Win64_D3D12, &error)) << error.Message.CStr();
	EXPECT_EQ(package.ResolvePrimary("FileWeapon", "Rifle"), rifle);
	EXPECT_EQ(package.ResolvePrimary("FileWeapon", "Musket"), rifle);
	EXPECT_FALSE(package.ResolvePrimary("FileWeapon", "Арбалет").has_value());
}

TEST_F(PlanFilesBuildTest_T, ARebuildThroughTheQueueSaysThatTheBytesAreTheSameAndIsNoStep)
{
	SGltfDesc model;
	model.Meshes = { { MakeQuad(0.0f, 1.0f, 0) } };
	model.Materials = { SGltfMaterialDesc { .Name = "Дошка" } };
	WriteGltf("Стіл.gltf", model);
	WriteMeta("Стіл.gltf", "6b000000000040008000000000000002");
	StartCommands();
	SAssetCommand rebuild;
	rebuild.Kind = AssetCommandKind_E::Rebuild;
	rebuild.Items.push_back(AssetCommandItem_D { .Asset = FullIdOf("/Project/Стіл.gltf") });
	const AssetCommandOutcome_D nobody = Commands->WaitFor(Commands->Submit(rebuild));
	EXPECT_EQ(nobody.State, AssetCommandState_E::Refused) << nobody.Text.CStr();

	CBuildService& service = MakeService();
	ASSERT_EQ(Build(service, IdOf("/Project/Стіл.gltf")), EEnsureResult::Ready);
	AssetCommandsDesc_D desc;
	desc.Registry = Registry.get();
	desc.WorkerPool = Pool.get();
	desc.Repairs = Registry->GetRepairs();
	desc.BuildService = &service;
	Commands = std::make_unique<AssetCommands_T>(desc);
	const AssetCommandOutcome_D outcome = Commands->WaitFor(Commands->Submit(rebuild));
	EXPECT_EQ(outcome.State, AssetCommandState_E::Applied) << outcome.Text.CStr();
	EXPECT_TRUE(outcome.Text.StartsWith("Rebuilt Стіл.gltf: identical, ") && outcome.Text.EndsWith(" ms."))
		<< outcome.Text.CStr();
	rebuild.Kind = AssetCommandKind_E::RetryBuild;
	EXPECT_EQ(Commands->WaitFor(Commands->Submit(rebuild)).State, AssetCommandState_E::Applied);
	EXPECT_EQ(Commands->DescribeUndo(), "");
	Commands.reset();
}

// Other bytes than before are a finding about the builder, and are stored: the text says both. Of several assets it says how many
// were what. (Fails when a rebuild with a problem is told as one that did not happen, or as one without a former output.)
TEST_F(PlanFilesBuildTest_T, ARebuildThatGivesOtherBytesSaysSoAndThatTheyAreStored)
{
	const TestPipeline_T pipeline;
	ASSERT_TRUE(pipeline.bRegistered);
	WriteContent("Лічба.nondet", "one");
	WriteMeta("Лічба.nondet", "6b000000000040008000000000000001");
	WriteContent("Друга.nondet", "two");
	WriteMeta("Друга.nondet", "6b000000000040008000000000000002");
	SGltfDesc model;
	model.Meshes = { { MakeQuad(0.0f, 1.0f, 0) } };
	model.Materials = { SGltfMaterialDesc { .Name = "Дошка" } };
	WriteGltf("Стіл.gltf", model);
	WriteMeta("Стіл.gltf", "6b000000000040008000000000000003");
	StartCommands();
	CBuildService& service = MakeService();
	ASSERT_EQ(Build(service, IdOf("/Project/Лічба.nondet")), EEnsureResult::Ready);
	ASSERT_EQ(Build(service, IdOf("/Project/Стіл.gltf")), EEnsureResult::Ready);
	AssetCommandsDesc_D desc;
	desc.Registry = Registry.get();
	desc.WorkerPool = Pool.get();
	desc.Repairs = Registry->GetRepairs();
	desc.BuildService = &service;
	Commands = std::make_unique<AssetCommands_T>(desc);
	SAssetCommand rebuild;
	rebuild.Kind = AssetCommandKind_E::Rebuild;
	rebuild.Items.push_back(AssetCommandItem_D { .Asset = FullIdOf("/Project/Лічба.nondet") });
	const AssetCommandOutcome_D other = Commands->WaitFor(Commands->Submit(rebuild));
	EXPECT_EQ(other.State, AssetCommandState_E::Applied) << other.Text.CStr();
	EXPECT_TRUE(other.Text.StartsWith("Rebuilt Лічба.nondet: not the same bytes as before, stored, "))
		<< other.Text.CStr();
	ASSERT_EQ(other.Problems.size(), 1u);
	EXPECT_EQ(FormatDiagnosticCode(other.Problems[0].Code), "BUILD002");

	rebuild.Items = {
		AssetCommandItem_D { .Asset = FullIdOf("/Project/Стіл.gltf") },
		AssetCommandItem_D { .Asset = FullIdOf("/Project/Друга.nondet") }
	};
	const AssetCommandOutcome_D several = Commands->WaitFor(Commands->Submit(rebuild));
	EXPECT_EQ(several.State, AssetCommandState_E::Applied) << several.Text.CStr();
	EXPECT_TRUE(several.Text.Contains(": 1 identical, 1 with nothing to compare with, ")) << several.Text.CStr();
	Commands.reset();
}

// Several builds end between two frames, and more of them are open than the service's newest results. (Fails when the service
// forgets a result that the command has not read: the command never ends.)
TEST_F(PlanFilesBuildTest_T, ThreeRebuildsOfManyAssetsAtOnceAllEnd)
{
	const TestPipeline_T pipeline;
	ASSERT_TRUE(pipeline.bRegistered);
	constexpr uint32 kCommands = 3u;
	constexpr uint32 kAssets = 40u;
	const auto nameOf = [] (uint32 Command, uint32 Asset)
	{
		return FString::Format("Лічба {}/{}.nondet", Command, Asset);
	};
	for (uint32 i = 0u; i < kCommands * kAssets; ++i)
	{
		const FString name = nameOf(i / kAssets, i % kAssets);
		WriteContent(name, name);
		WriteMeta(name, FString::Format("6b0000000000400080000000000000{:02x}", i));
	}
	StartCommands();
	CBuildService& service = MakeService();
	AssetCommandsDesc_D desc;
	desc.Registry = Registry.get();
	desc.WorkerPool = Pool.get();
	desc.Repairs = Registry->GetRepairs();
	desc.BuildService = &service;
	Commands = std::make_unique<AssetCommands_T>(desc);

	gReadsHeld.store(0u);
	gbReadsLetGo.store(false);
	service.SetReadSourceHookForTest([] (const SBuildStepId&)
	{
		++gReadsHeld;
		const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(20);
		while (!gbReadsLetGo.load() && std::chrono::steady_clock::now() < end)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
	});
	std::vector<uint64> tickets;
	for (uint32 command = 0u; command < kCommands; ++command)
	{
		SAssetCommand rebuild;
		rebuild.Kind = AssetCommandKind_E::Rebuild;
		for (uint32 asset = 0u; asset < kAssets; ++asset)
		{
			rebuild.Items.push_back(
				AssetCommandItem_D { .Asset = FullIdOf(FString::Format("/Project/{}", nameOf(command, asset))) });
		}
		tickets.push_back(Commands->Submit(std::move(rebuild)));
	}
	EXPECT_TRUE(test::WaitUntil([&]
	{
		(void)Pool->PumpCompletions();
		Commands->Pump();
		service.Tick(EPumpScope::Frame);
		return gReadsHeld.load() == Pool->GetThreadCount();
	}, std::chrono::seconds(30)));
	gbReadsLetGo.store(true);
	EXPECT_TRUE(test::WaitUntil([this] { return Pool->GetStats().Running == 0u; }, std::chrono::seconds(30)))
		<< "as many as there are workers have ended, and nobody has heard of it";
	for (const uint64 ticket : tickets)
	{
		const AssetCommandOutcome_D outcome = Commands->WaitFor(ticket);
		EXPECT_EQ(outcome.State, AssetCommandState_E::Applied) << outcome.Text.CStr();
		EXPECT_EQ(outcome.FilesDone, kAssets);
		EXPECT_TRUE(outcome.Text.Contains(": 40 with nothing to compare with, ")) << outcome.Text.CStr();
	}
	Commands.reset();
}

// A result that somebody else read may be forgotten before the command looks for it. (Fails when the command waits on for a
// rebuild that the service does not know: it never ends.)
TEST_F(PlanFilesBuildTest_T, ARebuildThatNobodyKnowsOfAnyMoreEndsItsCommand)
{
	const TestPipeline_T pipeline;
	ASSERT_TRUE(pipeline.bRegistered);
	WriteContent("Лічба.nondet", "one");
	WriteMeta("Лічба.nondet", "6b000000000040008000000000000001");
	StartCommands();
	CBuildService& service = MakeService();
	AssetCommandsDesc_D desc;
	desc.Registry = Registry.get();
	desc.WorkerPool = Pool.get();
	desc.Repairs = Registry->GetRepairs();
	desc.BuildService = &service;
	Commands = std::make_unique<AssetCommands_T>(desc);
	const SAssetId64 asset = IdOf("/Project/Лічба.nondet");
	const auto readResult = [&service] (uint64 Rebuild)
	{
		return service.PumpUntil([&] { return service.GetRebuildResult(Rebuild).bDone; }, 30.0);
	};
	const uint64 before = service.Rebuild(asset);
	ASSERT_TRUE(readResult(before));

	SAssetCommand rebuild;
	rebuild.Kind = AssetCommandKind_E::Rebuild;
	rebuild.Items.push_back(AssetCommandItem_D { .Asset = FullIdOf("/Project/Лічба.nondet") });
	const uint64 ticket = Commands->Submit(rebuild);
	ASSERT_TRUE(test::WaitUntil([&]
	{
		(void)Pool->PumpCompletions();
		Registry->Pump();
		Commands->Pump();
		return Commands->GetOutcome(ticket).State == AssetCommandState_E::Running;
	}));
	ASSERT_TRUE(readResult(before + 1u)) << "the command's";
	for (uint32 i = 0u; i < 70u; ++i)
	{
		ASSERT_TRUE(readResult(service.Rebuild(asset)));
	}
	ASSERT_TRUE(service.GetRebuildResult(before + 1u).bUnknown);
	const AssetCommandOutcome_D outcome = Commands->WaitFor(ticket);
	EXPECT_EQ(outcome.State, AssetCommandState_E::Refused) << outcome.Text.CStr();
	EXPECT_TRUE(outcome.Text.Contains("nobody knows any more what came of its build: try again"))
		<< outcome.Text.CStr();
	Commands.reset();
}

// (Fails when the text goes on about the output that there was nothing to compare with.)
TEST_F(PlanFilesBuildTest_T, ARebuildThatFailsSaysOnlyWhy)
{
	WriteContent(
		"Дірка.gltf",
		"{ \"asset\": { \"version\": \"2.0\" }, \"buffers\": [ { \"byteLength\": 4, "
		"\"uri\": \"немає.bin\" } ] }");
	WriteMeta("Дірка.gltf", "6b000000000040008000000000000001");
	StartCommands();
	CBuildService& service = MakeService();
	EXPECT_NE(Build(service, IdOf("/Project/Дірка.gltf")), EEnsureResult::Ready);
	AssetCommandsDesc_D desc;
	desc.Registry = Registry.get();
	desc.WorkerPool = Pool.get();
	desc.Repairs = Registry->GetRepairs();
	desc.BuildService = &service;
	Commands = std::make_unique<AssetCommands_T>(desc);
	SAssetCommand rebuild;
	rebuild.Kind = AssetCommandKind_E::Rebuild;
	rebuild.Items.push_back(AssetCommandItem_D { .Asset = FullIdOf("/Project/Дірка.gltf") });
	const AssetCommandOutcome_D outcome = Commands->WaitFor(Commands->Submit(rebuild));
	EXPECT_NE(outcome.State, AssetCommandState_E::Applied) << outcome.Text.CStr();
	EXPECT_FALSE(outcome.Problems.empty());
	EXPECT_FALSE(outcome.Text.Contains("compare")) << outcome.Text.CStr();

	// Trying again is a build too: it says why it failed, and is done only when there is an output.
	rebuild.Kind = AssetCommandKind_E::RetryBuild;
	const AssetCommandOutcome_D again = Commands->WaitFor(Commands->Submit(rebuild));
	EXPECT_NE(again.State, AssetCommandState_E::Applied) << again.Text.CStr();
	EXPECT_FALSE(again.Problems.empty());
	EXPECT_FALSE(service.GetBuildProblems() == nullptr || service.GetBuildProblems()->empty()) << "it is listed still";
	Commands.reset();
}

// Nobody has the asset loaded who would ask for the build again. (Fails when the command only allows another try.)
TEST_F(PlanFilesBuildTest_T, ABuildThatIsTriedAgainIsTriedAtOnce)
{
	WriteContent(
		"Дірка.gltf",
		"{ \"asset\": { \"version\": \"2.0\" }, \"buffers\": [ { \"byteLength\": 4, "
		"\"uri\": \"немає.bin\" } ] }");
	WriteMeta("Дірка.gltf", "6b000000000040008000000000000001");
	StartCommands();
	CBuildService& service = MakeService();
	EXPECT_NE(Build(service, IdOf("/Project/Дірка.gltf")), EEnsureResult::Ready);
	const uint64 before = service.GetCounters().Translated;
	AssetCommandsDesc_D desc;
	desc.Registry = Registry.get();
	desc.WorkerPool = Pool.get();
	desc.Repairs = Registry->GetRepairs();
	desc.BuildService = &service;
	Commands = std::make_unique<AssetCommands_T>(desc);
	SAssetCommand retry;
	retry.Kind = AssetCommandKind_E::RetryBuild;
	retry.Items.push_back(AssetCommandItem_D { .Asset = FullIdOf("/Project/Дірка.gltf") });
	const AssetCommandOutcome_D again = Commands->WaitFor(Commands->Submit(retry));
	EXPECT_EQ(service.GetCounters().Translated, before + 1u) << "nobody else asks for it";
	EXPECT_NE(again.State, AssetCommandState_E::Applied) << "it ends with the build, which fails as before";
	EXPECT_FALSE(again.Problems.empty());
	Commands.reset();
}
#endif
