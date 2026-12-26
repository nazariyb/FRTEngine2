// The GpuTextures pool (Graphics/Render/Scene/GpuTexturePool.h; AssetManager-Design §8.5-§8.7, §8.9, §9.1; M8 decisions 3, 5-9,
// 12, 13, 16, 18, 19, 33, 49; piece R8a), over the streamable manager's test world (FakeCatalog.h: the fake catalog, the fake
// I/O backend, its GPU writes into CFakeGpuTexture), the real frt.Texture loader and CFakeTextureDevice. Every wait is
// bounded (frames until a deadline, PumpUntil with one). Invariants:
// - V2, order: in deterministic mode, 100 runs with seeded completion order and delays publish the same sequence, the
//   claim order; in interactive mode, 100 seeded runs (GPU batches reported out of order) publish in issue order, each
//   tick issues in claim order, and issue-order breaks are 0 in both.
// - The upload budget (decision 7): one texture always goes; the walk stops at the first texture that does not fit and
//   never skips ahead; UploadBudgetMB=1 issues one texture a tick; a texture that cannot be created fails and is not
//   charged; tight bytes are charged, not the footprint.
// - Deterministic mode publishes a texture claimed in frame N in frame N+1's tick; interactive mode publishes only after
//   the report, with the batch's fence (reached) among the frame's external waits. A deterministic batch not reported
//   within decision 9's bound (shortened through a dev seam) is logged once with that bound, counted once in
//   ReportTimeouts, never waited for again (the next tick waits for its own batch alone) and published when it reports.
// - Every chunk kind - a mip's own chunk, a banded mip's rows, the Tail's subresource range - lands in its subresources as
//   the texture holds them.
// - V3: a claim released to Cached stays resident and moves no epoch; CEngineAccess::TrimPool evicts it: its SRV goes at
//   once, its charge drops at once, its resource is released in the next tick.
// - V5: after publication a texture's bulk blocks are freed (their live serials gone) and the staging figure returns to 0;
//   a cancel at the barrier re-queues the texture with its blocks and resource kept and publishes it once (the status's
//   bCancelled tells it from a failed write), and textures issued again after it break no claim order and count their
//   tight bytes once in the uploaded figure (decision 31), which counts only written textures (a failed write none); a
//   write in flight at Remove is released only after its batch reports; the
//   detach drain leaves no queued write, no batch in flight and no resource, and a texture finalized during the detach's
//   PumpUntil leaves the pool idle; after a drain that timed out and ReleaseAll, the late report of the write still in
//   flight releases its texture and never publishes it, even with the pool attached again; decision 33 (a): under a small budget the manager evicts Cached textures first, in
//   decision 8's order, keeps the resident bytes within the budget after every frame, and a re-claim of an evicted texture
//   decodes, finalizes and publishes it again, nothing failing.
// - Decision 19's three replacement cases: the old SRV stays until the new texture publishes; a shadow freed unswapped
//   leaves the published texture untouched; a replacement superseded while its write is in flight leaves the old texture
//   published and no resource leaked. A shadow's texture never becomes the owner's before its swap: one freed unswapped
//   while the owner's own texture still waits in the queue, or after the owner's write failed, leaves the owner its own;
//   a replacement admitted in a Wait-scope Pump is not written by GPU ticks before the full Pump that swaps it, so one
//   freed unswapped after them never shows; in deterministic mode such a replacement holds every later texture until its
//   swap (a request wait finalizes there too, up to the newest waited request), so no claim order breaks; after a barrier
//   cancel re-queued the owner's texture, a newer reload still wins over an older one.
// - M9a amendment G4's reload cutoff asks the pool (IsCopyCurrent): after a replacement's write failed (from its batch's
//   report on, before a tick took it in), or a replacement that superseded the swapped-in payload's pending write was
//   cancelled, the texture shown is not the payload's, so a rebuild of the payload's same bytes is not cut off - it is
//   admitted again and publishes them - and once the texture shown is the payload's, the next such rebuild is cut off
//   (nothing admitted, nothing swapped); a rebuild of the owner's own bytes after a shadow freed unswapped is cut off and
//   the owner shows its own texture.
// - Decision 18: a failed or refused write fails its texture once (one LOAD001 line; a refusal of a write larger than the
//   backend takes names the write's size and [Assets] IoStagingMB); dev builds then make the generated checker, whose SRV the failed texture
//   answers; none is made when nothing fails, and none in Release. Its slot state says bFailed (nothing queued, written,
//   published or charged); a published texture's never does. A texture whose load failed before the pool saw it (a Failed
//   slot, nothing admitted) answers the checker too in dev builds once asked for its SRV, the epoch moving when its answer
//   changes, and no SRV in Release.
// - M9a decisions 28, 29 (piece H9): placed memory is not zeroed, so every subresource of a texture holds its cooked bytes
//   when the pool publishes it (a fake device that fills each new texture with stale bytes checks it at publication, every
//   chunk kind); the budget is ComputeGpuPoolBudgets' Textures, M8's figure for every share (decision 24).
// - Decisions 10, 13, 14: the residency epoch moves on publication, replacement and removal of a published texture, not
//   on a claim released to Cached, and in dev builds when a failed texture starts answering the checker (decision 18:
//   its SRV changes, so the rows that name it must follow); the mean colour is white until published, and a null HAsset
//   answers no SRV and white.
// - The nvrhi device side on WARP (the OnWarp cases, dev builds: CDevice over GpuTestSupport's WARP backend, which the fake
//   device cannot stand in for): a texture whose placed creation throws (Device.cpp's dev seam) fails in exactly one error
//   line, the pool's LOAD001 line, which names it and carries the device's reason (cross-piece finding G3-2, as the
//   geometry pool's S1-58); a pool destroyed with a batch its I/O backend never reported does not release the texture it
//   writes into (G3-1): it is abandoned (CDevice::Abandon), its placed range stays placed past every later frame fence, the
//   device counts it, and its Shutdown says so in one line; the batch's bulk blocks stay until its late report and go then,
//   so the heap they came from goes empty (finding 1 of xf3's review). An abandoned texture itself is held by the process
//   past the device's Shutdown, one reference besides a probe's, its native resource intact (finding 4).
#include <gtest/gtest.h>

#if !defined(FRT_HEADLESS)

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <thread>
#include <vector>

#include "TestCommon.h"
#include "Assets/Runtime/FakeCatalog.h"
#include "Graphics/FakeTextureDevice.h"
#include "Log/LogCapture.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Runtime/SlotApi.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Types/TextureType.h"
#include "BuildConfig.h"
#include "Graphics/Render/RenderContext.h"
#include "Graphics/Render/RHI/RHIConstants.h"
#include "Graphics/Render/Scene/GpuTexturePool.h"
#include "Jobs/WorkerPool.h"
#include "Memory/MemoryPool.h"
#include "Platform/IoBackend.h"

#if FRT_WITH_DEV_TOOLS
#include <cstring>

#include <nvrhi/nvrhi.h>

#include "Graphics/Render/RHI/Device.h"
#include "Graphics/Render/RHI/GpuBackend.h"
#include "Graphics/Render/RHI/GpuHeapAllocator.h"
#include "Graphics/Render/RHI/GpuTestSupport.h"
#endif

using namespace frt;
using namespace frt::assets;
using frt::graphics::CGpuTexturePool;
using frt::test::CFakeIoBackend;
using frt::test::CFakeTextureDevice;
using frt::test::MakeSyntheticTexture;
using frt::test::SSyntheticTexture;
using frt::test::TestId;

#if FRT_WITH_DEV_TOOLS
namespace frt::graphics
{
// GpuTexturePool.cpp's dev test seam (not in the S0 header): the deterministic tick's wait for a batch's report gives up
// after Seconds instead of decision 9's 30 s; returns the bound it replaced.
FRT_CORE_API double SetDeterministicBatchTimeoutForTest (double Seconds);
}


namespace frt::graphics::rhi
{
// Device.cpp's dev test seam (Device.h is S0b's): the next Binds binds of placed resources fail as a bind nvrhi refused (the
// placement probe's too when bProbe), and the next AfterBind creations of a placed resource throw right after their bind.
FRT_CORE_API void SetPlacementFaultsForTest (uint32 Binds, bool bProbe, uint32 AfterBind);
}
#endif


namespace
{
constexpr double WaitSeconds = 10.0;
constexpr uint32 InvalidSrv = graphics::rhi::InvalidDescriptorIndex;


// The TLSF pool texture payloads live in (the engine's primary pool), the test's for its life.
struct STlsf
{
	memory::CMemoryPool Pool { 64ull * 1024ull * 1024ull };
	STlsf () { Pool.MakeThisPrimaryInstance(); }
};


struct STextureWorldDesc
{
	test::SStreamableWorldDesc World;
	SGpuResidencyDesc Gpu;
	bool bDeterministic = false;
};


/**
 * The test world with the texture runtime the renderer sets up (M8 decision 5): frt.Texture registered in the world's type
 * registry, the pool over the fake device registered with the manager, attached to its dispatcher and installed, the fake
 * backend given a device, and a render context whose external waits the test reads. Frame() is one engine frame: the full
 * Pump, then the GPU tick (CEngineAccess::TickGpu), then the waits cleared as the renderer clears them. Detach() is the
 * renderer's detach (decision 16), which the destructor runs if the test did not.
 */
class CTextureWorld
{
public:
	explicit CTextureWorld (const STextureWorldDesc& Desc = {})
		: World(Desc.World)
	{
		TextureIndex = World.Types.Registry.Register(GetTextureAssetType().GetInfo());
		Pool.Initialize(Device);
		World.Engine().RegisterPool(Pool);
		World.Engine().AttachGpuDevice(&DeviceToken);
		Pool.Attach(World.Engine().GetIoDispatcher(), Desc.Gpu);
		Installed.emplace(Pool);
		Render.ExternalWaits = &Waits;
		if (Desc.bDeterministic)
		{
			World.Engine().SetDeterministic(true);
		}
	}

	~CTextureWorld () { Detach(); }

	CTextureWorld (const CTextureWorld&) = delete;
	CTextureWorld& operator= (const CTextureWorld&) = delete;

	SAssetId64 Add (uint32 N, const SSyntheticTexture& Texture)
	{
		const SAssetId64 id = TestId(N);
		World.AddAsset(id, TextureIndex, Texture.GetChunkTexts());
		return id;
	}

	CStreamableHandle Claim (SAssetId64 Id, ELoadPriority Priority = ELoadPriority::Normal)
	{
		return World.Get().Request(std::span<const SAssetId64>(&Id, 1u), Priority);
	}

	void Tick ()
	{
		World.Engine().TickGpu(Render);
		LastWaits = Waits;
		Waits.clear();
	}

	void Frame ()
	{
		World.Pump();
		Tick();
	}

	// Frames until Done holds; false after WaitSeconds.
	bool FramesUntil (TFunctionRef<bool()> Done)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(WaitSeconds);
		while (!Done())
		{
			if (std::chrono::steady_clock::now() > deadline)
			{
				return false;
			}
			Frame();
			std::this_thread::yield();
		}
		return true;
	}

	// Waits (no frame, no GPU tick) until every handle completed: ManualStep's reads are completed as they arrive.
	bool LoadsComplete (std::span<CStreamableHandle> Handles, bool bManual = false)
	{
		const auto complete = [&]
		{
			return std::all_of(
				Handles.begin(), Handles.end(), [] (const CStreamableHandle& Handle) { return Handle.IsComplete(); });
		};
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(WaitSeconds);
		while (!complete())
		{
			if (std::chrono::steady_clock::now() > deadline)
			{
				return false;
			}
			if (bManual)
			{
				(void)World.Fake.CompleteAll();
			}
			(void)World.Get().PumpUntil(
				[&] { return complete() || (bManual && World.Fake.GetPendingGroupCount() > 0u); }, 0.05);
		}
		return true;
	}

	// The renderer's detach (decision 16): the drain, the pump until idle, unregistered and removed, every resource released.
	void Detach ()
	{
		if (bDetached)
		{
			return;
		}
		bDetached = true;
		World.Handles.clear();
		bDrained = Pool.DrainForDetach(WaitSeconds);
		// As the renderer's detach: full pumps (a Wait-scope one publishes nothing and could never see the manager idle).
		bPumpedIdle = World.Get().PumpUntil([&] { return World.Get().IsIdle(); }, WaitSeconds, EPumpScope::Frame);
		bPoolIdleAtUnregister = Pool.IsIdle();
		World.Engine().UnregisterPool(Pool);
		Installed.reset();
		Pool.ReleaseAll();
		World.Engine().AttachGpuDevice(nullptr);
	}

	[[nodiscard]] uint32 SrvOf (const CStreamableHandle& Handle) const { return Pool.GetSrv(Handle.GetSlot()); }

	STlsf Tlsf;
	test::CStreamableTestWorld World;
	CFakeTextureDevice Device;
	CGpuTexturePool Pool;
	std::optional<CScopedTexturePool> Installed;
	graphics::CRenderContext Render;
	std::vector<platform::SNativeFence> Waits;
	std::vector<platform::SNativeFence> LastWaits;
	EAssetTypeIndex TextureIndex = EAssetTypeIndex::Invalid;
	int DeviceToken = 0;
	bool bDetached = false;
	bool bDrained = false;
	bool bPumpedIdle = false;             // the detach's pump ended with the manager idle
	bool bPoolIdleAtUnregister = false;   // ... and the pool idle before ReleaseAll could clear anything
};


STextureWorldDesc Scheduled (
	uint64 Seed = 1u,
	double MaxDelayMs = 0.0,
	double LateFraction = 0.0,
	double LateDelayMs = 0.0)
{
	STextureWorldDesc desc;
	desc.World.Seed = Seed;
	desc.World.MaxDelayMs = MaxDelayMs;
	desc.World.LateFraction = LateFraction;
	desc.World.LateDelayMs = LateDelayMs;
	desc.World.Name = "Texture";
	return desc;
}

STextureWorldDesc Manual ()
{
	STextureWorldDesc desc;
	desc.World.Mode = CFakeIoBackend::EMode::ManualStep;
	desc.World.Name = "Texture";
	return desc;
}

// The name the pool gives the generated checker of a failed texture (decision 18).
constexpr FStringView CheckerName = "FRT failed texture";

// The device's creates of textures since Before (one tick's issue: a texture's resource is created at its issue), the
// checker's left out.
uint32 CreatesSince (const CFakeTextureDevice& Device, size_t Before)
{
	uint32 count = 0u;
	for (size_t i = Before; i < Device.Ops.size(); ++i)
	{
		count += Device.Ops[i].Op == CFakeTextureDevice::EOp::Create && Device.Ops[i].Name != CheckerName ? 1u : 0u;
	}
	return count;
}

// The SRVs the device published, in publication order.
std::vector<uint32> PublishedSrvs (const CFakeTextureDevice& Device)
{
	std::vector<uint32> srvs;
	for (const CFakeTextureDevice::SOp& op : Device.Ops)
	{
		if (op.Op == CFakeTextureDevice::EOp::Publish)
		{
			srvs.push_back(op.Srv);
		}
	}
	return srvs;
}

uint32 CountLines (const test::CLogCapture& Capture, FStringView Needle)
{
	uint32 count = 0u;
	for (const test::CLogCapture::SEntry& entry : Capture.GetEntries())
	{
		count += entry.Line.Contains(Needle) ? 1u : 0u;
	}
	return count;
}

// Whether the fake reported the GPU groups (their sequence numbers in Gpu) out of their issue order.
bool ReportedOutOfOrder (const CFakeIoBackend& Fake, const std::set<uint64>& Gpu)
{
	std::vector<uint64> orders;
	for (const uint64 sequence : Fake.CompletionOrders())
	{
		if (Gpu.contains(sequence))
		{
			orders.push_back(sequence);
		}
	}
	return !std::is_sorted(orders.begin(), orders.end());
}
}


// ---------------- V2: order ----------------

TEST(GpuTexturePoolTest, InDeterministicModeSeededRunsPublishTheClaimOrderEveryTime)
{
	constexpr uint32 Runs = 100u;
	// Sizes from a lone tail to two mips of their own: 2 to 4 textures a tick under a 1 MiB upload budget.
	const std::vector<SSyntheticTexture> textures = {
		MakeSyntheticTexture(256u, 256u, 0u, ETextureColorSpace::Srgb, 1u),
		MakeSyntheticTexture(64u, 64u, 0u, ETextureColorSpace::Normal, 2u),
		MakeSyntheticTexture(300u, 200u, 0u, ETextureColorSpace::Linear, 3u),
		MakeSyntheticTexture(128u, 128u, 0u, ETextureColorSpace::Srgb, 4u),
		MakeSyntheticTexture(16u, 16u, 0u, ETextureColorSpace::Srgb, 5u),
		MakeSyntheticTexture(200u, 300u, 0u, ETextureColorSpace::Normal, 6u),
	};
	// Claimed over three frames, in an order that is not the ids'.
	const std::vector<std::vector<uint32>> claimsPerFrame = { { 3u, 0u }, { 5u, 1u, 4u }, { 2u } };
	std::vector<uint32> claimOrder;
	for (const std::vector<uint32>& frame : claimsPerFrame)
	{
		claimOrder.insert(claimOrder.end(), frame.begin(), frame.end());
	}
	std::set<std::vector<uint64>> completionOrders;
	for (uint32 run = 0u; run < Runs; ++run)
	{
		SCOPED_TRACE(FString::Format("seed {}", run + 1u).CStr());
		// Every run's completion order is its seed's (the fake's order keys); every tenth also has seeded delays, a few late
		// (a timed wait costs about a timer tick each, so the other runs keep the test within its time).
		const bool bDelayed = run % 10u == 0u;
		STextureWorldDesc desc = Scheduled(run + 1u, bDelayed ? 0.2 : 0.0, bDelayed ? 0.3 : 0.0, bDelayed ? 0.6 : 0.0);
		desc.Gpu.UploadBudgetMB = 1u;
		desc.bDeterministic = true;
		CTextureWorld world(desc);
		std::vector<SAssetId64> ids;
		for (uint32 i = 0u; i < textures.size(); ++i)
		{
			ids.push_back(world.Add(i + 1u, textures[i]));
		}
		std::vector<CStreamableHandle> handles(textures.size());
		world.Frame();
		for (const std::vector<uint32>& frame : claimsPerFrame)
		{
			for (const uint32 index : frame)
			{
				handles[index] = world.Claim(ids[index]);
			}
			world.Frame();
		}
		ASSERT_TRUE(world.FramesUntil([&] { return world.Pool.IsIdle() && world.World.Get().IsIdle(); }));
		std::vector<uint32> expected;
		for (const uint32 index : claimOrder)
		{
			expected.push_back(world.SrvOf(handles[index]));
		}
		EXPECT_EQ(PublishedSrvs(world.Device), expected) << "the claim order";
		const STexturePoolStats stats = world.Pool.GetStats();
		EXPECT_EQ(stats.IssueOrderBreaks, 0u);
		EXPECT_EQ(stats.ClaimOrderBreaks, 0u) << "required 0 in deterministic mode";
		EXPECT_EQ(stats.Failed, 0u);
		EXPECT_EQ(stats.Published, textures.size());
		EXPECT_EQ(world.Device.PublishedBeforeFence, 0u);
		completionOrders.insert(world.World.Fake.CompletionOrders());
		for (CStreamableHandle& handle : handles)
		{
			world.World.Handles.push_back(std::move(handle));
		}
		world.Detach();
		EXPECT_EQ(world.World.Fake.ViolationCount(), 0u);
		if (HasFatalFailure() || HasFailure())
		{
			break;
		}
	}
	EXPECT_GT(completionOrders.size(), 1u) << "the seeds changed the order the reads and writes completed in";
}

