#pragma once

// A project as somebody works in it, and the commands about its files: a scratch tree with weapons that name each other and
// their icons, a model with its buffer and textures, a folder's rule file and files that are no assets; its registry with a
// lifecycle that repairs, so that a file or a meta which a command forgets shows; AssetCommands_T over them; and a recording
// provider whose Delete moves into the test's own folder. Dev builds only.

#include <algorithm>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <system_error>
#include <utility>
#include <vector>

#include "Assets/DccFixtures.h"
#include "Assets/Meta/AssetWriterTestUtils.h"
#include "Reflect/ScopedTestTypes.h"

#include "Assets/AssetRef.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Meta/AssetCommandRunner.h"
#include "Assets/Meta/AssetCommands.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Registry/RegistryView.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Graphics/Render/TextureAsset.h"
#include "Jobs/WorkerPool.h"
#include "Reflect/ReflectMacros.h"


namespace frt::test::files
{
struct Weapon_D
{
	int32 Damage = 1;
	assets::TSoftAssetRef<Weapon_D> Twin;
	assets::TSoftAssetRef<Weapon_D> Spare;
	assets::TSoftAssetRef<graphics::STexture> Icon;
};


// Data that no name finds.
struct Relic_D
{
	int32 Age = 100;
};


struct Loot_D
{
	int32 Count = 1;
	assets::TSoftAssetRef<Weapon_D> Weapon;
};
}


// Their descriptions are PlanFilesTest.cpp's.
FRT_DECLARE_TYPE(frt::test::files::Weapon_D, "FilesTest.Weapon");
FRT_DECLARE_TYPE(frt::test::files::Relic_D, "FilesTest.Relic");
FRT_DECLARE_TYPE(frt::test::files::Loot_D, "FilesTest.Loot");


#if FRT_WITH_DEV_TOOLS
namespace frt::test::files
{
using Files_D = std::map<FString, FString>;   // the mount path of each file -> its bytes; of each folder, "<path>/" -> ""


inline FString MakePngText (uint8 Shade)
{
	const std::vector<uint8> texels(16u, Shade);
	const std::vector<uint8> png = MakePng(2u, 2u, texels);
	return FString(FStringView(reinterpret_cast<const char*>(png.data()), static_cast<uint32>(png.size())));
}

// A glTF of one buffer and one picture, which nothing draws.
inline FString MakeGltfText (FStringView Buffer, FStringView Picture)
{
	return FString::Format(
		"{{\"asset\":{{\"version\":\"2.0\"}},\"buffers\":[{{\"byteLength\":4,\"uri\":\"{}\"}}],"
		"\"images\":[{{\"uri\":\"{}\"}}],\"textures\":[{{\"source\":0}}],"
		"\"materials\":[{{\"name\":\"Дошка\",\"pbrMetallicRoughness\":{{\"baseColorTexture\":{{\"index\":0}}}}}}]}}\n",
		Buffer, Picture);
}

// The GUID of the asset that the fixtures number Number.
inline assets::SGuid MakeId (uint8 Number)
{
	assets::SGuid guid;
	guid.Bytes[0] = 0x6b;
	guid.Bytes[6] = 0x40;
	guid.Bytes[8] = 0x80;
	guid.Bytes[15] = Number;
	return guid;
}

inline FString DescribeDifference (const Files_D& Before, const Files_D& After)
{
	FString text;
	for (const auto& [path, bytes] : Before)
	{
		const auto found = After.find(path);
		if (found == After.end())
		{
			text += FString::Format("gone: {}\n", path);
		}
		else if (found->second != bytes)
		{
			text += FString::Format("changed: {}\n", path);
		}
	}
	for (const auto& [path, bytes] : After)
	{
		if (!Before.contains(path))
		{
			text += FString::Format("new: {}\n", path);
		}
	}
	return text;
}


class FileWorld_T
{
public:
	explicit FileWorld_T (FStringView Name)
		: Tree(Name)
		, Types({ TypeDescOf<Weapon_D>(), TypeDescOf<Relic_D>(), TypeDescOf<Loot_D>() })
		, Pool(MakePoolDesc())
	{
		EXPECT_TRUE(Types.IsRegistered());
		Tree.Writer.reset();   // the lifecycle has the one that writes
		std::error_code ec;
		std::filesystem::create_directories(Tree.Tree / "Кошик", ec);
		std::filesystem::create_directories(Tree.Tree / "Зовні", ec);
		Tree.Vcs.SetTrashFolder(Tree.Tree / "Кошик");
	}

