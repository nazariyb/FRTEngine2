#include "Assets/Io/IoTypes.h"


// Stage-0 stub (design M6 brief, S0 item 4): the dispatcher's exports link, a batch issues nothing and every query
// answers as an empty dispatcher does. Piece A6 replaces this file with CIoDispatcher.
namespace frt::assets
{
struct CIoBatch::SImpl
{
};

struct CIoDispatcher::SImpl
{
	platform::IIoBackend* Backend = nullptr;
	IChunkSource* Source = nullptr;
};


CIoBatch::CIoBatch (std::unique_ptr<SImpl> InImpl) noexcept
	: Impl(std::move(InImpl))
{}

CIoBatch::CIoBatch (CIoBatch&& Other) noexcept = default;
CIoBatch& CIoBatch::operator= (CIoBatch&& Other) noexcept = default;
CIoBatch::~CIoBatch () = default;

void CIoBatch::Add (const SIoChunkId& /*Chunk*/, SAssetHeapBlock /*Destination*/, HAsset /*Slot*/, uint32 /*LoadEpoch*/)
{
}

uint32 CIoBatch::Issue ()
{
	return 0u;
}

uint32 CIoBatch::GetGroupCount () const noexcept
{
	return 0u;
}

bool CIoBatch::IsEmpty () const noexcept
{
	return true;
}


CIoDispatcher::CIoDispatcher (platform::IIoBackend& Backend, IChunkSource& Source, jobs::CWorkerPool& /*Pool*/, CAssetHeap* /*Heap*/)
	: Impl(std::make_unique<SImpl>())
{
	Impl->Backend = &Backend;
	Impl->Source = &Source;
}

CIoDispatcher::~CIoDispatcher () = default;

CIoBatch CIoDispatcher::NewBatch (ELoadPriority /*Priority*/)
{
	return CIoBatch(std::make_unique<CIoBatch::SImpl>());
}

bool CIoDispatcher::DoesChunkExist (const SIoChunkId& /*Id*/) const
{
	return false;
}

uint64 CIoDispatcher::GetChunkSize (const SIoChunkId& /*Id*/) const
{
	return 0u;
}

uint32 CIoDispatcher::GetChunkCount (SAssetId64 /*Asset*/) const
{
	return 0u;
}

void CIoDispatcher::CancelSlot (HAsset /*Slot*/, uint32 /*LoadEpoch*/)
{
}

void CIoDispatcher::CancelAll ()
{
}

uint32 CIoDispatcher::DrainCompletions (TFunctionRef<void (SIoGroupResult&)> /*OnGroup*/)
{
	return 0u;
}

void CIoDispatcher::DrainForBarrier ()
{
}

void CIoDispatcher::CloseFile (uint32 /*FileIndex*/)
{
}

bool CIoDispatcher::IsIdle () const
{
	return true;
}

SIoDispatcherStats CIoDispatcher::GetStats () const
{
	return {};
}

platform::IIoBackend& CIoDispatcher::GetBackend () const noexcept
{
	return *Impl->Backend;
}

IChunkSource& CIoDispatcher::GetSource () const noexcept
{
	return *Impl->Source;
}
}
