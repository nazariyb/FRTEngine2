#include "Assets/Registry/QueryEngine.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <iterator>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetTypes.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Registry/RegistryTables.h"
#include "Assets/Registry/RegistryView.h"
#include "Platform/Timestamp.h"
#include "Reflect/TypeRegistry.h"


namespace frt::assets
{
namespace
{
constexpr FStringLiteral SystemColumnNames[] = {
	"$Type", "$Name", "$Path", "$Folder", "$Labels", "$Size", "$ImportStatus", "$Problems", "$Referencers", "$Dependencies",
	"$CookRule", "$Chunk", "$PrimaryName",
};
static_assert(std::size(SystemColumnNames) == SystemColumnCount);
}


FStringLiteral GetSystemColumnName (ESystemColumn Column) noexcept
{
	static constexpr FStringLiteral Unknown = "$Unknown";
	const uint32 index = static_cast<uint32>(Column);
	return index < SystemColumnCount ? SystemColumnNames[index] : Unknown;
}

std::optional<ESystemColumn> FindSystemColumn (FStringView Name) noexcept
{
	for (uint32 i = 0u; i < SystemColumnCount; ++i)
	{
		if (Name.Equals<ESearchCase::IgnoreCaseAscii>(SystemColumnNames[i]))
		{
			return static_cast<ESystemColumn>(i);
		}
	}
	return std::nullopt;
}


// ---------------- The plan ----------------

namespace
{
/**
 * How a compiled comparison reads a value. Int and Real compare numbers (an Int64 key against a fractional literal
 * compares as Real), Bool and Bits compare for equality (Bits: enums, references and the enum system columns as
 * ordinals), TypeId compares $Type by id, Text compares folded text bytes (FString::FoldCase on both sides).
 */
enum class EValueKind : uint8 { Int, Real, Bool, Bits, TypeId, Text };

// ECompare without Match (lowered by type at compile).
enum class EOp : uint8 { Eq, Ne, Lt, Le, Gt, Ge, In, Prefix, Contains, Exists, Missing };

struct SCompiledValues
{
	std::vector<int64> Ints;
	std::vector<double> Reals;
	std::vector<uint64> Bits;       // Bool, Bits, TypeId
	std::vector<FString> Texts;     // folded
};

// A tag predicate bound to one type's key.
struct SColumnTest
{
	uint32 Key = 0u;
	ETagType KeyType = ETagType::None;
	bool bMulti = false;
	EOp Op = EOp::Eq;
	EValueKind Kind = EValueKind::Int;
	SCompiledValues Values;
};

struct SSystemTest
{
	ESystemColumn Column = ESystemColumn::Type;
	EOp Op = EOp::Eq;
	EValueKind Kind = EValueKind::Int;
	SCompiledValues Values;
	bool bCheap = false;            // one value read straight from a column: tested in the scan loop (IsCheapColumn)
};

// The system columns that hold exactly one value read from one or two columns.
[[nodiscard]] bool IsCheapColumn (ESystemColumn Column) noexcept
{
	switch (Column)
	{
	case ESystemColumn::Type:
	case ESystemColumn::Name:
	case ESystemColumn::Size:
	case ESystemColumn::ImportStatus:
	case ESystemColumn::CookRule:
	case ESystemColumn::Chunk:
		return true;
	default:
		return false;
	}
}

// A folder of a dir: term: its subtree (the mount's pre-order interval) or the folder alone.
struct SFolderRange
{
	MountId Mount = InvalidMountId;
	uint32 Begin = 0u;
	uint32 End = 0u;
	uint32 Row = InvalidRow;
	bool bRecursive = true;
};

struct SLabelTest
{
	uint32 ExactId = InvalidRow;    // NAMES id of the label as written, when interned
	FString Folded;
	bool bExclude = false;
};

struct SGraphSpec
{
	EQueryGraphDirection Direction = EQueryGraphDirection::References;
	bool bTransitive = false;
	EDepFlags Mask {};
	uint32 TargetAsset = InvalidRow;    // ASSETS row of the target's file
	uint64 TargetSub = 0u;              // the target sub-entry's SubId; 0 = the asset record
	uint32 TargetRecord = InvalidRow;   // the target's SRecordId value (GetGraphTargets)
};

/**
 * One SAssetQuery (the root or an AnyOf alternative). AllowedTypes folds the type terms of this node and its
 * ancestors and the keys of its tag predicates: a record of another type fails the node before anything else is
 * read. TypeTests[t] holds the node's tag predicates bound to type t's keys. AdmittedSubAssets: the sub-asset-only
 * types a type term of this node or an ancestor names (Records Assets: their imported sub-assets are in scope).
 */
struct SQueryNode
{
	std::vector<uint8> AllowedTypes;
	std::vector<uint8> AdmittedSubAssets;
	// Decision 28: type terms naming an asset type (type:frt.DataAsset) match ASSETS.AssetType. When a node has any,
	// AssetTypes holds them (by EAssetTypeIndex) and OwnTypes the reflected types its other type terms named; a record
	// passes the node when its asset type is in AssetTypes or its reflected type in OwnTypes. Empty: no asset-type term.
	std::vector<uint8> AssetTypes;
	std::vector<uint8> OwnTypes;
	std::vector<std::vector<SColumnTest>> TypeTests;
	std::vector<SSystemTest> SystemTests;
	std::vector<SFolderRange> Folders;
	std::vector<SLabelTest> Labels;
	std::vector<uint32> Guids;          // sorted record values
	std::vector<uint32> TableOwners;    // sorted ASSETS rows
	std::vector<FString> Texts;         // folded
	std::vector<uint32> Graph;          // indices into SQueryPlan::Graph
	std::vector<ESystemPredicate> Is;
	std::vector<std::vector<SQueryNode>> AnyOf;
	bool bHasGuids = false;
	bool bHasTables = false;
	bool bMatchesNothing = false;
	bool bHasRowTests = false;          // anything but types and tag predicates
	bool bOnlyCheapRowTests = false;    // every row test is a cheap system test (PassesCheapTests is all of them)
};

enum class EOrderKind : uint8 { None, Tag, System };

struct SOrderSpec
{
	EOrderKind Kind = EOrderKind::None;
	ESystemColumn Column = ESystemColumn::Type;
	std::vector<uint32> KeyPerType;     // Tag: the key index per TypeId, InvalidRow when the type has none
	bool bAscending = true;
};
}

struct SQueryPlan
{
	SQueryNode Root;
	ERecordScope Records = ERecordScope::Assets;
	std::vector<uint8> AdmittedSubAssets;   // Records Assets: the union of every node's (a node decides; scans skip the rest)
	std::vector<SGraphSpec> Graph;
	std::vector<FString> FoldedTypeNames;   // per TypeId, for $Type prefix / contains
	SOrderSpec Order;
	uint32 Limit = 0u;
	uint32 Offset = 0u;
	FString Description;
};


namespace
{
// Every reflected TypeId this process assigned: the query engine's per-type arrays (scopes, tests) are indexed by them.
[[nodiscard]] uint32 GetTypeCount () noexcept
{
	return reflect::CTypeRegistry::Get().GetCount();
}

[[nodiscard]] FString Fold (FStringView Text)
{
	return FString(Text).FoldCase();
}

// A sub-entry is a table row when its label holds no ':' (row keys never do, §3.6); importer labels are "kind:name".
[[nodiscard]] bool IsRowLabel (FStringView Label) noexcept
{
	return !Label.Contains(':');
}

/**
 * Whether no importer of the table (available or not) reads a file whose main record has the reflected type Type - the
 * types that exist only as imported sub-assets (frt.Mesh). Naming one in a Types term brings its sub-assets into
 * Records Assets; naming a file type (frt.Texture, frt.Material) does not. An importer names its main type as a Core
 * asset type, whose reflected type is a Core type (GetReflectedTypeOf): Core registers those before any query and never
 * releases them, so the main types are found once per process, and every other TypeId (a module's) is sub-asset-only.
 */
[[nodiscard]] bool IsSubAssetOnlyType (reflect::TypeId Type)
{
	static const std::vector<reflect::TypeId> mainTypes = []
	{
		std::vector<reflect::TypeId> types;
		const auto markMain = [&] (EAssetTypeIndex AssetType)
		{
			const reflect::TypeId type = GetReflectedTypeOf(AssetType);
			if (type != reflect::InvalidTypeId && std::find(types.begin(), types.end(), type) == types.end())
			{
				types.push_back(type);
			}
		};
		for (const SImporterDesc& importer : GetImporters())
		{
			markMain(importer.MainType);
			for (const FStringLiteral extension : importer.Extensions)
			{
				FString name("a");   // GetMainType needs a stem before the extension
				name += extension;
				markMain(importer.GetMainType(name.View()));
			}
		}
		return types;
	}();
	return std::find(mainTypes.begin(), mainTypes.end(), Type) == mainTypes.end();
}

[[nodiscard]] FStringLiteral GetOpName (EOp Op) noexcept
{
	switch (Op)
	{
	case EOp::Eq: return "Eq";
	case EOp::Ne: return "Ne";
	case EOp::Lt: return "Lt";
	case EOp::Le: return "Le";
	case EOp::Gt: return "Gt";
	case EOp::Ge: return "Ge";
	case EOp::In: return "In";
	case EOp::Prefix: return "Prefix";
	case EOp::Contains: return "Contains";
	case EOp::Exists: return "Exists";
	case EOp::Missing: return "Missing";
	}
	return "?";
}

void AppendValues (FString& Out, EValueKind Kind, const SCompiledValues& Values)
{
	const auto separator = [&] (size_t Index) { Out += Index == 0u ? " " : ","; };
	switch (Kind)
	{
	case EValueKind::Int:
		for (size_t i = 0u; i < Values.Ints.size(); ++i)
		{
			separator(i);
			Out.AppendNumber(Values.Ints[i]);
		}
		return;
	case EValueKind::Real:
		for (size_t i = 0u; i < Values.Reals.size(); ++i)
		{
			separator(i);
			Out += "real:";
			Out.AppendNumber(Values.Reals[i]);
		}
		return;
	case EValueKind::Bool:
		for (size_t i = 0u; i < Values.Bits.size(); ++i)
		{
			separator(i);
			Out += Values.Bits[i] != 0u ? "true" : "false";
		}
		return;
	case EValueKind::Bits:
		for (size_t i = 0u; i < Values.Bits.size(); ++i)
		{
			separator(i);
			Out.AppendFormat("bits:{}", Values.Bits[i]);
		}
		return;
	case EValueKind::TypeId:
		for (size_t i = 0u; i < Values.Bits.size(); ++i)
		{
			separator(i);
			Out += GetTypeName(static_cast<reflect::TypeId>(Values.Bits[i]));
		}
		return;
	case EValueKind::Text:
		for (size_t i = 0u; i < Values.Texts.size(); ++i)
		{
			separator(i);
			Out.AppendFormat("\"{}\"", Values.Texts[i]);
		}
		return;
	}
}

void AppendSeparator (FString& Out)
{
	if (!Out.IsEmpty())
	{
		Out += ' ';
	}
}


// ---------------- Compiler ----------------

// The types a node's terms resolve against: its own type terms and its ancestors' (all types when none names one).
struct STypeScope
{
	std::vector<uint8> Types;
	std::vector<uint8> Admitted;    // sub-asset-only types named by the node or an ancestor (SQueryNode::AdmittedSubAssets)
	bool bExplicit = false;
};

class CQueryCompiler
{
public:
	CQueryCompiler (const CRegistryView& InView, SQueryPlan& InPlan, std::vector<SDiagnostic>& InNotes) noexcept
		: View(InView)
		, Tables(GetTables(InView))
		, Plan(InPlan)
		, Notes(InNotes)
	{
	}

	bool Compile (const SAssetQuery& Query)
	{
		const uint32 typeCount = GetTypeCount();
		Plan.Records = Query.Records;
		Plan.AdmittedSubAssets.assign(typeCount, 0u);
		// Folded names only of the types the view has records of: no other type's name is ever compared.
		Plan.FoldedTypeNames.resize(typeCount);
		for (uint32 t = 0u; t < typeCount; ++t)
		{
			if (FindTypeTable(Tables, static_cast<reflect::TypeId>(t)) != nullptr)
			{
				Plan.FoldedTypeNames[t] = Fold(GetTypeName(static_cast<reflect::TypeId>(t)));
			}
		}

		Plan.Description.AppendFormat("records:{}", enum_::ToString(Query.Records));
		STypeScope all;
		all.Types.assign(typeCount, 1u);
		all.Admitted.assign(typeCount, 0u);
		STypeScope rootScope;
		if (!CompileNode(Query, all, Plan.Root, Plan.Description, rootScope))
		{
			return false;
		}
		if (Query.Order && !CompileOrder(*Query.Order, rootScope))
		{
			return false;
		}
		Plan.Limit = Query.LimitCount;
		Plan.Offset = Query.OffsetCount;
		if (Plan.Limit != 0u || Plan.Offset != 0u)
		{
			Plan.Description.AppendFormat(" limit:{}", Plan.Limit);
			if (Plan.Offset != 0u)
			{
				Plan.Description.AppendFormat(" offset:{}", Plan.Offset);
			}
		}
		return true;
	}

	void FillError (SDiagnostic& Out) const
	{
		Out = SDiagnostic {};
		Out.Severity = ESeverity::Error;
		Out.Line = 1u;
		Out.Column = ErrorColumn;
		Out.Message = ErrorMessage;
	}

private:
	const CRegistryView& View;
	const SRegistryTables& Tables;
	SQueryPlan& Plan;
	std::vector<SDiagnostic>& Notes;
	uint32 ErrorColumn = 0u;
	FString ErrorMessage;

	bool Fail (uint32 Column, FString Message)
	{
		ErrorColumn = Column;
		ErrorMessage = std::move(Message);
		return false;
	}

	// A tag key as this view's table of the type holds it: Run indexes that table's columns, so the index, value type and
	// MultiValue flag come from the table's own keys (made when the table was, possibly under another build of the type),
	// never from the type registry now. A type the view has no table of has no rows to read: the registry decides only
	// whether it declares the key.
	struct SViewKey
	{
		uint32 Index = 0u;
		FStringView Name;
		ETagType Type = ETagType::None;
		ETagFlags Flags = ETagFlags::None;
	};

	/**
	 * A record type a query can name: one a module (or Core) has registered now, or a released module's stub this view
	 * still has a table of (its records keep their tags, §6.7). A stub with no table here has no records to match, so it
	 * neither declares keys nor takes a type name (Core-Test's released test types, a module unloaded for good).
	 */
	[[nodiscard]] bool IsQueryableType (reflect::TypeId Type) const noexcept
	{
		return IsRecordType(Type) && (IsBoundRecordType(Type) || FindTypeTable(Tables, Type) != nullptr);
	}

	[[nodiscard]] std::optional<SViewKey> FindViewKey (reflect::TypeId Type, FStringView KeyName) const
	{
		if (const CTypeTable* table = FindTypeTable(Tables, Type); table != nullptr)
		{
			for (uint32 key = 0u; key < table->Keys.size(); ++key)
			{
				const FStringView name = Tables.Names.Get(table->Keys[key].NameId);
				if (EqualPortable(name, KeyName))
				{
					return SViewKey { key, name, table->Keys[key].Type, table->Keys[key].Flags };
				}
			}
			return std::nullopt;
		}
		if (const std::optional<uint32> key = IsQueryableType(Type) ? FindTagKey(Type, KeyName) : std::nullopt)
		{
			const reflect::STagKeyInfo& desc = GetTagKeys(Type)[*key];
			return SViewKey { *key, desc.Name, desc.Type, desc.Flags };
		}
		return std::nullopt;
	}

	void Note (uint32 Column, FString Message)
	{
		SDiagnostic note;
		note.Severity = ESeverity::Info;
		note.Line = 1u;
		note.Column = Column;
		note.Message = std::move(Message);
		Notes.push_back(std::move(note));
	}

