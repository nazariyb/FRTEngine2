// Enum entry former names (design §6.6, M6 decision 8; piece F6): FRT_ENUM_FORMER_NAMES (Enum.h) carries an entry's old
// names into its descriptor and the registry's copy (an alias entry of the same value carries none; a clash, byte for byte
// or under the portable fold, is refused - M6 Y6); every enum text reader takes a former name as the entry and sets the
// redirect bit - a tree read typed or cooked (ReadTyped, WriteCookedFromTree), gathered tags (a `.frt` document and a CSV
// cell, LoadedThroughRedirect and `is:redirected` in the registry), a query's enum comparison (an entry's name in any case
// before any former name, as the settings readers match) - while every writer writes the current name (WriteTree,
// ApplyFormerNames under `resave`); the schema lock's FormatVersion 3 stores each entry's former names, accepts an entry
// renamed through one, refuses a former name another entry took (TYPE002), and a FormatVersion 2 lock still reads; the JSON
// Schema's enum lists the former names after the names; adding a former name changes the gather hash and nothing else;
// an importer-settings enum (M6 X6) reads a former name in a folder rule and in a meta as the entry and writes its name,
// and the record is redirected until the meta or the rule file says the name.
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <memory>
#include <optional>
#include <vector>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Registry/RegistryTestFixture.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Reflect/ScopedTestTypes.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Meta/MetaTypes.h"
#include "Assets/Pipeline/Gather.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Assets/Pipeline/Rules.h"
#include "Assets/Pipeline/RuleTypes.h"
#include "Assets/Registry/QueryEngine.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryView.h"
#include "Jobs/WorkerPool.h"
#include "Reflect/CookedWriter.h"
#include "Reflect/DataTreeEdit.h"
#include "Reflect/DataTreeJson.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/DocumentIO.h"
#include "Reflect/JsonSchemaWriter.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/SchemaLock.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::reflect;


namespace enumformer
{
enum class EGrade : uint8
{
	Common,
	Epic,
	Rare
};

enum class ETraits : uint16
{
	None = 0,
	Loud = 1u << 0u,
	Heavy = 1u << 1u
};
FRT_DECLARE_FLAG_ENUM(ETraits)
// Also shares Second's value: only the first entry of a value carries the value's former names.
enum class EAlias : uint8
{
	First,
	Second,
	Also = Second
};

// B's former name is A, an entry's name: registration refuses it.
enum class EClash : uint8
{
	A,
	B
};

// EnumTest.Grade again without former names: the gather-hash pair, each in a registry of its own.
enum class EGradeBare : uint8
{
	Common,
	Epic,
	Rare
};


struct SItem
{
	FString Name;
	EGrade Grade = EGrade::Common;
	ETraits Traits = ETraits::None;
};


struct SItemBare
{
	FString Name;
	EGradeBare Grade = EGradeBare::Common;
	ETraits Traits = ETraits::None;
};


struct SLootRow
{
	EGrade Grade = EGrade::Common;
	int32 Weight = 1;
};


struct SAliasHolder
{
	EAlias Value = EAlias::First;
};


struct SClashHolder
{
	EClash Value = EClash::A;
};


// Importer settings whose enum field has former names (EGrade's Epic: Legendary, Mythic).
struct SGradeSettings
{
	EGrade Grade = EGrade::Common;
	int32 Level = 1;
};


// Linear's former name is "Gamma"; Srgb is spelled in any case. Linear could not also take "SRGB" (EColorSpaceClash).
enum class EColorSpace : uint8
{
	Srgb,
	Linear
};

// The shape registration refuses (Y6): Linear's former name "SRGB" folds to the entry Srgb's name, so the caseless readers
// (a query, settings text) would read "SRGB" as Srgb and the byte-exact ones (documents, CSV cells) as Linear.
enum class EColorSpaceClash : uint8
{
	Srgb,
	Linear
};

// First's and Second's former names fold together under the portable fold (Cyrillic): refused.
enum class EFoldedFormer : uint8
{
	First,
	Second
};

// First's and Second's former names are the same bytes: refused.
enum class ESameFormer : uint8
{
	First,
	Second
};

// Only's former name is its own name: refused.
enum class ESelfNamed : uint8
{
	Only
};

// Srgb's former name "SRGB" differs from its own name only in case (a rename of the case alone): it registers.
enum class ERecased : uint8
{
	Srgb,
	Linear
};


struct SSwatchSettings
{
	EColorSpace ColorSpace = EColorSpace::Srgb;
};


// A data asset whose ColorSpace tag a query compares by entry name.
struct SPaint
{
	EColorSpace ColorSpace = EColorSpace::Srgb;
};
}


FRT_DECLARE_ENUM_REFLECTION(
	enumformer::EGrade,
	FRT_ENUM_ENTRY(enumformer::EGrade, Common),
	FRT_ENUM_ENTRY(enumformer::EGrade, Epic),
	FRT_ENUM_ENTRY(enumformer::EGrade, Rare));
FRT_ENUM_FORMER_NAMES(enumformer::EGrade, Epic, "Legendary", "Mythic");
FRT_DECLARE_TYPE(enumformer::EGrade, "EnumTest.Grade");

FRT_DECLARE_ENUM_REFLECTION(
	enumformer::ETraits,
	FRT_ENUM_ENTRY(enumformer::ETraits, Loud),
	FRT_ENUM_ENTRY(enumformer::ETraits, Heavy));
FRT_ENUM_FORMER_NAMES(enumformer::ETraits, Heavy, "Bulky");
FRT_DECLARE_TYPE(enumformer::ETraits, "EnumTest.Traits");

FRT_DECLARE_ENUM_REFLECTION(
	enumformer::EAlias,
	FRT_ENUM_ENTRY(enumformer::EAlias, First),
	FRT_ENUM_ENTRY(enumformer::EAlias, Second),
	FRT_ENUM_ENTRY(enumformer::EAlias, Also));
FRT_ENUM_FORMER_NAMES(enumformer::EAlias, Second, "Old");
FRT_DECLARE_TYPE(enumformer::EAlias, "EnumTest.Alias");

FRT_DECLARE_ENUM_REFLECTION(
	enumformer::EClash,
	FRT_ENUM_ENTRY(enumformer::EClash, A),
	FRT_ENUM_ENTRY(enumformer::EClash, B));
FRT_ENUM_FORMER_NAMES(enumformer::EClash, B, "A");
FRT_DECLARE_TYPE(enumformer::EClash, "EnumTest.Clash");

FRT_DECLARE_ENUM_REFLECTION(
	enumformer::EGradeBare,
	FRT_ENUM_ENTRY(enumformer::EGradeBare, Common),
	FRT_ENUM_ENTRY(enumformer::EGradeBare, Epic),
	FRT_ENUM_ENTRY(enumformer::EGradeBare, Rare));
FRT_DECLARE_TYPE(enumformer::EGradeBare, "EnumTest.Grade");

FRT_DECLARE_TYPE(enumformer::SItem, "EnumTest.Item");
FRT_DECLARE_TYPE(enumformer::SItemBare, "EnumTest.Item");
FRT_DECLARE_TYPE(enumformer::SLootRow, "EnumTest.LootRow");
FRT_DECLARE_TYPE(enumformer::SAliasHolder, "EnumTest.AliasHolder");
FRT_DECLARE_TYPE(enumformer::SClashHolder, "EnumTest.ClashHolder");
FRT_DECLARE_TYPE(enumformer::SGradeSettings, "EnumTest.GradeSettings");

FRT_DECLARE_ENUM_REFLECTION(
	enumformer::EColorSpace,
	FRT_ENUM_ENTRY(enumformer::EColorSpace, Srgb),
	FRT_ENUM_ENTRY(enumformer::EColorSpace, Linear));
FRT_ENUM_FORMER_NAMES(enumformer::EColorSpace, Linear, "Gamma");
FRT_DECLARE_TYPE(enumformer::EColorSpace, "EnumTest.ColorSpace");

FRT_DECLARE_ENUM_REFLECTION(
	enumformer::EColorSpaceClash,
	FRT_ENUM_ENTRY(enumformer::EColorSpaceClash, Srgb),
	FRT_ENUM_ENTRY(enumformer::EColorSpaceClash, Linear));
FRT_ENUM_FORMER_NAMES(enumformer::EColorSpaceClash, Linear, "Gamma", "SRGB");
FRT_DECLARE_TYPE(enumformer::EColorSpaceClash, "EnumTest.ColorSpaceClash");

FRT_DECLARE_ENUM_REFLECTION(
	enumformer::EFoldedFormer,
	FRT_ENUM_ENTRY(enumformer::EFoldedFormer, First),
	FRT_ENUM_ENTRY(enumformer::EFoldedFormer, Second));
FRT_ENUM_FORMER_NAMES(enumformer::EFoldedFormer, First, "Ґрунт");
FRT_ENUM_FORMER_NAMES(enumformer::EFoldedFormer, Second, "ґРУНТ");
FRT_DECLARE_TYPE(enumformer::EFoldedFormer, "EnumTest.FoldedFormer");

FRT_DECLARE_ENUM_REFLECTION(
	enumformer::ESameFormer,
	FRT_ENUM_ENTRY(enumformer::ESameFormer, First),
	FRT_ENUM_ENTRY(enumformer::ESameFormer, Second));
FRT_ENUM_FORMER_NAMES(enumformer::ESameFormer, First, "Old");
FRT_ENUM_FORMER_NAMES(enumformer::ESameFormer, Second, "Old");
FRT_DECLARE_TYPE(enumformer::ESameFormer, "EnumTest.SameFormer");

FRT_DECLARE_ENUM_REFLECTION(enumformer::ESelfNamed, FRT_ENUM_ENTRY(enumformer::ESelfNamed, Only));
FRT_ENUM_FORMER_NAMES(enumformer::ESelfNamed, Only, "Only");
FRT_DECLARE_TYPE(enumformer::ESelfNamed, "EnumTest.SelfNamed");

