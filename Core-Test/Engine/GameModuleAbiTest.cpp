// The game module ABI (Engine/GameModule.h, FRT_GAME_API_VERSION; design §6.3.1 "Module ABI", §14.7): every type a game
// module's image and Core exchange - since version 8 the reflection descriptors, the value and validation types, the
// registrar, the reference value types and the opaque upgrade handles; since version 9 (M6 decision 2) SGameContext's new
// members, the registrar's five members, SEnumEntry::FormerNames, SAssetRefConst, the runtime handles, and the pipeline
// interfaces' virtual signatures with every type they pass; since version 10 (M9a decisions 1-8) the payloads SRenderModel,
// SMesh, SMeshSection and SMaterial, Comp_RenderModel, TAssetSpan, MakeMesh and FromMesh, IAssetType's vtable and every
// layout it passes; since version 11 (M10) SGameContext's five references, IComponentPool's vtable with its two version
// accessors, the input payloads and CInputMapEvaluator, the frame a game is ticked with (SGameFrame, SGameInput) and the
// SFlyCameraInput it hands UpdateFlyCamera, and what CAssetManager's members take and give: SAssetQuery with
// its term structs, SDerivedIdentity, SPrimaryAssetId - has its size and member
// offsets pinned here. A layout edit to any of them fails to compile (SGameContext, whose members are references offsetof
// cannot name, fails its test instead) until the version is bumped with it - or, for a change within one ABI version (an
// S0 amendment), ReflectLayoutVersion is or the merge's migration note names it - and this file is updated in the same
// commit, so a module built against the old layout is refused: by the ABI check, or by registration's LayoutVersion
// check. The frozen v10 templates (Core-Test/FrozenTemplates/v10, built by FrozenTemplate-<Name>) prove the other half: game
// code written for version 10 still compiles against these headers with the edits README.md's 'ABI version 11' note lists
// (each marked "// MIGRATION v11:"; MigrationNoteV11Test holds the edits no template needed).
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <cstddef>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <optional>
#include <source_location>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

#include "GameInstance.h"
#include "Assets/AssetRef.h"
#include "Assets/AssetRefConst.h"
#include "Assets/Catalog/Catalog.h"
#include "Assets/KeyWriter.h"
#include "Assets/Manager/AssetManager.h"
#include "Assets/Manager/LoadSet.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Assets/Pipeline/Importers/AssetImporter.h"
#include "Assets/PrimaryAssetId.h"
#include "Assets/Registry/AssetQuery.h"
#include "Assets/Registry/RegistryDelta.h"
#include "Assets/Runtime/AssetHandle.h"
#include "Assets/Runtime/AssetPtr.h"
#include "Assets/Runtime/AssetType.h"
#include "Assets/Runtime/StreamableManager.h"
#include "Assets/Targets.h"
#include "Assets/Validation/DataValidator.h"
#include "Diagnostics/Diagnostics.h"
#include "ECS/ComponentPool.h"
#include "Functional/FunctionRef.h"
#include "Functional/UniqueFunction.h"
#include "Engine/AssetStage.h"
#include "Engine/GameModule.h"
#include "Engine/GameTypes.h"
#include "Assets/Runtime/AssetHeap.h"
#include "Assets/Runtime/AssetSpan.h"
#include "Assets/Types/MeshTypes.h"
#include "Graphics/FlyCamera.h"
#include "Graphics/Mesh.h"
#include "Graphics/Model.h"
#include "Graphics/Render/Material.h"
#include "Input/InputActionData.h"
#include "Input/InputMapEvaluator.h"
#include "Memory/Ref.h"
#include "Reflect/DataTree.h"
#include "Reflect/TypeDesc.h"
#include "Reflect/TypeRegistry.h"
#include "Log/LogCapture.h"

using namespace frt;
using namespace frt::reflect;


namespace
{
struct SAbiTarget
{};
}


// A function whose name may be overloaded: that the overload of exactly this signature exists (naming one that does not
// does not compile). A module resolves an export by its whole signature, so each one a game calls is pinned.
#define FRT_PIN_SIGNATURE(Function, ...) \
	static_assert(std::is_same_v<decltype(static_cast<__VA_ARGS__>(&Function)), __VA_ARGS__>)

// ---- The version ----

static_assert(FRT_GAME_API_VERSION == 11u, "a layout change below goes with a version bump: update this file with it");
static_assert(((FRT_GAME_MODULE_ABI) >> 16u) == FRT_GAME_API_VERSION);
static_assert(ReflectLayoutVersion == 2u);   // 2: SFieldDesc gained KeyField (88 bytes)

// ---- What the pins below assume of the types they are built from ----

static_assert(sizeof(FStringLiteral) == 16u && alignof(FStringLiteral) == 8u);
static_assert(sizeof(FString) == 24u && alignof(FString) == 8u);
static_assert(sizeof(std::span<const FStringLiteral>) == 16u);
static_assert(sizeof(assets::SAssetId64) == 8u);
static_assert(sizeof(HDataNode) == 16u);   // passed by value to SCustomOps::ReadTree
static_assert(sizeof(EKind) == 1u && static_cast<uint32>(EKind::Custom) == 22u && KindCount == 26u);
// Reserved by the gameplay addendum ([G1]-[G3]); CTypeRegistry refuses the three kinds in M5.
static_assert(
	static_cast<uint32>(EKind::EntityRef) == 23u && static_cast<uint32>(EKind::GameplayTag) == 24u
	&& static_cast<uint32>(EKind::GameplayTagContainer) == 25u);
static_assert(
	sizeof(ETypeRole) == 1u && static_cast<uint32>(ETypeRole::ImporterSettings) == 3u
	&& static_cast<uint32>(ETypeRole::Component) == 4u);
static_assert(
	sizeof(EFieldFlags) == 4u && static_cast<uint32>(EFieldFlags::TagAsName) == (1u << 14u)
	&& static_cast<uint32>(EFieldFlags::CookRowTags) == (1u << 15u));
static_assert(sizeof(EUiHint) == 1u && sizeof(ESeverity) == 1u);

// ---- Descriptors ----

static_assert(sizeof(STypeDesc) == 232u && alignof(STypeDesc) == 8u);
static_assert(offsetof(STypeDesc, LayoutVersion) == 0u);
static_assert(offsetof(STypeDesc, Name) == 8u);
static_assert(offsetof(STypeDesc, Kind) == 24u);
static_assert(offsetof(STypeDesc, Role) == 25u);
static_assert(offsetof(STypeDesc, PrimaryAlias) == 32u);
static_assert(offsetof(STypeDesc, Size) == 48u);
static_assert(offsetof(STypeDesc, Alignment) == 52u);
static_assert(offsetof(STypeDesc, Version) == 56u);
static_assert(offsetof(STypeDesc, Flags) == 60u);
static_assert(offsetof(STypeDesc, BaseName) == 64u);
static_assert(offsetof(STypeDesc, Fields) == 80u);
static_assert(offsetof(STypeDesc, Upgrades) == 96u);
static_assert(offsetof(STypeDesc, FormerTypeNames) == 112u);
static_assert(offsetof(STypeDesc, Construct) == 128u);
static_assert(offsetof(STypeDesc, Destruct) == 136u);
static_assert(offsetof(STypeDesc, Copy) == 144u);
static_assert(offsetof(STypeDesc, Element) == 152u);
static_assert(offsetof(STypeDesc, TargetTypeName) == 160u);
static_assert(offsetof(STypeDesc, Container) == 176u);
static_assert(offsetof(STypeDesc, Enum) == 184u);
static_assert(offsetof(STypeDesc, Custom) == 192u);
static_assert(offsetof(STypeDesc, ComputedTags) == 200u);
static_assert(offsetof(STypeDesc, ValidateObject) == 216u);
static_assert(offsetof(STypeDesc, Meta) == 224u);

static_assert(sizeof(SFieldDesc) == 88u && alignof(SFieldDesc) == 8u);
static_assert(offsetof(SFieldDesc, Name) == 0u);
static_assert(offsetof(SFieldDesc, Type) == 16u);
static_assert(offsetof(SFieldDesc, Offset) == 24u);
static_assert(offsetof(SFieldDesc, Flags) == 28u);
static_assert(offsetof(SFieldDesc, Bundle) == 32u);
static_assert(offsetof(SFieldDesc, FormerNames) == 48u);
static_assert(offsetof(SFieldDesc, Meta) == 64u);
static_assert(offsetof(SFieldDesc, KeyField) == 72u);   // S0 amendment KeyField: moved here from SFieldMeta

#if FRT_WITH_EDITOR_DATA
static_assert(sizeof(SFieldMeta) == 136u && alignof(SFieldMeta) == 8u);
static_assert(offsetof(SFieldMeta, DisplayName) == 0u);
static_assert(offsetof(SFieldMeta, Tooltip) == 16u);
static_assert(offsetof(SFieldMeta, Category) == 32u);
static_assert(offsetof(SFieldMeta, Unit) == 48u);
static_assert(offsetof(SFieldMeta, Min) == 64u);
static_assert(offsetof(SFieldMeta, Max) == 72u);
static_assert(offsetof(SFieldMeta, UiMin) == 80u);
static_assert(offsetof(SFieldMeta, UiMax) == 88u);
static_assert(offsetof(SFieldMeta, Step) == 96u);
static_assert(offsetof(SFieldMeta, Ui) == 104u);
static_assert(offsetof(SFieldMeta, AllowedTypes) == 112u);
static_assert(offsetof(SFieldMeta, Validate) == 128u);
#endif

static_assert(sizeof(SEnumEntry) == 40u && alignof(SEnumEntry) == 8u);   // v9: FormerNames (M6 decision 8)
static_assert(offsetof(SEnumEntry, Name) == 0u && offsetof(SEnumEntry, Value) == 16u);
static_assert(offsetof(SEnumEntry, FormerNames) == 24u);
static_assert(sizeof(SEnumDesc) == 24u);
static_assert(offsetof(SEnumDesc, Entries) == 0u && offsetof(SEnumDesc, UnderlyingSize) == 16u);
static_assert(offsetof(SEnumDesc, bSigned) == 17u && offsetof(SEnumDesc, bFlags) == 18u);

static_assert(sizeof(SContainerOps) == 64u);
static_assert(offsetof(SContainerOps, GetCount) == 0u);
static_assert(offsetof(SContainerOps, GetElement) == 8u);
static_assert(offsetof(SContainerOps, GetMutableElement) == 16u);
static_assert(offsetof(SContainerOps, ForEach) == 24u);
static_assert(offsetof(SContainerOps, Find) == 32u);
static_assert(offsetof(SContainerOps, Clear) == 40u);
static_assert(offsetof(SContainerOps, Reserve) == 48u);
static_assert(offsetof(SContainerOps, Add) == 56u);

static_assert(sizeof(SCustomOps) == 56u);
static_assert(offsetof(SCustomOps, ReadTree) == 0u);
static_assert(offsetof(SCustomOps, WriteTree) == 8u);
static_assert(offsetof(SCustomOps, ReadCooked) == 16u);
static_assert(offsetof(SCustomOps, WriteCooked) == 24u);
static_assert(offsetof(SCustomOps, Equals) == 32u);
static_assert(offsetof(SCustomOps, TagResult) == 40u);
static_assert(offsetof(SCustomOps, GetTag) == 48u);
// The custom ops' signatures are the contract too: every type they take is pinned above or is a standard one. ReadTree
// reports through an FString, so SDiagnostic is not among them (it crosses the boundary from version 9, through the
// pipeline interfaces below, and is pinned there).
static_assert(std::is_same_v<decltype(SCustomOps::ReadTree), bool (*)(HDataNode, void*, FString*)>);
static_assert(std::is_same_v<decltype(SCustomOps::WriteTree), bool (*)(const void*, CDataTreeBuilder&)>);
static_assert(std::is_same_v<decltype(SCustomOps::ReadCooked), uint32 (*)(std::span<const uint8>, void*)>);
static_assert(std::is_same_v<decltype(SCustomOps::WriteCooked), void (*)(const void*, std::vector<uint8>&)>);
static_assert(std::is_same_v<decltype(SCustomOps::GetTag), bool (*)(const void*, SComputedValue&)>);

static_assert(sizeof(SUpgradeStep) == 16u);
static_assert(offsetof(SUpgradeStep, FromVersion) == 0u && offsetof(SUpgradeStep, Upgrade) == 8u);

static_assert(sizeof(SComputedTagDesc) == 56u);
static_assert(offsetof(SComputedTagDesc, Key) == 0u);
static_assert(offsetof(SComputedTagDesc, Result) == 16u);
static_assert(offsetof(SComputedTagDesc, Compute) == 24u);
static_assert(offsetof(SComputedTagDesc, Flags) == 32u);
static_assert(offsetof(SComputedTagDesc, Unit) == 40u);

// ---- Values and validation ----

static_assert(sizeof(SComputedValue) == 32u);
static_assert(offsetof(SComputedValue, Bits) == 0u && offsetof(SComputedValue, Text) == 8u);

static_assert(sizeof(SValidateLookup) == 32u);
static_assert(offsetof(SValidateLookup, Context) == 0u);
static_assert(offsetof(SValidateLookup, FindPrimary) == 8u);
static_assert(offsetof(SValidateLookup, FindRow) == 16u);
static_assert(offsetof(SValidateLookup, GetTag) == 24u);

static_assert(sizeof(SValidateContext) == 64u);
static_assert(offsetof(SValidateContext, Severity) == 0u);
static_assert(offsetof(SValidateContext, Code) == 4u);
static_assert(offsetof(SValidateContext, FieldPath) == 8u);
static_assert(offsetof(SValidateContext, Message) == 32u);
static_assert(offsetof(SValidateContext, Lookup) == 56u);

// ---- Upgrade handles ----

static_assert(sizeof(SDataNodeRef) == 16u);
static_assert(offsetof(SDataNodeRef, Tree) == 0u && offsetof(SDataNodeRef, Node) == 8u);
static_assert(sizeof(SUpgradeContext) == 8u && offsetof(SUpgradeContext, Impl) == 0u);

// ---- Registration ----

static_assert(sizeof(STypeRegistrar) == 16u);
static_assert(offsetof(STypeRegistrar, Context) == 0u && offsetof(STypeRegistrar, Register) == 8u);

// v9 (M6 decision 2): five members, 16 -> 80 bytes, the same in every configuration.
static_assert(sizeof(SGameTypeRegistrar) == 80u && alignof(SGameTypeRegistrar) == 8u);
static_assert(offsetof(SGameTypeRegistrar, Types) == 0u);
static_assert(offsetof(SGameTypeRegistrar, AssetTypes) == 16u);
static_assert(offsetof(SGameTypeRegistrar, Importers) == 32u);
static_assert(offsetof(SGameTypeRegistrar, Builders) == 48u);
static_assert(offsetof(SGameTypeRegistrar, Validators) == 64u);


namespace
{
// Each member is { void* Context; bool (*Register) (void*, const X*); } with an inline Add, like STypeRegistrar.
template <typename TMember, typename TObject>
constexpr bool IsRegistrarMember = sizeof(TMember) == 16u && offsetof(TMember, Context) == 0u
	&& offsetof(TMember, Register) == 8u && std::is_same_v<decltype(TMember::Register), bool (*)(void*, const TObject*)>
	&& std::is_standard_layout_v<TMember>;
}


