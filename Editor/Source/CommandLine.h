#pragma once

#include <functional>
#include <utility>

#include "CoreTypes.h"
#include "Assets/Meta/AssetCommandRunner.h"
#include "Containers/String.h"

#include "DialogQueue.h"


namespace frt::editor
{
/**
 * The one line that says what the asset commands do, the same wherever it is drawn: the toolbar's for most panels, the
 * browser's own status line. What is at work stays until it has ended, and what went well for kSeconds after that; what was
 * refused is red and stays until it is dismissed or the next command ends, and so does what the start finished for an editor
 * that had been interrupted. What is being prepared stands in the place of the last command's result until its question is
 * there, and what was given up before that for kSeconds, in front of what is at work if anything is.
 *
 * Main thread only.
 */
class CommandLine_T
{
public:
	static constexpr double kSeconds = 8.0;
	using Ask_T = std::function<void(EditorDialog_D Dialog, DialogQueue_T::Answer_T OnAnswer)>;

	// InAsk: how "Details" shows the reasons of a refusal. InCloseNow: "Close now" was pressed.
	CommandLine_T (Ask_T InAsk, std::function<void()> InCloseNow);

	// Every frame, before the line is drawn, with the time in seconds. bInFinishing: the editor closes when the commands are
	// done. bInClosingNow: it was told to close now, and there is nothing more to press. Commands: null where there are none.
	void Update (const assets::AssetCommands_T* Commands, bool bInFinishing, double Now, bool bInClosingNow = false);
	// What is not asked yet, as a whole text (CommandDialogs_T::GetPreparing); empty: nothing. For Update.
	void SetPreparing (FString InPreparing) { Preparing = std::move(InPreparing); }

	// A command that was given up while it was prepared, as a whole text (CommandDialogs_T::TakeCancelled). For Update.
	void SetCancelled (FString InCancelled)
	{
		Cancelled = std::move(InCancelled);
		bCancelledNow = true;
	}

	// Empty: there is nothing to say, and Draw draws nothing.
	[[nodiscard]] const FString& GetText () const noexcept { return Text; }
	[[nodiscard]] bool IsRefused () const noexcept { return !Text.IsEmpty() && Status.bRefused && !bPreparing; }
	// What it tells of is done, and has left files that are not as they should be. It stays and has "Details", as a refusal.
	[[nodiscard]] bool IsWarning () const noexcept { return !Text.IsEmpty() && Status.bWarns && !bPreparing; }
	// On the line where the cursor is, Width pixels at most: the text, cut where it does not fit, and what can be done about
	// it. Commands: Update's.
	void Draw (assets::AssetCommands_T* Commands, float Width);

private:
	void ShowDetails (const assets::AssetCommands_T& Commands) const;

	Ask_T Ask;
	std::function<void()> CloseNow;
	assets::AssetCommandStatus_D Status;
	double Since = 0.0;   // when Status became what it is
	bool bRunning = false;
	bool bFinishing = false;
	bool bClosingNow = false;
	bool bPreparing = false;   // Text is Preparing or Cancelled, and no command's
	FString Preparing;
	FString Cancelled;
	double CancelledSince = 0.0;
	bool bCancelledNow = false;   // since the last Update
	FString Text;
};
}
