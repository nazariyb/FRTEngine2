// The Loaded assets window (UI/LoadedAssetsPanel.h; AssetManager-Design §8.11, M6 decision 29; piece N6), over a
// streamable manager with loaded test assets (FakeCatalog.h's world). Invariants:
// - the model's rows are the slot table's: per live slot its debug name (the catalog's), asset and reflected type, state,
//   public and private refs and pins, the bytes its pools charge (the CpuData pool's charge), ContentVersion and first
//   requester (this file and the line of the request), a Failed slot's error; its stats are the manager's GetStats;
//   the load sets that hold slots are listed with their slots' resident bytes, which equal CLoadSet::GetResidentBytes;
// - the open requests are listed in issue order, each with who made it, its set and state, and a bundle request's with its
//   primary assets, its bundles and, per asset, the bundle and the primary asset it came by; one released since the last
//   Refresh is an empty line;
// - the filter (name, Failed only) and the sort (name, state, bytes; ascending and descending) choose and order the rows;
//   the selection's explanation is the manager's ExplainResidency, and a slot that goes drops the selection;
// - Retry is offered on a slot whose build failed, of a manager with a build provider, and only there (not on a slot
//   whose decode failed, which a request would leave Failed); it calls IBuildProvider::Retry, loads the asset again
//   inside a loading phase (no gameplay sync load) and leaves no request open; when its wait times out, the load of a
//   slot nothing else holds stops and the slot goes, and a slot something else holds keeps loading;
// - the sync loads counted outside a loading phase are listed by their "file:line", once each, sorted;
// - "Dump loaded" is the manager's DumpLoaded;
// - a manager that went is never read again (the model answers as if it had none until the next Refresh), and a selection
//   made over one manager does not carry over to the next, whose table hands out the same handles;
// - where editor data is compiled, the payload view of a data asset (H6Test.Simple, built by the real DataAsset builder
//   and loaded by frt.DataAsset's type) and of an input action (the same builder, an asset type of its own) lists its
//   fields with their values, a loading slot's view is its type's
//   placeholder and says so, a table's view is its selected row (clamped to its rows), and a test blob has none; in
//   Release there is no payload view;
// - a material slot's view (M7 decision 27; M9a decisions 4, 33: a material built by the real Material builder and loaded
//   by frt.Material's type) is its payload as the authored descriptor: every field (the texture named as the catalog names
//   it), its name and the slot's ContentVersion; a material still building says that handles get the placeholder, and gets
//   its own fields once it loads;
// - a texture slot's view (M8; piece V8; a synthetic cooked texture loaded by frt.Texture's type into the GpuTextures pool
//   over CFakeTextureDevice and the fake backend's GPU writes, in ManualStep) is its payload - size, mips, colour space,
//   format, mean colour, tight and footprint bytes - and the installed pool's state for it (ITexturePool::GetSlotState): the
//   view follows that state from queued to written to published (SRV, the bytes the pool charges it) though the slot's
//   payload, state and ContentVersion stay; a reload's shadow shows its new payload and its owner's pool entry (the
//   owner's texture still published, the replacement queued, both charged), and the owner's view moves to the new texture
//   once it publishes; with the pool installed the window draws the pool's figures and the swatch. A texture not finalized
//   yet has no entry; one whose GPU write failed (decision 18) stays Ready, and its view says failed with no SRV and nothing
//   charged (the slot state's bFailed) until the pool has made the dev checker, then failed with the checker's SRV and
//   nothing charged. Headless builds compile no pool, so those cases are theirs to skip; with no pool installed (every
//   configuration with editor data, Headless included) a texture's Finalize fails and its view says the host has no GPU
//   pool;
// - the window draws in an ImGui context of the test's own, frame after frame (ImGui's own checks of its stacks at
//   every frame's end), with a manager and without one, and holds no request afterwards;
// - M9a (piece V9): a material slot's view also lists its textures by id and mount path (links to their slots) and the leaves
//   its payload holds away from SMaterial's defaults (the cooked present mask is Decode's and not kept); a texture finalized
//   before the installed pool was installed has no entry in it; a mesh slot's view (the real frt.Mesh over an IGeometryPool
//   whose state the test sets) is its payload - counts, sections (a large table cut after eight), bounds, layouts, its CPU
//   bytes - and the installed pool's state for it, followed as that state moves, "no GPU pool" with none installed and "no
//   entry" in a pool installed after its Finalize; a model slot's view (a cooked model, a transient one) names its mesh and its
//   materials, each a link to its slot; the stats carry the CpuData pool's charge of every slot (decision 23).
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdio>
#include <map>
#include <optional>
#include <vector>

#include "TestCommon.h"
#include "Graphics/ModelTestWorld.h"
#include "Assets/Runtime/FakeCatalog.h"
#include "Assets/Runtime/TestAssetTypes.h"
#include "Assets/Types/DataTypesTestTypes.h"
#include "Reflect/ScopedTestTypes.h"

#include "Assets/Manager/AssetManager.h"
#include "Assets/Manager/LoadSet.h"
#include "Assets/Pipeline/Builders/DataAssetBuilder.h"
#include "Assets/Pipeline/Builders/DataTableBuilder.h"
#include "Assets/Runtime/CpuDataPool.h"
#include "Assets/Runtime/SlotApi.h"
#include "Assets/Pipeline/Builders/MaterialBuilder.h"
#include "Assets/Types/DataAssetType.h"
#include "Assets/Types/DataTableType.h"
#include "Assets/Types/MaterialType.h"
#include "Assets/Types/MeshType.h"
#include "Assets/Types/MeshTypes.h"
#include "Assets/Types/TextureType.h"
#include "BuildConfig.h"
#include "Graphics/Mesh.h"
#include "Graphics/Model.h"
#include "Graphics/Render/Material.h"
#include "Reflect/TypeRegistry.h"
#include "Reflect/TypeDesc.h"
#include "UI/LoadedAssetsPanel.h"

// MakeSyntheticTexture in every configuration; the fake device and the pool outside Headless only (the header guards them).
#include "Graphics/FakeTextureDevice.h"

#if !defined(FRT_HEADLESS)
#include <chrono>
#include <optional>
#include <thread>

#include "imgui.h"

#include "Graphics/Render/RenderContext.h"
#include "Graphics/Render/Scene/GpuTexturePool.h"
#include "Log/LogCapture.h"
#endif

using namespace frt;
using namespace frt::assets;
using test::CStreamableTestWorld;
using test::TestGuid;
using test::TestId;


namespace
{
const ui::SLoadedAssetRow* FindRow (const std::vector<ui::SLoadedAssetRow>& Rows, HAsset Slot)
{
	const auto it =
		std::find_if(Rows.begin(), Rows.end(), [&] (const ui::SLoadedAssetRow& Row) { return Row.Slot == Slot; });
	return it != Rows.end() ? &*it : nullptr;
}

std::vector<ui::SLoadedAssetRow> AllRows (const ui::CLoadedAssetsModel& Model)
{
	std::vector<ui::SLoadedAssetRow> rows;
	for (uint32 i = 0u; i < Model.GetRowCount(); ++i)
	{
		rows.push_back(Model.DescribeRow(i));
	}
	return rows;
}

FString Fields (const std::vector<ui::SLoadedAssetField>& Fields)
{
	FString text;
	for (const ui::SLoadedAssetField& field : Fields)
	{
		text.AppendFormat("{}={};", field.Path, field.Value);
	}
	return text;
}

#if !defined(FRT_HEADLESS)
// An ImGui context of the test's own with its font atlas built (no renderer: draw data is made and dropped), current
// while it lives.
class CImGuiFrames
{
public:
	CImGuiFrames ()
		: Previous(ImGui::GetCurrentContext())
		, Context(ImGui::CreateContext())
	{
		ImGui::SetCurrentContext(Context);
		ImGuiIO& io = ImGui::GetIO();
		io.DisplaySize = ImVec2(1280.0f, 900.0f);
		io.DeltaTime = 1.0f / 60.0f;
		io.IniFilename = nullptr;
		unsigned char* pixels = nullptr;
		int width = 0;
		int height = 0;
		io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
	}

	~CImGuiFrames ()
	{
		ImGui::DestroyContext(Context);
		ImGui::SetCurrentContext(Previous);
	}

	CImGuiFrames (const CImGuiFrames&) = delete;
	CImGuiFrames& operator= (const CImGuiFrames&) = delete;

	// One frame with the panel's window over Manager; the draw data's vertex count.
	int DrawFrame (ui::CLoadedAssetsPanel& Panel, CStreamableManager* Manager, bool& bOpen)
	{
		return DrawFrame(Panel, Manager, bOpen, [] {});
	}

	// The same; InWindow runs in the panel's window before the panel draws it (to open one of its nodes).
	int DrawFrame (
		ui::CLoadedAssetsPanel& Panel,
		CStreamableManager* Manager,
		bool& bOpen,
		TFunctionRef<void()> InWindow)
	{
		ImGui::NewFrame();
		ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
		ImGui::SetNextWindowSize(ImVec2(1200.0f, 880.0f));
		if (ImGui::Begin(ui::CLoadedAssetsPanel::Name))
		{
			InWindow();
		}
		ImGui::End();
		Panel.Draw(Manager, &bOpen);
		ImGui::Render();
		return ImGui::GetDrawData() != nullptr ? ImGui::GetDrawData()->TotalVtxCount : -1;
	}

private:
	ImGuiContext* Previous = nullptr;
	ImGuiContext* Context = nullptr;
};
#endif
}


