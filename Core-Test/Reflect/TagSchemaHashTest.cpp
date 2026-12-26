// A record type's TagSchemaHash (design §5.2, §5.3; Assets/AssetTypes.h ComputeTagSchemaHash) decides whether its
// records are gathered again after a module reload or at a start over an older snapshot, so it covers everything
// GatherFromTree reads from the type's closure, not only the tag keys, defaults and versions: a field's serialized name
// (searchable or not), its former names, its gather-relevant flags (Required, Unique, Instanceable, Transient, ...), its
// key field, the shape of its type below the kind (an enum's entries, an array's element kind, a reference's target)
// and, with editor data, its meta::Range and meta::AllowedTypes, keyed by field name (with a byte saying whether the
// build has editor data). A type's stub keeps the hash its last Finalize gave it. From M6 (decision 9) the hash mixes no
// CodeStamp: another build of a module whose type declares functions leaves the hash as it was (the type table's
// per-configuration stamps follow the build instead, RegistryTypeTablesTest and RegistryCodeStampTest). Only relations are
// asserted (the hash changes, or does not), never a literal value. End to end, Core-TestGame's rules variant gives
// TestGame.Weapon's Damage a former name and a narrower range and nothing else: the reload gathers the rifle again, so a
// document that said `Dmg` reads it as Damage (the tag follows, LoadedThroughRedirect, no TYPE003) and, with editor
// data, the range problem appears. Core-TestGame exists in Debug and Development only: in Release that part skips.
#include <gtest/gtest.h>

#include <algorithm>
#include <iterator>
#include <optional>
#include <utility>
#include <vector>

#include "TestCommon.h"
#include "Reflect/ScopedTestTypes.h"
#include "TestGame/TestGame.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRef.h"
#include "Assets/AssetTypes.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/TypeRegistry.h"

#if !FRT_MONOLITHIC
#include <filesystem>

#include "Assets/Registry/RegistryTestFixture.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Assets/Vcs/GitTestUtils.h"

#include "Assets/AssetRegistry.h"
#include "Assets/Registry/RegistryView.h"
#include "Diagnostics/Diagnostics.h"
#include "Engine/Engine.h"
#include "Engine/GameModule.h"
#include "Jobs/WorkerPool.h"
#include "Platform/FileSystem.h"
#endif

using namespace frt;


namespace tshtest
{
// Five builds of one data asset type with the same tag keys (Count), defaults and versions; Note is not searchable.
struct SItem
{
	int32 Count = 1;
	FString Note;
};


struct SItemRenamedNote
{
	int32 Count = 1;
	FString Note;
};


struct SItemFormerNote
{
	int32 Count = 1;
	FString Note;
};


struct SItemRequiredNote
{
	int32 Count = 1;
	FString Note;
};


struct SItemRangedCount
{
	int32 Count = 1;
	FString Note;
};


// Two builds of a row type: the RuntimeIndex moved from one field to the other.
struct SRowByCount
{
	int32 Count = 1;
	int32 Weight = 1;
};


struct SRowByWeight
{
	int32 Count = 1;
	int32 Weight = 1;
};
}


FRT_DECLARE_TYPE(tshtest::SItem, "TagSchemaTest.Item");
FRT_DECLARE_TYPE(tshtest::SItemRenamedNote, "TagSchemaTest.Item");
FRT_DECLARE_TYPE(tshtest::SItemFormerNote, "TagSchemaTest.Item");
FRT_DECLARE_TYPE(tshtest::SItemRequiredNote, "TagSchemaTest.Item");
FRT_DECLARE_TYPE(tshtest::SItemRangedCount, "TagSchemaTest.Item");
FRT_DECLARE_TYPE(tshtest::SRowByCount, "TagSchemaTest.Row");
FRT_DECLARE_TYPE(tshtest::SRowByWeight, "TagSchemaTest.Row");

