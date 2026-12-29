#pragma once

#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/Meta/CodeUseScan.h"
#include "Containers/String.h"
#include "Containers/StringView.h"
#include "Diagnostics/Diagnostics.h"
#include "Hash/StableHash.h"


/**
 * What the source code names (FRT_ASSET, Assets/AssetRefConst.h) in the registry: which asset a use leads to, what is wrong
 * with it, the edit that puts it right, and a table of the uses beside the registry: those of the project's `Source/`, and
 * of the engine's in a process that owns the engine. Dev builds only.
 */
#if FRT_WITH_DEV_TOOLS
namespace frt::jobs
{
class CWorkerPool;
}


namespace frt::assets
{
class CAssetRegistry;
class CMountTable;
class CRegistryView;
struct AssetCommandItem_D;
struct SAssetData;
struct SFileChange;


/**
 * The folders with the source code that the registry's owner answers for: a project's `Source/`, or the engine's
 * `Core/Source/`. For a tool that reads them once, and also in a run that writes nothing: what a live host watches is
 * CAssetRegistry::GetSourceDirs.
 */
[[nodiscard]] FRT_CORE_API std::vector<std::filesystem::path> GetCodeFolders (const CAssetRegistry& Registry);

/**
 * What Use leads to in View; nullopt: nothing. With a GUID it is the asset that has it now, also one that took it over
 * (bOutRedirected), and of several files that have it (META003) the one at the use's path; else what is at its path or once
 * was. OutError: why the path is no answer.
 */
[[nodiscard]] FRT_CORE_API std::optional<SAssetData> FindCodeTarget (
	const CRegistryView& View,
	const CodeUse_D& Use,
	bool* bOutRedirected = nullptr,
	SDiagnostic* OutError = nullptr);

// Why no use can be made to name Asset by a GUID; empty: one can.
[[nodiscard]] FRT_CORE_API FString ExplainNoPin (const CRegistryView& View, const SAssetId& Asset);

// The uses of Scan by file and place, each with the asset that it leads to (FindCodeTarget).
[[nodiscard]] FRT_CORE_API std::vector<CodeUse_D> ResolveCodeUses (const CodeScan_D& Scan, const CRegistryView& View);

/**
 * What is wrong with Use; nullopt: nothing.
 * - REF008 (a warning; a cook makes it an error): it names nothing. The message has the likeliest candidate.
 * - REF010 (a warning): it names an asset by its path alone.
 * - REF006 (info): it has a GUID, and that is a former one, or the path beside it is not the asset's.
 * The messages of the last two say what to write and which command writes it, or why none can (ExplainNoPin).
 *
 * Subject is the root of the mount in whose repository the file is ("/Project"), as no mount holds source files; File is
 * relative to that repository, and FieldPath the whole place, "Source/Game.cpp:27:14", so that two uses stay two problems
 * where equal ones are shown once.
 */
[[nodiscard]] FRT_CORE_API std::optional<SDiagnostic> CheckCodeUse (
	const CRegistryView& View,
	const CMountTable& Mounts,
	const CodeUse_D& Use);
// The same for each of Uses, in their order. Candidates are looked for in one walk over the registry, not in one for each use.
[[nodiscard]] FRT_CORE_API std::vector<std::optional<SDiagnostic>> CheckCodeUses (
	const CRegistryView& View,
	const CMountTable& Mounts,
	std::span<const CodeUse_D> Uses);
// That File, or a folder, cannot be read (CodeScan_D::Unread): a warning without a code, with Subject and File as CheckCodeUse
// has them. FieldPath is File too, so that two files stay two problems.
[[nodiscard]] FRT_CORE_API SDiagnostic DescribeUnreadCode (const CMountTable& Mounts, FStringView File);


// A use that shall name another asset, or the same one by its GUID and its path of today.
struct CodePin_D
{
	CodeUse_D Use;
	hash::SContentHash Hash;   // of the file that Use was read from: another content is not touched
	SAssetId Asset;            // a whole asset: FRT_ASSET names no sub-asset and no row by a GUID
};


struct CodePinResult_D
{
	std::vector<CodeUse_D> Pinned;      // as they were before; with a dry run, what would change
	std::vector<SDiagnostic> Refused;   // errors, with File, Line and Column
	// For the user, if a file was written: what the editor cannot take back.
	FString Notice;
};


/**
 * Writes the GUID and the path of each pin's asset into its macro, and changes no other byte. A file is written once, whole
 * (WriteFileAtomic), with all its pins or, if one of them cannot be, with none. It is no operation of the journal, and the
 * version control system is not asked: a read-only file is refused. Blocks for the files; any thread.
 */
FRT_CORE_API CodePinResult_D PinCodeUses (
	const CRegistryView& View,
	std::span<const CodePin_D> Pins,
	bool bDryRun = false);


// What a worker needs to read the source code as it is now.
struct CodeReading_D
{
	std::vector<std::filesystem::path> Folders;
	std::shared_ptr<const CodeScan_D> Before;   // null: it was never read whole
};


/**
 * The uses that stand in the source files now, each with what it leads to in View: for who is about to take away what one of
 * them may name, since the table hears of a saved file only after a while. Reads the files that have changed since Before. Null
 * when not every file can be read, or Before is null. Any thread; on a pool's worker null too when the task is cancelled.
 */
[[nodiscard]] FRT_CORE_API std::shared_ptr<const std::vector<CodeUse_D>> ReadCodeUses (
	const CodeReading_D& Reading,
	const CRegistryView& View);


/**
 * The table, kept current in a live host: the files are read on a worker, one again only when its size or time changed or
 * another file took its place, and nothing is cached on disk. Until the first scan has ended it answers "nothing known",
 * which is no answer about a use.
 *
 * Main thread only, every function. The registry and the pool must outlive it, or its Quiesce. Tools, which have no frame,
 * scan with the function that this one's workers run (CodeUseScan.h).
 */
class FRT_CORE_API CodeUses_T
{
public:
	CodeUses_T (CAssetRegistry& InRegistry, jobs::CWorkerPool& InPool);
	~CodeUses_T ();
	CodeUses_T (const CodeUses_T&) = delete;
	CodeUses_T& operator= (const CodeUses_T&) = delete;

