// The Document importer (design §5.5, §6.2; M5 decisions 3, 4, 27; piece H5): a `.frt` file is routed by its header
// alone - its asset type, reflected type and row type, the Types filter and the TYPE001 verdicts - before any YAML parse,
// so a Types-excluded document is registered without being parsed at all ("routing reads only the first key", a
// verification item, in Debug, Development and Release: the types come from CScopedTestTypes); a header the scanner
// cannot read whole falls back to the full parse; the binary tree cache saves the parse of a document it has seen; an
// unregistered type gets the schema-free scan; upgraders run first (TYPE005 for a newer document, the redirect bit for a
// former type name). From M7 (decisions 14, 21, 22) a frt.Material document routes to the material asset type, its root
// `base:` is one Build | Declared edge (TYPE003 on any other type), and the importer names each routed asset type's builder.
#include <gtest/gtest.h>

#include <filesystem>

#include "Assets/Documents/DocumentTestTypes.h"
#include "Assets/Importers/ImporterTestUtils.h"
#include "Reflect/ScopedTestTypes.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetId.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Assets/Pipeline/Importers/DocumentImporter.h"
#include "Assets/Pipeline/TreeCache.h"
#include "Assets/Registry/RegistryDelta.h"
#include "Reflect/DataTree.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::documents;
using frt::test::importers::CImporterTree;
using frt::test::importers::MakeSettings;


namespace documenttest
{
// A data asset renamed from DocTest.Gadget (its documents keep the old $type).
struct SGizmo
{
	int32 Charges = 3;
};
}


FRT_DECLARE_TYPE(documenttest::SGizmo, "DocTest.Gizmo");
FRT_REFLECT_STRUCT(documenttest::SGizmo, meta::DataAsset, meta::FormerTypeNames("DocTest.Gadget"))
	FRT_FIELD(Charges)
FRT_REFLECT_END()


namespace documenttest
{
// A row type renamed from DocTest.Magazine (its tables keep the old $rowType).
struct SClip
{
	int32 Rounds = 30;
};
}


FRT_DECLARE_TYPE(documenttest::SClip, "DocTest.Clip");
FRT_REFLECT_STRUCT(documenttest::SClip, meta::TableRow, meta::FormerTypeNames("DocTest.Magazine"))
	FRT_FIELD(Rounds)
FRT_REFLECT_END()


namespace
{
class CDocumentTypes
{
public:
	test::CScopedTestTypes Types {
		test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<SWeaponData>(), test::TypeDescOf<SLoadout>(),
		test::TypeDescOf<documenttest::SGizmo>()
	};
	reflect::TypeId Weapon = test::CScopedTestTypes::Find<SWeaponData>();
	reflect::TypeId Ammo = test::CScopedTestTypes::Find<SAmmoRow>();
	reflect::TypeId Loadout = test::CScopedTestTypes::Find<SLoadout>();
	reflect::TypeId Gizmo = test::CScopedTestTypes::Find<documenttest::SGizmo>();
};


// The Types filter: everything but Excluded.
struct SExclude
{
	reflect::TypeId Excluded = reflect::InvalidTypeId;

	static bool IsIncluded (const void* User, reflect::TypeId Type)
	{
		return static_cast<const SExclude*>(User)->Excluded != Type;
	}
};


// Analyze of /Project/<Relative> by the Document importer, with Context.
SAnalyzeResult AnalyzeDocument (
	const CImporterTree& Tree,
	FStringView Relative,
	const SAnalyzeContext* Context = nullptr)
{
	SAnalyzeResult result;
	const CMountTable mounts = Tree.Resolve();
	std::optional<SAnalyzeInput> input =
		SAnalyzeInput::FromMount(*mounts.Find("Project"), CImporterTree::MountPath(Relative).View());
	EXPECT_TRUE(input.has_value());
	if (!input.has_value())
	{
		return result;
	}
	input->Context = Context;
	(void)AnalyzeFile(*input, MakeSettings(FindImporter("Document")), result);
	return result;
}

std::vector<const SDiagnostic*> WithCode (const SAnalyzeResult& Result, uint32 Code)
{
	std::vector<const SDiagnostic*> found;
	for (const SDiagnostic& diagnostic : Result.Diagnostics)
	{
		if (diagnostic.Code == Code)
		{
			found.push_back(&diagnostic);
		}
	}
	return found;
}

FString DescribeDiagnostics (const SAnalyzeResult& Result)
{
	FString text;
	for (const SDiagnostic& diagnostic : Result.Diagnostics)
	{
		text.AppendFormat(
			"[{:08x} {} {}:{}] {}\n", diagnostic.Code, diagnostic.FieldPath, diagnostic.Line, diagnostic.Column,
			diagnostic.Message);
	}
	return text;
}

std::optional<int64> IntTag (const std::vector<STagDecl>& Tags, FStringView Key)
{
	for (const STagDecl& tag : Tags)
	{
		if (tag.Key == Key)
		{
			return tag.Value.AsInt64();
		}
	}
	return std::nullopt;
}

constexpr FStringLiteral RifleDocument =
	"$type: DocTest.Weapon\n"
	"DisplayName: Rifle\n"
	"Damage: 31\n";

constexpr FStringLiteral AmmoTable =
	"$type: frt.DataTable\n"
	"$rowType: DocTest.AmmoRow\n"
	"Rows:\n"
	"  Rifle556: { Damage: 10, Caliber: \"5.56\" }\n"
	"  Pistol9: { Caliber: 9mm }\n";
}


