// The dialog for opening a file (Platform/FileDialog.h) in a process that a script runs: none opens, whoever asked is told at
// once, and no answer comes. The dialog itself needs a person.
#include <gtest/gtest.h>

#include "TestCommon.h"
#include "TestProcess.h"

#include <chrono>
#include <cstdlib>
#include <span>
#include <thread>

#include "Platform/FileDialog.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"


#if FRT_WITH_DEV_TOOLS
using namespace frt;


namespace
{
constexpr int32 kNoDialog = 11;
constexpr int32 kDialogOpened = 12;
constexpr int32 kAnswered = 13;

// "Core-Test --frt-test-child=file-dialog": ends with kNoDialog when nothing opened. A dialog that did open goes with the
// process.
int RunFileDialog (std::span<const FString>)
{
	platform::ExitOnCrash(1);
	platform::FileDialogDesc_D dialog;
	dialog.Title = "Nobody is here to answer";
	dialog.OnAnswer = [] (const std::vector<std::filesystem::path>&) { std::_Exit(kAnswered); };
	const bool bOpened = platform::ShowOpenFileDialog(std::move(dialog));
	std::this_thread::sleep_for(std::chrono::milliseconds(200));
	std::_Exit(bOpened ? kDialogOpened : kNoDialog);
}

const bool kbFileDialogRegistered = test::RegisterChildMode("file-dialog", &RunFileDialog);
}


TEST(FileDialogTest, NoneOpensInAProcessThatAScriptRuns)
{
	const FString arguments[] = { FString(test::ChildModeSwitch) + "file-dialog" };
	const test::SProcessResult result = test::RunProcess(platform::GetExecutablePath(), arguments);
	EXPECT_EQ(result.ExitCode, kNoDialog) << result.Errors.CStr();
}
#endif
