#include "MaterialLibrary.h"

#include <bit>
#include <optional>
#include <source_location>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Material.h"
#include "MaterialFields.h"
#include "MaterialLibraryAttach.h"
#include "MaterialUseRecorder.h"

#include "EnginePaths.h"
#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Catalog/Catalog.h"
#include "Assets/Manager/AssetManager.h"
#include "Assets/Runtime/LoadPipeline.h"
#include "Assets/Runtime/SlotApi.h"
#include "Assets/Runtime/SlotTable.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Types/MaterialType.h"
#include "Containers/StringMap.h"
#include "Diagnostics/Diagnostics.h"
#include "Engine/AssetStage.h"
#include "Hash/StableHash.h"
#include "Log/Log.h"

#if FRT_WITH_DEV_TOOLS
#include "Assets/AssetRegistry.h"
#include "Assets/Catalog/RegistryCatalog.h"
#include "Assets/Registry/RegistryView.h"
#endif


namespace frt::graphics
{
namespace
{
// A TPathMap key: case-insensitive as NTFS is, so "Brick.frt" and "brick.frt" share one entry.
FString MakeKey (const std::filesystem::path& Path)
{
	return FString::FromPath(Path.lexically_normal(), EPathStyle::Generic);
}

// How a requested path is named in a log line: its mount path, else its absolute generic path.
FString DisplayPath (const std::filesystem::path& Path)
{
	if (std::optional<FString> mountPath = paths::ToMountPath(Path))
	{
		return std::move(*mountPath);
	}
	return FString::FromPath(Path, EPathStyle::Generic);
}

// The asset types the façades load, as LOAD001 names what a path resolved to instead.
FStringView DescribeType (assets::EAssetTypeIndex Type)
{
	switch (Type)
	{
		case assets::EAssetTypeIndex::Material: return "a material";
		case assets::EAssetTypeIndex::Model: return "a model";
		default: return "an asset of that type";
	}
}

/**
 * Decision 5's MIG002: the fields of Default that differ from SMaterial{} (bit for bit; a texture by its id), named as the
 * document's keys, with their values, in the document's order; empty when Default equals SMaterial{} in every field (which
 * every committed standalone default does, §14.1). Name and Flags are not authored fields.
 */
FString DescribeDefaultDifferences (const SMaterial& Default)
{
	static const SMaterial none {};
	FString text;
	const auto add = [&text] (FStringView Key, const FString& Value)
	{
		text += text.IsEmpty() ? FString() : FString(", ");
		text += FString::Format("{}: {}", Key, Value);
	};
	const auto sameFloat = [] (float A, float B) { return std::bit_cast<uint32>(A) == std::bit_cast<uint32>(B); };
	const auto sameColor = [&] (const SColor& A, const SColor& B) { return sameFloat(A.R, B.R) && sameFloat(A.G, B.G) && sameFloat(A.B, B.B) && sameFloat(A.A, B.A); };
	const auto color = [] (const SColor& C) { return FString::Format("[ {}, {}, {}, {} ]", C.R, C.G, C.B, C.A); };
	const auto number = [] (float V) { return FString::Format("{}", V); };
	const auto texture = [] (const assets::TSoftAssetRef<STexture>& T) { return FString::Format("{:016x}", T.Id.Value); };
	if (!sameColor(Default.DiffuseAlbedo, none.DiffuseAlbedo)) { add("albedo.color", color(Default.DiffuseAlbedo)); }
	if (Default.BaseColorTexture != none.BaseColorTexture) { add("albedo.texture", texture(Default.BaseColorTexture)); }
	if (!sameFloat(Default.Metallic, none.Metallic)) { add("metallic", number(Default.Metallic)); }
	if (!sameFloat(Default.Roughness, none.Roughness)) { add("roughness", number(Default.Roughness)); }
	if (!sameColor(Default.Emissive, none.Emissive)) { add("emissive.color", color(Default.Emissive)); }
	if (!sameFloat(Default.EmissiveIntensity, none.EmissiveIntensity)) { add("emissive.intensity", number(Default.EmissiveIntensity)); }
	if (Default.EmissiveTexture != none.EmissiveTexture) { add("emissive.texture", texture(Default.EmissiveTexture)); }
	if (Default.MetallicRoughnessTexture != none.MetallicRoughnessTexture) { add("metallicRoughnessTexture", texture(Default.MetallicRoughnessTexture)); }
	if (Default.NormalTexture != none.NormalTexture) { add("normal.texture", texture(Default.NormalTexture)); }
	if (!sameFloat(Default.NormalScale, none.NormalScale)) { add("normal.scale", number(Default.NormalScale)); }
	if (Default.OcclusionTexture != none.OcclusionTexture) { add("occlusion.texture", texture(Default.OcclusionTexture)); }
	if (!sameFloat(Default.OcclusionStrength, none.OcclusionStrength)) { add("occlusion.strength", number(Default.OcclusionStrength)); }
	if (Default.AlphaMode != none.AlphaMode) { add("alpha.mode", FString(enum_::ToString(Default.AlphaMode))); }
	if (!sameFloat(Default.AlphaCutoff, none.AlphaCutoff)) { add("alpha.cutoff", number(Default.AlphaCutoff)); }
	if (Default.bDoubleSided != none.bDoubleSided) { add("doubleSided", FString(Default.bDoubleSided ? "true" : "false")); }
	if (!sameFloat(Default.SpecularFactor, none.SpecularFactor)) { add("specular.factor", number(Default.SpecularFactor)); }
	if (!sameFloat(Default.Ior, none.Ior)) { add("specular.ior", number(Default.Ior)); }
	if (!sameFloat(Default.Transmission, none.Transmission)) { add("specular.transmission", number(Default.Transmission)); }
	return text;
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
#endif
}


// The façades' state (M7 decisions 1, 5-9, 48; M9a decision 5), behind one pointer so that CMaterialLibrary's layout is never
// module ABI. The requests a loading phase must wait for are held here until they complete (pruned at every call), the
// transients handed out for missing paths are kept by path (one per path), and what was logged once is remembered; an
// attach drops all of it. The material-use recording (decision 9) runs whenever an attach named a file.
struct CMaterialLibrary::SImpl
{
	SImpl () = default;
	// Writes the material-use recording when one runs (decision 9).
	~SImpl ();
	SImpl (const SImpl&) = delete;
	SImpl& operator= (const SImpl&) = delete;