	bool CompileNode (const SAssetQuery& Query, const STypeScope& Parent, SQueryNode& Out, FString& Describe, STypeScope& OutScope)
	{
		const uint32 typeCount = GetTypeCount();

		// Types: a node's own terms OR together and AND with its ancestors'.
		STypeScope scope = Parent;
		if (!Query.Types.empty())
		{
			std::vector<uint8> own(typeCount, 0u);
			std::vector<uint8> ownReflected(typeCount, 0u);
			std::vector<uint8> ownAssets;
			AppendSeparator(Describe);
			Describe += "types:";
			for (size_t i = 0u; i < Query.Types.size(); ++i)
			{
				const SQueryType& term = Query.Types[i];
				SResolvedType resolved;
				if (!ResolveType(term, resolved))
				{
					return false;
				}
				Describe += i == 0u ? "" : ",";
				Describe += resolved.Name;
				if (resolved.AssetType != EAssetTypeIndex::Invalid)
				{
					// An asset type: its records' reflected types are in scope (each record type's default asset type
					// says which), and the node checks the record's asset type itself.
					ownAssets.resize(CAssetTypeRegistry::Get().GetCount(), 0u);
					for (const EAssetTypeIndex assetType : resolved.AssetTypes)
					{
						ownAssets[static_cast<uint32>(assetType)] = 1u;
					}
					for (uint32 t = 0u; t < typeCount; ++t)
					{
						const reflect::TypeId type = static_cast<reflect::TypeId>(t);
						if (IsQueryableType(type) && std::find(resolved.AssetTypes.begin(), resolved.AssetTypes.end(), GetDefaultAssetType(type))
							!= resolved.AssetTypes.end())
						{
							own[t] = 1u;
						}
					}
					continue;
				}
				for (const reflect::TypeId type : resolved.Types)
				{
					own[type] = 1u;
					ownReflected[type] = 1u;
					if (IsSubAssetOnlyType(type))
					{
						scope.Admitted[type] = 1u;
					}
				}
			}
			if (!ownAssets.empty())
			{
				Out.AssetTypes = std::move(ownAssets);
				Out.OwnTypes = std::move(ownReflected);
			}
			for (uint32 t = 0u; t < typeCount; ++t)
			{
				scope.Types[t] = scope.Types[t] != 0u && own[t] != 0u ? 1u : 0u;
				scope.Admitted[t] = scope.Admitted[t] != 0u && scope.Types[t] != 0u ? 1u : 0u;
				Plan.AdmittedSubAssets[t] |= scope.Admitted[t];
			}
			scope.bExplicit = true;
		}
		OutScope = scope;
		Out.AllowedTypes = scope.Types;
		Out.AdmittedSubAssets = scope.Admitted;
		Out.TypeTests.resize(typeCount);

		for (const SQueryPredicate& predicate : Query.Predicates)
		{
			if (!CompilePredicate(predicate, scope, Out, Describe))
			{
				return false;
			}
		}

		for (const SQueryFolder& folder : Query.Folders)
		{
			if (!CompileFolder(folder, Out, Describe))
			{
				return false;
			}
		}

		for (const SQueryLabel& label : Query.Labels)
		{
			SLabelTest test;
			const std::optional<uint32> id = Tables.Names.Find(label.Label.View());
			test.ExactId = id.value_or(InvalidRow);
			test.Folded = Fold(label.Label.View());
			test.bExclude = label.bExclude;
			AppendSeparator(Describe);
			Describe.AppendFormat("{}label:{}", label.bExclude ? "-" : "", test.Folded);
			Out.Labels.push_back(std::move(test));
		}

		if (!Query.Guids.empty())
		{
			Out.bHasGuids = true;
			for (const SAssetId& id : Query.Guids)
			{
				// An id that names no record (removed since the caller kept it) matches nothing.
				if (const std::optional<SRecordId> record = View.Find(id))
				{
					Out.Guids.push_back(record->Value);
				}
			}
			std::sort(Out.Guids.begin(), Out.Guids.end());
			Out.Guids.erase(std::unique(Out.Guids.begin(), Out.Guids.end()), Out.Guids.end());
			AppendSeparator(Describe);
			Describe.AppendFormat("ids:{}", Out.Guids.size());
		}

		if (!Query.Tables.empty())
		{
			Out.bHasTables = true;
			for (const SQueryTable& table : Query.Tables)
			{
				uint32 value = InvalidRow;
				if (!ResolveTarget(table.Name.View(), table.Table, table.Column, "table", value))
				{
					return false;
				}
				if ((value & SubEntryBit) != 0u)
				{
					return Fail(table.Column, FString::Format("table:{} names a sub-entry; a table is a file", table.Name));
				}
				Out.TableOwners.push_back(value);
			}
			std::sort(Out.TableOwners.begin(), Out.TableOwners.end());
			AppendSeparator(Describe);
			Describe.AppendFormat("tables:{}", Out.TableOwners.size());
		}

		for (const SQueryText& text : Query.TextTerms)
		{
			Out.Texts.push_back(Fold(text.Text.View()));
			AppendSeparator(Describe);
			Describe.AppendFormat("text:\"{}\"", Out.Texts.back());
		}

		for (const SQueryGraph& graph : Query.Graph)
		{
			if (!CompileGraph(graph, Out, Describe))
			{
				return false;
			}
		}

		for (const SQuerySystemPredicate& system : Query.SystemPredicates)
		{
			AppendSeparator(Describe);
			Describe.AppendFormat("is:{}", GetSystemPredicateName(system.Predicate));
			if (!HasSystemPredicateData(system.Predicate))
			{
				Out.bMatchesNothing = true;
				Note(system.Column, FString::Format("is:{} matches nothing until its milestone", GetSystemPredicateName(system.Predicate)));
				continue;
			}
			Out.Is.push_back(system.Predicate);
		}

		for (const SQueryAnyOf& group : Query.AnyOfGroups)
		{
			std::vector<SQueryNode>& alternatives = Out.AnyOf.emplace_back();
			AppendSeparator(Describe);
			Describe += "any(";
			for (size_t i = 0u; i < group.Alternatives.size(); ++i)
			{
				Describe += i == 0u ? "" : " | ";
				FString inner;
				STypeScope innerScope;
				if (!CompileNode(group.Alternatives[i], scope, alternatives.emplace_back(), inner, innerScope))
				{
					return false;
				}
				Describe += inner;
			}
			Describe += ')';
		}

		const bool bOtherRowTests = !Out.Folders.empty() || !Out.Labels.empty() || Out.bHasGuids || Out.bHasTables || !Out.Texts.empty()
			|| !Out.Graph.empty() || !Out.Is.empty() || !Out.AnyOf.empty() || !Out.AssetTypes.empty();
		const bool bAllCheap = std::all_of(Out.SystemTests.begin(), Out.SystemTests.end(), [] (const SSystemTest& Test) { return Test.bCheap; });
		Out.bHasRowTests = !Out.SystemTests.empty() || bOtherRowTests;
		Out.bOnlyCheapRowTests = Out.bHasRowTests && !bOtherRowTests && bAllCheap;
		return true;
	}

	// A type term resolved (decision 28): reflected types (the type and, with bIncludeDerived, every record type whose
	// base chain reaches it), or an asset type (AssetType valid; AssetTypes: it and, derived, the asset types whose
	// Parent chain reaches it).
	struct SResolvedType
	{
		FString Name;
		std::vector<reflect::TypeId> Types;
		EAssetTypeIndex AssetType = EAssetTypeIndex::Invalid;
		std::vector<EAssetTypeIndex> AssetTypes;
	};

	/**
	 * Decision 28 (§5.8): a type name in reflect::CTypeRegistry first (a record type under the portable fold, then a
	 * former type name), matching ASSETS.Type and SUBENTRY.Type, derived types through BaseName unless the term is exact
	 * (`type=`); else in CAssetTypeRegistry (its name or a former name under the fold), matching ASSETS.AssetType, so
	 * `type:frt.DataAsset` lists every data asset. Otherwise a short name - the segment after the last dot - resolved
	 * when exactly one name across both registries has it under the portable fold (frt.Texture's reflected and asset
	 * types are one name); several are a positioned error listing them.
	 */
	bool ResolveType (const SQueryType& Term, SResolvedType& Out)
	{
		const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
		const CAssetTypeRegistry& assetTypes = CAssetTypeRegistry::Get();
		const uint32 typeCount = types.GetCount();
		const uint32 assetTypeCount = assetTypes.GetCount();
		const FStringView name = Term.Name.View();
		const auto finishReflected = [&] (reflect::TypeId Type)
		{
			Out.Name = FString(GetTypeName(Type));
			Out.Types.push_back(Type);
			if (!Term.bIncludeDerived)
			{
				return true;
			}
			for (uint32 t = 0u; t < typeCount; ++t)
			{
				const reflect::TypeId candidate = static_cast<reflect::TypeId>(t);
				if (candidate == Type || !IsQueryableType(candidate))
				{
					continue;
				}
				// The base chain, bounded by the type count, so a malformed cycle cannot loop.
				const reflect::STypeInfo* info = types.Get(candidate);
				for (uint32 depth = 0u; info != nullptr && info->Base != reflect::InvalidTypeId && depth < typeCount; ++depth)
				{
					if (info->Base == Type)
					{
						Out.Types.push_back(candidate);
						break;
					}
					info = types.Get(info->Base);
				}
			}
			return true;
		};
		const auto finishAsset = [&] (EAssetTypeIndex AssetType)
		{
			Out.Name = FString(assetTypes.Get(AssetType).Name);
			Out.AssetType = AssetType;
			Out.AssetTypes.push_back(AssetType);
			if (!Term.bIncludeDerived)
			{
				return true;
			}
			for (uint32 a = 0u; a < assetTypeCount; ++a)
			{
				const EAssetTypeIndex candidate = static_cast<EAssetTypeIndex>(a);
				FStringView parent = assetTypes.Get(candidate).Parent;
				for (uint32 depth = 0u; candidate != AssetType && !parent.IsEmpty() && depth < assetTypeCount; ++depth)
				{
					const std::optional<EAssetTypeIndex> parentType = assetTypes.FindExact(parent);
					if (!parentType)
					{
						break;
					}
					if (*parentType == AssetType)
					{
						Out.AssetTypes.push_back(candidate);
						break;
					}
					parent = assetTypes.Get(*parentType).Parent;
				}
			}
			return true;
		};

		// The dotted name, then a former name: the type registry first.
		for (uint32 t = 0u; t < typeCount; ++t)
		{
			if (IsQueryableType(static_cast<reflect::TypeId>(t)) && EqualPortable(name, GetTypeName(static_cast<reflect::TypeId>(t))))
			{
				return finishReflected(static_cast<reflect::TypeId>(t));
			}
		}
		if (const reflect::STypeLookup found = types.Find(name); IsQueryableType(found.Type))
		{
			return finishReflected(found.Type);
		}
		for (uint32 a = 0u; a < assetTypeCount; ++a)
		{
			const SAssetTypeEntry& entry = assetTypes.Get(static_cast<EAssetTypeIndex>(a));
			bool bNamed = EqualPortable(name, entry.Name);
			for (const FStringView former : entry.FormerNames)
			{
				bNamed = bNamed || EqualPortable(name, former);
			}
			if (bNamed)
			{
				return finishAsset(static_cast<EAssetTypeIndex>(a));
			}
		}

		// A short name across both registries, one name counted once.
		std::vector<FStringView> names;
		std::vector<reflect::TypeId> reflectedMatches;
		std::vector<EAssetTypeIndex> assetMatches;
		const auto addName = [&] (FStringView Full)
		{
			if (std::none_of(names.begin(), names.end(), [&] (FStringView Known) { return EqualPortable(Known, Full); }))
			{
				names.push_back(Full);
			}
		};
		for (uint32 t = 0u; t < typeCount; ++t)
		{
			const FStringView full = GetTypeName(static_cast<reflect::TypeId>(t));
			if (IsQueryableType(static_cast<reflect::TypeId>(t)) && EqualPortable(name, GetShortTypeName(full)))
			{
				reflectedMatches.push_back(static_cast<reflect::TypeId>(t));
				addName(full);
			}
		}
		for (uint32 a = 0u; a < assetTypeCount; ++a)
		{
			const SAssetTypeEntry& entry = assetTypes.Get(static_cast<EAssetTypeIndex>(a));
			if (EqualPortable(name, entry.ShortName))
			{
				assetMatches.push_back(static_cast<EAssetTypeIndex>(a));
				addName(entry.Name);
			}
		}
		if (names.size() == 1u)
		{
			return !reflectedMatches.empty() ? finishReflected(reflectedMatches.front()) : finishAsset(assetMatches.front());
		}
		if (names.size() > 1u)
		{
			std::sort(names.begin(), names.end(), [] (FStringView A, FStringView B) { return A.Compare(B) < 0; });
			FString list;
			for (const FStringView full : names)
			{
				list += list.IsEmpty() ? "" : ", ";
				list += full;
			}
			return Fail(Term.Column, FString::Format("type '{}' names several types ({}): write the dotted name", Term.Name, list));
		}
		return Fail(Term.Column, FString::Format("unknown type '{}'", Term.Name));
	}

	// ---- Predicates ----

	bool CompilePredicate (const SQueryPredicate& Predicate, const STypeScope& Scope, SQueryNode& Out, FString& Describe)
	{
		const uint32 typeCount = GetTypeCount();
		if (Predicate.Key.View().StartsWith('$'))
		{
			const std::optional<ESystemColumn> column = FindSystemColumn(Predicate.Key.View());
			if (!column)
			{
				FString names;
				for (uint32 i = 0u; i < SystemColumnCount; ++i)
				{
					names += i == 0u ? "" : ", ";
					names += SystemColumnNames[i];
				}
				return Fail(Predicate.Column, FString::Format("unknown column {} (known: {})", Predicate.Key, names));
			}
			SSystemTest test;
			test.Column = *column;
			if (!CompileSystemValues(Predicate, *column, test.Op, test.Kind, test.Values))
			{
				return false;
			}
			AppendSeparator(Describe);
			Describe.AppendFormat("where:{} {}", GetSystemColumnName(*column), GetOpName(test.Op));
			AppendValues(Describe, test.Kind, test.Values);
			test.bCheap = IsCheapColumn(*column);
			Out.SystemTests.push_back(std::move(test));
			return true;
		}

		std::vector<uint8> declares(typeCount, 0u);
		FString typed;
		uint32 declaring = 0u;
		uint32 skippedColumn = 0u;
		FString skippedMessage;
		EOp op = EOp::Eq;
		EValueKind kind = EValueKind::Int;
		SCompiledValues values;
		for (uint32 t = 0u; t < typeCount; ++t)
		{
			if (Scope.Types[t] == 0u)
			{
				continue;
			}
			const std::optional<SViewKey> key = FindViewKey(static_cast<reflect::TypeId>(t), Predicate.Key.View());
			if (!key)
			{
				continue;
			}
			const FStringView typeName = GetTypeName(static_cast<reflect::TypeId>(t));
			const SViewKey& desc = *key;
			SColumnTest test;
			test.Key = desc.Index;
			test.KeyType = desc.Type;
			test.bMulti = HasAnyFlags(desc.Flags, ETagFlags::MultiValue);
			EnumType = desc.Type == ETagType::Enum ? FindEnumOfKey(static_cast<reflect::TypeId>(t), desc.Name) : reflect::InvalidTypeId;
			bEnumNameMissing = false;
			const bool bCompiled = CompileTagValues(Predicate, FString::Format("{}.{}", typeName, desc.Name).View(), desc.Type, test.Op, test.Kind, test.Values);
			EnumType = reflect::InvalidTypeId;
			if (!bCompiled)
			{
				// A value only this type cannot take drops the type instead of failing the query: an enum name its enum
				// lacks (two types share the key's name with different enums, `Kind=Epic`), or anything at all for a type
				// this view has no table of (a released module's type: it has no rows). The first such error stands when
				// no type takes the value.
				if (!bEnumNameMissing && FindTypeTable(Tables, static_cast<reflect::TypeId>(t)) != nullptr)
				{
					return false;
				}
				if (skippedMessage.IsEmpty())
				{
					skippedColumn = ErrorColumn;
					skippedMessage = std::move(ErrorMessage);
				}
				continue;
			}
			op = test.Op;
			kind = test.Kind;
			values = test.Values;
			declares[t] = 1u;
			typed += declaring == 0u ? "" : ",";
			typed.AppendFormat("{}.{}", typeName, desc.Name);
			++declaring;
			Out.TypeTests[t].push_back(std::move(test));
		}
		if (declaring == 0u && !skippedMessage.IsEmpty())
		{
			return Fail(skippedColumn, std::move(skippedMessage));
		}
		if (declaring == 0u)
		{
			if (Scope.bExplicit)
			{
				FString inScope;
				for (uint32 t = 0u; t < typeCount; ++t)
				{
					if (Scope.Types[t] != 0u)
					{
						inScope += inScope.IsEmpty() ? "" : ", ";
						inScope += GetTypeName(static_cast<reflect::TypeId>(t));
					}
				}
				return Fail(Predicate.Column, FString::Format("no type in scope ({}) has a tag '{}'", inScope, Predicate.Key));
			}
			return Fail(Predicate.Column, FString::Format("no type has a tag '{}'", Predicate.Key));
		}
		for (uint32 t = 0u; t < typeCount; ++t)
		{
			Out.AllowedTypes[t] = Out.AllowedTypes[t] != 0u && declares[t] != 0u ? 1u : 0u;
		}
		AppendSeparator(Describe);
		Describe.AppendFormat("where:{} {}", typed, GetOpName(op));
		AppendValues(Describe, kind, values);
		return true;
	}