	~FileWorld_T () { Close(); }

	// ---- What the project has ----

	void WriteAsset (FStringView Path, FStringView Text, uint8 Number, FStringView MetaRest = {}) const
	{
		Tree.Write(Path, Text);
		Tree.Write(
			assets::GetMetaPath(Path),
			FString::Format("FormatVersion: 1\nGuid: {}\n{}", MakeId(Number).ToString(), MetaRest));
	}

	static FString RefTo (uint8 Number) { return FString::Format("{{ $asset: {} }}", MakeId(Number).ToString()); }

	/**
	 * 1 a picture in the root, and 2 to 4 three weapons: Rifle names the picture and Bow by their ids, Bow names Rifle by its
	 * name and Лук by its path. 5 a model, with a buffer that has no record beside it, and 6 its texture in a folder below; the
	 * model's folder has rules, and a file that is no asset, which the root's rules know.
	 */
	void WriteProject () const
	{
		WriteAsset("/Project/Дерево.png", MakePngText(10u), 1u);
		WriteAsset(
			"/Project/Зброя/Rifle.frt",
			FString::Format("$type: FilesTest.Weapon\nDamage: 30\nTwin: {}\nIcon: {}\n", RefTo(3u), RefTo(1u)), 2u);
		WriteAsset(
			"/Project/Зброя/Bow.frt", "$type: FilesTest.Weapon\nTwin: FileWeapon:Rifle\nIcon: /Project/Дерево.png\n",
			3u);
		WriteAsset(
			"/Project/Зброя/Лук.frt", "$type: FilesTest.Weapon\nTwin: /Project/Зброя/Rifle.frt\n", 4u,
			"Labels:\n  - Стара\n");
		WriteAsset("/Project/Модель/Ящик.gltf", MakeGltfText("Ящик.bin", "Текстури/Кора.png"), 5u);
		Tree.Write("/Project/Модель/Ящик.bin", "1234");
		WriteAsset("/Project/Модель/Текстури/Кора.png", MakePngText(20u), 6u);
		Tree.Write(
			"/Project/Модель/Assets.yml", "FormatVersion: 1\nRules:\n  - { Match: \"*.png\", Labels: [ Кора ] }\n");
		Tree.Write("/Project/Модель/читай.xyz", "no asset\n");
		Tree.Write("/Project/Assets.yml", "FormatVersion: 1\nScan:\n  Quiet: [ \"**/*.xyz\" ]\n");
	}

	// A file outside every mount, for an import; its full path.
	FString WriteOutside (FStringView Relative, FStringView Text) const
	{
		const std::filesystem::path path = Tree.Tree / "Зовні" / Relative.ToPath();
		std::error_code ec;
		std::filesystem::create_directories(path.parent_path(), ec);
		EXPECT_TRUE(platform::WriteFileText(path, Text));
		return FString::FromPath(path);
	}

	[[nodiscard]] FString GetOutside (FStringView Relative) const
	{
		return FString::FromPath(Tree.Tree / "Зовні" / Relative.ToPath());
	}

	// ---- The host ----

