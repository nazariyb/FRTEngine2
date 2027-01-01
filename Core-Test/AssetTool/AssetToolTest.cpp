// AssetTool's command line as scripts see it (AssetTool/Source, design §13.1): the exit codes - 0 for
// success, 2 for every usage error (unknown options too), 3 when the writer lock cannot be taken for a
// reason other than an owner, 4 when a run that writes meets a mount another process owns - the shape of
// the --json lines (one object per line, stable field names), help's list of verbs, newguid's GUIDs, the
// asset registry's verbs (scan, status, query, refs, referencers, explain, list-rules, dump registry: only scan
// writes, and only under the lock; their answers, exit codes and positioned query errors), the
// writer lock of /Project and, with --engine, of /Engine: a read-only run never takes it, a second writer runs as a
// read-only guest only when the project's Safety.GuestProcesses says so, and AssetTool's
// own lock verb keeps every other writer out until its input ends. While the MIG001 gate is on, a project behind the
// engine's migrations is written by nothing but migrate. A verb that writes nothing runs beside a
// working directory's project it cannot use. The ddc verbs (§7.4, §13.2) count, trim and check the store
// FRT_DDC_DIR or --ddc names, never create one, keep what every BuildState log of the machine names (the
// project's, the engine's, the recent projects') without writing any of them, and with --ci trim nothing. The type
// verbs (M5) read the type registry the host filled, the game module's types included when it loads: types lists them,
// schema-lock --update writes the module's lock and schema-lock checks it (TYPE002), schemas writes the JSON Schema.
// With the Blender this PC has (M9c, labels-2), a cook analyzes every .blend again before it plans, so one whose labels the
// snapshot holds, an input of whose export went since, is exported again and cooked with its new labels; so does a
// `cook --verify` whose BuildState cannot be opened.
// Runs the AssetTool executable beside Core-Test on a scratch project in a directory with a non-ASCII name,
// and a copy of it in a scratch engine checkout for /Engine. Release builds no AssetTool: skipped there.
#include <gtest/gtest.h>

#include "Assets/Meta/AssetWriterTestUtils.h"
#include "Assets/Meta/MigrationsTestUtils.h"
#include "Assets/Registry/ToolRecordTestSupport.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Assets/Vcs/GitTestUtils.h"
#include "TestCommon.h"
#include "TestGame/TestGame.h"
#include "TestProcess.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <fcntl.h>
#include <filesystem>
#include <initializer_list>
#include <io.h>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <share.h>
#include <sys/stat.h>
#include <system_error>
#include <thread>
#include <vector>

#include "BuildConfig.h"
#include "EnginePaths.h"
#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetId.h"
#include "Assets/AssetRegistry.h"
#include "Assets/BuildState.h"
#include "Assets/Catalog/CookedRegistry.h"
#include "Assets/Cook/CookReport.h"
#include "Assets/Cook/Cooker.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Io/DdcChunkSource.h"
#include "Assets/Meta/AssetWriter.h"
#include "Assets/Meta/OpUndo.h"
#include "Assets/Meta/Validation.h"
#include "Assets/Pipeline/BuildService.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/RecordBuildPlan.h"
#include "Assets/MountPaths.h"
#include "Assets/OwnerLock.h"
#include "Assets/Registry/RegistryDelta.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Tools/BlenderTool.h"
#include "Assets/Tools/ExternalTools.h"
#include "Assets/Targets.h"
#include "Assets/Vcs/GitVcsProvider.h"
#include "Containers/String.h"
#include "Diagnostics/Diagnostics.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileLock.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"
#include "Project/Project.h"
#include "Project/UserRegistry.h"
#include "Reflect/DataTreeJson.h"
#include "Reflect/JsonSchemaWriter.h"
#include "Reflect/SchemaLock.h"
#include "Reflect/TypeRegistry.h"

#include <Windows.h>

using namespace frt;


namespace
{
// The C++ initializer newguid prints declares a constant: SGuid is an aggregate.
constexpr assets::SGuid InitializerExample {
	{ 0x9f, 0xc0, 0xd4, 0x01, 0x0b, 0xbf, 0x28, 0xb4, 0x59, 0x40, 0x72, 0xe7, 0x2b, 0x86, 0x55, 0xab }
};
static_assert(InitializerExample.IsValid() && InitializerExample.GetVersion() == 2u);

// What the build appends to the names of this configuration's binaries: Core-Test-<config>.exe gives
// "-<config>" ("-Development-Default"); Release's plain names give "".
FString GetConfigurationSuffix ()
{
	const FString stem = FString::FromPath(platform::GetExecutablePath().stem());
	constexpr FStringLiteral prefix = "Core-Test";
	return FString(stem.View().RightChop(stem.StartsWith(prefix) ? prefix.Len() : stem.Len()));
}

// AssetTool beside this executable, named as the build names it: Core-Test-<config>.exe runs
// AssetTool-<config>.exe.
std::filesystem::path GetAssetToolPath ()
{
	return platform::GetExecutablePath().parent_path() / ("AssetTool" + GetConfigurationSuffix() + ".exe").ToPath();
}

std::vector<FStringView> SplitLines (FStringView Text)
{
	std::vector<FStringView> lines;
	for (const FStringView line : Text.Lines())
	{
		lines.push_back(line);
	}
	return lines;
}

bool HasLineThatEndsWith (FStringView Text, FStringView End)
{
	const std::vector<FStringView> lines = SplitLines(Text);
	return std::any_of(lines.begin(), lines.end(), [End] (FStringView Line) { return Line.EndsWith(End); });
}

bool IsLowerHex (FStringView Text)
{
	for (const char c : Text)
	{
		if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
		{
			return false;
		}
	}
	return true;
}

// "SGuid { { 0x9f, 0xc0, ... } }" back to the bytes it initializes; nullopt if it is not that shape.
std::optional<assets::SGuid> ParseInitializer (FStringView Text)
{
	constexpr FStringLiteral Prefix = "SGuid { { ";
	constexpr FStringLiteral Suffix = " } }";
	if (!Text.StartsWith(Prefix) || !Text.EndsWith(Suffix))
	{
		return std::nullopt;
	}
	assets::SGuid guid;
	uint32 count = 0u;
	for (const FStringView byte :
		Text.Mid(Prefix.Len(), Text.Len() - Prefix.Len() - Suffix.Len()).Split(FStringView(", ")))
	{
		if (count == assets::SGuid::Size || byte.Len() != 4u || !byte.StartsWith("0x")
			|| !IsLowerHex(byte.RightChop(2u)))
		{
			return std::nullopt;
		}
		guid.Bytes[count++] = static_cast<uint8>(byte.RightChop(2u).ToUInt32(16u).value_or(0u));
	}
	return count == assets::SGuid::Size ? std::optional<assets::SGuid>(guid) : std::nullopt;
}

// The number after "Field": in a --json line; nullopt without one.
std::optional<uint64> JsonUInt (FStringView Line, FStringView Field)
{
	const FString prefix = "\"" + Field + "\":";
	const uint32 at = Line.Find(prefix);
	if (at == FStringView::NotFound)
	{
		return std::nullopt;
	}
	const FStringView rest = Line.RightChop(at + prefix.Len());
	uint32 digits = 0u;
	while (digits < rest.Len() && rest[digits] >= '0' && rest[digits] <= '9')
	{
		++digits;
	}
	return rest.Left(digits).ToUInt64();
}

// Bytes no compressor shrinks, different for each seed: values the DDC keeps as files of their own.
std::vector<uint8> NoiseBytes (size_t Size, uint32 Seed)
{
	std::vector<uint8> bytes(Size);
	uint64 state = 0x9e3779b97f4a7c15ull * (Seed + 1u);
	for (uint8& byte : bytes)
	{
		state ^= state << 13u;
		state ^= state >> 7u;
		state ^= state << 17u;
		byte = static_cast<uint8>(state >> 32u);
	}
	return bytes;
}

// A record key of the scratch store, from its number.
hash::SContentHash ScratchKey (uint32 Number)
{
	const uint8 bytes[] = { static_cast<uint8>(Number), static_cast<uint8>(Number >> 8u), 'k', 'e', 'y' };
	return hash::HashContent(bytes);
}

// How many times Part stands in Text.
uint32 CountIn (FStringView Text, FStringView Part)
{
	uint32 found = 0u;
	for (uint32 at = Text.Find(Part); at != FStringView::NotFound; at = Text.Find(Part))
	{
		Text = Text.RightChop(at + Part.Len());
		++found;
	}
	return found;
}

// Count records at Root, each with a 100 KiB value of its own (stored as a file of its own), written in
// order with time between them, so the oldest is the least recently used. Their keys, in that order.
std::vector<hash::SContentHash> FillDdc (const std::filesystem::path& Root, uint32 Count)
{
	assets::CDerivedDataCache ddc;
	FString error;
	EXPECT_TRUE(ddc.Open(Root, &error)) << error.CStr();
	std::vector<hash::SContentHash> keys;
	for (uint32 i = 0u; i < Count; ++i)
	{
		assets::SDdcRecord record;
		record.Builder = "Test";
		record.Version = assets::SGuid {
			{ 0x9f, 0xc0, 0xd4, 0x01, 0x0b, 0xbf, 0x48, 0xb4, 0x99, 0x40, 0x72, 0xe7, 0x2b, 0x86, 0x55, 0xab }
		};
		assets::SDdcValue& value = record.Values.emplace_back();
		value.Name = "V";
		value.Bytes = NoiseBytes(100u * 1024u, i);
		keys.push_back(ScratchKey(i));
		EXPECT_TRUE(ddc.PutRecord("Test", keys.back(), record, &error)) << error.CStr();
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	return keys;
}

// A newguid GUID: 32 lowercase hex digits that parse, version 4 with the RFC variant.
void ExpectFreshGuid (FStringView Text)
{
	EXPECT_EQ(Text.Len(), assets::SGuid::TextLength) << FString(Text).CStr();
	EXPECT_TRUE(IsLowerHex(Text)) << FString(Text).CStr();
	const std::optional<assets::SGuid> guid = assets::SGuid::Parse(Text);
	ASSERT_TRUE(guid.has_value()) << FString(Text).CStr();
	EXPECT_EQ(guid->GetVersion(), 4u);
	EXPECT_TRUE(guid->HasRfcVariant());
	EXPECT_FALSE(guid->HasNumericText());
}


class AssetToolTest : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
#if FRT_BUILD_RELEASE
		GTEST_SKIP() << "Release builds no AssetTool";
#else
		Exe = GetAssetToolPath();
		ASSERT_TRUE(std::filesystem::exists(Exe)) << FString::FromPath(Exe).CStr();

		Dir = std::filesystem::temp_directory_path()
			/ FString::Format("FRT Ассети 资产 {}", platform::GetCurrentProcessId()).ToPath();
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
		ProjectDir = Dir / FStringView("Гра 游戏").ToPath();
		ASSERT_TRUE(std::filesystem::create_directories(ProjectDir, ec)) << FString::FromUtf8Lossy(ec.message()).CStr();
		ProjectFile = ProjectDir / "AssetToolTest.frtproject";
		// The engine by its directory: the scratch project is not inside it.
		ASSERT_TRUE(platform::WriteFileText(
			ProjectFile,
			FString::Format("[Project]\nName=AssetToolTest\nEngine={}\n", FString::FromPath(paths::GetEngineDir()))));
		// Up to date with the engine's migrations, as a committed project is: the MIG001 gate lets its writing verbs run.
		test::meta::WriteCurrentMigrations(ProjectDir);

		// Nothing AssetTool or the hosts write per user lands in the user's own directory, and the ddc verbs
		// find the machine's store in a scratch directory (whatever FRT_DDC_DIR a verify run set).
		PreviousUserDataDir = platform::GetEnvironmentPath("FRT_USER_DATA_DIR");
		ASSERT_TRUE(platform::SetEnvironmentPath("FRT_USER_DATA_DIR", Dir / "UserData"));
		PreviousDdcDir = platform::GetEnvironmentPath("FRT_DDC_DIR");
		DdcDir = Dir / FStringView("Кеш DDC").ToPath();
		ASSERT_TRUE(platform::SetEnvironmentPath("FRT_DDC_DIR", DdcDir));
#endif
	}

	virtual void TearDown () override
	{
		if (bPathChanged)
		{
			platform::SetEnvironmentPath("PATH", PreviousPath);
		}
		if (!Dir.empty())
		{
			platform::SetEnvironmentPath("FRT_USER_DATA_DIR", PreviousUserDataDir);
			platform::SetEnvironmentPath("FRT_DDC_DIR", PreviousDdcDir);
			std::error_code ec;
			std::filesystem::remove_all(Dir, ec);
		}
	}

	// An engine checkout of its own in the scratch directory, for --engine runs, which lock the engine
	// AssetTool belongs to and must not lock this checkout: an Engine.frtengine with a copy of AssetTool
	// and Core's DLL in Binaries/Win64. Core finds its engine from where it is loaded (EnginePaths.h). The
	// other libraries Core loads stay where they are, found through PATH, which TearDown puts back.
	// Returns the copy of AssetTool; Engine is the checkout's directory.
	std::filesystem::path MakeScratchEngine (const std::filesystem::path& Engine)
	{
		const std::filesystem::path binaries = Engine / "Binaries" / "Win64";
		std::error_code ec;
		EXPECT_TRUE(std::filesystem::create_directories(binaries, ec)) << FString::FromUtf8Lossy(ec.message()).CStr();
		EXPECT_TRUE(
			platform::WriteFileText(Engine / project::EngineFileName.ToPath(), "[Engine]\nName=AssetToolTestEngine\n"));
		test::meta::WriteCurrentMigrations(Engine);
		const std::filesystem::path core = ("Core" + GetConfigurationSuffix() + ".dll").ToPath();
		for (const std::filesystem::path& file : { Exe.filename(), core })
		{
			std::filesystem::copy_file(Exe.parent_path() / file, binaries / file, ec);
			EXPECT_FALSE(ec) << FString::FromPath(file).CStr() << ": " << FString::FromUtf8Lossy(ec.message()).CStr();
		}

		if (!bPathChanged)
		{
			PreviousPath = platform::GetEnvironmentPath("PATH");
			bPathChanged = true;
		}
		EXPECT_TRUE(platform::SetEnvironmentPath(
			"PATH", (FString::FromPath(Exe.parent_path()) + ";" + FString::FromPath(PreviousPath)).ToPath()));
		return binaries / Exe.filename();
	}

	// AssetTool with Arguments, in WorkingDir (default: the scratch directory, which holds no project).
	test::SProcessResult Run (const std::vector<FString>& Arguments, const std::filesystem::path& WorkingDir = {}) const
	{
		return test::RunProcess(Exe, Arguments, WorkingDir.empty() ? Dir : WorkingDir);
	}

	[[nodiscard]] FString ProjectArgument () const { return "-Project=" + FString::FromPath(ProjectFile); }

	std::filesystem::path Exe;
	std::filesystem::path Dir;
	std::filesystem::path ProjectDir;
	std::filesystem::path ProjectFile;
	std::filesystem::path PreviousUserDataDir;
	std::filesystem::path DdcDir;
	std::filesystem::path PreviousDdcDir;
	std::filesystem::path PreviousPath;
	bool bPathChanged = false;
};
}


TEST_F(AssetToolTest, HelpListsEveryVerb)
{
	const test::SProcessResult help = Run({ "help" });
	ASSERT_EQ(help.ExitCode, 0) << help.Errors.CStr();
	EXPECT_TRUE(help.Output.Contains("help [verb]:")) << help.Output.CStr();
	EXPECT_TRUE(help.Output.Contains("newguid [n]:")) << help.Output.CStr();
	EXPECT_TRUE(help.Output.Contains("lock:")) << help.Output.CStr();
	EXPECT_TRUE(help.Output.Contains("ddc stats|gc [--max-gb=<n>]|verify [--ddc=<dir>]:")) << help.Output.CStr();
	EXPECT_TRUE(help.Output.Contains(
		"Exit codes: 0 success, 1 problems found, 2 usage error, 3 internal error or crash, 4 the mount"))
		<< help.Output.CStr();
	EXPECT_EQ(Run({ "--help" }).Output, help.Output);

	// --json: one object per verb, in table order, with stable fields.
	const test::SProcessResult json = Run({ "help", "--json" });
	ASSERT_EQ(json.ExitCode, 0) << json.Errors.CStr();
	const std::vector<FStringView> lines = SplitLines(json.Output);
	ASSERT_EQ(lines.size(), 33u) << json.Output.CStr();
	EXPECT_TRUE(lines[0].StartsWith("{\"verb\":\"help\",\"usage\":\"help [verb]: ")) << json.Output.CStr();
	EXPECT_TRUE(lines[0].EndsWith("\",\"writes\":false}")) << json.Output.CStr();
	EXPECT_TRUE(lines[1].StartsWith("{\"verb\":\"newguid\",\"usage\":\"newguid [n]: ")) << json.Output.CStr();
	EXPECT_TRUE(lines[2].StartsWith("{\"verb\":\"lock\",")) << json.Output.CStr();
	EXPECT_TRUE(lines[2].EndsWith("\",\"writes\":true}")) << json.Output.CStr();
	EXPECT_TRUE(lines[3].StartsWith("{\"verb\":\"ddc\",")) << json.Output.CStr();
	EXPECT_TRUE(lines[3].EndsWith("\",\"writes\":false}")) << json.Output.CStr();
	// The registry's verbs: only scan writes.
	constexpr FStringLiteral RegistryVerbs[] = {
		"scan", "status", "query", "refs", "referencers", "explain", "list-rules", "dump"
	};
	for (uint32 i = 0u; i < std::size(RegistryVerbs); ++i)
	{
		EXPECT_TRUE(lines[4u + i].StartsWith("{\"verb\":\"" + FString(RegistryVerbs[i]) + "\",")) << json.Output.CStr();
		EXPECT_EQ(lines[4u + i].EndsWith("\"writes\":true}"), i == 0u) << json.Output.CStr();
	}
	// The meta verbs (M4): every one takes the writer lock unless read-only.
	constexpr FStringLiteral MetaVerbs[] = { "validate", "fix", "new-meta", "migrate", "resave" };
	for (uint32 i = 0u; i < std::size(MetaVerbs); ++i)
	{
		EXPECT_TRUE(lines[12u + i].StartsWith("{\"verb\":\"" + FString(MetaVerbs[i]) + "\",")) << json.Output.CStr();
		EXPECT_TRUE(lines[12u + i].EndsWith("\"writes\":true}")) << json.Output.CStr();
	}
	// The type verbs (M5) write no mount's files: no writer lock.
	constexpr FStringLiteral TypeVerbs[] = { "types", "schemas", "schema-lock" };
	for (uint32 i = 0u; i < std::size(TypeVerbs); ++i)
	{
		EXPECT_TRUE(lines[17u + i].StartsWith("{\"verb\":\"" + FString(TypeVerbs[i]) + "\",")) << json.Output.CStr();
		EXPECT_TRUE(lines[17u + i].EndsWith("\"writes\":false}")) << json.Output.CStr();
	}

	// The verbs about files take the writer lock.
	constexpr FStringLiteral fileVerbs[] = { "move", "duplicate", "delete" };
	for (uint32 i = 0u; i < std::size(fileVerbs); ++i)
	{
		EXPECT_TRUE(lines[24u + i].StartsWith("{\"verb\":\"" + FString(fileVerbs[i]) + "\",")) << json.Output.CStr();
		EXPECT_TRUE(lines[24u + i].EndsWith("\"writes\":true}")) << json.Output.CStr();
	}

	// The source scanner writes source files, which are no mount's: no writer lock either.
	EXPECT_TRUE(lines[32].StartsWith("{\"verb\":\"scan-code\",\"usage\":\"scan-code [--fix] [--dry-run]: "))
		<< json.Output.CStr();
	EXPECT_TRUE(lines[32].EndsWith("\"writes\":false}")) << json.Output.CStr();
	// The verbs that change what refers to what take the writer lock.
	constexpr FStringLiteral referenceVerbs[] = {
		"replace", "consolidate", "fix-hints", "fix-references", "prune-aliases"
	};
	for (uint32 i = 0u; i < std::size(referenceVerbs); ++i)
	{
		EXPECT_TRUE(lines[27u + i].StartsWith("{\"verb\":\"" + FString(referenceVerbs[i]) + "\","))
			<< json.Output.CStr();
		EXPECT_TRUE(lines[27u + i].EndsWith("\"writes\":true}")) << json.Output.CStr();
	}

	const test::SProcessResult one = Run({ "help", "NewGuid" });
	ASSERT_EQ(one.ExitCode, 0) << one.Errors.CStr();
	EXPECT_EQ(SplitLines(one.Output).size(), 1u) << one.Output.CStr();
	EXPECT_TRUE(one.Output.Contains("newguid [n]:")) << one.Output.CStr();

	// M7 (decisions 17-19): migrate's row names its options, --material-uses among them, and resave's has no --references.
	const test::SProcessResult migrate = Run({ "help", "migrate" });
	ASSERT_EQ(migrate.ExitCode, 0) << migrate.Errors.CStr();
	EXPECT_TRUE(migrate.Output.Contains("migrate <step>|--all [--dry-run]: ")) << migrate.Output.CStr();
	EXPECT_TRUE(migrate.Output.Contains("--material-uses=<file>[,<file>...] names the material-use recordings"))
		<< migrate.Output.CStr();
	const test::SProcessResult resave = Run({ "help", "resave" });
	ASSERT_EQ(resave.ExitCode, 0) << resave.Errors.CStr();
	EXPECT_FALSE(resave.Output.Contains("--references")) << resave.Output.CStr();

	// M8 (decision 30): size's row names --ddc, the DDC half of the size model.
	const test::SProcessResult size = Run({ "help", "size" });
	ASSERT_EQ(size.ExitCode, 0) << size.Errors.CStr();
	EXPECT_TRUE(size.Output.Contains("size [--target=<T>] [--top=N]: ")) << size.Output.CStr();
	EXPECT_TRUE(size.Output.Contains("size --ddc: per asset type, the DDC values the mount's BuildState points at"))
		<< size.Output.CStr();
}

TEST_F(AssetToolTest, NewGuidPrintsFreshGuidsAsMetaTextAndCppInitializers)
{
	const test::SProcessResult text = Run({ "newguid" });
	ASSERT_EQ(text.ExitCode, 0) << text.Errors.CStr();
	const std::vector<FStringView> lines = SplitLines(text.Output);
	ASSERT_EQ(lines.size(), 1u) << text.Output.CStr();
	const SStringSplit guidAndInitializer = lines[0].SplitFirst(FStringView("  "));
	ASSERT_TRUE(guidAndInitializer) << text.Output.CStr();
	ExpectFreshGuid(guidAndInitializer.Left);
	EXPECT_EQ(ParseInitializer(guidAndInitializer.Right), assets::SGuid::Parse(guidAndInitializer.Left))
		<< text.Output.CStr();

	// --json, the -Run= spelling, any case: {"guid":"<32 hex>","cpp":"SGuid { { ... } }"} per line, all different.
	const test::SProcessResult json = Run({ "-Run=NewGuid", "5", "--json" });
	ASSERT_EQ(json.ExitCode, 0) << json.Errors.CStr();
	const std::vector<FStringView> objects = SplitLines(json.Output);
	ASSERT_EQ(objects.size(), 5u) << json.Output.CStr();
	std::set<FString> seen;
	for (const FStringView object : objects)
	{
		constexpr FStringLiteral Start = "{\"guid\":\"";
		constexpr FStringLiteral Middle = "\",\"cpp\":\"";
		constexpr FStringLiteral End = "\"}";
		ASSERT_TRUE(object.StartsWith(Start) && object.EndsWith(End)) << FString(object).CStr();
		const FStringView guid = object.Mid(Start.Len(), assets::SGuid::TextLength);
		ExpectFreshGuid(guid);
		const FStringView rest = object.RightChop(Start.Len() + assets::SGuid::TextLength);
		ASSERT_TRUE(rest.StartsWith(Middle)) << FString(object).CStr();
		const FStringView initializer = rest.Mid(Middle.Len(), rest.Len() - Middle.Len() - End.Len());
		EXPECT_EQ(ParseInitializer(initializer), assets::SGuid::Parse(guid)) << FString(object).CStr();
		EXPECT_TRUE(seen.insert(FString(guid)).second) << "twice: " << FString(guid).CStr();
	}
	EXPECT_TRUE(json.Errors.IsEmpty()) << json.Errors.CStr();
}

// A project that names no game module ([Game] Module) is no news to any verb: AssetTool's start-up warns only about a
// module that is built and does not load (GameModuleTest), never on stderr of a verb that checks nothing.
TEST_F(AssetToolTest, AProjectThatNamesNoGameModuleRunsWithoutAWarning)
{
	const test::SProcessResult result = Run({ "newguid", ProjectArgument() });
	ASSERT_EQ(result.ExitCode, 0) << result.Errors.CStr();
	EXPECT_EQ(SplitLines(result.Output).size(), 1u) << result.Output.CStr();
	EXPECT_TRUE(result.Errors.IsEmpty()) << result.Errors.CStr();
}

TEST_F(AssetToolTest, UsageErrorsExitWithTwo)
{
	const test::SProcessResult noVerb = Run({});
	EXPECT_EQ(noVerb.ExitCode, 2);
	EXPECT_TRUE(noVerb.Errors.Contains("No verb")) << noVerb.Errors.CStr();
	EXPECT_TRUE(noVerb.Output.IsEmpty()) << noVerb.Output.CStr();

	const test::SProcessResult unknown = Run({ "frobnicate" });
	EXPECT_EQ(unknown.ExitCode, 2);
	EXPECT_TRUE(unknown.Errors.Contains("No verb 'frobnicate'")) << unknown.Errors.CStr();

	// With --json the error is an object on stdout too, for a script that reads only that.
	const test::SProcessResult unknownJson = Run({ "frobnicate", "--json" });
	EXPECT_EQ(unknownJson.ExitCode, 2);
	EXPECT_TRUE(unknownJson.Output.StartsWith("{\"error\":\"No verb 'frobnicate'")) << unknownJson.Output.CStr();
	EXPECT_TRUE(unknownJson.Output.Contains("\"exitCode\":2}")) << unknownJson.Output.CStr();

	const std::vector<std::vector<FString>> badArguments = {
		{ "newguid", "abc" }, { "newguid", "0" }, { "newguid", "10001" }, { "newguid", "1", "2" }, { "help", "nosuch" },
		{ "help", "a", "b" }, { ProjectArgument(), "lock", "extra" },
		{ "ddc" }, { "ddc", "frob" }, { "ddc", "stats", "extra" }, { "ddc", "stats", "--max-gb=1" },
		{ "ddc", "gc", "--max-gb=abc" }, { "ddc", "gc", "--max-gb=-1" }, { "ddc", "verify", "--ddc=" },
		{ "ddc", "stats", "--max-size=1" },
		// Options nobody reads: a typo, a negative number, a host option in the wrong form.
		{ "newguid", "--jsno" }, { "--cii", ProjectArgument(), "lock" }, { "newguid", "-3" }, { "newguid", "--json=1" },
		{ "-Run", "newguid" }, { "newguid", "-Assets:ReadOnly" }, { "help", "-" },
		// resave --references is gone (M7 decision 17); migrate's options are its own.
		{ ProjectArgument(), "resave", "--references" },
		{ ProjectArgument(), "migrate", "--all", "--material-uses" },
		{ ProjectArgument(), "migrate", "--all", "--references" },
		// size --ddc (M8) takes no --target or --top: the DDC half is the BuildState's, whatever target built it.
		{ ProjectArgument(), "size", "--ddc", "--top=2" },
		{ ProjectArgument(), "size", "--ddc", "--target=Win64-D3D12" },
		// The verbs that change references: how many assets, whose options, and none in a run that writes nothing.
		{ ProjectArgument(), "replace", "/Project/A.png" },
		{ ProjectArgument(), "consolidate", "/Project/A.png", "/Project/B.png", "/Project/C.png" },
		{ ProjectArgument(), "consolidate", "/Project/A.png", "/Project/B.png", "--skip-unwritable" },
		{ ProjectArgument(), "fix-references", "/Project/Немає.frt" },
		{ ProjectArgument(), "prune-aliases", "/Project/Немає.frt" },
		{ ProjectArgument(), "-Assets:ReadOnly=1", "fix-hints", "--dry-run" },
	};
	for (const std::vector<FString>& arguments : badArguments)
	{
		const test::SProcessResult result = Run(arguments);
		EXPECT_EQ(result.ExitCode, 2) << arguments.back().CStr() << ": " << result.Errors.CStr();
		EXPECT_FALSE(result.Errors.IsEmpty()) << arguments.back().CStr();
		EXPECT_TRUE(result.Output.IsEmpty()) << arguments.back().CStr() << ": " << result.Output.CStr();
	}

	const test::SProcessResult negative = Run({ "newguid", "-3", "--json" });
	EXPECT_EQ(negative.ExitCode, 2);
	EXPECT_TRUE(negative.Errors.Contains("newguid: no option '-3'")) << negative.Errors.CStr();
	EXPECT_TRUE(negative.Output.StartsWith("{\"error\":\"newguid: no option '-3'")) << negative.Output.CStr();

	// A verb that writes needs a mount: no project here, no --engine.
	const test::SProcessResult noProject = Run({ "lock" });
	EXPECT_EQ(noProject.ExitCode, 2);
	EXPECT_TRUE(noProject.Errors.Contains("no project")) << noProject.Errors.CStr();

	// A project that is not there; --engine together with a project, in each way of naming one.
	const test::SProcessResult missing = Run({ "-Project=" + FString::FromPath(Dir / "Немає.frtproject"), "newguid" });
	EXPECT_EQ(missing.ExitCode, 2);
	EXPECT_TRUE(missing.Errors.Contains("Немає.frtproject")) << missing.Errors.CStr();
	for (const FString& project : {
		ProjectArgument(), "--project=" + FString::FromPath(ProjectFile), FString::FromPath(ProjectFile),
		FString("-Project=")
	})
	{
		const test::SProcessResult both = Run({ "--engine", project, "newguid" });
		EXPECT_EQ(both.ExitCode, 2) << project.CStr();
		EXPECT_TRUE(both.Errors.Contains("--engine acts on /Engine without a project"))
			<< project.CStr() << ": " << both.Errors.CStr();
	}

	// Verbs that write nothing need no project.
	EXPECT_EQ(Run({ "newguid" }).ExitCode, 0);
	EXPECT_EQ(Run({ "--engine", "newguid" }).ExitCode, 0);
}

