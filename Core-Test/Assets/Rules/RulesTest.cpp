// The rules engine (Assets/Pipeline/Rules.h, design §3.5, §5.4 step 3, §13.4 RULE001/RULE002): rule files parse into
// the normalised entries list-rules shows, with a RulesHash that ignores comments and layout; every error is RULE001
// with file, line and column, and rejects the whole file; per file, membership, importer, settings, cook rule, chunk
// and labels follow the precedence of §3.5.2/§3.5.4 (deepest folder file first, first set wins per field, Final,
// presets resolved innermost-first, Targets blocks, Type/Label selectors that never touch Analyze); scoping keeps
// project, plugin and engine rules apart; a malformed file keeps the last good rules; Types, Validation, RULE002
// and Rules.cache behave as documented; and (M9c decision 31) a rule's or a preset's settings reach every file whose
// settings table is theirs or derives from it, never the other way.
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <thread>
#include <vector>

#include "RulesTestUtils.h"

#include "Assets/AssetTypes.h"
#include "Assets/Discovery/MountScanner.h"
#include "Assets/Meta/MetaTypes.h"
#include "Assets/MountPaths.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Jobs/WorkerPool.h"
#include "Platform/Platform.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/ScopedTestTypes.h"
#include "Reflect/TypeRegistry.h"


// Reflected types for the Types lists (M5): a base, a type derived from it, and an unrelated one.
namespace rulestypes
{
struct SItem
{
	int32 Price = 1;
};


struct SSword : SItem
{
	int32 Edge = 2;
};


struct SShield
{
	int32 Block = 3;
};


// A second type whose short name is Item.
struct SOtherItem
{
	int32 Weight = 4;
};
}


FRT_DECLARE_TYPE(rulestypes::SItem, "RulesTest.Item");
FRT_DECLARE_TYPE(rulestypes::SSword, "RulesTest.Sword");
FRT_DECLARE_TYPE(rulestypes::SShield, "RulesTest.Shield");
FRT_REFLECT_STRUCT(rulestypes::SItem, meta::DataAsset)
	FRT_FIELD(Price)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(rulestypes::SSword, meta::DataAsset, meta::Base<rulestypes::SItem>())
	FRT_FIELD(Edge)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(rulestypes::SShield, meta::DataAsset)
	FRT_FIELD(Block)
FRT_REFLECT_END()
FRT_DECLARE_TYPE(rulestypes::SOtherItem, "RulesOther.Item");
FRT_REFLECT_STRUCT(rulestypes::SOtherItem, meta::DataAsset)
	FRT_FIELD(Weight)
FRT_REFLECT_END()


// A settings type whose fields are not all Analyze-relevant: Mode is, Lod is not. Model.Gltf's frt.GltfSettings was this
// case until M9a made every field of it relevant (decision 11); no Core importer's settings type is one since.
namespace rulestypes
{
struct SPartlySettings
{
	frt::FString Mode = frt::FString("Plain");
	frt::FString Lod;
};
}


FRT_DECLARE_TYPE(rulestypes::SPartlySettings, "RulesTest.PartlySettings");
FRT_REFLECT_STRUCT(rulestypes::SPartlySettings, meta::ImporterSettings)
	FRT_FIELD(Mode, meta::AnalyzeRelevant)
	FRT_FIELD(Lod)
FRT_REFLECT_END()


// Settings types two levels deep (M9c decision 31's derived matching): Leaf derives from Mid, which derives from Base.
namespace rulestypes
{
struct SBaseSettings
{
	frt::FString Shape;
};


struct SMidSettings : SBaseSettings
{
	frt::FString Colour;
};


struct SLeafSettings : SMidSettings
{
	frt::FString Finish;
};
}


FRT_DECLARE_TYPE(rulestypes::SBaseSettings, "RulesTest.BaseSettings");
FRT_DECLARE_TYPE(rulestypes::SMidSettings, "RulesTest.MidSettings");
FRT_DECLARE_TYPE(rulestypes::SLeafSettings, "RulesTest.LeafSettings");
FRT_REFLECT_STRUCT(rulestypes::SBaseSettings, meta::ImporterSettings)
	FRT_FIELD(Shape, meta::AnalyzeRelevant)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(rulestypes::SMidSettings, meta::ImporterSettings, meta::Base<rulestypes::SBaseSettings>())
	FRT_FIELD(Colour, meta::AnalyzeRelevant)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(rulestypes::SLeafSettings, meta::ImporterSettings, meta::Base<rulestypes::SMidSettings>())
	FRT_FIELD(Finish, meta::AnalyzeRelevant)
FRT_REFLECT_END()

using namespace frt;
using namespace frt::assets;
using frt::test::rules::CountCode;
using frt::test::rules::CRulesTree;
using frt::test::rules::DescribeDiagnostics;
using frt::test::rules::FindProvenance;
using frt::test::rules::FindSetting;


namespace
{
SRuleFileOrigin MountOrigin (FStringView Mount = "Project")
{
	return SRuleFileOrigin {
		FString(Mount), JoinMountPath(Mount, FStringView()), FString("Config/Assets.yml"), ERuleFileLevel::Mount
	};
}

SRuleFileOrigin FolderOrigin (FStringView FolderMountPath = "/Project/Art")
{
	return SRuleFileOrigin {
		FString("Project"), FString(FolderMountPath), FString("Content/Art/Assets.yml"), ERuleFileLevel::Folder
	};
}

std::shared_ptr<const CRuleFile> Parse (
	FStringView Text,
	std::vector<SDiagnostic>& OutDiagnostics,
	const SRuleFileOrigin& Origin = MountOrigin())
{
	return CRuleFile::Parse(Text, Origin, OutDiagnostics);
}

// The diagnostics of a text that must fail, each RULE001 with the origin's file and subject.
std::vector<SDiagnostic> ParseErrors (FStringView Text, const SRuleFileOrigin& Origin = MountOrigin())
{
	std::vector<SDiagnostic> diagnostics;
	const std::shared_ptr<const CRuleFile> file = CRuleFile::Parse(Text, Origin, diagnostics);
	EXPECT_EQ(file, nullptr) << Text.GetData();
	for (const SDiagnostic& diagnostic : diagnostics)
	{
		EXPECT_EQ(diagnostic.Code, Rule001);
		EXPECT_EQ(diagnostic.Severity, ESeverity::Error);
		EXPECT_EQ(diagnostic.File, Origin.File);
		EXPECT_EQ(diagnostic.Subject, Origin.FolderMountPath);
	}
	return diagnostics;
}

bool HasError (std::span<const SDiagnostic> Diagnostics, uint32 Line, FStringView Needle)
{
	return std::any_of(
		Diagnostics.begin(), Diagnostics.end(),
		[&] (const SDiagnostic& Diagnostic) { return Diagnostic.Line == Line && Diagnostic.Message.Contains(Needle); });
}

// The §3.5.3 project example, minus nothing: every section a mount file may hold.
constexpr FStringLiteral FullExample = R"(# <project>/Config/Assets.yml
FormatVersion: 1

Scan:
  Include: [ "**" ]
  Exclude:
    - "**/Reference/**"
    - "Docs/**"
  Quiet:
    - "license.txt"
    - "*.md"
  Raw:
    - "Data/Raw/**"
    - "Text/**/*.json"

Importers:
  Exclude: [ ]

Types:
  Include: [ ]
  Exclude: [ Game.DebugData ]

Presets:
  Texture/Color:  { ColorSpace: Srgb,   Mips: Box,  Compression: None }
  Texture/Normal: { ColorSpace: Normal, Mips: Box,  Compression: None }
  Texture/Mask:   { ColorSpace: Linear, Mips: Box,  Compression: None }
  Texture/UI:     { ColorSpace: Srgb,   Mips: None, Compression: None, MaxSize: 1024 }
  Model.Gltf/Static: { Hierarchy: Flatten, Tangents: Generate, ScaleFactor: 1.0 }

Rules:
  - Match: "UI/**/*.{png,tga}"
    Preset: Texture/UI
    Labels: [ UI ]
  - Match: [ "*_n.*", "*_normal.*", "*Normal*.png" ]
    Preset: Texture/Normal
  - Match: [ "*_orm.*", "*_mr.*", "*_rough*.*" ]
    Preset: Texture/Mask
  - Match: "Models/Sponza/textures/*.jpg"
    For: Texture
    Settings: { MaxSize: 2048 }
  - Match: "Data/**/*.table.csv"
    Importer: DataTable.Csv
  - Match: "Audio/**"
    Targets:
      Win64-Headless: { Cook: Never }
  - Match: "Debug/**"
    Cook: DevelopmentOnly
  - Match: "Maps/Test/**"
    Cook: EditorOnly
  - Match: "Levels/Desert/**"
    Chunk: 1
  - Match: "Data/Legacy/**"
    Cook: Never
    Final: true
  - Type: frt.Texture
    Label: Prototype
    Cook: DevelopmentOnly
  - Match: "**/*.{png,jpg,jpeg,tga,psd,kra}"
    Preset: Texture/Color
  - Match: "**/*.{gltf,glb}"
    Preset: Model.Gltf/Static

PrimaryAssetTypes:
  - Type: Weapon
    Directories: [ "Data/Weapons/**" ]
    Cook: Always
  - Type: DataTable
    Directories: [ "Data/**" ]
    Cook: Always

Cook:
  Mode: AllIncluded
  Roots: [ ]
  PathLookup: true
  CookedTags:
    frt.Texture: [ Width, Height ]
  Targets: [ Win64-D3D12, Win64-Headless ]
  ContentId: 9c41e2a07b5d4f18a3c6d0e2f4b6a8c1
  ContentVersion: 1

Safety:
  AutoRepairMetas: true
  DerivedAutoGuids: true
  AutoResolveDuplicates: true
  OrphanPairing: true
  BuilderSourceGuard: true
  IdLedger: false
  GuestProcesses: false

Validation:
  TYPE003: Warning
  REF010: Info
  Naming:
    - { Type: frt.Texture,  Pattern: "T_*" }
)";

const SRuleListEntry* FindEntry (const CRuleFile& File, FStringView Kind, uint32 Nth = 0u)
{
	for (const SRuleListEntry& entry : File.GetEntries())
	{
		if (entry.Kind == Kind && Nth-- == 0u)
		{
			return &entry;
		}
	}
	return nullptr;
}
}


TEST(RulesParse, TheSpecsFullExampleParsesIntoNormalisedEntries)
{
	std::vector<SDiagnostic> diagnostics;
	const std::shared_ptr<const CRuleFile> file = Parse(FullExample, diagnostics);
	ASSERT_NE(file, nullptr) << DescribeDiagnostics(diagnostics).CStr();
	EXPECT_TRUE(diagnostics.empty());
	EXPECT_NE(file->GetRulesHash(), 0u);

	const SRuleListEntry* exclude = FindEntry(*file, "Scan.Exclude", 1u);
	ASSERT_NE(exclude, nullptr);
	EXPECT_EQ(exclude->Text, "\"Docs/**\"");
	EXPECT_EQ(exclude->Line, 8u);

	const SRuleListEntry* types = FindEntry(*file, "Types.Exclude");
	ASSERT_NE(types, nullptr);
	EXPECT_EQ(types->Text, "\"Game.DebugData\"") << "a game type is kept as written until reflection knows it";

	const SRuleListEntry* ui = FindEntry(*file, "Preset", 3u);
	ASSERT_NE(ui, nullptr);
	EXPECT_EQ(ui->Text, "\"Texture/UI\": { ColorSpace: Srgb, Mips: None, Compression: None, MaxSize: 1024 }");
	const SRuleListEntry* gltf = FindEntry(*file, "Preset", 4u);
	ASSERT_NE(gltf, nullptr);
	EXPECT_EQ(gltf->Text, "\"Model.Gltf/Static\": { Hierarchy: Flatten, Tangents: Generate, ScaleFactor: 1 }");

	const SRuleListEntry* first = FindEntry(*file, "Rule", 0u);
	ASSERT_NE(first, nullptr);
	EXPECT_EQ(first->RuleIndex, 0);
	EXPECT_EQ(first->Text, "{ Match: [ \"UI/**/*.{png,tga}\" ], Preset: \"Texture/UI\", Labels: [ \"UI\" ] }");
	const SRuleListEntry* sponza = FindEntry(*file, "Rule", 3u);
	ASSERT_NE(sponza, nullptr);
	EXPECT_EQ(
		sponza->Text, "{ Match: [ \"Models/Sponza/textures/*.jpg\" ], For: Texture, Settings: { MaxSize: 2048 } }");
	const SRuleListEntry* audio = FindEntry(*file, "Rule", 5u);
	ASSERT_NE(audio, nullptr);
	EXPECT_EQ(audio->Text, "{ Match: [ \"Audio/**\" ], Targets: { Win64-Headless: { Cook: Never } } }");
	const SRuleListEntry* legacy = FindEntry(*file, "Rule", 9u);
	ASSERT_NE(legacy, nullptr);
	EXPECT_EQ(legacy->Text, "{ Match: [ \"Data/Legacy/**\" ], Cook: Never, Final: true }");
	const SRuleListEntry* prototype = FindEntry(*file, "Rule", 10u);
	ASSERT_NE(prototype, nullptr);
	EXPECT_EQ(prototype->Text, "{ Type: frt.Texture, Label: \"Prototype\", Cook: DevelopmentOnly }");
	EXPECT_EQ(FindEntry(*file, "Rule", 13u), nullptr);

	ASSERT_NE(FindEntry(*file, "Cook.CookedTags"), nullptr);
	EXPECT_EQ(FindEntry(*file, "Cook.CookedTags")->Text, "frt.Texture: [ Width, Height ]");
	EXPECT_EQ(FindEntry(*file, "Cook.Targets")->Text, "[ Win64-D3D12, Win64-Headless ]");
	EXPECT_EQ(FindEntry(*file, "Validation", 1u)->Text, "REF010: Info");
	EXPECT_EQ(FindEntry(*file, "Validation.Naming")->Text, "{ Type: frt.Texture, Pattern: \"T_*\" }");
	EXPECT_EQ(FindEntry(*file, "Safety", 6u)->Text, "GuestProcesses: false");
	// M5: DataTable names Core's reflected frt.DataTable now, so it is written canonically.
	EXPECT_EQ(
		FindEntry(*file, "PrimaryAssetTypes", 1u)->Text,
		"{ Type: frt.DataTable, Directories: [ \"Data/**\" ], Cook: Always }");
}

TEST(RulesParse, TheRulesHashIgnoresCommentsLayoutAndLinesButNotRules)
{
	constexpr FStringLiteral Base =
		"FormatVersion: 1\nScan:\n  Exclude: [ \"Docs/**\" ]\nRules:\n  - { Match: \"*.png\", Cook: Never }\n";
	constexpr FStringLiteral Reformatted =
		"# a comment\n\nFormatVersion: 1   # trailing\n\nScan:\n  Exclude:\n    - 'Docs/**'\n"
		"Rules:\n  - Match: \"*.png\"\n    Cook: never\n";
	constexpr FStringLiteral Changed =
		"FormatVersion: 1\nScan:\n  Exclude: [ \"Docs/**\" ]\nRules:\n  - { Match: \"*.png\", Cook: Always }\n";
	std::vector<SDiagnostic> diagnostics;
	const auto base = Parse(Base, diagnostics);
	const auto reformatted = Parse(Reformatted, diagnostics);
	const auto changed = Parse(Changed, diagnostics);
	ASSERT_TRUE(base && reformatted && changed) << DescribeDiagnostics(diagnostics).CStr();
	EXPECT_EQ(base->GetRulesHash(), reformatted->GetRulesHash());
	EXPECT_NE(base->GetRulesHash(), changed->GetRulesHash());
	EXPECT_NE(FindEntry(*base, "Rule")->Line, FindEntry(*reformatted, "Rule")->Line);

	// A file of comments only has rules (none) and a hash; that hash is not 0.
	const auto empty = Parse("# nothing yet\n", diagnostics);
	ASSERT_NE(empty, nullptr);
	EXPECT_TRUE(empty->GetEntries().empty());
	EXPECT_NE(empty->GetRulesHash(), 0u);
}

