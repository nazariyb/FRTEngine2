#pragma once

#include "Core.h"
#include "Graphics/Render/RenderView.h"

#if FRT_WITH_DEV_TOOLS
#include "Functional/UniqueFunction.h"
#endif


namespace frt
{
class CEntity;
class CWorldScene;
}

namespace frt::graphics
{
class CCamera;
class CGpuScene;
struct SSceneInstance;

struct SRenderExtractOptions
{
	bool bShowPortalMeshes = false;   // portal visualisation quads (camera rays only)
};

/**
 * Gives every legacy entity with a portal (Comp_Portal, enabled or not) and a render model whose model is null its portal's
 * visualisation quad (asset-manager M9b decision 23): a transient model of mesh::BuildPortalQuad(Edge1, Edge2, Normal),
 * SRenderModel::FromMesh's, Ready on return. An entity that already has a model keeps it, so a second call makes nothing.
 * The hosts call it inside the "BuildWorld" loading phase, right after the game's BuildWorld (the editor's BuildEditWorld,
 * the Launcher's buildGame; a module reload's BuildWorld too), so extraction makes nothing. Main thread, while an asset
 * stage runs (FromMesh gives a null handle when none does). A portal added after BuildWorld - by gameplay, an editor edit
 * or an ECS Comp_Portal, which never had one - has no quad until the next call; only the debug visualisation shows it.
 */
FRT_CORE_API void BuildPortalMeshes (CWorldScene& World);

/**
 * Whether ExtractRenderScene makes the legacy entity Entity an instance under Options (M9b decision 24): its model is Ready
 * (M9a decision 36: a placeholder never becomes a draw or a TLAS instance) and, for an entity with a portal, the portal is
 * enabled and Options.bShowPortalMeshes is set - its RenderModel->bVisible is not read - else its RenderModel->bVisible is
 * set. The one rule: extraction reads it, and so may a check that predicts what extraction draws. Reads only.
 */
[[nodiscard]] FRT_CORE_API bool IsLegacyInstance (const CEntity& Entity, const SRenderExtractOptions& Options);

/**
 * Describes one world to the renderer for this frame: every drawable instance (legacy entity
 * list and ECS), lights, sky portals and the sky. Immediate mode - the GPU scene is rebuilt from
 * this every frame and diffs it against the last one itself - so the renderer never holds a
 * reference to a world, and which world is shown (the edit world, a play copy) is simply the one
 * extracted. Call once per frame, after the world's update, before CRenderer::PrepareScene.
 *
 * Reads only (M9b decisions 24, 25): the world is const, and the ECS is read through const views, which create no pool.
 * A legacy entity is an instance when IsLegacyInstance says so: its model is Ready (M9a decision 36) and, for an entity
 * with a portal, the portal is enabled and Options.bShowPortalMeshes is set - its RenderModel->bVisible is not read - else
 * its RenderModel->bVisible is set. No transient may be registered inside it (an assets::SNoTransientScope, dev builds), and in
 * dev builds with assertions a digest of the world - the legacy entity count; per entity its render model and portal, the
 * model's handle, bVisible and bEnabled; the ECS pools, their sizes and last entities, and the versions of the pools
 * extraction reads - is asserted equal before and after. STransform's mutable matrix scratch, recomputed from its TRS on every read, is no state
 * and not in the digest (a known limit for any later extraction off the main thread). Main thread.
 */
FRT_CORE_API void ExtractRenderScene (const CWorldScene& World, const SRenderExtractOptions& Options, CGpuScene& Scene);

// A camera as the renderer consumes it (render space, with its projection parameters).
FRT_CORE_API SCameraView MakeCameraView (const CCamera& Camera);

#if FRT_WITH_DEV_TOOLS
namespace detail
{
/**
 * ExtractRenderScene's test seams (M9b decision 25 (d); dev builds, main thread; engine-only, not module ABI). The hook is
 * called inside the extraction's SNoTransientScope, after its body and before its second world digest, with the world it
 * reads: a test's way to write that world - or register a transient - where extraction runs, and see the assert fire. The
 * observer is given every instance extraction adds to the scene, in order. An empty function clears either; a test clears
 * what it set.
 */
FRT_CORE_API void SetExtractionTestHook (TUniqueFunction<void (CWorldScene&)> Hook);
FRT_CORE_API void SetExtractionInstanceObserver (TUniqueFunction<void (const SSceneInstance&)> Observer);
}
#endif
}