// <verb> --help says what the verb does, and does not run it.
TEST_F(AssetToolTest, HelpWithAVerbDoesNotRunIt)
{
	const test::SProcessResult help = Run({ "newguid", "--help" });
	ASSERT_EQ(help.ExitCode, 0) << help.Errors.CStr();
	EXPECT_EQ(help.Output, Run({ "help", "newguid" }).Output);
	EXPECT_EQ(SplitLines(help.Output).size(), 1u) << help.Output.CStr();

	// lock --help takes no lock, so it needs no project.
	const test::SProcessResult lock = Run({ "-Run=lock", "-?" });
	EXPECT_EQ(lock.ExitCode, 0) << lock.Errors.CStr();
	EXPECT_TRUE(lock.Output.Contains("lock:")) << lock.Output.CStr();
}

// help and newguid work wherever they are run: a project in the working directory that cannot be used - its
// file does not load, its engine is not there, it is another engine's - is passed over with a warning on stderr.
// A run that writes, or that names the project, still fails on it.
TEST_F(AssetToolTest, AVerbThatWritesNothingRunsBesideAProjectItCannotUse)
{
	std::error_code ec;
	const std::filesystem::path otherEngine = Dir / FStringView("Інший рушій").ToPath();
	ASSERT_TRUE(std::filesystem::create_directories(otherEngine, ec));
	ASSERT_TRUE(
		platform::WriteFileText(otherEngine / project::EngineFileName.ToPath(), "[Engine]\nName=OtherEngine\n"));

	struct SCase
	{
		FStringView Directory;
		FString Descriptor;
		FStringView Why;   // in the warning
	};
	const SCase cases[] = {
		{ "Без рушія", "[Project]\nName=NoEngine\nEngine=C:\\NoSuchEngine\n", "no engine 'C:\\NoSuchEngine'" },
		{
			"Без імені", "[Project]\nEngine=" + FString::FromPath(paths::GetEngineDir()) + "\n", "has no [Project] Name"
		},
		{
			"Чужий рушій", "[Project]\nName=OtherEngine\nEngine=" + FString::FromPath(otherEngine) + "\n",
			"uses the engine in"
		},
	};
	for (const SCase& testCase : cases)
	{
		SCOPED_TRACE(FString(testCase.Directory).CStr());
		const std::filesystem::path dir = Dir / testCase.Directory.ToPath();
		ASSERT_TRUE(std::filesystem::create_directories(dir, ec));
		const std::filesystem::path file = dir / "Other.frtproject";
		ASSERT_TRUE(platform::WriteFileText(file, testCase.Descriptor));

		const test::SProcessResult help = Run({ "help" }, dir);
		EXPECT_EQ(help.ExitCode, 0) << help.Errors.CStr();
		EXPECT_TRUE(help.Output.Contains("newguid [n]:")) << help.Output.CStr();
		EXPECT_TRUE(help.Errors.StartsWith(
			"warning: the working directory's project cannot be used, so help runs without one: "))
			<< help.Errors.CStr();
		EXPECT_TRUE(help.Errors.Contains(testCase.Why)) << help.Errors.CStr();

		// The warning stays on stderr: --json stdout is the GUIDs alone.
		const test::SProcessResult guids = Run({ "newguid", "2", "--json" }, dir);
		EXPECT_EQ(guids.ExitCode, 0) << guids.Errors.CStr();
		EXPECT_EQ(SplitLines(guids.Output).size(), 2u) << guids.Output.CStr();
		EXPECT_TRUE(guids.Errors.StartsWith("warning: ")) << guids.Errors.CStr();

		// It is needed: the verb writes, or the project was named.
		const test::SProcessResult lock = Run({ "lock" }, dir);
		EXPECT_EQ(lock.ExitCode, 2) << lock.Errors.CStr();
		EXPECT_FALSE(lock.Errors.Contains("warning")) << lock.Errors.CStr();
		EXPECT_EQ(Run({ "-Project=" + FString::FromPath(file), "newguid" }).ExitCode, 2);
		EXPECT_EQ(Run({ FString::FromPath(file), "newguid" }).ExitCode, 2);
	}
}

// The writer lock cannot be taken for a reason that is no other owner - here Local is a file, so Local/Assets
// cannot be made: an internal error, exit code 3, with the reason, and no owner in the JSON object.
TEST_F(AssetToolTest, AFailureToTakeTheLockIsAnInternalError)
{
	ASSERT_TRUE(platform::WriteFileText(ProjectDir / "Local", "not a directory"));

	const test::SProcessResult text = Run({ ProjectArgument(), "lock" });
	EXPECT_EQ(text.ExitCode, 3) << text.Errors.CStr();
	EXPECT_TRUE(text.Errors.StartsWith("lock: cannot take the writer lock of /Project: ")) << text.Errors.CStr();
	EXPECT_TRUE(text.Output.IsEmpty()) << text.Output.CStr();

	const test::SProcessResult json = Run({ ProjectArgument(), "lock", "--json" });
	EXPECT_EQ(json.ExitCode, 3) << json.Errors.CStr();
	const std::vector<FStringView> lines = SplitLines(json.Output);
	ASSERT_EQ(lines.size(), 1u) << json.Output.CStr();
	EXPECT_TRUE(lines[0].StartsWith("{\"error\":\"lock: cannot take the writer lock of /Project: "))
		<< json.Output.CStr();
	EXPECT_TRUE(lines[0].EndsWith(",\"exitCode\":3}")) << json.Output.CStr();
	EXPECT_FALSE(lines[0].Contains("\"owner\"")) << json.Output.CStr();

	// A run that does not write never asks for the lock.
	EXPECT_EQ(Run({ ProjectArgument(), "newguid" }).ExitCode, 0);
}

// --engine: the run acts on /Engine as its owner, with the engine's own Local/Assets/Owner.lock - of the
// engine this AssetTool belongs to, here a scratch checkout - and is refused while another process owns it,
// with the design's message naming /Engine. A project in the working directory makes no difference.
TEST_F(AssetToolTest, TheEnginesOwnerTakesTheEnginesLock)
{
	const std::filesystem::path engine = Dir / FStringView("Рушій 引擎").ToPath();
	const std::filesystem::path engineTool = MakeScratchEngine(engine);
	ASSERT_FALSE(HasFailure());
	const std::filesystem::path lockFile = assets::GetOwnerLockPath(engine);

	const test::SProcessResult locked =
		test::RunProcess(engineTool, std::vector<FString> { "--engine", "lock", "--json" }, ProjectDir);
	ASSERT_EQ(locked.ExitCode, 0) << locked.Errors.CStr();
	const std::vector<FStringView> lines = SplitLines(locked.Output);
	ASSERT_EQ(lines.size(), 2u) << locked.Output.CStr();
	EXPECT_TRUE(lines[0].StartsWith("{\"locked\":\"/Engine\",\"lockFile\":\"")) << locked.Output.CStr();
	EXPECT_TRUE(lines[0].Contains(FStringView("Рушій 引擎\\\\Local\\\\Assets\\\\Owner.lock\"")))
		<< locked.Output.CStr();
	EXPECT_EQ(lines[1], "{\"unlocked\":\"/Engine\"}");
	EXPECT_FALSE(std::filesystem::exists(lockFile));

	FString error;
	const std::optional<platform::CExclusiveFileLock> owned = assets::TryTakeOwnerLock(engine, nullptr, &error);
	ASSERT_TRUE(owned.has_value()) << error.CStr();
	const FString owner = assets::GetThisProcessAsOwner().Describe();

	const test::SProcessResult refused =
		test::RunProcess(engineTool, std::vector<FString> { "--engine", "lock" }, ProjectDir);
	EXPECT_EQ(refused.ExitCode, 4) << refused.Errors.CStr();
	EXPECT_TRUE(HasLineThatEndsWith(refused.Errors, owner + " owns /Engine: close it")) << refused.Errors.CStr();

	const test::SProcessResult refusedJson =
		test::RunProcess(engineTool, std::vector<FString> { "--engine", "lock", "--json" });
	EXPECT_EQ(refusedJson.ExitCode, 4) << refusedJson.Errors.CStr();
	EXPECT_TRUE(refusedJson.Output.Contains("\"exitCode\":4,\"owner\":\"" + owner + "\",\"mount\":\"/Engine\"}"))
		<< refusedJson.Output.CStr();

	// A project's lock is another one: free. (This checkout's AssetTool: the project names this engine.)
	EXPECT_EQ(Run({ ProjectArgument(), "lock" }).ExitCode, 0);
}

// The design's message and code for a second writer: this test process owns the project, AssetTool's
// lock verb (which writes, as far as the lock is concerned) is refused and names it. Read-only runs
// never get that far, and verbs that write nothing never ask.
TEST_F(AssetToolTest, AWritingRunExitsWithFourWhileAnotherProcessOwnsTheProject)
{
	FString error;
	const std::optional<platform::CExclusiveFileLock> owned = assets::TryTakeOwnerLock(ProjectDir, nullptr, &error);
	ASSERT_TRUE(owned.has_value()) << error.CStr();
	const FString owner = assets::GetThisProcessAsOwner().Describe();

	const test::SProcessResult refused = Run({ ProjectArgument(), "lock" });
	EXPECT_EQ(refused.ExitCode, 4) << refused.Errors.CStr();
	EXPECT_TRUE(HasLineThatEndsWith(refused.Errors, owner + " owns /Project: close it")) << refused.Errors.CStr();
	EXPECT_TRUE(refused.Output.IsEmpty()) << refused.Output.CStr();

	const test::SProcessResult refusedJson = Run({ ProjectArgument(), "lock", "--json" });
	EXPECT_EQ(refusedJson.ExitCode, 4);
	const std::vector<FStringView> lines = SplitLines(refusedJson.Output);
	ASSERT_EQ(lines.size(), 1u) << refusedJson.Output.CStr();
	EXPECT_TRUE(lines[0].StartsWith("{\"error\":\"")) << refusedJson.Output.CStr();
	EXPECT_TRUE(lines[0].Contains("\"exitCode\":4,\"owner\":\"" + owner + "\",\"mount\":\"/Project\"}"))
		<< refusedJson.Output.CStr();

	// Read-only by request: no lock, so no 4 (lock itself has nothing to do then).
	const test::SProcessResult ci = Run({ ProjectArgument(), "lock", "--ci" });
	EXPECT_EQ(ci.ExitCode, 2) << ci.Errors.CStr();
	EXPECT_TRUE(ci.Errors.Contains("read-only")) << ci.Errors.CStr();
	EXPECT_EQ(Run({ ProjectArgument(), "lock", "-Assets:ReadOnly=1" }).ExitCode, 2);

	// newguid writes nothing: it runs beside the owner.
	EXPECT_EQ(Run({ ProjectArgument(), "newguid" }).ExitCode, 0);
}

// lock holds the project until its input ends: a second writer (AssetTool again) is refused meanwhile and
// names it, and once it let go the next one runs. The project is found from the working directory.
TEST_F(AssetToolTest, LockKeepsOtherWritersOutUntilItsInputEnds)
{
	test::CTestProcess holder;
	const FString arguments[] = { FString("lock") };
	FString startError;
	ASSERT_TRUE(holder.Start(Exe, arguments, true, ProjectDir, &startError)) << startError.CStr();
	ASSERT_TRUE(test::WaitUntil([&] { return holder.ReadOutput().Contains("is locked"); }))
		<< "out: " << holder.ReadOutput().CStr() << " err: " << holder.ReadErrors().CStr();
	EXPECT_TRUE(holder.ReadOutput().StartsWith("/Project is locked by this process")) << holder.ReadOutput().CStr();
	EXPECT_TRUE(std::filesystem::exists(assets::GetOwnerLockPath(ProjectDir)));

	const test::SProcessResult refused = Run({ "lock" }, ProjectDir);
	EXPECT_EQ(refused.ExitCode, 4) << refused.Errors.CStr();
	EXPECT_TRUE(refused.Errors.Contains(FString::Format(", pid {}, started ", holder.GetProcessId())))
		<< refused.Errors.CStr();
	EXPECT_TRUE(refused.Errors.Contains("AssetTool")) << refused.Errors.CStr();
	EXPECT_TRUE(holder.IsRunning());

	holder.CloseInput();
	EXPECT_EQ(holder.Wait(), 0) << holder.ReadErrors().CStr();
	EXPECT_TRUE(holder.ReadOutput().Contains("/Project is unlocked")) << holder.ReadOutput().CStr();
	EXPECT_FALSE(std::filesystem::exists(assets::GetOwnerLockPath(ProjectDir)));

	// Its input ends at once: it locks and lets go.
	const test::SProcessResult next = Run({ "lock", "--json" }, ProjectDir);
	EXPECT_EQ(next.ExitCode, 0) << next.Errors.CStr();
	const std::vector<FStringView> lines = SplitLines(next.Output);
	ASSERT_EQ(lines.size(), 2u) << next.Output.CStr();
	EXPECT_TRUE(lines[0].StartsWith("{\"locked\":\"/Project\",\"lockFile\":\"")) << next.Output.CStr();
	EXPECT_EQ(lines[1], "{\"unlocked\":\"/Project\"}");
}

// A killed lock holder leaves nothing behind that keeps the next writer out.
TEST_F(AssetToolTest, AKilledLockHolderLeavesTheProjectFree)
{
	test::CTestProcess holder;
	const FString arguments[] = { ProjectArgument(), FString("lock") };
	ASSERT_TRUE(holder.Start(Exe, arguments, true));
	ASSERT_TRUE(test::WaitUntil([&] { return holder.ReadOutput().Contains("is locked"); }))
		<< holder.ReadErrors().CStr();
	holder.Kill();

	const test::SProcessResult next = Run({ ProjectArgument(), "lock" });
	EXPECT_EQ(next.ExitCode, 0) << next.Errors.CStr();
}

// Where there is no store, the ddc verbs say so and succeed - and create none to find that out.
TEST_F(AssetToolTest, DdcVerbsFindNoStoreWhereThereIsNoneAndCreateNone)
{
	constexpr FStringLiteral Actions[] = { "stats", "gc", "verify" };
	for (const FStringLiteral action : Actions)
	{
		SCOPED_TRACE(action.CStr());
		const test::SProcessResult text = Run({ "ddc", FString(action) });
		EXPECT_EQ(text.ExitCode, 0) << text.Errors.CStr();
		EXPECT_TRUE(text.Output.StartsWith("No derived-data cache at " + FString::FromPath(DdcDir) + ": nothing to "))
			<< text.Output.CStr();

		const test::SProcessResult json = Run({ "ddc", FString(action), "--json" });
		EXPECT_EQ(json.ExitCode, 0) << json.Errors.CStr();
		const std::vector<FStringView> lines = SplitLines(json.Output);
		ASSERT_EQ(lines.size(), 1u) << json.Output.CStr();
		EXPECT_TRUE(lines[0].StartsWith("{\"ddc\":\"")) << json.Output.CStr();
		EXPECT_TRUE(lines[0].EndsWith("\",\"exists\":false}")) << json.Output.CStr();
	}
	EXPECT_FALSE(std::filesystem::exists(DdcDir));
}

// ddc stats counts what the store holds, per kind - FRT_DDC_DIR's store, or the one --ddc names - and, like
// every ddc verb, runs beside a process that owns the project: the store needs no writer lock.
TEST_F(AssetToolTest, DdcStatsCountsTheStoreItIsPointedAt)
{
	const std::vector<hash::SContentHash> keys = FillDdc(DdcDir, 2u);
	ASSERT_FALSE(HasFailure());
	assets::CDerivedDataCache ddc;
	ASSERT_TRUE(ddc.Open(DdcDir));
	const assets::SDdcStats stats = ddc.GetStats();
	ddc.Close();

	FString error;
	const std::optional<platform::CExclusiveFileLock> owned = assets::TryTakeOwnerLock(ProjectDir, nullptr, &error);
	ASSERT_TRUE(owned.has_value()) << error.CStr();

	const test::SProcessResult json = Run({ ProjectArgument(), "ddc", "stats", "--json" });
	ASSERT_EQ(json.ExitCode, 0) << json.Errors.CStr();
	const std::vector<FStringView> lines = SplitLines(json.Output);
	ASSERT_EQ(lines.size(), 1u) << json.Output.CStr();
	EXPECT_TRUE(lines[0].Contains("\"exists\":true")) << json.Output.CStr();
	EXPECT_EQ(JsonUInt(lines[0], "recordFiles"), 2u) << json.Output.CStr();
	EXPECT_EQ(JsonUInt(lines[0], "valueFiles"), 2u) << json.Output.CStr();
	EXPECT_EQ(JsonUInt(lines[0], "recordBytes"), stats.Records.Bytes) << json.Output.CStr();
	EXPECT_EQ(JsonUInt(lines[0], "valueBytes"), stats.Values.Bytes) << json.Output.CStr();
	EXPECT_EQ(JsonUInt(lines[0], "contentBytes"), stats.GetContentBytes()) << json.Output.CStr();
	EXPECT_EQ(JsonUInt(lines[0], "manifestFiles"), 0u) << json.Output.CStr();

	const test::SProcessResult text = Run({ "ddc", "stats" });
	ASSERT_EQ(text.ExitCode, 0) << text.Errors.CStr();
	const std::vector<FStringView> textLines = SplitLines(text.Output);
	ASSERT_FALSE(textLines.empty());
	EXPECT_EQ(textLines[0], "Derived-data cache: " + FString::FromPath(DdcDir));
	EXPECT_TRUE(text.Output.Contains(FString::Format("  {:<12} {:>8} file(s)", "records", 2))) << text.Output.CStr();

	// --ddc wins over FRT_DDC_DIR.
	const std::filesystem::path other = Dir / FStringView("Інший кеш").ToPath();
	const test::SProcessResult elsewhere = Run({ "ddc", "stats", "--json", "--ddc=" + FString::FromPath(other) });
	EXPECT_EQ(elsewhere.ExitCode, 0) << elsewhere.Errors.CStr();
	EXPECT_TRUE(elsewhere.Output.Contains("\"exists\":false")) << elsewhere.Output.CStr();
	FillDdc(other, 1u);
	const test::SProcessResult filled = Run({ "ddc", "stats", "--json", "--ddc=" + FString::FromPath(other) });
	EXPECT_EQ(JsonUInt(filled.Output, "recordFiles"), 1u) << filled.Output.CStr();

	// The root it prints has one separator style and no detour, however --ddc spelled it.
	const FString spelled = FString::FromPath(other).Replace("\\", "/") + "/../" + FString::FromPath(other.filename());
	const test::SProcessResult normalized = Run({ "ddc", "stats", "--json", "--ddc=" + spelled });
	EXPECT_EQ(JsonUInt(normalized.Output, "recordFiles"), 1u) << normalized.Output.CStr();
	EXPECT_TRUE(normalized.Output.Contains("{\"ddc\":\"" + FString::FromPath(other).Replace("\\", "\\\\") + "\""))
		<< normalized.Output.CStr();
}

// ddc gc trims the content to the budget, least recently used first, keeping every record the project's
// BuildState names (and its value); with --ci it is a dry run that reports the same and deletes nothing.
// Hermetic towards the checkout (M7 decision 39): gc also keeps the keys of the engine's own BuildState log,
// which an engine-mode build (assets build --engine, cook --engine) writes in this checkout's Local/Assets,
// and which names none of the scratch keys, so the pinned counts expected are the project's plus that log's.
TEST_F(AssetToolTest, DdcGcTrimsToTheBudgetKeepsTheBuildStateAndIsADryRunWithCi)
{
	const std::vector<hash::SContentHash> keys = FillDdc(DdcDir, 3u);
	ASSERT_FALSE(HasFailure());
	const std::optional<std::vector<hash::SContentHash>> engineKeys =
		assets::CBuildStateLog::ReadKeys(assets::GetBuildStatePath(paths::GetEngineDir()));
	const uint64 engineKeyCount = engineKeys ? engineKeys->size() : 0u;
	{
		// The project's BuildState names the oldest record, which LRU order would evict first.
		assets::CBuildStateLog log;
		FString error;
		ASSERT_TRUE(log.Open(assets::GetBuildStatePath(ProjectDir), &error)) << error.CStr();
		assets::SBuildStateEntry entry;
		entry.Step = assets::SBuildStepId { "Asset", "Test", "", "" };
		entry.StaticKey = ScratchKey(100u);
		entry.Key = keys[0];
		ASSERT_TRUE(log.Append(entry, &error)) << error.CStr();
	}
	assets::CDerivedDataCache ddc;
	ASSERT_TRUE(ddc.Open(DdcDir));
	const uint64 before = ddc.GetStats().GetContentBytes();

	// A budget of nothing, read-only: what would go, and nothing goes. The pinned record keeps the content
	// over the budget: a problem, exit 1.
	const test::SProcessResult dry = Run({ ProjectArgument(), "ddc", "gc", "--max-gb=0", "--ci", "--json" });
	EXPECT_EQ(dry.ExitCode, 1) << dry.Errors.CStr();
	EXPECT_TRUE(dry.Output.Contains("\"dryRun\":true")) << dry.Output.CStr();
	EXPECT_EQ(JsonUInt(dry.Output, "recordsEvicted"), 2u) << dry.Output.CStr();
	EXPECT_EQ(JsonUInt(dry.Output, "valuesEvicted"), 2u) << dry.Output.CStr();
	EXPECT_EQ(JsonUInt(dry.Output, "pinnedKeys"), 1u + engineKeyCount) << dry.Output.CStr();
	EXPECT_EQ(JsonUInt(dry.Output, "contentBytesBefore"), before) << dry.Output.CStr();
	EXPECT_TRUE(dry.Output.Contains("\"withinBudget\":false")) << dry.Output.CStr();
	EXPECT_TRUE(dry.Errors.Contains("stays over the budget")) << dry.Errors.CStr();
	EXPECT_EQ(ddc.GetStats().GetContentBytes(), before);
	EXPECT_EQ(Run({ ProjectArgument(), "ddc", "gc", "--max-gb=0", "-Assets:ReadOnly=1" }).ExitCode, 1);
	EXPECT_EQ(ddc.GetStats().GetContentBytes(), before);

	// For real: the same two go; the pinned record and its value stay.
	const test::SProcessResult real = Run({ ProjectArgument(), "ddc", "gc", "--max-gb=0", "--json" });
	EXPECT_EQ(real.ExitCode, 1) << real.Errors.CStr();
	EXPECT_TRUE(real.Output.Contains("\"dryRun\":false")) << real.Output.CStr();
	EXPECT_EQ(JsonUInt(real.Output, "recordsEvicted"), 2u) << real.Output.CStr();
	EXPECT_TRUE(ddc.GetRecord("Test", keys[0]).has_value());
	EXPECT_FALSE(std::filesystem::exists(ddc.GetRecordPath("Test", keys[1])));
	EXPECT_FALSE(std::filesystem::exists(ddc.GetRecordPath("Test", keys[2])));

	// Within the budget: nothing to do, exit 0.
	const test::SProcessResult fits = Run({ ProjectArgument(), "ddc", "gc", "--max-gb=1" });
	EXPECT_EQ(fits.ExitCode, 0) << fits.Errors.CStr();
	EXPECT_TRUE(fits.Output.Contains("evicted 0 record(s)")) << fits.Output.CStr();

	// Without the project (and with no recent projects) its BuildState is not known here: everything goes.
	// The engine's own log, if this checkout has one, names none of the scratch keys.
	const test::SProcessResult all = Run({ "ddc", "gc", "--max-gb=0", "--json" });
	EXPECT_EQ(all.ExitCode, 0) << all.Errors.CStr() << all.Output.CStr();
	EXPECT_EQ(JsonUInt(all.Output, "pinnedKeys"), engineKeyCount) << all.Output.CStr();
	EXPECT_EQ(JsonUInt(all.Output, "buildStateLogs"), engineKeys ? 1u : 0u) << all.Output.CStr();
	EXPECT_EQ(ddc.GetStats().GetContentBytes(), 0u);
}

// The store is machine-wide, so ddc gc keeps what every BuildState log of the machine names, not only the
// mount's: the engine's and those of the user's recent projects (the editor adds each project it opens),
// so an editor open on another project keeps its values. Each log is read once and none is written: a
// recent project without a log gets none, and a foreign file is left as it is (and reported). Run from
// anywhere, even without a project, the same records stay. The note and the JSON count the logs read.
TEST_F(AssetToolTest, DdcGcKeepsWhatEveryBuildStateOfTheMachineNames)
{
	const std::vector<hash::SContentHash> keys = FillDdc(DdcDir, 4u);
	ASSERT_FALSE(HasFailure());
	const auto writeBuildState = [] (const std::filesystem::path& Project, const hash::SContentHash& Key, uint32 Number)
	{
		assets::CBuildStateLog log;
		FString error;
		ASSERT_TRUE(log.Open(assets::GetBuildStatePath(Project), &error)) << error.CStr();
		assets::SBuildStateEntry entry;
		entry.Step = assets::SBuildStepId { FString::Format("Asset{}", Number), "Test", "", "" };
		entry.StaticKey = ScratchKey(100u + Number);
		entry.Key = Key;
		ASSERT_TRUE(log.Append(entry, &error)) << error.CStr();
	};
	std::error_code ec;
	ASSERT_TRUE(std::filesystem::create_directories(Dir / "UserData", ec))
		<< FString::FromUtf8Lossy(ec.message()).CStr();

	// This project's log names the oldest record, another recent project's the next: LRU order would
	// evict both first.
	writeBuildState(ProjectDir, keys[0], 1u);
	const std::filesystem::path other = Dir / FStringView("Інша гра 另一个").ToPath();
	writeBuildState(other, keys[1], 2u);
	ASSERT_FALSE(HasFailure());
	project::AddRecentProject(other / "Other.frtproject");
	project::AddRecentProject(ProjectFile);   // the mount itself in the list too: read once
	// A recent project whose log is a foreign file, and one with no Local/ at all.
	const std::filesystem::path foreign = assets::GetBuildStatePath(Dir / "Foreign");
	ASSERT_TRUE(platform::WriteFileText(foreign, "not a build state log"));
	project::AddRecentProject(Dir / "Foreign" / "Foreign.frtproject");
	project::AddRecentProject(Dir / "Bare" / "Bare.frtproject");
	ASSERT_EQ(project::GetRecentProjects().size(), 4u);

	const std::optional<std::vector<hash::SContentHash>> engineKeys =
		assets::CBuildStateLog::ReadKeys(assets::GetBuildStatePath(paths::GetEngineDir()));
	const uint64 logs = 2u + (engineKeys ? 1u : 0u);
	const uint64 pinnedKeys = 2u + (engineKeys ? engineKeys->size() : 0u);

	// Read-only from outside any project: the same logs, nothing deleted.
	const test::SProcessResult dry = Run({ "ddc", "gc", "--max-gb=0", "--ci" });
	EXPECT_EQ(dry.ExitCode, 1) << dry.Errors.CStr();   // the kept records stay over a budget of nothing
	EXPECT_TRUE(dry.Output.Contains(FString::Format("{} key(s) of {} BuildState log(s) kept", pinnedKeys, logs)))
		<< dry.Output.CStr();
	EXPECT_TRUE(dry.Output.Contains("would evict 2 record(s)")) << dry.Output.CStr();
	EXPECT_TRUE(dry.Errors.Contains("warning: the BuildState log " + FString::FromPath(foreign))) << dry.Errors.CStr();

	const test::SProcessResult gc = Run({ ProjectArgument(), "ddc", "gc", "--max-gb=0", "--json" });
	EXPECT_EQ(gc.ExitCode, 1) << gc.Errors.CStr();
	EXPECT_EQ(JsonUInt(gc.Output, "buildStateLogs"), logs) << gc.Output.CStr();
	EXPECT_EQ(JsonUInt(gc.Output, "buildStateLogsUnreadable"), 1u) << gc.Output.CStr();
	EXPECT_EQ(JsonUInt(gc.Output, "pinnedKeys"), pinnedKeys) << gc.Output.CStr();
	EXPECT_EQ(JsonUInt(gc.Output, "recordsEvicted"), 2u) << gc.Output.CStr();
	assets::CDerivedDataCache ddc;
	ASSERT_TRUE(ddc.Open(DdcDir));
	EXPECT_TRUE(ddc.GetRecord("Test", keys[0]).has_value());
	EXPECT_TRUE(ddc.GetRecord("Test", keys[1]).has_value());
	EXPECT_FALSE(std::filesystem::exists(ddc.GetRecordPath("Test", keys[2])));
	EXPECT_FALSE(std::filesystem::exists(ddc.GetRecordPath("Test", keys[3])));

	// Nothing written where it read: the foreign file as it was, no log (or Local/) for the bare project.
	EXPECT_EQ(platform::ReadFileText(foreign), FString("not a build state log"));
	EXPECT_FALSE(std::filesystem::exists(Dir / "Bare"));
}

// ddc verify re-checks every file, deletes the corrupt ones and exits with 1 when it found any.
TEST_F(AssetToolTest, DdcVerifyDeletesCorruptFilesAndSaysSo)
{
	const std::vector<hash::SContentHash> keys = FillDdc(DdcDir, 2u);
	ASSERT_FALSE(HasFailure());
	assets::CDerivedDataCache ddc;
	ASSERT_TRUE(ddc.Open(DdcDir));
	const std::filesystem::path record = ddc.GetRecordPath("Test", keys[1]);
	ASSERT_TRUE(platform::WriteFileBytes(record, std::vector<uint8>(std::filesystem::file_size(record), 0u)));

	const test::SProcessResult damaged = Run({ "ddc", "verify", "--json" });
	EXPECT_EQ(damaged.ExitCode, 1) << damaged.Errors.CStr();
	EXPECT_EQ(JsonUInt(damaged.Output, "recordsChecked"), 2u) << damaged.Output.CStr();
	EXPECT_EQ(JsonUInt(damaged.Output, "corruptRecords"), 1u) << damaged.Output.CStr();
	EXPECT_EQ(JsonUInt(damaged.Output, "valuesChecked"), 2u) << damaged.Output.CStr();
	EXPECT_FALSE(std::filesystem::exists(record));

	const test::SProcessResult clean = Run({ "ddc", "verify" });
	EXPECT_EQ(clean.ExitCode, 0) << clean.Errors.CStr();
	EXPECT_TRUE(clean.Output.Contains("every file is intact")) << clean.Output.CStr();
}


// ---- The asset registry's verbs ----


