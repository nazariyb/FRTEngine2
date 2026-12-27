// The version control status in a query (design §5.8, §12.9): $Vcs is a column whose values come from a snapshot given beside
// the view, and vcs: another spelling of a comparison with it. Every state is found by its name; a record has the status of its
// file and its meta together, a sub-asset too; a file of which nothing is known has no value, so it is neither equal nor unequal
// to one; and where nothing is known at all, a note says that the term matches nothing.
#include <gtest/gtest.h>

#include <memory>
#include <optional>
#include <vector>

#include "Assets/Query/QueryTestFixture.h"

#include "Assets/Registry/QueryEngine.h"
#include "Assets/Registry/RegistryStore.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Vcs/VcsStatusTable.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::assets::query_test;


namespace
{
constexpr FStringLiteral kRock = "/Project/Textures/T_Rock.png";
constexpr FStringLiteral kSand = "/Project/Textures/T_Sand.png";
constexpr FStringLiteral kHero = "/Project/Textures/Hero/T_Hero.png";
constexpr FStringLiteral kModel = "/Project/Models/SM_Rock.gltf";


class VcsQueryTest_T : public ::testing::Test
{
protected:
	virtual void SetUp () override { CommitFixture(Store); }

	void Set (FStringView MountPath, EVcsState State)
	{
		Project.Files.insert_or_assign(FString(MountPath), VcsStatus_D { State, {} });
	}

	[[nodiscard]] std::shared_ptr<const VcsSnapshot_D> Snapshot () const
	{
		VcsSnapshot_D snapshot;
		snapshot.Mounts.resize(ProjectMountId + 1u);
		snapshot.Mounts[ProjectMountId] = std::make_shared<const VcsMountStatus_D>(Project);
		return std::make_shared<const VcsSnapshot_D>(std::move(snapshot));
	}

	[[nodiscard]] SCompiledQuery Compile (FStringView Text, std::shared_ptr<const VcsSnapshot_D> Vcs) const
	{
		SCompiledQuery compiled;
		SDiagnostic error;
		const std::optional<SAssetQuery> query = SAssetQuery::Parse(Text, &error);
		EXPECT_TRUE(query.has_value() && CompileQuery(Store.Live(), *query, std::move(Vcs), compiled, &error))
			<< FString(Text).CStr() << ": " << error.Message.CStr();
		return compiled;
	}

	[[nodiscard]] std::vector<FString> Run (FStringView Text) const
	{
		std::vector<SRecordId> records;
		Store.Live().Run(Compile(Text, Snapshot()), records);
		return PathsOf(Store.Live(), records);
	}

	// The notes as "column: text" lines.
	[[nodiscard]] static FString NotesOf (const SCompiledQuery& Query)
	{
		FString all;
		for (const SDiagnostic& note : Query.Notes)
		{
			EXPECT_EQ(note.Severity, ESeverity::Info);
			all += FString::Format("{}{}: {}", all.IsEmpty() ? "" : "\n", note.Column, note.Message);
		}
		return all;
	}

	CRegistryStore Store;
	VcsMountStatus_D Project;
};
}


TEST_F(VcsQueryTest_T, EveryStateIsFoundByItsNameInBothSpellings)
{
	const struct
	{
		EVcsState State;
		FStringView Name;
	} states[] = {
		{ EVcsState::Clean, "clean" },
		{ EVcsState::Modified, "modified" },
		{ EVcsState::Added, "added" },
		{ EVcsState::Deleted, "deleted" },
		{ EVcsState::Untracked, "untracked" },
		{ EVcsState::Conflicted, "conflicted" },
		{ EVcsState::OpenedByOther, "openedbyother" },
		{ EVcsState::LockedByOther, "locked" },
		{ EVcsState::OutOfDate, "outofdate" },
	};
	ASSERT_EQ(std::size(states), kVcsStateCount);
	for (const auto& one : states)
	{
		EXPECT_EQ(GetVcsStateName(one.State), one.Name);
		EXPECT_EQ(FindVcsState(one.Name), one.State);
		// Every other state is on the other file, one after the other.
		for (const auto& other : states)
		{
			Set(kRock, one.State);
			Set(kSand, other.State);
			const std::vector<FString> expected = other.State == one.State ? List({ kRock, kSand }) : List({ kRock });
			EXPECT_EQ(Run(FString::Format("vcs:{}", one.Name)), expected);
			EXPECT_EQ(Run(FString::Format("$Vcs={}", FString(one.Name).ToUpper())), expected);
			EXPECT_EQ(Run(FString::Format("-vcs:{}", one.Name)), other.State == one.State ? List({}) : List({ kSand }));
		}
	}
	EXPECT_EQ(FindVcsState("change"), std::nullopt);
	EXPECT_EQ(FindVcsState(""), std::nullopt);
}

