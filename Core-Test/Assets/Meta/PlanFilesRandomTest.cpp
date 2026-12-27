// The commands about files in any order (Assets/Meta/PlanFiles.cpp), played from a seed over a small project with few names, so
// that they meet: AssetCommands_T, a registry whose lifecycle repairs, a recording provider whose Delete moves into the test's
// own folder. Invariants:
// - a refused command changes nothing; every other one is undone byte for byte, and redone, in the order of the history;
// - whatever was done, by whom and wherever a process died in it: each asset has its meta and each meta its file, no two have
//   one identity, a move loses none, and the lifecycle finds nothing to repair;
// - what somebody saved by hand meanwhile is in the project or in the trash, never gone.
// AssetOpRandomTest plays operations against a model of the rules; here the planners make them. Every run of the tests plays the
// same seeds; FRT_RANDOM_COMMANDS=<count> or <first seed>:<count>[:<rounds>] plays others. Seen failing: a deletion that leaves
// the metas, a new folder that is no step, a start that finishes nothing.
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <iterator>
#include <optional>
#include <random>
#include <set>
#include <system_error>
#include <utility>
#include <vector>

#include "Assets/Meta/FileCommandsTestUtils.h"
#include "Log/LogCapture.h"

#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Meta/MetaPaths.h"
#include "Containers/String.h"
#include "Platform/Platform.h"


#if FRT_WITH_DEV_TOOLS
using namespace frt;
using namespace frt::assets;
using namespace frt::test::files;


namespace
{
struct Seeds_D
{
	uint32 First = 1u;
	uint32 Count = 0u;
	uint32 Rounds = 0u;
};


Seeds_D ReadSeeds (uint32 Count, uint32 Rounds)
{
	Seeds_D seeds { 1u, Count, Rounds };
	const std::optional<FString> text = platform::GetEnvironmentValue("FRT_RANDOM_COMMANDS");
	if (!text.has_value())
	{
		return seeds;
	}
	std::vector<uint32> numbers;
	for (const FStringView number : text->Split(':'))
	{
		const std::optional<uint32> value = number.TryParse<uint32>();
		if (!value.has_value() || numbers.size() == 3u)
		{
			ADD_FAILURE() << "FRT_RANDOM_COMMANDS is <count> or <first seed>:<count>[:<rounds>], not " << *text;
			return seeds;
		}
		numbers.push_back(*value);
	}
	seeds.First = numbers.size() > 1u ? numbers[0] : seeds.First;
	seeds.Count = numbers.size() > 1u ? numbers[1] : numbers[0];
	seeds.Rounds = numbers.size() > 2u ? numbers[2] : seeds.Rounds;
	return seeds;
}


class Player_T
{
public:
	explicit Player_T (uint32 Seed)
		: Random(Seed)
		, World(FString::Format("Навмання {}", Seed))
	{
		World.WriteProject();
		(void)World.WriteOutside("Стіл.gltf", MakeGltfText("Стіл.bin", "Дошки/Дуб.png"));
		(void)World.WriteOutside("Стіл.bin", "abcd");
		(void)World.WriteOutside("Дошки/Дуб.png", MakePngText(30u));
		(void)World.WriteOutside("Дерево.png", MakePngText(31u));
		(void)World.WriteOutside("Набір/Rifle.frt", "$type: FilesTest.Relic\n");
		(void)World.WriteOutside("Набір/Меч.frt", "$type: FilesTest.Weapon\nDamage: 3\n");
		// The identity of Bow's.
		(void)World.WriteOutside(
			"Набір/Меч.frt.meta", FString::Format("FormatVersion: 1\nGuid: {}\n", MakeId(3u).ToString()));
		World.Open();
	}

	[[nodiscard]] uint32 Pick (size_t Count)
	{
		return std::uniform_int_distribution<uint32>(0u, static_cast<uint32>(Count) - 1u)(Random);
	}

	[[nodiscard]] bool Chance (uint32 Percent) { return Pick(100u) < Percent; }

	// A file or folder that is there; bFolder: a folder.
	[[nodiscard]] FString PickPath (bool bFolder)
	{
		std::vector<FString> paths;
		for (const auto& [path, bytes] : World.Capture())
		{
			if (path.EndsWith('/') == bFolder && !path.EndsWith(".meta"))
			{
				paths.push_back(FString(path.View().LeftChop(bFolder ? 1u : 0u)));
			}
		}
		return paths.empty() ? FString("/Project/Немає.png") : paths[Pick(paths.size())];
	}

