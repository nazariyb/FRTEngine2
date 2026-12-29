// What the source code names, against a registry (Assets/Meta/CodeUses.h; design §12.8), over a scratch project with
// non-ASCII paths: which asset a use leads to (its GUID, a GUID it took over, a path now and a former one; of two files with
// one GUID the one it names) and what is wrong with it (REF008, REF010, REF006), with the GUID that would put it right; the
// edit that writes the right GUID and path, which changes no other byte, writes a file
// whole or not at all, and only while it is the file that was scanned; the table of a live host, which follows the files'
// batches and the registry, reads a busy file later, and answers a command by its file, line and column; and validation,
// which reports the uses of the whole project or of what a commit holds. Dev builds only.
#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <memory>
#include <optional>
#include <vector>

#include "Assets/Documents/DocumentTestTypes.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Reflect/ScopedTestTypes.h"
#include "TestCommon.h"
#include "TestProcess.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/FileWatcherService.h"
#include "Assets/Meta/AssetCommands.h"
#include "Assets/Meta/CodeUses.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Meta/MetaTypes.h"
#include "Assets/Meta/Validation.h"
#include "Assets/Registry/RegistryView.h"
#include "BuildConfig.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"

#include <Windows.h>

using namespace frt;
using namespace frt::assets;
using frt::test::rules::DescribeDiagnostics;


#if FRT_WITH_DEV_TOOLS
namespace
{
constexpr FStringLiteral kRock = "5c0e1d2f3a4b4c5d8e9f0a1b2c3d4e5f";
constexpr FStringLiteral kSand = "6d1f2e3a4b5c4d6e9f0a1b2c3d4e5f60";
constexpr FStringLiteral kOldRock = "7e2a3f4b5c6d4e7f8a0b1c2d3e4f5061";   // an asset that Rock took over
constexpr FStringLiteral kUnknown = "8f3b4a5c6d7e4f809b1c2d3e4f506172";
constexpr FStringLiteral kNoGuid = "00000000000000000000000000000000";

[[nodiscard]] SGuid GuidOf (FStringView Text)
{
	return SGuid::Parse(Text).value_or(SGuid {});
}


class CodeUsesTest_T : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
		Tree = std::make_unique<test::rules::CRulesTree>("Код і ресурси");
		Tree->WriteEngineRules("FormatVersion: 1\n");
		Tree->WriteProjectRules("FormatVersion: 1\nScan:\n  Raw: [ \"/Project/**/*.bin\" ]\n");
		WriteAsset("Дані/Камінь.bin", kRock, { FString("/Project/Старі/Камінь.bin") }, { GuidOf(kOldRock) });
		WriteAsset("Дані/Пісок.bin", kSand);
		Source = Tree->Tree.ProjectDir() / "Source";
		Pool = std::make_unique<jobs::CWorkerPool>(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	}

	virtual void TearDown () override
	{
		Uses.reset();
		if (Registry != nullptr)
		{
			Registry->ShutDown();
			Registry.reset();
		}
		Watcher.reset();
		Pool.reset();
		Tree.reset();
	}

	void WriteAsset (
		FStringView Relative,
		FStringView Guid,
		std::vector<FString> FormerPaths = {},
		std::vector<SGuid> Aliases = {}) const
	{
		SAssetMeta meta;
		meta.Guid = GuidOf(Guid);
		meta.FormerPaths = std::move(FormerPaths);
		meta.Aliases = std::move(Aliases);
		FString text;
		ASSERT_TRUE(EmitMeta(meta, text));
		Tree->WriteProjectContent(Relative, Relative);
		Tree->WriteProjectContent(FString::Format("{}.meta", Relative), text);
	}

	// Name's path as CodeUse_D::File has it.
	[[nodiscard]] FString FileOf (FStringView Name) const
	{
		return FString::FromPath(platform::NormalizePath(Source / Name.ToPath()), EPathStyle::Generic);
	}

	void WriteSource (FStringView Name, FStringView Text) const
	{
		test::rules::WriteFile(Source / Name.ToPath(), Text);
	}

	[[nodiscard]] FString ReadSource (FStringView Name) const
	{
		return platform::ReadFileText(Source / Name.ToPath(), ETextFileEncoding::Raw).value_or(FString("(unreadable)"));
	}

