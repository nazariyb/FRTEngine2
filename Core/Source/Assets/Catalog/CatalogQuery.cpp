#include "Assets/Catalog/CatalogQuery.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <utility>

#include "Asserts.h"
#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetTypes.h"
#include "Assets/Catalog/Catalog.h"
#include "Assets/Registry/QueryEngine.h"
#include "Assets/Registry/QueryValues.h"
#include "Assets/Registry/RegistryTables.h"
#include "Diagnostics/Diagnostics.h"
#include "Reflect/TypeRegistry.h"


namespace frt::assets
{
using namespace query_values;


namespace
{
[[nodiscard]] FStringView ReadString (const SCatalogView& View, uint32 Offset) noexcept
{
	uint32 length = 0u;
	frt_assert(View.Strings.size() >= sizeof(length) && Offset <= View.Strings.size() - sizeof(length));
	std::memcpy(&length, View.Strings.data() + Offset, sizeof(length));
	return FStringView(View.Strings.data() + Offset + sizeof(length), length);
}

[[nodiscard]] bool TestBit (std::span<const uint64> Bits, uint32 Row) noexcept
{
	return (Bits[Row / 64u] >> (Row % 64u) & 1u) != 0u;
}

[[nodiscard]] bool IsRowType (reflect::TypeId Type) noexcept
{
	const reflect::STypeInfo* info = reflect::CTypeRegistry::Get().Get(Type);
	return info != nullptr && info->Role == reflect::ETypeRole::TableRow;
}

[[nodiscard]] bool CooksRows (reflect::TypeId Type) noexcept
{
	return HasAnyFlags(reflect::CTypeRegistry::Get().Get(Type)->Flags, reflect::EFieldFlags::CookRowTags);
}

// The engine's own types cook what a rule file lists for them; a project's say it in code.
[[nodiscard]] bool IsEngineType (reflect::TypeId Type) noexcept
{
	return GetTypeName(Type).StartsWith("frt.");
}

[[nodiscard]] STagValue ReadCell (const SCatalogView& View, const SCatalogColumn& Column, uint64 Cell)
{
	STagValue value;
	value.Type = Column.Type;
	if (Column.Type == ETagType::Name || Column.Type == ETagType::String)
	{
		value.Text = FString(GetCatalogText(View, Cell));
	}
	else
	{
		value.Bits = Cell;
	}
	return value;
}

[[nodiscard]] bool IsCooked (const SCatalogView& View, reflect::TypeId Type, FStringView Key) noexcept
{
	const SCatalogTable* table = FindCatalogTypeTable(View, Type);
	return table != nullptr && FindCatalogColumn(*table, Key) != nullptr;
}

// Whether Type is Base or derives from it.
[[nodiscard]] bool IsOfType (reflect::TypeId Type, reflect::TypeId Base) noexcept
{
	const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
	const reflect::STypeInfo* type = types.Get(Type);
	for (uint32 depth = 0u; type != nullptr && type->Id != Base && depth < types.GetCount(); ++depth)
	{
		type = types.Get(type->Base);
	}
	return type != nullptr && type->Id == Base;
}


// A shipped asset: its type's table, and its place there.
struct SShippedAsset
{
	const SCatalogTable* Table = nullptr;
	uint32 Row = 0u;
};


/**
 * The shipped asset with this canonical id, of the type Base or one derived from it if a Base is given. The view is asked and
 * never ICatalog::Find, which is the loader's: a dev catalog compares what the asset loads from after every later commit.
 */
[[nodiscard]] std::optional<SShippedAsset> FindShippedAsset (
	const SCatalogView& View,
	SAssetId64 Id,
	reflect::TypeId Base = reflect::InvalidTypeId) noexcept
{
	for (const SCatalogTable& table : View.Types)
	{
		if (Base != reflect::InvalidTypeId && !IsOfType(table.Type, Base))
		{
			continue;
		}
		if (const std::optional<uint32> row = FindCatalogRow(table, Id.Value))
		{
			return SShippedAsset { &table, *row };
		}
	}
	return std::nullopt;
}

// Why a key of a type is not in the view, and what to do about it. bSeveral: the query's scope has more types.
[[nodiscard]] FString DescribeUncooked (reflect::TypeId Type, FStringView Key, bool bSeveral)
{
	const FStringView type = GetTypeName(Type);
	const std::optional<uint32> key = FindTagKey(Type, Key);
	if (key && HasAnyFlags(GetTagKeys(Type)[*key].Flags, ETagFlags::EditorOnly))
	{
		return bSeveral
			? FString::Format(
				"`{}` of `{}` is EditorOnly, so a package does not have it: narrow the query with `OfType`", Key, type)
			: FString::Format("`{}` of `{}` is EditorOnly: a package does not have it", Key, type);
	}
	if (Key.StartsWith('$') || IsEngineType(Type))
	{
		return FString::Format(
			"`{}` is not cooked for `{}`: list it under `Cook.CookedTags`{}", Key, type,
			bSeveral ? ", or narrow the query with `OfType`" : "");
	}
	return FString::Format(
		"`{}` is not cooked for `{}`: {}", Key, type,
		bSeveral ? "cook it, or narrow the query with `OfType`" : "add `meta::CookTag`");
}

// What a package lacks that a system column reads; empty for the columns a runtime query may name.
[[nodiscard]] FStringLiteral GetMissingOfPackage (ESystemColumn Column) noexcept
{
	switch (Column)
	{
		case ESystemColumn::Path: return "paths to compare";
		case ESystemColumn::Folder: return "folders";
		case ESystemColumn::Size: return "source files";
		case ESystemColumn::ImportStatus: return "imports";
		case ESystemColumn::Problems: return "diagnostics";
		case ESystemColumn::Referencers:
		case ESystemColumn::Dependencies: return "reference graph";
		case ESystemColumn::CookRule: return "rule files";
		case ESystemColumn::Vcs: return "version control";
		case ESystemColumn::Type:
		case ESystemColumn::Name:
		case ESystemColumn::Labels:
		case ESystemColumn::Chunk:
		case ESystemColumn::PrimaryName: break;
	}
	return "";
}


// A comparison of one key, bound to a table's column by its name when the table is scanned.
struct SKeyTest : SCompiledTest
{
	FStringView Key;   // the type registry's or a system column's name
	ETagType KeyType = ETagType::None;
	std::optional<ESystemColumn> Column;   // the key is a system column
	bool bNegate = false;                  // WithoutLabel: the rows that fail the test, an absent value included
};


// One SAssetQuery (the root or an AnyOf alternative), compiled.
struct SCatalogNode
{
	std::vector<uint8> Allowed;                      // by TypeId: its and its ancestors' type terms, table terms and keys
	std::vector<uint8> Admitted;                     // STypeScope::Admitted
	std::vector<std::vector<SKeyTest>> TypeTests;    // by TypeId
	std::vector<SKeyTest> Tests;                     // of system columns
	std::vector<uint64> Ids;                         // assets named by id
	std::vector<std::pair<uint64, uint64>> RowIds;   // rows named by id, ascending: the table, the row
	std::vector<uint64> Tables;                      // `table:` terms, ascending
	std::vector<std::vector<SCatalogNode>> AnyOf;
	bool bHasIds = false;
	bool bHasTables = false;
};


struct SCatalogPlan
{
	SCatalogNode Root;
	bool bRows = false;
	bool bOnlySubAssets = false;   // Records SubAssets
	std::optional<ESystemColumn> OrderColumn;
	FString OrderKey;   // a tag key; empty for none
	bool bAscending = true;
};


// ---------------- Compiler ----------------


class CCatalogQueryCompiler
{
public:
	CCatalogQueryCompiler (const SCatalogView& InView, const ICatalog& InCatalog, SCatalogPlan& InPlan) noexcept
		: View(InView)
		, Catalog(InCatalog)
		, Plan(InPlan)
	{}

