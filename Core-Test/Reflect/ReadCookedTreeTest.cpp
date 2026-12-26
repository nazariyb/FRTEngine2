// reflect::ReadCookedTree (Reflect/TreeWalkers.h, Reflect/CookedTreeReader.cpp; AssetManager-Design §6.3.3; M7 decision 13,
// piece B7): WriteCookedFromTree's inverse. Invariants:
// - for every test type the scoped registries hold (every kind: integers of each width and sign, floats, doubles, bool,
//   enums, flags, strings, nested and Instanceable structs, arrays, keyed arrays, string maps of values and of structs,
//   optionals, every reference kind, a custom value, a recursive struct) and for frt.Material, tree -> cooked -> tree gives
//   the full tree of the effective value - what WriteDefaultValueTree writes of the document read as a typed value, with
//   references as `{ $asset, sub? }` / `{ $asset, row, id }` maps of the import table and no path hint - and reads every
//   byte; in the Cook variant EditorOnly fields are absent; the tree cooks back to the same bytes and the same imports;
// - the reader runs on any thread: 8 workers reading the same streams at once give the main thread's trees;
// - a malformed stream reads nothing (0, an empty tree): any truncation, an import index outside the table, a bool or an
//   enum value its kind refuses, a type the registry does not have;
// - references: a sub-asset by its native id, a row by its table's GUID with its RowId as an `id` pin (a renamed row's pin
//   included), a null reference null, and an import with a zero GUID (the asset itself) written as given, a row's too.
#include <gtest/gtest.h>

#include <atomic>
#include <map>
#include <new>
#include <thread>
#include <vector>

#include "TestCommon.h"
#include "Assets/Types/DataTypesTestTypes.h"
#include "Reflect/WalkerTestTypes.h"

#include "Assets/AssetId.h"
#include "Graphics/Render/MaterialData.h"
#include "Reflect/CanonicalEmitter.h"
#include "Reflect/CookedWriter.h"
#include "Reflect/DataTreeArchive.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;


namespace
{
// The GUIDs of a material's textures in the cases below.
constexpr const char* AlbedoGuid = "9d4f3b8e5a0c4b6dbecf0a9b8c7d6e54";
constexpr const char* NormalGuid = "ae5a4c9f6b1d4c7ecfd01bac9d8e7f65";

// The authored ids of a document's references (the `$asset` maps), by the 64-bit id tree -> cooked hands a sink: what the
// Material and DataAsset builders' import table does (data_build::CImportTable), without a build context.
void CollectAuthored (reflect::HDataNode Node, std::map<uint64, SAssetId>& Out, uint32 Depth = 0u)
{
	if (!Node.IsValid() || Depth > reflect::MaxWalkDepth)
	{
		return;
	}
	if (Node.IsMap() && Node.FindChild("$asset").IsValid())
	{
		SArchiveRef ref;
		if (reflect::ReadAssetRefNode(Node, ref) && !ref.IsNull())
		{
			const SAssetId authored = ref.IsRow() ? SAssetId { ref.Id.Guid, 0u } : ref.Id;
			Out.emplace(MakeAssetId64(authored).Value, authored);
		}
		return;
	}
	for (uint32 i = 0u; i < Node.GetCount(); ++i)
	{
		CollectAuthored(Node.GetValue(i), Out, Depth + 1u);
	}
}


// Tree -> cooked's sink: imports in first-use order, as authored.
struct SAuthoredSink final : reflect::SCookSink
{
	explicit SAuthoredSink (reflect::HDataNode Root) { CollectAuthored(Root, Authored); }

	virtual uint32 ImportIndex (SAssetId64 Target, EDepFlags /*Flags*/) override
	{
		const auto authored = Authored.find(Target.Value);
		if (authored == Authored.end())
		{
			ADD_FAILURE() << "a reference the document has no $asset map of";
			return reflect::cooked::NullImportIndex;
		}
		for (uint32 i = 0u; i < Imports.size(); ++i)
		{
			if (Imports[i] == authored->second)
			{
				return i;
			}
		}
		Imports.push_back(authored->second);
		return static_cast<uint32>(Imports.size() - 1u);
	}

