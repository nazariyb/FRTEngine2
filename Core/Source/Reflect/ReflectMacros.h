#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <iterator>
#include <optional>
#include <span>
#include <tuple>
#include <type_traits>
#include <utility>

#include "Enum.h"
#include "Reflect/Builtins.h"
#include "Reflect/ContainerOps.h"
#include "Reflect/CustomOps.h"
#include "Reflect/EnumDesc.h"
#include "Reflect/TypeDesc.h"


/**
 * Declaring reflected types (design §6.3.2): what a module includes to describe its data assets, table rows, nested
 * structs, enums and importer settings, and to register them.
 *
 *     // Header, at global scope:
 *     enum class EDamageType : uint8 { Kinetic, Fire };
 *     FRT_DECLARE_ENUM_REFLECTION(EDamageType, FRT_ENUM_ENTRY(EDamageType, Kinetic), FRT_ENUM_ENTRY(EDamageType, Fire));
 *     FRT_DECLARE_TYPE(EDamageType, "Game.DamageType");
 *     struct SWeaponData { FString DisplayName; float Damage = 10.f; EDamageType DamageType {}; };
 *     FRT_DECLARE_TYPE(SWeaponData, "Game.WeaponData");
 *
 *     // Exactly one .cpp of the module, at global scope:
 *     FRT_REFLECT_STRUCT(SWeaponData, meta::Primary("Weapon"), meta::Version(3), meta::Upgrade(2, &UpgradeWeaponV2))
 *         FRT_FIELD(DisplayName, meta::Tooltip("Name shown in UI"))
 *         FRT_FIELD(Damage, meta::CookTag, meta::Range(0.0, 1000.0))
 *         FRT_FIELD(DamageType)
 *     FRT_REFLECT_END()
 *
 *     // The game's RegisterTypes:
 *     FRT_REGISTER_TYPES(Registrar.Types, SWeaponData);
 *
 * - FRT_DECLARE_TYPE(T, "Name") is the one naming macro: for reflected structs, reflected enums (whose entries come from
 *   FRT_DECLARE_ENUM_REFLECTION) and runtime payload types used only as reference targets. It specializes TTypeTraits<T>
 *   with the stable name (namespaced, never a C++ spelling) and declares the struct's descriptor.
 * - FRT_REFLECT_STRUCT(T, type attributes...) ... FRT_REFLECT_END() defines that descriptor in one .cpp. Each
 *   FRT_FIELD(Member, attributes...) is one serialized field, in the order written (the serialized order: C++ member
 *   order never matters); FRT_TRANSIENT(Member) declares a member that is never serialized, so the exhaustiveness check
 *   (Debug, at registration: fields and transients must tile sizeof(T)) accounts for it.
 * - FRT_REGISTER_TYPES(Registrar, T...) registers each listed type with the closure of same-image types its descriptor
 *   points at (nested structs, enums, elements); listing a nested type too is harmless (M5 decision 13).
 *
 * Every macro is used at global scope (they specialize templates of namespace frt::reflect), and names inside the
 * attribute lists are looked up from namespace frt::reflect: `meta::Range` needs no qualification, a function of the
 * game's own namespace does.
 *
 * Mechanics (the rules of TypeDesc.h): everything is a constexpr aggregate in the module's .rdata, nothing allocates,
 * nothing recurses at compile time; every FStringLiteral is built where a literal is written (an attribute function's
 * parameter, `FStringLiteral(#Member)`), never inside a forwarding call or a conditional operator (C7595 on 14.38).
 * Attributes fold into the field's flags and meta::Keyed's key field (always) and its SFieldMeta (only under
 * FRT_WITH_EDITOR_DATA; the layout of SFieldDesc is the same either way). Lists an attribute names (FormerNames,
 * FormerTypeNames, AllowedTypes) hold at most eight names; a type has at most 32 upgraders and 32 computed tags.
 *
 * Type attributes beyond §6.3.2's list: meta::DataAsset, meta::TableRow, meta::ImporterSettings and meta::Role(R) give
 * the type's role (Plain by default; meta::Primary implies DataAsset), and meta::Base<TBase>() names its single
 * non-virtual base (by TBase's stable name; registration resolves it). meta::CookRowTags on a TableRow type ships its rows'
 * CookTag fields in the cooked registry (design §10.6), so a packaged game can query them (CAssetManager::QueryRows); the
 * rows of a type without it ship by id alone.
 */
namespace frt::reflect::detail
{
inline constexpr uint32 MaxAttributeNames = 8u;
inline constexpr uint32 MaxUpgrades = 32u;
inline constexpr uint32 MaxComputedTags = 32u;


// A short list of names an attribute carries (FormerNames("A", "B")): the non-empty ones, in order.
struct SNameList
{
	FStringLiteral Names[MaxAttributeNames];
	uint32 Count = 0u;
};


constexpr SNameList MakeNameList (
	FStringLiteral A,
	FStringLiteral B,
	FStringLiteral C,
	FStringLiteral D,
	FStringLiteral E,
	FStringLiteral F,
	FStringLiteral G,
	FStringLiteral H) noexcept
{
	SNameList list;
	const FStringLiteral all[MaxAttributeNames] = { A, B, C, D, E, F, G, H };
	for (const FStringLiteral& name : all)
	{
		if (!name.IsEmpty())
		{
			list.Names[list.Count++] = name;
		}
	}
	return list;
}
}


