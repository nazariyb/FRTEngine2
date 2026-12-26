// The descriptor shapes of Reflect/TypeDesc.h compile, as constexpr tables, on every toolset FRT builds with (design
// §6.3.2 "Layout rules", §17 R8; M5 brief S0 item 10). Heavy constexpr tables are a known ICE and C7595 risk on MSVC
// 14.38, so before any macro generates them this file writes by hand exactly what FRT_REFLECT_STRUCT will emit for every
// field kind - a nested struct, an enum bridged from TEnumTraits, a TArray, a keyed array, an optional, a string map,
// each reference kind, a custom value type, editor metadata present and absent, a computed tag with its result type
// deduced from the function - and checks the table at compile time and at run time. It also pins MSVC's offsetof for
// non-virtual single inheritance: the base subobject at offset 0, and a derived member never placed in the base's tail
// padding (MSVC's rule, unlike the Itanium ABI), which the exhaustiveness check and LayoutHash rely on.
//
// Built on 14.38 in Debug, Development and Release, and once on 14.44 (Development); a toolset that cannot build this
// file cannot build the reflection macros either.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <iterator>
#include <new>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

#include "Assets/AssetRef.h"
#include "Containers/Array.h"
#include "Containers/String.h"
#include "Containers/StringMap.h"
#include "Enum.h"
#include "Reflect/DataTree.h"
#include "Reflect/DataTreeYaml.h"
#include "Reflect/TypeDesc.h"

using namespace frt;
using namespace frt::reflect;


namespace probe
{
enum class EProbeDamage : uint8
{
	Kinetic,
	Fire,
	Shock
};
}


FRT_DECLARE_ENUM_REFLECTION(
	probe::EProbeDamage,
	FRT_ENUM_ENTRY(probe::EProbeDamage, Kinetic),
	FRT_ENUM_ENTRY(probe::EProbeDamage, Fire),
	FRT_ENUM_ENTRY(probe::EProbeDamage, Shock));


namespace probe
{
struct SProbeTexture
{};


struct SProbeAmmoRow
{
	int32 Damage = 10;
};


struct SProbeColor
{
	float R = 1.f, G = 1.f, B = 1.f, A = 1.f;
};


struct SProbeFireMode
{
	FString Name;
	float RoundsPerMinute = 600.f;
	int32 BurstCount = 0;
};


struct SProbeWeapon
{
	FString DisplayName;
	float Damage = 10.f;
	float RoundsPerMinute = 600.f;
	EProbeDamage DamageType = EProbeDamage::Kinetic;
	SProbeFireMode Primary;
	TArray<SProbeFireMode> FireModes;   // keyed by Name
	TArray<int32> Magazines;
	std::optional<int32> Override;
	TStringMap<float> Multipliers;
	assets::TAssetRef<SProbeTexture> HardIcon;
	assets::TSoftAssetRef<SProbeTexture> Icon;
	assets::TRowRef<SProbeAmmoRow> HardAmmo;
	assets::TSoftRowRef<SProbeAmmoRow> Ammo;
	SProbeColor Tint;
	FString DesignerNotes;
};


float ComputeDps (const SProbeWeapon& Weapon)
{
	return Weapon.Damage * Weapon.RoundsPerMinute / 60.f;
}


// Non-virtual single inheritance.
struct SProbeBase
{
	int32 A = 0;
	float B = 0.f;
};


struct SProbeDerived : SProbeBase
{
	int32 C = 0;
};


// 7 bytes of tail padding.
struct SProbePaddedBase
{
	int64 X = 0;
	int8 Y = 0;
};


struct SProbePaddedDerived : SProbePaddedBase
{
	int8 Z = 0;
};
}


// What FRT_DECLARE_TYPE will specialize.
template <>
struct frt::reflect::TTypeTraits<probe::SProbeTexture>
{
	static constexpr FStringLiteral Name = "Probe.Texture";
};


template <>
struct frt::reflect::TTypeTraits<probe::SProbeAmmoRow>
{
	static constexpr FStringLiteral Name = "Probe.AmmoRow";
};