TEST(GpuTexturePoolTest, InInteractiveModeSeededRunsPublishInIssueOrderAndEachTickIssuesInClaimOrder)
{
	constexpr uint32 Runs = 100u;
	std::vector<SSyntheticTexture> textures;
	for (uint32 i = 0u; i < 7u; ++i)
	{
		textures.push_back(MakeSyntheticTexture(256u, 256u, 0u, ETextureColorSpace::Srgb, 10u + i));   // 3 a tick under 1 MiB
	}
	uint32 reordered = 0u;
	for (uint32 run = 0u; run < Runs; ++run)
	{
		SCOPED_TRACE(FString::Format("seed {}", run + 1u).CStr());
		// Seeded completion order in every run; seeded delays, some late, in every fourth (what lets a later GPU batch report
		// first; the others keep the test within its time).
		const bool bDelayed = run % 4u == 0u;
		STextureWorldDesc desc = Scheduled(run + 1u, bDelayed ? 0.3 : 0.0, bDelayed ? 0.4 : 0.0, bDelayed ? 1.0 : 0.0);
		desc.Gpu.UploadBudgetMB = 1u;
		CTextureWorld world(desc);
		std::vector<CStreamableHandle> handles;
		std::map<uint32, uint32> claimRankOfSrv;
		for (uint32 i = 0u; i < textures.size(); ++i)
		{
			handles.push_back(world.Claim(world.Add(i + 1u, textures[i])));
		}
		// Every frame: the textures it issued (its creates), in claim order, and the fake's GPU groups (those a tick issues).
		std::vector<std::vector<uint32>> issuedPerTick;
		std::set<uint64> gpuGroups;
		const auto done = [&] { return world.Pool.IsIdle() && world.World.Get().IsIdle(); };
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(WaitSeconds);
		while (!done() && std::chrono::steady_clock::now() < deadline)
		{
			const size_t before = world.Device.Ops.size();
			world.World.Pump();
			const uint64 firstGroup = world.World.Fake.GetIssuedGroupCount();
			world.Tick();
			for (uint64 group = firstGroup; group < world.World.Fake.GetIssuedGroupCount(); ++group)
			{
				gpuGroups.insert(group);
			}
			std::vector<uint32>& issued = issuedPerTick.emplace_back();
			for (size_t op = before; op < world.Device.Ops.size(); ++op)
			{
				if (world.Device.Ops[op].Op == CFakeTextureDevice::EOp::Create)
				{
					issued.push_back(world.Device.Ops[op].Srv);
				}
			}
			std::this_thread::yield();
		}
		ASSERT_TRUE(done());
		for (uint32 i = 0u; i < handles.size(); ++i)
		{
			claimRankOfSrv[world.SrvOf(handles[i])] = i;
		}
		for (const std::vector<uint32>& issued : issuedPerTick)
		{
			for (size_t i = 1u; i < issued.size(); ++i)
			{
				EXPECT_LT(claimRankOfSrv[issued[i - 1u]], claimRankOfSrv[issued[i]])
					<< "a tick issues what it issues in claim order";
			}
		}
		// Publication follows issue: the device's creates (issue order) and publications list the same textures in one order.
		std::vector<uint32> creates;
		for (const CFakeTextureDevice::SOp& op : world.Device.Ops)
		{
			if (op.Op == CFakeTextureDevice::EOp::Create)
			{
				creates.push_back(op.Srv);
			}
		}
		EXPECT_EQ(PublishedSrvs(world.Device), creates) << "publication in issue order";
		const STexturePoolStats stats = world.Pool.GetStats();
		EXPECT_EQ(stats.IssueOrderBreaks, 0u);
		EXPECT_EQ(stats.Failed, 0u);
		EXPECT_EQ(stats.Published, textures.size());
		EXPECT_EQ(world.Device.PublishedBeforeFence, 0u);
		reordered += ReportedOutOfOrder(world.World.Fake, gpuGroups) ? 1u : 0u;
		for (CStreamableHandle& handle : handles)
		{
			world.World.Handles.push_back(std::move(handle));
		}
		world.Detach();
		EXPECT_EQ(world.World.Fake.ViolationCount(), 0u);
		if (HasFailure())
		{
			break;
		}
	}
	EXPECT_GT(reordered, 0u) << "in some run the backend reported a later GPU batch first";
}


// ---------------- The upload budget (decision 7) ----------------


namespace
{
// Claims Textures in order, waits until every one is admitted, then runs Ticks GPU ticks with no Pump between (nothing
// reports meanwhile is fine: the creates count the issue); the creates of each tick.
std::vector<uint32> CreatesPerTick (
	const std::vector<SSyntheticTexture>& Textures,
	uint32 UploadBudgetMB,
	uint32 Ticks,
	uint32 FailCreates = 0u)
{
	STextureWorldDesc desc = Scheduled();
	desc.Gpu.UploadBudgetMB = UploadBudgetMB;
	CTextureWorld world(desc);
	world.Device.FailCreates = FailCreates;
	std::vector<CStreamableHandle> handles;
	for (uint32 i = 0u; i < Textures.size(); ++i)
	{
		handles.push_back(world.Claim(world.Add(i + 1u, Textures[i])));
	}
	EXPECT_TRUE(world.LoadsComplete(handles));
	std::vector<uint32> perTick;
	for (uint32 tick = 0u; tick < Ticks; ++tick)
	{
		const size_t before = world.Device.Ops.size();
		world.Tick();
		perTick.push_back(CreatesSince(world.Device, before));
	}
	for (CStreamableHandle& handle : handles)
	{
		world.World.Handles.push_back(std::move(handle));
	}
	return perTick;
}
}


TEST(GpuTexturePoolTest, TheUploadBudgetLetsOneTextureAlwaysGoAndStopsAtTheFirstThatDoesNotFitWithoutSkippingAhead)
{
	// A 512x512 chain (1.33 MiB tight) is over a 1 MiB budget alone: it goes, and nothing after it in that tick.
	EXPECT_EQ(
		CreatesPerTick({ MakeSyntheticTexture(512u, 512u), MakeSyntheticTexture(16u, 16u) }, 1u, 3u),
		(std::vector<uint32> { 1u, 1u, 0u }));
	// 600 KiB, 600 KiB, 1 KiB (one mip each): the second does not fit, and the third, which would, waits behind it.
	const SSyntheticTexture c = MakeSyntheticTexture(400u, 384u, 1u);
	const SSyntheticTexture e = MakeSyntheticTexture(16u, 16u, 1u);
	ASSERT_LE(c.Plan.TightBytes + e.Plan.TightBytes, 1024u * 1024u);
	ASSERT_GT(2u * c.Plan.TightBytes, 1024u * 1024u);
	EXPECT_EQ(CreatesPerTick({ c, c, e }, 1u, 3u), (std::vector<uint32> { 1u, 2u, 0u })) << "never skips ahead";
}

TEST(GpuTexturePoolTest, AnUploadBudgetOfOneMiBIssuesOneTextureATick)
{
	// 1 MiB of tight bytes each (512x512, one mip): every tick takes exactly one.
	const SSyntheticTexture texture = MakeSyntheticTexture(512u, 512u, 1u);
	ASSERT_EQ(texture.Plan.TightBytes, 1024u * 1024u);
	EXPECT_EQ(
		CreatesPerTick({ texture, texture, texture, texture }, 1u, 5u), (std::vector<uint32> { 1u, 1u, 1u, 1u, 0u }));
}

TEST(GpuTexturePoolTest, ATextureThatCannotBeCreatedFailsUnchargedAndTightBytesAreChargedNotTheFootprint)
{
	// The first cannot be created: it fails and is not charged, so the second still fits in the same tick.
	const SSyntheticTexture c = MakeSyntheticTexture(400u, 384u, 1u);
	EXPECT_EQ(CreatesPerTick({ c, c }, 1u, 2u, 1u), (std::vector<uint32> { 2u, 0u }))
		<< "the failed create counts as a create";
	// 65x1800, one mip: 468000 tight bytes, 921348 of footprint (rows padded from 260 to 512 bytes). Two fit 1 MiB by their
	// tight bytes and would not by their footprints.
	const SSyntheticTexture h = MakeSyntheticTexture(65u, 1800u, 1u);
	ASSERT_EQ(h.Plan.TightBytes, 468000u);
	ASSERT_GT(2u * h.Plan.FootprintBytes, 1024u * 1024u);
	EXPECT_EQ(CreatesPerTick({ h, h }, 1u, 2u), (std::vector<uint32> { 2u, 0u }));
}


// ---------------- When a texture publishes ----------------

TEST(GpuTexturePoolTest, InDeterministicModeAClaimInFrameNIsPublishedByFrameNPlusOnesTick)
{
	STextureWorldDesc desc = Scheduled(7u, 1.0, 0.5, 3.0);
	desc.bDeterministic = true;
	CTextureWorld world(desc);
	const SAssetId64 id = world.Add(1u, MakeSyntheticTexture(300u, 200u, 0u, ETextureColorSpace::Srgb, 11u));
	world.Frame();
	world.Frame();
	CStreamableHandle handle = world.Claim(id);
	EXPECT_EQ(world.Device.CountOps(CFakeTextureDevice::EOp::Publish), 0u);
	world.Frame();   // Pump(N+1) finalizes it, its tick writes it, waits for the report and publishes it
	ASSERT_TRUE(handle.IsComplete());
	EXPECT_NE(world.SrvOf(handle), InvalidSrv);
	EXPECT_EQ(world.Device.CountOps(CFakeTextureDevice::EOp::Publish), 1u);
	EXPECT_EQ(world.LastWaits.size(), 1u) << "the frame waits on the batch's fence";
	EXPECT_TRUE(world.Pool.IsIdle());
	EXPECT_EQ(world.Device.PublishedBeforeFence, 0u);
	world.World.Handles.push_back(std::move(handle));
}

TEST(GpuTexturePoolTest, InInteractiveModeATexturePublishesOnlyAfterItsBatchReported)
{
	CTextureWorld world(Manual());
	const SSyntheticTexture texture = MakeSyntheticTexture(300u, 200u, 0u, ETextureColorSpace::Linear, 12u);
	std::vector<CStreamableHandle> handles;
	handles.push_back(world.Claim(world.Add(1u, texture)));
	ASSERT_TRUE(world.LoadsComplete(handles, true));
	const HAsset slot = handles[0].GetSlot();
	EXPECT_TRUE(world.Pool.GetSlotState(slot).bQueued);
	EXPECT_FALSE(world.Pool.IsIdle());

	world.Tick();   // issued
	STexturePoolSlotState state = world.Pool.GetSlotState(slot);
	EXPECT_TRUE(state.bWritten);
	EXPECT_FALSE(state.bPublished);
	EXPECT_EQ(world.Device.CountOps(CFakeTextureDevice::EOp::Create), 1u);
	world.Tick();   // not reported: nothing to publish
	EXPECT_EQ(world.Pool.GetSrv(slot), InvalidSrv);
	EXPECT_TRUE(world.LastWaits.empty());
	EXPECT_FALSE(world.Pool.IsIdle());

	ASSERT_EQ(world.World.Fake.CompleteAll(), 1u) << "the batch reports whole";
	EXPECT_EQ(world.Pool.GetSrv(slot), InvalidSrv) << "reported, not yet published: the next tick publishes";
	world.Tick();
	EXPECT_NE(world.Pool.GetSrv(slot), InvalidSrv);
	EXPECT_TRUE(world.Pool.GetSlotState(slot).bPublished);
	ASSERT_EQ(world.LastWaits.size(), 1u);
	EXPECT_EQ(test::GetFakeFenceCompletedValue(world.LastWaits[0]), world.LastWaits[0].Value)
		<< "its fence was reached";
	EXPECT_EQ(world.Device.PublishedBeforeFence, 0u);
	EXPECT_EQ(world.Pool.TakePublishedCount(), 1u);
	EXPECT_EQ(world.Pool.TakePublishedCount(), 0u);
	EXPECT_TRUE(world.Pool.IsIdle());
	world.World.Handles = std::move(handles);
}

TEST(GpuTexturePoolTest, InDeterministicModeABatchNotReportedInTimeIsLoggedAndCountedOnceAndPublishesWhenItReports)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "the deterministic wait's bound is shortened through a dev seam (decision 9's 30 s otherwise)";
#else
	// Decision 9's bound, shortened to 50 ms for the first tick (the backend never reports in time: ManualStep reports only
	// when told).
	struct SShortTimeout
	{
		double Before = graphics::SetDeterministicBatchTimeoutForTest(0.05);
		~SShortTimeout () { (void)graphics::SetDeterministicBatchTimeoutForTest(Before); }
	} timeout;
	// Two textures of 600 KiB under a 1 MiB upload budget: each tick issues one, so the second tick has a batch of its own.
	STextureWorldDesc desc = Manual();
	desc.Gpu.UploadBudgetMB = 1u;
	CTextureWorld world(desc);
	const SSyntheticTexture texture = MakeSyntheticTexture(400u, 384u, 1u, ETextureColorSpace::Srgb, 13u);
	ASSERT_GT(2u * texture.Plan.TightBytes, 1024u * 1024u);
	std::vector<CStreamableHandle> handles;
	handles.push_back(world.Claim(world.Add(1u, texture)));
	handles.push_back(world.Claim(world.Add(2u, texture)));
	ASSERT_TRUE(world.LoadsComplete(handles, true));
	const HAsset first = handles[0].GetSlot();
	const HAsset second = handles[1].GetSlot();
	world.World.Engine().SetDeterministic(true);
	test::CLogCapture capture;
	constexpr FStringView TimeoutLine = "GPU texture writes not reported after";

	world.Tick();   // the first issued; the wait gives up: one line naming the bound it waited, one timeout, nothing published
	EXPECT_EQ(CountLines(capture, TimeoutLine), 1u);
	EXPECT_EQ(CountLines(capture, "GPU texture writes not reported after 0.05 s: batch"), 1u)
		<< "the line names the bound";
	EXPECT_EQ(world.Pool.GetStats().ReportTimeouts, 1u) << "what a scripted run's exit code 1 reads (decision 9)";
	EXPECT_EQ(world.Pool.GetSrv(first), InvalidSrv);
	EXPECT_TRUE(world.Pool.GetSlotState(first).bWritten);
	EXPECT_TRUE(world.Pool.GetSlotState(second).bQueued);

	// The second tick issues the second texture and waits for that batch alone, now under a long bound, while a helper
	// reports it: the first batch is never waited for again. Were it waited for, the tick would take the whole bound (the
	// first batch never reports meanwhile) and count it again.
	constexpr double LongBound = 5.0;
	(void)graphics::SetDeterministicBatchTimeoutForTest(LongBound);
	const uint64 secondGroup = world.World.Fake.GetIssuedGroupCount();
	std::jthread reporter([&world, secondGroup]
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(WaitSeconds);
		while (world.World.Fake.GetIssuedGroupCount() <= secondGroup && std::chrono::steady_clock::now() < deadline)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		(void)world.World.Fake.CompleteGroup(secondGroup);
	});
	const auto tickStart = std::chrono::steady_clock::now();
	world.Tick();
	const double tickSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - tickStart).count();
	reporter.join();
	EXPECT_LT(tickSeconds, LongBound / 2.0) << "the tick waited for the first batch again";
	EXPECT_EQ(world.Pool.GetStats().ReportTimeouts, 1u) << "the first batch is not counted again";
	EXPECT_EQ(CountLines(capture, TimeoutLine), 1u);
	EXPECT_EQ(world.Pool.GetSrv(first), InvalidSrv) << "the first batch has not reported";
	EXPECT_EQ(world.Pool.GetSrv(second), InvalidSrv) << "reported, but published in issue order, behind the first";
	EXPECT_TRUE(world.Pool.GetSlotState(second).bWritten);

	ASSERT_EQ(world.World.Fake.CompleteAll(), 1u);
	world.Tick();   // the first reported late: both published as in interactive mode, in issue order
	EXPECT_NE(world.Pool.GetSrv(first), InvalidSrv);
	EXPECT_NE(world.Pool.GetSrv(second), InvalidSrv);
	EXPECT_EQ(
		PublishedSrvs(world.Device), (std::vector<uint32> { world.Pool.GetSrv(first), world.Pool.GetSrv(second) }));
	EXPECT_EQ(world.Device.PublishedBeforeFence, 0u);
	EXPECT_TRUE(world.Pool.IsIdle());
	const STexturePoolStats stats = world.Pool.GetStats();
	EXPECT_EQ(stats.ReportTimeouts, 1u);
	EXPECT_EQ(stats.Failed, 0u);
	EXPECT_EQ(stats.IssueOrderBreaks, 0u);
	EXPECT_EQ(CountLines(capture, TimeoutLine), 1u);

	// A new attach starts the count anew (STexturePoolStats counts since the pool was attached).
	world.Pool.Attach(world.World.Engine().GetIoDispatcher(), SGpuResidencyDesc {});
	EXPECT_EQ(world.Pool.GetStats().ReportTimeouts, 0u);
	world.World.Handles = std::move(handles);
