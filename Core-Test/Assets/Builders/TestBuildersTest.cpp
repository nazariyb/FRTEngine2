// The test builder family (Core-Test/Assets/Builders/TestBuilders.h, M6 brief S0 item 11), driven through a minimal
// IBuildContext with no build service: each builder writes the Header its users recognise and counts its builds; the
// facet-Rhi control declares facet Rhi and writes its target view's RHI, the others declare facet None; the upstream
// builder returns NeedInputs while an upstream is NotReady and completes once it is ready, and fails on a missing one;
// the nondeterministic builder's output differs between two builds of the same input.
#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <vector>

#include "Assets/AssetId.h"
#include "Assets/Builders/TestBuilders.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/ImporterTable.h"
#include "Hash/StableHash.h"

using namespace frt;
using namespace frt::assets;


namespace
{
// Serves a source and named upstream Header values; an upstream answers NotReady for its first NotReadyCalls requests.
class CTestBuildContext final : public IBuildContext
{
public:
	std::vector<uint8> Source;
	STargetView Target;
	SBuildAssetInfo Asset;
	std::map<SAssetId, std::vector<uint8>> Upstreams;
	uint32 NotReadyCalls = 0u;
	std::vector<SDiagnostic> Reported;

	virtual std::span<const uint8> ReadSource () override { return Source; }

	virtual EInputResult ReadInputFile (FStringView /*MountPath*/, std::vector<uint8>& /*Out*/) override
	{
		return EInputResult::Missing;
	}

	virtual EInputResult GetUpstream (const SAssetId& Id, FStringView Value, SBlobView& Out) override
	{
		const auto it = Upstreams.find(Id);
		if (it == Upstreams.end() || Value != FStringView("Header"))
		{
			return EInputResult::Missing;
		}
		if (NotReadyCalls > 0u)
		{
			--NotReadyCalls;
			return EInputResult::NotReady;
		}
		Out.Bytes = it->second;
		Out.Hash = hash::HashContent(it->second);
		return EInputResult::Ok;
	}

	virtual EInputResult GetConfig (FStringView /*Section*/, FStringView /*Key*/, FString& /*Out*/) override
	{
		return EInputResult::Missing;
	}

	virtual reflect::TypeId GetType (FStringView /*Name*/) override { return reflect::InvalidTypeId; }
	virtual SAssetId ResolvePath (FStringView /*MountPath*/, FStringView /*Label*/) override { return {}; }

	virtual uint32 AddReference (const SAssetId& /*Id*/, EDepFlags /*Kind*/, FStringView /*FieldPath*/) override
	{
		return 0u;
	}

	virtual bool PeekForValidation (FStringView /*MountPath*/, std::vector<uint8>& /*Out*/) override { return false; }
	virtual void* AllocScratch (size_t /*Bytes*/, size_t /*Align*/) override { return nullptr; }
	virtual const STargetView& GetTarget () const override { return Target; }
	virtual void Report (const SDiagnostic& Diagnostic) override { Reported.push_back(Diagnostic); }
	virtual bool IsCancelled () const override { return false; }
	virtual const SBuildAssetInfo& GetAsset () const override { return Asset; }

	// M9a's appended members (AssetBuilder.h): this fake has no Translate step and no SubAssets.Remap.
	virtual EInputResult GetIntermediate (FStringView /*Value*/, SBlobView& Out) override
	{
		Out = SBlobView {};
		return EInputResult::Missing;
	}

	virtual bool GetSubAssetRemap (FStringView /*Label*/, SAssetId& Out, EAssetTypeIndex& OutAssetType) override
	{
		Out = SAssetId {};
		OutAssetType = EAssetTypeIndex::Invalid;
		return false;
	}

	// M9c (decision 50): no tool runs here, and the record has no Translate step.
	virtual EInputResult RunTool (const SToolRequest& /*Request*/, SToolResult& /*Out*/) override
	{
		return EInputResult::Missing;
	}

	virtual bool HasTranslate () const override { return false; }
};


std::vector<uint8> Bytes (FStringView Text)
{
	return std::vector<uint8>(Text.AsBytes().begin(), Text.AsBytes().end());
}

FString HeaderText (const SBuildOutputs& Outputs)
{
	const SBuildOutputValue* header = Outputs.Find("Header");
	return header != nullptr
		? FString(FStringView(
			reinterpret_cast<const char*>(header->Bytes.data()), static_cast<uint32>(header->Bytes.size())))
		: FString();
}

const SResolvedSettings NoSettings {};
}


