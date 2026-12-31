#pragma once

// The small project of OpLossMatrixTest.cpp: a folder with an asset of every kind that git tells apart, the operations on it as
// the planners make them, and a tree on the disk that is put back to its beginning for each cell.

#include <gtest/gtest.h>

#include <atomic>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "Assets/Meta/AssetWriterTestUtils.h"
#include "Assets/Meta/OpLossMatrixGit.h"

#include "Assets/Meta/AssetCommands.h"
#include "Assets/Meta/AssetWriter.h"
#include "Assets/Meta/OpJournal.h"
#include "Assets/Meta/OpUndo.h"
#include "Containers/String.h"
#include "Platform/FileSystem.h"


namespace frt::test::loss
{
enum class Operation_E : uint8
{
	DeleteOne,
	DeleteFolder,
	RenameFolder,
	UndoRename,
	Duplicate,
	ImportNew,
	ImportOver,
	UndoDeletion,
	UndoImport,
	Replace,   // "Replace and delete": the references first, then what nobody names any more
	WriteInPlace,
	NewMetas
};

inline constexpr uint32 kOperations = 12u;
inline constexpr FStringLiteral kOperationNames[kOperations] = {
	"DeleteOne", "DeleteFolder", "RenameFolder", "UndoRename", "Duplicate", "ImportNew",
	"ImportOver", "UndoDeletion", "UndoImport", "Replace", "WriteInPlace", "NewMetas"
};


// What git knows of a file.
enum class Known_E : uint8
{
	Same,      // it is as in the last commit
	Changed,   // since the last commit
	New,       // it was never told of it
	Staged     // it was told of it, and there was no commit since
};


struct Asset_T
{
	FStringLiteral Name;
	FStringLiteral Guid;
	Known_E Source;
	Known_E Meta;
	bool bOnOther;   // the other branch has what the last commit has of it
};


inline constexpr Asset_T kAssets[] = {
	{ "Сталий.txt", "a0b1c2d3e4f5a0b1c2d3e4f5a0b1c2d1", Known_E::Same, Known_E::Same, false },
	{ "Змінений.txt", "a0b1c2d3e4f5a0b1c2d3e4f5a0b1c2d2", Known_E::Changed, Known_E::Same, true },
	{ "Новий.txt", "a0b1c2d3e4f5a0b1c2d3e4f5a0b1c2d3", Known_E::New, Known_E::New, false },
	{ "Позначений.txt", "a0b1c2d3e4f5a0b1c2d3e4f5a0b1c2d4", Known_E::Same, Known_E::Changed, true },
	{ "Без мети.txt", "a0b1c2d3e4f5a0b1c2d3e4f5a0b1c2d5", Known_E::Same, Known_E::New, false },
	{ "Доданий.txt", "a0b1c2d3e4f5a0b1c2d3e4f5a0b1c2d6", Known_E::Staged, Known_E::Staged, false },
};
inline constexpr uint32 kSame = 0u;
inline constexpr uint32 kChanged = 1u;
inline constexpr uint32 kNew = 2u;
inline constexpr uint32 kMetaChanged = 3u;
inline constexpr uint32 kMetaNew = 4u;
inline constexpr uint32 kStaged = 5u;
inline constexpr uint32 kAssetCount = 6u;
// What a command makes: a copy of each of the first three, two new files.
inline constexpr FStringLiteral kCopyGuids[] = {
	"b0b1c2d3e4f5a0b1c2d3e4f5a0b1c2d1", "b0b1c2d3e4f5a0b1c2d3e4f5a0b1c2d2", "b0b1c2d3e4f5a0b1c2d3e4f5a0b1c2d3"
};
inline constexpr FStringLiteral kImportGuids[] = {
	"c0b1c2d3e4f5a0b1c2d3e4f5a0b1c2d1", "c0b1c2d3e4f5a0b1c2d3e4f5a0b1c2d2"
};
inline constexpr FStringLiteral kBareGuids[] = {
	"d0b1c2d3e4f5a0b1c2d3e4f5a0b1c2d1", "d0b1c2d3e4f5a0b1c2d3e4f5a0b1c2d2", "d0b1c2d3e4f5a0b1c2d3e4f5a0b1c2d3"
};

inline constexpr FStringLiteral kFolder = "/Project/Камені";
inline constexpr FStringLiteral kNewFolder = "/Project/Скелі";
inline constexpr FStringLiteral kCopyFolder = "/Project/Копії";
inline constexpr FStringLiteral kImportFolder = "/Project/Привезене";
inline constexpr FStringLiteral kBareFolder = "/Project/Голі";
inline constexpr FStringLiteral kDocuments[] = { "/Project/Сцена.txt", "/Project/Світло.txt" };

[[nodiscard]] inline FString Join (FStringView Folder, FStringView Name)
{
	return FString::Format("{}/{}", Folder, Name);
}

// The name that git gives the file at MountPath.
[[nodiscard]] inline FString GetGitName (FStringView MountPath)
{
	constexpr FStringView kMount = "/Project";
	return "Content" + FString(MountPath.RightChop(kMount.Len()));
}

[[nodiscard]] inline assets::SGuid ToGuid (FStringView Text)
{
	return assets::SGuid::Parse(Text).value_or(assets::SGuid());
}

[[nodiscard]] inline FString GetSourceText (uint32 Asset, bool bChanged)
{
	return FString::Format("{}: {}\n", kAssets[Asset].Name, bChanged ? "друга версія, змінена" : "перша версія");
}

[[nodiscard]] inline FString GetMetaText (uint32 Asset, bool bChanged)
{
	const std::vector<FString> former =
		bChanged ? std::vector<FString> { "/Project/Давніше/Інша назва.txt" } : std::vector<FString>();
	return meta::MakeMetaText(ToGuid(kAssets[Asset].Guid), former);
}


// An operation, and all that is there when it begins.
struct Start_T
{
	assets::SAssetOp Op;
	Files_T Head;
	Files_T Other;
	Files_T Index;
	Files_T Work;
	std::vector<FString> Folders;   // that are there with no file in them
	Files_T Kept;                   // of an undo: by their names below Local/Assets/Undo, what the operation before it has kept
};


/**
 * A project on the disk, a model of git beside it and the engine's own writer. Files are left where a cell did not touch them, so
 * to begin a cell costs what the one before it changed.
 */
class LossTree_T
{
public:
	explicit LossTree_T (FStringView Name)
		: Tree(Name)
		, Git(Tree.Tree.ProjectDir())
		, Provider(Git, Tree.Tree / "Кошик")
		, Outside(Tree.Tree / "Звідси")
		, UndoRoot(Tree.Tree.ProjectDir() / "Local" / "Assets" / "Undo")
	{
		std::error_code ec;
		std::filesystem::create_directories(Provider.Bin, ec);
		std::filesystem::create_directories(Outside, ec);
		for (uint32 file = 0u; file < 5u; ++file)
		{
			EXPECT_TRUE(platform::WriteFileText(GetOutside(file), GetOutsideText(file)));
		}
		for (uint32 operation = 0u; operation < kOperations; ++operation)
		{
			Starts[operation] = MakeStart(static_cast<Operation_E>(operation));
		}
	}

