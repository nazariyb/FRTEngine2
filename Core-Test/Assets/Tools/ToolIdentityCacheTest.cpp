// The tool identity cache (Assets/Tools/ToolIdentityCache.h; M9c decision 16), process-free: the file in a DDC folder
// under a scratch folder with a non-ASCII name, keyed by fake executable and exporter files. Invariants:
// - a stored version is found again for the same tool, executable path (any case, either separator), executable size and
//   time, and exporter size and time; a change of any one of the four stats misses (a Steam update, an exporter-only
//   update), and so does another tool's name;
// - a line that does not parse (a field too few or too many, a number that is not one) is a miss while the others still
//   answer; another header, an empty or missing file is a miss for every key;
// - a store replaces the same tool and executable's entry (a hello that differs from the cache updates it) and keeps the
//   others, keeps the newest 32, writes the whole file atomically (nothing else is left in its folder), and creates the
//   DDC folder; a field with a tab or a line break is never stored.
// With the bridge (ToolIdentityCacheBridgeTest, dev builds: CExternalTools' Blender is the out-of-process fake Blender,
// FakeBlenderChild.h):
// - a warm hit needs no start: the cached version for the executable is the status's identity, and nothing started;
// - a process's hello that differs from the cache (a handshake mismatch) updates the cache, the status's identity and its
//   generation; a restart whose process says another version than the first (wrong identity on restart) does it again.
// Seen failing: the exporter's stats left out of the match (the exporter cases hit), the replace not dropping the old
// entry (the update case found the old version first), and the oldest entries kept past the cap (the cap case found 40);
// the bridge cases with the locate ignoring the cache (no identity before a start) and a hello never stored (the cache
// kept the old version).
// Every configuration but the bridge cases: no process.
#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <optional>
#include <system_error>
#include <vector>

#include "Assets/Tools/BlenderTool.h"
#include "Assets/Tools/ExternalTools.h"
#include "Assets/Tools/FakeBlenderChild.h"
#include "Assets/Tools/ToolIdentityCache.h"
#include "BuildConfig.h"
#include "Containers/String.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"

using namespace frt;
using namespace frt::assets;


namespace
{
constexpr FStringView Version531 = "5.3.1 6dba84d904e6 io_scene_gltf2 5.3.43";
constexpr FStringView Version532 = "5.3.2 0123456789ab io_scene_gltf2 5.3.44";

SToolIdentityKey MakeKey (FStringView Exe, uint64 Size = 127372248u)
{
	SToolIdentityKey key;
	key.Tool = "Blender";
	key.Exe = FString(Exe);
	key.ExeSize = Size;
	key.ExeWriteTime = 134100000000000000;
	key.ExporterSize = 4242u;
	key.ExporterWriteTime = 134100000000001234;
	return key;
}
}


class ToolIdentityCacheTest : public ::testing::Test
{
protected:
	void SetUp () override
	{
		const ::testing::TestInfo* test = ::testing::UnitTest::GetInstance()->current_test_info();
		Dir = std::filesystem::temp_directory_path() / FString::Format("FRT Ідентичність 工具 {}", platform::GetCurrentProcessId()).ToPath()
			/ FStringView(test->name()).ToPath();
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
		ASSERT_TRUE(std::filesystem::create_directories(Dir, ec)) << FString::FromUtf8Lossy(ec.message()).CStr();
		Cache = GetToolIdentityCachePath(Dir / FStringView("Кеш DDC").ToPath());
		Exe = Dir / FStringView("Блендер 5.3").ToPath() / "blender.exe";
		Exporter = Dir / FStringView("Блендер 5.3").ToPath() / "5.3" / "scripts" / "addons_core" / "io_scene_gltf2" / "__init__.py";
		ASSERT_TRUE(platform::WriteFileText(Exe, "MZ a fake executable"));
		ASSERT_TRUE(platform::WriteFileText(Exporter, "bl_info = {'version': (5, 3, 43)}\n"));
	}

	void TearDown () override
	{
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
		std::filesystem::remove(Dir.parent_path(), ec);
	}

	[[nodiscard]] SToolIdentityKey KeyNow () const
	{
		const std::optional<SToolIdentityKey> key = MakeToolIdentityKey("Blender", Exe, Exporter);
		EXPECT_TRUE(key.has_value());
		return key.value_or(SToolIdentityKey {});
	}

	std::filesystem::path Dir;
	std::filesystem::path Cache;
	std::filesystem::path Exe;
	std::filesystem::path Exporter;
};


