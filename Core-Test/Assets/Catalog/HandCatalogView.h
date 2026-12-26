#pragma once

#include <algorithm>
#include <cstring>
#include <initializer_list>
#include <map>
#include <memory>
#include <utility>
#include <vector>

#include "Assets/AssetId.h"
#include "Assets/AssetTypes.h"
#include "Assets/Catalog/CatalogView.h"
#include "Assets/Registry/RegistryTables.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Containers/String.h"
#include "Reflect/TypeRegistry.h"


namespace frt::test
{
/**
 * An SCatalogView written out by a test, value by value, with no registry behind it: what the runtime query's own tests read,
 * in every configuration. The tables get the columns a real view has - $Name, $PrimaryName for a primary type, the keys with
 * meta::CookTag and the ones the test lists - and any value a test did not give is absent.
 */
class CHandCatalogView final
{
public:
	using FValues = std::vector<std::pair<FString, std::vector<assets::STagValue>>>;


	struct SAsset
	{
		assets::SAssetId64 Id;
		FString Name;
		FValues Values;
		bool bSubAsset = false;
		FString PrimaryName;   // empty: its Name, as a real view has it
	};


	// One value of each kind that has no maker in STagValue.
	[[nodiscard]] static assets::STagValue Enum (uint64 Number) { return Bits(assets::ETagType::Enum, Number); }

	[[nodiscard]] static assets::STagValue Ref (assets::SAssetId64 Id)
	{
		return Bits(assets::ETagType::AssetRef, Id.Value);
	}

	// Type's table, which AddAsset makes too: a type with cooked keys and no asset has one. Listed: what Cook.CookedTags adds.
	void AddType (reflect::TypeId Type, std::initializer_list<FStringView> Listed = {})
	{
		STable& table = Types[Type];
		for (const FStringView key : Listed)
		{
			table.Listed.emplace_back(key);
		}
	}

	void AddAsset (reflect::TypeId Type, SAsset Asset) { Types[Type].Rows.push_back(std::move(Asset)); }

	// A shipped table and its row type; the table asset itself is AddAsset's. A row type whose rows are cooked has a type table
	// too, without assets, which says which of its keys are.
	void AddTable (assets::SAssetId64 Owner, reflect::TypeId RowType)
	{
		Tables[Owner.Value].RowType = RowType;
		if (CooksRows(RowType))
		{
			AddType(RowType);
		}
	}

	void AddRow (assets::SAssetId64 Owner, FStringView Key, FValues Values, uint64 RowId = 0u)
	{
		SAsset row {
			assets::SAssetId64 { RowId != 0u ? RowId : assets::MakeRowId(Key) }, FString(Key), std::move(Values)
		};
		Tables[Owner.Value].Rows.push_back(std::move(row));
	}

	// The view of everything added so far, which this owns. Call it again after an addition.
	[[nodiscard]] const assets::SCatalogView& Finish ()
	{
		Strings.clear();
		Columns.clear();
		ColumnSpans.clear();
		TypeTables.clear();
		RowTables.clear();
		for (auto& [type, table] : Types)
		{
			TypeTables.push_back(Write(type, table, true));
		}
		std::sort(
			TypeTables.begin(), TypeTables.end(), [] (const assets::SCatalogTable& A, const assets::SCatalogTable& B)
		{
			return assets::GetTypeName(A.Type) < assets::GetTypeName(B.Type);
		});
		for (auto& [owner, table] : Tables)
		{
			const bool bColumns = CooksRows(table.RowType);
			assets::SCatalogTable& written = RowTables.emplace_back(Write(table.RowType, table, bColumns));
			written.Owner = assets::SAssetId64 { owner };
			written.bRowColumns = bColumns;
		}
		View = assets::SCatalogView { TypeTables, RowTables, Strings, View.Revision + 1u };
		return View;
	}

private:
	struct STable
	{
		std::vector<SAsset> Rows;
		std::vector<FString> Listed;
		reflect::TypeId RowType = reflect::InvalidTypeId;
		// What the view's spans point into.
		std::vector<uint64> Ids;
		std::vector<uint64> Subs;
		std::vector<assets::SCatalogKeyId> KeyIds;
	};


	struct SColumn
	{
		FString Name;
		std::vector<uint64> Cells;
		std::vector<uint64> Present;
		std::vector<uint32> Ranges;
		std::vector<uint64> Pool;
	};


	std::map<reflect::TypeId, STable> Types;
	std::map<uint64, STable> Tables;
	std::vector<std::vector<std::unique_ptr<SColumn>>> Columns;
	std::vector<std::unique_ptr<std::vector<assets::SCatalogColumn>>> ColumnSpans;
	std::vector<assets::SCatalogTable> TypeTables;
	std::vector<assets::SCatalogTable> RowTables;
	std::vector<char> Strings;
	assets::SCatalogView View;

	[[nodiscard]] static bool CooksRows (reflect::TypeId RowType)
	{
		const reflect::STypeInfo* info = reflect::CTypeRegistry::Get().Get(RowType);
		return info != nullptr && reflect::HasAnyFlags(info->Flags, reflect::EFieldFlags::CookRowTags);
	}

	[[nodiscard]] static assets::STagValue Bits (assets::ETagType Type, uint64 Number)
	{
		assets::STagValue value;
		value.Type = Type;
		value.Bits = Number;
		return value;
	}

