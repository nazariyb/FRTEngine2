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

	// The string value of a keyed array element's key field (an FString field of the element struct), for the sort.
	[[nodiscard]] FStringView GetKey (const STypeInfo& Element, uint32 KeyIndex, const void* Value) const noexcept
	{
		if (KeyIndex == ~0u)
		{
			return FStringView();
		}
		const uint8* bytes = static_cast<const uint8*>(Value) + Element.Fields[KeyIndex].Offset;
		return reinterpret_cast<const FString*>(bytes)->View();
	}

	bool Write (TypeId Type, const void* Value, assets::EDepFlags Flags, FStringView KeyField, uint32 Depth)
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
			if (info->Base != InvalidTypeId && !Write(info->Base, Value, Flags, FStringView(), Depth + 1u))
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
				if (!Write(field.Type, static_cast<const uint8*>(Value) + field.Offset, fieldFlags, field.KeyField, Depth + 1u))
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
			const uint32 count = ops->GetCount(Value);
			if (info->Kind == EKind::Optional)
			{
				WritePresent(Out, count != 0u);
				return count == 0u || Write(info->Element, ops->GetElement(Value, 0u), Flags, FStringView(), Depth + 1u);
			}
			WriteCount(Out, count);
			std::vector<const void*> elements(count);
			for (uint32 i = 0u; i < count; ++i)
			{
				elements[i] = ops->GetElement(Value, i);
			}
			// A keyed array is written sorted by its key field (ordinal), however it was filled.
			const STypeInfo* element = Registry.Get(info->Element);
			if (!KeyField.IsEmpty() && element != nullptr && element->Kind == EKind::Struct)
			{
				uint32 keyIndex = ~0u;
				for (uint32 i = 0u; i < element->Fields.size(); ++i)
				{
					const STypeInfo* keyType = Registry.Get(element->Fields[i].Type);
					if (element->Fields[i].Name == KeyField && keyType != nullptr && keyType->Kind == EKind::String)
					{
						keyIndex = i;
					}
				}
				std::stable_sort(elements.begin(), elements.end(), [&] (const void* A, const void* B)
				{
					return GetKey(*element, keyIndex, A) < GetKey(*element, keyIndex, B);
				});
			}
			for (const void* item : elements)
			{
				if (!Write(info->Element, item, Flags, FStringView(), Depth + 1u))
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
				state.bOk = state.Writer->Write(state.Element, Element, state.Flags, FStringView(), state.Depth + 1u) && state.bOk;
			});
			return visit.bOk;
		}
		case EKind::AssetRef: case EKind::SoftAssetRef:
		{
			assets::SAssetId64 target;
			std::memcpy(&target.Value, Value, sizeof(target.Value));
			const assets::EDepFlags flags = info->Kind == EKind::AssetRef && !HasAnyFlags(Flags, assets::EDepFlags::EditorOnly)
				? Flags | assets::EDepFlags::Hard : Flags;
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
			if (info->Kind == EKind::RowRef && !HasAnyFlags(Flags, assets::EDepFlags::EditorOnly))
			{
				flags |= assets::EDepFlags::Hard;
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
	std::vector<uint8>& Out)
{
	SWriter writer { Registry, Variant, Sink, Out };
	return Value != nullptr && writer.Write(Type, Value, assets::EDepFlags {}, FStringView(), 0u);
}
}
