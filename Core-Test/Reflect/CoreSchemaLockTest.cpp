// The engine's committed schema artifacts (design §6.6, §6.8; M5 brief P5): Schemas/Core.types.lock.yml holds against
// the live Core registry - Core's types filtered by their registering module, as `FRT.bat assets schema-lock --engine`
// checks them - so a Core change that would orphan keys in files (a serialized name gone without a FormerName or an
// upgrader, a kind change outside the built-in conversions, a former name reused) fails here as TYPE002; and in a build
// with editor data (the tool builds that write both files) the lock and Schemas/frt.schema.json are byte for byte what
// the code gives now, so a Core type or field added without `schema-lock --update --engine` and `schemas --engine` fails
// too. A working copy checked out with CRLF compares equal (CRs are dropped, as the verbs do).
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <algorithm>
#include <filesystem>
#include <optional>
#include <vector>

#include "Assets/AssetDiagnosticCodes.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Engine/ProjectSchema.h"
#include "EnginePaths.h"
#include "Platform/Platform.h"
#include "Reflect/SchemaLock.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::reflect;


namespace
{
constexpr FStringLiteral CoreModule = "Core";

std::filesystem::path GetEnginePath (FStringView Relative)
{
	return (paths::GetEngineDir() / Relative.ToPath()).make_preferred();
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


TEST(CoreSchemaLockTest, TheCommittedCoreLockHoldsAgainstTheLiveCoreTypes)
{
	const std::filesystem::path file = GetEnginePath(GetSchemaLockPath(CoreModule));
	const std::optional<FString> committed = ReadCommitted(file);
	ASSERT_TRUE(committed.has_value())
		<< FString::FromPath(file).CStr()
		<< " is missing: FRT.bat assets schema-lock --update --engine writes it (from a Development build)";

	SSchemaLock locked;
	SDiagnostic error;
	ASSERT_TRUE(ParseSchemaLock(committed->View(), locked, &error))
		<< "line " << error.Line << ": " << error.Message.CStr();
	EXPECT_EQ(locked.Module, CoreModule);
	ASSERT_FALSE(locked.Types.empty());

	const SSchemaLock live = BuildSchemaLock(CTypeRegistry::Get(), CoreModule);
	ASSERT_FALSE(live.Types.empty());
	// Only Core's own types: a test type registered under a fake image (CScopedTestTypes) or by Core-TestGame names
	// another module, and a released one is no longer bound.
	for (const SSchemaLockType& type : live.Types)
	{
		const STypeLookup found = CTypeRegistry::Get().Find(type.Name.View());
		const STypeInfo* info = CTypeRegistry::Get().Get(found.Type);
		ASSERT_NE(info, nullptr) << type.Name.CStr();
		EXPECT_TRUE(info->bCore) << type.Name.CStr() << " is in Core's live lock but was not registered by Core";
	}

	std::vector<SDiagnostic> problems;
	CheckSchemaLock(locked, live, "/Engine", problems);
	EXPECT_TRUE(problems.empty()) << "the Core code no longer matches " << FString::FromPath(file).CStr()
		<< " (TYPE002):" << Describe(problems).CStr();
	for (const SDiagnostic& problem : problems)
	{
		EXPECT_EQ(problem.Code, assets::Type002);
	}
	// Every type the lock names is still a Core type (a gone Plain type that no field leads to is no TYPE002, but the
	// committed file should not name it).
	for (const SSchemaLockType& type : locked.Types)
	{
		const bool bLive = std::any_of(
			live.Types.begin(), live.Types.end(), [&] (const SSchemaLockType& Live) { return Live.Name == type.Name; });
		EXPECT_TRUE(bLive) << type.Name.CStr()
			<< " is in the committed lock and no longer a Core type: run FRT.bat assets schema-lock "
				"--update --engine";
	}
}

TEST(CoreSchemaLockTest, TheCommittedCoreLockAndJsonSchemaAreWhatTheCodeWritesNow)
{
	if constexpr (!FRT_WITH_EDITOR_DATA)
	{
		GTEST_SKIP()
			<< "this build has no editor data: the committed lock and schema are written by a tool build, and checked there";
	}
	const std::filesystem::path lockFile = GetEnginePath(GetSchemaLockPath(CoreModule));
	const std::optional<FString> lock = ReadCommitted(lockFile);
	ASSERT_TRUE(lock.has_value()) << FString::FromPath(lockFile).CStr() << " is missing";
	FString liveLock;
	ASSERT_TRUE(EmitSchemaLock(BuildSchemaLock(CTypeRegistry::Get(), CoreModule), liveLock));
	EXPECT_TRUE(*lock == liveLock) << FString::FromPath(lockFile).CStr()
		<< " does not list Core's types as the code has them "
			"now: FRT.bat assets schema-lock --update --engine records them";

	const std::filesystem::path schemaFile = GetEnginePath("Schemas/frt.schema.json");
	const std::optional<FString> schema = ReadCommitted(schemaFile);
	ASSERT_TRUE(schema.has_value()) << FString::FromPath(schemaFile).CStr()
		<< " is missing: FRT.bat assets schemas --engine writes it";
	FString liveSchema;
	FString schemaError;
	// The engine's schema covers Core's types only, written by the one function `schemas` and the owner editor use.
	ASSERT_TRUE(MakeProjectSchema(FStringView(), liveSchema, &schemaError)) << schemaError.CStr();
	EXPECT_TRUE(*schema == liveSchema) << FString::FromPath(schemaFile).CStr()
		<< " is out of date: FRT.bat assets schemas --engine "
			"writes it";
}
