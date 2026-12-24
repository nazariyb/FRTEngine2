#pragma once

#include <filesystem>
#include <memory>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Containers/String.h"
#include "Graphics/Render/MaterialUseReader.h"


/**
 * The writer of the material-use recordings (MaterialUseReader.h has the format and its reader): a material library that is
 * attached with a RecordFile records each of its calls here. Every call is standalone: models do not ask the library.
 */
namespace frt::graphics
{
#if FRT_WITH_DEV_TOOLS
/**
 * The library's recorder (decision 9): every call of an attached library with a RecordFile is recorded, and the distinct
 * uses - equal lines - are kept once in a set sorted by the line's bytes, which Write puts into the file. Main thread.
 */
class FRT_CORE_API CMaterialUseRecorder
{
public:
	CMaterialUseRecorder ();
	~CMaterialUseRecorder ();
	CMaterialUseRecorder (const CMaterialUseRecorder&) = delete;
	CMaterialUseRecorder& operator= (const CMaterialUseRecorder&) = delete;

	// One call, standalone: the GUID its path resolved to (invalid: none), the requested path (absolute; written as its
	// mount path through paths::ToMountPath) and the default the caller passed, as the façade made it into the record
	// (ToMaterialFields over the attached catalog).
	void Record (const assets::SGuid& Guid, const std::filesystem::path& MaterialPath, const SMaterialFields& Default);

	// The distinct uses recorded, in the file's order.
	[[nodiscard]] std::vector<SMaterialUse> GetUses () const;
	[[nodiscard]] uint32 GetUseCount () const noexcept;
	// FormatMaterialUses of GetUses.
	[[nodiscard]] FString ToText () const;
	// ToText into File, LF, through platform::WriteFileAtomic, which creates no directory: the recording is written to
	// exactly the file its switch names. False, with the reason in *OutError, when the file cannot be written.
	bool Write (const std::filesystem::path& File, FString* OutError = nullptr) const;

	struct SImpl;

private:
	std::unique_ptr<SImpl> Impl;
};
#endif
}