	void StartRegistry (bool bWatched = false)
	{
		SAssetRegistryDesc desc;
		desc.Mounts = std::make_shared<const CMountTable>(Tree->Resolve());
		desc.Pool = Pool.get();
		desc.bLoadSnapshots = false;
		desc.bSnapshotAtShutDown = false;
		if (bWatched)
		{
			SFileWatcherSettings settings;
			settings.SettleMs = 50u;
			Watcher = std::make_unique<CFileWatcherService>(settings);
			for (const SMount& mount : desc.Mounts->GetMounts())
			{
				Watcher->AddMount(mount.ContentDir);
			}
			desc.Watcher = Watcher.get();
		}
		Registry = std::make_unique<CAssetRegistry>(std::move(desc));
		Registry->Start();
		ASSERT_TRUE(Registry->WaitForInitialScan(60.0));
	}

	void Frame () const
	{
		if (Watcher != nullptr)
		{
			Watcher->Pump();
		}
		Pool->PumpCompletions();
		Registry->Pump();
		if (Uses != nullptr)
		{
			Uses->Pump();
		}
	}

	template <typename TDone>
	[[nodiscard]] bool FramesUntil (TDone&& Done) const
	{
		return test::WaitUntil([&]
		{
			Frame();
			return Done();
		}, std::chrono::seconds(60));
	}

	// The uses of Source/ as a tool finds them.
	[[nodiscard]] std::vector<CodeUse_D> Find ()
	{
		Scan = ScanCodeFiles(Registry->GetSourceDirs());
		EXPECT_TRUE(Scan.Unread.empty());
		return ResolveCodeUses(Scan, Registry->Live());
	}

	[[nodiscard]] std::optional<SDiagnostic> Check (const CodeUse_D& Use) const
	{
		return CheckCodeUse(Registry->Live(), Registry->GetMounts(), Use);
	}

	[[nodiscard]] CodePin_D PinOf (const CodeUse_D& Use) const
	{
		return CodePin_D { Use, Scan.Files.at(Use.File).Hash, Use.Resolved };
	}

	// The paths of the snapshot's uses, in order.
	[[nodiscard]] std::vector<FString> PathsInTable () const
	{
		std::vector<FString> paths;
		if (const std::shared_ptr<const std::vector<CodeUse_D>> snapshot = Uses->GetSnapshot(); snapshot != nullptr)
		{
			for (const CodeUse_D& use : *snapshot)
			{
				paths.push_back(use.Path);
			}
		}
		return paths;
	}

	std::unique_ptr<test::rules::CRulesTree> Tree;
	std::filesystem::path Source;
	std::unique_ptr<jobs::CWorkerPool> Pool;
	std::unique_ptr<CFileWatcherService> Watcher;
	std::unique_ptr<CAssetRegistry> Registry;
	std::unique_ptr<CodeUses_T> Uses;
	CodeScan_D Scan;
};


[[nodiscard]] FString GuidForm (FStringView Guid, FStringView Path)
{
	return FString::Format("FRT_ASSET(\"{}\", \"{}\")", Guid, Path);
}

[[nodiscard]] FString PathForm (FStringView Path)
{
	return FString::Format("FRT_ASSET(\"{}\")", Path);
}

constexpr FStringLiteral kRockPath = "/Project/Дані/Камінь.bin";
constexpr FStringLiteral kOldRockPath = "/Project/Старі/Камінь.bin";
}


