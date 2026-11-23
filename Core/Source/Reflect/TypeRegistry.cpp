#include "Reflect/TypeRegistry.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <new>
#include <utility>
#include <vector>

#include "Asserts.h"
#include "Hash/StableHash.h"
#include "Log/Log.h"
#include "Reflect/Builtins.h"
#include "Reflect/CookedWriter.h"
#include "Reflect/TreeWalkers.h"


namespace frt::reflect
{
namespace
{
constexpr FStringLiteral LogCategory = "reflect";
constexpr FStringLiteral CoreModuleName = "Core";
constexpr uint32 MaxRegisterDepth = 32u;
constexpr uint32 MaxPathDepth = 16u;
constexpr uint32 MaxPathText = 1024u;
constexpr uint32 MaxDefaultText = 1024u;
constexpr uint32 InvalidIndex = ~0u;

// A block of pool slots a type owns: taken once, reused by every later registration and finalize of the type while it is
// large enough, so module reloads and test scopes do not use the fixed pools up.
template <typename T>
struct TSlots
{
	T* Data = nullptr;
	uint32 Capacity = 0u;
};

// What the registry keeps per type beyond the public STypeInfo. Every array STypeInfo shows lives in one of the type's
// own slot blocks. A rebind or re-derive overwrites a block in place: both run on the main thread inside the module
// barrier (§6.7), when no reader holds the old contents.
struct SEntry
{
	uint32 Module = InvalidIndex;
	uint64 Fingerprint = 0u;
	void* DefaultInstance = nullptr;
	TSlots<SFieldInfo> FieldSlots;
	TSlots<FStringView> FormerTypeNameSlots;
	TSlots<FStringView> FieldFormerNameSlots;   // every field's former names, one block
	TSlots<uint32> VersionSlots;
	TSlots<SComputedTagInfo> ComputedTagSlots;
	TSlots<SEnumEntryInfo> EnumEntrySlots;
	TSlots<FStringView> EnumFormerNameSlots;    // every enum entry's former names, one block
	TSlots<STagKeyInfo> TagKeySlots;
	TSlots<SReferenceInfo> ReferenceSlots;
	TSlots<uint16> PathSlots;                   // every tag key's and reference's field path, one block
	TSlots<TypeId> ClosureSlots;
	TSlots<uint8> DefaultImageSlots;
	std::unique_ptr<CDataTree> DefaultsTree;    // GetDefaultsTree: CRT memory, replaced when the type is finalized again
	// Set by a registration that un-renamed (took back the TypeId of a released type renamed from this name): that
	// released type's name. The next Finalize gives the TypeId back if that name registered too (RestoreExactNames).
	FStringView UnrenamedFrom;
	bool bDirty = false;
};

struct SModule
{
	FStringView Name;
	platform::SModuleImage Image;
	platform::SCodeStamp CodeStamp;
	bool bCore = false;
	bool bInUse = false;
};

// A fixed array handed out front to back; never shrinks, never moves.
template <typename T>
struct TPool
{
	std::unique_ptr<T[]> Items;
	uint32 Count = 0u;
	uint32 Capacity = 0u;

	void Init (uint32 InCapacity) noexcept
	{
		Items.reset(new (std::nothrow) T[InCapacity == 0u ? 1u : InCapacity]());
		Capacity = Items != nullptr ? InCapacity : 0u;
	}

	[[nodiscard]] T* Allocate (uint32 N) noexcept
	{
		if (N > Capacity - Count)
		{
			return nullptr;
		}
		T* first = &Items[Count];
		Count += N;
		return first;
	}

	// N slots for a type: its own block when that holds N, else a new block that becomes its own. Null when the pool is
	// full (and possibly when N is 0: callers test N first).
	[[nodiscard]] T* Take (TSlots<T>& Slots, uint32 N) noexcept
	{
		if (N <= Slots.Capacity)
		{
			return Slots.Data;
		}
		T* fresh = Allocate(N);
		if (fresh != nullptr)
		{
			Slots = TSlots<T> { fresh, N };
		}
		return fresh;
	}
};

[[nodiscard]] bool IsAsciiLetter (char C) noexcept
{
	return (C >= 'A' && C <= 'Z') || (C >= 'a' && C <= 'z');
}

[[nodiscard]] bool IsAsciiDigit (char C) noexcept
{
	return C >= '0' && C <= '9';
}

// [A-Za-z_][A-Za-z0-9_.-]{0,94}: a type's stable name (§3.6's key grammar, at the registry's name length).
[[nodiscard]] bool IsValidTypeName (FStringView Name) noexcept
{
	if (Name.IsEmpty() || Name.Len() > CTypeRegistry::MaxNameLength || !(IsAsciiLetter(Name[0]) || Name[0] == '_'))
	{
		return false;
	}
	for (uint32 i = 1u; i < Name.Len(); ++i)
	{
		const char c = Name[i];
		if (!(IsAsciiLetter(c) || IsAsciiDigit(c) || c == '_' || c == '.' || c == '-'))
		{
			return false;
		}
	}
	return true;
}

// [A-Za-z_][A-Za-z0-9_]{0,94}: a field's serialized name, a computed tag's key ('.' separates path segments).
[[nodiscard]] bool IsValidFieldName (FStringView Name) noexcept
{
	if (Name.IsEmpty() || Name.Len() > CTypeRegistry::MaxNameLength || !(IsAsciiLetter(Name[0]) || Name[0] == '_'))
	{
		return false;
	}
	for (uint32 i = 1u; i < Name.Len(); ++i)
	{
		const char c = Name[i];
		if (!(IsAsciiLetter(c) || IsAsciiDigit(c) || c == '_'))
		{
			return false;
		}
	}
	return true;
}

[[nodiscard]] bool IsScalarKind (EKind Kind) noexcept
{
	return Kind >= EKind::Bool && Kind <= EKind::String;
}

// The kinds the gameplay addendum reserves in v8 ([G2], [G3]): declared so they are module ABI, refused at registration
// until the gameplay milestone gives them their text, cooked and tag forms.
[[nodiscard]] bool IsReservedKind (EKind Kind) noexcept
{
	return Kind == EKind::EntityRef || Kind == EKind::GameplayTag || Kind == EKind::GameplayTagContainer;
}

// The kinds M5 registers: not the reserved ones, nor a value outside EKind (a newer module's).
[[nodiscard]] bool IsSupportedKind (EKind Kind) noexcept
{
	switch (Kind)
	{
	case EKind::Bool: case EKind::Int8: case EKind::Int16: case EKind::Int32: case EKind::Int64:
	case EKind::UInt8: case EKind::UInt16: case EKind::UInt32: case EKind::UInt64: case EKind::Float: case EKind::Double:
	case EKind::String: case EKind::Enum: case EKind::Flags: case EKind::Struct: case EKind::Array: case EKind::StringMap:
	case EKind::Optional: case EKind::AssetRef: case EKind::SoftAssetRef: case EKind::RowRef: case EKind::SoftRowRef:
	case EKind::Custom:
		return true;
	default:
		return false;
	}
}

// "Prefix<Inner>" into Buffer (2 * (MaxNameLength + 1) bytes); a longer result is cut and then refused by its length.
[[nodiscard]] FStringView ComposeName (char* Buffer, FStringView Prefix, FStringView Inner) noexcept
{
	constexpr uint32 capacity = 2u * (CTypeRegistry::MaxNameLength + 1u);
	uint32 length = 0u;
	const auto append = [&] (FStringView Text)
	{
		const uint32 count = Text.Len() < capacity - length ? Text.Len() : capacity - length;
		std::memcpy(Buffer + length, Text.GetData(), count);
		length += count;
	};
	append(Prefix);
	append("<");
	append(Inner);
	append(">");
	return FStringView(Buffer, length);
}

[[nodiscard]] FStringView GetContainerPrefix (EKind Kind) noexcept
{
	switch (Kind)
	{
	case EKind::Array: return "Array";
	case EKind::StringMap: return "StringMap";
	case EKind::Optional: return "Optional";
	case EKind::AssetRef: return "AssetRef";
	case EKind::SoftAssetRef: return "SoftAssetRef";
	case EKind::RowRef: return "RowRef";
	default: return "SoftRowRef";
	}
}

// Every role but Plain checks exhaustiveness by default (§6.3.2): DataAsset, TableRow, ImporterSettings, Component (the
// gameplay addendum's [G1] default), and any role a later version adds.
[[nodiscard]] bool IsExhaustiveByDefault (ETypeRole Role) noexcept
{
	return Role != ETypeRole::Plain;
}

// Data and row fields are searchable unless NotSearchable; every other role's (Plain, ImporterSettings, Component per
// [G1]) are opt-in with Searchable (§5.2).
[[nodiscard]] bool IsSearchableByDefault (ETypeRole Role) noexcept
{
	return Role == ETypeRole::DataAsset || Role == ETypeRole::TableRow;
}

[[nodiscard]] uint64 MixHash (uint64 Hash, FStringView Text) noexcept
{
	return hash::HashBytes(Text.GetData(), Text.Len(), Hash);
}

[[nodiscard]] uint64 MixHash (uint64 Hash, uint64 Value) noexcept
{
	return hash::HashBytes(&Value, sizeof(Value), Hash);
}

// A cheap fingerprint of what a descriptor says (names and kinds, shallowly): two registrants of one name must agree.
[[nodiscard]] uint64 ComputeFingerprint (const STypeDesc& Desc) noexcept
{
	uint64 h = MixHash(0x46525452454631ull, Desc.Name);
	h = MixHash(h, static_cast<uint64>(Desc.Kind) | (static_cast<uint64>(Desc.Version) << 8u));
	h = MixHash(h, Desc.TargetTypeName);
	h = MixHash(h, Desc.BaseName);
	h = MixHash(h, static_cast<uint64>(Desc.Fields.size()));
	for (const SFieldDesc& field : Desc.Fields)
	{
		h = MixHash(h, field.Name);
		h = MixHash(h, static_cast<uint64>(field.Flags));
		if (field.Type != nullptr)
		{
			h = MixHash(h, field.Type->Name);
			h = MixHash(h, static_cast<uint64>(field.Type->Kind));
		}
	}
	if (Desc.Enum != nullptr)
	{
		for (const SEnumEntry& entry : Desc.Enum->Entries)
		{
			h = MixHash(h, entry.Name);
			h = MixHash(h, static_cast<uint64>(entry.Value));
			h = MixHash(h, static_cast<uint64>(entry.FormerNames.size()));
			for (const FStringLiteral& former : entry.FormerNames)
			{
				h = MixHash(h, former);
			}
		}
	}
	if (Desc.Element != nullptr)
	{
		h = MixHash(h, Desc.Element->Name);
		h = MixHash(h, static_cast<uint64>(Desc.Element->Kind));
	}
	return h;
}
}


struct CTypeRegistry::SStorage
{
	SLimits Limits;

	std::unique_ptr<STypeInfo[]> Types;
	std::unique_ptr<SEntry[]> Entries;
	uint32 TypeCount = 0u;

	TPool<SFieldInfo> Fields;
	TPool<FStringView> NameLists;
	TPool<uint32> Versions;
	TPool<SComputedTagInfo> ComputedTags;
	TPool<SEnumEntryInfo> EnumEntries;
	TPool<STagKeyInfo> TagKeys;
	TPool<SReferenceInfo> References;
	TPool<uint16> Paths;
	TPool<TypeId> Closures;
	TPool<uint8> DefaultBytes;
	TPool<SModule> Modules;

	// NAMES: interned strings, each stored as a uint16 length, the bytes and a NUL; InternSlots holds offset + 1 of each.
	TPool<char> NameBytes;
	std::unique_ptr<uint32[]> InternSlots;
	uint32 InternMask = 0u;
	uint32 InternCount = 0u;

	// Exact name -> TypeId, open addressing (InvalidTypeId: empty).
	std::unique_ptr<TypeId[]> NameIndex;
	uint32 NameIndexMask = 0u;

	char LastError[512] = {};
	uint32 ErrorCount = 0u;

	explicit SStorage (const SLimits& InLimits) noexcept
		: Limits(InLimits)
	{
		Types.reset(new (std::nothrow) STypeInfo[Limits.MaxTypes == 0u ? 1u : Limits.MaxTypes]());
		Entries.reset(new (std::nothrow) SEntry[Limits.MaxTypes == 0u ? 1u : Limits.MaxTypes]());
		Fields.Init(Limits.MaxFields);
		NameLists.Init(Limits.MaxNameListEntries);
		Versions.Init(Limits.MaxNameListEntries);
		ComputedTags.Init(Limits.MaxNameListEntries);
		EnumEntries.Init(Limits.MaxEnumEntries);
		TagKeys.Init(Limits.MaxTagKeys);
		References.Init(Limits.MaxReferences);
		Paths.Init(Limits.MaxPathEntries);
		Closures.Init(Limits.MaxClosureEntries);
		DefaultBytes.Init(Limits.MaxDefaultImageBytes);
		Modules.Init(Limits.MaxModules);
		NameBytes.Init(Limits.MaxNameBytes);

		uint32 internCapacity = 1024u;
		while (internCapacity < Limits.MaxNameBytes / 8u)
		{
			internCapacity <<= 1u;
		}
		InternSlots.reset(new (std::nothrow) uint32[internCapacity]());
		InternMask = InternSlots != nullptr ? internCapacity - 1u : 0u;

		uint32 indexCapacity = 64u;
		while (indexCapacity < 2u * Limits.MaxTypes)
		{
			indexCapacity <<= 1u;
		}
		NameIndex.reset(new (std::nothrow) TypeId[indexCapacity]);
		if (NameIndex != nullptr)
		{
			std::fill_n(NameIndex.get(), indexCapacity, InvalidTypeId);
			NameIndexMask = indexCapacity - 1u;
		}
	}

	[[nodiscard]] bool IsUsable () const noexcept
	{
		return Types != nullptr && Entries != nullptr && InternSlots != nullptr && NameIndex != nullptr;
	}

	// ---- errors ----

