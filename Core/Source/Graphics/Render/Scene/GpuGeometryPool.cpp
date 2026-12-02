#include "Graphics/Render/Scene/GpuGeometryPool.h"


// The GpuGeometry pool (GpuGeometryPool.h; M9a decisions 22-28, 30, 33). S0b's stub of R9a's file: the pool holds nothing,
// writes nothing and publishes nothing ("arrives with R9a"). Nothing installs or registers it before R9b.
namespace frt::graphics
{
struct CGpuGeometryPool::SImpl
{
};

CGpuGeometryPool::CGpuGeometryPool ()
	: Impl(std::make_unique<SImpl>())
{
}

CGpuGeometryPool::~CGpuGeometryPool () = default;

void CGpuGeometryPool::Initialize (rhi::CDevice& /*Device*/, rhi::IGpuBackend& /*Backend*/) {}
void CGpuGeometryPool::Initialize (IGeometryDeviceOps& /*DeviceOps*/) {}
void CGpuGeometryPool::Attach (assets::CIoDispatcher& /*Dispatcher*/, const assets::SGpuResidencyDesc& /*Desc*/) {}
void CGpuGeometryPool::Shutdown () {}

FStringLiteral CGpuGeometryPool::GetName () const { return "GpuGeometry"; }
uint64 CGpuGeometryPool::GetBudgetBytes () const { return 0u; }
uint64 CGpuGeometryPool::GetResidentBytes () const { return 0u; }
void CGpuGeometryPool::TickCpu (const assets::SResidencyContext& /*Context*/) {}
void CGpuGeometryPool::TickGpu (const assets::SResidencyContext& /*Context*/, CRenderContext& /*Render*/) {}
uint64 CGpuGeometryPool::Trim (uint64 /*BytesToFree*/, assets::ETrimReason /*Reason*/) { return 0u; }
bool CGpuGeometryPool::IsIdle () const { return true; }

// The GPU upload of meshes arrives with R9a: nothing is kept (the streams' blocks stay the caller's).
void CGpuGeometryPool::Admit (assets::HAsset /*Owner*/, assets::SIssueOrder /*Order*/, const assets::SGeometryStreams& /*Streams*/) {}
void CGpuGeometryPool::Remove (assets::HAsset /*Owner*/) {}
void CGpuGeometryPool::CancelReplacement (assets::HAsset /*Owner*/) {}
assets::SGeometryPoolSlotState CGpuGeometryPool::GetSlotState (assets::HAsset /*Owner*/) const { return {}; }
assets::SGeometryPoolStats CGpuGeometryPool::GetStats () const { return {}; }

void CGpuGeometryPool::AddGpuUse (assets::HAsset /*Mesh*/) {}
void CGpuGeometryPool::RemoveGpuUse (assets::HAsset /*Mesh*/) {}
const SGeometryBuffers* CGpuGeometryPool::GetBuffers (assets::HAsset /*Mesh*/) const { return nullptr; }
const SBlasEntry* CGpuGeometryPool::EnsureBlas (assets::HAsset /*Model*/, const SBlasInputs& /*Inputs*/, CRenderContext& /*Render*/) { return nullptr; }
void CGpuGeometryPool::ReleaseBlas (assets::HAsset /*Model*/) {}
void CGpuGeometryPool::UpdateCompaction (CRenderContext& /*Render*/) {}
uint32 CGpuGeometryPool::TakePublishedCount () { return 0u; }
bool CGpuGeometryPool::DrainForDetach (double /*TimeoutSeconds*/) { return true; }
void CGpuGeometryPool::ReleaseAll () {}

#if FRT_WITH_DEV_TOOLS
bool CGpuGeometryPool::ReadBack (assets::HAsset /*Mesh*/, EGeometryStream /*Stream*/, std::vector<uint8>& Out)
{
	Out.clear();
	return false;
}

void CGpuGeometryPool::SetReportTimeoutForTest (double /*Seconds*/) {}
#endif
}
