#include "Assets/Meta/MaterialMigrationCompare.h"


// The material migrations' compare (MaterialMigrationCompare.h; M7 decision 36; M9a decision 61): lifted from M7's
// CMaterialMigration (MigrateMaterials.cpp) unchanged but for the record it works on and the material file it is given.
#if FRT_WITH_DEV_TOOLS

#include <algorithm>
#include <array>
#include <utility>

#include "Assets/AssetRegistry.h"
#include "Assets/Discovery/Mounts.h"
#include "Assets/Meta/LegacyMaterialReader.h"
#include "Assets/Meta/Migrations.h"
#include "Assets/Registry/RegistryRecords.h"
#include "Assets/Registry/RegistryView.h"
#include "Graphics/Render/MaterialApply.h"
#include "Graphics/Render/MaterialData.h"
#include "Graphics/Render/MaterialUseReader.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeRegistry.h"


namespace frt::assets
{
namespace
{
using graphics::SMaterialData;
using graphics::SMaterialFields;

[[nodiscard]] reflect::TypeId GetMaterialType () noexcept
{
	return reflect::CTypeRegistry::Get().Find(reflect::TTypeTraits<SMaterialData>::Name).Type;
}
}


CMaterialMigrationCompare::CMaterialMigrationCompare (const SMigrateContext& InContext)
	: Context(InContext)
{}

bool CMaterialMigrationCompare::ReadDocument (
	reflect::HDataNode Root,
	FStringView MountPath,
	const std::filesystem::path& File,
	const SMaterialFields& Default,
	SMaterialFields& Out,
	SDiagnostic& Error) const
{
	SMaterialData data;
	reflect::SWalkOptions options;
	options.Subject = MountPath;
	reflect::SWalkReport report;
	const reflect::HDataNode layers[] = { Root };
	if (!reflect::ReadEffective(GetMaterialType(), layers, &data, options, &report) || report.HasErrors())
	{
		const auto first = std::find_if(
			report.Diagnostics.begin(), report.Diagnostics.end(),
			[] (const SDiagnostic& Diagnostic) { return Diagnostic.Severity == ESeverity::Error; });
		if (first != report.Diagnostics.end())
		{
			Error = *first;
		}
		else
		{
			Error = SDiagnostic();
			Error.Message = FString::Format("it does not read as {}", reflect::TTypeTraits<SMaterialData>::Name);
		}
		return false;
	}
	ReadMaterialData(data, graphics::ComputeMaterialPresentMask(Root), File, Default, Out);
	return true;
}

void CMaterialMigrationCompare::ReadMaterialData (
	const SMaterialData& Data,
	uint64 Mask,
	const std::filesystem::path& File,
	const SMaterialFields& Default,
	SMaterialFields& Out) const
{
	graphics::ApplyMaterialData(
		Data, Mask, Default, [this] (SAssetId64 Id) { return Context.Registry->Live().Find(Id).has_value(); }, {}, Out);
	CompareTextures(Out, File);
	FString* const fields[graphics::MaterialTextureCount] = {
		&Out.BaseColorTexturePath, &Out.EmissiveTexturePath, &Out.MetallicRoughnessTexturePath, &Out.NormalTexturePath,
		&Out.OcclusionTexturePath
	};
	const std::array<SAssetId64, graphics::MaterialTextureCount> ids = graphics::GetMaterialTextureIds(Data);
	for (uint32 i = 0u; i < graphics::MaterialTextureCount; ++i)
	{
		if ((Mask & graphics::GetMaterialLeafBit(graphics::MaterialTextureLeaves[i])) != 0u)
		{
			*fields[i] = DecidedTextureMountPath(ids[i]);
		}
	}
}

FString CMaterialMigrationCompare::DecidedTextureMountPath (SAssetId64 Id) const
{
	if (!Id.IsValid())
	{
		return FString();
	}
	frt_assert(Context.Registry != nullptr);
	const CRegistryView& view = Context.Registry->Live();
	const std::optional<SRecordId> record = view.Find(Id);
	SAssetData data;
	return record.has_value() && view.GetRecord(view.GetOwner(*record), data) ? data.MountPath : FString();
}

void CMaterialMigrationCompare::CompareTextures (SMaterialFields& Fields, const std::filesystem::path& File) const
{
	frt_assert(Context.Registry != nullptr && Context.Mounts != nullptr);
	FString* const fields[] = {
		&Fields.BaseColorTexturePath, &Fields.EmissiveTexturePath, &Fields.MetallicRoughnessTexturePath,
		&Fields.NormalTexturePath, &Fields.OcclusionTexturePath
	};
	const CRegistryView& view = Context.Registry->Live();
	for (FString* field : fields)
	{
		if (field->IsEmpty())
		{
			continue;
		}
		const std::filesystem::path file = ResolveLegacyTexturePath(File, field->View());
		const std::optional<FString> mountPath = Context.Mounts->ToMountPath(file);
		if (!mountPath.has_value())
		{
			*field = FString::FromPath(file, EPathStyle::Generic);
			continue;
		}
		*field = *mountPath;
		SAssetData data;
		if (const std::optional<SRecordId> record = view.FindByPath(*mountPath);
			record.has_value() && view.GetRecord(view.GetOwner(*record), data)
			&& data.MountPath.FoldCase() == mountPath->FoldCase())
		{
			*field = data.MountPath;
		}
	}
}

std::vector<SMaterialCompareDefault> CMaterialMigrationCompare::GetDefaults (
	std::span<const graphics::SMaterialUse> Uses)
{
	std::vector<SMaterialCompareDefault> defaults;
	defaults.push_back({ SMaterialFields(), FString("SMaterial{}") });
	for (const graphics::SMaterialUse& use : Uses)
	{
		defaults.push_back({
			graphics::MakeRecordedDefault(use),
			FString::Format(
				"the default recorded for {} {} ({:016x})", use.MaterialPath,
				use.IsStandalone()
					? FString("standalone")
					: FString::Format("model:{}#{}", use.ModelPath, use.AssimpIndex),
				use.DefaultHash)
		});
	}
	return defaults;
}

SMaterialComparison CMaterialMigrationCompare::Compare (
	std::span<const SMaterialCompareDefault> Defaults,
	FMaterialFieldsRead ReadOld,
	FMaterialFieldsRead ReadNew)
{
	SMaterialComparison out;
	for (const SMaterialCompareDefault& entry : Defaults)
	{
		SMaterialFields before;
		SMaterialFields after;
		SDiagnostic error;
		if (!ReadOld(entry.Fields, before, error))
		{
			out.Failed = std::move(error);
			out.bOldReadFailed = true;
			return out;
		}
		if (!ReadNew(entry.Fields, after, error))
		{
			out.Failed = std::move(error);
			return out;
		}
		if (const std::optional<FString> difference = graphics::DiffMaterialFields(before, after);
			difference.has_value())
		{
			out.Difference = FString::Format("over {}: {}", entry.Label, *difference);
			return out;
		}
		++out.Compared;
	}
	return out;
}
}

#endif
