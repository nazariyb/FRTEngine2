#pragma once

#include <span>

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/StringView.h"
#include "Hash/StableHash.h"
#include "Platform/ModuleImage.h"
#include "Reflect/TypeDesc.h"


/**
 * The process-wide registry of reflected types (design §6.1, §6.3.1), the CComponentRegistry pattern
 * (ECS/ComponentRegistry.h): exported from Core so every module agrees on TypeIds, fixed storage that never touches the
 * TLSF pool (it works before the memory pool exists and after it is gone), registration idempotent by stable name, and
 * nothing kept that points into a module image: names, fields, former names and enum tables are copied at registration,
 * and a released module's entries point at released-type stubs until a module registers the name again.
 *
 * Start-up (CEngine::StartUp, and Core-Test's main): RegisterCoreTypes(), then the game module's FrtRegisterGameTypes
 * through MakeTypeRegistrar, then FinalizeRegistrations(), all on the main thread before the asset stage starts.
 * Afterwards the registry is read-only and lock-free until the next module reload's barrier (§6.7).
 *
 * Stage-0 declarations; the implementation is piece A5's (Reflect/TypeRegistry.cpp, Reflect/RegisterCoreTypes.cpp).
 */
namespace frt::reflect
{
// Who registers: the module's image (released together, §6.7), the build of its code, its name for messages.
struct SRegisterContext
{
	platform::SModuleImage Image;
	platform::SCodeStamp CodeStamp;
	FStringView ModuleName;
};

/**
 * A type's schema record (§6.3.1, §6.6): what decides whether its records re-gather and its payloads rebuild. BLAKE3-160
 * each. CodeStamp is the registering module's build mixed in only for types that declare functions (upgraders, computed
 * tags, validators); zero for every other type, and for every Core type (Core types declare no functions in M5).
 */
struct SSchemaRecord
{
	hash::SContentHash SchemaHashDev;
	hash::SContentHash SchemaHashCook;
	hash::SContentHash LayoutHash;
	hash::SContentHash DefaultsHash;
	hash::SContentHash CodeStamp;

	[[nodiscard]] bool operator== (const SSchemaRecord&) const = default;
};

// A serialized field as the registry keeps it: copied name, resolved TypeId.
struct SFieldInfo
{
	FStringView Name;
	TypeId Type = InvalidTypeId;
	uint32 Offset = 0u;
	EFieldFlags Flags = EFieldFlags::None;
	FStringView Bundle;
};

/**
 * A registered type as the registry keeps it: every name a copy in registry storage, every type it names resolved to a
 * TypeId. Desc is the registering image's descriptor, for its function pointers only, and only while bound (null for a
 * released type's stub and for nothing else): never cache it across a module reload (§6.4).
 */
struct STypeInfo
{
	FStringView Name;
	TypeId Id = InvalidTypeId;
	EKind Kind = EKind::Struct;
	ETypeRole Role = ETypeRole::Plain;
	uint32 Version = 1u;
	uint32 Size = 0u;
	uint32 Alignment = 0u;
	FStringView PrimaryAlias;
	TypeId Base = InvalidTypeId;
	TypeId Element = InvalidTypeId;
	TypeId Target = InvalidTypeId;
	std::span<const SFieldInfo> Fields;
	std::span<const FStringView> FormerTypeNames;
	SSchemaRecord Schema;
	bool bBound = false;
	bool bHasRefs = false;
	bool bWorkerConstructible = false;
	const STypeDesc* Desc = nullptr;
};

// Find's answer: the type, and whether Name was one of its FormerTypeNames (the record is LoadedThroughRedirect).
struct STypeLookup
{
	TypeId Type = InvalidTypeId;
	bool bThroughRedirect = false;
};

class FRT_CORE_API CTypeRegistry
{
public:
	static constexpr uint32 MaxTypes = 2048u;
	static constexpr uint32 MaxFields = 32768u;
	static constexpr uint32 MaxEnumEntries = 4096u;
	static constexpr uint32 MaxNameLength = 95u;

	// The process-wide instance. Capacity and refusal tests build a local one instead.
	[[nodiscard]] static CTypeRegistry& Get ();

	CTypeRegistry () noexcept;
	~CTypeRegistry ();
	CTypeRegistry (const CTypeRegistry&) = delete;
	CTypeRegistry& operator= (const CTypeRegistry&) = delete;

	// Main thread. Idempotent by name; registers the same-image closure of Desc. InvalidTypeId when refused (the
	// message says why).
	TypeId Register (const STypeDesc& Desc, const SRegisterContext& Context);
	// Main thread: derives the side arrays of the types registered or rebound since the last call.
	void Finalize ();

	// By name, FormerTypeNames included.
	[[nodiscard]] STypeLookup Find (FStringView Name) const noexcept;
	// Null for an id this registry never assigned.
	[[nodiscard]] const STypeInfo* Get (TypeId Type) const noexcept;
	[[nodiscard]] bool IsBound (TypeId Type) const noexcept;
	[[nodiscard]] uint32 GetCount () const noexcept;
	// Main thread, lazily constructed; null for an unbound type or one that cannot be constructed.
	[[nodiscard]] const void* GetDefaultInstance (TypeId Type);

	// The module-release barrier's ReleaseTypes/ReleaseModule work for Image (§6.7): default instances destroyed, the
	// image's entries pointed at released-type stubs.
	void ReleaseModule (const platform::SModuleImage& Image);
	// Debug, the barrier's Verify phase: asserts no entry keeps a pointer into Image.
	void VerifyReleased (const platform::SModuleImage& Image) const;
};

// Registers Core's types: builtins, custom value types, frt.DataTable, the import-facts types, then the asset types
// (assets::RegisterCoreAssetTypes). Names only, no allocation; main thread, once, before any module registers.
FRT_CORE_API void RegisterCoreTypes ();

// The registrar a module's FrtRegisterGameTypes receives (SGameTypeRegistrar::Types): Register calls
// CTypeRegistry::Get().Register(Type, Context). The registrar keeps Context by address, so Context must outlive the
// registrar's use; a temporary cannot bind (the rvalue overload is deleted).
[[nodiscard]] FRT_CORE_API STypeRegistrar MakeTypeRegistrar (const SRegisterContext& Context);
STypeRegistrar MakeTypeRegistrar (const SRegisterContext&& Context) = delete;

// CTypeRegistry::Get().Finalize(), then core_types resolved by name. Main thread; needs no memory pool (fixed storage
// only, like registration: Core-Test's main calls it before any pool exists). Default instances stay lazy
// (GetDefaultInstance), so nothing TLSF-backed is built here.
FRT_CORE_API void FinalizeRegistrations ();

/**
 * The TypeIds of the reflected types Core's own code writes into records (the import-facts types, frt.DataTable),
 * resolved by name at FinalizeRegistrations: never assumed equal to the asset-type indices (EAssetTypeIndex). Main
 * thread writes it once; read-only afterwards. InvalidTypeId before FinalizeRegistrations.
 */
struct SCoreTypeIds
{
	TypeId Unknown = InvalidTypeId;
	TypeId Raw = InvalidTypeId;
	TypeId Texture = InvalidTypeId;
	TypeId Model = InvalidTypeId;
	TypeId Mesh = InvalidTypeId;
	TypeId Material = InvalidTypeId;
	TypeId InputActionMap = InvalidTypeId;
	TypeId InputAction = InvalidTypeId;
	TypeId DataTable = InvalidTypeId;
};

namespace core_types
{
[[nodiscard]] FRT_CORE_API const SCoreTypeIds& Get () noexcept;
}
}
