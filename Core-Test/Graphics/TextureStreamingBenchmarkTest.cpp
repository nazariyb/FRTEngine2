// The texture runtime's benchmarks (M8 decision 41; piece R8a; AssetManager-Design §5.11 has no texture row): what loading
// textures through the GpuTextures pool costs, over the package path every build has - a loose cook the test writes with
// the cooker's own writers (the Header through WriteCookedTextureHeader, each chunk file through WriteLooseChunkFile, the
// registry through WriteCookedRegistry), read through CLooseChunkSource by the blocking backend, which the fake I/O backend
// wraps so that the pool's GPU writes land in CFakeTextureDevice's textures. So the first two cases run in Release too,
// and join the nightly's registry filter as new figures at M8 (N8), judged by RelativePerf from M9a; the third loads from
// a warm DDC through the dev hosts' path.
//
// - SixtyFourCookedTexturesLoadThroughThePool: 64 synthetic 256x256 textures (three chunks each), one untimed warm-up pass
//   (the files in the OS cache), then the median of 5 passes, each a new manager and a new fake-device pool; a pass is one
//   claim (Request) per texture and frames - the full Pump, then the GPU tick - until every texture is published, the main
//   thread sleeping on the worker pool's completion event (as PumpUntil waits) after a frame that moved nothing.
//   Figures: FinalizeUsPerTexture (the time inside frt.Texture's Finalize, which hands the texture to the pool; the mesh
//   rule "Finalize <= 0.2 ms whatever the size" reported as its target), IssueUsPerTexture (the GPU ticks' main-thread
//   CPU time per texture - issue, the dispatcher's and the backend's Issue, publication - less the fake device's own
//   calls, which allocate and zero each texture's memory: what the pool costs, not the fake), DeviceUsPerTexture (those
//   calls' CPU time, reported) and LoadMs (the pass, reported). Each pass checks that every texture published and that a
//   mip's bytes on the fake GPU are its own.
// - IdlePumpWithTwoHundredResidentTextures: 200 small textures published, then the median of 1000 idle frames - the full
//   Pump, which ticks the pool's CPU side, and the GPU tick (IdlePumpUs): what every frame now pays for the pool, which
//   StreamableBenchmarkTest.IdlePump* never sees (it builds no renderer).
// - SixtyFourTexturesLoadThroughThePoolFromAWarmDdc (dev only: a warm DDC is the dev hosts' path; Release skips it, Debug
//   runs a fifth of the set and judges nothing, FixtureSize; never in the nightly): 64 synthetic 256x256 images (32-bit
//   TGAs of seeded noise, which the Texture importer claims), each with its meta, under a non-ASCII scratch project with a
//   DDC of its own, built once through the real Texture builder (K8b) - the first pass, cold, which builds every texture
//   on the build service's workers - then one untimed warm-up pass and the median of 5 passes. Each pass is a new stage of
//   the dev hosts' path: the registry scanned, the build service over the project's BuildState and the DDC, the DDC chunk
//   source, the dispatcher over the blocking backend the fake wraps, a manager whose frt.Texture is the timed loader, and
//   a new fake-device pool; then the pass is the cooked case's claims and frames.
//   Figures: LoadMs, MainThreadUsPerTexture (the main thread's CPU time inside LoadMs, per texture: the requests with the
//   Ensure fast path, the Pumps and the GPU ticks, less the CPU time of the test doubles' calls on it - the I/O backend's
//   Issue, inside which the blocking backend reads and the fake queues each GPU batch, whose writes land on the fake's own
//   completion thread, and the fake device's calls - which DoublesUsPerTexture reports), FinalizeUsPerTexture and
//   IssueUsPerTexture as above. Every warm pass checks the warm start (decision 31): each texture a main-thread state hit
//   (StateHits = the count, WorkerStateHits, Steps and Builds 0) with no image decoded; every pass checks that every
//   texture published and that the last one's mips on the fake GPU are the kernel's mips of its image.
//   It writes 64 images, 64 metas and the DDC's values and records (326 files in all), over the ~200-file rule because
//   decision 41 fixes the set at 64; about 0.6 s in Development.
//
// Clocks: LoadMs, FinalizeUsPerTexture and IdlePumpUs are wall time. The other main-thread figures, and what is subtracted
// from them, are the main thread's CPU time (QueryThreadCycleTime, test::dataset::GetThreadCpuSeconds), so that neither a
// wait inside a call - on the fake I/O backend's lock while its completion thread lands a GPU batch, inside the blocking
// reads - nor a preemption while other builds run is subtracted from, or counted in, CPU time the main thread used: a
// difference never mixes clocks, and none can go below 0. Each timed call reads that clock twice (a system call, a few
// hundred ns), which the figures carry. Without a thread clock MainThreadUsPerTexture is not measured and the rest fall
// back to wall time.
//
// Guards: none yet. Decision 42's guards are set by the orchestrator from its runs on the merged tip (three whole
// Development and Release Core-Test runs, ten runs alone; the warm-DDC case from Development runs only), in a named
// commit; until then each figure is reported, and FinalizeUsPerTexture shows the target.
#include <gtest/gtest.h>

