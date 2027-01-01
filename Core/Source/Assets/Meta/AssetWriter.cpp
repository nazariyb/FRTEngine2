#include "Assets/Meta/AssetWriter.h"

#include <algorithm>
#include <chrono>
#include <map>
#include <numeric>
#include <ranges>
#include <span>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>

#include "Assets/Discovery/Mounts.h"
#include "Assets/FileHash.h"
#include "Assets/FileWatcherService.h"
#include "Assets/Meta/LifecycleTypes.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Meta/OpSummary.h"
#include "Assets/Meta/OpUndo.h"
#include "Assets/Meta/OpWatch.h"
#include "Assets/MountPaths.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Assets/Vcs/NoneVcsProvider.h"
#include "Assets/Vcs/VcsFileOps.h"
#include "Containers/StringMap.h"
#include "Log/Log.h"
#include "Platform/BlockingFileReader.h"
#include "Platform/FileMove.h"
#include "Platform/FileSystem.h"
#include "Platform/Module.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"
#include "Unicode/DisplayText.h"


namespace frt::assets
{
namespace
{
// A file's step target: what a WriteFile or CopyFile leaves behind.
[[nodiscard]] bool IsWrite (EAssetOpStep Kind) noexcept
{
	return Kind == EAssetOpStep::WriteFile || Kind == EAssetOpStep::CopyFile;
}

[[nodiscard]] const FString& GetWriteTarget (const SAssetOpStep& Step) noexcept
{
	return Step.Kind == EAssetOpStep::CopyFile ? Step.ToPath : Step.Path;
}

// The other half of an asset/meta pair: a meta's source, or a source's meta.
[[nodiscard]] FString GetPairPath (FStringView MountPath)
{
	const std::optional<FStringView> source = GetMetaSource(MountPath);
	return source.has_value() ? FString(*source) : GetMetaPath(MountPath);
}

[[nodiscard]] bool Exists (const std::filesystem::path& Path)
{
	const std::optional<platform::SFileStat> stat = platform::Stat(Path);
	return stat.has_value() && !stat->bDirectory;
}

/**
 * Whether the folder lists Path's name in exactly that spelling. Stat alone cannot say: on NTFS the old spelling of a
 * case-only rename still opens, so "the Move is done" must compare what the listing holds (OpJournal.h).
 */
[[nodiscard]] bool IsSpelledOnDisk (const std::filesystem::path& Path)
{
	if (!Exists(Path))
	{
		return false;
	}
	const FString leaf = FString::FromPath(Path.filename());
	bool bFound = false;
	platform::EnumerateDirectory(Path.parent_path(), [&leaf, &bFound] (const platform::SDirectoryEntry& Entry)
	{
		bFound = Entry.Name == leaf.View();
		return !bFound;
	});
	return bFound;
}

// Two mount paths of one file on a case-insensitive disk: only such a Move needs the folder's listing (IsSpelledOnDisk).
[[nodiscard]] bool IsCaseOnly (FStringView From, FStringView To)
{
	return From != To && FString(From).FoldCase() == FString(To).FoldCase();
}

/**
 * Each path plays one role per op, in this order: moved away or trashed; or moved to, and then written at most once; or
 * written; or copied from, by any number of copies; or a folder. Replay redoes every step the disk does not show done, which
 * is idempotent per step but not per op when a path comes back: a finished swap X->T, Y->X, T->Y would replay its first Move
 * on the new X, and a WriteFile P followed by a Move P->Q would rewrite P and then find Q taken. Keys are folded, because
 * NTFS takes X and x for one file. A case-only Move's two ends are one file, which its rewrite may follow. OutPath names the
 * step's path that takes a second role.
 */
enum class PathRole_E : uint8
{
	Taken,     // it takes no other
	MovedTo,   // a Move's target that no step has written yet
	CopiedFrom
};

using FPathRoles = std::unordered_map<FString, PathRole_E>;   // by folded path

// The role of the file that a step makes or replaces: a path of its own, or a Move's target, once.
[[nodiscard]] bool ClaimWriteRole (FPathRoles& Roles, FStringView Target)
{
	const auto [found, bNew] = Roles.try_emplace(FString(Target).FoldCase(), PathRole_E::Taken);
	if (bNew)
	{
		return true;
	}
	if (found->second != PathRole_E::MovedTo)
	{
		return false;
	}
	found->second = PathRole_E::Taken;
	return true;
}

// Source: a CopyFile's source by the name that every path of that file has (CAssetWriter::ResolveCopySource).
[[nodiscard]] bool ClaimRoles (FPathRoles& Roles, const SAssetOpStep& Step, FStringView Source, FString& OutPath)
{
	switch (Step.Kind)
	{
		case EAssetOpStep::WriteFile: OutPath = Step.Path; return ClaimWriteRole(Roles, Step.Path);
		case EAssetOpStep::CopyFile:
		{
			OutPath = Step.Path;
			const auto [found, bNew] = Roles.try_emplace(FString(Source).FoldCase(), PathRole_E::CopiedFrom);
			if (!bNew && found->second != PathRole_E::CopiedFrom)
			{
				return false;
			}
			OutPath = Step.ToPath;
			return ClaimWriteRole(Roles, Step.ToPath);
		}
		case EAssetOpStep::Move:
		{
			const FString from = Step.Path.FoldCase();
			const FString to = Step.ToPath.FoldCase();
			OutPath = Step.Path;
			if (!Roles.try_emplace(from, PathRole_E::Taken).second)
			{
				return false;
			}
			OutPath = Step.ToPath;
			if (to != from && Roles.contains(to))
			{
				return false;
			}
			Roles[to] = PathRole_E::MovedTo;
			return true;
		}
		case EAssetOpStep::Trash:
		case EAssetOpStep::MakeFolder:
		case EAssetOpStep::RemoveEmptyFolder:
			OutPath = Step.Path;
			return Roles.try_emplace(Step.Path.FoldCase(), PathRole_E::Taken).second;
	}
	return false;
}

[[nodiscard]] bool HoldsBytes (const std::filesystem::path& Path, std::span<const uint8> Bytes)
{
	if (!Exists(Path))
	{
		return false;
	}
	const std::optional<std::vector<uint8>> held = platform::ReadFileBytes(Path);
	return held.has_value() && std::equal(held->begin(), held->end(), Bytes.begin(), Bytes.end());
}

// Whether a file named Path's leaf, in any spelling equal under the portable fold, is in its folder: what a create's
// Prior Absent asks. On a case-insensitive mount Stat is the whole answer, and the folder is never listed (a create
// per file of a flat folder would list it twice each). On a case-sensitive one the listing finds "Rock.png.META",
// which would not open as "Rock.png.meta" and yet pairs with Rock.png (MetaPaths.h); a folder in another spelling is
// no file, as the planner's listing (AssetCommands.cpp, FindSpelling) skips it too, or the create would be stale on
// every pass.
[[nodiscard]] bool ExistsInAnySpelling (const std::filesystem::path& Path, bool bCaseSensitive)
{
	if (platform::Stat(Path).has_value())
	{
		return true;
	}
	if (!bCaseSensitive)
	{
		return false;
	}
	const FString leaf = FString::FromPath(Path.filename()).FoldCase();
	bool bFound = false;
	platform::EnumerateDirectory(Path.parent_path(), [&leaf, &bFound] (const platform::SDirectoryEntry& Entry)
	{
		bFound = !Entry.Stat.bDirectory && FString(Entry.Name).FoldCase() == leaf;
		return !bFound;
	});
	return bFound;
}

// Why a file that is to be written over stays as it is.
constexpr FStringLiteral kSavedSince = "it changed, or is gone, since it was planned";


// Paths in the order they came, each once.
class PathList_T
{
public:
	void Append (FStringView Path)
	{
		if (Known.emplace(Path).second)
		{
			Items.emplace_back(Path);
		}
	}

	std::vector<FString> Items;

private:
	FStringSet Known;
};


enum class FileContent_E : uint8
{
	Same,
	Other,
	Missing,     // also a folder in its place
	Unreadable   // held, or written all the while
};


/**
 * Compares files with hashes, and reads one again only if it may have changed since: a stat equal to the one it had when it
 * was read says that it has not, but for a write within the clock's own coarseness (platform::SFileStat), so a file written a
 * moment ago is read each time.
 */
class FileHashes_T
{
public:
	[[nodiscard]] FileContent_E Compare (
		const std::filesystem::path& Path,
		const hash::SContentHash& Hash,
		platform::SFileStat* OutStat = nullptr)
	{
		// For as long as a rename waits for a holder.
		constexpr std::chrono::milliseconds kLongestSleep(160);
		for (std::chrono::milliseconds sleep(10);; sleep *= 2)
		{
			const std::optional<platform::SFileStat> stat = platform::Stat(Path);
			if (!stat.has_value() || stat->bDirectory)
			{
				return FileContent_E::Missing;
			}
			if (OutStat != nullptr)
			{
				*OutStat = *stat;
			}
			FString key = FString::FromPath(Path);
			const auto found = Known.find(key);
			if (found != Known.end() && IsSame(found->second.Stat, *stat))
			{
				return found->second.Hash == Hash ? FileContent_E::Same : FileContent_E::Other;
			}
			if (const std::optional<hash::SContentHash> held = HashFileStable(Path); held.has_value())
			{
				if (IsSettled(*stat))
				{
					Known.insert_or_assign(std::move(key), Known_D { *stat, *held });
				}
				return *held == Hash ? FileContent_E::Same : FileContent_E::Other;
			}
			if (sleep > kLongestSleep)
			{
				return FileContent_E::Unreadable;
			}
			std::this_thread::sleep_for(sleep);
		}
	}

private:
	struct Known_D
	{
		platform::SFileStat Stat;
		hash::SContentHash Hash;
	};


	[[nodiscard]] static bool IsSame (const platform::SFileStat& One, const platform::SFileStat& Other) noexcept
	{
		return One.Identity == Other.Identity && One.Size == Other.Size && One.LastWriteTime == Other.LastWriteTime;
	}

	[[nodiscard]] static bool IsSettled (const platform::SFileStat& Stat)
	{
		const auto now =
			std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch());
		return GetElapsedMs(static_cast<uint64>(now.count()), FileTimeToLifecycleMs(Stat.LastWriteTime)) > 2000u;
	}

	TStringMap<Known_D> Known;
};


[[nodiscard]] bool HasFolder (const std::filesystem::path& Path)
{
	const std::optional<platform::SFileStat> stat = platform::Stat(Path);
	return stat.has_value() && stat->bDirectory;
}

// Whether a file has the name of one of the folders that Path lies in, so that no folder can be made for it.
[[nodiscard]] bool IsBelowAFile (const std::filesystem::path& Path)
{
	for (std::filesystem::path folder = Path.parent_path(); folder != folder.parent_path();
		folder = folder.parent_path())
	{
		if (const std::optional<platform::SFileStat> stat = platform::Stat(folder); stat.has_value())
		{
			return !stat->bDirectory;
		}
	}
	return false;
}

// "/Project/A/b.png" -> "/Project/A"; a mount's own root for what lies right in it.
[[nodiscard]] FStringView GetFolderOf (FStringView MountPath)
{
	return MountPath.Left(MountPath.FindLast('/'));
}


// Paths grouped by provider, in the order each provider first appears: one call per provider.
template <typename T>
struct SProviderBatch
{
	IVcsProvider* Provider = nullptr;
	std::vector<T> Items;
};


// The part of an op's watch that one call of a provider is about, whose files are the steps Steps.
class BatchWatch_T final : public VcsWatch_I
{
public:
	BatchWatch_T (OpWatch_T& InWatch, const std::vector<size_t>& InSteps)
		: Watch(InWatch)
		, Steps(InSteps)
	{}

	virtual bool BeforeFile (size_t File) override { return Watch.Before(Steps[File]); }
	virtual void AfterFile (size_t File) override { Watch.After(Steps[File]); }
	virtual VcsFailure_E OnFailure (size_t File) override { return Watch.OnFailure(Steps[File]); }
	virtual void AfterBack (size_t File) override { Watch.AfterBack(Steps[File]); }

private:
	OpWatch_T& Watch;
	const std::vector<size_t>& Steps;
};


// What a provider says of Path, which it knows as the disk does, with the name that a person knows.
void NameByMountPath (FString& Message, const std::filesystem::path& Path, const FString& MountPath)
{
	if (const FString disk = Path.empty() ? FString() : ToDisplayText(FString::FromPath(Path));
		!disk.IsEmpty() && Message.Contains(disk))
	{
		Message = Message.Replace(disk, ToDisplayText(MountPath));
	}
}

template <typename T>
void AddToBatch (std::vector<SProviderBatch<T>>& Batches, IVcsProvider* Provider, T Item)
{
	for (SProviderBatch<T>& batch : Batches)
	{
		if (batch.Provider == Provider)
		{
			batch.Items.push_back(std::move(Item));
			return;
		}
	}
	Batches.push_back(SProviderBatch<T> { Provider, { std::move(Item) } });
}

[[nodiscard]] SVcsResult Failure (FString Message)
{
	return { EVcsError::Failed, std::move(Message) };
}

// SAssetWriteReport::Whys, of a file that a step was to change.
[[nodiscard]] FString DescribeLeft (const FString& Path, FStringView Reason)
{
	return FString::Format("'{}' was left as it is: {}", ToDisplayText(Path), Reason);
}

// The result of an op that was not run as it was planned: the first file that it left and why, how many more there are, and
// what became of the rest of it. Whether it is planned again is its caller's to know.
[[nodiscard]] SVcsResult FailStale (const SAssetWriteReport& Report)
{
	const size_t more = std::max<size_t>(CountAssets(Report.Changed), 1u) - 1u;
	return Failure(FString::Format(
		"{}{}; {}", Report.Whys.front(), more > 0u ? FString::Format(" (and {} more)", more) : FString(),
		Report.bChangedDisk ? "the rest of the operation is done" : "nothing was written"));
}

// A copy's source as a person knows it: a file kept for an undo by the one that it is of.
[[nodiscard]] FString DescribeSource (const SAssetOpStep& Copy)
{
	return IsKeptFile(Copy.Path)
		? FString::Format("what was kept of '{}'", ToDisplayText(Copy.ToPath))
		: FString::Format("'{}'", ToDisplayText(Copy.Path));
}

// Why File could not be read. Windows knows of one that is open elsewhere, and that is no fault of the file or of the drive.
[[nodiscard]] FStringView DescribeUnreadable (const std::filesystem::path& File)
{
	return platform::ProbeOpenSharingReadOnly(File) == platform::EFileFailure::InUse
		? "another program has it open"
		: "it cannot be read, or another program is writing it";
}

// What a person can do something about, in the words that a command has for it before it begins (HashStepFiles).
[[nodiscard]] SVcsResult MakeHeldFile (FStringView MountPath)
{
	return Failure(FString::Format("another program has '{}' open", ToDisplayText(MountPath)));
}

// Of Step's file, which is to be moved or deleted and which nobody can read just now.
[[nodiscard]] SVcsResult MakeUnreadableSource (const SAssetOpStep& Step, const std::filesystem::path& File)
{
	return platform::ProbeOpenSharingReadOnly(File) == platform::EFileFailure::InUse
		? MakeHeldFile(Step.Path)
		: Failure(FString::Format(
			"cannot {} '{}': {}", Step.Kind == EAssetOpStep::Move ? "move" : "delete", ToDisplayText(Step.Path),
			DescribeUnreadable(File)));
}

// Of a file that is to be written over and that nobody can read just now. It has not changed: whoever is told so would take
// what the file holds in place of his own.
[[nodiscard]] SVcsResult MakeUnreadableTarget (const SAssetOpStep& Step, const std::filesystem::path& File)
{
	return Failure(FString::Format("cannot write '{}': {}", ToDisplayText(Step.Path), DescribeUnreadable(File)));
}
}


/**
 * An op made ready to run: its steps as they will be journalled (reordered, filtered, hashed), each with its paths
 * resolved, and what goes to CheckOut and Add.
 */
struct CAssetWriter::SPlan
{
	struct SStep
	{
		std::filesystem::path From;   // Path, absolute
		std::filesystem::path To;     // ToPath, absolute (CopyFile, Move)
		// Whose file the step makes, moves or trashes; a copy's is its target's, and it has none for a folder.
		IVcsProvider* Provider = nullptr;
		uint32 Origin = 0u;   // its place among the steps as they were given: where SAssetWriteReport::Results has it
	};