TEST_F(ToolIdentityCacheTest, AStoredVersionIsFoundForTheSameExecutable)
{
	const SToolIdentityKey key = KeyNow();
	EXPECT_EQ(key.Exe, FString::FromPath(platform::NormalizePath(Exe), EPathStyle::Generic));
	EXPECT_GT(key.ExeSize, 0u);
	EXPECT_NE(key.ExeWriteTime, 0);
	EXPECT_GT(key.ExporterSize, 0u);
	EXPECT_FALSE(FindToolIdentity(Cache, key).has_value()) << "no file yet";

	FString error;
	ASSERT_TRUE(StoreToolIdentity(Cache, key, Version531, &error)) << error.CStr();
	EXPECT_EQ(FindToolIdentity(Cache, key), std::optional<FString>(FString(Version531)));
	const std::optional<FString> text = platform::ReadFileText(Cache);
	ASSERT_TRUE(text.has_value());
	EXPECT_TRUE(text->StartsWith("# FRT tool identity cache 1\n")) << text->CStr();

	// The executable's path in another case and with the other separator is the same executable.
	SToolIdentityKey spelled = key;
	spelled.Exe = FString::FromPath(Exe, EPathStyle::Preferred).ToUpper();
	EXPECT_EQ(FindToolIdentity(Cache, spelled), std::optional<FString>(FString(Version531)));
	spelled.Tool = "blender";
	EXPECT_TRUE(FindToolIdentity(Cache, spelled).has_value()) << "tool names ignore case";

	// No exporter file: its stats are zero, and that is a key like any other.
	const std::optional<SToolIdentityKey> bare = MakeToolIdentityKey("Blender", Exe, Dir / "no exporter.py");
	ASSERT_TRUE(bare.has_value());
	EXPECT_EQ(bare->ExporterSize, 0u);
	EXPECT_EQ(bare->ExporterWriteTime, 0);
	EXPECT_FALSE(MakeToolIdentityKey("Blender", Dir / "no.exe", Exporter).has_value()) << "no executable, no key";
	EXPECT_FALSE(MakeToolIdentityKey("Blender", Dir, Exporter).has_value()) << "a folder is no executable";
}

TEST_F(ToolIdentityCacheTest, AChangedExecutableOrExporterMisses)
{
	const SToolIdentityKey key = KeyNow();
	ASSERT_TRUE(StoreToolIdentity(Cache, key, Version531));

	SToolIdentityKey changed = key;
	changed.ExeSize += 1u;
	EXPECT_FALSE(FindToolIdentity(Cache, changed).has_value()) << "the executable's size";
	changed = key;
	changed.ExeWriteTime += 1;
	EXPECT_FALSE(FindToolIdentity(Cache, changed).has_value()) << "the executable's time";
	changed = key;
	changed.ExporterSize += 1u;
	EXPECT_FALSE(FindToolIdentity(Cache, changed).has_value()) << "the exporter's size";
	changed = key;
	changed.ExporterWriteTime += 1;
	EXPECT_FALSE(FindToolIdentity(Cache, changed).has_value()) << "the exporter's time";
	changed = key;
	changed.Tool = "Krita";
	EXPECT_FALSE(FindToolIdentity(Cache, changed).has_value()) << "another tool";
	changed = key;
	changed.Exe = FString::FromPath(Dir / "other" / "blender.exe", EPathStyle::Generic);
	EXPECT_FALSE(FindToolIdentity(Cache, changed).has_value()) << "another executable";

	// The same on disk: an exporter-only update (its size), then an executable rewritten in place (its time).
	ASSERT_TRUE(platform::WriteFileText(Exporter, "bl_info = {'version': (5, 3, 44)}  # updated\n"));
	EXPECT_FALSE(FindToolIdentity(Cache, KeyNow()).has_value()) << "an exporter-only update";
	ASSERT_TRUE(StoreToolIdentity(Cache, KeyNow(), Version531));
	EXPECT_TRUE(FindToolIdentity(Cache, KeyNow()).has_value());
	std::error_code ec;
	std::filesystem::last_write_time(Exe, std::filesystem::last_write_time(Exe, ec) + std::chrono::seconds(10), ec);
	ASSERT_FALSE(ec) << FString::FromUtf8Lossy(ec.message()).CStr();
	EXPECT_FALSE(FindToolIdentity(Cache, KeyNow()).has_value()) << "an executable with a new time";
}