TEST_F(VcsQueryTest_T, AFileOfWhichNothingIsKnownHasNoValue)
{
	Set(kRock, EVcsState::Modified);
	Set(kSand, EVcsState::Clean);
	EXPECT_EQ(Run("vcs:modified"), List({ kRock }));
	EXPECT_EQ(Run("-vcs:modified"), List({ kSand })) << "not the files without a status";
	EXPECT_EQ(Run("$Vcs in (modified, clean)"), List({ kRock, kSand }));
	EXPECT_EQ(Run("(vcs:modified or T_Hero_N) type:Texture"), List({ "/Project/Textures/Hero/T_Hero_N.png", kRock }));
	EXPECT_EQ(Run("type:Texture dir=/Project/Textures order:$Vcs"), List({ kSand, kRock }));
	EXPECT_EQ(Run("type:Texture dir=/Project/Textures order:$Vcs desc"), List({ kRock, kSand }));

	const std::shared_ptr<const VcsSnapshot_D> snapshot = Snapshot();
	SCompiledQuery compiled;
	SAssetQuery missing;
	missing.InFolder("/Project/Textures").Where("$Vcs", ECompare::Missing);
	ASSERT_TRUE(CompileQuery(Store.Live(), missing, snapshot, compiled));
	std::vector<SRecordId> records;
	Store.Live().Run(compiled, records);
	EXPECT_EQ(
		PathsOf(Store.Live(), records),
		List({ kHero, "/Project/Textures/Hero/T_Hero_N.png", "/Project/Textures/Old/T_Old.png" }));
	EXPECT_EQ(NotesOf(compiled), "");
}

TEST_F(VcsQueryTest_T, AnAssetOfWhichOnlyTheMetaWasChangedIsFound)
{
	Set(kRock, EVcsState::Clean);
	Set(FString(kRock) + ".meta", EVcsState::Modified);
	Set(kSand, EVcsState::Clean);
	Project.ByMeta.insert_or_assign(FString(kRock), VcsStatus_D { EVcsState::Modified, {} });
	EXPECT_EQ(Run("vcs:modified"), List({ kRock }));
	EXPECT_EQ(Run("vcs:clean"), List({ kSand }));
	EXPECT_EQ(Run("type:Texture dir=/Project/Textures order:$Vcs"), List({ kSand, kRock }));
}

TEST_F(VcsQueryTest_T, ASubAssetHasTheStatusOfItsFileAndAColumnShowsIt)
{
	Set(kModel, EVcsState::LockedByOther);
	EXPECT_EQ(
		Run("type:Mesh vcs:locked"),
		List({
			"/Project/Models/SM_Rock.gltf#mesh:Rock", "/Project/Models/SM_Rock.gltf#mesh:Rock_LOD1"
		}));
	const CRegistryView& view = Store.Live();
	const std::shared_ptr<const VcsSnapshot_D> snapshot = Snapshot();
	const std::optional<SRecordId> mesh = view.FindByPath("/Project/Models/SM_Rock.gltf#mesh:Rock");
	const std::optional<SRecordId> rock = view.FindByPath(kRock);
	ASSERT_TRUE(mesh.has_value() && rock.has_value());
	EXPECT_EQ(FormatColumnValues(view, *mesh, "$Vcs", snapshot.get()), "locked");
	EXPECT_EQ(FormatColumnValues(view, *mesh, "$vcs", snapshot.get()), "locked");
	EXPECT_EQ(FormatColumnValues(view, *rock, "$Vcs", snapshot.get()), "");
	EXPECT_EQ(FormatColumnValues(view, *mesh, "$Vcs"), "") << "without the snapshot";
	EXPECT_EQ(FormatColumnValues(view, *rock, "$Name", snapshot.get()), "T_Rock");
	ForEachColumnValue(view, *mesh, "$Vcs", snapshot.get(), [] (const STagValue& Value)
	{
		EXPECT_EQ(Value.Type, ETagType::Name);
		EXPECT_EQ(Value.Text, "locked");
	});
}

