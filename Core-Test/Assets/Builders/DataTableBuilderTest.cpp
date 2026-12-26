// The DataTable builder and frt.DataTable's loader (Assets/Pipeline/Builders/DataTableBuilder.h, Assets/Types/
// DataTableType.h, DataTable.h; AssetManager-Design §7.1, §8.13, §11.3; M6 decisions 15, 22, 23; piece H6). Invariants: a
// POD row type's table is §11.3's payload with the rows in their in-memory layout, padding zero, byte for byte, and loads
// in place - the rows point into the decoded block, no copy; `Defaults:` applies under every row; rows are in key order
// with the (RowId, Index) array sorted, a `$id` pin kept and found by key through the pinned-alias array, and a row the
// file's meta renames (SubAssets.Renamed, asked of the context: a recorded input) keeping its old label's id as a pin; a bad
// key, a case-only twin and an id collision each fail the build with ROW001, and so do a CSV's repeated key, keyless row and
// case-only twin, which its Translate step reports; a CSV's table is built from that step's value alone, and fails without
// it or over bytes that are no tree; FindAll over every RuntimeIndex field kind equals a linear scan, and finds a row whose
// field a `~` tombstone left at its C++ default by that default; a CSV table and an equal `.frt` table build byte-identical
// Header chunks; non-POD rows that no worker may construct finalize across several calls with Continue (deterministic
// steps), their references canonical through the context; a worker-constructible row type is built in Decode; Decode hands every table over as SDecodeOutput's
// WorkerPayload inside Blocks[0], its blocks payloads of the slot's load set, and a discarded output passed to Unload
// destroys the rows its worker built and frees every block; a row naming an import outside the table is LOAD004; a
// nested `$version` inside a row's struct value builds and is skipped ([G7]); the builder is facet None and a Core
// builder with its BuilderVersions.inl row. A key finds the same row in a loaded table and in the registry, a renamed row by
// its former key too.
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

#include "TestCommon.h"
#include "Assets/BenchmarkBudget.h"
#include "Assets/Registry/RegistryTestFixture.h"
#include "Assets/Types/DataTypeDriver.h"
#include "Assets/Types/DataTypesTestTypes.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/BuilderGuard.h"
#include "Assets/KeyWriter.h"
#include "Assets/Pipeline/BuilderRegistry.h"
#include "Assets/Pipeline/Builders/DataTableBuilder.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Assets/Types/CookedContainer.h"
#include "Assets/Types/DataTable.h"
#include "Assets/Types/DataTableType.h"
#include "BuildConfig.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::datatypes;


namespace
{
constexpr FStringLiteral TablePath = "/Project/Data/Ammo.frt";

// A table built over Context and loaded through frt.DataTable's type by Driver; the chunk bytes in OutHeader.
SDriveResult BuildAndLoad (
	CTypeDriver& Driver,
	CFakeBuildContext& Context,
	reflect::TypeId RowType,
	std::vector<uint8>* OutHeader = nullptr,
	const SResolvedSettings& Settings = {},
	uint64 SubId = 0u)
{
	const std::optional<std::vector<uint8>> header = BuildHeader(GetDataTableBuilder(), Context, Settings);
	EXPECT_TRUE(header.has_value()) << Context.Describe().CStr();
	if (!header.has_value())
	{
		return SDriveResult {};
	}
	if (OutHeader != nullptr)
	{
		*OutHeader = *header;
	}
	const std::vector<std::vector<uint8>> chunks { *header };
	return Driver.Load(
		GetDataTableType(), chunks, SAssetId { Context.Asset.Id.Guid, SubId }, EAssetTypeIndex::DataTable,
		reflect::core_types::Get().DataTable, RowType);
}

CFakeBuildContext MakeTable (FStringView Text, reflect::TypeId RowType)
{
	return CFakeBuildContext(Text, TablePath, MakeGuid(TableGuid), reflect::core_types::Get().DataTable, RowType);
}

// DataTable.Csv's settings for a CSV of RowType (the schema the rules engine resolves into, every field present).
SResolvedSettings MakeCsvSettings (FStringView RowType)
{
	SResolvedSettings settings;
	const SImporterDesc* const importer = FindImporter("DataTable.Csv");
	settings.Table = importer != nullptr ? importer->GetSettings() : nullptr;
	if (settings.Table == nullptr)
	{
		return settings;
	}
	for (uint16 i = 0u; i < settings.Table->Fields.size(); ++i)
	{
		const FStringView name = settings.Table->Fields[i].Name;
		settings.Values.push_back(
			SSettingValue { i, name == FStringView("RowType") ? FString(RowType) : settings.Table->Fields[i].Default });
	}
	return settings;
}

// Runs DataTable.Csv's Translate over Context's source, as the CSV's Translate step does, and hands its value to the builder,
// which then has no source to read.
EBuildResult TranslateCsv (CFakeBuildContext& Context, const SResolvedSettings& Settings)
{
	const IAssetImporter* const importer = FindImporterImplementation(*FindImporter("DataTable.Csv"));
	if (importer == nullptr)
	{
		return EBuildResult::Failed;
	}
	SBuildOutputs outputs;
	const EBuildResult result = importer->Translate(Context, Settings, outputs);
	Context.Intermediates.emplace();
	for (const SBuildOutputValue& value : outputs.Values)
	{
		Context.Intermediates->emplace_back(FString(value.Name), value.Bytes);
	}
	Context.Source.clear();
	Context.SourceReads = 0u;
	Context.TypesAsked.clear();
	return result;
}

const FStringView PodTable =
	"$type: frt.DataTable\n"
	"$rowType: H6Test.PodRow\n"
	"Defaults: { Tier: 2 }\n"
	"Rows:\n"
	"  Light: ~\n"
	"  Heavy: { bRare: true, Damage: 40, Weight: 3.5, Grade: Epic, Tier: 3, Offset: { X: 1, Y: -2 }, Bias: Low }\n";
}