TEST(DocumentImporterTest, ADataAssetAndATableAreRoutedToTheirTypesAndArePrimaryByTheirStem)
{
	const CDocumentTypes types;
	ASSERT_TRUE(types.Types.IsRegistered());
	const CImporterTree tree("Документи");
	tree.Write("Weapons/Rifle.frt", RifleDocument);
	tree.Write("Data/Ammo.frt", AmmoTable);
	EXPECT_EQ(FindImporterForFile("Rifle.frt"), FindImporter("Document"));

	const SAnalyzeResult rifle = tree.Analyze("Weapons/Rifle.frt");
	EXPECT_EQ(rifle.Status, EImportStatus::Analyzed) << DescribeDiagnostics(rifle).CStr();
	EXPECT_EQ(rifle.Type, types.Weapon);
	EXPECT_EQ(rifle.AssetType, EAssetTypeIndex::DataAsset);
	EXPECT_TRUE(HasAnyFlags(rifle.Flags, ERecordFlags::Primary));
	EXPECT_EQ(rifle.PrimaryName, "Rifle");
	EXPECT_EQ(IntTag(rifle.Tags, "Damage"), 31);
	EXPECT_TRUE(rifle.ContentHash.has_value()) << "read and hashed in one pass";
	EXPECT_TRUE(rifle.Diagnostics.empty()) << DescribeDiagnostics(rifle).CStr();

	const SAnalyzeResult ammo = tree.Analyze("Data/Ammo.frt");
	EXPECT_EQ(ammo.Status, EImportStatus::Analyzed) << DescribeDiagnostics(ammo).CStr();
	EXPECT_EQ(ammo.Type, reflect::core_types::Get().DataTable);
	EXPECT_EQ(ammo.AssetType, EAssetTypeIndex::DataTable);
	EXPECT_TRUE(HasAnyFlags(ammo.Flags, ERecordFlags::Primary)) << "tables are primary with alias DataTable";
	EXPECT_EQ(ammo.PrimaryName, "Ammo");
	ASSERT_EQ(ammo.SubEntries.size(), 2u);
	EXPECT_EQ(ammo.SubEntries[0].Type, types.Ammo);
}