TEST(RulesParse, EveryErrorIsARule001WithItsPositionAndRejectsTheFile)
{
	const std::vector<SDiagnostic> errors = ParseErrors(
		"FormatVersion: 1\n"                                      // 1
		"Scan:\n"                                                 // 2
		"  Exclude: [ \"[unclosed\" ]\n"                          // 3 bad glob
		"  Ignore: [ \"x\" ]\n"                                   // 4 unknown key
		"Importers:\n"                                            // 5
		"  Exclude: [ Model.Gltff ]\n"                            // 6 unknown importer
		"Presets:\n"                                              // 7
		"  Texture/Bad: { ColorSpace: Purple, MaxSize: big }\n"   // 8 bad enum value, bad int
		"  Nope/Bad: { }\n"                                       // 9 unknown importer
		"  Raw/Bad: { }\n"                                        // 10 importer without settings
		"Rules:\n"                                                // 11
		"  - Match: \"*.png\"\n"                                  // 12
		"    Final: yes\n"                                        // 13 not a bool
		"    Colour: Red\n"                                       // 14 unknown rule key
		"  - Match: \"*.png\"\n"                                  // 15
		"    Settings: { MaxSize: 1 }\n"                          // 16 Settings without For
		"  - Type: frt.Textur\n"                                  // 17 unknown engine type
		"  - Type: frt.Texture\n"                                 // 18
		"    Importer: Raw\n"                                     // 19 a Type rule cannot set Importer
		"  - Match: \"*.ogg\"\n"                                  // 20
		"    Targets: { Win32: { Cook: Never } }\n"               // 21 unknown target
		"  - Match: \"*.ogg\"\n"                                  // 22
		"    Cook: Sometimes\n"                                   // 23 unknown cook rule
		"    Chunk: 70000\n"                                      // 24 out of range
		"Validation:\n"                                           // 25
		"  ref010: Info\n"                                        // 26 not a code
		"  REF010: Loud\n"                                        // 27 not a severity
		"Extras: 1\n");                                           // 28 unknown section
	const std::pair<uint32, FStringView> expected[] = {
		{ 3u, "bad glob" },
		{ 4u, "unknown key 'Ignore'" },
		{ 6u, "unknown importer 'Model.Gltff'" },
		{ 8u, "'Purple' is not a ColorSpace value" },
		{ 8u, "MaxSize must be a whole number" },
		{ 9u, "unknown importer 'Nope'" },
		{ 10u, "has no settings" },
		{ 13u, "Final must be true or false" },
		{ 14u, "unknown key 'Colour'" },
		{ 16u, "Settings need 'For: <Importer>'" },
		{ 17u, "unknown engine type 'frt.Textur'" },
		{ 19u, "cannot set Importer" },
		{ 21u, "unknown platform or target 'Win32'" },
		{ 23u, "'Sometimes' is not a cook rule" },
		{ 24u, "Chunk must be between 0 and 65535" },
		{ 26u, "'ref010' is not a diagnostic code" },
		{ 27u, "'Loud' is not a severity" },
		{ 28u, "unknown section 'Extras'" },
	};
	for (const auto& [line, needle] : expected)
	{
		EXPECT_TRUE(HasError(errors, line, needle))
			<< "line " << line << ": " << needle.GetData() << DescribeDiagnostics(errors).CStr();
	}
	EXPECT_EQ(errors.size(), std::size(expected)) << DescribeDiagnostics(errors).CStr();
	for (const SDiagnostic& error : errors)
	{
		EXPECT_GT(error.Column, 0u) << error.Message.CStr();
	}
}

TEST(RulesParse, VersionsSyntaxAndShapeAreChecked)
{
	EXPECT_TRUE(HasError(ParseErrors("Scan: { Exclude: [ \"a\" ] }\n"), 1u, "FormatVersion is missing"));
	EXPECT_TRUE(HasError(ParseErrors("FormatVersion: 2\n"), 1u, "unsupported FormatVersion 2"));
	EXPECT_TRUE(HasError(ParseErrors("FormatVersion: 1\nRules: { Match: x }\n"), 2u, "Rules must be a list"));
	EXPECT_TRUE(HasError(ParseErrors("- FormatVersion: 1\n"), 1u, "a map of sections"));
	const std::vector<SDiagnostic> yaml = ParseErrors("FormatVersion: 1\nScan:\n  Exclude: [ **/x ]\n");
	ASSERT_EQ(yaml.size(), 1u);
	EXPECT_TRUE(yaml[0].Message.StartsWith("not valid YAML")) << yaml[0].Message.CStr();
	EXPECT_EQ(yaml[0].Line, 3u);
	const std::vector<SDiagnostic> merged =
		ParseErrors("FormatVersion: 1\n<<<<<<< HEAD\nScan: {}\n=======\nRules: []\n>>>>>>> гілка\n");
	ASSERT_EQ(merged.size(), 1u);
	EXPECT_EQ(merged[0].Message, "has merge conflicts (line 2)") << "what the parser says is about neither side";
	EXPECT_EQ(merged[0].Line, 2u);
}

TEST(RulesParse, FolderFilesTakeNoMountSectionsAndNoMountPrefixes)
{
	const SRuleFileOrigin folder = FolderOrigin();
	const std::vector<SDiagnostic> errors = ParseErrors(
		"FormatVersion: 1\n"
		"Scan:\n"
		"  Exclude: [ \"/Project/Scans/**\" ]\n"
		"Cook:\n"
		"  Mode: AllIncluded\n"
		"Safety: { IdLedger: true }\n"
		"PrimaryAssetTypes: [ ]\n",
		folder);
	EXPECT_TRUE(HasError(errors, 3u, "cannot use the mount prefix '/Project/'"));
	EXPECT_TRUE(HasError(errors, 4u, "mount-level section 'Cook'"));
	EXPECT_TRUE(HasError(errors, 6u, "mount-level section 'Safety'"));
	EXPECT_TRUE(HasError(errors, 7u, "mount-level section 'PrimaryAssetTypes'"));
	EXPECT_EQ(errors.size(), 4u) << DescribeDiagnostics(errors).CStr();

	// A leading '/' that names no mount just anchors the pattern to the folder.
	std::vector<SDiagnostic> diagnostics;
	EXPECT_NE(Parse("FormatVersion: 1\nScan: { Exclude: [ \"/Scans/**\" ] }\n", diagnostics, folder), nullptr)
		<< DescribeDiagnostics(diagnostics).CStr();
}

TEST(RulesParse, AMountFileReachesOnlyItsOwnMountButTheEngineFileAnyMount)
{
	EXPECT_TRUE(HasError(
		ParseErrors("FormatVersion: 1\nScan: { Exclude: [ \"/Engine/Fonts/**\" ] }\n"), 2u, "never to /Engine"));
	EXPECT_TRUE(HasError(
		ParseErrors("FormatVersion: 1\nRules: [ { Match: \"/Plugin.Foo/**\", Cook: Never } ]\n"), 2u,
		"never to /Plugin.Foo"));
	std::vector<SDiagnostic> diagnostics;
	EXPECT_NE(Parse("FormatVersion: 1\nScan: { Exclude: [ \"/Project/Docs/**\" ] }\n", diagnostics), nullptr)
		<< DescribeDiagnostics(diagnostics).CStr();
	EXPECT_NE(
		Parse(
			"FormatVersion: 1\nScan: { Exclude: [ \"/Engine/Shaders/**\", \"/Project/Docs/**\", \"/Plugin.Foo/X/**\" ] }\n",
			diagnostics, MountOrigin("Engine")),
		nullptr)
		<< DescribeDiagnostics(diagnostics).CStr();

	// The engine owns the frt. types: its own file may not list one in Cook.CookedTags; a project's may.
	EXPECT_TRUE(HasError(
		ParseErrors("FormatVersion: 1\nCook:\n  CookedTags:\n    frt.Texture: [ Width ]\n", MountOrigin("Engine")), 4u,
		"one of /Engine's own types"));
	EXPECT_TRUE(HasError(
		ParseErrors("FormatVersion: 1\nCook:\n  CookedTags:\n    frt.Texture: [ Depth ]\n"), 4u, "has no tag 'Depth'"));
	EXPECT_TRUE(
		HasError(ParseErrors("FormatVersion: 1\nCook: { Targets: [ Win64 ] }\n"), 2u, "unknown target 'Win64'"));
}

TEST(RulesParse, UnavailableImportersAreNoErrorAndEnumValuesFoldToTheirSpelling)
{
	std::vector<SDiagnostic> diagnostics;
	const auto file = Parse(
		"FormatVersion: 1\nPresets:\n  texture.psd/Flat: { colorspace: linear }\nRules:\n"
		"  - { Match: \"*.csv\", Importer: datatable.csv }\n  - { Match: \"*.blend\", Importer: Model.Blender, Cook: auto }\n",
		diagnostics);
	ASSERT_NE(file, nullptr) << DescribeDiagnostics(diagnostics).CStr();
	EXPECT_EQ(FindEntry(*file, "Preset")->Text, "\"Texture.Psd/Flat\": { ColorSpace: Linear }");
	EXPECT_EQ(FindEntry(*file, "Rule", 0u)->Text, "{ Match: [ \"*.csv\" ], Importer: DataTable.Csv }");
	EXPECT_EQ(FindEntry(*file, "Rule", 1u)->Text, "{ Match: [ \"*.blend\" ], Importer: Model.Blender, Cook: Auto }");
}

TEST(RulesParse, ForMayNameABaseOfTheImportersSettingsAndTheTextKeepsIt)
{
	// M9c decision 31: Model.Blender's frt.BlenderSettings derives from Model.Gltf's frt.GltfSettings, so `For: Model.Gltf`
	// beside `Importer: Model.Blender` is valid - and is kept in the normalised text, since the rule's settings then reach a
	// .gltf too (another table than the importer's): the two rules hash apart. The other way round is RULE001, and so is a
	// Model.Blender field under For: Model.Gltf.
	std::vector<SDiagnostic> diagnostics;
	const auto based = Parse(
		"FormatVersion: 1\nRules:\n  - { Match: \"*.blend\", Importer: Model.Blender, For: Model.Gltf, Settings: { ScaleFactor: 2 } }\n",
		diagnostics);
	ASSERT_NE(based, nullptr) << DescribeDiagnostics(diagnostics).CStr();
	EXPECT_EQ(
		FindEntry(*based, "Rule")->Text,
		"{ Match: [ \"*.blend\" ], For: Model.Gltf, Importer: Model.Blender, Settings: { ScaleFactor: 2 } }");
	const auto own = Parse(
		"FormatVersion: 1\nRules:\n  - { Match: \"*.blend\", Importer: Model.Blender, Settings: { ScaleFactor: 2 } }\n",
		diagnostics);
	ASSERT_NE(own, nullptr) << DescribeDiagnostics(diagnostics).CStr();
	EXPECT_EQ(
		FindEntry(*own, "Rule")->Text,
		"{ Match: [ \"*.blend\" ], Importer: Model.Blender, Settings: { ScaleFactor: 2 } }");
	EXPECT_NE(based->GetRulesHash(), own->GetRulesHash());
	const auto shared = Parse(
		"FormatVersion: 1\nRules:\n  - { Match: \"*.psd\", Importer: Texture.Psd, For: Texture, Settings: { MaxSize: 64 } }\n",
		diagnostics);
	ASSERT_NE(shared, nullptr) << DescribeDiagnostics(diagnostics).CStr();
	EXPECT_EQ(
		FindEntry(*shared, "Rule")->Text, "{ Match: [ \"*.psd\" ], Importer: Texture.Psd, Settings: { MaxSize: 64 } }")
		<< "the importer's own table needs no For:";

	EXPECT_TRUE(HasError(
		ParseErrors(
			"FormatVersion: 1\nRules:\n  - Match: \"*.gltf\"\n    Importer: Model.Gltf\n    For: Model.Blender\n"),
		5u, "For: Model.Blender does not share the settings of the rule's Importer: Model.Gltf"));
	EXPECT_TRUE(HasError(
		ParseErrors(
			"FormatVersion: 1\nRules:\n  - Match: \"*.gltf\"\n    For: Model.Gltf\n    Settings: { Scene: Main }\n"),
		5u, "unknown Model.Gltf setting 'Scene'"));
}


// ---------------- Evaluation ----------------


namespace
{
// The engine over a fresh tree: the rule files written first, then the mount table resolved.
struct SEngineFixture
{
	explicit SEngineFixture (FStringView Name)
		: Tree(Name)
	{}

	CRulesEngine& Start (SRulesOptions Options = {})
	{
		Mounts = Tree.Resolve();
		Engine = std::make_unique<CRulesEngine>(Mounts, std::move(Options));
		return *Engine;
	}

	std::shared_ptr<const SScanScope> Open (FStringView FolderMountPath)
	{
		std::vector<SDiagnostic> diagnostics;
		std::shared_ptr<const SScanScope> scope = Engine->OpenScope(FolderMountPath, diagnostics);
		EXPECT_TRUE(diagnostics.empty()) << DescribeDiagnostics(diagnostics).CStr();
		return scope;
	}

	// The scope of FolderMountPath with its own rule file given as text (nullopt: none).
	std::shared_ptr<const SScanScope> Enter (
		const std::shared_ptr<const SScanScope>& Parent,
		FStringView FolderMountPath,
		std::optional<FStringView> Text,
		std::vector<SDiagnostic>* OutDiagnostics = nullptr,
		uint64* OutHash = nullptr)
	{
		uint64 hash = 0u;
		std::vector<SDiagnostic> diagnostics;
		std::shared_ptr<const SScanScope> scope =
			Engine->EnterFolderFromText(Parent, FolderMountPath, Text, hash, diagnostics);
		if (OutDiagnostics != nullptr)
		{
			*OutDiagnostics = diagnostics;
		}
		else
		{
			EXPECT_TRUE(diagnostics.empty()) << DescribeDiagnostics(diagnostics).CStr();
		}
		if (OutHash != nullptr)
		{
			*OutHash = hash;
		}
		return scope;
	}

	CRulesTree Tree;
	CMountTable Mounts;
	std::unique_ptr<CRulesEngine> Engine;
};


constexpr FStringLiteral EngineDefaults = R"(FormatVersion: 1
Scan:
  Exclude: [ "/Engine/Shaders/**" ]
  Raw:     [ "/Engine/Fonts/*.{ttf,otf}" ]
  Quiet:   [ "/Engine/Fonts/OFL.txt", "**/README.md" ]
Presets:
  Texture/Color:  { ColorSpace: Srgb,   Mips: Box, Compression: None }
  Texture/Normal: { ColorSpace: Normal, Mips: Box, Compression: None }
Rules:
  - { Match: "/Engine/Defaults/**", Cook: Always }
  - { Match: "**/*.{png,jpg,jpeg,tga,bmp,psd,kra,ora}", Preset: Texture/Color }
)";
}


TEST(RulesEngine, MembershipFollowsIncludeExcludeRawQuietAndTheImporterClaims)
{
	SEngineFixture fixture("Membership");
	fixture.Tree.WriteEngineRules(EngineDefaults);
	fixture.Tree.WriteProjectRules(
		"FormatVersion: 1\nScan:\n  Exclude: [ \"Docs/**\", \"*.psd\" ]\n  Quiet: [ \"license.txt\" ]\n  Raw: [ \"Data/Raw/**\" ]\n"
		"Importers:\n  Exclude: [ Model.Gltf ]\nRules:\n  - { Match: \"Tables/*.csv\", Importer: Raw }\n  - { Match: \"*.blend\", Importer: Model.Blender }\n");
	CRulesEngine& engine = fixture.Start();
	const auto project = fixture.Open("/Project");
	const auto root = fixture.Enter(project, "/Project", std::nullopt);

	const auto verdict = [&] (FStringView Path) { return engine.Classify(*root, Path); };
	EXPECT_EQ(verdict("/Project/Rock.png"), (SFileVerdict { EFileClass::Asset, false }));
	EXPECT_EQ(verdict("/Project/Docs/Guide.png"), std::nullopt);
	EXPECT_EQ(verdict("/Project/Art/Layered.PSD"), std::nullopt) << "globs compare under the portable fold";
	EXPECT_EQ(verdict("/Project/Notes/license.txt"), (SFileVerdict { EFileClass::Unclaimed, true }));
	EXPECT_EQ(verdict("/Project/Notes/todo.txt"), (SFileVerdict { EFileClass::Unclaimed, false }));
	EXPECT_EQ(verdict("/Project/Data/Raw/blob.png"), (SFileVerdict { EFileClass::Raw, false }))
		<< "Scan.Raw beats the extension claim";
	EXPECT_EQ(verdict("/Project/Tables/Ammo.csv"), (SFileVerdict { EFileClass::Raw, false })) << "a rule's Importer";
	// §3.5.2: only Scan.Quiet silences RULE002; a disabled importer leaves the file Unclaimed and reported.
	EXPECT_EQ(verdict("/Project/Models/Fox.gltf"), (SFileVerdict { EFileClass::Unclaimed, false }))
		<< "a disabled importer is not quiet";
	EXPECT_EQ(verdict("/Project/Models/license.txt"), (SFileVerdict { EFileClass::Unclaimed, true }));
	const auto quietGltf =
		fixture.Enter(root, "/Project/Quiet", FStringView("FormatVersion: 1\nScan: { Quiet: [ \"*.gltf\" ] }\n"));
	EXPECT_EQ(engine.Classify(*quietGltf, "/Project/Quiet/Fox.gltf"), (SFileVerdict { EFileClass::Unclaimed, true }))
		<< "unless Scan.Quiet lists it";
	EXPECT_NE(engine.Explain(*root, "/Project/Models/Fox.gltf").Settings.Class, EFileClass::Asset);
	EXPECT_EQ(verdict("/Project/Models/Fox.blend"), (SFileVerdict { EFileClass::Asset, false }))
		<< "a rule's Importer: Model.Blender, available since M9c: a tool this machine lacks never leaves a file Unclaimed (decision 36)";
	EXPECT_EQ(verdict("/Project/Thumbs.db"), std::nullopt) << "built-in excludes";
	EXPECT_EQ(verdict("/Project/README.md"), (SFileVerdict { EFileClass::Unclaimed, true }))
		<< "the engine's Quiet is every mount's fallback";

	EXPECT_FALSE(engine.ShouldDescend(*root, "/Project/Docs"));
	EXPECT_FALSE(engine.ShouldDescend(*root, "/Project/.git"));
	EXPECT_TRUE(engine.ShouldDescend(*root, "/Project/Art"));
	EXPECT_TRUE(engine.ShouldDescend(*project, "/Project"));

	// Include narrows per level: the project's and a folder's must both match.
	const auto narrowed =
		fixture.Enter(root, "/Project/Ui", FStringView("FormatVersion: 1\nScan: { Include: [ \"*.png\" ] }\n"));
	EXPECT_EQ(engine.Classify(*narrowed, "/Project/Ui/A.png"), (SFileVerdict { EFileClass::Asset, false }));
	EXPECT_EQ(engine.Classify(*narrowed, "/Project/Ui/A.jpg"), std::nullopt);

	// The engine's absolute patterns stay in /Engine.
	const auto engineRoot = fixture.Open("/Engine");
	EXPECT_FALSE(engine.ShouldDescend(*engineRoot, "/Engine/Shaders"));
	EXPECT_TRUE(engine.ShouldDescend(*project, "/Project/Shaders"));
	EXPECT_EQ(engine.Classify(*engineRoot, "/Engine/Fonts/Roboto.ttf"), (SFileVerdict { EFileClass::Raw, false }));
	EXPECT_EQ(engine.Classify(*engineRoot, "/Engine/Fonts/OFL.txt"), (SFileVerdict { EFileClass::Unclaimed, true }));
	EXPECT_EQ(engine.Classify(*root, "/Project/Fonts/Roboto.ttf"), (SFileVerdict { EFileClass::Unclaimed, false }));
}

