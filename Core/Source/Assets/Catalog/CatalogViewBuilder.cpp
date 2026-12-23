#include "Assets/Catalog/CatalogViewBuilder.h"

#include <algorithm>
#include <cstring>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "Asserts.h"
#include "Assets/AssetTypes.h"
#include "Assets/Cook/CookMembers.h"
#include "Assets/Pipeline/Rules.h"
#include "Assets/Registry/QueryEngine.h"
#include "Assets/Registry/RegistryTables.h"
#include "Assets/Registry/RegistryView.h"
#include "Hash/StableHash.h"
#include "Reflect/TypeRegistry.h"


namespace frt::assets
{
namespace
{
constexpr uint32 NoOffset = ~0u;

[[nodiscard]] bool IsRowType (reflect::TypeId Type) noexcept
{
	const reflect::STypeInfo* info = reflect::CTypeRegistry::Get().Get(Type);
	return info != nullptr && info->Role == reflect::ETypeRole::TableRow;
}

[[nodiscard]] bool CooksRows (reflect::TypeId Type) noexcept
{
	const reflect::STypeInfo* info = reflect::CTypeRegistry::Get().Get(Type);
	return info != nullptr && HasAnyFlags(info->Flags, reflect::EFieldFlags::CookRowTags);
}

[[nodiscard]] bool IsReferenceKey (ETagType Type) noexcept
{
	return Type == ETagType::AssetRef || Type == ETagType::RowRef;
}

[[nodiscard]] bool IsTextKey (ETagType Type) noexcept
{
	return Type == ETagType::Name || Type == ETagType::String;
}

/**
 * The row type of a shipped table: its first row's. A table without rows has none that the registry's sub-entries tell, so
 * this must return the row type the table was read with once the registry stores it.
 */
[[nodiscard]] reflect::TypeId GetTableRowType (const SRegistryTables& Tables, uint32 AssetRow) noexcept
{
	const uint32 first = Tables.Assets.FirstSub[AssetRow];
	for (uint32 i = 0u; i < Tables.Assets.NumSubs[AssetRow]; ++i)
	{
		if (!Tables.Names.Get(Tables.SubEntries.Key[first + i]).Contains(':'))
		{
			return Tables.SubEntries.Type[first + i];
		}
	}
	return reflect::InvalidTypeId;
}

/**
 * The NAMES id of a record's primary name, InvalidRow for a record without one: what the primary directory lists it under. It
 * must be what every other place calls the record (the registry's one function for it, once there is one).
 */
[[nodiscard]] uint32 GetPrimaryNameId (const SRegistryTables& Tables, uint32 AssetRow) noexcept
{
	const uint32 entry = FindPrimaryEntry(Tables, AssetRow);
	return entry != InvalidRow ? Tables.Primaries.Name[entry] : InvalidRow;
}

// A row to be: an asset (or a table's row) and where the registry has it.
struct SRow
{
	uint64 Id = 0u;
	uint64 File = 0u;
	uint32 Asset = InvalidRow;             // the ASSETS row of its file's record
	uint32 Sub = InvalidRow;               // its SUBENTRY row
};

class CViewBuilder
{
public:
	CViewBuilder (const CRegistryView& InView, CCookMembers& InMembers, const SCookedKeys& InKeys, SCatalogViewData& InOut)
		: View(InView)
		, Tables(GetTables(InView))
		, Members(InMembers)
		, Keys(InKeys)
		, Out(InOut)
	{
	}

