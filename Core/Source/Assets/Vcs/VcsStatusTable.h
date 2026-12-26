#pragma once

#include <memory>
#include <optional>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Vcs/VcsProvider.h"
#include "Containers/String.h"
#include "Containers/StringView.h"
#include "Functional/FunctionRef.h"


/**
 * Version control status, a table beside the registry (design §12.9): what the letters, the `vcs:` query and VCS003 read. Dev
 * builds only.
 */
namespace frt
{
struct SDiagnostic;
}


#if FRT_WITH_DEV_TOOLS
namespace frt::jobs
{
class CWorkerPool;
}


namespace frt::assets
{
class CAssetRegistry;


// Of one file. Owner: who holds the lock or the open file.
struct VcsStatus_D
{
	EVcsState State = EVcsState::Untracked;
	FString Owner;

	[[nodiscard]] bool operator== (const VcsStatus_D&) const = default;
};


/**
 * One table for all mounts, filled by one question per provider, as the lifecycle uses them (CAssetRepairs::GetProvider): it
 * covers every file that the view has under a mount, metas and rule files included, and what was deleted lately. The
 * questions spawn processes, so they run on a worker; nobody ever waits for an answer, and until the first one nothing is
 * known. In a live host this is the only one that asks for a status.
 *
 * Main thread only, every function. The registry, its providers and the pool must outlive it, or its Quiesce.
 */
class FRT_CORE_API VcsStatusTable_T
{
public:
	// SettleMs: at most one question per provider in this time (SAssetEditorSettings::VcsSettleMs).
	VcsStatusTable_T (CAssetRegistry& InRegistry, jobs::CWorkerPool& InPool, uint32 InSettleMs);
	~VcsStatusTable_T ();
	VcsStatusTable_T (const VcsStatusTable_T&) = delete;
	VcsStatusTable_T& operator= (const VcsStatusTable_T&) = delete;

	// Something may have changed: a settled batch of the file watcher, the window got the focus, a command wrote. A Pump asks.
	void Request ();
	// Once a frame, with the lifecycle's clock (GetLifecycleNowMs; a test's own): takes the answers that are there, and asks
	// when it is due. An answer that comes after a newer question is dropped. Never waits.
	void Pump (uint64 NowMs);
	// Before the registry, the providers and the pool go: waits for the question under way and asks nothing more. The
	// destructor calls it.
	void Quiesce ();

	// Grows with every answer that changed something; 0 until the first.
	[[nodiscard]] uint64 GetRevision () const;
	// Of that file alone, a source or a meta; nullopt: nothing is known (no answer yet, no provider, a file it was not told of).
	[[nodiscard]] std::optional<VcsStatus_D> Find (FStringView MountPath) const;
	// Every file whose status is known, by mount path.
	void ForEach (TFunctionRef<void(FStringView MountPath, const VcsStatus_D& Status)> Visit) const;
	// VCS003 for every pair of a source and its meta of which only one half is tracked, for a worker to read; null until the
	// first answer.
	[[nodiscard]] std::shared_ptr<const std::vector<SDiagnostic>> GetPairProblems () const;

private:
	CAssetRegistry& Registry;
	jobs::CWorkerPool& Pool;
	uint32 SettleMs = 0u;
	bool bQuiesced = false;   // from then on neither registry nor pool is touched
};
}
#endif