TEST(RulesEngine, TheGlobQuickRejectNeverChangesAnAnswer)
{
	// Literal runs are checked under the portable fold before a glob runs; a match in any segment, a folder match
	// and a non-ASCII run must still be found, and a near miss rejected.
	SEngineFixture fixture("QuickReject");
	fixture.Tree.WriteProjectRules(
		"FormatVersion: 1\nScan:\n  Exclude: [ \"**/REFERENCE/**\", \"*_Ä.*\", \"Temp\", \"Σx?.png\", \"Src/*.{psd,KRA}\", "
		"\"{Old,Bak}/**\", \"Tex{,_old}.png\", \"[Zz]ip/*\" ]\n");
	CRulesEngine& engine = fixture.Start();
	const auto project = fixture.Open("/Project");
	const std::pair<FStringView, bool> cases[] = {
		{ "/Project/Art/reference/x.png", true },
		{ "/Project/Art/Referenc/x.png", false },
		{ "/Project/Art/x_ä.png", true },
		{ "/Project/Art/x_a.png", false },
		{ "/Project/X_Ä.dir/y.png", true },
		{ "/Project/Old/TEMP/y.png", true },
		{ "/Project/Keep/Temporary/y.png", false },
		{ "/Project/ςxy.png", true },
		{ "/Project/σx.png", false },
		{ "/Project/Src/a.kra", true },
		{ "/Project/Src/a.kr", false },
		{ "/Project/bak/x.png", true },
		{ "/Project/Back/x.png", false },
		{ "/Project/Docs/tex.png", true },
		{ "/Project/TEX_OLD.png", true },
		{ "/Project/Tex_new.png", false },
		{ "/Project/zip/a.png", true },
	};
	for (const auto& [path, bExcluded] : cases)
	{
		EXPECT_EQ(engine.Classify(*project, path) == std::nullopt, bExcluded) << path.GetData();
	}
}

TEST(RulesEngine, FieldsTakeTheFirstMatchingRuleDeepestFileFirstWithProvenance)
{
	SEngineFixture fixture("Precedence");
	fixture.Tree.WriteEngineRules(EngineDefaults);
	fixture.Tree.WriteProjectRules(
		"FormatVersion: 1\n"                              // 1
		"Rules:\n"                                        // 2
		"  - Match: \"*_n.*\"\n"                          // 3
		"    Preset: Texture/Normal\n"                    // 4
		"  - Match: \"Environment/**\"\n"                 // 5
		"    For: Texture\n"                              // 6
		"    Settings: { MaxSize: 4096, Mips: None }\n"   // 7
		"    Chunk: 2\n"                                  // 8
		"    Labels: [ Env ]\n");                         // 9
	CRulesEngine& engine = fixture.Start();
	const auto project = fixture.Open("/Project");
	const auto foliage = fixture.Enter(
		project, "/Project/Environment/Foliage",
		FStringView("FormatVersion: 1\n"          // 1
			"Rules:\n"                            // 2
			"  - Match: \"*.{png,psd}\"\n"        // 3
			"    For: Texture\n"                  // 4
			"    Settings: { MaxSize: 1024 }\n"   // 5
			"    Labels: [ Foliage, env ]\n"      // 6
			"  - Match: \"Trees/**\"\n"           // 7
			"    Chunk: 1\n"));                   // 8

	const SEffectiveFileSettings bark = engine.ResolveFile(*foliage, "/Project/Environment/Foliage/Trees/Bark_n.png");
	ASSERT_NE(bark.Importer, nullptr);
	EXPECT_EQ(bark.Importer->Name, "Texture");
	EXPECT_EQ(bark.Class, EFileClass::Asset);
	EXPECT_EQ(FindSetting(bark, "MaxSize"), "1024") << "the folder file is consulted first";
	EXPECT_EQ(FindSetting(bark, "ColorSpace"), "Normal") << "a later, outer rule still sets what nothing set before";
	EXPECT_EQ(FindSetting(bark, "Mips"), "Box")
		<< "the project's Texture/Normal preset rule comes before its Environment rule";
	EXPECT_EQ(FindSetting(bark, "Compression"), "None");
	EXPECT_EQ(bark.Chunk, 1u);
	EXPECT_EQ(bark.RuleLabels, (std::vector<FString> { "Foliage", "env" }))
		<< "labels accumulate, once each under the fold, first spelling kept";

	const SProvenance* maxSize = FindProvenance(bark, "MaxSize");
	ASSERT_NE(maxSize, nullptr);
	EXPECT_EQ(maxSize->File, "Content/Environment/Foliage/Assets.yml");
	EXPECT_EQ(maxSize->Line, 5u);
	EXPECT_EQ(maxSize->RuleIndex, 0);
	const SProvenance* colorSpace = FindProvenance(bark, "ColorSpace");
	ASSERT_NE(colorSpace, nullptr);
	EXPECT_EQ(colorSpace->File, "Config/Assets.yml");
	EXPECT_EQ(colorSpace->Line, 4u);
	const SProvenance* chunk = FindProvenance(bark, "Chunk");
	EXPECT_EQ(chunk->File, "Content/Environment/Foliage/Assets.yml");
	EXPECT_EQ(chunk->RuleIndex, 1);
	const SProvenance* importer = FindProvenance(bark, "Importer");
	ASSERT_NE(importer, nullptr);
	EXPECT_TRUE(importer->File.IsEmpty()) << "the extension claim";
	const SProvenance* cook = FindProvenance(bark, "Cook");
	ASSERT_NE(cook, nullptr);
	EXPECT_TRUE(cook->File.IsEmpty()) << "no rule set it";
	EXPECT_EQ(bark.CookRule, ECookRule::Auto);

	// Outside the folder file's subtree only the outer files apply.
	const SEffectiveFileSettings ground = engine.ResolveFile(*project, "/Project/Environment/Ground.png");
	EXPECT_EQ(FindSetting(ground, "MaxSize"), "4096");
	EXPECT_EQ(FindSetting(ground, "Mips"), "None");
	EXPECT_EQ(FindSetting(ground, "ColorSpace"), "Srgb") << "the engine's fallback rule and preset";
	EXPECT_EQ(FindProvenance(ground, "ColorSpace")->File, "Config/Assets.yml")
		<< "the engine file relative to its owner root";
	EXPECT_EQ(ground.Chunk, 2u);

	// The cheap form resolves the same values without provenance.
	const SEffectiveFileSettings cheap =
		engine.ResolveFile(*foliage, "/Project/Environment/Foliage/Trees/Bark_n.png", {}, false);
	EXPECT_TRUE(cheap.Provenance.empty());
	ASSERT_EQ(cheap.Settings.Values.size(), bark.Settings.Values.size());
	for (uint32 i = 0u; i < cheap.Settings.Values.size(); ++i)
	{
		EXPECT_EQ(cheap.Settings.Values[i].Text, bark.Settings.Values[i].Text);
	}
	EXPECT_EQ(cheap.Settings.AnalyzeHash, bark.Settings.AnalyzeHash)
		<< "the same Analyze-relevant values without provenance";
	EXPECT_NE(cheap.Settings.AnalyzeHash, 0u) << "every texture setting is Analyze-relevant since M8 (decision 25)";
}

TEST(RulesEngine, FinalStopsOuterFilesAndSettingsBeatPresetsInsideOneRule)
{
	SEngineFixture fixture("Final");
	fixture.Tree.WriteEngineRules(EngineDefaults);
	fixture.Tree.WriteProjectRules(
		"FormatVersion: 1\nRules:\n  - { Match: \"**\", Cook: EditorOnly, Labels: [ Outer ] }\n");
	CRulesEngine& engine = fixture.Start();
	const auto project = fixture.Open("/Project");
	const auto legacy = fixture.Enter(
		project, "/Project/Legacy",
		FStringView(
			"FormatVersion: 1\nRules:\n"
			"  - { Match: \"*.png\", Preset: Texture/Normal, For: Texture, Settings: { ColorSpace: Linear }, Labels: [ Old ] }\n"
			"  - { Match: \"Frozen/**\", Cook: Never, Final: true }\n"
			"  - { Match: \"**\", Chunk: 7 }\n"));

	const SEffectiveFileSettings frozen = engine.ResolveFile(*legacy, "/Project/Legacy/Frozen/A.png");
	EXPECT_EQ(FindSetting(frozen, "ColorSpace"), "Linear") << "the rule's Settings beat its preset";
	EXPECT_EQ(FindSetting(frozen, "Mips"), "Box") << "the rest of the preset still applies";
	EXPECT_EQ(frozen.CookRule, ECookRule::Never);
	EXPECT_EQ(frozen.Chunk, 0u) << "rules after Final are not consulted";
	EXPECT_EQ(frozen.RuleLabels, (std::vector<FString> { "Old" })) << "nor are outer files";

	const SEffectiveFileSettings loose = engine.ResolveFile(*legacy, "/Project/Legacy/B.png");
	EXPECT_EQ(loose.CookRule, ECookRule::EditorOnly);
	EXPECT_EQ(loose.Chunk, 7u);
	EXPECT_EQ(loose.RuleLabels, (std::vector<FString> { "Old", "Outer" }));

	const SRuleExplanation explanation = engine.Explain(*legacy, "/Project/Legacy/Frozen/A.png");
	ASSERT_TRUE(explanation.Verdict.has_value());
	ASSERT_EQ(explanation.Chain.size(), 3u);
	EXPECT_EQ(explanation.Chain[0].Origin.File, "Content/Legacy/Assets.yml");
	EXPECT_EQ(explanation.Chain[1].Origin.File, "Config/Assets.yml");
	EXPECT_EQ(explanation.Chain[2].Origin.MountName, "Engine");
	const bool bFinalNoted = std::any_of(
		explanation.Notes.begin(), explanation.Notes.end(),
		[] (const FString& Note) { return Note.Contains("Final rule 2 (Content/Legacy/Assets.yml:4)"); });
	EXPECT_TRUE(bFinalNoted) << (explanation.Notes.empty() ? "" : explanation.Notes.front().CStr());
}

TEST(RulesEngine, PresetsResolveInnermostFirstAndExplainNotesTheShadowing)
{
	SEngineFixture fixture("Presets");
	fixture.Tree.WriteEngineRules(EngineDefaults);
	fixture.Tree.WriteProjectRules(
		"FormatVersion: 1\nPresets:\n  Texture/Color: { ColorSpace: Linear, MaxSize: 512 }\n");
	CRulesEngine& engine = fixture.Start();
	const auto project = fixture.Open("/Project");
	const auto engineRoot = fixture.Open("/Engine");

	// The engine's own rule names Texture/Color; in /Project the project's definition replaces the engine's.
	const SEffectiveFileSettings projectFile = engine.ResolveFile(*project, "/Project/A.png");
	EXPECT_EQ(FindSetting(projectFile, "ColorSpace"), "Linear");
	EXPECT_EQ(FindSetting(projectFile, "MaxSize"), "512");
	EXPECT_EQ(FindSetting(projectFile, "Mips"), "Box") << "fields the preset does not set fall to the defaults";
	const SEffectiveFileSettings engineFile = engine.ResolveFile(*engineRoot, "/Engine/A.png");
	EXPECT_EQ(FindSetting(engineFile, "ColorSpace"), "Srgb");
	EXPECT_EQ(FindSetting(engineFile, "MaxSize"), "0");

	const SRuleExplanation explanation = engine.Explain(*project, "/Project/A.png");
	const bool bShadowNoted = std::any_of(explanation.Notes.begin(), explanation.Notes.end(), [] (const FString& Note)
	{
		return Note.Contains("Texture/Color defined at Config/Assets.yml:3")
			&& Note.Contains("shadows the one at Config/Assets.yml:7");
	});
	EXPECT_TRUE(bShadowNoted) << (explanation.Notes.empty() ? "no notes" : explanation.Notes.front().CStr());

	// A preset no file of the chain defines is a RULE001 when the file is bound, and contributes nothing.
	std::vector<SDiagnostic> diagnostics;
	const auto unknown = fixture.Enter(
		project, "/Project/Ui", FStringView("FormatVersion: 1\nRules:\n  - { Match: \"*.png\", Preset: Texture/UI }\n"),
		&diagnostics);
	ASSERT_EQ(CountCode(diagnostics, Rule001), 1u) << DescribeDiagnostics(diagnostics).CStr();
	EXPECT_EQ(diagnostics[0].Line, 3u);
	EXPECT_EQ(diagnostics[0].Subject, "/Project/Ui");
	EXPECT_EQ(diagnostics[0].File, "Content/Ui/Assets.yml");
	EXPECT_EQ(FindSetting(engine.ResolveFile(*unknown, "/Project/Ui/A.png"), "ColorSpace"), "Linear");
}

TEST(RulesEngine, SettingsApplyOnlyToImportersOfTheSameTable)
{
	SEngineFixture fixture("Tables");
	fixture.Tree.WriteProjectRules(
		"FormatVersion: 1\nRules:\n"
		"  - { Match: \"Ui/**\", For: Texture, Settings: { MaxSize: 256 }, Cook: Always, Labels: [ Ui ] }\n"
		"  - { Match: \"Ui/**\", For: Model.Gltf, Settings: { ScaleFactor: 0.01 } }\n");
	CRulesEngine& engine = fixture.Start();
	const auto project = fixture.Open("/Project");
	const SEffectiveFileSettings model = engine.ResolveFile(*project, "/Project/Ui/Cursor.gltf");
	EXPECT_EQ(FindSetting(model, "ScaleFactor"), "0.01");
	EXPECT_EQ(model.CookRule, ECookRule::Always) << "a rule's cook and labels apply whatever the importer";
	EXPECT_EQ(model.RuleLabels, (std::vector<FString> { "Ui" }));
	const SEffectiveFileSettings material = engine.ResolveFile(*project, "/Project/Ui/Panel.frtmat.yml");
	ASSERT_NE(material.Importer, nullptr);
	EXPECT_EQ(material.Importer->Name, "Material.Legacy");
	EXPECT_EQ(material.Settings.Table, nullptr);
	EXPECT_TRUE(material.Settings.Values.empty());
}

