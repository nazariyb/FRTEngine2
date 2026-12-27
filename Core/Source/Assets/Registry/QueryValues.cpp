#include "Assets/Registry/QueryValues.h"

#include <iterator>
#include <utility>

#include "Assets/AssetTypes.h"
#include "Assets/Registry/RegistryTables.h"
#include "Assets/Registry/TypeNames.h"
#include "Assets/Vcs/VcsStatusTable.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeRegistry.h"


namespace frt::assets::query_values
{
namespace
{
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
 * Decision 28 (§5.8), through ResolveTypeName (Registry/TypeNames.h, the one resolver of a typed type name): a type
 * name in reflect::CTypeRegistry first (a record type under the portable fold, then a former type name under the
 * fold), matching a record's reflected type, derived types through BaseName unless the term is exact (`type=`);
 * else in CAssetTypeRegistry (its name or a former name under the fold), matching a record's asset type, so
 * `type:frt.DataAsset` lists every data asset. Otherwise a short name - the segment after the last dot - resolved
 * when exactly one name across both registries has it under the portable fold (frt.Texture's reflected and asset
 * types are one name); several are a positioned error listing them.
 */
bool ResolveType (const SQueryType& Term, FIsQueryable IsQueryable, SResolvedType& Out, SQueryError& OutError)
{
	const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
	const CAssetTypeRegistry& assetTypes = CAssetTypeRegistry::Get();
	const uint32 typeCount = types.GetCount();
	const uint32 assetTypeCount = assetTypes.GetCount();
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
			if (candidate == Type)
			{
				continue;
			}
			// The base chain, bounded by the type count, so a malformed cycle cannot loop. Most types have none, so it is
			// walked before IsQueryable is asked.
			const reflect::STypeInfo* info = types.Get(candidate);
			for (uint32 depth = 0u; info != nullptr && info->Base != reflect::InvalidTypeId && depth < typeCount;
				++depth)
			{
				if (info->Base == Type)
				{
					if (IsQueryable(candidate))
					{
						Out.Types.push_back(candidate);
					}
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

	// Decision 28's rule, written once in Registry/TypeNames (as `resave --type` and a rule file resolve a name): the
	// record types the store can be asked for, released stubs with a table included, then the asset types.
	STypeNameScope scope;
	scope.bReleasedStubs = true;
	scope.bAssetTypes = true;
	const STypeNameResolution found = ResolveTypeName(
		Term.Name.View(), [&IsQueryable] (const reflect::STypeInfo& Info) { return IsQueryable(Info.Id); }, scope);
	if (found.Type != reflect::InvalidTypeId)
	{
		return finishReflected(found.Type);
	}
	if (found.AssetType != EAssetTypeIndex::Invalid)
	{
		return finishAsset(found.AssetType);
	}
	if (!found.Candidates.empty())
	{
		FString list;
		for (const FStringView full : found.Candidates)
		{
			list += list.IsEmpty() ? "" : ", ";
			list += full;
		}
		return OutError.Set(
			Term.Column, FString::Format("type '{}' names several types ({}): write the dotted name", Term.Name, list));
	}
	return OutError.Set(Term.Column, FString::Format("unknown type '{}'", Term.Name));
}

[[nodiscard]] EOp LowerOp (ECompare Op, EValueKind Kind) noexcept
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
bool CheckShape (const SQueryPredicate& Predicate, FStringView Key, EOp Op, EValueKind Kind, SQueryError& OutError)
{
	const bool bOrdering = Op == EOp::Lt || Op == EOp::Le || Op == EOp::Gt || Op == EOp::Ge;
	const bool bText = Op == EOp::Prefix || Op == EOp::Contains;
	if (bText && Kind != EValueKind::Text)
	{
		return OutError.Set(
			Predicate.Column,
			FString::Format("{} is not text: {} needs a Name or String key", Key, enum_::ToString(Predicate.Op)));
	}
	if (bOrdering && (Kind == EValueKind::Bool || Kind == EValueKind::Bits || Kind == EValueKind::TypeId))
	{
		return OutError.Set(Predicate.Column, FString::Format("{} has no order: it takes =, !=, ':' or in", Key));
	}
	const size_t count = Predicate.Values.size();
	if (Op == EOp::Exists || Op == EOp::Missing)
	{
		if (count != 0u)
		{
			return OutError.Set(
				Predicate.Column, FString::Format("{} {} takes no value", Key, enum_::ToString(Predicate.Op)));
		}
	}
	else if (Op == EOp::In ? count == 0u : count != 1u)
	{
		return OutError.Set(
			Predicate.Column,
			FString::Format(
				"{} {} takes {} value", Key, enum_::ToString(Predicate.Op), Op == EOp::In ? "at least one" : "one"));
	}
	return true;
}

// An enum literal by its entry's name (decision: `DamageType=Fire`, M5) or one of the entry's former names (M6 decision
// 8), in the settings readers' order (MatchEnumSetting, Pipeline/Rules.cpp): an entry's name byte for byte
// (reflect::FindEnumEntry), then under the portable fold, then a former name byte for byte (FindEnumEntry), then under
// the fold. Every spelling of an entry's name stays that entry, as it was before any former name was added, and a text
// that is a former name in any case is no other entry's name or former name (registration refuses that); a text that
// folds to two entries' names and is neither byte for byte finds the first entry declared, as it always has. The
// literal compiles to the entry's value as the tag's bits (sign-extended, as gathering stores it).
bool ConvertEnumLiteral (
	uint32 Column,
	FStringView Key,
	reflect::TypeId EnumType,
	FStringView Text,
	SCompiledValues& Out,
	SQueryError& OutError,
	bool* bOutNameMissing)
{
	const reflect::STypeInfo* info = reflect::CTypeRegistry::Get().Get(EnumType);
	bool bFormer = false;
	const reflect::SEnumEntryInfo* const exact = reflect::FindEnumEntry(*info, Text, &bFormer);
	const reflect::SEnumEntryInfo* found = exact != nullptr && !bFormer ? exact : nullptr;
	for (const reflect::SEnumEntryInfo& entry : info->EnumEntries)
	{
		if (found == nullptr && EqualPortable(entry.Name, Text))
		{
			found = &entry;
		}
	}
	found = found != nullptr ? found : exact;
	for (const reflect::SEnumEntryInfo& entry : info->EnumEntries)
	{
		for (const FStringView former : entry.FormerNames)
		{
			if (found == nullptr && EqualPortable(former, Text))
			{
				found = &entry;
			}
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
	if (bOutNameMissing != nullptr)
	{
		*bOutNameMissing = true;
	}
	return OutError.Set(
		Column, FString::Format("{} is an enum of {} ({}): '{}' is none of them", Key, info->Name, names, Text));
}

// An In list that mixes whole and fractional numbers compares as Real.
void FinishNumbers (EValueKind& Kind, SCompiledValues& Values)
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

// Orders a long In list, so that each row looks its value up. A short one is walked, as fast, and stays as it was written.
void FinishList (EOp Op, SCompiledValues& Values)
{
	constexpr size_t MaxWalked = 16u;
	if (Op != EOp::In
		|| (std::max)({ Values.Ints.size(), Values.Reals.size(), Values.Bits.size(), Values.Texts.size() })
			<= MaxWalked)
	{
		return;
	}
	std::erase_if(Values.Reals, [] (double Value) { return Value != Value; });   // it equals nothing, and has no place in an order
	std::sort(Values.Ints.begin(), Values.Ints.end());
	std::sort(Values.Reals.begin(), Values.Reals.end());
	std::sort(Values.Bits.begin(), Values.Bits.end());
	std::sort(
		Values.Texts.begin(), Values.Texts.end(),
		[] (const FString& A, const FString& B) { return A.View().Compare(B.View()) < 0; });
	Values.bSorted = true;
}

// One of a predicate's values for a key of KeyType read as Kind.
bool ConvertValue (
	uint32 Column,
	FStringView Key,
	ETagType KeyType,
	reflect::TypeId EnumType,
	const STagValue& Value,
	EValueKind Kind,
	FResolveReference ResolveReference,
	SCompiledValues& Out,
	SQueryError& OutError,
	bool* bOutEnumNameMissing)
{
	const bool bLiteral = Value.Type == ETagType::None;
	const FStringView text = Value.Text.View();
	const auto mismatch = [&] ()
	{
		return OutError.Set(
			Column,
			FString::Format("{} is {}, the value is {}", Key, enum_::ToString(KeyType), enum_::ToString(Value.Type)));
	};
	switch (Kind)
	{
		case EValueKind::Int:
		case EValueKind::Real:
			if (bLiteral)
			{
				if (Value.IsQuotedLiteral())
				{
					return OutError.Set(
						Column,
						FString::Format(
							"'{}' is quoted text and {} is a number: write the number unquoted", text, Key));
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
				return OutError.Set(Column, FString::Format("{} compares numbers: '{}' is not one", Key, text));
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
				return OutError.Set(Column, FString::Format("{} is true or false, not '{}'", Key, text));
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
			if (!bLiteral && Value.Type != KeyType && Value.Type != ETagType::Int64)
			{
				return mismatch();
			}
			if (KeyType == ETagType::AssetRef || KeyType == ETagType::RowRef)
			{
				return ResolveReference(Value, Column, Key, Out.Bits, OutError);
			}
			if (!bLiteral)
			{
				Out.Bits.push_back(Value.Bits);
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
				return ConvertEnumLiteral(Column, Key, EnumType, text, Out, OutError, bOutEnumNameMissing);
			}
			return OutError.Set(
				Column,
				FString::Format("{} is an enum of a type this process does not know: compare it by number", Key));
		case EValueKind::TypeId: break;
	}
	return mismatch();
}

// $CookRule, $ImportStatus and $Vcs by name or number.
bool ConvertEnumName (
	const SQueryPredicate& Predicate,
	ESystemColumn Column,
	const STagValue& Value,
	SCompiledValues& Out,
	SQueryError& OutError)
{
	if (Value.Type == ETagType::Int64 || Value.Type == ETagType::Enum)
	{
		Out.Bits.push_back(Value.Bits);
		return true;
	}
	const FStringView text = Value.Text.View();
	if (Column == ESystemColumn::Vcs)
	{
		if (const std::optional<EVcsState> state = FindVcsState(text))
		{
			Out.Bits.push_back(static_cast<uint64>(*state));
			return true;
		}
		return OutError.Set(
			Predicate.Column,
			FString::Format(
				"$Vcs takes clean, modified, added, deleted, untracked, conflicted, openedbyother, locked or outofdate, not "
				"'{}'",
				text));
	}
	if (Column == ESystemColumn::CookRule)
	{
		ECookRule rule = ECookRule::Auto;
		if (enum_::TryParse(text, &rule))
		{
			Out.Bits.push_back(static_cast<uint64>(rule));
			return true;
		}
		return OutError.Set(
			Predicate.Column,
			FString::Format("$CookRule takes Auto, Always, Never, EditorOnly or DevelopmentOnly, not '{}'", text));
	}
	EImportStatus status = EImportStatus::NotAnalyzed;
	if (enum_::TryParse(text, &status))
	{
		Out.Bits.push_back(static_cast<uint64>(status));
		return true;
	}
	return OutError.Set(
		Predicate.Column,
		FString::Format(
			"$ImportStatus takes NotAnalyzed, Analyzed, AnalyzeFailed or ImporterUnavailable, not '{}'", text));
}

// A term separator of a plan's description.
void AppendSeparator (FString& Out)
{
	if (!Out.IsEmpty())
	{
		Out += ' ';
	}
}
}


uint32 GetTypeCount () noexcept
{
	return reflect::CTypeRegistry::Get().GetCount();
}

FString Fold (FStringView Text)
{
	return FString(Text).FoldCase();
}

FStringLiteral GetOpName (EOp Op) noexcept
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

STypeScope MakeFullScope ()
{
	STypeScope scope;
	scope.Types.assign(GetTypeCount(), 1u);
	scope.Admitted.assign(GetTypeCount(), 0u);
	return scope;
}

bool CompileTypeTerms (
	std::span<const SQueryType> Terms,
	FIsQueryable IsQueryable,
	STypeScope& InOutScope,
	SAssetTypeTerms& OutAssetTypes,
	FString* Describe,
	SQueryError& OutError)
{
	if (Terms.empty())
	{
		return true;
	}
	const uint32 typeCount = static_cast<uint32>(InOutScope.Types.size());
	std::vector<uint8> own(typeCount, 0u);
	std::vector<uint8> ownReflected(typeCount, 0u);
	std::vector<uint8> ownAssets;
	if (Describe != nullptr)
	{
		AppendSeparator(*Describe);
		*Describe += "types:";
	}
	for (size_t i = 0u; i < Terms.size(); ++i)
	{
		SResolvedType resolved;
		if (!ResolveType(Terms[i], IsQueryable, resolved, OutError))
		{
			return false;
		}
		if (Describe != nullptr)
		{
			*Describe += i == 0u ? "" : ",";
			*Describe += resolved.Name;
		}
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
				if (IsQueryable(type)
					&& std::find(resolved.AssetTypes.begin(), resolved.AssetTypes.end(), GetDefaultAssetType(type))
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
				InOutScope.Admitted[type] = 1u;
			}
		}
	}
	if (!ownAssets.empty())
	{
		OutAssetTypes.AssetTypes = std::move(ownAssets);
		OutAssetTypes.OwnTypes = std::move(ownReflected);
	}
	for (uint32 t = 0u; t < typeCount; ++t)
	{
		InOutScope.Types[t] = InOutScope.Types[t] != 0u && own[t] != 0u ? 1u : 0u;
		InOutScope.Admitted[t] = InOutScope.Admitted[t] != 0u && InOutScope.Types[t] != 0u ? 1u : 0u;
	}
	InOutScope.bExplicit = true;
	return true;
}

bool CheckGroupDepth (const SAssetQuery& Query, uint32 Depth, SQueryError& OutError)
{
	return Query.AnyOfGroups.empty() || Depth <= MaxGroupDepth
		|| OutError.Set(0u, FString::Format("groups nested deeper than {}", MaxGroupDepth));
}

bool CompileKeyValues (
	const SQueryPredicate& Predicate,
	FStringView Key,
	ETagType KeyType,
	reflect::TypeId EnumType,
	FResolveReference ResolveReference,
	SCompiledTest& Out,
	SQueryError& OutError,
	bool* bOutEnumNameMissing)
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
		case ETagType::None: return OutError.Set(Predicate.Column, FString::Format("{} has no value type", Key));
	}
	Out.Op = LowerOp(Predicate.Op, kind);
	if (!CheckShape(Predicate, Key, Out.Op, kind, OutError))
	{
		return false;
	}
	for (const STagValue& value : Predicate.Values)
	{
		if (!ConvertValue(
			Predicate.Column, Key, KeyType, EnumType, value, kind, ResolveReference, Out.Values, OutError,
			bOutEnumNameMissing))
		{
			return false;
		}
	}
	FinishNumbers(kind, Out.Values);
	FinishList(Out.Op, Out.Values);
	Out.Kind = kind;
	return true;
}

bool CompileSystemValues (
	const SQueryPredicate& Predicate,
	ESystemColumn Column,
	FIsQueryable IsQueryable,
	SCompiledTest& Out,
	SQueryError& OutError)
{
	const FStringView key = GetSystemColumnName(Column);
	EValueKind kind = EValueKind::Int;
	switch (Column)
	{
		case ESystemColumn::Type:
			// By id, except prefix and substring, which read the dotted name.
			kind = Predicate.Op == ECompare::Prefix || Predicate.Op == ECompare::Contains
				? EValueKind::Text
				: EValueKind::TypeId;
			break;
		case ESystemColumn::Name:
		case ESystemColumn::Path:
		case ESystemColumn::Folder:
		case ESystemColumn::Labels:
		case ESystemColumn::PrimaryName: kind = EValueKind::Text; break;
		case ESystemColumn::ImportStatus:
		case ESystemColumn::CookRule:
		case ESystemColumn::Vcs: kind = EValueKind::Bits; break;
		case ESystemColumn::Size:
		case ESystemColumn::Problems:
		case ESystemColumn::Referencers:
		case ESystemColumn::Dependencies:
		case ESystemColumn::Chunk: kind = EValueKind::Int; break;
	}
	Out.Op = LowerOp(Predicate.Op, kind);
	if (!CheckShape(Predicate, key, Out.Op, kind, OutError))
	{
		return false;
	}
	const auto noReference = [] (const STagValue&, uint32, FStringView, std::vector<uint64>&, SQueryError&)
	{
		return false;
	};   // no system column is one
	for (const STagValue& value : Predicate.Values)
	{
		if (kind == EValueKind::TypeId)
		{
			if (value.Type != ETagType::None && value.Type != ETagType::Name)
			{
				return OutError.Set(
					Predicate.Column,
					FString::Format("$Type takes a type name, not a {} value", enum_::ToString(value.Type)));
			}
			// $Type is equality (no derived types); an asset type stands for the record types whose records have it.
			SQueryType term { value.Text, false, Predicate.Column };
			SResolvedType resolved;
			if (!ResolveType(term, IsQueryable, resolved, OutError))
			{
				return false;
			}
			if (resolved.AssetType == EAssetTypeIndex::Invalid)
			{
				Out.Values.Bits.push_back(resolved.Types.front());
				continue;
			}
			const size_t before = Out.Values.Bits.size();
			for (uint32 t = 0u; t < GetTypeCount(); ++t)
			{
				if (IsQueryable(static_cast<reflect::TypeId>(t))
					&& GetDefaultAssetType(static_cast<reflect::TypeId>(t)) == resolved.AssetType)
				{
					Out.Values.Bits.push_back(t);
				}
			}
			if (Out.Values.Bits.size() == before)
			{
				Out.Values.Bits.push_back(reflect::InvalidTypeId);   // no record type has it: matches nothing
			}
			continue;
		}
		if (kind == EValueKind::Bits)
		{
			if (!ConvertEnumName(Predicate, Column, value, Out.Values, OutError))
			{
				return false;
			}
			continue;
		}
		if (!ConvertValue(
			Predicate.Column, key, kind == EValueKind::Text ? ETagType::Name : ETagType::Int64,
			reflect::InvalidTypeId, value, kind, noReference, Out.Values, OutError, nullptr))
		{
			return false;
		}
	}
	FinishNumbers(kind, Out.Values);
	FinishList(Out.Op, Out.Values);
	Out.Kind = kind;
	return true;
}

reflect::TypeId FindEnumOfKey (reflect::TypeId Type, FStringView KeyName)
{
	const std::optional<uint32> key = FindTagKey(Type, KeyName);
	if (!key)
	{
		return reflect::InvalidTypeId;
	}
	const reflect::STagKeyInfo& info = GetTagKeys(Type)[*key];
	const reflect::STypeInfo* valueType = reflect::CTypeRegistry::Get().Get(info.ValueType);
	return info.Type == ETagType::Enum && valueType != nullptr && !valueType->EnumEntries.empty()
		? info.ValueType
		: reflect::InvalidTypeId;
}

bool CompileKeyPredicate (
	const SQueryPredicate& Predicate,
	const STypeScope& Scope,
	TFunctionRef<bool(reflect::TypeId Type, SScopedKey& Out)> FindKey,
	FResolveReference ResolveReference,
	TFunctionRef<void(reflect::TypeId Type, SCompiledTest&& Test)> OnTest,
	std::vector<uint8>& InOutAllowed,
	FString* Describe,
	SQueryError& OutError)
{
	const uint32 typeCount = static_cast<uint32>(Scope.Types.size());
	std::vector<uint8> declares(typeCount, 0u);
	FString typed;
	uint32 declaring = 0u;
	SQueryError skipped;
	SCompiledTest last;
	for (uint32 t = 0u; t < typeCount; ++t)
	{
		const reflect::TypeId type = static_cast<reflect::TypeId>(t);
		SScopedKey key;
		if (Scope.Types[t] == 0u || !FindKey(type, key))
		{
			continue;
		}
		const FStringView typeName = GetTypeName(type);
		SCompiledTest test;
		SQueryError error;
		bool bEnumNameMissing = false;
		if (!CompileKeyValues(
			Predicate, FString::Format("{}.{}", typeName, key.Name).View(), key.Type,
			key.Type == ETagType::Enum ? FindEnumOfKey(type, key.Name) : reflect::InvalidTypeId, ResolveReference,
			test, error, &bEnumNameMissing))
		{
			if (!bEnumNameMissing && key.bHasRows)
			{
				OutError = std::move(error);
				return false;
			}
			if (skipped.Message.IsEmpty())
			{
				skipped = std::move(error);
			}
			continue;
		}
		declares[t] = 1u;
		if (Describe != nullptr)
		{
			typed += declaring == 0u ? "" : ",";
			typed.AppendFormat("{}.{}", typeName, key.Name);
			last = test;
		}
		++declaring;
		OnTest(type, std::move(test));
	}
	if (declaring == 0u && !skipped.Message.IsEmpty())
	{
		OutError = std::move(skipped);
		return false;
	}
	if (declaring == 0u)
	{
		const FString renamed = DescribeRenamedKey(Scope, Predicate.Key.View());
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
			return OutError.Set(
				Predicate.Column,
				FString::Format("no type in scope ({}) has a tag '{}'{}", inScope, Predicate.Key, renamed));
		}
		return OutError.Set(Predicate.Column, FString::Format("no type has a tag '{}'{}", Predicate.Key, renamed));
	}
	for (uint32 t = 0u; t < typeCount; ++t)
	{
		InOutAllowed[t] = InOutAllowed[t] != 0u && declares[t] != 0u ? 1u : 0u;
	}
	if (Describe != nullptr)
	{
		AppendSeparator(*Describe);
		Describe->AppendFormat("where:{} {}", typed, GetOpName(last.Op));
		AppendValues(*Describe, last.Kind, last.Values);
	}
	return true;
}

FString FindRenamedKeyOf (reflect::TypeId Type, FStringView KeyName)
{
	const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
	for (const reflect::STagKeyInfo& key : GetTagKeys(Type))
	{
		// The key's path with, per field on it, its name or one of its former names: KeyName is one of them when every segment
		// of it matches and at least one does so by a former name.
		const reflect::STypeInfo* owner = types.Get(Type);
		FStringView rest = KeyName;
		bool bMatches = !key.FieldPath.empty();
		bool bFormer = false;
		for (size_t step = 0u; step < key.FieldPath.size() && bMatches; ++step)
		{
			// The struct a field's containers hold is the next step's owner.
			while (owner != nullptr && owner->Kind != reflect::EKind::Struct
				&& owner->Element != reflect::InvalidTypeId)
			{
				owner = types.Get(owner->Element);
			}
			if (owner == nullptr)
			{
				bMatches = false;
				break;
			}
			if (key.FieldPath[step] == reflect::FieldPathBaseStep)
			{
				owner = types.Get(owner->Base);
				continue;
			}
			if (key.FieldPath[step] >= owner->Fields.size())
			{
				bMatches = false;
				break;
			}
			const reflect::SFieldInfo& field = owner->Fields[key.FieldPath[step]];
			const SStringSplit split = rest.SplitFirst('.');
			const FStringView segment = split.bFound ? split.Left : rest;
			rest = split.bFound ? split.Right : FStringView();
			if (!EqualPortable(field.Name, segment))
			{
				bMatches = std::any_of(
					field.FormerNames.begin(), field.FormerNames.end(),
					[segment] (FStringView Former) { return EqualPortable(Former, segment); });
				bFormer = bFormer || bMatches;
			}
			owner = types.Get(field.Type);
		}
		if (bMatches && bFormer && rest.IsEmpty())
		{
			return FString(key.Name);
		}
	}
	return FString();
}

FString FindRenamedKey (const STypeScope& Scope, FStringView KeyName)
{
	for (uint32 t = 0u; t < Scope.Types.size(); ++t)
	{
		if (Scope.Types[t] != 0u)
		{
			if (FString name = FindRenamedKeyOf(static_cast<reflect::TypeId>(t), KeyName); !name.IsEmpty())
			{
				return name;
			}
		}
	}
	return FString();
}

FString DescribeRenamedKey (const STypeScope& Scope, FStringView KeyName)
{
	const FString name = FindRenamedKey(Scope, KeyName);
	return !name.IsEmpty() ? FString::Format(": `{}` is its name now", name) : FString();
}

FString DescribeUnknownColumn (FStringView Name)
{
	FString names;
	for (uint32 i = 0u; i < SystemColumnCount; ++i)
	{
		names += i == 0u ? "" : ", ";
		names += GetSystemColumnName(static_cast<ESystemColumn>(i));
	}
	return FString::Format("unknown column {} (known: {})", Name, names);
}

bool CheckOrderKey (
	const SQueryOrder& Order,
	const STypeScope& Scope,
	TFunctionRef<bool(reflect::TypeId Type)> FindKey,
	SQueryError& OutError)
{
	bool bAny = false;
	for (uint32 t = 0u; t < Scope.Types.size(); ++t)
	{
		if (Scope.Types[t] != 0u && FindKey(static_cast<reflect::TypeId>(t)))
		{
			bAny = true;
		}
	}
	if (!bAny)
	{
		return OutError.Set(
			Order.Column,
			FString::Format(
				"no type{} has a tag '{}' to order by{}", Scope.bExplicit ? " in scope" : "", Order.Key,
				DescribeRenamedKey(Scope, Order.Key.View())));
	}
	return true;
}
}
