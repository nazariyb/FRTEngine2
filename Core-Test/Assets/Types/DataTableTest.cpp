// Tables at run time through their handles (Assets/Types/DataTable.h, Assets/AssetRef.h; AssetManager-Design §8.3, §8.9,
// §8.13; M6 decisions 21, 23, 51; piece H6). Invariants: a loaded table's slot answers TRowRef::Get (detail::FindTableRow
// over the slot table's id map) with the row of its RowId - a pin, or the key's hash, which finds a pinned row through the
// pinned-alias array (§4.4) - null for a row it lacks; TAssetPtr<TDataTable<TRow>> checks the
// row type when it is made - the right one gives a typed view (Find, GetRows, FindAll), another one an empty handle with
// one LOAD001 line outside Debug, where it asserts; the empty table of a row type is one engine-owned placeholder for every
// table of that type, with no rows, made on first use and freed by ReleaseTablePlaceholders - at the barrier only once its
// row type is unbound, never the table of no row type, which no slot is pointed away from.
#include <gtest/gtest.h>

#include <vector>

#include "TestCommon.h"
#include "Assets/Types/DataTypeDriver.h"
#include "Assets/Types/DataTypesTestTypes.h"

#include "Assets/Pipeline/Builders/DataTableBuilder.h"
#include "Assets/Types/DataTable.h"
#include "Assets/Types/DataTableType.h"
#include "BuildConfig.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::test::datatypes;


namespace
{
const FStringView Ammo =
	"$type: frt.DataTable\n$rowType: H6Test.PodRow\nRows:\n"
	"  Heavy: { Damage: 40, Grade: Epic }\n  Light: { Damage: 5 }\n  Pinned: { $id: $0000000000001234, Damage: 9 }\n";

SDriveResult LoadAmmo (CTypeDriver& Driver, reflect::TypeId PodRow)
{
	CFakeBuildContext context(
		Ammo, "/Project/Data/Ammo.frt", MakeGuid(TableGuid), reflect::core_types::Get().DataTable, PodRow);
	const std::optional<std::vector<uint8>> header = BuildHeader(GetDataTableBuilder(), context);
	EXPECT_TRUE(header.has_value()) << context.Describe().CStr();
	const std::vector<std::vector<uint8>> chunks { header.value_or(std::vector<uint8> {}) };
	return Driver.Load(
		GetDataTableType(), chunks, SAssetId { MakeGuid(TableGuid), 0u }, EAssetTypeIndex::DataTable,
		reflect::core_types::Get().DataTable, PodRow);
}
}


TEST(DataTableTest, ARowReferenceFindsItsRowInTheLoadedTableThroughTheSlotTable)
{
	FRT_TEST_MEMORY_POOL();
	STypes types;
	CTypeDriver driver;
	const SDriveResult loaded = LoadAmmo(driver, types.PodRow);
	ASSERT_EQ(loaded.Finalize, EFinalizeResult::Done) << loaded.ErrorText.CStr();

	const TRowRef<SPodRow> heavy { TableId(), RowIdOf("Heavy") };
	ASSERT_NE(heavy.Get(), nullptr);
	EXPECT_EQ(heavy.Get()->Damage, 40);
	const TRowRef<SPodRow> pinned { TableId(), 0x1234u };
	ASSERT_NE(pinned.Get(), nullptr);
	EXPECT_EQ(pinned.Get()->Damage, 9);
	// A reference that names the pinned row by its key alone (no `id`: its RowId is the key's hash) resolves through the
	// pinned-alias array (§4.4: the id, else the key's hash, then pins).
	const TRowRef<SPodRow> byKey { TableId(), RowIdOf("Pinned") };
	EXPECT_EQ(byKey.Get(), pinned.Get());
	EXPECT_EQ((TRowRef<SPodRow> { TableId(), RowIdOf("Missing") }.Get()), nullptr);
	EXPECT_EQ((TRowRef<SPodRow> { SAssetId64 { 0x1u }, RowIdOf("Heavy") }.Get()), nullptr)
		<< "no slot holds that table";
	const TSoftRowRef<SPodRow> soft { TableId(), RowIdOf("Light") };
	ASSERT_NE(soft.Get(), nullptr) << "resident: a soft reference finds it too";
	EXPECT_EQ(soft.Get()->Damage, 5);
}

