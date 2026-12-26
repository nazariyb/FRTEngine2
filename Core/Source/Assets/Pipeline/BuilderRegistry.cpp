#include "Assets/Pipeline/BuilderRegistry.h"

#include <array>
#include <mutex>
#include <vector>

#include "BuildConfig.h"
#include "Assets/BuilderGuard.h"
#include "Assets/DerivedDataCache.h"
#include "Assets/Pipeline/Builders/AssetBuilder.h"
#include "Assets/Pipeline/Builders/DataAssetBuilder.h"
#include "Assets/Pipeline/Builders/DataTableBuilder.h"
#include "Assets/Pipeline/Builders/MaterialBuilder.h"
#include "Assets/Pipeline/Builders/MeshBuilder.h"
#include "Assets/Pipeline/Builders/ModelBuilder.h"
#include "Assets/Pipeline/Builders/RawBuilder.h"
#include "Assets/Pipeline/Builders/TextureBuilder.h"
#include "Log/Log.h"
#include "Reflect/TypeRegistry.h"


namespace frt::assets
{
struct CBuilderRegistry::SImpl
{
	mutable std::mutex Mutex;
	std::array<SRegisteredBuilder, Capacity> Entries;
	uint32 Count = 0u;
	uint64 Revision = 1u;

	[[nodiscard]] int32 IndexOfLocked (FStringView Name) const noexcept
	{
		for (uint32 i = 0u; i < Count; ++i)
		{
			if (FStringView(Entries[i].Builder->GetInfo().Name) == Name)
			{
				return static_cast<int32>(i);
			}
		}
		return -1;
	}

	[[nodiscard]] int32 IndexOfLocked (const IAssetBuilder& Builder) const noexcept
	{
		for (uint32 i = 0u; i < Count; ++i)
		{
			if (Entries[i].Builder == &Builder)
			{
				return static_cast<int32>(i);
			}
		}
		return -1;
	}

