#pragma once

#include <optional>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Browsing/AssetSelection.h"
#include "Containers/String.h"
#include "Containers/StringView.h"


/**
 * The name of a file or a folder, typed where it stands in a list of them. Dev builds only; in Headless builds, which have no
 * ImGui, nothing here is defined.
 */
#if FRT_WITH_DEV_TOOLS
namespace frt::assets
{
class CRegistryView;
}


namespace frt::ui
{
// What gets a name.
struct NameEdit_D
{
	assets::SelectionEntry_D Entry;   // it has one already; empty: a file or folder that is not there yet
	FString Path;                     // of what is there: its mount path
	FString Folder;                   // where it is, or will be
	FString Stem;                     // what is typed
	FString Extension;                // stays, and is shown behind the field
	FString Alias;                    // of what is found by its name (assets::FindNameAlias)
	bool bFolder = false;
	bool bInTree = false;   // the folder tree has the field, and not the list
	bool bInWay = false;    // or the row with the way to the folder
	// ---- of a new file ----
	FString DocumentType;
	FString RowType;

	[[nodiscard]] bool IsNew () const noexcept { return Path.IsEmpty(); }
	[[nodiscard]] bool IsInList () const noexcept { return !bInTree && !bInWay; }
	[[nodiscard]] FString GetName () const { return Stem + Extension; }
};


// Below the last item, in red: why its text cannot be. Not at the mouse, which has nothing to do with it.
void DrawReasonBelow (const FString& Reason);


/**
 * The field. Each keystroke is checked: a name that cannot be is red, with the reason, and Enter does nothing. Enter gives the
 * name, and Esc or a click elsewhere takes it back. Whoever has the list draws the field at the place of the name in every
 * frame while IsOpen. Main thread.
 */
class FRT_CORE_API NameField_T
{
public:
	void Open (NameEdit_D NewEdit);
	void Close () noexcept;
	// What it is for is at Path now; of a new file or folder: the folder where it will be. What was typed stays.
	void MoveTo (FStringView Path);
	[[nodiscard]] bool IsOpen () const noexcept { return Edit.has_value(); }
	// Null: it is not open.
	[[nodiscard]] const NameEdit_D* GetEdit () const noexcept { return Edit ? &*Edit : nullptr; }
	// Whether it is for Entry, which is there already.
	[[nodiscard]] bool IsFor (const assets::SelectionEntry_D& Entry) const noexcept;
	// At the cursor, Width pixels wide. What was accepted with Enter, once; the field is closed then, as after Esc.
	std::optional<NameEdit_D> Draw (const assets::CRegistryView& View, float Width);
	// Before and behind everything that may draw it: a field that nobody draws any more is closed, also when the whole browser
	// was behind another tab for a while.
	void BeginFrame ();
	void EndFrame ();
	// Whether it is open and was drawn in the last frame; within a frame: in the one before it, or in this one already.
	[[nodiscard]] bool IsDrawn () const noexcept;
	// Why the name that is typed cannot be; empty: it can.
	[[nodiscard]] const FString& GetRefusal () const noexcept { return Refusal; }

private:
	std::optional<NameEdit_D> Edit;
	FString Refusal;
	bool bFocus = false;    // it takes the keyboard when it is drawn next
	bool bActive = false;   // it has it
	int DrawnFrame = -1;
	uint32 UndrawnFrames = 0u;
};
}
#endif