#endif
}

TEST(GpuTexturePoolTest, EveryChunkKindLandsInItsSubresourcesAsTheTextureHoldsThem)
{
	// 2048x2050: mip 0 passes 16 MiB, so it is two bands (2048 rows and 2); mips 1 to 4 have chunks of their own; the rest
	// share the Tail. And a second texture whose every mip is in the Tail.
	const SSyntheticTexture banded = MakeSyntheticTexture(2048u, 2050u, 0u, ETextureColorSpace::Srgb, 21u);
	const SSyntheticTexture tail = MakeSyntheticTexture(40u, 24u, 0u, ETextureColorSpace::Normal, 22u);
	ASSERT_EQ(banded.Plan.Mips[0].BulkCount, 2u);
	ASSERT_EQ(tail.Plan.Chunks.size(), 1u);
	STextureWorldDesc desc = Scheduled();
	desc.bDeterministic = true;
	CTextureWorld world(desc);
	std::vector<CStreamableHandle> handles;
	handles.push_back(world.Claim(world.Add(1u, banded)));
	handles.push_back(world.Claim(world.Add(2u, tail)));
	ASSERT_TRUE(world.FramesUntil([&] { return world.Pool.IsIdle() && world.World.Get().IsIdle(); }));
	for (uint32 i = 0u; i < handles.size(); ++i)
	{
		const SSyntheticTexture& texture = i == 0u ? banded : tail;
		const CFakeTextureDevice::STexture* const gpu = world.Device.FindBySrv(world.SrvOf(handles[i]));
		ASSERT_NE(gpu, nullptr);
		for (uint32 mip = 0u; mip < texture.Plan.MipCount; ++mip)
		{
			EXPECT_TRUE(gpu->Gpu->ReadTight(mip) == texture.TightMips[mip]) << "texture " << i << ", mip " << mip;
		}
		EXPECT_EQ(gpu->ColorSpace, i == 0u ? ETextureColorSpace::Srgb : ETextureColorSpace::Normal);
	}
	EXPECT_EQ(world.Pool.GetStats().UploadedBytes, banded.Plan.TightBytes + tail.Plan.TightBytes);
	world.World.Handles = std::move(handles);
}


// ---------------- Release, eviction, the epoch (V3, V5, decisions 12, 13, 33, 49) ----------------

TEST(GpuTexturePoolTest, AClaimReleasedToCachedStaysResidentAndTrimPoolReleasesItsResourceInTheNextTick)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "CEngineAccess::TrimPool is a dev seam (decision 49)";
#else
	CTextureWorld world(Scheduled());
	const SSyntheticTexture texture = MakeSyntheticTexture(128u, 128u, 0u, ETextureColorSpace::Srgb, 31u);
	const SAssetId64 a = world.Add(1u, texture);
	const SAssetId64 b = world.Add(2u, MakeSyntheticTexture(64u, 64u, 0u, ETextureColorSpace::Srgb, 32u));
	CStreamableHandle ha = world.Claim(a);
	ASSERT_TRUE(world.FramesUntil([&] { return world.Pool.IsIdle() && ha.IsComplete(); }));
	const HAsset slot = ha.GetSlot();
	const uint32 srv = world.Pool.GetSrv(slot);
	ASSERT_NE(srv, InvalidSrv);
	EXPECT_EQ(world.Pool.GetResidentBytes(), texture.Plan.FootprintBytes);
	const uint64 published = world.Pool.GetResidencyEpoch();

	// The version change: the new texture claimed, the superseded one released - Cached, still resident.
	CStreamableHandle hb = world.Claim(b);
	ha.Release();
	ASSERT_TRUE(world.FramesUntil([&]
	{
		return world.Pool.IsIdle() && hb.IsComplete() && world.World.StateOf(slot) == EAssetState::Cached;
	}));
	EXPECT_EQ(world.Pool.GetSrv(slot), srv) << "a Cached texture stays resident";
	EXPECT_EQ(world.Pool.GetResidencyEpoch(), published + 1u)
		<< "b's publication moved it; a's release to Cached did not";

	const size_t before = world.Device.Ops.size();
	const uint64 freed =
		test::CStreamableTestAccess::Engine(world.World.Get()).TrimPool(world.Pool, ~0ull, ETrimReason::Budget);
	EXPECT_EQ(freed, texture.Plan.FootprintBytes);
	EXPECT_EQ(world.Pool.GetSrv(slot), InvalidSrv) << "gone at once";
	EXPECT_FALSE(assets::detail::FindResident(a).IsValid());
	EXPECT_EQ(world.Pool.GetResidentBytes(), world.Pool.GetSlotState(hb.GetSlot()).Bytes)
		<< "its charge dropped at once";
	EXPECT_EQ(world.Pool.GetResidencyEpoch(), published + 2u) << "a published resource's removal moves it";
	EXPECT_EQ(world.Device.CountOps(CFakeTextureDevice::EOp::Release), 0u) << "the resource goes in the next tick";
	world.Tick();
	ASSERT_EQ(world.Device.Ops.size(), before + 1u);
	EXPECT_EQ(world.Device.Ops.back().Op, CFakeTextureDevice::EOp::Release);
	EXPECT_EQ(world.Device.Ops.back().Srv, srv);
	EXPECT_NE(world.Pool.GetSrv(hb.GetSlot()), InvalidSrv) << "the claimed one stays";
	world.World.Handles.push_back(std::move(hb));
#endif
}

TEST(GpuTexturePoolTest, UnderASmallBudgetTheManagerEvictsCachedTexturesInOrderAndAReclaimLoadsOneAgain)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP() << "CGpuTexturePool::SetBudgetBytesForTest is a dev seam (decision 33)";
#else
	CTextureWorld world(Scheduled());
	const SSyntheticTexture big = MakeSyntheticTexture(256u, 256u, 0u, ETextureColorSpace::Srgb, 41u);
	const SSyntheticTexture mid = MakeSyntheticTexture(128u, 128u, 0u, ETextureColorSpace::Srgb, 42u);
	const SSyntheticTexture smallTexture = MakeSyntheticTexture(64u, 64u, 0u, ETextureColorSpace::Srgb, 43u);
	const SAssetId64 c = world.Add(1u, big);   // released first: the oldest
	const SAssetId64 a = world.Add(2u, mid);
	const SAssetId64 b = world.Add(3u, smallTexture);
	const SAssetId64 d = world.Add(4u, big);   // the new claim
	CStreamableHandle hc = world.Claim(c);
	CStreamableHandle ha = world.Claim(a);
	CStreamableHandle hb = world.Claim(b);
	ASSERT_TRUE(world.FramesUntil([&]
	{
		return world.Pool.IsIdle() && hc.IsComplete() && ha.IsComplete() && hb.IsComplete();
	}));
	const std::map<uint32, SAssetId64> idOfSrv = {
		{ world.SrvOf(hc), c },
		{ world.SrvOf(ha), a },
		{ world.SrvOf(hb), b }
	};
	// The models stop drawing and their material entries release their claims, at different frames (decision 12 (b)).
	hc.Release();
	world.Frame();
	world.Frame();
	ha.Release();
	world.Frame();
	world.Frame();
	hb.Release();
	world.Frame();
	world.Frame();
	const uint64 cached = big.Plan.FootprintBytes + mid.Plan.FootprintBytes + smallTexture.Plan.FootprintBytes;
	ASSERT_EQ(world.Pool.GetResidentBytes(), cached);

	// A budget that takes d only once one Cached texture went: the manager evicts the oldest, c.
	const uint64 budget = big.Plan.FootprintBytes + mid.Plan.FootprintBytes + smallTexture.Plan.FootprintBytes;
	world.Pool.SetBudgetBytesForTest(budget);
	EXPECT_EQ(world.Pool.GetBudgetBytes(), budget);
	CStreamableHandle hd = world.Claim(d);
	bool bWithin = true;
	ASSERT_TRUE(world.FramesUntil([&]
	{
		bWithin = bWithin && world.Pool.GetResidentBytes() <= budget;
		return world.Pool.IsIdle() && hd.IsComplete() && world.World.Get().IsIdle();
	}));
	EXPECT_TRUE(bWithin) << "resident within the budget after every frame";
	EXPECT_NE(world.SrvOf(hd), InvalidSrv);
	EXPECT_FALSE(assets::detail::FindResident(c).IsValid()) << "the longest unused went first";
	EXPECT_TRUE(assets::detail::FindResident(a).IsValid());
	EXPECT_TRUE(assets::detail::FindResident(b).IsValid());

	// Tighter: the rest go, in decision 8's order (last used oldest first), and the claimed one stays.
	world.Pool.SetBudgetBytesForTest(big.Plan.FootprintBytes);
	world.Frame();
	world.Frame();
	EXPECT_EQ(world.Pool.GetResidentBytes(), big.Plan.FootprintBytes);
	std::vector<SAssetId64> released;
	for (const CFakeTextureDevice::SOp& op : world.Device.Ops)
	{
		if (op.Op == CFakeTextureDevice::EOp::Release && idOfSrv.contains(op.Srv))
		{
			released.push_back(idOfSrv.at(op.Srv));
		}
	}
	EXPECT_EQ(released, std::vector<SAssetId64>({ c, a, b }));
	EXPECT_NE(world.SrvOf(hd), InvalidSrv);

	// A re-claim of an evicted texture loads it anew: read, decoded, finalized, written and published again.
	world.Pool.SetBudgetBytesForTest(0u);
	EXPECT_EQ(world.Pool.GetBudgetBytes(), 1344ull * 1024ull * 1024ull) << "(2048 - 128) MB x 0.7, decision 8";
	const uint64 readsBefore = world.World.Fake.GetIssuedGroupCount();
	const uint32 creates = world.Device.CountOps(CFakeTextureDevice::EOp::Create);
	CStreamableHandle again = world.Claim(c);
	ASSERT_TRUE(world.FramesUntil([&] { return world.Pool.IsIdle() && again.IsComplete(); }));
	EXPECT_FALSE(again.HasFailures());
	EXPECT_NE(world.SrvOf(again), InvalidSrv);
	EXPECT_GT(world.World.Fake.GetIssuedGroupCount(), readsBefore) << "read again";
	EXPECT_EQ(world.Device.CountOps(CFakeTextureDevice::EOp::Create), creates + 1u) << "a new resource";
	EXPECT_EQ(world.Pool.GetStats().Failed, 0u);
	world.World.Handles.push_back(std::move(hd));
	world.World.Handles.push_back(std::move(again));
#endif
}


namespace
{
// Forwards to the pool and records, for every bulk block admitted, where it is and its live serial (decision 3's check
// that the pool frees a texture's blocks once its write reported).
class CBlockWatch final : public ITexturePool
{
public:
	explicit CBlockWatch (CGpuTexturePool& InPool)
		: Pool(InPool)
	{}


	struct SBlock
	{
		const void* Data = nullptr;
		uint64 Size = 0u;
		uint64 Serial = 0u;
	};


	virtual FStringLiteral GetName () const override { return Pool.GetName(); }
	virtual uint64 GetBudgetBytes () const override { return Pool.GetBudgetBytes(); }
	virtual uint64 GetResidentBytes () const override { return Pool.GetResidentBytes(); }
	virtual void TickCpu (const SResidencyContext& Context) override { Pool.TickCpu(Context); }

	virtual void TickGpu (const SResidencyContext& Context, graphics::CRenderContext& Render) override
	{
		Pool.TickGpu(Context, Render);
	}

	virtual uint64 Trim (uint64 Bytes, ETrimReason Reason) override { return Pool.Trim(Bytes, Reason); }
	virtual bool IsIdle () const override { return Pool.IsIdle(); }

	virtual void Admit (
		HAsset Owner,
		SIssueOrder Order,
		const graphics::STexture& Desc,
		std::span<const SCookedTextureMip> Mips,
		std::vector<SAssetHeapBlock>&& Bulk) override
	{
		for (const SAssetHeapBlock& block : Bulk)
		{
			Blocks.push_back(SBlock {
				block.GetData(), block.GetSize(), CAssetHeap::GetLiveSerial(block.GetData(), block.GetSize())
			});
		}
		++Admits;
		Pool.Admit(Owner, Order, Desc, Mips, std::move(Bulk));
	}

	virtual void Remove (HAsset Owner) override { Pool.Remove(Owner); }
	virtual void CancelReplacement (HAsset Owner) override { Pool.CancelReplacement(Owner); }
	virtual bool IsCopyCurrent (HAsset Owner) const override { return Pool.IsCopyCurrent(Owner); }
	virtual STexturePoolSlotState GetSlotState (HAsset Owner) const override { return Pool.GetSlotState(Owner); }
	virtual STexturePoolStats GetStats () const override { return Pool.GetStats(); }

	[[nodiscard]] uint32 CountLive () const
	{
		uint32 live = 0u;
		for (const SBlock& block : Blocks)
		{
			live += block.Serial != 0u && CAssetHeap::GetLiveSerial(block.Data, block.Size) == block.Serial ? 1u : 0u;
		}
		return live;
	}

	CGpuTexturePool& Pool;
	std::vector<SBlock> Blocks;
	uint32 Admits = 0u;   // every Admit, a reload's shadow's included (each finalized texture's)
};
}


TEST(GpuTexturePoolTest, AfterPublicationATexturesBulkBlocksAreFreedAndTheStagingFigureReturnsToZero)
{
	CTextureWorld world(Manual());
	CBlockWatch watch(world.Pool);
	world.Installed.reset();
	world.Installed.emplace(watch);
	const SSyntheticTexture texture = MakeSyntheticTexture(300u, 200u, 0u, ETextureColorSpace::Srgb, 51u);
	std::vector<CStreamableHandle> handles;
	handles.push_back(world.Claim(world.Add(1u, texture)));
	ASSERT_TRUE(world.LoadsComplete(handles, true));
	ASSERT_EQ(watch.Blocks.size(), 3u);
	EXPECT_EQ(watch.CountLive(), 3u) << "held for the upload";
	EXPECT_EQ(world.Pool.GetStats().StagingBytes, texture.GetBulkBytes());
	world.Tick();
	EXPECT_EQ(watch.CountLive(), 3u) << "the write reads them until it reports";
	(void)world.World.Fake.CompleteAll();
	world.Tick();
	EXPECT_NE(world.SrvOf(handles[0]), InvalidSrv);
	EXPECT_EQ(watch.CountLive(), 0u) << "freed once the write reported";
	const STexturePoolStats stats = world.Pool.GetStats();
	EXPECT_EQ(stats.StagingBytes, 0u);
	EXPECT_EQ(stats.PeakStagingBytes, texture.GetBulkBytes());
	EXPECT_EQ(world.World.Fake.ViolationCount(), 0u);
	world.World.Handles = std::move(handles);
	world.Installed.reset();
	world.Installed.emplace(world.Pool);
}

TEST(GpuTexturePoolTest, ACancelAtTheBarrierRequeuesTheTextureWithItsBlocksAndResourceAndPublishesItOnce)
{
	CTextureWorld world(Manual());
	CBlockWatch watch(world.Pool);
	world.Installed.reset();
	world.Installed.emplace(watch);
	std::vector<CStreamableHandle> handles;
	handles.push_back(world.Claim(world.Add(1u, MakeSyntheticTexture(300u, 200u, 0u, ETextureColorSpace::Srgb, 52u))));
	ASSERT_TRUE(world.LoadsComplete(handles, true));
	world.Tick();
	ASSERT_EQ(world.Device.CountOps(CFakeTextureDevice::EOp::Create), 1u);
	world.World.Dispatcher.CancelAll();   // the barrier's cancel; ManualStep reports the cancelled groups at once
	world.Tick();                         // the report: back in the queue, then issued again into the same resource
	EXPECT_EQ(world.Device.CountOps(CFakeTextureDevice::EOp::Create), 1u) << "its resource kept";
	EXPECT_EQ(watch.CountLive(), 3u) << "its blocks kept";
	EXPECT_EQ(world.Pool.GetStats().Failed, 0u);
	EXPECT_FALSE(world.Pool.GetSlotState(handles[0].GetSlot()).bPublished);
	(void)world.World.Fake.CompleteAll();
	world.Tick();
	EXPECT_NE(world.SrvOf(handles[0]), InvalidSrv);
	EXPECT_EQ(world.Device.CountOps(CFakeTextureDevice::EOp::Publish), 1u) << "published once";
	EXPECT_EQ(watch.CountLive(), 0u);
	world.World.Handles = std::move(handles);
	world.Installed.reset();
	world.Installed.emplace(world.Pool);
}

TEST(GpuTexturePoolTest, TexturesIssuedAgainAfterABarrierCancelCountTheirBytesOnceAndBreakNoClaimOrder)
{
	// Two textures in one batch, in claim order, both cancelled at the barrier and issued again in that order: no claim-order
	// break (the second issue is no reorder of first claims), and the uploaded figure counts each texture's tight bytes once.
	CTextureWorld world(Manual());
	const SSyntheticTexture first = MakeSyntheticTexture(96u, 64u, 0u, ETextureColorSpace::Srgb, 53u);
	const SSyntheticTexture second = MakeSyntheticTexture(64u, 40u, 0u, ETextureColorSpace::Linear, 54u);
	std::vector<CStreamableHandle> handles;
	handles.push_back(world.Claim(world.Add(1u, first)));
	handles.push_back(world.Claim(world.Add(2u, second)));
	ASSERT_TRUE(world.LoadsComplete(handles, true));
	world.Tick();
	ASSERT_EQ(world.Device.CountOps(CFakeTextureDevice::EOp::Create), 2u) << "both issued in one tick";
	EXPECT_EQ(world.Pool.GetStats().UploadedBytes, 0u) << "nothing written yet";
	world.World.Dispatcher.CancelAll();   // the barrier's cancel; ManualStep reports the cancelled groups at once
	world.Tick();                         // both back in the queue at their places, then issued again in one batch
	EXPECT_EQ(world.Device.CountOps(CFakeTextureDevice::EOp::Create), 2u) << "their resources kept";
	EXPECT_EQ(world.Pool.GetStats().UploadedBytes, 0u) << "a cancelled write wrote nothing";
	ASSERT_EQ(world.World.Fake.CompleteAll(), 1u);
	world.Tick();
	EXPECT_NE(world.SrvOf(handles[0]), InvalidSrv);
	EXPECT_NE(world.SrvOf(handles[1]), InvalidSrv);
	EXPECT_EQ(PublishedSrvs(world.Device), (std::vector<uint32> { world.SrvOf(handles[0]), world.SrvOf(handles[1]) }));
	const STexturePoolStats stats = world.Pool.GetStats();
	EXPECT_EQ(stats.Failed, 0u);
	EXPECT_EQ(stats.Published, 2u);
	EXPECT_EQ(stats.IssueOrderBreaks, 0u);
	EXPECT_EQ(stats.ClaimOrderBreaks, 0u) << "issuing the cancelled textures again reorders no first claim";
	EXPECT_EQ(stats.UploadedBytes, first.Plan.TightBytes + second.Plan.TightBytes) << "each texture's tight bytes once";
	world.World.Handles = std::move(handles);
}

