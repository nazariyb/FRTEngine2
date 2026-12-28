// A glTF's declared companion (its buffer: Analyze's Companions, AssetManager-Design §7.6) rewritten reloads its loaded
// model (§9.1's feed, decision 37; M9a decisions 12 and 33; the G3 amendment), and a reload reaches only the slots whose
// built bytes changed (§9.1: "output-hash chaining stops at every mesh and material whose intermediate bytes did not
// change"; §7.4's early cutoff; the G4 amendment). Over a scratch project with the real registry, build service
// (Translate, the Mesh, Model and Material builders), DDC chunk source, I/O dispatcher and CRegistryCatalog, and a manager
// whose types at frt.Model's, frt.Mesh's and frt.Material's indices are test blobs (the real loaders are R9b's), two models
// are held - each pinning its closure, its mesh:#flat and the materials it imports. Invariants:
// - the buffer rewritten with one vertex moved and the registry rescanned (one commit of its file row; the .gltf is not
//   analyzed again) runs Translate once more and reloads the mesh once in its slot - a shadow load, then the swap:
//   ContentVersion + 1, its payload the new build's bytes - while every other slot of that model's closure, whose bytes
//   are the same, is neither read, decoded nor swapped (the same payload and ContentVersion, no Reloaded change); no LOAD001
//   is logged and nothing of the other model reloads;
// - the buffer rewritten with bytes Assimp cannot read fails the Translate: every slot of the closure keeps its payload
//   and ContentVersion, lists no Reloaded change and logs LOAD001 once, on its own line (§9.1: "a failed shadow keeps the
//   old payload, logs LOAD001 once" - once per failed reload of a slot, not once per shared build failure); the buffer
//   restored, the rebuild makes the bytes every slot already holds, so nothing reloads, and the closure is current again
//   (released, every slot is Cached, not freed as stale);
// - a material factor edited in the .gltf's JSON runs Translate once more and reloads that material alone - the mesh, the
//   model and the other materials keep their payloads, nothing of them read or decoded; the buffer then rewritten reloads
//   the mesh alone, and a second factor edit reloads that material and leaves the mesh, measured against the bytes it
//   swapped in, alone again.
// Dev builds only (the build service is a dev tool); every wait bounded (60 s).
#include <gtest/gtest.h>

#include "TestCommon.h"

#if FRT_WITH_DEV_TOOLS
#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <thread>
#include <unordered_map>
#include <vector>

#include "Assets/Builders/ModelBuildTestSupport.h"
#include "Assets/Registry/ToolRecordTestSupport.h"
#include "Assets/Runtime/FakeCatalog.h"
#include "Assets/Runtime/TestAssetTypes.h"
#include "Log/LogCapture.h"

#include "Assets/AssetTypes.h"
#include "Assets/Catalog/RegistryCatalog.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Pipeline/Importers/GltfLabels.h"
#include "Assets/Runtime/SlotApi.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Platform/FileSystem.h"
#include "Platform/IoBackend.h"
#include "Reflect/DataTreeArchive.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::models;
using frt::test::CTestAssetType;


namespace
{
constexpr FStringLiteral ModelPath = "/Project/Модель/Model.gltf";
constexpr FStringLiteral ModelGuid = "3d5f7a9b1c2e4d60a1b2c3d4e5f60718";
constexpr FStringLiteral OtherPath = "/Project/Інша/Other.gltf";
constexpr FStringLiteral OtherGuid = "4e6a8b0c2d3f4e71b2c3d4e5f6071829";

// Two materials, each drawn by one quad: Assimp imports both, then its default.
SGltfDesc MakeModel (FStringView Buffer)
{
	SGltfDesc desc;
	desc.Materials.resize(2u);
	desc.Materials[0].Name = "Body";
	desc.Materials[1].Name = "Trim";
	desc.Meshes.push_back({ MakeQuad(0.0f, 1.0f, 0) });
	desc.Meshes.push_back({ MakeQuad(2.0f, 1.0f, 1) });
	desc.BufferUri = FString(Buffer);
	return desc;
}


// Test blobs at the indices a glTF's records load as (Texture, Model, Mesh, Material); 0 and 1 load nothing.
struct SBlobTypes
{
	CTestAssetType Texture { CTestAssetType::EKind::Blob, "Test.TextureBlob" };
	CTestAssetType Model { CTestAssetType::EKind::Blob, "Test.ModelBlob" };
	CTestAssetType Mesh { CTestAssetType::EKind::Blob, "Test.MeshBlob" };
	CTestAssetType Material { CTestAssetType::EKind::Blob, "Test.MaterialBlob" };
	CAssetTypeRegistry Registry;

	SBlobTypes ()
	{
		for (const FStringView name : { FStringView("Test.Unknown"), FStringView("Test.Raw") })
		{
			SAssetTypeInfo none;
			none.Name = name;
			(void)Registry.Register(none);
		}
		for (const CTestAssetType* type : { &Texture, &Model, &Mesh, &Material })
		{
			(void)Registry.Register(type->GetInfoRef());
		}
	}

