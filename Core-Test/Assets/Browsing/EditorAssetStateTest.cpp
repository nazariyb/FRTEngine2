// What the editor's asset panels remember (Assets/Browsing/EditorAssetState.h). Invariants:
// - every field comes back from its text, names in any script among them, and the text of what came back is the same;
// - a panel is as the user left it, one that is new to him as the editor has it, and one that this editor does not know is
//   written again as it was read;
// - the recent assets of each picker are the newest first, each once, kMaxRecentAssets of them;
// - a text that is broken, of a newer editor or of another program gives the defaults with one line that says why; a value
//   that makes no sense costs that value alone, and nothing of a hostile file gets through: no number that is none, no path
//   that leaves its mount, no list without an end;
// - the file is written when the state changed, at most once in kWriteInterval seconds, and once more at the end; the last
//   state is the one that stays, also from a worker; a newer editor's file keeps every byte, and so does one that is there and
//   cannot be read, and any file when the state has no text.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include "Assets/Browsing/EditorAssetState.h"

#if FRT_WITH_DEV_TOOLS
#include <Windows.h>

#include <algorithm>
#include <filesystem>
#include <optional>
#include <system_error>
#include <vector>

#include "Assets/Discovery/DiscoveryTestUtils.h"
#include "Log/LogCapture.h"

#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"

using namespace frt;
using namespace frt::assets;


namespace
{
SAssetId MakeId (uint8 Number, uint64 SubId = 0u)
{
	SAssetId id;
	id.Guid.Bytes[0] = 0x7a;
	id.Guid.Bytes[15] = Number;
	id.SubId = SubId;
	return id;
}

// Every field as it is not by default.
EditorAssetState_D MakeState ()
{
	EditorAssetState_D state;
	state.Folder = "/Project/Зброя: \"нова\"";
	state.TileSize = 11.5f;
	state.SortColumn = "$Size";
	state.bSortDescending = true;
	state.ExpandedFolders = { "/Project", "/Project/Зброя", "/Engine/# no comment" };
	state.Recent = {
		{ FString(), { MakeId(3u) } }, { "frt.Texture", { MakeId(1u), MakeId(2u, 0xFFFFFFFFFFFFFFFFull) } }
	};
	state.CsvDelimiter = '\t';
	state.CsvDecimalSign = ',';
	state.bCsvForExcel = false;
	state.Panels = { { "Content Browser", true }, { "Inspector", false } };
	return state;
}

// A text of this format with one more line in it.
FString WithLine (FStringView Line)
{
	return FString::Format("FormatVersion: 1\n{}\n", Line);
}

FString ReadText (const std::filesystem::path& Path)
{
	const std::optional<std::vector<uint8>> bytes = platform::ReadFileBytes(Path);
	return bytes.has_value()
		? FString(FStringView(reinterpret_cast<const char*>(bytes->data()), static_cast<uint32>(bytes->size())))
		: FString();
}


// A folder of the test's own with the file in it.
struct StateFolder_T
{
	explicit StateFolder_T (FStringView Name)
		: Root(
			std::filesystem::temp_directory_path()
			/ FString::Format("FRT Стан {} {}", Name, platform::GetCurrentProcessId()).ToPath())
		, File(Root / "Local" / "Editor" / "AssetEditor.yml")
	{
		test::discovery::RemoveTree(Root);
	}

	~StateFolder_T () { test::discovery::RemoveTree(Root); }

	StateFolder_T (const StateFolder_T&) = delete;
	StateFolder_T& operator= (const StateFolder_T&) = delete;

	std::filesystem::path Root;
	std::filesystem::path File;
};
}


TEST(EditorAssetStateTest, EveryFieldComesBackFromItsText)
{
	const EditorAssetState_D state = MakeState();
	const FString text = EmitEditorAssetState(state);
	ASSERT_FALSE(text.IsEmpty());
	const EditorAssetStateText_D read = ParseEditorAssetState(text);
	EXPECT_TRUE(read.Problem.IsEmpty()) << read.Problem.CStr();
	EXPECT_EQ(read.State, state) << text.CStr();
	EXPECT_EQ(EmitEditorAssetState(read.State), text);

	const EditorAssetStateText_D fresh = ParseEditorAssetState(EmitEditorAssetState({}));
	EXPECT_TRUE(fresh.Problem.IsEmpty()) << fresh.Problem.CStr();
	EXPECT_EQ(fresh.State, EditorAssetState_D {});
}