namespace
{
// A PNG's header as stb_image's info reads it: signature, IHDR (8-bit RGBA), an empty IDAT, IEND.
std::vector<uint8> MakeRegistryPng (uint32 Width, uint32 Height)
{
	std::vector<uint8> png = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
	const auto u32 = [&] (uint32 Value)
	{
		png.insert(png.end(), { uint8(Value >> 24u), uint8(Value >> 16u), uint8(Value >> 8u), uint8(Value) });
	};
	const auto chunk =
		[&] (const char (&Type)[5], std::initializer_list<uint8> Data, std::initializer_list<uint32> Words)
	{
		u32(static_cast<uint32>(Data.size() + Words.size() * 4u));
		png.insert(png.end(), Type, Type + 4);
		for (const uint32 word : Words)
		{
			u32(word);
		}
		png.insert(png.end(), Data);
		u32(0u);   // stb never checks the CRC
	};
	chunk("IHDR", { 8u, 6u, 0u, 0u, 0u }, { Width, Height });
	chunk("IDAT", {}, {});
	chunk("IEND", {}, {});
	return png;
}

// Every line of a --json stream parsed (a failure for a line that is no JSON object).
std::vector<reflect::CDataTree> ParseJsonLines (FStringView Output)
{
	std::vector<reflect::CDataTree> objects;
	for (const FStringView line : Output.Lines())
	{
		if (line.TrimStartAndEnd().IsEmpty())
		{
			continue;
		}
		reflect::CDataTree tree;
		SDiagnostic error;
		EXPECT_TRUE(reflect::ParseJson(line, tree, &error)) << error.Message.CStr() << ": " << FString(line).CStr();
		objects.push_back(std::move(tree));
	}
	return objects;
}

FString JsonText (const reflect::CDataTree& Tree, FStringView Path)
{
	return FString(Tree.Find(Path).AsText().value_or(FStringView()));
}

int64 JsonInt (const reflect::CDataTree& Tree, FStringView Path)
{
	return Tree.Find(Path).AsInt64().value_or(-1);
}


class AssetToolRegistryTest : public AssetToolTest
{
protected:
	virtual void SetUp () override
	{
		AssetToolTest::SetUp();
		if (IsSkipped() || HasFatalFailure())
		{
			return;
		}
		const std::filesystem::path content = ProjectDir / "Content";
		WritePng(content / FStringView("Textures/Камінь.png").ToPath(), 64u);
		WritePng(content / FStringView("Textures/Трава.png").ToPath(), 2048u);
		WriteText(
			content / FStringView("Textures/Assets.yml").ToPath(),
			"FormatVersion: 1\nRules:\n  - { Match: \"*.png\", Labels: [ Stone ] }\n");
		WriteText(
			content / FStringView("Materials/Камінь.frtmat.yml").ToPath(),
			"version: 2\nname: Камінь\n\nalbedo:\n  texture: ../Textures/Камінь.png\n");
		WriteText(content / FStringView("Notes/нотатки.txt").ToPath(), "notes");
		WriteText(ProjectDir / "Config" / "Assets.yml", "FormatVersion: 1\n");
		// Each asset's committed meta: with the lifecycle on in every host, a metaless file is a META001 error.
		for (const auto& [file, guid] : Metas)
		{
			WriteText(
				content / (FString(file) + ".meta").ToPath(), FString::Format("FormatVersion: 1\nGuid: {}\n", guid));
		}
	}


	// The scratch project's assets and the GUIDs of their committed metas.
	struct SMetaFile
	{
		FStringLiteral File;
		FStringLiteral Guid;
	};


	static constexpr SMetaFile Metas[] = {
		{ "Textures/Камінь.png", "5c0e1d2f3a4b4c5d8e9f0a1b2c3d4e5f" },
		{ "Textures/Трава.png", "6d1f2e3a4b5c4d6e9f0a1b2c3d4e5f60" },
		{ "Materials/Камінь.frtmat.yml", "7e2a3f4b5c6d4e7f8a0b1c2d3e4f5061" },
	};

	// The project as it was before its first migration (design §14.8): no meta, no Schemas/Migrations.yml.
	void RemoveMetasAndMigrations () const
	{
		std::error_code ec;
		for (const auto& [file, guid] : Metas)
		{
			std::filesystem::remove(ProjectDir / "Content" / (FString(file) + ".meta").ToPath(), ec);
		}
		std::filesystem::remove(ProjectDir / "Schemas" / "Migrations.yml", ec);
	}

	static void WritePng (const std::filesystem::path& Path, uint32 Size)
	{
		std::error_code ec;
		std::filesystem::create_directories(Path.parent_path(), ec);
		ASSERT_TRUE(platform::WriteFileBytes(Path, MakeRegistryPng(Size, Size))) << FString::FromPath(Path).CStr();
	}

	static void WriteText (const std::filesystem::path& Path, FStringView Text)
	{
		std::error_code ec;
		std::filesystem::create_directories(Path.parent_path(), ec);
		ASSERT_TRUE(platform::WriteFileText(Path, Text)) << FString::FromPath(Path).CStr();
	}

	// A registry verb on the scratch project, run in its directory.
	test::SProcessResult RunOnProject (std::vector<FString> Arguments) const
	{
		Arguments.insert(Arguments.begin(), ProjectArgument());
		return Run(Arguments, ProjectDir);
	}

	[[nodiscard]] bool WroteLocalAssets () const
	{
		return std::filesystem::exists(assets::GetMountAssetsLocalDir(ProjectDir));
	}
};
}


// The README's `FRT.bat assets <verb>` row is where a reader meets the verbs: it names every verb help lists, and the meta
// verbs with help's own usage (but --ci, which the row names once for all), so the row cannot fall behind the table again.
TEST_F(AssetToolTest, TheReadmesAssetsRowNamesEveryVerbHelpLists)
{
	const std::optional<FString> readme = platform::ReadFileText(paths::GetEngineDir() / "README.md");
	ASSERT_TRUE(readme.has_value());
	FString row;
	for (const FStringView line : SplitLines(*readme))
	{
		if (line.StartsWith("| `FRT.bat assets <verb>` |"))
		{
			row = FString(line).Replace("\\|", "|");
		}
	}
	ASSERT_FALSE(row.IsEmpty()) << "README.md has no FRT.bat assets row";
	const test::SProcessResult json = Run({ "help", "--json" });
	ASSERT_EQ(json.ExitCode, 0) << json.Errors.CStr();
	constexpr FStringLiteral MetaVerbs[] = { "validate", "fix", "new-meta", "migrate", "resave" };
	for (const reflect::CDataTree& line : ParseJsonLines(json.Output))
	{
		const FString verb = JsonText(line, "verb");
		EXPECT_TRUE(row.Contains("`" + verb)) << verb.CStr() << " is missing from the README's row: " << row.CStr();
		if (std::find(std::begin(MetaVerbs), std::end(MetaVerbs), verb.View()) != std::end(MetaVerbs))
		{
			const FString usage = JsonText(line, "usage");
			const FString head = FString(usage.View().Left(usage.View().Find(": "))).Replace(" [--ci]", "");
			EXPECT_TRUE(row.Contains("`" + head + "`")) << head.CStr() << " is not in the README's row: " << row.CStr();
		}
	}
}

// What a refused verb tells somebody to do can be done: it says --ci where a run with it is one, and where --ci is a usage
// error to give the command in the other program, if that is an editor's command too, and else to close that program alone.
// A new verb has to be in one of the lists. (Fails when a verb that only writes says --ci.)
TEST_F(AssetToolTest, AVerbBesideAnotherOwnerSaysOnlyWhatHelps)
{
	std::vector<std::vector<FString>> commands = { { "validate", "--fix" } };
	for (const reflect::CDataTree& line : ParseJsonLines(Run({ "help", "--json" }).Output))
	{
		const FString verb = JsonText(line, "verb");
		if (!line.Find("writes").AsBool().value_or(false))
		{
			continue;
		}
		std::vector<FString>& command = commands.emplace_back(std::vector<FString> { verb });
		if (verb == "resave")
		{
			command.emplace_back("--metas");
		}
		else if (verb == "migrate")
		{
			command.emplace_back("metas");
		}
		else if (verb != "lock" && verb != "scan" && verb != "validate" && verb != "fix" && verb != "build"
			&& verb != "cook")
		{
			command.insert(command.end(), { "/Project/a.png", "/Project/b.png" });
		}
	}
	ASSERT_GT(commands.size(), 16u);
	// The browser's menus and dialogs, and the Problems panel, which makes a missing meta too.
	const std::set<FString> editors = {
		"validate", "fix", "new-meta", "move", "duplicate", "delete", "replace", "consolidate", "fix-hints",
		"fix-references"
	};
	const std::set<FString> nowhereElse = { "lock", "migrate", "resave", "prune-aliases" };
	FString error;
	const std::optional<platform::CExclusiveFileLock> owned = assets::TryTakeOwnerLock(ProjectDir, nullptr, &error);
	ASSERT_TRUE(owned.has_value()) << error.CStr();
	const FString owns = assets::GetThisProcessAsOwner().Describe() + " owns /Project: close it";
	uint32 readers = 0u;
	for (std::vector<FString>& command : commands)
	{
		SCOPED_TRACE((command[0] + " " + command.back()).CStr());
		command.push_back(ProjectArgument());
		const test::SProcessResult refused = Run(command);
		EXPECT_EQ(refused.ExitCode, 4) << refused.Errors.CStr();
		command.emplace_back("--ci");
		const bool bReads = Run(command).ExitCode != 2;
		readers += bReads ? 1u : 0u;
		EXPECT_TRUE(bReads || editors.contains(command[0]) != nowhereElse.contains(command[0]))
			<< "does the editor have it?";
		const FStringView orElse = bReads ? ", or run with --ci"
			: editors.contains(command[0]) ? ", or give the command there"
			: "";
		EXPECT_TRUE(HasLineThatEndsWith(refused.Errors, owns + orElse)) << refused.Errors.CStr();
	}
	EXPECT_EQ(readers, 4u) << "scan, validate, build and cook";
}

// scan under the lock writes the project's snapshot, ProjectId and Rules.cache, and a warm scan loads it; scan --ci
// and every read verb write nothing at all.
TEST_F(AssetToolRegistryTest, OnlyAScanUnderTheLockWritesAndAWarmScanLoadsItsSnapshot)
{
	for (const std::vector<FString>& readOnly : std::vector<std::vector<FString>> {
		{ "scan", "--ci" },
		{ "status" },
		{ "query", "type:Texture" },
		{ "refs", "/Project/Materials/Камінь.frtmat.yml" },
		{ "referencers", "/Project/Textures/Камінь.png" },
		{ "explain", "/Project/Textures/Трава.png" },
		{ "list-rules" },
		{ "dump", "registry" }
	})
	{
		const test::SProcessResult result = RunOnProject(readOnly);
		EXPECT_EQ(result.ExitCode, 0) << readOnly.front().CStr() << ": " << result.Errors.CStr();
		EXPECT_FALSE(WroteLocalAssets()) << readOnly.front().CStr();
	}

	// The cold scan with one meta lost: scan reports it (META001, an error, so exit 1) and never writes a meta (edit [66]).
	const std::filesystem::path stoneMeta = ProjectDir / FStringView("Content/Textures/Камінь.png.meta").ToPath();
	const FString stoneMetaText = platform::ReadFileText(stoneMeta).value_or(FString());
	std::error_code removed;
	ASSERT_TRUE(std::filesystem::remove(stoneMeta, removed));
	const test::SProcessResult cold = RunOnProject({ "scan", "--json" });
	ASSERT_EQ(cold.ExitCode, 1) << cold.Output.CStr() << cold.Errors.CStr();
	const std::vector<reflect::CDataTree> coldLines = ParseJsonLines(cold.Output);
	ASSERT_EQ(coldLines.size(), 1u) << cold.Output.CStr();
	EXPECT_EQ(JsonText(coldLines[0], "verb"), "scan");
	EXPECT_EQ(JsonText(coldLines[0], "owner"), "Project");
	EXPECT_EQ(JsonText(coldLines[0], "mounts.1"), "/Project");
	EXPECT_TRUE(coldLines[0].Find("writer").AsBool().value_or(false));
	EXPECT_GE(JsonInt(coldLines[0], "records"), 3);
	EXPECT_GE(JsonInt(coldLines[0], "analyzed"), 3);
	EXPECT_EQ(JsonInt(coldLines[0], "errors"), 1) << "the lost meta's META001: " << cold.Output.CStr();
	EXPECT_TRUE(std::filesystem::exists(assets::GetRegistrySnapshotPath(ProjectDir)));
	EXPECT_TRUE(std::filesystem::exists(assets::GetProjectIdPath(ProjectDir)));
	EXPECT_TRUE(std::filesystem::exists(assets::GetRulesCachePath(ProjectDir)));
	EXPECT_EQ(FString::FromPath(assets::GetRegistrySnapshotPath(ProjectDir)), JsonText(coldLines[0], "snapshot"));
	EXPECT_FALSE(std::filesystem::exists(stoneMeta)) << "scan never writes a meta";
	WriteText(stoneMeta, stoneMetaText);

	// Warm: the project's records come from its snapshot (Engine.snapshot is not this verb's to write).
	const test::SProcessResult warm = RunOnProject({ "scan" });
	ASSERT_EQ(warm.ExitCode, 0) << warm.Errors.CStr();
	EXPECT_TRUE(warm.Output.Contains("AssetRegistry.snapshot: Loaded")) << warm.Output.CStr();
	EXPECT_TRUE(warm.Output.Contains("wrote ")) << warm.Output.CStr();

	// The same dump from the warm registry as from a cold read-only one.
	const test::SProcessResult warmDump = RunOnProject({ "dump", "registry", "--mount=Project" });
	ASSERT_EQ(warmDump.ExitCode, 0) << warmDump.Errors.CStr();
	std::error_code ec;
	std::filesystem::remove_all(assets::GetMountAssetsLocalDir(ProjectDir), ec);
	const test::SProcessResult coldDump = RunOnProject({ "dump", "registry", "--mount=Project" });
	EXPECT_EQ(warmDump.Output, coldDump.Output);
	EXPECT_FALSE(WroteLocalAssets());
}

// A second writer (§5.9): while this test process owns the project, scan exits with 4 naming it - until the project's
// Safety.GuestProcesses lets it run as a read-only guest, which says so, scans, and writes no snapshot. lock is never a
// guest: holding the lock is its point.
TEST_F(AssetToolRegistryTest, AScanBesideTheOwnerRunsAsAReadOnlyGuestOnlyWhenTheProjectSaysSo)
{
	FString error;
	const std::optional<platform::CExclusiveFileLock> owned = assets::TryTakeOwnerLock(ProjectDir, nullptr, &error);
	ASSERT_TRUE(owned.has_value()) << error.CStr();
	const FString owner = assets::GetThisProcessAsOwner().Describe();

	const test::SProcessResult refused = RunOnProject({ "scan" });
	EXPECT_EQ(refused.ExitCode, 4) << refused.Errors.CStr();
	EXPECT_TRUE(refused.Errors.Contains(owner + " owns /Project: close it, or run with --ci")) << refused.Errors.CStr();

	WriteText(ProjectDir / "Config" / "Assets.yml", "FormatVersion: 1\nSafety:\n  GuestProcesses: true\n");
	const test::SProcessResult guest = RunOnProject({ "scan" });
	EXPECT_EQ(guest.ExitCode, 0) << guest.Errors.CStr();
	EXPECT_TRUE(guest.Errors.Contains(owner + " owns /Project: scan runs as a read-only guest (Safety.GuestProcesses)"))
		<< guest.Errors.CStr();
	EXPECT_TRUE(guest.Output.Contains("read-only: wrote nothing")) << guest.Output.CStr();
	EXPECT_FALSE(std::filesystem::exists(assets::GetRegistrySnapshotPath(ProjectDir)));

	const test::SProcessResult lock = RunOnProject({ "lock" });
	EXPECT_EQ(lock.ExitCode, 4) << lock.Errors.CStr();
	EXPECT_TRUE(lock.Errors.Contains(owner + " owns /Project")) << lock.Errors.CStr();
}

// query: the records in the query engine's order with the columns asked for, a limit, and positioned errors.
TEST_F(AssetToolRegistryTest, QueryPrintsTheMatchingRecordsAndPositionsItsErrors)
{
	const test::SProcessResult json =
		RunOnProject({ "query", "type:Texture", "--columns=$Path,Width,$Labels", "--json" });
	ASSERT_EQ(json.ExitCode, 0) << json.Errors.CStr();
	const std::vector<reflect::CDataTree> lines = ParseJsonLines(json.Output);
	ASSERT_EQ(lines.size(), 3u) << json.Output.CStr();
	EXPECT_EQ(JsonText(lines[0], "path"), "/Project/Textures/Камінь.png");
	EXPECT_EQ(JsonInt(lines[0], "Width"), 64);
	EXPECT_EQ(JsonText(lines[0], "labels.0"), "Stone");
	EXPECT_EQ(JsonText(lines[1], "path"), "/Project/Textures/Трава.png");
	EXPECT_EQ(JsonInt(lines[2], "matched"), 2);
	EXPECT_EQ(JsonInt(lines[2], "shown"), 2);

	// Several arguments are one query text.
	const test::SProcessResult limited = RunOnProject({ "query", "type:Texture", "Width>=1024", "--limit=1" });
	ASSERT_EQ(limited.ExitCode, 0) << limited.Errors.CStr();
	EXPECT_TRUE(limited.Output.Contains("/Project/Textures/Трава.png")) << limited.Output.CStr();
	EXPECT_TRUE(limited.Output.Contains("1 of 1 record(s)")) << limited.Output.CStr();

	const test::SProcessResult parse = RunOnProject({ "query", "type:Texture (Width>1" });
	EXPECT_EQ(parse.ExitCode, 2) << parse.Errors.CStr();
	EXPECT_TRUE(parse.Errors.Contains("query: column ")) << parse.Errors.CStr();
	EXPECT_TRUE(parse.Errors.Contains("^")) << parse.Errors.CStr();
	const test::SProcessResult compile = RunOnProject({ "query", "type:Texture Wdth>1", "--json" });
	EXPECT_EQ(compile.ExitCode, 2) << compile.Errors.CStr();
	EXPECT_TRUE(compile.Errors.Contains("query: column 14: ")) << compile.Errors.CStr();
	EXPECT_TRUE(compile.Output.Contains("\"exitCode\":2,\"column\":14}")) << compile.Output.CStr();
	EXPECT_EQ(RunOnProject({ "query", "type:Texture", "--columns=Nope" }).ExitCode, 2);
	EXPECT_EQ(RunOnProject({ "query", "type:Texture", "--limit=0" }).ExitCode, 2);

	// A negated term is text, not an unknown option: as an argument of its own, at the start of one quoted text, or after --,
	// which ends the options. Of /Project's records only the material has no Stone label.
	for (const std::vector<FString>& negated : std::vector<std::vector<FString>> {
		{ "query", "-label:Stone", "dir:/Project" },
		{ "query", "-label:Stone dir:/Project" },
		{ "query", "--ci", "--", "-label:Stone", "dir:/Project" },
		{ "-label:Stone", "query", "dir:/Project" }
	})
	{
		const test::SProcessResult result = RunOnProject(negated);
		ASSERT_EQ(result.ExitCode, 0) << negated[1].CStr() << ": " << result.Errors.CStr();
		EXPECT_TRUE(result.Output.Contains("/Project/Materials/Камінь.frtmat.yml")) << result.Output.CStr();
		EXPECT_TRUE(result.Output.Contains("1 of 1 record(s)")) << result.Output.CStr();
	}
	// After --, even a host option's spelling is the query's text.
	const test::SProcessResult text = RunOnProject({ "query", "--", "--json" });
	EXPECT_EQ(text.ExitCode, 2) << text.Output.CStr();
	EXPECT_TRUE(text.Errors.Contains("query: column ")) << text.Errors.CStr();
	EXPECT_FALSE(text.Output.StartsWith("{")) << text.Output.CStr();
	// Two dashes still make an option, so a typo of one is refused.
	const test::SProcessResult typo = RunOnProject({ "query", "type:Texture", "--limt=1" });
	EXPECT_EQ(typo.ExitCode, 2);
	EXPECT_TRUE(typo.Errors.Contains("query: no option '--limt=1'")) << typo.Errors.CStr();

	// Only the editor knows version control: a query for a state matches nothing and says why, as a column of it does.
	const FStringView note = "note: $Vcs matches nothing: only the editor asks for the status in version control";
	for (const FStringView vcs :
		{ FStringView("vcs:modified"), FStringView("-vcs:modified"), FStringView("$Vcs=clean") })
	{
		const test::SProcessResult result =
			RunOnProject({ "query", FString(vcs), "type:Texture", "--columns=$Path,$Vcs" });
		EXPECT_EQ(result.ExitCode, 0) << result.Errors.CStr();
		EXPECT_TRUE(result.Errors.Contains(note)) << result.Errors.CStr();
		EXPECT_FALSE(result.Errors.Contains("note: $Vcs is empty")) << "said twice: " << result.Errors.CStr();
		EXPECT_TRUE(result.Output.Contains("0 of 0 record(s)")) << result.Output.CStr();
	}
	const test::SProcessResult column = RunOnProject({ "query", "type:Texture", "--columns=$Path,$Vcs" });
	EXPECT_EQ(column.ExitCode, 0) << column.Errors.CStr();
	EXPECT_TRUE(column.Errors.Contains("note: $Vcs is empty: only the editor asks")) << column.Errors.CStr();
	EXPECT_TRUE(column.Output.Contains("2 of 2 record(s)")) << column.Output.CStr();
	const test::SProcessResult state = RunOnProject({ "query", "vcs:change" });
	EXPECT_EQ(state.ExitCode, 2) << state.Errors.CStr();
	EXPECT_TRUE(state.Errors.Contains("query: column 1: $Vcs takes clean, modified")) << state.Errors.CStr();

	// --rows matches rows (a texture is none), with the rows' default columns.
	const test::SProcessResult rows = RunOnProject({ "query", "type:Texture", "--rows" });
	EXPECT_EQ(rows.ExitCode, 0) << rows.Errors.CStr();
	EXPECT_FALSE(rows.Errors.Contains("M5")) << rows.Errors.CStr();
	EXPECT_TRUE(rows.Output.StartsWith("$Name  $Path")) << rows.Output.CStr();
	EXPECT_TRUE(rows.Output.Contains("0 of 0 record(s)")) << rows.Output.CStr();

	// No mount: no project here, no --engine.
	const test::SProcessResult noProject = Run({ "query", "type:Texture" });
	EXPECT_EQ(noProject.ExitCode, 2);
	EXPECT_TRUE(noProject.Errors.Contains("query: no project")) << noProject.Errors.CStr();
}

// M5's document verbs on a project whose game module is not built (piece N5b): query --rows lists a table's rows, which a
// table of an unregistered row type keeps schema-free; validate --ci passes with one TYPE001 info for the documents it
// could not check, never an error; resave --redirected rewrites nothing it cannot write canonically, and its other
// modes refuse what they cannot do (an unknown type); resave --references is an unknown option (M7 decision 17), and
// migrate takes --material-uses, refusing an empty list or a missing file as a usage error.
TEST_F(AssetToolRegistryTest, TheDocumentVerbsRunWithoutTheGameModule)
{
	WriteText(
		ProjectDir / "Content" / "Data" / "Loot.frt",
		"$type: frt.DataTable\n$rowType: Game.LootRow\nRows:\n  Coins: { Gold: 3 }\n"
		"  Gems: { Gold: 9 }\n");
	WriteText(
		ProjectDir / "Content" / "Data" / "Loot.frt.meta",
		"FormatVersion: 1\nGuid: 8f3b4a5c6d7e4f809a1b2c3d4e5f6071\n");

	const test::SProcessResult rows = RunOnProject({ "query", "table:Loot", "--rows", "--json" });
	ASSERT_EQ(rows.ExitCode, 0) << rows.Errors.CStr();
	std::vector<FString> names;
	for (const reflect::CDataTree& line : ParseJsonLines(rows.Output))
	{
		if (!JsonText(line, "name").IsEmpty())
		{
			names.push_back(JsonText(line, "name"));
			EXPECT_EQ(JsonText(line, "path"), "/Project/Data/Loot.frt#" + names.back()) << rows.Output.CStr();
		}
	}
	std::sort(names.begin(), names.end());
	EXPECT_EQ(names, (std::vector<FString> { "Coins", "Gems" })) << rows.Output.CStr();

	// The fixture's unclaimed note is a RULE002 warning, which --ci counts, and so is its legacy material once the ledger
	// WriteCurrentMigrations wrote records documents.material (MIG002, from C7b's availability commit): both gone, the
	// project is clean but for infos, whichever M7 steps this engine has made available.
	std::error_code ec;
	std::filesystem::remove(ProjectDir / "Content" / "Notes" / FStringView("нотатки.txt").ToPath(), ec);
	for (const FStringView legacy :
		{ FStringView("Materials/Камінь.frtmat.yml"), FStringView("Materials/Камінь.frtmat.yml.meta") })
	{
		ASSERT_TRUE(std::filesystem::remove(ProjectDir / "Content" / legacy.ToPath(), ec)) << FString(legacy).CStr();
	}
	const test::SProcessResult validated = RunOnProject({ "validate", "--ci", "--json" });
	EXPECT_EQ(validated.ExitCode, 0) << validated.Output.CStr() << validated.Errors.CStr();
	uint32 infos = 0u;
	for (const reflect::CDataTree& line : ParseJsonLines(validated.Output))
	{
		if (JsonText(line, "kind") == "problem" && JsonText(line, "code") == "TYPE001")
		{
			EXPECT_EQ(JsonText(line, "severity"), "info") << validated.Output.CStr();
			EXPECT_EQ(JsonText(line, "subject"), "/Project");
			const FString message = JsonText(line, "message");
			EXPECT_TRUE(message.StartsWith("game module not loaded (the game module AssetToolTest is not built"))
				<< message.CStr();
			EXPECT_TRUE(message.Contains("): 1 document not checked")) << message.CStr();
			++infos;
		}
	}
	EXPECT_EQ(infos, 1u) << "once, never per document: " << validated.Output.CStr();

	const test::SProcessResult redirected = RunOnProject({ "resave", "--redirected", "--json" });
	EXPECT_EQ(redirected.ExitCode, 0) << redirected.Output.CStr() << redirected.Errors.CStr();
	EXPECT_TRUE(redirected.Output.Contains(
		"\"kind\":\"summary\",\"verb\":\"resave\",\"mode\":\"--redirected\",\"rewritten\":0"))
		<< redirected.Output.CStr();
	EXPECT_TRUE(redirected.Errors.Contains("is not built")) << redirected.Errors.CStr();

	const test::SProcessResult unknown = RunOnProject({ "resave", "--type=Game.LootRow" });
	EXPECT_EQ(unknown.ExitCode, 2) << unknown.Output.CStr();
	EXPECT_TRUE(unknown.Errors.Contains("resave --type: no reflected type 'Game.LootRow'")) << unknown.Errors.CStr();
	// No --references (M7 decision 17): migrate material-refs converts legacy references, so it is an unknown option.
	const test::SProcessResult references = RunOnProject({ "resave", "--references" });
	EXPECT_EQ(references.ExitCode, 2);
	EXPECT_TRUE(references.Errors.Contains("resave: no option '--references'")) << references.Errors.CStr();

	// migrate --material-uses (M7 decision 17): the host takes the option, a file that is there passes to the steps, and an
	// empty list or a missing file is a usage error before anything is opened.
	const std::filesystem::path uses = Dir / FStringView("Використання.txt").ToPath();
	WriteText(uses, "# FRT material uses v1\n");
	const test::SProcessResult dry =
		RunOnProject({ "migrate", "metas", "--dry-run", "--material-uses=" + FString::FromPath(uses), "--json" });
	EXPECT_EQ(dry.ExitCode, 0) << dry.Output.CStr() << dry.Errors.CStr();
	EXPECT_TRUE(dry.Output.Contains("\"kind\":\"summary\",\"step\":\"metas\",\"root\":\"/Project\""))
		<< dry.Output.CStr();
	for (const FString& value : {
		FString("--material-uses="),
		FString("--material-uses=") + FString::FromPath(Dir / FStringView("Немає.txt").ToPath())
	})
	{
		const test::SProcessResult refused = RunOnProject({ "migrate", "metas", "--dry-run", value });
		EXPECT_EQ(refused.ExitCode, 2) << value.CStr() << ": " << refused.Output.CStr() << refused.Errors.CStr();
		EXPECT_TRUE(refused.Errors.Contains("migrate --material-uses: ")) << refused.Errors.CStr();
	}
}

// refs and referencers list edges with their flags and field paths; an asset that names no record, or several, is a
// usage error.
TEST_F(AssetToolRegistryTest, RefsAndReferencersListEdgesWithTheirFieldPaths)
{
	const test::SProcessResult refs = RunOnProject({ "refs", "/Project/Materials/Камінь.frtmat.yml", "--json" });
	ASSERT_EQ(refs.ExitCode, 0) << refs.Errors.CStr();
	const std::vector<reflect::CDataTree> edges = ParseJsonLines(refs.Output);
	ASSERT_EQ(edges.size(), 1u) << refs.Output.CStr();
	EXPECT_EQ(JsonText(edges[0], "from"), "/Project/Materials/Камінь.frtmat.yml");
	EXPECT_EQ(JsonText(edges[0], "target"), "/Project/Textures/Камінь.png");
	EXPECT_EQ(JsonText(edges[0], "resolved"), "/Project/Textures/Камінь.png");
	EXPECT_EQ(JsonText(edges[0], "field"), "albedo.texture");
	EXPECT_EQ(JsonText(edges[0], "state"), "Resolved");
	EXPECT_EQ(JsonText(edges[0], "flags.0"), "Build");

	const test::SProcessResult direct = RunOnProject({ "referencers", "/Project/Textures/Камінь.png" });
	ASSERT_EQ(direct.ExitCode, 0) << direct.Errors.CStr();
	EXPECT_TRUE(direct.Output.Contains("/Project/Materials/Камінь.frtmat.yml -> /Project/Textures/Камінь.png"))
		<< direct.Output.CStr();
	EXPECT_TRUE(direct.Output.Contains("field=albedo.texture")) << direct.Output.CStr();
	const test::SProcessResult transitive =
		RunOnProject({ "referencers", "/Project/Textures/Камінь.png", "--transitive", "--json" });
	ASSERT_EQ(transitive.ExitCode, 0) << transitive.Errors.CStr();
	const std::vector<reflect::CDataTree> reached = ParseJsonLines(transitive.Output);
	ASSERT_EQ(reached.size(), 1u) << transitive.Output.CStr();
	EXPECT_EQ(JsonText(reached[0], "type"), "frt.Material");

	// By a unique name, as the search box resolves ref:X: "Трава" is one texture's stem; "Камінь" is the stem of the
	// texture and of the material.
	EXPECT_EQ(RunOnProject({ "referencers", "Трава" }).ExitCode, 0);
	const test::SProcessResult ambiguous = RunOnProject({ "refs", "Камінь" });
	EXPECT_EQ(ambiguous.ExitCode, 2);
	EXPECT_TRUE(ambiguous.Errors.Contains("names 2 records")) << ambiguous.Errors.CStr();
	EXPECT_EQ(RunOnProject({ "refs", "/Project/Nothing.png" }).ExitCode, 2);
	EXPECT_EQ(RunOnProject({ "refs" }).ExitCode, 2);
}