	void BuildAll (std::vector<std::pair<uint64, uint64>> Aliases)
	{
		const uint32 typeTables = Out.TypeTablesBuilt;
		const uint32 rowTables = Out.RowTablesBuilt;
		Out = SCatalogViewData {};
		Out.TypeTablesBuilt = typeTables;
		Out.RowTablesBuilt = rowTables;
		Out.Aliases = std::move(Aliases);

		View.ForEachRecord([this] (SRecordId File)
		{
			// Of two files with one GUID the one its id finds, as Update takes it: the ids of the other are not its own.
			if (const std::optional<SRecordId> found = View.Find(SAssetId64 { Tables.Assets.AssetId64[File.Value] }); found && found->Value == File.Value)
			{
				AddFile(File);
			}
		});
		std::vector<reflect::TypeId> types;
		for (uint32 t = 0u; t < Keys.Types.size(); ++t)
		{
			if (!Keys.Types[t].IsEmpty())
			{
				types.push_back(static_cast<reflect::TypeId>(t));
			}
		}
		for (const auto& [type, rows] : TypeRows)
		{
			if (type >= Keys.Types.size() || Keys.Types[type].IsEmpty())
			{
				types.push_back(type);
			}
		}
		std::sort(types.begin(), types.end(), IsNameLess);
		for (const reflect::TypeId type : types)
		{
			MakeTypeTable(type, Out.Types.emplace_back());
		}
		std::sort(TableAssets.begin(), TableAssets.end(), [] (const SRow& A, const SRow& B) { return A.Id < B.Id; });
		for (const SRow& table : TableAssets)
		{
			MakeRowTable(table, Out.Rows.emplace_back());
		}
		Out.WholeStringBytes = Out.Strings.size();
		SortErrors();
		Finish();
	}

	void Update (std::span<const SAssetId64> ChangedFiles)
	{
		std::unordered_set<uint64> changed;
		for (const SAssetId64 id : ChangedFiles)
		{
			changed.insert(id.Value);
		}
		std::erase_if(Out.Errors, [&changed] (const SCatalogViewData::SError& Error) { return changed.contains(Error.File.Value); });
		for (const uint64 id : changed)
		{
			if (const std::optional<SRecordId> record = View.Find(SAssetId64 { id }); record && !record->IsSubEntry())
			{
				AddFile(*record);
			}
		}
		// The types that a changed file has assets of now, and those it had.
		bool bTouched = false;
		const auto isChanged = [&changed] (uint64 File) { return changed.contains(File); };
		std::vector<SCatalogTableData> types;
		for (SCatalogTableData& table : Out.Types)
		{
			const auto rows = TypeRows.find(table.Type);
			const bool bHad = std::any_of(table.Files.begin(), table.Files.end(), isChanged);
			if (rows == TypeRows.end() && !bHad)
			{
				types.push_back(std::move(table));
				continue;
			}
			bTouched = true;
			std::vector<SRow>& now = TypeRows[table.Type];
			for (size_t i = 0u; i < table.Ids.size(); ++i)
			{
				if (!isChanged(table.Files[i]))
				{
					now.push_back(FindRow(table.Ids[i], table.Files[i]));
				}
			}
			const bool bKeeps = !now.empty() || (table.Type < Keys.Types.size() && !Keys.Types[table.Type].IsEmpty());
			if (bKeeps)
			{
				MakeTypeTable(table.Type, types.emplace_back());
			}
			TypeRows.erase(table.Type);
		}
		std::vector<reflect::TypeId> added;    // types with no table so far
		for (const auto& [type, rows] : TypeRows)
		{
			added.push_back(type);
		}
		for (const reflect::TypeId type : added)
		{
			bTouched = true;
			MakeTypeTable(type, types.emplace_back());
		}
		std::sort(types.begin(), types.end(), [] (const SCatalogTableData& A, const SCatalogTableData& B) { return IsNameLess(A.Type, B.Type); });
		Out.Types = std::move(types);

		bTouched = std::erase_if(Out.Rows, [&] (const SCatalogTableData& Table) { return isChanged(Table.Owner.Value); }) != 0u || bTouched;
		for (const SRow& table : TableAssets)
		{
			MakeRowTable(table, Out.Rows.emplace_back());
		}
		std::sort(Out.Rows.begin(), Out.Rows.end(), [] (const SCatalogTableData& A, const SCatalogTableData& B) { return A.Owner < B.Owner; });
		SortErrors();
		if (bTouched || !TableAssets.empty())
		{
			Finish();
		}
	}

