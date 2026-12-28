#pragma once

#include <concepts>
#include <initializer_list>
#include <optional>
#include <span>
#include <type_traits>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Enum.h"
#include "Assets/AssetId.h"
#include "Assets/AssetRef.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Containers/String.h"
#include "Reflect/Builtins.h"


namespace frt
{
struct SDiagnostic;
}


/**
 * A registry query as a plain value (design §5.6, §5.7) and the text syntax that lowers to it (§5.8).
 *
 * SAssetQuery is what the Content Browser's search box, `FRT.bat assets query`, saved searches and C++ callers build;
 * it holds names and text, never registry ids, so it is built and kept anywhere (std containers and FString only,
 * any thread) and outlives every registry view. Compiling it against one view - type names to TypeIds with derived
 * types, tag names to key ids per type in scope, literals per key type, folders to pre-order intervals, labels to
 * name ids, ref:/dep: targets to records - is the query engine's job (Registry/QueryEngine, M3 G3), which reports an
 * unknown name with the Column recorded here.
 *
 * Semantics (UE's FARFilter: OR within a component, AND across components):
 * - Types, Folders, Guids and Tables match when any of their entries does (empty = no restriction).
 * - Labels must all hold (bExclude: must be absent). Predicates, TextTerms, Graph and SystemPredicates all hold.
 * - Each AnyOf group holds when at least one of its alternatives does; an alternative is a whole query of its own
 *   whose components AND with the enclosing ones (its Order, Limit and Records are unused).
 * - Records selects main assets, table rows, imported sub-assets or all; Order, LimitCount and OffsetCount shape the
 *   result.
 *
 * The reflected forms of §5.7 (OfType<T>(), Where(&T::Field, ...), M5) are defined at the end of this header, so a
 * caller needs nothing else (CRegistryView::GetTag(Record, &T::Field, Out) likewise in RegistryView.h).
 */