TEST(DataTableBuilderTest, APodRowTablesRowsAreTheirInMemoryLayoutWithPaddingZeroAndLoadInPlace)
{
	FRT_TEST_MEMORY_POOL();
	STypes types;
	ASSERT_TRUE(types.Scope.IsRegistered());
	CTypeDriver driver;
	CFakeBuildContext context = MakeTable(PodTable, types.PodRow);
	std::vector<uint8> header;
	const SDriveResult loaded = BuildAndLoad(driver, context, types.PodRow, &header);
	ASSERT_EQ(loaded.Finalize, EFinalizeResult::Done) << loaded.ErrorText.CStr();
	EXPECT_EQ(context.TypesAsked, std::vector<FString>({ FString("H6Test.PodRow") }))
		<< "the row type is a recorded Schema input";

	SCookedDataView view;
	ASSERT_TRUE(ReadCookedDataChunk(header, view));
	const reflect::STypeInfo& row = *reflect::CTypeRegistry::Get().Get(types.PodRow);
	EXPECT_EQ(view.Header.TypeId, hash::Xxh3_64(FStringView("frt.DataTable")));
	EXPECT_EQ(view.Header.SchemaHash, GetCookedHashPrefix(row.Schema.SchemaHashCook));
	EXPECT_EQ(view.Header.LayoutHash, GetCookedHashPrefix(row.Schema.LayoutHash)) << "in-place rows carry their layout";
	STablePayloadHeader table;
	ASSERT_TRUE(ReadTablePayloadHeader(view.Payload, table));
	EXPECT_EQ(table.RowTypeHash, hash::Xxh3_64(FStringView("H6Test.PodRow")));
	EXPECT_EQ(table.RowCount, 2u);
	EXPECT_EQ(table.Flags, TableRowsInPlace);
	EXPECT_EQ(table.RowStride, sizeof(SPodRow));
	EXPECT_EQ(table.RowAlignment, alignof(SPodRow));
	EXPECT_EQ(table.IndexCount, 4u) << "Damage, Weight, Grade, Bias";

	// Key order: Heavy, then Light (its C++ defaults under Defaults: Tier 2). The image of each row is a zeroed struct with
	// its fields set: padding is zero.
	SPodRow expected[2];
	std::memset(static_cast<void*>(expected), 0, sizeof(expected));
	expected[0].bRare = true;
	expected[0].Damage = 40;
	expected[0].Weight = 3.5f;
	expected[0].Grade = EGrade::Epic;
	expected[0].Tier = 3u;
	expected[0].Offset = SVec2 { 1.f, -2.f };
	expected[0].Bias = EBias::Low;
	expected[1].Damage = 10;
	expected[1].Weight = 1.5f;
	expected[1].Tier = 2u;
	const std::span<const uint8> rows = view.Payload.subspan(table.RowsOffset, sizeof(expected));
	EXPECT_EQ(std::memcmp(rows.data(), expected, sizeof(expected)), 0);

	// In place: the payload's rows are the decoded chunk's bytes.
	const CDataTable& loadedTable = *static_cast<const CDataTable*>(loaded.Payload);
	EXPECT_EQ(loaded.Continues, 0u);
	const uint8* const chunk = static_cast<const uint8*>(loaded.Chunks[0].GetData());
	EXPECT_EQ(loadedTable.GetRowData(), chunk + view.PayloadOffset + table.RowsOffset)
		<< "a pointer into the block, no copy";
	EXPECT_EQ(loadedTable.GetKey(0u), FStringView("Heavy"));
	EXPECT_EQ(loadedTable.GetKey(1u), FStringView("Light"));
	const TDataTable<SPodRow>& typed = static_cast<const TDataTable<SPodRow>&>(loadedTable);
	ASSERT_EQ(typed.GetRows().size(), 2u);
	EXPECT_EQ(typed.GetRows()[1].Tier, 2u);
	EXPECT_EQ(typed.Find("Heavy")->Damage, 40);
	EXPECT_EQ(typed.Find(RowIdOf("Light")), &typed.GetRows()[1]);
	EXPECT_EQ(typed.Find("Missing"), nullptr);
}