	SOpJournalEntry Entry;
	std::vector<SStep> Steps;        // beside Entry.Op.Steps
	std::vector<FString> CheckOut;   // mount paths
	// By the fold, as an asset and its meta pair ("Rock.PNG.meta" is Rock.png's) and as the one-role rule compares.
	TStringMapIgnoreCase<size_t> Written;   // by the mount path of a write's or a copy's target: its step
	TStringMapIgnoreCase<size_t> MovedBy;   // by a Move's ToPath: its step
	FileHashes_T Hashes;
	bool bAsked = false;                              // of a replay: by a person
	bool bLooked = false;                             // of a replay: what is missing of it now, somebody took away (SOpJournalContents)
	std::vector<bool> Done;                           // of a replay: SOpJournalContents
	std::vector<std::filesystem::path> MadeFolders;   // Execute: removed again when the op is given up
	OpWatch_T* Watch = nullptr;                       // Execute's, while it runs
	bool bEnded = false;                              // the op was stopped, and is out of the journal all the same

	// Path as it is named before the op. One lookup: no file is moved twice, and none is written before it is moved.
	[[nodiscard]] const FString& GetNameBefore (const FString& Path) const
	{
		const auto found = MovedBy.find(Path);
		return found != MovedBy.end() ? Entry.Op.Steps[found->second].Path : Path;
	}
};


CAssetWriter::CAssetWriter (SAssetWriterDesc InDesc)
	: Desc(std::move(InDesc))
	, NormalizedOwnerRoot(platform::NormalizePath(Desc.OwnerRoot))
	, NoneProvider(std::make_unique<CNoneVcsProvider>())
	, Journal(GetOpJournalPath(Desc.OwnerRoot))
{}

CAssetWriter::~CAssetWriter () = default;

bool CAssetWriter::Resolve (FStringView MountPath, std::filesystem::path& OutAbsolute, IVcsProvider*& OutProvider) const
{
	if (Desc.Mounts == nullptr)
	{
		return false;
	}
	FStringView mountName;
	FStringView relative;
	if (!SplitMountPath(MountPath, mountName, relative) || relative.IsEmpty())
	{
		return false;
	}
	const SMount* mount = Desc.Mounts->Find(mountName);
	const std::optional<std::filesystem::path> absolute = Desc.Mounts->FromMountPath(MountPath);
	if (mount == nullptr || !absolute.has_value())
	{
		return false;
	}
	const std::optional<FString> fromOwner = platform::GetRelativePath(mount->OwnerRoot, NormalizedOwnerRoot);
	if (!fromOwner.has_value() || !fromOwner->IsEmpty())
	{
		return false;
	}
	OutAbsolute = *absolute;
	OutProvider = NoneProvider.get();
	for (const auto& [id, provider] : Desc.Providers)
	{
		if (id == mount->Id && provider != nullptr)
		{
			OutProvider = provider;
		}
	}
	return true;
}

IVcsProvider* CAssetWriter::FindProvider (FStringView MountPath) const
{
	std::filesystem::path absolute;
	IVcsProvider* provider = nullptr;
	return Resolve(MountPath, absolute, provider) ? provider : nullptr;
}

bool CAssetWriter::ResolveCopySource (
	const SAssetOpStep& Copy,
	std::filesystem::path& OutAbsolute,
	FString& OutKey) const
{
	const FString& path = Copy.Path;
	if (std::optional<std::filesystem::path> kept =
		Desc.Mounts != nullptr ? GetKeptFilePath(Copy, *Desc.Mounts) : std::nullopt;
		kept.has_value())
	{
		OutAbsolute = std::move(*kept);
		OutKey = path;
		return true;
	}
	FStringView mountName;
	FStringView relative;
	const bool bMountPath =
		Desc.Mounts != nullptr && SplitMountPath(path, mountName, relative) && Desc.Mounts->Find(mountName) != nullptr;
	if (bMountPath)
	{
		const std::optional<std::filesystem::path> absolute = Desc.Mounts->FromMountPath(path);
		if (!absolute.has_value() || relative.IsEmpty())
		{
			return false;
		}
		OutAbsolute = *absolute;
		OutKey = path;
		return true;
	}
	OutAbsolute = path.ToPath();
	if (!OutAbsolute.is_absolute())
	{
		return false;
	}
	const std::optional<FString> inMount =
		Desc.Mounts != nullptr ? Desc.Mounts->ToMountPath(OutAbsolute) : std::nullopt;
	OutKey =
		inMount.has_value() ? *inMount : FString::FromPath(platform::NormalizePath(OutAbsolute), EPathStyle::Generic);
	return true;
}

bool CAssetWriter::IsCaseSensitive (FStringView MountPath) const
{
	FStringView mountName;
	FStringView relative;
	const SMount* mount = Desc.Mounts != nullptr && SplitMountPath(MountPath, mountName, relative)
		? Desc.Mounts->Find(mountName)
		: nullptr;
	return mount != nullptr && mount->Volume.bCaseSensitive;
}

std::optional<SOpJournalEntry> CAssetWriter::GetUnfinished (FString* OutError) const
{
	SOpJournalContents contents;
	if (!ReadOpJournal(Journal.GetPath(), contents, OutError))
	{
		return std::nullopt;
	}
	return std::move(contents.Unfinished);
}

void CAssetWriter::SetStopAfterStepForTest (uint32 Steps, TUniqueFunction<void()> OnStop)
{
	StopAfterStep = Steps;
	OnStopForTest = std::move(OnStop);
}

void CAssetWriter::SetStopInCopyForTest (uint32 Step, TUniqueFunction<void()> OnStop, bool bWhole)
{
	StopInCopy = Step;
	bStopsWhole = bWhole;
	OnStopForTest = std::move(OnStop);
}

void CAssetWriter::SetBeforeRunForTest (TUniqueFunction<void(const SAssetOp&)> OnRun)
{
	OnRunForTest = std::move(OnRun);
}

/**
 * Why the WriteFile Step, which replaces nothing that its planner read, cannot be written now, empty when it can: a file is at
 * its target (Target), or it creates a meta whose source (at Source, when given) is gone, so that the meta would pair with
 * nothing and, since no write makes a folder, perhaps have nowhere to go. A rewrite's source is never looked for: the prior
 * bytes it matched prove the meta and its folder are there, and an orphan meta's rewrite (resave --metas, a broken orphan's
 * KeepAlias) or one paired by the fold on a case-sensitive mount ("rock.PNG.meta" beside "Rock.png") is what was asked
 * for. A step whose prior is Unchecked (a format-1 journal's) passes: a replay writes it as the build that logged it would have.
 */
FString CAssetWriter::GetStaleReason (
	const SAssetOpStep& Step,
	const std::filesystem::path& Target,
	const std::optional<std::filesystem::path>& Source) const
{
	if (Step.Prior == EAssetOpPrior::Absent && ExistsInAnySpelling(Target, IsCaseSensitive(Step.Path)))
	{
		return "another file is there now";
	}
	if (Step.Prior == EAssetOpPrior::Absent && Source.has_value() && !Exists(*Source))
	{
		return "its source is gone";
	}
	return {};
}


/**
 * Resolves and checks Op. A replay (roll-forward) takes the journalled steps as they are: they were checked and ordered
 * when the op first ran, and the disk has moved on since, so nothing is dropped, refused or reordered then.
 */
SVcsResult CAssetWriter::Prepare (const SAssetOp& Op, bool bReplay, SPlan& Out, SAssetWriteReport& Report) const
{
	Out = SPlan();
	Out.Entry.Op.Id = Op.Id;
	Out.Entry.Op.Verb = Op.Verb;
	Out.Entry.Op.PlannedGuids = Op.PlannedGuids;
	Out.Entry.Op.bInverse = Op.bInverse;
	Report.Results.assign(Op.Steps.size(), AssetStepResult_E::NotRun);

	std::vector<uint32> order(Op.Steps.size());
	std::iota(order.begin(), order.end(), 0u);
	if (!bReplay)
	{
		// Metas before sources, within each run of consecutive writes.
		for (size_t begin = 0u; begin < order.size();)
		{
			size_t end = begin;
			while (end < order.size() && IsWrite(Op.Steps[end].Kind))
			{
				++end;
			}
			std::stable_partition(
				order.begin() + static_cast<ptrdiff_t>(begin), order.begin() + static_cast<ptrdiff_t>(end),
				[&Op] (uint32 Step) { return GetMetaSource(GetWriteTarget(Op.Steps[Step])).has_value(); });
			begin = end == begin ? begin + 1u : end;
		}
	}

	FStringSetIgnoreCase written;   // write targets
	FStringSet madeFolders;         // folded mount paths of the folders that a step makes, or that a Move brings a file into
	std::vector<FString> stale;     // first run: what is no longer as it was planned
	std::vector<FString> whys;      // for each of stale
	FPathRoles roles;
	for (const SAssetOpStep& step : Op.Steps)
	{
		if (IsWrite(step.Kind))
		{
			written.insert(GetWriteTarget(step));
		}
	}
	const auto notInRoot = [this] (FStringView Path)
	{
		return Failure(FString::Format(
			"'{}' names no file in a mount of '{}'", ToDisplayText(Path),
			ToDisplayText(FString::FromPath(Desc.OwnerRoot))));
	};
	const auto addStale = [&Op, &stale, &whys] (const FString& Path, FStringView Reason)
	{
		log::Info(log::Assets, "The operation '{}' does not run: '{}': {}.", Op.Verb, ToDisplayText(Path), Reason);
		stale.push_back(Path);
		whys.push_back(DescribeLeft(Path, Reason));
	};
	// Whether the folder that a new file goes into is there, or is by then.
	const auto hasFolderFor = [&madeFolders] (FStringView MountPath, const std::filesystem::path& File)
	{
		return madeFolders.contains(FString(GetFolderOf(MountPath)).FoldCase()) || HasFolder(File.parent_path());
	};

	for (const uint32 origin : order)
	{
		SAssetOpStep step = Op.Steps[origin];
		SPlan::SStep planned;
		planned.Origin = origin;
		FString source;
		if (step.Kind == EAssetOpStep::CopyFile)
		{
			if (!ResolveCopySource(step, planned.From, source))
			{
				return Failure(FString::Format("'{}' names no file to copy", ToDisplayText(step.Path)));
			}
			if (!Resolve(step.ToPath, planned.To, planned.Provider))
			{
				return notInRoot(step.ToPath);
			}
		}
		else if (!Resolve(step.Path, planned.From, planned.Provider))
		{
			return notInRoot(step.Path);
		}
		if (step.Kind == EAssetOpStep::Move)
		{
			IVcsProvider* toProvider = nullptr;
			if (!Resolve(step.ToPath, planned.To, toProvider))
			{
				return notInRoot(step.ToPath);
			}
			if (toProvider != planned.Provider)
			{
				Report.bRefusedByVcs = true;
				return Failure(FString::Format(
					"cannot move '{}' to '{}': they are under different version control", ToDisplayText(step.Path),
					ToDisplayText(step.ToPath)));
			}
		}
		if (!bReplay)
		{
			FString again;
			if (!ClaimRoles(roles, step, source, again))
			{
				return Failure(FString::Format(
					"'{}' is touched twice by the operation '{}', which a replay could not redo safely",
					ToDisplayText(again), Op.Verb));
			}
			if (step.Kind == EAssetOpStep::WriteFile && !FitsOpJournalFrame(step))
			{
				return Failure(FString::Format(
					"cannot write '{}': its {} bytes are past what the operation journal holds in one step",
					ToDisplayText(step.Path), step.Bytes.size()));
			}
		}

		if (!bReplay
			&& ((step.Kind == EAssetOpStep::Trash && !Exists(planned.From))
				|| (step.Kind == EAssetOpStep::MakeFolder && HasFolder(planned.From))
				|| (step.Kind == EAssetOpStep::RemoveEmptyFolder && !HasFolder(planned.From))))
		{
			// So already: not logged, so that what a replay finds done is the op's own work.
			++Report.StepsSkipped;
			Report.Results[origin] = AssetStepResult_E::AlreadySo;
			continue;
		}

		if (IsWrite(step.Kind) && !bReplay)
		{
			// The precondition, under the names the target and a meta's source have before this op's Moves, checked before
			// anything is asked or logged.
			const bool bCopy = step.Kind == EAssetOpStep::CopyFile;
			const FString& targetPath = GetWriteTarget(step);
			const FString& nameBefore = Out.GetNameBefore(targetPath);
			const bool bMoved = &nameBefore != &targetPath;
			if (!bCopy)
			{
				step.Hash = hash::HashContent(step.Bytes);
				if (!bMoved && HoldsBytes(planned.From, step.Bytes))
				{
					++Report.StepsSkipped;   // the bytes are there already: no write, no check-out
					Report.Results[origin] = AssetStepResult_E::AlreadySo;
					continue;
				}
			}
			if (step.Prior == EAssetOpPrior::Unchecked)
			{
				return Failure(FString::Format(
					"cannot write '{}': the operation '{}' does not say what the file held when it was planned",
					ToDisplayText(targetPath), Op.Verb));
			}
			std::filesystem::path target;
			IVcsProvider* provider = nullptr;
			const bool bResolved = Resolve(nameBefore, target, provider);
			// A folder where the file goes is no file that arrived since the plan: the next plan would read the same and plan
			// the same, so it is refused, as a write over it was before preconditions.
			if (bResolved && HasFolder(target))
			{
				return Failure(FString::Format("cannot write '{}': a folder is there", ToDisplayText(targetPath)));
			}
			FString reason = bResolved ? FString() : FString("it names no file");
			if (reason.IsEmpty() && bCopy)
			{
				const FileContent_E held = Out.Hashes.Compare(planned.From, step.Hash);
				if (held == FileContent_E::Unreadable)
				{
					return Failure(
						FString::Format("cannot copy {}: {}", DescribeSource(step), DescribeUnreadable(planned.From)));
				}
				if (held != FileContent_E::Same)
				{
					if (IsKeptFile(step.Path))
					{
						addStale(targetPath, "what was kept of it is gone, or another program has written into it");
					}
					else
					{
						addStale(step.Path, "it was to be copied, and is gone or was saved since");
					}
					continue;
				}
				if (step.Prior == EAssetOpPrior::Absent)
				{
					reason = ExistsInAnySpelling(target, IsCaseSensitive(targetPath))
						? FString("another file is there now")
						: FString();
				}
				else
				{
					const FileContent_E prior = Out.Hashes.Compare(target, step.PriorHash);
					if (prior == FileContent_E::Unreadable)
					{
						return Failure(FString::Format(
							"cannot replace '{}': {}", ToDisplayText(targetPath), DescribeUnreadable(target)));
					}
					if (prior == FileContent_E::Same && !bMoved && step.PriorHash == step.Hash)
					{
						++Report.StepsSkipped;
						Report.Results[origin] = AssetStepResult_E::AlreadySo;
						continue;
					}
					reason = prior == FileContent_E::Same
						? FString()
						: FString("it changed, or is gone, since it was planned");
				}
			}
			else if (reason.IsEmpty() && step.Prior == EAssetOpPrior::Holds)
			{
				// Not kept in Out.Hashes: nothing keeps what a rewrite replaces, so Execute reads the file again and takes no
				// unchanged stat for an unchanged file.
				const FileContent_E prior = FileHashes_T().Compare(target, step.PriorHash);
				if (prior == FileContent_E::Unreadable)
				{
					return MakeUnreadableTarget(step, target);
				}
				reason = prior == FileContent_E::Same ? FString() : FString(kSavedSince);
			}
			else if (reason.IsEmpty())
			{
				// A source the op writes itself is not looked for.
				std::optional<std::filesystem::path> metaSource;
				if (const std::optional<FStringView> sourcePath = GetMetaSource(step.Path);
					sourcePath.has_value() && !written.contains(*sourcePath))
				{
					std::filesystem::path absolute;
					if (Resolve(Out.GetNameBefore(FString(*sourcePath)), absolute, provider))
					{
						metaSource = std::move(absolute);
					}
				}
				reason = GetStaleReason(step, target, metaSource);
			}
			if (reason.IsEmpty() && step.Prior == EAssetOpPrior::Absent && !bMoved && !hasFolderFor(targetPath, target))
			{
				reason = "its folder is gone";
			}
			if (!reason.IsEmpty())
			{
				addStale(targetPath, reason);
				continue;
			}
		}
		else if (step.Kind == EAssetOpStep::WriteFile)
		{
			step.Hash = hash::HashContent(step.Bytes);
		}
		else if (step.Kind == EAssetOpStep::Move && !bReplay && step.Path != step.ToPath)
		{
			// An op that says what the file held was planned against a disk that has changed since. One that does not is
			// refused as it is.
			const std::optional<platform::SFileStat> from = platform::Stat(planned.From);
			if (!from.has_value() || from->bDirectory)
			{
				if (step.Hash.IsValid())
				{
					addStale(step.Path, "it is gone");
					continue;
				}
				return Failure(FString::Format("cannot move '{}': it does not exist", ToDisplayText(step.Path)));
			}
			// The same file in another spelling is a case-only rename, not an occupied target.
			const std::optional<platform::SFileStat> to = platform::Stat(planned.To);
			if (to.has_value() && !(to->Identity == from->Identity))
			{
				if (step.Hash.IsValid())
				{
					addStale(step.ToPath, "another file is there now");
					continue;
				}
				return Failure(FString::Format(
					"cannot move '{}': '{}' exists", ToDisplayText(step.Path), ToDisplayText(step.ToPath)));
			}
		}
		else if (step.Kind == EAssetOpStep::MakeFolder && !bReplay)
		{
			const bool bFile = Exists(planned.From);
			if (bFile || !hasFolderFor(step.Path, planned.From))
			{
				addStale(step.Path, bFile ? "a file has the folder's name now" : "the folder above it is gone");
				continue;
			}
		}
		if ((step.Kind == EAssetOpStep::Move || step.Kind == EAssetOpStep::Trash) && !bReplay && step.Hash.IsValid()
			&& Exists(planned.From))
		{
			const FileContent_E held = Out.Hashes.Compare(planned.From, step.Hash);
			if (held == FileContent_E::Unreadable)
			{
				return MakeUnreadableSource(step, planned.From);
			}
			if (held != FileContent_E::Same)
			{
				addStale(step.Path, "it was saved since the operation was planned");
				continue;
			}
		}

		const size_t index = Out.Steps.size();
		switch (step.Kind)
		{
			case EAssetOpStep::WriteFile:
			case EAssetOpStep::CopyFile: Out.Written.emplace(GetWriteTarget(step), index); break;
			case EAssetOpStep::Move:
				Out.MovedBy.emplace(step.ToPath, index);
				madeFolders.insert(FString(GetFolderOf(step.ToPath)).FoldCase());
				break;
			case EAssetOpStep::MakeFolder: madeFolders.insert(step.Path.FoldCase()); break;
			case EAssetOpStep::Trash:
			case EAssetOpStep::RemoveEmptyFolder: break;
		}
		Out.Entry.Op.Steps.push_back(std::move(step));
		Out.Steps.push_back(std::move(planned));
	}
	if (!stale.empty())
	{
		// Half an op is never run on the first try: the losers of one ReGuid set reference each other.
		Report.bStale = true;
		Report.Changed = std::move(stale);
		Report.Whys = std::move(whys);
		return FailStale(Report);
	}

	// CheckOut: each written file as it is named before the op, and its pair. Add: the files the op creates, which exist
	// neither before it nor as an earlier Move's target, and their pairs.
	const auto hasPair = [this, &written] (FStringView Pair)
	{
		std::filesystem::path absolute;
		IVcsProvider* provider = nullptr;
		return written.contains(Pair) || (Resolve(Pair, absolute, provider) && Exists(absolute));
	};
	const std::vector<SAssetOpStep>& kept = Out.Entry.Op.Steps;
	PathList_T checkOut;
	PathList_T add;
	for (size_t index = 0u; index < kept.size(); ++index)
	{
		if (!IsWrite(kept[index].Kind))
		{
			continue;
		}
		const FString& target = GetWriteTarget(kept[index]);
		const FString& before = Out.GetNameBefore(target);
		const bool bMoved = &before != &target;
		std::vector<FString> names { before };
		if (bReplay && bMoved)
		{
			names.push_back(target);   // the Move may be done already
		}
		for (const FString& name : names)
		{
			checkOut.Append(name);
			const FString pair = GetPairPath(name);
			if (hasPair(pair))
			{
				checkOut.Append(pair);
			}
		}
		const std::filesystem::path& absolute =
			kept[index].Kind == EAssetOpStep::CopyFile ? Out.Steps[index].To : Out.Steps[index].From;
		if (bReplay || bMoved || Exists(absolute))
		{
			continue;
		}
		add.Append(target);
		const FString pair = GetPairPath(target);
		if (hasPair(pair))
		{
			add.Append(pair);
		}
	}
	Out.CheckOut = std::move(checkOut.Items);
	Out.Entry.AddFiles = std::move(add.Items);
	return bReplay ? SVcsResult() : CheckNothingStops(Out, Op.Verb);
}

