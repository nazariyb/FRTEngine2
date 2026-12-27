#include "Assets/Meta/ValidationImpl.h"

#include <algorithm>
#include <filesystem>
#include <iterator>
#include <map>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "Assets/Discovery/Mounts.h"
#include "Assets/Meta/MetaPaths.h"
#include "Assets/Registry/RegistryView.h"
#include "Assets/Vcs/VcsProvider.h"
#include "Assets/Vcs/VcsStatusTable.h"


namespace frt::assets
{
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
			const auto addCommand = [&] (bool bMeta)
			{
				return provider->GetAddCommand(files[2u * i + (bMeta ? 1u : 0u)]);
			};
			if (std::optional<SDiagnostic> problem = CheckPairTracking(
				Mounts, asked[i]->Source, asked[i]->Meta, status[2u * i], status[2u * i + 1u], addCommand))
			{
				Own.push_back(std::move(*problem));
			}
		}
	}
}
}