static_assert(IsRegistrarMember<assets::SAssetTypeRegistrar, assets::IAssetType>);
static_assert(IsRegistrarMember<assets::SImporterRegistrar, assets::IAssetImporter>);
static_assert(IsRegistrarMember<assets::SBuilderRegistrar, assets::IAssetBuilder>);
static_assert(IsRegistrarMember<assets::SValidatorRegistrar, assets::IDataValidator>);


// The registrar keeps its context by address, so MakeTypeRegistrar takes no temporary (it would dangle by the time the
// module calls Register).
namespace
{
template <typename TContext>
concept CanMakeRegistrarFrom = requires (TContext&& Context) { MakeTypeRegistrar(std::forward<TContext>(Context)); };
}


static_assert(CanMakeRegistrarFrom<SRegisterContext&> && CanMakeRegistrarFrom<const SRegisterContext&>);
static_assert(!CanMakeRegistrarFrom<SRegisterContext> && !CanMakeRegistrarFrom<const SRegisterContext>);


// The same for the adapter every configuration has (the other three fill the dev members).
namespace
{
template <typename TContext>
concept CanMakeAssetTypeRegistrarFrom =
	requires (TContext&& Context) { assets::MakeAssetTypeRegistrar(std::forward<TContext>(Context)); };
}


static_assert(
	CanMakeAssetTypeRegistrarFrom<const SRegisterContext&> && !CanMakeAssetTypeRegistrarFrom<SRegisterContext>);

// ---- SGameContext (v11: the world, the asset manager and its two load sets, the config; §10.7) ----

// Five references, 8 bytes each. offsetof cannot name a reference member (MSVC 14.38 computes the referent's address
// instead), so the order is pinned by GameModuleAbiTest.SGameContextHoldsItsReferencesInTheV11Order below.
static_assert(sizeof(SGameContext) == 40u && alignof(SGameContext) == 8u);
static_assert(std::is_same_v<decltype(SGameContext::World), CWorldScene&>);
static_assert(std::is_same_v<decltype(SGameContext::Assets), assets::CAssetManager&>);
static_assert(std::is_same_v<decltype(SGameContext::WorldAssets), assets::CLoadSet&>);
static_assert(std::is_same_v<decltype(SGameContext::ModuleAssets), assets::CLoadSet&>);
static_assert(std::is_same_v<decltype(SGameContext::Config), const config::CConfig&>);

// ---- Asset references by constant and runtime handles (v9, decisions 2, 5, 51) ----

static_assert(sizeof(assets::SGuid) == 16u);
static_assert(sizeof(assets::SAssetRefConst) == 32u && alignof(assets::SAssetRefConst) == 8u);
static_assert(offsetof(assets::SAssetRefConst, Guid) == 0u && offsetof(assets::SAssetRefConst, Path) == 16u);
static_assert(sizeof(assets::HAsset) == 8u && alignof(assets::HAsset) == 4u);
static_assert(offsetof(assets::HAsset, Index) == 0u && offsetof(assets::HAsset, Generation) == 4u);
static_assert(
	sizeof(assets::TAssetHandle<SAbiTarget>) == 8u && offsetof(assets::TAssetHandle<SAbiTarget>, Handle) == 0u);
static_assert(
	std::is_trivially_copyable_v<assets::HAsset> && std::is_trivially_copyable_v<assets::TAssetHandle<SAbiTarget>>);
// TAssetPtr's one member (an HAsset) and CStreamableHandle's two (uint32 Index, Generation) are private: their sizes are
// the pins, every member function being out of line or over exported functions (the out-of-line rule).
static_assert(sizeof(assets::TAssetPtr<SAbiTarget>) == 8u && alignof(assets::TAssetPtr<SAbiTarget>) == 4u);
static_assert(sizeof(assets::CStreamableHandle) == 8u && alignof(assets::CStreamableHandle) == 4u);
static_assert(
	sizeof(assets::TAssetClone<uint64>) == 16u && offsetof(assets::TAssetClone<uint64>, Value) == 0u
	&& offsetof(assets::TAssetClone<uint64>, Source) == 8u);

// ---- What game code reads from the streamable manager by value (v9, decision 2: request, wait, stats, changes) ----

// The values: game code receives EAssetState (GetState), EAssetChange (GetChanges) and indexes SlotsPerState by state, and
// passes ELoadPriority and EPumpScope. New enumerators are appended; a state needs room below AssetStateCapacity.
static_assert(sizeof(assets::EAssetState) == 1u && assets::AssetStateCount == 12u && assets::AssetStateCapacity == 16u);
static_assert(
	static_cast<uint32>(assets::EAssetState::Registered) == 0u && static_cast<uint32>(assets::EAssetState::Queued) == 1u
	&& static_cast<uint32>(assets::EAssetState::Building) == 2u
	&& static_cast<uint32>(assets::EAssetState::Reading) == 3u
	&& static_cast<uint32>(assets::EAssetState::Decoding) == 4u
	&& static_cast<uint32>(assets::EAssetState::WaitingDeps) == 5u
	&& static_cast<uint32>(assets::EAssetState::Finalizing) == 6u
	&& static_cast<uint32>(assets::EAssetState::Ready) == 7u && static_cast<uint32>(assets::EAssetState::Cached) == 8u
	&& static_cast<uint32>(assets::EAssetState::Failed) == 9u
	&& static_cast<uint32>(assets::EAssetState::Unloading) == 10u
	&& static_cast<uint32>(assets::EAssetState::Unbound) == 11u);
static_assert(
	sizeof(assets::ELoadPriority) == 1u && assets::LoadPriorityCount == 4u
	&& static_cast<uint32>(assets::ELoadPriority::Background) == 0u
	&& static_cast<uint32>(assets::ELoadPriority::Normal) == 1u
	&& static_cast<uint32>(assets::ELoadPriority::High) == 2u
	&& static_cast<uint32>(assets::ELoadPriority::Critical) == 3u);
static_assert(
	sizeof(assets::EAssetChange) == 1u && static_cast<uint32>(assets::EAssetChange::Published) == 0u
	&& static_cast<uint32>(assets::EAssetChange::Reloaded) == 1u
	&& static_cast<uint32>(assets::EAssetChange::Failed) == 2u
	&& static_cast<uint32>(assets::EAssetChange::Unloaded) == 3u
	&& static_cast<uint32>(assets::EAssetChange::Unbound) == 4u);
static_assert(
	sizeof(assets::EPumpScope) == 1u && static_cast<uint32>(assets::EPumpScope::Frame) == 0u
	&& static_cast<uint32>(assets::EPumpScope::Wait) == 1u);

static_assert(sizeof(assets::SStreamableChange) == 24u && alignof(assets::SStreamableChange) == 8u);
static_assert(offsetof(assets::SStreamableChange, Slot) == 0u && offsetof(assets::SStreamableChange, Id) == 8u);
static_assert(
	offsetof(assets::SStreamableChange, Change) == 16u && offsetof(assets::SStreamableChange, ContentVersion) == 20u);

static_assert(sizeof(assets::SStreamingStats) == 192u && alignof(assets::SStreamingStats) == 8u);
static_assert(std::is_same_v<decltype(assets::SStreamingStats::SlotsPerState), uint32[16]>);
static_assert(
	offsetof(assets::SStreamingStats, SlotsPerState) == 0u && offsetof(assets::SStreamingStats, Requests) == 64u);
static_assert(
	offsetof(assets::SStreamingStats, ReadsInFlight) == 68u && offsetof(assets::SStreamingStats, BytesInFlight) == 72u);
static_assert(
	offsetof(assets::SStreamingStats, DecodesQueued) == 80u
	&& offsetof(assets::SStreamingStats, FinalizePending) == 84u);
static_assert(
	offsetof(assets::SStreamingStats, CpuDataResidentBytes) == 88u
	&& offsetof(assets::SStreamingStats, CpuDataBudgetBytes) == 96u);
static_assert(
	offsetof(assets::SStreamingStats, SoftCacheCount) == 104u
	&& offsetof(assets::SStreamingStats, SoftCacheBytes) == 112u);
static_assert(
	offsetof(assets::SStreamingStats, AdmissionWaiting) == 120u
	&& offsetof(assets::SStreamingStats, PublishedTotal) == 128u);
static_assert(
	offsetof(assets::SStreamingStats, FailedTotal) == 136u
	&& offsetof(assets::SStreamingStats, EvictionsTotal) == 144u);
static_assert(
	offsetof(assets::SStreamingStats, AdmissionWaitsTotal) == 152u
	&& offsetof(assets::SStreamingStats, LoadNowTotal) == 160u);
static_assert(
	offsetof(assets::SStreamingStats, SyncLoadsInGameplay) == 168u
	&& offsetof(assets::SStreamingStats, DeterministicWaitsTotal) == 176u);
static_assert(offsetof(assets::SStreamingStats, ReadFailuresTotal) == 184u);

// SLoadingPhaseScope's two members (a manager pointer and a phase number) are private and every member function is out
// of line: its size is the pin.
static_assert(sizeof(assets::SLoadingPhaseScope) == 16u && alignof(assets::SLoadingPhaseScope) == 8u);

// The function wrappers those members take (PumpUntil, CStreamableHandle::OnComplete, ICatalog::ForEachHardDependency):
// a module builds them with inline code and Core uses them, TUniqueFunction through the manager function the module
// instantiated, called with EFunctionOp's values.
static_assert(sizeof(TFunctionRef<bool()>) == 16u && alignof(TFunctionRef<bool()>) == 8u);
static_assert(sizeof(TFunctionRef<void(assets::SAssetId64, bool)>) == 16u);
static_assert(
	sizeof(TUniqueFunction<void(assets::CStreamableHandle&)>) == 48u
	&& alignof(TUniqueFunction<void(assets::CStreamableHandle&)>) == 8u);
static_assert(
	TUniqueFunction<void(assets::CStreamableHandle&)>::InlineSize == 32u
	&& TUniqueFunction<void(assets::CStreamableHandle&)>::InlineAlignment == 8u);
static_assert(
	sizeof(frt::detail::EFunctionOp) == 1u && static_cast<uint32>(frt::detail::EFunctionOp::Relocate) == 0u
	&& static_cast<uint32>(frt::detail::EFunctionOp::Destroy) == 1u
	&& static_cast<uint32>(frt::detail::EFunctionOp::Target) == 2u
	&& static_cast<uint32>(frt::detail::EFunctionOp::IsOnHeap) == 3u);
static_assert(
	std::is_same_v<frt::detail::ManagerFunction, const void* (*)(frt::detail::EFunctionOp, void*, void*) noexcept>);

// ICatalog's const queries, which game code calls through GetCatalog (appended virtuals only), and what Find returns.
static_assert(sizeof(assets::SCatalogEntry) == 12u && alignof(assets::SCatalogEntry) == 4u);
static_assert(offsetof(assets::SCatalogEntry, AssetType) == 0u && offsetof(assets::SCatalogEntry, Type) == 2u);
static_assert(offsetof(assets::SCatalogEntry, Index) == 4u && offsetof(assets::SCatalogEntry, RowType) == 8u);
static_assert(std::is_same_v<
	decltype(&assets::ICatalog::ResolveAlias),
	assets::SAssetId64 (assets::ICatalog::*)(assets::SAssetId64) const>);
static_assert(std::is_same_v<
	decltype(&assets::ICatalog::Find),
	std::optional<assets::SCatalogEntry> (assets::ICatalog::*)(assets::SAssetId64) const>);
static_assert(std::is_same_v<
	decltype(&assets::ICatalog::ForEachHardDependency),
	void (assets::ICatalog::*)(assets::SAssetId64, TFunctionRef<void(assets::SAssetId64, bool)>) const>);
static_assert(std::is_same_v<
	decltype(&assets::ICatalog::ResolvePath),
	std::optional<assets::SAssetId64> (assets::ICatalog::*)(FStringView) const>);
static_assert(std::is_same_v<
	decltype(&assets::ICatalog::ResolvePrimary),
	std::optional<assets::SAssetId64> (assets::ICatalog::*)(FStringView, FStringView) const>);
static_assert(std::is_same_v<
	decltype(&assets::ICatalog::ResolveRow),
	std::optional<assets::SAssetId64> (assets::ICatalog::*)(assets::SAssetId64, FStringView) const>);
static_assert(std::is_same_v<
	decltype(&assets::ICatalog::GetDebugName),
	void (assets::ICatalog::*)(assets::SAssetId64, FString&) const>);
static_assert(std::is_same_v<decltype(&assets::ICatalog::IsInitialScanComplete), bool (assets::ICatalog::*)() const>);
static_assert(std::is_same_v<decltype(&assets::ICatalog::GetNextDeadline), double (assets::ICatalog::*)() const>);
static_assert(sizeof(std::optional<assets::SCatalogEntry>) == 16u && sizeof(std::optional<assets::SAssetId64>) == 16u);
// A record's persistent id, so the manager's slots carry it and a zero-GUID import resolves to the owner's own sub-asset
// (§4.5).
static_assert(std::is_same_v<
	decltype(&assets::ICatalog::FindAssetId),
	std::optional<assets::SAssetId> (assets::ICatalog::*)(assets::SAssetId64) const>);
static_assert(sizeof(std::optional<assets::SAssetId>) == 32u);   // SAssetId itself: below, with the pipeline's types
// Bundles, primary names and what runtime queries read, in this order after FindAssetId. The slots themselves are held by
// GameModuleAbiTest.ICatalogsVtableKeepsItsSlotOrder below. SCatalogView, which GetView answers, is Core's own: Catalog.h
// declares its name alone, so nothing a module compiles depends on its layout.
static_assert(
	std::is_same_v<
		decltype(&assets::ICatalog::ForEachBundleMember),
		bool (assets::ICatalog::*)(assets::SAssetId64, FStringView, TFunctionRef<void(assets::SAssetId64)>) const>);
static_assert(std::is_same_v<
	decltype(&assets::ICatalog::ForEachPrimary),
	void (assets::ICatalog::*)(FStringView, TFunctionRef<void(FStringView, assets::SAssetId64)>) const>);
static_assert(std::is_same_v<
	decltype(&assets::ICatalog::GetPrimaryId),
	bool (assets::ICatalog::*)(assets::SAssetId64, assets::SPrimaryAssetId&) const>);
static_assert(
	std::is_same_v<decltype(&assets::ICatalog::GetView), const assets::SCatalogView* (assets::ICatalog::*)() const>);
static_assert(
	std::is_same_v<
		decltype(&assets::ICatalog::ForEachOmittedBundleMember),
		void (assets::ICatalog::*)(assets::SAssetId64, FStringView, TFunctionRef<void(assets::SAssetId64)>) const>);
static_assert(std::is_same_v<decltype(&assets::ICatalog::HasPathLookup), bool (assets::ICatalog::*)() const>);
// The assets whose labels are not known yet, appended after HasPathLookup.
static_assert(sizeof(assets::UnlabelledAsset_D) == 16u && alignof(assets::UnlabelledAsset_D) == 8u);
static_assert(offsetof(assets::UnlabelledAsset_D, Id) == 0u && offsetof(assets::UnlabelledAsset_D, bPending) == 8u);
static_assert(std::is_same_v<
	decltype(&assets::ICatalog::FindUnlabelledAsset),
	assets::UnlabelledAsset_D (assets::ICatalog::*)(assets::SAssetId64, FStringView) const>);