	std::map<uint64, SAssetId> Authored;
	std::vector<SAssetId> Imports;
};


// Typed references as the reader writes them: an asset by its authored id without a path hint, a row by its table's GUID
// with the RowId as its pin (the key is not cooked).
class CCookedReferenceText final : public reflect::IReferenceText
{
public:
	explicit CCookedReferenceText (const std::map<uint64, SAssetId>& InAuthored)
		: Authored(InAuthored)
	{}

	virtual bool AssetToText (SAssetId64 Id, SArchiveRef& Out) const override
	{
		const auto authored = Authored.find(Id.Value);
		if (authored == Authored.end())
		{
			return false;
		}
		Out = SArchiveRef {};
		Out.Id = authored->second;
		return true;
	}

	virtual bool RowToText (const SRowKey& Row, SArchiveRef& Out) const override
	{
		const auto authored = Authored.find(Row.Table.Value);
		if (authored == Authored.end())
		{
			return false;
		}
		Out = SArchiveRef {};
		Out.Id = SAssetId { authored->second.Guid, Row.RowId };
		Out.Row = FString::Format("${:016x}", Row.RowId);
		return true;
	}

private:
	const std::map<uint64, SAssetId>& Authored;
};


// A default-constructed instance of a registered type, aligned (main thread: TLSF types need the test's pool).
class CInstance
{
public:
	explicit CInstance (reflect::TypeId Type)
		: Info(*reflect::CTypeRegistry::Get().Get(Type))
	{
		Memory = ::operator new(Info.Size, std::align_val_t { Info.Alignment });
		Info.Desc->Construct(Memory);
	}

	~CInstance ()
	{
		Info.Desc->Destruct(Memory);
		::operator delete(Memory, std::align_val_t { Info.Alignment });
	}

	CInstance (const CInstance&) = delete;
	CInstance& operator= (const CInstance&) = delete;

