// The cross-asset validator registry and its run (Assets/Validation/DataValidator.h, design §6.8 layer 3, M6 decision 30;
// piece V6), in every configuration, with the tests' own validators over DocTest documents. Invariants:
// - a registration without a name or a type, of an object registered already, of a taken name, or past the fixed
//   storage is refused, and the registry is as it was;
// - ReleaseDataValidators forgets exactly the validators of the released image (the objects in it, or registered under
//   it), an empty image releases nothing, and the others keep their order;
// - a run on a worker while validators register and release calls one snapshot of the registry, in registration order,
//   each validator once, without holding the registry's mutex (in a child process, seed and size at the test);
// - RunDataValidators calls every validator once, in registration order, with lookups over the view it was given
//   (the text query in the view's order, primaries, rows, tags, mount paths), and turns every report into one DATA010:
//   the subject the record's mount path, the field path and severity as reported (an unknown severity an error), the
//   message led by the validator's name; a report on an id the view does not hold keeps an empty subject and names the id;
//   a retired id leads to one record, whichever of the lookups or the report is given it;
// - RunValidation (`validate`) lists those results with their File (a row's: its table's file, the subject keeping the
//   row), under the folder's `Validation:` severity, keeps two results on one subject and field apart, takes them in a
//   run limited to paths when a path lies in the record's root and not with an empty list or a scope without the
//   record's mount; a result on an id the view does not hold is shown on the scope's /Project root (else its root)
//   under the same root rule; without the game module the M5 info line stays and no error appears.
// Each test registers its validators under an image of its own and releases it, so none stays in the process-wide
// registry for a later test.
#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <random>
#include <span>
#include <thread>
#include <utility>
#include <vector>

#include "TestCommon.h"
#include "TestProcess.h"
#include "Assets/BenchmarkBudget.h"
#include "Assets/Documents/DocumentTestTypes.h"
#include "Assets/Meta/MigrationsTestUtils.h"
#include "Assets/Registry/RegistryTestFixture.h"
#include "Assets/Rules/RulesTestUtils.h"
#include "Reflect/ScopedTestTypes.h"

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/AssetId.h"
#include "Assets/AssetRegistry.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Meta/Validation.h"
#include "Assets/Registry/RegistryDelta.h"
#include "Assets/Registry/RegistryStore.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Validation/DataValidator.h"
#include "Jobs/WorkerPool.h"
#include "Log/Log.h"
#include "Platform/ModuleImage.h"
#include "Platform/Platform.h"

using namespace frt;
using namespace frt::assets;
using namespace frt::assets::registry_test;
using namespace frt::test::documents;


namespace
{
using FValidateBody = std::function<void(const SDataValidatorLookup&, SDataValidateContext&)>;


// A validator whose Validate is the test's (counting its runs).
class CTestValidator final : public IDataValidator
{
public:
	CTestValidator (FStringLiteral Name, FStringLiteral TypeName, FValidateBody InBody = {})
		: Info { Name, TypeName }
		, Body(std::move(InBody))
	{}

	virtual SDataValidatorInfo GetInfo () const noexcept override { return Info; }

	virtual void Validate (const SDataValidatorLookup& Lookup, SDataValidateContext& Context) const override
	{
		++Runs;
		if (Body)
		{
			Body(Lookup, Context);
		}
	}

	SDataValidatorInfo Info;
	FValidateBody Body;
	mutable uint32 Runs = 0u;
};


/**
 * Validators registered as one test module's: each under Image, a buffer of this object's, so the destructor's
 * ReleaseDataValidators(Image) forgets them all (registered under that image) and no test leaves one behind.
 */
class CScopedValidators
{
public:
	explicit CScopedValidators (std::initializer_list<const IDataValidator*> Validators = {})
		: Image { ImageBytes, ImageBytes + sizeof(ImageBytes) }
	{
		for (const IDataValidator* validator : Validators)
		{
			bRegistered = RegisterDataValidator(*validator, &Image) && bRegistered;
		}
	}

	~CScopedValidators () { ReleaseDataValidators(Image); }

	CScopedValidators (const CScopedValidators&) = delete;
	CScopedValidators& operator= (const CScopedValidators&) = delete;

	uint8 ImageBytes[16] = {};
	platform::SModuleImage Image;
	bool bRegistered = true;
};


// The assets log at Error while it lives: a test that is refused on purpose many times prints no warning per refusal.
struct SQuietAssetsLog
{
	SQuietAssetsLog ()
		: Previous(log::GetMinLevel(log::Assets))
		, bOwnLevel(Previous != log::GetMinLevel("v6.no-such-category"))
	{
		(void)log::SetMinLevel(log::Assets, log::ELevel::Error);
	}

	~SQuietAssetsLog ()
	{
		if (bOwnLevel)
		{
			(void)log::SetMinLevel(log::Assets, Previous);
		}
		else
		{
			log::ResetMinLevel(log::Assets);
		}
	}

