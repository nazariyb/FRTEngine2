#pragma once

#include <span>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Archive.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Reflect/DataTree.h"
#include "Reflect/ReflectedAccess.h"
#include "Reflect/TypeDesc.h"


/**
 * DrawReflectedObject (design §12.3; M6 decision 45; piece J6): an inspector for any reflected value, drawn from an
 * IReflectedAccess (Reflect/ReflectedAccess.h) - the editor's document accessor (assets::CDocumentAccess, editable) or a
 * typed instance (reflect::CTypedInstanceAccess, the Loaded assets window's payloads, read-only) - in ImGui, wherever ImGui
 * is compiled (Headless builds declare it and define nothing). It reads field metadata (SFieldMeta: display names,
 * tooltips, units, categories, ranges, UI hints) only where editor data is compiled (FRT_WITH_EDITOR_DATA).
 *
 * What it draws, one row per field (label | value), in descriptor order, a struct's fields grouped by category (fields
 * without one first, each category a header):
 * - bool (a checkbox), integers and floats (drags; sliders where UiMin and UiMax are set; Min/Max clamp), enums (a combo
 *   by name), flags (a list of checkboxes), strings (a text box; multi-line under meta::Multiline), the custom value types
 *   (frt.Color a colour editor, frt.Vector2f/3f drags, frt.Transform three rows of drags, frt.Guid a text box);
 * - nested structs as tree nodes, plain arrays (add, remove, move up and down), keyed arrays and string maps (entries
 *   labelled by their key, add with the key checked: not empty, no '.', not there already), optionals (a checkbox that sets
 *   or clears the value);
 * - references and row references shown as their target's path and type, edited by typing a mount path (with an optional
 *   `#label`), `Alias:Name` or `DataTable:T#Row`, resolved through SReflectedObjectOptions::References, an error shown
 *   inline;
 * - the override marker (a dot and a bold label: the source holds the key itself), Reset (the field's own key deleted, so
 *   it inherits again), the effective value greyed where the source holds none, the value's `$note` as a text box, and the
 *   record's problems under the field their FieldPath names (the others above the fields). `$`-keys at any depth are kept
 *   and never drawn as fields.
 *
 * Every change is one RequestEdit (SReflectedEdit) of the accessor: a drag, a slider or a text box makes one edit when it
 * is released after a change (the value it shows meanwhile is the widget's own), a checkbox, combo or button one per
 * click. A document accessor queues it for the frame start, so nothing changes under this frame's drawing; a read-only
 * accessor draws every value and edits nothing. Main thread, inside an ImGui window.
 */
namespace frt::ui
{
/**
 * How typed text becomes a reference (the editor: through the asset registry's view, the §4.4 text forms) and how one is
 * shown. Main thread.
 */
class IReferenceTextResolver
{
public:
	virtual ~IReferenceTextResolver () = default;
	// Text as the reference it names, of type Target (a row of a table of row type Target when bRow); false with OutError
	// ("nothing is at ...", "... is a X, not a Y") otherwise.
	virtual bool Resolve (
		FStringView Text,
		reflect::TypeId Target,
		bool bRow,
		assets::SArchiveRef& Out,
		FString& OutError) const = 0;

	// Ref's target as a person reads it, its current mount path ("#Row" for a row); empty: the path hint Ref holds is shown.
	[[nodiscard]] virtual FString Describe (const assets::SArchiveRef& Ref) const
	{
		(void)Ref;
		return {};
	}
};


struct SReflectedObjectOptions
{
	// Null: references are shown, never edited.
	const IReferenceTextResolver* References = nullptr;
	// The record's problems: each under the field its FieldPath names (after ProblemPathPrefix is taken off: "Rows.Rifle."
	// for a row), the rest above the fields.
	std::span<const SDiagnostic> Problems;
	FStringView ProblemPathPrefix;
	// The root's `$note` as a text box (when the accessor reads one, or can edit).
	bool bShowNote = true;
	// Nested structs, lists and maps start open (a read-only view of a payload; a test that draws every row).
	bool bDefaultOpen = false;
};


FRT_CORE_API void DrawReflectedObject (reflect::IReflectedAccess& Access, const SReflectedObjectOptions& Options = {});

// A value as one line (scalars as their text, `~` for null, maps and sequences in flow form, cut at about 200 bytes): what a
// summary or a tooltip shows of a value the inspector draws no widget for.
[[nodiscard]] FRT_CORE_API FString FormatReflectedValue (reflect::HDataNode Value);
}