namespace probe
{
// ---- Builtins, as header-inline constexpr descriptors (A5's Builtins.h will hold the real ones) ----

// A variable template per builtin works, used by name. A constexpr reference bound to one does not, in constant
// expressions (14.38: C2101 '&' on constant and C2975 as a reference template argument; 14.44: C2131): a builtin
// descriptor is an object, never an alias of one.
template <typename T, EKind Kind>
inline constexpr STypeDesc ScalarDesc {
	.Name = "probe.scalar",
	.Kind = Kind,
	.Size = sizeof(T),
	.Alignment = alignof(T)
};

inline constexpr STypeDesc Int32Desc { .Name = "probe.int32", .Kind = EKind::Int32, .Size = 4u, .Alignment = 4u };
inline constexpr STypeDesc FloatDesc { .Name = "probe.float", .Kind = EKind::Float, .Size = 4u, .Alignment = 4u };
inline constexpr STypeDesc StringDesc {
	.Name = "probe.string",
	.Kind = EKind::String,
	.Size = sizeof(FString),
	.Alignment = alignof(FString)
};

// An enum bridged from TEnumTraits<E>::Entries without recursion: the names are copies of the traits' literals, never
// literals passed through a forwarding call.
template <typename E, size_t... I>
constexpr std::array<SEnumEntry, sizeof...(I)> MakeEnumEntries (std::index_sequence<I...>)
{
	return {
		SEnumEntry {
			enum_::TEnumTraits<E>::Entries[I].second, static_cast<int64>(enum_::TEnumTraits<E>::Entries[I].first)
		}...
	};
}

template <typename E>
inline constexpr auto EnumEntries =
	MakeEnumEntries<E>(std::make_index_sequence<enum_::TEnumTraits<E>::Entries.size()> {});

template <typename E>
inline constexpr SEnumDesc EnumTable {
	EnumEntries<E>, static_cast<uint8>(sizeof(E)), std::is_signed_v<std::underlying_type_t<E>>, false
};

template <typename E>
inline constexpr STypeDesc EnumDesc {
	.Name = "probe.enum",
	.Kind = EKind::Enum,
	.Size = sizeof(E),
	.Alignment = alignof(E),
	.Enum = &EnumTable<E>
};


// Container ops, instantiated in the image that uses the container.
template <typename TElement>
struct TArrayOps
{
	using TContainer = TArray<TElement>;

	static uint32 GetCount (const void* Container) { return static_cast<const TContainer*>(Container)->Count(); }

	static const void* GetElement (const void* Container, uint32 Index)
	{
		return &(*static_cast<const TContainer*>(Container))[static_cast<int64>(Index)];
	}

	static void* GetMutableElement (void* Container, uint32 Index)
	{
		return &(*static_cast<TContainer*>(Container))[static_cast<int64>(Index)];
	}

	static void ForEach (
		const void* Container,
		void* User,
		void (*Visit)(void* User, FStringView Key, const void* Element))
	{
		const TContainer& array = *static_cast<const TContainer*>(Container);
		for (uint32 i = 0u; i < array.Count(); ++i)
		{
			Visit(User, FStringView(), &array[static_cast<int64>(i)]);
		}
	}

	static void Clear (void* Container) { static_cast<TContainer*>(Container)->Clear(); }
	static void* Add (void* Container, FStringView /*Key*/) { return &static_cast<TContainer*>(Container)->Add(); }

	static constexpr SContainerOps Ops {
		&GetCount, &GetElement, &GetMutableElement, &ForEach, nullptr, &Clear, nullptr, &Add
	};
};


template <typename TElement>
struct TOptionalOps
{
	using TContainer = std::optional<TElement>;

	static uint32 GetCount (const void* Container)
	{
		return static_cast<const TContainer*>(Container)->has_value() ? 1u : 0u;
	}

	static const void* GetElement (const void* Container, uint32 /*Index*/)
	{
		return &**static_cast<const TContainer*>(Container);
	}

	static void* GetMutableElement (void* Container, uint32 /*Index*/)
	{
		return &**static_cast<TContainer*>(Container);
	}

	static void Clear (void* Container) { static_cast<TContainer*>(Container)->reset(); }
	static void* Add (void* Container, FStringView /*Key*/) { return &static_cast<TContainer*>(Container)->emplace(); }

	static constexpr SContainerOps Ops {
		.GetCount = &GetCount,
		.GetElement = &GetElement,
		.GetMutableElement = &GetMutableElement,
		.Clear = &Clear,
		.Add = &Add
	};
};


template <typename TElement>
struct TStringMapOps
{
	using TContainer = TStringMap<TElement>;

	static uint32 GetCount (const void* Container)
	{
		return static_cast<uint32>(static_cast<const TContainer*>(Container)->size());
	}

	// In the byte order of the keys, never the hash map's own (TypeDesc.h): the entries are sorted in a std::vector,
	// which is not TLSF's, so a worker may run it.
	static void ForEach (
		const void* Container,
		void* User,
		void (*Visit)(void* User, FStringView Key, const void* Element))
	{
		const TContainer& map = *static_cast<const TContainer*>(Container);
		std::vector<const typename TContainer::value_type*> entries;
		entries.reserve(map.size());
		for (const auto& entry : map)
		{
			entries.push_back(&entry);
		}
		std::sort(
			entries.begin(), entries.end(),
			[] (const auto* A, const auto* B) { return A->first.View() < B->first.View(); });
		for (const auto* entry : entries)
		{
			Visit(User, entry->first.View(), &entry->second);
		}
	}