	bool Compile (const SAssetQuery& Query)
	{
		if (Plan.bRows && (Query.Records == ERecordScope::SubAssets || Query.Records == ERecordScope::All))
		{
			return Fail(0u, "QueryRows answers table rows alone: the query asks for other records too");
		}
		if (!Plan.bRows && (Query.Records == ERecordScope::Rows || Query.Records == ERecordScope::All))
		{
			return Fail(
				0u, "the query asks for table rows, which `QueryRows` answers: `Query` answers assets and sub-assets");
		}
		Plan.bOnlySubAssets = Query.Records == ERecordScope::SubAssets;

		STypeScope scope = MakeFullScope();
		for (uint32 t = 0u; t < scope.Types.size(); ++t)
		{
			const reflect::TypeId type = static_cast<reflect::TypeId>(t);
			scope.Types[t] = IsBoundRecordType(type) && IsRowType(type) == Plan.bRows ? 1u : 0u;
		}
		STypeScope rootScope;
		if (!CompileNode(Query, scope, 0u, Plan.Root, rootScope))
		{
			return false;
		}
		// Rows of a type that a hit could have, and that no package has rows of.
		const std::vector<uint8> reachable = GetReachable(Plan.Root);
		for (uint32 t = 0u; Plan.bRows && t < reachable.size(); ++t)
		{
			if (reachable[t] != 0u && !CooksRows(static_cast<reflect::TypeId>(t)))
			{
				return FailRows(0u, static_cast<reflect::TypeId>(t), HasSeveral(reachable));
			}
		}
		return !Query.Order || CompileOrder(*Query.Order, rootScope, reachable);
	}

	void FillError (SDiagnostic& Out) const
	{
		Out = SDiagnostic {};
		Out.Severity = ESeverity::Error;
		Out.Code = Code;
		Out.Line = 1u;
		Out.Column = Error.Column;
		Out.Message = Error.Message;
	}

private:
	const SCatalogView& View;
	const ICatalog& Catalog;
	SCatalogPlan& Plan;
	SQueryError Error;
	uint32 Code = 0u;


	// The shipped rows by an id of the whole asset space: the row's own, or the one its key alone would give (KeyIds).
	struct SRowIndex
	{
		uint32 Searches = 0u;
		std::unordered_map<uint64, SRowKey> Rows;   // from the second search on
	};


	mutable SRowIndex RowsById;
	mutable SRowIndex RowsByKeyId;

	bool Fail (uint32 Column, FString Message) { return Error.Set(Column, std::move(Message)); }

	// The query names something a package does not have.
	bool FailUncooked (uint32 Column, FString Message)
	{
		Code = Cook004;
		return Fail(Column, std::move(Message));
	}

	bool FailRows (uint32 Column, reflect::TypeId Type, bool bSeveral)
	{
		return FailUncooked(
			Column,
			FString::Format(
				"rows of `{}` are not cooked: add `meta::CookRowTags`{}", GetTypeName(Type),
				bSeveral ? ", or narrow the query with `OfType`" : ""));
	}

	[[nodiscard]] static bool IsQueryable (reflect::TypeId Type) { return IsBoundRecordType(Type); }

	// The types a record that passes the node can have: an alternative narrows them too.
	[[nodiscard]] static std::vector<uint8> GetReachable (const SCatalogNode& Node)
	{
		std::vector<uint8> types = Node.Allowed;
		for (const std::vector<SCatalogNode>& group : Node.AnyOf)
		{
			std::vector<uint8> any(types.size(), 0u);
			for (const SCatalogNode& alternative : group)
			{
				const std::vector<uint8> own = GetReachable(alternative);
				for (size_t t = 0u; t < any.size(); ++t)
				{
					any[t] |= own[t];
				}
			}
			for (size_t t = 0u; t < types.size(); ++t)
			{
				types[t] &= any[t];
			}
		}
		return types;
	}

	bool CompileNode (
		const SAssetQuery& Query,
		const STypeScope& Parent,
		uint32 Depth,
		SCatalogNode& Out,
		STypeScope& OutScope)
	{
		if (!CheckGroupDepth(Query, Depth, Error) || !CompileEditorScopes(Query))
		{
			return false;
		}
		STypeScope scope = Parent;
		SAssetTypeTerms assetTypes;   // a type table holds one asset type, its type's own: the scope says it all
		if (!CompileTypeTerms(Query.Types, IsQueryable, scope, assetTypes, nullptr, Error)
			|| !CheckKindOfTypes(Query, scope) || !CompileTables(Query, scope, Out))
		{
			return false;
		}
		OutScope = scope;
		Out.Allowed = scope.Types;
		Out.Admitted = scope.Admitted;
		Out.TypeTests.resize(scope.Types.size());

		for (const SQueryPredicate& predicate : Query.Predicates)
		{
			if (!CompilePredicate(predicate, scope, Out))
			{
				return false;
			}
		}
		for (const SQueryLabel& label : Query.Labels)
		{
			const FStringView column = GetSystemColumnName(ESystemColumn::Labels);
			if (!CheckCooked(label.Column, column, scope.Types, scope.bExplicit))
			{
				return false;
			}
			SKeyTest& test = Out.Tests.emplace_back();
			test.Op = EOp::Eq;
			test.Kind = EValueKind::Text;
			test.Values.Texts.push_back(Fold(label.Label.View()));
			test.Key = column;
			test.KeyType = ETagType::Name;
			test.Column = ESystemColumn::Labels;
			test.bNegate = label.bExclude;
		}
		CompileIds(Query, Out);
		for (const SQueryAnyOf& group : Query.AnyOfGroups)
		{
			std::vector<SCatalogNode>& alternatives = Out.AnyOf.emplace_back();
			for (const SAssetQuery& alternative : group.Alternatives)
			{
				STypeScope inner;
				if (!CompileNode(alternative, scope, Depth + 1u, alternatives.emplace_back(), inner))
				{
					return false;
				}
			}
		}
		return true;
	}

