#include <filesystem>
#include <fstream>
#include <optional>
#include <type_traits>
#include <vector>

#include <gtest/gtest.h>

#include "Enum.h"
#include "Config/Config.h"
#include "Containers/String.h"
#include "Platform/Platform.h"

#include <Windows.h>

using frt::FString;
using frt::FStringView;
using frt::config::CConfig;
using frt::config::EConfigLayer;
namespace platform = frt::platform;


// A reflected enum owned by the test, so the layering and round-trip behaviour is checked
// without depending on any engine enum staying the shape it is today.
enum class ETestMode : int32
{
	Off = 0,
	Low,
	High,
};

FRT_DECLARE_ENUM_REFLECTION(
	ETestMode,
	FRT_ENUM_ENTRY(ETestMode, Off),
	FRT_ENUM_ENTRY(ETestMode, Low),
	FRT_ENUM_ENTRY(ETestMode, High));


namespace
{
// Of this process's own: test runs of several configurations may share the temp directory, and each
// test removes the whole directory when it is done (PlatformTest.cpp).
std::filesystem::path MakeTempPath (FStringView Name)
{
	return std::filesystem::temp_directory_path() / FString::Format("FrtConfigTest {}", GetCurrentProcessId()).ToPath()
		/ Name.ToPath();
}


std::filesystem::path WriteLayerFile (FStringView Name, FStringView Contents)
{
	const std::filesystem::path path = MakeTempPath(Name);
	EXPECT_TRUE(platform::WriteFileText(path, Contents));
	return path;
}


// The file's bytes as stored; empty when it cannot be read.
FString ReadFile (const std::filesystem::path& Path)
{
	return platform::ReadFileText(Path, frt::ETextFileEncoding::Raw).value_or(FString());
}
}


TEST(ConfigTest, MissingKeyReturnsTheCallersDefault)
{
	CConfig config;

	EXPECT_EQ(config.Get("Display", "MonitorIndex", 3), 3);
	EXPECT_EQ(config.Get("Display", "Scale", 1.5f), 1.5f);
	EXPECT_TRUE(config.Get("Display", "VSync", true));
	EXPECT_EQ(config.Get("Display", "Name", "fallback"), "fallback");
	EXPECT_EQ(config.Get("Display", "Mode", ETestMode::High), ETestMode::High);
	EXPECT_FALSE(config.Has("Display", "MonitorIndex"));
}


TEST(ConfigTest, StrongerLayerWinsAndWeakerStillShowsThrough)
{
	CConfig config;

	const std::filesystem::path engine =
		WriteLayerFile("engine.ini", "[Display]\nMonitorIndex=0\nVSync=true\nOnlyEngine=7\n");
	const std::filesystem::path project = WriteLayerFile("project.ini", "[Display]\nMonitorIndex=1\n");
	const std::filesystem::path user = WriteLayerFile("user.ini", "[Display]\nVSync=false\n");

	ASSERT_TRUE(config.LoadLayer(EConfigLayer::Engine, engine));
	ASSERT_TRUE(config.LoadLayer(EConfigLayer::Project, project));
	ASSERT_TRUE(config.LoadLayer(EConfigLayer::User, user));

	EXPECT_EQ(config.Get("Display", "MonitorIndex", -1), 1);   // project over engine
	EXPECT_FALSE(config.Get("Display", "VSync", true));        // user over engine
	EXPECT_EQ(config.Get("Display", "OnlyEngine", -1), 7);     // only engine has it

	std::filesystem::remove_all(engine.parent_path());
}


TEST(ConfigTest, MissingLayerFileIsSkippedNotFatal)
{
	CConfig config;

	const std::filesystem::path engine = WriteLayerFile("engine-only.ini", "[Display]\nMonitorIndex=2\n");

	ASSERT_TRUE(config.LoadLayer(EConfigLayer::Engine, engine));
	EXPECT_FALSE(config.LoadLayer(EConfigLayer::User, MakeTempPath("absent.ini")));

	EXPECT_EQ(config.Get("Display", "MonitorIndex", -1), 2);

	std::filesystem::remove_all(engine.parent_path());
}


