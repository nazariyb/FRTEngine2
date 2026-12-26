#pragma once

#include <functional>

#include "imgui.h"

#include "Core.h"
#include "CoreTypes.h"
#include "UI/ReflectedObjectWidgets.h"


namespace frt::assets
{
class CRegistryView;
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
	// Whose fields these are, where the ids do not say it: a text that names nothing stays in its field, and another object
	// drawn in the same place does not show it.
	FString Object;
};


/**
 * The cell of a reference, the same in the inspector and in tables: IReferenceTextResolver::DrawCell for an editor. What the
 * reference names stands as text, and below it is a field for another one, typed as References reads it (a mount path with an
 * optional "#label", "Alias:Name" or "DataTable:T#Row"; "None", "~" or nothing: null). Enter takes it, and so does leaving the
 * field, but for an empty one; Esc does not. A text that names nothing stays, with what is wrong with it under the field.
 */
[[nodiscard]] FRT_CORE_API bool DrawReferenceCell (
	const IReferenceTextResolver& References,
	const ReferenceCellHost_H& Host,
	const ReferenceCell_D& Cell,
	assets::SArchiveRef& Out);
}
