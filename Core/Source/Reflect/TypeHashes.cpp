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
 *                     variant, which leaves EditorOnly fields out), key field name (meta::Keyed; empty for any other
 *                     field), [layout: u32 offset, u32 size], then the field's type ('O' for an FRT_TRANSIENT member,
 *                     which only the layout walk counts);
 *           enum      u8 underlying size, u8 signed, u32 entry count, per entry: name, i64 value;
 *           container its element's type;
 *           reference its target's name;
 *           custom    nothing more (the name says the format).
 *   a type met again below itself: 'R' and its name.
 *
 * The cook SchemaHash, LayoutHash and DefaultsHash are compared between the cooking editor and a Release runtime (§6.6,
 * LOAD005), so they hash nothing a build configuration decides: the key field is SFieldDesc data in every configuration,
 * and no walk reads SFieldMeta. GatherHash ("FRT reflect gather v3") is the exception by design: it covers what
 * gathering reads, editor-data rules included (through STypeInfo::EditorRulesHash), and ends with a byte saying whether
 * the build has editor data; it is compared only within one build and through the registry's TagSchemaHash.
 *   gather  ("FRT reflect gather v3") u32 closure size, per member: u8 0 (no struct) or u8 1, u32 serialized field
 *           count, per field that is no FRT_TRANSIENT member: u32 gather flags, name, the shape of the field's type,
 *           bundle, key field, u32 former-name count, the names;
 *           then the member's EditorRulesHash (8 bytes, little endian); finally u8 editor data.
 *   shape   u8 kind (0xFF for an unknown type), then per kind: container its element's shape; enum and flags u32 entry
 *           count, per entry name, i64 value, u32 former-name count, the names (v3: the names gathering accepts, M6
 *           decision 8); reference its target's first former type name, else its name (empty
 *           when none), so a renamed target with its old name listed hashes the same; custom its name; any other kind
 *           nothing (a struct's fields are the closure's).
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
					Writer.Str(field.KeyField);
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
			case EKind::Enum:
			case EKind::Flags:
				Writer.U8(info->EnumUnderlyingSize);
				Writer.U8(info->bEnumSigned ? 1u : 0u);
				Writer.U32(static_cast<uint32>(info->EnumEntries.size()));
				for (const SEnumEntryInfo& entry : info->EnumEntries)
				{
					Writer.Str(entry.Name);
					Writer.I64(entry.Value);
				}
				break;
			case EKind::Array:
			case EKind::StringMap:
			case EKind::Optional: Type(info->Element); break;
			case EKind::AssetRef:
			case EKind::SoftAssetRef:
			case EKind::RowRef:
			case EKind::SoftRowRef:
			{
				const STypeInfo* target = Registry.Get(info->Target);
				Writer.Str(target != nullptr ? target->Name : FStringView());
				break;
			}
			default: break;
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


namespace
{
// What gathering reads of a field's type beyond the closure's structs (see "shape" above): the element kinds a value
// must parse as, the enum entries DATA004 checks a name against, the reference target REF003 checks.
void WriteGatherShape (CHashWriter& Writer, const CTypeRegistry& Registry, TypeId Type, uint32 Depth = 0u)
{
	const STypeInfo* type = Registry.Get(Type);
	if (type == nullptr || Depth > MaxDepth)
	{
		Writer.U8(0xFFu);
		return;
	}
	Writer.U8(static_cast<uint8>(type->Kind));
	switch (type->Kind)
	{
		case EKind::Array:
		case EKind::StringMap:
		case EKind::Optional: WriteGatherShape(Writer, Registry, type->Element, Depth + 1u); break;
		case EKind::Enum:
		case EKind::Flags:
			// The names gathering accepts for each entry (DATA004 otherwise): its name and its former names (v3, M6 decision 8).
			Writer.U32(static_cast<uint32>(type->EnumEntries.size()));
			for (const SEnumEntryInfo& entry : type->EnumEntries)
			{
				Writer.Str(entry.Name);
				Writer.I64(entry.Value);
				Writer.U32(static_cast<uint32>(entry.FormerNames.size()));
				for (const FStringView former : entry.FormerNames)
				{
					Writer.Str(former);
				}
			}
			break;
		case EKind::AssetRef:
		case EKind::SoftAssetRef:
		case EKind::RowRef:
		case EKind::SoftRowRef:
		{
			// The target's identity, not just its name: its first former type name when it has one. Renaming the target
			// through FormerTypeNames (Weapon -> Blaster, FormerTypeNames Weapon) keeps it, as the edges' expected type,
			// stored by name, still resolves through the redirect; pointing the field at another type changes it.
			const STypeInfo* target = Registry.Get(type->Target);
			Writer.Str(
				target == nullptr
					? FStringView()
					: (target->FormerTypeNames.empty() ? target->Name : target->FormerTypeNames.front()));
			break;
		}
		case EKind::Custom: Writer.Str(type->Name); break;
		default: break;
	}
}
}


hash::SContentHash ComputeGatherHash (const CTypeRegistry& Registry, TypeId Type)
{
	CHashWriter writer("FRT reflect gather v3");
	const STypeInfo* info = Registry.Get(Type);
	if (info == nullptr)
	{
		return writer.Finalize();
	}
	// RuntimeIndex for a module reload, which finds a type changed by its record alone: gathering does not read it, but a cooked
	// table lists the field's values, and no other hash of the record says which fields those are.
	constexpr EFieldFlags GatherFlags = EFieldFlags::EditorOnly | EFieldFlags::Searchable | EFieldFlags::NotSearchable
		| EFieldFlags::Required | EFieldFlags::Unique | EFieldFlags::Instanceable | EFieldFlags::NoCook
		| EFieldFlags::TagAsName | EFieldFlags::RuntimeIndex;
	writer.U32(static_cast<uint32>(info->CodeTypeClosure.size()));
	for (const TypeId member : info->CodeTypeClosure)
	{
		const STypeInfo* node = Registry.Get(member);
		if (node == nullptr || node->Kind != EKind::Struct)
		{
			writer.U8(0u);
			continue;
		}
		writer.U8(1u);
		// An FRT_TRANSIENT member is never serialized and gathering never reads it: runtime-only state added or moved
		// (a LayoutHash change) gathers nothing again.
		uint32 serialized = 0u;
		for (const SFieldInfo& field : node->Fields)
		{
			serialized += HasAnyFlags(field.Flags, EFieldFlags::Transient) ? 0u : 1u;
		}
		writer.U32(serialized);
		for (const SFieldInfo& field : node->Fields)
		{
			if (HasAnyFlags(field.Flags, EFieldFlags::Transient))
			{
				continue;
			}
			writer.U32(static_cast<uint32>(field.Flags & GatherFlags));
			writer.Str(field.Name);
			WriteGatherShape(writer, Registry, field.Type);
			writer.Str(field.Bundle);
			writer.Str(field.KeyField);
			writer.U32(static_cast<uint32>(field.FormerNames.size()));
			for (const FStringView former : field.FormerNames)
			{
				writer.Str(former);
			}
		}
		for (uint32 i = 0u; i < 8u; ++i)
		{
			writer.U8(static_cast<uint8>(node->EditorRulesHash >> (8u * i)));
		}
	}
	writer.U8(FRT_WITH_EDITOR_DATA ? 1u : 0u);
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