namespace frt::reflect::meta
{
namespace detail
{
template <EFieldFlags Flag>
struct TFlagAttr
{
	static constexpr EFieldFlags Value = Flag;
};


struct SPrimaryAttr
{
	FStringLiteral Alias;
};


struct SVersionAttr
{
	uint32 Version = 1u;
};


struct SUpgradeAttr
{
	SUpgradeStep Step;
};


struct SFormerTypeNamesAttr
{
	reflect::detail::SNameList List;
};


struct SFormerNamesAttr
{
	reflect::detail::SNameList List;
};


struct SRangeAttr
{
	double Min = NoLimit;
	double Max = NoLimit;
};


enum class ETextAttr : uint8
{
	Tooltip,
	DisplayName,
	Category,
	Unit
};


template <ETextAttr Which>
struct TTextAttr
{
	FStringLiteral Text;
};


struct SBundleAttr
{
	FStringLiteral Name;
};


struct SAllowedTypesAttr
{
	reflect::detail::SNameList List;
};


struct SUiAttr
{
	EUiHint Hint = EUiHint::Default;
	double UiMin = NoLimit;
	double UiMax = NoLimit;
	double Step = 0.0;
};


struct SKeyedAttr
{
	FStringLiteral KeyField;
};


struct SNameAttr
{
	FStringLiteral Name;
};


struct SRoleAttr
{
	ETypeRole Role = ETypeRole::Plain;
};


template <typename TBase>
struct TBaseAttr
{
	FStringLiteral Name;
};


// meta::Validate: TValue is the value type the function takes (void: the untyped form, any value).
template <typename TValue>
struct TValidateAttr
{
	bool (*Function)(const void* Value, SValidateContext& Ctx) = nullptr;
};


// meta::ComputedTag: TObject is the struct the function reads.
template <typename TObject>
struct TComputedTagAttr
{
	SComputedTagDesc Desc;
};


template <auto Function>
struct TValidateTrampoline;


template <typename TValue, bool (*Function)(const TValue&, SValidateContext&)>
struct TValidateTrampoline<Function>
{
	using Value = TValue;

	static bool Call (const void* Object, SValidateContext& Ctx)
	{
		return Function(*static_cast<const TValue*>(Object), Ctx);
	}
};


template <typename T>
struct TRemoveOptional
{
	using Type = T;
	static constexpr bool bOptional = false;
};


template <typename T>
struct TRemoveOptional<std::optional<T>>
{
	using Type = T;
	static constexpr bool bOptional = true;
};


template <typename T>
inline constexpr bool IsAssetReference = false;
template <typename T>
inline constexpr bool IsAssetReference<assets::TAssetRef<T>> = true;
template <typename T>
inline constexpr bool IsAssetReference<assets::TSoftAssetRef<T>> = true;

// A computed tag's or custom tag's value as it crosses into Core (SComputedValue's encoding, TypeDesc.h).
template <typename TValue>
void ToComputedValue (const TValue& Value, SComputedValue& Out)
{
	if constexpr (std::is_same_v<TValue, bool>)
	{
		Out.Bits = Value ? 1u : 0u;
	}
	else if constexpr (std::is_integral_v<TValue>)
	{
		Out.Bits =
			std::is_signed_v<TValue> ? static_cast<uint64>(static_cast<int64>(Value)) : static_cast<uint64>(Value);
	}
	else if constexpr (std::is_floating_point_v<TValue>)
	{
		Out.Bits = std::bit_cast<uint64>(static_cast<double>(Value));
	}
	else if constexpr (std::is_enum_v<TValue>)
	{
		using U = std::underlying_type_t<TValue>;
		Out.Bits = std::is_signed_v<U>
			? static_cast<uint64>(static_cast<int64>(static_cast<U>(Value)))
			: static_cast<uint64>(static_cast<U>(Value));
	}
	else if constexpr (std::is_same_v<TValue, FString>)
	{
		Out.Text = Value;
	}
	else
	{
		static_assert(IsAssetReference<TValue>);
		Out.Bits = Value.Id.Value;
	}
}

template <typename TValue>
constexpr void CheckComputedResult () noexcept
{
	static_assert(
		std::is_arithmetic_v<TValue> || std::is_enum_v<TValue> || std::is_same_v<TValue, FString>
			|| IsAssetReference<TValue>,
		"a computed tag returns bool, an integer, a float, an enum, FString or an asset reference (never a row reference, "
		"whose 16 bytes do not fit SComputedValue in M5), or std::optional of one (empty: no value)");
}

template <auto Function>
struct TComputedTag;


template <typename TObject, typename TResult, TResult (*Function)(const TObject&)>
struct TComputedTag<Function>
{
	using Object = TObject;
	using Value = typename TRemoveOptional<TResult>::Type;

	static bool Compute (const void* Instance, SComputedValue& Out)
	{
		const TResult result = Function(*static_cast<const TObject*>(Instance));
		if constexpr (TRemoveOptional<TResult>::bOptional)
		{
			if (!result.has_value())
			{
				return false;
			}
			ToComputedValue(*result, Out);
		}
		else
		{
			ToComputedValue(result, Out);
		}
		return true;
	}

