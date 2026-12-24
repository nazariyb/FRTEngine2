#pragma once

#include <optional>
#include <vector>

#include "CoreTypes.h"
#include "Assets/Pipeline/Importers/ImporterUtils.h"
#include "Containers/String.h"
#include "Input/InputActionData.h"
#include "Reflect/DataTree.h"


/**
 * Version 1 of the input files (design §14.4): `.frtinputaction`, an action's kind, and `.frtinputmap`, the actions a map
 * has with the controls of each. Both are `key: value` lines, not YAML (a map repeats `action:` and `bind:`), which the
 * Input.Legacy importer indexes and `migrate documents` turns into frt.InputAction and frt.InputActionMap documents
 * (Meta/MigrateInput.h). Everything here reads a line as input::CInputActionMap::LoadFromFile and
 * LoadInputActionDefinition do: what those skip counts for nothing. Internal to Core.
 */
namespace frt::assets::importers
{
inline constexpr FStringLiteral LegacyInputActionExtension = ".frtinputaction";
inline constexpr FStringLiteral LegacyInputMapExtension = ".frtinputmap";

[[nodiscard]] bool IsLegacyInputActionPath (FStringView MountPath) noexcept;
[[nodiscard]] bool IsLegacyInputMapPath (FStringView MountPath) noexcept;

/**
 * The action file an input map's action name loads: the Input folder of the map's own mount joined with the name (which may
 * hold folders), plus ".frtinputaction" when the name's last segment has no extension (std::filesystem's has_extension: a
 * dot that is not the first character). nullopt, with OutProblem, for a name that leaves the mount or is no relative path.
 */
[[nodiscard]] std::optional<FString> MakeActionMountPath (FStringView MapMountPath, FStringView Name, EReferenceProblem& OutProblem);

/**
 * An input map as a tree: `version` (its last value), then `actions`, a sequence with one map per `action:` line in file
 * order - `action` (the name), `type` (the last `type:` after it, when there is one) and `bind`, a sequence of its `bind:`
 * values. Lines before the first action other than `version` are ignored.
 */
[[nodiscard]] reflect::CDataTree ReadInputMapTree (FStringView Text);

// A line that counts for nothing, or for less than it says.
struct SLegacyInputNote
{
	uint32 Line = 0u;
	FString Text;                  // a sentence without its full stop
	bool bUnreadable = false;      // the line means something the reader cannot tell: it must not be dropped silently
	bool bUnknownKind = false;     // a `type:` that is neither Button nor Axis
};

struct SLegacyInputAction
{
	std::optional<FString> Name;   // what `action:` says; the runtime goes by the file's name
	uint32 NameLine = 0u;
	input::EInputActionKind Kind = input::EInputActionKind::Button;
	std::vector<SLegacyInputNote> Notes;
};

struct SLegacyInputMap
{
	struct SAction
	{
		FString Name;
		uint32 Line = 0u;
		input::EInputActionKind Kind = input::EInputActionKind::Button;
		// Each `bind:` line that is a binding, as written; one with an option that counts for nothing as FormatInputBinding
		// writes it without.
		std::vector<FString> Bindings;
	};
	std::vector<SAction> Actions;  // in file order, repeated and empty names included
	std::vector<SLegacyInputNote> Notes;
};

// Notes: every comment but the engine writer's own ("# FRT input ..."), every line with a key the format does not have, and
// every one that cannot be read (bUnreadable). In line order.
[[nodiscard]] SLegacyInputAction ReadLegacyInputAction (FStringView Text);
[[nodiscard]] SLegacyInputMap ReadLegacyInputMap (FStringView Text);
}