TEST(LoadedAssetsPanelTest, TheModelListsEverySlotWithItsTypesCountsBytesVersionRequesterAndSets)
{
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types { test::TypeDescOf<test::STestBlob>() };
	ASSERT_TRUE(types.IsRegistered());
	const reflect::TypeId blobType = test::CScopedTestTypes::Find<test::STestBlob>();
	CStreamableTestWorld world(test::SStreamableWorldDesc { .bProvider = true, .Name = "LoadedAssets" });
	const SAssetId64 alpha = TestId(1u);
	const SAssetId64 beta = TestId(2u);
	const SAssetId64 broken = TestId(3u);
	const SAssetId64 owner = TestId(4u);
	world.AddAsset(alpha, test::STestAssetTypes::BlobIndex, { "alpha" }, EChunkCodec::None, blobType);
	world.AddAsset(beta, test::STestAssetTypes::BlobIndex, { "beta, a longer text" }, EChunkCodec::None, blobType);
	world.AddAsset(broken, test::STestAssetTypes::BlobIndex, { "gamma" }, EChunkCodec::None, blobType);
	world.AddAsset(
		owner, test::STestAssetTypes::ModelIndex, { FString::Format("model hard {}", TestGuid(1u).ToString()) });
	world.Catalog.AddHardDependency(owner, alpha);
	world.Provider.SetFailed(broken, "the test builder refuses it");

	CLoadSet set("Panel set");
	const uint32 requestLine = __LINE__ + 1u;
	world.Handles.push_back(world.Get().Request(std::span<const SAssetId64>(&alpha, 1u)));
	world.Handles.push_back(world.Get().Request(std::span<const SAssetId64>(&owner, 1u)));
	world.Handles.push_back(world.Get().Request(std::span<const SAssetId64>(&broken, 1u)));
	set.Preload(std::span<const SAssetId64>(&beta, 1u));
	ASSERT_TRUE(world.Get().PumpUntil([&]
	{
		return std::all_of(
			world.Handles.begin(), world.Handles.end(),
			[] (const CStreamableHandle& Handle) { return Handle.IsComplete(); })
			&& set.IsComplete();
	}, 10.0));
	world.Pump();

	ui::CLoadedAssetsModel model;
	EXPECT_FALSE(model.HasManager());
	model.Refresh(world.Get());
	ASSERT_TRUE(model.HasManager());
	const HAsset alphaSlot = world.Table.Find(alpha);
	const HAsset betaSlot = world.Table.Find(beta);
	const HAsset brokenSlot = world.Table.Find(broken);
	const HAsset ownerSlot = world.Table.Find(owner);
	EXPECT_EQ(model.GetLiveCount(), 4u);
	ASSERT_EQ(model.GetRowCount(), 4u);
	const std::vector<ui::SLoadedAssetRow> rows = AllRows(model);
	for (uint32 i = 1u; i < rows.size(); ++i)
	{
		EXPECT_LT(rows[i - 1u].Slot.Index, rows[i].Slot.Index) << "slot order by default";
	}

	// The stats are the manager's.
	const SStreamingStats stats = world.Get().GetStats();
	EXPECT_EQ(model.GetStats().SlotsPerState[static_cast<uint32>(EAssetState::Ready)], 3u);
	EXPECT_EQ(model.GetStats().SlotsPerState[static_cast<uint32>(EAssetState::Failed)], 1u);
	EXPECT_EQ(model.GetStats().Requests, stats.Requests);
	EXPECT_EQ(model.GetStats().CpuDataResidentBytes, stats.CpuDataResidentBytes);
	EXPECT_EQ(model.GetStats().PublishedTotal, stats.PublishedTotal);

	// A row is the slot table's.
	const ui::SLoadedAssetRow* a = FindRow(rows, alphaSlot);
	ASSERT_NE(a, nullptr);
	EXPECT_EQ(a->Id, alpha);
	EXPECT_EQ(a->Name, FString::Format("/Project/Test/{:016x}", alpha.Value));
	EXPECT_EQ(a->AssetType, "Test.Blob");
	EXPECT_EQ(a->Type, "Test.RuntimeBlob");
	EXPECT_EQ(a->State, EAssetState::Ready);
	EXPECT_EQ(a->PublicRefs, 1u);
	EXPECT_EQ(a->PrivateRefs, 1u) << "the model's hard reference";
	EXPECT_EQ(a->Pins, 0u);
	EXPECT_EQ(a->Bytes, GetCpuDataPool(world.Get()).GetCharge(alphaSlot));
	EXPECT_GE(a->Bytes, 5u) << "at least its text";
	EXPECT_EQ(a->ContentVersion, 1u);
	EXPECT_TRUE(a->FirstRequester.EndsWith(FString::Format("LoadedAssetsPanelTest.cpp:{}", requestLine).View()))
		<< a->FirstRequester.CStr();
	EXPECT_TRUE(a->Error.IsEmpty());
	EXPECT_FALSE(a->bReload);
	const ui::SLoadedAssetRow* o = FindRow(rows, ownerSlot);
	ASSERT_NE(o, nullptr);
	EXPECT_EQ(o->AssetType, "Test.Model");
	EXPECT_TRUE(o->Type.IsEmpty()) << "the catalog gave it no reflected type";
	EXPECT_EQ(o->PrivateRefs, 0u);
	const ui::SLoadedAssetRow* b = FindRow(rows, brokenSlot);
	ASSERT_NE(b, nullptr);
	EXPECT_EQ(b->State, EAssetState::Failed);
	EXPECT_FALSE(b->Error.IsEmpty());
	EXPECT_EQ(b->Bytes, 0u);

	// The set that holds a slot, with its bytes.
	ASSERT_EQ(model.GetSets().size(), 1u);
	EXPECT_EQ(model.GetSets()[0].Name, "Panel set");
	EXPECT_EQ(model.GetSets()[0].Slots, 1u);
	EXPECT_EQ(model.GetSets()[0].ResidentBytes, set.GetResidentBytes());
	EXPECT_GT(model.GetSets()[0].ResidentBytes, 0u);
	EXPECT_TRUE(model.GetSyncLoadLocations().empty());

	// Sync loads outside a loading phase: each counted, each location listed once, in order.
	const uint32 repeatedLine = __LINE__ + 3u;
	for (uint32 i = 0u; i < 2u; ++i)
	{
		(void)world.Get().LoadNowSlot(beta);   // one location, twice
	}
	const uint32 laterLine = __LINE__ + 1u;
	(void)world.Get().LoadNowSlot(alpha);
	model.Refresh(world.Get());
	EXPECT_EQ(model.GetStats().SyncLoadsInGameplay, 3u);
	ASSERT_EQ(model.GetSyncLoadLocations().size(), 2u);
	EXPECT_TRUE(
		model.GetSyncLoadLocations()[0].EndsWith(FString::Format("LoadedAssetsPanelTest.cpp:{}", repeatedLine).View()))
		<< model.GetSyncLoadLocations()[0].CStr();
	EXPECT_TRUE(
		model.GetSyncLoadLocations()[1].EndsWith(FString::Format("LoadedAssetsPanelTest.cpp:{}", laterLine).View()))
		<< model.GetSyncLoadLocations()[1].CStr();
	EXPECT_EQ(model.GetLiveCount(), 4u) << "loading what is loaded makes no slot";

	// The filter and the sort.
	model.SetFilter("", true);
	model.Refresh(world.Get());
	ASSERT_EQ(model.GetRowCount(), 1u);
	EXPECT_EQ(model.GetRowSlot(0u), brokenSlot);
	model.SetFilter(FString::Format("{:016X}", beta.Value).View(), false);
	model.Refresh(world.Get());
	ASSERT_EQ(model.GetRowCount(), 1u) << "the name filter ignores case";
	EXPECT_EQ(model.GetRowSlot(0u), betaSlot);
	model.SetFilter("", false);
	model.SetSort(ui::ELoadedAssetsSort::Bytes, true);
	model.Refresh(world.Get());
	ASSERT_EQ(model.GetRowCount(), 4u);
	for (uint32 i = 1u; i < model.GetRowCount(); ++i)
	{
		EXPECT_GE(model.DescribeRow(i - 1u).Bytes, model.DescribeRow(i).Bytes) << i;
	}
	EXPECT_EQ(model.GetRowSlot(0u), ownerSlot) << "the longest text (the model's 43 bytes) is charged most";
	model.SetSort(ui::ELoadedAssetsSort::State, false);
	model.Refresh(world.Get());
	EXPECT_EQ(model.GetRowSlot(3u), brokenSlot) << "Failed sorts after Ready";
	model.SetSort(ui::ELoadedAssetsSort::Name, true);
	model.Refresh(world.Get());
	for (uint32 i = 1u; i < model.GetRowCount(); ++i)
	{
		EXPECT_GE(model.DescribeRow(i - 1u).Name.Compare(model.DescribeRow(i).Name.View()), 0) << i;
	}

	// The selection's residency is the manager's explanation.
	model.Select(alphaSlot);
	FString expected;
	world.Get().ExplainResidency(alpha, expected);
	EXPECT_EQ(model.ExplainSelection(), expected);
	EXPECT_TRUE(model.ExplainSelection().Contains("public 1")) << model.ExplainSelection().CStr();

	// "Dump loaded" is the manager's DumpLoaded.
	FString dump;
	world.Get().DumpLoaded(dump);
	EXPECT_EQ(model.DumpLoaded(), dump);
	EXPECT_TRUE(dump.Contains(a->Name.View()));
}

TEST(LoadedAssetsPanelTest, TheRequestsShowTheirPrimaryAssetsBundlesAndWhatTheseMadeOfThem)
{
	CStreamableTestWorld world(test::SStreamableWorldDesc { .Mode = test::CFakeIoBackend::EMode::ManualStep });
	CAssetManager manager(SAssetManagerDesc { .Catalog = &world.Catalog, .Streamable = &world.Get() });
	for (uint32 i = 1u; i <= 5u; ++i)
	{
		world.AddAsset(TestId(i), test::STestAssetTypes::BlobIndex, { FString::Format("asset {}", i) });
	}
	world.Catalog.AddPrimary("PanelTest.Weapon", "Rifle", TestId(1u));
	world.Catalog.SetBundle(TestId(1u), "UI", { TestId(2u) });
	world.Catalog.SetBundle(TestId(1u), "World", { TestId(3u) });
	const auto finish = [&] (const CStreamableHandle& Handle)
	{
		return world.Get().PumpUntil([&]
		{
			world.Fake.CompleteAll();
			return Handle.IsComplete();
		}, 10.0);
	};

	const uint32 rifleLine = __LINE__ + 1u;
	CStreamableHandle rifle = manager.LoadPrimary(TestId(1u), { "UI" });
	ASSERT_TRUE(finish(rifle));
	CStreamableHandle plain = world.Get().Request(std::vector<SAssetId64> { TestId(4u) }, ELoadPriority::High);
	CLoadSet set("Panel requests");
	set.Preload(std::vector<SAssetId64> { TestId(5u) });
	manager.ChangeBundles(rifle, { "World" }, { "UI" });   // a new place in the issue order: the last one

	ui::CLoadedAssetsModel model;
	model.Refresh(world.Get());
	ASSERT_EQ(model.GetRequestCount(), 3u);
	const ui::SLoadedAssetRequest first = model.DescribeRequest(0u);
	EXPECT_TRUE(first.Roots.empty()) << "a request for plain assets";
	EXPECT_EQ(first.Assets, 1u);
	EXPECT_EQ(first.Priority, ELoadPriority::High);
	EXPECT_EQ(first.State, "loading (0%)");
	EXPECT_EQ(model.DescribeRequest(1u).Set, "Panel requests");
	const ui::SLoadedAssetRequest changed = model.DescribeRequest(2u);
	EXPECT_GT(changed.Sequence, first.Sequence);
	EXPECT_EQ(changed.Roots, (std::vector<FString> { "PanelTest.Weapon:Rifle" }));
	EXPECT_EQ(changed.Bundles, (std::vector<FString> { "World" }));
	EXPECT_EQ(changed.Assets, 2u);
	EXPECT_EQ(changed.Leaving, 1u);
	EXPECT_TRUE(changed.Requester.EndsWith(FString::Format("LoadedAssetsPanelTest.cpp:{}", rifleLine).View()))
		<< changed.Requester.CStr();

	const std::vector<ui::SLoadedAssetRequestEntry> entries = model.DescribeRequestEntries(2u);
	ASSERT_EQ(entries.size(), 3u);
	EXPECT_EQ(entries[0].Slot, world.Table.Find(TestId(1u)));
	EXPECT_EQ(entries[0].Origin, "the primary asset PanelTest.Weapon:Rifle");
	EXPECT_EQ(entries[0].State, EAssetState::Ready);
	EXPECT_EQ(entries[1].Slot, world.Table.Find(TestId(3u)));
	EXPECT_EQ(entries[1].Name, FString::Format("/Project/Test/{:016x}", TestId(3u).Value));
	EXPECT_EQ(entries[1].Origin, "bundle World of PanelTest.Weapon:Rifle");
	EXPECT_NE(entries[1].State, EAssetState::Ready);
	EXPECT_FALSE(entries[1].bLeaving);
	EXPECT_EQ(entries[2].Slot, world.Table.Find(TestId(2u)));
	EXPECT_TRUE(entries[2].bLeaving);

#if !defined(FRT_HEADLESS)
	{
		// The section and the request's own node open, as a user opens them; the node is still that request's when an earlier one
		// has gone from the list.
		CImGuiFrames frames;
		ui::CLoadedAssetsPanel panel;
		bool bOpen = true;
		const int closed = frames.DrawFrame(panel, &world.Get(), bOpen);
		(void)frames.DrawFrame(
			panel, &world.Get(), bOpen, [] { ImGui::GetStateStorage()->SetInt(ImGui::GetID("Requests"), 1); });
		(void)frames.DrawFrame(panel, &world.Get(), bOpen, [&changed]
		{
			if (ImGui::BeginChild("##requests"))
			{
				ImGui::PushID(static_cast<int>(changed.Key));
				ImGui::GetStateStorage()->SetInt(ImGui::GetID("##request"), 1);
				ImGui::PopID();
			}
			ImGui::EndChild();
		});
		const int opened = frames.DrawFrame(panel, &world.Get(), bOpen);
		EXPECT_GT(opened, closed) << "the requests and one's assets are drawn";

		plain.Release();
		(void)frames.DrawFrame(panel, &world.Get(), bOpen);
		const int still = frames.DrawFrame(panel, &world.Get(), bOpen);
		CImGuiFrames otherFrames;
		ui::CLoadedAssetsPanel other;   // the same window with every node closed
		(void)otherFrames.DrawFrame(other, &world.Get(), bOpen);
		(void)otherFrames.DrawFrame(
			other, &world.Get(), bOpen, [] { ImGui::GetStateStorage()->SetInt(ImGui::GetID("Requests"), 1); });
		(void)otherFrames.DrawFrame(other, &world.Get(), bOpen);
		const int withoutAssets = otherFrames.DrawFrame(other, &world.Get(), bOpen);
		EXPECT_GT(still, withoutAssets) << "its assets are listed though it is the second request now";
	}
#endif
	plain.Release();
	model.Refresh(world.Get());
	ASSERT_EQ(model.GetRequestCount(), 2u);
	EXPECT_NE(changed.Key, 0u);
	EXPECT_EQ(model.DescribeRequest(1u).Key, changed.Key);
	EXPECT_NE(model.DescribeRequest(0u).Key, changed.Key);

	ASSERT_TRUE(finish(rifle));
	model.Refresh(world.Get());
	EXPECT_EQ(model.DescribeRequest(1u).State, "complete");
	EXPECT_EQ(model.DescribeRequest(1u).Leaving, 0u);
	rifle.Release();
	EXPECT_EQ(model.DescribeRequest(1u).Sequence, 0u) << "released since: nothing of it is read";
	EXPECT_TRUE(model.DescribeRequestEntries(1u).empty());
	model.Refresh(world.Get());
	EXPECT_EQ(model.GetRequestCount(), 1u);
}

