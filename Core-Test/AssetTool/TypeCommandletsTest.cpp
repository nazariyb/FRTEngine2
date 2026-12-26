// The type verbs' rules that hold without running AssetTool (AssetTool/Source/TypeCommandlets.h, design §6.6): a project
// that names no game module is told so, never to build a module with no name; `schema-lock --update` refuses a module
// whose types the type registry refused anywhere, at finalize (an unknown reference target) and by propagation (a type that
// embeds a refused one) as well as at registration, because the lock it would write lacks their entries; and code that
// breaks a lock rule by itself (a former type name that a live type has) is a TYPE002 problem no lock fixes, so --update
// writes nothing while there is one. Compiled into Core-Test in every configuration; AssetToolTest.cpp runs the verbs.
#include <gtest/gtest.h>

#include "TestCommon.h"

#include <memory>
#include <vector>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRef.h"
#include "Engine/GameModule.h"
#include "Platform/ModuleImage.h"
#include "Reflect/Builtins.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/SchemaLock.h"
#include "Reflect/TypeRegistry.h"

#include "Commandlet.h"
#include "TypeCommandlets.h"

using namespace frt;


namespace typeverbtest
{
struct SMissing
{};


// Refused at finalize: its reference names a type nobody registered.
struct SBroken
{
	int32 Damage = 1;
	assets::TSoftAssetRef<SMissing> Icon;
};


// Refused with SBroken, which it embeds; its registration itself is accepted.
struct SHolder
{
	SBroken Broken;
};


struct SHealthy
{
	int32 Value = 1;
};
}


FRT_DECLARE_TYPE(typeverbtest::SMissing, "TypeVerbTest.Missing");
FRT_DECLARE_TYPE(typeverbtest::SBroken, "TypeVerbTest.Broken");
FRT_DECLARE_TYPE(typeverbtest::SHolder, "TypeVerbTest.Holder");
FRT_DECLARE_TYPE(typeverbtest::SHealthy, "TypeVerbTest.Healthy");

FRT_REFLECT_STRUCT(typeverbtest::SBroken)
	FRT_FIELD(Damage)
	FRT_FIELD(Icon)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(typeverbtest::SHolder, meta::DataAsset)
	FRT_FIELD(Broken)
FRT_REFLECT_END()

FRT_REFLECT_STRUCT(typeverbtest::SHealthy, meta::DataAsset)
	FRT_FIELD(Value)
FRT_REFLECT_END()


TEST(TypeCommandletsTest, AProjectThatNamesNoGameModuleIsToldSoAsTheEngineSaysIt)
{
	assettool::CCommandletContext context;
	EXPECT_EQ(
		assettool::type_verbs::DescribeMissingGameModule(context), "the project names no game module ([Game] Module)");
	// What AssetTool hands the verbs for such a project: the engine's module, never loaded, so without a name.
	CGameModule module;
	context.GameModule = &module;
	const FString text = assettool::type_verbs::DescribeMissingGameModule(context);
	EXPECT_EQ(text, "the project names no game module ([Game] Module)");
	EXPECT_FALSE(text.Contains("  ")) << text.CStr();
	EXPECT_FALSE(text.Contains("build")) << text.CStr();
}