// What a source file that another program holds names nobody knows: the verbs that take a GUID, a path or a name away wait for it.
TEST_F(AssetToolRegistryTest, NothingThatTheCodeMayNameGoesWhileASourceFileCannotBeRead)
{
	const std::filesystem::path source = ProjectDir / "Source" / FStringView("Гра.cpp").ToPath();
	WriteText(source, "int a = 1;\n");
	const std::vector<FString> consolidate = {
		"consolidate", "/Project/Textures/Камінь.png", "/Project/Textures/Трава.png", "--dry-run"
	};
	{
		int held = -1;
		ASSERT_TRUE(test::WaitUntil([&]
		{
			return _wsopen_s(&held, source.c_str(), _O_RDONLY | _O_BINARY, _SH_DENYRW, _S_IREAD) == 0;
		})) << "somebody else has it open";
		for (const std::vector<FString>& arguments :
			{ consolidate, { "prune-aliases", "/Project/Textures/Трава.png" } })
		{
			const test::SProcessResult result = RunOnProject(arguments);
			EXPECT_EQ(result.ExitCode, 1) << result.Output.CStr() << result.Errors.CStr();
			EXPECT_TRUE(result.Errors.Contains("Source/Гра.cpp' cannot be read, and may name what would go"))
				<< result.Errors.CStr();
		}
		EXPECT_FALSE(RunOnProject({ "fix-hints", "--dry-run" }).Errors.Contains("may name what would go"));
		_close(held);
	}
	EXPECT_FALSE(RunOnProject(consolidate).Errors.Contains("may name what would go"));
}

// The verbs that change references, as a dry run: the plan is printed, and no file of the project is touched or made, not even
// the meta that one of them lacks.
TEST_F(AssetToolRegistryTest, TheReferenceVerbsPrintTheirPlansAndADryRunWritesNothing)
{
	constexpr FStringLiteral kFormer = "0a1b2c3d4e5f40718293a4b5c6d7e8f9";
	constexpr FStringLiteral kWall = "8f3b4c5d6e7f4a8b9c0d1e2f3a4b5c6d";
	const std::filesystem::path content = ProjectDir / "Content";
	WriteText(
		content / FStringView("Textures/Трава.png.meta").ToPath(),
		FString::Format(
			"FormatVersion: 1\nGuid: {}\nAliases:\n  - {}\nFormerPaths:\n  - /Project/Textures/Мох.png\n",
			Metas[1].Guid, kFormer));
	WriteText(
		content / FStringView("Materials/Стіна.frt").ToPath(),
		FString::Format(
			"$type: frt.Material\n$version: 4\nalbedo:\n  texture: {{ $asset: {}, path: /Project/Textures/Мох.png }}\n",
			kFormer));
	WriteText(
		content / FStringView("Materials/Стіна.frt.meta").ToPath(),
		FString::Format("FormatVersion: 1\nGuid: {}\n", kWall));
	WriteText(content / FStringView("Materials/Без мети.frt").ToPath(), "$type: frt.Material\n$version: 4\n");
	const auto capture = [&content]
	{
		std::map<FString, std::vector<uint8>> files;
		for (const auto& entry : std::filesystem::recursive_directory_iterator(content))
		{
			if (entry.is_regular_file())
			{
				files[FString::FromPath(entry.path())] =
					platform::ReadFileBytes(entry.path()).value_or(std::vector<uint8>());
			}
		}
		return files;
	};
	const auto before = capture();
	const auto run = [&] (std::vector<FString> Arguments, int32 ExitCode)
	{
		Arguments.emplace_back("--dry-run");
		const test::SProcessResult result = RunOnProject(Arguments);
		EXPECT_EQ(result.ExitCode, ExitCode) << result.Output.CStr() << result.Errors.CStr();
		EXPECT_TRUE(capture() == before) << Arguments.front().CStr();
		return result.Output;
	};

	for (const FStringView verb : { "fix-references", "fix-hints" })
	{
		const FString output = run({ FString(verb) }, 0);
		EXPECT_TRUE(output.Contains("WriteFile    /Project/Materials/Стіна.frt")) << output.CStr();
		EXPECT_TRUE(output.Contains(FString::Format("{}: 1 file(s) would change", verb))) << output.CStr();
		EXPECT_TRUE(run({ FString(verb), "/Project/Notes" }, 0).Contains("nothing to change"));
	}
	const FString pruned = run({ "prune-aliases" }, 0);
	EXPECT_TRUE(pruned.Contains(FString::Format(
		"{} stays in '/Project/Textures/Трава.png.meta': '/Project/Materials/Стіна.frt' still has it.", kFormer)))
		<< pruned.CStr();

	const FString replaced = run({ "replace", "/Project/Textures/Трава.png", FString(Metas[0].Guid) }, 0);
	EXPECT_TRUE(replaced.Contains("referrer     /Project/Materials/Стіна.frt")) << replaced.CStr();
	const FString byPath = run({ "replace", "/Project/Textures/Камінь.png", "/Project/Textures/Трава.png" }, 1);
	EXPECT_TRUE(byPath.Contains("stays        /Project/Materials/Камінь.frtmat.yml: ")) << byPath.CStr();
	EXPECT_TRUE(byPath.Contains("Nothing of what refers to it can be changed here")) << byPath.CStr();
	const FString unused =
		run({ "replace", "/Project/Materials/Стіна.frt", "/Project/Materials/Камінь.frtmat.yml" }, 0);
	EXPECT_TRUE(unused.Contains("nothing refers to it")) << unused.CStr();

	const FString gone =
		run({ "consolidate", "/Project/Textures/Камінь.png", "/Project/Textures/Трава.png", "--json" }, 0);
	std::vector<FString> steps;
	for (const reflect::CDataTree& line : ParseJsonLines(gone))
	{
		if (JsonText(line, "kind") == "step")
		{
			steps.push_back(JsonText(line, "step") + " " + JsonText(line, "path"));
		}
	}
	EXPECT_EQ(
		steps,
		std::vector<FString>({
			"WriteFile /Project/Textures/Трава.png.meta", "Trash /Project/Textures/Камінь.png",
			"Trash /Project/Textures/Камінь.png.meta"
		}));
	const FString refused = run({ "consolidate", "/Project/Textures/Камінь.png", "/Project/Materials/Стіна.frt" }, 1);
	EXPECT_TRUE(refused.Contains("only an asset of the same type can take its place")) << refused.CStr();

	// By what the texture took over it is found where it is to take a place, but nothing is done to it: that was meant for
	// another one.
	(void)run({ "consolidate", "/Project/Textures/Камінь.png", "/Project/Textures/Мох.png" }, 0);
	(void)run({ "consolidate", "/Project/Textures/Камінь.png", FString(kFormer) }, 0);
	const auto refuse = [&] (std::vector<FString> Arguments, int32 ExitCode, FStringView Why)
	{
		Arguments.emplace_back("--dry-run");
		const test::SProcessResult result = RunOnProject(Arguments);
		EXPECT_EQ(result.ExitCode, ExitCode) << Arguments[0].CStr();
		EXPECT_TRUE((result.Output + result.Errors).Contains(Why)) << result.Output.CStr() << result.Errors.CStr();
		EXPECT_TRUE(capture() == before) << Arguments.front().CStr();
	};
	const FString rock = "/Project/Textures/Камінь.png";
	const FString goneId = "is not here any more: it was made into '/Project/Textures/Трава.png'";
	refuse({ "consolidate", FString(kFormer), rock }, 2, goneId);
	refuse({ "replace", FString(kFormer), rock }, 2, goneId);
	refuse({ "prune-aliases", FString(kFormer) }, 2, goneId);
	refuse({ "delete", FString(kFormer) }, 2, goneId);
	refuse({ "move", FString(kFormer), "/Project/Інше/" }, 2, goneId);
	constexpr FStringLiteral kGonePath = "any more: what was there is /Project/Textures/Трава.png now";
	refuse({ "consolidate", "/Project/Textures/Мох.png", rock }, 2, kGonePath);
	refuse({ "replace", "/Project/Textures/Мох.png", rock }, 2, kGonePath);
	refuse({ "prune-aliases", "/Project/Textures/Мох.png" }, 2, kGonePath);
}

// The same verbs for good, all but the one that sends a file to the system's trash.
TEST_F(AssetToolRegistryTest, TheReferenceVerbsWriteWhatTheyPlannedAndTellEachThingOnce)
{
	constexpr FStringLiteral kFormer = "0a1b2c3d4e5f40718293a4b5c6d7e8f9";
	const FString rock(Metas[0].Guid);
	const FString grass(Metas[1].Guid);
	const std::filesystem::path content = ProjectDir / "Content";
	const std::filesystem::path wall = content / FStringView("Materials/Стіна.frt").ToPath();
	const std::filesystem::path meta = content / FStringView("Textures/Трава.png.meta").ToPath();
	const auto writeWall = [&wall] (FStringView Guid, FStringView Hint)
	{
		WriteText(
			wall,
			FString::Format(
				"$type: frt.Material\n$version: 4\nalbedo:\n  texture: {{ $asset: {}, path: {} }}\n", Guid, Hint));
	};
	const auto run = [this] (std::vector<FString> Arguments)
	{
		const test::SProcessResult result = RunOnProject(Arguments);
		EXPECT_EQ(result.ExitCode, 0) << result.Output.CStr() << result.Errors.CStr();
		return result.Output + result.Errors;
	};
	const auto read = [] (const std::filesystem::path& Path)
	{
		return platform::ReadFileText(Path).value_or(FString());
	};
	WriteText(meta, FString::Format("FormatVersion: 1\nGuid: {}\nAliases:\n  - {}\n", grass, kFormer));
	writeWall(kFormer, "/Project/Textures/Мох.png");
	WriteText(
		content / FStringView("Materials/Стіна.frt.meta").ToPath(),
		"FormatVersion: 1\nGuid: 8f3b4c5d6e7f4a8b9c0d1e2f3a4b5c6d\n");

	EXPECT_TRUE(run({ "fix-hints" }).Contains("fix-hints: 1 file(s) changed"));
	EXPECT_TRUE(read(wall).Contains(FString::Format("{{ $asset: {}, path: /Project/Textures/Трава.png }}", kFormer)))
		<< read(wall).CStr();
	EXPECT_TRUE(run({ "prune-aliases" }).Contains("prune-aliases: nothing to change")) << "the wall has it still";
	EXPECT_TRUE(run({ "fix-references" }).Contains("fix-references: 1 file(s) changed"));
	EXPECT_TRUE(read(wall).Contains(FString::Format("{{ $asset: {}, path: /Project/Textures/Трава.png }}", grass)))
		<< read(wall).CStr();
	EXPECT_TRUE(run({ "fix-references" }).Contains("fix-references: nothing to change"));
	EXPECT_TRUE(run({ "prune-aliases" }).Contains("prune-aliases: 1 file(s) changed"));
	EXPECT_FALSE(read(meta).Contains(kFormer)) << read(meta).CStr();

	writeWall(rock, "/Project/Textures/Камінь.png");
	const FString replaced = run({ "replace", rock, grass, "--skip-unwritable" });
	EXPECT_TRUE(read(wall).Contains(FString::Format("{{ $asset: {}, path: /Project/Textures/Трава.png }}", grass)))
		<< read(wall).CStr();
	constexpr FStringLiteral kNote =
		"What cannot be changed still refers to it: '/Project/Materials/Камінь.frtmat.yml'.";
	const uint32 first = replaced.Find(kNote);
	ASSERT_NE(first, FStringView::NotFound) << replaced.CStr();
	EXPECT_FALSE(replaced.View().RightChop(first + 1u).Contains(kNote)) << "said twice: " << replaced.CStr();

	writeWall(grass, "/Project/Textures/Камінь.png");
	WriteText(wall, "# Моя стіна\n" + read(wall));
	const FString lost = run({ "fix-hints", "--json" });
	EXPECT_EQ(CountIn(lost, "The # comments go in '/Project/Materials/Стіна.frt'"), 1u) << lost.CStr();
}

// A verb that takes a file or a folder takes it in any case that the drive does. (Fails when a folder in another case is one
// that is not there, or a file in another case one that has nothing to change.)
TEST_F(AssetToolRegistryTest, APathInAnotherCaseIsThatOfTheFileOnTheDisk)
{
	const std::filesystem::path content = ProjectDir / "Content";
	const std::filesystem::path wall = content / FStringView("Materials/Стіна.frt").ToPath();
	const FString old = FString::Format(
		"$type: frt.Material\n$version: 4\nalbedo:\n  texture: {{ $asset: {}, path: /Project/Textures/Мох.png }}\n",
		Metas[1].Guid);
	WriteText(
		content / FStringView("Materials/Стіна.frt.meta").ToPath(),
		"FormatVersion: 1\nGuid: 8f3b4c5d6e7f4a8b9c0d1e2f3a4b5c6d\n");
	for (const char* const scope : { "/project/MATERIALS", "content/materials/СТІНА.frt" })
	{
		WriteText(wall, old);
		const test::SProcessResult result = RunOnProject({ "fix-hints", scope });
		EXPECT_EQ(result.ExitCode, 0) << result.Output.CStr() << result.Errors.CStr();
		EXPECT_TRUE(platform::ReadFileText(wall).value_or(FString()).Contains("/Project/Textures/Трава.png"))
			<< scope << ": " << result.Output.CStr();
	}
}

// An argument that names nothing that a verb can use is an error of the arguments, for every verb that makes a command, and it
// is told once: a GUID that another asset took over, one that nothing has, a path where nothing is, and an asset of another
// mount than the run's. (Fails when a verb leaves one of them to the command, which refuses it with exit code 1.)
TEST_F(AssetToolRegistryTest, EveryCommandVerbRefusesAnArgumentThatNamesNothingTheSameWay)
{
	constexpr FStringLiteral kFormer = "0a1b2c3d4e5f40718293a4b5c6d7e8f9";
	constexpr FStringLiteral kUnknown = "1b1b2c3d4e5f40718293a4b5c6d7e8f9";
	constexpr FStringLiteral kEngines = "/Engine/Fonts/Roboto-Medium.ttf";
	const FString rock = "/Project/Textures/Камінь.png";
	WriteText(
		ProjectDir / "Content" / FStringView("Textures/Трава.png.meta").ToPath(),
		FString::Format("FormatVersion: 1\nGuid: {}\nAliases:\n  - {}\n", Metas[1].Guid, kFormer));
	const auto refuse = [&] (std::vector<FString> Arguments, FStringView Why)
	{
		const FString verb = Arguments[0];
		SCOPED_TRACE((verb + ": " + Why).CStr());
		Arguments.emplace_back("--dry-run");
		const test::SProcessResult text = RunOnProject(Arguments);
		EXPECT_EQ(text.ExitCode, 2) << text.Output.CStr() << text.Errors.CStr();
		EXPECT_TRUE(text.Output.IsEmpty()) << text.Output.CStr();
		EXPECT_EQ(CountIn(text.Errors, Why), 1u) << text.Errors.CStr();
		EXPECT_TRUE(text.Errors.Contains(verb + ": ")) << text.Errors.CStr();
		Arguments.emplace_back("--json");
		const test::SProcessResult json = RunOnProject(Arguments);
		EXPECT_EQ(json.ExitCode, 2) << json.Output.CStr();
		const std::vector<reflect::CDataTree> lines = ParseJsonLines(json.Output);
		ASSERT_EQ(lines.size(), 1u) << json.Output.CStr();
		EXPECT_EQ(JsonInt(lines[0], "exitCode"), 2);
		EXPECT_TRUE(JsonText(lines[0], "error").Contains(Why)) << json.Output.CStr();
	};
	const auto make = [&] (FStringView Verb, FStringView Argument)
	{
		std::vector<FString> arguments = { FString(Verb), FString(Argument) };
		if (Verb == "move")
		{
			arguments.emplace_back("/Project/Інше/");
		}
		else if (Verb == "replace" || Verb == "consolidate")
		{
			arguments.push_back(rock);
		}
		return arguments;
	};
	for (const FStringView verb : { "move", "duplicate", "delete", "replace", "consolidate", "prune-aliases" })
	{
		refuse(make(verb, kFormer), "is not here any more: it was made into '/Project/Textures/Трава.png'");
		const bool bFiles = verb == "move" || verb == "duplicate" || verb == "delete";
		refuse(
			make(verb, "/Project/Textures/Нема.png"),
			bFiles
				? "no file or folder is at /Project/Textures/Нема.png"
				: "no asset is at /Project/Textures/Нема.png");
		if (verb != "replace")   // it takes a GUID that nothing has any more, and the engine's assets
		{
			refuse(make(verb, kUnknown), FString::Format("no asset has the GUID {}", kUnknown));
		}
		if (verb != "replace")
		{
			refuse(make(verb, kEngines), FString::Format("{} is not in this run's mounts", kEngines));
		}
	}
	for (const FStringView verb : { "replace", "consolidate" })
	{
		refuse({ FString(verb), rock, FString(kUnknown) }, FString::Format("no asset has the GUID {}", kUnknown));
	}
	refuse({ "consolidate", rock, FString(kEngines) }, FString::Format("{} is not in this run's mounts", kEngines));
	for (const FStringView verb : { "fix-hints", "fix-references" })
	{
		refuse({ FString(verb), "/Project/Нема" }, "no file or folder is at /Project/Нема");
		refuse({ FString(verb), "/Engine/Fonts" }, "/Engine/Fonts is not in this run's mounts");
		refuse({ FString(verb), "/Project/Textures", FString(kEngines) }, "is not in this run's mounts");
	}

	// What only the plan can tell is a refusal, and told once as well.
	const FString material = "/Project/Materials/Камінь.frtmat.yml";
	const test::SProcessResult refused = RunOnProject({ "consolidate", rock, material, "--dry-run" });
	EXPECT_EQ(refused.ExitCode, 1);
	EXPECT_EQ(CountIn(refused.Output, "only an asset of the same type can take its place"), 1u)
		<< refused.Output.CStr();
	EXPECT_TRUE(refused.Output.Contains("consolidate: refused, nothing was written")) << refused.Output.CStr();
}

// A move writes the meta anew, and what somebody wrote beside its fields goes: the verb says so, and so does a dry run of it,
// each once.
TEST_F(AssetToolRegistryTest, AMoveNamesTheMetaThatLosesItsComments)
{
	const std::filesystem::path meta = ProjectDir / "Content" / FStringView("Textures/Трава.png.meta").ToPath();
	const FString commented = FString::Format("# З галявини\nFormatVersion: 1\nGuid: {}\n", Metas[1].Guid);
	WriteText(meta, commented);
	constexpr FStringLiteral kNote =
		"The # comments go in '/Project/Textures/Трава.png.meta': a file that the engine writes keeps none, only what "
		"stands under $note.";
	const std::vector<std::vector<FString>> ways = { { "--dry-run" }, { "--dry-run", "--json" }, {}, { "--json" } };
	for (const std::vector<FString>& options : ways)
	{
		std::vector<FString> arguments = { "move", "/Project/Textures/Трава.png", "/Project/Textures/Мох.png" };
		arguments.insert(arguments.end(), options.begin(), options.end());
		const test::SProcessResult result = RunOnProject(arguments);
		EXPECT_EQ(result.ExitCode, 0) << result.Output.CStr() << result.Errors.CStr();
		EXPECT_EQ(CountIn(result.Output, kNote), 1u) << result.Output.CStr();
		const bool bWrites = options.empty() || options.front() != "--dry-run";
		EXPECT_EQ(std::filesystem::exists(meta), !bWrites);
		if (bWrites)
		{
			EXPECT_EQ(CountIn(result.Output, " to Мох.png."), 1u) << result.Output.CStr();
			const std::filesystem::path textures = meta.parent_path();
			std::filesystem::rename(
				textures / FStringView("Мох.png").ToPath(), textures / FStringView("Трава.png").ToPath());
			std::filesystem::remove(textures / FStringView("Мох.png.meta").ToPath());
			WriteText(meta, commented);
		}
	}
}

// explain: every effective value with the rule file and line that set it, for a mount path or a disk path.
TEST_F(AssetToolRegistryTest, ExplainNamesTheRuleFileAndLineOfEveryValue)
{
	const test::SProcessResult text = RunOnProject({ "explain", "/Project/Textures/Камінь.png" });
	ASSERT_EQ(text.ExitCode, 0) << text.Errors.CStr();
	EXPECT_TRUE(text.Output.Contains("importer  Texture")) << text.Output.CStr();
	EXPECT_TRUE(text.Output.Contains("Content/Textures/Assets.yml:3 (rule 1)")) << text.Output.CStr();
	EXPECT_TRUE(text.Output.Contains("Core/Config/Assets.yml")) << text.Output.CStr();

	// A disk path relative to the working directory names the same file.
	const test::SProcessResult relative = RunOnProject({ "explain", "Content/Textures/Камінь.png" });
	ASSERT_EQ(relative.ExitCode, 0) << relative.Errors.CStr();
	EXPECT_EQ(relative.Output, text.Output);

	const test::SProcessResult json = RunOnProject({ "explain", "Content/Notes/нотатки.txt", "--json" });
	ASSERT_EQ(json.ExitCode, 0) << json.Errors.CStr();
	const std::vector<reflect::CDataTree> lines = ParseJsonLines(json.Output);
	ASSERT_EQ(lines.size(), 1u) << json.Output.CStr();
	EXPECT_EQ(JsonText(lines[0], "class"), "Unclaimed");
	EXPECT_EQ(JsonText(lines[0], "importer"), "");
	EXPECT_FALSE(lines[0].Find("record").AsBool().value_or(true));

	EXPECT_EQ(RunOnProject({ "explain", "/Nowhere/x.png" }).ExitCode, 2);
	EXPECT_EQ(RunOnProject({ "explain", FString::FromPath(Dir) }).ExitCode, 2);
}

// Whoever mistypes a path must not take the answer for one about a file that is there; who asks what a file would become
// gets it all the same. (Fails when the path is explained like any other, with exit code 0.)
TEST_F(AssetToolRegistryTest, ExplainSaysFirstThatNoFileIsThere)
{
	const test::SProcessResult text = RunOnProject({ "explain", "/Project/Textures/Каміння.png" });
	EXPECT_EQ(text.ExitCode, 2) << text.Errors.CStr();
	EXPECT_TRUE(
		text.Output.StartsWith("no file is at /Project/Textures/Каміння.png: this is what the rules would make of one"))
		<< text.Output.CStr();
	EXPECT_TRUE(text.Output.Contains("importer  Texture")) << text.Output.CStr();
	for (const bool bThere : { false, true })
	{
		const test::SProcessResult json =
			RunOnProject({ "explain", bThere ? "/project/textures/КАМІНЬ.png" : "Content/Каміння.png", "--json" });
		EXPECT_EQ(json.ExitCode, bThere ? 0 : 2) << json.Errors.CStr();
		const std::vector<reflect::CDataTree> lines = ParseJsonLines(json.Output);
		ASSERT_EQ(lines.size(), 1u) << json.Output.CStr();
		EXPECT_EQ(lines[0].Find("exists").AsBool(), bThere) << json.Output.CStr();
		EXPECT_EQ(JsonText(lines[0], "path"), bThere ? "/Project/Textures/Камінь.png" : "/Project/Каміння.png");
	}
	EXPECT_EQ(RunOnProject({ "explain", "/Project/Textures" }).ExitCode, 2) << "a folder is no file";
}

// status and scan exit with 1 on an error-severity problem (a malformed rule file's RULE001); list-rules --json is
// Rules.cache's lines; dump --json has a record for every record line of the text dump, and --mount filters.
TEST_F(AssetToolRegistryTest, StatusListRulesAndDumpReportWhatTheRegistryHolds)
{
	const test::SProcessResult clean = RunOnProject({ "status", "--json" });
	ASSERT_EQ(clean.ExitCode, 0) << clean.Errors.CStr();
	bool bUnclaimed = false;
	for (const reflect::CDataTree& line : ParseJsonLines(clean.Output))
	{
		bUnclaimed = bUnclaimed
			|| (JsonText(line, "kind") == "unclaimed" && JsonText(line, "folder") == "/Project/Notes"
				&& JsonText(line, "extension") == ".txt");
	}
	EXPECT_TRUE(bUnclaimed) << clean.Output.CStr();

	const test::SProcessResult rules = RunOnProject({ "list-rules", "--json" });
	ASSERT_EQ(rules.ExitCode, 0) << rules.Errors.CStr();
	const std::vector<reflect::CDataTree> ruleLines = ParseJsonLines(rules.Output);
	ASSERT_GE(ruleLines.size(), 4u) << rules.Output.CStr();
	EXPECT_EQ(JsonText(ruleLines[0], "format"), "frt.rules.cache");
	EXPECT_TRUE(rules.Output.Contains("\"file\":\"Content/Textures/Assets.yml\"")) << rules.Output.CStr();

	const test::SProcessResult dumpText = RunOnProject({ "dump", "registry", "--text", "--mount=/Project" });
	const test::SProcessResult dumpJson = RunOnProject({ "dump", "registry", "--json", "--mount=Project" });
	ASSERT_EQ(dumpText.ExitCode, 0) << dumpText.Errors.CStr();
	ASSERT_EQ(dumpJson.ExitCode, 0) << dumpJson.Errors.CStr();
	EXPECT_TRUE(dumpText.Output.StartsWith("mount /Project")) << dumpText.Output.CStr();
	EXPECT_FALSE(dumpText.Output.Contains("mount /Engine")) << dumpText.Output.CStr();
	uint32 textRecords = 0u;
	for (const FStringView line : dumpText.Output.View().Lines())
	{
		textRecords += line.StartsWith("    record ") ? 1u : 0u;
	}
	uint32 jsonRecords = 0u;
	for (const reflect::CDataTree& line : ParseJsonLines(dumpJson.Output))
	{
		jsonRecords += JsonText(line, "kind") == "record" ? 1u : 0u;
	}
	EXPECT_EQ(jsonRecords, textRecords);
	EXPECT_GE(textRecords, 3u);

	// The two machine-readable listings of the rule files name each the same way: a dump's rules line by the folder and
	// level list-rules (Rules.cache) gives, with no file name of a different spelling. Of every mount, /Engine included,
	// whose file is Core/Config/Assets.yml.
	const test::SProcessResult dumpAll = RunOnProject({ "dump", "registry", "--json" });
	ASSERT_EQ(dumpAll.ExitCode, 0) << dumpAll.Errors.CStr();
	std::set<std::pair<FString, FString>> listed;
	for (const reflect::CDataTree& line : ruleLines)
	{
		if (JsonText(line, "kind") == "file")
		{
			listed.emplace(JsonText(line, "folder"), JsonText(line, "level"));
		}
	}
	uint32 dumpedRuleFiles = 0u;
	for (const reflect::CDataTree& line : ParseJsonLines(dumpAll.Output))
	{
		if (JsonText(line, "kind") != "rules")
		{
			continue;
		}
		++dumpedRuleFiles;
		EXPECT_FALSE(line.Find("file").IsValid()) << dumpAll.Output.CStr();
		EXPECT_TRUE(listed.contains({ JsonText(line, "folder"), JsonText(line, "level") }))
			<< JsonText(line, "folder").CStr() << " " << JsonText(line, "level").CStr() << ": " << rules.Output.CStr();
	}
	EXPECT_EQ(dumpedRuleFiles, listed.size()) << dumpAll.Output.CStr();
	EXPECT_TRUE(listed.contains({ "/Engine", "Mount" })) << rules.Output.CStr();
	EXPECT_TRUE(listed.contains({ "/Project/Textures", "Folder" })) << rules.Output.CStr();
	EXPECT_EQ(RunOnProject({ "dump", "registry", "--mount=Nope" }).ExitCode, 2);
	EXPECT_EQ(RunOnProject({ "dump", "asset" }).ExitCode, 2);

	// A malformed folder rule file: RULE001, an error, so status and scan exit with 1.
	WriteText(ProjectDir / "Content" / "Textures" / "Assets.yml", "FormatVersion: 1\nScan:\n  Bogus: 1\n");
	const test::SProcessResult broken = RunOnProject({ "status" });
	EXPECT_EQ(broken.ExitCode, 1) << broken.Output.CStr();
	EXPECT_TRUE(broken.Output.Contains("RULE001")) << broken.Output.CStr();
	EXPECT_EQ(RunOnProject({ "scan", "--ci" }).ExitCode, 1);
}

