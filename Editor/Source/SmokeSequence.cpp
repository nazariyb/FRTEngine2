#include "SmokeSequence.h"

#include <utility>

#include "Core.h"


namespace frt::editor
{
void SmokeSequence_T::Add (SmokeStep_D Step)
{
	frt_assert(!Step.bClosesEditor || Steps.empty() || !Steps.back().bClosesEditor);
	auto place = Steps.end();
	if (!Steps.empty() && Steps.back().bClosesEditor)
	{
		--place;
	}
	Steps.insert(place, std::move(Step));
}

void SmokeSequence_T::StartStep (double Now, Log_T Log)
{
	const SmokeStep_D& step = Steps[Current];
	Log(FString::Format("step: {}", step.Name));
	bStarted = true;
	Deadline = Now + step.TimeoutSeconds;
	if (step.Start)
	{
		step.Start();
	}
}

void SmokeSequence_T::Update (double Now, Check_T Check, Log_T Log)
{
	if (Current == Steps.size() || (Steps[Current].bClosesEditor && !bStarted))
	{
		return;
	}
	if (!bStarted)
	{
		// Asked from the next frame on: what Start queued is applied then, and until then what is waited for may seem to hold.
		StartStep(Now, Log);
		return;
	}
	const SmokeStep_D& step = Steps[Current];
	// Before the time: a frame that took long has not made the step late when the step is done.
	if (!step.bClosesEditor && (!step.IsDone || step.IsDone()))
	{
		Check(true, step.Name);
		if (step.Finish)
		{
			step.Finish();
		}
		++Current;
		bStarted = false;
		return;
	}
	if (Now < Deadline)
	{
		return;
	}
	const FString state = step.Describe ? step.Describe() : FString();
	Check(
		false,
		FString::Format("{}: not within {} s{}{}", step.Name, step.TimeoutSeconds, state.IsEmpty() ? "" : "; ", state));
	for (size_t i = Current + 1u; i < Steps.size(); ++i)
	{
		Log(FString::Format("  not run: {}", Steps[i].Name));
	}
	Current = static_cast<uint32>(Steps.size());
	bStarted = false;
}

bool SmokeSequence_T::IsDone () const noexcept
{
	return Current == Steps.size() || (Steps[Current].bClosesEditor && !bStarted);
}

bool SmokeSequence_T::CloseEditor (double Now, bool bFailed, Log_T Log)
{
	frt_assert(IsDone());
	if (Current == Steps.size())
	{
		return false;
	}
	if (bFailed)
	{
		Log(FString::Format("  not run: {}", Steps[Current].Name));
		Current = static_cast<uint32>(Steps.size());
		return false;
	}
	StartStep(Now, Log);
	return true;
}
}
