#include "MaterialLibrary.h"

#include <optional>
#include <unordered_set>
#include <utility>

#include "Material.h"
#include "MaterialApply.h"
#include "MaterialData.h"
#include "MaterialLibraryAttach.h"
#include "MaterialUseRecorder.h"

#include "EnginePaths.h"
#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Catalog/Catalog.h"
#include "Assets/Manager/AssetManager.h"
#include "Assets/Manager/LoadSet.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Types/MaterialType.h"
#include "Containers/StringMap.h"
#include "Diagnostics/Diagnostics.h"
#include "Log/Log.h"
#include "Memory/Memory.h"

#if FRT_WITH_DEV_TOOLS
#include <cstring>
#include <span>
#include <vector>

#include "Assets/AssetRegistry.h"
#include "Assets/Catalog/RegistryCatalog.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Runtime/AssetType.h"
#include "Hash/Compression.h"
#include "Hash/StableHash.h"
#include "Platform/IoBackend.h"
#include "Reflect/TypeRegistry.h"
#endif


namespace frt::graphics
{
namespace
{
// A TPathMap key: case-insensitive as NTFS is, so "Brick.frtmat.yml" and "brick.frtmat.yml" share one entry.
FString MakeKey (const std::filesystem::path& MaterialPath)
{
	return FString::FromPath(MaterialPath.lexically_normal(), EPathStyle::Generic);
}

// How a requested path is named in a log line: its mount path, else its absolute generic path.
FString DisplayPath (const std::filesystem::path& MaterialPath)
{
	if (std::optional<FString> mountPath = paths::ToMountPath(MaterialPath))
	{
		return std::move(*mountPath);
	}
	return FString::FromPath(MaterialPath, EPathStyle::Generic);
}

// Decision 8's transient: the caller's default with its derived state and its name (the stem while it has none), never an
// asset - what a detached façade hands out, and an attached one for a path that resolves to nothing.
memory::TRefShared<SMaterial> MakeTransient (const std::filesystem::path& MaterialPath, const SMaterial& Default)
{
	SMaterial live;
	live.SourcePath = MaterialPath;
	ApplyMaterialData(SMaterialData {}, 0u, Default, [] (assets::SAssetId64) { return FString(); }, {}, live);
	return memory::NewShared<SMaterial>(std::move(live));
}

// Decision 10, as fixed after the M7 review (F5): Default with every relative texture string made absolute against the
// folder of the path the caller asked for, which is what a caller's relative strings mean (SRenderModel::LoadFromFile's
// defaults are relative to the model's folder, beside the <stem>_mat<N> path it asks for). A field the asset does not
// decide then names one file whatever SourcePath is - the material's current file in dev, which after a move through
// FormerPaths is in another folder, or the requested path in Release - and ResolveTexturePath gives that absolute string
// back lexically normal: where the requested and current folders are one, byte for byte what it gave the relative string.
SMaterial AnchorTexturePaths (const SMaterial& Default, const std::filesystem::path& MaterialPath)
{
	SMaterial anchored = Default;
	std::filesystem::path requested = MaterialPath;
	if (requested.is_relative())
	{
		std::error_code ec;
		std::filesystem::path absolute = std::filesystem::absolute(requested, ec);
		if (!ec)
		{
			requested = std::move(absolute);
		}
	}
	const std::filesystem::path folder = requested.parent_path();
	for (FString* field : { &anchored.BaseColorTexturePath, &anchored.MetallicRoughnessTexturePath, &anchored.NormalTexturePath,
		&anchored.OcclusionTexturePath, &anchored.EmissiveTexturePath })
	{
		if (field->IsEmpty())
		{
			continue;
		}
		const std::filesystem::path path = field->View().ToPath();
		if (path.is_relative() && !folder.empty())
		{
			*field = FString::FromPath((folder / path).lexically_normal());
		}
	}
	return anchored;
}

#if FRT_WITH_DEV_TOOLS
// The GUID a requested material path names, for the material-use recording (M7 decision 9): the path as a mount path,
// resolved through the attached asset manager (CAssetManager::Resolve: FormerPaths followed), then the dev registry's
// record of that id. Invalid when the path is outside every mount or resolves to nothing, and with a catalog that keeps
// no GUIDs (a cooked one).
assets::SGuid ResolveRecordedGuid (const assets::CAssetManager* Assets, const std::filesystem::path& MaterialPath)
{
	if (Assets == nullptr)
	{
		return {};
	}
	const std::optional<FString> mountPath = paths::ToMountPath(MaterialPath);
	const std::optional<assets::SAssetId64> id = mountPath ? Assets->Resolve(mountPath->View()) : std::nullopt;
	const auto* catalog = dynamic_cast<const assets::CRegistryCatalog*>(&Assets->GetCatalog());
	if (!id || catalog == nullptr)
	{
		return {};
	}
	const assets::CRegistryView& view = catalog->GetRegistry().Live();
	const std::optional<assets::SRecordId> record = view.Find(*id);
	assets::SAssetData data;
	return record && view.GetRecord(*record, data) ? data.Id.Guid : assets::SGuid {};
}

// The material's current file in dev (decision 10): its record's mount path through the installed mount table, so a
// spelling resolved through FormerPaths names the file it is now; empty with a catalog that is not the registry's.
std::filesystem::path FindCurrentFile (const assets::CAssetManager& Assets, assets::SAssetId64 Id)
{
	const auto* catalog = dynamic_cast<const assets::CRegistryCatalog*>(&Assets.GetCatalog());
	if (catalog == nullptr)
	{
		return {};
	}
	const assets::CRegistryView& view = catalog->GetRegistry().Live();
	const std::optional<assets::SRecordId> record = view.Find(Id);
	assets::SAssetData data;
	if (!record || !view.GetRecord(*record, data))
	{
		return {};
	}
	return paths::FromMountPath(data.MountPath.View()).value_or(std::filesystem::path());
}

// The blocking backend's completion: CBlockingIoBackend reports before Issue returns.
class CBypassSink final : public platform::IIoCompletionSink
{
public:
	void OnGroupsComplete (platform::HIoBatch /*Batch*/, std::span<const platform::SIoGroupStatus> Groups) override
	{
		for (const platform::SIoGroupStatus& group : Groups)
		{
			bFailed = bFailed || group.bFailed;
			++Reported;
		}
	}