TEST(LoadedAssetsPanelTest, RetryIsOfferedOnAFailedSlotWithABuildProviderAndLeavesNoRequestOpen)
{
	FRT_TEST_MEMORY_POOL();
	CStreamableTestWorld world(test::SStreamableWorldDesc { .bProvider = true, .Name = "LoadedAssetsRetry" });
	const SAssetId64 broken = TestId(7u);
	const SAssetId64 fine = TestId(8u);
	const SAssetId64 undecodable = TestId(10u);
	world.AddAsset(broken, test::STestAssetTypes::BlobIndex, { "repaired" });
	world.AddAsset(fine, test::STestAssetTypes::BlobIndex, { "fine" });
	world.AddAsset(undecodable, test::STestAssetTypes::BlobIndex, { "fail-decode: the decoder refuses it" });
	world.Provider.SetFailed(broken, "the test builder refuses it");
	world.Handles.push_back(world.Get().Request(std::span<const SAssetId64>(&broken, 1u)));
	world.Handles.push_back(world.Get().Request(std::span<const SAssetId64>(&fine, 1u)));
	world.Handles.push_back(world.Get().Request(std::span<const SAssetId64>(&undecodable, 1u)));
	ASSERT_TRUE(world.Get().PumpUntil([&]
	{
		return std::all_of(
			world.Handles.begin(), world.Handles.end(),
			[] (const CStreamableHandle& Handle) { return Handle.IsComplete(); });
	}, 10.0));
	world.Pump();
	const HAsset brokenSlot = world.Table.Find(broken);
	const HAsset fineSlot = world.Table.Find(fine);
	const HAsset undecodableSlot = world.Table.Find(undecodable);
	ASSERT_EQ(world.StateOf(brokenSlot), EAssetState::Failed);
	ASSERT_EQ(world.StateOf(undecodableSlot), EAssetState::Failed);
	const uint32 openBefore = world.Get().GetStats().Requests;

	ui::CLoadedAssetsModel model;
	EXPECT_FALSE(model.CanRetry(brokenSlot)) << "no manager read yet";
	model.Refresh(world.Get());
	EXPECT_TRUE(model.CanRetry(brokenSlot));
	EXPECT_FALSE(model.CanRetry(fineSlot)) << "only a Failed slot";
	EXPECT_EQ(model.Retry(fineSlot), EAssetState::Ready) << "a slot that did not fail is left alone";
	EXPECT_FALSE(model.CanRetry(undecodableSlot)) << "a decode failure loads again only after its asset changes";
	EXPECT_EQ(model.Retry(undecodableSlot), EAssetState::Failed) << "and is left alone";
	EXPECT_EQ(world.Provider.Retries, 0u);

	EXPECT_EQ(model.Retry(brokenSlot), EAssetState::Ready);
	EXPECT_EQ(world.Provider.Retries, 1u);
	EXPECT_EQ(world.TextOf(brokenSlot), "repaired");
	EXPECT_EQ(world.Get().GetStats().Requests, openBefore) << "the window holds no request";
	EXPECT_EQ(world.Get().GetStats().SyncLoadsInGameplay, 0u) << "the wait ran inside a loading phase";
	model.Refresh(world.Get());
	EXPECT_FALSE(model.CanRetry(brokenSlot));
}

TEST(LoadedAssetsPanelTest, ARetryThatTimesOutStopsALoadNothingElseHoldsAndLeavesAHeldOneLoading)
{
	FRT_TEST_MEMORY_POOL();
	CStreamableTestWorld world(test::SStreamableWorldDesc { .bProvider = true, .Name = "LoadedAssetsRetryTimeout" });
	const SAssetId64 loose = TestId(41u);   // nothing holds it once its request went
	const SAssetId64 held = TestId(42u);    // a handle of the test's keeps it
	world.AddAsset(loose, test::STestAssetTypes::BlobIndex, { "loose" });
	world.AddAsset(held, test::STestAssetTypes::BlobIndex, { "held" });
	world.Provider.SetFailed(loose, "the test builder refuses it");
	world.Provider.SetFailed(held, "the test builder refuses it");
	world.Handles.push_back(world.Get().Request(std::span<const SAssetId64>(&loose, 1u)));
	world.Handles.push_back(world.Get().Request(std::span<const SAssetId64>(&held, 1u)));
	ASSERT_TRUE(
		world.Get().PumpUntil([&] { return world.Handles[0].IsComplete() && world.Handles[1].IsComplete(); }, 10.0));
	world.Handles.erase(world.Handles.begin());   // the loose one's request goes: its Failed slot stays, held by nothing
	world.Pump();
	const HAsset looseSlot = world.Table.Find(loose);
	const HAsset heldSlot = world.Table.Find(held);
	ASSERT_EQ(world.StateOf(looseSlot), EAssetState::Failed);
	ASSERT_EQ(world.StateOf(heldSlot), EAssetState::Failed);
	// Both builds now take longer than the window waits.
	world.Provider.SetBuilding(loose, test::CFakeBuildProvider::Held);
	world.Provider.SetBuilding(held, test::CFakeBuildProvider::Held);
	const uint32 openBefore = world.Get().GetStats().Requests;

	ui::CLoadedAssetsModel model;
	model.Refresh(world.Get());
	ASSERT_TRUE(model.CanRetry(looseSlot));
	ASSERT_TRUE(model.CanRetry(heldSlot));
	constexpr double TimeoutSeconds = 0.05;
	EXPECT_EQ(model.Retry(looseSlot, TimeoutSeconds), EAssetState::Registered)
		<< "nothing else held it: its load stopped";
	EXPECT_FALSE(world.Table.IsLive(looseSlot));
	const EAssetState heldState = model.Retry(heldSlot, TimeoutSeconds);
	EXPECT_EQ(heldState, EAssetState::Building) << ui::GetAssetStateName(heldState).CStr();
	EXPECT_EQ(world.Get().GetStats().Requests, openBefore) << "the window holds no request";
	EXPECT_EQ(world.Get().GetStats().SyncLoadsInGameplay, 0u) << "the waits ran inside loading phases";
	model.Refresh(world.Get());
	EXPECT_EQ(model.GetLiveCount(), 1u);
	EXPECT_FALSE(model.CanRetry(heldSlot)) << "it is loading, not Failed";

	// The held one finishes once its build does.
	world.Provider.Finish(held);
	ASSERT_TRUE(world.Get().PumpUntil([&] { return world.StateOf(heldSlot) == EAssetState::Ready; }, 10.0));
	EXPECT_EQ(world.TextOf(heldSlot), "held");
}

TEST(LoadedAssetsPanelTest, WithoutABuildProviderNoSlotOffersRetry)
{
	FRT_TEST_MEMORY_POOL();
	CStreamableTestWorld world(test::SStreamableWorldDesc { .Name = "LoadedAssetsCooked" });
	const SAssetId64 bad = TestId(9u);
	world.AddAsset(bad, test::STestAssetTypes::BlobIndex, { "fail-decode: the decoder refuses it" });
	world.Handles.push_back(world.Get().Request(std::span<const SAssetId64>(&bad, 1u)));
	ASSERT_TRUE(world.Get().PumpUntil([&] { return world.Handles[0].IsComplete(); }, 10.0));
	const HAsset slot = world.Table.Find(bad);
	ASSERT_EQ(world.StateOf(slot), EAssetState::Failed);
	ui::CLoadedAssetsModel model;
	model.Refresh(world.Get());
	EXPECT_FALSE(model.CanRetry(slot));
	EXPECT_EQ(model.Retry(slot), EAssetState::Failed);
}