	// Removes entry Index, keeping the order of the others.
	void RemoveLocked (uint32 Index)
	{
		for (uint32 i = Index; i + 1u < Count; ++i)
		{
			Entries[i] = std::move(Entries[i + 1u]);
		}
		--Count;
		Entries[Count] = SRegisteredBuilder {};
		++Revision;
	}
};


namespace
{
// Why Info cannot key a build step; empty when it can.
FString CheckInfo (const SAssetBuilderInfo& Info)
{
	if (FStringView(Info.Name).IsEmpty())
	{
		return FString("it has no name");
	}
	if (!CDerivedDataCache::IsValidBucket(Info.Bucket))
	{
		return FString::Format("its bucket '{}' is no valid DDC bucket name", Info.Bucket);
	}
	if (!Info.Version.IsValid())
	{
		return FString("its version GUID is all zero");
	}
	if (static_cast<uint8>(Info.Facet) > static_cast<uint8>(ETargetFacet::Platform))
	{
		return FString::Format("its facet {} is unknown", static_cast<uint32>(Info.Facet));
	}
	return FString();
}

bool RegisterGameBuilder (void* Context, const IAssetBuilder* Builder)
{
	const reflect::SRegisterContext& context = *static_cast<const reflect::SRegisterContext*>(Context);
	if (Builder == nullptr)
	{
		log::Warning(log::Assets, "{}: a null game builder was offered and refused", context.ModuleName);
		return false;
	}
	return CBuilderRegistry::Get().RegisterModule(*Builder, context);
}
}


CBuilderRegistry& CBuilderRegistry::Get ()
{
	static CBuilderRegistry registry;
	static const bool bCore = [] ()
	{
#if FRT_WITH_DEV_TOOLS
		const bool bRaw = registry.RegisterCore(GetRawBuilder());
		const bool bDataAsset = registry.RegisterCore(GetDataAssetBuilder());
		const bool bDataTable = registry.RegisterCore(GetDataTableBuilder());
		const bool bMaterial = registry.RegisterCore(GetMaterialBuilder());   // M7 piece B7
		const bool bTexture = registry.RegisterCore(GetTextureBuilder());     // M8 piece K8b
		const bool bMesh = registry.RegisterCore(GetMeshBuilder());           // M9a piece K9b
		const bool bModel = registry.RegisterCore(GetModelBuilder());         // M9a piece K9b
		frt_assert(bRaw && bDataAsset && bDataTable && bMaterial && bTexture && bMesh && bModel);
		(void)bRaw;
		(void)bDataAsset;
		(void)bDataTable;
		(void)bMaterial;
		(void)bTexture;
		(void)bMesh;
		(void)bModel;
#endif
		return true;
	}();
	(void)bCore;
	return registry;
}

CBuilderRegistry::CBuilderRegistry ()
	: Impl(std::make_unique<SImpl>())
{}

CBuilderRegistry::~CBuilderRegistry () = default;

bool CBuilderRegistry::RegisterCore (const IAssetBuilder& Builder)
{
	const SAssetBuilderInfo& info = Builder.GetInfo();
	if (const FString why = CheckInfo(info); !why.IsEmpty())
	{
		log::Error(log::Assets, "Core builder '{}' refused: {}", info.Name, why);
		return false;
	}
	const SBuilderInfo* const row = FindBuilder(info.Name);
	if (row == nullptr)
	{
		log::Error(
			log::Assets, "Core builder '{}' refused: Assets/BuilderVersions.inl has no row for it (decision 15)",
			info.Name);
		return false;
	}
	if (row->Version != info.Version)
	{
		log::Error(
			log::Assets, "Core builder '{}' refused: its version {} is not its BuilderVersions.inl row's {}", info.Name,
			info.Version.ToString(), row->Version.ToString());
		return false;
	}

	const std::lock_guard lock(Impl->Mutex);
	if (Impl->IndexOfLocked(Builder) >= 0)
	{
		return true;
	}
	if (Impl->IndexOfLocked(FStringView(info.Name)) >= 0)
	{
		log::Error(log::Assets, "Core builder '{}' refused: the name is registered already", info.Name);
		return false;
	}
	if (Impl->Count == Capacity)
	{
		log::Error(
			log::Assets, "Core builder '{}' refused: the builder registry holds {} builders at most", info.Name,
			Capacity);
		return false;
	}
	SRegisteredBuilder& entry = Impl->Entries[Impl->Count++];
	entry = SRegisteredBuilder {};
	entry.Builder = &Builder;
	entry.Origin = EBuilderOrigin::Core;
	++Impl->Revision;
	return true;
}

bool CBuilderRegistry::RegisterModule (const IAssetBuilder& Builder, const reflect::SRegisterContext& Context)
{
	const SAssetBuilderInfo& info = Builder.GetInfo();
	if (const FString why = CheckInfo(info); !why.IsEmpty())
	{
		log::Warning(log::Assets, "{}: game builder '{}' refused: {}", Context.ModuleName, info.Name, why);
		return false;
	}

	const std::lock_guard lock(Impl->Mutex);
	if (const int32 existing = Impl->IndexOfLocked(FStringView(info.Name)); existing >= 0)
	{
		const SRegisteredBuilder& other = Impl->Entries[static_cast<uint32>(existing)];
		if (other.Origin == EBuilderOrigin::Module && other.ModuleName == Context.ModuleName)
		{
			// The same module loaded again without a release reaching this registry (a host without the core release
			// listener): the old object is gone with its image, so the new one replaces it.
			Impl->RemoveLocked(static_cast<uint32>(existing));
		}
		else
		{
			log::Warning(
				log::Assets, "{}: game builder '{}' refused: the name is {}'s already", Context.ModuleName, info.Name,
				other.Origin == EBuilderOrigin::Core ? FStringView("Core") : other.ModuleName.View());
			return false;
		}
	}
	if (Impl->Count == Capacity)
	{
		log::Warning(
			log::Assets, "{}: game builder '{}' refused: the builder registry holds {} builders at most",
			Context.ModuleName, info.Name, Capacity);
		return false;
	}
	SRegisteredBuilder& entry = Impl->Entries[Impl->Count++];
	entry = SRegisteredBuilder {};
	entry.Builder = &Builder;
	entry.Origin = EBuilderOrigin::Module;
	entry.Image = Context.Image;
	entry.CodeStamp = Context.CodeStamp;
	entry.ModuleName = Context.ModuleName;
	++Impl->Revision;
	return true;
}

bool CBuilderRegistry::Unregister (const IAssetBuilder& Builder)
{
	const std::lock_guard lock(Impl->Mutex);
	const int32 index = Impl->IndexOfLocked(Builder);
	if (index < 0)
	{
		return false;
	}
	Impl->RemoveLocked(static_cast<uint32>(index));
	return true;
}

void CBuilderRegistry::ReleaseModule (const platform::SModuleImage& Image)
{
	if (Image.Begin == Image.End)
	{
		return;   // a barrier that unloads no code (GameModule.h)
	}
	const std::lock_guard lock(Impl->Mutex);
	for (uint32 i = Impl->Count; i-- > 0u;)
	{
		const SRegisteredBuilder& entry = Impl->Entries[i];
		const bool bSameImage = entry.Image.Begin == Image.Begin && entry.Image.End == Image.End;
		if (entry.Origin == EBuilderOrigin::Module && (bSameImage || Image.Contains(entry.Builder)))
		{
			Impl->RemoveLocked(i);
		}
	}
}

std::optional<SRegisteredBuilder> CBuilderRegistry::Find (FStringView Name) const
{
	const std::lock_guard lock(Impl->Mutex);
	const int32 index = Impl->IndexOfLocked(Name);
	if (index < 0)
	{
		return std::nullopt;
	}
	return Impl->Entries[static_cast<uint32>(index)];
}

void CBuilderRegistry::ForEach (TFunctionRef<void(const SRegisteredBuilder&)> Visit) const
{
	std::vector<SRegisteredBuilder> entries;
	{
		const std::lock_guard lock(Impl->Mutex);
		entries.assign(Impl->Entries.begin(), Impl->Entries.begin() + Impl->Count);
	}
	for (const SRegisteredBuilder& entry : entries)
	{
		Visit(entry);
	}
}

uint32 CBuilderRegistry::GetCount () const
{
	const std::lock_guard lock(Impl->Mutex);
	return Impl->Count;
}

uint64 CBuilderRegistry::GetRevision () const
{
	const std::lock_guard lock(Impl->Mutex);
	return Impl->Revision;
}

SBuilderRegistrar MakeBuilderRegistrar (const reflect::SRegisterContext& Context)
{
	return SBuilderRegistrar { const_cast<reflect::SRegisterContext*>(&Context), &RegisterGameBuilder };
}
}