TEST(EditorAssetStateTest, APanelThatTheFileDoesNotNameComesAsItIsAndOneThatIsNotHereIsKept)
{
	EditorAssetStateText_D read = ParseEditorAssetState(
		"FormatVersion: 1\nPanels: { Inspector: false, Assets: true, 'Of a later editor': true }\n");
	EXPECT_TRUE(read.Problem.IsEmpty()) << read.Problem.CStr();
	EXPECT_TRUE(IsPanelOpen(read.State, "Assets", false));
	EXPECT_FALSE(IsPanelOpen(read.State, "Inspector", true)) << "the user closed it";
	EXPECT_TRUE(IsPanelOpen(read.State, "Content Browser", true)) << "it came with this version";
	EXPECT_FALSE(IsPanelOpen(read.State, "Data Browser", false));
	NotePanel(read.State, "Inspector", true);
	NotePanel(read.State, "Content Browser", false);
	const std::vector<RememberedPanel_D> expected = {
		{ "Assets", true }, { "Content Browser", false }, { "Inspector", true }, { "Of a later editor", true }
	};
	EXPECT_EQ(read.State.Panels, expected);
	EXPECT_EQ(ParseEditorAssetState(EmitEditorAssetState(read.State)).State.Panels, expected);
}

TEST(EditorAssetStateTest, TheRecentAssetsOfAPickerAreTheNewestFirstAndEachOnce)
{
	EditorAssetState_D state;
	EXPECT_EQ(FindRecentAssets(state, "frt.Texture"), nullptr);
	NoteRecentAsset(state, "frt.Texture", {});
	EXPECT_EQ(FindRecentAssets(state, "frt.Texture"), nullptr) << "no asset was picked";
	for (uint8 number = 1u; number <= kMaxRecentAssets + 5u; ++number)
	{
		NoteRecentAsset(state, "frt.Texture", MakeId(number));
	}
	NoteRecentAsset(state, "frt.Mesh", MakeId(1u));
	NoteRecentAsset(state, "frt.Texture", MakeId(10u));
	const std::vector<SAssetId>* const textures = FindRecentAssets(state, "frt.Texture");
	ASSERT_NE(textures, nullptr);
	ASSERT_EQ(textures->size(), kMaxRecentAssets);
	EXPECT_EQ((*textures)[0], MakeId(10u));
	EXPECT_EQ((*textures)[1], MakeId(kMaxRecentAssets + 5u));
	EXPECT_EQ(std::ranges::count(*textures, MakeId(10u)), 1);
	const std::vector<SAssetId>* const meshes = FindRecentAssets(state, "frt.Mesh");
	ASSERT_NE(meshes, nullptr);
	EXPECT_EQ(*meshes, (std::vector<SAssetId> { MakeId(1u) }));
}

TEST(EditorAssetStateTest, RecentAssetsInAnyOrderAreFoundAndWrittenInTheirs)
{
	EditorAssetState_D state = ParseEditorAssetState(
		"FormatVersion: 1\nRecent:\n  frt.Texture: [7a000000000000000000000000000001]\n"
		"  frt.Mesh: [7a000000000000000000000000000002]\n  Абетка: [7a000000000000000000000000000003]\n"
		"  frt.Animation: [7a000000000000000000000000000004]\n").State;
	ASSERT_EQ(state.Recent.size(), 4u);
	for (const FStringView type : { "frt.Texture", "frt.Mesh", "Абетка", "frt.Animation" })
	{
		NoteRecentAsset(state, type, MakeId(9u));
	}
	EXPECT_EQ(state.Recent.size(), 4u) << "each type once";
	const FString text = EmitEditorAssetState(state);
	ASSERT_FALSE(text.IsEmpty());
	EXPECT_EQ(ParseEditorAssetState(text).State, state) << text.CStr();
}