TEST(LoadedAssetsPanelTest, AManagerThatWentIsNotReadAgainAndASelectionDoesNotCarryOverToTheNextManager)
{
	FRT_TEST_MEMORY_POOL();
	ui::CLoadedAssetsModel model;
	HAsset firstSlot;
	{
		CStreamableTestWorld world(test::SStreamableWorldDesc { .bProvider = true, .Name = "LoadedAssetsFirst" });
		const SAssetId64 broken = TestId(31u);
		world.AddAsset(broken, test::STestAssetTypes::BlobIndex, { "first" });
		world.Provider.SetFailed(broken, "the test builder refuses it");
		world.Handles.push_back(world.Get().Request(std::span<const SAssetId64>(&broken, 1u)));
		ASSERT_TRUE(world.Get().PumpUntil([&] { return world.Handles[0].IsComplete(); }, 10.0));
		firstSlot = world.Table.Find(broken);
		model.Select(firstSlot);
		model.Refresh(world.Get());
		ASSERT_TRUE(model.HasManager());
		ASSERT_EQ(model.GetSelection(), firstSlot);
		ASSERT_EQ(model.GetRowCount(), 1u);
		ASSERT_TRUE(model.CanRetry(firstSlot));
	}

	// Its manager went with no Refresh since (the window closed or collapsed while the stage ended): nothing reads it.
	EXPECT_FALSE(model.HasManager());
	EXPECT_FALSE(model.DescribeSlot(firstSlot).Slot.IsValid());
	EXPECT_FALSE(model.DescribeRow(0u).Slot.IsValid()) << "the last Refresh's rows name nothing now";
	EXPECT_TRUE(model.ExplainSelection().IsEmpty());
	EXPECT_FALSE(model.CanRetry(firstSlot));
	EXPECT_EQ(model.Retry(firstSlot), EAssetState::Registered);
	EXPECT_TRUE(model.DumpLoaded().IsEmpty());

	// The next manager's table hands out handles of its own, the first one most likely equal to the first table's (and its
	// manager may sit where the first one did): the old selection is not this manager's.
	CStreamableTestWorld world(test::SStreamableWorldDesc { .bProvider = true, .Name = "LoadedAssetsSecond" });
	const SAssetId64 other = TestId(32u);
	world.AddAsset(other, test::STestAssetTypes::BlobIndex, { "second" });
	world.Handles.push_back(world.Get().Request(std::span<const SAssetId64>(&other, 1u)));
	ASSERT_TRUE(world.Get().PumpUntil([&] { return world.Handles[0].IsComplete(); }, 10.0));
	const HAsset secondSlot = world.Table.Find(other);
	std::printf(
		"[loaded assets] first slot %u/%u, second slot %u/%u\n", firstSlot.Index, firstSlot.Generation,
		secondSlot.Index, secondSlot.Generation);
	model.Refresh(world.Get());
	EXPECT_TRUE(model.HasManager());
	EXPECT_FALSE(model.GetSelection().IsValid()) << "a selection never carries over to another manager";
	ASSERT_EQ(model.GetRowCount(), 1u);
	EXPECT_EQ(model.DescribeRow(0u).Id, other);
	EXPECT_FALSE(model.CanRetry(secondSlot));
}

TEST(LoadedAssetsPanelTest, ThePayloadViewShowsADataAssetsFieldsATablesRowAndNamesAPlaceholder)
{
	FRT_TEST_MEMORY_POOL();
	const test::datatypes::STypes types;
	ASSERT_TRUE(types.Scope.IsRegistered());
	CStreamableTestWorld world(test::SStreamableWorldDesc { .bProvider = true, .Name = "LoadedAssetsPayload" });
	// Core's data types beside the test family, as in a stage's registry.
	const EAssetTypeIndex dataAsset = world.Types.Registry.Register(GetDataAssetType().GetInfo());
	const EAssetTypeIndex dataTable = world.Types.Registry.Register(GetDataTableType().GetInfo());
	const EAssetTypeIndex inputAction = world.Types.Registry.Register(GetInputActionType().GetInfo());
	ASSERT_TRUE(
		world.Types.Registry.IsValid(dataAsset) && world.Types.Registry.IsValid(dataTable)
		&& world.Types.Registry.IsValid(inputAction));
	ASSERT_NE(dataAsset, EAssetTypeIndex::DataAsset)
		<< "this manager's registry has indices of its own, so the view may not ask the process-wide one";

	const auto build = [] (const IAssetBuilder& Builder, test::datatypes::CFakeBuildContext& Context)
	{
		const std::optional<std::vector<uint8>> header = test::datatypes::BuildHeader(Builder, Context);
		EXPECT_TRUE(header.has_value()) << Context.Describe().CStr();
		return header
			? FString(FStringView(reinterpret_cast<const char*>(header->data()), static_cast<uint32>(header->size())))
			: FString();
	};
	const SAssetId64 simple = TestId(21u);
	test::datatypes::CFakeBuildContext simpleContext(
		"$type: H6Test.Simple\nValue: 3\nText: Текст\n", "/Project/Panel/Simple.frt", TestGuid(21u), types.Simple);
	world.AddAsset(simple, dataAsset, { build(GetDataAssetBuilder(), simpleContext) }, EChunkCodec::None, types.Simple);
	const SAssetId64 waiting = TestId(22u);
	test::datatypes::CFakeBuildContext waitingContext(
		"$type: H6Test.Simple\nValue: 5\n", "/Project/Panel/Waiting.frt", TestGuid(22u), types.Simple);
	world.AddAsset(
		waiting, dataAsset, { build(GetDataAssetBuilder(), waitingContext) }, EChunkCodec::None, types.Simple);
	world.Provider.SetBuilding(waiting, test::CFakeBuildProvider::Held);
	const SAssetId64 table = TestId(23u);
	const reflect::TypeId tableType = reflect::core_types::Get().DataTable;
	test::datatypes::CFakeBuildContext tableContext(
		"$type: frt.DataTable\n$rowType: H6Test.PodRow\nRows:\n  Heavy: { Damage: 40 }\n  Light: { Damage: 12 }\n",
		"/Project/Panel/Ammo.frt", TestGuid(23u), tableType, types.PodRow);
	world.AddAsset(table, dataTable, { build(GetDataTableBuilder(), tableContext) }, EChunkCodec::None, tableType);
	world.Catalog.Add(table, dataTable, tableType, "/Project/Panel/Ammo.frt", types.PodRow);
	const SAssetId64 blob = TestId(24u);
	world.AddAsset(blob, test::STestAssetTypes::BlobIndex, { "a test blob" });
	const SAssetId64 action = TestId(25u);
	const reflect::TypeId actionType = reflect::core_types::Get().InputAction;
	test::datatypes::CFakeBuildContext actionContext(
		"$type: frt.InputAction\n$version: 2\nKind: Axis\n", "/Project/Panel/IA_Fly.frt", TestGuid(25u), actionType);
	world.AddAsset(action, inputAction, { build(GetDataAssetBuilder(), actionContext) }, EChunkCodec::None, actionType);

	const SAssetId64 loaded[] = { simple, table, blob, action };
	world.Handles.push_back(world.Get().Request(loaded));
	world.Handles.push_back(world.Get().Request(std::span<const SAssetId64>(&waiting, 1u)));
	ASSERT_TRUE(world.Get().PumpUntil([&] { return world.Handles[0].IsComplete(); }, 10.0));
	ASSERT_FALSE(world.Handles[0].HasFailures());
	world.Pump();
	ASSERT_FALSE(world.Handles[1].IsComplete()) << "its build is held";

	ui::CLoadedAssetsModel model;
	std::vector<ui::SLoadedAssetField> fields;
	model.Select(world.Table.Find(simple));
	model.Refresh(world.Get());
#if FRT_WITH_EDITOR_DATA
	EXPECT_EQ(model.GetPayloadNote(), FStringView("H6Test.Simple"));
	ASSERT_TRUE(model.DescribePayload(fields));
	EXPECT_EQ(Fields(fields), "Value=3;Text=Текст;Scale=1;");

	// An input action is a data asset under an asset type of its own.
	model.Select(world.Table.Find(action));
	model.Refresh(world.Get());
	EXPECT_EQ(model.GetPayloadNote(), FStringView("frt.InputAction"));
	ASSERT_TRUE(model.DescribePayload(fields));
	EXPECT_TRUE(Fields(fields).Contains("Kind=Axis;")) << Fields(fields).CStr();

	// A loading slot serves its type's default instance, and the view says it is a placeholder.
	model.Select(world.Table.Find(waiting));
	model.Refresh(world.Get());
	EXPECT_TRUE(model.GetPayloadNote().StartsWith("placeholder (")) << FString(model.GetPayloadNote()).CStr();
	ASSERT_TRUE(model.DescribePayload(fields));
	EXPECT_EQ(Fields(fields), "Value=7;Text=;Scale=1;") << "H6Test.Simple's C++ default";

	// A table's view is its selected row, clamped to its rows.
	model.Select(world.Table.Find(table));
	model.Refresh(world.Get());
	EXPECT_EQ(model.GetPayloadNote(), FStringView("row 1 of 2: Heavy (H6Test.PodRow)"));
	ASSERT_TRUE(model.DescribePayload(fields));
	EXPECT_TRUE(Fields(fields).Contains("Damage=40;")) << Fields(fields).CStr();
	model.SelectRow(9u);
	model.Refresh(world.Get());
	EXPECT_EQ(model.GetSelectedRow(), 1u);
	EXPECT_EQ(model.GetPayloadNote(), FStringView("row 2 of 2: Light (H6Test.PodRow)"));
	ASSERT_TRUE(model.DescribePayload(fields));
	EXPECT_TRUE(Fields(fields).Contains("Damage=12;")) << Fields(fields).CStr();

	// A payload the window has no view for.
	model.Select(world.Table.Find(blob));
	model.Refresh(world.Get());
	EXPECT_EQ(model.GetPayloadNote(), FStringView("no payload view for Test.Blob"));
	EXPECT_FALSE(model.DescribePayload(fields));
#else
	EXPECT_EQ(model.GetPayloadAccess(), nullptr);
	EXPECT_FALSE(model.DescribePayload(fields));
	EXPECT_EQ(model.GetPayloadNote(), FStringView("payloads are shown where editor data is compiled"));
#endif

	// The selection goes with its slot: released, cached, evicted.
	const HAsset blobSlot = world.Table.Find(blob);
	model.Select(blobSlot);
	world.Provider.Finish(waiting);
	world.Handles.clear();
	world.Pump();
	ASSERT_EQ(world.StateOf(blobSlot), EAssetState::Cached);
	(void)GetCpuDataPool(world.Get()).Trim(~0ull, ETrimReason::Shutdown);
	ASSERT_FALSE(world.Table.IsLive(blobSlot));
	model.Refresh(world.Get());
	EXPECT_FALSE(model.GetSelection().IsValid());
	EXPECT_TRUE(model.GetPayloadNote().IsEmpty());
	EXPECT_EQ(model.GetPayloadAccess(), nullptr);
}

