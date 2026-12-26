// The two mount-level sections of a rule file that say what a package holds (design §3.5.3, §10.6, §10.9): PrimaryAssetTypes,
// whose Cook: is a type's cook rule where no folder and no file has one and whose Directories say where the type belongs, and
// Cook, with the keys that ship besides those code marks (CookedTags) and the package's path lookup. Both over real rule files
// of a scratch project; what a file may write there and who owns which key is checked by the messages.
#include <gtest/gtest.h>

#include <algorithm>
#include <memory>
#include <optional>
#include <vector>

#include "Assets/Catalog/CatalogTestTypes.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "TestCommon.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Meta/MetaFile.h"
#include "Assets/Pipeline/Rules.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;
using frt::test::rules::CRulesTree;
using frt::test::rules::DescribeDiagnostics;
using frt::test::rules::FindProvenance;


namespace
{
[[nodiscard]] SRuleFileOrigin MountFile (FStringView Mount)
{
	return SRuleFileOrigin {
		FString(Mount), JoinMountPath(Mount, FStringView()), FString("Config/Assets.yml"), ERuleFileLevel::Mount
	};
}

// The errors of a mount file's text, joined; empty when it is accepted.
[[nodiscard]] FString ErrorsOf (FStringView Text, FStringView Mount = "Project")
{
	std::vector<SDiagnostic> diagnostics;
	const std::shared_ptr<const CRuleFile> file = CRuleFile::Parse(Text, MountFile(Mount), diagnostics);
	EXPECT_EQ(file == nullptr, !diagnostics.empty());
	FString errors;
	for (const SDiagnostic& diagnostic : diagnostics)
	{
		EXPECT_EQ(diagnostic.Code, Rule001);
		errors.AppendFormat("{}{}: {}", errors.IsEmpty() ? "" : "\n", diagnostic.Line, diagnostic.Message);
	}
	return errors;
}


struct SResolved
{
	ECookRule Cook = ECookRule::Auto;
	FString Source;   // "file:line"

	bool operator== (const SResolved&) const = default;
};


void PrintTo (const SResolved& Resolved, std::ostream* Out)
{
	*Out << enum_::ToString(Resolved.Cook).GetData() << " from " << Resolved.Source.CStr();
}

[[nodiscard]] SResolved ResolveCook (const CRulesEngine& Rules, FStringView Path, reflect::TypeId Type)
{
	std::vector<SDiagnostic> diagnostics;
	const std::shared_ptr<const SScanScope> scope = Rules.OpenFolderScope(GetMountPathParent(Path), diagnostics);
	EXPECT_TRUE(diagnostics.empty()) << DescribeDiagnostics(diagnostics).CStr();
	SFileFacts facts;
	facts.Type = Type;
	const SEffectiveFileSettings settings = Rules.ResolveFile(*scope, Path, facts);
	const SProvenance* source = FindProvenance(settings, "Cook");
	return {
		settings.CookRule,
		source != nullptr && !source->File.IsEmpty()
			? FString::Format("{}:{}", source->File, source->Line)
			: FString("default")
	};
}
}