FRT_REFLECT_STRUCT(tshtest::SItem, meta::DataAsset)
	FRT_FIELD(Count)
	FRT_FIELD(Note, meta::NotSearchable)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(tshtest::SRowByCount, meta::TableRow)
	FRT_FIELD(Count, meta::RuntimeIndex)
	FRT_FIELD(Weight)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(tshtest::SRowByWeight, meta::TableRow)
	FRT_FIELD(Count)
	FRT_FIELD(Weight, meta::RuntimeIndex)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(tshtest::SItemRenamedNote, meta::DataAsset)
	FRT_FIELD(Count)
	FRT_FIELD(Note, meta::NotSearchable, meta::Name("Remark"))
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(tshtest::SItemFormerNote, meta::DataAsset)
	FRT_FIELD(Count)
	FRT_FIELD(Note, meta::NotSearchable, meta::FormerNames("Memo"))
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(tshtest::SItemRequiredNote, meta::DataAsset)
	FRT_FIELD(Count)
	FRT_FIELD(Note, meta::NotSearchable, meta::Required)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(tshtest::SItemRangedCount, meta::DataAsset)
	FRT_FIELD(Count, meta::Range(0.0, 5.0))
	FRT_FIELD(Note, meta::NotSearchable)
FRT_REFLECT_END()


// The shape of a field's type below its kind, each pair with the same keys (Count) and defaults: an untagged enum
// field's entries (DATA004), an array's element kind (the value shapes the walk accepts), a reference's target
// (REF003). And a leading FRT_TRANSIENT member in front of a ranged field, which must change nothing.
namespace tshtest
{
enum class EGradeFull : uint8
{
	Low,
	High
};

enum class EGradeFewer : uint8
{
	Low
};


struct SGradedFull
{
	int32 Count = 1;
	EGradeFull Grade = EGradeFull::Low;
};


struct SGradedFewer
{
	int32 Count = 1;
	EGradeFewer Grade = EGradeFewer::Low;
};


struct SListInts
{
	int32 Count = 1;
	TArray<int32> Values;
};


struct SListFloats
{
	int32 Count = 1;
	TArray<float> Values;
};


struct STargetA
{
	int32 Value = 0;
};


struct STargetB
{
	int32 Value = 0;
};


struct SLinkA
{
	int32 Count = 1;
	assets::TAssetRef<STargetA> Link;
};


struct SLinkB
{
	int32 Count = 1;
	assets::TAssetRef<STargetB> Link;
};


struct STargetARenamed
{
	int32 Value = 0;
};


struct SLinkRenamed
{
	int32 Count = 1;
	assets::TAssetRef<STargetARenamed> Link;
};


struct SItemRangedTransient
{
	int32 Cache = 0;
	int32 Count = 1;
	FString Note;
};
}


FRT_DECLARE_ENUM_REFLECTION(
	tshtest::EGradeFull,
	FRT_ENUM_ENTRY(tshtest::EGradeFull, Low),
	FRT_ENUM_ENTRY(tshtest::EGradeFull, High));
FRT_DECLARE_TYPE(tshtest::EGradeFull, "TagSchemaTest.Grade");
FRT_DECLARE_ENUM_REFLECTION(tshtest::EGradeFewer, FRT_ENUM_ENTRY(tshtest::EGradeFewer, Low));
FRT_DECLARE_TYPE(tshtest::EGradeFewer, "TagSchemaTest.Grade");
FRT_DECLARE_TYPE(tshtest::SGradedFull, "TagSchemaTest.Graded");
FRT_DECLARE_TYPE(tshtest::SGradedFewer, "TagSchemaTest.Graded");
FRT_DECLARE_TYPE(tshtest::SListInts, "TagSchemaTest.List");
FRT_DECLARE_TYPE(tshtest::SListFloats, "TagSchemaTest.List");
FRT_DECLARE_TYPE(tshtest::STargetA, "TagSchemaTest.TargetA");
FRT_DECLARE_TYPE(tshtest::STargetB, "TagSchemaTest.TargetB");
FRT_DECLARE_TYPE(tshtest::SLinkA, "TagSchemaTest.Link");
FRT_DECLARE_TYPE(tshtest::SLinkB, "TagSchemaTest.Link");
FRT_DECLARE_TYPE(tshtest::STargetARenamed, "TagSchemaTest.TargetRenamed");
FRT_DECLARE_TYPE(tshtest::SLinkRenamed, "TagSchemaTest.Link");
FRT_DECLARE_TYPE(tshtest::SItemRangedTransient, "TagSchemaTest.Item");