FRT_DECLARE_ENUM_REFLECTION(
	enumformer::ERecased,
	FRT_ENUM_ENTRY(enumformer::ERecased, Srgb),
	FRT_ENUM_ENTRY(enumformer::ERecased, Linear));
FRT_ENUM_FORMER_NAMES(enumformer::ERecased, Srgb, "SRGB");
FRT_DECLARE_TYPE(enumformer::ERecased, "EnumTest.Recased");
FRT_DECLARE_TYPE(enumformer::SSwatchSettings, "EnumTest.SwatchSettings");
FRT_DECLARE_TYPE(enumformer::SPaint, "EnumTest.Paint");

FRT_REFLECT_STRUCT(enumformer::SItem, meta::DataAsset)
	FRT_FIELD(Name)
	FRT_FIELD(Grade)
	FRT_FIELD(Traits)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(enumformer::SItemBare, meta::DataAsset)
	FRT_FIELD(Name)
	FRT_FIELD(Grade)
	FRT_FIELD(Traits)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(enumformer::SLootRow, meta::TableRow)
	FRT_FIELD(Grade)
	FRT_FIELD(Weight)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(enumformer::SAliasHolder)
	FRT_FIELD(Value)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(enumformer::SClashHolder)
	FRT_FIELD(Value)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(enumformer::SGradeSettings, meta::ImporterSettings)
	FRT_FIELD(Grade)
	FRT_FIELD(Level)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(enumformer::SSwatchSettings, meta::ImporterSettings)
	FRT_FIELD(ColorSpace)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(enumformer::SPaint, meta::DataAsset)
	FRT_FIELD(ColorSpace)
FRT_REFLECT_END()


namespace
{
constexpr FStringLiteral TestModule = "EnumTest.Module";

std::unique_ptr<CTypeRegistry> MakeLocalRegistry ()
{
	auto registry = std::make_unique<CTypeRegistry>();
	for (const STypeDesc* type : {
		&BoolTypeDesc, &Int8TypeDesc, &Int16TypeDesc, &Int32TypeDesc, &Int64TypeDesc, &UInt8TypeDesc,
		&UInt16TypeDesc, &UInt32TypeDesc, &UInt64TypeDesc, &FloatTypeDesc, &DoubleTypeDesc, &StringTypeDesc
	})
	{
		EXPECT_NE(registry->RegisterCore(*type), InvalidTypeId);
	}
	return registry;
}


struct SFakeModule
{
	uint8 Bytes[16] = {};
	SRegisterContext Context;

	SFakeModule ()
	{
		Context.Image = platform::SModuleImage { Bytes, Bytes + sizeof(Bytes) };
		Context.ModuleName = TestModule;
	}
};


CDataTree Parse (FStringView Text)
{
	CDataTree tree;
	SDiagnostic error;
	EXPECT_TRUE(ParseYaml(Text, tree, &error)) << error.Message.CStr();
	return tree;
}

std::vector<FString> NamesOf (std::span<const FStringView> Views)
{
	return std::vector<FString>(Views.begin(), Views.end());
}

std::vector<FString> Names (std::initializer_list<FStringView> Views)
{
	return std::vector<FString>(Views.begin(), Views.end());
}

const assets::STagDecl* FindTag (const std::vector<assets::STagDecl>& Tags, FStringView Key)
{
	const auto found =
		std::find_if(Tags.begin(), Tags.end(), [Key] (const assets::STagDecl& Tag) { return Tag.Key == Key; });
	return found != Tags.end() ? &*found : nullptr;
}

assets::SAnalyzeResult Gather (TypeId Type, TypeId RowType, FStringView Yaml)
{
	assets::SAnalyzeInput input;
	input.FileMountPath = FString("/Project/Data/Скарб.frt");
	input.SourceFile = FString("Content/Data/Скарб.frt");
	assets::SAnalyzeResult result;
	const CDataTree tree = Parse(Yaml);
	assets::GatherFromTree(Type, RowType, tree, input, result);
	return result;
}

// A lock type for the checks: an enum with its entries and the former names of some.
SSchemaLockType LockedEnum (
	FStringView Name,
	std::initializer_list<FStringView> Entries,
	std::initializer_list<std::pair<FStringView, std::initializer_list<FStringView>>> FormerNames = {})
{
	SSchemaLockType type;
	type.Name = FString(Name);
	type.Kind = EKind::Enum;
	type.Entries = Names(Entries);
	std::sort(
		type.Entries.begin(), type.Entries.end(),
		[] (const FString& A, const FString& B) { return A.View() < B.View(); });
	for (const auto& [entry, names] : FormerNames)
	{
		type.EntryFormerNames.push_back(SSchemaLockEntryFormerNames { FString(entry), Names(names) });
	}
	return type;
}

SSchemaLock MakeLock (std::vector<SSchemaLockType> Types)
{
	SSchemaLock lock;
	lock.Module = FString("Game");
	lock.Types = std::move(Types);
	return lock;
}

std::vector<FString> CheckPaths (
	const SSchemaLock& Locked,
	const SSchemaLock& Live,
	std::vector<SDiagnostic>* OutProblems = nullptr)
{
	std::vector<SDiagnostic> problems;
	CheckSchemaLock(Locked, Live, "/Project/Schemas/Game.types.lock.yml", problems);
	std::vector<FString> paths;
	for (const SDiagnostic& problem : problems)
	{
		EXPECT_EQ(problem.Code, assets::Type002);
		paths.push_back(problem.FieldPath);
	}
	if (OutProblems != nullptr)
	{
		*OutProblems = std::move(problems);
	}
	return paths;
}

// A game importer of the test's own, claiming ".loot", whose settings type is EnumTest.GradeSettings (or another
// importer's name, extensions and settings type); Analyze records the file and nothing else, as Core's Raw importer does.
constexpr FStringLiteral LootImporterName = "EnumTest.Loot";
constexpr FStringLiteral LootSettingsType = "EnumTest.GradeSettings";
constexpr FStringLiteral LootExtensions[] = { ".loot" };


class CLootImporter final : public assets::IAssetImporter
{
public:
	CLootImporter (FStringLiteral Name, FStringLiteral SettingsType, std::span<const FStringLiteral> Extensions)
		: Desc {
			Name, Extensions, assets::SGuid::Parse("6f1c2e9a4b7d4c0e9a3f5d2b8c1e7a40").value_or(assets::SGuid {}),
			assets::EAssetTypeIndex::Raw, SettingsType, true
		}
	{}

	[[nodiscard]] virtual const assets::SImporterDesc& GetInfo () const noexcept override { return Desc; }

	virtual bool Analyze (
		const assets::SAnalyzeInput& /*In*/,
		const assets::SResolvedSettings& /*Settings*/,
		assets::SAnalyzeResult& /*Out*/) const override
	{
		return true;
	}

private:
	assets::SImporterDesc Desc;
};


// The loot importer registered as a game importer of Types' module, with its settings type's schema published
// (SetSettingsTypeForTest); both withdrawn on exit, before Types releases the type.
struct SScopedLootImporter
{
	explicit SScopedLootImporter (
		const test::CScopedTestTypes& Types,
		FStringLiteral Name = LootImporterName,
		FStringLiteral SettingsType = LootSettingsType,
		std::span<const FStringLiteral> Extensions = LootExtensions)
		: Importer(Name, SettingsType, Extensions)
	{
		bRegistered = assets::RegisterGameImporter(Importer, Types.GetContext());
		assets::SetSettingsTypeForTest(SettingsType, Name);
	}

	~SScopedLootImporter ()
	{
		assets::SetSettingsTypeForTest(FStringView());
		(void)assets::UnregisterGameImporter(Importer);
	}

	SScopedLootImporter (const SScopedLootImporter&) = delete;
	SScopedLootImporter& operator= (const SScopedLootImporter&) = delete;

	CLootImporter Importer;
	bool bRegistered = false;
};


const assets::SRuleListEntry* FindRuleEntry (const assets::SRulesListing& Listing, FStringView FolderMountPath)
{
	for (const assets::SRuleFileListing& file : Listing.Files)
	{
		for (const assets::SRuleListEntry& entry : file.Entries)
		{
			if (file.Origin.FolderMountPath == FolderMountPath && entry.Kind == "Rule")
			{
				return &entry;
			}
		}
	}
	return nullptr;
}
}