TEST(DocumentImporterTest, RoutingReadsOnlyTheFirstKeySoATypesExcludedDocumentIsNeverParsed)
{
	const CDocumentTypes types;
	const CImporterTree tree("Лише заголовок");
	// After its first line the file is no YAML at all: only the header scanner can read it.
	tree.Write("Weapons/Broken.frt", "$type: DocTest.Weapon\nDamage: [ 1, 2\n}}} not: yaml: at: all\n");
	const SExclude exclude { types.Weapon };
	SAnalyzeContext context;
	context.FilterUser = &exclude;
	context.IsTypeIncluded = &SExclude::IsIncluded;

	const uint64 before = reflect::GetYamlParseCount();
	const SAnalyzeResult excluded = AnalyzeDocument(tree, "Weapons/Broken.frt", &context);
	EXPECT_EQ(reflect::GetYamlParseCount(), before) << "a Types-excluded document is not parsed";
	EXPECT_EQ(excluded.Status, EImportStatus::Analyzed);
	EXPECT_EQ(excluded.Type, types.Weapon) << "the header decided the type";
	EXPECT_EQ(excluded.AssetType, EAssetTypeIndex::DataAsset);
	EXPECT_TRUE(HasAnyFlags(excluded.Flags, ERecordFlags::Primary))
		<< "primary from the route alone, as an excluded CSV table is";
	EXPECT_EQ(excluded.PrimaryName, "Broken");
	EXPECT_TRUE(excluded.Diagnostics.empty()) << DescribeDiagnostics(excluded).CStr();
	EXPECT_TRUE(excluded.ContentHash.has_value()) << "hashing still reads the whole file";

	// Included, the same file is parsed (once) and its body fails; the record keeps the header's type.
	const SAnalyzeResult included = AnalyzeDocument(tree, "Weapons/Broken.frt");
	EXPECT_EQ(reflect::GetYamlParseCount(), before + 1u);
	EXPECT_EQ(included.Status, EImportStatus::AnalyzeFailed);
	EXPECT_TRUE(HasAnyFlags(included.Flags, ERecordFlags::Primary))
		<< "a body that does not parse keeps the record's primary name";
	EXPECT_EQ(included.PrimaryName, "Broken");
	EXPECT_EQ(included.Type, types.Weapon);

	// The header's TYPE001 verdict stands whatever the body holds.
	tree.Write("Weapons/Nested.frt", "$type: DocTest.Stats\nDamage: [ 1, 2\n}}} not: yaml\n");
	const SAnalyzeResult nested = AnalyzeDocument(tree, "Weapons/Nested.frt");
	ASSERT_EQ(WithCode(nested, Type001).size(), 1u) << DescribeDiagnostics(nested).CStr();
	EXPECT_TRUE(WithCode(nested, Type001)[0]->Message.View().Contains("not a data asset"));
	EXPECT_EQ(WithCode(nested, Type001)[0]->FieldPath, "$type");
	EXPECT_EQ(nested.Type, reflect::core_types::Get().Unknown);
}

// Each of the two sides may be fine YAML, so what the parser says about the file helps nobody. A line that only looks like a
// marker is the parser's matter. (Fails when the parser's words are passed on: "illegal map value".)
TEST(DocumentImporterTest, ADocumentInTheMiddleOfAMergeSaysSoAndNotWhatTheParserMakesOfIt)
{
	const CDocumentTypes types;
	const CImporterTree tree("Злиття");
	tree.Write(
		"Weapons/Лук.frt", "$type: DocTest.Weapon\n<<<<<<< HEAD\nDamage: 3\n=======\nDamage: 4\n>>>>>>> гілка\n");
	const SAnalyzeResult merged = AnalyzeDocument(tree, "Weapons/Лук.frt");
	EXPECT_EQ(merged.Status, EImportStatus::AnalyzeFailed);
	ASSERT_EQ(merged.Diagnostics.size(), 1u) << DescribeDiagnostics(merged).CStr();
	EXPECT_EQ(merged.Diagnostics[0].Message, "has merge conflicts (line 2)");
	EXPECT_EQ(merged.Diagnostics[0].Line, 2u);

	tree.Write("Weapons/Меч.frt", "$type: DocTest.Weapon\nNote: \"\n  <<<<<<< HEAD\"\nDamage: [ 1, 2\n");
	const SAnalyzeResult broken = AnalyzeDocument(tree, "Weapons/Меч.frt");
	ASSERT_EQ(broken.Diagnostics.size(), 1u) << DescribeDiagnostics(broken).CStr();
	EXPECT_TRUE(broken.Diagnostics[0].Message.StartsWith("not a YAML document: "))
		<< broken.Diagnostics[0].Message.CStr();
}