#if !defined(FRT_HEADLESS)

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <system_error>
#include <vector>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/BenchmarkBudget.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Assets/Runtime/DataAssetFixture.h"
#include "Assets/Runtime/FakeCatalog.h"
#include "Assets/Runtime/FakeIoBackend.h"
#include "Graphics/FakeTextureDevice.h"

#include "Assets/AssetRegistry.h"
#include "Assets/AssetTypes.h"
#include "Assets/Catalog/RegistryCatalog.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Pipeline/Builders/TextureKernel.h"
#include "BuildConfig.h"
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
using bench::FixtureSize;
using bench::SBudget;


namespace
{
constexpr const char* Prefix = "[textures]";
constexpr double WaitSeconds = 20.0;

[[nodiscard]] double NowSeconds ()
{
	return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// The calling thread's CPU time in seconds where the platform has a thread clock (Windows), else the wall clock (see the
// header's "Clocks").
[[nodiscard]] double ThreadSeconds ()
{
	const double cpu = test::dataset::GetThreadCpuSeconds();
	return cpu >= 0.0 ? cpu : NowSeconds();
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

	virtual const SAssetTypeInfo& GetInfo () const override { return Info; }

	virtual EDecodeResult Decode (const SDecodeInput& In, SDecodeOutput& Out) const override
	{
		return Inner.Decode(In, Out);
	}

	virtual EFinalizeResult Finalize (SFinalizeContext& Ctx, SDecodeOutput&& In, void*& InOutPayload) const override
	{
		const double start = NowSeconds();
		const EFinalizeResult result = Inner.Finalize(Ctx, std::move(In), InOutPayload);
		FinalizeSeconds += NowSeconds() - start;
		++Finalizes;
		return result;
	}

	virtual void Unload (void* Payload, SUnloadContext& Ctx) const override { Inner.Unload(Payload, Ctx); }

	virtual const void* GetPlaceholder (EPlaceholder Kind, reflect::TypeId Type, reflect::TypeId RowType) const override
	{
		return Inner.GetPlaceholder(Kind, Type, RowType);
	}

	virtual IResidencyPool* GetPool () const override { return Inner.GetPool(); }
	virtual uint64 GetReloadCost (const void* Payload) const override { return Inner.GetReloadCost(Payload); }

	mutable double FinalizeSeconds = 0.0;
	mutable uint32 Finalizes = 0u;

private:
	const IAssetType& Inner;
	SAssetTypeInfo Info;
};


// The fake device, timed: the CPU time its calls take inside the GPU ticks (Create allocates and zeroes the texture's
// memory). Main thread.
class CTimedDevice final : public graphics::ITextureDeviceOps
{
public:
	virtual graphics::STextureGpu Create (const graphics::STextureCreateDesc& Desc) override
	{
		const double start = ThreadSeconds();
		const graphics::STextureGpu gpu = Device.Create(Desc);
		Seconds += ThreadSeconds() - start;
		return gpu;
	}

	virtual void Publish (
		graphics::STextureGpu Texture,
		const platform::SNativeFence& Fence,
		graphics::CRenderContext& Render) override
	{
		const double start = ThreadSeconds();
		Device.Publish(Texture, Fence, Render);
		Seconds += ThreadSeconds() - start;
	}

	virtual void Release (graphics::STextureGpu Texture) override
	{
		const double start = ThreadSeconds();
		Device.Release(Texture);
		Seconds += ThreadSeconds() - start;
	}

	test::CFakeTextureDevice Device;
	double Seconds = 0.0;   // CPU time
};


// The I/O backend the dispatcher sees, timed: it forwards every call to the fake (which wraps the blocking backend) and
// sums the main thread's CPU time inside Issue (the dispatcher issues on its owner thread only) - the blocking backend's
// reads, done before Issue returns, and the fake's own bookkeeping, a GPU batch's queueing included: the test doubles'
// I/O, which a host's DirectStorage backend does on its own threads. A GPU batch's writes land on the fake's completion
// thread, under the lock this thread's Issue then waits for, and that wait is no CPU time of this thread.
class CTimedIoBackend final : public platform::IIoBackend
{
public:
	explicit CTimedIoBackend (platform::IIoBackend& InInner)
		: Inner(InInner)
	{}

	virtual FStringView GetName () const noexcept override { return Inner.GetName(); }
	virtual uint32 GetMaxReadBytes () const override { return Inner.GetMaxReadBytes(); }

	virtual platform::HIoFile OpenFile (FStringView Path, FString* OutError = nullptr) override
	{
		return Inner.OpenFile(Path, OutError);
	}

	virtual void CloseFile (platform::HIoFile File) override { Inner.CloseFile(File); }
	virtual void AttachGpuDevice (void* NativeDevice) override { Inner.AttachGpuDevice(NativeDevice); }

	virtual platform::HIoBatch Issue (
		std::span<const platform::SIoRead> Reads,
		std::span<const uint32> GroupEnds,
		platform::EIoPriority Priority,
		platform::IIoCompletionSink& Sink) override
	{
		const double start = ThreadSeconds();
		const platform::HIoBatch batch = Inner.Issue(Reads, GroupEnds, Priority, Sink);
		IssueSeconds += ThreadSeconds() - start;
		return batch;
	}

	virtual void Cancel (uint64 TagMask, uint64 TagValue) override { Inner.Cancel(TagMask, TagValue); }

	virtual bool GetGpuFence (platform::HIoBatch Batch, platform::SNativeFence& Out) const override
	{
		return Inner.GetGpuFence(Batch, Out);
	}

	virtual platform::SIoBackendStats GetStats () const override { return Inner.GetStats(); }

	platform::IIoBackend& Inner;
	double IssueSeconds = 0.0;   // the main thread's CPU time
};


/**
 * A loose cook of Count synthetic textures under a non-ASCII temp directory: Content/Chunks/<aa>/<id>.chunk written by the
 * chunk writer from each texture's chunks, and the cooked registry describing them, mounted for this target.
 */
class CCookedTextures
{
public:
	CCookedTextures (uint32 Count, uint32 Size)
		: Root(
			std::filesystem::temp_directory_path()
			/ FString::Format("FRT Текстури {} {}", platform::GetCurrentProcessId(), NextRoot.fetch_add(1u)).ToPath())
	{
		std::error_code ec;
		std::filesystem::create_directories(Root / "Values", ec);
		SCookedRegistryDesc desc;
		desc.Target = GetCurrentTarget();
		desc.Types.push_back(*DescribeCookedAssetType(EAssetTypeIndex::Texture));
		const std::optional<SCookedTypeDesc> reflected =
			DescribeCookedReflectedType(GetReflectedTypeOf(EAssetTypeIndex::Texture));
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
			const SChunkFileResult written =
				WriteLooseChunkFile(Root / "Content" / GetLooseChunkPath(Ids.back()).ToPath(), copies);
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


#if FRT_WITH_DEV_TOOLS
/**
 * The warm-DDC case's project: Count images of Size x Size (32-bit TGAs of seeded noise) with their metas under a non-ASCII
 * scratch project, rule files at both roots, and a DDC of its own (never the machine's), opened for the project's life.
 * The last image's kernel mips (decoded here once, before any pass counts the images decoded) are what its texture on the
 * fake GPU must hold.
 */
class CWarmTextureProject
{
public:
	CWarmTextureProject (uint32 InCount, uint32 Size)
		: Tree(FString::Format("Текстури 纹理 DDC {}", NextTree.fetch_add(1u)).View())
		, Count(InCount)
	{
		Tree.WriteEngineRules("FormatVersion: 1\n");
		Tree.WriteProjectRules("FormatVersion: 1\n");
		std::error_code ec;
		std::filesystem::create_directories(Tree.Tree.ProjectContent() / FStringView("Текстури").ToPath(), ec);
		std::vector<uint8> last;
		for (uint32 i = 0u; i < Count; ++i)
		{
			SGuid guid;
			guid.Bytes[0] = 0x7Eu;
			guid.Bytes[1] = 0x5Du;
			std::memcpy(guid.Bytes + 4u, &i, sizeof(i));
			guid.Bytes[15] = 0x02u;
			Ids.push_back(MakeAssetId64(SAssetId { guid, 0u }));
			const std::filesystem::path image =
				Tree.Tree.ProjectContent() / FString::Format("Текстури/Т{:02}.tga", i).ToPath();
			const std::vector<uint8> tga = MakeNoiseTga(Size, i + 1u);
			const FString meta = FString::Format("FormatVersion: 1\nGuid: {}\n", guid.ToString());
			bWritten = platform::WriteFileBytes(image, tga)
				&& platform::WriteFileBytes(std::filesystem::path(image) += ".meta", meta.View().AsBytes()) && bWritten;
			if (i + 1u == Count)
			{
				last = tga;
			}
		}
		STextureImage image;
		FString error;
		EXPECT_TRUE(DecodeTextureImage(last, image, error)) << error.CStr();
		EXPECT_TRUE(BuildTextureMips(image, ETextureColorSpace::Srgb, STextureMipOptions {}, LastMips));
		EXPECT_TRUE(Ddc.Open(Tree.Tree.Root / FStringView("Кеш DDC 缓存").ToPath(), &error)) << error.CStr();
	}

	~CWarmTextureProject () { Ddc.Close(); }

	CWarmTextureProject (const CWarmTextureProject&) = delete;
	CWarmTextureProject& operator= (const CWarmTextureProject&) = delete;

	[[nodiscard]] assets::CMountTable Resolve () const { return Tree.Resolve(); }
	[[nodiscard]] std::filesystem::path GetProjectDir () const { return Tree.Tree.ProjectDir(); }

	test::rules::CRulesTree Tree;   // removed with the project
	uint32 Count = 0u;
	std::vector<SAssetId64> Ids;   // image I's id at index I
	STextureMips LastMips;
	CDerivedDataCache Ddc;
	bool bWritten = true;

private:
	// An uncompressed 32-bit TGA of Size x Size RGBA8 noise (an LCG: the same bytes on every machine; rows top to bottom).
	static std::vector<uint8> MakeNoiseTga (uint32 Size, uint32 Seed)
	{
		std::vector<uint8> tga = {
			0u, 0u, 2u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, static_cast<uint8>(Size), static_cast<uint8>(Size >> 8u),
			static_cast<uint8>(Size), static_cast<uint8>(Size >> 8u), 32u, 0x28u
		};
		tga.reserve(tga.size() + static_cast<size_t>(Size) * Size * 4u);
		uint32 state = Seed * 2654435761u + 1u;
		for (size_t i = 0u; i < static_cast<size_t>(Size) * Size * 4u; ++i)
		{
			state = state * 1664525u + 1013904223u;
			tga.push_back(static_cast<uint8>(state >> 24u));
		}
		return tga;
	}

	static inline std::atomic<uint32> NextTree { 0u };
};
#endif


/**
 * One run of a host's texture path: a slot table, the blocking backend wrapped by the fake (whose GPU writes land in the
 * fake device), a chunk source, the dispatcher, a manager whose frt.Texture is the timed loader, and the pool registered,
 * attached and installed - the renderer's set-up (decision 5), torn down as its detach does (decision 16). Over a cook:
 * the package's path (the loose source, the cooked registry). Over a warm project (dev): a new stage of the dev hosts'
 * path - the registry scanned, the DDC chunk source, the build service over the project's BuildState and DDC, and the
 * manager over both.
 */
class CTextureRun
{
public:
	explicit CTextureRun (CCookedTextures& Cook)
		: Pool(jobs::SWorkerPoolDesc { .ThreadCount = 4u, .Name = "FRT TextureBench" })
		, Source(std::make_unique<CLooseChunkSource>(Cook.Registry, Cook.GetContent()))
		, Dispatcher(Io, *Source, Pool, &Heap)
	{
		Start(Cook.Registry, nullptr);
	}

#if FRT_WITH_DEV_TOOLS
	explicit CTextureRun (CWarmTextureProject& Project)
		: Pool(jobs::SWorkerPoolDesc { .ThreadCount = 4u, .Name = "FRT TextureBench" })
		, Source(std::make_unique<CDdcChunkSource>(Project.Ddc.GetRoot()))
		, Dispatcher(Io, *Source, Pool, &Heap)
	{
		SAssetRegistryDesc registryDesc;
		registryDesc.Mounts = std::make_shared<const CMountTable>(Project.Resolve());
		registryDesc.Pool = &Pool;
		Registry = std::make_unique<CAssetRegistry>(std::move(registryDesc));
		Registry->Start();
		const bool bScanned = Registry->WaitForInitialScan(WaitSeconds) && test::WaitUntil([this]
		{
			Pool.PumpCompletions();
			Registry->Pump();
			return Registry->IsIdle();
		}, std::chrono::seconds(20));
		EXPECT_TRUE(bScanned) << "the registry's scan of the project did not end";
		Catalog = std::make_unique<CRegistryCatalog>(*Registry);
		SBuildServiceDesc serviceDesc;
		serviceDesc.Ddc = &Project.Ddc;
		serviceDesc.Registry = Registry.get();
		serviceDesc.Pool = &Pool;
		serviceDesc.ChunkSource = static_cast<CDdcChunkSource*>(Source.get());
		serviceDesc.Dispatcher = &Dispatcher;
		serviceDesc.Heap = &Heap;
		serviceDesc.StateRoot = Project.GetProjectDir();
		serviceDesc.bWriter = true;   // one stage at a time: the cold pass appends the BuildState every later one reads
		FString error;
		Service = CreateBuildService(serviceDesc, &error);
		EXPECT_NE(Service, nullptr) << error.CStr();
		Start(*Catalog, Service.get());
	}
#endif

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
		// The dev stage's parts in the stage's order (M6 decision 50): the service, the catalog, then the registry.
		Service.reset();
		Catalog.reset();
		(void)Dispatcher.DrainCompletions([] (SIoGroupResult&) {});
		if (Registry != nullptr)
		{
			Registry->ShutDown();
		}
		(void)Table.ShutDown();
		EXPECT_EQ(Fake.ViolationCount(), 0u);
	}

	CTextureRun (const CTextureRun&) = delete;
	CTextureRun& operator= (const CTextureRun&) = delete;

	[[nodiscard]] CStreamableManager::CEngineAccess Engine () { return test::CStreamableTestAccess::Engine(*Manager); }

	// One frame: the full Pump, then the GPU tick (its CPU time into TickSeconds).
	void Frame ()
	{
		++FrameNumber;
		Engine().Pump(SPumpParams { FrameNumber, 1000.0 });
		const double start = ThreadSeconds();
		Engine().TickGpu(Render);
		TickSeconds += ThreadSeconds() - start;
		Waits.clear();
	}

	// Claims every id and runs frames until each is published; false after WaitSeconds. After a frame that moved nothing
	// (no Finalize, nothing issued, published or claimed), the main thread sleeps on the worker pool's completion event -
	// which a finished decode, a CPU read's group and a GPU batch's report each wake (decision 53) - for at most 2 ms, as
	// CStreamableManager::PumpUntil waits, instead of spinning frames: so the main thread's CPU time is the frames' work.
	bool LoadAll (std::span<const SAssetId64> Ids)
	{
		for (const SAssetId64 id : Ids)
		{
			Handles.push_back(Manager->Request(std::span<const SAssetId64>(&id, 1u), ELoadPriority::Normal));
		}
		const double deadline = NowSeconds() + WaitSeconds;
		const auto progress = [&] ()
		{
			const STexturePoolStats stats = TexturePool.GetStats();
			return std::array<uint64, 4> {
				Timed.Finalizes, stats.Claimed + stats.Published, stats.StagingBytes, stats.PendingCount
			};
		};
		while (!(TexturePool.IsIdle() && Manager->IsIdle() && TexturePool.GetStats().Published == Ids.size()))
		{
			if (NowSeconds() > deadline)
			{
				return false;
			}
			const std::array<uint64, 4> before = progress();
			Frame();
			if (progress() == before)
			{
				(void)Pool.WaitForCompletions(0.002);
			}
		}
		return true;
	}

	// Declared first, destroyed last: the blocks go back into it; the fake before any destination (liveness).
	CAssetHeap Heap;
	test::CFakeIoBackend Fake;
	CTimedIoBackend Io { Fake };   // what the dispatcher issues through
	std::unique_ptr<platform::IIoBackend> Blocking;
	CSlotTable Table { 64u * 1024u };
	jobs::CWorkerPool Pool;
	std::unique_ptr<CAssetRegistry> Registry;   // the dev stage's (null over a cook)
	std::unique_ptr<IChunkSource> Source;
	CIoDispatcher Dispatcher;
	std::unique_ptr<CRegistryCatalog> Catalog;   // the dev stage's
	std::unique_ptr<CBuildService> Service;      // the dev stage's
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
	double TickSeconds = 0.0;   // the GPU ticks' CPU time
	int DeviceToken = 0;

private:
	// The manager over the catalog Assets (and Builds, the dev stage's build service), then the pool, as the renderer attaches it.
	void Start (ICatalog& Assets, IBuildProvider* Builds)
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
		desc.Catalog = &Assets;
		desc.Dispatcher = &Dispatcher;
		desc.BuildProvider = Builds;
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
		const test::CFakeTextureDevice::STexture* const gpu =
			run.Device.Device.FindBySrv(run.TexturePool.GetSrv(run.Handles[last].GetSlot()));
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
	// Guards (decision 42, from M8's merge on d4570ab: 10 runs alone and 3 whole-suite runs per build; the formula's value,
	// then db6dff8's): Finalize 5.1 (6.3) us -> 8 us in Development, 4.1 (4.0) us -> 6 us in Release; Issue 4.2 (5.0) us
	// in Development and 4.1 (3.7) us in Release -> 6 us.
	CheckBudget(
		Prefix, "FinalizeUsPerTexture", Median(finalizeUs), SBudget { 200.0, -1.0, 6.0, 8.0 }, "us",
		"(median of 5 passes: frt.Texture's Finalize, the pool's Admit included; target: the mesh rule's 0.2 ms)");
	CheckBudget(
		Prefix, "IssueUsPerTexture", Median(issueUs), SBudget { -1.0, -1.0, 6.0, 6.0 }, "us",
		"(median of 5 passes: the GPU ticks' CPU time per texture, less the fake device's calls)");
	CheckBudget(
		Prefix, "DeviceUsPerTexture", Median(deviceUs), SBudget {}, "us",
		"(median of 5 passes: the fake device's calls' CPU time inside those ticks, not the pool's cost)", false);
	CheckBudget(
		Prefix, "LoadMs", Median(loadMs), SBudget {}, "ms",
		"(median of 5 passes: 64 claims to 64 published, 256x256 each)");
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
	// Guard (decision 42, M8's merge): the formula gives 4.8 (2.8) us in Development, 2.8 (3.0) us in Release, at the
	// timer's 0.1 us steps -> 5 us in both builds.
	CheckBudget(
		Prefix, "IdlePumpUs", Median(idle), SBudget { -1.0, -1.0, 5.0, 5.0 }, "us",
		"(median of 1000 frames: the full Pump and the GPU tick, 200 textures published, nothing to do)");
}

TEST(TextureStreamingBenchmarkTest, SixtyFourTexturesLoadThroughThePoolFromAWarmDdc)
{
#if !FRT_WITH_DEV_TOOLS
	GTEST_SKIP()
		<< "a warm DDC is the dev hosts' path: the registry, the build service and the Texture builder are dev tools";
#else
	FRT_TEST_MEMORY_POOL();
	const uint32 count = FixtureSize(64u);
	constexpr uint32 Passes = 5u;
	CWarmTextureProject project(count, 256u);
	ASSERT_TRUE(project.bWritten);
	ASSERT_TRUE(project.Ddc.IsOpen());
	// Whether the main thread's CPU time can be read here: MainThreadUsPerTexture is measured only then.
	const bool bThreadClock = test::dataset::GetThreadCpuSeconds() >= 0.0;
	std::vector<double> loadMs;
	std::vector<double> mainThreadUs;
	std::vector<double> doublesUs;
	std::vector<double> finalizeUs;
	std::vector<double> issueUs;
	double coldMs = 0.0;
	double warmUpMs = 0.0;
	// Pass 0 builds every texture (cold); pass 1 is the warm-up (the DDC's files into the OS cache); passes 2-6 are timed.
	for (uint32 pass = 0u; pass < Passes + 2u; ++pass)
	{
		SCOPED_TRACE(FString::Format("pass {}", pass).CStr());
		CTextureRun run(project);
		ASSERT_NE(run.Service, nullptr);
		const uint64 decodedBefore = GetImagesDecodedCount();
		const double cpuStart = ThreadSeconds();
		const double start = NowSeconds();
		ASSERT_TRUE(run.LoadAll(project.Ids));
		const double seconds = NowSeconds() - start;
		const double cpuSeconds = ThreadSeconds() - cpuStart;
		ASSERT_EQ(run.Timed.Finalizes, count);
		const STexturePoolStats stats = run.TexturePool.GetStats();
		EXPECT_EQ(stats.Failed, 0u);
		EXPECT_EQ(stats.IssueOrderBreaks, 0u);
		const SBuildServiceCounters counters = run.Service->GetCounters();
		if (pass == 0u)
		{
			EXPECT_EQ(counters.Builds, count) << "the cold pass builds every texture through the Texture builder";
			EXPECT_EQ(GetImagesDecodedCount() - decodedBefore, count);
		}
		else
		{
			EXPECT_EQ(counters.StateHits, count) << "a warm texture step is a main-thread state hit (decision 25)";
			EXPECT_EQ(counters.WorkerStateHits, 0u);
			EXPECT_EQ(counters.Steps, 0u);
			EXPECT_EQ(counters.Builds, 0u);
			EXPECT_EQ(GetImagesDecodedCount(), decodedBefore) << "a warm start decodes no image (decision 31)";
		}
		// The last texture's bytes on the fake GPU: every mip the kernel's mip of its image.
		const test::CFakeTextureDevice::STexture* const gpu =
			run.Device.Device.FindBySrv(run.TexturePool.GetSrv(run.Handles.back().GetSlot()));
		ASSERT_NE(gpu, nullptr);
		ASSERT_EQ(project.LastMips.Mips.size(), 9u);
		for (uint32 mip = 0u; mip < project.LastMips.Mips.size(); ++mip)
		{
			EXPECT_TRUE(gpu->Gpu->ReadTight(mip) == project.LastMips.Mips[mip]) << "mip " << mip;
		}
		if (pass == 0u)
		{
			coldMs = seconds * 1e3;
			continue;
		}
		if (pass == 1u)
		{
			warmUpMs = seconds * 1e3;
			continue;
		}
		// The CPU time of the test doubles' calls on the main thread: the I/O backend's Issue (the blocking backend's reads,
		// the fake's queueing of reads and GPU batches) and the fake device's calls (they allocate and zero each texture's
		// memory). Each lies inside the pass on this thread and none nests in another, so the difference is never below 0.
		const double doublesSeconds = run.Io.IssueSeconds + run.Device.Seconds;
		loadMs.push_back(seconds * 1e3);
		mainThreadUs.push_back((cpuSeconds - doublesSeconds) * 1e6 / count);
		doublesUs.push_back(doublesSeconds * 1e6 / count);
		finalizeUs.push_back(run.Timed.FinalizeSeconds * 1e6 / count);
		issueUs.push_back((run.TickSeconds - run.Device.Seconds) * 1e6 / count);
	}
	// Guards (decision 42, M8's merge on d4570ab; Development only, the case is dev-only; the formula's value, then
	// db6dff8's): LoadMs 29.3 (24.9) ms -> 35 ms; MainThreadUsPerTexture 129 (130) us -> 150 us; Finalize 6.6 (5.6) us
	// -> 8 us; Issue 6.5 (4.9) us -> 8 us.
	CheckBudget(
		Prefix, "LoadMs", Median(loadMs), SBudget { -1.0, -1.0, -1.0, 35.0 }, "ms",
		"(median of 5 passes, each a new stage over the warm BuildState and DDC: the claims to every texture published, 256x256 each)");
	if (bThreadClock)
	{
		CheckBudget(
			Prefix, "MainThreadUsPerTexture", Median(mainThreadUs), SBudget { -1.0, -1.0, -1.0, 150.0 }, "us",
			"(median of 5 passes: the main thread's CPU time, less the test doubles' calls' CPU time on it)");
		CheckBudget(
			Prefix, "DoublesUsPerTexture", Median(doublesUs), SBudget {}, "us",
			"(median of 5 passes: those calls' CPU time - the I/O backend's Issue with the blocking reads, and the fake device - not "
			"the engine's cost)",
			false);
	}
	else
	{
		std::printf("%s MainThreadUsPerTexture not measured: no thread clock on this platform\n", Prefix);
	}
	CheckBudget(
		Prefix, "FinalizeUsPerTexture", Median(finalizeUs), SBudget { 200.0, -1.0, -1.0, 8.0 }, "us",
		"(median of 5 passes: frt.Texture's Finalize, the pool's Admit included; target: the mesh rule's 0.2 ms)");
	CheckBudget(
		Prefix, "IssueUsPerTexture", Median(issueUs), SBudget { -1.0, -1.0, -1.0, 8.0 }, "us",
		"(median of 5 passes: the GPU ticks' CPU time per texture, less the fake device's calls)");
	std::printf(
		"%s %u textures: cold pass (every texture built) %.1f ms, warm-up %.1f ms; passes (ms):", Prefix, count, coldMs,
		warmUpMs);
	for (const double ms : loadMs)
	{
		std::printf(" %.2f", ms);
	}
	std::printf("\n");
#endif
}

#endif
