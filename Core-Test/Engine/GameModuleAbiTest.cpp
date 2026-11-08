// The game module ABI (Engine/GameModule.h, FRT_GAME_API_VERSION; design §6.3.1 "Module ABI", §14.7): every type a game
// module's image and Core exchange since version 8 - the reflection descriptors, the value and validation types, the
// registrar, the reference value types and the opaque upgrade handles - has its size and member offsets pinned here.
// A layout edit to any of them fails to compile until the version is bumped with it - or, for a descriptor change
// within one ABI version (an S0 amendment), ReflectLayoutVersion is - and this file is updated in the same commit, so a
// module built against the old layout is refused: by the ABI check, or by registration's LayoutVersion check.
// The frozen v7 templates (Core-Test/FrozenTemplates/v7, built by FrozenTemplate-<Name>) prove the other half: game code
// written for version 7 still compiles against these headers without an edit.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <cstddef>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

#include "GameInstance.h"
#include "Assets/AssetRef.h"
#include "Engine/GameModule.h"
#include "Engine/GameTypes.h"
#include "Reflect/DataTree.h"
#include "Reflect/TypeDesc.h"
#include "Reflect/TypeRegistry.h"

using namespace frt;
using namespace frt::reflect;


namespace
{
struct SAbiTarget {};
}

// ---- The version ----

static_assert(FRT_GAME_API_VERSION == 8u, "a layout change below goes with a version bump: update this file with it");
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
static_assert(static_cast<uint32>(EKind::EntityRef) == 23u && static_cast<uint32>(EKind::GameplayTag) == 24u
	&& static_cast<uint32>(EKind::GameplayTagContainer) == 25u);
static_assert(sizeof(ETypeRole) == 1u && static_cast<uint32>(ETypeRole::ImporterSettings) == 3u
	&& static_cast<uint32>(ETypeRole::Component) == 4u);
static_assert(sizeof(EFieldFlags) == 4u && static_cast<uint32>(EFieldFlags::TagAsName) == (1u << 14u));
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

static_assert(sizeof(SEnumEntry) == 24u);
static_assert(offsetof(SEnumEntry, Name) == 0u && offsetof(SEnumEntry, Value) == 16u);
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
// reports through an FString, so SDiagnostic (which no pin covers) never crosses the boundary.
static_assert(std::is_same_v<decltype(SCustomOps::ReadTree), bool (*) (HDataNode, void*, FString*)>);
static_assert(std::is_same_v<decltype(SCustomOps::WriteTree), bool (*) (const void*, CDataTreeBuilder&)>);
static_assert(std::is_same_v<decltype(SCustomOps::ReadCooked), uint32 (*) (std::span<const uint8>, void*)>);
static_assert(std::is_same_v<decltype(SCustomOps::WriteCooked), void (*) (const void*, std::vector<uint8>&)>);
static_assert(std::is_same_v<decltype(SCustomOps::GetTag), bool (*) (const void*, SComputedValue&)>);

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
static_assert(sizeof(SGameTypeRegistrar) == 16u && offsetof(SGameTypeRegistrar, Types) == 0u);

// The registrar keeps its context by address, so MakeTypeRegistrar takes no temporary (it would dangle by the time the
// module calls Register).
namespace
{
template <typename TContext>
concept CanMakeRegistrarFrom = requires (TContext&& Context) { MakeTypeRegistrar(std::forward<TContext>(Context)); };
}
static_assert(CanMakeRegistrarFrom<SRegisterContext&> && CanMakeRegistrarFrom<const SRegisterContext&>);
static_assert(!CanMakeRegistrarFrom<SRegisterContext> && !CanMakeRegistrarFrom<const SRegisterContext>);

// ---- Reference value types (§8.3: final from M5; M6 adds member functions only) ----

static_assert(sizeof(assets::TAssetRef<SAbiTarget>) == 8 && sizeof(assets::TRowRef<SAbiTarget>) == 16);
static_assert(sizeof(assets::TSoftAssetRef<SAbiTarget>) == 8 && sizeof(assets::TSoftRowRef<SAbiTarget>) == 16);
static_assert(offsetof(assets::TAssetRef<SAbiTarget>, Id) == 0u && offsetof(assets::TSoftAssetRef<SAbiTarget>, Id) == 0u);
static_assert(offsetof(assets::TRowRef<SAbiTarget>, Table) == 0u && offsetof(assets::TRowRef<SAbiTarget>, RowId) == 8u);
static_assert(offsetof(assets::TSoftRowRef<SAbiTarget>, Table) == 0u && offsetof(assets::TSoftRowRef<SAbiTarget>, RowId) == 8u);
static_assert(sizeof(assets::SRowKey) == 16u && offsetof(assets::SRowKey, RowId) == 8u);


TEST(GameModuleAbiTest, AGameWithoutTypesNeedsNoRegisterTypesOfItsOwn)
{
	// What FRT_IMPLEMENT_GAME_MODULE's FrtRegisterGameTypes calls for a game written for version 7: GameInstance's own,
	// which registers nothing and leaves the registrar untouched.
	SGameTypeRegistrar registrar;
	GameInstance::RegisterTypes(registrar);
	EXPECT_EQ(registrar.Types.Context, nullptr);
	EXPECT_EQ(registrar.Types.Register, nullptr);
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
