// The generated JSON Schema of `.frt` documents (design §6.8, M5 brief G5): one draft-07 document whose root requires
// `$type` from the document types and their former names and branches on it, whose frt.DataTable entry branches again
// on `$rowType`, whose `$defs` hold every reachable struct, enum and custom type, the "@row" twins of a row's
// Instanceable struct fields, plus $assetRef and $rowRef (no type name can collide with them); it accepts what files
// legally hold (null tombstones in rows, in a row's Instanceable sub-fields and in keyed entries, a row's `$id` and
// `$note`, unknown keys, `$`-keys at any depth, in keyed arrays and string maps too) and refuses what the reflected
// types forbid; it is a valid draft-07 schema (no empty allOf/anyOf/oneOf); its bytes are deterministic (a golden file)
// and read back through ParseJson. A build without editor data refuses to write it. The documents are checked by a small
// draft-07 validator in this file that knows the keywords the writer uses. A type that an asset type names as its document
// type is one of the document types, whatever its role.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <algorithm>
#include <optional>
#include <regex>
#include <vector>

#include "EnginePaths.h"
#include "Assets/AssetTypes.h"
#include "Diagnostics/Diagnostics.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Platform/Process.h"
#include "Reflect/DataTree.h"
#include "Reflect/DataTreeJson.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/JsonSchemaWriter.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/ScopedTestTypes.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::reflect;


namespace schematest
{
enum class EGrade : uint8
{
	Common,
	Rare,
	Epic
};

enum class EHit : uint8
{
	None = 0,
	Crit = 1u << 0u,
	Pierce = 1u << 1u
};
FRT_DECLARE_FLAG_ENUM(EHit)


struct SFx
{
	float Duration = 1.f;
};


struct SFireMode
{
	FString Name;
	float RoundsPerMinute = 600.f;
	int32 Burst = 1;
};


struct SRecoil
{
	float Pitch = 0.f;
	float Yaw = 0.f;
};


struct SItemBase
{
	FString DisplayName;
	int32 Price = 10;
};


struct SAmmoRow
{
	int32 Damage = 10;
	float Penetration = 0.25f;
	TArray<SFireMode> Modes;
	assets::TSoftAssetRef<SFx> Tracer;
	SRecoil Recoil;
};


struct SWeapon : SItemBase
{
	float Damage = 10.f;
	EGrade Grade = EGrade::Common;
	EHit Hits = EHit::None;
	uint8 Level = 1u;
	TArray<SFireMode> FireModes;
	SRecoil Recoil;
	TArray<int32> Magazines;
	TStringMap<float> Multipliers;
	std::optional<int32> Override;
	assets::TSoftAssetRef<SFx> Icon;
	assets::TSoftRowRef<SAmmoRow> Ammo;
	SColor Tint;
	FString Notes;
	int32 Cache = 0;
};


// A struct no document reaches: not in the schema.
struct SUnreached
{
	int32 Value = 0;
};


// The document of an asset type of its own, with no role DataAsset.
struct SOwnKind
{
	int32 Value = 0;
};


// Types named like the schema's fixed definitions once were ("assetRef", "rowRef"): legal type names.
struct SNamedAssetRef
{
	int32 Value = 0;
};


struct SNamedRowRef
{
	int32 Value = 0;
};


struct SDefNameHolder
{
	SNamedAssetRef A;
	SNamedRowRef B;
	assets::TSoftAssetRef<SFx> Ref;
};
}


FRT_DECLARE_ENUM_REFLECTION(
	schematest::EGrade,
	FRT_ENUM_ENTRY(schematest::EGrade, Common),
	FRT_ENUM_ENTRY(schematest::EGrade, Rare),
	FRT_ENUM_ENTRY(schematest::EGrade, Epic));
FRT_DECLARE_TYPE(schematest::EGrade, "SchemaTest.Grade");
FRT_DECLARE_ENUM_REFLECTION(
	schematest::EHit,
	FRT_ENUM_ENTRY(schematest::EHit, Crit),
	FRT_ENUM_ENTRY(schematest::EHit, Pierce));
FRT_DECLARE_TYPE(schematest::EHit, "SchemaTest.Hit");
FRT_DECLARE_TYPE(schematest::SFx, "SchemaTest.Fx");
FRT_DECLARE_TYPE(schematest::SFireMode, "SchemaTest.FireMode");
FRT_DECLARE_TYPE(schematest::SRecoil, "SchemaTest.Recoil");
FRT_DECLARE_TYPE(schematest::SItemBase, "SchemaTest.ItemBase");
FRT_DECLARE_TYPE(schematest::SAmmoRow, "SchemaTest.AmmoRow");
FRT_DECLARE_TYPE(schematest::SWeapon, "SchemaTest.Weapon");
FRT_DECLARE_TYPE(schematest::SUnreached, "SchemaTest.Unreached");
FRT_DECLARE_TYPE(schematest::SOwnKind, "SchemaTest.OwnKind");
FRT_DECLARE_TYPE(schematest::SNamedAssetRef, "assetRef");
FRT_DECLARE_TYPE(schematest::SNamedRowRef, "rowRef");
FRT_DECLARE_TYPE(schematest::SDefNameHolder, "SchemaTest.DefNameHolder");

