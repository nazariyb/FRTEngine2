#include "Platform/Module.h"

#include <cstring>

#include "Platform/Platform.h"
#include "Platform/Windows/WindowsCommon.h"


namespace frt::platform
{
namespace
{
// A PDB 7.0 CodeView record (the "RSDS" form every MSVC link since VS 2005 writes): signature, PDB GUID, age, then the
// PDB's path, which is left out here.
struct SCodeViewRecord
{
	DWORD Signature;
	GUID Guid;
	DWORD Age;
};


constexpr DWORD CodeViewSignature = 0x53445352u;   // "RSDS", little endian

// The image's NT headers, or null when Image does not start with a valid PE image.
const IMAGE_NT_HEADERS* GetNtHeaders (const SModuleImage& Image) noexcept
{
	const auto* base = static_cast<const uint8*>(Image.Begin);
	const auto* end = static_cast<const uint8*>(Image.End);
	if (base == nullptr || end <= base || static_cast<size_t>(end - base) < sizeof(IMAGE_DOS_HEADER))
	{
		return nullptr;
	}
	const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
	if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0
		|| static_cast<size_t>(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS) > static_cast<size_t>(end - base))
	{
		return nullptr;
	}
	const auto* headers = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
	return headers->Signature == IMAGE_NT_SIGNATURE ? headers : nullptr;
}
}


void* LoadModule (const std::filesystem::path& Path, SModuleLoadError* OutError)
{
	constexpr DWORD searchFlags = LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS;
	HMODULE module = LoadLibraryExW(Path.c_str(), nullptr, searchFlags);
	if (module == nullptr && OutError != nullptr)
	{
		OutError->Code = GetLastError();
		OutError->Message = GetSystemErrorMessage(OutError->Code);
	}
	return module;
}

void* FindModuleSymbol (void* Module, const char* Name) noexcept
{
	if (Module == nullptr || Name == nullptr)
	{
		return nullptr;
	}
	return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(Module), Name));
}

bool UnloadModule (void* Module) noexcept
{
	return Module != nullptr && FreeLibrary(static_cast<HMODULE>(Module)) != FALSE;
}

bool IsModuleLoaded (const std::filesystem::path& Path) noexcept
{
	HMODULE module = nullptr;
	return !Path.empty()
		&& GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, Path.c_str(), &module) != FALSE
		&& module != nullptr;
}

void* GetExecutableModule () noexcept
{
	return GetModuleHandleW(nullptr);
}

SCodeStamp GetModuleBuildStamp (const SModuleImage& Image) noexcept
{
	SCodeStamp stamp;
	const IMAGE_NT_HEADERS* headers = GetNtHeaders(Image);
	if (headers == nullptr)
	{
		return stamp;
	}
	if ((headers->FileHeader.Characteristics & IMAGE_FILE_DLL) == 0u)
	{
		// The executable: its link's TimeDateStamp (design §6.3.1), zero-padded.
		const DWORD timeDateStamp = headers->FileHeader.TimeDateStamp;
		std::memcpy(stamp.Bytes, &timeDateStamp, sizeof(timeDateStamp));
		return stamp;
	}
	const auto* base = static_cast<const uint8*>(Image.Begin);
	const size_t imageSize = static_cast<size_t>(static_cast<const uint8*>(Image.End) - base);
	const IMAGE_DATA_DIRECTORY& directory = headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
	if (directory.VirtualAddress == 0u || directory.Size < sizeof(IMAGE_DEBUG_DIRECTORY)
		|| static_cast<size_t>(directory.VirtualAddress) + directory.Size > imageSize)
	{
		return stamp;
	}
	const auto* entries = reinterpret_cast<const IMAGE_DEBUG_DIRECTORY*>(base + directory.VirtualAddress);
	const size_t count = directory.Size / sizeof(IMAGE_DEBUG_DIRECTORY);
	for (size_t i = 0; i < count; ++i)
	{
		const IMAGE_DEBUG_DIRECTORY& entry = entries[i];
		// Mapped images are read by RVA; a record the loader did not map (AddressOfRawData 0) cannot be read here.
		if (entry.Type != IMAGE_DEBUG_TYPE_CODEVIEW || entry.AddressOfRawData == 0u
			|| entry.SizeOfData < sizeof(SCodeViewRecord)
			|| static_cast<size_t>(entry.AddressOfRawData) + sizeof(SCodeViewRecord) > imageSize)
		{
			continue;
		}
		SCodeViewRecord record;
		std::memcpy(&record, base + entry.AddressOfRawData, sizeof(record));
		if (record.Signature != CodeViewSignature)
		{
			continue;
		}
		static_assert(sizeof(record.Guid) + sizeof(record.Age) == sizeof(stamp.Bytes));
		std::memcpy(stamp.Bytes, &record.Guid, sizeof(record.Guid));
		std::memcpy(stamp.Bytes + sizeof(record.Guid), &record.Age, sizeof(record.Age));
		return stamp;
	}
	return stamp;
}

bool IsFileWriteFinished (const std::filesystem::path& Path) noexcept
{
	// No sharing at all: the open fails while any other handle - the linker's - is open on the file.
	const windows::CScopedHandle file(
		CreateFileW(Path.c_str(), GENERIC_READ, 0u, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
	if (!file.IsValid())
	{
		const DWORD error = GetLastError();
		return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
	}
	return true;
}

bool IsProcessAlive (uint32 ProcessId) noexcept
{
	if (ProcessId == 0u)
	{
		return false;
	}
	const windows::CScopedHandle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, ProcessId));
	if (!process.IsValid())
	{
		// It exists, and belongs to someone this process may not look at.
		return GetLastError() == ERROR_ACCESS_DENIED;
	}
	DWORD exitCode = 0u;
	return GetExitCodeProcess(process.Get(), &exitCode) != FALSE && exitCode == STILL_ACTIVE;
}
}