TEST(DocumentImporterTest, TypesThatAreNoDocumentTypeAreType001AndGetTheSchemaFreeScan)
{
	const CDocumentTypes types;
	const CImporterTree tree("Невідомі типи");
	tree.Write("A/Unknown.frt", "$type: Nope.Missing\nIcon: { $asset: 0a1b2c3d4e5f40718293a4b5c6d7e8f9 }\n");
	tree.Write("A/Row.frt", "$type: DocTest.AmmoRow\nDamage: 3\n");
	tree.Write("A/Material.frt", "$type: frt.Material\n");
	tree.Write("A/Table.frt", "$type: frt.DataTable\n$rowType: Nope.Row\nRows:\n  A: { X: 1 }\n  B: {}\n  9bad: {}\n");
	tree.Write("A/NoType.frt", "Damage: 3\n");
	tree.Write("A/NoRowType.frt", "$type: frt.DataTable\nRows:\n  A: {}\n");
	tree.Write("A/WrongRow.frt", "$type: frt.DataTable\n$rowType: DocTest.Weapon\nRows:\n  A: {}\n");

	const SAnalyzeResult unknown = AnalyzeDocument(tree, "A/Unknown.frt");
	EXPECT_EQ(unknown.Status, EImportStatus::Analyzed);
	ASSERT_EQ(WithCode(unknown, Type001).size(), 1u) << DescribeDiagnostics(unknown).CStr();
	EXPECT_TRUE(WithCode(unknown, Type001)[0]->Message.View().Contains("Nope.Missing"));
	EXPECT_EQ(unknown.Type, reflect::core_types::Get().Unknown);
	EXPECT_TRUE(HasAnyFlags(unknown.Flags, ERecordFlags::Schemaless));
	EXPECT_TRUE(HasAnyFlags(unknown.Flags, ERecordFlags::StaleTags)) << "a module that registers the name may route it";
	ASSERT_EQ(unknown.Edges.size(), 1u);
	EXPECT_TRUE(HasAnyFlags(unknown.Edges[0].Flags, EDepFlags::Schemaless));

	const SAnalyzeResult row = AnalyzeDocument(tree, "A/Row.frt");
	ASSERT_EQ(WithCode(row, Type001).size(), 1u) << DescribeDiagnostics(row).CStr();
	EXPECT_TRUE(WithCode(row, Type001)[0]->Message.View().Contains("row type"));
	EXPECT_FALSE(HasAnyFlags(row.Flags, ERecordFlags::StaleTags)) << "a wrong role stays wrong";

	// frt.Material is a document type from M7 (decision 22: its asset type names it as DocumentType), so it routes there
	// with no TYPE001 (the material cases are the last two tests).
	const SAnalyzeResult material = AnalyzeDocument(tree, "A/Material.frt");
	EXPECT_TRUE(WithCode(material, Type001).empty()) << DescribeDiagnostics(material).CStr();
	EXPECT_EQ(material.AssetType, EAssetTypeIndex::Material);
	EXPECT_EQ(material.Type, reflect::core_types::Get().Material);

	const SAnalyzeResult table = AnalyzeDocument(tree, "A/Table.frt");
	ASSERT_EQ(WithCode(table, Type001).size(), 1u) << DescribeDiagnostics(table).CStr();
	EXPECT_EQ(WithCode(table, Type001)[0]->FieldPath, "$rowType");
	EXPECT_EQ(table.Type, reflect::core_types::Get().DataTable) << "still a table";
	EXPECT_EQ(table.AssetType, EAssetTypeIndex::DataTable);
	ASSERT_EQ(table.SubEntries.size(), 2u) << "generic rows";
	ASSERT_EQ(WithCode(table, Row001).size(), 1u) << "the schema-free scan's row problems are ROW001 too";
	EXPECT_EQ(WithCode(table, Row001)[0]->FieldPath, "Rows.9bad");
	EXPECT_EQ(table.SubEntries[0].Type, reflect::core_types::Get().Unknown);
	EXPECT_TRUE(HasAnyFlags(table.SubEntries[0].Flags, ERecordFlags::Schemaless));
	EXPECT_TRUE(HasAnyFlags(table.Flags, ERecordFlags::StaleTags))
		<< "a module that registers the row type may route it";

	// A table with no $rowType, or one that names a type of another role, stays wrong whatever module loads: TYPE001, never
	// waiting for types (StaleTags would make validate drop the error without the module, and rescan the file every time).
	for (const FStringView path : { FStringView("A/NoRowType.frt"), FStringView("A/WrongRow.frt") })
	{
		const SAnalyzeResult wrong = AnalyzeDocument(tree, path);
		ASSERT_EQ(WithCode(wrong, Type001).size(), 1u) << FString(path).CStr() << DescribeDiagnostics(wrong).CStr();
		EXPECT_EQ(WithCode(wrong, Type001)[0]->FieldPath, "$rowType") << FString(path).CStr();
		EXPECT_TRUE(HasAnyFlags(wrong.Flags, ERecordFlags::Schemaless)) << FString(path).CStr();
		EXPECT_FALSE(HasAnyFlags(wrong.Flags, ERecordFlags::StaleTags)) << FString(path).CStr();
	}

	const SAnalyzeResult untyped = AnalyzeDocument(tree, "A/NoType.frt");
	ASSERT_EQ(WithCode(untyped, Type001).size(), 1u) << DescribeDiagnostics(untyped).CStr();
	EXPECT_TRUE(WithCode(untyped, Type001)[0]->Message.View().Contains("no $type"));
}

