#pragma once

// How the asset system's §5.11 benchmarks (the Registry, Query, Snapshot and Analyze suites) judge a measurement.
//
// Every row prints what it measured beside §5.11's figure ("met" or "MISSED") and, where M3 measured that the real
// schema cannot meet it, the figure proposed for §5.11's written revision. That status is information: §5.11's figures
// are design targets, measured on the reference PC (Ryzen 9 9950X3D, CCD0 = processor affinity 0xFFFF, RAM at 3600,
// Release, each test alone) and quoted in milestone reports, and they fail nothing by themselves. What a run judges
// depends on the build and on two environment variables:
//	- Debug prints only, and runs the 10k fixtures at a fifth of their size (FixtureSize): it judges nothing, so
//	  the full sizes would only make its Core-Test step (verify runs it) slower. The printed names keep 10k.
//	- Release and Development (FRT.bat verify runs Core-Test in Development): a regression guard per row and build,
//	  set from what M3 measured inside a whole Core-Test run of that build, with headroom for a busy machine. Inside
//	  the whole suite a row takes up to about twice what it takes run alone, in either build (the 10k load 26 ms
//	  against 12-14 ms alone in Release), so some guards sit above §5.11's figures; each lies below the row's pre-P3
//	  figure measured the same way wherever P3 improved it, so losing an optimization fails the run where machine
//	  noise does not. A guard is a regression check that holds on any reasonable machine, not §5.11's figure. The
//	  DISABLED_ suites (100k assets and more) run alone, and their guards are set from runs alone. Since the nightly
//	  judges by comparison with main (FRT_PERF_JUDGE below), a guard need only catch a gross regression without ever
//	  failing a sound tree: about twice the upper end of what the row takes on the reference PC, unpinned as verify
//	  runs it, alone or inside the whole suite. There a memory-bound row lands mostly on CCD1, whose L3 the desktop's
//	  programs share, and can take twice as long as on CCD0; some rows take twice as long inside the whole suite as
//	  alone; and with some sixty guarded rows a run, one row's rare slow reading fails the run. On 2026-11-10 every
//	  guarded row of the everyday suites was measured that way (each test alone, unpinned and on CCD1, six runs per
//	  build, beside seven whole runs per build): a guard below twice the largest alone reading, twice the median whole
//	  run or 1.25 times the largest whole run, by more than 5%, was raised to that (two significant digits, rounded up).
//	  Those rows' comments carry their measurements; they no longer stay below their pre-P3 figures, and the nightly's
//	  relative check catches a lost optimization there.
//	- FRT_PERF_STRICT=1 holds §5.11's figure (or the proposed revision) exactly instead, wherever one exists - also for
//	  the DISABLED_ sizes, which have no guard: for a manual Release run of one test alone on the reference PC. Every
//	  benchmark of the asset system reads it through IsPerfStrict.
//	- FRT_PERF_JUDGE=0 (IsPerfJudged false) turns off every time and rate expectation, the guard's and the strict
//	  figure's, and wins over FRT_PERF_STRICT. The nightly's relative check (Tools/Verify/RelativePerf.py) sets it: it
//	  judges a figure by comparing it with a reference build of main on the same machine. Memory (unit MB) stays judged,
//	  as it is the same on every machine. Functional EXPECTs are never affected.
// FRT_PERF_FIGURES=<file>: a Release or Development process appends every figure it reports (ReportFigure, which
// CheckBudget calls) to <file>, one JSON object per line, for that comparison. Debug writes nothing.

#include <gtest/gtest.h>

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <span>

#include "BuildConfig.h"
#include "Containers/String.h"
#include "Platform/FileSystem.h"
#include "Platform/Platform.h"


namespace frt::assets::bench
{
struct SBudget
{
	double Spec = -1.0;          // §5.11's figure at this size (< 0: none)
	double Revision = -1.0;      // the figure proposed for §5.11's written revision (< 0: none, the spec holds)
	double Release = -1.0;       // the regression guard in Release (< 0: not guarded)
	double Development = -1.0;   // ... in Development

