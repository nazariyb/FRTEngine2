// Blank's data (Templates/Blank/Source/BlankData.h; M6 decision 42, piece L6), checked in Core-Test before any host runs
// the template. Blank's types are registered from the template's own header and descriptors, compiled into Core-Test
// exactly as Blank's module compiles them (the include of BlankData.cpp below), under a fake image named "Blank"
// (CScopedTestTypes), so what is checked here is the module's code. Invariants:
// - the committed schema lock, Templates/Blank/Schemas/Blank.types.lock.yml, holds against Blank's types (TYPE002
//   otherwise) and, in a build with editor data, is byte for byte what `assets schema-lock --update` writes for them now:
//   a type or field changed without the lock fails here;
// - registering them refuses nothing: every type and field of BlankData.h is one the registry accepts (C++ defaults
//   with a text form and no reference, decision 7).
// Other Core-Test files that need Blank's types (the registry's golden dump, the template cook) include BlankData.h and
// register its descriptors, which this file defines once for the executable.
#include <gtest/gtest.h>

#include "TestCommon.h"
#include "Reflect/ScopedTestTypes.h"

#include <filesystem>
#include <optional>
#include <vector>

#include "Assets/AssetDiagnosticCodes.h"
#include "BuildConfig.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "EnginePaths.h"
#include "Platform/Platform.h"
#include "Reflect/SchemaLock.h"
#include "Reflect/TypeRegistry.h"

// Blank's types and their descriptors, as the template's module compiles them.
#include "../../Templates/Blank/Source/BlankData.cpp"

using namespace frt;


namespace
{
// The module name Blank's types register under (its game module's, FRT_GAME_MODULE_NAME): what the lock names.
constexpr FStringLiteral BlankModule = "Blank";

std::filesystem::path GetBlankPath (FStringView Relative)
{
	return (paths::GetEngineDir() / "Templates" / "Blank" / Relative.ToPath()).make_preferred();
}

// The committed file's text with every CR dropped; nullopt when it cannot be read.
std::optional<FString> ReadCommitted (const std::filesystem::path& File)
{
	std::optional<FString> text = platform::ReadFileText(File, ETextFileEncoding::Raw);
	if (text.has_value() && text->Contains('\r'))
	{
		*text = text->Replace("\r", "");
	}
	return text;
}

FString Describe (const std::vector<SDiagnostic>& Problems)
{
	FString out;
	for (const SDiagnostic& problem : Problems)
	{
		out += FString::Format("\n  {} {}: {}", FormatDiagnosticCode(problem.Code), problem.FieldPath, problem.Message);
	}
	return out;
}
}


TEST(BlankDataTest, BlanksTypesRegisterWithNothingRefusedAndTheCommittedLockHoldsAgainstThem)
{
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types({ test::TypeDescOf<SBlankSceneData>(), test::TypeDescOf<SBlankShapeRow>() }, BlankModule);
	ASSERT_TRUE(types.IsRegistered()) << FString(reflect::CTypeRegistry::Get().GetLastErrorText()).CStr();
	for (const FStringView name : { FStringView("Blank.SceneData"), FStringView("Blank.ShapeRow"), FStringView("Blank.ShapeMesh"),
		FStringView("Blank.ShapeMaterial") })
	{
		EXPECT_NE(reflect::CTypeRegistry::Get().Find(name).Type, reflect::InvalidTypeId) << FString(name).CStr() << " is registered";
	}

	const std::filesystem::path file = GetBlankPath(reflect::GetSchemaLockPath(BlankModule));
	const std::optional<FString> committed = ReadCommitted(file);
	ASSERT_TRUE(committed.has_value()) << FString::FromPath(file).CStr()
		<< " is missing: FRT.bat assets -Project=Templates/Blank schema-lock --update writes it (Blank built in Development)";
	reflect::SSchemaLock locked;
	SDiagnostic error;
	ASSERT_TRUE(reflect::ParseSchemaLock(committed->View(), locked, &error)) << "line " << error.Line << ": " << error.Message.CStr();
	EXPECT_EQ(locked.Module, BlankModule);
	const reflect::SSchemaLock live = reflect::BuildSchemaLock(reflect::CTypeRegistry::Get(), BlankModule);
	ASSERT_EQ(live.Types.size(), 4u) << "the scene, the row and their two enums";
	std::vector<SDiagnostic> problems;
	reflect::CheckSchemaLock(locked, live, "/Project", problems);
	EXPECT_TRUE(problems.empty()) << "Blank's types no longer match " << FString::FromPath(file).CStr() << " (TYPE002):" << Describe(problems).CStr();
	EXPECT_EQ(locked.Types.size(), live.Types.size()) << "the committed lock names exactly Blank's types";

	if constexpr (FRT_WITH_EDITOR_DATA)
	{
		FString written;
		ASSERT_TRUE(reflect::EmitSchemaLock(live, written));
		EXPECT_TRUE(*committed == written) << FString::FromPath(file).CStr() << " is not what schema-lock --update writes for Blank's "
			"types now: FRT.bat assets -Project=Templates/Blank schema-lock --update records them";
	}
}