TEST_F(CodeUsesTest_T, AUseLeadsToItsAssetByEveryNameItHasOrHadAndIsToldWhatIsWrongWithIt)
{
	struct Case_D
	{
		FString Text;
		FStringView Names;   // the GUID of what it leads to; empty: nothing
		uint32 Code = 0u;
		FStringView Says;
	};


	const Case_D cases[] = {
		{ GuidForm(kRock, kRockPath), kRock, 0u, "" },
		{ GuidForm(kRock, ""), kRock, 0u, "" },
		{ GuidForm(kRock, kOldRockPath), kRock, Ref006, "'/Project/Старі/Камінь.bin'" },
		{ GuidForm(kRock, "/Project/Дані/Пісок.bin"), kRock, Ref006, "is not the one of the asset any more" },
		{
			GuidForm(kOldRock, kRockPath), kRock, Ref006,
			"by a former GUID, 7e2a3f4b5c6d4e7f8a0b1c2d3e4f5061: it is 5c0e1d2f3a4b4c5d8e9f0a1b2c3d4e5f now"
		},
		{
			PathForm(kRockPath), kRock, kRef010,
			"write its GUID too, 5c0e1d2f3a4b4c5d8e9f0a1b2c3d4e5f (`FRT.bat assets scan-code --fix` does)"
		},
		{ PathForm(kOldRockPath), kRock, kRef010, "it says '/Project/Старі/Камінь.bin'" },
		{ PathForm("/Project/Нема.bin"), "", kRef008, "no asset is at '/Project/Нема.bin', nor was one" },
		{
			GuidForm(kUnknown, "/Project/Нема.bin"), "", kRef008,
			"no asset has the GUID 8f3b4a5c6d7e4f809b1c2d3e4f506172"
		},
		{
			GuidForm(kUnknown, kRockPath), "", kRef008,
			"the asset at '/Project/Дані/Камінь.bin' has the GUID 5c0e1d2f3a4b4c5d8e9f0a1b2c3d4e5f"
		},
		{
			PathForm(FString(kRockPath) + "#Частина"), "", kRef008,
			"'/Project/Дані/Камінь.bin' has no sub-asset or row 'Частина'"
		},
		{ GuidForm(kNoGuid, kRockPath), kRock, kRef010, "by its path alone" },
	};
	FString text = "// Гра\n";
	for (const Case_D& one : cases)
	{
		text += FString::Format("\t{};\n", one.Text);
	}
	WriteSource("Гра.cpp", text);
	StartRegistry();
	const std::vector<CodeUse_D> uses = Find();
	ASSERT_EQ(uses.size(), std::size(cases));
	const std::vector<std::optional<SDiagnostic>> together =
		CheckCodeUses(Registry->Live(), Registry->GetMounts(), uses);
	ASSERT_EQ(together.size(), uses.size());
	for (size_t i = 0u; i < uses.size(); ++i)
	{
		EXPECT_EQ(uses[i].Resolved.Guid, GuidOf(cases[i].Names)) << cases[i].Text.CStr();
		const std::optional<SDiagnostic> problem = Check(uses[i]);
		ASSERT_EQ(problem.has_value(), cases[i].Code != 0u) << cases[i].Text.CStr();
		ASSERT_EQ(together[i].has_value(), problem.has_value()) << cases[i].Text.CStr();
		if (!problem.has_value())
		{
			continue;
		}
		EXPECT_EQ(together[i]->Message, problem->Message);
		EXPECT_EQ(problem->Code, cases[i].Code) << cases[i].Text.CStr();
		EXPECT_EQ(problem->Severity, cases[i].Code == Ref006 ? ESeverity::Info : ESeverity::Warning);
		EXPECT_TRUE(problem->Message.Contains(cases[i].Says)) << problem->Message.CStr();
		EXPECT_EQ(problem->Subject, "/Project");
		EXPECT_EQ(problem->File, "Source/Гра.cpp");
		EXPECT_EQ(problem->Line, i + 2u);
		EXPECT_EQ(problem->Column, 2u);
		EXPECT_EQ(problem->FieldPath, FString::Format("Source/Гра.cpp:{}:2", i + 2u));
	}
}

// A file copied together with its .meta: until one of the two has a GUID of its own, a lookup by the GUID finds the first of
// them by path, which is the copy here.
TEST_F(CodeUsesTest_T, OfTwoFilesWithOneGuidAUseMeansTheOneAtItsPathAndNoneGetsThatGuid)
{
	constexpr FStringLiteral copy = "/Project/Арка/Камінь.bin";
	WriteAsset("Арка/Камінь.bin", kRock);
	const FString text =
		GuidForm(kRock, kRockPath) + ";\n" + GuidForm(kRock, copy) + ";\n" + PathForm(kRockPath) + ";\n";
	WriteSource("A.cpp", text);
	StartRegistry();
	const std::vector<CodeUse_D> uses = Find();
	ASSERT_EQ(uses.size(), 3u);
	EXPECT_FALSE(Check(uses[0]).has_value()) << Check(uses[0])->Message.CStr();
	EXPECT_FALSE(Check(uses[1]).has_value()) << Check(uses[1])->Message.CStr();
	const std::optional<SDiagnostic> byPath = Check(uses[2]);
	ASSERT_TRUE(byPath.has_value());
	EXPECT_EQ(byPath->Code, kRef010);
	EXPECT_TRUE(byPath->Message.Contains(FString::Format("names '{}'", kRockPath))) << byPath->Message.CStr();

	// With the GUID in it, the third would lead to the copy.
	const CodePin_D pin[] = { PinOf(uses[2]) };
	const CodePinResult_D result = PinCodeUses(Registry->Live(), pin);
	EXPECT_TRUE(result.Pinned.empty());
	EXPECT_EQ(ReadSource("A.cpp"), text);
	ASSERT_EQ(result.Refused.size(), 1u);
	EXPECT_TRUE(result.Refused[0].Message.Contains(copy)) << result.Refused[0].Message.CStr();
	EXPECT_TRUE(result.Refused[0].Message.Contains(kRockPath)) << result.Refused[0].Message.CStr();
	EXPECT_TRUE(result.Refused[0].Message.Contains("META003")) << result.Refused[0].Message.CStr();
}