// The meta verbs end to end through the executable, on the scratch project (their logic is MetaVerbsTest's, in-process):
// validate --ci reports what has no meta and the missing Schemas/Migrations.yml and writes nothing; new-meta creates one
// meta by its path on disk; migrate --all creates the others, skips that one, converts the legacy material's texture path
// to a reference by GUID (material-refs, M7), renames the material to a .frt document whose meta keeps its GUID and names
// the old path (documents.material, M7), finds its albedo texture already in the Srgb space its slot needs and writes no
// meta for it (texture-colorspaces, M8), finds no model and writes nothing (model-materials, M9a) and records the five, each
// part of a step in the step's summary and a second --all naming it as recorded,
// while its preview runs metas alone (material-refs, documents, texture-colorspaces and model-materials wait for what metas
// would write); validate as the owner is then clean of errors; fix restores a lost meta byte for byte from the verified
// copy the last writer's snapshot holds; resave --metas rewrites a hand-edited meta; status names the provider and the
// metas pending; explain shows the meta.
TEST_F(AssetToolRegistryTest, TheMetaVerbsCreateValidateRestoreAndExplainMetasThroughTheTool)
{
	RemoveMetasAndMigrations();
	const std::filesystem::path stone = ProjectDir / FStringView("Content/Textures/Камінь.png.meta").ToPath();
	const std::filesystem::path grass = ProjectDir / FStringView("Content/Textures/Трава.png.meta").ToPath();
	const std::filesystem::path migrations = ProjectDir / "Schemas" / "Migrations.yml";
	const auto read = [] (const std::filesystem::path& Path)
	{
		return platform::ReadFileText(Path).value_or(FString());
	};
	const auto count = [] (FStringView Output, FStringView Kind, FStringView Code = {})
	{
		uint32 found = 0u;
		for (const reflect::CDataTree& line : ParseJsonLines(Output))
		{
			found += JsonText(line, "kind") == Kind && (Code.IsEmpty() || JsonText(line, "code") == Code) ? 1u : 0u;
		}
		return found;
	};

	const test::SProcessResult report = RunOnProject({ "validate", "--ci", "--json" });
	EXPECT_EQ(report.ExitCode, 1) << report.Output.CStr() << report.Errors.CStr();
	EXPECT_EQ(count(report.Output, "problem", "META001"), 3u)
		<< "two textures and a material: " << report.Output.CStr();
	EXPECT_EQ(count(report.Output, "problem", "MIG001"), 1u) << report.Output.CStr();
	EXPECT_FALSE(std::filesystem::exists(stone));
	EXPECT_FALSE(WroteLocalAssets()) << "a read-only validate writes nothing";

	// The upgrade preview (§14.8) is read-only by request: it runs beside an owner and writes nothing, not even the
	// registry's own Local/Assets files (only the lock this test holds is there).
	{
		FString error;
		const std::optional<platform::CExclusiveFileLock> owned = assets::TryTakeOwnerLock(ProjectDir, nullptr, &error);
		ASSERT_TRUE(owned.has_value()) << error.CStr();
		const test::SProcessResult preview = RunOnProject({ "migrate", "--all", "--dry-run", "--json" });
		EXPECT_EQ(preview.ExitCode, 0) << preview.Output.CStr() << preview.Errors.CStr();
		EXPECT_EQ(count(preview.Output, "meta"), 3u) << preview.Output.CStr();
		EXPECT_EQ(count(preview.Output, "material"), 0u) << preview.Output.CStr();
		EXPECT_EQ(count(preview.Output, "texture"), 0u) << preview.Output.CStr();
		for (const FStringView step : {
			FStringView("material-refs"), FStringView("documents"), FStringView("texture-colorspaces"),
			FStringView("model-materials")
		})
		{
			uint32 waiting = 0u;
			for (const reflect::CDataTree& line : ParseJsonLines(preview.Output))
			{
				waiting += JsonText(line, "kind") == "summary" && JsonText(line, "step") == step
						&& JsonText(line, "waitsFor") == "metas"
					? 1u
					: 0u;
			}
			EXPECT_EQ(waiting, 1u) << FString(step).CStr()
				<< " runs over the metas metas would write: " << preview.Output.CStr();
		}
		EXPECT_FALSE(std::filesystem::exists(stone));
		EXPECT_FALSE(std::filesystem::exists(migrations));
		const std::filesystem::path lock = assets::GetOwnerLockPath(ProjectDir).filename();
		std::error_code ec;
		for (const std::filesystem::directory_entry& entry :
			std::filesystem::directory_iterator(assets::GetMountAssetsLocalDir(ProjectDir), ec))
		{
			const FString written = FString::FromPath(entry.path());
			EXPECT_TRUE(entry.path().filename() == lock) << "a dry run wrote " << written.CStr();
		}
	}

	// The project is behind (no Schemas/Migrations.yml yet), which the MIG001 gate refuses every writing verb but migrate
	// (its own test below): off for this one run, so new-meta's own work is seen before migrate --all.
	const test::SProcessResult created =
		RunOnProject({ "new-meta", "Content/Textures/Камінь.png", "-Assets:MigrationGate=0", "--json" });
	ASSERT_EQ(created.ExitCode, 0) << created.Output.CStr() << created.Errors.CStr();
	ASSERT_EQ(count(created.Output, "meta"), 1u) << created.Output.CStr();
	const FString stoneMeta = read(stone);
	EXPECT_TRUE(stoneMeta.StartsWith("FormatVersion: 1\nGuid: ")) << stoneMeta.CStr();

	const test::SProcessResult migrated = RunOnProject({ "migrate", "--all", "--json" });
	ASSERT_EQ(migrated.ExitCode, 0) << migrated.Output.CStr() << migrated.Errors.CStr();
	EXPECT_EQ(count(migrated.Output, "meta"), 2u) << "the other texture and the material: " << migrated.Output.CStr();
	EXPECT_EQ(read(stone), stoneMeta) << "a meta that exists is skipped";
	EXPECT_EQ(
		read(migrations),
		"FormatVersion: 1\nApplied:\n  - documents.input\n  - documents.material\n  - material-refs\n  - metas\n"
		"  - model-materials\n  - texture-colorspaces\n");
	// material-refs (M7 decisions 16 and 17), over the metas the step before created: the material's texture path is now
	// the texture's GUID with the path as its hint. Then documents (decision 18) renames the material and its meta to a .frt
	// document without the legacy header, the meta keeping the GUID metas gave it and naming the old path.
	EXPECT_EQ(count(migrated.Output, "material"), 2u) << "one per material step: " << migrated.Output.CStr();
	FString refsGuid;
	FString documentsGuid;
	for (const reflect::CDataTree& line : ParseJsonLines(migrated.Output))
	{
		if (JsonText(line, "kind") != "material")
		{
			continue;
		}
		EXPECT_EQ(JsonText(line, "path"), "/Project/Materials/Камінь.frtmat.yml") << migrated.Output.CStr();
		if (JsonText(line, "step") == "material-refs")
		{
			refsGuid = JsonText(line, "guid");
		}
		else if (JsonText(line, "step") == "documents.material")
		{
			documentsGuid = JsonText(line, "guid");
			EXPECT_EQ(JsonText(line, "to"), "/Project/Materials/Камінь.frt") << migrated.Output.CStr();
		}
	}
	ASSERT_EQ(documentsGuid.Len(), 32u) << migrated.Output.CStr();
	EXPECT_EQ(refsGuid, documentsGuid) << migrated.Output.CStr();
	const FString stoneGuid = FString(stoneMeta.View().Mid(FStringView("FormatVersion: 1\nGuid: ").Len(), 32u));
	EXPECT_EQ(
		read(ProjectDir / FStringView("Content/Materials/Камінь.frt").ToPath()),
		"$type: frt.Material\n$version: 4\nalbedo:\n"
		"  texture: { $asset: "
			+ stoneGuid + ", path: /Project/Textures/Камінь.png }\n");
	EXPECT_EQ(
		read(ProjectDir / FStringView("Content/Materials/Камінь.frt.meta").ToPath()),
		"FormatVersion: 1\nGuid: " + documentsGuid + "\nFormerPaths:\n  - /Project/Materials/Камінь.frtmat.yml\n");
	for (const FStringView legacy : {
		FStringView("Content/Materials/Камінь.frtmat.yml"), FStringView("Content/Materials/Камінь.frtmat.yml.meta")
	})
	{
		EXPECT_FALSE(std::filesystem::exists(ProjectDir / legacy.ToPath())) << FString(legacy).CStr();
	}
	EXPECT_FALSE(std::filesystem::exists(ProjectDir / FStringView("Content/Notes/нотатки.txt.meta").ToPath()))
		<< "an unclaimed file takes none";
	// Then texture-colorspaces (M8 decision 27) over that document: its one use, the albedo slot's Srgb, is Камінь.png's
	// effective space already, so it writes no meta (the stone meta's bytes above), and it is complete and recorded.
	EXPECT_EQ(count(migrated.Output, "texture"), 0u) << migrated.Output.CStr();
	uint32 colourSummaries = 0u;
	for (const reflect::CDataTree& line : ParseJsonLines(migrated.Output))
	{
		colourSummaries += JsonText(line, "kind") == "summary" && JsonText(line, "step") == "texture-colorspaces"
				&& JsonInt(line, "changed") == 0 && JsonText(line, "complete") == "true"
				&& JsonText(line, "recorded") == "true"
			? 1u
			: 0u;
	}
	EXPECT_EQ(colourSummaries, 1u) << migrated.Output.CStr();
	// Then model-materials (M9a decision 39): the project has no glTF model and no `_mat<N>` document, so it writes nothing
	// and is complete and recorded.
	uint32 modelSummaries = 0u;
	for (const reflect::CDataTree& line : ParseJsonLines(migrated.Output))
	{
		modelSummaries += JsonText(line, "kind") == "summary" && JsonText(line, "step") == "model-materials"
				&& JsonInt(line, "changed") == 0 && JsonText(line, "complete") == "true"
				&& JsonText(line, "recorded") == "true"
			? 1u
			: 0u;
	}
	EXPECT_EQ(modelSummaries, 1u) << migrated.Output.CStr();
	// A step that migrates per kind lists its parts in its summary, each with its own counts; the others have none.
	const auto parts = [] (FStringView Output, FStringView Step)
	{
		FString text;
		for (const reflect::CDataTree& line : ParseJsonLines(Output))
		{
			if (JsonText(line, "kind") != "summary" || JsonText(line, "step") != Step)
			{
				continue;
			}
			for (const reflect::SDataChild& part : line.Find("parts").GetChildren())
			{
				const auto value = [&part] (FStringView Key)
				{
					return FString(part.Value.Find(Key).AsText().value_or("?"));
				};
				text.AppendFormat(
					"{} changed={} refused={} complete={} recorded={} skipped={}\n", value("part"), value("changed"),
					value("refused"), value("complete"), value("recorded"), value("skipped"));
			}
		}
		return text;
	};
	EXPECT_EQ(
		parts(migrated.Output, "documents"),
		"documents.material changed=1 refused=0 complete=true recorded=true skipped=false\n"
		"documents.input changed=0 refused=0 complete=true recorded=true skipped=false\n")
		<< migrated.Output.CStr();
	EXPECT_EQ(parts(migrated.Output, "material-refs"), "") << migrated.Output.CStr();
	const test::SProcessResult again = RunOnProject({ "migrate", "--all", "--json" });
	ASSERT_EQ(again.ExitCode, 0) << again.Output.CStr() << again.Errors.CStr();
	EXPECT_EQ(
		parts(again.Output, "documents"),
		"documents.material changed=0 refused=0 complete=true recorded=true skipped=true\n"
		"documents.input changed=0 refused=0 complete=true recorded=true skipped=true\n")
		<< again.Output.CStr();
	const test::SProcessResult text = RunOnProject({ "migrate", "--all" });
	ASSERT_EQ(text.ExitCode, 0) << text.Output.CStr() << text.Errors.CStr();
	EXPECT_TRUE(text.Output.Contains("  documents.material: already recorded")) << text.Output.CStr();
	EXPECT_TRUE(text.Output.Contains("  documents.input: already recorded")) << text.Output.CStr();
	const test::SProcessResult named = RunOnProject({ "migrate", "documents" });
	ASSERT_EQ(named.ExitCode, 0) << named.Output.CStr() << named.Errors.CStr();
	EXPECT_TRUE(named.Output.Contains("  documents.material: 0 file(s) written, 0 refused, recorded before"))
		<< named.Output.CStr();
	EXPECT_TRUE(named.Output.Contains("  documents.input: 0 file(s) written, 0 refused, recorded before"))
		<< named.Output.CStr();

	const test::SProcessResult owner = RunOnProject({ "validate", "--json" });
	EXPECT_EQ(owner.ExitCode, 0) << "warnings pass without --ci: " << owner.Output.CStr() << owner.Errors.CStr();
	EXPECT_EQ(count(owner.Output, "problem", "META001") + count(owner.Output, "problem", "MIG001"), 0u)
		<< owner.Output.CStr();

	// Lost, then fixed from the verified copy; hand-edited, then resaved.
	const FString grassMeta = read(grass);
	std::error_code ec;
	std::filesystem::remove(stone, ec);
	WriteText(grass, grassMeta.Replace("FormatVersion: 1\n", "") + "FormatVersion: 1\n");
	const test::SProcessResult fixed = RunOnProject({ "fix", "--json" });
	EXPECT_EQ(fixed.ExitCode, 0) << fixed.Output.CStr() << fixed.Errors.CStr();
	EXPECT_EQ(read(stone), stoneMeta) << "restored byte for byte: " << fixed.Output.CStr();
	EXPECT_EQ(count(fixed.Output, "problem", "META005"), 1u) << "what remains: " << fixed.Output.CStr();
	const test::SProcessResult resaved = RunOnProject({ "resave", "--metas", "--json" });
	EXPECT_EQ(resaved.ExitCode, 0) << resaved.Output.CStr() << resaved.Errors.CStr();
	EXPECT_EQ(read(grass), grassMeta);

	// status detects each mount's provider: the project made a repository just now (an unborn HEAD is one) names Git.
	const std::filesystem::path git = platform::FindOnPath("git");
	const FStringView provider = git.empty() ? FStringView("None") : FStringView("Git");
	if (!git.empty())
	{
		ASSERT_EQ(test::RunGit(git, ProjectDir, { "init", "-q" }).ExitCode, 0);
	}
	const test::SProcessResult status = RunOnProject({ "status", "--json" });
	ASSERT_EQ(status.ExitCode, 0) << status.Errors.CStr();
	bool bMount = false;
	for (const reflect::CDataTree& line : ParseJsonLines(status.Output))
	{
		if (JsonText(line, "kind") == "mount" && JsonText(line, "mount") == "/Project")
		{
			bMount = JsonText(line, "provider") == provider && JsonInt(line, "pendingMetas") == 0;
		}
	}
	EXPECT_TRUE(bMount) << "provider " << FString(provider).CStr() << ": " << status.Output.CStr();

	const test::SProcessResult explained = RunOnProject({ "explain", "/Project/Textures/Камінь.png", "--json" });
	ASSERT_EQ(explained.ExitCode, 0) << explained.Errors.CStr();
	const std::vector<reflect::CDataTree> lines = ParseJsonLines(explained.Output);
	ASSERT_EQ(lines.size(), 1u) << explained.Output.CStr();
	EXPECT_EQ(JsonText(lines[0], "meta.file"), "Content/Textures/Камінь.png.meta");
	EXPECT_EQ(JsonText(lines[0], "meta.state"), "Paired");
	EXPECT_TRUE(stoneMeta.Contains("Guid: " + JsonText(lines[0], "meta.guid") + "\n")) << explained.Output.CStr();
}

// fix prints each planned repair as what became of it: a metaless source whose meta cannot be written (a directory holds
// its name, so the writer's step fails) is a CreateMeta whose {"kind":"repair"} line says "refused" with no GUID, the text
// line says so too, and the summary counts it as refused, not repaired; nothing is written.
TEST_F(AssetToolRegistryTest, FixPrintsARefusedRepairAsRefused)
{
	const std::filesystem::path meta = ProjectDir / FStringView("Content/Textures/Камінь.png.meta").ToPath();
	std::error_code ec;
	std::filesystem::remove(meta, ec);
	ASSERT_TRUE(std::filesystem::create_directory(meta, ec)) << FString::FromUtf8Lossy(ec.message()).CStr();
	const test::SProcessResult fixed = RunOnProject({ "fix", "--json" });
	const test::SProcessResult text = RunOnProject({ "fix" });

	EXPECT_EQ(fixed.ExitCode, 1) << fixed.Output.CStr() << fixed.Errors.CStr();
	uint32 repairs = 0u;
	for (const reflect::CDataTree& line : ParseJsonLines(fixed.Output))
	{
		if (JsonText(line, "kind") == "repair")
		{
			++repairs;
			EXPECT_EQ(JsonText(line, "action"), "CreateMeta");
			EXPECT_EQ(JsonText(line, "path"), "/Project/Textures/Камінь.png");
			EXPECT_EQ(JsonText(line, "outcome"), "refused") << fixed.Output.CStr();
			EXPECT_EQ(JsonText(line, "guid"), "") << fixed.Output.CStr();
		}
		if (JsonText(line, "kind") == "summary")
		{
			EXPECT_EQ(JsonInt(line, "repaired"), 0) << fixed.Output.CStr();
			EXPECT_EQ(JsonInt(line, "refused"), 1) << fixed.Output.CStr();
		}
	}
	EXPECT_EQ(repairs, 1u) << fixed.Output.CStr();
	EXPECT_TRUE(text.Output.Contains("(refused: its operation failed)")) << text.Output.CStr();
	EXPECT_FALSE(text.Output.Contains("VCS002")) << text.Output.CStr();
	EXPECT_TRUE(std::filesystem::is_directory(meta));
}