	[[nodiscard]] bool IsRegistered () const noexcept
	{
		return Registry.GetCount() == 6u && Registry.Get(EAssetTypeIndex::Model).Runtime == &Model
			&& Registry.Get(EAssetTypeIndex::Mesh).Runtime == &Mesh
			&& Registry.Get(EAssetTypeIndex::Material).Runtime == &Material;
	}
};


FString TextOf (HAsset Slot)
{
	const auto* payload = static_cast<const test::STestBlob*>(assets::detail::GetPayload(Slot));
	return payload != nullptr ? payload->Text : FString();
}

uint32 CountLines (const test::CLogCapture& Capture, FStringView Text)
{
	return static_cast<uint32>(std::count_if(
		Capture.GetEntries().begin(), Capture.GetEntries().end(),
		[&] (const test::CLogCapture::SEntry& Entry) { return Entry.Line.Contains(Text); }));
}


class CompanionReload : public CModelProjectTest
{
protected:
	virtual void TearDown () override
	{
		// The stage's order (M6 decision 50): handles, manager, service, registry quiesced, catalog, I/O, slots; then the
		// project's.
		Held.clear();
		if (Manager)
		{
			Engine().UnloadAll();
			Manager.reset();
		}
		Service.reset();
		// Before the pool's drain, as the stage does (AssetStage's shutdown; CAssetRegistry::Quiesce's contract; log decision
		// 41.3, as 47786d80 did for BlenderImporterLoadTest): the drain destroys every completion unrun, and a scan the
		// registry still had in flight would stay counted for good, so the registry's ShutDown in CModelProjectTest::TearDown
		// would wait for it forever.
		if (Registry)
		{
			Registry->Quiesce();
		}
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
		Source.reset();
		if (bTableStarted)
		{
			EXPECT_EQ(Table.ShutDown(), 0u) << "no slot leaked";
		}
		CModelProjectTest::TearDown();
	}

	// The dev runtime over the project, as the asset stage builds it, and the two models requested and held.
	::testing::AssertionResult Start ()
	{
		WriteGltf("Модель/Model.gltf", MakeModel("buffer.bin"));
		WriteMeta("Модель/Model.gltf", ModelGuid);
		WriteGltf("Інша/Other.gltf", MakeModel("other.bin"));
		WriteMeta("Інша/Other.gltf", OtherGuid);
		StartRegistry();
		if (!Types.IsRegistered())
		{
			return ::testing::AssertionFailure() << "the test types are not at the glTF records' indices";
		}
		Backend = platform::CreateBlockingIoBackend();
		Source = std::make_unique<CDdcChunkSource>(Ddc.GetRoot());
		Dispatcher = std::make_unique<CIoDispatcher>(*Backend, *Source, *Pool, &Heap);
		SBuildServiceDesc service;
		service.Ddc = &Ddc;
		service.Registry = Registry.get();
		service.Pool = Pool.get();
		service.ChunkSource = Source.get();
		service.Dispatcher = Dispatcher.get();
		service.Heap = &Heap;
		service.StateRoot = ProjectDir();
		service.bWriter = true;
		FString error;
		Service = CreateBuildService(service, &error);
		if (Service == nullptr)
		{
			return ::testing::AssertionFailure() << "no build service: " << error.CStr();
		}
		Catalog = std::make_unique<CRegistryCatalog>(*Registry);
		Table.StartUp();
		bTableStarted = true;
		SStreamableDesc desc;
		desc.Catalog = Catalog.get();
		desc.Dispatcher = Dispatcher.get();
		desc.BuildProvider = Service.get();
		desc.AssetTypes = &Types.Registry;
		desc.WorkerPool = Pool.get();
		desc.Heap = &Heap;
		Manager = std::make_unique<CStreamableManager>(desc);

		Model = IdOf(ModelPath);
		Other = IdOf(OtherPath);
		for (const SAssetId64 id : { Model, Other })
		{
			Held.push_back(Manager->Request(std::span<const SAssetId64>(&id, 1u), ELoadPriority::High));
			if (!Held.back().WaitUntilComplete(60.0) || Held.back().HasFailures())
			{
				return ::testing::AssertionFailure() << "a model did not load";
			}
		}
		ClosureOf(Model, ModelSlots);
		ClosureOf(Other, OtherSlots);
		if (ModelSlots.size() != 5u || OtherSlots.size() != 5u)
		{
			return ::testing::AssertionFailure()
				<< "each closure is the model, its mesh, Body, Trim and the default: " << ModelSlots.size();
		}
		MeshSlot = Table.Find(IdOf(FString::Format("{}#{}", ModelPath, FlatMeshLabel)));
		return PumpUntilIdle()
			? ::testing::AssertionSuccess()
			: ::testing::AssertionFailure() << "the loads did not settle";
	}

	// Id's slot, then the slots of the hard dependencies the catalog lists for it (its closure), each Ready.
	void ClosureOf (SAssetId64 Id, std::vector<HAsset>& Out) const
	{
		Out.push_back(Table.Find(Id));
		Catalog->ForEachHardDependency(
			Id, [&] (SAssetId64 Target, bool /*bRow*/) { Out.push_back(Table.Find(Target)); });
		for (const HAsset slot : Out)
		{
			EXPECT_EQ(assets::detail::GetState(slot), EAssetState::Ready);
		}
	}

	[[nodiscard]] CStreamableManager::CEngineAccess Engine () { return test::CStreamableTestAccess::Engine(*Manager); }

	// One frame: the manager's full Pump (the registry's and the build service's ticks inside), its changes counted.
	void Frame ()
	{
		++FrameNumber;
		Engine().Pump(SPumpParams { FrameNumber, 1000.0 });
		for (const SStreamableChange& change : Manager->GetChanges())
		{
			Reloads[change.Slot.Index] += change.Change == EAssetChange::Reloaded ? 1u : 0u;
			Failures += change.Change == EAssetChange::Failed ? 1u : 0u;
		}
	}

	bool FramesUntil (const std::function<bool()>& Done)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
		while (!Done())
		{
			if (std::chrono::steady_clock::now() > deadline)
			{
				return false;
			}
			Frame();
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		return true;
	}

