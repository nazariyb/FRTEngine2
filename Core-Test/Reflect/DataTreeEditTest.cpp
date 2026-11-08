// CDataTreeEdit, the one way to change a tree (Reflect/DataTreeEdit.h, M5 decision 26), and the SDataNodeRef exports an
// upgrader calls on it (Reflect/DataNodeRef.cpp): an edited tree finishes to the tree a fresh build of the same content
// gives; nodes nobody touched keep their source line and column; a node id stays valid across edits of other nodes and
// is never reused, so a removed or replaced node, and everything below it, answers as an invalid handle; every argument
// may point into the tree being edited (a call copies what it reads first).
#include <gtest/gtest.h>

#include "TestCommon.h"

#include "Reflect/DataTreeEdit.h"
#include "Reflect/DataTreeYaml.h"

using namespace frt;
using namespace frt::reflect;


namespace
{
CDataTree Parse (FStringView Text)
{
	CDataTree tree;
	SDiagnostic error;
	EXPECT_TRUE(ParseYaml(Text, tree, &error)) << error.Message.CStr();
	return tree;
}

constexpr FStringView Source =
	"Name: Rifle\n"
	"Damage: 24\n"
	"Stats:\n"
	"  Weight: 3.5\n"
	"  Tags: [a, b]\n"
	"Legacy: 1.10\n";
}

TEST(DataTreeEditTest, AnEditedTreeFinishesToTheTreeAFreshBuildOfTheSameContentGives)
{
	const CDataTree source = Parse(Source);
	CDataTreeEdit edit(source);
	const uint32 root = edit.GetRoot();
	ASSERT_NE(root, CDataTreeEdit::InvalidNode);

	EXPECT_NE(edit.SetScalar(root, "Damage", "30"), CDataTreeEdit::InvalidNode);           // replaced in its place
	EXPECT_TRUE(edit.Remove(root, "Legacy"));
	EXPECT_TRUE(edit.Rename(root, "Name", "DisplayName"));
	const uint32 stats = edit.FindChild(root, "Stats");
	EXPECT_NE(edit.AppendScalar(edit.FindChild(stats, "Tags"), "c"), CDataTreeEdit::InvalidNode);
	const uint32 modes = edit.SetMap(root, "Modes");
	EXPECT_NE(edit.SetScalar(edit.SetMap(modes, "Burst"), "Rate", "900"), CDataTreeEdit::InvalidNode);
	EXPECT_NE(edit.SetNull(root, "Icon"), CDataTreeEdit::InvalidNode);
	EXPECT_NE(edit.SetScalar(root, "Note", "10", EScalarStyle::DoubleQuoted), CDataTreeEdit::InvalidNode);

	const CDataTree expected = Parse(
		"DisplayName: Rifle\n"
		"Damage: 30\n"
		"Stats:\n"
		"  Weight: 3.5\n"
		"  Tags: [a, b, c]\n"
		"Modes:\n"
		"  Burst:\n"
		"    Rate: 900\n"
		"Icon: ~\n"
		"Note: \"10\"\n");
	const CDataTree finished = edit.Finish();
	EXPECT_TRUE(IsSameContent(finished, expected));
	// The source tree is untouched (it is immutable; the edit is a copy).
	EXPECT_TRUE(IsSameContent(source, Parse(Source)));
	// A copy with no edit finishes to the same tree, positions included.
	EXPECT_TRUE(CDataTreeEdit(source).Finish() == source);
}