// Two copies get GUIDs of their own in one operation, while another program has the meta of the first one open: the operation
// fails, and nothing is written. fix says so, and not VCS002: no version control system has refused anything.
TEST_F(AssetToolRegistryTest, FixSaysOfARefusedRepairThatItsOperationFailed)
{
	const std::filesystem::path content = ProjectDir / "Content";
	std::error_code ec;
	std::filesystem::copy(content / "Textures", content / "Textures2", std::filesystem::copy_options::recursive, ec);
	ASSERT_FALSE(ec) << ec.message();
	const std::filesystem::path meta = content / FStringView("Textures2/Камінь.png.meta").ToPath();
	const std::optional<FString> before = platform::ReadFileText(meta);
	const HANDLE holder = CreateFileW(
		meta.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	ASSERT_NE(holder, INVALID_HANDLE_VALUE);
	const test::SProcessResult text = RunOnProject({ "fix" });
	const test::SProcessResult json = RunOnProject({ "fix", "--json" });
	CloseHandle(holder);

	EXPECT_EQ(text.ExitCode, 1) << text.Output.CStr() << text.Errors.CStr();
	for (const FStringView path : { "/Project/Textures2/Камінь.png.meta", "/Project/Textures2/Трава.png.meta" })
	{
		EXPECT_TRUE(text.Output.Contains(FString(path) + "  (refused: its operation failed)")) << text.Output.CStr();
	}
	const std::vector<FStringView> lines = SplitLines(text.Output);
	EXPECT_NE(std::find(lines.begin(), lines.end(), "Repaired 0, refused 2"), lines.end()) << text.Output.CStr();
	EXPECT_FALSE(text.Output.Contains("VCS002")) << text.Output.CStr();
	EXPECT_TRUE(text.Output.Contains("another program has '/Project/Textures2/Камінь.png.meta' open"))
		<< text.Output.CStr();
	uint32 repairs = 0u;
	for (const reflect::CDataTree& line : ParseJsonLines(json.Output))
	{
		if (JsonText(line, "kind") == "repair")
		{
			++repairs;
			EXPECT_EQ(JsonText(line, "outcome"), "refused");
			EXPECT_EQ(JsonText(line, "reason"), "its operation failed");
		}
	}
	EXPECT_EQ(repairs, 2u) << json.Output.CStr();
	EXPECT_EQ(platform::ReadFileText(meta), before);
}

// The same operation stops halfway where the folder of the second copy takes no new file, which nothing can ask beforehand: a
// write puts a temporary file beside its target. Then a part is written, fix says that the next run finishes it, and it does.
TEST_F(AssetToolRegistryTest, FixSaysOfARepairThatStoppedHalfwayThatTheNextRunFinishesIt)
{
	const std::filesystem::path content = ProjectDir / "Content";
	const std::array<std::filesystem::path, 2u> files = { "Rock.png", std::filesystem::path("Skins") / "Skin.png" };
	static constexpr FStringLiteral kGuids[] = {
		"8f3b405c6d7e4f809b1c2d3e4f506172", "904c516d7e8f40918c2d3e4f50617283"
	};
	std::array<std::filesystem::path, 2u> metas;
	for (size_t i = 0u; i < files.size(); ++i)
	{
		WritePng(content / "Twins" / files[i], 32u + static_cast<uint32>(i));
		std::filesystem::path name = files[i];
		name += ".meta";
		WriteText(content / "Twins" / name, FString::Format("FormatVersion: 1\nGuid: {}\n", kGuids[i]));
		metas[i] = content / "Twins2" / name;
	}
	std::error_code ec;
	std::filesystem::copy(content / "Twins", content / "Twins2", std::filesystem::copy_options::recursive, ec);
	ASSERT_FALSE(ec) << ec.message();
	const auto isWritten = [&metas] (size_t Index)
	{
		return !platform::ReadFileText(metas[Index]).value_or(FString()).Contains(kGuids[Index]);
	};
	const auto runIcacls = [&content] (const std::vector<FString>& Change)
	{
		std::vector<FString> arguments = { FString::FromPath(content / "Twins2" / "Skins") };
		arguments.insert(arguments.end(), Change.begin(), Change.end());
		const std::filesystem::path windows = platform::GetEnvironmentPath("SystemRoot");
		return test::RunProcess(windows / "System32" / "icacls.exe", arguments).ExitCode;
	};
	// Everyone, by the SID, which has the same text in every language: no new file in the folder.
	ASSERT_EQ(runIcacls({ "/deny", "*S-1-1-0:(WD)" }), 0);
	const test::SProcessResult halfway = RunOnProject({ "fix", "--json" });
	ASSERT_EQ(runIcacls({ "/remove:d", "*S-1-1-0" }), 0);

	EXPECT_EQ(halfway.ExitCode, 1) << halfway.Output.CStr() << halfway.Errors.CStr();
	uint32 repairs = 0u;
	for (const reflect::CDataTree& line : ParseJsonLines(halfway.Output))
	{
		if (JsonText(line, "kind") == "repair")
		{
			++repairs;
			EXPECT_EQ(JsonText(line, "outcome"), "refused") << JsonText(line, "path").CStr();
			EXPECT_EQ(JsonText(line, "reason"), "its operation stopped halfway, and the next run finishes it");
		}
		else if (JsonText(line, "kind") == "summary")
		{
			EXPECT_EQ(JsonInt(line, "repaired"), 0);
			EXPECT_EQ(JsonInt(line, "refused"), 2);
		}
	}
	EXPECT_GE(repairs, 2u) << halfway.Output.CStr();
	EXPECT_TRUE(isWritten(0u)) << halfway.Output.CStr();
	EXPECT_FALSE(isWritten(1u)) << halfway.Output.CStr();

	const test::SProcessResult finished = RunOnProject({ "fix" });
	EXPECT_EQ(finished.ExitCode, 0) << finished.Output.CStr() << finished.Errors.CStr();
	EXPECT_TRUE(isWritten(1u)) << finished.Output.CStr();
}

// A verb that was killed in the middle of a move, and the next one: it says what it finishes, and finishes it. Once somebody
// has put the files back, by `git reset --hard` for one, a person decides: every verb says so, validate and the hook's run
// of it end with 1, and fix --retry and fix --abandon are the two ways on.
TEST_F(AssetToolRegistryTest, AnOperationThatWasInterruptedIsFinishedOnlyWhileNobodyHasPutItsFilesBack)
{
	const std::filesystem::path content = ProjectDir / "Content";
	static constexpr FStringLiteral kFiles[] = { "a.png", "a.png.meta", "b.png", "b.png.meta" };
	WritePng(content / "Loose" / "a.png", 65u);
	WritePng(content / "Loose" / "b.png", 66u);
	WriteText(content / "Loose" / "a.png.meta", "FormatVersion: 1\nGuid: a14c516d7e8f40918c2d3e4f50617283\n");
	WriteText(content / "Loose" / "b.png.meta", "FormatVersion: 1\nGuid: b14c516d7e8f40918c2d3e4f50617283\n");
	const auto count = [&content] (FStringView Folder)
	{
		return std::ranges::count_if(
			kFiles,
			[&] (FStringView File) { return std::filesystem::exists(content / Folder.ToPath() / File.ToPath()); });
	};
	const assets::CMountTable mounts = test::meta::ResolveMounts(
		paths::GetEngineDir(), paths::GetEngineContentDir(), paths::GetEngineConfigPath().parent_path(), ProjectDir);
	const auto interrupt = [&]
	{
		std::error_code ec;
		std::filesystem::remove(content / "Stock", ec);   // a folder that is there is no step
		std::vector<assets::SAssetOpStep> steps = {
			test::meta::PathStep(assets::EAssetOpStep::MakeFolder, "/Project/Stock")
		};
		for (const FStringView file : kFiles)
		{
			steps.push_back(test::meta::FileStep(
				assets::EAssetOpStep::Move, FString::Format("/Project/Loose/{}", file),
				platform::ReadFileText(content / "Loose" / file.ToPath()).value_or(FString()),
				FString::Format("/Project/Stock/{}", file)));
		}
		steps.push_back(test::meta::PathStep(assets::EAssetOpStep::RemoveEmptyFolder, "/Project/Loose"));
		assets::SAssetWriterDesc desc;
		desc.Mounts = &mounts;
		desc.OwnerRoot = ProjectDir;
		desc.bHoldsLock = true;
		assets::CAssetWriter writer(std::move(desc));
		writer.SetStopAfterStepForTest(3u);   // the folder, a.png and its meta
		EXPECT_NE(writer.Run(test::meta::MakeOp(std::move(steps))).Error, assets::EVcsError::None);
		EXPECT_EQ(count("Stock"), 2);
	};
	const auto putBack = [&content] (FStringView File)
	{
		std::error_code ec;
		std::filesystem::rename(content / "Stock" / File.ToPath(), content / "Loose" / File.ToPath(), ec);
		EXPECT_FALSE(ec) << ec.message();
	};
	constexpr FStringLiteral kWhat = "the move of /Project/Loose to /Project/Stock (4 files)";

	interrupt();
	const test::SProcessResult finished = RunOnProject({ "validate" });
	EXPECT_EQ(finished.ExitCode, 0) << finished.Output.CStr() << finished.Errors.CStr();
	EXPECT_TRUE(finished.Errors.Contains(FString::Format("Finishing {} that an earlier run left unfinished", kWhat)))
		<< finished.Errors.CStr();
	EXPECT_EQ(count("Stock"), 4);

	platform::MakeFolder(content / "Loose");
	for (const FStringView file : kFiles)
	{
		putBack(file);
	}
	interrupt();
	putBack("a.png");
	putBack("a.png.meta");
	const auto expectWaits = [&] (const std::vector<FString>& Arguments, int32 ExitCode)
	{
		SCOPED_TRACE(Arguments.back().CStr());
		const test::SProcessResult result = RunOnProject(Arguments);
		const FString said = result.Output + result.Errors;
		EXPECT_EQ(result.ExitCode, ExitCode) << said.CStr();
		EXPECT_TRUE(said.Contains(
			"The move of /Project/Loose to /Project/Stock (4 files) is not finished: the files that it had moved are back at "
			"their old place."))
			<< said.CStr();
		EXPECT_TRUE(said.Contains("\"assets fix --retry\"")) << said.CStr();
		EXPECT_TRUE(said.Contains("\"assets fix --abandon\"")) << said.CStr();
		EXPECT_FALSE(said.Contains("finishes it")) << said.CStr();
		EXPECT_FALSE(said.Contains("Finishing")) << said.CStr();
		EXPECT_FALSE(said.Contains("The next start")) << said.CStr();
		EXPECT_EQ(count("Loose"), 4);
	};
	expectWaits({ "validate" }, 1);
	expectWaits({ "validate", "--staged", "--quick", "--ci" }, 1);
	expectWaits({ "fix" }, 1);
	expectWaits({ "scan" }, 0);
	expectWaits({ "scan", "--ci" }, 0);
	expectWaits({ "status" }, 1);
	expectWaits({ "migrate", "metas" }, 1);
	expectWaits({ "delete", "/Project/Loose/b.png", "--dry-run" }, 1);
	expectWaits({ "move", "/Project/Loose/b.png", "/Project/Loose/c.png", "--dry-run" }, 1);
	expectWaits({ "move", "/Project/Loose/b.png", "/Project/Loose/c.png" }, 1);

	EXPECT_EQ(RunOnProject({ "fix", "--retry", "--abandon" }).ExitCode, 2);
	EXPECT_EQ(RunOnProject({ "fix", "--abandon", "/Project/Loose" }).ExitCode, 2);
	EXPECT_EQ(RunOnProject({ "fix", "--retry", "--ci" }).ExitCode, 2);
	EXPECT_EQ(count("Loose"), 4);

	const test::SProcessResult abandoned = RunOnProject({ "fix", "--abandon" });
	EXPECT_EQ(abandoned.ExitCode, 0) << abandoned.Output.CStr() << abandoned.Errors.CStr();
	EXPECT_TRUE(abandoned.Output.Contains(FString::Format("Abandoned {}: every file stays as it is", kWhat)))
		<< abandoned.Output.CStr();
	EXPECT_EQ(count("Loose"), 4);
	const test::SProcessResult none = RunOnProject({ "fix", "--retry" });
	EXPECT_EQ(none.ExitCode, 0) << none.Errors.CStr();
	EXPECT_TRUE(none.Output.Contains("Nothing is unfinished in /Project")) << none.Output.CStr();

	interrupt();
	putBack("a.png");
	putBack("a.png.meta");
	const test::SProcessResult retried = RunOnProject({ "fix", "--retry", "--json" });
	EXPECT_EQ(retried.ExitCode, 0) << retried.Output.CStr() << retried.Errors.CStr();
	const std::vector<reflect::CDataTree> lines = ParseJsonLines(retried.Output);
	ASSERT_EQ(lines.size(), 1u) << retried.Output.CStr();
	EXPECT_EQ(JsonText(lines[0], "outcome"), "finished");
	EXPECT_EQ(JsonText(lines[0], "operation"), kWhat);
	EXPECT_EQ(count("Stock"), 4);
	EXPECT_EQ(RunOnProject({ "validate" }).ExitCode, 0);
}

// Whoever ends an operation whose process died loses no file of it that git may have taken since: the verb puts it back, and
// says so.
TEST_F(AssetToolRegistryTest, AnOperationThatIsAbandonedGivesBackWhatIsGone)
{
	const std::filesystem::path git = platform::FindOnPath("git");
	if (git.empty())
	{
		GTEST_SKIP() << "no git.exe on PATH";
	}
	ASSERT_EQ(test::RunGit(git, ProjectDir, { "init", "-q" }).ExitCode, 0);
	const assets::CMountTable mounts = test::meta::ResolveMounts(
		paths::GetEngineDir(), paths::GetEngineContentDir(), paths::GetEngineConfigPath().parent_path(), ProjectDir);
	assets::SAssetWriterDesc desc;
	desc.Mounts = &mounts;
	desc.OwnerRoot = ProjectDir;
	desc.bHoldsLock = true;
	assets::CAssetWriter writer(std::move(desc));
	writer.SetStopAfterStepForTest(1u);
	EXPECT_NE(
		writer.Run(test::meta::MakeOp({
			test::meta::WriteStep("/Project/Нотатки.txt", "текст"), test::meta::WriteStep("/Project/z.txt", "z")
		})).Error,
		assets::EVcsError::None);
	const std::filesystem::path notes = ProjectDir / "Content" / FStringView("Нотатки.txt").ToPath();
	ASSERT_TRUE(platform::RemoveFile(notes));

	const test::SProcessResult abandoned = RunOnProject({ "fix", "--abandon" });
	EXPECT_EQ(abandoned.ExitCode, 0) << abandoned.Output.CStr() << abandoned.Errors.CStr();
	EXPECT_TRUE(abandoned.Output.Contains("'/Project/Нотатки.txt' was gone, and was put back"))
		<< abandoned.Output.CStr();
	EXPECT_TRUE(
		abandoned.Output.Contains("Abandoned the operation \"test\" (2 files): 1 file that was gone was put back"))
		<< abandoned.Output.CStr();
	EXPECT_EQ(platform::ReadFileText(notes).value_or(FString()), "текст");
}

// `git clean` leaves the file alone that a copy is written into, and takes the original and the copies that had their names: both
// verbs give the last one the place that it was made for, and no temporary file stays.
TEST_F(AssetToolRegistryTest, TheLastCopyOfAFileOutlivesItsOperation)
{
	const std::filesystem::path git = platform::FindOnPath("git");
	if (git.empty())
	{
		GTEST_SKIP() << "no git.exe on PATH";
	}
	WriteText(ProjectDir / ".gitignore", "Local/\n.*.tmp\n");
	ASSERT_EQ(test::RunGit(git, ProjectDir, { "init", "-q" }).ExitCode, 0);
	ASSERT_EQ(test::RunGit(git, ProjectDir, { "add", "--all" }).ExitCode, 0);
	ASSERT_EQ(test::RunGit(git, ProjectDir, { "commit", "-q", "-m", "A project" }).ExitCode, 0);
	const std::filesystem::path content = ProjectDir / "Content";
	const assets::CMountTable mounts = test::meta::ResolveMounts(
		paths::GetEngineDir(), paths::GetEngineContentDir(), paths::GetEngineConfigPath().parent_path(), ProjectDir);
	const auto countFiles = [&content]
	{
		return std::ranges::count_if(
			std::filesystem::recursive_directory_iterator(content),
			[] (const std::filesystem::directory_entry& Entry) { return Entry.is_regular_file(); });
	};
	const ptrdiff_t before = countFiles();
	for (const FStringView verb : { "--retry", "--abandon" })
	{
		SCOPED_TRACE(FString(verb).CStr());
		WriteText(content / "Loose" / "a.txt", "one");
		WriteText(content / "Loose" / "b.txt", "two");
		assets::CGitVcsProvider provider;
		ASSERT_TRUE(provider.Detect(FString::FromPath(content)));
		assets::SAssetWriterDesc desc;
		desc.Mounts = &mounts;
		desc.Providers = { { assets::ProjectMountId, &provider } };
		desc.OwnerRoot = ProjectDir;
		desc.bHoldsLock = true;
		assets::CAssetWriter writer(std::move(desc));
		writer.SetStopInCopyForTest(2u, {}, true);
		EXPECT_NE(
			writer.Run(test::meta::MakeOp({
				test::meta::PathStep(assets::EAssetOpStep::MakeFolder, "/Project/Loose2"),
				test::meta::CopyStep("/Project/Loose/a.txt", "/Project/Loose2/a.txt", "one"),
				test::meta::CopyStep("/Project/Loose/b.txt", "/Project/Loose2/b.txt", "two")
			})).Error,
			assets::EVcsError::None);
		ASSERT_EQ(test::RunGit(git, ProjectDir, { "clean", "-qfd" }).ExitCode, 0);
		ASSERT_EQ(countFiles(), before + 1) << "all but the temporary file";

		const test::SProcessResult ended = RunOnProject({ FString("fix"), FString(verb) });
		EXPECT_EQ(ended.ExitCode, 0) << ended.Output.CStr() << ended.Errors.CStr();
		EXPECT_EQ(platform::ReadFileText(content / "Loose2" / "a.txt").value_or(FString()), "one");
		EXPECT_EQ(platform::ReadFileText(content / "Loose2" / "b.txt").value_or(FString()), "two");
		EXPECT_EQ(countFiles(), before + 2);
		ASSERT_EQ(test::RunGit(git, ProjectDir, { "clean", "-qfd" }).ExitCode, 0);
	}
}

// What only an undo folder has is a row of `fix` and of `validate` for as long as it is there, and no file of a commit.
TEST_F(AssetToolRegistryTest, AnUndoFolderThatStaysIsARowOfEachRun)
{
	const std::filesystem::path folder = assets::GetUndoFolder(ProjectDir, assets::SGuid::NewRandom());
	const FString name = FString::FromPath(folder.lexically_relative(ProjectDir), EPathStyle::Generic);
	WriteText(folder / "4", "text");
	WriteText(folder / "only-here.txt", "These files are nowhere else.\n4\tContent/Notes/a.txt\n");
	const FString row = FString::Format(
		"/Project/Notes/a.txt ({}): '{}' stays: it has the only copy of 'Content/Notes/a.txt'", name, name);
	const auto countRows = [&row] (FStringView Text)
	{
		uint32 count = 0u;
		for (uint32 at = Text.Find(row); at != FStringView::NotFound; at = Text.Find(row, at + 1u))
		{
			++count;
		}
		return count;
	};
	for (const FStringView verb : { "validate", "fix", "validate" })
	{
		SCOPED_TRACE(FString(verb).CStr());
		const test::SProcessResult result = RunOnProject({ FString(verb) });
		EXPECT_EQ(result.ExitCode, 0) << result.Output.CStr() << result.Errors.CStr();
		EXPECT_EQ(countRows(result.Output), 1u) << result.Output.CStr() << result.Errors.CStr();
	}
	const test::SProcessResult limited = RunOnProject({ "validate", "/Project/Notes/нотатки.txt" });
	EXPECT_EQ(countRows(limited.Output), 0u) << limited.Output.CStr();

	WriteText(ProjectDir / "Content" / "Notes" / "a.txt", "text");
	EXPECT_EQ(countRows(RunOnProject({ "validate" }).Output), 0u);
	EXPECT_TRUE(std::filesystem::exists(folder)) << "validate removes nothing";
	EXPECT_EQ(countRows(RunOnProject({ "fix" }).Output), 0u);
	EXPECT_FALSE(std::filesystem::exists(folder));
}

// The verb of a retry sends whoever has run `git stash -u` meanwhile to `git stash pop`, and names what it had to leave.
TEST_F(AssetToolRegistryTest, ARetryWaitsForTheStashToBeEmptyAndNamesWhatItLeft)
{
	const std::filesystem::path git = platform::FindOnPath("git");
	if (git.empty())
	{
		GTEST_SKIP() << "no git.exe on PATH";
	}
	WriteText(ProjectDir / ".gitignore", "Local/\n");
	ASSERT_EQ(test::RunGit(git, ProjectDir, { "init", "-q" }).ExitCode, 0);
	ASSERT_EQ(test::RunGit(git, ProjectDir, { "add", "--all" }).ExitCode, 0);
	ASSERT_EQ(test::RunGit(git, ProjectDir, { "commit", "-q", "-m", "A project" }).ExitCode, 0);
	const std::filesystem::path content = ProjectDir / "Content";
	std::vector<assets::SAssetOpStep> steps = {
		test::meta::PathStep(assets::EAssetOpStep::MakeFolder, "/Project/Stock")
	};
	for (const FStringView name : { "a.txt", "b.txt", "c.txt" })
	{
		WriteText(content / "Loose" / name.ToPath(), name);
		steps.push_back(test::meta::FileStep(
			assets::EAssetOpStep::Move, FString::Format("/Project/Loose/{}", name), name,
			FString::Format("/Project/Stock/{}", name)));
	}
	const assets::CMountTable mounts = test::meta::ResolveMounts(
		paths::GetEngineDir(), paths::GetEngineContentDir(), paths::GetEngineConfigPath().parent_path(), ProjectDir);
	assets::SAssetWriterDesc desc;
	desc.Mounts = &mounts;
	desc.OwnerRoot = ProjectDir;
	desc.bHoldsLock = true;
	assets::CAssetWriter writer(std::move(desc));
	writer.SetStopAfterStepForTest(2u);   // the folder and a.txt
	EXPECT_NE(writer.Run(test::meta::MakeOp(std::move(steps))).Error, assets::EVcsError::None);
	ASSERT_TRUE(std::filesystem::exists(content / "Stock" / "a.txt"));
	ASSERT_EQ(test::RunGit(git, ProjectDir, { "stash", "push", "-q", "-u" }).ExitCode, 0);
	ASSERT_FALSE(std::filesystem::exists(content / "Stock" / "a.txt"));

	const test::SProcessResult refused = RunOnProject({ "fix", "--retry" });
	const FString said = refused.Output + refused.Errors;
	EXPECT_EQ(refused.ExitCode, 1) << said.CStr();
	EXPECT_TRUE(said.Contains(
		"The move of 3 assets in /Project/Loose to /Project/Stock (3 files) is not finished: 3 of 3 files are in Git's "
		"stash: take them out first (git stash pop), then retry. \"Retry\""))
		<< said.CStr();
	EXPECT_TRUE(said.Contains("\"assets fix --abandon\"")) << said.CStr();

	ASSERT_EQ(test::RunGit(git, ProjectDir, { "stash", "pop", "-q" }).ExitCode, 0);
	ASSERT_TRUE(platform::RemoveFile(content / "Loose" / "b.txt"));
	const test::SProcessResult retried = RunOnProject({ "fix", "--retry" });
	EXPECT_EQ(retried.ExitCode, 1) << retried.Output.CStr() << retried.Errors.CStr();
	EXPECT_TRUE(retried.Output.Contains("  '/Project/Loose/b.txt' was left as it is: it is gone"))
		<< retried.Output.CStr();
	EXPECT_TRUE(retried.Output.Contains(
		"Finished the move of 3 assets in /Project/Loose to /Project/Stock (3 files): 1 file was left as it is"))
		<< retried.Output.CStr();
	EXPECT_TRUE(std::filesystem::exists(content / "Stock" / "a.txt"));
	EXPECT_TRUE(std::filesystem::exists(content / "Stock" / "c.txt"));
}

// validate --staged, the pre-commit hook's check 6, over what a commit stages outside every mount's content, which the
// mounts' providers (rooted at Content/) never list: the project's own Config/Assets.yml brings in its rule-file problems
// (CRLF: VCS001, an unknown key: RULE001, both named /Project), and a staged deletion of Schemas/Migrations.yml the root's
// MIG001; the same rule file broken on disk but not staged is not this commit's. Skipped without git on PATH.
TEST_F(AssetToolRegistryTest, ValidateStagedSeesAStagedRuleFileAndMigrationsFileOutsideTheContent)
{
	const std::filesystem::path git = platform::FindOnPath("git");
	if (git.empty())
	{
		GTEST_SKIP() << "no git.exe on PATH";
	}
	ASSERT_EQ(test::RunGit(git, ProjectDir, { "init", "-q" }).ExitCode, 0);
	ASSERT_EQ(test::RunGit(git, ProjectDir, { "add", "--all" }).ExitCode, 0);
	ASSERT_EQ(test::RunGit(git, ProjectDir, { "commit", "-q", "-m", "A project" }).ExitCode, 0);
	const auto count = [] (FStringView Output, FStringView Code)
	{
		uint32 found = 0u;
		for (const reflect::CDataTree& line : ParseJsonLines(Output))
		{
			found += JsonText(line, "kind") == "problem" && JsonText(line, "code") == Code
					&& JsonText(line, "subject") == "/Project"
				? 1u
				: 0u;
		}
		return found;
	};

	// CRLF in a rule file that loads (one that does not load holds no rules to check).
	WriteText(ProjectDir / "Config" / "Assets.yml", "FormatVersion: 1\r\n");
	const test::SProcessResult unstaged = RunOnProject({ "validate", "--staged", "--ci", "--json" });
	EXPECT_EQ(unstaged.ExitCode, 0) << unstaged.Output.CStr() << unstaged.Errors.CStr();
	EXPECT_EQ(count(unstaged.Output, "VCS001"), 0u) << "not staged: " << unstaged.Output.CStr();
	ASSERT_EQ(test::RunGit(git, ProjectDir, { "add", "--", "Config/Assets.yml" }).ExitCode, 0);
	const test::SProcessResult crlf = RunOnProject({ "validate", "--staged", "--ci", "--json" });
	EXPECT_EQ(crlf.ExitCode, 1) << crlf.Output.CStr() << crlf.Errors.CStr();
	EXPECT_EQ(count(crlf.Output, "VCS001"), 1u) << crlf.Output.CStr();
	EXPECT_EQ(count(crlf.Output, "MIG001"), 0u) << "Migrations.yml was not staged: " << crlf.Output.CStr();

	WriteText(ProjectDir / "Config" / "Assets.yml", "FormatVersion: 1\nNoSuchKey: 1\n");
	ASSERT_EQ(test::RunGit(git, ProjectDir, { "add", "--", "Config/Assets.yml" }).ExitCode, 0);
	const test::SProcessResult unknown = RunOnProject({ "validate", "--staged", "--ci", "--json" });
	EXPECT_EQ(unknown.ExitCode, 1) << unknown.Output.CStr() << unknown.Errors.CStr();
	EXPECT_GE(count(unknown.Output, "RULE001"), 1u) << unknown.Output.CStr();

	ASSERT_EQ(test::RunGit(git, ProjectDir, { "reset", "-q", "--hard" }).ExitCode, 0);
	ASSERT_EQ(test::RunGit(git, ProjectDir, { "rm", "-q", "--", "Schemas/Migrations.yml" }).ExitCode, 0);
	const test::SProcessResult deleted = RunOnProject({ "validate", "--staged", "--ci", "--json" });
	EXPECT_EQ(deleted.ExitCode, 1) << deleted.Output.CStr() << deleted.Errors.CStr();
	EXPECT_EQ(count(deleted.Output, "MIG001"), 1u) << deleted.Output.CStr();
	EXPECT_EQ(count(deleted.Output, "VCS001") + count(deleted.Output, "RULE001"), 0u) << deleted.Output.CStr();
}

// The MIG001 gate (design §14.8), on by default and named for these runs with -Assets:MigrationGate=1: in a project
// behind the engine every run that would write ends with exit code 1 and MIG001 before it takes the lock, validate
// --fix as well (its WriteOption), and writes nothing; a run that writes nothing goes on and reports MIG001 as an
// error inside the output its verb documents: scan --ci in its one --json object ("migration"), status as one more
// {"kind":"problems"} line; migrate runs and brings the project up to date, and then the same scan writes. Six
// launches.
TEST_F(AssetToolRegistryTest, AProjectBehindTheEngineIsWrittenOnlyByItsMigrationWhileTheGateIsOn)
{
	RemoveMetasAndMigrations();
	const FString gate = "-Assets:MigrationGate=1";
	const std::filesystem::path stone = ProjectDir / FStringView("Content/Textures/Камінь.png.meta").ToPath();

	const test::SProcessResult refused = RunOnProject({ "scan", gate, "--json" });
	EXPECT_EQ(refused.ExitCode, 1) << refused.Output.CStr() << refused.Errors.CStr();
	EXPECT_TRUE(refused.Output.Contains("\"exitCode\":1,\"code\":\"MIG001\",\"subject\":\"/Project\""))
		<< refused.Output.CStr();
	EXPECT_TRUE(refused.Errors.Contains("scan: MIG001 /Project is behind this engine")) << refused.Errors.CStr();
	EXPECT_TRUE(refused.Errors.Contains("migrate --all")) << refused.Errors.CStr();
	EXPECT_FALSE(WroteLocalAssets()) << "refused before the lock";

	const test::SProcessResult fix = RunOnProject({ "validate", "--fix", gate });
	EXPECT_EQ(fix.ExitCode, 1) << fix.Output.CStr() << fix.Errors.CStr();
	EXPECT_TRUE(fix.Errors.Contains("validate: MIG001")) << fix.Errors.CStr();
	EXPECT_FALSE(std::filesystem::exists(stone)) << "--fix writes, so it is refused";

	const test::SProcessResult readOnly = RunOnProject({ "scan", "--ci", gate, "--json" });
	EXPECT_EQ(readOnly.ExitCode, 1) << readOnly.Output.CStr() << readOnly.Errors.CStr();
	const std::vector<reflect::CDataTree> scanLines = ParseJsonLines(readOnly.Output);
	ASSERT_EQ(scanLines.size(), 1u) << "scan --json is one line, MIG001 or not: " << readOnly.Output.CStr();
	EXPECT_EQ(JsonText(scanLines[0], "verb"), "scan");
	EXPECT_TRUE(JsonText(scanLines[0], "migration").StartsWith("/Project is behind this engine"))
		<< readOnly.Output.CStr();
	EXPECT_GE(JsonInt(scanLines[0], "errors"), 1) << readOnly.Output.CStr();
	EXPECT_FALSE(WroteLocalAssets()) << "a read-only scan writes nothing";

	// status: MIG001 is one of its problems by code (the lifecycle's), counted in its summary's errors.
	const test::SProcessResult status = RunOnProject({ "status", gate, "--json" });
	EXPECT_EQ(status.ExitCode, 1) << status.Output.CStr() << status.Errors.CStr();
	uint32 mig001 = 0u;
	for (const reflect::CDataTree& line : ParseJsonLines(status.Output))
	{
		const FString kind = JsonText(line, "kind");
		// M9c decision 41 added the tools section: "tools", and one "importerUnavailable" per record registered without its importer.
		EXPECT_TRUE(
			kind == "scan" || kind == "mount" || kind == "problems" || kind == "unclaimed" || kind == "ddc"
			|| kind == "tools" || kind == "importerUnavailable" || kind == "summary")
			<< "status sends only the kinds it documents: " << kind.CStr();
		if (kind == "problems" && JsonText(line, "code") == "MIG001")
		{
			++mig001;
			EXPECT_EQ(JsonText(line, "severity"), "error");
			EXPECT_EQ(JsonText(line, "source"), "Lifecycle");
			EXPECT_EQ(JsonInt(line, "count"), 1);
		}
		if (kind == "summary")
		{
			EXPECT_GE(JsonInt(line, "errors"), 1);
		}
	}
	EXPECT_EQ(mig001, 1u) << status.Output.CStr();
	EXPECT_FALSE(WroteLocalAssets()) << "status writes nothing";

	const test::SProcessResult migrated = RunOnProject({ "migrate", "--all", gate });
	ASSERT_EQ(migrated.ExitCode, 0) << migrated.Output.CStr() << migrated.Errors.CStr();
	EXPECT_TRUE(std::filesystem::exists(stone));
	EXPECT_TRUE(std::filesystem::exists(ProjectDir / "Schemas" / "Migrations.yml"));

	const test::SProcessResult scanned = RunOnProject({ "scan", gate, "--json" });
	EXPECT_EQ(scanned.ExitCode, 0) << scanned.Output.CStr() << scanned.Errors.CStr();
	const std::vector<reflect::CDataTree> scannedLines = ParseJsonLines(scanned.Output);
	ASSERT_EQ(scannedLines.size(), 1u) << scanned.Output.CStr();
	EXPECT_EQ(JsonText(scannedLines[0], "migration"), "") << scanned.Output.CStr();
	EXPECT_TRUE(std::filesystem::exists(assets::GetRegistrySnapshotPath(ProjectDir)));
}

// scan --engine is the engine's owner: it writes Engine.snapshot under its own engine checkout, never a project's.
TEST_F(AssetToolRegistryTest, ScanWithEngineWritesTheEnginesSnapshot)
{
	const std::filesystem::path engine = Dir / FStringView("Рушій 引擎").ToPath();
	const std::filesystem::path engineTool = MakeScratchEngine(engine);
	ASSERT_FALSE(HasFailure());
	WritePng(engine / "Core" / "Content" / "Textures" / "Default.png", 4u);
	WriteText(
		engine / "Core" / "Content" / "Textures" / "Default.png.meta",
		"FormatVersion: 1\nGuid: 8f3b4a5c6d7e4f809a1b2c3d4e5f6071\n");
	const test::SProcessResult scanned =
		test::RunProcess(engineTool, std::vector<FString> { "--engine", "scan", "--json" }, Dir);
	ASSERT_EQ(scanned.ExitCode, 0) << scanned.Errors.CStr();
	const std::vector<reflect::CDataTree> lines = ParseJsonLines(scanned.Output);
	ASSERT_EQ(lines.size(), 1u) << scanned.Output.CStr();
	EXPECT_EQ(JsonText(lines[0], "owner"), "Engine");
	EXPECT_EQ(JsonInt(lines[0], "records"), 1);
	EXPECT_TRUE(std::filesystem::exists(assets::GetEngineSnapshotPath(engine)));
	EXPECT_TRUE(std::filesystem::exists(assets::GetProjectIdPath(engine)));
	EXPECT_FALSE(WroteLocalAssets());

	// A read verb with --engine reads /Engine alone.
	const test::SProcessResult dump =
		test::RunProcess(engineTool, std::vector<FString> { "--engine", "dump", "registry" }, Dir);
	ASSERT_EQ(dump.ExitCode, 0) << dump.Errors.CStr();
	EXPECT_TRUE(dump.Output.Contains("file /Engine/Textures/Default.png Asset")) << dump.Output.CStr();
	EXPECT_FALSE(dump.Output.Contains("mount /Project")) << dump.Output.CStr();
}

// Two machines agree on a new meta (design §4.2, §16.2 M4 "two fresh clones of a commit with a metaless PNG give
// byte-identical metas"): a repository whose project commits a texture without its meta, cloned twice to other paths,
// one clone with core.autocrlf=true as Git for Windows has it by default; `fix` in each derives the same GUID from the
// folded mount path, the file's bytes and the project's salt, so both metas have the same bytes, LF and canonical. Two
// launches. The project carries the .gitattributes every project gets (Templates/Common's, FRT.bat new): the CRLF clone
// checks the project file out CRLF, and the hashed rule file LF, as without it `fix` would refuse (VCS001); the PNG is
// binary either way.
TEST_F(AssetToolRegistryTest, TwoFreshClonesOfACommitGiveAMetalessFileByteIdenticalMetas)
{
	const std::filesystem::path git = platform::FindOnPath("git");
	if (git.empty())
	{
		GTEST_SKIP() << "git is not on PATH";
	}
	const std::filesystem::path origin = Dir / FStringView("Джерело").ToPath();
	const std::filesystem::path texture = FStringView("Content/Textures/Камінь.png").ToPath();
	WritePng(origin / texture, 16u);
	WriteText(origin / "Config" / "Assets.yml", "FormatVersion: 1\n");
	WriteText(
		origin / "Clone.frtproject",
		FString::Format("[Project]\nName=Clone\nEngine={}\n", FString::FromPath(paths::GetEngineDir())));
	test::meta::WriteCurrentMigrations(origin);
	std::error_code ec;
	ASSERT_TRUE(std::filesystem::copy_file(
		paths::GetEngineDir() / "Templates" / "Common" / ".gitattributes", origin / ".gitattributes", ec))
		<< ec.message();
	ASSERT_EQ(test::RunGit(git, origin, { "init", "-q" }).ExitCode, 0);
	ASSERT_EQ(test::RunGit(git, origin, { "add", "--all" }).ExitCode, 0);
	ASSERT_EQ(test::RunGit(git, origin, { "commit", "-q", "-m", "A texture without its meta" }).ExitCode, 0);

	std::vector<FString> metas;
	for (const auto& [name, autocrlf] :
		{ std::pair<FStringView, FStringView> { "Перший", "false" }, { "Другий 第二", "true" } })
	{
		const std::filesystem::path clone = Dir / name.ToPath();
		// Top-level, after RunGit's own core.autocrlf=false, so that the later one wins for clone's checkout; `clone -c`
		// keeps it in the clone's config for the git that `fix` runs.
		const FString setting = FString::Format("core.autocrlf={}", autocrlf);
		const test::SProcessResult cloned = test::RunGit(
			git, Dir,
			{
				"-c", setting, "clone", "-q", "--local", "-c", setting, FString::FromPath(origin),
				FString::FromPath(clone)
			});
		ASSERT_EQ(cloned.ExitCode, 0) << cloned.Errors.CStr();
		const std::optional<FString> projectFile = platform::ReadFileText(clone / "Clone.frtproject");
		const std::optional<FString> rules = platform::ReadFileText(clone / "Config" / "Assets.yml");
		ASSERT_TRUE(projectFile.has_value() && rules.has_value());
		EXPECT_EQ(projectFile->Contains("\r\n"), autocrlf == "true")
			<< "the clone checked its text out with " << setting.CStr();
		EXPECT_FALSE(rules->Contains("\r")) << "a hashed rule file is LF in every checkout (.gitattributes)";
		const test::SProcessResult fixed =
			Run({ "-Project=" + FString::FromPath(clone / "Clone.frtproject"), "fix" }, clone);
		ASSERT_EQ(fixed.ExitCode, 0) << fixed.Output.CStr() << fixed.Errors.CStr();
		const std::optional<std::vector<uint8>> bytes =
			platform::ReadFileBytesUncached(clone / (FString::FromPath(texture) + ".meta").ToPath());
		ASSERT_TRUE(bytes.has_value()) << "fix created the meta: " << fixed.Output.CStr();
		metas.emplace_back(
			FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size())));
	}
	EXPECT_EQ(metas[0], metas[1]);
	EXPECT_TRUE(metas[0].StartsWith("FormatVersion: 1\nGuid: ")) << metas[0].CStr();
	EXPECT_FALSE(metas[0].Contains("\r")) << metas[0].CStr();
}


// ---- The reflected types' verbs (M5) ----


namespace
{
/**
 * The scratch project with a game module: a copy of Core-TestGame as its module TestGame, in the project's binaries
 * where CGameModule::Load finds it, so the AssetTool child registers the test game's types (Core-Test/TestGame/TestGame.h)
 * under the module name TestGame. The test game exists in Debug and Development, as AssetTool does.
 */
class AssetToolTypesTest : public AssetToolTest
{
protected:
	virtual void SetUp () override
	{
		AssetToolTest::SetUp();
		if (IsSkipped() || HasFatalFailure())
		{
			return;
		}
		const std::filesystem::path built =
			test_game::GetModuleFile(test_game::GetTestBinariesDir(), test_game::ModuleName);
		ASSERT_TRUE(platform::Stat(built).has_value())
			<< "the test game is not built: " << FString::FromPath(built).CStr();
		const std::filesystem::path binaries = ProjectDir / "Binaries" / test_game::GetTestBinariesDir().filename();
		std::error_code ec;
		std::filesystem::create_directories(binaries, ec);
		std::filesystem::copy_file(
			built, test_game::GetModuleFile(binaries, GameModule), std::filesystem::copy_options::overwrite_existing,
			ec);
		ASSERT_FALSE(ec) << FString::FromUtf8Lossy(ec.message()).CStr();
		ASSERT_TRUE(platform::WriteFileText(
			ProjectFile,
			FString::Format(
				"[Project]\nName=AssetToolTest\nModule={}\nEngine={}\n", GameModule,
				FString::FromPath(paths::GetEngineDir()))));
	}

	test::SProcessResult RunOnProject (std::vector<FString> Arguments) const
	{
		Arguments.insert(Arguments.begin(), ProjectArgument());
		return Run(Arguments, ProjectDir);
	}

	[[nodiscard]] std::filesystem::path LockFile () const
	{
		return ProjectDir / reflect::GetSchemaLockPath(GameModule).ToPath();
	}

	static constexpr FStringLiteral GameModule = "TestGame";
};


// The one --json line of Lines whose Field is Value; a failure and an empty tree when there is none.
const reflect::CDataTree* FindJsonLine (
	const std::vector<reflect::CDataTree>& Lines,
	FStringView Field,
	FStringView Value)
{
	for (const reflect::CDataTree& line : Lines)
	{
		if (JsonText(line, Field) == Value)
		{
			return &line;
		}
	}
	ADD_FAILURE() << "no --json line with " << FString(Field).CStr() << " " << FString(Value).CStr();
	return nullptr;
}
}


