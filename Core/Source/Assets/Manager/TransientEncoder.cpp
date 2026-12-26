#include "Assets/Manager/TransientEncoder.h"

#include <algorithm>
#include <cstring>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Asserts.h"
#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetTypes.h"
#include "Assets/Catalog/Catalog.h"
#include "Assets/Manager/AssetManager.h"
#include "Assets/Runtime/LoadPipeline.h"
#include "Assets/Runtime/SlotApi.h"
#include "Assets/Runtime/Transients.h"
#include "Assets/Types/CookedContainer.h"
#include "Assets/Types/MaterialType.h"
#include "Log/Log.h"
#include "Reflect/CookedWriter.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeRegistry.h"


// CAssetManager::RegisterTransient's untyped half (AssetManager.h): the payload into the chunk its asset type decodes
// (TransientEncoder.h), its references checked, and the registration the engine's transients go through too (Transients.h).
namespace frt::assets
{
namespace
{
/**
 * Every reference of a value, with the path of the field that holds it ("Skin.Stickers[2]"). It visits what the cooked
 * writer writes (cooked::WriteValue, the Cook variant): the base's fields, then the type's own, without Transient and
 * EditorOnly ones; arrays by their own index, whatever order a keyed one is written in. The path is made only when asked for.
 */
template <typename TVisit>
class TReferenceWalk
{
public:
	TReferenceWalk (const reflect::CTypeRegistry& InTypes, TVisit& InVisit)
		: Types(InTypes)
		, Visit(InVisit)
	{}

	void Walk (reflect::TypeId Type, const void* Value, EDepFlags Flags = {}, uint32 Depth = 0u)
	{
		const reflect::STypeInfo* const info = Types.Get(Type);
		if (info == nullptr || Depth > reflect::MaxWalkDepth)
		{
			return;
		}
		const reflect::SContainerOps* const ops = info->Desc != nullptr ? info->Desc->Container : nullptr;
		switch (info->Kind)
		{
			case reflect::EKind::Struct:
				if (!info->bHasRefs)
				{
					return;
				}
				if (info->Base != reflect::InvalidTypeId)
				{
					Walk(info->Base, Value, Flags, Depth + 1u);
				}
				for (const reflect::SFieldInfo& field : info->Fields)
				{
					if (HasAnyFlags(field.Flags, reflect::EFieldFlags::Transient | reflect::EFieldFlags::EditorOnly))
					{
						continue;
					}
					Path.push_back(SStep { field.Name, 0u });
					Walk(
						field.Type, static_cast<const uint8*>(Value) + field.Offset,
						reflect::cooked::GetFieldDepFlags(Flags, field.Flags, !field.Bundle.IsEmpty()), Depth + 1u);
					Path.pop_back();
				}
				return;
			case reflect::EKind::Array:
			{
				const bool bReadable = ops != nullptr && ops->GetCount != nullptr && ops->GetElement != nullptr;
				const uint32 count = bReadable ? ops->GetCount(Value) : 0u;
				for (uint32 i = 0u; i < count; ++i)
				{
					Path.push_back(SStep { {}, i });
					Walk(info->Element, ops->GetElement(Value, i), Flags, Depth + 1u);
					Path.pop_back();
				}
				return;
			}
			case reflect::EKind::Optional:
				if (ops != nullptr && ops->GetCount != nullptr && ops->GetElement != nullptr
					&& ops->GetCount(Value) != 0u)
				{
					Walk(info->Element, ops->GetElement(Value, 0u), Flags, Depth + 1u);
				}
				return;
			case reflect::EKind::StringMap:
				if (ops != nullptr && ops->ForEach != nullptr)
				{
					struct SMapVisit
					{
						TReferenceWalk* Walk;
						reflect::TypeId Element;
						EDepFlags Flags;
						uint32 Depth;
					};
					SMapVisit visit { this, info->Element, Flags, Depth + 1u };
					ops->ForEach(Value, &visit, [] (void* User, FStringView Key, const void* Element)
					{
						SMapVisit& state = *static_cast<SMapVisit*>(User);
						state.Walk->Path.push_back(SStep { Key, 0u });
						state.Walk->Walk(state.Element, Element, state.Flags, state.Depth);
						state.Walk->Path.pop_back();
					});
				}
				return;
			case reflect::EKind::AssetRef:
			case reflect::EKind::SoftAssetRef:
			case reflect::EKind::RowRef:
			case reflect::EKind::SoftRowRef:
			{
				SAssetId64 target;   // a row reference starts with its table's
				std::memcpy(&target.Value, Value, sizeof(target.Value));
				if (target.IsValid())
				{
					Visit(*this, *info, target, reflect::cooked::GetReferenceDepFlags(info->Kind, Flags));
				}
				return;
			}
			default: return;
		}
	}