	[[nodiscard]] void* Get () const noexcept { return Memory; }

private:
	const reflect::STypeInfo& Info;
	void* Memory = nullptr;
};


FString TreeText (const reflect::CDataTree& Tree)
{
	FString text;
	reflect::SEmitPolicy policy;
	SDiagnostic error;
	if (Tree.IsEmpty() || !reflect::EmitCanonical(Tree, policy, text, &error))
	{
		return FString::Format("<{}>", Tree.IsEmpty() ? FStringView("empty") : error.Message.View());
	}
	return text;
}


struct SCase
{
	reflect::TypeId Type = reflect::InvalidTypeId;
	FString Document;
};


// One case cooked: the stream, the imports as authored, and the full tree of the effective value the reader must give
// (Dev variant: EditorOnly fields included).
struct SCooked
{
	std::vector<uint8> Bytes;
	std::vector<SAssetId> Imports;
	reflect::CDataTree Expected;
};


SCooked Cook (const SCase& Case, reflect::cooked::EVariant Variant)
{
	SCooked out;
	const reflect::CDataTree document = test::datatypes::ParseText(Case.Document.View());
	SAuthoredSink sink(document.GetRoot());
	const reflect::HDataNode layers[] = { document.GetRoot() };
	reflect::SWalkReport report;
	EXPECT_TRUE(reflect::WriteCookedFromTree(Case.Type, layers, sink, out.Bytes, Variant, {}, &report));
	EXPECT_FALSE(report.HasErrors());
	out.Imports = sink.Imports;

	CInstance value(Case.Type);
	EXPECT_TRUE(reflect::ReadEffective(Case.Type, layers, value.Get()));
	const CCookedReferenceText references(sink.Authored);
	reflect::SWalkOptions options;
	options.References = &references;
	reflect::SWalkReport written;
	EXPECT_TRUE(reflect::WriteDefaultValueTree(Case.Type, value.Get(), out.Expected, options, &written));
	EXPECT_FALSE(written.HasErrors());
	return out;
}

std::vector<SCase> MakeCases (const walktest::SWalkTypes& Walk, const test::datatypes::STypes& Types)
{
	using namespace test::datatypes;
	const reflect::TypeId material = reflect::CTypeRegistry::Get().Find("frt.Material").Type;
	std::vector<SCase> cases;
	cases.push_back({
		Walk.Loadout,
		FString::Format(
			"DisplayName: Kit\nDamage: 12.5\nPrecise: 0.125\nSmall: -7\nBig: 18446744073709551615\nbAuto: true\nDamageType: Shock\n"
			"Modes: [Burst, Auto]\nRecoil: {{ Pitch: 3 }}\nSway: {{ Yaw: 4 }}\nAmmo: [1, 2, 3]\n"
			"FireModes:\n  Single: {{ Rate: 300 }}\n  Auto: {{ Rate: 900, Burst: 3 }}\nCounts: {{ b: 2, a: 1 }}\nCharge: 9\n"
			"Muzzle: {{ $asset: {0}, path: /Project/Data/Target.frt }}\nIcon: {{ $asset: {1}, path: /Project/UI/Icon.frt }}\n"
			"AmmoRow: {{ $asset: {2}, row: Rifle556, path: /Project/Data/Ammo.frt }}\nTint: [0.5, 0.25, 1]\nMagazineSize: 40\n"
			"Notes: editor\nHealth: {{ Current: 50 }}\nParts: {{ Arm: {{ Max: 20 }}, Leg: {{ Current: 1e-3 }} }}\n",
			walktest::TargetGuid, walktest::IconGuid, walktest::TableGuid)
	});
	cases.push_back({ Walk.Loadout, FString() });
	cases.push_back({
		Walk.Kit,
		FString::Format(
			"Resist: {{ Ice: 5 }}\nModes:\n  Burst: {{ Rate: 700, Burst: 3 }}\nCharge: ~\nIcon: {{ $asset: {0} }}\n"
			"Icons: {{ Fire: {{ $asset: {1} }}, Ice: ~ }}\nGear: {{ Hard: {{ $asset: {1} }} }}\n",
			walktest::IconGuid, walktest::TargetGuid)
	});
	cases.push_back({
		Walk.TreeNode,
		FString(
			"Name: root\nTint: [1, 0, 0]\nChildren:\n  - { Name: a, Weight: 2 }\n  - { Name: b, Children: [ { Name: c, Weight: 0.5 } ] }\n")
	});
	cases.push_back({ Walk.Row, FString("Damage: 12\nPenetration: 0.5\nCaliber: '5.56'\n") });
	cases.push_back({ Walk.Target, FString("Value: -2147483648\n") });
	cases.push_back({
		Types.Weapon,
		FString::Format(
			"DisplayName: Rifle\nDamage: 42.5\nRecoil: {{ X: 0.25, Y: -1 }}\nStats: {{ Health: 80 }}\nModes:\n  Burst: {{ Rate: 900 }}\n"
			"  Auto: {{ Rate: 750 }}\nCounts: {{ Ammo: 30, Grenades: 2 }}\nCharge: 4\nMuzzle: {{ $asset: {0} }}\nIcon: {{ $asset: {0} }}\n"
			"Ammo: {{ $asset: {1}, row: Heavy }}\nSoftAmmo: {{ $asset: {1}, row: Light, id: $00000000000000ab }}\nNotes: do-not-ship\n",
			TargetGuid, TableGuid)
	});
	cases.push_back({
		Types.GearRow,
		FString::Format(
			"Name: Bolt\nCount: 3\nParts: [1, 2]\nTarget: {{ $asset: {0} }}\nSoft: {{ $asset: {0}, sub: mesh:Body }}\n"
			"Link: {{ $asset: {1}, row: Heavy }}\nSoftLink: ~\nCharge: 0\nNotes: editor\n",
			TargetGuid, TableGuid)
	});
	cases.push_back({
		Types.PodRow,
		FString("bRare: true\nDamage: -5\nWeight: 2.5\nGrade: Epic\nTier: 65535\nOffset: { X: 1, Y: -2 }\nBias: Low\n")
	});
	cases.push_back({ Types.Simple, FString("Text: \"Привіт 世界\"\nScale: -0.5\n") });
	cases.push_back({ Types.LabelRow, FString("Label: x\nOrder: -1\n") });
	cases.push_back({
		material,
		FString::Format(
			"albedo: {{ color: [0.5, 0.25, 1, 0.75], texture: {{ $asset: {0}, path: /Project/T/Rock.png }} }}\nmetallic: 1\n"
			"emissive: {{ intensity: 3 }}\nnormal: {{ texture: {{ $asset: {1}, sub: $00000000000000ff }}, scale: 0.5 }}\n"
			"metallicRoughnessTexture: ~\nalpha: {{ mode: mask, cutoff: 0.25 }}\ndoubleSided: true\nspecular: {{ ior: 1.33 }}\n",
			AlbedoGuid, NormalGuid)
	});
	cases.push_back({ material, FString() });
	return cases;
}
}