TEST(DataTreeEditTest, NodesNobodyTouchedKeepTheirLineAndColumn)
{
	const CDataTree source = Parse(Source);
	CDataTreeEdit edit(source);
	const uint32 root = edit.GetRoot();
	(void)edit.SetScalar(root, "Damage", "30");
	(void)edit.Remove(root, "Name");
	(void)edit.SetMap(root, "Added");

	const CDataTree finished = edit.Finish();
	const HDataNode weight = finished.Find("Stats.Weight");
	EXPECT_EQ(weight.GetLine(), source.Find("Stats.Weight").GetLine());
	EXPECT_EQ(weight.GetColumn(), source.Find("Stats.Weight").GetColumn());
	EXPECT_EQ(weight.GetLine(), 4u);
	EXPECT_EQ(finished.Find("Stats.Tags.1").GetColumn(), source.Find("Stats.Tags.1").GetColumn());
	// The key of an untouched entry keeps its position too.
	const HDataNode stats = finished.GetRoot();
	const std::optional<uint32> index = stats.FindKeyIndex("Stats");
	ASSERT_TRUE(index.has_value());
	EXPECT_EQ(stats.GetChild(*index).KeyLine, 3u);
	EXPECT_EQ(stats.GetChild(*index).KeyColumn, 1u);
	// What an edit made has no position.
	EXPECT_EQ(finished.Find("Damage").GetLine(), 0u);
	EXPECT_EQ(finished.Find("Added").GetLine(), 0u);
	// Re-texting a scalar in place keeps it, since it is the same value written differently.
	const uint32 legacy = edit.FindChild(root, "Legacy");
	EXPECT_TRUE(edit.SetScalarText(legacy, "1.1", EScalarStyle::Plain));
	EXPECT_EQ(edit.Finish().Find("Legacy").GetLine(), 6u);
	EXPECT_EQ(edit.Finish().Find("Legacy").GetText(), "1.1");
}

TEST(DataTreeEditTest, IdsSurviveTheRemovalOfASiblingAndGoneNodesAnswerAsInvalid)
{
	CDataTreeEdit edit(Parse(Source));
	const uint32 root = edit.GetRoot();
	const uint32 stats = edit.FindChild(root, "Stats");
	const uint32 weight = edit.FindChild(stats, "Weight");
	const uint32 tags = edit.FindChild(stats, "Tags");
	const uint32 damage = edit.FindChild(root, "Damage");
	const uint32 idsBefore = edit.GetIdCount();

	// Removing a sibling keeps every other id where it was.
	ASSERT_TRUE(edit.Remove(root, "Name"));
	EXPECT_EQ(edit.FindChild(root, "Stats"), stats);
	EXPECT_EQ(edit.GetText(edit.FindChild(stats, "Weight")), "3.5");
	EXPECT_EQ(edit.FindChild(stats, "Weight"), weight);
	EXPECT_EQ(edit.GetText(damage), "24");

	// Replacing a value: the old node and what was below it are gone; the new value has a new id, never an old one.
	const uint32 newStats = edit.SetScalar(root, "Stats", "none");
	EXPECT_NE(newStats, stats);
	EXPECT_GE(newStats, idsBefore);
	EXPECT_FALSE(edit.IsValid(stats));
	EXPECT_FALSE(edit.IsValid(weight));
	EXPECT_FALSE(edit.IsValid(tags));
	EXPECT_EQ(edit.GetText(weight), "");
	EXPECT_EQ(edit.GetCount(tags), 0u);
	EXPECT_EQ(edit.SetScalar(stats, "X", "1"), CDataTreeEdit::InvalidNode);
	EXPECT_FALSE(edit.Remove(stats, "Weight"));

	// Through the module handle too.
	const SDataNodeRef gone = edit.Ref(weight);
	EXPECT_FALSE(gone.IsValid());
	EXPECT_EQ(gone.GetKind(), EDataNodeKind::Null);
	EXPECT_FALSE(gone.SetInt64("A", 1));
	EXPECT_EQ(gone.GetDouble("A", 7.0), 7.0);
	EXPECT_FALSE(SDataNodeRef {}.IsValid());

	// Rename keeps the value's node.
	const uint32 legacy = edit.FindChild(root, "Legacy");
	ASSERT_TRUE(edit.Rename(root, "Legacy", "Old"));
	EXPECT_EQ(edit.FindChild(root, "Old"), legacy);
	EXPECT_FALSE(edit.Rename(root, "Old", "Damage"));   // an existing key
	EXPECT_FALSE(edit.Rename(root, "Missing", "New"));
}

