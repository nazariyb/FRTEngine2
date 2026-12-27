#pragma once

#include <span>
#include <vector>

#include "CoreTypes.h"
#include "Assets/Meta/Validation.h"
#include "Assets/Registry/RegistryTypes.h"
#include "Containers/String.h"
#include "Containers/StringView.h"
#include "Diagnostics/Diagnostics.h"


namespace frt::assets
{
struct SFileData;
struct SMount;


/**
 * One run of RunValidation as its checks see it: what is validated, what is in scope, and the problems the run found
 * itself. Private to Validation.cpp, which holds the run and most checks, and to the checks that have a file of their
 * own: CheckNames (ValidateNames.cpp), CheckCode (ValidateCode.cpp) and CheckTracking (ValidatePairs.cpp).
 */
struct ValidationRun_T
{
	struct SPair
	{
		MountId Mount = InvalidMountId;
		FString Source;   // mount paths
		FString Meta;
	};


	ValidationRun_T (const CRegistryView& InView, const SValidateOptions& InOptions);

	[[nodiscard]] const SMount* MountOf (FStringView Subject) const noexcept;

	[[nodiscard]] bool IsInMountScope (FStringView Subject) const noexcept;

	[[nodiscard]] bool IsInPaths (FStringView Subject) const;

	[[nodiscard]] bool IsInScope (FStringView Subject) const { return IsInMountScope(Subject) && IsInPaths(Subject); }

	// File per the diagnostics convention for a file's or folder's mount path; empty for a mount root or no mount.
	[[nodiscard]] FString GetSourceFileOf (FStringView MountPath) const;

	// A V-only problem about Subject (a file's or folder's mount path), File per the diagnostics convention.
	SDiagnostic& Add (
		ESeverity Severity,
		uint32 Code,
		FStringView Subject,
		FString Message,
		FStringView FieldPath = {});

	// ---- The checks that have a file of their own ----

	// NAME002: the names of the files in scope that no `Validation.Naming` pattern of their type matches.
	void CheckNames ();

	// What the source code names and the registry does not hold, or holds by another GUID or path (CodeUses.h).
	void CheckCode ();

	// ---- VCS003: one StatusOf per provider over every pair in scope ----

	void AddPair (const SFileData& Source, std::vector<SPair>& Pairs) const;

	void CheckTracking (std::span<const SPair> Pairs);

	const CRegistryView& View;
	const SValidateOptions& Options;
	const CMountTable& Mounts;
	std::vector<uint8> InScopeMount;
	std::vector<IVcsProvider*> Providers;
	std::vector<FString> FoldedPaths;
	std::vector<SDiagnostic> Own;
};
}