	[[nodiscard]] static EOp LowerOp (ECompare Op, EValueKind Kind) noexcept
	{
		switch (Op)
		{
		case ECompare::Eq: return EOp::Eq;
		case ECompare::Ne: return EOp::Ne;
		case ECompare::Lt: return EOp::Lt;
		case ECompare::Le: return EOp::Le;
		case ECompare::Gt: return EOp::Gt;
		case ECompare::Ge: return EOp::Ge;
		case ECompare::In: return EOp::In;
		case ECompare::Prefix: return EOp::Prefix;
		case ECompare::Contains: return EOp::Contains;
		case ECompare::Exists: return EOp::Exists;
		case ECompare::Missing: return EOp::Missing;
		case ECompare::Match: return Kind == EValueKind::Text ? EOp::Prefix : EOp::Eq;
		}
		return EOp::Eq;
	}

	// The operator suits the value kind and the predicate holds the right number of values.
	bool CheckShape (const SQueryPredicate& Predicate, FStringView Key, EOp Op, EValueKind Kind)
	{
		const bool bOrdering = Op == EOp::Lt || Op == EOp::Le || Op == EOp::Gt || Op == EOp::Ge;
		const bool bText = Op == EOp::Prefix || Op == EOp::Contains;
		if (bText && Kind != EValueKind::Text)
		{
			return Fail(Predicate.Column, FString::Format("{} is not text: {} needs a Name or String key", Key, enum_::ToString(Predicate.Op)));
		}
		if (bOrdering && (Kind == EValueKind::Bool || Kind == EValueKind::Bits || Kind == EValueKind::TypeId))
		{
			return Fail(Predicate.Column, FString::Format("{} has no order: it takes =, !=, ':' or in", Key));
		}
		const size_t count = Predicate.Values.size();
		if (Op == EOp::Exists || Op == EOp::Missing)
		{
			if (count != 0u)
			{
				return Fail(Predicate.Column, FString::Format("{} {} takes no value", Key, enum_::ToString(Predicate.Op)));
			}
		}
		else if (Op == EOp::In ? count == 0u : count != 1u)
		{
			return Fail(Predicate.Column, FString::Format("{} {} takes {} value", Key, enum_::ToString(Predicate.Op), Op == EOp::In ? "at least one" : "one"));
		}
		return true;
	}

	// The enum type of an Enum tag key of a record type (the registry's key of that name; its ValueType), else invalid.
	[[nodiscard]] static reflect::TypeId FindEnumOfKey (reflect::TypeId Type, FStringView KeyName)
	{
		const std::optional<uint32> key = FindTagKey(Type, KeyName);
		if (!key)
		{
			return reflect::InvalidTypeId;
		}
		const reflect::STagKeyInfo& info = GetTagKeys(Type)[*key];
		const reflect::STypeInfo* valueType = reflect::CTypeRegistry::Get().Get(info.ValueType);
		return info.Type == ETagType::Enum && valueType != nullptr && !valueType->EnumEntries.empty() ? info.ValueType : reflect::InvalidTypeId;
	}

	// An enum literal by its entry's name (decision: `DamageType=Fire`, M5): the name byte for byte, else under the
	// portable fold; the entry's value as the tag's bits (sign-extended, as gathering stores it).
	bool ConvertEnumLiteral (const SQueryPredicate& Predicate, FStringView Key, FStringView Text, SCompiledValues& Out)
	{
		const reflect::STypeInfo* info = reflect::CTypeRegistry::Get().Get(EnumType);
		const reflect::SEnumEntryInfo* found = nullptr;
		for (const reflect::SEnumEntryInfo& entry : info->EnumEntries)
		{
			if (entry.Name == Text)
			{
				found = &entry;
				break;
			}
		}
		for (const reflect::SEnumEntryInfo& entry : info->EnumEntries)
		{
			if (found == nullptr && EqualPortable(entry.Name, Text))
			{
				found = &entry;
			}
		}
		if (found != nullptr)
		{
			Out.Bits.push_back(static_cast<uint64>(found->Value));
			return true;
		}
		FString names;
		for (const reflect::SEnumEntryInfo& entry : info->EnumEntries)
		{
			names += names.IsEmpty() ? "" : ", ";
			names += entry.Name;
		}
		bEnumNameMissing = true;
		return Fail(Predicate.Column, FString::Format("{} is an enum of {} ({}): '{}' is none of them", Key, info->Name, names, Text));
	}

	reflect::TypeId EnumType = reflect::InvalidTypeId;   // the enum of the tag key CompileTagValues is compiling, if any
	bool bEnumNameMissing = false;                       // CompileTagValues failed on an enum name EnumType lacks

	// Literal and typed values for a tag key of type KeyType.
	bool CompileTagValues (const SQueryPredicate& Predicate, FStringView Key, ETagType KeyType, EOp& OutOp, EValueKind& OutKind, SCompiledValues& Out)
	{
		EValueKind kind = EValueKind::Int;
		switch (KeyType)
		{
		case ETagType::Int64: kind = EValueKind::Int; break;
		case ETagType::Double: kind = EValueKind::Real; break;
		case ETagType::Bool: kind = EValueKind::Bool; break;
		case ETagType::Name:
		case ETagType::String: kind = EValueKind::Text; break;
		case ETagType::Enum:
		case ETagType::AssetRef:
		case ETagType::RowRef: kind = EValueKind::Bits; break;
		case ETagType::None: return Fail(Predicate.Column, FString::Format("{} has no value type", Key));
		}
		OutOp = LowerOp(Predicate.Op, kind);
		if (!CheckShape(Predicate, Key, OutOp, kind))
		{
			return false;
		}
		for (const STagValue& value : Predicate.Values)
		{
			if (!ConvertValue(Predicate, Key, KeyType, value, kind, Out))
			{
				return false;
			}
		}
		FinishNumbers(kind, Out);
		OutKind = kind;
		return true;
	}

	bool CompileSystemValues (const SQueryPredicate& Predicate, ESystemColumn Column, EOp& OutOp, EValueKind& OutKind, SCompiledValues& Out)
	{
		const FStringView key = GetSystemColumnName(Column);
		EValueKind kind = EValueKind::Int;
		switch (Column)
		{
		case ESystemColumn::Type:
			// By id, except prefix and substring, which read the dotted name.
			kind = Predicate.Op == ECompare::Prefix || Predicate.Op == ECompare::Contains ? EValueKind::Text : EValueKind::TypeId;
			break;
		case ESystemColumn::Name:
		case ESystemColumn::Path:
		case ESystemColumn::Folder:
		case ESystemColumn::Labels:
		case ESystemColumn::PrimaryName:
			kind = EValueKind::Text;
			break;
		case ESystemColumn::ImportStatus:
		case ESystemColumn::CookRule:
			kind = EValueKind::Bits;
			break;
		case ESystemColumn::Size:
		case ESystemColumn::Problems:
		case ESystemColumn::Referencers:
		case ESystemColumn::Dependencies:
		case ESystemColumn::Chunk:
			kind = EValueKind::Int;
			break;
		}
		OutOp = LowerOp(Predicate.Op, kind);
		if (!CheckShape(Predicate, key, OutOp, kind))
		{
			return false;
		}
		for (const STagValue& value : Predicate.Values)
		{
			if (kind == EValueKind::TypeId)
			{
				if (value.Type != ETagType::None && value.Type != ETagType::Name)
				{
					return Fail(Predicate.Column, FString::Format("$Type takes a type name, not a {} value", enum_::ToString(value.Type)));
				}
				// $Type is equality (no derived types); an asset type stands for the record types whose records have it.
				SQueryType term { value.Text, false, Predicate.Column };
				SResolvedType resolved;
				if (!ResolveType(term, resolved))
				{
					return false;
				}
				if (resolved.AssetType == EAssetTypeIndex::Invalid)
				{
					Out.Bits.push_back(resolved.Types.front());
					continue;
				}
				const size_t before = Out.Bits.size();
				for (uint32 t = 0u; t < GetTypeCount(); ++t)
				{
					if (IsQueryableType(static_cast<reflect::TypeId>(t)) && GetDefaultAssetType(static_cast<reflect::TypeId>(t)) == resolved.AssetType)
					{
						Out.Bits.push_back(t);
					}
				}
				if (Out.Bits.size() == before)
				{
					Out.Bits.push_back(reflect::InvalidTypeId);   // no record type has it: matches nothing
				}
				continue;
			}
			if (Column == ESystemColumn::ImportStatus || Column == ESystemColumn::CookRule)
			{
				if (!ConvertEnumName(Predicate, Column, value, Out))
				{
					return false;
				}
				continue;
			}
			if (!ConvertValue(Predicate, key, kind == EValueKind::Text ? ETagType::Name : ETagType::Int64, value, kind, Out))
			{
				return false;
			}
		}
		FinishNumbers(kind, Out);
		OutKind = kind;
		return true;
	}

	bool ConvertEnumName (const SQueryPredicate& Predicate, ESystemColumn Column, const STagValue& Value, SCompiledValues& Out)
	{
		if (Value.Type == ETagType::Int64 || Value.Type == ETagType::Enum)
		{
			Out.Bits.push_back(Value.Bits);
			return true;
		}
		const FStringView text = Value.Text.View();
		if (Column == ESystemColumn::CookRule)
		{
			ECookRule rule = ECookRule::Auto;
			if (enum_::TryParse(text, &rule))
			{
				Out.Bits.push_back(static_cast<uint64>(rule));
				return true;
			}
			return Fail(Predicate.Column, FString::Format("$CookRule takes Auto, Always, Never, EditorOnly or DevelopmentOnly, not '{}'", text));
		}
		EImportStatus status = EImportStatus::NotAnalyzed;
		if (enum_::TryParse(text, &status))
		{
			Out.Bits.push_back(static_cast<uint64>(status));
			return true;
		}
		return Fail(Predicate.Column, FString::Format("$ImportStatus takes NotAnalyzed, Analyzed, AnalyzeFailed or ImporterUnavailable, not '{}'", text));
	}

	// An In list that mixes whole and fractional numbers compares as Real.
	static void FinishNumbers (EValueKind& Kind, SCompiledValues& Values)
	{
		if (Kind == EValueKind::Int && !Values.Reals.empty())
		{
			for (const int64 number : Values.Ints)
			{
				Values.Reals.push_back(static_cast<double>(number));
			}
			Values.Ints.clear();
			Kind = EValueKind::Real;
		}
	}

	bool ConvertValue (const SQueryPredicate& Predicate, FStringView Key, ETagType KeyType, const STagValue& Value, EValueKind Kind, SCompiledValues& Out)
	{
		const uint32 column = Predicate.Column;
		const bool bLiteral = Value.Type == ETagType::None;
		const FStringView text = Value.Text.View();
		const auto mismatch = [&] ()
		{
			return Fail(column, FString::Format("{} is {}, the value is {}", Key, enum_::ToString(KeyType), enum_::ToString(Value.Type)));
		};
		switch (Kind)
		{
		case EValueKind::Int:
		case EValueKind::Real:
			if (bLiteral)
			{
				if (Value.IsQuotedLiteral())
				{
					return Fail(column, FString::Format("'{}' is quoted text and {} is a number: write the number unquoted", text, Key));
				}
				if (Kind == EValueKind::Int)
				{
					if (const std::optional<int64> number = text.ToInt64())
					{
						Out.Ints.push_back(*number);
						return true;
					}
				}
				if (const std::optional<double> number = text.ToDouble())
				{
					Out.Reals.push_back(*number);
					return true;
				}
				return Fail(column, FString::Format("{} compares numbers: '{}' is not one", Key, text));
			}
			if (Value.Type == ETagType::Int64)
			{
				if (Kind == EValueKind::Int)
				{
					Out.Ints.push_back(Value.AsInt64());
				}
				else
				{
					Out.Reals.push_back(static_cast<double>(Value.AsInt64()));
				}
				return true;
			}
			if (Value.Type == ETagType::Double)
			{
				Out.Reals.push_back(Value.AsDouble());
				return true;
			}
			return mismatch();
		case EValueKind::Bool:
			if (bLiteral)
			{
				if (!Value.IsQuotedLiteral() && text.Equals<ESearchCase::IgnoreCaseAscii>("true"))
				{
					Out.Bits.push_back(1u);
					return true;
				}
				if (!Value.IsQuotedLiteral() && text.Equals<ESearchCase::IgnoreCaseAscii>("false"))
				{
					Out.Bits.push_back(0u);
					return true;
				}
				return Fail(column, FString::Format("{} is true or false, not '{}'", Key, text));
			}
			if (Value.Type == ETagType::Bool)
			{
				Out.Bits.push_back(Value.AsBool() ? 1u : 0u);
				return true;
			}
			return mismatch();
		case EValueKind::Text:
			if (bLiteral || Value.Type == ETagType::Name || Value.Type == ETagType::String)
			{
				Out.Texts.push_back(Fold(text));
				return true;
			}
			return mismatch();
		case EValueKind::Bits:
			if (!bLiteral)
			{
				if (Value.Type != KeyType && Value.Type != ETagType::Int64)
				{
					return mismatch();
				}
				Out.Bits.push_back(Value.Bits);
				return true;
			}
			if (KeyType == ETagType::AssetRef || KeyType == ETagType::RowRef)
			{
				// A reference literal names its target like ref: does.
				uint32 record = InvalidRow;
				if (!ResolveTarget(text, SAssetId {}, column, Key, record))
				{
					return false;
				}
				Out.Bits.push_back(GetId64(record));
				return true;
			}
			if (const std::optional<uint64> number = Value.IsQuotedLiteral() ? std::nullopt : text.ToUInt64())
			{
				Out.Bits.push_back(*number);
				return true;
			}
			if (const std::optional<int64> number = Value.IsQuotedLiteral() ? std::nullopt : text.ToInt64())
			{
				Out.Bits.push_back(static_cast<uint64>(*number));   // a negative enum value, sign-extended as stored
				return true;
			}
			if (KeyType == ETagType::Enum && EnumType != reflect::InvalidTypeId)
			{
				return ConvertEnumLiteral(Predicate, Key, text, Out);
			}
			return Fail(column, FString::Format("{} is an enum of a type this process does not know: compare it by number", Key));
		case EValueKind::TypeId:
			break;
		}
		return mismatch();
	}

	[[nodiscard]] uint64 GetId64 (uint32 RecordValue) const noexcept
	{
		return (RecordValue & SubEntryBit) != 0u ? Tables.SubEntries.AssetId64[RecordValue & ~SubEntryBit] : Tables.Assets.AssetId64[RecordValue];
	}

	// ---- Folders ----

	bool CompileFolder (const SQueryFolder& Folder, SQueryNode& Out, FString& Describe)
	{
		const FStringView path = Folder.MountPath.View();
		std::vector<uint32> rows;
		Tables.Indices.FoldersByPortablePath.ForEach(HashPortable(path), [&] (uint32 Row)
		{
			if (Tables.Folders.Mount[Row] != InvalidMountId && EqualPortable(Tables.Paths.Get(Tables.Folders.Path[Row]), path))
			{
				rows.push_back(Row);
			}
			return true;
		});
		if (rows.empty())
		{
			return Fail(Folder.Column, FString::Format("no folder '{}' in the registry", path));
		}
		std::sort(rows.begin(), rows.end());
		for (const uint32 row : rows)
		{
			SFolderRange range;
			range.Mount = Tables.Folders.Mount[row];
			range.Begin = Tables.Folders.PreorderBegin[row];
			range.End = Tables.Folders.PreorderEnd[row];
			range.Row = row;
			range.bRecursive = Folder.bRecursive;
			AppendSeparator(Describe);
			Describe.AppendFormat("dir{}{}[{}:{}..{})", Folder.bRecursive ? ":" : "=", Tables.Paths.Get(Tables.Folders.Path[row]), range.Mount,
				range.Begin, range.bRecursive ? range.End : range.Begin + 1u);
			Out.Folders.push_back(range);
		}
		return true;
	}

	// ---- Graph ----

