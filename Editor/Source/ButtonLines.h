#pragma once

#include <algorithm>
#include <numeric>
#include <span>
#include <vector>

#include "CoreTypes.h"


namespace frt::editor
{
// Where the buttons behind a text stand (PlaceButtons).
struct ButtonLines_D
{
	std::vector<uint32> Lines;   // of each button. 0: the text's own, behind it; 1, 2...: the lines of buttons under that
	uint32 Count = 0u;           // of the lines of buttons
	float TextWidth = 0.0f;      // the most that the text may take
	float ButtonWidth = 0.0f;    // the most that a button may take: a whole line. Of one that is wider the label is cut
};


/**
 * A button is no use when it is cut, and a text still is: the buttons stand whole behind the text while Least pixels of it
 * remain, or all of it, and else on lines of their own under it, as many to a line as go whole. Widths in pixels: Buttons, each
 * with the gap in front of it; Text, the whole text; Room, from the text's start to the edge; OwnRoom, the same of a line of
 * buttons. One that is wider than such a line has it for itself.
 */
[[nodiscard]] inline ButtonLines_D PlaceButtons (
	std::span<const float> Buttons,
	float Text,
	float Least,
	float Room,
	float OwnRoom)
{
	ButtonLines_D placed;
	placed.Lines.assign(Buttons.size(), 0u);
	placed.ButtonWidth = OwnRoom;
	const float width = std::accumulate(Buttons.begin(), Buttons.end(), 0.0f);
	if (Buttons.empty() || width <= Room - std::min(Text, Least))
	{
		placed.TextWidth = Room - width;
		return placed;
	}
	placed.TextWidth = Room;
	float used = 0.0f;
	for (size_t i = 0u; i < Buttons.size(); ++i)
	{
		if (placed.Count == 0u || used + Buttons[i] > OwnRoom)
		{
			++placed.Count;
			used = 0.0f;
		}
		used += Buttons[i];
		placed.Lines[i] = placed.Count;
	}
	return placed;
}
}