namespace frt::assets
{
/**
 * The typed C++ query API (design §5.7, M5): SAssetQuery::OfType<T>(), SAssetQuery::Where(&T::Field, Op, Value) and
 * CRegistryView::GetTag(Record, &T::Field, Out).
 *
 * A member pointer names a reflected field by its offset in the record type: the type registry's copy of that type
 * (TTypeTraits<T>::Name, FRT_DECLARE_TYPE) - or of a base, which sits at offset 0 - holds a field of that offset and of
 * M's size, and the field's serialized name is the tag key a query compares (a searchable field of a data asset or a
 * table row is a column by default, §5.2). So `Where(&SWeaponData::Damage, ECompare::Ge, 20.f)` is
 * `type:Game.WeaponData Damage>=20` with the key spelled by the compiler: a renamed member breaks the build.
 *
 * The record type is the member pointer's class unless named first: `&SWeapon::Price` of a field SWeapon inherits from
 * SItem has the type `int32 SItem::*` (C++ cannot tell it from `&SItem::Price`), so `Where(&SWeapon::Price, ...)` scopes
 * to Lookup.Item and every type derived from it; `Where<SWeapon>(&SWeapon::Price, ...)` scopes to the weapons. The named
 * type must derive from the member's class (CRecordOf). GetTag answers only for a record of the record type or of a type
 * derived from it, so a field read from an unrelated type that happens to share the key's name answers false.
 *
 * Which C++ values a reflected field's tag compares with: a bool with a bool, a number with a number (an int field
 * against 20.5 compares as a real), an enum with its own enum, an FString field with text, an asset reference with the
 * same reference type. Anything else - a row reference (its 16-byte key has no 64-bit tag form in M5), a struct, a
 * container, mismatched kinds - does not compile (TypedQuery.h's CanWhere pins it in tests). A field the registry does
 * not know (T unregistered, a transient member) gives a key no type has, so the query's compile fails and says which
 * field it was. Main thread or any thread, like the type registry's reads after registration.
 */
namespace typed_query
{
template <typename T> struct TIsAssetRef : std::false_type
{};


template <typename T> struct TIsAssetRef<TAssetRef<T>> : std::true_type
{};


template <typename T> struct TIsAssetRef<TSoftAssetRef<T>> : std::true_type
{};


template <typename T>
concept CTagNumber = std::is_arithmetic_v<T> && !std::same_as<T, bool>;

template <typename M>
concept CTagReadable =
	std::same_as<M, bool> || CTagNumber<M> || std::is_enum_v<M> || std::same_as<M, FString> || TIsAssetRef<M>::value;

template <typename M, typename V>
concept CTagComparable = (std::same_as<M, bool> && std::same_as<V, bool>)
	|| (CTagNumber<M> && CTagNumber<V>)
	|| (std::is_enum_v<M> && std::same_as<V, M>)
	|| (std::same_as<M, FString> && std::convertible_to<const V&, FStringView>)
	|| (TIsAssetRef<M>::value && std::same_as<V, M>);

/**
 * What CAssetManager::GetTag reads a field of type M into: M itself, or an asset reference's id. M is a type a reflected
 * field with one value can have, so CTagReadable's looser cases are out:
 * - a flag enum: its key holds a value for each flag that is set, and one of them is not the field;
 * - an enum without FRT_DECLARE_ENUM_REFLECTION and FRT_DECLARE_TYPE, and long double: no reflected field is of these types,
 *   only a transient member, which has no key.
 */
template <typename M, typename V>
concept CTagReadableAs =
	(std::integral<M> || std::same_as<M, float> || std::same_as<M, double> || std::same_as<M, FString>
		|| (enum_::ReflectedEnum<M> && reflect::TTypeTraits<M>::bDefined && !flags::IsFlagEnum<M>)
		|| TIsAssetRef<M>::value)
	&& std::same_as<V, std::conditional_t<TIsAssetRef<M>::value, SAssetId64, M>>;

// TRecord names the record type a member pointer of B's is read through: void (B itself) or a type derived from B.
template <typename TRecord, typename B>
concept CRecordOf = std::is_void_v<TRecord> || (std::is_class_v<TRecord> && std::is_base_of_v<B, TRecord>);

template <typename TRecord, typename B>
using TRecordOf = std::conditional_t<std::is_void_v<TRecord>, B, TRecord>;

// The serialized name of T's field at Offset whose size is Size (searching T, then its base chain); empty when none.
[[nodiscard]] FRT_CORE_API FStringView FindFieldKey (FStringView TypeName, uint32 Offset, uint32 Size) noexcept;

// The member's byte offset in T (no object is read or constructed).
template <typename T, typename M>
[[nodiscard]] uint32 GetMemberOffset (M T::* Field) noexcept
{
	alignas(T) unsigned char storage[sizeof(T)];
	const T* object = reinterpret_cast<const T*>(storage);
	return static_cast<uint32>(reinterpret_cast<const unsigned char*>(&(object->*Field)) - storage);
}

// The tag key of a reflected field of T, or a key no type has that names the field (so a compile says which one failed).
template <typename T, typename M>
[[nodiscard]] FString GetFieldKey (M T::* Field)
{
	static_assert(reflect::TTypeTraits<T>::bDefined, "not a reflected type: declare it with FRT_DECLARE_TYPE");
	const uint32 offset = GetMemberOffset(Field);
	const FStringView key = FindFieldKey(reflect::TTypeTraits<T>::Name, offset, static_cast<uint32>(sizeof(M)));
	return !key.IsEmpty()
		? FString(key)
		: FString::Format("<{}: no reflected field at offset {}>", FStringView(reflect::TTypeTraits<T>::Name), offset);
}

// A value as the tag value a query compiles against a field of type M (the encodings gathering stores, §6.3.3).
template <typename M, typename V>
[[nodiscard]] STagValue MakeTagValue (const V& Value)
{
	if constexpr (std::same_as<M, bool>)
	{
		return STagValue::FromBool(Value);
	}
	else if constexpr (CTagNumber<M>)
	{
		if constexpr (std::is_floating_point_v<V> || std::is_floating_point_v<M>)
		{
			return STagValue::FromDouble(static_cast<double>(Value));
		}
		else
		{
			return STagValue::FromInt64(static_cast<int64>(Value));
		}
	}
	else if constexpr (std::is_enum_v<M>)
	{
		// Signed enums sign-extend and unsigned ones zero-extend, as the registry reads a default (TypeRegistry.cpp).
		using TUnderlying = std::underlying_type_t<M>;
		STagValue value;
		value.Type = ETagType::Enum;
		value.Bits = std::is_signed_v<TUnderlying>
			? static_cast<uint64>(static_cast<int64>(static_cast<TUnderlying>(Value)))
			: static_cast<uint64>(static_cast<TUnderlying>(Value));
		return value;
	}
	else if constexpr (std::same_as<M, FString>)
	{
		if constexpr (std::is_array_v<V> || std::is_pointer_v<V>)
		{
			return STagValue::FromString(FStringView(static_cast<const char*>(Value)));   // a literal: up to its terminator
		}
		else
		{
			return STagValue::FromString(FStringView(Value));
		}
	}
	else
	{
		STagValue value;
		value.Type = ETagType::AssetRef;
		value.Bits = Value.Id.Value;
		return value;
	}
}

// A stored value read back as V (CTagReadableAs's second type). False, Out untouched, for a value of another kind: an
// integer or a real reads into any number type, converted.
template <typename V>
[[nodiscard]] bool ReadTagValue (const STagValue& Value, V& Out)
{
	if constexpr (std::same_as<V, bool>)
	{
		if (Value.Type != ETagType::Bool)
		{
			return false;
		}
		Out = Value.AsBool();
	}
	else if constexpr (CTagNumber<V>)
	{
		if (Value.Type != ETagType::Int64 && Value.Type != ETagType::Double)
		{
			return false;
		}
		Out = Value.Type == ETagType::Int64 ? static_cast<V>(Value.AsInt64()) : static_cast<V>(Value.AsDouble());
	}
	else if constexpr (std::is_enum_v<V>)
	{
		if (Value.Type != ETagType::Enum)
		{
			return false;
		}
		Out = static_cast<V>(static_cast<std::underlying_type_t<V>>(Value.Bits));
	}
	else if constexpr (std::same_as<V, FString>)
	{
		if (Value.Type != ETagType::Name && Value.Type != ETagType::String)
		{
			return false;
		}
		Out = Value.Text;
	}
	else
	{
		static_assert(std::same_as<V, SAssetId64>);
		if (Value.Type != ETagType::AssetRef)
		{
			return false;
		}
		Out = SAssetId64 { Value.Bits };
	}
	return true;
}
}


/**
 * The `is:` predicates of §5.8. The text names are kebab-case ("broken-ref"). Unsaved (the editor overlay, M5/M6)
 * parses today but has no data until its milestone, so it matches nothing yet (HasSystemPredicateData).
 */
enum class ESystemPredicate : uint8
{
	BrokenRef,     // has an Unresolved or ambiguous edge, or a row reference whose table is there without that row (REF002)
	Unused,        // nothing references it
	LegacyRef,     // holds legacy path references (ERecordFlags::LegacyReferences)
	Excluded,      // excluded by a rule (EFileClass::Excluded, ERecordFlags::TypeExcluded)
	Problem,       // has diagnostics
	StaleTags,     // tags from an older schema (ERecordFlags::StaleTags)
	Primary,       // a primary asset (ERecordFlags::Primary)
	Redirected,    // loaded through a redirect (ERecordFlags::LoadedThroughRedirect: a FormerName, a FormerTypeName, an
				   // upgrader), or has an edge resolved through an alias, a row pin or a FormerPath (REF006)
	Unsaved,       // has unsaved editor changes (M5/M6)
	PendingMeta,   // its file gets a meta (Asset/Raw, GetsMeta) and has none yet (FILES MetaState PendingMeta, M4)
};

inline constexpr uint32 SystemPredicateCount = 10u;

// "broken-ref", "unused", "legacy-ref", "excluded", "problem", "stale-tags", "primary", "redirected", "unsaved",
// "pending-meta".
[[nodiscard]] FRT_CORE_API FStringLiteral GetSystemPredicateName (ESystemPredicate Predicate) noexcept;
// By text name, ASCII case ignored; nullopt for anything else.
[[nodiscard]] FRT_CORE_API std::optional<ESystemPredicate> FindSystemPredicate (FStringView Name) noexcept;
// False for the predicates that match nothing until their milestone (Unsaved).
[[nodiscard]] FRT_CORE_API bool HasSystemPredicateData (ESystemPredicate Predicate) noexcept;

// Column: where the term starts in the query text (bytes, from 1); 0 for a term built in code. The query engine
// reports names it cannot resolve at this position.


struct SQueryType
{
	FString Name;   // a dotted type name, or a short name that must resolve uniquely
	bool bIncludeDerived = true;
	uint32 Column = 0u;
};


struct SQueryFolder
{
	FString MountPath;   // well-formed (IsWellFormedMountPath) when parsed from text
	bool bRecursive = true;
	uint32 Column = 0u;
};


struct SQueryLabel
{
	FString Label;
	bool bExclude = false;   // -label:Name
	uint32 Column = 0u;
};


struct SQueryTable
{
	SAssetId Table;   // built in code; invalid when named by text
	FString Name;     // table:Ammo - a mount path or a unique $Name, resolved at compile
	uint32 Column = 0u;
};


// Values: one for Eq Ne Lt Le Gt Ge Prefix Contains Match, one or more for In, none for Exists and Missing. Values
// parsed from text are untyped literals (STagValue::FromLiteral) until compile types them per key.
struct SQueryPredicate
{
	FString Key;   // a tag key or a system column ("$Size")
	ECompare Op = ECompare::Eq;
	std::vector<STagValue> Values;
	uint32 Column = 0u;
};


// References: records that reference the target (`ref:`, referencers). ReferencedBy: records the target references
// (`dep:`, dependencies).
enum class EQueryGraphDirection : uint8
{
	References,
	ReferencedBy,
};


struct SQueryGraph
{
	EQueryGraphDirection Direction = EQueryGraphDirection::References;
	SAssetId Target;            // built in code; invalid when named by text
	FString TargetText;         // a mount path (optional #label) or a unique $Name, resolved at compile
	bool bTransitive = false;   // ref:~X
	EDepFlags Mask {};          // edges followed: those with every bit of Mask (empty = all)
	uint32 Column = 0u;
};


struct SQuerySystemPredicate
{
	ESystemPredicate Predicate = ESystemPredicate::BrokenRef;
	uint32 Column = 0u;
};


struct SQueryText
{
	FString Text;   // case-insensitive substring of name or path
	uint32 Column = 0u;
};


struct SQueryOrder
{
	FString Key;
	bool bAscending = true;
	uint32 Column = 0u;
};


// How deep groups may nest: the parser refuses a deeper text.
inline constexpr uint32 MaxGroupDepth = 32u;

struct SAssetQuery;


inline constexpr uint32 kNoQueryTerm = ~0u;


/**
 * Where one term of a query stands in its text, in bytes: what the query bar draws as a chip and cuts out. A term is all that
 * belongs together: a group with its parentheses, `Key in (a, b)`, `order:Name desc`, a quoted phrase with its quotes.
 */
struct QueryTermRange_D
{
	uint32 Begin = 0u;
	uint32 End = 0u;                // behind the last byte
	uint32 Parent = kNoQueryTerm;   // the index of the group that holds it
	uint32 Alternative = 0u;        // how many `or` stand before it on its level
	bool bOption = false;           // rows, order: and limit:, which are the whole query's and no alternative's

