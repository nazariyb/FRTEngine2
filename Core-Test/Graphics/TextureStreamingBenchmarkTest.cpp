// The texture runtime's benchmarks (M8 decision 41; piece R8a; AssetManager-Design §5.11 has no texture row): what loading
// textures through the GpuTextures pool costs, over the package path every build has - a loose cook the test writes with
// the cooker's own writers (the Header through WriteCookedTextureHeader, each chunk file through WriteLooseChunkFile, the
// registry through WriteCookedRegistry), read through CLooseChunkSource by the blocking backend, which the fake I/O backend
// wraps so that the pool's GPU writes land in CFakeTextureDevice's textures. So both cases run in Release too, and join
// the nightly's registry filter as new figures at M8 (N8), judged by RelativePerf from M9a.
//
// - SixtyFourCookedTexturesLoadThroughThePool: 64 synthetic 256x256 textures (three chunks each), one untimed warm-up pass
//   (the files in the OS cache), then the median of 5 passes, each a new manager and a new fake-device pool; a pass is one
//   claim (Request) per texture and frames - the full Pump, then the GPU tick - until every texture is published.
//   Figures: FinalizeUsPerTexture (the time inside frt.Texture's Finalize, which hands the texture to the pool; the mesh
//   rule "Finalize <= 0.2 ms whatever the size" reported as its target), IssueUsPerTexture (the GPU ticks' time per
//   texture - issue, the dispatcher's and the backend's Issue, publication - less the fake device's own calls, which
//   allocate and zero each texture's memory: what the pool costs, not the fake), DeviceUsPerTexture (those calls,
//   reported) and LoadMs (the pass, reported). Each pass checks that every texture published and that a mip's bytes on
//   the fake GPU are its own.
// - IdlePumpWithTwoHundredResidentTextures: 200 small textures published, then the median of 1000 idle frames - the full
//   Pump, which ticks the pool's CPU side, and the GPU tick (IdlePumpUs): what every frame now pays for the pool, which
//   StreamableBenchmarkTest.IdlePump* never sees (it builds no renderer).
//
// Guards: none yet. Decision 42's guards are set by the orchestrator from its runs on the merged tip (three whole
// Development and Release Core-Test runs, ten runs alone), in a named commit; until then each figure is reported, and
// FinalizeUsPerTexture shows the target.
// (The warm-DDC case, SixtyFourTexturesLoadThroughThePoolFromAWarmDdc, builds through the real Texture builder and arrives
// once K8 is merged.)
#include <gtest/gtest.h>

#if !defined(FRT_HEADLESS)

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <system_error>
#include <vector>

#include "TestCommon.h"
#include "Assets/BenchmarkBudget.h"
#include "Assets/Runtime/FakeCatalog.h"
#include "Assets/Runtime/FakeIoBackend.h"
#include "Graphics/FakeTextureDevice.h"

#include "Assets/AssetTypes.h"
#include "Assets/Catalog/CookedRegistry.h"
#include "Assets/Cook/ChunkWriter.h"
#include "Assets/Cook/CookedRegistryWriter.h"
#include "Assets/Io/IoTypes.h"
#include "Assets/Io/LooseChunkSource.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Targets.h"
#include "Assets/Types/TextureType.h"
#include "Graphics/Render/RenderContext.h"
#include "Graphics/Render/Scene/GpuTexturePool.h"
#include "Hash/StableHash.h"
#include "Jobs/WorkerPool.h"
#include "Platform/BlockingIoBackend.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"

using namespace frt;
using namespace frt::assets;
using bench::CheckBudget;
using bench::SBudget;