TEST(DocumentImporterTest, AHeaderTheScannerCannotReadWholeRoutesFromTheFullParse)
{
	const CDocumentTypes types;
	const CImporterTree tree("Повний розбір");
	tree.Write("Weapons/Late.frt", "# a hand-written file\nDisplayName: Late\nDamage: 12\n$type: DocTest.Weapon\n");
	tree.Write("Weapons/Quoted.frt", "\"$type\": 'DocTest.Weapon'\nDisplayName: Quoted\n");
	const uint64 before = reflect::GetYamlParseCount();
	const SAnalyzeResult late = AnalyzeDocument(tree, "Weapons/Late.frt");
	EXPECT_EQ(late.Status, EImportStatus::Analyzed);
	EXPECT_EQ(late.Type, types.Weapon);
	EXPECT_EQ(IntTag(late.Tags, "Damage"), 12);
	ASSERT_EQ(WithCode(late, Type004).size(), 1u) << DescribeDiagnostics(late).CStr();
	const SAnalyzeResult quoted = AnalyzeDocument(tree, "Weapons/Quoted.frt");
	EXPECT_EQ(quoted.Type, types.Weapon);
	EXPECT_TRUE(quoted.Diagnostics.empty()) << DescribeDiagnostics(quoted).CStr();
	EXPECT_EQ(reflect::GetYamlParseCount(), before + 2u);
}

// The header ends at the first field, so a $rowType written after one is the full parse's to find: never TYPE001.
TEST(DocumentImporterTest, ARowTypeWrittenAfterAFieldIsFoundByTheFullParseBeforeType001)
{
	const CDocumentTypes types;
	const CImporterTree tree("Пізній тип рядка");
	tree.Write(
		"Data/LateRow.frt", "$type: frt.DataTable\nRows:\n  A: { Damage: 1 }\n  B: {}\n$rowType: DocTest.AmmoRow\n");
	tree.Write("Data/NoRow.frt", "$type: frt.DataTable\nRows:\n  A: { Damage: 1 }\n");
	const SAnalyzeResult late = AnalyzeDocument(tree, "Data/LateRow.frt");
	EXPECT_TRUE(WithCode(late, Type001).empty()) << DescribeDiagnostics(late).CStr();
	EXPECT_FALSE(HasAnyFlags(late.Flags, ERecordFlags::Schemaless));
	ASSERT_EQ(late.SubEntries.size(), 2u);
	EXPECT_EQ(late.SubEntries[0].Type, types.Ammo) << "typed rows";
	EXPECT_EQ(IntTag(late.SubEntries[0].Tags, "Damage"), 1);
	EXPECT_EQ(IntTag(late.SubEntries[1].Tags, "Damage"), 5) << "the row type's default";

	const SAnalyzeResult missing = AnalyzeDocument(tree, "Data/NoRow.frt");
	ASSERT_EQ(WithCode(missing, Type001).size(), 1u) << DescribeDiagnostics(missing).CStr();
	EXPECT_EQ(WithCode(missing, Type001)[0]->FieldPath, "$rowType");
	EXPECT_TRUE(HasAnyFlags(missing.Flags, ERecordFlags::Schemaless));
}