	template <typename... TArgs>
	void Fail (std::format_string<TArgs...> Format, TArgs&&... Args)
	{
		const FString message = FString::Format(Format, std::forward<TArgs>(Args)...);
		message.View().CopyTo(LastError, static_cast<uint32>(sizeof(LastError)));
		++ErrorCount;
		log::Write(LogCategory, log::ELevel::Error, message.View());
	}

	// ---- NAMES ----

	[[nodiscard]] FStringView ViewAt (uint32 Offset) const noexcept
	{
		uint16 length = 0u;
		std::memcpy(&length, &NameBytes.Items[Offset], sizeof(length));
		return FStringView(&NameBytes.Items[Offset + sizeof(uint16)], length);
	}

	// The registry's copy of Text: equal texts share one copy. Empty (and an error) when NAMES is full.
	[[nodiscard]] FStringView Intern (FStringView Text, bool* bOutFull = nullptr)
	{
		if (Text.IsEmpty())
		{
			return FStringView();
		}
		if (Text.Len() > 0xFFFFu || InternCount + 1u > (InternMask + 1u) / 2u)
		{
			if (bOutFull != nullptr)
			{
				*bOutFull = true;
			}
			return FStringView();
		}
		uint32 slot = static_cast<uint32>(Text.GetHash()) & InternMask;
		while (InternSlots[slot] != 0u)
		{
			const FStringView existing = ViewAt(InternSlots[slot] - 1u);
			if (existing == Text)
			{
				return existing;
			}
			slot = (slot + 1u) & InternMask;
		}
		const uint32 bytes = static_cast<uint32>(sizeof(uint16)) + Text.Len() + 1u;
		char* storage = NameBytes.Allocate(bytes);
		if (storage == nullptr)
		{
			if (bOutFull != nullptr)
			{
				*bOutFull = true;
			}
			return FStringView();
		}
		const uint16 length = static_cast<uint16>(Text.Len());
		std::memcpy(storage, &length, sizeof(length));
		std::memcpy(storage + sizeof(uint16), Text.GetData(), Text.Len());
		storage[sizeof(uint16) + Text.Len()] = '\0';
		const uint32 offset = static_cast<uint32>(storage - NameBytes.Items.get());
		InternSlots[slot] = offset + 1u;
		++InternCount;
		return ViewAt(offset);
	}

	// ---- the exact-name index ----

	[[nodiscard]] TypeId LookupExact (FStringView Name) const noexcept
	{
		uint32 slot = static_cast<uint32>(Name.GetHash()) & NameIndexMask;
		while (NameIndex[slot] != InvalidTypeId)
		{
			if (Types[NameIndex[slot]].Name == Name)
			{
				return NameIndex[slot];
			}
			slot = (slot + 1u) & NameIndexMask;
		}
		return InvalidTypeId;
	}

	void InsertName (FStringView Name, TypeId Id) noexcept
	{
		uint32 slot = static_cast<uint32>(Name.GetHash()) & NameIndexMask;
		while (NameIndex[slot] != InvalidTypeId)
		{
			slot = (slot + 1u) & NameIndexMask;
		}
		NameIndex[slot] = Id;
	}

	// After a rename (a rebind through FormerTypeNames): the old name no longer finds the entry exactly.
	void RebuildNameIndex () noexcept
	{
		std::fill_n(NameIndex.get(), NameIndexMask + 1u, InvalidTypeId);
		for (uint32 i = 0u; i < TypeCount; ++i)
		{
			if (!Types[i].Name.IsEmpty())
			{
				InsertName(Types[i].Name, static_cast<TypeId>(i));
			}
		}
	}

	// ---- lists ----

	// Names interned into Slots (room for all of them), Out viewing them. False when NAMES is full.
	[[nodiscard]] bool CopyNames (std::span<const FStringLiteral> Names, FStringView* Slots, std::span<const FStringView>& Out)
	{
		Out = {};
		if (Names.empty())
		{
			return true;
		}
		FStringView* slots = Slots;
		for (size_t i = 0u; i < Names.size(); ++i)
		{
			bool bFull = false;
			slots[i] = Intern(Names[i], &bFull);
			if (bFull)
			{
				return false;
			}
		}
		Out = std::span<const FStringView>(slots, Names.size());
		return true;
	}

	void DestroyDefaultInstance (TypeId Id) noexcept
	{
		SEntry& entry = Entries[Id];
		if (entry.DefaultInstance == nullptr)
		{
			return;
		}
		const STypeInfo& info = Types[Id];
		if (info.Desc != nullptr && info.Desc->Destruct != nullptr)
		{
			info.Desc->Destruct(entry.DefaultInstance);
		}
		::operator delete(entry.DefaultInstance, static_cast<std::align_val_t>(info.Alignment == 0u ? 1u : info.Alignment));
		entry.DefaultInstance = nullptr;
	}
};


namespace
{
// Derives the side arrays of one finalize pass. Reads the registry through its storage; writes only the dirty types'.
class CFinalizer
{
public:
	CFinalizer (CTypeRegistry& InRegistry, CTypeRegistry::SStorage& InStorage) noexcept
		: Registry(InRegistry)
		, S(InStorage)
	{}

	void Run ();

private:
	CTypeRegistry& Registry;
	CTypeRegistry::SStorage& S;
	std::vector<TypeId> Dirty;

	[[nodiscard]] STypeInfo& Info (TypeId Id) const noexcept { return S.Types[Id]; }

	void Refuse (TypeId Id) noexcept
	{
		STypeInfo& info = S.Types[Id];
		S.DestroyDefaultInstance(Id);
		info.bRefused = true;
		info.bBound = false;
		info.Desc = nullptr;
		S.Entries[Id].bDirty = false;
	}

	// Un-renaming loses to the exact name: see the definition.
	void RestoreExactNames ();
	void SwapEntries (TypeId A, TypeId B) noexcept;
	void CollectDirty ();
	void Resolve ();
	// The checks that need resolved types: no field serialized as `base` anywhere in a data asset's base chain (§6.4), no
	// importer-settings enum field whose entries have former names (the settings readers match names only), and every
	// meta::Keyed key naming a string field of the array's element. False (with the message) when one fails.
	[[nodiscard]] bool CheckStructFields (TypeId Id);
	void PropagateRefusals ();
	void CheckExhaustive (TypeId Id);
	void DeriveClosure (TypeId Id);
	void DeriveTagsAndReferences (TypeId Id);
	void DeriveDefaults (TypeId Id);
	// Decision 7 (M6): whether the value of Type at Value holds a non-null reference at any depth, Path then naming the
	// first one's field path in the walkers' spelling ("Icon", "Gear.Hard", "Icons.Fire", a keyed array element by its key,
	// "Shots.Single.Icon", a plain one by its index). KeyField: the meta::Keyed key of the field Value is held in.
	[[nodiscard]] bool FindHeldReference (TypeId Type, const void* Value, FStringView KeyField, std::vector<FString>& Path,
		uint32 Depth) const;

