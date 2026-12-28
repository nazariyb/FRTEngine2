#pragma once

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <functional>
#include <optional>
#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/Registry/AssetQuery.h"
#include "Assets/Registry/QueryEngine.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Containers/String.h"
#include "Functional/FunctionRef.h"
#include "Reflect/TypeDesc.h"


/**
 * What a query means, apart from how rows are stored (design §5.6, §10.6). Two executors read the same SAssetQuery: the
 * registry's query engine over a view's paged tables (QueryEngine.cpp: editor, tools) and the runtime's over an SCatalogView
 * (Assets/Catalog/CatalogQuery.cpp: games, in dev and in a package). Whatever could make their answers differ is here once:
 * which types a type term names, whether an operator suits a key, how a literal becomes a value and what is said when it
 * does not, what a bare key means over several types, how a value compares and how values order.
 *
 * - Text compares under the portable fold; texts equal under it order by their bytes. ':' is a prefix test on text.
 * - An integer key against a fractional number compares as reals.
 * - Enums, booleans, references and $Type have equality only.
 * - NaN equals nothing and orders with nothing, so it fails every comparison but Ne; it is a value, so Exists holds. In the
 *   order it sorts as an absent value.
 * - An absent value satisfies Missing alone and sorts last in either direction.
 * - A key with several values matches when one of them does, for Ne when none is equal, and orders by its first.
 *
 * Everything here is a pure read of the type registries, on any thread. The comparisons are inline: they are the inner loops
 * of both scans.
 */
namespace frt::assets::query_values
{
/**
 * How a compiled comparison reads a value. Int and Real compare numbers (an Int64 key against a fractional literal
 * compares as Real), Bool and Bits compare for equality (Bits: enums, references and the enum system columns as
 * ordinals), TypeId compares $Type by id, Text compares folded text bytes (FString::FoldCase on both sides).
 */
enum class EValueKind : uint8
{
	Int,
	Real,
	Bool,
	Bits,
	TypeId,
	Text
};

// ECompare without Match (lowered by type at compile).
enum class EOp : uint8
{
	Eq,
	Ne,
	Lt,
	Le,
	Gt,
	Ge,
	In,
	Prefix,
	Contains,
	Exists,
	Missing
};


struct SCompiledValues
{
	std::vector<int64> Ints;
	std::vector<double> Reals;
	std::vector<uint64> Bits;     // Bool, Bits, TypeId
	std::vector<FString> Texts;   // folded
	bool bSorted = false;         // an In list too long to be walked for every row: ascending, without NaN
};


// One comparison of a key's or a system column's values, compiled.
struct SCompiledTest
{
	EOp Op = EOp::Eq;
	EValueKind Kind = EValueKind::Int;
	SCompiledValues Values;
};


// The first thing wrong with a query, at the place its term starts.
struct SQueryError
{
	uint32 Column = 0u;
	FString Message;