	// Frames until the manager and the build service are idle, then 20 more (a second reload would show).
	bool PumpUntilIdle ()
	{
		const bool bIdle = FramesUntil([&] { return Manager->IsIdle() && Service->IsIdle(); });
		for (uint32 i = 0u; i < 20u; ++i)
		{
			Frame();
		}
		return bIdle;
	}

	// The model's buffer written with Bytes, its write time Seconds on from the first one's, and the registry rescanned:
	// one commit of the file row (the watcher's path, settled).
	void RewriteBuffer (std::span<const uint8> Bytes, int Seconds)
	{
		const std::filesystem::path file = ContentPath("Модель/buffer.bin");
		std::error_code ec;
		if (!FirstWrite)
		{
			FirstWrite = std::filesystem::last_write_time(file, ec);
		}
		WriteBytes("Модель/buffer.bin", Bytes);
		std::filesystem::last_write_time(file, *FirstWrite + std::chrono::seconds(Seconds), ec);
		ASSERT_FALSE(ec) << FString::FromUtf8Lossy(ec.message()).CStr();
		Rescan({ "/Project/Модель" });
	}

	// The model's .gltf written again from Desc - its JSON alone, the buffer untouched - its write time Seconds on from the
	// first one's, and the registry rescanned.
	void RewriteJson (const SGltfDesc& Desc, int Seconds)
	{
		const std::filesystem::path file = ContentPath("Модель/Model.gltf");
		std::error_code ec;
		if (!FirstJsonWrite)
		{
			FirstJsonWrite = std::filesystem::last_write_time(file, ec);
		}
		std::vector<uint8> buffer;
		const FString json = WriteGltfJson(Desc, buffer);
		WriteContent("Модель/Model.gltf", json.View());
		std::filesystem::last_write_time(file, *FirstJsonWrite + std::chrono::seconds(Seconds), ec);
		ASSERT_FALSE(ec) << FString::FromUtf8Lossy(ec.message()).CStr();
		Rescan({ "/Project/Модель" });
	}

	// The slot of the model's sub-entry Label.
	[[nodiscard]] HAsset SubSlot (FStringView Label) const
	{
		return Table.Find(IdOf(FString::Format("{}#{}", ModelPath, Label)));
	}

	// From (a folder of the project's content) renamed to To on disk; nothing is told of it.
	void RenameFolder (FStringView From, FStringView To) const
	{
		std::error_code ec;
		std::filesystem::rename(ContentPath(From), ContentPath(To), ec);
		ASSERT_FALSE(ec) << FString::FromUtf8Lossy(ec.message()).CStr();
	}

	// A scan of MountPath in the frames of a host, as after what a watcher tells: each commit is seen by the manager.
	bool ScanInFrames (FStringView MountPath = "/Project")
	{
		// No time to wait: the scan is asked for and begun, and the rest of it is the frames'.
		(void)Registry->ScanPathsSynchronous(std::vector<FString> { FString(MountPath) }, 0.0);
		const bool bScanned = FramesUntil([&] { return Registry->IsIdle(); });
		Frame();   // the scan may have ended after its frame asked what changed
		return bScanned && PumpUntilIdle();
	}

	// The held model's folder gets the name To. Scans tell the registry, one after another, and the first is held after the model.
	void RenameUnderTheHeldModel (FStringView To, std::span<const FString> Scans)
	{
		HoldAnalyzeOf("Модель", "8b4d2f6a1e9c4a7b8d3e5f60718293a4");
		ASSERT_TRUE(Start());
		const std::vector<uint32> otherVersions = VersionsOf(OtherSlots);
		const uint64 translated = Service->GetCounters().Translated;
		Reloads.clear();
		test::CLogCapture capture;
		RenameFolder("Модель", To);
		const SAssetId64 nowhere { 0x1234u };
		const FString modelAfter = FString::Format("/Project/{}/Model.gltf", To);
		for (const FString& scan : Scans)
		{
			if (&scan == &Scans.front())
			{
				ASSERT_TRUE(ScanUntilHeldWith(scan, modelAfter));
				EXPECT_EQ(Service->GetCounters().Translated, translated) << "nothing before all is there";
				EXPECT_EQ(CountLines(capture, "LOAD00"), 0u);
				EXPECT_TRUE(Catalog->HoldsChangeOf(nowhere)) << "an id without a record may get one before the end";
				test::tool_records::ToolRecordsState().bHoldAnalyze.store(false);
			}
			ASSERT_TRUE(ScanInFrames(scan));
		}
		EXPECT_FALSE(Catalog->HoldsChangeOf(nowhere));
		FString name;
		Catalog->GetDebugName(Model, name);
		EXPECT_TRUE(name.Contains(modelAfter.View())) << name.CStr();
		EXPECT_EQ(Service->GetCounters().Translated, translated + 1u);
		for (const HAsset slot : ModelSlots)
		{
			EXPECT_EQ(assets::detail::GetState(slot), EAssetState::Ready);
			EXPECT_LE(ReloadsOf(slot), 1u);
		}
		EXPECT_EQ(VersionsOf(OtherSlots), otherVersions);
		EXPECT_EQ(Failures, 0u);
		EXPECT_EQ(CountLines(capture, "LOAD00"), 0u);

		// It follows its files at the new place.
		const FString file = FString::Format("{}/buffer.bin", To);
		const uint32 meshVersion = assets::detail::GetContentVersion(MeshSlot);
		const FString meshBefore = TextOf(MeshSlot);
		MoveFirstVertex(file);
		ASSERT_TRUE(ScanInFrames());
		EXPECT_EQ(assets::detail::GetContentVersion(MeshSlot), meshVersion + 1u);
		EXPECT_NE(TextOf(MeshSlot), meshBefore);
		EXPECT_EQ(CountLines(capture, "LOAD00"), 0u);
	}