FRT_REFLECT_STRUCT(schematest::SFx, meta::DataAsset)
	FRT_FIELD(Duration, meta::Range(0.0, 10.0))
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(schematest::SFireMode, meta::Flow)
	FRT_FIELD(Name)
	FRT_FIELD(RoundsPerMinute, meta::Range(1.0, 1200.0), meta::Tooltip("Shots per minute"))
	FRT_FIELD(Burst)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(schematest::SRecoil)
	FRT_FIELD(Pitch)
	FRT_FIELD(Yaw)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(schematest::SItemBase, meta::Tooltip("Something a player can own"))
	FRT_FIELD(DisplayName, meta::Tooltip("Name shown in the UI"))
	FRT_FIELD(Price, meta::Range(0, 9999))
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(schematest::SAmmoRow, meta::TableRow, meta::FormerTypeNames("SchemaTest.OldAmmo"))
	FRT_FIELD(Damage)
	FRT_FIELD(Penetration, meta::Range(0.0, 1.0))
	FRT_FIELD(Modes, meta::Keyed("Name"))
	FRT_FIELD(Tracer)
	FRT_FIELD(Recoil, meta::Instanceable)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(
	schematest::SWeapon, meta::DataAsset, meta::Base<schematest::SItemBase>(), meta::FormerTypeNames("SchemaTest.Gun"))
	FRT_FIELD(Damage, meta::FormerNames("BaseDamage"), meta::Tooltip("Damage per shot"))
	FRT_FIELD(Grade)
	FRT_FIELD(Hits)
	FRT_FIELD(Level, meta::Range(1, 50))
	FRT_FIELD(FireModes, meta::Keyed("Name"))
	FRT_FIELD(Recoil, meta::Tooltip("Kick per shot"))
	FRT_FIELD(Magazines, meta::Required)
	FRT_FIELD(Multipliers)
	FRT_FIELD(Override)
	FRT_FIELD(Icon)
	FRT_FIELD(Ammo)
	FRT_FIELD(Tint)
	FRT_FIELD(Notes, meta::Deprecated)
	FRT_TRANSIENT(Cache)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(schematest::SUnreached)
	FRT_FIELD(Value)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(schematest::SOwnKind)
	FRT_FIELD(Value)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(schematest::SNamedAssetRef)
	FRT_FIELD(Value)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(schematest::SNamedRowRef)
	FRT_FIELD(Value)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(schematest::SDefNameHolder, meta::DataAsset)
	FRT_FIELD(A)
	FRT_FIELD(B)
	FRT_FIELD(Ref)
FRT_REFLECT_END()


namespace
{
constexpr FStringLiteral TestModule = "Core-Test.Schema";

// The writer refuses without editor data (WriteJsonSchema); ABuildWithoutEditorDataRefusesToWriteTheSchema checks that.
#define FRT_SKIP_WITHOUT_EDITOR_DATA() \
	if constexpr (!FRT_WITH_EDITOR_DATA) \
	{ \
		GTEST_SKIP() << "this build has no editor data, so it writes no JSON Schema"; \
	}


/**
 * Draft-07 for the keywords the writer emits: $ref (local "#/$defs/<name>", siblings ignored), type, enum, const,
 * properties, patternProperties, additionalProperties, propertyNames, required, items, minItems, maxItems, minLength,
 * pattern, minimum, maximum, allOf, anyOf, if/then. Everything else is an annotation. A YAML instance is typed as YAML 1.2's core schema
 * reads it: a plain scalar is a boolean, an integer or a number when it reads as one, else a string.
 */
class CMiniValidator
{
public:
	explicit CMiniValidator (const CDataTree& Schema)
		: Root(Schema.GetRoot())
	{}

	// The paths of the instance's violations ("Rows.Rifle556.Damage"), empty when it is valid.
	[[nodiscard]] std::vector<FString> Validate (HDataNode Instance) const
	{
		std::vector<FString> errors;
		(void)Check(Root, Instance, "", &errors);
		return errors;
	}

private:
	enum class EType
	{
		Null,
		Boolean,
		Integer,
		Number,
		String,
		Object,
		Array
	};

	[[nodiscard]] static EType Classify (HDataNode Node)
	{
		if (!Node.IsValid() || Node.IsNull())
		{
			return EType::Null;
		}
		if (Node.IsMap())
		{
			return EType::Object;
		}
		if (Node.IsSequence())
		{
			return EType::Array;
		}
		if (Node.GetScalarStyle() == EScalarStyle::Plain)
		{
			if (Node.AsBool().has_value())
			{
				return EType::Boolean;
			}
			if (Node.AsInt64().has_value())
			{
				return EType::Integer;
			}
			if (Node.AsDouble().has_value())
			{
				return EType::Number;
			}
		}
		return EType::String;
	}

	[[nodiscard]] static bool IsType (FStringView Name, EType Type)
	{
		return (Name == "null" && Type == EType::Null) || (Name == "boolean" && Type == EType::Boolean)
			|| (Name == "integer" && Type == EType::Integer)
			|| (Name == "number" && (Type == EType::Integer || Type == EType::Number))
			|| (Name == "string" && Type == EType::String) || (Name == "object" && Type == EType::Object)
			|| (Name == "array" && Type == EType::Array);
	}

	[[nodiscard]] static bool SameValue (HDataNode Expected, HDataNode Instance)
	{
		return Instance.IsScalar() && Expected.IsScalar() && Instance.GetText() == Expected.GetText();
	}

	[[nodiscard]] static FString Join (FStringView Path, FStringView Key)
	{
		return Path.IsEmpty() ? FString(Key) : FString::Format("{}.{}", Path, Key);
	}

	static bool Fail (std::vector<FString>* Errors, FStringView Path)
	{
		if (Errors != nullptr)
		{
			Errors->emplace_back(Path.IsEmpty() ? FStringView("$") : Path);
		}
		return false;
	}

