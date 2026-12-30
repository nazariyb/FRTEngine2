// Open data documents, their commands and undo (design §12.3, §9.3's document part; M6 decisions 25 and 44, piece J6;
// Assets/Editing/DataDocument.h, DocumentSet.h). Invariants:
// - every op of the one edit-op vocabulary (Set, Reset, AddKey, RemoveKey, MoveItem), at the unit root and inside a whole
//   value, and its undo leave EmitDocument's bytes exactly as they were; redo gives the edit's bytes again; a former name
//   in a command names its field;
// - Reset deletes the own key, so the effective value comes from a table's `Defaults:`; removing an inherited entry writes
//   a tombstone; a row edit changes only that row's bytes;
// - the first edit that applies checks the file out, and one that does not apply asks the VCS nothing; a save's operation
//   checks the file out before it writes, never writes the meta, and writes canonical bytes; a file changed since it was
//   read is never overwritten (stale), and Revert reads it again;
// - a refused check-out leaves the document read-only with the owner the VCS names; a read-only run edits and writes
//   nothing; a newer build's document (TYPE005) opens read-only;
// - unknown keys, `$note` and a nested `$version` ([G7]) survive an edit and a save, inside a whole value too;
// - a field a keyed entry, a map entry or an optional's value leaves out reads as its element type's default, in the
//   accessor as in ReadEffective, and an edit inside such a value keeps what it wrote (FindLeftOutDefault);
// - the set's queue changes nothing until ApplyPending, and a revert waits while a save is under way; a document that was
//   changed since its save's bytes were taken stays dirty after it, one that has moved keeps its edits and steps, and a
//   save's end tells nothing to a document that has read its file again since; with a host pool the first check-out runs on
//   a worker while the edit waits in the queue, and an edit that does not apply asks nothing;
// - a clean open document whose file changed on disk is read again and a dirty one says so, once per registry hash, and
//   a registry that has not seen a save yet changes nothing;
// - revisions never repeat: a document closed and opened again has a newer one, and its accessor reads the new document;
// - a snapshot keeps the bytes of the revision it was taken at, whatever happens to the document;
// - an empty optional of every kind (custom value types too) takes the value the inspector gives it (MakeDefaultEditValue);
// - materials (M7 decision 26): a Material.Legacy `.frtmat.yml` opens read-only, naming the two steps that make it a `.frt`
//   ("legacy material: run `FRT.bat assets migrate material-refs`, then `FRT.bat assets migrate documents`, to edit it":
//   documents alone refuses one below version 4), with its values read as Material.Legacy converts them, even in a
//   process that writes, and neither an edit nor a Save writes anything (the file's bytes, the VCS, the writer); its
//   bytes are decoded as Material.Legacy decodes them, so one saved with a UTF-8 byte order mark or as UTF-16 opens the
//   same; a `.frt` material document edits and saves its canonical bytes like any data asset, its meta untouched.
// Types are registered per test (CScopedTestTypes, every configuration); each test writes at most four files under a
// non-ASCII scratch tree, with the recording VCS provider.
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <system_error>
#include <thread>
#include <vector>

#include "TestCommon.h"
#include "Assets/Meta/AssetWriterTestUtils.h"
#include "Reflect/ScopedTestTypes.h"

#include "Assets/AssetId.h"
#include "Assets/Editing/DataDocument.h"
#include "Assets/Editing/DocumentSnapshot.h"
#include "Assets/Editing/DocumentSet.h"
#include "Assets/Meta/AssetCommands.h"
#include "Assets/Registry/RegistryDelta.h"
#include "Containers/Array.h"
#include "Containers/StringMap.h"
#include "Graphics/SColor.h"
#include "Hash/StableHash.h"
#include "Jobs/WorkerPool.h"
#include "Math/Math.h"
#include "Platform/Timestamp.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/DocumentIO.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;


namespace edittest
{
struct SStats
{
	int32 Health = 10;
	float Speed = 1.5f;
};


struct SMode
{
	FString Name;
	int32 Rate = 300;
};


// A data asset with a value of every merge unit the inspector edits.
struct SItem
{
	int32 Count = 1;
	FString Label;
	SStats Stats;   // a whole value
	SStats Tuned;   // meta::Instanceable: per field
	SStats Spare;   // a whole value no document below sets
	TArray<int32> Ammo;
	TArray<SMode> Modes;      // meta::Keyed("Name"): per key
	TStringMap<int32> Tags;   // per key
};


struct SLootRow
{
	int32 Gold = 1;
	FString Name;
	TStringMap<int32> Mods;
};


struct SCharge
{
	int32 Power = 1;
	int32 Delay = 0;
};


struct SBurst
{
	FString Name;
	int32 Rate = 1;
	int32 Spread = 0;
};


// Value 0 is not the first entry: a new value takes the one of value 0, as a value-initialized enum holds.
enum class EGrade : uint8
{
	Low = 1,
	Mid = 0,
	High = 2
};


// An optional of every kind the inspector gives a value to: custom value types, a struct, a scalar, a string, an enum.
struct SOptionals
{
	std::optional<SColor> Tint;
	std::optional<Vector3f> Offset;
	std::optional<SStats> Stats;
	std::optional<int32> Count;
	std::optional<FString> Label;
	std::optional<EGrade> Grade;
};


// A data asset whose C++ default holds a keyed entry, a string-map entry and an engaged optional whose values differ from
// their element types' defaults: each merges whole, and ReadTyped constructs an element (and an optional's value) afresh.
struct SRig
{
	TArray<SBurst> Modes { SBurst { "Burst", 10, 2 } };   // meta::Keyed("Name")
	TStringMap<SCharge> Slots { { FString("main"), SCharge { 5, 7 } } };
	std::optional<SCharge> Charge = SCharge { 5, 7 };
};
}


FRT_DECLARE_TYPE(edittest::SStats, "EditTest.Stats");
FRT_DECLARE_TYPE(edittest::SMode, "EditTest.Mode");
FRT_DECLARE_TYPE(edittest::SItem, "EditTest.Item");
FRT_DECLARE_TYPE(edittest::SLootRow, "EditTest.LootRow");
FRT_DECLARE_TYPE(edittest::SCharge, "EditTest.Charge");
FRT_DECLARE_TYPE(edittest::SBurst, "EditTest.Burst");
FRT_DECLARE_TYPE(edittest::SRig, "EditTest.Rig");
FRT_DECLARE_ENUM_REFLECTION(
	edittest::EGrade,
	FRT_ENUM_ENTRY(edittest::EGrade, Low),
	FRT_ENUM_ENTRY(edittest::EGrade, Mid),
	FRT_ENUM_ENTRY(edittest::EGrade, High));
FRT_DECLARE_TYPE(edittest::EGrade, "EditTest.Grade");
FRT_DECLARE_TYPE(edittest::SOptionals, "EditTest.Optionals");

FRT_REFLECT_STRUCT(edittest::SStats)
	FRT_FIELD(Health)
	FRT_FIELD(Speed)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(edittest::SMode)
	FRT_FIELD(Name)
	FRT_FIELD(Rate)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(edittest::SItem, meta::DataAsset)
	FRT_FIELD(Count)
	FRT_FIELD(Label, meta::FormerNames("Title"))
	FRT_FIELD(Stats)
	FRT_FIELD(Tuned, meta::Instanceable)
	FRT_FIELD(Spare)
	FRT_FIELD(Ammo)
	FRT_FIELD(Modes, meta::Keyed("Name"))
	FRT_FIELD(Tags)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(edittest::SLootRow, meta::TableRow)
	FRT_FIELD(Gold)
	FRT_FIELD(Name)
	FRT_FIELD(Mods)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(edittest::SCharge)
	FRT_FIELD(Power)
	FRT_FIELD(Delay)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(edittest::SBurst)
	FRT_FIELD(Name)
	FRT_FIELD(Rate)
	FRT_FIELD(Spread)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(edittest::SRig, meta::DataAsset)
	FRT_FIELD(Modes, meta::Keyed("Name"))
	FRT_FIELD(Slots)
	FRT_FIELD(Charge)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(edittest::SOptionals, meta::DataAsset)
	FRT_FIELD(Tint)
	FRT_FIELD(Offset)
	FRT_FIELD(Stats)
	FRT_FIELD(Count)
	FRT_FIELD(Label)
	FRT_FIELD(Grade)
FRT_REFLECT_END()


namespace
{
constexpr FStringLiteral ItemGuid = "4e1a7a3b9c0f42d68e1a2b3c4d5e6f71";
constexpr FStringLiteral TableGuid = "4e2a7a3b9c0f42d68e1a2b3c4d5e6f72";
constexpr FStringLiteral ItemPath = "/Project/Дані/Предмет.frt";
constexpr FStringLiteral TablePath = "/Project/Дані/Здобич.frt";

constexpr FStringLiteral ItemText =
	"$type: EditTest.Item\n"
	"$note: a crate of ammunition\n"
	"Count: 3\n"
	"Label: Ящик\n"
	"Stats:\n"
	"  Health: 20\n"
	"Tuned:\n"
	"  $version: 1\n"
	"  $note: tuned by hand\n"
	"  Health: 5\n"
	"Ammo: [1, 2, 3]\n"
	"Modes:\n"
	"  Burst: { Rate: 900 }\n"
	"  Single: { Rate: 100 }\n"
	"Tags:\n"
	"  heavy: 1\n"
	"Legacy: kept as written\n";

constexpr FStringLiteral TableText =
	"$type: frt.DataTable\n"
	"$rowType: EditTest.LootRow\n"
	"Defaults:\n"
	"  Gold: 5\n"
	"  Mods:\n"
	"    sharp: 1\n"
	"Rows:\n"
	"  Axe:\n"
	"    Gold: 9\n"
	"    Name: Сокира\n"
	"  Bow:\n"
	"    Name: Лук\n"
	"  Club: ~\n";

constexpr FStringLiteral OptionalsGuid = "4e4a7a3b9c0f42d68e1a2b3c4d5e6f74";
constexpr FStringLiteral OptionalsPath = "/Project/Дані/Опції.frt";

constexpr FStringLiteral RigGuid = "4e3a7a3b9c0f42d68e1a2b3c4d5e6f73";
constexpr FStringLiteral RigPath = "/Project/Дані/Спорядження.frt";
// The keyed entry and the optional write a field equal to the enclosing C++ default's value but not to the element type's;
// the map entry leaves one out.
constexpr FStringLiteral RigText =
	"$type: EditTest.Rig\n"
	"Modes:\n"
	"  Burst: { Rate: 10, Spread: 5 }\n"
	"Slots:\n"
	"  main: { Delay: 8 }\n"
	"Charge: { Power: 5, Delay: 9 }\n";

SGuid Guid (FStringView Text)
{
	return SGuid::Parse(Text).value_or(SGuid {});
}

reflect::CDataTree Yaml (FStringView Text)
{
	reflect::CDataTree tree;
	EXPECT_TRUE(reflect::ParseYaml(Text, tree)) << FString(Text).CStr();
	return tree;
}

reflect::SReflectedEdit Edit (
	reflect::EReflectedEditOp Op,
	FStringView Path,
	FStringView Value = {},
	uint32 ToIndex = 0u)
{
	reflect::SReflectedEdit edit;
	edit.Op = Op;
	edit.FieldPath = FString(Path);
	if (!Value.IsEmpty())
	{
		edit.Value = Yaml(Value);
	}
	edit.ToIndex = ToIndex;
	return edit;
}

SAssetId RowId (FStringView Key)
{
	return SAssetId { Guid(TableGuid), MakeRowId(Key) };
}


// The documents' process: the scratch tree's mounts and writer, read-only or busy on demand, counting the writes.
class CTestHost final : public IDataDocumentHost
{
public:
	explicit CTestHost (test::meta::CWriterTree& InTree)
		: Tree(InTree)
	{}