	// bProvidersPending: nobody has said yet who keeps the files, and nothing is repaired before.
	void Open (bool bProvidersPending = false)
	{
		Lifecycle.Providers.clear();
		if (!bProvidersPending)
		{
			Lifecycle.Providers = { { assets::ProjectMountId, &Tree.Vcs } };
		}
		Lifecycle.bProvidersPending = bProvidersPending;
		Lifecycle.ProjectSalt = "Files";
		Lifecycle.bRepairs = true;
		assets::SAssetRegistryDesc desc;
		desc.Mounts = std::make_shared<const assets::CMountTable>(Tree.Mounts);
		desc.Pool = &Pool;
		desc.Watcher = Watcher;
		desc.bWriter = true;
		desc.bLoadSnapshots = false;
		desc.bSnapshotAtShutDown = false;
		desc.Lifecycle = &Lifecycle;
		Registry = std::make_unique<assets::CAssetRegistry>(desc);
		Registry->Start();
		ASSERT_TRUE(Registry->WaitForInitialScan(60.0));
		Now = assets::GetLifecycleNowMs();
		if (!bProvidersPending)
		{
			Settle(0u);
		}
		assets::AssetCommandsDesc_D commands;
		commands.Registry = Registry.get();
		commands.WorkerPool = &Pool;
		commands.Repairs = Registry->GetRepairs();
		Commands = std::make_unique<assets::AssetCommands_T>(commands);
	}

	void Close ()
	{
		Commands.reset();
		if (Registry != nullptr)
		{
			Registry->ShutDown();
			Registry.reset();
		}
	}

	// The repairs do all that is due when so much time has passed.
	void Settle (uint64 AdvanceMs = 3'600'000u)
	{
		Now += AdvanceMs;
		ASSERT_TRUE(Registry->GetRepairs()->Settle(Now, 60.0));
	}

	assets::AssetCommandOutcome_D Run (assets::SAssetCommand Command)
	{
		return Commands->WaitFor(Commands->Submit(std::move(Command)));
	}

	// Runs Command, which has to do what it says and leave nothing for the repairs.
	assets::AssetCommandOutcome_D Do (assets::SAssetCommand Command)
	{
		assets::AssetCommandOutcome_D outcome = Run(std::move(Command));
		EXPECT_EQ(outcome.State, assets::AssetCommandState_E::Applied) << Describe(outcome).CStr();
		ExpectQuiet();
		return outcome;
	}

	void Undo ()
	{
		const assets::AssetCommandOutcome_D outcome = Commands->WaitFor(Commands->Undo());
		EXPECT_EQ(outcome.State, assets::AssetCommandState_E::Applied) << Describe(outcome).CStr();
	}

	void Redo ()
	{
		const assets::AssetCommandOutcome_D outcome = Commands->WaitFor(Commands->Redo());
		EXPECT_EQ(outcome.State, assets::AssetCommandState_E::Applied) << Describe(outcome).CStr();
	}

	// A copy: it stays while other commands run.
	[[nodiscard]] assets::AssetCommandPlan_D Plan (assets::SAssetCommand Command)
	{
		const uint64 ticket = Commands->RequestPlan(std::move(Command));
		(void)Commands->WaitFor(ticket);
		const assets::AssetCommandPlan_D* const plan = Commands->GetPlan(ticket);
		EXPECT_NE(plan, nullptr);
		return plan != nullptr ? *plan : assets::AssetCommandPlan_D {};
	}

	// Nothing is left for the lifecycle to mend: no meta that is missing, none that lost its file, no identity twice.
	void ExpectQuiet ()
	{
		const Files_D before = Capture();
		Settle();
		EXPECT_EQ(DescribeDifference(before, Capture()), "") << "the repairs had something to do";
	}

	// ---- What is there ----

	// All of the project's content.
	[[nodiscard]] Files_D Capture () const { return CaptureAt(Tree.Tree.ProjectContent(), "/Project"); }

