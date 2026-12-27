// NAME002, the naming conventions of the rule files (Validation.Naming; ValidationRun_T::CheckNames), through a registry over a
// tree of its own. Invariants:
// - no rule, no line: names are the project's own affair until a rule file says something;
// - an asset whose file's stem no pattern of its type matches is a warning on it that says what is wanted and which line of
//   which file wants it; patterns compare under the fold, and several entries of one type are alternatives;
// - the deepest rule file that names the type decides, the engine's last; in it the entries of the nearest type, a base's for
//   the types that have none;
// - a file without a record is never asked, and a severity, a scope and a list of paths apply as to every other code.
#include <gtest/gtest.h>

#include <memory>
#include <optional>
#include <vector>

#include "../Rules/RulesTestUtils.h"
#include "TestCommon.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Meta/Validation.h"
#include "Assets/Registry/RegistryView.h"
#include "Jobs/WorkerPool.h"
#include "Reflect/ReflectMacros.h"
#include "Reflect/ScopedTestTypes.h"

using namespace frt;
using namespace frt::assets;


namespace nametypes
{
struct Tool_D
{
	int32 Price = 1;
};


struct Saw_D : Tool_D
{
	int32 Teeth = 2;
};


struct Nail_D : Tool_D
{
	int32 Length = 3;
};
}


FRT_DECLARE_TYPE(nametypes::Tool_D, "NameTest.Tool");
FRT_DECLARE_TYPE(nametypes::Saw_D, "NameTest.Saw");
FRT_DECLARE_TYPE(nametypes::Nail_D, "NameTest.Nail");
FRT_REFLECT_STRUCT(nametypes::Tool_D, meta::DataAsset)
	FRT_FIELD(Price)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(nametypes::Saw_D, meta::DataAsset, meta::Base<nametypes::Tool_D>())
	FRT_FIELD(Teeth)
FRT_REFLECT_END()
FRT_REFLECT_STRUCT(nametypes::Nail_D, meta::DataAsset, meta::Base<nametypes::Tool_D>())
	FRT_FIELD(Length)
FRT_REFLECT_END()


namespace
{
// The arena of the types' defaults, older than they are.
class PrimaryMemory_T
{
public:
	PrimaryMemory_T () { Pool.MakeThisPrimaryInstance(); }

private:
	memory::CMemoryPool Pool { 64ull * 1024ull * 1024ull };
};


class ValidateNames_T : public ::testing::Test
{
protected:
	virtual void SetUp () override
	{
		ASSERT_TRUE(Types.IsRegistered());
		Tree.WriteEngineRules("FormatVersion: 1\n");
		Tree.WriteProjectRules("FormatVersion: 1\n");
	}

	virtual void TearDown () override
	{
		if (Registry)
		{
			Registry->ShutDown();
		}
	}

	void Write (FStringView Relative, FStringView Type)
	{
		Tree.WriteProjectContent(Relative, FString::Format("$type: {}\n", Type).View());
	}

	void Start ()
	{
		SAssetRegistryDesc desc;
		desc.Mounts = std::make_shared<const CMountTable>(Tree.Resolve());
		desc.Pool = &Pool;
		desc.bLoadSnapshots = false;
		desc.bSnapshotAtShutDown = false;
		Registry = std::make_unique<CAssetRegistry>(std::move(desc));
		Registry->Start();
		ASSERT_TRUE(Registry->WaitForInitialScan(60.0));
	}

	[[nodiscard]] SValidateOptions Options () const
	{
		SValidateOptions options;
		options.Mounts = &Registry->GetMounts();
		options.Rules = &Registry->GetRules();
		return options;
	}

	// "<severity letter> <subject>: <message>" of each NAME002, in validate's order.
	[[nodiscard]] std::vector<FString> Names (const SValidateOptions& Options) const
	{
		std::vector<SDiagnostic> found;
		RunValidation(*Registry->Acquire(), Options, found);
		std::vector<FString> lines;
		for (const SDiagnostic& problem : found)
		{
			if (problem.Code == kName002)
			{
				lines.push_back(FString::Format(
					"{} {}: {}",
					problem.Severity == ESeverity::Error ? "E" : problem.Severity == ESeverity::Warning ? "W" : "I",
					problem.Subject, problem.Message));
			}
		}
		return lines;
	}

	[[nodiscard]] std::vector<FString> Names () const { return Names(Options()); }

	PrimaryMemory_T Memory;
	test::CScopedTestTypes Types {
		test::TypeDescOf<nametypes::Tool_D>(), test::TypeDescOf<nametypes::Saw_D>(),
		test::TypeDescOf<nametypes::Nail_D>()
	};
	test::rules::CRulesTree Tree { "Імена 名前" };
	jobs::CWorkerPool Pool { jobs::SWorkerPoolDesc { .ThreadCount = 2u, .Name = "FRT Validate Names" } };
	std::unique_ptr<CAssetRegistry> Registry;
};
}