	// The aliases that lead to another id, as the registry resolves them now.
	[[nodiscard]] static std::vector<std::pair<uint64, uint64>> CollectAliases (const CRegistryView& View)
	{
		const SRegistryTables& tables = GetTables(View);
		std::vector<std::pair<uint64, uint64>> aliases;
		const auto add = [&] (const SAssetId& Alias)
		{
			const std::optional<SRecordId> target = View.Find(Alias);
			const uint64 id = MakeAssetId64(Alias).Value;
			const uint64 canonical = target ? GetId64(tables, *target) : 0u;
			if (canonical != 0u && canonical != id)
			{
				aliases.emplace_back(id, canonical);
			}
			return target;
		};
		for (uint32 i = 0u; i < tables.AliasEntries.Size(); ++i)
		{
			const SAliasEntry& entry = tables.AliasEntries[i];
			if (entry.Record == InvalidRow)
			{
				continue;
			}
			const std::optional<SRecordId> target = add(entry.Id);
			if (entry.Id.SubId != 0u || !target || target->IsSubEntry())
			{
				continue;
			}
			// A whole asset under another GUID: its sub-assets and rows too.
			const uint32 first = tables.Assets.FirstSub[target->Value];
			for (uint32 sub = 0u; sub < tables.Assets.NumSubs[target->Value]; ++sub)
			{
				(void)add(SAssetId { entry.Id.Guid, tables.SubEntries.SubId[first + sub] });
			}
		}
		std::sort(aliases.begin(), aliases.end());
		aliases.erase(std::unique(aliases.begin(), aliases.end()), aliases.end());
		return aliases;
	}

private:
	const CRegistryView& View;
	const SRegistryTables& Tables;
	CCookMembers& Members;
	const SCookedKeys& Keys;
	SCatalogViewData& Out;
	std::unordered_map<reflect::TypeId, std::vector<SRow>> TypeRows;   // the shipped assets of the files visited
	std::vector<SRow> TableAssets;                                     // the tables among them

	[[nodiscard]] static bool IsNameLess (reflect::TypeId A, reflect::TypeId B) noexcept { return GetTypeName(A) < GetTypeName(B); }

	[[nodiscard]] static uint64 GetId64 (const SRegistryTables& Tables, SRecordId Record) noexcept
	{
		return Record.IsSubEntry() ? Tables.SubEntries.AssetId64[Record.Value & ~SubEntryBit] : Tables.Assets.AssetId64[Record.Value];
	}

	[[nodiscard]] SRow FindRow (uint64 Id, uint64 File) const
	{
		const std::optional<SRecordId> record = View.Find(SAssetId64 { Id });
		frt_assert(record);   // its file did not change, so the record is the one the last build saw
		return MakeRow(*record, Id, File);
	}

	[[nodiscard]] SRow MakeRow (SRecordId Record, uint64 Id, uint64 File) const noexcept
	{
		SRow row { Id, File, Record.Value };
		if (Record.IsSubEntry())
		{
			row.Sub = Record.Value & ~SubEntryBit;
			row.Asset = Tables.SubEntries.Owner[row.Sub];
		}
		return row;
	}

	// ---- Records ----

	void AddFile (SRecordId File)
	{
		const uint64 fileId = Tables.Assets.AssetId64[File.Value];
		Members.VisitFile(File, [&] (SCookMember& Member)
		{
			if (Member.Membership != ECookMembership::Member && Member.Membership != ECookMembership::Unavailable)
			{
				return;
			}
			const SAssetData& data = Member.Data;
			if (data.AssetType != GetDefaultAssetType(data.Type))
			{
				// One table holds one asset type. Only a record whose type's module is not here has another one: the registry
				// files it under frt.Unknown, or under what is left of the type, until the module comes.
				frt_assert(data.Type == reflect::core_types::Get().Unknown || !IsBoundRecordType(data.Type));
				AddError(fileId, data.MountPath, "its type is not registered in this process");
				return;
			}
			if (HasAnyFlags(data.Flags, ERecordFlags::TagsPending))
			{
				AddError(fileId, data.MountPath, "its computed tags are still pending");
			}
			const SRow row = MakeRow(data.Record, data.Id64.Value, fileId);
			TypeRows[data.Type].push_back(row);
			if (data.AssetType == EAssetTypeIndex::DataTable && row.Sub == InvalidRow)
			{
				TableAssets.push_back(row);
			}
		});
	}

