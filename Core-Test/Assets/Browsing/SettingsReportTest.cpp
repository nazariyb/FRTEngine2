// Where a file's settings come from, as "Explain settings" shows it (Assets/Browsing/SettingsReport.h).
#include <gtest/gtest.h>

#include <algorithm>
#include <memory>
#include <vector>

#include "../Registry/RegistryTestFixture.h"
#include "../Rules/RulesTestUtils.h"

#include "Assets/Browsing/SettingsReport.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Pipeline/Rules.h"
#include "Assets/Registry/RegistryStore.h"


#if FRT_WITH_DEV_TOOLS
namespace frt::assets
{
namespace
{
using registry_test::AddTexture;
using registry_test::MakeFile;
using registry_test::MakeMountsDelta;
using test::rules::CRulesTree;

// "<value> | <source>"; empty: there is no line of that name.
FString FindLine (const std::vector<SettingLine_D>& Lines, FStringView Name)
{
	const auto line = std::ranges::find(Lines, Name, &SettingLine_D::Name);
	return line != Lines.end() ? FString::Format("{} | {}", line->Value, line->Source) : FString();
}

FString Describe (const std::vector<SettingLine_D>& Lines)
{
	FString text;
	for (const SettingLine_D& line : Lines)
	{
		text.AppendFormat("\n  {}: {} | {}", line.Name, line.Value, line.Source);
	}
	return text;
}


class SettingsReportTest_T : public ::testing::Test
{
protected:
	SettingsReportTest_T ()
		: Tree("SettingsReport")
	{
		Tree.WriteEngineRules(
			"FormatVersion: 1\n"
			"Rules:\n"
			"  - Match: \"**/*.png\"\n"
			"    For: Texture\n"
			"    Settings: { ColorSpace: Srgb, Mips: Box }\n");
		Tree.WriteProjectRules("FormatVersion: 1\nScan:\n  Exclude: [ \"Drafts/**\" ]\n");
		Tree.WriteProjectContent(
			"Images/Assets.yml",
			"FormatVersion: 1\n"
			"Rules:\n"
			"  - Match: \"Rock.*\"\n"
			"    Labels: [ Stone ]\n"
			"  - Match: \"*.png\"\n"
			"    For: Texture\n"
			"    Settings: { MaxSize: 1024, Mips: None }\n"
			"    Chunk: 2\n");
		Tree.WriteProjectContent("Images/Rock.png");
		Tree.WriteProjectContent(
			"Images/Rock.png.meta",
			"FormatVersion: 1\nGuid: 8bacbb9bdb4f4d09a3284600b93ec76e\nImporter: Texture\nSettings:\n  MaxSize: 256\n");
		SRegistryDelta delta = MakeMountsDelta();
		AddTexture(delta, "/Project/Images/Rock.png");
		delta.FileUpserts.push_back(MakeFile("/Project/Images/Rock.png.meta", 100u, EFileClass::Meta));
		AddTexture(delta, "/Project/Images/Plain.png");
		Store.Commit(std::move(delta));
	}

	[[nodiscard]] SettingsReport_D Report (FStringView MountPath)
	{
		const CMountTable mounts = Tree.Resolve();
		CRulesEngine rules(Tree.Resolve());
		std::vector<SDiagnostic> problems;
		rules.LoadMountRules(&problems);
		EXPECT_TRUE(problems.empty()) << test::rules::DescribeDiagnostics(problems).CStr();
		return ReportSettings(*Store.Acquire(), mounts, rules, MountPath);
	}

	CRulesTree Tree;
	CRegistryStore Store;
};
}


TEST_F(SettingsReportTest_T, NamesTheRuleOrTheMetaThatSetsEachValue)
{
	const SettingsReport_D report = Report("/Project/Images/Rock.png");
	EXPECT_EQ(report.Path, "/Project/Images/Rock.png");
	EXPECT_EQ(report.ExcludedBy, "");
	EXPECT_EQ(FindLine(report.Settings, "MaxSize"), "256 | Content/Images/Rock.png.meta:5")
		<< Describe(report.Settings);
	EXPECT_EQ(FindLine(report.Settings, "Mips"), "None | Content/Images/Assets.yml:7 (rule 2)")
		<< Describe(report.Settings);
	EXPECT_EQ(FindLine(report.Settings, "ColorSpace"), "Srgb | Config/Assets.yml:5 (rule 1)")
		<< Describe(report.Settings);
	EXPECT_EQ(FindLine(report.Settings, "Compression").View().SplitLast('|').Right, " default")
		<< Describe(report.Settings);
	EXPECT_EQ(FindLine(report.General, "Chunk"), "2 | Content/Images/Assets.yml:8 (rule 2)")
		<< Describe(report.General);
	EXPECT_EQ(FindLine(report.General, "Label"), "Stone | Content/Images/Assets.yml:4 (rule 1)")
		<< Describe(report.General);
	EXPECT_EQ(FindLine(report.General, "Cook"), "Auto | default") << Describe(report.General);
	ASSERT_EQ(report.RuleFiles.size(), 3u) << Describe(report.RuleFiles);
	EXPECT_EQ(report.RuleFiles.front().Name, "Content/Images/Assets.yml") << "the nearest first";
}

TEST_F(SettingsReportTest_T, WithoutAMetaTheRulesSetWhatTheyCan)
{
	const SettingsReport_D report = Report("/Project/Images/Plain.png");
	EXPECT_EQ(FindLine(report.Settings, "MaxSize"), "1024 | Content/Images/Assets.yml:7 (rule 2)")
		<< Describe(report.Settings);
	EXPECT_EQ(FindLine(report.General, "Importer"), "Texture | by extension") << Describe(report.General);
	EXPECT_EQ(FindLine(report.General, "Label"), "") << "that rule is for Rock alone";
}

TEST_F(SettingsReportTest_T, NamesTheRuleThatKeepsAFileOut)
{
	const SettingsReport_D report = Report("/Project/Drafts/Sketch.png");
	EXPECT_NE(report.ExcludedBy, "");
	EXPECT_TRUE(report.General.empty()) << Describe(report.General);
	EXPECT_TRUE(report.Settings.empty()) << Describe(report.Settings);
}
}
#endif
