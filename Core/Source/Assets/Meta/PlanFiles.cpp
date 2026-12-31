#include "Assets/Meta/AssetCommands.h"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <cgltf.h>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/FileHash.h"
#include "Assets/Discovery/BuiltinExcludes.h"
#include "Assets/Discovery/MountScanner.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Meta/AssetCommandPlanners.h"
#include "Assets/Meta/AssetCommandRunner.h"
#include "Assets/Meta/AssetRepairs.h"
#include "Assets/Meta/CodeUseScan.h"
#include "Assets/Meta/DocumentWriters.h"
#include "Assets/Meta/IdLedger.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Meta/OpJournal.h"
#include "Assets/Meta/ReferenceRewriter.h"
#include "Assets/Meta/Validation.h"
#include "Assets/Pipeline/Gather.h"
#include "Assets/Pipeline/GltfParse.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/DocumentImporter.h"
#include "Assets/Pipeline/Importers/GltfLabels.h"
#include "Assets/Pipeline/Importers/ImporterUtils.h"
#include "Assets/Pipeline/Importers/LegacyMaterialTree.h"
#include "Assets/Pipeline/Rules.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryTables.h"
#include "Assets/Registry/RegistryView.h"
#include "Platform/FileMove.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Reflect/DataTree.h"
#include "Reflect/DataTreeEdit.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/DocumentIO.h"
#include "Reflect/TypeRegistry.h"
#include "Text/Uri.h"


// The planners of the commands that make, move and delete whole files.
namespace frt::assets
{
namespace
{
[[nodiscard]] std::optional<platform::SFileStat> StatFile (const std::filesystem::path& Path)
{
	std::optional<platform::SFileStat> stat = platform::Stat(Path);
	return stat.has_value() && !stat->bDirectory ? stat : std::nullopt;
}

[[nodiscard]] FString JoinChild (FStringView FolderMountPath, FStringView Name)
{
	FString path(FolderMountPath);
	path += '/';
	path += Name;
	return path;
}


/**
 * The folders one plan looks into, each listed once and kept by folded name: a folder move of N assets lists each folder
 * once, not twice per asset. Nothing changes on disk while a plan is made, so a listing stays true for the whole plan.
 */
class CFolderListings
{
public:
	struct SEntry
	{
		FString Name;
		platform::SFileIdentity Identity;
		bool bDirectory = false;
		bool bLink = false;   // a symbolic link or a junction: it stands for a file or folder somewhere else
	};


	using FEntries = std::unordered_multimap<FString, SEntry>;   // folded name -> the files and folders so named


	struct Folder_D
	{
		FEntries Entries;
		FString Error;   // why the folder could not be listed whole
	};


	[[nodiscard]] const Folder_D& GetFolder (const std::filesystem::path& Folder)
	{
		const FString key = FString::FromPath(Folder);
		auto found = Folders.find(key);
		if (found == Folders.end())
		{
			Folder_D listed;
			FString error;
			const bool bListed = platform::EnumerateDirectory(Folder, [&listed] (const platform::SDirectoryEntry& Entry)
			{
				listed.Entries.emplace(
					FString(Entry.Name).FoldCase(),
					SEntry { FString(Entry.Name), Entry.Stat.Identity, Entry.Stat.bDirectory, Entry.bNameSurrogate });
			}, &error);
			if (!bListed)
			{
				listed.Error = error.IsEmpty() ? FString("no such folder") : std::move(error);
			}
			found = Folders.emplace(key, std::move(listed)).first;
		}
		return found->second;
	}

	[[nodiscard]] const FEntries& Get (const std::filesystem::path& Folder) { return GetFolder(Folder).Entries; }

	// The entry named Leaf: byte-exact first, else one equal under the portable fold (the first in byte order when a
	// case-sensitive folder holds several); null: none. It stays where it is as long as the listings.
	[[nodiscard]] const SEntry* Find (const std::filesystem::path& Folder, FStringView Leaf, bool bFilesOnly = false)
	{
		const auto [begin, end] = Get(Folder).equal_range(FString(Leaf).FoldCase());
		const SEntry* found = nullptr;
		for (auto entry = begin; entry != end; ++entry)
		{
			if (bFilesOnly && entry->second.bDirectory)
			{
				continue;
			}
			if (entry->second.Name == Leaf)
			{
				return &entry->second;
			}
			if (found == nullptr
				|| std::ranges::lexicographical_compare(
					entry->second.Name.View().AsBytes(), found->Name.View().AsBytes()))
			{
				found = &entry->second;
			}
		}
		return found;
	}

private:
	std::unordered_map<FString, Folder_D> Folders;
};


// The file named Leaf in Folder as the folder spells it.
[[nodiscard]] std::optional<FString> FindSpelling (
	CFolderListings& Listings,
	const std::filesystem::path& Folder,
	FStringView Leaf)
{
	const CFolderListings::SEntry* const found = Listings.Find(Folder, Leaf, true);
	return found != nullptr ? std::optional(found->Name) : std::nullopt;
}

/**
 * The meta of Source as the folder spells it: "Rock.png.meta" byte-exact first, else one equal under the portable fold
 * ("Rock.PNG.meta", META006), which a move or delete must carry along all the same. A case-sensitive folder can hold
 * both; the exact one is the pair then.
 */
[[nodiscard]] std::optional<FString> FindMetaSpelling (
	CFolderListings& Listings,
	FStringView SourceMountPath,
	const std::filesystem::path& SourceAbsolute)
{
	const std::optional<FString> name =
		FindSpelling(Listings, SourceAbsolute.parent_path(), GetMetaPath(GetMountPathLeaf(SourceMountPath)));
	if (!name.has_value())
	{
		return std::nullopt;
	}
	return JoinChild(GetMountPathParent(SourceMountPath), *name);
}

/**
 * Why To cannot be a new name for the file whose identity is Self: a segment no supported platform allows (PATH002), or a
 * name in its folder equal to it under the portable fold that is another file (PATH001: Find by a typed name would reach
 * only one). Empty when it can.
 */
[[nodiscard]] std::optional<std::pair<uint32, FString>> GetNewNameProblem (
	CFolderListings& Listings,
	const SResolved& To,
	const platform::SFileIdentity& Self)
{
	const FStringView relative = To.Relative.View();
	for (const FStringView segment : relative.Split('/'))
	{
		const FStringView reason = GetNonPortableNameReason(segment);
		if (!reason.IsEmpty())
		{
			return std::pair(
				Path002, FString::Format("'{}' is not a portable name: {}", ToDisplayText(segment), reason));
		}
	}
	std::optional<FString> collision;
	const auto [begin, end] =
		Listings.Get(To.Absolute.parent_path()).equal_range(FString(GetMountPathLeaf(relative)).FoldCase());
	for (auto entry = begin; entry != end && !collision.has_value(); ++entry)
	{
		if (!entry->second.bDirectory && !(entry->second.Identity == Self))
		{
			collision = entry->second.Name;
		}
	}
	if (collision.has_value())
	{
		return std::pair(
			Path001,
			FString::Format(
				"'{}' is taken in that folder, by '{}', in another case", ToDisplayText(To.Relative),
				ToDisplayText(*collision)));
	}
	return std::nullopt;
}

[[nodiscard]] bool IsCaseOnly (FStringView From, FStringView To)
{
	return From != To && FString(From).FoldCase() == FString(To).FoldCase();
}

// Former, a list of what something was called, once it is called Now and no longer Before: in any case, each once.
void Remember (std::vector<FString>& Former, FStringView Before, FStringView Now)
{
	const auto isNamed = [] (FStringView Name)
	{
		return [folded = FString(Name).FoldCase()] (const FString& Known) { return Known.FoldCase() == folded; };
	};
	std::erase_if(Former, isNamed(Now));
	if (std::ranges::none_of(Former, isNamed(Before)))
	{
		Former.emplace_back(Before);
	}
}


// The primary name that an asset had, and the one that it gets.
struct NameChange_D
{
	FString Before;
	FString Now;
};


// A block of text in YAML (`key: |`, `- >-`): its lines are more indented than Parent.
struct TextBlock_D
{
	uint32 Parent = 0u;
	uint32 Indent = 0u;   // of its lines; 0: that of the first one which is not blank
};


// The block that begins behind Line, which ends in its `|` or `>`; nullopt: none does.
[[nodiscard]] std::optional<TextBlock_D> FindTextBlock (FStringView Line)
{
	const FStringView line = Line.TrimEnd();
	const auto skipBlanks = [line] (uint32 At)
	{
		while (At < line.Len() && line[At] == ' ')
		{
			++At;
		}
		return At;
	};
	TextBlock_D block;
	bool bEntry = false;
	uint32 node = skipBlanks(0u);   // where the key stands, behind each `- ` and `? `
	while (node + 1u < line.Len() && (line[node] == '-' || line[node] == '?') && line[node + 1u] == ' ')
	{
		block.Parent = node;
		bEntry = true;
		node = skipBlanks(node + 1u);
	}
	const uint32 header = line.FindLast(' ') + 1u;   // 0 without a blank
	if (header >= line.Len() || (line[header] != '|' && line[header] != '>'))
	{
		return std::nullopt;
	}
	if (header > node)
	{
		if (!line.Left(header).TrimEnd().EndsWith(':'))
		{
			return std::nullopt;
		}
		block.Parent = node;
	}
	else if (!bEntry)
	{
		return std::nullopt;
	}
	for (const char ch : line.RightChop(header + 1u))
	{
		if (ch >= '1' && ch <= '9')
		{
			block.Indent = block.Parent + static_cast<uint32>(ch - '0');
		}
		else if (ch != '+' && ch != '-')
		{
			return std::nullopt;
		}
	}
	return block;
}

[[nodiscard]] bool HasComments (std::span<const uint8> Bytes)
{
	return HasTextComments(FStringView(reinterpret_cast<const char*>(Bytes.data()), Bytes.size()));
}


// Why nothing is done with File, or with the one that it is the meta of: it holds the lines of both sides of a merge.
[[nodiscard]] FString DescribeConflictedFile (FStringView File)
{
	return FString::Format("{} has merge conflicts: resolve them first", ToDisplayText(GetMountPathLeaf(File)));
}


// What becomes of the meta of a file that moves.
struct MovedMeta_D
{
	std::vector<SGuid> Guids;              // whose file it is
	std::optional<SAssetOpStep> Rewrite;   // written once the move has put it at its new path
	bool bCommented = false;               // a `#` comment of it goes with Rewrite
	FString Warning;                       // why it moves with every byte as it is
	FString Error;                         // why the file cannot move
};


// The meta at Meta, whose file goes from From to To: it remembers the old path, and with Name the old primary name.
[[nodiscard]] MovedMeta_D PlanMovedMeta (
	const CAssetWriter& Writer,
	FStringView Meta,
	FStringView From,
	FStringView To,
	const std::optional<NameChange_D>& Name)
{
	MovedMeta_D out;
	const std::optional<SResolved> absolute = ResolveIn(Writer, Meta);
	const std::optional<std::vector<uint8>> bytes =
		absolute.has_value() ? platform::ReadFileBytes(absolute->Absolute) : std::nullopt;
	SMetaParseResult parsed;
	const FStringView before = bytes.has_value()
		? FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size()))
		: FStringView();
	if (bytes.has_value())
	{
		ParseMeta(before, parsed);
	}
	if (parsed.State == EMetaParseState::Broken && FindConflictLine(before) != 0u)
	{
		// At another path the merge could not be done over from the version control system, which knows the old one.
		out.Error = DescribeConflictedFile(Meta);
		return out;
	}
	if (!bytes.has_value() || parsed.State != EMetaParseState::Ok)
	{
		// Never rewritten: a broken meta keeps every byte, and moves as it is.
		out.Guids = parsed.SalvagedGuids;
		out.Warning = FString::Format(
			"'{}' cannot be read, so it moves unchanged and does not record '{}' as a former path", ToDisplayText(Meta),
			ToDisplayText(From));
		return out;
	}
	out.Guids.push_back(parsed.Meta.Guid);
	if (parsed.bNewerFormat)
	{
		// Nor is a newer engine's meta: this build would write it in its own, older layout.
		out.Warning = FString::Format(
			"'{}' was written by a newer engine (format version {}), so it moves unchanged and does not record '{}' as a "
			"former path",
			ToDisplayText(Meta), parsed.Meta.FormatVersion, ToDisplayText(From));
		return out;
	}
	SAssetMeta updated = parsed.Meta;
	if (!IsCaseOnly(From, To))
	{
		Remember(updated.FormerPaths, From, To);
	}
	if (Name.has_value())
	{
		Remember(updated.FormerNames, Name->Before, Name->Now);
	}
	FString text;
	SDiagnostic error;
	if (!EmitMeta(updated, text, &error))
	{
		out.Error = FString::Format("cannot write the meta of '{}': {}", ToDisplayText(To), error.Message);
		return out;
	}
	const std::span<const uint8> newBytes = text.View().AsBytes();
	if (!std::ranges::equal(newBytes, *bytes))
	{
		// The meta is rewritten where the Move puts it, from the bytes read here: the writer checks it still holds them.
		SAssetOpStep& rewrite = out.Rewrite.emplace(MakeStep(EAssetOpStep::WriteFile, GetMetaPath(To)));
		rewrite.Bytes.assign(newBytes.begin(), newBytes.end());
		rewrite.Prior = EAssetOpPrior::Holds;
		rewrite.PriorHash = hash::HashContent(*bytes);
		out.bCommented = HasComments(*bytes);
	}
	return out;
}

// Each file that Op moves or trashes with the hash of what it holds now, so that nobody's later save goes with it. False,
// and Op has no step: one of them cannot be read.
[[nodiscard]] bool HashOrDrop (const CAssetWriter& Writer, SAssetOp& Op, std::vector<SDiagnostic>& OutProblems)
{
	if (HashStepFiles(Op, *Writer.GetMounts(), nullptr, OutProblems))
	{
		return true;
	}
	Op.Steps.clear();
	Op.PlannedGuids.clear();
	return false;
}
}


bool HasTextComments (FStringView Text)
{
	constexpr FStringLiteral kByteOrderMark = "\xEF\xBB\xBF";
	const FStringView text = Text.StartsWith(kByteOrderMark) ? Text.RightChop(kByteOrderMark.Len()) : Text;
	if (!HasLegacyMaterialComments(text))
	{
		return false;
	}
	// The migrations refuse a file rather than miss a comment, so what they ask counts a `#` in a block of text as one: it is
	// asked again without those.
	FString rest(text);
	std::optional<TextBlock_D> block;
	for (uint32 start = 0u; start < rest.Len();)
	{
		const uint32 end = std::min(rest.View().Find('\n', start), rest.Len());
		const FStringView line(rest.GetData() + start, end - start);
		const uint32 indent = line.Len() - line.TrimStart(" ").Len();
		if (!line.TrimEnd().IsEmpty())
		{
			if (block.has_value() && block->Indent == 0u)
			{
				block->Indent = std::max(indent, block->Parent + 1u);
			}
			if (block.has_value() && indent >= block->Indent)
			{
				std::replace(rest.GetData() + start, rest.GetData() + end, '#', '.');
			}
			else
			{
				block = FindTextBlock(line);
			}
		}
		start = end + 1u;
	}
	return HasLegacyMaterialComments(rest);
}


bool PlanCreateMeta (
	const CAssetWriter& Writer,
	const SCreateMetaRequest& Request,
	SAssetOp& OutOp,
	std::vector<SDiagnostic>& OutProblems)
{
	OutOp = MakeOp("create-meta");
	const std::optional<SResolved> source = ResolveIn(Writer, Request.Source);
	if (!source.has_value())
	{
		OutProblems.push_back(MakeProblem(
			Writer, ESeverity::Error, 0u, Request.Source,
			FString::Format("'{}' names no file in a mount this process writes", ToDisplayText(Request.Source))));
		return false;
	}
	if (GetMetaSource(Request.Source).has_value() || !StatFile(source->Absolute).has_value())
	{
		OutProblems.push_back(MakeProblem(
			Writer, ESeverity::Error, 0u, Request.Source,
			FString::Format(
				"'{}' is not a file that takes a meta", ToDisplayText(FString::FromPath(source->Absolute)))));
		return false;
	}
	CFolderListings listings;
	if (const std::optional<FString> existing = FindMetaSpelling(listings, Request.Source, source->Absolute))
	{
		OutProblems.push_back(MakeProblem(
			Writer, ESeverity::Error, 0u, Request.Source,
			FString::Format("'{}' has a meta already: '{}'", ToDisplayText(Request.Source), ToDisplayText(*existing))));
		return false;
	}

	SAssetMeta meta = Request.Meta;
	// The source's provisional id is a registry-internal key, never written (RegistryTypes.h MakeProvisionalGuid): a
	// request that carries it, whoever sent it, gets a fresh GUID as one without a GUID does.
	if (!meta.Guid.IsValid() || meta.Guid == MakeProvisionalGuid(Request.Source))
	{
		meta.Guid = SGuid::NewRandom();
	}
	FString text;
	SDiagnostic error;
	if (!EmitMeta(meta, text, &error))
	{
		OutProblems.push_back(MakeProblem(
			Writer, ESeverity::Error, 0u, Request.Source,
			FString::Format("cannot write the meta of '{}': {}", ToDisplayText(Request.Source), error.Message)));
		return false;
	}
	SAssetOpStep step = MakeStep(EAssetOpStep::WriteFile, GetMetaPath(Request.Source));
	step.Bytes.assign(text.View().AsBytes().begin(), text.View().AsBytes().end());
	step.Prior = EAssetOpPrior::Absent;   // checked again right before the write: a meta that arrives meanwhile is kept
	OutOp.Steps.push_back(std::move(step));
	OutOp.PlannedGuids.push_back(meta.Guid);
	return true;
}

/**
 * All moves first, in one run of steps, so the writer hands them to the provider in one call: every source with its meta
 * and companions. Then the metas whose FormerPaths changed, written at their new paths.
 */
bool PlanMoveAssets (
	const CAssetWriter& Writer,
	std::span<const SAssetMove> Moves,
	SAssetOp& OutOp,
	std::vector<SDiagnostic>& OutProblems)
{
	OutOp = MakeOp("move");
	const size_t problemsBefore = OutProblems.size();
	std::vector<SAssetOpStep> rewrites;
	std::vector<FString> targets;   // folded: two moves must not land on one name
	CFolderListings listings;

	const auto refuse = [&] (uint32 Code, FStringView Subject, FString Message)
	{
		OutProblems.push_back(MakeProblem(Writer, ESeverity::Error, Code, Subject, std::move(Message)));
	};
	const auto claimTarget = [&] (FStringView Path)
	{
		const FString folded = FString(Path).FoldCase();
		if (std::find(targets.begin(), targets.end(), folded) != targets.end())
		{
			refuse(0u, Path, FString::Format("two files of this move would land on '{}'", ToDisplayText(Path)));
			return false;
		}
		targets.push_back(folded);
		return true;
	};
	// From to To for a file that is not the asset itself (a meta, a companion): it exists, and To is free.
	const auto planAlong = [&] (FStringView From, FStringView To, FStringView Asset)
	{
		const std::optional<SResolved> from = ResolveIn(Writer, From);
		const std::optional<SResolved> to = ResolveIn(Writer, To);
		const std::optional<platform::SFileStat> fromStat = from.has_value() ? StatFile(from->Absolute) : std::nullopt;
		if (!fromStat.has_value() || !to.has_value())
		{
			refuse(
				0u, Asset,
				FString::Format(
					"cannot move '{}' to '{}' along with '{}'", ToDisplayText(From), ToDisplayText(To),
					ToDisplayText(Asset)));
			return false;
		}
		const std::optional<platform::SFileStat> toStat = StatFile(to->Absolute);
		if (toStat.has_value() && !(toStat->Identity == fromStat->Identity))
		{
			refuse(0u, Asset, FString::Format("cannot move '{}': '{}' exists", ToDisplayText(From), ToDisplayText(To)));
			return false;
		}
		if (!claimTarget(To))
		{
			return false;
		}
		if (From != To)
		{
			OutOp.Steps.push_back(MakeStep(EAssetOpStep::Move, From, To));
		}
		return true;
	};

	for (const SAssetMove& move : Moves)
	{
		const std::optional<SResolved> from = ResolveIn(Writer, move.From);
		const std::optional<SResolved> to = ResolveIn(Writer, move.To);
		const std::optional<platform::SFileStat> fromStat = from.has_value() ? StatFile(from->Absolute) : std::nullopt;
		if (!fromStat.has_value() || GetMetaSource(move.From).has_value())
		{
			refuse(
				0u, move.From,
				FString::Format("'{}' is not an asset file in a mount this process writes", ToDisplayText(move.From)));
			continue;
		}
		if (!to.has_value() || GetMetaSource(move.To).has_value())
		{
			refuse(
				0u, move.From,
				FString::Format("'{}' is not a path in a mount this process writes", ToDisplayText(move.To)));
			continue;
		}
		if (move.From == move.To)
		{
			continue;
		}
		const std::optional<platform::SFileStat> toStat = StatFile(to->Absolute);
		if (toStat.has_value() && !(toStat->Identity == fromStat->Identity))
		{
			refuse(
				0u, move.From,
				FString::Format("cannot move '{}': '{}' exists", ToDisplayText(move.From), ToDisplayText(move.To)));
			continue;
		}
		if (const std::optional<std::pair<uint32, FString>> nameProblem =
			GetNewNameProblem(listings, *to, fromStat->Identity))
		{
			refuse(nameProblem->first, move.To, nameProblem->second);
			continue;
		}
		if (!claimTarget(move.To))
		{
			continue;
		}
		OutOp.Steps.push_back(MakeStep(EAssetOpStep::Move, move.From, move.To));

		if (const std::optional<FString> meta = FindMetaSpelling(listings, move.From, from->Absolute))
		{
			const FString metaTo = GetMetaPath(move.To);
			if (!planAlong(*meta, metaTo, move.From))
			{
				continue;
			}
			MovedMeta_D moved = PlanMovedMeta(Writer, *meta, move.From, move.To, std::nullopt);
			OutOp.PlannedGuids.insert(OutOp.PlannedGuids.end(), moved.Guids.begin(), moved.Guids.end());
			if (!moved.Error.IsEmpty())
			{
				refuse(0u, move.From, std::move(moved.Error));
				continue;
			}
			if (!moved.Warning.IsEmpty())
			{
				OutProblems.push_back(MakeProblem(Writer, ESeverity::Warning, 0u, *meta, std::move(moved.Warning)));
			}
			if (moved.Rewrite.has_value())
			{
				rewrites.push_back(std::move(*moved.Rewrite));
			}
		}
		else if (const std::optional<SResolved> metaTo = ResolveIn(Writer, GetMetaPath(move.To));
			metaTo.has_value() && StatFile(metaTo->Absolute).has_value())
		{
			refuse(
				0u, move.From,
				FString::Format(
					"cannot move '{}': '{}' would pair with another file's meta", ToDisplayText(move.From),
					ToDisplayText(move.To)));
			continue;
		}

		for (const SVcsMove& companion : move.Companions)
		{
			planAlong(companion.From, companion.To, move.From);
		}
	}

	if (OutProblems.size() > problemsBefore
		&& std::any_of(
			OutProblems.begin() + static_cast<ptrdiff_t>(problemsBefore), OutProblems.end(),
			[] (const SDiagnostic& Problem) { return Problem.Severity == ESeverity::Error; }))
	{
		OutOp.Steps.clear();
		OutOp.PlannedGuids.clear();
		return false;
	}
	for (SAssetOpStep& rewrite : rewrites)
	{
		OutOp.Steps.push_back(std::move(rewrite));
	}
	return HashOrDrop(Writer, OutOp, OutProblems);
}