TEST(EnumFormerNamesTest, TheAttributeCarriesAnEntrysFormerNamesIntoItsDescriptorAndTheRegistrysCopy)
{
	// The descriptor: Epic's two names, nothing on the others; an alias entry of a former-named value carries none.
	const SEnumDesc& grade = *TTypeDescOf<enumformer::EGrade>::Value->Enum;
	ASSERT_EQ(grade.Entries.size(), 3u);
	EXPECT_TRUE(grade.Entries[0].FormerNames.empty());
	ASSERT_EQ(grade.Entries[1].FormerNames.size(), 2u);
	EXPECT_EQ(FStringView(grade.Entries[1].FormerNames[0]), "Legendary");
	EXPECT_EQ(FStringView(grade.Entries[1].FormerNames[1]), "Mythic");
	EXPECT_TRUE(grade.Entries[2].FormerNames.empty());
	const SEnumDesc& alias = *TTypeDescOf<enumformer::EAlias>::Value->Enum;
	ASSERT_EQ(alias.Entries.size(), 3u);
	EXPECT_EQ(alias.Entries[1].FormerNames.size(), 1u);
	EXPECT_TRUE(alias.Entries[2].FormerNames.empty()) << "Also shares Second's value: the name is Second's alone";
	// A declaration without the attribute compiles as before, with no former names (a Core enum).
	for (const SEnumEntry& entry : reflect::detail::EnumEntries<EKind>)
	{
		EXPECT_TRUE(entry.FormerNames.empty()) << FStringView(entry.Name).ToStdString();
	}

	// The registry's copy: interned names in its own storage, the same lists.
	const std::unique_ptr<CTypeRegistry> registry = MakeLocalRegistry();
	const SFakeModule module;
	ASSERT_NE(registry->Register(*test::TypeDescOf<enumformer::SItem>(), module.Context), InvalidTypeId)
		<< FString(registry->GetLastErrorText()).CStr();
	ASSERT_NE(registry->Register(*test::TypeDescOf<enumformer::SAliasHolder>(), module.Context), InvalidTypeId);
	registry->Finalize();
	ASSERT_EQ(registry->GetErrorCount(), 0u) << FString(registry->GetLastErrorText()).CStr();
	const STypeInfo* info = registry->Get(registry->Find("EnumTest.Grade").Type);
	ASSERT_NE(info, nullptr);
	ASSERT_EQ(info->EnumEntries.size(), 3u);
	EXPECT_EQ(NamesOf(info->EnumEntries[1].FormerNames), Names({ "Legendary", "Mythic" }));
	EXPECT_NE(info->EnumEntries[1].FormerNames[0].GetData(), FStringView(grade.Entries[1].FormerNames[0]).GetData())
		<< "a copy, never a view into the module's image";
	EXPECT_TRUE(info->EnumEntries[0].FormerNames.empty());
	const STypeInfo* traits = registry->Get(registry->Find("EnumTest.Traits").Type);
	ASSERT_NE(traits, nullptr);
	EXPECT_EQ(NamesOf(traits->EnumEntries[1].FormerNames), Names({ "Bulky" }));

	// The one lookup: a name first, then a former name (bFormer), nothing for a stranger.
	bool bFormer = true;
	EXPECT_EQ(FindEnumEntry(*info, "Epic", &bFormer), &info->EnumEntries[1]);
	EXPECT_FALSE(bFormer);
	EXPECT_EQ(FindEnumEntry(*info, "Mythic", &bFormer), &info->EnumEntries[1]);
	EXPECT_TRUE(bFormer);
	EXPECT_EQ(FindEnumEntry(*info, "legendary"), nullptr) << "byte for byte";
	EXPECT_EQ(FindEnumEntry(*info, "Uncommon"), nullptr);
}

TEST(EnumFormerNamesTest, AFormerNameThatNamesAnotherEntryIsRefusedAtRegistrationNamingTheEntry)
{
	const std::unique_ptr<CTypeRegistry> registry = MakeLocalRegistry();
	const SFakeModule module;
	EXPECT_EQ(registry->Register(*TTypeDescOf<enumformer::EClash>::Value, module.Context), InvalidTypeId);
	const FString error(registry->GetLastErrorText());
	EXPECT_TRUE(error.Contains("EnumTest.Clash") && error.Contains("entry 'B'") && error.Contains("former name 'A'"))
		<< error.CStr();
	// A struct holding it is refused with it.
	EXPECT_EQ(registry->Register(*test::TypeDescOf<enumformer::SClashHolder>(), module.Context), InvalidTypeId);
	EXPECT_FALSE(registry->IsBound(registry->Find("EnumTest.ClashHolder").Type));
}

TEST(EnumFormerNamesTest, AFormerNameThatFoldsToAnotherEntrysNameOrFormerNameIsRefusedAtRegistrationNamingBothEntries)
{
	// The query and the settings readers match enum text under the portable fold, the documents' and CSV cells' readers
	// byte for byte: a former name that is, in any case, another entry's name or former name would name one entry to some
	// readers and another to the rest, so registration refuses it and names the type, both entries and the name (M6 Y6).
	// So do an entry's own name as its former name and a former name two entries share byte for byte (F6). A former name
	// that differs from its own entry's name only in case registers: every reader reads it as that entry.
	const std::unique_ptr<CTypeRegistry> registry = MakeLocalRegistry();
	const SFakeModule module;
	const auto refusal = [&registry, &module] (const STypeDesc& Enum)
	{
		EXPECT_EQ(registry->Register(Enum, module.Context), InvalidTypeId) << FStringView(Enum.Name).ToStdString();
		EXPECT_FALSE(registry->IsBound(registry->Find(Enum.Name).Type));
		return FString(registry->GetLastErrorText());
	};
	const FString clash = refusal(*TTypeDescOf<enumformer::EColorSpaceClash>::Value);
	EXPECT_TRUE(
		clash.Contains("type 'EnumTest.ColorSpaceClash'") && clash.Contains("enum entry 'Linear'")
		&& clash.Contains("former name 'SRGB' is, ignoring case, the name of entry 'Srgb'"))
		<< clash.CStr();
	const FString folded = refusal(*TTypeDescOf<enumformer::EFoldedFormer>::Value);
	EXPECT_TRUE(
		folded.Contains("type 'EnumTest.FoldedFormer'") && folded.Contains("enum entry 'First'")
		&& folded.Contains("former name 'Ґрунт' is, ignoring case, the former name 'ґРУНТ' of entry 'Second'"))
		<< folded.CStr();
	const FString same = refusal(*TTypeDescOf<enumformer::ESameFormer>::Value);
	EXPECT_TRUE(
		same.Contains("type 'EnumTest.SameFormer'") && same.Contains("enum entry 'First'")
		&& same.Contains("former name 'Old' is the former name 'Old' of entry 'Second'"))
		<< same.CStr();
	const FString self = refusal(*TTypeDescOf<enumformer::ESelfNamed>::Value);
	EXPECT_TRUE(
		self.Contains("type 'EnumTest.SelfNamed'") && self.Contains("enum entry 'Only'")
		&& self.Contains("former name 'Only'") && self.Contains("own name"))
		<< self.CStr();
	const uint32 errors = registry->GetErrorCount();

	// A rename of the case alone: "SRGB" reads as Srgb through the redirect, and no other entry takes it.
	const TypeId recased = registry->Register(*TTypeDescOf<enumformer::ERecased>::Value, module.Context);
	ASSERT_NE(recased, InvalidTypeId) << FString(registry->GetLastErrorText()).CStr();
	EXPECT_EQ(registry->GetErrorCount(), errors);
	const STypeInfo* const info = registry->Get(recased);
	ASSERT_NE(info, nullptr);
	bool bFormer = false;
	EXPECT_EQ(FindEnumEntry(*info, "SRGB", &bFormer), &info->EnumEntries[0]);
	EXPECT_TRUE(bFormer);
	EXPECT_EQ(FindEnumEntry(*info, "Srgb", &bFormer), &info->EnumEntries[0]);
	EXPECT_FALSE(bFormer);
}