TEST(DocumentImporterTest, ANewerDocumentIsType005AndAFormerTypeNameRoutesThroughItsRedirect)
{
	const CDocumentTypes types;
	const CImporterTree tree("Версії");
	tree.Write(
		"Weapons/Future.frt", "$type: DocTest.Weapon\n$version: 3\nDisplayName: Future\nDamage: 40\nLaser: true\n");
	tree.Write("Gadgets/Old.frt", "$type: DocTest.Gadget\nCharges: 9\n");

	const SAnalyzeResult future = AnalyzeDocument(tree, "Weapons/Future.frt");
	EXPECT_EQ(future.Status, EImportStatus::Analyzed);
	ASSERT_EQ(WithCode(future, Type005).size(), 1u) << DescribeDiagnostics(future).CStr();
	EXPECT_EQ(WithCode(future, Type005)[0]->Severity, ESeverity::Warning);
	EXPECT_EQ(WithCode(future, Type005)[0]->Subject, "/Project/Weapons/Future.frt");
	EXPECT_EQ(IntTag(future.Tags, "Damage"), 40) << "the fields that match are gathered";
	EXPECT_EQ(WithCode(future, Type003).size(), 1u);

	const SAnalyzeResult old = AnalyzeDocument(tree, "Gadgets/Old.frt");
	EXPECT_EQ(old.Type, types.Gizmo);
	EXPECT_EQ(IntTag(old.Tags, "Charges"), 9);
	EXPECT_TRUE(old.bThroughRedirect);
	SRegistryDelta delta;
	AppendRecordUpsert(old, MakeSettings(FindImporter("Document")), "/Project/Gadgets/Old.frt", delta);
	ASSERT_EQ(delta.RecordUpserts.size(), 1u);
	EXPECT_TRUE(HasAnyFlags(delta.RecordUpserts[0].Flags, ERecordFlags::LoadedThroughRedirect));
}

TEST(DocumentImporterTest, ATableReadThroughARenamedRowTypeIsLoadedThroughRedirectOnItsRecordAlone)
{
	// A $rowType that is a FormerTypeName routes the table through the redirect: its record is LoadedThroughRedirect, its
	// rows are not. A snapshot or journal decode in a process that renamed the row type flags the same entries
	// (RegistryTypeTablesTest's AnEntryWhoseTypeWasRenamedDecodesLoadedThroughRedirectFromTheSnapshotAndTheJournal).
	const test::CScopedTestTypes types { test::TypeDescOf<documenttest::SClip>() };
	ASSERT_TRUE(types.IsRegistered());
	const reflect::TypeId clip = test::CScopedTestTypes::Find<documenttest::SClip>();
	const CImporterTree tree("Перейменований рядок");
	tree.Write(
		"Data/Clips.frt", "$type: frt.DataTable\n$rowType: DocTest.Magazine\nRows:\n  A: { Rounds: 10 }\n  B: {}\n");

	const SAnalyzeResult table = AnalyzeDocument(tree, "Data/Clips.frt");
	EXPECT_EQ(table.Status, EImportStatus::Analyzed) << DescribeDiagnostics(table).CStr();
	EXPECT_TRUE(table.bThroughRedirect);
	SRegistryDelta delta;
	AppendRecordUpsert(table, MakeSettings(FindImporter("Document")), "/Project/Data/Clips.frt", delta);
	ASSERT_EQ(delta.RecordUpserts.size(), 1u);
	EXPECT_TRUE(HasAnyFlags(delta.RecordUpserts[0].Flags, ERecordFlags::LoadedThroughRedirect));
	ASSERT_EQ(delta.RecordUpserts[0].SubEntries.size(), 2u);
	for (const SSubEntryDecl& row : delta.RecordUpserts[0].SubEntries)
	{
		EXPECT_EQ(row.Type, clip) << row.Label.CStr();
		EXPECT_FALSE(HasAnyFlags(row.Flags, ERecordFlags::LoadedThroughRedirect)) << row.Label.CStr();
	}
}

TEST(DocumentImporterTest, TheTreeCacheServesTheSecondAnalyzeOfADocumentWithoutAParse)
{
	const CDocumentTypes types;
	const CImporterTree tree("Кеш дерев");
	tree.Write("Data/Ammo.frt", AmmoTable);
	CDerivedDataCache ddc;
	FString error;
	ASSERT_TRUE(ddc.Open(tree.Tree / "ДДК", &error)) << error.CStr();
	CTreeCache cache(&ddc);
	SDocumentTimings timings;
	SAnalyzeContext context;
	context.TreeCache = &cache;
	context.Timings = &timings;

	const uint64 before = reflect::GetYamlParseCount();
	const SAnalyzeResult first = AnalyzeDocument(tree, "Data/Ammo.frt", &context);
	const SAnalyzeResult second = AnalyzeDocument(tree, "Data/Ammo.frt", &context);
	EXPECT_EQ(reflect::GetYamlParseCount(), before + 1u);
	EXPECT_EQ(cache.GetCounters().Puts, 1u);
	EXPECT_EQ(cache.GetCounters().Hits, 1u);
	EXPECT_EQ(timings.Analyzed, 2u);
	EXPECT_EQ(timings.Parsed, 1u);
	EXPECT_EQ(timings.CacheHits, 1u);
	ASSERT_EQ(second.SubEntries.size(), first.SubEntries.size());
	for (size_t i = 0u; i < first.SubEntries.size(); ++i)
	{
		EXPECT_EQ(second.SubEntries[i].Label, first.SubEntries[i].Label);
		EXPECT_EQ(second.SubEntries[i].SubId, first.SubEntries[i].SubId);
		ASSERT_EQ(second.SubEntries[i].Tags.size(), first.SubEntries[i].Tags.size());
		for (size_t t = 0u; t < first.SubEntries[i].Tags.size(); ++t)
		{
			EXPECT_EQ(second.SubEntries[i].Tags[t].Key, first.SubEntries[i].Tags[t].Key);
			EXPECT_EQ(second.SubEntries[i].Tags[t].Value, first.SubEntries[i].Tags[t].Value);
		}
	}
}

