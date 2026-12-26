#include "Assets/Pipeline/Importers/AssimpRecordingIo.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

// Windows.h (the precompiled header) makes CreateDirectory and DeleteFile macros for their W forms, which would rename
// IOSystem's two virtuals of those names here: the vtable this file emits for its IOSystem would then name functions
// Assimp's DLL does not export (it exports them unrenamed; M8's Graphics/AssimpWideIO.h, deleted in M9a, overrode both
// instead). Their real names are kept for Assimp's headers in this file, which calls neither Win32 function.
#ifdef CreateDirectory
#undef CreateDirectory
#endif
#ifdef DeleteFile
#undef DeleteFile
#endif
#include <assimp/IOSystem.hpp>
#include <assimp/MemoryIOWrapper.h>

#include "Text/Uri.h"


// The one Assimp I/O system (AssimpRecordingIo.h; M9a decisions 15, 18). A builder source of the Translate:Model.Gltf row:
// it reads nothing itself (its source does), keeps no global state and iterates no hash table.
namespace frt::assets
{
namespace
{
// Where the root's folder ends in RootName: the length up to and including its last '/' or '\' (0 when it has none).
uint32 FolderLength (FStringView RootName) noexcept
{
	for (uint32 i = RootName.Len(); i > 0u; --i)
	{
		const char c = RootName[i - 1u];
		if (c == '/' || c == '\\')
		{
			return i;
		}
	}
	return 0u;
}

// Whether Mode only reads ("rb", "r", "rt"): an import opens nothing to write.
bool IsReadMode (const char* Mode) noexcept
{
	return Mode != nullptr && Mode[0] == 'r' && std::strchr(Mode, '+') == nullptr && std::strchr(Mode, 'w') == nullptr
		&& std::strchr(Mode, 'a') == nullptr;
}
}


/**
 * Assimp's IOSystem over the source. Exists is const in Assimp's interface yet reads through the source the first time a
 * name is asked for, so what it read is kept in mutable members: one import, one thread.
 */
struct CAssimpRecordingIo::SImpl final : public Assimp::IOSystem
{
	// A name the source was asked for, and its bytes when it answered.
	struct SRead
	{
		FString Name;
		std::optional<std::vector<uint8>> Bytes;
	};


	SImpl (IGltfFileSource& InSource, FStringView InRootName)
		: Source(InSource)
		, RootName(InRootName)
		, RootFolderLength(FolderLength(InRootName))
	{}

	virtual bool Exists (const char* Name) const override
	{
		if (Name == nullptr || *Name == '\0')
		{
			return false;
		}
		if (FStringView(Name) == RootName.View())
		{
			return Root().has_value();
		}
		return Find(Name) != nullptr;
	}

	virtual char getOsSeparator () const override { return '/'; }

	virtual Assimp::IOStream* Open (const char* Name, const char* Mode) override
	{
		if (Name == nullptr || *Name == '\0' || !IsReadMode(Mode))
		{
			return nullptr;
		}
		if (FStringView(Name) == RootName.View())
		{
			const std::optional<std::span<const uint8>> root = Root();
			return root ? new Assimp::MemoryIOStream(root->data(), root->size(), false) : nullptr;
		}
		const std::vector<uint8>* const bytes = Find(Name);
		return bytes != nullptr ? new Assimp::MemoryIOStream(bytes->data(), bytes->size(), false) : nullptr;
	}

	virtual void Close (Assimp::IOStream* Stream) override { delete Stream; }

	// The root's bytes, read once.
	std::optional<std::span<const uint8>> Root () const
	{
		if (!bRootRead)
		{
			bRootRead = true;
			RootBytes = Source.ReadRoot();
		}
		return RootBytes;
	}

	// The source's answer for exactly Name, asked once.
	const SRead& ReadOnce (FStringView Name) const
	{
		for (const std::unique_ptr<SRead>& read : Reads)
		{
			if (read->Name.View() == Name)
			{
				return *read;
			}
		}
		auto read = std::make_unique<SRead>();
		read->Name = FString(Name);
		read->Bytes = Source.Read(Name);
		Reads.push_back(std::move(read));
		return *Reads.back();
	}

	/**
	 * The bytes of a file other than the root, by the two-form rule: Name as written, else with its URI escapes decoded (the
	 * part after the root's folder, when Name starts with it: the folder is a path, not a URI); null when neither names one.
	 */
	const std::vector<uint8>* Find (FStringView Name) const
	{
		if (const SRead& asWritten = ReadOnce(Name); asWritten.Bytes)
		{
			return &*asWritten.Bytes;
		}
		const bool bUnderRoot = RootFolderLength > 0u && Name.Len() > RootFolderLength
			&& Name.Left(RootFolderLength) == RootName.View().Left(RootFolderLength);
		const FStringView uri = bUnderRoot ? Name.RightChop(RootFolderLength) : Name;
		if (const std::optional<FString> decoded = text::DecodeUriEscapes(uri); decoded && decoded->View() != uri)
		{
			const FString decodedName =
				bUnderRoot ? FString::Format("{}{}", Name.Left(RootFolderLength), *decoded) : *decoded;
			if (const SRead& read = ReadOnce(decodedName.View()); read.Bytes)
			{
				return &*read.Bytes;
			}
		}
		if (std::find(Absent.begin(), Absent.end(), Name) == Absent.end())
		{
			Absent.emplace_back(Name);
		}
		return nullptr;
	}

	IGltfFileSource& Source;
	const FString RootName;
	const uint32 RootFolderLength;
	mutable bool bRootRead = false;
	mutable std::optional<std::span<const uint8>> RootBytes;
	mutable std::vector<std::unique_ptr<SRead>> Reads;   // pointers: a served stream views a vector that never moves
	mutable std::vector<FString> Absent;
};


CAssimpRecordingIo::CAssimpRecordingIo (IGltfFileSource& Source, FStringView RootName)
	: Impl(std::make_unique<SImpl>(Source, RootName))
{}

CAssimpRecordingIo::~CAssimpRecordingIo () = default;

Assimp::IOSystem& CAssimpRecordingIo::GetIoSystem () noexcept
{
	return *Impl;
}

FStringView CAssimpRecordingIo::GetRootName () const noexcept
{
	return Impl->RootName.View();
}

std::span<const FString> CAssimpRecordingIo::GetAbsentNames () const noexcept
{
	return Impl->Absent;
}
}