	virtual const CMountTable* GetMounts () override { return &Tree.Mounts; }

	virtual SDocumentWriteAccess GetWriteAccess (FStringView) override
	{
		if (!ReadOnlyReason.IsEmpty())
		{
			return { nullptr, ReadOnlyReason };
		}
		if (bBusy)
		{
			return { nullptr, {}, true };
		}
		return { Tree.Writer.get(), {} };
	}

	virtual jobs::CWorkerPool* GetWorkerPool () override { return Pool; }

	test::meta::CWriterTree& Tree;
	FString ReadOnlyReason;
	bool bBusy = false;
	jobs::CWorkerPool* Pool = nullptr;   // null: the first check-out runs at once, on the test's thread
};


// The scratch project with the item, the table and their metas.
struct SFixture
{
	explicit SFixture (FStringView Name)
		: Tree(Name)
		, Host(Tree)
	{
		Tree.Write(ItemPath, ItemText);
		Tree.Write(FString::Format("{}.meta", ItemPath), test::meta::MakeMetaText(Guid(ItemGuid)));
		Tree.Write(TablePath, TableText);
		Tree.Write(FString::Format("{}.meta", TablePath), test::meta::MakeMetaText(Guid(TableGuid)));
	}

	std::unique_ptr<CDataDocument> OpenItem ()
	{
		SDiagnostic problem;
		std::unique_ptr<CDataDocument> document =
			CDataDocument::Open(&Host, SAssetId { Guid(ItemGuid), 0u }, ItemPath, &problem);
		EXPECT_NE(document, nullptr) << problem.Message.CStr();
		return document;
	}

	std::unique_ptr<CDataDocument> OpenTable ()
	{
		SDiagnostic problem;
		std::unique_ptr<CDataDocument> document =
			CDataDocument::Open(&Host, SAssetId { Guid(TableGuid), 0u }, TablePath, &problem);
		EXPECT_NE(document, nullptr) << problem.Message.CStr();
		return document;
	}

	// Saves Document as the runner of the commands does: its bytes as one operation of the writer, and what became of it.
	bool Save (CDataDocument& Document, FString& OutError)
	{
		DocumentSave_D save;
		if (!Document.BeginSave(save, &OutError))
		{
			return false;
		}
		const SAssetCommandResult result =
			RunAssetOp(*Tree.Writer, MakeSaveOp(Document.GetMountPath(), save, Document.GetDiskHash()));
		const bool bWritten = result.IsOk() && !result.Report.bStale;
		Writes += bWritten ? 1u : 0u;
		Document.EndSave(save, bWritten);
		OutError = bWritten ? FString() : result.Report.bStale ? FString("stale") : result.Vcs.Message;
		return bWritten;
	}

	test::meta::CWriterTree Tree;
	CTestHost Host;
	uint32 Writes = 0u;
};


FString Emitted (const CDataDocument& Document)
{
	FString text;
	SDiagnostic error;
	EXPECT_TRUE(Document.Emit(text, &error)) << error.Message.CStr();
	return text;
}

// The effective value at Path of Target (the layers merged), as text; "" when absent.
FString EffectiveText (const CDataDocument& Document, const SAssetId& Target, FStringView Path)
{
	const reflect::CDataTree merged = reflect::MergeLayers(Document.GetObjectType(), Document.GetLayers(Target));
	const reflect::HDataNode value = merged.GetRoot().Find(Path);
	return value.IsScalar() ? FString(value.GetText()) : FString();
}

// The lines of Text without the block of the row Key (its "  Key:" line and the deeper lines after it).
FString WithoutRow (FStringView Text, FStringView Key)
{
	FString out;
	bool bInRow = false;
	FStringView rest = Text;
	const FString head = FString::Format("  {}:", Key);
	while (!rest.IsEmpty())
	{
		const SStringSplit split = rest.SplitFirst('\n');
		const FStringView line = split.Left;
		rest = split.bFound ? split.Right : FStringView();
		if (line.StartsWith(head.View()))
		{
			bInRow = true;
			continue;
		}
		if (bInRow && line.StartsWith("    "))
		{
			continue;
		}
		bInRow = false;
		out += line;
		out += '\n';
	}
	return out;
}
}


TEST(DataDocumentTest, EveryOpAndItsUndoLeaveTheEmittedBytesAsTheyWereAndRedoGivesTheEditAgain)
{
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types { test::TypeDescOf<edittest::SItem>(), test::TypeDescOf<edittest::SLootRow>() };
	ASSERT_TRUE(types.IsRegistered());
	SFixture fixture("Документ - кожна дія");
	using reflect::EReflectedEditOp;
	struct SCase
	{
		const char* What;
		reflect::SReflectedEdit Edit;
	};
	const SCase cases[] = {
		{ "a scalar at the root", Edit(EReflectedEditOp::Set, "Count", "7") },
		{ "a string", Edit(EReflectedEditOp::Set, "Label", "\"Новий ящик\"") },
		{ "a former name", Edit(EReflectedEditOp::Set, "Title", "Перейменований") },
		{ "inside a whole value the source holds", Edit(EReflectedEditOp::Set, "Stats.Speed", "4") },
		{ "inside a whole value no layer sets", Edit(EReflectedEditOp::Set, "Spare.Health", "77") },
		{ "an Instanceable struct's field", Edit(EReflectedEditOp::Set, "Tuned.Speed", "2.25") },
		{ "a keyed entry's field", Edit(EReflectedEditOp::Set, "Modes.Burst.Rate", "1200") },
		{ "a new keyed entry", Edit(EReflectedEditOp::AddKey, "Modes.Auto") },
		{ "a new map entry", Edit(EReflectedEditOp::AddKey, "Tags.light", "2") },
		{ "an item inserted", Edit(EReflectedEditOp::AddKey, "Ammo.1", "9") },
		{ "an item appended", Edit(EReflectedEditOp::AddKey, "Ammo.3") },
		{ "an own keyed entry removed", Edit(EReflectedEditOp::RemoveKey, "Modes.Single") },
		{ "an item removed", Edit(EReflectedEditOp::RemoveKey, "Ammo.0") },
		{ "an item moved", Edit(EReflectedEditOp::MoveItem, "Ammo.2", {}, 0u) },
		{ "a reset at the root", Edit(EReflectedEditOp::Reset, "Count") },
		{ "a reset inside a whole value", Edit(EReflectedEditOp::Reset, "Stats.Health") },
		{ "a whole value set", Edit(EReflectedEditOp::Set, "Stats", "{ Health: 1, Speed: 2 }") },
		{ "the root's $note", Edit(EReflectedEditOp::Set, "$note", "\"changed\"") },
		{ "a nested $note reset", Edit(EReflectedEditOp::Reset, "Tuned.$note") },
	};
	for (const SCase& testCase : cases)
	{
		SCOPED_TRACE(testCase.What);
		std::unique_ptr<CDataDocument> document = fixture.OpenItem();
		ASSERT_NE(document, nullptr);
		ASSERT_FALSE(document->IsReadOnly()) << document->GetReadOnlyReason().CStr();
		const FString before = Emitted(*document);
		const uint64 revision = document->GetRevision();
		FString error;
		ASSERT_TRUE(document->Execute(SAssetCommand { document->GetId(), testCase.Edit }, &error)) << error.CStr();
		const FString edited = Emitted(*document);
		EXPECT_NE(edited, before) << "the edit changes the bytes";
		EXPECT_TRUE(document->IsDirty());
		EXPECT_GT(document->GetRevision(), revision);
		ASSERT_TRUE(document->Undo(&error)) << error.CStr();
		EXPECT_EQ(Emitted(*document), before) << "undo leaves the bytes as they were:\n" << edited.CStr();
		EXPECT_FALSE(document->IsDirty());
		ASSERT_TRUE(document->Redo(&error)) << error.CStr();
		EXPECT_EQ(Emitted(*document), edited) << "redo gives the edit's bytes again";
		ASSERT_TRUE(document->Undo(&error)) << error.CStr();
		EXPECT_EQ(Emitted(*document), before);
	}

	// What some of them mean.
	std::unique_ptr<CDataDocument> document = fixture.OpenItem();
	const SAssetId item = document->GetId();
	ASSERT_TRUE(document->Execute(SAssetCommand { item, Edit(EReflectedEditOp::Set, "Title", "Перейменований") }));
	EXPECT_EQ(EffectiveText(*document, item, "Label"), FString("Перейменований")) << "a former name names its field";
	EXPECT_FALSE(document->GetTree().GetRoot().FindChild("Title").IsValid());
	ASSERT_TRUE(document->Execute(SAssetCommand { item, Edit(EReflectedEditOp::Set, "Spare.Health", "77") }));
	const reflect::HDataNode spare = document->GetTree().GetRoot().FindChild("Spare");
	ASSERT_TRUE(spare.IsMap());
	EXPECT_EQ(spare.GetCount(), 1u) << "a whole value the source writes holds what differs from the C++ default";
	{
		// The value read as ReadEffective reads it: the field the whole value leaves out is its C++ default.
		edittest::SItem typed;
		const reflect::HDataNode root = document->GetTree().GetRoot();
		ASSERT_TRUE(
			reflect::ReadEffective(document->GetType(), std::span<const reflect::HDataNode>(&root, 1u), &typed));
		EXPECT_EQ(typed.Spare.Health, 77);
		EXPECT_EQ(typed.Spare.Speed, 1.5f);
		EXPECT_EQ(typed.Stats.Health, 20);
	}
	ASSERT_TRUE(document->Execute(SAssetCommand { item, Edit(EReflectedEditOp::Set, "Stats.Speed", "4") }));
	EXPECT_EQ(EffectiveText(*document, item, "Stats.Health"), FString("20")) << "the sibling the source holds stays";
	ASSERT_TRUE(document->Execute(SAssetCommand { item, Edit(EReflectedEditOp::MoveItem, "Ammo.2", {}, 0u) }));
	const reflect::HDataNode ammo = document->GetTree().GetRoot().FindChild("Ammo");
	ASSERT_EQ(ammo.GetCount(), 3u);
	EXPECT_EQ(ammo.GetValue(0u).GetText(), FStringView("3"));
	EXPECT_EQ(document->GetUndoStack().size(), 3u + 1u);

	// Edits that do not apply change nothing and are not recorded.
	const FString kept = Emitted(*document);
	FString error;
	EXPECT_FALSE(document->Execute(SAssetCommand { item, Edit(EReflectedEditOp::AddKey, "Modes.Burst") }, &error))
		<< "a key that exists";
	EXPECT_FALSE(error.IsEmpty());
	EXPECT_FALSE(document->Execute(SAssetCommand { item, Edit(EReflectedEditOp::MoveItem, "Ammo.0", {}, 5u) }, &error))
		<< "past the end";
	EXPECT_FALSE(document->Execute(SAssetCommand { item, Edit(EReflectedEditOp::Reset, "Spare.Speed") }, &error))
		<< "not held";
	EXPECT_FALSE(document->Execute(SAssetCommand { item, Edit(EReflectedEditOp::Set, "NoSuchField", "1") }, &error));
	EXPECT_FALSE(document->Execute(SAssetCommand { item, Edit(EReflectedEditOp::Set, "Count") }, &error))
		<< "Set needs a value";
	EXPECT_FALSE(document->Execute(
		SAssetCommand { SAssetId { Guid(TableGuid), 0u }, Edit(EReflectedEditOp::Set, "Count", "1") }, &error));
	EXPECT_EQ(Emitted(*document), kept);
	EXPECT_EQ(document->GetUndoStack().size(), 4u);
	EXPECT_TRUE(document->GetRedoStack().empty());
	ASSERT_TRUE(document->Undo());
	EXPECT_EQ(document->GetRedoStack().size(), 1u);
	ASSERT_TRUE(document->Execute(SAssetCommand { item, Edit(EReflectedEditOp::Set, "Count", "8") }));
	EXPECT_TRUE(document->GetRedoStack().empty()) << "a new edit empties the redo stack";
}