	uint32 Reported = 0u;
	bool bFailed = false;
};
#endif
}


// The façade's state (M7 decisions 1, 5-9, 25, 48), behind one pointer so that CMaterialLibrary's layout is never module
// ABI. Attached (Attach with the asset manager, the Global set and the bridge, that bridge installed then and never
// uninstalled since), a path resolves to a material GUID whose one live object the bridge keeps; detached, a path gets
// decision 8's transient. The path cache maps each requested spelling to what it handed out; it holds no handle (the
// Global set holds the requests), so destroying the library touches no stage. The material-use recording (decision 9)
// runs whenever an attach named a file.
struct CMaterialLibrary::SImpl
{
	struct SEntry
	{
		assets::SAssetId64 Id;                   // invalid: a transient
		memory::TRefShared<SMaterial> Material;
	};

	SImpl () = default;
	// Writes the material-use recording when one runs (decision 9).
	~SImpl ();
	SImpl (const SImpl&) = delete;
	SImpl& operator= (const SImpl&) = delete;

	// The stage the attach named still runs: its bridge is the installed one and SetMaterialBridge has not run since the
	// attach (the stage puts back the previous bridge at ShutDown), or the attach named no bridge (a recording-only attach,
	// which trusts its asset manager). The count, not the address alone, decides: a later stage's bridge allocated at the
	// freed address is not the attached one, so the dead stage's manager and set are never used. Once over, an attach
	// stays over until the next Attach (a bridge installed over the stage and removed again ends it too). Compares only;
	// dereferences nothing.
	[[nodiscard]] bool IsStageLive () const noexcept
	{
		return Attached.Bridge == nullptr
			|| (assets::GetInstalledMaterialBridge() == Attached.Bridge && assets::GetMaterialBridgeInstallCount() == AttachedInstallCount);
	}
	// The asset manager to resolve through, or null: none attached, or its stage has shut down.
	[[nodiscard]] assets::CAssetManager* GetAssets () const noexcept
	{
		return IsStageLive() ? Attached.Assets : nullptr;
	}
	// Materials load as assets (decision 48): the manager, the Global set and the bridge attached, the stage still running.
	[[nodiscard]] bool IsAttached () const noexcept
	{
		return Attached.Assets != nullptr && Attached.GlobalSet != nullptr && Attached.Bridge != nullptr && IsStageLive();
	}