FRT_REFLECT_STRUCT(tshtest::SGradedFull, meta::DataAsset)
	FRT_FIELD(Count)
	FRT_FIELD(Grade, meta::NotSearchable)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(tshtest::SGradedFewer, meta::DataAsset)
	FRT_FIELD(Count)
	FRT_FIELD(Grade, meta::NotSearchable)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(tshtest::SListInts, meta::DataAsset)
	FRT_FIELD(Count)
	FRT_FIELD(Values, meta::NotSearchable)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(tshtest::SListFloats, meta::DataAsset)
	FRT_FIELD(Count)
	FRT_FIELD(Values, meta::NotSearchable)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(tshtest::STargetA, meta::DataAsset)
	FRT_FIELD(Value)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(tshtest::STargetB, meta::DataAsset)
	FRT_FIELD(Value)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(tshtest::SLinkA, meta::DataAsset)
	FRT_FIELD(Count)
	FRT_FIELD(Link, meta::NotSearchable)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(tshtest::SLinkB, meta::DataAsset)
	FRT_FIELD(Count)
	FRT_FIELD(Link, meta::NotSearchable)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(tshtest::STargetARenamed, meta::DataAsset, meta::FormerTypeNames("TagSchemaTest.TargetA"))
	FRT_FIELD(Value)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(tshtest::SLinkRenamed, meta::DataAsset)
	FRT_FIELD(Count)
	FRT_FIELD(Link, meta::NotSearchable)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(tshtest::SItemRangedTransient, meta::DataAsset)
	FRT_TRANSIENT(Cache)
	FRT_FIELD(Count, meta::Range(0.0, 5.0))
	FRT_FIELD(Note, meta::NotSearchable)
FRT_REFLECT_END()


// A type whose code closure declares a function (a computed tag), for the module build: decision 9 keeps it out of the hash.
namespace tshtest
{
struct SScored
{
	int32 Count = 1;
};


int64 ComputeDoubled (const SScored& Scored)
{
	return static_cast<int64>(Scored.Count) * 2;
}
}


FRT_DECLARE_TYPE(tshtest::SScored, "TagSchemaTest.Scored");
FRT_REFLECT_STRUCT(tshtest::SScored, meta::DataAsset, meta::ComputedTag<&tshtest::ComputeDoubled>("Doubled"))
	FRT_FIELD(Count)
FRT_REFLECT_END()


namespace
{
struct SBuild
{
	uint64 Hash = 0u;
	uint64 StubHash = 0u;
	size_t KeyCount = 0u;
	reflect::TypeId Type = reflect::InvalidTypeId;
};


// One build of a type registered alone (with the types it references by name, TOthers): its TagSchemaHash while bound
// and after its release (the stub's).
template <typename T, typename... TOthers>
SBuild HashOf ()
{
	SBuild build;
	{
		test::CScopedTestTypes types { test::TypeDescOf<T>(), test::TypeDescOf<TOthers>()... };
		EXPECT_TRUE(types.IsRegistered()) << FString(reflect::CTypeRegistry::Get().GetLastErrorText()).CStr();
		build.Type = test::CScopedTestTypes::Find<T>();
		build.Hash = assets::ComputeTagSchemaHash(build.Type);
		build.KeyCount = assets::GetTagKeys(build.Type).size();
	}
	build.StubHash = assets::ComputeTagSchemaHash(build.Type);
	return build;
}
}