	[[nodiscard]] const Start_T& GetStart (Operation_E Operation) const
	{
		return Starts[static_cast<uint32>(Operation)];
	}

	// Puts everything back to where Start begins, and gives the operation a name of its own.
	[[nodiscard]] assets::SAssetOp Begin (const Start_T& Start)
	{
		Tree.Writer.reset();
		Provider.OnLook = nullptr;
		Provider.OnFile = nullptr;
		Provider.Activity = assets::VcsActivity_E::Quiet;
		Provider.PatienceMs = 30000u;
		bEnding = false;
		if (Provider.Binned != 0u)
		{
			std::error_code ec;
			platform::RemoveTree(Provider.Bin);
			std::filesystem::create_directories(Provider.Bin, ec);
			Provider.Binned = 0u;
		}
		platform::RemoveTree(UndoRoot);
		platform::RemoveFile(Tree.Tree.ProjectDir() / "Local" / "Assets" / "OpJournal.log");
		for (const auto& [name, text] : Start.Kept)
		{
			EXPECT_TRUE(platform::WriteFileText(UndoRoot / name.ToPath(), text));
		}
		PutTree(Git.GetRoot(), Start);
		Git.Begin(Start.Head, Start.Other, Start.Index);
		Stash_T older { Start.Head, Start.Head, Start.Head };   // of everything that a cell may miss, and an hour old
		for (const auto& [name, text] : Start.Work)
		{
			older.Untracked.emplace(name, text);
		}
		for (const assets::SAssetOpStep& step : Start.Op.Steps)
		{
			older.Untracked.emplace(GetGitName(step.ToPath.IsEmpty() ? step.Path : step.ToPath), "давнє\n");
		}
		older.Time = ModelGit_T::GetNow() - 3600;
		Git.Stashes.push_back(std::move(older));
		assets::SAssetOp op = Start.Op;
		op.Id = assets::SGuid::NewRandom();
		MakeWriter();
		return op;
	}

