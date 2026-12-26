#pragma once

#include <atomic>
#include <optional>
#include <span>
#include <vector>

#include "Assets/AssetId.h"
#include "Assets/KeyWriter.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Containers/String.h"
#include "Hash/StableHash.h"


/**
 * The test builder family (M6 brief, S0 item 11): the only test IAssetBuilders. Header-only, complete; C6 (the build
 * service), G6 (TestAssetTypes.h's model-like type) and I6 (the cook's V25 control) build with them. Each writes a Header
 * value its tests can recognise, counts its Build calls (atomically: steps run on several workers at once) and reaches the
 * world only through IBuildContext, as the builder contract requires.
 *
 * - CCountingTestBuilder ("Test.Counting", facet None): Header = "counting:" + the source bytes. Deterministic.
 * - CRhiTestBuilder ("Test.Rhi", facet Rhi): Header = "rhi:" + the RHI its step's target view names + ":" + the source.
 *   The control for every M6 builder being facet None: its key and output differ between Win64-D3D12 and Win64-Headless.
 * - CUpstreamTestBuilder ("Test.Upstream", facet None): its source is text; every line "upstream <32 hex digits>" names an
 *   upstream asset (SubId 0) whose "Header" value it reads through GetUpstream. NotReady makes the step return
 *   NeedInputs, so the scheduler builds the upstream first and restarts the step (once, when nothing else is in the way);
 *   two such assets naming each other are a cycle the restart cap reports. Header = "upstream:" + the source, then each
 *   upstream's 20-byte hash in source order. Missing or Failed: a reported error and Failed.
 * - CNondeterministicTestBuilder ("Test.Nondeterministic", facet None): claims bDeterministic but writes a counter that
 *   grows with every build into its Header, so `assets build --determinism-check` and `-Ddc:Verify=100` see BUILD002.
 *
 * Each has a fixed version GUID and its own bucket; the instances below are what tests register.
 */
namespace frt::test
{
namespace detail
{
inline void AppendText (std::vector<uint8>& Out, FStringView Text)
{
	Out.insert(
		Out.end(), reinterpret_cast<const uint8*>(Text.GetData()),
		reinterpret_cast<const uint8*>(Text.GetData()) + Text.Len());
}

inline void AppendBytes (std::vector<uint8>& Out, std::span<const uint8> Bytes)
{
	Out.insert(Out.end(), Bytes.begin(), Bytes.end());
}

// A test builder's info: its name is its bucket too.
[[nodiscard]] inline assets::SAssetBuilderInfo MakeTestBuilderInfo (
	FStringLiteral Name,
	FStringView VersionGuid,
	assets::ETargetFacet Facet = assets::ETargetFacet::None) noexcept
{
	assets::SAssetBuilderInfo info;
	info.Name = Name;
	info.Bucket = Name;
	info.Version = assets::SGuid::Parse(VersionGuid).value_or(assets::SGuid {});
	info.Facet = Facet;
	return info;
}
}


// The common counting part.
class CTestBuilderBase : public assets::IAssetBuilder
{
public:
	[[nodiscard]] virtual const assets::SAssetBuilderInfo& GetInfo () const override { return Info; }

	virtual void WriteKeySettings (
		const assets::SResolvedSettings& /*Settings*/,
		const assets::STargetView& /*Target*/,
		assets::CKeyWriter& /*Writer*/) const override
	{}

	[[nodiscard]] uint32 GetBuildCount () const noexcept { return BuildCount.load(std::memory_order_acquire); }
	void ResetBuildCount () noexcept { BuildCount.store(0u, std::memory_order_release); }

protected:
	explicit CTestBuilderBase (const assets::SAssetBuilderInfo& InInfo) noexcept
		: Info(InInfo)
	{}

	uint32 CountBuild () const noexcept { return BuildCount.fetch_add(1u, std::memory_order_acq_rel) + 1u; }

private:
	assets::SAssetBuilderInfo Info;
	mutable std::atomic<uint32> BuildCount = 0u;
};


class CCountingTestBuilder final : public CTestBuilderBase
{
public:
	CCountingTestBuilder () noexcept
		: CTestBuilderBase(detail::MakeTestBuilderInfo("Test.Counting", "6d1f0c8e2b4a49f3a7e5c3b1d9f2e4a6"))
	{}

	virtual assets::EBuildResult Build (
		assets::IBuildContext& Context,
		const assets::SResolvedSettings& /*Settings*/,
		assets::SBuildOutputs& Out) const override
	{
		CountBuild();
		if (Context.IsCancelled())
		{
			return assets::EBuildResult::Cancelled;
		}
		std::vector<uint8>& header = Out.Add("Header");
		detail::AppendText(header, "counting:");
		detail::AppendBytes(header, Context.ReadSource());
		return assets::EBuildResult::Ok;
	}
};


class CRhiTestBuilder final : public CTestBuilderBase
{
public:
	CRhiTestBuilder () noexcept
		: CTestBuilderBase(
			detail::MakeTestBuilderInfo("Test.Rhi", "b83e5a1d7c2f4e6a9d0b8c7a5e3f1d2b", assets::ETargetFacet::Rhi))
	{}