TEST(DataTreeEditTest, ArgumentsMayPointIntoTheTreeBeingEdited)
{
	CDataTreeEdit edit(Parse("Old: first\na:\n  b:\n    c: 1\n  keep: 2\nlist: [x, y]\n"));
	const SDataNodeRef root = edit.Ref(edit.GetRoot());

	// A text read from the tree, written back into it.
	EXPECT_TRUE(root.SetString("New", root.GetString("Old", "")));
	EXPECT_EQ(root.GetString("New", ""), "first");
	// A key read from the tree, used to rename.
	EXPECT_TRUE(root.Rename("Old", root.Find("list").GetValue(0).GetText()));
	EXPECT_EQ(root.GetString("x", ""), "first");

	// Hoisting a node below the replaced value: a gets what a.b was.
	EXPECT_TRUE(root.SetSubtree("a", root.Find("a.b")));
	EXPECT_EQ(root.Find("a.c").GetText(), "1");
	EXPECT_FALSE(root.Find("a.keep").IsValid());

	// Copying an ancestor below itself copies the tree as it was before the call.
	const SDataNodeRef a = root.Find("a");
	EXPECT_TRUE(a.SetSubtree("self", a));
	EXPECT_EQ(root.Find("a.self.c").GetText(), "1");
	EXPECT_FALSE(root.Find("a.self.self").IsValid());
	EXPECT_TRUE(a.SetSubtree("root", root));
	EXPECT_EQ(root.Find("a.root.New").GetText(), "first");

	// A handle of another tree is copied over.
	CDataTreeEdit other(Parse("v: [1, 2]\n"));
	EXPECT_TRUE(root.SetSubtree("other", other.Ref(other.GetRoot()).Find("v")));
	EXPECT_EQ(root.Find("other.1").GetText(), "2");
}

TEST(DataTreeEditTest, TheModuleHandleReadsStrictlyAndWritesCanonicalText)
{
	CDataTreeEdit edit(Parse("Dps: 120\nRate: 600.0\nFlag: true\nQuoted: '5'\nName: Rifle\nNothing: ~\nSeq: [a]\n"));
	const SDataNodeRef root = edit.Ref(edit.GetRoot());
	EXPECT_EQ(root.GetDouble("Dps", 0.0), 120.0);
	EXPECT_EQ(root.GetInt64("Dps", 0), 120);
	EXPECT_EQ(root.GetInt64("Rate", -1), -1);          // 600.0 is no integer by the strict reads
	EXPECT_EQ(root.GetDouble("Rate", 0.0), 600.0);
	EXPECT_TRUE(root.GetBool("Flag", false));
	EXPECT_EQ(root.GetInt64("Quoted", -1), -1);        // a quoted '5' is text
	EXPECT_EQ(root.GetString("Quoted", ""), "5");
	EXPECT_EQ(root.GetString("Nothing", "default"), "default");
	EXPECT_EQ(root.GetString("Missing", "default"), "default");
	EXPECT_TRUE(root.Has("Name"));
	EXPECT_FALSE(root.Has("Missing"));
	EXPECT_EQ(root.GetCount(), 7u);
	EXPECT_EQ(root.GetKey(4), "Name");
	EXPECT_EQ(root.Find("Seq").GetKind(), EDataNodeKind::Sequence);

	EXPECT_TRUE(root.SetDouble("Damage", 0.1));
	EXPECT_TRUE(root.SetInt64("Count", -3));
	EXPECT_TRUE(root.SetBool("Auto", false));
	EXPECT_TRUE(root.SetString("Text", "10"));
	EXPECT_TRUE(root.SetNull("Icon"));
	EXPECT_TRUE(root.Remove("Dps"));
	const SDataNodeRef list = root.AddSequence("List");
	EXPECT_TRUE(list.AppendString("one"));
	EXPECT_TRUE(list.AppendMap().SetInt64("k", 1));
	EXPECT_TRUE(list.AddMap({}).IsValid());            // on a sequence: appended
	EXPECT_TRUE(list.RemoveAt(2u));
	EXPECT_FALSE(list.SetInt64("k", 1));                // a sequence has no keys
	const SDataNodeRef map = root.AddMap("Map");
	EXPECT_TRUE(map.SetInt64("x", 2));
	EXPECT_FALSE(root.Remove("Missing"));

	const CDataTree finished = edit.Finish();
	EXPECT_EQ(finished.Find("Damage").GetText(), "0.1");
	EXPECT_EQ(finished.Find("Count").GetText(), "-3");
	EXPECT_EQ(finished.Find("Auto").GetText(), "false");
	EXPECT_EQ(finished.Find("Text").GetScalarStyle(), EScalarStyle::DoubleQuoted);
	EXPECT_TRUE(finished.Find("Icon").IsNull());
	EXPECT_FALSE(finished.Find("Dps").IsValid());
	EXPECT_EQ(finished.Find("List").GetCount(), 2u);
	EXPECT_EQ(finished.Find("List.1.k").GetText(), "1");
	EXPECT_EQ(finished.Find("Map.x").GetText(), "2");
}

