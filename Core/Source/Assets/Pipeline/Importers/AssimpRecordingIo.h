#pragma once

#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/String.h"


// Assimp's I/O interface; Assimp's headers stay inside Core's .cpp files (AssimpRecordingIo.cpp includes them).
namespace Assimp
{
class IOSystem;
}


/**
 * The one Assimp I/O system (AssetManager-Design §7.3, §14.3; M9a decisions 15, 18; piece K9b): every file Assimp opens while
 * it imports a glTF goes through it, and it reads nothing itself - an IGltfFileSource does. The root (the .gltf or .glb
 * ImportGltfScene was given) comes from the source's ReadRoot; any other name Assimp opens (a .bin buffer, beside the root
 * or under it: the root's folder followed by the URI) from the source's Read, first by the name as written, else by its
 * URI escapes decoded (text::DecodeUriEscapes, of the part after the root's folder when the name starts with it: "Brick%20
 * Wall.bin" opens "Brick Wall.bin" when only that exists) - the two-form rule, held here alone. A name the source answers
 * is read once and served from memory to every later open and Exists of it; one it does not answer stays absent.
 *
 * Its sources: the Model.Gltf importer's Translate step reads through IBuildContext (the root as ReadSource, every other
 * name as ReadInputFile by mount path, each one a recorded input, an absent file a recorded absent input), and the runtime's
 * import until R9b and the model kernel's golden test read through platform:: file calls. So one import function
 * (ImportGltfScene) and one I/O system serve the build and the runtime.
 *
 * Dev pipeline and the pre-switch runtime import (never a Release runtime path after R9b): a builder source of the
 * Translate:Model.Gltf row (Assets/BuilderVersions.inl, decision 48), scanned by name by Tools/Lint/CheckPipeline.py - no
 * file access, std::filesystem, global state or unordered iteration of its own. One instance per import, on the thread that
 * imports.
 */
namespace frt::assets
{
/**
 * A glTF's files, as one import reads them (see above). Implementations decide what a name means (a mount path, a file
 * path) and record what they read.
 */
class IGltfFileSource
{
public:
	// The root file's bytes, valid while the source lives; nullopt when it cannot be read.
	virtual std::optional<std::span<const uint8>> ReadRoot () = 0;
	// The file Name names (as Assimp opens it: the root's folder, then a URI as written or decoded): its bytes, or nullopt
	// when there is none (a source that records inputs records the absent one).
	virtual std::optional<std::vector<uint8>> Read (FStringView Name) = 0;

protected:
	~IGltfFileSource () = default;
};


/**
 * The I/O system of one import over Source (see above). RootName is the name ImportGltfScene passes Assimp's ReadFile (a
 * mount path for Translate, a file path for the runtime): its opens are the root's. Source must outlive this object, and
 * this object the import.
 */
class FRT_CORE_API CAssimpRecordingIo
{
public:
	CAssimpRecordingIo (IGltfFileSource& Source, FStringView RootName);
	~CAssimpRecordingIo ();
	CAssimpRecordingIo (const CAssimpRecordingIo&) = delete;
	CAssimpRecordingIo& operator= (const CAssimpRecordingIo&) = delete;

	// What ImportGltfScene hands Assimp (never owned by Assimp: the importer gives it back before it is destroyed).
	[[nodiscard]] Assimp::IOSystem& GetIoSystem () noexcept;
	// The name the root is opened by.
	[[nodiscard]] FStringView GetRootName () const noexcept;
	// The names other than the root that Assimp asked for and the source did not answer in either form, in the order asked
	// (each once): what an import that failed could not open.
	[[nodiscard]] std::span<const FString> GetAbsentNames () const noexcept;

private:
	struct SImpl;
	std::unique_ptr<SImpl> Impl;
};
}
