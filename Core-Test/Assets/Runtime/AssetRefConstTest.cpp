// FRT_ASSET and SAssetRefConst (Assets/AssetRefConst.h, M6 decision 5): the GUID of a constant is parsed at compile time,
// byte for byte, in the three contexts game code writes it - a namespace-scope constexpr, a function argument and an
// initializer_list (CLoadSet::Preload({ FRT_ASSET(...), ... })) - in every configuration this file compiles in; the
// path-only form leaves the GUID zero; GetIdOf of a GUID constant is MakeAssetId64({ Guid, 0 }) with no lookup. A
// malformed literal does not compile (the static_asserts below cannot show that; the commented lines are what fails).
#include <gtest/gtest.h>

#include <initializer_list>
#include <vector>

#include "Assets/AssetId.h"
#include "Assets/AssetRefConst.h"

using namespace frt;
using namespace frt::assets;


namespace
{
// Context 1: namespace scope.
constexpr SAssetRefConst GuidConstant =
	FRT_ASSET("3f2a9c4e7b1d4e0f9a8b6c5d4e3f2a1b", "/Project/Models/Sponza/Sponza.gltf");
constexpr SAssetRefConst UpperCaseConstant =
	FRT_ASSET("3F2A9C4E7B1D4E0F9A8B6C5D4E3F2A1B", "/Project/Models/Sponza/Sponza.gltf");
constexpr SAssetRefConst PathConstant = FRT_ASSET("/Project/Debug/Box.gltf");
constexpr SAssetRefConst NoHintConstant = FRT_ASSET("00112233445566778899aabbccddeeff", "");

// What fails to compile (uncomment one to see the error):
//   constexpr SAssetRefConst TooShort = FRT_ASSET("3f2a9c4e7b1d4e0f9a8b6c5d4e3f2a1", "/Project/A.frt");
//   constexpr SAssetRefConst NotHex = FRT_ASSET("3f2a9c4e7b1d4e0f9a8b6c5d4e3f2a1g", "/Project/A.frt");
//   constexpr SAssetRefConst Dashed = FRT_ASSET("3f2a9c4e-7b1d-4e0f-9a8b-6c5d4e3f2a1b", "/Project/A.frt");
//   constexpr SAssetRefConst NotAMountPath = FRT_ASSET("Project/A.frt");
//   constexpr SAssetRefConst EmptyPath = FRT_ASSET("");

static_assert(
	GuidConstant.Guid.Bytes[0] == 0x3Fu && GuidConstant.Guid.Bytes[1] == 0x2Au && GuidConstant.Guid.Bytes[15] == 0x1Bu);
static_assert(GuidConstant.Guid == UpperCaseConstant.Guid);
static_assert(GuidConstant.HasGuid() && !GuidConstant.IsNull());
static_assert(GuidConstant.Path == FStringView("/Project/Models/Sponza/Sponza.gltf"));
static_assert(!PathConstant.HasGuid() && PathConstant.Path == FStringView("/Project/Debug/Box.gltf"));
static_assert(NoHintConstant.HasGuid() && NoHintConstant.Path.IsEmpty() && NoHintConstant.Guid.Bytes[10] == 0xAAu);
static_assert(SAssetRefConst {}.IsNull());
static_assert(sizeof(SAssetRefConst) == 32u);

// Context 2: a function argument.
constexpr SAssetRefConst PassThrough (SAssetRefConst Ref) noexcept
{
	return Ref;
}

static_assert(
	PassThrough(FRT_ASSET("0123456789abcdef0123456789abcdef", "/Engine/Fonts/Inter.ttf")).Guid.Bytes[7] == 0xEFu);
static_assert(FRT_ASSET("0123456789abcdef0123456789abcdef", "/Engine/Fonts/Inter.ttf").Guid.Bytes[0] == 0x01u);

// Context 3: an initializer_list, as CLoadSet::Preload takes them.
std::vector<SAssetRefConst> Collect (std::initializer_list<SAssetRefConst> Refs)
{
	return std::vector<SAssetRefConst>(Refs);
}

uint32 CountGuidConstants (std::initializer_list<SAssetRefConst> Refs) noexcept
{
	uint32 count = 0u;
	for (const SAssetRefConst& ref : Refs)
	{
		count += ref.HasGuid() ? 1u : 0u;
	}
	return count;
}
}


TEST(AssetRefConst, TheGuidOfAConstantIsParsedByteForByte)
{
	const SGuid expected = SGuid::Parse("3f2a9c4e7b1d4e0f9a8b6c5d4e3f2a1b").value();
	EXPECT_EQ(GuidConstant.Guid, expected);
	EXPECT_EQ(UpperCaseConstant.Guid, expected);
	EXPECT_EQ(GuidConstant.Path, FStringView("/Project/Models/Sponza/Sponza.gltf"));
}

TEST(AssetRefConst, APathOnlyConstantHasNoGuidAndNoId)
{
	EXPECT_FALSE(PathConstant.HasGuid());
	EXPECT_FALSE(GetIdOf(PathConstant).IsValid());
	EXPECT_EQ(PathConstant.Path, FStringView("/Project/Debug/Box.gltf"));
}

TEST(AssetRefConst, AGuidConstantsIdIsItsMainAssetsId64)
{
	EXPECT_EQ(GetIdOf(GuidConstant), MakeAssetId64(SAssetId { GuidConstant.Guid, 0u }));
	EXPECT_TRUE(GetIdOf(NoHintConstant).IsValid());
}

TEST(AssetRefConst, ConstantsCompileAsArgumentsAndInInitializerLists)
{
	constexpr SAssetRefConst local = FRT_ASSET("ffeeddccbbaa99887766554433221100", "/Project/Local.frt");
	static_assert(local.Guid.Bytes[0] == 0xFFu && local.Guid.Bytes[15] == 0x00u);
	EXPECT_EQ(PassThrough(FRT_ASSET("/Project/A.frt")).Path, FStringView("/Project/A.frt"));

	const std::vector<SAssetRefConst> refs = Collect({
		FRT_ASSET("3f2a9c4e7b1d4e0f9a8b6c5d4e3f2a1b", "/Project/Models/Sponza/Sponza.gltf"),
		FRT_ASSET("/Project/Debug/Box.gltf"), GuidConstant
	});
	ASSERT_EQ(refs.size(), 3u);
	EXPECT_EQ(refs[0].Guid, GuidConstant.Guid);
	EXPECT_FALSE(refs[1].HasGuid());
	EXPECT_EQ(refs[2].Path, GuidConstant.Path);
	EXPECT_EQ(
		CountGuidConstants(
			{ FRT_ASSET("00112233445566778899aabbccddeeff", "/Project/B.frt"), FRT_ASSET("/Project/C.frt") }),
		1u);
}