	bool CompileGraph (const SQueryGraph& Graph, SQueryNode& Out, FString& Describe)
	{
		uint32 value = InvalidRow;
		if (!ResolveTarget(Graph.TargetText.View(), Graph.Target, Graph.Column, Graph.Direction == EQueryGraphDirection::References ? "ref" : "dep", value))
		{
			return false;
		}
		SGraphSpec spec;
		spec.Direction = Graph.Direction;
		spec.bTransitive = Graph.bTransitive;
		spec.Mask = Graph.Mask;
		spec.TargetRecord = value;
		if ((value & SubEntryBit) != 0u)
		{
			const uint32 sub = value & ~SubEntryBit;
			spec.TargetAsset = Tables.SubEntries.Owner[sub];
			spec.TargetSub = Tables.SubEntries.SubId[sub];
		}
		else
		{
			spec.TargetAsset = value;
		}
		Out.Graph.push_back(static_cast<uint32>(Plan.Graph.size()));
		Plan.Graph.push_back(spec);

		SAssetData data;
		View.GetRecord(SRecordId { value, static_cast<uint32>(Tables.Revision) }, data);
		AppendSeparator(Describe);
		Describe.AppendFormat("{}:{}{}", Graph.Direction == EQueryGraphDirection::References ? "ref" : "dep", Graph.bTransitive ? "~" : "", data.MountPath);
		if (static_cast<uint16>(Graph.Mask) != 0u)
		{
			Describe.AppendFormat("[mask {:#x}]", static_cast<uint16>(Graph.Mask));
		}
		return true;
	}

	/**
	 * A ref:/dep:/table: target or a reference literal: an id (code), a mount path with an optional "#label"
	 * (FindByPath: the portable fold), a primary id "Alias:Name" or a row "Alias:Name#Row" (§4.4's text forms, through
	 * the primary directory and FindRow; M5), else a unique $Name - a file's stem or a sub-entry's label, the exact
	 * spelling first, else under the portable fold. `table:Ammo` tries the table named DataTable:Ammo before the
	 * $Names. A text with a ':' that names no primary (an imported sub-asset's label, "mesh:Body") is a $Name.
	 * OutValue: an SRecordId value of this view.
	 */
	bool ResolveTarget (FStringView Text, const SAssetId& Id, uint32 Column, FStringView What, uint32& OutValue)
	{
		if (Id.IsValid())
		{
			if (const std::optional<SRecordId> record = View.Find(Id))
			{
				OutValue = record->Value;
				return true;
			}
			return Fail(Column, FString::Format("{}: no record has the id {}", What, Id.Guid.ToString()));
		}
		if (Text.IsEmpty())
		{
			return Fail(Column, FString::Format("{}: no target", What));
		}
		if (Text[0] == '/')
		{
			SDiagnostic error;
			if (const std::optional<SRecordId> record = View.FindByPath(Text, &error))
			{
				OutValue = record->Value;
				return true;
			}
			if (error.Code == Path001)
			{
				return Fail(Column, FString::Format("{}:{} is ambiguous: {}", What, Text, error.Message));
			}
			return Fail(Column, FString::Format("{}:{} names no record", What, Text));
		}
		FStringView alias;
		FStringView primaryName;
		FStringView rowKey;
		const bool bPrimaryText = SplitPrimaryText(Text, alias, primaryName, rowKey);
		if (bPrimaryText || What == FStringView("table"))
		{
			if (!bPrimaryText)
			{
				rowKey = FStringView();
				alias = CAssetTypeRegistry::Get().Get(EAssetTypeIndex::DataTable).PrimaryAlias;   // table:Ammo
				primaryName = Text;
			}
			uint32 primary = InvalidRow;
			const uint32 count = FindPrimaryRows(Tables, alias, primaryName, primary);
			if (count > 1u)
			{
				return Fail(Column, FString::Format("{}:{} names {} assets called {}:{} (NAME001): rename one", What, Text, count, alias, primaryName));
			}
			if (count == 1u)
			{
				if (rowKey.IsEmpty())
				{
					OutValue = primary;
					return true;
				}
				uint32 sub = FindTableRow(Tables, primary, rowKey);
				if (sub == InvalidRow && !rowKey.Contains(':'))
				{
					// The key a row had before a rename with a `$id` pin (§4.3): the pinned row whose pin is that key's id, as
					// the registry's name targets and the validators' FindRow follow it.
					const uint32 pinned = FindSubEntryRow(Tables, primary, MakeRowId(rowKey));
					sub = pinned != InvalidRow && !Tables.Names.Get(Tables.SubEntries.Key[pinned]).Contains(':') ? pinned : InvalidRow;
				}
				if (sub == InvalidRow)
				{
					return Fail(Column, FString::Format("{}:{} names no row '{}' of {}:{}", What, Text, rowKey, alias, primaryName));
				}
				OutValue = SubEntryBit | sub;
				return true;
			}
		}

		std::vector<uint32> found;
		const auto collect = [&] (auto&& Matches)
		{
			const uint32 assets = Tables.Assets.File.Size();
			for (uint32 row = 0u; row < assets; ++row)
			{
				if (Tables.Assets.File[row] != InvalidRow && Matches(Tables.Assets.Name[row]))
				{
					found.push_back(row);
				}
			}
			const uint32 subs = Tables.SubEntries.Owner.Size();
			for (uint32 sub = 0u; sub < subs; ++sub)
			{
				if (Tables.SubEntries.Owner[sub] != InvalidRow && Matches(Tables.SubEntries.Key[sub]))
				{
					found.push_back(SubEntryBit | sub);
				}
			}
		};
		if (const std::optional<uint32> exact = Tables.Names.Find(Text))
		{
			collect([id = *exact] (uint32 NameId) { return NameId == id; });
		}
		if (found.empty())
		{
			const FString folded = Fold(Text);
			collect([&] (uint32 NameId) { return Tables.Names.GetFolded(NameId) == folded.View(); });
		}
		if (found.size() == 1u)
		{
			OutValue = found.front();
			return true;
		}
		if (found.empty())
		{
			return Fail(Column, FString::Format("{}:{} names no record (give a mount path, an Alias:Name or a $Name)", What, Text));
		}
		FString examples;
		for (size_t i = 0u; i < found.size() && i < 3u; ++i)
		{
			SAssetData data;
			View.GetRecord(SRecordId { found[i], static_cast<uint32>(Tables.Revision) }, data);
			examples += i == 0u ? "" : ", ";
			examples += data.MountPath;
		}
		return Fail(Column, FString::Format("{}:{} names {} records ({}{}): give a mount path", What, Text, found.size(), examples, found.size() > 3u ? ", ..." : ""));
	}

	// ---- Order ----

	bool CompileOrder (const SQueryOrder& Order, const STypeScope& Scope)
	{
		SOrderSpec& spec = Plan.Order;
		spec.bAscending = Order.bAscending;
		if (Order.Key.View().StartsWith('$'))
		{
			const std::optional<ESystemColumn> column = FindSystemColumn(Order.Key.View());
			if (!column)
			{
				return Fail(Order.Column, FString::Format("unknown column {} to order by", Order.Key));
			}
			spec.Kind = EOrderKind::System;
			spec.Column = *column;
			Plan.Description.AppendFormat(" order:{} {}", GetSystemColumnName(*column), Order.bAscending ? "asc" : "desc");
			return true;
		}
		const uint32 typeCount = GetTypeCount();
		spec.Kind = EOrderKind::Tag;
		spec.KeyPerType.assign(typeCount, InvalidRow);
		bool bAny = false;
		for (uint32 t = 0u; t < typeCount; ++t)
		{
			if (Scope.Types[t] == 0u)
			{
				continue;
			}
			if (const std::optional<SViewKey> key = FindViewKey(static_cast<reflect::TypeId>(t), Order.Key.View()))
			{
				spec.KeyPerType[t] = key->Index;
				bAny = true;
			}
		}
		if (!bAny)
		{
			return Fail(Order.Column, FString::Format("no type{} has a tag '{}' to order by", Scope.bExplicit ? " in scope" : "", Order.Key));
		}
		Plan.Description.AppendFormat(" order:{} {}", Order.Key, Order.bAscending ? "asc" : "desc");
		return true;
	}
};


// ---------------- Reading records ----------------

// A record of one view as the run reads it.
// Reads a paged column at rows that mostly ascend (a scan's hits): the page is looked up only when the row leaves it.
template <typename T>
class CColumnCursor
{
public:
	explicit CColumnCursor (const CPagedColumn<T>& InColumn) noexcept
		: Column(InColumn)
	{}

