#pragma once

#include <filesystem>
#include <optional>
#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Functional/FunctionRef.h"
#include "Graphics/Render/MaterialFields.h"
#include "Reflect/DataTree.h"


/**
 * The material migrations' compare (AssetManager-Design §14.1, §14.3, §14.8; M7 decision 36; M9a decision 61): how a
 * migration holds the old read of a material against the new one, field by field, over every default its callers pass -
 * the defaults (SMaterial{}'s record and the recordings'), the read of a material document or of a built material's data
 * as the Material builder and the material asset type read it, the texture fields as the mount paths of the files they open, and the
 * per-default compare through DiffMaterialFields. Lifted from `material-refs`' and `documents`' CMaterialMigration (M7's
 * MigrateMaterials.cpp) unchanged, so that `model-materials` (M9a's T9) compares through the same code: no migration
 * holds a second compare. Everything here works on the migrations' record, SMaterialFields (MaterialFields.h), never on
 * the payload.
 *
 * Dev only (FRT_WITH_DEV_TOOLS), as the migrations, DiffMaterialFields and the recordings' reader are. Main thread.
 */
#if FRT_WITH_DEV_TOOLS
namespace frt::graphics
{
struct SMaterialData;
struct SMaterialUse;
}


namespace frt::assets
{
struct SMigrateContext;


// One default a migration compares over, and how its output names it.
struct SMaterialCompareDefault
{
	graphics::SMaterialFields Fields;
	FString Label;   // "SMaterial{}", or "the default recorded for <path> <caller> (<hash>)"
};


/**
 * How the two reads of one material compared over its defaults (CMaterialMigrationCompare::Compare). A difference aborts
 * the migrating root; a read that fails leaves nothing to compare, so a migration refuses that file alone.
 */
struct SMaterialComparison
{
	uint32 Compared = 0u;                // the defaults both reads agreed over
	std::optional<FString> Difference;   // what differs, naming the default
	std::optional<SDiagnostic> Failed;   // the read that failed: its field, line and message
	bool bOldReadFailed = false;         // ... and it was the old one
};


// One read of a material over Default into Out; false, with Error (its field, line and message), when it fails.
using FMaterialFieldsRead =
	TFunctionRef<bool(const graphics::SMaterialFields& Default, graphics::SMaterialFields& Out, SDiagnostic& Error)>;


/**
 * The compare over one migrating root: the run's registry (its live view, read at every call, so a rescan between calls is
 * seen) and mount table, from Context (both set: asserted at each use).
 */
class FRT_CORE_API CMaterialMigrationCompare
{
public:
	explicit CMaterialMigrationCompare (const SMigrateContext& InContext);

	/**
	 * The read the Material builder and the asset type make of a document tree, over Default (SMaterial{} at run time):
	 * ReadEffective onto SMaterialData and the present mask of Root's keys (Subject MountPath), then ReadMaterialData.
	 * False with Error (the walk's first error: its field, line and message) when the tree does not read as frt.Material.
	 */
	bool ReadDocument (
		reflect::HDataNode Root,
		FStringView MountPath,
		const std::filesystem::path& File,
		const graphics::SMaterialFields& Default,
		graphics::SMaterialFields& Out,
		SDiagnostic& Error) const;

	/**
	 * A material's data and present mask over Default, by the asset type's rule (the migrations' ApplyMaterialData: a
	 * decided texture field empty since M8 decision 11, the base colour flag set when its id has a record in the live
	 * view), every default string as a mount path (CompareTextures, against File's folder), then each decided texture field
	 * as the mount path of the file its record names (DecidedTextureMountPath): what M7's decision 36 compares, the
	 * textures "as resolved files written as mount paths".
	 */
	void ReadMaterialData (
		const graphics::SMaterialData& Data,
		uint64 Mask,
		const std::filesystem::path& File,
		const graphics::SMaterialFields& Default,
		graphics::SMaterialFields& Out) const;

	/**
	 * A decided texture as the file its record names, written as a mount path: the record of Id in the live view (a
	 * sub-entry's: its file's, as raw-copied kinds copy files), its mount path as the registry spells it; empty for a null
	 * reference or an id the view does not hold - what the runtime's decided file was before M8 (decision 11), after
	 * CompareTextures.
	 */
	[[nodiscard]] FString DecidedTextureMountPath (SAssetId64 Id) const;

	/**
	 * Fields' texture strings as the files the legacy runtime opened, written as mount paths: a relative string against
	 * the folder of File (the material's file; ResolveLegacyTexturePath), then the mount table; a file in another case than
	 * the registry spells it takes the registry's spelling (the same file on a case-insensitive mount), never a former
	 * path's target (the legacy runtime opened the path it was given). A file outside every mount stays its absolute
	 * generic path.
	 *
	 * Fields holds strings the legacy runtime was given (a caller's, a recording's, a legacy file's), resolved once here: a
	 * mount path is no such string. `/Project/x.png` is rooted but not absolute on Windows, so it would resolve against
	 * File's drive (`P:/Project/x.png`, the file the legacy runtime would have opened) and compare as that file, not as
	 * the mount path. A record whose texture fields are already mount paths (DecidedTextureMountPath's, or a v10
	 * ToMaterialFields') is compared as it is, without this step; and since ReadMaterialData resolves Default's strings
	 * here, a default passed to it or to Compare holds unresolved strings (MakeRecordedDefault's, SMaterial{}'s).
	 */
	void CompareTextures (graphics::SMaterialFields& Fields, const std::filesystem::path& File) const;

	/**
	 * SMaterial{}'s record (labelled "SMaterial{}", the default every standalone call of the templates passes) and the
	 * default each of Uses recorded (MakeRecordedDefault), in Uses' order, labelled by its material path, caller and hash.
	 */
	[[nodiscard]] static std::vector<SMaterialCompareDefault> GetDefaults (
		std::span<const graphics::SMaterialUse> Uses);

	/**
	 * Both reads over each of Defaults in order, compared with DiffMaterialFields: Compared counts the defaults they agree
	 * over, Difference names the first that differs ("over <label>: <field and values>"), and Failed holds a read that
	 * fails, which leaves nothing to compare (the old read first, then the new one, per default).
	 */
	[[nodiscard]] static SMaterialComparison Compare (
		std::span<const SMaterialCompareDefault> Defaults,
		FMaterialFieldsRead ReadOld,
		FMaterialFieldsRead ReadNew);

private:
	const SMigrateContext& Context;
};
}
#endif