TEST_F(CodeUsesTest_T, ThePinWritesTheNamesOfTodayAndNoOtherByteOfTheFile)
{
	const FString text = FString::Format(
		"// Гра\r\nauto a = FRT_ASSET( /* the rock */\r\n\t\"{}\");\r\nauto b = {}; auto c = {};\nauto d = {};\n\n\n",
		kOldRockPath, GuidForm(kOldRock, kOldRockPath), GuidForm(kSand, "/Project/Дані/Пісок.bin"),
		PathForm("/Project/Нема.bin"));
	WriteSource("Гра.cpp", text);
	StartRegistry();
	const std::vector<CodeUse_D> uses = Find();
	ASSERT_EQ(uses.size(), 4u);
	const CodePin_D pins[] = { PinOf(uses[1]), PinOf(uses[0]), PinOf(uses[2]) };   // in any order

	const CodePinResult_D dry = PinCodeUses(Registry->Live(), pins, true);
	EXPECT_EQ(dry.Pinned, (std::vector<CodeUse_D> { uses[0], uses[1] })) << "the third says what it should already";
	EXPECT_TRUE(dry.Notice.IsEmpty());
	EXPECT_EQ(ReadSource("Гра.cpp"), text) << "a dry run writes nothing";

	const CodePinResult_D result = PinCodeUses(Registry->Live(), pins);
	EXPECT_TRUE(result.Refused.empty()) << DescribeDiagnostics(result.Refused).CStr();
	EXPECT_EQ(result.Pinned, dry.Pinned);
	EXPECT_EQ(result.Notice, "Гра.cpp written: undo it in your code editor");
	EXPECT_EQ(
		ReadSource("Гра.cpp"),
		FString::Format(
			"// Гра\r\nauto a = FRT_ASSET( /* the rock */\r\n\t\"{}\", \"{}\");\r\nauto b = {}; auto c = {};\nauto d = {};\n\n\n",
			kRock, kRockPath, GuidForm(kRock, kRockPath), GuidForm(kSand, "/Project/Дані/Пісок.bin"),
			PathForm("/Project/Нема.bin")));
	const std::vector<CodeUse_D> after = Find();
	ASSERT_EQ(after.size(), 4u);
	EXPECT_FALSE(Check(after[0]).has_value());
	EXPECT_FALSE(Check(after[1]).has_value());
}

// The GUID was right all the time, and the path is what was written: the notice says that. With one use among them whose GUID
// was not there, it says as much as before. (Fails when every pin is told of in the same words.)
TEST_F(CodeUsesTest_T, ThePinOfAnOldPathSaysThatItWroteThePath)
{
	WriteSource("Гра.cpp", GuidForm(kRock, kOldRockPath) + ";\n");
	WriteSource("Меню.cpp", GuidForm(kRock, kOldRockPath) + ";\n" + PathForm("/Project/Дані/Пісок.bin") + ";\n");
	StartRegistry();
	const std::vector<CodeUse_D> uses = Find();
	ASSERT_EQ(uses.size(), 3u);
	const CodePin_D path[] = { PinOf(uses[0]) };
	CodePinResult_D result = PinCodeUses(Registry->Live(), path);
	EXPECT_EQ(result.Notice, "Wrote the new path into Гра.cpp: undo it in your code editor");
	EXPECT_EQ(ReadSource("Гра.cpp"), GuidForm(kRock, kRockPath) + ";\n");
	const CodePin_D both[] = { PinOf(uses[1]), PinOf(uses[2]) };
	result = PinCodeUses(Registry->Live(), both);
	EXPECT_EQ(result.Pinned.size(), 2u) << DescribeDiagnostics(result.Refused).CStr();
	EXPECT_EQ(result.Notice, "Меню.cpp written: undo it in your code editor");
}