TEST(RulesCookTest, ATypesCookRuleAppliesWhereNoFolderAndNoFileHasOne)
{
	FRT_TEST_MEMORY_POOL();
	const test::catalog::CCatalogTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	const CRulesTree tree("PrimaryTypesCook");
	for (const FStringView folder : { FStringView("Data/Museum/Note.txt"), FStringView("Other/Note.txt") })
	{
		tree.WriteProjectContent(folder, "a folder to resolve in");
	}
	tree.WriteEngineRules(
		"FormatVersion: 1\nPrimaryAssetTypes:\n  - { Type: CatalogTest.Relic, Cook: EditorOnly }\n  - { Type: CatalogTest.Gear, Cook: DevelopmentOnly }\n");
	tree.WriteProjectRules(
		"FormatVersion: 1\n"
		"Rules:\n"
		"  - { Match: \"Data/Kept.frt\", Cook: Auto }\n"
		"PrimaryAssetTypes:\n"
		"  - { Type: CatalogTest.Relic, Directories: [ \"Data/Museum/**\" ], Cook: Always }\n"
		"  - { Type: CatalogTest.Relic, Directories: [ \"Data/**\" ], Cook: Never }\n"
		"  - { Type: CatalogTest.Shield, Directories: [ \"Data/**\" ] }\n");
	tree.WriteProjectContent(
		"Data/Shipped/Assets.yml", "FormatVersion: 1\nRules:\n  - { Match: \"*.frt\", Cook: Always }\n");
	CRulesEngine rules(tree.Resolve());
	rules.LoadMountRules();

	EXPECT_EQ(
		ResolveCook(rules, "/Project/Data/Museum/Crown.frt", types.Relic),
		(SResolved { ECookRule::Always, "Config/Assets.yml:5" }))
		<< "the first entry that fits";
	EXPECT_EQ(
		ResolveCook(rules, "/Project/Data/Crown.frt", types.Relic),
		(SResolved { ECookRule::Never, "Config/Assets.yml:6" }));
	EXPECT_EQ(ResolveCook(rules, "/Project/Other/Crown.frt", types.Relic).Cook, ECookRule::EditorOnly)
		<< "in neither: the engine's entry";
	EXPECT_EQ(ResolveCook(rules, "/Project/Data/Shipped/Crown.frt", types.Relic).Cook, ECookRule::Always)
		<< "a folder's rule is stronger";
	EXPECT_EQ(
		ResolveCook(rules, "/Project/Data/Kept.frt", types.Relic),
		(SResolved { ECookRule::Auto, "Config/Assets.yml:3" }))
		<< "a file's too, whatever it says";
	EXPECT_EQ(ResolveCook(rules, "/Project/Data/Boots.frt", types.Gear).Cook, ECookRule::DevelopmentOnly)
		<< "any type, primary or not";
	EXPECT_EQ(ResolveCook(rules, "/Project/Data/Helm.frt", types.Helmet).Cook, ECookRule::DevelopmentOnly)
		<< "a type derived from the entry's too";
	EXPECT_EQ(ResolveCook(rules, "/Project/Data/Kite.frt", types.Shield), (SResolved { ECookRule::Auto, "default" }))
		<< "Directories alone change no cook rule";
	EXPECT_EQ(
		ResolveCook(rules, "/Project/Data/Crown.frt", reflect::InvalidTypeId),
		(SResolved { ECookRule::Auto, "default" }))
		<< "no type is known yet";

	// The meta stays the strongest.
	SAssetMeta meta;
	meta.Cook = ECookRule::Always;
	std::vector<SDiagnostic> diagnostics;
	const std::shared_ptr<const SScanScope> scope = rules.OpenFolderScope("/Project/Data", diagnostics);
	EXPECT_EQ(
		rules.ResolveFile(*scope, "/Project/Data/Crown.frt", SFileFacts { types.Relic, &meta }).CookRule,
		ECookRule::Always);
}