	void AddError (uint64 File, FStringView MountPath, FStringView Why)
	{
		SDiagnostic& error = Out.Errors.emplace_back(SCatalogViewData::SError { SAssetId64 { File }, SDiagnostic {} }).Diagnostic;
		error.Severity = ESeverity::Error;
		error.Subject = FString(MountPath);
		error.Message = FString::Format("{} cannot go into the runtime queries' view: {}", MountPath, Why);
	}

	// Not in the order the files were visited in, which a compaction and a restart change.
	void SortErrors ()
	{
		std::sort(Out.Errors.begin(), Out.Errors.end(), [] (const SCatalogViewData::SError& A, const SCatalogViewData::SError& B)
		{
			return A.Diagnostic.Subject != B.Diagnostic.Subject ? A.Diagnostic.Subject < B.Diagnostic.Subject : A.Diagnostic.Message < B.Diagnostic.Message;
		});
	}

	// ---- Text ----

	[[nodiscard]] bool HoldsText (uint32 Offset, FStringView Text) const noexcept
	{
		uint32 length = 0u;
		std::memcpy(&length, Out.Strings.data() + Offset, sizeof(length));
		return length == Text.Len() && std::memcmp(Out.Strings.data() + Offset + sizeof(length), Text.GetData(), length) == 0;
	}

	void GrowInterned ()
	{
		std::vector<SCatalogViewData::SInterned> old = std::move(Out.Interned);
		Out.Interned.assign((std::max)(size_t(256u), old.size() * 2u), { 0u, NoOffset });
		for (const SCatalogViewData::SInterned& entry : old)
		{
			if (entry.Offset != NoOffset)
			{
				size_t slot = entry.Hash & (Out.Interned.size() - 1u);
				while (Out.Interned[slot].Offset != NoOffset)
				{
					slot = (slot + 1u) & (Out.Interned.size() - 1u);
				}
				Out.Interned[slot] = entry;
			}
		}
	}

	// The offset of Text in Strings, where each text is held once.
	[[nodiscard]] uint32 InternText (FStringView Text)
	{
		if (Out.InternedCount * 2u >= Out.Interned.size())
		{
			GrowInterned();
		}
		const uint64 hash = hash::Xxh3_64(Text);
		size_t slot = hash & (Out.Interned.size() - 1u);
		for (; Out.Interned[slot].Offset != NoOffset; slot = (slot + 1u) & (Out.Interned.size() - 1u))
		{
			if (Out.Interned[slot].Hash == hash && HoldsText(Out.Interned[slot].Offset, Text))
			{
				return Out.Interned[slot].Offset;
			}
		}
		const size_t offset = Out.Strings.size();
		const uint32 length = Text.Len();
		frt_assert(offset + sizeof(length) + length < NoOffset);   // offsets are 32 bits
		Out.Strings.resize(offset + sizeof(length) + length);
		std::memcpy(Out.Strings.data() + offset, &length, sizeof(length));
		std::memcpy(Out.Strings.data() + offset + sizeof(length), Text.GetData(), length);
		Out.Interned[slot] = { hash, static_cast<uint32>(offset) };
		++Out.InternedCount;
		return static_cast<uint32>(offset);
	}

	[[nodiscard]] uint64 MakeTextCell (FStringView Raw, FStringView Folded)
	{
		const uint32 raw = InternText(Raw);
		return static_cast<uint64>(raw) | static_cast<uint64>(InternText(Folded)) << 32u;
	}

	[[nodiscard]] uint64 MakeNameCell (uint32 Name) { return MakeTextCell(Tables.Names.Get(Name), Tables.Names.GetFolded(Name)); }

	// ---- Columns ----

	[[nodiscard]] static SCatalogColumnData& AddColumn (SCatalogTableData& Table, FStringView Name, ETagType Type, bool bMultiValue)
	{
		SCatalogColumnData& column = Table.Columns.emplace_back();
		column.Name = FString(Name);
		column.Type = Type;
		column.bMultiValue = bMultiValue;
		column.Cells.assign(Table.Ids.size(), 0u);
		column.Present.assign((Table.Ids.size() + 63u) / 64u, 0u);
		if (bMultiValue)
		{
			column.Ranges.assign(1u, 0u);
			column.Ranges.reserve(Table.Ids.size() + 1u);
		}
		return column;
	}