TEST(RulesEngine, TargetBlocksBeatPlatformBlocksBeatPlainFields)
{
	constexpr FStringLiteral Rules =
		"FormatVersion: 1\nRules:\n"
		"  - Match: \"Audio/**\"\n"
		"    Cook: Always\n"
		"    For: Texture\n"
		"    Settings: { MaxSize: 64 }\n"
		"    Targets:\n"
		"      Win64: { Chunk: 3, Settings: { MaxSize: 128 } }\n"
		"      Win64-Headless: { Cook: Never }\n";
	constexpr FStringLiteral Targets[] = { "", "Win64-D3D12", "win64-headless" };
	for (const FStringLiteral target : Targets)
	{
		SEngineFixture fixture("Targets");
		fixture.Tree.WriteProjectRules(Rules);
		CRulesEngine& engine = fixture.Start(SRulesOptions { FString(target) });
		const auto project = fixture.Open("/Project");
		const SEffectiveFileSettings settings = engine.ResolveFile(*project, "/Project/Audio/Wave.png");
		const bool bTarget = !target.IsEmpty();
		const bool bHeadless = target == "win64-headless";
		EXPECT_EQ(settings.CookRule, bHeadless ? ECookRule::Never : ECookRule::Always) << target.GetData();
		EXPECT_EQ(settings.Chunk, bTarget ? 3u : 0u) << target.GetData();
		EXPECT_EQ(FindSetting(settings, "MaxSize"), bTarget ? "128" : "64") << target.GetData();
		EXPECT_EQ(FindProvenance(settings, "Cook")->Line, bHeadless ? 9u : 4u);
	}
}

TEST(RulesEngine, TypeAndLabelSelectorsWaitForAnalyzeAndNeverChangeTheImporter)
{
	SEngineFixture fixture("Selectors");
	fixture.Tree.WriteProjectRules(
		"FormatVersion: 1\nRules:\n"
		"  - { Type: frt.Texture, Label: Prototype, Cook: DevelopmentOnly }\n"
		"  - { Type: Texture, Chunk: 4, Final: true }\n"
		"  - { Match: \"*.png\", Importer: Raw }\n"
		"  - { Match: \"*.png\", Labels: [ Late ] }\n");
	CRulesEngine& engine = fixture.Start();
	const auto project = fixture.Open("/Project");

	const SEffectiveFileSettings before = engine.ResolveFile(*project, "/Project/A.png");
	EXPECT_EQ(before.Class, EFileClass::Raw);
	EXPECT_EQ(before.Chunk, 0u);
	EXPECT_EQ(before.RuleLabels, (std::vector<FString> { "Late" }));

	SFileFacts facts;
	facts.Type = reflect::core_types::Get().Texture;
	const SEffectiveFileSettings typed = engine.ResolveFile(*project, "/Project/A.png", facts);
	EXPECT_EQ(typed.Class, EFileClass::Raw) << "a Type rule's Final never stops the importer";
	EXPECT_EQ(typed.Chunk, 4u);
	EXPECT_EQ(typed.CookRule, ECookRule::Auto) << "no authored label Prototype";
	EXPECT_TRUE(typed.RuleLabels.empty()) << "the Final stops the labels of later rules";

	SAssetMeta meta;
	meta.Labels = { "prototype" };
	facts.Meta = &meta;
	EXPECT_EQ(engine.ResolveFile(*project, "/Project/A.png", facts).CookRule, ECookRule::DevelopmentOnly);
	facts.Type = reflect::core_types::Get().Model;
	EXPECT_EQ(engine.ResolveFile(*project, "/Project/A.png", facts).CookRule, ECookRule::Auto);
}

TEST(RulesEngine, ProjectPluginAndEngineRulesStayInTheirMounts)
{
	SEngineFixture fixture("Scoping");
	fixture.Tree.WriteEngineRules("FormatVersion: 1\nRules:\n  - { Match: \"**\", Labels: [ EngineFallback ] }\n");
	fixture.Tree.WriteProjectRules(
		"FormatVersion: 1\nScan: { Exclude: [ \"Secret/**\" ] }\nRules:\n  - { Match: \"**\", Cook: Never, Labels: [ ProjectRule ] }\n");
	fixture.Tree.WritePluginRules(
		"Ворота", "FormatVersion: 1\nRules:\n  - { Match: \"**\", Chunk: 9, Labels: [ PluginRule ] }\n");
	fixture.Tree.WritePluginContent("Ворота", "A.png");
	CRulesEngine& engine = fixture.Start();
	const auto plugin = fixture.Open("/Plugin.Ворота");
	const auto project = fixture.Open("/Project");
	const auto engineRoot = fixture.Open("/Engine");

	const SEffectiveFileSettings pluginFile = engine.ResolveFile(*plugin, "/Plugin.Ворота/Secret/A.png");
	EXPECT_EQ(pluginFile.Class, EFileClass::Asset) << "the project's Exclude never reaches a plugin";
	EXPECT_EQ(pluginFile.CookRule, ECookRule::Auto);
	EXPECT_EQ(pluginFile.Chunk, 9u);
	EXPECT_EQ(pluginFile.RuleLabels, (std::vector<FString> { "PluginRule", "EngineFallback" }));
	EXPECT_EQ(FindProvenance(pluginFile, "Chunk")->File, "Plugins/Ворота/Config/Assets.yml");

	const SEffectiveFileSettings projectFile = engine.ResolveFile(*project, "/Project/A.png");
	EXPECT_EQ(projectFile.Chunk, 0u) << "plugin rules never reach /Project";
	EXPECT_EQ(projectFile.RuleLabels, (std::vector<FString> { "ProjectRule", "EngineFallback" }));
	EXPECT_EQ(engine.ResolveFile(*project, "/Project/Secret/A.png").Class, EFileClass::Excluded);

	const SEffectiveFileSettings engineFile = engine.ResolveFile(*engineRoot, "/Engine/A.png");
	EXPECT_EQ(engineFile.RuleLabels, (std::vector<FString> { "EngineFallback" }))
		<< "no other mount's rules reach /Engine";
	EXPECT_EQ(engineFile.CookRule, ECookRule::Auto);
}

TEST(RulesEngine, AMalformedFileKeepsTheLastGoodRulesAndAColdOneContributesNothing)
{
	SEngineFixture fixture("LastGood");
	CRulesEngine& engine = fixture.Start();
	const auto project = fixture.Open("/Project");

	// Cold start with a broken file: the parent's scope, RulesHash 0, RULE001.
	std::vector<SDiagnostic> diagnostics;
	uint64 hash = 1u;
	const auto cold = fixture.Enter(
		project, "/Project/Art", FStringView("FormatVersion: 1\nRules: [ { Match: \"*.png\", Cook: Nope } ]\n"),
		&diagnostics, &hash);
	EXPECT_EQ(cold, project);
	EXPECT_EQ(hash, 0u);
	ASSERT_EQ(CountCode(diagnostics, Rule001), 1u);
	EXPECT_EQ(diagnostics[0].Subject, "/Project/Art");
	EXPECT_EQ(diagnostics[0].File, "Content/Art/Assets.yml");
	EXPECT_EQ(diagnostics[0].Line, 2u);

	// A good version, then a broken edit: the good rules stay, with their hash, and RULE001 is reported.
	uint64 goodHash = 0u;
	const auto good = fixture.Enter(
		project, "/Project/Art", FStringView("FormatVersion: 1\nRules: [ { Match: \"*.png\", Cook: Never } ]\n"),
		nullptr, &goodHash);
	EXPECT_NE(goodHash, 0u);
	EXPECT_EQ(engine.ResolveFile(*good, "/Project/Art/A.png").CookRule, ECookRule::Never);
	uint64 brokenHash = 0u;
	const auto broken = fixture.Enter(
		project, "/Project/Art",
		FStringView("FormatVersion: 1\nRules: [ { Match: \"*.png\", Cook: Never, Oops: 1 } ]\n"), &diagnostics,
		&brokenHash);
	EXPECT_EQ(brokenHash, goodHash);
	EXPECT_EQ(CountCode(diagnostics, Rule001), 1u);
	EXPECT_EQ(engine.ResolveFile(*broken, "/Project/Art/A.png").CookRule, ECookRule::Never);

	// The listing shows the last good entries and the latest errors.
	const SRulesListing listing = engine.GetListing();
	const auto art = std::find_if(
		listing.Files.begin(), listing.Files.end(),
		[] (const SRuleFileListing& File) { return File.Origin.FolderMountPath == "/Project/Art"; });
	ASSERT_NE(art, listing.Files.end());
	EXPECT_TRUE(art->bMalformed);
	EXPECT_EQ(art->RulesHash, goodHash);
	EXPECT_FALSE(art->Entries.empty());
	EXPECT_EQ(CountCode(art->Diagnostics, Rule001), 1u);

	// EnterFolderCached repeats the last read without I/O; the file gone, the folder has no rules.
	std::vector<SDiagnostic> cachedDiagnostics;
	uint64 cachedHash = 0u;
	const auto cached = engine.EnterFolderCached(project, "/Project/Art", cachedHash, cachedDiagnostics);
	EXPECT_EQ(cachedHash, goodHash);
	EXPECT_EQ(CountCode(cachedDiagnostics, Rule001), 1u);
	EXPECT_EQ(engine.ResolveFile(*cached, "/Project/Art/A.png").CookRule, ECookRule::Never);
	const auto gone = fixture.Enter(project, "/Project/Art", std::nullopt, nullptr, &hash);
	EXPECT_EQ(gone, project);
	EXPECT_EQ(hash, 0u);
	EXPECT_EQ(engine.EnterFolderCached(project, "/Project/Art", cachedHash, cachedDiagnostics), project);
}

TEST(RulesEngine, MountFilesLoadOnceReportTheirProblemsAtTheMountRootAndReloadOnDemand)
{
	SEngineFixture fixture("MountFiles");
	fixture.Tree.WriteEngineRules(EngineDefaults);
	fixture.Tree.WriteProjectRules("FormatVersion: 1\nRules: [ { Match: \"**\", Cook: Never } ]\n");
	CRulesEngine& engine = fixture.Start();
	std::vector<SDiagnostic> diagnostics;
	std::vector<FString> changed;
	engine.LoadMountRules(&diagnostics, &changed);
	EXPECT_TRUE(diagnostics.empty()) << DescribeDiagnostics(diagnostics).CStr();
	EXPECT_EQ(changed, (std::vector<FString> { "Engine", "Project" })) << "everything at the first load";
	const uint64 projectHash = engine.GetMountRulesHash("Project");
	EXPECT_NE(projectHash, 0u);
	EXPECT_NE(engine.GetMountRulesHash("Engine"), 0u);

	changed.clear();
	engine.LoadMountRules(&diagnostics, &changed);
	EXPECT_TRUE(changed.empty()) << "nothing changed";

	// A broken project file: the last good rules stay; the problem is reported at the mount root only.
	fixture.Tree.WriteProjectRules("FormatVersion: 1\nRules: [ { Match: \"**\", Cook: Never } ]\nBogus: 1\n");
	changed.clear();
	engine.LoadMountRules(&diagnostics, &changed);
	EXPECT_TRUE(changed.empty());
	EXPECT_EQ(engine.GetMountRulesHash("Project"), projectHash);
	ASSERT_EQ(CountCode(diagnostics, Rule001), 1u);
	EXPECT_EQ(diagnostics[0].Subject, "/Project");
	EXPECT_EQ(diagnostics[0].File, "Config/Assets.yml");
	EXPECT_EQ(diagnostics[0].Line, 3u);
	// The root's own scope reports it too (OpenScope of a mount root leaves that to the root's EnterFolder).
	std::vector<SDiagnostic> rootDiagnostics;
	const auto root = engine.OpenFolderScope("/Project", rootDiagnostics);
	EXPECT_EQ(CountCode(rootDiagnostics, Rule001), 1u);
	std::vector<SDiagnostic> subtreeDiagnostics;
	engine.OpenScope("/Project/Art", subtreeDiagnostics);
	EXPECT_TRUE(subtreeDiagnostics.empty()) << DescribeDiagnostics(subtreeDiagnostics).CStr();
	EXPECT_EQ(engine.ResolveFile(*root, "/Project/A.png").CookRule, ECookRule::Never);

	// An engine edit changes every mount's chain.
	fixture.Tree.WriteEngineRules("FormatVersion: 1\n");
	changed.clear();
	engine.LoadMountRules(nullptr, &changed);
	EXPECT_EQ(changed, (std::vector<FString> { "Engine", "Project" }));
	std::vector<SDiagnostic> reloadDiagnostics;
	const auto reloaded = engine.OpenFolderScope("/Project", reloadDiagnostics);
	EXPECT_EQ(CountCode(reloadDiagnostics, Rule001), 1u) << "the project file is still broken";
	EXPECT_EQ(FindSetting(engine.ResolveFile(*reloaded, "/Project/A.png"), "ColorSpace"), "Srgb")
		<< "the importer default";
	EXPECT_TRUE(FindProvenance(engine.ResolveFile(*reloaded, "/Project/A.png"), "ColorSpace")->File.IsEmpty());
	EXPECT_EQ(engine.ResolveFile(*root, "/Project/A.png").CookRule, ECookRule::Never)
		<< "a scope keeps the rules it was made with";
}

TEST(RulesEngine, OpenScopeOfASubtreeReadsItsAncestorsButNothingInsideAnExcludedFolder)
{
	SEngineFixture fixture("Subtree");
	fixture.Tree.WriteProjectRules("FormatVersion: 1\nScan: { Exclude: [ \"Attic/**\" ] }\n");
	fixture.Tree.WriteProjectContent("Assets.yml", "FormatVersion: 1\nRules: [ { Match: \"**\", Chunk: 5 } ]\n");
	fixture.Tree.WriteProjectContent("Art/Assets.yml", "FormatVersion: 1\nRules: [ { Match: \"**\", Cook: Never } ]\n");
	fixture.Tree.WriteProjectContent("Attic/Assets.yml", "this: [ is not, valid");
	CRulesEngine& engine = fixture.Start();

	const auto scope = fixture.Open("/Project/Art/Rocks");
	const SEffectiveFileSettings rock = engine.ResolveFile(*scope, "/Project/Art/Rocks/Big/A.png");
	EXPECT_EQ(rock.Chunk, 5u);
	EXPECT_EQ(rock.CookRule, ECookRule::Never);

	const auto attic = fixture.Open("/Project/Attic/Box");
	EXPECT_FALSE(engine.ShouldDescend(*attic, "/Project/Attic/Box"));
	EXPECT_EQ(engine.Classify(*attic, "/Project/Attic/Box/A.png"), std::nullopt);
	const SRulesListing listing = engine.GetListing();
	const bool bAtticRead = std::any_of(
		listing.Files.begin(), listing.Files.end(),
		[] (const SRuleFileListing& File) { return File.Origin.FolderMountPath == "/Project/Attic"; });
	EXPECT_FALSE(bAtticRead) << "a rule file inside an excluded folder is never read";

	// The listing: mount files by mount id, then folders in order.
	ASSERT_EQ(listing.Files.size(), 3u);
	EXPECT_EQ(listing.Files[0].Origin.File, "Config/Assets.yml");
	EXPECT_EQ(listing.Files[0].Origin.Level, ERuleFileLevel::Mount);
	EXPECT_EQ(listing.Files[1].Origin.FolderMountPath, "/Project");
	EXPECT_EQ(listing.Files[1].Origin.File, "Content/Assets.yml");
	EXPECT_EQ(listing.Files[2].Origin.FolderMountPath, "/Project/Art");
	engine.ForgetFolders("/Project/Art");
	EXPECT_EQ(engine.GetListing().Files.size(), 2u);
}

TEST(RulesEngine, OpenFolderScopeIncludesTheFoldersOwnFileAndItsProblems)
{
	SEngineFixture fixture("FolderScope");
	fixture.Tree.WriteProjectRules("FormatVersion: 1\nScan: { Exclude: [ \"Attic/**\" ] }\n");
	fixture.Tree.WriteProjectContent("Assets.yml", "FormatVersion: 1\nRules: [ { Match: \"**\", Chunk: 5 } ]\n");
	fixture.Tree.WriteProjectContent("Art/Assets.yml", "FormatVersion: 1\nRules: [ { Match: \"**\", Cook: Never } ]\n");
	fixture.Tree.WriteProjectContent("Art/Bad/Assets.yml", "FormatVersion: 1\nRulez: [ ]\n");
	CRulesEngine& engine = fixture.Start();

	std::vector<SDiagnostic> diagnostics;
	const auto art = engine.OpenFolderScope("/Project/Art", diagnostics);
	EXPECT_TRUE(diagnostics.empty()) << DescribeDiagnostics(diagnostics).CStr();
	const SEffectiveFileSettings rock = engine.ResolveFile(*art, "/Project/Art/Rock.png");
	EXPECT_EQ(rock.Chunk, 5u);
	EXPECT_EQ(rock.CookRule, ECookRule::Never) << "the folder's own file is part of its scope";

	const auto root = engine.OpenFolderScope("/Project", diagnostics);
	EXPECT_EQ(engine.ResolveFile(*root, "/Project/Rock.png").Chunk, 5u)
		<< "a mount root's scope holds the content root's file";

	const auto bad = engine.OpenFolderScope("/Project/Art/Bad", diagnostics);
	ASSERT_EQ(CountCode(diagnostics, Rule001), 1u) << "only the folder's own problems";
	EXPECT_EQ(diagnostics[0].Subject, "/Project/Art/Bad");
	EXPECT_EQ(engine.ResolveFile(*bad, "/Project/Art/Bad/A.png").CookRule, ECookRule::Never) << "its parent's rules";

	diagnostics.clear();
	const auto attic = engine.OpenFolderScope("/Project/Attic", diagnostics);
	EXPECT_TRUE(diagnostics.empty());
	EXPECT_EQ(engine.Classify(*attic, "/Project/Attic/A.png"), std::nullopt);
}