TEST(EnumFormerNamesTest, AnImporterSettingsEnumReadsAFormerNameInAFolderRuleAndAMetaAsTheEntryAndWritesItsName)
{
	// Settings text is read through reflect::FindEnumEntry (piece X6; finalize no longer refuses such a settings type): the
	// schema carries the field's enum (SSettingsField::EnumType, Core's fields too), a folder rule's former name and a
	// meta's (under the fold) resolve to the entry's name, the rule file lists the name, `validate`'s normalisation takes
	// them, and a text neither current nor former stays RULE001 (listing the names alone) and is dropped from a meta.
	FRT_TEST_MEMORY_POOL();
	const CTypeRegistry& registry = CTypeRegistry::Get();
	for (const assets::SImporterDesc& importer : assets::GetImporters())
	{
		for (const assets::SSettingsField& field : importer.GetSettings() != nullptr
			? importer.GetSettings()->Fields
			: std::span<const assets::SSettingsField> {})
		{
			SCOPED_TRACE(FString::Format("{}.{}", importer.Name, field.Name).CStr());
			const STypeInfo* const type = registry.Get(field.EnumType);
			EXPECT_EQ(type != nullptr, field.Kind == assets::ETagType::Enum);
			if (type != nullptr)
			{
				std::vector<FString> names;
				for (const SEnumEntryInfo& entry : type->EnumEntries)
				{
					names.emplace_back(entry.Name);
				}
				EXPECT_EQ(names, NamesOf(field.EnumValues));
			}
		}
	}

	const test::CScopedTestTypes types { test::TypeDescOf<enumformer::SGradeSettings>() };
	ASSERT_TRUE(types.IsRegistered());
	const STypeInfo* const settingsType = registry.Get(registry.Find("EnumTest.GradeSettings").Type);
	ASSERT_NE(settingsType, nullptr);
	EXPECT_FALSE(settingsType->bRefused) << FString(registry.GetLastErrorText()).CStr();
	EXPECT_TRUE(settingsType->bFinalized);
	const SScopedLootImporter loot(types);
	ASSERT_TRUE(loot.bRegistered);
	const assets::SSettingsSchema* const schema = loot.Importer.GetInfo().GetSettings();
	ASSERT_NE(schema, nullptr);
	ASSERT_EQ(schema->Fields.size(), 2u);
	const assets::SSettingsField& field = schema->Fields[0];
	EXPECT_EQ(field.Kind, assets::ETagType::Enum);
	EXPECT_EQ(field.EnumType, registry.Find("EnumTest.Grade").Type);
	EXPECT_EQ(field.Default, "Common");
	EXPECT_EQ(NamesOf(field.EnumValues), Names({ "Common", "Epic", "Rare" }))
		<< "what messages list: the names, never the former ones";

	// `validate` and the meta's reader: a former name in any case is the entry's name, a stranger is no value.
	const std::pair<FStringView, FStringView> spellings[] = {
		{ "Legendary", "Epic" },
		{ "mythic", "Epic" },
		{ "Epic", "Epic" },
		{ "rare", "Rare" }
	};
	for (const auto& [text, expected] : spellings)
	{
		const CDataTree value = Parse(text);
		const std::optional<FString> normalised = assets::NormalizeMetaSettingValue(value.GetRoot(), field);
		ASSERT_TRUE(normalised.has_value()) << FString(text).CStr();
		EXPECT_EQ(*normalised, FString(expected)) << FString(text).CStr();
	}
	const CDataTree stranger = Parse("Uncommon");
	EXPECT_FALSE(assets::NormalizeMetaSettingValue(stranger.GetRoot(), field).has_value());

	const test::rules::CRulesTree tree("Колишні налаштування");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectContent(
		"Скриня/Assets.yml",
		"FormatVersion: 1\nRules:\n  - { Match: \"*.loot\", For: EnumTest.Loot, Settings: { Grade: Legendary, Level: 3 } }\n");
	tree.WriteProjectContent("Скриня/Золото.loot");
	tree.WriteProjectContent(
		"Інше/Assets.yml",
		"FormatVersion: 1\nRules:\n  - { Match: \"*.loot\", For: EnumTest.Loot, Settings: { Grade: Uncommon } }\n");
	const assets::CMountTable mounts = tree.Resolve();
	const assets::CRulesEngine engine(mounts);
	std::vector<SDiagnostic> diagnostics;
	const std::shared_ptr<const assets::SScanScope> chest = engine.OpenFolderScope("/Project/Скриня", diagnostics);
	ASSERT_NE(chest, nullptr);
	EXPECT_TRUE(diagnostics.empty()) << test::rules::DescribeDiagnostics(diagnostics).CStr();

	// The folder rule: Legendary is Epic, from the rule file; the listing writes Epic.
	constexpr FStringLiteral Gold = "/Project/Скриня/Золото.loot";
	const assets::SEffectiveFileSettings fromRule = engine.ResolveFile(*chest, Gold);
	EXPECT_EQ(fromRule.Importer, &loot.Importer.GetInfo());
	EXPECT_EQ(assets::FindSettingValue(fromRule.Settings, "Grade"), "Epic");
	EXPECT_EQ(assets::FindSettingValue(fromRule.Settings, "Level"), "3");
	const assets::SProvenance* const ruleSource = test::rules::FindProvenance(fromRule, "Grade");
	ASSERT_NE(ruleSource, nullptr);
	EXPECT_EQ(ruleSource->File, "Content/Скриня/Assets.yml");
	const assets::SRulesListing listing = engine.GetListing();
	const assets::SRuleListEntry* const listed = FindRuleEntry(listing, "/Project/Скриня");
	ASSERT_NE(listed, nullptr);
	EXPECT_EQ(listed->Text, "{ Match: [ \"*.loot\" ], For: EnumTest.Loot, Settings: { Grade: Epic, Level: 3 } }");

	// The meta beats the rule: mythic is Epic too, from the meta; a meta's stranger is dropped and the rule's value stands.
	assets::SAssetMeta meta;
	ASSERT_TRUE(ParseYaml("Grade: mythic\n", meta.Settings));
	const assets::SEffectiveFileSettings fromMeta =
		engine.ResolveFile(*chest, Gold, assets::SFileFacts { InvalidTypeId, &meta });
	EXPECT_EQ(assets::FindSettingValue(fromMeta.Settings, "Grade"), "Epic");
	const assets::SProvenance* const metaSource = test::rules::FindProvenance(fromMeta, "Grade");
	ASSERT_NE(metaSource, nullptr);
	EXPECT_EQ(metaSource->File, "Content/Скриня/Золото.loot.meta");
	ASSERT_TRUE(ParseYaml("Grade: Rare\n", meta.Settings));
	const assets::SEffectiveFileSettings rare =
		engine.ResolveFile(*chest, Gold, assets::SFileFacts { InvalidTypeId, &meta });
	EXPECT_EQ(assets::FindSettingValue(rare.Settings, "Grade"), "Rare");
	ASSERT_TRUE(ParseYaml("Grade: Uncommon\n", meta.Settings));
	const assets::SEffectiveFileSettings dropped =
		engine.ResolveFile(*chest, Gold, assets::SFileFacts { InvalidTypeId, &meta });
	EXPECT_EQ(assets::FindSettingValue(dropped.Settings, "Grade"), "Epic");
	const assets::SProvenance* const droppedSource = test::rules::FindProvenance(dropped, "Grade");
	ASSERT_NE(droppedSource, nullptr);
	EXPECT_EQ(droppedSource->File, "Content/Скриня/Assets.yml") << "the rule's value stands";

	// The redirect bit: set while the effective value came through a former name (the rule's, the meta's), not when the
	// meta says a current name over the rule's; it marks the AnalyzeHash (no field of the type is Analyze-relevant, so the
	// plain hash is 0), and the rule file's RulesHash tells "Legendary" from "Epic" although both list "Grade: Epic".
	EXPECT_TRUE(fromRule.bSettingsThroughRedirect);
	EXPECT_TRUE(fromMeta.bSettingsThroughRedirect);
	EXPECT_TRUE(dropped.bSettingsThroughRedirect);
	EXPECT_FALSE(rare.bSettingsThroughRedirect);
	EXPECT_EQ(rare.Settings.AnalyzeHash, 0u);
	EXPECT_NE(fromRule.Settings.AnalyzeHash, 0u);
	EXPECT_EQ(fromMeta.Settings.AnalyzeHash, fromRule.Settings.AnalyzeHash);
	const assets::SRuleFileOrigin origin {
		FString("Project"), FString("/Project/Скриня"), FString("Content/Скриня/Assets.yml"),
		assets::ERuleFileLevel::Folder
	};
	const auto parse = [&origin] (FStringView Grade)
	{
		std::vector<SDiagnostic> problems;
		const std::shared_ptr<const assets::CRuleFile> file = assets::CRuleFile::Parse(
			FString::Format(
				"FormatVersion: 1\nRules:\n  - {{ Match: \"*.loot\", For: EnumTest.Loot, Settings: {{ Grade: {} }} }}\n",
				Grade).View(),
			origin, problems);
		EXPECT_NE(file, nullptr) << test::rules::DescribeDiagnostics(problems).CStr();
		return file;
	};
	const std::shared_ptr<const assets::CRuleFile> former = parse("Legendary");
	const std::shared_ptr<const assets::CRuleFile> current = parse("Epic");
	ASSERT_TRUE(former != nullptr && current != nullptr);
	EXPECT_TRUE(std::ranges::equal(former->GetEntries(), current->GetEntries()));
	EXPECT_NE(former->GetRulesHash(), current->GetRulesHash());
	EXPECT_EQ(parse("epic")->GetRulesHash(), current->GetRulesHash()) << "a case fold of a name is no redirect";

	// A rule's stranger is RULE001, naming the entries.
	diagnostics.clear();
	(void)engine.OpenFolderScope("/Project/Інше", diagnostics);
	ASSERT_EQ(diagnostics.size(), 1u) << test::rules::DescribeDiagnostics(diagnostics).CStr();
	EXPECT_EQ(diagnostics[0].Code, assets::Rule001);
	EXPECT_TRUE(diagnostics[0].Message.Contains("'Uncommon' is not a Grade value (Common, Epic, Rare)"))
		<< diagnostics[0].Message.CStr();
}

TEST(EnumFormerNamesTest, InTheRegistryAFileWhoseSettingSaysAFormerNameIsRedirectedUntilItsMetaOrRuleSaysTheName)
{
	// Settings read through a former name make the record LoadedThroughRedirect (`is:redirected`), as a document's or a CSV
	// cell's do: a folder rule's former name and a meta's, never a meta's current name over the rule's. An edit of the meta,
	// then of the rule file, to the entry's name clears the flag at the next scan: the AnalyzeHash and RulesHash markers
	// analyze the file again, where a re-evaluation without Analyze would keep the stored flags.
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types { test::TypeDescOf<enumformer::SGradeSettings>() };
	ASSERT_TRUE(types.IsRegistered());
	const SScopedLootImporter loot(types);
	ASSERT_TRUE(loot.bRegistered);
	const auto chestRules = [] (FStringView Grade)
	{
		return FString("FormatVersion: 1\nRules:\n  - { Match: \"*.loot\", For: EnumTest.Loot, Settings: { Grade: ")
			+ Grade + " } }\n";
	};
	const auto copperMeta = [] (FStringView Grade)
	{
		return FString("FormatVersion: 1\nGuid: 2c8d5b3e6a4f4d7b9c1e0f2a3b4c5d6e\nSettings:\n  Grade: ") + Grade + "\n";
	};
	const test::rules::CRulesTree tree("Колишні в реєстрі");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectContent("Скриня/Assets.yml", chestRules("Legendary").View());
	tree.WriteProjectContent("Скриня/Золото.loot");
	tree.WriteProjectContent("Скриня/Срібло.loot");
	tree.WriteProjectContent(
		"Скриня/Срібло.loot.meta",
		"FormatVersion: 1\nGuid: 1b9e4c2a7d3f4e5a8b6c0d1e2f3a4b5c\nSettings:\n  Grade: Rare\n");
	tree.WriteProjectContent("Інше/Мідь.loot");
	tree.WriteProjectContent("Інше/Мідь.loot.meta", copperMeta("mythic").View());
	tree.WriteProjectContent("Інше/Камінь.loot");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	assets::SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const assets::CMountTable>(tree.Resolve());
	desc.Pool = &pool;
	assets::CAssetRegistry registry(desc);
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	const auto settle = [&]
	{
		return test::WaitUntil([&]
		{
			pool.PumpCompletions();
			registry.Pump();
			return registry.IsIdle();
		}, std::chrono::seconds(60));
	};
	ASSERT_TRUE(settle());
	const auto redirected = [&registry]
	{
		std::vector<assets::SRecordId> records;
		SDiagnostic error;
		EXPECT_TRUE(registry.Live().RunText("is:redirected", records, &error).has_value()) << error.Message.CStr();
		std::vector<FString> paths;
		for (const assets::SRecordId record : records)
		{
			assets::SAssetData data;
			EXPECT_TRUE(registry.Live().GetRecord(record, data));
			paths.push_back(std::move(data.MountPath));
		}
		std::sort(paths.begin(), paths.end(), [] (const FString& A, const FString& B) { return A.View() < B.View(); });
		return paths;
	};
	const FString gold("/Project/Скриня/Золото.loot");
	const FString copper("/Project/Інше/Мідь.loot");
	EXPECT_EQ(redirected(), Names({ copper.View(), gold.View() }))
		<< assets::registry_test::Dump(registry.Live()).CStr();
	const std::optional<assets::SStoredFile> stored = assets::FindStoredFile(registry.Live(), gold);
	ASSERT_TRUE(stored.has_value());
	EXPECT_EQ(stored->ImportStatus, assets::EImportStatus::Analyzed)
		<< "the game importer analyzed it (FindAssetImporter)";
	EXPECT_EQ(stored->Importer, FStringView(LootImporterName));

	// The meta says the entry's name: the copper is analyzed again and no longer redirected.
	tree.WriteProjectContent("Інше/Мідь.loot.meta", copperMeta("Epic").View());
	ASSERT_TRUE(registry.ScanPathsSynchronous(std::vector<FString> { FString("/Project/Інше") }, 60.0));
	ASSERT_TRUE(settle());
	EXPECT_EQ(redirected(), Names({ gold.View() })) << assets::registry_test::Dump(registry.Live()).CStr();

	// The rule file says it: so is the gold.
	tree.WriteProjectContent("Скриня/Assets.yml", chestRules("Epic").View());
	ASSERT_TRUE(registry.ScanPathsSynchronous(std::vector<FString> { FString("/Project/Скриня") }, 60.0));
	ASSERT_TRUE(settle());
	EXPECT_TRUE(redirected().empty()) << assets::registry_test::Dump(registry.Live()).CStr();
	registry.ShutDown();
}