	log::ELevel Previous;
	bool bOwnLevel;
};


constexpr FStringLiteral AlphaPath = "/Project/Weapons/Alpha.frt";
constexpr FStringLiteral GammaPath = "/Project/Weapons/Gamma.frt";
constexpr FStringLiteral BetaPath = "/Project/Spares/Beta.frt";
constexpr FStringLiteral AmmoPath = "/Project/Data/Ammo.frt";

// Rule files, and both roots' Schemas/Migrations.yml up to date, so that `validate` finds no MIG001 there.
void WriteRoots (const test::rules::CRulesTree& Tree)
{
	Tree.WriteEngineRules("FormatVersion: 1\n");
	Tree.WriteProjectRules("FormatVersion: 1\n");
	test::meta::WriteCurrentMigrations(Tree.Tree.EngineDir());
	test::meta::WriteCurrentMigrations(Tree.Tree.ProjectDir());
}

// Three weapons (Alpha and Gamma share the DisplayName Sword; Beta is Axe) and an ammo table, in a tree of the test's.
void WriteWeapons (const test::rules::CRulesTree& Tree)
{
	WriteRoots(Tree);
	Tree.WriteProjectContent("Weapons/Alpha.frt", "$type: DocTest.Weapon\nDisplayName: Sword\nDamage: 30\n");
	Tree.WriteProjectContent("Weapons/Gamma.frt", "$type: DocTest.Weapon\nDisplayName: Sword\n");
	Tree.WriteProjectContent("Spares/Beta.frt", "$type: DocTest.Weapon\nDisplayName: Axe\n");
	Tree.WriteProjectContent(
		"Data/Ammo.frt",
		"$type: frt.DataTable\n$rowType: DocTest.AmmoRow\nRows:\n  Rifle556: { Damage: 12, Caliber: \"5.56\" }\n");
}


// A registry over Tree, scanned and idle.
struct SScannedRegistry
{
	explicit SScannedRegistry (const test::rules::CRulesTree& Tree)
		: Pool(jobs::SWorkerPoolDesc { .ThreadCount = 2u })
	{
		SAssetRegistryDesc desc;
		desc.Mounts = std::make_shared<const CMountTable>(Tree.Resolve());
		desc.Pool = &Pool;
		Registry = std::make_unique<CAssetRegistry>(std::move(desc));
		Registry->Start();
		bSettled = Registry->WaitForInitialScan(60.0) && test::WaitUntil([&]
		{
			Pool.PumpCompletions();
			Registry->Pump();
			return Registry->IsIdle();
		}, std::chrono::seconds(60));
	}

	~SScannedRegistry () { Registry->ShutDown(); }

	[[nodiscard]] const CRegistryView& View () const { return Registry->Live(); }

	[[nodiscard]] SAssetId64 IdOf (FStringView Path) const
	{
		SAssetData data;
		const SRecordId record = FindRecord(View(), Path);
		return record.IsValid() && View().GetRecord(record, data) ? data.Id64 : SAssetId64 {};
	}

	jobs::CWorkerPool Pool;
	std::unique_ptr<CAssetRegistry> Registry;
	bool bSettled = false;
};


std::vector<SDiagnostic> RunAll (const CRegistryView& View, uint32* OutReturned = nullptr)
{
	std::vector<SDiagnostic> results;
	const uint32 returned = RunDataValidators(View, [&] (const SDiagnostic& Result) { results.push_back(Result); });
	if (OutReturned != nullptr)
	{
		*OutReturned = returned;
	}
	return results;
}

std::vector<const SDiagnostic*> FindCode (std::span<const SDiagnostic> Problems, uint32 Code)
{
	std::vector<const SDiagnostic*> found;
	for (const SDiagnostic& problem : Problems)
	{
		if (problem.Code == Code)
		{
			found.push_back(&problem);
		}
	}
	return found;
}

// Reports every DisplayName two or more DocTest.Weapon records share, once, on the first in the query's order, naming all
// of them by mount path (Core-TestGame's rule over the tests' own type).
void ReportSharedNames (const SDataValidatorLookup& Lookup, SDataValidateContext& Context, ESeverity Severity)
{
	std::vector<SAssetId64> ids;
	if (!Lookup.QueryIds("type:DocTest.Weapon", ids))
	{
		return;
	}
	std::vector<bool> reported(ids.size(), false);
	for (size_t i = 0u; i < ids.size(); ++i)
	{
		reflect::SComputedValue name;
		if (reported[i] || !Lookup.GetTagValue(ids[i], "DisplayName", name) || name.Text.IsEmpty())
		{
			continue;
		}
		FString paths;
		uint32 sharing = 0u;
		for (size_t j = i; j < ids.size(); ++j)
		{
			reflect::SComputedValue other;
			if (Lookup.GetTagValue(ids[j], "DisplayName", other) && other.Text == name.Text)
			{
				FString path;
				EXPECT_TRUE(Lookup.GetPath(ids[j], path));
				paths += sharing++ == 0u ? FString() : FString(", ");
				paths += path;
				reported[j] = true;
			}
		}
		if (sharing > 1u)
		{
			Context.Report(
				Severity, ids[i], "DisplayName", FString::Format("'{}' is shared by {}", name.Text, paths).View());
		}
	}
}
}


TEST(DataValidatorTest, ARegistrationIsRefusedWithoutANameOrATypeForAnObjectRegisteredAlreadyAndForATakenName)
{
	const uint32 before = GetDataValidatorCount();
	const CTestValidator nameless("", "DocTest.Weapon");
	const CTestValidator typeless("Test.Typeless", "");
	const CTestValidator first("Test.Unique", "DocTest.Weapon");
	const CTestValidator sameName("Test.Unique", "DocTest.Loadout");
	const CTestValidator other("Test.Other", "DocTest.Weapon");
	CScopedValidators scope;
	EXPECT_FALSE(RegisterDataValidator(nameless, &scope.Image)) << "DATA010 names its validator";
	EXPECT_FALSE(RegisterDataValidator(typeless, &scope.Image));
	EXPECT_EQ(GetDataValidatorCount(), before);
	ASSERT_TRUE(RegisterDataValidator(first, &scope.Image));
	EXPECT_EQ(GetDataValidatorCount(), before + 1u);
	EXPECT_FALSE(RegisterDataValidator(first, &scope.Image)) << "the same object twice";
	EXPECT_FALSE(RegisterDataValidator(sameName, &scope.Image)) << "a name another validator holds";
	EXPECT_EQ(GetDataValidatorCount(), before + 1u);
	EXPECT_TRUE(RegisterDataValidator(other, &scope.Image));
	EXPECT_EQ(GetDataValidatorCount(), before + 2u);

	// The refused ones never run; the registered ones run once each.
	const test::rules::CRulesTree tree("Відмови валідаторів");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	const SScannedRegistry registry(tree);
	ASSERT_TRUE(registry.bSettled);
	EXPECT_TRUE(RunAll(registry.View()).empty());
	EXPECT_EQ(first.Runs, 1u);
	EXPECT_EQ(other.Runs, 1u);
	EXPECT_EQ(nameless.Runs + typeless.Runs + sameName.Runs, 0u);
}


