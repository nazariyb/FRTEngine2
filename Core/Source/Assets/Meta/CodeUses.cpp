#include "Assets/Meta/CodeUses.h"

#include "Assets/FileWatcherService.h"
#include "Jobs/WorkerPool.h"


#if FRT_WITH_DEV_TOOLS
// No source file is read yet: nothing is known about any use.
namespace frt::assets
{
CodeUses_T::CodeUses_T (CAssetRegistry& InRegistry, jobs::CWorkerPool& InPool)
	: Registry(InRegistry)
	, Pool(InPool)
{
	frt_assert(Pool.IsOwnerThread());
}

CodeUses_T::~CodeUses_T ()
{
	Quiesce();
}

void CodeUses_T::OnSourcesChanged (std::span<const SFileChange> Changes)
{
	(void)Changes;
	frt_assert(Pool.IsOwnerThread());
}

void CodeUses_T::Pump ()
{
	frt_assert(Pool.IsOwnerThread());
}

void CodeUses_T::Quiesce ()
{
	if (!bQuiesced)
	{
		frt_assert(Pool.IsOwnerThread());
		bQuiesced = true;
	}
}

std::vector<CodeUse_D> CodeUses_T::FindUsesOf (const SAssetId& Asset) const
{
	(void)Asset;
	frt_assert(Pool.IsOwnerThread());
	return {};
}

std::shared_ptr<const std::vector<CodeUse_D>> CodeUses_T::GetSnapshot () const
{
	frt_assert(Pool.IsOwnerThread());
	return nullptr;
}

uint64 CodeUses_T::GetRevision () const
{
	frt_assert(Pool.IsOwnerThread());
	return 0u;
}

std::optional<hash::SContentHash> CodeUses_T::GetScannedHash (FStringView File) const
{
	(void)File;
	frt_assert(Pool.IsOwnerThread());
	return std::nullopt;
}
}
#endif