	bool Check (HDataNode Schema, HDataNode Instance, FStringView Path, std::vector<FString>* Errors) const
	{
		if (const HDataNode ref = Schema.FindChild("$ref"))
		{
			const FStringView target = ref.GetText();
			EXPECT_TRUE(target.StartsWith("#/$defs/")) << FString(target).CStr();
			const HDataNode def = Root.FindChild("$defs").FindChild(target.RightChop(8u));
			EXPECT_TRUE(def.IsValid()) << "no definition " << FString(target).CStr();
			return Check(def, Instance, Path, Errors);
		}
		const EType type = Classify(Instance);
		bool bValid = true;
		if (const HDataNode types = Schema.FindChild("type"))
		{
			bool bAny = false;
			if (types.IsSequence())
			{
				for (uint32 i = 0u; i < types.GetCount(); ++i)
				{
					bAny = bAny || IsType(types.GetValue(i).GetText(), type);
				}
			}
			else
			{
				bAny = IsType(types.GetText(), type);
			}
			if (!bAny)
			{
				return Fail(Errors, Path);
			}
		}
		if (const HDataNode values = Schema.FindChild("enum"))
		{
			bool bAny = false;
			for (uint32 i = 0u; i < values.GetCount(); ++i)
			{
				bAny = bAny || SameValue(values.GetValue(i), Instance);
			}
			bValid = (bAny || Fail(Errors, Path)) && bValid;
		}
		if (const HDataNode value = Schema.FindChild("const"))
		{
			bValid = (SameValue(value, Instance) || Fail(Errors, Path)) && bValid;
		}
		if (type == EType::Object)
		{
			const HDataNode properties = Schema.FindChild("properties");
			const HDataNode patterns = Schema.FindChild("patternProperties");
			const HDataNode additional = Schema.FindChild("additionalProperties");
			const HDataNode names = Schema.FindChild("propertyNames");
			for (uint32 i = 0u; i < Instance.GetCount(); ++i)
			{
				const FStringView key = Instance.GetKey(i);
				const FString path = Join(Path, key);
				bool bListed = false;
				if (const HDataNode property = properties.FindChild(key))
				{
					bValid = Check(property, Instance.GetValue(i), path.View(), Errors) && bValid;
					bListed = true;
				}
				for (uint32 p = 0u; p < patterns.GetCount(); ++p)
				{
					if (Matches(patterns.GetKey(p), key))
					{
						bValid = Check(patterns.GetValue(p), Instance.GetValue(i), path.View(), Errors) && bValid;
						bListed = true;
					}
				}
				if (bListed)
				{}
				else if (additional.IsMap())
				{
					bValid = Check(additional, Instance.GetValue(i), path.View(), Errors) && bValid;
				}
				else if (additional.IsValid() && additional.GetText() == "false")
				{
					bValid = Fail(Errors, path.View());
				}
				if (names.IsValid())
				{
					// Keys are strings, so only the string keywords of propertyNames apply.
					bValid = CheckPattern(names, key, path.View(), Errors) && bValid;
				}
			}
			if (const HDataNode required = Schema.FindChild("required"))
			{
				for (uint32 i = 0u; i < required.GetCount(); ++i)
				{
					if (!Instance.FindChild(required.GetValue(i).GetText()).IsValid())
					{
						bValid = Fail(Errors, Join(Path, required.GetValue(i).GetText()).View());
					}
				}
			}
		}
		if (type == EType::Array)
		{
			if (const HDataNode items = Schema.FindChild("items"))
			{
				for (uint32 i = 0u; i < Instance.GetCount(); ++i)
				{
					bValid =
						Check(items, Instance.GetValue(i), Join(Path, FString::Format("{}", i).View()).View(), Errors)
						&& bValid;
				}
			}
			const std::optional<int64> minItems = Schema.FindChild("minItems").AsInt64();
			const std::optional<int64> maxItems = Schema.FindChild("maxItems").AsInt64();
			if ((minItems.has_value() && Instance.GetCount() < *minItems)
				|| (maxItems.has_value() && Instance.GetCount() > *maxItems))
			{
				bValid = Fail(Errors, Path);
			}
		}
		if (type == EType::String)
		{
			bValid = CheckPattern(Schema, Instance.GetText(), Path, Errors) && bValid;
		}
		if (type == EType::Integer || type == EType::Number)
		{
			const double value = *Instance.AsDouble();
			const std::optional<double> minimum = Schema.FindChild("minimum").AsDouble();
			const std::optional<double> maximum = Schema.FindChild("maximum").AsDouble();
			if ((minimum.has_value() && value < *minimum) || (maximum.has_value() && value > *maximum))
			{
				bValid = Fail(Errors, Path);
			}
		}
		if (const HDataNode all = Schema.FindChild("allOf"))
		{
			for (uint32 i = 0u; i < all.GetCount(); ++i)
			{
				bValid = Check(all.GetValue(i), Instance, Path, Errors) && bValid;
			}
		}
		if (const HDataNode any = Schema.FindChild("anyOf"))
		{
			bool bAny = false;
			for (uint32 i = 0u; i < any.GetCount() && !bAny; ++i)
			{
				bAny = Check(any.GetValue(i), Instance, Path, nullptr);
			}
			if (!bAny)
			{
				// Say which branch the instance meant: the errors of the first one that is not the null branch.
				for (uint32 i = 0u; i < any.GetCount(); ++i)
				{
					if (any.GetValue(i).FindChild("type").GetText() != "null")
					{
						(void)Check(any.GetValue(i), Instance, Path, Errors);
						break;
					}
				}
				bValid = Fail(Errors, Path);
			}
		}
		if (const HDataNode condition = Schema.FindChild("if"))
		{
			if (Check(condition, Instance, Path, nullptr))
			{
				bValid = Check(Schema.FindChild("then"), Instance, Path, Errors) && bValid;
			}
		}
		return bValid;
	}

	[[nodiscard]] static bool Matches (FStringView Pattern, FStringView Text)
	{
		const std::regex regex(Pattern.GetData(), Pattern.GetData() + Pattern.Len(), std::regex::ECMAScript);
		return std::regex_search(Text.GetData(), Text.GetData() + Text.Len(), regex);
	}

	static bool CheckPattern (HDataNode Schema, FStringView Text, FStringView Path, std::vector<FString>* Errors)
	{
		bool bValid = true;
		if (const HDataNode pattern = Schema.FindChild("pattern"))
		{
			bValid = Matches(pattern.GetText(), Text);
		}
		const std::optional<int64> minLength = Schema.FindChild("minLength").AsInt64();
		if (minLength.has_value() && Text.Len() < *minLength)
		{
			bValid = false;
		}
		return bValid || Fail(Errors, Path);
	}

