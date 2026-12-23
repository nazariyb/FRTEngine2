#pragma once

#include "Assets/Runtime/LoadPipeline.h"


// What the manager's transients (Transients.cpp) share with its module barrier (Unbound.cpp). Internal to the manager.
namespace frt::assets
{
/**
 * M9b decision 19's held test: a transient is held while it has a public or an in-flight ref, or a private ref from a held
 * transient that imports it (TransientHolders, whose private refs are its Deps' while bPrivateRefsHeld: a payload's handles
 * are weak, so these are the only refs one transient holds on another). One whose every count is zero, or whose holders are
 * all doomed, is doomed itself: the next Pump's step 1 frees it, so nothing may share it. The walk goes up through the
 * holders without recursion and expands each transient once (one two paths reach), so it ends for a chain of any length:
 * imports register before their holders. A holder freed since is a stale handle LoadOf answers null for. FromMesh needs one
 * level (a mesh or a default material, held by its model), which allocates nothing.
 */
[[nodiscard]] bool IsHeldTransient (const CStreamableManager::SImpl& Impl, HAsset Slot);
}
