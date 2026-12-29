// The waiting steps of a scripted editor run (Editor/Source/SmokeSequence.h), which are compiled into this program: they know
// neither the editor nor the clock. Invariants:
// - the steps run in the order in which they were added, one at a time: the next one starts only when the one before is over;
// - what a step waits for is asked from the frame after its start on, since until then it may seem to hold;
// - a step that is done in the frame in which its time is up has passed; one that is not fails, and those after it are named
//   and never started;
// - a step that is late says how things stand then, if it can;
// - the step that closes the editor is the last whatever the order of Add, waits for CloseEditor, is not started after a
//   failure, and fails like any other when the editor is still there after its time.
#include <gtest/gtest.h>

#include <utility>
#include <vector>

#include "SmokeSequence.h"
#include "TestCommon.h"

#include "Containers/String.h"

using namespace frt;
using namespace frt::editor;


namespace
{
// A run of a sequence: what the steps did and what the log got, in one list.
class SequenceRun_T
{
public:
	[[nodiscard]] SmokeStep_D MakeStep (FStringView Name, const bool& bDone, double TimeoutSeconds = 20.0)
	{
		SmokeStep_D step;
		step.Name = Name;
		step.Start = [this, name = FString(Name)] { Lines.push_back("start " + name); };
		step.IsDone = [&bDone] { return bDone; };
		step.Finish = [this, name = FString(Name)] { Lines.push_back("finish " + name); };
		step.TimeoutSeconds = TimeoutSeconds;
		return step;
	}

	void Update (double Now)
	{
		Sequence.Update(Now, [this] (bool bPassed, FStringView What)
		{
			Lines.push_back(FString(bPassed ? "ok " : "FAIL ") + What);
			bFailed = bFailed || !bPassed;
		}, [this] (FStringView Line) { Lines.push_back(FString(Line)); });
	}

	[[nodiscard]] bool CloseEditor (double Now)
	{
		return Sequence.CloseEditor(Now, bFailed, [this] (FStringView Line) { Lines.push_back(FString(Line)); });
	}

	// The lines since the last call.
	[[nodiscard]] std::vector<FString> Take () { return std::exchange(Lines, {}); }

	SmokeSequence_T Sequence;
	std::vector<FString> Lines;
	bool bFailed = false;
};


using Lines_D = std::vector<FString>;
}


TEST(SmokeSequence, WithNoStepsItIsDoneAndSaysNothing)
{
	SequenceRun_T run;
	EXPECT_TRUE(run.Sequence.IsDone());
	run.Update(1.0);
	EXPECT_TRUE(run.Sequence.IsDone());
	EXPECT_FALSE(run.CloseEditor(1.0));
	EXPECT_TRUE(run.Take().empty());
}

TEST(SmokeSequence, AStepStartsWhenTheOneBeforeIsOverAndIsAskedFromTheNextFrameOn)
{
	SequenceRun_T run;
	bool bFirst = true;   // holds before the step has done anything: what it will change is not applied yet
	bool bSecond = false;
	run.Sequence.Add(run.MakeStep("the first", bFirst));
	run.Sequence.Add(run.MakeStep("the second", bSecond));
	EXPECT_FALSE(run.Sequence.IsDone());

	run.Update(1.0);
	EXPECT_EQ(run.Take(), (Lines_D { "step: the first", "start the first" }));
	bFirst = false;
	run.Update(2.0);
	EXPECT_EQ(run.Take(), Lines_D {});
	bFirst = true;
	run.Update(3.0);
	EXPECT_EQ(run.Take(), (Lines_D { "ok the first", "finish the first" }));
	EXPECT_FALSE(run.Sequence.IsDone());
	run.Update(4.0);
	EXPECT_EQ(run.Take(), (Lines_D { "step: the second", "start the second" }));
	bSecond = true;
	run.Update(5.0);
	EXPECT_EQ(run.Take(), (Lines_D { "ok the second", "finish the second" }));
	EXPECT_TRUE(run.Sequence.IsDone());
	run.Update(6.0);
	EXPECT_TRUE(run.Take().empty());
}

TEST(SmokeSequence, AStepWithNothingToDoAndNothingToWaitForIsOverInTheNextFrame)
{
	SequenceRun_T run;
	SmokeStep_D step;
	step.Name = "a pause";
	run.Sequence.Add(step);
	run.Update(1.0);
	EXPECT_FALSE(run.Sequence.IsDone());
	run.Update(1.1);
	EXPECT_TRUE(run.Sequence.IsDone());
	EXPECT_EQ(run.Take(), (Lines_D { "step: a pause", "ok a pause" }));
}