/**
 * Asks everything that would stop the op after its first write: who holds a file that it moves, replaces or trashes, what the
 * trash does not take, and what the journal does not.
 */
SVcsResult CAssetWriter::CheckNothingStops (const SPlan& Plan, FStringView Verb) const
{
	const std::vector<SAssetOpStep>& steps = Plan.Entry.Op.Steps;
	const size_t pathLimit = platform::GetTrashPathLimit();
	for (size_t index = 0u; index < steps.size(); ++index)
	{
		const SAssetOpStep& step = steps[index];
		const SPlan::SStep& planned = Plan.Steps[index];
		const bool bMove = step.Kind == EAssetOpStep::Move;
		const bool bTrash = step.Kind == EAssetOpStep::Trash;
		std::filesystem::path held;   // the file that goes, or is replaced
		if (bMove || bTrash)
		{
			held = planned.From;
		}
		else if (IsWrite(step.Kind) && step.Prior == EAssetOpPrior::Holds)
		{
			IVcsProvider* provider = nullptr;
			const FString& target = GetWriteTarget(step);
			const FString& before = Plan.GetNameBefore(target);
			if (&before == &target && !Resolve(before, held, provider))
			{
				held.clear();
			}
		}
		FString error;
		platform::EFileFailure failure = platform::EFileFailure::None;
		if (!held.empty() && Exists(held) && !platform::CanOpenForDelete(held, &error, &failure))
		{
			const FString& path = bMove || bTrash ? step.Path : GetWriteTarget(step);
			if (failure == platform::EFileFailure::InUse)
			{
				return MakeHeldFile(path);
			}
			error = ToDisplayText(error);
			NameByMountPath(error, held, path);
			return Failure(FString::Format(
				"cannot {} '{}': it may not be changed ({})", bMove ? "move" : bTrash ? "delete" : "write",
				ToDisplayText(path), error));
		}
		if (bTrash && Exists(held))
		{
			if (const FString problem = GetTrashProblem(held); !problem.IsEmpty())
			{
				return Failure(FString::Format("cannot delete '{}': {}", ToDisplayText(step.Path), problem));
			}
		}

		// A file that is past the trash's limit already can be moved: it is no worse off where it goes. And one that was there
		// before goes back.
		const bool bNew = bMove
			? !Plan.Entry.Op.bInverse && planned.From.native().size() <= pathLimit
			: IsWrite(step.Kind) && step.Prior == EAssetOpPrior::Absent;
		if (!bNew)
		{
			continue;
		}
		const FString& target = step.Kind == EAssetOpStep::WriteFile ? step.Path : step.ToPath;
		const std::filesystem::path& absolute = step.Kind == EAssetOpStep::WriteFile ? planned.From : planned.To;
		if (absolute.native().size() <= pathLimit)
		{
			continue;
		}
		// A meta joins its source wherever that is: without one the asset has no identity that lasts.
		const std::optional<FStringView> source = GetMetaSource(target);
		std::filesystem::path sourceAbsolute;
		IVcsProvider* provider = nullptr;
		if (source.has_value() && !Plan.Written.contains(*source) && !Plan.MovedBy.contains(*source)
			&& Resolve(*source, sourceAbsolute, provider) && Exists(sourceAbsolute))
		{
			continue;
		}
		return Failure(FString::Format(
			"cannot {}'{}': its full path would have {} characters, and one that can be deleted to the Recycle Bin has {} "
			"at most",
			bMove ? FString::Format("move '{}' to ", ToDisplayText(step.Path)) : FString("write "),
			ToDisplayText(target), absolute.native().size(), pathLimit));
	}
	if (!FitsOpJournal(Plan.Entry))
	{
		return Failure(FString::Format("cannot run '{}': too many files for one operation: do it in parts", Verb));
	}
	return {};
}

SVcsResult CAssetWriter::CheckOutPlanned (const SPlan& Plan, SAssetWriteReport& Report)
{
	std::vector<SProviderBatch<FString>> batches;
	for (const FString& path : Plan.CheckOut)
	{
		std::filesystem::path absolute;
		IVcsProvider* provider = nullptr;
		if (Resolve(path, absolute, provider))
		{
			AddToBatch(batches, provider, FString::FromPath(absolute));
		}
	}
	for (const SProviderBatch<FString>& batch : batches)
	{
		SVcsResult result = batch.Provider->CheckOut(batch.Items);
		if (result.Error != EVcsError::None)
		{
			Report.bRefusedByVcs = true;
			for (const FString& path : Plan.CheckOut)
			{
				std::filesystem::path absolute;
				IVcsProvider* provider = nullptr;
				if (!Resolve(path, absolute, provider))
				{
					continue;
				}
				NameByMountPath(result.Message, absolute, path);
				const std::optional<platform::SFileStat> stat =
					result.Error == EVcsError::ReadOnly ? platform::Stat(absolute) : std::nullopt;
				if (stat.has_value() && stat->bReadOnly && !stat->bDirectory)
				{
					Report.ReadOnly.push_back(path);
				}
			}
			return result;
		}
	}
	return {};
}

SVcsResult CAssetWriter::StopForTest (SAssetWriteReport& Report)
{
	StopAfterStep = ~0u;
	StopInCopy = ~0u;
	Report.bLeftUnfinished = true;
	TUniqueFunction<void()> onStop = std::move(OnStopForTest);
	if (onStop)
	{
		onStop();
	}
	return Failure("stopped by a test");
}


namespace
{
// A step left as it is: said, reported, and never added to a VCS.
void Skip (SAssetWriteReport& Report, uint32 Origin, FStringView Verb, const FString& Path, FStringView Reason)
{
	log::Warning(log::Assets, "The operation '{}' left '{}' as it is: {}.", Verb, ToDisplayText(Path), Reason);
	Report.bStale = true;
	Report.Changed.push_back(Path);
	Report.Whys.push_back(DescribeLeft(Path, Reason));
	Report.Results[Origin] = AssetStepResult_E::Skipped;
	++Report.StepsSkipped;
}
}


/**
 * The steps, then Add, then End. Every step checks what is on disk first, so this is both the first run and the replay.
 */
SVcsResult CAssetWriter::Execute (SPlan& Plan, bool bReplay, SAssetWriteReport& Report, uint32 LongestWaitMs)
{
	const std::vector<SAssetOpStep>& steps = Plan.Entry.Op.Steps;
	const size_t count = steps.size();
	std::vector<WatchedStep_D> watched;
	for (size_t step = 0u; step < count; ++step)
	{
		watched.push_back({ &steps[step], Plan.Steps[step].From, Plan.Steps[step].To, Plan.Steps[step].Provider });
	}
	OpWatch_T watch(
		std::move(watched), GetUndoFolder(Desc.OwnerRoot, Plan.Entry.Op.Id),
		bReplay ? Journal.GetPath() : std::filesystem::path(), Desc.bEndsWaits, LongestWaitMs);
	Plan.Watch = &watch;
	bool bNoteFailed = false;
	watch.OnStep = [this, &Plan, &bNoteFailed] (size_t Step, bool bDone)
	{
		// A run of moves or trashings is one turn of the loop below, and may be thousands of files.
		StepsDone.fetch_add(bDone ? 1u : ~0u, std::memory_order_relaxed);
		FString error;
		if (!bNoteFailed && !Journal.Note(Plan.Entry.Op.Id, Step, bDone, &error))
		{
			bNoteFailed = true;   // the op does not need them: a start would only know less of it
			log::Warning(
				log::Assets, "The operation journal '{}' does not take what '{}' has done: {}",
				ToDisplayText(FString::FromPath(Journal.GetPath())), Plan.Entry.Op.Verb, ToDisplayText(error));
		}
	};
	const auto listBinned = [&]
	{
		Report.Binned.clear();
		for (const size_t step : watch.GetBinned())
		{
			Report.Binned.push_back(steps[step].Path);
		}
	};
	// It is not left as it was after all.
	const auto forgetLeft = [&Report] (const FString& Path)
	{
		for (size_t at = std::min(Report.Changed.size(), Report.Whys.size()); at-- > 0u;)
		{
			if (Report.Changed[at] == Path)
			{
				Report.Changed.erase(Report.Changed.begin() + at);
				Report.Whys.erase(Report.Whys.begin() + at);
			}
		}
	};
	const auto matchMetas = [&] (bool bGivesUp)
	{
		watch.MatchMetas(Plan.Done, bGivesUp);
		Plan.Done.resize(count, false);   // a first run has none
		for (const size_t step : watch.GetJoined())
		{
			if (!watch.IsDone(step))
			{
				continue;   // at its old place, where the asset has stayed
			}
			Report.Results[Plan.Steps[step].Origin] = AssetStepResult_E::Ran;
			Report.bChangedDisk = true;
			forgetLeft(steps[step].Path);
			forgetLeft(steps[step].ToPath);
		}
		for (const MatchedMeta_D& meta : watch.GetMatched())
		{
			if (meta.bBinned || steps[meta.Step].Kind == EAssetOpStep::Trash)
			{
				Report.Results[Plan.Steps[meta.Step].Origin] = AssetStepResult_E::Skipped;   // it is not as the step left it
			}
			if (meta.bBinned)
			{
				Report.LoneMetas.push_back(meta.Path);
				continue;
			}
			// A copy stays skipped: whoever takes this back leaves the file as it is, and its meta with it.
			for (size_t step = 0u; step < count; ++step)
			{
				const bool bMoved = steps[step].Kind == EAssetOpStep::Move && steps[step].ToPath == meta.Path;
				if (bMoved || (step == meta.Step && steps[step].Kind == EAssetOpStep::WriteFile))
				{
					Report.Results[Plan.Steps[step].Origin] = AssetStepResult_E::Ran;
					Report.bChangedDisk = true;
					Plan.Done[step] = true;
					forgetLeft(steps[step].Path);
					forgetLeft(steps[step].ToPath);
				}
			}
		}
	};
	FString why = bReplay ? TakeWholeCopies(watch, Plan.Entry.Op, Plan.Done) : FString();
	why = bReplay && why.IsEmpty() && !Plan.bLooked ? watch.PutBackOfEarlierRun(Plan.Done) : std::move(why);
	if (bReplay && why.IsEmpty() && watch.GetPutAway().empty())
	{
		why = watch.PutBackUntrashed(Plan.Done, false);
		listBinned();
	}
	if (const std::vector<size_t>& stashed = watch.GetPutAway(); why.IsEmpty() && !stashed.empty())
	{
		// Put away since FinishLogged asked: the steps would go on without them. Named where the earlier run had left them.
		for (const size_t step : stashed)
		{
			const bool bAtNewPlace = step < Plan.Done.size() && Plan.Done[step] && !steps[step].ToPath.IsEmpty();
			Report.PutAway.push_back(bAtNewPlace ? steps[step].ToPath : steps[step].Path);
		}
		why = DescribeStashedOp(Plan.Entry.Op, watch.GetProvider(stashed.front())->GetName(), stashed);
	}
	if (!why.IsEmpty())
	{
		Report.bStoppedByVcs = watch.WasCutShort();
		return Failure(std::move(why));
	}
	watch.Begin(bReplay, Plan.Done);
	const auto stopForVcs = [&] { return StopForVcs(Plan, bReplay, LongestWaitMs == ~0u, Report); };
	size_t index = 0u;
	while (index < count)
	{
		StepsDone.store(static_cast<uint32>(index), std::memory_order_relaxed);
		if (index == StopAfterStep)
		{
			return StopForTest(Report);
		}
		if (!watch.Before(index))
		{
			return stopForVcs();
		}
		size_t end = index + 1u;
		SVcsResult result;
		switch (const EAssetOpStep kind = steps[index].Kind)
		{
			case EAssetOpStep::Move:
			case EAssetOpStep::Trash:
				// The run of steps of this kind, cut where a test stops.
				while (end < count && steps[end].Kind == kind && end != StopAfterStep)
				{
					++end;
				}
				result = ExecuteMovesOrTrashes(Plan, index, end, bReplay, Report);
				break;
			case EAssetOpStep::WriteFile: result = ExecuteWrite(Plan, index, bReplay, Report); break;
			case EAssetOpStep::CopyFile: result = ExecuteCopy(Plan, index, bReplay, Report); break;
			case EAssetOpStep::MakeFolder:
			case EAssetOpStep::RemoveEmptyFolder: result = ExecuteFolder(Plan, index, bReplay, Report); break;
		}
		const AssetStepResult_E done = Report.Results[Plan.Steps[index].Origin];
		const bool bMovesOrTrashes =
			steps[index].Kind == EAssetOpStep::Move || steps[index].Kind == EAssetOpStep::Trash;
		// A step that gives the op back stale is Skipped, and is not tried again.
		if (result.Error != EVcsError::None && !bMovesOrTrashes && !Report.bLeftUnfinished
			&& done == AssetStepResult_E::NotRun && watch.OnFailure(index) == VcsFailure_E::TryAgain)
		{
			continue;
		}
		if (watch.GetStop() != WatchStop_E::No)
		{
			return stopForVcs();
		}
		if (result.Error != EVcsError::None)
		{
			for (size_t step = index; step < end; ++step)
			{
				NameByMountPath(result.Message, Plan.Steps[step].From, steps[step].Path);
				NameByMountPath(result.Message, Plan.Steps[step].To, steps[step].ToPath);
			}
			if (bReplay && Plan.bLooked && Report.bChangedDisk)
			{
				// What was missing before this run stays so; what this run has moved has to be looked for as well.
				Plan.bLooked = watch.Finish();
				return Plan.bLooked ? result : stopForVcs();
			}
			if (watch.WasDisturbed() && !Report.bChangedDisk && !Report.bLeftUnfinished)
			{
				matchMetas(true);   // what had moved is at its old place again, but for what a command has taken
			}
			return result;
		}
		if (!bMovesOrTrashes && done != AssetStepResult_E::Skipped)
		{
			watch.After(index);
		}
		index = end;
	}
	if (count == StopAfterStep)
	{
		return StopForTest(Report);
	}
	Report.bChangedDisk = Report.bChangedDisk || !Plan.MadeFolders.empty();
	if (!watch.Finish())
	{
		return stopForVcs();
	}
	Report.WaitedMs = watch.GetWaitedMs();
	if (!watch.GetPutBack().empty())
	{
		log::Info(
			log::Assets, "{} files that the version control system took away while '{}' ran were put back.",
			watch.GetPutBack().size(), Plan.Entry.Op.Verb);
	}
	AddCreated(Plan, Report);

	std::vector<bool> left = Plan.Done;
	left.resize(count, false);
	for (size_t step = 0u; step < count && !bReplay; ++step)
	{
		left[step] = Report.Results[Plan.Steps[step].Origin] == AssetStepResult_E::Skipped;   // it says why
	}
	watch.TrashUntaken(std::move(left));
	listBinned();
	FString error;
	if (bReplay)
	{
		watch.RemoveMadeFolders();
	}
	const bool bDisturbed = bReplay || watch.WasDisturbed();
	if (bDisturbed)
	{
		// What a deletion could not know at its last look.
		for (size_t step = 0u; step < count; ++step)
		{
			if (steps[step].Kind != EAssetOpStep::Trash
				|| Report.Results[Plan.Steps[step].Origin] == AssetStepResult_E::Skipped)
			{
				continue;
			}
			if (std::ranges::binary_search(watch.GetPutAway(), step))
			{
				Skip(
					Report, Plan.Steps[step].Origin, Plan.Entry.Op.Verb, steps[step].Path,
					FString::Format(
						"{}'s stash has it, and it comes back with that", Plan.Steps[step].Provider->GetName()));
			}
			else if (Exists(Plan.Steps[step].From))
			{
				Skip(
					Report, Plan.Steps[step].Origin, Plan.Entry.Op.Verb, steps[step].Path,
					"it is there again after it was deleted");
			}
		}
		matchMetas(false);
	}
	// Where nobody has come between, what the op kept is where its steps have brought it.
	if ((bDisturbed || Report.bStale) && !NoteWhatIsLeft(watch, Plan.Done, false, Report, &error))
	{
		return Failure(std::move(error));
	}
	if (!Journal.End(Plan.Entry.Op.Id, &error))
	{
		// Every step is done; the log then holds a finished op or one whose replay changes nothing.
		log::Warning(
			log::Assets, "The operation journal '{}' could not be closed: {}",
			ToDisplayText(FString::FromPath(Journal.GetPath())), ToDisplayText(error));
	}
	return {};
}