	[[nodiscard]] const T& operator[] (uint32 Row) noexcept
	{
		const uint32 page = Row >> RegistryPageRowsLog2;
		if (page != Page)
		{
			Page = page;
			Rows = Column.GetPage(page).data();
		}
		return Rows[Row & RegistryPageMask];
	}

private:
	const CPagedColumn<T>& Column;
	uint32 Page = ~0u;
	const T* Rows = nullptr;
};

struct SRowContext
{
	uint32 Value = InvalidRow;     // SRecordId value
	uint32 Asset = InvalidRow;     // the file's ASSETS row
	uint32 Sub = InvalidRow;       // SUBENTRY row, InvalidRow for an asset record
	uint32 File = InvalidRow;
	reflect::TypeId Type = 0u;
	uint32 TypeRow = InvalidRow;
	uint32 Name = InvalidRow;      // NAMES id of $Name when the scan has read it already
	uint64 PathKey = ~uint64(0u);  // SResult::PathKey when the scan has read it already
};

[[nodiscard]] SRowContext MakeContext (const SRegistryTables& Tables, uint32 Value) noexcept
{
	SRowContext context;
	context.Value = Value;
	if ((Value & SubEntryBit) != 0u)
	{
		context.Sub = Value & ~SubEntryBit;
		context.Asset = Tables.SubEntries.Owner[context.Sub];
		context.Type = Tables.SubEntries.Type[context.Sub];
		context.TypeRow = Tables.SubEntries.TypeRow[context.Sub];
	}
	else
	{
		context.Asset = Value;
		context.Type = Tables.Assets.Type[Value];
		context.TypeRow = Tables.Assets.TypeRow[Value];
	}
	context.File = Tables.Assets.File[context.Asset];
	return context;
}

[[nodiscard]] bool IsLiveValue (const SRegistryTables& Tables, uint32 Value) noexcept
{
	if ((Value & SubEntryBit) != 0u)
	{
		const uint32 sub = Value & ~SubEntryBit;
		return sub < Tables.SubEntries.Owner.Size() && Tables.SubEntries.Owner[sub] != InvalidRow;
	}
	return Value < Tables.Assets.File.Size() && Tables.Assets.File[Value] != InvalidRow;
}

// Visit(uint32 SourceRow, const SEdgeRow&) for every live edge resolved to AssetRow (any TargetSub when SubId is 0).
template <typename TVisit>
void ForEachEdgeInto (const SRegistryTables& Tables, uint32 AssetRow, uint64 SubId, TVisit&& Visit)
{
	Tables.Graph.TargetsByResolved.ForEach(MixRegistryKey(AssetRow), [&] (uint32 TargetRow)
	{
		const STargetRow& target = Tables.Graph.Targets[TargetRow];
		if (target.Resolved == AssetRow && target.State == ETargetState::Resolved && (SubId == 0u || GetResolvedSub(Tables, target) == SubId))
		{
			ForEachLiveReverseEdge(Tables, TargetRow, [&] (const SReverseEdge& Entry) { Visit(Entry.Source, GetEdgeRow(Tables, Entry.Edge)); });
		}
		return true;
	});
}

// Visit(const SEdgeRow&, const STargetRow&) for every live edge a record declares (an asset record: its file's).
template <typename TVisit>
void ForEachOwnEdge (const SRegistryTables& Tables, const SRowContext& Context, TVisit&& Visit)
{
	ForEachLiveEdge(Tables, Context.Asset, [&] (uint32 EdgeRef)
	{
		const SEdgeRow& edge = GetEdgeRow(Tables, EdgeRef);
		if (Context.Sub == InvalidRow || GetEdgeSourceSub(Tables, Context.Asset, edge) == Context.Sub)
		{
			Visit(edge, Tables.Graph.Targets[edge.Target]);
		}
	});
}

[[nodiscard]] uint64 GetSubId (const SRegistryTables& Tables, const SRowContext& Context) noexcept
{
	return Context.Sub != InvalidRow ? Tables.SubEntries.SubId[Context.Sub] : 0u;
}

// The problems of a sub-entry's own subject ("file#label"); an asset record's count covers its sub-entries (Problems).
[[nodiscard]] uint32 CountOwnProblems (const SRegistryTables& Tables, const SRowContext& Context, FString& Scratch)
{
	if (Context.Sub == InvalidRow)
	{
		return Tables.Assets.Problems[Context.Asset];
	}
	Scratch = FString(Tables.Paths.Get(Tables.Files.Path[Context.File]));
	Scratch += '#';
	Scratch += Tables.Names.Get(Tables.SubEntries.Key[Context.Sub]);
	const uint32 subject = FindProblemSubject(Tables, Scratch.View());
	if (subject == InvalidRow)
	{
		return 0u;
	}
	uint32 count = 0u;
	for (uint32 source = 0u; source < ProblemSourceCount; ++source)
	{
		const FProblemList& list = Tables.Problems.Lists[source][subject];
		count += list != nullptr ? static_cast<uint32>(list->size()) : 0u;
	}
	return count;
}

[[nodiscard]] uint32 CountReferencers (const SRegistryTables& Tables, const SRowContext& Context)
{
	std::vector<uint32> sources;
	ForEachEdgeInto(Tables, Context.Asset, GetSubId(Tables, Context), [&] (uint32 Source, const SEdgeRow&) { sources.push_back(Source); });
	std::sort(sources.begin(), sources.end());
	return static_cast<uint32>(std::unique(sources.begin(), sources.end()) - sources.begin());
}

[[nodiscard]] uint32 CountDependencies (const SRegistryTables& Tables, const SRowContext& Context)
{
	uint32 count = 0u;
	ForEachOwnEdge(Tables, Context, [&] (const SEdgeRow&, const STargetRow&) { ++count; });
	return count;
}

// The folded file path minus "/leaf": FoldCase maps code point by code point, so it is a prefix of the folded path.
[[nodiscard]] FStringView GetFoldedFolderPath (const SRegistryTables& Tables, uint32 File) noexcept
{
	const FStringView path = GetFoldedFilePath(Tables, File);
	const FStringView leaf = Tables.Names.GetFolded(Tables.Files.LeafName[File]);
	return path.Len() > leaf.Len() ? path.Left(path.Len() - leaf.Len() - 1u) : FStringView();
}

// One value of a system column: numbers and ids in Bits, text in Text (folded or as stored, as asked).
struct SCell
{
	uint64 Bits = 0u;
	FStringView Text;
};

/**
 * Visit(const SCell&) for each value of a system column of a record (none when absent: $PrimaryName without a
 * primary name, $Labels without labels). Scratch holds composed text ($Path of a sub-entry).
 */
template <typename TVisit>
void ForEachSystemValue (const SRegistryTables& Tables, const SQueryPlan* Plan, const SRowContext& Context, ESystemColumn Column,
	bool bFolded, FString& Scratch, TVisit&& Visit)
{
	SCell cell;
	switch (Column)
	{
	case ESystemColumn::Type:
		cell.Bits = Context.Type;
		cell.Text = Plan != nullptr && bFolded ? Plan->FoldedTypeNames[Context.Type].View() : GetTypeName(Context.Type);
		Visit(cell);
		return;
	case ESystemColumn::Name:
	{
		const uint32 name = Context.Sub != InvalidRow ? Tables.SubEntries.Key[Context.Sub] : Tables.Assets.Name[Context.Asset];
		cell.Text = bFolded ? Tables.Names.GetFolded(name) : Tables.Names.Get(name);
		Visit(cell);
		return;
	}
	case ESystemColumn::Path:
		cell.Text = bFolded ? GetFoldedFilePath(Tables, Context.File) : Tables.Paths.Get(Tables.Files.Path[Context.File]);
		if (Context.Sub != InvalidRow)
		{
			const uint32 label = Tables.SubEntries.Key[Context.Sub];
			Scratch = FString(cell.Text);
			Scratch += '#';
			Scratch += bFolded ? Tables.Names.GetFolded(label) : Tables.Names.Get(label);
			cell.Text = Scratch.View();
		}
		Visit(cell);
		return;
	case ESystemColumn::Folder:
		cell.Text = bFolded ? GetFoldedFolderPath(Tables, Context.File) : Tables.Paths.Get(Tables.Folders.Path[Tables.Files.Folder[Context.File]]);
		Visit(cell);
		return;
	case ESystemColumn::Labels:
	{
		const SPoolRange range = Tables.Assets.Labels[Context.Asset];
		for (uint32 i = 0u; i < range.Count; ++i)
		{
			const uint32 label = Tables.Labels[range.Begin + i] & ~RuleLabelBit;
			cell.Text = bFolded ? Tables.Names.GetFolded(label) : Tables.Names.Get(label);
			Visit(cell);
		}
		return;
	}
	case ESystemColumn::Size:
		cell.Bits = Tables.Files.Size[Context.File];
		Visit(cell);
		return;
	case ESystemColumn::ImportStatus:
		cell.Bits = static_cast<uint64>(Tables.Assets.ImportStatus[Context.Asset]);
		cell.Text = enum_::ToString(Tables.Assets.ImportStatus[Context.Asset]);
		Visit(cell);
		return;
	case ESystemColumn::Problems:
		cell.Bits = CountOwnProblems(Tables, Context, Scratch);
		Visit(cell);
		return;
	case ESystemColumn::Referencers:
		cell.Bits = CountReferencers(Tables, Context);
		Visit(cell);
		return;
	case ESystemColumn::Dependencies:
		cell.Bits = CountDependencies(Tables, Context);
		Visit(cell);
		return;
	case ESystemColumn::CookRule:
		cell.Bits = static_cast<uint64>(Tables.Assets.CookRule[Context.Asset]);
		cell.Text = enum_::ToString(Tables.Assets.CookRule[Context.Asset]);
		Visit(cell);
		return;
	case ESystemColumn::Chunk:
		cell.Bits = Tables.Assets.Chunk[Context.Asset];
		Visit(cell);
		return;
	case ESystemColumn::PrimaryName:
	{
		const uint32 name = Context.Sub == InvalidRow ? Tables.Assets.PrimaryName[Context.Asset] : InvalidRow;
		if (name != InvalidRow)
		{
			cell.Text = bFolded ? Tables.Names.GetFolded(name) : Tables.Names.Get(name);
			Visit(cell);
		}
		return;
	}
	}
}


// ---------------- Comparisons ----------------

[[nodiscard]] int32 Sign (int32 Value) noexcept
{
	return (Value > 0) - (Value < 0);
}

[[nodiscard]] bool HoldsOrdering (EOp Op, int32 Compared) noexcept
{
	switch (Op)
	{
	case EOp::Eq: return Compared == 0;
	case EOp::Ne: return Compared != 0;
	case EOp::Lt: return Compared < 0;
	case EOp::Le: return Compared <= 0;
	case EOp::Gt: return Compared > 0;
	case EOp::Ge: return Compared >= 0;
	default: return false;
	}
}

// One present value against the compiled values: Eq, the orderings, In, Prefix, Contains (Ne is "not Eq" above).
[[nodiscard]] bool TestInt (EOp Op, const SCompiledValues& Values, int64 Value) noexcept
{
	if (Op == EOp::In)
	{
		return std::find(Values.Ints.begin(), Values.Ints.end(), Value) != Values.Ints.end();
	}
	const int64 other = Values.Ints[0];
	return HoldsOrdering(Op, (Value > other) - (Value < other));
}

[[nodiscard]] bool TestReal (EOp Op, const SCompiledValues& Values, double Value) noexcept
{
	if (Op == EOp::In)
	{
		return std::find(Values.Reals.begin(), Values.Reals.end(), Value) != Values.Reals.end();
	}
	const double other = Values.Reals[0];
	if (Value != Value || other != other)
	{
		return false;   // NaN compares with nothing
	}
	return HoldsOrdering(Op, (Value > other) - (Value < other));
}

// Eq with several values ($Type=<an asset type>: the record types that have it) holds when any is equal.
[[nodiscard]] bool TestBits (EOp Op, const SCompiledValues& Values, uint64 Value) noexcept
{
	if (Op == EOp::In || (Op == EOp::Eq && Values.Bits.size() > 1u))
	{
		return std::find(Values.Bits.begin(), Values.Bits.end(), Value) != Values.Bits.end();
	}
	return Op == EOp::Eq && Value == Values.Bits[0];
}

[[nodiscard]] bool TestText (EOp Op, const SCompiledValues& Values, FStringView Folded) noexcept
{
	switch (Op)
	{
	case EOp::In:
		return std::any_of(Values.Texts.begin(), Values.Texts.end(), [&] (const FString& Text) { return Folded == Text.View(); });
	case EOp::Prefix:
		return Folded.StartsWith(Values.Texts[0].View());
	case EOp::Contains:
		return Folded.Contains(Values.Texts[0].View());
	default:
		return HoldsOrdering(Op, Sign(Folded.Compare(Values.Texts[0].View())));
	}
}

// Ne is "present and no value equals": the positive test with Eq, negated.
[[nodiscard]] EOp GetPositiveOp (EOp Op) noexcept
{
	return Op == EOp::Ne ? EOp::Eq : Op;
}

[[nodiscard]] bool TestTagBits (const SRegistryTables& Tables, const SColumnTest& Test, EOp Op, uint64 Bits) noexcept
{
	switch (Test.Kind)
	{
	case EValueKind::Int:
		return TestInt(Op, Test.Values, static_cast<int64>(Bits));
	case EValueKind::Real:
		return TestReal(Op, Test.Values, Test.KeyType == ETagType::Double ? std::bit_cast<double>(Bits) : static_cast<double>(static_cast<int64>(Bits)));
	case EValueKind::Bool:
		return TestBits(Op, Test.Values, Bits != 0u ? 1u : 0u);
	case EValueKind::Bits:
	case EValueKind::TypeId:
		return TestBits(Op, Test.Values, Bits);
	case EValueKind::Text:
		return TestText(Op, Test.Values, Test.KeyType == ETagType::String ? Tables.Strings.GetFolded(static_cast<uint32>(Bits))
			: Tables.Names.GetFolded(static_cast<uint32>(Bits)));
	}
	return false;
}

[[nodiscard]] bool TestColumnRow (const SRegistryTables& Tables, const CTypeTable& Table, const SColumnTest& Test, uint32 Row) noexcept
{
	frt_assert(Test.Key < Table.Columns.size());   // compiled against this view's table (FindViewKey)
	const STagColumn& column = Table.Columns[Test.Key];
	const bool bPresent = column.PresentBits.Test(Row);
	if (Test.Op == EOp::Exists || Test.Op == EOp::Missing)
	{
		return bPresent == (Test.Op == EOp::Exists);
	}
	if (!bPresent)
	{
		return false;
	}
	const EOp op = GetPositiveOp(Test.Op);
	bool bAny = false;
	if (Test.bMulti)
	{
		const SPoolRange range = column.MultiRanges[Row];
		for (uint32 i = 0u; i < range.Count && !bAny; ++i)
		{
			bAny = TestTagBits(Tables, Test, op, column.Multi[range.Begin + i]);
		}
	}
	else
	{
		bAny = TestTagBits(Tables, Test, op, column.Values[Row]);
	}
	return Test.Op == EOp::Ne ? !bAny : bAny;
}

[[nodiscard]] bool TestSystem (const SRegistryTables& Tables, const SQueryPlan& Plan, const SSystemTest& Test, const SRowContext& Context, FString& Scratch)
{
	bool bPresent = false;
	bool bAny = false;
	const EOp op = GetPositiveOp(Test.Op);
	ForEachSystemValue(Tables, &Plan, Context, Test.Column, true, Scratch, [&] (const SCell& Cell)
	{
		bPresent = true;
		if (bAny || Test.Op == EOp::Exists || Test.Op == EOp::Missing)
		{
			return;
		}
		switch (Test.Kind)
		{
		case EValueKind::Int: bAny = TestInt(op, Test.Values, static_cast<int64>(Cell.Bits)); break;
		case EValueKind::Real: bAny = TestReal(op, Test.Values, static_cast<double>(static_cast<int64>(Cell.Bits))); break;
		case EValueKind::Bool:
		case EValueKind::Bits:
		case EValueKind::TypeId: bAny = TestBits(op, Test.Values, Cell.Bits); break;
		case EValueKind::Text: bAny = TestText(op, Test.Values, Cell.Text); break;
		}
	});
	if (Test.Op == EOp::Exists || Test.Op == EOp::Missing)
	{
		return bPresent == (Test.Op == EOp::Exists);
	}
	return bPresent && (Test.Op == EOp::Ne ? !bAny : bAny);
}


// ---------------- Runner ----------------

// The records a graph term admits: files (and, for a direct term, the sub-entries an edge names or declares).
struct SGraphSet
{
	std::vector<uint8> Files;           // per ASSETS row
	std::vector<uint32> Subs;           // sorted SUBENTRY record values (direct terms)
	std::vector<uint32> FileList;       // the reached files, for candidate lists
	bool bTransitive = false;
};

/**
 * A hit as the sort sees it, kept small (the sort moves these): the order key (a number in Bits, or folded text)
 * and the path order as one integer (§5.6 step 5: file path - folded, then bytes - then the sub-entry's label the
 * same way, the asset record first), from the store's rank columns (SFilesTable::PathRank,
 * SSubEntryTable::LabelRank), so no compare reads a string for it. The raw spelling that breaks a tie of folded
 * order texts is read on the rare compare that needs it.
 */
struct SResult
{
	uint32 Value = InvalidRow;
	uint32 Asset = InvalidRow;
	uint64 Bits = 0u;                   // Int: int64; Real: double bits; Text from a pool: the NAMES / STRINGS id
	uint64 PathKey = 0u;                // PathRank << 32 | (a sub-entry: LabelRank + 1; the asset record: 0)
	FStringView Text;                   // Text: the folded order text
	uint8 Class = 0u;                   // EOrderClass
	uint8 TextSource = 0u;              // ETextSource: where the raw spelling of Text comes from
};

enum ETextSource : uint8 { TextIsRaw = 0u, TextFromNames = 1u, TextFromStrings = 2u, TextFromColumn = 3u };

enum EOrderClass : uint8 { OrderInt = 0u, OrderReal = 1u, OrderText = 2u, OrderPath = 3u, OrderAbsent = 255u };

/**
 * A thread's working buffers for runs, kept between runs: a result of 70k hits takes megabytes of vectors, which
 * the CRT gives straight from the OS, so fresh ones cost a page fault per 4 KiB on every run. Buffers that grew
 * past ReleaseBytes are freed after the run (a rare huge result does not stay resident).
 */
struct SQueryScratch
{
	static constexpr size_t ReleaseBytes = 64u * 1024u * 1024u;

	std::vector<SResult> Results;
	std::vector<uint64> Masks;
	std::vector<uint8> RowLabels;
	std::vector<std::pair<uint32, uint32>> Keys;
	std::vector<std::pair<uint32, uint32>> KeyScratch;
	bool bInUse = false;   // a run inside a run (none today) takes buffers of its own

	template <typename T>
	static void Trim (std::vector<T>& Buffer)
	{
		Buffer.clear();
		if (Buffer.capacity() * sizeof(T) > ReleaseBytes)
		{
			std::vector<T>().swap(Buffer);
		}
	}

	void Release ()
	{
		Trim(Results);
		Trim(Masks);
		Trim(RowLabels);
		Trim(Keys);
		Trim(KeyScratch);
		bInUse = false;
	}
};

SQueryScratch& GetQueryScratch () noexcept
{
	thread_local SQueryScratch scratch;
	return scratch;
}

class CQueryRunner
{
public:
	CQueryRunner (const SRegistryTables& InTables, const SQueryPlan& InPlan, SQueryScratch& InScratch) noexcept
		: Tables(InTables)
		, Plan(InPlan)
		, Buffers(InScratch)
	{
	}

	void Collect (std::vector<SResult>& Out, uint32& OutCandidates)
	{
		BuildGraphSets();
		const SQueryNode& root = Plan.Root;
		if (root.bMatchesNothing)
		{
			return;
		}
		std::vector<uint32> candidates;
		if (ChooseCandidates(candidates))
		{
			for (const uint32 value : candidates)
			{
				++OutCandidates;
				if (!IsLiveValue(Tables, value))
				{
					continue;
				}
				const SRowContext context = MakeContext(Tables, value);
				if (InScope(context) && MatchesNode(root, context, false))
				{
					Out.push_back(MakeResult(context));
				}
			}
			return;
		}

		if (CanScanAssets())
		{
			ScanAssets(Out, OutCandidates);
			return;
		}
		const uint32 typeCount = static_cast<uint32>((std::min)(Tables.Types.size(), static_cast<size_t>(GetTypeCount())));
		for (uint32 type = 0u; type < typeCount; ++type)
		{
			ScanTypeTable(static_cast<reflect::TypeId>(type), Out, OutCandidates);
		}
	}

	void Sort (std::vector<SResult>& Results) const
	{
		const auto less = [this] (const SResult& A, const SResult& B) { return Less(A, B); };
		if (Plan.Limit != 0u)
		{
			const uint64 end = static_cast<uint64>(Plan.Offset) + Plan.Limit;
			const size_t keep = end < Results.size() ? static_cast<size_t>(end) : Results.size();
			std::partial_sort(Results.begin(), Results.begin() + static_cast<std::ptrdiff_t>(keep), Results.end(), less);
		}
		else if (Plan.Order.Kind == EOrderKind::None)
		{
			SortByPath(Results);
		}
		else
		{
			std::sort(Results.begin(), Results.end(), less);
		}
	}

private:
	const SRegistryTables& Tables;
	const SQueryPlan& Plan;
	std::vector<SGraphSet> GraphSets;
	SQueryScratch& Buffers;             // RowLabels: per NAMES id, 0 not yet known, 1 a row key, 2 an importer label
	bool bRowLabelsReady = false;
	FString Scratch;

	// ---- Scope ----

	// IsRowLabel of a sub-entry, remembered per label: rows of different tables share their keys.
	[[nodiscard]] bool IsRow (uint32 Sub)
	{
		return IsRowKey(Tables.SubEntries.Key[Sub]);
	}

	[[nodiscard]] bool IsRowKey (uint32 Key)
	{
		std::vector<uint8>& rowLabels = Buffers.RowLabels;
		if (!bRowLabelsReady)
		{
			rowLabels.assign(Tables.Names.Size(), 0u);   // per run: another view or store numbers its names otherwise
			bRowLabelsReady = true;
		}
		uint8& known = rowLabels[Key];
		if (known == 0u)
		{
			known = IsRowLabel(Tables.Names.Get(Key)) ? 1u : 2u;
		}
		return known == 1u;
	}

	[[nodiscard]] bool InScope (const SRowContext& Context)
	{
		const bool bSub = Context.Sub != InvalidRow;
		switch (Plan.Records)
		{
		case ERecordScope::Assets:
			return !bSub || (Plan.AdmittedSubAssets[Context.Type] != 0u && !IsRow(Context.Sub) && AdmitsSubAsset(Plan.Root, Context));
		case ERecordScope::Rows:
			return bSub && IsRow(Context.Sub);
		case ERecordScope::SubAssets:
			return bSub && !IsRow(Context.Sub);
		case ERecordScope::All:
			return true;
		}
		return false;
	}

	/**
	 * Records Assets: whether a node admits this imported sub-asset - its type terms (or an ancestor's) name the
	 * sub-asset's type, or an alternative of one of its AnyOf groups that the sub-asset matches admits it.
	 */
	[[nodiscard]] bool AdmitsSubAsset (const SQueryNode& Node, const SRowContext& Context)
	{
		if (Context.Type < Node.AdmittedSubAssets.size() && Node.AdmittedSubAssets[Context.Type] != 0u)
		{
			return true;
		}
		for (const std::vector<SQueryNode>& group : Node.AnyOf)
		{
			for (const SQueryNode& alternative : group)
			{
				if (MatchesNode(alternative, Context, false) && AdmitsSubAsset(alternative, Context))
				{
					return true;
				}
			}
		}
		return false;
	}

	// ---- Graph sets ----

	void BuildGraphSets ()
	{
		GraphSets.resize(Plan.Graph.size());
		for (size_t i = 0u; i < Plan.Graph.size(); ++i)
		{
			BuildGraphSet(Plan.Graph[i], GraphSets[i]);
		}
	}

