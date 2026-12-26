#pragma once

#include <type_traits>
#include <utility>

#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Assets/Runtime/AssetHandle.h"
#include "Assets/Runtime/SlotApi.h"
#include "Reflect/TypeDesc.h"


/**
 * TAssetPtr<T>, the strong live handle, and TAssetClone<T>, the game's mutable copy (AssetManager-Design §8.3, §8.7;
 * M6 decisions 2, 21, 51).
 *
 * TAssetPtr<T> is { HAsset }: 8 bytes, module ABI v9, and every member is inline over the exported functions of
 * Assets/Runtime/SlotApi.h, so no inline code touches a slot column. A copy is an atomic increment from at least one:
 * cheap and legal on any thread, so world clones stay cheap (decision 12); a destruction that drops the last public ref
 * only enqueues the slot, and the next full Pump decides (§8.7). Get() returns the payload when Ready, else the type's
 * placeholder: never null for a valid handle of a bound type (§8.9). Only const T* is handed out; mutation goes through
 * Clone(). Raw pointers from Get() are valid until the next full Pump (§8.3).
 *
 * A typed handle is made on the main thread, where its slot's type is checked once (MakeTypedRef, decision 51): a slot of
 * an unrelated type gives an empty handle (Debug asserts; Development and Release log LOAD001 once).
 */
namespace frt::assets
{
template <typename T>
class TAssetPtr;


namespace detail
{
/**
 * The TypeIds a typed handle of T checks its slot against: T's reflected type (by TTypeTraits<T>::Name, FRT_DECLARE_TYPE)
 * and, for a table view, the row type. Assets/Types/DataTable.h specializes it for TDataTable<TRow> (frt.DataTable and
 * TRow), so a caller of TRowRef::GetTable includes that header.
 */
template <typename T>
struct TRefTypeIds
{
	[[nodiscard]] static reflect::TypeId GetType () noexcept { return FindRefTypeId(reflect::TTypeTraits<T>::Name); }
	[[nodiscard]] static reflect::TypeId GetRowType () noexcept { return reflect::InvalidTypeId; }
};
}


// The game's mutable copy of a payload plus a TAssetPtr to its source, so the TAssetRefs it copied stay valid (§8.3).
template <typename T>
struct TAssetClone
{
	T Value;
	TAssetPtr<T> Source;

	[[nodiscard]] T* operator-> () noexcept { return &Value; }
	[[nodiscard]] const T* operator-> () const noexcept { return &Value; }
	[[nodiscard]] T& operator* () noexcept { return Value; }
	[[nodiscard]] const T& operator* () const noexcept { return Value; }
};


template <typename T>
class TAssetPtr
{
public:
	using ValueType = T;

	TAssetPtr () noexcept = default;

	TAssetPtr (const TAssetPtr& Other) noexcept
		: Slot(Other.Slot)
	{
		if (Slot.IsValid())
		{
			detail::AddPublicRef(Slot);
		}
	}

	TAssetPtr (TAssetPtr&& Other) noexcept
		: Slot(std::exchange(Other.Slot, HAsset {}))
	{}

	TAssetPtr& operator= (const TAssetPtr& Other) noexcept
	{
		if (this != &Other)
		{
			TAssetPtr copy(Other);
			Swap(copy);
		}
		return *this;
	}

	TAssetPtr& operator= (TAssetPtr&& Other) noexcept
	{
		if (this != &Other)
		{
			Reset();
			Slot = std::exchange(Other.Slot, HAsset {});
		}
		return *this;
	}

	~TAssetPtr () { Reset(); }

	/**
	 * Main thread: a new strong handle to Slot after decision 51's check (MakeTypedRef takes the public ref). Empty for an
	 * invalid or stale slot or one of another type. What CStreamableHandle::Get, LoadNow and TryGet return through.
	 */
	[[nodiscard]] static TAssetPtr FromSlot (HAsset Slot) noexcept
	{
		TAssetPtr pointer;
		pointer.Slot =
			detail::MakeTypedRef(Slot, detail::TRefTypeIds<T>::GetType(), detail::TRefTypeIds<T>::GetRowType());
		return pointer;
	}

	// Drops the public ref (the last one only enqueues the slot) and leaves the handle empty. Any thread.
	void Reset () noexcept
	{
		if (Slot.IsValid())
		{
			detail::ReleasePublicRef(std::exchange(Slot, HAsset {}));
		}
	}

	void Swap (TAssetPtr& Other) noexcept { std::swap(Slot, Other.Slot); }

	// Any thread holding the handle: the payload when Ready, else a placeholder; null only for an empty handle (and,
	// outside Debug, for a slot whose type's module was unloaded, §6.7).
	[[nodiscard]] const T* Get () const noexcept { return static_cast<const T*>(detail::GetPayload(Slot)); }
	[[nodiscard]] const T* operator-> () const noexcept { return Get(); }
	[[nodiscard]] const T& operator* () const noexcept { return *Get(); }

	[[nodiscard]] bool IsValid () const noexcept { return Slot.IsValid(); }
	explicit operator bool () const noexcept { return IsValid(); }
	[[nodiscard]] bool IsReady () const noexcept { return detail::IsReady(Slot); }
	[[nodiscard]] bool HasFailed () const noexcept { return detail::HasFailed(Slot); }
	[[nodiscard]] bool IsBound () const noexcept { return detail::IsBound(Slot); }
	[[nodiscard]] uint32 GetContentVersion () const noexcept { return detail::GetContentVersion(Slot); }
	[[nodiscard]] TAssetHandle<T> GetHandle () const noexcept { return TAssetHandle<T> { Slot }; }
	[[nodiscard]] HAsset GetSlot () const noexcept { return Slot; }
	[[nodiscard]] SAssetId64 GetId () const noexcept { return detail::GetSlotId(Slot); }

	// A mutable copy of the payload (or placeholder) and a strong handle to its source; Value is T's default for an empty
	// handle. T must be copy-constructible.
	[[nodiscard]] TAssetClone<T> Clone () const
	{
		static_assert(std::is_copy_constructible_v<T>, "TAssetPtr<T>::Clone copies the payload: T must be copyable");
		const T* payload = Get();
		return payload != nullptr ? TAssetClone<T> { *payload, *this } : TAssetClone<T> { T {}, TAssetPtr {} };
	}

	// Copies the payload (or placeholder) into Out; false, leaving Out alone, for an empty handle.
	bool CopyTo (T& Out) const
	{
		static_assert(
			std::is_copy_assignable_v<T>, "TAssetPtr<T>::CopyTo assigns the payload: T must be copy-assignable");
		const T* payload = Get();
		if (payload == nullptr)
		{
			return false;
		}
		Out = *payload;
		return true;
	}

	// Same slot.
	[[nodiscard]] bool operator== (const TAssetPtr& Other) const noexcept { return Slot == Other.Slot; }

private:
	HAsset Slot;
};


static_assert(sizeof(TAssetPtr<int>) == 8u);

template <typename T>
TAssetPtr<T> TAssetHandle<T>::Resolve () const
{
	return TAssetPtr<T>::FromSlot(detail::Resolve(Handle));
}
}