TEST_F(ToolIdentityCacheTest, ABadLineIsAMissAndTheOthersStillAnswer)
{
	const SToolIdentityKey first = MakeKey("C:/Blender A/blender.exe");
	const SToolIdentityKey second = MakeKey("C:/Blender B/blender.exe");
	const SToolIdentityKey third = MakeKey("C:/Blender C/blender.exe");
	FString text = FormatToolIdentityCache(std::vector<SToolIdentityEntry> { { first, FString(Version531) } });
	text += "Blender\tC:/Blender C/blender.exe\t1\t2\t3\t4\n";                                   // six fields
	text += "Blender\tC:/Blender C/blender.exe\tbig\t2\t3\t4\t5.3.1 x\n";                         // not a number
	text += "Blender\tC:/Blender C/blender.exe\t1\t2\t3\t4\t5.3.1 x\textra\n";                    // eight fields
	text += "Blender\tC:/Blender C/blender.exe\t-1\t2\t3\t4\t5.3.1 x\n";                          // a negative size
	text += "\n";
	text += "\tC:/Blender C/blender.exe\t1\t2\t3\t4\t5.3.1 x\n";                                  // no tool
	text += FormatToolIdentityCache(std::vector<SToolIdentityEntry> { { second, FString(Version532) } }).Mid(FStringView(ToolIdentityCacheHeader).Len() + 1u);   // after the header line
	ASSERT_TRUE(platform::WriteFileText(Cache, text));

	EXPECT_EQ(ParseToolIdentityCache(text).size(), 2u) << text.CStr();
	EXPECT_EQ(FindToolIdentity(Cache, first), std::optional<FString>(FString(Version531)));
	EXPECT_EQ(FindToolIdentity(Cache, second), std::optional<FString>(FString(Version532)));
	EXPECT_FALSE(FindToolIdentity(Cache, third).has_value());

	// CRLF line ends (an edited file) still read.
	ASSERT_TRUE(platform::WriteFileText(Cache, text.Replace("\n", "\r\n")));
	EXPECT_EQ(FindToolIdentity(Cache, second), std::optional<FString>(FString(Version532)));

	// Another header (another format) or an empty file: every key misses.
	ASSERT_TRUE(platform::WriteFileText(Cache, text.Replace("cache 1", "cache 2")));
	EXPECT_FALSE(FindToolIdentity(Cache, first).has_value());
	ASSERT_TRUE(platform::WriteFileText(Cache, ""));
	EXPECT_FALSE(FindToolIdentity(Cache, first).has_value());
	EXPECT_TRUE(ParseToolIdentityCache("Blender\tC:/b.exe\t1\t2\t3\t4\t5.3.1\n").empty()) << "no header";

	// A store over a damaged file keeps the lines that parse and drops the rest.
	ASSERT_TRUE(platform::WriteFileText(Cache, text));
	ASSERT_TRUE(StoreToolIdentity(Cache, third, "5.3.1 third"));
	const std::vector<SToolIdentityEntry> entries = ParseToolIdentityCache(platform::ReadFileText(Cache).value_or(FString()));
	ASSERT_EQ(entries.size(), 3u);
	EXPECT_EQ(entries[2].Version, "5.3.1 third");
}

TEST_F(ToolIdentityCacheTest, AStoreReplacesTheSameExecutablesEntryAndKeepsTheOthers)
{
	const SToolIdentityKey key = KeyNow();
	const SToolIdentityKey other = MakeKey("C:/Blender 4.5/blender.exe");
	SToolIdentityKey otherTool = key;
	otherTool.Tool = "FakeTool";
	ASSERT_TRUE(StoreToolIdentity(Cache, other, "4.5.3 aaaaaaaaaaaa io_scene_gltf2 4.5.1"));
	ASSERT_TRUE(StoreToolIdentity(Cache, key, Version531));
	ASSERT_TRUE(StoreToolIdentity(Cache, otherTool, "1.0.0 fake"));

	// A process's hello that differs from the cache (the same executable and stats): the new version replaces the old.
	ASSERT_TRUE(StoreToolIdentity(Cache, key, Version532));
	EXPECT_EQ(FindToolIdentity(Cache, key), std::optional<FString>(FString(Version532)));
	// After an update (new stats), the executable's old entry goes too.
	SToolIdentityKey updated = key;
	updated.ExeSize += 100u;
	ASSERT_TRUE(StoreToolIdentity(Cache, updated, Version531));
	EXPECT_FALSE(FindToolIdentity(Cache, key).has_value());
	EXPECT_EQ(FindToolIdentity(Cache, updated), std::optional<FString>(FString(Version531)));

	const std::vector<SToolIdentityEntry> entries = ParseToolIdentityCache(platform::ReadFileText(Cache).value_or(FString()));
	ASSERT_EQ(entries.size(), 3u) << "one entry per tool and executable";
	EXPECT_EQ(entries[0].Key.Exe, "C:/Blender 4.5/blender.exe");
	EXPECT_EQ(entries[1].Key.Tool, "FakeTool");
	EXPECT_EQ(entries[2].Key, updated);
	EXPECT_EQ(FindToolIdentity(Cache, other), std::optional<FString>(FString("4.5.3 aaaaaaaaaaaa io_scene_gltf2 4.5.1")));
	EXPECT_EQ(FindToolIdentity(Cache, otherTool), std::optional<FString>(FString("1.0.0 fake")));
}