TEST(ConfigTest, ParsesBoolSpellings)
{
	CConfig config;
	config.LoadLayer(
		EConfigLayer::Engine,
		WriteLayerFile("bools.ini", "[B]\nA=true\nB=TRUE\nC=1\nD=yes\nE=on\nF=false\nG=0\nH=no\nI=off\nJ=maybe\n"));

	EXPECT_TRUE(config.Get("B", "A", false));
	EXPECT_TRUE(config.Get("B", "B", false));
	EXPECT_TRUE(config.Get("B", "C", false));
	EXPECT_TRUE(config.Get("B", "D", false));
	EXPECT_TRUE(config.Get("B", "E", false));

	EXPECT_FALSE(config.Get("B", "F", true));
	EXPECT_FALSE(config.Get("B", "G", true));
	EXPECT_FALSE(config.Get("B", "H", true));
	EXPECT_FALSE(config.Get("B", "I", true));

	// Unrecognised spelling falls back rather than reading as false, so a typo cannot
	// silently turn a feature off.
	EXPECT_TRUE(config.Get("B", "J", true));

	std::filesystem::remove_all(MakeTempPath("bools.ini").parent_path());
}


TEST(ConfigTest, PartiallyNumericValuesFallBackRatherThanTruncate)
{
	CConfig config;
	config.LoadLayer(
		EConfigLayer::Engine,
		WriteLayerFile("numbers.ini", "[N]\nRes=1920x1080\nCount=12abc\nGood=1920\nNegative=-5\nReal=0.25\nEmpty=\n"));

	EXPECT_EQ(config.Get("N", "Res", -1), -1);
	EXPECT_EQ(config.Get("N", "Count", -1), -1);
	EXPECT_EQ(config.Get("N", "Good", -1), 1920);
	EXPECT_EQ(config.Get("N", "Negative", 0), -5);
	EXPECT_EQ(config.Get("N", "Real", 0.f), 0.25f);
	EXPECT_EQ(config.Get("N", "Empty", -1), -1);

	// A negative in the file must not wrap when read as unsigned.
	EXPECT_EQ(config.Get("N", "Negative", 99u), 99u);

	std::filesystem::remove_all(MakeTempPath("numbers.ini").parent_path());
}


TEST(ConfigTest, EnumsRoundTripByName)
{
	CConfig config;
	config.LoadLayer(
		EConfigLayer::Engine, WriteLayerFile("enums.ini", "[E]\nMode=High\nLower=low\nBogus=Sideways\nNumeric=1\n"));

	EXPECT_EQ(config.Get("E", "Mode", ETestMode::Off), ETestMode::High);

	// Matching is case-insensitive, like the rest of the format.
	EXPECT_EQ(config.Get("E", "Lower", ETestMode::Off), ETestMode::Low);

	// A name that is not in the reflected set falls back.
	EXPECT_EQ(config.Get("E", "Bogus", ETestMode::Off), ETestMode::Off);

	// An integer is NOT accepted: that is the whole reason enums are stored by name.
	EXPECT_EQ(config.Get("E", "Numeric", ETestMode::Off), ETestMode::Off);

	std::filesystem::remove_all(MakeTempPath("enums.ini").parent_path());
}


TEST(ConfigTest, SetWritesToTheUserLayerAndShadowsWeakerOnes)
{
	CConfig config;
	config.LoadLayer(EConfigLayer::Engine, WriteLayerFile("shadow.ini", "[Display]\nMonitorIndex=0\n"));

	EXPECT_EQ(config.Get("Display", "MonitorIndex", -1), 0);

	config.Set("Display", "MonitorIndex", 2);
	EXPECT_EQ(config.Get("Display", "MonitorIndex", -1), 2);

	// Dropping the user layer exposes the engine value again, unmodified.
	config.ResetUserLayer();
	EXPECT_EQ(config.Get("Display", "MonitorIndex", -1), 0);

	std::filesystem::remove_all(MakeTempPath("shadow.ini").parent_path());
}


