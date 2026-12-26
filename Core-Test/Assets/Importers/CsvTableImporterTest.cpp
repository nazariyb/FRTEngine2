// DataTable.Csv and the reflected importer settings (design §3.6, §7.5, §10.2; M5 decisions 7, 8, 21; piece J5):
// - the importers' settings are reflected ImporterSettings types: Texture's and Model.Gltf's read as M3's tables did (names,
//   kinds, defaults, enum entries), but for the Analyze flag, which every Texture field has since M8 and every Model.Gltf
//   field since M9a (decision 11): synthetic metas with Settings in an undeclared order and with non-canonical spellings
//   resolve as their canonical spellings do, to the hashes and stamps pinned below; frt.CsvTableSettings' four fields are
//   Analyze-relevant, and a Type or Label rule still cannot set one (nor, since M9a, a Model.Gltf setting);
// - a CSV is read by the one codec, its columns mapped to the row type's fields by serialized name (dotted columns into
//   nested structs; DATA006 for a column a cell cannot hold, TYPE003 for one that names no field, each once), and gathered
//   by the one GatherFromTree, so a CSV and an equal `.frt` table give the same rows, ids, tags and edges;
//   a second column of a field already mapped (another spelling) is TYPE003, and both spellings of a struct meet in one;
// - every §3.6 format problem reaches the record as DATA008 (ROW001 for keys) with Subject and File, a UTF-16 file
//   included; a setting the codec cannot read with is reported at the setting (Settings.<field>), in the file that sets
//   it (the meta at the key's line, or the resolver's provenance), the CSV named only when a rule or the default does;
// - a String setting's empty default can be written in a rule and in a meta; a settings default is written as the rules
//   engine normalises the same value (a float by its own shortest spelling; UInt64 is no setting kind);
// - the RowType setting routes the table (TYPE001 otherwise, rows gathered schema-free), a row renamed in the meta keeps
//   its id, the table is primary under its first-dot stem;
// - in the registry, a meta edit of RowType or KeyColumn re-analyzes exactly that CSV, a folder rule that changes one CSV's
//   Delimiter re-analyzes only that file, and a Texture settings edit still analyzes nothing; a CSV whose RowType no
//   module has registered yet waits (Schemaless | StaleTags) and is analyzed again when a module load registers it.
#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <optional>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Documents/DocumentTestTypes.h"
#include "Assets/Importers/ImporterTestUtils.h"
#include "Assets/Registry/RegistryTestFixture.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Reflect/ScopedTestTypes.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetId.h"
#include "Assets/AssetRegistry.h"
#include "Assets/AssetRef.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Assets/Pipeline/Importers/CsvTableImporter.h"
#include "Assets/Pipeline/Rules.h"
#include "Assets/Registry/RegistryView.h"
#include "Containers/Array.h"
#include "Hash/StableHash.h"
#include "Jobs/WorkerPool.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;
using frt::test::importers::CImporterTree;


namespace csvtest
{
enum class EGrade : uint8
{
	Common,
	Rare,
	Epic
};


struct SRecoil
{
	float Pitch = 1.0f;
	float Yaw = 0.0f;
};


struct SPart
{
	FString Name;
	int32 Weight = 1;
};


// A row type with a field of every kind a cell holds, a nested struct (dotted columns), and fields a cell cannot hold.
struct SGunRow
{
	int32 Damage = 5;
	double Spread = 0.5;
	bool Silenced = false;
	EGrade Grade = EGrade::Common;
	FString Caliber;
	SRecoil Recoil;
	std::optional<int32> Charges;
	assets::TSoftAssetRef<graphics::STexture> Icon;
	assets::TSoftRowRef<SGunRow> Next;
	TArray<int32> Slots;
	TArray<SPart> Parts;
};


// A row type renamed from CsvTest.OldAmmo: tables whose RowType still names the old name load through the redirect.
struct SNewAmmo
{
	int32 Rounds = 30;
};


// A row type no module has registered when the registry first scans its tables.
struct SLateAmmo
{
	int32 Rounds = 12;
};
}


FRT_DECLARE_ENUM_REFLECTION(
	csvtest::EGrade,
	FRT_ENUM_ENTRY(csvtest::EGrade, Common),
	FRT_ENUM_ENTRY(csvtest::EGrade, Rare),
	FRT_ENUM_ENTRY(csvtest::EGrade, Epic));
FRT_DECLARE_TYPE(csvtest::EGrade, "CsvTest.Grade");
FRT_DECLARE_TYPE(csvtest::SRecoil, "CsvTest.Recoil");
FRT_DECLARE_TYPE(csvtest::SPart, "CsvTest.Part");
FRT_DECLARE_TYPE(csvtest::SGunRow, "CsvTest.GunRow");
FRT_DECLARE_TYPE(csvtest::SNewAmmo, "CsvTest.NewAmmo");
FRT_DECLARE_TYPE(csvtest::SLateAmmo, "CsvTest.LateAmmo");

FRT_REFLECT_STRUCT(csvtest::SRecoil)
	FRT_FIELD(Pitch)
	FRT_FIELD(Yaw)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(csvtest::SPart)
	FRT_FIELD(Name)
	FRT_FIELD(Weight)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(csvtest::SGunRow, meta::TableRow)
	FRT_FIELD(Damage, meta::FormerNames("Dmg"))
	FRT_FIELD(Spread)
	FRT_FIELD(Silenced)
	FRT_FIELD(Grade)
	FRT_FIELD(Caliber)
	FRT_FIELD(Recoil, meta::FormerNames("Kick"))
	FRT_FIELD(Charges)
	FRT_FIELD(Icon)
	FRT_FIELD(Next)
	FRT_FIELD(Slots)
	FRT_FIELD(Parts, meta::Keyed("Name"))
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(csvtest::SNewAmmo, meta::TableRow, meta::FormerTypeNames("CsvTest.OldAmmo"))
	FRT_FIELD(Rounds)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(csvtest::SLateAmmo, meta::TableRow)
	FRT_FIELD(Rounds)
FRT_REFLECT_END()


