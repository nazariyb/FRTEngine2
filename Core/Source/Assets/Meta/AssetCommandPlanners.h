#pragma once

#include <filesystem>
#include <optional>

#include "CoreTypes.h"
#include "Assets/Meta/OpJournal.h"
#include "Containers/String.h"
#include "Containers/StringView.h"
#include "Diagnostics/Diagnostics.h"


/**
 * What the planners of the asset commands share, private to their files (PlanFiles.cpp: create a meta, move, delete) and
 * to AssetCommands.cpp, which defines it and runs what they planned. AssetCommands.h declares the planners themselves.
 */
namespace frt::assets
{
class CAssetWriter;
struct SMount;


struct SResolved
{
	const SMount* Mount = nullptr;
	std::filesystem::path Absolute;
	FString Relative;
};


// MountPath in a mount of the writer's owner root.
[[nodiscard]] std::optional<SResolved> ResolveIn (const CAssetWriter& Writer, FStringView MountPath);

// File per the diagnostics convention: Subject's, when it lies in a mount of the writer's owner root.
[[nodiscard]] SDiagnostic MakeProblem (
	const CAssetWriter& Writer,
	ESeverity Severity,
	uint32 Code,
	FStringView Subject,
	FString Message);

// An op of that verb without a step, its id new.
[[nodiscard]] SAssetOp MakeOp (FStringView Verb);

[[nodiscard]] SAssetOpStep MakeStep (EAssetOpStep Kind, FStringView Path, FStringView ToPath = FStringView());
}