	// Each file is committed by itself, and Folder gets one whose analysis can be held.
	void HoldAnalyzeOf (FStringView Folder, FStringView Guid)
	{
		AnalyzeBatchFiles = 1u;
		ToolRecords = std::make_unique<test::tool_records::CScopedToolRecords>();
		ASSERT_TRUE(ToolRecords->IsRegistered());
		const FString held = FString::Format("{}/Held.rtool", Folder);
		WriteContent(held, "label a\n");
		WriteMeta(held, Guid);
	}

	// Frames of a scan of MountPath whose held file is not there yet, after the record at Path is: 100 more.
	bool ScanUntilHeldWith (const FString& MountPath, FStringView Path)
	{
		test::tool_records::SToolRecordsState& held = test::tool_records::ToolRecordsState();
		held.bHoldAnalyze.store(true);
		(void)Registry->ScanPathsSynchronous(std::vector<FString> { MountPath }, 0.0);
		const bool bHeld = FramesUntil([&]
		{
			return held.AnalyzesHeld.load() != 0u && Registry->Live().FindByPath(Path).has_value();
		});
		for (uint32 i = 0u; i < 100u; ++i)
		{
			Frame();
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		return bHeld && held.AnalyzesHeld.load() != 0u;
	}

	// The first vertex of the glTF buffer File moves; its time is 5 s on.
	void MoveFirstVertex (FStringView File)
	{
		std::vector<uint8> buffer = platform::ReadFileBytes(ContentPath(File)).value_or(std::vector<uint8>());
		ASSERT_GE(buffer.size(), 4u);
		const float x = 0.5f;
		std::memcpy(buffer.data(), &x, 4u);
		WriteBytes(File, buffer);
		AddFiveSeconds(File);
	}

	void AddFiveSeconds (FStringView File) const
	{
		std::error_code ec;
		const std::filesystem::path file = ContentPath(File);
		std::filesystem::last_write_time(
			file, std::filesystem::last_write_time(file, ec) + std::chrono::seconds(5), ec);
		ASSERT_FALSE(ec) << FString::FromUtf8Lossy(ec.message()).CStr();
	}

	[[nodiscard]] uint32 ReloadsOf (HAsset Slot) const
	{
		const auto it = Reloads.find(Slot.Index);
		return it != Reloads.end() ? it->second : 0u;
	}

	std::vector<const void*> PayloadsOf (std::span<const HAsset> Slots) const
	{
		std::vector<const void*> payloads;
		for (const HAsset slot : Slots)
		{
			payloads.push_back(assets::detail::GetPayload(slot));
		}
		return payloads;
	}

	std::vector<uint32> VersionsOf (std::span<const HAsset> Slots) const
	{
		std::vector<uint32> versions;
		for (const HAsset slot : Slots)
		{
			versions.push_back(assets::detail::GetContentVersion(slot));
		}
		return versions;
	}

	SBlobTypes Types;
	CSlotTable Table { 4096u };
	bool bTableStarted = false;
	std::unique_ptr<platform::IIoBackend> Backend;
	std::unique_ptr<CDdcChunkSource> Source;
	std::unique_ptr<CIoDispatcher> Dispatcher;
	std::unique_ptr<CBuildService> Service;
	std::unique_ptr<CRegistryCatalog> Catalog;
	std::unique_ptr<CStreamableManager> Manager;
	std::vector<CStreamableHandle> Held;
	SAssetId64 Model;
	SAssetId64 Other;
	std::vector<HAsset> ModelSlots;   // the model, then its closure
	std::vector<HAsset> OtherSlots;
	HAsset MeshSlot;
	std::unordered_map<uint32, uint32> Reloads;
	uint32 Failures = 0u;
	uint64 FrameNumber = 0u;
	std::optional<std::filesystem::file_time_type> FirstWrite;
	std::optional<std::filesystem::file_time_type> FirstJsonWrite;
	std::unique_ptr<test::tool_records::CScopedToolRecords> ToolRecords;   // a case's, until the registry is gone
};
}


// The buffer rewritten with its first vertex moved: Translate once, the mesh reloaded once with the new bytes, the rest of
// the closure (equal bytes) neither read nor swapped, nothing of the other model, no re-analysis, no LOAD001.
TEST_F(CompanionReload, ARewrittenBufferTranslatesOnceAndReloadsTheHeldModelsMeshInItsSlot)
{
	ASSERT_TRUE(Start());
	const std::vector<uint32> versions = VersionsOf(ModelSlots);
	const std::vector<const void*> payloads = PayloadsOf(ModelSlots);
	const std::vector<uint32> otherVersions = VersionsOf(OtherSlots);
	const uint32 meshVersion = assets::detail::GetContentVersion(MeshSlot);
	const FString meshBefore = TextOf(MeshSlot);
	const uint64 translated = Service->GetCounters().Translated;
	const uint64 analyzed = Registry->GetCounters().Analyzed;
	const uint32 meshFinalizes = Types.Mesh.Finalizes;
	const uint32 meshDecodes = Types.Mesh.Decodes;
	const uint32 modelDecodes = Types.Model.Decodes;
	const uint32 materialDecodes = Types.Material.Decodes;
	Reloads.clear();
	test::CLogCapture capture;

	std::vector<uint8> buffer =
		platform::ReadFileBytes(ContentPath("Модель/buffer.bin")).value_or(std::vector<uint8>());
	ASSERT_GE(buffer.size(), 4u);
	float x = 0.0f;
	std::memcpy(&x, buffer.data(), 4u);   // the first quad's first POSITION x (WriteGltfJson's first buffer view)
	x += 0.5f;
	std::memcpy(buffer.data(), &x, 4u);
	RewriteBuffer(buffer, 5);
	EXPECT_EQ(Registry->GetCounters().Analyzed, analyzed)
		<< "the .gltf was not analyzed again: only the buffer's row changed";
	ASSERT_TRUE(FramesUntil([&] { return assets::detail::GetContentVersion(MeshSlot) > meshVersion; }))
		<< "the mesh reloaded";
	ASSERT_TRUE(PumpUntilIdle());

	EXPECT_EQ(Service->GetCounters().Translated, translated + 1u)
		<< "Translate once more, for every step of the record";
	EXPECT_EQ(std::count(ModelSlots.begin(), ModelSlots.end(), MeshSlot), 1) << "the mesh is in the model's closure";
	EXPECT_EQ(Table.Find(IdOf(FString::Format("{}#{}", ModelPath, FlatMeshLabel))), MeshSlot) << "the same slot";
	EXPECT_EQ(assets::detail::GetContentVersion(MeshSlot), meshVersion + 1u) << "one swap";
	EXPECT_EQ(ReloadsOf(MeshSlot), 1u) << "one Reloaded change";
	EXPECT_EQ(Types.Mesh.Finalizes, meshFinalizes + 1u) << "one shadow load of the mesh";
	EXPECT_EQ(Types.Mesh.Decodes, meshDecodes + 1u);
	EXPECT_NE(TextOf(MeshSlot), meshBefore) << "the new build's bytes";
	EXPECT_EQ(Types.Model.Decodes, modelDecodes) << "the model's bytes are the same: nothing read or decoded (G4)";
	EXPECT_EQ(Types.Material.Decodes, materialDecodes) << "nor the materials'";
	for (size_t i = 0u; i < ModelSlots.size(); ++i)
	{
		EXPECT_EQ(assets::detail::GetState(ModelSlots[i]), EAssetState::Ready);
		if (ModelSlots[i] == MeshSlot)
		{
			continue;
		}
		EXPECT_EQ(ReloadsOf(ModelSlots[i]), 0u) << i;
		EXPECT_EQ(assets::detail::GetContentVersion(ModelSlots[i]), versions[i]) << i;
		EXPECT_EQ(assets::detail::GetPayload(ModelSlots[i]), payloads[i]) << i << ": the same payload";
	}
	EXPECT_EQ(VersionsOf(OtherSlots), otherVersions) << "the other model's closure did not reload";
	for (const HAsset slot : OtherSlots)
	{
		EXPECT_EQ(ReloadsOf(slot), 0u);
	}
	EXPECT_EQ(Failures, 0u);
	EXPECT_EQ(CountLines(capture, "LOAD00"), 0u);
}

// A malformed buffer fails the Translate: every slot of the closure keeps its payload and logs LOAD001 once, on its own line;
// restored, the rebuild makes the bytes each slot holds: nothing reloads, and the closure is current again.
TEST_F(CompanionReload, AMalformedBufferKeepsEachPayloadOfTheClosureAndLogsLoad001OncePerSlotUntilRestored)
{
	ASSERT_TRUE(Start());
	const std::vector<uint32> versions = VersionsOf(ModelSlots);
	const std::vector<uint32> otherVersions = VersionsOf(OtherSlots);
	const uint32 meshVersion = assets::detail::GetContentVersion(MeshSlot);
	const FString meshBefore = TextOf(MeshSlot);
	const std::vector<uint8> original =
		platform::ReadFileBytes(ContentPath("Модель/buffer.bin")).value_or(std::vector<uint8>());
	ASSERT_FALSE(original.empty());
	const uint32 meshFinalizes = Types.Mesh.Finalizes;
	std::vector<FString> names;
	for (const HAsset slot : ModelSlots)
	{
		FString name;
		Catalog->GetDebugName(Table.GetId64(slot), name);
		names.push_back(FString::Format("{}: its reload failed", name));
	}
	Reloads.clear();

	{
		test::CLogCapture capture;
		const FStringView broken = "not a buffer";
		RewriteBuffer(broken.AsBytes(), 5);
		ASSERT_TRUE(FramesUntil([&] { return CountLines(capture, "LOAD001") >= ModelSlots.size(); }))
			<< "every slot's failed reload logged";
		ASSERT_TRUE(PumpUntilIdle());
		for (const FString& name : names)
		{
			EXPECT_EQ(CountLines(capture, name.View()), 1u) << name.CStr();
		}
		EXPECT_EQ(CountLines(capture, "LOAD001"), ModelSlots.size())
			<< "once per slot of the closure, and nothing else";
		EXPECT_EQ(VersionsOf(ModelSlots), versions) << "every payload stays";
		EXPECT_EQ(TextOf(MeshSlot), meshBefore);
		EXPECT_EQ(Types.Mesh.Finalizes, meshFinalizes) << "nothing new to finalize";
		for (const HAsset slot : ModelSlots)
		{
			EXPECT_EQ(assets::detail::GetState(slot), EAssetState::Ready);
			EXPECT_EQ(ReloadsOf(slot), 0u);
		}
		EXPECT_EQ(Failures, 0u) << "a failed reload lists no Failed change";
		EXPECT_EQ(VersionsOf(OtherSlots), otherVersions);
	}

	{
		test::CLogCapture capture;
		const auto ensured = [&] { return Service->GetCounters().Steps + Service->GetCounters().StateHits; };
		const uint64 ensuredBefore = ensured();
		const uint64 groups = Dispatcher->GetStats().GroupsIssued;
		const std::vector<const void*> payloads = PayloadsOf(ModelSlots);
		const uint32 meshDecodes = Types.Mesh.Decodes;
		RewriteBuffer(original, 10);
		ASSERT_TRUE(FramesUntil([&] { return ensured() >= ensuredBefore + ModelSlots.size(); }))
			<< "restored, every slot's reload ensured its values again (found current: the first build's)";
		ASSERT_TRUE(PumpUntilIdle());
		EXPECT_EQ(Dispatcher->GetStats().GroupsIssued, groups) << "nothing read";
		EXPECT_EQ(assets::detail::GetContentVersion(MeshSlot), meshVersion)
			<< "the mesh already holds these bytes (G4)";
		EXPECT_EQ(Types.Mesh.Decodes, meshDecodes) << "nothing read or decoded";
		EXPECT_EQ(TextOf(MeshSlot), meshBefore) << "the first bytes, kept";
		EXPECT_EQ(VersionsOf(ModelSlots), versions);
		EXPECT_EQ(PayloadsOf(ModelSlots), payloads);
		for (const HAsset slot : ModelSlots)
		{
			EXPECT_EQ(ReloadsOf(slot), 0u);
		}
		EXPECT_EQ(CountLines(capture, "LOAD00"), 0u);
		EXPECT_EQ(VersionsOf(OtherSlots), otherVersions);
	}

	// Current again: the model released, its closure goes to the soft cache (a slot still marked changed would be freed).
	Held[0].Release();
	for (uint32 i = 0u; i < 3u; ++i)
	{
		Frame();
	}
	for (size_t i = 0u; i < ModelSlots.size(); ++i)
	{
		EXPECT_EQ(assets::detail::GetState(ModelSlots[i]), EAssetState::Cached) << i;
	}
}

// Equal, changed, equal on the real pipeline: a factor of material Body edited in the JSON reloads Body alone - one
// Translate, the mesh, the model, Trim and the default material neither read, decoded nor swapped; the buffer then
// rewritten reloads the mesh alone; a second factor edit reloads Body and leaves the mesh, measured against the bytes its
// reload swapped in, alone.
TEST_F(CompanionReload, AMaterialFactorEditReloadsThatMaterialAloneAndTheMeshOnlyWhenItsBytesChange)
{
	ASSERT_TRUE(Start());
	const HAsset body = SubSlot("material:Body");
	const HAsset trim = SubSlot("material:Trim");
	const HAsset fallback = SubSlot(DefaultMaterialLabel);
	const HAsset model = Table.Find(Model);
	for (const HAsset slot : { body, trim, fallback, model, MeshSlot })
	{
		ASSERT_EQ(std::count(ModelSlots.begin(), ModelSlots.end(), slot), 1)
			<< "the premise: each is in the model's closure";
	}
	const std::vector<uint32> otherVersions = VersionsOf(OtherSlots);
	const HAsset still[] = { model, trim, fallback };
	const std::vector<uint32> stillVersions = VersionsOf(still);
	const std::vector<const void*> stillPayloads = PayloadsOf(still);
	const uint32 meshVersion = assets::detail::GetContentVersion(MeshSlot);
	const void* const meshPayload = assets::detail::GetPayload(MeshSlot);
	const uint32 bodyVersion = assets::detail::GetContentVersion(body);
	const FString bodyBefore = TextOf(body);
	const uint64 translated = Service->GetCounters().Translated;
	const uint32 meshDecodes = Types.Mesh.Decodes;
	const uint32 modelDecodes = Types.Model.Decodes;
	const uint32 materialDecodes = Types.Material.Decodes;
	Reloads.clear();
	test::CLogCapture capture;

	// 1. Body's metallic factor edited: its bytes change, nothing else's.
	SGltfDesc desc = MakeModel("buffer.bin");
	desc.Materials[0].Metallic = 0.25f;
	RewriteJson(desc, 5);
	ASSERT_TRUE(FramesUntil([&] { return assets::detail::GetContentVersion(body) > bodyVersion; })) << "Body reloaded";
	ASSERT_TRUE(PumpUntilIdle());
	EXPECT_EQ(Service->GetCounters().Translated, translated + 1u) << "Translate once more";
	EXPECT_EQ(assets::detail::GetContentVersion(body), bodyVersion + 1u);
	EXPECT_EQ(ReloadsOf(body), 1u);
	const FString bodyEdited = TextOf(body);
	EXPECT_NE(bodyEdited, bodyBefore) << "the new factor";
	EXPECT_EQ(Types.Material.Decodes, materialDecodes + 1u) << "Body's bytes alone were read and decoded";
	EXPECT_EQ(Types.Mesh.Decodes, meshDecodes) << "the mesh's bytes did not change: not read (early cutoff)";
	EXPECT_EQ(Types.Model.Decodes, modelDecodes);
	EXPECT_EQ(assets::detail::GetContentVersion(MeshSlot), meshVersion);
	EXPECT_EQ(assets::detail::GetPayload(MeshSlot), meshPayload);
	EXPECT_EQ(ReloadsOf(MeshSlot), 0u);
	EXPECT_EQ(VersionsOf(still), stillVersions);
	EXPECT_EQ(PayloadsOf(still), stillPayloads);

	// 2. The buffer rewritten: the mesh's bytes change, nothing else's.
	std::vector<uint8> buffer =
		platform::ReadFileBytes(ContentPath("Модель/buffer.bin")).value_or(std::vector<uint8>());
	ASSERT_GE(buffer.size(), 4u);
	float x = 0.0f;
	std::memcpy(&x, buffer.data(), 4u);
	x += 0.5f;
	std::memcpy(buffer.data(), &x, 4u);
	RewriteBuffer(buffer, 5);
	ASSERT_TRUE(FramesUntil([&] { return assets::detail::GetContentVersion(MeshSlot) > meshVersion; }))
		<< "the mesh reloaded";
	ASSERT_TRUE(PumpUntilIdle());
	EXPECT_EQ(Service->GetCounters().Translated, translated + 2u);
	EXPECT_EQ(assets::detail::GetContentVersion(MeshSlot), meshVersion + 1u);
	EXPECT_EQ(ReloadsOf(MeshSlot), 1u);
	EXPECT_EQ(Types.Mesh.Decodes, meshDecodes + 1u);
	const void* const meshSwapped = assets::detail::GetPayload(MeshSlot);
	EXPECT_NE(meshSwapped, meshPayload);
	EXPECT_EQ(assets::detail::GetContentVersion(body), bodyVersion + 1u) << "Body's bytes are the edited ones still";
	EXPECT_EQ(Types.Material.Decodes, materialDecodes + 1u);
	EXPECT_EQ(VersionsOf(still), stillVersions);
	EXPECT_EQ(PayloadsOf(still), stillPayloads);

	// 3. Body's factor edited again: Body reloads; the mesh's bytes are the ones its reload swapped in.
	desc.Materials[0].Metallic = 0.75f;
	RewriteJson(desc, 10);
	ASSERT_TRUE(FramesUntil([&] { return assets::detail::GetContentVersion(body) > bodyVersion + 1u; }))
		<< "Body reloaded again";
	ASSERT_TRUE(PumpUntilIdle());
	EXPECT_EQ(Service->GetCounters().Translated, translated + 3u);
	EXPECT_EQ(assets::detail::GetContentVersion(body), bodyVersion + 2u);
	EXPECT_NE(TextOf(body), bodyEdited);
	EXPECT_EQ(Types.Material.Decodes, materialDecodes + 2u);
	EXPECT_EQ(Types.Mesh.Decodes, meshDecodes + 1u) << "measured against the swapped-in bytes: not read";
	EXPECT_EQ(assets::detail::GetContentVersion(MeshSlot), meshVersion + 1u);
	EXPECT_EQ(assets::detail::GetPayload(MeshSlot), meshSwapped);
	EXPECT_EQ(ReloadsOf(MeshSlot), 1u);
	EXPECT_EQ(VersionsOf(still), stillVersions);
	EXPECT_EQ(PayloadsOf(still), stillPayloads);
	for (const HAsset slot : still)
	{
		EXPECT_EQ(ReloadsOf(slot), 0u);
	}
	EXPECT_EQ(VersionsOf(OtherSlots), otherVersions) << "nothing of the other model";
	EXPECT_EQ(Failures, 0u);
	EXPECT_EQ(CountLines(capture, "LOAD00"), 0u);
}

/**
 * The folder of a held model renamed, with the buffer beside it that no importer claims. The registry takes in the new names over
 * several frames, here many, as it waits for the file after the model, which has its new place already. Nothing is loaded before
 * all is there: no failure, no line, one export, and nothing of the other model.
 */
TEST_F(CompanionReload, AFolderRenamedUnderAHeldModelFailsNothing)
{
	RenameUnderTheHeldModel("Моделі", std::vector<FString> { "/Project" });
}

// The same where the new folder is scanned by itself first, as after what a watcher tells. Its name sorts first, so the model's id
// leads there at once.
TEST_F(CompanionReload, AFolderRenamedUnderAHeldModelFailsNothingInTwoScans)
{
	RenameUnderTheHeldModel("Камінь", std::vector<FString> { "/Project/Камінь", "/Project/Модель" });
}

// Only the case of the name changes: what the folder holds may be at no place for a while.
TEST_F(CompanionReload, AFolderWhoseNameGetsAnotherCaseUnderAHeldModelFailsNothing)
{
	RenameUnderTheHeldModel("модель", std::vector<FString> { "/Project" });
}

/**
 * A build that starts after its folder got a new name, before a scan found that: it can't read its file and fails, and nothing
 * but the file's place changes when the scan comes. It is built then: what never loaded is Ready, and what failed to reload shows
 * what the file holds. An image, which is a file by itself, and a model, whose steps fail on the one that reads its files. Not
 * before the scan is over, as what the model reads may not be there.
 */
// In the middle of the scan somebody has the mesh made: then the step that both failed on is no failure any more. The model
// reads no other file, so nothing that it is made of tells of the move.
TEST_F(CompanionReload, AModelWhoseMeshIsMadeInTheMiddleOfTheMoveIsMadeAtItsEnd)
{
	HoldAnalyzeOf("Нова", "1c7e0a9b33d24f1e9a6b0c1d2e3f4a5b");
	ASSERT_TRUE(Start());
	SGltfDesc self = MakeModel("data:application/octet-stream;base64,");
	std::vector<uint8> buffer;
	(void)WriteGltfJson(self, buffer);
	reflect::AppendBase64(self.BufferUri, buffer);
	WriteContent("Нова/New.gltf", WriteGltfJson(self, buffer));
	WriteMeta("Нова/New.gltf", "3f2a9c4e7b1d4e0f9a8b6c5d4e3f2a1b");
	Rescan({ "/Project" });
	ASSERT_TRUE(PumpUntilIdle());
	const SAssetId64 model = IdOf("/Project/Нова/New.gltf");
	const SAssetId64 mesh = IdOf(FString::Format("/Project/Нова/New.gltf#{}", FlatMeshLabel));
	const auto stateOf = [&] (SAssetId64 Id) { return assets::detail::GetState(Table.Find(Id)); };
	RenameFolder("Нова", "Новіша");
	test::CLogCapture capture;
	Held.push_back(Manager->Request(std::span<const SAssetId64>(&model, 1u), ELoadPriority::High));
	ASSERT_TRUE(FramesUntil([&] { return stateOf(model) == EAssetState::Failed; }));
	ASSERT_TRUE(PumpUntilIdle());

	ASSERT_TRUE(ScanUntilHeldWith(FString("/Project"), "/Project/Новіша/New.gltf"));
	FString failure;
	EXPECT_EQ(Build(*Service, mesh, &failure), EEnsureResult::Ready) << failure.CStr();
	Frame();
	EXPECT_EQ(stateOf(model), EAssetState::Failed);
	test::tool_records::ToolRecordsState().bHoldAnalyze.store(false);
	ASSERT_TRUE(ScanInFrames());
	EXPECT_EQ(stateOf(model), EAssetState::Ready) << Failure(*Service, model).CStr();
}

TEST_F(CompanionReload, ABuildThatFailedForAFileThatMovedIsMadeAtItsNewPlace)
{
	HoldAnalyzeOf("Нова", "1c7e0a9b33d24f1e9a6b0c1d2e3f4a5b");
	ASSERT_TRUE(Start());
	WriteGltf("Нова/New.gltf", MakeModel("new.bin"));
	WriteMeta("Нова/New.gltf", "3f2a9c4e7b1d4e0f9a8b6c5d4e3f2a1b");
	CopyDemo("Models/Cube/Cube_MetallicRoughness.png", "Нова/Колір.png");
	WriteMeta("Нова/Колір.png", "8b4d2f6a1e9c4a7b8d3e5f60718293a4");
	Rescan({ "/Project" });
	ASSERT_TRUE(PumpUntilIdle());
	const SAssetId64 model = IdOf("/Project/Нова/New.gltf");
	const SAssetId64 image = IdOf("/Project/Нова/Колір.png");
	const auto stateOf = [&] (SAssetId64 Id) { return assets::detail::GetState(Table.Find(Id)); };
	{
		RenameFolder("Нова", "Новіша");
		test::CLogCapture capture;
		for (const SAssetId64 id : { model, image })
		{
			Held.push_back(Manager->Request(std::span<const SAssetId64>(&id, 1u), ELoadPriority::High));
		}
		ASSERT_TRUE(FramesUntil([&]
		{
			return stateOf(model) == EAssetState::Failed && stateOf(image) == EAssetState::Failed;
		}));
		ASSERT_TRUE(PumpUntilIdle());
		EXPECT_TRUE(Failure(*Service, image).Contains("cannot be read")) << Failure(*Service, image).CStr();
	}
	{
		test::CLogCapture capture;
		const uint64 translated = Service->GetCounters().Translated;
		ASSERT_TRUE(ScanUntilHeldWith(FString("/Project"), "/Project/Новіша/New.gltf"));
		EXPECT_EQ(Service->GetCounters().Translated, translated);
		EXPECT_EQ(stateOf(model), EAssetState::Failed);
		test::tool_records::ToolRecordsState().bHoldAnalyze.store(false);
		ASSERT_TRUE(ScanInFrames());
		EXPECT_EQ(Service->GetCounters().Translated, translated + 1u);
		EXPECT_EQ(stateOf(image), EAssetState::Ready) << Failure(*Service, image).CStr();
		EXPECT_EQ(stateOf(model), EAssetState::Ready) << Failure(*Service, model).CStr();
		std::vector<HAsset> slots;
		ClosureOf(model, slots);
		EXPECT_EQ(slots.size(), 5u);
		EXPECT_EQ(CountLines(capture, "LOAD00"), 0u);
	}

	const HAsset imageSlot = Table.Find(image);
	const HAsset meshSlot = Table.Find(IdOf(FString::Format("/Project/Новіша/New.gltf#{}", FlatMeshLabel)));
	const uint32 imageVersion = assets::detail::GetContentVersion(imageSlot);
	const uint32 meshVersion = assets::detail::GetContentVersion(meshSlot);
	const FString meshBefore = TextOf(meshSlot);
	{
		MoveFirstVertex("Новіша/new.bin");
		CopyDemo("Models/Sponza/white.png", "Новіша/Колір.png");
		AddFiveSeconds("Новіша/Колір.png");
		Rescan({ "/Project/Новіша" });
		RenameFolder("Новіша", "Найновіша");
		test::CLogCapture capture;
		ASSERT_TRUE(FramesUntil([&] { return CountLines(capture, "LOAD001") >= 2u; })) << "their reloads failed";
		ASSERT_TRUE(PumpUntilIdle());
		EXPECT_EQ(assets::detail::GetContentVersion(imageSlot), imageVersion) << "the premise: each serves what it had";
		EXPECT_EQ(TextOf(meshSlot), meshBefore);
	}
	test::CLogCapture capture;
	ASSERT_TRUE(ScanInFrames());
	EXPECT_EQ(assets::detail::GetContentVersion(imageSlot), imageVersion + 1u) << Failure(*Service, image).CStr();
	EXPECT_EQ(assets::detail::GetContentVersion(meshSlot), meshVersion + 1u) << Failure(*Service, model).CStr();
	EXPECT_NE(TextOf(meshSlot), meshBefore);
	EXPECT_EQ(CountLines(capture, "LOAD00"), 0u);
	for (const SAssetId64 id : { model, image })
	{
		EXPECT_EQ(stateOf(id), EAssetState::Ready);
	}
}
#endif