TEST(TagSchemaHashTest, WhatGatheringReadsBesidesTheTagKeysChangesTheHash)
{
	FRT_TEST_MEMORY_POOL();
	const SBuild item = HashOf<tshtest::SItem>();
	ASSERT_NE(item.Hash, 0u);
	EXPECT_EQ(item.KeyCount, 1u) << "Count alone: Note is not searchable";
	EXPECT_EQ(item.StubHash, item.Hash) << "a released type's stub keeps its hash";
	EXPECT_EQ(HashOf<tshtest::SItem>().Hash, item.Hash) << "the same build again";

	// The same keys, defaults and versions each time; only what else gathering reads differs.
	const SBuild renamed = HashOf<tshtest::SItemRenamedNote>();
	const SBuild former = HashOf<tshtest::SItemFormerNote>();
	const SBuild required = HashOf<tshtest::SItemRequiredNote>();
	const SBuild ranged = HashOf<tshtest::SItemRangedCount>();
	for (const SBuild* build : { &renamed, &former, &required, &ranged })
	{
		EXPECT_EQ(build->Type, item.Type) << "the same name rebinds the same TypeId";
		EXPECT_EQ(build->KeyCount, item.KeyCount);
		EXPECT_EQ(build->StubHash, build->Hash);
	}
	EXPECT_NE(renamed.Hash, item.Hash) << "a non-searchable field renamed (TYPE003 reads the names)";
	EXPECT_NE(former.Hash, item.Hash) << "a former name added (FindFieldNode, LoadedThroughRedirect)";
	EXPECT_NE(required.Hash, item.Hash) << "meta::Required added (DATA001)";
#if FRT_WITH_EDITOR_DATA
	EXPECT_NE(ranged.Hash, item.Hash) << "meta::Range added (DATA002, editor data)";
	EXPECT_EQ(ranged.StubHash, ranged.Hash) << "the stub keeps the editor rules it was gathered with";
#else
	EXPECT_EQ(ranged.Hash, item.Hash) << "no editor data: Range is not compiled in, and gathering never checks it";
#endif
	EXPECT_EQ(HashOf<tshtest::SItemRangedTransient>().Hash, ranged.Hash)
		<< "a leading FRT_TRANSIENT member is layout only: the range is keyed by its field's name, not its index";
}

TEST(TagSchemaHashTest, ARuntimeIndexMovedToAnotherFieldChangesTheHash)
{
	// Gathering does not read the flag, but the cooked table does: the type counts as changed at a module reload, so its loaded
	// tables are built again rather than served with the old index.
	FRT_TEST_MEMORY_POOL();
	const SBuild byCount = HashOf<tshtest::SRowByCount>();
	const SBuild byWeight = HashOf<tshtest::SRowByWeight>();
	EXPECT_EQ(byWeight.Type, byCount.Type);
	EXPECT_NE(byWeight.Hash, byCount.Hash);
	EXPECT_EQ(byWeight.StubHash, byWeight.Hash);
}

TEST(TagSchemaHashTest, TheShapeOfAFieldsTypeBelowItsKindChangesTheHash)
{
	FRT_TEST_MEMORY_POOL();
	const std::pair<SBuild, SBuild> pairs[] = {
		{ HashOf<tshtest::SGradedFull>(), HashOf<tshtest::SGradedFewer>() },
		{ HashOf<tshtest::SListInts>(), HashOf<tshtest::SListFloats>() },
		{
			HashOf<tshtest::SLinkA, tshtest::STargetA, tshtest::STargetB>(),
			HashOf<tshtest::SLinkB, tshtest::STargetA, tshtest::STargetB>()
		},
	};
	const char* const what[] = {
		"an untagged enum field's enum lost an entry (DATA004 checks the names)",
		"an array's element kind changed (the walk accepts other values)",
		"a reference's target type changed (REF003 checks it)",
	};
	for (size_t i = 0u; i < std::size(pairs); ++i)
	{
		const SBuild& before = pairs[i].first;
		const SBuild& after = pairs[i].second;
		EXPECT_EQ(after.Type, before.Type);
		EXPECT_EQ(before.KeyCount, 1u) << "Count alone: " << what[i];
		EXPECT_EQ(after.KeyCount, before.KeyCount) << what[i];
		EXPECT_EQ(after.StubHash, after.Hash) << what[i];
		EXPECT_NE(after.Hash, before.Hash) << what[i];
	}
	EXPECT_EQ(HashOf<tshtest::SGradedFull>().Hash, pairs[0].first.Hash) << "the same build again";
	// The reference's target renamed through FormerTypeNames is no retarget: the edges' expected type resolves through
	// the redirect, so nothing is gathered again.
	EXPECT_EQ((HashOf<tshtest::SLinkRenamed, tshtest::STargetARenamed>().Hash), pairs[2].first.Hash);
}

