#pragma once

#include <atomic>
#include <filesystem>

#include "CoreTypes.h"
#include "Containers/String.h"
#include "Functional/UniqueFunction.h"
#include "Platform/Platform.h"


/**
 * Core-TestGame: a real game module for the tests (Premake/Projects/core-test.lua), built like a game - it links Core and
 * implements FRT_IMPLEMENT_GAME_MODULE - and loaded through CGameModule. It exists in Debug and Development only: a
 * test that needs it fails with a clear message when the DLL is missing there, and skips in Release (monolithic), where
 * nothing loads a game DLL.
 *
 * Its GameInstance builds nothing. Its RegisterTypes reads FRT_TEST_GAME_VARIANT (base, default, insert, renamed, layout, rules,
 * field: the variants of the M5 brief's conventions) and registers the variant's types: TestGame.Weapon (a primary data
 * asset with a reference of each kind to every Core asset type that has a reflected type, frt.Transform and frt.Color
 * fields, the enum TestGame.Damage, the computed tag DPS and an upgrader from version 1), TestGame.AmmoRow (a row type)
 * and TestGame.Gadget (a data asset with no functions); Game/TestGame.cpp says what each variant changes. Besides the game, it exports hooks a test calls by name, so the code they run - a job blocked in the module, a
 * callable whose invoker and manager the module instantiated, a build step, a decode - is in the module's image when
 * the module is released and unloaded (Core-Test/Engine/GameModuleTest.cpp).
 *
 * Core-TestGameStale is the same kind of module built for the ABI version before this one: the loader refuses it.
 */
namespace frt::test_game
{
inline constexpr FStringLiteral ModuleName = "Core-TestGame";
inline constexpr FStringLiteral StaleModuleName = "Core-TestGameStale";

// The stable names of the module's reflected types (Game/TestGame.cpp).
inline constexpr FStringLiteral WeaponTypeName = "TestGame.Weapon";
inline constexpr FStringLiteral BlasterTypeName = "TestGame.Blaster";      // the renamed variant's Weapon
inline constexpr FStringLiteral AmmoRowTypeName = "TestGame.AmmoRow";
inline constexpr FStringLiteral GadgetTypeName = "TestGame.Gadget";
inline constexpr FStringLiteral InsertedTypeName = "TestGame.Inserted";    // the insert variant's first type
inline constexpr FStringLiteral DamageTypeName = "TestGame.Damage";

// What a hook blocked in the module waits on. Entered once the module's code runs, Release set by the test (a second
// thread, or its watchdog), Returned once the module's code has returned.
struct SModuleGate
{
	std::atomic<bool> Entered = false;
	std::atomic<bool> Release = false;
	std::atomic<int> Returned = 0;
};

// Counts the destructions of objects whose destructor is the module's code (a callable's captures).
struct SDestroyCounter
{
	std::atomic<int> Destroyed = 0;
};

// The decode a test runs on a worker the way the renderer's texture streaming does (TextureManager: a job with no
// completion that writes a slot): the module's code fills it.
struct SDecodeSlot
{
	uint32 Width = 0u;
	uint32 Height = 0u;
	uint32 Checksum = 0u;
	std::atomic<bool> bFinished = false;
};

using TestCallback = TUniqueFunction<void (int&)>;

// void (SModuleGate*): enters, waits for Release, returns.
inline constexpr char BlockInModuleName[] = "FrtTestGame_BlockInModule";
using BlockInModuleFunction = void (*) (SModuleGate* Gate);

// void (TestCallback* Out, SDestroyCounter* Counter): a callable that adds 7, holding a capture whose destructor (the
// module's code) counts into Counter; its invoker and manager are instantiated in the module.
inline constexpr char MakeCallbackName[] = "FrtTestGame_MakeCallback";
using MakeCallbackFunction = void (*) (TestCallback* Out, SDestroyCounter* Counter);

// void (void* OutStep, SModuleGate* Gate): writes an assets::FBuildStepFunction (Assets/BuildScheduler.h) into OutStep
// whose run blocks on Gate, then succeeds with one byte; the callable is the module's.
inline constexpr char MakeBuildStepName[] = "FrtTestGame_MakeBuildStep";
using MakeBuildStepFunction = void (*) (void* OutStep, SModuleGate* Gate);

// void (SModuleGate* Gate, SDecodeSlot* Slot): blocks on Gate, then decodes a generated 16 x 8 image into Slot.
inline constexpr char DecodeName[] = "FrtTestGame_Decode";
using DecodeFunction = void (*) (SModuleGate* Gate, SDecodeSlot* Slot);

// void (): records a CPU scope named by a literal of the module (FRT_CPU_SCOPE "TestGame.Scope").
inline constexpr char RecordScopeName[] = "FrtTestGame_RecordScope";
using RecordScopeFunction = void (*) ();
inline constexpr FStringLiteral ScopeName = "TestGame.Scope";
// The module records one more scope, named by its own literal, from a static destructor while it unloads
// (DLL_PROCESS_DETACH), with these ticks, which no real scope has.
inline constexpr uint64 DetachScopeBeginTicks = 7770001u;
inline constexpr uint64 DetachScopeEndTicks = 7770002u;

// const char* (): the variant RegisterTypes read last (FRT_TEST_GAME_VARIANT; "base" when unset).
inline constexpr char GetVariantName[] = "FrtTestGame_GetVariant";
using GetVariantFunction = const char* (*) ();
// uint32 (): how many times RegisterTypes ran in this load of the module.
inline constexpr char GetRegisterCallsName[] = "FrtTestGame_GetRegisterCalls";
using GetRegisterCallsFunction = uint32 (*) ();

/**
 * Where the test modules are. CGameModule::Load(Name, Directory) loads <Directory>/<Name>-<Configuration>.dll: the test
 * games beside this executable (Binaries/<platform>), the frozen Blank template's under
 * Intermediate/FrozenTemplates/Blank/Binaries/<platform> (Premake/Projects/core-test.lua).
 */
inline std::filesystem::path GetTestBinariesDir ()
{
	return platform::GetExecutablePath().parent_path();
}

inline std::filesystem::path GetFrozenBlankBinariesDir ()
{
	const std::filesystem::path binaries = GetTestBinariesDir();
	return binaries.parent_path().parent_path() / "Intermediate" / "FrozenTemplates" / "Blank" / "Binaries" / binaries.filename();
}

// The file CGameModule::Load(Name, Directory) loads in this configuration (before any hot-reload copy).
inline std::filesystem::path GetModuleFile (const std::filesystem::path& Directory, FStringView Name)
{
	return Directory / FString::Format("{}-{}.dll", Name, FRT_CONFIG_NAME).ToPath();
}
}
