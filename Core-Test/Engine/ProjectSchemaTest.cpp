// The project's generated JSON Schema (Engine/ProjectSchema.h; design §6.8, M5 piece N5b): it is written only when its
// bytes change, in exactly the bytes `assets schemas` writes; the owner editor's hook regenerates it after a module load
// that changed a type - base -> field writes it once, with the new field - and a same-build reload writes nothing; a
// read-only host, a guest and a scripted run (the smoke test's writer included) never write it. Core-TestGame is a
// game DLL: the reload test runs in Debug and Development and skips in Release (monolithic).
#include <gtest/gtest.h>

#include <filesystem>
#include <optional>

#include "TestCommon.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Assets/Vcs/GitTestUtils.h"
#include "Reflect/ScopedTestTypes.h"
#include "TestGame/TestGame.h"

#include "Engine/Engine.h"
#include "Engine/GameModule.h"
#include "Engine/ProjectSchema.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;


namespace projectschematest
{
struct SThing
{
	int32 Count = 1;
};
}


FRT_DECLARE_TYPE(projectschematest::SThing, "SchemaHook.Thing");
FRT_REFLECT_STRUCT(projectschematest::SThing, meta::DataAsset)
	FRT_FIELD(Count)
FRT_REFLECT_END()


namespace
{
std::optional<FString> ReadSchema (const std::filesystem::path& Project)
{
	return platform::ReadFileText(GetProjectSchemaPath(Project), ETextFileEncoding::Raw);
}

std::filesystem::path MakeProjectDir (FStringView Name)
{
	const std::filesystem::path dir = std::filesystem::temp_directory_path()
		/ FString::Format("FRT Схема {} {}", Name, platform::GetCurrentProcessId()).ToPath();
	std::error_code ec;
	std::filesystem::remove_all(dir, ec);
	std::filesystem::create_directories(dir, ec);
	return dir;
}
}


TEST(ProjectSchema, OnlyTheProjectsUnscriptedWriterRegenerates)
{
	using assets::EOwnerRole;
	EXPECT_TRUE(CProjectSchemaHook::IsEnabledFor(EOwnerRole::Writer, false));
	EXPECT_FALSE(CProjectSchemaHook::IsEnabledFor(EOwnerRole::Writer, true))
		<< "a scripted run writes nothing, its writer neither";
	EXPECT_FALSE(CProjectSchemaHook::IsEnabledFor(EOwnerRole::ReadOnly, false));
	EXPECT_FALSE(CProjectSchemaHook::IsEnabledFor(EOwnerRole::Guest, false));
	const CProjectSchemaHook guest({ std::filesystem::temp_directory_path(), nullptr, EOwnerRole::Guest, false });
	EXPECT_FALSE(guest.IsEnabled());
}

TEST(ProjectSchema, TheSchemaIsWrittenOnlyWhenItsBytesChange)
{
	const test::CScopedTestTypes types({ test::TypeDescOf<projectschematest::SThing>() }, "SchemaHook.Module");
	ASSERT_TRUE(types.IsRegistered());
	const std::filesystem::path project = MakeProjectDir("байти");
	FString error;
#if FRT_WITH_EDITOR_DATA
	FString schema;
	ASSERT_TRUE(MakeProjectSchema("SchemaHook.Module", schema, &error)) << error.CStr();
	EXPECT_TRUE(schema.Contains("SchemaHook.Thing")) << "the module's types";
	EXPECT_TRUE(schema.Contains("frt.DataTable")) << "and Core's";
	ASSERT_EQ(WriteProjectSchema(project, "SchemaHook.Module", &error), EProjectSchemaWrite::Written) << error.CStr();
	EXPECT_EQ(ReadSchema(project), std::optional<FString>(schema));
	EXPECT_EQ(WriteProjectSchema(project, "SchemaHook.Module", &error), EProjectSchemaWrite::Unchanged);
	// A working copy with CRLF holds the same schema.
	ASSERT_TRUE(platform::WriteFileText(GetProjectSchemaPath(project), schema.Replace("\n", "\r\n")));
	EXPECT_EQ(WriteProjectSchema(project, "SchemaHook.Module", &error), EProjectSchemaWrite::Unchanged);
	FString core;
	ASSERT_TRUE(MakeProjectSchema({}, core, &error));
	EXPECT_FALSE(core.Contains("SchemaHook.Thing")) << "without a module: Core's types alone";
#else
	EXPECT_EQ(WriteProjectSchema(project, "SchemaHook.Module", &error), EProjectSchemaWrite::Failed)
		<< "no editor data: no schema";
	EXPECT_FALSE(error.IsEmpty());
	EXPECT_FALSE(ReadSchema(project).has_value());
#endif
	std::error_code ec;
	std::filesystem::remove_all(project, ec);
}