	// A settled batch of the file watcher over one of the `Source/` folders.
	void OnSourcesChanged (std::span<const SFileChange> Changes);
	// Once a frame: starts the first scan, takes what a worker finished, starts what waits. Never blocks.
	void Pump ();
	// Before the registry and the pool go: drops what waits, waits for what runs, and starts nothing more. The destructor
	// calls it.
	void Quiesce ();

	// The uses that lead to Asset, in the order of file and line: the main asset also gets those of its sub-assets and rows.
	[[nodiscard]] std::vector<CodeUse_D> FindUsesOf (const SAssetId& Asset) const;
	// Every use, by file and place, for a worker to read; null until the first scan has ended.
	[[nodiscard]] std::shared_ptr<const std::vector<CodeUse_D>> GetSnapshot () const;
	// For ReadCodeUses.
	[[nodiscard]] CodeReading_D GetReading () const;
	// Grows with every change of the snapshot and of GetStillUnread; 0 while there is no snapshot.
	[[nodiscard]] uint64 GetRevision () const;
	// The files and folders that the last scan could not read (CodeScan_D::Unread): what they name nobody knows. They are read
	// again by themselves.
	[[nodiscard]] std::span<const FString> GetUnread () const;
	// Those of them that a scan before it could not read either, a moment earlier: for the user, whose code editor holds a file
	// for as long as it saves it.
	[[nodiscard]] std::span<const FString> GetStillUnread () const;
	// The content of File (CodeUse_D::File) that its uses were read from: a fix writes only while the file still has it.
	[[nodiscard]] std::optional<hash::SContentHash> GetScannedHash (FStringView File) const;

private:
	struct Impl_T;
	std::unique_ptr<Impl_T> Impl;
};


/**
 * AssetCommandKind_E::PinCodeUse: each item's use, `<file>:<line>:<column>` in From (the file absolute, in any spelling),
 * looked up in Uses and pinned to the item's Asset. A place where Uses has none is refused, and so is a use that names
 * another asset there: the file has changed since the item was made. One that names nothing takes any, unless the item has the
 * path that it was made for (To) and another one stands there. Main thread.
 */
FRT_CORE_API CodePinResult_D PinCodeUses (
	const CodeUses_T& Uses,
	const CRegistryView& View,
	std::span<const AssetCommandItem_D> Items);
}
#endif