namespace
{
// The files of Steps where the op has them by now.
[[nodiscard]] std::vector<FString> ListFiles (
	const SAssetOp& Op,
	const OpWatch_T& Watch,
	const std::vector<size_t>& Steps)
{
	std::vector<FString> files;
	for (const size_t step : Steps)
	{
		const SAssetOpStep& one = Op.Steps[step];
		files.push_back(Watch.IsDone(step) && !one.ToPath.IsEmpty() ? one.ToPath : one.Path);
	}
	return files;
}
}


/**
 * What an op ends with that has to stop because of its version control system. One that changed nothing, but for a folder that
 * it made, is given up by its caller. One of new metas alone ends here, stale: the lifecycle plans them again from what is
 * there, and nobody has to decide anything about them. bMayWait: it was waited for as long as anybody waits; a start that has less time leaves
 * the op for the next Run.
 */
SVcsResult CAssetWriter::StopForVcs (SPlan& Plan, bool bReplay, bool bMayWait, SAssetWriteReport& Report)
{
	OpWatch_T& watch = *Plan.Watch;
	const IVcsProvider* const provider = watch.GetStoppedBy();
	const FStringView name = provider != nullptr ? provider->GetName() : FStringView("The version control system");
	Report.WaitedMs = watch.GetWaitedMs();
	Report.bChangedDisk = Report.bChangedDisk || watch.MayMissFiles();   // so that the undo folder stays
	Report.bStoppedByVcs = true;
	if (watch.GetStop() == WatchStop_E::Cancelled)
	{
		return Failure("this process ends");   // nobody has said that files are missing: the next one goes on
	}
	VcsStop_D stop;
	stop.Vcs = FString(name);
	stop.LockFile = watch.GetLockFile();
	stop.bChanged = watch.GetStop() == WatchStop_E::Changed;
	if (stop.bChanged)
	{
		watch.AddTakenBack();
		std::vector<size_t> putAway = watch.GetPutAway();
		std::vector<size_t> gone = watch.GetGone();
		watch.AddTakenSources(putAway, gone);
		if (!bReplay && !Report.bChangedDisk && !watch.WasCutShort())
		{
			watch.MatchMetas(Plan.Done, true);   // the first file may have gone back to its place without its meta
		}
		if (watch.WasCutShort())
		{
			return Failure("this process ends");
		}
		Report.PutBack = ListFiles(Plan.Entry.Op, watch, watch.GetPutBack());
		Report.PutAway = ListFiles(Plan.Entry.Op, watch, putAway);
		Report.Gone = ListFiles(Plan.Entry.Op, watch, gone);
		for (const MatchedMeta_D& meta : watch.GetMatched())
		{
			(meta.bBinned ? Report.LoneMetas : Report.PutBack).push_back(meta.Path);
			std::erase(Report.Gone, meta.Path);
		}
		stop.PutBack = Report.PutBack.size();
		stop.PutAway = Report.PutAway.size();
		stop.Gone = Report.Gone.size();
	}
	stop.Done = watch.FindDone();
	// A start says it once, and what it says stands in the panel while the files are on their way: without numbers.
	const FString why =
		bMayWait || stop.bChanged ? DescribeStoppedOp(Plan.Entry.Op, stop) : DescribeHeldOp(Plan.Entry.Op, stop);
	const bool bBegun = bReplay || Report.bChangedDisk;
	Plan.bEnded = bBegun && watch.IsOfNewMetasOnly() && Journal.End(Plan.Entry.Op.Id);
	if (Plan.bEnded)
	{
		Report.bStale = true;
	}
	else if (bBegun && (bMayWait || stop.bChanged))
	{
		Report.bAsksPerson = true;
		FString error;
		if (!Journal.Hold(Plan.Entry.Op.Id, DescribeHeldOp(Plan.Entry.Op, stop), watch.HasLooked(), &error))
		{
			log::Warning(
				log::Assets, "The operation journal '{}' does not say why '{}' stopped: {}",
				ToDisplayText(FString::FromPath(Journal.GetPath())), Plan.Entry.Op.Verb, ToDisplayText(error));
		}
	}
	return Failure(why);
}

void CAssetWriter::HoldAgain (
	const SAssetOp& Op,
	const FString& Reason,
	bool bLooked,
	uint32 LongestWaitMs,
	SAssetWriteReport& OutReport)
{
	SOpJournalContents contents;
	(void)ReadOpJournal(Journal.GetPath(), contents);   // with what that run has done
	OpWatch_T watch(ListWatched(Op), GetUndoFolder(Desc.OwnerRoot, Op.Id), Journal.GetPath(), Desc.bEndsWaits);
	watch.FindLost(contents.Done, LongestWaitMs);
	OutReport.bAsksPerson = true;
	if (watch.WasCutShort())
	{
		return;   // the journal keeps the reason that it has
	}
	if (Reason.IsEmpty() && watch.GetPutAway().empty())
	{
		return;   // taken out again meanwhile
	}
	VcsStop_D stop;
	stop.Reason = Reason;
	stop.bChanged = Reason.IsEmpty();
	stop.Done = watch.FindDone();
	stop.PutAway = watch.GetPutAway().size();
	stop.Gone = watch.GetGone().size();
	if (stop.PutAway != 0u)
	{
		stop.Vcs = FString(watch.GetProvider(watch.GetPutAway().front())->GetName());
	}
	OutReport.WhyUnfinished = DescribeStoppedOp(Op, stop);
	FString error;
	OutReport.bAsksPerson = Journal.Hold(Op.Id, DescribeHeldOp(Op, stop), bLooked, &error);
	if (!OutReport.bAsksPerson)
	{
		log::Warning(
			log::Assets, "The operation journal '{}' does not say why '{}' stopped: {}",
			ToDisplayText(FString::FromPath(Journal.GetPath())), Op.Verb, ToDisplayText(error));
	}
}

std::vector<WatchedStep_D> CAssetWriter::ListWatched (const SAssetOp& Op) const
{
	std::vector<WatchedStep_D> watched;
	for (const SAssetOpStep& step : Op.Steps)
	{
		WatchedStep_D one { &step };
		IVcsProvider* toProvider = nullptr;
		const bool bResolved = step.Kind == EAssetOpStep::Move
				? Resolve(step.Path, one.From, one.Provider) && Resolve(step.ToPath, one.To, toProvider)
			: step.Kind == EAssetOpStep::WriteFile || step.Kind == EAssetOpStep::Trash
				? Resolve(step.Path, one.From, one.Provider)
			: step.Kind == EAssetOpStep::CopyFile ? Resolve(step.ToPath, one.To, one.Provider)
			: false;
		one.Provider = bResolved ? one.Provider : nullptr;
		if (FString key; step.Kind == EAssetOpStep::CopyFile && !ResolveCopySource(step, one.From, key))
		{
			one.From.clear();
		}
		watched.push_back(std::move(one));
	}
	return watched;
}

/**
 * A command of the VCS that takes the original leaves the temporary file alone, whose name every project's .gitignore has: it is
 * the last one of the file then. Behind a stash it is not, and comes back with that.
 */
FString CAssetWriter::TakeWholeCopy (
	OpWatch_T& Watch,
	const SAssetOp& Op,
	size_t Step,
	bool& bOutPlaced,
	bool bMayPlace) const
{
	const SAssetOpStep& step = Op.Steps[Step];
	std::filesystem::path to;
	IVcsProvider* provider = nullptr;
	if (step.Kind != EAssetOpStep::CopyFile || !Resolve(step.ToPath, to, provider))
	{
		return {};
	}
	const std::filesystem::path temp = GetCopyTempPath(to, Op.Id, Step);
	if (!Exists(temp))
	{
		return {};
	}
	const std::optional<hash::SContentHash> copied = HashFileStable(temp);
	std::filesystem::path from;
	FString source;
	const bool bHasSource = ResolveCopySource(step, from, source);
	if ((copied.has_value() && *copied != step.Hash) || HashFileStable(to) == step.Hash
		|| (bHasSource && HashFileStable(from) == step.Hash))
	{
		return {};   // half of it, or not the only one
	}
	const auto explain = [&] (FStringView Why)
	{
		return FString::Format(
			"'{}' may be all that is left of {}, and cannot be kept: {}", ToDisplayText(FString::FromPath(temp)),
			DescribeSource(step), ToDisplayText(Why));
	};
	if (!copied.has_value())
	{
		return explain(DescribeUnreadable(temp));
	}
	if (IVcsProvider* const known = bHasSource && !IsKeptFile(step.Path) ? FindProvider(source) : nullptr;
		known != nullptr && Watch.IsPutAway(*known, from, temp))
	{
		return {};
	}
	if (Watch.WasCutShort())
	{
		return "this process ends";
	}
	FString error;
	if (bMayPlace && !ExistsInAnySpelling(to, IsCaseSensitive(step.ToPath)))
	{
		// There it is a file that the next command may take, and under this name none did.
		Watch.NameBeforeItsPlace(Step, temp);
		bOutPlaced = platform::MoveFileNoReplace(temp, to, &error);
	}
	return bOutPlaced || KeepWholeCopy(Op, Step, temp, &error) ? FString() : explain(error);
}

// Under the second name of the copy, where the step that goes on with it finds it, and whoever ends the op tells of it.
bool CAssetWriter::KeepWholeCopy (
	const SAssetOp& Op,
	size_t Step,
	const std::filesystem::path& Copy,
	FString* OutError) const
{
	const std::filesystem::path folder = GetUndoFolder(Desc.OwnerRoot, Op.Id);
	const std::filesystem::path second = GetSecondNamePath(folder, Step);
	std::filesystem::path name = second;
	for (uint32 number = 1u; Exists(name); ++number)
	{
		if (HashFileStable(name) == Op.Steps[Step].Hash)
		{
			return platform::RemoveFile(Copy, OutError);
		}
		name = second;
		name += FString::Format(".{}", number).ToPath();
	}
	if (!platform::MakeFolder(folder, OutError))
	{
		return false;
	}
	// The project's folders may be on several volumes.
	return platform::MoveFileNoReplace(Copy, name, OutError)
		|| (platform::LinkOrCopyFile(Copy, name, OutError) && platform::RemoveFile(Copy, OutError));
}

FString CAssetWriter::TakeWholeCopies (OpWatch_T& Watch, const SAssetOp& Op, std::vector<bool>& InOutDone, bool bLast)
{
	for (size_t step = 0u; step < Op.Steps.size(); ++step)
	{
		bool bPlaced = false;
		if (FString why = TakeWholeCopy(Watch, Op, step, bPlaced); !why.IsEmpty())
		{
			return why;
		}
		if (bPlaced)
		{
			InOutDone.resize(Op.Steps.size(), false);
			InOutDone[step] = true;
			(void)Journal.Note(Op.Id, step, true);   // without it a later start only knows less of the op
		}
		std::filesystem::path to;
		if (IVcsProvider* provider = nullptr;
			bLast && !bPlaced && Op.Steps[step].Kind == EAssetOpStep::CopyFile
			&& Resolve(Op.Steps[step].ToPath, to, provider))
		{
			platform::RemoveFile(GetCopyTempPath(to, Op.Id, step));   // at once: the original was there a moment ago
		}
	}
	return {};
}

FString CAssetWriter::KeepWholeCopies (const SAssetOp& Op) const
{
	std::optional<OpWatch_T> watch;
	for (size_t step = 0u; step < Op.Steps.size(); ++step)
	{
		std::filesystem::path to;
		IVcsProvider* provider = nullptr;
		if (Op.Steps[step].Kind != EAssetOpStep::CopyFile || !Resolve(Op.Steps[step].ToPath, to, provider)
			|| !Exists(GetCopyTempPath(to, Op.Id, step)))
		{
			continue;
		}
		if (!watch.has_value())
		{
			watch.emplace(
				ListWatched(Op), GetUndoFolder(Desc.OwnerRoot, Op.Id), std::filesystem::path(), Desc.bEndsWaits);
		}
		bool bPlaced = false;
		if (FString why = TakeWholeCopy(*watch, Op, step, bPlaced, false); !why.IsEmpty())
		{
			return why;
		}
		platform::RemoveFile(GetCopyTempPath(to, Op.Id, step));
	}
	return {};
}

// Not empty: why the op in the journal cannot end yet.
FString CAssetWriter::PutBackAtEnd (SOpJournalContents& Contents, SAssetWriteReport& OutReport)
{
	const SAssetOp& op = Contents.Unfinished->Op;
	OpWatch_T watch(ListWatched(op), GetUndoFolder(Desc.OwnerRoot, op.Id), Journal.GetPath(), Desc.bEndsWaits);
	// First of all, or the meta of such a copy would be taken for one without its asset.
	FString why = TakeWholeCopies(watch, op, Contents.Done);
	// What was looked for was all there or with the VCS, and what is missing since somebody has taken away.
	why = why.IsEmpty() ? watch.PutBackAtEnd(Contents.Done, Contents.bLooked) : std::move(why);
	// That may have waited for a command, which has taken an original since.
	why = why.IsEmpty() ? TakeWholeCopies(watch, op, Contents.Done, true) : std::move(why);
	why = why.IsEmpty() ? watch.PutBackUntrashed(Contents.Done, true) : std::move(why);
	if (why.IsEmpty())
	{
		watch.MatchMetas(Contents.Done, true);
		watch.CountApart();
	}
	if (FString error; why.IsEmpty() && !NoteWhatIsLeft(watch, Contents.Done, false, OutReport, &error))
	{
		why = std::move(error);
	}
	OutReport.Binned = ListFiles(op, watch, watch.GetBinned());
	OutReport.Apart = watch.GetApart();
	OutReport.Joined = ListFiles(op, watch, watch.GetJoined());
	OutReport.WaitedMs = watch.GetWaitedMs();
	OutReport.PutBack = ListFiles(op, watch, watch.GetPutBack());
	for (const MatchedMeta_D& meta : watch.GetMatched())
	{
		(meta.bBinned ? OutReport.LoneMetas : OutReport.PutBack).push_back(meta.Path);
	}
	OutReport.PutAway = ListFiles(op, watch, watch.GetPutAway());
	OutReport.Gone = ListFiles(op, watch, watch.GetGone());
	std::erase_if(
		OutReport.PutBack,
		[&OutReport] (const FString& File) { return std::ranges::contains(OutReport.LoneMetas, File); });
	std::erase_if(
		OutReport.Gone, [&OutReport] (const FString& File) { return std::ranges::contains(OutReport.PutBack, File); });
	return why;
}

