#pragma once

#include <cstddef>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

#include "Core.h"
#include "CoreTypes.h"
#include "Containers/String.h"
#include "Assets/AssetId.h"
#include "Diagnostics/Diagnostics.h"


namespace frt::reflect
{
class HDataNode;
class CDataTree;
}


namespace frt::assets
{
// Visitor archive interfaces. Each format (YAML, a CDataTree, ...) implements these.
// Asset code is written once via free `Serialize(Archive, T&)` overloads,
// and works against any backend.
//
// Keys are FStringLiteral: they are part of the file format, so they are literals in the code. Keys that are data (the
// entries of a map read with BeginMap) are read with GetKey and written with Key.
//
// What the archives are for since M5 (design §15 I18): the remaining hand-written engine serializers. Data documents
// (`.frt`) are read and written by reflection through CDataTree and CDataTreeEdit, never through an archive, and no
// game-image code calls one: a reflected type's custom ops go through HDataNode / CDataTreeBuilder (module ABI v8).
// These classes are therefore no module ABI, and their virtuals may change with the engine.
//
// The cursor. An archive is always at one node: the root map at the start, then whatever the innermost BeginGroup,
// BeginArray, BeginMap or BeginItem entered. A named call (Read("Albedo", ...), BeginGroup("Albedo")) is about that
// key of the current node, which must be a map. **The empty name "" is the current node itself**: an empty key is no
// key in FRT's YAML (ParseYaml refuses it), so the name is free to mean "here". That is how array items and map values
// are read and written without a second set of overloads:
//
//	uint32 count = 0;
//	if (Ar.BeginArray("Weights", count))                 // Weights: [ 1, 2, 3 ]
//	{
//		for (uint32 i = 0; i < count; ++i)
//		{
//			Ar.BeginItem(i);
//			Ar.Read("", weights[i]);                     // the item itself
//			Ar.EndItem();
//		}
//		Ar.EndArray();
//	}
//
//	Ar.BeginArray("Weights", 3);                         // writing: each "" value is the next item
//	for (int32 w : weights) { Ar.Write("", w); }
//	Ar.EndArray();
//
//	Ar.BeginMap("FireModes", 2);                         // a map whose keys are data
//	Ar.Key("Burst");  Ar.BeginGroup("");  Ar.Write("RoundsPerMinute", 900);  Ar.EndGroup();
//	Ar.Key("Single"); Ar.BeginGroup("");  Ar.Write("RoundsPerMinute", 300);  Ar.EndGroup();
//	Ar.EndMap();
//
// Diagnostics (CArchiveDiagnostics, below): the archive knows the field path of the node it is at, "FireModes.Burst",
// joined from group and map keys and array indices. A value that is present but cannot be read as asked (text where a
// number is due, 300 in an int8 field, a malformed reference) is reported with FieldPath "FireModes.Burst.RoundsPerMinute"
// and, where the backend knows it, the value's line and column; the read then returns false and leaves the value as it
// was. An absent or null value is not reported (it is the caller's default). A serializer reports its own findings
// through Report. Every diagnostic leaves Code, File and Subject to the caller, as ParseYaml does.


// A reference in its text form (design §4.4): one flow map, `{ $asset: <GUID>, sub: <label or $id>, path: <hint> }` for
// the main asset or a sub-asset, `{ $asset: <GUID>, row: <key>, id: <$pin>, path: <hint> }` for a table row, or `null`.
// Id is what it names (SubId: 0 for the main asset, MakeSubId of the label, the native id, the row's pin or
// MakeSubId("row:" + key)); Sub and Row keep the label or key as written, since an id alone cannot give them back. A
// sub-asset named by its native id has no Sub: Id.SubId alone gives its text back (`sub: $<16 lowercase hex>`), so each
// reference has one SArchiveRef and one text, whatever case or zero id the source spelled.
struct SArchiveRef
{
	SAssetId Id;    // Guid not valid: the null reference
	FString Sub;    // an importer label ("mesh:Body"); empty for the main asset, rows and a sub-asset by its native id
	FString Row;    // a row key ("Rifle556"); empty unless a row reference
	FString Path;   // the mount-path hint ("/Project/Data/Ammo.frt"); empty for none

	[[nodiscard]] bool IsNull () const noexcept { return !Id.IsValid(); }
	[[nodiscard]] bool IsRow () const noexcept { return !Row.IsEmpty(); }

	[[nodiscard]] static SArchiveRef MakeAsset (const SGuid& Guid, FStringView Path = {})
	{
		SArchiveRef ref;
		ref.Id.Guid = Guid;
		ref.Path = FString(Path);
		return ref;
	}