/**
 * Each source before its meta: a crash between the two leaves an orphan meta, which is reported, and never a metaless
 * source, which the lifecycle would give a new identity. The provider gets them in one call all the same.
 */
bool PlanDeleteAssets (
	const CAssetWriter& Writer,
	std::span<const SAssetDelete> Deletes,
	SAssetOp& OutOp,
	std::vector<SDiagnostic>& OutProblems)
{
	OutOp = MakeOp("delete");
	bool bOk = true;
	std::vector<FString> planned;
	CFolderListings listings;
	const auto add = [&] (FStringView Path)
	{
		if (std::find(planned.begin(), planned.end(), Path) == planned.end())
		{
			planned.emplace_back(Path);
			OutOp.Steps.push_back(MakeStep(EAssetOpStep::Trash, Path));
		}
	};
	for (const SAssetDelete& request : Deletes)
	{
		const std::optional<SResolved> source = ResolveIn(Writer, request.Source);
		if (!source.has_value() || !StatFile(source->Absolute).has_value())
		{
			OutProblems.push_back(MakeProblem(
				Writer, ESeverity::Error, 0u, request.Source,
				FString::Format("'{}' is not a file in a mount this process writes", ToDisplayText(request.Source))));
			bOk = false;
			continue;
		}
		if (const std::optional<FStringView> metaOf = GetMetaSource(request.Source))
		{
			// Only an orphan meta is deleted by naming it: the meta of a file that exists, in any spelling, is that asset's
			// identity, and trashing it alone would leave a metaless source for the lifecycle to restore or remint.
			if (const std::optional<FString> sourceName =
				FindSpelling(listings, source->Absolute.parent_path(), GetMountPathLeaf(*metaOf)))
			{
				const FString sourcePath = JoinChild(GetMountPathParent(request.Source), *sourceName);
				OutProblems.push_back(MakeProblem(
					Writer, ESeverity::Error, 0u, request.Source,
					FString::Format(
						"'{}' is the meta of '{}', which exists: delete the asset, and its meta goes with it",
						ToDisplayText(request.Source), ToDisplayText(sourcePath))));
				bOk = false;
				continue;
			}
			add(request.Source);
		}
		else
		{
			add(request.Source);
			if (const std::optional<FString> meta = FindMetaSpelling(listings, request.Source, source->Absolute))
			{
				add(*meta);
			}
		}
		for (const FString& companion : request.Companions)
		{
			const std::optional<SResolved> resolved = ResolveIn(Writer, companion);
			if (resolved.has_value() && StatFile(resolved->Absolute).has_value())
			{
				add(companion);
			}
		}
	}
	if (!bOk)
	{
		OutOp.Steps.clear();
		return false;
	}
	return HashOrDrop(Writer, OutOp, OutProblems);
}


#if FRT_WITH_DEV_TOOLS
namespace
{
[[nodiscard]] bool IsMetaPath (FStringView MountPath)
{
	return GetMetaSource(MountPath).has_value();
}

[[nodiscard]] FString ToText (std::span<const uint8> Bytes)
{
	return FString(FStringView(reinterpret_cast<const char*>(Bytes.data()), static_cast<uint32>(Bytes.size())));
}

// Path as a file in Folder names it: with "../" for each folder that it goes up.
[[nodiscard]] FString GetRelativeName (FStringView Folder, FStringView Path)
{
	std::vector<FStringView> from;
	for (const FStringView segment : Folder.Split('/'))
	{
		from.push_back(segment);
	}
	std::vector<FStringView> to;
	for (const FStringView segment : Path.Split('/'))
	{
		to.push_back(segment);
	}
	size_t same = 0u;
	while (same < from.size() && same + 1u < to.size() && from[same] == to[same])
	{
		++same;
	}
	FString name;
	for (size_t index = same; index < from.size(); ++index)
	{
		name += "../";
	}
	for (size_t index = same; index < to.size(); ++index)
	{
		if (index != same)
		{
			name += '/';
		}
		name += to[index];
	}
	return name;
}

// Path, which is Folder or lies in it, at the same place in NewFolder.
[[nodiscard]] FString Rebase (FStringView Path, FStringView Folder, FStringView NewFolder)
{
	return FString(NewFolder) + Path.RightChop(Folder.Len());
}

// The deepest folder that both lie in; empty: they lie in two mounts.
[[nodiscard]] FStringView GetCommonFolder (FStringView A, FStringView B)
{
	while (!A.IsEmpty() && !IsMountPathAtOrBelow(B, A))
	{
		A = GetMountPathParent(A);
	}
	return A;
}


// SetMeta: the meta whose settings Item's asset takes over (see SAssetCommand); empty: it is an edit.
[[nodiscard]] FStringView GetLeftMeta (const AssetCommandItem_D& Item)
{
	return Item.Asset.IsValid() && IsMetaPath(Item.From) ? Item.From.View() : FStringView();
}


/**
 * What the planners of whole files share: the folders as the disk lists them, what stands in the way of a new name, and the
 * folders that a new file needs. A path that it gives or takes is a mount path; Refuse says why the command cannot run, and
 * a planner goes on after one, so that a person hears every reason at once.
 */
class FilePlanner_T
{
public:
	// Something that an item of the command names: a file with its meta, or a folder with all that lies in it.
	struct Item_D
	{
		FString Path;                      // as the disk spells it
		std::optional<SRecordId> Record;   // the asset's; none: a folder, or a file that no rule claims
		bool bFolder = false;
		const AssetCommandItem_D* Asked = nullptr;   // the command's; null: nobody named it
	};


	// What lies in a folder, itself the first of Folders and each folder before those in it.
	struct Tree_D
	{
		std::vector<FString> Folders;
		std::vector<FString> Files;
	};


	struct PrimaryName_D
	{
		FString Alias;
		FString Name;
	};


	FilePlanner_T (const PlanContext_H& InContext, const SAssetCommand& InCommand, AssetCommandPlan_D& InOut)
		: Context(InContext)
		, Command(InCommand)
		, Out(InOut)
	{}

	// False, with the reason, in a process that writes no files there.
	[[nodiscard]] bool IsReady ()
	{
		if (Context.View == nullptr)
		{
			Refuse({}, "the assets are still being read");
		}
		else if (Context.Writer == nullptr)
		{
			Refuse({}, "this process writes no files there");
		}
		return Out.Refusals.empty();
	}

	void Refuse (FStringView Subject, FString Message, uint32 Code = 0u)
	{
		SDiagnostic problem;
		if (Context.Writer != nullptr)
		{
			problem = MakeProblem(*Context.Writer, ESeverity::Error, Code, Subject, std::move(Message));
		}
		else
		{
			problem.Severity = ESeverity::Error;
			problem.Code = Code;
			problem.Subject = FString(Subject);
			problem.Message = std::move(Message);
		}
		Out.Refusals.push_back(std::move(problem));
	}

	void Note (FString Sentence)
	{
		if (std::ranges::find(Out.Notes, Sentence) == Out.Notes.end())
		{
			Out.Notes.push_back(std::move(Sentence));
		}
	}

	// Ends a plan: True when nothing refuses it. An operation that the journal does not take is told of here already.
	[[nodiscard]] bool End ()
	{
		if (Out.Refusals.empty() && !FitsOpJournal(SOpJournalEntry { Out.Op, {} }))
		{
			Refuse({}, "too many files for one operation: do it in parts");
		}
		if (Out.Refusals.empty() && !Commented.empty())
		{
			Note(DescribeLostComments(Commented));
		}
		return Out.Refusals.empty();
	}

	// ---- The disk ----

	[[nodiscard]] std::optional<std::filesystem::path> GetAbsolute (FStringView MountPath) const
	{
		return Context.Mounts->FromMountPath(MountPath);
	}

	// The entry of MountPath's folder with its name: byte for byte, else the first one equal under the portable fold. Null:
	// there is none, or MountPath is a mount's root.
	[[nodiscard]] const CFolderListings::SEntry* FindEntry (FStringView MountPath)
	{
		const std::optional<std::filesystem::path> folder = GetAbsolute(GetMountPathParent(MountPath));
		return folder.has_value() && !IsMountRoot(MountPath)
			? Listings.Find(*folder, GetMountPathLeaf(MountPath))
			: nullptr;
	}

	[[nodiscard]] static bool IsMountRoot (FStringView MountPath) { return GetMountPathParent(MountPath).IsEmpty(); }

	// The folders above MountPath in its mount, the outermost first.
	[[nodiscard]] static std::vector<FString> GetFoldersAbove (FStringView MountPath)
	{
		std::vector<FString> folders;
		FStringView folder = GetMountPathParent(MountPath);
		while (!folder.IsEmpty() && !IsMountRoot(folder))
		{
			folders.emplace_back(folder);
			folder = GetMountPathParent(folder);
		}
		std::ranges::reverse(folders);
		return folders;
	}

	/**
	 * What Item names, spelled as the disk spells it; nullopt: refused. A command acts on what lies in the owner root that its
	 * writer writes, unless bAnyRoot (what it only reads).
	 */
	[[nodiscard]] std::optional<Item_D> Resolve (const AssetCommandItem_D& Item, bool bAnyRoot = false)
	{
		Item_D found;
		found.Asked = &Item;
		if (Item.Asset.IsValid())
		{
			if (FString gone = ExplainGoneAsset(*Context.View, Item.Asset.Guid); !gone.IsEmpty())
			{
				Refuse({}, std::move(gone));
				return std::nullopt;
			}
			const std::optional<SRecordId> record = Context.View->Find(Item.Asset);
			SAssetData data;
			if (!record.has_value() || !Context.View->GetRecord(Context.View->GetOwner(*record), data))
			{
				Refuse({}, FString::Format("the asset {} is not here any more", Item.Asset.Guid.ToString()));
				return std::nullopt;
			}
			if (data.Record != *record)
			{
				SAssetData part;
				(void)Context.View->GetRecord(*record, part);
				Refuse(
					data.MountPath,
					FString::Format(
						"'{}' is part of '{}', and {}", unicode::ToDisplayText(part.Name),
						unicode::ToDisplayText(GetMountPathLeaf(data.MountPath)),
						Command.Kind == AssetCommandKind_E::SetMeta
							? "there is one meta for all of that file"
							: "goes only where all of that file goes"));
				return std::nullopt;
			}
			found.Path = std::move(data.MountPath);
			found.Record = data.Record;
		}
		else if (IsWellFormedMountPath(Item.From) && !IsMountRoot(Item.From))
		{
			found.Path = SpellFolders(Item.From);
		}
		else
		{
			Refuse(
				Item.From,
				FString::Format("'{}' is no file and no folder of an asset", unicode::ToDisplayText(Item.From)));
			return std::nullopt;
		}
		if (!CheckFolders(found.Path, found.Path))
		{
			return std::nullopt;
		}
		const CFolderListings::SEntry* const entry = FindEntry(found.Path);
		if (entry == nullptr)
		{
			Refuse(found.Path, FString::Format("'{}' is not there any more", unicode::ToDisplayText(found.Path)));
			return std::nullopt;
		}
		if (entry->bLink)
		{
			Refuse(
				found.Path,
				FString::Format(
					"'{}' is a link to another place: no command goes through one",
					unicode::ToDisplayText(found.Path)));
			return std::nullopt;
		}
		if (!bAnyRoot && !ResolveIn(*Context.Writer, found.Path).has_value())
		{
			Refuse(found.Path, "These files are in engine and project: do it in two steps");
			return std::nullopt;
		}
		found.bFolder = entry->bDirectory;
		if (!found.Record.has_value())
		{
			found.Path = JoinChild(GetMountPathParent(found.Path), entry->Name);
			found.Record = found.bFolder ? std::nullopt : FindRecord(found.Path);
		}
		if (!found.bFolder && IsMetaPath(found.Path) && FindSource(found.Path).has_value())
		{
			Refuse(
				found.Path,
				FString::Format(
					"'{}' is the meta of '{}': it goes wherever that file goes", unicode::ToDisplayText(found.Path),
					unicode::ToDisplayText(*FindSource(found.Path))));
			return std::nullopt;
		}
		return found;
	}

	// The items of the command, those that lie in the folder of another one left out; bAnyRoot as Resolve's.
	[[nodiscard]] std::vector<Item_D> ResolveItems (bool bAnyRoot = false)
	{
		std::vector<Item_D> items;
		for (const AssetCommandItem_D& item : Command.Items)
		{
			if (std::optional<Item_D> found = Resolve(item, bAnyRoot))
			{
				items.push_back(std::move(*found));
			}
		}
		std::vector<Item_D> kept;
		for (size_t index = 0u; index < items.size(); ++index)
		{
			const auto holds = [&] (const Item_D& Other)
			{
				const bool bSame = Other.Path == items[index].Path;
				return bSame
					? &Other < &items[index]
					: Other.bFolder && IsMountPathAtOrBelow(items[index].Path, Other.Path, false);
			};
			if (std::ranges::none_of(items, holds))
			{
				kept.push_back(items[index]);
			}
		}
		return kept;
	}

	// The asset record of the file at MountPath.
	[[nodiscard]] std::optional<SRecordId> FindRecord (FStringView MountPath) const
	{
		const std::optional<uint32> row = Context.View->FindFileExact(MountPath);
		SFileData file;
		return row.has_value() && Context.View->GetFile(*row, file) && Context.View->IsValid(file.Record)
			? std::optional(file.Record)
			: std::nullopt;
	}

	// The meta beside the file at MountPath, and the file beside a meta, as the disk spells them.
	[[nodiscard]] std::optional<FString> FindMeta (FStringView MountPath) { return FindFile(GetMetaPath(MountPath)); }

	[[nodiscard]] std::optional<FString> FindSource (FStringView MetaMountPath)
	{
		return FindFile(*GetMetaSource(MetaMountPath));
	}

	[[nodiscard]] std::optional<FString> FindFile (FStringView MountPath)
	{
		const CFolderListings::SEntry* const entry = FindEntry(MountPath);
		return entry != nullptr && !entry->bDirectory
			? std::optional(JoinChild(GetMountPathParent(MountPath), entry->Name))
			: std::nullopt;
	}

	// All that lies in Folder, whatever it is: rule files, files that no rule claims and those that no scan lists included.
	// False, refused: it holds a link, or a folder that cannot be listed.
	[[nodiscard]] bool ListTree (const FString& Folder, Tree_D& OutTree)
	{
		const size_t refusals = Out.Refusals.size();
		ListInto(Folder, OutTree);
		return Out.Refusals.size() == refusals;
	}

	// ---- New names ----

	// TakeTarget for a folder's rule file, whose name no other file gets.
	[[nodiscard]] std::optional<FString> TakeRuleFile (FStringView To, FStringView Subject)
	{
		if (!IsWellFormedMountPath(To) || !ResolveIn(*Context.Writer, To).has_value())
		{
			Refuse(
				Subject, FString::Format("'{}' is in no mount that this command writes", unicode::ToDisplayText(To)));
			return std::nullopt;
		}
		FString spelled = SpellFolders(To);
		if (!CheckFolders(spelled, Subject))
		{
			return std::nullopt;
		}
		if (FindEntry(spelled) != nullptr)
		{
			Refuse(Subject, FString::Format("'{}' exists", unicode::ToDisplayText(spelled)));
			return std::nullopt;
		}
		return Claim(spelled, Subject) && CheckLength(spelled, false, Subject)
			? std::optional(std::move(spelled))
			: std::nullopt;
	}

	/**
	 * To as a new path, its folders spelled as the disk spells those that are there; nullopt: refused, with Subject as what
	 * the reason is about. From: what gets the name (a rename may change its case only), empty for what is new.
	 */
	[[nodiscard]] std::optional<FString> TakeTarget (
		FStringView To,
		bool bFolder,
		FStringView Subject,
		FStringView From = FStringView())
	{
		if (!IsWellFormedMountPath(To) || IsMountRoot(To))
		{
			Refuse(Subject, FString::Format("'{}' is no place for a file", unicode::ToDisplayText(To)));
			return std::nullopt;
		}
		const bool bWritten = ResolveIn(*Context.Writer, To).has_value();
		if (From.IsEmpty() && !bWritten)
		{
			Refuse(
				Subject, FString::Format("'{}' is in no mount that this command writes", unicode::ToDisplayText(To)));
			return std::nullopt;
		}
		if (!bWritten || (!From.IsEmpty() && Context.Writer->FindProvider(From) != Context.Writer->FindProvider(To)))
		{
			Refuse(
				Subject,
				FString::Format(
					"an asset cannot be moved from /{} to /{}: duplicate it there", GetMountNameOf(From),
					GetMountNameOf(To)));
			return std::nullopt;
		}
		const FStringView leaf = GetMountPathLeaf(To);
		FString spelled = SpellFolders(To);
		if (!CheckFolders(spelled, Subject) || !CheckNames(spelled, Subject))
		{
			return std::nullopt;
		}
		if (IsBuiltinExcludedName(leaf, bFolder) || (!bFolder && IsMetaPath(To)))
		{
			Refuse(
				Subject,
				FString::Format(
					"'{}' is a name that no scan of the assets lists: choose another", unicode::ToDisplayText(leaf)),
				0u);
			return std::nullopt;
		}
		const CFolderListings::SEntry* const self = From.IsEmpty() ? nullptr : FindEntry(From);
		const CFolderListings::SEntry* const taken = FindEntry(spelled);
		if (taken != nullptr && (self == nullptr || !(taken->Identity == self->Identity)))
		{
			if (taken->Name == leaf)
			{
				Refuse(Subject, FString::Format("'{}' exists", unicode::ToDisplayText(spelled)));
			}
			else
			{
				Refuse(
					Subject,
					FString::Format(
						"'{}' is taken in that folder, by '{}', in another case", unicode::ToDisplayText(leaf),
						unicode::ToDisplayText(taken->Name)),
					Path001);
			}
			return std::nullopt;
		}
		if (!bFolder)
		{
			const CFolderListings::SEntry* const meta = FindEntry(GetMetaPath(spelled));
			const std::optional<FString> own = From.IsEmpty() ? std::nullopt : FindMeta(From);
			const CFolderListings::SEntry* const ownEntry = own.has_value() ? FindEntry(*own) : nullptr;
			if (meta != nullptr && (ownEntry == nullptr || !(meta->Identity == ownEntry->Identity)))
			{
				Refuse(
					Subject,
					FString::Format(
						"'{}' would pair with a meta that is there already, '{}'", unicode::ToDisplayText(spelled),
						unicode::ToDisplayText(meta->Name)));
				return std::nullopt;
			}
		}
		if (!Claim(spelled, Subject) || !CheckLength(spelled, bFolder, Subject, From))
		{
			return std::nullopt;
		}
		return spelled;
	}

	// Each folder above MountPath is a folder, or not there: a link would lead the operation out of the mount.
	[[nodiscard]] bool CheckFolders (FStringView MountPath, FStringView Subject)
	{
		for (const FString& folder : GetFoldersAbove(MountPath))
		{
			const CFolderListings::SEntry* const entry = FindEntry(folder);
			if (entry == nullptr)
			{
				return true;
			}
			if (entry->bLink || !entry->bDirectory)
			{
				Refuse(
					Subject,
					FString::Format(
						"'{}' is {}", unicode::ToDisplayText(folder),
						entry->bLink
							? "a link to another place: no command goes through one"
							: "a file: nothing can lie in it"));
				return false;
			}
		}
		return true;
	}

	// Two things of one command cannot get the same path.
	[[nodiscard]] bool Claim (FStringView To, FStringView Subject)
	{
		if (Claimed.insert(FString(To).FoldCase()).second)
		{
			Claims.push_back(FString(To).FoldCase());
			return true;
		}
		Refuse(
			Subject, FString::Format("two files of this command would get the name '{}'", unicode::ToDisplayText(To)));
		return false;
	}

	// The paths that were given so far; and all given since then are free again, for a part of the command that is refused alone.
	[[nodiscard]] size_t CountClaims () const { return Claims.size(); }

	void ForgetClaims (size_t Since)
	{
		for (; Claims.size() > Since; Claims.pop_back())
		{
			Claimed.erase(Claims.back());
		}
	}

	[[nodiscard]] bool CheckLength (FStringView To, bool bFolder, FStringView Subject, FStringView From = FStringView())
	{
		std::optional<SDiagnostic> problem = FindLengthProblem(*Context.Mounts, To, bFolder, From);
		if (problem.has_value())
		{
			Refuse(Subject, std::move(problem->Message), problem->Code);
		}
		return !problem.has_value();
	}

	// A step for each folder at and above Folder that is not there yet.
	void MakeFolders (FStringView Folder)
	{
		std::vector<FString> folders = GetFoldersAbove(Folder);
		if (!IsMountRoot(Folder))
		{
			folders.emplace_back(Folder);
		}
		for (const FString& folder : folders)
		{
			if (FindEntry(folder) == nullptr && MadeFolders.insert(folder.FoldCase()).second)
			{
				Out.Op.Steps.push_back(MakeStep(EAssetOpStep::MakeFolder, folder));
			}
		}
	}