	[[nodiscard]] static Files_D CaptureAt (const std::filesystem::path& Root, FStringView Name)
	{
		Files_D files;
		std::error_code ec;
		for (const auto& entry : std::filesystem::recursive_directory_iterator(Root, ec))
		{
			const FString path = FString::Format(
				"{}/{}", Name, FString::FromPath(entry.path().lexically_relative(Root), EPathStyle::Generic));
			if (entry.is_directory(ec))
			{
				files[path + "/"] = FString();
				continue;
			}
			const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(entry.path());
			files[path] = bytes.has_value()
				? FString(FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size())))
				: FString("(cannot be read)");
		}
		EXPECT_FALSE(ec) << ec.message();
		return files;
	}

	[[nodiscard]] assets::SGuid GuidAt (FStringView Path) const
	{
		const std::shared_ptr<const assets::CRegistryView> view = Registry->Acquire();
		const std::optional<assets::SRecordId> record = view->FindByPath(Path);
		assets::SAssetData data;
		return record.has_value() && view->GetRecord(*record, data) && data.MountPath == Path
			? data.Id.Guid
			: assets::SGuid();
	}

	// The mount path of the asset whose file has the identity Number.
	[[nodiscard]] FString PathOf (const assets::SGuid& Guid) const
	{
		const std::shared_ptr<const assets::CRegistryView> view = Registry->Acquire();
		const std::optional<assets::SRecordId> record = view->Find(assets::SAssetId { Guid, 0u });
		assets::SAssetData data;
		return record.has_value() && view->GetRecord(*record, data) ? data.MountPath : FString();
	}

	[[nodiscard]] assets::SAssetMeta MetaOf (FStringView Path) const
	{
		const std::optional<assets::SAssetMeta> meta = Tree.ReadMeta(assets::GetMetaPath(Path));
		EXPECT_TRUE(meta.has_value()) << FString(Path).CStr();
		return meta.value_or(assets::SAssetMeta());
	}

	// "code subject: message", one for each problem that a validation would fail for or name.
	[[nodiscard]] std::vector<FString> GetProblems (ESeverity AtLeast = ESeverity::Warning) const
	{
		std::vector<FString> problems;
		Registry->Acquire()->ForEachProblem(
			[&] (FStringView Subject, assets::EProblemSource, const SDiagnostic& Problem)
		{
			if (Problem.Severity >= AtLeast)
			{
				problems.push_back(
					FString::Format("{} {}: {}", FormatDiagnosticCode(Problem.Code), Subject, Problem.Message));
			}
		});
		std::ranges::sort(problems);
		return problems;
	}

	[[nodiscard]] static FString Describe (const assets::AssetCommandOutcome_D& Outcome)
	{
		FString text = FString::Format("{} '{}'", enum_::ToString(Outcome.State), Outcome.Text);
		for (const SDiagnostic& problem : Outcome.Problems)
		{
			text += FString::Format("\n  {}: {}", problem.Subject, problem.Message);
		}
		return text;
	}

	[[nodiscard]] static FString Describe (const assets::AssetCommandPlan_D& Plan)
	{
		FString text;
		for (const SDiagnostic& refusal : Plan.Refusals)
		{
			text += FString::Format("{} {}\n", FormatDiagnosticCode(refusal.Code), refusal.Message);
		}
		return text;
	}

	meta::CWriterTree Tree;
	CScopedTestTypes Types;
	jobs::CWorkerPool Pool;
	assets::SLifecycleDesc Lifecycle;
	// Of the project's folders, for the next Open: what somebody does to the files is seen by itself then. It outlives the
	// registry. Null: only a scan sees it.
	assets::CFileWatcherService* Watcher = nullptr;
	std::unique_ptr<assets::CAssetRegistry> Registry;
	std::unique_ptr<assets::AssetCommands_T> Commands;
	uint64 Now = 0u;

private:
	static jobs::SWorkerPoolDesc MakePoolDesc ()
	{
		jobs::SWorkerPoolDesc desc;
		desc.ThreadCount = 2u;
		desc.Name = "File Commands Test";
		return desc;
	}
};


// ---- Commands ----

inline assets::SAssetCommand MakeCommand (
	assets::AssetCommandKind_E Kind,
	std::vector<assets::AssetCommandItem_D> Items = {})
{
	assets::SAssetCommand command;
	command.Kind = Kind;
	command.Items = std::move(Items);
	return command;
}

inline assets::AssetCommandItem_D OfAsset (uint8 Number, FStringView To = {})
{
	return { .Asset = assets::SAssetId { MakeId(Number), 0u }, .To = FString(To) };
}