	[[nodiscard]] FString PickPlace (FStringView Extension)
	{
		static constexpr const char* kFolders[] = {
			"/Project", "/Project/Зброя", "/Project/Модель", "/Project/Модель/Текстури", "/Project/Нове",
			"/Project/Нове/Глибше", "/Project/зброя"
		};
		static constexpr const char* kNames[] = {
			"Rifle", "Bow", "Лук", "Меч", "меч", "Кора", "Дуб", "Дерево", "Ящик"
		};
		return FString::Format(
			"{}/{}{}", FStringView(kFolders[Pick(std::size(kFolders))]), FStringView(kNames[Pick(std::size(kNames))]),
			Extension);
	}

	[[nodiscard]] static FString GetExtension (FStringView Path)
	{
		return FString::FromPath(Path.ToPath().extension());
	}

	[[nodiscard]] SAssetCommand MakeCommandOfAnyKind (bool bReplaces)
	{
		static constexpr AssetCommandKind_E kKinds[] = {
			AssetCommandKind_E::Move, AssetCommandKind_E::Move, AssetCommandKind_E::Move, AssetCommandKind_E::Move,
			AssetCommandKind_E::Duplicate, AssetCommandKind_E::Duplicate, AssetCommandKind_E::Delete,
			AssetCommandKind_E::Create, AssetCommandKind_E::NewFolder, AssetCommandKind_E::Import,
			AssetCommandKind_E::Import, AssetCommandKind_E::SetMeta
		};
		SAssetCommand command = MakeCommand(kKinds[Pick(std::size(kKinds))]);
		const uint32 count = Chance(60u) ? 1u : 2u + Pick(2u);
		for (uint32 index = 0u; index < count; ++index)
		{
			const bool bFolder = Chance(25u);
			const FString from = PickPath(bFolder);
			switch (command.Kind)
			{
				case AssetCommandKind_E::Move:
					command.Options.bMoveTogether = Chance(20u);
					command.Items.push_back(OfPath(from, PickPlace(GetExtension(from))));
					break;
				case AssetCommandKind_E::Duplicate:
					command.Items.push_back(OfPath(from, Chance(50u) ? FString() : PickPlace(GetExtension(from))));
					break;
				case AssetCommandKind_E::Delete: command.Items.push_back(OfPath(from)); break;
				case AssetCommandKind_E::Create:
					command.Options.DocumentType = Chance(50u) ? "FilesTest.Weapon" : "FilesTest.Relic";
					command.Items.push_back(OfPath({}, PickPlace(".frt")));
					break;
				case AssetCommandKind_E::NewFolder: command.Items.push_back(OfPath({}, PickPlace({}))); break;
				case AssetCommandKind_E::Import:
				{
					static constexpr const char* kSources[] = { "Стіл.gltf", "Дерево.png", "Набір" };
					const FStringView source = kSources[Pick(std::size(kSources))];
					command.Items.push_back(OfPath(
						World.GetOutside(source), PickPlace(GetExtension(source)),
						bReplaces && Chance(50u) ? OnTaken_E::ReplaceContents : OnTaken_E::KeepBoth));
					break;
				}
				default:
					command.Edit.Op =
						Chance(70u) ? reflect::EReflectedEditOp::AddKey : reflect::EReflectedEditOp::RemoveKey;
					command.Edit.FieldPath = Chance(50u) ? "Labels.Одна" : "Labels.Друга";
					command.Items.push_back(OfPath(PickPath(false)));
					break;
			}
		}
		return command;
	}