	static const void* Find (const void* Container, FStringView Key)
	{
		const TContainer& map = *static_cast<const TContainer*>(Container);
		const auto found = map.find(FString(Key));
		return found == map.end() ? nullptr : &found->second;
	}

	static void Clear (void* Container) { static_cast<TContainer*>(Container)->clear(); }

	static void* Add (void* Container, FStringView Key)
	{
		return &(*static_cast<TContainer*>(Container))[FString(Key)];
	}

	static constexpr SContainerOps Ops {
		.GetCount = &GetCount,
		.ForEach = &ForEach,
		.Find = &Find,
		.Clear = &Clear,
		.Add = &Add
	};
};


template <typename TContainer, typename TElement, EKind Kind, const SContainerOps& Ops, const STypeDesc& Element>
inline constexpr STypeDesc ContainerOfDesc {
	.Name = "probe.container",
	.Kind = Kind,
	.Size = sizeof(TContainer),
	.Alignment = alignof(TContainer),
	.Element = &Element,
	.Container = &Ops
};

// References name their target by the stable string TTypeTraits gives, never by a descriptor address.
template <typename TRef, typename TTarget, EKind Kind>
inline constexpr STypeDesc ReferenceDesc {
	.Name = "probe.reference",
	.Kind = Kind,
	.Size = sizeof(TRef),
	.Alignment = alignof(TRef),
	.TargetTypeName = TRef::GetTargetTypeName()
};

// A custom value type: tree read through HDataNode, write through CDataTreeBuilder, cooked through bytes.
bool ReadColor (HDataNode Node, void* Value, FString* OutMessage)
{
	if (!Node.IsSequence() || Node.GetCount() != 4u)
	{
		if (OutMessage != nullptr)
		{
			*OutMessage = FString("a color is a sequence of four numbers");
		}
		return false;
	}
	float* channels = &static_cast<SProbeColor*>(Value)->R;
	for (uint32 i = 0u; i < 4u; ++i)
	{
		channels[i] = static_cast<float>(Node.GetValue(i).AsDouble().value_or(0.0));
	}
	return true;
}

bool WriteColor (const void* /*Value*/, CDataTreeBuilder& Out)
{
	return Out.BeginSequence(0u, 0u, ECollectionStyle::Flow) && Out.End();
}

uint32 ReadColorCooked (std::span<const uint8> Bytes, void* /*Value*/)
{
	return Bytes.size() >= sizeof(SProbeColor) ? static_cast<uint32>(sizeof(SProbeColor)) : 0u;
}

void WriteColorCooked (const void* Value, std::vector<uint8>& Out)
{
	const uint8* bytes = static_cast<const uint8*>(Value);
	Out.insert(Out.end(), bytes, bytes + sizeof(SProbeColor));
}

inline constexpr SCustomOps ColorOps {
	&ReadColor, &WriteColor, &ReadColorCooked, &WriteColorCooked, nullptr, nullptr, nullptr
};
inline constexpr STypeDesc ColorDesc {
	.Name = "Probe.Color",
	.Kind = EKind::Custom,
	.Size = sizeof(SProbeColor),
	.Alignment = alignof(SProbeColor),
	.Custom = &ColorOps
};

// meta::ComputedTag<&Fn>: the result type deduced from the function, the call made through a trampoline in the image.
template <typename TResult>
constexpr const STypeDesc* GetResultDesc ()
{
	if constexpr (std::is_same_v<TResult, float>)
	{
		return &FloatDesc;
	}
	else if constexpr (std::is_same_v<TResult, int32>)
	{
		return &Int32Desc;
	}
	else
	{
		return &ScalarDesc<bool, EKind::Bool>;
	}
}

template <auto Fn>
struct TComputedTag;


template <typename TObject, typename TResult, TResult (*Fn)(const TObject&)>
struct TComputedTag<Fn>
{
	static bool Compute (const void* Object, SComputedValue& Out)
	{
		const TResult value = Fn(*static_cast<const TObject*>(Object));
		Out.Bits = std::bit_cast<uint64>(static_cast<double>(value));
		return true;
	}