static_assert(std::is_same_v<
	decltype(&assets::ICatalog::ForEachPendingHardDependency),
	void (assets::ICatalog::*)(assets::SAssetId64, TFunctionRef<void(assets::SAssetId64)>) const>);
static_assert(
	std::is_same_v<decltype(&assets::ICatalog::HoldsChangeOf), bool (assets::ICatalog::*)(assets::SAssetId64) const>);
// ---- The pipeline interfaces (v9, decisions 2, 3, 30): virtual signatures and every type they pass ----

// Declaration order is vtable order; these pin each virtual's signature (a reorder is the headers' "never reorder" rule).
static_assert(std::is_same_v<
	decltype(&assets::IAssetImporter::GetInfo),
	const assets::SImporterDesc& (assets::IAssetImporter::*)() const noexcept>);
static_assert(std::is_same_v<
	decltype(&assets::IAssetImporter::Analyze),
	bool (assets::IAssetImporter::*)(
		const assets::SAnalyzeInput&,
		const assets::SResolvedSettings&,
		assets::SAnalyzeResult&) const>);
static_assert(
	std::is_same_v<
		decltype(&assets::IAssetImporter::GetBuilds),
		void (assets::IAssetImporter::*)(const assets::SAnalyzeResult&, std::vector<assets::SBuildRequest>&) const>);
static_assert(
	std::is_same_v<
		decltype(&assets::IAssetImporter::Translate),
		assets::EBuildResult (assets::IAssetImporter::*)(
			assets::IBuildContext&,
			const assets::SResolvedSettings&,
			assets::SBuildOutputs&) const>);
static_assert(std::is_same_v<
	decltype(&assets::IAssetBuilder::GetInfo),
	const assets::SAssetBuilderInfo& (assets::IAssetBuilder::*)() const>);
static_assert(
	std::is_same_v<
		decltype(&assets::IAssetBuilder::WriteKeySettings),
		void (assets::IAssetBuilder::*)(
			const assets::SResolvedSettings&,
			const assets::STargetView&,
			assets::CKeyWriter&) const>);
static_assert(
	std::is_same_v<
		decltype(&assets::IAssetBuilder::Build),
		assets::EBuildResult (assets::IAssetBuilder::*)(
			assets::IBuildContext&,
			const assets::SResolvedSettings&,
			assets::SBuildOutputs&) const>);
static_assert(
	std::is_same_v<decltype(&assets::IBuildContext::ReadSource), std::span<const uint8> (assets::IBuildContext::*)()>);
static_assert(std::is_same_v<
	decltype(&assets::IBuildContext::ReadInputFile),
	assets::EInputResult (assets::IBuildContext::*)(FStringView, std::vector<uint8>&)>);
static_assert(
	std::is_same_v<
		decltype(&assets::IBuildContext::GetUpstream),
		assets::EInputResult (assets::IBuildContext::*)(const assets::SAssetId&, FStringView, assets::SBlobView&)>);
static_assert(std::is_same_v<
	decltype(&assets::IBuildContext::GetConfig),
	assets::EInputResult (assets::IBuildContext::*)(FStringView, FStringView, FString&)>);
static_assert(
	std::is_same_v<decltype(&assets::IBuildContext::GetType), TypeId (assets::IBuildContext::*)(FStringView)>);
static_assert(std::is_same_v<
	decltype(&assets::IBuildContext::ResolvePath),
	assets::SAssetId (assets::IBuildContext::*)(FStringView, FStringView)>);
static_assert(std::is_same_v<
	decltype(&assets::IBuildContext::AddReference),
	uint32 (assets::IBuildContext::*)(const assets::SAssetId&, assets::EDepFlags, FStringView)>);
static_assert(std::is_same_v<
	decltype(&assets::IBuildContext::PeekForValidation),
	bool (assets::IBuildContext::*)(FStringView, std::vector<uint8>&)>);
static_assert(
	std::is_same_v<decltype(&assets::IBuildContext::AllocScratch), void* (assets::IBuildContext::*)(size_t, size_t)>);
static_assert(std::is_same_v<
	decltype(&assets::IBuildContext::GetTarget),
	const assets::STargetView& (assets::IBuildContext::*)() const>);
static_assert(
	std::is_same_v<decltype(&assets::IBuildContext::Report), void (assets::IBuildContext::*)(const SDiagnostic&)>);
static_assert(std::is_same_v<decltype(&assets::IBuildContext::IsCancelled), bool (assets::IBuildContext::*)() const>);
static_assert(std::is_same_v<
	decltype(&assets::IBuildContext::GetAsset),
	const assets::SBuildAssetInfo& (assets::IBuildContext::*)() const>);
// After GetAsset, in this order: intermediates and remaps (M9a decisions 12, 16), the external tools (M9c decision 50) and
// the renames of SubAssets.Renamed, for a builder that gives its sub-assets their ids. The tool types are Core's alone and
// not pinned: a module's RunTool is answered Missing, since tools come from Core's code list.
static_assert(std::is_same_v<
	decltype(&assets::IBuildContext::GetIntermediate),
	assets::EInputResult (assets::IBuildContext::*)(FStringView, assets::SBlobView&)>);
static_assert(std::is_same_v<
	decltype(&assets::IBuildContext::GetSubAssetRemap),
	bool (assets::IBuildContext::*)(FStringView, assets::SAssetId&, assets::EAssetTypeIndex&)>);
static_assert(std::is_same_v<
	decltype(&assets::IBuildContext::RunTool),
	assets::EInputResult (assets::IBuildContext::*)(const assets::SToolRequest&, assets::SToolResult&)>);
static_assert(std::is_same_v<decltype(&assets::IBuildContext::HasTranslate), bool (assets::IBuildContext::*)() const>);
static_assert(std::is_same_v<
	decltype(&assets::IBuildContext::GetSubAssetRenames),
	void (assets::IBuildContext::*)(std::vector<std::pair<FString, FString>>&)>);
static_assert(
	std::is_same_v<decltype(&assets::IBuildContext::GetSubAssetId), uint64 (assets::IBuildContext::*)(FStringView)>);
static_assert(std::is_same_v<
	decltype(&assets::IDataValidator::GetInfo),
	assets::SDataValidatorInfo (assets::IDataValidator::*)() const noexcept>);
static_assert(
	std::is_same_v<
		decltype(&assets::IDataValidator::Validate),
		void (assets::IDataValidator::*)(const assets::SDataValidatorLookup&, assets::SDataValidateContext&) const>);

// The enums they carry: sizes and every enumerator's value (new ones are appended).
static_assert(
	sizeof(assets::EBuildResult) == 1u && static_cast<uint32>(assets::EBuildResult::Ok) == 0u
	&& static_cast<uint32>(assets::EBuildResult::Failed) == 1u
	&& static_cast<uint32>(assets::EBuildResult::NeedInputs) == 2u
	&& static_cast<uint32>(assets::EBuildResult::Cancelled) == 3u);
static_assert(
	sizeof(assets::EInputResult) == 1u && static_cast<uint32>(assets::EInputResult::Ok) == 0u
	&& static_cast<uint32>(assets::EInputResult::Missing) == 1u
	&& static_cast<uint32>(assets::EInputResult::NotReady) == 2u
	&& static_cast<uint32>(assets::EInputResult::Failed) == 3u);
static_assert(
	sizeof(assets::ECachePolicy) == 1u && static_cast<uint32>(assets::ECachePolicy::Store) == 0u
	&& static_cast<uint32>(assets::ECachePolicy::Transient) == 1u);
static_assert(
	sizeof(assets::EOutputDestination) == 1u && static_cast<uint32>(assets::EOutputDestination::Cpu) == 0u
	&& static_cast<uint32>(assets::EOutputDestination::GpuBuffer) == 1u
	&& static_cast<uint32>(assets::EOutputDestination::GpuTexture) == 2u);
static_assert(
	sizeof(assets::ETargetFacet) == 1u && static_cast<uint32>(assets::ETargetFacet::None) == 0u
	&& static_cast<uint32>(assets::ETargetFacet::Rhi) == 1u
	&& static_cast<uint32>(assets::ETargetFacet::Platform) == 2u);
static_assert(
	sizeof(assets::EAssetTypeIndex) == 2u && sizeof(assets::EImportStatus) == 1u && sizeof(assets::ERecordFlags) == 2u
	&& sizeof(assets::EDepFlags) == 2u && sizeof(assets::ETagType) == 1u && sizeof(TypeId) == 2u);
static_assert(sizeof(FStringView) == 16u && sizeof(hash::SContentHash) == 20u);

// Standard containers are larger in Debug (_ITERATOR_DEBUG_LEVEL 2 adds a container proxy pointer), and a module is always
// built in its host's configuration (a Debug game module with the Debug engine), so the pins of types that hold them are
// written over these sizes: they pin member order and padding in every configuration, and the literal values in the
// comments outside Debug.
constexpr uint32 VectorBytes = sizeof(std::vector<uint8>);                    // 24 (Debug: 32)
constexpr uint32 PathBytes = sizeof(std::filesystem::path);                   // 32 (Debug: 40)
constexpr uint32 SharedPtrBytes = sizeof(std::shared_ptr<const CDataTree>);   // 16
static_assert(VectorBytes % 8u == 0u && PathBytes % 8u == 0u && SharedPtrBytes == 16u);
static_assert(
	sizeof(std::vector<SDiagnostic>) == VectorBytes && sizeof(std::vector<std::pair<FString, FString>>) == VectorBytes);
#if _ITERATOR_DEBUG_LEVEL == 0
static_assert(VectorBytes == 24u && PathBytes == 32u);
#endif

static_assert(sizeof(assets::SGuid) == 16u && alignof(assets::SGuid) == 1u);
static_assert(sizeof(assets::SAssetId) == 24u && alignof(assets::SAssetId) == 8u);
static_assert(offsetof(assets::SAssetId, Guid) == 0u && offsetof(assets::SAssetId, SubId) == 16u);

static_assert(sizeof(SDiagnostic) == 112u && alignof(SDiagnostic) == 8u);
static_assert(offsetof(SDiagnostic, Severity) == 0u && offsetof(SDiagnostic, Code) == 4u);
static_assert(offsetof(SDiagnostic, Subject) == 8u && offsetof(SDiagnostic, File) == 32u);
static_assert(offsetof(SDiagnostic, Line) == 56u && offsetof(SDiagnostic, Column) == 60u);
static_assert(offsetof(SDiagnostic, FieldPath) == 64u && offsetof(SDiagnostic, Message) == 88u);

// Builders (Assets/Pipeline/Builders/AssetBuilder.h, Assets/Targets.h).
static_assert(sizeof(assets::SAssetBuilderInfo) == 56u && alignof(assets::SAssetBuilderInfo) == 8u);
static_assert(offsetof(assets::SAssetBuilderInfo, Name) == 0u && offsetof(assets::SAssetBuilderInfo, Version) == 16u);
static_assert(offsetof(assets::SAssetBuilderInfo, Bucket) == 32u && offsetof(assets::SAssetBuilderInfo, Facet) == 48u);
static_assert(
	offsetof(assets::SAssetBuilderInfo, bNeedsRhi) == 49u
	&& offsetof(assets::SAssetBuilderInfo, bDeterministic) == 50u);
static_assert(
	offsetof(assets::SAssetBuilderInfo, bThreadSafe) == 51u && offsetof(assets::SAssetBuilderInfo, Cache) == 52u);
static_assert(
	sizeof(assets::SBlobView) == 40u && offsetof(assets::SBlobView, Bytes) == 0u
	&& offsetof(assets::SBlobView, Hash) == 16u);
static_assert(sizeof(assets::SBuildAssetInfo) == 56u && alignof(assets::SBuildAssetInfo) == 8u);
static_assert(offsetof(assets::SBuildAssetInfo, Id) == 0u && offsetof(assets::SBuildAssetInfo, Id64) == 24u);
static_assert(
	offsetof(assets::SBuildAssetInfo, MountPath) == 32u && offsetof(assets::SBuildAssetInfo, AssetType) == 48u);
static_assert(offsetof(assets::SBuildAssetInfo, Type) == 50u && offsetof(assets::SBuildAssetInfo, RowType) == 52u);
// SBuildOutputValue: 56 bytes, Destination at 48; SBuildOutputs: 48 bytes, Tags at 24.
static_assert(
	sizeof(assets::SBuildOutputValue) == 32u + VectorBytes && offsetof(assets::SBuildOutputValue, Name) == 0u);
static_assert(
	offsetof(assets::SBuildOutputValue, Bytes) == 24u
	&& offsetof(assets::SBuildOutputValue, Destination) == 24u + VectorBytes
	&& offsetof(assets::SBuildOutputValue, bOptional) == 25u + VectorBytes);
static_assert(
	sizeof(assets::SBuildOutputs) == 2u * VectorBytes && offsetof(assets::SBuildOutputs, Values) == 0u
	&& offsetof(assets::SBuildOutputs, Tags) == VectorBytes);
static_assert(std::is_same_v<decltype(assets::SBuildOutputs::Values), std::vector<assets::SBuildOutputValue>>);
static_assert(std::is_same_v<decltype(assets::SBuildOutputs::Tags), std::vector<std::pair<FString, FString>>>);
static_assert(
	sizeof(assets::SBuildRequest) == 24u && offsetof(assets::SBuildRequest, Builder) == 0u
	&& offsetof(assets::SBuildRequest, SubId) == 16u);
static_assert(
	sizeof(assets::STargetView) == 32u && offsetof(assets::STargetView, Rhi) == 0u
	&& offsetof(assets::STargetView, Name) == 16u);
// CKeyWriter: a game builder's WriteKeySettings calls its members, all out of line but HasError and GetError, which read
// its private Error member; KeyWriter.h is a source of every builder's key (BuilderVersions.inl), so instead of moving
// them out of line the size is pinned here and Error's offset by GameModuleAbiTest.CKeyWriterKeepsItsErrorWhereInlineCodeReadsIt.
static_assert(sizeof(assets::CKeyWriter) == VectorBytes + 24u && alignof(assets::CKeyWriter) == 8u);   // 48

// Importers (Assets/Pipeline/Importers/AssetImporter.h, Assets/Pipeline/ImporterTable.h, Assets/Registry/RegistryDelta.h).
static_assert(sizeof(assets::SImporterDesc) == 80u && alignof(assets::SImporterDesc) == 8u);
static_assert(offsetof(assets::SImporterDesc, Name) == 0u && offsetof(assets::SImporterDesc, Extensions) == 16u);
static_assert(
	offsetof(assets::SImporterDesc, AnalyzeVersion) == 32u && offsetof(assets::SImporterDesc, MainType) == 48u);
static_assert(
	offsetof(assets::SImporterDesc, SettingsType) == 56u && offsetof(assets::SImporterDesc, bAvailable) == 72u);
// SAnalyzeContext: the registry makes it and a module reads it, so it grows by appending.
static_assert(sizeof(assets::SAnalyzeContext) == 48u);
static_assert(
	offsetof(assets::SAnalyzeContext, FilterUser) == 0u && offsetof(assets::SAnalyzeContext, IsTypeIncluded) == 8u);