	// The first refused or unresolved type a field's value reaches (through containers), or InvalidTypeId.
	[[nodiscard]] TypeId FindBrokenType (TypeId Id, uint32 Depth) const noexcept;
};

void CFinalizer::Run ()
{
	RestoreExactNames();
	CollectDirty();
	if (Dirty.empty())
	{
		return;
	}
	Resolve();
	for (const TypeId id : Dirty)
	{
		if (!Info(id).bRefused && Info(id).Kind == EKind::Struct && !CheckStructFields(id))
		{
			Refuse(id);
		}
	}
	PropagateRefusals();
	for (const TypeId id : Dirty)
	{
		if (Info(id).bRefused)
		{
			continue;
		}
		CheckExhaustive(id);
	}
	for (const TypeId id : Dirty)
	{
		if (!Info(id).bRefused)
		{
			DeriveClosure(id);
		}
	}
	for (const TypeId id : Dirty)
	{
		if (!Info(id).bRefused && Info(id).Kind == EKind::Struct)
		{
			DeriveTagsAndReferences(id);
			DeriveDefaults(id);
		}
	}
	// Deriving can refuse a type too (two tag keys of one name, a path too deep, a full table, an unwritable default):
	// every type that uses it is refused with it before anything is hashed or marked finalized.
	PropagateRefusals();
	for (const TypeId id : Dirty)
	{
		STypeInfo& info = Info(id);
		if (info.bRefused)
		{
			continue;
		}
		info.PreviousSchema = info.Schema;
		info.Schema.SchemaHashDev = hashes::ComputeSchemaHash(Registry, id, false);
		info.Schema.SchemaHashCook = hashes::ComputeSchemaHash(Registry, id, true);
		info.Schema.LayoutHash = hashes::ComputeLayoutHash(Registry, id);
		info.Schema.DefaultsHash = hashes::ComputeDefaultsHash(Registry, id);
		info.Schema.GatherHash = hashes::ComputeGatherHash(Registry, id);
		info.Schema.CodeStamp = {};
		const SEntry& entry = S.Entries[id];
		if (info.bHasFunctions && !info.bCore && entry.Module < S.Modules.Count)
		{
			static_assert(sizeof(platform::SCodeStamp::Bytes) == hash::SContentHash::Size);
			std::memcpy(info.Schema.CodeStamp.Bytes, S.Modules.Items[entry.Module].CodeStamp.Bytes, hash::SContentHash::Size);
		}
		info.bFinalized = true;
		S.Entries[id].bDirty = false;
	}
}


/**
 * Un-renaming loses to the exact name (§6.1). A registration that found no stub of its own name may take back the TypeId
 * of a released type renamed from it (RegisterDescriptor's reverse rebind). When that renamed type's own name registered
 * in the same session too, it found its stub taken and got a new TypeId; whichever order the module declared them in,
 * the renamed type must keep its TypeId, which its records, tables and schema record are under. So before anything is
 * derived, the two entries swap: the renamed type moves back to its old TypeId and the un-renamed one to the new id, the
 * schema records stay with the TypeIds, and every reference the session's registrations resolved (field types,
 * elements, computed results; bases and targets are resolved below, by name) follows. A TypeId Register returned for
 * either of them is final only after this Finalize.
 */
void CFinalizer::RestoreExactNames ()
{
	bool bSwapped = false;
	for (uint32 i = 0u; i < S.TypeCount; ++i)
	{
		const FStringView renamedName = S.Entries[i].UnrenamedFrom;
		S.Entries[i].UnrenamedFrom = {};
		if (renamedName.IsEmpty() || !S.Types[i].bBound || !S.Entries[i].bDirty)
		{
			continue;
		}
		const TypeId renamed = S.LookupExact(renamedName);
		if (renamed == InvalidTypeId || renamed == static_cast<TypeId>(i) || !S.Types[renamed].bBound
			|| !S.Entries[renamed].bDirty)
		{
			continue;
		}
		SwapEntries(static_cast<TypeId>(i), renamed);
		bSwapped = true;
	}
	if (bSwapped)
	{
		S.RebuildNameIndex();
	}
}

void CFinalizer::SwapEntries (TypeId A, TypeId B) noexcept
{
	std::swap(S.Types[A], S.Types[B]);
	std::swap(S.Entries[A], S.Entries[B]);
	// The schema records are the TypeId's (its record tables and snapshot rows were derived under it), not the registrant's.
	std::swap(S.Types[A].Schema, S.Types[B].Schema);
	std::swap(S.Types[A].PreviousSchema, S.Types[B].PreviousSchema);
	S.Types[A].Id = A;
	S.Types[B].Id = B;
	const auto remap = [A, B] (TypeId& Id) noexcept
	{
		Id = Id == A ? B : (Id == B ? A : Id);
	};
	// Only this session's registrations can name B, a new id, and they are the ones that resolved A to the un-renamed
	// type; a stub naming A meant the renamed type, which A is again.
	for (uint32 i = 0u; i < S.TypeCount; ++i)
	{
		STypeInfo& info = S.Types[i];
		if (!info.bBound || !S.Entries[i].bDirty)
		{
			continue;
		}
		remap(info.Element);
		// The views point into the entry's own slot blocks, which registration wrote and only the main thread reads now.
		for (SFieldInfo& field : std::span<SFieldInfo>(const_cast<SFieldInfo*>(info.Fields.data()), info.Fields.size()))
		{
			remap(field.Type);
		}
		for (SComputedTagInfo& tag : std::span<SComputedTagInfo>(const_cast<SComputedTagInfo*>(info.ComputedTags.data()),
			info.ComputedTags.size()))
		{
			remap(tag.Result);
		}
	}
}

void CFinalizer::CollectDirty ()
{
	std::vector<uint8> dirty(S.TypeCount, 0u);
	for (uint32 i = 0u; i < S.TypeCount; ++i)
	{
		dirty[i] = S.Entries[i].bDirty && S.Types[i].bBound ? 1u : 0u;
	}
	// A type embedding a dirty one (base, field, element, computed result) is re-derived with it: its hashes close over it.
	const auto isDirty = [&dirty] (TypeId Id) { return Id != InvalidTypeId && dirty[Id] != 0u; };
	bool bChanged = true;
	while (bChanged)
	{
		bChanged = false;
		for (uint32 i = 0u; i < S.TypeCount; ++i)
		{
			const STypeInfo& info = S.Types[i];
			if (dirty[i] != 0u || !info.bBound)
			{
				continue;
			}
			bool bDepends = isDirty(info.Element) || isDirty(info.Base);
			for (const SFieldInfo& field : info.Fields)
			{
				bDepends = bDepends || isDirty(field.Type);
			}
			for (const SComputedTagInfo& tag : info.ComputedTags)
			{
				bDepends = bDepends || isDirty(tag.Result);
			}
			if (bDepends)
			{
				dirty[i] = 1u;
				bChanged = true;
			}
		}
	}
	Dirty.clear();
	for (uint32 i = 0u; i < S.TypeCount; ++i)
	{
		if (dirty[i] != 0u)
		{
			Dirty.push_back(static_cast<TypeId>(i));
			S.Entries[i].bDirty = true;
		}
	}
}

void CFinalizer::Resolve ()
{
	for (const TypeId id : Dirty)
	{
		STypeInfo& info = Info(id);
		const STypeDesc* desc = info.Desc;
		if (desc == nullptr)
		{
			continue;
		}
		if (info.Kind == EKind::Struct)
		{
			info.Base = InvalidTypeId;
			if (!desc->BaseName.IsEmpty())
			{
				const TypeId base = Registry.Find(desc->BaseName).Type;
				if (base == InvalidTypeId || base == id || !Info(base).bBound || Info(base).Kind != EKind::Struct
					|| Info(base).Size > info.Size)
				{
					S.Fail("type '{}': its base '{}' is not a registered struct", info.Name, desc->BaseName);
					Refuse(id);
					continue;
				}
				info.Base = base;
			}
		}
		else if (IsReferenceKind(info.Kind))
		{
			// The struct that uses the reference names the field in the message (PropagateRefusals).
			info.Target = InvalidTypeId;
			const TypeId target = Registry.Find(desc->TargetTypeName).Type;
			const bool bRow = info.Kind == EKind::RowRef || info.Kind == EKind::SoftRowRef;
			if (target == InvalidTypeId || !Info(target).bBound || Info(target).Kind != EKind::Struct
				|| (bRow && Info(target).Role != ETypeRole::TableRow))
			{
				Refuse(id);
				continue;
			}
			info.Target = target;
		}
	}
}

bool CFinalizer::CheckStructFields (TypeId Id)
{
	const STypeInfo& info = Info(Id);

	// A data asset's document root holds its fields and its bases' fields side by side with `base:`, the inheritance key:
	// none of them may be read or written under that name, now or as a former name.
	if (info.Role == ETypeRole::DataAsset)
	{
		TypeId level = Id;
		for (uint32 depth = 0u; level != InvalidTypeId && depth <= MaxRegisterDepth; ++depth)
		{
			const STypeInfo& levelInfo = Info(level);
			for (const SFieldInfo& field : levelInfo.Fields)
			{
				if (HasAnyFlags(field.Flags, EFieldFlags::Transient))
				{
					continue;
				}
				bool bBase = field.Name == "base";
				for (const FStringView former : field.FormerNames)
				{
					bBase = bBase || former == "base";
				}
				if (bBase)
				{
					S.Fail("type '{}': field '{}'{}: a data asset field cannot be serialized as 'base', the inheritance key "
						"(§6.4), not even as a former name", info.Name, field.Name,
						level == Id ? FString() : FString::Format(" (of its base '{}')", levelInfo.Name));
					return false;
				}
			}
			level = levelInfo.Base;
		}
	}

	// Importer settings read enum text by entry name alone (Assets/Pipeline/Rules.cpp over ImporterTable's EnumValues: a rule
	// file's settings and a .meta's Settings), so an entry's former name (M6 decision 8) would fail in a rule file and be
	// dropped from a .meta without a word, the asset importing with another value, while the schema lock accepts the rename.
	// Until those readers take FindEnumEntry, a settings type refuses an enum field whose entries have former names.
	if (info.Role == ETypeRole::ImporterSettings)
	{
		TypeId level = Id;
		for (uint32 depth = 0u; level != InvalidTypeId && depth <= MaxRegisterDepth; ++depth)
		{
			const STypeInfo& levelInfo = Info(level);
			for (const SFieldInfo& field : levelInfo.Fields)
			{
				TypeId type = field.Type;
				for (uint32 optional = 0u; optional <= MaxRegisterDepth && type != InvalidTypeId && Info(type).Kind == EKind::Optional;
					++optional)
				{
					type = Info(type).Element;
				}
				if (HasAnyFlags(field.Flags, EFieldFlags::Transient) || type == InvalidTypeId || Info(type).Kind != EKind::Enum)
				{
					continue;
				}
				for (const SEnumEntryInfo& entry : Info(type).EnumEntries)
				{
					if (!entry.FormerNames.empty())
					{
						S.Fail("type '{}': field '{}': its enum '{}' gives entry '{}' former names (FRT_ENUM_FORMER_NAMES), which "
							"importer settings do not read yet: rule files and a .meta's Settings match entry names only, so a "
							"former name would be refused there or dropped", info.Name, field.Name, Info(type).Name, entry.Name);
						return false;
					}
				}
			}
			level = levelInfo.Base;
		}
	}

	// meta::Keyed("Key"): the element struct has a string field of that name.
	for (const SFieldInfo& field : info.Fields)
	{
		if (field.KeyField.IsEmpty())
		{
			continue;
		}
		const STypeInfo* array = field.Type != InvalidTypeId ? &Info(field.Type) : nullptr;
		const STypeInfo* element = array != nullptr && array->Kind == EKind::Array && array->Element != InvalidTypeId
			? &Info(array->Element) : nullptr;
		bool bFound = false;
		for (TypeId level = element != nullptr && element->Kind == EKind::Struct ? element->Id : InvalidTypeId;
			level != InvalidTypeId && !bFound; level = Info(level).Base)
		{
			for (const SFieldInfo& keyField : Info(level).Fields)
			{
				if (keyField.Name == field.KeyField && !HasAnyFlags(keyField.Flags, EFieldFlags::Transient)
					&& keyField.Type != InvalidTypeId && Info(keyField.Type).Kind == EKind::String)
				{
					bFound = true;
					break;
				}
			}
		}
		if (!bFound)
		{
			S.Fail("type '{}': field '{}': meta::Keyed(\"{}\") names no string field of the array's element struct", info.Name,
				field.Name, field.KeyField);
			return false;
		}
	}
	return true;
}

TypeId CFinalizer::FindBrokenType (TypeId Id, uint32 Depth) const noexcept
{
	if (Id == InvalidTypeId || Depth > MaxRegisterDepth)
	{
		return InvalidTypeId;
	}
	// The innermost broken type first, so a message names a container's refused reference target.
	const STypeInfo& info = Info(Id);
	if (detail::IsContainerKind(info.Kind))
	{
		const TypeId inner = FindBrokenType(info.Element, Depth + 1u);
		if (inner != InvalidTypeId)
		{
			return inner;
		}
	}
	return info.bRefused || !info.bBound ? Id : InvalidTypeId;
}

void CFinalizer::PropagateRefusals ()
{
	bool bChanged = true;
	while (bChanged)
	{
		bChanged = false;
		for (const TypeId id : Dirty)
		{
			STypeInfo& info = Info(id);
			if (info.bRefused)
			{
				continue;
			}
			if (detail::IsContainerKind(info.Kind) && FindBrokenType(info.Element, 0u) != InvalidTypeId)
			{
				Refuse(id);
				bChanged = true;
				continue;
			}
			for (const SFieldInfo& field : info.Fields)
			{
				if (HasAnyFlags(field.Flags, EFieldFlags::Transient))
				{
					continue;
				}
				const TypeId broken = FindBrokenType(field.Type, 0u);
				if (broken == InvalidTypeId)
				{
					continue;
				}
				const STypeInfo& brokenInfo = Info(broken);
				if (IsReferenceKind(brokenInfo.Kind))
				{
					// The refused reference has no descriptor any more; its name says its target ("SoftRowRef<Game.AmmoRow>").
					const FStringView refName = brokenInfo.Name;
					const uint32 open = refName.Find('<');
					const uint32 first = open == FStringView::NotFound ? 0u : open + 1u;
					const uint32 last = refName.EndsWith('>') ? refName.Len() - 1u : refName.Len();
					const FStringView target = refName.Mid(first, last > first ? last - first : 0u);
					const TypeId targetId = Registry.Find(target).Type;
					if (targetId != InvalidTypeId && Info(targetId).bBound && Info(targetId).Kind == EKind::Struct)
					{
						S.Fail("type '{}': field '{}': the row reference target '{}' is not a TableRow type", info.Name,
							field.Name, target);
					}
					else
					{
						S.Fail("type '{}': field '{}': the reference target '{}' is not a registered type", info.Name,
							field.Name, target);
					}
				}
				else
				{
					S.Fail("type '{}': field '{}': its type '{}' was refused", info.Name, field.Name, brokenInfo.Name);
				}
				Refuse(id);
				bChanged = true;
				break;
			}
			if (info.bRefused)
			{
				continue;
			}
			for (const SComputedTagInfo& tag : info.ComputedTags)
			{
				if (FindBrokenType(tag.Result, 0u) != InvalidTypeId)
				{
					S.Fail("type '{}': computed tag '{}': its result type was refused", info.Name, tag.Key);
					Refuse(id);
					bChanged = true;
					break;
				}
			}
		}
	}
}

void CFinalizer::CheckExhaustive (TypeId Id)
{
#if FRT_BUILD_DEBUG
	const STypeInfo& info = Info(Id);
	if (info.Kind != EKind::Struct || !IsExhaustiveByDefault(info.Role))
	{
		return;
	}
	struct SExtent
	{
		uint32 Begin;
		uint32 End;
	};
	std::vector<SExtent> extents;
	if (info.Base != InvalidTypeId)
	{
		extents.push_back({ 0u, Info(info.Base).Size });
	}
	for (const SFieldInfo& field : info.Fields)
	{
		extents.push_back({ field.Offset, field.Offset + field.Size });
	}
	std::sort(extents.begin(), extents.end(), [] (const SExtent& A, const SExtent& B) { return A.Begin < B.Begin; });
	const uint32 alignment = info.Alignment == 0u ? 1u : info.Alignment;
	uint32 covered = 0u;
	bool bExhaustive = true;
	uint32 gapBegin = 0u;
	uint32 gapEnd = 0u;
	for (const SExtent& extent : extents)
	{
		if (bExhaustive && extent.Begin > covered && extent.Begin - covered >= alignment)
		{
			bExhaustive = false;
			gapBegin = covered;
			gapEnd = extent.Begin;
		}
		covered = std::max(covered, extent.End);
	}
	if (bExhaustive && info.Size > covered && info.Size - covered >= alignment)
	{
		bExhaustive = false;
		gapBegin = covered;
		gapEnd = info.Size;
	}
	if (!bExhaustive)
	{
		S.Fail("type '{}': bytes [{}, {}) are covered by no FRT_FIELD or FRT_TRANSIENT (a forgotten member? the "
			"exhaustiveness check, §6.3.2)", info.Name, gapBegin, gapEnd);
	}
	frt_assert(bExhaustive);
#else
	(void)Id;
#endif
}

void CFinalizer::DeriveClosure (TypeId Id)
{
	STypeInfo& info = Info(Id);
	std::vector<uint8> visited(S.TypeCount, 0u);
	std::vector<TypeId> closure;
	std::vector<TypeId> stack { Id };
	// Depth first, preorder, in declaration order: children are pushed in reverse.
	while (!stack.empty())
	{
		const TypeId current = stack.back();
		stack.pop_back();
		if (current == InvalidTypeId || visited[current] != 0u)
		{
			continue;
		}
		visited[current] = 1u;
		const STypeInfo& node = Info(current);
		const bool bHasCode = node.Kind == EKind::Struct || detail::IsContainerKind(node.Kind) || node.Kind == EKind::Custom;
		if (bHasCode)
		{
			closure.push_back(current);
		}
		for (size_t i = node.Fields.size(); i > 0u; --i)
		{
			stack.push_back(node.Fields[i - 1u].Type);
		}
		stack.push_back(node.Element);
		stack.push_back(node.Base);
	}

	bool bWorker = true;
	bool bFunctions = false;
	for (const TypeId member : closure)
	{
		const STypeInfo& node = Info(member);
		if (node.Kind == EKind::Array)
		{
			bWorker = false;
		}
		const STypeDesc* desc = node.Desc;
		if (node.Kind != EKind::Struct || desc == nullptr)
		{
			continue;
		}
		bFunctions = bFunctions || !desc->Upgrades.empty() || !desc->ComputedTags.empty() || desc->ValidateObject != nullptr;
		for (const SFieldDesc& field : desc->Fields)
		{
			// A transient member that owns something may own TLSF memory.
			if (HasAnyFlags(field.Flags, EFieldFlags::Transient) && field.Type != nullptr
				&& FStringView(field.Type->Name) != FStringView(detail::OpaqueTrivialTypeName))
			{
				bWorker = false;
			}
#if FRT_WITH_EDITOR_DATA
			bFunctions = bFunctions || (field.Meta != nullptr && field.Meta->Validate != nullptr);
#endif
		}
	}
	info.bWorkerConstructible = bWorker;
	info.bHasFunctions = bFunctions;

	TypeId* slots = S.Closures.Take(S.Entries[Id].ClosureSlots, static_cast<uint32>(closure.size()));
	if (slots == nullptr && !closure.empty())
	{
		S.Fail("type '{}': the code-type closure table is full ({} entries)", info.Name, S.Closures.Capacity);
		Refuse(Id);
		return;
	}
	std::copy(closure.begin(), closure.end(), slots);
	info.CodeTypeClosure = std::span<const TypeId>(slots, closure.size());

	// The editor-data rules gathering checks (DATA002, DATA005), out of the descriptor while it is bound: a stub keeps
	// the value its last Finalize derived.
	info.EditorRulesHash = 0u;
#if FRT_WITH_EDITOR_DATA
	if (info.Desc != nullptr && info.Kind == EKind::Struct)
	{
		std::vector<uint8> rules;
		const auto append = [&rules] (const void* Bytes, size_t Size)
		{
			rules.insert(rules.end(), static_cast<const uint8*>(Bytes), static_cast<const uint8*>(Bytes) + Size);
		};
		// Each rule is keyed by its field's serialized name, not its index: an FRT_TRANSIENT member added, removed or
		// moved ahead of a ruled field is a layout change only and gathers nothing again.
		for (const SFieldDesc& field : info.Desc->Fields)
		{
			const SFieldMeta* meta = field.Meta;
			if (meta == nullptr || HasAnyFlags(field.Flags, EFieldFlags::Transient)
				|| (std::isnan(meta->Min) && std::isnan(meta->Max) && meta->AllowedTypes.empty()))
			{
				continue;
			}
			const FStringView fieldName(field.Name);
			const uint32 nameLength = fieldName.Len();
			append(&nameLength, sizeof(nameLength));
			append(fieldName.GetData(), fieldName.Len());
			append(&meta->Min, sizeof(meta->Min));
			append(&meta->Max, sizeof(meta->Max));
			const uint32 allowed = static_cast<uint32>(meta->AllowedTypes.size());
			append(&allowed, sizeof(allowed));
			for (const FStringLiteral& name : meta->AllowedTypes)
			{
				const FStringView text(name);
				const uint32 length = text.Len();
				append(&length, sizeof(length));
				append(text.GetData(), text.Len());
			}
		}
		info.EditorRulesHash = rules.empty() ? 0u : hash::Xxh3_64(std::span<const uint8>(rules));
	}
#endif
}


// ---- Tag keys and references (§5.2 tag sources, §6.3.1) ----

namespace
{
struct SWalkContext
{
	bool bTags = true;                 // false below a NotSearchable field or inside a string map (hidden)
	bool bDefaultSearchable = false;   // the record type's role, or an enclosing field marked Searchable
	bool bMulti = false;
	EFieldFlags Inherited = EFieldFlags::None;   // EditorOnly, NoCook, CookTag of enclosing fields
	FStringView Bundle;
};

constexpr uint16 BaseStep = FieldPathBaseStep;

[[nodiscard]] assets::ETagType GetScalarTagType (EKind Kind, bool bTagAsName) noexcept
{
	switch (Kind)
	{
	case EKind::Bool: return assets::ETagType::Bool;
	case EKind::Int8: case EKind::Int16: case EKind::Int32: case EKind::Int64:
	case EKind::UInt8: case EKind::UInt16: case EKind::UInt32: case EKind::UInt64:
		return assets::ETagType::Int64;
	case EKind::Float: case EKind::Double: return assets::ETagType::Double;
	case EKind::String: return bTagAsName ? assets::ETagType::Name : assets::ETagType::String;
	case EKind::Enum: case EKind::Flags: return assets::ETagType::Enum;
	case EKind::AssetRef: case EKind::SoftAssetRef: return assets::ETagType::AssetRef;
	case EKind::RowRef: case EKind::SoftRowRef: return assets::ETagType::RowRef;
	default: return assets::ETagType::None;
	}
}

struct SFieldWalk
{
	CTypeRegistry::SStorage& S;
	char Path[MaxPathText] = {};
	uint32 PathLength = 0u;
	uint16 FieldPath[MaxPathDepth] = {};
	uint32 FieldDepth = 0u;
	TypeId Visiting[MaxPathDepth] = {};
	uint32 VisitingCount = 0u;
	bool bOverflow = false;