	[[nodiscard]] bool operator== (const QueryTermRange_D&) const = default;
};


// One OR group: at least one alternative holds.
struct SQueryAnyOf
{
	std::vector<SAssetQuery> Alternatives;
};


struct FRT_CORE_API SAssetQuery
{
	std::vector<SQueryType> Types;
	std::vector<SQueryFolder> Folders;
	std::vector<SQueryLabel> Labels;
	std::vector<SAssetId> Guids;
	ERecordScope Records = ERecordScope::Assets;
	std::vector<SQueryTable> Tables;
	std::vector<SQueryPredicate> Predicates;
	std::vector<SQueryAnyOf> AnyOfGroups;
	std::vector<SQueryText> TextTerms;
	std::vector<SQueryGraph> Graph;
	std::vector<SQuerySystemPredicate> SystemPredicates;
	std::optional<SQueryOrder> Order;
	uint32 LimitCount = 0u;   // 0: no limit
	uint32 OffsetCount = 0u;

	SAssetQuery ();
	~SAssetQuery ();
	SAssetQuery (const SAssetQuery& Other);
	SAssetQuery (SAssetQuery&& Other) noexcept;
	SAssetQuery& operator= (const SAssetQuery& Other);
	SAssetQuery& operator= (SAssetQuery&& Other) noexcept;