TEST(TagSchemaHashTest, AnotherBuildOfTheModuleChangesTheStampOfATypeWithFunctionsAndNoHash)
{
	// Two builds of one module (decision 9): the schema record's CodeStamp follows the build for the type whose closure
	// declares a function and stays zero for the type without one; the TagSchemaHash of neither follows the build, so a
	// rebuilt module re-gathers only through the type table's stamp of the running configuration.
	FRT_TEST_MEMORY_POOL();
	struct SModuleBuild
	{
		uint64 ScoredHash = 0u;
		hash::SContentHash ScoredStamp;
		uint64 ItemHash = 0u;
		hash::SContentHash ItemStamp;
	};
	const auto build = [] (uint8 Seed)
	{
		platform::SCodeStamp stamp;
		for (uint32 i = 0u; i < sizeof(stamp.Bytes); ++i)
		{
			stamp.Bytes[i] = static_cast<uint8>(Seed * 7u + i);
		}
		const test::CScopedTestTypes types {
			{ test::TypeDescOf<tshtest::SScored>(), test::TypeDescOf<tshtest::SItem>() },
			"Core-Test.TagSchemaModule",
			stamp
		};
		EXPECT_TRUE(types.IsRegistered()) << FString(reflect::CTypeRegistry::Get().GetLastErrorText()).CStr();
		const reflect::TypeId scored = test::CScopedTestTypes::Find<tshtest::SScored>();
		const reflect::TypeId item = test::CScopedTestTypes::Find<tshtest::SItem>();
		SModuleBuild out;
		out.ScoredHash = assets::ComputeTagSchemaHash(scored);
		out.ScoredStamp = reflect::CTypeRegistry::Get().Get(scored)->Schema.CodeStamp;
		out.ItemHash = assets::ComputeTagSchemaHash(item);
		out.ItemStamp = reflect::CTypeRegistry::Get().Get(item)->Schema.CodeStamp;
		return out;
	};
	const SModuleBuild first = build(1u);
	const SModuleBuild second = build(2u);
	ASSERT_NE(first.ScoredHash, 0u);
	EXPECT_TRUE(first.ScoredStamp.IsValid()) << "a type with a computed tag records its module's build";
	EXPECT_NE(first.ScoredStamp, second.ScoredStamp) << "... and follows it";
	EXPECT_EQ(first.ScoredHash, second.ScoredHash) << "no CodeStamp in the TagSchemaHash (frt.TagSchema.v7)";
	EXPECT_FALSE(first.ItemStamp.IsValid()) << "a type without functions has no stamp";
	EXPECT_EQ(first.ItemHash, second.ItemHash);
	EXPECT_EQ(first.ItemHash, HashOf<tshtest::SItem>().Hash)
		<< "nor does the module's name or stamp reach a plain type's hash";
	EXPECT_NE(first.ScoredHash, first.ItemHash);
}

#if !FRT_MONOLITHIC
using namespace frt::assets;
using namespace frt::assets::registry_test;
using namespace frt::test_game;


namespace
{

constexpr FStringLiteral RiflePath = "/Project/Weapons/Rifle.frt";


struct SRulesGame
{
	SRulesGame ()
		: Environment("FRT_TEST_GAME_VARIANT", "base")
		, Pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u })
		, Module(&Pool)
	{
		Module.SetQuiet(true);
	}

	::testing::AssertionResult Load (FStringView Variant)
	{
		platform::SetEnvironmentValue("FRT_TEST_GAME_VARIANT", Variant);
		if (!Module.Load(ModuleName, GetTestBinariesDir()))
		{
			return ::testing::AssertionFailure() << Module.GetLoadError().CStr();
		}
		if (Module.GetRefusedTypeCount() != 0u)
		{
			return ::testing::AssertionFailure() << FString(reflect::CTypeRegistry::Get().GetLastErrorText()).CStr();
		}
		return ::testing::AssertionSuccess();
	}

	test::CScopedEnvironment Environment;
	jobs::CWorkerPool Pool;
	const CCoreModuleReleaseListener Core;
	CGameModule Module;
};


std::optional<int64> GetIntTag (const CRegistryView& View, FStringView Path, FStringView Key)
{
	const SRecordId record = FindRecord(View, Path);
	STagValue value;
	return record.IsValid() && View.GetTag(record, Key, value) ? std::optional<int64>(value.AsInt64()) : std::nullopt;
}