TEST(DataTreeEditTest, AnEmptyEditFinishesEmptyAndAMapRootCanBeStarted)
{
	CDataTreeEdit edit;
	EXPECT_TRUE(edit.IsEmpty());
	EXPECT_TRUE(edit.Finish().IsEmpty());
	EXPECT_FALSE(edit.Ref(edit.GetRoot()).IsValid());
	const uint32 root = edit.ResetToMap();
	EXPECT_NE(edit.SetScalar(root, "$type", "Test.Thing"), CDataTreeEdit::InvalidNode);
	EXPECT_EQ(edit.Finish().Find("$type").GetText(), "Test.Thing");
	edit.Reset(CDataTree());
	EXPECT_TRUE(edit.IsEmpty());
}

TEST(DataTreeEditTest, AMapOfManyKeysFindsEveryKeyThroughItsIndexAcrossEveryKindOfEdit)
{
	CDataTreeEdit edit;
	const uint32 root = edit.ResetToMap();
	constexpr uint32 count = 40u;   // past the 8 entries at which a map gets its key index
	for (uint32 i = 0u; i < count; ++i)
	{
		(void)edit.SetScalar(root, FString::Format("k{}", i).View(), FString::Format("{}", i).View());
	}
	const auto expectAll = [&edit, root] (FStringView Context)
	{
		for (uint32 i = 0u; i < edit.GetCount(root); ++i)
		{
			const FStringView key = edit.GetKey(root, i);
			EXPECT_EQ(edit.FindKeyIndex(root, key), std::optional<uint32>(i)) << FString(Context).CStr() << " " << FString(key).CStr();
		}
	};
	expectAll("set");
	EXPECT_EQ(edit.GetText(edit.FindChild(root, "k17")), "17");

	// A replaced value keeps its key's place; an appended key is found at once.
	(void)edit.SetScalar(root, "k7", "seven");
	EXPECT_EQ(edit.GetCount(root), count);
	EXPECT_EQ(edit.GetKey(root, 7u), "k7");
	EXPECT_EQ(edit.GetText(edit.FindChild(root, "k7")), "seven");
	(void)edit.SetScalar(root, "new", "x");
	EXPECT_EQ(edit.FindKeyIndex(root, "new"), std::optional<uint32>(count));

	// A rename moves the key and frees the old one; a removal moves every later entry.
	EXPECT_TRUE(edit.Rename(root, "k3", "three"));
	EXPECT_EQ(edit.FindChild(root, "k3"), CDataTreeEdit::InvalidNode);
	EXPECT_EQ(edit.FindKeyIndex(root, "three"), std::optional<uint32>(3u));
	EXPECT_FALSE(edit.Rename(root, "k4", "three"));
	EXPECT_TRUE(edit.Remove(root, "k0"));
	EXPECT_EQ(edit.FindKeyIndex(root, "k39"), std::optional<uint32>(38u));
	expectAll("remove");

	// A permutation reorders the entries (and nothing else); one that is no permutation changes nothing.
	std::vector<uint32> reversed(edit.GetCount(root));
	for (uint32 i = 0u; i < reversed.size(); ++i)
	{
		reversed[i] = static_cast<uint32>(reversed.size()) - 1u - i;
	}
	const uint32 newNode = edit.FindChild(root, "new");
	EXPECT_TRUE(edit.SetEntryOrder(root, reversed));
	EXPECT_EQ(edit.GetKey(root, 0u), "new");
	EXPECT_EQ(edit.GetValue(root, 0u), newNode);
	expectAll("reorder");
	std::vector<uint32> twice(edit.GetCount(root), 0u);
	EXPECT_FALSE(edit.SetEntryOrder(root, twice));
	EXPECT_EQ(edit.GetKey(root, 0u), "new");
	EXPECT_FALSE(edit.SetEntryOrder(root, std::vector<uint32> { 0u }));

	// Cleared, the map starts over.
	EXPECT_TRUE(edit.Clear(root));
	EXPECT_EQ(edit.FindChild(root, "new"), CDataTreeEdit::InvalidNode);
	(void)edit.SetScalar(root, "only", "1");
	EXPECT_EQ(edit.FindKeyIndex(root, "only"), std::optional<uint32>(0u));
}
