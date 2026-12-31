#include "Assets/Meta/AssetCommands.h"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <utility>
#include <vector>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Meta/AssetCommandPlanners.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Meta/OpSummary.h"
#include "Assets/Meta/OpUndo.h"
#include "Assets/Registry/RegistryView.h"
#include "Platform/FileSystem.h"
#include "Reflect/DataTree.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeRegistry.h"
#include "Unicode/DisplayText.h"


namespace frt::assets
{
namespace
{
// The asset a problem with Path is about: a meta's source.
[[nodiscard]] FStringView GetSubjectAsset (FStringView Path)
{
	const std::optional<FStringView> source = GetMetaSource(Path);
	return source.has_value() ? *source : Path;
}

// The asset that Message, why Op failed, names a file of; one that names none is about the first.
[[nodiscard]] FStringView FindSubject (const SAssetOp& Op, FStringView Message)
{
	for (const SAssetOpStep& step : Op.Steps)
	{
		for (const FString* path : { &step.Path, &step.ToPath })
		{
			if (!path->IsEmpty() && Message.Contains(FString::Format("'{}'", ToDisplayText(*path))))
			{
				return GetSubjectAsset(*path);
			}
		}
	}
	return Op.Steps.empty() ? FStringView() : GetSubjectAsset(Op.Steps.front().Path);
}
}


std::optional<SResolved> ResolveIn (const CAssetWriter& Writer, FStringView MountPath)
{
	const CMountTable* mounts = Writer.GetMounts();
	FStringView mountName;
	FStringView relative;
	if (mounts == nullptr || !IsWellFormedMountPath(MountPath) || !SplitMountPath(MountPath, mountName, relative)
		|| relative.IsEmpty() || Writer.FindProvider(MountPath) == nullptr)
	{
		return std::nullopt;
	}
	SResolved resolved;
	resolved.Mount = mounts->Find(mountName);
	const std::optional<std::filesystem::path> absolute = mounts->FromMountPath(MountPath);
	if (resolved.Mount == nullptr || !absolute.has_value())
	{
		return std::nullopt;
	}
	resolved.Absolute = *absolute;
	resolved.Relative = FString(relative);
	return resolved;
}

SDiagnostic MakeProblem (
	const CAssetWriter& Writer,
	ESeverity Severity,
	uint32 Code,
	FStringView Subject,
	FString Message)
{
	SDiagnostic problem;
	problem.Severity = Severity;
	problem.Code = Code;
	problem.Subject = FString(Subject);
	if (const std::optional<SResolved> resolved = ResolveIn(Writer, Subject))
	{
		problem.File = resolved->Mount->GetSourceFile(resolved->Relative);
	}
	problem.Message = std::move(Message);
	return problem;
}

SAssetOp MakeOp (FStringView Verb)
{
	SAssetOp op;
	op.Id = SGuid::NewRandom();
	op.Verb = FString(Verb);
	return op;
}

SAssetOpStep MakeStep (EAssetOpStep Kind, FStringView Path, FStringView ToPath)
{
	SAssetOpStep step;
	step.Kind = Kind;
	step.Path = FString(Path);
	step.ToPath = FString(ToPath);
	return step;
}

FString ExplainGoneAsset (const CRegistryView& View, const SGuid& Guid)
{
	const std::optional<SRecordId> record = Guid.IsValid() ? View.Find(SAssetId { Guid, 0u }) : std::nullopt;
	SAssetData data;
	if (!record.has_value() || !View.GetRecord(*record, data))
	{
		return FString::Format("the asset {} is not here any more", Guid.ToString());
	}
	return data.Id.Guid != Guid
		? FString::Format(
			"the asset {} is not here any more: it was made into '{}'", Guid.ToString(),
			unicode::ToDisplayText(data.MountPath))
		: FString();
}


bool SAssetCommandResult::IsOk () const noexcept
{
	if (Vcs.Error != EVcsError::None)
	{
		return false;
	}
	for (const SDiagnostic& problem : Problems)
	{
		if (problem.Severity == ESeverity::Error)
		{
			return false;
		}
	}
	return true;
}


SDiagnostic MakeNotAddedProblem (const CMountTable& Mounts, FStringView Verb, const SAssetWriteReport& Report)
{
	const std::vector<FString>& files = Report.NotAdded;
	const FString& file = files.front();
	SDiagnostic problem;
	problem.Severity = ESeverity::Warning;
	problem.Code = Vcs003;
	problem.Subject = FString(GetSubjectAsset(file));
	FStringView mountName;
	FStringView relative;
	const SMount* const mount = SplitMountPath(file, mountName, relative) ? Mounts.Find(mountName) : nullptr;
	problem.File = mount != nullptr ? mount->GetSourceFile(relative) : FString();
	problem.Message = FString::Format(
		"'{}' is done, but the version control system did not take '{}'{}: {}", Verb, ToDisplayText(file),
		files.size() > 1u ? FString::Format(" and {} more", files.size() - 1u) : FString(), Report.AddRefusal);
	return problem;
}


SAssetCommandResult RunAssetOp (CAssetWriter& Writer, SAssetOp Op, bool bKeepsUndo)
{
	SAssetCommandResult result;
	result.Op = std::move(Op);
	result.Vcs = Writer.Run(result.Op, result.Report);
	// While a command is at work, nobody can say which files it leaves: whoever empties the folder at the end looks then.
	if (!bKeepsUndo && !result.Report.bLeftUnfinished && !result.Report.bStoppedByVcs)
	{
		(void)RemoveUndoFolder(Writer.GetOwnerRoot(), GetUndoFolder(Writer.GetOwnerRoot(), result.Op.Id));
	}
	// What a command has taken away on the way, and where it is by now.
	const auto addLeft = [&Writer, &result]
	{
		SAssetWriteReport left;
		left.Kept = result.Report.Kept;
		left.LoneMetas = result.Report.LoneMetas;
		for (const LeftFile_D& file : ListLeft(left))
		{
			result.Problems.push_back(
				MakeProblem(Writer, ESeverity::Warning, 0u, GetSubjectAsset(file.Path), file.Why));
		}
	};
	if (result.Vcs.Error == EVcsError::None)
	{
		if (!result.Report.NotAdded.empty())
		{
			// Done all the same: the files are right and stay, and the person adds them.
			result.Problems.push_back(MakeNotAddedProblem(*Writer.GetMounts(), result.Op.Verb, result.Report));
		}
		addLeft();
		return result;
	}
	if (result.Report.bLeftUnfinished && result.Report.bAsksPerson)
	{
		result.Problems = ListStoppedOp(result.Report);
		return result;
	}
	const FStringView subject = result.Op.Steps.empty() ? FStringView() : GetSubjectAsset(result.Op.Steps.front().Path);
	// That the journal still has it: without the editor's Retry and Abandon this is all that says so.
	const FString left = !result.Report.bLeftUnfinished ? FString()
		: result.Report.bChangedDisk ? FString("; a part of it is done, and the rest is left for start-up to finish")
		: FString::Format("; {}; the operation is left for start-up to finish", result.Report.WhyUnfinished);
	if (result.Report.bStale)
	{
		// Not a refusal: the disk moved on since the plan, and the caller plans again from what is there now.
		const FStringView changed =
			!result.Report.Changed.empty() ? GetSubjectAsset(result.Report.Changed.front()) : subject;
		result.Problems.push_back(MakeProblem(
			Writer, ESeverity::Warning, 0u, changed,
			FString::Format("'{}' was not run as planned: {}{}", result.Op.Verb, result.Vcs.Message, left)));
	}
	else if (!result.Report.ReadOnly.empty() && !result.Report.bLeftUnfinished)
	{
		// Nobody has refused anything: the files are so.
		for (const FString& file : result.Report.ReadOnly)
		{
			result.Problems.push_back(MakeProblem(
				Writer, ESeverity::Error, Vcs002, file,
				FString::Format("'{}' is read-only", unicode::ToDisplayText(GetMountPathLeaf(file)))));
		}
	}
	else if (result.Report.bRefusedByVcs)
	{
		const FStringView outcome = left.IsEmpty() ? FStringView("; nothing was written") : left.View();
		result.Problems.push_back(MakeProblem(
			Writer, ESeverity::Error, Vcs002, subject,
			FString::Format(
				"the version control system refused '{}' ({}): {}{}", result.Op.Verb, enum_::ToString(result.Vcs.Error),
				result.Vcs.Message, outcome)));
	}
	else
	{
		result.Problems.push_back(MakeProblem(
			Writer, ESeverity::Error, 0u, FindSubject(result.Op, result.Vcs.Message), result.Vcs.Message + left));
	}
	addLeft();
	return result;
}


namespace
{
/**
 * Plan, then run; planned once more when the writer first finished an earlier op that changed the disk this plan read
 * (SAssetWriteReport::RolledForward). A plan that went stale for any other reason is reported as it is: the person runs
 * the command again on what is there now.
 */
template <typename FPlan>
[[nodiscard]] SAssetCommandResult PlanAndRun (CAssetWriter& Writer, const FPlan& Plan)
{
	SAssetCommandResult result;
	for (uint32 attempt = 0u; attempt < 2u; ++attempt)
	{
		result = SAssetCommandResult();
		SAssetOp op;
		std::vector<SDiagnostic> problems;
		if (!Plan(op, problems))
		{
			result.Problems = std::move(problems);
			result.Vcs = { EVcsError::Failed, result.Problems.empty() ? FString() : result.Problems.back().Message };
			return result;
		}
		result = RunAssetOp(Writer, std::move(op));
		result.Problems.insert(result.Problems.begin(), problems.begin(), problems.end());
		if (!result.Report.bStale || result.Report.RolledForward.empty())
		{
			break;
		}
	}
	return result;
}
}


SAssetCommandResult CreateMeta (CAssetWriter& Writer, const SCreateMetaRequest& Request)
{
	return PlanAndRun(Writer, [&] (SAssetOp& Op, std::vector<SDiagnostic>& Problems)
	{
		return PlanCreateMeta(Writer, Request, Op, Problems);
	});
}

SAssetCommandResult MoveAssets (CAssetWriter& Writer, std::span<const SAssetMove> Moves)
{
	return PlanAndRun(
		Writer,
		[&] (SAssetOp& Op, std::vector<SDiagnostic>& Problems) { return PlanMoveAssets(Writer, Moves, Op, Problems); });
}

SAssetCommandResult DeleteAssets (CAssetWriter& Writer, std::span<const SAssetDelete> Deletes)
{
	return PlanAndRun(Writer, [&] (SAssetOp& Op, std::vector<SDiagnostic>& Problems)
	{
		return PlanDeleteAssets(Writer, Deletes, Op, Problems);
	});
}
}


