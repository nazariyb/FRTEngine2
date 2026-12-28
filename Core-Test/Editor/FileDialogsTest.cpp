// The dialogs of the commands about files (Editor/Source/CommandDialogs.h) over files as they are: from the plan, over its question
// and the answer, to what the disk has then. Invariants:
// - "Replace its contents" writes over the file that has the name of the one that is imported, and brings that file to its place
//   where only a neighbour of it, or a meta that lost its file, was in the way.
#include "Assets/Meta/FileCommandsTestUtils.h"

#if FRT_WITH_DEV_TOOLS && !defined(FRT_HEADLESS)
#include <optional>
#include <utility>
#include <vector>

#include "TestCommon.h"

#include "Assets/Meta/AssetCommandRunner.h"
#include "Assets/Meta/AssetCommands.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Registry/RegistryView.h"
#include "Containers/String.h"

#include "CommandDialogs.h"
#include "DialogQueue.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::editor;
using namespace frt::test::files;


namespace
{
constexpr uint32 kReplace = 0u;   // the first option of a line whose name is taken


// The import of the file at From to To, with "Replace its contents" as the answer; nullopt: nothing was asked.
[[nodiscard]] std::optional<SAssetCommand> AnswerReplace (FileWorld_T& World, const FString& From, FStringView To)
{
	const SAssetCommand command = MakeCommand(AssetCommandKind_E::Import, { OfPath(From, To) });
	const AssetCommandPlan_D plan = World.Plan(command);
	const std::shared_ptr<const CRegistryView> view = World.Registry->Acquire();
	EXPECT_TRUE(AsksSomething(command, plan, *view)) << World.Describe(plan).CStr();
	EditorDialog_D dialog = MakeCommandDialog(command, plan, *view);
	UpdateCommandDialog(command, plan, dialog);
	if (dialog.Choices.size() != 1u || dialog.Choices[0].Options.empty())
	{
		return std::nullopt;
	}
	dialog.Choices[0].Chosen = kReplace;
	return MakeAnsweredCommand(command, dialog, 0u);
}
}


// (Fails when the dialog gets the path of whatever is in the way as the one to write to: the model's text ends up in the
// texture, or in the meta, and the model is not there.)
TEST(FileDialogsTest, ReplaceItsContentsBringsEachFileToItsOwnPlace)
{
	FRT_TEST_MEMORY_POOL();


	struct Case_D
	{
		const char* Name;
		const char* Buffer;
		const char* Picture;
	};


	// A texture in a folder below that is there already, and a buffer beside it.
	for (const Case_D& taken : {
		Case_D { "Скриня", "Скриня.bin", "Текстури/Кора.png" },
		Case_D { "Короб", "Ящик.bin", "Текстури/Нова.png" }
	})
	{
		SCOPED_TRACE(taken.Name);
		FileWorld_T world("Замінити");
		world.WriteProject();
		const FStringView name = taken.Name;
		const FString text = MakeGltfText(taken.Buffer, taken.Picture);
		const FString model = world.WriteOutside(FString::Format("{}.gltf", name), text);
		(void)world.WriteOutside(taken.Buffer, "abcd");
		(void)world.WriteOutside(taken.Picture, MakePngText(60u));
		world.Open();
		const FString place = FString::Format("/Project/Модель/{}.gltf", name);
		const std::optional<SAssetCommand> answered = AnswerReplace(world, model, place);
		ASSERT_TRUE(answered.has_value());
		(void)world.Do(*answered);
		EXPECT_EQ(world.Tree.Read(place), text);
		EXPECT_EQ(world.Tree.Read(FString::Format("/Project/Модель/{}", FStringView(taken.Buffer))), "abcd");
		EXPECT_EQ(world.Tree.Read(FString::Format("/Project/Модель/{}", FStringView(taken.Picture))), MakePngText(60u));
		EXPECT_EQ(world.GuidAt("/Project/Модель/Текстури/Кора.png"), MakeId(6u));
		EXPECT_FALSE(world.Tree.Exists("/Project/Модель/Текстури/Текстури/Кора.png"));
	}
	{
		// A meta whose file is gone: the file that comes is that asset.
		FileWorld_T world("Знайшлася");
		world.WriteProject();
		const FString meta = FString::Format("FormatVersion: 1\nGuid: {}\n", MakeId(30u).ToString());
		world.Tree.Write("/Project/Мох.png.meta", meta);
		const FString picture = world.WriteOutside("Мох.png", MakePngText(61u));
		world.Open();
		const std::optional<SAssetCommand> answered = AnswerReplace(world, picture, "/Project/Мох.png");
		ASSERT_TRUE(answered.has_value());
		(void)world.Do(*answered);
		EXPECT_EQ(world.Tree.Read("/Project/Мох.png"), MakePngText(61u));
		EXPECT_EQ(world.Tree.Read("/Project/Мох.png.meta"), meta);
		EXPECT_EQ(world.GuidAt("/Project/Мох.png"), MakeId(30u));
	}
}

// The line of a file says which other file is in the way, since its own place is what "already here" stands for. A meta cannot
// be written over in a file's name, whoever asks for it.
TEST(FileDialogsTest, WhatIsInTheWayOfAnImportIsNamed)
{
	FRT_TEST_MEMORY_POOL();
	FileWorld_T world("На заваді");
	world.WriteProject();
	const FString model = world.WriteOutside("Короб.gltf", MakeGltfText("Ящик.bin", "Текстури/Кора.png"));
	(void)world.WriteOutside("Ящик.bin", "abcd");
	(void)world.WriteOutside("Текстури/Кора.png", MakePngText(60u));
	const FString picture = world.WriteOutside("Мох.png", MakePngText(61u));
	world.Open();
	const AssetCommandPlan_D plan =
		world.Plan(MakeCommand(AssetCommandKind_E::Import, { OfPath(model, "/Project/Модель/Короб.gltf") }));
	ASSERT_EQ(plan.Choices.size(), 1u);
	EXPECT_EQ(plan.Choices[0].Candidates, std::vector<FString> { "/Project/Модель/Короб.gltf" });
	ASSERT_EQ(plan.Notes.size(), 2u);
	EXPECT_TRUE(plan.Notes[0].Contains("'/Project/Модель/Ящик.bin'")) << plan.Notes[0].CStr();
	EXPECT_TRUE(plan.Notes[1].Contains("'/Project/Модель/Текстури/Кора.png'")) << plan.Notes[1].CStr();

	const Files_D before = world.Capture();
	const AssetCommandOutcome_D refused = world.Run(MakeCommand(
		AssetCommandKind_E::Import, { OfPath(picture, "/Project/Дерево.png.meta", OnTaken_E::ReplaceContents) }));
	EXPECT_EQ(refused.State, AssetCommandState_E::Refused) << world.Describe(refused).CStr();
	EXPECT_EQ(DescribeDifference(before, world.Capture()), "");
}
#endif
