#pragma once

#include <filesystem>
#include <span>
#include <vector>

#include "Containers/String.h"
#include "Memory/Memory.h"
#include "Memory/MemoryPool.h"


namespace frt::test
{
/**
 * argv[1..] exactly as main() received it: the CRT's parse of the command line, UTF-8 by the
 * process code page. Copied before ::testing::InitGoogleTest, which removes GoogleTest's own flags
 * from argv in place - and so from __argv, the same array, while __argc keeps the old count.
 */
const std::vector<FString>& GetMainArguments ();

/**
 * Child modes: Core-Test started as "Core-Test --frt-test-child=<Name> <arguments...>" runs the
 * function registered under Name instead of the tests, and exits with what it returns.
 *
 * For tests that need a second process they can kill at any moment (a crash in the middle of a
 * write) - a thread cannot be killed safely, and a separate helper executable would be one more
 * project to build. The child gets the arguments after the switch; it runs before GoogleTest is
 * initialized and without the engine's memory pool. Register from a test file's namespace scope:
 *
 *   const bool bRegistered = test::RegisterChildMode("atomic-writer", &RunAtomicWriter);
 */
using FChildMain = int (*) (std::span<const FString> Arguments);

inline constexpr FStringLiteral ChildModeSwitch = "--frt-test-child=";

bool RegisterChildMode (FStringView Name, FChildMain Main);

/**
 * Core-TestModule.dll beside this executable (Core-Test/TestModule/TestModule.h), named as the build
 * names it: Core-Test-<config>.exe loads Core-TestModule-<config>.dll (Release-Default: Core-Test.exe,
 * Core-TestModule.dll). Empty if this executable is not named Core-Test*.
 */
std::filesystem::path GetTestModulePath ();

/**
 * Text longer than FString's 22 inline bytes, so it owns a heap block. Payloads of tests for
 * containers that relocate their elements: a value relocated as raw bytes, or moved out of after it
 * was destroyed, leaves its block with two owners or none, where inline bytes would survive it and
 * the test would pass by accident.
 */
template <typename T>
FString HeapText (const T& Tag)
{
	return FString::Format("{}: too long for the inline buffer", Tag);
}

/**
 * Renames From to To, replacing a file at To, as every rename or replace a DCC test makes must (M9c [99]): Windows sometimes
 * refuses to rename a just-written file or folder under %TEMP% ("Access is denied", or a sharing violation), so a refused
 * rename is tried again three times, 100 ms apart. False after the fourth refusal, with OutError saying "%TEMP% refusal" and
 * why, so such a failure reads as the machine's known refusal, never as the test's finding. Any other error (From missing, a
 * wrong directory, a folder over a non-empty one) is the test's: false at once, OutError saying it as it is.
 */
bool RenameWithRetry (const std::filesystem::path& From, const std::filesystem::path& To, FString* OutError = nullptr);
}


/**
 * Stands up a fresh TLSF arena for the duration of one test and claims it as the primary
 * instance, which is what TArray and every component pool allocate through.
 *
 * Declare it FIRST in the test body. Everything that allocates - CWorld, pools,
 * TComponentPool - must be destroyed before the arena backing it, and locals are
 * destroyed in reverse declaration order.
 */
#define FRT_TEST_MEMORY_POOL()\
	::frt::memory::CMemoryPool testMemoryPool(64ull * 1024ull * 1024ull);\
	testMemoryPool.MakeThisPrimaryInstance()
