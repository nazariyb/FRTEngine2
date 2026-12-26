#include "Assets/Vcs/VcsStatusTable.h"

#include "Diagnostics/Diagnostics.h"
#include "Jobs/WorkerPool.h"


#if FRT_WITH_DEV_TOOLS
// No provider is asked yet: nothing is known about any file.
namespace frt::assets
{
VcsStatusTable_T::VcsStatusTable_T (CAssetRegistry& InRegistry, jobs::CWorkerPool& InPool, uint32 InSettleMs)
	: Registry(InRegistry)
	, Pool(InPool)
	, SettleMs(InSettleMs)
{
	frt_assert(Pool.IsOwnerThread());
}

VcsStatusTable_T::~VcsStatusTable_T ()
{
	Quiesce();
}

void VcsStatusTable_T::Request ()
{
	frt_assert(Pool.IsOwnerThread());
}

void VcsStatusTable_T::Pump (uint64 NowMs)
{
	(void)NowMs;
	frt_assert(Pool.IsOwnerThread());
}

void VcsStatusTable_T::Quiesce ()
{
	if (!bQuiesced)
	{
		frt_assert(Pool.IsOwnerThread());
		bQuiesced = true;
	}
}

uint64 VcsStatusTable_T::GetRevision () const
{
	frt_assert(Pool.IsOwnerThread());
	return 0u;
}

std::optional<VcsStatus_D> VcsStatusTable_T::Find (FStringView MountPath) const
{
	(void)MountPath;
	frt_assert(Pool.IsOwnerThread());
	return std::nullopt;
}

void VcsStatusTable_T::ForEach (TFunctionRef<void(FStringView MountPath, const VcsStatus_D& Status)> Visit) const
{
	(void)Visit;
	frt_assert(Pool.IsOwnerThread());
}

std::shared_ptr<const std::vector<SDiagnostic>> VcsStatusTable_T::GetPairProblems () const
{
	frt_assert(Pool.IsOwnerThread());
	return nullptr;
}
}
#endif