TEST(EditorAssetStateTest, WhatIsBrokenOrOfAnotherFormatGivesTheDefaults)
{
	const auto expectDefaults = [] (FStringView Text, FStringView Problem, bool bNewer)
	{
		SCOPED_TRACE(FString(Text).CStr());
		const EditorAssetStateText_D read = ParseEditorAssetState(Text);
		EXPECT_EQ(read.State, EditorAssetState_D {});
		EXPECT_TRUE(read.Problem.View().Contains(Problem)) << read.Problem.CStr();
		EXPECT_FALSE(read.Problem.IsEmpty());
		EXPECT_FALSE(read.Problem.View().Contains('\n')) << "one line";
		EXPECT_EQ(read.bNewer, bNewer);
	};
	const FString whole = EmitEditorAssetState(MakeState());
	expectDefaults("", "", false);
	expectDefaults("Browser: { Folder: [", "line 1", false);
	expectDefaults(FStringView("\0\0\0\0", 4u), "", false);
	expectDefaults("\xff\xfe not text", "", false);
	expectDefaults("[1, 2]", "FormatVersion", false);
	expectDefaults("Browser: { TileSize: 9 }", "FormatVersion", false);
	expectDefaults("FormatVersion: soon\nBrowser: { TileSize: 9 }", "FormatVersion", false);
	expectDefaults("FormatVersion: 0\nBrowser: { TileSize: 9 }", "the format 0", false);
	expectDefaults("FormatVersion: 2\nBrowser: { TileSize: 9 }", "the format 2", true);
	// Cut anywhere by a crash, it is read as far as it makes sense, and never as something else.
	for (uint32 length = 0u; length < whole.Len(); length += 7u)
	{
		const EditorAssetStateText_D read = ParseEditorAssetState(FStringView(whole.View().GetData(), length));
		EXPECT_FALSE(read.bNewer);
		EXPECT_LE(read.State.ExpandedFolders.size(), 3u);
	}
}

TEST(EditorAssetStateTest, AValueThatMakesNoSenseCostsThatValueAlone)
{
	struct Case_D
	{
		FStringView Line;
		FStringView Problem;
	};


	static constexpr Case_D kCases[] = {
		{ "Browser: { TileSize: .nan }", "TileSize" },
		{ "Browser: { TileSize: .inf }", "TileSize" },
		{ "Browser: { TileSize: -7 }", "TileSize" },
		{ "Browser: { TileSize: 1e30 }", "TileSize" },
		{ "Browser: { TileSize: [7] }", "TileSize" },
		{ "Browser: { Folder: 'C:\\Windows' }", "Folder" },
		{ "Browser: { Folder: /Project/../../Windows }", "Folder" },
		{ "Browser: { Folder: [/Project] }", "Folder" },
		{ "Browser: { Descending: perhaps }", "Descending" },
		{ "Browser: { Expanded: /Project }", "Expanded" },
		{ "Browser: { Expanded: [../.., { a: b }] }", "Expanded" },
		{ "Browser: [1]", "Browser" },
		{ "Recent: 5", "Recent" },
		{ "Recent: { frt.Texture: [здобич, 7a00, 'x:1'] }", "Recent" },
		{ "Csv: { Delimiter: ',,' }", "Delimiter" },
		{ "Csv: { Delimiter: '' }", "Delimiter" },
		{ "Csv: { DecimalSign: x }", "DecimalSign" },
		{ "Csv: { ForExcel: 7.5 }", "ForExcel" },
		{ "Panels: Inspector", "Panels" },
		{ "Panels: [Inspector]", "Panels" },
		{ "Panels: { Inspector: ajar }", "Panels" },
		{ "Shortcuts: { Ctrl+S: format }", "Shortcuts" },
		{ "Browser: { Colour: red }", "Colour" },
	};
	for (const auto& [line, problem] : kCases)
	{
		SCOPED_TRACE(FString(line).CStr());
		const EditorAssetStateText_D read = ParseEditorAssetState(WithLine(line));
		EXPECT_EQ(read.State, EditorAssetState_D {});
		EXPECT_TRUE(read.Problem.View().Contains(problem)) << read.Problem.CStr();
		EXPECT_FALSE(read.bNewer);
	}
	const EditorAssetStateText_D mixed = ParseEditorAssetState(
		"FormatVersion: 1\nBrowser: { TileSize: .nan, Sort: $Size, Folder: /Project/Зброя }\nCsv: { Delimiter: ;;, DecimalSign: ',' }\n");
	EXPECT_EQ(mixed.State.SortColumn, "$Size");
	EXPECT_EQ(mixed.State.Folder, "/Project/Зброя");
	EXPECT_EQ(mixed.State.TileSize, EditorAssetState_D {}.TileSize);
	EXPECT_EQ(mixed.State.CsvDecimalSign, ',');
	EXPECT_EQ(mixed.State.CsvDelimiter, ',');
	EXPECT_TRUE(mixed.Problem.View().EndsWith(", and 1 more")) << mixed.Problem.CStr();
}