TEST(RulesEngine, TypesAndValidationFollowTheChain)
{
	SEngineFixture fixture("TypesValidation");
	fixture.Tree.WriteEngineRules("FormatVersion: 1\nValidation: { RULE002: Info, REF007: Warning }\n");
	fixture.Tree.WriteProjectRules(
		"FormatVersion: 1\nTypes:\n  Exclude: [ frt.Mesh ]\nValidation: { RULE002: Error }\n");
	CRulesEngine& engine = fixture.Start();
	const auto project = fixture.Open("/Project");
	EXPECT_TRUE(engine.IsTypeIncluded(*project, reflect::core_types::Get().Texture));
	EXPECT_FALSE(engine.IsTypeIncluded(*project, reflect::core_types::Get().Mesh));
	const auto onlyTextures = fixture.Enter(
		project, "/Project/Ui",
		FStringView("FormatVersion: 1\nTypes: { Include: [ Texture, Game.Icon ] }\n"
			"Validation: { REF007: Info }\n"));
	EXPECT_TRUE(engine.IsTypeIncluded(*onlyTextures, reflect::core_types::Get().Texture));
	EXPECT_FALSE(engine.IsTypeIncluded(*onlyTextures, reflect::core_types::Get().Model));
	EXPECT_FALSE(engine.IsTypeIncluded(*onlyTextures, reflect::core_types::Get().Mesh))
		<< "an outer Exclude still wins";

	SDiagnostic diagnostic;
	diagnostic.Code = Rule002;
	diagnostic.Severity = ESeverity::Warning;
	engine.ApplyValidation(*onlyTextures, diagnostic);
	EXPECT_EQ(diagnostic.Severity, ESeverity::Error) << "the project's override beats the engine's fallback";
	diagnostic.Code = Ref007;
	engine.ApplyValidation(*onlyTextures, diagnostic);
	EXPECT_EQ(diagnostic.Severity, ESeverity::Info) << "the folder's wins";
	diagnostic.Code = Path003;
	diagnostic.Severity = ESeverity::Warning;
	engine.ApplyValidation(*onlyTextures, diagnostic);
	EXPECT_EQ(diagnostic.Severity, ESeverity::Warning);

	SFileFacts facts;
	facts.Type = reflect::core_types::Get().Model;
	const SRuleExplanation explanation = engine.Explain(*onlyTextures, "/Project/Ui/Cursor.gltf", facts);
	EXPECT_FALSE(explanation.bTypeIncluded);
}

// An input outside every mount (IMP012) stays an error whatever a rule file says of it, while the same line lowers another
// code.
TEST(RulesEngine, NoRuleFileChangesTheSeverityOfAnInputOutsideEveryMount)
{
	SEngineFixture fixture("InputOutsideMounts");
	fixture.Tree.WriteEngineRules("FormatVersion: 1\nValidation: { IMP012: Warning }\n");
	fixture.Tree.WriteProjectRules("FormatVersion: 1\nValidation: { IMP010: Info, IMP012: Info }\n");
	CRulesEngine& engine = fixture.Start();
	const auto project = fixture.Open("/Project");
	SDiagnostic diagnostic;
	diagnostic.Severity = ESeverity::Error;
	diagnostic.Code = Imp010;
	engine.ApplyValidation(*project, diagnostic);
	EXPECT_EQ(diagnostic.Severity, ESeverity::Info) << "the rule file is read";
	diagnostic.Severity = ESeverity::Error;
	diagnostic.Code = Imp012;
	engine.ApplyValidation(*project, diagnostic);
	EXPECT_EQ(diagnostic.Severity, ESeverity::Error);
}

TEST(RulesEngine, TypesListsMatchReflectedTypesByNameWithTheirDerivedTypes)
{
	// The rule files are read before the types register (a game module loaded later, M5): a name that matched nothing
	// then matches once its type registers, and a type derived from a listed one (its Base chain) is listed with it.
	SEngineFixture fixture("TypesReflected");
	fixture.Tree.WriteEngineRules("FormatVersion: 1\n");
	fixture.Tree.WriteProjectRules("FormatVersion: 1\nTypes:\n  Exclude: [ RulesTest.Item ]\n");
	CRulesEngine& engine = fixture.Start();
	const auto project = fixture.Open("/Project");
	const test::CScopedTestTypes types {
		test::TypeDescOf<rulestypes::SItem>(), test::TypeDescOf<rulestypes::SSword>(),
		test::TypeDescOf<rulestypes::SShield>()
	};
	ASSERT_TRUE(types.IsRegistered());
	const reflect::TypeId item = test::CScopedTestTypes::Find<rulestypes::SItem>();
	const reflect::TypeId sword = test::CScopedTestTypes::Find<rulestypes::SSword>();
	const reflect::TypeId shield = test::CScopedTestTypes::Find<rulestypes::SShield>();
	EXPECT_FALSE(engine.IsTypeIncluded(*project, item));
	EXPECT_FALSE(engine.IsTypeIncluded(*project, sword)) << "derived types included (its Base is listed)";
	EXPECT_TRUE(engine.IsTypeIncluded(*project, shield));
	EXPECT_TRUE(engine.IsTypeIncluded(*project, reflect::core_types::Get().Texture));

	// Read while the types are registered: a short name resolves (written canonically), and Include admits only it.
	const auto shields =
		fixture.Enter(project, "/Project/Shields", FStringView("FormatVersion: 1\nTypes: { Include: [ Shield ] }\n"));
	EXPECT_TRUE(engine.IsTypeIncluded(*shields, shield));
	EXPECT_FALSE(engine.IsTypeIncluded(*shields, reflect::core_types::Get().Texture));
	EXPECT_FALSE(engine.IsTypeIncluded(*shields, sword)) << "the outer Exclude still wins";

	// The filter's part of the AnalyzeStamp hashes the lists as written, never TypeIds: the same in every process.
	EXPECT_NE(engine.GetAnalyzeFilterHash(*project), 0u);
	EXPECT_EQ(engine.GetAnalyzeFilterHash(*project), engine.GetAnalyzeFilterHash(*fixture.Open("/Project")));
	EXPECT_NE(engine.GetAnalyzeFilterHash(*shields), engine.GetAnalyzeFilterHash(*project));
}

TEST(RulesEngine, ATypesListHashesAndMatchesTheSameWhetherItsGameTypesHadRegisteredWhenItWasRead)
{
	// A game module may be loaded in one process and not in another (the editor and a tool run without a built module):
	// the analyze filter's hash and the rules text take the names as written, so a file's AnalyzeStamp does not flip
	// between the two, and a short name read before its types registered still has to name exactly one type.
	SEngineFixture fixture("TypesWritten");
	fixture.Tree.WriteEngineRules("FormatVersion: 1\n");
	fixture.Tree.WriteProjectRules("FormatVersion: 1\n");
	CRulesEngine& engine = fixture.Start();
	const auto project = fixture.Open("/Project");
	const FStringView text = "FormatVersion: 1\nTypes: { Exclude: [ Shield, Item ] }\n";
	const auto before = fixture.Enter(project, "/Project/Before", text);
	const uint64 beforeHash = engine.GetAnalyzeFilterHash(*before);
	std::vector<SDiagnostic> diagnostics;
	const std::shared_ptr<const CRuleFile> fileBefore = Parse(text, diagnostics);
	ASSERT_NE(fileBefore, nullptr) << DescribeDiagnostics(diagnostics).CStr();
	{
		const test::CScopedTestTypes types {
			test::TypeDescOf<rulestypes::SItem>(), test::TypeDescOf<rulestypes::SShield>(),
			test::TypeDescOf<rulestypes::SOtherItem>()
		};
		ASSERT_TRUE(types.IsRegistered());
		const auto after = fixture.Enter(project, "/Project/After", text);
		EXPECT_EQ(engine.GetAnalyzeFilterHash(*after), beforeHash) << "the same lists as written";
		const std::shared_ptr<const CRuleFile> fileAfter = Parse(text, diagnostics);
		ASSERT_NE(fileAfter, nullptr) << DescribeDiagnostics(diagnostics).CStr();
		EXPECT_EQ(fileAfter->GetRulesHash(), fileBefore->GetRulesHash())
			<< "the rules text takes the names as written too";
		EXPECT_EQ(FindEntry(*fileAfter, "Types.Exclude")->Text, "\"Shield\"");

		const reflect::TypeId shield = test::CScopedTestTypes::Find<rulestypes::SShield>();
		const reflect::TypeId item = test::CScopedTestTypes::Find<rulestypes::SItem>();
		const reflect::TypeId otherItem = test::CScopedTestTypes::Find<rulestypes::SOtherItem>();
		EXPECT_FALSE(engine.IsTypeIncluded(*before, shield)) << "a short name one type has matches once it registers";
		// Item is RulesTest.Item's and RulesOther.Item's short name: ambiguous, so it names neither.
		EXPECT_TRUE(engine.IsTypeIncluded(*before, item));
		EXPECT_TRUE(engine.IsTypeIncluded(*before, otherItem));
	}
}

TEST(RulesEngine, ExplainNamesWhatExcludedAFile)
{
	SEngineFixture fixture("ExplainExcluded");
	fixture.Tree.WriteProjectRules(
		"FormatVersion: 1\nScan:\n  Include: [ \"Art/**\", \"Ui/**\" ]\n  Exclude: [ \"**/Reference/**\" ]\n");
	CRulesEngine& engine = fixture.Start();
	const auto project = fixture.Open("/Project");
	EXPECT_EQ(
		engine.Explain(*project, "/Project/Art/Reference/A.png").ExcludedBy,
		"Scan.Exclude \"**/Reference/**\" (Config/Assets.yml:4)");
	EXPECT_EQ(engine.Explain(*project, "/Project/Docs/A.png").ExcludedBy, "not in Scan.Include (Config/Assets.yml:3)");
	EXPECT_EQ(engine.Explain(*project, "/Project/Art/A.png~").ExcludedBy, "a built-in exclude");
	const SRuleExplanation excluded = engine.Explain(*project, "/Project/Docs/A.png");
	EXPECT_FALSE(excluded.Verdict.has_value());
	EXPECT_EQ(excluded.Settings.Class, EFileClass::Excluded);
}


// ---------------- RULE002 ----------------

TEST(RulesUnclaimed, UnclaimedFilesAreReportedOncePerFolderAndExtensionUnlessQuiet)
{
	const SUnclaimedFile files[] = {
		{ "/Project/Art/Src/Wood.spp" }, { "/Project/Art/Src/stone.SPP" }, { "/Project/Art/Src/notes.txt", true },
		{ "/Project/Art/Src/Makefile" }, { "/Project/Art/Bark.spp" }, { "/Project/Art/Src/Brick.spp" },
	};
	const std::vector<SDiagnostic> diagnostics = ReportUnclaimedFiles(files);
	ASSERT_EQ(diagnostics.size(), 3u) << DescribeDiagnostics(diagnostics).CStr();
	for (const SDiagnostic& diagnostic : diagnostics)
	{
		EXPECT_EQ(diagnostic.Code, Rule002);
		EXPECT_EQ(diagnostic.Severity, ESeverity::Warning);
	}
	EXPECT_EQ(diagnostics[0].Subject, "/Project/Art");
	EXPECT_EQ(
		diagnostics[0].Message,
		"no importer for .spp under /Project/Art (Bark.spp); list them in Scan.Quiet if they are not assets");
	EXPECT_EQ(diagnostics[1].Subject, "/Project/Art/Src");
	EXPECT_TRUE(diagnostics[1].Message.StartsWith("no importer for files without an extension"))
		<< diagnostics[1].Message.CStr();
	EXPECT_EQ(
		diagnostics[2].Message,
		"no importer for .spp under /Project/Art/Src (3 files, e.g. Brick.spp); list them in Scan.Quiet if they are not assets");
}

// A table is what somebody wants of a .csv more often than silence: the message has the rule that makes it one, before the way
// to hush it, and that rule works as it stands, in the file that the message names. (Fails when it names Scan.Quiet alone, a
// file whose rules do not reach the folder, or a rule that a new file refuses.)
TEST(RulesUnclaimed, TheMessageAboutACsvFileHasTheRuleThatMakesItATable)
{
	const SUnclaimedFile files[] = { { "/Project/Дані/Ціни.CSV" }, { "/Project/Дані/Props.csv" } };
	const std::vector<SDiagnostic> diagnostics = ReportUnclaimedFiles(files);
	ASSERT_EQ(diagnostics.size(), 1u) << DescribeDiagnostics(diagnostics).CStr();
	EXPECT_EQ(diagnostics[0].Code, Rule002);
	EXPECT_EQ(diagnostics[0].Severity, ESeverity::Warning);
	const FStringView message = diagnostics[0].Message;
	EXPECT_EQ(
		message,
		"no importer for .csv under /Project/Дані (2 files, e.g. Props.csv): a CSV table needs a rule that names its row type, "
		"such as `Rules: [ { Match: \"*.csv\", Importer: DataTable.Csv, Settings: { RowType: Game.PropRow } } ]` in "
		"/Project/Дані/Assets.yml, whose first line is `FormatVersion: 1` (Docs/Assets.md, \"A CSV file as a table\"); "
		"list them in Scan.Quiet if they are not assets");
}

TEST(RulesUnclaimed, TheRuleInTheMessageAboutACsvFileWorksInTheFileThatItNames)
{
	for (const FStringView folder : { "/Project/Дані", "/Project", "/Engine" })
	{
		SCOPED_TRACE(FString(folder).CStr());
		const FString csv = FString::Format("{}/Ціни.csv", folder);
		const SUnclaimedFile files[] = { { csv } };
		const std::vector<SDiagnostic> diagnostics = ReportUnclaimedFiles(files);
		ASSERT_EQ(diagnostics.size(), 1u);
		const FStringView message = diagnostics[0].Message;
		const FStringView behindRule = message.SplitFirst('`').Right;
		const FStringView rule = behindRule.SplitFirst('`').Left;
		const FStringView behindFile = behindRule.SplitFirst('`').Right.SplitFirst("in ").Right;
		const FStringView file = behindFile.SplitFirst(',').Left;
		const FStringView firstLine = behindFile.SplitFirst('`').Right.SplitFirst('`').Left;
		ASSERT_EQ(GetMountPathLeaf(file), "Assets.yml") << diagnostics[0].Message.CStr();

		// The file is made with nothing but what the message says.
		SEngineFixture fixture("Csv");
		fixture.Tree.WriteEngineRules(EngineDefaults);
		const CRulesEngine& engine = fixture.Start();
		const std::optional<std::filesystem::path> place = fixture.Mounts.FromMountPath(file);
		ASSERT_TRUE(place.has_value()) << FString(file).CStr();
		test::rules::WriteFile(*place, FString::Format("{}\n{}\n", firstLine, rule));
		std::vector<SDiagnostic> refusals;
		const auto scope = engine.OpenFolderScope(folder, refusals);
		EXPECT_TRUE(refusals.empty()) << DescribeDiagnostics(refusals).CStr();
		const SRuleExplanation table = engine.Explain(*scope, csv);
		ASSERT_NE(table.Settings.Importer, nullptr) << diagnostics[0].Message.CStr();
		EXPECT_EQ(table.Settings.Importer->Name, "DataTable.Csv");
		EXPECT_EQ(table.Settings.Class, EFileClass::Asset);
	}
}


// ---------------- Rules.cache ----------------