	memory::TRefShared<SMaterial> LoadAttached (const std::filesystem::path& MaterialPath, const SMaterial& Default);
	// Logs a missing material once per path (decision 8): LOAD001 for a standalone caller, an Info line for a model's.
	void ReportMissing (const FString& Key, const std::filesystem::path& MaterialPath, FStringView Why);
	// Decision 7: a spelling that resolves through FormerPaths (or another spelling of the file) is a REF006 notice, once
	// per spelling, at Verbose.
	void NoteFormerSpelling (const FString& Key, FStringView Spelling, assets::SAssetId64 Id);
	// Forgets everything the attach made: the path cache, the requests noted, the lines logged.
	void DropAttachState ();
#if FRT_WITH_DEV_TOOLS
	// Decision 25's bypass (-Assets:Loader=0, dev hosts until M8): the build service's EnsureNow, the published value read
	// through the façade's own blocking backend, the material type's Decode and Finalize (the bridge's apply) on the main
	// thread, with no slot and no request. A value the DDC does not hold as published (a BuildState entry whose record
	// another DDC has, a value file gone or damaged) is decision 36's miss, as for the loader: the service rebuilds it
	// (ReportReadFailure) and the read is tried once more. False, the live object keeping the caller's default, when any
	// step fails (logged once with LOAD001).
	bool LoadThroughBypass (assets::SAssetId64 Id, FStringView Display);
	// The bypass's read of Id's published values into heap blocks (Chunks), checked like the dispatcher's; false with Why.
	bool ReadBypassValues (assets::SAssetId64 Id, std::vector<assets::SAssetHeapBlock>& Chunks, FString& Why);
	void FinishRecording ();
#endif