	// Label: "kind:name" (the SubId is MakeSubId of it).
	[[nodiscard]] static SArchiveRef MakeSub (const SGuid& Guid, FStringView Label, FStringView Path = {})
	{
		SArchiveRef ref = MakeAsset(Guid, Path);
		ref.Id.SubId = MakeSubId(Label);
		ref.Sub = FString(Label);
		return ref;
	}

	// A sub-asset by its native id, for one whose label leads to another: the id of a label stays with the part that had it.
	[[nodiscard]] static SArchiveRef MakeNative (const SAssetId& Id, FStringView Path = {})
	{
		SArchiveRef ref = MakeAsset(Id.Guid, Path);
		ref.Id.SubId = Id.SubId;
		return ref;
	}

	// A row by its key, or by its pin when the row's id is not the hash of its key (the row was renamed, §4.3). Key is not
	// empty (§4.3); a writer refuses a row reference without one.
	[[nodiscard]] static SArchiveRef MakeRow (
		const SGuid& Guid,
		FStringView Key,
		FStringView Path = {},
		uint64 PinnedId = 0u)
	{
		SArchiveRef ref = MakeAsset(Guid, Path);
		ref.Id.SubId = PinnedId != 0u ? PinnedId : MakeSubId(FString::Format("row:{}", Key));
		ref.Row = FString(Key);
		return ref;
	}

	[[nodiscard]] bool operator== (const SArchiveRef& Other) const = default;
};


/**
 * The field path an archive is at and what it reported, shared by both directions. Plain data (std::vector and
 * FString, never TLSF), so an archive over a CDataTree works on a worker.
 */
class CArchiveDiagnostics
{
public:
	// Group and map keys and array indices from the root to the current node, joined by '.': "FireModes.Burst",
	// "Rules.0"; empty at the root. A copy: the path changes with every Begin and End.
	[[nodiscard]] FString GetFieldPath () const { return CurrentPath; }

	// The field path of Name below the current node ("FireModes.Burst.RoundsPerMinute"); of the current node when Name
	// is empty.
	[[nodiscard]] FString MakeFieldPath (FStringView Name) const
	{
		if (Name.IsEmpty())
		{
			return CurrentPath;
		}
		if (CurrentPath.IsEmpty())
		{
			return FString(Name);
		}
		return FString::Format("{}.{}", CurrentPath, Name);
	}

	/**
	 * Appends a diagnostic about Name below the current node (empty: the node itself): FieldPath set, Line and Column
	 * of that value where the backend knows them (else of the nearest node it knows, else 0). Code, File and Subject are
	 * the caller's to fill.
	 */
	void Report (ESeverity Severity, FStringView Name, FStringView Message, uint32 Code = 0u)
	{
		SDiagnostic diagnostic;
		diagnostic.Severity = Severity;
		diagnostic.Code = Code;
		diagnostic.FieldPath = MakeFieldPath(Name);
		diagnostic.Message = FString(Message);
		LocateField(Name, diagnostic.Line, diagnostic.Column);
		Reported.push_back(std::move(diagnostic));
	}

	[[nodiscard]] std::span<const SDiagnostic> GetDiagnostics () const noexcept { return Reported; }

	[[nodiscard]] bool HasErrors () const noexcept
	{
		for (const SDiagnostic& diagnostic : Reported)
		{
			if (diagnostic.Severity == ESeverity::Error)
			{
				return true;
			}
		}
		return false;
	}

	[[nodiscard]] std::vector<SDiagnostic> TakeDiagnostics () noexcept { return std::exchange(Reported, {}); }

protected:
	CArchiveDiagnostics () = default;
	CArchiveDiagnostics (const CArchiveDiagnostics&) = default;
	CArchiveDiagnostics& operator= (const CArchiveDiagnostics&) = default;
	virtual ~CArchiveDiagnostics () = default;

	// Where Name below the current node (empty: the node itself) is in the source; 0 and 0 when unknown.
	virtual void LocateField (FStringView Name, uint32& OutLine, uint32& OutColumn) const
	{
		(void)Name;
		OutLine = 0u;
		OutColumn = 0u;
	}

	// A diagnostic the backend made itself (a typed read's error with its position): FieldPath becomes Name's, followed
	// by what the diagnostic's FieldPath held (a key below the value: "Icon" and "sub" give "Icon.sub").
	void AddDiagnostic (SDiagnostic Diagnostic, FStringView Name)
	{
		FString path = MakeFieldPath(Name);
		if (!Diagnostic.FieldPath.IsEmpty())
		{
			path =
				path.IsEmpty() ? std::move(Diagnostic.FieldPath) : FString::Format("{}.{}", path, Diagnostic.FieldPath);
		}
		Diagnostic.FieldPath = std::move(path);
		Reported.push_back(std::move(Diagnostic));
	}

