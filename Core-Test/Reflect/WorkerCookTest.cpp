// Tree -> cooked on workers (design §7.1, §7.3; M6 decision 15; piece F6): WriteCookedFromTree takes the C++ defaults from
// CTypeRegistry::GetDefaultsTree, never from the lazy main-thread default instance, so every registered struct - Core's and
// the walker and document test types a CScopedTestTypes scope registers - cooks from eight threads at once to the bytes
// and imports the typed writer gives on the main thread for the same layers (ReadEffective onto a default instance, then
// cooked::WriteValue); the defaults tree holds every field, meta::Deprecated ones included; finalize refuses a type whose
// C++ default has no faithful text form in either variant (EditorOnly fields in Dev's); and a nested `$version` ([G7]) is
// skipped by the cook and left in the tree.
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdio>
#include <memory>
#include <new>
#include <optional>
#include <random>
#include <thread>
#include <utility>
#include <vector>

#include "TestCommon.h"
#include "Assets/BenchmarkBudget.h"
#include "Assets/Documents/DocumentTestTypes.h"
#include "WalkerTestTypes.h"

#include "Reflect/CookedWriter.h"
#include "Reflect/CustomOps.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::reflect;


namespace workercook
{
// A Deprecated field whose C++ default differs from its type's zero: a tree that left it out would cook 0.
struct SRetired
{
	int32 Kept = 1;
	int32 Old = 7;
	TStringMap<int32> OldMap { { FString("a"), 1 } };
};


// An enum value no entry names, as a C++ default: no document can say it, so finalize refuses the type.
enum class EGrade : uint8
{
	Common,
	Rare
};


struct SUnnamed
{
	EGrade Grade = static_cast<EGrade>(9);
};


// An engaged optional holding a null reference: written `~`, which reads as an empty optional, so the tree would cook
// "absent" where the instance cooks "present, null": refused too.
struct SEngagedNull
{
	std::optional<assets::TSoftAssetRef<walktest::STarget>> Maybe = assets::TSoftAssetRef<walktest::STarget> {};
};


// A string-map entry holding a null reference: written `Fire: ~`, a tombstone, so the tree would cook no entry.
struct SNullEntry
{
	TStringMap<assets::TSoftAssetRef<walktest::STarget>> Icons { { FString("Fire"), {} } };
};


// The same two shapes under EditorOnly fields: the Cook variant strips them, so only the Dev variant's comparison sees
// them, and a builder's Dev cook would write "absent" where the typed writer writes "present, null".
struct SEditorEngagedNull
{
	int32 Kept = 1;
	std::optional<assets::TSoftAssetRef<walktest::STarget>> Preview = assets::TSoftAssetRef<walktest::STarget> {};
};


struct SEditorNullEntry
{
	int32 Kept = 1;
	TStringMap<assets::TSoftAssetRef<walktest::STarget>> Previews { { FString("Fire"), {} } };
};
}


FRT_DECLARE_ENUM_REFLECTION(
	workercook::EGrade,
	FRT_ENUM_ENTRY(workercook::EGrade, Common),
	FRT_ENUM_ENTRY(workercook::EGrade, Rare));
FRT_DECLARE_TYPE(workercook::EGrade, "WorkerCook.Grade");
FRT_DECLARE_TYPE(workercook::SRetired, "WorkerCook.Retired");
FRT_DECLARE_TYPE(workercook::SUnnamed, "WorkerCook.Unnamed");
FRT_DECLARE_TYPE(workercook::SEngagedNull, "WorkerCook.EngagedNull");
FRT_DECLARE_TYPE(workercook::SNullEntry, "WorkerCook.NullEntry");
FRT_DECLARE_TYPE(workercook::SEditorEngagedNull, "WorkerCook.EditorEngagedNull");
FRT_DECLARE_TYPE(workercook::SEditorNullEntry, "WorkerCook.EditorNullEntry");

FRT_REFLECT_STRUCT(workercook::SRetired, meta::DataAsset)
	FRT_FIELD(Kept)
	FRT_FIELD(Old, meta::Deprecated)
	FRT_FIELD(OldMap, meta::Deprecated)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(workercook::SUnnamed, meta::DataAsset)
	FRT_FIELD(Grade)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(workercook::SEngagedNull, meta::DataAsset)
	FRT_FIELD(Maybe)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(workercook::SNullEntry, meta::DataAsset)
	FRT_FIELD(Icons)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(workercook::SEditorEngagedNull, meta::DataAsset)
	FRT_FIELD(Kept)
	FRT_FIELD(Preview, meta::EditorOnly)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(workercook::SEditorNullEntry, meta::DataAsset)
	FRT_FIELD(Kept)
	FRT_FIELD(Previews, meta::EditorOnly)
FRT_REFLECT_END()


