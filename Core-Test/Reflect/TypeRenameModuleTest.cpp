// Renaming a real game module's type and renaming it back (design §6.1 "released-type stubs", §6.6 "Rename the type";
// M5-Stage6-Handoff open item 8): Core-TestGame's base variant registers TestGame.Weapon, its renamed variant registers
// it as TestGame.Blaster with FormerTypeNames("TestGame.Weapon"). Across base -> renamed -> base reloads in one process
// the type keeps one TypeId: the rename rebinds the released Weapon, and the un-rename takes the id back from the
// released Blaster, so records and tables keep their numbers and the registry gains no entry.
// In a child process: the reloads would leave the test process's weapon type renamed back and forth under later tests
// (and --gtest_repeat). Core-TestGame exists in Debug and Development only: in Release (monolithic) this skips.
#include <gtest/gtest.h>

#include <cstdio>
#include <filesystem>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Vcs/GitTestUtils.h"
#include "TestGame/TestGame.h"

#include "Engine/Engine.h"
#include "Engine/GameModule.h"
#include "Jobs/WorkerPool.h"
#include "Platform/Platform.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;


#if !FRT_MONOLITHIC
namespace
{
using namespace frt::test_game;


struct SRenameGame
{
	SRenameGame ()
		: Environment("FRT_TEST_GAME_VARIANT", "base")
		, Pool(jobs::SWorkerPoolDesc { .ThreadCount = 1u })
		, Module(&Pool)
	{
		Module.SetQuiet(true);
	}

	bool Load (FStringView Variant)
	{
		platform::SetEnvironmentValue("FRT_TEST_GAME_VARIANT", Variant);
		if (!Module.Load(ModuleName, GetTestBinariesDir()) || Module.GetRefusedTypeCount() != 0u)
		{
			std::fprintf(
				stderr, "%s: %s %s\n", FString(Variant).CStr(), Module.GetLoadError().CStr(),
				FString(reflect::CTypeRegistry::Get().GetLastErrorText()).CStr());
			return false;
		}
		return true;
	}

	test::CScopedEnvironment Environment;
	jobs::CWorkerPool Pool;
	const CCoreModuleReleaseListener Core;
	CGameModule Module;
};


int RunUnRenameChild (std::span<const FString> Arguments)
{
	if (!Arguments.empty())
	{
		return 2;
	}
	const reflect::CTypeRegistry& registry = reflect::CTypeRegistry::Get();
	SRenameGame game;
	if (!game.Load("base"))
	{
		return 3;
	}
	const reflect::TypeId weapon = registry.Find(WeaponTypeName).Type;
	const reflect::TypeId row = registry.Find(AmmoRowTypeName).Type;
	const uint32 count = registry.GetCount();
	if (!game.Load("renamed"))
	{
		return 4;
	}
	const reflect::STypeLookup renamedOld = registry.Find(WeaponTypeName);
	std::printf(
		"renamed: blaster-is-weapon=%d old-name-redirects=%d\n", registry.Find(BlasterTypeName).Type == weapon ? 1 : 0,
		renamedOld.Type == weapon && renamedOld.bThroughRedirect ? 1 : 0);
	if (!game.Load("base"))
	{
		return 5;
	}
	const reflect::STypeLookup back = registry.Find(WeaponTypeName);
	const reflect::STypeInfo* info = registry.Get(weapon);
	std::printf(
		"un-renamed: weapon-is-weapon=%d exact=%d bound=%d name=%s blaster-gone=%d row-kept=%d new-entries=%u\n",
		back.Type == weapon ? 1 : 0, back.bThroughRedirect ? 0 : 1, registry.IsBound(weapon) ? 1 : 0,
		info != nullptr ? FString(info->Name).CStr() : "-",
		registry.Find(BlasterTypeName).Type == reflect::InvalidTypeId ? 1 : 0,
		registry.Find(AmmoRowTypeName).Type == row ? 1 : 0, registry.GetCount() - count);
	game.Module.Unload();
	return 0;
}

const bool bUnRenameChildRegistered = test::RegisterChildMode("reflect-type-un-rename", &RunUnRenameChild);
}


TEST(TypeRenameModuleTest, RenamingAGameTypeBackTakesItsTypeIdBackFromTheReleasedRenamedType)
{
	std::error_code ec;
	const std::filesystem::path file = GetModuleFile(GetTestBinariesDir(), ModuleName);
	ASSERT_TRUE(std::filesystem::is_regular_file(file, ec))
		<< FString::FromPath(file).CStr() << " is not built: build Core-TestGame (it builds with Core-Test)";
	const test::SProcessResult result = test::RunProcess(
		platform::GetExecutablePath(),
		std::vector<FString> { FString(test::ChildModeSwitch) + "reflect-type-un-rename" });
	ASSERT_EQ(result.ExitCode, 0) << result.Output.CStr() << result.Errors.CStr();
	EXPECT_TRUE(result.Output.View().Contains("renamed: blaster-is-weapon=1 old-name-redirects=1"))
		<< result.Output.CStr();
	EXPECT_TRUE(result.Output.View().Contains(
		"un-renamed: weapon-is-weapon=1 exact=1 bound=1 name=TestGame.Weapon blaster-gone=1 row-kept=1 new-entries=0"))
		<< result.Output.CStr();
}
#else
TEST(TypeRenameModuleTest, RenamingAGameTypeBackTakesItsTypeIdBackFromTheReleasedRenamedType)
{
	GTEST_SKIP() << "Core-TestGame is a game DLL; the monolithic Release loads none";
}
#endif