bool CAssetWriter::NoteWhatIsLeft (
	OpWatch_T& Watch,
	const std::vector<bool>& Done,
	bool bMayGo,
	SAssetWriteReport& OutReport,
	FString* OutError) const
{
	return std::ranges::all_of(Watch.FindOnlyCopies(Done, bMayGo), [&] (const auto& Left)
	{
		// What another folder says of its files was found out about another op.
		const auto& [folder, files] = Left;
		for (const OnlyCopy_D& file : files)
		{
			if (!file.bThere)
			{
				OutReport.Kept.push_back({
					file.Path, FString::FromPath(file.File.lexically_relative(Desc.OwnerRoot), EPathStyle::Generic),
					file.bNewer, file.bCopied
				});
			}
		}
		return !HasFolder(folder)
			|| NoteOnlyCopies(Desc.OwnerRoot, folder, files, folder != Watch.GetUndoFolder(), OutError);
	});
}

void CAssetWriter::NoteOfGivenUp (const SAssetOp& Op, SAssetWriteReport& OutReport) const
{
	const std::filesystem::path folder = GetUndoFolder(Desc.OwnerRoot, Op.Id);
	if (!HasFolder(folder))
	{
		return;
	}
	OpWatch_T watch(ListWatched(Op), folder, std::filesystem::path(), Desc.bEndsWaits);
	if (FString error; !NoteWhatIsLeft(watch, {}, watch.IsVcsAtWork(), OutReport, &error))
	{
		log::Warning(
			log::Assets, "'{}' cannot say which files are nowhere else: {}", ToDisplayText(FString::FromPath(folder)),
			ToDisplayText(error));
	}
}

void CAssetWriter::CountRest (const SAssetOp& Op, SAssetWriteReport& OutReport) const
{
	AssetOpRest_D& rest = OutReport.Rest;
	rest = AssetOpRest_D();
	const FStringSetIgnoreCase putAway(OutReport.PutAway.begin(), OutReport.PutAway.end());
	FStringSetIgnoreCase moved;   // by their new names: one that is written afterwards is no second file
	const auto isMetaOfMissing = [this] (const FString& Path)
	{
		const std::optional<FStringView> source = GetMetaSource(Path);
		std::filesystem::path file;
		IVcsProvider* provider = nullptr;
		return source.has_value() && Resolve(*source, file, provider) && !Exists(file);
	};
	for (size_t index = 0u; index < Op.Steps.size() && index < OutReport.Results.size(); ++index)
	{
		const SAssetOpStep& step = Op.Steps[index];
		const bool bLeft = OutReport.Results[index] == AssetStepResult_E::NotRun
			|| OutReport.Results[index] == AssetStepResult_E::Skipped;
		const bool bMove = step.Kind == EAssetOpStep::Move;
		const FString& target = bMove ? step.ToPath : GetWriteTarget(step);
		std::filesystem::path path;
		std::filesystem::path from;
		IVcsProvider* provider = nullptr;
		if (step.Kind == EAssetOpStep::MakeFolder || step.Kind == EAssetOpStep::RemoveEmptyFolder
			|| !Resolve(target, path, provider) || (bMove && !Resolve(step.Path, from, provider)))
		{
			continue;
		}
		const bool bThere = Exists(path);
		if (step.Kind == EAssetOpStep::Trash)
		{
			rest.NotDeleted += bLeft && bThere ? 1u : 0u;
			continue;
		}
		if (bMove)
		{
			moved.insert(target);
		}
		else if (!bThere && (moved.contains(target) || isMetaOfMissing(target)))
		{
			continue;
		}
		const bool bCaseOnly = bMove && IsCaseOnly(step.Path, step.ToPath);
		const bool bAtOldPlace = bMove && !bCaseOnly && Exists(from);
		if (!bThere && !bAtOldPlace)
		{
			++(putAway.contains(target) || putAway.contains(step.Path) ? rest.InStash : rest.Missing);
		}
		else if (bMove)
		{
			rest.AtBoth += bThere && bAtOldPlace ? 1u : 0u;
			rest.NotMoved += !bThere || (bCaseOnly && bLeft) ? 1u : 0u;
		}
		else if (bLeft
			&& !(
				step.Kind == EAssetOpStep::WriteFile
					? HoldsBytes(path, step.Bytes)
					: HashFileStable(path) == step.Hash))
		{
			++rest.NotWritten;
		}
	}
}

// On a replay that finds a file at both ends of the Move Index: whether the one at its target is the op's, moved and perhaps
// written by a later step already, and the other one is not.
bool CAssetWriter::IsMoveDone (SPlan& Plan, size_t Index)
{
	const SAssetOpStep& step = Plan.Entry.Op.Steps[Index];
	const std::filesystem::path& to = Plan.Steps[Index].To;
	if (Plan.Hashes.Compare(Plan.Steps[Index].From, step.Hash) != FileContent_E::Other)
	{
		return false;
	}
	const auto written = Plan.Written.find(step.ToPath);
	return Plan.Hashes.Compare(to, step.Hash) == FileContent_E::Same
		|| (written != Plan.Written.end()
			&& Plan.Hashes.Compare(to, Plan.Entry.Op.Steps[written->second].Hash) == FileContent_E::Same);
}

/**
 * Why the meta that the Trash Index takes away has to stay, though it is as it was: another one was to take its identity over,
 * and that write was left out, so that nobody would have the GUID any more. Empty: it may go. The op alone says who takes over,
 * and the file whether it has done so by now.
 */
FString CAssetWriter::GetUntakenReason (const SPlan& Plan, size_t Index, const SAssetWriteReport& Report)
{
	const std::vector<SAssetOpStep>& steps = Plan.Entry.Op.Steps;
	if (!GetMetaSource(steps[Index].Path).has_value())
	{
		return {};
	}
	SGuid guid;
	const auto takes = [&guid] (std::span<const uint8> Text)
	{
		SMetaParseResult parsed;
		ParseMeta(FStringView(reinterpret_cast<const char*>(Text.data()), static_cast<uint32>(Text.size())), parsed);
		return parsed.Meta.Guid == guid || std::ranges::find(parsed.Meta.Aliases, guid) != parsed.Meta.Aliases.end();
	};
	for (size_t at = 0u; at < steps.size(); ++at)
	{
		const SAssetOpStep& write = steps[at];
		const SPlan::SStep& planned = Plan.Steps[at];
		if (!IsWrite(write.Kind) || !GetMetaSource(GetWriteTarget(write)).has_value()
			|| Report.Results[planned.Origin] != AssetStepResult_E::Skipped)
		{
			continue;
		}
		if (!guid.IsValid())
		{
			SMetaParseResult going;
			ParseMeta(platform::ReadFileText(Plan.Steps[Index].From).value_or(FString()), going);
			guid = going.Meta.Guid;
			if (!guid.IsValid())
			{
				return {};
			}
		}
		const bool bCopy = write.Kind == EAssetOpStep::CopyFile;
		const std::vector<uint8> bytes =
			bCopy ? platform::ReadFileBytes(planned.From).value_or(std::vector<uint8>()) : write.Bytes;
		// Whose identity it had is not known of a source that is gone or was written into: it may be this one.
		const bool bLost = bCopy && hash::HashContent(bytes) != write.Hash;
		if ((bLost || takes(bytes))
			&& !takes(platform::ReadFileBytes(bCopy ? planned.To : planned.From).value_or(std::vector<uint8>())))
		{
			return FString::Format("'{}' did not take its identity over", ToDisplayText(GetWriteTarget(write)));
		}
	}
	return {};
}

// Steps [Begin, End) are all Moves or all Trashes.
SVcsResult CAssetWriter::ExecuteMovesOrTrashes (
	SPlan& Plan,
	size_t Begin,
	size_t End,
	bool bReplay,
	SAssetWriteReport& Report)
{
	const std::vector<SAssetOpStep>& steps = Plan.Entry.Op.Steps;
	const FString& verb = Plan.Entry.Op.Verb;
	const bool bMoves = steps[Begin].Kind == EAssetOpStep::Move;

	std::vector<FString> reasons(End - Begin);   // not empty: the step's file stays where it is
	std::vector<size_t> waiting;
	TStringMapIgnoreCase<size_t> byPath;   // of those that wait or stay
	for (size_t at = Begin; at < End; ++at)
	{
		const SAssetOpStep& step = steps[at];
		const SPlan::SStep& planned = Plan.Steps[at];
		AssetStepResult_E& result = Report.Results[planned.Origin];
		if (bMoves)
		{
			// Stat says it, except for a case-only rename, whose old spelling still opens: a listing for such a Move only, so
			// that a folder move of N assets does not list its folder N times.
			const bool bCaseOnly = IsCaseOnly(step.Path, step.ToPath);
			const bool bFromThere = bCaseOnly ? IsSpelledOnDisk(planned.From) : Exists(planned.From);
			// On a replay the file at the target is the one that moved before the crash. On a first run it was at its old place
			// a moment ago, so somebody took it away since and made or moved another one there.
			if (!bFromThere && (bReplay || bCaseOnly) && (bCaseOnly ? IsSpelledOnDisk(planned.To) : Exists(planned.To)))
			{
				result = AssetStepResult_E::AlreadySo;
				++Report.StepsSkipped;
				continue;
			}
			if (!bFromThere && !Exists(planned.From))
			{
				if (bReplay)
				{
					Skip(Report, planned.Origin, verb, step.Path, "it is gone");
					continue;
				}
				reasons[at - Begin] = "it is gone";
			}
			else
			{
				const std::optional<platform::SFileStat> from = platform::Stat(planned.From);
				const std::optional<platform::SFileStat> to = platform::Stat(planned.To);
				const bool bTaken =
					step.Path != step.ToPath && from.has_value() && to.has_value() && !(from->Identity == to->Identity);
				if (bTaken && bReplay && step.Hash.IsValid() && IsMoveDone(Plan, at))
				{
					// The file went before the crash, and somebody has made a new one under its old name since.
					result = AssetStepResult_E::AlreadySo;
					++Report.StepsSkipped;
					continue;
				}
				if (bTaken)
				{
					reasons[at - Begin] = FString::Format("another file is at '{}' now", ToDisplayText(step.ToPath));
				}
				else if (!to.has_value() && IsBelowAFile(planned.To))
				{
					reasons[at - Begin] =
						FString::Format("a file has the name of the folder of '{}' now", ToDisplayText(step.ToPath));
				}
			}
		}
		else if (!Exists(planned.From))
		{
			result = AssetStepResult_E::AlreadySo;
			++Report.StepsSkipped;
			continue;
		}
		if (reasons[at - Begin].IsEmpty() && step.Hash.IsValid())
		{
			const FileContent_E held = Plan.Hashes.Compare(planned.From, step.Hash);
			if (held == FileContent_E::Unreadable)
			{
				return MakeUnreadableSource(step, planned.From);
			}
			reasons[at - Begin] =
				held == FileContent_E::Same ? FString() : FString("it was saved since the operation was planned");
		}
		if (reasons[at - Begin].IsEmpty() && !bMoves)
		{
			reasons[at - Begin] = GetUntakenReason(Plan, at, Report);
		}
		waiting.push_back(at);
		byPath.emplace(step.Path, at);
	}

	// An asset and its meta stay together: half a pair, moved or trashed, would leave the other half without its asset.
	for (const size_t at : waiting)
	{
		const auto pair = byPath.find(GetPairPath(steps[at].Path));
		if (reasons[at - Begin].IsEmpty() && pair != byPath.end() && !reasons[pair->second - Begin].IsEmpty())
		{
			reasons[at - Begin] = FString::Format("it stays with '{}'", ToDisplayText(pair->first));
		}
	}

	std::vector<SProviderBatch<SVcsMove>> moves;
	std::vector<SProviderBatch<FString>> trashes;
	std::vector<SProviderBatch<size_t>> batchSteps;   // of the one or the other
	std::vector<size_t> pending;
	for (const size_t at : waiting)
	{
		const SPlan::SStep& planned = Plan.Steps[at];
		if (const FString& reason = reasons[at - Begin]; !reason.IsEmpty())
		{
			Skip(Report, planned.Origin, verb, steps[at].Path, reason);
			Plan.Watch->Forget(at);
			if (!bReplay && !Report.bChangedDisk)
			{
				return FailStale(Report);   // before the first change: the whole op is given back
			}
			continue;
		}
		if (bMoves)
		{
			AddToBatch(
				moves, planned.Provider, SVcsMove { FString::FromPath(planned.From), FString::FromPath(planned.To) });
		}
		else
		{
			AddToBatch(trashes, planned.Provider, FString::FromPath(planned.From));
		}
		AddToBatch(batchSteps, planned.Provider, at);
		pending.push_back(at);
	}

	SVcsResult refusal;
	for (size_t batch = 0u; batch < batchSteps.size() && refusal.Error == EVcsError::None; ++batch)
	{
		BatchWatch_T watch(*Plan.Watch, batchSteps[batch].Items);
		IVcsProvider& provider = *batchSteps[batch].Provider;
		refusal = bMoves
			? provider.MoveWatched(moves[batch].Items, watch)
			: provider.DeleteWatched(trashes[batch].Items, watch);
	}
	// Of a deletion, a file that is gone and that this op has not deleted: a command has taken it, and nobody refused anything.
	const bool bTaken = !bMoves
		&& std::ranges::any_of(
			pending, [&Plan] (size_t At) { return !Plan.Watch->IsDone(At) && !Exists(Plan.Steps[At].From); });
	if (refusal.Error != EVcsError::None && Plan.Watch->GetStop() == WatchStop_E::No
		&& (Plan.Watch->HasGoneBack() || bTaken))
	{
		(void)Plan.Watch->Finish();   // a command may take a file on its way back as well: then it has stopped now
	}
	const bool bStopped = Plan.Watch->GetStop() != WatchStop_E::No;
	for (const size_t at : pending)
	{
		// After a refusal the disk says which of them went all the same; but not once the VCS takes files away too.
		const std::filesystem::path& from = Plan.Steps[at].From;
		if (bStopped
			? Plan.Watch->IsDone(at)
			: refusal.Error == EVcsError::None || !(bMoves ? IsSpelledOnDisk(from) : Exists(from)))
		{
			Report.Results[Plan.Steps[at].Origin] = AssetStepResult_E::Ran;
			Report.bChangedDisk = true;
			++Report.StepsRun;
		}
	}

	Report.bRefusedByVcs = Report.bRefusedByVcs || (refusal.Error != EVcsError::None && !bStopped);
	return refusal;
}

// Counts the step Index as run, whose write to Target went through (bWritten) or did not and has its bytes there all the same:
// a file may have taken its place and not be flushed, and somebody may have saved the same bytes. The disk has changed then,
// so the op stays in the journal and is not given up.
void CAssetWriter::SetRanIfThere (
	SPlan& Plan,
	size_t Index,
	bool bWritten,
	const std::filesystem::path& Target,
	SAssetWriteReport& Report)
{
	if (bWritten || Plan.Hashes.Compare(Target, Plan.Entry.Op.Steps[Index].Hash) == FileContent_E::Same)
	{
		Report.Results[Plan.Steps[Index].Origin] = AssetStepResult_E::Ran;
		Report.bChangedDisk = true;
		++Report.StepsRun;
	}
}

// Whether a Move of the op was to bring the file that is to be at Path, and has left it where it was.
bool CAssetWriter::IsLeftByItsMove (const SPlan& Plan, const FString& Path, const SAssetWriteReport& Report)
{
	const auto moved = Plan.MovedBy.find(Path);
	return moved != Plan.MovedBy.end()
		&& Report.Results[Plan.Steps[moved->second].Origin] == AssetStepResult_E::Skipped;
}