namespace
{
const SImporterDesc* CsvImporter ()
{
	return FindImporter("DataTable.Csv");
}

// The settings a file of Importer gets with no rule and no meta, with Overrides ("Field", "text") applied.
SEffectiveFileSettings MakeSettings (
	const SImporterDesc* Importer,
	std::initializer_list<std::pair<FStringView, FStringView>> Overrides = {})
{
	SEffectiveFileSettings settings = test::importers::MakeSettings(Importer);
	for (const auto& [field, text] : Overrides)
	{
		const int32 index = FindSettingsField(*settings.Settings.Table, field);
		EXPECT_GE(index, 0) << field.ToStdString();
		if (index >= 0)
		{
			settings.Settings.Values[static_cast<uint32>(index)].Text = FString(text);
		}
	}
	return settings;
}

// Analyze of /Project/<Relative> in Tree by Importer with Settings.
SAnalyzeResult AnalyzeWith (const CImporterTree& Tree, FStringView Relative, const SEffectiveFileSettings& Settings)
{
	SAnalyzeResult result;
	const CMountTable mounts = Tree.Resolve();
	const std::optional<SAnalyzeInput> input =
		SAnalyzeInput::FromMount(*mounts.Find("Project"), CImporterTree::MountPath(Relative).View());
	EXPECT_TRUE(input.has_value());
	if (input.has_value())
	{
		(void)AnalyzeFile(*input, Settings, result);
	}
	return result;
}

SAnalyzeResult AnalyzeCsv (
	const CImporterTree& Tree,
	FStringView Relative,
	std::initializer_list<std::pair<FStringView, FStringView>> Overrides)
{
	return AnalyzeWith(Tree, Relative, MakeSettings(CsvImporter(), Overrides));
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

FString Describe (const SAnalyzeResult& Result)
{
	FString text;
	for (const SDiagnostic& diagnostic : Result.Diagnostics)
	{
		text.AppendFormat(
			"[{} {} {}:{}] {}\n", FormatDiagnosticCode(diagnostic.Code), diagnostic.FieldPath, diagnostic.Line,
			diagnostic.Column, diagnostic.Message);
	}
	return text;
}

const STagDecl* FindTag (const SSubEntryDecl& Sub, FStringView Key)
{
	for (const STagDecl& tag : Sub.Tags)
	{
		if (tag.Key == Key)
		{
			return &tag;
		}
	}
	return nullptr;
}

const SEdgeDecl* FindEdge (const SAnalyzeResult& Result, FStringView FieldPath)
{
	for (const SEdgeDecl& edge : Result.Edges)
	{
		if (edge.FieldPath == FieldPath)
		{
			return &edge;
		}
	}
	return nullptr;
}


// A field of a settings schema as M3's table had it.
struct SM3Field
{
	FStringView Name;
	ETagType Kind;
	FStringView Default;
	std::vector<FStringView> EnumValues;
};


void ExpectSchema (
	const SSettingsSchema* Schema,
	FStringView Name,
	FStringView TypeName,
	std::span<const SM3Field> Fields,
	bool bAnalyzeRelevant)
{
	ASSERT_NE(Schema, nullptr) << Name.ToStdString();
	EXPECT_EQ(Schema->Name, Name);
	EXPECT_EQ(Schema->TypeName, TypeName);
	EXPECT_EQ(Schema->Type, reflect::CTypeRegistry::Get().Find(TypeName).Type);
	ASSERT_EQ(Schema->Fields.size(), Fields.size()) << Name.ToStdString();
	for (size_t i = 0u; i < Fields.size(); ++i)
	{
		const SSettingsField& field = Schema->Fields[i];
		EXPECT_EQ(field.Name, Fields[i].Name) << Name.ToStdString();
		EXPECT_EQ(field.Kind, Fields[i].Kind) << field.Name.ToStdString();
		EXPECT_EQ(field.Default, Fields[i].Default) << field.Name.ToStdString();
		EXPECT_EQ(field.bAnalyzeRelevant, bAnalyzeRelevant) << field.Name.ToStdString();
		ASSERT_EQ(field.EnumValues.size(), Fields[i].EnumValues.size()) << field.Name.ToStdString();
		for (size_t v = 0u; v < Fields[i].EnumValues.size(); ++v)
		{
			EXPECT_EQ(field.EnumValues[v], Fields[i].EnumValues[v]) << field.Name.ToStdString();
		}
	}
}

constexpr FStringLiteral AmmoCsv =
	"Key,Damage,Penetration,Caliber,Rarity,Tracer\n"
	"Rifle556,24,0.5,5.56,Epic,/Project/FX/Tracer.frt\n"
	"Pistol9,18,,9mm,,\n"
	"Shotgun12,9,0.125,12ga,Rare,Weapon:Boomstick\n";

constexpr FStringLiteral AmmoFrt =
	"$type: frt.DataTable\n"
	"$rowType: DocTest.AmmoRow\n"
	"Rows:\n"
	"  Pistol9:\n"
	"    Damage: 18\n"
	"    Caliber: 9mm\n"
	"  Rifle556:\n"
	"    Damage: 24\n"
	"    Penetration: 0.5\n"
	"    Caliber: \"5.56\"\n"
	"    Rarity: Epic\n"
	"    Tracer: /Project/FX/Tracer.frt\n"
	"  Shotgun12:\n"
	"    Damage: 9\n"
	"    Penetration: 0.125\n"
	"    Caliber: 12ga\n"
	"    Rarity: Rare\n"
	"    Tracer: \"Weapon:Boomstick\"\n";
}


// ---------------- Settings types ----------------

TEST(CsvTableImporterTest, TheSettingsTypesReadAsTheM3TablesAndTheCsvTablesAreAnalyzeRelevant)
{
	// Everything the rules semantics hash takes from a settings type (its name, and per field the name, kind, default, enum
	// entries and Analyze flag) is M3's table for Model.Gltf but for the Analyze flag, which every field has since M9a
	// (decision 11). Texture's is M3's with Variants appended and every field Analyze-relevant since M8 (decisions 25, 26).
	const SM3Field texture[] = {
		{ "ColorSpace", ETagType::Enum, "Srgb", { "Srgb", "Linear", "Normal" } },
		{ "Mips", ETagType::Enum, "Box", { "Box", "None" } },
		{ "Compression", ETagType::Enum, "None", { "None" } },
		{ "MaxSize", ETagType::Int64, "0", {} },
		{ "Variants", ETagType::String, "", {} },
	};
	const SM3Field gltf[] = {
		{ "Hierarchy", ETagType::Enum, "Flatten", { "Flatten", "Preserve" } },
		{ "Tangents", ETagType::Enum, "Generate", { "Generate", "Import" } },
		{ "ScaleFactor", ETagType::Double, "1", {} },
	};
	const SM3Field csv[] = {
		{ "Delimiter", ETagType::String, ",", {} },
		{ "DecimalSeparator", ETagType::String, ".", {} },
		{ "KeyColumn", ETagType::String, "", {} },
		{ "RowType", ETagType::String, "", {} },
	};
	ExpectSchema(FindImporter("Texture")->GetSettings(), "Texture", "frt.TextureSettings", texture, true);
	ExpectSchema(FindImporter("Model.Gltf")->GetSettings(), "Model.Gltf", "frt.GltfSettings", gltf, true);
	ExpectSchema(CsvImporter()->GetSettings(), "DataTable.Csv", "frt.CsvTableSettings", csv, true);
	EXPECT_EQ(FindImporter("Texture.Krita")->GetSettings(), FindImporter("Texture")->GetSettings());
	EXPECT_EQ(FindImporter("Document")->GetSettings(), nullptr);

	// Reflected types of role ImporterSettings, registered after every other Core type (no earlier TypeId moved).
	const reflect::CTypeRegistry& registry = reflect::CTypeRegistry::Get();
	uint32 lastFacts = 0u;
	for (const FStringView name :
		{ "frt.DataTable", "frt.Unknown", "frt.Texture", "frt.InputAction", "frt.Transform", "string" })
	{
		ASSERT_NE(registry.Find(name).Type, reflect::InvalidTypeId) << name.ToStdString();
		lastFacts = (std::max)(lastFacts, static_cast<uint32>(registry.Find(name).Type));
	}
	for (const FStringView name : {
		"frt.TextureSettings", "frt.GltfSettings", "frt.CsvTableSettings", "frt.TextureColorSpace", "frt.GltfTangents"
	})
	{
		const reflect::STypeInfo* info = registry.Get(registry.Find(name).Type);
		ASSERT_NE(info, nullptr) << name.ToStdString();
		EXPECT_TRUE(info->bCore && info->bBound) << name.ToStdString();
		EXPECT_GT(static_cast<uint32>(info->Id), lastFacts) << name.ToStdString();
		if (info->Kind == reflect::EKind::Struct)
		{
			EXPECT_EQ(info->Role, reflect::ETypeRole::ImporterSettings) << name.ToStdString();
			EXPECT_TRUE(info->TagKeys.empty()) << "settings types are searchable only by opting in";
		}
	}
}

TEST(CsvTableImporterTest, SyntheticMetasResolveAsTheirCanonicalSpellingsAndAsOnTheBaseCommit)
{
	const test::rules::CRulesTree tree("Настройки CSV");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\nRules:\n  - { Match: \"*.csv\", Importer: DataTable.Csv }\n");
	const CMountTable mounts = tree.Resolve();
	CRulesEngine engine(mounts, {});
	std::vector<SDiagnostic> diagnostics;
	const std::shared_ptr<const SScanScope> scope = engine.OpenScope("/Project", diagnostics);
	ASSERT_NE(scope, nullptr);

	struct SCase
	{
		FStringView File;
		FStringView Meta;        // Settings in an undeclared order, non-canonical spellings
		FStringView Canonical;   // the same values, declared order, canonical spellings
		uint64 AnalyzeHash;      // pinned for Texture at M8 (every field Analyze-relevant, Variants appended, the importer's
		uint64 Stamp;            // new VersionGuid: decisions 25, 26) and for Model.Gltf at M9a (the same: decision 11; the
								 // stamps again under decision 10's AnalyzeVersion, which flags NoBuild, again under the G1
								 // amendment's, whose records declare Hard edges to what the model imports, again under
								 // the cross-piece review's G1-2, whose escaped URIs name their companions in both spellings,
								 // again under its refix review's, whose buffers name no claimed file in either spelling,
								 // and again under M9c piece G's, whose embedded images a built material uses are flagged
								 // Embedded: decision 45)
		FStringView Values;
	};
	constexpr FStringLiteral Head = "FormatVersion: 1\nGuid: 5d1e7a3b9c0f42d68e1a2b3c4d5e6f70\n";
	const SCase cases[] = {
		{
			"/Project/A.png", "Settings:\n  MaxSize: 2048\n  ColorSpace: linear\n",
			"Settings:\n  ColorSpace: Linear\n  MaxSize: 2048\n", 0xdf01a29fd0b9ad2eull, 0x1b18c78d38e771b7ull,
			"ColorSpace=Linear Mips=Box Compression=None MaxSize=2048 Variants="
		},
		{
			"/Project/A.png", "Settings:\n  Compression: NONE\n  Mips: none\n  MaxSize: +0512\n",
			"Settings:\n  Mips: None\n  Compression: None\n  MaxSize: 512\n", 0x8d0ab01a5d19f8c7ull,
			0x2e6c7e048e921ce2ull, "ColorSpace=Srgb Mips=None Compression=None MaxSize=512 Variants="
		},
		{
			"/Project/A.png", "Settings:\n  MaxSize: 1.0e3\n", "Settings: {}\n", 0x7e93cc91e0cb09dcull,
			0xd641afb50e2a282bull, "ColorSpace=Srgb Mips=Box Compression=None MaxSize=0 Variants="
		},
		{
			"/Project/A.png", "Settings: { MaxSize: 64 }\nSubAssets:\n  Overrides:\n    Albedo: { MaxSize: 2.0e3 }\n",
			"Settings:\n  MaxSize: 64\nSubAssets:\n  Overrides:\n    Albedo: { MaxSize: 2.0e3 }\n",
			0x47a34210d20d73ecull, 0x6b9b5e4bd661553aull,
			"ColorSpace=Srgb Mips=Box Compression=None MaxSize=64 Variants="
		},
		{
			"/Project/A.gltf", "Settings:\n  ScaleFactor: 1.0e0\n  Tangents: IMPORT\n  Hierarchy: preserve\n",
			"Settings:\n  Hierarchy: Preserve\n  Tangents: Import\n  ScaleFactor: 1\n", 0xdfad436e275bdb3eull,
			0x7c35fa76916a2cdaull, "Hierarchy=Preserve Tangents=Import ScaleFactor=1"
		},
		{
			"/Project/A.gltf", "Settings:\n  ScaleFactor: 0.010\n", "Settings:\n  ScaleFactor: 0.01\n",
			0xd97cf29b4f02c777ull, 0x8c60196d6d40409aull, "Hierarchy=Flatten Tangents=Generate ScaleFactor=0.01"
		},
		{
			"/Project/A.gltf",
			"Settings: { ScaleFactor: 2.50 }\nTargets:\n  Win64: { ScaleFactor: 1.50 }\nSubAssets:\n  Renamed:\n    \"mesh:Body\": \"mesh:Torso\"\n",
			"Settings:\n  ScaleFactor: 2.5\nTargets:\n  Win64: { ScaleFactor: 1.5 }\nSubAssets:\n  Renamed:\n    \"mesh:Body\": \"mesh:Torso\"\n",
			0xb4f15967af0bfd03ull, 0x9dbb42de31111eb4ull, "Hierarchy=Flatten Tangents=Generate ScaleFactor=2.5"
		},
	};
	const auto resolve = [&] (FStringView File, FStringView Meta)
	{
		SMetaParseResult parsed;
		ParseMeta(FString(Head.View()) + Meta, parsed);
		EXPECT_EQ(parsed.State, EMetaParseState::Ok) << Meta.ToStdString();
		SFileFacts facts;
		facts.Meta = &parsed.Meta;
		return engine.ResolveFile(*scope, File, facts);
	};
	const auto describe = [] (const SEffectiveFileSettings& Settings)
	{
		FString text;
		for (const SSettingValue& value : Settings.Settings.Values)
		{
			text.AppendFormat(
				"{}{}={}", text.IsEmpty() ? "" : " ", Settings.Settings.Table->Fields[value.Field].Name, value.Text);
		}
		return text;
	};
	for (const SCase& c : cases)
	{
		const SEffectiveFileSettings synthetic = resolve(c.File, c.Meta);
		const SEffectiveFileSettings canonical = resolve(c.File, c.Canonical);
		ASSERT_NE(synthetic.Importer, nullptr);
		EXPECT_EQ(synthetic.Settings.AnalyzeHash, c.AnalyzeHash) << c.Meta.ToStdString();
		EXPECT_EQ(MakeAnalyzeStamp(synthetic.Importer->AnalyzeVersion, synthetic.Settings.AnalyzeHash), c.Stamp)
			<< c.Meta.ToStdString();
		EXPECT_EQ(describe(synthetic), c.Values) << c.Meta.ToStdString();
		EXPECT_EQ(canonical.Settings.AnalyzeHash, synthetic.Settings.AnalyzeHash) << c.Canonical.ToStdString();
		EXPECT_EQ(describe(canonical), describe(synthetic)) << c.Canonical.ToStdString();
	}

	// A texture's hash since M8: its five fields' name/value pairs in declared order, as a CSV table's (decision 25).
	constexpr char TextureBytes[] = "ColorSpace\0Linear\0Mips\0Box\0Compression\0None\0MaxSize\0" "2048\0Variants\0";
	EXPECT_EQ(
		resolve("/Project/A.png", "Settings:\n  ColorSpace: Linear\n  MaxSize: 2048\n").Settings.AnalyzeHash,
		hash::Xxh3_64(FStringView(TextureBytes, sizeof(TextureBytes)).AsBytes()));   // each pair a name and a value, NUL-ended

	// A model's hash since M9a: its three fields' name/value pairs in declared order (decision 11), and its stamp under the
	// importer's AnalyzeVersion (M9c's since piece G, decision 45).
	constexpr char GltfBytes[] = "Hierarchy\0Preserve\0Tangents\0Import\0ScaleFactor\0" "1";
	const SEffectiveFileSettings model =
		resolve("/Project/A.gltf", "Settings:\n  Hierarchy: Preserve\n  Tangents: Import\n");
	EXPECT_EQ(model.Settings.AnalyzeHash, hash::Xxh3_64(FStringView(GltfBytes, sizeof(GltfBytes)).AsBytes()));
	EXPECT_EQ(model.Importer->AnalyzeVersion, SGuid::Parse("02a3d75ba6dc45959e787747ffbe5f56").value_or(SGuid {}));

	// The CSV table's hash: its four fields' name/value pairs in declared order, however the meta orders them.
	const SEffectiveFileSettings csv = resolve(
		"/Project/Ammo.csv",
		"Settings:\n  RowType: Game.AmmoRow\n  KeyColumn: Id\n  DecimalSeparator: \",\"\n  Delimiter: \";\"\n");
	const SEffectiveFileSettings csvCanonical = resolve(
		"/Project/Ammo.csv",
		"Settings:\n  Delimiter: \";\"\n  DecimalSeparator: \",\"\n  KeyColumn: Id\n  RowType: Game.AmmoRow\n");
	ASSERT_EQ(csv.Importer, CsvImporter());
	constexpr char CsvBytes[] = "Delimiter\0;\0DecimalSeparator\0,\0KeyColumn\0Id\0RowType\0Game.AmmoRow";
	EXPECT_EQ(csv.Settings.AnalyzeHash, hash::Xxh3_64(FStringView(CsvBytes, sizeof(CsvBytes)).AsBytes()));
	EXPECT_EQ(csvCanonical.Settings.AnalyzeHash, csv.Settings.AnalyzeHash);
	EXPECT_NE(
		resolve("/Project/Ammo.csv", "Settings: { KeyColumn: Name }\n").Settings.AnalyzeHash,
		resolve("/Project/Ammo.csv", "Settings: {}\n").Settings.AnalyzeHash);
}

TEST(CsvTableImporterTest, ExplainShowsTheSettingsAsM3DidWithTheirProvenance)
{
	// `explain` prints the schema's Name, then per field its name, effective text and provenance: what the reflected types
	// give it is what M3's tables gave (the AssetTool's formatting reads nothing else).
	const test::rules::CRulesTree tree("Пояснення налаштувань");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules(
		"FormatVersion: 1\nRules:\n  - { Match: \"Ui/**\", For: Texture, Settings: { MaxSize: 256, Mips: none } }\n");
	const CMountTable mounts = tree.Resolve();
	CRulesEngine engine(mounts, {});
	std::vector<SDiagnostic> diagnostics;
	const std::shared_ptr<const SScanScope> scope = engine.OpenScope("/Project", diagnostics);
	SMetaParseResult meta;
	ParseMeta("FormatVersion: 1\nGuid: 5d1e7a3b9c0f42d68e1a2b3c4d5e6f70\nSettings:\n  ColorSpace: linear\n", meta);
	SFileFacts facts;
	facts.Meta = &meta.Meta;
	const SRuleExplanation explanation = engine.Explain(*scope, "/Project/Ui/Icon.png", facts);
	const SResolvedSettings& settings = explanation.Settings.Settings;
	ASSERT_NE(settings.Table, nullptr);
	EXPECT_EQ(settings.Table->Name, "Texture");
	struct SLine
	{
		FStringView Field;
		FStringView Text;
		FStringView File;
		uint32 Line;
		int32 Rule;
	};
	const SLine expected[] = {
		{ "ColorSpace", "Linear", "Content/Ui/Icon.png.meta", 4u, -1 },   // the meta, at its key's line
		{ "Mips", "None", "Config/Assets.yml", 3u, 0 },
		{ "Compression", "None", "", 0u, -1 },     // the type's default
		{ "MaxSize", "256", "Config/Assets.yml", 3u, 0 },
		{ "Variants", "", "", 0u, -1 },            // M8's, the type's default
	};
	ASSERT_EQ(settings.Values.size(), std::size(expected));
	for (size_t i = 0u; i < std::size(expected); ++i)
	{
		const SSettingValue& value = settings.Values[i];
		EXPECT_EQ(settings.Table->Fields[value.Field].Name, expected[i].Field);
		EXPECT_EQ(value.Text, expected[i].Text) << expected[i].Field.ToStdString();
		EXPECT_EQ(value.Source.File, expected[i].File) << expected[i].Field.ToStdString();
		EXPECT_EQ(value.Source.Line, expected[i].Line) << expected[i].Field.ToStdString();
		EXPECT_EQ(value.Source.RuleIndex, expected[i].Rule) << expected[i].Field.ToStdString();
	}
}

TEST(CsvTableImporterTest, ATypeOrLabelRuleCannotSetACsvSetting)
{
	// Type and Label selectors are known only after Analyze, so neither inline nor through a preset may they set a setting
	// that changes Analyze (the M3 restriction, which no M3 setting could trip; since M8 every texture setting trips it too,
	// decision 25, and since M9a every Model.Gltf setting, M9a decision 11).
	const test::rules::CRulesTree tree("Правила CSV");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules(
		"FormatVersion: 1\nPresets:\n  DataTable.Csv/Semicolons: { Delimiter: \";\", DecimalSeparator: \",\" }\n");
	const CMountTable mounts = tree.Resolve();
	CRulesEngine engine(mounts, {});
	std::vector<SDiagnostic> diagnostics;
	const std::shared_ptr<const SScanScope> project = engine.OpenScope("/Project", diagnostics);
	ASSERT_TRUE(diagnostics.empty()) << test::rules::DescribeDiagnostics(diagnostics).CStr();
	uint64 hash = 0u;
	(void)engine.EnterFolderFromText(
		project, "/Project/Data",
		FStringView("FormatVersion: 1\nRules:\n"
			"  - { Type: frt.DataTable, For: DataTable.Csv, Settings: { Delimiter: \";\" } }\n"
			"  - { Label: Excel, For: DataTable.Csv, Settings: { RowType: Game.AmmoRow } }\n"
			"  - { Label: Excel, For: Texture, Settings: { MaxSize: 64 } }\n"
			"  - { Label: Excel, For: Model.Gltf, Settings: { ScaleFactor: 2 } }\n"),
		hash, diagnostics);
	EXPECT_EQ(test::rules::CountCode(diagnostics, Rule001), 4u)
		<< "Delimiter, RowType, MaxSize and, since M9a, Model.Gltf's ScaleFactor"
		<< test::rules::DescribeDiagnostics(diagnostics).CStr();
	for (const SDiagnostic& diagnostic : diagnostics)
	{
		EXPECT_TRUE(diagnostic.Message.Contains("cannot set")) << diagnostic.Message.CStr();
	}

	diagnostics.clear();
	(void)engine.EnterFolderFromText(
		project, "/Project/Sheets",
		FStringView("FormatVersion: 1\nRules:\n"
			"  - { Match: \"*.csv\", Importer: DataTable.Csv, Preset: DataTable.Csv/Semicolons }\n"
			"  - { Label: Excel, Preset: DataTable.Csv/Semicolons }\n"),
		hash, diagnostics);
	ASSERT_EQ(test::rules::CountCode(diagnostics, Rule001), 2u)
		<< "Delimiter and DecimalSeparator through the Label rule's preset"
		<< test::rules::DescribeDiagnostics(diagnostics).CStr();
	EXPECT_TRUE(diagnostics[0].Message.Contains("through the preset")) << diagnostics[0].Message.CStr();
}


// ---------------- Analyze ----------------

TEST(CsvTableImporterTest, ACsvAndAnEqualFrtTableGatherToTheSameRowsIdsTagsAndEdges)
{
	const test::CScopedTestTypes types {
		test::TypeDescOf<test::documents::SAmmoRow>(), test::TypeDescOf<test::documents::SWeaponData>()
	};
	ASSERT_TRUE(types.IsRegistered());
	const CImporterTree tree("CSV і таблиця");
	tree.Write("Data/Ammo.csv", AmmoCsv);
	tree.Write("Frt/Ammo.frt", AmmoFrt);
	const SAnalyzeResult csv = AnalyzeCsv(tree, "Data/Ammo.csv", { { "RowType", "DocTest.AmmoRow" } });
	const SAnalyzeResult frt =
		AnalyzeWith(tree, "Frt/Ammo.frt", test::importers::MakeSettings(FindImporter("Document")));
	ASSERT_EQ(csv.Status, EImportStatus::Analyzed) << Describe(csv).CStr();
	ASSERT_EQ(frt.Status, EImportStatus::Analyzed) << Describe(frt).CStr();
	EXPECT_TRUE(csv.Diagnostics.empty()) << Describe(csv).CStr();

	EXPECT_EQ(csv.Type, reflect::core_types::Get().DataTable);
	EXPECT_EQ(csv.AssetType, EAssetTypeIndex::DataTable);
	EXPECT_EQ(csv.Type, frt.Type);
	EXPECT_TRUE(HasAnyFlags(csv.Flags, ERecordFlags::Primary));
	EXPECT_EQ(csv.PrimaryName, "Ammo");
	EXPECT_EQ(csv.PrimaryName, frt.PrimaryName);
	EXPECT_EQ(csv.Tags.size(), frt.Tags.size());

	ASSERT_EQ(csv.SubEntries.size(), 3u);
	ASSERT_EQ(csv.SubEntries.size(), frt.SubEntries.size());
	for (const SSubEntryDecl& row : csv.SubEntries)
	{
		const auto other = std::find_if(
			frt.SubEntries.begin(), frt.SubEntries.end(),
			[&] (const SSubEntryDecl& Sub) { return Sub.Label == row.Label; });
		ASSERT_NE(other, frt.SubEntries.end()) << row.Label.CStr();
		EXPECT_EQ(row.SubId, MakeSubId(FString::Format("row:{}", row.Label)));
		EXPECT_EQ(row.SubId, other->SubId) << row.Label.CStr();
		EXPECT_EQ(row.Type, other->Type) << row.Label.CStr();
		EXPECT_EQ(row.Flags, other->Flags) << row.Label.CStr();
		ASSERT_EQ(row.Tags.size(), other->Tags.size()) << row.Label.CStr();
		for (size_t i = 0u; i < row.Tags.size(); ++i)
		{
			EXPECT_EQ(row.Tags[i].Key, other->Tags[i].Key) << row.Label.CStr();
			EXPECT_EQ(row.Tags[i].Value.Type, other->Tags[i].Value.Type) << row.Tags[i].Key.CStr();
			EXPECT_EQ(row.Tags[i].Value.Bits, other->Tags[i].Value.Bits)
				<< row.Label.CStr() << "." << row.Tags[i].Key.CStr();
			EXPECT_EQ(row.Tags[i].Value.Text, other->Tags[i].Value.Text)
				<< row.Label.CStr() << "." << row.Tags[i].Key.CStr();
		}
	}
	const SSubEntryDecl* pistol = test::importers::FindSubEntry(csv, "Pistol9");
	ASSERT_NE(pistol, nullptr);
	ASSERT_NE(FindTag(*pistol, "Penetration"), nullptr);
	EXPECT_EQ(FindTag(*pistol, "Penetration")->Value.AsDouble(), 0.25) << "an empty cell is the default";

	ASSERT_EQ(csv.Edges.size(), frt.Edges.size());
	for (const SEdgeDecl& edge : csv.Edges)
	{
		const auto other = std::find_if(
			frt.Edges.begin(), frt.Edges.end(),
			[&] (const SEdgeDecl& Edge) { return Edge.FieldPath == edge.FieldPath; });
		ASSERT_NE(other, frt.Edges.end()) << edge.FieldPath.CStr();
		EXPECT_EQ(edge.FromSub, other->FromSub);
		EXPECT_EQ(edge.TargetPath, other->TargetPath);
		EXPECT_EQ(edge.TargetName, other->TargetName);
		EXPECT_EQ(edge.Flags, other->Flags);
		EXPECT_EQ(edge.ExpectedType, other->ExpectedType);
	}
	const SEdgeDecl* tracer = FindEdge(csv, "Rows.Rifle556.Tracer");
	ASSERT_NE(tracer, nullptr) << "a mount path in a reference cell is a Path edge";
	EXPECT_EQ(tracer->TargetPath, "/Project/FX/Tracer.frt");
	const SEdgeDecl* named = FindEdge(csv, "Rows.Shotgun12.Tracer");
	ASSERT_NE(named, nullptr) << "Alias:Name in a reference cell is a name edge";
	EXPECT_EQ(named->TargetName, "Weapon:Boomstick");
}

TEST(CsvTableImporterTest, ColumnsMapByNameAndDottedColumnsReachNestedStructs)
{
	const test::CScopedTestTypes types { test::TypeDescOf<csvtest::SGunRow>() };
	ASSERT_TRUE(types.IsRegistered());
	const CImporterTree tree("Стовпці CSV");
	// Semicolons and decimal commas, a former field name, a dotted column, a bool in Excel's case, references in the two
	// name forms, an unknown column and three columns a cell cannot hold.
	tree.Write(
		"Data/Guns.csv",
		"Id;Dmg;Spread;Silenced;Grade;Recoil.Pitch;Recoil.Yaw;Charges;Icon;Next;Bogus;Slots;Parts;Recoil\n"
		"Rifle;24;1,5;TRUE;Rare;2,25;-0,5;3;/Project/Textures/Rifle.png;DataTable:Guns#Pistol;x;1;a;b\n"
		"Pistol;12;;false;;;0,75;;;;y;2;c;d\n"
		"Broken;many;0;no;Mythic;;;;;;z;;;\n");
	const SAnalyzeResult result = AnalyzeCsv(
		tree, "Data/Guns.csv", { { "RowType", "CsvTest.GunRow" }, { "Delimiter", ";" }, { "DecimalSeparator", "," } });
	ASSERT_EQ(result.Status, EImportStatus::Analyzed) << Describe(result).CStr();
	EXPECT_TRUE(result.bThroughRedirect) << "the Dmg column is Damage's former name";

	const std::vector<const SDiagnostic*> unknown = WithCode(result, Type003);
	ASSERT_EQ(unknown.size(), 1u) << "an unknown column is reported once, not once per row\n"
		<< Describe(result).CStr();
	EXPECT_EQ(unknown[0]->FieldPath, "Bogus");
	EXPECT_EQ(unknown[0]->Line, 1u);
	EXPECT_EQ(unknown[0]->Column, 72u);
	EXPECT_EQ(unknown[0]->Severity, ESeverity::Warning);
	const std::vector<const SDiagnostic*> unfit = WithCode(result, Data006);
	ASSERT_EQ(unfit.size(), 3u) << Describe(result).CStr();
	for (const SDiagnostic* diagnostic : unfit)
	{
		EXPECT_EQ(diagnostic->Severity, ESeverity::Error);
		EXPECT_EQ(diagnostic->Line, 1u);
		EXPECT_EQ(diagnostic->Subject, "/Project/Data/Guns.csv");
	}
	EXPECT_EQ(unfit[0]->FieldPath, "Slots");
	EXPECT_TRUE(unfit[0]->Message.Contains("an array")) << unfit[0]->Message.CStr();
	EXPECT_EQ(unfit[1]->FieldPath, "Parts");
	EXPECT_TRUE(unfit[1]->Message.Contains("a keyed array")) << unfit[1]->Message.CStr();
	EXPECT_EQ(unfit[2]->FieldPath, "Recoil");
	EXPECT_TRUE(unfit[2]->Message.Contains("Recoil.<field>")) << unfit[2]->Message.CStr();

	const SSubEntryDecl* rifle = test::importers::FindSubEntry(result, "Rifle");
	ASSERT_NE(rifle, nullptr) << Describe(result).CStr();
	EXPECT_EQ(FindTag(*rifle, "Damage")->Value.AsInt64(), 24);
	EXPECT_EQ(FindTag(*rifle, "Spread")->Value.AsDouble(), 1.5);
	EXPECT_EQ(FindTag(*rifle, "Silenced")->Value.Bits, 1u);
	EXPECT_EQ(FindTag(*rifle, "Recoil.Pitch")->Value.AsDouble(), 2.25);
	EXPECT_EQ(FindTag(*rifle, "Recoil.Yaw")->Value.AsDouble(), -0.5);
	EXPECT_EQ(FindTag(*rifle, "Charges")->Value.AsInt64(), 3);
	const SSubEntryDecl* pistol = test::importers::FindSubEntry(result, "Pistol");
	ASSERT_NE(pistol, nullptr);
	EXPECT_EQ(FindTag(*pistol, "Spread")->Value.AsDouble(), 0.5) << "an empty cell is the C++ default";
	EXPECT_EQ(FindTag(*pistol, "Recoil.Pitch")->Value.AsDouble(), 1.0) << "a missing sub-field is the C++ default";
	EXPECT_EQ(FindTag(*pistol, "Recoil.Yaw")->Value.AsDouble(), 0.75);

	const SEdgeDecl* icon = FindEdge(result, "Rows.Rifle.Icon");
	ASSERT_NE(icon, nullptr) << Describe(result).CStr();
	EXPECT_EQ(icon->TargetPath, "/Project/Textures/Rifle.png");
	EXPECT_EQ(icon->FromSub, rifle->SubId);
	const SEdgeDecl* next = FindEdge(result, "Rows.Rifle.Next");
	ASSERT_NE(next, nullptr);
	EXPECT_EQ(next->TargetName, "DataTable:Guns#Pistol");
	EXPECT_TRUE(HasAnyFlags(next->Flags, EDepFlags::Row));

	// A value its field cannot hold is the gatherer's problem, pointing at the cell in the CSV.
	const auto atCell = [&] (FStringView FieldPath) -> const SDiagnostic*
	{
		for (const SDiagnostic& diagnostic : result.Diagnostics)
		{
			if (diagnostic.FieldPath == FieldPath && diagnostic.Severity == ESeverity::Error)
			{
				return &diagnostic;
			}
		}
		return nullptr;
	};
	const SDiagnostic* many = atCell("Rows.Broken.Dmg");
	const SDiagnostic* damage = many != nullptr ? many : atCell("Rows.Broken.Damage");
	ASSERT_NE(damage, nullptr) << Describe(result).CStr();
	EXPECT_EQ(damage->Line, 4u);
	EXPECT_EQ(damage->Column, 8u);
	EXPECT_NE(atCell("Rows.Broken.Silenced"), nullptr) << "'no' is no bool\n" << Describe(result).CStr();
}

TEST(CsvTableImporterTest, FormatAndKeyProblemsKeepTheirCodesAndAKeyIsReportedOnce)
{
	const test::CScopedTestTypes types {
		test::TypeDescOf<test::documents::SAmmoRow>(), test::TypeDescOf<test::documents::SWeaponData>()
	};
	const CImporterTree tree("Формат CSV");
	tree.WriteBinary("Data/Ammo.csv", FStringView("\xEF\xBB\xBFKey,Damage\nA,1\nB,2,3\nA,4\na,5\n9mm x,6\n").AsBytes());
	const SAnalyzeResult result = AnalyzeCsv(tree, "Data/Ammo.csv", { { "RowType", "DocTest.AmmoRow" } });
	ASSERT_EQ(result.Status, EImportStatus::Analyzed) << Describe(result).CStr();
	EXPECT_EQ(test::importers::CountDiagnostics(result, ESeverity::Warning, Data008), 1u) << "the byte order mark\n"
		<< Describe(result).CStr();
	EXPECT_EQ(test::importers::CountDiagnostics(result, ESeverity::Error, Data008), 1u) << "the ragged row\n"
		<< Describe(result).CStr();
	const std::vector<const SDiagnostic*> keys = WithCode(result, Row001);
	ASSERT_EQ(keys.size(), 3u) << "a repeated key, a case-only twin (once), a key outside the pattern\n"
		<< Describe(result).CStr();
	uint32 caseTwins = 0u;
	for (const SDiagnostic* diagnostic : keys)
	{
		EXPECT_EQ(diagnostic->Subject, "/Project/Data/Ammo.csv");
		EXPECT_EQ(diagnostic->File, "Content/Data/Ammo.csv");
		caseTwins += diagnostic->FieldPath == "Rows.a" ? 1u : 0u;
	}
	EXPECT_EQ(caseTwins, 1u) << Describe(result).CStr();
	ASSERT_EQ(result.SubEntries.size(), 2u) << "A and B; the repeat, the twin and the bad key are not registered";
	EXPECT_EQ(FindTag(*test::importers::FindSubEntry(result, "A"), "Damage")->Value.AsInt64(), 1);

	// Text that is not UTF-8 (an ANSI export) and a delimiter of two characters read no table.
	tree.WriteBinary("Data/Ansi.csv", FStringView("Key,Caliber\nA,\xE9t\xE9\n").AsBytes());
	const SAnalyzeResult ansi = AnalyzeCsv(tree, "Data/Ansi.csv", { { "RowType", "DocTest.AmmoRow" } });
	EXPECT_EQ(ansi.Status, EImportStatus::AnalyzeFailed);
	EXPECT_EQ(test::importers::CountDiagnostics(ansi, ESeverity::Error, Data008), 1u) << Describe(ansi).CStr();
	const SAnalyzeResult wide =
		AnalyzeCsv(tree, "Data/Ammo.csv", { { "RowType", "DocTest.AmmoRow" }, { "Delimiter", ";;" } });
	EXPECT_EQ(wide.Status, EImportStatus::AnalyzeFailed);
	ASSERT_EQ(WithCode(wide, Data008).size(), 1u) << Describe(wide).CStr();
	EXPECT_EQ(WithCode(wide, Data008)[0]->FieldPath, "Settings.Delimiter");
}

TEST(CsvTableImporterTest, ASettingTheCodecCannotReadWithIsReportedAtTheSetting)
{
	// The problem is in the meta or the rule, so the problems panel points there (FieldPath Settings.<field>), not at line 0
	// of the CSV with no field.
	const test::CScopedTestTypes types {
		test::TypeDescOf<test::documents::SAmmoRow>(), test::TypeDescOf<test::documents::SWeaponData>()
	};
	const CImporterTree tree("Налаштування CSV");
	tree.Write("Data/Plain.csv", "Key,Damage\nA,1\n");
	const auto expectAt = [&] (const SAnalyzeResult& Result, FStringView FieldPath)
	{
		EXPECT_EQ(Result.Status, EImportStatus::AnalyzeFailed) << FieldPath.ToStdString();
		const std::vector<const SDiagnostic*> found = WithCode(Result, Data008);
		ASSERT_EQ(found.size(), 1u) << Describe(Result).CStr();
		EXPECT_EQ(found[0]->Severity, ESeverity::Error);
		EXPECT_EQ(found[0]->FieldPath, FieldPath) << Describe(Result).CStr();
		EXPECT_EQ(found[0]->Subject, "/Project/Data/Plain.csv");
	};
	expectAt(
		AnalyzeCsv(tree, "Data/Plain.csv", { { "RowType", "DocTest.AmmoRow" }, { "DecimalSeparator", ";" } }),
		"Settings.DecimalSeparator");
	expectAt(
		AnalyzeCsv(tree, "Data/Plain.csv", { { "RowType", "DocTest.AmmoRow" }, { "DecimalSeparator", "," } }),
		"Settings.Delimiter");
	expectAt(
		AnalyzeCsv(tree, "Data/Plain.csv", { { "RowType", "DocTest.AmmoRow" }, { "Delimiter", "\"" } }),
		"Settings.Delimiter");
	const SAnalyzeResult key =
		AnalyzeCsv(tree, "Data/Plain.csv", { { "RowType", "DocTest.AmmoRow" }, { "KeyColumn", "Id" } });
	expectAt(key, "Settings.KeyColumn");
	ASSERT_FALSE(key.Diagnostics.empty());
	EXPECT_TRUE(key.Diagnostics[0].Message.Contains("Id")) << Describe(key).CStr();
}

TEST(CsvTableImporterTest, AUtf16FileIsReadWithAWarningAndAnOddOneIsAFormatError)
{
	// Excel's "Unicode Text" export is UTF-16 with a byte order mark: transcoded and read, with the DATA008 warning a UTF-8
	// byte order mark gets too. An odd number of bytes after that mark is no text: DATA008, no table.
	const test::CScopedTestTypes types {
		test::TypeDescOf<test::documents::SAmmoRow>(), test::TypeDescOf<test::documents::SWeaponData>()
	};
	const CImporterTree tree("UTF-16 CSV");
	std::vector<uint8> wide = { 0xFFu, 0xFEu };
	for (const char ch : FStringView("Key,Damage\r\nA,7\r\n"))
	{
		wide.push_back(static_cast<uint8>(ch));
		wide.push_back(0u);
	}
	tree.WriteBinary("Data/Wide.csv", wide);
	const SAnalyzeResult result = AnalyzeCsv(tree, "Data/Wide.csv", { { "RowType", "DocTest.AmmoRow" } });
	ASSERT_EQ(result.Status, EImportStatus::Analyzed) << Describe(result).CStr();
	const std::vector<const SDiagnostic*> warnings = WithCode(result, Data008);
	ASSERT_EQ(warnings.size(), 1u) << Describe(result).CStr();
	EXPECT_EQ(warnings[0]->Severity, ESeverity::Warning);
	EXPECT_TRUE(warnings[0]->Message.Contains("UTF-16")) << warnings[0]->Message.CStr();
	EXPECT_EQ(warnings[0]->Subject, "/Project/Data/Wide.csv");
	const SSubEntryDecl* row = test::importers::FindSubEntry(result, "A");
	ASSERT_NE(row, nullptr) << Describe(result).CStr();
	EXPECT_EQ(FindTag(*row, "Damage")->Value.AsInt64(), 7);

	wide.pop_back();
	tree.WriteBinary("Data/Odd.csv", wide);
	const SAnalyzeResult odd = AnalyzeCsv(tree, "Data/Odd.csv", { { "RowType", "DocTest.AmmoRow" } });
	EXPECT_EQ(odd.Status, EImportStatus::AnalyzeFailed);
	EXPECT_EQ(test::importers::CountDiagnostics(odd, ESeverity::Error, Data008), 1u) << Describe(odd).CStr();
	EXPECT_EQ(test::importers::CountDiagnostics(odd, ESeverity::Error, 0u), 0u) << Describe(odd).CStr();
}

TEST(CsvTableImporterTest, EveryFormatProblemOfTheCodecReachesTheRecordAtItsCell)
{
	// The codec's §3.6 checks through the importer: a decimal comma under '.', a quote inside an unquoted cell, a quoted
	// cell left open, a key in Excel's scientific notation, a numeric key Excel stripped of its leading zeros and a header
	// delimited by another character. Each is a DATA008 warning at its cell, with the record's Subject and File.
	const test::CScopedTestTypes types {
		test::TypeDescOf<test::documents::SAmmoRow>(), test::TypeDescOf<test::documents::SWeaponData>()
	};
	const CImporterTree tree("Excel CSV");
	tree.Write(
		"Data/Excel.csv",
		"Key,Damage,Penetration,Caliber\n"
		"0042,1,\"0,5\",9\"mm\n"
		"1.23E+15,2,,x\n"
		"7,3,,y\n"
		"0007,4,,\"12ga\n");
	const SAnalyzeResult result = AnalyzeCsv(tree, "Data/Excel.csv", { { "RowType", "DocTest.AmmoRow" } });
	ASSERT_EQ(result.Status, EImportStatus::Analyzed) << Describe(result).CStr();
	const auto warningAt = [&] (uint32 Line, FStringView Needle) -> const SDiagnostic*
	{
		for (const SDiagnostic& diagnostic : result.Diagnostics)
		{
			if (diagnostic.Code == Data008 && diagnostic.Line == Line && diagnostic.Message.Contains(Needle))
			{
				return &diagnostic;
			}
		}
		return nullptr;
	};
	struct SExpected
	{
		uint32 Line;
		FStringView Needle;
		FStringView FieldPath;   // empty: the codec names no field
	};
	const SExpected expected[] = {
		{ 2u, "DecimalSeparator", "Rows.0042.Penetration" },
		{ 2u, "a quote inside an unquoted cell", "" },
		{ 3u, "scientific notation", "Rows.1.23E+15" },
		{ 4u, "leading zeros", "Rows.7" },
		{ 5u, "still open", "" },
	};
	for (const SExpected& e : expected)
	{
		const SDiagnostic* diagnostic = warningAt(e.Line, e.Needle);
		ASSERT_NE(diagnostic, nullptr) << e.Needle.ToStdString() << "\n" << Describe(result).CStr();
		EXPECT_EQ(diagnostic->Severity, ESeverity::Warning) << e.Needle.ToStdString();
		EXPECT_EQ(diagnostic->Subject, "/Project/Data/Excel.csv") << e.Needle.ToStdString();
		EXPECT_EQ(diagnostic->File, "Content/Data/Excel.csv") << e.Needle.ToStdString();
		EXPECT_GT(diagnostic->Column, 0u) << e.Needle.ToStdString();
		if (!e.FieldPath.IsEmpty())
		{
			EXPECT_EQ(diagnostic->FieldPath, e.FieldPath) << e.Needle.ToStdString();
		}
	}

	tree.Write("Data/Semicolons.csv", "Key;Damage\nA;1\n");
	const SAnalyzeResult semicolons = AnalyzeCsv(tree, "Data/Semicolons.csv", { { "RowType", "DocTest.AmmoRow" } });
	ASSERT_EQ(semicolons.Status, EImportStatus::Analyzed) << Describe(semicolons).CStr();
	const std::vector<const SDiagnostic*> header = WithCode(semicolons, Data008);
	ASSERT_EQ(header.size(), 1u) << Describe(semicolons).CStr();
	EXPECT_EQ(header[0]->Severity, ESeverity::Warning);
	EXPECT_EQ(header[0]->Line, 1u);
	EXPECT_TRUE(header[0]->Message.Contains("';'")) << header[0]->Message.CStr();
	EXPECT_EQ(header[0]->Subject, "/Project/Data/Semicolons.csv");
	EXPECT_EQ(header[0]->File, "Content/Data/Semicolons.csv");
}

TEST(CsvTableImporterTest, ASecondColumnOfAFieldIsReportedAndBothSpellingsOfAStructMeet)
{
	// Damage's FormerName Dmg after Damage itself is a second column of one field: TYPE003 at its header cell, and the
	// Damage column's value stands. Recoil.Pitch and Kick.Yaw (Kick is Recoil's FormerName) fill one struct.
	const test::CScopedTestTypes types { test::TypeDescOf<csvtest::SGunRow>() };
	ASSERT_TRUE(types.IsRegistered());
	const CImporterTree tree("Повтор стовпця");
	tree.Write("Data/Guns.csv", "Id,Damage,Dmg,Recoil.Pitch,Kick.Yaw\nRifle,24,99,2.5,-1.5\n");
	const SAnalyzeResult result = AnalyzeCsv(tree, "Data/Guns.csv", { { "RowType", "CsvTest.GunRow" } });
	ASSERT_EQ(result.Status, EImportStatus::Analyzed) << Describe(result).CStr();
	const std::vector<const SDiagnostic*> repeats = WithCode(result, Type003);
	ASSERT_EQ(repeats.size(), 1u) << Describe(result).CStr();
	EXPECT_EQ(repeats[0]->FieldPath, "Dmg");
	EXPECT_EQ(repeats[0]->Line, 1u);
	EXPECT_EQ(repeats[0]->Column, 11u);
	EXPECT_TRUE(repeats[0]->Message.Contains("repeats the column of field Damage")) << repeats[0]->Message.CStr();
	EXPECT_TRUE(result.bThroughRedirect) << "Kick.Yaw named Recoil by its former name";

	const SSubEntryDecl* rifle = test::importers::FindSubEntry(result, "Rifle");
	ASSERT_NE(rifle, nullptr) << Describe(result).CStr();
	EXPECT_EQ(FindTag(*rifle, "Damage")->Value.AsInt64(), 24);
	EXPECT_EQ(FindTag(*rifle, "Recoil.Pitch")->Value.AsDouble(), 2.5);
	EXPECT_EQ(FindTag(*rifle, "Recoil.Yaw")->Value.AsDouble(), -1.5)
		<< "the former spelling's cell is read, not dropped";
}

TEST(CsvTableImporterTest, AnEmptyStringSettingIsItsDefaultInARuleAndInAMeta)
{
	// KeyColumn's default is "" (the first column). A rule can write it back, and so can a meta below a rule that set it:
	// both resolve, and hash, as a file no rule gave a KeyColumn.
	const test::rules::CRulesTree tree("Порожній ключ");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules(
		"FormatVersion: 1\nRules:\n"
		"  - { Match: \"Keyed/Reset*.csv\", For: DataTable.Csv, Settings: { KeyColumn: \"\" } }\n"   // the first rule that sets a field wins
		"  - { Match: \"Keyed/*.csv\", Importer: DataTable.Csv, Settings: { KeyColumn: Id } }\n"
		"  - { Match: \"Plain/*.csv\", Importer: DataTable.Csv }\n");
	const CMountTable mounts = tree.Resolve();
	CRulesEngine engine(mounts, {});
	std::vector<SDiagnostic> diagnostics;
	const std::shared_ptr<const SScanScope> scope = engine.OpenScope("/Project", diagnostics);
	ASSERT_NE(scope, nullptr);
	EXPECT_TRUE(diagnostics.empty()) << test::rules::DescribeDiagnostics(diagnostics).CStr();
	const auto resolve = [&] (FStringView File, FStringView Meta)
	{
		SMetaParseResult parsed;
		ParseMeta(FString::Format("FormatVersion: 1\nGuid: 5d1e7a3b9c0f42d68e1a2b3c4d5e6f70\n{}", Meta), parsed);
		EXPECT_EQ(parsed.State, EMetaParseState::Ok) << Meta.ToStdString();
		SFileFacts facts;
		facts.Meta = &parsed.Meta;
		return engine.ResolveFile(*scope, File, facts);
	};
	const SEffectiveFileSettings plain = resolve("/Project/Plain/A.csv", "");
	const SEffectiveFileSettings keyed = resolve("/Project/Keyed/A.csv", "");
	const SEffectiveFileSettings reset = resolve("/Project/Keyed/ResetA.csv", "");
	const SEffectiveFileSettings meta = resolve("/Project/Keyed/B.csv", "Settings:\n  KeyColumn: \"\"\n");
	ASSERT_EQ(plain.Importer, CsvImporter());
	EXPECT_EQ(FindSettingValue(keyed.Settings, "KeyColumn"), "Id");
	EXPECT_EQ(FindSettingValue(reset.Settings, "KeyColumn"), "");
	EXPECT_EQ(FindSettingValue(meta.Settings, "KeyColumn"), "") << "the meta's empty text overrides the rule's Id";
	EXPECT_NE(keyed.Settings.AnalyzeHash, plain.Settings.AnalyzeHash);
	EXPECT_EQ(reset.Settings.AnalyzeHash, plain.Settings.AnalyzeHash);
	EXPECT_EQ(meta.Settings.AnalyzeHash, plain.Settings.AnalyzeHash);

	// `validate` reads a meta's value through the same normalisation: the empty text is a value of KeyColumn.
	const SSettingsSchema* schema = CsvImporter()->GetSettings();
	ASSERT_NE(schema, nullptr);
	reflect::CDataTree value;
	ASSERT_TRUE(reflect::ParseYaml("KeyColumn: \"\"\n", value));
	const std::optional<FString> normalised = NormalizeMetaSettingValue(
		value.GetRoot().FindChild("KeyColumn"),
		schema->Fields[static_cast<uint32>(FindSettingsField(*schema, "KeyColumn"))]);
	ASSERT_TRUE(normalised.has_value());
	EXPECT_EQ(*normalised, "");
}

TEST(CsvTableImporterTest, ASettingsDefaultIsWrittenAsTheRulesEngineNormalisesTheValue)
{
	// A default spelled differently from the same value written in a rule would hash apart (a spurious re-analysis once an
	// Analyze-relevant setting of that kind exists): a float by its own shortest spelling, never widened to double first.
	const reflect::CTypeRegistry& registry = reflect::CTypeRegistry::Get();
	const auto type = [&registry] (FStringView Name) -> const reflect::STypeInfo&
	{
		const reflect::STypeInfo* info = registry.Get(registry.Find(Name).Type);
		EXPECT_NE(info, nullptr) << Name.ToStdString();
		return *info;
	};
	const float tenth = 0.1f;
	const double tenthDouble = 0.1;
	const int8 negative = -3;
	const uint32 large = 4000000000u;
	const uint64 huge = 18000000000000000000ull;
	const bool yes = true;
	const FString text("x;y");
	EXPECT_EQ(FormatSettingDefault(type("float"), &tenth), FString("0.1"));
	EXPECT_EQ(FormatSettingDefault(type("double"), &tenthDouble), FString("0.1"));
	EXPECT_EQ(FormatSettingDefault(type("int8"), &negative), FString("-3"));
	EXPECT_EQ(FormatSettingDefault(type("uint32"), &large), FString("4000000000"));
	EXPECT_FALSE(FormatSettingDefault(type("uint64"), &huge).has_value())
		<< "a rule's whole number is an int64: no UInt64 setting";
	EXPECT_EQ(FormatSettingDefault(type("bool"), &yes), FString("true"));
	EXPECT_EQ(FormatSettingDefault(type("string"), &text), FString("x;y"));
	const uint8 linear = 1u;
	const uint8 unnamed = 7u;
	EXPECT_EQ(FormatSettingDefault(type("frt.TextureColorSpace"), &linear), FString("Linear"));
	EXPECT_FALSE(FormatSettingDefault(type("frt.TextureColorSpace"), &unnamed).has_value());

	// The rule engine's spelling of "0.1" for a Double setting is the float default's.
	SSettingsField field;
	field.Name = "Scale";
	field.Kind = ETagType::Double;
	reflect::CDataTree value;
	ASSERT_TRUE(reflect::ParseYaml("Scale: 0.1\n", value));
	EXPECT_EQ(
		NormalizeMetaSettingValue(value.GetRoot().FindChild("Scale"), field),
		FormatSettingDefault(type("float"), &tenth));
}

TEST(CsvTableImporterTest, TheRowTypeSettingRoutesTheTable)
{
	const test::CScopedTestTypes types {
		test::TypeDescOf<csvtest::SNewAmmo>(), test::TypeDescOf<test::documents::SAmmoRow>(),
		test::TypeDescOf<test::documents::SWeaponData>()
	};
	ASSERT_TRUE(types.IsRegistered());
	const CImporterTree tree("Тип рядків");
	tree.Write("Ammo.table.csv", "Key,Rounds\nBox,40\nClip,\n");

	// No RowType: TYPE001, the rows gathered schema-free, and no module could ever route it (no StaleTags).
	const SAnalyzeResult none = AnalyzeCsv(tree, "Ammo.table.csv", {});
	EXPECT_EQ(none.Status, EImportStatus::Analyzed);
	ASSERT_EQ(WithCode(none, Type001).size(), 1u) << Describe(none).CStr();
	EXPECT_EQ(WithCode(none, Type001)[0]->FieldPath, "Settings.RowType");
	EXPECT_TRUE(HasAnyFlags(none.Flags, ERecordFlags::Schemaless));
	EXPECT_FALSE(HasAnyFlags(none.Flags, ERecordFlags::StaleTags));
	ASSERT_EQ(none.SubEntries.size(), 2u);
	EXPECT_EQ(test::importers::FindSubEntry(none, "Box")->SubId, MakeSubId("row:Box"))
		<< "the same RowId whether the row type is known or not";
	EXPECT_EQ(none.PrimaryName, "Ammo") << "the stem ends at the first dot";
	EXPECT_TRUE(HasAnyFlags(none.Flags, ERecordFlags::Primary));

	// A name no module registered (yet): StaleTags too, so the folder's next scan analyzes the file again (the registry's
	// module-load rescan takes Document records only so far).
	const SAnalyzeResult unknown = AnalyzeCsv(tree, "Ammo.table.csv", { { "RowType", "Game.NotYet" } });
	ASSERT_EQ(WithCode(unknown, Type001).size(), 1u);
	EXPECT_TRUE(HasAnyFlags(unknown.Flags, ERecordFlags::Schemaless | ERecordFlags::StaleTags));
	EXPECT_EQ(unknown.SubEntries.size(), 2u);

	// A registered type that is no row type.
	const SAnalyzeResult wrong = AnalyzeCsv(tree, "Ammo.table.csv", { { "RowType", "DocTest.Weapon" } });
	ASSERT_EQ(WithCode(wrong, Type001).size(), 1u);
	EXPECT_TRUE(WithCode(wrong, Type001)[0]->Message.Contains("no row type")) << Describe(wrong).CStr();
	EXPECT_FALSE(HasAnyFlags(wrong.Flags, ERecordFlags::StaleTags));

	// A former type name routes to the renamed type, and the record is LoadedThroughRedirect.
	const SAnalyzeResult renamed = AnalyzeCsv(tree, "Ammo.table.csv", { { "RowType", "CsvTest.OldAmmo" } });
	EXPECT_TRUE(WithCode(renamed, Type001).empty()) << Describe(renamed).CStr();
	EXPECT_TRUE(renamed.bThroughRedirect);
	ASSERT_EQ(renamed.SubEntries.size(), 2u);
	EXPECT_EQ(renamed.SubEntries[0].Type, test::CScopedTestTypes::Find<csvtest::SNewAmmo>());
	EXPECT_EQ(FindTag(*test::importers::FindSubEntry(renamed, "Clip"), "Rounds")->Value.AsInt64(), 30);

	// KeyColumn picks the key by name; the other columns are the fields, wherever the key column stands.
	tree.Write("Keyed.csv", "Rounds,Name\n12,Small\n24,Large\n");
	const SAnalyzeResult keyed =
		AnalyzeCsv(tree, "Keyed.csv", { { "RowType", "CsvTest.NewAmmo" }, { "KeyColumn", "Name" } });
	EXPECT_TRUE(keyed.Diagnostics.empty()) << Describe(keyed).CStr();
	ASSERT_NE(test::importers::FindSubEntry(keyed, "Large"), nullptr);
	EXPECT_EQ(FindTag(*test::importers::FindSubEntry(keyed, "Large"), "Rounds")->Value.AsInt64(), 24);
}

TEST(CsvTableImporterTest, ARowRenamedInTheMetaKeepsItsOldRowId)
{
	const test::CScopedTestTypes types { test::TypeDescOf<csvtest::SNewAmmo>() };
	const CImporterTree tree("Перейменований рядок");
	tree.Write("Loot.csv", "Key,Rounds\nGold,1\nSilver,2\n");
	SAnalyzeResult result = AnalyzeCsv(tree, "Loot.csv", { { "RowType", "CsvTest.NewAmmo" } });
	ASSERT_EQ(result.Status, EImportStatus::Analyzed) << Describe(result).CStr();
	SMetaParseResult meta;
	ParseMeta(
		"FormatVersion: 1\nGuid: 5d1e7a3b9c0f42d68e1a2b3c4d5e6f70\nSubAssets:\n  Renamed:\n    \"row:Gold\": \"row:GoldPile\"\n",
		meta);
	ASSERT_EQ(meta.State, EMetaParseState::Ok);
	const CMountTable mounts = tree.Resolve();
	const std::optional<SAnalyzeInput> input = SAnalyzeInput::FromMount(*mounts.Find("Project"), "/Project/Loot.csv");
	ASSERT_TRUE(input.has_value());
	ApplySubAssetOverrides(result, *input, meta.Meta, "Content/Loot.csv.meta");
	EXPECT_TRUE(result.Diagnostics.empty()) << Describe(result).CStr();
	EXPECT_EQ(test::importers::FindSubEntry(result, "Gold")->SubId, MakeSubId("row:GoldPile"))
		<< "the renamed row keeps the old key's id";
	EXPECT_EQ(test::importers::FindSubEntry(result, "Silver")->SubId, MakeSubId("row:Silver"));
}


// ---------------- In the registry ----------------


namespace
{
SAssetRegistryDesc MakeRegistryDesc (const test::rules::CRulesTree& Tree, jobs::CWorkerPool& Pool)
{
	SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const CMountTable>(Tree.Resolve());
	desc.Pool = &Pool;
	return desc;
}

bool Settle (jobs::CWorkerPool& Pool, CAssetRegistry& Registry)
{
	return test::WaitUntil([&]
	{
		Pool.PumpCompletions();
		Registry.Pump();
		return Registry.IsIdle();
	}, std::chrono::seconds(60));
}

constexpr FStringLiteral MetaHead = "FormatVersion: 1\nGuid: ";

FString MakeMeta (FStringView Guid, FStringView Rest = {})
{
	return FString::Format("{}{}\n{}", MetaHead.View(), Guid, Rest);
}

ERecordFlags GetFlags (const CRegistryView& View, SRecordId Record)
{
	SAssetData data;
	return View.GetRecord(Record, data) ? data.Flags : ERecordFlags::None;
}

uint32 CountQuery (const CRegistryView& View, FStringView Query)
{
	std::vector<SRecordId> records;
	SDiagnostic error;
	const std::optional<uint32> count = View.RunText(Query, records, &error);
	EXPECT_TRUE(count.has_value()) << Query.ToStdString() << ": " << error.Message.CStr();
	return count.value_or(0u);
}
}


TEST(CsvTableImporterTest, SettingsEditsReAnalyzeExactlyTheCsvsTheyChange)
{
	const test::CScopedTestTypes types {
		test::TypeDescOf<csvtest::SNewAmmo>(), test::TypeDescOf<test::documents::SAmmoRow>(),
		test::TypeDescOf<test::documents::SWeaponData>()
	};
	ASSERT_TRUE(types.IsRegistered());
	const test::rules::CRulesTree tree("Правки налаштувань CSV");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules(
		"FormatVersion: 1\nRules:\n  - { Match: \"Data/*.csv\", Importer: DataTable.Csv, Settings: { RowType: CsvTest.NewAmmo } }\n");
	tree.WriteProjectContent("Data/A.csv", "Key,Rounds\nBox,40\n");
	tree.WriteProjectContent("Data/B.csv", "Key;Rounds\nTin;7\n");
	tree.WriteProjectContent("Data/C.csv", "Key,Rounds\nBag,3\n");
	tree.WriteProjectContent("Data/A.csv.meta", MakeMeta("a0000000000040008000000000000001").View());
	tree.WriteProjectContent("Data/Rock.png.meta", MakeMeta("a0000000000040008000000000000002").View());
	// A one-pixel PNG is enough for the texture importer to analyze.
	static constexpr uint8 Png[] = {
		0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44, 0x52, 0x00, 0x00,
		0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x06, 0x00, 0x00, 0x00, 0x1F, 0x15, 0xC4, 0x89, 0x00, 0x00, 0x00,
		0x0D, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9C, 0x63, 0xF8, 0xCF, 0xC0, 0xF0, 0x1F, 0x00, 0x05, 0x00, 0x01, 0xFF,
		0x89, 0x99, 0x3D, 0x1D, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82
	};
	test::rules::MakeDirectories(tree.Tree.ProjectContent() / "Data");
	ASSERT_TRUE(platform::WriteFileBytes(tree.Tree.ProjectContent() / "Data" / "Rock.png", Png));

	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	CAssetRegistry registry(MakeRegistryDesc(tree, pool));
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	ASSERT_TRUE(Settle(pool, registry));
	const FString data[] = { FString("/Project/Data") };
	const auto rescan = [&]
	{
		const uint64 before = registry.GetCounters().Analyzed;
		EXPECT_TRUE(registry.ScanPathsSynchronous(data, 60.0));
		EXPECT_TRUE(Settle(pool, registry));
		return registry.GetCounters().Analyzed - before;
	};
	{
		const CRegistryView& view = registry.Live();
		EXPECT_EQ(view.GetImporterName(registry_test::FindRecord(view, "/Project/Data/A.csv")), "DataTable.Csv")
			<< registry_test::Dump(view).CStr();
		EXPECT_EQ(CountQuery(view, "rows table:A"), 1u) << registry_test::Dump(view).CStr();
		EXPECT_EQ(CountQuery(view, "rows Rounds=40"), 1u);
		EXPECT_EQ(CountQuery(view, "is:primary type:frt.DataTable"), 3u);
		EXPECT_EQ(CountQuery(view, "rows table:B"), 0u) << "B is ';'-delimited: one column, no Rounds";
	}
	EXPECT_EQ(rescan(), 0u) << "nothing changed";

	// The meta's KeyColumn, then its RowType: each analyzes A alone.
	tree.WriteProjectContent(
		"Data/A.csv.meta", MakeMeta("a0000000000040008000000000000001", "Settings:\n  KeyColumn: Key\n").View());
	EXPECT_EQ(rescan(), 1u);
	tree.WriteProjectContent(
		"Data/A.csv.meta",
		MakeMeta("a0000000000040008000000000000001", "Settings:\n  KeyColumn: Key\n  RowType: CsvTest.OldAmmo\n")
			.View());
	EXPECT_EQ(rescan(), 1u);
	EXPECT_TRUE(HasAnyFlags(
		GetFlags(registry.Live(), registry_test::FindRecord(registry.Live(), "/Project/Data/A.csv")),
		ERecordFlags::LoadedThroughRedirect));

	// A folder rule that changes B's delimiter analyzes B alone, and B's row reads.
	tree.WriteProjectContent(
		"Data/Assets.yml",
		"FormatVersion: 1\nRules:\n  - { Match: \"B.csv\", For: DataTable.Csv, Settings: { Delimiter: \";\" } }\n");
	EXPECT_EQ(rescan(), 1u);
	EXPECT_EQ(CountQuery(registry.Live(), "rows Rounds=7"), 1u) << registry_test::Dump(registry.Live()).CStr();

	// A texture settings edit, in the meta and in the folder rules, analyzes the texture alone (since M8 every texture
	// setting is Analyze-relevant, decision 25), and no CSV.
	tree.WriteProjectContent(
		"Data/Rock.png.meta", MakeMeta("a0000000000040008000000000000002", "Settings:\n  ColorSpace: Linear\n").View());
	EXPECT_EQ(rescan(), 1u);
	tree.WriteProjectContent(
		"Data/Assets.yml",
		"FormatVersion: 1\nRules:\n  - { Match: \"B.csv\", For: DataTable.Csv, Settings: { Delimiter: \";\" } }\n"
		"  - { Match: \"*.png\", For: Texture, Settings: { MaxSize: 64 } }\n");
	EXPECT_EQ(rescan(), 1u);
	registry.ShutDown();
}

// A CSV table names its row type in its settings, so it waits for a module as a document does: analyzed while no module
// registered CsvTest.LateAmmo (TYPE001, rows schema-free, Schemaless | StaleTags), it is analyzed again when a module
// load registers the type, and its rows then carry the row type's tags.
TEST(CsvTableImporterTest, ACsvWaitingForItsRowTypeIsAnalyzedAgainWhenAModuleRegistersIt)
{
	const test::rules::CRulesTree tree("CSV чекає на тип");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules(
		"FormatVersion: 1\nRules:\n  - { Match: \"Data/*.csv\", Importer: DataTable.Csv, Settings: { RowType: CsvTest.LateAmmo } }\n");
	tree.WriteProjectContent("Data/Late.csv", "Key,Rounds\nBox,40\n");
	tree.WriteProjectContent("Data/Late.csv.meta", MakeMeta("a0000000000040008000000000000003").View());
	const reflect::TypeId before = reflect::CTypeRegistry::Get().Find("CsvTest.LateAmmo").Type;
	ASSERT_TRUE(before == reflect::InvalidTypeId || !reflect::CTypeRegistry::Get().IsBound(before))
		<< "the row type must not be registered yet";

	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	CAssetRegistry registry(MakeRegistryDesc(tree, pool));
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	ASSERT_TRUE(Settle(pool, registry));
	{
		const CRegistryView& view = registry.Live();
		const SRecordId table = registry_test::FindRecord(view, "/Project/Data/Late.csv");
		EXPECT_EQ(view.GetImporterName(table), "DataTable.Csv") << registry_test::Dump(view).CStr();
		EXPECT_TRUE(HasAnyFlags(GetFlags(view, table), ERecordFlags::Schemaless | ERecordFlags::StaleTags))
			<< registry_test::Dump(view).CStr();
		EXPECT_EQ(CountQuery(view, "rows table:Late"), 1u) << "no row type: the row is kept schema-free";
	}
	const uint64 analyzed = registry.GetCounters().Analyzed;

	const test::CScopedTestTypes types { test::TypeDescOf<csvtest::SLateAmmo>() };
	ASSERT_TRUE(types.IsRegistered());
	const uint16 changed[] = { test::CScopedTestTypes::Find<csvtest::SLateAmmo>() };
	platform::NotifyModuleLoaded(platform::SModuleLoadInfo { types.GetImage(), changed });
	ASSERT_TRUE(Settle(pool, registry));
	{
		const CRegistryView& view = registry.Live();
		const SRecordId table = registry_test::FindRecord(view, "/Project/Data/Late.csv");
		EXPECT_EQ(registry.GetCounters().Analyzed - analyzed, 1u);
		EXPECT_FALSE(HasAnyFlags(GetFlags(view, table), ERecordFlags::Schemaless | ERecordFlags::StaleTags))
			<< registry_test::Dump(view).CStr();
		EXPECT_EQ(CountQuery(view, "rows Rounds=40"), 1u) << registry_test::Dump(view).CStr();
	}
	registry.ShutDown();
}

// A problem of a setting names the file a person edits to fix it, not line 0 of the CSV: the meta, at the key's line,
// when the meta sets it (a Delimiter the codec cannot read with, a KeyColumn the header lacks, a RowType no type has);
// the resolver's provenance when it kept one (explain's resolution); and the CSV, saying how to find the rule, when
// neither does (a scan's resolution keeps no provenance).
TEST(CsvTableImporterTest, ASettingsProblemNamesTheFileThatSetsTheSetting)
{
	const test::CScopedTestTypes types {
		test::TypeDescOf<test::documents::SAmmoRow>(), test::TypeDescOf<test::documents::SWeaponData>()
	};
	const CImporterTree tree("Джерело налаштування");
	tree.Write("Data/Ammo.csv", "Key,Damage\nA,1\n");
	tree.Write(
		"Data/Ammo.csv.meta", MakeMeta("a0000000000040008000000000000011", "Settings:\n  Delimiter: \";;\"\n").View());
	tree.Write("Data/Keyed.csv", "Key,Damage\nA,1\n");
	tree.Write(
		"Data/Keyed.csv.meta", MakeMeta("a0000000000040008000000000000012", "Settings:\n  KeyColumn: Id\n").View());
	tree.Write("Data/Typed.csv", "Key,Damage\nA,1\n");
	tree.Write(
		"Data/Typed.csv.meta",
		MakeMeta("a0000000000040008000000000000013", "Settings:\n  RowType: CsvTest.NoSuchRow\n").View());
	tree.Write("Data/Ruled.csv", "Key,Damage\nA,1\n");
	const auto only = [] (const SAnalyzeResult& Result, uint32 Code) -> SDiagnostic
	{
		const std::vector<const SDiagnostic*> found = WithCode(Result, Code);
		EXPECT_EQ(found.size(), 1u) << Describe(Result).CStr();
		return found.empty() ? SDiagnostic {} : *found[0];
	};

	const SDiagnostic delimiter =
		only(AnalyzeCsv(tree, "Data/Ammo.csv", { { "RowType", "DocTest.AmmoRow" }, { "Delimiter", ";;" } }), Data008);
	EXPECT_EQ(delimiter.FieldPath, "Settings.Delimiter");
	EXPECT_EQ(delimiter.Subject, "/Project/Data/Ammo.csv");
	EXPECT_EQ(delimiter.File, "Content/Data/Ammo.csv.meta");
	EXPECT_EQ(delimiter.Line, 4u);
	EXPECT_EQ(delimiter.Column, 3u);

	const SDiagnostic key =
		only(AnalyzeCsv(tree, "Data/Keyed.csv", { { "RowType", "DocTest.AmmoRow" }, { "KeyColumn", "Id" } }), Data008);
	EXPECT_EQ(key.FieldPath, "Settings.KeyColumn");
	EXPECT_EQ(key.File, "Content/Data/Keyed.csv.meta");
	EXPECT_EQ(key.Line, 4u);

	const SDiagnostic rowType =
		only(AnalyzeCsv(tree, "Data/Typed.csv", { { "RowType", "CsvTest.NoSuchRow" } }), Type001);
	EXPECT_EQ(rowType.FieldPath, "Settings.RowType");
	EXPECT_EQ(rowType.File, "Content/Data/Typed.csv.meta");
	EXPECT_EQ(rowType.Line, 4u);

	// No meta sets it: a rule (or the default) does, which a scan does not trace, so the CSV stays named and says how.
	const SDiagnostic ruled =
		only(AnalyzeCsv(tree, "Data/Ruled.csv", { { "RowType", "DocTest.AmmoRow" }, { "Delimiter", ";;" } }), Data008);
	EXPECT_EQ(ruled.File, "Content/Data/Ruled.csv");
	EXPECT_TRUE(ruled.Message.Contains("assets explain /Project/Data/Ruled.csv")) << ruled.Message.CStr();

	// The resolver's provenance, when it kept one, names the rule file and line.
	SEffectiveFileSettings traced =
		MakeSettings(CsvImporter(), { { "RowType", "DocTest.AmmoRow" }, { "Delimiter", ";;" } });
	const int32 field = FindSettingsField(*traced.Settings.Table, "Delimiter");
	ASSERT_GE(field, 0);
	traced.Settings.Values[static_cast<uint32>(field)].Source = SProvenance { FString("Config/Assets.yml"), 7u, 0 };
	const SDiagnostic fromRule = only(AnalyzeWith(tree, "Data/Ruled.csv", traced), Data008);
	EXPECT_EQ(fromRule.File, "Config/Assets.yml");
	EXPECT_EQ(fromRule.Line, 7u);
}