	void BuildGraphSet (const SGraphSpec& Spec, SGraphSet& Out)
	{
		Out.Files.assign(Tables.Assets.File.Size(), 0u);
		Out.bTransitive = Spec.bTransitive;
		const auto enter = [&] (uint32 Row)
		{
			if (Out.Files[Row] == 0u)
			{
				Out.Files[Row] = 1u;
				Out.FileList.push_back(Row);
			}
		};
		const auto addSub = [&] (uint32 AssetRow, uint64 SubId)
		{
			if (!Spec.bTransitive && SubId != 0u)
			{
				const uint32 sub = FindSubEntryRow(Tables, AssetRow, SubId);
				if (sub != InvalidRow)
				{
					Out.Subs.push_back(SubEntryBit | sub);
				}
			}
		};
		const auto expand = [&] (uint32 Row, uint64 SubId)
		{
			if (Spec.Direction == EQueryGraphDirection::References)
			{
				ForEachEdgeInto(Tables, Row, SubId, [&] (uint32 Source, const SEdgeRow& Edge)
				{
					if (HasAllFlags(Edge.Flags, Spec.Mask))
					{
						enter(Source);
						addSub(Source, GetEdgeFromSubId(Tables, Source, Edge));
					}
				});
				return;
			}
			ForEachLiveEdge(Tables, Row, [&] (uint32 EdgeRef)
			{
				const SEdgeRow& edge = GetEdgeRow(Tables, EdgeRef);
				const STargetRow& target = Tables.Graph.Targets[edge.Target];
				if ((SubId == 0u || GetEdgeFromSubId(Tables, Row, edge) == SubId) && target.State == ETargetState::Resolved && HasAllFlags(edge.Flags, Spec.Mask))
				{
					enter(target.Resolved);
					addSub(target.Resolved, GetResolvedSub(Tables, target));
				}
			});
		};
		if (Spec.TargetAsset >= Tables.Assets.File.Size() || Tables.Assets.File[Spec.TargetAsset] == InvalidRow)
		{
			return;
		}
		expand(Spec.TargetAsset, Spec.TargetSub);
		if (Spec.bTransitive)
		{
			for (size_t i = 0u; i < Out.FileList.size(); ++i)
			{
				expand(Out.FileList[i], 0u);
			}
		}
		std::sort(Out.Subs.begin(), Out.Subs.end());
		Out.Subs.erase(std::unique(Out.Subs.begin(), Out.Subs.end()), Out.Subs.end());
	}

	[[nodiscard]] bool InGraphSet (uint32 Index, const SRowContext& Context) const noexcept
	{
		const SGraphSet& set = GraphSets[Index];
		if (set.bTransitive || Context.Sub == InvalidRow)
		{
			return set.Files[Context.Asset] != 0u;
		}
		return std::binary_search(set.Subs.begin(), set.Subs.end(), Context.Value);
	}

	// The narrowest explicit start (§5.6 step 1): the root's ids or its smallest graph set. False: scan the type tables.
	bool ChooseCandidates (std::vector<uint32>& Out) const
	{
		const SQueryNode& root = Plan.Root;
		size_t best = ~size_t(0);
		const std::vector<uint32>* ids = nullptr;
		const SGraphSet* graph = nullptr;
		if (root.bHasGuids)
		{
			ids = &root.Guids;
			best = root.Guids.size();
		}
		for (const uint32 index : root.Graph)
		{
			const SGraphSet& set = GraphSets[index];
			const size_t size = set.FileList.size() + set.Subs.size();
			if (size < best)
			{
				best = size;
				graph = &set;
				ids = nullptr;
			}
		}
		if (ids != nullptr)
		{
			Out = *ids;
			return true;
		}
		if (graph == nullptr)
		{
			return false;
		}
		for (const uint32 row : graph->FileList)
		{
			Out.push_back(row);
			if (graph->bTransitive)
			{
				const uint32 first = Tables.Assets.FirstSub[row];
				for (uint32 i = 0u; i < Tables.Assets.NumSubs[row]; ++i)
				{
					Out.push_back(SubEntryBit | (first + i));
				}
			}
		}
		Out.insert(Out.end(), graph->Subs.begin(), graph->Subs.end());
		return true;
	}

	// ---- Matching ----

	[[nodiscard]] bool MatchesLabels (const SQueryNode& Node, const SRowContext& Context) const noexcept
	{
		const SPoolRange range = Tables.Assets.Labels[Context.Asset];
		for (const SLabelTest& test : Node.Labels)
		{
			bool bHas = false;
			for (uint32 i = 0u; i < range.Count && !bHas; ++i)
			{
				const uint32 label = Tables.Labels[range.Begin + i] & ~RuleLabelBit;
				bHas = label == test.ExactId || Tables.Names.GetFolded(label) == test.Folded.View();
			}
			if (bHas == test.bExclude)
			{
				return false;
			}
		}
		return true;
	}

	[[nodiscard]] bool MatchesFolders (const SQueryNode& Node, const SRowContext& Context) const noexcept
	{
		const uint32 folder = Tables.Files.Folder[Context.File];
		const MountId mount = Tables.Folders.Mount[folder];
		const uint32 preorder = Tables.Folders.PreorderBegin[folder];
		for (const SFolderRange& range : Node.Folders)
		{
			if (range.bRecursive ? (range.Mount == mount && preorder >= range.Begin && preorder < range.End) : folder == range.Row)
			{
				return true;
			}
		}
		return false;
	}

	[[nodiscard]] bool MatchesText (const SQueryNode& Node, const SRowContext& Context) const noexcept
	{
		const FStringView path = GetFoldedFilePath(Tables, Context.File);
		const FStringView label = Context.Sub != InvalidRow ? Tables.Names.GetFolded(Tables.SubEntries.Key[Context.Sub]) : FStringView();
		for (const FString& text : Node.Texts)
		{
			if (!path.Contains(text.View()) && !label.Contains(text.View()))
			{
				return false;
			}
		}
		return true;
	}

	// A resolved target that names a row id its table does not have (a dangling row reference).
	[[nodiscard]] bool IsDanglingRow (const STargetRow& Target) const noexcept
	{
		const uint64 sub = GetResolvedSub(Tables, Target);
		return sub != 0u && FindSubEntryRow(Tables, Target.Resolved, sub) == InvalidRow;
	}

	[[nodiscard]] bool MatchesPredicate (ESystemPredicate Predicate, const SRowContext& Context)
	{
		const ERecordFlags flags = Context.Sub != InvalidRow ? Tables.SubEntries.Flags[Context.Sub] : Tables.Assets.Flags[Context.Asset];
		switch (Predicate)
		{
		case ESystemPredicate::BrokenRef:
		{
			// An unresolved or ambiguous target, or a row reference whose table is there without that row (REF002).
			bool bBroken = false;
			ForEachOwnEdge(Tables, Context, [&] (const SEdgeRow& Edge, const STargetRow& Target)
			{
				bBroken = bBroken || Target.State == ETargetState::Unresolved || Target.State == ETargetState::Ambiguous
					|| (HasAnyFlags(Edge.Flags, EDepFlags::Row) && Target.State == ETargetState::Resolved && IsDanglingRow(Target));
			});
			return bBroken;
		}
		case ESystemPredicate::Unused:
		{
			bool bUsed = false;
			ForEachEdgeInto(Tables, Context.Asset, GetSubId(Tables, Context), [&] (uint32, const SEdgeRow&) { bUsed = true; });
			return !bUsed;
		}
		case ESystemPredicate::LegacyRef:
			return HasAnyFlags(flags, ERecordFlags::LegacyReferences);
		case ESystemPredicate::Excluded:
			return Tables.Files.Class[Context.File] == EFileClass::Excluded || HasAnyFlags(flags, ERecordFlags::TypeExcluded)
				|| HasAnyFlags(Tables.Assets.Flags[Context.Asset], ERecordFlags::TypeExcluded);
		case ESystemPredicate::Problem:
			return CountOwnProblems(Tables, Context, Scratch) != 0u;
		case ESystemPredicate::StaleTags:
			return HasAnyFlags(flags, ERecordFlags::StaleTags);
		case ESystemPredicate::Primary:
			return HasAnyFlags(flags, ERecordFlags::Primary);
		case ESystemPredicate::Redirected:
		{
			// Loaded through a redirect (a FormerName, a FormerTypeName or an upgrader read it: LoadedThroughRedirect, which
			// `resave --redirected` writes back), or an edge of its own resolved through an alias, a row pin or a
			// FormerPath (§5.2, REF006).
			if (HasAnyFlags(flags, ERecordFlags::LoadedThroughRedirect))
			{
				return true;
			}
			bool bRedirected = false;
			ForEachOwnEdge(Tables, Context, [&] (const SEdgeRow&, const STargetRow& Target)
			{
				bRedirected = bRedirected || (Target.State == ETargetState::Resolved && Target.bRedirected);
			});
			return bRedirected;
		}
		case ESystemPredicate::PendingMeta:
			// Only a file that gets a meta waits for one: a type-excluded record's file (class Excluded) stays
			// PendingMeta for good, since nothing creates a meta for it or reports it (the lifecycle and `status` skip it).
			return GetsMeta(Tables.Files.Class[Context.File])
				&& Tables.Files.MetaState[Context.File] == EMetaState::PendingMeta;
		case ESystemPredicate::Unsaved:
			return false;
		}
		return false;
	}

	// Every term of a node; bSkipTags when the column masks already applied its types and tag predicates.
	[[nodiscard]] bool MatchesNode (const SQueryNode& Node, const SRowContext& Context, bool bSkipTags)
	{
		if (Node.bMatchesNothing)
		{
			return false;
		}
		if (!bSkipTags)
		{
			if (Context.Type >= Node.AllowedTypes.size() || Node.AllowedTypes[Context.Type] == 0u)
			{
				return false;
			}
			const CTypeTable& table = Tables.Types[Context.Type];
			for (const SColumnTest& test : Node.TypeTests[Context.Type])
			{
				if (!TestColumnRow(Tables, table, test, Context.TypeRow))
				{
					return false;
				}
			}
		}
		if (!Node.bHasRowTests)
		{
			return true;
		}
		if (!Node.AssetTypes.empty())
		{
			// An asset-type term (decision 28): the record's ASSETS.AssetType (a sub-entry's: its type's default).
			const EAssetTypeIndex assetType = Context.Sub != InvalidRow ? GetDefaultAssetType(Context.Type) : Tables.Assets.AssetType[Context.Asset];
			const uint32 index = static_cast<uint32>(assetType);
			const bool bAsset = index < Node.AssetTypes.size() && Node.AssetTypes[index] != 0u;
			const bool bOwn = Context.Type < Node.OwnTypes.size() && Node.OwnTypes[Context.Type] != 0u;
			if (!bAsset && !bOwn)
			{
				return false;
			}
		}
		if (Node.bHasGuids &&!std::binary_search(Node.Guids.begin(), Node.Guids.end(), Context.Value))
		{
			return false;
		}
		if (Node.bHasTables && (Context.Sub == InvalidRow || !std::binary_search(Node.TableOwners.begin(), Node.TableOwners.end(), Context.Asset)))
		{
			return false;
		}
		if (!Node.Folders.empty() && !MatchesFolders(Node, Context))
		{
			return false;
		}
		if (!Node.Labels.empty() && !MatchesLabels(Node, Context))
		{
			return false;
		}
		if (!Node.Texts.empty() && !MatchesText(Node, Context))
		{
			return false;
		}
		for (const uint32 index : Node.Graph)
		{
			if (!InGraphSet(index, Context))
			{
				return false;
			}
		}
		for (const SSystemTest& test : Node.SystemTests)
		{
			if (bSkipTags && test.bCheap)
			{
				continue;   // the scan loop tested it (PassesCheapTests)
			}
			if (!TestSystem(Tables, Plan, test, Context, Scratch))
			{
				return false;
			}
		}
		for (const ESystemPredicate predicate : Node.Is)
		{
			if (!MatchesPredicate(predicate, Context))
			{
				return false;
			}
		}
		for (const std::vector<SQueryNode>& group : Node.AnyOf)
		{
			bool bAny = false;
			for (const SQueryNode& alternative : group)
			{
				if (MatchesNode(alternative, Context, false))
				{
					bAny = true;
					break;
				}
			}
			if (!bAny)
			{
				return false;
			}
		}
		return true;
	}

	// ---- Column scan (§5.6 step 2) ----

	// Mask &= Test(value) over the column's rows, 64 at a time; words already zero are skipped.
	template <typename TTest>
	static void MaskColumn (const STagColumn& Column, std::vector<uint64>& Masks, TTest&& Test)
	{
		constexpr uint32 WordsPerPage = RegistryPageRows / 64u;
		const uint32 pages = Column.Values.GetPageCount();
		for (uint32 page = 0u; page < pages; ++page)
		{
			const std::span<const uint64> values = Column.Values.GetPage(page);
			const uint32 rows = static_cast<uint32>(values.size());
			for (uint32 word = 0u; word * 64u < rows; ++word)
			{
				const uint32 index = page * WordsPerPage + word;
				if (index >= Masks.size())
				{
					return;
				}
				uint64& mask = Masks[index];
				if (mask == 0u)
				{
					continue;
				}
				const uint32 base = word * 64u;
				const uint32 count = rows - base < 64u ? rows - base : 64u;
				const uint64* data = values.data() + base;
				// One byte per row first (no chain through one accumulator), then eight bytes of 0/1 at a time
				// gathered into eight bits: (b0 + b1 << 8 + ...) * 0x0102040810204080 has b_i at bit 56 + i.
				alignas(8) uint8 flags[64];
				for (uint32 i = 0u; i < count; ++i)
				{
					flags[i] = Test(data[i]) ? 1u : 0u;
				}
				for (uint32 i = count; i < 64u; ++i)
				{
					flags[i] = 0u;
				}
				static_assert(std::endian::native == std::endian::little, "flags[8 * g] is the low byte of chunk g");
				uint64 bits = 0u;
				for (uint32 group = 0u; group < 8u; ++group)
				{
					uint64 chunk = 0u;
					std::memcpy(&chunk, flags + group * 8u, 8u);
					bits |= ((chunk * 0x0102040810204080ull) >> 56u) << (group * 8u);
				}
				mask &= bits & Column.PresentBits.GetWord(index);
			}
		}
	}

	// A numeric comparison of a single-value column, branch-free per row.
	template <typename TValue, typename TRead>
	static bool MaskOrdering (const STagColumn& Column, EOp Op, TValue Other, std::vector<uint64>& Masks, TRead&& Read)
	{
		switch (Op)
		{
		case EOp::Eq: MaskColumn(Column, Masks, [&] (uint64 Bits) { return Read(Bits) == Other; }); return true;
		case EOp::Ne: MaskColumn(Column, Masks, [&] (uint64 Bits) { return Read(Bits) != Other; }); return true;
		case EOp::Lt: MaskColumn(Column, Masks, [&] (uint64 Bits) { return Read(Bits) < Other; }); return true;
		case EOp::Le: MaskColumn(Column, Masks, [&] (uint64 Bits) { return Read(Bits) <= Other; }); return true;
		case EOp::Gt: MaskColumn(Column, Masks, [&] (uint64 Bits) { return Read(Bits) > Other; }); return true;
		case EOp::Ge: MaskColumn(Column, Masks, [&] (uint64 Bits) { return Read(Bits) >= Other; }); return true;
		default: return false;
		}
	}

	void ApplyColumnTest (const CTypeTable& Table, const SColumnTest& Test, std::vector<uint64>& Masks) const
	{
		const STagColumn& column = Table.Columns[Test.Key];
		if (Test.Op == EOp::Exists || Test.Op == EOp::Missing)
		{
			for (uint32 word = 0u; word < Masks.size(); ++word)
			{
				const uint64 present = column.PresentBits.GetWord(word);
				Masks[word] &= Test.Op == EOp::Exists ? present : ~present;
			}
			return;
		}
		if (!Test.bMulti)
		{
			if (Test.Kind == EValueKind::Int && MaskOrdering(column, Test.Op, Test.Values.Ints[0], Masks, [] (uint64 Bits) { return static_cast<int64>(Bits); }))
			{
				return;
			}
			if (Test.Kind == EValueKind::Real && Test.KeyType == ETagType::Double
				&& MaskOrdering(column, Test.Op, Test.Values.Reals[0], Masks, [] (uint64 Bits) { return std::bit_cast<double>(Bits); }))
			{
				return;
			}
		}
		// Everything else row by row, only where the mask still holds.
		for (uint32 word = 0u; word < Masks.size(); ++word)
		{
			uint64 remaining = Masks[word];
			uint64 bits = 0u;
			while (remaining != 0u)
			{
				const uint32 bit = static_cast<uint32>(std::countr_zero(remaining));
				remaining &= remaining - 1u;
				if (TestColumnRow(Tables, Table, Test, word * 64u + bit))
				{
					bits |= uint64(1) << bit;
				}
			}
			Masks[word] = bits;
		}
	}