	// To, or the first of To_1, To_2, ... whose name nothing has: no file, no meta, nothing that this command makes, and no
	// primary asset of Alias (empty: that is not asked).
	[[nodiscard]] FString FindFreeName (FStringView To, bool bFolder, FStringView Alias)
	{
		const FString leaf(GetMountPathLeaf(To));
		const FStringView parent = GetMountPathParent(To);
		const FStringView stem = bFolder ? leaf.View() : GetAssetStem(leaf);
		const FStringView extension = leaf.View().RightChop(stem.Len());
		for (uint32 number = 0u;; ++number)
		{
			FString name(stem);
			if (number != 0u)
			{
				name += FString::Format("_{}", number);
			}
			const FString path = JoinChild(parent, name + extension);
			const bool bTaken = FindEntry(path) != nullptr || Claimed.contains(path.FoldCase())
				|| (!bFolder && FindEntry(GetMetaPath(path)) != nullptr)
				|| (!Alias.IsEmpty()
					&& (FindNames(Alias, name).bLive || ClaimedNames.contains(GetNameKey(Alias, name))));
			if (!bTaken)
			{
				return path;
			}
		}
	}

	// ---- Primary names ----

	// The name by which the primary asset is found, when it is the stem of its file: then a rename of the file changes it.
	[[nodiscard]] std::optional<PrimaryName_D> GetNameOfFile (const SRecordId Record) const
	{
		SAssetData data;
		if (!Context.View->GetRecord(Record, data))
		{
			return std::nullopt;
		}
		const FStringView alias = GetPrimaryAlias(data.AssetType, data.Type);
		const FStringView name = GetPrimaryName(*Context.View, Record);
		if (alias.IsEmpty() || name != GetAssetStem(GetMountPathLeaf(data.MountPath)))
		{
			return std::nullopt;
		}
		return PrimaryName_D { FString(alias), FString(name) };
	}


	// Who has a primary name, and who had it before.
	struct NameOwners_D
	{
		std::vector<SRecordId> Live;
		std::vector<SRecordId> Former;
		bool bLive = false;
	};


	[[nodiscard]] const NameOwners_D& FindNames (FStringView Alias, FStringView Name)
	{
		if (!bNamesRead)
		{
			bNamesRead = true;
			Context.View->ForEachRecord([this] (SRecordId Record)
			{
				SAssetData data;
				const FStringView alias =
					Context.View->GetRecord(Record, data) ? GetPrimaryAlias(data.AssetType, data.Type) : FStringView();
				if (alias.IsEmpty())
				{
					return;
				}
				NameOwners_D& owners = Names[GetNameKey(alias, GetPrimaryName(*Context.View, Record))];
				owners.Live.push_back(Record);
				owners.bLive = true;
				Context.View->ForEachFormerName(Record, [&] (FStringView Former, EFormerNameSource, bool)
				{
					Names[GetNameKey(alias, Former)].Former.push_back(Record);
				});
			});
		}
		static const NameOwners_D kNobody;
		const auto found = Names.find(GetNameKey(Alias, Name));
		return found != Names.end() ? found->second : kNobody;
	}

	/**
	 * Gives a primary asset the name Name, New being where its file goes: refused when a live asset has it that keeps it, or
	 * another of this command gets it. Leaves: whether a record gets another name by this command.
	 */
	[[nodiscard]] bool TakeName (
		FStringView Alias,
		FStringView Name,
		FStringView New,
		TFunctionRef<bool(SRecordId)> Leaves)
	{
		FString others;
		for (const SRecordId owner : FindNames(Alias, Name).Live)
		{
			if (!Leaves(owner))
			{
				others += others.IsEmpty() ? "" : ", ";
				others += GetPath(owner);
			}
		}
		if (const auto claimed = ClaimedNames.find(GetNameKey(Alias, Name)); claimed != ClaimedNames.end())
		{
			others += others.IsEmpty() ? "" : ", ";
			others += claimed->second;
		}
		if (!others.IsEmpty())
		{
			Refuse(
				New,
				FString::Format(
					"primary name '{}:{}' is also the name of another asset ({}): neither resolves by name until one is "
					"renamed",
					Alias, Name, others),
				Name001);
			return false;
		}
		ClaimedNames.emplace(GetNameKey(Alias, Name), FString(New));
		return true;
	}

	[[nodiscard]] FString GetPath (SRecordId Record) const
	{
		SAssetData data;
		return Context.View->GetRecord(Context.View->GetOwner(Record), data) ? data.MountPath : FString();
	}

	// ---- Who uses what ----

	// A row of a table is named itself; what an importer makes of a file (an image of a model) by the file.
	void AddUse (
		SRecordId User,
		FStringView Where,
		AssetUseKind_E Kind,
		FString LeadsTo = FString(),
		bool bFormer = false)
	{
		SAssetData data;
		const SRecordId owner = Context.View->GetOwner(User);
		const bool bRow = Context.View->GetRecord(owner, data) && IsDocumentPath(data.MountPath);
		if (Context.View->GetRecord(bRow ? User : owner, data))
		{
			Out.Uses.push_back(
				AssetUse_D { data.Id, std::move(data.MountPath), FString(Where), Kind, std::move(LeadsTo), bFormer });
		}
	}

	// The uses in the source code that Concerns says yes to. LeadsTo: AssetUse_D's.
	void AddCodeUses (
		TFunctionRef<bool(const CodeUse_D&)> Concerns,
		TFunctionRef<FString(const CodeUse_D&)> LeadsTo = [] (const CodeUse_D&) { return FString(); })
	{
		if (Context.CodeUses == nullptr)
		{
			return;
		}
		for (const CodeUse_D& use : *Context.CodeUses)
		{
			if (Concerns(use))
			{
				Out.Uses.push_back(AssetUse_D {
					{}, use.File, FString::Format("{}:{}", use.Line, use.Column), AssetUseKind_E::Code, LeadsTo(use)
				});
			}
		}
	}

	// Each use and each path once, in the order of their names: the edges of a view have none.
	void SortUses ()
	{
		const auto getKey = [] (const AssetUse_D& Use)
		{
			return std::tuple(Use.Kind == AssetUseKind_E::Code, Use.UserPath.View(), Use.Where.View(), Use.Kind);
		};
		std::ranges::stable_sort(
			Out.Uses, [&getKey] (const AssetUse_D& A, const AssetUse_D& B) { return getKey(A) < getKey(B); });
		const auto uses = std::ranges::unique(
			Out.Uses, [&getKey] (const AssetUse_D& A, const AssetUse_D& B) { return getKey(A) == getKey(B); });
		Out.Uses.erase(uses.begin(), uses.end());
		std::ranges::sort(Out.LeftBehind);
		const auto left = std::ranges::unique(Out.LeftBehind);
		Out.LeftBehind.erase(left.begin(), left.end());
	}

	// Where a file at To looks for what the one at From looks for at Wanted, as the disk spells what is there; nullopt: in no
	// mount.
	[[nodiscard]] std::optional<FString> FindPlace (FStringView From, FStringView To, FStringView Wanted)
	{
		const std::optional<FString> asked = importers::ResolveFolderReference(
			GetMountPathParent(To), GetRelativeName(GetMountPathParent(From), Wanted));
		if (!asked.has_value())
		{
			return std::nullopt;
		}
		FString place = SpellFolders(*asked);
		std::optional<FString> there = FindFile(place);
		return there.has_value() ? std::move(there) : std::optional(std::move(place));
	}

	// Path stays behind, and Place is where it is looked for then: a file that is there already, or that comes there by the same
	// command (Coming), is used in its place. Leaving, by old path: those that go away.
	void LeaveBehind (
		const FString& Path,
		const std::optional<FString>& Place,
		const std::unordered_map<FString, FString>& Coming,
		const std::unordered_map<FString, FString>& Leaving)
	{
		Out.LeftBehind.push_back(Path);
		if (!Place.has_value())
		{
			return;
		}
		if (const auto comes = Coming.find(Place->FoldCase()); comes != Coming.end())
		{
			Out.Instead.emplace(Path, comes->second);
		}
		else if (std::optional<FString> there = FindFile(*Place); there.has_value() && !Leaving.contains(*there))
		{
			Out.Instead.emplace(Path, std::move(*there));
		}
	}

	// Every record whose importer reads the file at MountPath beside its own.
	[[nodiscard]] const std::vector<SRecordId>& FindCompanionUsers (FStringView MountPath)
	{
		if (!bCompanionsRead)
		{
			bCompanionsRead = true;
			Context.View->ForEachRecord([this] (SRecordId Record)
			{
				Context.View->ForEachCompanion(
					Record, [&] (FStringView Path) { CompanionUsers[FString(Path).FoldCase()].push_back(Record); });
			});
		}
		static const std::vector<SRecordId> kNobody;
		const auto found = CompanionUsers.find(FString(MountPath).FoldCase());
		return found != CompanionUsers.end() ? found->second : kNobody;
	}

	/**
	 * Each file that the file at Path names by path (bUser false) or that so names it (bUser true). User is the one that names,
	 * and Wanted the path where it looks: that of the file, or one that the file had before it was moved, which still leads to it.
	 */
	void ForEachLink (
		const FString& Path,
		TFunctionRef<void(const FString& Other, bool bUser, FStringView FieldPath, SRecordId User, FStringView Wanted)>
			Visit)
	{
		constexpr EDepFlags kByPath = EDepFlags::Build | EDepFlags::Path;
		const auto isMoved = [] (const SDependencyView& Edge)
		{
			return Edge.bRedirected && !Edge.bGuidTarget && !Edge.bNameTarget;
		};
		for (const SRecordId user : FindCompanionUsers(Path))
		{
			Visit(GetPath(user), true, {}, user, Path);
		}
		const std::optional<SRecordId> record = FindRecord(Path);
		if (!record.has_value())
		{
			return;
		}
		Context.View->ForEachReferencer(*record, kByPath, EDepFlags {}, [&] (const SDependencyView& Edge)
		{
			Visit(GetPath(Edge.From), true, Edge.FieldPath, Edge.From, isMoved(Edge) ? Edge.TargetPath : Path.View());
		});
		Context.View->ForEachDependency(*record, kByPath, EDepFlags {}, [&] (const SDependencyView& Edge)
		{
			if (Context.View->IsValid(Edge.To))
			{
				const FString other = GetPath(Edge.To);
				Visit(other, false, Edge.FieldPath, Edge.From, isMoved(Edge) ? Edge.TargetPath : other.View());
			}
		});
		Context.View->ForEachCompanion(
			*record, [&] (FStringView Companion) { Visit(FString(Companion), false, {}, *record, Companion); });
	}

	// Each file without a record that the importer of the asset at Path reads and that lies beside it or below, with its place
	// beside To. Such a file goes where the asset goes; none: To is in the same folder.
	void ForEachOwnCompanion (
		FStringView Path,
		const std::optional<SRecordId>& Record,
		FStringView To,
		TFunctionRef<void(const FString& Companion, const FString& NewPath)> Visit)
	{
		const FStringView folder = GetMountPathParent(Path);
		const FStringView newFolder = GetMountPathParent(To);
		if (!Record.has_value() || folder == newFolder)
		{
			return;
		}
		Context.View->ForEachCompanion(*Record, [&] (FStringView Named)
		{
			const std::optional<FString> companion = FindFile(Named);
			if (companion.has_value() && IsMountPathAtOrBelow(*companion, folder)
				&& !FindRecord(*companion).has_value())
			{
				Visit(*companion, Rebase(*companion, folder, newFolder));
			}
		});
	}

	// ---- Together ----


	// A link by path that only a former path of its file still answers: in another folder nothing does.
	struct OldLink_D
	{
		FString User;
		FString File;
		FString Wanted;
	};


	/**
	 * Why files that find each other by path cannot all go from Common, the lowest folder that they lie in, to Destination with
	 * their places to each other kept: OldLink is one of theirs, or one of them is in the way. Linked: those that would come
	 * along; Chosen: what the command names; OutSubject: what the reason is about. Empty: they can.
	 */
	[[nodiscard]] static FString FindWhyNotInto (
		FStringView Common,
		FStringView Destination,
		std::span<const FString> Linked,
		std::span<const FString> Chosen,
		const std::optional<OldLink_D>& OldLink,
		FString& OutSubject)
	{
		if (OldLink.has_value())
		{
			OutSubject = OldLink->User;
			return FString::Format(
				"'{}' finds '{}' only by its old path, '{}': move it back there first",
				unicode::ToDisplayText(OldLink->User), unicode::ToDisplayText(OldLink->File),
				unicode::ToDisplayText(OldLink->Wanted));
		}
		if (!IsMountPathAtOrBelow(Destination, Common))
		{
			return {};
		}
		const auto there = std::ranges::find_if(
			Linked, [Destination] (const FString& Path) { return IsMountPathAtOrBelow(Path, Destination); });
		if (there != Linked.end())
		{
			OutSubject = *there;
			return FString::Format(
				"'{}' lies in '{}' already, and only another folder can take all of it", unicode::ToDisplayText(*there),
				unicode::ToDisplayText(Destination));
		}
		if (Destination == Common)
		{
			return FString::Format(
				"what would come along lies in '{}' already, and only another folder can take all of it",
				unicode::ToDisplayText(Destination));
		}
		// A new folder in the common one takes them all. One that holds some of them would be in itself then.
		FStringView first = Destination;
		while (GetMountPathParent(first) != Common)
		{
			first = GetMountPathParent(first);
		}
		const auto liesInFirst = [first] (const FString& Path) { return IsMountPathAtOrBelow(Path, first); };
		if (std::ranges::any_of(Linked, liesInFirst) || std::ranges::any_of(Chosen, liesInFirst))
		{
			OutSubject = FString(first);
			return FString::Format(
				"'{}' would go into itself, and only another folder can take all of it", unicode::ToDisplayText(first));
		}
		return {};
	}

	// ---- What is known of a file ----

	[[nodiscard]] SGuid GetGuid (SRecordId Record) const
	{
		SAssetData data;
		return Context.View->GetRecord(Record, data) ? data.Id.Guid : SGuid();
	}

	[[nodiscard]] EFileClass GetClass (FStringView Path) const
	{
		const std::optional<uint32> row = Context.View->FindFileExact(Path);
		SFileData file;
		return row.has_value() && Context.View->GetFile(*row, file) ? file.Class : EFileClass::Unclaimed;
	}

	// The meta at MetaMountPath. nullopt, refused: it cannot be read whole here, and what it says would be lost.
	[[nodiscard]] std::optional<SAssetMeta> ReadMeta (FStringView MetaMountPath)
	{
		const std::optional<std::filesystem::path> absolute = GetAbsolute(MetaMountPath);
		return absolute.has_value()
			? ReadMetaAt(*absolute, unicode::ToDisplayText(MetaMountPath), MetaMountPath)
			: std::nullopt;
	}

	// The same of a file anywhere, called Name in the refusal, which is about Subject.
	[[nodiscard]] std::optional<SAssetMeta> ReadMetaAt (
		const std::filesystem::path& Path,
		const FString& Name,
		FStringView Subject)
	{
		const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(Path);
		SMetaParseResult parsed;
		if (bytes.has_value())
		{
			ParseMeta(ToText(*bytes), parsed);
		}
		if (parsed.State == EMetaParseState::Ok && !parsed.bNewerFormat)
		{
			return std::move(parsed.Meta);
		}
		if (bytes.has_value() && parsed.State == EMetaParseState::Broken && FindConflictLine(ToText(*bytes)) != 0u)
		{
			Refuse(Subject, DescribeConflictedFile(FString::FromPath(Path, EPathStyle::Generic)));
			return std::nullopt;
		}
		Refuse(
			Subject,
			FString::Format(
				"'{}' {}", Name,
				parsed.bNewerFormat
					? "was written by a newer engine: this one does not write it"
					: "cannot be read: mend it first"));
		return std::nullopt;
	}

	/**
	 * Takes out of Things those that hold the lines of both sides of a merge, in a file of them or in its meta: what a command
	 * wrote there would be lost with one of them, and at another path the merge could not be done over. The others go on, the
	 * command is called by them, and a note names each that stays; without others that is the refusal. GetItem: the Item_D of a
	 * thing. bMetasAlone: the command touches no file but the metas.
	 */
	template <typename TThing, typename TGetItem>
	void LeaveOutConflicts (std::vector<TThing>& Things, TGetItem GetItem, bool bMetasAlone = false)
	{
		std::vector<std::pair<FString, FString>> left;   // the file in conflict, and what stays because of it
		std::erase_if(Things, [&] (const TThing& Thing)
		{
			const Item_D& item = std::invoke(GetItem, Thing);
			FString file = FindConflict(item, bMetasAlone);
			const bool bStays = !file.IsEmpty();
			if (bStays)
			{
				left.emplace_back(std::move(file), item.Path);
			}
			return bStays;
		});
		for (const auto& [file, path] : left)
		{
			if (Things.empty())
			{
				Refuse(path, DescribeConflictedFile(file));
			}
			else
			{
				Note(FString::Format(
					"{}. {} is left out", DescribeConflictedFile(file),
					unicode::ToDisplayText(GetMountPathLeaf(path))));
				Out.LeftOut.push_back(path);
			}
		}
		if (Out.LeftOut.empty())
		{
			return;
		}
		SAssetCommand done;
		done.Kind = Command.Kind;
		done.Edit = Command.Edit;
		for (const TThing& thing : Things)
		{
			const Item_D& item = std::invoke(GetItem, thing);
			done.Items.push_back(*item.Asked);
			if (GetLeftMeta(*item.Asked).IsEmpty())
			{
				done.Items.back().From = item.Path;
			}
		}
		Out.TextWithoutThem = DescribeAssetCommand(done);
	}

	// Each item is a thing of its own, none of them within another.
	void RefuseNested (std::span<const Item_D> Items, FStringView Done)
	{
		for (const Item_D& item : Items)
		{
			for (const Item_D& other : Items)
			{
				if (&item != &other && IsMountPathAtOrBelow(item.Path, other.Path, false)
					&& (item.Path != other.Path || &other < &item))
				{
					Refuse(
						item.Path,
						item.Path == other.Path
							? FString::Format(
								"'{}' is named twice: it can be {} once", unicode::ToDisplayText(item.Path), Done)
							: FString::Format(
								"'{}' lies in '{}', which is {} too: take one of them",
								unicode::ToDisplayText(item.Path), unicode::ToDisplayText(other.Path), Done));
				}
			}
		}
	}

	// What the rules make of a file at MountPath; nullopt: they leave it out.
	[[nodiscard]] std::optional<EFileClass> Classify (FStringView MountPath)
	{
		if (Context.Rules == nullptr)
		{
			return EFileClass::Asset;
		}
		const FString folder(GetMountPathParent(MountPath));
		const auto [found, bNew] = ScopesHere.try_emplace(folder);
		if (bNew)
		{
			std::vector<SDiagnostic> problems;   // of the rule files, which the scan reports
			found->second = Context.Rules->OpenFolderScope(folder, problems);
		}
		const std::shared_ptr<const SScanScope>& scope = found->second;
		const std::optional<SFileVerdict> verdict =
			scope != nullptr ? Context.Rules->Classify(*scope, MountPath) : std::nullopt;
		return verdict.has_value() ? std::optional(verdict->Class) : std::nullopt;
	}

	// The file at From goes to To, and if it is a folder's rule file, its rules with it. Before anything is classified there.
	void AddNewFile (const std::filesystem::path& From, FStringView To)
	{
		if (IsRuleFileName(GetMountPathLeaf(To)))
		{
			const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(From);
			NewRules.emplace(
				FString(GetMountPathParent(To)).FoldCase(), bytes.has_value() ? ToText(*bytes) : FString());
		}
	}

	/**
	 * What the rules make of a new file, those of the folders that come with it included. Such rule files are read by an
	 * engine of the plan's own: the one of the project keeps what it knows of folders that are there.
	 */
	[[nodiscard]] std::optional<EFileClass> ClassifyNew (const FString& Path)
	{
		if (NewRules.empty() || Context.Rules == nullptr)
		{
			return Classify(Path);
		}
		if (OwnRules == nullptr)
		{
			OwnRules = std::make_unique<CRulesEngine>(*Context.Mounts, Context.Rules->GetOptions());
			OwnRules->LoadMountRules();
		}
		const std::shared_ptr<const SScanScope> scope = GetScope(FString(GetMountPathParent(Path)));
		const std::optional<SFileVerdict> verdict = scope != nullptr ? OwnRules->Classify(*scope, Path) : std::nullopt;
		return verdict.has_value() ? std::optional(verdict->Class) : std::nullopt;
	}

	/**
	 * An asset goes from From to To, and is found there again only if it is one there too. bNamed: the command names the file
	 * itself, and is refused then; what comes along with a folder goes all the same, and a note says what becomes of it. False:
	 * it is an asset, and would be none.
	 */
	[[nodiscard]] bool CheckNewPlace (const FString& From, const FString& To, bool bNamed)
	{
		if (!GetsMeta(GetClass(From)))
		{
			return true;
		}
		const std::optional<EFileClass> there = ClassifyNew(To);
		if (there.has_value() && GetsMeta(*there))
		{
			return true;
		}
		const FString place = unicode::ToDisplayText(To);
		const FString why = there.has_value() && *there == EFileClass::Unclaimed
			? FString::Format("no importer takes a file called '{}'", place)
			: FString::Format("the rules of its folder leave '{}' out", place);
		if (bNamed)
		{
			Refuse(From, why + ": it would be no asset");
		}
		else
		{
			Note(why + ": it will be no asset");
		}
		return false;
	}

	// MountPath with each folder above it that is there in the disk's spelling.
	[[nodiscard]] FString SpellFolders (FStringView MountPath)
	{
		FString path;
		bool bThere = true;
		for (const FString& folder : GetFoldersAbove(MountPath))
		{
			if (path.IsEmpty())
			{
				path = FString(GetMountPathParent(folder));
			}
			const FString child = JoinChild(path, GetMountPathLeaf(folder));
			const CFolderListings::SEntry* const entry = bThere ? FindEntry(child) : nullptr;
			bThere = entry != nullptr && entry->bDirectory && !entry->bLink;
			path = bThere ? JoinChild(path, entry->Name) : child;
		}
		return JoinChild(path.IsEmpty() ? GetMountPathParent(MountPath) : path.View(), GetMountPathLeaf(MountPath));
	}