	// Entering a key (or an index) below the current node, and leaving it.
	void PushFieldPath (FStringView Segment)
	{
		SegmentStarts.push_back(CurrentPath.Len());
		if (!CurrentPath.IsEmpty())
		{
			CurrentPath.AppendChar('.');
		}
		CurrentPath.Append(Segment);
	}

	void PushFieldPath (uint32 Index) { PushFieldPath(FString::Format("{}", Index)); }

	void PopFieldPath ()
	{
		if (!SegmentStarts.empty())
		{
			CurrentPath.LeftInline(SegmentStarts.back());
			SegmentStarts.pop_back();
		}
	}

	void ResetFieldPath ()
	{
		CurrentPath = FString();
		SegmentStarts.clear();
	}

private:
	FString CurrentPath;
	std::vector<uint32> SegmentStarts;
	std::vector<SDiagnostic> Reported;
};


class FRT_CORE_API IReadArchive : public CArchiveDiagnostics
{
public:
	virtual ~IReadArchive () = default;

	// A scalar of the current map by name, or the current node itself for "". False when it is absent or null (not
	// reported), or present but not of that type or outside its range (reported); V is then unchanged.
	virtual bool Read (FStringLiteral Name, bool& V) = 0;
	virtual bool Read (FStringLiteral Name, int32& V) = 0;
	virtual bool Read (FStringLiteral Name, uint32& V) = 0;
	virtual bool Read (FStringLiteral Name, int64& V) = 0;
	virtual bool Read (FStringLiteral Name, uint64& V) = 0;
	virtual bool Read (FStringLiteral Name, float& V) = 0;
	virtual bool Read (FStringLiteral Name, double& V) = 0;
	virtual bool Read (FStringLiteral Name, FString& V) = 0;

	// Present and not null.
	virtual bool Has (FStringLiteral Name) const = 0;

	// Group navigation. BeginGroup returns false if the named group is missing (or is no map, reported).
	// Caller must pair every successful BeginGroup with EndGroup.
	virtual bool BeginGroup (FStringLiteral Name) = 0;
	virtual void EndGroup () = 0;

	// A sequence: OutCount items, entered one at a time with BeginItem. False (OutCount 0) when it is missing, or is no
	// sequence (reported). Pair every successful BeginArray with EndArray.
	virtual bool BeginArray (FStringLiteral Name, uint32& OutCount) = 0;
	virtual void EndArray () = 0;

	// A map whose keys are data: OutCount entries in source order, their keys by GetKey, their values entered with
	// BeginItem. False (OutCount 0) when it is missing, or is no map (reported). Pair with EndMap.
	virtual bool BeginMap (FStringLiteral Name, uint32& OutCount) = 0;
	virtual void EndMap () = 0;
	// The key of entry Index of the innermost map BeginMap entered and EndMap has not left yet, inside its entries too
	// (valid until EndMap); empty when no map is open or Index is not below its count.
	[[nodiscard]] virtual FStringView GetKey (uint32 Index) const = 0;

	// Enters item Index of the array or entry Index of the map BeginArray / BeginMap entered (Index < its count):
	// "" then names it, and a named call one of its keys when it is a map. Its field path is its key, or its index in
	// decimal. Pair every successful BeginItem with EndItem.
	virtual bool BeginItem (uint32 Index) = 0;
	virtual void EndItem () = 0;

	// Bytes stored as one base64 scalar (RFC 4648, with padding). Out is replaced. False as for the scalar reads; text
	// that is not canonical base64 is reported.
	virtual bool ReadBlob (FStringLiteral Name, std::vector<uint8>& Out) = 0;

	// The value as a tree of its own (any kind, styles kept where the backend has them), for data a serializer keeps
	// without reading (an unknown section it writes back). False when absent or null; Out is then empty.
	virtual bool ReadSubtree (FStringLiteral Name, reflect::CDataTree& Out) = 0;

	// A reference in the §4.4 form. True with Out null for `null` or `$asset: null`; false when absent (not reported)
	// or malformed (reported: no `$asset`, a GUID that does not parse, `sub` and `row` both, a `sub` that is neither
	// "kind:name" nor $ and 16 hex digits, an `id` that is not $ and 16 hex digits or comes without `row`, a `path`
	// that is not a well-formed mount path).
	virtual bool ReadAssetRef (FStringLiteral Name, SArchiveRef& Out) = 0;
};


class FRT_CORE_API IWriteArchive : public CArchiveDiagnostics
{
public:
	virtual ~IWriteArchive () = default;

	// A scalar: a key of the current map by name, or for "" the next item of the current array or the value of the
	// key Key just gave. A name where "" is due (or "" where a name is due) is a misuse: reported, nothing written,
	// and the archive's result fails (the backend says how).
	virtual void Write (FStringLiteral Name, bool V) = 0;
	virtual void Write (FStringLiteral Name, int32 V) = 0;
	virtual void Write (FStringLiteral Name, uint32 V) = 0;
	virtual void Write (FStringLiteral Name, int64 V) = 0;
	virtual void Write (FStringLiteral Name, uint64 V) = 0;
	virtual void Write (FStringLiteral Name, float V) = 0;
	virtual void Write (FStringLiteral Name, double V) = 0;
	virtual void Write (FStringLiteral Name, FStringView V) = 0;