	// The root's cheap system tests (one direct column read each), before the generic per-row terms.
	[[nodiscard]] bool PassesCheapTests (const SQueryNode& Root, const SRowContext& Context) const noexcept
	{
		for (const SSystemTest& test : Root.SystemTests)
		{
			if (!test.bCheap)
			{
				continue;
			}
			if (test.Op == EOp::Exists || test.Op == EOp::Missing)
			{
				if (test.Op == EOp::Missing)
				{
					return false;   // a cheap column always has its value
				}
				continue;
			}
			const EOp op = GetPositiveOp(test.Op);
			bool bMatch = false;
			switch (test.Column)
			{
			case ESystemColumn::Type:
				bMatch = test.Kind == EValueKind::Text ? TestText(op, test.Values, Plan.FoldedTypeNames[Context.Type].View()) : TestBits(op, test.Values, Context.Type);
				break;
			case ESystemColumn::Name:
			{
				const uint32 name = Context.Name != InvalidRow ? Context.Name
					: (Context.Sub != InvalidRow ? Tables.SubEntries.Key[Context.Sub] : Tables.Assets.Name[Context.Asset]);
				bMatch = TestText(op, test.Values, Tables.Names.GetFolded(name));
				break;
			}
			case ESystemColumn::Size:
				bMatch = test.Kind == EValueKind::Real ? TestReal(op, test.Values, static_cast<double>(Tables.Files.Size[Context.File]))
					: TestInt(op, test.Values, static_cast<int64>(Tables.Files.Size[Context.File]));
				break;
			case ESystemColumn::ImportStatus:
				bMatch = TestBits(op, test.Values, static_cast<uint64>(Tables.Assets.ImportStatus[Context.Asset]));
				break;
			case ESystemColumn::CookRule:
				bMatch = TestBits(op, test.Values, static_cast<uint64>(Tables.Assets.CookRule[Context.Asset]));
				break;
			case ESystemColumn::Chunk:
				bMatch = test.Kind == EValueKind::Real ? TestReal(op, test.Values, static_cast<double>(Tables.Assets.Chunk[Context.Asset]))
					: TestInt(op, test.Values, static_cast<int64>(Tables.Assets.Chunk[Context.Asset]));
				break;
			default:
				break;
			}
			if (bMatch == (test.Op == EOp::Ne))
			{
				return false;
			}
		}
		return true;
	}

	/**
	 * The narrowest start for a query of main asset records without tag predicates: the ASSETS table itself
	 * (one row per asset) rather than every type table, which also hold the sub-entries and rows.
	 */
	[[nodiscard]] bool CanScanAssets () const noexcept
	{
		if (Plan.Records != ERecordScope::Assets)
		{
			return false;
		}
		const SQueryNode& root = Plan.Root;
		for (size_t type = 0u; type < root.AllowedTypes.size(); ++type)
		{
			if (root.AllowedTypes[type] != 0u && (Plan.AdmittedSubAssets[type] != 0u || !root.TypeTests[type].empty()))
			{
				return false;
			}
		}
		return true;
	}

	void ScanAssets (std::vector<SResult>& Out, uint32& OutCandidates)
	{
		const SQueryNode& root = Plan.Root;
		if (ScanAssetNames(Out, OutCandidates))
		{
			return;
		}
		if (!root.bHasRowTests)
		{
			Out.reserve(Out.size() + Tables.LiveRecords);   // every record of an allowed type is a hit
		}
		const bool bReadNames = std::any_of(root.SystemTests.begin(), root.SystemTests.end(),
			[] (const SSystemTest& Test) { return Test.bCheap && Test.Column == ESystemColumn::Name; });
		ScanAssetsWith(Out, OutCandidates, bReadNames, [&] (const SRowContext& Context)
		{
			return !root.bHasRowTests || (PassesCheapTests(root, Context) && (root.bOnlyCheapRowTests || MatchesNode(root, Context, true)));
		});
	}

	/**
	 * The search box's commonest query - one $Name test (contains, prefix or equals) over asset records - as one
	 * tight loop over the ASSETS pages and the folded names, with no per-row context or test dispatch. False when
	 * the query is not that shape.
	 */
	bool ScanAssetNames (std::vector<SResult>& Out, uint32& OutCandidates)
	{
		const SQueryNode& root = Plan.Root;
		if (!root.bOnlyCheapRowTests || root.SystemTests.size() != 1u || !root.AnyOf.empty() || Plan.Order.Kind != EOrderKind::None)
		{
			return false;
		}
		const SSystemTest& test = root.SystemTests[0];
		if (test.Column != ESystemColumn::Name || test.Kind != EValueKind::Text || test.Values.Texts.size() != 1u
			|| (test.Op != EOp::Contains && test.Op != EOp::Prefix && test.Op != EOp::Eq))
		{
			return false;
		}
		const FStringView needle = test.Values.Texts[0].View();
		const SAssetsTable& assets = Tables.Assets;
		const uint8* const allowed = root.AllowedTypes.data();
		const size_t allowedCount = root.AllowedTypes.size();
		uint32 candidates = 0u;
		for (uint32 page = 0u; page < assets.File.GetPageCount(); ++page)
		{
			const std::span<const uint32> files = assets.File.GetPage(page);
			const std::span<const reflect::TypeId> types = assets.Type.GetPage(page);
			const std::span<const uint32> names = assets.Name.GetPage(page);
			const uint32 rows = static_cast<uint32>(files.size());
			for (uint32 i = 0u; i < rows; ++i)
			{
				const reflect::TypeId type = types[i];
				if (files[i] == InvalidRow || type >= allowedCount || allowed[type] == 0u)
				{
					continue;
				}
				++candidates;
				const FStringView folded = Tables.Names.GetFolded(names[i]);
				const bool bMatch = test.Op == EOp::Contains ? folded.Contains(needle) : (test.Op == EOp::Prefix ? folded.StartsWith(needle) : folded == needle);
				if (bMatch)
				{
					SRowContext context;
					context.Value = page * RegistryPageRows + i;
					context.Asset = context.Value;
					context.File = files[i];
					context.Type = type;
					context.Name = names[i];
					Out.push_back(MakeResult(context));
				}
			}
		}
		OutCandidates += candidates;
		return true;
	}

	template <typename TFilter>
	void ScanAssetsWith (std::vector<SResult>& Out, uint32& OutCandidates, bool bReadNames, TFilter&& Filter)
	{
		const SQueryNode& root = Plan.Root;
		const SAssetsTable& assets = Tables.Assets;
		// Only tag tests read a type row: AnyOf alternatives' and a tag order key's.
		const bool bNeedTypeRow = !root.AnyOf.empty() || Plan.Order.Kind == EOrderKind::Tag;
		const uint8* const allowed = root.AllowedTypes.data();
		const size_t allowedCount = root.AllowedTypes.size();
		uint32 candidates = 0u;
		for (uint32 page = 0u; page < assets.File.GetPageCount(); ++page)
		{
			const std::span<const uint32> files = assets.File.GetPage(page);
			const std::span<const reflect::TypeId> types = assets.Type.GetPage(page);
			const std::span<const uint32> names = bReadNames ? assets.Name.GetPage(page) : std::span<const uint32>();
			const uint32 rows = static_cast<uint32>(files.size());
			for (uint32 i = 0u; i < rows; ++i)
			{
				const uint32 file = files[i];
				const reflect::TypeId type = types[i];
				if (file == InvalidRow || type >= allowedCount || allowed[type] == 0u)
				{
					continue;
				}
				++candidates;
				SRowContext context;
				context.Value = page * RegistryPageRows + i;
				context.Asset = context.Value;
				context.File = file;
				context.Type = type;
				context.TypeRow = bNeedTypeRow ? assets.TypeRow[context.Value] : InvalidRow;
				context.Name = bReadNames ? names[i] : InvalidRow;
				if (Filter(context))
				{
					Out.push_back(MakeResult(context));
				}
			}
		}
		OutCandidates += candidates;
	}

	void ScanTypeTable (reflect::TypeId Type, std::vector<SResult>& Out, uint32& OutCandidates)
	{
		const SQueryNode& root = Plan.Root;
		if (root.AllowedTypes[Type] == 0u)
		{
			return;
		}
		// Which rows the scope admits: asset rows, sub-entry rows (refined by label below), or both.
		bool bAssets = false;
		bool bSubs = false;
		bool bClassify = false;
		bool bWantRows = false;
		switch (Plan.Records)
		{
		case ERecordScope::Assets:
			bAssets = true;
			bSubs = Plan.AdmittedSubAssets[Type] != 0u;
			bClassify = true;
			break;
		case ERecordScope::Rows:
			bSubs = true;
			bClassify = true;
			bWantRows = true;
			break;
		case ERecordScope::SubAssets:
			bSubs = true;
			bClassify = true;
			break;
		case ERecordScope::All:
			bAssets = true;
			bSubs = true;
			break;
		}
		if (!bAssets && !bSubs)
		{
			return;
		}
		// Records Assets with the type admitted by an alternative only: each sub-asset asks which node admits it.
		const bool bCheckAdmission = Plan.Records == ERecordScope::Assets && bSubs && root.AdmittedSubAssets[Type] == 0u;
		const CTypeTable& table = Tables.Types[Type];
		const uint32 rows = table.Records.Size();
		if (table.LiveRows == 0u || rows == 0u)
		{
			return;
		}

		// Live rows of the admitted kinds.
		std::vector<uint64>& masks = Buffers.Masks;
		masks.assign((rows + 63u) / 64u, 0u);
		constexpr uint32 WordsPerPage = RegistryPageRows / 64u;
		for (uint32 page = 0u; page < table.Records.GetPageCount(); ++page)
		{
			const std::span<const uint32> records = table.Records.GetPage(page);
			const uint32 count = static_cast<uint32>(records.size());
			for (uint32 word = 0u; word * 64u < count; ++word)
			{
				const uint32 index = page * WordsPerPage + word;
				const uint32 base = word * 64u;
				const uint32 n = count - base < 64u ? count - base : 64u;
				uint64 bits = 0u;
				if (bSubs && bAssets)
				{
					bits = n == 64u ? ~uint64(0u) : (uint64(1) << n) - 1u;
				}
				else
				{
					// Bit 31 of each record value (SubEntryBit) gathered into a word, eight rows at a time.
					const uint32 flip = bSubs ? 0u : 1u;
					alignas(8) uint8 flags[64];
					for (uint32 i = 0u; i < n; ++i)
					{
						flags[i] = static_cast<uint8>((records[base + i] >> 31u) ^ flip);
					}
					for (uint32 i = n; i < 64u; ++i)
					{
						flags[i] = 0u;
					}
					for (uint32 group = 0u; group < 8u; ++group)
					{
						uint64 chunk = 0u;
						std::memcpy(&chunk, flags + group * 8u, 8u);
						bits |= ((chunk * 0x0102040810204080ull) >> 56u) << (group * 8u);
					}
				}
				masks[index] = bits & ~table.Dead.GetWord(index);
			}
		}
		OutCandidates += table.LiveRows;

		for (const SColumnTest& test : root.TypeTests[Type])
		{
			ApplyColumnTest(table, test, masks);
		}

		uint32 survivors = 0u;
		for (const uint64 mask : masks)
		{
			survivors += static_cast<uint32>(std::popcount(mask));
		}
		Out.reserve(Out.size() + survivors);
		// Rows of one table record are contiguous: the previous row's file is usually this row's.
		uint32 lastAsset = InvalidRow;
		uint32 lastFile = InvalidRow;
		uint64 lastFileKey = 0u;
		// A table's hits ascend by row, and so do their sub-entries' rows: page cursors read the columns.
		CColumnCursor<uint32> records(table.Records);
		CColumnCursor<uint32> owners(Tables.SubEntries.Owner);
		CColumnCursor<uint32> keys(Tables.SubEntries.Key);
		CColumnCursor<uint32> labelRanks(Tables.SubEntries.LabelRank);
		for (uint32 word = 0u; word < masks.size(); ++word)
		{
			uint64 remaining = masks[word];
			while (remaining != 0u)
			{
				const uint32 bit = static_cast<uint32>(std::countr_zero(remaining));
				remaining &= remaining - 1u;
				const uint32 row = word * 64u + bit;
				const uint32 value = records[row];
				// The context from what the scan knows: the type and its row are this table's.
				SRowContext context;
				context.Value = value;
				context.Type = Type;
				context.TypeRow = row;
				uint64 subKey = 0u;
				if ((value & SubEntryBit) != 0u)
				{
					context.Sub = value & ~SubEntryBit;
					if (bClassify && IsRowKey(keys[context.Sub]) != bWantRows)
					{
						continue;
					}
					context.Asset = owners[context.Sub];
					subKey = static_cast<uint64>(labelRanks[context.Sub]) + 1u;
				}
				else
				{
					context.Asset = value;
				}
				if (context.Asset != lastAsset)
				{
					lastAsset = context.Asset;
					lastFile = Tables.Assets.File[context.Asset];
					lastFileKey = static_cast<uint64>(Tables.Files.PathRank[lastFile]) << 32u;
				}
				context.File = lastFile;
				context.PathKey = lastFileKey | subKey;
				if (root.bHasRowTests && (!PassesCheapTests(root, context) || (!root.bOnlyCheapRowTests && !MatchesNode(root, context, true))))
				{
					continue;
				}
				if (bCheckAdmission && context.Sub != InvalidRow && !AdmitsSubAsset(root, context))
				{
					continue;
				}
				Out.push_back(MakeResult(context));
			}
		}
	}

	// ---- Results and order ----

	[[nodiscard]] SResult MakeResult (const SRowContext& Context)
	{
		SResult result;
		result.Value = Context.Value;
		result.Asset = Context.Asset;
		result.Class = OrderAbsent;
		result.PathKey = Context.PathKey != ~uint64(0u) ? Context.PathKey : (static_cast<uint64>(Tables.Files.PathRank[Context.File]) << 32u)
			| (Context.Sub != InvalidRow ? static_cast<uint64>(Tables.SubEntries.LabelRank[Context.Sub]) + 1u : 0u);
		const SOrderSpec& order = Plan.Order;
		if (order.Kind == EOrderKind::None)
		{
			return result;   // the path is the order
		}
		if (order.Kind == EOrderKind::Tag)
		{
			const uint32 key = Context.Type < order.KeyPerType.size() ? order.KeyPerType[Context.Type] : InvalidRow;
			if (key != InvalidRow && Context.TypeRow != InvalidRow)
			{
				const CTypeTable& table = Tables.Types[Context.Type];
				const STagColumn& column = table.Columns[key];
				if (column.PresentBits.Test(Context.TypeRow))
				{
					const uint64 bits = column.Values[Context.TypeRow];   // a MultiValue key's first value
					switch (table.Keys[key].Type)
					{
					case ETagType::Double:
						// NaN has no place among numbers (it would make the order non-transitive): it sorts as absent.
						if (!std::isnan(std::bit_cast<double>(bits)))
						{
							result.Class = OrderReal;
							result.Bits = bits;
						}
						break;
					case ETagType::Name:
						result.Class = OrderText;
						result.Bits = bits;
						result.Text = Tables.Names.GetFolded(static_cast<uint32>(bits));
						result.TextSource = TextFromNames;
						break;
					case ETagType::String:
						result.Class = OrderText;
						result.Bits = bits;
						result.Text = Tables.Strings.GetFolded(static_cast<uint32>(bits));
						result.TextSource = TextFromStrings;
						break;
					default:
						result.Class = OrderInt;
						result.Bits = bits;
						break;
					}
				}
			}
		}
		else if (order.Kind == EOrderKind::System)
		{
			SetSystemOrder(Context, result);
		}
		return result;
	}

	void SetSystemOrder (const SRowContext& Context, SResult& Result)
	{
		const ESystemColumn column = Plan.Order.Column;
		if (column == ESystemColumn::Path)
		{
			Result.Class = OrderPath;
			return;
		}
		bool bFirst = true;
		ForEachSystemValue(Tables, &Plan, Context, column, true, Scratch, [&] (const SCell& Cell)
		{
			if (!bFirst)
			{
				return;
			}
			bFirst = false;
			switch (column)
			{
			case ESystemColumn::Type:
			case ESystemColumn::ImportStatus:
			case ESystemColumn::CookRule:
				// By name, so the order reads alphabetically in a result table.
				Result.Class = OrderText;
				Result.Text = column == ESystemColumn::Type ? Plan.FoldedTypeNames[Context.Type].View() : Cell.Text;
				Result.TextSource = TextIsRaw;
				break;
			case ESystemColumn::Name:
			case ESystemColumn::Folder:
			case ESystemColumn::Labels:
			case ESystemColumn::PrimaryName:
				Result.Class = OrderText;
				Result.Text = Cell.Text;
				Result.TextSource = TextFromColumn;
				break;
			default:
				Result.Class = OrderInt;
				Result.Bits = Cell.Bits;
				break;
			}
		});
	}