TEST(RulesCache, AListingRoundTripsThroughRulesCacheAndAnUnchangedOneIsNotRewritten)
{
	SEngineFixture fixture("Cache");
	fixture.Tree.WriteEngineRules(EngineDefaults);
	fixture.Tree.WriteProjectRules(FullExample);
	CRulesEngine& engine = fixture.Start();
	const auto project = fixture.Open("/Project");
	fixture.Enter(
		project, "/Project/Тека \"q\"",
		FStringView("FormatVersion: 1\nRules: [ { Match: \"ж*.png\", Labels: [ \"Ліс\\tтабуляція\" ] } ]\n"));

	SRulesListing listing = engine.GetListing();
	ASSERT_EQ(listing.Files.size(), 3u);
	for (SRuleFileListing& file : listing.Files)
	{
		EXPECT_TRUE(file.Diagnostics.empty());
	}
	const std::filesystem::path path = GetRulesCachePath(fixture.Tree.Tree.ProjectDir());
	FString error;
	ASSERT_TRUE(WriteRulesCache(path, listing, &error)) << error.CStr();
	const std::optional<SRulesListing> read = ReadRulesCache(path, &error);
	ASSERT_TRUE(read.has_value()) << error.CStr();
	EXPECT_EQ(*read, listing);

	const std::optional<platform::SFileStat> before = platform::Stat(path);
	ASSERT_TRUE(WriteRulesCache(path, listing));
	const std::optional<platform::SFileStat> after = platform::Stat(path);
	ASSERT_TRUE(before.has_value() && after.has_value());
	EXPECT_EQ(before->Identity, after->Identity) << "an identical cache is left alone";

	const FString text = FormatRulesCache(listing);
	EXPECT_TRUE(text.StartsWith("{\"format\":\"frt.rules.cache\",\"version\":1}\n"));
	EXPECT_TRUE(text.Contains(
		"{\"kind\":\"file\",\"mount\":\"Project\",\"folder\":\"/Project\",\"file\":\"Config/Assets.yml\",\"level\":\"Mount\""));

	// What an older writer spelled with spaces is the same JSON.
	ASSERT_TRUE(
		platform::WriteFileBytes(path, FStringView("{\"format\": \"frt.rules.cache\", \"version\": 1}\n").AsBytes()));
	EXPECT_TRUE(ReadRulesCache(path).has_value());
	ASSERT_TRUE(
		platform::WriteFileBytes(path, FStringView("{\"format\": \"frt.rules.cache\", \"version\": 2}\n").AsBytes()));
	EXPECT_FALSE(ReadRulesCache(path).has_value());
	ASSERT_TRUE(platform::WriteFileBytes(
		path, FStringView("{\"format\": \"frt.rules.cache\", \"version\": 1}\n{\"kind\": \"Rule\"}\n").AsBytes()));
	EXPECT_FALSE(ReadRulesCache(path).has_value());
}

TEST(RulesCache, AFolderNameWithAnUnpairedSurrogateRoundTrips)
{
	// A Windows folder name may hold an unpaired surrogate; the engine keeps it as WTF-8 (U+D800 = ED A0 80) and the
	// cache writes it as its escape, which yaml-cpp refused to read back: the whole cache was lost.
	const FStringView lead("\xED\xA0\x80", 3u);
	const FStringView trail("\xED\xB0\x81", 3u);
	SRulesListing listing;
	SRuleFileListing file;
	file.Origin = SRuleFileOrigin {
		"Project", FString("/Project/Art") + lead + "x", FString("Content/Art") + lead + "x/Assets.yml",
		ERuleFileLevel::Folder
	};
	file.RulesHash = 0x0123456789abcdefull;
	file.Entries.push_back(SRuleListEntry { "Rule", FString("Match: ") + trail + "*.png", 3u, 0 });
	listing.Files.push_back(file);

	SEngineFixture fixture("CacheSurrogate");
	const std::filesystem::path path = GetRulesCachePath(fixture.Tree.Tree.ProjectDir());
	FString error;
	ASSERT_TRUE(WriteRulesCache(path, listing, &error)) << error.CStr();
	EXPECT_TRUE(FormatRulesCache(listing).View().IsValidUtf8());
	const std::optional<SRulesListing> read = ReadRulesCache(path, &error);
	ASSERT_TRUE(read.has_value()) << error.CStr();
	EXPECT_EQ(*read, listing);
}


// ---------------- Review fixes ----------------

TEST(RulesParse, DoubleSettingsMustBeFinite)
{
	for (const FStringView value : { FStringView(".nan"), FStringView(".inf"), FStringView("-.inf") })
	{
		const FString text = FString("FormatVersion: 1\nPresets:\n  Model.Gltf/Odd: { ScaleFactor: ") + value + " }\n";
		const std::vector<SDiagnostic> errors = ParseErrors(text);
		ASSERT_EQ(errors.size(), 1u) << value.GetData() << DescribeDiagnostics(errors).CStr();
		EXPECT_TRUE(HasError(errors, 3u, "ScaleFactor must be a finite number")) << DescribeDiagnostics(errors).CStr();
	}
	std::vector<SDiagnostic> diagnostics;
	EXPECT_NE(Parse("FormatVersion: 1\nPresets:\n  Model.Gltf/Big: { ScaleFactor: 1e300 }\n", diagnostics), nullptr)
		<< DescribeDiagnostics(diagnostics).CStr();
}

TEST(RulesEngine, TheSemanticsHashCoversTheTargetAndIsStable)
{
	SEngineFixture fixture("Semantics");
	CRulesEngine& none = fixture.Start();
	const CRulesEngine again(fixture.Mounts);
	const CRulesEngine d3d12(fixture.Mounts, SRulesOptions { FString("Win64-D3D12") });
	const CRulesEngine headless(fixture.Mounts, SRulesOptions { FString("Win64-Headless") });
	const CRulesEngine headlessFolded(fixture.Mounts, SRulesOptions { FString("win64-headless") });
	EXPECT_NE(none.GetSemanticsHash(), 0u);
	EXPECT_EQ(none.GetSemanticsHash(), again.GetSemanticsHash()) << "the same build and target: the same hash";
	EXPECT_NE(none.GetSemanticsHash(), d3d12.GetSemanticsHash());
	EXPECT_NE(d3d12.GetSemanticsHash(), headless.GetSemanticsHash());
	EXPECT_EQ(headless.GetSemanticsHash(), headlessFolded.GetSemanticsHash())
		<< "the target's canonical spelling counts";
	fixture.Tree.WriteProjectRules("FormatVersion: 1\nRules: [ { Match: \"**\", Cook: Never } ]\n");
	none.LoadMountRules();
	EXPECT_EQ(none.GetSemanticsHash(), again.GetSemanticsHash()) << "rule texts are RulesHash's, not this hash's";
}

TEST(RulesEngine, EveryResultForAMountRootHoldsBothOfItsRuleFilesDiagnostics)
{
	// The mount's Config/Assets.yml and the content root's Assets.yml both report under "/Project", one (Subject,
	// Rules) list the registry replaces whole: whichever entry point reports for the root must return both files'
	// problems, or a watcher event for one file erases the other's RULE001.
	SEngineFixture fixture("MountRootUnion");
	fixture.Tree.WriteProjectRules("FormatVersion: 1\nRulez: []\n");
	fixture.Tree.WriteProjectContent("Assets.yml", "FormatVersion: 1\nScann: {}\n");
	CRulesEngine& engine = fixture.Start();
	const auto countFiles = [] (const std::vector<SDiagnostic>& Diagnostics, FStringView File)
	{
		return static_cast<uint32>(std::count_if(
			Diagnostics.begin(), Diagnostics.end(),
			[&] (const SDiagnostic& D) { return D.Code == Rule001 && D.Subject == "/Project" && D.File == File; }));
	};

	// The scan protocol: OpenScope of the root reports nothing for it, the root's EnterFolder both files.
	std::vector<SDiagnostic> opened;
	const std::shared_ptr<const SScanScope> above = engine.OpenScope("/Project", opened);
	EXPECT_EQ(countFiles(opened, "Config/Assets.yml"), 0u) << DescribeDiagnostics(opened).CStr();
	uint64 hash = 0u;
	std::vector<SDiagnostic> entered;
	const std::filesystem::path rootFile = fixture.Tree.Tree.ProjectContent() / "Assets.yml";
	(void)engine.EnterFolder(above, "/Project", &rootFile, hash, entered);
	EXPECT_EQ(countFiles(entered, "Config/Assets.yml"), 1u) << DescribeDiagnostics(entered).CStr();
	EXPECT_EQ(countFiles(entered, "Content/Assets.yml"), 1u) << DescribeDiagnostics(entered).CStr();

	// A watcher edit that fixes the root's Assets.yml: the mount file's RULE001 is still in the list.
	std::vector<SDiagnostic> fixed;
	(void)engine.EnterFolderFromText(above, "/Project", FStringView("FormatVersion: 1\n"), hash, fixed);
	EXPECT_EQ(countFiles(fixed, "Config/Assets.yml"), 1u) << DescribeDiagnostics(fixed).CStr();
	EXPECT_EQ(countFiles(fixed, "Content/Assets.yml"), 0u);
	std::vector<SDiagnostic> cached;
	(void)engine.EnterFolderCached(above, "/Project", hash, cached);
	EXPECT_EQ(cached, fixed);
	std::vector<SDiagnostic> folderScope;
	(void)engine.OpenFolderScope("/Project", folderScope);
	EXPECT_EQ(countFiles(folderScope, "Config/Assets.yml"), 1u) << DescribeDiagnostics(folderScope).CStr();

	// A mount file event: LoadMountRules returns the mount file's problems with the root file's last read.
	(void)engine.EnterFolderFromText(above, "/Project", FStringView("FormatVersion: 1\nScann: {}\n"), hash, fixed);
	fixture.Tree.WriteProjectRules("FormatVersion: 1\n");
	std::vector<SDiagnostic> loaded;
	engine.LoadMountRules(&loaded);
	EXPECT_EQ(countFiles(loaded, "Config/Assets.yml"), 0u) << DescribeDiagnostics(loaded).CStr();
	EXPECT_EQ(countFiles(loaded, "Content/Assets.yml"), 1u) << DescribeDiagnostics(loaded).CStr();

	// A folder below the root gets neither.
	std::vector<SDiagnostic> below;
	(void)engine.EnterFolderFromText(above, "/Project/Art", std::nullopt, hash, below);
	EXPECT_TRUE(below.empty()) << DescribeDiagnostics(below).CStr();
}

TEST(RulesEngine, AListingsRuleFilesMapToTheRegistrysRuleFileRows)
{
	// The mount file and the content root's Assets.yml share the mount root in an origin; RULEFILES spells the
	// mount file with an empty folder, so ToRuleFileUpsert is the one translation.
	SEngineFixture fixture("RuleFileRows");
	fixture.Tree.WriteProjectRules("FormatVersion: 1\n");
	CRulesEngine& engine = fixture.Start();
	uint64 hash = 0u;
	std::vector<SDiagnostic> diagnostics;
	const auto above = engine.OpenScope("/Project", diagnostics);
	(void)engine.EnterFolderFromText(above, "/Project", FStringView("FormatVersion: 1\n"), hash, diagnostics);
	std::vector<SRuleFileUpsert> rows;
	for (const SRuleFileListing& file : engine.GetListing().Files)
	{
		if (file.Origin.MountName == "Project")
		{
			rows.push_back(ToRuleFileUpsert(file.Origin, file.RulesHash));
			EXPECT_EQ(file.Origin.FolderMountPath, "/Project");
		}
	}
	ASSERT_EQ(rows.size(), 2u);
	const auto find = [&] (FStringView Folder)
	{
		return std::find_if(
			rows.begin(), rows.end(), [&] (const SRuleFileUpsert& R) { return R.FolderMountPath == Folder; });
	};
	ASSERT_NE(find(""), rows.end());
	EXPECT_EQ(find("")->RulesHash, engine.GetMountRulesHash("Project"));
	ASSERT_NE(find("/Project"), rows.end());
	EXPECT_EQ(find("/Project")->RulesHash, hash);
}

TEST(RulesEngine, TheRulesBasisOfAProjectSnapshotFollowsTheEngineFile)
{
	// /Project and the plugins fall back to the engine's file, whose RULEFILES row only Engine.snapshot holds: the
	// basis of AssetRegistry.snapshot covers its RulesHash, Engine.snapshot's basis is the semantics hash alone.
	SEngineFixture fixture("RulesBasis");
	fixture.Tree.WriteEngineRules(EngineDefaults);
	CRulesEngine& engine = fixture.Start();
	const uint64 engineBasis = engine.GetRulesBasis(false);
	const uint64 projectBasis = engine.GetRulesBasis(true);
	EXPECT_EQ(engineBasis, engine.GetSemanticsHash());
	EXPECT_NE(projectBasis, 0u);
	EXPECT_NE(projectBasis, engineBasis);
	const CRulesEngine d3d12(fixture.Mounts, SRulesOptions { FString("Win64-D3D12") });
	EXPECT_NE(d3d12.GetRulesBasis(true), projectBasis) << "the semantics hash is part of it";

	fixture.Tree.WriteProjectRules("FormatVersion: 1\nRules: [ { Match: \"**\", Cook: Never } ]\n");
	engine.LoadMountRules();
	EXPECT_EQ(engine.GetRulesBasis(true), projectBasis) << "the project's own file is its RULEFILES row's business";

	fixture.Tree.WriteEngineRules(FString(EngineDefaults) + "  - { Match: \"**/*.bin\", Cook: Never }\n");
	engine.LoadMountRules();
	EXPECT_NE(engine.GetRulesBasis(true), projectBasis);
	EXPECT_EQ(engine.GetRulesBasis(false), engineBasis);
}

TEST(RulesEngine, TheSemanticsHashCoversEachImportersAnalyzeVersion)
{
	// §5.3: each record's AnalyzeStamp decides whether "any record after an importer upgrade" is re-analyzed, and the warm
	// scan compares an unchanged file's stamp only when its rule chain is re-evaluated: so an importer's new AnalyzeVersion
	// alone changes the semantics hash, and with it both snapshots' RulesBasis, as a new extension claim does (the M9a G1
	// amendment's Model.Gltf bump changed nothing else). AssetRegistryTest's importer-upgrade case runs the whole start.
	SEngineFixture fixture("AnalyzeVersions");
	fixture.Tree.WriteEngineRules(EngineDefaults);
	CRulesEngine& engine = fixture.Start();
	const std::vector<SImporterDesc> table(GetImporters().begin(), GetImporters().end());
	const CRulesEngine same(fixture.Mounts, SRulesOptions { FString(), table });
	EXPECT_EQ(same.GetSemanticsHash(), engine.GetSemanticsHash()) << "the table's own rows: the table's hash";
	EXPECT_EQ(same.GetRulesBasis(true), engine.GetRulesBasis(true));
	std::vector<uint64> hashes { engine.GetSemanticsHash() };
	for (const FStringView name : { FStringView("Model.Gltf"), FStringView("Texture") })
	{
		std::vector<SImporterDesc> upgraded = table;
		const auto row = std::find_if(
			upgraded.begin(), upgraded.end(),
			[&] (const SImporterDesc& Importer) { return FStringView(Importer.Name) == name; });
		ASSERT_NE(row, upgraded.end()) << FString(name).CStr();
		row->AnalyzeVersion = SGuid::Parse("5a1e0c3d7b9f4e2a8c6d0b1f3e5a7c9d").value_or(SGuid {});
		const CRulesEngine newer(fixture.Mounts, SRulesOptions { FString(), upgraded });
		EXPECT_EQ(std::count(hashes.begin(), hashes.end(), newer.GetSemanticsHash()), 0)
			<< "an upgraded " << FString(name).CStr();
		EXPECT_NE(newer.GetRulesBasis(false), engine.GetRulesBasis(false)) << FString(name).CStr();
		EXPECT_NE(newer.GetRulesBasis(true), engine.GetRulesBasis(true)) << FString(name).CStr();
		hashes.push_back(newer.GetSemanticsHash());
	}
}


namespace
{
constexpr FStringLiteral PartlyImporterName = "RulesTest.Partly";
constexpr FStringLiteral PartlySettingsType = "RulesTest.PartlySettings";
constexpr FStringLiteral PartlyExtensions[] = { ".partly" };


// A game importer of the test's own, claiming ".partly", whose settings type is RulesTest.PartlySettings.
class CPartlyImporter final : public IAssetImporter
{
public:
	CPartlyImporter ()
	{
		Desc.Name = PartlyImporterName;
		Desc.Extensions = PartlyExtensions;
		Desc.AnalyzeVersion = SGuid::Parse("3a7c9e1b5d2f4a6c8e0b1d3f5a7c9e2b").value_or(SGuid {});
		Desc.MainType = EAssetTypeIndex::Raw;
		Desc.SettingsType = PartlySettingsType;
		Desc.bAvailable = true;
	}

	virtual const SImporterDesc& GetInfo () const noexcept override { return Desc; }

	virtual bool Analyze (
		const SAnalyzeInput& /*In*/,
		const SResolvedSettings& /*Settings*/,
		SAnalyzeResult& /*Out*/) const override
	{
		return true;
	}

private:
	SImporterDesc Desc {};
};


// CPartlyImporter registered as a game importer of Types' module, with its settings type's schema published
// (SetSettingsTypeForTest); both withdrawn when it goes - on every exit, an ASSERT's early return included, so no later test
// finds a destroyed importer in the game-importer table - and before Types releases the type (declare it after Types).
struct SScopedPartlyImporter
{
	explicit SScopedPartlyImporter (const test::CScopedTestTypes& Types)
	{
		bRegistered = RegisterGameImporter(Importer, Types.GetContext());
		SetSettingsTypeForTest(PartlySettingsType, PartlyImporterName);
	}

	~SScopedPartlyImporter ()
	{
		SetSettingsTypeForTest(FStringView());
		(void)UnregisterGameImporter(Importer);
	}