	HDataNode Root;
};


FString WriteSchema ()
{
	const FStringView modules[] = { "Core", TestModule };
	SJsonSchemaOptions options;
	options.Modules = modules;
	FString text;
	SDiagnostic error;
	EXPECT_TRUE(WriteJsonSchema(CTypeRegistry::Get(), options, text, &error)) << error.Message.CStr();
	return text;
}

CDataTree ParseSchema (FStringView Text)
{
	CDataTree tree;
	SDiagnostic error;
	EXPECT_TRUE(ParseJson(Text, tree, &error)) << error.Message.CStr() << " at line " << error.Line;
	return tree;
}

std::vector<FString> ValidateYaml (const CMiniValidator& Validator, FStringView Yaml)
{
	CDataTree document;
	SDiagnostic error;
	EXPECT_TRUE(ParseYaml(Yaml, document, &error)) << error.Message.CStr();
	return Validator.Validate(document.GetRoot());
}

std::vector<FString> Paths (std::initializer_list<FStringView> Paths)
{
	std::vector<FString> paths;
	for (const FStringView path : Paths)
	{
		paths.emplace_back(path);
	}
	return paths;
}

bool Contains (const std::vector<FString>& Paths, FStringView Path)
{
	return std::find_if(Paths.begin(), Paths.end(), [&] (const FString& Each) { return Each == Path; }) != Paths.end();
}

// Every object in the schema: none may refuse keys it does not list (unknown keys and $-keys at any depth are legal),
// and every allOf, anyOf and oneOf holds one schema at least (draft-07's meta-schema: a validator such as Ajv refuses
// the whole file otherwise).
void ExpectOpenAndWellFormed (HDataNode Node, FStringView Path)
{
	if (Node.IsMap())
	{
		const HDataNode additional = Node.FindChild("additionalProperties");
		EXPECT_FALSE(additional.IsScalar() && additional.GetText() == "false") << FString(Path).CStr();
		EXPECT_FALSE(Node.FindChild("propertyNames").IsValid() && !Path.EndsWith("Rows")) << FString(Path).CStr();
		for (const FStringView keyword : { FStringView("allOf"), FStringView("anyOf"), FStringView("oneOf") })
		{
			const HDataNode list = Node.FindChild(keyword);
			EXPECT_TRUE(!list.IsValid() || (list.IsSequence() && list.GetCount() > 0u))
				<< FString(Path).CStr() << "/" << FString(keyword).CStr() << " is empty or no list";
		}
	}
	for (uint32 i = 0u; i < Node.GetCount(); ++i)
	{
		const FString path = FString::Format("{}/{}", Path, Node.IsMap() ? Node.GetKey(i) : FStringView("*"));
		ExpectOpenAndWellFormed(Node.GetValue(i), path.View());
	}
}

constexpr FStringLiteral ValidTable =
	"$type: frt.DataTable\n"
	"$rowType: SchemaTest.AmmoRow\n"
	"$rowIdMode: Derived\n"
	"$note: \"Ammunition, one row per caliber\"\n"
	"Defaults:\n"
	"  Penetration: 0.25\n"
	"  Modes:\n"
	"    Burst: { RoundsPerMinute: 900, Burst: 3 }\n"
	"Rows:\n"
	"  Pistol9mm:\n"
	"    Damage: 18\n"
	"  Rifle556:\n"
	"    $note: \"Tracers every fifth round\"\n"
	"    Damage: 24\n"
	"    Penetration: ~\n"
	"    Modes:\n"
	"      Burst: ~\n"
	"    Tracer: { $asset: 3e4f5a6b7c8d4e0f9a2b3c4d5e6f7081, path: /Project/FX/Tracer.frt }\n"
	"    Recoil: { Pitch: ~, Yaw: 0.5 }\n"
	"  Shotgun12ga:\n"
	"    $id: $4c1f9e27a05d3b68\n"
	"    Damage: 9\n"
	"    Tracer: null\n"
	"  Empty:\n";

constexpr FStringLiteral ValidWeapon =
	"$type: SchemaTest.Weapon\n"
	"$note: A rifle\n"
	"DisplayName: Rifle\n"
	"Price: 120\n"
	"BaseDamage: 12\n"
	"Grade: Rare\n"
	"Hits: [ Crit, Pierce ]\n"
	"Level: 7\n"
	"FireModes:\n"
	"  $note: one per trigger mode\n"
	"  Auto: { RoundsPerMinute: 600, $id: $0123456789abcdef }\n"
	"  Burst: ~\n"
	"Recoil: { Pitch: 1.5 }\n"
	"Magazines: [ 30, 20 ]\n"
	"Multipliers: { $note: tuning, Head: 2, Leg: ~ }\n"
	"Override: ~\n"
	"Icon: null\n"
	"Ammo: { $asset: 1b2c3d4e5f604182a3b4c5d6e7f80912, row: Shotgun12ga, id: $4c1f9e27a05d3b68, path: /Project/Data/Ammo.frt }\n"
	"Tint: [ 1, 0.5, 0.25 ]\n"
	"Notes: old\n"
	"Extra:\n"
	"  Deep:\n"
	"    Deeper:\n"
	"      $id: $0123456789abcdef\n"
	"      $note: three maps down\n"
	"Unknown: 5\n";
}