	[[nodiscard]] double GetJudged () const noexcept { return Revision >= 0.0 ? Revision : Spec; }
	[[nodiscard]] double GetGuard () const noexcept { return FRT_BUILD_RELEASE ? Release : Development; }
};


// The size a benchmark fixture of nominal size Nominal runs at in this build: Debug a fifth of it (see above).
[[nodiscard]] constexpr uint32 FixtureSize (uint32 Nominal) noexcept
{
	return FRT_BUILD_DEBUG ? (Nominal / 5u > 0u ? Nominal / 5u : 1u) : Nominal;
}

[[nodiscard]] inline bool IsPerfStrict ()
{
	return platform::GetEnvironmentValue("FRT_PERF_STRICT").value_or(FString()) == "1";
}

// False under FRT_PERF_JUDGE=0: no time or rate expectation (see the header comment).
[[nodiscard]] inline bool IsPerfJudged ()
{
	return platform::GetEnvironmentValue("FRT_PERF_JUDGE").value_or(FString()) != "0";
}

// Which way a figure improves: times and memory when they drop, rates (MB/s) when they rise.
enum class EBetter : uint8
{
	Lower,
	Higher
};


namespace report_detail
{
inline void AppendJsonString (FString& Out, FStringView Text)
{
	Out.Append("\"");
	for (uint32 i = 0u; i < Text.Len(); ++i)
	{
		const char c = Text.GetData()[i];
		if (c == '"' || c == '\\')
		{
			Out.AppendFormat("\\{}", c);
		}
		else if (static_cast<unsigned char>(c) < 0x20u)
		{
			Out.AppendFormat("\\u{:04x}", static_cast<unsigned>(static_cast<unsigned char>(c)));
		}
		else
		{
			Out.Append(FStringView(&c, 1u));
		}
	}
	Out.Append("\"");
}

// A value, or a limit (< 0: none); null where there is none or the value is not finite.
inline void AppendJsonNumber (FString& Out, double Value, bool bLimit = false)
{
	if (std::isfinite(Value) && (!bLimit || Value >= 0.0))
	{
		Out.AppendFormat("{:.9g}", Value);
	}
	else
	{
		Out.Append("null");
	}
}
}


/**
 * Appends one figure to the file FRT_PERF_FIGURES names, as one JSON object on a line of its own (schema v1: test,
 * prefix, name, value, unit, better, spec, revision, guard, target, judged, build); prints nothing. Nothing without the
 * variable, and nothing in Debug. Test: the running gtest test. Prefix as printed ("[registry]": the brackets are
 * dropped). Names are unique within a test: the comparison driver (Tools/Verify/RelativePerf.py) rejects a repeated one.
 */
inline void ReportFigure (
	const char* Prefix,
	const char* Name,
	double Measured,
	const char* Unit,
	const SBudget& Budget,
	bool bJudged,
	EBetter Better = EBetter::Lower)
{
	if constexpr (FRT_BUILD_DEBUG)
	{
		(void)Prefix, (void)Name, (void)Measured, (void)Unit, (void)Budget, (void)bJudged, (void)Better;
	}
	else
	{
		const std::filesystem::path file = platform::GetEnvironmentPath("FRT_PERF_FIGURES");
		if (file.empty())
		{
			return;
		}
		const ::testing::TestInfo* test = ::testing::UnitTest::GetInstance()->current_test_info();
		const FString testName =
			test != nullptr ? FString::Format("{}.{}", test->test_suite_name(), test->name()) : FString();
		FString line("{\"v\":1,\"test\":");
		report_detail::AppendJsonString(line, testName.View());
		line.Append(",\"prefix\":");
		report_detail::AppendJsonString(
			line, FStringView(Prefix != nullptr ? Prefix : "").TrimStart("[ ").TrimEnd("] "));
		line.Append(",\"name\":");
		report_detail::AppendJsonString(line, FStringView(Name));
		line.Append(",\"value\":");
		report_detail::AppendJsonNumber(line, Measured);
		line.Append(",\"unit\":");
		report_detail::AppendJsonString(line, FStringView(Unit));
		line.AppendFormat(",\"better\":\"{}\",\"spec\":", Better == EBetter::Higher ? "higher" : "lower");
		report_detail::AppendJsonNumber(line, Budget.Spec, true);
		line.Append(",\"revision\":");
		report_detail::AppendJsonNumber(line, Budget.Revision, true);
		line.Append(",\"guard\":");
		report_detail::AppendJsonNumber(line, Budget.GetGuard(), true);
		line.Append(",\"target\":");
		report_detail::AppendJsonNumber(line, Budget.GetJudged(), true);
		line.AppendFormat(
			",\"judged\":{},\"build\":\"{}\"}}\n", bJudged ? "true" : "false",
			FRT_BUILD_RELEASE ? "Release" : "Development");
		platform::CAppendFile out;
		FString error;
		if (!out.Open(file, true, &error)
			|| !out.Append(std::span(reinterpret_cast<const uint8*>(line.CStr()), line.Len()), &error))
		{
			ADD_FAILURE() << "FRT_PERF_FIGURES: " << error.CStr();
		}
	}
}

/**
 * Prints one measurement as "<Prefix> <Name> <value> <unit> (5.11 ...; proposed ...; guard ...) <Note>", records it
 * as a test property, reports it (ReportFigure) and judges it (see the header comment). bJudge false: printed only (a
 * size §5.11 reports without a budget). Lower is better for every figure it takes.
 */
inline void CheckBudget (
	const char* Prefix,
	const char* Name,
	double Measured,
	const SBudget& Budget,
	const char* Unit,
	const char* Note = "",
	bool bJudge = true)
{
	FString line = FString::Format("{} {:<34} {:>10.4f} {}", Prefix, Name, Measured, Unit);
	FString limits;
	if (Budget.Spec >= 0.0)
	{
		limits.AppendFormat("5.11 {:.3f}: {}", Budget.Spec, Measured <= Budget.Spec ? "met" : "MISSED");
	}
	if (Budget.Revision >= 0.0)
	{
		limits.AppendFormat(
			"{}proposed revision {:.3f}: {}", limits.IsEmpty() ? "" : "; ", Budget.Revision,
			Measured <= Budget.Revision ? "met" : "MISSED");
	}
	constexpr bool bOptimized = !FRT_BUILD_DEBUG;
	const double guard = Budget.GetGuard();
	if constexpr (bOptimized)
	{
		if (guard >= 0.0)
		{
			limits.AppendFormat("{}guard {:.3f}", limits.IsEmpty() ? "" : "; ", guard);
		}
	}
	line.AppendFormat(" ({})", limits.IsEmpty() ? FStringView("not budgeted") : limits.View());
	if (Note != nullptr && Note[0] != '\0')
	{
		line.AppendFormat(" {}", Note);
	}
	std::printf("%s\n", line.CStr());
	::testing::Test::RecordProperty(Name, FString::Format("{:.4f}", Measured).CStr());
	ReportFigure(Prefix, Name, Measured, Unit, Budget, bJudge);
	if constexpr (bOptimized)
	{
		// FRT_PERF_JUDGE=0 keeps memory judged: it is the same on every machine.
		if (!bJudge || (!IsPerfJudged() && FStringView(Unit) != FStringView("MB")))
		{
			return;
		}
		if (IsPerfStrict())
		{
			if (Budget.GetJudged() >= 0.0)
			{
				EXPECT_LE(Measured, Budget.GetJudged()) << Name << " (FRT_PERF_STRICT: 5.11 or the proposed revision)";
			}
		}
		else if (guard >= 0.0)
		{
			EXPECT_LE(Measured, guard) << Name << " (regression guard)";
		}
	}
	else
	{
		(void)bJudge;
	}
}
}