// M9a decisions 4, 33: a material slot's view is its payload (the SMaterial the material type finalized), shown as the
// authored descriptor - every field, each texture its id as the catalog names it - with its name and the slot's
// ContentVersion; a slot still loading shows its placeholder (the note says so), and once it loads, its fields.
TEST(LoadedAssetsPanelTest, AMaterialSlotShowsItsPayloadsFieldsAndItsContentVersion)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the Material builder is dev-only (Release builds no material) and Release has no payload view";
#else
	FRT_TEST_MEMORY_POOL();
	CStreamableTestWorld world(test::SStreamableWorldDesc { .bProvider = true, .Name = "LoadedAssetsMaterial" });
	const EAssetTypeIndex materialType = world.Types.Registry.Register(GetMaterialAssetType().GetInfo());
	ASSERT_TRUE(world.Types.Registry.IsValid(materialType));
	const reflect::TypeId dataType = reflect::core_types::Get().Material;

	const auto build = [&] (FStringView Body, FStringView Path, uint32 N)
	{
		test::datatypes::CFakeBuildContext context(
			FString::Format("$type: frt.Material\n$version: 4\n{}", Body).View(), Path, TestGuid(N), dataType);
		const std::optional<std::vector<uint8>> header = test::datatypes::BuildHeader(GetMaterialBuilder(), context);
		EXPECT_TRUE(header.has_value()) << context.Describe().CStr();
		return header
			? FString(FStringView(reinterpret_cast<const char*>(header->data()), static_cast<uint32>(header->size())))
			: FString();
	};
	const SAssetId64 texture = TestId(51u);
	world.Catalog.Add(texture, test::STestAssetTypes::BlobIndex, reflect::InvalidTypeId, "/Project/Panel/Камінь.png");
	const SAssetId64 rock = TestId(52u);
	world.AddAsset(
		rock, materialType,
		{
			build(
				FString::Format(
					"albedo: {{ texture: {{ $asset: {}, path: /Project/Panel/Камінь.png }} }}\n"
					"roughness: 0.25\nalpha: {{ mode: mask }}\n",
					TestGuid(51u).ToString()).View(),
				"/Project/Panel/Rock.frt", 52u)
		},
		EChunkCodec::None, dataType);
	world.Catalog.Add(rock, materialType, dataType, "/Project/Panel/Rock.frt");
	const SAssetId64 waiting = TestId(53u);
	world.AddAsset(
		waiting, materialType, { build("metallic: 1\n", "/Project/Panel/Waiting.frt", 53u) }, EChunkCodec::None,
		dataType);
	world.Catalog.Add(waiting, materialType, dataType, "/Project/Panel/Waiting.frt");
	world.Provider.SetBuilding(waiting, test::CFakeBuildProvider::Held);

	world.Handles.push_back(world.Get().Request(std::span<const SAssetId64>(&rock, 1u)));
	world.Handles.push_back(world.Get().Request(std::span<const SAssetId64>(&waiting, 1u)));
	ASSERT_TRUE(world.Get().PumpUntil([&] { return world.Handles[0].IsComplete(); }, 10.0));
	ASSERT_FALSE(world.Handles[0].HasFailures());
	world.Pump();
	ASSERT_FALSE(world.Handles[1].IsComplete()) << "its build is held";
	const HAsset rockSlot = world.Table.Find(rock);
	const HAsset waitingSlot = world.Table.Find(waiting);
	ASSERT_EQ(world.StateOf(rockSlot), EAssetState::Ready);

	// The view is the slot's payload: its name, the slot's ContentVersion, every field (the decided ones and SMaterial{}'s).
	const auto* const rockPayload = static_cast<const graphics::SMaterial*>(world.Table.GetPayload(rockSlot));
	ASSERT_NE(rockPayload, nullptr);
	EXPECT_EQ(rockPayload->Roughness, 0.25f);
	EXPECT_EQ(rockPayload->BaseColorTexture.Id, texture) << "a decided texture is its id";
	ui::CLoadedAssetsModel model;
	std::vector<ui::SLoadedAssetField> fields;
	model.Select(rockSlot);
	model.Refresh(world.Get());
	EXPECT_EQ(model.DescribeSlot(rockSlot).AssetType, "frt.Material");
	// M9a (piece V9): then its textures by id and mount path, and the leaves its payload holds away from SMaterial's defaults.
	EXPECT_EQ(
		FString(model.GetPayloadNote()),
		FString::Format(
			"frt.Material: payload '{}' at content version {}\ntextures: albedo.texture {:016x} "
			"/Project/Panel/Камінь.png\nleaves away from SMaterial's defaults (0100a; the present mask is not kept past Decode): albedo.texture, roughness, "
			"alpha.mode",
			rockPayload->Name, world.Table.GetContentVersion(rockSlot), texture.Value));
	ASSERT_EQ(model.GetPayloadLinks().size(), 1u) << "its texture, linked";
	EXPECT_EQ(model.GetPayloadLinks()[0].Role, "albedo.texture");
	EXPECT_EQ(model.GetPayloadLinks()[0].Id, texture);
	EXPECT_FALSE(model.GetPayloadLinks()[0].Slot.IsValid()) << "a texture no claim requested has no slot";
	ASSERT_TRUE(model.DescribePayload(fields));
	const FString text = Fields(fields);
	std::printf("[loaded assets] material fields: %s\n", text.CStr());
	EXPECT_TRUE(text.Contains("roughness=0.25;")) << text.CStr();
	EXPECT_TRUE(text.Contains("metallic=0;")) << text.CStr();
	EXPECT_TRUE(text.Contains("alpha={ mode: mask, cutoff: 0.5 };")) << text.CStr();
	EXPECT_TRUE(text.Contains("/Project/Panel/Камінь.png")) << "the texture as the catalog names it: " << text.CStr();

	// The texture renamed (its record's mount path moved) while the material stays selected, the material's payload untouched: the
	// note and the link name it as the catalog does now (piece V9's refix: a link's name is read again at every Refresh).
	const FString renamedNote =
		FString(model.GetPayloadNote()).Replace("/Project/Panel/Камінь.png", "/Project/Panel/Moved.png");
	world.Catalog.Add(texture, test::STestAssetTypes::BlobIndex, reflect::InvalidTypeId, "/Project/Panel/Moved.png");
	model.Refresh(world.Get());
	EXPECT_EQ(FString(model.GetPayloadNote()), renamedNote);
	ASSERT_EQ(model.GetPayloadLinks().size(), 1u);
	EXPECT_EQ(model.GetPayloadLinks()[0].Name, "/Project/Panel/Moved.png");
	world.Catalog.Add(texture, test::STestAssetTypes::BlobIndex, reflect::InvalidTypeId, "/Project/Panel/Камінь.png");
	model.Refresh(world.Get());
	EXPECT_EQ(model.GetPayloadLinks()[0].Name, "/Project/Panel/Камінь.png");

	// A material still building: its slot serves the placeholder, which the note says, with the placeholder's fields.
	model.Select(waitingSlot);
	model.Refresh(world.Get());
	EXPECT_TRUE(FString(model.GetPayloadNote()).StartsWith(FString::Format(
		"handles get the placeholder ({}); frt.Material: payload ",
		ui::GetAssetStateName(world.StateOf(waitingSlot))).View()))
		<< FString(model.GetPayloadNote()).CStr();

	// Once it loads, its fields show.
	world.Provider.Finish(waiting);
	ASSERT_TRUE(world.Get().PumpUntil([&] { return world.Handles[1].IsComplete(); }, 10.0));
	ASSERT_EQ(world.StateOf(waitingSlot), EAssetState::Ready);
	model.Refresh(world.Get());
	const auto* const waitingPayload = static_cast<const graphics::SMaterial*>(world.Table.GetPayload(waitingSlot));
	ASSERT_NE(waitingPayload, nullptr);
	EXPECT_EQ(
		FString(model.GetPayloadNote()),
		FString::Format(
			"frt.Material: payload '{}' at content version {}\ntextures: none\nleaves away from "
			"SMaterial's defaults (00004; the present mask is not kept past Decode): metallic",
			waitingPayload->Name, world.Table.GetContentVersion(waitingSlot)));
	EXPECT_TRUE(model.GetPayloadLinks().empty());
	ASSERT_TRUE(model.DescribePayload(fields));
	EXPECT_TRUE(Fields(fields).Contains("metallic=1;")) << Fields(fields).CStr();
	EXPECT_EQ(waitingPayload->Metallic, 1.0f);

#if !defined(FRT_HEADLESS)
	// The window draws a material's view (its fields read-only through DrawReflectedObject), frame after frame.
	CImGuiFrames frames;
	ui::CLoadedAssetsPanel panel;
	bool bOpen = true;
	panel.GetModel().Select(rockSlot);
	for (uint32 frame = 0u; frame < 2u; ++frame)
	{
		EXPECT_GT(frames.DrawFrame(panel, &world.Get(), bOpen), 0) << frame;
	}
	EXPECT_TRUE(panel.GetModel().GetPayloadNote().StartsWith("frt.Material: payload "))
		<< FString(panel.GetModel().GetPayloadNote()).CStr();
	EXPECT_NE(panel.GetModel().GetPayloadAccess(), nullptr);
#endif
#endif
}

TEST(LoadedAssetsPanelTest, TheWindowDrawsWithAndWithoutAManagerAndHoldsNothingAfterwards)
{
#if defined(FRT_HEADLESS)
	GTEST_SKIP() << "Headless builds have no ImGui";
#else
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types { test::TypeDescOf<test::STestBlob>() };
	ASSERT_TRUE(types.IsRegistered());
	const reflect::TypeId blobType = test::CScopedTestTypes::Find<test::STestBlob>();
	CImGuiFrames frames;
	ui::CLoadedAssetsPanel panel;
	bool bOpen = true;

	// No manager: one line says so.
	EXPECT_GT(frames.DrawFrame(panel, nullptr, bOpen), 0);
	EXPECT_FALSE(panel.GetModel().HasManager());

	uint32 openRequests = 0u;
	{
		CStreamableTestWorld world(test::SStreamableWorldDesc { .bProvider = true, .Name = "LoadedAssetsDraw" });
		std::vector<SAssetId64> ids;
		for (uint32 i = 0u; i < 300u; ++i)
		{
			ids.push_back(TestId(100u + i));
			world.AddAsset(
				ids.back(), test::STestAssetTypes::BlobIndex, { FString::Format("blob {}", i) }, EChunkCodec::None,
				blobType);
		}
		world.Provider.SetFailed(ids[7], "the test builder refuses it");
		CLoadSet set("World:Draw");
		set.Preload(ids);
		ASSERT_TRUE(world.Get().PumpUntil([&] { return set.IsComplete(); }, 10.0));
		world.Pump();
		openRequests = world.Get().GetStats().Requests;
		EXPECT_EQ(ui::CLoadedAssetsPanel::GetCurrentManager(), &world.Get());

		panel.GetModel().Select(world.Table.Find(ids[3]));
		panel.GetModel().SetSort(ui::ELoadedAssetsSort::Bytes, true);
		for (uint32 frame = 0u; frame < 3u; ++frame)
		{
			EXPECT_GT(frames.DrawFrame(panel, &world.Get(), bOpen), 0) << frame;
			world.Pump();
		}
		EXPECT_TRUE(bOpen);
		EXPECT_EQ(panel.GetModel().GetLiveCount(), 300u);
		EXPECT_EQ(panel.GetModel().GetRowCount(), 300u);
		panel.GetModel().Select(world.Table.Find(ids[7]));
		EXPECT_GT(frames.DrawFrame(panel, &world.Get(), bOpen), 0);
		EXPECT_EQ(world.Get().GetStats().Requests, openRequests) << "drawing holds no request";
	}
	// The world (its manager and slot table) is gone: the window draws its "no manager" line and touched nothing of it.
	EXPECT_EQ(ui::CLoadedAssetsPanel::GetCurrentManager(), nullptr);
	EXPECT_GT(frames.DrawFrame(panel, nullptr, bOpen), 0);
	EXPECT_FALSE(panel.GetModel().HasManager());

	// Closed: nothing is drawn.
	bOpen = false;
	frames.DrawFrame(panel, nullptr, bOpen);
	EXPECT_FALSE(bOpen);
	(void)openRequests;
#endif
}

#if !defined(FRT_HEADLESS)
namespace
{
constexpr double TextureWaitSeconds = 10.0;
constexpr uint32 GpuTexturesColumn = 1u;   // SlotTable.h: CpuData 0, GpuTextures 1


/**
 * The test world with the texture runtime the renderer sets up (M8 decision 5), as GpuTexturePoolTest's: frt.Texture in the
 * world's type registry, the pool over the fake device registered with the manager, attached to its dispatcher and installed,
 * the fake backend given a device, ManualStep reads (the test completes them, and the GPU batches). Tick() is the renderer's
 * GPU tick. The destructor is the renderer's detach (decision 16).
 */
class CPanelTextureWorld
{
public:
	CPanelTextureWorld ()
		: World(test::SStreamableWorldDesc {
			.Mode = test::CFakeIoBackend::EMode::ManualStep,
			.bProvider = true,
			.Name = "LoadedAssetsTexture"
		})
	{
		TextureIndex = World.Types.Registry.Register(GetTextureAssetType().GetInfo());
		Pool.Initialize(Device);
		World.Engine().RegisterPool(Pool);
		World.Engine().AttachGpuDevice(&DeviceToken);
		Pool.Attach(World.Engine().GetIoDispatcher(), SGpuResidencyDesc {});
		Installed.emplace(Pool);
		Render.ExternalWaits = &Waits;
	}