TEST(
	EnumFormerNamesTest,
	EverySpellingOfASettingsEnumEntrysNameStaysThatEntryAndAFormerNameInAnyCaseIsItsEntryThroughARedirect)
{
	// Settings text has always matched an entry's name under the portable fold, and a former name is tried only after every
	// name (MatchEnumSetting): "SRGB" in `validate`, a meta and a rule file is Srgb, unredirected, while Linear's former name,
	// in any case, is Linear through a redirect. (Until Y6, Linear also took the former name "SRGB" here, which folds to
	// Srgb's name, to pin that order; registration now refuses that shape: EColorSpaceClash.)
	FRT_TEST_MEMORY_POOL();
	const CTypeRegistry& registry = CTypeRegistry::Get();
	const test::CScopedTestTypes types { test::TypeDescOf<enumformer::SSwatchSettings>() };
	ASSERT_TRUE(types.IsRegistered());
	const STypeInfo* const settingsType = registry.Get(registry.Find("EnumTest.SwatchSettings").Type);
	ASSERT_NE(settingsType, nullptr);
	EXPECT_FALSE(settingsType->bRefused) << FString(registry.GetLastErrorText()).CStr();
	constexpr FStringLiteral SwatchImporterName = "EnumTest.Swatch";
	constexpr FStringLiteral SwatchExtensions[] = { ".swatch" };
	const SScopedLootImporter swatch(types, SwatchImporterName, "EnumTest.SwatchSettings", SwatchExtensions);
	ASSERT_TRUE(swatch.bRegistered);
	const assets::SSettingsSchema* const schema = swatch.Importer.GetInfo().GetSettings();
	ASSERT_NE(schema, nullptr);
	ASSERT_EQ(schema->Fields.size(), 1u);
	const assets::SSettingsField& field = schema->Fields[0];
	ASSERT_EQ(field.EnumType, registry.Find("EnumTest.ColorSpace").Type);

	const std::pair<FStringView, FStringView> spellings[] = {
		{ "Srgb", "Srgb" }, { "SRGB", "Srgb" }, { "srgb", "Srgb" }, { "Linear", "Linear" }, { "Gamma", "Linear" },
		{ "gAMMA", "Linear" },
	};
	for (const auto& [text, expected] : spellings)
	{
		const CDataTree value = Parse(text);
		const std::optional<FString> normalised = assets::NormalizeMetaSettingValue(value.GetRoot(), field);
		ASSERT_TRUE(normalised.has_value()) << FString(text).CStr();
		EXPECT_EQ(*normalised, FString(expected)) << FString(text).CStr();
	}

	// A rule file: "SRGB" lists and hashes as "Srgb" does; "gamma" lists as "Linear" does, with the redirect marker.
	const assets::SRuleFileOrigin origin {
		FString("Project"), FString("/Project/Палітра"), FString("Content/Палітра/Assets.yml"),
		assets::ERuleFileLevel::Folder
	};
	const auto parse = [&origin] (FStringView ColorSpace)
	{
		std::vector<SDiagnostic> problems;
		const std::shared_ptr<const assets::CRuleFile> file = assets::CRuleFile::Parse(
			FString::Format(
				"FormatVersion: 1\nRules:\n  - {{ Match: \"*.swatch\", For: EnumTest.Swatch, Settings: {{ ColorSpace: {} }} }}\n",
				ColorSpace).View(),
			origin, problems);
		EXPECT_NE(file, nullptr) << test::rules::DescribeDiagnostics(problems).CStr();
		return file;
	};
	const std::shared_ptr<const assets::CRuleFile> srgb = parse("Srgb");
	const std::shared_ptr<const assets::CRuleFile> upper = parse("SRGB");
	const std::shared_ptr<const assets::CRuleFile> linear = parse("Linear");
	const std::shared_ptr<const assets::CRuleFile> gamma = parse("gamma");
	ASSERT_TRUE(srgb != nullptr && upper != nullptr && linear != nullptr && gamma != nullptr);
	ASSERT_FALSE(upper->GetEntries().empty());
	EXPECT_EQ(
		upper->GetEntries().back().Text,
		"{ Match: [ \"*.swatch\" ], For: EnumTest.Swatch, Settings: { ColorSpace: Srgb } }");
	EXPECT_EQ(upper->GetRulesHash(), srgb->GetRulesHash());
	EXPECT_TRUE(std::ranges::equal(gamma->GetEntries(), linear->GetEntries()));
	EXPECT_NE(gamma->GetRulesHash(), linear->GetRulesHash());

	// Resolved: the rule's "SRGB" is Srgb and no redirect; a meta's "SRGB" too; a meta's "GAMMA" is Linear, redirected.
	const test::rules::CRulesTree tree("Палітра кольорів");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectContent(
		"Палітра/Assets.yml",
		"FormatVersion: 1\nRules:\n  - { Match: \"*.swatch\", For: EnumTest.Swatch, Settings: { ColorSpace: SRGB } }\n");
	tree.WriteProjectContent("Палітра/Небо.swatch");
	const assets::CMountTable mounts = tree.Resolve();
	const assets::CRulesEngine engine(mounts);
	std::vector<SDiagnostic> diagnostics;
	const std::shared_ptr<const assets::SScanScope> palette = engine.OpenFolderScope("/Project/Палітра", diagnostics);
	ASSERT_NE(palette, nullptr);
	EXPECT_TRUE(diagnostics.empty()) << test::rules::DescribeDiagnostics(diagnostics).CStr();
	constexpr FStringLiteral Sky = "/Project/Палітра/Небо.swatch";
	const assets::SEffectiveFileSettings fromRule = engine.ResolveFile(*palette, Sky);
	EXPECT_EQ(fromRule.Importer, &swatch.Importer.GetInfo());
	EXPECT_EQ(assets::FindSettingValue(fromRule.Settings, "ColorSpace"), "Srgb");
	EXPECT_FALSE(fromRule.bSettingsThroughRedirect);
	assets::SAssetMeta meta;
	ASSERT_TRUE(ParseYaml("ColorSpace: SRGB\n", meta.Settings));
	const assets::SEffectiveFileSettings metaName =
		engine.ResolveFile(*palette, Sky, assets::SFileFacts { InvalidTypeId, &meta });
	EXPECT_EQ(assets::FindSettingValue(metaName.Settings, "ColorSpace"), "Srgb");
	EXPECT_FALSE(metaName.bSettingsThroughRedirect);
	ASSERT_TRUE(ParseYaml("ColorSpace: GAMMA\n", meta.Settings));
	const assets::SEffectiveFileSettings metaFormer =
		engine.ResolveFile(*palette, Sky, assets::SFileFacts { InvalidTypeId, &meta });
	EXPECT_EQ(assets::FindSettingValue(metaFormer.Settings, "ColorSpace"), "Linear");
	EXPECT_TRUE(metaFormer.bSettingsThroughRedirect);
}