	// As the next process would have it.
	void MakeWriter () { Tree.Writer = Tree.MakeWriter(true, &Provider, nullptr, &bEnding); }

	[[nodiscard]] assets::CAssetWriter& GetWriter () const { return *Tree.Writer; }

	[[nodiscard]] std::filesystem::path GetUndoFolder (const assets::SAssetOp& Op) const
	{
		return assets::GetUndoFolder(Tree.Tree.ProjectDir(), Op.Id);
	}

	// The files of Start in Root, and nothing else but Local and what is git's.
	static void PutTree (const std::filesystem::path& Root, const Start_T& Start)
	{
		const WorkTree_T now = ReadWorkTree(Root);
		std::set<std::filesystem::path> folders;
		for (const FString& folder : Start.Folders)
		{
			for (std::filesystem::path path = folder.ToPath(); !path.empty(); path = path.parent_path())
			{
				folders.insert(path);
			}
		}
		for (const auto& [name, text] : Start.Work)
		{
			for (std::filesystem::path path = name.ToPath().parent_path(); !path.empty(); path = path.parent_path())
			{
				folders.insert(path);
			}
		}
		for (const auto& [name, file] : now.Files)
		{
			if (!Start.Work.contains(name))
			{
				platform::RemoveFile(Root / name.ToPath());
			}
		}
		for (auto folder = now.Folders.rbegin(); folder != now.Folders.rend(); ++folder)
		{
			if (!folders.contains(folder->ToPath()))
			{
				platform::RemoveEmptyFolder(Root / folder->ToPath());
			}
		}
		for (const std::filesystem::path& folder : folders)
		{
			platform::MakeFolder(Root / folder);
		}
		for (const auto& [name, text] : Start.Work)
		{
			const auto found = now.Files.find(name);
			if (found == now.Files.end() || found->second.Text != text)
			{
				// Anew: another name of the file that is there may be somebody else's.
				platform::RemoveFile(Root / name.ToPath());
				EXPECT_TRUE(platform::WriteFileBytes(Root / name.ToPath(), text.View().AsBytes()));
			}
		}
	}

	[[nodiscard]] std::filesystem::path GetOutside (uint32 File) const
	{
		return Outside / FString::Format("Привезений {}.txt", File).ToPath();
	}

	[[nodiscard]] static FString GetOutsideText (uint32 File)
	{
		return FString::Format("привезений {}, з іншого місця\n", File);
	}