namespace
{
// 100 distinct names as static constant arrays (FStringLiteral takes only those): more validators than the registry holds.
template <uint32 I>
struct TNumberedName
{
	static constexpr char Text[] = {
		'C', 'a', 'p', '.', static_cast<char>('0' + I / 100u), static_cast<char>('0' + I / 10u % 10u),
		static_cast<char>('0' + I % 10u), '\0'
	};
	static constexpr FStringLiteral Name = Text;
};


template <uint32... Is>
std::array<CTestValidator, sizeof...(Is)> MakeNumberedValidators (std::integer_sequence<uint32, Is...>)
{
	return { CTestValidator(TNumberedName<Is>::Name, "DocTest.Weapon")... };
}
}


TEST(DataValidatorTest, AFullRegistryRefusesEveryValidatorAfterItsLastFreeEntry)
{
	const std::array<CTestValidator, 100u> validators =
		MakeNumberedValidators(std::make_integer_sequence<uint32, 100u>());
	const uint32 before = GetDataValidatorCount();
	uint32 accepted = 0u;
	uint32 firstRefused = ~0u;
	{
		const SQuietAssetsLog quiet;   // one refusal line per validator past the last free entry
		CScopedValidators scope;
		for (uint32 i = 0u; i < validators.size(); ++i)
		{
			const bool bAccepted = RegisterDataValidator(validators[i], &scope.Image);
			if (bAccepted)
			{
				++accepted;
				EXPECT_EQ(firstRefused, ~0u) << "accepted after a refusal: " << i;
			}
			else if (firstRefused == ~0u)
			{
				firstRefused = i;
			}
		}
		EXPECT_NE(firstRefused, ~0u) << "100 validators fit: the fixed storage is larger than this test assumes";
		EXPECT_GE(before + accepted, 32u) << "a registry too small for a game's validators";
		EXPECT_EQ(GetDataValidatorCount(), before + accepted);
	}
	EXPECT_EQ(GetDataValidatorCount(), before) << "the scope's release forgets every one it registered";
}

TEST(DataValidatorTest, ReleasingAnImageForgetsItsValidatorsAloneAndAnEmptyImageReleasesNothing)
{
	// The objects of image A lie in it; c is registered under A from outside it (the same-image rule); b is image B's.
	struct SImageA
	{
		CTestValidator A1 { "Test.A1", "DocTest.Weapon" };
		CTestValidator A2 { "Test.A2", "DocTest.Weapon" };
	};
	auto a = std::make_unique<SImageA>();
	auto c = std::make_unique<CTestValidator>(FStringLiteral("Test.C"), FStringLiteral("DocTest.Weapon"));
	const platform::SModuleImage imageA { a.get(), a.get() + 1 };
	const uint32 before = GetDataValidatorCount();
	/**
	 * Image A's release however the test returns (a failed ASSERT included), before its validators are freed. When the
	 * registry still holds more than it did before, image A's objects are leaked instead: a broken release fails this test
	 * alone, and a later test meets a stale validator, never a freed one.
	 */
	struct SReleaseOnExit
	{
		const platform::SModuleImage& Image;
		uint32 Before;
		std::unique_ptr<SImageA>& A;
		std::unique_ptr<CTestValidator>& C;
		~SReleaseOnExit ()
		{
			ReleaseDataValidators(Image);
			if (GetDataValidatorCount() != Before)
			{
				ADD_FAILURE()
					<< "image A's release kept a validator: its objects are leaked so that no later test calls a freed one";
				(void)A.release();
				(void)C.release();
			}
		}
	} const releaseA { imageA, before, a, c };
	// Image B's, released first (declared after image A's guard).
	const CTestValidator b("Test.B", "DocTest.Weapon");
	const CTestValidator again("Test.A1", "DocTest.Weapon");
	CScopedValidators scopeB;
	ASSERT_TRUE(RegisterDataValidator(a->A1, &imageA));
	ASSERT_TRUE(RegisterDataValidator(b, &scopeB.Image));
	ASSERT_TRUE(RegisterDataValidator(*c, &imageA));
	ASSERT_TRUE(RegisterDataValidator(a->A2, &imageA));
	ASSERT_EQ(GetDataValidatorCount(), before + 4u);

	ReleaseDataValidators(platform::SModuleImage {});
	EXPECT_EQ(GetDataValidatorCount(), before + 4u) << "a barrier that unloads no code releases nothing";

	ReleaseDataValidators(imageA);
	EXPECT_EQ(GetDataValidatorCount(), before + 1u);
	// What remains runs; what went does not, and its names are free again.
	const test::rules::CRulesTree tree("Звільнення образу");
	tree.WriteEngineRules("FormatVersion: 1\n");
	tree.WriteProjectRules("FormatVersion: 1\n");
	const SScannedRegistry registry(tree);
	ASSERT_TRUE(registry.bSettled);
	(void)RunAll(registry.View());
	EXPECT_EQ(b.Runs, 1u);
	EXPECT_EQ(a->A1.Runs + a->A2.Runs + c->Runs, 0u);
	EXPECT_TRUE(RegisterDataValidator(again, &scopeB.Image)) << "the released validator's name is free";
	EXPECT_EQ(GetDataValidatorCount(), before + 2u);
}


namespace
{
// The concurrency child's fixed seed and size (FixtureSize: Debug runs a fifth of the cycles).
constexpr uint64 ConcurrencySeed = 0xDA7A010ull;
constexpr uint32 ConcurrencyWorkers = 3u;
constexpr uint32 ChurnCount = 8u;
constexpr FStringLiteral ChurnNames[ChurnCount] = {
	"Churn.0", "Churn.1", "Churn.2", "Churn.3", "Churn.4", "Churn.5", "Churn.6", "Churn.7"
};

// The indices of the validators the current run on this thread called, in call order (0: the resident one).
thread_local std::vector<uint32> RunLog;


// Notes its index in its thread's RunLog; the resident one also reads the registry's count from inside its Validate.
class CConcurrentValidator final : public IDataValidator
{
public:
	static constexpr FStringLiteral TypeName = "DocTest.Weapon";