	static constexpr const STypeDesc* Result = GetResultDesc<TResult>();
};


// ---- SProbeFireMode, as FRT_REFLECT_STRUCT(SProbeFireMode, meta::Flow) will emit it ----

inline constexpr SFieldDesc FireModeFields[] = {
	SFieldDesc {
		FStringLiteral("Name"), &StringDesc, offsetof(SProbeFireMode, Name), EFieldFlags::None, {}, {}, nullptr
	},
	SFieldDesc {
		FStringLiteral("RoundsPerMinute"), &FloatDesc, offsetof(SProbeFireMode, RoundsPerMinute), EFieldFlags::None, {},
		{}, nullptr
	},
	SFieldDesc {
		FStringLiteral("BurstCount"), &Int32Desc, offsetof(SProbeFireMode, BurstCount), EFieldFlags::None, {}, {},
		nullptr
	},
};

inline constexpr STypeDesc FireModeDesc {
	.Name = "Probe.FireMode", .Kind = EKind::Struct, .Role = ETypeRole::Plain, .Size = sizeof(SProbeFireMode),
	.Alignment = alignof(SProbeFireMode), .Flags = EFieldFlags::Flow, .Fields = FireModeFields,
};


// ---- SProbeWeapon, as FRT_REFLECT_STRUCT(SProbeWeapon, meta::Primary("Weapon"), meta::Version(3), ...) will emit it ----

#if FRT_WITH_EDITOR_DATA
inline constexpr SFieldMeta DisplayNameMeta { .Tooltip = "Name shown in UI" };
inline constexpr SFieldMeta DamageMeta { .Unit = "hp", .Min = 0.0, .Max = 1000.0 };
inline constexpr SFieldMeta FireModesMeta { .Tooltip = "Keyed by Name" };
inline constexpr FStringLiteral IconAllowedTypes[] = { "Probe.Texture" };
inline constexpr SFieldMeta IconMeta { .Ui = EUiHint::AssetThumbnail, .AllowedTypes = IconAllowedTypes };
inline constexpr SFieldMeta NotesMeta { .Ui = EUiHint::Multiline };
#define PROBE_META(Meta) &Meta
#else
#define PROBE_META(Meta) nullptr
#endif

inline constexpr FStringLiteral DamageFormerNames[] = { "BaseDamage", "DamagePerShot" };
inline constexpr FStringLiteral WeaponFormerTypeNames[] = { "Probe.WeaponDef" };

bool UpgradeWeaponV2 (SUpgradeContext& /*Ctx*/, SDataNodeRef Weapon)
{
	return Weapon.SetDouble("Damage", Weapon.GetDouble("DamagePerSecond", 0.0) * 0.1);
}

inline constexpr SUpgradeStep WeaponUpgrades[] = { { 2u, &UpgradeWeaponV2 } };

inline constexpr SComputedTagDesc WeaponComputedTags[] = {
	{
		FStringLiteral("DPS"), TComputedTag<&ComputeDps>::Result, &TComputedTag<&ComputeDps>::Compute,
		EFieldFlags::CookTag, FStringLiteral("1/s")
	},
};

constexpr EFieldFlags Searchable = EFieldFlags::Searchable;

inline constexpr SFieldDesc WeaponFields[] = {
	SFieldDesc {
		FStringLiteral("DisplayName"), &StringDesc, offsetof(SProbeWeapon, DisplayName), EFieldFlags::TagAsName, {}, {},
		PROBE_META(DisplayNameMeta)
	},
	SFieldDesc {
		FStringLiteral("Damage"), &FloatDesc, offsetof(SProbeWeapon, Damage), EFieldFlags::CookTag | Searchable, {},
		DamageFormerNames, PROBE_META(DamageMeta)
	},
	SFieldDesc {
		FStringLiteral("RoundsPerMinute"), &FloatDesc, offsetof(SProbeWeapon, RoundsPerMinute), EFieldFlags::None, {},
		{}, nullptr
	},
	SFieldDesc {
		FStringLiteral("DamageType"), &EnumDesc<EProbeDamage>, offsetof(SProbeWeapon, DamageType), EFieldFlags::None,
		{}, {}, nullptr
	},
	SFieldDesc {
		FStringLiteral("Primary"), &FireModeDesc, offsetof(SProbeWeapon, Primary), EFieldFlags::Instanceable, {}, {},
		nullptr
	},
	SFieldDesc {
		FStringLiteral("FireModes"),
		&ContainerOfDesc<
			TArray<SProbeFireMode>,
			SProbeFireMode,
			EKind::Array,
			TArrayOps<SProbeFireMode>::Ops,
			FireModeDesc>,
		offsetof(SProbeWeapon, FireModes), EFieldFlags::None, {}, {}, PROBE_META(FireModesMeta), FStringLiteral("Name")
	},
	SFieldDesc {
		FStringLiteral("Magazines"),
		&ContainerOfDesc<TArray<int32>, int32, EKind::Array, TArrayOps<int32>::Ops, Int32Desc>,
		offsetof(SProbeWeapon, Magazines), EFieldFlags::None, {}, {}, nullptr
	},
	SFieldDesc {
		FStringLiteral("Override"),
		&ContainerOfDesc<std::optional<int32>, int32, EKind::Optional, TOptionalOps<int32>::Ops, Int32Desc>,
		offsetof(SProbeWeapon, Override), EFieldFlags::None, {}, {}, nullptr
	},
	SFieldDesc {
		FStringLiteral("Multipliers"),
		&ContainerOfDesc<TStringMap<float>, float, EKind::StringMap, TStringMapOps<float>::Ops, FloatDesc>,
		offsetof(SProbeWeapon, Multipliers), EFieldFlags::None, {}, {}, nullptr
	},
	SFieldDesc {
		FStringLiteral("HardIcon"), &ReferenceDesc<assets::TAssetRef<SProbeTexture>, SProbeTexture, EKind::AssetRef>,
		offsetof(SProbeWeapon, HardIcon), EFieldFlags::None, {}, {}, nullptr
	},
	SFieldDesc {
		FStringLiteral("Icon"),
		&ReferenceDesc<assets::TSoftAssetRef<SProbeTexture>, SProbeTexture, EKind::SoftAssetRef>,
		offsetof(SProbeWeapon, Icon), EFieldFlags::Required, FStringLiteral("UI"), {}, PROBE_META(IconMeta)
	},
	SFieldDesc {
		FStringLiteral("HardAmmo"), &ReferenceDesc<assets::TRowRef<SProbeAmmoRow>, SProbeAmmoRow, EKind::RowRef>,
		offsetof(SProbeWeapon, HardAmmo), EFieldFlags::None, {}, {}, nullptr
	},
	SFieldDesc {
		FStringLiteral("Ammo"), &ReferenceDesc<assets::TSoftRowRef<SProbeAmmoRow>, SProbeAmmoRow, EKind::SoftRowRef>,
		offsetof(SProbeWeapon, Ammo), EFieldFlags::None, FStringLiteral("Game"), {}, nullptr
	},
	SFieldDesc { FStringLiteral("Tint"), &ColorDesc, offsetof(SProbeWeapon, Tint), EFieldFlags::None, {}, {}, nullptr },
	SFieldDesc {
		FStringLiteral("DesignerNotes"), &StringDesc, offsetof(SProbeWeapon, DesignerNotes),
		EFieldFlags::EditorOnly | EFieldFlags::NotSearchable, {}, {}, PROBE_META(NotesMeta)
	},
};

void ConstructWeapon (void* Object)
{
	new (Object) SProbeWeapon();
}

void DestructWeapon (void* Object)
{
	static_cast<SProbeWeapon*>(Object)->~SProbeWeapon();
}

void CopyWeapon (void* Destination, const void* Source)
{
	*static_cast<SProbeWeapon*>(Destination) = *static_cast<const SProbeWeapon*>(Source);
}

bool ValidateWeapon (const void* Object, SValidateContext& Ctx)
{
	if (static_cast<const SProbeWeapon*>(Object)->Damage < 0.f)
	{
		Ctx.Message = "negative damage";
		return false;
	}
	return true;
}

inline constexpr STypeDesc WeaponDesc {
	.Name = "Probe.Weapon",
	.Kind = EKind::Struct,
	.Role = ETypeRole::DataAsset,
	.PrimaryAlias = "Weapon",
	.Size = sizeof(SProbeWeapon),
	.Alignment = alignof(SProbeWeapon),
	.Version = 3u,
	.Fields = WeaponFields,
	.Upgrades = WeaponUpgrades,
	.FormerTypeNames = WeaponFormerTypeNames,
	.Construct = &ConstructWeapon,
	.Destruct = &DestructWeapon,
	.Copy = &CopyWeapon,
	.ComputedTags = WeaponComputedTags,
	.ValidateObject = &ValidateWeapon,
};
}