TEST(ReadCookedTreeTest, EveryTestTypeRoundTripsTreeToCookedToTreeAndCooksBackToTheSameBytes)
{
	FRT_TEST_MEMORY_POOL();
	walktest::SWalkTypes walk;
	test::datatypes::STypes types;
	ASSERT_TRUE(walk.Types.IsRegistered());
	ASSERT_TRUE(types.Scope.IsRegistered());
	const std::vector<SCase> cases = MakeCases(walk, types);
	for (const reflect::cooked::EVariant variant : { reflect::cooked::EVariant::Dev, reflect::cooked::EVariant::Cook })
	{
		for (const SCase& testCase : cases)
		{
			SCOPED_TRACE(FString::Format(
				"{} {}: {}", reflect::CTypeRegistry::Get().Get(testCase.Type)->Name,
				variant == reflect::cooked::EVariant::Dev ? "Dev" : "Cook", testCase.Document).CStr());
			const SCooked cooked = Cook(testCase, variant);
			reflect::CDataTree tree;
			const uint32 read = reflect::ReadCookedTree(testCase.Type, cooked.Bytes, cooked.Imports, tree, variant);
			ASSERT_EQ(read, cooked.Bytes.size()) << "every byte read";
			ASSERT_TRUE(tree.GetRoot().IsMap());
			if (variant == reflect::cooked::EVariant::Dev)
			{
				EXPECT_TRUE(reflect::IsSameContent(tree, cooked.Expected)) << "read:\n"
					<< TreeText(tree).CStr() << "expected:\n"
					<< TreeText(cooked.Expected).CStr();
			}
			else
			{
				// The Cook variant: the Dev tree without the EditorOnly fields, which the stream does not hold.
				for (const reflect::SFieldInfo& field : reflect::CTypeRegistry::Get().Get(testCase.Type)->Fields)
				{
					EXPECT_EQ(
						tree.GetRoot().FindChild(field.Name).IsValid(),
						!HasAnyFlags(field.Flags, reflect::EFieldFlags::EditorOnly))
						<< FString(field.Name).CStr();
				}
			}

			// Read back as data: cooked again, the same bytes and imports.
			SAuthoredSink again(tree.GetRoot());
			const reflect::HDataNode layers[] = { tree.GetRoot() };
			std::vector<uint8> bytes;
			reflect::SWalkReport report;
			EXPECT_TRUE(reflect::WriteCookedFromTree(testCase.Type, layers, again, bytes, variant, {}, &report));
			EXPECT_EQ(bytes, cooked.Bytes);
			EXPECT_EQ(again.Imports, cooked.Imports);
		}
	}
}