TEST_F(CodeUsesTest_T, AFileIsWrittenWithAllItsPinsOrWithNone)
{
	const FString text = PathForm(kRockPath) + ";\n" + PathForm("/Project/Дані/Пісок.bin") + ";\n";
	WriteSource("A.cpp", text);
	WriteSource("B.cpp", text);
	StartRegistry();
	const std::vector<CodeUse_D> uses = Find();
	ASSERT_EQ(uses.size(), 4u);
	std::vector<CodePin_D> pins;
	for (const CodeUse_D& use : uses)
	{
		pins.push_back(PinOf(use));
	}

	// Changed since the scan: that file keeps its new bytes, the other is written.
	WriteSource("A.cpp", "\n" + text);
	CodePinResult_D result = PinCodeUses(Registry->Live(), pins);
	ASSERT_EQ(result.Refused.size(), 1u) << DescribeDiagnostics(result.Refused).CStr();
	EXPECT_TRUE(result.Refused[0].Message.Contains("has changed since it was scanned"));
	EXPECT_EQ(result.Refused[0].File, uses[0].File);
	EXPECT_EQ(result.Refused[0].Severity, ESeverity::Error);
	EXPECT_EQ(result.Pinned, (std::vector<CodeUse_D> { uses[2], uses[3] }));
	EXPECT_EQ(result.Notice, "B.cpp written: undo it in your code editor");
	EXPECT_EQ(ReadSource("A.cpp"), "\n" + text);

	// One target that is not there, or is no whole asset: neither of the file's two is written.
	WriteSource("A.cpp", text);
	const std::vector<CodeUse_D> again = Find();
	for (const SAssetId& target : { SAssetId { GuidOf(kUnknown), 0u }, SAssetId { GuidOf(kRock), 5u }, SAssetId {} })
	{
		const CodePin_D wrong[] = {
			PinOf(again[0]), CodePin_D { again[1], Scan.Files.at(again[1].File).Hash, target }
		};
		result = PinCodeUses(Registry->Live(), wrong);
		EXPECT_EQ(result.Refused.size(), 1u) << DescribeDiagnostics(result.Refused).CStr();
		EXPECT_TRUE(result.Pinned.empty());
		EXPECT_TRUE(result.Notice.IsEmpty());
		EXPECT_TRUE(DescribeDiagnostics(result.Refused).Contains("so no FRT_ASSET of this file was changed"))
			<< DescribeDiagnostics(result.Refused).CStr();
		EXPECT_EQ(ReadSource("A.cpp"), text);
	}

	const std::filesystem::path file = Source / "A.cpp";
	ASSERT_TRUE(::SetFileAttributesW(file.c_str(), FILE_ATTRIBUTE_READONLY));
	const CodePin_D pin[] = { PinOf(again[0]) };
	for (const bool bDryRun : { false, true })
	{
		result = PinCodeUses(Registry->Live(), pin, bDryRun);
		EXPECT_EQ(result.Refused.size(), 1u) << "dry run: " << bDryRun;
		EXPECT_TRUE(DescribeDiagnostics(result.Refused).Contains("read-only")) << "dry run: " << bDryRun;
		EXPECT_TRUE(result.Pinned.empty());
	}
	EXPECT_TRUE(::SetFileAttributesW(file.c_str(), FILE_ATTRIBUTE_NORMAL));
	EXPECT_EQ(ReadSource("A.cpp"), text);
}

TEST_F(CodeUsesTest_T, TheRefusalOfAReadOnlyFileNamesTheFirstUseThatWouldChange)
{
	WriteSource("A.cpp", GuidForm(kRock, kRockPath) + ";\n" + PathForm("/Project/Дані/Пісок.bin") + ";\n");
	StartRegistry();
	const std::vector<CodeUse_D> uses = Find();
	ASSERT_EQ(uses.size(), 2u);
	const std::filesystem::path file = Source / "A.cpp";
	ASSERT_TRUE(::SetFileAttributesW(file.c_str(), FILE_ATTRIBUTE_READONLY));
	const CodePin_D pins[] = { PinOf(uses[0]), PinOf(uses[1]) };
	const CodePinResult_D result = PinCodeUses(Registry->Live(), pins);
	EXPECT_TRUE(::SetFileAttributesW(file.c_str(), FILE_ATTRIBUTE_NORMAL));
	ASSERT_EQ(result.Refused.size(), 1u);
	EXPECT_EQ(result.Refused[0].Line, 2u) << "the first says what it should already";
}

TEST_F(CodeUsesTest_T, AnAssetWithoutAMetaHasNoGuidToWrite)
{
	Tree->WriteProjectContent("Дані/Новий.bin", "new");
	WriteSource("A.cpp", PathForm("/Project/Дані/Новий.bin"));
	StartRegistry();
	const std::vector<CodeUse_D> uses = Find();
	ASSERT_EQ(uses.size(), 1u);
	ASSERT_TRUE(uses[0].Resolved.IsValid());
	const CodePin_D pin[] = { PinOf(uses[0]) };
	const CodePinResult_D result = PinCodeUses(Registry->Live(), pin);
	ASSERT_EQ(result.Refused.size(), 1u);
	EXPECT_TRUE(result.Refused[0].Message.Contains("has no .meta yet")) << result.Refused[0].Message.CStr();
	EXPECT_EQ(ReadSource("A.cpp"), PathForm("/Project/Дані/Новий.bin"));

	// Nor does the problem give one out: the .meta will have another.
	const std::optional<SDiagnostic> problem = Check(uses[0]);
	ASSERT_TRUE(problem.has_value());
	EXPECT_EQ(problem->Code, kRef010);
	EXPECT_TRUE(problem->Message.Contains("has no .meta yet")) << problem->Message.CStr();
	EXPECT_FALSE(problem->Message.Contains(uses[0].Resolved.Guid.ToString())) << problem->Message.CStr();
}

