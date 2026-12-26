#include "Assets/Meta/AssetCommands.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <utility>
#include <vector>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Meta/AssetCommandPlanners.h"
#include "Assets/Meta/MetaPaths.h"
#include "Reflect/DataTree.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeRegistry.h"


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


SAssetCommandResult RunAssetOp (CAssetWriter& Writer, SAssetOp Op)
{
	SAssetCommandResult result;
	result.Op = std::move(Op);
	result.Vcs = Writer.Run(result.Op, result.Report);
	if (result.Vcs.Error == EVcsError::None)
	{
		return result;
	}
	const FStringView subject = result.Op.Steps.empty() ? FStringView() : GetSubjectAsset(result.Op.Steps.front().Path);
	if (result.Report.bStale)
	{
		// Not a refusal: the disk moved on since the plan, and the caller plans again from what is there now.
		const FStringView changed =
			!result.Report.Changed.empty() ? GetSubjectAsset(result.Report.Changed.front()) : subject;
		result.Problems.push_back(MakeProblem(
			Writer, ESeverity::Warning, 0u, changed,
			FString::Format("'{}' was not run as planned: {}", result.Op.Verb, result.Vcs.Message)));
	}
	else if (result.Report.bRefusedByVcs)
	{
		const FStringView outcome = result.Report.bChangedDisk
			? "the files are written and the operation is left for start-up to finish"
			: "nothing was written";
		result.Problems.push_back(MakeProblem(
			Writer, ESeverity::Error, Vcs002, subject,
			FString::Format(
				"the version control system refused '{}' ({}): {}; {}", result.Op.Verb,
				enum_::ToString(result.Vcs.Error), result.Vcs.Message, outcome)));
	}
	else
	{
		result.Problems.push_back(MakeProblem(
			Writer, ESeverity::Error, 0u, subject,
			FString::Format("'{}' failed: {}", result.Op.Verb, result.Vcs.Message)));
	}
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
FString DescribeAssetCommand (const SAssetCommand& Command)
{
	const reflect::SReflectedEdit& edit = Command.Edit;
	const FStringView path = edit.FieldPath.IsEmpty() ? FStringView("the whole value") : edit.FieldPath.View();
	switch (edit.Op)
	{
		case reflect::EReflectedEditOp::Set: return FString::Format("Set {}", path);
		case reflect::EReflectedEditOp::Reset: return FString::Format("Reset {}", path);
		case reflect::EReflectedEditOp::AddKey: return FString::Format("Add {}", path);
		case reflect::EReflectedEditOp::RemoveKey: return FString::Format("Remove {}", path);
		case reflect::EReflectedEditOp::MoveItem: return FString::Format("Move {} to {}", path, edit.ToIndex);
	}
	return FString(path);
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
