#pragma once

#include <functional>

#include "imgui.h"

#include "Core.h"
#include "CoreTypes.h"
#include "UI/ReflectedObjectWidgets.h"


namespace frt::assets
{
class CRegistryView;
class VcsStatusTable_T;
struct EditorAssetState_D;
struct SAssetId;
}


namespace frt::ui
{
// What a reference cell works with beside the reference: the editor's, and empty where there is none.
struct ReferenceCellHost_H
{
	const assets::CRegistryView* View = nullptr;                             // the names, and what can be picked
	assets::EditorAssetState_D* State = nullptr;                             // the assets that were picked last
	std::function<ImTextureID(const assets::SAssetId& Asset)> FindPicture;   // ImTextureID_Invalid: not there yet
	std::function<void(const assets::SAssetId& Asset)> ShowTarget;           // goes to where the cell points
	std::function<void(const assets::SAssetId& Asset)> ShowInBrowser;        // the picker's Ctrl+Enter; null: it has none
	// Whose fields these are, where the ids do not say it: a text that names nothing stays in its field, and another object
	// drawn in the same place does not show it.
	FString Object;
	bool bScanning = false;                                // the view does not know every asset yet: what is missing in it is not called gone
	const assets::VcsStatusTable_T* VcsStatus = nullptr;   // for the picker
};


/**
 * The cell of a reference, the same in the inspector and in tables: IReferenceTextResolver::DrawCell for an editor.
 *
 * With a view (dev builds) it is one line, the picture, the name and the type of the target. A click opens the picker
 * (AssetPicker_T), the arrow goes to the target and the cross clears it. An asset can be dropped on it, and Ctrl+C and Ctrl+V
 * copy and paste a reference (assets::MakeReferenceText); what the field does not take changes nothing and says why. A target
 * that is gone stands in red with the path it had, with "Locate", which opens the picker at what may have become of it, and
 * "Clear". Ctrl+click turns the line into the field for a typed name.
 *
 * Without a view what the reference names stands as text, and that field below it.
 *
 * The field takes a name as References reads it (a mount path with an optional "#label", "Alias:Name" or "DataTable:T#Row";
 * "None", "~" or nothing: null). Enter takes it, and so does leaving the field, but for an empty one; Esc does not. A text that
 * names nothing, or what the field does not take, stays, with what is wrong with it under the field.
 */
[[nodiscard]] FRT_CORE_API bool DrawReferenceCell (
	const IReferenceTextResolver& References,
	const ReferenceCellHost_H& Host,
	const ReferenceCell_D& Cell,
	assets::SArchiveRef& Out);
}