	// ---- Builder (§5.7); each call adds to its component and returns *this ----
	SAssetQuery& OfType (FStringView TypeName, bool bIncludeDerived = true);
	SAssetQuery& InFolder (FStringView MountPath, bool bRecursive = true);
	SAssetQuery& WithLabel (FStringView Label);
	SAssetQuery& WithoutLabel (FStringView Label);
	SAssetQuery& WithId (const SAssetId& Id);
	SAssetQuery& Scope (ERecordScope InRecords);
	// Rows of that table (sets Records to Rows).
	SAssetQuery& RowsOf (const SAssetId& Table);
	SAssetQuery& RowsOf (FStringView TableName);
	SAssetQuery& Where (FStringView TagName, ECompare Op, STagValue Value);
	// Exists or Missing: no value.
	SAssetQuery& Where (FStringView TagName, ECompare Op);
	SAssetQuery& WhereIn (FStringView TagName, std::span<const STagValue> Values);
	SAssetQuery& AnyOf (std::initializer_list<SAssetQuery> Alternatives);
	SAssetQuery& AnyOf (std::vector<SAssetQuery> Alternatives);
	SAssetQuery& References (const SAssetId& Target, bool bTransitive = false, EDepFlags Mask = EDepFlags {});
	SAssetQuery& References (FStringView Target, bool bTransitive = false, EDepFlags Mask = EDepFlags {});
	SAssetQuery& ReferencedBy (const SAssetId& Source, bool bTransitive = false, EDepFlags Mask = EDepFlags {});
	SAssetQuery& ReferencedBy (FStringView Source, bool bTransitive = false, EDepFlags Mask = EDepFlags {});
	SAssetQuery& Is (ESystemPredicate Predicate);
	SAssetQuery& Text (FStringView Substring);
	SAssetQuery& OrderBy (FStringView TagName, bool bAscending = true);
	SAssetQuery& Limit (uint32 Count, uint32 Offset = 0u);