uint32 Count (const CRegistryView& View, FStringView Query)
{
	std::vector<SRecordId> records;
	SDiagnostic error;
	const std::optional<uint32> count = View.RunText(Query, records, &error);
	EXPECT_TRUE(count.has_value()) << Query.ToStdString() << ": " << error.Message.CStr();
	return count.value_or(0u);
}

// The codes of the problems the registry holds for Subject.
std::vector<uint32> ProblemCodes (const CRegistryView& View, FStringView Subject)
{
	std::vector<uint32> codes;
	View.ForEachProblem([&] (FStringView ProblemSubject, EProblemSource, const SDiagnostic& Problem)
	{
		if (ProblemSubject == Subject)
		{
			codes.push_back(Problem.Code);
		}
	});
	return codes;
}

bool Has (const std::vector<uint32>& Codes, uint32 Code)
{
	return std::find(Codes.begin(), Codes.end(), Code) != Codes.end();
}
}


TEST(TagSchemaHashTest, AReloadThatAddsAFormerNameAndARangeGathersTheDocumentAgain)
{
	std::error_code ec;
	const std::filesystem::path file = GetModuleFile(GetTestBinariesDir(), ModuleName);
	ASSERT_TRUE(std::filesystem::is_regular_file(file, ec))
		<< FString::FromPath(file).CStr() << " is not built: build Core-TestGame (it builds with Core-Test)";
	const test::rules::CRulesTree tree("Схема тегів");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	tree.WriteProjectContent("Weapons/Rifle.frt", "$type: TestGame.Weapon\n$version: 2\nDmg: 12\n");
	SRulesGame game;
	ASSERT_TRUE(game.Load("base"));
	const reflect::TypeId weapon = reflect::CTypeRegistry::Get().Find(WeaponTypeName).Type;
	const uint64 baseHash = ComputeTagSchemaHash(weapon);
	SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
	desc.Pool = &game.Pool;
	CAssetRegistry registry(std::move(desc));
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	ASSERT_TRUE(test::WaitUntil([&]
	{
		game.Pool.PumpCompletions();
		registry.Pump();
		return registry.IsIdle();
	}, std::chrono::seconds(60)));
	// Base: Dmg is no field of the weapon (TYPE003), Damage keeps its default.
	EXPECT_EQ(GetIntTag(registry.Live(), RiflePath, "Damage"), 10);
	EXPECT_TRUE(Has(ProblemCodes(registry.Live(), RiflePath), Type003));
	EXPECT_EQ(Count(registry.Live(), "is:redirected"), 0u);
	const uint64 analyzed = registry.GetCounters().Analyzed;

	// Rules: the same keys, defaults and schema record; Damage reads Dmg now, and may not exceed 11.
	ASSERT_TRUE(game.Load("rules"));
	ASSERT_TRUE(test::WaitUntil([&]
	{
		game.Pool.PumpCompletions();
		registry.Pump();
		return registry.IsIdle();
	}, std::chrono::seconds(60)));
	EXPECT_EQ(reflect::CTypeRegistry::Get().Find(WeaponTypeName).Type, weapon);
	EXPECT_NE(ComputeTagSchemaHash(weapon), baseHash);
	EXPECT_EQ(registry.GetCounters().Analyzed - analyzed, 1u) << "the rifle gathered again";
	EXPECT_EQ(GetIntTag(registry.Live(), RiflePath, "Damage"), 12);
	EXPECT_EQ(Count(registry.Live(), "is:redirected"), 1u) << "read through a FormerName";
	const std::vector<uint32> codes = ProblemCodes(registry.Live(), RiflePath);
	EXPECT_FALSE(Has(codes, Type003));
#if FRT_WITH_EDITOR_DATA
	EXPECT_TRUE(Has(codes, Data002)) << "12 is outside meta::Range(0, 11)";
#endif

	registry.ShutDown();
}
#else
TEST(TagSchemaHashTest, AReloadThatAddsAFormerNameAndARangeGathersTheDocumentAgain)
{
	GTEST_SKIP() << "Core-TestGame is a game DLL; the monolithic Release loads none";
}
#endif