	const PlanContext_H& Context;
	const SAssetCommand& Command;
	AssetCommandPlan_D& Out;
	std::vector<FString> Commented;   // files that are written anew and lose a `#` comment by it

protected:
	CFolderListings Listings;

private:
	// The first file of Item, a document or a meta, that holds the lines of both sides of a merge; empty: there is none.
	[[nodiscard]] FString FindConflict (const Item_D& Item, bool bMetasAlone)
	{
		FString found;
		const auto take = [&] (const std::optional<FString>& File)
		{
			const std::optional<std::filesystem::path> path = File.has_value() ? GetAbsolute(*File) : std::nullopt;
			const std::optional<std::vector<uint8>> bytes =
				path.has_value() ? platform::ReadFileBytes(*path) : std::nullopt;
			if (bytes.has_value() && FindConflictLine(ToText(*bytes)) != 0u)
			{
				found = *File;
			}
		};
		const auto look = [&] (uint32 Row)
		{
			SFileData file;
			if (!found.IsEmpty() || !Context.View->GetFile(Row, file))
			{
				return;
			}
			if (file.MetaState == EMetaState::Broken)
			{
				take(IsMetaPath(file.MountPath) ? std::optional(FString(file.MountPath)) : FindMeta(file.MountPath));
			}
			// Any other document has been read, so there is no need to look into each file of a folder.
			if (found.IsEmpty() && !bMetasAlone && IsDocumentPath(file.MountPath) && file.Record.IsValid()
				&& GetTables(*Context.View).Assets.ImportStatus[file.Record.Value] == EImportStatus::AnalyzeFailed)
			{
				take(FString(file.MountPath));
			}
		};
		if (const std::optional<uint32> folder = Item.bFolder ? Context.View->FindFolder(Item.Path) : std::nullopt)
		{
			Context.View->ForEachFileUnder(*folder, look);
		}
		else if (const std::optional<uint32> file = Context.View->FindFileExact(Item.Path))
		{
			look(*file);
		}
		return found;
	}

	void ListInto (const FString& Folder, Tree_D& OutTree)
	{
		OutTree.Folders.push_back(Folder);
		const std::optional<std::filesystem::path> absolute = GetAbsolute(Folder);
		const CFolderListings::Folder_D* const listed = absolute.has_value() ? &Listings.GetFolder(*absolute) : nullptr;
		if (listed == nullptr || !listed->Error.IsEmpty())
		{
			Refuse(
				Folder,
				FString::Format(
					"'{}' cannot be listed: {}", unicode::ToDisplayText(Folder),
					listed != nullptr ? unicode::ToDisplayText(listed->Error) : FString("it is in no mount")));
			return;
		}
		std::vector<const CFolderListings::SEntry*> entries;
		for (const auto& [folded, entry] : listed->Entries)
		{
			entries.push_back(&entry);
		}
		std::ranges::sort(entries, {}, [] (const CFolderListings::SEntry* Entry) { return Entry->Name.View(); });
		for (const CFolderListings::SEntry* entry : entries)
		{
			FString path = JoinChild(Folder, entry->Name);
			if (entry->bLink)
			{
				Refuse(
					path,
					FString::Format(
						"'{}' is a link to another place: no command goes through one", unicode::ToDisplayText(path)));
			}
			else if (entry->bDirectory)
			{
				ListInto(path, OutTree);
			}
			else
			{
				OutTree.Files.push_back(std::move(path));
			}
		}
	}

	// The names in MountPath that this command makes can be had on every platform.
	[[nodiscard]] bool CheckNames (FStringView MountPath, FStringView Subject)
	{
		std::vector<FString> paths = GetFoldersAbove(MountPath);
		std::erase_if(paths, [this] (const FString& Folder) { return FindEntry(Folder) != nullptr; });
		paths.emplace_back(MountPath);
		for (const FString& path : paths)
		{
			const FStringView name = GetMountPathLeaf(path);
			if (const FStringView reason = GetNonPortableNameReason(name); !reason.IsEmpty())
			{
				Refuse(
					Subject, FString::Format("'{}' is not a portable name: {}", unicode::ToDisplayText(name), reason),
					Path002);
				return false;
			}
		}
		return true;
	}

	[[nodiscard]] std::shared_ptr<const SScanScope> GetScope (const FString& Folder)
	{
		const auto [found, bNew] = Scopes.try_emplace(Folder.FoldCase());
		if (!bNew)
		{
			return found->second;
		}
		std::vector<SDiagnostic> problems;   // the scan's to report, once the files are there
		uint64 hash = 0u;
		const auto own = NewRules.find(Folder.FoldCase());
		std::shared_ptr<const SScanScope> scope;
		if (own != NewRules.end())
		{
			scope = OwnRules->EnterFolderFromText(GetOuterScope(Folder), Folder, own->second.View(), hash, problems);
		}
		else if (FindEntry(Folder) == nullptr && !IsMountRoot(Folder))
		{
			scope = OwnRules->EnterFolderFromText(GetOuterScope(Folder), Folder, std::nullopt, hash, problems);
		}
		else
		{
			scope = OwnRules->OpenFolderScope(Folder, problems);
		}
		Scopes[Folder.FoldCase()] = scope;
		return scope;
	}

	[[nodiscard]] std::shared_ptr<const SScanScope> GetOuterScope (const FString& Folder)
	{
		std::vector<SDiagnostic> problems;
		return IsMountRoot(Folder)
			? OwnRules->OpenScope(Folder, problems)
			: GetScope(FString(GetMountPathParent(Folder)));
	}

	[[nodiscard]] static FString GetNameKey (FStringView Alias, FStringView Name)
	{
		return FString::Format("{}:{}", Alias, Name).FoldCase();
	}

	std::unordered_set<FString> Claimed;                 // folded: the paths that this command gives
	std::vector<FString> Claims;                         // the same, in the order in which they were given
	std::unordered_set<FString> MadeFolders;             // folded
	std::unordered_map<FString, FString> ClaimedNames;   // folded "alias:name" -> the file that gets it
	std::unordered_map<FString, NameOwners_D> Names;
	std::unordered_map<FString, std::vector<SRecordId>> CompanionUsers;
	bool bNamesRead = false;
	bool bCompanionsRead = false;
	std::unordered_map<FString, std::shared_ptr<const SScanScope>> ScopesHere;   // by folder: as the rules are now
	std::unordered_map<FString, FString> NewRules;                               // folded folder -> the rule file it gets
	std::unique_ptr<CRulesEngine> OwnRules;                                      // with NewRules
	std::unordered_map<FString, std::shared_ptr<const SScanScope>> Scopes;       // of OwnRules, by folded folder
};


/**
 * A move and a rename, which is a move in its folder. All that a moved file needs to be found goes along: its meta, which
 * remembers the old path and the old primary name, and the files without a record that its importer reads beside it.
 */
class MovePlanner_T final : public FilePlanner_T
{
public:
	using FilePlanner_T::FilePlanner_T;

	[[nodiscard]] bool Plan ()
	{
		Out.Op = MakeOp("move");
		if (!IsReady() || !CollectRoots())
		{
			return false;
		}
		if (Command.Options.bMoveTogether && !TakeUsersAlong())
		{
			return false;
		}
		for (const Root_D& root : Roots)
		{
			PlaceRoot(root);
		}
		if (Out.Refusals.empty())
		{
			CheckNewPlaces();
		}
		if (Out.Refusals.empty())
		{
			AddSteps();
		}
		FindUses();
		return End();
	}

private:
	struct Root_D
	{
		Item_D Item;
		FString To;
	};


	struct Moved_D
	{
		FString From;
		FString To;
		std::optional<SRecordId> Record;
		std::optional<FString> Meta;   // as it is spelled now
		std::optional<NameChange_D> Name;
	};


	[[nodiscard]] bool CollectRoots ()
	{
		std::vector<FString> there;
		for (const AssetCommandItem_D& item : Command.Items)
		{
			std::optional<Item_D> found = Resolve(item);
			if (!found.has_value())
			{
				continue;
			}
			// In another case the folder above it is the same folder: only the file's own name can change its case.
			FString to = IsWellFormedMountPath(item.To) ? SpellFolders(item.To) : item.To;
			if (found->Path == to)
			{
				there.push_back(found->Path);
				continue;
			}
			Roots.push_back(Root_D { std::move(*found), std::move(to) });
		}
		LeaveOutConflicts(Roots, &Root_D::Item);
		std::vector<Item_D> items;
		for (const Root_D& root : Roots)
		{
			items.push_back(root.Item);
		}
		RefuseNested(items, "moved");
		if (Roots.empty() && Out.Refusals.empty())
		{
			Refuse(
				there.empty() ? FStringView() : there.front().View(),
				there.empty()
					? FString("it names nothing to move")
					: FString::Format("'{}' is there already", unicode::ToDisplayText(there.front())));
		}
		return Out.Refusals.empty();
	}

	// ---- What goes where ----

	void PlaceRoot (const Root_D& Root)
	{
		const FString& from = Root.Item.Path;
		if (Root.Item.bFolder && from.FoldCase() == Root.To.FoldCase())
		{
			Refuse(from, "rename the folder to another name first, then to this one");
			return;
		}
		if (Root.Item.bFolder && IsMountPathAtOrBelow(Root.To.FoldCase(), from.FoldCase(), false))
		{
			Refuse(from, FString::Format("'{}' cannot go into itself", unicode::ToDisplayText(from)));
			return;
		}
		const std::optional<FString> to = TakeTarget(Root.To, Root.Item.bFolder, from, from);
		if (!to.has_value())
		{
			return;
		}
		if (!Root.Item.bFolder)
		{
			AddFile(from, *to);
			AddCompanions(Root.Item, *to);
			return;
		}
		Tree_D tree;
		if (!ListTree(from, tree))
		{
			return;
		}
		for (const FString& folder : tree.Folders)
		{
			NewFolders.push_back(Rebase(folder, from, *to));
			OldFolders.push_back(folder);
		}
		for (const FString& file : tree.Files)
		{
			const bool bIsPaired = IsMetaPath(file) && FindSource(file).has_value();
			const FString target = Rebase(file, from, *to);
			if (!bIsPaired && CheckLength(target, false, file, file))
			{
				AddFile(file, target);
			}
		}
	}

	void AddFile (const FString& From, const FString& To)
	{
		NewFolders.emplace_back(GetMountPathParent(To));
		Moves.emplace(From, To);
		Moved_D& moved = Files.emplace_back(Moved_D { From, To, FindRecord(From), FindMeta(From), std::nullopt });
		if (moved.Record.has_value())
		{
			MovedRecords.insert(GetGuid(*moved.Record));
		}
	}

	void CheckNewPlaces ()
	{
		std::unordered_set<FString> named;
		for (const Root_D& root : Roots)
		{
			if (!root.Item.bFolder)
			{
				named.insert(root.Item.Path);
			}
		}
		for (const Moved_D& moved : Files)
		{
			if (const std::optional<std::filesystem::path> file = GetAbsolute(moved.From))
			{
				AddNewFile(*file, moved.To);
			}
		}
		for (const Moved_D& moved : Files)
		{
			(void)CheckNewPlace(moved.From, moved.To, named.contains(moved.From));
		}
	}

	// The files without a record that the asset's importer reads keep their place beside it.
	void AddCompanions (const Item_D& Item, const FString& To)
	{
		ForEachOwnCompanion(Item.Path, Item.Record, To, [&] (const FString& Companion, const FString& NewPath)
		{
			const bool bCovered = Moves.contains(Companion)
				|| std::ranges::any_of(Roots, [&Companion] (const Root_D& Root)
			{
				return IsMountPathAtOrBelow(Companion, Root.Item.Path, false);
			});
			if (bCovered)
			{
				return;
			}
			if (const std::optional<FString> target = TakeTarget(NewPath, false, Companion, Companion))
			{
				AddFile(Companion, *target);
			}
		});
	}

	// ---- Move together ----

	// Whether the roots alone would leave somebody without a file that it finds by path. An image that goes back beside its
	// model is where that looks for it. A folder that cannot be listed is refused.
	[[nodiscard]] bool BreaksALink ()
	{
		for (const Root_D& root : Roots)
		{
			if (!root.Item.bFolder)
			{
				Moves.emplace(root.Item.Path, root.To);
				ForEachOwnCompanion(
					root.Item.Path, root.Item.Record, root.To,
					[this] (const FString& Companion, const FString& NewPath) { Moves.emplace(Companion, NewPath); });
				continue;
			}
			Tree_D tree;
			(void)ListTree(root.Item.Path, tree);
			for (const FString& file : tree.Files)
			{
				Moves.emplace(file, Rebase(file, root.Item.Path, root.To));
			}
		}
		bool bBreaks = false;
		for (const auto& [from, to] : Moves)
		{
			ForEachLink(from, [&] (const FString& Other, bool bUser, FStringView, SRecordId, FStringView Wanted)
			{
				bBreaks = bBreaks
					|| (bUser
						? !IsStillFound(Other, from, Wanted)
						: !IsStillFound(from, Other, Wanted) && FindFile(Other));
			});
		}
		Moves.clear();
		return bBreaks;
	}

	// Whatever names a moved file by path, and whatever a moved file so names, joins the roots, and theirs in turn. All of it
	// goes to the one new folder with its places to each other kept. Where the roots alone break nothing, they go alone.
	[[nodiscard]] bool TakeUsersAlong ()
	{
		const bool bBreaks = BreaksALink();
		if (!bBreaks || !Out.Refusals.empty())
		{
			return Out.Refusals.empty();
		}
		const size_t named = Roots.size();
		std::vector<FString> waiting;
		const auto visit = [&] (const Item_D& Item)
		{
			if (!Item.bFolder)
			{
				waiting.push_back(Item.Path);
				return;
			}
			Tree_D tree;
			(void)ListTree(Item.Path, tree);
			waiting.insert(waiting.end(), tree.Files.begin(), tree.Files.end());
		};
		for (const Root_D& root : Roots)
		{
			visit(root.Item);
		}
		std::vector<FString> linked = FindLinked(std::move(waiting));
		if (!Out.Refusals.empty())
		{
			return false;
		}
		FString common;
		FString subject;
		if (FString problem = FindWhyNotTogether(linked, common, subject); !problem.IsEmpty())
		{
			Refuse(subject, std::move(problem));
			return false;
		}
		const FString destination(GetMountPathParent(Roots.front().To));
		for (FString& path : linked)
		{
			const std::optional<SRecordId> record = FindRecord(path);
			Roots.push_back(Root_D { Item_D { std::move(path), record, false }, {} });
		}
		for (Root_D& root : Roots)
		{
			root.To = Rebase(root.Item.Path, common, destination);
		}
		if (const size_t along = Roots.size() - named; along != 0u)
		{
			Note(FString::Format(
				"{} more {} from '{}' to '{}', '{}' the first", along, along == 1u ? "file goes" : "files go",
				unicode::ToDisplayText(common), unicode::ToDisplayText(destination),
				unicode::ToDisplayText(GetMountPathLeaf(Roots[named].Item.Path))));
		}
		return true;
	}

	// Why Linked cannot go along with the roots, which is about OutSubject; empty: it can. OutCommon: the lowest folder that all
	// of it lies in.
	[[nodiscard]] FString FindWhyNotTogether (
		const std::vector<FString>& Linked,
		FString& OutCommon,
		FString& OutSubject) const
	{
		const FString destination(GetMountPathParent(Roots.front().To));
		std::vector<FString> chosen;
		OutCommon = FString(GetMountPathParent(Roots.front().Item.Path));
		for (const Root_D& root : Roots)
		{
			const FStringView folder = GetMountPathParent(root.Item.Path);
			if (GetMountPathParent(root.To) != destination || folder == destination
				|| GetMountPathLeaf(root.To) != GetMountPathLeaf(root.Item.Path))
			{
				OutSubject = root.Item.Path;
				return "what uses it by its path can only come along to another folder, and all of it keeps its name";
			}
			OutCommon = FString(GetCommonFolder(OutCommon, folder));
			chosen.push_back(root.Item.Path);
		}
		for (const FString& path : Linked)
		{
			OutCommon = FString(GetCommonFolder(OutCommon, GetMountPathParent(path)));
		}
		OutSubject = Roots.front().Item.Path;
		if (OutCommon.IsEmpty())
		{
			return "what would come along lies in another mount";
		}
		return FindWhyNotInto(OutCommon, destination, Linked, chosen, OldLink, OutSubject);
	}

	// What one link by path after another leads to from the files that wait, without what the roots hold; the first of these
	// links that leads over an old path stays in OldLink.
	[[nodiscard]] std::vector<FString> FindLinked (std::vector<FString> Waiting)
	{
		OldLink.reset();
		std::vector<FString> linked;
		std::unordered_set<FString> seen;
		while (!Waiting.empty())
		{
			const FString path = std::move(Waiting.back());
			Waiting.pop_back();
			ForEachLink(path, [&] (const FString& Other, bool bUser, FStringView, SRecordId, FStringView Wanted)
			{
				const FString& file = bUser ? path : Other;
				if (!EqualPortable(Wanted, file) && !OldLink.has_value())
				{
					OldLink = OldLink_D { bUser ? Other : path, file, FString(Wanted) };
				}
				const bool bThere = std::ranges::any_of(
					Roots,
					[&Other] (const Root_D& Root) { return IsMountPathAtOrBelow(Other, Root.Item.Path, false); });
				if (bThere || !seen.insert(Other).second || FindFile(Other) != Other
					|| !ResolveIn(*Context.Writer, Other).has_value())
				{
					return;   // what is missing, or lies in the engine, cannot come along: it is in the lists
				}
				linked.push_back(Other);
				Waiting.push_back(Other);
			});
		}
		return linked;
	}

	// ---- What breaks ----

	[[nodiscard]] const FString& GetNewPath (const FString& Path) const
	{
		const auto found = Moves.find(Path);
		return found != Moves.end() ? found->second : Path;
	}

	// Whether User finds File after the move by the name by which it looks for it, the path from its own folder to Wanted, which
	// may be in other letters than the disk's; or as it does now, where neither goes to another folder.
	[[nodiscard]] bool IsStillFound (const FString& User, const FString& File, FStringView Wanted) const
	{
		const FStringView folder = GetMountPathParent(User);
		const FStringView newFolder = GetMountPathParent(GetNewPath(User));
		const FString& newFile = GetNewPath(File);
		return (folder == newFolder && (newFile == File || EqualPortable(newFile, Wanted)))
			|| EqualPortable(GetRelativeName(folder, Wanted), GetRelativeName(newFolder, newFile));
	}

	void FindUses ()
	{
		std::unordered_map<FString, FString> coming;   // by the folded path
		for (const auto& [from, to] : Moves)
		{
			coming.emplace(to.FoldCase(), to);
		}
		for (const Moved_D& moved : Files)
		{
			ForEachLink(
				moved.From,
				[&] (const FString& Other, bool bUser, FStringView FieldPath, SRecordId User, FStringView Wanted)
			{
				if (bUser && !IsStillFound(Other, moved.From, Wanted))
				{
					AddUse(User, FieldPath, AssetUseKind_E::Path);
				}
				else if (!bUser && !Moves.contains(Other) && !IsStillFound(moved.From, Other, Wanted)
					&& FindFile(Other))
				{
					LeaveBehind(Other, FindPlace(moved.From, moved.To, Wanted), coming, Moves);
				}
			});
		}
		AddCodeUses([this] (const CodeUse_D& Use)
		{
			return !Use.Path.IsEmpty() && MovedRecords.contains(Use.Resolved.Guid);
		});
		SortUses();
		const auto isFileUse = [] (const AssetUse_D& Use) { return Use.Kind == AssetUseKind_E::Path; };
		if (!Command.Options.bMoveTogether && (!Out.LeftBehind.empty() || std::ranges::any_of(Out.Uses, isFileUse)))
		{
			std::vector<FString> files;
			for (const Moved_D& moved : Files)
			{
				files.push_back(moved.From);
			}
			Out.GoAlong = FindLinked(std::move(files));
			FString common;
			FString subject;
			Out.WhyNotTogether = FindWhyNotTogether(Out.GoAlong, common, subject);
		}
	}

	// ---- The steps ----

	void AddSteps ()
	{
		for (const FString& folder : NewFolders)
		{
			MakeFolders(folder);
		}
		TakeNames();
		std::vector<SAssetOpStep> rewrites;
		for (const Moved_D& moved : Files)
		{
			Out.Op.Steps.push_back(MakeStep(EAssetOpStep::Move, moved.From, moved.To));
			if (!moved.Meta.has_value())
			{
				if (moved.Record.has_value() && GetsMeta(GetClass(moved.From)))
				{
					Note(FString::Format(
						"'{}' has no meta yet: nothing will lead from its old path to the new one",
						unicode::ToDisplayText(moved.From)));
				}
				continue;
			}
			const FString metaTo = GetMetaPath(moved.To);
			if (*moved.Meta != metaTo)
			{
				Out.Op.Steps.push_back(MakeStep(EAssetOpStep::Move, *moved.Meta, metaTo));
			}
			MovedMeta_D meta = PlanMovedMeta(*Context.Writer, *moved.Meta, moved.From, moved.To, moved.Name);
			Out.Op.PlannedGuids.insert(Out.Op.PlannedGuids.end(), meta.Guids.begin(), meta.Guids.end());
			if (!meta.Error.IsEmpty())
			{
				Refuse(moved.From, std::move(meta.Error));
			}
			if (!meta.Warning.IsEmpty())
			{
				Note(std::move(meta.Warning));
			}
			if (meta.Rewrite.has_value())
			{
				rewrites.push_back(std::move(*meta.Rewrite));
			}
			if (meta.bCommented)
			{
				Commented.push_back(*moved.Meta);
			}
		}
		std::ranges::move(rewrites, std::back_inserter(Out.Op.Steps));
		// The folders that are empty now, those within others first.
		for (const FString& folder : std::views::reverse(OldFolders))
		{
			Out.Op.Steps.push_back(MakeStep(EAssetOpStep::RemoveEmptyFolder, folder));
		}
	}

