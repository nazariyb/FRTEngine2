#pragma once

#include "Core.h"
#include "Assets/Meta/Migrations.h"


/**
 * `migrate documents`, part `documents.input` (design §14.4, §14.8): a root's version 1 input files become documents, the
 * actions first, then the maps, in one journalled op.
 * - `X.frtinputaction` and `X.frtinputmap` move with their metas to `X.frt` and `X.frt.meta` (the same GUID, the old mount
 *   path appended to FormerPaths) and take the canonical frt.InputAction or frt.InputActionMap document; the `path` hints
 *   of the references to them, in every document of the root, name the new path.
 * - An action's name is its file's stem, whatever its `action:` line says; a map's entry is keyed by the name the map writes.
 *   An entry references the action at the path Input.Legacy gives the name (MakeActionMountPath), found through the registry
 *   and so also where an earlier run moved it. The old code never opened that file: where there is none the run makes it,
 *   with the entry's kind and the GUID `migrate metas` would give it, in the folder that is there however the map spells it.
 *   The first map by path decides the kind of one that several maps name.
 * - The map's kind is what counted, so an entry whose kind is not its action's gets a KindOverride.
 * Each document is parsed and read back, and compared with what was read of the old file, before anything is written; a
 * difference aborts the root. It refuses a file without a meta, one whose GUID another asset has too, one with a line it cannot
 * tell the meaning of, one whose `.frt` exists already, is another legacy file's too or would be no document under the
 * project's rules, and a map with an empty or repeated action name (the document's key) or an action it cannot settle: one that
 * is no input action, or that has no file and a name none can be made for, or none that a scan would read. What it leaves out,
 * makes or changes is reported line by line, what it leaves out before the op. --dry-run writes nothing and prints the same
 * plan; a second run finds nothing.
 */
namespace frt::assets
{
[[nodiscard]] FRT_CORE_API SMigrateResult MigrateDocumentsInput (const SMigrateContext& Context);
}