TEST_F(ToolIdentityCacheTest, TheStoreKeepsTheNewestEntriesAndLeavesNothingElse)
{
	for (uint32 i = 0u; i < ToolIdentityCacheMaxEntries + 8u; ++i)
	{
		ASSERT_TRUE(StoreToolIdentity(Cache, MakeKey(FString::Format("C:/Blender {}/blender.exe", i)), FString::Format("5.3.{} build", i)));
	}
	const std::vector<SToolIdentityEntry> entries = ParseToolIdentityCache(platform::ReadFileText(Cache).value_or(FString()));
	ASSERT_EQ(entries.size(), ToolIdentityCacheMaxEntries);
	EXPECT_EQ(entries.front().Key.Exe, "C:/Blender 8/blender.exe") << "the eight oldest dropped";
	EXPECT_EQ(entries.back().Key.Exe, "C:/Blender 39/blender.exe");
	EXPECT_FALSE(FindToolIdentity(Cache, MakeKey("C:/Blender 7/blender.exe")).has_value());
	EXPECT_TRUE(FindToolIdentity(Cache, MakeKey("C:/Blender 8/blender.exe")).has_value());

	// The DDC folder holds the file and nothing else: no temporary file of the atomic writes is left.
	std::vector<FString> names;
	ASSERT_TRUE(platform::EnumerateDirectory(Cache.parent_path(), [&names] (const platform::SDirectoryEntry& Entry) { names.emplace_back(Entry.Name); }));
	EXPECT_EQ(names, (std::vector<FString> { "ToolIdentity.cache" }));
}

TEST_F(ToolIdentityCacheTest, AFieldWithATabOrLineBreakIsNeverStored)
{
	FString error;
	EXPECT_FALSE(StoreToolIdentity(Cache, KeyNow(), "5.3.1\nBlender\tC:/evil.exe\t1\t2\t3\t4\t9.9", &error));
	EXPECT_TRUE(error.Contains("tab or line break")) << error.CStr();
	EXPECT_FALSE(StoreToolIdentity(Cache, KeyNow(), "5.3.1\t6dba84d904e6"));
	EXPECT_FALSE(StoreToolIdentity(Cache, KeyNow(), ""));
	SToolIdentityKey tabbed = KeyNow();
	tabbed.Tool = "Blen\tder";
	EXPECT_FALSE(StoreToolIdentity(Cache, tabbed, Version531));
	EXPECT_FALSE(std::filesystem::exists(Cache)) << "nothing was written";
}


#if FRT_WITH_DEV_TOOLS
class ToolIdentityCacheBridgeTest : public ::testing::Test
{
protected:
	void SetUp () override
	{
		CExternalTools::Get().ResetForTest();
		const ::testing::TestInfo* test = ::testing::UnitTest::GetInstance()->current_test_info();
		std::filesystem::path base = platform::GetEnvironmentPath("FRT_USER_DATA_DIR");
		if (base.empty())
		{
			base = std::filesystem::temp_directory_path();
		}
		Dir = base / FString::Format("TIC Ідентичність {}", platform::GetCurrentProcessId()).ToPath() / FStringView(test->name()).ToPath();
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
		std::filesystem::create_directories(Dir, ec);
		Ddc = Dir / "ddc";
		Fake.emplace(Dir / "control");
		Roots = Fake->MakeRoots();
		SToolSettings settings;
		settings.DdcRoot = Ddc;
		CExternalTools::Get().Configure(settings);
		CExternalTools::Get().SetLocatorRootsForTest(Roots);
		// The cache's key for the fake: Core-Test.exe, and the exporter file its stand-in version 4.5 names (none: 0 and 0).
		const std::optional<SToolIdentityKey> key = MakeToolIdentityKey("Blender", Roots.ExeOverride,
			GetBlenderExporterFile(Roots.ExeOverride, platform::SFileVersion { 4u, 5u, 0u, 0u }));
		ASSERT_TRUE(key.has_value());
		Key = *key;
	}