static_assert(offsetof(assets::SAnalyzeContext, TreeCache) == 16u && offsetof(assets::SAnalyzeContext, Lookup) == 24u);
static_assert(offsetof(assets::SAnalyzeContext, Timings) == 32u);
static_assert(offsetof(assets::SAnalyzeContext, Mounts) == 40u);
static_assert(std::is_same_v<decltype(assets::SAnalyzeContext::IsTypeIncluded), bool (*)(const void*, TypeId)>);
static_assert(std::is_same_v<decltype(assets::SAnalyzeContext::Lookup), const SValidateLookup*>);
static_assert(std::is_same_v<decltype(assets::SAnalyzeContext::Mounts), const assets::CMountTable*>);
// SAnalyzeInput: 88 bytes, SourceFile at 56, Context at 80.
static_assert(sizeof(assets::SAnalyzeInput) == 56u + PathBytes);
static_assert(offsetof(assets::SAnalyzeInput, FileMountPath) == 0u && offsetof(assets::SAnalyzeInput, Path) == 24u);
static_assert(
	offsetof(assets::SAnalyzeInput, SourceFile) == 24u + PathBytes
	&& offsetof(assets::SAnalyzeInput, Context) == 48u + PathBytes);
// SAnalyzeResult: 200 bytes; SubEntries 56, Edges 80, Companions 104, Diagnostics 128, ContentHash 152 (21 bytes),
// bSourceChanged 173, bThroughRedirect 174, bComputedTagsDeferred 175, DeferredTree 176, DeferredRowType 192.
static_assert(
	sizeof(assets::SAnalyzeResult) == 64u + 5u * VectorBytes + SharedPtrBytes && alignof(assets::SAnalyzeResult) == 8u);
static_assert(offsetof(assets::SAnalyzeResult, Type) == 0u && offsetof(assets::SAnalyzeResult, AssetType) == 2u);
static_assert(offsetof(assets::SAnalyzeResult, Status) == 4u && offsetof(assets::SAnalyzeResult, Flags) == 6u);
static_assert(offsetof(assets::SAnalyzeResult, PrimaryName) == 8u && offsetof(assets::SAnalyzeResult, Tags) == 32u);
static_assert(
	offsetof(assets::SAnalyzeResult, SubEntries) == 32u + VectorBytes
	&& offsetof(assets::SAnalyzeResult, Edges) == 32u + 2u * VectorBytes);
static_assert(
	offsetof(assets::SAnalyzeResult, Companions) == 32u + 3u * VectorBytes
	&& offsetof(assets::SAnalyzeResult, Diagnostics) == 32u + 4u * VectorBytes);
static_assert(sizeof(std::optional<hash::SContentHash>) == 21u && alignof(std::optional<hash::SContentHash>) == 1u);
static_assert(
	offsetof(assets::SAnalyzeResult, ContentHash) == 32u + 5u * VectorBytes
	&& offsetof(assets::SAnalyzeResult, bSourceChanged) == 53u + 5u * VectorBytes);
static_assert(
	offsetof(assets::SAnalyzeResult, bThroughRedirect) == 54u + 5u * VectorBytes
	&& offsetof(assets::SAnalyzeResult, bComputedTagsDeferred) == 55u + 5u * VectorBytes);
static_assert(
	offsetof(assets::SAnalyzeResult, DeferredTree) == 56u + 5u * VectorBytes
	&& offsetof(assets::SAnalyzeResult, DeferredRowType) == 56u + 5u * VectorBytes + SharedPtrBytes);
static_assert(
	std::is_same_v<decltype(assets::SAnalyzeResult::Tags), std::vector<assets::STagDecl>>
	&& std::is_same_v<decltype(assets::SAnalyzeResult::SubEntries), std::vector<assets::SSubEntryDecl>>
	&& std::is_same_v<decltype(assets::SAnalyzeResult::Edges), std::vector<assets::SEdgeDecl>>
	&& std::is_same_v<decltype(assets::SAnalyzeResult::Companions), std::vector<FString>>
	&& std::is_same_v<decltype(assets::SAnalyzeResult::Diagnostics), std::vector<SDiagnostic>>);
static_assert(
	sizeof(assets::STagValue) == 40u && offsetof(assets::STagValue, Type) == 0u
	&& offsetof(assets::STagValue, Aux) == 4u && offsetof(assets::STagValue, Bits) == 8u
	&& offsetof(assets::STagValue, Text) == 16u);
static_assert(
	sizeof(assets::STagDecl) == 64u && offsetof(assets::STagDecl, Key) == 0u
	&& offsetof(assets::STagDecl, Value) == 24u);
static_assert(
	sizeof(assets::SPendingType) == 48u && offsetof(assets::SPendingType, Name) == 0u
	&& offsetof(assets::SPendingType, TagSchemaHash) == 24u && offsetof(assets::SPendingType, Keys) == 32u);
// SSubEntryDecl: 112 bytes, Pending at 64.
static_assert(sizeof(assets::SSubEntryDecl) == 88u + VectorBytes);
static_assert(offsetof(assets::SSubEntryDecl, Label) == 0u && offsetof(assets::SSubEntryDecl, SubId) == 24u);
static_assert(offsetof(assets::SSubEntryDecl, Type) == 32u && offsetof(assets::SSubEntryDecl, Flags) == 34u);
static_assert(
	offsetof(assets::SSubEntryDecl, Tags) == 40u && offsetof(assets::SSubEntryDecl, Pending) == 40u + VectorBytes);
static_assert(sizeof(assets::SEdgeDecl) == 120u);
static_assert(offsetof(assets::SEdgeDecl, FromSub) == 0u && offsetof(assets::SEdgeDecl, Target) == 8u);
static_assert(offsetof(assets::SEdgeDecl, TargetPath) == 32u && offsetof(assets::SEdgeDecl, Flags) == 56u);
static_assert(offsetof(assets::SEdgeDecl, FieldPath) == 64u && offsetof(assets::SEdgeDecl, ExpectedType) == 88u);
static_assert(offsetof(assets::SEdgeDecl, TargetName) == 96u);
static_assert(
	sizeof(assets::SResolvedSettings) == 16u + VectorBytes && offsetof(assets::SResolvedSettings, Table) == 0u   // 40
	&& offsetof(assets::SResolvedSettings, Values) == 8u
	&& offsetof(assets::SResolvedSettings, AnalyzeHash) == 8u + VectorBytes);
static_assert(
	sizeof(assets::SProvenance) == 32u && offsetof(assets::SProvenance, File) == 0u
	&& offsetof(assets::SProvenance, Line) == 24u && offsetof(assets::SProvenance, RuleIndex) == 28u);
static_assert(
	sizeof(assets::SSettingValue) == 64u && offsetof(assets::SSettingValue, Field) == 0u
	&& offsetof(assets::SSettingValue, Text) == 8u && offsetof(assets::SSettingValue, Source) == 32u);
static_assert(
	sizeof(assets::SSettingsSchema) == 56u && offsetof(assets::SSettingsSchema, Name) == 0u
	&& offsetof(assets::SSettingsSchema, TypeName) == 16u && offsetof(assets::SSettingsSchema, Type) == 32u
	&& offsetof(assets::SSettingsSchema, Fields) == 40u);
static_assert(
	sizeof(assets::SSettingsField) == 72u && offsetof(assets::SSettingsField, Name) == 0u
	&& offsetof(assets::SSettingsField, Kind) == 16u && offsetof(assets::SSettingsField, Default) == 24u
	&& offsetof(assets::SSettingsField, EnumValues) == 48u && offsetof(assets::SSettingsField, bAnalyzeRelevant) == 64u
	&& offsetof(assets::SSettingsField, EnumType) == 66u);   // X6's S0 amendment: in the former padding, nothing moved

// Validators (Assets/Validation/DataValidator.h).
static_assert(
	sizeof(assets::SDataValidatorInfo) == 32u && offsetof(assets::SDataValidatorInfo, Name) == 0u
	&& offsetof(assets::SDataValidatorInfo, TypeName) == 16u);
static_assert(sizeof(assets::SDataValidatorLookup) == 48u);
static_assert(
	offsetof(assets::SDataValidatorLookup, Context) == 0u && offsetof(assets::SDataValidatorLookup, FindPrimary) == 8u);
static_assert(
	offsetof(assets::SDataValidatorLookup, FindRow) == 16u && offsetof(assets::SDataValidatorLookup, GetTag) == 24u);
static_assert(
	offsetof(assets::SDataValidatorLookup, Query) == 32u
	&& offsetof(assets::SDataValidatorLookup, GetMountPath) == 40u);
static_assert(std::is_same_v<
	decltype(assets::SDataValidatorLookup::FindPrimary),
	bool (*)(void*, FStringView, FStringView, assets::SAssetId64*)>);
static_assert(std::is_same_v<
	decltype(assets::SDataValidatorLookup::FindRow),
	bool (*)(void*, assets::SAssetId64, FStringView, uint64, uint64*)>);
static_assert(std::is_same_v<
	decltype(assets::SDataValidatorLookup::GetTag),
	bool (*)(void*, assets::SAssetId64, uint64, FStringView, SComputedValue*)>);
static_assert(std::is_same_v<
	decltype(assets::SDataValidatorLookup::Query),
	bool (*)(void*, FStringView, void*, void (*)(void*, assets::SAssetId64))>);
static_assert(std::is_same_v<
	decltype(assets::SDataValidatorLookup::GetMountPath),
	bool (*)(void*, assets::SAssetId64, FString*)>);
static_assert(
	sizeof(assets::SDataValidateContext) == 16u && offsetof(assets::SDataValidateContext, Context) == 0u
	&& offsetof(assets::SDataValidateContext, ReportFn) == 8u);
static_assert(std::is_same_v<
	decltype(assets::SDataValidateContext::ReportFn),
	void (*)(void*, ESeverity, assets::SAssetId64, FStringView, FStringView)>);

// ---- SMaterial (v10, M9a decision 4) ----

// What game code reads through a TAssetPtr<SMaterial> (one HAsset) and builds for CAssetManager::RegisterTransient and
// SRenderModel::FromMesh. Its textures are TSoftAssetRef<STexture> ids (8 bytes each). 152 bytes in every configuration.
static_assert(sizeof(assets::TAssetPtr<graphics::SMaterial>) == 8u);
constexpr uint32 StringBytes = sizeof(FString);   // 24
static_assert(StringBytes == 24u);
static_assert(sizeof(SColor) == 16u && alignof(SColor) == 4u);
static_assert(
	sizeof(SFlags<graphics::EMaterialFlags>) == 4u && sizeof(graphics::EMaterialFlags) == 4u
	&& static_cast<uint32>(graphics::EMaterialFlags::UseBaseColorTexture) == 1u);
static_assert(
	sizeof(graphics::EAlphaMode) == 1u && static_cast<uint32>(graphics::EAlphaMode::Opaque) == 0u
	&& static_cast<uint32>(graphics::EAlphaMode::Mask) == 1u && static_cast<uint32>(graphics::EAlphaMode::Blend) == 2u);
static_assert(
	std::is_same_v<decltype(graphics::SMaterial::Name), FString>
	&& std::is_same_v<decltype(graphics::SMaterial::DiffuseAlbedo), SColor>
	&& std::is_same_v<decltype(graphics::SMaterial::BaseColorTexture), assets::TSoftAssetRef<graphics::STexture>>
	&& std::is_same_v<
		decltype(graphics::SMaterial::MetallicRoughnessTexture),
		assets::TSoftAssetRef<graphics::STexture>>
	&& std::is_same_v<decltype(graphics::SMaterial::NormalTexture), assets::TSoftAssetRef<graphics::STexture>>
	&& std::is_same_v<decltype(graphics::SMaterial::OcclusionTexture), assets::TSoftAssetRef<graphics::STexture>>
	&& std::is_same_v<decltype(graphics::SMaterial::EmissiveTexture), assets::TSoftAssetRef<graphics::STexture>>
	&& std::is_same_v<decltype(graphics::SMaterial::Flags), SFlags<graphics::EMaterialFlags>>);
static_assert(
	std::is_same_v<decltype(&graphics::SMaterial::IsEmissive), bool (graphics::SMaterial::*)() const noexcept>);
static_assert(alignof(graphics::SMaterial) == 8u);
static_assert(offsetof(graphics::SMaterial, Name) == 0u);
static_assert(offsetof(graphics::SMaterial, DiffuseAlbedo) == 24u);
static_assert(offsetof(graphics::SMaterial, BaseColorTexture) == 40u);
static_assert(offsetof(graphics::SMaterial, Metallic) == 48u);
static_assert(offsetof(graphics::SMaterial, Roughness) == 52u);
static_assert(offsetof(graphics::SMaterial, MetallicRoughnessTexture) == 56u);
static_assert(offsetof(graphics::SMaterial, NormalTexture) == 64u);
static_assert(offsetof(graphics::SMaterial, NormalScale) == 72u);
static_assert(offsetof(graphics::SMaterial, OcclusionTexture) == 80u);
static_assert(offsetof(graphics::SMaterial, OcclusionStrength) == 88u);
static_assert(offsetof(graphics::SMaterial, Emissive) == 92u);
static_assert(offsetof(graphics::SMaterial, EmissiveIntensity) == 108u);
static_assert(offsetof(graphics::SMaterial, EmissiveTexture) == 112u);
static_assert(offsetof(graphics::SMaterial, AlphaMode) == 120u);
static_assert(offsetof(graphics::SMaterial, AlphaCutoff) == 124u);
static_assert(offsetof(graphics::SMaterial, bDoubleSided) == 128u);
static_assert(offsetof(graphics::SMaterial, SpecularFactor) == 132u);
static_assert(offsetof(graphics::SMaterial, Ior) == 136u);
static_assert(offsetof(graphics::SMaterial, Transmission) == 140u);
static_assert(offsetof(graphics::SMaterial, Flags) == 144u);
static_assert(sizeof(graphics::SMaterial) == 152u);

// ---- Models, meshes and their handles (v10, M9a decisions 2, 3, 34) ----

// TAssetSpan (decision 3): { SAssetHeapBlock Block; const T* Data; uint64 Count; }, inline only.
static_assert(sizeof(assets::SAssetHeapBlock) == 8u);
static_assert(sizeof(assets::TAssetSpan<uint32>) == 24u && alignof(assets::TAssetSpan<uint32>) == 8u);
static_assert(
	offsetof(assets::TAssetSpan<uint32>, Block) == 0u && offsetof(assets::TAssetSpan<uint32>, Data) == 8u
	&& offsetof(assets::TAssetSpan<uint32>, Count) == 16u);
// SMeshSection (decision 3), 64 bytes.
static_assert(sizeof(graphics::SMeshSection) == 64u && alignof(graphics::SMeshSection) == 4u);
static_assert(
	offsetof(graphics::SMeshSection, IndexOffset) == 0u && offsetof(graphics::SMeshSection, IndexCount) == 4u
	&& offsetof(graphics::SMeshSection, VertexOffset) == 8u && offsetof(graphics::SMeshSection, VertexCount) == 12u
	&& offsetof(graphics::SMeshSection, MaterialIndex) == 16u && offsetof(graphics::SMeshSection, Reserved) == 20u
	&& offsetof(graphics::SMeshSection, Area) == 24u && offsetof(graphics::SMeshSection, Centroid) == 28u
	&& offsetof(graphics::SMeshSection, BoundsMin) == 40u && offsetof(graphics::SMeshSection, BoundsMax) == 52u);