inline assets::AssetCommandItem_D OfPath (
	FStringView From,
	FStringView To = {},
	assets::OnTaken_E OnTaken = assets::OnTaken_E::Ask)
{
	return { .From = FString(From), .To = FString(To), .OnTaken = OnTaken };
}


// A command of each kind that plans files, by the name of its test case, over WriteProject's files.
struct Case_D
{
	const char* Name;
	std::function<assets::SAssetCommand(const FileWorld_T&)> Make;
};


inline std::vector<Case_D> MakeCases ()
{
	using assets::AssetCommandKind_E;
	std::vector<Case_D> cases;
	cases.push_back({
		"MoveModel",
		[] (const FileWorld_T&)
		{
			return MakeCommand(AssetCommandKind_E::Move, { OfAsset(5u, "/Project/Нове/Ящик.gltf") });
		}
	});
	cases.push_back({
		"RenamePrimary",
		[] (const FileWorld_T&)
		{
			return MakeCommand(AssetCommandKind_E::Move, { OfAsset(2u, "/Project/Зброя/Musket.frt") });
		}
	});
	cases.push_back({
		"RenameCase",
		[] (const FileWorld_T&)
		{
			return MakeCommand(AssetCommandKind_E::Move, { OfAsset(1u, "/Project/ДЕРЕВО.png") });
		}
	});
	cases.push_back({
		"MoveFolder",
		[] (const FileWorld_T&)
		{
			return MakeCommand(AssetCommandKind_E::Move, { OfPath("/Project/Модель", "/Project/Речі/Ящики") });
		}
	});
	cases.push_back({
		"DeleteFolder",
		[] (const FileWorld_T&)
		{
			return MakeCommand(AssetCommandKind_E::Delete, { OfPath("/Project/Модель"), OfAsset(4u) });
		}
	});
	cases.push_back({
		"DuplicateAsset",
		[] (const FileWorld_T&)
		{
			return MakeCommand(AssetCommandKind_E::Duplicate, { OfAsset(1u), OfAsset(2u) });
		}
	});
	cases.push_back({
		"DuplicateFolder",
		[] (const FileWorld_T&)
		{
			return MakeCommand(
				AssetCommandKind_E::Duplicate, { OfPath("/Project/Модель"), OfPath("/Project/Зброя", "/Project/Копія") });
		}
	});
	cases.push_back({
		"Create",
		[] (const FileWorld_T&)
		{
			assets::SAssetCommand command =
				MakeCommand(AssetCommandKind_E::Create, { OfPath({}, "/Project/Нове/Глибоко/Спис.frt") });
			command.Options.DocumentType = "FilesTest.Weapon";
			return command;
		}
	});
	cases.push_back({
		"NewFolder",
		[] (const FileWorld_T&)
		{
			return MakeCommand(AssetCommandKind_E::NewFolder, { OfPath({}, "/Project/Порожня/Тека") });
		}
	});
	cases.push_back({
		"Import",
		[] (const FileWorld_T& World)
		{
			(void)World.WriteOutside("Стіл.gltf", MakeGltfText("Стіл.bin", "Дошки/Дуб.png"));
			(void)World.WriteOutside("Стіл.bin", "abcd");
			(void)World.WriteOutside("Дошки/Дуб.png", MakePngText(30u));
			(void)World.WriteOutside("Дерево.png", MakePngText(31u));
			return MakeCommand(
				AssetCommandKind_E::Import,
				{
					OfPath(World.GetOutside("Стіл.gltf"), "/Project/Меблі/Стіл.gltf"),
					OfPath(World.GetOutside("Дерево.png"), "/Project/Дерево.png", assets::OnTaken_E::ReplaceContents)
				});
		}
	});
	cases.push_back({
		"SetMeta",
		[] (const FileWorld_T&)
		{
			assets::SAssetCommand command = MakeCommand(AssetCommandKind_E::SetMeta, { OfAsset(1u), OfAsset(4u) });
			command.Edit.Op = reflect::EReflectedEditOp::AddKey;
			command.Edit.FieldPath = "Labels.Нова";
			return command;
		}
	});
	return cases;
}
}
#endif