TEST(ReadCookedTreeTest, EightWorkersReadingTheSameStreamsAtOnceGetTheMainThreadsTrees)
{
	FRT_TEST_MEMORY_POOL();
	walktest::SWalkTypes walk;
	test::datatypes::STypes types;
	ASSERT_TRUE(walk.Types.IsRegistered());
	ASSERT_TRUE(types.Scope.IsRegistered());
	struct SStream
	{
		reflect::TypeId Type;
		SCooked Cooked;
		reflect::CDataTree MainThread;
	};
	std::vector<SStream> streams;
	for (const SCase& testCase : MakeCases(walk, types))
	{
		SStream& stream =
			streams.emplace_back(SStream { testCase.Type, Cook(testCase, reflect::cooked::EVariant::Cook), {} });
		ASSERT_EQ(
			reflect::ReadCookedTree(stream.Type, stream.Cooked.Bytes, stream.Cooked.Imports, stream.MainThread),
			stream.Cooked.Bytes.size());
	}
	constexpr uint32 Workers = 8u;
	constexpr uint32 Rounds = 40u;
	std::atomic<uint32> ready { 0u };
	std::atomic<uint32> reads { 0u };
	std::atomic<uint32> differing { 0u };
	std::vector<std::thread> threads;
	for (uint32 w = 0u; w < Workers; ++w)
	{
		threads.emplace_back([&]
		{
			ready.fetch_add(1u);
			while (ready.load() < Workers)
			{
				std::this_thread::yield();   // start together, so the reads overlap
			}
			for (uint32 round = 0u; round < Rounds; ++round)
			{
				for (const SStream& stream : streams)
				{
					reflect::CDataTree tree;
					const uint32 read =
						reflect::ReadCookedTree(stream.Type, stream.Cooked.Bytes, stream.Cooked.Imports, tree);
					reads.fetch_add(1u);
					if (read != stream.Cooked.Bytes.size() || !(tree == stream.MainThread))
					{
						differing.fetch_add(1u);
					}
				}
			}
		});
	}
	for (std::thread& thread : threads)
	{
		thread.join();
	}
	EXPECT_EQ(reads.load(), Workers * Rounds * static_cast<uint32>(streams.size()));
	EXPECT_EQ(differing.load(), 0u);
}

TEST(ReadCookedTreeTest, AMalformedStreamReadsNothing)
{
	FRT_TEST_MEMORY_POOL();
	walktest::SWalkTypes walk;
	test::datatypes::STypes types;
	const std::vector<SCase> cases = MakeCases(walk, types);
	const SCooked loadout = Cook(cases[0], reflect::cooked::EVariant::Dev);
	ASSERT_GT(loadout.Bytes.size(), 64u);
	for (size_t length = 0u; length < loadout.Bytes.size(); ++length)
	{
		reflect::CDataTree tree;
		EXPECT_EQ(
			reflect::ReadCookedTree(
				walk.Loadout, std::span<const uint8>(loadout.Bytes.data(), length), loadout.Imports, tree,
				reflect::cooked::EVariant::Dev),
			0u)
			<< length;
		EXPECT_TRUE(tree.IsEmpty()) << length;
	}

	reflect::CDataTree tree;
	ASSERT_EQ(loadout.Imports.size(), 3u);
	const std::vector<SAssetId> shortTable(loadout.Imports.begin(), loadout.Imports.begin() + 2);
	EXPECT_EQ(
		reflect::ReadCookedTree(walk.Loadout, loadout.Bytes, shortTable, tree, reflect::cooked::EVariant::Dev), 0u)
		<< "an import index outside the table";
	EXPECT_TRUE(tree.IsEmpty());

	// H6Test.PodRow: bRare (bool) at 0, Damage (i32) at 1, Weight (f32) at 5, Grade (u8 enum, 3 entries) at 9.
	const SCooked pod = Cook({ types.PodRow, FString("bRare: true\nGrade: Rare\n") }, reflect::cooked::EVariant::Cook);
	ASSERT_EQ(reflect::ReadCookedTree(types.PodRow, pod.Bytes, {}, tree), pod.Bytes.size());
	ASSERT_EQ(pod.Bytes[0], 1u);
	ASSERT_EQ(pod.Bytes[9], 1u);
	std::vector<uint8> badBool = pod.Bytes;
	badBool[0] = 2u;
	EXPECT_EQ(reflect::ReadCookedTree(types.PodRow, badBool, {}, tree), 0u) << "a bool is 0 or 1";
	std::vector<uint8> badEnum = pod.Bytes;
	badEnum[9] = 7u;
	EXPECT_EQ(reflect::ReadCookedTree(types.PodRow, badEnum, {}, tree), 0u) << "an enum value that names no entry";
	EXPECT_EQ(reflect::ReadCookedTree(reflect::InvalidTypeId, pod.Bytes, {}, tree), 0u) << "no type";
	EXPECT_TRUE(tree.IsEmpty());
}

