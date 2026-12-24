#pragma once

// The material tests' stage (M7 piece R7a: MaterialTypeTest, MaterialLibraryTest, MaterialFieldEqualTest, MaterialAbaTest,
// MaterialBenchmarkTest, WatchedReloadTest's material cases): a CAssetStage in dev mode with no game module - materials are
// Core types - over either a scratch project under a non-ASCII path (rule files and current migrations at both roots,
// materials and textures written with their metas by the test) or a template in place, read-only (a guest registry, no
// snapshot, the template's BuildState read only), always with a DDC of its own (never the machine's), the material façade
// attached as CEngine attaches it (M7 decision 48) and the mount table installed for paths::ToMountPath, as CEngine
// installs it. Every wait is bounded (decision 40). Since module ABI 10 (M9a decision 35) a material is its slot's payload:
// a test holds it through the TAssetPtr the façade returned and drops it before Stop, which releases the façade's own
// requests (CEngine::UnloadGameModuleForExit does the same) before the stage's exit.
//
// The dev pipeline (the registry, the build service) is a dev tool: the header is empty in Release.

#include "BuildConfig.h"

#if FRT_WITH_DEV_TOOLS
#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <thread>
#include <vector>

#include "TestCommon.h"
#include "Assets/Discovery/DiscoveryTestUtils.h"
#include "Assets/Meta/MigrationsTestUtils.h"
#include "Graphics/MaterialTestAccess.h"

#include "EnginePaths.h"
#include "Assets/AssetId.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/FileWatcherService.h"
#include "Assets/Manager/AssetManager.h"
#include "Assets/Manager/LoadSet.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaTypes.h"
#include "Assets/Runtime/SlotApi.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Types/MaterialType.h"
#include "Config/Config.h"
#include "Containers/String.h"
#include "Engine/AssetStage.h"
#include "Engine/Engine.h"
#include "Graphics/Render/MaterialLibrary.h"
#include "Graphics/Render/MaterialLibraryAttach.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Platform/Timestamp.h"


namespace frt::test::material_stage
{
// A 1x1 RGBA PNG: what a material's texture references point at; nothing here claims or builds it (since M8 a decided
// texture is its id, which only the GPU scene claims).
inline constexpr uint8 TinyPng[] = {
	0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x01,
	0x00, 0x00, 0x00, 0x01, 0x08, 0x06, 0x00, 0x00, 0x00, 0x1F, 0x15, 0xC4, 0x89, 0x00, 0x00, 0x00, 0x0A, 0x49, 0x44, 0x41,
	0x54, 0x78, 0x9C, 0x63, 0x00, 0x01, 0x00, 0x00, 0x05, 0x00, 0x01, 0x0D, 0x0A, 0x2D, 0xB4, 0x00, 0x00, 0x00, 0x00, 0x49,
	0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82,
};

inline double NowSeconds ()
{
	return platform::TimestampToSeconds(platform::ReadTimestamp());
}

// Bytes at File, with a meta beside it holding Guid (32 hex) and FormerPaths; the directories made. False when anything
// did not write.
inline bool WriteAsset (const std::filesystem::path& File, std::span<const uint8> Bytes, FStringView Guid, std::vector<FString> FormerPaths = {})
{
	assets::SAssetMeta meta;
	meta.Guid = assets::SGuid::Parse(Guid).value_or(assets::SGuid {});
	meta.FormerPaths = std::move(FormerPaths);
	FString metaText;
	std::error_code ec;
	std::filesystem::create_directories(File.parent_path(), ec);
	return meta.Guid.IsValid() && assets::EmitMeta(meta, metaText) && platform::WriteFileBytes(File, Bytes)
		&& platform::WriteFileBytes(std::filesystem::path(File) += ".meta", metaText.View().AsBytes());
}

inline bool WriteAsset (const std::filesystem::path& File, FStringView Text, FStringView Guid, std::vector<FString> FormerPaths = {})
{
	return WriteAsset(File, Text.AsBytes(), Guid, std::move(FormerPaths));
}

// The material document `$type: frt.Material`, `$version: 4`, then Body (its keys, LF-terminated lines).
inline FString MaterialDocument (FStringView Body)
{
	return FString::Format("$type: frt.Material\n$version: 4\n{}", Body);
}

// The id the façade and handles name a material or texture by, from its meta's GUID.
inline assets::SAssetId64 IdOf (FStringView Guid)
{
	return assets::MakeAssetId64(assets::SAssetId { assets::SGuid::Parse(Guid).value_or(assets::SGuid {}), 0u });
}

/**
 * The stage, the façade and the parts around them. Construct it after FRT_TEST_MEMORY_POOL (material payloads come from
 * the primary pool), Start it, use it, and let it go (Stop releases the façade's requests, detaches it, shuts the stage down
 * and puts back the mount table it found).
 */
class CMaterialStage
{
public:
	struct SOptions
	{
		bool bWriter = true;            // the project's asset writer (false: a guest, read-only)
		bool bWatcher = false;          // a file watcher over every mount, for reloads
		bool bAttach = true;            // the façade attached with the stage's parts, as CEngine attaches it
		bool bWaitForScan = true;
		// The I/O backend to read through (the caller's, outliving the stage: a CFakeIoBackend wrapping a blocking one lands
		// the GpuTextures pool's GPU writes, M8); null: the blocking backend.
		platform::IIoBackend* Backend = nullptr;
	};