// What a worker gets of an open document: the bytes a save would have written when it was taken, whatever is edited, undone
// or closed after it; and it outlives the document.
TEST(DataDocumentTest, ASnapshotKeepsTheBytesOfItsRevisionWhateverHappensToTheDocument)
{
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types { test::TypeDescOf<edittest::SItem>(), test::TypeDescOf<edittest::SLootRow>() };
	ASSERT_TRUE(types.IsRegistered());
	SFixture fixture("Документ - знімок");
	const auto emit = [] (const DocumentSnapshot_D& Snapshot, reflect::TypeId Type)
	{
		FString text;
		SDiagnostic error;
		EXPECT_TRUE(Snapshot.Emit(Type, text, &error)) << error.Message.CStr();
		return text;
	};
	std::unique_ptr<CDataDocument> document = fixture.OpenItem();
	ASSERT_NE(document, nullptr);
	const reflect::TypeId type = document->GetType();
	const FString first = Emitted(*document);
	const std::shared_ptr<const DocumentSnapshot_D> before = document->TakeSnapshot();
	EXPECT_EQ(emit(*before, type), first);

	FString error;
	ASSERT_TRUE(document->Execute(
		SAssetCommand { document->GetId(), Edit(reflect::EReflectedEditOp::Set, "Count", "7") }, &error))
		<< error.CStr();
	const FString second = Emitted(*document);
	ASSERT_NE(second, first);
	const std::shared_ptr<const DocumentSnapshot_D> after = document->TakeSnapshot();
	EXPECT_EQ(emit(*before, type), first) << "the edit changed a snapshot taken before it";
	EXPECT_EQ(emit(*after, type), second);

	ASSERT_TRUE(document->Undo(&error)) << error.CStr();
	EXPECT_EQ(emit(*after, type), second);
	document.reset();
	EXPECT_EQ(emit(*before, type), first);
	EXPECT_EQ(emit(*after, type), second);

	// What cannot be written says so, as the document's own Emit does.
	FString text = "left over";
	SDiagnostic refusal;
	EXPECT_FALSE(DocumentSnapshot_D::FromTree(Yaml("[1, 2]\n"))->Emit(type, text, &refusal));
	EXPECT_TRUE(text.IsEmpty());
	EXPECT_FALSE(refusal.Message.IsEmpty());
}

TEST(DataDocumentTest, ResetDeletesTheKeyAndTheValueComesFromTheTablesDefaultsAndAnInheritedEntryIsTombstoned)
{
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types { test::TypeDescOf<edittest::SItem>(), test::TypeDescOf<edittest::SLootRow>() };
	ASSERT_TRUE(types.IsRegistered());
	SFixture fixture("Документ - скидання");
	std::unique_ptr<CDataDocument> table = fixture.OpenTable();
	ASSERT_NE(table, nullptr);
	ASSERT_TRUE(table->IsTable());
	EXPECT_EQ(table->FindRowKey(MakeRowId("Axe")), FString("Axe"));
	using reflect::EReflectedEditOp;
	const SAssetId axe = RowId("Axe");
	const SAssetId bow = RowId("Bow");
	EXPECT_EQ(EffectiveText(*table, axe, "Gold"), FString("9"));
	const FString before = Emitted(*table);

	FString error;
	ASSERT_TRUE(table->Execute(SAssetCommand { axe, Edit(EReflectedEditOp::Reset, "Gold") }, &error)) << error.CStr();
	EXPECT_FALSE(table->GetOwnNode(axe).FindChild("Gold").IsValid()) << "reset deletes the key";
	EXPECT_EQ(EffectiveText(*table, axe, "Gold"), FString("5")) << "the effective value comes from Defaults:";
	ASSERT_TRUE(table->Undo(&error)) << error.CStr();
	EXPECT_EQ(Emitted(*table), before);

	// An entry Defaults: gives is tombstoned in the row; an own one is deleted.
	ASSERT_TRUE(table->Execute(SAssetCommand { bow, Edit(EReflectedEditOp::RemoveKey, "Mods.sharp") }, &error))
		<< error.CStr();
	const reflect::HDataNode tombstone = table->GetOwnNode(bow).Find("Mods.sharp");
	ASSERT_TRUE(tombstone.IsValid());
	EXPECT_TRUE(tombstone.IsNull());
	const reflect::CDataTree merged = reflect::MergeLayers(table->GetObjectType(), table->GetLayers(bow));
	EXPECT_FALSE(merged.GetRoot().Find("Mods.sharp").IsValid());
	EXPECT_FALSE(table->Execute(SAssetCommand { bow, Edit(EReflectedEditOp::RemoveKey, "Mods.sharp") }, &error))
		<< "removed already";
	ASSERT_TRUE(table->Execute(SAssetCommand { bow, Edit(EReflectedEditOp::AddKey, "Mods.keen", "3") }, &error))
		<< error.CStr();
	ASSERT_TRUE(table->Execute(SAssetCommand { bow, Edit(EReflectedEditOp::RemoveKey, "Mods.keen") }, &error))
		<< error.CStr();
	EXPECT_FALSE(table->GetOwnNode(bow).Find("Mods.keen").IsValid()) << "an own entry is deleted, not tombstoned";
	while (table->CanUndo())
	{
		ASSERT_TRUE(table->Undo(&error)) << error.CStr();
	}
	EXPECT_EQ(Emitted(*table), before);

	// A row written as null (every default) takes an edit, and its undo writes null again.
	const SAssetId club = RowId("Club");
	ASSERT_TRUE(table->Execute(SAssetCommand { club, Edit(EReflectedEditOp::Set, "Name", "Палиця") }, &error))
		<< error.CStr();
	EXPECT_EQ(EffectiveText(*table, club, "Name"), FString("Палиця"));
	EXPECT_EQ(EffectiveText(*table, club, "Gold"), FString("5"));
	ASSERT_TRUE(table->Undo(&error)) << error.CStr();
	EXPECT_EQ(Emitted(*table), before);
	EXPECT_FALSE(table->Execute(
		SAssetCommand { SAssetId { Guid(TableGuid), 0u }, Edit(EReflectedEditOp::Set, "Gold", "1") }, &error))
		<< "a table's edits name a row";
	EXPECT_FALSE(table->Execute(SAssetCommand { RowId("Nope"), Edit(EReflectedEditOp::Set, "Gold", "1") }, &error));
}