// SMesh (decision 3): the streams, the sections, the bounds and Flags (bit 0 HasRtStream, bit 1 reserved), 128 bytes.
static_assert(sizeof(graphics::SVertex) == 72u);
static_assert(sizeof(graphics::SMesh) == 128u && alignof(graphics::SMesh) == 8u);
static_assert(
	std::is_same_v<decltype(graphics::SMesh::Vertices), assets::TAssetSpan<graphics::SVertex>>
	&& std::is_same_v<decltype(graphics::SMesh::Indices), assets::TAssetSpan<uint32>>
	&& std::is_same_v<decltype(graphics::SMesh::RtVertices), assets::TAssetSpan<uint8>>
	&& std::is_same_v<decltype(graphics::SMesh::Sections), assets::TAssetSpan<graphics::SMeshSection>>);
static_assert(
	offsetof(graphics::SMesh, Vertices) == 0u && offsetof(graphics::SMesh, Indices) == 24u
	&& offsetof(graphics::SMesh, RtVertices) == 48u && offsetof(graphics::SMesh, Sections) == 72u
	&& offsetof(graphics::SMesh, BoundsMin) == 96u && offsetof(graphics::SMesh, BoundsMax) == 108u
	&& offsetof(graphics::SMesh, Flags) == 120u && offsetof(graphics::SMesh, Reserved) == 124u);
static_assert(assets::MeshFlagHasRtStream == 1u && assets::MeshFlagCpuRtResident == 2u);
// SRenderModel (decision 2): weak handles to its mesh and materials, 32 bytes.
static_assert(sizeof(graphics::SRenderModel) == 32u && alignof(graphics::SRenderModel) == 8u);
static_assert(
	std::is_same_v<decltype(graphics::SRenderModel::Mesh), assets::TAssetHandle<graphics::SMesh>>
	&& std::is_same_v<
		decltype(graphics::SRenderModel::Materials),
		assets::TAssetSpan<assets::TAssetHandle<graphics::SMaterial>>>);
static_assert(offsetof(graphics::SRenderModel, Mesh) == 0u && offsetof(graphics::SRenderModel, Materials) == 8u);
static_assert(sizeof(assets::TAssetHandle<graphics::SMesh>) == 8u);
// Comp_RenderModel (decision 2): the strong handle (an HAsset, 4-byte aligned) and bVisible, 12 bytes.
static_assert(std::is_same_v<decltype(graphics::Comp_RenderModel::Model), assets::TAssetPtr<graphics::SRenderModel>>);
static_assert(
	sizeof(graphics::Comp_RenderModel) == 12u && alignof(graphics::Comp_RenderModel) == 4u
	&& offsetof(graphics::Comp_RenderModel, Model) == 0u && offsetof(graphics::Comp_RenderModel, bVisible) == 8u);
// What makes them in code (decisions 3, 34): MakeMesh and FromMesh.
static_assert(std::is_same_v<
	decltype(&graphics::MakeMesh),
	graphics::SMesh (*)(std::span<const graphics::SVertex>, std::span<const uint32>)>);
static_assert(
	std::is_same_v<
		decltype(&graphics::SRenderModel::FromMesh),
		assets::TAssetPtr<graphics::SRenderModel> (*)(graphics::SMesh&&, assets::TAssetPtr<graphics::SMaterial>)>);

// ---- IAssetType and what it passes (v10, M9a decision 7: frozen at 10; the contexts grow only by appending) ----

// Declaration order is vtable order (~IAssetType, GetInfo, Decode, Finalize, Unload, GetPlaceholder, GetPool,
// GetReloadCost); these pin each virtual's signature.
static_assert(std::has_virtual_destructor_v<assets::IAssetType>);
static_assert(std::is_same_v<
	decltype(&assets::IAssetType::GetInfo),
	const assets::SAssetTypeInfo& (assets::IAssetType::*)() const>);
static_assert(
	std::is_same_v<
		decltype(&assets::IAssetType::Decode),
		assets::EDecodeResult (assets::IAssetType::*)(const assets::SDecodeInput&, assets::SDecodeOutput&) const>);
static_assert(std::is_same_v<
	decltype(&assets::IAssetType::Finalize),
	assets::EFinalizeResult (assets::IAssetType::*)(
		assets::SFinalizeContext&,
		assets::SDecodeOutput&&,
		void*&) const>);
static_assert(std::is_same_v<
	decltype(&assets::IAssetType::Unload),
	void (assets::IAssetType::*)(void*, assets::SUnloadContext&) const>);
static_assert(std::is_same_v<
	decltype(&assets::IAssetType::GetPlaceholder),
	const void* (assets::IAssetType::*)(assets::EPlaceholder, TypeId, TypeId) const>);
static_assert(
	std::is_same_v<decltype(&assets::IAssetType::GetPool), assets::IResidencyPool* (assets::IAssetType::*)() const>);
static_assert(
	std::is_same_v<decltype(&assets::IAssetType::GetReloadCost), uint64 (assets::IAssetType::*)(const void*) const>);
// The enums: sizes and every enumerator's value.
static_assert(
	sizeof(assets::EPlaceholder) == 1u && static_cast<uint32>(assets::EPlaceholder::Loading) == 0u
	&& static_cast<uint32>(assets::EPlaceholder::Failed) == 1u);
static_assert(
	sizeof(assets::EDecodeResult) == 1u && static_cast<uint32>(assets::EDecodeResult::Ok) == 0u
	&& static_cast<uint32>(assets::EDecodeResult::Failed) == 1u);
static_assert(
	sizeof(assets::EFinalizeResult) == 1u && static_cast<uint32>(assets::EFinalizeResult::Done) == 0u
	&& static_cast<uint32>(assets::EFinalizeResult::Continue) == 1u
	&& static_cast<uint32>(assets::EFinalizeResult::Failed) == 2u);
static_assert(
	sizeof(assets::ETrimReason) == 1u && static_cast<uint32>(assets::ETrimReason::Budget) == 0u
	&& static_cast<uint32>(assets::ETrimReason::HighWater) == 1u
	&& static_cast<uint32>(assets::ETrimReason::Opportunistic) == 2u
	&& static_cast<uint32>(assets::ETrimReason::Shutdown) == 3u);
static_assert(
	sizeof(assets::EAssetRole) == 1u && static_cast<uint32>(assets::EAssetRole::Secondary) == 0u
	&& static_cast<uint32>(assets::EAssetRole::Primary) == 1u);
static_assert(
	sizeof(assets::EReloadPolicy) == 1u && static_cast<uint32>(assets::EReloadPolicy::SwapPayload) == 0u
	&& static_cast<uint32>(assets::EReloadPolicy::RefinalizeDependents) == 1u);
static_assert(
	sizeof(assets::EAssetHeapClass) == 1u && static_cast<uint32>(assets::EAssetHeapClass::Payload) == 0u
	&& static_cast<uint32>(assets::EAssetHeapClass::Io) == 1u
	&& static_cast<uint32>(assets::EAssetHeapClass::Decode) == 2u
	&& static_cast<uint32>(assets::EAssetHeapClass::Scratch) == 3u
	&& static_cast<uint32>(assets::EAssetHeapClass::DevMetadata) == 4u
	&& static_cast<uint32>(assets::EAssetHeapClass::Test) == 5u);
// The structs, member by member.
static_assert(
	sizeof(assets::SIssueOrder) == 16u && offsetof(assets::SIssueOrder, Request) == 0u
	&& offsetof(assets::SIssueOrder, Local) == 8u);
static_assert(
	sizeof(assets::SAssetHeapTag) == 8u && offsetof(assets::SAssetHeapTag, Class) == 0u
	&& offsetof(assets::SAssetHeapTag, AssetType) == 2u && offsetof(assets::SAssetHeapTag, LoadSet) == 4u);
static_assert(std::is_same_v<
	decltype(&assets::CAssetHeap::Allocate),
	assets::SAssetHeapBlock (assets::CAssetHeap::*)(uint64, uint32, const assets::SAssetHeapTag&)>);
static_assert(
	sizeof(assets::SDecodeInput) == 56u && offsetof(assets::SDecodeInput, Slot) == 0u
	&& offsetof(assets::SDecodeInput, Id) == 8u && offsetof(assets::SDecodeInput, AssetType) == 16u
	&& offsetof(assets::SDecodeInput, Type) == 18u && offsetof(assets::SDecodeInput, RowType) == 20u
	&& offsetof(assets::SDecodeInput, Chunks) == 24u && offsetof(assets::SDecodeInput, Heap) == 40u
	&& offsetof(assets::SDecodeInput, Tag) == 48u);
static_assert(
	sizeof(assets::SDecodeOutput) == VectorBytes + 80u && offsetof(assets::SDecodeOutput, Blocks) == 0u
	&& offsetof(assets::SDecodeOutput, WorkerPayload) == VectorBytes
	&& offsetof(assets::SDecodeOutput, Values) == VectorBytes + 8u
	&& offsetof(assets::SDecodeOutput, ResidentBytes) == VectorBytes + 40u
	&& offsetof(assets::SDecodeOutput, ErrorCode) == VectorBytes + 48u
	&& offsetof(assets::SDecodeOutput, ErrorText) == VectorBytes + 56u);
static_assert(
	sizeof(assets::SFinalizeContext) == 120u && offsetof(assets::SFinalizeContext, Slot) == 0u
	&& offsetof(assets::SFinalizeContext, Owner) == 8u && offsetof(assets::SFinalizeContext, IssueOrder) == 16u
	&& offsetof(assets::SFinalizeContext, Id) == 32u && offsetof(assets::SFinalizeContext, AssetType) == 40u
	&& offsetof(assets::SFinalizeContext, Type) == 42u && offsetof(assets::SFinalizeContext, RowType) == 44u
	&& offsetof(assets::SFinalizeContext, Step) == 48u && offsetof(assets::SFinalizeContext, bDeterministic) == 52u
	&& offsetof(assets::SFinalizeContext, DeadlineSeconds) == 56u && offsetof(assets::SFinalizeContext, Manager) == 64u
	&& offsetof(assets::SFinalizeContext, ResolveIdFn) == 72u && offsetof(assets::SFinalizeContext, FindSlotFn) == 80u
	&& offsetof(assets::SFinalizeContext, ErrorCode) == 88u && offsetof(assets::SFinalizeContext, ErrorText) == 96u);
static_assert(
	std::is_same_v<
		decltype(assets::SFinalizeContext::ResolveIdFn),
		assets::SAssetId64 (*)(void*, const assets::SAssetId&)>
	&& std::is_same_v<decltype(assets::SFinalizeContext::FindSlotFn), assets::HAsset (*)(void*, assets::SAssetId64)>);
static_assert(
	sizeof(assets::SUnloadContext) == 40u && offsetof(assets::SUnloadContext, Slot) == 0u
	&& offsetof(assets::SUnloadContext, Id) == 8u && offsetof(assets::SUnloadContext, AssetType) == 16u
	&& offsetof(assets::SUnloadContext, Type) == 18u && offsetof(assets::SUnloadContext, bReleasingImage) == 20u
	&& offsetof(assets::SUnloadContext, bShutdown) == 21u && offsetof(assets::SUnloadContext, Owner) == 24u
	&& offsetof(assets::SUnloadContext, bSwapped) == 32u);
static_assert(
	sizeof(assets::SResidencyContext) == 16u && offsetof(assets::SResidencyContext, Frame) == 0u
	&& offsetof(assets::SResidencyContext, bDeterministic) == 8u
	&& offsetof(assets::SResidencyContext, SoftCacheMinFrames) == 12u);
static_assert(
	sizeof(assets::SAssetTypeInfo) == 128u && offsetof(assets::SAssetTypeInfo, Name) == 0u
	&& offsetof(assets::SAssetTypeInfo, FormerNames) == 16u && offsetof(assets::SAssetTypeInfo, Parent) == 32u
	&& offsetof(assets::SAssetTypeInfo, Role) == 48u && offsetof(assets::SAssetTypeInfo, PrimaryAlias) == 56u
	&& offsetof(assets::SAssetTypeInfo, TypeVersion) == 72u && offsetof(assets::SAssetTypeInfo, Runtime) == 80u
	&& offsetof(assets::SAssetTypeInfo, Reload) == 88u && offsetof(assets::SAssetTypeInfo, DocumentType) == 96u
	&& offsetof(assets::SAssetTypeInfo, DocumentBuilder) == 112u);

// ---- Reference value types (§8.3: final from M5; M6 adds member functions only) ----

static_assert(sizeof(assets::TAssetRef<SAbiTarget>) == 8 && sizeof(assets::TRowRef<SAbiTarget>) == 16);
static_assert(sizeof(assets::TSoftAssetRef<SAbiTarget>) == 8 && sizeof(assets::TSoftRowRef<SAbiTarget>) == 16);
static_assert(
	offsetof(assets::TAssetRef<SAbiTarget>, Id) == 0u && offsetof(assets::TSoftAssetRef<SAbiTarget>, Id) == 0u);
static_assert(offsetof(assets::TRowRef<SAbiTarget>, Table) == 0u && offsetof(assets::TRowRef<SAbiTarget>, RowId) == 8u);
static_assert(
	offsetof(assets::TSoftRowRef<SAbiTarget>, Table) == 0u && offsetof(assets::TSoftRowRef<SAbiTarget>, RowId) == 8u);
static_assert(sizeof(assets::SRowKey) == 16u && offsetof(assets::SRowKey, RowId) == 8u);

// ---- Input maps (v11, §14.4): the payloads a game reads and the evaluator it owns ----

static_assert(
	sizeof(input::EInputActionKind) == 1u && static_cast<uint32>(input::EInputActionKind::Button) == 0u
	&& static_cast<uint32>(input::EInputActionKind::Axis) == 1u);
static_assert(sizeof(input::SInputActionData) == 1u && offsetof(input::SInputActionData, Kind) == 0u);
// TArray's own size in bytes, not only in terms of itself: a member added to it would move every struct that holds one, here
// and in a game's sources, while sizes written as sums of sizeof(TArray) went on matching.
static_assert(
	sizeof(TArray<FString>) == 16u && alignof(TArray<FString>) == 8u
	&& sizeof(TArray<input::SInputActionEntry>) == 16u);
static_assert(sizeof(input::SInputActionEntry) == 56u && alignof(input::SInputActionEntry) == 8u);
static_assert(
	offsetof(input::SInputActionEntry, Name) == 0u && offsetof(input::SInputActionEntry, Action) == 24u
	&& offsetof(input::SInputActionEntry, KindOverride) == 32u && offsetof(input::SInputActionEntry, Bindings) == 40u);
static_assert(
	std::is_same_v<decltype(input::SInputActionEntry::Action), assets::TAssetRef<input::SInputActionData>>
	&& std::is_same_v<decltype(input::SInputActionEntry::KindOverride), std::optional<input::EInputActionKind>>
	&& std::is_same_v<decltype(input::SInputActionEntry::Bindings), TArray<FString>>);
static_assert(std::is_same_v<decltype(input::SInputActionMapData::Actions), TArray<input::SInputActionEntry>>);
static_assert(
	sizeof(input::SInputActionMapData) == 16u && alignof(input::SInputActionMapData) == 8u
	&& offsetof(input::SInputActionMapData, Actions) == 0u);
static_assert(sizeof(input::SInputActionState) == 8u && alignof(input::SInputActionState) == 4u);
static_assert(
	offsetof(input::SInputActionState, bDown) == 0u && offsetof(input::SInputActionState, bPressed) == 1u
	&& offsetof(input::SInputActionState, bReleased) == 2u && offsetof(input::SInputActionState, Value) == 4u);