	// A primary asset that is called as its file gets another name with it, and is still found by the one it had.
	void TakeNames ()
	{
		std::unordered_map<FString, PrimaryName_D> changed;   // by the old path
		for (const Moved_D& moved : Files)
		{
			const std::optional<PrimaryName_D> name =
				moved.Record.has_value() ? GetNameOfFile(*moved.Record) : std::nullopt;
			if (name.has_value()
				&& FString(GetAssetStem(GetMountPathLeaf(moved.To))).FoldCase() != name->Name.FoldCase())
			{
				changed.emplace(moved.From, *name);
			}
		}
		for (Moved_D& moved : Files)
		{
			const auto found = changed.find(moved.From);
			if (found == changed.end())
			{
				continue;
			}
			const FString& alias = found->second.Alias;
			const FString& old = found->second.Name;
			const FString name(GetAssetStem(GetMountPathLeaf(moved.To)));
			const bool bTaken =
				!TakeName(alias, name, moved.To, [&] (SRecordId Owner) { return changed.contains(GetPath(Owner)); });
			if (bTaken)
			{
				continue;
			}
			moved.Name = NameChange_D { old, name };   // what a reference by name still finds it by
			NoteFormerNames(moved, alias, old, name);
		}
	}

	// What a scan would say of the names afterwards (NAME003).
	void NoteFormerNames (const Moved_D& Moved, const FString& Alias, const FString& Old, const FString& New)
	{
		for (const SRecordId other : FindNames(Alias, Old).Former)
		{
			if (other != *Moved.Record)
			{
				Note(FString::Format(
					"former name '{}:{}' is also a former name of {}: it finds none of them until one drops it", Alias,
					Old, GetPath(other)));
			}
		}
		for (const SRecordId other : FindNames(Alias, New).Former)
		{
			if (other != *Moved.Record)
			{
				Note(FString::Format(
					"'{}': former name '{}:{}' is the name of {} now: it finds that asset, never this one",
					GetPath(other), Alias, New, Moved.To));
			}
		}
	}

	std::vector<Root_D> Roots;
	std::vector<Moved_D> Files;
	std::unordered_map<FString, FString> Moves;   // the old path of each moved file -> its new one
	std::optional<OldLink_D> OldLink;
	std::set<SGuid> MovedRecords;
	std::vector<FString> NewFolders;
	std::vector<FString> OldFolders;
};


// A deletion. Whatever still names what goes stays as it is, and is a broken reference until somebody mends it.
class DeletePlanner_T final : public FilePlanner_T
{
public:
	using FilePlanner_T::FilePlanner_T;

	[[nodiscard]] bool Plan ()
	{
		Out.Op = MakeOp("delete");
		if (!IsReady())
		{
			return false;
		}
		const std::vector<Item_D> items = ResolveItems();
		std::vector<FString> folders;
		uint32 others = 0u;   // files in the folders that no list of assets shows
		FString other;        // the last of them
		for (const Item_D& item : items)
		{
			if (!item.bFolder)
			{
				if (!item.Asked->With.IsValid() || IsStillSpare(item))
				{
					AddFile(item.Path);
				}
				continue;
			}
			Tree_D tree;
			(void)ListTree(item.Path, tree);
			folders.insert(folders.end(), tree.Folders.begin(), tree.Folders.end());
			for (const FString& file : tree.Files)
			{
				const bool bPaired = IsMetaPath(file) && FindSource(file).has_value();
				if (!bPaired && !FindRecord(file).has_value())
				{
					++others;
					other = file;
				}
				AddFile(file);
			}
		}
		if (others != 0u)
		{
			Note(
				others == 1u
					? FString::Format(
						"'{}' is no asset and is deleted too", unicode::ToDisplayText(GetMountPathLeaf(other)))
					: FString::Format("{} files that are no assets are deleted too", others));
		}
		if (items.empty() && Out.Refusals.empty())
		{
			Refuse({}, "it names nothing to delete");
		}
		if (!Out.Refusals.empty())
		{
			return false;
		}
		for (const Item_D& item : items)
		{
			AddCompanions(item);
		}
		for (const FString& folder : std::views::reverse(folders))
		{
			Out.Op.Steps.push_back(MakeStep(EAssetOpStep::RemoveEmptyFolder, folder));
		}
		FindUses();
		return End();
	}

private:
	// Whether the lone meta that Item names still says what the meta of the asset With says. False, with the reason: git may have
	// written it again since somebody was shown that it does.
	[[nodiscard]] bool IsStillSpare (const Item_D& Item)
	{
		const std::optional<SRecordId> asset = Context.View->Find(Item.Asked->With);
		const std::optional<FString> kept = asset.has_value() ? FindMeta(GetPath(*asset)) : std::nullopt;
		if (kept.has_value() && IsMetaPath(Item.Path))
		{
			const std::optional<SAssetMeta> own = ReadMeta(*kept);
			const std::optional<SAssetMeta> spare = ReadMeta(Item.Path);
			if (!own.has_value() || !spare.has_value())
			{
				return false;
			}
			if (own->Guid == spare->Guid && HasSameSettings(*own, *spare))
			{
				return true;
			}
		}
		Refuse(Item.Path, FString::Format("'{}' has changed since: look again", unicode::ToDisplayText(Item.Path)));
		return false;
	}

	// A source goes before its meta: what stops between the two leaves an orphan meta, which is reported, and never a file
	// without one, which would get a new identity.
	void AddFile (const FString& Path)
	{
		if (!Gone.insert(Path).second)
		{
			return;
		}
		if (IsMetaPath(Path) && FindSource(Path).has_value())
		{
			Gone.erase(Path);
			return;   // it goes with its source
		}
		Out.Op.Steps.push_back(MakeStep(EAssetOpStep::Trash, Path));
		if (const std::optional<SRecordId> record = FindRecord(Path))
		{
			Records.push_back(*record);
		}
		if (const std::optional<FString> meta = FindMeta(Path); meta.has_value() && Gone.insert(*meta).second)
		{
			Out.Op.Steps.push_back(MakeStep(EAssetOpStep::Trash, *meta));
		}
	}

	// A file without a record beside the asset, which only assets that go read, goes too: nothing would name it any more.
	void AddCompanions (const Item_D& Item)
	{
		if (!Item.Record.has_value())
		{
			return;
		}
		const FStringView folder = GetMountPathParent(Item.Path);
		Context.View->ForEachCompanion(*Item.Record, [&] (FStringView Path)
		{
			const std::optional<FString> companion = FindFile(Path);
			const bool bGoes = companion.has_value() && IsMountPathAtOrBelow(*companion, folder, false)
				&& !FindRecord(*companion).has_value()
				&& std::ranges::all_of(
					FindCompanionUsers(*companion), [this] (SRecordId User) { return Gone.contains(GetPath(User)); });
			if (bGoes && !Gone.contains(*companion))
			{
				AddFile(*companion);
				Note(FString::Format(
					"'{}' is deleted too: only '{}' uses it", unicode::ToDisplayText(*companion),
					unicode::ToDisplayText(GetMountPathLeaf(Item.Path))));
			}
		});
	}

	void FindUses ()
	{
		std::set<SGuid> guids;
		for (const SRecordId record : Records)
		{
			SAssetData data;
			if (Context.View->GetRecord(record, data))
			{
				guids.insert(data.Id.Guid);
			}
		}
		// A reference may still find something: what the asset was made into once, though that was undone, or an asset that had
		// the name or the path before it.
		const IdLedgerLines_T ledger(Context);
		const auto getPath = [this] (std::optional<SRecordId> Lead)
		{
			return Lead.has_value() ? GetPath(*Lead) : FString();
		};
		for (const SRecordId record : Records)
		{
			Context.View->ForEachReferencer(record, EDepFlags {}, EDepFlags {}, [&] (const SDependencyView& Edge)
			{
				if (!Gone.contains(GetPath(Edge.From)))
				{
					const bool bRow = HasAnyFlags(Edge.Flags, EDepFlags::Row);
					const bool bPath = HasAnyFlags(Edge.Flags, EDepFlags::Path | EDepFlags::Build);
					bool bFormer = !Edge.bGuidTarget && !Edge.bNameTarget;
					const std::optional<SRecordId> lead = Edge.bGuidTarget ? ledger.Find(Edge.TargetId, guids)
						: Edge.bNameTarget ? ledger.FindName(Edge.TargetPath, guids, bFormer)
						: ledger.FindPath(Edge.TargetPath, guids);
					AddUse(
						Edge.From, Edge.FieldPath,
						bRow ? AssetUseKind_E::Row : bPath ? AssetUseKind_E::Path : AssetUseKind_E::Reference,
						getPath(lead), bFormer && lead.has_value());
				}
			});
		}
		for (const FString& file : Gone)
		{
			for (const SRecordId user : FindCompanionUsers(file))
			{
				if (!Gone.contains(GetPath(user)))
				{
					AddUse(user, {}, AssetUseKind_E::Path);
				}
			}
		}
		AddCodeUses(
			[&guids] (const CodeUse_D& Use) { return guids.contains(Use.Resolved.Guid); }, [&] (const CodeUse_D& Use)
		{
			return Use.Guid.IsValid()
				? getPath(ledger.Find(SAssetId { Use.Guid, Use.Resolved.SubId }, guids))
				: FString();
		});
		SortUses();
		for (FString& sentence : DescribeLedgerLeads(Out.Uses))
		{
			Note(std::move(sentence));
		}
		const std::vector<FString> targets(Gone.begin(), Gone.end());
		FString unread = DescribeUnreadDocuments(
			*Context.View, targets, [this] (FStringView Path) { return Gone.contains(FString(Path)); });
		if (!unread.IsEmpty())
		{
			Note(std::move(unread));
		}
	}

	std::unordered_set<FString> Gone;
	std::vector<SRecordId> Records;
};


// ---- What is made anew ----

// A meta for a new file at Source: its identity, and nothing that the rules already say.
[[nodiscard]] std::optional<SAssetOpStep> MakeMetaStep (
	FilePlanner_T& Planner,
	FStringView Source,
	const SAssetMeta& Meta)
{
	FString text;
	SDiagnostic error;
	if (!EmitMeta(Meta, text, &error))
	{
		Planner.Refuse(
			Source,
			FString::Format("cannot write the meta of '{}': {}", unicode::ToDisplayText(Source), error.Message));
		return std::nullopt;
	}
	SAssetOpStep step = MakeStep(EAssetOpStep::WriteFile, GetMetaPath(Source));
	step.Bytes.assign(text.View().AsBytes().begin(), text.View().AsBytes().end());
	return step;
}

[[nodiscard]] SAssetOpStep MakeTextStep (FStringView Path, FStringView Text)
{
	SAssetOpStep step = MakeStep(EAssetOpStep::WriteFile, Path);
	step.Bytes.assign(Text.AsBytes().begin(), Text.AsBytes().end());
	return step;
}

// The first bytes of a folder's rule file: no rule yet, and where they are explained.
constexpr FStringLiteral kNewRuleFile =
	"# The rules of this folder and of those in it: what is an asset here, and with which settings (Docs/Assets.md).\n";

/**
 * A document of the type as somebody starts it: its header, and no field, since each has its default. nullopt, with the
 * reason: no type that a document is made of, or one whose module is not loaded.
 */
[[nodiscard]] std::optional<FString> MakeNewDocument (
	FStringView TypeName,
	FStringView RowTypeName,
	reflect::TypeId& OutType,
	EAssetTypeIndex& OutAssetType,
	FString& OutProblem)
{
	const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
	const reflect::TypeId type = FindBoundDocumentType(TypeName);
	const SDocumentRoute route = RouteDocument(TypeName, RowTypeName);
	if (!route.IsRouted() || type == reflect::InvalidTypeId)
	{
		OutProblem = !route.IsRouted() ? route.Problem : FString::Format("the module of '{}' is not loaded", TypeName);
		return std::nullopt;
	}
	reflect::CDataTreeEdit edit;
	const uint32 root = edit.ResetToMap();
	edit.SetScalar(root, "$type", types.Get(type)->Name);
	const uint32 version = types.Get(type)->Version;
	if (version > 1u)
	{
		edit.SetScalar(root, "$version", FString::Format("{}", version));
	}
	if (type == reflect::core_types::Get().DataTable)
	{
		const reflect::TypeId row = FindBoundDocumentType(RowTypeName);
		if (row == reflect::InvalidTypeId)
		{
			OutProblem = FString::Format("the module of '{}' is not loaded", RowTypeName);
			return std::nullopt;
		}
		edit.SetScalar(root, "$rowType", types.Get(row)->Name);
		if (types.Get(row)->Version > 1u)
		{
			edit.SetScalar(root, "$rowVersion", FString::Format("{}", types.Get(row)->Version));
		}
		edit.SetMap(root, "Rows");
	}
	reflect::CDataTree tree;
	SDiagnostic error;
	FString text;
	if (!edit.Finish(tree, &error) || !reflect::EmitDocument(tree, type, text, &error))
	{
		OutProblem = error.Message;
		return std::nullopt;
	}
	OutType = type;
	OutAssetType = route.AssetType;
	return text;
}

void PlanNewRuleFile (FilePlanner_T& Planner, FStringView Path)
{
	if (!IsRuleFileName(GetMountPathLeaf(Path)))
	{
		Planner.Refuse(
			Path,
			FString::Format(
				"'{}' needs a type: only a folder's {} is a file without one", unicode::ToDisplayText(Path),
				RuleFileName));
		return;
	}
	const FString named = JoinChild(GetMountPathParent(Path), RuleFileName);
	if (const std::optional<FString> to = Planner.TakeRuleFile(named, named))
	{
		Planner.MakeFolders(GetMountPathParent(*to));
		Planner.Out.Op.Steps.push_back(MakeTextStep(*to, kNewRuleFile));
	}
}

void PlanNewDocument (FilePlanner_T& Planner, FStringView Path)
{
	const AssetCommandOptions_D& options = Planner.Command.Options;
	reflect::TypeId type = reflect::InvalidTypeId;
	EAssetTypeIndex assetType = EAssetTypeIndex::Invalid;
	FString problem;
	const std::optional<FString> text =
		MakeNewDocument(options.DocumentType, options.RowType, type, assetType, problem);
	if (!text.has_value())
	{
		Planner.Refuse(Path, std::move(problem));
		return;
	}
	if (!IsDocumentPath(Path))
	{
		Planner.Refuse(
			Path, FString::Format("'{}' is no document: its name has to end in .frt", unicode::ToDisplayText(Path)));
		return;
	}
	const std::optional<FString> to = Planner.TakeTarget(Path, false, Path);
	if (!to.has_value())
	{
		return;
	}
	const std::optional<EFileClass> made = Planner.Classify(*to);
	if (!made.has_value() || !GetsMeta(*made))
	{
		Planner.Refuse(
			*to,
			FString::Format(
				"the rules of its folder leave '{}' out: it would be no asset", unicode::ToDisplayText(*to)));
		return;
	}
	const FStringView alias = GetPrimaryAlias(assetType, type);
	const FStringView stem = GetAssetStem(GetMountPathLeaf(*to));
	if (!alias.IsEmpty() && !Planner.TakeName(alias, stem, *to, [] (SRecordId) { return false; }))
	{
		return;
	}
	SAssetMeta meta;
	meta.Guid = SGuid::NewRandom();
	std::optional<SAssetOpStep> step = MakeMetaStep(Planner, *to, meta);
	if (!step.has_value())
	{
		return;
	}
	Planner.MakeFolders(GetMountPathParent(*to));
	Planner.Out.Op.Steps.push_back(std::move(*step));   // first: the file never stands there without its identity
	Planner.Out.Op.Steps.push_back(MakeTextStep(*to, *text));
	Planner.Out.Op.PlannedGuids.push_back(meta.Guid);
}

// ---- What a meta says ----

// One edit of the keys that a person may change of a meta. False, with the reason.
[[nodiscard]] bool ApplyMetaEdit (SAssetMeta& Meta, const reflect::SReflectedEdit& Edit, FString& OutProblem)
{
	const reflect::HDataNode value = Edit.Value.GetRoot();
	const bool bReset = Edit.Op == reflect::EReflectedEditOp::Reset;
	const bool bSet = Edit.Op == reflect::EReflectedEditOp::Set;
	const FStringView path = Edit.FieldPath;
	if (path == "RebuildNonce" && (bSet || bReset))
	{
		if (bReset)
		{
			Meta.RebuildNonce.reset();
			return true;
		}
		const FStringView text = value.IsScalar() && !value.IsNull() ? value.GetText() : FStringView();
		const std::optional<SGuid> nonce = text.IsEmpty() ? SGuid::NewRandom() : SGuid::Parse(text);
		if (!nonce.has_value() || !nonce->IsValid())
		{
			OutProblem = FString::Format("RebuildNonce takes a GUID, and '{}' is none", unicode::ToDisplayText(text));
			return false;
		}
		Meta.RebuildNonce = nonce;
		return true;
	}
	if (path == "Labels" && (bSet || bReset))
	{
		Meta.Labels.clear();
		if (bReset || value.IsNull())
		{
			return true;
		}
		if (!value.IsSequence())
		{
			OutProblem = "Labels takes a list of names";
			return false;
		}
		for (uint32 index = 0u; index < value.GetCount(); ++index)
		{
			const reflect::HDataNode label = value.GetChild(index).Value;
			if (!label.IsScalar() || label.GetText().IsEmpty())
			{
				OutProblem = "a label is a name";
				return false;
			}
			Meta.Labels.emplace_back(label.GetText());
		}
		return true;
	}
	constexpr FStringLiteral kLabels = "Labels.";
	if (path.StartsWith(kLabels) && path.Len() > kLabels.Len())
	{
		const FString label(path.RightChop(kLabels.Len()));
		std::erase(Meta.Labels, label);
		if (Edit.Op == reflect::EReflectedEditOp::AddKey)
		{
			Meta.Labels.push_back(label);
			return true;
		}
		if (Edit.Op == reflect::EReflectedEditOp::RemoveKey)
		{
			return true;
		}
	}
	OutProblem = FString::Format("a command cannot change '{}' of a meta", unicode::ToDisplayText(path));
	return false;
}

// Meta, of the asset at Path, with what the meta at From says: one that git wrote again at a place which the asset has left.
[[nodiscard]] bool TakeLeftSettings (FilePlanner_T& Planner, const FString& Path, const FString& From, SAssetMeta& Meta)
{
	if (!IsMetaPath(From) || !Planner.FindFile(From).has_value() || Planner.FindSource(From).has_value())
	{
		Planner.Refuse(Path, FString::Format("'{}' has changed since: look again", unicode::ToDisplayText(From)));
		return false;
	}
	if (!ResolveIn(*Planner.Context.Writer, From).has_value())
	{
		Planner.Refuse(Path, "These files are in engine and project: do it in two steps");
		return false;
	}
	std::optional<SAssetMeta> left = Planner.ReadMeta(From);
	if (!left.has_value())
	{
		return false;
	}
	if (left->Guid != Meta.Guid)
	{
		Planner.Refuse(Path, FString::Format("'{}' is the meta of another asset", unicode::ToDisplayText(From)));
		return false;
	}
	TakeSettings(Meta, std::move(*left));
	return true;
}

void PlanMetaEdit (FilePlanner_T& Planner, const FilePlanner_T::Item_D& Item)
{
	const std::optional<FString> path = Item.bFolder ? std::nullopt : Planner.FindMeta(Item.Path);
	if (!path.has_value())
	{
		Planner.Refuse(Item.Path, FString::Format("'{}' has no meta yet", unicode::ToDisplayText(Item.Path)));
		return;
	}
	const std::optional<std::filesystem::path> absolute = Planner.GetAbsolute(*path);
	const std::optional<std::vector<uint8>> bytes =
		absolute.has_value() ? platform::ReadFileBytes(*absolute) : std::nullopt;
	std::optional<SAssetMeta> meta = Planner.ReadMeta(*path);
	if (!bytes.has_value() || !meta.has_value())
	{
		return;
	}
	const FString left(GetLeftMeta(*Item.Asked));
	if (!left.IsEmpty())
	{
		if (!TakeLeftSettings(Planner, Item.Path, left, *meta))
		{
			return;
		}
	}
	else if (FString problem; !ApplyMetaEdit(*meta, Planner.Command.Edit, problem))
	{
		Planner.Refuse(*path, std::move(problem));
		return;
	}
	std::optional<SAssetOpStep> step = MakeMetaStep(Planner, Item.Path, *meta);
	if (!step.has_value())
	{
		return;
	}
	if (!std::ranges::equal(step->Bytes, *bytes))
	{
		step->Path = *path;
		step->Prior = EAssetOpPrior::Holds;
		step->PriorHash = hash::HashContent(*bytes);
		Planner.Out.Op.Steps.push_back(std::move(*step));
		if (HasComments(*bytes))
		{
			Planner.Commented.push_back(*path);
		}
	}
	if (!left.IsEmpty())
	{
		Planner.Out.Op.Steps.push_back(MakeStep(EAssetOpStep::Trash, left));
	}
}

// ---- Copies ----

// "Rifle" of "Rifle_2", when something is called "Rifle": the next copy is one more of the same row.
[[nodiscard]] FStringView GetCopyStem (FStringView Stem, TFunctionRef<bool(FStringView)> IsTaken)
{
	const uint32 bar = Stem.FindLast('_');
	const FStringView number = bar != FStringView::NotFound ? Stem.RightChop(bar + 1u) : FStringView();
	const bool bNumbered = !number.IsEmpty() && number.Len() < 6u && bar != 0u
		&& std::ranges::all_of(number, [] (char Digit) { return Digit >= '0' && Digit <= '9'; });
	return bNumbered && IsTaken(Stem.Left(bar)) ? Stem.Left(bar) : Stem;
}

// The value of the field at Path below Node. A row's key may have dots in it, where a path has them between its parts.
[[nodiscard]] uint32 FindField (const reflect::CDataTreeEdit& Tree, uint32 Node, FStringView Path)
{
	if (const uint32 found = Tree.Find(Node, Path); found != reflect::CDataTreeEdit::InvalidNode)
	{
		return found;
	}
	if (Tree.GetKind(Node) != reflect::EDataNodeKind::Map)
	{
		return reflect::CDataTreeEdit::InvalidNode;
	}
	for (uint32 dot = Path.Find('.'); dot != FStringView::NotFound; dot = Path.Find('.', dot + 1u))
	{
		const uint32 child = Tree.FindChild(Node, Path.Left(dot));
		const uint32 found = child != reflect::CDataTreeEdit::InvalidNode
			? FindField(Tree, child, Path.RightChop(dot + 1u))
			: reflect::CDataTreeEdit::InvalidNode;
		if (found != reflect::CDataTreeEdit::InvalidNode)
		{
			return found;
		}
	}
	return reflect::CDataTreeEdit::InvalidNode;
}

/**
 * The text of a document with its references changed, or nullopt: nothing to change, or, with a reason in OutProblem, it can
 * be read or written by nobody here. Texts: the fields that name an asset in words, and what they say from now on.
 */
[[nodiscard]] std::optional<FString> RewriteDocument (
	const reflect::CDataTree& Tree,
	const SDocumentRoute& Route,
	std::span<const ReferenceChange_D> Changes,
	std::span<const std::pair<FString, FString>> Texts,
	FString& OutProblem)
{
	if (IsNewerDocument(Route.IsRouted() ? Route.Type : reflect::InvalidTypeId, Tree.GetRoot()))
	{
		OutProblem = "was written by a newer engine";
		return std::nullopt;
	}
	reflect::CDataTreeEdit edit(Tree);
	std::vector<FString> left;   // none: a changed GUID is an asset's
	bool bChanged = RewriteReferences(edit, Changes, left);
	for (const auto& [field, text] : Texts)
	{
		const uint32 node = FindField(edit, edit.GetRoot(), field);
		if (edit.GetKind(node) == reflect::EDataNodeKind::Scalar && edit.GetText(node) != text)
		{
			bChanged = edit.SetScalarText(node, text, edit.GetScalarStyle(node)) || bChanged;
		}
	}
	if (!bChanged)
	{
		return std::nullopt;
	}
	reflect::CDataTree tree;
	SDiagnostic error;
	FString text;
	if (!edit.Finish(tree, &error) || !reflect::EmitDocument(tree, Route.Type, text, &error))
	{
		OutProblem = FString::Format("cannot be written: {}", error.Message);
		return std::nullopt;
	}
	if (!FitsOpJournalFrame(MakeTextStep({}, text)))
	{
		OutProblem = "is too large to be rewritten in one operation";
		return std::nullopt;
	}
	return text;
}

// The references that a meta holds, under its SubAssets.
void RewriteMeta (SAssetMeta& Meta, std::span<const ReferenceChange_D> Changes)
{
	reflect::CDataTreeEdit edit(Meta.SubAssets);
	reflect::CDataTree subAssets;
	std::vector<FString> left;
	if (RewriteReferences(edit, Changes, left) && edit.Finish(subAssets))
	{
		Meta.SubAssets = std::move(subAssets);
	}
}


/**
 * A copy of assets and of whole folders. Each copied asset is an asset of its own: it gets a new identity, and what the copies
 * of one command say of each other they say of the copies. Whatever else they name stays what it was.
 */
class DuplicatePlanner_T final : public FilePlanner_T
{
public:
	using FilePlanner_T::FilePlanner_T;