	~CPanelTextureWorld ()
	{
		World.Handles.clear();
		EXPECT_TRUE(Pool.DrainForDetach(TextureWaitSeconds));
		EXPECT_TRUE(World.Get().PumpUntil([&] { return World.Get().IsIdle(); }, TextureWaitSeconds, EPumpScope::Frame));
		World.Engine().UnregisterPool(Pool);
		Installed.reset();
		Pool.ReleaseAll();
		World.Engine().AttachGpuDevice(nullptr);
	}

	CPanelTextureWorld (const CPanelTextureWorld&) = delete;
	CPanelTextureWorld& operator= (const CPanelTextureWorld&) = delete;

	void Tick ()
	{
		World.Engine().TickGpu(Render);
		Waits.clear();
	}

	// Completes the fake's reads (no GPU tick) until Done holds; false after the deadline.
	bool ReadUntil (TFunctionRef<bool()> Done)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(TextureWaitSeconds);
		while (!Done())
		{
			if (std::chrono::steady_clock::now() > deadline)
			{
				return false;
			}
			(void)World.Fake.CompleteAll();
			(void)World.Get().PumpUntil([&] { return Done() || World.Fake.GetPendingGroupCount() > 0u; }, 0.05);
			std::this_thread::yield();
		}
		return true;
	}

	test::CStreamableTestWorld World;
	test::CFakeTextureDevice Device;
	graphics::CGpuTexturePool Pool;
	std::optional<CScopedTexturePool> Installed;
	graphics::CRenderContext Render;
	std::vector<platform::SNativeFence> Waits;
	EAssetTypeIndex TextureIndex = EAssetTypeIndex::Invalid;
	int DeviceToken = 0;
};


// The pool's line of a texture slot's view.
FString PoolLine (FStringView States, FStringView Srv, uint64 Bytes)
{
	return FString::Format("GpuTextures: {}; {}; {} bytes charged", States, Srv, Bytes);
}


// A GpuTextures pool installed after a texture finalized: it never admitted it, so it holds no entry for it.
class CStubTexturePool final : public ITexturePool
{
public:
	[[nodiscard]] virtual FStringLiteral GetName () const override { return "GpuTextures"; }
	[[nodiscard]] virtual uint64 GetBudgetBytes () const override { return ~0ull; }
	[[nodiscard]] virtual uint64 GetResidentBytes () const override { return 0u; }
	virtual void TickCpu (const SResidencyContext& /*Context*/) override {}
	virtual uint64 Trim (uint64 /*BytesToFree*/, ETrimReason /*Reason*/) override { return 0u; }
	[[nodiscard]] virtual bool IsIdle () const override { return true; }

	virtual void Admit (
		HAsset /*Owner*/,
		SIssueOrder /*Order*/,
		const graphics::STexture& /*Desc*/,
		std::span<const SCookedTextureMip> /*Mips*/,
		std::vector<SAssetHeapBlock>&& /*Bulk*/) override
	{}

	virtual void Remove (HAsset /*Owner*/) override {}
	virtual void CancelReplacement (HAsset /*Owner*/) override {}
	[[nodiscard]] virtual STexturePoolSlotState GetSlotState (HAsset /*Owner*/) const override { return {}; }
	[[nodiscard]] virtual STexturePoolStats GetStats () const override { return {}; }
};
}
#endif

TEST(
	LoadedAssetsPanelTest,
	ATextureSlotShowsItsPayloadAndThePoolsStateFromQueuedToPublishedAndAReloadShowsItsOwnersEntry)
{
#if defined(FRT_HEADLESS)
	GTEST_SKIP() << "Headless builds compile no GpuTextures pool";
#elif !FRT_WITH_EDITOR_DATA
	GTEST_SKIP() << "Release has no payload view";
#else
	FRT_TEST_MEMORY_POOL();
	CPanelTextureWorld world;
	const test::SSyntheticTexture first = test::MakeSyntheticTexture(256u, 128u, 0u, ETextureColorSpace::Srgb, 7u);
	ASSERT_EQ(first.Plan.Mips.size(), 9u);
	const SAssetId64 id = TestId(61u);
	world.World.AddAsset(id, world.TextureIndex, first.GetChunkTexts());
	world.World.Handles.push_back(world.World.Get().Request(std::span<const SAssetId64>(&id, 1u)));
	ASSERT_TRUE(world.ReadUntil([&] { return world.World.Handles[0].IsComplete(); }));
	ASSERT_FALSE(world.World.Handles[0].HasFailures());
	const HAsset slot = world.World.Table.Find(id);
	ASSERT_EQ(world.World.StateOf(slot), EAssetState::Ready);
	const uint32 contentVersion = world.World.Table.GetContentVersion(slot);
	const void* const payload = world.World.Table.GetPayload(slot);

	// Finalized and admitted, not yet issued: the payload, and the pool's entry queued.
	ui::CLoadedAssetsModel model;
	model.Select(slot);
	model.Refresh(world.World.Get());
	const ui::SLoadedAssetRow row = model.DescribeSlot(slot);
	EXPECT_EQ(row.AssetType, "frt.Texture");
	// The slot's charges: its GPU footprint and, in the CpuData column, its CPU bytes (M9a decision 23: every slot's).
	const uint64 cpuBytes = world.World.Table.GetResidentBytes(slot, CpuDataPoolColumn);
	EXPECT_GT(cpuBytes, 0u) << "its payload's TLSF bytes";
	EXPECT_EQ(row.Bytes, world.World.Table.GetResidentBytes(slot, GpuTexturesColumn) + cpuBytes)
		<< "the slot's charges";
	EXPECT_EQ(row.Bytes, first.Plan.FootprintBytes + cpuBytes);
	const FString firstLine = FString::Format(
		"frt.Texture: 256x128, 9 mip(s), Srgb, Rgba8Unorm, mean colour (0.027, 0.250, 0.500, 1.000); {} tight bytes, "
		"{} footprint bytes",
		first.Plan.TightBytes, first.Plan.FootprintBytes);
	EXPECT_EQ(
		FString(model.GetPayloadNote()),
		FString::Format("{}\n{}", firstLine, PoolLine("queued", "no SRV", first.Plan.FootprintBytes)));
	std::vector<ui::SLoadedAssetField> fields;
	EXPECT_FALSE(model.DescribePayload(fields)) << "a texture's payload has no reflected fields";
	EXPECT_EQ(model.GetPayloadAccess(), nullptr);

	// Issued: written. The slot's payload, state and ContentVersion stay; the view follows the pool.
	world.Tick();
	ASSERT_TRUE(world.Pool.GetSlotState(slot).bWritten);
	model.Refresh(world.World.Get());
	EXPECT_EQ(
		FString(model.GetPayloadNote()),
		FString::Format("{}\n{}", firstLine, PoolLine("written", "no SRV", first.Plan.FootprintBytes)));

	// Reported, then published by the next tick: its SRV.
	ASSERT_EQ(world.World.Fake.CompleteAll(), 1u);
	world.Tick();
	const uint32 firstSrv = world.Pool.GetSrv(slot);
	ASSERT_EQ(firstSrv, test::CFakeTextureDevice::FirstSrv);
	ASSERT_EQ(world.World.StateOf(slot), EAssetState::Ready);
	ASSERT_EQ(world.World.Table.GetContentVersion(slot), contentVersion);
	ASSERT_EQ(world.World.Table.GetPayload(slot), payload);
	model.Refresh(world.World.Get());
	EXPECT_EQ(
		FString(model.GetPayloadNote()),
		FString::Format(
			"{}\n{}", firstLine,
			PoolLine("published", FString::Format("SRV {}", firstSrv).View(), first.Plan.FootprintBytes)));
	std::printf("[loaded assets] texture view:\n%s\n", FString(model.GetPayloadNote()).CStr());

	// A reload (decision 19): the shadow's texture is admitted as the owner's replacement, the owner's still published.
	const test::SSyntheticTexture next = test::MakeSyntheticTexture(128u, 64u, 0u, ETextureColorSpace::Srgb, 8u);
	world.World.SetChunks(id, next.GetChunkTexts());
	world.World.Republish(id);
	world.World.Catalog.MarkChanged(id);
	world.World.Pump();
	ASSERT_TRUE(world.ReadUntil([&] { return world.Pool.GetSlotState(slot).bQueued; }))
		<< "the shadow finalized and was admitted for its owner";
	model.Refresh(world.World.Get());
	HAsset shadow;
	for (uint32 i = 0u; i < model.GetRowCount(); ++i)
	{
		if (model.DescribeRow(i).bReload)
		{
			shadow = model.GetRowSlot(i);
		}
	}
	ASSERT_TRUE(shadow.IsValid()) << "the reload's shadow is listed";
	const uint64 bothCharged = first.Plan.FootprintBytes + next.Plan.FootprintBytes;
	const FString bothLine = PoolLine("queued, published", FString::Format("SRV {}", firstSrv).View(), bothCharged);
	EXPECT_EQ(FString(model.GetPayloadNote()), FString::Format("{}\n{}", firstLine, bothLine))
		<< "the owner's view: its replacement queued";
	model.Select(shadow);
	model.Refresh(world.World.Get());
	const FString nextLine = FString::Format(
		"frt.Texture: 128x64, 8 mip(s), Srgb, Rgba8Unorm, mean colour (0.031, 0.250, 0.500, 1.000); {} tight bytes, "
		"{} footprint bytes",
		next.Plan.TightBytes, next.Plan.FootprintBytes);
	std::printf(
		"[loaded assets] a reload's shadow (%s):\n%s\n", ui::GetAssetStateName(world.World.StateOf(shadow)).CStr(),
		FString(model.GetPayloadNote()).CStr());
	EXPECT_EQ(
		FString(model.GetPayloadNote()),
		FString::Format(
			"{} (a reload of slot {}: the pool holds its texture as that slot's replacement)\n{}", nextLine, slot.Index,
			bothLine));

	// The swap, the replacement written and published: the owner's view is the new texture's, its old charge gone.
	model.Select(slot);
	world.World.Pump();
	world.Tick();
	ASSERT_EQ(world.World.Fake.CompleteAll(), 1u);
	world.Tick();
	const uint32 nextSrv = world.Pool.GetSrv(slot);
	ASSERT_NE(nextSrv, firstSrv);
	model.Refresh(world.World.Get());
	EXPECT_FALSE(world.World.Table.IsLive(shadow)) << "the shadow went with the swap";
	EXPECT_EQ(
		FString(model.GetPayloadNote()),
		FString::Format(
			"{}\n{}", nextLine,
			PoolLine("published", FString::Format("SRV {}", nextSrv).View(), next.Plan.FootprintBytes)));

	// The window draws the texture's view, the swatch and the pool's figures, frame after frame.
	CImGuiFrames frames;
	ui::CLoadedAssetsPanel panel;
	bool bOpen = true;
	panel.GetModel().Select(slot);
	for (uint32 frame = 0u; frame < 2u; ++frame)
	{
		EXPECT_GT(frames.DrawFrame(panel, &world.World.Get(), bOpen), 0) << frame;
	}
	EXPECT_TRUE(panel.GetModel().GetPayloadNote().StartsWith("frt.Texture: 128x64"))
		<< FString(panel.GetModel().GetPayloadNote()).CStr();
	const STexturePoolStats stats = world.Pool.GetStats();
	EXPECT_EQ(stats.ResidentCount, 1u);
	EXPECT_EQ(stats.Replaced, 1u);
#endif
}