TEST(ConfigTest, SaveThenLoadRoundTripsEveryType)
{
	const std::filesystem::path userPath = MakeTempPath("save-roundtrip.ini");
	std::filesystem::remove(userPath);

	{
		CConfig config;
		config.SetUserLayerPath(userPath);

		config.Set("T", "Flag", false);
		config.Set("T", "Signed", -42);
		config.Set("T", "Unsigned", 4000000000u);
		config.Set("T", "Real", 0.125f);
		config.Set("T", "Text", "some value");
		config.Set("T", "Mode", ETestMode::Low);

		ASSERT_TRUE(config.Save());
	}

	CConfig reloaded;
	ASSERT_TRUE(reloaded.LoadLayer(EConfigLayer::User, userPath));

	EXPECT_FALSE(reloaded.Get("T", "Flag", true));
	EXPECT_EQ(reloaded.Get("T", "Signed", 0), -42);
	EXPECT_EQ(reloaded.Get("T", "Unsigned", 0u), 4000000000u);
	EXPECT_EQ(reloaded.Get("T", "Real", 0.f), 0.125f);
	EXPECT_EQ(reloaded.Get("T", "Text", ""), "some value");
	EXPECT_EQ(reloaded.Get("T", "Mode", ETestMode::Off), ETestMode::Low);

	std::filesystem::remove_all(userPath.parent_path());
}


TEST(ConfigTest, FloatSurvivesRepeatedSaveLoadWithoutDrifting)
{
	const std::filesystem::path userPath = MakeTempPath("float-drift.ini");
	std::filesystem::remove(userPath);

	constexpr float original = 0.1234567f;

	CConfig config;
	config.SetUserLayerPath(userPath);
	config.Set("T", "Value", original);

	for (int32 i = 0; i < 5; ++i)
	{
		ASSERT_TRUE(config.Save());

		CConfig reloaded;
		ASSERT_TRUE(reloaded.LoadLayer(EConfigLayer::User, userPath));
		EXPECT_EQ(reloaded.Get("T", "Value", 0.f), original);

		config = CConfig();
		config.SetUserLayerPath(userPath);
		config.Set("T", "Value", reloaded.Get("T", "Value", 0.f));
	}

	std::filesystem::remove_all(userPath.parent_path());
}


TEST(ConfigTest, SaveOnlyWritesTheUserLayer)
{
	const std::filesystem::path enginePath = WriteLayerFile("engine-untouched.ini", "[Display]\nMonitorIndex=0\n");
	const std::filesystem::path userPath = MakeTempPath("user-written.ini");
	std::filesystem::remove(userPath);

	CConfig config;
	ASSERT_TRUE(config.LoadLayer(EConfigLayer::Engine, enginePath));
	config.SetUserLayerPath(userPath);
	config.Set("Display", "MonitorIndex", 1);
	ASSERT_TRUE(config.Save());

	EXPECT_EQ(ReadFile(enginePath), "[Display]\nMonitorIndex=0\n");

	std::filesystem::remove_all(enginePath.parent_path());
}


TEST(ConfigTest, LoadingTheUserLayerRecordsTheSaveTarget)
{
	const std::filesystem::path userPath = MakeTempPath("target.ini");
	std::filesystem::remove(userPath);

	CConfig config;
	// Absent on a first run, but the path still has to be remembered so Save has somewhere
	// to go.
	EXPECT_FALSE(config.LoadLayer(EConfigLayer::User, userPath));
	EXPECT_EQ(config.GetUserLayerPath(), userPath);

	config.Set("Display", "MonitorIndex", 1);
	EXPECT_TRUE(config.Save());
	EXPECT_TRUE(std::filesystem::exists(userPath));

	std::filesystem::remove_all(userPath.parent_path());
}