	[[nodiscard]] FString GetPath () const
	{
		FString text;
		for (const SStep& step : Path)
		{
			if (step.Name.IsEmpty())
			{
				text += FString::Format("[{}]", step.Index);
				continue;
			}
			text += text.IsEmpty() ? "" : ".";
			text += step.Name;
		}
		return text;
	}

private:
	struct SStep
	{
		FStringView Name;   // a field's or a map entry's; empty for an array's element
		uint32 Index = 0u;
	};


	const reflect::CTypeRegistry& Types;
	TVisit& Visit;
	std::vector<SStep> Path;
};


// Whether Id names a transient: no id lookup finds one, so the index and then the slots are asked (a refused reference only).
[[nodiscard]] bool IsTransientId (const CStreamableManager::SImpl& Impl, SAssetId64 Id)
{
	if (Impl.TransientByIdentity.contains(Id.Value))
	{
		return true;
	}
	bool bFound = false;
	Impl.Table.ForEachLive([&] (HAsset Slot)
	{
		const SSlotLoad* const load = Impl.LoadOf(Slot);
		bFound = bFound || (load != nullptr && load->bTransient && Impl.Table.GetId64(Slot) == Id);
	});
	return bFound;
}

// What an asset, or the target a reference wants, is in an error line: a table by its rows' type, anything else by its own.
[[nodiscard]] FString DescribeType (reflect::TypeId Type, reflect::TypeId RowType)
{
	const reflect::STypeInfo* const info =
		reflect::CTypeRegistry::Get().Get(RowType != reflect::InvalidTypeId ? RowType : Type);
	return info == nullptr
		? FString("of no known type")
		: FString::Format("{}{}", RowType != reflect::InvalidTypeId ? "a table of " : "a ", info->Name);
}


/**
 * The references of a data asset registered at run time: each becomes an import of its chunk, by the persistent id the
 * catalog gives, and each hard one an import the slot holds. A transient has no referrer the pipeline could load a hard
 * reference for, so it must name an asset with a file that is resident now and of the type its field names, as
 * TAssetRef::Get and TRowRef::Get find it: they would answer null for any other for the slot's whole life. A reference the
 * cook does not follow (NoCook) is kept as a soft one is: nothing says that its asset is there at run time.
 */
class CPayloadReferences
{
public:
	CPayloadReferences (const CStreamableManager::SImpl& InImpl, const ICatalog& InCatalog, FString InWhat)
		: Impl(InImpl)
		, Catalog(InCatalog)
		, What(std::move(InWhat))
	{}

	// False when a hard reference is refused, which one LOAD001 says.
	[[nodiscard]] bool Collect (reflect::TypeId Type, const void* Value)
	{
		const auto visit =
			[this] (const auto& Walk, const reflect::STypeInfo& Reference, SAssetId64 Target, EDepFlags Flags)
		{
			Add(Walk, Reference, Target, Flags);
		};
		TReferenceWalk<decltype(visit)>(reflect::CTypeRegistry::Get(), visit).Walk(Type, Value);
		return !bRefused;
	}

	// The writer's sink: the import of a reference Collect saw, numbered in the order the stream first uses them, so equal
	// values give equal chunks.
	[[nodiscard]] uint32 GetImportIndex (SAssetId64 Target)
	{
		const auto found = ByTarget.find(Target.Value);
		if (found == ByTarget.end() || !found->second.Persistent.has_value())
		{
			return reflect::cooked::NullImportIndex;
		}
		const SAssetId id = *found->second.Persistent;
		const auto [import, bNew] = ImportOf.emplace(MakeAssetId64(id).Value, static_cast<uint32>(Imports.size()));
		if (bNew)
		{
			Imports.push_back(SCookedImport { id.Guid, id.SubId });
		}
		return import->second;
	}

	[[nodiscard]] const std::vector<SCookedImport>& GetImports () const noexcept { return Imports; }

	// What the slot holds, once the value is written: in the import table's order, since a registration is compared import by
	// import with the one its identity has, and Collect saw a keyed array in the order the payload filled it.
	[[nodiscard]] std::vector<STransientImport> GetHeld () const
	{
		std::vector<STransientImport> held = Held;
		const auto indexOf = [this] (const STransientImport& Import)
		{
			const auto found = ImportOf.find(MakeAssetId64(Import.Authored).Value);
			return found != ImportOf.end() ? found->second : reflect::cooked::NullImportIndex;
		};
		std::sort(
			held.begin(), held.end(),
			[&] (const STransientImport& A, const STransientImport& B) { return indexOf(A) < indexOf(B); });
		return held;
	}

private:
	struct STarget
	{
		std::optional<SAssetId> Persistent;   // nullopt: the reference is written null
		HAsset Held;                          // the slot a hard reference holds
	};


