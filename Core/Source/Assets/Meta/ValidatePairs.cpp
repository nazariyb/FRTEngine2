#include "Assets/Meta/ValidationImpl.h"

#include <algorithm>
#include <filesystem>
#include <iterator>
#include <map>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "Assets/AssetDiagnosticCodes.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Vcs/VcsProvider.h"


namespace frt::assets
{
namespace
{
[[nodiscard]] bool IsTracked (const SVcsStatus& Status) noexcept
{
	return Status.State != EVcsState::Untracked;
}
}


void ValidationRun_T::AddPair (const SFileData& Source, std::vector<SPair>& Pairs) const
{
	if (Options.PairProblems != nullptr || Source.Mount >= Providers.size() || Providers[Source.Mount] == nullptr)
	{
		return;
	}
	FString meta = GetMetaPath(Source.MountPath);
	if (const std::optional<uint32> row = View.FindMetaOfSource(Source.MountPath); row.has_value())
	{
		SFileData data;
		if (View.GetFile(*row, data))
		{
			meta = FString(data.MountPath);   // as spelled on disk
		}
	}
	Pairs.push_back(SPair { Source.Mount, FString(Source.MountPath), std::move(meta) });
}

void ValidationRun_T::CheckTracking (std::span<const SPair> Pairs)
{
	if (Options.PairProblems != nullptr)
	{
		std::copy_if(
			Options.PairProblems->begin(), Options.PairProblems->end(), std::back_inserter(Own),
			[this] (const SDiagnostic& Problem) { return IsInScope(Problem.Subject); });
		return;
	}
	std::map<MountId, std::vector<const SPair*>> byMount;
	for (const SPair& pair : Pairs)
	{
		byMount[pair.Mount].push_back(&pair);
	}
	std::map<IVcsProvider*, std::vector<const SPair*>> byProvider;
	for (const auto& [mount, pairs] : byMount)
	{
		std::vector<const SPair*>& list = byProvider[Providers[mount]];
		list.insert(list.end(), pairs.begin(), pairs.end());
	}
	for (const auto& [provider, pairs] : byProvider)
	{
		std::vector<FString> files;
		std::vector<const SPair*> asked;
		for (const SPair* pair : pairs)
		{
			const std::optional<std::filesystem::path> source = Mounts.FromMountPath(pair->Source);
			const std::optional<std::filesystem::path> meta = Mounts.FromMountPath(pair->Meta);
			if (source.has_value() && meta.has_value())
			{
				files.push_back(FString::FromPath(*source));
				files.push_back(FString::FromPath(*meta));
				asked.push_back(pair);
			}
		}
		std::vector<SVcsStatus> status;
		const SVcsResult result = provider->StatusOf(files, status);
		if (result.Error != EVcsError::None || status.size() != files.size())
		{
			continue;   // nothing is known: no finding
		}
		for (size_t i = 0u; i < asked.size(); ++i)
		{
			const bool bSource = IsTracked(status[2u * i]);
			const bool bMeta = IsTracked(status[2u * i + 1u]);
			if (bSource == bMeta)
			{
				continue;
			}
			const FString command = provider->GetAddCommand(files[2u * i + (bSource ? 1u : 0u)]);
			const FString hint = command.IsEmpty() ? FString() : FString::Format(" ({})", command);
			SDiagnostic& problem = Add(
				ESeverity::Warning, Vcs003, asked[i]->Source,
				bSource
					? FString::Format(
						"generated locally: commit it. '{}' is tracked and its meta is not{}",
						ToDisplayText(asked[i]->Source), hint)
					: FString::Format(
						"'{}' is not tracked and its meta is: add it{}", ToDisplayText(asked[i]->Source), hint));
			// File names the half the VCS does not track, the one to add (the problems panel's fix-it).
			FStringView mountName;
			FStringView relative;
			const FStringView untracked = bSource ? asked[i]->Meta.View() : asked[i]->Source.View();
			if (const SMount* mount = MountOf(untracked);
				mount != nullptr && SplitMountPath(untracked, mountName, relative))
			{
				problem.File = mount->GetSourceFile(relative);
			}
		}
	}
}
}
