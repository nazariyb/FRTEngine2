#pragma once

// The Schemas/Migrations.yml of a repository that is up to date with this engine (design §14.8): the scratch projects and
// engines of the tests that run AssetTool's writing verbs, which the MIG001 gate refuses in a root behind (edit [43]). It
// follows the step table (M7 decision 19): each available step's name and, for a step that migrates per kind, each
// available part's Recorded name ("documents.material"), so a fixture that means "up to date" stays so when C7 makes a
// step available. A table a test sets (SetMigrationStepsForTest) is the one followed.

#include <gtest/gtest.h>

#include <filesystem>
#include <span>
#include <vector>

#include "Assets/Meta/Migrations.h"
#include "Containers/String.h"
#include "Platform/FileSystem.h"


namespace frt::test::meta
{
// Every name an up-to-date root records, in run order: what a root without the file lacks (GetMissingMigrations).
[[nodiscard]] inline std::vector<FString> GetCurrentMigrationNames ()
{
	std::vector<FString> names;
	for (const FStringLiteral name : assets::GetMissingMigrations(assets::SMigrationsFile {}))
	{
		names.emplace_back(name);
	}
	return names;
}

// The canonical bytes of an up-to-date root's Schemas/Migrations.yml, as `migrate --all` leaves it.
[[nodiscard]] inline FString GetCurrentMigrationsText ()
{
	FString text;
	EXPECT_TRUE(assets::EmitMigrations(GetCurrentMigrationNames(), text));
	return text;
}

// Every step this engine has, as `migrate --all` records them: Root is not behind.
inline void WriteCurrentMigrations (const std::filesystem::path& Root)
{
	const FString text = GetCurrentMigrationsText();
	ASSERT_FALSE(text.IsEmpty());
	const std::span<const uint8> bytes(reinterpret_cast<const uint8*>(text.GetData()), text.Len());
	ASSERT_TRUE(platform::WriteFileBytes(assets::GetMigrationsPath(Root), bytes)) << FString::FromPath(Root).CStr();
}
}