TEST(EnumFormerNamesTest, ARuleFilesHashSaysWhichOfItsSettingsSayAFormerNameSoEditingOneReevaluatesItsFiles)
{
	// The registry re-evaluates a folder only when its rule file's RulesHash changes, and the entries list an enum entry's
	// name whether the file says it or a former name: so the hash marks each value read through a former name by its
	// settings block and field, not only the file. Rule files whose entries are equal but whose former names sit in other
	// values (another rule, a rule's Settings against its Targets block, a preset against a rule) hash apart; in the
	// registry, an edit of one of two rules between a former and a current name changes its own file's redirect, while the
	// other rule still says a former name.
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types { test::TypeDescOf<enumformer::SGradeSettings>() };
	ASSERT_TRUE(types.IsRegistered());
	const SScopedLootImporter loot(types);
	ASSERT_TRUE(loot.bRegistered);
	const auto twoRules = [] (FStringView Gold, FStringView Silver)
	{
		return FString::Format(
			"FormatVersion: 1\nRules:\n"
			"  - {{ Match: \"Золото.loot\", For: EnumTest.Loot, Settings: {{ Grade: {} }} }}\n"
			"  - {{ Match: \"Срібло.loot\", For: EnumTest.Loot, Settings: {{ Grade: {} }} }}\n",
			Gold, Silver);
	};
	const auto withTarget = [] (FStringView Own, FStringView Target)
	{
		return FString::Format(
			"FormatVersion: 1\nRules:\n"
			"  - {{ Match: \"*.loot\", For: EnumTest.Loot, Settings: {{ Grade: {} }}, Targets: {{ Win64: {{ Settings: {{ Grade: {} }} }} }} }}\n",
			Own, Target);
	};
	const auto withPreset = [] (FStringView Preset, FStringView Own)
	{
		return FString::Format(
			"FormatVersion: 1\nPresets:\n  EnumTest.Loot/Treasure: {{ Grade: {} }}\nRules:\n"
			"  - {{ Match: \"*.loot\", Preset: EnumTest.Loot/Treasure }}\n"
			"  - {{ Match: \"Золото.loot\", For: EnumTest.Loot, Settings: {{ Grade: {} }} }}\n",
			Preset, Own);
	};
	const assets::SRuleFileOrigin origin {
		FString("Project"), FString("/Project/Скриня"), FString("Content/Скриня/Assets.yml"),
		assets::ERuleFileLevel::Folder
	};
	const auto parse = [&origin] (const FString& Text)
	{
		std::vector<SDiagnostic> problems;
		const std::shared_ptr<const assets::CRuleFile> file = assets::CRuleFile::Parse(Text.View(), origin, problems);
		EXPECT_NE(file, nullptr) << Text.CStr() << test::rules::DescribeDiagnostics(problems).CStr();
		return file;
	};
	const std::pair<FString, FString> pairs[] = {
		{ twoRules("Legendary", "Legendary"), twoRules("Epic", "Legendary") },
		{ twoRules("Legendary", "Epic"), twoRules("Epic", "Legendary") },
		{ withTarget("Legendary", "Epic"), withTarget("Epic", "Legendary") },
		{ withPreset("Legendary", "Epic"), withPreset("Epic", "Legendary") },
	};
	for (const auto& [before, after] : pairs)
	{
		SCOPED_TRACE(after.CStr());
		const std::shared_ptr<const assets::CRuleFile> a = parse(before);
		const std::shared_ptr<const assets::CRuleFile> b = parse(after);
		ASSERT_TRUE(a != nullptr && b != nullptr);
		EXPECT_TRUE(std::ranges::equal(a->GetEntries(), b->GetEntries()));
		EXPECT_NE(a->GetRulesHash(), b->GetRulesHash());
	}
	const std::shared_ptr<const assets::CRuleFile> plain = parse(twoRules("Epic", "Epic"));
	const std::shared_ptr<const assets::CRuleFile> folded = parse(twoRules("epic", "EPIC"));
	ASSERT_TRUE(plain != nullptr && folded != nullptr);
	EXPECT_EQ(plain->GetRulesHash(), folded->GetRulesHash()) << "no former name, no mark";

	const test::rules::CRulesTree tree("Два правила");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectContent("Скриня/Assets.yml", twoRules("Legendary", "Legendary").View());
	tree.WriteProjectContent("Скриня/Золото.loot");
	tree.WriteProjectContent("Скриня/Срібло.loot");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	assets::SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const assets::CMountTable>(tree.Resolve());
	desc.Pool = &pool;
	assets::CAssetRegistry registry(desc);
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	const auto settle = [&]
	{
		return test::WaitUntil([&]
		{
			pool.PumpCompletions();
			registry.Pump();
			return registry.IsIdle();
		}, std::chrono::seconds(60));
	};
	ASSERT_TRUE(settle());
	const auto redirected = [&registry]
	{
		std::vector<assets::SRecordId> records;
		SDiagnostic error;
		EXPECT_TRUE(registry.Live().RunText("is:redirected", records, &error).has_value()) << error.Message.CStr();
		std::vector<FString> paths;
		for (const assets::SRecordId record : records)
		{
			assets::SAssetData data;
			EXPECT_TRUE(registry.Live().GetRecord(record, data));
			paths.push_back(std::move(data.MountPath));
		}
		std::sort(paths.begin(), paths.end(), [] (const FString& A, const FString& B) { return A.View() < B.View(); });
		return paths;
	};
	const FString gold("/Project/Скриня/Золото.loot");
	const FString silver("/Project/Скриня/Срібло.loot");
	const auto edit = [&] (FStringView Gold, FStringView Silver)
	{
		tree.WriteProjectContent("Скриня/Assets.yml", twoRules(Gold, Silver).View());
		return registry.ScanPathsSynchronous(std::vector<FString> { FString("/Project/Скриня") }, 60.0) && settle();
	};
	EXPECT_EQ(redirected(), Names({ gold.View(), silver.View() }))
		<< assets::registry_test::Dump(registry.Live()).CStr();

	// The gold's rule says the name; the silver's still says a former one.
	ASSERT_TRUE(edit("Epic", "Legendary"));
	EXPECT_EQ(redirected(), Names({ silver.View() })) << assets::registry_test::Dump(registry.Live()).CStr();

	// The other way round: the entries are the same again, the redirects swap.
	ASSERT_TRUE(edit("Mythic", "Epic"));
	EXPECT_EQ(redirected(), Names({ gold.View() })) << assets::registry_test::Dump(registry.Live()).CStr();
	registry.ShutDown();
}

TEST(EnumFormerNamesTest, ATreeReadThroughAFormerNameIsTheEntryWithTheRedirectBitAndEveryWriterWritesTheCurrentName)
{
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types { test::TypeDescOf<enumformer::SItem>() };
	ASSERT_TRUE(types.IsRegistered());
	const TypeId item = test::CScopedTestTypes::Find<enumformer::SItem>();
	ASSERT_TRUE(CTypeRegistry::Get().IsBound(item)) << FString(CTypeRegistry::Get().GetLastErrorText()).CStr();

	// Tree -> typed: the entry, and the redirect bit only for the former names (a flag's former name in its sequence too).
	const CDataTree former = Parse("Name: Sword\nGrade: Legendary\nTraits: [ Loud, Bulky ]\n");
	const CDataTree current = Parse("Name: Sword\nGrade: Epic\nTraits: [ Loud, Heavy ]\n");
	enumformer::SItem fromFormer;
	SWalkReport formerReport;
	ASSERT_TRUE(ReadTyped(item, former.GetRoot(), &fromFormer, {}, &formerReport));
	EXPECT_EQ(fromFormer.Grade, enumformer::EGrade::Epic);
	EXPECT_EQ(static_cast<uint16>(fromFormer.Traits), 3u);
	EXPECT_TRUE(formerReport.bThroughRedirect);
	enumformer::SItem fromCurrent;
	SWalkReport currentReport;
	ASSERT_TRUE(ReadTyped(item, current.GetRoot(), &fromCurrent, {}, &currentReport));
	EXPECT_FALSE(currentReport.bThroughRedirect);
	const CDataTree flagOnly = Parse("Traits: [ Bulky ]\n");
	SWalkReport flagReport;
	enumformer::SItem fromFlag;
	ASSERT_TRUE(ReadTyped(item, flagOnly.GetRoot(), &fromFlag, {}, &flagReport));
	EXPECT_TRUE(flagReport.bThroughRedirect) << "a flag named by its former name";
	EXPECT_FALSE(ReadTyped(item, Parse("Grade: legendary\n").GetRoot(), &fromFlag))
		<< "a former name is byte for byte too";

	// Tree -> cooked: the same bytes as the current name, and the redirect bit.
	for (const cooked::EVariant variant : { cooked::EVariant::Dev, cooked::EVariant::Cook })
	{
		struct SNoImports final : SCookSink
		{
			virtual uint32 ImportIndex (assets::SAssetId64, assets::EDepFlags) override { return 0u; }
		};
		SNoImports sink;
		std::vector<uint8> formerBytes;
		std::vector<uint8> currentBytes;
		SWalkReport cookReport;
		const HDataNode formerLayers[] = { former.GetRoot() };
		const HDataNode currentLayers[] = { current.GetRoot() };
		ASSERT_TRUE(WriteCookedFromTree(item, formerLayers, sink, formerBytes, variant, {}, &cookReport));
		EXPECT_TRUE(cookReport.bThroughRedirect);
		ASSERT_TRUE(WriteCookedFromTree(item, currentLayers, sink, currentBytes, variant));
		EXPECT_EQ(formerBytes, currentBytes);
	}

	// Typed -> tree writes the current names.
	CDataTree written;
	ASSERT_TRUE(WriteTree(item, &fromFormer, nullptr, written));
	EXPECT_EQ(written.Find("Grade").GetText(), "Epic");
	EXPECT_EQ(written.Find("Traits.1").GetText(), "Heavy");

	// ApplyFormerNames (RunUpgraders, so `resave --redirected`) renames the values; EmitDocument then writes current names.
	CDataTreeEdit edit(Parse("$type: EnumTest.Item\nName: Sword\nGrade: Mythic\nTraits: [ Bulky ]\n"));
	EXPECT_TRUE(ApplyFormerNames(item, edit, edit.GetRoot()));
	EXPECT_FALSE(ApplyFormerNames(item, edit, edit.GetRoot())) << "nothing left to rename";
	CDataTree renamed;
	ASSERT_TRUE(edit.Finish(renamed));
	FString text;
	SDiagnostic error;
	ASSERT_TRUE(EmitDocument(renamed, item, text, &error)) << error.Message.CStr();
	EXPECT_EQ(text, "$type: EnumTest.Item\nName: Sword\nGrade: Epic\nTraits: [ Heavy ]\n");
}

