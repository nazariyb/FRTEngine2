#include "Assets/AssetTypes.h"

#include <algorithm>
#include <array>
#include <cstring>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/PrimaryAssetId.h"
#include "Assets/Runtime/AssetType.h"
#include "Assets/Runtime/SlotTable.h"
#include "Engine/GameTypes.h"
#include "Hash/StableHash.h"
#include "Log/Log.h"
#include "Reflect/DocumentHeader.h"
#include "Reflect/TypeRegistry.h"


namespace frt::assets
{
namespace
{
/**
 * What a released module type's index loads through until a module registers it again (ReleaseModule, M9a
 * decision 8): the Unbound sentinel type. Engine-owned, so no entry or load record points into a released image. Its
 * placeholder is the slot table's Unbound sentinel (what every slot of a released type shows, §6.7 step 5); it decodes
 * and finalizes nothing - a load of its asset fails with LOAD001 (the streamable manager starts none for a slot of an
 * unbound type, CanRebind; only a new slot of a type no module registered again gets here) - so it has no payload to
 * unload, and no pool (CpuData).
 */
class CUnboundAssetType final : public IAssetType
{
public:
	CUnboundAssetType () noexcept
	{
		Info.Name = "frt.Unbound";
		Info.Runtime = this;
	}

	[[nodiscard]] virtual const SAssetTypeInfo& GetInfo () const override { return Info; }

	virtual EDecodeResult Decode (const SDecodeInput& /*In*/, SDecodeOutput& Out) const override
	{
		Out.ErrorCode = Load001;
		Out.ErrorText = FString(Why);
		return EDecodeResult::Failed;
	}

	virtual EFinalizeResult Finalize (
		SFinalizeContext& Ctx,
		SDecodeOutput&& /*In*/,
		void*& /*InOutPayload*/) const override
	{
		Ctx.ErrorCode = Load001;
		Ctx.ErrorText = FString(Why);
		return EFinalizeResult::Failed;
	}

	virtual void Unload (void* /*Payload*/, SUnloadContext& /*Ctx*/) const override {}

	[[nodiscard]] virtual const void* GetPlaceholder (
		EPlaceholder /*Kind*/,
		reflect::TypeId /*Type*/,
		reflect::TypeId /*RowType*/) const override
	{
		return CSlotTable::GetUnboundSentinel();
	}

	[[nodiscard]] virtual IResidencyPool* GetPool () const override { return nullptr; }

private:
	static constexpr FStringLiteral Why =
		"its asset type was released with its game module, which did not register it again";
	SAssetTypeInfo Info;
};


const IAssetType& GetUnboundAssetType () noexcept
{
	static const CUnboundAssetType type;
	return type;
}
}


/**
 * Fixed storage, never the TLSF pool (registration runs before the memory pool exists, like the type registry's): the
 * entries, a byte pool their names point into, one array of former names, and each entry's module owner.
 */
struct CAssetTypeRegistry::SStorage
{
	// Entry for entry: who registered it. Core's types (Register) have bModule false; a module type (RegisterModuleType)
	// keeps its module's image and build until ReleaseModule (then bReleased, until a module registers it again).
	struct SModuleOwner
	{
		bool bModule = false;
		bool bReleased = false;
		platform::SModuleImage Image;
		platform::SCodeStamp CodeStamp;   // with Image, which load of the module registered it
		FStringView ModuleName;           // a copy in NameBytes, kept while released (a reload that reached no release compares it)
	};


	std::array<SAssetTypeEntry, MaxAssetTypes> Entries {};
	std::array<SModuleOwner, MaxAssetTypes> Owners {};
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

