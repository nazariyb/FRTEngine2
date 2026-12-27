// The order of names in lists (Assets/Browsing/NameOrder.h). Invariants:
// - a run of digits is a number, however many zeros stand before it, and however long it is;
// - the Ukrainian letters stand in their alphabet's places: ґ after г, є after е, і and ї after и;
// - case and leading zeros do not count, and equal keys are equal strings, so that a stable sort keeps the order of names
//   that differ in nothing else.
#include <gtest/gtest.h>

#include <algorithm>
#include <vector>

#include "TestCommon.h"

#include "Assets/Browsing/NameOrder.h"

using namespace frt;
using namespace frt::assets;


namespace
{
[[nodiscard]] std::vector<FString> Sorted (std::vector<FString> Names)
{
	std::ranges::stable_sort(Names, {}, [] (const FString& Name) { return MakeDisplayKey(Name); });
	return Names;
}

using Names_T = std::vector<FString>;
}


TEST(NameOrderTest, ANumberInANameCountsAsANumber)
{
	EXPECT_EQ(Sorted({ "Їжак 10", "Їжак 2", "Їжак 1", "Їжак" }), (Names_T { "Їжак", "Їжак 1", "Їжак 2", "Їжак 10" }));
	EXPECT_EQ(
		Sorted({ "a100000000000000000000", "a99999999999999999999", "a2b10", "a2b9" }),
		(Names_T { "a2b9", "a2b10", "a99999999999999999999", "a100000000000000000000" }))
		<< "longer than any integer";
	EXPECT_EQ(Sorted({ "Rock_010", "Rock_9", "Rock_1" }), (Names_T { "Rock_1", "Rock_9", "Rock_010" }));
}

TEST(NameOrderTest, TheUkrainianLettersStandWhereTheAlphabetHasThem)
{
	const Names_T alphabet = {
		"а", "б", "в", "г", "ґ", "д", "е", "є", "ж", "з", "и", "і", "ї", "й", "к", "л", "м", "н", "о", "п", "р", "с",
		"т",
		"у", "ф", "х", "ц", "ч", "ш", "щ", "ь", "ю", "я"
	};
	Names_T shuffled = alphabet;
	std::ranges::reverse(shuffled);
	EXPECT_EQ(Sorted(shuffled), alphabet);
	EXPECT_EQ(Sorted({ "Дім", "Ґанок", "Гора", "Гай" }), (Names_T { "Гай", "Гора", "Ґанок", "Дім" }));
	EXPECT_EQ(Sorted({ "ґа", "гя", "га" }), (Names_T { "га", "гя", "ґа" }))
		<< "a letter of its own, not a г with a mark";
}

TEST(NameOrderTest, NamesThatDifferOnlyInCaseOrZerosStayInTheirOrder)
{
	EXPECT_EQ(MakeDisplayKey("Дерево 07"), MakeDisplayKey("ДЕРЕВО 7"));
	EXPECT_EQ(Sorted({ "b", "B", "a", "A" }), (Names_T { "a", "A", "b", "B" }));
	EXPECT_EQ(Sorted({ "x0", "x00" }), (Names_T { "x0", "x00" }));
	EXPECT_LT(MakeDisplayKey("x"), MakeDisplayKey("x0")) << "nothing comes before a zero";
	EXPECT_TRUE(MakeDisplayKey("").IsEmpty());
}