TEST(TypeCommandletsTest, TheRefusedTypesOfAModuleIncludeThoseRefusedAtFinalizeAndThoseThatEmbedThem)
{
	FRT_TEST_MEMORY_POOL();
	reflect::CTypeRegistry registry;
	EXPECT_NE(registry.RegisterCore(reflect::Int32TypeDesc), reflect::InvalidTypeId);
	uint8 image[16] = {};
	reflect::SRegisterContext context;
	context.Image = platform::SModuleImage { image, image + sizeof(image) };
	context.ModuleName = "TypeVerbTest.Module";
	// Every registration is accepted: a registrar counting refusals (CGameModule::GetRefusedTypeCount) sees none.
	ASSERT_NE(registry.Register(*reflect::TTypeDescOf<typeverbtest::SHealthy>::Value, context), reflect::InvalidTypeId);
	ASSERT_NE(registry.Register(*reflect::TTypeDescOf<typeverbtest::SBroken>::Value, context), reflect::InvalidTypeId);
	ASSERT_NE(registry.Register(*reflect::TTypeDescOf<typeverbtest::SHolder>::Value, context), reflect::InvalidTypeId);
	registry.Finalize();

	const std::vector<FString> refused = assettool::type_verbs::FindRefusedLockTypes(registry, "TypeVerbTest.Module");
	ASSERT_EQ(refused.size(), 2u) << FString(registry.GetLastErrorText()).CStr();
	EXPECT_EQ(refused[0], "TypeVerbTest.Broken");
	EXPECT_EQ(refused[1], "TypeVerbTest.Holder");
	EXPECT_TRUE(assettool::type_verbs::FindRefusedLockTypes(registry, "Other.Module").empty());

	// Exactly the types the module's lock would lack.
	const reflect::SSchemaLock live = reflect::BuildSchemaLock(registry, "TypeVerbTest.Module");
	ASSERT_EQ(live.Types.size(), 1u);
	EXPECT_EQ(live.Types[0].Name, "TypeVerbTest.Healthy");
}

TEST(TypeCommandletsTest, AFormerTypeNameThatALiveTypeHasIsAProblemOfTheCodeThatNoLockFixes)
{
	reflect::SSchemaLock live;
	live.Module = "TypeVerbTest.Module";
	reflect::SSchemaLockType& blaster = live.Types.emplace_back();
	blaster.Name = "TypeVerbTest.Blaster";
	blaster.Kind = reflect::EKind::Struct;
	blaster.Role = reflect::ETypeRole::DataAsset;
	blaster.Version = 1u;
	blaster.FormerNames = { FString("TypeVerbTest.Weapon") };
	EXPECT_TRUE(assettool::type_verbs::CheckLiveLock(live, "/Project").empty()) << "a rename alone breaks nothing";

	reflect::SSchemaLockType& weapon = live.Types.emplace_back();
	weapon.Name = "TypeVerbTest.Weapon";
	weapon.Kind = reflect::EKind::Struct;
	weapon.Role = reflect::ETypeRole::DataAsset;
	weapon.Version = 1u;
	const std::vector<SDiagnostic> problems = assettool::type_verbs::CheckLiveLock(live, "/Project");
	ASSERT_FALSE(problems.empty());
	for (const SDiagnostic& problem : problems)
	{
		EXPECT_EQ(problem.Code, assets::Type002);
		EXPECT_EQ(problem.Severity, ESeverity::Error);
		EXPECT_EQ(problem.Subject, "/Project");
		EXPECT_TRUE(problem.Message.Contains("TypeVerbTest.Weapon")) << problem.Message.CStr();
	}
}

// validate's project lock check (TYPE002) runs in a whole-project run, and in a limited one only when it is --staged and
// stages the lock itself (any spelling of its path the VCS gives): a commit of code alone, or a run over named paths, is
// never refused for a lock its built module may not match yet.
TEST(TypeCommandletsTest, ValidateChecksTheProjectLockInAWholeRunAndInAStagedRunThatStagesIt)
{
	const std::filesystem::path root = std::filesystem::temp_directory_path() / FStringView("Проєкт").ToPath();
	const std::filesystem::path lock = root / reflect::GetSchemaLockPath("Game").ToPath();
	const FString code[] = { FString::FromPath(root / "Source" / "Game.cpp") };
	const FString withLock[] = {
		FString::FromPath(root / "Source" / "Game.cpp"),
		FString::FromPath(root / "schemas" / "Sub" / ".." / "game.types.lock.yml").Replace("\\", "/")
	};
	using assettool::type_verbs::IsProjectLockChecked;
	EXPECT_TRUE(IsProjectLockChecked(false, false, {}, lock)) << "the whole project";
	EXPECT_FALSE(IsProjectLockChecked(true, true, {}, lock)) << "--staged with nothing staged";
	EXPECT_FALSE(IsProjectLockChecked(true, true, code, lock)) << "a code-only commit";
	EXPECT_TRUE(IsProjectLockChecked(true, true, withLock, lock)) << "a commit that stages the lock";
	EXPECT_FALSE(IsProjectLockChecked(true, false, withLock, lock)) << "named paths never check it";
}