	[[nodiscard]] bool Plan ()
	{
		Out.Op = MakeOp("duplicate");
		if (!IsReady() || !CollectRoots())
		{
			return false;
		}
		if (Command.Options.bMoveTogether && !TakeUsedAlong())
		{
			return false;
		}
		for (const auto& [item, asked] : Roots)
		{
			if (item.bFolder)
			{
				PlaceFolder(item.Path, asked);
			}
			else
			{
				PlaceFile(item, asked);
			}
		}
		if (Out.Refusals.empty())
		{
			AddCompanions();
		}
		if (Out.Refusals.empty())
		{
			CheckNewPlaces();
		}
		if (Out.Refusals.empty())
		{
			ReadMetas();
		}
		if (Out.Refusals.empty())
		{
			AddSteps();
			FindLeftBehind();
		}
		return End();
	}

private:
	struct Copy_D
	{
		FString From;
		FString To;
		std::optional<SRecordId> Record;
		std::optional<FString> Meta;   // of the original, as it is spelled
		std::optional<SAssetMeta> NewMeta;
		FString Folder;   // the folder that is copied with it; empty: the file alone
		FString NewFolder;
		bool bAsset = true;   // false: an asset, and its copy is none
	};


	struct Copied_D
	{
		std::set<std::pair<FString, FString>> Files;     // each original and where its copy goes
		std::set<std::pair<FString, FString>> Folders;   // the same of those that are copied whole
	};


	[[nodiscard]] bool CollectRoots ()
	{
		std::vector<Item_D> items;
		for (const AssetCommandItem_D& item : Command.Items)
		{
			// What is copied may lie in a mount that this process only reads.
			std::optional<Item_D> found = Resolve(item, true);
			if (!found.has_value())
			{
				continue;
			}
			if (!found->bFolder && IsMetaPath(found->Path))
			{
				Refuse(
					found->Path,
					FString::Format(
						"'{}' is the meta of no file: there is no asset", unicode::ToDisplayText(found->Path)));
				continue;
			}
			Roots.emplace_back(std::move(*found), item);
		}
		LeaveOutConflicts(Roots, [] (const auto& Root) -> const Item_D& { return Root.first; });
		for (const auto& [found, item] : Roots)
		{
			items.push_back(found);
		}
		RefuseNested(items, "duplicated");
		if (Roots.empty() && Out.Refusals.empty())
		{
			Refuse({}, "it names nothing to duplicate");
		}
		return Out.Refusals.empty();
	}

	// Where the copy of From goes: where it was asked for, or to the next free name.
	[[nodiscard]] FString FindTarget (
		const FString& From,
		const AssetCommandItem_D& Asked,
		bool bFolder,
		FStringView Alias)
	{
		if (Asked.To.IsEmpty())
		{
			return FindNextName(From, bFolder, Alias);
		}
		return Asked.OnTaken != OnTaken_E::KeepBoth || FindFreeName(Asked.To, bFolder, Alias) == Asked.To
			? Asked.To
			: FindNextName(Asked.To, bFolder, Alias);
	}

	void PlaceFile (const Item_D& Item, const AssetCommandItem_D& Asked)
	{
		const std::optional<PrimaryName_D> name = Item.Record.has_value() ? GetNameOfFile(*Item.Record) : std::nullopt;
		const FStringView alias = name.has_value() ? name->Alias.View() : FStringView();
		const std::optional<FString> to = TakeTarget(FindTarget(Item.Path, Asked, false, alias), false, Item.Path);
		if (!to.has_value()
			|| (name.has_value()
				&& !TakeName(alias, GetAssetStem(GetMountPathLeaf(*to)), *to, [] (SRecordId) { return false; })))
		{
			return;
		}
		Copies.push_back(Copy_D { Item.Path, *to, Item.Record, FindMeta(Item.Path), {}, {}, {} });
	}

	// The files without a record that the asset's importer reads keep their place beside it, as in a move: in another folder
	// the copy gets its own. What has the name there already stays as it is, and FindLeftBehind says whether it will do.
	void AddCompanions ()
	{
		const size_t chosen = Copies.size();
		for (size_t index = 0u; index < chosen; ++index)
		{
			const Copy_D copy = Copies[index];
			if (!copy.Folder.IsEmpty())
			{
				continue;
			}
			ForEachOwnCompanion(copy.From, copy.Record, copy.To, [&] (const FString& Companion, const FString& NewPath)
			{
				const bool bTaken = std::ranges::any_of(
					Copies, [&NewPath] (const Copy_D& Other) { return Other.To.FoldCase() == NewPath.FoldCase(); });
				if (bTaken || FindEntry(NewPath) != nullptr)
				{
					return;
				}
				if (std::optional<FString> to = TakeTarget(NewPath, false, Companion))
				{
					Copies.push_back(Copy_D { Companion, std::move(*to), {}, FindMeta(Companion), {}, {}, {} });
				}
			});
		}
	}

	// ---- Copy together ----


	// What comes along with the copies that go to another folder.
	struct Along_D
	{
		FString Common;                                   // the lowest folder that all of it lies in, the originals too
		FString Destination;                              // what the copies have in the place of that one
		std::vector<std::pair<FString, FString>> Files;   // from and to, without what is there already
	};


	/**
	 * What the copied files name by path, and what that names in turn, is copied with them to the one new folder, with its
	 * places to them kept. What names them goes on naming the originals. What is copied beside itself shares it with its
	 * original, and stays where it was asked for; so do all of them where the copies alone find everything.
	 */
	[[nodiscard]] bool TakeUsedAlong ()
	{
		if (std::ranges::any_of(Roots, [] (const auto& Root) { return !StaysInFolder(Root.first, Root.second); })
			&& !LeavesSomething())
		{
			return Out.Refusals.empty();
		}
		Along_D along;
		FString subject;
		if (FString problem = FindAlong(along, subject); !problem.IsEmpty() || !Out.Refusals.empty())
		{
			if (!problem.IsEmpty())
			{
				Refuse(subject, std::move(problem));
			}
			return false;
		}
		for (auto& [item, asked] : Roots)
		{
			if (!StaysInFolder(item, asked))
			{
				asked.To = JoinChild(
					Rebase(GetMountPathParent(item.Path), along.Common, along.Destination), GetMountPathLeaf(asked.To));
			}
		}
		for (const auto& [from, to] : along.Files)
		{
			AssetCommandItem_D asked;
			asked.To = to;
			Roots.emplace_back(Item_D { from, FindRecord(from), false }, std::move(asked));
		}
		if (const size_t count = along.Files.size(); count != 0u)
		{
			Note(FString::Format(
				"{} more {} copied from '{}' to '{}', '{}' the first", count, count == 1u ? "file is" : "files are",
				unicode::ToDisplayText(along.Common), unicode::ToDisplayText(along.Destination),
				unicode::ToDisplayText(GetMountPathLeaf(along.Files.front().first))));
		}
		return true;
	}

	[[nodiscard]] static bool StaysInFolder (const Item_D& Item, const AssetCommandItem_D& Asked)
	{
		return Asked.To.IsEmpty() || GetMountPathParent(Asked.To) == GetMountPathParent(Item.Path);
	}

	// Whether the roots alone would leave something behind (FindLeftBehind). A folder that cannot be listed is refused.
	[[nodiscard]] bool LeavesSomething ()
	{
		Copied_D copied;
		for (const auto& [item, asked] : Roots)
		{
			if (StaysInFolder(item, asked))
			{
				continue;
			}
			if (!item.bFolder)
			{
				copied.Files.emplace(item.Path, asked.To);
				ForEachOwnCompanion(
					item.Path, item.Record, asked.To, [&] (const FString& Companion, const FString& NewPath)
				{
					if (FindEntry(NewPath) == nullptr)
					{
						copied.Files.emplace(Companion, NewPath);
					}
				});
				continue;
			}
			copied.Folders.emplace(item.Path, asked.To);
			Tree_D tree;
			(void)ListTree(item.Path, tree);
			for (const FString& file : tree.Files)
			{
				copied.Files.emplace(file, Rebase(file, item.Path, asked.To));
			}
		}
		bool bLeaves = false;
		for (const auto& [from, to] : copied.Files)
		{
			ForEachLink(from, [&] (const FString& Other, bool bUser, FStringView, SRecordId, FStringView Wanted)
			{
				bLeaves = bLeaves
					|| (!bUser && FindFile(Other) && !IsServed(FindPlace(from, to, Wanted), Other, Wanted, copied));
			});
		}
		return bLeaves;
	}

	// Why it cannot come along, which is about OutSubject; empty: it can. A folder that cannot be listed is refused.
	[[nodiscard]] FString FindAlong (Along_D& OutAlong, FString& OutSubject)
	{
		static constexpr FStringLiteral kOtherFolder =
			"what it uses by its path can only be copied along to another folder";
		OutSubject = Roots.front().first.Path;
		std::vector<FString> chosen;
		std::vector<FString> waiting;
		for (const auto& [item, asked] : Roots)
		{
			if (StaysInFolder(item, asked))
			{
				continue;
			}
			const FStringView folder = GetMountPathParent(asked.To);
			if (OutAlong.Destination.IsEmpty())
			{
				OutSubject = item.Path;
				OutAlong.Destination = FString(folder);
				OutAlong.Common = FString(GetMountPathParent(item.Path));
			}
			if (folder.IsEmpty() || folder != OutAlong.Destination)
			{
				OutSubject = item.Path;
				return kOtherFolder;
			}
			OutAlong.Common = FString(GetCommonFolder(OutAlong.Common, GetMountPathParent(item.Path)));
			chosen.push_back(item.Path);
			if (!item.bFolder)
			{
				waiting.push_back(item.Path);
				continue;
			}
			Tree_D tree;
			(void)ListTree(item.Path, tree);
			waiting.insert(waiting.end(), tree.Files.begin(), tree.Files.end());
		}
		if (OutAlong.Destination.IsEmpty())
		{
			return kOtherFolder;
		}
		const std::vector<FString> used = FindUsed(std::move(waiting));
		for (const FString& path : used)
		{
			OutAlong.Common = FString(GetCommonFolder(OutAlong.Common, GetMountPathParent(path)));
		}
		if (OutAlong.Common.IsEmpty())
		{
			return "what it uses by its path lies in another mount, and cannot be copied along";
		}
		if (FString problem = FindWhyNotInto(OutAlong.Common, OutAlong.Destination, used, chosen, OldLink, OutSubject);
			!problem.IsEmpty())
		{
			return problem;
		}
		for (const FString& path : used)
		{
			if (FString to = Rebase(path, OutAlong.Common, OutAlong.Destination); !HasSameBytes(to, path))
			{
				OutAlong.Files.emplace_back(path, std::move(to));
			}
		}
		return {};
	}

	// What the files that wait name by path, and what that names in turn, without those files themselves; the first of these
	// links that leads over an old path stays in OldLink.
	[[nodiscard]] std::vector<FString> FindUsed (std::vector<FString> Waiting)
	{
		OldLink.reset();
		std::vector<FString> used;
		std::unordered_set<FString> seen(Waiting.begin(), Waiting.end());
		while (!Waiting.empty())
		{
			const FString path = std::move(Waiting.back());
			Waiting.pop_back();
			ForEachLink(path, [&] (const FString& Other, bool bUser, FStringView, SRecordId, FStringView Wanted)
			{
				if (!bUser && !EqualPortable(Wanted, Other) && !OldLink.has_value()
					&& std::ranges::none_of(Roots, [&] (const auto& Root)
					{
						return Root.first.bFolder && KeepsOldPath(Root.first.Path, Other, Wanted);
					}))
				{
					OldLink = OldLink_D { path, Other, FString(Wanted) };
				}
				if (!bUser && seen.insert(Other).second && FindFile(Other) == Other)
				{
					used.push_back(Other);
					Waiting.push_back(Other);
				}
			});
		}
		std::ranges::sort(used);
		return used;
	}

	// Whether a file is at Place that has the bytes of the one at Original: a copy that looks for it there is served. Files of
	// one size alone are read for that.
	[[nodiscard]] bool HasSameBytes (FStringView Place, FStringView Original) const
	{
		SFileData there;
		SFileData original;
		const std::optional<uint32> row = Context.View->FindFileExact(Place);
		const std::optional<uint32> originalRow = Context.View->FindFileExact(Original);
		if (!row.has_value() || !originalRow.has_value() || !Context.View->GetFile(*row, there)
			|| !Context.View->GetFile(*originalRow, original) || there.Size != original.Size)
		{
			return false;
		}
		const auto read = [this] (const SFileData& File) -> std::optional<hash::SContentHash>
		{
			if (File.ContentHash.IsValid())
			{
				return File.ContentHash;
			}
			const std::optional<std::filesystem::path> file = GetAbsolute(File.MountPath);
			return file.has_value() ? HashFileStable(*file) : std::nullopt;
		};
		const std::optional<hash::SContentHash> hash = read(there);
		return hash.has_value() && hash == read(original);
	}

	void PlaceFolder (const FString& From, const AssetCommandItem_D& Asked)
	{
		if (IsMountPathAtOrBelow(Asked.To.FoldCase(), From.FoldCase(), false) && Asked.To.Len() > From.Len())
		{
			Refuse(From, FString::Format("'{}' cannot go into itself", unicode::ToDisplayText(From)));
			return;
		}
		const std::optional<FString> to = TakeTarget(FindTarget(From, Asked, true, {}), true, From);
		Tree_D tree;
		if (!to.has_value() || !ListTree(From, tree))
		{
			return;
		}
		for (const FString& folder : tree.Folders)
		{
			NewFolders.push_back(Rebase(folder, From, *to));
		}
		std::vector<std::pair<Copy_D, std::optional<PrimaryName_D>>> made;
		for (const FString& file : tree.Files)
		{
			if (IsMetaPath(file))
			{
				if (!FindSource(file).has_value())
				{
					Note(
						FString::Format("'{}' is the meta of no file: it is not copied", unicode::ToDisplayText(file)));
				}
				continue;
			}
			const std::optional<SRecordId> record = FindRecord(file);
			made.emplace_back(
				Copy_D { file, Rebase(file, From, *to), record, FindMeta(file), {}, From, *to },
				record.has_value() ? GetNameOfFile(*record) : std::nullopt);
		}
		// The names that stay are given first: a primary asset gets one that none of them has.
		for (const auto& [copy, name] : made)
		{
			(void)(name.has_value() || (Claim(copy.To, copy.From) && CheckLength(copy.To, false, copy.From)));
		}
		for (auto& [copy, name] : made)
		{
			if (name.has_value())
			{
				// The original keeps the name, so the copy gets the next free one.
				copy.To = FindNextName(copy.To, false, name->Alias);
				const FString now(GetAssetStem(GetMountPathLeaf(copy.To)));
				if (!TakeName(name->Alias, now, copy.To, [] (SRecordId) { return false; }) || !Claim(copy.To, copy.From)
					|| !CheckLength(copy.To, false, copy.From))
				{
					continue;
				}
				PlanChoice_D& choice = Out.Choices.emplace_back();
				choice.Subject = name->Name;
				choice.Proposed = now;
			}
			Copies.push_back(std::move(copy));
		}
	}

	// Path, or a name after it that is free: "Rifle_1", and after that "Rifle_2".
	[[nodiscard]] FString FindNextName (FStringView Path, bool bFolder, FStringView Alias)
	{
		const FStringView folder = GetMountPathParent(Path);
		const FStringView leaf = GetMountPathLeaf(Path);
		const FStringView stem = bFolder ? leaf : GetAssetStem(leaf);
		const FStringView extension = leaf.RightChop(stem.Len());
		const FStringView copied = GetCopyStem(stem, [&] (FStringView Name)
		{
			return FindEntry(JoinChild(folder, FString(Name) + extension)) != nullptr
				|| (!Alias.IsEmpty() && FindNames(Alias, Name).bLive);
		});
		return FindFreeName(JoinChild(folder, FString(copied) + extension), bFolder, Alias);
	}

	// ---- Identities ----

	void CheckNewPlaces ()
	{
		for (const Copy_D& copy : Copies)
		{
			if (const std::optional<std::filesystem::path> file = GetAbsolute(copy.From))
			{
				AddNewFile(*file, copy.To);
			}
		}
		for (Copy_D& copy : Copies)
		{
			copy.bAsset = CheckNewPlace(copy.From, copy.To, copy.Folder.IsEmpty());
		}
	}

	void ReadMetas ()
	{
		for (Copy_D& copy : Copies)
		{
			if (!copy.bAsset)
			{
				continue;   // nothing gets a meta that is no asset
			}
			SAssetMeta meta;
			if (copy.Meta.has_value())
			{
				std::optional<SAssetMeta> read = ReadMeta(*copy.Meta);
				if (!read.has_value())
				{
					continue;
				}
				meta = std::move(*read);
			}
			else if (!copy.Record.has_value() || !GetsMeta(GetClass(copy.From)))
			{
				continue;
			}
			const SGuid guid = SGuid::NewRandom();
			for (const SGuid& alias : meta.Aliases)
			{
				Changes.push_back(ReferenceChange_D::OfAsset(alias, guid, copy.To));
			}
			const SGuid old = copy.Record.has_value() ? GetGuid(*copy.Record) : meta.Guid;
			Changes.push_back(ReferenceChange_D::OfAsset(old, guid, copy.To));
			meta.Guid = guid;
			meta.Aliases.clear();
			meta.FormerNames.clear();
			meta.RebuildNonce.reset();
			KeepFormerPaths(copy, meta);
			copy.NewMeta = std::move(meta);
		}
	}

	/**
	 * What lay in the copied folder under another name is in the copy by that name too: a glTF in it may still say so. No
	 * other place had the copy before.
	 */
	static void KeepFormerPaths (const Copy_D& Copy, SAssetMeta& Meta)
	{
		std::vector<FString> kept;
		for (const FString& former : Meta.FormerPaths)
		{
			if (!Copy.Folder.IsEmpty() && IsMountPathAtOrBelow(former, Copy.Folder, false))
			{
				kept.push_back(Rebase(former, Copy.Folder, Copy.NewFolder));
			}
		}
		Meta.FormerPaths = std::move(kept);
	}

	// ---- The steps ----

	void AddSteps ()
	{
		for (const FString& folder : NewFolders)
		{
			MakeFolders(folder);
		}
		for (const Copy_D& copy : Copies)
		{
			MakeFolders(GetMountPathParent(copy.To));
			if (copy.Record.has_value())
			{
				CopyOf.emplace(GetGuid(*copy.Record), &copy);
			}
		}
		for (Copy_D& copy : Copies)
		{
			if (!copy.NewMeta.has_value())
			{
				continue;
			}
			RewriteMeta(*copy.NewMeta, Changes);
			if (std::optional<SAssetOpStep> step = MakeMetaStep(*this, copy.To, *copy.NewMeta))
			{
				Out.Op.Steps.push_back(std::move(*step));
				Out.Op.PlannedGuids.push_back(copy.NewMeta->Guid);
			}
		}
		for (const Copy_D& copy : Copies)
		{
			if (std::optional<FString> text = RewriteCopy(copy))
			{
				Out.Op.Steps.push_back(MakeTextStep(copy.To, *text));
			}
			else
			{
				Out.Op.Steps.push_back(MakeStep(EAssetOpStep::CopyFile, copy.From, copy.To));
			}
		}
	}