// types lists Core's types and, with the game module loaded, the game's (each with its role, module, fields and computed
// tags), then the asset types; schema-lock --update writes the module's lock from the code, and schema-lock checks it:
// a field the lock holds and the code lost is TYPE002, exit 1, even through a CRLF checkout of the lock. Three launches.
TEST_F(AssetToolTypesTest, TypesListsTheGamesTypesAndTheSchemaLockCatchesAFieldTheCodeLost)
{
	const test::SProcessResult types = RunOnProject({ "types", "--json" });
	ASSERT_EQ(types.ExitCode, 0) << types.Errors.CStr();
	EXPECT_TRUE(types.Errors.IsEmpty()) << "the module loads, so nothing is missing: " << types.Errors.CStr();
	const std::vector<reflect::CDataTree> lines = ParseJsonLines(types.Output);
	if (const reflect::CDataTree* weapon = FindJsonLine(lines, "name", test_game::WeaponTypeName))
	{
		EXPECT_EQ(JsonText(*weapon, "kind"), "type");
		EXPECT_EQ(JsonText(*weapon, "typeKind"), "Struct");
		EXPECT_EQ(JsonText(*weapon, "role"), "DataAsset");
		EXPECT_EQ(JsonText(*weapon, "module"), GameModule);
		EXPECT_EQ(JsonText(*weapon, "fields.0.name"), "Damage");
		EXPECT_EQ(JsonText(*weapon, "fields.0.type"), "int32");
		EXPECT_EQ(JsonText(*weapon, "computedTags.0.key"), "DPS");
		EXPECT_EQ(JsonText(*weapon, "flags.0"), "") << "it has none";
	}
	if (const reflect::CDataTree* ammo = FindJsonLine(lines, "name", test_game::AmmoRowTypeName))
	{
		EXPECT_EQ(JsonText(*ammo, "role"), "TableRow");
		EXPECT_EQ(JsonText(*ammo, "flags.0"), "CookRowTags");
		EXPECT_EQ(JsonText(*ammo, "flags.1"), "");
	}
	if (const reflect::CDataTree* damage = FindJsonLine(lines, "name", test_game::DamageTypeName))
	{
		EXPECT_EQ(JsonText(*damage, "typeKind"), "Enum");
		EXPECT_EQ(JsonText(*damage, "entries.0"), "Kinetic");
	}
	if (const reflect::CDataTree* table = FindJsonLine(lines, "name", reflect::core_types::DataTableName))
	{
		EXPECT_EQ(JsonText(*table, "kind"), "type");
		EXPECT_EQ(JsonText(*table, "module"), "Core");
	}
	if (const reflect::CDataTree* dataAsset = FindJsonLine(lines, "name", "frt.DataAsset"))
	{
		EXPECT_EQ(JsonText(*dataAsset, "kind"), "assetType") << "an asset type with no reflected type of its name";
	}
	ASSERT_FALSE(lines.empty());
	EXPECT_EQ(JsonText(lines.back(), "kind"), "summary");
	EXPECT_EQ(JsonText(lines.back(), "gameModule"), GameModule);

	const test::SProcessResult update = RunOnProject({ "schema-lock", "--update", "--json" });
	ASSERT_EQ(update.ExitCode, 0) << update.Errors.CStr();
	const std::vector<reflect::CDataTree> updateLines = ParseJsonLines(update.Output);
	ASSERT_EQ(updateLines.size(), 1u) << update.Output.CStr();
	EXPECT_EQ(JsonText(updateLines[0], "state"), "written");
	EXPECT_EQ(JsonText(updateLines[0], "module"), GameModule);
	const std::optional<FString> written = platform::ReadFileText(LockFile());
	ASSERT_TRUE(written.has_value()) << FString::FromPath(LockFile()).CStr();
	EXPECT_FALSE(written->Contains('\r'));
	reflect::SSchemaLock lock;
	SDiagnostic error;
	ASSERT_TRUE(reflect::ParseSchemaLock(*written, lock, &error)) << error.Message.CStr();
	EXPECT_EQ(lock.Module, GameModule);
	const auto weaponType = std::find_if(
		lock.Types.begin(), lock.Types.end(),
		[] (const reflect::SSchemaLockType& Type) { return Type.Name == test_game::WeaponTypeName; });
	ASSERT_NE(weaponType, lock.Types.end()) << written->CStr();
	EXPECT_EQ(weaponType->Role, reflect::ETypeRole::DataAsset);
	for (const reflect::SSchemaLockType& type : lock.Types)
	{
		// TestGame.* and, since ABI 9, Test.Named (Core-Test/TestGame/TestGame.h).
		EXPECT_TRUE(type.Name.StartsWith("TestGame.") || type.Name == test_game::NamedTypeName)
			<< "only the module's own types: " << type.Name.CStr();
	}

	// A field the committed lock holds and the code no longer has, in a CRLF working copy of the lock.
	reflect::SSchemaLockField& gone = weaponType->Fields.emplace_back();
	gone.Name = "Gone";
	gone.Kinds = { reflect::EKind::Int32 };
	gone.Type = "int32";
	FString edited;
	ASSERT_TRUE(reflect::EmitSchemaLock(lock, edited, &error)) << error.Message.CStr();
	ASSERT_TRUE(platform::WriteFileText(LockFile(), edited.Replace("\n", "\r\n")));

	const test::SProcessResult check = RunOnProject({ "schema-lock", "--json" });
	EXPECT_EQ(check.ExitCode, 1) << check.Output.CStr() << check.Errors.CStr();
	const std::vector<reflect::CDataTree> checkLines = ParseJsonLines(check.Output);
	ASSERT_EQ(checkLines.size(), 2u) << check.Output.CStr();
	EXPECT_EQ(JsonText(checkLines[0], "kind"), "problem");
	EXPECT_EQ(JsonText(checkLines[0], "code"), "TYPE002");
	EXPECT_EQ(JsonText(checkLines[0], "severity"), "error");
	EXPECT_EQ(JsonText(checkLines[0], "subject"), "/Project");
	EXPECT_EQ(JsonText(checkLines[0], "file"), reflect::GetSchemaLockPath(GameModule));
	EXPECT_EQ(JsonText(checkLines[0], "field"), FString(test_game::WeaponTypeName) + ".Gone");
	EXPECT_EQ(JsonText(checkLines[1], "kind"), "lock");
	EXPECT_EQ(JsonText(checkLines[1], "state"), "broken");
	EXPECT_EQ(JsonInt(checkLines[1], "problems"), 1);
}

// Git left both sides of a merge in the lock: the check says at which line, and --update writes nothing over what nobody has
// looked at. A lock of another module is written over, and the note about it does not tell anybody to run what runs. (Fails when
// --update takes a lock that does not parse for one that the person gives up.)
TEST_F(AssetToolTypesTest, ASchemaLockWithMergeConflictsIsNotWrittenOver)
{
	const FString conflict = FString::Format(
		"FormatVersion: 1\nModule: {}\n<<<<<<< HEAD\nTypes: {{}}\n=======\nTypes:\n>>>>>>> гілка\n", GameModule);
	std::error_code ec;
	std::filesystem::create_directories(LockFile().parent_path(), ec);
	ASSERT_TRUE(platform::WriteFileText(LockFile(), conflict));
	const test::SProcessResult check = RunOnProject({ "schema-lock" });
	EXPECT_EQ(check.ExitCode, 1) << check.Output.CStr() << check.Errors.CStr();
	EXPECT_TRUE(check.Output.Contains("TYPE002") && check.Output.Contains("has merge conflicts (line 3)"))
		<< check.Output.CStr();
	EXPECT_TRUE(check.Output.Contains("the code is not checked against it")) << check.Output.CStr();

	const test::SProcessResult update = RunOnProject({ "schema-lock", "--update" });
	EXPECT_EQ(update.ExitCode, 1) << update.Output.CStr() << update.Errors.CStr();
	EXPECT_TRUE(update.Errors.Contains("has merge conflicts (line 3): resolve them first; nothing is written"))
		<< update.Errors.CStr();
	EXPECT_EQ(platform::ReadFileText(LockFile()).value_or(FString()), conflict);

	ASSERT_TRUE(platform::WriteFileText(LockFile(), "FormatVersion: 1\nModule: Other\nTypes: {}\n"));
	const test::SProcessResult other = RunOnProject({ "schema-lock", "--update" });
	EXPECT_EQ(other.ExitCode, 0) << other.Output.CStr() << other.Errors.CStr();
	EXPECT_TRUE(other.Errors.Contains("the lock is Other's, not ")) << other.Errors.CStr();
	EXPECT_FALSE((other.Output + other.Errors).Contains("schema-lock --update")) << other.Errors.CStr();
}

// The text and the Markdown that types prints show a type's own flags as its JSON does (the test above): a row type whose
// CookTag columns ship says so, a type without flags ends its line where it did. Two launches.
TEST_F(AssetToolTypesTest, TypesShowsATypesFlagsInTextAndInMarkdown)
{
	const test::SProcessResult text = RunOnProject({ "types" });
	ASSERT_EQ(text.ExitCode, 0) << text.Errors.CStr();
	const FString lines = text.Output.Replace("\r\n", "\n");
	EXPECT_TRUE(lines.Contains(
		FString::Format("\n  {}  Struct TableRow v1 {}, CookRowTags\n", test_game::AmmoRowTypeName, GameModule)))
		<< lines.CStr();
	EXPECT_TRUE(
		lines.Contains(FString::Format("\n  {}  Struct DataAsset v2 {}\n", test_game::WeaponTypeName, GameModule)))
		<< lines.CStr();

	const test::SProcessResult markdown = RunOnProject({ "types", "--markdown" });
	ASSERT_EQ(markdown.ExitCode, 0) << markdown.Errors.CStr();
	const FString page = markdown.Output.Replace("\r\n", "\n");
	EXPECT_TRUE(page.Contains(FString::Format(
		"\n## `{}`\n\nStruct, role TableRow, version 1, module {}; CookRowTags.", test_game::AmmoRowTypeName,
		GameModule)))
		<< page.CStr();
	EXPECT_TRUE(page.Contains(FString::Format(
		"\n## `{}`\n\nStruct, role DataAsset, version 2, module {}.", test_game::WeaponTypeName, GameModule)))
		<< page.CStr();
}

// fix over a whole project with its game module loaded and Safety.IdLedger on: the ledger holds a row pin the table lost
// (its row renamed back by hand), so REF002 offers the pin even in a fresh process, and fix writes `$id` into the row (a
// PinRow repair line), then appends the ledger (a ledger line); validate's part checks the project's schema lock, which a
// whole-project run does: the module registers types and has no lock, TYPE002, exit 1. While the table is read-only its pin
// is refused, and what remains says so once (VCS002), although the registry holds no such problem. Two launches.
TEST_F(AssetToolTypesTest, FixPinsALedgersRowAppendsTheLedgerAndAWholeRunChecksTheProjectLock)
{
	constexpr FStringLiteral tableGuid = "9a3b4a5c6d7e4f809a1b2c3d4e5f6072";
	std::error_code ec;
	std::filesystem::create_directories(ProjectDir / "Content" / "Data", ec);
	std::filesystem::create_directories(ProjectDir / "Config", ec);
	std::filesystem::create_directories(ProjectDir / "Schemas", ec);
	ASSERT_TRUE(
		platform::WriteFileText(ProjectDir / "Config" / "Assets.yml", "FormatVersion: 1\nSafety:\n  IdLedger: true\n"));
	ASSERT_TRUE(platform::WriteFileText(
		ProjectDir / "Content" / "Data" / "Ammo.frt",
		FString::Format(
			"$type: frt.DataTable\n$rowType: {}\nRows:\n"
			"  Rifle556: {{ Damage: 9 }}\n",
			test_game::AmmoRowTypeName)));
	ASSERT_TRUE(platform::WriteFileText(
		ProjectDir / "Content" / "Data" / "Ammo.frt.meta", FString::Format("FormatVersion: 1\nGuid: {}\n", tableGuid)));
	// The pin "Rifle556's id -> Rifle's id" the ledger keeps; the table no longer has it.
	const uint64 pin = assets::MakeRowId("Rifle");
	ASSERT_TRUE(platform::WriteFileText(
		ProjectDir / "Schemas" / "Ids.lock.yml",
		FString::Format(
			"FormatVersion: 1\nEntries:\n"
			"  - {{ Retired: \"{}#{:016x}\", Canonical: \"{}#{:016x}\", Kind: Pin }}\n",
			tableGuid, assets::MakeRowId("Rifle556"), tableGuid, pin)));
	ASSERT_FALSE(platform::Stat(LockFile()).has_value());

	const std::filesystem::path tableFile = ProjectDir / "Content" / "Data" / "Ammo.frt";
	std::filesystem::permissions(
		tableFile,
		std::filesystem::perms::owner_write | std::filesystem::perms::group_write
			| std::filesystem::perms::others_write,
		std::filesystem::perm_options::remove);
	const test::SProcessResult kept = RunOnProject({ "fix", "--json" });
	std::filesystem::permissions(tableFile, std::filesystem::perms::owner_write, std::filesystem::perm_options::add);
	EXPECT_EQ(kept.ExitCode, 1) << kept.Output.CStr() << kept.Errors.CStr();
	const std::vector<reflect::CDataTree> keptLines = ParseJsonLines(kept.Output);
	if (const reflect::CDataTree* repair = FindJsonLine(keptLines, "action", "PinRow"))
	{
		EXPECT_EQ(JsonText(*repair, "outcome"), "refused");
		EXPECT_TRUE(JsonText(*repair, "reason").Contains("VCS002")) << JsonText(*repair, "reason").CStr();
	}
	EXPECT_EQ(
		std::count_if(
			keptLines.begin(), keptLines.end(),
			[] (const reflect::CDataTree& Line) { return JsonText(Line, "code") == "VCS002"; }),
		1)
		<< kept.Output.CStr();

	const test::SProcessResult fixed = RunOnProject({ "fix", "--json" });
	EXPECT_EQ(fixed.ExitCode, 1) << fixed.Output.CStr() << fixed.Errors.CStr();
	const std::vector<reflect::CDataTree> lines = ParseJsonLines(fixed.Output);
	if (const reflect::CDataTree* repair = FindJsonLine(lines, "action", "PinRow"))
	{
		EXPECT_EQ(JsonText(*repair, "kind"), "repair");
		EXPECT_EQ(JsonText(*repair, "path"), "/Project/Data/Ammo.frt");
		EXPECT_EQ(JsonText(*repair, "row"), "Rifle556");
		EXPECT_EQ(JsonText(*repair, "pin"), FString::Format("${:016x}", pin));
		EXPECT_EQ(JsonText(*repair, "outcome"), "applied") << JsonText(*repair, "reason").CStr();
	}
	if (const reflect::CDataTree* ledger = FindJsonLine(lines, "kind", "ledger"))
	{
		EXPECT_EQ(JsonText(*ledger, "error"), "") << fixed.Output.CStr();
		EXPECT_TRUE(JsonText(*ledger, "file").EndsWith("Ids.lock.yml")) << JsonText(*ledger, "file").CStr();
	}
	if (const reflect::CDataTree* lock = FindJsonLine(lines, "code", "TYPE002"))
	{
		EXPECT_EQ(JsonText(*lock, "severity"), "error");
		EXPECT_EQ(JsonText(*lock, "subject"), "/Project");
		EXPECT_EQ(JsonText(*lock, "file"), reflect::GetSchemaLockPath(GameModule));
		EXPECT_TRUE(JsonText(*lock, "message").Contains("has no schema lock")) << JsonText(*lock, "message").CStr();
	}
	const std::optional<FString> table = platform::ReadFileText(ProjectDir / "Content" / "Data" / "Ammo.frt");
	ASSERT_TRUE(table.has_value());
	EXPECT_TRUE(table->Contains(FString::Format("$id: ${:016x}", pin))) << table->CStr();
	EXPECT_FALSE(fixed.Output.Contains("REF002")) << "the pin resolved the ledger's id: " << fixed.Output.CStr();
}

// dump asset and dump chunk (M6 decision 48) show a data asset's payload as its document with its references in it: a
// payload holding a non-null reference is no less readable than one without (the stage-5 review's formats finding 1:
// the tree write failed on every reference, and the dump said the cooked reader refused a payload it had read).
// TestGame.Weapon names a table three ways - a soft asset reference, a soft row reference and a hard one. dump asset
// writes each by the table's GUID, with the table's mount path from the run's registry and the row by its key; dump
// chunk, over a loose cook (no registry: a cooked registry keeps neither paths nor row keys), by the import table's GUID
// and the row by its id. Three launches: dump asset builds the weapon, the cook builds it, the table and the engine's
// fonts into the test's DDC, then dump chunk reads the weapon's chunk file (0.5-0.7 s in Development, 1.1 s in Debug).
TEST_F(AssetToolTypesTest, DumpAssetAndDumpChunkWriteADataAssetsReferencesIntoItsDocument)
{
	const assets::SAssetId table {
		assets::SGuid::Parse("5d1e2f3a4b5c4d6e8f708192a3b4c5d6").value_or(assets::SGuid {})
	};
	const assets::SAssetId weapon {
		assets::SGuid::Parse("6e2f3a4b5c6d4e7f8091a2b3c4d5e6f7").value_or(assets::SGuid {})
	};
	ASSERT_TRUE(table.IsValid() && weapon.IsValid());
	const std::filesystem::path data = ProjectDir / "Content" / "Data";
	std::error_code ec;
	std::filesystem::create_directories(data, ec);
	ASSERT_TRUE(platform::WriteFileText(
		data / FStringView("Набої.frt").ToPath(),
		FString::Format(
			"$type: frt.DataTable\n$rowType: {}\nRows:\n"
			"  Rifle556: {{ Damage: 9 }}\n",
			test_game::AmmoRowTypeName)));
	ASSERT_TRUE(platform::WriteFileText(
		data / FStringView("Набої.frt.meta").ToPath(),
		FString::Format("FormatVersion: 1\nGuid: {}\n", table.Guid.ToString())));
	ASSERT_TRUE(platform::WriteFileText(
		data / "Rifle.frt",
		FString::Format(
			"$type: {}\n$version: 2\nTable: {{ $asset: {} }}\n"
			"Ammo: {{ $asset: {}, row: Rifle556 }}\nSpareAmmo: {{ $asset: {}, row: Rifle556 }}\n",
			test_game::WeaponTypeName, table.Guid.ToString(), table.Guid.ToString(), table.Guid.ToString())));
	ASSERT_TRUE(platform::WriteFileText(
		data / "Rifle.frt.meta", FString::Format("FormatVersion: 1\nGuid: {}\n", weapon.Guid.ToString())));
	const FString guid = table.Guid.ToString();

	const test::SProcessResult dumpedRun = RunOnProject({ "dump", "asset", "/Project/Data/Rifle.frt" });
	EXPECT_EQ(dumpedRun.ExitCode, 0) << dumpedRun.Output.CStr() << dumpedRun.Errors.CStr();
	const FString dumped = dumpedRun.Output.Replace("\r\n", "\n");
	// The document of the effective value, its first field first (the payload has no `$type`: the header names the type).
	EXPECT_TRUE(dumped.Contains("\n    payload as a document:\n      Damage: 10\n")) << dumped.CStr();
	EXPECT_TRUE(
		dumped.Contains(FString::Format("\n      Table: {{ $asset: {}, path: /Project/Data/Набої.frt }}\n", guid)))
		<< dumped.CStr();
	for (const FStringView field : { FStringView("Ammo"), FStringView("SpareAmmo") })
	{
		EXPECT_TRUE(dumped.Contains(FString::Format(
			"\n      {}: {{ $asset: {}, row: Rifle556, path: /Project/Data/Набої.frt }}\n", field, guid)))
			<< dumped.CStr();
	}
	EXPECT_FALSE(dumped.Contains("    payload: ")) << "the payload is read and written: " << dumped.CStr();

	const test::SProcessResult cook = RunOnProject({ "cook" });
	ASSERT_EQ(cook.ExitCode, 0) << cook.Output.CStr() << cook.Errors.CStr();
	const std::filesystem::path chunk = assets::GetCookedDir(ProjectDir, assets::GetCurrentTarget()) / "Content"
		/ assets::GetLooseChunkPath(assets::MakeAssetId64(weapon)).ToPath();
	const test::SProcessResult chunkRun = RunOnProject({ "dump", "chunk", FString::FromPath(chunk) });
	EXPECT_EQ(chunkRun.ExitCode, 0) << chunkRun.Output.CStr() << chunkRun.Errors.CStr();
	const FString chunkDump = chunkRun.Output.Replace("\r\n", "\n");
	EXPECT_TRUE(chunkDump.Contains("\n    payload as a document:\n      Damage: 10\n")) << chunkDump.CStr();
	EXPECT_TRUE(chunkDump.Contains(FString::Format("\n      Table: {{ $asset: {} }}\n", guid))) << chunkDump.CStr();
	// No key known: the row by its id, as its text ("#<id>") and as the id the writer adds where a key does not derive it.
	const uint64 row = assets::MakeRowId("Rifle556");
	for (const FStringView field : { FStringView("Ammo"), FStringView("SpareAmmo") })
	{
		EXPECT_TRUE(chunkDump.Contains(
			FString::Format("\n      {}: {{ $asset: {}, row: \"#{:016x}\", id: ${:016x} }}\n", field, guid, row, row)))
			<< chunkDump.CStr();
	}
	EXPECT_FALSE(chunkDump.Contains("    payload: ")) << "the payload is read and written: " << chunkDump.CStr();
}

// schemas --engine --check compares the engine's committed schema with what Core's writer gives here, in a scratch engine
// checkout so that this checkout's Schemas/ stays as it is: a CRLF working copy of the same text is up to date (exit 0),
// and a read-only run (--ci, as verify runs it) may check, since checking writes nothing. The file's writing is
// WriteGeneratedFile, which schema-lock --update covers. One launch.
TEST_F(AssetToolTest, SchemasCheckWithEngineFindsACrlfCopyOfTheSchemaOfCoresTypesUpToDate)
{
	const std::filesystem::path engine = Dir / FStringView("Рушій 模式").ToPath();
	const std::filesystem::path engineTool = MakeScratchEngine(engine);
	ASSERT_FALSE(HasFailure());

	FString expected;
	SDiagnostic error;
	const FStringView core[] = { "Core" };
	reflect::SJsonSchemaOptions options;
	options.Modules = core;
	ASSERT_TRUE(reflect::WriteJsonSchema(reflect::CTypeRegistry::Get(), options, expected, &error))
		<< error.Message.CStr();
	ASSERT_FALSE(expected.Contains('\r'));
	const std::filesystem::path schema = engine / "Schemas" / "frt.schema.json";
	const FString crlf = expected.Replace("\n", "\r\n");
	ASSERT_TRUE(platform::WriteFileText(schema, crlf));

	const test::SProcessResult checked =
		test::RunProcess(engineTool, std::vector<FString> { "--engine", "--ci", "schemas", "--check", "--json" }, Dir);
	ASSERT_EQ(checked.ExitCode, 0) << checked.Output.CStr() << checked.Errors.CStr();
	const std::vector<reflect::CDataTree> lines = ParseJsonLines(checked.Output);
	ASSERT_EQ(lines.size(), 1u) << checked.Output.CStr();
	EXPECT_EQ(JsonText(lines[0], "state"), "upToDate");
	EXPECT_TRUE(lines[0].Find("check").IsValid());
	EXPECT_EQ(JsonText(lines[0], "modules.0"), "Core");
	EXPECT_FALSE(lines[0].Find("modules.1").IsValid()) << "no game module with --engine";
	const std::optional<FString> bytes = platform::ReadFileText(schema, ETextFileEncoding::Raw);
	ASSERT_TRUE(bytes.has_value());
	EXPECT_EQ(*bytes, crlf) << "a check writes nothing";
}

// ---------------- M9c (piece R): the tools in AssetTool's verbs (decisions 30, 37, 41) ----------------

// status' tools section (decision 41): each tool of the code list with its executable and version, or why it is unavailable
// - here Blender, forced missing by -Tools:BlenderExe= (the explicit setting wins: decision 15), so its reason is IMP010's -
// then the records registered without their importer (none in a project without a tool importer's file). Text and --json.
// Seen failing with status' tools section removed (no "tools" line).
TEST_F(AssetToolRegistryTest, StatusListsTheToolsAndTheRecordsWithoutTheirImporter)
{
	const FString missing = FString::FromPath(Dir / FStringView("Немає 无/blender.exe").ToPath());
	const FString setting = "-Tools:BlenderExe=" + missing;
	const test::SProcessResult json = RunOnProject({ "status", "--json", setting });
	ASSERT_EQ(json.ExitCode, 0) << json.Errors.CStr();
	uint32 toolsLines = 0u;
	uint32 unavailableLines = 0u;
	for (const reflect::CDataTree& line : ParseJsonLines(json.Output))
	{
		if (JsonText(line, "kind") == "tools")
		{
			++toolsLines;
			EXPECT_EQ(JsonText(line, "tools.0.name"), "Blender") << json.Output.CStr();
			EXPECT_EQ(line.Find("tools.0.available").AsBool(), std::optional<bool>(false));
			EXPECT_FALSE(JsonText(line, "tools.0.reason").IsEmpty()) << json.Output.CStr();
			EXPECT_TRUE(line.Find("tools.0.exe").IsValid());
			EXPECT_TRUE(line.Find("tools.0.version").IsValid());
		}
		unavailableLines += JsonText(line, "kind") == "importerUnavailable" ? 1u : 0u;
	}
	EXPECT_EQ(toolsLines, 1u) << json.Output.CStr();
	EXPECT_EQ(unavailableLines, 0u) << json.Output.CStr();

	const test::SProcessResult text = RunOnProject({ "status", setting });
	ASSERT_EQ(text.ExitCode, 0) << text.Errors.CStr();
	EXPECT_TRUE(text.Output.Contains("Tools:")) << text.Output.CStr();
	EXPECT_TRUE(text.Output.Contains("  Blender: unavailable (IMP010): ")) << text.Output.CStr();
	EXPECT_TRUE(text.Output.Contains("Importer unavailable: none")) << text.Output.CStr();
}

// The cross-piece review's unavailable-4: a .blend first seen with a broken meta (its GUID salvaged from the Guid: line, no
// last good copy) and scanned with Blender forced missing is ImporterUnavailable. Where Blender is found, status keeps it so -
// the broken meta blocks its re-analysis until the meta is fixed (§4.6) - and its line says why: the plan's IMP010 text
// (GetRecordBuildPlan), naming the meta, never the empty reason of an available tool. Status and scan only locate Blender, never
// start it. Seen failing at 290572ee: the record's reason was "IMP010 " (DescribeToolUnavailable of an available tool).
TEST_F(AssetToolRegistryTest, StatusSaysWhyAnUnavailableRecordStillWaitsOnceItsToolIsFound)
{
	const std::filesystem::path content = ProjectDir / "Content";
	WriteText(
		content / FStringView("Моделі/Корабель.blend").ToPath(), "BLENDER-v403 a header Analyze reads, and no more");
	WriteText(
		content / FStringView("Моделі/Корабель.blend.meta").ToPath(),
		"FormatVersion: 1\nGuid: 8f3a5c7e9b1d4f60a2c4e6f8a0b2c4d6\nLabels: [\n");
	constexpr FStringView model = "/Project/Моделі/Корабель.blend";
	const FString setting =
		"-Tools:BlenderExe=" + FString::FromPath(Dir / FStringView("Немає 无/blender.exe").ToPath());
	// The record's reason in status --json, and Blender's line.
	const auto recordReason = [&] (const test::SProcessResult& Result) -> std::optional<FString>
	{
		for (const reflect::CDataTree& line : ParseJsonLines(Result.Output))
		{
			if (JsonText(line, "kind") == "importerUnavailable" && JsonText(line, "asset") == model)
			{
				EXPECT_EQ(JsonText(line, "importer"), "Model.Blender");
				return JsonText(line, "reason");
			}
		}
		return std::nullopt;
	};
	const auto blender = [&] (const test::SProcessResult& Result) -> std::optional<std::pair<bool, FString>>
	{
		for (const reflect::CDataTree& line : ParseJsonLines(Result.Output))
		{
			if (JsonText(line, "kind") == "tools" && JsonText(line, "tools.0.name") == "Blender")
			{
				return std::pair<bool, FString>(
					line.Find("tools.0.available").AsBool().value_or(false), JsonText(line, "tools.0.reason"));
			}
		}
		return std::nullopt;
	};

	const test::SProcessResult scan = RunOnProject({ "scan", "--json", setting });
	ASSERT_TRUE(scan.ExitCode == 0 || scan.ExitCode == 1) << scan.Errors.CStr();   // the broken meta is a problem of its own
	ASSERT_TRUE(WroteLocalAssets()) << "the scan under the lock wrote the snapshot status starts from";
	const test::SProcessResult missing = RunOnProject({ "status", "--json", setting });
	const std::optional<FString> missingReason = recordReason(missing);
	ASSERT_TRUE(missingReason.has_value())
		<< "the premise: ImporterUnavailable while Blender is missing: " << missing.Output.CStr();
	const std::optional<std::pair<bool, FString>> missingTool = blender(missing);
	ASSERT_TRUE(missingTool.has_value() && !missingTool->first) << missing.Output.CStr();
	EXPECT_EQ(*missingReason, FString::Format("IMP010 {}", missingTool->second))
		<< "the tool's own reason while it is missing";

	const test::SProcessResult found = RunOnProject({ "status", "--json" });
	const std::optional<std::pair<bool, FString>> foundTool = blender(found);
	ASSERT_TRUE(foundTool.has_value()) << found.Output.CStr() << found.Errors.CStr();
	if (!foundTool->first)
	{
		GTEST_SKIP() << "Blender not found (I29): " << foundTool->second.CStr();
	}
	const std::optional<FString> foundReason = recordReason(found);
	ASSERT_TRUE(foundReason.has_value()) << "the broken meta keeps it ImporterUnavailable: " << found.Output.CStr();
	EXPECT_EQ(
		*foundReason,
		FString::Format(
			"IMP010 analyzed while Blender was unavailable; Blender is available now, but its meta {}.meta is "
			"broken and has no last good copy, which blocks its re-analysis until the meta is fixed",
			model));
	const test::SProcessResult text = RunOnProject({ "status" });
	EXPECT_TRUE(text.Output.Contains(
		"Model.Blender: IMP010 analyzed while Blender was unavailable; Blender is available now, but its meta "))
		<< text.Output.CStr();
}

// Every JSON summary of build, cook, scan, status and validate carries "translated" and the "tools" counters (decision 41,
// [57], [72]): in a project with no tool importer's file, no tool was started, and only status located one. Status lists
// every tool of the code list with its executable and version (decision 41), so it makes one locate pass per listed tool -
// whether or not this machine has the tool - and never starts it; the verbs verify checks for "located 0" (scan, validate,
// cook; package) locate nothing. Seen failing with the counters left out of the build summary; the located count of status
// was 0 only under S0's stub, which counted no locate.
TEST_F(AssetToolRegistryTest, EveryJsonSummaryCarriesTranslatedAndTheToolCounters)
{
	struct SVerb
	{
		std::vector<FString> Arguments;
		FStringView Field;
		FStringView Value;
		bool bListsTools = false;   // status: its "tools" line names each tool it located
	};
	const SVerb verbs[] = {
		{ { "scan", "--json", "--ci" }, "verb", "scan" },
		{ { "status", "--json" }, "kind", "summary", true },
		{ { "validate", "--json", "--ci" }, "verb", "validate" },
		{ { "build", "--json", "--ci" }, "kind", "summary" },
		{ { "cook", "--json" }, "kind", "cook" },
	};
	for (const SVerb& verb : verbs)
	{
		const test::SProcessResult result = RunOnProject(verb.Arguments);
		SCOPED_TRACE(verb.Arguments[0].CStr());
		const std::vector<reflect::CDataTree> lines = ParseJsonLines(result.Output);
		int64 listed = 0;
		for (const reflect::CDataTree& line : lines)
		{
			if (JsonText(line, "kind") == "tools")
			{
				while (line.Find(FString::Format("tools.{}.name", listed).View()).IsValid())
				{
					++listed;
				}
			}
		}
		EXPECT_EQ(listed > 0, verb.bListsTools) << result.Output.CStr();
		uint32 summaries = 0u;
		for (const reflect::CDataTree& line : lines)
		{
			if (JsonText(line, verb.Field) != verb.Value || !line.Find("tools").IsValid())
			{
				continue;
			}
			++summaries;
			EXPECT_GE(JsonInt(line, "translated"), 0) << result.Output.CStr();
			EXPECT_EQ(JsonInt(line, "tools.located"), listed) << "located: " << result.Output.CStr();
			for (const FStringView counter :
				{ FStringView("started"), FStringView("exports"), FStringView("retries"), FStringView("kills") })
			{
				EXPECT_EQ(JsonInt(line, FString::Format("tools.{}", counter).View()), 0)
					<< FString(counter).CStr() << ": " << result.Output.CStr();
			}
		}
		EXPECT_EQ(summaries, 1u) << result.Output.CStr() << result.Errors.CStr();
	}
}


