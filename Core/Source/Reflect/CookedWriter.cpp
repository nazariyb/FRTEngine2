#include "Reflect/CookedWriter.h"

#include <algorithm>
#include <cstring>

#include "Containers/String.h"
#include "Reflect/TypeRegistry.h"


namespace frt::reflect::cooked
{
namespace
{
constexpr uint32 MaxDepth = 64u;

// The key field of a keyed array's element struct (meta::Keyed): its offset in the element, searched up the base chain
// (a single non-virtual base sits at offset 0). False when the element has no string field of that name, which
// registration refuses.
[[nodiscard]] bool FindKeyOffset (const CTypeRegistry& Registry, TypeId Element, FStringView KeyField, uint32& OutOffset) noexcept
{
	for (const STypeInfo* level = Registry.Get(Element); level != nullptr && level->Kind == EKind::Struct;
		level = level->Base != InvalidTypeId ? Registry.Get(level->Base) : nullptr)
	{
		for (const SFieldInfo& field : level->Fields)
		{
			const STypeInfo* keyType = field.Type != InvalidTypeId ? Registry.Get(field.Type) : nullptr;
			if (field.Name == KeyField && keyType != nullptr && keyType->Kind == EKind::String
				&& !HasAnyFlags(field.Flags, EFieldFlags::Transient))
			{
				OutOffset = field.Offset;
				return true;
			}
		}
	}
	return false;
}

struct SWriter
{
	const CTypeRegistry& Registry;
	EVariant Variant;
	const SReferenceSink& Sink;
	std::vector<uint8>& Out;

	[[nodiscard]] uint32 ImportIndex (assets::SAssetId64 Target, assets::EDepFlags Flags) const
	{
		if (!Target.IsValid())
		{
			return NullImportIndex;
		}
		return Sink.ImportIndex != nullptr ? Sink.ImportIndex(Sink.User, Target, Flags) : 0u;
	}