	// Each asset is whole, and nobody has to mend anything.
	void ExpectWhole ()
	{
		World.ExpectQuiet();
		const Files_D files = World.Capture();
		std::set<SGuid> known;
		const std::shared_ptr<const CRegistryView> view = World.Registry->Acquire();
		view->ForEachRecord([&] (SRecordId Record)
		{
			SAssetData data;
			if (view->GetRecord(Record, data) && data.Id.SubId == 0u && data.MountPath.StartsWith("/Project/"))
			{
				EXPECT_TRUE(files.contains(data.MountPath)) << "a record without its file: " << data.MountPath.CStr();
				EXPECT_TRUE(files.contains(GetMetaPath(data.MountPath))) << "no meta: " << data.MountPath.CStr();
			}
		});
		for (const auto& [path, bytes] : files)
		{
			const std::optional<FStringView> source = GetMetaSource(path);
			if (!source.has_value())
			{
				continue;
			}
			EXPECT_TRUE(files.contains(FString(*source))) << "a meta without its file: " << path.CStr();
			const std::optional<SAssetMeta> meta = World.Tree.ReadMeta(path);
			ASSERT_TRUE(meta.has_value()) << path.CStr();
			EXPECT_TRUE(known.insert(meta->Guid).second) << "somebody else's identity: " << path.CStr();
			EXPECT_TRUE(std::ranges::find(meta->FormerPaths, *source) == meta->FormerPaths.end())
				<< "a former path that is the path of now: " << path.CStr();
		}
		std::vector<FString> problems = World.GetProblems(ESeverity::Error);
		// Two things are somebody's own doing. An import tells of a name that somebody has here, and brings the file: "Меч"
		// comes from outside as often as asked. And where a weapon was that something refers to, a relic can be made.
		std::erase_if(problems, [] (const FString& Problem)
		{
			return Problem.StartsWith("REF003 ")
				|| (Problem.StartsWith("NAME001 ") && Problem.FoldCase().Contains("'fileweapon:меч'"));
		});
		EXPECT_EQ(problems, std::vector<FString> {});
		EXPECT_TRUE(World.Registry->GetRepairs()->GetUnfinishedOps().empty());
	}

	[[nodiscard]] std::set<SGuid> GetIdentities () const
	{
		std::set<SGuid> identities;
		for (const auto& [path, bytes] : World.Capture())
		{
			if (path.EndsWith(".meta"))
			{
				identities.insert(World.MetaOf(*GetMetaSource(path)).Guid);
			}
		}
		return identities;
	}

	// "Move '/Project/a' to '/Project/b'; ...": what a failure prints.
	[[nodiscard]] static FString Tell (const SAssetCommand& Command, const AssetCommandOutcome_D& Outcome)
	{
		FString text = FString::Format("{}:", enum_::ToString(Command.Kind));
		for (const AssetCommandItem_D& item : Command.Items)
		{
			text += FString::Format(" '{}' -> '{}';", item.From, item.To);
		}
		return FString::Format("{} {}\n", text, FileWorld_T::Describe(Outcome));
	}

	std::mt19937 Random;
	FileWorld_T World;
	FString Story;
};
}


TEST(PlanFilesRandomTest, AnySequenceOfCommandsIsUndoneAndRedoneByteForByte)
{
	const Seeds_D seeds = ReadSeeds(10u, 12u);
	const test::CLogCapture quiet;
	uint32 applied = 0u;
	uint32 refused = 0u;
	for (uint32 seed = seeds.First; seed < seeds.First + seeds.Count && !HasFailure(); ++seed)
	{
		Player_T player(seed);
		FileWorld_T& world = player.World;
		std::vector<Files_D> states { world.Capture() };
		size_t now = 0u;
		const auto go = [&] (bool bRedo)
		{
			bRedo ? world.Redo() : world.Undo();
			now = bRedo ? now + 1u : now - 1u;
			EXPECT_EQ(DescribeDifference(states[now], world.Capture()), "") << (bRedo ? "redone" : "undone");
			player.Story += bRedo ? "redo\n" : "undo\n";
		};
		for (uint32 round = 0u; round < seeds.Rounds && !HasFailure(); ++round)
		{
			if (now != 0u && player.Chance(20u))
			{
				go(false);
				continue;
			}
			if (now + 1u < states.size() && player.Chance(50u))
			{
				go(true);
				continue;
			}
			const SAssetCommand command = player.MakeCommandOfAnyKind(true);
			const std::set<SGuid> identities = player.GetIdentities();
			const AssetCommandOutcome_D outcome = world.Run(command);
			player.Story += Player_T::Tell(command, outcome);
			Files_D after = world.Capture();
			if (outcome.State != AssetCommandState_E::Applied)
			{
				EXPECT_EQ(outcome.State, AssetCommandState_E::Refused);
				EXPECT_EQ(DescribeDifference(states[now], after), "") << "refused";
				++refused;
				continue;
			}
			++applied;
			if (command.Kind == AssetCommandKind_E::Move)
			{
				EXPECT_EQ(player.GetIdentities(), identities);
			}
			if (DescribeDifference(states[now], after) != "")
			{
				// What changed nothing, as an import of what is there already, is nothing to undo.
				states.resize(now + 1u);
				states.push_back(std::move(after));
				++now;
			}
			player.ExpectWhole();
		}
		for (const bool bRedo : { false, true, false })
		{
			while (!HasFailure() && (bRedo ? now + 1u < states.size() : now != 0u))
			{
				go(bRedo);
			}
			player.ExpectWhole();
		}
		EXPECT_TRUE(HasFailure() || world.Commands->Undo() == 0u);
		if (HasFailure())
		{
			ADD_FAILURE() << "FRT_RANDOM_COMMANDS=" << seed << ":1:" << seeds.Rounds << "\n" << player.Story.CStr();
		}
	}
	std::printf("[random commands] %u seeds: %u applied, %u refused\n", seeds.Count, applied, refused);
	if (seeds.Count >= 10u)
	{
		EXPECT_GT(applied, seeds.Count * 3u);
		EXPECT_GT(refused, seeds.Count);
	}
}