TEST(DataTableBuilderTest, RowsAreInKeyOrderTheIdsSortedAndAPinIsFoundByKeyThroughThePinnedAlias)
{
	FRT_TEST_MEMORY_POOL();
	STypes types;
	CTypeDriver driver;
	CFakeBuildContext context = MakeTable(
		"$type: frt.DataTable\n$rowType: H6Test.LabelRow\nRows:\n"
		"  zeta: { Label: last }\n  Alpha: { Label: first }\n  beta: { Label: mid }\n"
		"  Pinned: { $id: $00000000000000ab, Label: pin }\n",
		types.LabelRow);
	std::vector<uint8> header;
	const SDriveResult loaded = BuildAndLoad(driver, context, types.LabelRow, &header);
	ASSERT_EQ(loaded.Finalize, EFinalizeResult::Done) << loaded.ErrorText.CStr();
	const CDataTable& table = *static_cast<const CDataTable*>(loaded.Payload);
	ASSERT_EQ(table.GetCount(), 4u);
	// Byte order: upper case first.
	EXPECT_EQ(table.GetKey(0u), FStringView("Alpha"));
	EXPECT_EQ(table.GetKey(1u), FStringView("Pinned"));
	EXPECT_EQ(table.GetKey(2u), FStringView("beta"));
	EXPECT_EQ(table.GetKey(3u), FStringView("zeta"));

	SCookedDataView view;
	STablePayloadHeader payload;
	ASSERT_TRUE(ReadCookedDataChunk(header, view));
	ASSERT_TRUE(ReadTablePayloadHeader(view.Payload, payload));
	EXPECT_EQ(payload.PinnedCount, 1u);
	EXPECT_EQ(payload.Flags, 0u) << "strings: cooked rows, not in place";
	uint64 previous = 0u;
	for (uint32 i = 0u; i < payload.RowCount; ++i)
	{
		const uint64 id = ReadCookedLe(view.Payload, payload.IdsOffset + i * TableIdEntryBytes, 8u);
		EXPECT_GT(id, previous) << "sorted ascending";
		previous = id;
	}

	const auto* const pinned = static_cast<const SLabelRow*>(table.FindById(0xabu));
	ASSERT_NE(pinned, nullptr);
	EXPECT_EQ(pinned->Label, FStringView("pin"));
	EXPECT_EQ(table.FindByKey("Pinned"), pinned) << "the key's hash names it through the pinned-alias array";
	EXPECT_EQ(table.FindById(RowIdOf("Pinned")), nullptr) << "its RowId is the pin";
	EXPECT_EQ(static_cast<const SLabelRow*>(table.FindByKey("beta"))->Label, FStringView("mid"));
	EXPECT_EQ(table.FindByKey("Beta"), nullptr) << "keys are case-sensitive";
}

/**
 * A key finds one row, the same in a loaded table (FindByKey) and in the registry (FindRowRedirected, what the dev catalog's
 * ResolveRow asks): the row that has the key now, else the row that had it before its rename, whose pin is that key's hash.
 * Rows: Renamed (once Old), First and Second, which swapped their keys, Taken, pinned onto the key of the live row Held
 * (whose own pin is no key's), and Plain without a pin.
 */
TEST(DataTableBuilderTest, AKeyFindsTheSameRowInATableAndInTheRegistryThroughRenamesSwapsAndPins)
{
	FRT_TEST_MEMORY_POOL();
	STypes types;
	CTypeDriver driver;
	const std::pair<FStringView, uint64> rows[] = {
		{ "Renamed", RowIdOf("Old") },
		{ "First", RowIdOf("Second") },
		{ "Second", RowIdOf("First") },
		{ "Taken", RowIdOf("Held") },
		{ "Held", 0xabu },
		{ "Plain", RowIdOf("Plain") }
	};
	FString text = "$type: frt.DataTable\n$rowType: H6Test.LabelRow\nRows:\n";
	SRecordUpsert record = registry_test::MakeRecord(TablePath, reflect::core_types::Get().DataTable, "Document");
	for (const auto& [key, id] : rows)
	{
		text.AppendFormat(
			"  {}: {{ {}Label: {} }}\n", key, id != RowIdOf(key) ? FString::Format("$id: ${:016x}, ", id) : FString(),
			key);
		record.SubEntries.push_back(SSubEntryDecl { FString(key), id, types.LabelRow, ERecordFlags::None, {} });
	}
	CFakeBuildContext context = MakeTable(text, types.LabelRow);
	const SDriveResult loaded = BuildAndLoad(driver, context, types.LabelRow);
	ASSERT_EQ(loaded.Finalize, EFinalizeResult::Done) << loaded.ErrorText.CStr();
	const CDataTable& table = *static_cast<const CDataTable*>(loaded.Payload);

	CRegistryStore store;
	SRegistryDelta delta = registry_test::MakeMountsDelta();
	delta.FileUpserts.push_back(registry_test::MakeFile(TablePath));
	delta.RecordUpserts.push_back(std::move(record));
	store.Commit(std::move(delta));
	const CRegistryView& view = store.Live();
	const SRecordId tableRecord = registry_test::FindRecord(view, TablePath);

	const std::pair<FStringView, FStringView> expected[] = {
		{ "Renamed", "Renamed" },
		{ "Old", "Renamed" },
		{ "First", "First" },
		{ "Second", "Second" },
		{ "Taken", "Taken" },
		{ "Held", "Held" },
		{ "Plain", "Plain" },
		{ "old", "" },
		{ "Nobody", "" }
	};
	for (const auto& [key, row] : expected)
	{
		SCOPED_TRACE(FString(key).CStr());
		const auto* const inTable = static_cast<const SLabelRow*>(table.FindByKey(key));
		EXPECT_EQ(inTable != nullptr ? FString(inTable->Label) : FString(), row);
		bool bRedirected = false;
		SAssetData data;
		const std::optional<SRecordId> inRegistry = view.FindRowRedirected(tableRecord, key, &bRedirected);
		EXPECT_EQ(inRegistry.has_value() && view.GetRecord(*inRegistry, data) ? data.Name : FString(), row);
		EXPECT_EQ(bRedirected, !row.IsEmpty() && row != key);
	}
}