// ---------------- In process: the cook's IMP010 and validate's (decisions 37, 41) ----------------

#if FRT_WITH_DEV_TOOLS
namespace
{
using namespace frt::assets;


// A scratch project with one Test.ToolRecords file (ToolRecordTestSupport.h) whose tool is missing, its registry and a build
// service over a DDC of its own, in this process: what the cook and validate verbs run over.
class AssetToolToolRecordsTest : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
		ASSERT_TRUE(Records.IsRegistered());
		const ::testing::TestInfo* test = ::testing::UnitTest::GetInstance()->current_test_info();
		Tree = std::make_unique<test::rules::CRulesTree>(FString::Format("Інструмент 工具 {}", test->line()).View());
		Tree->WriteEngineRules("FormatVersion: 1\n");
		test::meta::WriteCurrentMigrations(Tree->Tree.EngineDir());
		test::meta::WriteCurrentMigrations(Tree->Tree.ProjectDir());
		Tree->WriteProjectContent("Флот/Човен.rtool", "label hull\n");
		Tree->WriteProjectContent(
			"Флот/Човен.rtool.meta", "FormatVersion: 1\nGuid: 1a2b3c4d5e6f40718293a4b5c6d7e8f9\n");
		Records.Tool.SetMissing();
		CExternalTools::Get().SetToolForTest(&Records.Tool);
		Pool = std::make_unique<jobs::CWorkerPool>(
			jobs::SWorkerPoolDesc { .ThreadCount = 4u, .Name = "FRT AssetTool tools" });
		ASSERT_TRUE(Ddc.Open(Tree->Tree.Root / FStringView("Кеш DDC").ToPath()));
	}

	virtual void TearDown () override
	{
		if (Service)
		{
			Service->Quiesce();
			Service.reset();
		}
		Source.reset();
		if (Registry)
		{
			Registry->ShutDown();
			Registry.reset();
		}
		Pool.reset();
		Ddc.Close();
		Tree.reset();
	}

	void Start (FStringView ProjectRules)
	{
		Tree->WriteProjectRules(ProjectRules);
		SAssetRegistryDesc desc;
		desc.Mounts = std::make_shared<const CMountTable>(Tree->Resolve());
		desc.Pool = Pool.get();
		Registry = std::make_unique<CAssetRegistry>(std::move(desc));
		Registry->Start();
		ASSERT_TRUE(Registry->WaitForInitialScan(60.0));
		ASSERT_TRUE(test::WaitUntil([this]
		{
			Pool->PumpCompletions();
			Registry->Pump();
			return Registry->IsIdle();
		}, std::chrono::seconds(60)));
		Source = std::make_unique<CDdcChunkSource>(Ddc.GetRoot());
		SBuildServiceDesc service;
		service.Ddc = &Ddc;
		service.Registry = Registry.get();
		service.Pool = Pool.get();
		service.ChunkSource = Source.get();
		Service = CreateBuildService(service);
		ASSERT_NE(Service, nullptr);
	}

	// validate's problems over the project (AssetTool's RunValidate, without its lifecycle and VCS parts).
	[[nodiscard]] std::vector<SDiagnostic> Validate () const
	{
		SValidateOptions options;
		options.Mounts = &Registry->GetMounts();
		options.Rules = &Registry->GetRules();
		std::vector<SDiagnostic> problems;
		RunValidation(Registry->Live(), options, problems);
		return problems;
	}

	test::tool_records::CScopedToolRecords Records;
	std::unique_ptr<test::rules::CRulesTree> Tree;
	std::unique_ptr<jobs::CWorkerPool> Pool;
	CDerivedDataCache Ddc;
	std::unique_ptr<CAssetRegistry> Registry;
	std::unique_ptr<CDdcChunkSource> Source;
	std::unique_ptr<CBuildService> Service;
};
}


// A cook-set member whose tool is missing (an ImporterUnavailable record) fails the cook with IMP010 as an error - not the
// editor's warning, and no BUILD001 for it - with the tool's reason; nothing is built and no tool is asked to run. Seen
// failing with the cooker's IMP010 removed (the cook failed with BUILD001 "its build failed: ... IMP010: ...").
TEST_F(AssetToolToolRecordsTest, ACookOfAnImporterUnavailableMemberFailsWithIMP010)
{
	Start("FormatVersion: 1\n");
	ASSERT_EQ(
		FindStoredFile(Registry->Live(), "/Project/Флот/Човен.rtool")->ImportStatus,
		EImportStatus::ImporterUnavailable);
	SCookDesc cook;
	cook.Registry = Registry.get();
	cook.Service = Service.get();
	cook.OutputDir = Tree->Tree.ProjectDir() / "Local" / "Cooked" / "Out";
	cook.Options.bKeepGoing = true;
	cook.Options.BuildWaitSeconds = 60.0;
	const SCookResult result = RunCook(cook);
	EXPECT_FALSE(result.bSucceeded);
	uint32 imp010 = 0u;
	for (const SDiagnostic& problem : result.Problems)
	{
		EXPECT_NE(problem.Code, Build001) << problem.Message.CStr();
		if (problem.Code == Imp010)
		{
			++imp010;
			EXPECT_EQ(problem.Severity, ESeverity::Error);
			EXPECT_EQ(problem.Subject, "/Project/Флот/Човен.rtool");
			EXPECT_EQ(
				problem.Message,
				DescribeToolUnavailable(CExternalTools::Get().GetStatus(test::tool_records::ToolName)));
		}
	}
	EXPECT_EQ(imp010, 1u);
	EXPECT_EQ(Service->GetCounters().Translated, 0u);
	EXPECT_EQ(Records.Tool.GetRuns(), 0u);
}

// validate lists IMP010 for the unavailable record, a warning: clean without --ci, not clean with it (the pre-commit
// hook fails on a staged file whose tool is missing); a mount rule lowering it (Validation: { IMP010: Info }) makes --ci pass.
TEST_F(AssetToolToolRecordsTest, ValidateListsIMP010AWarningThatAMountRuleLowers)
{
	Start("FormatVersion: 1\n");
	std::vector<SDiagnostic> problems = Validate();
	const auto imp010 = std::find_if(
		problems.begin(), problems.end(), [] (const SDiagnostic& Problem) { return Problem.Code == Imp010; });
	ASSERT_NE(imp010, problems.end());
	EXPECT_EQ(imp010->Severity, ESeverity::Warning);
	EXPECT_EQ(imp010->Subject, "/Project/Флот/Човен.rtool");
	const SValidationCounts counts = CountValidation(problems);
	EXPECT_TRUE(IsValidationClean(counts, false)) << test::rules::DescribeDiagnostics(problems).CStr();
	EXPECT_FALSE(IsValidationClean(counts, true));

	Service->Quiesce();
	Service.reset();
	Source.reset();
	Registry->ShutDown();
	Registry.reset();
	Start("FormatVersion: 1\nValidation:\n  IMP010: Info\n");
	problems = Validate();
	const auto lowered = std::find_if(
		problems.begin(), problems.end(), [] (const SDiagnostic& Problem) { return Problem.Code == Imp010; });
	ASSERT_NE(lowered, problems.end());
	EXPECT_EQ(lowered->Severity, ESeverity::Info);
	EXPECT_TRUE(IsValidationClean(CountValidation(problems), true))
		<< test::rules::DescribeDiagnostics(problems).CStr();
}

// Log decision 46.2 (ND's Codex 1): `assets build` of a query naming only sub-assets of an ImporterUnavailable record fails
// each with IMP010, as its main asset does. The verb plans a (sub)asset that has no build (HasBuild false) through
// GetAssetBuildPlan, the plan of the record it belongs to, as the build service's MakePlan does: a sub-entry's own record holds
// neither its file's import status nor the sub-entries. Here the boat, its tool missing, with the label index's part:hull: for
// the main asset and the part alike the service has no build, an ensure fails with IMP010, and the plan the verb reads is
// bNoBuild over a tool importer with "IMP010: <the tool's reason>" - the verb's FAILED line, counted, exit 1. Seen failing with
// GetAssetBuildPlan planning the (sub)asset's own record, as the verb did at 290572ee: the part's plan answered true with no
// build, so the verb skipped it and exited 0.
TEST_F(AssetToolToolRecordsTest, ABuildOfOnlyTheSubAssetsOfAnImporterUnavailableRecordFindsIMP010ForEach)
{
	const FStringView text = "label hull\n";
	test::tool_records::ToolLabels().Set(
		"/Project/Флот/Човен.rtool", std::vector<uint8>(text.AsBytes().begin(), text.AsBytes().end()),
		{ FString("hull") });
	Start("FormatVersion: 1\n");
	ASSERT_EQ(
		FindStoredFile(Registry->Live(), "/Project/Флот/Човен.rtool")->ImportStatus,
		EImportStatus::ImporterUnavailable);
	const CRegistryView& view = Registry->Live();
	const std::optional<SRecordId> boat = view.FindByPath("/Project/Флот/Човен.rtool");
	const std::optional<SRecordId> part = view.FindByPath("/Project/Флот/Човен.rtool#part:hull");
	ASSERT_TRUE(boat.has_value() && part.has_value()) << "the premise: the label index's sub-asset is registered";
	const FString expected = FString::Format(
		"{}: {}", FormatDiagnosticCode(Imp010),
		DescribeToolUnavailable(CExternalTools::Get().GetStatus(test::tool_records::ToolName)));
	for (const SRecordId record : { *boat, *part })
	{
		SAssetData data;
		ASSERT_TRUE(view.GetRecord(record, data));
		SCOPED_TRACE(data.MountPath.CStr());
		EXPECT_FALSE(Service->HasBuild(data.Id64)) << "what the verb asks first";
		SRecordBuildPlan plan;
		EXPECT_FALSE(GetAssetBuildPlan(view, record, plan));
		EXPECT_TRUE(plan.bNoBuild);
		ASSERT_NE(plan.Importer, nullptr);
		EXPECT_EQ(GetExternalTool(*plan.Importer), test::tool_records::ToolName);
		EXPECT_EQ(plan.Failure, expected);
		EXPECT_EQ(
			Service->EnsureNow(data.Id64, EBuildPriority::Escalated, EBuildCheck::None, 30.0), EEnsureResult::Failed);
		FString why;
		EXPECT_TRUE(Service->GetFailure(data.Id64, why));
		EXPECT_TRUE(why.Contains(expected.View())) << why.CStr();
	}
	EXPECT_EQ(Service->GetCounters().Translated, 0u);
	EXPECT_EQ(Records.Tool.GetRuns(), 0u);
}

// The cook report's toolVersion (decision 41, [32]): a cook of an available tool importer's record whose Translate step ran
// with the fake tool lists the tool's version - the Tool record of its Translate KeyBlob, as BuildState recorded it - as the
// main asset's toolVersion; no other entry has the key, and the report reads it back. Seen failing with the cooker's
// toolVersion lines removed (no key in the report).
TEST_F(AssetToolToolRecordsTest, TheCookReportsToolVersionComesFromTheTranslateKeyBlob)
{
	using namespace test::tool_records;
	Records.Tool.SetFound();
	CExternalTools::Get().SetToolForTest(&Records.Tool);
	ToolRecordsState().bMainBuild.store(true);
	// Its export ran before: the label index has the file's part, so it is analyzed with it, not pending.
	const FStringView text = "label hull\n";
	ToolLabels().Set(
		"/Project/Флот/Човен.rtool", std::vector<uint8>(text.AsBytes().begin(), text.AsBytes().end()),
		{ FString("hull") });
	Start("FormatVersion: 1\n");
	ASSERT_EQ(FindStoredFile(Registry->Live(), "/Project/Флот/Човен.rtool")->ImportStatus, EImportStatus::Analyzed);
	SAssetData ship;
	const std::optional<SRecordId> record = Registry->Live().FindByPath("/Project/Флот/Човен.rtool");
	ASSERT_TRUE(record && Registry->Live().GetRecord(*record, ship));
	EEnsureResult translated = Service->EnsureTranslate(ship.Id64, EBuildPriority::Visible);
	(void)Service->PumpUntil([&]
	{
		return (translated = Service->EnsureTranslate(ship.Id64, EBuildPriority::Visible)) != EEnsureResult::Building;
	}, 30.0);
	ASSERT_EQ(translated, EEnsureResult::Ready) << "the premise: its Translate step ran with the fake tool";

	SCookDesc cook;
	cook.Registry = Registry.get();
	cook.Service = Service.get();
	cook.OutputDir = Tree->Tree.ProjectDir() / "Local" / "Cooked" / "Out";
	cook.Options.BuildWaitSeconds = 60.0;
	const SCookResult result = RunCook(cook);
	ASSERT_TRUE(result.bSucceeded) << test::rules::DescribeDiagnostics(result.Problems).CStr();
	uint32 withTool = 0u;
	for (const SCookReportAsset& asset : result.Report.Assets)
	{
		if (asset.Path == "/Project/Флот/Човен.rtool")
		{
			EXPECT_EQ(asset.ToolVersion, Records.Tool.GetIdentity().Version);
		}
		else
		{
			EXPECT_TRUE(asset.ToolVersion.IsEmpty()) << asset.Path.CStr();
		}
		withTool += asset.ToolVersion.IsEmpty() ? 0u : 1u;
	}
	EXPECT_EQ(withTool, 1u) << "the ship's main asset was cooked with its toolVersion";
	const FString json = WriteCookReport(result.Report);
	const FStringView key = "\"toolVersion\"";
	uint32 keys = 0u;
	for (FStringView rest = json.View(); rest.Contains(key); ++keys)
	{
		rest = rest.RightChop(rest.Find(key) + key.Len());
	}
	EXPECT_EQ(keys, 1u) << json.CStr();
	SCookReport back;
	ASSERT_TRUE(ReadCookReport(json.View(), back));
	EXPECT_EQ(WriteCookReport(back), json) << "it reads back";
}
#endif

// ---------------- labels-2's cook part, with the Blender this PC has (request (b) of XF3's result) ----------------


namespace
{
// A cook's JSON summary: its "succeeded", "tools.started", "translated", "imports" and "milliseconds".
struct SCookSummary
{
	bool bSucceeded = false;
	int64 Started = -1;
	int64 Translated = -1;
	int64 Imports = -1;
	int64 Milliseconds = -1;
};


// The cook's JSON summary of Result (nullopt without a summary).
std::optional<SCookSummary> CookSummary (const test::SProcessResult& Result)
{
	for (const reflect::CDataTree& line : ParseJsonLines(Result.Output))
	{
		if (JsonText(line, "kind") == "cook")
		{
			SCookSummary summary;
			summary.bSucceeded = line.Find("succeeded").AsBool().value_or(false);
			summary.Started = JsonInt(line, "tools.started");
			summary.Translated = JsonInt(line, "translated");
			summary.Imports = JsonInt(line, "imports");
			summary.Milliseconds = JsonInt(line, "milliseconds");
			return summary;
		}
	}
	return std::nullopt;
}


/**
 * A scratch project holding make_fixtures.py's main.blend and lib.blend (Tools/Blender/Tests) with main.blend's textures, run
 * through AssetTool with the Blender AssetTool finds (Program Files, then the Steam libraries; decision 15), headless through
 * its bridge. The fixtures are made by that Blender, headless, with a private BLENDER_USER_RESOURCES and TEMP below the
 * scratch directory and the bridge's environment rules (decision 19), as the Blender suites make theirs. No seam: AssetTool's
 * cook verb is not in Core-Test, and no fake tool reaches its process (the fakes are this process's, and the bridge takes
 * only the process it started as the pipe's client).
 */
class AssetToolRealBlenderTest : public AssetToolTest
{
protected:
	// main.blend's mount path.
	[[nodiscard]] static FString ModelPath () { return "/Project/Моделі/main.blend"; }

	// A verb on the scratch project, run in its directory.
	test::SProcessResult RunOnProject (std::vector<FString> Arguments) const
	{
		Arguments.insert(Arguments.begin(), ProjectArgument());
		return Run(Arguments, ProjectDir);
	}

	/**
	 * Blender's executable as AssetTool's status finds it; empty, with why it is unavailable in OutReason, only when status
	 * says it is unavailable. A status that failed, or whose tools section lists no Blender or no availability for it, is a
	 * failure of the case (the XF3-rq review's Codex 4): no broken status passes for a machine without Blender.
	 */
	[[nodiscard]] std::filesystem::path FindBlender (FString& OutReason) const
	{
		const test::SProcessResult status = RunOnProject({ "status", "--json" });
		EXPECT_EQ(status.ExitCode, 0) << "status: " << status.Output.CStr() << status.Errors.CStr();
		for (const reflect::CDataTree& line : ParseJsonLines(status.Output))
		{
			if (JsonText(line, "kind") != "tools")
			{
				continue;
			}
			for (uint32 i = 0u; !JsonText(line, FString::Format("tools.{}.name", i).View()).IsEmpty(); ++i)
			{
				if (JsonText(line, FString::Format("tools.{}.name", i).View()) != "Blender")
				{
					continue;
				}
				const std::optional<bool> available =
					line.Find(FString::Format("tools.{}.available", i).View()).AsBool();
				EXPECT_TRUE(available.has_value()) << "status gives Blender no availability: " << status.Output.CStr();
				if (available.value_or(false))
				{
					return JsonText(line, FString::Format("tools.{}.exe", i).View()).ToPath();
				}
				OutReason = JsonText(line, FString::Format("tools.{}.reason", i).View());
				return {};
			}
		}
		ADD_FAILURE() << "status lists no Blender among its tools: " << status.Output.CStr() << status.Errors.CStr();
		return {};
	}

	// make_fixtures.py's Cases written into Out by the Blender at BlenderExe; empty, or why it failed.
	[[nodiscard]] FString MakeFixtures (
		const std::filesystem::path& BlenderExe,
		const std::filesystem::path& Out,
		FStringView Cases) const
	{
		std::error_code ec;
		std::filesystem::create_directories(Out, ec);
		std::filesystem::create_directories(Dir / "temp", ec);
		platform::SToolProcessDesc desc;
		desc.Executable = BlenderExe;
		desc.Arguments = {
			"--background", "--factory-startup", "--python",
			FString::FromPath(paths::GetEngineDir() / "Tools" / "Blender" / "Tests" / "make_fixtures.py"), "--",
			FString::FromPath(Out), FString(Cases)
		};
		desc.UnsetEnvironment = assets::MakeBlenderBridgeDesc().UnsetEnvironment;
		desc.SetEnvironment = {
			{ "BLENDER_USER_RESOURCES", FString::FromPath(Dir / "user") },
			{ "PYTHONHASHSEED", "0" }
		};
		desc.TempDir = Dir / "temp";
		desc.WorkingDir = Dir;
		desc.TimeoutMs = 180000u;
		const platform::SToolProcessResult made = platform::RunToolProcess(desc);
		return !made.bStarted ? FString("make_fixtures.py: Blender did not start")
			: made.ExitCode != 0 ? FString::Format("make_fixtures.py exited with {}: {}", made.ExitCode, made.Stderr)
			: FString();
	}

	// The asset paths the last cook for this build's target lists in its CookReport.json.
	[[nodiscard]] std::vector<FString> ReadCookedPaths () const
	{
		const std::filesystem::path file = assets::GetCookedDir(ProjectDir, assets::GetCurrentTarget()) / "Metadata"
			/ assets::CookReportFileName.ToPath();
		const std::optional<FString> text = platform::ReadFileText(file);
		assets::SCookReport report;
		FString error;
		EXPECT_TRUE(text.has_value() && assets::ReadCookReport(text->View(), report, &error))
			<< FString::FromPath(file).CStr() << ": " << error.CStr();
		std::vector<FString> paths;
		for (const assets::SCookReportAsset& asset : report.Assets)
		{
			paths.push_back(asset.Path);
		}
		return paths;
	}

	// A sub-asset of the image main.blend composes from main_metal.png and main_rough.png.
	[[nodiscard]] static bool IsComposed (const FString& Path)
	{
		return Path.StartsWith(ModelPath() + "#") && Path.Contains("main_rough");
	}

	/**
	 * The cases' project, whose snapshot holds labels of main.blend an input of its export made stale: make_fixtures.py's
	 * lib.blend and main.blend with main.blend's textures in Content/Моделі; their metas, the export (the label index in the
	 * run's DDC), and a snapshot that holds main.blend's labels - a scan without the snapshot fix wrote, in which main.blend
	 * still waited for them (a scan resolves nothing); a first cook that exports nothing (no label waits) and lists the
	 * sub-asset of the image main.blend composes from main_metal.png and main_rough.png; then main_rough.png goes, with its
	 * meta: an input of main.blend's export, whose own file is as it was (no record of a tool importer changes: the
	 * texture's own record goes). Skips without Blender, and on a headless target, which cooks no texture (the stale
	 * sub-asset would not be built).
	 */
	void MakeProjectWithStaleLabels ()
	{
		if (FStringView(assets::GetTargetDesc(assets::GetCurrentTarget()).Rhi) == "None")
		{
			GTEST_SKIP() << "a headless target cooks no texture: the stale sub-asset would not be built";
		}
		FString reason;
		const std::filesystem::path blender = FindBlender(reason);
		ASSERT_FALSE(HasFailure()) << "AssetTool's status does not say whether Blender is available";
		if (blender.empty())
		{
			GTEST_SKIP() << "Blender not found (I29): " << reason.CStr();
		}
		const std::filesystem::path fixtures = Dir / "fix";
		const FString made = MakeFixtures(blender, fixtures, "lib,main");
		ASSERT_TRUE(made.IsEmpty()) << made.CStr();
		const std::filesystem::path models = ProjectDir / "Content" / FStringView("Моделі").ToPath();
		for (const FStringView file : {
			FStringView("main.blend"), FStringView("lib.blend"), FStringView("textures/main_color.png"),
			FStringView("textures/main_metal.png"), FStringView("textures/main_rough.png")
		})
		{
			std::error_code ec;
			std::filesystem::create_directories((models / file.ToPath()).parent_path(), ec);
			std::filesystem::copy_file(fixtures / file.ToPath(), models / file.ToPath(), ec);
			ASSERT_FALSE(ec) << FString(file).CStr() << ": " << FString::FromUtf8Lossy(ec.message()).CStr();
		}
		ASSERT_TRUE(platform::WriteFileText(ProjectDir / "Config" / "Assets.yml", "FormatVersion: 1\n"));

		const test::SProcessResult fix = RunOnProject({ "fix", "--json" });
		ASSERT_EQ(fix.ExitCode, 0) << fix.Output.CStr() << fix.Errors.CStr();
		const test::SProcessResult build = RunOnProject({ "build", "--json" });
		ASSERT_EQ(build.ExitCode, 0) << build.Output.CStr() << build.Errors.CStr();
		// The snapshot fix wrote goes for sure (the XF3-rq review's Codex 5): one left in place would keep main.blend
		// LabelsPending through the scan, and a cook that resolves only pending labels would pass the cases.
		const std::filesystem::path snapshot = assets::GetRegistrySnapshotPath(ProjectDir);
		std::error_code ec;
		std::filesystem::remove(snapshot, ec);
		ASSERT_FALSE(ec) << FString::FromPath(snapshot).CStr() << ": " << FString::FromUtf8Lossy(ec.message()).CStr();
		ASSERT_FALSE(std::filesystem::exists(snapshot, ec)) << FString::FromPath(snapshot).CStr();
		const test::SProcessResult scan = RunOnProject({ "scan", "--json" });
		ASSERT_EQ(scan.ExitCode, 0) << scan.Output.CStr() << scan.Errors.CStr();

		const test::SProcessResult first = RunOnProject({ "cook", "--json" });
		ASSERT_EQ(first.ExitCode, 0) << first.Output.CStr() << first.Errors.CStr();
		const std::optional<SCookSummary> firstSummary = CookSummary(first);
		ASSERT_TRUE(firstSummary.has_value()) << first.Output.CStr();
		ASSERT_EQ(firstSummary->Started, 0)
			<< "the premise: the scan's snapshot holds main.blend's labels, so no label waits and the "
				"first cook exports nothing: "
			<< first.Output.CStr();
		const std::vector<FString> before = ReadCookedPaths();
		ASSERT_TRUE(
			std::any_of(before.begin(), before.end(), [] (const FString& Path) { return Path == ModelPath(); }));
		ASSERT_TRUE(std::any_of(before.begin(), before.end(), IsComposed))
			<< "the premise: the first cook has a sub-asset of the image main.blend composes from main_rough.png";

		for (const FStringView file :
			{ FStringView("textures/main_rough.png"), FStringView("textures/main_rough.png.meta") })
		{
			ASSERT_TRUE(std::filesystem::remove(models / file.ToPath(), ec)) << FString(file).CStr();
		}
	}
};
}


// The cross-piece review's labels-2 in the cook (XF3's review: Codex 1): a cook first analyzes every .blend again, so a .blend
// whose labels the registry adopted from its snapshot, and one of whose export's inputs changed on disk since, is exported
// again and cooked with its new labels - though no record waits for its labels when the cook starts. Here
// (MakeProjectWithStaleLabels) main.blend's snapshot labels hold the image it composed from main_metal.png and main_rough.png,
// and main_rough.png went: the cook succeeds with main.blend exported again, cooking no sub-asset of the image the export no
// longer composes, and its summary counts that export's Translate run, Assimp import and time (the XF3-rq review's Codex 3).
// Seen failing with CookCommandlets.cpp as at 4cd1cf32 (a resolver only when a record was LabelsPending): the second cook
// planned the snapshot's labels and failed with BUILD001 on the composed image's sub-asset ("its record's translated image
// 'Image:main_metal-main_rough' cannot be read"), exit 1, its output left as the first cook's; and as at b0a0aaa7 (before Codex
// 3) its summary said imports 0 in 43 ms. Six AssetTool runs and three Blender starts (make_fixtures.py, the build's two
// exports, the second cook's one): 3.5 s in Development, 4.5 s in Debug, over the ~2 s rule for those runs alone.
TEST_F(AssetToolRealBlenderTest, ACookExportsASnapshotsBlendAgainWhenAnInputOfItsLabelsWentAndCooksItsNewLabels)
{
	MakeProjectWithStaleLabels();
	if (IsSkipped() || HasFatalFailure())
	{
		return;
	}
	const test::SProcessResult second = RunOnProject({ "cook", "--json" });
	EXPECT_EQ(second.ExitCode, 0) << second.Output.CStr() << second.Errors.CStr();
	const std::optional<SCookSummary> summary = CookSummary(second);
	ASSERT_TRUE(summary.has_value()) << second.Output.CStr();
	EXPECT_TRUE(summary->bSucceeded) << second.Output.CStr();
	EXPECT_EQ(summary->Started, 1) << "main.blend exported again, with one Blender process: " << second.Output.CStr();
	// That export, before the plan, is the cook's work, and its summary counts it (the XF3-rq review's Codex 3): its Translate
	// run, its Assimp import, and its time - a Blender start and an export, never under 100 ms; the cook alone takes about 30.
	EXPECT_EQ(summary->Translated, 1) << second.Output.CStr();
	EXPECT_EQ(summary->Imports, 1) << second.Output.CStr();
	EXPECT_GE(summary->Milliseconds, 100) << second.Output.CStr();
	const std::vector<FString> after = ReadCookedPaths();
	EXPECT_TRUE(std::any_of(after.begin(), after.end(), [] (const FString& Path) { return Path == ModelPath(); }))
		<< second.Output.CStr();
	for (const FString& path : after)
	{
		EXPECT_FALSE(IsComposed(path)) << "a sub-asset of the snapshot's labels the new export lacks was cooked: "
			<< path.CStr();
	}
}

// The same in `cook --verify` when the run's build service cannot be made (the XF3-rq review's Codex 1): its BuildState cannot be
// opened - here a directory where BuildState.log goes, so a cook without --verify fails with exit 3 - and no label waits.
// --verify's two cooks keep no BuildState, so its resolution runs on a service of its own over the run's DDC: main.blend is
// exported again first, and both cooks plan its new labels and match. Seen failing with CookCommandlets.cpp as at 6007c054
// (that --verify went on without the re-check, with a warning): both cooks planned the snapshot's labels and failed with
// BUILD001 on the composed image's sub-asset, exit 1. Seven AssetTool runs, Blender started by make_fixtures.py, the build and
// the --verify run: 3.8 s in Development, 6.0 s in Debug, over the ~2 s rule for those runs alone.
TEST_F(AssetToolRealBlenderTest, ACookVerifyWhoseBuildStateCannotBeOpenedStillExportsASnapshotsBlendWhoseInputWent)
{
	MakeProjectWithStaleLabels();
	if (IsSkipped() || HasFatalFailure())
	{
		return;
	}
	const std::filesystem::path state = assets::GetBuildStatePath(ProjectDir);
	std::error_code ec;
	std::filesystem::remove(state, ec);
	ASSERT_FALSE(ec) << FString::FromPath(state).CStr() << ": " << FString::FromUtf8Lossy(ec.message()).CStr();
	ASSERT_TRUE(std::filesystem::create_directory(state, ec)) << FString::FromPath(state).CStr();
	const test::SProcessResult plain = RunOnProject({ "cook", "--json" });
	ASSERT_EQ(plain.ExitCode, 3) << "the premise: the run's build service cannot be made: " << plain.Output.CStr()
		<< plain.Errors.CStr();

	const test::SProcessResult verify = RunOnProject({ "cook", "--verify", "--json" });
	EXPECT_EQ(verify.ExitCode, 0) << verify.Output.CStr() << verify.Errors.CStr();
	EXPECT_FALSE(verify.Output.Contains("BUILD001")) << verify.Output.CStr();
	bool bSummary = false;
	for (const reflect::CDataTree& line : ParseJsonLines(verify.Output))
	{
		if (JsonText(line, "kind") == "verify")
		{
			bSummary = true;
			EXPECT_EQ(JsonInt(line, "differences"), 0) << verify.Output.CStr();
			EXPECT_EQ(
				JsonInt(line, "translated"),
				JsonInt(line, "cooks.0.translated") + JsonInt(line, "cooks.1.translated") + 1)
				<< "main.blend's export before the cooks, then each cook's own: " << verify.Output.CStr();
		}
	}
	EXPECT_TRUE(bSummary) << "no verify summary: " << verify.Output.CStr();
}