	// Always false, so a compile step fails with `return Error.Set(...)`.
	bool Set (uint32 InColumn, FString InMessage)
	{
		Column = InColumn;
		Message = std::move(InMessage);
		return false;
	}
};


// Every reflected TypeId this process assigned: the per-type arrays of a compiled query are indexed by them.
[[nodiscard]] uint32 GetTypeCount () noexcept;

[[nodiscard]] FString Fold (FStringView Text);
[[nodiscard]] FStringLiteral GetOpName (EOp Op) noexcept;
// " 1,2", " \"text\"": the compiled values as a plan's description lists them.
void AppendValues (FString& Out, EValueKind Kind, const SCompiledValues& Values);

// A sub-entry is a table row when its label holds no ':' (row keys never do, §3.6); importer labels are "kind:name".
[[nodiscard]] inline bool IsRowLabel (FStringView Label) noexcept
{
	return !Label.Contains(':');
}


// ---------------- Types ----------------

// The record types a query over one store may name. IsQueryable also decides which types derived ones and an asset type's
// ones are taken from.
using FIsQueryable = TFunctionRef<bool(reflect::TypeId Type)>;


// The types a query node's terms resolve against: its own type terms and its ancestors' (all types when none names one).
struct STypeScope
{
	std::vector<uint8> Types;      // by TypeId
	std::vector<uint8> Admitted;   // sub-asset-only types a type term of the node or of an ancestor names (IsSubAssetOnlyType)
	bool bExplicit = false;
};


// Decision 28: type terms naming an asset type (type:frt.DataAsset) match a record's asset type. When a node has any,
// AssetTypes holds them (by EAssetTypeIndex) and OwnTypes the reflected types its other type terms named; a record passes
// the node when its asset type is in AssetTypes or its reflected type in OwnTypes. Empty: no asset-type term.
struct SAssetTypeTerms
{
	std::vector<uint8> AssetTypes;
	std::vector<uint8> OwnTypes;
};


// Every type, none admitted: what a root's own terms narrow.
[[nodiscard]] STypeScope MakeFullScope ();

/**
 * Narrows Scope to what a node's type terms name: they OR together and AND with the ancestors'. No terms: Scope is unchanged.
 * Describe gets "types:<names>" (null: nothing is described).
 */
bool CompileTypeTerms (
	std::span<const SQueryType> Terms,
	FIsQueryable IsQueryable,
	STypeScope& InOutScope,
	SAssetTypeTerms& OutAssetTypes,
	FString* Describe,
	SQueryError& OutError);

// The parser's limit, for a query built in code: a group may lie inside MaxGroupDepth others. Depth: how many Query itself lies in.
bool CheckGroupDepth (const SAssetQuery& Query, uint32 Depth, SQueryError& OutError);


// ---------------- Values ----------------

/**
 * A reference value's target, appended to OutIds: every 64-bit id that its key's column may hold for it. Value is a literal
 * (Type None) or an id from code; What: the key, for the message. False: Error is set, since each store says in its own words
 * why it finds nothing.
 */
using FResolveReference = TFunctionRef<
	bool(const STagValue& Value, uint32 Column, FStringView What, std::vector<uint64>& OutIds, SQueryError& OutError)>;

/**
 * A predicate on one tag key of type KeyType. Key: "Type.Key", for messages. EnumType: the key's enum (FindEnumOfKey), or
 * invalid. bOutEnumNameMissing (optional): the failure is an enum name that EnumType lacks, which a bare key over several
 * types skips.
 */
bool CompileKeyValues (
	const SQueryPredicate& Predicate,
	FStringView Key,
	ETagType KeyType,
	reflect::TypeId EnumType,
	FResolveReference ResolveReference,
	SCompiledTest& Out,
	SQueryError& OutError,
	bool* bOutEnumNameMissing = nullptr);

// A predicate on a system column; $Type takes names that IsQueryable takes (equality, no derived types; an asset type stands
// for the record types whose records have it).
bool CompileSystemValues (
	const SQueryPredicate& Predicate,
	ESystemColumn Column,
	FIsQueryable IsQueryable,
	SCompiledTest& Out,
	SQueryError& OutError);

// The enum type of an Enum tag key of a record type (the type registry's key of that name; its ValueType), else invalid.
[[nodiscard]] reflect::TypeId FindEnumOfKey (reflect::TypeId Type, FStringView KeyName);


// A key as one type of the scope has it in the store that is queried.
struct SScopedKey
{
	FStringView Name;
	ETagType Type = ETagType::None;
	bool bHasRows = false;   // the store has records of the type
};


/**
 * A bare key over the scope's types (§5.8). A type without the key drops out of Allowed. So does one that cannot take the
 * value: its enum lacks the name (two types may share a key's name with different enums), or it has no records here; the first
 * such message stands when no type takes the value. Any other failure is the query's.
 *
 * FindKey: whether the type has the key. OnTest gets the compiled test of each type that takes it, right after its FindKey. Describe gets
 * "where:<Type.Key,...> <Op> <values>" (null: nothing).
 */
bool CompileKeyPredicate (
	const SQueryPredicate& Predicate,
	const STypeScope& Scope,
	TFunctionRef<bool(reflect::TypeId Type, SScopedKey& Out)> FindKey,
	FResolveReference ResolveReference,
	TFunctionRef<void(reflect::TypeId Type, SCompiledTest&& Test)> OnTest,
	std::vector<uint8>& InOutAllowed,
	FString* Describe,
	SQueryError& OutError);

/**
 * The current name of the key that a field of a type in Scope had under the name KeyName: a former name never compiles, and
 * the message says what to write instead. Empty: no type renamed a field that way.
 */
[[nodiscard]] FString FindRenamedKey (const STypeScope& Scope, FStringView KeyName);
// The current name of the key of Type that KeyName is a former name of (a renamed field, on the key's path or at its end), or
// empty. Under the portable fold, as key names compare.
[[nodiscard]] FString FindRenamedKeyOf (reflect::TypeId Type, FStringView KeyName);
// ": `Damage` is its name now", or nothing.
[[nodiscard]] FString DescribeRenamedKey (const STypeScope& Scope, FStringView KeyName);

// The positioned error of a "$..." name no executor knows; the names it lists are every system column's.
[[nodiscard]] FString DescribeUnknownColumn (FStringView Name);


// ---------------- Comparisons ----------------

[[nodiscard]] inline int32 Sign (int32 Value) noexcept
{
	return (Value > 0) - (Value < 0);
}

[[nodiscard]] inline bool HoldsOrdering (EOp Op, int32 Compared) noexcept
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

// Whether an In list has Value; IsLess orders the list's values and Value alike. Value is not NaN.
template <typename TListed, typename TValue, typename TLess>
[[nodiscard]] bool IsListed (
	const std::vector<TListed>& List,
	bool bSorted,
	const TValue& Value,
	TLess&& IsLess) noexcept
{
	if (!bSorted)
	{
		return std::any_of(List.begin(), List.end(), [&] (const TListed& Listed) { return Listed == Value; });
	}
	const auto it = std::lower_bound(List.begin(), List.end(), Value, IsLess);
	return it != List.end() && *it == Value;
}

// One present value against the compiled values: Eq, the orderings, In, Prefix, Contains (Ne is "not Eq": HoldsForRow).
[[nodiscard]] inline bool TestInt (EOp Op, const SCompiledValues& Values, int64 Value) noexcept
{
	if (Op == EOp::In)
	{
		return IsListed(Values.Ints, Values.bSorted, Value, std::less<int64>());
	}
	const int64 other = Values.Ints[0];
	return HoldsOrdering(Op, (Value > other) - (Value < other));
}

[[nodiscard]] inline bool TestReal (EOp Op, const SCompiledValues& Values, double Value) noexcept
{
	if (Value != Value)
	{
		return false;   // NaN compares with nothing
	}
	if (Op == EOp::In)
	{
		return IsListed(Values.Reals, Values.bSorted, Value, std::less<double>());
	}
	const double other = Values.Reals[0];
	if (other != other)
	{
		return false;
	}
	return HoldsOrdering(Op, (Value > other) - (Value < other));
}

// Eq with several values ($Type=<an asset type>: the record types that have it) holds when any is equal.
[[nodiscard]] inline bool TestBits (EOp Op, const SCompiledValues& Values, uint64 Value) noexcept
{
	if (Op == EOp::In || (Op == EOp::Eq && Values.Bits.size() > 1u))
	{
		return IsListed(Values.Bits, Values.bSorted, Value, std::less<uint64>());
	}
	return Op == EOp::Eq && Value == Values.Bits[0];
}

// One folded text against one folded literal; a scan that knows its operator and keeps the literal at hand calls this one.
[[nodiscard]] inline bool TestText (EOp Op, FStringView Literal, FStringView Folded) noexcept
{
	switch (Op)
	{
		case EOp::Eq: return Folded == Literal;
		case EOp::Prefix: return Folded.StartsWith(Literal);
		case EOp::Contains: return Folded.Contains(Literal);
		default: return HoldsOrdering(Op, Sign(Folded.Compare(Literal)));
	}
}

[[nodiscard]] inline bool TestText (EOp Op, const SCompiledValues& Values, FStringView Folded) noexcept
{
	if (Op == EOp::In)
	{
		return IsListed(
			Values.Texts, Values.bSorted, Folded,
			[] (const FString& A, FStringView B) { return A.View().Compare(B) < 0; });
	}
	return TestText(Op, Values.Texts[0].View(), Folded);
}

// Ne is "present and no value equals": the positive test with Eq, negated.
[[nodiscard]] inline EOp GetPositiveOp (EOp Op) noexcept
{
	return Op == EOp::Ne ? EOp::Eq : Op;
}

/**
 * One stored value of a tag key (a column's cell) against a compiled test. Op is the positive one (GetPositiveOp).
 * GetFoldedText(Bits): the folded text of a Name's or a String's cell.
 */
template <typename TGetFoldedText>
[[nodiscard]] bool TestCell (
	const SCompiledTest& Test,
	ETagType KeyType,
	EOp Op,
	uint64 Bits,
	TGetFoldedText&& GetFoldedText) noexcept
{
	switch (Test.Kind)
	{
		case EValueKind::Int: return TestInt(Op, Test.Values, static_cast<int64>(Bits));
		case EValueKind::Real:
			return TestReal(
				Op, Test.Values,
				KeyType == ETagType::Double
					? std::bit_cast<double>(Bits)
					: static_cast<double>(static_cast<int64>(Bits)));
		case EValueKind::Bool: return TestBits(Op, Test.Values, Bits != 0u ? 1u : 0u);
		case EValueKind::Bits:
		case EValueKind::TypeId: return TestBits(Op, Test.Values, Bits);
		case EValueKind::Text: return TestText(Op, Test.Values, GetFoldedText(Bits));
	}
	return false;
}

// Whether a row passes a test, given whether it has a value and, when a value decides, whether any of its values passes:
// AnyPasses(EOp Positive).
template <typename TAnyPasses>
[[nodiscard]] bool HoldsForRow (EOp Op, bool bPresent, TAnyPasses&& AnyPasses)
{
	if (Op == EOp::Exists || Op == EOp::Missing)
	{
		return bPresent == (Op == EOp::Exists);
	}
	if (!bPresent)
	{
		return false;
	}
	const bool bAny = AnyPasses(GetPositiveOp(Op));
	return Op == EOp::Ne ? !bAny : bAny;
}

// Test(value) for up to 64 values, as one bit per value: one byte per row first (no chain through one accumulator), then
// eight bytes of 0/1 at a time gathered into eight bits: (b0 + b1 << 8 + ...) * 0x0102040810204080 has b_i at bit 56 + i.
template <typename TValue, typename TTest>
[[nodiscard]] inline uint64 TestWord (const TValue* Values, uint32 Count, TTest&& Test)
{
	alignas(8) uint8 flags[64];
	for (uint32 i = 0u; i < Count; ++i)
	{
		flags[i] = Test(Values[i]) ? 1u : 0u;
	}
	for (uint32 i = Count; i < 64u; ++i)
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
	return bits;
}

/**
 * A test of one number per row as a column scan runs it, branch-free per row: Mask(Test) is called with the test of a cell's
 * bits for the operator, once. False: the test is none (In, or a kind that is no plain number of the column), and the rows are
 * tested one by one. NaN: C++'s comparisons are the rule above, != included.
 */
template <typename TMask>
bool MaskNumbers (const SCompiledTest& Test, ETagType KeyType, TMask&& Mask)
{
	const auto dispatch = [&] (auto Other, auto Read)
	{
		switch (Test.Op)
		{
			case EOp::Eq: Mask([&] (uint64 Bits) { return Read(Bits) == Other; }); return true;
			case EOp::Ne: Mask([&] (uint64 Bits) { return Read(Bits) != Other; }); return true;
			case EOp::Lt: Mask([&] (uint64 Bits) { return Read(Bits) < Other; }); return true;
			case EOp::Le: Mask([&] (uint64 Bits) { return Read(Bits) <= Other; }); return true;
			case EOp::Gt: Mask([&] (uint64 Bits) { return Read(Bits) > Other; }); return true;
			case EOp::Ge: Mask([&] (uint64 Bits) { return Read(Bits) >= Other; }); return true;
			default: return false;
		}
	};
	if (Test.Op == EOp::In || Test.Op == EOp::Exists || Test.Op == EOp::Missing)
	{
		return false;
	}
	if (Test.Kind == EValueKind::Int)
	{
		return dispatch(Test.Values.Ints[0], [] (uint64 Bits) { return static_cast<int64>(Bits); });
	}
	if (Test.Kind == EValueKind::Real && KeyType == ETagType::Double)
	{
		return dispatch(Test.Values.Reals[0], [] (uint64 Bits) { return std::bit_cast<double>(Bits); });
	}
	return false;
}


// ---------------- Order ----------------

// Values of different classes order by class; OrderPath is the editor's alone (a package has no paths).
enum EOrderClass : uint8
{
	OrderInt = 0u,
	OrderReal = 1u,
	OrderText = 2u,
	OrderPath = 3u,
	OrderAbsent = 255u
};

// The class of a present value of a tag key: NaN has no place among numbers (it would make the order non-transitive), so it
// sorts as absent. Enums, booleans and references order by their number.
[[nodiscard]] inline EOrderClass GetOrderClass (ETagType KeyType, uint64 Bits) noexcept
{
	switch (KeyType)
	{
		case ETagType::Double: return std::isnan(std::bit_cast<double>(Bits)) ? OrderAbsent : OrderReal;
		case ETagType::Name:
		case ETagType::String: return OrderText;
		default: return OrderInt;
	}
}

// A whole number against a real one that is not NaN, exactly: a double has no room for every int64, and one rounded to its
// neighbour would equal a real that the neighbour equals too, which is no order a sort can use.
[[nodiscard]] inline int32 CompareIntReal (int64 Int, double Real) noexcept
{
	constexpr double Limit = 9223372036854775808.0;   // 2^63, the first real past every int64
	if (Real >= Limit || Real < -Limit)
	{
		return Real > 0.0 ? -1 : 1;
	}
	const int64 whole = static_cast<int64>(Real);   // towards zero
	if (Int != whole)
	{
		return Int < whole ? -1 : 1;
	}
	const double rest = Real - static_cast<double>(whole);
	return (rest < 0.0) - (rest > 0.0);
}

/**
 * Two order keys (TKey: Class, Bits - an int64 or a double's bits - and Text, folded): absent values last in either
 * direction. GetRawText(key): the text as it is stored, read only when two folds are equal. 0: the keys are equal, and the
 * caller's own order decides.
 */
template <typename TKey, typename TGetRawText>
[[nodiscard]] int32 CompareOrderKeys (const TKey& A, const TKey& B, bool bAscending, TGetRawText&& GetRawText)
{
	const auto direction = [bAscending] (int32 Compared) { return bAscending ? Compared : -Compared; };
	if (A.Class == OrderAbsent || B.Class == OrderAbsent)
	{
		return A.Class == B.Class ? 0 : (A.Class == OrderAbsent ? 1 : -1);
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
		if (A.Class != B.Class)
		{
			return direction(
				A.Class == OrderInt
					? CompareIntReal(static_cast<int64>(A.Bits), std::bit_cast<double>(B.Bits))
					: -CompareIntReal(static_cast<int64>(B.Bits), std::bit_cast<double>(A.Bits)));
		}
		const double a = std::bit_cast<double>(A.Bits);
		const double b = std::bit_cast<double>(B.Bits);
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

/**
 * The key of a query's order, over the root's scope: each type that has it orders by it, the records of the others come last.
 * FindKey: whether the type has the key. False with an error when no type of the scope has it.
 */
bool CheckOrderKey (
	const SQueryOrder& Order,
	const STypeScope& Scope,
	TFunctionRef<bool(reflect::TypeId Type)> FindKey,
	SQueryError& OutError);
}