	virtual assets::EBuildResult Build (
		assets::IBuildContext& Context,
		const assets::SResolvedSettings& /*Settings*/,
		assets::SBuildOutputs& Out) const override
	{
		CountBuild();
		if (Context.IsCancelled())
		{
			return assets::EBuildResult::Cancelled;
		}
		std::vector<uint8>& header = Out.Add("Header");
		detail::AppendText(header, "rhi:");
		detail::AppendText(header, Context.GetTarget().Rhi);
		detail::AppendText(header, ":");
		detail::AppendBytes(header, Context.ReadSource());
		return assets::EBuildResult::Ok;
	}
};


class CUpstreamTestBuilder final : public CTestBuilderBase
{
public:
	CUpstreamTestBuilder () noexcept
		: CTestBuilderBase(detail::MakeTestBuilderInfo("Test.Upstream", "2a9c7e4b1f3d4a8e8b6d0f2c4e6a8b0d"))
	{}

	// The upstream assets a source names, in source order.
	[[nodiscard]] static std::vector<assets::SAssetId> ParseUpstreams (std::span<const uint8> Source)
	{
		std::vector<assets::SAssetId> upstreams;
		const FStringView text(reinterpret_cast<const char*>(Source.data()), static_cast<uint32>(Source.size()));
		constexpr FStringLiteral prefix = "upstream ";
		uint32 begin = 0u;
		while (begin < text.Len())
		{
			uint32 end = text.Find('\n', begin);
			if (end == FStringView::NotFound)
			{
				end = text.Len();
			}
			FStringView line = text.Mid(begin, end - begin);
			if (line.EndsWith('\r'))
			{
				line = line.Left(line.Len() - 1u);
			}
			if (line.StartsWith(prefix) && line.Len() == prefix.Len() + assets::SGuid::TextLength)
			{
				if (const std::optional<assets::SGuid> guid = assets::SGuid::Parse(line.RightChop(prefix.Len())))
				{
					upstreams.push_back(assets::SAssetId { *guid, 0u });
				}
			}
			begin = end + 1u;
		}
		return upstreams;
	}

	virtual assets::EBuildResult Build (
		assets::IBuildContext& Context,
		const assets::SResolvedSettings& /*Settings*/,
		assets::SBuildOutputs& Out) const override
	{
		CountBuild();
		const std::span<const uint8> source = Context.ReadSource();
		std::vector<hash::SContentHash> hashes;
		for (const assets::SAssetId& upstream : ParseUpstreams(source))
		{
			if (Context.IsCancelled())
			{
				return assets::EBuildResult::Cancelled;
			}
			assets::SBlobView blob;
			switch (Context.GetUpstream(upstream, "Header", blob))
			{
				case assets::EInputResult::Ok: hashes.push_back(blob.Hash); break;
				case assets::EInputResult::NotReady: return assets::EBuildResult::NeedInputs;
				case assets::EInputResult::Missing:
				case assets::EInputResult::Failed:
				{
					SDiagnostic diagnostic;
					diagnostic.Severity = ESeverity::Error;
					diagnostic.Message =
						FString::Format("Test.Upstream: the upstream {} has no Header value", upstream.Guid.ToString());
					Context.Report(diagnostic);
					return assets::EBuildResult::Failed;
				}
			}
		}
		std::vector<uint8>& header = Out.Add("Header");
		detail::AppendText(header, "upstream:");
		detail::AppendBytes(header, source);
		for (const hash::SContentHash& hash : hashes)
		{
			detail::AppendBytes(header, std::span<const uint8>(hash.Bytes));
		}
		return assets::EBuildResult::Ok;
	}
};


class CNondeterministicTestBuilder final : public CTestBuilderBase
{
public:
	CNondeterministicTestBuilder () noexcept
		: CTestBuilderBase(detail::MakeTestBuilderInfo("Test.Nondeterministic", "e47b2d9a5c1f4b3e8a6c4d2f0b9e7a5c"))
	{}

	virtual assets::EBuildResult Build (
		assets::IBuildContext& Context,
		const assets::SResolvedSettings& /*Settings*/,
		assets::SBuildOutputs& Out) const override
	{
		const uint32 count = CountBuild();
		std::vector<uint8>& header = Out.Add("Header");
		detail::AppendText(header, FString::Format("nondeterministic:{}:", count));
		detail::AppendBytes(header, Context.ReadSource());
		return assets::EBuildResult::Ok;
	}
};


// The instances tests register (one per process; reset the counts a test reads).
inline CCountingTestBuilder GCountingTestBuilder;
inline CRhiTestBuilder GRhiTestBuilder;
inline CUpstreamTestBuilder GUpstreamTestBuilder;
inline CNondeterministicTestBuilder GNondeterministicTestBuilder;
}
