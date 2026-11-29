#include "Assets/Meta/LegacyMaterialReader.h"

#include "Assets/Serializer.h"
#include "Graphics/Render/Material.h"
#include "Graphics/Render/Serializers/MaterialSerializers.h"


namespace frt::assets
{
bool ReadLegacyMaterialFile (const std::filesystem::path& File, const graphics::SMaterial& Default, graphics::SMaterial& Out,
	FString& Error)
{
	Error.Clear();
	Out = Default;
	Out.SourcePath = File;

	// The legacy library's registry, in its order: YAML (v2, v3) first, the v1 key:value text as the fallback.
	const graphics::CMaterialYamlSerializer yaml;
	const graphics::CMaterialLegacyTextSerializer legacy;
	const ISerializer<graphics::SMaterial>* reader = nullptr;
	if (yaml.CanRead(File))
	{
		reader = &yaml;
	}
	else if (legacy.CanRead(File))
	{
		reader = &legacy;
	}

	bool bRead = false;
	if (reader == nullptr)
	{
		Error = FString::Format("{}: no legacy material reader takes it (missing, unreadable, or not version 1, 2 or 3)",
			FString::FromPath(File, EPathStyle::Generic));
	}
	else if (!reader->Read(File, Out))
	{
		Error = FString::Format("{}: the {} reader refused it", FString::FromPath(File, EPathStyle::Generic),
			reader == &yaml ? "YAML" : "version 1");
	}
	else
	{
		bRead = true;
	}

	if (Out.Name.IsEmpty())
	{
		Out.Name = FString::FromPath(File.stem());
	}
	const bool bWantsBaseColorTexture = !Out.BaseColorTexturePath.IsEmpty();
	Out.Flags << (graphics::EMaterialFlags::UseBaseColorTexture + bWantsBaseColorTexture);
	// Raster preview blends what the path tracer treats stochastically.
	Out.bAlphaBlend = Out.bAlphaBlend || Out.AlphaMode == graphics::EAlphaMode::Blend;
	++Out.Version;
	return bRead;
}
}