	static constexpr const STypeDesc* Result = (CheckComputedResult<Value>(), TTypeDescOf<Value>::Value);
};


template <typename TObject>
constexpr void ApplyComputedTagAttr (SComputedTagDesc& Desc, TFlagAttr<EFieldFlags::CookTag>) noexcept
{
	Desc.Flags |= EFieldFlags::CookTag;
}

template <typename TObject>
constexpr void ApplyComputedTagAttr (SComputedTagDesc& Desc, TFlagAttr<EFieldFlags::EditorOnly>) noexcept
{
	Desc.Flags |= EFieldFlags::EditorOnly;
}

template <typename TObject>
constexpr void ApplyComputedTagAttr (SComputedTagDesc& Desc, TFlagAttr<EFieldFlags::TagAsName>) noexcept
{
	Desc.Flags |= EFieldFlags::TagAsName;
}

template <typename TObject>
constexpr void ApplyComputedTagAttr (SComputedTagDesc& Desc, TTextAttr<ETextAttr::Unit> Attr) noexcept
{
	Desc.Unit = Attr.Text;
}
}


// ---- Flags (fields; Flow also on a type) ----
inline constexpr detail::TFlagAttr<EFieldFlags::CookTag> CookTag {};
inline constexpr detail::TFlagAttr<EFieldFlags::Required> Required {};
inline constexpr detail::TFlagAttr<EFieldFlags::Unique> Unique {};
inline constexpr detail::TFlagAttr<EFieldFlags::EditorOnly> EditorOnly {};
inline constexpr detail::TFlagAttr<EFieldFlags::Searchable> Searchable {};
inline constexpr detail::TFlagAttr<EFieldFlags::NotSearchable> NotSearchable {};
inline constexpr detail::TFlagAttr<EFieldFlags::TagAsName> TagAsName {};
inline constexpr detail::TFlagAttr<EFieldFlags::AnalyzeRelevant> AnalyzeRelevant {};
inline constexpr detail::TFlagAttr<EFieldFlags::Flow> Flow {};
inline constexpr detail::TFlagAttr<EFieldFlags::Deprecated> Deprecated {};
inline constexpr detail::TFlagAttr<EFieldFlags::Instanceable> Instanceable {};
inline constexpr detail::TFlagAttr<EFieldFlags::DisplayOrder> DisplayOrder {};
inline constexpr detail::TFlagAttr<EFieldFlags::RuntimeIndex> RuntimeIndex {};
inline constexpr detail::TFlagAttr<EFieldFlags::NoCook> NoCook {};

// ---- Type attributes ----
// On a TableRow type: its CookTag columns ship in the cooked registry (nothing else about its tables changes).
inline constexpr detail::TFlagAttr<EFieldFlags::CookRowTags> CookRowTags {};
inline constexpr detail::SRoleAttr DataAsset { ETypeRole::DataAsset };
inline constexpr detail::SRoleAttr TableRow { ETypeRole::TableRow };
inline constexpr detail::SRoleAttr ImporterSettings { ETypeRole::ImporterSettings };

[[nodiscard]] constexpr detail::SRoleAttr Role (ETypeRole Value) noexcept
{
	return { Value };
}

// Primary("Weapon"): the type's assets are primary, found as Weapon:<Name> (§10); implies the DataAsset role.
[[nodiscard]] constexpr detail::SPrimaryAttr Primary (FStringLiteral Alias) noexcept
{
	return { Alias };
}

[[nodiscard]] constexpr detail::SVersionAttr Version (uint32 Value) noexcept
{
	return { Value };
}

// Upgrade(From, &Fn): Fn turns a From tree into From + 1 (§6.6).
[[nodiscard]] constexpr detail::SUpgradeAttr Upgrade (
	uint32 From,
	bool (*Function)(SUpgradeContext&, SDataNodeRef)) noexcept
{
	return { SUpgradeStep { From, Function } };
}

[[nodiscard]] constexpr detail::SFormerTypeNamesAttr FormerTypeNames (
	FStringLiteral A,
	FStringLiteral B = {},
	FStringLiteral C = {},
	FStringLiteral D = {},
	FStringLiteral E = {},
	FStringLiteral F = {},
	FStringLiteral G = {},
	FStringLiteral H = {}) noexcept
{
	return { reflect::detail::MakeNameList(A, B, C, D, E, F, G, H) };
}

template <typename TBase>
[[nodiscard]] constexpr detail::TBaseAttr<TBase> Base () noexcept
{
	static_assert(TTypeTraits<TBase>::bDefined, "a reflected base needs FRT_DECLARE_TYPE");
	return { TTypeTraits<TBase>::Name };
}

// ComputedTag<&Fn>("Key", CookTag, EditorOnly, TagAsName, Unit("1/s")): a registry tag computed by Fn from a typed
// instance; its result type is Fn's (§5.2 tag sources, M5 decision 11).
template <auto Function, typename... TAttrs>
[[nodiscard]] constexpr auto ComputedTag (FStringLiteral Key, TAttrs... Attrs) noexcept
{
	using TTag = detail::TComputedTag<Function>;
	detail::TComputedTagAttr<typename TTag::Object> attr { SComputedTagDesc {
		Key, TTag::Result, &TTag::Compute, EFieldFlags::None, {}
	} };
	(detail::ApplyComputedTagAttr<typename TTag::Object>(attr.Desc, Attrs), ...);
	return attr;
}

// ---- Field attributes (DisplayName, Tooltip, Category and Validate also on a type) ----
[[nodiscard]] constexpr detail::SFormerNamesAttr FormerNames (
	FStringLiteral A,
	FStringLiteral B = {},
	FStringLiteral C = {},
	FStringLiteral D = {},
	FStringLiteral E = {},
	FStringLiteral F = {},
	FStringLiteral G = {},
	FStringLiteral H = {}) noexcept
{
	return { reflect::detail::MakeNameList(A, B, C, D, E, F, G, H) };
}

[[nodiscard]] constexpr detail::SRangeAttr Range (double Min, double Max) noexcept
{
	return { Min, Max };
}

[[nodiscard]] constexpr detail::TTextAttr<detail::ETextAttr::Tooltip> Tooltip (FStringLiteral Text) noexcept
{
	return { Text };
}

[[nodiscard]] constexpr detail::TTextAttr<detail::ETextAttr::DisplayName> DisplayName (FStringLiteral Text) noexcept
{
	return { Text };
}

[[nodiscard]] constexpr detail::TTextAttr<detail::ETextAttr::Category> Category (FStringLiteral Text) noexcept
{
	return { Text };
}

[[nodiscard]] constexpr detail::TTextAttr<detail::ETextAttr::Unit> Unit (FStringLiteral Text) noexcept
{
	return { Text };
}

// Bundle("UI"): on a soft reference, a container of them, or a struct field whose soft references inherit it (§10.3);
// never on a hard reference, which always loads with its owner.
[[nodiscard]] constexpr detail::SBundleAttr Bundle (FStringLiteral Name) noexcept
{
	return { Name };
}

[[nodiscard]] constexpr detail::SAllowedTypesAttr AllowedTypes (
	FStringLiteral A,
	FStringLiteral B = {},
	FStringLiteral C = {},
	FStringLiteral D = {},
	FStringLiteral E = {},
	FStringLiteral F = {},
	FStringLiteral G = {},
	FStringLiteral H = {}) noexcept
{
	return { reflect::detail::MakeNameList(A, B, C, D, E, F, G, H) };
}

[[nodiscard]] constexpr detail::SUiAttr Ui (
	EUiHint Hint,
	double UiMin = NoLimit,
	double UiMax = NoLimit,
	double Step = 0.0) noexcept
{
	return { Hint, UiMin, UiMax, Step };
}

// Keyed("Name"): a TArray of structs written as a mapping keyed by that field, sorted (§6.3.3).
[[nodiscard]] constexpr detail::SKeyedAttr Keyed (FStringLiteral KeyField) noexcept
{
	return { KeyField };
}

// Name("albedo"): the serialized name, when it is not the member's.
[[nodiscard]] constexpr detail::SNameAttr Name (FStringLiteral Serialized) noexcept
{
	return { Serialized };
}

// Validate<&Fn>(): Fn(const TValue&, SValidateContext&) checks the field's value (or, on a type, the object).
template <auto Function>
[[nodiscard]] constexpr auto Validate () noexcept
{
	using TTrampoline = detail::TValidateTrampoline<Function>;
	return detail::TValidateAttr<typename TTrampoline::Value> { &TTrampoline::Call };
}

// Validate(&Fn) with Fn(const void* Value, SValidateContext&): the untyped form.
[[nodiscard]] constexpr detail::TValidateAttr<void> Validate (bool (*Function)(const void*, SValidateContext&)) noexcept
{
	return { Function };
}
}