TEST(GpuTexturePoolTest, AWriteInFlightAtRemoveIsReleasedOnlyAfterItsBatchReports)
{
	// A budget of 102 KiB ((129 - 128) MB x 0.1), below the texture's footprint: once nothing holds it, the manager's step 8
	// evicts it - while its write is in flight.
	STextureWorldDesc desc = Manual();
	desc.Gpu.DeterministicGpuBudgetMB = 129u;
	desc.Gpu.IoStagingMB = 128u;
	desc.Gpu.GpuTextureShare = 0.1f;
	CTextureWorld world(desc);
	ASSERT_EQ(world.Pool.GetBudgetBytes(), 102u * 1024u);
	std::vector<CStreamableHandle> handles;
	const SAssetId64 id = world.Add(1u, MakeSyntheticTexture(300u, 200u, 0u, ETextureColorSpace::Srgb, 53u));
	handles.push_back(world.Claim(id));
	ASSERT_TRUE(world.LoadsComplete(handles, true));
	ASSERT_GT(world.Pool.GetResidentBytes(), world.Pool.GetBudgetBytes()) << "held: over budget, and not evicted";
	world.Tick();   // in flight
	handles.clear();
	world.World.Pump();   // step 1: zero refs, Cached; step 8: evicted (Remove while the write is in flight)
	EXPECT_FALSE(assets::detail::FindResident(id).IsValid());
	EXPECT_EQ(world.Pool.GetResidentBytes(), 0u) << "the charge drops at once";
	world.Tick();
	world.Tick();
	EXPECT_EQ(world.Device.CountOps(CFakeTextureDevice::EOp::Release), 0u) << "still being written";
	EXPECT_FALSE(world.Pool.IsIdle());
	(void)world.World.Fake.CompleteAll();
	world.Tick();
	world.Tick();
	EXPECT_EQ(world.Device.CountOps(CFakeTextureDevice::EOp::Release), 1u);
	EXPECT_EQ(world.Device.CountOps(CFakeTextureDevice::EOp::Publish), 0u) << "never published";
	EXPECT_EQ(world.Device.CountWritesAfterRelease(), 0u);
	EXPECT_TRUE(world.Pool.IsIdle());
	EXPECT_EQ(world.World.Fake.ViolationCount(), 0u);
}

TEST(GpuTexturePoolTest, TheDetachDrainLeavesNothingQueuedInFlightOrAliveAndATextureFinalizedDuringItLeavesThePoolIdle)
{
	STextureWorldDesc desc = Scheduled();
	desc.Gpu.UploadBudgetMB = 1u;
	CTextureWorld world(desc);
	std::vector<SAssetId64> ids;
	for (uint32 i = 0u; i < 4u; ++i)
	{
		ids.push_back(world.Add(i + 1u, MakeSyntheticTexture(512u, 512u, 1u, ETextureColorSpace::Srgb, 60u + i)));
	}
	const SAssetId64 late = world.Add(9u, MakeSyntheticTexture(64u, 64u, 0u, ETextureColorSpace::Srgb, 69u));
	const FString lateFile = world.World.FileOf(late);
	// GPU writes report 50 ms after their issue; the late texture's reads 300 ms after theirs.
	world.World.Fake.SetFaultHook([lateFile] (const CFakeIoBackend::SReadInfo& Read)
	{
		CFakeIoBackend::SReadFault fault;
		fault.ExtraDelayMs = Read.Path.IsEmpty() ? 50.0 : (Read.Path == lateFile.View() ? 300.0 : 0.0);
		return fault;
	});
	std::vector<CStreamableHandle> handles;
	for (const SAssetId64 id : ids)
	{
		handles.push_back(world.Claim(id));
	}
	ASSERT_TRUE(world.LoadsComplete(handles));
	world.Tick();   // one texture a tick: one in flight, three queued
	ASSERT_EQ(world.Device.CountOps(CFakeTextureDevice::EOp::Create), 1u);
	handles.push_back(world.Claim(late));
	ASSERT_FALSE(handles.back().IsComplete());

	world.Detach();
	EXPECT_TRUE(world.bDrained) << "the batch in flight reported within the drain";
	EXPECT_TRUE(handles.back().IsComplete() || handles.back().HasFailures()) << "it finalized during the detach's pump";
	EXPECT_TRUE(world.bPumpedIdle) << "the detach's pump ended idle, within its bound";
	EXPECT_TRUE(world.bPoolIdleAtUnregister) << "refused while detaching: nothing queued when the pool unregistered";
	EXPECT_TRUE(world.Pool.IsIdle());
	EXPECT_EQ(world.Device.GetLiveCount(), 0u) << "no resource left";
	EXPECT_EQ(world.Device.CountOps(CFakeTextureDevice::EOp::Publish), 0u) << "nothing publishes during a detach";
	EXPECT_EQ(world.Device.CountWritesAfterRelease(), 0u);
	const STexturePoolStats stats = world.Pool.GetStats();
	EXPECT_EQ(stats.StagingBytes, 0u);
	EXPECT_EQ(stats.PendingCount, 0u);
	EXPECT_EQ(world.Pool.GetResidentBytes(), 0u);
	handles.clear();
	world.World.ShutDown();
	EXPECT_EQ(world.World.Fake.ViolationCount(), 0u);
}

TEST(GpuTexturePoolTest, AfterADetachDrainThatTimedOutALateReportReleasesTheTextureAndNeverPublishesIt)
{
	CTextureWorld world(Manual());
	std::vector<CStreamableHandle> handles;
	handles.push_back(world.Claim(world.Add(1u, MakeSyntheticTexture(300u, 200u, 0u, ETextureColorSpace::Srgb, 54u))));
	ASSERT_TRUE(world.LoadsComplete(handles, true));
	world.Tick();   // its write in flight; nothing completes it during the detach
	ASSERT_EQ(world.Device.CountOps(CFakeTextureDevice::EOp::Create), 1u);

	// The renderer's detach (decision 16) with a drain that gives up while the write is in flight (a backend that hangs).
	world.bDetached = true;
	handles.clear();
	EXPECT_FALSE(world.Pool.DrainForDetach(0.05)) << "the write is still in flight";
	world.World.Engine().UnregisterPool(world.Pool);
	world.Installed.reset();
	world.Pool.ReleaseAll();
	EXPECT_EQ(world.Device.GetLiveCount(), 1u) << "the resource being written stays until its write reports";

	// The write reports late; the pool is attached again (a renderer's next AttachAssets) and ticks.
	(void)world.World.Fake.CompleteAll();
	world.World.Engine().RegisterPool(world.Pool);
	world.Pool.Attach(world.World.Engine().GetIoDispatcher(), SGpuResidencyDesc {});
	world.Installed.emplace(world.Pool);
	world.Frame();
	world.Frame();
	EXPECT_EQ(world.Device.CountOps(CFakeTextureDevice::EOp::Publish), 0u)
		<< "a texture whose owner went never publishes";
	EXPECT_EQ(world.Device.GetLiveCount(), 0u) << "its resource released once its write reported";
	EXPECT_EQ(world.Device.CountWritesAfterRelease(), 0u);
	EXPECT_EQ(world.Device.Violations, 0u);
	EXPECT_TRUE(world.Pool.IsIdle());
	EXPECT_EQ(world.Pool.GetResidentBytes(), 0u);
	const STexturePoolStats stats = world.Pool.GetStats();
	EXPECT_EQ(stats.StagingBytes, 0u);
	EXPECT_EQ(stats.Failed, 0u);
	EXPECT_EQ(stats.PendingCount, 0u);
	world.bDetached = false;   // attached again: the destructor detaches as after any attach
}


// ---------------- Reloads (decision 19) ----------------


namespace
{
// Replaces Id's chunks with Texture's and has the manager notice (a saved image's rebuild, §9.1).
void ChangeTexture (CTextureWorld& World, SAssetId64 Id, const SSyntheticTexture& Texture)
{
	World.World.SetChunks(Id, Texture.GetChunkTexts());
	World.World.Republish(Id);
	World.World.Catalog.MarkChanged(Id);
}

STextureWorldDesc ManualDevWorld ()
{
	STextureWorldDesc desc = Manual();
	desc.World.bProvider = true;
	return desc;
}

// Completes the groups the fake was given in [First, End), or (bAllBut) every other one: a GPU batch the test holds in
// flight while a shadow's reads complete.
void CompleteGroups (CFakeIoBackend& Fake, uint64 First, uint64 End, bool bAllBut = false)
{
	for (uint64 group = 0u; group < Fake.GetIssuedGroupCount(); ++group)
	{
		if ((group >= First && group < End) != bAllBut)
		{
			(void)Fake.CompleteGroup(group);
		}
	}
}
}


TEST(GpuTexturePoolTest, AReloadKeepsTheOldTexturePublishedUntilTheNewOnePublishesThenReleasesIt)
{
	CTextureWorld world(ManualDevWorld());
	const SAssetId64 id = world.Add(1u, MakeSyntheticTexture(64u, 64u, 0u, ETextureColorSpace::Srgb, 71u));
	std::vector<CStreamableHandle> handles;
	handles.push_back(world.Claim(id));
	ASSERT_TRUE(world.LoadsComplete(handles, true));
	world.Tick();
	(void)world.World.Fake.CompleteAll();
	world.Tick();
	const HAsset slot = handles[0].GetSlot();
	const uint32 oldSrv = world.Pool.GetSrv(slot);
	ASSERT_NE(oldSrv, InvalidSrv);
	const uint64 epoch = world.Pool.GetResidencyEpoch();

	const SSyntheticTexture next = MakeSyntheticTexture(128u, 64u, 0u, ETextureColorSpace::Srgb, 72u);
	ChangeTexture(world, id, next);
	world.World.Pump();   // the change: a shadow at High
	ASSERT_TRUE(world.World.Get().PumpUntil([&]
	{
		(void)world.World.Fake.CompleteAll();
		return world.Pool.GetSlotState(slot).bQueued;
	}, WaitSeconds)) << "the shadow finalized and was admitted for its owner";
	world.World.Pump();   // step 7: the swap; the old payload unloads bSwapped
	EXPECT_EQ(world.World.Get().GetChanges().size(), 1u);
	EXPECT_EQ(world.Pool.GetSrv(slot), oldSrv) << "the old texture stays until the new one publishes";
	world.Tick();   // the replacement is written
	EXPECT_EQ(world.Pool.GetSrv(slot), oldSrv);
	EXPECT_EQ(world.Device.CountOps(CFakeTextureDevice::EOp::Release), 0u);
	(void)world.World.Fake.CompleteAll();
	world.Tick();   // published: the owner switches, the old resource goes
	const uint32 newSrv = world.Pool.GetSrv(slot);
	EXPECT_NE(newSrv, InvalidSrv);
	EXPECT_NE(newSrv, oldSrv);
	EXPECT_EQ(world.Pool.GetResidencyEpoch(), epoch + 1u);
	EXPECT_EQ(world.Device.CountOps(CFakeTextureDevice::EOp::Release), 1u);
	EXPECT_EQ(world.Device.Ops.back().Srv, oldSrv);
	EXPECT_EQ(world.Pool.GetResidentBytes(), next.Plan.FootprintBytes);
	const STexturePoolStats stats = world.Pool.GetStats();
	EXPECT_EQ(stats.Replaced, 1u);
	EXPECT_EQ(stats.Published, 1u) << "one distinct texture";
	EXPECT_EQ(stats.Claimed, 1u);
	world.World.Handles = std::move(handles);
}

TEST(GpuTexturePoolTest, AShadowFreedUnswappedLeavesThePublishedTextureUntouched)
{
	CTextureWorld world(ManualDevWorld());
	const SAssetId64 id = world.Add(1u, MakeSyntheticTexture(64u, 64u, 0u, ETextureColorSpace::Srgb, 73u));
	std::vector<CStreamableHandle> handles;
	handles.push_back(world.Claim(id));
	ASSERT_TRUE(world.LoadsComplete(handles, true));
	world.Tick();
	(void)world.World.Fake.CompleteAll();
	world.Tick();
	const HAsset slot = handles[0].GetSlot();
	const uint32 srv = world.Pool.GetSrv(slot);
	const uint64 charge = world.Pool.GetResidentBytes();

	ChangeTexture(world, id, MakeSyntheticTexture(128u, 64u, 0u, ETextureColorSpace::Srgb, 74u));
	world.World.Pump();
	ASSERT_TRUE(world.World.Get().PumpUntil([&]
	{
		(void)world.World.Fake.CompleteAll();
		return world.Pool.GetSlotState(slot).bQueued;
	}, WaitSeconds));
	EXPECT_GT(world.Pool.GetResidentBytes(), charge) << "the replacement is charged while it waits";
	const SSyntheticTexture third = MakeSyntheticTexture(32u, 32u, 0u, ETextureColorSpace::Srgb, 75u);
	ChangeTexture(world, id, third);
	world.World.Pump();   // the newer change: the finalized shadow is freed unswapped, its replacement cancelled
	EXPECT_FALSE(world.Pool.GetSlotState(slot).bQueued) << "the cancelled replacement left the queue";
	EXPECT_EQ(world.Pool.GetSrv(slot), srv) << "the published texture untouched";
	EXPECT_EQ(world.Pool.GetResidentBytes(), charge);
	EXPECT_EQ(world.Device.CountOps(CFakeTextureDevice::EOp::Create), 1u) << "the cancelled one never got a resource";

	ASSERT_TRUE(world.World.Get().PumpUntil([&]
	{
		(void)world.World.Fake.CompleteAll();
		return world.Pool.GetSlotState(slot).bQueued;
	}, WaitSeconds));
	world.World.Pump();
	world.Tick();
	(void)world.World.Fake.CompleteAll();
	world.Tick();
	EXPECT_NE(world.Pool.GetSrv(slot), srv) << "the newest one replaced it";
	EXPECT_EQ(world.Pool.GetResidentBytes(), third.Plan.FootprintBytes);
	EXPECT_EQ(world.Device.GetLiveCount(), 1u);
	world.World.Handles = std::move(handles);
}

TEST(GpuTexturePoolTest, AReplacementSupersededWhileItsWriteIsInFlightLeavesTheOldTexturePublishedAndNoResourceLeaked)
{
	CTextureWorld world(ManualDevWorld());
	const SAssetId64 id = world.Add(1u, MakeSyntheticTexture(64u, 64u, 0u, ETextureColorSpace::Srgb, 76u));
	std::vector<CStreamableHandle> handles;
	handles.push_back(world.Claim(id));
	ASSERT_TRUE(world.LoadsComplete(handles, true));
	world.Tick();
	(void)world.World.Fake.CompleteAll();
	world.Tick();
	const HAsset slot = handles[0].GetSlot();
	const uint32 srv = world.Pool.GetSrv(slot);

	// v2 swapped in and its write issued, not reported.
	ChangeTexture(world, id, MakeSyntheticTexture(128u, 64u, 0u, ETextureColorSpace::Srgb, 77u));
	world.World.Pump();
	ASSERT_TRUE(world.World.Get().PumpUntil([&]
	{
		(void)world.World.Fake.CompleteAll();
		return world.Pool.GetSlotState(slot).bQueued;
	}, WaitSeconds));
	world.World.Pump();
	const uint64 firstGpuGroup = world.World.Fake.GetIssuedGroupCount();
	world.Tick();
	const uint64 endGpuGroup = world.World.Fake.GetIssuedGroupCount();
	ASSERT_TRUE(world.Pool.GetSlotState(slot).bWritten);
	ASSERT_EQ(world.Device.CountOps(CFakeTextureDevice::EOp::Create), 2u);

	// v3 supersedes it before it publishes.
	const SSyntheticTexture third = MakeSyntheticTexture(32u, 32u, 0u, ETextureColorSpace::Srgb, 78u);
	ChangeTexture(world, id, third);
	world.World.Pump();
	ASSERT_TRUE(world.World.Get().PumpUntil([&]
	{
		// The shadow's reads, never v2's GPU batch.
		for (uint64 group = 0u; group < world.World.Fake.GetIssuedGroupCount(); ++group)
		{
			if (group < firstGpuGroup || group >= endGpuGroup)
			{
				(void)world.World.Fake.CompleteGroup(group);
			}
		}
		return world.Pool.GetSlotState(slot).bQueued;
	}, WaitSeconds));
	EXPECT_GT(world.World.Fake.GetPendingGroupCount(), 0u) << "v2's write still in flight";
	EXPECT_EQ(world.Device.CountOps(CFakeTextureDevice::EOp::Release), 0u);
	world.World.Pump();
	EXPECT_EQ(world.Pool.GetSrv(slot), srv) << "the old texture still published";
	(void)world.World.Fake.CompleteAll();   // v2's write reports: it is dropped, never published
	world.Tick();                           // v2's resource released, v3 issued
	(void)world.World.Fake.CompleteAll();
	world.Tick();
	EXPECT_NE(world.Pool.GetSrv(slot), srv);
	EXPECT_EQ(world.Device.CountOps(CFakeTextureDevice::EOp::Publish), 2u) << "v1 and v3, never v2";
	EXPECT_EQ(world.Device.GetLiveCount(), 1u) << "v3 alone: v1's and v2's resources released";
	EXPECT_EQ(world.Device.CountWritesAfterRelease(), 0u);
	EXPECT_EQ(world.Pool.GetResidentBytes(), third.Plan.FootprintBytes);
	EXPECT_TRUE(world.Pool.IsIdle());
	world.World.Handles = std::move(handles);
}