	template <typename TWalk>
	void Add (const TWalk& Walk, const reflect::STypeInfo& Reference, SAssetId64 Target, EDepFlags Flags)
	{
		const bool bHard = HasAnyFlags(Flags, EDepFlags::Hard) && !HasAnyFlags(Flags, EDepFlags::EditorOnly);
		if (bRefused)
		{
			return;   // one reason is enough
		}
		const auto [it, bNew] = ByTarget.emplace(Target.Value, STarget {});
		STarget& target = it->second;
		if (!bNew && (!bHard || (target.Held.IsValid() && IsReadAs(target.Held, Reference))))
		{
			return;
		}
		const SAssetId64 canonical = Catalog.ResolveAlias(Target);
		if (bNew && canonical.IsValid())
		{
			target.Persistent = Catalog.FindAssetId(canonical);
			if (target.Persistent.has_value() && !target.Persistent->Guid.IsValid())
			{
				target.Persistent.reset();   // a zero GUID in an import table means the asset itself
			}
		}
		if (!bHard)
		{
			if (!target.Persistent.has_value())
			{
				log::Warning(
					log::Assets,
					"{}: its field {} names {}, which {}: the reference is empty in the registered payload", What,
					Walk.GetPath(), NameOf(Target),
					IsTransientId(Impl, Target) ? "is a transient" : "no asset with a file has");
			}
			return;
		}
		const HAsset slot = target.Persistent.has_value() ? detail::FindResident(canonical) : HAsset {};
		if (!slot.IsValid())
		{
			bRefused = true;
			const HAsset known = canonical.IsValid() ? Impl.Table.Find(canonical) : HAsset {};
			const char* const why = !target.Persistent.has_value()
					? (IsTransientId(Impl, Target)
						? "is a transient: only an asset with a file can be referred to"
						: "no asset with a file has")
				: Impl.Table.IsLive(known) && Impl.Table.GetState(known) == EAssetState::Failed ? "failed to load"
				: "is not loaded: load it first and hold it until this call";
			log::Error(
				log::Assets, "{} {}: its field {} names {}, which {}; nothing is registered",
				FormatDiagnosticCode(Load001), What, Walk.GetPath(), NameOf(Target), why);
			return;
		}
		if (!IsReadAs(slot, Reference))
		{
			bRefused = true;
			const bool bRow = Reference.Kind == reflect::EKind::RowRef;
			log::Error(
				log::Assets, "{} {}: its field {} names {}, which is {}, not {}; nothing is registered",
				FormatDiagnosticCode(Load001), What, Walk.GetPath(), NameOf(Target),
				DescribeType(Impl.Table.GetType(slot), Impl.Table.GetRowType(slot)),
				DescribeType(
					bRow ? reflect::InvalidTypeId : Reference.Target,
					bRow ? Reference.Target : reflect::InvalidTypeId));
			return;
		}
		target.Held = slot;
		// Two ids of one asset (an alias of it) are one import.
		for (const STransientImport& held : Held)
		{
			if (held.Slot == slot)
			{
				return;
			}
		}
		Held.push_back(STransientImport { *target.Persistent, slot });
	}

	// Whether a reference of this kind and target reads the asset in Slot: one of its target's type or of a type derived from
	// it, or for a row a table of exactly these rows (the check of TAssetRef::Get and TRowRef::Get, SlotApi.h).
	[[nodiscard]] bool IsReadAs (HAsset Slot, const reflect::STypeInfo& Reference) const
	{
		const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
		reflect::TypeId type = Impl.Table.GetType(Slot);
		if (Reference.Kind == reflect::EKind::RowRef)
		{
			return type == reflect::core_types::Get().DataTable && Impl.Table.GetRowType(Slot) == Reference.Target;
		}
		for (uint32 depth = 0u; type != reflect::InvalidTypeId && depth <= reflect::MaxWalkDepth; ++depth)
		{
			if (type == Reference.Target)
			{
				return true;
			}
			const reflect::STypeInfo* const info = types.Get(type);
			type = info != nullptr ? info->Base : reflect::InvalidTypeId;
		}
		return false;
	}

	[[nodiscard]] FString NameOf (SAssetId64 Target) const
	{
		FString name;
		const SAssetId64 canonical = Catalog.ResolveAlias(Target);
		Catalog.GetDebugName(canonical.IsValid() ? canonical : Target, name);
		return name;
	}