	[[nodiscard]] uint64 WriteString (FStringView Text)
	{
		const uint64 offset = Strings.size();
		const uint32 length = Text.Len();
		Strings.resize(Strings.size() + sizeof(length) + length);
		std::memcpy(Strings.data() + offset, &length, sizeof(length));
		std::memcpy(Strings.data() + offset + sizeof(length), Text.GetData(), length);
		return offset;
	}

	[[nodiscard]] uint64 WriteCell (assets::ETagType Type, const assets::STagValue& Value)
	{
		if (Type != assets::ETagType::Name && Type != assets::ETagType::String)
		{
			return Value.Bits;
		}
		const uint64 raw = WriteString(Value.Text);
		return raw | WriteString(Value.Text.FoldCase()) << 32u;
	}

	[[nodiscard]] assets::SCatalogTable Write (reflect::TypeId Type, STable& Table, bool bColumns)
	{
		std::sort(Table.Rows.begin(), Table.Rows.end(), [] (const SAsset& A, const SAsset& B) { return A.Id < B.Id; });
		Table.Ids.clear();
		Table.KeyIds.clear();
		Table.Subs.assign((Table.Rows.size() + 63u) / 64u, 0u);
		for (const SAsset& row : Table.Rows)
		{
			Table.Subs[Table.Ids.size() / 64u] |= uint64(row.bSubAsset ? 1u : 0u) << (Table.Ids.size() % 64u);
			Table.Ids.push_back(row.Id.Value);
			if (Table.RowType != reflect::InvalidTypeId && assets::MakeRowId(row.Name) != row.Id.Value)
			{
				Table.KeyIds.push_back({ assets::MakeRowId(row.Name), row.Id.Value });
			}
		}
		std::sort(
			Table.KeyIds.begin(), Table.KeyIds.end(),
			[] (const assets::SCatalogKeyId& A, const assets::SCatalogKeyId& B) { return A.KeyHash < B.KeyHash; });

		std::vector<std::unique_ptr<SColumn>>& columns = Columns.emplace_back();
		std::vector<assets::SCatalogColumn>& spans =
			*ColumnSpans.emplace_back(std::make_unique<std::vector<assets::SCatalogColumn>>());
		const auto add = [&] (FStringView Name, assets::ETagType KeyType, bool bMulti, auto&& ReadValues)
		{
			SColumn& column = *columns.emplace_back(std::make_unique<SColumn>());
			column.Name = FString(Name);
			column.Present.assign((Table.Rows.size() + 63u) / 64u, 0u);
			column.Ranges.push_back(0u);
			for (size_t row = 0u; row < Table.Rows.size(); ++row)
			{
				const std::vector<assets::STagValue> values = ReadValues(Table.Rows[row]);
				column.Cells.push_back(values.empty() ? 0u : WriteCell(KeyType, values.front()));
				column.Present[row / 64u] |= uint64(values.empty() ? 0u : 1u) << (row % 64u);
				for (size_t i = 0u; i < values.size(); ++i)
				{
					column.Pool.push_back(i == 0u ? column.Cells.back() : WriteCell(KeyType, values[i]));
				}
				column.Ranges.push_back(static_cast<uint32>(column.Pool.size()));
			}
			spans.push_back({
				column.Name.View(), KeyType, bMulti, column.Cells, column.Present,
				bMulti ? std::span<const uint32>(column.Ranges) : std::span<const uint32>(),
				bMulti ? std::span<const uint64>(column.Pool) : std::span<const uint64>()
			});
		};
		const auto text = [] (const FString& Text)
		{
			return Text.IsEmpty()
				? std::vector<assets::STagValue>()
				: std::vector<assets::STagValue> { assets::STagValue::FromName(Text) };
		};
		const auto find = [] (FStringView Key)
		{
			return [Key] (const SAsset& Row)
			{
				const auto it = std::find_if(
					Row.Values.begin(), Row.Values.end(), [Key] (const auto& Value) { return Value.first == Key; });
				return it != Row.Values.end() ? it->second : std::vector<assets::STagValue>();
			};
		};
		if (bColumns)
		{
			add("$Name", assets::ETagType::Name, false, [&] (const SAsset& Row) { return text(Row.Name); });
			if (Table.RowType == reflect::InvalidTypeId
				&& !assets::GetPrimaryAlias(assets::GetDefaultAssetType(Type), Type).IsEmpty())
			{
				add("$PrimaryName", assets::ETagType::Name, false,
					[&] (const SAsset& Row) { return text(Row.PrimaryName.IsEmpty() ? Row.Name : Row.PrimaryName); });
			}
			for (const reflect::STagKeyInfo& key : assets::GetTagKeys(Type))
			{
				if (HasAnyFlags(key.Flags, assets::ETagFlags::CookTag)
					|| std::find(Table.Listed.begin(), Table.Listed.end(), key.Name) != Table.Listed.end())
				{
					add(key.Name, key.Type, HasAnyFlags(key.Flags, assets::ETagFlags::MultiValue), find(key.Name));
				}
			}
			if (std::find(Table.Listed.begin(), Table.Listed.end(), FStringView("$Labels")) != Table.Listed.end())
			{
				add("$Labels", assets::ETagType::Name, true, find("$Labels"));
			}
		}
		assets::SCatalogTable written;
		written.Type = Type;
		written.Ids = Table.Ids;
		written.SubAssets = Table.Subs;
		written.Columns = spans;
		written.KeyIds = Table.KeyIds;
		return written;
	}
};
}