// CInputMapEvaluator: a game holds one by value, so its size is the pin - one pointer to a state Core makes, reads and frees -
// and every member of it is an export.
static_assert(sizeof(input::CInputMapEvaluator) == 8u && alignof(input::CInputMapEvaluator) == 8u);
static_assert(
	std::is_default_constructible_v<input::CInputMapEvaluator>
	&& std::is_constructible_v<input::CInputMapEvaluator, assets::TAssetPtr<input::SInputActionMapData>>
	&& !std::is_convertible_v<assets::TAssetPtr<input::SInputActionMapData>, input::CInputMapEvaluator>);
static_assert(
	std::is_nothrow_move_constructible_v<input::CInputMapEvaluator>
	&& std::is_nothrow_move_assignable_v<input::CInputMapEvaluator>
	&& !std::is_copy_constructible_v<input::CInputMapEvaluator>
	&& !std::is_copy_assignable_v<input::CInputMapEvaluator>);
FRT_PIN_SIGNATURE(
	input::CInputMapEvaluator::SetMap,
	void (input::CInputMapEvaluator::*)(assets::TAssetPtr<input::SInputActionMapData>));
FRT_PIN_SIGNATURE(
	input::CInputMapEvaluator::GetMap,
	const assets::TAssetPtr<input::SInputActionMapData>& (input::CInputMapEvaluator::*)() const noexcept);
FRT_PIN_SIGNATURE(
	input::CInputMapEvaluator::Evaluate,
	void (input::CInputMapEvaluator::*)(const input::CInputSystem*, input::WindowId));
FRT_PIN_SIGNATURE(
	input::CInputMapEvaluator::FindActionState,
	const input::SInputActionState* (input::CInputMapEvaluator::*)(FStringView) const);
FRT_PIN_SIGNATURE(
	input::CInputMapEvaluator::GetActionStates,
	std::span<const input::SInputActionState> (input::CInputMapEvaluator::*)() const);

// The frame a game is ticked with, whose device it evaluates its maps against, and what it makes of its actions for the fly
// camera: Core fills the first and reads the second, by reference both.
static_assert(sizeof(SGameInput) == 24u && alignof(SGameInput) == 8u);
static_assert(
	offsetof(SGameInput, Device) == 0u && offsetof(SGameInput, LookDelta) == 8u
	&& offsetof(SGameInput, ViewAspect) == 16u);
static_assert(sizeof(SGameFrame) == 32u && alignof(SGameFrame) == 8u);
static_assert(
	offsetof(SGameFrame, RealDeltaSeconds) == 0u && offsetof(SGameFrame, GameDeltaSeconds) == 4u
	&& offsetof(SGameFrame, Input) == 8u);
static_assert(sizeof(graphics::SFlyCameraInput) == 28u && alignof(graphics::SFlyCameraInput) == 4u);
static_assert(
	offsetof(graphics::SFlyCameraInput, bActive) == 0u && offsetof(graphics::SFlyCameraInput, LookDelta) == 4u
	&& offsetof(graphics::SFlyCameraInput, Move) == 12u && offsetof(graphics::SFlyCameraInput, Wheel) == 24u);
FRT_PIN_SIGNATURE(
	graphics::UpdateFlyCamera, void (*)(graphics::CCamera&, const graphics::SFlyCameraInput&, float, float));

// ---- CAssetManager and CLoadSet (v11): what a game passes, and each export it calls ----

static_assert(sizeof(assets::SDerivedIdentity) == 24u && alignof(assets::SDerivedIdentity) == 8u);
static_assert(
	offsetof(assets::SDerivedIdentity, Generator) == 0u && offsetof(assets::SDerivedIdentity, ParamsHash) == 16u);
static_assert(sizeof(assets::SPrimaryAssetId) == 32u && alignof(assets::SPrimaryAssetId) == 8u);
static_assert(offsetof(assets::SPrimaryAssetId, AliasId) == 0u && offsetof(assets::SPrimaryAssetId, Name) == 8u);
FRT_PIN_SIGNATURE(assets::SPrimaryAssetId::Parse, std::optional<assets::SPrimaryAssetId> (*)(FStringView));
FRT_PIN_SIGNATURE(assets::SPrimaryAssetId::AppendText, void (assets::SPrimaryAssetId::*)(FString&) const);

// SAssetQuery and its terms, which a game fills by the builder's calls or member by member. New enumerators are appended.
static_assert(
	sizeof(assets::ECompare) == 1u && static_cast<uint32>(assets::ECompare::Eq) == 0u
	&& static_cast<uint32>(assets::ECompare::Ne) == 1u && static_cast<uint32>(assets::ECompare::Lt) == 2u
	&& static_cast<uint32>(assets::ECompare::Le) == 3u && static_cast<uint32>(assets::ECompare::Gt) == 4u
	&& static_cast<uint32>(assets::ECompare::Ge) == 5u && static_cast<uint32>(assets::ECompare::In) == 6u
	&& static_cast<uint32>(assets::ECompare::Prefix) == 7u && static_cast<uint32>(assets::ECompare::Contains) == 8u
	&& static_cast<uint32>(assets::ECompare::Exists) == 9u && static_cast<uint32>(assets::ECompare::Missing) == 10u
	&& static_cast<uint32>(assets::ECompare::Match) == 11u);
static_assert(
	sizeof(assets::ERecordScope) == 1u && static_cast<uint32>(assets::ERecordScope::Assets) == 0u
	&& static_cast<uint32>(assets::ERecordScope::Rows) == 1u
	&& static_cast<uint32>(assets::ERecordScope::SubAssets) == 2u
	&& static_cast<uint32>(assets::ERecordScope::All) == 3u);
static_assert(
	sizeof(assets::ESystemPredicate) == 1u && assets::SystemPredicateCount == 10u
	&& static_cast<uint32>(assets::ESystemPredicate::BrokenRef) == 0u
	&& static_cast<uint32>(assets::ESystemPredicate::Unused) == 1u
	&& static_cast<uint32>(assets::ESystemPredicate::LegacyRef) == 2u
	&& static_cast<uint32>(assets::ESystemPredicate::Excluded) == 3u
	&& static_cast<uint32>(assets::ESystemPredicate::Problem) == 4u
	&& static_cast<uint32>(assets::ESystemPredicate::StaleTags) == 5u
	&& static_cast<uint32>(assets::ESystemPredicate::Primary) == 6u
	&& static_cast<uint32>(assets::ESystemPredicate::Redirected) == 7u
	&& static_cast<uint32>(assets::ESystemPredicate::Unsaved) == 8u
	&& static_cast<uint32>(assets::ESystemPredicate::PendingMeta) == 9u);
static_assert(
	sizeof(assets::EQueryGraphDirection) == 1u && static_cast<uint32>(assets::EQueryGraphDirection::References) == 0u
	&& static_cast<uint32>(assets::EQueryGraphDirection::ReferencedBy) == 1u);
static_assert(
	sizeof(assets::SQueryType) == 32u && offsetof(assets::SQueryType, Name) == 0u
	&& offsetof(assets::SQueryType, bIncludeDerived) == 24u && offsetof(assets::SQueryType, Column) == 28u);
static_assert(
	sizeof(assets::SQueryFolder) == 32u && offsetof(assets::SQueryFolder, MountPath) == 0u
	&& offsetof(assets::SQueryFolder, bRecursive) == 24u && offsetof(assets::SQueryFolder, Column) == 28u);
static_assert(
	sizeof(assets::SQueryLabel) == 32u && offsetof(assets::SQueryLabel, Label) == 0u
	&& offsetof(assets::SQueryLabel, bExclude) == 24u && offsetof(assets::SQueryLabel, Column) == 28u);
static_assert(
	sizeof(assets::SQueryTable) == 56u && offsetof(assets::SQueryTable, Table) == 0u
	&& offsetof(assets::SQueryTable, Name) == 24u && offsetof(assets::SQueryTable, Column) == 48u);
static_assert(
	sizeof(assets::SQueryPredicate) == 40u + VectorBytes && offsetof(assets::SQueryPredicate, Key) == 0u
	&& offsetof(assets::SQueryPredicate, Op) == 24u && offsetof(assets::SQueryPredicate, Values) == 32u
	&& offsetof(assets::SQueryPredicate, Column) == 32u + VectorBytes);
static_assert(std::is_same_v<decltype(assets::SQueryPredicate::Values), std::vector<assets::STagValue>>);
static_assert(
	sizeof(assets::SQueryGraph) == 64u && offsetof(assets::SQueryGraph, Direction) == 0u
	&& offsetof(assets::SQueryGraph, Target) == 8u && offsetof(assets::SQueryGraph, TargetText) == 32u
	&& offsetof(assets::SQueryGraph, bTransitive) == 56u && offsetof(assets::SQueryGraph, Mask) == 58u
	&& offsetof(assets::SQueryGraph, Column) == 60u);
static_assert(
	sizeof(assets::SQuerySystemPredicate) == 8u && offsetof(assets::SQuerySystemPredicate, Predicate) == 0u
	&& offsetof(assets::SQuerySystemPredicate, Column) == 4u);
static_assert(
	sizeof(assets::SQueryText) == 32u && offsetof(assets::SQueryText, Text) == 0u
	&& offsetof(assets::SQueryText, Column) == 24u);
static_assert(
	sizeof(assets::SQueryOrder) == 32u && offsetof(assets::SQueryOrder, Key) == 0u
	&& offsetof(assets::SQueryOrder, bAscending) == 24u && offsetof(assets::SQueryOrder, Column) == 28u);
static_assert(sizeof(assets::SQueryAnyOf) == VectorBytes && offsetof(assets::SQueryAnyOf, Alternatives) == 0u);
static_assert(std::is_same_v<decltype(assets::SQueryAnyOf::Alternatives), std::vector<assets::SAssetQuery>>);
// SAssetQuery: 296 bytes, Records at 96, Tables at 104, Order at 248.
static_assert(sizeof(assets::SAssetQuery) == 56u + 10u * VectorBytes && alignof(assets::SAssetQuery) == 8u);
static_assert(
	offsetof(assets::SAssetQuery, Types) == 0u && offsetof(assets::SAssetQuery, Folders) == VectorBytes
	&& offsetof(assets::SAssetQuery, Labels) == 2u * VectorBytes
	&& offsetof(assets::SAssetQuery, Guids) == 3u * VectorBytes
	&& offsetof(assets::SAssetQuery, Records) == 4u * VectorBytes
	&& offsetof(assets::SAssetQuery, Tables) == 8u + 4u * VectorBytes
	&& offsetof(assets::SAssetQuery, Predicates) == 8u + 5u * VectorBytes
	&& offsetof(assets::SAssetQuery, AnyOfGroups) == 8u + 6u * VectorBytes
	&& offsetof(assets::SAssetQuery, TextTerms) == 8u + 7u * VectorBytes
	&& offsetof(assets::SAssetQuery, Graph) == 8u + 8u * VectorBytes
	&& offsetof(assets::SAssetQuery, SystemPredicates) == 8u + 9u * VectorBytes
	&& offsetof(assets::SAssetQuery, Order) == 8u + 10u * VectorBytes
	&& offsetof(assets::SAssetQuery, LimitCount) == 48u + 10u * VectorBytes
	&& offsetof(assets::SAssetQuery, OffsetCount) == 52u + 10u * VectorBytes);
static_assert(
	std::is_same_v<decltype(assets::SAssetQuery::Types), std::vector<assets::SQueryType>>
	&& std::is_same_v<decltype(assets::SAssetQuery::Folders), std::vector<assets::SQueryFolder>>
	&& std::is_same_v<decltype(assets::SAssetQuery::Labels), std::vector<assets::SQueryLabel>>
	&& std::is_same_v<decltype(assets::SAssetQuery::Guids), std::vector<assets::SAssetId>>
	&& std::is_same_v<decltype(assets::SAssetQuery::Tables), std::vector<assets::SQueryTable>>
	&& std::is_same_v<decltype(assets::SAssetQuery::Predicates), std::vector<assets::SQueryPredicate>>
	&& std::is_same_v<decltype(assets::SAssetQuery::AnyOfGroups), std::vector<assets::SQueryAnyOf>>
	&& std::is_same_v<decltype(assets::SAssetQuery::TextTerms), std::vector<assets::SQueryText>>
	&& std::is_same_v<decltype(assets::SAssetQuery::Graph), std::vector<assets::SQueryGraph>>
	&& std::is_same_v<decltype(assets::SAssetQuery::SystemPredicates), std::vector<assets::SQuerySystemPredicate>>
	&& std::is_same_v<decltype(assets::SAssetQuery::Order), std::optional<assets::SQueryOrder>>);
FRT_PIN_SIGNATURE(assets::SAssetQuery::OfType, assets::SAssetQuery& (assets::SAssetQuery::*)(FStringView, bool));
FRT_PIN_SIGNATURE(assets::SAssetQuery::WithId, assets::SAssetQuery& (assets::SAssetQuery::*)(const assets::SAssetId&));
FRT_PIN_SIGNATURE(assets::SAssetQuery::RowsOf, assets::SAssetQuery& (assets::SAssetQuery::*)(const assets::SAssetId&));
FRT_PIN_SIGNATURE(assets::SAssetQuery::RowsOf, assets::SAssetQuery& (assets::SAssetQuery::*)(FStringView));
FRT_PIN_SIGNATURE(
	assets::SAssetQuery::Where,
	assets::SAssetQuery& (assets::SAssetQuery::*)(FStringView, assets::ECompare, assets::STagValue));
FRT_PIN_SIGNATURE(
	assets::SAssetQuery::Where, assets::SAssetQuery& (assets::SAssetQuery::*)(FStringView, assets::ECompare));
FRT_PIN_SIGNATURE(
	assets::SAssetQuery::WhereIn,
	assets::SAssetQuery& (assets::SAssetQuery::*)(FStringView, std::span<const assets::STagValue>));
FRT_PIN_SIGNATURE(
	assets::SAssetQuery::AnyOf,
	assets::SAssetQuery& (assets::SAssetQuery::*)(std::initializer_list<assets::SAssetQuery>));
FRT_PIN_SIGNATURE(
	assets::SAssetQuery::AnyOf, assets::SAssetQuery& (assets::SAssetQuery::*)(std::vector<assets::SAssetQuery>));
FRT_PIN_SIGNATURE(assets::SAssetQuery::OrderBy, assets::SAssetQuery& (assets::SAssetQuery::*)(FStringView, bool));
FRT_PIN_SIGNATURE(assets::SAssetQuery::Limit, assets::SAssetQuery& (assets::SAssetQuery::*)(uint32, uint32));
FRT_PIN_SIGNATURE(assets::SAssetQuery::Parse, std::optional<assets::SAssetQuery> (*)(FStringView, SDiagnostic*));

// CAssetManager reaches a game by reference; its typed loads, tags and registrations are templates over the untyped exports
// below. A member may be added within a version; one of these does not change without a bump.
FRT_PIN_SIGNATURE(
	assets::CAssetManager::Resolve,
	std::optional<assets::SAssetId64> (assets::CAssetManager::*)(assets::SAssetRefConst) const);
FRT_PIN_SIGNATURE(
	assets::CAssetManager::Resolve, std::optional<assets::SAssetId64> (assets::CAssetManager::*)(FStringView) const);
