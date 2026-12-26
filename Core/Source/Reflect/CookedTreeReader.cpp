#include "Reflect/TreeWalkers.h"

#include <cstring>
#include <new>

#include "Reflect/DataTreeArchive.h"
#include "Reflect/TypeRegistry.h"


// reflect::ReadCookedTree (TreeWalkers.h; M7 decision 13, piece B7): WriteCookedFromTree's inverse, the cooked stream of a
// value as a full tree. Its own file, not TreeWalkers.cpp, which the DataAsset and DataTable builders' rows glob (decision
// 49): it is the Material builder's source (a `base:` output is read back with it), so it stays pure
// (Tools/Lint/CheckPipeline.py) and reads only the registry's STypeInfo, the per-kind decoders of Reflect/CookedWriter.h
// and a custom value type's own ops.
//
// What each kind becomes, as WriteTree writes it without a baseline (so ReadTyped reads the tree back to the value the
// stream holds, and WriteCookedFromTree cooks it back to the same bytes):
// - bool `true` / `false`; integers and floats their canonical text (AppendScalarText: shortest round trip at the field's
//   own precision); enums their entry's name, flags a flow sequence of names; strings double-quoted text;
// - a struct a map of its serialized fields in descriptor order, its base's first (Transient never; EditorOnly only in
//   the Dev variant, as the stream holds them), meta::Deprecated fields included (the stream holds them; ReadTyped reads
//   them), Flow where the field or the type says so;
// - an array a sequence, a meta::Keyed array a map keyed by its key field (the element's other fields below the key, in
//   the stream's key order), a string map a map in the stream's key order, an optional its value or null;
// - an asset reference `{ $asset, sub? }` from its import (a sub-asset by its native id, `sub: $<16 hex>`: a label is not
//   cooked, nor is a path hint), a row reference `{ $asset, row: "$<16 hex>", id: $<16 hex> }` - its table's GUID and its
//   RowId as an `id` pin (the row's key is not cooked; the pin alone gives the id back), a null reference null;
// - a custom value its own ops' WriteTree of the value their ReadCooked read (a default-constructed temporary of the
//   custom type, as the cooked writer makes: SColor, vectors - nothing that allocates).
// An import whose GUID is zero names the asset that holds the stream (§11.3); this reader does not know that asset, so it
// writes the zero GUID as given (a tree for a person: `dump asset`). A caller that reads the tree as data puts the
// asset's own GUID into Imports first, as the Material builder does for a base's self-references.
namespace frt::reflect
{
namespace
{
class CCookedTreeReader
{
public:
	CCookedTreeReader (
		const CTypeRegistry& InRegistry,
		std::span<const uint8> InBytes,
		std::span<const assets::SAssetId> InImports,
		cooked::EVariant InVariant) noexcept
		: Registry(InRegistry)
		, Bytes(InBytes)
		, Imports(InImports)
		, Variant(InVariant)
	{}

	[[nodiscard]] uint32 GetOffset () const noexcept { return Offset; }