TEST(EditorAssetStateTest, NoListOfAHostileFileIsWithoutAnEnd)
{
	FString text = "FormatVersion: 1\nBrowser:\n  Expanded:\n";
	for (uint32 i = 0u; i < 20000u; ++i)
	{
		text += FString::Format("    - /Project/{}\n", i);
	}
	text += "Recent:\n";
	for (uint32 type = 0u; type < 400u; ++type)
	{
		text += FString::Format("  Type{}: [", type);
		for (uint32 i = 0u; i < 40u; ++i)
		{
			SAssetId id = MakeId(static_cast<uint8>(i));
			text += FString::Format("{}{}", i == 0u ? "" : ", ", id.Guid.ToString());
		}
		text += "]\n";
	}
	const EditorAssetStateText_D read = ParseEditorAssetState(text);
	EXPECT_EQ(read.State.ExpandedFolders.size(), 4096u);
	EXPECT_EQ(read.State.Recent.size(), 256u);
	for (const RecentAssets_D& recent : read.State.Recent)
	{
		EXPECT_EQ(recent.Assets.size(), kMaxRecentAssets);
	}
	EXPECT_FALSE(read.Problem.IsEmpty());
}

TEST(EditorAssetStateTest, TheFileIsWrittenWhenTheStateChangedAndNotMoreOftenThanItMay)
{
	const StateFolder_T folder("Файл");
	EditorAssetState_D state;
	{
		EditorAssetStateFile_T unread;
		unread.Update(MakeState(), 100.0);
		unread.Flush(MakeState());
		EXPECT_FALSE(std::filesystem::exists(folder.Root)) << "without Load nothing is ever written";
	}
	EditorAssetStateFile_T file;
	{
		const test::CLogCapture log;
		state = file.Load(folder.File);
		EXPECT_TRUE(log.GetEntries().empty()) << "there is no file at first, and that is nothing to speak of";
	}
	EXPECT_EQ(state, EditorAssetState_D {});
	file.Update(state, 0.0);
	EXPECT_FALSE(std::filesystem::exists(folder.File));
	state.TileSize = 9.0f;
	file.Update(state, 1.0);
	EXPECT_EQ(ParseEditorAssetState(ReadText(folder.File)).State.TileSize, 9.0f);
	state.TileSize = 10.0f;
	file.Update(state, 1.0 + EditorAssetStateFile_T::kWriteInterval - 0.1);
	EXPECT_EQ(ParseEditorAssetState(ReadText(folder.File)).State.TileSize, 9.0f) << "too early";
	file.Update(state, 1.0 + EditorAssetStateFile_T::kWriteInterval + 0.1);
	EXPECT_EQ(ParseEditorAssetState(ReadText(folder.File)).State.TileSize, 10.0f);
	state.Folder = "/Project/Зброя";
	file.Flush(state);
	EXPECT_EQ(ParseEditorAssetState(ReadText(folder.File)).State, state);

	EditorAssetStateFile_T next;
	EXPECT_EQ(next.Load(folder.File), state);
}