FRT_PIN_SIGNATURE(
	assets::CAssetManager::Resolve,
	std::optional<assets::SAssetId64> (assets::CAssetManager::*)(const assets::SPrimaryAssetId&) const);
FRT_PIN_SIGNATURE(
	assets::CAssetManager::GetPrimaryAssetIds,
	void (assets::CAssetManager::*)(FStringView, std::vector<assets::SPrimaryAssetId>&) const);
FRT_PIN_SIGNATURE(
	assets::CAssetManager::Query,
	uint32 (assets::CAssetManager::*)(
		const assets::SAssetQuery&,
		std::vector<assets::SAssetId64>&,
		SDiagnostic*) const);
FRT_PIN_SIGNATURE(
	assets::CAssetManager::QueryRows,
	uint32 (assets::CAssetManager::*)(const assets::SAssetQuery&, std::vector<assets::SRowKey>&, SDiagnostic*) const);
FRT_PIN_SIGNATURE(
	assets::CAssetManager::GetTagValue,
	bool (assets::CAssetManager::*)(assets::SAssetId64, FStringView, FStringView, assets::STagValue&) const);
FRT_PIN_SIGNATURE(
	assets::CAssetManager::LoadPrimary,
	assets::CStreamableHandle (assets::CAssetManager::*)(
		const assets::SPrimaryAssetId&,
		std::initializer_list<FStringView>,
		assets::ELoadPriority,
		std::source_location));
FRT_PIN_SIGNATURE(
	assets::CAssetManager::LoadPrimary,
	assets::CStreamableHandle (assets::CAssetManager::*)(
		assets::SAssetId64,
		std::initializer_list<FStringView>,
		assets::ELoadPriority,
		std::source_location));
FRT_PIN_SIGNATURE(
	assets::CAssetManager::LoadPrimaries,
	assets::CStreamableHandle (assets::CAssetManager::*)(
		std::span<const assets::SAssetId64>,
		std::initializer_list<FStringView>,
		assets::ELoadPriority,
		std::source_location));
FRT_PIN_SIGNATURE(
	assets::CAssetManager::LoadByQuery,
	assets::CStreamableHandle (assets::CAssetManager::*)(
		const assets::SAssetQuery&,
		assets::ELoadPriority,
		std::source_location));
FRT_PIN_SIGNATURE(
	assets::CAssetManager::LoadRows,
	assets::CStreamableHandle (assets::CAssetManager::*)(
		std::span<const assets::SRowKey>,
		assets::ELoadPriority,
		std::source_location));
FRT_PIN_SIGNATURE(
	assets::CAssetManager::ChangeBundles,
	void (assets::CAssetManager::*)(
		assets::CStreamableHandle&,
		std::initializer_list<FStringView>,
		std::initializer_list<FStringView>));
FRT_PIN_SIGNATURE(
	assets::CAssetManager::LoadNowSlot,
	assets::HAsset (assets::CAssetManager::*)(assets::SAssetRefConst, std::source_location));
FRT_PIN_SIGNATURE(
	assets::CAssetManager::LoadNowSlot, assets::HAsset (assets::CAssetManager::*)(FStringView, std::source_location));
FRT_PIN_SIGNATURE(
	assets::CAssetManager::TryGetSlot, assets::HAsset (assets::CAssetManager::*)(assets::SAssetRefConst) const);
FRT_PIN_SIGNATURE(
	assets::CAssetManager::TryGetSlot, assets::HAsset (assets::CAssetManager::*)(const assets::SPrimaryAssetId&) const);
FRT_PIN_SIGNATURE(
	assets::CAssetManager::ReadRaw,
	bool (assets::CAssetManager::*)(assets::SAssetRefConst, std::vector<uint8>&, std::source_location));
FRT_PIN_SIGNATURE(
	assets::CAssetManager::RegisterTransientPayload,
	assets::CStreamableHandle (assets::CAssetManager::*)(
		FStringView,
		void*,
		const assets::SDerivedIdentity&,
		std::source_location));
FRT_PIN_SIGNATURE(
	assets::CAssetManager::GetStreamableManager, assets::CStreamableManager& (assets::CAssetManager::*)());
FRT_PIN_SIGNATURE(assets::CAssetManager::GetCatalog, const assets::ICatalog& (assets::CAssetManager::*)() const);
FRT_PIN_SIGNATURE(assets::CAssetManager::IsIdle, bool (assets::CAssetManager::*)() const);

// CLoadSet reaches a game by reference, or as a set of its own: one pointer.
static_assert(sizeof(assets::CLoadSet) == 8u);
FRT_PIN_SIGNATURE(
	assets::CLoadSet::Preload,
	void (assets::CLoadSet::*)(
		std::initializer_list<assets::SAssetRefConst>,
		assets::ELoadPriority,
		std::source_location));
FRT_PIN_SIGNATURE(
	assets::CLoadSet::Preload,
	void (assets::CLoadSet::*)(std::span<const assets::SAssetId64>, assets::ELoadPriority, std::source_location));
FRT_PIN_SIGNATURE(assets::CLoadSet::WaitUntilComplete, bool (assets::CLoadSet::*)(double));
FRT_PIN_SIGNATURE(assets::CLoadSet::IsComplete, bool (assets::CLoadSet::*)() const);
FRT_PIN_SIGNATURE(assets::CLoadSet::Add, void (assets::CLoadSet::*)(assets::CStreamableHandle&&));
FRT_PIN_SIGNATURE(assets::CLoadSet::AddSlot, void (assets::CLoadSet::*)(assets::HAsset));
FRT_PIN_SIGNATURE(assets::CLoadSet::Clear, void (assets::CLoadSet::*)());
FRT_PIN_SIGNATURE(
	assets::CLoadSet::Transition,
	void (*)(
		assets::CLoadSet&,
		assets::CLoadSet&,
		std::span<const assets::SAssetId64>,
		std::initializer_list<FStringView>,
		std::source_location));

// ---- Component pools (v11): a module compiles the pool of each component it names, and Core calls it through this ----

static_assert(std::has_virtual_destructor_v<IComponentPool> && sizeof(IComponentPool) == 8u);
FRT_PIN_SIGNATURE(IComponentPool::GetComponentId, ComponentId (IComponentPool::*)() const);
FRT_PIN_SIGNATURE(IComponentPool::Count, uint32 (IComponentPool::*)() const);
FRT_PIN_SIGNATURE(IComponentPool::Contains, bool (IComponentPool::*)(EntityId) const);
FRT_PIN_SIGNATURE(IComponentPool::Remove, void (IComponentPool::*)(EntityId));
FRT_PIN_SIGNATURE(IComponentPool::EntityAt, EntityId (IComponentPool::*)(uint32) const);
FRT_PIN_SIGNATURE(IComponentPool::CreateEmpty, IComponentPool* (IComponentPool::*)() const);
FRT_PIN_SIGNATURE(IComponentPool::CopyFrom, void (IComponentPool::*)(const IComponentPool&));
FRT_PIN_SIGNATURE(IComponentPool::GetVersion, uint64 (IComponentPool::*)() const);
FRT_PIN_SIGNATURE(IComponentPool::GetStructuralVersion, uint64 (IComponentPool::*)() const);


TEST(GameModuleAbiTest, AGameWithoutTypesNeedsNoRegisterTypesOfItsOwn)
{
	// What FRT_IMPLEMENT_GAME_MODULE's FrtRegisterGameTypes calls for a game that declares no RegisterTypes: GameInstance's
	// own, which registers nothing and leaves the registrar untouched.
	SGameTypeRegistrar registrar;
	GameInstance::RegisterTypes(registrar);
	EXPECT_EQ(registrar.Types.Context, nullptr);
	EXPECT_EQ(registrar.Types.Register, nullptr);
	EXPECT_EQ(registrar.AssetTypes.Register, nullptr);
	EXPECT_EQ(registrar.Importers.Register, nullptr);
	EXPECT_EQ(registrar.Builders.Register, nullptr);
	EXPECT_EQ(registrar.Validators.Register, nullptr);
}

TEST(GameModuleAbiTest, SGameContextHoldsItsReferencesInTheV11Order)
{
	// Five distinct addresses bound in declaration order, then read back slot by slot: a reference member is stored as the
	// address it refers to, so the k-th 8 bytes of the context hold the k-th address. Each slot is compared with what the
	// member of its NAME refers to: the binding follows the declaration, so it alone would hide that WorldAssets and
	// ModuleAssets, two references of one type, had changed places.
	alignas(8) unsigned char objects[5][8] = {};
	const SGameContext context {
		*reinterpret_cast<CWorldScene*>(objects[0]),
		*reinterpret_cast<assets::CAssetManager*>(objects[1]),
		*reinterpret_cast<assets::CLoadSet*>(objects[2]),
		*reinterpret_cast<assets::CLoadSet*>(objects[3]),
		*reinterpret_cast<const config::CConfig*>(objects[4]),
	};
	const void* slots[5] = {};
	static_assert(sizeof(slots) == sizeof(SGameContext));
	std::memcpy(slots, &context, sizeof(slots));
	const struct
	{
		const char* Name;
		const void* Target;
	} members[5] = {
		{ "World", &context.World },
		{ "Assets", &context.Assets },
		{ "WorldAssets", &context.WorldAssets },
		{ "ModuleAssets", &context.ModuleAssets },
		{ "Config", &context.Config },
	};
	for (uint32 i = 0u; i < 5u; ++i)
	{
		EXPECT_EQ(slots[i], static_cast<const void*>(objects[i])) << "slot " << i;
		EXPECT_EQ(slots[i], members[i].Target) << members[i].Name << " is not at offset " << i * 8u;
	}
}


namespace
{
// A game's asset type as v10 accepts it (decisions 7, 8): its own name, a decoder, no pool (its slots are CpuData).
class CGameAssetType final : public assets::IAssetType
{
public:
	explicit CGameAssetType (FStringView Name)
	{
		Info.Name = Name;
		Info.Runtime = this;
	}

	virtual const assets::SAssetTypeInfo& GetInfo () const override { return Info; }

	virtual assets::EDecodeResult Decode (
		const assets::SDecodeInput& /*In*/,
		assets::SDecodeOutput& /*Out*/) const override
	{
		return assets::EDecodeResult::Failed;
	}

	virtual assets::EFinalizeResult Finalize (
		assets::SFinalizeContext& /*Ctx*/,
		assets::SDecodeOutput&& /*In*/,
		void*& /*InOutPayload*/) const override
	{
		return assets::EFinalizeResult::Failed;
	}

	virtual void Unload (void* /*Payload*/, assets::SUnloadContext& /*Ctx*/) const override {}

	virtual const void* GetPlaceholder (
		assets::EPlaceholder /*Kind*/,
		TypeId /*Type*/,
		TypeId /*RowType*/) const override
	{
		static const int placeholder = 0;
		return &placeholder;
	}

	virtual assets::IResidencyPool* GetPool () const override { return nullptr; }

private:
	assets::SAssetTypeInfo Info;
};
}


namespace
{
// The bytes standing for the module image the registration below belongs to (released at the test's end).
uint8 GAbiTestModuleImage[16] = {};
}


// M9a decision 8: from v10 the registrar's AssetTypes member, which every configuration fills, accepts a game asset type
// (MakeModuleAssetTypeRegistrar: a registration its module owns) - and still refuses one that takes a Core type's name,
// with one warning, never an abort. Core-Test calls the member as CGameModule hands it over; the module's release leaves
// the entry released.
TEST(GameModuleAbiTest, TheAssetTypesMemberAcceptsAGameAssetTypeAndRefusesOneNamedAsACoreType)
{
	const SRegisterContext context {
		platform::SModuleImage { GAbiTestModuleImage, GAbiTestModuleImage + sizeof(GAbiTestModuleImage) },
		platform::SCodeStamp {},
		"Core-TestGame"
	};
	SGameTypeRegistrar registrar;
	registrar.AssetTypes = assets::MakeAssetTypeRegistrar(context);
	ASSERT_NE(registrar.AssetTypes.Register, nullptr) << "AssetTypes is filled in every configuration";
	const CGameAssetType accepted("Test.AbiGameAssetType");
	const CGameAssetType clashing("frt.Mesh");
	test::CLogCapture log;
	EXPECT_TRUE(registrar.AssetTypes.Add(accepted)) << "a game asset type is accepted from v10";
	EXPECT_TRUE(assets::CAssetTypeRegistry::Get().Find("Test.AbiGameAssetType").has_value());
	EXPECT_FALSE(registrar.AssetTypes.Add(clashing)) << "a Core type's name is refused";
	ASSERT_EQ(log.GetEntries().size(), 1u) << "one line for the refused registration";
	EXPECT_EQ(log.GetEntries()[0].Level, log::ELevel::Warning);
	EXPECT_TRUE(log.GetEntries()[0].Text.Contains("frt.Mesh")) << log.GetEntries()[0].Line.CStr();
	assets::CAssetTypeRegistry::Get().ReleaseModule(context.Image);
}

// A member Core leaves null - the dev members in Release, every member of a registrar no host filled - refuses through
// its inline Add without a call, which is how code built against an older registrar never notices the members exist.
TEST(GameModuleAbiTest, AMemberCoreLeavesNullRefusesThroughAddWithoutACall)
{
	const SGameTypeRegistrar registrar;
	const CGameAssetType type("Test.NeverRegistered");
	EXPECT_FALSE(registrar.AssetTypes.Add(type));
	// Add only takes the object's address on to Register: an object of another interface never needs to exist.
	EXPECT_FALSE(registrar.Importers.Add(*reinterpret_cast<const assets::IAssetImporter*>(&type)));
	EXPECT_FALSE(registrar.Builders.Add(*reinterpret_cast<const assets::IAssetBuilder*>(&type)));
	EXPECT_FALSE(registrar.Validators.Add(*reinterpret_cast<const assets::IDataValidator*>(&type)));
}


// M9a decision 7 pins IAssetType's vtable, its slot order included, which the signature pins above cannot see (swapping
// Decode and Finalize in the header keeps every signature): a copy of v10's declarations, frozen here, is called through a
// real IAssetType, and each call must land in the virtual of its name. An already-built v10 module's types were compiled
// against this order; Core calling them through another would land each call in another function. Seen failing with
// Decode and Finalize swapped in the frozen copy (the Decode call reached Finalize).
namespace
{
namespace frozen_v10
{
// IAssetType as module ABI 10 froze it (Assets/Runtime/AssetType.h, M9a): the destructor first, then the seven in order.
class IAssetType
{
public:
	virtual ~IAssetType () = default;
	virtual const assets::SAssetTypeInfo& GetInfo () const = 0;
	virtual assets::EDecodeResult Decode (const assets::SDecodeInput& In, assets::SDecodeOutput& Out) const = 0;
	virtual assets::EFinalizeResult Finalize (
		assets::SFinalizeContext& Ctx,
		assets::SDecodeOutput&& In,
		void*& InOutPayload) const = 0;
	virtual void Unload (void* Payload, assets::SUnloadContext& Ctx) const = 0;
	virtual const void* GetPlaceholder (assets::EPlaceholder Kind, TypeId Type, TypeId RowType) const = 0;
	virtual assets::IResidencyPool* GetPool () const = 0;
	virtual uint64 GetReloadCost (const void* Payload) const = 0;
};
}


// Records which of its virtuals a call reached.
class CSlotProbe final : public assets::IAssetType
{
public:
	virtual const assets::SAssetTypeInfo& GetInfo () const override
	{
		Called = "GetInfo";
		return Info;
	}

