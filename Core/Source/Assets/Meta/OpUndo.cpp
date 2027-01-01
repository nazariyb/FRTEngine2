#include "Assets/Meta/OpUndo.h"

#include <algorithm>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Assets/Discovery/Mounts.h"
#include "Assets/FileHash.h"
#include "Assets/Meta/AssetWriter.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Meta/OpWatch.h"
#include "Assets/MountPaths.h"
#include "Assets/Registry/RegistryView.h"
#include "Containers/StringMap.h"
#include "Log/Log.h"
#include "Platform/FileMove.h"
#include "Platform/FileSystem.h"
#include "Unicode/DisplayText.h"


namespace frt::assets
{
namespace
{
constexpr FStringLiteral kUndoVerb = "undo ";
constexpr FStringLiteral kKeptPrefix = "Local/Assets/Undo/";   // GetUndoDir, from the owner root
// The file in which an undo folder says what is nowhere else (NoteOnlyCopies): a sentence for whoever finds the folder, then a
// line for each file, its name there, a tab, and where it belongs, from the owner root. No kept file has such a name.
constexpr const char* kOnlyCopiesName = "only-here.txt";
constexpr FStringLiteral kOnlyCopiesHead =
	"The files that are named here are nowhere else. Copy those that you need to their place, and delete this folder.\n";

[[nodiscard]] std::filesystem::path GetUndoDir (const std::filesystem::path& OwnerRoot)
{
	return GetMountAssetsLocalDir(OwnerRoot) / "Undo";
}

// What UndoFolder says of its files: the name of each and a place of it, one after the other those of one name.
[[nodiscard]] std::vector<std::pair<FString, FString>> ReadOnlyCopies (const std::filesystem::path& UndoFolder)
{
	std::vector<std::pair<FString, FString>> files;
	const FString note = platform::ReadFileText(UndoFolder / kOnlyCopiesName).value_or(FString());
	for (const FStringView line : note.View().Split('\n', EStringSplit::SkipEmpty))
	{
		if (const SStringSplit parts = line.SplitFirst('\t'))
		{
			files.emplace_back(FString(parts.Left), FString(parts.Right));
		}
	}
	return files;
}

[[nodiscard]] bool WriteOnlyCopies (
	const std::filesystem::path& UndoFolder,
	std::span<const std::pair<FString, FString>> Files,
	FString* OutError)
{
	FString text(kOnlyCopiesHead);
	for (const auto& [name, place] : Files)
	{
		text.AppendFormat("{}\t{}\n", name, place);
	}
	return platform::WriteFileAtomic(UndoFolder / kOnlyCopiesName, text.View(), false, OutError);
}

/**
 * An operation has the name UndoFolder for its own files, and an attempt that was given up may have left some there: the steps
 * of the next one are others. What is nowhere else goes with the folder to another name, by which nobody asks for it but a
 * person. False with the reason: neither could be done, and the folder is as it was.
 */
[[nodiscard]] bool MakeRoom (const std::filesystem::path& UndoFolder, FString& OutError)
{
	const std::filesystem::path undoDir = UndoFolder.parent_path();
	if (!platform::Stat(UndoFolder).has_value()
		|| (RemoveUndoFolder(undoDir.parent_path().parent_path().parent_path(), UndoFolder)
			&& (!platform::Stat(UndoFolder).has_value() || platform::RemoveTree(UndoFolder, &OutError))))
	{
		return true;
	}
	return OutError.IsEmpty()
		&& platform::MoveFolderNoReplace(UndoFolder, undoDir / SGuid::NewRandom().ToString().ToPath(), &OutError);
}

[[nodiscard]] std::filesystem::path GetKeptFile (const std::filesystem::path& UndoFolder, size_t Step)
{
	return UndoFolder / FString::Format("{}", Step).ToPath();
}

// The operation whose folder holds what Path, a copy's source, names, if it is in one: also by an absolute path, as an
// earlier engine named it.
[[nodiscard]] std::optional<SGuid> GetKeeper (FStringView Path)
{
	return SGuid::Parse(FString::FromPath(Path.ToPath().parent_path().filename()));
}


[[nodiscard]] bool IsWrite (const SAssetOpStep& Step) noexcept
{
	return Step.Kind == EAssetOpStep::WriteFile || Step.Kind == EAssetOpStep::CopyFile;
}

[[nodiscard]] const FString& GetTarget (const SAssetOpStep& Step) noexcept
{
	return Step.Kind == EAssetOpStep::CopyFile ? Step.ToPath : Step.Path;
}

// Whether the step takes bytes away that an undo brings back.
[[nodiscard]] bool TakesBytesAway (const SAssetOpStep& Step) noexcept
{
	return Step.Kind == EAssetOpStep::Trash || (IsWrite(Step) && Step.Prior == EAssetOpPrior::Holds);
}

// The asset whose file Path is: of a meta, its source's path.
[[nodiscard]] FString GetAsset (FStringView Path)
{
	return FString(GetMetaSource(Path).value_or(Path));
}

[[nodiscard]] bool IsFile (const std::filesystem::path& Path)
{
	const std::optional<platform::SFileStat> stat = platform::Stat(Path);
	return stat.has_value() && !stat->bDirectory;
}

// Whether the journal takes the undo of Op, whose new files are those that Op deletes: the first frame names them all, and
// for a file that comes back beside a meta that stayed, or the other way round, that one too.
[[nodiscard]] bool FitsUndo (const SAssetOp& Op, const CMountTable& Mounts)
{
	SOpJournalEntry back;
	back.Op.Verb = FString::Format("{}{}", FStringView(kUndoVerb), Op.Verb);
	FStringSetIgnoreCase trashed;
	for (const SAssetOpStep& step : Op.Steps)
	{
		if (step.Kind == EAssetOpStep::Trash && trashed.insert(step.Path).second)
		{
			back.AddFiles.push_back(step.Path);
		}
	}
	for (size_t index = 0u, count = back.AddFiles.size(); index < count; ++index)
	{
		const FString& file = back.AddFiles[index];
		FString pair = GetMetaSource(file).has_value() ? FString(*GetMetaSource(file)) : GetMetaPath(file);
		if (trashed.contains(pair))
		{
			continue;
		}
		const std::optional<std::filesystem::path> path = Mounts.FromMountPath(pair);
		if (path.has_value() && IsFile(*path))
		{
			back.AddFiles.push_back(std::move(pair));
		}
	}
	return FitsOpJournal(back);
}
}


std::filesystem::path GetUndoFolder (const std::filesystem::path& OwnerRoot, const SGuid& Id)
{
	return GetUndoDir(OwnerRoot) / Id.ToString().ToPath();
}

bool IsKeptFile (FStringView Path)
{
	if (!Path.StartsWith(kKeptPrefix))
	{
		return false;
	}
	// Exactly an op's id and a step's number: the journal is a file like any other, and leads nowhere else.
	const FStringView place = Path.RightChop(FStringView(kKeptPrefix).Len());
	const uint32 slash = place.Find('/');
	const std::span<const uint8> step =
		slash != FStringView::NotFound ? place.RightChop(slash + 1u).AsBytes() : std::span<const uint8>();
	return !step.empty() && SGuid::Parse(place.Left(slash)).has_value()
		&& std::all_of(step.begin(), step.end(), [] (uint8 Digit) { return Digit >= '0' && Digit <= '9'; });
}

std::optional<std::filesystem::path> GetKeptFilePath (const SAssetOpStep& Copy, const CMountTable& Mounts)
{
	FStringView mountName;
	FStringView relative;
	const SMount* mount = SplitMountPath(Copy.ToPath, mountName, relative) ? Mounts.Find(mountName) : nullptr;
	return mount != nullptr && IsKeptFile(Copy.Path)
		? std::optional<std::filesystem::path>(mount->OwnerRoot / Copy.Path.ToPath())
		: std::nullopt;
}

bool KeepForUndo (
	const SAssetOp& Op,
	const CMountTable& Mounts,
	const std::filesystem::path& UndoFolder,
	FString& OutWhy)
{
	OutWhy.Clear();
	if (!FitsUndo(Op, Mounts))
	{
		OutWhy = FString::Format("'{}' could not be undone: too many files for one operation: do it in parts", Op.Verb);
		return false;
	}
	FString error;
	if (!MakeRoom(UndoFolder, error))
	{
		OutWhy = FString::Format(
			"'{}' cannot be kept for an undo, so nothing was done: {}", Op.Verb, unicode::ToDisplayText(error));
		return false;
	}
	bool bKept = true;
	TStringMapIgnoreCase<FString> movedFrom;
	bool bFolder = false;
	const FString* file = nullptr;
	for (size_t index = 0u; bKept && index < Op.Steps.size(); ++index)
	{
		const SAssetOpStep& step = Op.Steps[index];
		if (step.Kind == EAssetOpStep::Move)
		{
			movedFrom.emplace(step.ToPath, step.Path);
			continue;
		}
		if (!TakesBytesAway(step))
		{
			continue;
		}
		// Under the name that the file has before the op.
		file = &GetTarget(step);
		if (const auto moved = movedFrom.find(*file); moved != movedFrom.end())
		{
			file = &moved->second;
		}
		const std::optional<std::filesystem::path> path = Mounts.FromMountPath(*file);
		if (!path.has_value() || !IsFile(*path))
		{
			continue;   // not as it was planned: the writer says so
		}
		if (!bFolder)
		{
			bFolder = true;
			bKept = platform::MakeFolder(UndoFolder, &error);
		}
		bKept = bKept && platform::LinkOrCopyFile(*path, GetKeptFile(UndoFolder, index), &error);
	}
	if (!bKept)
	{
		OutWhy = FString::Format(
			"'{}' cannot be kept for an undo, so nothing was done: {}",
			file != nullptr ? unicode::ToDisplayText(*file) : FString(Op.Verb), unicode::ToDisplayText(error));
		platform::RemoveTree(UndoFolder);   // all of it was made just now, of files that are where they were
	}
	return bKept;
}

std::optional<SAssetOp> MakeInverseOp (
	const SAssetOp& Finished,
	const SAssetWriteReport& Report,
	const std::filesystem::path& UndoFolder,
	FString& OutWhy)
{
	OutWhy.Clear();
	if (Report.bLeftUnfinished || Report.Results.size() != Finished.Steps.size())
	{
		OutWhy = FString::Format("the operation '{}' is not finished", Finished.Verb);
		return std::nullopt;
	}

	// An asset and its meta go back together: where the op left one of the two as somebody else had made it, neither does.
	// By the fold, as the registry pairs them.
	FStringSetIgnoreCase left;
	const FString* leftFile = nullptr;
	for (size_t index = 0u; index < Finished.Steps.size(); ++index)
	{
		const SAssetOpStep& step = Finished.Steps[index];
		if (Report.Results[index] == AssetStepResult_E::Skipped && step.Kind != EAssetOpStep::MakeFolder
			&& step.Kind != EAssetOpStep::RemoveEmptyFolder)
		{
			leftFile = &GetTarget(step);
			left.insert(GetAsset(*leftFile));
			if (step.Kind == EAssetOpStep::Move)
			{
				left.insert(GetAsset(step.ToPath));
			}
		}
	}
	const auto ran = [&] (size_t Index)
	{
		const SAssetOpStep& step = Finished.Steps[Index];
		return Report.Results[Index] == AssetStepResult_E::Ran && !left.contains(GetAsset(GetTarget(step)))
			&& (step.Kind != EAssetOpStep::Move || !left.contains(GetAsset(step.ToPath)));
	};
	TStringMapIgnoreCase<FString> movedFrom;                // by the path it was moved to
	TStringMapIgnoreCase<hash::SContentHash> writtenHash;   // what a write left at its target
	for (size_t index = 0u; index < Finished.Steps.size(); ++index)
	{
		const SAssetOpStep& step = Finished.Steps[index];
		if (!ran(index))
		{
			continue;
		}
		if (step.Kind == EAssetOpStep::Move)
		{
			movedFrom.emplace(step.ToPath, step.Path);
		}
		else if (IsWrite(step))
		{
			writtenHash.emplace(
				GetTarget(step), step.Kind == EAssetOpStep::WriteFile ? hash::HashContent(step.Bytes) : step.Hash);
		}
	}

	std::vector<SAssetOpStep> folders;
	std::vector<SAssetOpStep> movesBack;
	std::vector<SAssetOpStep> earlierBytes;
	std::vector<SAssetOpStep> copiesBack;
	std::vector<SAssetOpStep> trash;
	std::vector<SAssetOpStep> emptied;
	FStringSetIgnoreCase takenFolders;   // which somebody else was faster to remove
	bool bDidSomething = false;
	for (size_t index = 0u; index < Finished.Steps.size(); ++index)
	{
		const SAssetOpStep& step = Finished.Steps[index];
		// Somebody else took the emptied folder away first, as git does with one that it takes the last file out of.
		const bool bFolderGone =
			step.Kind == EAssetOpStep::RemoveEmptyFolder && Report.Results[index] == AssetStepResult_E::AlreadySo;
		if (!ran(index) && !bFolderGone)
		{
			continue;
		}
		bDidSomething = bDidSomething || !bFolderGone;
		SAssetOpStep back;
		if (TakesBytesAway(step))
		{
			const std::filesystem::path kept = GetKeptFile(UndoFolder, index);
			back.Kind = EAssetOpStep::CopyFile;
			back.Path = FString::Format("{}{}/{}", FStringView(kKeptPrefix), Finished.Id.ToString(), index);
			back.Hash = step.Kind == EAssetOpStep::Trash ? step.Hash : step.PriorHash;
			if (!back.Hash.IsValid())
			{
				back.Hash = HashFileStable(kept).value_or(hash::SContentHash());
			}
			if (!back.Hash.IsValid() || !IsFile(kept))
			{
				OutWhy = FString::Format("what '{}' held before was not kept", unicode::ToDisplayText(GetTarget(step)));
				return std::nullopt;
			}
		}
		switch (step.Kind)
		{
			case EAssetOpStep::WriteFile:
			case EAssetOpStep::CopyFile:
			{
				const FString& target = GetTarget(step);
				const hash::SContentHash& written = writtenHash.find(target)->second;
				if (step.Prior == EAssetOpPrior::Holds)
				{
					const auto moved = movedFrom.find(target);
					back.ToPath = moved != movedFrom.end() ? moved->second : target;
					back.Prior = EAssetOpPrior::Holds;
					back.PriorHash = written;
					earlierBytes.push_back(std::move(back));
				}
				else
				{
					back.Kind = EAssetOpStep::Trash;
					back.Path = target;
					back.Hash = written;
					trash.push_back(std::move(back));
				}
				break;
			}
			case EAssetOpStep::Move:
			{
				const auto written = writtenHash.find(step.ToPath);
				back.Kind = EAssetOpStep::Move;
				back.Path = step.ToPath;
				back.ToPath = step.Path;
				back.Hash = written != writtenHash.end() ? written->second : step.Hash;
				movesBack.push_back(std::move(back));
				break;
			}
			case EAssetOpStep::Trash:
				back.ToPath = step.Path;
				copiesBack.push_back(std::move(back));
				break;
			case EAssetOpStep::MakeFolder:
				back.Kind = EAssetOpStep::RemoveEmptyFolder;
				back.Path = step.Path;
				emptied.push_back(std::move(back));
				break;
			case EAssetOpStep::RemoveEmptyFolder:
				back.Kind = EAssetOpStep::MakeFolder;
				back.Path = step.Path;
				folders.push_back(std::move(back));
				if (bFolderGone)
				{
					takenFolders.insert(step.Path);
				}
				break;
		}
	}
	// The op made a folder before those in it, and removed it after them.
	std::reverse(folders.begin(), folders.end());
	std::reverse(emptied.begin(), emptied.end());
	// Whoever takes an emptied folder away takes those above it too: each is made again unless it is there.
	std::vector<SAssetOpStep> withParents;
	FStringSetIgnoreCase made;
	for (SAssetOpStep& folder : folders)
	{
		std::vector<FStringView> parents;
		for (FStringView path = GetMountPathParent(folder.Path);
			takenFolders.contains(folder.Path) && !GetMountPathParent(path).IsEmpty(); path = GetMountPathParent(path))
		{
			parents.push_back(path);
		}
		for (size_t i = parents.size(); i-- > 0u;)
		{
			if (made.insert(FString(parents[i])).second)
			{
				SAssetOpStep& parent = withParents.emplace_back();
				parent.Kind = EAssetOpStep::MakeFolder;
				parent.Path = FString(parents[i]);
			}
		}
		if (made.insert(folder.Path).second)
		{
			withParents.push_back(std::move(folder));
		}
	}
	folders = std::move(withParents);
	// A source goes before its meta: a crash between them leaves a meta without its file, which nobody takes for a new asset.
	std::stable_partition(
		trash.begin(), trash.end(), [] (const SAssetOpStep& Step) { return !GetMetaSource(Step.Path).has_value(); });

	SAssetOp inverse;
	inverse.Id = SGuid::NewRandom();
	inverse.bInverse = true;
	const FStringView verb = Finished.Verb.View();
	inverse.Verb = verb.StartsWith(kUndoVerb)
		? FString(verb.RightChop(FStringView(kUndoVerb).Len()))
		: FString::Format("{}{}", FStringView(kUndoVerb), verb);
	for (std::vector<SAssetOpStep>* steps : { &folders, &movesBack, &earlierBytes, &copiesBack, &trash, &emptied })
	{
		inverse.Steps.insert(
			inverse.Steps.end(), std::make_move_iterator(steps->begin()), std::make_move_iterator(steps->end()));
	}
	if (!bDidSomething || inverse.Steps.empty())
	{
		OutWhy = leftFile == nullptr
			? FString::Format("the operation '{}' changed nothing", Finished.Verb)
			: FString::Format(
				"'{}' was changed by somebody else while the operation '{}' ran",
				unicode::ToDisplayText(*leftFile), Finished.Verb);
		return std::nullopt;
	}
	return inverse;
}

FString FindTakenIdentity (const SAssetOp& Op, const CMountTable& Mounts, const CRegistryView& View)
{
	FStringSetIgnoreCase leaving;   // files that the op itself takes away
	FStringSetIgnoreCase coming;    // and those that it brings
	for (const SAssetOpStep& step : Op.Steps)
	{
		if (step.Kind == EAssetOpStep::Move || step.Kind == EAssetOpStep::Trash)
		{
			leaving.insert(step.Path);
		}
		if (step.Kind == EAssetOpStep::Move || IsWrite(step))
		{
			coming.insert(step.Kind == EAssetOpStep::Move ? step.ToPath : GetTarget(step));
		}
	}
	const auto isThere = [&Mounts] (FStringView MountPath)
	{
		const std::optional<std::filesystem::path> path = Mounts.FromMountPath(MountPath);
		return path.has_value() && platform::Stat(*path).has_value();
	};
	for (const SAssetOpStep& step : Op.Steps)
	{
		const FString& target = GetTarget(step);
		const std::optional<FStringView> source = IsWrite(step) ? GetMetaSource(target) : std::nullopt;
		// A meta that comes back without its file takes the identity from nobody.
		if (!source.has_value() || step.Prior != EAssetOpPrior::Absent
			|| (!coming.contains(FString(*source)) && !isThere(*source)))
		{
			continue;
		}
		FString text;
		if (step.Kind == EAssetOpStep::WriteFile)
		{
			text = FString(FStringView(reinterpret_cast<const char*>(step.Bytes.data()), step.Bytes.size()));
		}
		else
		{
			const std::optional<std::filesystem::path> kept = GetKeptFilePath(step, Mounts);
			const std::filesystem::path path =
				kept.has_value() ? *kept : Mounts.FromMountPath(step.Path).value_or(step.Path.ToPath());
			const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(path);
			if (!bytes.has_value())
			{
				continue;   // the writer says that it is gone
			}
			text = FString(FStringView(reinterpret_cast<const char*>(bytes->data()), bytes->size()));
		}
		SMetaParseResult parsed;
		ParseMeta(text, parsed);
		if (parsed.State != EMetaParseState::Ok)
		{
			continue;
		}
		bool bRedirected = false;
		const std::optional<SRecordId> record = View.Find(SAssetId { parsed.Meta.Guid }, &bRedirected);
		SAssetData data;
		if (!record.has_value() || bRedirected || !View.GetRecord(*record, data))
		{
			continue;
		}
		const FString& holder = data.MountPath;
		if (!SStringEqualIgnoreCase {}(holder, *source) && !leaving.contains(holder))
		{
			return holder;
		}
	}
	return {};
}

bool IsTrashedInBin (const SAssetOp& Undo, const CMountTable& Mounts)
{
	constexpr size_t kMostAsked = 64u;
	std::vector<const SAssetOpStep*> trashed;
	for (const SAssetOpStep& step : Undo.Steps)
	{
		// What was replaced is copied back over a file, and never was in the Bin.
		if (step.Kind == EAssetOpStep::CopyFile && step.Prior == EAssetOpPrior::Absent && IsKeptFile(step.Path))
		{
			trashed.push_back(&step);
		}
	}
	const std::optional<std::filesystem::path> first =
		!trashed.empty() ? GetKeptFilePath(*trashed.front(), Mounts) : std::nullopt;
	if (!first.has_value())
	{
		return false;
	}
	const KeptNames_T names(first->parent_path().parent_path());
	const size_t stride = (trashed.size() + kMostAsked - 1u) / kMostAsked;
	for (size_t index = 0u; index < trashed.size(); index += stride)
	{
		const std::optional<std::filesystem::path> kept = GetKeptFilePath(*trashed[index], Mounts);
		const std::optional<platform::SFileStat> stat = kept.has_value() ? platform::Stat(*kept) : std::nullopt;
		const std::optional<std::filesystem::path> place = Mounts.FromMountPath(trashed[index]->ToPath);
		if (!stat.has_value() || !place.has_value() || platform::GetFileIdentity(*place) == stat->Identity
			|| !names.HasNameElsewhere(*kept))
		{
			return false;
		}
	}
	return true;
}


KeptNames_T::KeptNames_T (const std::filesystem::path& UndoDir)
{
	platform::EnumerateDirectory(UndoDir, [&] (const platform::SDirectoryEntry& Folder)
	{
		if (!Folder.Stat.bDirectory || Folder.bNameSurrogate)
		{
			return;
		}
		platform::EnumerateDirectory(
			UndoDir / Folder.Name.ToPath(),
			[&] (const platform::SDirectoryEntry& Entry) { ++Names[Entry.Stat.Identity]; });
	});
}

bool KeptNames_T::HasNameElsewhere (const std::filesystem::path& File) const
{
	const std::optional<platform::SFileIdentity> identity = platform::GetFileIdentity(File);
	const auto known = identity.has_value() ? Names.find(*identity) : Names.end();
	std::error_code ec;
	const uintmax_t all = std::filesystem::hard_link_count(File, ec);
	return !ec && known != Names.end() && all > known->second;
}

std::vector<std::filesystem::path> KeptNames_T::FindAll (const std::filesystem::path& UndoFolder)
{
	std::vector<std::pair<uint32, std::filesystem::path>> files;   // by the number of the step, the others behind all
	platform::EnumerateDirectory(UndoFolder, [&] (const platform::SDirectoryEntry& Entry)
	{
		const std::optional<uint32> step = Entry.Name.ToUInt32();
		if (!Entry.Stat.bDirectory && (step.has_value() || Entry.Name.StartsWith(kSecondPrefix)))
		{
			files.emplace_back(step.value_or(~0u), UndoFolder / Entry.Name.ToPath());
		}
	});
	std::ranges::sort(files);
	std::vector<std::filesystem::path> all;
	for (auto& [step, file] : files)
	{
		all.push_back(std::move(file));
	}
	return all;
}

std::vector<std::filesystem::path> KeptNames_T::FindOnlyCopies (const std::filesystem::path& UndoFolder) const
{
	std::vector<std::filesystem::path> files = FindAll(UndoFolder);
	std::erase_if(files, [this] (const std::filesystem::path& File) { return HasNameElsewhere(File); });
	return files;
}

bool NoteOnlyCopies (
	const std::filesystem::path& OwnerRoot,
	const std::filesystem::path& UndoFolder,
	std::span<const OnlyCopy_D> Files,
	bool bAdds,
	FString* OutError)
{
	const std::filesystem::path note = UndoFolder / kOnlyCopiesName;
	std::vector<std::pair<FString, FString>> entries = bAdds ? ReadOnlyCopies(UndoFolder) : decltype(entries)();
	if (Files.empty())
	{
		return bAdds || !platform::Stat(note).has_value() || platform::RemoveFile(note, OutError);
	}
	const std::vector<std::pair<FString, FString>> said = entries;
	for (const OnlyCopy_D& file : Files)
	{
		// Whoever has named it before may have known more places.
		const FString name = FString::FromPath(file.File.filename());
		if (std::ranges::contains(said, name, &std::pair<FString, FString>::first))
		{
			continue;
		}
		if (file.Places.empty())
		{
			entries.emplace_back(name, FString());
		}
		for (const std::filesystem::path& place : file.Places)
		{
			const std::filesystem::path relative = place.lexically_relative(OwnerRoot);   // none from another volume
			entries.emplace_back(name, FString::FromPath(relative.empty() ? place : relative, EPathStyle::Generic));
		}
	}
	return WriteOnlyCopies(UndoFolder, entries, OutError);
}

bool NoteAllOnlyCopies (const std::filesystem::path& OwnerRoot, FString* OutError)
{
	const std::filesystem::path dir = GetUndoDir(OwnerRoot);
	const KeptNames_T names(dir);
	std::vector<std::filesystem::path> folders;
	platform::EnumerateDirectory(dir, [&] (const platform::SDirectoryEntry& Entry)
	{
		if (SGuid::Parse(Entry.Name).has_value() && Entry.Stat.bDirectory && !Entry.bNameSurrogate)
		{
			folders.push_back(dir / Entry.Name.ToPath());
		}
	});
	for (const std::filesystem::path& folder : folders)
	{
		std::vector<OnlyCopy_D> files;
		for (std::filesystem::path& file : names.FindOnlyCopies(folder))
		{
			files.push_back({ std::move(file), {} });
		}
		if (!NoteOnlyCopies(OwnerRoot, folder, files, true, OutError))
		{
			return false;
		}
	}
	return true;
}


namespace
{
/**
 * What UndoFolder has that is nowhere else, by what it says of itself; nullopt: nothing. A person looks for his picture and not
 * for the settings beside it, so a .meta is named only where there is nothing else. bWrites: takes back what is said of files
 * that are where they belong again.
 */
[[nodiscard]] std::optional<KeptFolder_D> FindKept (
	const std::filesystem::path& OwnerRoot,
	const std::filesystem::path& UndoFolder,
	bool bWrites)
{
	std::vector<std::pair<FString, FString>> left;   // of each its name in the folder, and where it belongs
	if (const std::vector<std::pair<FString, FString>> files = ReadOnlyCopies(UndoFolder); !files.empty())
	{
		const KeptNames_T names(UndoFolder.parent_path());
		std::vector<std::pair<FString, FString>> stay;
		for (size_t begin = 0u; begin < files.size();)
		{
			const std::filesystem::path file = UndoFolder / files[begin].first.ToPath();
			bool bHandedOn = !IsFile(file) || names.HasNameElsewhere(file);
			size_t end = begin;
			for (; end < files.size() && files[end].first == files[begin].first; ++end)
			{
				const std::filesystem::path place = OwnerRoot / files[end].second.ToPath();
				bHandedOn = bHandedOn
					|| (!files[end].second.IsEmpty()
						&& (HaveSameBytes(file, place)
							|| (GetMetaSource(files[end].second).has_value() && SaysNoMoreThan(file, place))));
			}
			if (!bHandedOn)
			{
				left.push_back(files[begin]);
				stay.insert(stay.end(), files.begin() + begin, files.begin() + end);
			}
			begin = end;
		}
		if (bWrites && !left.empty() && stay.size() != files.size())
		{
			(void)WriteOnlyCopies(UndoFolder, stay, nullptr);   // the others are where they belong again
		}
	}
	if (left.empty())
	{
		return std::nullopt;
	}
	const auto isMeta = [] (const std::pair<FString, FString>& File) { return GetMetaSource(File.second).has_value(); };
	const size_t metas = static_cast<size_t>(std::ranges::count_if(left, isMeta));
	const size_t others = left.size() - metas;
	const std::pair<FString, FString>& named = others != 0u ? *std::ranges::find_if_not(left, isMeta) : left.front();
	KeptFolder_D kept { UndoFolder };
	if (!named.second.IsEmpty())
	{
		kept.Place = OwnerRoot / named.second.ToPath();
	}
	kept.Why = FString::Format(
		"'{}' stays: it has the only copy of '{}'{}",
		unicode::ToDisplayText(FString::FromPath(UndoFolder.lexically_relative(OwnerRoot), EPathStyle::Generic)),
		unicode::ToDisplayText(named.second.IsEmpty() ? named.first : named.second),
		left.size() > 1u ? FString::Format(" and {} more", left.size() - 1u) : FString());
	if (others != 0u && metas != 0u)
	{
		kept.Why.AppendFormat(
			", {} file{} and {} .meta{} in all", others, others == 1u ? "" : "s", metas, metas == 1u ? "" : "s");
	}
	return kept;
}

[[nodiscard]] std::optional<KeptFolder_D> RemoveOrKeep (
	const std::filesystem::path& OwnerRoot,
	const std::filesystem::path& UndoFolder)
{
	std::optional<KeptFolder_D> kept = FindKept(OwnerRoot, UndoFolder, true);
	if (kept.has_value())
	{
		log::Warning(log::Assets, "{}.", kept->Why);
		return kept;
	}
	FString error;
	if (!platform::RemoveTree(UndoFolder, &error))
	{
		log::Info(log::Assets, "Kept for an undo that cannot come any more, and not removed: {}", error);
	}
	return std::nullopt;
}

// The folders of operations in OwnerRoot that Unfinished does not need.
[[nodiscard]] std::vector<std::filesystem::path> ListUnneeded (
	const std::filesystem::path& OwnerRoot,
	const std::optional<SOpJournalEntry>& Unfinished)
{
	const std::filesystem::path dir = GetUndoDir(OwnerRoot);
	// Somebody may have put a link in its place: what lies behind it is not known to be the engine's.
	bool bLink = false;
	platform::EnumerateDirectory(dir.parent_path(), [&] (const platform::SDirectoryEntry& Entry)
	{
		bLink = bLink || (Entry.bNameSurrogate && SPathEqual {}(Entry.Name, FString::FromPath(dir.filename())));
	});
	if (bLink)
	{
		return {};
	}
	std::vector<SGuid> needed;
	if (Unfinished.has_value())
	{
		needed.push_back(Unfinished->Op.Id);
		for (const SAssetOpStep& step : Unfinished->Op.Steps)
		{
			if (const std::optional<SGuid> keeper =
				step.Kind == EAssetOpStep::CopyFile ? GetKeeper(step.Path) : std::nullopt;
				keeper.has_value())
			{
				needed.push_back(*keeper);
			}
		}
	}
	std::vector<std::filesystem::path> gone;
	platform::EnumerateDirectory(dir, [&] (const platform::SDirectoryEntry& Entry)
	{
		const std::optional<SGuid> id = SGuid::Parse(Entry.Name);
		if (id.has_value() && Entry.Stat.bDirectory && !Entry.bNameSurrogate
			&& std::find(needed.begin(), needed.end(), *id) == needed.end())
		{
			gone.push_back(dir / Entry.Name.ToPath());
		}
		return true;
	});
	return gone;
}
}


bool RemoveUndoFolder (const std::filesystem::path& OwnerRoot, const std::filesystem::path& UndoFolder, FString* OutWhy)
{
	std::optional<KeptFolder_D> kept = RemoveOrKeep(OwnerRoot, UndoFolder);
	if (kept.has_value() && OutWhy != nullptr)
	{
		*OutWhy = std::move(kept->Why);
	}
	return !kept.has_value();
}

std::vector<KeptFolder_D> EmptyUndoFolders (
	const std::filesystem::path& OwnerRoot,
	const std::optional<SOpJournalEntry>& Unfinished)
{
	std::vector<KeptFolder_D> stay;
	for (const std::filesystem::path& folder : ListUnneeded(OwnerRoot, Unfinished))
	{
		if (std::optional<KeptFolder_D> kept = RemoveOrKeep(OwnerRoot, folder); kept.has_value())
		{
			stay.push_back(std::move(*kept));
		}
	}
	return stay;
}

std::vector<KeptFolder_D> FindKeptFolders (
	const std::filesystem::path& OwnerRoot,
	const std::optional<SOpJournalEntry>& Unfinished)
{
	std::vector<KeptFolder_D> stay;
	for (const std::filesystem::path& folder : ListUnneeded(OwnerRoot, Unfinished))
	{
		if (std::optional<KeptFolder_D> kept = FindKept(OwnerRoot, folder, false); kept.has_value())
		{
			stay.push_back(std::move(*kept));
		}
	}
	return stay;
}

SDiagnostic MakeKeptFolderProblem (
	const KeptFolder_D& Folder,
	const std::filesystem::path& OwnerRoot,
	const CMountTable& Mounts)
{
	SDiagnostic problem;
	problem.Severity = ESeverity::Warning;
	problem.Subject = !Folder.Place.empty() ? Mounts.ToMountPath(Folder.Place).value_or(FString()) : FString();
	for (const SMount& mount : Mounts.GetMounts())
	{
		if (problem.Subject.IsEmpty() && platform::NormalizePath(mount.OwnerRoot) == platform::NormalizePath(OwnerRoot))
		{
			problem.Subject = mount.GetRootMountPath();
		}
	}
	problem.File = FString::FromPath(Folder.Folder.lexically_relative(OwnerRoot), EPathStyle::Generic);
	problem.Message = Folder.Why;
	return problem;
}
}