TEST(DataDocumentTest, ARowEditChangesOnlyThatRowsBytes)
{
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types { test::TypeDescOf<edittest::SItem>(), test::TypeDescOf<edittest::SLootRow>() };
	ASSERT_TRUE(types.IsRegistered());
	SFixture fixture("Документ - рядок");
	std::unique_ptr<CDataDocument> table = fixture.OpenTable();
	ASSERT_NE(table, nullptr);
	const FString before = Emitted(*table);
	using reflect::EReflectedEditOp;
	for (const reflect::SReflectedEdit& edit : {
		Edit(EReflectedEditOp::Set, "Gold", "12"), Edit(EReflectedEditOp::AddKey, "Mods.keen", "2"),
		Edit(EReflectedEditOp::RemoveKey, "Mods.sharp"), Edit(EReflectedEditOp::Set, "Name", "\"Довгий лук\"")
	})
	{
		ASSERT_TRUE(table->Execute(SAssetCommand { RowId("Bow"), edit }));
	}
	const FString after = Emitted(*table);
	EXPECT_NE(after, before);
	EXPECT_EQ(WithoutRow(after, "Bow"), WithoutRow(before, "Bow")) << "before:\n"
		<< before.CStr() << "after:\n"
		<< after.CStr();
	EXPECT_NE(WithoutRow(after, "Axe"), WithoutRow(before, "Axe"));
}

TEST(DataDocumentTest, SaveChecksOutBeforeItWritesNeverWritesTheMetaAndWritesCanonicalBytes)
{
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types { test::TypeDescOf<edittest::SItem>(), test::TypeDescOf<edittest::SLootRow>() };
	ASSERT_TRUE(types.IsRegistered());
	SFixture fixture("Документ - збереження");
	const FString metaPath = FString::Format("{}.meta", ItemPath);
	const FString meta = fixture.Tree.Read(metaPath);
	std::unique_ptr<CDataDocument> document = fixture.OpenItem();
	ASSERT_NE(document, nullptr);
	EXPECT_TRUE(fixture.Tree.Vcs.GetWriteCalls().empty()) << "opening asks the VCS nothing";
	using reflect::EReflectedEditOp;
	FString error;
	EXPECT_FALSE(
		document->Execute(SAssetCommand { document->GetId(), Edit(EReflectedEditOp::AddKey, "Modes.Burst") }, &error));
	EXPECT_FALSE(
		document->Execute(SAssetCommand { document->GetId(), Edit(EReflectedEditOp::Reset, "Spare.Speed") }, &error));
	EXPECT_TRUE(fixture.Tree.Vcs.GetCalls().empty()) << "an edit that does not apply asks the VCS nothing";
	ASSERT_TRUE(
		document->Execute(SAssetCommand { document->GetId(), Edit(EReflectedEditOp::Set, "Count", "11") }, &error))
		<< error.CStr();
	const std::vector<test::CRecordingVcsProvider::SCall> firstEdit = fixture.Tree.Vcs.GetWriteCalls();
	ASSERT_EQ(firstEdit.size(), 1u) << "the first edit checks the file out";
	EXPECT_EQ(firstEdit[0].Name, FString("CheckOut"));
	EXPECT_EQ(firstEdit[0].Files, std::vector<FString> { fixture.Tree.VcsPath(ItemPath) });
	ASSERT_TRUE(
		document->Execute(SAssetCommand { document->GetId(), Edit(EReflectedEditOp::Set, "Count", "12") }, &error));
	EXPECT_EQ(fixture.Tree.Vcs.GetWriteCalls().size(), 1u) << "once";

	FString fileDuringCheckOut;
	fixture.Tree.Vcs.SetDuringNextCheckOut([&] { fileDuringCheckOut = fixture.Tree.Read(ItemPath); });
	ASSERT_TRUE(fixture.Save(*document, error)) << error.CStr();
	EXPECT_EQ(fileDuringCheckOut, FString(ItemText)) << "the save's check-out comes before its write";
	const FString saved = fixture.Tree.Read(ItemPath);
	EXPECT_EQ(saved, Emitted(*document));
	EXPECT_NE(saved.View().Find("Count: 12"), FStringView::NotFound);
	EXPECT_EQ(fixture.Tree.Read(metaPath), meta) << "the meta is never written";
	for (const test::CRecordingVcsProvider::SCall& call : fixture.Tree.Vcs.GetWriteCalls())
	{
		EXPECT_EQ(call.Name, FString("CheckOut")) << "a save adds, moves and deletes nothing";
	}
	EXPECT_FALSE(document->IsDirty());
	EXPECT_EQ(fixture.Writes, 1u);

	// Canonical: the saved bytes parsed and emitted again are the same bytes.
	reflect::CDataTree reread = Yaml(saved);
	FString again;
	ASSERT_TRUE(reflect::EmitDocument(reread, document->GetType(), again));
	EXPECT_EQ(again, saved);
}

TEST(DataDocumentTest, WhatASaveWritesIsWhatTheDocumentWasWhenItWasTaken)
{
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types { test::TypeDescOf<edittest::SItem>(), test::TypeDescOf<edittest::SLootRow>() };
	ASSERT_TRUE(types.IsRegistered());
	SFixture fixture("Документ - два збереження");
	std::unique_ptr<CDataDocument> document = fixture.OpenItem();
	ASSERT_NE(document, nullptr);
	const auto set = [&document] (FStringView Count)
	{
		EXPECT_TRUE(document->Execute(
			SAssetCommand { document->GetId(), Edit(reflect::EReflectedEditOp::Set, "Count", Count) }));
	};
	const hash::SContentHash read = document->GetDiskHash();
	DocumentSave_D first;
	DocumentSave_D second;
	set("11");
	ASSERT_TRUE(document->BeginSave(first));
	set("12");
	ASSERT_TRUE(document->BeginSave(second));
	set("13");
	EXPECT_NE(first.Text, second.Text);
	EXPECT_EQ(document->GetDiskHash(), read) << "nothing is written yet";

	document->EndSave(first, true);
	EXPECT_TRUE(document->IsSaving());
	EXPECT_TRUE(document->IsDirty());
	EXPECT_EQ(document->GetDiskHash(), hash::HashContent(first.Text.View().AsBytes()));
	document->EndSave(second, false);
	EXPECT_FALSE(document->IsSaving());
	EXPECT_EQ(document->GetDiskHash(), hash::HashContent(first.Text.View().AsBytes())) << "the second wrote nothing";
	document->EndSave(second, true);   // it was finished later
	EXPECT_EQ(document->GetDiskHash(), hash::HashContent(second.Text.View().AsBytes()));
	EXPECT_TRUE(document->IsDirty());
	EXPECT_TRUE(document->Undo());
	EXPECT_FALSE(document->IsDirty()) << "12 is what the file has";

	// Read again since: an answer that comes late says nothing about the bytes that it has now.
	ASSERT_TRUE(document->BeginSave(first));
	ASSERT_TRUE(document->Revert());
	document->EndSave(first, true);
	EXPECT_EQ(document->GetDiskHash(), read);
	EXPECT_FALSE(document->IsDirty());
}

TEST(DataDocumentTest, ADocumentThatFollowsItsFileKeepsItsEditsAndItsSteps)
{
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types { test::TypeDescOf<edittest::SItem>(), test::TypeDescOf<edittest::SLootRow>() };
	ASSERT_TRUE(types.IsRegistered());
	SFixture fixture("Документ - переїзд");
	std::unique_ptr<CDataDocument> document = fixture.OpenItem();
	ASSERT_NE(document, nullptr);
	FString error;
	ASSERT_TRUE(document->Execute(
		SAssetCommand { document->GetId(), Edit(reflect::EReflectedEditOp::Set, "Count", "11") }, &error));
	constexpr FStringLiteral moved = "/Project/Переїхало.frt";
	std::error_code ec;
	std::filesystem::rename(fixture.Tree.Abs(ItemPath), fixture.Tree.Abs(moved), ec);
	ASSERT_FALSE(ec) << ec.message();
	document->FollowFile(moved);
	EXPECT_EQ(document->GetMountPath(), moved);
	EXPECT_TRUE(document->IsDirty());
	EXPECT_TRUE(document->CanUndo());
	ASSERT_TRUE(fixture.Save(*document, error)) << error.CStr();
	EXPECT_NE(fixture.Tree.Read(moved).View().Find("Count: 11"), FStringView::NotFound);
	EXPECT_FALSE(fixture.Tree.Exists(ItemPath));
}

TEST(DataDocumentTest, AFileChangedSinceItWasReadIsNeverOverwrittenAndRevertReadsItAgain)
{
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types { test::TypeDescOf<edittest::SItem>(), test::TypeDescOf<edittest::SLootRow>() };
	ASSERT_TRUE(types.IsRegistered());
	SFixture fixture("Документ - застаріле");
	std::unique_ptr<CDataDocument> document = fixture.OpenItem();
	ASSERT_NE(document, nullptr);
	ASSERT_TRUE(
		document->Execute(SAssetCommand { document->GetId(), Edit(reflect::EReflectedEditOp::Set, "Count", "11") }));
	constexpr FStringLiteral theirs = "$type: EditTest.Item\nCount: 40\n";
	fixture.Tree.Write(ItemPath, theirs);
	FString error;
	EXPECT_FALSE(fixture.Save(*document, error));
	EXPECT_EQ(error, "stale");
	EXPECT_EQ(fixture.Tree.Read(ItemPath), FString(theirs)) << "never overwritten";
	EXPECT_TRUE(document->IsDirty());
	ASSERT_TRUE(document->Revert(&error)) << error.CStr();
	EXPECT_FALSE(document->IsDirty());
	EXPECT_FALSE(document->CanUndo());
	EXPECT_EQ(EffectiveText(*document, document->GetId(), "Count"), FString("40"));
	EXPECT_EQ(EffectiveText(*document, document->GetId(), "Stats.Health"), FString("10"));
}

