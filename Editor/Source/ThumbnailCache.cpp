#include "ThumbnailCache.h"


// No asset has a picture yet.
namespace frt::editor
{
ImTextureID ThumbnailCache_T::Find (const assets::SAssetId& Asset)
{
	(void)Asset;
	return ImTextureID_Invalid;
}

void ThumbnailCache_T::Draw (const EditorContext_H& Context)
{
	(void)Context;
}

void ThumbnailCache_T::ShutDown () {}
}