TEST(GpuTexturePoolTest, AShadowFreedUnswappedBeforeItsOwnersTextureWasIssuedLeavesTheOwnerItsOwnTexture)
{
	CTextureWorld world(ManualDevWorld());
	CBlockWatch watch(world.Pool);
	world.Installed.reset();
	world.Installed.emplace(watch);
	const SAssetId64 id = world.Add(1u, MakeSyntheticTexture(64u, 64u, 0u, ETextureColorSpace::Srgb, 94u));
	std::vector<CStreamableHandle> handles;
	handles.push_back(world.Claim(id));
	ASSERT_TRUE(world.LoadsComplete(handles, true));
	const HAsset slot = handles[0].GetSlot();
	ASSERT_TRUE(world.Pool.GetSlotState(slot).bQueued) << "admitted, not yet issued (no GPU tick)";
	const uint64 charge = world.Pool.GetResidentBytes();

	// v2's shadow finalizes and is admitted while v1 waits in the queue (a start-up backlog) ...
	ChangeTexture(world, id, MakeSyntheticTexture(128u, 64u, 0u, ETextureColorSpace::Srgb, 95u));
	world.World.Pump();
	ASSERT_TRUE(world.World.Get().PumpUntil([&]
	{
		(void)world.World.Fake.CompleteAll();
		return watch.Admits == 2u;
	}, WaitSeconds));
	// ... and a newer change frees it unswapped (v3's reads stay pending).
	const SSyntheticTexture third = MakeSyntheticTexture(32u, 32u, 0u, ETextureColorSpace::Srgb, 96u);
	ChangeTexture(world, id, third);
	world.World.Pump();
	EXPECT_EQ(world.Pool.GetResidentBytes(), charge) << "v2's charge went with it";
	const size_t before = world.Device.Ops.size();
	world.Tick();   // the queue's head is issued
	ASSERT_EQ(CreatesSince(world.Device, before), 1u);
	EXPECT_EQ(world.Device.Textures.back().Gpu->Width, 64u)
		<< "the owner's own texture (v1), which its payload describes, never the freed shadow's (v2)";

	// v3 then loads, swaps in and replaces it.
	ASSERT_TRUE(world.FramesUntil([&]
	{
		(void)world.World.Fake.CompleteAll();
		return watch.Admits == 3u && world.Pool.IsIdle() && world.World.Get().IsIdle();
	}));
	const CFakeTextureDevice::STexture* const shown = world.Device.FindBySrv(world.Pool.GetSrv(slot));
	ASSERT_NE(shown, nullptr);
	EXPECT_EQ(shown->Gpu->Width, 32u);
	EXPECT_EQ(world.Device.CountOps(CFakeTextureDevice::EOp::Publish), 2u) << "v1 and v3, never v2";
	EXPECT_EQ(world.Device.GetLiveCount(), 1u);
	EXPECT_EQ(world.Device.CountWritesAfterRelease(), 0u);
	EXPECT_EQ(world.Pool.GetResidentBytes(), third.Plan.FootprintBytes);
	EXPECT_EQ(world.Device.Violations, 0u);
	world.World.Handles = std::move(handles);
	world.Installed.reset();
	world.Installed.emplace(world.Pool);
}

TEST(GpuTexturePoolTest, AnOwnersFailedWriteKeepsItsReplacementPendingSoAShadowFreedUnswappedNeverShows)
{
	CTextureWorld world(ManualDevWorld());
	CBlockWatch watch(world.Pool);
	world.Installed.reset();
	world.Installed.emplace(watch);
	const SSyntheticTexture first = MakeSyntheticTexture(64u, 64u, 0u, ETextureColorSpace::Srgb, 97u);
	const SSyntheticTexture second = MakeSyntheticTexture(128u, 64u, 0u, ETextureColorSpace::Srgb, 98u);
	const SSyntheticTexture third = MakeSyntheticTexture(32u, 32u, 0u, ETextureColorSpace::Srgb, 99u);
	// v1's first GPU write fails; no write of v2 or v3 has its size.
	const uint32 failing = static_cast<uint32>(first.Chunks[1].size());
	ASSERT_NE(second.Chunks[1].size(), failing);
	ASSERT_NE(third.Chunks[1].size(), failing);
	world.World.Fake.SetFaultHook([failing] (const CFakeIoBackend::SReadInfo& Read)
	{
		CFakeIoBackend::SReadFault fault;
		fault.bFail = Read.Path.IsEmpty() && Read.Size == failing;
		return fault;
	});
	const SAssetId64 id = world.Add(1u, first);
	std::vector<CStreamableHandle> handles;
	handles.push_back(world.Claim(id));
	ASSERT_TRUE(world.LoadsComplete(handles, true));
	const HAsset slot = handles[0].GetSlot();
	const uint64 firstWrite = world.World.Fake.GetIssuedGroupCount();
	world.Tick();   // v1's write in flight
	const uint64 endFirstWrite = world.World.Fake.GetIssuedGroupCount();
	ASSERT_EQ(endFirstWrite, firstWrite + 1u);

	// v2's shadow is admitted as v1's replacement (v1 being written); it is not swapped in (no full Pump runs).
	ChangeTexture(world, id, second);
	world.World.Pump();
	ASSERT_TRUE(world.World.Get().PumpUntil([&]
	{
		CompleteGroups(world.World.Fake, firstWrite, endFirstWrite, true);
		return watch.Admits == 2u;
	}, WaitSeconds));
	// v1's write fails; the GPU tick takes the report in. v2's write waits for its swap, unissued (decision 19: a
	// replacement is written only once its payload took the owner's slot).
	CompleteGroups(world.World.Fake, firstWrite, endFirstWrite);
	const uint64 secondWrite = world.World.Fake.GetIssuedGroupCount();
	world.Tick();
	ASSERT_EQ(world.Pool.GetStats().Failed, 1u);
	ASSERT_EQ(world.World.Fake.GetIssuedGroupCount(), secondWrite) << "v2's write waits for its swap";
	ASSERT_TRUE(world.Pool.GetSlotState(slot).bQueued);

	// A newer change frees v2's shadow unswapped (v3's reads stay pending), which cancels its replacement unwritten.
	ChangeTexture(world, id, third);
	world.World.Pump();
	world.Tick();
	const uint32 srv = world.Pool.GetSrv(slot);
	EXPECT_EQ(world.Device.CountOps(CFakeTextureDevice::EOp::Publish), 0u)
		<< "v2 never publishes: the owner's texture is still v1, which failed";
#if FRT_WITH_DEV_TOOLS
	const CFakeTextureDevice::STexture* const checker = world.Device.FindBySrv(srv);
	ASSERT_NE(checker, nullptr);
	EXPECT_EQ(checker->Name, FString(CheckerName)) << "the failed owner answers the checker";
#else
	EXPECT_EQ(srv, InvalidSrv);
#endif

	// v3 then loads, swaps in and replaces the failed texture.
	ASSERT_TRUE(world.FramesUntil([&]
	{
		(void)world.World.Fake.CompleteAll();
		return watch.Admits == 3u && world.Pool.IsIdle() && world.World.Get().IsIdle();
	}));
	const CFakeTextureDevice::STexture* const shown = world.Device.FindBySrv(world.Pool.GetSrv(slot));
	ASSERT_NE(shown, nullptr);
	EXPECT_EQ(shown->Gpu->Width, 32u);
	EXPECT_EQ(world.Device.CountOps(CFakeTextureDevice::EOp::Publish), 1u) << "v3 alone";
	EXPECT_EQ(world.Device.GetLiveCount(), FRT_WITH_DEV_TOOLS ? 2u : 1u) << "v3 (and the checker in dev builds)";
	EXPECT_EQ(world.Device.CountWritesAfterRelease(), 0u);
	EXPECT_EQ(world.Pool.GetResidentBytes(), third.Plan.FootprintBytes);
	const STexturePoolStats stats = world.Pool.GetStats();
	EXPECT_EQ(stats.Failed, 1u);
	EXPECT_EQ(stats.Replaced, 1u);
	EXPECT_EQ(stats.Published, 1u) << "the owner, published through its replacement";
	EXPECT_EQ(world.Device.Violations, 0u);
	world.World.Handles = std::move(handles);
	world.Installed.reset();
	world.Installed.emplace(world.Pool);
}


namespace
{
// One frame at least (a change the catalog lists drains in a full Pump, which IsIdle does not see), then frames, every
// pending group completed, until the manager and the pool are idle.
bool SettleTextures (CTextureWorld& World)
{
	World.Frame();
	return World.FramesUntil([&]
	{
		(void)World.World.Fake.CompleteAll();
		return World.World.Get().IsIdle() && World.Pool.IsIdle();
	});
}

// The width of the texture Slot shows (0: none, or the dev checker's).
uint32 ShownWidth (const CTextureWorld& World, HAsset Slot)
{
	const CFakeTextureDevice::STexture* const shown = World.Device.FindBySrv(World.Pool.GetSrv(Slot));
	return shown != nullptr && shown->Name != FString(CheckerName) && shown->Gpu != nullptr ? shown->Gpu->Width : 0u;
}
}


// M9a amendment G4's reload cutoff over a GPU pool (IResidencyPool::IsCopyCurrent): a reload whose replacement's write
// failed leaves the old texture shown under the new payload (decision 19); a rebuild of those same bytes is then not cut
// off - read, finalized and admitted again, and its replacement publishes - while the next rebuild of the same bytes, once
// the texture shown is the payload's, is cut off (no Admit, no swap).
TEST(GpuTexturePoolTest, ARebuildOfTheSameBytesRetriesAReplacementWhoseWriteFailedAndIsCutOffOnceItPublished)
{
	CTextureWorld world(ManualDevWorld());
	CBlockWatch watch(world.Pool);
	world.Installed.reset();
	world.Installed.emplace(watch);
	const SSyntheticTexture first = MakeSyntheticTexture(64u, 64u, 0u, ETextureColorSpace::Srgb, 81u);
	const SSyntheticTexture second = MakeSyntheticTexture(128u, 64u, 0u, ETextureColorSpace::Srgb, 82u);
	const uint32 failing = static_cast<uint32>(second.Chunks[1].size());
	ASSERT_NE(first.Chunks[1].size(), failing);
	auto bFail = std::make_shared<std::atomic<bool>>(false);
	world.World.Fake.SetFaultHook([bFail, failing] (const CFakeIoBackend::SReadInfo& Read)
	{
		CFakeIoBackend::SReadFault fault;
		fault.bFail = bFail->load() && Read.Path.IsEmpty() && Read.Size == failing;   // second's GPU write, while armed
		return fault;
	});
	const SAssetId64 id = world.Add(1u, first);
	std::vector<CStreamableHandle> handles;
	handles.push_back(world.Claim(id));
	ASSERT_TRUE(world.LoadsComplete(handles, true));
	ASSERT_TRUE(SettleTextures(world));
	const HAsset slot = handles[0].GetSlot();
	ASSERT_EQ(ShownWidth(world, slot), 64u);
	ASSERT_TRUE(world.Pool.IsCopyCurrent(slot));
	test::CLogCapture capture;

	// The reload to second: swapped in, its replacement's write fails, the first texture stays shown.
	bFail->store(true);
	ChangeTexture(world, id, second);
	ASSERT_TRUE(SettleTextures(world));
	const uint32 version = assets::detail::GetContentVersion(slot);
	ASSERT_EQ(watch.Admits, 2u);
	ASSERT_EQ(world.Pool.GetStats().Failed, 1u);
	ASSERT_EQ(CountLines(capture, "the texture loaded before stays"), 1u);
	EXPECT_EQ(ShownWidth(world, slot), 64u) << "the payload is second's, the texture shown the first's";
	EXPECT_FALSE(world.Pool.IsCopyCurrent(slot));

	// The same bytes rebuilt (the write would succeed now): not cut off - the upload is retried and published.
	bFail->store(false);
	ChangeTexture(world, id, second);
	ASSERT_TRUE(SettleTextures(world));
	EXPECT_EQ(watch.Admits, 3u) << "read, finalized and admitted again";
	EXPECT_EQ(assets::detail::GetContentVersion(slot), version + 1u) << "swapped";
	EXPECT_EQ(ShownWidth(world, slot), 128u) << "the texture shown is the payload's";
	EXPECT_TRUE(world.Pool.IsCopyCurrent(slot));
	EXPECT_EQ(world.Pool.GetStats().Replaced, 1u);

	// The same bytes again: the texture shown is the payload's, so the reload is cut off.
	ChangeTexture(world, id, second);
	ASSERT_TRUE(SettleTextures(world));
	EXPECT_EQ(watch.Admits, 3u) << "cut off: nothing admitted";
	EXPECT_EQ(assets::detail::GetContentVersion(slot), version + 1u);
	EXPECT_EQ(ShownWidth(world, slot), 128u);
	EXPECT_EQ(world.Pool.GetStats().Failed, 1u);
	EXPECT_EQ(world.Device.CountWritesAfterRelease(), 0u);
	EXPECT_EQ(world.Device.Violations, 0u);
	world.World.Handles = std::move(handles);
	world.Installed.reset();
	world.Installed.emplace(world.Pool);
}

// The same cutoff when a reload's replacement superseded the pending write of the payload swapped in before it and its
// shadow was then freed unswapped (decision 19's cancel): the texture shown is the one before both, so a rebuild of the
// swapped-in payload's bytes is not cut off and publishes them.
TEST(
	GpuTexturePoolTest,
	ARebuildOfTheSameBytesIsNotCutOffAfterTheirPendingWriteWasSupersededAndTheSupersedingReplacementCancelled)
{
	CTextureWorld world(ManualDevWorld());
	CBlockWatch watch(world.Pool);
	world.Installed.reset();
	world.Installed.emplace(watch);
	const SSyntheticTexture first = MakeSyntheticTexture(64u, 64u, 0u, ETextureColorSpace::Srgb, 83u);
	const SSyntheticTexture second = MakeSyntheticTexture(128u, 64u, 0u, ETextureColorSpace::Srgb, 84u);
	const SSyntheticTexture third = MakeSyntheticTexture(32u, 32u, 0u, ETextureColorSpace::Srgb, 85u);
	const SAssetId64 id = world.Add(1u, first);
	std::vector<CStreamableHandle> handles;
	handles.push_back(world.Claim(id));
	ASSERT_TRUE(world.LoadsComplete(handles, true));
	ASSERT_TRUE(SettleTextures(world));
	const HAsset slot = handles[0].GetSlot();
	ASSERT_EQ(ShownWidth(world, slot), 64u);

	// second: finalized, admitted and swapped in (a full Pump, no GPU tick: its write waits in the queue).
	ChangeTexture(world, id, second);
	world.World.Pump();
	ASSERT_TRUE(world.World.Get().PumpUntil([&]
	{
		(void)world.World.Fake.CompleteAll();
		return watch.Admits == 2u;
	}, WaitSeconds));
	const uint32 before = assets::detail::GetContentVersion(slot);
	world.World.Pump();
	ASSERT_EQ(assets::detail::GetContentVersion(slot), before + 1u) << "second swapped in";
	ASSERT_TRUE(world.Pool.GetSlotState(slot).bQueued);
	// third: finalized and admitted (its replacement drops second's pending one), not swapped (Wait-scope rounds only).
	ChangeTexture(world, id, third);
	world.World.Pump();
	ASSERT_TRUE(world.World.Get().PumpUntil([&]
	{
		(void)world.World.Fake.CompleteAll();
		return watch.Admits == 3u;
	}, WaitSeconds));
	EXPECT_TRUE(world.Pool.IsCopyCurrent(slot)) << "a replacement on its way";
	// second's bytes again: the newer change frees third's shadow unswapped, which cancels its replacement.
	ChangeTexture(world, id, second);
	ASSERT_TRUE(SettleTextures(world));
	EXPECT_EQ(watch.Admits, 4u) << "second read, finalized and admitted again, not cut off";
	EXPECT_EQ(ShownWidth(world, slot), 128u) << "the texture shown is the payload's";
	EXPECT_TRUE(world.Pool.IsCopyCurrent(slot));
	EXPECT_EQ(world.Device.CountOps(CFakeTextureDevice::EOp::Publish), 2u) << "the first texture and second's";
	world.Tick();
	EXPECT_EQ(world.Device.GetLiveCount(), 1u);
	EXPECT_EQ(world.Device.CountWritesAfterRelease(), 0u);
	EXPECT_EQ(world.Device.Violations, 0u);
	world.World.Handles = std::move(handles);
	world.Installed.reset();
	world.Installed.emplace(world.Pool);
}