TEST(DataDocumentTest, ARefusedCheckOutLeavesTheDocumentReadOnlyNamingTheOwner)
{
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types { test::TypeDescOf<edittest::SItem>(), test::TypeDescOf<edittest::SLootRow>() };
	ASSERT_TRUE(types.IsRegistered());
	SFixture fixture("Документ - відмова");
	fixture.Tree.Vcs.Refuse("CheckOut", EVcsError::LockedByOther, "locked in another workspace");
	fixture.Tree.Vcs.SetStatus(
		fixture.Tree.VcsPath(ItemPath), SVcsStatus { EVcsState::LockedByOther, FString("Олеся") });
	std::unique_ptr<CDataDocument> document = fixture.OpenItem();
	ASSERT_NE(document, nullptr);
	EXPECT_FALSE(document->IsReadOnly()) << "nothing is asked before the first edit";
	const FString before = Emitted(*document);
	FString error;
	EXPECT_FALSE(document->Execute(
		SAssetCommand { document->GetId(), Edit(reflect::EReflectedEditOp::Set, "Count", "11") }, &error));
	EXPECT_TRUE(document->IsReadOnly());
	EXPECT_NE(document->GetReadOnlyReason().View().Find("Олеся"), FStringView::NotFound)
		<< document->GetReadOnlyReason().CStr();
	EXPECT_EQ(Emitted(*document), before);
	EXPECT_FALSE(fixture.Save(*document, error));
	EXPECT_EQ(fixture.Tree.Read(ItemPath), FString(ItemText));

	// The lock released: Revert reads the file again and asks again, so the next edit checks it out.
	fixture.Tree.Vcs.Refuse("CheckOut", EVcsError::None);
	ASSERT_TRUE(document->Revert(&error)) << error.CStr();
	EXPECT_FALSE(document->IsReadOnly()) << document->GetReadOnlyReason().CStr();
	ASSERT_TRUE(document->Execute(
		SAssetCommand { document->GetId(), Edit(reflect::EReflectedEditOp::Set, "Count", "11") }, &error))
		<< error.CStr();
	EXPECT_TRUE(document->IsDirty());
}

TEST(DataDocumentTest, AReadOnlyRunCannotEditOrWriteAndANewerBuildsDocumentOpensReadOnly)
{
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types { test::TypeDescOf<edittest::SItem>(), test::TypeDescOf<edittest::SLootRow>() };
	ASSERT_TRUE(types.IsRegistered());
	SFixture fixture("Документ - лише читання");
	fixture.Host.ReadOnlyReason = "this process is read-only (-Assets:ReadOnly=1)";
	std::unique_ptr<CDataDocument> document = fixture.OpenItem();
	ASSERT_NE(document, nullptr);
	EXPECT_TRUE(document->IsReadOnly());
	EXPECT_EQ(document->GetReadOnlyReason(), fixture.Host.ReadOnlyReason);
	FString error;
	EXPECT_FALSE(document->Execute(
		SAssetCommand { document->GetId(), Edit(reflect::EReflectedEditOp::Set, "Count", "11") }, &error));
	EXPECT_FALSE(fixture.Save(*document, error));
	EXPECT_TRUE(fixture.Tree.Vcs.GetCalls().empty()) << "a read-only run asks the VCS nothing";
	EXPECT_EQ(fixture.Tree.Read(ItemPath), FString(ItemText));
	EXPECT_EQ(fixture.Writes, 0u);

	// TYPE005: written by a newer build.
	fixture.Host.ReadOnlyReason.Clear();
	fixture.Tree.Write(ItemPath, "$type: EditTest.Item\n$version: 9\nCount: 2\n");
	std::unique_ptr<CDataDocument> newer = fixture.OpenItem();
	ASSERT_NE(newer, nullptr);
	EXPECT_TRUE(newer->IsReadOnly());
	EXPECT_NE(newer->GetReadOnlyReason().View().Find("TYPE005"), FStringView::NotFound)
		<< newer->GetReadOnlyReason().CStr();
	EXPECT_FALSE(
		newer->Execute(SAssetCommand { newer->GetId(), Edit(reflect::EReflectedEditOp::Set, "Count", "3") }, &error));
}

TEST(DataDocumentTest, UnknownKeysNotesAndANestedVersionSurviveAnEditAndASave)
{
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types { test::TypeDescOf<edittest::SItem>(), test::TypeDescOf<edittest::SLootRow>() };
	ASSERT_TRUE(types.IsRegistered());
	SFixture fixture("Документ - невідомі ключі");
	// A whole value holding a `$version`, a `$note` and an unknown key, edited inside: they stay too.
	fixture.Tree.Write(
		ItemPath,
		FString::Format("{}Spare:\n  $version: 2\n  $note: spare note\n  Health: 3\n  Retired: 1\n", ItemText));
	std::unique_ptr<CDataDocument> document = fixture.OpenItem();
	ASSERT_NE(document, nullptr);
	using reflect::EReflectedEditOp;
	FString error;
	const SAssetId item = document->GetId();
	for (const reflect::SReflectedEdit& edit : {
		Edit(EReflectedEditOp::Set, "Count", "5"), Edit(EReflectedEditOp::Set, "Tuned.Speed", "3"),
		Edit(EReflectedEditOp::Set, "Spare.Speed", "6"), Edit(EReflectedEditOp::Set, "Stats.Speed", "2")
	})
	{
		ASSERT_TRUE(document->Execute(SAssetCommand { item, edit }, &error)) << error.CStr();
	}
	ASSERT_TRUE(fixture.Save(*document, error)) << error.CStr();
	const FString saved = fixture.Tree.Read(ItemPath);
	for (const FStringView kept : {
		FStringView("Legacy: kept as written"), FStringView("$note: a crate of ammunition"),
		FStringView("$note: tuned by hand"), FStringView("$version: 1"), FStringView("$version: 2"),
		FStringView("$note: spare note"), FStringView("Retired: 1")
	})
	{
		EXPECT_NE(saved.View().Find(kept), FStringView::NotFound) << FString(kept).CStr() << " in\n" << saved.CStr();
	}
	const reflect::CDataTree reread = Yaml(saved);
	EXPECT_EQ(reread.GetRoot().Find("Tuned.$version").GetText(), FStringView("1"));
	EXPECT_EQ(reread.GetRoot().Find("Spare.$version").GetText(), FStringView("2"));
	EXPECT_EQ(reread.GetRoot().Find("Spare.Speed").GetText(), FStringView("6"));
}

TEST(DataDocumentTest, TheSetsQueueChangesNothingUntilApplyPendingAndARevertWaitsForASave)
{
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types { test::TypeDescOf<edittest::SItem>(), test::TypeDescOf<edittest::SLootRow>() };
	ASSERT_TRUE(types.IsRegistered());
	SFixture fixture("Документ - черга");
	CDocumentSet set(&fixture.Host);
	const SAssetId item { Guid(ItemGuid), 0u };
	CDataDocument* document = set.Open(item, ItemPath);
	ASSERT_NE(document, nullptr);
	EXPECT_EQ(set.Open(item, ItemPath), document) << "one document per asset";
	CDocumentAccess access(set, item, document->GetObjectType());
	EXPECT_FALSE(access.IsReadOnly());
	EXPECT_EQ(access.Read("Count").GetText(), FStringView("3"));
	EXPECT_TRUE(access.IsPresent("Count"));
	EXPECT_FALSE(access.IsPresent("Spare"));
	EXPECT_EQ(access.Read("Spare.Speed").GetText(), FStringView("1.5")) << "the effective value: the C++ default";
	EXPECT_EQ(access.Read("$note").GetText(), FStringView("a crate of ammunition"));
	EXPECT_EQ(access.Read("Tuned.$note").GetText(), FStringView("tuned by hand"));
	uint32 fields = 0u;
	EXPECT_TRUE(access.ForEachField("", [&] (const reflect::SReflectedField&) { ++fields; }));
	EXPECT_EQ(fields, 8u);

	ASSERT_TRUE(access.RequestEdit(Edit(reflect::EReflectedEditOp::Set, "Count", "5")));
	EXPECT_TRUE(set.HasPending());
	EXPECT_EQ(access.Read("Count").GetText(), FStringView("3")) << "queued, not applied";
	EXPECT_EQ(set.ApplyPending(), 1u);
	EXPECT_EQ(access.Read("Count").GetText(), FStringView("5"));
	EXPECT_EQ(document->GetStatus(), FString("Set Count"));
	ASSERT_EQ(set.GetDirtyDocuments().size(), 1u);
	EXPECT_EQ(set.GetDirtyDocuments().front(), document);
	EXPECT_FALSE(set.Close(item)) << "a dirty document stays open";

	set.RequestSave(item);
	EXPECT_FALSE(set.HasPending()) << "nobody writes files for a set without commands";
	EXPECT_TRUE(document->IsStatusError());

	// What a save writes is taken in its turn; an undo behind it goes on, a revert waits until the file is written.
	set.RequestBeginSave(item);
	const std::shared_ptr<const DocumentRequest_D> taken = set.FollowLastRequest();
	set.RequestUndo(item);
	set.RequestRevert(item);
	EXPECT_EQ(set.ApplyPending(), 2u);
	ASSERT_TRUE(taken->bEnded && !taken->bRefused && taken->Save.has_value());
	EXPECT_NE(taken->Save->Text.View().Find("Count: 5"), FStringView::NotFound);
	EXPECT_TRUE(document->IsSaving());
	EXPECT_EQ(access.Read("Count").GetText(), FStringView("3")) << "the undo after it";
	EXPECT_EQ(set.ApplyPending(), 0u);
	EXPECT_TRUE(set.HasPending());
	fixture.Tree.Write(ItemPath, taken->Save->Text);
	document->EndSave(*taken->Save, true);
	EXPECT_TRUE(document->IsDirty()) << "it was changed since";
	EXPECT_EQ(set.ApplyPending(), 1u);
	EXPECT_FALSE(document->IsDirty());
	EXPECT_EQ(access.Read("Count").GetText(), FStringView("5")) << "revert reads the saved file";
	EXPECT_TRUE(set.Close(item));
	EXPECT_EQ(access.GetDocument(), nullptr);
	EXPECT_TRUE(access.IsReadOnly()) << "a closed document's accessor edits nothing";
	EXPECT_FALSE(access.RequestEdit(Edit(reflect::EReflectedEditOp::Set, "Count", "6")));
}