namespace
{
struct SRecordedCook
{
	std::vector<uint8> Bytes;
	std::vector<std::pair<uint64, assets::EDepFlags>> Imports;
	bool bOk = false;

	[[nodiscard]] bool operator== (const SRecordedCook&) const = default;
};


struct SRecorder final : SCookSink
{
	std::vector<std::pair<uint64, assets::EDepFlags>>* Imports = nullptr;

	virtual uint32 ImportIndex (assets::SAssetId64 Target, assets::EDepFlags Flags) override
	{
		Imports->emplace_back(Target.Value, Flags);
		return static_cast<uint32>(Imports->size() - 1u);
	}
};


uint32 RecordTyped (void* User, assets::SAssetId64 Target, assets::EDepFlags Flags)
{
	auto& imports = *static_cast<std::vector<std::pair<uint64, assets::EDepFlags>>*>(User);
	imports.emplace_back(Target.Value, Flags);
	return static_cast<uint32>(imports.size() - 1u);
}


// One cook to repeat: a type, its layers, a variant, and what the main thread's typed writer gives for them.
struct SJob
{
	TypeId Type = InvalidTypeId;
	FString Name;
	std::vector<HDataNode> Layers;
	cooked::EVariant Variant = cooked::EVariant::Cook;
	SRecordedCook Expected;
};


SRecordedCook CookOnThisThread (const SJob& Job)
{
	SRecordedCook out;
	SRecorder sink;
	sink.Imports = &out.Imports;
	out.bOk = WriteCookedFromTree(Job.Type, Job.Layers, sink, out.Bytes, Job.Variant);
	return out;
}

// The main thread's answer: ReadEffective onto a default-constructed instance, then the typed writer.
SRecordedCook CookTyped (TypeId Type, std::span<const HDataNode> Layers, cooked::EVariant Variant)
{
	const STypeInfo& info = *CTypeRegistry::Get().Get(Type);
	const std::align_val_t alignment { info.Alignment == 0u ? 1u : info.Alignment };
	void* instance = ::operator new(info.Size == 0u ? 1u : info.Size, alignment);
	info.Desc->Construct(instance);
	SRecordedCook out;
	out.bOk = ReadEffective(Type, Layers, instance)
		&& cooked::WriteValue(
			CTypeRegistry::Get(), Type, instance, Variant, cooked::SReferenceSink { &out.Imports, &RecordTyped },
			out.Bytes);
	info.Desc->Destruct(instance);
	::operator delete(instance, alignment);
	return out;
}

CDataTree Parse (FStringView Text)
{
	CDataTree tree;
	SDiagnostic error;
	EXPECT_TRUE(ParseYaml(Text, tree, &error)) << error.Message.CStr();
	return tree;
}
}


