// AnchorTextureMountPath (Assets/MountPaths.h; M8 decision 27): a caller's default texture string anchored against the
// requested material path's folder as mount-path arithmetic, which `migrate texture-colorspaces` uses to see the texture a
// recorded default-string use claims. Invariants:
// - a relative string is the requested folder joined with it ('\' separating like '/', "." and empty segments dropped,
//   ".." climbing, the spelling kept); an empty string is no claim;
// - what the arithmetic cannot settle - a rooted string, a ".." above the requested mount's root, a requested path outside
//   every mount - is nullopt without a mount table and the runtime's own join (folder / string, lexically normal,
//   ToMountPath) with one;
// - it equals the runtime's claim, paths::ToMountPath(SMaterial::ResolveTexturePath(string)), for every texture string of
//   every recorded use of both templates' MaterialUses goldens, the runtime side being what a detached material façade
//   hands out for the use's requested path and recorded default (no GPU, no asset stage), with the arithmetic alone and
//   with the template's mount table. The templates are read in place (the goldens; no content file is opened).
// The golden case reads the recordings through the dev-only reader, so it skips in Release.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <filesystem>
#include <memory>
#include <optional>
#include <vector>

#include "Assets/Discovery/Mounts.h"
#include "Assets/MountPaths.h"
#include "Containers/String.h"
#include "EnginePaths.h"
#include "Graphics/Render/Material.h"
#include "Graphics/Render/MaterialLibrary.h"
#include "Graphics/Render/MaterialUseRecorder.h"
#include "Platform/Platform.h"

using namespace frt;
using namespace frt::assets;


namespace
{
// A package-shaped table (no disk access): /Engine and /Project at two folders below Root.
CMountTable MakeTable (const std::filesystem::path& Root)
{
	return CMountTable::ForPackage(Root / "Engine" / "Content", Root / "Content");
}
}


// A relative string is the requested folder joined with it, as ResolveMountPath joins: '\' separates, "." and empty segments
// go, ".." climbs, and the spelling stays as written.
TEST(MountPaths, ARelativeTextureStringIsTheRequestedFolderJoinedWithIt)
{
	constexpr FStringLiteral requested = "/Project/Models/Череп/Skull_mat0.frtmat.yml";
	EXPECT_EQ(AnchorTextureMountPath(requested, "Skull_Normal.PNG"), FString("/Project/Models/Череп/Skull_Normal.PNG"));
	EXPECT_EQ(AnchorTextureMountPath(requested, "textures/defaultMat_baseColor.jpeg"), FString("/Project/Models/Череп/textures/defaultMat_baseColor.jpeg"));
	EXPECT_EQ(AnchorTextureMountPath(requested, "..\\Текстури\\.\\Камінь.png"), FString("/Project/Models/Текстури/Камінь.png"));
	EXPECT_EQ(AnchorTextureMountPath(requested, "./a//b/../c.png"), FString("/Project/Models/Череп/a/c.png"));
	EXPECT_EQ(AnchorTextureMountPath("/Project/Floor.frt", "floor.png"), FString("/Project/floor.png"));
	EXPECT_FALSE(AnchorTextureMountPath(requested, "").has_value()) << "an empty string is no claim";
}

// What only the mount table settles - a rooted string, a ".." above the mount root, a requested path outside every mount -
// is nullopt without one, and the runtime's join with one.
TEST(MountPaths, WhatTheArithmeticCannotSettleNeedsTheMountTable)
{
	const std::filesystem::path root = std::filesystem::path("C:/") / "Пакет";
	const CMountTable table = MakeTable(root);
	constexpr FStringLiteral requested = "/Project/Models/Duck.frt";
	const FString absolute = FString::FromPath(root / "Content" / "Textures" / "Duck.png", EPathStyle::Generic);

	EXPECT_FALSE(AnchorTextureMountPath(requested, absolute).has_value());
	EXPECT_EQ(AnchorTextureMountPath(requested, absolute, &table), FString("/Project/Textures/Duck.png"));

	// Above /Project's root: the package's Engine/Content lies beside Content.
	EXPECT_FALSE(AnchorTextureMountPath(requested, "../../Engine/Content/Defaults/White.png").has_value());
	EXPECT_EQ(AnchorTextureMountPath(requested, "../../Engine/Content/Defaults/White.png", &table), FString("/Engine/Defaults/White.png"));
	EXPECT_FALSE(AnchorTextureMountPath(requested, "../../../Elsewhere/x.png", &table).has_value()) << "outside every mount";

	// A requested path outside every mount, as a recording writes it: its absolute generic path.
	const FString outside = FString::FromPath(root / "Content" / "Loose" / "Material.frt", EPathStyle::Generic);
	EXPECT_FALSE(AnchorTextureMountPath(outside, "x.png").has_value());
	EXPECT_EQ(AnchorTextureMountPath(outside, "x.png", &table), FString("/Project/Loose/x.png"));
}

