#include "MaterialLibrary.h"

#include <span>

#include "Material.h"
#include "MaterialLibraryAttach.h"

#include "Assets/FileWatcherService.h"
#include "Assets/Meta/LegacyMaterialReader.h"
#include "Containers/StringMap.h"
#include "Functional/MulticastDelegate.h"
#include "Graphics/Render/Serializers/MaterialSerialize.h"
#include "Graphics/Render/Serializers/MaterialSerializers.h"
#include "Memory/Memory.h"


namespace frt::graphics
{
// The library's state, behind one pointer so that CMaterialLibrary's layout is never module ABI (M7 decision 1). Until R7a
// it is the legacy library's: it reads each material through the one legacy read (Assets/Meta/LegacyMaterialReader.h) and
// keeps its create and upgrade writes around it; the attach is stored and ignored until G7 and R7a give it meaning.
struct CMaterialLibrary::SImpl
{
	struct SMaterialRecord
	{
		memory::TRefShared<SMaterial> Material;
		// The watcher reported its file changed (with another write time): ReloadModifiedMaterials reads it.
		bool bChanged = false;
	};

	SImpl ();
	// Ends its watcher subscriptions.
	~SImpl ();
	// Pinned: its watcher subscriptions call back into it.
	SImpl (const SImpl&) = delete;
	SImpl& operator= (const SImpl&) = delete;

	memory::TRefShared<SMaterial> LoadMaterialFromFile (
		const std::filesystem::path& MaterialPath,
		const SMaterial& DefaultMaterial,
		bool bCreateIfMissing);

	bool ReadMaterial (const std::filesystem::path& Path, SMaterial& Out) const;
	bool WriteMaterial (const std::filesystem::path& Path, const SMaterial& In) const;
	void UpdateDerivedState (SMaterial& Material) const;

	void SetFileWatcher (assets::CFileWatcherService* Watcher);
	// Subscribes MaterialPath's directory, unless it is already.
	void Watch (const std::filesystem::path& MaterialPath);
	void Unwatch ();
	void OnFilesChanged (std::span<const assets::SFileChange> Changes);

	static FString MakeKey (const std::filesystem::path& MaterialPath);