// The precondition is checked right before the write, on the first run and on a replay; a create cannot replace a file that
// lands in between; no write makes a folder.
SVcsResult CAssetWriter::ExecuteWrite (SPlan& Plan, size_t Index, bool bReplay, SAssetWriteReport& Report)
{
	const SAssetOpStep& step = Plan.Entry.Op.Steps[Index];
	const SPlan::SStep& planned = Plan.Steps[Index];
	if (HoldsBytes(planned.From, step.Bytes))
	{
		Report.Results[planned.Origin] = AssetStepResult_E::AlreadySo;
		++Report.StepsSkipped;
		return {};
	}
	std::optional<std::filesystem::path> source;
	if (const std::optional<FStringView> sourcePath = GetMetaSource(step.Path);
		sourcePath.has_value() && !Plan.Written.contains(*sourcePath))
	{
		std::filesystem::path absolute;
		IVcsProvider* provider = nullptr;
		if (Resolve(*sourcePath, absolute, provider))
		{
			source = std::move(absolute);
		}
	}
	FString reason;
	platform::SFileStat replaced;
	if (bReplay && IsLeftByItsMove(Plan, step.Path, Report) && !Exists(planned.From))
	{
		// The Move has named the file already, and why it did not come.
		Report.Results[planned.Origin] = AssetStepResult_E::Skipped;
		++Report.StepsSkipped;
		return {};
	}
	if (step.Prior == EAssetOpPrior::Unchecked && IsLeftByItsMove(Plan, step.Path, Report) && Exists(planned.From))
	{
		// The log does not say what was to be written over, but the op does: the file that this Move did not bring.
		reason = "another file is there now";
	}
	else if (step.Prior == EAssetOpPrior::Holds)
	{
		const FileContent_E prior = Plan.Hashes.Compare(planned.From, step.PriorHash, &replaced);
		if (prior == FileContent_E::Unreadable)
		{
			return MakeUnreadableTarget(step, planned.From);
		}
		reason = prior == FileContent_E::Same ? FString() : FString(kSavedSince);
	}
	else
	{
		reason = GetStaleReason(step, planned.From, source);
	}
	if (reason.IsEmpty() && !HasFolder(planned.From.parent_path()))
	{
		reason = "its folder is gone";
	}
	FString error;
	bool bWritten = false;
	if (reason.IsEmpty() && step.Prior == EAssetOpPrior::Absent)
	{
		bool bExists = false;
		bWritten = platform::WriteFileNew(planned.From, step.Bytes, &error, &bExists);
		reason = bExists ? FString("another file arrived there while it was written") : FString();
	}
	else if (reason.IsEmpty() && step.Prior == EAssetOpPrior::Holds)
	{
		// Whoever holds the file is waited for, and may be saving it.
		bool bChanged = false;
		bWritten = platform::WriteFileIfUnchanged(planned.From, step.Bytes, replaced, &error, &bChanged);
		if (bChanged && HoldsBytes(planned.From, step.Bytes))
		{
			Report.Results[planned.Origin] = AssetStepResult_E::AlreadySo;
			++Report.StepsSkipped;
			return {};
		}
		reason = bChanged ? FString(kSavedSince) : FString();
	}
	else if (reason.IsEmpty())
	{
		bWritten = platform::WriteFileAtomic(planned.From, step.Bytes, false, &error);
	}
	if (!reason.IsEmpty())
	{
		// The file that the op makes comes all the same: its bytes may be nowhere else. But it is the asset now that this meta
		// names, and not the one that was planned.
		if (const std::optional<FStringView> own = GetMetaSource(step.Path);
			step.Prior == EAssetOpPrior::Absent && own.has_value() && Plan.Written.contains(*own)
			&& Exists(planned.From))
		{
			reason += FString::Format(", and '{}' takes its identity", ToDisplayText(*own));
		}
		Skip(Report, planned.Origin, Plan.Entry.Op.Verb, step.Path, reason);
		return !bReplay && !Report.bChangedDisk ? FailStale(Report) : SVcsResult();
	}
	SetRanIfThere(Plan, Index, bWritten, planned.From, Report);
	return bWritten
		? SVcsResult()
		: Failure(FString::Format("cannot write '{}': {}", ToDisplayText(step.Path), ToDisplayText(error)));
}

/**
 * A copy goes to a temporary file first, and only the whole of it, with the bytes the op was planned with, takes the target's
 * place. A target that has them already is done on a replay, and may be added; on the first run it is somebody else's file.
 */
SVcsResult CAssetWriter::ExecuteCopy (SPlan& Plan, size_t Index, bool bReplay, SAssetWriteReport& Report)
{
	const SAssetOpStep& step = Plan.Entry.Op.Steps[Index];
	const SPlan::SStep& planned = Plan.Steps[Index];
	const std::filesystem::path temp = GetCopyTempPath(planned.To, Plan.Entry.Op.Id, Index);
	const auto unreadable = [&]
	{
		return Failure(
			FString::Format("cannot copy to '{}': {}", ToDisplayText(step.ToPath), DescribeUnreadable(planned.To)));
	};

	// Of an earlier run or of the try before this one: a command may have taken the original since the first look.
	bool bPlaced = false;
	if (FString why = TakeWholeCopy(*Plan.Watch, Plan.Entry.Op, Index, bPlaced); !why.IsEmpty())
	{
		return Failure(std::move(why));
	}
	if (bPlaced)
	{
		SetRanIfThere(Plan, Index, true, planned.To, Report);
		return {};
	}

	if (bReplay)
	{
		const FileContent_E held = Plan.Hashes.Compare(planned.To, step.Hash);
		if (held == FileContent_E::Unreadable)
		{
			return unreadable();
		}
		// One that the log has as done is this copy, also when somebody has saved it since, unless what it replaced is back.
		const bool bSaved = held == FileContent_E::Other && Index < Plan.Done.size() && Plan.Done[Index]
			&& !(step.Prior == EAssetOpPrior::Holds
				&& Plan.Hashes.Compare(planned.To, step.PriorHash) == FileContent_E::Same);
		if (held == FileContent_E::Same || bSaved)
		{
			platform::RemoveFile(temp);
			Report.Results[planned.Origin] = AssetStepResult_E::AlreadySo;
			++Report.StepsSkipped;
			return {};
		}
		if (IsLeftByItsMove(Plan, step.ToPath, Report) && !Exists(planned.To))
		{
			platform::RemoveFile(temp);
			Report.Results[planned.Origin] = AssetStepResult_E::Skipped;
			++Report.StepsSkipped;
			TrashMetaOfSkippedCopy(Plan, Index, Report);
			return {};
		}
	}

	FString reason;
	platform::SFileStat replaced;
	const bool bReplace = step.Prior == EAssetOpPrior::Holds;
	if (bReplace)
	{
		const FileContent_E prior = Plan.Hashes.Compare(planned.To, step.PriorHash, &replaced);
		if (prior == FileContent_E::Unreadable)
		{
			return unreadable();
		}
		reason = prior == FileContent_E::Same ? FString() : FString(kSavedSince);
	}
	else if (ExistsInAnySpelling(planned.To, IsCaseSensitive(step.ToPath)))
	{
		reason = "another file is there now";
	}
	else if (!HasFolder(planned.To.parent_path()))
	{
		reason = "its folder is gone";
	}

	if (reason.IsEmpty())
	{
		if (Index == StopInCopy)
		{
			std::vector<uint8> bytes = platform::ReadFileBytes(planned.From).value_or(std::vector<uint8>());
			bytes.resize(bStopsWhole ? bytes.size() : bytes.size() / 2u);
			platform::WriteFileBytes(temp, bytes);
			return StopForTest(Report);
		}
		FString error;
		platform::CopyFileResult_E copied =
			platform::CopyFileNew(planned.From, planned.To, temp, step.Hash, bReplace ? &replaced : nullptr, &error);
		if (bReplay && bReplace && copied == platform::CopyFileResult_E::SourceChanged)
		{
			// An earlier run had made it, and a command has put back what it had replaced: the copy has its second name yet.
			const std::filesystem::path name =
				GetSecondNamePath(GetUndoFolder(Desc.OwnerRoot, Plan.Entry.Op.Id), Index);
			if (const std::optional<hash::SContentHash> made = HashFileStable(name); made.has_value())
			{
				copied = platform::CopyFileNew(name, planned.To, temp, *made, &replaced, &error);
			}
		}
		switch (copied)
		{
			case platform::CopyFileResult_E::Copied: SetRanIfThere(Plan, Index, true, planned.To, Report); return {};
			case platform::CopyFileResult_E::SourceChanged:
				reason =
					FString::Format("{}, which was to be copied, is gone or was saved since", DescribeSource(step));
				break;
			case platform::CopyFileResult_E::TargetChanged:
				reason = "another file arrived there while it was copied";
				break;
			case platform::CopyFileResult_E::Failed:
				SetRanIfThere(Plan, Index, false, planned.To, Report);
				return Failure(FString::Format(
					"cannot copy {} to '{}': {}", DescribeSource(step), ToDisplayText(step.ToPath),
					ToDisplayText(error)));
		}
		if (FString why = TakeWholeCopy(*Plan.Watch, Plan.Entry.Op, Index, bPlaced); !why.IsEmpty())
		{
			return Failure(std::move(why));
		}
		if (bPlaced)
		{
			SetRanIfThere(Plan, Index, true, planned.To, Report);
			return {};
		}
	}
	platform::RemoveFile(temp);
	Skip(Report, planned.Origin, Plan.Entry.Op.Verb, step.ToPath, reason);
	if (!bReplay && !Report.bChangedDisk)
	{
		return FailStale(Report);
	}
	TrashMetaOfSkippedCopy(Plan, Index, Report);
	return {};
}

// The meta that the op made for a file which did not come would pair with whatever is there instead, or with nothing.
void CAssetWriter::TrashMetaOfSkippedCopy (SPlan& Plan, size_t Index, SAssetWriteReport& Report)
{
	const auto found = Plan.Written.find(GetMetaPath(Plan.Entry.Op.Steps[Index].ToPath));
	if (found == Plan.Written.end())
	{
		return;
	}
	const SAssetOpStep& meta = Plan.Entry.Op.Steps[found->second];
	const SPlan::SStep& planned = Plan.Steps[found->second];
	const FString& metaPath = GetWriteTarget(meta);
	const std::filesystem::path& absolute = meta.Kind == EAssetOpStep::CopyFile ? planned.To : planned.From;
	if (meta.Prior != EAssetOpPrior::Absent || Plan.Hashes.Compare(absolute, meta.Hash) != FileContent_E::Same)
	{
		return;
	}
	Report.Changed.push_back(metaPath);
	const FString file = FString::FromPath(absolute);
	const SVcsResult result = planned.Provider->Delete({ &file, 1u });
	if (result.Error != EVcsError::None)
	{
		Report.Whys.push_back(FString::Format(
			"'{}' was made for a file that was not copied, and could not be deleted: {}", ToDisplayText(metaPath),
			result.Message));
		log::Warning(log::Assets, "The operation '{}': {}", Plan.Entry.Op.Verb, Report.Whys.back());
		return;
	}
	Plan.Watch->Forget(found->second);
	Report.Whys.push_back(FString::Format(
		"'{}' was deleted again: the file that it was made for was not copied", ToDisplayText(metaPath)));
	Report.Results[planned.Origin] = AssetStepResult_E::Skipped;
}

SVcsResult CAssetWriter::ExecuteFolder (SPlan& Plan, size_t Index, bool bReplay, SAssetWriteReport& Report)
{
	const SAssetOpStep& step = Plan.Entry.Op.Steps[Index];
	const SPlan::SStep& planned = Plan.Steps[Index];
	AssetStepResult_E& result = Report.Results[planned.Origin];
	FString error;
	if (step.Kind == EAssetOpStep::MakeFolder)
	{
		if (HasFolder(planned.From))
		{
			result = AssetStepResult_E::AlreadySo;
			++Report.StepsSkipped;
			return {};
		}
		const bool bFile = Exists(planned.From);
		// One that it had made goes with the folder around it where nothing else is in that, by `git clean -d` for one.
		const bool bAgain = Plan.bAsked && !Plan.bLooked && Index < Plan.Done.size() && Plan.Done[Index]
			&& Plan.Watch->IsWatched(Index);
		if (bFile || (!bAgain && !HasFolder(planned.From.parent_path())))
		{
			Skip(
				Report, planned.Origin, Plan.Entry.Op.Verb, step.Path,
				bFile ? "a file has the folder's name now" : "the folder above it is gone");
			return !bReplay && !Report.bChangedDisk ? FailStale(Report) : SVcsResult();
		}
		if (!platform::MakeFolder(planned.From, &error))
		{
			return Failure(
				FString::Format("cannot make the folder '{}': {}", ToDisplayText(step.Path), ToDisplayText(error)));
		}
		Plan.MadeFolders.push_back(planned.From);
		result = AssetStepResult_E::Ran;
		++Report.StepsRun;
		return {};
	}
	if (!HasFolder(planned.From))
	{
		result = AssetStepResult_E::AlreadySo;
		++Report.StepsSkipped;
		return {};
	}
	if (platform::RemoveEmptyFolder(planned.From, &error))
	{
		result = AssetStepResult_E::Ran;
		Report.bChangedDisk = true;
		++Report.StepsRun;
		return {};
	}
	if (!error.IsEmpty())
	{
		// An empty folder that somebody has open does no harm, and is nothing to stop for.
		log::Warning(
			log::Assets, "The operation '{}' left the empty folder '{}': {}", Plan.Entry.Op.Verb,
			ToDisplayText(step.Path), ToDisplayText(error));
	}
	result = AssetStepResult_E::Skipped;
	++Report.StepsSkipped;
	return {};
}

/**
 * Tells the providers of the files that the op made. A step left as it was created nothing: neither its file nor the pair
 * added along with it goes to Add (a foreign meta, and an untracked source beside it, are not this op's to add).
 */
void CAssetWriter::AddCreated (const SPlan& Plan, SAssetWriteReport& Report)
{
	const FStringSetIgnoreCase skipped(Report.Changed.begin(), Report.Changed.end());
	std::vector<SProviderBatch<FString>> adds;
	std::vector<SProviderBatch<FString>> mountPaths;
	for (const FString& path : Plan.Entry.AddFiles)
	{
		if (skipped.contains(path) || (skipped.contains(GetPairPath(path)) && !Plan.Written.contains(path)))
		{
			continue;
		}
		std::filesystem::path absolute;
		IVcsProvider* provider = nullptr;
		if (Resolve(path, absolute, provider) && Exists(absolute))
		{
			AddToBatch(adds, provider, FString::FromPath(absolute));
			AddToBatch(mountPaths, provider, path);
		}
	}
	for (size_t batch = 0u; batch < adds.size(); ++batch)
	{
		const SVcsResult result = adds[batch].Provider->Add(adds[batch].Items);
		if (result.Error == EVcsError::None)
		{
			continue;
		}
		const std::vector<FString>& files = mountPaths[batch].Items;
		log::Warning(
			log::Assets, "The operation '{}' is done, but {} did not add '{}'{}: {}", Plan.Entry.Op.Verb,
			adds[batch].Provider->GetName(), ToDisplayText(files.front()),
			files.size() > 1u ? FString::Format(" and {} more", files.size() - 1u) : FString(), result.Message);
		Report.AddRefusal = Report.AddRefusal.IsEmpty() ? result.Message : Report.AddRefusal;
		Report.NotAdded.insert(Report.NotAdded.end(), files.begin(), files.end());
	}
}


SVcsResult CAssetWriter::Run (const SAssetOp& Op)
{
	SAssetWriteReport report;
	return Run(Op, report);
}

