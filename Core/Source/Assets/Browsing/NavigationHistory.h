#pragma once

#include <functional>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Browsing/AssetSelection.h"
#include "Containers/String.h"


#if FRT_WITH_DEV_TOOLS
namespace frt::assets
{
// How many places a panel can go back to at most: the oldest go first.
inline constexpr uint32 kMaxNavigationPlaces = 64u;


// Where a panel was. A panel that shows one thing at a time (the inspector, the reference viewer) has only that.
struct NavigationPlace_D
{
	FString Folder;             // the browser's, by its mount path; empty: above all mounts
	FString Query;              // what was searched there
	SelectionEntry_D Focused;   // what was shown, or had the focus in the folder

	[[nodiscard]] bool operator== (const NavigationPlace_D&) const = default;
};


/**
 * Where a panel was, for its buttons [<] and [>]: back and forward go through the places as in a web browser. One whose asset
 * or folder is gone is stepped over, and it is there again once an undo brings the thing back.
 *
 * Main thread only.
 */
class FRT_CORE_API NavigationHistory_T
{
public:
	// Whether what the place names is still there. It is asked of the places on the way, which are few.
	using Exists_T = std::function<bool(const NavigationPlace_D& Place)>;

	// The panel went somewhere by itself: what [>] led to is forgotten. The place where it already is changes nothing.
	void Visit (NavigationPlace_D Place);
	// What changed at the place where the panel is and is no step of its own, such as the focused tile.
	void Amend (NavigationPlace_D Place);
	// Null: nowhere yet.
	[[nodiscard]] const NavigationPlace_D* GetCurrent () const noexcept;
	[[nodiscard]] bool CanGoBack (const Exists_T& Exists) const;
	[[nodiscard]] bool CanGoForward (const Exists_T& Exists) const;
	// The place that the panel shall show now; null, and nothing changed: there is none.
	const NavigationPlace_D* GoBack (const Exists_T& Exists);
	const NavigationPlace_D* GoForward (const Exists_T& Exists);

private:
	// The next place in that direction that is there; Places.size(): none.
	[[nodiscard]] size_t FindStep (bool bForward, const Exists_T& Exists) const;
	const NavigationPlace_D* Go (bool bForward, const Exists_T& Exists);

	std::vector<NavigationPlace_D> Places;   // the oldest first
	size_t Current = 0u;                     // into Places
};
}
#endif