	// A scratch project named Name: Engine/ and Project/ with rule files and current migrations, a DDC beside them.
	explicit CMaterialStage (FStringView Name, uint32 Threads = 4u)
		: Tree(std::make_unique<discovery::CDiscoveryTree>(Name))
		, Pool(jobs::SWorkerPoolDesc { .ThreadCount = Threads, .Name = "FRT MaterialStage" })
	{
		std::error_code ec;
		std::filesystem::create_directories(Tree->EngineContent(), ec);
		std::filesystem::create_directories(Tree->ProjectContent(), ec);
		bOk = platform::WriteFileBytes(Tree->EngineConfig() / "Assets.yml", FStringView("FormatVersion: 1\n").AsBytes())
			&& platform::WriteFileBytes(Tree->ProjectDir() / "Config" / "Assets.yml", FStringView("FormatVersion: 1\n").AsBytes());
		meta::WriteCurrentMigrations(Tree->EngineDir());
		meta::WriteCurrentMigrations(Tree->ProjectDir());
		assets::SMountRoots roots;
		roots.EngineDir = Tree->EngineDir();
		roots.EngineContentDir = Tree->EngineContent();
		roots.EngineConfigDir = Tree->EngineConfig();
		roots.ProjectDir = Tree->ProjectDir();
		Mounts = std::make_shared<const assets::CMountTable>(assets::CMountTable::Resolve(roots, nullptr));
		ProjectDir = Tree->ProjectDir();
		bOk = Ddc.Open(*Tree / FStringView("DDC 缓存")) && bOk;
		Config.SetOverride("AssetsEditor", "VcsProvider", "None");
	}

	// A project in place (a template), read through InMounts, with the DDC at DdcDir (the caller's, made and removed by it).
	CMaterialStage (const std::filesystem::path& InProjectDir, assets::CMountTable InMounts, const std::filesystem::path& DdcDir,
		uint32 Threads = 8u)
		: Pool(jobs::SWorkerPoolDesc { .ThreadCount = Threads, .Name = "FRT MaterialStage" })
		, Mounts(std::make_shared<const assets::CMountTable>(std::move(InMounts)))
		, ProjectDir(InProjectDir)
	{
		bOk = Ddc.Open(DdcDir);
		Config.SetOverride("AssetsEditor", "VcsProvider", "None");
	}

	~CMaterialStage ()
	{
		Stop();
		Watcher.reset();
		Ddc.Close();
	}

	CMaterialStage (const CMaterialStage&) = delete;
	CMaterialStage& operator= (const CMaterialStage&) = delete;

	// Content below the project's Content/ ('/' separated in Relative).
	[[nodiscard]] std::filesystem::path Content (FStringView Relative) const { return ProjectDir / "Content" / Relative.ToPath(); }

	// Starts the stage (and, with bWaitForScan, waits for its initial scan) and attaches the façade: empty when it worked.
	FString Start (const SOptions& Options = {})
	{
		if (!bOk)
		{
			return "the scratch project or the DDC was not made";
		}
		if (Options.bWatcher && Watcher == nullptr)
		{
			assets::SFileWatcherSettings settings;
			settings.SettleMs = 50u;
			Watcher = std::make_unique<assets::CFileWatcherService>(settings);
			for (const assets::SMount& mount : Mounts->GetMounts())
			{
				Watcher->AddMount(mount.ContentDir);
				Watcher->AddMount(mount.RulesFile.parent_path());
			}
		}
		PreviousMounts = paths::GetMountTable();
		paths::SetMountTable(Mounts);
		bMountsInstalled = true;
		Stage = std::make_unique<CAssetStage>();
		SAssetStageDesc desc;
		desc.Mode = EAssetStageMode::Dev;
		desc.Config = &Config;
		desc.Pool = &Pool;
		desc.Backend = Options.Backend;
		desc.bHostBackend = false;
		desc.Mounts = Mounts;
		desc.Watcher = Options.bWatcher ? Watcher.get() : nullptr;
		desc.Ddc = &Ddc;
		desc.ProjectDir = ProjectDir;
		desc.bAssetWriter = Options.bWriter;
		desc.bLoadSnapshots = false;
		if (!Stage->StartUp(desc))
		{
			return FString::Format("StartUp failed: {}", Stage->GetStartUpError());
		}
		if (Options.bWaitForScan && !Manager().PumpUntil([&] { return Manager().IsInitialScanComplete(); }, 120.0))
		{
			return "the initial scan did not complete within 120 s";
		}
		if (Options.bAttach)
		{
			MaterialTestAccess().Attach(MakeAttach());
		}
		return {};
	}