	bool Write (TypeId Type, const void* Value, assets::EDepFlags Flags, uint32 Depth, FStringView KeyField = {})
	{
		const STypeInfo* info = Registry.Get(Type);
		if (info == nullptr || Depth > MaxDepth)
		{
			return false;
		}
		switch (info->Kind)
		{
		case EKind::Bool:
			WriteBool(Out, *static_cast<const bool*>(Value));
			return true;
		case EKind::Int8: case EKind::Int16: case EKind::Int32: case EKind::Int64:
		case EKind::UInt8: case EKind::UInt16: case EKind::UInt32: case EKind::UInt64:
		{
			uint64 bits = 0u;
			std::memcpy(&bits, Value, info->Size);
			WriteInteger(Out, bits, info->Size);
			return true;
		}
		case EKind::Float:
		{
			float value;
			std::memcpy(&value, Value, sizeof(value));
			WriteFloat(Out, value);
			return true;
		}
		case EKind::Double:
		{
			double value;
			std::memcpy(&value, Value, sizeof(value));
			WriteDouble(Out, value);
			return true;
		}
		case EKind::String:
			// Typed access through the registry's descriptor, not a string getter (the void-getter lint's case).
			WriteString(Out, reinterpret_cast<const FString*>(Value)->View());
			return true;
		case EKind::Enum: case EKind::Flags:
		{
			uint64 bits = 0u;
			std::memcpy(&bits, Value, info->EnumUnderlyingSize);
			WriteInteger(Out, bits, info->EnumUnderlyingSize);
			return true;
		}
		case EKind::Struct:
		{
			if (info->Base != InvalidTypeId && !Write(info->Base, Value, Flags, Depth + 1u))
			{
				return false;
			}
			for (const SFieldInfo& field : info->Fields)
			{
				if (HasAnyFlags(field.Flags, EFieldFlags::Transient)
					|| (Variant == EVariant::Cook && HasAnyFlags(field.Flags, EFieldFlags::EditorOnly)))
				{
					continue;
				}
				assets::EDepFlags fieldFlags = Flags;
				if (HasAnyFlags(field.Flags, EFieldFlags::EditorOnly))
				{
					fieldFlags |= assets::EDepFlags::EditorOnly;
				}
				if (!field.Bundle.IsEmpty())
				{
					fieldFlags |= assets::EDepFlags::Bundle;
				}
				if (HasAnyFlags(field.Flags, EFieldFlags::NoCook))
				{
					fieldFlags |= assets::EDepFlags::EditorOnly;
				}
				if (!Write(field.Type, static_cast<const uint8*>(Value) + field.Offset, fieldFlags, Depth + 1u, field.KeyField))
				{
					return false;
				}
			}
			return true;
		}
		case EKind::Array: case EKind::Optional:
		{
			const SContainerOps* ops = info->Desc != nullptr ? info->Desc->Container : nullptr;
			if (ops == nullptr || ops->GetCount == nullptr || ops->GetElement == nullptr)
			{
				return false;
			}
			if (info->Kind == EKind::Optional)
			{
				const uint32 count = ops->GetCount(Value);
				WritePresent(Out, count != 0u);
				return count == 0u || Write(info->Element, ops->GetElement(Value, 0u), Flags, Depth + 1u);
			}
			// A plain array in the instance's order; a meta::Keyed array sorted by its key field (byte order), however it was
			// filled, as the tree-to-cooked walker writes a keyed mapping in its sorted key order.
			std::vector<const void*> elements;
			if (!GetElementsInCookedOrder(Registry, *info, Value, KeyField, elements))
			{
				return false;
			}
			WriteCount(Out, static_cast<uint32>(elements.size()));
			for (const void* element : elements)
			{
				if (!Write(info->Element, element, Flags, Depth + 1u))
				{
					return false;
				}
			}
			return true;
		}
		case EKind::StringMap:
		{
			const SContainerOps* ops = info->Desc != nullptr ? info->Desc->Container : nullptr;
			if (ops == nullptr || ops->GetCount == nullptr || ops->ForEach == nullptr)
			{
				return false;
			}
			WriteCount(Out, ops->GetCount(Value));
			struct SVisit
			{
				SWriter* Writer;
				TypeId Element;
				assets::EDepFlags Flags;
				uint32 Depth;
				bool bOk;
			};
			SVisit visit { this, info->Element, Flags, Depth, true };
			ops->ForEach(Value, &visit, [] (void* User, FStringView Key, const void* Element)
			{
				SVisit& state = *static_cast<SVisit*>(User);
				WriteString(state.Writer->Out, Key);
				state.bOk = state.Writer->Write(state.Element, Element, state.Flags, state.Depth + 1u) && state.bOk;
			});
			return visit.bOk;
		}
		case EKind::AssetRef: case EKind::SoftAssetRef:
		{
			assets::SAssetId64 target;
			std::memcpy(&target.Value, Value, sizeof(target.Value));
			// A bundle is a soft reference's (decision 19): a hard one under a bundled field drops it.
			assets::EDepFlags flags = Flags;
			if (info->Kind == EKind::AssetRef)
			{
				flags &= ~assets::EDepFlags::Bundle;
				if (!HasAnyFlags(Flags, assets::EDepFlags::EditorOnly))
				{
					flags |= assets::EDepFlags::Hard;
				}
			}
			WriteImportIndex(Out, ImportIndex(target, flags));
			return true;
		}
		case EKind::RowRef: case EKind::SoftRowRef:
		{
			assets::SAssetId64 table;
			uint64 rowId = 0u;
			std::memcpy(&table.Value, Value, sizeof(table.Value));
			std::memcpy(&rowId, static_cast<const uint8*>(Value) + sizeof(uint64), sizeof(rowId));
			assets::EDepFlags flags = Flags | assets::EDepFlags::Row;
			if (info->Kind == EKind::RowRef)
			{
				flags &= ~assets::EDepFlags::Bundle;
				if (!HasAnyFlags(Flags, assets::EDepFlags::EditorOnly))
				{
					flags |= assets::EDepFlags::Hard;
				}
			}
			WriteImportIndex(Out, ImportIndex(table, flags));
			WriteRowId(Out, rowId);
			return true;
		}
		case EKind::Custom:
		{
			const SCustomOps* ops = info->Desc != nullptr ? info->Desc->Custom : nullptr;
			if (ops == nullptr || ops->WriteCooked == nullptr)
			{
				return false;
			}
			ops->WriteCooked(Value, Out);
			return true;
		}
		default:
			return false;
		}
	}
};
}

bool WriteValue (const CTypeRegistry& Registry, TypeId Type, const void* Value, EVariant Variant, const SReferenceSink& Sink,
	std::vector<uint8>& Out, FStringView KeyField)
{
	SWriter writer { Registry, Variant, Sink, Out };
	return Value != nullptr && writer.Write(Type, Value, assets::EDepFlags {}, 0u, KeyField);
}

bool GetElementsInCookedOrder (const CTypeRegistry& Registry, const STypeInfo& Array, const void* Value, FStringView KeyField,
	std::vector<const void*>& Out)
{
	Out.clear();
	const SContainerOps* ops = Array.Desc != nullptr ? Array.Desc->Container : nullptr;
	if (Value == nullptr || ops == nullptr || ops->GetCount == nullptr || ops->GetElement == nullptr)
	{
		return false;
	}
	const uint32 count = ops->GetCount(Value);
	Out.resize(count);
	for (uint32 i = 0u; i < count; ++i)
	{
		Out[i] = ops->GetElement(Value, i);
	}
	if (KeyField.IsEmpty())
	{
		return true;
	}
	uint32 keyOffset = 0u;
	if (!FindKeyOffset(Registry, Array.Element, KeyField, keyOffset))
	{
		Out.clear();
		return false;
	}
	std::stable_sort(Out.begin(), Out.end(), [keyOffset] (const void* A, const void* B)
	{
		const FString& keyA = *reinterpret_cast<const FString*>(static_cast<const uint8*>(A) + keyOffset);
		const FString& keyB = *reinterpret_cast<const FString*>(static_cast<const uint8*>(B) + keyOffset);
		return keyA.View() < keyB.View();
	});
	return true;
}
}