TEST(DataTableBuilderTest, ABadKeyACaseOnlyTwinAndAnIdCollisionEachFailTheBuildWithRow001)
{
	FRT_TEST_MEMORY_POOL();
	STypes types;
	const FString collision = FString::Format(
		"$type: frt.DataTable\n$rowType: H6Test.LabelRow\nRows:\n  A: {{}}\n  B: {{ $id: ${:016x} }}\n", RowIdOf("A"));
	const FStringView cases[] = {
		"$type: frt.DataTable\n$rowType: H6Test.LabelRow\nRows:\n  9bad: { Label: x }\n",
		"$type: frt.DataTable\n$rowType: H6Test.LabelRow\nRows:\n  Ammo: {}\n  ammo: {}\n",
		collision.View(),
		"$type: frt.DataTable\n$rowType: H6Test.LabelRow\nRows:\n  A: { $id: not-a-pin }\n",
	};
	for (const FStringView text : cases)
	{
		SCOPED_TRACE(FString(text).CStr());
		CFakeBuildContext context = MakeTable(text, types.LabelRow);
		EBuildResult result = EBuildResult::Ok;
		EXPECT_FALSE(BuildHeader(GetDataTableBuilder(), context, {}, &result).has_value());
		EXPECT_EQ(result, EBuildResult::Failed);
		EXPECT_TRUE(context.HasCode(Row001)) << context.Describe().CStr();
	}

	// A CSV's own: a repeated key and a row without a key, which the CSV codec leaves out of the tree, and a case-only twin. Its
	// Translate step fails on each, so its table is never built.
	const SResolvedSettings settings = MakeCsvSettings("H6Test.LabelRow");
	ASSERT_NE(settings.Table, nullptr);
	const FStringView csvCases[] = {
		"Key,Label\nSword,a\nSword,b\n",
		"Key,Label\nSword,a\n,b\n",
		"Key,Label\nAmmo,a\nammo,b\n",
	};
	for (const FStringView text : csvCases)
	{
		SCOPED_TRACE(FString(text).CStr());
		CFakeBuildContext context = MakeTable(text, types.LabelRow);
		context.Path = FString("/Project/Data/Ammo.csv");
		context.Asset.MountPath = context.Path.View();
		EXPECT_EQ(TranslateCsv(context, settings), EBuildResult::Failed);
		EXPECT_TRUE(context.HasCode(Row001)) << context.Describe().CStr();
	}
}

TEST(DataTableBuilderTest, FindAllOverEveryRuntimeIndexKindEqualsALinearScan)
{
	FRT_TEST_MEMORY_POOL();
	STypes types;
	const uint32 rowCount = bench::FixtureSize(300u);
	const uint32 seed = 0x6a4du;
	std::printf("[ seed ] FindAllOverEveryRuntimeIndexKindEqualsALinearScan: seed %u, %u rows\n", seed, rowCount);
	std::mt19937 random(seed);
	const char* const grades[] = { "Common", "Rare", "Epic" };
	const char* const biases[] = { "Low", "Mid", "High" };
	const char* const names[] = { "axe", "bow", "Ключ", "sword", "" };
	FString pod("$type: frt.DataTable\n$rowType: H6Test.PodRow\nRows:\n");
	FString gear("$type: frt.DataTable\n$rowType: H6Test.GearRow\nRows:\n");
	for (uint32 i = 0u; i < rowCount; ++i)
	{
		pod.AppendFormat(
			"  R{}: {{ Damage: {}, Weight: {}, Grade: {}, Bias: {} }}\n", i, static_cast<int32>(random() % 9u) - 4,
			static_cast<float>(random() % 4u) * 0.5f - 0.5f, grades[random() % 3u], biases[random() % 3u]);
		gear.AppendFormat("  G{}: {{ Name: \"{}\", Count: {} }}\n", i, names[random() % 5u], random() % 6u);
	}
	CTypeDriver driver;
	CFakeBuildContext podContext = MakeTable(pod.View(), types.PodRow);
	const SDriveResult podLoaded = BuildAndLoad(driver, podContext, types.PodRow, nullptr, {}, 1u);
	ASSERT_EQ(podLoaded.Finalize, EFinalizeResult::Done) << podLoaded.ErrorText.CStr();
	CFakeBuildContext gearContext = MakeTable(gear.View(), types.GearRow);
	const SDriveResult gearLoaded = BuildAndLoad(driver, gearContext, types.GearRow, nullptr, {}, 2u);
	ASSERT_EQ(gearLoaded.Finalize, EFinalizeResult::Done) << gearLoaded.ErrorText.CStr();

	const auto& podTable = *static_cast<const TDataTable<SPodRow>*>(podLoaded.Payload);
	const auto& gearTable = *static_cast<const TDataTable<SGearRow>*>(gearLoaded.Payload);
	const auto check = [] (const auto& Table, auto Field, const auto& Value)
	{
		std::vector<uint32> linear;
		for (uint32 i = 0u; i < Table.GetCount(); ++i)
		{
			if (Table.GetRows()[i].*Field == Value)
			{
				linear.push_back(i);
			}
		}
		const std::span<const uint32> found = Table.FindAll(Field, Value);
		EXPECT_EQ(std::vector<uint32>(found.begin(), found.end()), linear);
	};
	for (int32 damage = -5; damage <= 5; ++damage)
	{
		check(podTable, &SPodRow::Damage, damage);
	}
	for (const float weight : { -0.5f, 0.f, 0.5f, 1.f, 3.f })
	{
		check(podTable, &SPodRow::Weight, weight);
	}
	for (const EGrade grade : { EGrade::Common, EGrade::Rare, EGrade::Epic })
	{
		check(podTable, &SPodRow::Grade, grade);
	}
	for (const EBias bias : { EBias::Low, EBias::Mid, EBias::High })
	{
		check(podTable, &SPodRow::Bias, bias);
	}
	for (const char* name : names)
	{
		check(gearTable, &SGearRow::Name, FString(name));
	}
	for (int32 count = 0; count <= 6; ++count)
	{
		check(gearTable, &SGearRow::Count, count);
	}
	EXPECT_TRUE(podTable.FindAll(&SPodRow::Tier, uint16 { 1 }).empty()) << "Tier is no RuntimeIndex field";
}