	// One value of Type at the stream's position, as one value of Builder (a value is due there). KeyField: the meta::Keyed
	// key of the field the value is held in (a keyed array's); bFlow: the field asks for flow style.
	bool ReadValue (TypeId Type, FStringView KeyField, bool bFlow, CDataTreeBuilder& Builder, uint32 Level)
	{
		const STypeInfo* info = Registry.Get(Type);
		if (info == nullptr || Level > MaxWalkDepth)
		{
			return false;
		}
		const ECollectionStyle style =
			bFlow || HasAnyFlags(info->Flags, EFieldFlags::Flow) ? ECollectionStyle::Flow : ECollectionStyle::Block;
		switch (info->Kind)
		{
			case EKind::Bool:
			{
				uint64 bits = 0u;
				if (!Take(1u, bits) || bits > 1u)
				{
					return false;
				}
				return Builder.Scalar(
					bits != 0u ? FStringView("true") : FStringView("false"), EScalarStyle::Plain, 0u, 0u);
			}
			case EKind::Int8:
			case EKind::Int16:
			case EKind::Int32:
			case EKind::Int64:
			case EKind::UInt8:
			case EKind::UInt16:
			case EKind::UInt32:
			case EKind::UInt64:
			case EKind::Float:
			case EKind::Double:
			{
				uint64 bits = 0u;
				if (info->Size == 0u || info->Size > 8u || !Take(info->Size, bits))
				{
					return false;
				}
				FString text;
				AppendScalarText(text, info->Kind, bits);   // at the kind's own width, as WriteTree writes it
				return Builder.Scalar(text.View(), EScalarStyle::Plain, 0u, 0u);
			}
			case EKind::String:
			{
				FStringView text;
				return TakeString(text) && Builder.Scalar(text, EScalarStyle::DoubleQuoted, 0u, 0u);
			}
			case EKind::Enum:
			{
				int64 value = 0;
				if (!TakeEnum(*info, value))
				{
					return false;
				}
				for (const SEnumEntryInfo& entry : info->EnumEntries)
				{
					if (entry.Value == value)
					{
						return Builder.Scalar(entry.Name, EScalarStyle::Plain, 0u, 0u);
					}
				}
				return false;   // a value that names no entry: the cook writes none
			}
			case EKind::Flags:
			{
				int64 value = 0;
				if (!TakeEnum(*info, value))
				{
					return false;
				}
				uint64 bits = static_cast<uint64>(value);
				Builder.BeginSequence(0u, 0u, ECollectionStyle::Flow);
				for (const SEnumEntryInfo& entry : info->EnumEntries)
				{
					const uint64 mask = static_cast<uint64>(entry.Value);
					if (mask != 0u && (bits & mask) == mask)
					{
						Builder.Scalar(entry.Name, EScalarStyle::Plain, 0u, 0u);
						bits &= ~mask;
					}
				}
				return Builder.End() && bits == 0u;
			}
			case EKind::Struct:
				Builder.BeginMap(0u, 0u, style);
				return ReadFields(Type, {}, nullptr, Builder, Level) && Builder.End();
			case EKind::Array: return ReadArray(*info, KeyField, style, Builder, Level);
			case EKind::StringMap:
			{
				uint64 count = 0u;
				if (!Take(4u, count) || count > (Bytes.size() - Offset) / 4u)   // each entry holds at least its key's length
				{
					return false;
				}
				Builder.BeginMap(0u, 0u, style);
				for (uint64 i = 0u; i < count; ++i)
				{
					FStringView key;
					if (!TakeString(key) || !Builder.Key(key, 0u, 0u)
						|| !ReadValue(info->Element, {}, false, Builder, Level + 1u))
					{
						return false;
					}
				}
				return Builder.End();
			}
			case EKind::Optional:
			{
				uint64 present = 0u;
				if (!Take(1u, present) || present > 1u)
				{
					return false;
				}
				return present == 0u
					? Builder.Null(0u, 0u)
					: ReadValue(info->Element, KeyField, bFlow, Builder, Level + 1u);
			}
			case EKind::AssetRef:
			case EKind::SoftAssetRef:
			{
				uint64 index = 0u;
				if (!Take(4u, index))
				{
					return false;
				}
				if (index == cooked::NullImportIndex)
				{
					return Builder.Null(0u, 0u);
				}
				if (index >= Imports.size())
				{
					return false;
				}
				return WriteImport(Imports[static_cast<size_t>(index)], false, Builder);
			}
			case EKind::RowRef:
			case EKind::SoftRowRef:
			{
				uint64 index = 0u;
				uint64 rowId = 0u;
				if (!Take(4u, index) || !Take(8u, rowId))
				{
					return false;
				}
				if (index == cooked::NullImportIndex)
				{
					return rowId == 0u && Builder.Null(0u, 0u);
				}
				if (index >= Imports.size() || rowId == 0u)
				{
					return false;
				}
				return WriteImport(assets::SAssetId { Imports[static_cast<size_t>(index)].Guid, rowId }, true, Builder);
			}
			case EKind::Custom: return ReadCustom(*info, Builder);
			default: return false;
		}
	}

private:
	/**
	 * The serialized fields of struct Type, its base's first, as keys and values of the open map: what CCookWriter's
	 * CookStruct wrote. KeyField: a keyed array element's key field, whose string is the element's key (into *OutKey), not
	 * one of its keys.
	 */
	bool ReadFields (TypeId Type, FStringView KeyField, FString* OutKey, CDataTreeBuilder& Builder, uint32 Level)
	{
		const STypeInfo* info = Registry.Get(Type);
		if (info == nullptr || info->Kind != EKind::Struct || Level > MaxWalkDepth)
		{
			return false;
		}
		if (info->Base != InvalidTypeId && !ReadFields(info->Base, KeyField, OutKey, Builder, Level + 1u))
		{
			return false;
		}
		for (const SFieldInfo& field : info->Fields)
		{
			if (HasAnyFlags(field.Flags, EFieldFlags::Transient)
				|| (Variant == cooked::EVariant::Cook && HasAnyFlags(field.Flags, EFieldFlags::EditorOnly)))
			{
				continue;
			}
			if (!KeyField.IsEmpty() && field.Name == KeyField)
			{
				FStringView key;
				if (OutKey == nullptr || !TakeString(key))
				{
					return false;
				}
				*OutKey = FString(key);
				continue;
			}
			if (!Builder.Key(field.Name, 0u, 0u)
				|| !ReadValue(
					field.Type, field.KeyField, HasAnyFlags(field.Flags, EFieldFlags::Flow), Builder, Level + 1u))
			{
				return false;
			}
		}
		return true;
	}