TEST_F(CodeUsesTest_T, ARowIsToldThatTheMacroCannotNameItByAGuid)
{
	const test::CScopedTestTypes types {
		test::TypeDescOf<test::documents::SAmmoRow>(), test::TypeDescOf<test::documents::SWeaponData>()
	};
	WriteAsset("Дані/Набої.frt", kUnknown);
	Tree->WriteProjectContent(
		"Дані/Набої.frt", "$type: frt.DataTable\n$rowType: DocTest.AmmoRow\nRows:\n  Rifle: { Damage: 10 }\n");
	WriteSource("A.cpp", PathForm("/Project/Дані/Набої.frt#Rifle"));
	StartRegistry();
	const std::vector<CodeUse_D> uses = Find();
	ASSERT_EQ(uses.size(), 1u);
	EXPECT_EQ(uses[0].Resolved.Guid, GuidOf(kUnknown));
	EXPECT_FALSE(uses[0].Resolved.IsMainAsset());
	const std::optional<SDiagnostic> problem = Check(uses[0]);
	ASSERT_TRUE(problem.has_value());
	EXPECT_EQ(problem->Code, kRef010);
	EXPECT_TRUE(problem->Message.Contains("names a whole asset by its GUID, never a sub-asset or a row"))
		<< problem->Message.CStr();
	EXPECT_FALSE(problem->Message.Contains("scan-code --fix")) << "it would not: " << problem->Message.CStr();
	Registry->ShutDown();   // before the types go
	Registry.reset();
}


// ---------------- The table of a live host ----------------


TEST_F(CodeUsesTest_T, TheTableFollowsTheFilesAndTheRegistry)
{
	WriteSource("A.cpp", GuidForm(kRock, kRockPath) + ";\n" + PathForm("/Project/Дані/Пісок.bin"));
	StartRegistry(true);
	Uses = std::make_unique<CodeUses_T>(*Registry, *Pool);
	Registry->SetBatchHooks([this] (std::span<const SFileChange> Changes) { Uses->OnSourcesChanged(Changes); }, {});
	EXPECT_EQ(Uses->GetSnapshot(), nullptr) << "nothing is known before the first scan";
	EXPECT_EQ(Uses->GetRevision(), 0u);
	EXPECT_TRUE(Uses->FindUsesOf(SAssetId { GuidOf(kRock), 0u }).empty());
	EXPECT_FALSE(Uses->GetScannedHash(FileOf("A.cpp")).has_value());

	ASSERT_TRUE(FramesUntil([&] { return Uses->GetSnapshot() != nullptr; }));
	EXPECT_EQ(Uses->GetRevision(), 1u);
	EXPECT_EQ(PathsInTable().size(), 2u);
	const std::vector<CodeUse_D> ofRock = Uses->FindUsesOf(SAssetId { GuidOf(kRock), 0u });
	ASSERT_EQ(ofRock.size(), 1u);
	EXPECT_EQ(ofRock[0].File, FileOf("A.cpp"));
	EXPECT_EQ(Uses->FindUsesOf(SAssetId { GuidOf(kSand), 0u }).size(), 1u) << "a path leads to it as well";
	EXPECT_EQ(Uses->GetScannedHash(FileOf("A.cpp")), hash::HashContent(ReadSource("A.cpp").View().AsBytes()));

	// Another file, told by the watcher: a new snapshot. The old one stays what it was for who holds it.
	const std::shared_ptr<const std::vector<CodeUse_D>> old = Uses->GetSnapshot();
	WriteSource("Нова/B.h", PathForm("/Project/Дані/Глина.bin"));
	ASSERT_TRUE(FramesUntil([&] { return PathsInTable().size() == 3u; }));
	EXPECT_EQ(old->size(), 2u);
	EXPECT_GT(Uses->GetRevision(), 1u);
	const auto clay = [&] { return Uses->GetSnapshot()->back(); };
	EXPECT_EQ(clay().Path, "/Project/Дані/Глина.bin");
	EXPECT_FALSE(clay().Resolved.IsValid());

	// The asset comes: the use leads to it, though no source file changed.
	WriteAsset("Дані/Глина.bin", kUnknown);
	ASSERT_TRUE(FramesUntil([&] { return clay().Resolved.Guid == GuidOf(kUnknown); }));

	// Nothing changes, so nothing is made anew.
	const uint64 revision = Uses->GetRevision();
	for (uint32 i = 0u; i < 50u; ++i)
	{
		Frame();
	}
	EXPECT_EQ(Uses->GetRevision(), revision);

	std::error_code ec;
	std::filesystem::remove_all(Source / FStringView("Нова").ToPath(), ec);
	ASSERT_TRUE(FramesUntil([&] { return PathsInTable().size() == 2u; })) << "a folder that goes takes its uses along";
	Uses->Quiesce();
	Uses->Pump();
	EXPECT_NE(Uses->GetSnapshot(), nullptr) << "what it knew stays readable";
	Registry->SetBatchHooks({}, {});
}

