#pragma once

#include "Core.h"
#include "Assets/Meta/Migrations.h"


/**
 * The two material migrations (AssetManager-Design §14.1, §14.8; M7 decisions 15-18, 36; piece D7), each a step of the
 * migrate table (Migrations.h: material-refs' SMigrationStep::Run, documents.material's SMigrationPart::Run) run per
 * repository root, dev only:
 * - `migrate material-refs` (decision 17): every `.frtmat.yml` not yet at v4 rewritten as decision 16's state between the
 *   two migrations (the legacy header `version: 4` and `name:`, then the canonical v4 body with `$asset` references),
 *   after LegacyMaterialReader's read and ConvertLegacyMaterialTree's (the registry's path index as resolver) agree, field
 *   by field through DiffMaterialFields, over SMaterial{}'s record and every default the `--material-uses` recordings name
 *   for the material (CMaterialMigrationCompare, MaterialMigrationCompare.h, on the migrations' record SMaterialFields);
 *   any difference aborts before anything is written. Records `material-refs`.
 * - `migrate documents`, part `documents.material` (decision 18): each `X.frtmat.yml` and its meta renamed to `X.frt` and
 *   `X.frt.meta` in one journalled IVcsProvider::Move (same GUID, the old mount path appended to FormerPaths), the
 *   canonical `.frt` written after it in the same journal, the Material.Legacy read of the old bytes compared with the
 *   Document read of the new ones first, then the path hints of references to renamed materials refreshed. Records
 *   `documents.material`.
 * Both refuse a file with comments and print what a person must settle; --dry-run writes nothing and prints the plan and
 * the comparison; a second run changes nothing.
 */
namespace frt::assets
{
[[nodiscard]] FRT_CORE_API SMigrateResult MigrateMaterialRefs (const SMigrateContext& Context);
[[nodiscard]] FRT_CORE_API SMigrateResult MigrateDocumentsMaterial (const SMigrateContext& Context);
}
