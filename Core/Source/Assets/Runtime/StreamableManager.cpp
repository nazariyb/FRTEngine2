#include "Assets/Runtime/StreamableManager.h"

#include <utility>

#include "Assets/Catalog/Catalog.h"


// Stage-0 stub (design M6 brief, S0 item 3): a manager that loads nothing. A request is an empty handle, LoadNow finds
// no slot, PumpUntil only evaluates its predicate, the manager is always idle and publishes no change; the engine-only
// operations do nothing. Piece G6 replaces this file with CStreamableManager.
namespace frt::assets
{
struct CStreamableManager::SImpl
{
	SStreamableDesc Desc;
};


CStreamableManager::CStreamableManager (const SStreamableDesc& Desc)
	: Impl(std::make_unique<SImpl>())
{
	Impl->Desc = Desc;
}

CStreamableManager::~CStreamableManager () = default;

CStreamableHandle CStreamableManager::Request (std::span<const SAssetId64> /*Ids*/, ELoadPriority /*Priority*/,
	std::source_location /*Where*/)
{
	return {};
}

HAsset CStreamableManager::LoadNowSlot (SAssetId64 /*Id*/, std::source_location /*Where*/)
{
	return {};
}

bool CStreamableManager::PumpUntil (TFunctionRef<bool ()> Done, double /*TimeoutSeconds*/, EPumpScope /*Scope*/)
{
	return Done();
}

bool CStreamableManager::IsIdle () const
{
	return true;
}

std::span<const SStreamableChange> CStreamableManager::GetChanges () const
{
	return {};
}

SLoadingPhaseScope CStreamableManager::BeginLoadingPhase (FStringView /*Name*/, std::source_location /*Where*/)
{
	return {};
}

bool CStreamableManager::IsInLoadingPhase () const
{
	return false;
}

bool CStreamableManager::IsDeterministic () const
{
	return false;
}

SStreamingStats CStreamableManager::GetStats () const
{
	return {};
}

const ICatalog& CStreamableManager::GetCatalog () const
{
	return *Impl->Desc.Catalog;
}

bool CStreamableManager::IsInitialScanComplete () const
{
	return Impl->Desc.Catalog == nullptr || Impl->Desc.Catalog->IsInitialScanComplete();
}

void CStreamableManager::ExplainResidency (SAssetId64 /*Id*/, FString& /*Out*/) const
{
}

void CStreamableManager::DumpLoaded (FString& /*Out*/) const
{
}


void CStreamableManager::CEngineAccess::Pump (const SPumpParams& /*Params*/)
{
}

void CStreamableManager::CEngineAccess::SetDeterministic (bool /*bEnabled*/, uint32 /*LatencyFrames*/)
{
}

void CStreamableManager::CEngineAccess::SetSyncLoadPolicy (ESyncLoadPolicy /*Policy*/)
{
}

void CStreamableManager::CEngineAccess::TickGpu (graphics::CRenderContext& /*Context*/)
{
}

void CStreamableManager::CEngineAccess::RegisterPool (IResidencyPool& /*Pool*/)
{
}

void CStreamableManager::CEngineAccess::UnregisterPool (IResidencyPool& /*Pool*/)
{
}

void CStreamableManager::CEngineAccess::AttachGpuDevice (void* /*NativeDevice*/)
{
}

void CStreamableManager::CEngineAccess::OnModuleLoaded ()
{
}

void CStreamableManager::CEngineAccess::SetDirtyDocumentsHook (TUniqueFunction<void ()> /*Hook*/)
{
}

CStreamableHandle CStreamableManager::CEngineAccess::RegisterTransient (const SDerivedIdentity& /*Identity*/,
	EAssetTypeIndex /*AssetType*/, reflect::TypeId /*Type*/, std::span<const SAssetHeapBlock> /*Chunks*/, ELoadPriority /*Priority*/)
{
	return {};
}

uint32 CStreamableManager::CEngineAccess::ReportLeaks (FString& /*Out*/) const
{
	return 0u;
}

uint32 CStreamableManager::CEngineAccess::UnloadAll ()
{
	return 0u;
}


SLoadingPhaseScope::SLoadingPhaseScope (SLoadingPhaseScope&& Other) noexcept
	: Manager(std::exchange(Other.Manager, nullptr))
	, Phase(std::exchange(Other.Phase, 0u))
{}

SLoadingPhaseScope& SLoadingPhaseScope::operator= (SLoadingPhaseScope&& Other) noexcept
{
	if (this != &Other)
	{
		End();
		Manager = std::exchange(Other.Manager, nullptr);
		Phase = std::exchange(Other.Phase, 0u);
	}
	return *this;
}

SLoadingPhaseScope::~SLoadingPhaseScope ()
{
	End();
}

bool SLoadingPhaseScope::End (double /*TimeoutSeconds*/)
{
	Manager = nullptr;
	Phase = 0u;
	return true;
}

bool SLoadingPhaseScope::IsActive () const noexcept
{
	return Manager != nullptr;
}
}