TEST(JsonSchemaWriterTest, TheSchemaReadsBackAsJsonAndBranchesOnTheDocumentAndRowTypes)
{
	FRT_SKIP_WITHOUT_EDITOR_DATA();
	FRT_TEST_MEMORY_POOL();
	test::CScopedTestTypes types(
		{
			test::TypeDescOf<schematest::SWeapon>(), test::TypeDescOf<schematest::SAmmoRow>(),
			test::TypeDescOf<schematest::SFx>(), test::TypeDescOf<schematest::SItemBase>(),
			test::TypeDescOf<schematest::SUnreached>()
		},
		TestModule);
	ASSERT_TRUE(types.IsRegistered()) << FString(CTypeRegistry::Get().GetLastErrorText()).CStr();
	const FString text = WriteSchema();
	const CDataTree schema = ParseSchema(text.View());
	const HDataNode root = schema.GetRoot();
	ASSERT_TRUE(root.IsMap());

	EXPECT_EQ(root.Find("$schema").GetText(), "http://json-schema.org/draft-07/schema#");
	EXPECT_EQ(root.Find("required.0").GetText(), "$type");
	// Document types (data assets, frt.DataTable and the other document types of Core's asset types: frt.Material and the input
	// types) and their former names, sorted; no row or nested type.
	const HDataNode names = root.Find("properties.$type.enum");
	ASSERT_EQ(names.GetCount(), 7u);
	EXPECT_EQ(names.GetValue(0).GetText(), "SchemaTest.Fx");
	EXPECT_EQ(names.GetValue(1).GetText(), "SchemaTest.Gun");
	EXPECT_EQ(names.GetValue(2).GetText(), "SchemaTest.Weapon");
	EXPECT_EQ(names.GetValue(3).GetText(), "frt.DataTable");
	EXPECT_EQ(names.GetValue(4).GetText(), "frt.InputAction");
	EXPECT_EQ(names.GetValue(5).GetText(), "frt.InputActionMap");
	EXPECT_EQ(names.GetValue(6).GetText(), "frt.Material");
	for (const FStringView key : { FStringView("$version"), FStringView("$note"), FStringView("$rowIdMode") })
	{
		EXPECT_TRUE(root.FindChild("properties").FindChild(key).IsValid()) << FString(key).CStr();
	}
	// One branch per name, a former name pointing at its type's entry.
	const HDataNode branches = root.FindChild("allOf");
	ASSERT_EQ(branches.GetCount(), 7u);
	EXPECT_EQ(branches.GetValue(1).Find("if.properties.$type.const").GetText(), "SchemaTest.Gun");
	EXPECT_EQ(branches.GetValue(1).Find("then.$ref").GetText(), "#/$defs/SchemaTest.Weapon");
	EXPECT_EQ(branches.GetValue(3).Find("then.$ref").GetText(), "#/$defs/frt.DataTable");
	EXPECT_EQ(branches.GetValue(5).Find("then.$ref").GetText(), "#/$defs/frt.InputActionMap");
	EXPECT_EQ(branches.GetValue(6).Find("then.$ref").GetText(), "#/$defs/frt.Material");
	EXPECT_EQ(root.FindChild("additionalProperties").GetText(), "true");

	// $defs: every reachable struct, enum and custom type, the row's Instanceable struct's twin, $assetRef and $rowRef,
	// sorted by name.
	const HDataNode defs = root.FindChild("$defs");
	std::vector<FString> defNames;
	for (uint32 i = 0u; i < defs.GetCount(); ++i)
	{
		defNames.emplace_back(defs.GetKey(i));
	}
	EXPECT_EQ(
		defNames,
		Paths({
			"$assetRef", "$rowRef", "SchemaTest.AmmoRow", "SchemaTest.FireMode", "SchemaTest.Fx", "SchemaTest.Grade",
			"SchemaTest.Hit", "SchemaTest.ItemBase", "SchemaTest.Recoil", "SchemaTest.Recoil@row", "SchemaTest.Weapon",
			"frt.AlphaMode", "frt.Color", "frt.DataTable", "frt.InputAction", "frt.InputActionEntry",
			"frt.InputActionKind",
			"frt.InputActionMap", "frt.Material", "frt.MaterialAlbedo", "frt.MaterialAlpha", "frt.MaterialEmissive",
			"frt.MaterialNormal", "frt.MaterialOcclusion", "frt.MaterialSpecular"
		}));

	// The table entry discriminates on $rowType (the row type and its former name) and keys rows by the row key grammar.
	const HDataNode table = defs.FindChild("frt.DataTable");
	EXPECT_EQ(table.Find("required.0").GetText(), "$rowType");
	EXPECT_EQ(table.Find("properties.$rowType.enum").GetCount(), 2u);
	EXPECT_EQ(table.Find("properties.Rows.propertyNames.pattern").GetText(), "^[A-Za-z_][A-Za-z0-9_.-]{0,62}$");
	EXPECT_EQ(table.FindChild("allOf").GetCount(), 2u);
	EXPECT_EQ(
		table.Find("allOf.0.then.properties.Rows.additionalProperties.anyOf.0.$ref").GetText(),
		"#/$defs/SchemaTest.AmmoRow");

	// A row declares $id and $note, and every field of it takes null; the weapon's base fields come first, a former
	// field name follows the fields with a deprecation message, the transient member is absent.
	const HDataNode row = defs.FindChild("SchemaTest.AmmoRow");
	EXPECT_EQ(row.Find("properties.$id.pattern").GetText(), "^\\$[0-9a-f]{16}$");
	EXPECT_TRUE(row.Find("properties.$note").IsValid());
	EXPECT_EQ(row.Find("properties.Damage.type.1").GetText(), "null");
	// The row overrides its Instanceable struct per sub-field: the twin's sub-fields take null; the weapon's (a data
	// asset's) Recoil keeps the plain entry.
	EXPECT_EQ(row.Find("properties.Recoil.anyOf.0.$ref").GetText(), "#/$defs/SchemaTest.Recoil@row");
	EXPECT_EQ(defs.FindChild("SchemaTest.Recoil@row").Find("properties.Pitch.type.1").GetText(), "null");
	EXPECT_EQ(defs.FindChild("SchemaTest.Recoil").Find("properties.Pitch.type").GetText(), "number");
	const HDataNode weapon = defs.FindChild("SchemaTest.Weapon").FindChild("properties");
	EXPECT_EQ(weapon.GetKey(0u), "DisplayName");
	EXPECT_EQ(weapon.GetKey(1u), "Price");
	EXPECT_EQ(weapon.GetKey(2u), "Damage");
	EXPECT_EQ(weapon.GetKey(weapon.GetCount() - 1u), "BaseDamage");
	EXPECT_EQ(weapon.Find("BaseDamage.deprecationMessage").GetText(), "renamed to Damage");
	EXPECT_FALSE(weapon.FindChild("Cache").IsValid());
	EXPECT_EQ(weapon.Find("Ammo.$ref").GetText(), "#/$defs/$rowRef");
	EXPECT_EQ(weapon.Find("Icon.$ref").GetText(), "#/$defs/$assetRef");
	EXPECT_EQ(weapon.Find("Override.type.1").GetText(), "null");
	EXPECT_EQ(weapon.Find("Level.minimum").GetText(), "1");
	EXPECT_EQ(weapon.Find("Level.maximum").GetText(), "50");
	EXPECT_EQ(weapon.Find("Magazines.minItems").GetText(), "1");
	EXPECT_EQ(
		weapon.Find("Notes.deprecationMessage").GetText(), "Notes is deprecated: it is read, but no longer written");
	EXPECT_EQ(defs.FindChild("SchemaTest.Hit").FindChild("type").GetText(), "array");
	// A Tooltip beside a $ref is wrapped (draft-07 ignores a $ref's siblings); keyed arrays are objects.
	EXPECT_EQ(weapon.Find("Recoil.allOf.0.$ref").GetText(), "#/$defs/SchemaTest.Recoil");
	EXPECT_EQ(weapon.Find("Recoil.description").GetText(), "Kick per shot");
	EXPECT_FALSE(weapon.Find("Recoil.$ref").IsValid());
	EXPECT_EQ(weapon.Find("Damage.description").GetText(), "Damage per shot");
	EXPECT_EQ(weapon.Find("FireModes.type").GetText(), "object");
	EXPECT_EQ(defs.FindChild("SchemaTest.ItemBase").FindChild("description").GetText(), "Something a player can own");
	// A keyed array's and a string map's object exempt reserved $-keys from the entry schema, not $-ids.
	EXPECT_TRUE(weapon.Find("FireModes.patternProperties").FindChild("^\\$(?![0-9a-f]{16}$)").IsValid());
	EXPECT_TRUE(weapon.Find("Multipliers.patternProperties").FindChild("^\\$(?![0-9a-f]{16}$)").IsValid());

	ExpectOpenAndWellFormed(root, "");
}