	// The terms only the registry can answer.
	bool CompileEditorScopes (const SAssetQuery& Query)
	{
		if (!Query.Folders.empty())
		{
			return FailUncooked(
				Query.Folders.front().Column,
				FString::Format(
					"`dir:{}` is an editor scope: a package has no folders", Query.Folders.front().MountPath));
		}
		if (!Query.TextTerms.empty())
		{
			return FailUncooked(
				Query.TextTerms.front().Column,
				FString::Format(
					"the text \"{}\" is an editor scope: a package has no paths to search",
					Query.TextTerms.front().Text));
		}
		if (!Query.Graph.empty())
		{
			const SQueryGraph& graph = Query.Graph.front();
			return FailUncooked(
				graph.Column,
				FString::Format(
					"`{}:` is an editor scope: a package has no reference graph",
					graph.Direction == EQueryGraphDirection::References ? "ref" : "dep"));
		}
		if (!Query.SystemPredicates.empty())
		{
			return FailUncooked(
				Query.SystemPredicates.front().Column,
				FString::Format(
					"`is:{}` is an editor scope: a package has no registry",
					GetSystemPredicateName(Query.SystemPredicates.front().Predicate)));
		}
		return true;
	}

	// Type terms that name only types of the other call's kind: the query is the other call's.
	bool CheckKindOfTypes (const SAssetQuery& Query, const STypeScope& Scope)
	{
		if (Query.Types.empty() || std::find(Scope.Types.begin(), Scope.Types.end(), uint8(1u)) != Scope.Types.end())
		{
			return true;
		}
		STypeScope named = MakeFullScope();
		SAssetTypeTerms assetTypes;
		SQueryError error;
		(void)CompileTypeTerms(Query.Types, IsQueryable, named, assetTypes, nullptr, error);
		bool bAny = false;
		for (uint32 t = 0u; t < named.Types.size(); ++t)
		{
			if (named.Types[t] == 0u)
			{
				continue;
			}
			if (IsRowType(static_cast<reflect::TypeId>(t)) == Plan.bRows)
			{
				return true;   // of this kind, and outside the enclosing scope: it matches nothing
			}
			bAny = true;
		}
		const SQueryType& term = Query.Types.front();
		return !bAny
			|| Fail(
				term.Column,
				Plan.bRows
					? FString::Format("`{}` is no row type: `QueryRows` answers table rows, `Query` assets", term.Name)
					: FString::Format("`{}` is a row type: `Query` answers assets, `QueryRows` table rows", term.Name));
	}

	// ---- What is cooked ----

	// The scope has several types, so that naming one of them helps.
	[[nodiscard]] static bool HasSeveral (const std::vector<uint8>& Types) noexcept
	{
		return std::count(Types.begin(), Types.end(), uint8(1u)) > 1;
	}

	// Whether a hit can be of a type in scope: of the assets' types, one that no type term names is there with every other, nested
	// structs, importers' settings and components among them, which have keys and no asset.
	[[nodiscard]] bool CanBeOfHit (reflect::TypeId Type, bool bExplicit) const
	{
		return Plan.bRows || bExplicit || GetDefaultAssetType(Type) != EAssetTypeIndex::Unknown;
	}

	// Every type of Types that has the key and that a hit can be of cooks it. $Labels is a key every type has. bExplicit: the
	// scope's (STypeScope).
	bool CheckCooked (uint32 Column, FStringView Key, const std::vector<uint8>& Types, bool bExplicit)
	{
		const bool bLabels = Key == FStringView(GetSystemColumnName(ESystemColumn::Labels));
		for (uint32 t = 0u; t < Types.size(); ++t)
		{
			const reflect::TypeId type = static_cast<reflect::TypeId>(t);
			if (Types[t] == 0u)
			{
				continue;
			}
			const std::optional<uint32> key = bLabels ? std::nullopt : FindTagKey(type, Key);
			if (!bLabels && !key)
			{
				continue;
			}
			if (Plan.bRows && !CooksRows(type))
			{
				return FailRows(Column, type, HasSeveral(Types));
			}
			const FStringView name = bLabels ? Key : GetTagKeys(type)[*key].Name;
			if (!IsCooked(View, type, name) && CanBeOfHit(type, bExplicit))
			{
				return FailUncooked(Column, DescribeUncooked(type, name, HasSeveral(Types)));
			}
		}
		return true;
	}

	// ---- Predicates ----

	bool CheckSystemColumn (uint32 Column, ESystemColumn SystemColumn, const std::vector<uint8>& Types, bool bExplicit)
	{
		if (const FStringLiteral missing = GetMissingOfPackage(SystemColumn); !FStringView(missing).IsEmpty())
		{
			return FailUncooked(
				Column,
				FString::Format(
					"`{}` is an editor scope: a package has no {}", GetSystemColumnName(SystemColumn), missing));
		}
		return SystemColumn != ESystemColumn::Labels
			|| CheckCooked(Column, GetSystemColumnName(SystemColumn), Types, bExplicit);
	}

	bool CompilePredicate (const SQueryPredicate& Predicate, const STypeScope& Scope, SCatalogNode& Out)
	{
		if (Predicate.Key.View().StartsWith('$'))
		{
			const std::optional<ESystemColumn> column = FindSystemColumn(Predicate.Key.View());
			if (!column)
			{
				return Fail(Predicate.Column, DescribeUnknownColumn(Predicate.Key.View()));
			}
			SKeyTest test;
			if (!CheckSystemColumn(Predicate.Column, *column, Scope.Types, Scope.bExplicit)
				|| !CompileSystemValues(Predicate, *column, IsQueryable, test, Error))
			{
				return false;
			}
			test.Key = GetSystemColumnName(*column);
			test.KeyType = test.Kind == EValueKind::Text ? ETagType::Name : ETagType::Int64;
			test.Column = column;
			Out.Tests.push_back(std::move(test));
			return true;
		}
		if (!CheckCooked(Predicate.Column, Predicate.Key.View(), Scope.Types, Scope.bExplicit))
		{
			return false;
		}
		const reflect::STagKeyInfo* found = nullptr;   // findKey's last: onTest follows it
		const auto findKey = [&] (reflect::TypeId Type, SScopedKey& OutKey)
		{
			const std::optional<uint32> key = FindTagKey(Type, Predicate.Key.View());
			if (!key || !CanBeOfHit(Type, Scope.bExplicit))
			{
				return false;
			}
			found = &GetTagKeys(Type)[*key];
			OutKey = SScopedKey { found->Name, found->Type, true };
			return true;
		};
		const auto resolveReference = [this] (
			const STagValue& Value,
			uint32 Column,
			FStringView What,
			std::vector<uint64>& OutIds,
			SQueryError& OutError)
		{
			uint64 id = 0u;
			if (ResolveReference(Value, Column, What, id))
			{
				OutIds.push_back(id);   // a cooked column holds the ids of now alone
				return true;
			}
			OutError = Error;
			return false;
		};
		const auto onTest = [&] (reflect::TypeId Type, SCompiledTest&& Compiled)
		{
			SKeyTest& test = Out.TypeTests[Type].emplace_back();
			static_cast<SCompiledTest&>(test) = std::move(Compiled);
			test.Key = found->Name;
			test.KeyType = found->Type;
		};
		return CompileKeyPredicate(Predicate, Scope, findKey, resolveReference, onTest, Out.Allowed, nullptr, Error);
	}