	static void SetCell (SCatalogColumnData& Column, size_t Row, uint64 Cell) noexcept
	{
		Column.Cells[Row] = Cell;
		Column.Present[Row / 64u] |= uint64(1u) << (Row % 64u);
	}

	// A stored tag's value as a cell: text as offsets, a reference as the id its target has now.
	[[nodiscard]] uint64 MakeCell (ETagType Type, uint64 Bits)
	{
		if (Type == ETagType::Name)
		{
			return MakeNameCell(static_cast<uint32>(Bits));
		}
		if (Type == ETagType::String)
		{
			return MakeTextCell(Tables.Strings.Get(static_cast<uint32>(Bits)), Tables.Strings.GetFolded(static_cast<uint32>(Bits)));
		}
		if (IsReferenceKey(Type))
		{
			const auto it = std::lower_bound(Out.Aliases.begin(), Out.Aliases.end(), std::pair<uint64, uint64>(Bits, 0u));
			return it != Out.Aliases.end() && it->first == Bits ? it->second : Bits;
		}
		return Bits;
	}

	void AddKeyColumn (SCatalogTableData& Table, const SCookedKey& Key, std::span<const SRow> Rows)
	{
		SCatalogColumnData& column = AddColumn(Table, Key.Name, Key.Type, Key.bMultiValue);
		const CTypeTable* stored = Table.Type < Tables.Types.size() && Tables.Types[Table.Type].Type == Table.Type ? &Tables.Types[Table.Type] : nullptr;
		uint32 key = InvalidRow;
		for (uint32 k = 0u; stored != nullptr && k < stored->Keys.size(); ++k)
		{
			if (Tables.Names.Get(stored->Keys[k].NameId) == Key.Name && stored->Keys[k].Type == Key.Type
				&& HasAnyFlags(stored->Keys[k].Flags, ETagFlags::MultiValue) == Key.bMultiValue)
			{
				key = k;
			}
		}
		for (size_t row = 0u; row < Rows.size(); ++row)
		{
			const uint32 typeRow = Rows[row].Sub != InvalidRow ? Tables.SubEntries.TypeRow[Rows[row].Sub] : Tables.Assets.TypeRow[Rows[row].Asset];
			if (key != InvalidRow && typeRow != InvalidRow && stored->Columns[key].PresentBits.Test(typeRow))
			{
				const STagColumn& values = stored->Columns[key];
				SetCell(column, row, MakeCell(Key.Type, values.Values[typeRow]));
				if (Key.bMultiValue)
				{
					const SPoolRange range = values.MultiRanges[typeRow];
					for (uint32 i = 0u; i < range.Count; ++i)
					{
						column.Pool.push_back(MakeCell(Key.Type, values.Multi[range.Begin + i]));
					}
				}
			}
			if (Key.bMultiValue)
			{
				column.Ranges.push_back(static_cast<uint32>(column.Pool.size()));
			}
		}
	}

	// The labels of the row's file, which its sub-assets and rows have too.
	void AddLabelsColumn (SCatalogTableData& Table, std::span<const SRow> Rows)
	{
		SCatalogColumnData& column = AddColumn(Table, GetSystemColumnName(ESystemColumn::Labels), ETagType::Name, true);
		for (size_t row = 0u; row < Rows.size(); ++row)
		{
			const SPoolRange range = Tables.Assets.Labels[Rows[row].Asset];
			for (uint32 i = 0u; i < range.Count; ++i)
			{
				column.Pool.push_back(MakeNameCell(Tables.Labels[range.Begin + i] & ~RuleLabelBit));
			}
			if (range.Count != 0u)
			{
				SetCell(column, row, column.Pool[column.Pool.size() - range.Count]);
			}
			column.Ranges.push_back(static_cast<uint32>(column.Pool.size()));
		}
	}

