#include "Assets/Meta/CodeUses.h"


#if FRT_WITH_DEV_TOOLS
#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <map>
#include <utility>

#include "Assets/Archive.h"
#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/FileWatcherService.h"
#include "Assets/Meta/AssetCommands.h"
#include "Assets/Registry/ReferenceCandidates.h"
#include "Assets/Registry/RegistryTables.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Assets/Registry/RegistryView.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Unicode/DisplayText.h"


namespace frt::assets
{
namespace
{
using unicode::ToDisplayText;

[[nodiscard]] std::optional<SAssetData> GetData (const CRegistryView& View, const std::optional<SRecordId>& Record)
{
	SAssetData data;
	return Record.has_value() && View.GetRecord(*Record, data) ? std::optional(std::move(data)) : std::nullopt;
}

// The files that have Guid, by path. More than one: META003, as after a copy of a file together with its .meta.
[[nodiscard]] std::vector<FString> FindFilesWith (const CRegistryView& View, const SGuid& Guid)
{
	const SRegistryTables& tables = GetTables(View);
	std::vector<FString> files;
	tables.Indices.RecordsByGuid.ForEach(HashGuid(Guid), [&] (uint32 Row)
	{
		if (tables.Assets.File[Row] != InvalidRow && tables.Assets.Guid[Row] == Guid)
		{
			files.emplace_back(tables.Paths.Get(tables.Files.Path[tables.Assets.File[Row]]));
		}
		return true;
	});
	std::sort(files.begin(), files.end());
	return files;
}

// What a command in a message ends with when it has to act on the engine.
[[nodiscard]] FStringView GetEngineOption (bool bEngine)
{
	return bEngine ? FStringView(" --engine") : FStringView();
}

// The mount in whose repository File is: of several in one, the first (the project's own before its plugins').
[[nodiscard]] const SMount* FindMountOfRepository (const CMountTable& Mounts, const std::filesystem::path& File)
{
	const SMount* found = nullptr;
	for (const SMount& mount : Mounts.GetMounts())
	{
		if (platform::IsAtOrBelow(File, mount.OwnerRoot)
			&& (found == nullptr
				|| (platform::IsAtOrBelow(mount.OwnerRoot, found->OwnerRoot)
					&& !platform::IsAtOrBelow(found->OwnerRoot, mount.OwnerRoot))))
		{
			found = &mount;
		}
	}
	return found;
}

// What a use that names nothing may have meant, as the end of a message.
[[nodiscard]] FString DescribeCandidate (
	const CRegistryView& View,
	const CodeUse_D& Use,
	ReferenceCandidateFinder_T& Finder)
{
	if (Use.Form == CodeUseForm_E::GuidAndPath)
	{
		if (const std::optional<SAssetData> data = GetData(View, View.FindByPath(Use.Path)); data.has_value())
		{
			const FString why = ExplainNoPin(View, data->Id);
			return why.IsEmpty()
				? FString::Format(
					"; the asset at '{}' has the GUID {}: write that if it is the one meant",
					ToDisplayText(data->MountPath), data->Id.Guid.ToString())
				: FString::Format("; its path leads to '{}', but {}", ToDisplayText(data->MountPath), why);
		}
	}
	const std::vector<ReferenceCandidate_D> candidates =
		Finder.Find(SArchiveRef::MakeAsset(Use.Guid, Use.Path), reflect::InvalidTypeId);
	return candidates.empty()
		? FString()
		: FString::Format("; '{}' may be meant", ToDisplayText(candidates.front().Path));
}

// Of a path "<file>#<label>" that leads to nothing, that the file is there without such a part; empty: it is not there.
[[nodiscard]] FString DescribeMissingPart (const CRegistryView& View, FStringView Path)
{
	for (uint32 split = Path.FindLast('#'); split != FStringView::NotFound && split > 0u;
		split = Path.FindLast('#', split))
	{
		if (const std::optional<SAssetData> data = GetData(View, View.FindByPath(Path.Left(split))); data.has_value())
		{
			return FString::Format(
				"'{}' has no sub-asset or row '{}'", ToDisplayText(data->MountPath),
				ToDisplayText(Path.Mid(split + 1u)));
		}
	}
	return {};
}

[[nodiscard]] SDiagnostic RefusePin (const CodeUse_D& Use, FString Message)
{
	SDiagnostic problem;
	problem.Severity = ESeverity::Error;
	problem.File = Use.File;
	problem.Line = Use.Line;
	problem.Column = Use.Column;
	problem.Message = std::move(Message);
	return problem;
}


// A pin with the name that its macro gets.
struct PlannedPin_D
{
	const CodePin_D* Pin = nullptr;
	SGuid Guid;
	FString Path;
};


// ExplainNoPin; when it is empty, Out has what the macro says.
[[nodiscard]] FString PlanPin (const CRegistryView& View, const SAssetId& Asset, PlannedPin_D& Out)
{
	if (!Asset.IsMainAsset())
	{
		return "FRT_ASSET names a whole asset by its GUID, never a sub-asset or a row: name the whole asset here, or this "
			"part of it in a document";
	}
	std::optional<SAssetData> data = Asset.IsValid() ? GetData(View, View.Find(Asset)) : std::nullopt;
	if (!data.has_value())
	{
		return "the asset that it shall name is not there";
	}
	if (data->Id.Guid == MakeProvisionalGuid(data->MountPath))
	{
		return FString::Format(
			"'{}' has no .meta yet, so it has no GUID to write: `FRT.bat assets fix{}` makes one",
			ToDisplayText(data->MountPath), GetEngineOption(data->MountPath.StartsWith("/Engine/")));
	}
	// A constant leads to one of them, and which one changes with their names.
	if (const std::vector<FString> files = FindFilesWith(View, data->Id.Guid); files.size() > 1u)
	{
		return FString::Format(
			"'{}' and '{}' have the same GUID (META003): one of them needs another first", ToDisplayText(files[0]),
			ToDisplayText(files[1]));
	}
	Out.Guid = data->Id.Guid;
	Out.Path = std::move(data->MountPath);
	return {};
}

[[nodiscard]] std::optional<FString> ReadStableText (const std::filesystem::path& Path)
{
	FString text;
	const platform::EStableRead read = platform::ReadFileChunksStable(Path, [&text] (std::span<const uint8> Bytes)
	{
		text += FStringView(reinterpret_cast<const char*>(Bytes.data()), static_cast<uint32>(Bytes.size()));
	});
	return read == platform::EStableRead::Stable ? std::optional<FString>(std::move(text)) : std::nullopt;
}

// Writes the pins of one file, at least one, together; or why it wrote none, of the pin that it is about. OutPinned gets the
// uses that say something else now.
[[nodiscard]] std::optional<SDiagnostic> PinFile (
	std::vector<PlannedPin_D>& Pins,
	bool bDryRun,
	std::vector<CodeUse_D>& OutPinned)
{
	std::sort(
		Pins.begin(), Pins.end(),
		[] (const PlannedPin_D& A, const PlannedPin_D& B) { return A.Pin->Use.Begin < B.Pin->Use.Begin; });
	const std::filesystem::path path = Pins.front().Pin->Use.File.ToPath();
	const std::optional<platform::SFileStat> stat = platform::Stat(path);
	const std::optional<FString> text = ReadStableText(path);
	if (!stat.has_value() || !text.has_value())
	{
		return RefusePin(Pins.front().Pin->Use, "the file cannot be read: try again once no other program holds it");
	}
	const hash::SContentHash hash = hash::HashContent(text->View().AsBytes());
	FString pinned;
	uint32 copied = 0u;
	std::vector<CodeUse_D> changed;
	for (const PlannedPin_D& pin : Pins)
	{
		const CodeUse_D& use = pin.Pin->Use;
		if (hash != pin.Pin->Hash || use.Begin < copied || use.End < use.Begin || use.End > text->Len())
		{
			return RefusePin(use, "the file has changed since it was scanned: try again");
		}
		const FStringView old = text->View().Mid(use.Begin, use.End - use.Begin);
		const std::optional<FString> arguments = PinCodeArguments(old, pin.Guid, pin.Path);
		if (!arguments.has_value())
		{
			return RefusePin(use, FString::Format("the path '{}' cannot stand in the macro", ToDisplayText(pin.Path)));
		}
		pinned += text->View().Mid(copied, use.Begin - copied);
		pinned += *arguments;
		copied = use.End;
		if (*arguments != old)
		{
			changed.push_back(use);
		}
	}
	pinned += text->View().Mid(copied);
	if (changed.empty())
	{
		return std::nullopt;
	}
	if (stat->bReadOnly)
	{
		return RefusePin(changed.front(), "the file is read-only: check it out first");
	}
	FString error;
	if (!bDryRun && !platform::WriteFileAtomic(path, pinned, false, &error))
	{
		return RefusePin(changed.front(), FString::Format("the file cannot be written: {}", error));
	}
	OutPinned.insert(OutPinned.end(), changed.begin(), changed.end());
	return std::nullopt;
}


// "<file>:<line>:<column>". The file may have a ':' of its own.
struct CodePlace_D
{
	FString File;   // as FString::FoldCase has it, with '/'
	uint32 Line = 0u;
	uint32 Column = 0u;
};


[[nodiscard]] std::optional<CodePlace_D> ParsePlace (FStringView Text)
{
	const uint32 behindLine = Text.FindLast(':');
	const uint32 behindFile = behindLine != FStringView::NotFound ? Text.FindLast(':', behindLine) : behindLine;
	if (behindFile == FStringView::NotFound || behindFile == 0u)
	{
		return std::nullopt;
	}
	const std::optional<uint32> line = Text.Mid(behindFile + 1u, behindLine - behindFile - 1u).TryParse<uint32>();
	const std::optional<uint32> column = Text.Mid(behindLine + 1u).TryParse<uint32>();
	const std::optional<std::filesystem::path> file = Text.Left(behindFile).TryToPath();
	if (!line.has_value() || !column.has_value() || !file.has_value())
	{
		return std::nullopt;
	}
	return CodePlace_D {
		FString::FromPath(platform::NormalizePath(*file), EPathStyle::Generic).FoldCase(), *line, *column
	};
}
}


std::vector<std::filesystem::path> GetCodeFolders (const CAssetRegistry& Registry)
{
	if (Registry.GetOwner() == EAssetRegistryOwner::Engine)
	{
		for (const SMount& mount : Registry.GetMounts().GetMounts())
		{
			if (mount.Kind == EMountKind::Engine)
			{
				return { mount.OwnerRoot / "Core" / "Source" };
			}
		}
	}
	return Registry.GetSourceDirs();
}

std::optional<SAssetData> FindCodeTarget (
	const CRegistryView& View,
	const CodeUse_D& Use,
	bool* bOutRedirected,
	SDiagnostic* OutError)
{
	if (Use.Form == CodeUseForm_E::PathOnly)
	{
		return GetData(View, View.FindByPath(Use.Path, OutError));
	}
	std::optional<SAssetData> target = GetData(View, View.Find(SAssetId { Use.Guid, 0u }, bOutRedirected));
	if (target.has_value() && !Use.Path.IsEmpty() && target->MountPath != Use.Path)
	{
		// Of several files with this GUID the lookup gives the first by path.
		if (std::optional<SAssetData> named = GetData(View, View.FindByPath(Use.Path));
			named.has_value() && named->Id == target->Id)
		{
			return named;
		}
	}
	return target;
}

FString ExplainNoPin (const CRegistryView& View, const SAssetId& Asset)
{
	PlannedPin_D pin;
	return PlanPin(View, Asset, pin);
}

std::vector<CodeUse_D> ResolveCodeUses (const CodeScan_D& Scan, const CRegistryView& View)
{
	std::vector<CodeUse_D> uses;
	for (const auto& [name, file] : Scan.Files)
	{
		for (const CodeUse_D& use : file.Uses)
		{
			const std::optional<SAssetData> target = FindCodeTarget(View, use);
			uses.push_back(use);
			uses.back().Resolved = target.has_value() ? target->Id : SAssetId {};
		}
	}
	return uses;
}

std::shared_ptr<const std::vector<CodeUse_D>> ReadCodeUses (const CodeReading_D& Reading, const CRegistryView& View)
{
	if (Reading.Before == nullptr)
	{
		return nullptr;
	}
	const CodeScan_D scan = ScanCodeFiles(Reading.Folders, Reading.Before.get());
	return scan.Unread.empty() && !jobs::CWorkerPool::IsCancelled()
		? std::make_shared<const std::vector<CodeUse_D>>(ResolveCodeUses(scan, View))
		: nullptr;
}


namespace
{
// CheckCodeUse, with the finder of all the uses that are checked together.
std::optional<SDiagnostic> CheckUse (
	const CRegistryView& View,
	const CMountTable& Mounts,
	const CodeUse_D& Use,
	ReferenceCandidateFinder_T& Finder)
{
	SDiagnostic problem;
	bool bRedirected = false;
	SDiagnostic pathError;
	const std::optional<SAssetData> target = FindCodeTarget(View, Use, &bRedirected, &pathError);
	const std::filesystem::path file = Use.File.ToPath();
	const SMount* const mount = FindMountOfRepository(Mounts, file);
	const FString command = FString::Format(
		"`FRT.bat assets scan-code --fix{}`", GetEngineOption(mount != nullptr && mount->Kind == EMountKind::Engine));
	if (!target.has_value())
	{
		problem.Severity = ESeverity::Warning;
		problem.Code = kRef008;
		problem.Message = "FRT_ASSET names nothing: ";
		if (Use.Form == CodeUseForm_E::GuidAndPath)
		{
			problem.Message += FString::Format("no asset has the GUID {}", Use.Guid.ToString());
			if (!Use.Path.IsEmpty())
			{
				problem.Message += FString::Format(" (its path is '{}')", ToDisplayText(Use.Path));
			}
		}
		else if (!pathError.Message.IsEmpty())
		{
			problem.Message += pathError.Message;
		}
		else
		{
			const FString missing = DescribeMissingPart(View, Use.Path);
			problem.Message += missing.IsEmpty()
				? FString::Format("no asset is at '{}', nor was one", ToDisplayText(Use.Path))
				: missing;
		}
		problem.Message += DescribeCandidate(View, Use, Finder);
	}
	else if (Use.Form == CodeUseForm_E::PathOnly)
	{
		problem.Severity = ESeverity::Warning;
		problem.Code = kRef010;
		const FString why = ExplainNoPin(View, target->Id);
		problem.Message = FString::Format(
			"FRT_ASSET names '{}' by its path alone{}, which a move outside the editor breaks{}",
			ToDisplayText(target->MountPath),
			target->MountPath != Use.Path ? FString::Format(" (it says '{}')", ToDisplayText(Use.Path)) : FString(),
			why.IsEmpty()
				? FString::Format(": write its GUID too, {} ({} does)", target->Id.Guid.ToString(), command)
				: FString::Format("; {}", why));
	}
	else if (bRedirected || (!Use.Path.IsEmpty() && Use.Path != target->MountPath))
	{
		problem.Severity = ESeverity::Info;
		problem.Code = Ref006;
		const FString why = ExplainNoPin(View, target->Id);
		problem.Message = bRedirected
			? FString::Format(
				"FRT_ASSET names '{}' by a former GUID, {}: it is {} now", ToDisplayText(target->MountPath),
				Use.Guid.ToString(), target->Id.Guid.ToString())
			: FString::Format(
				"the path of this FRT_ASSET, '{}', is not the one of the asset any more: that is '{}'",
				ToDisplayText(Use.Path), ToDisplayText(target->MountPath));
		problem.Message += why.IsEmpty() ? FString::Format(" ({} writes it)", command) : FString::Format("; {}", why);
	}
	else
	{
		return std::nullopt;
	}
	problem.File = Use.File;
	problem.Line = Use.Line;
	problem.Column = Use.Column;
	if (mount != nullptr)
	{
		problem.Subject = mount->GetRootMountPath();
		problem.File = *platform::GetRelativePath(file, mount->OwnerRoot);
	}
	problem.FieldPath = FString::Format("{}:{}:{}", problem.File, Use.Line, Use.Column);
	return problem;
}
}


std::optional<SDiagnostic> CheckCodeUse (const CRegistryView& View, const CMountTable& Mounts, const CodeUse_D& Use)
{
	return std::move(CheckCodeUses(View, Mounts, std::span<const CodeUse_D>(&Use, 1u)).front());
}

std::vector<std::optional<SDiagnostic>> CheckCodeUses (
	const CRegistryView& View,
	const CMountTable& Mounts,
	std::span<const CodeUse_D> Uses)
{
	ReferenceCandidateLists_T lists;
	ReferenceCandidateFinder_T finder(View, lists);
	std::vector<std::optional<SDiagnostic>> problems;
	problems.reserve(Uses.size());
	for (const CodeUse_D& use : Uses)
	{
		problems.push_back(CheckUse(View, Mounts, use, finder));
	}
	return problems;
}

SDiagnostic DescribeUnreadCode (const CMountTable& Mounts, FStringView File)
{
	SDiagnostic problem;
	problem.Severity = ESeverity::Warning;
	problem.File = File;
	const std::filesystem::path file = File.ToPath();
	if (const SMount* const mount = FindMountOfRepository(Mounts, file); mount != nullptr)
	{
		problem.Subject = mount->GetRootMountPath();
		problem.File = *platform::GetRelativePath(file, mount->OwnerRoot);
	}
	problem.FieldPath = problem.File;
	problem.Message =
		"cannot be read, so what its FRT_ASSET name was not checked (is it open in another program, or in UTF-16?)";
	return problem;
}

CodePinResult_D PinCodeUses (const CRegistryView& View, std::span<const CodePin_D> Pins, bool bDryRun)
{
	CodePinResult_D result;
	std::map<FString, std::vector<PlannedPin_D>> files;
	for (const CodePin_D& pin : Pins)
	{
		files[pin.Use.File].push_back(PlannedPin_D { &pin, {}, {} });
	}
	std::vector<FString> written;
	bool bOnlyPaths = true;
	for (auto& [name, pins] : files)
	{
		std::vector<SDiagnostic> refused;
		for (PlannedPin_D& pin : pins)
		{
			if (FString why = PlanPin(View, pin.Pin->Asset, pin); !why.IsEmpty())
			{
				refused.push_back(RefusePin(pin.Pin->Use, std::move(why)));
			}
		}
		const size_t pinned = result.Pinned.size();
		if (refused.empty())
		{
			if (std::optional<SDiagnostic> problem = PinFile(pins, bDryRun, result.Pinned); problem.has_value())
			{
				refused.push_back(std::move(*problem));
			}
		}
		if (result.Pinned.size() > pinned)
		{
			written.emplace_back(GetMountPathLeaf(name));
			bOnlyPaths = bOnlyPaths
				&& std::ranges::all_of(pins, [] (const PlannedPin_D& Pin) { return Pin.Pin->Use.Guid == Pin.Guid; });
		}
		for (SDiagnostic& problem : refused)
		{
			if (pins.size() > 1u)
			{
				problem.Message += "; so no FRT_ASSET of this file was changed";
			}
			result.Refused.push_back(std::move(problem));
		}
	}
	if (!written.empty() && !bDryRun)
	{
		const FString names = FString::Join(written, ", ");
		result.Notice = bOnlyPaths
			? FString::Format("Wrote the new path into {}: undo it in your code editor", names)
			: FString::Format("{} written: undo it in your code editor", names);
	}
	return result;
}


namespace
{
using Clock_T = std::chrono::steady_clock;


// A scan on its way. The worker writes Scan and bRan; bFinished is set when its work is gone, run or dropped (a module
// barrier's drain), by the guard that the work holds.
struct CodeScanJob_T
{
	Clock_T::time_point Began = Clock_T::now();
	std::vector<std::filesystem::path> Folders;
	std::shared_ptr<const CodeScan_D> Before;
	CodeScan_D Scan;
	std::atomic<bool> bRan = false;
	std::atomic<bool> bFinished = false;
};


struct CodeScanGuard_T
{
	explicit CodeScanGuard_T (std::shared_ptr<CodeScanJob_T> InJob)
		: Job(std::move(InJob))
	{}