TEST(JsonSchemaWriterTest, TheSchemaAcceptsWhatFilesLegallyHold)
{
	FRT_SKIP_WITHOUT_EDITOR_DATA();
	FRT_TEST_MEMORY_POOL();
	test::CScopedTestTypes types(
		{
			test::TypeDescOf<schematest::SWeapon>(), test::TypeDescOf<schematest::SAmmoRow>(),
			test::TypeDescOf<schematest::SFx>(), test::TypeDescOf<schematest::SItemBase>()
		},
		TestModule);
	ASSERT_TRUE(types.IsRegistered()) << FString(CTypeRegistry::Get().GetLastErrorText()).CStr();
	const CDataTree schema = ParseSchema(WriteSchema().View());
	const CMiniValidator validator(schema);

	// Tombstones in rows (`Penetration: ~`), in a row's Instanceable struct (`Recoil: { Pitch: ~ }`) and in keyed entries
	// (`Burst: ~`), a pinned row id, a row note, an empty row.
	EXPECT_EQ(ValidateYaml(validator, ValidTable), Paths({}));
	// Unknown keys and $-keys three maps down and in a keyed array and a string map, null references and optionals,
	// flags, a color.
	EXPECT_EQ(ValidateYaml(validator, ValidWeapon), Paths({}));
	// The former type names of both discriminators branch like the current ones.
	EXPECT_EQ(ValidateYaml(validator, "$type: SchemaTest.Gun\nDamage: 3\n"), Paths({}));
	EXPECT_EQ(
		ValidateYaml(validator, "$type: frt.DataTable\n$rowType: SchemaTest.OldAmmo\nRows:\n  A:\n    Damage: 1\n"),
		Paths({}));
}

