#include "Assets/Pipeline/BuildServiceImpl.h"

#if FRT_WITH_DEV_TOOLS
#include <algorithm>
#include <cmath>
#include <tuple>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/MountPaths.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Assets/Pipeline/Rules.h"


namespace frt::assets
{
namespace
{
std::optional<SAssetId64> ParseStepKey (FStringView Key)
{
	const std::optional<SAssetId64> asset = ParseStoreKey(Key);
	return asset ? asset : ParseTranslateKey(Key);
}

// The asset that a step's id names: "<guid>" or "<guid>#<sub-id>" (MakePlan).
std::optional<SAssetId64> ParseStepAsset (FStringView Asset)
{
	FStringView sub = Asset;
	const std::optional<SGuid> guid = SGuid::Parse(sub.ConsumeToken('#'));
	const std::optional<SAssetId64> subId = sub.IsEmpty() ? SAssetId64 {} : ParseStoreKey(FString::Format("A:{}", sub));
	return guid && subId ? std::optional<SAssetId64>(MakeAssetId64(SAssetId { *guid, subId->Value })) : std::nullopt;
}

// "<CODE> " off the front of Text; 0 when it begins with none.
uint32 ConsumeCode (FStringView& Text, FStringView Separator)
{
	const uint32 end = Text.Find(Separator);
	const std::optional<uint32> code =
		end != FStringView::NotFound ? EncodeDiagnosticCode(Text.Left(end)) : std::nullopt;
	if (code)
	{
		Text = Text.RightChop(end + Separator.Len());
	}
	return code.value_or(0u);
}

// "[<CODE> ]<severity>[ <field path>]: <message>"; nullopt for a line of another form.
std::optional<SDiagnostic> ParseFailureLine (FStringView Line)
{
	SDiagnostic problem;
	FStringView rest = Line;
	problem.Code = ConsumeCode(rest, " ");
	constexpr ESeverity kSeverities[] = { ESeverity::Error, ESeverity::Warning, ESeverity::Info };
	const auto severity = std::find_if(
		std::begin(kSeverities), std::end(kSeverities),
		[&rest] (ESeverity Severity) { return rest.RemoveFromStart(GetSeverityName(Severity)); });
	const uint32 colon = rest.Find(": ");
	if (severity == std::end(kSeverities) || colon == FStringView::NotFound || (colon > 0u && !rest.StartsWith(' ')))
	{
		return std::nullopt;
	}
	problem.Severity = *severity;
	FStringView message = rest.RightChop(colon + 2u);
	if (colon > 0u)
	{
		problem.FieldPath = rest.Mid(1u, colon - 1u);
	}
	else if (message.RemoveFromStart("build step "))
	{
		// The service's own (CStepRunner::Fail): which step it was, then why, which may begin with a code.
		const uint32 why = message.Find(": ");
		message = why != FStringView::NotFound ? message.RightChop(why + 2u) : message;
		const uint32 code = problem.Code == 0u ? ConsumeCode(message, ": ") : problem.Code;
		problem.Code = code != 0u ? code : Build001;
	}
	problem.Message = message;
	return problem;
}

// What the service says of a step, or of Subject, which has none, in a line without a severity.
void DescribePlainLine (FStringView Line, FStringView Subject, SDiagnostic& Out)
{
	(void)Line.RemoveFromStart(FString::Format("{}: ", Subject));   // why it has no step (MakePlan)
	Out.Code = ConsumeCode(Line, ": ");
	Out.Code = Out.Code != 0u ? Out.Code : Build001;
	const bool bCrashed = Line.StartsWith("build step ") && Line.Contains(" crashed its process when it last ran: ");
	Out.Message = bCrashed ? FStringView(kCrashedStepWhy) : Line;
}

// The whole log of an external tool's run, which the step reports whatever came of it.
bool IsToolLog (const SDiagnostic& Problem)
{
	const FStringView title = Problem.Message.View().Left(Problem.Message.View().Find('\n'));
	return Problem.Severity == ESeverity::Info && Problem.Code == 0u && title.Contains(" log for /")
		&& title.EndsWith(':');
}

void PutErrorsFirst (std::vector<SDiagnostic>& Problems)
{
	std::stable_sort(
		Problems.begin(), Problems.end(),
		[] (const SDiagnostic& A, const SDiagnostic& B) { return A.Severity > B.Severity; });
}

// The rules of the files in a folder, from its rule files as the registry read them last: CRulesEngine::OpenFolderScope lists
// and reads every folder on the way, which is no work for the main thread.
std::shared_ptr<const SScanScope> FindFolderScope (const CRulesEngine& Rules, FStringView FolderMountPath)
{
	std::vector<SDiagnostic> ignored;
	uint64 rulesHash = 0u;
	std::shared_ptr<const SScanScope> scope;
	for (uint32 end = 0u; end < FolderMountPath.Len();)
	{
		end = (std::min)(FolderMountPath.Find('/', end + 1u), FolderMountPath.Len());   // NotFound is the largest
		const FStringView folder = FolderMountPath.Left(end);
		scope = Rules.EnterFolderCached(scope ? scope : Rules.OpenScope(folder, ignored), folder, rulesHash, ignored);
	}
	return scope;
}

/**
 * What a failed step says (DescribeDiagnostic's texts, the build service's "error: build step X: why", an external tool's) as
 * diagnostics about Subject, the errors first. Lines that begin none continue the message before them. What the service says by
 * itself has code BUILD001. Beside a reason, "the X builder failed" and the log of the tool's whole run are left out.
 */
std::vector<SDiagnostic> ParseFailureLines (std::span<const FString> Lines, FStringView Subject)
{
	std::vector<SDiagnostic> problems;
	for (const FString& text : Lines)
	{
		bool bReported = false;   // text is one diagnostic, whatever its message's lines look like
		for (const FStringView line : text.View().Lines())
		{
			std::optional<SDiagnostic> problem = bReported ? std::nullopt : ParseFailureLine(line);
			bReported = bReported || (problem && line.GetData() == text.GetData());
			if (!problem && !problems.empty())
			{
				problems.back().Message.AppendFormat("\n{}", line);
				continue;
			}
			if (!problem)
			{
				DescribePlainLine(line, Subject, problem.emplace());
			}
			problem->Subject = Subject;
			if (std::find(problems.begin(), problems.end(), *problem) == problems.end())
			{
				problems.push_back(std::move(*problem));
			}
		}
	}
	const auto isReason = [] (const SDiagnostic& Problem)
	{
		return Problem.Severity == ESeverity::Error
			&& !(Problem.Message.StartsWith("the ") && Problem.Message.EndsWith(" builder failed"));
	};
	if (std::any_of(problems.begin(), problems.end(), isReason))
	{
		std::erase_if(problems, [&isReason] (const SDiagnostic& Problem)
		{
			return IsToolLog(Problem) || (Problem.Severity == ESeverity::Error && !isReason(Problem));
		});
	}
	PutErrorsFirst(problems);
	return problems;
}
}


// ---------------- Rebuild ----------------


uint64 CBuildService::Rebuild (SAssetId64 Id)
{
	frt_assert(Impl->Desc.Pool->IsOwnerThread());
	if (Impl->bQuiesced || !Impl->Desc.Registry->Live().Find(Id))
	{
		return 0u;
	}
	const uint64 ticket = ++Impl->RebuildTickets;
	Impl->Rebuilds[ticket].Id = Id;
	Impl->Rebuilds[ticket].Result.bIdentical = true;   // until one of its steps gives other values
	if (FString why; !Impl->StartRebuildStep(ticket, why))
	{
		const SImpl::FailurePart_D failure { FString(), { why } };
		Impl->FinishRebuild(ticket, { &failure, 1u });
	}
	return ticket;
}

RebuildResult_D CBuildService::GetRebuildResult (uint64 Ticket) const
{
	const auto rebuild = Impl->Rebuilds.find(Ticket);
	if (rebuild == Impl->Rebuilds.end())
	{
		return RebuildResult_D { .bUnknown = true };
	}
	if (!rebuild->second.Result.bDone)
	{
		return {};
	}
	rebuild->second.bRead = true;
	return rebuild->second.Result;
}

bool CBuildService::SImpl::StartRebuildStep (uint64 Ticket, FString& OutWhy)
{
	if (bQuiesced)
	{
		OutWhy = "cancelled";
		return false;
	}
	CommitUpstreamRuns();   // their entries first, as Ensure does
	RebuildRequest_D& rebuild = Rebuilds.at(Ticket);
	SPlanResult plan = MakePlan(rebuild.Id, EStepKind::Store);
	if (!rebuild.bTranslated && (plan.bNotYet || (plan.Run && !plan.Run->Plan.TranslateKey.IsEmpty())))
	{
		// A record whose labels are pending has no plan before its export, which may say why it has none.
		const CRegistryView& view = Desc.Registry->Live();
		const std::optional<SRecordId> record = view.Find(rebuild.Id);
		SAssetData owner;
		if (record && view.GetRecord(view.GetOwner(*record), owner))
		{
			if (SPlanResult translate = MakeTranslatePlan(owner.Id64); translate.Run || !plan.bNotYet)
			{
				plan = std::move(translate);
			}
		}
	}
	if (!plan.Run)
	{
		if (!plan.bNotYet || !rebuild.bTranslated)
		{
			OutWhy = plan.Failure.IsEmpty() ? FString("the registry does not know it yet") : plan.Failure;
		}
		return false;
	}
	SStepPlan& p = plan.Run->Plan;
	if (p.Translator != nullptr)
	{
		// A model is rebuilt with all of its parts at once: one import serves them, unless what it reads has changed since it
		// was planned. The registry's revision alone does not say so: another file's save moves it, and so does the analysis
		// that follows each export of a tool. What an import reads is what its recorded entry names, if that was current when
		// the import was planned, and is now.
		const SBuildStateEntry* const current =
			JudgeUpstream(SUpstreamInputName { p.RecordId, true, FStringView() }, 0u);
		for (const auto& [other, request] : Rebuilds)
		{
			if (request.Translate == nullptr || request.Translate->Plan.StepText != p.StepText
				|| request.Translate->Plan.ToolSettings != p.ToolSettings)
			{
				continue;
			}
			const SStepPlan& open = request.Translate->Plan;
			const bool bReadsTheSame = request.bTranslateCurrent && current != nullptr
				&& current->StaticKey == open.Previous->StaticKey && current->Inputs == open.Previous->Inputs;
			if (open.Stamp == p.Stamp || bReadsTheSame)
			{
				rebuild.TranslateOf = other;
				return true;
			}
		}
		rebuild.Translate = plan.Run;
		rebuild.bTranslateCurrent = current != nullptr;
	}
	if (const auto state = Assets.find(rebuild.Id); p.Translator == nullptr && state != Assets.end())
	{
		p.bBypass = state->second.bBypass;
		p.bDeleteRecord = state->second.bDeleteRecord;
		p.DeleteBucket = state->second.DeleteBucket;
		p.DeleteKey = state->second.DeleteKey;
		p.Repair = state->second.Repair;
	}
	p.bRebuild = true;
	p.bRetry = true;
	p.bCommitAsUpstream = true;
	NoteLostKeyBlob(p);
	const FString stepKey = p.Translator != nullptr ? MakeTranslateKey(p.RecordId) : MakeStoreKey(p.Id);
	p.SchedulerKey = FString::Format("R:{}:{}", Ticket, stepKey);
	rebuild.Request = RequestStep(
		plan.Run, EBuildPriority::Visible, [this, Ticket, run = plan.Run] (const SBuildOutcome& Outcome)
	{
		// Before a commit starts another run, which is none of those who wait for this one.
		Rebuilds.at(Ticket).Translate.reset();
		std::vector<uint64> sharing;
		for (auto& [other, request] : Rebuilds)
		{
			if (request.TranslateOf == Ticket)
			{
				request.TranslateOf = 0u;
				sharing.push_back(other);
			}
		}
		CommitRebuildStep(Ticket, *run, Outcome, false);
		for (const uint64 other : sharing)
		{
			CommitRebuildStep(other, *run, Outcome, true);
		}
	});
	return true;
}

void CBuildService::SImpl::CommitRebuildStep (uint64 Ticket, SStepRun& Run, const SBuildOutcome& Outcome, bool bShared)
{
	CommitUpstreamRuns();
	RebuildRequest_D& rebuild = Rebuilds.at(Ticket);
	RebuildResult_D& result = rebuild.Result;
	rebuild.Request = 0u;
	const SStepPlan& plan = Run.Plan;
	std::vector<FailurePart_D> failure;
	FString why;   // no next step can be requested
	if (Outcome.Outcome == EBuildOutcome::Cancelled)
	{
		why = "cancelled";   // its run may still be on a worker, which writes its outcome: not read
	}
	else
	{
		SStepOutcome& out = Run.Outcome;
		Counters.Builds += plan.Translator == nullptr ? out.BuildCount : 0u;
		rebuild.Milliseconds += bShared ? 0.0 : out.BuildMilliseconds;
		if (Outcome.Outcome == EBuildOutcome::Failed)
		{
			// An upstream it could not read is rebuilt, and the step runs again for it, as an asset's own request does.
			ApplyUpstreamRepairs();
			if (Outcome.bRepairable && rebuild.RepairRetries < kMaxUpstreamRepairRetries)
			{
				++rebuild.RepairRetries;
				if (StartRebuildStep(Ticket, why))
				{
					return;
				}
			}
			else
			{
				NoteFailedInputs(Outcome.Diagnostics);
				failure = DescribeFailure(out.Entry.Diagnostics, Outcome.Diagnostics);
			}
		}
		else
		{
			// Of a shared run the first commit did it.
			if (!bShared && out.bIdentical)
			{
				PlanAnew(plan.Translator != nullptr ? MakeTranslateKey(plan.RecordId) : MakeStoreKey(plan.Id), true);
			}
			else if (!bShared)
			{
				ReplaceOutput(plan);
			}
			result.bIdentical = result.bIdentical && out.bIdentical;
			if (!out.Mismatch.IsEmpty())
			{
				SDiagnostic& problem = result.Problems.emplace_back();
				problem.Code = kBuild002;
				problem.Severity = ESeverity::Error;
				problem.Subject = plan.AssetMountPath;
				problem.Message = FString::Format(
					"a second build of the same inputs gave other bytes, which are stored now: the {} is not "
					"deterministic",
					plan.Translator != nullptr
						? FString::Format("{} importer", plan.Translator->GetInfo().Name)
						: FString::Format("{} builder", plan.BuilderName));
			}
			if (plan.Translator != nullptr)
			{
				rebuild.bTranslated = true;
				if (StartRebuildStep(Ticket, why))
				{
					return;
				}
			}
		}
	}
	if (!why.IsEmpty())
	{
		failure.push_back(FailurePart_D { FString(), { why } });
	}
	FinishRebuild(Ticket, failure);
}

void CBuildService::SImpl::FinishRebuild (uint64 Ticket, std::span<const FailurePart_D> Why)
{
	RebuildRequest_D& rebuild = Rebuilds.at(Ticket);
	RebuildResult_D& result = rebuild.Result;
	const FString assetMountPath = NameAsset(rebuild.Id);
	for (SDiagnostic& problem : ParseFailure(Why, assetMountPath))
	{
		result.Problems.push_back(std::move(problem));
	}
	PutErrorsFirst(result.Problems);
	result.bIdentical = result.bIdentical && Why.empty();
	result.bDone = true;
	result.Milliseconds = static_cast<uint32>(std::lround(rebuild.Milliseconds));
	const bool bFailed = std::any_of(
		result.Problems.begin(), result.Problems.end(),
		[] (const SDiagnostic& Problem) { return Problem.Code != kBuild002; });
	log::Info(
		log::Assets, "rebuild of {}: {}, {} ms", assetMountPath,
		result.bIdentical ? "identical" : bFailed ? "failed" : "stored anew", result.Milliseconds);
	// What was read is forgotten soon. Any number of rebuilds may end before somebody looks for the first of them, so that one
	// which nobody has read goes only when so many are left that nobody can be waiting for them.
	constexpr size_t kKeptRead = 64u;
	constexpr size_t kKeptUnread = 1024u;
	for (const bool bRead : { true, false })
	{
		const auto isDone = [bRead] (const auto& Entry)
		{
			return Entry.second.Result.bDone && Entry.second.bRead == bRead;
		};
		const size_t kept = bRead ? kKeptRead : kKeptUnread;
		size_t count = static_cast<size_t>(std::count_if(Rebuilds.begin(), Rebuilds.end(), isDone));
		for (auto it = Rebuilds.begin(); it != Rebuilds.end() && count > kept;)
		{
			const bool bForgotten = isDone(*it) && it->first != Ticket;
			it = bForgotten ? Rebuilds.erase(it) : std::next(it);
			count -= bForgotten ? 1u : 0u;
		}
	}
}

void CBuildService::SImpl::ReplaceOutput (const SStepPlan& Plan)
{
	++OutputsReplaced;
	++BuildsMended;
	const auto makeKey = Plan.Translator != nullptr ? &MakeTranslateKey : &MakeStoreKey;
	std::set<FString> steps { makeKey(Plan.Translator != nullptr ? Plan.RecordId : Plan.Id) };
	if (const auto rebuilt = Entries.find(Plan.StepText); rebuilt != Entries.end())
	{
		const SBuildStateEntry entry = rebuilt->second;
		std::vector<SBuildStateEntry> sharing;
		for (const auto& [stepText, other] : Entries)
		{
			if (other.Step.Builder == entry.Step.Builder && other.Key == entry.Key && !other.Locations.empty())
			{
				sharing.push_back(other);
			}
		}
		for (SBuildStateEntry& other : sharing)
		{
			const std::optional<SAssetId64> id = ParseStepAsset(other.Step.Asset);
			if (id && Plan.Translator == nullptr && Published.contains(*id) && !Unsaved.contains(*id))
			{
				Publish(*id, entry.Locations);
			}
			if (id)
			{
				steps.insert(makeKey(*id));
			}
			if (other.Locations != entry.Locations)
			{
				other.Locations = entry.Locations;
				other.ValueNames = entry.ValueNames;
				AppendState(other);
			}
		}
	}
	AddReaders(steps);
	for (const FString& key : steps)
	{
		(void)Scheduler->DetachFinished(key);
		PlanAnew(key, false);
	}
}

void CBuildService::SImpl::AddReaders (std::set<FString>& Steps) const
{
	const auto isRead = [&Steps] (const SDdcInput& Input)
	{
		const std::optional<SUpstreamInputName> name =
			Input.Kind == "Upstream" ? ParseUpstreamInputName(Input.Name) : std::nullopt;
		return name && Steps.contains(name->GetSchedulerKey());
	};
	for (size_t known = 0u; known != Steps.size();)
	{
		known = Steps.size();
		for (const FString& key : std::vector<FString>(Steps.begin(), Steps.end()))
		{
			if (const std::optional<SAssetId64> record = ParseTranslateKey(key))
			{
				for (const SAssetId64 id : FindRecordAssets(*record))
				{
					Steps.insert(MakeStoreKey(id));
				}
			}
		}
		for (const auto& [stepText, entry] : Entries)
		{
			// A Translate step reads no other step's output.
			const std::optional<SAssetId64> id = std::any_of(entry.Inputs.begin(), entry.Inputs.end(), isRead)
				? ParseStepAsset(entry.Step.Asset)
				: std::nullopt;
			if (id)
			{
				Steps.insert(MakeStoreKey(*id));
			}
		}
	}
}

void CBuildService::SImpl::PlanAnew (const FString& Key, bool bFailedOnly)
{
	const std::optional<SAssetId64> record = ParseTranslateKey(Key);
	for (const SAssetId64 id :
		record ? FindRecordAssets(*record) : std::vector { ParseStoreKey(Key).value_or(SAssetId64 {}) })
	{
		const auto state = Assets.find(id);
		if (state != Assets.end()
			&& (state->second.Status == EAssetStatus::Failed
				|| (state->second.Status == EAssetStatus::Ready && !bFailedOnly)))
		{
			state->second.Status = EAssetStatus::Unknown;
			Changed.insert(id);
		}
	}
}


// ---------------- The failed builds ----------------


std::shared_ptr<const std::vector<SDiagnostic>> CBuildService::GetBuildProblems () const
{
	frt_assert(Impl->Desc.Pool->IsOwnerThread());
	return Impl->ListBuildProblems();
}

std::shared_ptr<const std::vector<SDiagnostic>> CBuildService::SImpl::ListBuildProblems ()
{
	const ProblemStamp_D stamp {
		Desc.Registry->GetRevision(), CBuilderRegistry::Get().GetRevision(), CExternalTools::Get().GetGeneration(),
		FailuresRevision, Desc.Registry->IsInitialScanComplete()
	};
	if (ProblemsStamp == stamp)
	{
		return Problems;
	}
	ProblemsStamp = stamp;

	std::vector<SDiagnostic> problems;
	std::map<FString, std::shared_ptr<const SScanScope>> scopes;   // by folder
	const CRulesEngine& rules = Desc.Registry->GetRules();
	const auto add = [&] (const FailurePart_D& Failure, FStringView AssetMountPath, FStringView FileMountPath)
	{
		const FString folder(GetMountPathParent(FileMountPath));
		auto scope = scopes.find(folder);
		if (scope == scopes.end())
		{
			scope = scopes.emplace(folder, FindFolderScope(rules, folder)).first;
		}
		for (SDiagnostic& problem : ParseFailure({ &Failure, 1u }, AssetMountPath))
		{
			rules.ApplyValidation(*scope->second, problem);
			problems.push_back(std::move(problem));
		}
	};
	for (const auto& [key, source] : FindProblemSources())
	{
		if (source.bStands)
		{
			add(FailurePart_D { FString(), source.Lines }, source.AssetMountPath, source.FileMountPath);
		}
	}
	for (const auto& [id, transient] : Transients)
	{
		// What the edit's inputs say is their problem, not the edit's.
		if (!transient.Failure.empty() && !transient.FileMountPath.IsEmpty() && IsTransientFileUnchanged(transient))
		{
			add(transient.Failure.front(), NameAsset(id), transient.FileMountPath);
		}
	}

	const auto order = [] (const SDiagnostic& Problem)
	{
		return std::tie(Problem.Code, Problem.FieldPath, Problem.Message);
	};
	std::sort(problems.begin(), problems.end(), [&order] (const SDiagnostic& A, const SDiagnostic& B)
	{
		// An asset's errors first: a code says nothing of how bad it is.
		return A.Subject != B.Subject ? A.Subject < B.Subject
			: A.Severity != B.Severity ? A.Severity > B.Severity
			: order(A) < order(B);
	});
	// The stored build and the unsaved edit's may fail alike.
	problems.erase(std::unique(problems.begin(), problems.end()), problems.end());
	if (problems.empty())
	{
		Problems.reset();
	}
	else if (!Problems || *Problems != problems)
	{
		Problems = std::make_shared<const std::vector<SDiagnostic>>(std::move(problems));
	}
	return Problems;
}

std::map<FString, CBuildService::SImpl::ProblemSource_D> CBuildService::SImpl::FindProblemSources ()
{
	std::map<FString, ProblemSource_D> sources;
	const CRegistryView& view = Desc.Registry->Live();

	// What BuildState has as failed, and the crashes.
	std::set<FString> steps = FailedSteps;
	for (const auto& [stepText, key] : Crashed)
	{
		steps.insert(stepText);
	}
	for (const FString& stepText : steps)
	{
		const std::optional<SBuildStepId> step = SBuildStepId::Parse(stepText);
		const std::optional<SAssetId64> id = step ? ParseStepAsset(step->Asset) : std::nullopt;
		if (!id)
		{
			continue;
		}
		SPlanResult plan = MakeTranslatePlan(*id);
		if (!plan.Run || plan.Run->Plan.StepText != stepText)
		{
			plan = MakePlan(*id, EStepKind::Store);
		}
		if (!plan.Run || plan.Run->Plan.StepText != stepText)
		{
			continue;   // the asset is gone, or another step builds it now
		}
		SStepPlan& p = plan.Run->Plan;
		ProblemSource_D source { *id, p.AssetMountPath, p.FileMountPath };
		if (p.bCrashed)
		{
			source.Lines.push_back(kCrashedStepWhy);
			if (const auto why = CrashedWhy.find(stepText); why != CrashedWhy.end())
			{
				source.Lines.push_back(why->second);
			}
		}
		else if (p.Previous)
		{
			source.Lines = p.Previous->Diagnostics;
		}
		source.bStands = IsFailureCurrent(p);
		if (source.bStands && !p.bCrashed && p.Previous && p.Previous->AnalyzeStamp != p.AnalyzeStamp)
		{
			const auto asked = DoubtsAskedFor.find(stepText);
			if (asked == DoubtsAskedFor.end() || asked->second != p.AnalyzeStamp)
			{
				DoubtsAskedFor[stepText] = p.AnalyzeStamp;
				DoubtfulFailures[stepText] = *id;
			}
		}
		sources[p.Translator != nullptr ? MakeTranslateKey(*id) : MakeStoreKey(*id)] = std::move(source);
	}

	// What nothing records: newer than what is recorded of the same step.
	for (const auto& [key, loose] : LooseFailures)
	{
		const std::optional<SAssetId64> translated = ParseTranslateKey(key);
		const std::optional<SAssetId64> id = translated ? translated : ParseStoreKey(key);
		const std::optional<SRecordId> record = id ? view.Find(*id) : std::nullopt;
		SAssetData data;
		SAssetData owner;
		if (!record || !view.GetRecord(*record, data) || !view.GetRecord(view.GetOwner(*record), owner))
		{
			continue;
		}
		ProblemSource_D source { *id, FString(data.MountPath), FString(owner.MountPath) };
		source.Lines = loose.Lines;
		source.Inputs = loose.Inputs;
		const SPlanResult plan = translated ? MakeTranslatePlan(*id) : MakePlan(*id, EStepKind::Store);
		if (loose.bLabelsNotFound)
		{
			// Until another export is made, or its labels are found: a plan that asks nothing of the tool does not say it.
			const auto exported = LabelExports.find(owner.Id64);
			source.bStands = HasAnyFlags(owner.Flags, ERecordFlags::LabelsPending) && exported != LabelExports.end()
				&& IsLabelExportOfFile(view, view.GetOwner(*record), owner, exported->second);
		}
		else if (loose.StepText.IsEmpty())
		{
			source.bStands = !plan.Run && !plan.bNotYet && !plan.bNoBuild && plan.Failure == loose.Lines.front();
		}
		else if (plan.Run)
		{
			source.bStands = plan.Run->Plan.StepText == loose.StepText && GetPlanStamp(plan.Run->Plan) == loose.Stamp
				&& CBuilderRegistry::Get().GetRevision() == loose.BuilderRevision
				&& (!RunsExternalTool(plan.Run->Plan) || CExternalTools::Get().GetGeneration() == loose.ToolGeneration);
		}
		if (source.bStands || !sources.contains(key))
		{
			sources[key] = std::move(source);
		}
	}

	// A step that failed on others fails while one of them does. Taken from the end: two that need each other both fail until
	// one of them changes.
	for (bool bChanged = true; bChanged;)
	{
		bChanged = false;
		for (auto& [key, source] : sources)
		{
			if (!source.bStands || source.Inputs.empty())
			{
				continue;
			}
			source.bStands = std::any_of(source.Inputs.begin(), source.Inputs.end(), [&] (const auto& Input)
			{
				const std::optional<bool> builds = FindStepVerdict(sources, Input.first);
				return builds ? !*builds : GetRecordRevision(Input.first) == Input.second;
			});
			bChanged = bChanged || !source.bStands;
		}
	}
	return sources;
}

void CBuildService::SImpl::BuildDoubtfulFailures ()
{
	if (bQuiesced)
	{
		return;
	}
	for (const auto& [stepText, id] : std::exchange(DoubtfulFailures, {}))
	{
		(void)Ensure(id, EBuildPriority::Background, EBuildCheck::None);
	}
}

std::optional<bool> CBuildService::SImpl::FindStepVerdict (
	const std::map<FString, ProblemSource_D>& Sources,
	const FString& Key)
{
	if (const auto source = Sources.find(Key); source != Sources.end())
	{
		return !source->second.bStands;
	}
	const std::optional<SAssetId64> translated = ParseTranslateKey(Key);
	const std::optional<SAssetId64> id = translated ? translated : ParseStoreKey(Key);
	if (!id)
	{
		return std::nullopt;
	}
	if (const SPlanResult plan = translated ? SPlanResult {} : MakePlan(*id, EStepKind::Store); plan.Run)
	{
		// Of a step that failed on its record's Translate step, only that one is a source (NoteLooseFailure).
		const auto translate = Sources.find(plan.Run->Plan.TranslateKey);
		if (translate != Sources.end() && translate->second.bStands)
		{
			return false;
		}
	}
	const auto state = translated ? Assets.end() : Assets.find(*id);
	const bool bReady =
		state != Assets.end() && state->second.Status == EAssetStatus::Ready && state->second.Failure.IsEmpty();
	return bReady || JudgeUpstream(SUpstreamInputName { *id, translated.has_value(), FStringView() }, 0u) != nullptr
		? std::optional<bool>(true)
		: std::nullopt;
}

bool CBuildService::SImpl::IsFailureCurrent (SStepPlan& Plan)
{
	std::vector<FString> upstreams;
	const std::optional<hash::SContentHash> key =
		Plan.Previous ? FindKeyOnMainThread(Plan, 0u, upstreams) : std::nullopt;
	if (Plan.bCrashed)
	{
		return !Plan.CrashedKey || !key || *key == *Plan.CrashedKey;
	}
	return Plan.Previous && !HasSourceChanged(Plan) && (!key || *key == Plan.Previous->StaticKey)
		&& std::all_of(
			Plan.Previous->Inputs.begin(), Plan.Previous->Inputs.end(),
			[&] (const SDdcInput& Input) { return IsInputUnchanged(Plan, Input); });
}

bool CBuildService::SImpl::HasSourceChanged (const SStepPlan& Plan)
{
	const SPlanResult translate =
		Plan.bKeySource || Plan.TranslateKey.IsEmpty() ? SPlanResult {} : MakeTranslatePlan(Plan.RecordId);
	const SStepPlan& source = translate.Run ? translate.Run->Plan : Plan;
	if (!source.bKeySource || !source.Previous || !source.Previous->Source.Hash.IsValid())
	{
		return false;
	}
	const SBuildSourceStamp& built = source.Previous->Source;
	const std::optional<hash::SContentHash> now = FindSourceHash(source);
	return now ? *now != built.Hash : source.FileSize != built.Size || source.FileTime != built.LastWriteTime;
}

bool CBuildService::SImpl::IsInputUnchanged (const SStepPlan& Plan, const SDdcInput& Input)
{
	if (Input.Kind == "File")
	{
		const CRegistryView& view = Desc.Registry->Live();
		const std::optional<uint32> row = view.FindFileExact(Input.Name);
		SFileData file;
		if (!row || !view.GetFile(*row, file))
		{
			return true;   // still missing, gone, or a file that the registry does not list
		}
		if (!Input.Hash.IsValid())
		{
			return false;   // it was missing
		}
		const std::vector<SBuildFileStamp>& stamps = Plan.Previous->FileStamps;
		const auto stamp = std::find_if(
			stamps.begin(), stamps.end(), [&Input] (const SBuildFileStamp& Stamp) { return Stamp.Name == Input.Name; });
		return file.Size == Input.Size
			&& (file.ContentHash.IsValid()
				? file.ContentHash == Input.Hash
				: stamp == stamps.end() || stamp->LastWriteTime == file.MTime);
	}
	if (Input.Kind == "Upstream")
	{
		// The output it read is still the one its step made last, over the file that is there now.
		const std::optional<SUpstreamInputName> name = ParseUpstreamInputName(Input.Name);
		if (!name || !Input.Hash.IsValid())
		{
			return true;
		}
		const SPlanResult upstream =
			name->bTranslate ? MakeTranslatePlan(name->Id) : MakePlan(name->Id, EStepKind::Store);
		if (!upstream.Run || HasSourceChanged(upstream.Run->Plan))
		{
			return false;
		}
		const std::optional<SBuildStateEntry>& entry = upstream.Run->Plan.Previous;
		const std::optional<size_t> index =
			entry ? FindValueIndex(*entry, name->Value, !name->bTranslate) : std::nullopt;
		return !index || entry->Locations[*index].RawHash == Input.Hash;
	}
	// A record's renames are part of its AnalyzeStamp, which moves with the severities of its folder's rules too.
	return Input.Kind == "MetaSection" || IsResolutionCurrentOnMainThread(Plan, Input);
}

std::vector<SDiagnostic> CBuildService::SImpl::ParseFailure (
	std::span<const FailurePart_D> Failure,
	FStringView Subject) const
{
	std::vector<SDiagnostic> problems;
	for (const FailurePart_D& part : Failure)
	{
		std::vector<FString> lines;
		for (const FString& line : part.Lines)
		{
			lines.push_back(NameSteps(line));
		}
		const FString subject =
			part.Step.IsEmpty() ? FString(Subject) : NameAsset(ParseStepKey(part.Step).value_or(SAssetId64 {}));
		for (SDiagnostic& problem : ParseFailureLines(lines, subject))
		{
			problems.push_back(std::move(problem));
		}
	}
	PutErrorsFirst(problems);
	return problems;
}

FString CBuildService::SImpl::NameSteps (FStringView Text) const
{
	FString named;
	uint32 begin = 0u;
	for (uint32 at = 0u; at < Text.Len(); ++at)
	{
		if (HasStepKey(Text, at))
		{
			named += Text.Mid(begin, at - begin);
			named += NameAsset(ParseStepKey(Text.Mid(at, kStepKeyLength)).value_or(SAssetId64 {}));
			begin = at + kStepKeyLength;
			at = begin - 1u;
		}
	}
	named += Text.RightChop(begin);
	return named;
}


// ---------------- External tools ----------------


void CBuildService::ReconfigureTool (FStringView Tool, const SToolSettings& Settings)
{
	frt_assert(Impl->Desc.Pool->IsOwnerThread());
	Impl->CommitUpstreamRuns();

	// What waits for an export of Tool that no worker has begun: the requests of Translate steps, and those of the assets such a
	// step feeds. One that waits for the export that runs keeps waiting: it ends, and is recorded under the tool of its key; if
	// it fails, the new tool is asked (bFailedBeforeSettings).
	std::vector<uint64> waiting;
	for (auto& [record, translate] : Impl->TranslateRequests)
	{
		if (translate.Request != 0u && Impl->IsFedByTool(record, Tool))
		{
			translate.bAskAgain = true;
			waiting.push_back(translate.Request);
		}
	}
	for (const auto& [id, state] : Impl->Assets)
	{
		if (state.Status == SImpl::EAssetStatus::Building && state.RequestRun != nullptr && Impl->IsFedByTool(id, Tool)
			&& Impl->Scheduler->FindStepState(state.RequestRun->Plan.TranslateKey) == EBuildStepState::Queued)
		{
			waiting.push_back(state.Request);   // its next Ensure asks again
		}
	}
	const uint32 numTakenBack = Impl->Scheduler->CancelUnstarted(waiting);
	++Impl->ToolSettingsGiven;
	CExternalTools::Get().Reconfigure(Settings);

	// What failed with the tool of before is planned anew with this one.
	std::vector<std::pair<SAssetId64, EBuildPriority>> failed;
	for (auto& [record, translate] : Impl->TranslateRequests)
	{
		if (translate.Request == 0u && translate.bDecided && translate.bFailed && Impl->IsFedByTool(record, Tool))
		{
			translate.bDecided = false;
			failed.emplace_back(record, translate.Priority);
		}
	}
	for (auto& [id, state] : Impl->Assets)
	{
		if (state.Status != SImpl::EAssetStatus::Building && !state.Failure.IsEmpty() && Impl->IsFedByTool(id, Tool))
		{
			state.Status = SImpl::EAssetStatus::Unknown;
			Impl->Changed.insert(id);
		}
	}
	for (const auto& [record, priority] : failed)
	{
		(void)Impl->EnsureTranslate(record, priority);
	}
	log::Info(
		log::Assets,
		"tools: {} has new settings: {} waiting request(s) taken back, {} failed export(s) asked for again", Tool,
		numTakenBack, failed.size());
}

bool CBuildService::SImpl::IsFedByTool (SAssetId64 Id, FStringView Tool) const
{
	const CRegistryView& view = Desc.Registry->Live();
	const std::optional<SRecordId> record = view.Find(Id);
	const SImporterDesc* const importer = record ? FindImporter(view.GetImporterName(view.GetOwner(*record))) : nullptr;
	return importer != nullptr && SStringEqualIgnoreCase()(GetExternalTool(*importer), Tool);
}
}
#endif