	CodeScanGuard_T (CodeScanGuard_T&& Other) noexcept = default;
	CodeScanGuard_T& operator= (CodeScanGuard_T&&) = delete;

	~CodeScanGuard_T ()
	{
		if (Job != nullptr)
		{
			Job->bFinished.store(true, std::memory_order_release);
		}
	}

	std::shared_ptr<CodeScanJob_T> Job;
};


// How long after a scan that could not read a file the next one begins: longer each time, until one could, as nothing tells
// when a program lets go of a file.
constexpr std::chrono::milliseconds kFirstRetry { 250 };
constexpr std::chrono::milliseconds kLastRetry { 30'000 };
}


struct CodeUses_T::Impl_T
{
	void Start ()
	{
		Job = std::make_shared<CodeScanJob_T>();
		Job->Folders = Registry.GetSourceDirs();
		Job->Before = Scan;
		bWanted = false;
		RetryAt.reset();
		Pool.Submit(jobs::EWorkPriority::Low, CancelGroup, [guard = CodeScanGuard_T(Job)] ()
		{
			CodeScanJob_T& job = *guard.Job;
			job.Scan = ScanCodeFiles(job.Folders, job.Before.get());
			job.bRan.store(!jobs::CWorkerPool::IsCancelled(), std::memory_order_release);
		});
	}