	meta::CWriterTree Tree;
	ModelGit_T Git;
	ModelProvider_T Provider;
	std::atomic<bool> bEnding = false;
	std::filesystem::path Outside;
	std::filesystem::path UndoRoot;

private:
	static void AddFile (
		Start_T& Out,
		FStringView MountPath,
		Known_E Known,
		bool bOnOther,
		FString First,
		FString Second)
	{
		const FString name = GetGitName(MountPath);
		const bool bCommitted = Known == Known_E::Same || Known == Known_E::Changed;
		if (bCommitted)
		{
			Out.Head.emplace(name, First);
			Out.Index.emplace(name, First);
			if (bOnOther)
			{
				Out.Other.emplace(name, First);
			}
		}
		else if (Known == Known_E::Staged)
		{
			Out.Index.emplace(name, First);
		}
		Out.Work.emplace(name, Known == Known_E::Changed ? std::move(Second) : std::move(First));
	}

	[[nodiscard]] static FString GetPlace (uint32 Asset) { return Join(kFolder, kAssets[Asset].Name); }
	[[nodiscard]] static FString GetPlaceOfMeta (uint32 Asset) { return GetPlace(Asset) + ".meta"; }

	// What Work holds of the file at MountPath.
	[[nodiscard]] static FString GetText (const Start_T& Start, FStringView MountPath)
	{
		const FString* const text = FindText(Start.Work, GetGitName(MountPath));
		return text != nullptr ? *text : FString();
	}

	[[nodiscard]] static assets::SAssetOpStep Rewrite (const Start_T& Start, const FString& MountPath, FString Text)
	{
		return meta::RewriteStep(MountPath, Text, GetText(Start, MountPath));
	}

	// The base of every start: a folder with the first Count assets, two documents beside it, and what no operation is about.
	[[nodiscard]] static Start_T MakeBase (uint32 Count)
	{
		Start_T start;
		start.Head.emplace(".gitignore", "Local/\n.*.tmp\n");
		start.Other = start.Index = start.Work = start.Head;
		for (uint32 asset = 0u; asset < Count; ++asset)
		{
			const Asset_T& one = kAssets[asset];
			AddFile(
				start, GetPlace(asset), one.Source, one.bOnOther, GetSourceText(asset, false),
				GetSourceText(asset, true));
			AddFile(
				start, GetPlaceOfMeta(asset), one.Meta, one.bOnOther, GetMetaText(asset, false),
				GetMetaText(asset, true));
		}
		AddFile(start, "/Project/Решта.txt", Known_E::Same, false, "решта, перша\n", FString());
		start.Other.emplace(GetGitName("/Project/Решта.txt"), "решта на іншій гілці\n");
		return start;
	}

	static void AddDocuments (Start_T& Out)
	{
		AddFile(Out, kDocuments[0], Known_E::Same, true, "сцена: Змінений, Новий\n", FString());
		AddFile(Out, kDocuments[1], Known_E::Changed, true, "світло: Змінений\n", "світло: Змінений, Новий, ще\n");
	}