	// ---- Reflected forms (§5.7, M5; typed_query above, defined at the end of this header) ----
	// The type T names (TTypeTraits<T>::Name), with its derived types unless bIncludeDerived is false.
	template <typename T>
	SAssetQuery& OfType (bool bIncludeDerived = true);
	/**
	 * A comparison of the reflected field the member pointer names - found by its offset in the record type (or a base)
	 * through the type registry, so a renamed member breaks the build, not a query string - with a value it can compare
	 * with (typed_query::CTagComparable; anything else does not compile). Scopes the query to the record type when no
	 * type term names it: TRecord when given (`Where<SWeapon>(&SWeapon::Price, ...)` for an inherited field), else the
	 * member's class.
	 */
	template <typename TRecord = void, typename B, typename M, typename V>
		requires typed_query::CTagComparable<M, V> && typed_query::CRecordOf<TRecord, B>
	SAssetQuery& Where (M B::* Field, ECompare Op, const V& Value);
	// Exists or Missing on a reflected field.
	template <typename TRecord = void, typename B, typename M>
		requires typed_query::CTagReadable<M> && typed_query::CRecordOf<TRecord, B>
	SAssetQuery& Where (M B::* Field, ECompare Op);

	// True when no component restricts anything (Records, Order and Limit aside): every record of the scope matches.
	[[nodiscard]] bool IsUnrestricted () const noexcept;

	/**
	 * One line describing every component in a fixed order, columns left out: what tests compare and what `assets
	 * query --explain` can print. E.g. `type:Texture -label:Debug where:Width Ge 4096`.
	 */
	[[nodiscard]] FString Describe () const;

