#include "Assets/Catalog/RawFilePaths.h"

#include <optional>

#include "Assets/AssetRegistry.h"
#include "Assets/Catalog/CookedRegistry.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Registry/RegistryView.h"
#include "Platform/FileSystem.h"


// The raw-file resolvers (RawFilePaths.h): the dev one over the registry (S0) and Release's over the cooked registry's raw
// records (piece I7).
namespace frt::assets
{
#if FRT_WITH_DEV_TOOLS
namespace
{
class CRegistryRawFilePaths final : public IRawFilePaths
{
public:
	CRegistryRawFilePaths (const CAssetRegistry& InRegistry, const CMountTable& InMounts) noexcept
		: Registry(InRegistry)
		, Mounts(InMounts)
	{
	}

	std::filesystem::path Resolve (SAssetId64 Id) const override
	{
		const CRegistryView& view = Registry.Live();
		const std::optional<SRecordId> record = view.Find(Id);
		if (!record.has_value())
		{
			return {};
		}
		// A sub-entry's file is its owner's: raw-copied kinds copy files, never parts of them.
		SAssetData data;
		if (!view.GetRecord(view.GetOwner(*record), data))
		{
			return {};
		}
		return Mounts.FromMountPath(data.MountPath.View()).value_or(std::filesystem::path());
	}

private:
	const CAssetRegistry& Registry;
	const CMountTable& Mounts;
};
}


std::unique_ptr<IRawFilePaths> CreateRegistryRawFilePaths (const CAssetRegistry& Registry, const CMountTable& Mounts)
{
	return std::make_unique<CRegistryRawFilePaths>(Registry, Mounts);
}
#endif


namespace
{
// Release's (compiled into every configuration): the cooked registry's raw record (M7 decision 11) -> its mount path ->
// the package's mount table (decision 7).
class CCookedRawFilePaths final : public IRawFilePaths
{
public:
	CCookedRawFilePaths (const CCookedRegistry& InCooked, const CMountTable& InMounts) noexcept
		: Cooked(InCooked)
		, Mounts(InMounts)
	{
	}

	std::filesystem::path Resolve (SAssetId64 Id) const override
	{
		// An id a material holds may name its texture by a former GUID: the cook keeps a raw record's aliases, as a cooked
		// asset's, so the alias goes to the record first (a record's own id stays itself).
		const SAssetId64 canonical = Cooked.ResolveAlias(Id);
		const std::optional<FStringView> mountPath = canonical.IsValid() ? Cooked.FindRawMountPath(canonical) : std::nullopt;
		if (!mountPath)
		{
			return {};
		}
		const std::optional<uint32> record = Cooked.FindRecord(canonical);
		const uint64 subId = record ? Cooked.GetAssetId(*record).SubId : 0u;
		if (subId == 0u)
		{
			return Mounts.FromMountPath(*mountPath).value_or(std::filesystem::path());
		}
		// A sub-asset's raw record is named "<file>#<label>", and its file is its owner's: raw-copied kinds copy files, never
		// parts of them. Both parts may hold '#' - a glTF image without a name is "image:#0", the second "image:Sky" is
		// "image:Sky#2" (GltfImporter's labels), and a file name may hold one - so the split is the one whose label is the
		// record's: an imported sub-asset's SubId is MakeSubId of its label.
		const FStringView path = *mountPath;
		const auto forEachSplit = [&path] (auto&& Visit) -> std::filesystem::path
		{
			// Before each '#', from the last to the first (one at offset 0 names no file), as dev's FindByPath tries them.
			for (uint32 i = path.Len(); i > 1u; --i)
			{
				if (path[i - 1u] == '#')
				{
					if (std::filesystem::path file = Visit(path.Left(i - 1u), path.RightChop(i)); !file.empty())
					{
						return file;
					}
				}
			}
			return {};
		};
		if (std::filesystem::path file = forEachSplit([&] (FStringView File, FStringView Label)
		{
			return MakeSubId(Label) == subId ? Mounts.FromMountPath(File).value_or(std::filesystem::path()) : std::filesystem::path();
		}); !file.empty())
		{
			return file;
		}
		// A sub-asset renamed through its meta's SubAssets.Renamed keeps its old label's id, so no split's label gives it: then
		// the split is the one dev's FindByPath takes, the longest file part that is a file - in a package, one it ships.
		return forEachSplit([&] (FStringView File, FStringView) -> std::filesystem::path
		{
			std::optional<std::filesystem::path> file = Mounts.FromMountPath(File);
			const std::optional<platform::SFileStat> stat = file ? platform::Stat(*file) : std::nullopt;
			return stat && !stat->bDirectory ? std::move(*file) : std::filesystem::path();
		});
	}

private:
	const CCookedRegistry& Cooked;
	const CMountTable& Mounts;
};
}


std::unique_ptr<IRawFilePaths> CreateCookedRawFilePaths (const CCookedRegistry& Cooked, const CMountTable& Mounts)
{
	return std::make_unique<CCookedRawFilePaths>(Cooked, Mounts);
}
}