	virtual assets::EDecodeResult Decode (const assets::SDecodeInput&, assets::SDecodeOutput&) const override
	{
		Called = "Decode";
		return {};
	}

	virtual assets::EFinalizeResult Finalize (assets::SFinalizeContext&, assets::SDecodeOutput&&, void*&) const override
	{
		Called = "Finalize";
		return {};
	}

	virtual void Unload (void*, assets::SUnloadContext&) const override { Called = "Unload"; }

	virtual const void* GetPlaceholder (assets::EPlaceholder, TypeId, TypeId) const override
	{
		Called = "GetPlaceholder";
		return nullptr;
	}

	virtual assets::IResidencyPool* GetPool () const override
	{
		Called = "GetPool";
		return nullptr;
	}

	virtual uint64 GetReloadCost (const void*) const override
	{
		Called = "GetReloadCost";
		return 0u;
	}

	assets::SAssetTypeInfo Info;
	mutable const char* Called = "";
};
}


TEST(GameModuleAbiTest, IAssetTypesVtableKeepsTheSlotOrderVersion10Froze)
{
	CSlotProbe probe;
	// What a module's code compiled against v10's header does with Core's pointer: calls by slot.
	const frozen_v10::IAssetType& frozen =
		*reinterpret_cast<const frozen_v10::IAssetType*>(static_cast<const assets::IAssetType*>(&probe));
	const auto reached = [&probe] { return FString(probe.Called); };
	(void)frozen.GetInfo();
	EXPECT_EQ(reached(), "GetInfo");
	assets::SDecodeInput in;
	assets::SDecodeOutput out;
	(void)frozen.Decode(in, out);
	EXPECT_EQ(reached(), "Decode");
	assets::SFinalizeContext context;
	void* payload = nullptr;
	(void)frozen.Finalize(context, assets::SDecodeOutput {}, payload);
	EXPECT_EQ(reached(), "Finalize");
	assets::SUnloadContext unload;
	frozen.Unload(nullptr, unload);
	EXPECT_EQ(reached(), "Unload");
	(void)frozen.GetPlaceholder(assets::EPlaceholder::Loading, InvalidTypeId, InvalidTypeId);
	EXPECT_EQ(reached(), "GetPlaceholder");
	(void)frozen.GetPool();
	EXPECT_EQ(reached(), "GetPool");
	(void)frozen.GetReloadCost(nullptr);
	EXPECT_EQ(reached(), "GetReloadCost");
}


// The same for ICatalog, which Core implements and game code calls through GetCatalog: a module built before a virtual was
// appended still calls the slots before it. The frozen copy lists every slot in order; a virtual that goes anywhere but
// last shows here.
namespace
{
namespace frozen_v10
{
class ICatalog
{
public:
	virtual ~ICatalog () = default;
	virtual assets::SAssetId64 ResolveAlias (assets::SAssetId64 Id) const = 0;
	virtual std::optional<assets::SCatalogEntry> Find (assets::SAssetId64 Id) const = 0;
	virtual void ForEachHardDependency (
		assets::SAssetId64 Id,
		TFunctionRef<void(assets::SAssetId64, bool)> Visit) const = 0;
	virtual std::optional<assets::SAssetId64> ResolvePath (FStringView MountPath) const = 0;
	virtual std::optional<assets::SAssetId64> ResolvePrimary (FStringView Alias, FStringView Name) const = 0;
	virtual std::optional<assets::SAssetId64> ResolveRow (assets::SAssetId64 Table, FStringView RowKey) const = 0;
	virtual void GetDebugName (assets::SAssetId64 Id, FString& Out) const = 0;
	virtual bool IsInitialScanComplete () const = 0;
	virtual void Tick (assets::EPumpScope Scope) = 0;
	virtual double GetNextDeadline () const = 0;
	virtual void DrainChanged (TFunctionRef<void(assets::SAssetId64)> Visit) = 0;
	virtual std::optional<assets::SAssetId> FindAssetId (assets::SAssetId64 Id) const = 0;
	virtual bool ForEachBundleMember (
		assets::SAssetId64 Id,
		FStringView Bundle,
		TFunctionRef<void(assets::SAssetId64)> Visit) const = 0;
	virtual void ForEachPrimary (
		FStringView Alias,
		TFunctionRef<void(FStringView, assets::SAssetId64)> Visit) const = 0;
	virtual bool GetPrimaryId (assets::SAssetId64 Id, assets::SPrimaryAssetId& Out) const = 0;
	virtual const assets::SCatalogView* GetView () const = 0;
	virtual void ForEachOmittedBundleMember (
		assets::SAssetId64 Id,
		FStringView Bundle,
		TFunctionRef<void(assets::SAssetId64)> Visit) const = 0;
	virtual bool HasPathLookup () const = 0;
	virtual assets::UnlabelledAsset_D FindUnlabelledAsset (assets::SAssetId64 Id, FStringView MountPath) const = 0;
	virtual void ForEachPendingHardDependency (
		assets::SAssetId64 Id,
		TFunctionRef<void(assets::SAssetId64)> Visit) const = 0;
	virtual bool HoldsChangeOf (assets::SAssetId64 Id) const = 0;
};
}


class CCatalogProbe final : public assets::ICatalog
{
public:
	virtual assets::SAssetId64 ResolveAlias (assets::SAssetId64) const override
	{
		Called = "ResolveAlias";
		return {};
	}

	virtual std::optional<assets::SCatalogEntry> Find (assets::SAssetId64) const override
	{
		Called = "Find";
		return {};
	}

	virtual void ForEachHardDependency (assets::SAssetId64, TFunctionRef<void(assets::SAssetId64, bool)>) const override
	{
		Called = "ForEachHardDependency";
	}

	virtual std::optional<assets::SAssetId64> ResolvePath (FStringView) const override
	{
		Called = "ResolvePath";
		return {};
	}

	virtual std::optional<assets::SAssetId64> ResolvePrimary (FStringView, FStringView) const override
	{
		Called = "ResolvePrimary";
		return {};
	}

	virtual std::optional<assets::SAssetId64> ResolveRow (assets::SAssetId64, FStringView) const override
	{
		Called = "ResolveRow";
		return {};
	}

	virtual void GetDebugName (assets::SAssetId64, FString&) const override { Called = "GetDebugName"; }

	virtual bool IsInitialScanComplete () const override
	{
		Called = "IsInitialScanComplete";
		return true;
	}

	virtual void Tick (assets::EPumpScope) override { Called = "Tick"; }

	virtual double GetNextDeadline () const override
	{
		Called = "GetNextDeadline";
		return -1.0;
	}

	virtual void DrainChanged (TFunctionRef<void(assets::SAssetId64)>) override { Called = "DrainChanged"; }

	virtual std::optional<assets::SAssetId> FindAssetId (assets::SAssetId64) const override
	{
		Called = "FindAssetId";
		return {};
	}

	virtual bool ForEachBundleMember (
		assets::SAssetId64,
		FStringView,
		TFunctionRef<void(assets::SAssetId64)>) const override
	{
		Called = "ForEachBundleMember";
		return false;
	}

	virtual void ForEachPrimary (FStringView, TFunctionRef<void(FStringView, assets::SAssetId64)>) const override
	{
		Called = "ForEachPrimary";
	}

	virtual bool GetPrimaryId (assets::SAssetId64, assets::SPrimaryAssetId&) const override
	{
		Called = "GetPrimaryId";
		return false;
	}

	virtual const assets::SCatalogView* GetView () const override
	{
		Called = "GetView";
		return nullptr;
	}

	virtual void ForEachOmittedBundleMember (
		assets::SAssetId64,
		FStringView,
		TFunctionRef<void(assets::SAssetId64)>) const override
	{
		Called = "ForEachOmittedBundleMember";
	}

	virtual bool HasPathLookup () const override
	{
		Called = "HasPathLookup";
		return true;
	}

	virtual assets::UnlabelledAsset_D FindUnlabelledAsset (assets::SAssetId64, FStringView) const override
	{
		Called = "FindUnlabelledAsset";
		return {};
	}

	virtual void ForEachPendingHardDependency (
		assets::SAssetId64,
		TFunctionRef<void(assets::SAssetId64)>) const override
	{
		Called = "ForEachPendingHardDependency";
	}

	virtual bool HoldsChangeOf (assets::SAssetId64) const override
	{
		Called = "HoldsChangeOf";
		return false;
	}

	mutable const char* Called = "";
};
}


TEST(GameModuleAbiTest, ICatalogsVtableKeepsItsSlotOrder)
{
	CCatalogProbe probe;
	frozen_v10::ICatalog& frozen = *reinterpret_cast<frozen_v10::ICatalog*>(static_cast<assets::ICatalog*>(&probe));
	const auto expect = [&probe] (const char* Name)
	{
		EXPECT_STREQ(probe.Called, Name);
		probe.Called = "";
	};
	const assets::SAssetId64 id;
	const auto visitId = [] (assets::SAssetId64) {};
	(void)frozen.ResolveAlias(id);
	expect("ResolveAlias");
	(void)frozen.Find(id);
	expect("Find");
	frozen.ForEachHardDependency(id, [] (assets::SAssetId64, bool) {});
	expect("ForEachHardDependency");
	(void)frozen.ResolvePath("/Project/A.frt");
	expect("ResolvePath");
	(void)frozen.ResolvePrimary("Weapon", "Rifle");
	expect("ResolvePrimary");
	(void)frozen.ResolveRow(id, "Row");
	expect("ResolveRow");
	FString text;
	frozen.GetDebugName(id, text);
	expect("GetDebugName");
	(void)frozen.IsInitialScanComplete();
	expect("IsInitialScanComplete");
	frozen.Tick(assets::EPumpScope::Frame);
	expect("Tick");
	(void)frozen.GetNextDeadline();
	expect("GetNextDeadline");
	frozen.DrainChanged(visitId);
	expect("DrainChanged");
	(void)frozen.FindAssetId(id);
	expect("FindAssetId");
	(void)frozen.ForEachBundleMember(id, "UI", visitId);
	expect("ForEachBundleMember");
	frozen.ForEachPrimary("Weapon", [] (FStringView, assets::SAssetId64) {});
	expect("ForEachPrimary");
	assets::SPrimaryAssetId primary;
	(void)frozen.GetPrimaryId(id, primary);
	expect("GetPrimaryId");
	(void)frozen.GetView();
	expect("GetView");
	frozen.ForEachOmittedBundleMember(id, "UI", visitId);
	expect("ForEachOmittedBundleMember");
	(void)frozen.HasPathLookup();
	expect("HasPathLookup");
	(void)frozen.FindUnlabelledAsset(id, "/Project/A.frt#Part");
	expect("FindUnlabelledAsset");
	frozen.ForEachPendingHardDependency(id, visitId);
	expect("ForEachPendingHardDependency");
	(void)frozen.HoldsChangeOf(id);
	expect("HoldsChangeOf");
}

TEST(GameModuleAbiTest, CKeyWriterKeepsItsErrorWhereInlineCodeReadsIt)
{
	// GetError returns the member itself, so its address gives the offset game code compiled HasError and GetError with.
	assets::CKeyWriter writer;
	writer.WriteStr("", "an empty name is a mistake");
	ASSERT_TRUE(writer.HasError());
	const ptrdiff_t offset = reinterpret_cast<const char*>(&writer.GetError()) - reinterpret_cast<const char*>(&writer);
	EXPECT_EQ(offset, static_cast<ptrdiff_t>(VectorBytes))
		<< "CKeyWriter::Error moved: module ABI 9 compiled its inline "
			"accessors right after its record stack (offset 24; Debug 32)";
}

TEST(GameModuleAbiTest, TheReferenceValueTypesAreNullUntilSet)
{
	const assets::TSoftAssetRef<SAbiTarget> icon;
	EXPECT_TRUE(icon.IsNull());
	const assets::TRowRef<SAbiTarget> row { assets::SAssetId64 { 42u }, 7u };
	EXPECT_FALSE(row.IsNull());
	EXPECT_EQ(row.GetKey(), (assets::SRowKey { assets::SAssetId64 { 42u }, 7u }));
	EXPECT_EQ(row, (assets::TRowRef<SAbiTarget> { assets::SAssetId64 { 42u }, 7u }));
}


// The same for IComponentPool, the other way round: the module compiles the vtable (TComponentPool of its own components) and
// Core calls it. A pool compiled against the header is called through a copy of the slots version 11 pinned.
namespace
{
namespace frozen_v11
{
class IComponentPool
{
public:
	virtual ~IComponentPool () = default;
	virtual ComponentId GetComponentId () const = 0;
	virtual uint32 Count () const = 0;
	virtual bool Contains (EntityId Entity) const = 0;
	virtual void Remove (EntityId Entity) = 0;
	virtual EntityId EntityAt (uint32 DenseIndex) const = 0;
	virtual frt::IComponentPool* CreateEmpty () const = 0;
	virtual void CopyFrom (const frt::IComponentPool& Source) = 0;
	virtual uint64 GetVersion () const = 0;
	virtual uint64 GetStructuralVersion () const = 0;
};
}


class CPoolProbe final : public IComponentPool
{
public:
	virtual ComponentId GetComponentId () const override
	{
		Called = "GetComponentId";
		return {};
	}

	virtual uint32 Count () const override
	{
		Called = "Count";
		return 0u;
	}

	virtual bool Contains (EntityId) const override
	{
		Called = "Contains";
		return false;
	}

	virtual void Remove (EntityId) override { Called = "Remove"; }

	virtual EntityId EntityAt (uint32) const override
	{
		Called = "EntityAt";
		return {};
	}

	virtual IComponentPool* CreateEmpty () const override
	{
		Called = "CreateEmpty";
		return nullptr;
	}

	virtual void CopyFrom (const IComponentPool&) override { Called = "CopyFrom"; }

	virtual uint64 GetVersion () const override
	{
		Called = "GetVersion";
		return 0u;
	}

	virtual uint64 GetStructuralVersion () const override
	{
		Called = "GetStructuralVersion";
		return 0u;
	}

	mutable const char* Called = "";
};
}


TEST(GameModuleAbiTest, IComponentPoolsVtableKeepsItsSlotOrder)
{
	CPoolProbe probe;
	frozen_v11::IComponentPool& frozen =
		*reinterpret_cast<frozen_v11::IComponentPool*>(static_cast<IComponentPool*>(&probe));
	const auto reached = [&probe] { return FString(probe.Called); };
	(void)frozen.GetComponentId();
	EXPECT_EQ(reached(), "GetComponentId");
	(void)frozen.Count();
	EXPECT_EQ(reached(), "Count");
	(void)frozen.Contains({});
	EXPECT_EQ(reached(), "Contains");
	frozen.Remove({});
	EXPECT_EQ(reached(), "Remove");
	(void)frozen.EntityAt(0u);
	EXPECT_EQ(reached(), "EntityAt");
	(void)frozen.CreateEmpty();
	EXPECT_EQ(reached(), "CreateEmpty");
	frozen.CopyFrom(probe);
	EXPECT_EQ(reached(), "CopyFrom");
	(void)frozen.GetVersion();
	EXPECT_EQ(reached(), "GetVersion");
	(void)frozen.GetStructuralVersion();
	EXPECT_EQ(reached(), "GetStructuralVersion");
}
