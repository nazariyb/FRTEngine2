#include "Assets/Catalog/RawFilePaths.h"

#include <optional>

#include "Assets/AssetRegistry.h"
#include "Assets/Catalog/CookedRegistry.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Registry/RegistryView.h"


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
		// A sub-asset's raw record is named "file#label" (a label holds no '#'): its file is its owner's, since raw-copied
		// kinds copy files, never parts of them.
		FStringView file = *mountPath;
		if (const std::optional<uint32> record = Cooked.FindRecord(canonical); record && Cooked.GetAssetId(*record).SubId != 0u)
		{
			const uint32 label = file.FindLast("#");
			file = label != FStringView::NotFound ? file.Left(label) : file;
		}
		return Mounts.FromMountPath(file).value_or(std::filesystem::path());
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