#if FRT_WITH_DEV_TOOLS
namespace
{
// The process's mount table for the scope's life, the previous one put back on every way out.
class CScopedMountTable
{
public:
	explicit CScopedMountTable (std::shared_ptr<const CMountTable> Table)
		: Previous(paths::GetMountTable())
	{
		paths::SetMountTable(std::move(Table));
	}

	~CScopedMountTable ()
	{
		paths::SetMountTable(std::move(Previous));
	}

	CScopedMountTable (const CScopedMountTable&) = delete;
	CScopedMountTable& operator= (const CScopedMountTable&) = delete;

private:
	std::shared_ptr<const CMountTable> Previous;
};
}

// Every texture string of every recorded use of both goldens: the arithmetic (and the table form) names the mount path the
// runtime's claim resolves - ToMountPath(ResolveTexturePath(string)) of what a detached façade hands out for the use.
TEST(MountPaths, AnchorTextureMountPathEqualsTheRuntimesClaimForEveryRecordedUseOfBothGoldens)
{
	FRT_TEST_MEMORY_POOL();   // the façade's TRefShared
	uint32 compared = 0u;
	for (const FStringView name : { FStringView("Blank"), FStringView("Demo") })
	{
		const std::filesystem::path golden = paths::GetEngineDir() / "Core-Test" / "Assets" / "Golden" / ("MaterialUses-" + FString(name) + ".txt").ToPath();
		const std::optional<FString> text = platform::ReadFileText(golden);
		ASSERT_TRUE(text.has_value()) << FString::FromPath(golden).CStr();
		std::vector<graphics::SMaterialUse> uses;
		FString error;
		ASSERT_TRUE(graphics::ReadMaterialUses(*text, uses, error)) << error.CStr();
		ASSERT_FALSE(uses.empty());

		// The template's own layout, read in place: /Project at its Content, /Engine at the engine's.
		auto table = std::make_shared<const CMountTable>(CMountTable::ForPackage(paths::GetEngineDir() / "Core" / "Content",
			paths::GetEngineDir() / "Templates" / FString(name).ToPath() / "Content"));
		CScopedMountTable installed(table);
		for (const graphics::SMaterialUse& use : uses)
		{
			const std::optional<std::filesystem::path> requested = table->FromMountPath(use.MaterialPath);
			ASSERT_TRUE(requested.has_value()) << use.MaterialPath.CStr();
			const graphics::SMaterial defaults = graphics::MakeRecordedDefault(use);
			// Detached, one per use: the façade caches by path, and the first default asked for a path would answer the others.
			graphics::CMaterialLibrary library;
			const memory::TRefShared<graphics::SMaterial> handed = library.LoadOrCreateMaterial(*requested, defaults);
			ASSERT_TRUE(handed);
			const graphics::SMaterial& live = *handed;
			const FString graphics::SMaterial::* const fields[] = { &graphics::SMaterial::BaseColorTexturePath, &graphics::SMaterial::NormalTexturePath,
				&graphics::SMaterial::MetallicRoughnessTexturePath, &graphics::SMaterial::EmissiveTexturePath, &graphics::SMaterial::OcclusionTexturePath };
			for (const auto field : fields)
			{
				const FString& recorded = defaults.*field;
				const std::optional<FString> runtime = recorded.IsEmpty() ? std::nullopt : paths::ToMountPath(live.ResolveTexturePath(live.*field));
				EXPECT_EQ(AnchorTextureMountPath(use.MaterialPath, recorded), runtime) << name.ToStdString() << " " << use.MaterialPath.CStr() << " "
					<< recorded.CStr();
				EXPECT_EQ(AnchorTextureMountPath(use.MaterialPath, recorded, table.get()), runtime) << use.MaterialPath.CStr() << " " << recorded.CStr();
				compared += recorded.IsEmpty() ? 0u : 1u;
			}
		}
	}
	EXPECT_GE(compared, 60u) << "Demo's recordings name about 70 texture strings";
}
#else
TEST(MountPaths, AnchorTextureMountPathEqualsTheRuntimesClaimForEveryRecordedUseOfBothGoldens)
{
	GTEST_SKIP() << "the material-use recordings are read by a dev tool (FRT_WITH_DEV_TOOLS)";
}
#endif