// ---- Compile-time checks: the table is a constant, and says what was written ----

static_assert(probe::WeaponDesc.LayoutVersion == ReflectLayoutVersion);
static_assert(probe::WeaponDesc.Fields.size() == 15u);
static_assert(probe::WeaponDesc.Fields[1].Offset == offsetof(probe::SProbeWeapon, Damage));
static_assert(probe::WeaponDesc.Fields[1].FormerNames.size() == 2u);
static_assert(probe::WeaponDesc.Fields[3].Type->Enum->Entries.size() == 3u);
static_assert(probe::WeaponDesc.Fields[3].Type->Enum->Entries[2].Value == 2);
static_assert(probe::WeaponDesc.Fields[5].Type->Element == &probe::FireModeDesc);
static_assert(probe::WeaponDesc.Fields[5].KeyField.Len() == 4u);   // meta::Keyed("Name"), in every configuration
static_assert(probe::WeaponDesc.Fields[6].KeyField.Len() == 0u);
static_assert(probe::WeaponDesc.Fields[9].Type->TargetTypeName.Len() == 13u);
static_assert(probe::WeaponDesc.Fields[12].Type->Kind == EKind::SoftRowRef);
static_assert(probe::WeaponDesc.ComputedTags[0].Result == &probe::FloatDesc);
static_assert(probe::FireModeDesc.Flags == EFieldFlags::Flow);
static_assert(HasAnyFlags(probe::WeaponDesc.Fields[14].Flags, EFieldFlags::EditorOnly));