TEST(EnumFormerNamesTest, AFormerNameGathersAsItsEntrysTagAndFlagsTheRecordRedirected)
{
	const test::CScopedTestTypes types { test::TypeDescOf<enumformer::SItem>() };
	ASSERT_TRUE(types.IsRegistered());
	const TypeId item = test::CScopedTestTypes::Find<enumformer::SItem>();

	const assets::SAnalyzeResult former =
		Gather(item, InvalidTypeId, "$type: EnumTest.Item\nGrade: Mythic\nTraits: [ Bulky ]\n");
	EXPECT_TRUE(former.Diagnostics.empty()) << (former.Diagnostics.empty() ? "" : former.Diagnostics[0].Message.CStr());
	const assets::STagDecl* grade = FindTag(former.Tags, "Grade");
	ASSERT_NE(grade, nullptr);
	EXPECT_EQ(grade->Value.Type, assets::ETagType::Enum);
	EXPECT_EQ(grade->Value.Bits, static_cast<uint64>(enumformer::EGrade::Epic));
	const assets::STagDecl* traits = FindTag(former.Tags, "Traits");
	ASSERT_NE(traits, nullptr);
	EXPECT_EQ(traits->Value.Bits, static_cast<uint64>(enumformer::ETraits::Heavy));
	EXPECT_TRUE(former.bThroughRedirect);

	const assets::SAnalyzeResult current = Gather(item, InvalidTypeId, "$type: EnumTest.Item\nGrade: Epic\n");
	EXPECT_FALSE(current.bThroughRedirect);
	ASSERT_NE(FindTag(current.Tags, "Grade"), nullptr);
	EXPECT_EQ(FindTag(current.Tags, "Grade")->Value.Bits, grade->Value.Bits);

	// A name neither current nor former is still DATA004.
	const assets::SAnalyzeResult unknown = Gather(item, InvalidTypeId, "$type: EnumTest.Item\nGrade: Uncommon\n");
	ASSERT_EQ(unknown.Diagnostics.size(), 1u);
	EXPECT_EQ(unknown.Diagnostics[0].Code, assets::Data004);
	EXPECT_FALSE(unknown.bThroughRedirect);
}

TEST(
	EnumFormerNamesTest,
	InTheRegistryADocumentAndACsvCellThatSayAFormerNameAreRedirectedAndAQueryByAFormerNameFindsThem)
{
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types {
		test::TypeDescOf<enumformer::SItem>(), test::TypeDescOf<enumformer::SLootRow>()
	};
	ASSERT_TRUE(types.IsRegistered());
	const test::rules::CRulesTree tree("Колишні імена");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules(
		"FormatVersion: 1\nRules:\n  - { Match: \"Data/*.csv\", Importer: DataTable.Csv, Settings: { RowType: EnumTest.LootRow } }\n");
	tree.WriteProjectContent("Items/Old.frt", "$type: EnumTest.Item\nName: Old\nGrade: Legendary\n");
	tree.WriteProjectContent("Items/New.frt", "$type: EnumTest.Item\nName: New\nGrade: Epic\n");
	tree.WriteProjectContent("Items/Plain.frt", "$type: EnumTest.Item\nName: Plain\nGrade: Rare\n");
	tree.WriteProjectContent("Data/Здобич.csv", "Key,Grade,Weight\nGem,Mythic,3\nCoin,Common,9\n");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	assets::SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const assets::CMountTable>(tree.Resolve());
	desc.Pool = &pool;
	assets::CAssetRegistry registry(desc);
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	ASSERT_TRUE(test::WaitUntil([&]
	{
		pool.PumpCompletions();
		registry.Pump();
		return registry.IsIdle();
	}, std::chrono::seconds(60)));

	const assets::CRegistryView& view = registry.Live();
	const auto query = [&view] (FStringView Text)
	{
		std::vector<assets::SRecordId> records;
		SDiagnostic error;
		EXPECT_TRUE(view.RunText(Text, records, &error).has_value())
			<< FString(Text).CStr() << ": " << error.Message.CStr();
		std::vector<FString> paths;
		for (const assets::SRecordId record : records)
		{
			assets::SAssetData data;
			EXPECT_TRUE(view.GetRecord(record, data));
			paths.push_back(std::move(data.MountPath));
		}
		std::sort(paths.begin(), paths.end(), [] (const FString& A, const FString& B) { return A.View() < B.View(); });
		return paths;
	};
	const FString table("/Project/Data/Здобич.csv");
	EXPECT_EQ(query("is:redirected"), Names({ table.View(), "/Project/Items/Old.frt" }))
		<< assets::registry_test::Dump(view).CStr();
	// The gathered tags are the entry's: a query by the current name and by a former name (any case) finds the same records,
	// and the same rows of the CSV.
	const std::vector<FString> epic = Names({ "/Project/Items/New.frt", "/Project/Items/Old.frt" });
	EXPECT_EQ(query("Grade=Epic"), epic) << assets::registry_test::Dump(view).CStr();
	EXPECT_EQ(query("Grade=Legendary"), epic);
	EXPECT_EQ(query("grade=mythic"), epic) << "a former name under the portable fold";
	const FString gem = table + "#Gem";
	EXPECT_EQ(query("rows Grade=Epic"), Names({ gem.View() }));
	EXPECT_EQ(query("rows Grade=Mythic"), Names({ gem.View() }));
	EXPECT_EQ(query("rows Grade=Common"), Names({ FString(table + "#Coin").View() }));
	registry.ShutDown();
}

TEST(EnumFormerNamesTest, AQueryByAnEntrysNameOrFormerNameInAnyCaseFindsThatEntrysRecordsAsTextAndAsABuiltPredicate)
{
	// The query's enum comparison matches in the settings readers' order (MatchEnumSetting): an entry's name byte for byte,
	// then under the portable fold, then a former name byte for byte, then under the fold. `ColorSpace=SRGB`, as text and as
	// a built predicate, finds the Srgb records; Linear's former name, in any case, finds the Linear records. (Y6 proved the
	// order with Linear also taking the former name "SRGB", which folds to Srgb's name: with the old order, a former name
	// byte for byte before the names under the fold, `=SRGB`, `!=SRGB`, `in (SRGB,Gamma)` and the built predicate failed.
	// Registration now refuses that shape - EColorSpaceClash - so no registered enum can tell the two orders apart.)
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types { test::TypeDescOf<enumformer::SPaint>() };
	ASSERT_TRUE(types.IsRegistered());
	const test::rules::CRulesTree tree("Фарби кольорів");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	tree.WriteProjectContent("Paints/Небо.frt", "$type: EnumTest.Paint\nColorSpace: Srgb\n");
	tree.WriteProjectContent("Paints/Плівка.frt", "$type: EnumTest.Paint\nColorSpace: Linear\n");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	assets::SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const assets::CMountTable>(tree.Resolve());
	desc.Pool = &pool;
	assets::CAssetRegistry registry(desc);
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	ASSERT_TRUE(test::WaitUntil([&]
	{
		pool.PumpCompletions();
		registry.Pump();
		return registry.IsIdle();
	}, std::chrono::seconds(60)));

	const assets::CRegistryView& view = registry.Live();
	const auto pathsOf = [&view] (const std::vector<assets::SRecordId>& Records)
	{
		std::vector<FString> paths;
		for (const assets::SRecordId record : Records)
		{
			assets::SAssetData data;
			EXPECT_TRUE(view.GetRecord(record, data));
			paths.push_back(std::move(data.MountPath));
		}
		std::sort(paths.begin(), paths.end(), [] (const FString& A, const FString& B) { return A.View() < B.View(); });
		return paths;
	};
	const auto query = [&view, &pathsOf] (FStringView Text)
	{
		std::vector<assets::SRecordId> records;
		SDiagnostic error;
		EXPECT_TRUE(view.RunText(Text, records, &error).has_value())
			<< FString(Text).CStr() << ": " << error.Message.CStr();
		return pathsOf(records);
	};
	const std::vector<FString> srgb = Names({ "/Project/Paints/Небо.frt" });
	const std::vector<FString> linear = Names({ "/Project/Paints/Плівка.frt" });
	const std::vector<FString> both = Names({ "/Project/Paints/Небо.frt", "/Project/Paints/Плівка.frt" });
	const std::pair<FStringView, const std::vector<FString>*> cases[] = {
		{ "ColorSpace=Srgb", &srgb },
		{ "ColorSpace=SRGB", &srgb },
		{ "colorspace=srgb", &srgb },
		{ "ColorSpace!=SRGB", &linear },
		{ "ColorSpace=Linear", &linear },
		{ "ColorSpace=Gamma", &linear },
		{ "ColorSpace=gAMMA", &linear },
		{ "ColorSpace in (SRGB,Gamma)", &both },
	};
	for (const auto& [text, expected] : cases)
	{
		EXPECT_EQ(query(text), *expected) << FString(text).CStr() << "\n" << assets::registry_test::Dump(view).CStr();
	}

	// The same literal in a built predicate compiles through the same comparison.
	assets::SAssetQuery built;
	built.Where("ColorSpace", assets::ECompare::Eq, assets::STagValue::FromLiteral("SRGB", false));
	assets::SCompiledQuery compiled;
	SDiagnostic error;
	ASSERT_TRUE(view.Compile(built, compiled, &error)) << error.Message.CStr();
	std::vector<assets::SRecordId> records;
	EXPECT_EQ(view.Run(compiled, records), 1u);
	EXPECT_EQ(pathsOf(records), srgb);
	registry.ShutDown();
}