TEST(DataTableTest, ATableHandleChecksItsRowTypeAndGivesATypedView)
{
	FRT_TEST_MEMORY_POOL();
	STypes types;
	CTypeDriver driver;
	const SDriveResult loaded = LoadAmmo(driver, types.PodRow);
	ASSERT_EQ(loaded.Finalize, EFinalizeResult::Done) << loaded.ErrorText.CStr();
	{
		const TAssetPtr<TDataTable<SPodRow>> table = TAssetPtr<TDataTable<SPodRow>>::FromSlot(loaded.Slot);
		ASSERT_TRUE(table.IsValid());
		ASSERT_TRUE(table.IsReady());
		EXPECT_EQ(table->GetCount(), 3u);
		EXPECT_EQ(table->Find("Light")->Damage, 5);
		EXPECT_EQ(table->GetRows().size(), 3u);
		const std::span<const uint32> epic = table->FindAll(&SPodRow::Grade, EGrade::Epic);
		ASSERT_EQ(epic.size(), 1u);
		EXPECT_EQ(table->GetKey(epic[0]), FStringView("Heavy"));
		const TRowRef<SPodRow> heavy { TableId(), RowIdOf("Heavy") };
		EXPECT_EQ(heavy.GetTable(), table) << "the row reference's table handle is the same slot";
	}
#if !FRT_BUILD_DEBUG
	// Another row type: decision 51's empty handle (Debug asserts instead).
	const TAssetPtr<TDataTable<SLabelRow>> wrong = TAssetPtr<TDataTable<SLabelRow>>::FromSlot(loaded.Slot);
	EXPECT_FALSE(wrong.IsValid());
	EXPECT_EQ((TRowRef<SLabelRow> { TableId(), RowIdOf("Heavy") }.Get()), nullptr);
#endif
}

TEST(DataTableTest, TheEmptyTableOfARowTypeIsOnePlaceholderMadeOnFirstUseAndFreedOnRelease)
{
	FRT_TEST_MEMORY_POOL();
	STypes types;
	(void)ReleaseTablePlaceholders(false);
	const reflect::TypeId table = reflect::core_types::Get().DataTable;
	const IAssetType& type = GetDataTableType();
	const auto* const loading =
		static_cast<const CDataTable*>(type.GetPlaceholder(EPlaceholder::Loading, table, types.PodRow));
	const auto* const failed =
		static_cast<const CDataTable*>(type.GetPlaceholder(EPlaceholder::Failed, table, types.PodRow));
	const auto* const other =
		static_cast<const CDataTable*>(type.GetPlaceholder(EPlaceholder::Loading, table, types.GearRow));
	ASSERT_NE(loading, nullptr);
	EXPECT_EQ(loading, failed) << "one empty table per row type";
	EXPECT_NE(loading, other);
	EXPECT_EQ(loading->GetCount(), 0u);
	EXPECT_EQ(loading->GetRowTypeId(), types.PodRow);
	EXPECT_EQ(loading->GetRowType().Name, FStringView("H6Test.PodRow"));
	EXPECT_EQ(loading->FindByKey("Heavy"), nullptr);
	EXPECT_TRUE(loading->FindAll(0u, STagValue::FromInt64(1)).empty());
	// An empty table whose catalog entry names no row type serves the table of no row type.
	const auto* const untyped =
		static_cast<const CDataTable*>(type.GetPlaceholder(EPlaceholder::Loading, table, reflect::InvalidTypeId));
	ASSERT_NE(untyped, nullptr);
	EXPECT_EQ(untyped->GetRowTypeId(), reflect::InvalidTypeId);
	EXPECT_EQ(untyped->GetCount(), 0u);
	EXPECT_EQ(GetTablePlaceholderCount(), 3u);
	EXPECT_EQ(ReleaseTablePlaceholders(true), 0u) << "both row types are bound";
	types.Scope.Release();
	EXPECT_EQ(ReleaseTablePlaceholders(true), 2u)
		<< "their module went: step 6 frees them, never the table of no row type";
	EXPECT_EQ(GetTablePlaceholderCount(), 1u);
	EXPECT_EQ(type.GetPlaceholder(EPlaceholder::Failed, table, reflect::InvalidTypeId), untyped)
		<< "the slots that hold it still may";
	EXPECT_EQ(ReleaseTablePlaceholders(false), 1u) << "ShutDown frees it";
	EXPECT_EQ(GetTablePlaceholderCount(), 0u);
}