TEST(LoadedAssetsPanelTest, ATextureWhoseGpuWriteFailedIsShownFailedAndAnswersTheCheckersSrvOnceThePoolHasMadeIt)
{
#if defined(FRT_HEADLESS)
	GTEST_SKIP() << "Headless builds compile no GpuTextures pool";
#elif !FRT_WITH_EDITOR_DATA
	GTEST_SKIP() << "Release has no payload view";
#else
	FRT_TEST_MEMORY_POOL();
	CPanelTextureWorld world;
	const test::SSyntheticTexture texture = test::MakeSyntheticTexture(64u, 64u, 0u, ETextureColorSpace::Srgb, 9u);
	const uint32 failing = static_cast<uint32>(texture.Chunks[1].size());
	world.World.Fake.SetFaultHook([failing] (const test::CFakeIoBackend::SReadInfo& Read)
	{
		test::CFakeIoBackend::SReadFault fault;
		fault.bFail = Read.Path.IsEmpty() && Read.Size == failing;   // its first GPU write (a memory source), as GpuTexturePoolTest's
		return fault;
	});
	const SAssetId64 id = TestId(62u);
	world.World.AddAsset(id, world.TextureIndex, texture.GetChunkTexts());
	world.World.Handles.push_back(world.World.Get().Request(std::span<const SAssetId64>(&id, 1u)));
	const HAsset slot = world.World.Table.Find(id);
	ASSERT_TRUE(slot.IsValid());

	// Not finalized yet: its type's placeholder, and no entry, since the pool admits a texture when it finalizes.
	ui::CLoadedAssetsModel model;
	model.Select(slot);
	model.Refresh(world.World.Get());
	const EAssetState loading = world.World.StateOf(slot);
	ASSERT_NE(loading, EAssetState::Ready);
	EXPECT_EQ(
		FString(model.GetPayloadNote()),
		FString::Format(
			"placeholder ({}): frt.Texture's empty payload\nGpuTextures: no entry for it (the pool "
			"admits a texture when it finalizes)",
			ui::GetAssetStateName(loading)));

	ASSERT_TRUE(world.ReadUntil([&] { return world.World.Handles[0].IsComplete(); }));
	ASSERT_FALSE(world.World.Handles[0].HasFailures());
	ASSERT_EQ(world.World.StateOf(slot), EAssetState::Ready);
	model.Refresh(world.World.Get());
	const FString queuedNote(model.GetPayloadNote());
	const uint32 newline = queuedNote.View().Find('\n');
	ASSERT_NE(newline, FStringView::NotFound);
	const FString payloadLine(queuedNote.View().Left(newline));
	EXPECT_TRUE(payloadLine.View().StartsWith("frt.Texture: 64x64, 7 mip(s), Srgb")) << payloadLine.CStr();
	EXPECT_EQ(
		queuedNote, FString::Format("{}\n{}", payloadLine, PoolLine("queued", "no SRV", texture.Plan.FootprintBytes)));

	// Issued, then its write fails; the manager's CPU tick takes the report in and the pool fails the texture: its entry stays
	// with nothing queued, written, published or charged, and the slot stays Ready. No checker yet (the pool makes it in
	// its next GPU tick): the state's bFailed names it failed, with no SRV.
	world.Tick();
	ASSERT_TRUE(world.Pool.GetSlotState(slot).bWritten);
	test::CLogCapture capture;
	ASSERT_EQ(world.World.Fake.CompleteAll(), 1u);
	world.World.Pump();
	ASSERT_EQ(world.Pool.GetStats().Failed, 1u) << "the pool's TickCpu took the failed report in";
	ASSERT_EQ(world.Pool.GetSrv(slot), STexturePoolSlotState {}.Srv) << "no checker before the next GPU tick";
	ASSERT_EQ(world.World.StateOf(slot), EAssetState::Ready) << "GPU presence is the pool's";
	uint32 failureLines = 0u;
	for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
	{
		failureLines += entry.Line.Contains("LOAD001") ? 1u : 0u;
	}
	EXPECT_EQ(failureLines, 1u) << "the pool's failure line";
	model.Refresh(world.World.Get());
	EXPECT_EQ(
		FString(model.GetPayloadNote()), FString::Format("{}\n{}", payloadLine, PoolLine("failed", "no SRV", 0u)));

	// The next GPU tick makes the checker (decision 18), whose SRV the failed texture answers from now on: named failed, the
	// SRV named the checker's, nothing charged.
	world.Tick();
	const uint32 checkerSrv = world.Pool.GetSrv(slot);
	const test::CFakeTextureDevice::STexture* const checker = world.Device.FindBySrv(checkerSrv);
	ASSERT_NE(checker, nullptr) << "the failed texture answers the checker";
	ASSERT_EQ(checker->Name, FString("FRT failed texture"));
	model.Refresh(world.World.Get());
	std::printf("[loaded assets] a failed texture's view:\n%s\n", FString(model.GetPayloadNote()).CStr());
	EXPECT_EQ(
		FString(model.GetPayloadNote()),
		FString::Format(
			"{}\n{}", payloadLine, PoolLine("failed", FString::Format("the checker's SRV {}", checkerSrv).View(), 0u)));
#endif
}

TEST(LoadedAssetsPanelTest, WithNoGpuPoolInstalledATextureSlotFailsAndItsViewSaysTheHostHasNone)
{
	FRT_TEST_MEMORY_POOL();
	ASSERT_EQ(GetInstalledTexturePool(), nullptr);
	CStreamableTestWorld world(test::SStreamableWorldDesc { .Name = "LoadedAssetsNoPool" });
	const EAssetTypeIndex textureType = world.Types.Registry.Register(GetTextureAssetType().GetInfo());
	ASSERT_TRUE(world.Types.Registry.IsValid(textureType));
	const SAssetId64 id = TestId(71u);
	world.AddAsset(
		id, textureType, test::MakeSyntheticTexture(64u, 64u, 0u, ETextureColorSpace::Linear, 3u).GetChunkTexts());
	world.Handles.push_back(world.Get().Request(std::span<const SAssetId64>(&id, 1u)));
	ASSERT_TRUE(world.Get().PumpUntil([&] { return world.Handles[0].IsComplete(); }, 10.0));
	const HAsset slot = world.Table.Find(id);
	ASSERT_EQ(world.StateOf(slot), EAssetState::Failed);
	ui::CLoadedAssetsModel model;
	model.Select(slot);
	model.Refresh(world.Get());
	EXPECT_EQ(model.DescribeSlot(slot).Error, "finalize failed: frt.Texture has no GPU pool in this host");
#if FRT_WITH_EDITOR_DATA
	EXPECT_EQ(
		FString(model.GetPayloadNote()),
		"placeholder (Failed): frt.Texture's empty payload\nGpuTextures: no GPU pool is installed in this host");
#else
	EXPECT_EQ(model.GetPayloadNote(), FStringView("payloads are shown where editor data is compiled"));
#endif
}


// M9a (piece V9): a texture finalized under one pool, shown while another pool - installed after its Finalize, so never told of it -
// is the installed one: that pool holds no entry for it, and the view says so without the "admits a texture when it finalizes"
// hint (it finalized); with its own pool installed again, its entry is back. Seen failing with UpdateTextureView's bAdmitted forced
// false (the line then carried the hint).
TEST(LoadedAssetsPanelTest, ATextureFinalizedBeforeTheInstalledPoolWasInstalledHasNoEntryInIt)
{
#if defined(FRT_HEADLESS)
	GTEST_SKIP() << "Headless builds compile no GpuTextures pool";
#elif !FRT_WITH_EDITOR_DATA
	GTEST_SKIP() << "Release has no payload view";
#else
	FRT_TEST_MEMORY_POOL();
	CPanelTextureWorld world;
	const test::SSyntheticTexture texture = test::MakeSyntheticTexture(32u, 32u, 0u, ETextureColorSpace::Linear, 5u);
	const SAssetId64 id = TestId(63u);
	world.World.AddAsset(id, world.TextureIndex, texture.GetChunkTexts());
	world.World.Handles.push_back(world.World.Get().Request(std::span<const SAssetId64>(&id, 1u)));
	ASSERT_TRUE(world.ReadUntil([&] { return world.World.Handles[0].IsComplete(); }));
	const HAsset slot = world.World.Table.Find(id);
	ASSERT_EQ(world.World.StateOf(slot), EAssetState::Ready);
	ui::CLoadedAssetsModel model;
	model.Select(slot);
	model.Refresh(world.World.Get());
	const FString note(model.GetPayloadNote());
	const uint32 newline = note.View().Find('\n');
	ASSERT_NE(newline, FStringView::NotFound);
	const FString payloadLine(note.View().Left(newline));
	EXPECT_EQ(note, FString::Format("{}\n{}", payloadLine, PoolLine("queued", "no SRV", texture.Plan.FootprintBytes)));
	{
		CStubTexturePool later;
		world.Installed.reset();
		CScopedTexturePool scoped(later);
		model.Refresh(world.World.Get());
		EXPECT_EQ(FString(model.GetPayloadNote()), FString::Format("{}\nGpuTextures: no entry for it", payloadLine));
	}
	world.Installed.emplace(world.Pool);
	model.Refresh(world.World.Get());
	EXPECT_EQ(
		FString(model.GetPayloadNote()),
		FString::Format("{}\n{}", payloadLine, PoolLine("queued", "no SRV", texture.Plan.FootprintBytes)));
#endif
}


// ---------------- Meshes and models (M9a; piece V9) ----------------


namespace
{
/**
 * An IGeometryPool whose state for each owner the test sets (assets::IGeometryPool::GetSlotState is all the window reads of the
 * pool): Admit marks the owner admitted, Remove forgets it. No GPU, no renderer: Headless builds compile it too. Main thread.
 */
class CPanelGeometryPool final : public IGeometryPool
{
public:
	[[nodiscard]] virtual FStringLiteral GetName () const override { return "GpuGeometry"; }
	[[nodiscard]] virtual uint64 GetBudgetBytes () const override { return ~0ull; }
	[[nodiscard]] virtual uint64 GetResidentBytes () const override { return 0u; }
	virtual void TickCpu (const SResidencyContext& /*Context*/) override {}
	virtual uint64 Trim (uint64 /*BytesToFree*/, ETrimReason /*Reason*/) override { return 0u; }
	[[nodiscard]] virtual bool IsIdle () const override { return true; }

	virtual void Admit (HAsset Owner, SIssueOrder /*Order*/, const SGeometryStreams& /*Streams*/) override
	{
		States[Key(Owner)].bAdmitted = true;
	}

	virtual void Remove (HAsset Owner) override { States.erase(Key(Owner)); }
	virtual void CancelReplacement (HAsset /*Owner*/) override {}

	[[nodiscard]] virtual SGeometryPoolSlotState GetSlotState (HAsset Owner) const override
	{
		const auto it = States.find(Key(Owner));
		return it != States.end() ? it->second : SGeometryPoolSlotState {};
	}

	[[nodiscard]] virtual SGeometryPoolStats GetStats () const override { return {}; }

