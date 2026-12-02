#pragma once

#include <filesystem>
#include <memory>
#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Assets/AssetId.h"
#include "Containers/String.h"
#include "Graphics/Render/MaterialFields.h"


/**
 * Who asks the material library for a material, and the material-use recorder (AssetManager-Design §14 intro, §14.1,
 * §14.3; M7 decisions 9, 36, 48; piece G7). Behaviour is observed before it is migrated: the templates' scripted runs
 * record every distinct use of a material on the legacy library, and both M7 migrations, the field-equal check and M9a's
 * `model-materials` act on those recordings (the committed goldens Core-Test/Assets/Golden/MaterialUses-{Blank,Demo}.txt),
 * never on file names alone. A recorded default is the migrations' record, SMaterialFields (MaterialFields.h; M9a decision
 * 61): the format reads and writes it, and a payload's default reaches it through ToMaterialFields alone. Across the v10
 * bump a default's text and hash stay v9's wherever ToMaterialFields still gives v9's strings: a default with no texture
 * (SMaterial{}'s, every standalone line of both goldens) keeps them, a texture id's mount path is not the string a v9
 * caller passed (ToMaterialFields says which and why).
 *
 * Core-internal: no game-facing header includes this file, and nothing here is module ABI.
 */
namespace frt::graphics
{
/**
 * Marks the material library's calls made for a model (decision 9): SRenderModel::LoadFromFile opens one around each
 * LoadOrCreateMaterial, naming its model file and the Assimp material index; a call under no scope is "standalone" (game
 * code). Scopes nest and the innermost wins. Per thread (the library is main thread only, so in practice the main
 * thread's). Compiled into every configuration: the recorder reads it in dev builds, and from R7 the façade's
 * missing-material rule (decision 8: a model caller gets an Info line, a standalone one LOAD001) reads it in Release too.
 */
class FRT_CORE_API SMaterialCallerScope
{
public:
	SMaterialCallerScope (const std::filesystem::path& InModelPath, uint32 InAssimpIndex);
	~SMaterialCallerScope ();
	SMaterialCallerScope (const SMaterialCallerScope&) = delete;
	SMaterialCallerScope& operator= (const SMaterialCallerScope&) = delete;

	// The innermost scope open on the calling thread, or null: the call is standalone.
	[[nodiscard]] static const SMaterialCallerScope* GetCurrent () noexcept;

	// The model file as the loader was given it (absolute).
	[[nodiscard]] const std::filesystem::path& GetModelPath () const noexcept { return ModelPath; }
	[[nodiscard]] uint32 GetAssimpIndex () const noexcept { return AssimpIndex; }

private:
	std::filesystem::path ModelPath;
	uint32 AssimpIndex = 0u;
	const SMaterialCallerScope* Outer = nullptr;
};


#if FRT_WITH_DEV_TOOLS
/**
 * The material-use recording, format v1 (decision 9; dev builds only). UTF-8, LF, the header line, then one line per
 * distinct use, sorted by the line's bytes:
 *
 *   # FRT material uses v1
 *   <material GUID, 32 hex, or -> <requested mount path> <standalone | model:<model mount path>#<Assimp index>>
 *       <default hash, 16 hex> <default>
 *
 * (one line, fields separated by one space). The GUID is the one the requested path resolves to through the attached asset
 * manager (`-`: it resolves to nothing). A path is written plain, or double-quoted when it is empty or holds a space, a
 * `"`, a `\` or a control character (escapes `\"`, `\\` and `\xHH`); a path outside every mount is written as its
 * absolute generic path. `<default>` is the caller's default as a canonical flow map of the 18 authored fields - the
 * canonical emitter's one line, keys in the material document's order (Graphics/Render/MaterialData.h), colours as
 * `[ r, g, b, a ]`, floats the shortest round trip, texture strings exactly as passed (relative to the material's
 * directory, as ImportMaterial and the texture override make them) - and the hash is XXH3-64 of that text. The full
 * default is recorded, not only its hash, because §14.3 step 2 recomputes old(N) from the default each call site passed.
 */
struct SMaterialUse
{
	assets::SGuid Guid;          // not IsValid: `-`, the requested path resolved to nothing
	FString MaterialPath;        // the requested path, as a mount path
	FString ModelPath;           // the model's mount path; empty for a standalone call
	uint32 AssimpIndex = 0u;     // a model call's Assimp material index
	uint64 DefaultHash = 0u;     // hash::Xxh3_64(Default)
	FString Default;             // FormatMaterialDefault of the caller's default

	[[nodiscard]] bool IsStandalone () const noexcept { return ModelPath.IsEmpty(); }
};

// The format's header line, without its LF.
inline constexpr FStringLiteral MaterialUsesHeader = "# FRT material uses v1";

// The caller's default as format v1 records it: the canonical flow map of its 18 authored fields (decision 36), one line,
// no LF. Every other member of Default (the name, Flags, the shader names, the raster fields) is left out. Empty when a
// texture string is not valid UTF-8, which no line can hold (Record then logs the use as not recorded).
[[nodiscard]] FRT_CORE_API FString FormatMaterialDefault (const SMaterialFields& Default);
// A payload's default as the recorder records it: FormatMaterialDefault(ToMaterialFields(Default)), so whatever only the
// payload holds (SourcePath, RuntimeIndex, Version, ...) is left out too.
[[nodiscard]] FRT_CORE_API FString FormatMaterialDefault (const SMaterial& Default);

// Uses as format v1 text: the header, then one line per use in the order given, each ending in LF. The recorder passes
// its sorted set; a reader's output written again is the text it read.
[[nodiscard]] FRT_CORE_API FString FormatMaterialUses (std::span<const SMaterialUse> Uses);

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

	// One call: the GUID its path resolved to (invalid: none), the requested path (absolute; written as its mount path
	// through paths::ToMountPath), the caller (null: standalone; a model's path written as its mount path the same way)
	// and the default the caller passed (recorded through ToMaterialFields).
	void Record (const assets::SGuid& Guid, const std::filesystem::path& MaterialPath, const SMaterialCallerScope* Caller,
		const SMaterial& Default);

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

/**
 * The one reader of format v1 (decision 9; exported for AssetTool): the field-equal check, both M7 migrations
 * (`--material-uses`) and M9a's `model-materials` read recordings through it. Text is a whole file; Out gets its uses in
 * file order. Strict: the header line exactly, then lines of exactly the five fields, each default the canonical text of
 * its own fields (FormatMaterialDefault of what it says) and its hash XXH3-64 of that text, the file's lines sorted and
 * distinct, LF only, the last line ending in LF. False, Out empty, with Error naming the first bad line by its number
 * ("line 3: ...").
 */
FRT_CORE_API bool ReadMaterialUses (FStringView Text, std::vector<SMaterialUse>& Out, FString& Error);

// The default a use recorded, as the record of what its caller passed: its 18 authored fields bit for bit, every other
// member SMaterialFields{}'s (SMaterial{}'s). Use must come from ReadMaterialUses or the recorder (asserted: its default
// parses).
[[nodiscard]] FRT_CORE_API SMaterialFields MakeRecordedDefault (const SMaterialUse& Use);
#endif
}