TEST(JsonSchemaWriterTest, TheSchemaRefusesWhatTheTypesForbid)
{
	FRT_SKIP_WITHOUT_EDITOR_DATA();
	FRT_TEST_MEMORY_POOL();
	test::CScopedTestTypes types(
		{
			test::TypeDescOf<schematest::SWeapon>(), test::TypeDescOf<schematest::SAmmoRow>(),
			test::TypeDescOf<schematest::SFx>(), test::TypeDescOf<schematest::SItemBase>()
		},
		TestModule);
	ASSERT_TRUE(types.IsRegistered()) << FString(CTypeRegistry::Get().GetLastErrorText()).CStr();
	const CDataTree schema = ParseSchema(WriteSchema().View());
	const CMiniValidator validator(schema);
	const auto refused = [&] (FStringView Yaml, FStringView Path)
	{
		const std::vector<FString> errors = ValidateYaml(validator, Yaml);
		EXPECT_TRUE(Contains(errors, Path)) << "expected an error at " << FString(Path).CStr() << " for:\n"
			<< FString(Yaml).CStr();
	};

	refused("$note: no type\n", "$type");
	refused("$type: SchemaTest.Nope\n", "$type");
	refused("$type: SchemaTest.AmmoRow\n", "$type");   // a row type is no document type
	refused("$type: SchemaTest.Weapon\nGrade: Legendary\n", "Grade");
	refused("$type: SchemaTest.Gun\nGrade: Legendary\n", "Grade");
	refused("$type: SchemaTest.Weapon\nHits: [ Crit, Nope ]\n", "Hits.1");
	refused("$type: SchemaTest.Weapon\nLevel: 300\n", "Level");
	refused("$type: SchemaTest.Weapon\nLevel: 2.5\n", "Level");
	refused("$type: SchemaTest.Weapon\nDamage: lots\n", "Damage");
	refused("$type: SchemaTest.Weapon\nBaseDamage: lots\n", "BaseDamage");
	refused("$type: SchemaTest.Weapon\nMagazines: []\n", "Magazines");
	refused("$type: SchemaTest.Weapon\nTint: [ 1 ]\n", "Tint");
	refused("$type: SchemaTest.Weapon\nIcon: { path: /Project/A.frt }\n", "Icon.$asset");
	refused("$type: SchemaTest.Weapon\nIcon: { $asset: nothex }\n", "Icon.$asset");
	refused("$type: SchemaTest.Weapon\nAmmo: { $asset: 1b2c3d4e5f604182a3b4c5d6e7f80912, row: 9mm }\n", "Ammo.row");
	refused(
		"$type: SchemaTest.Weapon\nAmmo: { $asset: 1b2c3d4e5f604182a3b4c5d6e7f80912, row: A, id: 12 }\n", "Ammo.id");
	refused("$type: SchemaTest.Weapon\nDamage: ~\n", "Damage");                    // a data asset's field is no tombstone
	refused("$type: SchemaTest.Weapon\nRecoil: { Pitch: ~ }\n", "Recoil.Pitch");   // nor its nested struct's
	// A $-key in a string map is exempt, but one in the native id form is an entry like any other.
	refused("$type: SchemaTest.Weapon\nMultipliers: { $0123456789abcdef: lots }\n", "Multipliers.$0123456789abcdef");
	refused("$type: frt.DataTable\nRows: {}\n", "$rowType");
	refused("$type: frt.DataTable\n$rowType: SchemaTest.Weapon\n", "$rowType");
	refused("$type: frt.DataTable\n$rowType: SchemaTest.AmmoRow\nRows:\n  9mm:\n    Damage: 1\n", "Rows.9mm");
	refused("$type: frt.DataTable\n$rowType: SchemaTest.AmmoRow\nRows:\n  A:\n    $id: $XYZ\n", "Rows.A.$id");
	refused("$type: frt.DataTable\n$rowType: SchemaTest.AmmoRow\nRows:\n  A:\n    Damage: high\n", "Rows.A.Damage");
	refused("$type: frt.DataTable\n$rowType: SchemaTest.AmmoRow\nDefaults:\n  Damage: high\n", "Defaults.Damage");
	refused(
		"$type: frt.DataTable\n$rowType: SchemaTest.AmmoRow\nRows:\n  A:\n    Recoil: { Pitch: high }\n",
		"Rows.A.Recoil.Pitch");
	refused("$type: frt.DataTable\n$rowType: SchemaTest.AmmoRow\n$rowIdMode: Sometimes\n", "$rowIdMode");
	refused("$type: frt.DataTable\n$rowType: SchemaTest.AmmoRow\n$rowVersion: 0\n", "$rowVersion");
	refused("$type: SchemaTest.Weapon\nLevel: 0\n", "Level");
	refused(
		"$type: frt.DataTable\n$rowType: SchemaTest.AmmoRow\nRows:\n  A:\n    Penetration: 2\n", "Rows.A.Penetration");
	refused(
		"$type: SchemaTest.Weapon\nFireModes:\n  Auto: { RoundsPerMinute: 5000 }\n", "FireModes.Auto.RoundsPerMinute");
}

TEST(JsonSchemaWriterTest, TheBytesAreDeterministicAndMatchTheGoldenFile)
{
	FRT_SKIP_WITHOUT_EDITOR_DATA();
	FRT_TEST_MEMORY_POOL();
	test::CScopedTestTypes types(
		{
			test::TypeDescOf<schematest::SWeapon>(), test::TypeDescOf<schematest::SAmmoRow>(),
			test::TypeDescOf<schematest::SFx>(), test::TypeDescOf<schematest::SItemBase>(),
			test::TypeDescOf<schematest::SUnreached>()
		},
		TestModule);
	ASSERT_TRUE(types.IsRegistered()) << FString(CTypeRegistry::Get().GetLastErrorText()).CStr();
	const FString text = WriteSchema();
	EXPECT_EQ(WriteSchema(), text);
	ASSERT_FALSE(text.IsEmpty());
	EXPECT_TRUE(text.View().EndsWith("}\n"));
	EXPECT_FALSE(text.View().Contains('\r'));
	EXPECT_FALSE(text.View().StartsWith("\xEF\xBB\xBF"));

	const std::filesystem::path goldenPath =
		paths::GetEngineDir() / "Core-Test" / "Reflect" / "Golden" / "JsonSchema.json";
	const FString read = platform::ReadFileText(goldenPath).value_or(FString());
	FString golden;
	for (const char c : read.View())
	{
		if (c != '\r')   // a checkout with core.autocrlf may hold CRLF
		{
			golden += c;
		}
	}
	if (golden != text)
	{
		const std::filesystem::path actual = std::filesystem::temp_directory_path()
			/ FString::Format("FRT JsonSchema.written.{}.json", platform::GetCurrentProcessId()).ToPath();
		(void)platform::WriteFileText(actual, text);
		ADD_FAILURE() << "the schema differs from " << FString::FromPath(goldenPath).CStr() << "; it is in "
			<< FString::FromPath(actual).CStr() << ": copy it over the golden file when the change is meant";
	}
}