TEST(WorkerCookTest, EveryRegisteredStructCooksFromEightThreadsAtOnceToTheBytesTheTypedWriterGivesOnTheMainThread)
{
	FRT_TEST_MEMORY_POOL();   // the walker and document types hold TArrays: their main-thread instances use the pool
	walktest::SWalkTypes walkTypes;
	namespace docs = test::documents;
	const test::CScopedTestTypes documentTypes {
		test::TypeDescOf<docs::SWeaponData>(), test::TypeDescOf<docs::SAmmoRow>(), test::TypeDescOf<docs::SLoadout>(),
		test::TypeDescOf<docs::SGearRow>(), test::TypeDescOf<docs::SKit>(), test::TypeDescOf<docs::SEntityBase>(),
		test::TypeDescOf<docs::SItemBase>(), test::TypeDescOf<docs::SBlade>(), test::TypeDescOf<docs::SScabbard>(),
		test::TypeDescOf<docs::SComponentThing>(), test::TypeDescOf<workercook::SRetired>()
	};
	ASSERT_TRUE(walkTypes.Types.IsRegistered() && documentTypes.IsRegistered());

	// Documents beyond `{}` and the full defaults tree, for the types whose cooks reach references, keyed arrays, string
	// maps, optionals, custom values and a Defaults layer.
	const FString loadoutText = FString::Format(
		"DisplayName: Mk2\nDamage: 0.1\nSmall: -128\nModes: [ Burst, Auto ]\nDamageType: Shock\nRecoil: {{ Pitch: 3 }}\n"
		"Sway: {{ Yaw: 7 }}\nAmmo: [ 7, -8 ]\nFireModes: {{ Burst: {{ Rate: 1200 }}, Single: ~ }}\nCounts: {{ b: 2, a: 1 }}\n"
		"Charge: 42\nMuzzle: {{ $asset: {0}, path: /Project/Data/Target.frt }}\nIcon: {{ $asset: {0}, path: /Project/Data/Target.frt }}\n"
		"AmmoRow: {{ $asset: {1}, row: Rifle556, path: /Project/Data/Ammo.frt }}\nTint: [ 0.5, 0.25, 1, 0.75 ]\nClipSize: 40\n"
		"Health: {{ Max: 120 }}\nParts: {{ $00000000000000a1: {{ Current: 1 }} }}\n",
		walktest::TargetGuid, walktest::TableGuid);
	const CDataTree loadout = Parse(loadoutText.View());
	const FString kitDefaultsText = walktest::KitDefaults();
	const CDataTree kitDefaults = Parse(kitDefaultsText.View());
	const CDataTree kitRow =
		Parse("Resist: { Ice: 5, Fire: ~ }\nModes: { Burst: { Rate: 1200 }, Auto: ~ }\nIcon: ~\nCharge: ~\n");
	const CDataTree retired = Parse("Kept: 2\n");
	const CDataTree empty = Parse("{}\n");

	std::vector<SJob> jobs;
	const auto add = [&jobs] (TypeId Type, FStringView Name, std::vector<HDataNode> Layers)
	{
		for (const cooked::EVariant variant : { cooked::EVariant::Dev, cooked::EVariant::Cook })
		{
			SJob& job = jobs.emplace_back();
			job.Type = Type;
			job.Name = FString(Name);
			job.Layers = Layers;
			job.Variant = variant;
			job.Expected = CookTyped(Type, job.Layers, variant);
			EXPECT_TRUE(job.Expected.bOk) << FString(Name).CStr();
		}
	};
	const CTypeRegistry& registry = CTypeRegistry::Get();
	uint32 structs = 0u;
	for (uint32 i = 0u; i < registry.GetCount(); ++i)
	{
		const STypeInfo& info = *registry.Get(static_cast<TypeId>(i));
		if (info.Kind != EKind::Struct || !info.bBound || !info.bFinalized || info.Desc == nullptr
			|| info.Desc->Construct == nullptr)
		{
			continue;
		}
		const HDataNode defaults = registry.GetDefaultsTree(info.Id);
		ASSERT_TRUE(defaults.IsMap()) << FString(info.Name).CStr()
			<< ": every finalized constructible struct has its defaults tree";
		++structs;
		add(info.Id, info.Name, { empty.GetRoot() });
		add(info.Id, info.Name, { defaults });
	}
	add(walkTypes.Loadout, "WalkTest.Loadout document", { loadout.GetRoot() });
	add(walkTypes.Kit, "WalkTest.Kit row over its Defaults", { kitDefaults.GetRoot(), kitRow.GetRoot() });
	add(test::CScopedTestTypes::Find<workercook::SRetired>(), "WorkerCook.Retired", { retired.GetRoot() });
	ASSERT_GE(structs, 20u) << "Core's structs and the scopes' test types";

	// The same cooks on the main thread first: the function itself gives the typed bytes.
	for (const SJob& job : jobs)
	{
		EXPECT_EQ(CookOnThisThread(job), job.Expected)
			<< job.Name.CStr() << (job.Variant == cooked::EVariant::Dev ? " dev" : " cook");
	}

	// Eight threads, each over every job in its own seeded order, 50 rounds (a fifth in Debug).
	constexpr uint32 ThreadCount = 8u;
	const uint32 rounds = assets::bench::FixtureSize(50u);
	const uint32 seed = std::random_device {}();
	std::vector<std::vector<FString>> mismatches(ThreadCount);
	{
		std::vector<std::thread> threads;
		for (uint32 t = 0u; t < ThreadCount; ++t)
		{
			threads.emplace_back([&jobs, &mismatches, rounds, seed, t]
			{
				std::mt19937 random(seed + t);
				std::vector<size_t> order(jobs.size());
				for (size_t i = 0u; i < order.size(); ++i)
				{
					order[i] = i;
				}
				for (uint32 round = 0u; round < rounds; ++round)
				{
					std::shuffle(order.begin(), order.end(), random);
					for (const size_t i : order)
					{
						if (!(CookOnThisThread(jobs[i]) == jobs[i].Expected))
						{
							mismatches[t].push_back(jobs[i].Name);
						}
					}
				}
			});
		}
		for (std::thread& thread : threads)
		{
			thread.join();
		}
	}
	for (uint32 t = 0u; t < ThreadCount; ++t)
	{
		EXPECT_TRUE(mismatches[t].empty())
			<< "seed " << seed << ", thread " << t << ": " << mismatches[t].size() << " cooks differ, the first "
			<< (mismatches[t].empty() ? "" : mismatches[t][0].CStr());
	}
	std::printf("[ worker-cook ] %zu jobs, %u threads x %u rounds, seed %u\n", jobs.size(), ThreadCount, rounds, seed);
}

