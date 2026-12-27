#pragma once

#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/String.h"
#include "Containers/StringView.h"


/**
 * The field in which a user searches assets, in the syntax of AssetQuery.h. Dev builds only; in Headless builds, which have no
 * ImGui, nothing here is defined.
 */
#if FRT_WITH_DEV_TOOLS
namespace frt::assets
{
class CRegistryView;
}


namespace frt::ui
{
// Where a part of a query stands in its text, in bytes: a term, or with "or" between the terms one of the alternatives, and
// beside those what applies to the whole query (rows, order:, limit:).
struct QueryChip_D
{
	uint32 Begin = 0u;
	uint32 End = 0u;

	[[nodiscard]] bool operator== (const QueryChip_D&) const = default;
};


// The parts of a text that parses, in order; none of one that does not.
[[nodiscard]] FRT_CORE_API std::vector<QueryChip_D> FindQueryChips (FStringView Text);
// Text without that part, and without the "or" that joined it. What applies to the whole query goes only by itself.
[[nodiscard]] FRT_CORE_API FString RemoveQueryChip (FStringView Text, const QueryChip_D& Chip);
// Text that matches what matched it and Term too.
[[nodiscard]] FRT_CORE_API FString AddQueryTerm (FStringView Text, FStringView Term);


// What a query bar works with beside its text.
struct QueryBarHost_H
{
	const assets::CRegistryView* View = nullptr;   // whose types and labels the menus offer; null: there are no menus
	const char* Hint = "search or query";
	FStringView Error;              // of the last run, which knows the names in the query (CDataView::GetError)
	bool bEscapeClears = true;      // Esc clears the text, and only a second one leaves the field
	bool bTakesMoves = false;       // Up, Down, PageUp and PageDown are the caller's, and the field keeps the focus
	bool bVersionControl = false;   // a "VCS" menu
};


// What the user did in the field in this frame.
struct QueryBarInput_D
{
	bool bChanged = false;   // the text is another one
	bool bEnter = false;
	bool bDown = false;   // Down without bTakesMoves: to the first result, as Enter
	int32 Lines = 0;      // with bTakesMoves: how many lines to go, down or (negative) up
	int32 Pages = 0;      // and how many pages
};


/**
 * One text field, whose text is the whole truth; under it the parts of the text, each with a button that takes it out, and
 * menus that add one. A text that does not parse colours the field and says why; what was found last stays (CDataView).
 *
 * What a user does with the results is up to whoever draws it. Main thread.
 */
class FRT_CORE_API QueryBar_T
{
public:
	[[nodiscard]] const FString& GetText () const noexcept { return Text; }
	void SetText (FString NewText);
	// The field takes the keyboard when it is drawn next, all of its text selected.
	void Focus () noexcept { bFocus = true; }
	// What is wrong with the text by itself; empty: nothing.
	[[nodiscard]] const FString& GetParseError () const noexcept { return ParseError; }

	// The field at the cursor, Width pixels wide with its menu button.
	QueryBarInput_D DrawField (const QueryBarHost_H& Host, float Width);
	// Below it, over the whole width: the message of an error, and the parts of the text. Whether the text was changed.
	bool DrawChips (const QueryBarHost_H& Host);
	// Of the last frame: whether the field had the keyboard.
	[[nodiscard]] bool IsFieldActive () const noexcept { return bActive; }

private:
	struct MenuTerm_D
	{
		FString Label;
		FString Term;
	};


	void Reparse ();
	// Each of the menus: Name and its terms.
	bool DrawMenus (const QueryBarHost_H& Host);
	bool DrawTerms (const std::vector<MenuTerm_D>& Terms, const char* Nothing);
	void ReadTerms (const assets::CRegistryView& View);

	FString Text;
	FString ParseError;
	std::vector<QueryChip_D> Chips;
	bool bFocus = false;
	bool bReload = false;   // the text was changed from outside while ImGui holds its own copy
	bool bActive = false;
	// What the menus offer, read from the view when one opens.
	std::vector<MenuTerm_D> Types;
	std::vector<MenuTerm_D> Labels;
	int ReadFrame = -1;
};
}
#endif