	bool CompileOrder (const SQueryOrder& Order, const STypeScope& Scope, const std::vector<uint8>& Reachable)
	{
		Plan.bAscending = Order.bAscending;
		if (Order.Key.View().StartsWith('$'))
		{
			Plan.OrderColumn = FindSystemColumn(Order.Key.View());
			return Plan.OrderColumn
				? CheckSystemColumn(Order.Column, *Plan.OrderColumn, Reachable, Scope.bExplicit)
				: Fail(Order.Column, FString::Format("unknown column {} to order by", Order.Key));
		}
		Plan.OrderKey = Order.Key;
		const auto hasKey = [&] (reflect::TypeId Type)
		{
			return FindTagKey(Type, Order.Key.View()).has_value() && CanBeOfHit(Type, Scope.bExplicit);
		};
		return CheckOrderKey(Order, Scope, hasKey, Error)
			&& CheckCooked(Order.Column, Order.Key.View(), Reachable, Scope.bExplicit);
	}

	// ---- Assets by id, and by name ----

	void CompileIds (const SAssetQuery& Query, SCatalogNode& Out)
	{
		Out.bHasIds = !Query.Guids.empty();
		// An id that names nothing here matches nothing.
		for (const SAssetId& id : Query.Guids)
		{
			if (Plan.bRows)
			{
				if (const std::optional<SRowKey> row = FindRow(id))
				{
					Out.RowIds.emplace_back(row->Table.Value, row->RowId);
				}
			}
			else if (const SAssetId64 canonical = Catalog.ResolveAlias(MakeAssetId64(id)); canonical.IsValid())
			{
				Out.Ids.push_back(canonical.Value);
			}
		}
		std::sort(Out.RowIds.begin(), Out.RowIds.end());
	}

	// ---- Rows by id ----
	// The view alone answers for rows: a dev catalog has a record of each, a package's has none, and the aliases that lead to
	// one are not the same in both (an id made of the key of a row that keeps another id is one in a package alone).

	// A shipped row: by its table's id and its own, by an id it had before, or by the one its key alone would give (KeyIds). Under
	// the GUID of a table that was consolidated into another, an entry of the ledger or a redirect for the row itself decides, as in
	// ResolveAlias: the table it became may have a row by the same id, which is another row. An entry that leads to nothing that
	// ships decides nothing here, since a package does not have it.
	[[nodiscard]] std::optional<SRowKey> FindRow (const SAssetId& Id) const
	{
		if (Id.SubId == 0u)
		{
			return std::nullopt;
		}
		const SAssetId64 named = MakeAssetId64(SAssetId { Id.Guid, 0u });
		const SAssetId64 owner = Catalog.ResolveAlias(named);
		const SCatalogTable* table = owner.IsValid() ? FindCatalogRowTable(View, owner) : nullptr;
		const std::optional<SRowKey> own = table != nullptr && FindCatalogRow(*table, Id.SubId)
			? std::optional<SRowKey>(SRowKey { owner, Id.SubId })
			: std::nullopt;
		if (own && owner == named)
		{
			return own;
		}
		const std::optional<SRowKey> other = FindRowByOtherId(MakeAssetId64(Id));
		return other ? other : own;
	}

	[[nodiscard]] std::optional<SRowKey> FindRowByOtherId (SAssetId64 Id) const
	{
		const SAssetId64 canonical = Catalog.ResolveAlias(Id);
		if (canonical.IsValid() && canonical != Id)
		{
			if (const std::optional<SRowKey> row = FindRowIn(RowsById, false, canonical))
			{
				return row;
			}
		}
		return FindRowIn(RowsByKeyId, true, Id);
	}

	// A look at every row is cheaper than an index of them, so the query's first id is found by one; a query with more of them
	// (a save's list of rows, say) makes the index.
	[[nodiscard]] std::optional<SRowKey> FindRowIn (SRowIndex& Index, bool bKeyIds, SAssetId64 Id) const
	{
		if (Index.Searches++ == 0u)
		{
			std::optional<SRowKey> found;
			VisitRowIds(bKeyIds, [&] (SAssetId64 RowId, const SRowKey& Row)
			{
				if (RowId == Id)
				{
					found = Row;
				}
				return !found;
			});
			return found;
		}
		if (Index.Searches == 2u)
		{
			VisitRowIds(bKeyIds, [&Index] (SAssetId64 RowId, const SRowKey& Row)
			{
				Index.Rows.emplace(RowId.Value, Row);
				return true;
			});
		}
		const auto it = Index.Rows.find(Id.Value);
		return it != Index.Rows.end() ? std::optional<SRowKey>(it->second) : std::nullopt;
	}

	// Each shipped row by its id among all assets, or (bKeyIds) each one that has another id than its key gives by that one, until
	// Visit answers false.
	template <typename TVisit>
	void VisitRowIds (bool bKeyIds, TVisit&& Visit) const
	{
		for (const SCatalogTable& table : View.Rows)
		{
			const size_t count = bKeyIds ? table.KeyIds.size() : table.Ids.size();
			const std::optional<SAssetId> owner = count != 0u ? Catalog.FindAssetId(table.Owner) : std::nullopt;
			for (size_t i = 0u; owner && i < count; ++i)
			{
				const uint64 id = bKeyIds ? table.KeyIds[i].KeyHash : table.Ids[i];
				if (!Visit(
					MakeAssetId64(SAssetId { owner->Guid, id }),
					SRowKey { table.Owner, bKeyIds ? table.KeyIds[i].RowId : id }))
				{
					return;
				}
			}
		}
	}