	[[nodiscard]] static uint64 Key (HAsset Owner) noexcept
	{
		return (static_cast<uint64>(Owner.Generation) << 32u) | Owner.Index;
	}

	std::map<uint64, SGeometryPoolSlotState> States;
};
}


// M9a (piece V9; decisions 3, 21-25, 36): a mesh slot's view is its payload - counts, sections, bounds, the vertex and RT layouts,
// its CPU bytes - and, last, the installed GpuGeometry pool's state for it, followed as the pool's state moves (admitted, used,
// published from a ContentVersion with its GPU bytes and SRVs; queued and failed), "no GPU pool" with none installed and "no
// entry" in a pool installed after its Finalize; M9b decision 8: kept at zero uses, with its kept tick, the line rebuilt when the
// tick moves; a model slot's view names its mesh and its materials, each a link to its slot (a cooked model's mesh; a transient's
// mesh and default material); a large section table is cut after MaxListedSections lines; the window's stats carry one CpuData
// figure, every slot's charge (M9b decision 9). How it was seen to fail: before V9's views a mesh and a model slot said "no
// payload view for frt.Mesh" (and frt.Model), and with UpdateMeshView's pool line left out the published state's line was
// missing; with the kept fields left out of IsSameGeometryState, the tick-57 view still said 41.
TEST(LoadedAssetsPanelTest, AMeshSlotShowsItsPayloadAndThePoolsStateAndAModelSlotLinksItsMeshAndMaterials)
{
#if !FRT_WITH_EDITOR_DATA
	GTEST_SKIP() << "Release has no payload view";
#else
	FRT_TEST_MEMORY_POOL();
	CPanelGeometryPool pool;
	std::optional<CScopedGeometryPool> installed(std::in_place, pool);
	test::CModelTestWorld world;
	world.World.Engine().RegisterPool(pool);
	// On every exit, a failed ASSERT's early return included: the pool leaves the world before the world shuts down.
	struct SShutDownOnExit
	{
		test::CModelTestWorld& World;
		CPanelGeometryPool& Pool;
		~SShutDownOnExit ()
		{
			World.World.Handles.clear();
			World.World.Engine().UnregisterPool(Pool);
			World.World.ShutDown();
		}
	} const shutDownOnExit { world, pool };

	const SAssetId64 modelId = world.AddCookedModel(TestGuid(91u), 2u);
	world.World.Handles.push_back(world.World.Get().Request(std::span<const SAssetId64>(&modelId, 1u)));
	ASSERT_TRUE(world.World.Get().PumpUntil([&] { return world.World.Handles[0].IsComplete(); }, 10.0));
	ASSERT_FALSE(world.World.Handles[0].HasFailures());
	const HAsset modelSlot = world.World.Table.Find(modelId);
	const auto* const model = static_cast<const graphics::SRenderModel*>(world.World.Table.GetPayload(modelSlot));
	ASSERT_NE(model, nullptr);
	const HAsset meshSlot = model->Mesh.Handle;
	ASSERT_EQ(world.World.StateOf(meshSlot), EAssetState::Ready);
	ASSERT_TRUE(pool.GetSlotState(meshSlot).bAdmitted) << "the mesh's Finalize admitted it to the installed pool";

	// The mesh: its payload, then the pool's line - admitted, no use yet (decision 25: no buffer until a model that names it is drawn).
	ui::CLoadedAssetsModel panel;
	panel.Select(meshSlot);
	panel.Refresh(world.World.Get());
	const FString cpu = FString::Format(
		"{} CPU bytes (vertices {}, indices {}, RT {}, sections {})",
		8u * assets::SVertexBytes + 12u * 4u + 8u * assets::SRtVertexBytes + sizeof(graphics::SMeshSection),
		8u * assets::SVertexBytes, 12u * 4u, 8u * assets::SRtVertexBytes, sizeof(graphics::SMeshSection));
	const FString payloadLine = FString::Format(
		"frt.Mesh: 8 vertices, 12 indices, 1 section(s), bounds (0.000, 0.000, 0.000) .. (0.000, 0.000, 0.000); vertex layout "
		"Vertex72 (72 bytes), RT stream Rt28 (28 bytes); {}\nsection 0: indices 0 +12, vertices 0 +8, material 0, area 0",
		cpu);
	std::printf("[loaded assets] mesh view:\n%s\n", FString(panel.GetPayloadNote()).CStr());
	EXPECT_EQ(
		FString(panel.GetPayloadNote()),
		FString::Format(
			"{}\nGpuGeometry: admitted, 0 GPU use(s), not published (no GPU use: it has no buffer until a "
			"model that names it is drawn); 0 GPU bytes charged; no SRVs",
			payloadLine));
	EXPECT_TRUE(panel.GetPayloadLinks().empty()) << "a mesh names no other slot";

	// Used and published: the view follows the pool's state though the slot's payload, state and ContentVersion stay.
	SGeometryPoolSlotState& state = pool.States[CPanelGeometryPool::Key(meshSlot)];
	state.Uses = 1u;
	state.bPublished = true;
	state.PublishedContentVersion = world.World.Table.GetContentVersion(meshSlot);
	state.Bytes = 196608u;
	state.IndexSrv = 7u;
	state.RtVertexSrv = 8u;
	panel.Refresh(world.World.Get());
	EXPECT_EQ(
		FString(panel.GetPayloadNote()),
		FString::Format(
			"{}\nGpuGeometry: admitted, 1 GPU use(s), published from content version {}; 196608 GPU bytes "
			"charged; index SRV 7, RT vertex SRV 8",
			payloadLine, state.PublishedContentVersion));
	state = SGeometryPoolSlotState { .bAdmitted = true, .Uses = 1u, .bQueued = true, .bFailed = true };
	panel.Refresh(world.World.Get());
	EXPECT_EQ(
		FString(panel.GetPayloadNote()),
		FString::Format(
			"{}\nGpuGeometry: admitted, 1 GPU use(s), queued, failed, not published; 0 GPU bytes charged; no "
			"SRVs",
			payloadLine));
	// Kept (M9b decision 8): published at zero uses, still charged, with its kept tick; a new kept tick rebuilds the line.
	state = SGeometryPoolSlotState {
		.bAdmitted = true,
		.Uses = 0u,
		.bPublished = true,
		.PublishedContentVersion = 1u,
		.Bytes = 196608u,
		.IndexSrv = 7u,
		.RtVertexSrv = 8u,
		.bKept = true,
		.KeptTick = 41u
	};
	panel.Refresh(world.World.Get());
	EXPECT_EQ(
		FString(panel.GetPayloadNote()),
		FString::Format(
			"{}\nGpuGeometry: admitted, 0 GPU use(s), kept since tick 41, published from content version 1; "
			"196608 GPU bytes charged; index SRV 7, RT vertex SRV 8",
			payloadLine));
	state.KeptTick = 57u;
	panel.Refresh(world.World.Get());
	EXPECT_TRUE(panel.GetPayloadNote().Contains(", kept since tick 57, ")) << FString(panel.GetPayloadNote()).CStr();

	// No pool installed: the host has none; a pool installed after the mesh finalized: no entry for it.
	installed.reset();
	panel.Refresh(world.World.Get());
	EXPECT_EQ(
		FString(panel.GetPayloadNote()),
		FString::Format("{}\nGpuGeometry: no GPU pool is installed in this host", payloadLine));
	{
		CPanelGeometryPool later;
		CScopedGeometryPool scoped(later);
		panel.Refresh(world.World.Get());
		EXPECT_EQ(FString(panel.GetPayloadNote()), FString::Format("{}\nGpuGeometry: no entry for it", payloadLine));
	}
	installed.emplace(pool);

	// The cooked model: its mesh, a link to its slot; no material.
	FString meshName;
	world.World.Catalog.GetDebugName(world.World.Table.GetId64(meshSlot), meshName);
	panel.Select(modelSlot);
	panel.Refresh(world.World.Get());
	EXPECT_EQ(FString(panel.GetPayloadNote()), FString::Format("frt.Model: mesh {}; 0 material(s)", meshName));
	ASSERT_EQ(panel.GetPayloadLinks().size(), 1u);
	EXPECT_EQ(panel.GetPayloadLinks()[0].Role, "mesh");
	EXPECT_EQ(panel.GetPayloadLinks()[0].Slot, meshSlot);
	EXPECT_EQ(panel.GetPayloadLinks()[0].State, EAssetState::Ready);

	// A transient model (FromMesh, decision 34): its mesh and its default material, each linked; its ten sections cut after eight.
	const TAssetPtr<graphics::SRenderModel> transient = world.MakeModel(10u);
	ASSERT_TRUE(transient.IsReady());
	panel.Select(transient.GetSlot());
	panel.Refresh(world.World.Get());
	std::printf("[loaded assets] transient model view:\n%s\n", FString(panel.GetPayloadNote()).CStr());
	const std::span<const ui::SLoadedAssetLink> links = panel.GetPayloadLinks();
	ASSERT_EQ(links.size(), 2u);
	EXPECT_EQ(links[0].Slot, transient->Mesh.Handle);
	EXPECT_EQ(links[1].Role, "material 0");
	EXPECT_EQ(links[1].Slot, transient->Materials[0].Handle);
	EXPECT_EQ(links[1].State, EAssetState::Ready);
	EXPECT_TRUE(panel.GetPayloadNote().StartsWith("frt.Model: mesh ")) << FString(panel.GetPayloadNote()).CStr();
	EXPECT_TRUE(panel.GetPayloadNote().Contains("; 1 material(s)\nmaterial 0: "))
		<< FString(panel.GetPayloadNote()).CStr();
	panel.Select(transient->Mesh.Handle);
	panel.Refresh(world.World.Get());
	EXPECT_TRUE(panel.GetPayloadNote().Contains("\nsection 7: ")) << FString(panel.GetPayloadNote()).CStr();
	EXPECT_FALSE(panel.GetPayloadNote().Contains("\nsection 8: ")) << FString(panel.GetPayloadNote()).CStr();
	EXPECT_TRUE(panel.GetPayloadNote().Contains("\n... and 2 more section(s)\nGpuGeometry: "))
		<< FString(panel.GetPayloadNote()).CStr();

	// The stats: one CpuData figure, every slot's CPU charge (decision 23; M9b decision 9), the mesh's among it.
	EXPECT_EQ(panel.GetStats().CpuDataResidentBytes, GetCpuDataPool(world.World.Get()).GetResidentBytes());
	EXPECT_GE(
		panel.GetStats().CpuDataResidentBytes,
		world.World.Table.GetResidentBytes(meshSlot, CpuDataPoolColumn)
			+ world.World.Table.GetResidentBytes(modelSlot, CpuDataPoolColumn));
	EXPECT_GT(world.World.Table.GetResidentBytes(meshSlot, CpuDataPoolColumn), 0u)
		<< "the mesh's CPU bytes are charged though its pool is not CpuData";

#if !defined(FRT_HEADLESS)
	// The window draws a model's view with its links as buttons, and the pools' figures, frame after frame.
	CImGuiFrames frames;
	ui::CLoadedAssetsPanel window;
	bool bOpen = true;
	window.GetModel().Select(modelSlot);
	for (uint32 frame = 0u; frame < 2u; ++frame)
	{
		EXPECT_GT(frames.DrawFrame(window, &world.World.Get(), bOpen), 0) << frame;
	}
	EXPECT_EQ(window.GetModel().GetPayloadLinks().size(), 1u);
#endif
#endif
}
