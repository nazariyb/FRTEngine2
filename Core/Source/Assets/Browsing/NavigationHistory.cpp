#include "Assets/Browsing/NavigationHistory.h"

#include <utility>


#if FRT_WITH_DEV_TOOLS
namespace frt::assets
{
void NavigationHistory_T::Visit (NavigationPlace_D Place)
{
	if (!Places.empty())
	{
		if (Places[Current] == Place)
		{
			return;
		}
		Places.resize(Current + 1u);
	}
	if (Places.size() == kMaxNavigationPlaces)
	{
		Places.erase(Places.begin());
	}
	Places.push_back(std::move(Place));
	Current = Places.size() - 1u;
}

void NavigationHistory_T::Amend (NavigationPlace_D Place)
{
	if (Places.empty())
	{
		Visit(std::move(Place));
		return;
	}
	Places[Current] = std::move(Place);
}

const NavigationPlace_D* NavigationHistory_T::GetCurrent () const noexcept
{
	return Places.empty() ? nullptr : &Places[Current];
}

size_t NavigationHistory_T::FindStep (bool bForward, const Exists_T& Exists) const
{
	const size_t none = Places.size();
	size_t place = Current;
	while (bForward ? place + 1u < none : place > 0u && place < none)
	{
		place = bForward ? place + 1u : place - 1u;
		// Two places in a row that look the same would be a step that nobody sees.
		if (Places[place] != Places[Current] && (!Exists || Exists(Places[place])))
		{
			return place;
		}
	}
	return none;
}

bool NavigationHistory_T::CanGoBack (const Exists_T& Exists) const
{
	return FindStep(false, Exists) < Places.size();
}

bool NavigationHistory_T::CanGoForward (const Exists_T& Exists) const
{
	return FindStep(true, Exists) < Places.size();
}

const NavigationPlace_D* NavigationHistory_T::Go (bool bForward, const Exists_T& Exists)
{
	const size_t place = FindStep(bForward, Exists);
	if (place >= Places.size())
	{
		return nullptr;
	}
	Current = place;
	return &Places[Current];
}

const NavigationPlace_D* NavigationHistory_T::GoBack (const Exists_T& Exists)
{
	return Go(false, Exists);
}

const NavigationPlace_D* NavigationHistory_T::GoForward (const Exists_T& Exists)
{
	return Go(true, Exists);
}
}
#endif
