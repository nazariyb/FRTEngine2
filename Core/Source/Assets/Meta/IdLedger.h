#pragma once

#include <filesystem>
#include <optional>
#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Enum.h"
#include "Assets/AssetId.h"
#include "Assets/Registry/RegistryDelta.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"


/**
 * The retired-id ledger (design §4.3, §4.6, §4.8; M5 decision 16): `Schemas/Ids.lock.yml` per owner root (the project's
 * directory for /Project and its plugins, the engine checkout for /Engine), opt-in through the mount's
 * `Safety.IdLedger: true`. Once a project's ids leave its own files (shipped saves, network messages, other branches),
 * the ledger keeps every redirect the registry ever resolved - a consolidated GUID, a renamed sub-asset, a row pin, a
 * former primary name - so that pruning the redirect from the text never forgets the old id. Tool-written and committed:
 *
 *     FormatVersion: 1
 *     Entries:
 *       - { Retired: "1b2c3d4e5f604182a3b4c5d6e7f80912#c2a5d0f4e81b3a97", Canonical: "1b2c3d4e5f604182a3b4c5d6e7f80912#4c1f9e27a05d3b68", Kind: Pin }
 *       - { Retired: 77aa1c0de2b94f3c8d1e5a6b7c8d9e0f, Canonical: 3f2a9c4e7b1d4e0f9a8b6c5d4e3f2a1b, Kind: Consolidation }
 *
 * An id's text is the GUID's 32 hex digits, followed for a sub-asset or a row by '#' and the SubId's 16 hex digits; a
 * FormerName entry's Retired is the primary id it had ("Weapon:OldRifle"). Entries are sorted by Retired (bytes), then
 * Canonical and Kind, each once, one line each, through the canonical emitter (§3.7): two branches that each append merge
 * as text, and MergeIdLedgers takes the union of two files. The ledger is append-only: nothing here removes an entry, and
 * prune and update-references never do (§4.6).
 *
 * Kinds, by the redirect each entry records (RegistryDelta.h's alias index):
 *   Consolidation  {B, 0} -> {A, 0}: B's GUID in A's meta Aliases (a consolidated asset)
 *   Alias          {G, XXH3(new label)} -> {G, old id}: a sub-asset renamed in the DCC, or a CSV row renamed through the
 *                  meta's SubAssets.Renamed
 *   Pin            {T, MakeRowId(current key)} -> {T, pin}: a `.frt` table row renamed with a `$id` pin
 *   FormerName     "Alias:Name" -> {A, 0}: a primary name in the meta's FormerNames (§10.2)
 *
 * Who writes (decision 16): the owner's repairs (CAssetRepairs, on a quiet idle tick, one provider operation: CheckOut,
 * then AddToSharedFile's write over what is there by then, as RecordMigration does), `assets fix`, and a command that takes
 * an id or a name away (KeepRetiredIds, before its operation; it is refused when the write fails), all through
 * UpdateIdLedger; never a guest, `--ci`, a read-only or a scripted run. A ledger behind the live redirects is META010
 * (FindIdLedgerGap), which every lifecycle run over the whole tree reports under the root's mount path (CAssetRepairs:
 * guests, `--ci` and read-only runs included, and the owner when its append failed); `validate` reports it too.
 * The registry reads the file at start-up and whenever it changes (CAssetRegistry, through the watcher) and puts its
 * entries in the alias index and the former names (SRegistryDelta::IdLedgers): an id the ledger retired resolves to its
 * canonical id, a primary name it retired to the asset that had it, or to the one that this was made into (where no meta's
 * FormerNames has the name, ResolvePrimaryName), and a vanished row id the ledger holds is REF002 even with no referrer
 * (RegistryStore.cpp).
 *
 * Plain data, std containers and FString only: safe on a worker.
 */
namespace frt::assets
{
class CMountTable;
class CRegistryView;
class IVcsProvider;

inline constexpr uint32 IdLedgerFormatVersion = 1u;
inline constexpr FStringLiteral IdLedgerFile = "Schemas/Ids.lock.yml";   // relative to its owner root

enum class EIdLedgerKind : uint8
{
	Alias,
	Pin,
	FormerName,
	Consolidation
};


struct SIdLedgerEntry
{
	SAssetId Retired;      // Alias, Pin, Consolidation: the retired id
	FString RetiredName;   // FormerName: the primary id it had, "Alias:Name"
	SAssetId Canonical;
	EIdLedgerKind Kind = EIdLedgerKind::Alias;