	// Stored when it equals Text, byte for byte (a module reload registering the same strings copies nothing), else a copy
	// of Text; nullopt when the pool is full.
	std::optional<FStringView> KeepOrCopy (FStringView Stored, FStringView Text) noexcept
	{
		return Stored == Text ? std::optional<FStringView>(Stored) : CopyName(Text);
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
		s.SetError(FString::Format(
			"asset type '{}' refused: the name is not a type name ([A-Za-z_][A-Za-z0-9_.-]*)", Info.Name).View());
		return EAssetTypeIndex::Invalid;
	}
	if (const uint32 existing = s.FindExactIndex(Info.Name); existing != MaxAssetTypes)
	{
		if (s.Entries[existing].Name == Info.Name)
		{
			return s.Entries[existing].Index;   // idempotent: the first registration stands
		}
		s.SetError(
			FString::Format("asset type '{}' refused: it is a former name of {}", Info.Name, s.Entries[existing].Name)
				.View());
		return EAssetTypeIndex::Invalid;
	}
	// Find matches under the portable fold, so a name another entry has in another case would make lookups ambiguous.
	if (const uint32 folded = s.FindFoldedIndex(Info.Name); folded != MaxAssetTypes)
	{
		s.SetError(
			FString::Format(
				"asset type '{}' refused: {} already has that name in another case", Info.Name, s.Entries[folded].Name)
				.View());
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
			s.SetError(FString::Format(
				"asset type '{}' refused: its former name '{}' is malformed or taken", Info.Name, former).View());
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
	InternPrimaryAlias(entry.PrimaryAlias);
	return entry.Index;
}

EAssetTypeIndex CAssetTypeRegistry::RegisterModuleType (
	const SAssetTypeInfo& Info,
	const reflect::SRegisterContext& Module)
{
	SStorage& s = *Storage;
	const FStringView moduleName = Module.ModuleName.IsEmpty() ? FStringView("the game module") : Module.ModuleName;
	const auto refuse = [&] (FStringView Why)
	{
		const FString text = FString::Format("{}: game asset type '{}' refused: {}", moduleName, Info.Name, Why);
		s.SetError(text.View());
		log::Warning(log::Assets, "{}", text);
		return EAssetTypeIndex::Invalid;
	};
	if (!reflect::IsHeaderName(Info.Name))
	{
		return refuse("the name is not a type name ([A-Za-z_][A-Za-z0-9_.-]*)");
	}
	if (Info.Runtime == nullptr)
	{
		return refuse(
			"it has no Runtime: a game asset type decodes and finalizes through its own IAssetType, in every configuration");
	}
	// Decision 7: GPU pools take bytes through layouts that are not module ABI, so a game type's slots are CpuData.
	if (Info.Runtime->GetPool() != nullptr)
	{
		return refuse(
			"its GetPool() answers a residency pool: a game asset type's GetPool() returns null and its slots are CpuData "
			"(the GPU pools are Core's, not module ABI)");
	}

	// How a registered entry stands to this registration. This very load of the module (its image and its build)
	// registered it: only its own object again may have it. Core's types and another module's bound ones are taken. A
	// released module type is any module's to rebind, and so is one its own module registered in another load - rebuilt and
	// mapped at the same address, or mapped at another - that no release reached since (a host without the release
	// listener: the old object went with its image).
	const auto isSameLoad = [&Module] (const SStorage::SModuleOwner& Owner)
	{
		return Owner.bModule && !Owner.bReleased && Owner.Image.Begin != Owner.Image.End
			&& Owner.Image.Begin == Module.Image.Begin && Owner.Image.End == Module.Image.End
			&& Owner.CodeStamp == Module.CodeStamp;
	};
	const auto isRebindable = [&Module, &isSameLoad] (const SStorage::SModuleOwner& Owner)
	{
		if (!Owner.bModule || isSameLoad(Owner))
		{
			return false;
		}
		const bool bSameImage = Owner.Image.Begin != Owner.Image.End && Owner.Image.Begin == Module.Image.Begin
			&& Owner.Image.End == Module.Image.End;
		return Owner.bReleased || bSameImage || (!Module.ModuleName.IsEmpty() && Owner.ModuleName == Module.ModuleName);
	};

	// The entry its name meets under the portable fold (names and former names are unique under it): the same name (a
	// reload), another case of it, or a former name of the entry's (a type renamed back to it). Rebinding the entry gives
	// it the registration's names, as a cold start of the module would.
	uint32 self = MaxAssetTypes;
	if (const uint32 match = s.FindFoldedIndex(Info.Name); match != MaxAssetTypes)
	{
		const SAssetTypeEntry& other = s.Entries[match];
		const SStorage::SModuleOwner& owner = s.Owners[match];
		if (!owner.bModule)
		{
			return refuse(
				FString::Format(
					"{} is Core's asset type: a game asset type may not take a Core type's name or former name",
					other.Name).View());
		}
		if (isSameLoad(owner) && other.Name == Info.Name)
		{
			if (other.Runtime == Info.Runtime)
			{
				return other.Index;   // the same object again
			}
			return refuse("this load of the module registered another object under that name already");
		}
		if (!isRebindable(owner))
		{
			if (other.Name != Info.Name)
			{
				return refuse(
					FString::Format("{} has that name in another case, or as a former name", other.Name).View());
			}
			return refuse(FString::Format(
				"the name is {}'s already",
				owner.ModuleName.IsEmpty() ? FStringView("another module") : owner.ModuleName).View());
		}
		self = match;
	}
	// A former name another entry answers to: the type was renamed from it (FormerNames is the rename mechanism, as
	// reflected types' FormerTypeNames keep their TypeId), so it takes that entry's index when the entry is rebindable -
	// the slots held under the index load again through the new object, and records naming the old name resolve to it.
	// One registration takes one index.
	const SStringEqualIgnoreCase equal;
	for (size_t i = 0u; i < Info.FormerNames.size(); ++i)
	{
		const FStringView former = Info.FormerNames[i];
		bool bRepeated = equal(former, Info.Name);
		for (size_t j = 0u; j < i && !bRepeated; ++j)
		{
			bRepeated = equal(former, Info.FormerNames[j]);
		}
		if (!reflect::IsHeaderName(former) || bRepeated)
		{
			return refuse(FString::Format("its former name '{}' is malformed or taken", former).View());
		}
		const uint32 taken = s.FindFoldedIndex(former);
		if (taken == MaxAssetTypes || taken == self)
		{
			continue;
		}
		if (!isRebindable(s.Owners[taken]))
		{
			return refuse(FString::Format("its former name '{}' is malformed or taken", former).View());
		}
		if (self != MaxAssetTypes)
		{
			return refuse(
				FString::Format(
					"its former name '{}' is {}'s, and its name or another former name {}'s: a type takes one index",
					former, s.Entries[taken].Name, s.Entries[self].Name).View());
		}
		self = taken;
	}

	// A rebind keeps every string equal to the one stored; former names are copied again only when the list changed.
	SAssetTypeEntry entry = self != MaxAssetTypes ? s.Entries[self] : SAssetTypeEntry {};
	const bool bSameFormers = std::equal(
		entry.FormerNames.begin(), entry.FormerNames.end(), Info.FormerNames.begin(), Info.FormerNames.end());
	if ((self == MaxAssetTypes && s.Count >= MaxAssetTypes)
		|| (!bSameFormers && MaxFormerNames - s.FormerNamesUsed < Info.FormerNames.size()))
	{
		return refuse("the asset type table is full");
	}
	const uint32 namesBefore = s.NameBytesUsed;
	bool bCopied = true;
	const auto keep = [&] (FStringView Text, FStringView& InOut)
	{
		const std::optional<FStringView> kept = s.KeepOrCopy(InOut, Text);
		bCopied = bCopied && kept.has_value();
		InOut = kept.value_or(FStringView());
	};
	keep(Info.Name, entry.Name);
	keep(Info.Parent, entry.Parent);
	keep(Info.PrimaryAlias, entry.PrimaryAlias);
	keep(Info.DocumentType, entry.DocumentType);
	keep(Info.DocumentBuilder, entry.DocumentBuilder);
	FStringView storedModuleName = self != MaxAssetTypes ? s.Owners[self].ModuleName : FStringView();
	keep(Module.ModuleName, storedModuleName);
	FStringView* formers = s.FormerNames.data() + s.FormerNamesUsed;
	if (!bSameFormers)
	{
		for (size_t i = 0u; i < Info.FormerNames.size(); ++i)
		{
			const std::optional<FStringView> copied = s.CopyName(Info.FormerNames[i]);
			bCopied = bCopied && copied.has_value();
			formers[i] = copied.value_or(FStringView());
		}
	}
	if (!bCopied)
	{
		s.NameBytesUsed = namesBefore;
		return refuse("the asset type name pool is full");
	}
	if (!bSameFormers)
	{
		entry.FormerNames = std::span<const FStringView>(formers, Info.FormerNames.size());
		s.FormerNamesUsed += static_cast<uint32>(Info.FormerNames.size());
	}
	entry.ShortName = GetShortTypeName(entry.Name);
	entry.Role = Info.Role;
	entry.TypeVersion = Info.TypeVersion;
	entry.Runtime = Info.Runtime;
	entry.Reload = Info.Reload;
	if (self == MaxAssetTypes)
	{
		self = s.Count;
		entry.Index = static_cast<EAssetTypeIndex>(self);
	}
	s.Entries[self] = entry;
	s.Owners[self] = SStorage::SModuleOwner { true, false, Module.Image, Module.CodeStamp, storedModuleName };
	s.Count = (std::max)(s.Count, self + 1u);   // after the entry is whole
	InternPrimaryAlias(entry.PrimaryAlias);
	return entry.Index;
}

void CAssetTypeRegistry::ReleaseModule (const platform::SModuleImage& Image)
{
	SStorage& s = *Storage;
	for (uint32 i = 0u; i < s.Count; ++i)
	{
		if (IsOfImage(static_cast<EAssetTypeIndex>(i), Image))
		{
			// Its index, names and module name stay: the module's reload registers it again (by its name, or renamed
			// through its FormerNames) and rebinds it.
			s.Entries[i].Runtime = &GetUnboundAssetType();
			s.Owners[i].bReleased = true;
			s.Owners[i].Image = platform::SModuleImage {};
		}
	}
}

bool CAssetTypeRegistry::IsBound (EAssetTypeIndex Index) const noexcept
{
	const uint32 index = static_cast<uint32>(Index);
	return index < Storage->Count && !Storage->Owners[index].bReleased;
}

bool CAssetTypeRegistry::IsOfImage (EAssetTypeIndex Index, const platform::SModuleImage& Image) const noexcept
{
	const SStorage& s = *Storage;
	const uint32 index = static_cast<uint32>(Index);
	if (index >= s.Count || Image.Begin == Image.End)
	{
		return false;
	}
	const SStorage::SModuleOwner& owner = s.Owners[index];
	const bool bSameImage = owner.Image.Begin == Image.Begin && owner.Image.End == Image.End;
	return owner.bModule && !owner.bReleased && (bSameImage || Image.Contains(s.Entries[index].Runtime));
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


// ---------------- The game asset type registrar (M9a decision 8) ----------------


namespace
{
bool RegisterGameAssetType (void* Context, const IAssetType* Type)
{
	const reflect::SRegisterContext& context = *static_cast<const reflect::SRegisterContext*>(Context);
	const FStringView module = context.ModuleName.IsEmpty() ? FStringView("the game module") : context.ModuleName;
	if (Type == nullptr)
	{
		log::Warning(log::Assets, "{}: a null game asset type was offered and refused", module);
		return false;
	}
	const SAssetTypeInfo& info = Type->GetInfo();
	if (info.Runtime != nullptr && info.Runtime != Type)
	{
		// The index would bind to an object the module did not offer.
		log::Warning(
			log::Assets, "{}: game asset type '{}' refused: its GetInfo().Runtime is not the object offered", module,
			info.Name);
		return false;
	}
	return CAssetTypeRegistry::Get().RegisterModuleType(info, context) != EAssetTypeIndex::Invalid;
}
}


SAssetTypeRegistrar MakeModuleAssetTypeRegistrar (const reflect::SRegisterContext& Context)
{
	return SAssetTypeRegistrar { const_cast<reflect::SRegisterContext*>(&Context), &RegisterGameAssetType };
}


// ---------------- Reflected types as record types ----------------


namespace
{
const reflect::STypeInfo* GetRecordTypeInfo (reflect::TypeId Type) noexcept
{
	const reflect::STypeInfo* info = reflect::CTypeRegistry::Get().Get(Type);
	return info != nullptr && info->Kind == reflect::EKind::Struct && !info->bRefused && info->bFinalized
		? info
		: nullptr;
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

bool IsDataAssetKind (EAssetTypeIndex AssetType) noexcept
{
	const CAssetTypeRegistry& registry = CAssetTypeRegistry::Get();
	return AssetType == EAssetTypeIndex::DataAsset
		|| (registry.IsValid(AssetType) && IsDataAssetKind(registry.Get(AssetType)));
}

bool IsDataAssetKind (const SAssetTypeEntry& Entry) noexcept
{
	return Entry.Name == FStringView("frt.DataAsset")
		|| (!Entry.DocumentType.IsEmpty()
			&& (Entry.DocumentBuilder.IsEmpty() || Entry.DocumentBuilder == FStringView("DataAsset")));
}

bool IsSubAssetOnlyType (reflect::TypeId Type) noexcept
{
	const reflect::STypeInfo* info = reflect::CTypeRegistry::Get().Get(Type);
	if (info == nullptr || !info->bCore)
	{
		return true;
	}
	const std::optional<EAssetTypeIndex> named = CAssetTypeRegistry::Get().FindExact(info->Name);
	return !named || *named == EAssetTypeIndex::Mesh || GetReflectedTypeOf(*named) != Type;
}

FStringView GetShortTypeName (FStringView Name) noexcept
{
	const uint32 dot = Name.FindLast('.');
	return dot == FStringView::NotFound ? Name : Name.RightChop(dot + 1u);
}
}
