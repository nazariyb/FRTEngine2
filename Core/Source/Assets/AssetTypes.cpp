#include "Assets/AssetTypes.h"

#include <array>
#include <cstring>

#include "Hash/StableHash.h"
#include "Reflect/DocumentHeader.h"
#include "Reflect/TypeRegistry.h"


namespace frt::assets
{
/**
 * Fixed storage, never the TLSF pool (registration runs before the memory pool exists, like the type registry's): the
 * entries, a byte pool their names point into, and one array of former names.
 */
struct CAssetTypeRegistry::SStorage
{
	std::array<SAssetTypeEntry, MaxAssetTypes> Entries {};
	std::array<char, MaxNameBytes> NameBytes {};
	std::array<FStringView, MaxFormerNames> FormerNames {};
	uint32 Count = 0u;
	uint32 NameBytesUsed = 0u;
	uint32 FormerNamesUsed = 0u;
	char LastError[256] = {};
	uint32 LastErrorLength = 0u;

	// A copy of Text in NameBytes; nullopt when the pool is full.
	std::optional<FStringView> CopyName (FStringView Text) noexcept
	{
		if (Text.IsEmpty())
		{
			return FStringView();
		}
		if (MaxNameBytes - NameBytesUsed < Text.Len())
		{
			return std::nullopt;
		}
		char* target = NameBytes.data() + NameBytesUsed;
		std::memcpy(target, Text.GetData(), Text.Len());
		NameBytesUsed += Text.Len();
		return FStringView(target, Text.Len());
	}

	void SetError (FStringView Text) noexcept
	{
		LastErrorLength = (std::min)(Text.Len(), static_cast<uint32>(sizeof(LastError)));
		std::memcpy(LastError, Text.GetData(), LastErrorLength);
	}

	// The entry with a name or former name equal to Name under the portable fold (what Find matches); MaxAssetTypes when
	// none. Register refuses such a name unless it is the entry's own name, byte for byte (idempotent).
	[[nodiscard]] uint32 FindFoldedIndex (FStringView Name) const noexcept
	{
		const SStringEqualIgnoreCase equal;
		for (uint32 i = 0u; i < Count; ++i)
		{
			if (equal(Entries[i].Name, Name))
			{
				return i;
			}
			for (const FStringView former : Entries[i].FormerNames)
			{
				if (equal(former, Name))
				{
					return i;
				}
			}
		}
		return MaxAssetTypes;
	}