	CConcurrentValidator (FStringLiteral Name, uint32 InIndex)
		: Info { Name, TypeName }
		, Index(InIndex)
	{}

	virtual SDataValidatorInfo GetInfo () const noexcept override { return Info; }

	virtual void Validate (const SDataValidatorLookup&, SDataValidateContext&) const override
	{
		RunLog.push_back(Index);
		// A run holding the registry's mutex deadlocks in this call; ~0u notes a count without this validator in it.
		if (Index == 0u && GetDataValidatorCount() == 0u)
		{
			RunLog.push_back(~0u);
		}
	}

	SDataValidatorInfo Info;
	uint32 Index;
};


// What is wrong with one run's RunLog, or empty: the resident validator first and once, then churn validators in
// registration (index) order, each once.
FString DescribeRunLogViolation (std::span<const uint32> Log)
{
	if (Log.empty() || Log[0] != 0u)
	{
		return FString("the resident validator did not run first");
	}
	for (size_t i = 1u; i < Log.size(); ++i)
	{
		if (Log[i] == ~0u)
		{
			return FString("the resident validator read a count of 0 while it was registered");
		}
		if (Log[i] == 0u || Log[i] > ChurnCount || Log[i] <= Log[i - 1u])
		{
			return FString::Format(
				"entry {} is {} after {}: not one snapshot in registration order", i, Log[i], Log[i - 1u]);
		}
	}
	return FString();
}

/**
 * The concurrency child (no arguments). ConcurrencyWorkers threads run RunDataValidators over an empty view again and
 * again while this thread, Cycles times, registers a seeded subset of ChurnCount validators under an image (in index
 * order) and releases that image. Every validator object outlives every run, as the barrier's drain guarantees for a
 * module's. Prints seed, cycles, runs, refused, violations (with the first few described) and afterRelease; a child that
 * reached the end exits 0.
 */
int RunConcurrencyChild (std::span<const FString> Arguments)
{
	if (!Arguments.empty())
	{
		return 2;
	}
	const uint32 cycles = bench::FixtureSize(2000u);
	std::printf("seed=%llx\ncycles=%u\n", static_cast<unsigned long long>(ConcurrencySeed), cycles);
	std::fflush(stdout);   // the seed survives a deadlock the parent kills
	const CRegistryStore store;
	const CRegistryView& view = store.Live();
	const uint32 before = GetDataValidatorCount();

	uint8 residentBytes[1] = {};
	const platform::SModuleImage residentImage { residentBytes, residentBytes + 1 };
	const CConcurrentValidator resident("Concurrent.Resident", 0u);
	if (before != 0u || !RegisterDataValidator(resident, &residentImage))
	{
		std::printf("setup: %u validators registered before the child's\n", before);
		return 3;
	}
	std::vector<CConcurrentValidator> churn;
	churn.reserve(ChurnCount);
	for (uint32 i = 0u; i < ChurnCount; ++i)
	{
		churn.emplace_back(ChurnNames[i], i + 1u);
	}
	uint8 churnBytes[1] = {};
	const platform::SModuleImage churnImage { churnBytes, churnBytes + 1 };

	std::atomic<uint32> started { 0u };
	std::atomic<bool> bStop { false };
	std::atomic<uint64> runs { 0u };
	std::atomic<uint32> violations { 0u };
	std::mutex printMutex;
	std::vector<std::thread> workers;
	for (uint32 w = 0u; w < ConcurrencyWorkers; ++w)
	{
		workers.emplace_back([&]
		{
			bool bFirst = true;
			do
			{
				RunLog.clear();
				(void)RunDataValidators(view, [] (const SDiagnostic&) {});
				runs.fetch_add(1u, std::memory_order_relaxed);
				if (bFirst)
				{
					started.fetch_add(1u);
					bFirst = false;
				}
				if (const FString why = DescribeRunLogViolation(RunLog);
					!why.IsEmpty() && violations.fetch_add(1u) < 4u)
				{
					const std::lock_guard lock(printMutex);
					std::printf("violation: %s\n", why.CStr());
				}
			}
			while (!bStop.load());
		});
	}
	while (started.load() < ConcurrencyWorkers)
	{
		std::this_thread::yield();   // every worker runs before the churn starts
	}

	std::mt19937_64 random(ConcurrencySeed);
	uint32 refused = 0u;
	for (uint32 cycle = 0u; cycle < cycles; ++cycle)
	{
		const uint64 subset = random();
		for (uint32 i = 0u; i < ChurnCount; ++i)
		{
			if ((subset >> i) & 1u)
			{
				refused += RegisterDataValidator(churn[i], &churnImage) ? 0u : 1u;
			}
		}
		ReleaseDataValidators(churnImage);
	}
	bStop.store(true);
	for (std::thread& worker : workers)
	{
		worker.join();
	}
	ReleaseDataValidators(residentImage);
	std::printf(
		"runs=%llu\nrefused=%u\nviolations=%u\nafterRelease=%u\n", static_cast<unsigned long long>(runs.load()),
		refused, violations.load(), GetDataValidatorCount());
	return 0;
}

const bool bConcurrencyChildRegistered = test::RegisterChildMode("data-validator-concurrency", &RunConcurrencyChild);
}


/**
 * Runs on workers (the Asset problems panel's) alongside registration and release: each run calls one snapshot of the
 * registry, in registration order, each validator once, and calls them without the registry's mutex (the resident
 * validator reads the count from inside its Validate). In a child process, since a run that held the mutex there would
 * deadlock: seed 0xDA7A010, 3 workers, FixtureSize(2000) cycles of a seeded subset of 8 validators registered and
 * released.
 */