TEST(DocumentImporterTest, ADocumentWhoseComputedTagsWaitKeepsItsTreeForTheMainThreadStep)
{
	const CDocumentTypes types;
	const CImporterTree tree("Відкладені");
	tree.Write("Loadouts/Basic.frt", "$type: DocTest.Loadout\nSlots: [ 1, 2 ]\n");
	const SAnalyzeResult result = AnalyzeDocument(tree, "Loadouts/Basic.frt");
	EXPECT_EQ(result.Status, EImportStatus::Analyzed) << DescribeDiagnostics(result).CStr();
	EXPECT_TRUE(result.bComputedTagsDeferred);
	ASSERT_NE(result.DeferredTree, nullptr);
	EXPECT_EQ(result.DeferredTree->GetRoot().FindChild("Slots").GetCount(), 2u);
	EXPECT_EQ(result.DeferredRowType, reflect::InvalidTypeId);
	SRegistryDelta delta;
	AppendRecordUpsert(result, MakeSettings(FindImporter("Document")), "/Project/Loadouts/Basic.frt", delta);
	EXPECT_TRUE(HasAnyFlags(delta.RecordUpserts[0].Flags, ERecordFlags::TagsPending));
}

// M7 decisions 21 and 22: a frt.Material document routes to the material asset type (no TYPE001); it is gathered as any
// document - its fields are tags, its texture references Soft edges - and the Document importer names the routed asset
// type's DocumentBuilder for it: Material, as DataAsset for a data asset and DataTable for a table; a document no asset
// type took has no build.
TEST(DocumentImporterTest, AMaterialDocumentRoutesToFrtMaterialAndTheDocumentImporterNamesTheMaterialBuilder)
{
	const CDocumentTypes types;
	const CImporterTree tree("Матеріали");
	tree.Write(
		"Models/Duck/Duck_mat0.frt",
		"$type: frt.Material\n"
		"$version: 4\n"
		"albedo:\n"
		"  texture: { $asset: 66d6cc786ffc48999852aeab007e9eee, path: /Project/Models/Duck/DuckCM.png }\n"
		"roughness: 0.9\n");
	tree.Write("Weapons/Rifle.frt", RifleDocument);
	tree.Write("Data/Ammo.frt", AmmoTable);
	tree.Write("A/Unknown.frt", "$type: Nope.Missing\n");

	const SAnalyzeResult material = AnalyzeDocument(tree, "Models/Duck/Duck_mat0.frt");
	ASSERT_EQ(material.Status, EImportStatus::Analyzed) << DescribeDiagnostics(material).CStr();
	EXPECT_TRUE(material.Diagnostics.empty()) << DescribeDiagnostics(material).CStr();
	EXPECT_EQ(material.Type, reflect::core_types::Get().Material);
	EXPECT_EQ(material.AssetType, EAssetTypeIndex::Material);
	EXPECT_FALSE(HasAnyFlags(material.Flags, ERecordFlags::Primary));
	ASSERT_EQ(material.Edges.size(), 1u);
	EXPECT_EQ(material.Edges[0].FieldPath, "albedo.texture");
	EXPECT_EQ(material.Edges[0].Target.Guid, *SGuid::Parse("66d6cc786ffc48999852aeab007e9eee"));
	EXPECT_FALSE(HasAnyFlags(material.Edges[0].Flags, EDepFlags::Hard)) << "a soft reference";
	EXPECT_FALSE(HasAnyFlags(material.Edges[0].Flags, EDepFlags::Build | EDepFlags::Path));
	bool bRoughness = false;
	for (const STagDecl& tag : material.Tags)
	{
		bRoughness = bRoughness
			|| (tag.Key == "roughness" && tag.Value.Type == ETagType::Double
				&& tag.Value.AsDouble() == static_cast<double>(0.9f));
	}
	EXPECT_TRUE(bRoughness);

	const SImporterDesc* const document = FindImporter("Document");
	ASSERT_NE(document, nullptr);
	const auto buildsOf = [&] (const SAnalyzeResult& Analysis)
	{
		std::vector<SBuildRequest> builds;
		GetImporterBuilds(*document, Analysis, builds);
		return builds;
	};
	const std::vector<SBuildRequest> materialBuilds = buildsOf(material);
	ASSERT_EQ(materialBuilds.size(), 1u);
	EXPECT_EQ(materialBuilds[0].Builder, FStringView("Material"));
	EXPECT_EQ(materialBuilds[0].SubId, 0u);
	const std::vector<SBuildRequest> rifleBuilds = buildsOf(AnalyzeDocument(tree, "Weapons/Rifle.frt"));
	ASSERT_EQ(rifleBuilds.size(), 1u);
	EXPECT_EQ(rifleBuilds[0].Builder, FStringView("DataAsset"));
	const std::vector<SBuildRequest> ammoBuilds = buildsOf(AnalyzeDocument(tree, "Data/Ammo.frt"));
	ASSERT_EQ(ammoBuilds.size(), 1u);
	EXPECT_EQ(ammoBuilds[0].Builder, FStringView("DataTable"));
	EXPECT_TRUE(buildsOf(AnalyzeDocument(tree, "A/Unknown.frt")).empty()) << "TYPE001's document builds nothing";
}

