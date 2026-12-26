#pragma once

#include <span>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/String.h"
#include "Containers/StringMap.h"
#include "Assets/Archive.h"
#include "Reflect/DataTree.h"


namespace frt
{
struct SDiagnostic;
}


/**
 * The archive interfaces over a CDataTree (design §15 I18): CTreeReadArchive reads through HDataNode, CTreeWriteArchive
 * builds through CDataTreeBuilder. They are what the remaining hand-written engine serializers use; nothing in a game
 * image calls them (a reflected type's custom ops take HDataNode / CDataTreeBuilder directly, Archive.h says why), and
 * `.frt` documents are read and written by reflection, never through an archive.
 *
 * Text has the tree's rules: the typed reads are HDataNode's strict YAML 1.2 core reads (a quoted '1' is text, `yes` is
 * no boolean), every failure carries the value's line and column, and what CTreeWriteArchive builds is what the canonical
 * emitter writes (EmitCanonical) and ParseYaml reads back as the same values. Both are std containers and FString only,
 * so they work on a worker.
 *
 * Here too, because both archive backends need them: the base64 codec of blobs and the reader and writer of a
 * reference's §4.4 map.
 */
namespace frt::reflect
{
// RFC 4648 base64 with the standard alphabet and '=' padding, appended to Out ("foo" -> "Zm9v", "f" -> "Zg==").
FRT_CORE_API void AppendBase64 (FString& Out, std::span<const uint8> Bytes);
// The bytes of canonical base64 into Out (replaced): a length that is a multiple of 4, only the alphabet, '=' only as
// the padding of the last group, and the padding's unused bits zero, so every byte string has exactly one text. False
// (Out empty) for anything else, whitespace included.
[[nodiscard]] FRT_CORE_API bool DecodeBase64 (FStringView Text, std::vector<uint8>& Out);

/**
 * A reference's §4.4 value into Out: `null`, or a map with `$asset` (a GUID; `$asset: null` is the null reference too),
 * then `sub` (a "kind:name" label, or $ and 16 hex digits), or `row` with an optional `id` pin ($ and 16 hex digits),
 * and an optional `path` hint (a well-formed mount path). Other keys are ignored. A SubId that would be 0 is 1, as
 * everywhere (MakeSubId). A native id goes to Id.SubId alone (Out.Sub stays empty), so every spelling of one reference
 * reads as the same SArchiveRef. False when Node is invalid or malformed (a native id that is the hash of "row:" names
 * a row without a key, and is malformed too); OutError then has Severity Error, the offending node's Line and Column,
 * FieldPath the key below the reference ("sub", or empty) and the Message.
 */
[[nodiscard]] FRT_CORE_API bool ReadAssetRefNode (
	HDataNode Node,
	assets::SArchiveRef& Out,
	SDiagnostic* OutError = nullptr);

/**
 * Ref as one value of Builder, where a value is due: `null`, or the §4.4 flow map `{ $asset, sub | row + id?, path? }`
 * (`id` only when the row's id is not the hash of its key; `sub: $<16 lowercase hex>` for a SubId without a label).
 * Nothing is written, and OutError says why, when Ref is not one ReadAssetRefNode would give back: `sub` and `row` both,
 * a Sub that is no "kind:name" label or does not give Id.SubId, a row without a key or an id, a SubId without a label
 * that is the hash of "row:" (the row without a key), text that is not valid UTF-8, a `path` that is not a well-formed
 * mount path.
 */
[[nodiscard]] FRT_CORE_API bool WriteAssetRefNode (
	CDataTreeBuilder& Builder,
	const assets::SArchiveRef& Ref,
	FString* OutError = nullptr);


/**
 * Reads the map at Root (and below) through the archive interface. Root's tree must outlive the archive. Field paths
 * start at Root.
 */
class FRT_CORE_API CTreeReadArchive final : public assets::IReadArchive
{
public:
	explicit CTreeReadArchive (HDataNode Root);

	using IReadArchive::Read;
	virtual bool Read (FStringLiteral Name, bool& V) override;
	virtual bool Read (FStringLiteral Name, int32& V) override;
	virtual bool Read (FStringLiteral Name, uint32& V) override;
	virtual bool Read (FStringLiteral Name, int64& V) override;
	virtual bool Read (FStringLiteral Name, uint64& V) override;
	virtual bool Read (FStringLiteral Name, float& V) override;
	virtual bool Read (FStringLiteral Name, double& V) override;
	virtual bool Read (FStringLiteral Name, FString& V) override;
	virtual bool Has (FStringLiteral Name) const override;
	virtual bool BeginGroup (FStringLiteral Name) override;
	virtual void EndGroup () override;
	virtual bool BeginArray (FStringLiteral Name, uint32& OutCount) override;
	virtual void EndArray () override;
	virtual bool BeginMap (FStringLiteral Name, uint32& OutCount) override;
	virtual void EndMap () override;
	[[nodiscard]] virtual FStringView GetKey (uint32 Index) const override;
	virtual bool BeginItem (uint32 Index) override;
	virtual void EndItem () override;
	virtual bool ReadBlob (FStringLiteral Name, std::vector<uint8>& Out) override;
	virtual bool ReadSubtree (FStringLiteral Name, CDataTree& Out) override;
	virtual bool ReadAssetRef (FStringLiteral Name, assets::SArchiveRef& Out) override;

private:
	enum class EFrame : uint8
	{
		Root,
		Group,
		Array,
		Map,
		Item,
	};