namespace
{
constexpr const char* Prefix = "[textures]";
constexpr double WaitSeconds = 20.0;

[[nodiscard]] double NowSeconds ()
{
	return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

[[nodiscard]] double Median (std::vector<double> Values)
{
	std::sort(Values.begin(), Values.end());
	return Values.empty() ? 0.0 : Values[Values.size() / 2u];
}

// frt.Texture's loader, timed: what its Finalize takes (on the main thread, so a plain sum).
class CTimedTextureType final : public IAssetType
{
public:
	CTimedTextureType ()
		: Inner(GetTextureAssetType())
		, Info(Inner.GetInfo())
	{
		Info.Runtime = this;
	}

	const SAssetTypeInfo& GetInfo () const override { return Info; }
	EDecodeResult Decode (const SDecodeInput& In, SDecodeOutput& Out) const override { return Inner.Decode(In, Out); }
	EFinalizeResult Finalize (SFinalizeContext& Ctx, SDecodeOutput&& In, void*& InOutPayload) const override
	{
		const double start = NowSeconds();
		const EFinalizeResult result = Inner.Finalize(Ctx, std::move(In), InOutPayload);
		FinalizeSeconds += NowSeconds() - start;
		++Finalizes;
		return result;
	}
	void Unload (void* Payload, SUnloadContext& Ctx) const override { Inner.Unload(Payload, Ctx); }
	const void* GetPlaceholder (EPlaceholder Kind, reflect::TypeId Type, reflect::TypeId RowType) const override
	{
		return Inner.GetPlaceholder(Kind, Type, RowType);
	}
	IResidencyPool* GetPool () const override { return Inner.GetPool(); }
	uint64 GetReloadCost (const void* Payload) const override { return Inner.GetReloadCost(Payload); }

	mutable double FinalizeSeconds = 0.0;
	mutable uint32 Finalizes = 0u;

private:
	const IAssetType& Inner;
	SAssetTypeInfo Info;
};

// The fake device, timed: what its calls take inside the GPU ticks (Create allocates and zeroes the texture's memory).
class CTimedDevice final : public graphics::ITextureDeviceOps
{
public:
	graphics::STextureGpu Create (const graphics::STextureCreateDesc& Desc) override
	{
		const double start = NowSeconds();
		const graphics::STextureGpu gpu = Device.Create(Desc);
		Seconds += NowSeconds() - start;
		return gpu;
	}
	void Publish (graphics::STextureGpu Texture, const platform::SNativeFence& Fence, graphics::CRenderContext& Render) override
	{
		const double start = NowSeconds();
		Device.Publish(Texture, Fence, Render);
		Seconds += NowSeconds() - start;
	}
	void Release (graphics::STextureGpu Texture) override
	{
		const double start = NowSeconds();
		Device.Release(Texture);
		Seconds += NowSeconds() - start;
	}

	test::CFakeTextureDevice Device;
	double Seconds = 0.0;
};

/**
 * A loose cook of Count synthetic textures under a non-ASCII temp directory: Content/Chunks/<aa>/<id>.chunk written by the
 * chunk writer from each texture's chunks, and the cooked registry describing them, mounted for this target.
 */
class CCookedTextures
{
public:
	CCookedTextures (uint32 Count, uint32 Size)
		: Root(std::filesystem::temp_directory_path()
			/ FString::Format("FRT Текстури {} {}", platform::GetCurrentProcessId(), NextRoot.fetch_add(1u)).ToPath())
	{
		std::error_code ec;
		std::filesystem::create_directories(Root / "Values", ec);
		SCookedRegistryDesc desc;
		desc.Target = GetCurrentTarget();
		desc.Types.push_back(*DescribeCookedAssetType(EAssetTypeIndex::Texture));
		const std::optional<SCookedTypeDesc> reflected = DescribeCookedReflectedType(GetReflectedTypeOf(EAssetTypeIndex::Texture));
		if (reflected.has_value())
		{
			desc.Types.push_back(*reflected);
		}
		for (uint32 i = 0u; i < Count; ++i)
		{
			Textures.push_back(test::MakeSyntheticTexture(Size, Size, 0u, ETextureColorSpace::Srgb, i + 1u));
			const test::SSyntheticTexture& texture = Textures.back();
			const SAssetId id { MakeGuid(i), 0u };
			Ids.push_back(MakeAssetId64(id));

			// The chunks' stored bytes in a value file of their own, as the DDC holds them, copied by the chunk writer.
			const std::filesystem::path values = Root / "Values" / FString::Format("{}.bin", i).ToPath();
			std::vector<uint8> bytes;
			std::vector<SChunkCopy> copies;
			for (size_t c = 0u; c < texture.Chunks.size(); ++c)
			{
				const std::vector<uint8>& chunk = texture.Chunks[c];
				SChunkCopy& copy = copies.emplace_back();
				copy.File = values;
				copy.Offset = bytes.size();
				copy.StoredSize = static_cast<uint32>(chunk.size());
				copy.RawSize = copy.StoredSize;
				copy.Codec = EChunkCodec::None;
				copy.RawHash = hash::HashContent(chunk);
				copy.Kind = c == 0u ? EIoChunkKind::Header : EIoChunkKind::Bulk;
				bytes.insert(bytes.end(), chunk.begin(), chunk.end());
			}
			EXPECT_TRUE(platform::WriteFileBytes(values, bytes));
			const SChunkFileResult written = WriteLooseChunkFile(Root / "Content" / GetLooseChunkPath(Ids.back()).ToPath(), copies);
			EXPECT_TRUE(written.bWritten) << written.Error.CStr();

			SCookedRecordDesc& record = desc.Records.emplace_back();
			record.Id = id;
			record.AssetType = TextureTypeName;
			record.Type = reflected.has_value() ? reflected->Name : FString();
			record.DebugName = FString::Format("/Project/Textures/T{}.png", i);
			record.Paths = { record.DebugName };
			record.Chunks = written.Chunks;
		}
		std::vector<uint8> bytes;
		FString error;
		EXPECT_TRUE(WriteCookedRegistry(desc, bytes, nullptr, &error)) << error.CStr();
		SCookedMountOptions options;
		options.Target = GetCurrentTarget();
		SDiagnostic mountError;
		bMounted = Registry.MountBytes(std::move(bytes), options, "textures.bin", &mountError);
		EXPECT_TRUE(bMounted) << mountError.Message.CStr();
	}

	~CCookedTextures ()
	{
		std::error_code ec;
		std::filesystem::remove_all(Root, ec);
	}

	CCookedTextures (const CCookedTextures&) = delete;
	CCookedTextures& operator= (const CCookedTextures&) = delete;

	[[nodiscard]] std::filesystem::path GetContent () const { return Root / "Content"; }

	std::filesystem::path Root;
	std::vector<test::SSyntheticTexture> Textures;
	std::vector<SAssetId64> Ids;
	CCookedRegistry Registry;
	bool bMounted = false;

private:
	static SGuid MakeGuid (uint32 Index)
	{
		SGuid guid;
		guid.Bytes[0] = 0x7Eu;
		guid.Bytes[1] = 0x58u;
		std::memcpy(guid.Bytes + 4u, &Index, sizeof(Index));
		guid.Bytes[15] = 0x01u;
		return guid;
	}

	static inline std::atomic<uint32> NextRoot { 0u };
};

/**
 * One run of the package's texture path over a cook: a slot table, the blocking backend wrapped by the fake (whose GPU
 * writes land in the fake device), the loose source, the dispatcher, a manager over the registry whose frt.Texture is the
 * timed loader, and the pool registered, attached and installed - the renderer's set-up (decision 5), torn down as its
 * detach does (decision 16).
 */
class CTextureRun
{
public:
	explicit CTextureRun (CCookedTextures& Cook)
		: Pool(jobs::SWorkerPoolDesc { .ThreadCount = 4u, .Name = "FRT TextureBench" })
		, Source(Cook.Registry, Cook.GetContent())
		, Dispatcher(Fake, Source, Pool, &Heap)
	{
		Blocking = platform::CreateBlockingIoBackend();
		Fake.SetInner(Blocking.get());
		Table.StartUp();
		// The process registry's order up to frt.Texture (the mounted registry's indices), the timed loader in its place.
		const CAssetTypeRegistry& core = CAssetTypeRegistry::Get();
		for (uint32 index = 0u; index < static_cast<uint32>(EAssetTypeIndex::Texture); ++index)
		{
			SAssetTypeInfo info;
			info.Name = core.Get(static_cast<EAssetTypeIndex>(index)).Name;
			(void)Types.Register(info);
		}
		(void)Types.Register(Timed.GetInfo());
		SStreamableDesc desc;
		desc.Catalog = &Cook.Registry;
		desc.Dispatcher = &Dispatcher;
		desc.AssetTypes = &Types;
		desc.WorkerPool = &Pool;
		desc.Heap = &Heap;
		Manager = std::make_unique<CStreamableManager>(desc);
		TexturePool.Initialize(Device);
		Engine().RegisterPool(TexturePool);
		Engine().AttachGpuDevice(&DeviceToken);
		TexturePool.Attach(Engine().GetIoDispatcher(), SGpuResidencyDesc {});
		Installed.emplace(TexturePool);
		Render.ExternalWaits = &Waits;
	}

	~CTextureRun ()
	{
		Handles.clear();
		(void)TexturePool.DrainForDetach(WaitSeconds);
		(void)Manager->PumpUntil([&] { return Manager->IsIdle(); }, WaitSeconds, EPumpScope::Frame);
		Engine().UnregisterPool(TexturePool);
		Installed.reset();
		TexturePool.ReleaseAll();
		Engine().AttachGpuDevice(nullptr);
		Engine().UnloadAll();
		Dispatcher.DrainForBarrier();
		(void)Dispatcher.DrainCompletions([] (SIoGroupResult&) {});
		Pool.CancelAllAndDrain();
		Manager.reset();
		(void)Dispatcher.DrainCompletions([] (SIoGroupResult&) {});
		(void)Table.ShutDown();
		EXPECT_EQ(Fake.ViolationCount(), 0u);
	}

	CTextureRun (const CTextureRun&) = delete;
	CTextureRun& operator= (const CTextureRun&) = delete;

	[[nodiscard]] CStreamableManager::CEngineAccess Engine () { return test::CStreamableTestAccess::Engine(*Manager); }

	// One frame: the full Pump, then the GPU tick (timed into TickSeconds).
	void Frame ()
	{
		++FrameNumber;
		Engine().Pump(SPumpParams { FrameNumber, 1000.0 });
		const double start = NowSeconds();
		Engine().TickGpu(Render);
		TickSeconds += NowSeconds() - start;
		Waits.clear();
	}

	// Claims every id and runs frames until each is published; false after WaitSeconds.
	bool LoadAll (std::span<const SAssetId64> Ids)
	{
		for (const SAssetId64 id : Ids)
		{
			Handles.push_back(Manager->Request(std::span<const SAssetId64>(&id, 1u), ELoadPriority::Normal));
		}
		const double deadline = NowSeconds() + WaitSeconds;
		while (!(TexturePool.IsIdle() && Manager->IsIdle() && TexturePool.GetStats().Published == Ids.size()))
		{
			if (NowSeconds() > deadline)
			{
				return false;
			}
			Frame();
		}
		return true;
	}

	// Declared first, destroyed last: the blocks go back into it; the fake before any destination (liveness).
	CAssetHeap Heap;
	test::CFakeIoBackend Fake;
	std::unique_ptr<platform::IIoBackend> Blocking;
	CSlotTable Table { 64u * 1024u };
	jobs::CWorkerPool Pool;
	CLooseChunkSource Source;
	CIoDispatcher Dispatcher;
	CTimedTextureType Timed;
	CAssetTypeRegistry Types;
	std::unique_ptr<CStreamableManager> Manager;
	CTimedDevice Device;
	graphics::CGpuTexturePool TexturePool;
	std::optional<CScopedTexturePool> Installed;
	graphics::CRenderContext Render;
	std::vector<platform::SNativeFence> Waits;
	std::vector<CStreamableHandle> Handles;
	uint64 FrameNumber = 0u;
	double TickSeconds = 0.0;
	int DeviceToken = 0;
};
}


TEST(TextureStreamingBenchmarkTest, SixtyFourCookedTexturesLoadThroughThePool)
{
	FRT_TEST_MEMORY_POOL();
	constexpr uint32 Count = 64u;
	constexpr uint32 Passes = 5u;
	CCookedTextures cook(Count, 256u);
	ASSERT_TRUE(cook.bMounted);
	std::vector<double> loadMs;
	std::vector<double> finalizeUs;
	std::vector<double> issueUs;
	std::vector<double> deviceUs;
	for (uint32 pass = 0u; pass <= Passes; ++pass)
	{
		CTextureRun run(cook);
		const double start = NowSeconds();
		ASSERT_TRUE(run.LoadAll(cook.Ids)) << "pass " << pass;
		const double seconds = NowSeconds() - start;
		ASSERT_EQ(run.Timed.Finalizes, Count);
		const STexturePoolStats stats = run.TexturePool.GetStats();
		EXPECT_EQ(stats.Failed, 0u);
		EXPECT_EQ(stats.IssueOrderBreaks, 0u);
		// One texture's bytes on the fake GPU, every mip its own.
		const uint32 last = Count - 1u;
		const test::CFakeTextureDevice::STexture* const gpu = run.Device.Device.FindBySrv(run.TexturePool.GetSrv(run.Handles[last].GetSlot()));
		ASSERT_NE(gpu, nullptr);
		for (uint32 mip = 0u; mip < cook.Textures[last].Plan.MipCount; ++mip)
		{
			EXPECT_TRUE(gpu->Gpu->ReadTight(mip) == cook.Textures[last].TightMips[mip]) << "mip " << mip;
		}
		if (pass == 0u)
		{
			continue;   // the warm-up: the files into the OS cache
		}
		loadMs.push_back(seconds * 1e3);
		finalizeUs.push_back(run.Timed.FinalizeSeconds * 1e6 / Count);
		issueUs.push_back((run.TickSeconds - run.Device.Seconds) * 1e6 / Count);
		deviceUs.push_back(run.Device.Seconds * 1e6 / Count);
	}
	CheckBudget(Prefix, "FinalizeUsPerTexture", Median(finalizeUs), SBudget { 200.0 }, "us",
		"(median of 5 passes: frt.Texture's Finalize, the pool's Admit included; target: the mesh rule's 0.2 ms)");
	CheckBudget(Prefix, "IssueUsPerTexture", Median(issueUs), SBudget {}, "us",
		"(median of 5 passes: the GPU ticks per texture, less the fake device's calls)");
	CheckBudget(Prefix, "DeviceUsPerTexture", Median(deviceUs), SBudget {}, "us",
		"(median of 5 passes: the fake device's calls inside those ticks, not the pool's cost)", false);
	CheckBudget(Prefix, "LoadMs", Median(loadMs), SBudget {}, "ms", "(median of 5 passes: 64 claims to 64 published, 256x256 each)");
}

TEST(TextureStreamingBenchmarkTest, IdlePumpWithTwoHundredResidentTextures)
{
	FRT_TEST_MEMORY_POOL();
	constexpr uint32 Count = 200u;
	constexpr uint32 IdleCalls = 1000u;
	CCookedTextures cook(Count, 16u);
	ASSERT_TRUE(cook.bMounted);
	CTextureRun run(cook);
	ASSERT_TRUE(run.LoadAll(cook.Ids));
	for (uint32 frame = 0u; frame < 3u; ++frame)
	{
		run.Frame();
	}
	ASSERT_EQ(run.TexturePool.GetStats().ResidentCount, Count);
	const uint64 epoch = run.TexturePool.GetResidencyEpoch();
	std::vector<double> idle;
	idle.reserve(IdleCalls);
	for (uint32 call = 0u; call < IdleCalls; ++call)
	{
		const double start = NowSeconds();
		run.Frame();
		idle.push_back((NowSeconds() - start) * 1e6);
	}
	EXPECT_EQ(run.TexturePool.GetResidencyEpoch(), epoch) << "an idle frame publishes and releases nothing";
	EXPECT_TRUE(run.TexturePool.IsIdle());
	CheckBudget(Prefix, "IdlePumpUs", Median(idle), SBudget {}, "us",
		"(median of 1000 frames: the full Pump and the GPU tick, 200 textures published, nothing to do)");
}

#endif