	// `table:` terms: each names a shipped table, and its rows' type is in scope.
	bool CompileTables (const SAssetQuery& Query, STypeScope& InOutScope, SCatalogNode& Out)
	{
		if (Query.Tables.empty())
		{
			return true;
		}
		if (!Plan.bRows)
		{
			return Fail(
				Query.Tables.front().Column,
				"a table's rows are what `QueryRows` answers: `Query` answers assets and sub-assets");
		}
		std::vector<uint8> types(InOutScope.Types.size(), 0u);
		for (const SQueryTable& table : Query.Tables)
		{
			SAssetId64 id;
			if (table.Table.IsValid())
			{
				id = Catalog.ResolveAlias(MakeAssetId64(table.Table));
			}
			else if (!ResolveText(table.Name.View(), table.Column, "table", true, id))
			{
				return false;
			}
			const SCatalogTable* rows = id.IsValid() ? FindCatalogRowTable(View, id) : nullptr;
			if (rows == nullptr)
			{
				return FailUncooked(
					table.Column,
					FString::Format(
						"table:{} names no table that ships",
						table.Table.IsValid() ? table.Table.Guid.ToString() : table.Name));
			}
			Out.Tables.push_back(id.Value);
			if (rows->Type < types.size())
			{
				types[rows->Type] = 1u;
			}
		}
		Out.bHasTables = true;
		std::sort(Out.Tables.begin(), Out.Tables.end());
		for (size_t t = 0u; t < types.size(); ++t)
		{
			InOutScope.Types[t] &= types[t];
		}
		InOutScope.bExplicit = true;
		return true;
	}

	bool ResolveReference (const STagValue& Value, uint32 Column, FStringView What, uint64& OutId64)
	{
		if (Value.Type != ETagType::None)
		{
			OutId64 = GetColumnId(SAssetId64 { Value.Bits });
			return true;
		}
		SAssetId64 id;
		if (!ResolveText(Value.Text.View(), Column, What, false, id))
		{
			return false;
		}
		OutId64 = id.Value;
		return true;
	}

	// An id from code as a reference column holds it: the one its asset or row has now. One that leads to nothing that ships
	// stays what it is, as a dangling reference does: a package does not know where it leads.
	[[nodiscard]] uint64 GetColumnId (SAssetId64 Id) const
	{
		const SAssetId64 canonical = Catalog.ResolveAlias(Id);
		if (canonical == Id || (canonical.IsValid() && FindShippedAsset(View, canonical)))
		{
			return canonical.Value;
		}
		// A package's catalog knows no rows: the id a row has now is that row's, even where another row's key gives it too.
		if (!canonical.IsValid() && FindRowIn(RowsById, false, Id))
		{
			return Id.Value;
		}
		const std::optional<SRowKey> row = FindRowByOtherId(Id);
		const std::optional<SAssetId> table = row ? Catalog.FindAssetId(row->Table) : std::nullopt;
		return table ? MakeAssetId64(SAssetId { table->Guid, row->RowId }).Value : Id.Value;
	}

	// The row that Key, or the key it was renamed from, names in the shipped asset Table; Text is the literal that says so. The
	// catalogs find it by either key too, but their answer does not say that the row ships: its id is no asset of the view, and
	// a dev catalog also answers for a table that does not ship. So the view decides, and a refusal has the same words in both.
	bool ResolveRowKey (
		SAssetId64 Table,
		FStringView Key,
		FStringView Text,
		uint32 Column,
		FStringView What,
		SAssetId64& Out)
	{
		const SCatalogTable* table = FindCatalogRowTable(View, Table);
		const std::optional<uint64> row = table != nullptr ? FindCatalogRowId(*table, Key) : std::nullopt;
		const std::optional<SAssetId> id = row ? Catalog.FindAssetId(Table) : std::nullopt;
		if (!id)
		{
			return FailUncooked(Column, FString::Format("{}:{} names no row that ships", What, Text));
		}
		Out = MakeAssetId64(SAssetId { id->Guid, *row });
		return true;
	}

	/**
	 * A name in one of the text forms of §4.4: the shipped asset or row it names. bTable: a bare name is a table's. What it
	 * names is checked against the view, not the catalog, since a dev catalog knows the records that do not ship as well.
	 */
	bool ResolveText (FStringView Text, uint32 Column, FStringView What, bool bTable, SAssetId64& Out)
	{
		if (Text.IsEmpty())
		{
			return Fail(Column, FString::Format("{}: no target", What));
		}
		std::optional<SAssetId64> found;
		if (Text[0] == '/')
		{
			if (!Catalog.HasPathLookup())
			{
				return FailUncooked(
					Column,
					FString::Format(
						"{}:{} is a path, and the package has no paths (`Cook.PathLookup: false`): write Alias:Name",
						What, Text));
			}
			found = Catalog.ResolvePath(Text);
			if (!found || !FindShippedAsset(View, *found))
			{
				// "<a table's path>#<row>", split at the last '#' behind which a table that ships is left: a file's name may hold one.
				for (uint32 split = Text.FindLast('#'); split != FStringView::NotFound && split > 0u;
					split = Text.FindLast('#', split))
				{
					const std::optional<SAssetId64> table = Catalog.ResolvePath(Text.Left(split));
					if (table && FindShippedAsset(View, *table) && FindCatalogRowTable(View, *table) != nullptr)
					{
						return ResolveRowKey(*table, Text.RightChop(split + 1u), Text, Column, What, Out);
					}
				}
			}
		}
		else
		{
			FStringView alias;
			FStringView name;
			FStringView rowKey;
			if (!SplitPrimaryText(Text, alias, name, rowKey))
			{
				if (!bTable)
				{
					return FailUncooked(
						Column,
						FString::Format(
							"{}:{} is a bare name, an editor form: write a mount path or Alias:Name", What, Text));
				}
				alias = CAssetTypeRegistry::Get().Get(EAssetTypeIndex::DataTable).PrimaryAlias;
				name = Text;
				rowKey = FStringView();
			}
			found = Catalog.ResolvePrimary(alias, name);
			// A table that does not ship is refused below in a package's words: its catalog does not find one.
			if (found && !rowKey.IsEmpty() && FindShippedAsset(View, *found))
			{
				return ResolveRowKey(*found, rowKey, Text, Column, What, Out);
			}
		}
		if (!found || !FindShippedAsset(View, *found))
		{
			return FailUncooked(Column, FString::Format("{}:{} names no asset that ships", What, Text));
		}
		Out = *found;
		return true;
	}
};


// ---------------- Scan ----------------


// A hit as the sort sees it (CompareOrderKeys), with the ids that settle a tie.
struct SCatalogHit
{
	uint64 Id = 0u;   // the asset, or the row's table
	uint64 RowId = 0u;
	uint64 Bits = 0u;   // a number, or a text's cell
	FStringView Text;   // folded
	uint8 Class = OrderAbsent;
};


class CCatalogQueryRunner
{
public:
	CCatalogQueryRunner (const SCatalogView& InView, const SCatalogPlan& InPlan) noexcept
		: View(InView)
		, Plan(InPlan)
	{}

