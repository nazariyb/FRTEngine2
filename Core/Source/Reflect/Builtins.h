#pragma once

#include <new>
#include <type_traits>

#include "CoreTypes.h"
#include "Assets/AssetRef.h"
#include "Containers/String.h"
#include "Reflect/TypeDesc.h"


/**
 * The builtin descriptors (design §6.3.1-§6.3.2): bool, the integers, float, double and FString as header-inline
 * constexpr objects, and the one way to reach the descriptor of any C++ field type, TTypeDescOf<T>::Value. Enums
 * (Reflect/EnumDesc.h), containers (Reflect/ContainerOps.h) and the custom value types (Reflect/CustomOps.h) add their
 * specializations of TTypeDescOf in their own headers; Reflect/ReflectMacros.h includes them all and is what a module
 * includes.
 *
 * Every image has its own identical copy of these objects (the address of dllimport data is not a constant expression
 * on MSVC). The registry never compares their addresses: a builtin is resolved by its name to Core's entry, so a game
 * image's copy is never registered by the game (M5 decision 13). Builtin descriptors are objects, never constexpr
 * references bound to one (14.38 and 14.44 reject those in constant expressions; S0's descriptor-shape probe).
 */
namespace frt::graphics
{
// Runtime payload types used as reference targets only (§6.2's table): declared here so a module can write
// TSoftAssetRef<graphics::STexture> without the renderer's headers. FRT_DECLARE_TYPE below names them; no descriptor is
// defined for them, because a reference names its target by name and the registry's entry of that name is the
// import-facts type Core registers (Reflect/RegisterCoreTypes.cpp).
struct STexture;
struct SRenderModel;
struct SMesh;
struct SMaterial;
}


namespace frt::reflect
{
/**
 * The primary template of a C++ type's reflected name (declared in TypeDesc.h). FRT_DECLARE_TYPE specializes it with
 * bDefined, Name and, for a struct, the descriptor FRT_REFLECT_STRUCT defines in one .cpp of its image.
 */
template <typename T>
struct TTypeTraits
{
	static constexpr bool bDefined = false;
};


/**
 * The descriptor of a C++ field type: Value is a pointer to a builtin's header-inline descriptor, to an enum's or a
 * container's (instantiated in the using image), or to a struct's descriptor in its image (FRT_REFLECT_STRUCT). The
 * primary template is the struct case; a type that is none of these does not compile here.
 */
template <typename T, typename Enable = void>
struct TTypeDescOf
{
	static_assert(
		TTypeTraits<T>::bDefined,
		"not a reflected type: declare it with FRT_DECLARE_TYPE (and FRT_REFLECT_STRUCT in one .cpp of its module)");
	static constexpr const STypeDesc* Value = &TTypeTraits<T>::Desc;
};


namespace detail
{
template <typename T>
inline constexpr bool AlwaysFalse = false;


// STypeDesc's Construct, Destruct and Copy for a C++ type, instantiated in the image that describes it.
template <typename T>
struct TObjectFunctions
{
	static void Construct (void* Object) { new (Object) T(); }
	static void Destruct (void* Object) { static_cast<T*>(Object)->~T(); }

