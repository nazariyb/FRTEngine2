#include "Graphics/Render/MaterialUseRecorder.h"

#if FRT_WITH_DEV_TOOLS
#include <map>
#include <optional>
#include <span>
#include <utility>

#include "EnginePaths.h"
#include "Hash/StableHash.h"
#include "Log/Log.h"
#include "Platform/FileSystem.h"


namespace frt::graphics
{
namespace
{
// The mount path of an absolute path, or its absolute generic spelling outside every mount.
FString ToRecordedPath (const std::filesystem::path& Path)
{
	if (std::optional<FString> mount = paths::ToMountPath(Path))
	{
		return std::move(*mount);
	}
	return FString::FromPath(Path.lexically_normal(), EPathStyle::Generic);
}

struct SLineLess
{
	[[nodiscard]] bool operator() (const FString& A, const FString& B) const noexcept
	{
		return A.View() < B.View();
	}
};
}


struct CMaterialUseRecorder::SImpl
{
	// Each distinct use by its text (the header, the same for each, and its line), which sorts the file.
	std::map<FString, SMaterialUse, SLineLess> Uses;
};

CMaterialUseRecorder::CMaterialUseRecorder ()
	: Impl(std::make_unique<SImpl>())
{}

CMaterialUseRecorder::~CMaterialUseRecorder () = default;

void CMaterialUseRecorder::Record (const assets::SGuid& Guid, const std::filesystem::path& MaterialPath, const SMaterialFields& Default)
{
	// Every call is standalone from M9a (decision 40): models no longer ask the façade, so nothing records a model caller;
	// ReadMaterialUses still reads the frozen recordings' model lines.
	SMaterialUse use;
	use.Guid = Guid;
	use.MaterialPath = ToRecordedPath(MaterialPath);
	use.Default = FormatMaterialDefault(Default);
	if (use.Default.IsEmpty())
	{
		// No line the reader would take: say so, record the rest.
		log::Error(log::Assets, "material uses: the use of {} is not recorded: a texture string of its default is not valid UTF-8",
			use.MaterialPath);
		return;
	}
	use.DefaultHash = hash::Xxh3_64(use.Default.View());
	FString line = FormatMaterialUses(std::span(&use, 1u));
	Impl->Uses.try_emplace(std::move(line), std::move(use));
}

std::vector<SMaterialUse> CMaterialUseRecorder::GetUses () const
{
	std::vector<SMaterialUse> uses;
	uses.reserve(Impl->Uses.size());
	for (const auto& entry : Impl->Uses)
	{
		uses.push_back(entry.second);
	}
	return uses;
}

uint32 CMaterialUseRecorder::GetUseCount () const noexcept
{
	return static_cast<uint32>(Impl->Uses.size());
}

FString CMaterialUseRecorder::ToText () const
{
	return FormatMaterialUses(GetUses());
}

bool CMaterialUseRecorder::Write (const std::filesystem::path& File, FString* OutError) const
{
	return platform::WriteFileAtomic(File, ToText().View(), false, OutError);
}
}
#endif