namespace frt::assets
{
namespace
{
[[nodiscard]] FString DescribeEdit (const reflect::SReflectedEdit& Edit)
{
	const FStringView path = Edit.FieldPath.IsEmpty() ? FStringView("the whole value") : Edit.FieldPath.View();
	switch (Edit.Op)
	{
		case reflect::EReflectedEditOp::Set: return FString::Format("Set {}", path);
		case reflect::EReflectedEditOp::Reset: return FString::Format("Reset {}", path);
		case reflect::EReflectedEditOp::AddKey: return FString::Format("Add {}", path);
		case reflect::EReflectedEditOp::RemoveKey: return FString::Format("Remove {}", path);
		case reflect::EReflectedEditOp::MoveItem: return FString::Format("Move {} to {}", path, Edit.ToIndex);
	}
	return FString(path);
}

// The name of the one thing among Count, "3 assets" of several. No name is known where a caller gave none.
[[nodiscard]] FString DescribeThings (size_t Count, FStringView Path, FStringView One, FStringView Many)
{
	if (Count > 1u)
	{
		return FString::Format("{} {}", Count, Many);
	}
	return Path.IsEmpty() ? FString(One) : unicode::ToDisplayText(GetMountPathLeaf(Path));
}
}


FString DescribeAssetCommand (const SAssetCommand& Command)
{
	const std::vector<AssetCommandItem_D>& items = Command.Items;
	const size_t count = items.size();
	const FStringView from = items.empty() ? FStringView() : items.front().From.View();
	const FStringView to = items.empty() ? FStringView() : items.front().To.View();
	const bool bAssetsOnly =
		std::ranges::all_of(items, [] (const AssetCommandItem_D& Item) { return Item.Asset.IsValid(); });
	const FString things =
		DescribeThings(count, from, bAssetsOnly ? "an asset" : "an item", bAssetsOnly ? "assets" : "items");
	const FString made = DescribeThings(count, to, "a file", "files");
	switch (Command.Kind)
	{
		case AssetCommandKind_E::Edit: return DescribeEdit(Command.Edit);
		case AssetCommandKind_E::SetMeta:
			return bAssetsOnly && GetMetaSource(from).has_value()
				? FString::Format("Replace settings with those of {}", DescribeThings(count, from, "a meta", "metas"))
				: FString::Format("{} of {}", DescribeEdit(Command.Edit), things);
		case AssetCommandKind_E::AddRow: return FString::Format("Add {}", DescribeThings(count, to, "a row", "rows"));
		case AssetCommandKind_E::RenameRow:
			return FString::Format(
				"Rename {} to {}", DescribeThings(count, from, "a row", "rows"), unicode::ToDisplayText(to));
		case AssetCommandKind_E::DuplicateRows:
			return FString::Format("Duplicate {}", DescribeThings(count, from, "a row", "rows"));
		case AssetCommandKind_E::DeleteRows:
			return FString::Format("Delete {}", DescribeThings(count, from, "a row", "rows"));
		case AssetCommandKind_E::ImportCsv:
		case AssetCommandKind_E::Import:
		{
			// A file on disk, with whatever separators its path has.
			const FString name = FString::FromPath(from.ToPath().filename());
			return FString::Format("Import {}", DescribeThings(count, name, "a file", "files"));
		}
		case AssetCommandKind_E::Save:
			return FString::Format("Save {}", DescribeThings(count, from, "the changes", "files"));
		case AssetCommandKind_E::Create: return FString::Format("Create {}", made);
		case AssetCommandKind_E::NewFolder:
			return FString::Format("Create {}", DescribeThings(count, to, "a folder", "folders"));
		case AssetCommandKind_E::Move:
		{
			if (count != 1u || from.IsEmpty())
			{
				return FString::Format("Move {}", things);
			}
			const FString name = unicode::ToDisplayText(GetMountPathLeaf(to));
			if (GetMountPathParent(from) == GetMountPathParent(to))
			{
				return FString::Format("Rename {} to {}", things, name);
			}
			const FString place = unicode::ToDisplayText(GetMountPathLeaf(GetMountPathParent(to)));
			return GetMountPathLeaf(from) == GetMountPathLeaf(to)
				? FString::Format("Move {} to {}", things, place)
				: FString::Format("Move {} to {} as {}", things, place, name);
		}
		case AssetCommandKind_E::Duplicate: return FString::Format("Duplicate {}", things);
		case AssetCommandKind_E::Delete: return FString::Format("Delete {}", things);
		case AssetCommandKind_E::Consolidate: return FString::Format("Replace and delete {}", things);
		case AssetCommandKind_E::ReplaceReferences:
			return from.IsEmpty()
				? FString("Replace the references")
				: FString::Format("Replace the references in {}", DescribeThings(count, from, "a file", "files"));
		case AssetCommandKind_E::RefreshReferences: return FString::Format("Refresh the references of {}", things);
		case AssetCommandKind_E::PruneAliases:
			return from.IsEmpty() ? FString("Remove the aliases")
				: count == 1u ? FString("Remove an alias")
				: FString::Format("Remove {} aliases", count);
		case AssetCommandKind_E::ExtractMaterials:
			return FString::Format("Extract {}", DescribeThings(count, from, "a material", "materials"));
		case AssetCommandKind_E::ConfirmRename:
			return count > 1u
				? FString::Format("Confirm {} renames", count)
				: FString::Format(
					"Confirm the rename of {} to {}", unicode::ToDisplayText(from), unicode::ToDisplayText(to));
		case AssetCommandKind_E::ConvertTable: return FString::Format("Convert {}", things);
		case AssetCommandKind_E::Repair:
			return FString::Format(
				"Repair {}",
				DescribeThings(
					Command.Repairs.size(),
					Command.Repairs.empty() ? FStringView() : Command.Repairs.front().Path.View(), "an asset",
					"assets"));
		case AssetCommandKind_E::RetryOperation: return FString::Format("Finish the operation in {}", from);
		case AssetCommandKind_E::AbandonOperation: return FString::Format("End the operation in {}", from);
		case AssetCommandKind_E::PinCodeUse:
			return count > 1u ? FString::Format("Pin {} uses in the code", count) : FString("Pin a use in the code");
		case AssetCommandKind_E::Rebuild: return FString::Format("Rebuild {}", things);
		case AssetCommandKind_E::RetryBuild: return FString::Format("Build {} again", things);
		case AssetCommandKind_E::EditSource: return FString::Format("Open {}", things);
		case AssetCommandKind_E::CheckOut: return FString::Format("Check out {}", things);
	}
	return FString(enum_::ToString(Command.Kind));
}


namespace
{
[[nodiscard]] reflect::CDataTree MakeEditScalar (
	FStringView Text,
	reflect::EScalarStyle Style = reflect::EScalarStyle::Plain)
{
	reflect::CDataTree out;
	reflect::CDataTreeBuilder builder;
	(void)builder.Scalar(Text, Style, 0u, 0u);
	(void)builder.Finish(out);
	return out;
}

[[nodiscard]] reflect::CDataTree MakeEditNull ()
{
	reflect::CDataTree out;
	reflect::CDataTreeBuilder builder;
	(void)builder.Null(0u, 0u);
	(void)builder.Finish(out);
	return out;
}

[[nodiscard]] reflect::CDataTree MakeEditEmpty (bool bSequence)
{
	reflect::CDataTree out;
	reflect::CDataTreeBuilder builder;
	(void)(bSequence ? builder.BeginSequence(0u, 0u) : builder.BeginMap(0u, 0u));
	(void)builder.End();
	(void)builder.Finish(out);
	return out;
}
}


reflect::CDataTree MakeDefaultEditValue (reflect::TypeId Type)
{
	using reflect::EKind;
	const reflect::STypeInfo* info = reflect::CTypeRegistry::Get().Get(Type);
	if (info == nullptr)
	{
		return MakeEditNull();
	}
	switch (info->Kind)
	{
		case EKind::Bool: return MakeEditScalar("false");
		case EKind::Int8:
		case EKind::Int16:
		case EKind::Int32:
		case EKind::Int64:
		case EKind::UInt8:
		case EKind::UInt16:
		case EKind::UInt32:
		case EKind::UInt64:
		case EKind::Float:
		case EKind::Double:
		{
			FString text;
			reflect::AppendScalarText(text, info->Kind, 0u);
			return MakeEditScalar(text);
		}
		case EKind::String: return MakeEditScalar("", reflect::EScalarStyle::DoubleQuoted);
		case EKind::Enum:
		{
			if (info->EnumEntries.empty())
			{
				return MakeEditNull();
			}
			const auto zero = std::find_if(
				info->EnumEntries.begin(), info->EnumEntries.end(),
				[] (const reflect::SEnumEntryInfo& Entry) { return Entry.Value == 0; });
			return MakeEditScalar(zero != info->EnumEntries.end() ? zero->Name : info->EnumEntries.front().Name);
		}
		case EKind::Flags:
		case EKind::Array: return MakeEditEmpty(true);
		case EKind::Struct:
		case EKind::StringMap: return MakeEditEmpty(false);
		case EKind::Custom:
		{
			if (info->Desc == nullptr || info->Desc->Construct == nullptr || info->Size == 0u)
			{
				return MakeEditNull();
			}
			std::vector<std::max_align_t> storage(
				(info->Size + sizeof(std::max_align_t) - 1u) / sizeof(std::max_align_t));
			void* object = storage.data();
			info->Desc->Construct(object);
			reflect::CDataTree out;
			(void)reflect::WriteTree(Type, object, nullptr, out);
			if (info->Desc->Destruct != nullptr)
			{
				info->Desc->Destruct(object);
			}
			return out.IsEmpty() ? MakeEditNull() : out;
		}
		default: return MakeEditNull();
	}
}
}