	// The entry with that name or former name, byte for byte; MaxAssetTypes when none.
	[[nodiscard]] uint32 FindExactIndex (FStringView Name) const noexcept
	{
		for (uint32 i = 0u; i < Count; ++i)
		{
			if (Entries[i].Name == Name)
			{
				return i;
			}
		}
		for (uint32 i = 0u; i < Count; ++i)
		{
			for (const FStringView former : Entries[i].FormerNames)
			{
				if (former == Name)
				{
					return i;
				}
			}
		}
		return MaxAssetTypes;
	}
};

CAssetTypeRegistry& CAssetTypeRegistry::Get ()
{
	static CAssetTypeRegistry registry;
	return registry;
}

CAssetTypeRegistry::CAssetTypeRegistry () noexcept
	: Storage(std::make_unique<SStorage>())
{}

CAssetTypeRegistry::~CAssetTypeRegistry () = default;

EAssetTypeIndex CAssetTypeRegistry::Register (const SAssetTypeInfo& Info)
{
	SStorage& s = *Storage;
	if (!reflect::IsHeaderName(Info.Name))
	{
		s.SetError(FString::Format("asset type '{}' refused: the name is not a type name ([A-Za-z_][A-Za-z0-9_.-]*)", Info.Name).View());
		return EAssetTypeIndex::Invalid;
	}
	if (const uint32 existing = s.FindExactIndex(Info.Name); existing != MaxAssetTypes)
	{
		if (s.Entries[existing].Name == Info.Name)
		{
			return s.Entries[existing].Index;   // idempotent: the first registration stands
		}
		s.SetError(FString::Format("asset type '{}' refused: it is a former name of {}", Info.Name, s.Entries[existing].Name).View());
		return EAssetTypeIndex::Invalid;
	}
	// Find matches under the portable fold, so a name another entry has in another case would make lookups ambiguous.
	if (const uint32 folded = s.FindFoldedIndex(Info.Name); folded != MaxAssetTypes)
	{
		s.SetError(FString::Format("asset type '{}' refused: {} already has that name in another case", Info.Name, s.Entries[folded].Name).View());
		return EAssetTypeIndex::Invalid;
	}
	const SStringEqualIgnoreCase equal;
	for (size_t i = 0u; i < Info.FormerNames.size(); ++i)
	{
		const FStringView former = Info.FormerNames[i];
		bool bRepeated = equal(former, Info.Name);
		for (size_t j = 0u; j < i && !bRepeated; ++j)
		{
			bRepeated = equal(former, Info.FormerNames[j]);
		}
		if (!reflect::IsHeaderName(former) || s.FindFoldedIndex(former) != MaxAssetTypes || bRepeated)
		{
			s.SetError(FString::Format("asset type '{}' refused: its former name '{}' is malformed or taken", Info.Name, former).View());
			return EAssetTypeIndex::Invalid;
		}
	}
	if (s.Count >= MaxAssetTypes || MaxFormerNames - s.FormerNamesUsed < Info.FormerNames.size())
	{
		s.SetError(FString::Format("asset type '{}' refused: the asset type table is full", Info.Name).View());
		return EAssetTypeIndex::Invalid;
	}

	const uint32 namesBefore = s.NameBytesUsed;
	SAssetTypeEntry entry;
	bool bCopied = true;
	const auto copy = [&] (FStringView Text, FStringView& Out)
	{
		const std::optional<FStringView> copied = s.CopyName(Text);
		bCopied = bCopied && copied.has_value();
		Out = copied.value_or(FStringView());
	};
	copy(Info.Name, entry.Name);
	copy(Info.Parent, entry.Parent);
	copy(Info.PrimaryAlias, entry.PrimaryAlias);
	copy(Info.DocumentType, entry.DocumentType);
	copy(Info.DocumentBuilder, entry.DocumentBuilder);
	FStringView* formers = s.FormerNames.data() + s.FormerNamesUsed;
	for (size_t i = 0u; i < Info.FormerNames.size(); ++i)
	{
		copy(Info.FormerNames[i], formers[i]);
	}
	if (!bCopied)
	{
		s.NameBytesUsed = namesBefore;
		s.SetError(FString::Format("asset type '{}' refused: the asset type name pool is full", Info.Name).View());
		return EAssetTypeIndex::Invalid;
	}
	entry.FormerNames = std::span<const FStringView>(formers, Info.FormerNames.size());
	s.FormerNamesUsed += static_cast<uint32>(Info.FormerNames.size());
	entry.ShortName = GetShortTypeName(entry.Name);
	entry.Role = Info.Role;
	entry.TypeVersion = Info.TypeVersion;
	entry.Runtime = Info.Runtime;
	entry.Reload = Info.Reload;
	entry.Index = static_cast<EAssetTypeIndex>(s.Count);
	s.Entries[s.Count++] = entry;
	return entry.Index;
}

uint32 CAssetTypeRegistry::GetCount () const noexcept
{
	return Storage->Count;
}

const SAssetTypeEntry& CAssetTypeRegistry::Get (EAssetTypeIndex Index) const noexcept
{
	const SStorage& s = *Storage;
	const uint32 index = static_cast<uint32>(Index);
	return index < s.Count ? s.Entries[index] : s.Entries[static_cast<uint32>(EAssetTypeIndex::Unknown)];
}

bool CAssetTypeRegistry::IsValid (EAssetTypeIndex Index) const noexcept
{
	return static_cast<uint32>(Index) < Storage->Count;
}

std::optional<EAssetTypeIndex> CAssetTypeRegistry::Find (FStringView Name) const noexcept
{
	const SStorage& s = *Storage;
	if (Name.IsEmpty())
	{
		return std::nullopt;
	}
	const SStringEqualIgnoreCase equal;
	for (uint32 i = 0u; i < s.Count; ++i)
	{
		if (equal(Name, s.Entries[i].Name))
		{
			return s.Entries[i].Index;
		}
	}
	for (uint32 i = 0u; i < s.Count; ++i)
	{
		for (const FStringView former : s.Entries[i].FormerNames)
		{
			if (equal(Name, former))
			{
				return s.Entries[i].Index;
			}
		}
	}
	std::optional<EAssetTypeIndex> found;
	for (uint32 i = 0u; i < s.Count; ++i)
	{
		if (equal(Name, s.Entries[i].ShortName))
		{
			if (found)
			{
				return std::nullopt;
			}
			found = s.Entries[i].Index;
		}
	}
	return found;
}

std::optional<EAssetTypeIndex> CAssetTypeRegistry::FindExact (FStringView Name) const noexcept
{
	const uint32 index = Storage->FindExactIndex(Name);
	return index != MaxAssetTypes ? std::optional<EAssetTypeIndex>(Storage->Entries[index].Index) : std::nullopt;
}

std::optional<EAssetTypeIndex> CAssetTypeRegistry::FindByDocumentType (reflect::TypeId Type) const noexcept
{
	const reflect::STypeInfo* info = reflect::CTypeRegistry::Get().Get(Type);
	// A Component type is never a document's $type (addendum [G1], TYPE001 "wrong role"): no asset type routes it.
	if (info == nullptr || info->Role == reflect::ETypeRole::Component)
	{
		return std::nullopt;
	}
	const SStorage& s = *Storage;
	for (uint32 i = 0u; i < s.Count; ++i)
	{
		const FStringView document = s.Entries[i].DocumentType;
		if (document.IsEmpty())
		{
			continue;
		}
		if (document == info->Name)
		{
			return s.Entries[i].Index;
		}
		for (const FStringView former : info->FormerTypeNames)
		{
			if (document == former)
			{
				return s.Entries[i].Index;
			}
		}
	}
	return std::nullopt;
}

FStringView CAssetTypeRegistry::GetLastErrorText () const noexcept
{
	return FStringView(Storage->LastError, Storage->LastErrorLength);
}


// ---------------- Reflected types as record types ----------------

namespace
{
const reflect::STypeInfo* GetRecordTypeInfo (reflect::TypeId Type) noexcept
{
	const reflect::STypeInfo* info = reflect::CTypeRegistry::Get().Get(Type);
	return info != nullptr && info->Kind == reflect::EKind::Struct && !info->bRefused && info->bFinalized ? info : nullptr;
}

void AppendBytes (std::vector<uint8>& Out, const void* Bytes, size_t Size)
{
	const uint8* bytes = static_cast<const uint8*>(Bytes);
	Out.insert(Out.end(), bytes, bytes + Size);
}

void AppendText (std::vector<uint8>& Out, FStringView Text)
{
	const uint32 length = Text.Len();
	AppendBytes(Out, &length, sizeof(length));
	AppendBytes(Out, Text.GetData(), Text.Len());
}
}

FStringView GetTypeName (reflect::TypeId Type) noexcept
{
	const reflect::STypeInfo* info = reflect::CTypeRegistry::Get().Get(Type);
	return info != nullptr ? info->Name : FStringView();
}

bool IsRecordType (reflect::TypeId Type) noexcept
{
	return GetRecordTypeInfo(Type) != nullptr;
}

bool IsBoundRecordType (reflect::TypeId Type) noexcept
{
	return IsRecordType(Type) && reflect::CTypeRegistry::Get().IsBound(Type);
}

std::span<const reflect::STagKeyInfo> GetTagKeys (reflect::TypeId Type) noexcept
{
	const reflect::STypeInfo* info = GetRecordTypeInfo(Type);
	return info != nullptr ? info->TagKeys : std::span<const reflect::STagKeyInfo>();
}

std::optional<uint32> FindTagKey (reflect::TypeId Type, FStringView KeyName) noexcept
{
	const SStringEqualIgnoreCase equal;
	const std::span<const reflect::STagKeyInfo> keys = GetTagKeys(Type);
	for (uint32 i = 0u; i < keys.size(); ++i)
	{
		if (equal(KeyName, keys[i].Name))
		{
			return i;
		}
	}
	return std::nullopt;
}

uint64 ComputeTagSchemaHash (reflect::TypeId Type) noexcept
{
	const reflect::STypeInfo* info = GetRecordTypeInfo(Type);
	if (info == nullptr)
	{
		return 0u;
	}
	const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
	std::vector<uint8> bytes;
	bytes.reserve(64u + info->TagKeys.size() * 48u);
	// v7 (M6 decision 9): no CodeStamp. A type with functions keeps each configuration's stamp beside the hash in its
	// type table instead (Registry/RegistryTables.h STypeStamps), so one checkout's configurations share one snapshot.
	AppendText(bytes, "frt.TagSchema.v7");
	const uint32 keyCount = static_cast<uint32>(info->TagKeys.size());
	AppendBytes(bytes, &keyCount, sizeof(keyCount));
	for (const reflect::STagKeyInfo& key : info->TagKeys)
	{
		AppendText(bytes, key.Name);
		AppendBytes(bytes, &key.Type, sizeof(key.Type));
		AppendBytes(bytes, &key.Flags, sizeof(key.Flags));
		AppendText(bytes, key.Unit);
		if (key.Type == ETagType::Enum)
		{
			const reflect::STypeInfo* enumInfo = types.Get(key.ValueType);
			const uint32 entryCount = enumInfo != nullptr ? static_cast<uint32>(enumInfo->EnumEntries.size()) : 0u;
			AppendBytes(bytes, &entryCount, sizeof(entryCount));
			for (uint32 e = 0u; e < entryCount; ++e)
			{
				AppendText(bytes, enumInfo->EnumEntries[e].Name);
				AppendBytes(bytes, &enumInfo->EnumEntries[e].Value, sizeof(int64));
			}
		}
	}
	// The defaults as DefaultsHash covers them, without its type names (a rename must not re-gather): the image, then the
	// version and upgrader versions of each type of the code closure, in closure order, and each struct's own default
	// image there (the gatherer tags what an element or an engaged optional leaves out from its type's default, which the
	// record's image holds nothing of while its container is empty).
	const uint32 imageBytes = static_cast<uint32>(info->DefaultImage.size());
	AppendBytes(bytes, &imageBytes, sizeof(imageBytes));
	AppendBytes(bytes, info->DefaultImage.data(), info->DefaultImage.size());
	const uint32 closure = static_cast<uint32>(info->CodeTypeClosure.size());
	AppendBytes(bytes, &closure, sizeof(closure));
	for (const reflect::TypeId member : info->CodeTypeClosure)
	{
		const reflect::STypeInfo* node = types.Get(member);
		const uint32 version = node != nullptr ? node->Version : 0u;
		const uint32 upgrades = node != nullptr ? static_cast<uint32>(node->UpgradeVersions.size()) : 0u;
		AppendBytes(bytes, &version, sizeof(version));
		AppendBytes(bytes, &upgrades, sizeof(upgrades));
		for (uint32 u = 0u; u < upgrades; ++u)
		{
			AppendBytes(bytes, &node->UpgradeVersions[u], sizeof(uint32));
		}
		if (node != nullptr && node->Kind == reflect::EKind::Struct)
		{
			const uint32 nodeImage = static_cast<uint32>(node->DefaultImage.size());
			AppendBytes(bytes, &nodeImage, sizeof(nodeImage));
			AppendBytes(bytes, node->DefaultImage.data(), node->DefaultImage.size());
		}
	}
	// v6: each closure struct's own default image (above), and what else
	// gathering reads from the closure's structs (field names and type shapes, former names, gather-relevant
	// flags, key fields, bundles and, with editor data, Range and AllowedTypes), as the schema record's GatherHash holds it.
	AppendBytes(bytes, info->Schema.GatherHash.Bytes, sizeof(info->Schema.GatherHash.Bytes));
	return hash::Xxh3_64(std::span<const uint8>(bytes));
}

reflect::TypeId GetReflectedTypeOf (EAssetTypeIndex AssetType) noexcept
{
	const CAssetTypeRegistry& registry = CAssetTypeRegistry::Get();
	if (!registry.IsValid(AssetType))
	{
		return reflect::InvalidTypeId;
	}
	const reflect::STypeLookup found = reflect::CTypeRegistry::Get().Find(registry.Get(AssetType).Name);
	return found.bThroughRedirect || !IsRecordType(found.Type) ? reflect::InvalidTypeId : found.Type;
}

EAssetTypeIndex GetDefaultAssetType (reflect::TypeId Type) noexcept
{
	const reflect::STypeInfo* info = GetRecordTypeInfo(Type);
	if (info == nullptr || info->Role == reflect::ETypeRole::Component)
	{
		return EAssetTypeIndex::Unknown;   // a component is no asset ([G1])
	}
	const CAssetTypeRegistry& registry = CAssetTypeRegistry::Get();
	if (const std::optional<EAssetTypeIndex> document = registry.FindByDocumentType(Type))
	{
		return *document;
	}
	if (const std::optional<EAssetTypeIndex> named = registry.FindExact(info->Name))
	{
		return *named;
	}
	return info->Role == reflect::ETypeRole::DataAsset ? EAssetTypeIndex::DataAsset : EAssetTypeIndex::Unknown;
}

FStringView GetShortTypeName (FStringView Name) noexcept
{
	const uint32 dot = Name.FindLast('.');
	return dot == FStringView::NotFound ? Name : Name.RightChop(dot + 1u);
}
}