TEST(DataTableBuilderTest, ATombstonedRuntimeIndexFieldIsFoundByTheCppDefaultItsRowHolds)
{
	FRT_TEST_MEMORY_POOL();
	STypes types;
	// `~` on a number or enum field is a tombstone: it removes what Defaults: (and the C++ defaults layer) gave, so the row
	// holds the C++ default (Damage 10, Grade Common).
	CTypeDriver driver;
	CFakeBuildContext context = MakeTable(
		"$type: frt.DataTable\n$rowType: H6Test.PodRow\nDefaults: { Damage: 3, Grade: Rare }\nRows:\n"
		"  A: { Damage: ~ }\n  B: {}\n  C: { Grade: ~, Damage: 7 }\n",
		types.PodRow);
	const SDriveResult loaded = BuildAndLoad(driver, context, types.PodRow);
	ASSERT_EQ(loaded.Finalize, EFinalizeResult::Done) << loaded.ErrorText.CStr();
	const auto& table = *static_cast<const TDataTable<SPodRow>*>(loaded.Payload);
	ASSERT_EQ(table.GetCount(), 3u);
	EXPECT_EQ(table.Find("A")->Damage, 10);
	EXPECT_EQ(table.Find("B")->Damage, 3);
	EXPECT_EQ(table.Find("C")->Grade, EGrade::Common);
	const auto indices = [] (std::span<const uint32> Found) { return std::vector<uint32>(Found.begin(), Found.end()); };
	EXPECT_EQ(indices(table.FindAll(&SPodRow::Damage, 10)), std::vector<uint32>({ 0u }))
		<< "A, by the default it holds";
	EXPECT_TRUE(table.FindAll(&SPodRow::Damage, 0).empty()) << "never by a zero no row holds";
	EXPECT_EQ(indices(table.FindAll(&SPodRow::Grade, EGrade::Common)), std::vector<uint32>({ 2u })) << "C";
	EXPECT_EQ(indices(table.FindAll(&SPodRow::Grade, EGrade::Rare)), std::vector<uint32>({ 0u, 1u }));
	// Every row is found by every index field's value it holds.
	for (uint32 i = 0u; i < table.GetCount(); ++i)
	{
		const SPodRow& row = table.GetRows()[i];
		const auto has = [i] (std::span<const uint32> Found)
		{
			return std::find(Found.begin(), Found.end(), i) != Found.end();
		};
		EXPECT_TRUE(has(table.FindAll(&SPodRow::Damage, row.Damage))) << i;
		EXPECT_TRUE(has(table.FindAll(&SPodRow::Weight, row.Weight))) << i;
		EXPECT_TRUE(has(table.FindAll(&SPodRow::Grade, row.Grade))) << i;
		EXPECT_TRUE(has(table.FindAll(&SPodRow::Bias, row.Bias))) << i;
	}
}

TEST(DataTableBuilderTest, ACsvTableAndAnEqualFrtTableBuildByteIdenticalHeaders)
{
	FRT_TEST_MEMORY_POOL();
	STypes types;
	CFakeBuildContext frt = MakeTable(
		"$type: frt.DataTable\n$rowType: H6Test.PodRow\nRows:\n"
		"  Heavy: { bRare: true, Damage: 40, Weight: 3.5, Grade: Epic, Tier: 3, Offset: { X: 1, Y: -2 }, Bias: Low }\n"
		"  Light: { Damage: 5 }\n",
		types.PodRow);
	CFakeBuildContext csv = MakeTable(
		"Key,bRare,Damage,Weight,Grade,Tier,Offset.X,Offset.Y,Bias\n"
		"Light,,5,,,,,,\n"
		"Heavy,TRUE,40,3.5,Epic,3,1,-2,Low\n",
		types.PodRow);
	csv.Path = FString("/Project/Data/Ammo.csv");
	csv.Asset.MountPath = csv.Path.View();
	const SResolvedSettings settings = MakeCsvSettings("H6Test.PodRow");
	ASSERT_NE(settings.Table, nullptr);
	const std::optional<std::vector<uint8>> fromFrt = BuildHeader(GetDataTableBuilder(), frt);
	ASSERT_EQ(TranslateCsv(csv, settings), EBuildResult::Ok) << csv.Describe().CStr();
	ASSERT_EQ(csv.Intermediates->size(), 1u);
	EXPECT_EQ(csv.Intermediates->front().first, FStringView(TableIntermediateValue));
	const std::optional<std::vector<uint8>> fromCsv = BuildHeader(GetDataTableBuilder(), csv, settings);
	ASSERT_TRUE(fromFrt.has_value()) << frt.Describe().CStr();
	ASSERT_TRUE(fromCsv.has_value()) << csv.Describe().CStr();
	EXPECT_EQ(*fromCsv, *fromFrt);
	EXPECT_EQ(csv.TypesAsked, std::vector<FString>({ FString("H6Test.PodRow") }))
		<< "the row type is a recorded Schema input here too";
	EXPECT_EQ(csv.SourceReads, 0u) << "built from the intermediate alone";
	EXPECT_EQ(csv.RenamesAsked, 1u);
	EXPECT_TRUE(csv.FilesAsked.empty());

	// The settings are in the Translate step's key: the table's own fields say nothing of them.
	CKeyWriter key;
	GetDataTableBuilder().WriteKeySettings(settings, STargetView {}, key);
	EXPECT_EQ(key.Finish(), CKeyWriter().Finish());
}