TEST(DataDocumentTest, ADocumentClosedAndOpenedAgainHasANewerRevisionAndItsAccessorReadsTheNewDocument)
{
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types { test::TypeDescOf<edittest::SItem>(), test::TypeDescOf<edittest::SLootRow>() };
	ASSERT_TRUE(types.IsRegistered());
	SFixture fixture("Документ - знову відкритий");
	CDocumentSet set(&fixture.Host);
	const SAssetId item { Guid(ItemGuid), 0u };
	CDataDocument* first = set.Open(item, ItemPath);
	ASSERT_NE(first, nullptr);
	CDataDocument* table = set.Open(SAssetId { Guid(TableGuid), 0u }, TablePath);
	ASSERT_NE(table, nullptr);
	EXPECT_NE(table->GetRevision(), first->GetRevision()) << "no two documents share a revision";
	CDocumentAccess access(set, item, first->GetObjectType());
	EXPECT_EQ(access.Read("Count").GetText(), FStringView("3"));
	const uint64 closedRevision = first->GetRevision();

	// Closed while clean (CloseClean, as a reload of the project's view does), its file changed, opened again: possibly at
	// the same address, but never with a revision the closed one had, so the accessor builds its trees again.
	fixture.Tree.Write(ItemPath, "$type: EditTest.Item\nCount: 40\n");
	set.CloseClean();
	EXPECT_EQ(set.GetCount(), 0u);
	CDataDocument* again = set.Open(item, ItemPath);
	ASSERT_NE(again, nullptr);
	EXPECT_GT(again->GetRevision(), closedRevision)
		<< "a transient build of the new document is newer than the closed one's";
	EXPECT_EQ(access.GetDocument(), again);
	EXPECT_EQ(access.Read("Count").GetText(), FStringView("40"));
	EXPECT_EQ(access.Read("Stats.Health").GetText(), FStringView("10"));
}

TEST(DataDocumentTest, WhatAnEntryOrAnOptionalLeavesOutIsItsElementTypesDefaultInReadsAndInEditsInsideIt)
{
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types { test::TypeDescOf<edittest::SRig>() };
	ASSERT_TRUE(types.IsRegistered());
	SFixture fixture("Документ - елементи");
	fixture.Tree.Write(RigPath, RigText);
	fixture.Tree.Write(FString::Format("{}.meta", RigPath), test::meta::MakeMetaText(Guid(RigGuid)));
	CDocumentSet set(&fixture.Host);
	const SAssetId rig { Guid(RigGuid), 0u };
	SDiagnostic problem;
	CDataDocument* document = set.Open(rig, RigPath, &problem);
	ASSERT_NE(document, nullptr) << problem.Message.CStr();
	CDocumentAccess access(set, rig, document->GetObjectType());
	const FString before = Emitted(*document);

	// The accessor reads, field by field, what ReadEffective gives the game.
	const auto expectAsReadEffective = [&] (const char* When)
	{
		SCOPED_TRACE(When);
		edittest::SRig typed;
		const reflect::HDataNode root = document->GetTree().GetRoot();
		ASSERT_TRUE(
			reflect::ReadEffective(document->GetType(), std::span<const reflect::HDataNode>(&root, 1u), &typed));
		ASSERT_EQ(typed.Modes.size(), 1u);
		ASSERT_EQ(typed.Slots.count(FString("main")), 1u);
		ASSERT_TRUE(typed.Charge.has_value());
		const std::pair<const char*, int32> fields[] = {
			{ "Modes.Burst.Rate", typed.Modes[0].Rate },
			{ "Modes.Burst.Spread", typed.Modes[0].Spread },
			{ "Slots.main.Power", typed.Slots.at(FString("main")).Power },
			{ "Slots.main.Delay", typed.Slots.at(FString("main")).Delay },
			{ "Charge.Power", typed.Charge->Power },
			{ "Charge.Delay", typed.Charge->Delay },
		};
		for (const auto& [path, value] : fields)
		{
			EXPECT_EQ(access.Read(path).GetText(), FString::Format("{}", value).View()) << path;
		}
		std::vector<FString> paths;
		(void)access.ForEachField("Slots.main", [&] (const reflect::SReflectedField& Field)
		{
			EXPECT_EQ(Field.Value.GetText(), access.Read(Field.Path).GetText()) << Field.Path.CStr();
			paths.push_back(Field.Path);
		});
		EXPECT_EQ(paths.size(), 2u);
	};
	expectAsReadEffective("as written");
	EXPECT_EQ(access.Read("Slots.main.Power").GetText(), FStringView("1"))
		<< "the map entry's left-out field: SCharge's default";

	// An edit inside each whole value keeps what the entry wrote, though it equals the enclosing default's value.
	using reflect::EReflectedEditOp;
	FString error;
	for (const reflect::SReflectedEdit& edit : {
		Edit(EReflectedEditOp::Set, "Modes.Burst.Spread", "6"),
		Edit(EReflectedEditOp::Set, "Slots.main.Delay", "3"), Edit(EReflectedEditOp::Set, "Charge.Delay", "4")
	})
	{
		ASSERT_TRUE(document->Execute(SAssetCommand { rig, edit }, &error)) << error.CStr();
	}
	expectAsReadEffective("after the edits");
	EXPECT_EQ(access.Read("Modes.Burst.Rate").GetText(), FStringView("10"));
	EXPECT_EQ(access.Read("Charge.Power").GetText(), FStringView("5"));
	EXPECT_EQ(access.Read("Slots.main.Power").GetText(), FStringView("1"));
	EXPECT_EQ(document->GetTree().GetRoot().Find("Modes.Burst.Rate").GetText(), FStringView("10"))
		<< "kept in the entry";
	EXPECT_FALSE(document->GetTree().GetRoot().Find("Slots.main.Power").IsValid()) << "SCharge's default: not written";
	while (document->CanUndo())
	{
		ASSERT_TRUE(document->Undo(&error)) << error.CStr();
	}
	EXPECT_EQ(Emitted(*document), before);
}

TEST(DataDocumentTest, AnEmptyOptionalOfEveryKindTakesTheValueTheInspectorGivesIt)
{
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types { test::TypeDescOf<edittest::SOptionals>() };
	ASSERT_TRUE(types.IsRegistered());
	SFixture fixture("Документ - опції");
	fixture.Tree.Write(OptionalsPath, "$type: EditTest.Optionals\n");
	fixture.Tree.Write(FString::Format("{}.meta", OptionalsPath), test::meta::MakeMetaText(Guid(OptionalsGuid)));
	SDiagnostic problem;
	std::unique_ptr<CDataDocument> document =
		CDataDocument::Open(&fixture.Host, SAssetId { Guid(OptionalsGuid), 0u }, OptionalsPath, &problem);
	ASSERT_NE(document, nullptr) << problem.Message.CStr();
	const reflect::CTypeRegistry& registry = reflect::CTypeRegistry::Get();

	// The inspector's checkbox sets an empty optional to MakeDefaultEditValue of its value type: never `~`, which would leave
	// it empty (a custom value type's default is what writing a default-constructed one gives).
	for (const FStringView field : {
		FStringView("Tint"), FStringView("Offset"), FStringView("Stats"), FStringView("Count"), FStringView("Label"),
		FStringView("Grade")
	})
	{
		SCOPED_TRACE(FString(field).CStr());
		const reflect::SReflectedPath resolved = reflect::ResolveReflectedPath(registry, document->GetType(), field);
		ASSERT_TRUE(resolved.bValid);
		const reflect::STypeInfo* optional = registry.Get(resolved.Type);
		ASSERT_NE(optional, nullptr);
		ASSERT_EQ(optional->Kind, reflect::EKind::Optional);
		reflect::SReflectedEdit edit;
		edit.Op = reflect::EReflectedEditOp::Set;
		edit.FieldPath = FString(field);
		edit.Value = MakeDefaultEditValue(optional->Element);
		ASSERT_FALSE(edit.Value.IsEmpty());
		EXPECT_FALSE(edit.Value.GetRoot().IsNull()) << "a null would leave the optional empty";
		FString error;
		ASSERT_TRUE(document->Execute(SAssetCommand { document->GetId(), edit }, &error)) << error.CStr();
	}
	edittest::SOptionals typed;
	const reflect::HDataNode root = document->GetTree().GetRoot();
	ASSERT_TRUE(reflect::ReadEffective(document->GetType(), std::span<const reflect::HDataNode>(&root, 1u), &typed));
	EXPECT_TRUE(typed.Tint.has_value());
	EXPECT_TRUE(typed.Offset.has_value());
	ASSERT_TRUE(typed.Stats.has_value());
	EXPECT_EQ(typed.Stats->Health, 10);
	EXPECT_EQ(typed.Count, std::optional<int32>(0));
	EXPECT_EQ(typed.Label, std::optional<FString>(FString()));
	EXPECT_EQ(typed.Grade, std::optional<edittest::EGrade>(edittest::EGrade::Mid)) << "the entry of value 0";
}