TEST(JsonSchemaWriterTest, ASchemaOfCoreAloneHasTheTableTypeAndNoRowType)
{
	FRT_SKIP_WITHOUT_EDITOR_DATA();
	const FStringView modules[] = { "Core" };
	SJsonSchemaOptions options;
	options.Modules = modules;
	FString text;
	ASSERT_TRUE(WriteJsonSchema(CTypeRegistry::Get(), options, text));
	const CDataTree schema = ParseSchema(text.View());
	EXPECT_EQ(schema.Find("properties.$type.enum.0").GetText(), core_types::DataTableName);
	// No row type to list: $rowType says only that it is a name.
	const HDataNode table = schema.GetRoot().FindChild("$defs").FindChild(core_types::DataTableName);
	EXPECT_EQ(table.Find("properties.$rowType.type").GetText(), "string");
	// No row type, no branch: the table entry has no allOf at all (draft-07 refuses an empty one).
	EXPECT_FALSE(table.FindChild("allOf").IsValid());
	// The import-facts types are Plain and reached by no document.
	EXPECT_FALSE(schema.GetRoot().FindChild("$defs").FindChild("frt.Texture").IsValid());
	ExpectOpenAndWellFormed(schema.GetRoot(), "");

	// A module with no document type at all: the root has no allOf either.
	const FStringView none[] = { "Core-Test.NoSuchModule" };
	options.Modules = none;
	ASSERT_TRUE(WriteJsonSchema(CTypeRegistry::Get(), options, text));
	const CDataTree empty = ParseSchema(text.View());
	EXPECT_EQ(empty.Find("properties.$type.type").GetText(), "string");
	EXPECT_FALSE(empty.GetRoot().FindChild("allOf").IsValid());
	ExpectOpenAndWellFormed(empty.GetRoot(), "");
}

TEST(JsonSchemaWriterTest, TypesNamedLikeTheFixedDefinitionsGetEntriesOfTheirOwn)
{
	FRT_SKIP_WITHOUT_EDITOR_DATA();
	FRT_TEST_MEMORY_POOL();
	test::CScopedTestTypes types(
		{ test::TypeDescOf<schematest::SDefNameHolder>(), test::TypeDescOf<schematest::SFx>() }, TestModule);
	ASSERT_TRUE(types.IsRegistered()) << FString(CTypeRegistry::Get().GetLastErrorText()).CStr();
	const CDataTree schema = ParseSchema(WriteSchema().View());
	const HDataNode defs = schema.GetRoot().FindChild("$defs");
	EXPECT_TRUE(defs.FindChild("assetRef").IsValid());
	EXPECT_TRUE(defs.FindChild("rowRef").IsValid());
	EXPECT_TRUE(defs.FindChild("$assetRef").IsValid());
	EXPECT_TRUE(defs.FindChild("$rowRef").IsValid());
	const HDataNode holder = defs.FindChild("SchemaTest.DefNameHolder").FindChild("properties");
	EXPECT_EQ(holder.Find("A.$ref").GetText(), "#/$defs/assetRef");
	EXPECT_EQ(holder.Find("B.$ref").GetText(), "#/$defs/rowRef");
	EXPECT_EQ(holder.Find("Ref.$ref").GetText(), "#/$defs/$assetRef");

	const CMiniValidator validator(schema);
	EXPECT_EQ(
		ValidateYaml(validator, "$type: SchemaTest.DefNameHolder\nA: { Value: 1 }\nB: { Value: 2 }\nRef: null\n"),
		Paths({}));
	EXPECT_TRUE(Contains(ValidateYaml(validator, "$type: SchemaTest.DefNameHolder\nA: { Value: x }\n"), "A.Value"));
	EXPECT_TRUE(Contains(
		ValidateYaml(validator, "$type: SchemaTest.DefNameHolder\nRef: { path: /Project/A.frt }\n"), "Ref.$asset"));
}

TEST(JsonSchemaWriterTest, TheDocumentTypeOfAnAssetTypeIsADocumentWhateverItsRole)
{
	FRT_SKIP_WITHOUT_EDITOR_DATA();
	FRT_TEST_MEMORY_POOL();
	test::CScopedTestTypes types(
		{ test::TypeDescOf<schematest::SOwnKind>(), test::TypeDescOf<schematest::SUnreached>() }, TestModule);
	ASSERT_TRUE(types.IsRegistered()) << FString(CTypeRegistry::Get().GetLastErrorText()).CStr();
	assets::SAssetTypeInfo info;
	info.Name = "SchemaTest.OwnKind";
	info.DocumentType = "SchemaTest.OwnKind";
	ASSERT_NE(assets::CAssetTypeRegistry::Get().Register(info), assets::EAssetTypeIndex::Invalid)
		<< assets::CAssetTypeRegistry::Get().GetLastErrorText().ToStdString();
	const CDataTree schema = ParseSchema(WriteSchema().View());
	const HDataNode names = schema.GetRoot().Find("properties.$type.enum");
	std::vector<FString> documents;
	for (uint32 i = 0u; i < names.GetCount(); ++i)
	{
		documents.push_back(FString(names.GetValue(i).GetText()));
	}
	EXPECT_NE(std::find(documents.begin(), documents.end(), "SchemaTest.OwnKind"), documents.end());
	EXPECT_EQ(std::find(documents.begin(), documents.end(), "SchemaTest.Unreached"), documents.end())
		<< "a struct nobody names";
	const CMiniValidator validator(schema);
	EXPECT_EQ(ValidateYaml(validator, "$type: SchemaTest.OwnKind\nValue: 1\n"), Paths({}));
	EXPECT_TRUE(Contains(ValidateYaml(validator, "$type: SchemaTest.OwnKind\nValue: x\n"), "Value"));
}

TEST(JsonSchemaWriterTest, ABuildWithoutEditorDataRefusesToWriteTheSchema)
{
#if FRT_WITH_EDITOR_DATA
	GTEST_SKIP() << "this build has editor data: the other tests check the schema it writes";
#else
	const FStringView modules[] = { "Core" };
	SJsonSchemaOptions options;
	options.Modules = modules;
	FString text("stale");
	SDiagnostic error;
	EXPECT_FALSE(WriteJsonSchema(CTypeRegistry::Get(), options, text, &error));
	EXPECT_TRUE(text.IsEmpty());
	EXPECT_EQ(error.Severity, ESeverity::Error);
	EXPECT_TRUE(error.Message.View().Contains("editor data")) << error.Message.CStr();
#endif
}
