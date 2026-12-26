// Core-Test's check for installed geometry pools (Core-Test/TestMain.cpp; M9a decision 57; piece S0b): a test that leaves a
// geometry pool installed fails, and the test after it starts with none. Checked in a child Core-Test, as the texture
// pool's check is (TexturePoolListenerTest.cpp): the child's verdicts of a test that leaks a pool on purpose (only when
// FRT_TEST_LEAK_GEOMETRY_POOL=1 asks it to) and of a test whose scoped pool goes with it; the same child run without the
// switch passes, so the failure is the check's verdict on the leak and nothing else. The pool is a stub of
// assets::IGeometryPool (asset-side), so the check runs in Headless builds too.
#include <gtest/gtest.h>

#include <filesystem>

#include "TestProcess.h"
#include "Assets/Vcs/GitTestUtils.h"

#include "Assets/Types/MeshType.h"
#include "Containers/String.h"
#include "Platform/Platform.h"

using namespace frt;


namespace
{
constexpr FStringLiteral LeakSwitch = "FRT_TEST_LEAK_GEOMETRY_POOL";
constexpr FStringLiteral ChildFilter =
	"--gtest_filter=GeometryPoolListener.DISABLED_LeavesAPoolInstalled:GeometryPoolListener.DISABLED_StartsWithNoneAndScopesItsOwn";


// A geometry pool that holds nothing: what the check sees installed.
class CStubGeometryPool final : public assets::IGeometryPool
{
public:
	virtual FStringLiteral GetName () const override { return "Test.Geometry"; }
	virtual uint64 GetBudgetBytes () const override { return 0u; }
	virtual uint64 GetResidentBytes () const override { return 0u; }
	virtual void TickCpu (const assets::SResidencyContext& /*Context*/) override {}
	virtual uint64 Trim (uint64 /*BytesToFree*/, assets::ETrimReason /*Reason*/) override { return 0u; }
	virtual bool IsIdle () const override { return true; }

	virtual void Admit (
		assets::HAsset /*Owner*/,
		assets::SIssueOrder /*Order*/,
		const assets::SGeometryStreams& /*Streams*/) override
	{}

	virtual void Remove (assets::HAsset /*Owner*/) override {}
	virtual void CancelReplacement (assets::HAsset /*Owner*/) override {}
	virtual assets::SGeometryPoolSlotState GetSlotState (assets::HAsset /*Owner*/) const override { return {}; }
	virtual assets::SGeometryPoolStats GetStats () const override { return {}; }
};
}


// The child's tests, in this order (disabled: only the parent below runs them, through --gtest_also_run_disabled_tests).
TEST(GeometryPoolListener, DISABLED_LeavesAPoolInstalled)
{
	if (platform::GetEnvironmentValue(LeakSwitch).value_or(FString()) != "1")
	{
		return;
	}
	static CStubGeometryPool pool;   // a static: the check uninstalls it, and the child exits
	assets::SetGeometryPool(&pool);
}

TEST(GeometryPoolListener, DISABLED_StartsWithNoneAndScopesItsOwn)
{
	EXPECT_EQ(assets::GetInstalledGeometryPool(), nullptr) << "the check uninstalled the pool the test before left";
	CStubGeometryPool pool;
	{
		const assets::CScopedGeometryPool scoped(pool);
		EXPECT_EQ(assets::GetInstalledGeometryPool(), &pool);
		EXPECT_EQ(assets::GetMeshAssetType().GetPool(), &pool) << "the mesh type's pool is the installed one";
	}
	EXPECT_EQ(assets::GetInstalledGeometryPool(), nullptr) << "the scope puts back what was installed before";
	EXPECT_EQ(assets::GetMeshAssetType().GetPool(), nullptr);
}

TEST(GeometryPoolListener, ATestThatLeavesAPoolInstalledFailsAndTheNextStartsWithNone)
{
	const std::filesystem::path executable = platform::GetExecutablePath();
	const FString arguments[] = { FString(ChildFilter), FString("--gtest_also_run_disabled_tests") };
	{
		const test::CScopedEnvironment leak(LeakSwitch, "1");
		const test::SProcessResult result = test::RunProcess(executable, arguments);
		EXPECT_EQ(result.ExitCode, 1) << result.Output.CStr() << result.Errors.CStr();
		EXPECT_TRUE(
			result.Output.Contains("GeometryPoolListener.DISABLED_LeavesAPoolInstalled left a geometry pool installed"))
			<< result.Output.CStr();
		EXPECT_TRUE(result.Output.Contains("[  FAILED  ] GeometryPoolListener.DISABLED_LeavesAPoolInstalled ("))
			<< result.Output.CStr();
		EXPECT_TRUE(
			result.Output.Contains("[       OK ] GeometryPoolListener.DISABLED_StartsWithNoneAndScopesItsOwn ("))
			<< result.Output.CStr();
		EXPECT_TRUE(result.Output.Contains("[  FAILED  ] 1 test,")) << result.Output.CStr();
	}
	const test::SProcessResult control = test::RunProcess(executable, arguments);
	EXPECT_EQ(control.ExitCode, 0) << control.Output.CStr() << control.Errors.CStr();
	EXPECT_TRUE(control.Output.Contains("[  PASSED  ] 2 tests.")) << control.Output.CStr();
}