TEST(DataTableBuilderTest, ACsvTableFailsWithoutItsIntermediateOrOverBytesThatAreNoTree)
{
	FRT_TEST_MEMORY_POOL();
	STypes types;
	const SResolvedSettings settings = MakeCsvSettings("H6Test.PodRow");
	ASSERT_NE(settings.Table, nullptr);
	CFakeBuildContext context = MakeTable("Key,Damage\nLight,5\n", types.PodRow);
	context.Path = FString("/Project/Data/Ammo.csv");
	context.Asset.MountPath = context.Path.View();
	ASSERT_EQ(TranslateCsv(context, settings), EBuildResult::Ok) << context.Describe().CStr();
	const std::vector<uint8> whole = context.Intermediates->front().second;

	context.Intermediates->clear();
	EBuildResult result = EBuildResult::Ok;
	EXPECT_FALSE(BuildHeader(GetDataTableBuilder(), context, settings, &result).has_value());
	EXPECT_EQ(result, EBuildResult::Failed);
	EXPECT_TRUE(context.HasCode(Build001)) << context.Describe().CStr();
	EXPECT_TRUE(context.Describe().Contains("the table's intermediate cannot be read")) << context.Describe().CStr();

	// Every length short of the whole value, and other bytes.
	for (size_t size = 0u; size < whole.size(); ++size)
	{
		context.Diagnostics.clear();
		context.Intermediates->assign(
			1u,
			{
				FString(TableIntermediateValue),
				std::vector<uint8>(whole.begin(), whole.begin() + static_cast<ptrdiff_t>(size))
			});
		EXPECT_FALSE(BuildHeader(GetDataTableBuilder(), context, settings, &result).has_value()) << size;
		ASSERT_EQ(result, EBuildResult::Failed) << size;
		ASSERT_TRUE(context.HasCode(Build001)) << size << ": " << context.Describe().CStr();
	}
	context.Intermediates->assign(1u, { FString(TableIntermediateValue), whole });
	EXPECT_TRUE(BuildHeader(GetDataTableBuilder(), context, settings, &result).has_value())
		<< context.Describe().CStr();
}

TEST(DataTableBuilderTest, ARowRenamedInTheMetaKeepsItsOldIdAndIsFoundByItsNewKey)
{
	FRT_TEST_MEMORY_POOL();
	STypes types;
	const SResolvedSettings settings = MakeCsvSettings("H6Test.LabelRow");
	ASSERT_NE(settings.Table, nullptr);
	CTypeDriver driver;
	CFakeBuildContext context = MakeTable("Key,Label\nGoldPile,gold\nSilver,silver\nCopper,copper\n", types.LabelRow);
	context.Path = FString("/Project/Data/Ammo.csv");
	context.Asset.MountPath = context.Path.View();
	// GoldPile was Gold; Silver cannot keep Gold's id, which GoldPile now has; Lead names no row.
	context.Renames = {
		{ FString("row:GoldPile"), FString("row:Gold") },
		{ FString("row:Silver"), FString("row:Gold") },
		{ FString("row:Lead"), FString("row:Tin") }
	};
	ASSERT_EQ(TranslateCsv(context, settings), EBuildResult::Ok) << context.Describe().CStr();
	const SDriveResult loaded = BuildAndLoad(driver, context, types.LabelRow, nullptr, settings);
	ASSERT_EQ(loaded.Finalize, EFinalizeResult::Done) << loaded.ErrorText.CStr();
	EXPECT_EQ(context.RenamesAsked, 1u) << "the renames are a recorded input";
	EXPECT_TRUE(context.FilesAsked.empty()) << "and the meta itself is none";
	const auto& table = *static_cast<const TDataTable<SLabelRow>*>(loaded.Payload);
	const SLabelRow* const gold = table.Find("GoldPile");
	ASSERT_NE(gold, nullptr) << "by its new key, through the pinned-alias array";
	EXPECT_EQ(gold->Label, FStringView("gold"));
	EXPECT_EQ(table.Find(RowIdOf("Gold")), gold) << "its RowId is the old label's, as the registry gives it";
	EXPECT_EQ(table.Find(RowIdOf("GoldPile")), nullptr);
	EXPECT_EQ(table.FindByRowRef(RowIdOf("GoldPile")), gold) << "a reference by the new key alone, through the pins";
	ASSERT_NE(table.Find(RowIdOf("Silver")), nullptr) << "an id another row has is not taken";
	EXPECT_EQ(table.Find(RowIdOf("Silver"))->Label, FStringView("silver"));
	ASSERT_NE(table.Find(RowIdOf("Copper")), nullptr);
	EXPECT_EQ(table.Find(RowIdOf("Copper"))->Label, FStringView("copper"));

	// With no rename every row has its key's id.
	CFakeBuildContext plain = MakeTable("Key,Label\nGoldPile,gold\n", types.LabelRow);
	plain.Path = context.Path;
	plain.Asset.MountPath = plain.Path.View();
	ASSERT_EQ(TranslateCsv(plain, settings), EBuildResult::Ok) << plain.Describe().CStr();
	const SDriveResult plainLoaded = BuildAndLoad(driver, plain, types.LabelRow, nullptr, settings, 1u);
	ASSERT_EQ(plainLoaded.Finalize, EFinalizeResult::Done) << plainLoaded.ErrorText.CStr();
	EXPECT_NE(static_cast<const TDataTable<SLabelRow>*>(plainLoaded.Payload)->Find(RowIdOf("GoldPile")), nullptr);
}