	struct SKey
	{
		STagKeyInfo Info;
		FString Name;
		std::vector<uint16> FieldPath;
	};
	struct SReference
	{
		SReferenceInfo Info;
		FString Path;
		std::vector<uint16> FieldPath;
	};
	std::vector<SKey> Keys;
	std::vector<SReference> References;

	explicit SFieldWalk (CTypeRegistry::SStorage& InStorage) noexcept
		: S(InStorage)
	{}

	[[nodiscard]] const STypeInfo& Info (TypeId Id) const noexcept { return S.Types[Id]; }

	bool Push (FStringView Name, uint16 Step) noexcept
	{
		const uint32 separator = PathLength == 0u || Name.IsEmpty() ? 0u : 1u;
		if (FieldDepth >= MaxPathDepth || PathLength + separator + Name.Len() >= MaxPathText)
		{
			bOverflow = true;
			return false;
		}
		if (separator != 0u)
		{
			Path[PathLength++] = '.';
		}
		std::memcpy(Path + PathLength, Name.GetData(), Name.Len());
		PathLength += Name.Len();
		FieldPath[FieldDepth++] = Step;
		return true;
	}

	void Pop (uint32 PreviousLength) noexcept
	{
		PathLength = PreviousLength;
		--FieldDepth;
	}

	[[nodiscard]] FStringView GetPath () const noexcept { return FStringView(Path, PathLength); }

	void WalkStruct (TypeId Type, const SWalkContext& Context)
	{
		for (uint32 i = 0u; i < VisitingCount; ++i)
		{
			if (Visiting[i] == Type)
			{
				return;   // a struct reached again below itself (through an array of itself): its paths stop here
			}
		}
		if (VisitingCount >= MaxPathDepth)
		{
			bOverflow = true;
			return;
		}
		Visiting[VisitingCount++] = Type;
		const STypeInfo& info = Info(Type);
		if (info.Base != InvalidTypeId)
		{
			const uint32 length = PathLength;
			if (Push(FStringView(), BaseStep))
			{
				WalkStruct(info.Base, Context);
				Pop(length);
			}
		}
		for (uint32 i = 0u; i < info.Fields.size(); ++i)
		{
			const SFieldInfo& field = info.Fields[i];
			if (HasAnyFlags(field.Flags, EFieldFlags::Transient) || field.Type == InvalidTypeId)
			{
				continue;
			}
			const uint32 length = PathLength;
			if (!Push(field.Name, static_cast<uint16>(i)))
			{
				continue;
			}
			SWalkContext child = Context;
			if (HasAnyFlags(field.Flags, EFieldFlags::NotSearchable))
			{
				child.bTags = false;
			}
			child.Inherited |= field.Flags & (EFieldFlags::EditorOnly | EFieldFlags::NoCook | EFieldFlags::CookTag);
			if (!field.Bundle.IsEmpty())
			{
				child.Bundle = field.Bundle;
			}
			WalkValue(field.Type, field, child);
			Pop(length);
		}
		--VisitingCount;
	}

	void WalkValue (TypeId Type, const SFieldInfo& Field, const SWalkContext& Context)
	{
		const STypeInfo& info = Info(Type);
		switch (info.Kind)
		{
		case EKind::Struct:
		{
			SWalkContext child = Context;
			child.bDefaultSearchable = Context.bDefaultSearchable || HasAnyFlags(Field.Flags, EFieldFlags::Searchable);
			WalkStruct(Type, child);
			return;
		}
		case EKind::Optional:
			WalkValue(info.Element, Field, Context);
			return;
		case EKind::Array:
		{
			SWalkContext child = Context;
			child.bMulti = true;
			WalkValue(info.Element, Field, child);
			return;
		}
		case EKind::StringMap:
		{
			SWalkContext child = Context;
			child.bMulti = true;
			child.bTags = false;   // hidden (§6.3.3): a map's values are no tag, its references are still edges
			WalkValue(info.Element, Field, child);
			return;
		}
		case EKind::AssetRef: case EKind::SoftAssetRef: case EKind::RowRef: case EKind::SoftRowRef:
			EmitReference(Type, Field, Context);
			break;
		default:
			break;
		}
		const bool bSearchable = Context.bTags
			&& (Context.bDefaultSearchable || HasAnyFlags(Field.Flags | Context.Inherited, EFieldFlags::Searchable | EFieldFlags::CookTag));
		if (bSearchable)
		{
			EmitKey(Type, Field, Context);
		}
	}

	void EmitKey (TypeId Type, const SFieldInfo& Field, const SWalkContext& Context)
	{
		const STypeInfo& info = Info(Type);
		EKind kind = info.Kind;
		if (kind == EKind::Custom)
		{
			// A custom value's tag is what its ops say it is (SCustomOps::TagResult); none: hidden.
			const STypeDesc* result = info.Desc != nullptr && info.Desc->Custom != nullptr ? info.Desc->Custom->TagResult : nullptr;
			if (result == nullptr)
			{
				return;
			}
			kind = result->Kind;
		}
		const assets::ETagType tagType = GetScalarTagType(kind, HasAnyFlags(Field.Flags, EFieldFlags::TagAsName));
		if (tagType == assets::ETagType::None)
		{
			return;
		}
		SKey key;
		key.Info.Type = tagType;
		key.Info.ValueType = Type;
		assets::ETagFlags flags = assets::ETagFlags::None;
		if (Context.bMulti || kind == EKind::Flags)
		{
			flags |= assets::ETagFlags::MultiValue;
		}
		const EFieldFlags fieldFlags = Field.Flags | Context.Inherited;
		if (HasAnyFlags(fieldFlags, EFieldFlags::CookTag))
		{
			flags |= assets::ETagFlags::CookTag;
		}
		if (HasAnyFlags(fieldFlags, EFieldFlags::EditorOnly))
		{
			flags |= assets::ETagFlags::EditorOnly;
		}
		key.Info.Flags = flags;
		key.Name = FString(GetPath());
		key.FieldPath.assign(FieldPath, FieldPath + FieldDepth);
		Keys.push_back(std::move(key));
	}

	void EmitReference (TypeId Type, const SFieldInfo& Field, const SWalkContext& Context)
	{
		const STypeInfo& info = Info(Type);
		SReference reference;
		reference.Info.Kind = info.Kind;
		reference.Info.Target = info.Target;
		// A bundle names soft references only: a hard one under a bundled struct or array loads with its owner anyway.
		const bool bSoft = info.Kind == EKind::SoftAssetRef || info.Kind == EKind::SoftRowRef;
		reference.Info.Bundle = bSoft ? Context.Bundle : FStringView();
		reference.Info.Flags = Field.Flags | (Context.Inherited & (EFieldFlags::EditorOnly | EFieldFlags::NoCook));
		reference.Info.bMulti = Context.bMulti;
		reference.Path = FString(GetPath());
		reference.FieldPath.assign(FieldPath, FieldPath + FieldDepth);
		References.push_back(std::move(reference));
	}
};
}

void CFinalizer::DeriveTagsAndReferences (TypeId Id)
{
	STypeInfo& info = Info(Id);
	SFieldWalk walk(S);
	SWalkContext context;
	context.bDefaultSearchable = IsSearchableByDefault(info.Role);
	walk.WalkStruct(Id, context);
	if (walk.bOverflow)
	{
		S.Fail("type '{}': a field path is deeper than {} levels or longer than {} bytes", info.Name, MaxPathDepth, MaxPathText);
		Refuse(Id);
		return;
	}

#if FRT_WITH_EDITOR_DATA
	// A field tag's unit is its leaf field's meta::Unit (editor data).
	for (SFieldWalk::SKey& key : walk.Keys)
	{
		TypeId owner = Id;
		const SFieldDesc* leaf = nullptr;
		for (const uint16 step : key.FieldPath)
		{
			const STypeInfo& level = Info(owner);
			if (step == BaseStep)
			{
				owner = level.Base;
				continue;
			}
			if (level.Desc == nullptr || step >= level.Desc->Fields.size())
			{
				leaf = nullptr;
				break;
			}
			leaf = &level.Desc->Fields[step];
			TypeId next = level.Fields[step].Type;
			while (next != InvalidTypeId && detail::IsContainerKind(Info(next).Kind))
			{
				next = Info(next).Element;
			}
			owner = next;
			if (owner == InvalidTypeId)
			{
				break;
			}
		}
		if (leaf != nullptr && leaf->Meta != nullptr && !FStringView(leaf->Meta->Unit).IsEmpty())
		{
			key.Info.Unit = FStringView(leaf->Meta->Unit);   // interned below
		}
	}
#endif

	// Computed tags, after the fields.
	for (uint32 i = 0u; i < info.ComputedTags.size(); ++i)
	{
		const SComputedTagInfo& tag = info.ComputedTags[i];
		const STypeInfo& result = Info(tag.Result);
		const assets::ETagType tagType = GetScalarTagType(result.Kind, HasAnyFlags(tag.Flags, EFieldFlags::TagAsName));
		if (tagType == assets::ETagType::None || tagType == assets::ETagType::RowRef)
		{
			S.Fail("type '{}': computed tag '{}': its result type '{}' cannot be a tag", info.Name, tag.Key, result.Name);
			Refuse(Id);
			return;
		}
		SFieldWalk::SKey key;
		key.Info.Type = tagType;
		key.Info.ValueType = tag.Result;
		key.Info.ComputedTag = static_cast<int32>(i);
		key.Info.Unit = tag.Unit;
		assets::ETagFlags flags = assets::ETagFlags::None;
		if (HasAnyFlags(tag.Flags, EFieldFlags::CookTag))
		{
			flags |= assets::ETagFlags::CookTag;
		}
		if (HasAnyFlags(tag.Flags, EFieldFlags::EditorOnly))
		{
			flags |= assets::ETagFlags::EditorOnly;
		}
		key.Info.Flags = flags;
		key.Name = FString(tag.Key);
		walk.Keys.push_back(std::move(key));
	}

	// Every key a column of its own name.
	for (size_t i = 0u; i < walk.Keys.size(); ++i)
	{
		for (size_t j = 0u; j < i; ++j)
		{
			if (walk.Keys[i].Name == walk.Keys[j].Name)
			{
				S.Fail("type '{}': two tag keys are named '{}' (a computed tag, or a base's field, shadows a field)", info.Name,
					walk.Keys[i].Name);
				Refuse(Id);
				return;
			}
		}
	}

	SEntry& entry = S.Entries[Id];
	uint32 pathEntries = 0u;
	for (const SFieldWalk::SKey& key : walk.Keys)
	{
		pathEntries += static_cast<uint32>(key.FieldPath.size());
	}
	for (const SFieldWalk::SReference& reference : walk.References)
	{
		pathEntries += static_cast<uint32>(reference.FieldPath.size());
	}
	STagKeyInfo* keys = S.TagKeys.Take(entry.TagKeySlots, static_cast<uint32>(walk.Keys.size()));
	SReferenceInfo* references = S.References.Take(entry.ReferenceSlots, static_cast<uint32>(walk.References.size()));
	uint16* paths = S.Paths.Take(entry.PathSlots, pathEntries);
	if ((keys == nullptr && !walk.Keys.empty()) || (references == nullptr && !walk.References.empty())
		|| (paths == nullptr && pathEntries != 0u))
	{
		S.Fail("type '{}': the tag key, reference or field-path table is full", info.Name);
		Refuse(Id);
		return;
	}
	bool bFull = false;
	uint32 pathCursor = 0u;
	const auto copyPath = [paths, &pathCursor] (const std::vector<uint16>& Path) -> std::span<const uint16>
	{
		if (Path.empty())
		{
			return {};
		}
		uint16* slots = paths + pathCursor;
		pathCursor += static_cast<uint32>(Path.size());
		std::copy(Path.begin(), Path.end(), slots);
		return std::span<const uint16>(slots, Path.size());
	};
	for (size_t i = 0u; i < walk.Keys.size(); ++i)
	{
		keys[i] = walk.Keys[i].Info;
		keys[i].Name = S.Intern(walk.Keys[i].Name.View(), &bFull);
		keys[i].Unit = S.Intern(walk.Keys[i].Info.Unit, &bFull);
		keys[i].FieldPath = copyPath(walk.Keys[i].FieldPath);
	}
	bool bBundles = false;
	bool bHardRef = false;
	bool bHardRowRef = false;
	for (size_t i = 0u; i < walk.References.size(); ++i)
	{
		references[i] = walk.References[i].Info;
		references[i].Path = S.Intern(walk.References[i].Path.View(), &bFull);
		references[i].Bundle = S.Intern(walk.References[i].Info.Bundle, &bFull);
		references[i].FieldPath = copyPath(walk.References[i].FieldPath);
		bBundles = bBundles || !references[i].Bundle.IsEmpty();
		bHardRef = bHardRef || references[i].Kind == EKind::AssetRef || references[i].Kind == EKind::RowRef;
		bHardRowRef = bHardRowRef || references[i].Kind == EKind::RowRef;
	}
	if (bFull)
	{
		S.Fail("type '{}': NAMES is full", info.Name);
		Refuse(Id);
		return;
	}
	info.TagKeys = std::span<const STagKeyInfo>(keys, walk.Keys.size());
	info.References = std::span<const SReferenceInfo>(references, walk.References.size());
	info.bHasRefs = !walk.References.empty();
	info.bHasBundles = bBundles;
	info.bHardRefInRow = info.Role == ETypeRole::TableRow && bHardRef;
	info.bHardRowRefInPrimary = !info.PrimaryAlias.IsEmpty() && bHardRowRef;
}


// ---- The default value image and default tag values ----

namespace
{
struct SDefaultReferences
{
	std::vector<uint64> Ids;