	// $Name, $PrimaryName where the type's assets have one, the type's cooked keys, $Labels where listed.
	void AddColumns (SCatalogTableData& Table, std::span<const SRow> Rows)
	{
		SCatalogColumnData& name = AddColumn(Table, GetSystemColumnName(ESystemColumn::Name), ETagType::Name, false);
		for (size_t row = 0u; row < Rows.size(); ++row)
		{
			SetCell(name, row, MakeNameCell(Rows[row].Sub != InvalidRow ? Tables.SubEntries.Key[Rows[row].Sub] : Tables.Assets.Name[Rows[row].Asset]));
		}
		if (Table.Type >= Keys.Types.size())
		{
			return;
		}
		const SCookedKeys::SType& keys = Keys.Types[Table.Type];
		if (keys.bPrimary)
		{
			SCatalogColumnData& primary = AddColumn(Table, GetSystemColumnName(ESystemColumn::PrimaryName), ETagType::Name, false);
			for (size_t row = 0u; row < Rows.size(); ++row)
			{
				const uint32 id = Rows[row].Sub == InvalidRow ? GetPrimaryNameId(Tables, Rows[row].Asset) : InvalidRow;
				if (id != InvalidRow)
				{
					SetCell(primary, row, MakeNameCell(id));
				}
			}
		}
		for (const SCookedKey& key : keys.Keys)
		{
			AddKeyColumn(Table, key, Rows);
		}
		if (keys.bLabels)
		{
			AddLabelsColumn(Table, Rows);
		}
	}

	// ---- Tables ----

	void MakeTypeTable (reflect::TypeId Type, SCatalogTableData& Table)
	{
		std::vector<SRow>& rows = TypeRows[Type];
		std::sort(rows.begin(), rows.end(), [] (const SRow& A, const SRow& B) { return A.Id < B.Id; });
		Table.Type = Type;
		Table.SubAssets.assign((rows.size() + 63u) / 64u, 0u);
		Table.Ids.reserve(rows.size());
		Table.Files.reserve(rows.size());
		for (const SRow& row : rows)
		{
			if (row.Sub != InvalidRow)
			{
				Table.SubAssets[Table.Ids.size() / 64u] |= uint64(1u) << (Table.Ids.size() % 64u);
			}
			Table.Ids.push_back(row.Id);
			Table.Files.push_back(row.File);
		}
		AddColumns(Table, rows);
		++Out.TypeTablesBuilt;
	}

	void MakeRowTable (const SRow& Asset, SCatalogTableData& Table)
	{
		Table.Type = GetTableRowType(Tables, Asset.Asset);
		Table.Owner = SAssetId64 { Asset.Id };
		Table.bRowColumns = CooksRows(Table.Type);
		std::vector<SRow> rows;
		const uint32 first = Tables.Assets.FirstSub[Asset.Asset];
		for (uint32 sub = first; sub < first + Tables.Assets.NumSubs[Asset.Asset]; ++sub)
		{
			const FStringView key = Tables.Names.Get(Tables.SubEntries.Key[sub]);
			if (key.IsEmpty() || key.Contains(':'))
			{
				continue;   // an imported sub-asset's label: no row
			}
			if (HasAnyFlags(Tables.SubEntries.Flags[sub], ERecordFlags::TagsPending))
			{
				AddError(Asset.Id, FString::Format("{}#{}", Tables.Paths.Get(Tables.Files.Path[Tables.Assets.File[Asset.Asset]]), key),
					"its computed tags are still pending");
			}
			rows.push_back({ Tables.SubEntries.SubId[sub], Asset.Id, Asset.Asset, sub });
			if (IsUnderivedRow(key, Tables.SubEntries.SubId[sub]))
			{
				Table.KeyIds.push_back({ MakeRowId(key), Tables.SubEntries.SubId[sub] });
			}
		}
		std::sort(rows.begin(), rows.end(), [] (const SRow& A, const SRow& B) { return A.Id < B.Id; });
		std::sort(Table.KeyIds.begin(), Table.KeyIds.end(), [] (const SCatalogKeyId& A, const SCatalogKeyId& B) { return A.KeyHash < B.KeyHash; });
		Table.Ids.reserve(rows.size());
		for (const SRow& row : rows)
		{
			Table.Ids.push_back(row.Id);
		}
		if (Table.bRowColumns)
		{
			AddColumns(Table, rows);
		}
		++Out.RowTablesBuilt;
	}

