#pragma once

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
#include "Hash/StableHash.h"


/**
 * What the source code names (FRT_ASSET, Assets/AssetId.h), a table beside the registry: the project's `Source/`, and the
 * engine's in a process that owns the engine. Dev builds only.
 */
#if FRT_WITH_DEV_TOOLS
namespace frt::jobs
{
class CWorkerPool;
}


namespace frt::assets
{
class CAssetRegistry;
struct SFileChange;


// One use of FRT_ASSET.
struct CodeUse_D
{
	FString File;         // absolute, with '/': no mount holds source files
	uint32 Line = 0u;     // of the macro's name, from 1
	uint32 Column = 0u;   // the same, in bytes, from 1
	// The bytes of the file between the macro's parentheses, [Begin, End): what a fix rewrites, and nothing beside it.
	uint32 Begin = 0u;
	uint32 End = 0u;
	CodeUseForm_E Form = CodeUseForm_E::GuidAndPath;
	SGuid Guid;          // as written; invalid with PathOnly
	FString Path;        // as written
	SAssetId Resolved;   // what it names in the registry now; invalid: nothing

	[[nodiscard]] bool operator== (const CodeUse_D&) const = default;
};


/**
 * The table, kept current in a live host: the files are read on a worker, one again only when its size or time changed, and
 * nothing is cached on disk. Until the first scan has ended it answers "nothing known", which is no answer about a use.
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
	// Grows with every change of the snapshot; 0 while there is none.
	[[nodiscard]] uint64 GetRevision () const;
	// The content of File (CodeUse_D::File) that its uses were read from: a fix writes only while the file still has it.
	[[nodiscard]] std::optional<hash::SContentHash> GetScannedHash (FStringView File) const;

private:
	CAssetRegistry& Registry;
	jobs::CWorkerPool& Pool;
	bool bQuiesced = false;   // from then on neither of them is touched
};
}
#endif