TEST(ReadCookedTreeTest, ReferencesAreAssetMapsOfTheImportTableWithoutAPathHint)
{
	FRT_TEST_MEMORY_POOL();
	test::datatypes::STypes types;
	using test::datatypes::TableGuid;
	using test::datatypes::TargetGuid;
	const FString document = FString::Format(
		"Target: {{ $asset: {0}, path: /Project/Data/Target.frt }}\nSoft: {{ $asset: {0}, sub: mesh:Body }}\n"
		"Link: {{ $asset: {1}, row: Heavy }}\nSoftLink: {{ $asset: {1}, row: Light, id: $00000000000000ab }}\n",
		TargetGuid, TableGuid);
	const SCooked cooked = Cook({ types.GearRow, document }, reflect::cooked::EVariant::Cook);
	ASSERT_EQ(cooked.Imports.size(), 3u) << "the target, its sub-asset and the table";
	reflect::CDataTree tree;
	ASSERT_EQ(reflect::ReadCookedTree(types.GearRow, cooked.Bytes, cooked.Imports, tree), cooked.Bytes.size());
	const reflect::HDataNode root = tree.GetRoot();
	EXPECT_EQ(root.Find("Target.$asset").GetText(), FStringView(TargetGuid));
	EXPECT_FALSE(root.Find("Target.path").IsValid()) << "a path hint is not cooked";
	EXPECT_EQ(root.Find("Soft.sub").GetText(), FString::Format("${:016x}", MakeSubId("mesh:Body")))
		<< "a label is not cooked";
	EXPECT_EQ(root.Find("Link.$asset").GetText(), FStringView(TableGuid));
	EXPECT_EQ(root.Find("Link.id").GetText(), FString::Format("${:016x}", test::datatypes::RowIdOf("Heavy")));
	EXPECT_EQ(root.Find("SoftLink.id").GetText(), FStringView("$00000000000000ab")) << "a renamed row's pin";
	SArchiveRef link;
	ASSERT_TRUE(reflect::ReadAssetRefNode(root.FindChild("Link"), link));
	EXPECT_EQ(link.Id, (SAssetId { test::datatypes::MakeGuid(TableGuid), test::datatypes::RowIdOf("Heavy") }))
		<< "the pin gives the id back";

	const SCooked nulls = Cook({ types.GearRow, FString("Name: none\n") }, reflect::cooked::EVariant::Cook);
	ASSERT_EQ(reflect::ReadCookedTree(types.GearRow, nulls.Bytes, nulls.Imports, tree), nulls.Bytes.size());
	EXPECT_TRUE(tree.GetRoot().FindChild("Target").IsNull());
	EXPECT_TRUE(tree.GetRoot().FindChild("SoftLink").IsNull());

	// An import with a zero GUID names the asset that holds the stream (§11.3): written as given, for its reader to replace.
	std::vector<SAssetId> self = cooked.Imports;
	self[0] = SAssetId {};
	self[2] = SAssetId {};
	ASSERT_EQ(reflect::ReadCookedTree(types.GearRow, cooked.Bytes, self, tree), cooked.Bytes.size());
	EXPECT_EQ(tree.GetRoot().Find("Target.$asset").GetText(), FStringView("00000000000000000000000000000000"));
	EXPECT_EQ(tree.GetRoot().Find("Link.$asset").GetText(), FStringView("00000000000000000000000000000000"));
	EXPECT_EQ(tree.GetRoot().Find("Link.id").GetText(), FString::Format("${:016x}", test::datatypes::RowIdOf("Heavy")))
		<< "a row of the asset itself";
}
