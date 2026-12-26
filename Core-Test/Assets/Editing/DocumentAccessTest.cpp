// The document accessor (M6 decisions 12 and 45, piece J6; Assets/Editing/DocumentSet.h) against the Data Browser
// (CDataView, design §12.2): over a real registry, every value the inspector shows for a data asset or a table row is the
// value the Data Browser's cell shows for it - the effective value (the C++ default < a table's `Defaults:` < the row or
// document), whether the field is a tag column or a slow column - and the override marker is the source's own key.
// Types are registered per test (CScopedTestTypes, every configuration); three documents under a non-ASCII scratch tree,
// one registry scan on two workers.
#include <gtest/gtest.h>

#include <memory>
#include <vector>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Reflect/ScopedTestTypes.h"

#include "Assets/AssetRegistry.h"
#include "Assets/Editing/DataDocument.h"
#include "Assets/Editing/DocumentSet.h"
#include "Assets/Registry/DataView.h"
#include "Assets/Registry/RegistryView.h"
#include "Containers/Array.h"
#include "Containers/StringMap.h"
#include "Jobs/WorkerPool.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/TypeRegistry.h"
#include "UI/ReflectedObjectWidgets.h"

using namespace frt;
using namespace frt::assets;


namespace accesstest
{
struct SStats
{
	int32 Health = 10;
	float Speed = 1.5f;
};


// Two tag columns and five slow ones (NotSearchable: no tag reaches them).
struct SNoteItem
{
	int32 Count = 1;
	FString Label;
	float Weight = 2.5f;
	SStats Stats;
	TArray<int32> Ammo;
	TStringMap<int32> Tags;
	FString Notes = FString("none");
};


struct SNoteRow
{
	int32 Damage = 1;
	FString Notes = FString("none");
	SStats Stats;
};
}


FRT_DECLARE_TYPE(accesstest::SStats, "AccessTest.Stats");
FRT_DECLARE_TYPE(accesstest::SNoteItem, "AccessTest.NoteItem");
FRT_DECLARE_TYPE(accesstest::SNoteRow, "AccessTest.NoteRow");

FRT_REFLECT_STRUCT(accesstest::SStats)
	FRT_FIELD(Health)
	FRT_FIELD(Speed)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(accesstest::SNoteItem, meta::DataAsset)
	FRT_FIELD(Count)
	FRT_FIELD(Label)
	FRT_FIELD(Weight, meta::NotSearchable)
	FRT_FIELD(Stats, meta::NotSearchable)
	FRT_FIELD(Ammo, meta::NotSearchable)
	FRT_FIELD(Tags, meta::NotSearchable)
	FRT_FIELD(Notes, meta::NotSearchable)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(accesstest::SNoteRow, meta::TableRow)
	FRT_FIELD(Damage)
	FRT_FIELD(Notes, meta::NotSearchable)
	FRT_FIELD(Stats, meta::NotSearchable)
FRT_REFLECT_END()


namespace
{
// Reads through the registry's mounts; writes nothing.
class CReadHost final : public IDataDocumentHost
{
public:
	explicit CReadHost (const CAssetRegistry& InRegistry)
		: Registry(InRegistry)
	{}

	virtual const CMountTable* GetMounts () override { return &Registry.GetMounts(); }
	virtual SDocumentWriteAccess GetWriteAccess (FStringView) override { return { nullptr, "the test reads only" }; }

	const CAssetRegistry& Registry;
};


bool Settle (jobs::CWorkerPool& Pool, CAssetRegistry& Registry)
{
	return test::WaitUntil([&]
	{
		Pool.PumpCompletions();
		Registry.Pump();
		return Registry.IsIdle();
	}, std::chrono::seconds(60));
}

// Every row of View's query: each non-system column's cell equals the accessor's value of that field. Returns the cells
// compared.
uint32 CompareWithCells (CDataView& View, const CRegistryView& Live, CDocumentSet& Documents)
{
	uint32 compared = 0u;
	for (uint32 row = 0u; row < View.GetFetchedCount(); ++row)
	{
		SAssetData data;
		EXPECT_TRUE(Live.GetRecord(View.GetRecord(row), data));
		SAssetData file = data;
		if (View.GetRecord(row).IsSubEntry())
		{
			EXPECT_TRUE(Live.GetRecord(Live.GetOwner(View.GetRecord(row)), file));
		}
		SDiagnostic problem;
		CDataDocument* document = Documents.Open(data.Id, file.MountPath, &problem);
		EXPECT_NE(document, nullptr) << problem.Message.CStr();
		if (document == nullptr)
		{
			continue;
		}
		CDocumentAccess access(Documents, data.Id, document->GetObjectType());
		EXPECT_TRUE(access.IsReadOnly()) << "a host that writes nothing opens documents read-only";
		for (uint32 column = 0u; column < View.GetColumns().size(); ++column)
		{
			const SDataColumn& key = View.GetColumns()[column];
			if (key.Kind == EDataColumnKind::System)
			{
				continue;
			}
			const FString cell = View.FormatCell(Live, row, column);
			const FString shown = ui::FormatReflectedValue(access.Read(key.Key.View()));
			EXPECT_EQ(shown, cell) << data.MountPath.CStr() << " " << key.Key.CStr();
			++compared;
		}
	}
	return compared;
}
}