	assets::CSerializerRegistry<SMaterial> Serializers;
	TPathMap<SMaterialRecord> Materials;   // by MakeKey: the same file however it is spelled
	assets::CFileWatcherService* FileWatcher = nullptr;
	TPathMap<SDelegateHandle> WatchedDirectories;   // by MakeKey of the directory
	bool bAnyChanged = false;
	// Decision 48's attach as CEngineAccess::Attach last stored it ({} when detached).
	SMaterialLibraryAttach Attached;
};


CMaterialLibrary::CMaterialLibrary ()
	: Impl(std::make_unique<SImpl>())
{}

CMaterialLibrary::~CMaterialLibrary () = default;

memory::TRefShared<SMaterial> CMaterialLibrary::LoadOrCreateMaterial (
	const std::filesystem::path& MaterialPath,
	const SMaterial& DefaultMaterial)
{
	SImpl& s = *Impl;
	const FString key = SImpl::MakeKey(MaterialPath);
	auto it = s.Materials.find(key);
	if (it != s.Materials.end())
	{
		return it->second.Material;
	}

	SImpl::SMaterialRecord record;
	record.Material = s.LoadMaterialFromFile(MaterialPath, DefaultMaterial, true);
	s.Materials.emplace(key, record);
	s.Watch(MaterialPath);
	return record.Material;
}

void CMaterialLibrary::ForEachMaterial (TFunctionRef<void (const memory::TRefShared<SMaterial>&)> Visit) const
{
	for (const auto& entry : Impl->Materials)
	{
		if (entry.second.Material)
		{
			Visit(entry.second.Material);
		}
	}
}

assets::CSerializerRegistry<SMaterial>& CMaterialLibrary::GetSerializers ()
{
	return Impl->Serializers;
}

const assets::CSerializerRegistry<SMaterial>& CMaterialLibrary::GetSerializers () const
{
	return Impl->Serializers;
}

void CMaterialLibrary::SetFileWatcher (assets::CFileWatcherService* Watcher)
{
	Impl->SetFileWatcher(Watcher);
}

bool CMaterialLibrary::ReloadModifiedMaterials ()
{
	SImpl& s = *Impl;
	if (!s.bAnyChanged)
	{
		return false;
	}
	s.bAnyChanged = false;

	bool anyReloaded = false;
	for (auto& entry : s.Materials)
	{
		SImpl::SMaterialRecord& record = entry.second;
		if (!record.bChanged)
		{
			continue;
		}
		record.bChanged = false;

		// The write time is taken before the content: a write that lands while the file is read
		// leaves a newer time behind, and its own report reads it again.
		SMaterial& material = *record.Material;
		std::error_code ec;
		const std::filesystem::file_time_type newWriteTime = std::filesystem::last_write_time(material.SourcePath, ec);
		if (ec)
		{
			continue;
		}
		if (s.ReadMaterial(material.SourcePath, material))
		{
			material.LastWriteTime = newWriteTime;
			s.UpdateDerivedState(material);
			anyReloaded = true;
		}
	}

	return anyReloaded;
}

void CMaterialLibrary::CEngineAccess::Attach (const SMaterialLibraryAttach& In)
{
	Library.Impl->Attached = In;
}


CMaterialLibrary::SImpl::SImpl ()
{
	// Default per-project setup. Override by calling GetSerializers() after construction.
	// Order matters for read dispatch: YAML (v2) is tried first, legacy text (v1) is the fallback.
	Serializers.Register(std::make_unique<CMaterialYamlSerializer>());
	Serializers.Register(std::make_unique<CMaterialLegacyTextSerializer>());
	Serializers.SetDefaultWriteFormat(assets::EAssetFormat::Yaml);
}

CMaterialLibrary::SImpl::~SImpl ()
{
	Unwatch();
}

void CMaterialLibrary::SImpl::SetFileWatcher (assets::CFileWatcherService* Watcher)
{
	if (Watcher == FileWatcher)
	{
		return;
	}
	Unwatch();
	FileWatcher = Watcher;
	for (const auto& entry : Materials)
	{
		if (entry.second.Material && !entry.second.Material->SourcePath.empty())
		{
			Watch(entry.second.Material->SourcePath);
		}
	}
}

void CMaterialLibrary::SImpl::Watch (const std::filesystem::path& MaterialPath)
{
	if (!FileWatcher)
	{
		return;
	}
	const std::filesystem::path directory = MaterialPath.parent_path();
	const FString key = MakeKey(directory);
	if (WatchedDirectories.contains(key))
	{
		return;
	}
	// No extension filter: a material may be read from a file of any name (the serializers choose by
	// content), and OnFilesChanged matches each change against the files loaded anyway.
	const SDelegateHandle handle = FileWatcher->Subscribe(directory, {},
		[this] (std::span<const assets::SFileChange> Changes) { OnFilesChanged(Changes); });
	WatchedDirectories.try_emplace(key, handle);
}

void CMaterialLibrary::SImpl::Unwatch ()
{
	if (FileWatcher)
	{
		for (const auto& entry : WatchedDirectories)
		{
			FileWatcher->Unsubscribe(entry.second);
		}
	}
	WatchedDirectories.clear();
	FileWatcher = nullptr;
}

void CMaterialLibrary::SImpl::OnFilesChanged (std::span<const assets::SFileChange> Changes)
{
	// Level-triggered: a change only says where to look. A material is read again when its file's
	// write time differs from the one it was read with, so the library's own writes (create, upgrade)
	// and repeated reports of one edit read nothing twice.
	const assets::CAffectedFiles affected(Changes);
	if (affected.IsEmpty())
	{
		return;
	}
	for (auto& entry : Materials)
	{
		SMaterialRecord& record = entry.second;
		if (record.bChanged || !record.Material || record.Material->SourcePath.empty())
		{
			continue;
		}
		const std::filesystem::path& path = record.Material->SourcePath;
		if (!affected.Contains(path))
		{
			continue;
		}
		std::error_code ec;
		const std::filesystem::file_time_type writeTime = std::filesystem::last_write_time(path, ec);
		if (!ec && writeTime != record.Material->LastWriteTime)
		{
			record.bChanged = true;
			bAnyChanged = true;
		}
	}
}

memory::TRefShared<SMaterial> CMaterialLibrary::SImpl::LoadMaterialFromFile (
	const std::filesystem::path& MaterialPath,
	const SMaterial& DefaultMaterial,
	bool bCreateIfMissing)
{
	// The read, the name and the derived state: the one legacy read, which the field golden is written from (G7).
	SMaterial material;
	FString error;
	(void)assets::ReadLegacyMaterialFile(MaterialPath, DefaultMaterial, material, error);

	// The legacy writes around it, until R7a deletes them, writing what they always wrote: the caller's default with the
	// file's keys over it, before the name and the derived state.
	std::error_code ec;
	const bool exists = std::filesystem::exists(MaterialPath, ec);
	if (!ec && exists)
	{
		// A file in a format other than the default write format (legacy v1) is upgraded by saving it again in that one.
		const assets::ISerializer<SMaterial>* reader = Serializers.PickReader(MaterialPath);
		if (reader && reader->GetFormat() != Serializers.GetDefaultWriteFormat())
		{
			SMaterial read = DefaultMaterial;
			read.SourcePath = MaterialPath;
			(void)reader->Read(MaterialPath, read);
			WriteMaterial(MaterialPath, read);
		}
	}
	else if (bCreateIfMissing)
	{
		WriteMaterial(MaterialPath, DefaultMaterial);
	}

	// After the writes: the library's own writes leave this time behind, so the watcher never reads them back.
	material.LastWriteTime = std::filesystem::last_write_time(MaterialPath, ec);
	return memory::NewShared<SMaterial>(std::move(material));
}

bool CMaterialLibrary::SImpl::ReadMaterial (const std::filesystem::path& Path, SMaterial& Out) const
{
	const assets::ISerializer<SMaterial>* reader = Serializers.PickReader(Path);
	if (!reader)
	{
		return false;
	}
	return reader->Read(Path, Out);
}

bool CMaterialLibrary::SImpl::WriteMaterial (const std::filesystem::path& Path, const SMaterial& In) const
{
	const assets::ISerializer<SMaterial>* writer = Serializers.PickWriter();
	if (!writer)
	{
		return false;
	}
	return writer->Write(Path, In);
}

void CMaterialLibrary::SImpl::UpdateDerivedState (SMaterial& Material) const
{
	const bool bWantsBaseColorTexture = !Material.BaseColorTexturePath.IsEmpty();
	Material.Flags << (EMaterialFlags::UseBaseColorTexture + bWantsBaseColorTexture);
	// Raster preview blends what the path tracer treats stochastically.
	Material.bAlphaBlend = Material.bAlphaBlend || Material.AlphaMode == EAlphaMode::Blend;
	++Material.Version;
}

FString CMaterialLibrary::SImpl::MakeKey (const std::filesystem::path& MaterialPath)
{
	// A TPathMap key: case-insensitive as NTFS is, so "Brick.frtmat.yml" and "brick.frtmat.yml"
	// share one material.
	return FString::FromPath(MaterialPath.lexically_normal(), EPathStyle::Generic);
}
}


namespace frt::graphics
{
std::filesystem::path SMaterial::ResolveTexturePath (FStringView RelativePath) const
{
	if (RelativePath.IsEmpty())
	{
		return {};
	}
	std::filesystem::path path = RelativePath.ToPath();
	if (path.is_relative() && !SourcePath.empty())
	{
		path = SourcePath.parent_path() / path;
	}
	return path.lexically_normal();
}

bool SMaterial::IsEmissive () const
{
	return EmissiveIntensity > 0.0f && (Emissive.R > 0.0f || Emissive.G > 0.0f || Emissive.B > 0.0f);
}
}