namespace frt::reflect::detail
{
// The type attributes FRT_REFLECT_STRUCT folds, kept by value in the struct's descriptor body so the descriptor's spans
// and Meta point into static storage.
struct STypeAttrs
{
	ETypeRole Role = ETypeRole::Plain;
	bool bRoleSet = false;
	FStringLiteral PrimaryAlias;
	uint32 Version = 1u;
	EFieldFlags Flags = EFieldFlags::None;
	FStringLiteral BaseName;
	SUpgradeStep Upgrades[MaxUpgrades] = {};
	uint32 UpgradeCount = 0u;
	SNameList FormerTypeNames;
	SComputedTagDesc ComputedTags[MaxComputedTags] = {};
	uint32 ComputedTagCount = 0u;
	bool (*Validate)(const void* Object, SValidateContext& Ctx) = nullptr;
	bool bHasMeta = false;
#if FRT_WITH_EDITOR_DATA
	SFieldMeta Meta;
#endif
};


// One FRT_FIELD or FRT_TRANSIENT as written; MakeFieldDescs turns the list into the descriptor's SFieldDesc array.
struct SFieldSpec
{
	FStringLiteral Name;
	const STypeDesc* Type = nullptr;
	uint32 Offset = 0u;
	EFieldFlags Flags = EFieldFlags::None;
	FStringLiteral Bundle;
	SNameList FormerNames;
	FStringLiteral KeyField;   // meta::Keyed, in every configuration
	bool bHasMeta = false;
#if FRT_WITH_EDITOR_DATA
	SFieldMeta Meta;
	SNameList AllowedTypes;
#endif
};


template <typename TSelf, typename TAttr>
constexpr void ApplyTypeAttr (STypeAttrs& /*Attrs*/, const TAttr& /*Attr*/) noexcept
{
	static_assert(AlwaysFalse<TAttr>, "not a type attribute: see meta:: in Reflect/ReflectMacros.h");
}

template <typename TSelf>
constexpr void ApplyTypeAttr (STypeAttrs& Attrs, meta::detail::SRoleAttr Attr) noexcept
{
	Attrs.Role = Attr.Role;
	Attrs.bRoleSet = true;
}

template <typename TSelf>
constexpr void ApplyTypeAttr (STypeAttrs& Attrs, meta::detail::SPrimaryAttr Attr) noexcept
{
	Attrs.PrimaryAlias = Attr.Alias;
}

template <typename TSelf>
constexpr void ApplyTypeAttr (STypeAttrs& Attrs, meta::detail::SVersionAttr Attr) noexcept
{
	Attrs.Version = Attr.Version;
}

template <typename TSelf>
constexpr void ApplyTypeAttr (STypeAttrs& Attrs, meta::detail::SUpgradeAttr Attr) noexcept
{
	Attrs.Upgrades[Attrs.UpgradeCount++] = Attr.Step;   // MakeTypeAttrs asserts the count
}

template <typename TSelf>
constexpr void ApplyTypeAttr (STypeAttrs& Attrs, meta::detail::SFormerTypeNamesAttr Attr) noexcept
{
	Attrs.FormerTypeNames = Attr.List;
}

template <typename TSelf>
constexpr void ApplyTypeAttr (STypeAttrs& Attrs, meta::detail::TFlagAttr<EFieldFlags::Flow>) noexcept
{
	Attrs.Flags |= EFieldFlags::Flow;
}

template <typename TSelf>
constexpr void ApplyTypeAttr (STypeAttrs& Attrs, meta::detail::TFlagAttr<EFieldFlags::CookRowTags>) noexcept
{
	Attrs.Flags |= EFieldFlags::CookRowTags;   // registration refuses it on a type of another role
}

template <typename TSelf, typename TBase>
constexpr void ApplyTypeAttr (STypeAttrs& Attrs, meta::detail::TBaseAttr<TBase> Attr) noexcept
{
	static_assert(
		std::is_base_of_v<TBase, TSelf> && !std::is_same_v<TBase, TSelf>, "meta::Base<B>: B is not a base of the type");
	Attrs.BaseName = Attr.Name;
}

template <typename TSelf, typename TObject>
constexpr void ApplyTypeAttr (STypeAttrs& Attrs, meta::detail::TComputedTagAttr<TObject> Attr) noexcept
{
	static_assert(
		std::is_base_of_v<TObject, TSelf>, "meta::ComputedTag<&Fn>: Fn must take the reflected type (or a base)");
	Attrs.ComputedTags[Attrs.ComputedTagCount++] = Attr.Desc;   // MakeTypeAttrs asserts the count
}

template <typename TSelf, typename TValue>
constexpr void ApplyTypeAttr (STypeAttrs& Attrs, meta::detail::TValidateAttr<TValue> Attr) noexcept
{
	static_assert(
		std::is_void_v<TValue> || std::is_base_of_v<TValue, TSelf>,
		"meta::Validate<&Fn> on a type: Fn must take the reflected type (or a base)");
	Attrs.Validate = Attr.Function;
}

template <typename TSelf, meta::detail::ETextAttr Which>
constexpr void ApplyTypeAttr (STypeAttrs& Attrs, meta::detail::TTextAttr<Which> Attr) noexcept
{
	static_assert(Which != meta::detail::ETextAttr::Unit, "meta::Unit is a field (or computed tag) attribute");
#if FRT_WITH_EDITOR_DATA
	Attrs.bHasMeta = true;
	if constexpr (Which == meta::detail::ETextAttr::Tooltip)
	{
		Attrs.Meta.Tooltip = Attr.Text;
	}
	else if constexpr (Which == meta::detail::ETextAttr::DisplayName)
	{
		Attrs.Meta.DisplayName = Attr.Text;
	}
	else
	{
		Attrs.Meta.Category = Attr.Text;
	}
#else
	(void)Attrs;
	(void)Attr;
#endif
}

template <typename T>
inline constexpr bool IsComputedTagAttr = false;
template <typename TObject>
inline constexpr bool IsComputedTagAttr<meta::detail::TComputedTagAttr<TObject>> = true;

// How many meta::Upgrade and meta::ComputedTag attributes a type lists: more than the descriptor holds is a compile error,
// never a silently dropped upgrader or column.
template <typename... TAttrs>
inline constexpr uint32 UpgradeAttrCount = (0u + ... + (std::is_same_v<TAttrs, meta::detail::SUpgradeAttr> ? 1u : 0u));
template <typename... TAttrs>
inline constexpr uint32 ComputedTagAttrCount = (0u + ... + (IsComputedTagAttr<TAttrs> ? 1u : 0u));

template <typename TSelf, typename... TAttrs>
constexpr STypeAttrs MakeTypeAttrs (TAttrs... Attrs) noexcept
{
	static_assert(
		UpgradeAttrCount<TAttrs...> <= MaxUpgrades, "a reflected type lists more than 32 meta::Upgrade attributes");
	static_assert(
		ComputedTagAttrCount<TAttrs...> <= MaxComputedTags,
		"a reflected type lists more than 32 meta::ComputedTag attributes");
	STypeAttrs attrs;
	(ApplyTypeAttr<TSelf>(attrs, Attrs), ...);
	// A primary type is a data asset: §10's primary assets are documents.
	if (!attrs.bRoleSet && !attrs.PrimaryAlias.IsEmpty())
	{
		attrs.Role = ETypeRole::DataAsset;
	}
	return attrs;
}


template <typename T>
inline constexpr bool IsStringArray = false;
template <>
inline constexpr bool IsStringArray<TArray<FString>> = true;

template <typename T>
inline constexpr bool IsStructArray = false;
template <typename T>
inline constexpr bool IsStructArray<TArray<T>> = std::is_class_v<T> && !std::is_same_v<T, FString>;

// meta::Bundle's field (§10.3): a soft reference, a container (array, string map, optional) of them, or a struct field
// whose soft references inherit the bundle; never a hard reference (it always loads with its owner) or a value that
// cannot hold a reference.
template <typename T>
inline constexpr bool IsBundleField = std::is_class_v<T> && !std::is_same_v<T, FString>;
template <typename T>
inline constexpr bool IsBundleField<assets::TAssetRef<T>> = false;
template <typename T>
inline constexpr bool IsBundleField<assets::TRowRef<T>> = false;
template <typename T>
inline constexpr bool IsBundleField<assets::TSoftAssetRef<T>> = true;
template <typename T>
inline constexpr bool IsBundleField<assets::TSoftRowRef<T>> = true;
template <typename T>
inline constexpr bool IsBundleField<TArray<T>> = IsBundleField<T>;
template <typename T>
inline constexpr bool IsBundleField<TStringMap<T>> = IsBundleField<T>;
template <typename T>
inline constexpr bool IsBundleField<std::optional<T>> = IsBundleField<T>;

template <typename TField, typename TAttr>
constexpr void ApplyFieldAttr (SFieldSpec& /*Spec*/, const TAttr& /*Attr*/) noexcept
{
	static_assert(AlwaysFalse<TAttr>, "not a field attribute: see meta:: in Reflect/ReflectMacros.h");
}

template <typename TField, EFieldFlags Flag>
constexpr void ApplyFieldAttr (SFieldSpec& Spec, meta::detail::TFlagAttr<Flag>) noexcept
{
	static_assert(
		Flag != EFieldFlags::TagAsName || std::is_same_v<TField, FString> || IsStringArray<TField>,
		"meta::TagAsName: only on FString or TArray<FString> fields");
	static_assert(
		Flag != EFieldFlags::CookRowTags,
		"meta::CookRowTags is a TableRow type's attribute (meta::CookTag marks a field)");
	Spec.Flags |= Flag;
}

template <typename TField>
constexpr void ApplyFieldAttr (SFieldSpec& Spec, meta::detail::SBundleAttr Attr) noexcept
{
	static_assert(
		IsBundleField<TField>,
		"meta::Bundle: only on a soft reference (TSoftAssetRef, TSoftRowRef), a container of them, or a struct field whose soft "
		"references inherit it; a hard reference always loads with its owner");
	Spec.Bundle = Attr.Name;
}

template <typename TField>
constexpr void ApplyFieldAttr (SFieldSpec& Spec, meta::detail::SFormerNamesAttr Attr) noexcept
{
	Spec.FormerNames = Attr.List;
}

template <typename TField>
constexpr void ApplyFieldAttr (SFieldSpec& Spec, meta::detail::SNameAttr Attr) noexcept
{
	Spec.Name = Attr.Name;
}

template <typename TField>
constexpr void ApplyFieldAttr (SFieldSpec& Spec, meta::detail::SRangeAttr Attr) noexcept
{
	static_assert(std::is_arithmetic_v<TField> && !std::is_same_v<TField, bool>, "meta::Range: only on number fields");
#if FRT_WITH_EDITOR_DATA
	Spec.bHasMeta = true;
	Spec.Meta.Min = Attr.Min;
	Spec.Meta.Max = Attr.Max;
#else
	(void)Spec;
	(void)Attr;
#endif
}

template <typename TField, meta::detail::ETextAttr Which>
constexpr void ApplyFieldAttr (SFieldSpec& Spec, meta::detail::TTextAttr<Which> Attr) noexcept
{
#if FRT_WITH_EDITOR_DATA
	Spec.bHasMeta = true;
	if constexpr (Which == meta::detail::ETextAttr::Tooltip)
	{
		Spec.Meta.Tooltip = Attr.Text;
	}
	else if constexpr (Which == meta::detail::ETextAttr::DisplayName)
	{
		Spec.Meta.DisplayName = Attr.Text;
	}
	else if constexpr (Which == meta::detail::ETextAttr::Category)
	{
		Spec.Meta.Category = Attr.Text;
	}
	else
	{
		Spec.Meta.Unit = Attr.Text;
	}
#else
	(void)Spec;
	(void)Attr;
#endif
}

template <typename TField>
constexpr void ApplyFieldAttr (SFieldSpec& Spec, meta::detail::SAllowedTypesAttr Attr) noexcept
{
#if FRT_WITH_EDITOR_DATA
	Spec.bHasMeta = true;
	Spec.AllowedTypes = Attr.List;
#else
	(void)Spec;
	(void)Attr;
#endif
}

template <typename TField>
constexpr void ApplyFieldAttr (SFieldSpec& Spec, meta::detail::SUiAttr Attr) noexcept
{
#if FRT_WITH_EDITOR_DATA
	Spec.bHasMeta = true;
	Spec.Meta.Ui = Attr.Hint;
	Spec.Meta.UiMin = Attr.UiMin;
	Spec.Meta.UiMax = Attr.UiMax;
	Spec.Meta.Step = Attr.Step;
#else
	(void)Spec;
	(void)Attr;
#endif
}

template <typename TField>
constexpr void ApplyFieldAttr (SFieldSpec& Spec, meta::detail::SKeyedAttr Attr) noexcept
{
	static_assert(
		IsStructArray<TField>, "meta::Keyed: only on a TArray of structs (keyed by one of its string fields)");
	Spec.KeyField = Attr.KeyField;
}

template <typename TField, typename TValue>
constexpr void ApplyFieldAttr (SFieldSpec& Spec, meta::detail::TValidateAttr<TValue> Attr) noexcept
{
	static_assert(
		std::is_void_v<TValue> || std::is_same_v<TValue, TField>,
		"meta::Validate<&Fn> on a field: Fn must take the field's type");
#if FRT_WITH_EDITOR_DATA
	Spec.bHasMeta = true;
	Spec.Meta.Validate = Attr.Function;
#else
	(void)Spec;
	(void)Attr;
#endif
}

template <typename TSelf, typename TField, typename... TAttrs>
constexpr SFieldSpec MakeFieldSpec (FStringLiteral Name, size_t Offset, const std::tuple<TAttrs...>& Attrs) noexcept
{
	SFieldSpec spec;
	spec.Name = Name;
	spec.Type = TTypeDescOf<TField>::Value;
	spec.Offset = static_cast<uint32>(Offset);
	std::apply([&spec] (const auto&... attr) { (ApplyFieldAttr<TField>(spec, attr), ...); }, Attrs);
	return spec;
}

template <typename TMember>
constexpr SFieldSpec MakeTransientSpec (FStringLiteral Name, size_t Offset) noexcept
{
	SFieldSpec spec;
	spec.Name = Name;
	spec.Type = &OpaqueTypeDesc<
		static_cast<uint32>(sizeof(TMember)), static_cast<uint32>(alignof(TMember)),
		std::is_trivially_destructible_v<TMember>>;
	spec.Offset = static_cast<uint32>(Offset);
	spec.Flags = EFieldFlags::Transient;
	return spec;
}

#if FRT_WITH_EDITOR_DATA
constexpr SFieldMeta MakeFieldMeta (const SFieldSpec& Spec) noexcept
{
	SFieldMeta meta = Spec.Meta;
	meta.AllowedTypes = std::span<const FStringLiteral>(Spec.AllowedTypes.Names, Spec.AllowedTypes.Count);
	return meta;
}

template <size_t N, size_t... I>
constexpr std::array<SFieldMeta, sizeof...(I)> MakeFieldMetas (
	const SFieldSpec (&Specs)[N],
	std::index_sequence<I...>) noexcept
{
	return { MakeFieldMeta(Specs[I])... };
}

template <size_t N, size_t... I>
constexpr std::array<SFieldDesc, sizeof...(I)> MakeFieldDescs (
	const SFieldSpec (&Specs)[N],
	const std::array<SFieldMeta, sizeof...(I)>& Metas,
	std::index_sequence<I...>) noexcept
{
	return {
		SFieldDesc {
			Specs[I].Name, Specs[I].Type, Specs[I].Offset, Specs[I].Flags, Specs[I].Bundle,
			std::span<const FStringLiteral>(Specs[I].FormerNames.Names, Specs[I].FormerNames.Count),
			Specs[I].bHasMeta ? &Metas[I] : nullptr, Specs[I].KeyField
		}...
	};
}
#else
template <size_t N, size_t... I>
constexpr std::array<SFieldDesc, sizeof...(I)> MakeFieldDescs (
	const SFieldSpec (&Specs)[N],
	std::index_sequence<I...>) noexcept
{
	return {
		SFieldDesc {
			Specs[I].Name, Specs[I].Type, Specs[I].Offset, Specs[I].Flags, Specs[I].Bundle,
			std::span<const FStringLiteral>(Specs[I].FormerNames.Names, Specs[I].FormerNames.Count), nullptr,
			Specs[I].KeyField
		}...
	};
}
#endif

template <typename TSelf, size_t N>
constexpr STypeDesc MakeStructDesc (const STypeAttrs& Attrs, const std::array<SFieldDesc, N>& Fields) noexcept
{
	return STypeDesc {
		.LayoutVersion = ReflectLayoutVersion,
		.Name = TTypeTraits<TSelf>::Name,
		.Kind = EKind::Struct,
		.Role = Attrs.Role,
		.PrimaryAlias = Attrs.PrimaryAlias,
		.Size = static_cast<uint32>(sizeof(TSelf)),
		.Alignment = static_cast<uint32>(alignof(TSelf)),
		.Version = Attrs.Version,
		.Flags = Attrs.Flags,
		.BaseName = Attrs.BaseName,
		.Fields = std::span<const SFieldDesc>(Fields.data(), N),
		.Upgrades = std::span<const SUpgradeStep>(Attrs.Upgrades, Attrs.UpgradeCount),
		.FormerTypeNames = std::span<const FStringLiteral>(Attrs.FormerTypeNames.Names, Attrs.FormerTypeNames.Count),
		.Construct = &TObjectFunctions<TSelf>::Construct,
		.Destruct = &TObjectFunctions<TSelf>::Destruct,
		.Copy = &TObjectFunctions<TSelf>::Copy,
		.ComputedTags = std::span<const SComputedTagDesc>(Attrs.ComputedTags, Attrs.ComputedTagCount),
		.ValidateObject = Attrs.Validate,
#if FRT_WITH_EDITOR_DATA
		.Meta = Attrs.bHasMeta ? &Attrs.Meta : nullptr,
#else
		.Meta = nullptr,
#endif
	};
}

// FRT_REFLECT_STRUCT's body: the folded attributes, the field specs and the descriptor, in static storage.
template <typename T>
struct TReflectBody;


// FRT_REFLECT_END finds the type FRT_REFLECT_STRUCT opened through a declaration keyed by __COUNTER__ (it takes no
// argument): one internal function declaration per struct, never defined, only named inside decltype.
template <int N>
struct TReflectCounter
{};


template <typename... T>
bool RegisterTypeList (const STypeRegistrar& Registrar)
{
	if (Registrar.Register == nullptr)
	{
		return false;
	}
	bool bAll = true;
	((bAll = Registrar.Register(Registrar.Context, TTypeDescOf<T>::Value) && bAll), ...);
	return bAll;
}
}