TEST(WorkerCookTest, TheDefaultsTreeHoldsDeprecatedFieldsAndATypeWhoseDefaultHasNoTextFormIsRefused)
{
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types {
		test::TypeDescOf<workercook::SRetired>(), test::TypeDescOf<workercook::SUnnamed>()
	};
	ASSERT_TRUE(types.IsRegistered());
	const CTypeRegistry& registry = CTypeRegistry::Get();
	const FString unnamedError(registry.GetLastErrorText());

	// The Deprecated fields are in the defaults tree (a document never writes them, WriteTree leaves them out), so a document
	// that says nothing of them cooks their C++ defaults.
	const TypeId retired = test::CScopedTestTypes::Find<workercook::SRetired>();
	const HDataNode tree = registry.GetDefaultsTree(retired);
	EXPECT_EQ(tree.Find("Old").GetText(), "7");
	EXPECT_EQ(tree.Find("OldMap.a").GetText(), "1");
	CDataTree written;
	workercook::SRetired value;
	ASSERT_TRUE(WriteTree(retired, &value, nullptr, written));
	EXPECT_FALSE(written.Find("Old").IsValid()) << "writers still leave a Deprecated field out";

	// An enum default no entry names: refused at finalize, naming the field and the reason.
	const STypeInfo* unnamed = registry.Get(test::CScopedTestTypes::Find<workercook::SUnnamed>());
	ASSERT_NE(unnamed, nullptr);
	EXPECT_TRUE(unnamed->bRefused);
	EXPECT_TRUE(
		unnamedError.Contains("WorkerCook.Unnamed") && unnamedError.Contains("Grade")
		&& unnamedError.Contains("decision 15"))
		<< unnamedError.CStr();

	// A null reference as an engaged optional's value or a string-map entry: refused, the text form saying absent where the
	// instance says present; under an EditorOnly field too, which only the Dev variant writes, so the message names it.
	const std::pair<const STypeDesc*, bool> refusals[] = {
		{ test::TypeDescOf<workercook::SEngagedNull>(), false },
		{ test::TypeDescOf<workercook::SNullEntry>(), false },
		{ test::TypeDescOf<workercook::SEditorEngagedNull>(), true },
		{ test::TypeDescOf<workercook::SEditorNullEntry>(), true }
	};
	for (const auto& [desc, bDevOnly] : refusals)
	{
		const test::CScopedTestTypes scope { test::TypeDescOf<walktest::STarget>(), desc };
		ASSERT_TRUE(scope.IsRegistered());
		const STypeInfo* refused = registry.Get(registry.Find(desc->Name).Type);
		ASSERT_NE(refused, nullptr);
		EXPECT_TRUE(refused->bRefused) << FStringView(desc->Name).ToStdString();
		const FString error(registry.GetLastErrorText());
		EXPECT_TRUE(
			error.Contains(FString::Format("type '{}'", FStringView(desc->Name)))
			&& error.Contains("written ~, read as absent"))
			<< error.CStr();
		EXPECT_EQ(error.Contains("in the dev variant"), bDevOnly) << error.CStr();
	}
}

TEST(WorkerCookTest, ANestedVersionKeyIsSkippedByTheCookAndLeftInTheTree)
{
	// [G7]: nested `$version` keys stay legal; the readers skip them as they skip every `$`-key of a struct's map.
	FRT_TEST_MEMORY_POOL();
	walktest::SWalkTypes types;
	ASSERT_TRUE(types.Types.IsRegistered());
	const CDataTree versioned = Parse(
		"Recoil: { $version: 1, Pitch: 3 }\nHealth: { $version: 2, Max: 120 }\n"
		"FireModes: { Burst: { $version: 1, Rate: 1200 } }\n");
	const CDataTree plain = Parse("Recoil: { Pitch: 3 }\nHealth: { Max: 120 }\nFireModes: { Burst: { Rate: 1200 } }\n");
	for (const cooked::EVariant variant : { cooked::EVariant::Dev, cooked::EVariant::Cook })
	{
		SRecorder sink;
		std::vector<std::pair<uint64, assets::EDepFlags>> imports;
		sink.Imports = &imports;
		std::vector<uint8> fromVersioned;
		std::vector<uint8> fromPlain;
		SWalkReport report;
		const HDataNode versionedLayers[] = { versioned.GetRoot() };
		const HDataNode plainLayers[] = { plain.GetRoot() };
		ASSERT_TRUE(WriteCookedFromTree(types.Loadout, versionedLayers, sink, fromVersioned, variant, {}, &report));
		EXPECT_TRUE(report.Diagnostics.empty()) << report.Diagnostics[0].Message.CStr();
		ASSERT_TRUE(WriteCookedFromTree(types.Loadout, plainLayers, sink, fromPlain, variant));
		EXPECT_EQ(fromVersioned, fromPlain);
	}
	EXPECT_EQ(versioned.Find("Recoil.$version").GetText(), "1") << "the tree is the caller's, untouched";
	EXPECT_EQ(versioned.Find("FireModes.Burst.$version").GetText(), "1");
}