TEST(DataValidatorTest, RunsOnWorkersCallOneSnapshotInRegistrationOrderWithoutTheLockWhileValidatorsRegisterAndRelease)
{
	const std::vector<FString> arguments { FString(test::ChildModeSwitch) + "data-validator-concurrency" };
	const test::SProcessResult child =
		test::RunProcess(platform::GetExecutablePath(), arguments, {}, std::chrono::seconds(60));
	const FString output = child.Output.Replace("\r\n", "\n");
	const FString seed = FString::Format("seed {:x}: ", ConcurrencySeed);
	ASSERT_EQ(child.ExitCode, 0) << seed.CStr() << "(-1: killed after 60 s, a run holding the lock?)\n"
		<< output.CStr() << child.Errors.CStr();
	EXPECT_TRUE(output.Contains(FString::Format("seed={:x}\ncycles={}\n", ConcurrencySeed, bench::FixtureSize(2000u))))
		<< output.CStr();
	EXPECT_TRUE(output.Contains("\nrefused=0\nviolations=0\nafterRelease=0\n")) << seed.CStr() << output.CStr();
	EXPECT_FALSE(output.Contains("\nruns=0\n")) << output.CStr();
}

TEST(
	DataValidatorTest, EachValidatorRunsOnceOverTheViewThroughItsLookupsAndEveryReportIsOneData010OnItsRecordsMountPath)
{
	const test::CScopedTestTypes types { test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<SWeaponData>() };
	ASSERT_TRUE(types.IsRegistered());
	const test::rules::CRulesTree tree("Перехресні валідатори 校验");
	WriteWeapons(tree);
	const SScannedRegistry registry(tree);
	ASSERT_TRUE(registry.bSettled);
	const CRegistryView& view = registry.View();
	const SAssetId64 alpha = registry.IdOf(AlphaPath);
	const SAssetId64 beta = registry.IdOf(BetaPath);
	const SAssetId64 gamma = registry.IdOf(GammaPath);
	const SAssetId64 ammo = registry.IdOf(AmmoPath);
	ASSERT_TRUE(alpha.IsValid() && beta.IsValid() && gamma.IsValid() && ammo.IsValid()) << Dump(view).CStr();

	std::vector<FStringView> order;   // which validator ran when
	const CTestValidator lookups(
		"Test.Lookups", "DocTest.Weapon", [&] (const SDataValidatorLookup& Lookup, SDataValidateContext& Context)
	{
		order.push_back("Test.Lookups");
		std::vector<SAssetId64> ids;
		ASSERT_TRUE(Lookup.QueryIds("type:DocTest.Weapon", ids));
		EXPECT_EQ(ids, (std::vector<SAssetId64> { beta, alpha, gamma })) << "the view's order: by mount path";
		ids.clear();
		ASSERT_TRUE(Lookup.QueryIds("type:DocTest.Weapon Damage>=30", ids));
		EXPECT_EQ(ids, std::vector<SAssetId64> { alpha });
		EXPECT_FALSE(Lookup.QueryIds("type:NoSuch.Type", ids)) << "a query that does not compile";
		EXPECT_FALSE(Lookup.QueryIds("Damage>=", ids));

		SAssetId64 primary;
		ASSERT_NE(Lookup.FindPrimary, nullptr);
		EXPECT_TRUE(Lookup.FindPrimary(Lookup.Context, "Weapon", "beta", &primary))
			<< "Alias:Name under the portable fold";
		EXPECT_EQ(primary, beta);
		EXPECT_FALSE(Lookup.FindPrimary(Lookup.Context, "Weapon", "Delta", &primary));
		uint64 row = 0u;
		ASSERT_NE(Lookup.FindRow, nullptr);
		EXPECT_TRUE(Lookup.FindRow(Lookup.Context, ammo, "Rifle556", 0u, &row));
		EXPECT_EQ(row, MakeRowId("Rifle556"));
		EXPECT_FALSE(Lookup.FindRow(Lookup.Context, ammo, "Pistol9", 0u, &row));
		reflect::SComputedValue damage;
		EXPECT_TRUE(Lookup.GetTagValue(ammo, "Damage", damage, row)) << "a row's tag";
		EXPECT_EQ(static_cast<int64>(damage.Bits), 12);
		reflect::SComputedValue name;
		EXPECT_TRUE(Lookup.GetTagValue(beta, "DisplayName", name));
		EXPECT_EQ(name.Text, "Axe");
		EXPECT_FALSE(Lookup.GetTagValue(beta, "NoSuchTag", name));
		FString path;
		EXPECT_TRUE(Lookup.GetPath(ammo, path));
		EXPECT_EQ(path, AmmoPath);
		EXPECT_FALSE(Lookup.GetPath(SAssetId64 { 0x0123456789abcdefull }, path));

		Context.Report(ESeverity::Warning, beta, "Damage", "a warning about Beta");
		Context.Report(static_cast<ESeverity>(7), gamma, "", "a severity no ESeverity names");
		Context.Error(SAssetId64 { 0x0123456789abcdefull }, "about an asset the view does not hold");
	});
	const CTestValidator shared(
		"Test.SharedNames", "DocTest.Weapon", [&] (const SDataValidatorLookup& Lookup, SDataValidateContext& Context)
	{
		order.push_back("Test.SharedNames");
		ReportSharedNames(Lookup, Context, ESeverity::Error);
	});
	const CScopedValidators scope { &lookups, &shared };
	ASSERT_TRUE(scope.bRegistered);

	uint32 returned = 0u;
	const std::vector<SDiagnostic> results = RunAll(view, &returned);
	EXPECT_EQ(lookups.Runs, 1u);
	EXPECT_EQ(shared.Runs, 1u);
	EXPECT_EQ(order, (std::vector<FStringView> { "Test.Lookups", "Test.SharedNames" })) << "registration order";
	ASSERT_EQ(results.size(), 4u) << test::rules::DescribeDiagnostics(results).CStr();
	EXPECT_EQ(returned, 4u);
	for (const SDiagnostic& result : results)
	{
		EXPECT_EQ(result.Code, Data010) << result.Message.CStr();
		EXPECT_TRUE(result.File.IsEmpty()) << "the run knows no disk layout: validate fills File";
	}
	EXPECT_EQ(results[0].Severity, ESeverity::Warning);
	EXPECT_EQ(results[0].Subject, BetaPath);
	EXPECT_EQ(results[0].FieldPath, "Damage");
	EXPECT_EQ(results[0].Message, "Test.Lookups: a warning about Beta");
	EXPECT_EQ(results[1].Severity, ESeverity::Error) << "an unknown severity is an error";
	EXPECT_EQ(results[1].Subject, GammaPath);
	EXPECT_TRUE(results[2].Subject.IsEmpty());
	EXPECT_EQ(
		results[2].Message,
		"Test.Lookups: about an asset the view does not hold (reported on asset 0123456789abcdef, which the "
		"registry does not hold)");
	EXPECT_EQ(results[3].Severity, ESeverity::Error);
	EXPECT_EQ(results[3].Subject, AlphaPath) << "the first of the records sharing the name, in the query's order";
	EXPECT_EQ(results[3].FieldPath, "DisplayName");
	EXPECT_EQ(
		results[3].Message, FString::Format("Test.SharedNames: 'Sword' is shared by {}, {}", AlphaPath, GammaPath));
}