SVcsResult CAssetWriter::Run (const SAssetOp& Op, SAssetWriteReport& OutReport)
{
	OutReport = SAssetWriteReport();
	StepsDone.store(0u, std::memory_order_relaxed);   // whoever shows it sees the operation before this one no more
	if (!Desc.bHoldsLock)
	{
		return Failure(FString::Format(
			"this process does not hold the writer lock of '{}', so it writes nothing",
			ToDisplayText(FString::FromPath(Desc.OwnerRoot))));
	}
	// Begin appends, and a reader stops at the first frame it cannot read, so the log must hold nothing by then: an op
	// logged after a torn tail (a crash during an earlier Begin) would be invisible to roll-forward. An unfinished op is
	// finished first; anything else the log holds (a finished op, a torn tail) is emptied; a log that cannot be read or
	// emptied refuses the op.
	{
		FString error;
		SOpJournalContents contents;
		if (!ReadOpJournal(Journal.GetPath(), contents, &error))
		{
			return Failure(ToDisplayText(error));   // it names the journal, and says what to do
		}
		if (contents.Unfinished.has_value())
		{
			SAssetWriteReport rolled;
			if (!FinishByItself(rolled, &error))
			{
				OutReport.WhyUnfinished = error;
				OutReport.bAsksPerson = rolled.bAsksPerson;
				return Failure(FString::Format(
					"{} has to be finished or abandoned first{}: {}", DescribeOp(contents.Unfinished->Op),
					rolled.bAsksPerson ? "" : ", and it cannot be finished now", error));
			}
			StepsDone.store(0u, std::memory_order_relaxed);   // those were the earlier operation's
			const bool bChanged = rolled.bChangedDisk;
			OutReport.Rolled =
				std::make_shared<const RolledOp_D>(RolledOp_D { *contents.Unfinished, std::move(rolled) });
			if (bChanged)
			{
				// Op was planned against the disk the roll-forward has just rewritten (an op of the same ReGuid set, planned
				// narrower from its half-done state, would replace the full remap): its caller plans it again.
				OutReport.bStale = true;
				for (const SAssetOpStep& step : contents.Unfinished->Op.Steps)
				{
					if (step.Kind != EAssetOpStep::CopyFile)
					{
						OutReport.RolledForward.push_back(step.Path);
					}
					if (!step.ToPath.IsEmpty())
					{
						OutReport.RolledForward.push_back(step.ToPath);
					}
				}
				return Failure(FString::Format(
					"the earlier operation '{}' was finished first and changed files '{}' was planned against: it has to be "
					"planned again",
					contents.Unfinished->Op.Verb, Op.Verb));
			}
		}
		if (!contents.bEmpty && !Journal.Clear(&error))
		{
			return Failure(FString::Format(
				"cannot empty the operation journal '{}', so '{}' does not start: {}",
				ToDisplayText(FString::FromPath(Journal.GetPath())), Op.Verb, ToDisplayText(error)));
		}
	}
	if (OnRunForTest)
	{
		TUniqueFunction<void(const SAssetOp&)> onRun = std::move(OnRunForTest);
		onRun(Op);
	}

	SPlan plan;
	SVcsResult result = Prepare(Op, false, plan, OutReport);
	if (result.Error != EVcsError::None || plan.Entry.Op.Steps.empty())
	{
		NoteOfGivenUp(Op, OutReport);
		return result;
	}
	result = CheckOutPlanned(plan, OutReport);
	if (result.Error != EVcsError::None)
	{
		NoteOfGivenUp(Op, OutReport);
		return result;
	}
	// Nothing changed, and the caller is told that the op did not run. A log that keeps it all the same would have the next
	// start run it: then it is one that stopped, for a person to finish or to abandon.
	const auto giveUp = [this, &plan, &OutReport]
	{
		if (FString left = KeepWholeCopies(plan.Entry.Op); !left.IsEmpty())
		{
			OutReport.bLeftUnfinished = true;   // the journal knows where the file is, and nobody else would
			OutReport.WhyUnfinished = std::move(left);
			return;
		}
		NoteOfGivenUp(plan.Entry.Op, OutReport);
		FString why;
		SOpJournalContents left;
		if (!Journal.Clear(&why) && (!ReadOpJournal(Journal.GetPath(), left) || left.Unfinished.has_value()))
		{
			OutReport.bLeftUnfinished = true;
			OutReport.WhyUnfinished = FString::Format(
				"nothing was changed, but this process cannot empty the operation journal '{}': {}",
				ToDisplayText(FString::FromPath(Journal.GetPath())), ToDisplayText(why));
		}
	};
	FString error;
	if (!Journal.Begin(plan.Entry, &error))
	{
		giveUp();
		return Failure(FString::Format(
			"cannot write the operation journal '{}', so nothing was written: {}",
			ToDisplayText(FString::FromPath(Journal.GetPath())), ToDisplayText(error)));
	}
	result = Execute(plan, false, OutReport);
	if (plan.bEnded)
	{
		return result;
	}
	if (result.Error != EVcsError::None)
	{
		if (!OutReport.bLeftUnfinished && !OutReport.bChangedDisk)
		{
			// Nothing changed but for a new folder: the op is given up, not left for a replay.
			for (size_t made = plan.MadeFolders.size(); made-- > 0u;)
			{
				platform::RemoveEmptyFolder(plan.MadeFolders[made]);
			}
			std::replace(
				OutReport.Results.begin(), OutReport.Results.end(), AssetStepResult_E::Ran, AssetStepResult_E::NotRun);
			giveUp();
		}
		else
		{
			OutReport.bLeftUnfinished = true;
			OutReport.WhyUnfinished = result.Message;
		}
		return result;
	}
	if (OutReport.bStale)
	{
		// A file landed or changed after Prepare's check (during CheckOut, a p4 edit, or Begin) and was left as it is.
		// The op is finished, the rest of it written, but it was not run as planned: its caller plans again from what
		// is there now, never counts it as applied, and never takes the file it left for one this op created.
		return FailStale(OutReport);
	}
	return result;
}

bool CAssetWriter::RollForward (FString* OutError)
{
	SAssetWriteReport report;
	return RollForward(report, OutError);
}

bool CAssetWriter::RollForward (SAssetWriteReport& OutReport, FString* OutError)
{
	return FinishLogged(true, ~0u, {}, OutReport, OutError);
}

bool CAssetWriter::FinishByItself (
	SAssetWriteReport& OutReport,
	FString* OutError,
	uint32 LongestWaitMs,
	const std::function<void(const SAssetOp&)>& OnBegin)
{
	return FinishLogged(false, LongestWaitMs, OnBegin, OutReport, OutError);
}


namespace
{
constexpr FStringView kBothBringBack = ", and \"Retry\" and \"Abandon\" both bring back those that are nowhere else";

// Whether files have second names there (GetSecondNamePath). Only beside a VCS that tells of its commands they get any.
[[nodiscard]] bool HasSecondNames (const std::filesystem::path& UndoFolder)
{
	bool bHas = false;
	platform::EnumerateDirectory(
		UndoFolder,
		[&bHas] (const platform::SDirectoryEntry& Entry) { bHas = bHas || Entry.Name.StartsWith("second-"); });
	return bHas;
}
}


/**
 * Of the steps of Op that were done, by Done, one that is undone now, in words: what it took away is back, or what it made is
 * gone. Before all others one whose file is nowhere but in the undo folder, also where nothing was noted: whoever ends the op
 * has to know that; an older state of it may be at its old place. Empty for none. A file that somebody has written into since,
 * or made under a name that a move has left, is neither: the op's work is still there. But any file where the op had deleted
 * one is: most often a command has brought it back in another state, and nobody deletes that one unasked. Nor is anything of an
 * op of new metas alone: nobody has to decide about those, and what is gone is made again where its file is still there.
 * bOutCompared: files had to be compared by their bytes to find that out. For one that is gone none is read.
 */
FString CAssetWriter::DescribeUndone (const SAssetOp& Op, const std::vector<bool>& Done, bool* bOutCompared) const
{
	bool bUnused = false;
	bool& bCompared = bOutCompared != nullptr ? *bOutCompared : bUnused;
	bCompared = false;
	if (std::ranges::all_of(Op.Steps, MakesNewMeta))
	{
		return {};
	}
	FileHashes_T hashes;
	const auto holds = [&hashes] (const std::filesystem::path& Path, const hash::SContentHash& Hash)
	{
		return Hash.IsValid() && hashes.Compare(Path, Hash) == FileContent_E::Same;
	};
	const std::filesystem::path undoFolder = GetUndoFolder(Desc.OwnerRoot, Op.Id);
	// Of an undo also the folder of the operation that it takes back: a file has its second name there before it moves again.
	auto isLent = [&Op, &undoFolder, bLent = std::optional<bool>()] () mutable
	{
		if (!bLent.has_value())
		{
			bLent = std::ranges::any_of(Op.Steps, [&undoFolder] (const SAssetOpStep& Step)
			{
				return Step.Kind == EAssetOpStep::CopyFile && IsKeptFile(Step.Path)
					&& HasSecondNames(undoFolder.parent_path() / Step.Path.ToPath().parent_path().filename());
			});
		}
		return *bLent;
	};
	std::vector<std::pair<std::filesystem::path, std::filesystem::path>> back;   // at its old place, and its second name
	for (size_t index = 0u; index < Op.Steps.size(); ++index)
	{
		const SAssetOpStep& step = Op.Steps[index];
		std::filesystem::path path;
		std::filesystem::path to;
		IVcsProvider* provider = nullptr;
		const std::filesystem::path name = GetSecondNamePath(undoFolder, index);
		if (step.Kind != EAssetOpStep::Move || !Resolve(step.Path, path, provider)
			|| !Resolve(step.ToPath, to, provider) || Exists(to) || (!Exists(name) && (Exists(path) || !isLent())))
		{
			continue;
		}
		if (!Exists(path))
		{
			return "files that it had moved are gone" + kBothBringBack;
		}
		if (index < Done.size() && Done[index])
		{
			back.emplace_back(path, name);
		}
	}
	bCompared = !back.empty();
	if (std::ranges::any_of(back, [] (const auto& File) { return !HaveSameBytes(File.first, File.second); }))
	{
		return "files that it had moved are gone, with other versions at their old place" + kBothBringBack;
	}
	// Whether all that it had written or copied, and that is gone, comes back with "Retry" and with "Abandon". Written bytes are
	// in the journal, and copied ones have a name in the undo folder or none. A meta comes back only beside its asset.
	const auto comeBack = [&]
	{
		const bool bNames = HasSecondNames(undoFolder);
		FStringSetIgnoreCase made;
		for (size_t index = 0u; index < Op.Steps.size() && index < Done.size(); ++index)
		{
			if (Done[index] && Op.Steps[index].Kind != EAssetOpStep::Trash)
			{
				made.insert(Op.Steps[index].ToPath.IsEmpty() ? Op.Steps[index].Path : Op.Steps[index].ToPath);
			}
		}
		const auto isLone = [&] (const FString& Path)
		{
			const std::optional<FStringView> source = GetMetaSource(Path);
			std::filesystem::path file;
			IVcsProvider* provider = nullptr;
			return source.has_value() && !made.contains(*source) && Resolve(*source, file, provider) && !Exists(file);
		};
		for (size_t index = 0u; index < Op.Steps.size() && index < Done.size(); ++index)
		{
			const SAssetOpStep& step = Op.Steps[index];
			std::filesystem::path file;
			IVcsProvider* provider = nullptr;
			const bool bCopy = step.Kind == EAssetOpStep::CopyFile;
			if (Done[index] && (bCopy || step.Kind == EAssetOpStep::WriteFile)
				&& Resolve(bCopy ? step.ToPath : step.Path, file, provider) && !Exists(file)
				&& (!(bCopy ? Exists(GetSecondNamePath(undoFolder, index)) : bNames || provider->Look().Stamp != 0u)
					|| isLone(bCopy ? step.ToPath : step.Path)))
			{
				return false;
			}
		}
		return true;
	};
	for (size_t index = 0u; index < Op.Steps.size() && index < Done.size(); ++index)
	{
		const SAssetOpStep& step = Op.Steps[index];
		std::filesystem::path path;
		std::filesystem::path to;
		IVcsProvider* provider = nullptr;
		const bool bTwo = step.Kind == EAssetOpStep::Move || step.Kind == EAssetOpStep::CopyFile;
		if (!Done[index] || (step.Kind != EAssetOpStep::CopyFile && !Resolve(step.Path, path, provider))
			|| (bTwo && !Resolve(step.ToPath, to, provider)))
		{
			continue;
		}
		switch (step.Kind)
		{
			case EAssetOpStep::Move:
				if (IsCaseOnly(step.Path, step.ToPath)
					? IsSpelledOnDisk(path)
					: Exists(path) && (!Exists(to) || holds(path, step.Hash)))
				{
					bCompared = bCompared || (Exists(to) && !IsCaseOnly(step.Path, step.ToPath));
					return "the files that it had moved are back at their old place";
				}
				if (!Exists(to))
				{
					bCompared = false;
					return "files that it had moved are gone";
				}
				break;
			case EAssetOpStep::WriteFile:
			case EAssetOpStep::CopyFile:
			{
				const std::filesystem::path& target = bTwo ? to : path;
				if (!Exists(target))
				{
					const bool bComesBack = comeBack();
					bCompared = false;
					return "files that it had written are gone" + (bComesBack ? kBothBringBack : FStringView());
				}
				const hash::SContentHash written = bTwo ? step.Hash : hash::HashContent(step.Bytes);
				if (step.Prior == EAssetOpPrior::Holds && step.PriorHash != written && holds(target, step.PriorHash))
				{
					bCompared = true;
					return "the files that it had written are as they were before";
				}
				break;
			}
			case EAssetOpStep::Trash:
				if (Exists(path))
				{
					bCompared = bCompared || step.Hash.IsValid();
					return !step.Hash.IsValid() || holds(path, step.Hash)
						? "the files that it had deleted are back"
						: "there are files again where it had deleted some";
				}
				break;
			case EAssetOpStep::MakeFolder:
			case EAssetOpStep::RemoveEmptyFolder: break;
		}
	}
	return {};
}

FString CAssetWriter::LookInStash (
	const SAssetOp& Op,
	const std::vector<bool>& Done,
	FString Why,
	bool bCompared,
	uint32 LongestWaitMs,
	SAssetWriteReport& OutReport)
{
	if (AskedStashFor == Op.Id)
	{
		return Why;
	}
	const auto keep = [this, &Op, &Why, &bCompared]
	{
		if (bCompared)
		{
			(void)Journal.Hold(Op.Id, Why, false);   // or the next start compares them again
		}
		return Why;
	};
	OpWatch_T watch(ListWatched(Op), GetUndoFolder(Desc.OwnerRoot, Op.Id), Journal.GetPath(), Desc.bEndsWaits);
	const auto began = std::chrono::steady_clock::now();
	watch.FindLost(Done, LongestWaitMs);
	OutReport.WaitedMs = static_cast<uint32>(
		std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count());
	bCompared = bCompared || watch.HasCompared();
	if (watch.WasCutShort())
	{
		return watch.IsEnding() ? Why : keep();
	}
	AskedStashFor = Op.Id;
	if (watch.GetPutAway().empty())
	{
		return keep();
	}
	VcsStop_D stop;
	stop.Vcs = FString(watch.GetProvider(watch.GetPutAway().front())->GetName());
	stop.Reason = Why.EndsWith(kBothBringBack) ? Why.LeftChop(kBothBringBack.Len()) : Why;
	stop.Done = watch.FindDone();
	stop.PutAway = watch.GetPutAway().size();
	stop.Gone = watch.GetGone().size();
	(void)Journal.Hold(Op.Id, DescribeHeldOp(Op, stop), false);   // or the next start looks again
	return DescribeStoppedOp(Op, stop);
}

FString CAssetWriter::GetWhyItWaits (SAssetOp* OutOp) const
{
	SOpJournalContents contents;
	if (!ReadOpJournal(Journal.GetPath(), contents) || !contents.Unfinished.has_value())
	{
		return {};
	}
	FString why =
		!contents.Held.IsEmpty() ? std::move(contents.Held) : DescribeUndone(contents.Unfinished->Op, contents.Done);
	if (OutOp != nullptr)
	{
		*OutOp = std::move(contents.Unfinished->Op);
	}
	return why;
}


namespace
{
// What the name of an unfinished file has of the name of File, which it is to become (platform::ReplaceFileAtomic): all of it, or
// so much of a long one.
[[nodiscard]] FString GetKeptName (const std::filesystem::path& File)
{
	constexpr size_t kLongest = 64u;
	std::u16string name = File.filename().u16string();
	if (name.size() > kLongest)
	{
		const bool bInCharacter = (name[kLongest - 1u] & 0xFC00u) == 0xD800u;   // the first half of two
		name.resize(bInCharacter ? kLongest - 1u : kLongest);
	}
	return FString::FromPath(std::filesystem::path(name));
}

// The process that Name is an unfinished file of, ".<Kept>.<process>-<number>.tmp"; nullopt: it is another file.
[[nodiscard]] std::optional<uint32> FindUnfinishedWriter (FStringView Name, const FString& Kept)
{
	const FString prefix = FString::Format(".{}.", Kept);
	if (!Name.StartsWith(prefix) || !Name.EndsWith(".tmp") || Name.Len() < prefix.Len() + 4u)
	{
		return std::nullopt;
	}
	const auto numbers = Name.RightChop(prefix.Len()).LeftChop(4u).SplitFirst('-');
	const std::optional<uint32> process = numbers.Left.ToUInt32();
	const std::optional<uint32> number = numbers.Right.ToUInt32();
	return process.has_value() && number.has_value()
			&& Name == FString::Format("{}{}-{}.tmp", prefix, *process, *number)
		? process
		: std::nullopt;
}

// Whether the process with the number Process that wrote something at Time (a file time) is gone. One that has the number now and
// started after that is another.
[[nodiscard]] bool HasEndedSince (uint32 Process, int64 Time)
{
	const std::optional<int64> start = platform::GetProcessStartTime(Process);
	return start.has_value() ? Time < *start : !platform::IsProcessAlive(Process);
}

/**
 * Deletes what a process that is gone has left half written of the files that Op writes: no VCS shows it, and a folder that has
 * it is not empty. Nothing else is deleted by its name. Resolve: the place of a mount path on the disk.
 */
void RemoveUnfinishedFiles (
	const SAssetOp& Op,
	TFunctionRef<bool(FStringView MountPath, std::filesystem::path& OutPath)> Resolve)
{
	std::map<std::filesystem::path, std::vector<FString>> kept;   // by folder
	for (const SAssetOpStep& step : Op.Steps)
	{
		if (std::filesystem::path path; step.Kind == EAssetOpStep::WriteFile && Resolve(step.Path, path))
		{
			kept[path.parent_path()].push_back(GetKeptName(path));
		}
	}
	for (const auto& [folder, names] : kept)
	{
		std::vector<std::filesystem::path> left;
		(void)platform::EnumerateDirectory(folder, [&] (const platform::SDirectoryEntry& Entry)
		{
			if (Entry.Stat.bDirectory || !Entry.Name.StartsWith('.') || !Entry.Name.EndsWith(".tmp"))
			{
				return;
			}
			std::optional<uint32> process;
			for (size_t i = 0u; i < names.size() && !process.has_value(); ++i)
			{
				process = FindUnfinishedWriter(Entry.Name, names[i]);
			}
			if (process.has_value() && HasEndedSince(*process, Entry.Stat.LastWriteTime))
			{
				left.push_back(folder / FString(Entry.Name).ToPath());
			}
		});
		for (const std::filesystem::path& file : left)
		{
			if (platform::RemoveFile(file))
			{
				log::Info(
					log::Assets, "Deleted '{}', which a process that has ended left half written.",
					ToDisplayText(FString::FromPath(file)));
			}
		}
	}
}
}