	[[nodiscard]] bool operator== (const SIdLedgerEntry&) const = default;
};


struct SIdLedger
{
	bool bExists = false;
	std::vector<SIdLedgerEntry> Entries;   // canonical order (SortIdLedger), each once
};


// "<32 hex>" for a main asset, "<32 hex>#<16 hex>" for a sub-asset or a row; ParseLedgerId reads that form back.
[[nodiscard]] FRT_CORE_API FString FormatLedgerId (const SAssetId& Id);
[[nodiscard]] FRT_CORE_API std::optional<SAssetId> ParseLedgerId (FStringView Text) noexcept;
// The Retired text of an entry: its id's, or its primary name.
[[nodiscard]] FRT_CORE_API FString FormatLedgerRetired (const SIdLedgerEntry& Entry);

// Canonical order: by Retired text (bytes), then Canonical, then Kind; equal entries once.
FRT_CORE_API void SortIdLedger (std::vector<SIdLedgerEntry>& Entries);
// The union of two ledgers in canonical order (two branches' appends merged).
[[nodiscard]] FRT_CORE_API std::vector<SIdLedgerEntry> MergeIdLedgers (
	std::span<const SIdLedgerEntry> A,
	std::span<const SIdLedgerEntry> B);

// <Root>/Schemas/Ids.lock.yml.
[[nodiscard]] FRT_CORE_API std::filesystem::path GetIdLedgerPath (const std::filesystem::path& Root);

/**
 * The file's bytes into Out. False, with OutError filled (Code 0, File IdLedgerFile, Line and Column where it has them),
 * when the bytes are not that format: not YAML, no FormatVersion or a newer one, an entry that is no map of a Retired, a
 * Canonical and a known Kind. Entries come back sorted and each once, however the file had them.
 */
[[nodiscard]] FRT_CORE_API bool ParseIdLedger (FStringView Bytes, SIdLedger& Out, SDiagnostic* OutError = nullptr);
// Root's file; a missing one is no error (bExists false, no entries).
[[nodiscard]] FRT_CORE_API bool ReadIdLedger (
	const std::filesystem::path& Root,
	SIdLedger& Out,
	SDiagnostic* OutError = nullptr);
// The file's canonical bytes for Entries (sorted, each once). False only when the emitter refuses a name.
[[nodiscard]] FRT_CORE_API bool EmitIdLedger (
	std::span<const SIdLedgerEntry> Entries,
	FString& Out,
	SDiagnostic* OutError = nullptr);

/**
 * Every redirect the registry resolves for the records of Mounts: their alias index entries (§5.2) - consolidated GUIDs,
 * renamed sub-assets and CSV rows (Alias), pinned rows (Pin) - and the former names of their metas that find them now
 * (FormerName; one another asset hides or claims too finds nothing, NAME003), in canonical order. What a ledger of those
 * mounts must hold.
 */
[[nodiscard]] FRT_CORE_API std::vector<SIdLedgerEntry> CollectLiveRedirects (
	const CRegistryView& View,
	std::span<const MountId> Mounts);
// The entries of Live that Ledger lacks, in canonical order.
[[nodiscard]] FRT_CORE_API std::vector<SIdLedgerEntry> FindMissingLedgerEntries (
	std::span<const SIdLedgerEntry> Live,
	const SIdLedger& Ledger);

/**
 * META010 (warning) for the owner root whose root mount path is RootMountPath ("/Project", "/Engine"): its ledger lacks
 * entries for the live redirects of Mounts (the mounts of that root whose Safety.IdLedger is on). File IdLedgerFile; the
 * message counts them and names `FRT.bat assets fix` (with --engine for bEngine). nullopt when it holds them all.
 */
[[nodiscard]] FRT_CORE_API std::optional<SDiagnostic> FindIdLedgerGap (
	const CRegistryView& View,
	std::span<const MountId> Mounts,
	const SIdLedger& Ledger,
	FStringView RootMountPath,
	bool bEngine);
// FindIdLedgerGap's META010 for entries already found missing (not empty), or, with Missing empty, for a ledger that
// cannot be read (Failure says why). A Failure beside missing entries is why the owner's append did not write them.
[[nodiscard]] FRT_CORE_API SDiagnostic MakeIdLedgerGap (
	std::span<const SIdLedgerEntry> Missing,
	FStringView RootMountPath,
	bool bEngine,
	FStringView Failure = FStringView());


struct SIdLedgerUpdate
{
	uint32 Added = 0u;       // entries appended
	bool bWritten = false;   // the file was written (nothing is when it held every entry)
	FString Error;
};


/**
 * Appends to Root's ledger the live redirects of Mounts it lacks (CollectLiveRedirects, FindMissingLedgerEntries) and
 * writes it (creating Schemas/ when missing), after Provider's CheckOut of an existing file (null: None) and over what the
 * file holds then: what others added meanwhile stays (Vcs/VcsFileOps.h, AddToSharedFile). Nothing is written when nothing is
 * missing, and an unreadable or malformed file is never written over (Error says why). The owner's repairs, `assets fix`
 * and KeepRetiredIds (AssetCommandPlanners.h) call it, only with Safety.IdLedger on; the file lies outside every mount, so
 * it is no step of an op (OpJournal.h), as with RecordMigration.
 */
[[nodiscard]] FRT_CORE_API SIdLedgerUpdate UpdateIdLedger (
	const std::filesystem::path& Root,
	const CRegistryView& View,
	std::span<const MountId> Mounts,
	IVcsProvider* Provider);
// UpdateIdLedger's write of the entries that a ledger already read lacks (Missing, FindMissingLedgerEntries'): nothing when
// Missing is empty, or in the file by now.
[[nodiscard]] FRT_CORE_API SIdLedgerUpdate AppendIdLedger (
	const std::filesystem::path& Root,
	std::span<const SIdLedgerEntry> Missing,
	IVcsProvider* Provider);


/**
 * REF002's pin fix-it as data (§4.3, decision 15; N5b's document writer applies it through CDataTreeEdit and
 * EmitDocument): the row of the table that takes `$id: $<Pin>`, so that the id the dangling references (or the ledger)
 * hold names it again. The registry writes it at the end of the problem's message (AppendRowPinText,
 * AssetDiagnosticCodes.h) when exactly one row key appeared in the change that lost the id, or when the ledger names the
 * row; FindRowPinFix reads it back (ParseRowPinText) and checks it against View: the table is there, the row is there,
 * unpinned, and no row has the pin yet. nullopt otherwise. The candidate is not derived from View instead: the rows a
 * table lost in a change are known only to the registry's writer, in memory, so after a restart a REF002 that names no
 * candidate offers no pin (Docs/Assets.md, REF002).
 */
struct SRowPinFix
{
	FString Table;   // the table's mount path
	FString Row;     // the row key that takes the pin
	uint64 Pin = 0u;
};


[[nodiscard]] FRT_CORE_API std::optional<SRowPinFix> FindRowPinFix (
	const CRegistryView& View,
	const SDiagnostic& Problem);

/**
 * The id entries of Ledger as the registry's alias index takes them (SRegistryDelta::IdLedgers): Retired -> Canonical
 * for every entry but FormerName (names are no ids: GetLedgerNames).
 */
[[nodiscard]] FRT_CORE_API std::vector<SIdLedgerAlias> GetLedgerAliases (const SIdLedger& Ledger);
// The FormerName entries as the registry's former names take them (SRegistryDelta::IdLedgers), and the cook.
[[nodiscard]] FRT_CORE_API std::vector<SIdLedgerName> GetLedgerNames (const SIdLedger& Ledger);
}


FRT_DECLARE_ENUM_REFLECTION(
	frt::assets::EIdLedgerKind,
	FRT_ENUM_ENTRY(frt::assets::EIdLedgerKind, Alias),
	FRT_ENUM_ENTRY(frt::assets::EIdLedgerKind, Pin),
	FRT_ENUM_ENTRY(frt::assets::EIdLedgerKind, FormerName),
	FRT_ENUM_ENTRY(frt::assets::EIdLedgerKind, Consolidation));