	bool ReadArray (
		const STypeInfo& Array,
		FStringView KeyField,
		ECollectionStyle Style,
		CDataTreeBuilder& Builder,
		uint32 Level)
	{
		uint64 count = 0u;
		if (!Take(4u, count) || count > Bytes.size() - Offset)   // a loose bound (an empty struct takes no bytes), as ReadCooked's
		{
			return false;
		}
		if (KeyField.IsEmpty())
		{
			Builder.BeginSequence(0u, 0u, Style);
			for (uint64 i = 0u; i < count; ++i)
			{
				if (!ReadValue(Array.Element, {}, false, Builder, Level + 1u))
				{
					return false;
				}
			}
			return Builder.End();
		}
		// A keyed array: each element's key is one of its fields, which may come after others, so the element's map is
		// built apart and placed under its key once the key is known.
		const STypeInfo* element = Registry.Get(Array.Element);
		if (element == nullptr || element->Kind != EKind::Struct)
		{
			return false;
		}
		const ECollectionStyle elementStyle =
			HasAnyFlags(element->Flags, EFieldFlags::Flow) ? ECollectionStyle::Flow : ECollectionStyle::Block;
		Builder.BeginMap(0u, 0u, Style);
		for (uint64 i = 0u; i < count; ++i)
		{
			CDataTreeBuilder elementBuilder;
			FString key;
			CDataTree elementTree;
			elementBuilder.BeginMap(0u, 0u, elementStyle);
			if (!ReadFields(Array.Element, KeyField, &key, elementBuilder, Level + 1u) || !elementBuilder.End()
				|| !elementBuilder.Finish(elementTree) || !Builder.Key(key.View(), 0u, 0u)
				|| !Builder.Subtree(elementTree.GetRoot()))
			{
				return false;
			}
		}
		return Builder.End();   // two elements of one key fail here (the builder refuses a map's repeated key)
	}

	bool ReadCustom (const STypeInfo& Custom, CDataTreeBuilder& Builder)
	{
		const SCustomOps* ops = Custom.bBound && Custom.Desc != nullptr ? Custom.Desc->Custom : nullptr;
		const STypeDesc* desc = Custom.bBound ? Custom.Desc : nullptr;
		if (ops == nullptr || ops->ReadCooked == nullptr || ops->WriteTree == nullptr || desc == nullptr
			|| desc->Construct == nullptr || desc->Destruct == nullptr)
		{
			return false;
		}
		const size_t size = Custom.Size == 0u ? 1u : Custom.Size;
		const std::align_val_t alignment { Custom.Alignment == 0u ? 1u : Custom.Alignment };
		void* value = ::operator new(size, alignment);
		std::memset(value, 0, size);
		desc->Construct(value);
		const uint32 read = ops->ReadCooked(Bytes.subspan(Offset), value);
		bool bOk = read != 0u && read <= Bytes.size() - Offset;
		if (bOk)
		{
			Offset += read;
			bOk = ops->WriteTree(value, Builder);
		}
		desc->Destruct(value);
		::operator delete(value, alignment);
		return bOk;
	}