bool CAssetWriter::FinishLogged (
	bool bAsked,
	uint32 LongestWaitMs,
	const std::function<void(const SAssetOp&)>& OnBegin,
	SAssetWriteReport& OutReport,
	FString* OutError)
{
	OutReport = SAssetWriteReport();
	const auto began = std::chrono::steady_clock::now();
	SOpJournalContents contents;
	if (!ReadOpJournal(Journal.GetPath(), contents, OutError))
	{
		return false;
	}
	if (!contents.Unfinished.has_value())
	{
		if (!contents.bEmpty && Desc.bHoldsLock)
		{
			Journal.Clear();   // a finished op or a torn tail: nothing to do
		}
		return true;
	}
	const SOpJournalEntry& entry = *contents.Unfinished;
	if (!Desc.bHoldsLock)
	{
		if (OutError != nullptr)
		{
			*OutError = FString::Format(
				"the operation '{}' in '{}' is unfinished, and only the holder of the writer lock finishes it",
				entry.Op.Verb, ToDisplayText(FString::FromPath(Journal.GetPath())));
		}
		return false;
	}
	const auto wait = [&OutReport, OutError] (FString Why)
	{
		OutReport.bLeftUnfinished = true;
		OutReport.bAsksPerson = true;
		OutReport.WhyUnfinished = Why;
		if (OutError != nullptr)
		{
			*OutError = std::move(Why);
		}
		return false;
	};
	if (!bAsked)
	{
		// What is gone is not put back here. A command of the VCS may have taken it, or a person who has tidied up, and nobody
		// can tell the one from the other: every start and every op that wants to write comes here, and would bring it back.
		bool bCompared = false;
		FString why = !contents.Held.IsEmpty() ? contents.Held : DescribeUndone(entry.Op, contents.Done, &bCompared);
		if (contents.Held.IsEmpty() && !why.IsEmpty())
		{
			why = LookInStash(entry.Op, contents.Done, std::move(why), bCompared, LongestWaitMs, OutReport);
		}
		if (!why.IsEmpty())
		{
			return wait(std::move(why));
		}
	}
	else
	{
		OpWatch_T watch(
			ListWatched(entry.Op), GetUndoFolder(Desc.OwnerRoot, entry.Op.Id), Journal.GetPath(), Desc.bEndsWaits);
		watch.FindLost(contents.Done);
		if (watch.WasCutShort())
		{
			return wait("this process ends");
		}
		if (const std::vector<size_t>& stashed = watch.GetPutAway(); !stashed.empty())
		{
			OutReport.PutAway = ListFiles(entry.Op, watch, stashed);
			return wait(DescribeStashedOp(entry.Op, watch.GetProvider(stashed.front())->GetName(), stashed));
		}
	}
	if (OnBegin)
	{
		OnBegin(entry.Op);
	}
	// Before the steps, some of which delete folders that have to be empty by then.
	RemoveUnfinishedFiles(entry.Op, [this] (FStringView MountPath, std::filesystem::path& OutPath)
	{
		IVcsProvider* provider = nullptr;
		return Resolve(MountPath, OutPath, provider);
	});

	SPlan plan;
	SVcsResult result = Prepare(entry.Op, true, plan, OutReport);
	plan.Entry.AddFiles = entry.AddFiles;
	plan.bAsked = bAsked;
	plan.bLooked = contents.bLooked;
	plan.Done = contents.Done;
	if (result.Error == EVcsError::None)
	{
		result = CheckOutPlanned(plan, OutReport);
	}
	if (FString error;
		result.Error == EVcsError::None && contents.bLooked && !Journal.Hold(entry.Op.Id, contents.Held, false, &error))
	{
		// From here on files move again, and a process that ends has not looked for them.
		result = Failure(FString::Format(
			"cannot write the operation journal '{}': {}", ToDisplayText(FString::FromPath(Journal.GetPath())),
			ToDisplayText(error)));
	}
	if (result.Error == EVcsError::None)
	{
		result = Execute(plan, true, OutReport, LongestWaitMs);
	}
	if (plan.bEnded)
	{
		log::Info(log::Assets, "The operation '{}' is planned again: {}.", entry.Op.Verb, result.Message);
		return true;
	}
	if (result.Error != EVcsError::None)
	{
		const bool bEndedByTest = OutReport.bLeftUnfinished;
		const bool bStashed = !OutReport.bStoppedByVcs && !OutReport.PutAway.empty();
		OutReport.bLeftUnfinished = true;
		OutReport.bAsksPerson = OutReport.bAsksPerson || bStashed;
		OutReport.WhyUnfinished = result.Message;
		// The reason that a person had read is an old one now. An op that waited for nobody goes on with the next start.
		// What its VCS has put away, on the other hand, a start has not seen for the last time.
		if (!bEndedByTest && !OutReport.bStoppedByVcs
			&& (bStashed
				|| (bAsked && (!contents.Held.IsEmpty() || !DescribeUndone(entry.Op, contents.Done).IsEmpty()))))
		{
			// A second question, within the time that the first one has left.
			const auto took =
				std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began);
			const uint32 tookMs = static_cast<uint32>(std::min<int64>(took.count(), LongestWaitMs));
			HoldAgain(
				entry.Op, bStashed ? FString() : result.Message, plan.bLooked,
				LongestWaitMs == ~0u ? ~0u : LongestWaitMs - tookMs, OutReport);
		}
		if (bStashed)
		{
			OutReport.WhyUnfinished = result.Message;   // which says what to do; the journal has the numbers
		}
		if (OutError != nullptr)
		{
			*OutError = OutReport.WhyUnfinished;
		}
		return false;
	}
	log::Info(
		log::Assets,
		"Finished the operation '{}' that an earlier process left unfinished ({} steps run, {} done already or left "
		"as they were).",
		entry.Op.Verb, OutReport.StepsRun, OutReport.StepsSkipped);
	if (bAsked)
	{
		CountRest(entry.Op, OutReport);
	}
	return true;
}


namespace
{
// Whether a step of Op puts a file into Folder, or below it.
[[nodiscard]] bool IsForFiles (const SAssetOp& Op, FStringView Folder)
{
	return std::ranges::any_of(Op.Steps, [Folder] (const SAssetOpStep& Step)
	{
		const bool bPuts = IsWrite(Step.Kind) || Step.Kind == EAssetOpStep::Move;
		return bPuts && IsMountPathAtOrBelow(Step.Kind == EAssetOpStep::WriteFile ? Step.Path : Step.ToPath, Folder);
	});
}
}


bool CAssetWriter::Abandon (SOpJournalEntry& OutLeft, SAssetWriteReport& OutReport, FString* OutError)
{
	OutReport = SAssetWriteReport();
	const auto fail = [OutError] (FString Reason)
	{
		if (OutError != nullptr)
		{
			*OutError = std::move(Reason);
		}
		return false;
	};
	FString error;
	SOpJournalContents contents;
	if (!ReadOpJournal(Journal.GetPath(), contents, &error) && !contents.bDamaged)
	{
		return fail(std::move(error));
	}
	if (!contents.bDamaged && !contents.Unfinished.has_value())
	{
		return fail("no operation is unfinished");
	}
	const FString journal = ToDisplayText(FString::FromPath(Journal.GetPath()));
	if (!Desc.bHoldsLock)
	{
		return fail(FString::Format(
			"an operation in '{}' is unfinished, and only the holder of the writer lock ends it", journal));
	}
	// While the journal has the op: a later start empties the folder that they are in. A command of the VCS that goes on may take
	// files yet.
	if (FString why = contents.Unfinished.has_value() ? PutBackAtEnd(contents, OutReport) : FString(); !why.IsEmpty())
	{
		return fail(std::move(why));
	}
	// Which folder a damaged log speaks of, and which files of it are handed on, nobody can say.
	if ((contents.bDamaged && !NoteAllOnlyCopies(Desc.OwnerRoot, &error)) || !Journal.Clear(&error))
	{
		return fail(std::move(error));
	}
	if (contents.bDamaged)
	{
		OutLeft = SOpJournalEntry();
		log::Warning(
			log::Assets, "The damaged operation journal '{}' was emptied: what it held is not known.", journal);
		return true;
	}

	OutLeft = std::move(*contents.Unfinished);
	FileHashes_T hashes;
	for (size_t index = 0u; index < OutLeft.Op.Steps.size(); ++index)
	{
		const SAssetOpStep& step = OutLeft.Op.Steps[index];
		std::filesystem::path path;
		std::filesystem::path to;
		IVcsProvider* provider = nullptr;
		bool bDone = false;
		switch (step.Kind)
		{
			case EAssetOpStep::WriteFile:
				bDone = Resolve(step.Path, path, provider) && HoldsBytes(path, step.Bytes);
				break;
			case EAssetOpStep::CopyFile:
				if (Resolve(step.ToPath, to, provider))
				{
					bDone = hashes.Compare(to, step.Hash) == FileContent_E::Same;
				}
				break;
			case EAssetOpStep::Move:
				bDone = Resolve(step.Path, path, provider) && Resolve(step.ToPath, to, provider)
					&& (IsCaseOnly(step.Path, step.ToPath) ? IsSpelledOnDisk(to) : !Exists(path) && Exists(to));
				break;
			case EAssetOpStep::Trash: bDone = Resolve(step.Path, path, provider) && !Exists(path); break;
			case EAssetOpStep::MakeFolder: bDone = Resolve(step.Path, path, provider) && HasFolder(path); break;
			case EAssetOpStep::RemoveEmptyFolder: bDone = Resolve(step.Path, path, provider) && !HasFolder(path); break;
		}
		OutReport.Results.push_back(bDone ? AssetStepResult_E::AlreadySo : AssetStepResult_E::NotRun);
	}
	const auto resolve = [this] (FStringView MountPath, std::filesystem::path& OutPath)
	{
		IVcsProvider* provider = nullptr;
		return Resolve(MountPath, OutPath, provider);
	};
	RemoveUnfinishedFiles(OutLeft.Op, resolve);
	// A folder that was made for files of which none is there would be in the way of the next one of that name. One that was
	// asked for itself stays.
	for (const SAssetOpStep& step : std::views::reverse(OutLeft.Op.Steps))
	{
		if (std::filesystem::path path;
			step.Kind == EAssetOpStep::MakeFolder && IsForFiles(OutLeft.Op, step.Path) && resolve(step.Path, path))
		{
			(void)platform::RemoveEmptyFolder(path);
		}
	}
	log::Info(
		log::Assets, "The operation '{}' was ended unfinished: {} of its {} steps are done.", OutLeft.Op.Verb,
		std::count(OutReport.Results.begin(), OutReport.Results.end(), AssetStepResult_E::AlreadySo),
		OutReport.Results.size());
	CountRest(OutLeft.Op, OutReport);
	return true;
}


namespace
{
[[nodiscard]] FString GetCopyTempPrefix (const SGuid& Id)
{
	return FString::Format(".{}-", Id.ToString());
}
}


void ForEachExpectedWrite (
	const SAssetOp& Op,
	TFunctionRef<void(FStringView MountPath, const hash::SContentHash& Hash, uint64 Size)> Visit,
	const CMountTable* Mounts)
{
	for (const SAssetOpStep& step : Op.Steps)
	{
		if (step.Kind == EAssetOpStep::WriteFile)
		{
			Visit(step.Path, hash::HashContent(step.Bytes), step.Bytes.size());
		}
		else if (step.Kind == EAssetOpStep::CopyFile)
		{
			std::optional<std::filesystem::path> source;
			if (Mounts != nullptr)
			{
				source = GetKeptFilePath(step, *Mounts);
				source = source.has_value() ? std::move(source) : Mounts->FromMountPath(step.Path);
			}
			if (!source.has_value() && step.Path.ToPath().is_absolute())
			{
				source = step.Path.ToPath();
			}
			const std::optional<platform::SFileStat> stat = source.has_value() ? platform::Stat(*source) : std::nullopt;
			if (stat.has_value() && !stat->bDirectory)
			{
				Visit(step.ToPath, step.Hash, stat->Size);
			}
		}
	}
}

void AddOwnPaths (const SAssetOp& Op, const CMountTable& Mounts, OwnPaths_T& OutPaths)
{
	const auto add = [&] (FStringView MountPath, bool bWithFolder)
	{
		if (const std::optional<std::filesystem::path> path = Mounts.FromMountPath(MountPath); path.has_value())
		{
			OutPaths.Add(*path);
			if (bWithFolder)
			{
				OutPaths.Add(path->parent_path());
			}
		}
	};
	bool bCopies = false;
	for (const SAssetOpStep& step : Op.Steps)
	{
		switch (step.Kind)
		{
			case EAssetOpStep::WriteFile: break;   // ForEachExpectedWrite
			case EAssetOpStep::Move:
				add(step.Path, false);
				add(step.ToPath, true);   // a provider makes the folder that is missing
				break;
			case EAssetOpStep::CopyFile:
				add(step.ToPath, false);
				bCopies = true;
				break;
			case EAssetOpStep::Trash:
			case EAssetOpStep::MakeFolder:
			case EAssetOpStep::RemoveEmptyFolder: add(step.Path, false); break;
		}
	}
	if (bCopies)
	{
		OutPaths.AddNames(GetCopyTempPrefix(Op.Id));
	}
}

void AddRolledForward (const SAssetOp& Op, const RolledOp_D& Rolled, SAssetWriteReport& InOutReport)
{
	const std::vector<SAssetOpStep>& logged = Rolled.Entry.Op.Steps;
	const SAssetWriteReport& replay = Rolled.Report;
	const auto getKey = [] (const SAssetOpStep& Step)
	{
		// No name of a file has a line break in it.
		return FString::Format("{}\n{}\n{}", static_cast<uint32>(Step.Kind), Step.Path, Step.ToPath);
	};
	TStringMap<AssetStepResult_E> results;
	for (size_t index = 0u; index < std::min(logged.size(), replay.Results.size()); ++index)
	{
		results.emplace(getKey(logged[index]), replay.Results[index]);
	}
	InOutReport.Results.resize(Op.Steps.size(), AssetStepResult_E::NotRun);
	for (size_t index = 0u; index < Op.Steps.size(); ++index)
	{
		const auto found = results.find(getKey(Op.Steps[index]));
		if (found == results.end())
		{
			continue;   // left out before Begin: there was nothing to do
		}
		AssetStepResult_E& first = InOutReport.Results[index];
		if (found->second != AssetStepResult_E::AlreadySo)
		{
			first = found->second;
		}
		else if (first == AssetStepResult_E::NotRun)
		{
			first = AssetStepResult_E::Ran;
		}
	}
	InOutReport.bLeftUnfinished = false;
	InOutReport.WhyUnfinished.Clear();
	InOutReport.bRefusedByVcs = false;
	InOutReport.bChangedDisk = InOutReport.bChangedDisk || replay.bChangedDisk;
	InOutReport.bStale = InOutReport.bStale || replay.bStale;
	InOutReport.StepsRun += replay.StepsRun;
	InOutReport.Changed.insert(InOutReport.Changed.end(), replay.Changed.begin(), replay.Changed.end());
	InOutReport.Whys.insert(InOutReport.Whys.end(), replay.Whys.begin(), replay.Whys.end());
	InOutReport.AddRefusal = replay.AddRefusal;
	InOutReport.NotAdded = replay.NotAdded;
}

std::filesystem::path GetCopyTempPath (const std::filesystem::path& Target, const SGuid& Id, size_t Step)
{
	return Target.parent_path() / FString::Format("{}{}.tmp", GetCopyTempPrefix(Id), Step).ToPath();
}
}
