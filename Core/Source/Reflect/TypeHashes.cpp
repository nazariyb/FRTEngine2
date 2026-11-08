#include "Reflect/TypeRegistry.h"

#include <cstring>


/**
 * The schema record's hashes (design §6.3.1; declared in Reflect/TypeRegistry.h). Their bytes are a file format: a
 * snapshot's type tables, the DDC key's Schema record and the cooked chunk header carry them, and
 * Core-Test/Reflect/TypeHashTest.cpp freezes them in a golden test. A change of the encoding below is a format change:
 * bump the context string's version.
 *
 * Encoding, fed to BLAKE3 in derive-key mode: u8 and u32/i64 little endian, strings as u32 length + UTF-8 bytes.
 *   type    'T', name, u8 kind, u32 version, [layout: u32 size, u32 alignment], then per kind:
 *           struct    u8 has-base, [base's type], u32 field count, per field: name, u8 EditorOnly (dev, 0 in the cook
 *                     variant, which leaves EditorOnly fields out), key field name (dev variant only; an empty string in
 *                     the cook and layout walks), [layout: u32 offset, u32 size], then the field's type ('O' for an
 *                     FRT_TRANSIENT member, which only the layout walk counts);
 *           enum      u8 underlying size, u8 signed, u32 entry count, per entry: name, i64 value;
 *           container its element's type;
 *           reference its target's name;
 *           custom    nothing more (the name says the format).
 *   a type met again below itself: 'R' and its name.
 *
 * Only the dev SchemaHash may read editor data (meta::Keyed's key field lives in SFieldMeta, which a build without
 * FRT_WITH_EDITOR_DATA does not have): its consumers (snapshot type tables, DDC keys) are editor builds. The cook
 * SchemaHash, LayoutHash and DefaultsHash are compared between the cooking editor and a Release runtime (§6.6, LOAD005),
 * so they hash nothing a build configuration decides.
 */
namespace frt::reflect::hashes
{
namespace
{
constexpr uint32 MaxDepth = 64u;

class CHashWriter
{
public:
	explicit CHashWriter (FStringView Context) noexcept
		: Hasher(hash::CContentHasher::ForDeriveKey(Context))
	{}

	void U8 (uint8 Value) noexcept { Hasher.Update(std::span<const uint8>(&Value, 1u)); }

	void U32 (uint32 Value) noexcept
	{
		uint8 bytes[4];
		for (uint32 i = 0u; i < 4u; ++i)
		{
			bytes[i] = static_cast<uint8>(Value >> (8u * i));
		}
		Hasher.Update(std::span<const uint8>(bytes, 4u));
	}

	void I64 (int64 Value) noexcept
	{
		uint8 bytes[8];
		const uint64 bits = static_cast<uint64>(Value);
		for (uint32 i = 0u; i < 8u; ++i)
		{
			bytes[i] = static_cast<uint8>(bits >> (8u * i));
		}
		Hasher.Update(std::span<const uint8>(bytes, 8u));
	}

	void Str (FStringView Text) noexcept
	{
		U32(Text.Len());
		Hasher.Update(Text);
	}

	void Bytes (std::span<const uint8> Data) noexcept { Hasher.Update(Data); }

	[[nodiscard]] hash::SContentHash Finalize () const noexcept { return Hasher.Finalize(); }

private:
	hash::CContentHasher Hasher;
};

struct SSchemaWalk
{
	const CTypeRegistry& Registry;
	CHashWriter& Writer;
	bool bCook = false;
	bool bLayout = false;
	TypeId Stack[MaxDepth] = {};
	uint32 Depth = 0u;