TEST(EditorAssetStateTest, FromAWorkerTheLastStateIsTheOneThatStays)
{
	const StateFolder_T folder("Робітник");
	jobs::SWorkerPoolDesc desc;
	desc.ThreadCount = 2u;
	jobs::CWorkerPool pool(desc);
	EditorAssetStateFile_T file(&pool);
	EditorAssetState_D state = file.Load(folder.File);
	for (uint32 i = 0u; i < 50u; ++i)
	{
		state.TileSize = 2.0f + static_cast<float>(i);
		file.Update(state, 10.0 * i);
	}
	file.Flush(state);
	EXPECT_EQ(ParseEditorAssetState(ReadText(folder.File)).State.TileSize, 51.0f) << "it is written before it returns";
	EXPECT_TRUE(pool.PumpUntil([&pool] { return pool.IsIdle(); }, 60.0));
	EXPECT_EQ(ParseEditorAssetState(ReadText(folder.File)).State.TileSize, 51.0f) << "none of the older ones after it";
}

TEST(EditorAssetStateTest, ABrokenFileIsReplacedAndANewerEditorsKeepsEveryByte)
{
	const StateFolder_T folder("Чужий");
	std::error_code ec;
	std::filesystem::create_directories(folder.File.parent_path(), ec);
	const auto load = [&folder] (FStringView Text, uint32 Lines)
	{
		EXPECT_TRUE(platform::WriteFileText(folder.File, Text));
		const test::CLogCapture log;
		EditorAssetStateFile_T file;
		EditorAssetState_D state = file.Load(folder.File);
		EXPECT_EQ(state, EditorAssetState_D {});
		EXPECT_EQ(log.GetEntries().size(), Lines);
		state.TileSize = 9.0f;
		file.Update(state, 1.0);
		file.Flush(state);
		return ReadText(folder.File);
	};
	EXPECT_EQ(ParseEditorAssetState(load("Browser: [[[", 1u)).State.TileSize, 9.0f);
	EXPECT_EQ(
		ParseEditorAssetState(load("FormatVersion: 1\nA: 1\nB: 2\nBrowser: { TileSize: -1 }\n", 1u)).State.TileSize,
		9.0f);
	constexpr FStringView kNewer = "FormatVersion: 2\nBrowser: { Tiles: large }\n";
	EXPECT_EQ(load(kNewer, 1u), kNewer);
}

TEST(EditorAssetStateTest, AFileThatIsThereAndCannotBeReadIsNotWrittenOver)
{
	const StateFolder_T folder("Зайнятий");
	std::error_code ec;
	std::filesystem::create_directories(folder.File.parent_path(), ec);
	const FString text = EmitEditorAssetState(MakeState());
	ASSERT_TRUE(platform::WriteFileText(folder.File, text));
	EditorAssetStateFile_T file;
	EditorAssetState_D state;
	{
		// As a backup or a virus scanner holds it.
		const HANDLE holder =
			CreateFileW(folder.File.c_str(), GENERIC_READ, 0u, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		ASSERT_NE(holder, INVALID_HANDLE_VALUE);
		const test::CLogCapture log;
		state = file.Load(folder.File);
		EXPECT_EQ(log.GetEntries().size(), 1u);
		CloseHandle(holder);
	}
	EXPECT_EQ(state, EditorAssetState_D {});
	state.TileSize = 9.0f;
	file.Update(state, 1.0);
	file.Flush(state);
	EXPECT_EQ(ReadText(folder.File), text) << "what the user had is there at the next start";
}

TEST(EditorAssetStateTest, AStateWithoutATextLeavesTheFileAsItWas)
{
	const StateFolder_T folder("Без тексту");
	EditorAssetStateFile_T file;
	EditorAssetState_D state = file.Load(folder.File);
	state.TileSize = 9.0f;
	file.Update(state, 1.0);
	const FString before = ReadText(folder.File);
	ASSERT_FALSE(before.IsEmpty());
	state.Recent = { { "frt.Mesh", { MakeId(1u) } }, { "frt.Mesh", { MakeId(2u) } } };
	ASSERT_TRUE(EmitEditorAssetState(state).IsEmpty()) << "a map says no key twice";
	const test::CLogCapture log;
	file.Update(state, 100.0);
	file.Flush(state);
	EXPECT_EQ(ReadText(folder.File), before);
	EXPECT_EQ(log.GetEntries().size(), 1u) << "said once";
}
#endif