	struct SFrame
	{
		HDataNode Node;
		EFrame Kind = EFrame::Root;
		bool bPushedPath = false;
	};


	virtual void LocateField (FStringView Name, uint32& OutLine, uint32& OutColumn) const override;

	// The current node for "", else that key of the current node when it is a map; invalid when absent.
	[[nodiscard]] HDataNode GetChild (FStringView Name) const noexcept;
	// The present, non-null value of Name; invalid (nothing reported) when absent or null.
	[[nodiscard]] HDataNode GetValue (FStringView Name) const noexcept;
	bool Enter (FStringLiteral Name, EFrame Kind, uint32& OutCount);
	void Leave (EFrame Kind);
	template <typename T, typename TConvert>
	bool ReadScalar (FStringLiteral Name, T& V, TConvert&& Convert);

	std::vector<SFrame> Frames;
};


/**
 * Builds a tree whose root is a map through the archive interface; Finish hands it over. A misuse of the interface (a
 * name where "" is due, a value without its Key, a wrong count, unbalanced Begin and End, text that is not UTF-8) is
 * reported with its field path and fails the tree: Finish returns false and gives nothing, so a half-written tree is
 * never used. Scalars are written as the canonical emitter wants them: numbers plain in their canonical text
 * (AppendCanonicalNumber, decimal integers), booleans plain, text quoted (the emitter drops quotes it does not need).
 */
class FRT_CORE_API CTreeWriteArchive final : public assets::IWriteArchive
{
public:
	CTreeWriteArchive ();

	/**
	 * Closes the root map and moves the tree into Out. False (Out empty, OutError filled with the first error's
	 * Message; the diagnostics hold every report) after a misuse, with a group still open, or when the builder refused
	 * something (a duplicate key). Once only: later writes are misuses.
	 */
	bool Finish (CDataTree& Out, SDiagnostic* OutError = nullptr);

	using IWriteArchive::Write;
	virtual void Write (FStringLiteral Name, bool V) override;
	virtual void Write (FStringLiteral Name, int32 V) override;
	virtual void Write (FStringLiteral Name, uint32 V) override;
	virtual void Write (FStringLiteral Name, int64 V) override;
	virtual void Write (FStringLiteral Name, uint64 V) override;
	virtual void Write (FStringLiteral Name, float V) override;
	virtual void Write (FStringLiteral Name, double V) override;
	virtual void Write (FStringLiteral Name, FStringView V) override;
	virtual void BeginGroup (FStringLiteral Name) override;
	virtual void BeginGroupFlow (FStringLiteral Name) override;
	virtual void EndGroup () override;
	virtual void BeginArray (FStringLiteral Name, uint32 Count) override;
	virtual void EndArray () override;
	virtual void BeginMap (FStringLiteral Name, uint32 Count) override;
	virtual void EndMap () override;
	virtual void Key (FStringView Key) override;
	virtual void WriteBlob (FStringLiteral Name, std::span<const uint8> Bytes) override;
	virtual void WriteSubtree (FStringLiteral Name, HDataNode Node) override;
	virtual void WriteAssetRef (FStringLiteral Name, const assets::SArchiveRef& Ref) override;

private:
	enum class EFrame : uint8
	{
		Root,
		Group,
		Array,
		Map,
	};


	struct SFrame
	{
		EFrame Kind = EFrame::Root;
		uint32 Expected = 0u;   // Array, Map: the declared count
		uint32 Written = 0u;    // Array, Map: items or entries begun
		bool bKeyPending = false;
		bool bPushedPath = false;
		FString PendingKey;   // Map: the last Key, the name of its value's field path
		FStringSet Keys;      // Root, Group, Map: the keys written, so a duplicate is refused at once
	};


	// Where Name's value goes: the field path segment of a value written now ("" when it would be a misuse).
	[[nodiscard]] FString GetSegment (FStringView Name) const;
	// Starts a value at Name: the Key of a named map entry, or the next item or keyed entry. False (reported, the tree
	// failed) on a misuse, a name written already included.
	bool BeginValue (FStringView Name);
	void Misuse (FStringView Name, FStringView Message);
	void WriteScalar (FStringLiteral Name, FStringView Text, EScalarStyle Style);
	void Open (FStringLiteral Name, EFrame Kind, uint32 Count, ECollectionStyle Style);
	void Close (EFrame Kind);

	CDataTreeBuilder Builder;
	std::vector<SFrame> Frames;
	bool bFinished = false;
};
}
