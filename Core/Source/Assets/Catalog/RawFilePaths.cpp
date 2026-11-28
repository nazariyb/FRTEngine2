#include "Assets/Catalog/RawFilePaths.h"

#include <optional>

#include "Assets/AssetRegistry.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Registry/RegistryView.h"


// The raw-file resolvers (RawFilePaths.h): the dev one here; the cooked one is piece I7's.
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
}