	void Run (uint32 Limit, uint32 Offset, std::vector<SCatalogHit>& Out)
	{
		for (const SCatalogTable& table : Plan.bRows ? View.Rows : View.Types)
		{
			const bool bAllowed =
				table.Type < Plan.Root.Allowed.size() && Plan.Root.Allowed[table.Type] != 0u && !table.Ids.empty();
			if (bAllowed && (!Plan.bRows || table.bRowColumns))
			{
				ScanTable(table, Out);
			}
		}
		const bool bOrdered = Plan.OrderColumn.has_value() || !Plan.OrderKey.IsEmpty();
		const auto less = [this, bOrdered] (const SCatalogHit& A, const SCatalogHit& B)
		{
			if (bOrdered)
			{
				const int32 compared = CompareOrderKeys(
					A, B, Plan.bAscending, [this] (const SCatalogHit& Hit) { return GetRawText(Hit); });
				if (compared != 0)
				{
					return compared < 0;
				}
			}
			return A.Id != B.Id ? A.Id < B.Id : A.RowId < B.RowId;
		};
		const size_t begin = (std::min)(static_cast<size_t>(Offset), Out.size());
		const size_t end = Limit != 0u ? (std::min)(begin + Limit, Out.size()) : Out.size();
		if (end < Out.size())
		{
			std::partial_sort(Out.begin(), Out.begin() + static_cast<ptrdiff_t>(end), Out.end(), less);
			Out.resize(end);
		}
		else if (!std::is_sorted(Out.begin(), Out.end(), less))
		{
			std::sort(Out.begin(), Out.end(), less);
		}
		Out.erase(Out.begin(), Out.begin() + static_cast<ptrdiff_t>(begin));
	}

private:
	using FMask = std::vector<uint64>;   // a bit a row of the table

	const SCatalogView& View;
	const SCatalogPlan& Plan;

	void ScanTable (const SCatalogTable& Table, std::vector<SCatalogHit>& Out)
	{
		const uint32 rows = static_cast<uint32>(Table.Ids.size());
		FMask mask((rows + 63u) / 64u, ~uint64(0u));
		if (rows % 64u != 0u)
		{
			mask.back() = (uint64(1u) << (rows % 64u)) - 1u;
		}
		if (!Plan.bRows && Plan.bOnlySubAssets)
		{
			And(mask, Table.SubAssets);
		}
		ApplyNode(Plan.Root, Table, mask);
		if (!Plan.bRows && !Plan.bOnlySubAssets)
		{
			AdmitSubAssets(Table, mask);
		}
		CollectHits(Table, mask, Out);
	}

	static void And (FMask& InOut, std::span<const uint64> Bits) noexcept
	{
		for (size_t word = 0u; word < InOut.size(); ++word)
		{
			InOut[word] &= word < Bits.size() ? Bits[word] : 0u;
		}
	}

	// ---- Nodes ----

	// Clears the bits of the rows that fail the node.
	void ApplyNode (const SCatalogNode& Node, const SCatalogTable& Table, FMask& InOutMask) const
	{
		if (Table.Type >= Node.Allowed.size() || Node.Allowed[Table.Type] == 0u
			|| (Node.bHasTables && !std::binary_search(Node.Tables.begin(), Node.Tables.end(), Table.Owner.Value)))
		{
			std::fill(InOutMask.begin(), InOutMask.end(), uint64(0u));
			return;
		}
		if (Node.bHasIds)
		{
			FMask named(InOutMask.size(), 0u);
			const auto name = [&] (uint64 Id)
			{
				if (const std::optional<uint32> row = FindCatalogRow(Table, Id))
				{
					named[*row / 64u] |= uint64(1u) << (*row % 64u);
				}
			};
			for (const uint64 id : Node.Ids)
			{
				name(id);
			}
			for (auto it = std::lower_bound(
					Node.RowIds.begin(), Node.RowIds.end(), std::pair<uint64, uint64>(Table.Owner.Value, 0u));
				it != Node.RowIds.end() && it->first == Table.Owner.Value; ++it)
			{
				name(it->second);
			}
			And(InOutMask, named);
		}
		for (const SKeyTest& test : Node.TypeTests[Table.Type])
		{
			ApplyTest(test, Table, InOutMask);
		}
		for (const SKeyTest& test : Node.Tests)
		{
			ApplyTest(test, Table, InOutMask);
		}
		for (const std::vector<SCatalogNode>& group : Node.AnyOf)
		{
			FMask any(InOutMask.size(), 0u);
			for (const SCatalogNode& alternative : group)
			{
				FMask own = InOutMask;
				ApplyNode(alternative, Table, own);
				Or(any, own);
			}
			InOutMask = std::move(any);
		}
	}

	static void Or (FMask& InOut, const FMask& Bits) noexcept
	{
		for (size_t word = 0u; word < InOut.size(); ++word)
		{
			InOut[word] |= Bits[word];
		}
	}

	// Records Assets: an imported sub-asset is in the answer only where a type term asks for its type (STypeScope::Admitted) -
	// the root's, or that of an alternative it matches.
	void AdmitSubAssets (const SCatalogTable& Table, FMask& InOutMask) const
	{
		FMask subs = InOutMask;
		And(subs, Table.SubAssets);
		if (std::all_of(subs.begin(), subs.end(), [] (uint64 Word) { return Word == 0u; }))
		{
			return;
		}
		const FMask admitted = GetAdmitted(Plan.Root, Table, subs);
		for (size_t word = 0u; word < InOutMask.size(); ++word)
		{
			InOutMask[word] &= ~subs[word] | admitted[word];
		}
	}

	[[nodiscard]] FMask GetAdmitted (const SCatalogNode& Node, const SCatalogTable& Table, const FMask& Subs) const
	{
		if (Node.Admitted[Table.Type] != 0u)
		{
			return Subs;
		}
		FMask admitted(Subs.size(), 0u);
		for (const std::vector<SCatalogNode>& group : Node.AnyOf)
		{
			for (const SCatalogNode& alternative : group)
			{
				FMask own = Subs;
				ApplyNode(alternative, Table, own);
				Or(admitted, GetAdmitted(alternative, Table, own));
			}
		}
		return admitted;
	}

	// ---- Tests ----