	void Finish ()
	{
		Out.ViewColumns.clear();
		Out.ViewColumns.reserve(Out.Types.size() + Out.Rows.size());
		Out.ViewTypes.clear();
		Out.ViewRows.clear();
		const auto add = [this] (const SCatalogTableData& Table, std::vector<SCatalogTable>& To)
		{
			std::vector<SCatalogColumn>& columns = Out.ViewColumns.emplace_back();
			columns.reserve(Table.Columns.size());
			for (const SCatalogColumnData& column : Table.Columns)
			{
				columns.push_back({ column.Name.View(), column.Type, column.bMultiValue, column.Cells, column.Present, column.Ranges, column.Pool });
			}
			To.push_back({ Table.Type, Table.Owner, Table.bRowColumns, Table.Ids, Table.SubAssets, columns, Table.KeyIds });
		};
		for (const SCatalogTableData& table : Out.Types)
		{
			add(table, Out.ViewTypes);
		}
		for (const SCatalogTableData& table : Out.Rows)
		{
			add(table, Out.ViewRows);
		}
		Out.View = SCatalogView { Out.ViewTypes, Out.ViewRows, Out.Strings, View.GetRevision() };
	}
};
}


SCookedKeys MakeCookedKeys (std::span<const SCookedTagsList> Listed)
{
	const reflect::CTypeRegistry& registry = reflect::CTypeRegistry::Get();
	SCookedKeys out;
	out.Types.resize(registry.GetCount());
	for (uint32 t = 0u; t < out.Types.size(); ++t)
	{
		const reflect::TypeId type = static_cast<reflect::TypeId>(t);
		SCookedKeys::SType& keys = out.Types[t];
		keys.bBound = IsBoundRecordType(type);
		keys.bRowTags = keys.bBound && IsRowType(type) && CooksRows(type);
		if (!keys.bBound || (IsRowType(type) && !keys.bRowTags))
		{
			continue;
		}
		keys.bPrimary = !IsRowType(type) && !GetPrimaryAlias(GetDefaultAssetType(type), type).IsEmpty();
		// The lists of the type and of its bases.
		std::vector<const SCookedTagsList*> lists;
		uint32 depth = 0u;
		for (reflect::TypeId base = type; base != reflect::InvalidTypeId && depth < out.Types.size(); ++depth)
		{
			for (const SCookedTagsList& list : Listed)
			{
				if (list.Type == base)
				{
					lists.push_back(&list);
				}
			}
			const reflect::STypeInfo* info = registry.Get(base);
			base = info != nullptr ? info->Base : reflect::InvalidTypeId;
		}
		const auto isListed = [&lists] (FStringView Name)
		{
			return std::any_of(lists.begin(), lists.end(),
				[Name] (const SCookedTagsList* List) { return std::find(List->Keys.begin(), List->Keys.end(), Name) != List->Keys.end(); });
		};
		for (const reflect::STagKeyInfo& key : GetTagKeys(type))
		{
			if (HasAnyFlags(key.Flags, ETagFlags::CookTag) || isListed(key.Name))
			{
				keys.Keys.push_back({ FString(key.Name), key.Type, HasAnyFlags(key.Flags, ETagFlags::MultiValue) });
			}
		}
		keys.bLabels = isListed(GetSystemColumnName(ESystemColumn::Labels));
	}
	return out;
}

void BuildCatalogView (const CRegistryView& View, CCookMembers& Members, const SCookedKeys& Keys, SCatalogViewData& Out)
{
	CViewBuilder(View, Members, Keys, Out).BuildAll(CViewBuilder::CollectAliases(View));
}

void UpdateCatalogView (const CRegistryView& View, CCookMembers& Members, const SCookedKeys& Keys, std::span<const SAssetId64> ChangedFiles,
	SCatalogViewData& InOut)
{
	std::vector<std::pair<uint64, uint64>> aliases = CViewBuilder::CollectAliases(View);
	CViewBuilder builder(View, Members, Keys, InOut);
	constexpr size_t SlackBytes = 64u * 1024u;
	if (aliases != InOut.Aliases || InOut.Strings.size() > InOut.WholeStringBytes * 2u + SlackBytes)
	{
		builder.BuildAll(std::move(aliases));
		return;
	}
	builder.Update(ChangedFiles);
}
}