	// What CEngine attaches the façade with (decision 48).
	[[nodiscard]] graphics::SMaterialLibraryAttach MakeAttach () const
	{
		graphics::SMaterialLibraryAttach attach;
		attach.Assets = &Stage->GetAssets();
		return attach;
	}

	/**
	 * The project's asset at Relative (below Content/), asked for by its path as a game's BuildWorld asks for one: a request
	 * that WorldAssets, the world's load set, holds until Stop. The slot at once, Ready when the caller's loading phase has
	 * ended; an empty pointer when no asset has the path or its type is another.
	 */
	template <typename T>
	[[nodiscard]] assets::TAssetPtr<T> Request (FStringView Relative)
	{
		const std::optional<assets::SAssetId64> id = Assets().Resolve(FString::Format("/Project/{}", Relative).View());
		if (!id.has_value())
		{
			return {};
		}
		assets::CStreamableHandle handle = Manager().Request(std::span<const assets::SAssetId64>(&*id, 1u));
		assets::TAssetPtr<T> asset = assets::TAssetPtr<T>::FromSlot(handle.GetSlot());
		WorldAssets.Add(std::move(handle));
		return asset;
	}

	[[nodiscard]] graphics::CMaterialLibrary::CEngineAccess MaterialTestAccess () { return CMaterialTestAccess::Engine(Library); }

	// The façade's requests released (as CEngine::UnloadGameModuleForExit releases them) and the façade detached (as
	// CEngine::ShutDownAssetStage detaches it), then the stage's exit and shutdown, then the mount table put back.
	// Idempotent.
	void Stop ()
	{
		if (Stage != nullptr)
		{
			WorldAssets.Clear();
			MaterialTestAccess().ReleaseRequests();
			MaterialTestAccess().Attach({});
			Stage->ShutDown();
			Stage.reset();
		}
		if (bMountsInstalled)
		{
			paths::SetMountTable(PreviousMounts);
			PreviousMounts.reset();
			bMountsInstalled = false;
		}
	}

	// One frame of a host: the pool's completions, then the stage's full Pump.
	void Frame ()
	{
		Pool.PumpCompletions();
		Stage->Pump(++FrameNumber);
	}

	// Frames until Done holds after one, for at most Seconds; whether it did.
	template <typename F>
	bool FramesUntil (F&& Done, double Seconds = 20.0)
	{
		const double deadline = NowSeconds() + Seconds;
		do
		{
			if (NowSeconds() > deadline)
			{
				return false;
			}
			Frame();
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		while (!Done());
		return true;
	}

	bool WaitIdle (double Seconds = 30.0)
	{
		return FramesUntil([&] { return Assets().IsIdle(); }, Seconds);
	}

	[[nodiscard]] assets::CAssetManager& Assets () const { return Stage->GetAssets(); }
	[[nodiscard]] assets::CStreamableManager& Manager () const { return *Stage->GetStreamableManager(); }
	// The resident slot of Id (invalid when none) and its ContentVersion (0 when none): what a reload moves (decision 33).
	[[nodiscard]] static assets::HAsset SlotOf (assets::SAssetId64 Id) { return assets::detail::FindResident(Id); }
	[[nodiscard]] static uint32 VersionOf (assets::HAsset Slot) { return assets::detail::GetContentVersion(Slot); }
	// The material payload resident under Id, null when none is Ready.
	[[nodiscard]] static const graphics::SMaterial* PayloadOf (assets::SAssetId64 Id)
	{
		const assets::HAsset slot = SlotOf(Id);
		return slot.IsValid() ? static_cast<const graphics::SMaterial*>(assets::detail::GetPayload(slot)) : nullptr;
	}

	std::unique_ptr<discovery::CDiscoveryTree> Tree;   // the scratch project's (null for a project in place)
	jobs::CWorkerPool Pool;
	const CCoreModuleReleaseListener Core;
	assets::CDerivedDataCache Ddc;
	bool bOk = false;
	config::CConfig Config;
	std::shared_ptr<const assets::CMountTable> Mounts;
	std::filesystem::path ProjectDir;
	std::unique_ptr<assets::CFileWatcherService> Watcher;
	std::unique_ptr<CAssetStage> Stage;
	assets::CLoadSet WorldAssets { "World" };   // what Request asked for, as SGameContext::WorldAssets holds a world's assets
	// After the stage: what it handed out outlives the stage's shutdown (decision 48), and the library is destroyed first.
	graphics::CMaterialLibrary Library;
	uint64 FrameNumber = 0u;

private:
	std::shared_ptr<const assets::CMountTable> PreviousMounts;
	bool bMountsInstalled = false;
};
}
#endif
