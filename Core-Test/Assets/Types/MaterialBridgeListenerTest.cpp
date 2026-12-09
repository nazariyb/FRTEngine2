// Core-Test's check for installed material bridges (Core-Test/TestMain.cpp; M7 decisions 4, 40): a test that leaves a
// material bridge installed fails, and the test after it starts with none. Checked in a child Core-Test, whose exit code
// and output give the verdicts of a test that leaks a bridge on purpose (only when FRT_TEST_LEAK_MATERIAL_BRIDGE=1 asks
// it to) and of a test whose scoped bridge goes with it; the same child run without the switch passes, so the failure is
// the check's verdict on the leak and nothing else.
#include <gtest/gtest.h>

#include <filesystem>

#include "TestProcess.h"
#include "Assets/Vcs/GitTestUtils.h"

#include "Assets/Types/MaterialType.h"
#include "Containers/String.h"
#include "Platform/Platform.h"

using namespace frt;


namespace
{
constexpr FStringLiteral LeakSwitch = "FRT_TEST_LEAK_MATERIAL_BRIDGE";
constexpr FStringLiteral ChildFilter =
	"--gtest_filter=MaterialBridgeListener.DISABLED_LeavesABridgeInstalled:MaterialBridgeListener.DISABLED_StartsWithNoneAndScopesItsOwn";
}


// The child's tests, in this order (disabled: only the parent below runs them, through --gtest_also_run_disabled_tests).
TEST(MaterialBridgeListener, DISABLED_LeavesABridgeInstalled)
{
	if (platform::GetEnvironmentValue(LeakSwitch).value_or(FString()) != "1")
	{
		return;
	}
	assets::SetMaterialBridge(new assets::CMaterialBridge());   // never destroyed: the check uninstalls it; the child exits
}

TEST(MaterialBridgeListener, DISABLED_StartsWithNoneAndScopesItsOwn)
{
	EXPECT_EQ(assets::GetInstalledMaterialBridge(), nullptr) << "the check uninstalled the bridge the test before left";
	assets::CScopedMaterialBridge bridge;
	EXPECT_EQ(assets::GetInstalledMaterialBridge(), &bridge.Get());
}

TEST(MaterialBridgeListener, ATestThatLeavesABridgeInstalledFailsAndTheNextStartsWithNone)
{
	const std::filesystem::path executable = platform::GetExecutablePath();
	const FString arguments[] = { FString(ChildFilter), FString("--gtest_also_run_disabled_tests") };
	{
		const test::CScopedEnvironment leak(LeakSwitch, "1");
		const test::SProcessResult result = test::RunProcess(executable, arguments);
		EXPECT_EQ(result.ExitCode, 1) << result.Output.CStr() << result.Errors.CStr();
		EXPECT_TRUE(result.Output.Contains("MaterialBridgeListener.DISABLED_LeavesABridgeInstalled left a material bridge installed"))
			<< result.Output.CStr();
		EXPECT_TRUE(result.Output.Contains("[  FAILED  ] MaterialBridgeListener.DISABLED_LeavesABridgeInstalled (")) << result.Output.CStr();
		EXPECT_TRUE(result.Output.Contains("[       OK ] MaterialBridgeListener.DISABLED_StartsWithNoneAndScopesItsOwn (")) << result.Output.CStr();
		EXPECT_TRUE(result.Output.Contains("[  FAILED  ] 1 test,")) << result.Output.CStr();
	}
	const test::SProcessResult control = test::RunProcess(executable, arguments);
	EXPECT_EQ(control.ExitCode, 0) << control.Output.CStr() << control.Errors.CStr();
	EXPECT_TRUE(control.Output.Contains("[  PASSED  ] 2 tests.")) << control.Output.CStr();
}