#if !FRT_MONOLITHIC && FRT_WITH_EDITOR_DATA
TEST(ProjectSchema, TheOwnersHookWritesOnceAfterAReloadThatChangedATypeAndNoOtherHostWrites)
{
	using namespace frt::test_game;
	std::error_code ec;
	ASSERT_TRUE(std::filesystem::is_regular_file(GetModuleFile(GetTestBinariesDir(), ModuleName), ec))
		<< "Core-TestGame is not built (it builds with Core-Test)";
	test::CScopedEnvironment environment("FRT_TEST_GAME_VARIANT", "base");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	const CCoreModuleReleaseListener core;
	CGameModule module(&pool);
	module.SetQuiet(true);
	ASSERT_TRUE(module.Load(ModuleName, GetTestBinariesDir())) << module.GetLoadError().CStr();

	using assets::EOwnerRole;
	const std::filesystem::path owner = MakeProjectDir("власник");
	const std::filesystem::path readOnly = MakeProjectDir("читач");
	const std::filesystem::path guest = MakeProjectDir("гість");
	const std::filesystem::path scripted = MakeProjectDir("сценарій");
	{
		CProjectSchemaHook ownerHook({ owner, &module, EOwnerRole::Writer, false });
		CProjectSchemaHook readOnlyHook({ readOnly, &module, EOwnerRole::ReadOnly, false });
		CProjectSchemaHook guestHook({ guest, &module, EOwnerRole::Guest, false });
		CProjectSchemaHook scriptedHook({ scripted, &module, EOwnerRole::Writer, true });
		ASSERT_TRUE(ownerHook.IsEnabled());

		// The editor's start: the first load happened before the hook.
		EXPECT_EQ(ownerHook.Refresh(), EProjectSchemaWrite::Written) << ownerHook.GetLastErrorText().CStr();
		EXPECT_EQ(ownerHook.Refresh(), EProjectSchemaWrite::Unchanged);
		const std::optional<FString> base = ReadSchema(owner);
		ASSERT_TRUE(base.has_value());
		EXPECT_TRUE(base->Contains("TestGame.Weapon"));
		EXPECT_FALSE(base->Contains("\"Weight\""));

		// base -> field: TestGame.Weapon gains Weight, a changed type: written once, with it.
		platform::SetEnvironmentValue("FRT_TEST_GAME_VARIANT", "field");
		ASSERT_TRUE(module.Load(ModuleName, GetTestBinariesDir())) << module.GetLoadError().CStr();
		EXPECT_EQ(ownerHook.GetWriteCount(), 2u);
		const std::optional<FString> field = ReadSchema(owner);
		ASSERT_TRUE(field.has_value());
		EXPECT_TRUE(field->Contains("\"Weight\"")) << "the new field is in the schema";
		FString expected;
		ASSERT_TRUE(MakeProjectSchema(module.GetName(), expected));
		EXPECT_EQ(*field, expected) << "the bytes `assets schemas` writes";

		// The same build again changes no type: nothing is written.
		ASSERT_TRUE(module.Load(ModuleName, GetTestBinariesDir())) << module.GetLoadError().CStr();
		EXPECT_EQ(ownerHook.GetWriteCount(), 2u);

		EXPECT_EQ(readOnlyHook.Refresh(), EProjectSchemaWrite::Unchanged);
		for (const std::filesystem::path& other : { readOnly, guest, scripted })
		{
			EXPECT_FALSE(ReadSchema(other).has_value())
				<< FString::FromPath(other).CStr() << ": only the unscripted writer writes";
		}
		EXPECT_EQ(readOnlyHook.GetWriteCount() + guestHook.GetWriteCount() + scriptedHook.GetWriteCount(), 0u);
	}
	module.Unload();
	for (const std::filesystem::path& dir : { owner, readOnly, guest, scripted })
	{
		std::filesystem::remove_all(dir, ec);
	}
}
#else
TEST(ProjectSchema, TheOwnersHookWritesOnceAfterAReloadThatChangedATypeAndNoOtherHostWrites)
{
	GTEST_SKIP()
		<< "Core-TestGame is a game DLL (Release links the game in and loads none), and the schema needs editor data";
}
#endif