TEST(EnumFormerNamesTest, LockVersion3AcceptsAnEntryRenamedThroughAFormerNameAndRefusesAFormerNameAnotherEntryTook)
{
	// Epic renamed to Legendary, which lists Epic: the files that say Epic still read. Without the former name, gone.
	const SSchemaLock locked = MakeLock({ LockedEnum("Game.Grade", { "Common", "Epic", "Rare" }) });
	EXPECT_TRUE(
		CheckPaths(
			locked,
			MakeLock({ LockedEnum("Game.Grade", { "Common", "Legendary", "Rare" }, { { "Legendary", { "Epic" } } }) }))
			.empty());
	std::vector<SDiagnostic> gone;
	EXPECT_EQ(
		CheckPaths(locked, MakeLock({ LockedEnum("Game.Grade", { "Common", "Legendary", "Rare" }) }), &gone),
		Names({ "Game.Grade.Epic" }));
	ASSERT_EQ(gone.size(), 1u);
	EXPECT_TRUE(gone[0].Message.Contains("FRT_ENUM_FORMER_NAMES")) << gone[0].Message.CStr();

	// A former name the lock holds for an entry, taken by another entry: files that say it would read as the new one.
	const SSchemaLock lockedV3 =
		MakeLock({ LockedEnum("Game.Grade", { "Common", "Epic", "Rare" }, { { "Epic", { "Mythic" } } }) });
	std::vector<SDiagnostic> reused;
	EXPECT_EQ(
		CheckPaths(
			lockedV3,
			MakeLock({
				LockedEnum("Game.Grade", { "Common", "Legendary", "Mythic", "Rare" }, { { "Legendary", { "Epic" } } })
			}),
			&reused),
		Names({ "Game.Grade.Mythic" }));
	ASSERT_EQ(reused.size(), 1u);
	EXPECT_TRUE(reused[0].Message.Contains("'Mythic'") && reused[0].Message.Contains("'Epic'"))
		<< reused[0].Message.CStr();
	EXPECT_EQ(
		CheckPaths(
			lockedV3,
			MakeLock({ LockedEnum("Game.Grade", { "Common", "Epic", "Rare" }, { { "Rare", { "Mythic" } } }) })),
		Names({ "Game.Grade.Mythic" }))
		<< "as a former name of another entry too";
	EXPECT_TRUE(
		CheckPaths(
			lockedV3,
			MakeLock({
				LockedEnum("Game.Grade", { "Common", "Legendary", "Rare" }, { { "Legendary", { "Epic", "Mythic" } } })
			})).empty())
		<< "the renamed entry keeps every old name";

	// The live enum by itself: a former name that is an entry's name, or two entries', cannot mean both.
	// (Against itself, as `schema-lock --update` checks the code, the lock-held former name is reported as taken too.)
	const SSchemaLock clashing =
		MakeLock({ LockedEnum("Game.Grade", { "Common", "Epic" }, { { "Epic", { "Common" } } }) });
	EXPECT_EQ(CheckPaths(clashing, clashing), Names({ "Game.Grade.Common", "Game.Grade.Epic" }));
	const SSchemaLock shared = MakeLock(
		{ LockedEnum("Game.Grade", { "Common", "Epic" }, { { "Common", { "Old" } }, { "Epic", { "Old" } } }) });
	EXPECT_EQ(
		CheckPaths(MakeLock({ LockedEnum("Game.Grade", { "Common", "Epic" }) }), shared), Names({ "Game.Grade.Epic" }));

	// The live lock: BuildSchemaLock records the former names; the text round-trips at FormatVersion 3.
	const test::CScopedTestTypes scoped({ test::TypeDescOf<enumformer::SItem>() }, TestModule);
	ASSERT_TRUE(scoped.IsRegistered());
	const SSchemaLock live = BuildSchemaLock(CTypeRegistry::Get(), TestModule);
	const auto grade = std::find_if(
		live.Types.begin(), live.Types.end(), [] (const SSchemaLockType& T) { return T.Name == "EnumTest.Grade"; });
	ASSERT_NE(grade, live.Types.end());
	ASSERT_EQ(grade->EntryFormerNames.size(), 1u);
	EXPECT_EQ(grade->EntryFormerNames[0].Entry, "Epic");
	EXPECT_EQ(grade->EntryFormerNames[0].FormerNames, Names({ "Legendary", "Mythic" }));
	FString text;
	ASSERT_TRUE(EmitSchemaLock(live, text));
	EXPECT_TRUE(text.StartsWith("FormatVersion: 3\n")) << text.CStr();
	EXPECT_TRUE(text.Contains(
		"  EnumTest.Grade:\n    Kind: Enum\n    Role: Plain\n    Version: 1\n    Entries: [ Common, Epic, Rare ]\n"
		"    EntryFormerNames:\n      Epic: [ Legendary, Mythic ]\n"))
		<< text.CStr();
	SSchemaLock read;
	SDiagnostic error;
	ASSERT_TRUE(ParseSchemaLock(text.View(), read, &error)) << error.Message.CStr();
	SSchemaLock expected = live;
	for (SSchemaLockType& type : expected.Types)
	{
		type.UpgradeVersions.clear();   // read from the live registry for the check, never written
	}
	EXPECT_EQ(read, expected);
}

TEST(EnumFormerNamesTest, AVersion2LockStillReadsAndChecksALaterRenameThroughAFormerName)
{
	const FStringView v2 =
		"FormatVersion: 2\n"
		"Module: Game\n"
		"Types:\n"
		"  Game.Grade:\n"
		"    Kind: Enum\n"
		"    Role: Plain\n"
		"    Version: 1\n"
		"    Entries: [ Common, Epic, Rare ]\n";
	SSchemaLock lock;
	SDiagnostic error;
	ASSERT_TRUE(ParseSchemaLock(v2, lock, &error)) << error.Message.CStr();
	EXPECT_EQ(lock.FormatVersion, 2u);
	ASSERT_EQ(lock.Types.size(), 1u);
	EXPECT_EQ(lock.Types[0].Entries, Names({ "Common", "Epic", "Rare" }));
	EXPECT_TRUE(lock.Types[0].EntryFormerNames.empty());
	EXPECT_TRUE(
		CheckPaths(
			lock,
			MakeLock({ LockedEnum("Game.Grade", { "Common", "Legendary", "Rare" }, { { "Legendary", { "Epic" } } }) }))
			.empty());
	EXPECT_EQ(
		CheckPaths(lock, MakeLock({ LockedEnum("Game.Grade", { "Common", "Rare" }) })), Names({ "Game.Grade.Epic" }));

	// A version 3 map that is no map of name lists is refused with the reason.
	EXPECT_FALSE(ParseSchemaLock(
		"FormatVersion: 3\nTypes:\n  Game.A:\n    Kind: Enum\n    EntryFormerNames: [ x ]\n", lock, &error));
	EXPECT_TRUE(error.Message.Contains("EntryFormerNames of type Game.A")) << error.Message.CStr();
	EXPECT_FALSE(ParseSchemaLock(
		"FormatVersion: 3\nTypes:\n  Game.A:\n    Kind: Enum\n    EntryFormerNames: { B: 5 }\n", lock, &error));
	EXPECT_TRUE(error.Message.Contains("former names of entry Game.A.B")) << error.Message.CStr();
}

TEST(EnumFormerNamesTest, TheJsonSchemaListsAnEnumsFormerNamesAfterItsNames)
{
	if constexpr (!FRT_WITH_EDITOR_DATA)
	{
		GTEST_SKIP() << "this build has no editor data, so it writes no JSON Schema";
	}
	const test::CScopedTestTypes types({ test::TypeDescOf<enumformer::SItem>() }, TestModule);
	ASSERT_TRUE(types.IsRegistered());
	const FStringView modules[] = { "Core", TestModule };
	SJsonSchemaOptions options;
	options.Modules = modules;
	FString text;
	SDiagnostic error;
	ASSERT_TRUE(WriteJsonSchema(CTypeRegistry::Get(), options, text, &error)) << error.Message.CStr();
	CDataTree schema;
	ASSERT_TRUE(ParseJson(text.View(), schema, &error)) << error.Message.CStr();
	const HDataNode defs = schema.GetRoot().FindChild("$defs");
	const auto names = [] (HDataNode List)
	{
		std::vector<FString> out;
		for (uint32 i = 0u; i < List.GetCount(); ++i)
		{
			out.emplace_back(List.GetValue(i).GetText());
		}
		return out;
	};
	EXPECT_EQ(
		names(defs.FindChild("EnumTest.Grade").FindChild("enum")),
		Names({ "Common", "Epic", "Rare", "Legendary", "Mythic" }));
	EXPECT_EQ(
		names(defs.FindChild("EnumTest.Traits").FindChild("items").FindChild("enum")),
		Names({ "Loud", "Heavy", "Bulky" }));
}

TEST(EnumFormerNamesTest, AddingAFormerNameChangesTheGatherHashAndNoOtherHashOfTheRecord)
{
	// One record type in two builds whose enum differs only by Epic's former names, each in a registry of its own.
	const auto record = [] (const STypeDesc& Item)
	{
		const std::unique_ptr<CTypeRegistry> registry = MakeLocalRegistry();
		const SFakeModule module;
		const TypeId type = registry->Register(Item, module.Context);
		EXPECT_NE(type, InvalidTypeId) << FString(registry->GetLastErrorText()).CStr();
		registry->Finalize();
		const STypeInfo* info = registry->Get(type);
		return info != nullptr ? info->Schema : SSchemaRecord {};
	};
	const SSchemaRecord with = record(*test::TypeDescOf<enumformer::SItem>());
	const SSchemaRecord without = record(*test::TypeDescOf<enumformer::SItemBare>());
	ASSERT_TRUE(with.GatherHash.IsValid() && without.GatherHash.IsValid());
	EXPECT_NE(with.GatherHash, without.GatherHash) << "gathering accepts other names: the tag schema moves";
	EXPECT_EQ(with.SchemaHashDev, without.SchemaHashDev) << "an enum cooks as its value: no cooked stream changes";
	EXPECT_EQ(with.SchemaHashCook, without.SchemaHashCook);
	EXPECT_EQ(with.LayoutHash, without.LayoutHash);
	EXPECT_EQ(with.DefaultsHash, without.DefaultsHash);
}