	/**
	 * The §5.8 text syntax. Terms separated by spaces AND together (by component, as above); `or` between terms ORs
	 * them (an AnyOf group); parentheses group. Terms:
	 *   rifle  "assault rifle"  'x'   text (case-insensitive substring of name or path); quoted phrase
	 *   type:Texture  t:Texture        type with derived types; type=frt.Texture  exact type
	 *   dir:/Project/Data              folder, recursive; dir=/Project/Data  that folder only
	 *   label:Boss  -label:Debug       label / without the label (only label: and vcs: terms take '-')
	 *   Key:v Key=v Key!=v Key<v Key<=v Key>v Key>=v   tag comparisons; ':' is Match (prefix for text, equality
	 *                                  otherwise, decided by compile); values may be quoted ('1' stays text)
	 *   Key in (a, b, "c d")           set membership
	 *   rows  table:Ammo               table rows / rows of one table (table: implies rows)
	 *   ref:X  ref:~X  dep:X           referencers / transitive referencers / dependencies (~ also for dep:)
	 *   is:broken-ref ...              system predicates (ESystemPredicate names)
	 *   vcs:modified  -vcs:clean       version control status (GetVcsStateName): $Vcs=modified, $Vcs!=clean
	 *   order:Key [asc|desc]  limit:N  ordering, limit (once each, outside parentheses; so is rows)
	 * Words: `or`, `rows`, `in` (before '('), `asc`/`desc` (after order:) and the term names above are keywords,
	 * ASCII case ignored; quote a word to search for it as text. A bare value runs to a space or a parenthesis.
	 *
	 * nullopt on an error, with OutError's Severity Error, Line 1, Column (bytes from 1, where the offending term
	 * starts) and Message set. An empty or blank text is a valid query that restricts nothing.
	 */
	[[nodiscard]] static std::optional<SAssetQuery> Parse (FStringView Text, SDiagnostic* OutError = nullptr);
	// The same, and where each term stands in Text: in the order they are written, a group before what it holds. Empty on an
	// error.
	[[nodiscard]] static std::optional<SAssetQuery> Parse (
		FStringView Text,
		SDiagnostic* OutError,
		std::vector<QueryTermRange_D>& OutTerms);
};


/**
 * Text without the terms at Cut (indices of Terms, which Parse gave for this Text). It parses, and holds every other term
 * unchanged. An alternative whose filters are all gone goes with one `or`, a group that is left empty goes whole; rows, order:
 * and limit: stay, as they are the whole query's. Blanks at a cut become one space. A word that would become a part of the term
 * it then stands behind (`order:Name x desc` without x) gets quotes; if it is a key (`order:Name x Desc in (1)`), the order gets
 * the `asc` that it left out.
 */
[[nodiscard]] FRT_CORE_API FString CutQueryTerms (
	FStringView Text,
	std::span<const QueryTermRange_D> Terms,
	std::span<const uint32> Cut);

[[nodiscard]] inline FString CutQueryTerm (FStringView Text, std::span<const QueryTermRange_D> Terms, uint32 Index)
{
	return CutQueryTerms(Text, Terms, std::span(&Index, 1u));
}


namespace typed_query
{
// Whether the query names T in a type term of its own (Where adds one when it does not).
template <typename T>
[[nodiscard]] bool NamesType (const SAssetQuery& Query) noexcept
{
	const FStringView name = reflect::TTypeTraits<T>::Name;
	for (const SQueryType& term : Query.Types)
	{
		if (term.Name.View() == name)
		{
			return true;
		}
	}
	return false;
}
}


template <typename T>
SAssetQuery& SAssetQuery::OfType (bool bIncludeDerived)
{
	static_assert(reflect::TTypeTraits<T>::bDefined, "not a reflected type: declare it with FRT_DECLARE_TYPE");
	return OfType(FStringView(reflect::TTypeTraits<T>::Name), bIncludeDerived);
}

template <typename TRecord, typename B, typename M, typename V>
	requires typed_query::CTagComparable<M, V> && typed_query::CRecordOf<TRecord, B>
SAssetQuery& SAssetQuery::Where (M B::* Field, ECompare Op, const V& Value)
{
	using TType = typed_query::TRecordOf<TRecord, B>;
	if (!typed_query::NamesType<TType>(*this))
	{
		OfType<TType>();
	}
	const FString key = typed_query::GetFieldKey(static_cast<M TType::*>(Field));
	return Where(key.View(), Op, typed_query::MakeTagValue<M>(Value));
}

template <typename TRecord, typename B, typename M>
	requires typed_query::CTagReadable<M> && typed_query::CRecordOf<TRecord, B>
SAssetQuery& SAssetQuery::Where (M B::* Field, ECompare Op)
{
	using TType = typed_query::TRecordOf<TRecord, B>;
	if (!typed_query::NamesType<TType>(*this))
	{
		OfType<TType>();
	}
	const FString key = typed_query::GetFieldKey(static_cast<M TType::*>(Field));
	return Where(key.View(), Op);
}
}