	void TearDown () override
	{
		CExternalTools::Get().ResetForTest();
		std::error_code ec;
		std::filesystem::remove_all(Dir, ec);
		std::filesystem::remove(Dir.parent_path(), ec);
	}

	EBuildResult Run (SToolResult& Out) const
	{
		const std::filesystem::path source = Dir / "a.blend";
		(void)platform::WriteFileText(source, "BLENDER-v403");
		SToolRequest request;
		request.Tool = "Blender";
		request.Source = FString::FromPath(source);
		return CExternalTools::Get().Run(request, Out);
	}

	std::filesystem::path Dir;
	std::filesystem::path Ddc;
	std::optional<test::CFakeBlender> Fake;
	SToolLocatorRoots Roots;
	SToolIdentityKey Key;
};

// Decision 16: the cache is the warm start - its version for the executable is the status's identity, with no start.
TEST_F(ToolIdentityCacheBridgeTest, AWarmHitNeedsNoStart)
{
	ASSERT_TRUE(StoreToolIdentity(GetToolIdentityCachePath(Ddc), Key, "4.5.3 0123456789ab io_scene_gltf2 4.5.47"));
	const SToolStatus status = CExternalTools::Get().GetStatus("Blender");
	ASSERT_TRUE(status.bAvailable) << status.Reason.CStr();
	ASSERT_TRUE(status.Identity.has_value());
	EXPECT_EQ(status.Identity->Version, "4.5.3 0123456789ab io_scene_gltf2 4.5.47");
	EXPECT_EQ(status.Identity->BridgeVersion, GetBlenderBridgeVersion());
	EXPECT_EQ(CExternalTools::Get().EnsureIdentity("Blender"), status.Identity) << "known: nothing to start";
	EXPECT_EQ(Fake->GetStarts(), 0u);
	EXPECT_EQ(CExternalTools::Get().GetCounters().Starts, 0u);
}

// Decision 16: the hello is the truth. One that differs from the cache updates the cache, the status's identity and the
// generation; a restart whose process says another version does it again.
TEST_F(ToolIdentityCacheBridgeTest, AHandshakeMismatchUpdatesTheCacheAndTheGeneration)
{
	const std::filesystem::path cache = GetToolIdentityCachePath(Ddc);
	ASSERT_TRUE(StoreToolIdentity(cache, Key, "4.4.0 ffffffffffff io_scene_gltf2 4.4.1"));
	Fake->Set("version-2", "4.5.4");
	CExternalTools& tools = CExternalTools::Get();
	const SToolStatus before = tools.GetStatus("Blender");
	ASSERT_TRUE(before.Identity.has_value());
	EXPECT_EQ(before.Identity->Version, "4.4.0 ffffffffffff io_scene_gltf2 4.4.1") << "the cache's warm start";

	SToolResult result;
	ASSERT_EQ(Run(result), EBuildResult::Ok) << result.Log.CStr();
	EXPECT_EQ(result.Identity.Version, "4.5.3 0123456789ab io_scene_gltf2 4.5.47") << "the process's own hello";
	const SToolStatus after = tools.GetStatus("Blender");
	EXPECT_EQ(after.Identity, result.Identity);
	EXPECT_GT(after.Generation, before.Generation);
	EXPECT_EQ(FindToolIdentity(cache, Key), std::optional<FString>(FString("4.5.3 0123456789ab io_scene_gltf2 4.5.47")));

	// Wrong identity on restart: the next process says 4.5.4.
	EXPECT_EQ(tools.KillProcessesForTest(), 1u);
	ASSERT_EQ(Run(result), EBuildResult::Ok) << result.Log.CStr();
	EXPECT_EQ(result.Identity.Version, "4.5.4 0123456789ab io_scene_gltf2 4.5.47");
	const SToolStatus restarted = tools.GetStatus("Blender");
	EXPECT_EQ(restarted.Identity, result.Identity);
	EXPECT_GT(restarted.Generation, after.Generation);
	EXPECT_EQ(FindToolIdentity(cache, Key), std::optional<FString>(FString("4.5.4 0123456789ab io_scene_gltf2 4.5.47")));
	EXPECT_EQ(Fake->GetStarts(), 2u);
}
#endif