TEST(DataDocumentTest, AnOpenDocumentWhoseFileChangedOnDiskIsReadAgainWhenCleanAndSaysSoWhenDirty)
{
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types { test::TypeDescOf<edittest::SItem>(), test::TypeDescOf<edittest::SLootRow>() };
	ASSERT_TRUE(types.IsRegistered());
	SFixture fixture("Документ - змінений на диску");
	CDocumentSet set(&fixture.Host);
	const SAssetId item { Guid(ItemGuid), 0u };
	const SAssetId table { Guid(TableGuid), 0u };
	CDataDocument* itemDocument = set.Open(item, ItemPath);
	CDataDocument* tableDocument = set.Open(table, TablePath);
	ASSERT_NE(itemDocument, nullptr);
	ASSERT_NE(tableDocument, nullptr);
	// The registry's view of the files: what it hashed them as when it last analysed them.
	std::map<FString, hash::SContentHash> registry {
		{ FString(ItemPath), itemDocument->GetDiskHash() },
		{ FString(TablePath), tableDocument->GetDiskHash() }
	};
	const auto lookup = [&registry] (FStringView MountPath)
	{
		const auto found = registry.find(FString(MountPath));
		return found != registry.end() ? found->second : hash::SContentHash {};
	};
	const auto writeAndAnalyse = [&] (FStringView MountPath, FStringView Text)
	{
		fixture.Tree.Write(MountPath, Text);
		registry[FString(MountPath)] = hash::HashContent(Text.AsBytes());
	};
	EXPECT_EQ(set.ReconcileWithDisk(lookup), 0u) << "as read";
	EXPECT_FALSE(set.HasPending());

	// A pull rewrote the clean item (not shown anywhere): read again, so coming back to it shows the new bytes.
	writeAndAnalyse(ItemPath, "$type: EditTest.Item\nCount: 40\n");
	EXPECT_EQ(set.ReconcileWithDisk(lookup), 1u);
	ASSERT_TRUE(set.HasPending());
	EXPECT_EQ(set.ApplyPending(), 1u);
	EXPECT_EQ(EffectiveText(*itemDocument, item, "Count"), FString("40"));
	EXPECT_EQ(set.ReconcileWithDisk(lookup), 0u) << "once per registry hash";

	// The dirty table keeps its edits and says so; Save is refused as stale, Revert takes the new bytes.
	FString error;
	ASSERT_TRUE(tableDocument->Execute(
		SAssetCommand { RowId("Bow"), Edit(reflect::EReflectedEditOp::Set, "Gold", "12") }, &error))
		<< error.CStr();
	writeAndAnalyse(TablePath, FString::Format("{}  Dagger: {{ Gold: 2 }}\n", TableText));
	EXPECT_EQ(set.ReconcileWithDisk(lookup), 1u);
	EXPECT_FALSE(set.HasPending()) << "a dirty document is never read again by itself";
	EXPECT_TRUE(tableDocument->IsDirty());
	EXPECT_TRUE(tableDocument->IsStatusError());
	EXPECT_NE(tableDocument->GetStatus().View().Find("changed on disk"), FStringView::NotFound)
		<< tableDocument->GetStatus().CStr();
	EXPECT_EQ(EffectiveText(*tableDocument, RowId("Bow"), "Gold"), FString("12"));
	EXPECT_EQ(set.ReconcileWithDisk(lookup), 0u);

	// A save of ours the registry has not analysed yet (it still has the hash it had before) changes nothing.
	ASSERT_TRUE(
		itemDocument->Execute(SAssetCommand { item, Edit(reflect::EReflectedEditOp::Set, "Count", "41") }, &error))
		<< error.CStr();
	ASSERT_TRUE(fixture.Save(*itemDocument, error)) << error.CStr();
	EXPECT_EQ(set.ReconcileWithDisk(lookup), 0u);
	EXPECT_FALSE(set.HasPending());
	registry[FString(ItemPath)] = itemDocument->GetDiskHash();
	EXPECT_EQ(set.ReconcileWithDisk(lookup), 0u) << "the registry caught up with the save";

	// Nothing while requests wait. Then the table, its edit undone, is clean but older than its file: read again too.
	writeAndAnalyse(ItemPath, "$type: EditTest.Item\nCount: 50\n");
	set.RequestUndo(table);
	EXPECT_EQ(set.ReconcileWithDisk(lookup), 0u);
	EXPECT_EQ(set.ApplyPending(), 1u);
	EXPECT_FALSE(tableDocument->IsDirty());
	EXPECT_EQ(set.ReconcileWithDisk(lookup), 2u);
	EXPECT_EQ(set.ApplyPending(), 2u);
	EXPECT_EQ(EffectiveText(*itemDocument, item, "Count"), FString("50"));
	EXPECT_FALSE(tableDocument->FindRowKey(MakeRowId("Dagger")).IsEmpty()) << "the table as the pull wrote it";
	EXPECT_EQ(set.ReconcileWithDisk(lookup), 0u);
}

// Somebody breaks the file of an open document in another program and mends it again, to the very bytes that the document has:
// then nothing is wrong any more, and nothing is read again that would say so.
TEST(DataDocumentTest, WhatAFileThatCouldNotBeReadLeftInTheStatusGoesWhenTheFileIsTheDocumentsAgain)
{
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types { test::TypeDescOf<edittest::SItem>() };
	ASSERT_TRUE(types.IsRegistered());
	SFixture fixture("Документ - зламаний і виправлений");
	CDocumentSet set(&fixture.Host);
	const SAssetId item { Guid(ItemGuid), 0u };
	CDataDocument* const document = set.Open(item, ItemPath);
	ASSERT_NE(document, nullptr);
	const FString whole = fixture.Tree.Read(ItemPath);
	const hash::SContentHash own = document->GetDiskHash();
	hash::SContentHash registry = own;
	const auto lookup = [&registry] (FStringView) { return registry; };
	const auto writeAndReconcile = [&] (FStringView Text)
	{
		fixture.Tree.Write(ItemPath, Text);
		registry = hash::HashContent(Text.AsBytes());
		(void)set.ReconcileWithDisk(lookup);
		(void)set.ApplyPending();
	};
	for (const char* const broken : { "$type: EditTest.Item\nCount: [\n", "Count: {\n" })
	{
		writeAndReconcile(broken);
		ASSERT_TRUE(document->IsStatusError()) << broken;
		ASSERT_FALSE(document->GetStatus().IsEmpty());
		ASSERT_EQ(document->GetDiskHash(), own) << "it stays as it was read";
	}
	writeAndReconcile(whole);
	EXPECT_EQ(document->GetStatus(), "");
	EXPECT_FALSE(document->IsStatusError());

	// What another request has said since then stays, whatever becomes of the file.
	FString error;
	const auto refuseAnEdit = [&]
	{
		set.RequestEdit({ item, Edit(reflect::EReflectedEditOp::AddKey, "Modes.Burst") });
		(void)set.ApplyPending();
		return document->GetStatus();
	};
	writeAndReconcile("Count: [\n");
	ASSERT_TRUE(document->IsStatusError());
	const FString refused = refuseAnEdit();
	ASSERT_TRUE(document->IsStatusError());
	writeAndReconcile(whole);
	EXPECT_EQ(document->GetStatus(), refused);

	// And so does the flag of one with edits of its own: Revert and the undo of the edits have their own rules.
	ASSERT_TRUE(document->Execute(SAssetCommand { item, Edit(reflect::EReflectedEditOp::Set, "Count", "41") }, &error))
		<< error.CStr();
	writeAndReconcile("$type: EditTest.Item\nCount: 40\n");
	const FString flagged = document->GetStatus();
	ASSERT_TRUE(flagged.Contains("changed on disk")) << flagged.CStr();
	writeAndReconcile(whole);
	EXPECT_EQ(document->GetStatus(), flagged);
	EXPECT_TRUE(document->IsDirty());
}

TEST(DataDocumentTest, WithAPoolTheFirstCheckOutRunsOnAWorkerWhileItsEditWaitsInTheQueue)
{
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types { test::TypeDescOf<edittest::SItem>(), test::TypeDescOf<edittest::SLootRow>() };
	ASSERT_TRUE(types.IsRegistered());
	SFixture fixture("Документ - видача на потоці");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 1u });
	fixture.Host.Pool = &pool;
	CDocumentSet set(&fixture.Host);
	const SAssetId item { Guid(ItemGuid), 0u };
	CDataDocument* document = set.Open(item, ItemPath);
	ASSERT_NE(document, nullptr);
	CDocumentAccess access(set, item, document->GetObjectType());
	// Applies the queue until it is empty, pumping the pool; false after 10 s.
	const auto applyAll = [&]
	{
		const uint64 deadline = platform::MakeDeadline(10.0);
		while (set.HasPending() && platform::ReadTimestamp() < deadline)
		{
			(void)pool.WaitForCompletions(0.01);
			(void)pool.PumpCompletions();
			(void)set.ApplyPending();
		}
		return !set.HasPending();
	};

	// An edit that does not apply asks the VCS nothing and starts no job.
	set.Enqueue(SAssetCommand { item, Edit(reflect::EReflectedEditOp::AddKey, "Modes.Burst") });
	EXPECT_EQ(set.ApplyPending(), 1u);
	EXPECT_TRUE(document->IsStatusError());
	EXPECT_FALSE(set.HasPending());
	EXPECT_TRUE(fixture.Tree.Vcs.GetCalls().empty());

	// The check-out is held inside the provider until the test has looked: the edits wait, the test's thread never blocks.
	std::mutex mutex;
	std::condition_variable released;
	bool bRelease = false;
	std::thread::id checkOutThread;
	fixture.Tree.Vcs.SetDuringNextCheckOut([&]
	{
		std::unique_lock lock(mutex);
		checkOutThread = std::this_thread::get_id();
		(void)released.wait_for(lock, std::chrono::seconds(10), [&] { return bRelease; });
	});
	ASSERT_TRUE(access.RequestEdit(Edit(reflect::EReflectedEditOp::Set, "Count", "5")));
	ASSERT_TRUE(access.RequestEdit(Edit(reflect::EReflectedEditOp::Set, "Label", "\"Інший\"")));
	EXPECT_EQ(set.ApplyPending(), 0u);
	EXPECT_EQ(set.ApplyPending(), 0u);
	EXPECT_TRUE(set.HasPending());
	EXPECT_FALSE(document->IsDirty()) << "the edits wait for the check-out";
	EXPECT_EQ(access.Read("Count").GetText(), FStringView("3"));
	{
		const std::lock_guard lock(mutex);
		bRelease = true;
	}
	released.notify_all();
	ASSERT_TRUE(applyAll());
	{
		const std::lock_guard lock(mutex);
		EXPECT_NE(checkOutThread, std::thread::id()) << "the provider was asked";
		EXPECT_NE(checkOutThread, std::this_thread::get_id()) << "on a worker, never on the owner thread";
	}
	EXPECT_EQ(access.Read("Count").GetText(), FStringView("5"));
	EXPECT_EQ(access.Read("Label").GetText(), FStringView("Інший"));
	EXPECT_EQ(document->GetUndoStack().size(), 2u);
	ASSERT_EQ(fixture.Tree.Vcs.GetWriteCalls().size(), 1u);
	EXPECT_EQ(fixture.Tree.Vcs.GetWriteCalls()[0].Name, FString("CheckOut"));
	ASSERT_TRUE(access.RequestEdit(Edit(reflect::EReflectedEditOp::Set, "Count", "6")));
	EXPECT_EQ(set.ApplyPending(), 1u) << "checked out: the next edit applies at once";

	// A refusal on the worker leaves the table read-only, naming the owner StatusOf gave there.
	fixture.Tree.Vcs.Refuse("CheckOut", EVcsError::LockedByOther, "locked in another workspace");
	fixture.Tree.Vcs.SetStatus(
		fixture.Tree.VcsPath(TablePath), SVcsStatus { EVcsState::LockedByOther, FString("Олеся") });
	CDataDocument* table = set.Open(SAssetId { Guid(TableGuid), 0u }, TablePath);
	ASSERT_NE(table, nullptr);
	set.Enqueue(SAssetCommand { RowId("Axe"), Edit(reflect::EReflectedEditOp::Set, "Gold", "1") });
	ASSERT_TRUE(applyAll());
	EXPECT_TRUE(table->IsReadOnly());
	EXPECT_NE(table->GetReadOnlyReason().View().Find("Олеся"), FStringView::NotFound)
		<< table->GetReadOnlyReason().CStr();
	EXPECT_TRUE(table->IsStatusError());
	EXPECT_FALSE(table->IsDirty());
	set.ShutDown();
}