	/**
	 * A reference: the §4.4 map without a path hint (WriteAssetRefNode). Target: an asset reference's import (its SubId a
	 * sub-asset's native id), or, bRow, a row reference's table GUID with the RowId as SubId - written with the RowId as the
	 * `id` pin and as the row's key text (the key is not cooked; the pin alone gives the id back). An import with a zero
	 * GUID (the asset that holds the stream) is written as given, in the same shape, for a reader that knows that asset.
	 */
	static bool WriteImport (const assets::SAssetId& Target, bool bRow, CDataTreeBuilder& Builder)
	{
		const FString id = FString::Format("${:016x}", Target.SubId);
		if (Target.Guid.IsValid())
		{
			assets::SArchiveRef ref;
			ref.Id = Target;
			if (bRow)
			{
				ref.Row = id;
			}
			return WriteAssetRefNode(Builder, ref);
		}
		bool bOk = Builder.BeginMap(0u, 0u, ECollectionStyle::Flow);
		bOk =
			bOk && Builder.Key("$asset", 0u, 0u) && Builder.Scalar(Target.Guid.ToString(), EScalarStyle::Plain, 0u, 0u);
		if (bRow)
		{
			bOk = bOk && Builder.Key("row", 0u, 0u) && Builder.Scalar(id.View(), EScalarStyle::DoubleQuoted, 0u, 0u)
				&& Builder.Key("id", 0u, 0u) && Builder.Scalar(id.View(), EScalarStyle::Plain, 0u, 0u);
		}
		else if (Target.SubId != 0u)
		{
			bOk = bOk && Builder.Key("sub", 0u, 0u) && Builder.Scalar(id.View(), EScalarStyle::Plain, 0u, 0u);
		}
		return bOk && Builder.End();
	}

	bool TakeEnum (const STypeInfo& Enum, int64& Out) noexcept
	{
		uint64 bits = 0u;
		if (Enum.EnumUnderlyingSize == 0u || Enum.EnumUnderlyingSize > 8u || !Take(Enum.EnumUnderlyingSize, bits))
		{
			return false;
		}
		if (Enum.bEnumSigned && Enum.EnumUnderlyingSize < 8u)
		{
			const uint32 shift = 64u - 8u * Enum.EnumUnderlyingSize;
			Out = static_cast<int64>(bits << shift) >> shift;
			return true;
		}
		Out = static_cast<int64>(bits);
		return true;
	}

	bool Take (uint32 Count, uint64& Out) noexcept
	{
		if (!cooked::ReadInteger(Bytes, Offset, Count, Out))
		{
			return false;
		}
		Offset += Count;
		return true;
	}

	bool TakeString (FStringView& Out) noexcept
	{
		uint64 length = 0u;
		if (!Take(4u, length) || length > Bytes.size() - Offset)
		{
			return false;
		}
		Out = FStringView(reinterpret_cast<const char*>(Bytes.data() + Offset), static_cast<uint32>(length));
		if (!Out.IsValidUtf8())
		{
			return false;   // the cook writes a tree's text, which is UTF-8
		}
		Offset += static_cast<uint32>(length);
		return true;
	}

	const CTypeRegistry& Registry;
	std::span<const uint8> Bytes;
	std::span<const assets::SAssetId> Imports;
	cooked::EVariant Variant;
	uint32 Offset = 0u;
};
}


uint32 ReadCookedTree (
	TypeId Type,
	std::span<const uint8> Bytes,
	std::span<const assets::SAssetId> Imports,
	CDataTree& Out,
	cooked::EVariant Variant,
	const SWalkOptions& Options)
{
	Out = CDataTree();
	if (Bytes.size() > 0xFFFFFFFFull)
	{
		return 0u;   // offsets are 32-bit, as every cooked reader's
	}
	const CTypeRegistry& registry = Options.Registry != nullptr ? *Options.Registry : CTypeRegistry::Get();
	CCookedTreeReader reader(registry, Bytes, Imports, Variant);
	CDataTreeBuilder builder;
	if (!reader.ReadValue(Type, {}, false, builder, 0u) || !builder.Finish(Out))
	{
		Out = CDataTree();
		return 0u;
	}
	return reader.GetOffset();
}
}