// A table whose meta lists the GUID of another that was consolidated into it. A tag keeps the 64 bits of the id its reference
// declares, so a validator may hold a retired one: its path and a report on it lead to the row that the other lookups read. An id
// that a row has now always has its path: a query lists the rows of both of two files with one GUID, and no reference leads to
// what the second alone has.
TEST(DataValidatorTest, ThePathAndTheReportOfARetiredIdLeadWhereTheOtherLookupsDo)
{
	const test::CScopedTestTypes types { test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<SWeaponData>() };
	ASSERT_TRUE(types.IsRegistered());
	const SGuid consolidated = MakeProvisionalGuid("/Project/Data/OldAmmo.frt");
	SRecordUpsert table = MakeRecord(AmmoPath, reflect::core_types::Get().DataTable, "Document");
	table.SubEntries.push_back(SSubEntryDecl {
		"Rifle556",
		MakeRowId("Rifle556"),
		test::CScopedTestTypes::Find<SAmmoRow>(),
		ERecordFlags::None,
		{ MakeIntTag("Damage", 12) }
	});
	table.Aliases.push_back(SAssetId { consolidated, 0u });
	constexpr FStringLiteral copyPath = "/Project/Data/Ammo2.frt";
	SRecordUpsert copy = MakeRecord(copyPath, reflect::core_types::Get().DataTable, "Document");
	copy.Guid = table.Guid;
	copy.SubEntries.push_back(SSubEntryDecl {
		"Slug12", MakeRowId("Slug12"), test::CScopedTestTypes::Find<SAmmoRow>(), ERecordFlags::None, {}
	});
	const SAssetId64 ofTheCopy = MakeAssetId64(SAssetId { table.Guid, MakeRowId("Slug12") });
	SRegistryDelta delta = MakeMountsDelta();
	delta.FileUpserts.push_back(MakeFile(AmmoPath));
	delta.FileUpserts.push_back(MakeFile(copyPath));
	delta.RecordUpserts.push_back(std::move(table));
	delta.RecordUpserts.push_back(std::move(copy));
	CRegistryStore store;
	store.Commit(std::move(delta));

	const SAssetId64 row = MakeAssetId64(SAssetId { consolidated, MakeRowId("Rifle556") });
	const SAssetId64 whole = MakeAssetId64(SAssetId { consolidated, 0u });
	const SAssetId64 gone = MakeAssetId64(SAssetId { consolidated, MakeRowId("Pistol9") });
	const CTestValidator validator(
		"Test.Retired", "DocTest.AmmoRow", [&] (const SDataValidatorLookup& Lookup, SDataValidateContext& Context)
	{
		reflect::SComputedValue damage;
		EXPECT_TRUE(Lookup.GetTagValue(row, "Damage", damage));
		EXPECT_EQ(static_cast<int64>(damage.Bits), 12);
		FString path;
		EXPECT_TRUE(Lookup.GetPath(row, path));
		EXPECT_EQ(path, "/Project/Data/Ammo.frt#Rifle556");
		EXPECT_TRUE(Lookup.GetPath(whole, path));
		EXPECT_EQ(path, AmmoPath);
		EXPECT_FALSE(Lookup.GetTagValue(gone, "Damage", damage));
		EXPECT_FALSE(Lookup.GetPath(gone, path)) << "a row the table does not have";
		EXPECT_TRUE(Lookup.GetPath(ofTheCopy, path));
		EXPECT_EQ(path, "/Project/Data/Ammo2.frt#Slug12");
		Context.Error(row, "too weak");
		Context.Error(gone, "not there");
		Context.Error(ofTheCopy, "too heavy");
	});
	const CScopedValidators scope { &validator };
	ASSERT_TRUE(scope.bRegistered);
	const std::vector<SDiagnostic> results = RunAll(store.Live());
	EXPECT_EQ(validator.Runs, 1u);
	ASSERT_EQ(results.size(), 3u);
	EXPECT_EQ(results[0].Subject, "/Project/Data/Ammo.frt#Rifle556");
	EXPECT_EQ(results[0].Message, "Test.Retired: too weak");
	EXPECT_TRUE(results[1].Subject.IsEmpty()) << results[1].Subject.CStr();
	EXPECT_EQ(results[2].Subject, "/Project/Data/Ammo2.frt#Slug12");
	EXPECT_EQ(results[2].Message, "Test.Retired: too heavy");
}