	void ApplyTest (const SKeyTest& Test, const SCatalogTable& Table, FMask& InOutMask) const
	{
		if (!Test.bNegate)
		{
			ApplyPositive(Test, Table, InOutMask);
			return;
		}
		FMask holds = InOutMask;
		ApplyPositive(Test, Table, holds);
		for (size_t word = 0u; word < InOutMask.size(); ++word)
		{
			InOutMask[word] &= ~holds[word];
		}
	}

	// A value every row of the table has: the table's type, the chunk of a view without the column.
	static void ApplyConstant (bool bHolds, FMask& InOutMask) noexcept
	{
		if (!bHolds)
		{
			std::fill(InOutMask.begin(), InOutMask.end(), uint64(0u));
		}
	}

	// A search over one text a row. The operator, the literal and the view's arrays are settled before the rows: read again
	// for every row, they cost several times what the comparison does.
	template <EOp Op>
	void FilterTexts (const SKeyTest& Test, const SCatalogColumn& Column, FMask& InOutMask) const
	{
		const SCatalogView view = View;
		const FStringView literal = Test.Values.Texts[0].View();
		const std::span<const uint64> cells = Column.Cells;
		const size_t words = InOutMask.size();
		for (size_t word = 0u; word < words; ++word)
		{
			uint64 kept = 0u;
			for (uint64 remaining = InOutMask[word] & Column.Present[word]; remaining != 0u;
				remaining &= remaining - 1u)
			{
				const uint32 bit = static_cast<uint32>(std::countr_zero(remaining));
				const bool bHolds =
					TestText(Op, literal, ReadString(view, static_cast<uint32>(cells[word * 64u + bit] >> 32u)));
				kept |= uint64(bHolds ? 1u : 0u) << bit;
			}
			InOutMask[word] = kept;
		}
	}

	void ApplyPositive (const SKeyTest& Test, const SCatalogTable& Table, FMask& InOutMask) const
	{
		const SCatalogColumn* column =
			Test.Column == ESystemColumn::Type ? nullptr : FindCatalogColumn(Table, Test.Key);
		if (column == nullptr)
		{
			// $Type is the table's; everything is in chunk 0 as long as a view has no chunks; else no row has a value.
			const bool bType = Test.Column == ESystemColumn::Type;
			const FString folded = bType && Test.Kind == EValueKind::Text ? Fold(GetTypeName(Table.Type)) : FString();
			ApplyConstant(HoldsForRow(Test.Op, bType || Test.Column == ESystemColumn::Chunk, [&] (EOp Op)
			{
				return TestCell(
					Test, Test.KeyType, Op, bType ? Table.Type : 0u, [&] (uint64) { return folded.View(); });
			}), InOutMask);
			return;
		}
		if (Test.Op == EOp::Exists || Test.Op == EOp::Missing)
		{
			for (size_t word = 0u; word < InOutMask.size(); ++word)
			{
				InOutMask[word] &= Test.Op == EOp::Exists ? column->Present[word] : ~column->Present[word];
			}
			return;
		}
		const uint32 rows = static_cast<uint32>(Table.Ids.size());
		const auto maskNumbers = [&] (auto&& TestValue)
		{
			for (uint32 word = 0u; word < InOutMask.size(); ++word)
			{
				if (InOutMask[word] != 0u)
				{
					const uint32 base = word * 64u;
					InOutMask[word] &= TestWord(column->Cells.data() + base, (std::min)(rows - base, 64u), TestValue)
						& column->Present[word];
				}
			}
		};
		if (!column->bMultiValue && MaskNumbers(Test, column->Type, maskNumbers))
		{
			return;
		}
		if (!column->bMultiValue && Test.Kind == EValueKind::Text)
		{
			switch (Test.Op)
			{
				case EOp::Eq: FilterTexts<EOp::Eq>(Test, *column, InOutMask); return;
				case EOp::Prefix: FilterTexts<EOp::Prefix>(Test, *column, InOutMask); return;
				case EOp::Contains: FilterTexts<EOp::Contains>(Test, *column, InOutMask); return;
				default: break;
			}
		}
		// Everything else row by row, only where the mask still holds.
		const auto foldedText = [this] (uint64 Cell) { return GetCatalogFoldedText(View, Cell); };
		for (uint32 word = 0u; word < InOutMask.size(); ++word)
		{
			uint64 remaining = InOutMask[word];
			while (remaining != 0u)
			{
				const uint32 bit = static_cast<uint32>(std::countr_zero(remaining));
				const uint32 row = word * 64u + bit;
				remaining &= remaining - 1u;
				const bool bHolds = HoldsForRow(Test.Op, TestBit(column->Present, row), [&] (EOp Op)
				{
					if (!column->bMultiValue)
					{
						return TestCell(Test, column->Type, Op, column->Cells[row], foldedText);
					}
					const std::span<const uint64> values =
						column->Pool.subspan(column->Ranges[row], column->Ranges[row + 1u] - column->Ranges[row]);
					return std::any_of(
						values.begin(), values.end(),
						[&] (uint64 Cell) { return TestCell(Test, column->Type, Op, Cell, foldedText); });
				});
				InOutMask[word] &= ~(uint64(bHolds ? 0u : 1u) << bit);
			}
		}
	}

	// ---- Hits ----

	void CollectHits (const SCatalogTable& Table, const FMask& Mask, std::vector<SCatalogHit>& Out)
	{
		const SCatalogColumn* column = nullptr;
		SCatalogHit common;   // what every hit of the table shares
		if (Plan.OrderColumn == ESystemColumn::Type)
		{
			common.Class = OrderText;
			common.Text = FoldedNames.emplace_back(std::make_unique<FString>(Fold(GetTypeName(Table.Type))))->View();
		}
		else if (Plan.OrderColumn)
		{
			column = FindCatalogColumn(Table, GetSystemColumnName(*Plan.OrderColumn));
			common.Class = column == nullptr && Plan.OrderColumn == ESystemColumn::Chunk ? OrderInt : OrderAbsent;
		}
		else if (!Plan.OrderKey.IsEmpty())
		{
			const std::optional<uint32> key = FindTagKey(Table.Type, Plan.OrderKey.View());
			column = key ? FindCatalogColumn(Table, GetTagKeys(Table.Type)[*key].Name) : nullptr;
		}
		for (uint32 word = 0u; word < Mask.size(); ++word)
		{
			for (uint64 remaining = Mask[word]; remaining != 0u; remaining &= remaining - 1u)
			{
				const uint32 row = word * 64u + static_cast<uint32>(std::countr_zero(remaining));
				SCatalogHit& hit = Out.emplace_back(common);
				hit.Id = Plan.bRows ? Table.Owner.Value : Table.Ids[row];
				hit.RowId = Plan.bRows ? Table.Ids[row] : 0u;
				if (column == nullptr || !TestBit(column->Present, row))
				{
					continue;
				}
				hit.Class = GetOrderClass(column->Type, column->Cells[row]);
				hit.Bits = column->Cells[row];
				hit.Text = hit.Class == OrderText ? GetCatalogFoldedText(View, hit.Bits) : FStringView();
			}
		}
	}