// No watcher at all: only the table's own retry can bring the file in once its writer lets go of it.
TEST_F(CodeUsesTest_T, AFileThatIsBusyComesIntoTheTableLater)
{
	WriteSource("A.cpp", PathForm(kRockPath));
	StartRegistry();
	const HANDLE busy = ::CreateFileW(
		(Source / "A.cpp").c_str(), GENERIC_READ | GENERIC_WRITE, 0u, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
		nullptr);
	ASSERT_NE(busy, INVALID_HANDLE_VALUE);
	Uses = std::make_unique<CodeUses_T>(*Registry, *Pool);
	EXPECT_TRUE(FramesUntil([&] { return Uses->GetSnapshot() != nullptr; }));
	EXPECT_TRUE(PathsInTable().empty());
	::CloseHandle(busy);
	EXPECT_TRUE(FramesUntil([&] { return PathsInTable() == std::vector<FString> { FString(kRockPath) }; }));
}

TEST_F(CodeUsesTest_T, ACommandNamesItsUsesByFileLineAndColumn)
{
	const FString text = "\n\t" + PathForm(kRockPath) + "; " + PathForm(kOldRockPath) + ";\n";
	WriteSource("Гра.cpp", text);
	StartRegistry();
	Uses = std::make_unique<CodeUses_T>(*Registry, *Pool);
	const auto pin = [&] (FStringView File, FStringView Place)
	{
		AssetCommandItem_D item;
		item.Asset = SAssetId { GuidOf(kRock), 0u };
		item.From = FString::Format("{}:{}", File, Place);
		return PinCodeUses(*Uses, Registry->Live(), { &item, 1u });
	};
	EXPECT_EQ(pin(FileOf("Гра.cpp"), "2:2").Refused.size(), 1u) << "no table yet";
	ASSERT_TRUE(FramesUntil([&] { return Uses->GetSnapshot() != nullptr; }));
	const uint32 second = (*Uses->GetSnapshot())[1].Column;
	for (const FStringView place :
		{ FStringView("2:3"), FStringView("1:2"), FStringView("2"), FStringView("a:b"), FStringView("") })
	{
		const CodePinResult_D result = pin(FileOf("Гра.cpp"), place);
		ASSERT_EQ(result.Refused.size(), 1u) << FString(place).CStr();
		EXPECT_TRUE(result.Refused[0].Message.Contains("there is no FRT_ASSET at")) << result.Refused[0].Message.CStr();
	}
	EXPECT_EQ(ReadSource("Гра.cpp"), text);

	// Any spelling of the file.
	const CodePinResult_D result =
		pin(FString::FromPath(Source / FStringView("./ГРА.CPP").ToPath()), FString::Format("2:{}", second));
	EXPECT_TRUE(result.Refused.empty()) << DescribeDiagnostics(result.Refused).CStr();
	EXPECT_EQ(result.Pinned.size(), 1u);
	EXPECT_EQ(ReadSource("Гра.cpp"), "\n\t" + PathForm(kRockPath) + "; " + GuidForm(kRock, kRockPath) + ";\n");

	// The table is of the file before: until it has read the new one, nothing more is written.
	EXPECT_EQ(pin(FileOf("Гра.cpp"), "2:2").Refused.size(), 1u);
}