TEST(DataValidatorTest, ValidateListsData010InScopeWithItsFileTheFoldersSeverityAndARunLimitedToPathsAsksTheRecordsRoot)
{
	const test::CScopedTestTypes types { test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<SWeaponData>() };
	ASSERT_TRUE(types.IsRegistered());
	const test::rules::CRulesTree tree("Перевірка в validate");
	WriteWeapons(tree);
	tree.WriteProjectContent("Weapons/Assets.yml", "FormatVersion: 1\nValidation:\n  DATA010: Warning\n");
	const SScannedRegistry registry(tree);
	ASSERT_TRUE(registry.bSettled);
	const SAssetId64 beta = registry.IdOf(BetaPath);
	const SAssetId64 alpha = registry.IdOf(AlphaPath);
	const CTestValidator shared(
		"Test.SharedNames", "DocTest.Weapon", [] (const SDataValidatorLookup& Lookup, SDataValidateContext& Context)
	{
		ReportSharedNames(Lookup, Context, ESeverity::Error);
	});
	// Two results on one subject and field, told apart by their messages only; one on Beta, outside Weapons/.
	const CTestValidator twice(
		"Test.Twice", "DocTest.Weapon", [&] (const SDataValidatorLookup&, SDataValidateContext& Context)
	{
		Context.Report(ESeverity::Error, alpha, "DisplayName", "first remark");
		Context.Report(ESeverity::Error, alpha, "DisplayName", "second remark");
		Context.Report(ESeverity::Error, beta, "", "about Beta");
	});
	const CScopedValidators scope { &shared, &twice };
	ASSERT_TRUE(scope.bRegistered);

	const CMountTable& mounts = registry.Registry->GetMounts();
	SValidateOptions options;
	options.Mounts = &mounts;
	options.Rules = &registry.Registry->GetRules();
	const auto validate = [&] (const SValidateOptions& Options)
	{
		std::vector<SDiagnostic> problems;
		RunValidation(registry.View(), Options, problems);
		return problems;
	};

	const std::vector<SDiagnostic> whole = validate(options);
	const std::vector<const SDiagnostic*> found = FindCode(whole, Data010);
	ASSERT_EQ(found.size(), 4u) << test::rules::DescribeDiagnostics(whole).CStr();
	// Sorted by subject, then code and field path; the two remarks keep the order they were reported in.
	EXPECT_EQ(found[0]->Subject, BetaPath);
	EXPECT_EQ(found[0]->Severity, ESeverity::Error) << "Spares/ has no Validation: override";
	EXPECT_EQ(found[0]->File, "Content/Spares/Beta.frt");
	EXPECT_EQ(found[1]->Subject, AlphaPath);
	EXPECT_EQ(found[1]->File, "Content/Weapons/Alpha.frt");
	EXPECT_EQ(found[1]->FieldPath, "DisplayName");
	for (size_t i = 1u; i < found.size(); ++i)
	{
		EXPECT_EQ(found[i]->Subject, AlphaPath) << i;
		EXPECT_EQ(found[i]->Severity, ESeverity::Warning) << "Weapons/Assets.yml: DATA010 is a warning there; " << i;
	}
	EXPECT_TRUE(found[1]->Message.StartsWith("Test.SharedNames: 'Sword' is shared by")) << found[1]->Message.CStr();
	EXPECT_EQ(found[2]->Message, "Test.Twice: first remark");
	EXPECT_EQ(found[3]->Message, "Test.Twice: second remark");
	const SValidationCounts counts = CountValidation(whole);
	EXPECT_EQ(counts.Errors, 1u) << test::rules::DescribeDiagnostics(whole).CStr();

	// Limited to a path of the records' root that is none of theirs: the cross-asset results are the root's.
	SValidateOptions limited = options;
	limited.Paths = std::vector<FString> { FString(AmmoPath) };
	EXPECT_EQ(FindCode(validate(limited), Data010).size(), 4u);
	limited.Paths = std::vector<FString> {};
	EXPECT_TRUE(FindCode(validate(limited), Data010).empty()) << "a limited run that names nothing";
	const SMount* engine = mounts.Find("Engine");
	ASSERT_NE(engine, nullptr);
	SValidateOptions engineOnly = options;
	engineOnly.Scope = { engine->Id };
	EXPECT_TRUE(FindCode(validate(engineOnly), Data010).empty()) << "the records' mount is out of scope";
	EXPECT_EQ(shared.Runs, 3u) << "once per run, and not for a limited run that names nothing";
}

TEST(DataValidatorTest, AData010OnATableRowKeepsTheRowAsItsSubjectAndNamesTheTablesFile)
{
	const test::CScopedTestTypes types { test::TypeDescOf<SAmmoRow>(), test::TypeDescOf<SWeaponData>() };
	ASSERT_TRUE(types.IsRegistered());
	const test::rules::CRulesTree tree("Рядок таблиці 行");
	WriteWeapons(tree);
	tree.WriteProjectContent("Data/Assets.yml", "FormatVersion: 1\nValidation:\n  DATA010: Warning\n");
	const SScannedRegistry registry(tree);
	ASSERT_TRUE(registry.bSettled);
	const FString rowPath = FString(AmmoPath) + "#Rifle556";
	// A validator over the rows' type: a query for rows hands it the row, and it reports on the row.
	const CTestValidator rows(
		"Test.Rows", "DocTest.AmmoRow", [&] (const SDataValidatorLookup& Lookup, SDataValidateContext& Context)
	{
		std::vector<SAssetId64> ids;
		ASSERT_TRUE(Lookup.QueryIds("rows type:DocTest.AmmoRow", ids));
		ASSERT_EQ(ids.size(), 1u) << "`rows` lists the table's rows";
		FString path;
		EXPECT_TRUE(Lookup.GetPath(ids[0], path));
		EXPECT_EQ(path, rowPath);
		Context.Report(ESeverity::Error, ids[0], "Caliber", "a remark about the row");
	});
	const CScopedValidators scope { &rows };
	ASSERT_TRUE(scope.bRegistered);

	SValidateOptions options;
	options.Mounts = &registry.Registry->GetMounts();
	options.Rules = &registry.Registry->GetRules();
	std::vector<SDiagnostic> problems;
	RunValidation(registry.View(), options, problems);
	const std::vector<const SDiagnostic*> found = FindCode(problems, Data010);
	ASSERT_EQ(found.size(), 1u) << test::rules::DescribeDiagnostics(problems).CStr();
	EXPECT_EQ(found[0]->Subject, rowPath);
	EXPECT_EQ(found[0]->File, "Content/Data/Ammo.frt") << "the row's table: no file is named after a row";
	EXPECT_EQ(found[0]->FieldPath, "Caliber");
	EXPECT_EQ(found[0]->Message, "Test.Rows: a remark about the row");
	EXPECT_EQ(found[0]->Severity, ESeverity::Warning) << "Data/Assets.yml: DATA010 is a warning in the table's folder";
	EXPECT_EQ(rows.Runs, 1u);
}