TEST(DataTableBuilderTest, NonPodRowsFinalizeAcrossSeveralCallsWithContinueAndTheirReferencesLoadCanonical)
{
	FRT_TEST_MEMORY_POOL();
	STypes types;
	ASSERT_FALSE(reflect::CTypeRegistry::Get().Get(types.GearRow)->bWorkerConstructible);
	const uint32 rowCount = 200u;
	FString text = FString::Format(
		"$type: frt.DataTable\n$rowType: H6Test.GearRow\nDefaults: {{ Target: {{ $asset: {0} }}, Parts: [7] }}\nRows:\n",
		TargetGuid);
	for (uint32 i = 0u; i < rowCount; ++i)
	{
		text.AppendFormat(
			"  G{:03}: {{ Count: {}, Parts: [{}, {}], Link: {{ $asset: {}, row: L{} }}, Notes: hidden }}\n", i, i, i,
			i + 1u, TableGuid, i);
	}
	CTypeDriver driver;
	const SAssetId64 canonical { 0x0bad5eed0bad5eedull };
	driver.Aliases.emplace(TargetId().Value, canonical);
	CFakeBuildContext context = MakeTable(text.View(), types.GearRow);
	const SDriveResult loaded = BuildAndLoad(driver, context, types.GearRow);
	ASSERT_EQ(loaded.Finalize, EFinalizeResult::Done) << loaded.ErrorText.CStr();
	EXPECT_TRUE(loaded.bWorkerPayload) << "Decode hands the table over, its rows left to Finalize";
	EXPECT_EQ(loaded.Continues, (rowCount + TableRowsPerStep - 1u) / TableRowsPerStep - 1u)
		<< "deterministic steps of TableRowsPerStep rows";
	const auto& table = *static_cast<const TDataTable<SGearRow>*>(loaded.Payload);
	ASSERT_EQ(table.GetCount(), rowCount);
	for (uint32 i = 0u; i < rowCount; ++i)
	{
		const SGearRow& row = table.GetRows()[i];
		ASSERT_EQ(row.Count, static_cast<int32>(i));
		ASSERT_EQ(row.Parts.Count(), 2u);
		EXPECT_EQ(row.Parts[1], static_cast<int32>(i + 1u));
		EXPECT_EQ(row.Target.Id, canonical) << "Defaults: gives the reference, the alias makes it canonical";
		EXPECT_EQ(row.Link.Table, TableId()) << "its own table: the zero-GUID import, resolved to itself";
		EXPECT_EQ(row.Link.RowId, RowIdOf(FString::Format("L{}", i).View()));
		EXPECT_TRUE(row.Notes.IsEmpty()) << "EditorOnly";
	}
	EXPECT_EQ(table.Find("G007")->Count, 7);
}

TEST(DataTableBuilderTest, AWorkerConstructibleRowTypeIsBuiltInDecode)
{
	FRT_TEST_MEMORY_POOL();
	STypes types;
	ASSERT_TRUE(reflect::CTypeRegistry::Get().Get(types.LabelRow)->bWorkerConstructible);
	FString text("$type: frt.DataTable\n$rowType: H6Test.LabelRow\nRows:\n");
	for (uint32 i = 0u; i < 150u; ++i)
	{
		text.AppendFormat("  L{}: {{ Label: \"Мітка {}\", Order: {} }}\n", i, i, i);
	}
	CTypeDriver driver;
	CFakeBuildContext context = MakeTable(text.View(), types.LabelRow);
	const SDriveResult loaded = BuildAndLoad(driver, context, types.LabelRow);
	ASSERT_EQ(loaded.Finalize, EFinalizeResult::Done) << loaded.ErrorText.CStr();
	EXPECT_EQ(loaded.Continues, 0u) << "every row was built on the worker";
	const auto& table = *static_cast<const TDataTable<SLabelRow>*>(loaded.Payload);
	EXPECT_EQ(table.Find("L42")->Label, FStringView("Мітка 42"));
}

TEST(DataTableBuilderTest, ADiscardedDecodeOutputUnloadsTheTableWithTheRowsItsWorkerBuilt)
{
	FRT_TEST_MEMORY_POOL();
	STypes types;
	ASSERT_TRUE(reflect::CTypeRegistry::Get().Get(types.CountedRow)->bWorkerConstructible);
	constexpr uint32 RowCount = 20u;
	FString text("$type: frt.DataTable\n$rowType: H6Test.CountedRow\nRows:\n");
	for (uint32 i = 0u; i < RowCount; ++i)
	{
		text.AppendFormat(
			"  C{}: {{ Label: \"Рядок {}, a label too long for any small-string buffer\", Order: {} }}\n", i, i, i);
	}
	CFakeBuildContext context = MakeTable(text.View(), types.CountedRow);
	const std::optional<std::vector<uint8>> header = BuildHeader(GetDataTableBuilder(), context);
	ASSERT_TRUE(header.has_value()) << context.Describe().CStr();

	// Decode as the pipeline runs it, the slot's load set in its tag.
	CTypeDriver driver;
	constexpr uint32 LoadSet = 0x48360001u;
	CAssetHeap& heap = CAssetHeap::Get();
	const int64 live = GetLiveCountedRows().load();
	const std::vector<std::vector<uint8>> chunks { *header };
	const std::vector<SAssetHeapBlock> blocks = CTypeDriver::MakeChunks(chunks, EAssetTypeIndex::DataTable);
	SDecodeInput in;
	in.Id = context.Asset.Id64;
	in.AssetType = EAssetTypeIndex::DataTable;
	in.Type = reflect::core_types::Get().DataTable;
	in.RowType = types.CountedRow;
	in.Chunks = blocks;
	in.Heap = &heap;
	in.Tag = SAssetHeapTag { EAssetHeapClass::Decode, static_cast<uint16>(EAssetTypeIndex::DataTable), LoadSet };
	SDecodeOutput out;
	ASSERT_EQ(driver.Decode(GetDataTableType(), in, out), EDecodeResult::Ok) << out.ErrorText.CStr();
	EXPECT_EQ(GetLiveCountedRows().load() - live, static_cast<int64>(RowCount)) << "the worker built every row";
	ASSERT_NE(out.WorkerPayload, nullptr) << "the table Decode made is handed over";
	ASSERT_EQ(out.Blocks.size(), 1u);
	const uint8* const first = static_cast<const uint8*>(out.Blocks[0].GetData());
	EXPECT_TRUE(
		static_cast<const uint8*>(out.WorkerPayload) >= first
		&& static_cast<const uint8*>(out.WorkerPayload) < first + out.Blocks[0].GetSize())
		<< "inside Blocks[0], as SDecodeOutput says";
	EXPECT_EQ(heap.GetLoadSetCounters(LoadSet).Blocks, 2u)
		<< "the table and its rows, payload blocks of the slot's load set";

	// Discarded (a cancel, a stale epoch): Unload, then the output's blocks.
	SUnloadContext unload;
	GetDataTableType().Unload(out.WorkerPayload, unload);
	out.WorkerPayload = nullptr;
	out.Blocks.clear();
	EXPECT_EQ(GetLiveCountedRows().load(), live) << "every row the worker built is destroyed";
	EXPECT_EQ(heap.GetLoadSetCounters(LoadSet).Blocks, 0u) << "and every block of the table freed";
}