// Decision 19, kept as the geometry pool keeps decision 33: a shadow finalized in a Wait-scope Pump admits its texture while
// its swap waits for the next full Pump, and GPU ticks in between do not write it. A newer change then frees the shadow
// unswapped and cancels its replacement, so the owner shows the texture its payload describes; here that change brings
// back the owner's own bytes, which the reload cutoff drops (M9a amendment G4), and the freed shadow's texture is never
// shown. A full Pump's swap lets the next tick write a replacement.
TEST(GpuTexturePoolTest, AReplacementIsWrittenOnlyAfterItsSwapSoAShadowFreedUnswappedAfterGpuTicksNeverShows)
{
	CTextureWorld world(ManualDevWorld());
	CBlockWatch watch(world.Pool);
	world.Installed.reset();
	world.Installed.emplace(watch);
	const SSyntheticTexture first = MakeSyntheticTexture(64u, 64u, 0u, ETextureColorSpace::Srgb, 86u);
	const SSyntheticTexture second = MakeSyntheticTexture(128u, 64u, 0u, ETextureColorSpace::Srgb, 87u);
	const SAssetId64 id = world.Add(1u, first);
	std::vector<CStreamableHandle> handles;
	handles.push_back(world.Claim(id));
	ASSERT_TRUE(world.LoadsComplete(handles, true));
	ASSERT_TRUE(SettleTextures(world));
	const HAsset slot = handles[0].GetSlot();
	ASSERT_EQ(ShownWidth(world, slot), 64u);
	const uint32 version = assets::detail::GetContentVersion(slot);

	// second: finalized and admitted in Wait-scope rounds, its swap waiting for the next full Pump; two GPU ticks run.
	ChangeTexture(world, id, second);
	world.World.Pump();
	ASSERT_TRUE(world.World.Get().PumpUntil([&]
	{
		(void)world.World.Fake.CompleteAll();
		return watch.Admits == 2u;
	}, WaitSeconds));
	ASSERT_EQ(assets::detail::GetContentVersion(slot), version) << "not swapped";
	const size_t before = world.Device.Ops.size();
	world.Tick();
	(void)world.World.Fake.CompleteAll();
	world.Tick();
	EXPECT_EQ(CreatesSince(world.Device, before), 0u) << "the replacement waits for its swap, unwritten";
	EXPECT_TRUE(world.Pool.GetSlotState(slot).bQueued) << "its place in the queue kept";
	EXPECT_EQ(ShownWidth(world, slot), 64u) << "the owner's texture, which its payload describes";
	EXPECT_TRUE(world.Pool.IsCopyCurrent(slot));

	// The first bytes again: the newer change frees second's shadow unswapped (its replacement cancelled unwritten), and the
	// rebuild of the owner's own bytes is cut off.
	ChangeTexture(world, id, first);
	ASSERT_TRUE(SettleTextures(world));
	EXPECT_EQ(watch.Admits, 2u) << "cut off: nothing admitted";
	EXPECT_EQ(assets::detail::GetContentVersion(slot), version);
	EXPECT_EQ(ShownWidth(world, slot), 64u) << "never the freed shadow's texture";
	EXPECT_EQ(world.Device.CountOps(CFakeTextureDevice::EOp::Publish), 1u) << "the first texture alone";
	EXPECT_EQ(world.Pool.GetStats().Replaced, 0u);
	EXPECT_TRUE(world.Pool.IsCopyCurrent(slot));

	// second again: the full Pump that swaps it lets the next GPU tick write its replacement, which then publishes.
	ChangeTexture(world, id, second);
	world.World.Pump();
	ASSERT_TRUE(world.World.Get().PumpUntil([&]
	{
		(void)world.World.Fake.CompleteAll();
		return watch.Admits == 3u;
	}, WaitSeconds));
	world.World.Pump();   // step 7: the swap
	ASSERT_EQ(assets::detail::GetContentVersion(slot), version + 1u);
	const size_t swapped = world.Device.Ops.size();
	world.Tick();
	EXPECT_EQ(CreatesSince(world.Device, swapped), 1u) << "written in the first tick after its swap";
	(void)world.World.Fake.CompleteAll();
	world.Tick();
	EXPECT_EQ(ShownWidth(world, slot), 128u);
	EXPECT_EQ(world.Pool.GetStats().Replaced, 1u);
	world.Tick();
	EXPECT_EQ(world.Device.GetLiveCount(), 1u);
	EXPECT_EQ(world.Device.CountWritesAfterRelease(), 0u);
	EXPECT_EQ(world.Device.Violations, 0u);
	world.World.Handles = std::move(handles);
	world.Installed.reset();
	world.Installed.emplace(world.Pool);
}

// Deterministic mode (M8 decision 31: no claim-order break; §16.2: residency order is request order) with a latency of one
// frame: a full Pump starts a reload's shadow and leaves it unfinalized; a request wait for a later first load then
// finalizes both in key order (§8.4: a wait finalizes every load keyed up to the newest waited request), the shadow's
// replacement admitted ahead of the first load and held for its swap, which only the next full Pump's step 7 makes. The GPU
// tick in between must not issue the later texture past the held replacement: both go in the tick after the swap, in claim
// order.
TEST(GpuTexturePoolTest, InDeterministicModeAReplacementHeldForItsSwapHoldsLaterTexturesSoNoClaimOrderBreaks)
{
	STextureWorldDesc desc = Scheduled(1u);
	desc.World.bProvider = true;
	desc.bDeterministic = true;
	CTextureWorld world(desc);
	world.World.Engine().SetDeterministic(true, 1u);
	const SSyntheticTexture first = MakeSyntheticTexture(64u, 64u, 0u, ETextureColorSpace::Srgb, 96u);
	const SSyntheticTexture later = MakeSyntheticTexture(32u, 32u, 0u, ETextureColorSpace::Srgb, 97u);
	const SSyntheticTexture second = MakeSyntheticTexture(128u, 64u, 0u, ETextureColorSpace::Srgb, 98u);
	const SAssetId64 idA = world.Add(1u, first);
	const SAssetId64 idB = world.Add(2u, later);
	std::vector<CStreamableHandle> handles;
	handles.push_back(world.Claim(idA));
	ASSERT_TRUE(world.FramesUntil([&]
	{
		return handles[0].IsComplete() && world.Pool.IsIdle() && world.World.Get().IsIdle();
	}));
	const HAsset slotA = handles[0].GetSlot();
	ASSERT_EQ(ShownWidth(world, slotA), 64u);
	const uint32 version = assets::detail::GetContentVersion(slotA);

	// A's reload: the full Pump starts its shadow, which a latency of one frame leaves unfinalized.
	ChangeTexture(world, idA, second);
	world.World.Pump();
	ASSERT_EQ(assets::detail::GetContentVersion(slotA), version);
	// B's first load, waited for: the wait finalizes A's shadow (keyed first), then B; neither swap nor tick happens here.
	handles.push_back(world.Claim(idB));
	ASSERT_TRUE(handles[1].WaitUntilComplete(WaitSeconds));
	const HAsset slotB = handles[1].GetSlot();
	ASSERT_EQ(assets::detail::GetContentVersion(slotA), version) << "the shadow waits for the next full Pump's swap";
	ASSERT_TRUE(world.Pool.GetSlotState(slotA).bQueued) << "A's replacement admitted, held for its swap";
	ASSERT_TRUE(world.Pool.GetSlotState(slotB).bQueued);

	// The GPU tick before that Pump: B waits behind the held replacement.
	const size_t before = world.Device.Ops.size();
	world.Tick();
	EXPECT_EQ(CreatesSince(world.Device, before), 0u) << "nothing issued past the replacement held for its swap";
	EXPECT_EQ(world.Pool.GetSrv(slotB), InvalidSrv) << "B is not published ahead of A's replacement";

	// The next frame: step 7 swaps A, and its tick issues A's replacement and B together, in claim order.
	world.Frame();
	EXPECT_EQ(assets::detail::GetContentVersion(slotA), version + 1u) << "swapped";
	ASSERT_TRUE(world.FramesUntil([&] { return world.Pool.IsIdle() && world.World.Get().IsIdle(); }));
	EXPECT_EQ(ShownWidth(world, slotA), 128u);
	const std::vector<uint32> published = PublishedSrvs(world.Device);
	ASSERT_GE(published.size(), 3u);
	EXPECT_EQ(
		std::vector<uint32>(published.end() - 2, published.end()),
		(std::vector<uint32> { world.Pool.GetSrv(slotA), world.Pool.GetSrv(slotB) }))
		<< "A's replacement, then B: the claim order";
	const STexturePoolStats stats = world.Pool.GetStats();
	EXPECT_EQ(stats.ClaimOrderBreaks, 0u) << "required 0 in deterministic mode";
	EXPECT_EQ(stats.IssueOrderBreaks, 0u);
	EXPECT_EQ(stats.Failed, 0u);
	EXPECT_EQ(stats.Replaced, 1u);
	EXPECT_EQ(world.Device.Violations, 0u);
	world.World.Handles = std::move(handles);
}

// The cutoff judges a reload in a full Pump's step 3, and the pool takes a batch's reports in at its step 8 (TickCpu) or
// the GPU tick: a replacement's write whose batch reported its failure in between is lost already, so a rebuild of the
// same bytes judged then is not cut off - it retries the upload, which publishes.
TEST(GpuTexturePoolTest, ARebuildOfTheSameBytesJudgedAfterTheirWriteReportedAFailureNoTickTookInRetriesTheUpload)
{
	CTextureWorld world(ManualDevWorld());
	CBlockWatch watch(world.Pool);
	world.Installed.reset();
	world.Installed.emplace(watch);
	const SSyntheticTexture first = MakeSyntheticTexture(64u, 64u, 0u, ETextureColorSpace::Srgb, 88u);
	const SSyntheticTexture second = MakeSyntheticTexture(128u, 64u, 0u, ETextureColorSpace::Srgb, 89u);
	const uint32 failing = static_cast<uint32>(second.Chunks[1].size());
	ASSERT_NE(first.Chunks[1].size(), failing);
	auto bFail = std::make_shared<std::atomic<bool>>(false);
	world.World.Fake.SetFaultHook([bFail, failing] (const CFakeIoBackend::SReadInfo& Read)
	{
		CFakeIoBackend::SReadFault fault;
		fault.bFail = bFail->load() && Read.Path.IsEmpty() && Read.Size == failing;   // second's GPU write, while armed
		return fault;
	});
	const SAssetId64 id = world.Add(1u, first);
	std::vector<CStreamableHandle> handles;
	handles.push_back(world.Claim(id));
	ASSERT_TRUE(world.LoadsComplete(handles, true));
	ASSERT_TRUE(SettleTextures(world));
	const HAsset slot = handles[0].GetSlot();
	ASSERT_EQ(ShownWidth(world, slot), 64u);

	// second: swapped in by a full Pump; the GPU tick issues its write, whose batch then reports it failed.
	bFail->store(true);
	ChangeTexture(world, id, second);
	world.World.Pump();
	ASSERT_TRUE(world.World.Get().PumpUntil([&]
	{
		(void)world.World.Fake.CompleteAll();
		return watch.Admits == 2u;
	}, WaitSeconds));
	world.World.Pump();   // step 7: the swap
	const uint32 version = assets::detail::GetContentVersion(slot);
	const uint64 write = world.World.Fake.GetIssuedGroupCount();
	world.Tick();
	const uint64 endWrite = world.World.Fake.GetIssuedGroupCount();
	ASSERT_EQ(endWrite, write + 1u) << "second's write issued";
	CompleteGroups(world.World.Fake, write, endWrite);
	bFail->store(false);
	EXPECT_EQ(world.Pool.GetStats().Failed, 0u) << "reported, not taken in yet";
	EXPECT_FALSE(world.Pool.IsCopyCurrent(slot)) << "a failure its batch reported is a lost copy already";

	// The same bytes rebuilt: judged in the next full Pump's step 3, before its step 8 takes the report in.
	ChangeTexture(world, id, second);
	world.World.Pump();
	EXPECT_EQ(world.Pool.GetStats().Failed, 1u) << "that Pump's step 8 took the report in";
	ASSERT_TRUE(SettleTextures(world));
	EXPECT_EQ(watch.Admits, 3u) << "not cut off: read, finalized and admitted again";
	EXPECT_EQ(assets::detail::GetContentVersion(slot), version + 1u) << "swapped";
	EXPECT_EQ(ShownWidth(world, slot), 128u) << "the texture shown is the payload's";
	EXPECT_TRUE(world.Pool.IsCopyCurrent(slot));
	EXPECT_EQ(world.Pool.GetStats().Failed, 1u);
	EXPECT_EQ(world.Pool.GetStats().Replaced, 1u);
	EXPECT_EQ(world.Device.CountWritesAfterRelease(), 0u);
	EXPECT_EQ(world.Device.Violations, 0u);
	world.World.Handles = std::move(handles);
	world.Installed.reset();
	world.Installed.emplace(world.Pool);
}

TEST(GpuTexturePoolTest, AfterABarrierCancelRequeuesTheOwnersTextureANewerReloadStillWinsOverAnOlderOne)
{
	CTextureWorld world(ManualDevWorld());
	CBlockWatch watch(world.Pool);
	world.Installed.reset();
	world.Installed.emplace(watch);
	const SAssetId64 id = world.Add(1u, MakeSyntheticTexture(64u, 64u, 0u, ETextureColorSpace::Srgb, 91u));
	std::vector<CStreamableHandle> handles;
	handles.push_back(world.Claim(id));
	ASSERT_TRUE(world.LoadsComplete(handles, true));
	const HAsset slot = handles[0].GetSlot();
	const uint64 firstWrite = world.World.Fake.GetIssuedGroupCount();
	world.Tick();   // v1's write in flight
	const uint64 endFirstWrite = world.World.Fake.GetIssuedGroupCount();
	ASSERT_EQ(endFirstWrite, firstWrite + 1u);

	// v2's reload: admitted as v1's replacement (v1 being written), then swapped in.
	ChangeTexture(world, id, MakeSyntheticTexture(128u, 64u, 0u, ETextureColorSpace::Srgb, 92u));
	world.World.Pump();
	ASSERT_TRUE(world.World.Get().PumpUntil([&]
	{
		CompleteGroups(world.World.Fake, firstWrite, endFirstWrite, true);
		return watch.Admits == 2u;
	}, WaitSeconds));
	world.World.Pump();   // step 7: the swap

	// The barrier's cancel: v1's write is cancelled and the pump's TickCpu puts v1 back into the queue.
	world.World.Dispatcher.CancelAll();
	world.World.Pump();
	ASSERT_EQ(world.Pool.GetStats().Failed, 0u);
	ASSERT_EQ(world.Device.CountOps(CFakeTextureDevice::EOp::Publish), 0u);

	// v3's reload arrives while v1 waits in the queue and v2 is still pending: the newer one supersedes v2.
	const SSyntheticTexture third = MakeSyntheticTexture(32u, 32u, 0u, ETextureColorSpace::Srgb, 93u);
	ChangeTexture(world, id, third);
	world.World.Pump();
	ASSERT_TRUE(world.World.Get().PumpUntil([&]
	{
		(void)world.World.Fake.CompleteAll();
		return watch.Admits == 3u;
	}, WaitSeconds));
	ASSERT_TRUE(world.FramesUntil([&]
	{
		(void)world.World.Fake.CompleteAll();
		return world.Pool.IsIdle() && world.World.Get().IsIdle();
	}));
	const CFakeTextureDevice::STexture* const shown = world.Device.FindBySrv(world.Pool.GetSrv(slot));
	ASSERT_NE(shown, nullptr);
	EXPECT_EQ(shown->Gpu->Width, 32u) << "the newest reload's texture, never the one it superseded (v2)";
	EXPECT_EQ(world.Device.GetLiveCount(), 1u);
	EXPECT_EQ(world.Device.CountWritesAfterRelease(), 0u);
	EXPECT_EQ(world.Pool.GetResidentBytes(), third.Plan.FootprintBytes);
	EXPECT_EQ(world.Pool.GetStats().Failed, 0u);
	EXPECT_EQ(world.Device.Violations, 0u);
	world.World.Handles = std::move(handles);
	world.Installed.reset();
	world.Installed.emplace(world.Pool);
}


// ---------------- Failures and placeholders (decisions 10, 14, 17, 18) ----------------

TEST(GpuTexturePoolTest, AFailedWriteFailsItsTextureOnceAndOnlyThenDoesADevBuildMakeTheChecker)
{
	const SSyntheticTexture good = MakeSyntheticTexture(64u, 64u, 0u, ETextureColorSpace::Srgb, 81u);
	const SSyntheticTexture bad = MakeSyntheticTexture(300u, 200u, 0u, ETextureColorSpace::Srgb, 82u);
	{
		// Nothing fails: no checker, no extra slot.
		CTextureWorld world(Scheduled());
		std::vector<CStreamableHandle> handles;
		handles.push_back(world.Claim(world.Add(1u, good)));
		ASSERT_TRUE(world.FramesUntil([&] { return world.Pool.IsIdle() && handles[0].IsComplete(); }));
		EXPECT_EQ(world.Device.CountOps(CFakeTextureDevice::EOp::Create), 1u) << "no checker when nothing fails";
		world.World.Handles = std::move(handles);
	}
	CTextureWorld world(Scheduled());
	const uint32 badChunk = static_cast<uint32>(bad.Chunks[1].size());
	world.World.Fake.SetFaultHook([badChunk] (const CFakeIoBackend::SReadInfo& Read)
	{
		CFakeIoBackend::SReadFault fault;
		fault.bFail = Read.Path.IsEmpty() && Read.Size == badChunk;   // its first GPU write
		return fault;
	});
	test::CLogCapture capture;
	std::vector<CStreamableHandle> handles;
	handles.push_back(world.Claim(world.Add(1u, bad)));
	handles.push_back(world.Claim(world.Add(2u, good)));
	ASSERT_TRUE(world.FramesUntil([&] { return world.Pool.IsIdle() && world.World.Get().IsIdle(); }));
	world.Frame();
	EXPECT_EQ(CountLines(capture, "its GPU write failed"), 1u);
	EXPECT_EQ(CountLines(capture, FRT_WITH_DEV_TOOLS ? "LOAD001" : "LOAD003"), 1u);
	const STexturePoolStats stats = world.Pool.GetStats();
	EXPECT_EQ(stats.Failed, 1u);
	EXPECT_EQ(stats.Published, 1u) << "the other texture publishes";
	EXPECT_EQ(stats.UploadedBytes, good.Plan.TightBytes) << "a failed write wrote no tight bytes";
	EXPECT_NE(world.SrvOf(handles[1]), InvalidSrv);
	EXPECT_EQ(world.Pool.GetAverageColor(handles[0].GetSlot()).x, 1.0f) << "white for a failed texture";
	const uint32 failedSrv = world.SrvOf(handles[0]);
#if FRT_WITH_DEV_TOOLS
	const CFakeTextureDevice::STexture* const checker = world.Device.FindBySrv(failedSrv);
	ASSERT_NE(checker, nullptr) << "a failed texture answers the checker's SRV";
	EXPECT_EQ(checker->Name, FString(CheckerName));
	EXPECT_EQ(checker->Gpu->Width, 8u);
#else
	EXPECT_EQ(failedSrv, InvalidSrv) << "no checker in Release";
	EXPECT_EQ(world.Device.CountOps(CFakeTextureDevice::EOp::Create), 2u);
#endif
	EXPECT_EQ(world.Pool.GetResidentBytes(), good.Plan.FootprintBytes) << "a failed texture holds no GPU memory";
	// Its slot state says failed (kept, uncharged, answering the checker's SRV in dev builds); the published one's does not.
	const STexturePoolSlotState failedState = world.Pool.GetSlotState(handles[0].GetSlot());
	EXPECT_TRUE(failedState.bFailed);
	EXPECT_FALSE(failedState.bQueued || failedState.bWritten || failedState.bPublished);
	EXPECT_EQ(failedState.Srv, failedSrv);
	EXPECT_EQ(failedState.Bytes, 0u);
	const STexturePoolSlotState publishedState = world.Pool.GetSlotState(handles[1].GetSlot());
	EXPECT_FALSE(publishedState.bFailed);
	EXPECT_TRUE(publishedState.bPublished);
	world.World.Handles = std::move(handles);
}