	// What the worker finished becomes Scan; false when it finished nothing.
	bool Take ()
	{
		if (Job == nullptr || !Job->bFinished.load(std::memory_order_acquire))
		{
			return false;
		}
		const std::shared_ptr<CodeScanJob_T> job = std::move(Job);
		if (!job->bRan.load(std::memory_order_acquire))
		{
			bWanted = true;   // dropped by a drain
			return false;
		}
		const Clock_T::time_point now = Clock_T::now();
		if (job->Scan.Unread.empty())
		{
			RetryDelay = kFirstRetry;
		}
		else
		{
			RetryAt = now + RetryDelay;
			RetryDelay = std::min(2 * RetryDelay, kLastRetry);
		}
		NoteUnread(job->Scan.Unread, job->Began, now);
		Scan = std::make_shared<const CodeScan_D>(std::move(job->Scan));
		return true;
	}

	// Unread is of a scan that began at Began. One that began sooner after the first that could not read a file, because
	// something else was saved, says nothing new of it.
	void NoteUnread (std::span<const FString> Unread, Clock_T::time_point Began, Clock_T::time_point Now)
	{
		std::map<FString, Clock_T::time_point> since;
		std::vector<FString> still;
		for (const FString& file : Unread)
		{
			const auto known = UnreadSince.find(file);
			since.emplace(file, known != UnreadSince.end() ? known->second : Now);
			if (known != UnreadSince.end() && Began - known->second >= kFirstRetry)
			{
				still.push_back(file);
			}
		}
		UnreadSince = std::move(since);
		bUnreadMoved = bUnreadMoved || still != StillUnread;
		StillUnread = std::move(still);
	}