	// The raw spelling of a text order key: the tie-break between texts equal under the fold.
	[[nodiscard]] FStringView GetRawText (const SResult& Result) const
	{
		switch (Result.TextSource)
		{
		case TextFromNames:
			return Tables.Names.Get(static_cast<uint32>(Result.Bits));
		case TextFromStrings:
			return Tables.Strings.Get(static_cast<uint32>(Result.Bits));
		case TextFromColumn:
		{
			FStringView raw;
			FString scratch;
			ForEachSystemValue(Tables, &Plan, MakeContext(Tables, Result.Value), Plan.Order.Column, false, scratch, [&] (const SCell& Cell)
			{
				if (raw.IsEmpty())
				{
					raw = Cell.Text;   // a view into the pools: $Name, $Folder, $Labels and $PrimaryName never compose text
				}
			});
			return raw;
		}
		default:
			return Result.Text;
		}
	}

	// File path (folded, then bytes), then the label (the asset record first): PathKey (SResult).
	[[nodiscard]] static int32 ComparePaths (const SResult& A, const SResult& B) noexcept
	{
		if (A.PathKey != B.PathKey)
		{
			return A.PathKey < B.PathKey ? -1 : 1;
		}
		return A.Value == B.Value ? 0 : (A.Value < B.Value ? -1 : 1);   // never two live records; keep the order total
	}

	// The order key alone: absent values sort last in either direction.
	[[nodiscard]] int32 CompareKeys (const SResult& A, const SResult& B) const noexcept
	{
		const auto direction = [this] (int32 Compared) { return Plan.Order.bAscending ? Compared : -Compared; };
		if (A.Class == OrderAbsent || B.Class == OrderAbsent)
		{
			return A.Class == B.Class ? 0 : (A.Class == OrderAbsent ? 1 : -1);
		}
		if (A.Class == OrderPath)
		{
			return direction(ComparePaths(A, B));
		}
		const bool bNumberA = A.Class == OrderInt || A.Class == OrderReal;
		const bool bNumberB = B.Class == OrderInt || B.Class == OrderReal;
		if (bNumberA && bNumberB)
		{
			if (A.Class == OrderInt && B.Class == OrderInt)
			{
				const int64 a = static_cast<int64>(A.Bits);
				const int64 b = static_cast<int64>(B.Bits);
				return direction((a > b) - (a < b));
			}
			const double a = A.Class == OrderInt ? static_cast<double>(static_cast<int64>(A.Bits)) : std::bit_cast<double>(A.Bits);
			const double b = B.Class == OrderInt ? static_cast<double>(static_cast<int64>(B.Bits)) : std::bit_cast<double>(B.Bits);
			return direction((a > b) - (a < b));
		}
		if (A.Class != B.Class)
		{
			return direction(A.Class < B.Class ? -1 : 1);
		}
		int32 compared = Sign(A.Text.Compare(B.Text));
		if (compared == 0)
		{
			compared = Sign(GetRawText(A).Compare(GetRawText(B)));
		}
		return direction(compared);
	}

	[[nodiscard]] bool Less (const SResult& A, const SResult& B) const noexcept
	{
		if (Plan.Order.Kind != EOrderKind::None)
		{
			const int32 compared = CompareKeys(A, B);
			if (compared != 0)
			{
				return compared < 0;
			}
		}
		return ComparePaths(A, B) < 0;
	}

	// ---- Path order without an order key ----

	/**
	 * The whole result in path order. The scans emit a file's hits together (its rows are contiguous in a type
	 * table), so the files sort first, one entry per run of hits, by PathRank; each hit then gets its file's place
	 * in that order and its label rank as a small key (a few radix digits at most), and only a result whose keys are
	 * not in order already is sorted by them. Stable throughout; two live records never share a PathKey.
	 */
	void SortByPath (std::vector<SResult>& Results) const
	{
		const uint32 count = static_cast<uint32>(Results.size());
		if (count < 2u)
		{
			return;
		}
		struct SRun
		{
			uint32 Rank = 0u;
			uint32 Begin = 0u;
			uint32 End = 0u;
		};
		std::vector<SRun> runs;
		uint32 maxLabel = 0u;
		for (uint32 i = 0u; i < count;)
		{
			uint32 end = i + 1u;
			while (end < count && Results[end].Asset == Results[i].Asset)
			{
				++end;
			}
			runs.push_back(SRun { static_cast<uint32>(Results[i].PathKey >> 32u), i, end });
			for (uint32 j = i; j < end; ++j)
			{
				maxLabel = (std::max)(maxLabel, static_cast<uint32>(Results[j].PathKey));
			}
			i = end;
		}
		{
			std::vector<SRun> scratch;
			RadixSortByKey(runs, scratch, [] (const SRun& Run) { return static_cast<uint64>(Run.Rank); });
		}
		const uint32 labelBits = static_cast<uint32>(std::bit_width(maxLabel));
		std::vector<std::pair<uint32, uint32>>& keys = Buffers.Keys;   // (file place << labelBits | label rank, hit)
		keys.clear();
		keys.reserve(count);
		uint64 file = 0u;
		bool bWide = false;
		for (size_t r = 0u; r < runs.size(); ++r)
		{
			if (r == 0u || runs[r].Rank != runs[r - 1u].Rank)
			{
				++file;
			}
			const uint64 high = file << labelBits;
			bWide = bWide || high > 0xFFFFFFFFull;
			for (uint32 i = runs[r].Begin; i < runs[r].End; ++i)
			{
				keys.emplace_back(static_cast<uint32>(high | static_cast<uint32>(Results[i].PathKey)), i);
			}
		}
		if (bWide)
		{
			// More files times labels than 32 bits hold: the full PathKeys.
			std::vector<std::pair<uint64, uint32>> wide(count);
			for (uint32 i = 0u; i < count; ++i)
			{
				wide[i] = { Results[i].PathKey, i };
			}
			std::vector<std::pair<uint64, uint32>> scratch;
			RadixSortByKey(wide, scratch, [] (const std::pair<uint64, uint32>& Key) { return Key.first; });
			for (uint32 i = 0u; i < count; ++i)
			{
				keys[i].second = wide[i].second;
			}
		}
		else if (!std::is_sorted(keys.begin(), keys.end(), [] (const auto& A, const auto& B) { return A.first < B.first; }))
		{
			RadixSortByKey(keys, Buffers.KeyScratch, [] (const std::pair<uint32, uint32>& Key) { return static_cast<uint64>(Key.first); });
		}
		// Results[i] = old Results[keys[i].second], in place: follow each cycle of the permutation.
		for (uint32 i = 0u; i < count; ++i)
		{
			if (keys[i].second == i || keys[i].second == ~0u)
			{
				continue;
			}
			SResult carried = std::move(Results[i]);
			uint32 at = i;
			for (;;)
			{
				const uint32 from = keys[at].second;
				keys[at].second = ~0u;
				if (from == i)
				{
					Results[at] = std::move(carried);
					break;
				}
				Results[at] = std::move(Results[from]);
				at = from;
			}
		}
	}
};
}


// ---------------- Public API ----------------

bool CRegistryView::Compile (const SAssetQuery& Query, SCompiledQuery& Out, SDiagnostic* OutError) const
{
	const CRegistryView& View = *this;
	Out = SCompiledQuery {};
	std::shared_ptr<SQueryPlan> plan = std::make_shared<SQueryPlan>();
	std::vector<SDiagnostic> notes;
	CQueryCompiler compiler(View, *plan, notes);
	if (!compiler.Compile(Query))
	{
		if (OutError != nullptr)
		{
			compiler.FillError(*OutError);
		}
		return false;
	}
	Out.Revision = View.GetRevision();
	Out.Store = GetTables(View).Mounts;
	Out.Plan = std::move(plan);
	Out.Notes = std::move(notes);
	return true;
}

uint32 CRegistryView::Run (const SCompiledQuery& Query, std::vector<SRecordId>& Out, SQueryStats* OutStats) const
{
	const CRegistryView& View = *this;
	const uint64 start = platform::ReadTimestamp();
	Out.clear();
	SQueryStats stats;
	if (!Query.IsValid() || Query.Revision != View.GetRevision() || Query.Store != GetTables(View).Mounts)
	{
		stats.bWrongView = true;
		if (OutStats != nullptr)
		{
			*OutStats = stats;
		}
		return 0u;
	}
	const SRegistryTables& tables = GetTables(View);
	const SQueryPlan& plan = *Query.Plan;
	SQueryScratch& shared = GetQueryScratch();
	SQueryScratch own;
	SQueryScratch& scratch = shared.bInUse ? own : shared;
	scratch.bInUse = true;
	CQueryRunner runner(tables, plan, scratch);
	std::vector<SResult>& results = scratch.Results;
	results.clear();
	runner.Collect(results, stats.Candidates);
	const uint64 scanned = platform::ReadTimestamp();
	runner.Sort(results);

	const uint32 matched = static_cast<uint32>(results.size());
	const uint64 first = (std::min)(static_cast<uint64>(plan.Offset), static_cast<uint64>(matched));
	const uint64 last = plan.Limit != 0u ? (std::min)(first + plan.Limit, static_cast<uint64>(matched)) : matched;
	Out.reserve(static_cast<size_t>(last - first));
	const uint32 revision = static_cast<uint32>(tables.Revision);
	for (uint64 i = first; i < last; ++i)
	{
		Out.push_back(SRecordId { results[static_cast<size_t>(i)].Value, revision });
	}
	scratch.Release();
	const uint64 end = platform::ReadTimestamp();
	stats.Matched = matched;
	stats.Returned = static_cast<uint32>(Out.size());
	stats.ScanMilliseconds = platform::TimestampToMilliseconds(scanned - start);
	stats.SortMilliseconds = platform::TimestampToMilliseconds(end - scanned);
	stats.Milliseconds = platform::TimestampToMilliseconds(end - start);
	if (OutStats != nullptr)
	{
		*OutStats = stats;
	}
	return matched;
}

std::optional<uint32> CRegistryView::RunText (FStringView Text, std::vector<SRecordId>& Out, SDiagnostic* OutError, SQueryStats* OutStats,
	std::vector<SDiagnostic>* OutNotes) const
{
	Out.clear();
	if (OutNotes != nullptr)
	{
		OutNotes->clear();
	}
	const std::optional<SAssetQuery> query = SAssetQuery::Parse(Text, OutError);
	if (!query)
	{
		return std::nullopt;
	}
	SCompiledQuery compiled;
	if (!Compile(*query, compiled, OutError))
	{
		return std::nullopt;
	}
	const uint32 matched = Run(compiled, Out, OutStats);
	if (OutNotes != nullptr)
	{
		*OutNotes = std::move(compiled.Notes);
	}
	return matched;
}

void ForEachColumnValue (const CRegistryView& View, SRecordId Record, FStringView Key, TFunctionRef<void (const STagValue&)> Visit)
{
	if (!View.IsValid(Record))
	{
		return;
	}
	if (!Key.StartsWith('$'))
	{
		View.ForEachTagValue(Record, Key, Visit);
		return;
	}
	const std::optional<ESystemColumn> column = FindSystemColumn(Key);
	if (!column)
	{
		return;
	}
	const SRegistryTables& tables = GetTables(View);
	const SRowContext context = MakeContext(tables, Record.Value);
	FString scratch;
	ForEachSystemValue(tables, nullptr, context, *column, false, scratch, [&] (const SCell& Cell)
	{
		switch (*column)
		{
		case ESystemColumn::Type:
		case ESystemColumn::Name:
		case ESystemColumn::Path:
		case ESystemColumn::Folder:
		case ESystemColumn::Labels:
		case ESystemColumn::PrimaryName:
		case ESystemColumn::ImportStatus:
		case ESystemColumn::CookRule:
			Visit(STagValue::FromName(Cell.Text));
			return;
		default:
			Visit(STagValue::FromInt64(static_cast<int64>(Cell.Bits)));
			return;
		}
	});
}

FString FormatColumnValue (const STagValue& Value)
{
	FString text;
	switch (Value.Type)
	{
	case ETagType::Int64:
		text.AppendNumber(Value.AsInt64());
		break;
	case ETagType::Double:
		text.AppendNumber(Value.AsDouble());
		break;
	case ETagType::Bool:
		text = Value.AsBool() ? "true" : "false";
		break;
	case ETagType::Name:
	case ETagType::String:
		text = Value.Text;
		break;
	case ETagType::Enum:
		text.AppendNumber(Value.Bits);
		break;
	case ETagType::AssetRef:
	case ETagType::RowRef:
		text.AppendFormat("{:016x}", Value.Bits);
		break;
	case ETagType::None:
		text = "-";
		break;
	}
	return text;
}

SColumnFormat GetColumnFormat (const CRegistryView& View, SRecordId Record, FStringView Key)
{
	SColumnFormat format;
	if (!View.IsValid(Record) || Key.StartsWith('$'))
	{
		return format;
	}
	const SRegistryTables& tables = GetTables(View);
	const SRowContext context = MakeContext(tables, Record.Value);
	const CTypeTable* table = FindTypeTable(tables, context.Type);
	if (table == nullptr)
	{
		return format;
	}
	for (const STagKeyDesc& desc : table->Keys)
	{
		const FStringView name = tables.Names.Get(desc.NameId);
		if (!EqualPortable(name, Key))
		{
			continue;
		}
		format.Unit = desc.UnitNameId != InvalidRow ? tables.Names.Get(desc.UnitNameId) : FStringView();
		if (desc.Type == ETagType::Enum)
		{
			if (const std::optional<uint32> key = FindTagKey(context.Type, name))
			{
				const reflect::STypeInfo* info = reflect::CTypeRegistry::Get().Get(GetTagKeys(context.Type)[*key].ValueType);
				if (info != nullptr)
				{
					format.EnumEntries = info->EnumEntries;
				}
			}
		}
		break;
	}
	return format;
}

FString FormatColumnValue (const STagValue& Value, const SColumnFormat& Format)
{
	if (Value.Type == ETagType::Enum)
	{
		for (const reflect::SEnumEntryInfo& entry : Format.EnumEntries)
		{
			if (static_cast<uint64>(entry.Value) == Value.Bits)
			{
				return FString(entry.Name);
			}
		}
	}
	FString text = FormatColumnValue(Value);
	if (!Format.Unit.IsEmpty() && (Value.Type == ETagType::Int64 || Value.Type == ETagType::Double))
	{
		text += ' ';
		text += Format.Unit;
	}
	return text;
}

FString FormatColumnValues (const CRegistryView& View, SRecordId Record, FStringView Key)
{
	FString text;
	bool bFirst = true;
	const SColumnFormat format = GetColumnFormat(View, Record, Key);
	ForEachColumnValue(View, Record, Key, [&] (const STagValue& Value)
	{
		if (!bFirst)
		{
			text += ", ";
		}
		text += FormatColumnValue(Value, format);
		bFirst = false;
	});
	return text;
}

void CollectColumnKeys (const CRegistryView& View, std::span<const SRecordId> Records, std::vector<FString>& Out)
{
	Out.clear();
	const SRegistryTables& tables = GetTables(View);
	std::vector<uint8> seen;
	for (const SRecordId record : Records)
	{
		if (!View.IsValid(record))
		{
			continue;
		}
		const reflect::TypeId type = MakeContext(tables, record.Value).Type;
		if (type < seen.size() && seen[type] != 0u)
		{
			continue;
		}
		if (type >= seen.size())
		{
			seen.resize(static_cast<size_t>(type) + 1u, 0u);
		}
		seen[type] = 1u;
		const CTypeTable* table = FindTypeTable(tables, type);
		if (table == nullptr)
		{
			continue;
		}
		for (const STagKeyDesc& desc : table->Keys)
		{
			if (HasAnyFlags(desc.Flags, ETagFlags::Hidden))
			{
				continue;
			}
			const FStringView name = tables.Names.Get(desc.NameId);
			if (std::none_of(Out.begin(), Out.end(), [&] (const FString& Known) { return EqualPortable(Known.View(), name); }))
			{
				Out.emplace_back(name);
			}
		}
	}
}

std::vector<SRecordId> GetGraphTargets (const SCompiledQuery& Query)
{
	std::vector<SRecordId> targets;
	if (Query.Plan != nullptr)
	{
		targets.reserve(Query.Plan->Graph.size());
		for (const SGraphSpec& spec : Query.Plan->Graph)
		{
			targets.push_back(SRecordId { spec.TargetRecord, static_cast<uint32>(Query.Revision) });
		}
	}
	return targets;
}

FString DescribeCompiledQuery (const SCompiledQuery& Query)
{
	return Query.IsValid() ? Query.Plan->Description : FString();
}
}