TEST(GpuTexturePoolTest, InDevBuildsTheEpochMovesWhenAFailedTextureStartsAnsweringTheChecker)
{
	// Two textures whose first GPU write fails, one a tick (each over UploadBudgetMB=1), then one that loads.
	STextureWorldDesc desc = Manual();
	desc.Gpu.UploadBudgetMB = 1u;
	CTextureWorld world(desc);
	const SSyntheticTexture badA = MakeSyntheticTexture(512u, 512u, 1u, ETextureColorSpace::Srgb, 85u);
	const SSyntheticTexture badB = MakeSyntheticTexture(512u, 512u, 1u, ETextureColorSpace::Srgb, 86u);
	const SSyntheticTexture good = MakeSyntheticTexture(64u, 64u, 0u, ETextureColorSpace::Srgb, 87u);
	const uint32 failing = static_cast<uint32>(badA.Chunks[1].size());
	ASSERT_EQ(badB.Chunks[1].size(), failing);
	ASSERT_NE(good.Chunks[1].size(), failing);
	world.World.Fake.SetFaultHook([failing] (const CFakeIoBackend::SReadInfo& Read)
	{
		CFakeIoBackend::SReadFault fault;
		fault.bFail = Read.Path.IsEmpty() && Read.Size == failing;
		return fault;
	});
	std::vector<CStreamableHandle> handles;
	handles.push_back(world.Claim(world.Add(1u, badA)));
	handles.push_back(world.Claim(world.Add(2u, badB)));
	handles.push_back(world.Claim(world.Add(3u, good)));
	ASSERT_TRUE(world.LoadsComplete(handles, true));
	constexpr uint64 dev = FRT_WITH_DEV_TOOLS ? 1u : 0u;

	world.Tick();   // A issued
	ASSERT_EQ(world.Pool.GetResidencyEpoch(), 0u);
	(void)world.World.Fake.CompleteAll();
	world.Tick();   // A fails (the checker does not exist yet), B issued; the tick then makes the checker in dev builds
	EXPECT_EQ(world.Pool.GetStats().Failed, 1u);
	EXPECT_EQ(world.Pool.GetResidencyEpoch(), dev) << "A answers the checker from now on: its rows must follow";
	(void)world.World.Fake.CompleteAll();
	world.Tick();   // B fails, the checker there already; the good one issued
	EXPECT_EQ(world.Pool.GetStats().Failed, 2u);
	EXPECT_EQ(world.Pool.GetResidencyEpoch(), 2u * dev) << "B answers the checker at once";
	(void)world.World.Fake.CompleteAll();
	world.Tick();   // the good one publishes
	EXPECT_EQ(world.Device.CountOps(CFakeTextureDevice::EOp::Publish), 1u);
	EXPECT_EQ(world.Pool.GetResidencyEpoch(), 1u + 2u * dev);
	EXPECT_EQ(world.SrvOf(handles[0]), world.SrvOf(handles[1]));
#if FRT_WITH_DEV_TOOLS
	const CFakeTextureDevice::STexture* const checker = world.Device.FindBySrv(world.SrvOf(handles[0]));
	ASSERT_NE(checker, nullptr);
	EXPECT_EQ(checker->Name, FString(CheckerName));
#else
	EXPECT_EQ(world.SrvOf(handles[0]), InvalidSrv) << "no checker in Release, so no answer changes and the epoch stays";
#endif
	world.World.Handles = std::move(handles);
}

// Decision 18 for a texture the pool never admitted: its load failed before Finalize could hand it over (here its cooked
// header is damaged, so Decode refuses it), so its slot is Failed with no pool entry. The pool learns of such a texture only
// when asked for its SRV. In dev builds it then answers the generated checker, as a failed write does: one first asked
// about after it failed asks for the checker, which the next tick makes, the epoch moving; one asked about while it still
// loaded answers the checker from the tick in which it failed, the epoch moving again, since its SRV changed from none to
// the checker's and the rows that name it must follow. In Release it answers no SRV, no checker is made and the epoch stays.
TEST(GpuTexturePoolTest, ATextureWhoseLoadFailedBeforeThePoolSawItAnswersTheCheckerInDevBuildsAndNoSrvInRelease)
{
	SSyntheticTexture brokenA = MakeSyntheticTexture(64u, 64u, 0u, ETextureColorSpace::Srgb, 91u);
	SSyntheticTexture brokenB = MakeSyntheticTexture(64u, 64u, 0u, ETextureColorSpace::Srgb, 92u);
	brokenA.Chunks[0][0] ^= 0x20u;   // the magic: no cooked container
	brokenB.Chunks[0][0] ^= 0x20u;
	CTextureWorld world(Scheduled());
	test::CLogCapture capture;
	constexpr uint32 dev = FRT_WITH_DEV_TOOLS ? 1u : 0u;
	std::vector<CStreamableHandle> handles;
	handles.push_back(world.Claim(world.Add(1u, brokenA)));
	const HAsset a = handles[0].GetSlot();
	ASSERT_TRUE(a.IsValid());
	ASSERT_TRUE(world.FramesUntil([&] { return world.World.StateOf(a) == EAssetState::Failed; }));
	world.Frame();
	EXPECT_EQ(CountLines(capture, FRT_WITH_DEV_TOOLS ? "LOAD001" : "LOAD003"), 1u);
	EXPECT_EQ(CountLines(capture, "no cooked container"), 1u) << "Decode refused it";
	EXPECT_EQ(world.Device.CountOps(CFakeTextureDevice::EOp::Create), 0u)
		<< "nothing admitted, nothing asked: nothing made";
	const STexturePoolSlotState state = world.Pool.GetSlotState(a);
	EXPECT_FALSE(state.bFailed || state.bQueued || state.bWritten || state.bPublished) << "the pool never admitted it";

	// Asked after it failed: no checker yet; the next tick makes it.
	const uint64 epoch = world.Pool.GetResidencyEpoch();
	EXPECT_EQ(world.Pool.GetSrv(a), InvalidSrv);
	world.Tick();
	EXPECT_EQ(world.Device.CountOps(CFakeTextureDevice::EOp::Create), dev) << "the checker, in dev builds only";
	EXPECT_EQ(world.Pool.GetResidencyEpoch(), epoch + dev) << "A answers the checker from now on: its rows must follow";
	const uint32 srvA = world.Pool.GetSrv(a);
#if FRT_WITH_DEV_TOOLS
	const CFakeTextureDevice::STexture* const checker = world.Device.FindBySrv(srvA);
	ASSERT_NE(checker, nullptr) << "a failed texture answers the checker's SRV";
	EXPECT_EQ(checker->Name, FString(CheckerName));
#else
	EXPECT_EQ(srvA, InvalidSrv) << "no checker in Release";
#endif

	// Asked while it loads, then it fails: it answers the checker (there already) from the tick in which it failed.
	handles.push_back(world.Claim(world.Add(2u, brokenB)));
	const HAsset b = handles[1].GetSlot();
	ASSERT_TRUE(b.IsValid());
	EXPECT_EQ(world.Pool.GetSrv(b), InvalidSrv) << "loading: no SRV";
	ASSERT_TRUE(world.FramesUntil([&] { return world.World.StateOf(b) == EAssetState::Failed; }));
	EXPECT_EQ(world.Pool.GetResidencyEpoch(), epoch + 2u * dev) << "B's SRV changed in the tick in which it failed";
	EXPECT_EQ(world.Pool.GetSrv(b), srvA);
	for (uint32 frame = 0u; frame < 3u; ++frame)
	{
		world.Frame();
	}
	EXPECT_EQ(world.Pool.GetResidencyEpoch(), epoch + 2u * dev) << "each failure moves the epoch once";
	EXPECT_EQ(world.Device.CountOps(CFakeTextureDevice::EOp::Create), dev) << "one checker for every failed texture";
	EXPECT_EQ(CountLines(capture, FRT_WITH_DEV_TOOLS ? "LOAD001" : "LOAD003"), 2u);
	EXPECT_TRUE(world.Pool.IsIdle());
	world.World.Handles = std::move(handles);
}

TEST(GpuTexturePoolTest, ARefusedWriteFailsItsTextureAndATooLargeOneNamesIoStagingMB)
{
	// The pool's dispatcher over a backend that takes 64 KiB a request (as DirectStorage's under a small IoStagingMB):
	// the 300x200 texture's mip 0 (255920 bytes) is refused, never split.
	CTextureWorld world(Scheduled());
	CFakeIoBackend::SDesc limited;
	limited.MaxReadBytes = 64u * 1024u;
	CFakeIoBackend backend(limited);
	backend.AttachGpuDevice(&world.DeviceToken);
	CIoDispatcher dispatcher(backend, world.World.Source, world.World.Pool, &world.World.Heap);
	world.Pool.Attach(dispatcher, SGpuResidencyDesc {});
	test::CLogCapture capture;
	std::vector<CStreamableHandle> handles;
	handles.push_back(world.Claim(world.Add(1u, MakeSyntheticTexture(300u, 200u, 0u, ETextureColorSpace::Srgb, 83u))));
	handles.push_back(world.Claim(world.Add(2u, MakeSyntheticTexture(64u, 64u, 0u, ETextureColorSpace::Srgb, 84u))));
	ASSERT_TRUE(world.FramesUntil([&] { return world.Pool.IsIdle() && world.World.Get().IsIdle(); }));
	EXPECT_EQ(world.Pool.GetStats().Failed, 1u);
	EXPECT_EQ(CountLines(capture, "the I/O backend refused its GPU write"), 1u);
	EXPECT_EQ(CountLines(capture, "[Assets] IoStagingMB must be at least 16"), 1u);
	EXPECT_EQ(CountLines(capture, "a 255920-byte write, more than the 65536 bytes"), 1u)
		<< "the line names the write's size";
	EXPECT_NE(world.SrvOf(handles[1]), InvalidSrv) << "a write that fits goes";
	world.World.Handles = std::move(handles);
	world.Detach();
	dispatcher.DrainForBarrier();
	(void)dispatcher.DrainCompletions([] (SIoGroupResult&) {});
	EXPECT_EQ(backend.ViolationCount(), 0u);
}

TEST(GpuTexturePoolTest, TheMeanColourIsWhiteUntilPublishedAndANullHandleAnswersNoSrvAndWhite)
{
	CTextureWorld world(Manual());
	EXPECT_EQ(world.Pool.GetSrv(HAsset {}), InvalidSrv);
	const DirectX::XMFLOAT4 none = world.Pool.GetAverageColor(HAsset {});
	EXPECT_TRUE(none.x == 1.0f && none.y == 1.0f && none.z == 1.0f && none.w == 1.0f);
	const SSyntheticTexture texture = MakeSyntheticTexture(64u, 64u, 0u, ETextureColorSpace::Srgb, 200u);
	std::vector<CStreamableHandle> handles;
	handles.push_back(world.Claim(world.Add(1u, texture)));
	ASSERT_TRUE(world.LoadsComplete(handles, true));
	const HAsset slot = handles[0].GetSlot();
	world.Tick();
	EXPECT_EQ(world.Pool.GetAverageColor(slot).x, 1.0f) << "white while written";
	(void)world.World.Fake.CompleteAll();
	world.Tick();
	const std::array<float, 4> mean = texture.Cooked.GetMeanColor();
	const DirectX::XMFLOAT4 published = world.Pool.GetAverageColor(slot);
	EXPECT_EQ(published.x, mean[0]);
	EXPECT_EQ(published.y, mean[1]);
	EXPECT_EQ(published.z, mean[2]);
	EXPECT_EQ(published.w, mean[3]);
	EXPECT_NE(mean[0], 1.0f);
	world.World.Handles = std::move(handles);
}


// ---------------- Placement (M9a decisions 24, 28, 29; piece H9) ----------------


namespace
{
constexpr uint8 StaleByte = 0xCDu;


/**
 * The fake device's textures as placed ones are (placed memory is not zeroed, port R15): every subresource of a texture is
 * filled with a stale byte when it is created, as if a released texture had left it there. At each publication it checks,
 * subresource by subresource, that the texture holds the cooked texture's bytes - every subresource received its write in
 * the texture's group before the pool published it - and counts the subresources checked and the ones still stale. The
 * rest goes to the fake device it wraps (its ops, counts and textures). The textures are told apart by their size.
 */
class CPlacedTextureDevice final : public graphics::ITextureDeviceOps
{
public:
	CPlacedTextureDevice (CFakeTextureDevice& InInner, std::vector<const SSyntheticTexture*> InExpected)
		: Inner(InInner)
		, Expected(std::move(InExpected))
	{}

	virtual graphics::STextureGpu Create (const graphics::STextureCreateDesc& Desc) override
	{
		const graphics::STextureGpu gpu = Inner.Create(Desc);
		if (gpu.Index < Inner.Textures.size() && Inner.Textures[gpu.Index].Gpu)
		{
			for (std::vector<uint8>& subresource : Inner.Textures[gpu.Index].Gpu->Subresources)
			{
				std::fill(subresource.begin(), subresource.end(), StaleByte);
			}
		}
		return gpu;
	}

	virtual void Publish (
		graphics::STextureGpu Texture,
		const platform::SNativeFence& Fence,
		graphics::CRenderContext& Render) override
	{
		if (Texture.Index < Inner.Textures.size() && Inner.Textures[Texture.Index].Gpu)
		{
			const test::CFakeGpuTexture& gpu = *Inner.Textures[Texture.Index].Gpu;
			const auto expected = std::find_if(
				Expected.begin(), Expected.end(), [&] (const SSyntheticTexture* Candidate)
			{
				return Candidate->Plan.Mips[0].Width == gpu.Width && Candidate->Plan.Mips[0].Height == gpu.Height;
			});
			for (uint32 mip = 0u; mip < gpu.MipCount; ++mip)
			{
				++Checked;
				if (expected == Expected.end() || gpu.ReadTight(mip) != (*expected)->TightMips[mip])
				{
					++Stale;
				}
			}
		}
		Inner.Publish(Texture, Fence, Render);
	}

	virtual void Release (graphics::STextureGpu Texture) override { Inner.Release(Texture); }

	CFakeTextureDevice& Inner;
	std::vector<const SSyntheticTexture*> Expected;
	uint32 Checked = 0u;   // subresources checked at publication
	uint32 Stale = 0u;     // ... of which did not hold the cooked bytes
};
}


TEST(GpuTexturePoolTest, EverySubresourceOfAPlacedTextureReceivesAWriteInItsGroupBeforePublication)
{
	// Placed memory holds what a released resource left (port R15): the pool may publish a texture only once its group wrote
	// every subresource. Every chunk kind: a banded mip 0 (two bands), mips of their own and the Tail; and a texture all Tail.
	const SSyntheticTexture banded = MakeSyntheticTexture(2048u, 2050u, 0u, ETextureColorSpace::Srgb, 31u);
	const SSyntheticTexture tail = MakeSyntheticTexture(40u, 24u, 0u, ETextureColorSpace::Normal, 32u);
	ASSERT_EQ(banded.Plan.Mips[0].BulkCount, 2u);
	ASSERT_EQ(tail.Plan.Chunks.size(), 1u);
	std::optional<CPlacedTextureDevice> placed;   // outlives the world, whose detach releases through it
	STextureWorldDesc desc = Scheduled(3u, 2.0, 0.5, 5.0);
	desc.bDeterministic = true;
	CTextureWorld world(desc);
	placed.emplace(world.Device, std::vector<const SSyntheticTexture*> { &banded, &tail });
	world.Pool.Initialize(*placed);
	std::vector<CStreamableHandle> handles;
	handles.push_back(world.Claim(world.Add(1u, banded)));
	handles.push_back(world.Claim(world.Add(2u, tail)));
	ASSERT_TRUE(world.FramesUntil([&] { return world.Pool.IsIdle() && world.World.Get().IsIdle(); }));
	EXPECT_EQ(world.Device.CountOps(CFakeTextureDevice::EOp::Publish), 2u);
	EXPECT_EQ(placed->Checked, banded.Plan.MipCount + tail.Plan.MipCount)
		<< "every subresource of both textures checked";
	EXPECT_EQ(placed->Stale, 0u) << "a subresource was published before its write landed";
	EXPECT_EQ(world.Device.PublishedBeforeFence, 0u);
	world.World.Handles = std::move(handles);
	world.Detach();
}

TEST(GpuTexturePoolTest, TheBudgetIsComputeGpuPoolBudgetsTextureShareWithNoFigureMoved)
{
	// M9a decision 24: the one split; at M8's defaults 1344 MB, and every share in [0, 1] as M8's own rounding gave it.
	CTextureWorld world(Manual());
	EXPECT_EQ(world.Pool.GetBudgetBytes(), 1344ull * 1024ull * 1024ull);
	const SGpuResidencyDesc variants[] = {
		SGpuResidencyDesc {},
		SGpuResidencyDesc { 96u, 4096u, 0.5f, 256u },
		SGpuResidencyDesc { 96u, 2048u, 0.0f, 128u },
		SGpuResidencyDesc { 96u, 2048u, 1.0f, 128u },
		SGpuResidencyDesc { 96u, 100u, 0.7f, 128u },   // the staging takes it all
		SGpuResidencyDesc { 96u, 3000u, 0.33f, 64u },
	};
	for (const SGpuResidencyDesc& gpu : variants)
	{
		world.Pool.Attach(world.World.Engine().GetIoDispatcher(), gpu);
		const uint64 total =
			gpu.DeterministicGpuBudgetMB > gpu.IoStagingMB ? gpu.DeterministicGpuBudgetMB - gpu.IoStagingMB : 0u;
		const uint64 m8 = static_cast<uint64>(std::llround(std::max(
			static_cast<double>(total) * 1024.0 * static_cast<double>(gpu.GpuTextureShare), 0.0))) * 1024u;
		EXPECT_EQ(world.Pool.GetBudgetBytes(), ComputeGpuPoolBudgets(gpu).Textures) << gpu.GpuTextureShare;
		EXPECT_EQ(world.Pool.GetBudgetBytes(), m8) << "M8's figure moved, share " << gpu.GpuTextureShare;
	}
}

