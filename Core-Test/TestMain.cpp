#include <gtest/gtest.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <span>
#include <system_error>
#include <thread>
#include <vector>

#include "TestCommon.h"

#include "Assets/Types/MaterialType.h"
#include "Assets/Types/MeshType.h"
#include "Assets/Tools/ExternalTools.h"
#include "Assets/Types/TextureType.h"
#include "Containers/String.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"
#include "Reflect/TypeRegistry.h"


namespace
{
std::vector<frt::FString> gMainArguments;


struct SChildMode
{
	frt::FString Name;
	frt::test::FChildMain Main = nullptr;
};


/**
 * M8 decision 40: a test that needs a texture pool installs its own (assets::CScopedTexturePool)
 * and leaves none installed, so no texture state crosses tests. A test that ends with one installed fails here, and the
 * pool is uninstalled (never destroyed: it is the test's), so the tests after it start with none and only it fails.
 * Appended after the result printer: GoogleTest calls OnTestEnd in reverse order, so the verdict is in before the printer
 * reports the test (M7's material bridge had the first such check; M9a deleted the bridge, and its check with it).
 * Core-Test/Assets/Types/TexturePoolListenerTest.cpp checks
 * it in a child Core-Test.
 */
class CTexturePoolLeakCheck final : public ::testing::EmptyTestEventListener
{
public:
	virtual void OnTestEnd (const ::testing::TestInfo& Info) override
	{
		if (frt::assets::GetInstalledTexturePool() == nullptr)
		{
			return;
		}
		ADD_FAILURE() << Info.test_suite_name() << "." << Info.name()
			<< " left a texture pool installed "
				"(assets::GetInstalledTexturePool() != nullptr): install one with assets::CScopedTexturePool";
		frt::assets::SetTexturePool(nullptr);
	}
};


/**
 * M9a decision 57, as for texture pools: a test that needs a geometry pool installs its own (assets::CScopedGeometryPool)
 * and leaves none installed, so no geometry state crosses tests. A test that ends with one installed fails here, and the
 * pool is uninstalled (never destroyed: it is the test's), so the tests after it start with none and only it fails.
 * Appended after the result printer, as the texture pool's check is. Core-Test/Assets/Types/GeometryPoolListenerTest.cpp
 * checks it in a child Core-Test.
 */
class CGeometryPoolLeakCheck final : public ::testing::EmptyTestEventListener
{
public:
	virtual void OnTestEnd (const ::testing::TestInfo& Info) override
	{
		if (frt::assets::GetInstalledGeometryPool() == nullptr)
		{
			return;
		}
		ADD_FAILURE()
			<< Info.test_suite_name() << "." << Info.name()
			<< " left a geometry pool installed "
				"(assets::GetInstalledGeometryPool() != nullptr): install one with assets::CScopedGeometryPool";
		frt::assets::SetGeometryPool(nullptr);
	}
};


// A function-local static: test files register from their own static initializers, in any order
// relative to this file's.
std::vector<SChildMode>& GetChildModes ()
{
	static std::vector<SChildMode> modes;
	return modes;
}

// "--frt-test-child=<Name> ...": the registered function's result, or 2 for an unknown name.
int RunChildMode (frt::FStringView Name, std::span<const frt::FString> Arguments)
{
	for (const SChildMode& mode : GetChildModes())
	{
		if (mode.Name == Name)
		{
			return mode.Main(Arguments);
		}
	}
	std::fprintf(stderr, "Core-Test: no child mode '%s'\n", frt::FString(Name).CStr());
	return 2;
}
}


const std::vector<frt::FString>& frt::test::GetMainArguments ()
{
	return gMainArguments;
}

bool frt::test::RegisterChildMode (FStringView Name, FChildMain Main)
{
	GetChildModes().push_back({ FString(Name), Main });
	return true;
}