	[[nodiscard]] Start_T MakeStart (Operation_E Operation)
	{
		using namespace assets;
		using enum EAssetOpStep;
		std::vector<SAssetOpStep> steps;
		const auto path = [&steps] (EAssetOpStep Kind, FStringView Path)
		{
			steps.push_back(meta::PathStep(Kind, Path));
		};
		const auto trash = [&] (const Start_T& Start, const FString& Path)
		{
			steps.push_back(meta::FileStep(Trash, Path, GetText(Start, Path)));
		};
		const auto finish = [&steps] (Start_T Start, FStringView Verb)
		{
			Start.Op = meta::MakeOp(std::move(steps));
			Start.Op.Verb = FString(Verb);
			return Start;
		};
		switch (Operation)
		{
			case Operation_E::DeleteOne:
			{
				Start_T start = MakeBase(kChanged + 1u);
				trash(start, GetPlace(kChanged));
				trash(start, GetPlaceOfMeta(kChanged));
				return finish(std::move(start), "delete");
			}
			case Operation_E::DeleteFolder:
			{
				Start_T start = MakeBase(kAssetCount);
				for (uint32 asset = 0u; asset < kAssetCount; ++asset)
				{
					trash(start, GetPlace(asset));
					trash(start, GetPlaceOfMeta(asset));
				}
				path(RemoveEmptyFolder, kFolder);
				return finish(std::move(start), "delete");
			}
			case Operation_E::RenameFolder:
			{
				Start_T start = MakeBase(kAssetCount);
				path(MakeFolder, kNewFolder);
				std::vector<SAssetOpStep> rewrites;
				for (uint32 asset = 0u; asset < kAssetCount; ++asset)
				{
					const FString to = Join(kNewFolder, kAssets[asset].Name);
					const FString text = GetText(start, GetPlaceOfMeta(asset));
					steps.push_back(meta::FileStep(Move, GetPlace(asset), GetText(start, GetPlace(asset)), to));
					steps.push_back(meta::FileStep(Move, GetPlaceOfMeta(asset), text, to + ".meta"));
					std::vector<FString> former;
					if (kAssets[asset].Meta == Known_E::Changed)
					{
						former.emplace_back("/Project/Давніше/Інша назва.txt");
					}
					former.push_back(GetPlace(asset));
					rewrites.push_back(meta::RewriteStep(
						to + ".meta", meta::MakeMetaText(ToGuid(kAssets[asset].Guid), std::move(former)), text));
				}
				std::ranges::move(rewrites, std::back_inserter(steps));
				path(RemoveEmptyFolder, kFolder);
				return finish(std::move(start), "rename");
			}
			case Operation_E::Duplicate:
			{
				Start_T start = MakeBase(kNew + 1u);
				path(MakeFolder, kCopyFolder);
				for (uint32 asset = 0u; asset <= kNew; ++asset)
				{
					steps.push_back(meta::WriteStep(
						Join(kCopyFolder, kAssets[asset].Name) + ".meta",
						meta::MakeMetaText(ToGuid(kCopyGuids[asset]))));
				}
				for (uint32 asset = 0u; asset <= kNew; ++asset)
				{
					steps.push_back(meta::CopyStep(
						GetPlace(asset), Join(kCopyFolder, kAssets[asset].Name), GetText(start, GetPlace(asset))));
				}
				return finish(std::move(start), "duplicate");
			}
			case Operation_E::ImportNew:
			{
				Start_T start = MakeBase(kSame + 1u);
				path(MakeFolder, kImportFolder);
				for (uint32 file = 0u; file < 2u; ++file)
				{
					steps.push_back(meta::WriteStep(
						Join(kImportFolder, GetImportName(file)) + ".meta",
						meta::MakeMetaText(ToGuid(kImportGuids[file]))));
				}
				for (uint32 file = 0u; file < 2u; ++file)
				{
					steps.push_back(meta::CopyStep(
						FString::FromPath(GetOutside(file)), Join(kImportFolder, GetImportName(file)),
						GetOutsideText(file)));
				}
				return finish(std::move(start), "import");
			}
			case Operation_E::ImportOver:
			{
				Start_T start = MakeBase(kNew + 1u);
				const FString made = Join(kFolder, GetImportName(1u));
				steps.push_back(meta::WriteStep(made + ".meta", meta::MakeMetaText(ToGuid(kImportGuids[1]))));
				for (uint32 asset = 0u; asset <= kNew; ++asset)
				{
					const FString before = GetText(start, GetPlace(asset));
					steps.push_back(meta::CopyStep(
						FString::FromPath(GetOutside(2u + asset)), GetPlace(asset), GetOutsideText(2u + asset),
						before.View()));
				}
				steps.push_back(meta::CopyStep(FString::FromPath(GetOutside(1u)), made, GetOutsideText(1u)));
				return finish(std::move(start), "import");
			}
			case Operation_E::UndoRename: return MakeUndo(MakeStart(Operation_E::RenameFolder));
			case Operation_E::UndoDeletion: return MakeUndo(MakeStart(Operation_E::DeleteFolder));
			case Operation_E::UndoImport:
			{
				Start_T start = MakeStart(Operation_E::ImportOver);
				const FString made = Join(kImportFolder, GetImportName(0u));
				steps = std::move(start.Op.Steps);
				steps.insert(
					steps.begin(),
					{
						meta::PathStep(MakeFolder, kImportFolder),
						meta::WriteStep(made + ".meta", meta::MakeMetaText(ToGuid(kImportGuids[0])))
					});
				steps.push_back(meta::CopyStep(FString::FromPath(GetOutside(0u)), made, GetOutsideText(0u)));
				return MakeUndo(finish(std::move(start), "import"));
			}
			case Operation_E::Replace:
			{
				Start_T start = MakeBase(kNew + 1u);
				AddDocuments(start);
				steps.push_back(Rewrite(start, FString(kDocuments[0]), "сцена: Сталий, Сталий\n"));
				steps.push_back(Rewrite(start, FString(kDocuments[1]), "світло: Сталий, Сталий, ще\n"));
				SAssetMeta taker;
				taker.Guid = ToGuid(kAssets[kSame].Guid);
				taker.Aliases = { ToGuid(kAssets[kChanged].Guid), ToGuid(kAssets[kNew].Guid) };
				FString text;
				EXPECT_TRUE(EmitMeta(taker, text));
				steps.push_back(Rewrite(start, GetPlaceOfMeta(kSame), std::move(text)));
				for (const uint32 asset : { kChanged, kNew })
				{
					trash(start, GetPlace(asset));
					trash(start, GetPlaceOfMeta(asset));
				}
				return finish(std::move(start), "consolidate");
			}
			case Operation_E::WriteInPlace:
			{
				Start_T start = MakeBase(kMetaChanged + 1u);
				AddDocuments(start);
				for (const uint32 asset : { kSame, kNew, kMetaChanged })
				{
					std::vector<FString> former { "/Project/Давніше/Інша назва.txt", "/Project/Давніше/Ще інша.txt" };
					steps.push_back(Rewrite(
						start, GetPlaceOfMeta(asset),
						meta::MakeMetaText(ToGuid(kAssets[asset].Guid), std::move(former))));
				}
				steps.push_back(Rewrite(start, FString(kDocuments[0]), "сцена: Змінений, Новий, і напис\n"));
				steps.push_back(Rewrite(start, FString(kDocuments[1]), "світло: Змінений, Новий, ще, і напис\n"));
				return finish(std::move(start), "set");
			}
			case Operation_E::NewMetas:
			{
				Start_T start = MakeBase(kSame + 1u);
				const Known_E known[] = { Known_E::Same, Known_E::New, Known_E::Staged };
				for (uint32 file = 0u; file < 3u; ++file)
				{
					const FString place = Join(kBareFolder, FString::Format("Голий {}.txt", file));
					AddFile(start, place, known[file], false, FString::Format("голий {}\n", file), FString());
					steps.push_back(meta::WriteStep(place + ".meta", meta::MakeMetaText(ToGuid(kBareGuids[file]))));
				}
				return finish(std::move(start), "create-meta");
			}
		}
		return {};
	}

	[[nodiscard]] static FString GetImportName (uint32 File) { return FString::Format("Привезений {}.txt", File); }

	// Runs the operation of Start in the editor's way, and takes it back.
	[[nodiscard]] Start_T MakeUndo (Start_T Start)
	{
		const assets::SAssetOp op = Begin(Start);
		FString why;
		assets::SAssetWriteReport report;
		EXPECT_TRUE(assets::KeepForUndo(op, Tree.Mounts, GetUndoFolder(op), why)) << why.CStr();
		EXPECT_EQ(GetWriter().Run(op, report).Error, assets::EVcsError::None);
		std::optional<assets::SAssetOp> undo = assets::MakeInverseOp(op, report, GetUndoFolder(op), why);
		EXPECT_TRUE(undo.has_value()) << why.CStr();
		Start.Op = std::move(undo).value_or(assets::SAssetOp());
		const WorkTree_T work = ReadWorkTree(Git.GetRoot());
		Start.Work = GetTexts(work);
		Start.Folders.assign(work.Folders.begin(), work.Folders.end());
		Start.Kept = GetTexts(ReadWorkTree(UndoRoot));
		return Start;
	}

	Start_T Starts[kOperations];
};
}