// Written in place, a crash in the middle of a save would leave no settings at all. A program that holds the old file open and
// does not let it go stands for the crash here: the save fails, and nothing of the old file is touched.
TEST(ConfigTest, ASaveThatFailsLeavesTheOldFileWhole)
{
	const std::filesystem::path userPath = WriteLayerFile("whole.ini", "[Display]\nMonitorIndex=3\n");
	CConfig config;
	ASSERT_TRUE(config.LoadLayer(EConfigLayer::User, userPath));
	config.Set("Display", "MonitorIndex", 1);
	{
		const std::ifstream held(userPath, std::ios::binary);
		ASSERT_TRUE(held.is_open());
		EXPECT_FALSE(config.Save());
	}
	EXPECT_EQ(ReadFile(userPath), "[Display]\nMonitorIndex=3\n");
	uint32 files = 0u;
	for ([[maybe_unused]] const auto& entry : std::filesystem::directory_iterator(userPath.parent_path()))
	{
		++files;
	}
	EXPECT_EQ(files, 1u) << "nothing of the save that failed is left";
	EXPECT_TRUE(config.Save());
	EXPECT_EQ(ReadFile(userPath), "[Display]\nMonitorIndex=1\n");

	std::filesystem::remove_all(userPath.parent_path());
}


TEST(ConfigTest, SaveWithoutAPathFails)
{
	CConfig config;
	config.Set("Display", "MonitorIndex", 1);

	EXPECT_FALSE(config.Save());
}


TEST(ConfigTest, StringLiteralDefaultsDoNotResolveToTheBoolOverload)
{
	// Guards the bool overloads taking exactly bool: as plain overloads, `Get(S, K, "text")`
	// would pick them, because const char* to bool is a standard conversion and beats
	// const char* to FStringView.
	CConfig config;
	config.Set("T", "Text", "written");

	EXPECT_EQ(config.Get("T", "Text", "fallback"), "written");
	EXPECT_EQ(config.Get("T", "Absent", "fallback"), "fallback");

	static_assert(std::is_same_v<decltype(config.Get("T", "Text", "fallback")), FString>);
	static_assert(std::is_same_v<decltype(config.Get("T", "Flag", true)), bool>);
	static_assert(std::is_same_v<decltype(config.Get("T", "Count", 1)), int32>);
}


TEST(ConfigTest, CommandLineOverridesAreTheStrongestLayer)
{
	CConfig config;
	config.LoadLayer(EConfigLayer::Engine, WriteLayerFile("commandline.ini", "[Render]\nMode=RealTime\n"));

	const std::vector<FString> arguments = {
		"-Render:Mode=Reference",
		"--Scene:CameraPosition=1, 2, 3",
		"-Automation:CapturePath=C:/Captures/a=b",   // the first '=' ends the name
		"-Project=C:/Games/Game.frtproject",         // no section: not an override
		"-:Key=Value",
		"Render:Mode",
		"-Сцена:Час=0.25",
	};
	EXPECT_EQ(config.ApplyCommandLineArguments(arguments), 4u);

	EXPECT_EQ(config.Get("Render", "Mode", ""), "Reference");
	EXPECT_EQ(config.Get("Scene", "CameraPosition", ""), "1, 2, 3");
	EXPECT_EQ(config.Get("Automation", "CapturePath", ""), "C:/Captures/a=b");
	EXPECT_EQ(config.Get("Сцена", "Час", 0.0f), 0.25f);
	EXPECT_FALSE(config.Has("", "Key"));

	// Never saved: the overrides are not the user's settings.
	const std::filesystem::path userPath = MakeTempPath("commandline-user.ini");
	config.SetUserLayerPath(userPath);
	ASSERT_TRUE(config.Save());
	EXPECT_TRUE(std::filesystem::exists(userPath));
	EXPECT_EQ(ReadFile(userPath), "");

	std::filesystem::remove_all(userPath.parent_path());
}


TEST(ConfigTest, NonAsciiTextAndAsciiCaseRules)
{
	CConfig config;
	config.LoadLayer(
		EConfigLayer::Engine, WriteLayerFile("unicode.ini", "[Налаштування]\nНазва=Гра 漢字 😀\nKey=ascii\n"));

	EXPECT_EQ(config.Get("Налаштування", "Назва", ""), "Гра 漢字 😀");
	EXPECT_EQ(config.Get("Налаштування", "KEY", ""), "ascii");
	// Case is ignored for A-Z only, the rule Premake/project.lua shares: these are other names.
	EXPECT_FALSE(config.Has("НАЛАШТУВАННЯ", "Назва"));
	EXPECT_FALSE(config.Has("Налаштування", "НАЗВА"));

	std::filesystem::remove_all(MakeTempPath("unicode.ini").parent_path());
}
