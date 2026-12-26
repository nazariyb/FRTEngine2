#pragma once

#include <filesystem>
#include <functional>
#include <vector>

#include "Core.h"
#include "Containers/String.h"


#if FRT_WITH_DEV_TOOLS
namespace frt::platform
{
struct FileDialogDesc_D
{
	FString Title;
	std::filesystem::path Folder;   // shown first; empty: the one the user was in last
	FString FilterName;             // "FRTEngine projects (*.frtproject)"
	FString FilterPatterns;         // "*.frtproject"; several are divided by ';'. Empty: every file
	bool bPickFolder = false;       // a folder instead of a file
	bool bPickSeveral = false;      // any number of files
	void* OwnerWindow = nullptr;    // the native window that takes no input meanwhile (CWindow::GetHandle)
	/**
	 * What the user picked; empty when they cancelled. It is called once, on the dialog's own thread, and maybe after whoever
	 * asked is gone: it writes to a state that it shares, and the asker looks there.
	 */
	std::function<void(std::vector<std::filesystem::path> Picked)> OnAnswer;
};


/**
 * The system's dialog for opening a file or choosing a folder, on a thread of its own: this returns at once, and the program
 * draws on behind the dialog. False, and OnAnswer is never called: this process has nobody to answer (IsUnattended,
 * Platform/Process.h: a scripted run, a console tool), and no dialog opens.
 */
FRT_CORE_API bool ShowOpenFileDialog (FileDialogDesc_D Desc);
}
#endif
