#include <gtest/gtest.h>

#if !defined(FRT_HEADLESS)

#include <vector>

#include "Containers/String.h"
#include "UI/DebugTools.h"

using namespace frt;


// Seen failing with a question in every frame, which is how the panel asked before: the first frame of each part.
TEST(DebugTools, TheStatsPanelAsksForTheFolderOfASessionOnlyWhenItsAnswerMayHaveChanged)
{
	SessionFolder_T folder;
	std::vector<FString> asked;
	bool bThere = false;
	const auto draw = [&] (bool bShown, const FString& Name, bool bHovered)
	{
		return folder.IsThere(bShown, Name, bHovered, [&] (const FString& Of)
		{
			asked.push_back(Of);
			return bThere;
		});
	};

	// A panel that nobody sees asks nothing, whatever its name.
	for (int frame = 0; frame < 3; ++frame)
	{
		EXPECT_FALSE(draw(false, "Сесія", false));
	}
	EXPECT_TRUE(asked.empty());

	// Shown, it asks once, and once more for each other name.
	for (int frame = 0; frame < 3; ++frame)
	{
		EXPECT_FALSE(draw(true, "Сесія", false));
	}
	EXPECT_EQ(asked, (std::vector<FString> { "Сесія" }));
	bThere = true;
	for (int frame = 0; frame < 3; ++frame)
	{
		EXPECT_TRUE(draw(true, "Сесія 2", false));
	}
	EXPECT_EQ(asked, (std::vector<FString> { "Сесія", "Сесія 2" }));

	// The mouse comes to the button: a person is about to press it, so it is asked again, once.
	asked.clear();
	bThere = false;
	for (int frame = 0; frame < 3; ++frame)
	{
		EXPECT_FALSE(draw(true, "Сесія 2", true));
	}
	EXPECT_EQ(asked, (std::vector<FString> { "Сесія 2" }));
	EXPECT_FALSE(draw(true, "Сесія 2", false));
	EXPECT_EQ(asked.size(), 1u);
	(void)draw(true, "Сесія 2", true);
	EXPECT_EQ(asked.size(), 2u) << "it left and came back";

	// A start made the folder.
	bThere = true;
	folder.Forget();
	EXPECT_FALSE(draw(false, "Сесія 2", true)) << "hidden: what was known";
	EXPECT_EQ(asked.size(), 2u);
	EXPECT_TRUE(draw(true, "Сесія 2", true));
	EXPECT_TRUE(draw(true, "Сесія 2", true));
	EXPECT_EQ(asked.size(), 3u);
}

#endif   // !FRT_HEADLESS
