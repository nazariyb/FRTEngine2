#pragma once

#include <optional>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Discovery/ScanTypes.h"
#include "Assets/Pipeline/RuleTypes.h"
#include "Assets/Registry/RegistryDelta.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Assets/Registry/RegistryView.h"
#include "Containers/String.h"


/**
 * What the registry service (Assets/AssetRegistry.h) reads back from a view to decide a file's work after a scan
 * (design §5.3, §5.4 step 5): whether its record must be analyzed again (no record, StaleTags, another AnalyzeStamp
 * or importer), only re-evaluated in memory (its rule outputs changed, its stamp did not), or nothing. Re-evaluation
 * must not touch the disk, so a record whose rule outputs changed is committed again from what the view holds -
 * tags, sub-entries, edges, companions - with the new rule outputs (MakeRecordUpsertFromView). Lives here, beside
 * the tables it reads (RegistryTables.h), so the service needs no table access of its own.
 *
 * Every function reads one immutable view and is safe on any thread (the service calls them on workers).
 */
namespace frt::assets
{
struct SAssetMeta;   // Meta/MetaTypes.h

// A FILES row and, when it has one, its record.
struct SStoredFile
{
	uint32 FileRow = InvalidRow;
	EFileClass Class = EFileClass::Unclaimed;       // effective (Companion while a record names the file)
	EFileClass BaseClass = EFileClass::Unclaimed;   // as the last SFileUpsert gave it
	SKnownFile Stat;                                // what a scan's Unchanged test compares with (ClassifyKnown)
	EMetaState MetaState = EMetaState::PendingMeta; // the row's meta columns (RegistryDelta.h SFileMetaState)
	uint64 MetaHash = 0u;
	SRecordId Record;                              // invalid without a record
	SGuid Guid;                                     // the record's
	reflect::TypeId Type = reflect::InvalidTypeId;
	EAssetTypeIndex AssetType = EAssetTypeIndex::Invalid;
	ERecordFlags Flags = ERecordFlags::None;        // the producer's flags (HasProblems left out)
	FStringView Importer;                           // views the view's importer table
	EImportStatus ImportStatus = EImportStatus::NotAnalyzed;
	uint64 AnalyzeStamp = 0u;
	// The record or one of its sub-entries waits for a type this process lacks (SPendingTypeTags, or a stub a module
	// release left): its StaleTags is the store's mark, not a reason to analyze it - an Analyze now would replace the tags
	// it keeps with schema-free output.
	bool bPendingType = false;
};

/**
 * Whether a record's GUID came from a meta (§4.1, M4) and so is the asset's identity: a lost meta keeps it, its
 * removal or another GUID in place tombstones it, the lifecycle restores or recreates the meta with it. A provisional
 * id never is: a file that never had a meta (PendingMeta), and a new file whose first meta was Broken with no Guid:
 * line to salvage, which keeps MakeProvisionalGuid of its path beside the state Broken. The provisional id is always
 * that of the file's current path, so the comparison is exact, and it never reaches a written meta.
 */
[[nodiscard]] inline bool IsMetaGivenGuid (EMetaState State, const SGuid& Guid, FStringView MountPath) noexcept
{
	return Guid.IsValid() && State != EMetaState::PendingMeta && Guid != MakeProvisionalGuid(MountPath);
}

// The file of MountPath, matched byte-exact (what a scan compares against); nullopt when the view has none.
[[nodiscard]] FRT_CORE_API std::optional<SStoredFile> FindStoredFile (const CRegistryView& View, FStringView MountPath);

// Whether the stored file of MountPath has a record whose GUID a meta gave it (IsMetaGivenGuid).
[[nodiscard]] inline bool HasMetaGivenGuid (const SStoredFile& Stored, FStringView MountPath) noexcept
{
	return Stored.Record.IsValid() && IsMetaGivenGuid(Stored.MetaState, Stored.Guid, MountPath);
}

/**
 * What a primary asset is called (§10.2): the name its producer stored (a table's), else its file's stem. The one answer for
 * the registry, the catalogs and the cook; a former name is never one (CRegistryView::ForEachFormerName lists those, and
 * ResolvePrimaryName says which of them resolve). Empty for a record without a primary alias and for a sub-entry. A view
 * into the view's pools.
 */
[[nodiscard]] FRT_CORE_API FStringView GetPrimaryName (const CRegistryView& View, SRecordId Record) noexcept;

// Whether the record's stored rule outputs - cook rule, chunk, rule labels, authored labels (the meta's) and the
// TypeExcluded flag - differ from Settings and Flags.
[[nodiscard]] FRT_CORE_API bool RuleOutputsDiffer (const CRegistryView& View, SRecordId Record, const SEffectiveFileSettings& Settings,
	ERecordFlags Flags);

/**
 * The record again as an upsert - its type, a table's row type, importer, status, AnalyzeStamp, primary name, tags,
 * sub-entries, edges (as declared: by id or by path, with their field paths), bundle members, companions, aliases, former
 * paths and former names as the view holds them - with the rule outputs of Settings (cook rule, chunk, rule labels,
 * authored labels) and Flags as its flags. Committing it changes nothing else; the caller sets another Guid when the
 * meta's changed (then SetMetaRedirects).
 */
[[nodiscard]] FRT_CORE_API SRecordUpsert MakeRecordUpsertFromView (const CRegistryView& View, SRecordId Record, const SEffectiveFileSettings& Settings,
	ERecordFlags Flags);
// The record again with the rule outputs and flags it holds: committing it changes nothing but what the caller sets
// (a GUID that a broken meta changes while the record's import is blocked).
[[nodiscard]] FRT_CORE_API SRecordUpsert MakeRecordUpsertFromView (const CRegistryView& View, SRecordId Record);

/**
 * What the registry itself writes to a record between two analyses, taken from Live into an upsert made from an older view
 * (MakeRecordUpsertFromView), which would otherwise put the record back to what it was in that view: the StaleTags a commit gave
 * it since (a validator's result that no longer holds, DATA007 or a pass; a type table dropped), and the computed tags its
 * main-thread step brought. A re-evaluation reads no file and validates nothing, so it settles neither. Called right before
 * the upsert commits.
 */
inline void KeepLiveState (const CRegistryView& Live, SRecordUpsert& Upsert)
{
	const std::optional<SStoredFile> stored = FindStoredFile(Live, Upsert.FileMountPath);
	if (!stored.has_value() || !stored->Record.IsValid() || stored->Type != Upsert.Type)
	{
		return;
	}
	constexpr ERecordFlags kept = ERecordFlags::StaleTags | ERecordFlags::TagsPending;
	ERecordFlags flags = stored->Flags;
	const bool bStepEnded = HasAnyFlags(Upsert.Flags, ERecordFlags::TagsPending) && !HasAnyFlags(flags, ERecordFlags::TagsPending);
	if (bStepEnded || stored->bPendingType)
	{
		SRecordUpsert live = MakeRecordUpsertFromView(Live, stored->Record);
		flags = live.Flags;   // without the store's own StaleTags of a type this process lacks
		if (bStepEnded)
		{
			Upsert.Tags = std::move(live.Tags);
			Upsert.SubEntries = std::move(live.SubEntries);
		}
	}
	Upsert.Flags = (Upsert.Flags & ~kept) | (flags & kept);
}

// The former names a record's meta lists, as stored (CRegistryView::ForEachFormerName gives the claims made of them).
[[nodiscard]] FRT_CORE_API std::vector<FString> GetStoredFormerNames (const CRegistryView& View, SRecordId Record);
// The aliases (its sub-entries' renamed ones, then the meta's Aliases), former paths and former names a record has from its
// meta (M4).
FRT_CORE_API void SetMetaRedirects (SRecordUpsert& Upsert, const SAssetMeta& Meta);
// Whether the record's stored consolidated aliases, former paths or former names differ from Meta's (a re-evaluation's
// test).
[[nodiscard]] FRT_CORE_API bool MetaRedirectsDiffer (const CRegistryView& View, SRecordId Record, const SAssetMeta& Meta);
}
