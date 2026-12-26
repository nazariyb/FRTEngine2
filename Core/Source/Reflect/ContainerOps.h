#pragma once

#include <algorithm>
#include <optional>
#include <vector>

#include "Containers/Array.h"
#include "Containers/String.h"
#include "Containers/StringMap.h"
#include "Reflect/Builtins.h"


/**
 * The container descriptors (design §6.3.1, §6.3.3): TArray<T>, TStringMap<T> and std::optional<T>, with their
 * SContainerOps instantiated in the image that uses the container, so they leave with it (§6.1). The generic walkers
 * (Reflect/TreeWalkers.h), the cooked writer (Reflect/CookedWriter.h) and gathering reach the elements through these
 * ops and the element's descriptor; a container needs nothing else.
 *
 * A container descriptor has no name of its own: the registry names it after its kind and element when it registers it
 * ("Array<Game.FireMode>", "StringMap<float>", "Optional<int32>"), so the same container used by Core and by a game
 * resolves to one entry, Core's when Core uses it too (M5 decision 13).
 *
 * A string map is visited in the byte order of its keys, never the hash map's own order (TypeDesc.h, SContainerOps):
 * the entries are sorted in a std::vector, which is not TLSF's, so a worker may run it.
 */
namespace frt::reflect
{
namespace detail
{
template <typename TElement>
struct TArrayOps
{
	using TContainer = TArray<TElement>;

	static uint32 GetCount (const void* Container) { return static_cast<const TContainer*>(Container)->Count(); }

	static const void* GetElement (const void* Container, uint32 Index)
	{
		const TContainer& array = *static_cast<const TContainer*>(Container);
		return Index < array.Count() ? &array[static_cast<int64>(Index)] : nullptr;
	}

	static void* GetMutableElement (void* Container, uint32 Index)
	{
		TContainer& array = *static_cast<TContainer*>(Container);
		return Index < array.Count() ? &array[static_cast<int64>(Index)] : nullptr;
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

	static void Reserve (void* Container, uint32 Count)
	{
		TContainer& array = *static_cast<TContainer*>(Container);
		if (Count > array.GetCapacity())
		{
			array.SetCapacity(Count);
		}
	}

	static void* Add (void* Container, FStringView /*Key*/) { return &static_cast<TContainer*>(Container)->Add(); }

	static constexpr SContainerOps Ops {
		.GetCount = &GetCount,
		.GetElement = &GetElement,
		.GetMutableElement = &GetMutableElement,
		.ForEach = &ForEach,
		.Clear = &Clear,
		.Reserve = &Reserve,
		.Add = &Add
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

	static const void* GetElement (const void* Container, uint32 Index)
	{
		const TContainer& optional = *static_cast<const TContainer*>(Container);
		return Index == 0u && optional.has_value() ? &*optional : nullptr;
	}

	static void* GetMutableElement (void* Container, uint32 Index)
	{
		TContainer& optional = *static_cast<TContainer*>(Container);
		return Index == 0u && optional.has_value() ? &*optional : nullptr;
	}

	static void ForEach (
		const void* Container,
		void* User,
		void (*Visit)(void* User, FStringView Key, const void* Element))
	{
		const TContainer& optional = *static_cast<const TContainer*>(Container);
		if (optional.has_value())
		{
			Visit(User, FStringView(), &*optional);
		}
	}

	static void Clear (void* Container) { static_cast<TContainer*>(Container)->reset(); }

	static void* Add (void* Container, FStringView /*Key*/) { return &static_cast<TContainer*>(Container)->emplace(); }

	static constexpr SContainerOps Ops {
		.GetCount = &GetCount,
		.GetElement = &GetElement,
		.GetMutableElement = &GetMutableElement,
		.ForEach = &ForEach,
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


template <typename TContainer, typename TElement, EKind Kind, typename TOps>
inline constexpr STypeDesc ContainerTypeDesc {
	.Kind = Kind,
	.Size = static_cast<uint32>(sizeof(TContainer)),
	.Alignment = static_cast<uint32>(alignof(TContainer)),
	.Element = TTypeDescOf<TElement>::Value,
	.Container = &TOps::Ops
};
}


template <typename TElement, typename TAllocator>
struct TTypeDescOf<TArray<TElement, TAllocator>>
{
	static_assert(std::is_same_v<TAllocator, memory::DefaultPool>, "a reflected TArray uses the default pool");
	static constexpr const STypeDesc* Value =
		&detail::ContainerTypeDesc<TArray<TElement>, TElement, EKind::Array, detail::TArrayOps<TElement>>;
};


template <typename TElement>
struct TTypeDescOf<TStringMap<TElement>>
{
	static constexpr const STypeDesc* Value =
		&detail::ContainerTypeDesc<TStringMap<TElement>, TElement, EKind::StringMap, detail::TStringMapOps<TElement>>;
};


template <typename TElement>
struct TTypeDescOf<std::optional<TElement>>
{
	static constexpr const STypeDesc* Value =
		&detail::ContainerTypeDesc<std::optional<TElement>, TElement, EKind::Optional, detail::TOptionalOps<TElement>>;
};
}
