#pragma once

#include <functional>
#include <vector>

#include "CoreTypes.h"
#include "Containers/String.h"
#include "Containers/StringView.h"
#include "Functional/FunctionRef.h"


namespace frt::editor
{
// One thing that a scripted run does and waits for: "ticket 3 is applied", within 20 s.
struct SmokeStep_D
{
	// What the step waits for, as the log says it.
	FString Name;
	// Once, when every step before is over: gives commands and answers. Empty: the step only waits.
	std::function<void()> Start;
	// In every frame after the one that started the step, once the editor has applied that frame's commands. Empty: the step
	// is over in the next frame.
	std::function<bool()> IsDone;
	// Once, in the frame in which IsDone said yes: checks what came of it, takes a picture. Empty: nothing.
	std::function<void()> Finish;
	double TimeoutSeconds = 20.0;
	/**
	 * The step closes the editor itself, and is the last one of the run. It is started only when nothing has failed and all
	 * else is over, after the run's summary, since no frame may follow it. A step that has not closed the editor in time fails the
	 * run like any other; IsDone and Finish are not asked.
	 */
	bool bClosesEditor = false;
	// How things stand, asked when the step was not done in time: it follows in the line that says so. Empty: nothing does.
	std::function<FString()> Describe;
};


/**
 * The steps of a scripted run that wait for something, one after the other, after its steps at fixed frames
 * (CEditorSmokeTest). A step that is not done in time fails and ends the sequence, since the next ones build on it: the log
 * names those that did not run.
 *
 * It knows neither the editor nor the clock: the steps hold what they need, and Update is told the time.
 */
class SmokeSequence_T
{
public:
	using Check_T = TFunctionRef<void(bool bPassed, FStringView What)>;
	using Log_T = TFunctionRef<void(FStringView Line)>;

	// Behind those that were added before, but in front of the one that closes the editor.
	void Add (SmokeStep_D Step);
	// Once a frame, after the frame's commands: starts a step, or asks whether the one that runs is done. Now in seconds, from
	// anywhere. Check gets one line for each step that is over, Log one for each that starts or never does.
	void Update (double Now, Check_T Check, Log_T Log);
	// No step runs or waits; one that closes the editor may be left (CloseEditor).
	[[nodiscard]] bool IsDone () const noexcept;
	/**
	 * Once IsDone: starts the step that closes the editor, if there is one, or with bFailed only names it as not run. Whether it
	 * was started: the run is over when the editor closes, and Update goes on watching the time.
	 */
	[[nodiscard]] bool CloseEditor (double Now, bool bFailed, Log_T Log);

private:
	void StartStep (double Now, Log_T Log);

	std::vector<SmokeStep_D> Steps;
	uint32 Current = 0u;   // the first one that is not over
	bool bStarted = false;
	double Deadline = 0.0;
};
}