// Non-virtual single inheritance on MSVC: the base at offset 0, the derived members after the whole base, never in its
// tail padding.
static_assert(offsetof(probe::SProbeDerived, A) == 0u);
static_assert(offsetof(probe::SProbeDerived, B) == 4u);
static_assert(offsetof(probe::SProbeDerived, C) == 8u);
static_assert(sizeof(probe::SProbeDerived) == 12u);
static_assert(offsetof(probe::SProbePaddedDerived, X) == 0u);
static_assert(offsetof(probe::SProbePaddedDerived, Z) == 16u);
static_assert(sizeof(probe::SProbePaddedDerived) == 24u);

// The reference value types' final layout (§8.3), and their target names through TTypeTraits.
static_assert(
	sizeof(assets::TAssetRef<probe::SProbeTexture>) == 8u && sizeof(assets::TRowRef<probe::SProbeAmmoRow>) == 16u);
static_assert(offsetof(assets::TRowRef<probe::SProbeAmmoRow>, RowId) == 8u);


TEST(DescriptorShapeProbeTest, TheHandWrittenTableDescribesTheStruct)
{
	const STypeDesc& weapon = probe::WeaponDesc;
	EXPECT_EQ(FStringView(weapon.Name), "Probe.Weapon");
	EXPECT_EQ(weapon.Role, ETypeRole::DataAsset);
	EXPECT_EQ(FStringView(weapon.PrimaryAlias), "Weapon");
	EXPECT_EQ(weapon.Version, 3u);

	const char* expectedNames[] = {
		"DisplayName", "Damage", "RoundsPerMinute", "DamageType", "Primary", "FireModes", "Magazines", "Override",
		"Multipliers", "HardIcon", "Icon", "HardAmmo", "Ammo", "Tint", "DesignerNotes"
	};
	ASSERT_EQ(weapon.Fields.size(), std::size(expectedNames));
	uint32 previousOffset = 0u;
	for (size_t i = 0u; i < weapon.Fields.size(); ++i)
	{
		const SFieldDesc& field = weapon.Fields[i];
		EXPECT_EQ(FStringView(field.Name), expectedNames[i]);
		ASSERT_NE(field.Type, nullptr) << expectedNames[i];
		EXPECT_TRUE(i == 0u || field.Offset > previousOffset) << expectedNames[i];
		EXPECT_LT(field.Offset, sizeof(probe::SProbeWeapon)) << expectedNames[i];
		previousOffset = field.Offset;
	}

	// Enum names bridged from TEnumTraits, in declaration order.
	const SEnumDesc* damage = weapon.Fields[3].Type->Enum;
	ASSERT_NE(damage, nullptr);
	EXPECT_EQ(FStringView(damage->Entries[0].Name), "Kinetic");
	EXPECT_EQ(FStringView(damage->Entries[2].Name), "Shock");
	EXPECT_EQ(damage->UnderlyingSize, 1u);
	EXPECT_FALSE(damage->bSigned);

	// Each reference kind names its target by string.
	EXPECT_EQ(FStringView(weapon.Fields[9].Type->TargetTypeName), "Probe.Texture");
	EXPECT_EQ(FStringView(weapon.Fields[10].Type->TargetTypeName), "Probe.Texture");
	EXPECT_EQ(FStringView(weapon.Fields[11].Type->TargetTypeName), "Probe.AmmoRow");
	EXPECT_EQ(FStringView(weapon.Fields[12].Type->TargetTypeName), "Probe.AmmoRow");
	EXPECT_EQ(FStringView(weapon.Fields[10].Bundle), "UI");

	// Editor metadata present where developer tools are, absent (null) elsewhere; the layout is the same.
#if FRT_WITH_EDITOR_DATA
	ASSERT_NE(weapon.Fields[1].Meta, nullptr);
	EXPECT_EQ(weapon.Fields[1].Meta->Max, 1000.0);
	EXPECT_TRUE(weapon.Fields[1].Meta->UiMin != weapon.Fields[1].Meta->UiMin);   // NoLimit is NaN
	EXPECT_EQ(FStringView(weapon.Fields[5].Meta->Tooltip), "Keyed by Name");
	EXPECT_EQ(weapon.Fields[10].Meta->AllowedTypes.size(), 1u);
#else
	EXPECT_EQ(weapon.Fields[1].Meta, nullptr);
#endif
	EXPECT_EQ(weapon.Fields[2].Meta, nullptr);
}

