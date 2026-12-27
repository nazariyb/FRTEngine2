#include "Assets/Pipeline/Builders/MaterialBase.h"

#include <utility>
#include <vector>

#include "Assets/Types/CookedContainer.h"
#include "Diagnostics/Diagnostics.h"
#include "Graphics/Render/MaterialData.h"
#include "Reflect/TreeWalkers.h"
#include "Reflect/TypeRegistry.h"


namespace frt::assets
{
namespace
{
using reflect::HDataNode;

// The registered type whose cooked TypeId (XXH3_64 of its stable name) is TypeId: its name, else the id in hex.
FString DescribeCookedType (const reflect::CTypeRegistry& Types, uint64 TypeId)
{
	for (uint32 i = 0u; i < Types.GetCount(); ++i)
	{
		const reflect::STypeInfo* const info = Types.Get(static_cast<reflect::TypeId>(i));
		if (info != nullptr && GetCookedTypeId(info->Name) == TypeId)
		{
			return FString(info->Name);
		}
	}
	return FString::Format("type {:016x}", TypeId);
}

// The leaves of Mask kept from a base's full tree (ReadCookedTree's: every field, in descriptor order): a root leaf by its
// key, a group's leaves inside the group's map; a group none of whose leaves the mask has is left out.
void CopyDecidedLeaves (HDataNode Base, uint64 Mask, reflect::CDataTreeBuilder& Builder)
{
	Builder.BeginMap(0u, 0u, reflect::ECollectionStyle::Block);
	for (uint32 i = 0u; i < Base.GetCount(); ++i)
	{
		const reflect::SDataChild child = Base.GetChild(i);
		bool bGroup = false;
		uint64 groupMask = 0u;
		for (uint32 leaf = 0u; leaf < graphics::MaterialLeafCount; ++leaf)
		{
			const FStringView path = graphics::MaterialLeafPaths[leaf];
			const uint32 dot = path.Find('.');
			const uint64 bit = uint64 { 1u } << leaf;
			if (dot == FStringView::NotFound)
			{
				if (path == child.Key && (Mask & bit) != 0u)
				{
					Builder.Key(child.Key, 0u, 0u);
					Builder.Subtree(child.Value);
				}
			}
			else if (path.Left(dot) == child.Key)
			{
				bGroup = true;
				groupMask |= Mask & bit;
			}
		}
		if (!bGroup || groupMask == 0u || !child.Value.IsMap())
		{
			continue;
		}
		Builder.Key(child.Key, 0u, 0u);
		Builder.BeginMap(0u, 0u, child.Value.GetCollectionStyle());
		for (uint32 j = 0u; j < child.Value.GetCount(); ++j)
		{
			const reflect::SDataChild leafChild = child.Value.GetChild(j);
			for (uint32 leaf = 0u; leaf < graphics::MaterialLeafCount; ++leaf)
			{
				const FStringView path = graphics::MaterialLeafPaths[leaf];
				const uint32 dot = path.Find('.');
				if (dot != FStringView::NotFound && path.Left(dot) == child.Key
					&& path.RightChop(dot + 1u) == leafChild.Key && (Mask & (uint64 { 1u } << leaf)) != 0u)
				{
					Builder.Key(leafChild.Key, 0u, 0u);
					Builder.Subtree(leafChild.Value);
				}
			}
		}
		Builder.End();
	}
	Builder.End();
}
}


FString DescribeMaterialId (const SAssetId& Id)
{
	return Id.SubId == 0u ? Id.Guid.ToString() : FString::Format("{}#{:016x}", Id.Guid.ToString(), Id.SubId);
}

bool ReadMaterialBase (std::span<const uint8> Header, const SAssetId& Id, MaterialBase_D& Out, FString& OutWhy)
{
	const auto fail = [&OutWhy] (FString Why)
	{
		OutWhy = std::move(Why);
		return false;
	};
	const reflect::CTypeRegistry& types = reflect::CTypeRegistry::Get();
	const reflect::TypeId type = types.Find(reflect::TTypeTraits<graphics::SMaterialData>::Name).Type;
	const reflect::STypeInfo* const material = type != reflect::InvalidTypeId ? types.Get(type) : nullptr;
	if (material == nullptr)
	{
		return fail(FString::Format("{} is no registered type", reflect::TTypeTraits<graphics::SMaterialData>::Name));
	}
	SCookedDataView view;
	FString why;
	if (!ReadCookedDataChunk(Header, view, &why))
	{
		return fail(FString::Format("the output of {} is no cooked Header: {}", DescribeMaterialId(Id), why));
	}
	if (view.Header.TypeId != GetCookedTypeId(material->Name))
	{
		return fail(FString::Format("names a {}, not a material", DescribeCookedType(types, view.Header.TypeId)));
	}
	if (view.Header.TypeVersion != graphics::MaterialTypeVersion
		|| view.Header.SchemaHash != GetCookedHashPrefix(material->Schema.SchemaHashCook) || view.Payload.size() < 8u)
	{
		return fail(FString::Format(
			"the output of {} is not this build's {} (TypeVersion {}, schema {:016x})", DescribeMaterialId(Id),
			material->Name, view.Header.TypeVersion, view.Header.SchemaHash));
	}
	const uint64 mask = ReadCookedLe(view.Payload, 0u, 8u);
	if ((mask & ~graphics::MaterialAllLeavesMask) != 0u)
	{
		return fail(FString::Format(
			"the output of {} has a present mask with bits past the {} leaves ({:016x})", DescribeMaterialId(Id),
			graphics::MaterialLeafCount, mask));
	}
	// Its imports as authored, a zero GUID (the base itself) given the base's GUID: in another file's tree it names the base.
	std::vector<SAssetId> imports(view.ImportCount);
	for (uint32 i = 0u; i < view.ImportCount; ++i)
	{
		const SCookedImport import = view.GetImport(i);
		imports[i] = SAssetId { import.Guid.IsValid() ? import.Guid : Id.Guid, import.SubId };
	}
	const std::span<const uint8> stream = view.Payload.subspan(8u);
	reflect::CDataTree full;
	const uint32 read = reflect::ReadCookedTree(material->Id, stream, imports, full, reflect::cooked::EVariant::Cook);
	if (read != stream.size() || !full.GetRoot().IsMap())
	{
		return fail(FString::Format("the payload of {} does not read as {}", DescribeMaterialId(Id), material->Name));
	}
	reflect::CDataTreeBuilder builder;
	CopyDecidedLeaves(full.GetRoot(), mask, builder);
	SDiagnostic error;
	if (!builder.Finish(Out.Tree, &error))
	{
		return fail(FString::Format("its decided leaves could not be kept: {}", error.Message));
	}
	Out.Mask = mask;
	return true;
}
}