// ---------------- The nvrhi device side, on WARP ----------------

#if FRT_WITH_DEV_TOOLS
namespace
{
// The dispatcher's chunk source: the pool's writes come from memory, so nothing resolves.
class CNoChunkSource final : public IChunkSource
{
public:
	virtual bool Resolve (const SIoChunkId& /*Id*/, SIoChunkLocation& /*Out*/) const override { return false; }
	virtual bool OpenFile (uint32 /*FileIndex*/, FString& /*OutPath*/) const override { return false; }
	virtual uint32 GetChunkCount (SAssetId64 /*Asset*/) const override { return 0u; }
};


/**
 * An I/O backend that takes every batch and reports none until ReportAll (an I/O thread that never reported, made certain):
 * it never touches a write's destination or source. ReportAll reports each batch's groups written, to the sink it was issued
 * with, once.
 */
class CSilentIo final : public platform::IIoBackend
{
public:
	[[nodiscard]] virtual FStringView GetName () const noexcept override { return "Silent"; }

	virtual platform::HIoFile OpenFile (FStringView /*Path*/, FString* OutError = nullptr) override
	{
		if (OutError != nullptr)
		{
			*OutError = FString("the silent backend opens no file");
		}
		return {};
	}

	virtual void CloseFile (platform::HIoFile /*File*/) override {}
	virtual void AttachGpuDevice (void* /*NativeDevice*/) override {}
	virtual void Cancel (uint64 /*TagMask*/, uint64 /*TagValue*/) override {}

	virtual bool GetGpuFence (platform::HIoBatch /*Batch*/, platform::SNativeFence& /*Out*/) const override
	{
		return false;
	}

	[[nodiscard]] virtual platform::SIoBackendStats GetStats () const override { return {}; }

	virtual platform::HIoBatch Issue (
		std::span<const platform::SIoRead> /*Reads*/,
		std::span<const uint32> GroupEnds,
		platform::EIoPriority /*Priority*/,
		platform::IIoCompletionSink& Sink) override
	{
		SHeld& held = Held.emplace_back();
		held.Handle = platform::HIoBatch { ++NextBatch };
		held.Sink = &Sink;
		held.Groups = static_cast<uint32>(GroupEnds.size());
		return held.Handle;
	}

	// Every batch held so far reports its groups written; returns how many batches reported.
	uint32 ReportAll ()
	{
		std::vector<SHeld> held;
		held.swap(Held);
		for (const SHeld& batch : held)
		{
			for (uint32 group = 0u; group < batch.Groups; ++group)
			{
				const platform::SIoGroupStatus status { group, false, 0u };
				batch.Sink->OnGroupsComplete(batch.Handle, std::span<const platform::SIoGroupStatus>(&status, 1u));
			}
		}
		return static_cast<uint32>(held.size());
	}

	[[nodiscard]] uint32 GetHeldCount () const { return static_cast<uint32>(Held.size()); }

private:
	struct SHeld
	{
		platform::HIoBatch Handle;
		platform::IIoCompletionSink* Sink = nullptr;
		uint32 Groups = 0u;
	};


	std::vector<SHeld> Held;
	uint64 NextBatch = 0u;
};


/**
 * A CDevice over a WARP backend, driven as the renderer drives it: frames with a fence value each (BeginFrame, the frame's
 * list on a render context, execute, signal, wait), the deferred releases processed with the completed value after each.
 * Shut down before the backend goes.
 */
class CWarpRig
{
public:
	explicit CWarpRig (graphics::rhi::IGpuBackend& InBackend)
		: Backend(InBackend)
	{
		Device.Init(Backend.GetDevice(), Backend.GetCaps(), Backend.GetLiveObjects());
		Device.BeginFrame(NextValue);
	}

	~CWarpRig () { Shutdown(); }

	CWarpRig (const CWarpRig&) = delete;
	CWarpRig& operator= (const CWarpRig&) = delete;

	void Shutdown ()
	{
		if (bShutDown)
		{
			return;
		}
		bShutDown = true;
		Backend.Signal(NextValue);
		Backend.WaitForValue(NextValue);
		Device.Shutdown();
		Backend.GetDevice()->runGarbageCollection();
	}

	// One frame: Record's commands on the frame's list, the barriers flushed, the list run after its external waits; the frame's
	// fence waited for and the deferred releases processed.
	template <typename TRecord>
	void Frame (TRecord&& Record)
	{
		nvrhi::IDevice& nvrhiDevice = *Backend.GetDevice();
		const uint64 value = NextValue;
		{
			nvrhi::CommandListHandle list = nvrhiDevice.createCommandList();
			list->open();
			list->setEnableAutomaticBarriers(false);
			graphics::CRenderContext render;
			render.Device = &Device;
			render.CommandList = list.Get();
			render.FrameNumber = ++FrameNumber;
			render.ExternalWaits = &Waits;
			Record(render);
			render.FlushBarriers();
			list->close();
			for (const platform::SNativeFence& wait : Waits)
			{
				Backend.QueueWaitExternal(wait);
			}
			Waits.clear();
			nvrhiDevice.executeCommandList(list);
		}
		Backend.Signal(value);
		Backend.WaitForValue(value);
		Device.ProcessDeferredReleases(Backend.GetCompletedValue());
		nvrhiDevice.runGarbageCollection();
		Device.BeginFrame(++NextValue);
	}

	graphics::rhi::IGpuBackend& Backend;
	graphics::rhi::CDevice Device;
	std::vector<platform::SNativeFence> Waits;
	uint64 FrameNumber = 0u;
	uint64 NextValue = 1u;
	bool bShutDown = false;
};


// Texture as frt.Texture's Finalize admits it (TextureType.cpp): the payload's fields from its cooked header, its mip table,
// its bulk chunks as blocks of Heap.
void AdmitSynthetic (
	CGpuTexturePool& Pool,
	HAsset Owner,
	uint64 Order,
	const SSyntheticTexture& Texture,
	CAssetHeap& Heap)
{
	graphics::STexture desc;
	desc.Width = Texture.Cooked.Width;
	desc.Height = Texture.Cooked.Height;
	desc.MipCount = Texture.Cooked.GetMipCount();
	desc.ColorSpace = Texture.Cooked.ColorSpace;
	desc.Format = Texture.Cooked.Format;
	desc.TightBytes = Texture.Cooked.TightBytes;
	desc.FootprintBytes = Texture.Cooked.FootprintBytes;
	std::vector<SAssetHeapBlock> bulk;
	for (size_t i = 1u; i < Texture.Chunks.size(); ++i)
	{
		SAssetHeapBlock block =
			Heap.Allocate(Texture.Chunks[i].size(), 64u, SAssetHeapTag { EAssetHeapClass::Test, 0u, 0u });
		ASSERT_TRUE(block.IsValid());
		std::memcpy(block.GetData(), Texture.Chunks[i].data(), Texture.Chunks[i].size());
		bulk.push_back(std::move(block));
	}
	Pool.Admit(Owner, SIssueOrder { Order, 0u }, desc, Texture.Cooked.Mips, std::move(bulk));
}

// The error lines Capture holds.
std::vector<FString> ErrorLines (const test::CLogCapture& Capture)
{
	std::vector<FString> errors;
	for (const test::CLogCapture::SEntry& entry : Capture.GetEntries())
	{
		if (entry.Level == log::ELevel::Error)
		{
			errors.push_back(entry.Line);
		}
	}
	return errors;
}
}


TEST(GpuTexturePoolTest, OnWarpATextureTheDeviceCannotCreateFailsInOneLineThatSaysWhy)
{
	// The nvrhi device side's failure path, which the fake device cannot reach (cross-piece finding G3-2): a texture whose
	// placed creation throws after its bind (Device.cpp's dev seam) fails in exactly one error line, the pool's LOAD001 line,
	// which names it and carries the device's reason, as the geometry pool's failed buffers do (S1-58).
	FString error;
	std::unique_ptr<graphics::rhi::IGpuBackend> backend = graphics::rhi::gputest::CreateWarpBackend(&error);
	ASSERT_TRUE(backend) << error.CStr();
	{
		CWarpRig rig(*backend);
		CSilentIo io;
		{
			CAssetHeap heap;
			const SSyntheticTexture texture = MakeSyntheticTexture(8u, 8u, 1u, ETextureColorSpace::Srgb, 41u);
			jobs::CWorkerPool workers(jobs::SWorkerPoolDesc { .ThreadCount = 1u, .Name = "FRT TexturePoolWarpTest" });
			CNoChunkSource source;
			CIoDispatcher dispatcher(io, source, workers, &heap);
			{
				CGpuTexturePool pool;
				pool.Initialize(rig.Device, *backend);
				pool.Attach(dispatcher, SGpuResidencyDesc {});
				const HAsset owner { 7u, 1u };
				AdmitSynthetic(pool, owner, 1u, texture, heap);

				test::CLogCapture capture;
				graphics::rhi::SetPlacementFaultsForTest(0u, false, 1u);
				rig.Frame([&] (graphics::CRenderContext& Render)
				{
					pool.TickGpu(SResidencyContext { rig.FrameNumber, false, 120u }, Render);
				});
				graphics::rhi::SetPlacementFaultsForTest(0u, false, 0u);

				const std::vector<FString> errors = ErrorLines(capture);
				FString all;
				for (const FString& line : errors)
				{
					all += line.View();
				}
				EXPECT_EQ(errors.size(), 1u) << "one failed texture, one line:\n" << all.CStr();
				const FString line = !errors.empty() ? errors.back() : FString();
				EXPECT_TRUE(line.View().StartsWith(
					FString::Format("[assets] {} texture ", FormatDiagnosticCode(Load001)).View()))
					<< line.CStr();
				EXPECT_TRUE(
					line.Contains("its GPU texture could not be created: a creation made to fail after its bind"))
					<< "the device's reason: " << line.CStr();
				EXPECT_TRUE(pool.GetSlotState(owner).bFailed);
				EXPECT_EQ(pool.GetStats().Failed, 1u);
				EXPECT_EQ(io.GetHeldCount(), 0u) << "no write for a texture never made";

				// The renderer's detach: the drain, every texture (the dev checker included) released, their releases retired.
				EXPECT_TRUE(pool.DrainForDetach(1.0));
				pool.ReleaseAll();
				rig.Frame([] (graphics::CRenderContext&) {});
				EXPECT_EQ(rig.Device.GetHeapAllocatorStats().Ranges, 0u)
					<< "the failed texture's range came back as its creation threw";
				pool.Shutdown();
			}
			dispatcher.DrainForBarrier();
			(void)dispatcher.DrainCompletions([] (SIoGroupResult&) {});
		}
		rig.Shutdown();
	}
	backend.reset();
}

TEST(GpuTexturePoolTest, OnWarpAPoolThatGoesWithABatchNeverReportedAbandonsItsTextureForTheProcessInOneLine)
{
	// Cross-piece finding G3-1: a pool destroyed with a batch whose I/O thread never reported (a detach whose drain gave up)
	// keeps the batch (LeakInFlight), and the texture that batch writes into must stay too: the frame fence a Destroy retires
	// it with orders nothing against a DirectStorage write, and the device's Shutdown would free it and its placement heap
	// under it. So its placed range stays placed past every later frame fence, the device counts one abandoned resource of that
	// range's bytes, and its Shutdown says so in one line. Its bulk blocks stay while the backend may still read them and go at
	// its late report (finding 1 of xf3's review), so the asset heap they came from goes empty, as the process's own heap must
	// by the end (it asserts so).
	FString error;
	std::unique_ptr<graphics::rhi::IGpuBackend> backend = graphics::rhi::gputest::CreateWarpBackend(&error);
	ASSERT_TRUE(backend) << error.CStr();
	{
		test::CLogCapture capture;
		CWarpRig rig(*backend);
		CSilentIo io;
		// The heap of the batch's bulk blocks: kept for the process (released, never destroyed) only if a block outlives the late
		// report, so that failure is an expectation's, not the heap's assertion.
		auto heap = std::make_unique<CAssetHeap>();
		{
			const SSyntheticTexture texture = MakeSyntheticTexture(64u, 64u, 1u, ETextureColorSpace::Srgb, 42u);
			jobs::CWorkerPool workers(jobs::SWorkerPoolDesc { .ThreadCount = 1u, .Name = "FRT TexturePoolWarpTest" });
			CNoChunkSource source;
			CIoDispatcher dispatcher(io, source, workers, heap.get());
			uint64 placedBytes = 0u;
			{
				CGpuTexturePool pool;
				pool.Initialize(rig.Device, *backend);
				pool.Attach(dispatcher, SGpuResidencyDesc {});
				AdmitSynthetic(pool, HAsset { 9u, 1u }, 1u, texture, *heap);
				rig.Frame([&] (graphics::CRenderContext& Render)
				{
					pool.TickGpu(SResidencyContext { rig.FrameNumber, false, 120u }, Render);
				});
				EXPECT_EQ(io.GetHeldCount(), 1u) << "one batch issued, never reported";
				EXPECT_EQ(rig.Device.GetHeapAllocatorStats().Ranges, 1u) << "the texture's placed range";
				placedBytes = rig.Device.GetHeapAllocatorStats().UsedBytes;

				// The renderer's detach gives up on the batch; ReleaseAll leaves its texture to it; then the pool goes.
				EXPECT_FALSE(pool.DrainForDetach(0.05));
				pool.ReleaseAll();
			}
			rig.Frame([] (graphics::CRenderContext&) {});
			rig.Frame([] (graphics::CRenderContext&) {});
			EXPECT_EQ(rig.Device.GetHeapAllocatorStats().Ranges, 1u)
				<< "the texture the leaked batch writes was released: its range came back";
			EXPECT_EQ(rig.Device.GetHeapAllocatorStats().UsedBytes, placedBytes);
			EXPECT_EQ(rig.Device.GetAbandonedStats().Resources, 1u);
			EXPECT_EQ(rig.Device.GetAbandonedStats().PlacedBytes, placedBytes);
			EXPECT_NE(heap->GetTotal().Blocks, 0u)
				<< "the unreported batch's bulk blocks stay while the backend may read them";

			// The I/O thread reports at last: into the batch the pool kept for it, which lets its bulk blocks go.
			EXPECT_EQ(io.ReportAll(), 1u);
			EXPECT_EQ(heap->GetTotal().Blocks, 0u) << "a bulk block outlived the leaked batch's last report";
			dispatcher.DrainForBarrier();
			(void)dispatcher.DrainCompletions([] (SIoGroupResult&) {});
		}
		if (heap->GetTotal().Blocks != 0u)
		{
			(void)heap.release();   // failed above: kept, as it may not go with a block
		}
		heap.reset();
		rig.Shutdown();
		uint32 lines = 0u;
		FString line;
		for (const test::CLogCapture::SEntry& entry : capture.GetEntries())
		{
			if (entry.Line.Contains("[rhi]") && entry.Line.Contains("abandoned"))
			{
				++lines;
				line = entry.Line;
			}
		}
		EXPECT_EQ(lines, 1u) << "the abandoned texture, counted in one line";
		EXPECT_TRUE(line.Contains("1 resource(s) a GPU write could still reach")) << line.CStr();
	}
	backend.reset();
}

TEST(GpuTexturePoolTest, OnWarpAnAbandonedTextureIsHeldForTheProcessPastTheDevicesShutdown)
{
	// Finding 4 of xf3's review: what CDevice::Abandon keeps for the process (the pool's LeakInFlight gives it a leaked batch's
	// textures) is the destination itself, not only its range's bookkeeping, its count and its line, which the case above
	// checks (its I/O backend never touches a destination, so a texture freed under it would pass). A placed texture made as
	// the nvrhi texture ops make one is abandoned while the test holds a probe reference of its own, so nothing is freed under
	// the test whatever Abandon does: past the device's Shutdown and nvrhi's garbage collection exactly one reference besides
	// the probe's still holds it, the process's, and its native resource still describes it. Once the probe lets go, the
	// texture stays alive for the process, as every abandoned resource does.
	FString error;
	std::unique_ptr<graphics::rhi::IGpuBackend> backend = graphics::rhi::gputest::CreateWarpBackend(&error);
	ASSERT_TRUE(backend) << error.CStr();
	constexpr uint32 Size = 64u;
	nvrhi::TextureHandle probe;
	void* native = nullptr;
	{
		test::CLogCapture capture;   // takes the Shutdown's abandoned line, which the case above checks
		CWarpRig rig(*backend);
		graphics::rhi::CGpuHeapAllocator& allocator = rig.Device.CreateHeapAllocator("AbandonProbe");
		nvrhi::TextureDesc desc;
		desc.setWidth(Size)
			.setHeight(Size)
			.setMipLevels(1u)
			.setFormat(nvrhi::Format::RGBA8_UNORM)
			.setIsTypeless(true)
			.setInitialState(nvrhi::ResourceStates::Common)
			.setKeepInitialState(false)
			.setDebugName("/WarpTest/Abandoned.texture");
		desc.isShaderResource = true;
		graphics::rhi::SGpuTexture texture = rig.Device.CreateTexture(
			desc, graphics::rhi::STextureViews { nvrhi::Format::SRGBA8_UNORM },
			graphics::rhi::SGpuPlacement { &allocator });
		ASSERT_TRUE(texture.IsValid());
		ASSERT_TRUE(texture.Placed.IsValid());
		probe = texture.Texture;
		native = backend->GetNativeTextureForIo(*texture.Texture);
		rig.Device.Abandon(texture);
		EXPECT_FALSE(texture.IsValid());
		EXPECT_EQ(rig.Device.GetAbandonedStats().Resources, 1u);
		rig.Frame([] (graphics::CRenderContext&) {});
		rig.Frame([] (graphics::CRenderContext&) {});
		rig.Shutdown();
	}
	ASSERT_TRUE(probe);
	EXPECT_EQ(probe->GetRefCount(), 2u)
		<< "the probe's reference and the process's: the abandoned texture would have gone without the probe";
	uint32 width = 0u;
	uint32 height = 0u;
	uint32 mips = 0u;
	EXPECT_TRUE(graphics::rhi::gputest::DescribeNativeTexture(native, width, height, mips));
	EXPECT_EQ(width, Size);
	EXPECT_EQ(height, Size);
	EXPECT_EQ(mips, 1u);
	probe = nullptr;   // before nvrhi's device; the process's reference stays
	backend.reset();
}
#endif

#endif