	// The text of a copied document that names other copies; nullopt: every byte is the original's.
	[[nodiscard]] std::optional<FString> RewriteCopy (const Copy_D& Copy)
	{
		if (!Copy.Record.has_value())
		{
			return std::nullopt;
		}
		std::vector<ReferenceChange_D> changes = Changes;
		bool bNamesCopies = false;
		std::set<const Copy_D*> inWords;
		Context.View->ForEachDependency(*Copy.Record, EDepFlags {}, EDepFlags {}, [&] (const SDependencyView& Edge)
		{
			if (!Context.View->IsValid(Edge.To))
			{
				return;
			}
			const Copy_D* const target = FindCopy(Context.View->GetOwner(Edge.To));
			if (target == nullptr || !target->NewMeta.has_value()
				|| (target == &Copy && !IsDocumentPath(Copy.From)))   // what a file says of its own parts
			{
				return;
			}
			if (Edge.bGuidTarget)
			{
				// By a former GUID too, which the original's alias or the ledger leads from.
				changes.push_back(ReferenceChange_D::OfAsset(Edge.TargetId.Guid, target->NewMeta->Guid, target->To));
				bNamesCopies = true;
			}
			else if (!HasAnyFlags(Edge.Flags, EDepFlags::Build))
			{
				inWords.insert(target);
			}
		});
		if (!bNamesCopies && inWords.empty())
		{
			return std::nullopt;
		}
		static constexpr FStringLiteral kWordsStay = "names them in words that no command changes";
		FString problem;
		if (IsDocumentPath(Copy.From))
		{
			SDocumentRead document;
			SDiagnostic error;
			if (ReadDocumentForWrite(*Context.Mounts, Copy.From, document, &error))
			{
				const std::vector<std::pair<FString, FString>> texts = RewriteWords(Copy, document, inWords);
				std::optional<FString> text = RewriteDocument(document.Tree, document.Route, changes, texts, problem);
				if (problem.IsEmpty() && !inWords.empty())
				{
					problem = kWordsStay;
				}
				if (text.has_value() || problem.IsEmpty())
				{
					NoteOriginals(Copy, problem);
					return text;
				}
			}
			else
			{
				problem = "cannot be read";
			}
		}
		else if (!inWords.empty())
		{
			problem = kWordsStay;
		}
		NoteOriginals(Copy, problem);
		return std::nullopt;
	}

	void NoteOriginals (const Copy_D& Copy, const FString& Problem)
	{
		if (!Problem.IsEmpty())
		{
			Note(FString::Format(
				"'{}' {}: its copy still refers to the originals", unicode::ToDisplayText(Copy.From), Problem));
		}
	}

	/**
	 * The fields of a copied document that name other copies in words, by a path or by a primary name, and what they say
	 * from now on. The fields come from the document: the registry keeps one of all that name the same asset. Named: whom
	 * the registry knows to be named so; what is found here leaves it.
	 */
	[[nodiscard]] std::vector<std::pair<FString, FString>> RewriteWords (
		const Copy_D& Copy,
		const SDocumentRead& Document,
		std::set<const Copy_D*>& Named) const
	{
		std::vector<std::pair<FString, FString>> texts;
		if (Named.empty() || !Document.Route.IsRouted())
		{
			return texts;
		}
		SAnalyzeInput input;
		input.FileMountPath = Copy.From;
		SAnalyzeResult found;
		GatherFromTree(Document.Route.Type, Document.Route.RowType, Document.Tree, input, found);
		for (SEdgeDecl& edge : found.Edges)
		{
			if (edge.Target.IsValid())
			{
				continue;
			}
			const Copy_D* target = nullptr;
			std::optional<FString> text =
				edge.TargetName.IsEmpty() ? RewritePath(edge.TargetPath, target) : RewriteName(edge.TargetName, target);
			if (text.has_value())
			{
				Named.erase(target);
				texts.emplace_back(std::move(edge.FieldPath), std::move(*text));
			}
		}
		return texts;
	}

	// "Weapon:Rifle#Row" with the name of the copy; nullopt: nothing that is copied has this name.
	[[nodiscard]] std::optional<FString> RewriteName (FStringView Text, const Copy_D*& OutTarget) const
	{
		FStringView alias;
		FStringView name;
		FStringView row;
		const std::optional<SRecordId> record =
			SplitPrimaryText(Text, alias, name, row) ? Context.View->FindPrimary(alias, name) : std::nullopt;
		OutTarget = record.has_value() ? FindCopy(*record) : nullptr;
		if (OutTarget == nullptr)
		{
			return std::nullopt;
		}
		const FStringView now = GetAssetStem(GetMountPathLeaf(OutTarget->To));
		return row.IsEmpty() ? FString::Format("{}:{}", alias, now) : FString::Format("{}:{}#{}", alias, now, row);
	}

	// "/Project/Rifle.gltf#label" with the path of the copy; nullopt: nothing that is copied is or was there.
	[[nodiscard]] std::optional<FString> RewritePath (FStringView Text, const Copy_D*& OutTarget) const
	{
		for (uint32 end = Text.Len(); end != 0u; --end)
		{
			// A '#' may be of the file's name or stand before a label: the longest part that names the file is its path.
			if (end != Text.Len() && Text[end] != '#')
			{
				continue;
			}
			const std::optional<SRecordId> record = Context.View->FindByPath(Text.Left(end));
			if (record.has_value() && Context.View->GetOwner(*record) == *record)
			{
				OutTarget = FindCopy(*record);
				return OutTarget != nullptr
					? std::optional<FString>(OutTarget->To + Text.RightChop(end))
					: std::nullopt;
			}
		}
		return std::nullopt;
	}

	[[nodiscard]] const Copy_D* FindCopy (SRecordId Original) const
	{
		const auto found = CopyOf.find(GetGuid(Original));
		return found != CopyOf.end() ? found->second : nullptr;
	}

	// Whether the copy of Original that a copy of Folder holds is found by the old path Wanted too (KeepFormerPaths).
	[[nodiscard]] static bool KeepsOldPath (const FString& Folder, FStringView Original, FStringView Wanted)
	{
		return IsMountPathAtOrBelow(Original, Folder) && IsMountPathAtOrBelow(Wanted, Folder);
	}

	// Whether a copy that looks at Place finds what its original finds at Wanted: Original itself, a copy of it, or its bytes.
	[[nodiscard]] bool IsServed (
		const std::optional<FString>& Place,
		const FString& Original,
		FStringView Wanted,
		const Copied_D& Copied) const
	{
		if (!Place.has_value())
		{
			return false;
		}
		const auto isKept = [&] (const auto& Folder)
		{
			return KeepsOldPath(Folder.first, Original, Wanted)
				&& EqualPortable(*Place, Rebase(Wanted, Folder.first, Folder.second));
		};
		// The place of a copy that is not there yet is in the letters of the link.
		for (auto copy = Copied.Files.lower_bound({ Original, FString() });
			copy != Copied.Files.end() && copy->first == Original; ++copy)
		{
			if (EqualPortable(copy->second, *Place))
			{
				return true;
			}
		}
		return *Place == Original || EqualPortable(*Place, Wanted) || std::ranges::any_of(Copied.Folders, isKept)
			|| HasSameBytes(*Place, Original);
	}

	// What an original finds by a path from its own folder, and its copy does not.
	void FindLeftBehind ()
	{
		Copied_D copied;
		std::unordered_map<FString, FString> coming;   // by the folded path
		for (const Copy_D& copy : Copies)
		{
			copied.Files.emplace(copy.From, copy.To);
			coming.emplace(copy.To.FoldCase(), copy.To);
			if (!copy.Folder.IsEmpty())
			{
				copied.Folders.emplace(copy.Folder, copy.NewFolder);
			}
		}
		for (const Copy_D& copy : Copies)
		{
			ForEachLink(copy.From, [&] (const FString& Other, bool bUser, FStringView, SRecordId, FStringView Wanted)
			{
				const std::optional<FString> place = FindPlace(copy.From, copy.To, Wanted);
				if (!bUser && FindFile(Other) && !IsServed(place, Other, Wanted, copied))
				{
					LeaveBehind(Other, place, coming, {});
				}
			});
		}
		SortUses();
		if (!Command.Options.bMoveTogether && !Out.LeftBehind.empty())
		{
			// What TakeUsedAlong would take, so that the question and the outcome say the same number.
			Along_D along;
			FString subject;
			Out.WhyNotTogether = FindAlong(along, subject);
			for (auto& [from, to] : along.Files)
			{
				Out.GoAlong.push_back(std::move(from));
			}
		}
	}

	std::vector<std::pair<Item_D, AssetCommandItem_D>> Roots;
	std::vector<Copy_D> Copies;
	std::vector<FString> NewFolders;
	std::optional<OldLink_D> OldLink;
	std::vector<ReferenceChange_D> Changes;   // from each original to its copy
	std::map<SGuid, const Copy_D*> CopyOf;    // by the original's GUID
};


/**
 * An import: files from outside every mount, whole folders and what a glTF names beside it included. The plan has a line for
 * each item; one that cannot be imported, or that nobody has decided about, keeps no other from it.
 */
class ImportPlanner_T final : public FilePlanner_T
{
public:
	using FilePlanner_T::FilePlanner_T;

	[[nodiscard]] bool Plan ()
	{
		Out.Op = MakeOp("import");
		if (!IsReady())
		{
			return false;
		}
		bool bUndecided = false;
		std::vector<SDiagnostic> refused;
		for (const AssetCommandItem_D& item : Command.Items)
		{
			Line_D line;
			line.Subject = NormalizeOutside(item.From);
			if (IsMetaOfItem(line.Subject))
			{
				continue;   // it comes with its file
			}
			PlanChoice_D& choice = Out.Choices.emplace_back();
			choice.Subject = item.From;
			choice.Proposed = item.To;
			const size_t claims = CountClaims();
			PlanLine(item, line, choice);
			if (!Out.Refusals.empty())
			{
				// A file that this line and another one name is that one's to bring.
				ForgetClaims(claims);
				std::ranges::for_each(line.Places, [this] (const FString& Place) { Sources.erase(Place); });
				choice.Refusal = Out.Refusals.front().Message;
				choice.bSelected = false;
				std::ranges::move(Out.Refusals, std::back_inserter(refused));
				Out.Refusals.clear();
			}
			else if (!line.bDecided)
			{
				bUndecided = true;
			}
			else
			{
				std::ranges::move(line.Files, std::back_inserter(Files));
				std::ranges::move(line.Folders, std::back_inserter(NewFolders));
			}
		}
		if (Out.Choices.empty())
		{
			Refuse({}, "it names nothing to import");
			return false;
		}
		if (refused.size() != 0u && Files.empty() && !bUndecided)
		{
			Out.Refusals = std::move(refused);
			return false;
		}
		if (bUndecided)
		{
			return false;
		}
		GiveIdentities();
		AddSteps();
		return End();
	}

private:
	struct File_D
	{
		std::filesystem::path From;
		FString To;
		bool bReplaces = false;           // the file that is there gets the bytes, and keeps its meta
		std::optional<SAssetMeta> Meta;   // the one it brings, or a new one; none: it needs none, or there is one
		bool bNewIdentity = false;        // of a meta that it brings: its GUID is somebody else's here
	};


	struct Line_D
	{
		std::filesystem::path Subject;
		std::vector<File_D> Files;
		std::vector<FString> Folders;
		std::vector<FString> Places;   // its keys in Sources
		bool bDecided = true;
	};


	// A file on disk with its place beside the one that the item names, or in the folder.
	struct Outside_D
	{
		std::filesystem::path Path;
		FString Relative;
	};


	[[nodiscard]] static std::filesystem::path NormalizeOutside (const FString& From)
	{
		const std::filesystem::path path = From.ToPath();
		return path.is_absolute() ? platform::NormalizePath(path) : std::filesystem::path();
	}

	// A name for messages, and for telling two of them apart.
	[[nodiscard]] static FString GetKey (const std::filesystem::path& Path)
	{
		return FString::FromPath(Path, EPathStyle::Generic).FoldCase();
	}

	[[nodiscard]] static FString Show (const std::filesystem::path& Path)
	{
		return unicode::ToDisplayText(FString::FromPath(Path));
	}

	// Whether Path is the meta of another file that is imported.
	[[nodiscard]] bool IsMetaOfItem (const std::filesystem::path& Path) const
	{
		const FString key = GetKey(Path);
		return IsMetaPath(key) && std::ranges::any_of(Command.Items, [&] (const AssetCommandItem_D& Item)
		{
			return GetMetaPath(GetKey(NormalizeOutside(Item.From))) == key;
		});
	}

	// ---- What a line is about ----

	void PlanLine (const AssetCommandItem_D& Item, Line_D& Line, PlanChoice_D& OutChoice)
	{
		const std::optional<platform::SFileStat> stat =
			!Line.Subject.empty() ? platform::Stat(Line.Subject) : std::nullopt;
		if (!stat.has_value())
		{
			Refuse(Item.To, FString::Format("'{}' is not there", unicode::ToDisplayText(Item.From)));
			return;
		}
		if (Context.Mounts->ToMountPath(Line.Subject).has_value())
		{
			Refuse(
				Item.To,
				FString::Format(
					"'{}' is among the assets already: move or duplicate it", unicode::ToDisplayText(Item.From)));
			return;
		}
		if (!stat->bDirectory && IsMetaPath(FString::FromPath(Line.Subject.filename())))
		{
			Refuse(
				Item.To,
				FString::Format(
					"'{}' is a meta: import the file that it belongs to", unicode::ToDisplayText(Item.From)));
			return;
		}
		if (!IsWellFormedMountPath(Item.To) || IsMountRoot(Item.To) || (!stat->bDirectory && IsMetaPath(Item.To)))
		{
			Refuse(Item.To, FString::Format("'{}' is no place for a file", unicode::ToDisplayText(Item.To)));
			return;
		}
		std::vector<Outside_D> files;   // the item's own first
		std::vector<FString> folders;   // relative, each before those in it
		if (stat->bDirectory)
		{
			ListOutside(Line.Subject, {}, files, folders);
		}
		else
		{
			files.push_back(Outside_D { Line.Subject, FString::FromPath(Line.Subject.filename()) });
		}
		for (size_t index = 0u; index < files.size() && (stat->bDirectory || index == 0u); ++index)
		{
			AddNamedFiles(Line.Subject, stat->bDirectory, FString(files[index].Relative), files);
		}
		if (!Out.Refusals.empty())
		{
			return;
		}
		OutChoice.Uses = static_cast<uint32>(files.size()) - (stat->bDirectory ? 0u : 1u);
		PlaceLine(Item, stat->bDirectory, files, folders, Line, OutChoice);
	}

	void ListOutside (
		const std::filesystem::path& Folder,
		FStringView Relative,
		std::vector<Outside_D>& OutFiles,
		std::vector<FString>& OutFolders)
	{
		const CFolderListings::Folder_D& listed = Listings.GetFolder(Folder);
		if (!listed.Error.IsEmpty())
		{
			Refuse(
				{}, FString::Format("'{}' cannot be listed: {}", Show(Folder), unicode::ToDisplayText(listed.Error)));
			return;
		}
		std::vector<const CFolderListings::SEntry*> entries;
		for (const auto& [folded, entry] : listed.Entries)
		{
			entries.push_back(&entry);
		}
		std::ranges::sort(entries, {}, [] (const CFolderListings::SEntry* Entry) { return Entry->Name.View(); });
		for (const CFolderListings::SEntry* const entry : entries)
		{
			const std::filesystem::path path = Folder / entry->Name.ToPath();
			FString relative = Relative.IsEmpty() ? entry->Name : JoinChild(Relative, entry->Name);
			if (entry->bLink)
			{
				Refuse({}, FString::Format("'{}' is a link to another place: no command goes through one", Show(path)));
			}
			else if (IsMetaPath(entry->Name))
			{
				if (Listings.Find(Folder, *GetMetaSource(entry->Name), true) == nullptr)
				{
					Note(FString::Format("'{}' is the meta of no file: it stays there", Show(path)));
				}
			}
			else if (IsBuiltinExcludedName(entry->Name, entry->bDirectory) && !IsRuleFileName(entry->Name))
			{
				Note(FString::Format("'{}' stays there: no scan of the assets lists such a name", Show(path)));
			}
			else if (entry->bDirectory)
			{
				OutFolders.push_back(relative);
				ListOutside(path, relative, OutFiles, OutFolders);
			}
			else
			{
				OutFiles.push_back(Outside_D { path, std::move(relative) });
			}
		}
	}

	/**
	 * The files that the glTF at Relative names join OutFiles, at the places where it looks for them. Root is what the item
	 * names: a glTF alone brings what lies at or below its folder, and one of a folder finds everything in there.
	 */
	void AddNamedFiles (
		const std::filesystem::path& Root,
		bool bInFolder,
		const FString& Relative,
		std::vector<Outside_D>& OutFiles)
	{
		const std::filesystem::path base = bInFolder ? Root : Root.parent_path();
		const std::filesystem::path file = base / Relative.ToPath();
		const FString extension = FString::FromPath(file.extension()).FoldCase();
		if (extension != ".gltf" && extension != ".glb")
		{
			return;
		}
		FString error;
		const std::optional<std::vector<uint8>> json =
			extension == ".glb" ? ReadGlbJsonChunk(file, &error) : platform::ReadFileBytes(file, &error);
		const TGltfDataPtr model = json.has_value() ? ParseGltfJson(*json, &error) : nullptr;
		if (model == nullptr)
		{
			Refuse({}, FString::Format("'{}' cannot be read: {}", Show(file), unicode::ToDisplayText(error)));
			return;
		}
		std::vector<FString> uris;
		const auto add = [&uris] (const char* Uri)
		{
			bool bReplaced = false;
			FString uri = Uri != nullptr ? DecodeGltfJsonString(Uri, bReplaced) : FString();
			const bool bInside = uri.IsEmpty() || uri.StartsWith<ESearchCase::IgnoreCaseAscii>("data:");
			if (!bInside && std::ranges::find(uris, uri) == uris.end())
			{
				uris.push_back(std::move(uri));
			}
		};
		for (cgltf_size index = 0u; index < model->buffers_count; ++index)
		{
			add(model->buffers[index].uri);
		}
		for (cgltf_size index = 0u; index < model->images_count; ++index)
		{
			add(model->images[index].uri);
		}
		for (const FString& uri : uris)
		{
			AddNamedFile(base, file, uri, bInFolder, OutFiles);
		}
	}

	void AddNamedFile (
		const std::filesystem::path& Base,
		const std::filesystem::path& Model,
		const FString& Uri,
		bool bInFolder,
		std::vector<Outside_D>& OutFiles)
	{
		// As it is written if there is such a file, else with its escapes decoded: how the importer looks for it.
		std::filesystem::path named = (Model.parent_path() / Uri.ToPath()).lexically_normal();
		const std::optional<FString> decoded = text::DecodeUriEscapes(Uri);
		if (decoded.has_value() && !IsFile(named))
		{
			named = (Model.parent_path() / decoded->ToPath()).lexically_normal();
		}
		const std::optional<FString> relative = platform::GetRelativePath(named, Base);
		if (!relative.has_value() || relative->IsEmpty() || Uri.Contains("://"))
		{
			Refuse(
				{},
				FString::Format(
					"'{}' names '{}', which does not lie in or below {}: put it there first", Show(Model),
					unicode::ToDisplayText(Uri), bInFolder ? "the folder that is imported" : "its folder"));
			return;
		}
		if (!IsFile(named))
		{
			Note(FString::Format("'{}' names '{}', which is not there", Show(Model), unicode::ToDisplayText(Uri)));
			return;
		}
		const FString key = GetKey(named);
		NamedByModels.insert(key);
		if (std::ranges::none_of(OutFiles, [&key] (const Outside_D& File) { return GetKey(File.Path) == key; }))
		{
			OutFiles.push_back(Outside_D { named, *relative });
		}
	}

	[[nodiscard]] static bool IsFile (const std::filesystem::path& Path)
	{
		const std::optional<platform::SFileStat> stat = platform::Stat(Path);
		return stat.has_value() && !stat->bDirectory;
	}

	// ---- Where a line goes ----

	// The files go to the places that they have beside To, or in it.
	[[nodiscard]] static FString GetPlace (
		const FString& To,
		bool bFolder,
		const std::vector<Outside_D>& All,
		size_t Index)
	{
		return bFolder ? JoinChild(To, All[Index].Relative)
			: Index == 0u ? To
			: JoinChild(GetMountPathParent(To), All[Index].Relative);
	}

	// What is in the way of a line that nobody has decided about, beside a file at its own place, To: that place alone says
	// nothing of the files that come with it.
	void NoteTaken (const FString& To, bool bFolder, std::span<const FString> Taken)
	{
		uint32 inside = 0u;
		for (const FString& path : Taken)
		{
			if (path.FoldCase() == To.FoldCase())
			{
				continue;
			}
			const std::optional<FStringView> source = GetMetaSource(path);
			if (bFolder)
			{
				++inside;
			}
			else if (source.has_value() && FString(*source).FoldCase() == To.FoldCase())
			{
				Note(FString::Format(
					"'{}' is there without its file: a file that takes its place becomes that asset",
					unicode::ToDisplayText(path)));
			}
			else
			{
				Note(FString::Format(
					"'{}' is there already, and '{}' brings a file of that name", unicode::ToDisplayText(path),
					unicode::ToDisplayText(GetMountPathLeaf(To))));
			}
		}
		if (inside != 0u)
		{
			Note(FString::Format(
				"{} of the files in '{}' are there already, '{}' the first", inside, unicode::ToDisplayText(To),
				unicode::ToDisplayText(*std::ranges::find_if(
					Taken, [&To] (const FString& Path) { return Path.FoldCase() != To.FoldCase(); }))));
		}
	}