	static void Copy (void* Destination, const void* Source)
	{
		*static_cast<T*>(Destination) = *static_cast<const T*>(Source);
	}
};


// An integer's kind by its width and signedness, whatever its C++ spelling (int, long, int32_t are one kind here).
template <typename T>
constexpr EKind GetIntegerKind () noexcept
{
	if constexpr (std::is_signed_v<T>)
	{
		if constexpr (sizeof(T) == 1u)
		{
			return EKind::Int8;
		}
		else if constexpr (sizeof(T) == 2u)
		{
			return EKind::Int16;
		}
		else if constexpr (sizeof(T) == 4u)
		{
			return EKind::Int32;
		}
		else
		{
			static_assert(sizeof(T) == 8u);
			return EKind::Int64;
		}
	}
	else
	{
		if constexpr (sizeof(T) == 1u)
		{
			return EKind::UInt8;
		}
		else if constexpr (sizeof(T) == 2u)
		{
			return EKind::UInt16;
		}
		else if constexpr (sizeof(T) == 4u)
		{
			return EKind::UInt32;
		}
		else
		{
			static_assert(sizeof(T) == 8u);
			return EKind::UInt64;
		}
	}
}
}


// The scalar builtins: one object per kind, named as the schema lock and the JSON Schema writer print them.
inline constexpr STypeDesc BoolTypeDesc { .Name = "bool", .Kind = EKind::Bool, .Size = 1u, .Alignment = 1u };
inline constexpr STypeDesc Int8TypeDesc { .Name = "int8", .Kind = EKind::Int8, .Size = 1u, .Alignment = 1u };
inline constexpr STypeDesc Int16TypeDesc { .Name = "int16", .Kind = EKind::Int16, .Size = 2u, .Alignment = 2u };
inline constexpr STypeDesc Int32TypeDesc { .Name = "int32", .Kind = EKind::Int32, .Size = 4u, .Alignment = 4u };
inline constexpr STypeDesc Int64TypeDesc { .Name = "int64", .Kind = EKind::Int64, .Size = 8u, .Alignment = 8u };
inline constexpr STypeDesc UInt8TypeDesc { .Name = "uint8", .Kind = EKind::UInt8, .Size = 1u, .Alignment = 1u };
inline constexpr STypeDesc UInt16TypeDesc { .Name = "uint16", .Kind = EKind::UInt16, .Size = 2u, .Alignment = 2u };
inline constexpr STypeDesc UInt32TypeDesc { .Name = "uint32", .Kind = EKind::UInt32, .Size = 4u, .Alignment = 4u };
inline constexpr STypeDesc UInt64TypeDesc { .Name = "uint64", .Kind = EKind::UInt64, .Size = 8u, .Alignment = 8u };
inline constexpr STypeDesc FloatTypeDesc { .Name = "float", .Kind = EKind::Float, .Size = 4u, .Alignment = 4u };
inline constexpr STypeDesc DoubleTypeDesc { .Name = "double", .Kind = EKind::Double, .Size = 8u, .Alignment = 8u };
inline constexpr STypeDesc StringTypeDesc {
	.Name = "string",
	.Kind = EKind::String,
	.Size = static_cast<uint32>(sizeof(FString)),
	.Alignment = static_cast<uint32>(alignof(FString))
};

// The descriptor of a scalar kind (Bool ... Double, String); null for every other kind.
[[nodiscard]] constexpr const STypeDesc* GetScalarTypeDesc (EKind Kind) noexcept
{
	switch (Kind)
	{
		case EKind::Bool: return &BoolTypeDesc;
		case EKind::Int8: return &Int8TypeDesc;
		case EKind::Int16: return &Int16TypeDesc;
		case EKind::Int32: return &Int32TypeDesc;
		case EKind::Int64: return &Int64TypeDesc;
		case EKind::UInt8: return &UInt8TypeDesc;
		case EKind::UInt16: return &UInt16TypeDesc;
		case EKind::UInt32: return &UInt32TypeDesc;
		case EKind::UInt64: return &UInt64TypeDesc;
		case EKind::Float: return &FloatTypeDesc;
		case EKind::Double: return &DoubleTypeDesc;
		case EKind::String: return &StringTypeDesc;
		default: return nullptr;
	}
}


template <>
struct TTypeDescOf<bool>
{
	static constexpr const STypeDesc* Value = &BoolTypeDesc;
};


template <typename T>
struct TTypeDescOf<T, std::enable_if_t<std::is_integral_v<T> && !std::is_same_v<T, bool>>>
{
	static constexpr const STypeDesc* Value = GetScalarTypeDesc(detail::GetIntegerKind<T>());
};


template <>
struct TTypeDescOf<float>
{
	static constexpr const STypeDesc* Value = &FloatTypeDesc;
};


template <>
struct TTypeDescOf<double>
{
	static constexpr const STypeDesc* Value = &DoubleTypeDesc;
};


template <>
struct TTypeDescOf<FString>
{
	static constexpr const STypeDesc* Value = &StringTypeDesc;
};


// ---- References (§8.3): the target by name (TTypeTraits<Target>::Name), never by a descriptor address ----


namespace detail
{
template <typename TRef, EKind Kind>
inline constexpr STypeDesc ReferenceTypeDesc {
	.Kind = Kind,
	.Size = static_cast<uint32>(sizeof(TRef)),
	.Alignment = static_cast<uint32>(alignof(TRef)),
	.TargetTypeName = TRef::GetTargetTypeName()
};
}


template <typename TTarget>
struct TTypeDescOf<assets::TAssetRef<TTarget>>
{
	static constexpr const STypeDesc* Value = &detail::ReferenceTypeDesc<assets::TAssetRef<TTarget>, EKind::AssetRef>;
};


template <typename TTarget>
struct TTypeDescOf<assets::TSoftAssetRef<TTarget>>
{
	static constexpr const STypeDesc* Value =
		&detail::ReferenceTypeDesc<assets::TSoftAssetRef<TTarget>, EKind::SoftAssetRef>;
};


template <typename TRow>
struct TTypeDescOf<assets::TRowRef<TRow>>
{
	static constexpr const STypeDesc* Value = &detail::ReferenceTypeDesc<assets::TRowRef<TRow>, EKind::RowRef>;
};


template <typename TRow>
struct TTypeDescOf<assets::TSoftRowRef<TRow>>
{
	static constexpr const STypeDesc* Value = &detail::ReferenceTypeDesc<assets::TSoftRowRef<TRow>, EKind::SoftRowRef>;
};


// The reference kinds that never load implicitly: meta::Bundle is allowed on these only (§6.3.2).
template <typename T>
inline constexpr bool IsSoftReference = false;
template <typename T>
inline constexpr bool IsSoftReference<assets::TSoftAssetRef<T>> = true;
template <typename T>
inline constexpr bool IsSoftReference<assets::TSoftRowRef<T>> = true;


/**
 * The descriptor of a member FRT_TRANSIENT declares: never serialized, shown, hashed into the schema or registered, only
 * its extent counted by the exhaustiveness check (and LayoutHash). bTrivial: the member owns nothing (trivially
 * destructible), so it cannot hold TLSF memory and does not stop the type being worker-constructible.
 */
namespace detail
{
inline constexpr FStringLiteral OpaqueTypeName = "$opaque";
inline constexpr FStringLiteral OpaqueTrivialTypeName = "$opaque.trivial";

template <uint32 Size, uint32 Alignment, bool bTrivial>
inline constexpr STypeDesc OpaqueTypeDesc {
	.Name = OpaqueTypeName,
	.Kind = EKind::Custom,
	.Size = Size,
	.Alignment = Alignment
};

template <uint32 Size, uint32 Alignment>
inline constexpr STypeDesc OpaqueTypeDesc<Size, Alignment, true> {
	.Name = OpaqueTrivialTypeName,
	.Kind = EKind::Custom,
	.Size = Size,
	.Alignment = Alignment
};
}
}


// The reflected names of the runtime payloads (§6.2): references to them resolve to Core's import-facts types.
template <>
struct frt::reflect::TTypeTraits<frt::graphics::STexture>
{
	static constexpr bool bDefined = true;
	static constexpr ::frt::FStringLiteral Name = "frt.Texture";
};


template <>
struct frt::reflect::TTypeTraits<frt::graphics::SRenderModel>
{
	static constexpr bool bDefined = true;
	static constexpr ::frt::FStringLiteral Name = "frt.Model";
};


template <>
struct frt::reflect::TTypeTraits<frt::graphics::SMesh>
{
	static constexpr bool bDefined = true;
	static constexpr ::frt::FStringLiteral Name = "frt.Mesh";
};


template <>
struct frt::reflect::TTypeTraits<frt::graphics::SMaterial>
{
	static constexpr bool bDefined = true;
	static constexpr ::frt::FStringLiteral Name = "frt.Material";
};