	SScopedPartlyImporter (const SScopedPartlyImporter&) = delete;
	SScopedPartlyImporter& operator= (const SScopedPartlyImporter&) = delete;

	CPartlyImporter Importer;
	bool bRegistered = false;
};
}


TEST(RulesEngine, ASelectorRulesPresetWithoutAnalyzeRelevantFieldsBindsCleanly)
{
	// A preset whose fields are not Analyze-relevant binds cleanly in a Type or Label rule (the bind-time check adds
	// nothing): a test importer's here, since no Core importer's settings type has such a field after M9a. Every texture
	// setting is Analyze-relevant since M8 (decision 25) and every Model.Gltf setting since M9a (decision 11): the same
	// through their presets is the RULE001 that names the preset, and the setting is not applied.
	const test::CScopedTestTypes types { test::TypeDescOf<rulestypes::SPartlySettings>() };
	const SScopedPartlyImporter importer(types);   // after types: withdrawn before the type goes
	ASSERT_TRUE(importer.bRegistered);
	SEngineFixture fixture("SelectorPreset");   // after the importer: its engine ends before the schema is withdrawn
	fixture.Tree.WriteProjectRules(
		"FormatVersion: 1\nPresets:\n  RulesTest.Partly/Proto: { Lod: High }\n"
		"  Model.Gltf/Proto: { ScaleFactor: 2 }\n  Texture/Proto: { MaxSize: 256 }\n");
	CRulesEngine& engine = fixture.Start();
	const auto project = fixture.Open("/Project");
	std::vector<SDiagnostic> diagnostics;
	const auto partly = fixture.Enter(
		project, "/Project/Partly",
		FStringView("FormatVersion: 1\nRules:\n  - { Type: frt.Raw, Preset: RulesTest.Partly/Proto }\n"), &diagnostics);
	EXPECT_TRUE(diagnostics.empty()) << DescribeDiagnostics(diagnostics).CStr();
	SFileFacts facts;
	facts.Type = reflect::core_types::Get().Raw;
	EXPECT_EQ(FindSetting(engine.ResolveFile(*partly, "/Project/Partly/A.partly", facts), "Lod"), "High");

	diagnostics.clear();
	const auto models = fixture.Enter(
		project, "/Project/Models",
		FStringView("FormatVersion: 1\nRules:\n  - { Type: frt.Model, Preset: Model.Gltf/Proto }\n"), &diagnostics);
	ASSERT_EQ(CountCode(diagnostics, Rule001), 1u) << DescribeDiagnostics(diagnostics).CStr();
	EXPECT_TRUE(diagnostics[0].Message.Contains("'ScaleFactor' through the preset 'Model.Gltf/Proto'"))
		<< diagnostics[0].Message.CStr();
	facts.Type = reflect::core_types::Get().Model;
	EXPECT_EQ(FindSetting(engine.ResolveFile(*models, "/Project/Models/A.gltf", facts), "ScaleFactor"), "1")
		<< "refused: the default stands";

	diagnostics.clear();
	const auto art = fixture.Enter(
		project, "/Project/Art",
		FStringView("FormatVersion: 1\nRules:\n  - { Type: frt.Texture, Preset: Texture/Proto }\n"), &diagnostics);
	ASSERT_EQ(CountCode(diagnostics, Rule001), 1u) << DescribeDiagnostics(diagnostics).CStr();
	EXPECT_TRUE(diagnostics[0].Message.Contains("'MaxSize' through the preset 'Texture/Proto'"))
		<< diagnostics[0].Message.CStr();
	facts.Type = reflect::core_types::Get().Texture;
	EXPECT_EQ(FindSetting(engine.ResolveFile(*art, "/Project/Art/A.png", facts), "MaxSize"), "0")
		<< "refused: the default stands";
}

TEST(RulesEngine, IsSettingsSchemaOfMatchesATableAndEveryTableDerivedFromIt)
{
	// M9c decision 31: the one test of settings, preset and For: matching. Core's tables: Texture.Psd shares Texture's table
	// (one schema), frt.BlenderSettings derives from frt.GltfSettings, nothing else derives. A chain of test types two levels
	// deep matches every level below; a base never matches its derived table; another schema object of the same type is
	// that table.
	const SSettingsSchema* const texture = FindImporter("Texture")->GetSettings();
	const SSettingsSchema* const psd = FindImporter("Texture.Psd")->GetSettings();
	const SSettingsSchema* const gltf = FindImporter("Model.Gltf")->GetSettings();
	const SSettingsSchema* const blender = FindImporter("Model.Blender")->GetSettings();
	const SSettingsSchema* const csv = FindImporter("DataTable.Csv")->GetSettings();
	ASSERT_TRUE(texture != nullptr && psd != nullptr && gltf != nullptr && blender != nullptr && csv != nullptr);
	EXPECT_TRUE(IsSettingsSchemaOf(gltf, gltf));
	EXPECT_TRUE(IsSettingsSchemaOf(blender, blender));
	EXPECT_TRUE(IsSettingsSchemaOf(psd, texture));
	EXPECT_TRUE(IsSettingsSchemaOf(blender, gltf)) << "a .blend takes a Model.Gltf rule";
	EXPECT_FALSE(IsSettingsSchemaOf(gltf, blender)) << "a .gltf never takes a Model.Blender rule";
	EXPECT_FALSE(IsSettingsSchemaOf(texture, gltf));
	EXPECT_FALSE(IsSettingsSchemaOf(blender, texture));
	EXPECT_FALSE(IsSettingsSchemaOf(csv, gltf));
	EXPECT_FALSE(IsSettingsSchemaOf(nullptr, gltf));
	EXPECT_FALSE(IsSettingsSchemaOf(gltf, nullptr));
	EXPECT_FALSE(IsSettingsSchemaOf(nullptr, nullptr));
	const SSettingsSchema gltfCopy = *gltf;
	EXPECT_TRUE(IsSettingsSchemaOf(&gltfCopy, gltf));
	EXPECT_TRUE(IsSettingsSchemaOf(blender, &gltfCopy));

	const test::CScopedTestTypes types {
		test::TypeDescOf<rulestypes::SBaseSettings>(), test::TypeDescOf<rulestypes::SMidSettings>(),
		test::TypeDescOf<rulestypes::SLeafSettings>()
	};
	ASSERT_TRUE(types.IsRegistered());
	const auto schemaOf = [] (FStringView TypeName)
	{
		SSettingsSchema schema;
		schema.TypeName = TypeName;
		schema.Type = reflect::CTypeRegistry::Get().Find(TypeName).Type;
		return schema;
	};
	const SSettingsSchema base = schemaOf("RulesTest.BaseSettings");
	const SSettingsSchema mid = schemaOf("RulesTest.MidSettings");
	const SSettingsSchema leaf = schemaOf("RulesTest.LeafSettings");
	ASSERT_TRUE(
		base.Type != reflect::InvalidTypeId && mid.Type != reflect::InvalidTypeId
		&& leaf.Type != reflect::InvalidTypeId);
	EXPECT_TRUE(IsSettingsSchemaOf(&leaf, &mid));
	EXPECT_TRUE(IsSettingsSchemaOf(&leaf, &base)) << "every level of the chain";
	EXPECT_TRUE(IsSettingsSchemaOf(&mid, &base));
	EXPECT_FALSE(IsSettingsSchemaOf(&base, &mid));
	EXPECT_FALSE(IsSettingsSchemaOf(&base, &leaf));
	EXPECT_FALSE(IsSettingsSchemaOf(&mid, &leaf));
	EXPECT_FALSE(IsSettingsSchemaOf(&leaf, gltf));
	EXPECT_FALSE(IsSettingsSchemaOf(blender, &base));
}


namespace
{
constexpr FStringLiteral BlendLikeImporterName = "RulesTest.BlendLike";
constexpr FStringLiteral BlendLikeExtensions[] = { ".blendlike" };
constexpr FStringLiteral BlenderSettingsType = "frt.BlenderSettings";


// A game importer of the test's own on Model.Blender's settings table (frt.BlenderSettings, derived from frt.GltfSettings):
// the engine-level proof that derived matching follows a file's settings table, whatever importer uses it. It was written
// while Model.Blender had no implementation (its `.blend` stayed Unclaimed until M9c's piece M); a real `.blend` takes the same
// rules and presets in BlenderImporterTest's settings case.
class CBlendLikeImporter final : public IAssetImporter
{
public:
	CBlendLikeImporter ()
	{
		Desc.Name = BlendLikeImporterName;
		Desc.Extensions = BlendLikeExtensions;
		Desc.AnalyzeVersion = SGuid::Parse("6e2b8d4f1a3c4e5f9b7d2c4a6e8f0b1d").value_or(SGuid {});
		Desc.MainType = EAssetTypeIndex::Model;
		Desc.SettingsType = BlenderSettingsType;
		Desc.bAvailable = true;
	}

	virtual const SImporterDesc& GetInfo () const noexcept override { return Desc; }

	virtual bool Analyze (
		const SAnalyzeInput& /*In*/,
		const SResolvedSettings& /*Settings*/,
		SAnalyzeResult& /*Out*/) const override
	{
		return true;
	}

private:
	SImporterDesc Desc {};
};


// CBlendLikeImporter registered as a game importer of Types' module, withdrawn on every exit (declare it after Types).
struct SScopedBlendLikeImporter
{
	explicit SScopedBlendLikeImporter (const test::CScopedTestTypes& Types)
	{
		bRegistered = RegisterGameImporter(Importer, Types.GetContext());
	}

	~SScopedBlendLikeImporter () { (void)UnregisterGameImporter(Importer); }

	SScopedBlendLikeImporter (const SScopedBlendLikeImporter&) = delete;
	SScopedBlendLikeImporter& operator= (const SScopedBlendLikeImporter&) = delete;

	CBlendLikeImporter Importer;
	bool bRegistered = false;
};
}


TEST(RulesEngine, AModelGltfRuleAndPresetReachADerivedTableButAModelBlenderOneNeverReachesAGltf)
{
	// M9c decision 31 through the engine: on a file of Model.Blender's table (a .blendlike, see CBlendLikeImporter) a `For:
	// Model.Gltf` rule and a `Model.Gltf/<Name>` preset set the inherited fields at their indices, and Model.Blender's own
	// rule and preset set the rest; on a .gltf only the Model.Gltf ones apply. First rule that sets a field wins, as for any
	// table: ScaleFactor is the Model.Gltf preset's (rule 2), not the Model.Blender preset's (rule 4).
	const test::CScopedTestTypes types { test::TypeDescOf<rulestypes::SPartlySettings>() };
	const SScopedBlendLikeImporter importer(types);   // after types: withdrawn before the module goes
	ASSERT_TRUE(importer.bRegistered);
	SEngineFixture fixture("DerivedTables");   // after the importer: its engine ends first
	fixture.Tree.WriteProjectRules(
		"FormatVersion: 1\n"
		"Presets:\n"
		"  Model.Gltf/Hero: { ScaleFactor: 2, Tangents: Import }\n"
		"  Model.Blender/Main: { Scene: Main, ScaleFactor: 3 }\n"
		"Rules:\n"                                                                            // 5
		"  - { Match: \"Props/**\", For: Model.Gltf, Settings: { Hierarchy: Preserve } }\n"   // 6
		"  - { Match: \"Props/**\", Preset: Model.Gltf/Hero }\n"                              // 7
		"  - { Match: \"Props/**\", For: Model.Blender, Settings: { Collection: Export, ApplyModifiers: false } }\n"
		"  - { Match: \"Props/**\", Preset: Model.Blender/Main }\n");
	CRulesEngine& engine = fixture.Start();
	const auto project = fixture.Open("/Project");

	const SEffectiveFileSettings blend = engine.ResolveFile(*project, "/Project/Props/Ship.blendlike", {}, true);
	ASSERT_NE(blend.Importer, nullptr);
	EXPECT_EQ(FStringView(blend.Importer->Name), FStringView(BlendLikeImporterName));
	EXPECT_EQ(blend.Settings.Table, FindImporter("Model.Blender")->GetSettings());
	EXPECT_EQ(FindSetting(blend, "Hierarchy"), "Preserve") << "a For: Model.Gltf rule";
	EXPECT_EQ(FindSetting(blend, "ScaleFactor"), "2") << "a Model.Gltf preset, the first rule that sets it";
	EXPECT_EQ(FindSetting(blend, "Tangents"), "Import");
	EXPECT_EQ(FindSetting(blend, "Collection"), "Export");
	EXPECT_EQ(FindSetting(blend, "ApplyModifiers"), "false");
	EXPECT_EQ(FindSetting(blend, "Scene"), "Main");
	EXPECT_EQ(FindSetting(blend, "IncludeHidden"), "false") << "no rule sets it: the default";
	const SProvenance* hierarchy = FindProvenance(blend, "Hierarchy");
	ASSERT_NE(hierarchy, nullptr);
	EXPECT_EQ(hierarchy->Line, 6u);
	const SProvenance* scale = FindProvenance(blend, "ScaleFactor");
	ASSERT_NE(scale, nullptr);
	EXPECT_EQ(scale->Line, 7u);

	const SEffectiveFileSettings gltf = engine.ResolveFile(*project, "/Project/Props/Ship.gltf", {}, true);
	ASSERT_NE(gltf.Importer, nullptr);
	EXPECT_EQ(gltf.Settings.Table, FindImporter("Model.Gltf")->GetSettings());
	EXPECT_EQ(gltf.Settings.Values.size(), 3u);
	EXPECT_EQ(FindSetting(gltf, "Hierarchy"), "Preserve");
	EXPECT_EQ(FindSetting(gltf, "ScaleFactor"), "2") << "never the Model.Blender preset's 3";
	EXPECT_EQ(FindSetting(gltf, "Tangents"), "Import");
	EXPECT_EQ(FindSetting(gltf, "Scene"), "") << "no such field in Model.Gltf's table";

	// Only Model.Blender's rules: a .gltf keeps every default.
	const auto own = fixture.Enter(
		project, "/Project/Own",
		FStringView(
			"FormatVersion: 1\nRules:\n"
			"  - { Match: \"*\", For: Model.Blender, Settings: { ScaleFactor: 5, Scene: Other } }\n  - { Match: \"*\", Preset: Model.Blender/Main }\n"));
	EXPECT_EQ(FindSetting(engine.ResolveFile(*own, "/Project/Own/A.gltf"), "ScaleFactor"), "1");
	EXPECT_EQ(FindSetting(engine.ResolveFile(*own, "/Project/Own/A.blendlike"), "ScaleFactor"), "5");
	EXPECT_EQ(FindSetting(engine.ResolveFile(*own, "/Project/Own/A.blendlike"), "Scene"), "Other");
}

TEST(RulesEngine, LoadsOfTheMountFilesAreSerialised)
{
	SEngineFixture fixture("ConcurrentLoads");
	fixture.Tree.WriteProjectRules("FormatVersion: 1\nRules: [ { Match: \"**\", Cook: Never } ]\n");
	CRulesEngine& engine = fixture.Start();
	std::atomic<uint32> wrong { 0u };
	std::vector<std::thread> threads;
	for (uint32 t = 0u; t < 4u; ++t)
	{
		threads.emplace_back([&engine, &wrong, t]
		{
			for (uint32 i = 0u; i < 20u; ++i)
			{
				if ((i + t) % 2u == 0u)
				{
					engine.LoadMountRules();
				}
				std::vector<SDiagnostic> diagnostics;
				const auto scope = engine.OpenScope("/Project", diagnostics);
				if (!diagnostics.empty() || engine.ResolveFile(*scope, "/Project/A.png").CookRule != ECookRule::Never)
				{
					wrong.fetch_add(1u);
				}
			}
		});
	}
	for (std::thread& thread : threads)
	{
		thread.join();
	}
	EXPECT_EQ(wrong.load(), 0u);

	// The last load read the file as it is now, so only the edit below changes anything.
	fixture.Tree.WriteProjectRules("FormatVersion: 1\nRules: [ { Match: \"**\", Cook: Always } ]\n");
	std::vector<FString> changed;
	engine.LoadMountRules(nullptr, &changed);
	EXPECT_EQ(changed, (std::vector<FString> { "Project" }));
	changed.clear();
	engine.LoadMountRules(nullptr, &changed);
	EXPECT_TRUE(changed.empty());
}