	// The attached asset manager, or null: detached, or its stage has shut down (the stage may go before CEngine's detach,
	// the editor's project-manager fallback; the manager's link, which it clears when it goes, tells - a manager made later at
	// the same address has a link of its own). Dereferences nothing of a gone stage.
	[[nodiscard]] assets::CAssetManager* GetAssets () const noexcept
	{
		return Attached.Assets != nullptr && AttachedLink != nullptr && AttachedLink->Impl != nullptr ? Attached.Assets : nullptr;
	}

	assets::HAsset LoadAsset (const std::filesystem::path& Path, assets::EAssetTypeIndex Type);
	// Logs a path that loads nothing once per path (LOAD001).
	void ReportMissing (const FString& Key, const std::filesystem::path& Path, FStringView Why);
	// Decision 7: a spelling that resolves through FormerPaths (or another spelling of the file) is a REF006 notice, once
	// per spelling, at Verbose.
	void NoteFormerSpelling (const FString& Key, FStringView Spelling, assets::SAssetId64 Id);
	// Releases the held requests whose loads completed.
	void PruneRequests ();
	// Forgets everything the attach made: the requests and transients held, the lines logged.
	void DropAttachState ();
#if FRT_WITH_DEV_TOOLS
	void FinishRecording ();
#endif