// The item says which use, not what stood there when somebody chose it.
TEST_F(CodeUsesTest_T, ACommandForOneAssetLeavesAUseThatNamesAnotherByNow)
{
	WriteSource("A.cpp", PathForm(kRockPath));
	StartRegistry();
	Uses = std::make_unique<CodeUses_T>(*Registry, *Pool);
	const auto say = [&] (FStringView Path)
	{
		WriteSource("A.cpp", PathForm(Path));
		SFileChange change;
		change.Kind = EFileChange::Rescan;
		Uses->OnSourcesChanged({ &change, 1u });
		return FramesUntil([&] { return PathsInTable() == std::vector<FString> { FString(Path) }; });
	};
	AssetCommandItem_D item;
	item.Asset = SAssetId { GuidOf(kRock), 0u };
	item.From = FileOf("A.cpp") + ":1:1";
	ASSERT_TRUE(say("/Project/Дані/Пісок.bin"));
	const CodePinResult_D other = PinCodeUses(*Uses, Registry->Live(), { &item, 1u });
	EXPECT_EQ(ReadSource("A.cpp"), PathForm("/Project/Дані/Пісок.bin"));
	ASSERT_EQ(other.Refused.size(), 1u);
	EXPECT_TRUE(other.Refused[0].Message.Contains("names '/Project/Дані/Пісок.bin'"))
		<< other.Refused[0].Message.CStr();

	// One that names nothing takes what somebody chose for it.
	ASSERT_TRUE(say("/Project/Нема такого.bin"));
	const CodePinResult_D dead = PinCodeUses(*Uses, Registry->Live(), { &item, 1u });
	EXPECT_TRUE(dead.Refused.empty()) << DescribeDiagnostics(dead.Refused).CStr();
	EXPECT_EQ(ReadSource("A.cpp"), GuidForm(kRock, kRockPath));

	// Unless the choice was made for one that says something else.
	ASSERT_TRUE(say("/Project/Нема такого.bin"));
	item.To = "/Project/Дані/Камінь.bin";
	const CodePinResult_D changed = PinCodeUses(*Uses, Registry->Live(), { &item, 1u });
	ASSERT_EQ(changed.Refused.size(), 1u);
	EXPECT_TRUE(changed.Refused[0].Message.Contains("names '/Project/Нема такого.bin'"))
		<< changed.Refused[0].Message.CStr();
	EXPECT_EQ(ReadSource("A.cpp"), PathForm("/Project/Нема такого.bin"));
	item.To = "/Project/Нема такого.bin";
	EXPECT_TRUE(PinCodeUses(*Uses, Registry->Live(), { &item, 1u }).Refused.empty());
	EXPECT_EQ(ReadSource("A.cpp"), GuidForm(kRock, kRockPath));
}


// ---------------- Validation ----------------


TEST_F(CodeUsesTest_T, ValidationReportsTheUsesAndWithPathsThoseThatThePathsConcern)
{
	WriteSource(
		"A.cpp", PathForm(kRockPath) + ";\n" + PathForm(kRockPath) + ";\n" + GuidForm(kUnknown, "/Project/Нема.bin"));
	WriteSource("B.cpp", GuidForm(kSand, kOldRockPath));
	StartRegistry();
	const auto validate = [&] (std::optional<std::vector<FString>> Paths)
	{
		const CMountTable& mounts = Registry->GetMounts();
		SValidateOptions options;
		options.Mounts = &mounts;
		options.Paths = std::move(Paths);
		options.CodeUses = std::make_shared<const std::vector<CodeUse_D>>(Find());
		std::vector<SDiagnostic> problems;
		RunValidation(Registry->Live(), options, problems);
		std::vector<FString> found;
		for (const SDiagnostic& problem : problems)
		{
			if (problem.Code == kRef008 || problem.Code == kRef010
				|| (problem.Code == Ref006 && problem.Subject == "/Project"))
			{
				found.push_back(FString::Format("{} {}", FormatDiagnosticCode(problem.Code), problem.FieldPath));
			}
		}
		std::sort(found.begin(), found.end());
		return found;
	};
	const FString first = "REF010 Source/A.cpp:1:1";
	const FString second = "REF010 Source/A.cpp:2:1";
	const FString dead = "REF008 Source/A.cpp:3:1";
	const FString stale = "REF006 Source/B.cpp:1:1";
	using Found_D = std::vector<FString>;
	EXPECT_EQ(validate(std::nullopt), (Found_D { stale, dead, first, second })) << "each use is a problem of its own";
	EXPECT_EQ(validate(Found_D {}), Found_D {});
	EXPECT_EQ(validate(Found_D { FileOf("B.cpp") }), Found_D { stale });
	EXPECT_EQ(validate(Found_D { FileOf("A.cpp") }), (Found_D { dead, first, second }));
	EXPECT_EQ(validate(Found_D { FString(kRockPath) }), (Found_D { first, second })) << "the asset itself moves";
	EXPECT_EQ(validate(Found_D { FString("/Project/Дані/Пісок.bin") }), Found_D { stale });
	EXPECT_EQ(validate(Found_D { FString("/Project/Нема.bin") }), Found_D { dead }) << "a commit that deletes it";
}
#endif