	[[nodiscard]] FStringView GetRawText (const SCatalogHit& Hit) const
	{
		return Plan.OrderColumn == ESystemColumn::Type ? Hit.Text : GetCatalogText(View, Hit.Bits);
	}

	std::vector<std::unique_ptr<FString>> FoldedNames;   // the type names hits order by
};


bool Run (
	const SCatalogView& View,
	const ICatalog& Catalog,
	const SAssetQuery& Query,
	bool bRows,
	std::vector<SCatalogHit>& Out,
	SDiagnostic& OutError)
{
	SCatalogPlan plan;
	plan.bRows = bRows;
	CCatalogQueryCompiler compiler(View, Catalog, plan);
	if (!compiler.Compile(Query))
	{
		compiler.FillError(OutError);
		return false;
	}
	CCatalogQueryRunner(View, plan).Run(Query.LimitCount, Query.OffsetCount, Out);
	return true;
}
}


bool RunCatalogQuery (
	const SCatalogView& View,
	const ICatalog& Catalog,
	const SAssetQuery& Query,
	std::vector<SAssetId64>& Out,
	SDiagnostic& OutError)
{
	Out.clear();
	std::vector<SCatalogHit> hits;
	if (!Run(View, Catalog, Query, false, hits, OutError))
	{
		return false;
	}
	Out.reserve(hits.size());
	for (const SCatalogHit& hit : hits)
	{
		Out.push_back(SAssetId64 { hit.Id });
	}
	return true;
}

bool RunCatalogQuery (
	const SCatalogView& View,
	const ICatalog& Catalog,
	const SAssetQuery& Query,
	std::vector<SRowKey>& Out,
	SDiagnostic& OutError)
{
	Out.clear();
	std::vector<SCatalogHit> hits;
	if (!Run(View, Catalog, Query, true, hits, OutError))
	{
		return false;
	}
	Out.reserve(hits.size());
	for (const SCatalogHit& hit : hits)
	{
		Out.push_back(SRowKey { SAssetId64 { hit.Id }, hit.RowId });
	}
	return true;
}

bool ReadCatalogTag (
	const SCatalogView& View,
	const ICatalog& Catalog,
	SAssetId64 Id,
	reflect::TypeId RecordType,
	FStringView Key,
	STagValue& Out,
	SDiagnostic& OutError)
{
	OutError = SDiagnostic {};
	const std::optional<uint32> key = FindTagKey(RecordType, Key);
	if (!key || !IsCooked(View, RecordType, GetTagKeys(RecordType)[*key].Name))
	{
		OutError.Code = Cook004;
		OutError.Message = key
			? DescribeUncooked(RecordType, GetTagKeys(RecordType)[*key].Name, false)
			: FString::Format("`{}` has no key '{}'", GetTypeName(RecordType), Key);
		return false;
	}
	const std::optional<SShippedAsset> asset = FindShippedAsset(View, Catalog.ResolveAlias(Id), RecordType);
	const SCatalogColumn* column =
		asset ? FindCatalogColumn(*asset->Table, GetTagKeys(RecordType)[*key].Name) : nullptr;
	if (column == nullptr || !TestBit(column->Present, asset->Row))
	{
		return false;
	}
	Out = ReadCell(View, *column, column->Cells[asset->Row]);
	return true;
}


const SCatalogTable* FindCatalogTypeTable (const SCatalogView& View, reflect::TypeId Type) noexcept
{
	const auto it = std::find_if(
		View.Types.begin(), View.Types.end(), [Type] (const SCatalogTable& Table) { return Table.Type == Type; });
	return it != View.Types.end() && Type != reflect::InvalidTypeId ? &*it : nullptr;
}

const SCatalogTable* FindCatalogRowTable (const SCatalogView& View, SAssetId64 Owner) noexcept
{
	const auto it = std::lower_bound(
		View.Rows.begin(), View.Rows.end(), Owner,
		[] (const SCatalogTable& Table, SAssetId64 Id) { return Table.Owner < Id; });
	return it != View.Rows.end() && it->Owner == Owner ? &*it : nullptr;
}

std::optional<uint32> FindCatalogRow (const SCatalogTable& Table, uint64 Id) noexcept
{
	const auto it = std::lower_bound(Table.Ids.begin(), Table.Ids.end(), Id);
	return it != Table.Ids.end() && *it == Id
		? std::optional<uint32>(static_cast<uint32>(it - Table.Ids.begin()))
		: std::nullopt;
}

std::optional<uint64> FindCatalogRowId (const SCatalogTable& Table, FStringView RowKey) noexcept
{
	const uint64 hash = MakeRowId(RowKey);
	const auto it = std::lower_bound(
		Table.KeyIds.begin(), Table.KeyIds.end(), hash,
		[] (const SCatalogKeyId& Entry, uint64 KeyHash) { return Entry.KeyHash < KeyHash; });
	if (it != Table.KeyIds.end() && it->KeyHash == hash)
	{
		return it->RowId;
	}
	return FindCatalogRow(Table, hash) ? std::optional<uint64>(hash) : std::nullopt;
}

void ForEachCatalogValue (
	const SCatalogView& View,
	const SCatalogColumn& Column,
	uint32 Row,
	TFunctionRef<void(const STagValue& Value)> Visit)
{
	if (!TestBit(Column.Present, Row))
	{
		return;
	}
	if (!Column.bMultiValue)
	{
		Visit(ReadCell(View, Column, Column.Cells[Row]));
		return;
	}
	for (uint32 i = Column.Ranges[Row]; i < Column.Ranges[Row + 1u]; ++i)
	{
		Visit(ReadCell(View, Column, Column.Pool[i]));
	}
}

const SCatalogColumn* FindCatalogColumn (const SCatalogTable& Table, FStringView Name) noexcept
{
	const auto it = std::find_if(
		Table.Columns.begin(), Table.Columns.end(),
		[Name] (const SCatalogColumn& Column) { return Column.Name == Name; });
	return it != Table.Columns.end() ? &*it : nullptr;
}

FStringView GetCatalogText (const SCatalogView& View, uint64 Cell) noexcept
{
	return ReadString(View, static_cast<uint32>(Cell));
}

FStringView GetCatalogFoldedText (const SCatalogView& View, uint64 Cell) noexcept
{
	return ReadString(View, static_cast<uint32>(Cell >> 32u));
}
}