	// Before the registry's first scan is over it cannot say that a use names nothing.
	void Resolve (bool bNewScan)
	{
		if (Scan == nullptr || !Registry.IsInitialScanComplete())
		{
			return;
		}
		const uint64 content = Registry.GetRevision();
		if (!bNewScan && Snapshot != nullptr && content == ResolvedContent)
		{
			return;
		}
		ResolvedContent = content;
		std::vector<CodeUse_D> uses = ResolveCodeUses(*Scan, Registry.Live());
		const bool bUsesMoved = Snapshot == nullptr || uses != *Snapshot;
		if (bUsesMoved)
		{
			Snapshot = std::make_shared<const std::vector<CodeUse_D>>(std::move(uses));
		}
		if (std::exchange(bUnreadMoved, false) || bUsesMoved)
		{
			++Revision;
		}
	}

	CAssetRegistry& Registry;
	jobs::CWorkerPool& Pool;
	uint64 CancelGroup = 0u;
	std::shared_ptr<CodeScanJob_T> Job;
	bool bWanted = true;   // the files may say something else than Scan
	std::optional<Clock_T::time_point> RetryAt;
	std::chrono::milliseconds RetryDelay = kFirstRetry;
	std::shared_ptr<const CodeScan_D> Scan;
	std::map<FString, Clock_T::time_point> UnreadSince;   // the end of the first scan that could not read it
	std::vector<FString> StillUnread;
	bool bUnreadMoved = false;   // Revision does not count what StillUnread is now
	std::shared_ptr<const std::vector<CodeUse_D>> Snapshot;
	uint64 Revision = 0u;
	uint64 ResolvedContent = 0u;   // the registry's revision that Snapshot is of
	bool bQuiesced = false;        // from then on neither Registry nor Pool is touched
};


CodeUses_T::CodeUses_T (CAssetRegistry& InRegistry, jobs::CWorkerPool& InPool)
	: Impl(new Impl_T { InRegistry, InPool, InPool.CreateCancelGroup() })
{
	frt_assert(InPool.IsOwnerThread());
}

CodeUses_T::~CodeUses_T ()
{
	Quiesce();
}

void CodeUses_T::OnSourcesChanged (std::span<const SFileChange> Changes)
{
	frt_assert(Impl->bQuiesced || Impl->Pool.IsOwnerThread());
	const auto isCode = [] (const std::filesystem::path& Path)
	{
		return IsCodeFileName(FString::FromPath(Path.filename()));
	};
	if (std::any_of(Changes.begin(), Changes.end(), [&isCode] (const SFileChange& Change)
		{
			return Change.bDirectory || Change.Kind == EFileChange::Rescan || isCode(Change.Path) || isCode(Change.OldPath);
		}))
	{
		Impl->bWanted = true;
		Impl->RetryDelay = kFirstRetry;
	}
}

void CodeUses_T::Pump ()
{
	Impl_T& s = *Impl;
	if (s.bQuiesced || s.Registry.IsQuiesced())
	{
		return;
	}
	frt_assert(s.Pool.IsOwnerThread());
	const bool bNewScan = s.Take();
	if (s.Job == nullptr && (s.bWanted || (s.RetryAt.has_value() && Clock_T::now() >= *s.RetryAt)))
	{
		s.Start();
	}
	s.Resolve(bNewScan);
}

void CodeUses_T::Quiesce ()
{
	Impl_T& s = *Impl;
	if (s.bQuiesced)
	{
		return;
	}
	frt_assert(s.Pool.IsOwnerThread());
	s.bQuiesced = true;
	(void)s.Pool.Cancel(s.CancelGroup);
	// What no worker has begun is dropped already (its guard says finished); what one reads is waited for.
	(void)s.Pool.PumpUntil([&s] { return s.Job == nullptr || s.Job->bFinished.load(std::memory_order_acquire); });
	s.Job.reset();
}

std::vector<CodeUse_D> CodeUses_T::FindUsesOf (const SAssetId& Asset) const
{
	std::vector<CodeUse_D> uses;
	if (Impl->Snapshot != nullptr && Asset.IsValid())
	{
		std::copy_if(
			Impl->Snapshot->begin(), Impl->Snapshot->end(), std::back_inserter(uses), [&Asset] (const CodeUse_D& Use)
		{
			return Asset.IsMainAsset() ? Use.Resolved.Guid == Asset.Guid : Use.Resolved == Asset;
		});
	}
	return uses;
}

std::shared_ptr<const std::vector<CodeUse_D>> CodeUses_T::GetSnapshot () const
{
	return Impl->Snapshot;
}

CodeReading_D CodeUses_T::GetReading () const
{
	return Impl->bQuiesced ? CodeReading_D {} : CodeReading_D { Impl->Registry.GetSourceDirs(), Impl->Scan };
}

uint64 CodeUses_T::GetRevision () const
{
	return Impl->Revision;
}

std::span<const FString> CodeUses_T::GetUnread () const
{
	return Impl->Scan != nullptr ? std::span<const FString>(Impl->Scan->Unread) : std::span<const FString>();
}

std::span<const FString> CodeUses_T::GetStillUnread () const
{
	return Impl->StillUnread;
}

std::optional<hash::SContentHash> CodeUses_T::GetScannedHash (FStringView File) const
{
	if (Impl->Snapshot == nullptr)
	{
		return std::nullopt;
	}
	const auto found = Impl->Scan->Files.find(FString(File));
	return found != Impl->Scan->Files.end() ? std::optional(found->second.Hash) : std::nullopt;
}

CodePinResult_D PinCodeUses (
	const CodeUses_T& Uses,
	const CRegistryView& View,
	std::span<const AssetCommandItem_D> Items)
{
	const std::shared_ptr<const std::vector<CodeUse_D>> uses = Uses.GetSnapshot();
	std::vector<CodePin_D> pins;
	CodePinResult_D refused;
	for (const AssetCommandItem_D& item : Items)
	{
		const std::optional<CodePlace_D> place = ParsePlace(item.From);
		const auto isThere = [&place] (const CodeUse_D& Use)
		{
			return place.has_value() && Use.Line == place->Line && Use.Column == place->Column
				&& Use.File.FoldCase() == place->File;
		};
		const auto use =
			uses != nullptr ? std::find_if(uses->begin(), uses->end(), isThere) : decltype(uses->begin()) {};
		if (uses == nullptr || use == uses->end())
		{
			SDiagnostic& problem = refused.Refused.emplace_back();
			problem.Message = FString::Format(
				"there is no FRT_ASSET at '{}' that can be changed: if the file has changed, try again",
				ToDisplayText(item.From));
			continue;
		}
		if (use->Resolved.IsValid() ? use->Resolved != item.Asset : !item.To.IsEmpty() && use->Path != item.To)
		{
			const std::optional<SAssetData> named = FindCodeTarget(View, *use);
			refused.Refused.push_back(RefusePin(
				*use,
				FString::Format(
					"the FRT_ASSET here names '{}' and not the asset that it was to get: if the file has changed, try again",
					ToDisplayText(named.has_value() ? named->MountPath : use->Path))));
			continue;
		}
		pins.push_back(CodePin_D { *use, *Uses.GetScannedHash(use->File), item.Asset });
	}
	// As with the pins of one file: a wrong place says that the table is of another state than whoever chose the items.
	return refused.Refused.empty() ? PinCodeUses(View, pins) : refused;
}
}
#endif