TEST(SmokeSequence, AStepThatIsNotDoneInTimeFailsAndTheOnesAfterItAreNamedAndNeverStarted)
{
	SequenceRun_T run;
	const bool bNever = false;
	const bool bAlways = true;
	run.Sequence.Add(run.MakeStep("ticket 3 is applied", bNever, 2.0));
	run.Sequence.Add(run.MakeStep("the file is back", bAlways));
	SmokeStep_D closing = run.MakeStep("the editor closes", bAlways);
	closing.bClosesEditor = true;
	run.Sequence.Add(closing);

	run.Update(10.0);
	run.Update(11.9);
	EXPECT_FALSE(run.Sequence.IsDone()) << "the time counts from the step's start";
	(void)run.Take();
	run.Update(12.0);
	EXPECT_EQ(
		run.Take(),
		(Lines_D {
			"FAIL ticket 3 is applied: not within 2 s", "  not run: the file is back", "  not run: the editor closes"
		}));
	EXPECT_TRUE(run.Sequence.IsDone());
	EXPECT_FALSE(run.CloseEditor(12.0));
	run.Update(13.0);
	EXPECT_TRUE(run.Take().empty());
}

TEST(SmokeSequence, AStepThatIsLateSaysHowThingsStandThen)
{
	SequenceRun_T run;
	const bool bNever = false;
	const bool bAlways = true;
	FString state = "nothing is given yet";
	uint32 asked = 0u;
	const auto describe = [&state, &asked]
	{
		++asked;
		return state;
	};
	SmokeStep_D done = run.MakeStep("the first", bAlways);
	done.Describe = describe;
	run.Sequence.Add(std::move(done));
	SmokeStep_D late = run.MakeStep("the second", bNever, 2.0);
	late.Describe = describe;
	run.Sequence.Add(std::move(late));

	run.Update(1.0);
	run.Update(2.0);
	run.Update(3.0);
	run.Update(4.0);
	EXPECT_EQ(asked, 0u) << "a step in time is not asked, however long it still has";
	(void)run.Take();
	state = "a dialog is open";
	run.Update(5.0);
	EXPECT_EQ(run.Take(), (Lines_D { "FAIL the second: not within 2 s; a dialog is open" }));
	EXPECT_EQ(asked, 1u);
}

TEST(SmokeSequence, AStepThatIsLateAndHasNothingToSaySaysOnlyThat)
{
	SequenceRun_T run;
	const bool bNever = false;
	SmokeStep_D late = run.MakeStep("the only one", bNever, 2.0);
	late.Describe = [] { return FString(); };
	run.Sequence.Add(std::move(late));
	run.Update(1.0);
	(void)run.Take();
	run.Update(3.0);
	EXPECT_EQ(run.Take(), (Lines_D { "FAIL the only one: not within 2 s" }));
}

TEST(SmokeSequence, AStepThatIsDoneInTheFrameInWhichItsTimeIsUpHasPassed)
{
	SequenceRun_T run;
	bool bDone = false;
	run.Sequence.Add(run.MakeStep("a slow frame", bDone, 2.0));
	run.Update(1.0);
	bDone = true;
	run.Update(60.0);
	EXPECT_EQ(
		run.Take(), (Lines_D { "step: a slow frame", "start a slow frame", "ok a slow frame", "finish a slow frame" }));
	EXPECT_FALSE(run.bFailed);
}

TEST(SmokeSequence, TheStepThatClosesTheEditorComesLastAndOnlyWhenItIsAskedFor)
{
	SequenceRun_T run;
	const bool bAlways = true;
	SmokeStep_D closing = run.MakeStep("the editor closes", bAlways, 5.0);
	closing.bClosesEditor = true;
	run.Sequence.Add(closing);
	run.Sequence.Add(run.MakeStep("added later", bAlways));

	run.Update(1.0);
	run.Update(2.0);
	EXPECT_EQ(
		run.Take(), (Lines_D { "step: added later", "start added later", "ok added later", "finish added later" }));
	EXPECT_TRUE(run.Sequence.IsDone());
	run.Update(3.0);
	EXPECT_TRUE(run.Take().empty()) << "the run writes its summary first";

	EXPECT_TRUE(run.CloseEditor(4.0));
	EXPECT_EQ(run.Take(), (Lines_D { "step: the editor closes", "start the editor closes" }));
	EXPECT_FALSE(run.Sequence.IsDone());
	run.Update(8.9);
	EXPECT_TRUE(run.Take().empty()) << "there is nothing to ask: the editor closes or it does not";
	run.Update(9.0);
	EXPECT_EQ(run.Take(), Lines_D { "FAIL the editor closes: not within 5 s" });
	EXPECT_TRUE(run.Sequence.IsDone());
	EXPECT_FALSE(run.CloseEditor(9.0));
}

TEST(SmokeSequence, AfterAFailureTheEditorIsNotClosedByItsStep)
{
	SequenceRun_T run;
	const bool bAlways = true;
	SmokeStep_D closing = run.MakeStep("the editor closes", bAlways);
	closing.bClosesEditor = true;
	run.Sequence.Add(closing);
	run.bFailed = true;   // a check of the run's fixed steps, which the sequence has not seen
	EXPECT_FALSE(run.CloseEditor(1.0));
	EXPECT_EQ(run.Take(), Lines_D { "  not run: the editor closes" });
	EXPECT_TRUE(run.Sequence.IsDone());
}