TEST(RulesCookTest, WhetherTheStoredCookRuleAnswersForATargetIsAskedOfTheFilesThatReachTheFolder)
{
	FRT_TEST_MEMORY_POOL();
	const test::catalog::CCatalogTestTypes types;
	const CRulesTree tree("StoredCookRules");
	tree.WriteProjectRules(
		"FormatVersion: 1\nRules:\n  - { Match: \"*.png\", Cook: Never, Targets: { Win64-Headless: { Chunk: 2 } } }\n");
	tree.WriteProjectContent("Art/Assets.yml", "FormatVersion: 1\n");
	CRulesEngine plain(tree.Resolve());
	plain.LoadMountRules();
	const auto isSame = [] (const CRulesEngine& Rules, FStringView Folder, reflect::TypeId Type)
	{
		std::vector<SDiagnostic> diagnostics;
		return Rules.IsCookRuleSameForEveryTarget(*Rules.OpenFolderScope(Folder, diagnostics), Type);
	};
	EXPECT_TRUE(isSame(plain, "/Project/Art", types.Gear)) << "a target's Chunk: is no cook rule";
	EXPECT_TRUE(plain.IsCookRuleSameForEveryTarget());

	tree.WriteProjectContent(
		"Art/Assets.yml", "FormatVersion: 1\nRules:\n  - { Match: \"*.frt\", Targets: { Win64: { Cook: Never } } }\n");
	CRulesEngine folder(tree.Resolve());
	folder.LoadMountRules();
	EXPECT_TRUE(isSame(folder, "/Project/Data", types.Gear)) << "another folder's block does not reach it";
	EXPECT_FALSE(isSame(folder, "/Project/Art", types.Gear));
	EXPECT_FALSE(isSame(folder, "/Project/Art/Deep", types.Gear));
	EXPECT_FALSE(folder.IsCookRuleSameForEveryTarget()) << "asked of every file read";

	tree.WriteProjectContent("Art/Assets.yml", "FormatVersion: 1\n");
	tree.WriteProjectRules(
		"FormatVersion: 1\nPrimaryAssetTypes:\n  - { Type: CatalogTest.Relic, Cook: Never }\n  - { Type: CatalogTest.Shield, Directories: [ \"Data/**\" ] }\n");
	CRulesEngine primary(tree.Resolve());
	primary.LoadMountRules();
	EXPECT_FALSE(isSame(primary, "/Project/Data", types.Relic));
	EXPECT_TRUE(isSame(primary, "/Project/Data", types.Shield));
	EXPECT_FALSE(primary.IsCookRuleSameForEveryTarget());

	// A rule's Type: is the same: whether it matched depends on when the type registered. One without a Cook: decides nothing,
	// unless it is Final and keeps the weaker ones out.
	tree.WriteProjectRules(
		"FormatVersion: 1\nRules:\n  - { Type: CatalogTest.Relic, Cook: Never }\n  - { Type: CatalogTest.Gear, Labels: [ Worn ] }\n"
		"  - { Match: \"*.frt\", Cook: Always }\n");
	CRulesEngine typed(tree.Resolve());
	typed.LoadMountRules();
	EXPECT_FALSE(isSame(typed, "/Project/Data", types.Relic));
	EXPECT_TRUE(isSame(typed, "/Project/Data", types.Shield));
	EXPECT_TRUE(isSame(typed, "/Project/Data", types.Gear)) << "labels alone";
	EXPECT_FALSE(typed.IsCookRuleSameForEveryTarget());
	tree.WriteProjectRules(
		"FormatVersion: 1\nRules:\n  - { Type: CatalogTest.Gear, Labels: [ Worn ], Final: true }\n  - { Match: \"*.frt\", Cook: Always }\n");
	CRulesEngine closing(tree.Resolve());
	closing.LoadMountRules();
	EXPECT_FALSE(isSame(closing, "/Project/Data", types.Helmet)) << "a type derived from the rule's";
	EXPECT_TRUE(isSame(closing, "/Project/Data", types.Shield));
	EXPECT_FALSE(closing.IsCookRuleSameForEveryTarget());
}

TEST(RulesCookTest, AnAssetMissesItsTypesDirectoriesOnlyWhenItLiesInNoneOfThem)
{
	FRT_TEST_MEMORY_POOL();
	const test::catalog::CCatalogTestTypes types;
	const CRulesTree tree("PrimaryDirectories");
	tree.WriteProjectRules(
		"FormatVersion: 1\nPrimaryAssetTypes:\n  - { Type: CatalogTest.Relic, Directories: [ \"Data/Museum/**\" ] }\n"
		"  - { Type: CatalogTest.Relic, Directories: [ \"Data/Vault/**\", \"Old/**\" ], Cook: Always }\n  - { Type: CatalogTest.Gear, Cook: Always }\n");
	CRulesEngine rules(tree.Resolve());
	rules.LoadMountRules();
	const auto miss = [&rules] (FStringView Path, reflect::TypeId Type)
	{
		std::vector<SDiagnostic> diagnostics;
		const std::optional<SPrimaryDirectories> missed = rules.FindMissedPrimaryDirectories(
			*rules.OpenFolderScope(GetMountPathParent(Path), diagnostics), Path, Type);
		return missed ? FString::Format("{} ({})", missed->Directories, missed->Source) : FString("fine");
	};
	EXPECT_EQ(miss("/Project/Data/Museum/Crown.frt", types.Relic), "fine");
	EXPECT_EQ(miss("/Project/Old/Deep/Crown.frt", types.Relic), "fine") << "any entry's folder will do";
	EXPECT_EQ(
		miss("/Project/Data/Crown.frt", types.Relic),
		"\"Data/Museum/**\", \"Data/Vault/**\", \"Old/**\" (Config/Assets.yml:3)");
	EXPECT_EQ(miss("/Project/Data/Boots.frt", types.Gear), "fine") << "its entry names no folders";
	EXPECT_EQ(miss("/Project/Data/Kite.frt", types.Shield), "fine") << "no entry at all";
}

