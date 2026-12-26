#include "Assets/MountPaths.h"

#include "Assets/Discovery/Mounts.h"
#include "Assets/Registry/RegistryTypes.h"


namespace frt::assets
{
namespace
{
// A string Windows does not read relative to a folder: a drive ("C:x.png", "C:/x.png"), a UNC or rooted path ("\\srv\x",
// "/x.png"). std::filesystem joins each of them differently from a plain relative string (operator/ keeps the folder's
// drive for "/x.png"), so only the runtime's own join (the mount table) gives what the runtime opens.
[[nodiscard]] bool IsRooted (FStringView Texture) noexcept
{
	return Texture[0] == '/' || Texture[0] == '\\' || (Texture.Len() >= 2u && Texture[1] == ':');
}

// The runtime's join (AnchorTexturePaths, then SMaterial::ResolveTexturePath): the requested file's absolute folder joined
// with the string, lexically normal, as the mount table names it.
[[nodiscard]] std::optional<FString> AnchorThroughMounts (
	FStringView RequestedMountPath,
	FStringView Texture,
	const CMountTable& Mounts)
{
	std::optional<std::filesystem::path> requested =
		IsWellFormedMountPath(RequestedMountPath) ? Mounts.FromMountPath(RequestedMountPath) : std::nullopt;
	if (!requested.has_value())
	{
		requested = RequestedMountPath.TryToPath();
		if (!requested.has_value() || !requested->is_absolute())
		{
			return std::nullopt;
		}
	}
	const std::optional<std::filesystem::path> texture = Texture.TryToPath();
	if (!texture.has_value())
	{
		return std::nullopt;
	}
	const std::filesystem::path anchored = texture->is_relative() ? requested->parent_path() / *texture : *texture;
	return Mounts.ToMountPath(anchored.lexically_normal());
}
}


std::optional<FString> AnchorTextureMountPath (
	FStringView RequestedMountPath,
	FStringView Texture,
	const CMountTable* Mounts)
{
	if (Texture.IsEmpty())
	{
		return std::nullopt;
	}
	if (!IsRooted(Texture) && IsWellFormedMountPath(RequestedMountPath))
	{
		const FStringView folder = GetMountPathParent(RequestedMountPath);
		if (std::optional<FString> anchored = ResolveMountPath(folder.IsEmpty() ? RequestedMountPath : folder, Texture))
		{
			return anchored;
		}
	}
	return Mounts != nullptr ? AnchorThroughMounts(RequestedMountPath, Texture, *Mounts) : std::nullopt;
}
}