TEST_F(ValidateNames_T, WithoutARuleEveryNameWillDo)
{
	Write("молоток.frt", "NameTest.Tool");
	Write("S_Fine.frt", "NameTest.Saw");
	Start();
	EXPECT_EQ(Names(), std::vector<FString> {});
}

TEST_F(ValidateNames_T, ANameThatNoPatternOfItsTypeMatchesIsAWarning)
{
	Tree.WriteProjectRules(
		"FormatVersion: 1\n"
		"Validation:\n"
		"  Naming:\n"
		"    - { Type: NameTest.Saw, Pattern: \"S_*\" }\n"
		"    - { Type: NameTest.Saw, Pattern: \"*Пила\" }\n");
	Write("S_Fine.frt", "NameTest.Saw");
	Write("s_folded.frt", "NameTest.Saw");
	Write("ВеликаПИЛА.frt", "NameTest.Saw");
	Write("Blade.frt", "NameTest.Saw");
	Write("Nail.frt", "NameTest.Nail");           // a type that no entry names
	Tree.WriteProjectContent("Blade.txt", "x");   // no record
	Start();
	EXPECT_EQ(
		Names(),
		(std::vector<FString> {
			"W /Project/Blade.frt: a NameTest.Saw is called \"S_*\" or \"*Пила\" here (Validation.Naming, Config/Assets.yml:4), "
			"and 'Blade' is not: rename it"
		}));

	// One path of a commit, and one that is not the asset's.
	SValidateOptions options = Options();
	options.Paths = std::vector<FString> { FString("/Project/S_Fine.frt") };
	EXPECT_EQ(Names(options), std::vector<FString> {});
	options.Paths = std::vector<FString> { FString("/Project/Blade.frt") };
	EXPECT_EQ(Names(options).size(), 1u);
	options.Paths.reset();
	options.Scope = { EngineMountId };
	EXPECT_EQ(Names(options), std::vector<FString> {});
}

TEST_F(ValidateNames_T, TheDeepestFileThatNamesTheTypeDecidesAndTheEnginesIsLast)
{
	Tree.WriteEngineRules(
		"FormatVersion: 1\n"
		"Validation: { Naming: [ { Type: NameTest.Saw, Pattern: \"E_*\" }, { Type: NameTest.Nail, Pattern: \"E_*\" } ] }\n");
	Tree.WriteProjectRules("FormatVersion: 1\nValidation: { Naming: [ { Type: NameTest.Saw, Pattern: \"P_*\" } ] }\n");
	Tree.WriteProjectContent(
		"Deep/Assets.yml",
		"FormatVersion: 1\nValidation: { NAME002: Error, Naming: [ { Type: NameTest.Saw, Pattern: \"D_*\" } ] }\n");
	Write("P_Good.frt", "NameTest.Saw");
	Write("E_Bad.frt", "NameTest.Saw");
	Write("E_Nail.frt", "NameTest.Nail");
	Write("P_Nail.frt", "NameTest.Nail");
	Write("Deep/Er/D_Good.frt", "NameTest.Saw");
	Write("Deep/Er/P_Bad.frt", "NameTest.Saw");
	Write("Deeper/P_Good.frt", "NameTest.Saw");   // a folder whose name only begins as the other's
	Start();
	const std::vector<FString> names = Names();
	ASSERT_EQ(names.size(), 3u);
	EXPECT_TRUE(names[0].StartsWith("E /Project/Deep/Er/P_Bad.frt: ")) << names[0].CStr();
	EXPECT_TRUE(names[0].Contains("\"D_*\"")) << names[0].CStr();
	EXPECT_TRUE(names[1].StartsWith("W /Project/E_Bad.frt: ")) << names[1].CStr();
	EXPECT_TRUE(names[1].Contains("\"P_*\"")) << names[1].CStr();
	EXPECT_TRUE(names[2].StartsWith("W /Project/P_Nail.frt: ")) << names[2].CStr();
	EXPECT_TRUE(names[2].Contains("\"E_*\"")) << names[2].CStr();
}

TEST_F(ValidateNames_T, AnEntryOfABaseIsForTheTypesThatHaveNone)
{
	Tree.WriteProjectRules(
		"FormatVersion: 1\n"
		"Validation: { Naming: [ { Type: NameTest.Tool, Pattern: \"T_*\" }, { Type: NameTest.Saw, Pattern: \"S_*\" } ] }\n");
	Write("T_Hammer.frt", "NameTest.Tool");
	Write("T_Nail.frt", "NameTest.Nail");
	Write("S_Saw.frt", "NameTest.Saw");
	Write("T_Saw.frt", "NameTest.Saw");
	Write("S_Nail.frt", "NameTest.Nail");
	Start();
	const std::vector<FString> names = Names();
	ASSERT_EQ(names.size(), 2u);
	EXPECT_TRUE(names[0].StartsWith("W /Project/S_Nail.frt: a NameTest.Tool is called \"T_*\"")) << names[0].CStr();
	EXPECT_TRUE(names[1].StartsWith("W /Project/T_Saw.frt: a NameTest.Saw is called \"S_*\"")) << names[1].CStr();
}