	// A C string is text. Without these overloads, pointer -> bool (a standard conversion) would beat
	// every route to FStringView: Write("name", Text.CStr()), or any function returning const char*,
	// would write `name: true`, and so would Write("name", u8"...").
	void Write (FStringLiteral Name, const char* V) { Write(Name, FStringView(V)); }
	void Write (FStringLiteral Name, const char8_t* V) { Write(Name, FStringView(V)); }
	void Write (FStringLiteral, std::nullptr_t) = delete;
	// Any other pointer (wide text, void*, a pointer to a string object) is no text an archive stores,
	// and would reach bool the same way.
	template <typename T>
	void Write (FStringLiteral, const T*) = delete;

	virtual void BeginGroup (FStringLiteral Name) = 0;
	// Same as BeginGroup but request inline / flow style for the group when the backend
	// supports it (e.g. YAML emits `{ r: 1, g: 0, b: 0, a: 1 }` instead of multi-line block).
	// Backends without a notion of style fall through to BeginGroup.
	virtual void BeginGroupFlow (FStringLiteral Name) { BeginGroup(Name); }
	virtual void EndGroup () = 0;

	// A sequence of Count items, each written with "" (a scalar, or BeginGroup(""), BeginArray("", n), ...). Count is
	// the contract a binary backend needs: EndArray reports a different number of items written.
	virtual void BeginArray (FStringLiteral Name, uint32 Count) = 0;
	virtual void EndArray () = 0;

	// A map of Count entries whose keys are data: Key, then its value written with "". EndMap reports a different
	// number of entries. Keys are unique within the map and not empty. A key written twice, by Key or by name into a group,
	// is a misuse reported where the second one would have gone.
	virtual void BeginMap (FStringLiteral Name, uint32 Count) = 0;
	virtual void EndMap () = 0;
	virtual void Key (FStringView Key) = 0;

	// Bytes as one base64 scalar (RFC 4648, with padding).
	virtual void WriteBlob (FStringLiteral Name, std::span<const uint8> Bytes) = 0;

	// Node and everything below it as the value (an invalid handle writes null).
	virtual void WriteSubtree (FStringLiteral Name, reflect::HDataNode Node) = 0;

	// A reference in the §4.4 flow form (null for a null reference): `$asset`, then `sub` (the label as given, or the
	// native id for a SubId without one) or `row` (with `id` only when the id is not the hash of the key), then `path`
	// when there is a hint. A misuse, reported with nothing written: a Sub that is no label or does not give Id's SubId,
	// both Sub and Row, a row without a key (a SubId that is the hash of "row:"), text that is not valid UTF-8, a path hint
	// that is no mount path.
	virtual void WriteAssetRef (FStringLiteral Name, const SArchiveRef& Ref) = 0;
};


// Generic Read for non-primitive types. Enters a group named `Name`,
// delegates to `Serialize(Ar, V)` (found by ADL), exits the group.
// Text of every kind goes to the archive's own overloads, never into a group.
template <typename T>
auto Read (IReadArchive& Ar, FStringLiteral Name, T& V)
	-> std::enable_if_t<!std::is_arithmetic_v<T> && !std::is_convertible_v<const T&, FStringView>, bool>
{
	if (!Ar.BeginGroup(Name))
	{
		return false;
	}

	const bool bOk = Serialize(Ar, V);
	Ar.EndGroup();
	return bOk;
}

template <typename T>
auto Write (IWriteArchive& Ar, FStringLiteral Name, const T& V)
	-> std::enable_if_t<!std::is_arithmetic_v<T> && !std::is_convertible_v<const T&, FStringView>, void>
{
	Ar.BeginGroup(Name);
	Serialize(Ar, V);
	Ar.EndGroup();
}

// Same as Write, but emits the group inline (flow style) when the backend supports it.
template <typename T>
auto WriteFlow (IWriteArchive& Ar, FStringLiteral Name, const T& V)
	-> std::enable_if_t<!std::is_arithmetic_v<T> && !std::is_convertible_v<const T&, FStringView>, void>
{
	Ar.BeginGroupFlow(Name);
	Serialize(Ar, V);
	Ar.EndGroup();
}

// Optional primitive read: returns true if value was present.
template <typename T>
bool ReadOptional (IReadArchive& Ar, FStringLiteral Name, T& V)
{
	if (!Ar.Has(Name))
	{
		return false;
	}
	return Ar.Read(Name, V);
}
}