TEST(DocumentAccessTest, TheAccessorsValuesEqualTheDataBrowsersCellsForDataAssetsAndRows)
{
	FRT_TEST_MEMORY_POOL();
	const test::CScopedTestTypes types {
		test::TypeDescOf<accesstest::SNoteItem>(), test::TypeDescOf<accesstest::SNoteRow>()
	};
	ASSERT_TRUE(types.IsRegistered());
	const test::rules::CRulesTree tree("Інспектор і таблиця");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	tree.WriteProjectContent(
		"Дані/Ящик.frt",
		"$type: AccessTest.NoteItem\nCount: 3\nLabel: Ящик\nStats: { Health: 20 }\nAmmo: [1, 2]\nTags: { heavy: 1 }\nNotes: own\n");
	tree.WriteProjectContent("Дані/Порожній.frt", "$type: AccessTest.NoteItem\n");
	tree.WriteProjectContent(
		"Дані/Нотатки.frt",
		"$type: frt.DataTable\n$rowType: AccessTest.NoteRow\nDefaults:\n  Notes: from defaults\n  Stats: { Speed: 3 }\nRows:\n"
		"  Own: { Notes: own text, Damage: 4 }\n  Inherits: { Damage: 2 }\n  Bare: ~\n");
	jobs::CWorkerPool pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u });
	SAssetRegistryDesc desc;
	desc.Mounts = std::make_shared<const CMountTable>(tree.Resolve());
	desc.Pool = &pool;
	CAssetRegistry registry(std::move(desc));
	registry.Start();
	ASSERT_TRUE(registry.WaitForInitialScan(60.0));
	ASSERT_TRUE(Settle(pool, registry));
	CReadHost host(registry);
	CDocumentSet documents(&host);

	CDataView assets;
	assets.SetQuery("type:AccessTest.NoteItem");
	ASSERT_TRUE(assets.Update(registry.Live(), &registry.GetMounts()));
	ASSERT_EQ(assets.GetMatched(), 2u) << assets.GetError().CStr();
	for (const SDataColumn& column : std::vector<SDataColumn>(assets.GetOptionalColumns()))
	{
		assets.ShowColumn(column.Key.View(), true);
	}
	ASSERT_TRUE(assets.Update(registry.Live(), &registry.GetMounts()));
	EXPECT_EQ(CompareWithCells(assets, registry.Live(), documents), 2u * 7u)
		<< "two tag and five slow columns, two assets";

	CDataView rows;
	rows.SetQuery("rows type:AccessTest.NoteRow");
	ASSERT_TRUE(rows.Update(registry.Live(), &registry.GetMounts()));
	ASSERT_EQ(rows.GetMatched(), 3u) << rows.GetError().CStr();
	for (const SDataColumn& column : std::vector<SDataColumn>(rows.GetOptionalColumns()))
	{
		rows.ShowColumn(column.Key.View(), true);
	}
	ASSERT_TRUE(rows.Update(registry.Live(), &registry.GetMounts()));
	EXPECT_EQ(CompareWithCells(rows, registry.Live(), documents), 3u * 3u);
	EXPECT_EQ(documents.GetCount(), 3u) << "the rows share their table's document";

	// The override marker is the source's own key.
	const std::optional<SRecordId> own = registry.Live().FindByPath("/Project/Дані/Нотатки.frt#Own");
	const std::optional<SRecordId> inherits = registry.Live().FindByPath("/Project/Дані/Нотатки.frt#Inherits");
	ASSERT_TRUE(own.has_value() && inherits.has_value());
	SAssetData ownData;
	SAssetData inheritsData;
	ASSERT_TRUE(registry.Live().GetRecord(*own, ownData) && registry.Live().GetRecord(*inherits, inheritsData));
	CDocumentAccess ownAccess(documents, ownData.Id, ownData.Type);
	CDocumentAccess inheritsAccess(documents, inheritsData.Id, inheritsData.Type);
	EXPECT_TRUE(ownAccess.IsPresent("Notes"));
	EXPECT_FALSE(inheritsAccess.IsPresent("Notes"));
	EXPECT_EQ(inheritsAccess.Read("Notes").GetText(), FStringView("from defaults"));
	EXPECT_EQ(inheritsAccess.Read("Stats.Speed").GetText(), FStringView("3"));
	EXPECT_EQ(inheritsAccess.Read("Stats.Health").GetText(), FStringView("10"))
		<< "a field the whole value of Defaults: leaves out reads as ReadEffective reads it: the C++ default";
	bool bSawHealth = false;
	EXPECT_TRUE(inheritsAccess.ForEachField("Stats", [&] (const reflect::SReflectedField& Field)
	{
		if (Field.Path == "Stats.Health")
		{
			bSawHealth = true;
			EXPECT_EQ(Field.Value.GetText(), FStringView("10"));
			EXPECT_FALSE(Field.bPresent);
		}
	}));
	EXPECT_TRUE(bSawHealth);
	uint32 present = 0u;
	EXPECT_TRUE(ownAccess.ForEachField(
		"", [&] (const reflect::SReflectedField& Field) { present += Field.bPresent ? 1u : 0u; }));
	EXPECT_EQ(present, 2u);
	registry.ShutDown();
}