bool frt::test::RenameWithRetry (const std::filesystem::path& From, const std::filesystem::path& To, FString* OutError)
{
	constexpr uint32 Retries = 3u;
	std::error_code ec;
	for (uint32 attempt = 0u; attempt <= Retries; ++attempt)
	{
		if (attempt > 0u)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
		}
		std::filesystem::rename(From, To, ec);
		if (!ec)
		{
			return true;
		}
		// Only the refusal is the machine's: "Access is denied" and a sharing violation (both permission_denied). Any other
		// error - From missing, a wrong directory, a folder over a non-empty one - is the test's, said at once as it is.
		if (ec != std::errc::permission_denied)
		{
			if (OutError != nullptr)
			{
				*OutError = FString::Format(
					"{} could not be renamed to {}: {}", FString::FromPath(From), FString::FromPath(To),
					FString::FromUtf8Lossy(ec.message()));
			}
			return false;
		}
	}
	if (OutError != nullptr)
	{
		*OutError = FString::Format(
			"%TEMP% refusal: {} could not be renamed to {} after {} retries: {}", FString::FromPath(From),
			FString::FromPath(To), Retries, FString::FromUtf8Lossy(ec.message()));
	}
	return false;
}

std::filesystem::path frt::test::GetTestModulePath ()
{
	const std::filesystem::path executable = platform::GetExecutablePath();
	const FString stem = FString::FromPath(executable.stem());
	constexpr FStringLiteral prefix = "Core-Test";
	if (!stem.StartsWith(prefix))
	{
		return {};
	}
	FString name("Core-TestModule");
	name.Append(stem.View().RightChop(prefix.Len())).Append(".dll");
	return executable.parent_path() / name.ToPath();
}


// GoogleTest's own gtest_main is not built: with GoogleTest a DLL, its main() would be a
// definition of a dllimport function.
int main (int ArgCount, char** Args)
{
	// Test names, values and failure messages are UTF-8: show them as such on the console the
	// tests run in (its code pages are given back at exit).
	frt::platform::InitConsoleUtf8();

	// Before InitGoogleTest takes its flags out of Args (see GetMainArguments).
	for (int i = 1; i < ArgCount; ++i)
	{
		gMainArguments.emplace_back(Args[i]);
	}

	// Core's reflected types, as CEngine::StartUp registers them: tests and child modes read asset and import-facts
	// types with no engine started. A test that needs types of its own registers them through test::CScopedTestTypes
	// (Core-Test/Reflect/ScopedTestTypes.h) and gives the process-wide registry back to this set.
	frt::reflect::RegisterCoreTypes();
	frt::reflect::FinalizeRegistrations();

	// A child mode, never mixed with a test run (see TestCommon.h).
	if (!gMainArguments.empty() && gMainArguments[0].StartsWith(frt::test::ChildModeSwitch))
	{
		const frt::FStringView name = gMainArguments[0].View().RightChop(frt::test::ChildModeSwitch.Len());
		return RunChildMode(name, std::span<const frt::FString>(gMainArguments).subspan(1u));
	}

	// Every scratch repository a test makes is below the temporary folder, which can itself be in a work tree (a dotfiles
	// repository in the home folder holds %TEMP%). Git must not find that one from a scratch folder that has none, nor the
	// Git provider's own walk, which reads the same variable; child processes, AssetTool's included, inherit it.
	{
		std::error_code ec;
		const std::filesystem::path temp = std::filesystem::canonical(std::filesystem::temp_directory_path(ec), ec);
		if (!ec)
		{
			frt::FString ceilings =
				frt::FString::FromPath(frt::platform::NormalizePath(temp), frt::EPathStyle::Generic);
			if (const std::optional<frt::FString> previous =
				frt::platform::GetEnvironmentValue("GIT_CEILING_DIRECTORIES");
				previous.has_value() && !previous->IsEmpty())
			{
				ceilings.Append(";").Append(*previous);
			}
			frt::platform::SetEnvironmentValue("GIT_CEILING_DIRECTORIES", ceilings);
		}
	}

	::testing::InitGoogleTest(&ArgCount, Args);
	::testing::UnitTest::GetInstance()->listeners().Append(new CTexturePoolLeakCheck());
	::testing::UnitTest::GetInstance()->listeners().Append(new CGeometryPoolLeakCheck());
	const int result = RUN_ALL_TESTS();
	// M9c [48]: the external tools' processes stop here, on the main thread, not at Core's unload (its loader lock).
	frt::assets::CExternalTools::Get().Shutdown();
	return result;
}