	// What has the name of one of the files already when they go to To: a file, a meta without one, a file of another line.
	[[nodiscard]] std::vector<FString> FindTaken (const FString& To, bool bFolder, const std::vector<Outside_D>& All)
	{
		std::vector<FString> taken;
		if (bFolder && FindEntry(To) != nullptr)
		{
			taken.push_back(JoinChild(GetMountPathParent(To), FindEntry(To)->Name));
		}
		for (size_t index = 0u; index < All.size(); ++index)
		{
			const FString place = GetPlace(To, bFolder, All, index);
			const auto claimed = Sources.find(place.FoldCase());
			if (claimed != Sources.end() && claimed->second != GetKey(All[index].Path))
			{
				taken.push_back(place);
				continue;
			}
			const CFolderListings::SEntry* const entry = FindEntry(place);
			const std::optional<FString> meta = entry == nullptr ? FindMeta(place) : std::nullopt;
			if (entry != nullptr)
			{
				taken.push_back(JoinChild(GetMountPathParent(place), entry->Name));
			}
			else if (meta.has_value())
			{
				taken.push_back(*meta);
			}
		}
		return taken;
	}

	// A place like To where nothing is in the way. Files that a glTF names keep their names, so it takes them to a folder of
	// its own when one of those is taken.
	[[nodiscard]] FString FindFreePlace (const FString& To, bool bFolder, const std::vector<Outside_D>& All)
	{
		const FString leaf(GetMountPathLeaf(To));
		const FString folder(GetMountPathParent(To));
		std::vector<Outside_D> beside(All.begin() + (bFolder ? 0 : 1), All.end());
		const bool bBesideFree = bFolder || std::ranges::all_of(beside, [&] (const Outside_D& File)
		{
			const FString place = JoinChild(folder, File.Relative);
			const auto claimed = Sources.find(place.FoldCase());
			return FindEntry(place) == nullptr && !FindMeta(place).has_value()
				&& (claimed == Sources.end() || claimed->second == GetKey(File.Path));
		});
		if (bBesideFree)
		{
			return FindFreeName(To, bFolder, GetAliasOf(All.front().Path));
		}
		return JoinChild(FindFreeName(JoinChild(folder, GetAssetStem(leaf)), true, {}), leaf);
	}

	void PlaceLine (
		const AssetCommandItem_D& Item,
		bool bFolder,
		const std::vector<Outside_D>& All,
		const std::vector<FString>& Folders,
		Line_D& Line,
		PlanChoice_D& OutChoice)
	{
		if (All.empty() && !bFolder)
		{
			return;
		}
		FString to = Item.To;
		const std::vector<FString> taken = FindTaken(to, bFolder, All);
		const bool bTaken = !taken.empty();
		if (bTaken)
		{
			// Whoever answers "Replace its contents" sends this back as the place of the item's own file.
			const FString own = SpellFolders(to);
			const CFolderListings::SEntry* const there = FindEntry(own);
			OutChoice.Candidates = { there != nullptr ? JoinChild(GetMountPathParent(own), there->Name) : own };
		}
		const bool bReplaces = bTaken && Item.OnTaken == OnTaken_E::ReplaceContents;
		if (bTaken && !bReplaces)
		{
			to = All.empty() ? FindFreeName(to, bFolder, {}) : FindFreePlace(to, bFolder, All);
			OutChoice.Proposed = to;
			if (Item.OnTaken == OnTaken_E::Skip)
			{
				OutChoice.bSelected = false;
				return;
			}
			if (Item.OnTaken == OnTaken_E::Ask)
			{
				NoteTaken(Item.To, bFolder, taken);
				Line.bDecided = false;
				return;
			}
		}
		if (bFolder && !PlaceFolder(to, Folders, bReplaces, Line))
		{
			return;
		}
		for (size_t index = 0u; index < All.size(); ++index)
		{
			const FString place = SpellFolders(GetPlace(to, bFolder, All, index));
			const FString key = GetKey(All[index].Path);
			if (const auto claimed = Sources.find(place.FoldCase()); claimed != Sources.end() && claimed->second == key)
			{
				continue;   // two lines bring the same file
			}
			const CFolderListings::SEntry* const entry = bReplaces ? FindEntry(place) : nullptr;
			const std::optional<FString> meta = bReplaces ? FindMeta(place) : std::nullopt;
			if (bReplaces && !CheckFolders(place, Item.To))
			{
				return;   // what lies behind a link is not the project's to replace
			}
			std::optional<FString> target;
			if (entry != nullptr && !entry->bDirectory && !entry->bLink)
			{
				target = JoinChild(GetMountPathParent(place), entry->Name);
				if (!Claim(*target, Item.To))
				{
					return;
				}
			}
			else if (entry == nullptr && meta.has_value())
			{
				target = FString(*GetMetaSource(*meta));   // the file of an identity that lost it
				if (!Claim(*target, Item.To))
				{
					return;
				}
			}
			else
			{
				target = IsRuleFileName(GetMountPathLeaf(place))
					? TakeRuleFile(place, Item.To)
					: TakeTarget(place, false, Item.To);
			}
			if (!target.has_value())
			{
				return;
			}
			File_D file { All[index].Path, *target, entry != nullptr, {}, false };
			const size_t refusals = Out.Refusals.size();
			if (!ReadOwnMeta(file))
			{
				if (!meta.has_value())
				{
					return;
				}
				Out.Refusals.resize(refusals);   // the asset that is there needs nothing of it
			}
			NoteDuplicateName(file);
			Sources.emplace(place.FoldCase(), key);
			Line.Places.push_back(place.FoldCase());
			Line.Files.push_back(std::move(file));
		}
	}

	[[nodiscard]] bool PlaceFolder (const FString& To, const std::vector<FString>& Folders, bool bMerges, Line_D& Line)
	{
		const CFolderListings::SEntry* const entry = FindEntry(To);
		if (!bMerges || entry == nullptr)
		{
			const std::optional<FString> target = TakeTarget(To, true, To);
			if (!target.has_value())
			{
				return false;
			}
		}
		else if (!entry->bDirectory || entry->bLink)
		{
			Refuse(To, FString::Format("'{}' is no folder: give the new one another name", unicode::ToDisplayText(To)));
			return false;
		}
		// A folder that is there keeps the name that the disk has for it, and is one of the project's own.
		const auto add = [&] (const FString& Folder)
		{
			const FString inside = SpellFolders(JoinChild(Folder, "x"));
			Line.Folders.emplace_back(GetMountPathParent(inside));
			return CheckFolders(inside, To);
		};
		return add(To)
			&& std::ranges::all_of(Folders, [&] (const FString& Folder) { return add(JoinChild(To, Folder)); });
	}

	// ---- Identities ----

	// The meta beside the file outside, which comes along. False, refused: nobody can say whose file it is.
	[[nodiscard]] bool ReadOwnMeta (File_D& File)
	{
		const std::filesystem::path folder = File.From.parent_path();
		const CFolderListings::SEntry* const entry =
			Listings.Find(folder, GetMetaPath(FString::FromPath(File.From.filename())), true);
		if (entry == nullptr)
		{
			return true;
		}
		const std::filesystem::path path = folder / entry->Name.ToPath();
		std::optional<SAssetMeta> meta = ReadMetaAt(path, Show(path), File.To);
		if (!meta.has_value())
		{
			return false;
		}
		File.Meta = std::move(meta);
		return true;
	}

	void GiveIdentities ()
	{
		std::unordered_set<FString> known;   // each GUID that finds an asset here, or did
		Context.View->ForEachRetiredId([&known] (const SAssetId& Id) { known.insert(Id.Guid.ToString()); });
		AddLedgers(known);
		const auto isKnown = [&] (const SGuid& Guid)
		{
			return known.contains(Guid.ToString()) || Context.View->Find(SAssetId { Guid, 0u }).has_value();
		};
		// What comes with File calls it by the identity that it had outside: here it is Own.
		const auto lead = [&] (const File_D& File, const SGuid& Own)
		{
			std::vector<SGuid> brought = File.Meta->Aliases;
			brought.insert(brought.begin(), File.Meta->Guid);
			for (const SGuid& guid : brought)
			{
				if (guid != Own && Kept.insert(guid).second)
				{
					Changes.push_back(ReferenceChange_D::OfAsset(guid, Own, File.To));
				}
			}
		};
		for (const File_D& file : Files)
		{
			AddNewFile(file.From, file.To);
		}
		std::map<FString, std::vector<FStringView>> unclaimed;   // the names of those that nothing imports, by extension
		for (File_D& file : Files)
		{
			const std::optional<EFileClass> made = ClassifyNew(file.To);
			// What a model of this import or of the project reads has its use.
			if (made == EFileClass::Unclaimed && !NamedByModels.contains(GetKey(file.From))
				&& FindCompanionUsers(file.To).empty())
			{
				unclaimed[FString::FromPath(file.From.extension()).FoldCase()].push_back(GetMountPathLeaf(file.To));
			}
			if (!made.has_value() || !GetsMeta(*made))
			{
				if (!made.has_value() && !IsRuleFileName(GetMountPathLeaf(file.To)))
				{
					Note(FString::Format(
						"the rules of its folder leave '{}' out: it will be no asset",
						unicode::ToDisplayText(file.To)));
				}
				file.Meta.reset();
				continue;
			}
			if (const std::optional<FString> there = FindMeta(file.To); file.bReplaces || there.has_value())
			{
				// The asset that is there stays who it is.
				const std::optional<SAssetMeta> own =
					there.has_value() && file.Meta.has_value() ? ReadMeta(*there) : std::nullopt;
				if (own.has_value())
				{
					lead(file, own->Guid);
				}
				file.Meta.reset();
				continue;
			}
			if (!file.Meta.has_value())
			{
				file.Meta.emplace();
				file.Meta->Guid = SGuid::NewRandom();
				continue;
			}
			std::erase_if(file.Meta->Aliases, isKnown);
			const SGuid brought = file.Meta->Guid;
			if (!isKnown(brought) && Kept.insert(brought).second)
			{
				continue;
			}
			// Two files that bring one GUID: the references are to the first.
			file.Meta->Guid = SGuid::NewRandom();
			file.Meta->Aliases.clear();
			file.Meta->FormerNames.clear();
			file.Meta->FormerPaths.clear();
			file.Meta->RebuildNonce.reset();
			if (isKnown(brought) && Kept.insert(brought).second)
			{
				Changes.push_back(ReferenceChange_D::OfAsset(brought, file.Meta->Guid, file.To));
				Note(FString::Format(
					"'{}' is another asset here than the one whose GUID it brings: it gets a new one",
					unicode::ToDisplayText(file.To)));
			}
		}
		for (const auto& [extension, names] : unclaimed)
		{
			NoteUnclaimed(extension, names);
		}
	}

	// Files that are copied like the others, and that no list of the assets has afterwards. What a model names is there for the
	// model, and nobody looks for it.
	void NoteUnclaimed (const FString& Extension, const std::vector<FStringView>& FileNames)
	{
		const FString first = unicode::ToDisplayText(FileNames.front());
		FString note = FileNames.size() == 1u
			? FString::Format("nothing imports '{}', so it is no asset", first)
			: FString::Format("nothing imports '{}' and {} more, so they are no assets", first, FileNames.size() - 1u);
		if (Extension == ".csv")
		{
			note += ": a CSV table needs a rule that names its row type (Docs/Assets.md, \"A CSV file as a table\")";
		}
		Note(std::move(note));
	}

	// The view knows only the retired GUIDs that still lead to an asset. A ledger has the others too.
	void AddLedgers (std::unordered_set<FString>& Known) const
	{
		std::set<std::filesystem::path> read;
		for (const SMount& mount : Context.Mounts->GetMounts())
		{
			SIdLedger ledger;
			if (Context.Rules == nullptr || !Context.Rules->GetSafety(mount.Name).bIdLedger
				|| !read.insert(mount.OwnerRoot).second || !ReadIdLedger(mount.OwnerRoot, ledger))
			{
				continue;   // META010 tells of one that cannot be read
			}
			for (const SIdLedgerEntry& entry : ledger.Entries)
			{
				if (entry.Kind == EIdLedgerKind::Consolidation)
				{
					Known.insert(entry.Retired.Guid.ToString());
				}
			}
		}
	}

	// ---- The names of primary assets ----

	// The alias under which the document at Path would be found by its name; empty: it is no primary asset.
	[[nodiscard]] FString GetAliasOf (const std::filesystem::path& Path)
	{
		const Document_T* const document = ReadDocument(Path);
		return document != nullptr && document->Route.IsRouted()
			? FString(GetPrimaryAlias(document->Route.AssetType, document->Route.Type))
			: FString();
	}

	void NoteDuplicateName (const File_D& File)
	{
		const FString alias = File.bReplaces ? FString() : GetAliasOf(File.From);
		const FString name(GetAssetStem(GetMountPathLeaf(File.To)));
		if (alias.IsEmpty())
		{
			return;
		}
		for (const SRecordId other : FindNames(alias, name).Live)
		{
			Note(FString::Format(
				"primary name '{}:{}' is also the name of another asset ({}): neither resolves by name until one is renamed",
				alias, name, GetPath(other)));
		}
	}


	struct Document_T
	{
		reflect::CDataTree Tree;
		SDocumentRoute Route;
		bool bRead = false;
	};


	// The `.frt` document at Path outside; null: it is none, or cannot be read as one.
	[[nodiscard]] const Document_T* ReadDocument (const std::filesystem::path& Path)
	{
		if (!IsDocumentPath(FString::FromPath(Path.filename())))
		{
			return nullptr;
		}
		const auto [found, bNew] = Documents.try_emplace(GetKey(Path));
		Document_T& document = found->second;
		if (bNew)
		{
			const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(Path);
			document.bRead = bytes.has_value() && reflect::ParseYaml(ToText(*bytes), document.Tree)
				&& document.Tree.GetRoot().IsMap();
			if (document.bRead)
			{
				document.Route =
					RouteDocument(document.Tree.Find("$type").GetText(), document.Tree.Find("$rowType").GetText());
			}
		}
		return document.bRead ? &document : nullptr;
	}

	// ---- The steps ----

	void AddSteps ()
	{
		for (const FString& folder : NewFolders)
		{
			MakeFolders(folder);
		}
		for (const File_D& file : Files)
		{
			MakeFolders(GetMountPathParent(file.To));
		}
		for (File_D& file : Files)
		{
			if (!file.Meta.has_value())
			{
				continue;
			}
			RewriteMeta(*file.Meta, Changes);
			if (std::optional<SAssetOpStep> step = MakeMetaStep(*this, file.To, *file.Meta))
			{
				Out.Op.Steps.push_back(std::move(*step));
				Out.Op.PlannedGuids.push_back(file.Meta->Guid);
			}
		}
		for (const File_D& file : Files)
		{
			SAssetOpStep step = MakeStep(EAssetOpStep::CopyFile, FString::FromPath(file.From), file.To);
			const Document_T* const document = !Changes.empty() ? ReadDocument(file.From) : nullptr;
			if (document != nullptr)
			{
				FString problem;
				const std::optional<FString> text =
					RewriteDocument(document->Tree, document->Route, Changes, {}, problem);
				if (text.has_value())
				{
					step = MakeTextStep(file.To, *text);
				}
				else if (!problem.IsEmpty())
				{
					Note(FString::Format(
						"'{}' {}: its references to what comes with it stay as they are", Show(file.From), problem));
				}
			}
			step.Prior = file.bReplaces ? EAssetOpPrior::Holds : EAssetOpPrior::Absent;
			Out.Op.Steps.push_back(std::move(step));
		}
	}

	std::vector<File_D> Files;
	std::vector<FString> NewFolders;
	std::unordered_set<FString> NamedByModels;      // the keys of the files that a glTF of this import names
	std::unordered_map<FString, FString> Sources;   // folded: each place that a file gets -> which file
	std::unordered_map<FString, Document_T> Documents;
	std::set<SGuid> Kept;   // the GUIDs that files of this import bring
	std::vector<ReferenceChange_D> Changes;
};
}


std::optional<SDiagnostic> FindLengthProblem (const CMountTable& Mounts, FStringView To, bool bFolder, FStringView From)
{
	const auto getRelativeLength = [] (FStringView Path)
	{
		FStringView mount;
		FStringView relative;
		return SplitMountPath(Path, mount, relative) ? relative.Len() : 0u;
	};
	const auto getFullLength = [&Mounts] (FStringView Path)
	{
		const std::optional<std::filesystem::path> absolute = Mounts.FromMountPath(Path);
		return absolute.has_value() ? absolute->native().size() : size_t { 0u };
	};
	SDiagnostic problem;
	const uint32 length = getRelativeLength(To);
	if (length > PortablePathMaxBytes && (From.IsEmpty() || getRelativeLength(From) <= PortablePathMaxBytes))
	{
		problem.Code = Path003;
		problem.Message = FString::Format(
			"'{}' would be {} UTF-8 bytes long in its mount, over the portable limit of {}", unicode::ToDisplayText(To),
			length, PortablePathMaxBytes);
		return problem;
	}
	const size_t limit = platform::GetTrashPathLimit();
	const FString longest = bFolder || IsMetaPath(To) ? FString(To) : GetMetaPath(To);
	const size_t full = getFullLength(longest);
	if (full > limit && (From.IsEmpty() || getFullLength(From) <= limit))
	{
		problem.Message = FString::Format(
			"the full path of '{}' would have {} characters, and one that can be deleted to the Recycle Bin has {} at "
			"most",
			unicode::ToDisplayText(longest), full, limit);
		return problem;
	}
	return std::nullopt;
}

/**
 * Items name assets; Command.Edit is the change of their metas. Two keys can be changed: `RebuildNonce` (Set with a GUID, or
 * with nothing for a new random one; Reset) and `Labels` (Set with a list, AddKey and RemoveKey of `Labels.<label>`, Reset).
 */
bool PlanSetMeta (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out)
{
	Out.Op = MakeOp("set-meta");
	FilePlanner_T planner(Context, Command, Out);
	if (!planner.IsReady())
	{
		return false;
	}
	std::vector<FilePlanner_T::Item_D> items = planner.ResolveItems();
	planner.LeaveOutConflicts(items, std::identity(), true);
	for (const FilePlanner_T::Item_D& item : items)
	{
		PlanMetaEdit(planner, item);
	}
	return planner.End();
}

// Nothing to show: each document is an operation of its own, whose text the runner takes when it is asked to save.
bool PlanSave (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out)
{
	(void)Context;
	(void)Command;
	(void)Out;
	return true;
}

bool PlanCreate (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out)
{
	Out.Op = MakeOp("create");
	FilePlanner_T planner(Context, Command, Out);
	if (!planner.IsReady())
	{
		return false;
	}
	for (const AssetCommandItem_D& item : Command.Items)
	{
		if (Command.Options.DocumentType.IsEmpty())
		{
			PlanNewRuleFile(planner, item.To);
		}
		else
		{
			PlanNewDocument(planner, item.To);
		}
	}
	return planner.End();
}

bool PlanNewFolder (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out)
{
	Out.Op = MakeOp("new-folder");
	FilePlanner_T planner(Context, Command, Out);
	if (!planner.IsReady())
	{
		return false;
	}
	for (const AssetCommandItem_D& item : Command.Items)
	{
		if (const std::optional<FString> to = planner.TakeTarget(item.To, true, item.To))
		{
			planner.MakeFolders(*to);
		}
	}
	return planner.End();
}

bool PlanMove (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out)
{
	return MovePlanner_T(Context, Command, Out).Plan();
}

bool PlanDelete (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out)
{
	return DeletePlanner_T(Context, Command, Out).Plan();
}

std::vector<FString> DescribeLedgerLeads (std::span<const AssetUse_D> Uses)
{
	std::map<std::pair<FString, bool>, uint32> counts;
	for (const AssetUse_D& use : Uses)
	{
		if (!use.LeadsTo.IsEmpty())
		{
			++counts[{ use.LeadsTo, use.bFormer }];
		}
	}
	std::vector<FString> sentences;
	for (const auto& [lead, count] : counts)
	{
		const auto& [path, bFormer] = lead;
		sentences.push_back(FString::Format(
			"{} to '{}' from then on: {}",
			count == 1u ? FString("1 reference leads") : FString::Format("{} references lead", count),
			unicode::ToDisplayText(path),
			bFormer
				? "it had that name, or was at that path, before"
				: "the id ledger says that it took the place of what goes"));
	}
	return sentences;
}

FString DescribeInstead (const AssetCommandPlan_D& Plan, const FString& Path)
{
	const auto there = Plan.Instead.find(Path);
	if (there == Plan.Instead.end())
	{
		return {};
	}
	const bool bComes = std::ranges::any_of(
		Plan.Op.Steps, [&there] (const SAssetOpStep& Step) { return Step.ToPath == there->second; });
	return FString::Format(
		"uses the '{}' that {}", unicode::ToDisplayText(GetMountPathLeaf(there->second)),
		bComes ? "goes there too" : "is there already");
}

// What the lifecycle's actions would write, for somebody who asks first: the runner gives each group of them an operation of
// its own.
bool PlanRepair (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out)
{
	Out.Op = MakeOp("repair");
	FilePlanner_T planner(Context, Command, Out);
	if (!planner.IsReady())
	{
		return false;
	}
	// The pins of one table are one operation, and the copies that get a new identity refer to each other.
	std::vector<std::vector<SLifecycleAction>> groups;
	for (const SLifecycleAction& action : Command.Repairs)
	{
		const bool bPin = action.Kind == ELifecycleAction::PinRow;
		const auto fits = std::ranges::find_if(groups, [&] (const std::vector<SLifecycleAction>& Group)
		{
			const SLifecycleAction& first = Group.front();
			return bPin
				? first.Kind == ELifecycleAction::PinRow && first.Path == action.Path
				: first.Kind != ELifecycleAction::PinRow;
		});
		(fits != groups.end() ? *fits : groups.emplace_back()).push_back(action);
	}
	for (const std::vector<SLifecycleAction>& group : groups)
	{
		SAssetOp op;
		if (PlanRepairs(*Context.Writer, *Context.View, group, op, Out.Refusals))
		{
			std::ranges::move(op.Steps, std::back_inserter(Out.Op.Steps));
			std::ranges::move(op.PlannedGuids, std::back_inserter(Out.Op.PlannedGuids));
		}
	}
	if (const std::vector<FString> lost = FindLostComments(*Context.Mounts, Out.Op); !lost.empty())
	{
		planner.Note(DescribeLostComments(lost));
	}
	return Out.Refusals.empty();
}

bool PlanImport (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out)
{
	return ImportPlanner_T(Context, Command, Out).Plan();
}

bool PlanDuplicate (const PlanContext_H& Context, const SAssetCommand& Command, AssetCommandPlan_D& Out)
{
	return DuplicatePlanner_T(Context, Command, Out).Plan();
}
#endif
}