#define FRT_DECLARE_TYPE(CppType, StableName)\
	template <>\
	struct frt::reflect::TTypeTraits<CppType>\
	{\
		using ReflectedType = CppType;\
		static constexpr bool bDefined = true;\
		static constexpr ::frt::FStringLiteral Name = ::frt::FStringLiteral(StableName);\
		static const ::frt::reflect::STypeDesc Desc;\
	}

#define FRT_REFLECT_STRUCT(CppType, ...)\
	static CppType* FrtReflectStructSlot (::frt::reflect::detail::TReflectCounter<__COUNTER__>);\
	template <>\
	struct frt::reflect::detail::TReflectBody<CppType>\
	{\
		using Self = CppType;\
		static_assert(::frt::reflect::TTypeTraits<Self>::bDefined, "FRT_REFLECT_STRUCT: declare the type with FRT_DECLARE_TYPE");\
		static_assert(!::std::is_polymorphic_v<Self>, "a reflected struct has no virtual functions (§6.3.2)");\
		static constexpr ::frt::reflect::detail::STypeAttrs TypeAttrs = ::frt::reflect::detail::MakeTypeAttrs<Self>(__VA_ARGS__);\
		static constexpr ::frt::reflect::detail::SFieldSpec Specs[] = {

#define FRT_FIELD(Member, ...)\
			::frt::reflect::detail::MakeFieldSpec<Self, decltype(Self::Member)>(::frt::FStringLiteral(#Member),\
				offsetof(Self, Member), ::std::make_tuple(__VA_ARGS__)),

#define FRT_TRANSIENT(Member)\
			::frt::reflect::detail::MakeTransientSpec<decltype(Self::Member)>(::frt::FStringLiteral(#Member), offsetof(Self, Member)),

#if FRT_WITH_EDITOR_DATA
#define FRT_DETAIL_REFLECT_FIELDS\
		static constexpr auto Metas = ::frt::reflect::detail::MakeFieldMetas(Specs,\
			::std::make_index_sequence<::std::size(Specs) - 1u>());\
		static constexpr auto Fields = ::frt::reflect::detail::MakeFieldDescs(Specs, Metas,\
			::std::make_index_sequence<::std::size(Specs) - 1u>());
#else
#define FRT_DETAIL_REFLECT_FIELDS\
		static constexpr auto Fields = ::frt::reflect::detail::MakeFieldDescs(Specs,\
			::std::make_index_sequence<::std::size(Specs) - 1u>());
#endif

#define FRT_REFLECT_END()\
			::frt::reflect::detail::SFieldSpec {}\
		};\
		FRT_DETAIL_REFLECT_FIELDS\
		static constexpr ::frt::reflect::STypeDesc Value = ::frt::reflect::detail::MakeStructDesc<Self>(TypeAttrs, Fields);\
	};\
	constinit const ::frt::reflect::STypeDesc frt::reflect::TTypeTraits<::std::remove_pointer_t<decltype(\
		FrtReflectStructSlot(::frt::reflect::detail::TReflectCounter<__COUNTER__ - 1>()))>>::Desc =\
		::frt::reflect::detail::TReflectBody<ReflectedType>::Value;

// In parentheses: the commas between the types would otherwise split the call into several
// arguments of a macro it is passed through (gtest's EXPECT_FALSE, under a standard preprocessor).
#define FRT_REGISTER_TYPES(Registrar, ...)\
	(::frt::reflect::detail::RegisterTypeList<__VA_ARGS__>(Registrar))
