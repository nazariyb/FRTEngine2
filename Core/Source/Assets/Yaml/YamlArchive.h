#pragma once

#include <filesystem>
#include <memory>
#include <vector>

#include "Core.h"
#include "Containers/String.h"
#include "Assets/Archive.h"


namespace YAML
{
class Node;
}


namespace frt::assets::yaml
{
// The archives over yaml-cpp's YAML::Node: legacy, kept for the material files the runtime still reads (Material.h's
// .frtmat.yml) until M7 makes materials `.frt` documents and deletes them. They implement every archive call for
// completeness (design §15 I18); new serializers use the tree archives (Reflect/DataTreeArchive.h), whose typed reads are
// strict where these take whatever yaml-cpp's `as<T>` takes (yes/no booleans, for one). yaml-cpp stays inside
// YamlArchive.cpp: this header only names YAML::Node.


// Read archive over a yaml-cpp Node tree.
// BeginGroup pushes the named child onto an internal cursor stack;
// reads target the top-of-stack node.
class FRT_CORE_API CYamlReadArchive : public IReadArchive
{
public:
	CYamlReadArchive ();
	~CYamlReadArchive () override;
	CYamlReadArchive (const CYamlReadArchive&) = delete;
	CYamlReadArchive& operator= (const CYamlReadArchive&) = delete;

	bool LoadFromFile (const std::filesystem::path& Path);
	// Text as YAML::Load reads it (the legacy reader's rules, not ParseYaml's strict subset). False when yaml-cpp
	// refuses it or it holds no document.
	bool LoadFromText (FStringView Text);
	void SetRoot (const YAML::Node& Root);

	// IReadArchive
	using IReadArchive::Read;
	bool Read (FStringLiteral Name, bool& V) override;
	bool Read (FStringLiteral Name, int32& V) override;
	bool Read (FStringLiteral Name, uint32& V) override;
	bool Read (FStringLiteral Name, int64& V) override;
	bool Read (FStringLiteral Name, uint64& V) override;
	bool Read (FStringLiteral Name, float& V) override;
	bool Read (FStringLiteral Name, double& V) override;
	bool Read (FStringLiteral Name, FString& V) override;
	bool Has (FStringLiteral Name) const override;
	bool BeginGroup (FStringLiteral Name) override;
	void EndGroup () override;
	bool BeginArray (FStringLiteral Name, uint32& OutCount) override;
	void EndArray () override;
	bool BeginMap (FStringLiteral Name, uint32& OutCount) override;
	void EndMap () override;
	[[nodiscard]] FStringView GetKey (uint32 Index) const override;
	bool BeginItem (uint32 Index) override;
	void EndItem () override;
	bool ReadBlob (FStringLiteral Name, std::vector<uint8>& Out) override;
	// The subtree's scalars are plain unless yaml-cpp read them quoted (then double-quoted: which quote is not kept);
	// positions are yaml-cpp's marks plus one.
	bool ReadSubtree (FStringLiteral Name, reflect::CDataTree& Out) override;
	bool ReadAssetRef (FStringLiteral Name, SArchiveRef& Out) override;

private:
	enum class EFrame : uint8
	{
		Root,
		Group,
		Array,
		Map,
		Item,
	};

	struct SFrame;
	struct SState;

	void LocateField (FStringView Name, uint32& OutLine, uint32& OutColumn) const override;

	const YAML::Node& Top () const;
	// The current node for "", else that key of the current node when it is a map; undefined when absent.
	[[nodiscard]] YAML::Node GetChild (FStringView Name) const;
	template <typename T>
	bool ReadAs (FStringLiteral Name, T& OutValue);
	bool Enter (FStringLiteral Name, EFrame Kind, uint32& OutCount);
	void Leave (EFrame Kind);
	void Reset (const YAML::Node& Root);

	std::unique_ptr<SState> State;
};


// Write archive that builds a yaml-cpp Node tree, then dumps it to file.
//
// Text yaml-cpp would alter is refused, not written: it replaces invalid UTF-8, the surrogates of
// WTF-8 path names and the noncharacters with U+FFFD in any value it decides to quote
// (assets::IsYamlStorable). The first refusal is kept in GetError(), and SaveToFile fails while
// there is one, so a file is never written with a value missing or changed. A misuse of the archive
// interface (IWriteArchive) and a subtree scalar that yaml-cpp would write plain and read back as
// another type (a quoted '1': yaml-cpp decides quoting by the text, never by the style) are refusals too.
class FRT_CORE_API CYamlWriteArchive : public IWriteArchive
{
public:
	CYamlWriteArchive ();
	~CYamlWriteArchive () override;
	CYamlWriteArchive (const CYamlWriteArchive&) = delete;
	CYamlWriteArchive& operator= (const CYamlWriteArchive&) = delete;

	bool SaveToFile (const std::filesystem::path& Path) const;
	// The text SaveToFile writes (yaml-cpp's emitter, a final newline) into Out; false, Out empty, while there is an
	// error.
	bool SaveToText (FString& Out) const;
	const YAML::Node& GetRoot () const;
	// Empty unless a value was refused.
	const FString& GetError () const { return Error; }

	// IWriteArchive
	using IWriteArchive::Write;
	void Write (FStringLiteral Name, bool V) override;
	void Write (FStringLiteral Name, int32 V) override;
	void Write (FStringLiteral Name, uint32 V) override;
	void Write (FStringLiteral Name, int64 V) override;
	void Write (FStringLiteral Name, uint64 V) override;
	void Write (FStringLiteral Name, float V) override;
	// The canonical text (AppendCanonicalNumber), not yaml-cpp's 17 digits.
	void Write (FStringLiteral Name, double V) override;
	void Write (FStringLiteral Name, FStringView V) override;
	void BeginGroup (FStringLiteral Name) override;
	void BeginGroupFlow (FStringLiteral Name) override;
	void EndGroup () override;
	void BeginArray (FStringLiteral Name, uint32 Count) override;
	void EndArray () override;
	void BeginMap (FStringLiteral Name, uint32 Count) override;
	void EndMap () override;
	void Key (FStringView Key) override;
	void WriteBlob (FStringLiteral Name, std::span<const uint8> Bytes) override;
	void WriteSubtree (FStringLiteral Name, reflect::HDataNode Node) override;
	void WriteAssetRef (FStringLiteral Name, const SArchiveRef& Ref) override;

private:
	enum class EFrame : uint8
	{
		Root,
		Group,
		Array,
		Map,
	};

	struct SFrame;
	struct SState;

	YAML::Node& Top ();
	[[nodiscard]] FString GetSegment (FStringView Name) const;
	bool BeginValue (FStringView Name);
	// Stores Value where BeginValue said, and returns the stored node (a container is then filled through it).
	YAML::Node Store (FStringView Name, const YAML::Node& Value);
	template <typename T>
	void Put (FStringLiteral Name, const T& Value);
	void Open (FStringLiteral Name, EFrame Kind, uint32 Count, bool bFlow);
	void Close (EFrame Kind);
	void Refuse (FStringView Name, FStringView Message);

	std::unique_ptr<SState> State;
	FString Error;
};
}