	SMaterialLibraryAttach Attached;
	std::shared_ptr<assets::SManagerLink> AttachedLink;       // the attached manager's link (GetAssets)
	std::vector<assets::CStreamableHandle> Requests;          // loading-phase requests, held until they complete
	// By MakeKey: a missing material's transient - the façade's "one per path" memo until M10 removes the façade with
	// LoadOrCreateMaterial (M9b decision 19). It holds a handle; RegisterTransient does the deduplication, so paths whose
	// defaults are identical share one slot.
	TPathMap<assets::TAssetPtr<SMaterial>> Transients;
	TPathMap<bool> Reported;                                 // missing paths and former spellings already logged
	std::unordered_set<FString> DefaultsReported;            // (path, default) pairs MIG002 named
#if FRT_WITH_DEV_TOOLS
	// Decision 9: the recording an attach with a RecordFile started, and its file; written at the detach that ends it, or
	// when the library is destroyed.
	std::unique_ptr<CMaterialUseRecorder> Recorder;
	std::filesystem::path RecordFile;
#endif
};


CMaterialLibrary::CMaterialLibrary ()
	: Impl(std::make_unique<SImpl>())
{}

CMaterialLibrary::~CMaterialLibrary () = default;

assets::TAssetPtr<SMaterial> CMaterialLibrary::LoadOrCreateMaterial (
	const std::filesystem::path& MaterialPath,
	const SMaterial& DefaultMaterial)
{
	SImpl& s = *Impl;
	// Main thread only (§8.8): the slot table's bound one while a stage runs.
	frt_assert(assets::CSlotTable::GetCurrent() == nullptr || !assets::CSlotTable::GetCurrent()->IsStarted()
		|| assets::CSlotTable::GetCurrent()->IsMainThread());
	assets::CAssetManager* const assets = s.GetAssets();
#if FRT_WITH_DEV_TOOLS
	// Every call is a use, recorded before anything resolves (decision 9; decision 40: standalone, its default formatted
	// through ToMaterialFields over the attached catalog, so a default without a texture keeps v9's text and hash).
	if (s.Recorder)
	{
		s.Recorder->Record(ResolveRecordedGuid(assets, MaterialPath), MaterialPath,
			ToMaterialFields(DefaultMaterial, assets != nullptr ? &assets->GetCatalog() : nullptr));
	}
#endif
	if (assets == nullptr)
	{
		// Detached: nothing read, nothing reported, no handle.
		return {};
	}
	const FString key = MakeKey(MaterialPath);
	const assets::HAsset slot = s.LoadAsset(MaterialPath, assets::EAssetTypeIndex::Material);
	if (!slot.IsValid())
	{
		// Decision 5: a path that resolves to no material renders a transient built from the caller's default (its factors and
		// the textures the catalog knows), remembered per path; LoadAsset logged LOAD001 once. Its identity is the default's
		// differences from SMaterial{} (M9b decision 20), and RegisterTransient shares the slot of an identical default still
		// held (decision 19): another path's, or FromMesh's SMaterial{} when its bytes are the same.
		if (const auto it = s.Transients.find(key); it != s.Transients.end() && it->second.IsValid())
		{
			return it->second;
		}
		const assets::SAssetHeapBlock chunk = assets::MakeTransientMaterialChunk(DefaultMaterial, &assets->GetCatalog());
		assets::TAssetPtr<SMaterial> transient;
		if (chunk.IsValid())
		{
			const assets::SDerivedIdentity identity { "Material.Default", hash::Xxh3_64(DescribeDefaultDifferences(DefaultMaterial).View()) };
			assets::CStreamableHandle handle = CAssetStage::RegisterTransient(assets->GetStreamableManager(), identity,
				FStringView("frt.Material"), std::span<const assets::SAssetHeapBlock>(&chunk, 1u), {}, std::source_location::current());
			transient = handle.Get<SMaterial>(0u);
		}
		s.Transients.emplace(key, transient);
		return transient;
	}
	// Decision 5: the caller's default is no longer applied; one that differs from SMaterial{} is MIG002 once per (path,
	// default), naming what to write into the document.
	if (const FString differences = DescribeDefaultDifferences(DefaultMaterial); !differences.IsEmpty())
	{
		if (s.DefaultsReported.insert(FString::Format("{}\n{}", key, differences)).second)
		{
			log::Warning(log::Assets, "{} the caller default of {} is no longer applied: write {} into the material document",
				FormatDiagnosticCode(assets::Mig002), DisplayPath(MaterialPath), differences);
		}
	}
	return assets::TAssetPtr<SMaterial>::FromSlot(slot);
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
#endif
	// Whatever the attach changes, the façade starts over: what it held and logged goes, nothing is written to the stage.
	s.DropAttachState();
	s.Attached = In;
	s.AttachedLink = In.Assets != nullptr ? assets::CStreamableManager::SImpl::Of(In.Assets->GetStreamableManager()).Link : nullptr;
}

void CMaterialLibrary::CEngineAccess::ReleaseRequests ()
{
	SImpl& s = *Library.Impl;
	if (s.GetAssets() == nullptr)
	{
		// The stage went first: its handles' requests and refs are gone with it (releasing them touches nothing of it).
		s.Requests.clear();
		s.Transients.clear();
		return;
	}
	s.Requests.clear();
	s.Transients.clear();
}

assets::HAsset CMaterialLibrary::CEngineAccess::LoadAsset (const std::filesystem::path& Path, assets::EAssetTypeIndex Type)
{
	return Library.Impl->LoadAsset(Path, Type);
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
	Requests.clear();
	Transients.clear();
	AttachedLink.reset();
	Reported.clear();
	DefaultsReported.clear();
}

void CMaterialLibrary::SImpl::PruneRequests ()
{
	std::erase_if(Requests, [] (const assets::CStreamableHandle& Handle) { return !Handle.IsValid() || Handle.IsComplete(); });
}

assets::HAsset CMaterialLibrary::SImpl::LoadAsset (const std::filesystem::path& Path, assets::EAssetTypeIndex Type)
{
	if (GetAssets() == nullptr)
	{
		return {};
	}
	PruneRequests();
	const FString key = MakeKey(Path);
	assets::CAssetManager& assets = *Attached.Assets;
	assets::CStreamableManager& manager = assets.GetStreamableManager();

	// Decision 7: the absolute path as a mount path, resolved through the catalog (FormerPaths followed; a package's
	// cooked paths). Before the registry's initial scan is complete a path it has not reached yet is "not known yet": the
	// façade waits for the scan (the hosts wait for it before their first BuildWorld anyway) rather than call it missing.
	std::filesystem::path absolute = Path;
	if (absolute.is_relative())
	{
		std::error_code ec;
		if (std::filesystem::path made = std::filesystem::absolute(absolute, ec); !ec)
		{
			absolute = std::move(made);
		}
	}
	const std::optional<FString> mountPath = paths::ToMountPath(absolute);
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
	if (!id || !entry || entry->AssetType != Type)
	{
		ReportMissing(key, Path, !mountPath ? FString("it is outside every mount")
			: !id || !entry ? FString("no asset has this path")
			: FString::Format("it is not {}", DescribeType(Type)));
		return {};
	}
	NoteFormerSpelling(key, mountPath->View(), *id);

	// Ready already (another caller's, a handle's): that slot, with no request and no wait - a Ready slot's private refs pin
	// what its payload names. A Cached one takes the request path below like any other: the manager's closure walk revives
	// it, or loads it again in its own slot when a dependency went while it was Cached (decision 2: its payload would name the
	// dependency's old slot), inside a phase as the phase's request and outside one as the counted synchronous load.
	if (const assets::HAsset resident = assets::detail::FindResident(*id);
		resident.IsValid() && assets::detail::GetState(resident) == assets::EAssetState::Ready)
	{
		return resident;
	}
	// Inside a loading phase the request is the phase's (its end waits for it): the façade holds it until it completes.
	// Outside one, one synchronous load (LOAD002 under SyncLoadPolicy=Fail).
	if (manager.IsInLoadingPhase())
	{
		assets::CStreamableHandle handle = manager.Request(std::span<const assets::SAssetId64>(&*id, 1u));
		const assets::HAsset slot = handle.GetSlot(0u);
		if (slot.IsValid())
		{
			Requests.push_back(std::move(handle));
			return slot;
		}
		// A request admission holds has no slot yet: the load waits for it here, as outside a phase.
	}
	return manager.LoadNowSlot(*id);
}

void CMaterialLibrary::SImpl::ReportMissing (const FString& Key, const std::filesystem::path& Path, FStringView Why)
{
	if (!Reported.try_emplace(Key, true).second)
	{
		return;
	}
	log::Error(log::Assets, "{} {}: {}; it loads nothing", FormatDiagnosticCode(assets::Load001), DisplayPath(Path), Why);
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
