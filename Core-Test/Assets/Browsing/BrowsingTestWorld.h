#pragma once

// A small project in a registry store, for the tests of what the editor's panels are built of (Assets/Browsing, UI/Assets,
// the editor's dialogs): images, materials, a model with sub-assets, two tables of rows, and a type derived from another.

#include <gtest/gtest.h>

#include <initializer_list>
#include <optional>
#include <utility>
#include <vector>

#include "TestCommon.h"
#include "Assets/Registry/RegistryTestFixture.h"
#include "Reflect/ScopedTestTypes.h"

#include "Assets/AssetId.h"
#include "Assets/Browsing/AssetSelection.h"
#include "Assets/Registry/RegistryStore.h"
#include "Assets/Registry/RegistryView.h"
#include "Containers/String.h"


namespace frt::test::browsing
{
struct Item_D
{
	int32 Price = 1;
};


struct Weapon_D : Item_D
{
	int32 Damage = 1;
};


struct WeaponRow_D
{
	int32 Damage = 1;
	float Rate = 1.0f;
	FString Notes;
};


struct AmmoRow_D
{
	int32 Count = 1;
};
}


FRT_DECLARE_TYPE(frt::test::browsing::Item_D, "BrowsingTest.Item");
FRT_DECLARE_TYPE(frt::test::browsing::Weapon_D, "BrowsingTest.Weapon");
FRT_DECLARE_TYPE(frt::test::browsing::WeaponRow_D, "BrowsingTest.WeaponRow");
FRT_DECLARE_TYPE(frt::test::browsing::AmmoRow_D, "BrowsingTest.AmmoRow");


namespace frt::test::browsing
{
/**
 * /Project/Images     Цегла.png, Дерево.png, Rock2.png, Rock10.png
 * /Project/Models     Crate.gltf with mesh:Body/LOD0, material:Skin, image:Inside (in the file) and image:Beside (a file's)
 * /Project/Models/Old M_Rust.frt (a material)
 * /Project/Data       Річ.frt (an Item), Шабля.frt (a Weapon), Weapons.frt (Rifle, Rifle556, Axe), Ammo.frt (Shell)
 */
struct BrowsingWorld_T
{
	BrowsingWorld_T ()
		: Types({
			TypeDescOf<Item_D>(), TypeDescOf<Weapon_D>(), TypeDescOf<WeaponRow_D>(), TypeDescOf<AmmoRow_D>()
		})
	{
		EXPECT_TRUE(Types.IsRegistered());
		assets::SRegistryDelta delta = assets::registry_test::MakeMountsDelta();
		for (const char* const image : { "Цегла", "Дерево", "Rock2", "Rock10" })
		{
			assets::registry_test::AddTexture(delta, FString::Format("/Project/Images/{}.png", image));
		}
		assets::registry_test::AddMaterial(delta, "/Project/Models/Old/M_Rust.frt", { "/Project/Images/Цегла.png" });
		assets::SRecordUpsert& crate = Add(delta, "/Project/Models/Crate.gltf", GetCore().Model, "Model.Gltf");
		using enum assets::ERecordFlags;
		crate.SubEntries.push_back({ "mesh:Body/LOD0", 0u, GetCore().Mesh, None });
		crate.SubEntries.push_back({ "material:Skin", 0u, GetCore().Material, None });
		crate.SubEntries.push_back({ "image:Inside", 0u, GetCore().Texture, Embedded });
		crate.SubEntries.push_back({ "image:Beside", 0u, GetCore().Texture, None });
		Add(delta, "/Project/Data/Річ.frt", CScopedTestTypes::Find<Item_D>(), "Document");
		Add(delta, "/Project/Data/Шабля.frt", CScopedTestTypes::Find<Weapon_D>(), "Document");
		AddTable(
			delta, "/Project/Data/Weapons.frt", CScopedTestTypes::Find<WeaponRow_D>(), { "Rifle556", "Rifle", "Axe" });
		AddTable(delta, "/Project/Data/Ammo.frt", CScopedTestTypes::Find<AmmoRow_D>(), { "Shell" });
		Store.Commit(std::move(delta));
	}

	virtual ~BrowsingWorld_T () = default;
	BrowsingWorld_T (const BrowsingWorld_T&) = delete;
	BrowsingWorld_T& operator= (const BrowsingWorld_T&) = delete;

	[[nodiscard]] static const reflect::SCoreTypeIds& GetCore () { return reflect::core_types::Get(); }

	static assets::SRecordUpsert& Add (
		assets::SRegistryDelta& Delta,
		FStringView Path,
		reflect::TypeId Type,
		FStringView Importer)
	{
		Delta.FileUpserts.push_back(assets::registry_test::MakeFile(Path));
		Delta.RecordUpserts.push_back(assets::registry_test::MakeRecord(Path, Type, Importer));
		return Delta.RecordUpserts.back();
	}

	static void AddTable (
		assets::SRegistryDelta& Delta,
		FStringView Path,
		reflect::TypeId RowType,
		std::initializer_list<const char*> Rows)
	{
		assets::SRecordUpsert& table = Add(Delta, Path, GetCore().DataTable, "DataTable");
		table.RowType = RowType;
		for (const char* const row : Rows)
		{
			table.SubEntries.push_back({ FString(row), assets::MakeRowId(row), RowType, assets::ERecordFlags::None });
		}
	}

	// Of the project that a test looks at: another one, where it has files of its own.
	[[nodiscard]] virtual const assets::CRegistryView& View () const { return Store.Live(); }

	[[nodiscard]] assets::SRecordId Find (FStringView Path) const
	{
		const assets::SRecordId record = assets::registry_test::FindRecord(View(), Path);
		EXPECT_TRUE(record.IsValid()) << FString(Path).CStr();
		return record;
	}

	[[nodiscard]] assets::SAssetId IdOf (FStringView Path) const
	{
		assets::SAssetData data;
		EXPECT_TRUE(View().GetRecord(Find(Path), data));
		return data.Id;
	}

	[[nodiscard]] assets::SelectionEntry_D EntryOf (FStringView Path) const { return { IdOf(Path), {} }; }

	[[nodiscard]] FString NameOf (const assets::SAssetId& Asset) const
	{
		const std::optional<assets::SRecordId> record = View().Find(Asset);
		assets::SAssetData data;
		return record && View().GetRecord(*record, data) ? FString(data.Name) : FString("?");
	}

	// The file at From stands at To now, with the same id.
	void Rename (FStringView From, FStringView To)
	{
		assets::SAssetData data;
		ASSERT_TRUE(View().GetRecord(Find(From), data));
		assets::SRegistryDelta delta;
		const assets::SGuid guid = data.Id.Guid;
		assets::SRecordUpsert& record = Add(delta, To, data.Type, "Texture");
		record.Guid = guid;
		delta.FileRemoves.emplace_back(From);
		Store.Commit(std::move(delta));
	}

	CScopedTestTypes Types;
	assets::CRegistryStore Store;
};
}