	void Type (TypeId Id)
	{
		const STypeInfo* info = Registry.Get(Id);
		if (info == nullptr)
		{
			Writer.U8('?');
			return;
		}
		for (uint32 i = 0u; i < Depth; ++i)
		{
			if (Stack[i] == Id)
			{
				Writer.U8('R');
				Writer.Str(info->Name);
				return;
			}
		}
		if (Depth >= MaxDepth)
		{
			Writer.U8('R');
			Writer.Str(info->Name);
			return;
		}
		Stack[Depth++] = Id;
		Writer.U8('T');
		Writer.Str(info->Name);
		Writer.U8(static_cast<uint8>(info->Kind));
		Writer.U32(info->Version);
		if (bLayout)
		{
			Writer.U32(info->Size);
			Writer.U32(info->Alignment);
		}
		switch (info->Kind)
		{
		case EKind::Struct:
		{
			Writer.U8(info->Base != InvalidTypeId ? 1u : 0u);
			if (info->Base != InvalidTypeId)
			{
				Type(info->Base);
			}
			uint32 count = 0u;
			for (const SFieldInfo& field : info->Fields)
			{
				count += Includes(field) ? 1u : 0u;
			}
			Writer.U32(count);
			for (const SFieldInfo& field : info->Fields)
			{
				if (!Includes(field))
				{
					continue;
				}
				Writer.Str(field.Name);
				Writer.U8(!bCook && HasAnyFlags(field.Flags, EFieldFlags::EditorOnly) ? 1u : 0u);
				Writer.Str(bCook || bLayout ? FStringView() : field.KeyField);
				if (bLayout)
				{
					Writer.U32(field.Offset);
					Writer.U32(field.Size);
				}
				if (HasAnyFlags(field.Flags, EFieldFlags::Transient))
				{
					Writer.U8('O');
				}
				else
				{
					Type(field.Type);
				}
			}
			break;
		}
		case EKind::Enum: case EKind::Flags:
			Writer.U8(info->EnumUnderlyingSize);
			Writer.U8(info->bEnumSigned ? 1u : 0u);
			Writer.U32(static_cast<uint32>(info->EnumEntries.size()));
			for (const SEnumEntryInfo& entry : info->EnumEntries)
			{
				Writer.Str(entry.Name);
				Writer.I64(entry.Value);
			}
			break;
		case EKind::Array: case EKind::StringMap: case EKind::Optional:
			Type(info->Element);
			break;
		case EKind::AssetRef: case EKind::SoftAssetRef: case EKind::RowRef: case EKind::SoftRowRef:
		{
			const STypeInfo* target = Registry.Get(info->Target);
			Writer.Str(target != nullptr ? target->Name : FStringView());
			break;
		}
		default:
			break;
		}
		--Depth;
	}

	[[nodiscard]] bool Includes (const SFieldInfo& Field) const noexcept
	{
		if (HasAnyFlags(Field.Flags, EFieldFlags::Transient))
		{
			return bLayout;
		}
		return !(bCook && HasAnyFlags(Field.Flags, EFieldFlags::EditorOnly));
	}
};
}

hash::SContentHash ComputeSchemaHash (const CTypeRegistry& Registry, TypeId Type, bool bCook)
{
	CHashWriter writer(bCook ? FStringView("FRT reflect schema cook v1") : FStringView("FRT reflect schema dev v1"));
	SSchemaWalk walk { Registry, writer, bCook, false };
	walk.Type(Type);
	return writer.Finalize();
}

hash::SContentHash ComputeLayoutHash (const CTypeRegistry& Registry, TypeId Type)
{
	CHashWriter writer("FRT reflect layout v1");
	SSchemaWalk walk { Registry, writer, false, true };
	walk.Type(Type);
	return writer.Finalize();
}

hash::SContentHash ComputeDefaultsHash (const CTypeRegistry& Registry, TypeId Type)
{
	CHashWriter writer("FRT reflect defaults v1");
	const STypeInfo* info = Registry.Get(Type);
	if (info == nullptr)
	{
		return writer.Finalize();
	}
	writer.Str(info->Name);
	writer.U32(static_cast<uint32>(info->DefaultImage.size()));
	writer.Bytes(info->DefaultImage);
	// The defaults are those of a version and of the upgraders that bring older documents to it, closed over the
	// types whose code a payload runs.
	writer.U32(static_cast<uint32>(info->CodeTypeClosure.size()));
	for (const TypeId member : info->CodeTypeClosure)
	{
		const STypeInfo* node = Registry.Get(member);
		if (node == nullptr)
		{
			continue;
		}
		writer.Str(node->Name);
		writer.U32(node->Version);
		writer.U32(static_cast<uint32>(node->UpgradeVersions.size()));
		for (const uint32 version : node->UpgradeVersions)
		{
			writer.U32(version);
		}
	}
	return writer.Finalize();
}
}