TEST(RulesEngine, TheAncestorWalkFindsTheRuleFileAsTheScannerDoes)
{
	SEngineFixture fixture("AncestorSpelling");
	const std::filesystem::path art = fixture.Tree.Tree.ProjectContent() / "Art";
	const std::filesystem::path ruleFile = art / "assets.yml";
	frt::test::rules::WriteFile(ruleFile, "FormatVersion: 1\nRules: [ { Match: \"**\", Cook: Never } ]\n");
	frt::test::rules::WriteFile(art / "Rocks" / "A.png", "x");
	CRulesEngine& engine = fixture.Start();

	// A scan enters the folder with the spelling its listing holds.
	const auto project = fixture.Open("/Project");
	uint64 hash = 0u;
	std::vector<SDiagnostic> diagnostics;
	const auto root = engine.EnterFolder(project, "/Project", nullptr, hash, diagnostics);
	engine.EnterFolder(root, "/Project/Art", &ruleFile, hash, diagnostics);
	EXPECT_TRUE(diagnostics.empty()) << DescribeDiagnostics(diagnostics).CStr();
	EXPECT_NE(hash, 0u);
	const auto listedFile = [&engine] () -> FString
	{
		for (const SRuleFileListing& file : engine.GetListing().Files)
		{
			if (file.Origin.FolderMountPath == "/Project/Art")
			{
				return file.Origin.File;
			}
		}
		return FString("(not listed)");
	};
	EXPECT_EQ(listedFile(), "Content/Art/assets.yml");

	// Opening a subtree below it, or the folder itself, finds and records the same file.
	const auto rocks = fixture.Open("/Project/Art/Rocks");
	EXPECT_EQ(engine.ResolveFile(*rocks, "/Project/Art/Rocks/A.png").CookRule, ECookRule::Never);
	EXPECT_EQ(listedFile(), "Content/Art/assets.yml") << "the on-disk spelling, as the scan recorded it";
	diagnostics.clear();
	const auto folder = engine.OpenFolderScope("/Project/Art", diagnostics);
	EXPECT_TRUE(diagnostics.empty()) << DescribeDiagnostics(diagnostics).CStr();
	EXPECT_EQ(engine.ResolveFile(*folder, "/Project/Art/A.png").CookRule, ECookRule::Never);
	EXPECT_EQ(listedFile(), "Content/Art/assets.yml");

	// The file gone (a listing says so): the folder has no rules and leaves the listing.
	std::error_code ec;
	std::filesystem::remove(ruleFile, ec);
	const auto bare = fixture.Open("/Project/Art/Rocks");
	EXPECT_EQ(engine.ResolveFile(*bare, "/Project/Art/Rocks/A.png").CookRule, ECookRule::Auto);
	EXPECT_EQ(listedFile(), "(not listed)");
}

TEST(RulesEngine, OnACaseSensitiveFolderTheAncestorWalkTakesAnySpellingAndPrefersTheReservedOne)
{
	SEngineFixture fixture("AncestorCaseSensitive");
	const std::filesystem::path art = fixture.Tree.Tree.ProjectContent() / "Art";
	frt::test::rules::MakeDirectories(art);
	if (!test::discovery::MakeCaseSensitive(art))
	{
		GTEST_SKIP() << "cannot make a directory case-sensitive here";
	}
	frt::test::rules::WriteFile(art / "assets.yml", "FormatVersion: 1\nRules: [ { Match: \"**\", Cook: Never } ]\n");
	CRulesEngine& engine = fixture.Start();
	const auto lower = fixture.Open("/Project/Art/Rocks");
	EXPECT_EQ(engine.ResolveFile(*lower, "/Project/Art/Rocks/A.png").CookRule, ECookRule::Never)
		<< "\"assets.yml\" is the folder's rule file";

	frt::test::rules::WriteFile(art / "Assets.yml", "FormatVersion: 1\nRules: [ { Match: \"**\", Cook: Always } ]\n");
	const auto both = fixture.Open("/Project/Art/Rocks");
	EXPECT_EQ(engine.ResolveFile(*both, "/Project/Art/Rocks/A.png").CookRule, ECookRule::Always)
		<< "the reserved spelling wins";
	const SRulesListing listing = engine.GetListing();
	const auto entry = std::find_if(
		listing.Files.begin(), listing.Files.end(),
		[] (const SRuleFileListing& File) { return File.Origin.FolderMountPath == "/Project/Art"; });
	ASSERT_NE(entry, listing.Files.end());
	EXPECT_EQ(entry->Origin.File, "Content/Art/Assets.yml");

	// Two spellings, neither reserved: the walk binds what the scanner binds (the first under the fold, then bytes,
	// "ASSETS.YML"), whatever order the folder lists them in.
	std::filesystem::remove(art / "Assets.yml");
	frt::test::rules::WriteFile(art / "ASSETS.YML", "FormatVersion: 1\nRules: [ { Match: \"**\", Chunk: 7 } ]\n");
	const auto two = fixture.Open("/Project/Art/Rocks");
	EXPECT_EQ(engine.ResolveFile(*two, "/Project/Art/Rocks/A.png").Chunk, 7u);
	jobs::SWorkerPoolDesc poolDesc;
	poolDesc.ThreadCount = 2u;
	poolDesc.Name = "Rules Test";
	jobs::CWorkerPool pool(poolDesc);
	const SScanBatch batch =
		CMountScanner::ScanBlocking(pool, *fixture.Mounts.Find("Project"), "/Project/Art", engine, nullptr);
	ASSERT_FALSE(batch.Folders.empty());
	EXPECT_TRUE(batch.Folders[0].bHasRuleFile);
	const SRulesListing after = engine.GetListing();
	const auto bound = std::find_if(
		after.Files.begin(), after.Files.end(),
		[] (const SRuleFileListing& File) { return File.Origin.FolderMountPath == "/Project/Art"; });
	ASSERT_NE(bound, after.Files.end());
	EXPECT_EQ(bound->Origin.File, "Content/Art/ASSETS.YML");
}


// ---------------- The file's meta (M4) ----------------

/**
 * A meta applies last (importer default < rules < meta) and its values name it in their provenance: an Importer pin
 * over the extension claim and a rule's Importer, Cook and Chunk over the rules', Settings over a preset's, a Targets
 * block for the full target over the platform's over Settings, Labels as authored labels a Label selector matches. A
 * pin is still subject to Importers.Exclude; an unknown pin pins nothing; a value that is no value of its field and
 * an unknown field are left out. A non-empty SubAssets changes the Analyze hash.
 */
TEST(RulesEngine, AMetaAppliesLastAndNamesItselfInTheProvenance)
{
	SEngineFixture fixture("Мета");
	fixture.Tree.WriteProjectRules(
		"FormatVersion: 1\n"
		"Importers: { Exclude: [ Model.Gltf ] }\n"
		"Presets:\n"
		"  Texture/Big: { MaxSize: 4096, ColorSpace: Linear }\n"
		"Rules:\n"
		"  - { Label: hero, Cook: Never }\n"
		"  - { Match: \"**/*.png\", Preset: Texture/Big, Cook: Always, Chunk: 2, Labels: [ RuleLabel ] }\n");
	CRulesEngine& engine = fixture.Start(SRulesOptions { "Win64-Headless" });
	const auto project = fixture.Open("/Project");

	SAssetMeta meta;
	meta.Cook = ECookRule::EditorOnly;
	meta.Chunk = 5u;
	meta.Labels = { "Hero" };
	ASSERT_TRUE(
		reflect::ParseYaml("MaxSize: 512\nColorSpace: normal\nMips: Sideways\nNoSuchField: 1\n", meta.Settings));
	ASSERT_TRUE(reflect::ParseYaml("Win64: { MaxSize: 256 }\nWin64-Headless: { MaxSize: 128 }\n", meta.Targets));
	const SFileFacts facts { reflect::core_types::Get().Texture, &meta };

	const SEffectiveFileSettings plain = engine.ResolveFile(*project, "/Project/Art/Камінь.png");
	const SEffectiveFileSettings withMeta = engine.ResolveFile(*project, "/Project/Art/Камінь.png", facts);
	EXPECT_EQ(plain.CookRule, ECookRule::Always);
	EXPECT_EQ(withMeta.CookRule, ECookRule::EditorOnly) << "the meta's Cook beats every rule, a Label rule's too";
	EXPECT_EQ(withMeta.Chunk, 5u);
	EXPECT_EQ(withMeta.RuleLabels, std::vector<FString> { "RuleLabel" });
	EXPECT_EQ(withMeta.AuthoredLabels, std::vector<FString> { "Hero" });
	EXPECT_EQ(FindSetting(withMeta, "MaxSize"), "128") << "the full target's block beats the platform's and Settings";
	EXPECT_EQ(FindSetting(withMeta, "ColorSpace"), "Normal") << "an enum value in its canonical spelling";
	EXPECT_EQ(FindSetting(withMeta, "Mips"), "Box") << "no value of Mips: the rules' value stands";
	const FString metaFile = "Content/Art/Камінь.png.meta";
	EXPECT_EQ(FindProvenance(withMeta, "Cook")->File, metaFile);
	EXPECT_EQ(FindProvenance(withMeta, "Chunk")->File, metaFile);
	EXPECT_EQ(FindProvenance(withMeta, "MaxSize")->File, metaFile);
	EXPECT_EQ(FindProvenance(withMeta, "MaxSize")->Line, 2u) << "the line of the Targets key";
	EXPECT_EQ(FindProvenance(withMeta, "ColorSpace")->Line, 2u);
	EXPECT_TRUE(FindProvenance(withMeta, "Mips")->File.IsEmpty()) << "the importer's default stands";
	EXPECT_NE(FindProvenance(withMeta, "Labels.Hero"), nullptr);
	EXPECT_NE(withMeta.Settings.AnalyzeHash, plain.Settings.AnalyzeHash)
		<< "every Texture setting is Analyze-relevant since M8 (decision 25)";

	// A Label rule matches the meta's labels (under the fold), never a rule's.
	SAssetMeta labelled;
	labelled.Labels = { "HERO" };
	EXPECT_EQ(
		engine.ResolveFile(*project, "/Project/Art/A.png", SFileFacts { reflect::core_types::Get().Texture, &labelled })
			.CookRule,
		ECookRule::Never);

	// The pin: over the extension claim and Scan.Raw alike; Importers.Exclude still applies; an unknown name pins nothing.
	SAssetMeta pinned;
	pinned.Importer = "raw";
	const SEffectiveFileSettings raw =
		engine.ResolveFile(*project, "/Project/Art/A.png", SFileFacts { reflect::InvalidTypeId, &pinned });
	EXPECT_EQ(raw.Class, EFileClass::Raw);
	EXPECT_EQ(FindProvenance(raw, "Importer")->File, "Content/Art/A.png.meta");
	pinned.Importer = "Texture";
	EXPECT_EQ(
		engine.ResolveFile(*project, "/Project/Notes/a.dat", SFileFacts { reflect::InvalidTypeId, &pinned }).Class,
		EFileClass::Asset)
		<< "a pin claims a file no importer claims by extension";
	pinned.Importer = "Model.Gltf";
	EXPECT_EQ(
		engine.ResolveFile(*project, "/Project/Art/A.png", SFileFacts { reflect::InvalidTypeId, &pinned }).Class,
		EFileClass::Unclaimed);
	pinned.Importer = "Nonsense";
	const SRuleExplanation unknown =
		engine.Explain(*project, "/Project/Art/A.png", SFileFacts { reflect::InvalidTypeId, &pinned });
	EXPECT_EQ(unknown.Settings.Importer, FindImporter("Texture"));
	EXPECT_TRUE(std::any_of(
		unknown.Notes.begin(), unknown.Notes.end(),
		[] (const FString& Note) { return Note.View().Contains(FStringView("Nonsense")); }));

	SAssetMeta withSubAssets;
	ASSERT_TRUE(reflect::ParseYaml("Renamed: { \"mesh:Body\": \"mesh:Torso\" }\n", withSubAssets.SubAssets));
	const uint64 renamed =
		engine.ResolveFile(*project, "/Project/Art/A.png", SFileFacts { reflect::InvalidTypeId, &withSubAssets })
			.Settings.AnalyzeHash;
	EXPECT_NE(renamed, plain.Settings.AnalyzeHash) << "SubAssets enters the Analyze hash";
	ASSERT_TRUE(reflect::ParseYaml("Renamed: { \"mesh:Body\": \"mesh:Chest\" }\n", withSubAssets.SubAssets));
	EXPECT_NE(
		engine.ResolveFile(*project, "/Project/Art/A.png", SFileFacts { reflect::InvalidTypeId, &withSubAssets })
			.Settings.AnalyzeHash,
		renamed);
}

// The meta's RebuildNonce enters the Analyze hash of a file whose meta holds one, and of no other: every other hash is what
// the values of the settings alone give, as it was before there was a nonce, so no record of a project is analyzed again.
TEST(RulesEngine, ANonceEntersTheAnalyzeHashOnlyWhereAMetaHoldsOne)
{
	SEngineFixture fixture("Nonce");
	fixture.Tree.WriteProjectRules(
		"FormatVersion: 1\nRules:\n  - { Match: \"**/*.png\", For: Texture, Settings: { MaxSize: 512 } }\n");
	CRulesEngine& engine = fixture.Start();
	const auto project = fixture.Open("/Project");
	const auto hashOf = [&] (const SAssetMeta* Meta)
	{
		return engine
			.ResolveFile(*project, "/Project/Art/A.png", SFileFacts { reflect::core_types::Get().Texture, Meta })
			.Settings;
	};
	const auto hashValues = [] (const SResolvedSettings& Settings)
	{
		FString text;
		for (const SSettingValue& value : Settings.Values)
		{
			const SSettingsField& field = Settings.Table->Fields[value.Field];
			if (field.bAnalyzeRelevant)
			{
				text += field.Name;
				text += '\0';
				text += value.Text;
				text += '\0';
			}
		}
		return hash::Xxh3_64(text.View());
	};
	SAssetMeta meta;
	meta.Guid = SGuid::Parse("a1b2c3d4e5f647a8b9c0d1e2f3a4b5c6").value_or(SGuid {});
	meta.Labels = { "Hero" };
	const SResolvedSettings without = hashOf(nullptr);
	ASSERT_NE(without.Table, nullptr);
	EXPECT_EQ(without.AnalyzeHash, hashValues(without));
	EXPECT_EQ(hashOf(&meta).AnalyzeHash, without.AnalyzeHash) << "a meta that changes no setting changes no hash";

	const SGuid first = SGuid::Parse("1c7e0a9b33d24f1e9a6b0c1d2e3f4a5b").value_or(SGuid {});
	meta.RebuildNonce = first;
	const uint64 withFirst = hashOf(&meta).AnalyzeHash;
	EXPECT_NE(withFirst, without.AnalyzeHash);
	meta.RebuildNonce = SGuid::Parse("2c7e0a9b33d24f1e9a6b0c1d2e3f4a5b").value_or(SGuid {});
	EXPECT_NE(hashOf(&meta).AnalyzeHash, withFirst) << "another nonce is another hash";
	meta.RebuildNonce = first;
	EXPECT_EQ(hashOf(&meta).AnalyzeHash, withFirst);
	meta.RebuildNonce.reset();
	EXPECT_EQ(hashOf(&meta).AnalyzeHash, without.AnalyzeHash) << "taken out again, the hash is the old one";
}

// The Safety switches (§4.8) come from a mount's own Config/Assets.yml, defaults for what it does not say, nothing from
// the engine's file for another mount; the reader for hosts gives the defaults for a missing or malformed file.
TEST(RulesEngine, SafetySwitchesAreAMountsOwnAndReadableBeforeAnyRegistry)
{
	SEngineFixture fixture("Безпека");
	fixture.Tree.WriteEngineRules("FormatVersion: 1\nSafety: { OrphanPairing: false }\n");
	fixture.Tree.WriteProjectRules(
		"FormatVersion: 1\nSafety: { AutoRepairMetas: false, GuestProcesses: true, BuilderSourceGuard: false }\n");
	CRulesEngine& engine = fixture.Start();
	const SSafetySwitches project = engine.GetSafety("Project");
	EXPECT_FALSE(project.bAutoRepairMetas);
	EXPECT_TRUE(project.bGuestProcesses);
	EXPECT_FALSE(project.bBuilderSourceGuard);
	EXPECT_TRUE(project.bOrphanPairing) << "the engine's file sets /Engine's switches only";
	EXPECT_TRUE(project.bDerivedAutoGuids);
	EXPECT_FALSE(engine.GetSafety("Engine").bOrphanPairing);
	EXPECT_TRUE(engine.GetSafety("Engine").bAutoRepairMetas);
	EXPECT_TRUE(engine.GetSafety("Plugin.Nobody").bAutoRepairMetas);

	EXPECT_TRUE(ReadSafetyOfRuleFile(fixture.Tree.ProjectRules()).bGuestProcesses);
	EXPECT_FALSE(ReadSafetyOfRuleFile(fixture.Tree.EngineRules()).bOrphanPairing);
	EXPECT_FALSE(ReadSafetyOfRuleFile(fixture.Tree.ProjectRules().parent_path() / "Missing.yml").bGuestProcesses);
	frt::test::rules::WriteFile(fixture.Tree.ProjectRules(), "FormatVersion: 1\nSafety: { AutoRepairMetas: maybe }\n");
	EXPECT_TRUE(ReadSafetyOfRuleFile(fixture.Tree.ProjectRules()).bAutoRepairMetas)
		<< "a malformed file gives the defaults";
}