	const CStreamableManager::SImpl& Impl;
	const ICatalog& Catalog;
	FString What;
	std::unordered_map<uint64, STarget> ByTarget;   // by the id as the payload has it
	std::unordered_map<uint64, uint32> ImportOf;    // by canonical id
	std::vector<SCookedImport> Imports;
	std::vector<STransientImport> Held;   // in the order Collect met them
	bool bRefused = false;
};
}


CStreamableHandle CAssetManager::RegisterTransientPayload (
	FStringView TypeName,
	void* Payload,
	const SDerivedIdentity& Identity,
	std::source_location Where)
{
	CStreamableManager::SImpl& impl = CStreamableManager::SImpl::Of(GetStreamableManager());
	frt_assert(impl.IsMainThread());
	frt_assert(!Identity.Generator.IsEmpty());
	const auto what = [&]
	{
		return FString::Format(
			"RegisterTransient of a {} ({}) from {}:{}", TypeName, Identity.Generator, Where.file_name(), Where.line());
	};
	const auto refuse = [&] (FStringView Why) -> CStreamableHandle
	{
		log::Error(log::Assets, "{}: {}, so nothing is registered", what(), Why);
		return {};
	};

	// What it is, and as which asset type it loads. The manager's own registry of asset types may number them otherwise than
	// the process's (a test's does), so the type goes by its name.
	const bool bMaterial = TypeName == reflect::TTypeTraits<graphics::SMaterial>::Name;
	const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
	const reflect::STypeLookup found = types.Find(TypeName);
	const reflect::TypeId type = found.Type;
	const reflect::STypeInfo* const info = types.Get(type);
	// A type that TypeName is only a former name of is another C++ type, whose fields do not describe Payload.
	if (info == nullptr || found.bThroughRedirect || !info->bBound || !info->bFinalized || info->bRefused)
	{
		return refuse("the type is not registered");
	}
	const EAssetTypeIndex kind = GetDefaultAssetType(type);
	if (!bMaterial && !IsDataAssetKind(kind))
	{
		return refuse("the type is no data asset");
	}
	const std::optional<EAssetTypeIndex> assetType = impl.Types.FindExact(CAssetTypeRegistry::Get().Get(kind).Name);
	if (!assetType.has_value())
	{
		return refuse("no loader of its asset type is registered");
	}

	SAssetHeapBlock chunk;
	std::vector<STransientImport> imports;
	if (bMaterial)
	{
		// Its textures are soft: no import to hold, and one without a file is null in the payload (MaterialType.h).
		chunk = MakeTransientMaterialChunk(*static_cast<const graphics::SMaterial*>(Payload), &GetCatalog());
	}
	else
	{
		CPayloadReferences references(impl, GetCatalog(), what());
		if (info->bHasRefs && !references.Collect(type, Payload))
		{
			return {};
		}
		reflect::cooked::SReferenceSink sink;
		sink.User = &references;
		sink.ImportIndex = [] (void* User, SAssetId64 Target, EDepFlags /*Flags*/)
		{
			return static_cast<CPayloadReferences*>(User)->GetImportIndex(Target);
		};
		std::vector<uint8> stream;
		if (!reflect::cooked::WriteValue(types, type, Payload, reflect::cooked::EVariant::Cook, sink, stream))
		{
			return refuse("its value cannot be written: a type in it is not registered");
		}
		SCookedDataHeader header;
		header.TypeVersion = DataAssetTypeVersion;
		header.TypeId = GetCookedTypeId(info->Name);
		header.SchemaHash = GetCookedHashPrefix(info->Schema.SchemaHashCook);
		std::vector<uint8> bytes;
		WriteCookedDataChunk(header, references.GetImports(), stream, bytes);
		chunk = impl.Heap.Allocate(
			bytes.size(), CookedPayloadAlignment,
			SAssetHeapTag { EAssetHeapClass::Decode, static_cast<uint16>(*assetType), 0u });
		if (chunk.IsValid())
		{
			std::memcpy(chunk.GetData(), bytes.data(), bytes.size());
		}
		imports = references.GetHeld();
	}
	if (!chunk.IsValid())
	{
		return refuse("there is no memory for it");
	}
	CStreamableHandle handle = RegisterTransientSlot(
		impl, Identity, *assetType, type, std::span<const SAssetHeapBlock>(&chunk, 1u), imports, ETransientPublish::Now,
		ELoadPriority::High, Where);
	if (handle.IsValid())
	{
		// The slot has a value of its own, decoded from the chunk. The caller's is given up here, as a move would: what it
		// holds goes now and not with its variable. A refused one stays as it was, to be registered later.
		if (bMaterial)
		{
			*static_cast<graphics::SMaterial*>(Payload) = graphics::SMaterial {};
		}
		else if (info->Desc->Construct != nullptr && info->Desc->Destruct != nullptr)
		{
			info->Desc->Destruct(Payload);
			info->Desc->Construct(Payload);
		}
	}
	return handle;
}
}