	static uint32 ImportIndex (void* User, assets::SAssetId64 Target, assets::EDepFlags /*Flags*/)
	{
		std::vector<uint64>& ids = static_cast<SDefaultReferences*>(User)->Ids;
		const auto found = std::find(ids.begin(), ids.end(), Target.Value);
		if (found != ids.end())
		{
			return static_cast<uint32>(found - ids.begin());
		}
		ids.push_back(Target.Value);
		return static_cast<uint32>(ids.size() - 1u);
	}
};

[[nodiscard]] uint64 ReadSigned (const void* Value, uint32 Bytes) noexcept
{
	switch (Bytes)
	{
	case 1u: { int8 v; std::memcpy(&v, Value, 1u); return static_cast<uint64>(static_cast<int64>(v)); }
	case 2u: { int16 v; std::memcpy(&v, Value, 2u); return static_cast<uint64>(static_cast<int64>(v)); }
	case 4u: { int32 v; std::memcpy(&v, Value, 4u); return static_cast<uint64>(static_cast<int64>(v)); }
	default: { int64 v; std::memcpy(&v, Value, 8u); return static_cast<uint64>(v); }
	}
}

[[nodiscard]] uint64 ReadUnsigned (const void* Value, uint32 Bytes) noexcept
{
	uint64 v = 0u;
	std::memcpy(&v, Value, Bytes > 8u ? 8u : Bytes);
	return v;
}
}

// An instance of a bound struct type built over memory filled with Fill (CRT memory, aligned): a member the default
// constructor leaves alone holds Fill's bytes, never whatever the heap held. Null when out of memory.
void* ConstructFilled (const STypeInfo& Info, uint8 Fill) noexcept
{
	const size_t size = Info.Size == 0u ? 1u : Info.Size;
	void* instance = ::operator new(size, std::align_val_t { Info.Alignment == 0u ? 1u : Info.Alignment }, std::nothrow);
	if (instance != nullptr)
	{
		std::memset(instance, Fill, size);
		Info.Desc->Construct(instance);
	}
	return instance;
}

void DestroyFilled (const STypeInfo& Info, void* Instance) noexcept
{
	if (Info.Desc != nullptr && Info.Desc->Destruct != nullptr)
	{
		Info.Desc->Destruct(Instance);
	}
	::operator delete(Instance, std::align_val_t { Info.Alignment == 0u ? 1u : Info.Alignment });
}

bool CFinalizer::FindHeldReference (TypeId Type, const void* Value, FStringView KeyField, std::vector<FString>& Path,
	uint32 Depth) const
{
	if (Type >= S.TypeCount || Value == nullptr || Depth > MaxWalkDepth)
	{
		return false;
	}
	const STypeInfo& info = Info(Type);
	const SContainerOps* ops = info.bBound && info.Desc != nullptr ? info.Desc->Container : nullptr;
	switch (info.Kind)
	{
	case EKind::AssetRef: case EKind::SoftAssetRef: case EKind::RowRef: case EKind::SoftRowRef:
	{
		// Null is all zero bytes (an asset reference's id, a row reference's table and row ids).
		const uint8* bytes = static_cast<const uint8*>(Value);
		return std::any_of(bytes, bytes + info.Size, [] (uint8 Byte) { return Byte != 0u; });
	}
	case EKind::Struct:
	{
		if (info.Base != InvalidTypeId && FindHeldReference(info.Base, Value, {}, Path, Depth + 1u))
		{
			return true;
		}
		for (const SFieldInfo& field : info.Fields)
		{
			if (HasAnyFlags(field.Flags, EFieldFlags::Transient) || field.Type == InvalidTypeId)
			{
				continue;
			}
			Path.emplace_back(field.Name);
			if (FindHeldReference(field.Type, static_cast<const uint8*>(Value) + field.Offset, field.KeyField, Path, Depth + 1u))
			{
				return true;
			}
			Path.pop_back();
		}
		return false;
	}
	case EKind::Optional:
		return ops != nullptr && ops->GetCount(Value) != 0u
			&& FindHeldReference(info.Element, ops->GetElement(Value, 0u), KeyField, Path, Depth + 1u);
	case EKind::Array:
	{
		if (ops == nullptr)
		{
			return false;
		}
		const SFieldInfo* key = KeyField.IsEmpty() ? nullptr : FindSerializedField(Registry, info.Element, KeyField);
		const uint32 count = ops->GetCount(Value);
		for (uint32 i = 0u; i < count; ++i)
		{
			const void* element = ops->GetElement(Value, i);
			Path.push_back(key != nullptr && Info(key->Type).Kind == EKind::String
				? *reinterpret_cast<const FString*>(static_cast<const uint8*>(element) + key->Offset) : FString::Format("{}", i));
			if (FindHeldReference(info.Element, element, {}, Path, Depth + 1u))
			{
				return true;
			}
			Path.pop_back();
		}
		return false;
	}
	case EKind::StringMap:
	{
		if (ops == nullptr || ops->ForEach == nullptr)
		{
			return false;
		}
		struct SVisit
		{
			const CFinalizer* Finalizer;
			TypeId Element;
			std::vector<FString>* Path;
			uint32 Depth;
			bool bFound = false;
		};
		SVisit visit { this, info.Element, &Path, Depth };
		ops->ForEach(Value, &visit, [] (void* User, FStringView Key, const void* Element)
		{
			SVisit& state = *static_cast<SVisit*>(User);
			if (state.bFound)
			{
				return;
			}
			state.Path->emplace_back(Key);
			state.bFound = state.Finalizer->FindHeldReference(state.Element, Element, {}, *state.Path, state.Depth + 1u);
			if (!state.bFound)
			{
				state.Path->pop_back();
			}
		});
		return visit.bFound;
	}
	default:
		return false;
	}
}

void CFinalizer::DeriveDefaults (TypeId Id)
{
	STypeInfo& info = Info(Id);
	info.DefaultImage = {};
	S.Entries[Id].DefaultsTree.reset();
	const STypeDesc* desc = info.Desc;
	if (desc == nullptr || desc->Construct == nullptr || desc->Destruct == nullptr || info.bRefused)
	{
		return;
	}
	void* instance = ConstructFilled(info, 0x00u);
	if (instance == nullptr)
	{
		return;
	}

	// Decision 7 (M6, §6.4): no reference in a C++ default. References live in documents and tables' Defaults:, which give
	// edges, REF003, DATA005, Unique values and cook dependencies; a default-held id would give none of them.
	if (std::vector<FString> path; FindHeldReference(Id, instance, {}, path, 0u))
	{
		FString joined;
		for (const FString& segment : path)
		{
			if (!joined.IsEmpty())
			{
				joined += '.';
			}
			joined += segment;
		}
		DestroyFilled(info, instance);
		S.Fail("type '{}': field '{}': its C++ default holds a non-null reference; a reference field's C++ default must be "
			"null (M6 decision 7): set the reference in the documents, or in the table's Defaults:, and name assets in code "
			"with FRT_ASSET", info.Name, joined);
		Refuse(Id);
		return;
	}

	std::vector<uint8> image;
	SDefaultReferences referencesSeen;
	const cooked::SReferenceSink sink { &referencesSeen, &SDefaultReferences::ImportIndex };
	if (!cooked::WriteValue(Registry, Id, instance, cooked::EVariant::Cook, sink, image))
	{
		DestroyFilled(info, instance);
		S.Fail("type '{}': its default value cannot be written in the cooked format (a custom type without WriteCooked, or "
			"a container without its ops)", info.Name);
		Refuse(Id);
		return;
	}
#if FRT_BUILD_DEBUG
	// A member the default constructor leaves uninitialized would put whatever the memory held into the image (zeroes
	// above, so every build agrees): built again over 0xFF bytes, the image must not change.
	if (void* other = ConstructFilled(info, 0xFFu); other != nullptr)
	{
		std::vector<uint8> otherImage;
		SDefaultReferences otherReferences;
		const cooked::SReferenceSink otherSink { &otherReferences, &SDefaultReferences::ImportIndex };
		const bool bWritten = cooked::WriteValue(Registry, Id, other, cooked::EVariant::Cook, otherSink, otherImage);
		DestroyFilled(info, other);
		if (!bWritten || otherImage != image)
		{
			S.Fail("type '{}': its default constructor leaves a member uninitialized (the default value depends on the "
				"memory it is built in)", info.Name);
		}
	}
#endif
	// The references the defaults hold, after the image, which numbers them in first-seen order (none since M6 decision 7:
	// the count stays, so the image's format and DefaultsHash do not move).
	const size_t valueBytes = image.size();
	cooked::WriteCount(image, static_cast<uint32>(referencesSeen.Ids.size()));
	for (const uint64 target : referencesSeen.Ids)
	{
		cooked::WriteInteger(image, target, 8u);
	}

	// The C++ defaults as a full tree, every field (Deprecated ones too) and no reference (decision 7 above), for readers on
	// any thread (GetDefaultsTree): gathering, and WriteCookedFromTree on a builder's worker (M6 decision 15). It must say
	// what the instance says: a value its text form cannot hold (an enum value no entry names, flag bits no entry names, a
	// custom value its ops cannot write), or one that does not come back from the text to the same cooked bytes, would make
	// a worker cook other bytes than the typed writer, so the type is refused. Both variants are compared: Cook strips
	// EditorOnly fields (the image above is Cook's), so a field only the Dev variant writes is checked by Dev alone.
	{
		SWalkOptions treeOptions;
		treeOptions.Registry = &Registry;
		SWalkReport treeReport;
		auto tree = std::make_unique<CDataTree>();
		const bool bWritten = WriteDefaultValueTree(Id, instance, *tree, treeOptions, &treeReport);
		std::vector<uint8> devImage;
		SDefaultReferences devReferences;
		const bool bDevImage = cooked::WriteValue(Registry, Id, instance, cooked::EVariant::Dev,
			cooked::SReferenceSink { &devReferences, &SDefaultReferences::ImportIndex }, devImage);
		struct SNoImports final : SCookSink
		{
			uint32 ImportIndex (assets::SAssetId64 /*Target*/, assets::EDepFlags /*Flags*/) override { return cooked::NullImportIndex; }
		};
		SNoImports noImports;
		SWalkReport cookReport;
		std::vector<uint8> fromTree;
		const auto cooksTo = [&] (cooked::EVariant Variant, std::span<const uint8> Expected)
		{
			fromTree.clear();
			cookReport = {};
			return detail::WriteCookedFromDefaults(Id, tree->GetRoot(), {}, noImports, fromTree, Variant, treeOptions, &cookReport)
				&& std::ranges::equal(fromTree, Expected);
		};
		const bool bCook = bWritten && !tree->IsEmpty() && cooksTo(cooked::EVariant::Cook, std::span<const uint8>(image.data(), valueBytes));
		const bool bDev = bCook && bDevImage && cooksTo(cooked::EVariant::Dev, devImage);
		if (!bDev)
		{
			// The report of the step that failed: the tree's write, a cook, or none when the Dev write itself failed.
			const SWalkReport& report = !bWritten ? treeReport : cookReport;
			const SDiagnostic* first = report.Diagnostics.empty() || (bCook && !bDevImage) ? nullptr : &report.Diagnostics.front();
			DestroyFilled(info, instance);
			S.Fail("type '{}': its C++ default value has no faithful text form{} ({}{}{}): the defaults tree workers cook from "
				"would differ from the instance (M6 decision 15)", info.Name,
				bCook ? FStringView(" in the dev variant, which keeps EditorOnly fields") : FStringView(),
				first != nullptr ? first->FieldPath.View() : FStringView(),
				first != nullptr && !first->FieldPath.IsEmpty() ? FStringView(": ") : FStringView(),
				first != nullptr ? first->Message.View()
					: bCook && !bDevImage ? FStringView("its default value cannot be written in the dev variant")
					: FStringView("its text cooks to other bytes, as a null reference in an engaged optional or a string-map entry does: "
						"written ~, read as absent"));
			Refuse(Id);
			return;
		}
		S.Entries[Id].DefaultsTree = std::move(tree);
	}

	// Default tag values: a scalar path's value in the default instance.
	bool bFull = false;
	for (const STagKeyInfo& constKey : info.TagKeys)
	{
		STagKeyInfo& key = const_cast<STagKeyInfo&>(constKey);
		if (key.FieldPath.empty() || HasAnyFlags(key.Flags, assets::ETagFlags::MultiValue))
		{
			continue;
		}
		const uint8* value = static_cast<const uint8*>(instance);
		TypeId type = Id;
		bool bPresent = true;
		for (const uint16 step : key.FieldPath)
		{
			if (step == BaseStep)
			{
				type = Info(type).Base;
				continue;
			}
			const SFieldInfo& field = Info(type).Fields[step];
			value += field.Offset;
			type = field.Type;
			while (Info(type).Kind == EKind::Optional)
			{
				const STypeInfo& optional = Info(type);
				const SContainerOps* ops = optional.Desc != nullptr ? optional.Desc->Container : nullptr;
				if (ops == nullptr || ops->GetCount(value) == 0u)
				{
					bPresent = false;
					break;
				}
				value = static_cast<const uint8*>(ops->GetElement(value, 0u));
				type = optional.Element;
			}
			if (!bPresent)
			{
				break;
			}
		}
		if (!bPresent)
		{
			continue;
		}
		const STypeInfo& leaf = Info(type);
		switch (leaf.Kind)
		{
		case EKind::Bool:
			key.DefaultBits = *value != 0u ? 1u : 0u;
			key.bHasDefault = true;
			break;
		case EKind::Int8: case EKind::Int16: case EKind::Int32: case EKind::Int64:
			key.DefaultBits = ReadSigned(value, leaf.Size);
			key.bHasDefault = true;
			break;
		case EKind::UInt8: case EKind::UInt16: case EKind::UInt32: case EKind::UInt64:
			key.DefaultBits = ReadUnsigned(value, leaf.Size);
			key.bHasDefault = true;
			break;
		case EKind::Float:
		{
			float v;
			std::memcpy(&v, value, sizeof(v));
			key.DefaultBits = std::bit_cast<uint64>(static_cast<double>(v));
			key.bHasDefault = true;
			break;
		}
		case EKind::Double:
			std::memcpy(&key.DefaultBits, value, sizeof(double));
			key.bHasDefault = true;
			break;
		case EKind::Enum:
			key.DefaultBits = leaf.bEnumSigned ? ReadSigned(value, leaf.EnumUnderlyingSize)
				: ReadUnsigned(value, leaf.EnumUnderlyingSize);
			key.bHasDefault = true;
			break;
		case EKind::String:
		{
			// An empty string is no value (as Required reads it).
			const FString& text = *reinterpret_cast<const FString*>(value);
			if (!text.IsEmpty() && text.Len() <= MaxDefaultText)
			{
				key.DefaultText = S.Intern(text.View(), &bFull);
				key.bHasDefault = !key.DefaultText.IsEmpty();
			}
			break;
		}
		case EKind::AssetRef: case EKind::SoftAssetRef:
		{
			const uint64 target = ReadUnsigned(value, 8u);
			key.DefaultBits = target;
			key.bHasDefault = target != 0u;
			break;
		}
		case EKind::Custom:
		{
			const SCustomOps* ops = leaf.Desc != nullptr ? leaf.Desc->Custom : nullptr;
			SComputedValue tag;
			if (ops != nullptr && ops->GetTag != nullptr && ops->GetTag(value, tag))
			{
				if (key.Type == assets::ETagType::String || key.Type == assets::ETagType::Name)
				{
					if (!tag.Text.IsEmpty() && tag.Text.Len() <= MaxDefaultText)
					{
						key.DefaultText = S.Intern(tag.Text.View(), &bFull);
						key.bHasDefault = !key.DefaultText.IsEmpty();
					}
				}
				else
				{
					key.DefaultBits = tag.Bits;
					key.bHasDefault = true;
				}
			}
			break;
		}
		default:
			break;   // a row reference's 16 bytes are no scalar tag default in M5
		}
	}

	DestroyFilled(info, instance);

	uint8* bytes = S.DefaultBytes.Take(S.Entries[Id].DefaultImageSlots, static_cast<uint32>(image.size()));
	if ((bytes == nullptr && !image.empty()) || bFull)
	{
		S.Fail("type '{}': the default image table or NAMES is full", info.Name);
		Refuse(Id);
		return;
	}
	std::copy(image.begin(), image.end(), bytes);
	info.DefaultImage = std::span<const uint8>(bytes, image.size());
}
}


// ---- CTypeRegistry ----

CTypeRegistry& CTypeRegistry::Get ()
{
	// One instance, and because this function is exported from Core every module resolves to the same object. Safe as a
	// plain static: its storage is the CRT heap's, never the engine pool's.
	static CTypeRegistry instance;
	return instance;
}

CTypeRegistry::CTypeRegistry () noexcept
	: CTypeRegistry(SLimits {})
{}

CTypeRegistry::CTypeRegistry (const SLimits& Limits) noexcept
	: Storage(new (std::nothrow) SStorage(Limits))
{
	frt_assert(Storage != nullptr && Storage->IsUsable());
}

CTypeRegistry::~CTypeRegistry ()
{
	if (Storage == nullptr)
	{
		return;
	}
	for (uint32 i = 0u; i < Storage->TypeCount; ++i)
	{
		Storage->DestroyDefaultInstance(static_cast<TypeId>(i));
	}
}

uint32 CTypeRegistry::FindOrAddModule (const SRegisterContext& Context, bool bCore)
{
	SStorage& s = *Storage;
	uint32 free = InvalidIndex;
	for (uint32 i = 0u; i < s.Modules.Count; ++i)
	{
		SModule& module = s.Modules.Items[i];
		if (!module.bInUse)
		{
			free = free == InvalidIndex ? i : free;
			continue;
		}
		const bool bSame = bCore ? module.bCore : (!module.bCore && module.Image.Begin == Context.Image.Begin
			&& module.Image.End == Context.Image.End && module.Name == Context.ModuleName);
		if (bSame)
		{
			module.CodeStamp = bCore ? platform::SCodeStamp {} : Context.CodeStamp;
			return i;
		}
	}
	SModule* module = free != InvalidIndex ? &s.Modules.Items[free] : s.Modules.Allocate(1u);
	if (module == nullptr)
	{
		s.Fail("module '{}': the registry's module table is full ({} modules)", Context.ModuleName, s.Modules.Capacity);
		return InvalidIndex;
	}
	bool bFull = false;
	*module = SModule {};
	module->Name = s.Intern(bCore ? FStringView(CoreModuleName)
		: (Context.ModuleName.IsEmpty() ? FStringView("module") : Context.ModuleName), &bFull);
	module->Image = bCore ? platform::SModuleImage {} : Context.Image;
	module->CodeStamp = bCore ? platform::SCodeStamp {} : Context.CodeStamp;
	module->bCore = bCore;
	module->bInUse = !bFull;
	if (bFull)
	{
		s.Fail("module '{}': NAMES is full", Context.ModuleName);
		return InvalidIndex;
	}
	return static_cast<uint32>(module - s.Modules.Items.get());
}

TypeId CTypeRegistry::Register (const STypeDesc& Desc, const SRegisterContext& Context)
{
	const uint32 module = FindOrAddModule(Context, false);
	return module == InvalidIndex ? InvalidTypeId : RegisterDescriptor(Desc, module, 0u);
}

TypeId CTypeRegistry::RegisterCore (const STypeDesc& Desc)
{
	const uint32 module = FindOrAddModule(SRegisterContext {}, true);
	return module == InvalidIndex ? InvalidTypeId : RegisterDescriptor(Desc, module, 0u);
}

TypeId CTypeRegistry::RegisterDescriptor (const STypeDesc& Desc, uint32 Module, uint32 Depth)
{
	SStorage& s = *Storage;
	// ReflectLayoutVersion guards a descriptor layout change within one ABI version (the KeyField amendment kept
	// FRT_GAME_API_VERSION 8 and moved SFieldDesc to layout 2): a module built before it passes the ABI check, so it is
	// refused here, in every configuration, before any Fields entry is read with the wrong stride. LayoutVersion and Name
	// lead STypeDesc in every layout.
	if (Desc.LayoutVersion != ReflectLayoutVersion)
	{
		s.Fail("type '{}': built against descriptor layout {} (this engine: {}): rebuild the module", Desc.Name,
			Desc.LayoutVersion, ReflectLayoutVersion);
		return InvalidTypeId;
	}
	if (Depth > MaxRegisterDepth)
	{
		s.Fail("type '{}': descriptors nest deeper than {} levels", Desc.Name, MaxRegisterDepth);
		return InvalidTypeId;
	}
	if (IsReservedKind(Desc.Kind))
	{
		s.Fail("type '{}': kind {} is reserved for the gameplay milestone and not supported in this version (it has no "
			"text, cooked or tag form yet)", Desc.Name, enum_::ToString(Desc.Kind));
		return InvalidTypeId;
	}
	if (!IsSupportedKind(Desc.Kind))
	{
		s.Fail("type '{}': kind {} is not supported in this version (it has no text, cooked or tag form yet)", Desc.Name,
			static_cast<uint32>(Desc.Kind));
		return InvalidTypeId;
	}

	// The name: its own, or its kind's and element's (containers) or target's (references).
	// Written into a buffer on the stack: registration allocates nothing but on its error path.
	char synthesizedBuffer[2u * (MaxNameLength + 1u)];
	FStringView synthesized;
	TypeId element = InvalidTypeId;
	if (detail::IsContainerKind(Desc.Kind))
	{
		if (Desc.Element == nullptr || Desc.Container == nullptr)
		{
			s.Fail("a {} descriptor without its element type or container ops", GetContainerPrefix(Desc.Kind));
			return InvalidTypeId;
		}
		element = RegisterDescriptor(*Desc.Element, Module, Depth + 1u);
		if (element == InvalidTypeId)
		{
			return InvalidTypeId;
		}
		synthesized = ComposeName(synthesizedBuffer, GetContainerPrefix(Desc.Kind), s.Types[element].Name);
	}
	else if (IsReferenceKind(Desc.Kind))
	{
		if (!IsValidTypeName(Desc.TargetTypeName))
		{
			s.Fail("a {} descriptor whose target '{}' is not a type name", GetContainerPrefix(Desc.Kind), Desc.TargetTypeName);
			return InvalidTypeId;
		}
		synthesized = ComposeName(synthesizedBuffer, GetContainerPrefix(Desc.Kind), Desc.TargetTypeName);
	}
	const FStringView name = synthesized.IsEmpty() ? FStringView(Desc.Name) : synthesized;
	if (name.Len() > MaxNameLength)
	{
		s.Fail("type '{}': the name is longer than {} bytes", name, MaxNameLength);
		return InvalidTypeId;
	}
	if (synthesized.IsEmpty() && !IsValidTypeName(name))
	{
		s.Fail("type '{}': not a type name ([A-Za-z_][A-Za-z0-9_.-]*; FRT_TRANSIENT members are never registered)", name);
		return InvalidTypeId;
	}

	// Registered already: the first registrant wins.
	TypeId id = s.LookupExact(name);
	if (id != InvalidTypeId && s.Types[id].bBound)
	{
		const uint64 fingerprint = ComputeFingerprint(Desc);
		if (s.Entries[id].Fingerprint != fingerprint)
		{
			log::Write(LogCategory, log::ELevel::Warning, FString::Format("type '{}': a second registrant describes another "
				"schema under the same name; the first one's is kept", name).View());
#if FRT_BUILD_DEBUG
			frt_assert(s.Entries[id].Fingerprint == fingerprint);
#endif
		}
		return id;
	}
	// A released type of this name, or of one of its former names, is rebound: the same TypeId, the new layout. So is a
	// released type that was renamed from this name (un-renaming: TestGame.Blaster, FormerTypeNames TestGame.Weapon,
	// released; TestGame.Weapon registers again and takes its TypeId back, so records and tables keep their numbers).
	bool bRenamed = false;
	FStringView unrenamedFrom;
	if (id == InvalidTypeId)
	{
		for (const FStringLiteral& former : Desc.FormerTypeNames)
		{
			const TypeId formerId = s.LookupExact(former);
			if (formerId != InvalidTypeId && !s.Types[formerId].bBound)
			{
				id = formerId;
				bRenamed = true;
				break;
			}
		}
	}
	if (id == InvalidTypeId && synthesized.IsEmpty())
	{
		for (uint32 i = 0u; i < s.TypeCount && id == InvalidTypeId; ++i)
		{
			if (s.Types[i].bBound || s.Types[i].bRefused)
			{
				continue;
			}
			for (const FStringView former : s.Types[i].FormerTypeNames)
			{
				if (former == name)
				{
					id = static_cast<TypeId>(i);
					bRenamed = true;
					// Should that type's own name register in this session too, it gets this TypeId back at Finalize.
					unrenamedFrom = s.Types[i].Name;
					break;
				}
			}
		}
	}
	// Both names live at once: a bound type lists this name as a former one, or this type lists a bound type's name. Both
	// register (each its own TypeId); a document naming either binds to the type of that exact name (Find), and the
	// redirect through the former name is shadowed until one of them goes.
	{
		for (uint32 i = 0u; i < s.TypeCount; ++i)
		{
			const STypeInfo& other = s.Types[i];
			if (!other.bBound || static_cast<TypeId>(i) == id)
			{
				continue;
			}
			bool bConflict = false;
			for (const FStringView former : other.FormerTypeNames)
			{
				bConflict = bConflict || former == name;
			}
			for (const FStringLiteral& former : Desc.FormerTypeNames)
			{
				bConflict = bConflict || FStringView(former) == other.Name;
			}
			if (bConflict)
			{
				log::Write(LogCategory, log::ELevel::Warning, FString::Format("type '{}' and type '{}' are both registered "
					"while one lists the other's name in its FormerTypeNames: documents naming either bind to the type of "
					"that exact name, and the former name redirects nothing until one of them is removed", name,
					other.Name).View());
			}
		}
	}
	const bool bNew = id == InvalidTypeId;
	if (bNew)
	{
		if (s.TypeCount >= s.Limits.MaxTypes)
		{
			s.Fail("type '{}': the registry holds {} types already (its capacity)", name, s.Limits.MaxTypes);
			return InvalidTypeId;
		}
		id = static_cast<TypeId>(s.TypeCount++);
	}

	STypeInfo& info = s.Types[id];
	SEntry& entry = s.Entries[id];
	const SModule& module = s.Modules.Items[Module];
	const auto refuse = [&info, &entry] () -> TypeId
	{
		info.bRefused = true;
		info.bBound = false;
		info.Desc = nullptr;
		entry.bDirty = false;
		return InvalidTypeId;
	};

	bool bFull = false;
	const FStringView storedName = s.Intern(name, &bFull);
	if (bFull)
	{
		s.Fail("type '{}': NAMES is full ({} bytes)", name, s.NameBytes.Capacity);
		if (bNew)
		{
			--s.TypeCount;
			return InvalidTypeId;
		}
		return refuse();
	}
	// The schema record stays until Finalize derives the new one (which keeps it as PreviousSchema).
	const SSchemaRecord schema = bNew ? SSchemaRecord {} : info.Schema;
	info = STypeInfo {};
	info.Schema = schema;
	info.Name = storedName;
	info.Id = id;
	info.Kind = Desc.Kind;
	info.Role = Desc.Role;
	info.Version = Desc.Version;
	info.Size = Desc.Size;
	info.Alignment = Desc.Alignment;
	info.Flags = Desc.Flags;
	info.PrimaryAlias = s.Intern(Desc.PrimaryAlias, &bFull);
	info.Module = module.Name;
	info.Element = element;
	info.bCore = module.bCore;
	info.Desc = &Desc;
	info.bBound = true;
	entry.Module = Module;
	entry.Fingerprint = ComputeFingerprint(Desc);
	entry.UnrenamedFrom = unrenamedFrom;
	entry.bDirty = true;
	if (bNew)
	{
		s.InsertName(info.Name, id);
	}
	else if (bRenamed)
	{
		s.RebuildNameIndex();
	}

	// The shape a descriptor of each kind must have: the walkers copy a scalar's, enum's or reference's bytes by the size
	// the descriptor states, so a size that is not the kind's own is refused here, not trusted there.
	const auto isMalformed = [&Desc] () noexcept
	{
		switch (Desc.Kind)
		{
		case EKind::Struct:
			return Desc.Size == 0u || Desc.Alignment == 0u;
		case EKind::Enum: case EKind::Flags:
		{
			const uint32 underlying = Desc.Enum != nullptr ? Desc.Enum->UnderlyingSize : 0u;
			return (underlying != 1u && underlying != 2u && underlying != 4u && underlying != 8u) || Desc.Size != underlying
				|| Desc.Alignment == 0u || Desc.Alignment > underlying;
		}
		case EKind::AssetRef: case EKind::SoftAssetRef:
			return Desc.Size != 8u || Desc.Alignment == 0u;
		case EKind::RowRef: case EKind::SoftRowRef:
			return Desc.Size != 16u || Desc.Alignment == 0u;
		case EKind::Custom:
			return Desc.Custom == nullptr || Desc.Size == 0u || Desc.Alignment == 0u;
		default:
			if (IsScalarKind(Desc.Kind))
			{
				const STypeDesc* scalar = GetScalarTypeDesc(Desc.Kind);
				return scalar == nullptr || Desc.Size != scalar->Size || Desc.Alignment != scalar->Alignment;
			}
			return false;
		}
	};
	if (isMalformed())
	{
		s.Fail("type '{}': a malformed {} descriptor (its size or alignment is not its kind's, or its enum table or custom "
			"ops are missing)", name, enum_::ToString(Desc.Kind));
		return refuse();
	}

	// Decision 17: Core's types declare no functions in M5, so a Core.dll rebuild re-gathers nothing.
	if (module.bCore)
	{
		bool bFunctions = !Desc.Upgrades.empty() || !Desc.ComputedTags.empty() || Desc.ValidateObject != nullptr;
#if FRT_WITH_EDITOR_DATA
		for (const SFieldDesc& field : Desc.Fields)
		{
			bFunctions = bFunctions || (field.Meta != nullptr && field.Meta->Validate != nullptr);
		}
#endif
		if (bFunctions)
		{
			s.Fail("type '{}': a Core type declares upgraders, computed tags or validators (M5 decision 17)", name);
			frt_assert(!bFunctions);
			return refuse();
		}
	}

	const uint32 formerTypeNameCount = static_cast<uint32>(Desc.FormerTypeNames.size());
	FStringView* formerTypeNameSlots = s.NameLists.Take(entry.FormerTypeNameSlots, formerTypeNameCount);
	if ((formerTypeNameSlots == nullptr && formerTypeNameCount != 0u)
		|| !s.CopyNames(Desc.FormerTypeNames, formerTypeNameSlots, info.FormerTypeNames))
	{
		s.Fail("type '{}': the name-list table or NAMES is full", name);
		return refuse();
	}
	for (const FStringView former : info.FormerTypeNames)
	{
		if (!IsValidTypeName(former) || former == info.Name)
		{
			s.Fail("type '{}': former type name '{}' is not a type name, or is its own name", name, former);
			return refuse();
		}
	}
	// Only a document type's upgraders run (RunUpgraders: the document type's, or a table's row type's, over the whole
	// tree), so a version on any other role would excuse a schema-lock change whose files nothing converts. Two roles are
	// reserved rather than closed: Component until the gameplay milestone gives component maps their own upgraders
	// ([G7]), and ImporterSettings until settings upgraders run on a .meta's Settings, driven by its SettingsVersion
	// (§3.2, §7.5; M5 only reads and keeps that number).
	if ((Desc.Version > 1u || !Desc.Upgrades.empty()) && Desc.Role != ETypeRole::DataAsset && Desc.Role != ETypeRole::TableRow)
	{
		const bool bReserved = Desc.Role == ETypeRole::Component || Desc.Role == ETypeRole::ImporterSettings;
		s.Fail("type '{}': a {} type declares meta::Version({}){}, but only a DataAsset's or TableRow's upgraders run{}",
			name, enum_::ToString(Desc.Role), Desc.Version, Desc.Upgrades.empty() ? "" : " or meta::Upgrade",
			bReserved ? (Desc.Role == ETypeRole::Component
				? FStringView(" in this version: component upgraders wait for the gameplay milestone")
				: FStringView(" in this version: settings upgraders (a .meta's SettingsVersion) wait for a later milestone"))
			: FStringView(": convert its data with the meta::Version and meta::Upgrade of the document types that hold it"));
		return refuse();
	}
	if (!Desc.Upgrades.empty())
	{
		uint32* versions = s.Versions.Take(entry.VersionSlots, static_cast<uint32>(Desc.Upgrades.size()));
		if (versions == nullptr)
		{
			s.Fail("type '{}': the upgrader table is full", name);
			return refuse();
		}
		for (size_t i = 0u; i < Desc.Upgrades.size(); ++i)
		{
			if (Desc.Upgrades[i].Upgrade == nullptr || Desc.Upgrades[i].FromVersion >= Desc.Version)
			{
				s.Fail("type '{}': upgrader {} has no function, or upgrades from version {} of a version-{} type", name, i,
					Desc.Upgrades[i].FromVersion, Desc.Version);
				return refuse();
			}
			versions[i] = Desc.Upgrades[i].FromVersion;
		}
		info.UpgradeVersions = std::span<const uint32>(versions, Desc.Upgrades.size());
	}

	if (Desc.Enum != nullptr && (Desc.Kind == EKind::Enum || Desc.Kind == EKind::Flags))
	{
		// An entry's former names (M6 decision 8) name it to every enum text reader, so none may be empty, its own name or
		// another entry's name or former name: a text would mean two entries (an entry's own name would also always win).
		const std::span<const SEnumEntry> descEntries = Desc.Enum->Entries;
		uint32 formerNameCount = 0u;
		for (size_t i = 0u; i < descEntries.size(); ++i)
		{
			formerNameCount += static_cast<uint32>(descEntries[i].FormerNames.size());
			for (const FStringLiteral& former : descEntries[i].FormerNames)
			{
				bool bClash = former.IsEmpty();
				for (size_t j = 0u; j < descEntries.size() && !bClash; ++j)
				{
					bClash = FStringView(descEntries[j].Name) == FStringView(former);
					for (size_t k = 0u; j != i && k < descEntries[j].FormerNames.size() && !bClash; ++k)
					{
						bClash = FStringView(descEntries[j].FormerNames[k]) == FStringView(former);
					}
				}
				for (const FStringLiteral& other : descEntries[i].FormerNames)
				{
					bClash = bClash || (&other != &former && FStringView(other) == FStringView(former));
				}
				if (bClash)
				{
					s.Fail("type '{}': enum entry '{}': former name '{}' is empty, or names another entry or an entry's former name",
						name, FStringView(descEntries[i].Name), FStringView(former));
					return refuse();
				}
			}
		}
		SEnumEntryInfo* entries = s.EnumEntries.Take(entry.EnumEntrySlots, static_cast<uint32>(descEntries.size()));
		if (entries == nullptr && !descEntries.empty())
		{
			s.Fail("type '{}': the enum entry table is full ({} entries)", name, s.EnumEntries.Capacity);
			return refuse();
		}
		FStringView* formerNames = s.NameLists.Take(entry.EnumFormerNameSlots, formerNameCount);
		if (formerNames == nullptr && formerNameCount != 0u)
		{
			s.Fail("type '{}': the name-list table is full ({} names)", name, s.NameLists.Capacity);
			return refuse();
		}
		uint32 formerNameCursor = 0u;
		for (size_t i = 0u; i < descEntries.size(); ++i)
		{
			entries[i].Name = s.Intern(descEntries[i].Name, &bFull);
			entries[i].Value = descEntries[i].Value;
			if (!s.CopyNames(descEntries[i].FormerNames, formerNames + formerNameCursor, entries[i].FormerNames))
			{
				bFull = true;
			}
			formerNameCursor += static_cast<uint32>(descEntries[i].FormerNames.size());
		}
		info.EnumEntries = std::span<const SEnumEntryInfo>(entries, Desc.Enum->Entries.size());
		info.EnumUnderlyingSize = Desc.Enum->UnderlyingSize;
		info.bEnumSigned = Desc.Enum->bSigned;
	}

	if (!Desc.ComputedTags.empty())
	{
		SComputedTagInfo* tags = s.ComputedTags.Take(entry.ComputedTagSlots, static_cast<uint32>(Desc.ComputedTags.size()));
		if (tags == nullptr)
		{
			s.Fail("type '{}': the computed tag table is full", name);
			return refuse();
		}
		for (size_t i = 0u; i < Desc.ComputedTags.size(); ++i)
		{
			const SComputedTagDesc& tag = Desc.ComputedTags[i];
			if (tag.Result == nullptr || tag.Compute == nullptr || !IsValidFieldName(tag.Key))
			{
				s.Fail("type '{}': computed tag {} ('{}') has no result type or function, or its key is not a name", name, i,
					tag.Key);
				return refuse();
			}
			const TypeId result = RegisterDescriptor(*tag.Result, Module, Depth + 1u);
			if (result == InvalidTypeId)
			{
				s.Fail("type '{}': computed tag '{}': its result type was refused", name, tag.Key);
				return refuse();
			}
			tags[i].Key = s.Intern(tag.Key, &bFull);
			tags[i].Result = result;
			tags[i].Flags = tag.Flags;
			tags[i].Unit = s.Intern(tag.Unit, &bFull);
		}
		info.ComputedTags = std::span<const SComputedTagInfo>(tags, Desc.ComputedTags.size());
	}

	if (!Desc.Fields.empty())
	{
		if (Desc.Kind != EKind::Struct)
		{
			s.Fail("type '{}': a {} descriptor with fields", name, enum_::ToString(Desc.Kind));
			return refuse();
		}
		// Names: valid, unique among the fields and their former names; no data asset field serialized as `base`.
		for (size_t i = 0u; i < Desc.Fields.size(); ++i)
		{
			const SFieldDesc& field = Desc.Fields[i];
			const FStringView fieldName = field.Name;
			if (!IsValidFieldName(fieldName) || field.Type == nullptr)
			{
				s.Fail("type '{}': field {} ('{}') has no type, or its name is not a field name ([A-Za-z_][A-Za-z0-9_]*)",
					name, i, fieldName);
				return refuse();
			}
			if (field.Offset > Desc.Size || field.Type->Size > Desc.Size - field.Offset)
			{
				s.Fail("type '{}': field '{}' lies outside the struct", name, fieldName);
				return refuse();
			}
			// (Finalize checks the base chain too, once bases are resolved.)
			bool bBaseName = fieldName == "base";
			for (const FStringLiteral& former : field.FormerNames)
			{
				bBaseName = bBaseName || FStringView(former) == "base";
			}
			if (Desc.Role == ETypeRole::DataAsset && bBaseName && !HasAnyFlags(field.Flags, EFieldFlags::Transient))
			{
				s.Fail("type '{}': field '{}': a data asset field cannot be serialized as 'base', the inheritance key (§6.4), "
					"not even as a former name", name, fieldName);
				return refuse();
			}
			bool bClash = false;
			for (const FStringLiteral& former : field.FormerNames)
			{
				bClash = bClash || !IsValidFieldName(former) || FStringView(former) == fieldName;
			}
			for (size_t j = 0u; j < i && !bClash; ++j)
			{
				const SFieldDesc& other = Desc.Fields[j];
				bClash = FStringView(other.Name) == fieldName;
				for (const FStringLiteral& otherFormer : other.FormerNames)
				{
					bClash = bClash || FStringView(otherFormer) == fieldName;
					for (const FStringLiteral& former : field.FormerNames)
					{
						bClash = bClash || FStringView(former) == FStringView(otherFormer);
					}
				}
				for (const FStringLiteral& former : field.FormerNames)
				{
					bClash = bClash || FStringView(former) == FStringView(other.Name);
				}
			}
			if (bClash)
			{
				s.Fail("type '{}': field '{}' clashes with another field's name or former name", name, fieldName);
				return refuse();
			}
		}

		// Storage: the entry's own slots when they are large enough (a rebind), else new ones.
		SFieldInfo* fields = s.Fields.Take(entry.FieldSlots, static_cast<uint32>(Desc.Fields.size()));
		if (fields == nullptr)
		{
			s.Fail("type '{}': the field table is full ({} fields)", name, s.Fields.Capacity);
			return refuse();
		}
		uint32 formerNameCount = 0u;
		for (const SFieldDesc& field : Desc.Fields)
		{
			formerNameCount += static_cast<uint32>(field.FormerNames.size());
		}
		FStringView* formerNames = s.NameLists.Take(entry.FieldFormerNameSlots, formerNameCount);
		if (formerNames == nullptr && formerNameCount != 0u)
		{
			s.Fail("type '{}': the name-list table is full", name);
			return refuse();
		}
		uint32 formerNameCursor = 0u;
		for (size_t i = 0u; i < Desc.Fields.size(); ++i)
		{
			const SFieldDesc& field = Desc.Fields[i];
			SFieldInfo& out = fields[i];
			out = SFieldInfo {};
			out.Name = s.Intern(field.Name, &bFull);
			out.Offset = field.Offset;
			out.Size = field.Type->Size;
			out.Flags = field.Flags;
			out.Bundle = s.Intern(field.Bundle, &bFull);
			if (!s.CopyNames(field.FormerNames, formerNames + formerNameCursor, out.FormerNames))
			{
				bFull = true;
			}
			formerNameCursor += static_cast<uint32>(field.FormerNames.size());
			out.KeyField = s.Intern(field.KeyField, &bFull);
		}
		info.Fields = std::span<const SFieldInfo>(fields, Desc.Fields.size());
		// The field types after the copies, so a type that reaches itself (an array of itself) finds its own entry.
		for (size_t i = 0u; i < Desc.Fields.size(); ++i)
		{
			const SFieldDesc& field = Desc.Fields[i];
			if (HasAnyFlags(field.Flags, EFieldFlags::Transient))
			{
				continue;
			}
			// A reserved kind, held directly or as a container's element: refused here, so the message names the
			// type and the field (a nested struct's own field is named when that struct registers).
			const STypeDesc* held = field.Type;
			for (uint32 level = 0u; held != nullptr && detail::IsContainerKind(held->Kind) && level <= MaxRegisterDepth; ++level)
			{
				held = held->Element;
			}
			if (held != nullptr && IsReservedKind(held->Kind))
			{
				s.Fail("type '{}': field '{}': kind {} is reserved for the gameplay milestone and cannot be registered in "
					"this version", name, FStringView(field.Name), enum_::ToString(held->Kind));
				return refuse();
			}
			const TypeId fieldType = RegisterDescriptor(*field.Type, Module, Depth + 1u);
			if (fieldType == InvalidTypeId)
			{
				s.Fail("type '{}': field '{}': its type was refused", name, FStringView(field.Name));
				return refuse();
			}
			fields[i].Type = fieldType;
		}
	}
	if (bFull)
	{
		s.Fail("type '{}': NAMES or the name-list table is full", name);
		return refuse();
	}
	return id;
}

void CTypeRegistry::Finalize ()
{
	CFinalizer(*this, *Storage).Run();
}

STypeLookup CTypeRegistry::Find (FStringView Name) const noexcept
{
	const SStorage& s = *Storage;
	if (Name.IsEmpty())
	{
		return {};
	}
	// A bound type of that name; else a bound type that was renamed from it; else the released stub of that name; else a
	// released type renamed from it. A stub left by an older registration of the name never hides the live redirect.
	const TypeId exact = s.LookupExact(Name);
	if (exact != InvalidTypeId && s.Types[exact].bBound)
	{
		return { exact, false };
	}
	TypeId released = InvalidTypeId;
	for (uint32 i = 0u; i < s.TypeCount; ++i)
	{
		for (const FStringView former : s.Types[i].FormerTypeNames)
		{
			if (former == Name)
			{
				if (s.Types[i].bBound)
				{
					return { static_cast<TypeId>(i), true };
				}
				released = released == InvalidTypeId ? static_cast<TypeId>(i) : released;
			}
		}
	}
	if (exact != InvalidTypeId)
	{
		return { exact, false };
	}
	return { released, released != InvalidTypeId };
}

const STypeInfo* CTypeRegistry::Get (TypeId Type) const noexcept
{
	return Type < Storage->TypeCount ? &Storage->Types[Type] : nullptr;
}

bool CTypeRegistry::IsBound (TypeId Type) const noexcept
{
	return Type < Storage->TypeCount && Storage->Types[Type].bBound;
}

uint32 CTypeRegistry::GetCount () const noexcept
{
	return Storage->TypeCount;
}

HDataNode CTypeRegistry::GetDefaultsTree (TypeId Type) const noexcept
{
	const SStorage& s = *Storage;
	if (Type >= s.TypeCount || !s.Types[Type].bFinalized || s.Entries[Type].DefaultsTree == nullptr)
	{
		return {};
	}
	return s.Entries[Type].DefaultsTree->GetRoot();
}

const void* CTypeRegistry::GetDefaultInstance (TypeId Type)
{
	SStorage& s = *Storage;
	if (!IsBound(Type))
	{
		return nullptr;
	}
	SEntry& entry = s.Entries[Type];
	if (entry.DefaultInstance == nullptr)
	{
		const STypeInfo& info = s.Types[Type];
		if (info.Desc == nullptr || info.Desc->Construct == nullptr)
		{
			return nullptr;
		}
		// Zeroed first, as for the default image: a member the constructor leaves alone reads as zero, not as heap bytes.
		void* instance = ConstructFilled(info, 0x00u);
		if (instance == nullptr)
		{
			return nullptr;
		}
		entry.DefaultInstance = instance;
	}
	return entry.DefaultInstance;
}

void CTypeRegistry::ReleaseModule (const platform::SModuleImage& Image)
{
	SStorage& s = *Storage;
	if (Image.Begin == nullptr && Image.End == nullptr)
	{
		return;
	}
	std::vector<uint8> modules(s.Modules.Count, 0u);
	for (uint32 i = 0u; i < s.Modules.Count; ++i)
	{
		const SModule& module = s.Modules.Items[i];
		modules[i] = module.bInUse && !module.bCore && module.Image.Begin == Image.Begin && module.Image.End == Image.End
			? 1u : 0u;
	}
	for (uint32 i = 0u; i < s.TypeCount; ++i)
	{
		STypeInfo& info = s.Types[i];
		SEntry& entry = s.Entries[i];
		if (!info.bBound || info.bCore)
		{
			continue;
		}
		const bool bModule = entry.Module < s.Modules.Count && modules[entry.Module] != 0u;
		if (!bModule && !Image.Contains(info.Desc))
		{
			continue;
		}
		s.DestroyDefaultInstance(static_cast<TypeId>(i));
		info.Desc = nullptr;
		info.bBound = false;
		entry.bDirty = false;
		entry.Module = InvalidIndex;
	}
	for (uint32 i = 0u; i < s.Modules.Count; ++i)
	{
		if (modules[i] != 0u)
		{
			s.Modules.Items[i] = SModule {};
		}
	}

	// A type of the released module that another live module uses too (a container or reference both name, a struct both
	// define) was the first registrant's, so it just became a stub under a type that is still bound. The user rebinds it
	// at once with its own image's copy of the descriptor (the same name, so the same TypeId), and owns it from now on.
	bool bRebound = false;
	for (bool bChanged = true; bChanged;)
	{
		bChanged = false;
		for (uint32 i = 0u; i < s.TypeCount; ++i)
		{
			const STypeInfo& user = s.Types[i];
			const uint32 module = s.Entries[i].Module;
			if (!user.bBound || user.bCore || user.Desc == nullptr || module >= s.Modules.Count)
			{
				continue;
			}
			const STypeDesc& desc = *user.Desc;
			const auto rebind = [&] (TypeId Used, const STypeDesc* Copy)
			{
				if (Used == InvalidTypeId || Copy == nullptr || s.Types[Used].bBound || s.Types[Used].bRefused)
				{
					return;
				}
				if (RegisterDescriptor(*Copy, module, 0u) == Used)
				{
					bRebound = true;
					bChanged = true;
				}
			};
			if (detail::IsContainerKind(user.Kind))
			{
				rebind(user.Element, desc.Element);
			}
			for (size_t f = 0u; f < user.Fields.size() && f < desc.Fields.size(); ++f)
			{
				if (!HasAnyFlags(user.Fields[f].Flags, EFieldFlags::Transient))
				{
					rebind(user.Fields[f].Type, desc.Fields[f].Type);
				}
			}
			for (size_t t = 0u; t < user.ComputedTags.size() && t < desc.ComputedTags.size(); ++t)
			{
				rebind(user.ComputedTags[t].Result, desc.ComputedTags[t].Result);
			}
		}
	}
	// Their side arrays at once: nothing else finalizes before the next registration.
	if (bRebound)
	{
		Finalize();
	}
}

bool CTypeRegistry::IsOfImage (TypeId Type, const platform::SModuleImage& Image) const noexcept
{
	// ReleaseModule's rule, asked of one type.
	const SStorage& s = *Storage;
	if ((Image.Begin == nullptr && Image.End == nullptr) || Type >= s.TypeCount)
	{
		return false;
	}
	const STypeInfo& info = s.Types[Type];
	if (!info.bBound || info.bCore)
	{
		return false;
	}
	const uint32 module = s.Entries[Type].Module;
	if (module < s.Modules.Count)
	{
		const SModule& owner = s.Modules.Items[module];
		if (owner.bInUse && !owner.bCore && owner.Image.Begin == Image.Begin && owner.Image.End == Image.End)
		{
			return true;
		}
	}
	return Image.Contains(info.Desc);
}

bool CTypeRegistry::VerifyReleased (const platform::SModuleImage& Image) const
{
	const SStorage& s = *Storage;
	bool bClean = true;
	const auto check = [&] (const STypeInfo& Info, const void* Address, FStringView What)
	{
		if (Address != nullptr && Image.Contains(Address))
		{
			log::Write(LogCategory, log::ELevel::Error, FString::Format("type '{}' keeps a pointer into a released module "
				"image: {}", Info.Name, What).View());
			bClean = false;
		}
	};
	const auto checkView = [&] (const STypeInfo& Info, FStringView View, FStringView What)
	{
		if (!View.IsEmpty())
		{
			check(Info, View.GetData(), What);
		}
	};
	for (uint32 i = 0u; i < s.TypeCount; ++i)
	{
		const STypeInfo& info = s.Types[i];
		check(info, info.Desc, "its descriptor");
		check(info, s.Entries[i].DefaultInstance, "its default instance");
		checkView(info, info.Name, "its name");
		checkView(info, info.PrimaryAlias, "its primary alias");
		checkView(info, info.Module, "its module name");
		for (const FStringView former : info.FormerTypeNames)
		{
			checkView(info, former, "a former type name");
		}
		for (const SFieldInfo& field : info.Fields)
		{
			checkView(info, field.Name, "a field name");
			checkView(info, field.Bundle, "a bundle name");
			checkView(info, field.KeyField, "a key field name");
			for (const FStringView former : field.FormerNames)
			{
				checkView(info, former, "a former field name");
			}
		}
		for (const SEnumEntryInfo& entry : info.EnumEntries)
		{
			checkView(info, entry.Name, "an enum entry name");
			for (const FStringView former : entry.FormerNames)
			{
				checkView(info, former, "a former enum entry name");
			}
		}
		for (const SComputedTagInfo& tag : info.ComputedTags)
		{
			checkView(info, tag.Key, "a computed tag key");
			checkView(info, tag.Unit, "a unit");
		}
		for (const STagKeyInfo& key : info.TagKeys)
		{
			checkView(info, key.Name, "a tag key");
			checkView(info, key.Unit, "a tag unit");
			checkView(info, key.DefaultText, "a default tag value");
			check(info, key.FieldPath.data(), "a field path");
		}
		for (const SReferenceInfo& reference : info.References)
		{
			checkView(info, reference.Path, "a reference path");
			checkView(info, reference.Bundle, "a reference bundle");
		}
		check(info, info.Fields.data(), "its field table");
		check(info, info.TagKeys.data(), "its tag key table");
		check(info, info.CodeTypeClosure.data(), "its code-type closure");
		check(info, info.DefaultImage.data(), "its default image");
	}
	frt_assert(bClean);
	return bClean;
}

FStringView CTypeRegistry::GetLastErrorText () const noexcept
{
	return FStringView(Storage->LastError);
}

uint32 CTypeRegistry::GetErrorCount () const noexcept
{
	return Storage->ErrorCount;
}

void CTypeRegistry::PlantPointerForTest (TypeId Type, const void* Address)
{
	if (Type < Storage->TypeCount)
	{
		Storage->Types[Type].Desc = static_cast<const STypeDesc*>(Address);
	}
}


// ---- Start-up ----

namespace
{
SCoreTypeIds gCoreTypeIds;

bool RegisterThroughRegistrar (void* Context, const STypeDesc* Type)
{
	return Type != nullptr && Context != nullptr
		&& CTypeRegistry::Get().Register(*Type, *static_cast<const SRegisterContext*>(Context)) != InvalidTypeId;
}
}

STypeRegistrar MakeTypeRegistrar (const SRegisterContext& Context)
{
	return STypeRegistrar { const_cast<SRegisterContext*>(&Context), &RegisterThroughRegistrar };
}

void FinalizeRegistrations ()
{
	CTypeRegistry& registry = CTypeRegistry::Get();
	registry.Finalize();
	const auto resolve = [&registry] (FStringView Name)
	{
		const STypeLookup found = registry.Find(Name);
		return found.Type != InvalidTypeId && registry.IsBound(found.Type) ? found.Type : InvalidTypeId;
	};
	gCoreTypeIds.Unknown = resolve("frt.Unknown");
	gCoreTypeIds.Raw = resolve("frt.Raw");
	gCoreTypeIds.Texture = resolve("frt.Texture");
	gCoreTypeIds.Model = resolve("frt.Model");
	gCoreTypeIds.Mesh = resolve("frt.Mesh");
	gCoreTypeIds.Material = resolve("frt.Material");
	gCoreTypeIds.InputActionMap = resolve("frt.InputActionMap");
	gCoreTypeIds.InputAction = resolve("frt.InputAction");
	gCoreTypeIds.DataTable = resolve(core_types::DataTableName);
}

const SCoreTypeIds& core_types::Get () noexcept
{
	return gCoreTypeIds;
}
}
