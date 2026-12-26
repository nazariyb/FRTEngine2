#pragma once

#include "CoreTypes.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Diagnostics/Diagnostics.h"
#include "Functional/FunctionRef.h"
#include "Reflect/DataTree.h"


/**
 * Input.ActionKinds, a cross-asset check of `assets validate` (design §6.8 layer 3, §14.4): an input map's KindOverride, each
 * a DATA010 warning on the map that names the entry and says whether it differs from the kind its action has or only repeats
 * it. An override is legal (one map may want another kind) but rarely meant: the form to copy is a kind in the action alone.
 *
 * It is no IDataValidator: those read a view's tags through a frozen table, and which entry of a map holds an override is in
 * no tag. So the caller reads the document and passes its tree.
 */
namespace frt::assets
{
class CRegistryView;

inline constexpr FStringLiteral InputActionKindsValidator = "Input.ActionKinds";

/**
 * Hands Sink a result per override of the map Record of View, whose document's tree is Document: Subject the map's mount
 * path, FieldPath "Actions.<name>.KindOverride", Line and Column in the document. An entry whose action the view does not
 * resolve (REF001) has no kind to compare and gives none.
 */
void ValidateInputActionKinds (
	const CRegistryView& View,
	SRecordId Record,
	const reflect::CDataTree& Document,
	TFunctionRef<void(const SDiagnostic&)> Sink);
}
