#pragma once

#include <memory>
#include <optional>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Assets/Vcs/VcsProvider.h"
#include "Containers/String.h"
#include "Containers/StringMap.h"
#include "Containers/StringView.h"
#include "Diagnostics/Diagnostics.h"
#include "Functional/FunctionRef.h"


/**
 * Version control status, a table beside the registry (design §12.9): what the letters, the `vcs:` query and VCS003 read. The
 * table itself is of dev builds only; what it hands out is in every build, since the query engine takes it.
 */
namespace frt::jobs
{
class CWorkerPool;
}


namespace frt::assets
{
class CAssetRegistry;
class CMountTable;


// Of one file. Owner: who holds the lock or the open file.
struct VcsStatus_D
{
	EVcsState State = EVcsState::Untracked;
	FString Owner;

	[[nodiscard]] bool operator== (const VcsStatus_D&) const = default;
};


inline constexpr uint32 kVcsStateCount = 9u;

// A state as a query writes it (`vcs:openedbyother`): clean, modified, added, deleted, untracked, conflicted, openedbyother,
// locked, outofdate.
[[nodiscard]] FRT_CORE_API FStringLiteral GetVcsStateName (EVcsState State) noexcept;
// ASCII case ignored; nullopt for anything else.
[[nodiscard]] FRT_CORE_API std::optional<EVcsState> FindVcsState (FStringView Name) noexcept;


// One answer: what a provider said about the files of one mount.
struct VcsMountStatus_D
{
	// By mount path: every file that was asked about, and of those that are gone the ones that version control still knows.
	TStringMap<VcsStatus_D> Files;
	// Of each source whose meta says more about the asset than it does itself: what the meta says (VcsSnapshot_D::FindAsset).
	TStringMap<VcsStatus_D> ByMeta;
	// VCS003 for each pair of a source and its meta of which it tracks one half.
	std::vector<SDiagnostic> PairProblems;
};


// The last answer for each mount, for any thread: neither it nor an answer changes any more.
struct FRT_CORE_API VcsSnapshot_D
{
	std::vector<std::shared_ptr<const VcsMountStatus_D>> Mounts;   // by MountId; null: nothing is known there

	// False: no answer yet, or a mount without version control.
	[[nodiscard]] bool IsKnown (MountId Mount) const noexcept
	{
		return Mount < Mounts.size() && Mounts[Mount] != nullptr;
	}

	// Of that file alone, a source or a meta. Null for a file of which nothing is known.
	[[nodiscard]] const VcsStatus_D* Find (MountId Mount, FStringView MountPath) const;
	/**
	 * Of the asset with that source, which is its source and its meta together: an import setting or a label changes the meta
	 * alone. A conflict, a lock and a file open elsewhere count in either half, before what the person changed himself. Else it
	 * is the source's, and Modified while that is clean and the meta was changed. A meta that is not tracked beside a source
	 * that is says nothing here: that is VCS003.
	 */
	[[nodiscard]] const VcsStatus_D* FindAsset (MountId Mount, FStringView SourcePath) const;
};


/**
 * VCS003 of one pair, or nullopt when both halves are tracked or neither is. Source and Meta are mount paths.
 * GetAddCommand: how a person adds a half to version control (IVcsProvider::GetAddCommand), asked for the one that is not
 * tracked, which File names.
 */
[[nodiscard]] std::optional<SDiagnostic> CheckPairTracking (
	const CMountTable& Mounts,
	FStringView Source,
	FStringView Meta,
	const SVcsStatus& SourceStatus,
	const SVcsStatus& MetaStatus,
	TFunctionRef<FString(bool bMeta)> GetAddCommand);


#if FRT_WITH_DEV_TOOLS
/**
 * One table for all mounts, filled by one question per mount to the provider that the lifecycle uses there
 * (CAssetRepairs::GetProvider): about every file that the view has under the mount, metas and rule files included, and what was
 * deleted lately. The mount's own Config/Assets.yml lies outside of its content and has no mount path, so it has no status. The
 * questions spawn processes, so they run on a worker; nobody ever waits for an answer, and until the first one nothing is
 * known. While there is one, nobody else asks for the status of many files: the lifecycle leaves it the metas that it makes
 * (CAssetRepairs::SetStatusTable). Only who checks out one file, or may not save it, asks about that one.
 *
 * Main thread only, every function. The registry, its providers and the pool must outlive it, or its Quiesce.
 */
class FRT_CORE_API VcsStatusTable_T
{
public:
	// SettleMs: at most one question per mount in this time (SAssetEditorSettings::VcsSettleMs).
	VcsStatusTable_T (CAssetRegistry& InRegistry, jobs::CWorkerPool& InPool, uint32 InSettleMs);
	~VcsStatusTable_T ();
	VcsStatusTable_T (const VcsStatusTable_T&) = delete;
	VcsStatusTable_T& operator= (const VcsStatusTable_T&) = delete;

	// Something may have changed: a settled batch of the file watcher, the window got the focus, a command or a repair wrote. A
	// Pump asks.
	void Request ();
	/**
	 * Once a frame, with the lifecycle's clock (GetLifecycleNowMs; a test's own): takes the answers that are there, and asks
	 * when it is due. That is once the registry has looked at what the request was about, so that a new file is asked about
	 * too, or SettleMs after the request while the registry stays busy. A provider that has just been found is asked at once,
	 * and none while it rewrites the tree (IVcsProvider::IsRewritingTree): half of its files are old then.
	 *
	 * An answer that comes while the tree is being rewritten is dropped and the question put again. So is one that comes after a
	 * newer request, but only one in a row: files that change all the time would else keep every answer out. A question that the
	 * provider refused is put again after a while, each time a longer one, or at the next request. Never waits.
	 */
	void Pump (uint64 NowMs);
	// Before the registry, the providers and the pool go: waits for the questions under way and asks nothing more. The
	// destructor calls it. What is known stays readable.
	void Quiesce ();

	// Grows with every answer that changed something; 0 until the first.
	[[nodiscard]] uint64 GetRevision () const;
	// Of that file alone, a source or a meta; nullopt: nothing is known (no answer yet, no provider, a file it was not told of).
	[[nodiscard]] std::optional<VcsStatus_D> Find (FStringView MountPath) const;
	// Of the asset with that source, for its tile and for whoever says of it what $Vcs says (VcsSnapshot_D::FindAsset).
	[[nodiscard]] std::optional<VcsStatus_D> FindAsset (FStringView SourcePath) const;
	// Every file whose status is known, by mount path, in no order.
	void ForEach (TFunctionRef<void(FStringView MountPath, const VcsStatus_D& Status)> Visit) const;
	// Everything known now, for a worker and for a query (CompileQuery): the same one until GetRevision moves. Never null.
	[[nodiscard]] std::shared_ptr<const VcsSnapshot_D> GetSnapshot () const;
	// VCS003 for every pair of a source and its meta of which only one half is tracked, for a worker to read. Never null, and
	// empty until the first answer: whoever has the table asks no provider himself.
	[[nodiscard]] std::shared_ptr<const std::vector<SDiagnostic>> GetPairProblems () const;
	// How long the slowest mount's last answer took on its worker: the provider, and what the table makes of what it says.
	[[nodiscard]] double GetMilliseconds () const;

private:
	struct Impl_T;
	std::unique_ptr<Impl_T> Impl;
};
#endif
}