TEST(DataValidatorTest, AData010OnAnIdTheRegistryDoesNotHoldIsShownOnTheProjectsRootAndAskedForByThatRootsPaths)
{
	const test::rules::CRulesTree tree("Невідомий ідентифікатор");
	WriteRoots(tree);
	const SScannedRegistry registry(tree);
	ASSERT_TRUE(registry.bSettled);
	const CTestValidator unheld(
		"Test.Unheld", "DocTest.Weapon", [] (const SDataValidatorLookup&, SDataValidateContext& Context)
	{
		Context.Error(SAssetId64 { 0x0123456789abcdefull }, "a stale id");
	});
	const CScopedValidators scope { &unheld };
	ASSERT_TRUE(scope.bRegistered);

	const CMountTable& mounts = registry.Registry->GetMounts();
	const SMount* project = mounts.Find("Project");
	const SMount* engine = mounts.Find("Engine");
	ASSERT_TRUE(project != nullptr && engine != nullptr);
	SValidateOptions options;
	options.Mounts = &mounts;
	options.Rules = &registry.Registry->GetRules();
	// The subjects of the DATA010s a run lists.
	const auto listed = [&] (const SValidateOptions& Options)
	{
		std::vector<SDiagnostic> problems;
		RunValidation(registry.View(), Options, problems);
		std::vector<FString> subjects;
		for (const SDiagnostic* problem : FindCode(problems, Data010))
		{
			EXPECT_EQ(
				problem->Message,
				"Test.Unheld: a stale id (reported on asset 0123456789abcdef, which the registry does not hold)");
			EXPECT_EQ(problem->Severity, ESeverity::Error);
			EXPECT_TRUE(problem->File.IsEmpty()) << "a root is no file: " << problem->File.CStr();
			subjects.push_back(problem->Subject);
		}
		return subjects;
	};
	using FSubjects = std::vector<FString>;

	EXPECT_EQ(listed(options), FSubjects { FString("/Project") })
		<< "every mount in scope (the problems panel's), /Engine first";
	SValidateOptions projectOnly = options;
	projectOnly.Scope = { project->Id };
	EXPECT_EQ(listed(projectOnly), FSubjects { FString("/Project") }) << "a project's run";
	SValidateOptions engineOnly = options;
	engineOnly.Scope = { engine->Id };
	EXPECT_EQ(listed(engineOnly), FSubjects { FString("/Engine") }) << "a scope without /Project: its root";

	SValidateOptions limited = options;
	limited.Paths = FSubjects { FString("/Project/Notes/Readme.txt") };
	EXPECT_EQ(listed(limited), FSubjects { FString("/Project") })
		<< "a path of the project's root asks (no file need be there)";
	limited.Paths = FSubjects { FString("/Engine/Fonts/None.ttf") };
	EXPECT_TRUE(listed(limited).empty()) << "a path of the engine's root alone does not ask the project's";
	limited.Paths = FSubjects {};
	EXPECT_TRUE(listed(limited).empty()) << "a limited run that names nothing";
	EXPECT_EQ(unheld.Runs, 5u) << "once per run, and not for a limited run that names nothing";
}

TEST(DataValidatorTest, WithoutTheGameModuleTheInfoLineStaysAndNoErrorAppears)
{
	// Documents of a type no module registered here (a project run whose module is not built).
	const test::rules::CRulesTree tree("Без модуля гри");
	WriteRoots(tree);
	tree.WriteProjectContent("Named/Alpha.frt", "$type: Missing.Named\nDisplayName: Sword\n");
	tree.WriteProjectContent("Named/Gamma.frt", "$type: Missing.Named\nDisplayName: Sword\n");
	const SScannedRegistry registry(tree);
	ASSERT_TRUE(registry.bSettled);
	// A validator of that type (a Core one, say): its type does not compile in a query, so it finds nothing to report.
	bool bQueried = true;
	const CTestValidator missing(
		"Test.MissingNamed", "Missing.Named", [&] (const SDataValidatorLookup& Lookup, SDataValidateContext&)
	{
		std::vector<SAssetId64> ids;
		bQueried = Lookup.QueryIds("type:Missing.Named", ids);
	});
	const CScopedValidators scope { &missing };
	ASSERT_TRUE(scope.bRegistered);

	SValidateOptions options;
	options.Mounts = &registry.Registry->GetMounts();
	options.Rules = &registry.Registry->GetRules();
	// A project run: its own mounts (AssetTool's OwnMounts), whose root the info line names.
	const SMount* project = registry.Registry->GetMounts().Find("Project");
	ASSERT_NE(project, nullptr);
	options.Scope = { project->Id };
	options.MissingGameModule = "the game module Missing is not built";
	std::vector<SDiagnostic> problems;
	RunValidation(registry.View(), options, problems);
	EXPECT_EQ(missing.Runs, 1u);
	EXPECT_FALSE(bQueried);
	EXPECT_TRUE(FindCode(problems, Data010).empty()) << test::rules::DescribeDiagnostics(problems).CStr();
	const std::vector<const SDiagnostic*> infos = FindCode(problems, Type001);
	ASSERT_EQ(infos.size(), 1u) << test::rules::DescribeDiagnostics(problems).CStr();
	EXPECT_EQ(infos[0]->Severity, ESeverity::Info);
	EXPECT_EQ(infos[0]->Subject, "/Project");
	EXPECT_TRUE(infos[0]->Message.Contains("2 documents not checked")) << infos[0]->Message.CStr();
	EXPECT_EQ(CountValidation(problems).Errors, 0u) << test::rules::DescribeDiagnostics(problems).CStr();
}