TEST(TestBuilders, TheCountingBuilderWritesItsSourceAndCountsEveryBuild)
{
	test::CCountingTestBuilder builder;
	EXPECT_EQ(builder.GetInfo().Facet, ETargetFacet::None);
	EXPECT_TRUE(builder.GetInfo().bDeterministic);
	CTestBuildContext context;
	context.Source = Bytes("hello");
	SBuildOutputs first, second;
	EXPECT_EQ(builder.Build(context, NoSettings, first), EBuildResult::Ok);
	EXPECT_EQ(builder.Build(context, NoSettings, second), EBuildResult::Ok);
	EXPECT_EQ(HeaderText(first), FStringView("counting:hello"));
	EXPECT_EQ(first.Values[0].Bytes, second.Values[0].Bytes);
	EXPECT_EQ(builder.GetBuildCount(), 2u);
	builder.ResetBuildCount();
	EXPECT_EQ(builder.GetBuildCount(), 0u);
}

TEST(TestBuilders, TheRhiControlDeclaresFacetRhiAndWritesItsTargetsRhi)
{
	test::CRhiTestBuilder builder;
	EXPECT_EQ(builder.GetInfo().Facet, ETargetFacet::Rhi);
	CTestBuildContext context;
	context.Source = Bytes("tex");
	context.Target.Rhi = "D3D12";
	SBuildOutputs d3d12, headless;
	ASSERT_EQ(builder.Build(context, NoSettings, d3d12), EBuildResult::Ok);
	context.Target.Rhi = "None";
	ASSERT_EQ(builder.Build(context, NoSettings, headless), EBuildResult::Ok);
	EXPECT_EQ(HeaderText(d3d12), FStringView("rhi:D3D12:tex"));
	EXPECT_EQ(HeaderText(headless), FStringView("rhi:None:tex"));
	EXPECT_NE(test::GCountingTestBuilder.GetInfo().Version, builder.GetInfo().Version);
	EXPECT_NE(FStringView(test::GCountingTestBuilder.GetInfo().Bucket), FStringView(builder.GetInfo().Bucket));
}

TEST(TestBuilders, TheUpstreamBuilderNeedsInputsUntilItsUpstreamIsReady)
{
	test::CUpstreamTestBuilder builder;
	const SGuid upstreamGuid = SGuid::Parse("0f1e2d3c4b5a69788796a5b4c3d2e1f0").value();
	CTestBuildContext context;
	context.Source = Bytes("first line\nupstream 0f1e2d3c4b5a69788796a5b4c3d2e1f0\r\nupstream not-a-guid\n");
	ASSERT_EQ(test::CUpstreamTestBuilder::ParseUpstreams(context.Source).size(), 1u);
	context.Upstreams[SAssetId { upstreamGuid, 0u }] = Bytes("the upstream's header");
	context.NotReadyCalls = 1u;

	SBuildOutputs outputs;
	EXPECT_EQ(builder.Build(context, NoSettings, outputs), EBuildResult::NeedInputs);
	EXPECT_TRUE(outputs.Values.empty());
	EXPECT_EQ(builder.Build(context, NoSettings, outputs), EBuildResult::Ok);
	ASSERT_EQ(outputs.Values.size(), 1u);
	const std::vector<uint8>& header = outputs.Values[0].Bytes;
	const hash::SContentHash expected = hash::HashContent(Bytes("the upstream's header"));
	ASSERT_GE(header.size(), hash::SContentHash::Size);
	EXPECT_TRUE(
		std::equal(expected.Bytes, expected.Bytes + hash::SContentHash::Size, header.end() - hash::SContentHash::Size));
	EXPECT_EQ(builder.GetBuildCount(), 2u);

	CTestBuildContext missing;
	missing.Source = Bytes("upstream 0f1e2d3c4b5a69788796a5b4c3d2e1f0");
	SBuildOutputs none;
	EXPECT_EQ(builder.Build(missing, NoSettings, none), EBuildResult::Failed);
	EXPECT_EQ(missing.Reported.size(), 1u);
}

TEST(TestBuilders, TheNondeterministicBuilderWritesADifferentHeaderEachBuild)
{
	test::CNondeterministicTestBuilder builder;
	EXPECT_TRUE(builder.GetInfo().bDeterministic) << "it claims to be deterministic: that is what the checks catch";
	CTestBuildContext context;
	context.Source = Bytes("same input");
	SBuildOutputs first, second;
	ASSERT_EQ(builder.Build(context, NoSettings, first), EBuildResult::Ok);
	ASSERT_EQ(builder.Build(context, NoSettings, second), EBuildResult::Ok);
	EXPECT_NE(first.Values[0].Bytes, second.Values[0].Bytes);
}