TEST(DescriptorShapeProbeTest, TheFunctionsInTheTableRunOnATypedInstance)
{
	FRT_TEST_MEMORY_POOL();

	alignas(probe::SProbeWeapon) unsigned char storage[sizeof(probe::SProbeWeapon)];
	probe::WeaponDesc.Construct(storage);
	auto& weapon = *reinterpret_cast<probe::SProbeWeapon*>(storage);
	weapon.Damage = 20.f;
	weapon.RoundsPerMinute = 600.f;

	// The computed tag, through its trampoline.
	SComputedValue dps;
	ASSERT_TRUE(probe::WeaponDesc.ComputedTags[0].Compute(storage, dps));
	EXPECT_EQ(std::bit_cast<double>(dps.Bits), 200.0);
	EXPECT_EQ(FStringView(probe::WeaponDesc.ComputedTags[0].Unit), "1/s");

	// Container ops: an array, an optional and a string map, reached through the field's descriptor and offset.
	const auto fieldAt = [&] (size_t Index) { return storage + probe::WeaponDesc.Fields[Index].Offset; };
	const SContainerOps& arrayOps = *probe::WeaponDesc.Fields[6].Type->Container;
	*static_cast<int32*>(arrayOps.Add(fieldAt(6), FStringView())) = 30;
	*static_cast<int32*>(arrayOps.Add(fieldAt(6), FStringView())) = 45;
	EXPECT_EQ(arrayOps.GetCount(fieldAt(6)), 2u);
	EXPECT_EQ(*static_cast<const int32*>(arrayOps.GetElement(fieldAt(6), 1u)), 45);

	const SContainerOps& optionalOps = *probe::WeaponDesc.Fields[7].Type->Container;
	EXPECT_EQ(optionalOps.GetCount(fieldAt(7)), 0u);
	*static_cast<int32*>(optionalOps.Add(fieldAt(7), FStringView())) = 5;
	EXPECT_EQ(weapon.Override, 5);

	const SContainerOps& mapOps = *probe::WeaponDesc.Fields[8].Type->Container;
	*static_cast<float*>(mapOps.Add(fieldAt(8), "Headshot")) = 2.f;
	ASSERT_NE(mapOps.Find(fieldAt(8), "Headshot"), nullptr);
	EXPECT_EQ(*static_cast<const float*>(mapOps.Find(fieldAt(8), "Headshot")), 2.f);
	EXPECT_EQ(mapOps.Find(fieldAt(8), "Missing"), nullptr);

	// The custom value type's cooked form.
	std::vector<uint8> cooked;
	probe::ColorDesc.Custom->WriteCooked(fieldAt(13), cooked);
	EXPECT_EQ(cooked.size(), sizeof(probe::SProbeColor));
	EXPECT_EQ(probe::ColorDesc.Custom->ReadCooked(cooked, fieldAt(13)), sizeof(probe::SProbeColor));

	// The type-level validator.
	SValidateContext context;
	EXPECT_TRUE(probe::WeaponDesc.ValidateObject(storage, context));
	weapon.Damage = -1.f;
	EXPECT_FALSE(probe::WeaponDesc.ValidateObject(storage, context));
	EXPECT_EQ(context.Message, "negative damage");
	EXPECT_EQ(context.Severity, ESeverity::Error);
	EXPECT_EQ(context.Lookup, nullptr);

	probe::WeaponDesc.Destruct(storage);
}

TEST(DescriptorShapeProbeTest, AStringMapIsVisitedInTheByteOrderOfItsKeysHoweverItWasFilled)
{
	FRT_TEST_MEMORY_POOL();

	const SContainerOps& mapOps = *probe::WeaponDesc.Fields[8].Type->Container;
	const auto visitOrder = [&] (const TStringMap<float>& Map)
	{
		std::vector<FString> keys;
		mapOps.ForEach(&Map, &keys, [] (void* User, FStringView Key, const void* /*Element*/)
		{
			static_cast<std::vector<FString>*>(User)->push_back(FString(Key));
		});
		return keys;
	};

	// The same twelve entries, filled in opposite orders: an unordered map's own order depends on that history.
	std::vector<FString> names;
	for (const char* name : { "Zulu", "alpha", "Bravo", "Head", "Torso", "Leg", "Arm", "x", "Y", "_", "10", "9" })
	{
		names.push_back(FString(name));
	}
	TStringMap<float> forward;
	TStringMap<float> backward;
	for (size_t i = 0u; i < names.size(); ++i)
	{
		forward[names[i]] = static_cast<float>(i);
		backward[names[names.size() - 1u - i]] = static_cast<float>(names.size() - 1u - i);
	}

	std::vector<FString> sorted = names;
	std::sort(sorted.begin(), sorted.end(), [] (const FString& A, const FString& B) { return A.View() < B.View(); });
	EXPECT_EQ(visitOrder(forward), sorted);
	EXPECT_EQ(visitOrder(backward), sorted);
}