TEST_F(VcsQueryTest_T, ANoteSaysWhereNothingIsKnown)
{
	Set(kRock, EVcsState::Modified);
	const std::shared_ptr<const VcsSnapshot_D> snapshot = Snapshot();

	// No snapshot at all: a tool, or CRegistryView::Compile.
	EXPECT_EQ(
		NotesOf(Compile("rock vcs:modified", nullptr)),
		"6: $Vcs matches nothing: only the editor asks for the status in version control");
	std::vector<SRecordId> records;
	std::vector<SDiagnostic> notes;
	EXPECT_EQ(Store.Live().RunText("vcs:modified", records, nullptr, nullptr, &notes), std::optional<uint32>(0u));
	EXPECT_EQ(notes.size(), 1u);
	EXPECT_EQ(Store.Live().RunText("-vcs:modified", records, nullptr, nullptr, &notes), std::optional<uint32>(0u));

	// One note, however many terms there are, at the first of them.
	EXPECT_EQ(
		NotesOf(Compile("(rock or vcs:clean) -vcs:modified order:$Vcs", snapshot)),
		"10: $Vcs matches nothing in /Engine: no status in version control is known there");
	EXPECT_EQ(
		NotesOf(Compile("rock order:$Vcs", nullptr)),
		"6: order:$Vcs orders nothing: only the editor asks for the status in version control");
	// A mount that the query does not reach is not spoken of.
	EXPECT_EQ(NotesOf(Compile("dir:/Project vcs:modified", snapshot)), "");
	EXPECT_EQ(
		NotesOf(Compile("dir:/Engine vcs:modified", snapshot)),
		"13: $Vcs matches nothing in /Engine: no status in version control is known there");
	EXPECT_EQ(
		NotesOf(Compile("vcs:modified", std::make_shared<const VcsSnapshot_D>())),
		"1: $Vcs matches nothing in /Engine, /Project: no status in version control is known there");
	EXPECT_EQ(NotesOf(Compile("rock", nullptr)), "");
	// Reached is what a term's own alternative and every group around it leave.
	EXPECT_EQ(NotesOf(Compile("dir:/Project vcs:modified or dir:/Project vcs:added", snapshot)), "");
	EXPECT_EQ(NotesOf(Compile("(dir:/Project or dir:/Project/Textures) (rock or vcs:added)", snapshot)), "");
	EXPECT_EQ(NotesOf(Compile("dir:/Project vcs:modified or dir:/Engine", snapshot)), "")
		<< "/Engine asks for no status";
	EXPECT_EQ(
		NotesOf(Compile("dir:/Project vcs:modified or dir:/Engine vcs:added", snapshot)),
		"42: $Vcs matches nothing in /Engine: no status in version control is known there")
		<< "at the term that finds nothing";
	EXPECT_EQ(
		NotesOf(Compile("(dir:/Project or dir:/Engine) vcs:added", snapshot)),
		"31: $Vcs matches nothing in /Engine: no status in version control is known there");
	EXPECT_EQ(NotesOf(Compile("(dir:/Project or dir:/Project/Textures) order:$Vcs", snapshot)), "");
	EXPECT_EQ(
		NotesOf(Compile("dir:/Project vcs:added or dir:/Engine order:$Vcs", snapshot)),
		"39: order:$Vcs orders nothing in /Engine: no status in version control is known there");

	// What is compiled again when the status changes.
	EXPECT_TRUE(UsesVcsStatus(Compile("a or (b vcs:clean)", snapshot)));
	EXPECT_TRUE(UsesVcsStatus(Compile("order:$Vcs", snapshot)));
	EXPECT_FALSE(UsesVcsStatus(Compile("rock order:$Name", snapshot)));
	EXPECT_FALSE(UsesVcsStatus(SCompiledQuery {}));
}

// A query lists what is there, and what is gone has no record, so whoever asks for deleted files hears why there are none.
TEST_F(VcsQueryTest_T, ANoteSaysThatNoDeletedFileIsFound)
{
	Set("/Project/Textures/T_Gone.png", EVcsState::Deleted);
	Set(kRock, EVcsState::Modified);
	const std::shared_ptr<const VcsSnapshot_D> snapshot = Snapshot();
	static constexpr FStringLiteral kNote = "a deleted file is not found: a query lists what is there";
	EXPECT_EQ(Run("vcs:deleted"), List({}));
	EXPECT_EQ(NotesOf(Compile("dir:/Project vcs:deleted", snapshot)), FString::Format("14: {}", kNote));
	EXPECT_EQ(
		NotesOf(Compile("dir:/Project (rock or $Vcs in (modified, deleted)) vcs:Deleted", snapshot)),
		FString::Format("23: {}", kNote))
		<< "once, at the first";
	EXPECT_EQ(NotesOf(Compile("dir:/Project -vcs:deleted", snapshot)), "") << "that is every file that is there";
	EXPECT_EQ(NotesOf(Compile("dir:/Project vcs:modified", snapshot)), "");
	EXPECT_EQ(
		NotesOf(Compile("vcs:deleted", nullptr)),
		"1: $Vcs matches nothing: only the editor asks for the status in version control")
		<< "the reason that comes first";
}

TEST_F(VcsQueryTest_T, AnUnknownStateIsAnErrorAtItsTerm)
{
	const SDiagnostic error = QueryError(Store.Live(), "rock vcs:change");
	EXPECT_EQ(error.Column, 6u);
	EXPECT_EQ(
		error.Message,
		"$Vcs takes clean, modified, added, deleted, untracked, conflicted, openedbyother, locked or outofdate, not 'change'");
	EXPECT_EQ(QueryError(Store.Live(), "$Vcs=2").Column, 1u);
	EXPECT_TRUE(QueryError(Store.Live(), "$Vcs>clean").Message.Contains("has no order"));
}