TEST(RulesCookTest, CookedTagsListsTheEnginesKeysAndLabelsOfAnyType)
{
	FRT_TEST_MEMORY_POOL();
	const test::catalog::CCatalogTestTypes types;
	ASSERT_TRUE(types.IsRegistered());
	const auto errorsOf = [] (FStringView Line, FStringView Mount = "Project")
	{
		return ErrorsOf(FString::Format("FormatVersion: 1\nCook:\n  CookedTags:\n    {}\n", Line), Mount);
	};
	EXPECT_EQ(errorsOf("frt.Texture: [ Width, height, $labels ]"), "");
	EXPECT_EQ(errorsOf("CatalogTest.Relic: [ $Labels ]"), "") << "no field, so no code can mark it";
	EXPECT_EQ(errorsOf("Game.NotLoaded: [ $Labels ]"), "") << "a type whose module is not here";
	EXPECT_EQ(errorsOf("frt.Texture: [ $Labels ]", "Engine"), "");

	EXPECT_EQ(
		errorsOf("CatalogTest.Relic: [ Secret ]"),
		"4: Cook.CookedTags takes tags of the engine's types only: mark `CatalogTest.Relic.Secret` with `meta::CookTag`");
	EXPECT_EQ(
		errorsOf("CatalogTest.Relic: [ $Labels, Title ]"),
		"4: Cook.CookedTags takes tags of the engine's types only: mark `CatalogTest.Relic.Title` with `meta::CookTag`")
		<< "marked or not: one place says it";
	EXPECT_EQ(
		errorsOf("Game.NotLoaded: [ Damage ]"),
		"4: Cook.CookedTags takes tags of the engine's types only: mark `Game.NotLoaded.Damage` with `meta::CookTag`")
		<< "a tool without the game's module says the same";
	EXPECT_EQ(errorsOf("frt.Texture: [ Depth, Width ]"), "4: frt.Texture has no tag 'Depth'");
	EXPECT_EQ(errorsOf("frt.Texture: [ $Folder ]"), "4: frt.Texture has no tag '$Folder'");
	EXPECT_EQ(
		errorsOf("frt.Texture: [ Width ]", "Engine"),
		"4: Cook.CookedTags names frt.Texture, one of /Engine's own types: own types choose their cooked tags in code");
}

TEST(RulesCookTest, WhatTheRuleFilesShipIsTheUnionOfTheirListsAndTheProjectsPathLookup)
{
	FRT_TEST_MEMORY_POOL();
	const test::catalog::CCatalogTestTypes types;
	const CRulesTree tree("CookSection");
	const auto describe = [] (const CRulesEngine& Rules)
	{
		FString text;
		for (const SCookedTagsList& list : Rules.GetCookedTags())
		{
			text.AppendFormat(
				"{}{} {}:", text.IsEmpty() ? "" : "; ", list.TypeName,
				list.Type == reflect::InvalidTypeId ? "unknown" : "known");
			for (const FString& key : list.Keys)
			{
				text.AppendFormat(" {}", key);
			}
		}
		return text;
	};
	{
		CRulesEngine none(tree.Resolve());
		EXPECT_EQ(describe(none), "");
		EXPECT_TRUE(none.IsPathLookupCooked()) << "the default";
	}
	tree.WriteEngineRules("FormatVersion: 1\nCook:\n  PathLookup: false\n  CookedTags: { frt.Texture: [ $Labels ] }\n");
	tree.WriteProjectRules(
		"FormatVersion: 1\nCook:\n  CookedTags: { frt.Texture: [ width, Height ], CatalogTest.Gear: [ $labels ], Game.NotLoaded: [ $Labels ] }\n");
	{
		CRulesEngine rules(tree.Resolve());
		EXPECT_EQ(
			describe(rules),
			"frt.Texture known: $Labels; frt.Texture known: Width Height; CatalogTest.Gear known: $Labels; Game.NotLoaded unknown: $Labels");
		EXPECT_FALSE(rules.IsPathLookupCooked()) << "the engine's file gives the default";
	}
	tree.WriteProjectRules("FormatVersion: 1\nCook:\n  PathLookup: true\n");
	{
		CRulesEngine rules(tree.Resolve());
		EXPECT_TRUE(rules.IsPathLookupCooked()) << "the project's word is for its own package";
	}
}