// ---------------- Materials (M7 decision 26) ----------------


namespace
{
constexpr FStringLiteral LegacyMaterialGuid = "38b60dc10f7b44c4a521f8867f856994";
constexpr FStringLiteral LegacyMaterialPath = "/Project/Матеріали/Форма.frtmat.yml";
// Templates/Blank/Content/Materials/Shape.frtmat.yml as committed at the M7 stage-2 base (a v2 material): its bytes, not
// the template's file, so the case outlives the content migrations.
constexpr FStringLiteral LegacyMaterialText =
	"version: 2\nname: Shape\n\nalbedo:\n  color: { r: 0.8, g: 0.45, b: 0.25, a: 1 }\n";
constexpr FStringLiteral LegacyMaterialReason =
	"legacy material: run `FRT.bat assets migrate material-refs`, then `FRT.bat assets migrate documents`, to edit it";

constexpr FStringLiteral MaterialGuid = "5e1a7a3b9c0f42d68e1a2b3c4d5e6f75";
constexpr FStringLiteral MaterialPath = "/Project/Матеріали/Камінь.frt";
constexpr FStringLiteral MaterialText =
	"$type: frt.Material\n$version: 4\nalbedo:\n  color: [0.5, 0.5, 0.5, 1]\nroughness: 0.5\n";
}


TEST(DataDocumentTest, ALegacyMaterialOpensReadOnlyWithItsReasonAndNeitherAnEditNorASaveWritesAnything)
{
	FRT_TEST_MEMORY_POOL();
	SFixture fixture("Документ - старий матеріал");
	fixture.Tree.Write(LegacyMaterialPath, LegacyMaterialText);
	fixture.Tree.Write(
		FString::Format("{}.meta", LegacyMaterialPath), test::meta::MakeMetaText(Guid(LegacyMaterialGuid)));
	SDiagnostic problem;
	std::unique_ptr<CDataDocument> document =
		CDataDocument::Open(&fixture.Host, SAssetId { Guid(LegacyMaterialGuid), 0u }, LegacyMaterialPath, &problem);
	ASSERT_NE(document, nullptr) << problem.Message.CStr();
	EXPECT_EQ(document->GetType(), reflect::core_types::Get().Material);
	EXPECT_TRUE(document->IsReadOnly()) << "the host would write it: the legacy file alone makes it read-only";
	EXPECT_EQ(document->GetReadOnlyReason(), FString(LegacyMaterialReason));
	EXPECT_FALSE(document->IsDirty());
	// Its values as Material.Legacy converts them: the colour map as an [r, g, b, a] sequence.
	const reflect::HDataNode color = document->GetOwnNode(document->GetId()).Find("albedo.color");
	ASSERT_TRUE(color.IsSequence());
	EXPECT_EQ(color.GetCount(), 4u);
	EXPECT_EQ(color.GetValue(1u).GetText(), FStringView("0.45"));

	FString error;
	EXPECT_FALSE(document->Execute(
		SAssetCommand { document->GetId(), Edit(reflect::EReflectedEditOp::Set, "roughness", "0.25") }, &error));
	EXPECT_FALSE(document->IsDirty());
	EXPECT_FALSE(fixture.Save(*document, error));
	EXPECT_NE(error.View().Find("migrate material-refs`, then"), FStringView::NotFound) << error.CStr();
	EXPECT_EQ(fixture.Tree.Read(LegacyMaterialPath), FString(LegacyMaterialText))
		<< "a .frt-shaped text never lands in a .frtmat.yml";
	EXPECT_TRUE(fixture.Tree.Vcs.GetCalls().empty()) << "nothing asked the VCS";
	EXPECT_EQ(fixture.Writes, 0u);
	ASSERT_TRUE(document->Revert(&error)) << error.CStr();
	EXPECT_TRUE(document->IsReadOnly()) << "read again, still the legacy file";
	EXPECT_EQ(fixture.Tree.Read(LegacyMaterialPath), FString(LegacyMaterialText));
}

// The same legacy material as a Windows editor may store it - a UTF-8 byte order mark first, or UTF-16LE after its mark -
// which Material.Legacy imports (it decodes it with platform::DecodeTextFile): it opens read-only with its reason and
// the values its text gives, not "version 0 has no reader", and its stored bytes stay.
TEST(DataDocumentTest, ALegacyMaterialStoredWithAByteOrderMarkOrAsUtf16OpensReadOnlyWithTheValuesOfItsText)
{
	FRT_TEST_MEMORY_POOL();
	SFixture fixture("Документ - старий матеріал з міткою");
	fixture.Tree.Write(
		FString::Format("{}.meta", LegacyMaterialPath), test::meta::MakeMetaText(Guid(LegacyMaterialGuid)));
	FString withMark("\xEF\xBB\xBF");
	withMark += LegacyMaterialText;
	FString utf16("\xFF\xFE");
	for (const char c : FStringView(LegacyMaterialText))   // ASCII: each UTF-16LE unit is the byte, then a zero byte
	{
		utf16 += FStringView(&c, 1u);
		utf16 += FStringView("\0", 1u);
	}
	for (const FString& stored : { withMark, utf16 })
	{
		fixture.Tree.Write(LegacyMaterialPath, stored);
		SDiagnostic problem;
		std::unique_ptr<CDataDocument> document =
			CDataDocument::Open(&fixture.Host, SAssetId { Guid(LegacyMaterialGuid), 0u }, LegacyMaterialPath, &problem);
		ASSERT_NE(document, nullptr) << problem.Message.CStr();
		EXPECT_EQ(document->GetType(), reflect::core_types::Get().Material);
		EXPECT_TRUE(document->IsReadOnly());
		EXPECT_EQ(document->GetReadOnlyReason(), FString(LegacyMaterialReason));
		const reflect::HDataNode color = document->GetOwnNode(document->GetId()).Find("albedo.color");
		ASSERT_TRUE(color.IsSequence());
		EXPECT_EQ(color.GetValue(1u).GetText(), FStringView("0.45"));
		FString error;
		EXPECT_FALSE(fixture.Save(*document, error));
		EXPECT_EQ(fixture.Tree.Read(LegacyMaterialPath), stored) << "its stored bytes, mark and encoding included";
	}
	EXPECT_EQ(fixture.Writes, 0u);
}

TEST(DataDocumentTest, AMaterialDocumentEditsAndSavesItsCanonicalBytesAndNeverItsMeta)
{
	FRT_TEST_MEMORY_POOL();
	SFixture fixture("Документ - матеріал");
	fixture.Tree.Write(MaterialPath, MaterialText);
	const FString metaPath = FString::Format("{}.meta", MaterialPath);
	fixture.Tree.Write(metaPath, test::meta::MakeMetaText(Guid(MaterialGuid)));
	const FString meta = fixture.Tree.Read(metaPath);
	SDiagnostic problem;
	std::unique_ptr<CDataDocument> document =
		CDataDocument::Open(&fixture.Host, SAssetId { Guid(MaterialGuid), 0u }, MaterialPath, &problem);
	ASSERT_NE(document, nullptr) << problem.Message.CStr();
	EXPECT_EQ(document->GetType(), reflect::core_types::Get().Material);
	EXPECT_FALSE(document->IsReadOnly()) << document->GetReadOnlyReason().CStr();
	FString error;
	ASSERT_TRUE(document->Execute(
		SAssetCommand { document->GetId(), Edit(reflect::EReflectedEditOp::Set, "roughness", "0.25") }, &error))
		<< error.CStr();
	ASSERT_TRUE(document->Execute(
		SAssetCommand { document->GetId(), Edit(reflect::EReflectedEditOp::Set, "metallic", "1") }, &error))
		<< error.CStr();
	EXPECT_TRUE(document->IsDirty());
	EXPECT_EQ(EffectiveText(*document, document->GetId(), "roughness"), FString("0.25"));
	ASSERT_TRUE(fixture.Save(*document, error)) << error.CStr();
	const FString saved = fixture.Tree.Read(MaterialPath);
	EXPECT_EQ(saved, Emitted(*document));
	EXPECT_NE(saved.View().Find("roughness: 0.25"), FStringView::NotFound) << saved.CStr();
	EXPECT_NE(saved.View().Find("metallic: 1"), FStringView::NotFound) << saved.CStr();
	EXPECT_TRUE(saved.StartsWith("$type: frt.Material\n$version: 4\n")) << saved.CStr();
	EXPECT_EQ(fixture.Tree.Read(metaPath), meta) << "the meta is never written";
	EXPECT_FALSE(document->IsDirty());
	EXPECT_EQ(fixture.Writes, 1u);
	reflect::CDataTree reread = Yaml(saved);
	FString again;
	ASSERT_TRUE(reflect::EmitDocument(reread, document->GetType(), again));
	EXPECT_EQ(again, saved) << "canonical";
}