// M7 decisions 13 and 14: a material's root `base:` is gathering's one Build | Declared edge (field path `base`, no Path
// flag), and Analyze declares nothing else; a root `base:` on a data asset stays an unknown key (TYPE003, no edge) until
// data-asset inheritance.
TEST(DocumentImporterTest, AMaterialsBaseIsOneBuildDeclaredEdgeAndOnADataAssetItIsStillType003)
{
	const CDocumentTypes types;
	const CImporterTree tree("Основа");
	tree.Write(
		"M/Child.frt",
		"$type: frt.Material\n"
		"$version: 4\n"
		"base: { $asset: 0a1b2c3d4e5f40718293a4b5c6d7e8f9, path: /Project/M/Base.frt }\n"
		"roughness: 0.5\n");
	tree.Write(
		"W/Rifle.frt",
		"$type: DocTest.Weapon\n"
		"base: { $asset: 0a1b2c3d4e5f40718293a4b5c6d7e8f9, path: /Project/W/Base.frt }\n"
		"Damage: 3\n");

	const SAnalyzeResult child = AnalyzeDocument(tree, "M/Child.frt");
	ASSERT_EQ(child.Status, EImportStatus::Analyzed) << DescribeDiagnostics(child).CStr();
	EXPECT_TRUE(WithCode(child, Type001).empty()) << DescribeDiagnostics(child).CStr();
	EXPECT_TRUE(WithCode(child, Type003).empty()) << DescribeDiagnostics(child).CStr();
	ASSERT_EQ(child.Edges.size(), 1u);
	EXPECT_EQ(child.Edges[0].Flags, EDepFlags::Build | EDepFlags::Declared);
	EXPECT_EQ(child.Edges[0].FieldPath, "base");
	EXPECT_EQ(child.Edges[0].Target.Guid, *SGuid::Parse("0a1b2c3d4e5f40718293a4b5c6d7e8f9"));
	EXPECT_EQ(child.Edges[0].TargetPath, "/Project/M/Base.frt");

	const SAnalyzeResult rifle = AnalyzeDocument(tree, "W/Rifle.frt");
	ASSERT_EQ(rifle.Status, EImportStatus::Analyzed) << DescribeDiagnostics(rifle).CStr();
	ASSERT_EQ(WithCode(rifle, Type003).size(), 1u) << DescribeDiagnostics(rifle).CStr();
	EXPECT_EQ(WithCode(rifle, Type003)[0]->FieldPath, "base");
	EXPECT_EQ(WithCode(rifle, Type003)[0]->Line, 2u);
	EXPECT_TRUE(rifle.Edges.empty()) << "no inheritance edge on a data asset";
	EXPECT_EQ(IntTag(rifle.Tags, "Damage"), 3);
}