TEST(PlanFilesRandomTest, DeathsAndEditsBetweenTheCommandsLeaveEveryAssetWholeAndLoseNoWork)
{
	const Seeds_D seeds = ReadSeeds(10u, 14u);
	const test::CLogCapture quiet;
	uint32 killed = 0u;
	uint32 edited = 0u;
	uint32 stale = 0u;
	for (uint32 seed = seeds.First; seed < seeds.First + seeds.Count && !HasFailure(); ++seed)
	{
		Player_T player(seed);
		FileWorld_T& world = player.World;
		std::vector<FString> work;   // what somebody saved, by hand
		const auto edit = [&]
		{
			const FString path = player.PickPath(false);
			if (!world.Tree.Exists(path) || path.EndsWith("Assets.yml") || path.EndsWith(".gltf"))
			{
				return;
			}
			const FString mine = FString::Format("\n# saved by hand: {} of {}\n", ++edited, seed);
			world.Tree.Write(path, world.Tree.Read(path) + mine);
			work.push_back(mine);
			player.Story += FString::Format("saved {}\n", path);
			if (player.Chance(50u))
			{
				const std::vector<FString> folder { path };
				EXPECT_TRUE(world.Registry->ScanPathsSynchronous(folder, 60.0));
			}
		};
		for (uint32 round = 0u; round < seeds.Rounds && !HasFailure(); ++round)
		{
			if (player.Chance(30u))
			{
				edit();
			}
			const bool bGoes = player.Chance(25u);
			const bool bRedo = player.Chance(40u);
			const FString what = bRedo ? world.Commands->DescribeRedo() : world.Commands->DescribeUndo();
			const bool bDies = player.Chance(35u);
			if (bDies)
			{
				world.Registry->GetRepairs()->GetWriter()->SetStopAfterStepForTest(player.Pick(7u));
			}
			AssetCommandOutcome_D outcome;
			if (bGoes && !what.IsEmpty())
			{
				outcome = world.Commands->WaitFor(bRedo ? world.Commands->Redo() : world.Commands->Undo());
				player.Story +=
					FString::Format("{} {}: {}\n", bRedo ? "redo" : "undo", what, FileWorld_T::Describe(outcome));
				stale += outcome.State != AssetCommandState_E::Applied ? 1u : 0u;
			}
			else
			{
				const SAssetCommand command = player.MakeCommandOfAnyKind(false);
				outcome = world.Run(command);
				player.Story += Player_T::Tell(command, outcome);
			}
			if (bDies)
			{
				// Whether it died in that command or not: the process ends here, and the next one starts.
				killed += world.Registry->GetRepairs()->GetUnfinishedOps().empty() ? 0u : 1u;
				world.Close();
				world.Open();
				player.Story += "started again\n";
			}
			else
			{
				const std::vector<FString> all { "/Project" };
				EXPECT_TRUE(world.Registry->ScanPathsSynchronous(all, 60.0));
			}
			player.ExpectWhole();
			FString everything;
			for (const auto& [path, bytes] : world.Capture())
			{
				everything += bytes;
			}
			for (const auto& [path, bytes] : FileWorld_T::CaptureAt(world.Tree.Tree / "Кошик", "trash"))
			{
				everything += bytes;
			}
			for (const FString& mine : work)
			{
				EXPECT_TRUE(everything.Contains(mine)) << "gone:" << mine.CStr();
			}
		}
		if (HasFailure())
		{
			ADD_FAILURE() << "FRT_RANDOM_COMMANDS=" << seed << ":1:" << seeds.Rounds << "\n" << player.Story.CStr();
		}
	}
	std::printf(
		"[random commands] %u seeds: %u died, %u saved by hand, %u undone or redone in vain\n", seeds.Count, killed,
		edited, stale);
	if (seeds.Count >= 10u)
	{
		EXPECT_GT(killed, seeds.Count);
		EXPECT_GT(edited, seeds.Count);
	}
}
#endif