	SMaterialLibraryAttach Attached;
	uint64 AttachedInstallCount = 0u;             // GetMaterialBridgeInstallCount at the Attach (IsStageLive)
	TPathMap<SEntry> Paths;                       // by MakeKey: what each spelling was handed
	std::unordered_set<uint64> Requested;         // ids the Global set holds a request for (this attach)
	TPathMap<bool> Reported;                      // missing paths and former spellings already logged (this attach)
#if FRT_WITH_DEV_TOOLS
	// Decision 9: the recording an attach with a RecordFile started, and its file; written at the detach that ends it, or
	// when the library is destroyed.
	std::unique_ptr<CMaterialUseRecorder> Recorder;
	std::filesystem::path RecordFile;
	// The bypass's own backend (the stage of a game or editor host reads through DirectStorage), made at its first use.
	std::unique_ptr<platform::IIoBackend> BypassBackend;
#endif
};


CMaterialLibrary::CMaterialLibrary ()
	: Impl(std::make_unique<SImpl>())
{}

CMaterialLibrary::~CMaterialLibrary () = default;

memory::TRefShared<SMaterial> CMaterialLibrary::LoadOrCreateMaterial (
	const std::filesystem::path& MaterialPath,
	const SMaterial& DefaultMaterial)
{
	SImpl& s = *Impl;
	// Main thread only (§8.8): the slot table's bound one while a stage runs.
	frt_assert(assets::CSlotTable::GetCurrent() == nullptr || !assets::CSlotTable::GetCurrent()->IsStarted()
		|| assets::CSlotTable::GetCurrent()->IsMainThread());
#if FRT_WITH_DEV_TOOLS
	// Every call is a use, the cache's hits included, recorded before anything resolves (decision 9): the caller is the
	// innermost scope SRenderModel opened around it (Model.cpp), else standalone.
	if (s.Recorder)
	{
		s.Recorder->Record(ResolveRecordedGuid(s.GetAssets(), MaterialPath), MaterialPath, SMaterialCallerScope::GetCurrent(),
			DefaultMaterial);
	}
#endif
	const FString key = MakeKey(MaterialPath);
	if (const auto it = s.Paths.find(key); it != s.Paths.end())
	{
		return it->second.Material;
	}
	if (!s.IsAttached())
	{
		// Detached (decision 48): the transient, cached by path; no file read or written, nothing reported.
		memory::TRefShared<SMaterial> transient = MakeTransient(MaterialPath, DefaultMaterial);
		s.Paths.emplace(key, SImpl::SEntry { assets::SAssetId64 {}, transient });
		return transient;
	}
	return s.LoadAttached(MaterialPath, DefaultMaterial);
}

void CMaterialLibrary::ForEachMaterial (TFunctionRef<void (const memory::TRefShared<SMaterial>&)> Visit) const
{
	// Each material once, however many spellings asked for it.
	std::unordered_set<const SMaterial*> visited;
	for (const auto& [key, entry] : Impl->Paths)
	{
		if (entry.Material && visited.insert(entry.Material.GetRawIgnoringLifetime()).second)
		{
			Visit(entry.Material);
		}
	}
}

void CMaterialLibrary::CEngineAccess::Attach (const SMaterialLibraryAttach& In)
{
	SImpl& s = *Library.Impl;
#if FRT_WITH_DEV_TOOLS
	// Decision 48: the detach (or an attach that names another file) writes the recording so far; an attach with a
	// RecordFile starts one, and one that names the running recording's file again keeps it going.
	if (s.Recorder && s.RecordFile != In.RecordFile)
	{
		s.FinishRecording();
	}
	if (!In.RecordFile.empty() && !s.Recorder)
	{
		s.Recorder = std::make_unique<CMaterialUseRecorder>();
		s.RecordFile = In.RecordFile;
	}
	if (!In.bBypassLoader)
	{
		s.BypassBackend.reset();
	}
#endif
	// Whatever the attach changes, the façade starts over: the path cache and its notes go (every material handed out
	// stays valid: the bridge or the caller holds it), and nothing is written to the stage.
	s.DropAttachState();
	s.Attached = In;
	s.AttachedInstallCount = assets::GetMaterialBridgeInstallCount();
#if !FRT_WITH_DEV_TOOLS
	// Decision 25: the bypass is the dev hosts' (CEngine never asks for it in Release).
	s.Attached.bBypassLoader = false;
	s.Attached.Builds = nullptr;
#endif
}


CMaterialLibrary::SImpl::~SImpl ()
{
#if FRT_WITH_DEV_TOOLS
	if (Recorder)
	{
		FinishRecording();
	}
#endif
}

void CMaterialLibrary::SImpl::DropAttachState ()
{
	Paths.clear();
	Requested.clear();
	Reported.clear();
}

memory::TRefShared<SMaterial> CMaterialLibrary::SImpl::LoadAttached (const std::filesystem::path& MaterialPath, const SMaterial& Default)
{
	const FString key = MakeKey(MaterialPath);
	assets::CAssetManager& assets = *Attached.Assets;
	assets::CStreamableManager& manager = assets.GetStreamableManager();

	// Decision 7: the absolute path as a mount path, resolved through the catalog (FormerPaths followed). Before the
	// registry's initial scan is complete a path it has not reached yet is "not known yet": the façade waits for the scan
	// (the hosts wait for it before their first BuildWorld anyway) rather than call it missing.
	const std::optional<FString> mountPath = paths::ToMountPath(MaterialPath);
	const auto resolve = [&] () -> std::optional<assets::SAssetId64>
	{
		return mountPath ? assets.Resolve(mountPath->View()) : std::nullopt;
	};
	std::optional<assets::SAssetId64> id = resolve();
	if (!id && mountPath && !manager.IsInitialScanComplete())
	{
		(void)manager.PumpUntil([&] { return manager.IsInitialScanComplete(); }, 60.0);
		id = resolve();
	}
	const std::optional<assets::SCatalogEntry> entry = id ? assets.GetCatalog().Find(*id) : std::nullopt;
	if (!id || !entry || entry->AssetType != assets::EAssetTypeIndex::Material)
	{
		ReportMissing(key, MaterialPath, !id || !entry ? FStringView("material not found") : FStringView("not a material"));
		memory::TRefShared<SMaterial> transient = MakeTransient(MaterialPath, Default);
		Paths.emplace(key, SEntry { assets::SAssetId64 {}, transient });
		return transient;
	}
	NoteFormerSpelling(key, mountPath->View(), *id);

	// Decision 10: the material's current file in dev, the requested path in Release, for tools (the smoke's edit). No
	// texture resolves against it: the default's relative texture strings are made absolute against the requested path's
	// folder first (AnchorTexturePaths), so dev and Release open the same files after a move. The material-use recording
	// took the default as the caller passed it (LoadOrCreateMaterial).
	std::filesystem::path sourcePath = MaterialPath;
#if FRT_WITH_DEV_TOOLS
	if (std::filesystem::path current = FindCurrentFile(assets, *id); !current.empty())
	{
		sourcePath = std::move(current);
	}
#endif

	// Decision 5: one live object per GUID, created now with the caller's default (the first default wins), the id in the
	// stage's Global set (decision 6) and requested; inside a loading phase it returns at once and the phase's end
	// completes it, outside one it waits for that load, counted as a synchronous load (LOAD002 under SyncLoadPolicy=Fail).
	memory::TRefShared<SMaterial> live = Attached.Bridge->RegisterDefault(*id, AnchorTexturePaths(Default, MaterialPath), sourcePath);
	if (Requested.insert(id->Value).second)
	{
#if FRT_WITH_DEV_TOOLS
		if (Attached.bBypassLoader && Attached.Builds != nullptr)
		{
			(void)LoadThroughBypass(*id, mountPath->View());
			Paths.emplace(key, SEntry { *id, live });
			return live;
		}
#endif
		Attached.GlobalSet->Preload(std::span<const assets::SAssetId64>(&*id, 1u));
		if (!manager.IsInLoadingPhase())
		{
			(void)manager.LoadNowSlot(*id);
		}
	}
	Paths.emplace(key, SEntry { *id, live });
	return live;
}

void CMaterialLibrary::SImpl::ReportMissing (const FString& Key, const std::filesystem::path& MaterialPath, FStringView Why)
{
	if (!Reported.try_emplace(Key, true).second)
	{
		return;
	}
	const FString display = DisplayPath(MaterialPath);
	if (SMaterialCallerScope::GetCurrent() != nullptr)
	{
		// A model's material without a file of its own renders the model's imported values until M9a: no failure.
		log::Info(log::Assets, "material {}: {}; the model's imported values render", display, Why);
		return;
	}
	log::Error(log::Assets, "{} {}: {}; the caller's default renders", FormatDiagnosticCode(assets::Load001), display, Why);
}

void CMaterialLibrary::SImpl::NoteFormerSpelling (const FString& Key, FStringView Spelling, assets::SAssetId64 Id)
{
	FString current;
	Attached.Assets->GetCatalog().GetDebugName(Id, current);
	// Only a mount path is compared (a cooked catalog without names answers with the id in hex).
	if (!current.StartsWith('/') || current.View() == Spelling || Reported.contains(Key))
	{
		return;
	}
	Reported.try_emplace(Key, true);
	log::Verbose(log::Assets, "{} '{}' resolves to '{}' (a former or other spelling)", FormatDiagnosticCode(assets::Ref006), Spelling, current);
}

#if FRT_WITH_DEV_TOOLS
bool CMaterialLibrary::SImpl::LoadThroughBypass (assets::SAssetId64 Id, FStringView Display)
{
	assets::CBuildService& builds = *Attached.Builds;
	const auto fail = [&] (FStringView Why)
	{
		log::Error(log::Assets, "{} {}: {} (-Assets:Loader=0); the caller's default renders", FormatDiagnosticCode(assets::Load001), Display, Why);
		return false;
	};
	if (builds.EnsureNow(Id) != assets::EEnsureResult::Ready)
	{
		return fail("its build failed");
	}
	std::vector<assets::SAssetHeapBlock> chunks;
	FString why;
	if (!ReadBypassValues(Id, chunks, why))
	{
		// Decision 36's miss, once: the service deletes the record and builds again, and the read is tried once more.
		FString again;
		if (builds.ReportReadFailure(Id) == assets::EEnsureResult::Failed || builds.EnsureNow(Id) != assets::EEnsureResult::Ready)
		{
			return fail(FString::Format("{}, and its build again after that miss failed", why).View());
		}
		if (!ReadBypassValues(Id, chunks, again))
		{
			return fail(FString::Format("{}, and again after it was built again: {}", why, again).View());
		}
	}

	// The material type's own Decode and Finalize, as a slot's load runs them, with no slot: the bridge applies the value.
	assets::CAssetHeap& heap = assets::CAssetHeap::Get();
	const assets::SAssetHeapTag tag { assets::EAssetHeapClass::Decode, static_cast<uint16>(assets::EAssetTypeIndex::Material), 0u };
	const assets::IAssetType& type = assets::GetMaterialAssetType();
	assets::SDecodeInput in;
	in.Id = Id;
	in.AssetType = assets::EAssetTypeIndex::Material;
	in.Type = reflect::core_types::Get().Material;
	in.Chunks = chunks;
	in.Heap = &heap;
	in.Tag = tag;
	assets::SDecodeOutput out;
	if (type.Decode(in, out) != assets::EDecodeResult::Ok)
	{
		return fail(FString::Format("it does not decode: {}", out.ErrorText).View());
	}
	assets::SFinalizeContext context;
	context.Id = Id;
	context.AssetType = in.AssetType;
	context.Type = in.Type;
	context.bDeterministic = true;
	context.Manager = const_cast<assets::ICatalog*>(&Attached.Assets->GetCatalog());
	context.ResolveIdFn = [] (void* Catalog, const assets::SAssetId& Authored) -> assets::SAssetId64
	{
		return Authored.Guid.IsValid() ? static_cast<const assets::ICatalog*>(Catalog)->ResolveAlias(assets::MakeAssetId64(Authored)) : assets::SAssetId64 {};
	};
	void* payload = nullptr;
	if (type.Finalize(context, std::move(out), payload) != assets::EFinalizeResult::Done)
	{
		return fail(FString::Format("it does not finalize: {}", context.ErrorText).View());
	}
	return true;
}

bool CMaterialLibrary::SImpl::ReadBypassValues (assets::SAssetId64 Id, std::vector<assets::SAssetHeapBlock>& Chunks, FString& Why)
{
	assets::CBuildService& builds = *Attached.Builds;
	Chunks.clear();
	const std::optional<std::vector<assets::SDdcValueLocation>> locations = builds.GetLocations(Id);
	if (!locations || locations->empty())
	{
		Why = "its build published no value";
		return false;
	}
	if (!BypassBackend)
	{
		BypassBackend = platform::CreateBlockingIoBackend();
	}

	// Each value's stored bytes, read whole through the blocking backend, decompressed and checked like the dispatcher's.
	assets::CAssetHeap& heap = assets::CAssetHeap::Get();
	const assets::SAssetHeapTag tag { assets::EAssetHeapClass::Decode, static_cast<uint16>(assets::EAssetTypeIndex::Material), 0u };
	for (const assets::SDdcValueLocation& location : *locations)
	{
		const std::filesystem::path file = builds.GetDdc().GetRoot() / location.File.ToPath();
		FString openError;
		const platform::HIoFile handle = BypassBackend->OpenFile(FString::FromPath(file).View(), &openError);
		if (!handle.IsValid())
		{
			Why = FString::Format("its value {} does not open: {}", location.File, openError);
			return false;
		}
		std::vector<uint8> stored(location.StoredSize);
		platform::SIoRead read;
		read.File = handle;
		read.Offset = location.Offset;
		read.Size = location.StoredSize;
		read.RawSize = location.StoredSize;
		read.Memory = stored.data();
		const uint32 groupEnd = 1u;
		CBypassSink sink;
		(void)BypassBackend->Issue(std::span<const platform::SIoRead>(&read, 1u), std::span<const uint32>(&groupEnd, 1u),
			platform::EIoPriority::High, sink);
		BypassBackend->CloseFile(handle);
		if (sink.Reported != 1u || sink.bFailed)
		{
			Why = FString::Format("its value {} does not read", location.File);
			return false;
		}
		std::vector<uint8> raw;
		if (location.Codec == assets::EChunkCodec::Zstd)
		{
			std::optional<std::vector<uint8>> decompressed = compression::DecompressZstd(stored, location.RawSize);
			if (!decompressed)
			{
				Why = FString::Format("its value {} does not decompress", location.File);
				return false;
			}
			raw = std::move(*decompressed);
		}
		else
		{
			raw = std::move(stored);
		}
		if (raw.size() != location.RawSize || hash::HashContent(raw) != location.RawHash)
		{
			Why = FString::Format("its value {} fails its raw-hash check", location.File);
			return false;
		}
		assets::SAssetHeapBlock block = heap.Allocate(raw.size(), 16u, tag);
		if (!block.IsValid())
		{
			Why = "no memory for its value";
			return false;
		}
		std::memcpy(block.GetData(), raw.data(), raw.size());
		Chunks.push_back(std::move(block));
	}
	return true;
}

void CMaterialLibrary::SImpl::FinishRecording ()
{
	FString error;
	if (Recorder->Write(RecordFile, &error))
	{
		log::Info(log::Assets, "material uses: {} recorded into {}", Recorder->GetUseCount(), FString::FromPath(RecordFile, EPathStyle::Generic));
	}
	else
	{
		log::Error(log::Assets, "material uses: cannot write {}: {}", FString::FromPath(RecordFile, EPathStyle::Generic), error);
	}
	Recorder.reset();
	RecordFile.clear();
}
#endif
}


namespace frt::graphics
{
std::filesystem::path SMaterial::ResolveTexturePath (FStringView RelativePath) const
{
	if (RelativePath.IsEmpty())
	{
		return {};
	}
	std::filesystem::path path = RelativePath.ToPath();
	if (path.is_relative() && !SourcePath.empty())
	{
		path = SourcePath.parent_path() / path;
	}
	return path.lexically_normal();
}

bool SMaterial::IsEmissive () const
{
	return EmissiveIntensity > 0.0f && (Emissive.R > 0.0f || Emissive.G > 0.0f || Emissive.B > 0.0f);
}
}