TEST(DescriptorShapeProbeTest, ACustomValueThatCannotReadItsNodeSaysWhyInAMessage)
{
	CDataTree tree;
	ASSERT_TRUE(ParseYaml("[1, 2]", tree));
	probe::SProbeColor color;
	FString message;
	EXPECT_FALSE(probe::ColorDesc.Custom->ReadTree(tree.GetRoot(), &color, &message));
	EXPECT_EQ(message, "a color is a sequence of four numbers");
	EXPECT_FALSE(probe::ColorDesc.Custom->ReadTree(tree.GetRoot(), &color, nullptr));
}

TEST(DescriptorShapeProbeTest, TheBuiltinKindConversionsAreThoseOfTheSpec)
{
	EXPECT_TRUE(IsBuiltinConversion(EKind::Int32, EKind::Int64));
	EXPECT_TRUE(IsBuiltinConversion(EKind::Int64, EKind::Int16));   // narrowing: range-checked on read
	EXPECT_TRUE(IsBuiltinConversion(EKind::UInt8, EKind::Int32));
	EXPECT_FALSE(IsBuiltinConversion(EKind::Int32, EKind::UInt32));   // same width, other sign
	EXPECT_TRUE(IsBuiltinConversion(EKind::Int32, EKind::Float));
	EXPECT_TRUE(IsBuiltinConversion(EKind::UInt64, EKind::Double));
	EXPECT_FALSE(IsBuiltinConversion(EKind::Float, EKind::Int32));
	EXPECT_TRUE(IsBuiltinConversion(EKind::Float, EKind::Double));
	EXPECT_TRUE(IsBuiltinConversion(EKind::Double, EKind::Float));
	EXPECT_TRUE(IsBuiltinConversion(EKind::Enum, EKind::String));
	EXPECT_TRUE(IsBuiltinConversion(EKind::String, EKind::Enum));
	EXPECT_TRUE(IsBuiltinConversion(EKind::Bool, EKind::Int32));
	EXPECT_TRUE(IsBuiltinConversion(EKind::UInt8, EKind::Bool));
	EXPECT_FALSE(IsBuiltinConversion(EKind::Bool, EKind::Float));
	EXPECT_FALSE(IsBuiltinConversion(EKind::Int32, EKind::String));
	EXPECT_FALSE(IsBuiltinConversion(EKind::Struct, EKind::Array));
	EXPECT_FALSE(IsBuiltinConversion(EKind::Flags, EKind::String));
	EXPECT_FALSE(IsBuiltinConversion(EKind::AssetRef, EKind::SoftAssetRef));
	EXPECT_TRUE(IsBuiltinConversion(EKind::Custom, EKind::Custom));   // no change
	// The kinds the gameplay addendum reserves convert to nothing else, and nothing converts to them.
	EXPECT_TRUE(IsBuiltinConversion(EKind::EntityRef, EKind::EntityRef));
	EXPECT_FALSE(IsBuiltinConversion(EKind::GameplayTag, EKind::String));
	EXPECT_FALSE(IsBuiltinConversion(EKind::String, EKind::GameplayTag));
	EXPECT_FALSE(IsBuiltinConversion(EKind::GameplayTag, EKind::GameplayTagContainer));
	EXPECT_FALSE(IsBuiltinConversion(EKind::UInt64, EKind::EntityRef));
}

TEST(DescriptorShapeProbeTest, TheReflectionEnumsHaveTextNames)
{
	EXPECT_EQ(enum_::ToString(EKind::SoftRowRef), "SoftRowRef");
	EXPECT_EQ(enum_::ToString(EKind::Custom), "Custom");
	EXPECT_EQ(enum_::ToString(ETypeRole::ImporterSettings), "ImporterSettings");
	EXPECT_EQ(enum_::TEnumTraits<ETypeRole>::Entries.size(), 5u);
	EXPECT_EQ(enum_::ToString(EFieldFlags::AnalyzeRelevant), "AnalyzeRelevant");
	EXPECT_EQ(enum_::ToString(EFieldFlags::TagAsName), "TagAsName");
	EXPECT_EQ(enum_::ToString(EUiHint::AssetThumbnail), "AssetThumbnail");
	EXPECT_EQ(enum_::TEnumTraits<EKind>::Entries.size(), KindCount);
	EXPECT_EQ(static_cast<uint32>(EFieldFlags::AnalyzeRelevant), 1u << 13u);
	EXPECT_EQ(static_cast<uint32>(EFieldFlags::TagAsName), 1u << 14u);
	EXPECT_EQ(enum_::ToString(EFieldFlags::CookRowTags), "CookRowTags");
	EXPECT_EQ(static_cast<uint32>(EFieldFlags::CookRowTags), 1u << 15u);
}