TEST(DataTableBuilderTest, ARowNamingAnImportOutsideTheTableIsLoad004)
{
	FRT_TEST_MEMORY_POOL();
	STypes types;
	const FString text = FString::Format(
		"$type: frt.DataTable\n$rowType: H6Test.GearRow\nRows:\n  A: {{ Target: {{ $asset: {0} }}, Parts: [1] }}\n",
		TargetGuid);
	CFakeBuildContext context = MakeTable(text.View(), types.GearRow);
	std::optional<std::vector<uint8>> header = BuildHeader(GetDataTableBuilder(), context);
	ASSERT_TRUE(header.has_value()) << context.Describe().CStr();
	ASSERT_EQ(ReadCookedLe(*header, 12u, 4u), 1u);
	(*header)[12] = 0u;   // the row still names import 0
	CTypeDriver driver;
	const std::vector<std::vector<uint8>> chunks { *header };
	const SDriveResult loaded = driver.Load(
		GetDataTableType(), chunks, context.Asset.Id, EAssetTypeIndex::DataTable, reflect::core_types::Get().DataTable,
		types.GearRow);
	EXPECT_EQ(loaded.Finalize, EFinalizeResult::Failed);
	EXPECT_EQ(loaded.ErrorCode, Load004) << loaded.ErrorText.CStr();
}

TEST(DataTableBuilderTest, ANestedVersionKeyInARowsStructValueBuildsAndIsSkipped)
{
	FRT_TEST_MEMORY_POOL();
	STypes types;
	CFakeBuildContext nested = MakeTable(
		"$type: frt.DataTable\n$rowType: H6Test.PodRow\nRows:\n  A: { Offset: { $version: 1, X: 2 } }\n", types.PodRow);
	CFakeBuildContext plain =
		MakeTable("$type: frt.DataTable\n$rowType: H6Test.PodRow\nRows:\n  A: { Offset: { X: 2 } }\n", types.PodRow);
	const std::optional<std::vector<uint8>> withVersion = BuildHeader(GetDataTableBuilder(), nested);
	const std::optional<std::vector<uint8>> without = BuildHeader(GetDataTableBuilder(), plain);
	ASSERT_TRUE(withVersion.has_value()) << nested.Describe().CStr();
	ASSERT_TRUE(without.has_value());
	EXPECT_EQ(*withVersion, *without);
	EXPECT_FALSE(nested.HasCode(Type003)) << nested.Describe().CStr();
}

TEST(DataTableBuilderTest, AnEmptyTableBuildsAndLoadsAsATableOfNoRows)
{
	FRT_TEST_MEMORY_POOL();
	STypes types;
	CTypeDriver driver;
	CFakeBuildContext context = MakeTable("$type: frt.DataTable\n$rowType: H6Test.GearRow\n", types.GearRow);
	const SDriveResult loaded = BuildAndLoad(driver, context, types.GearRow);
	ASSERT_EQ(loaded.Finalize, EFinalizeResult::Done) << loaded.ErrorText.CStr();
	const CDataTable& table = *static_cast<const CDataTable*>(loaded.Payload);
	EXPECT_EQ(table.GetCount(), 0u);
	EXPECT_EQ(table.GetRowData(), nullptr);
	EXPECT_EQ(table.FindByKey("A"), nullptr);
	EXPECT_EQ(table.GetRowTypeId(), types.GearRow);
}

TEST(DataTableBuilderTest, TheBuilderIsFacetNoneCarriesItsRowsVersionAndIsACoreBuilder)
{
	const SAssetBuilderInfo& info = GetDataTableBuilder().GetInfo();
	EXPECT_EQ(FStringView(info.Name), FStringView(DataTableBuilderName));
	EXPECT_EQ(info.Facet, ETargetFacet::None);
	const SBuilderInfo* const row = FindBuilder(DataTableBuilderName);
	ASSERT_NE(row, nullptr) << "Assets/BuilderVersions.inl has a DataTable row";
	EXPECT_EQ(info.Version, row->Version);
#if FRT_WITH_DEV_TOOLS
	const std::optional<SRegisteredBuilder> registered = CBuilderRegistry::Get().Find(DataTableBuilderName);
	ASSERT_TRUE(registered.has_value());
	EXPECT_EQ(registered->Builder, &GetDataTableBuilder());
#endif
}
