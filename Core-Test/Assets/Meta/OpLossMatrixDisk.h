// Lets the engine's writes stay in the memory of the system, for a test that plays thousands of short operations.
#pragma once

#include <Windows.h>

#include "CoreTypes.h"

#include "Containers/String.h"
#include "Platform/Platform.h"


namespace frt::test::loss
{
/**
 * While it lives, nothing that Core writes is waited for until the disk has it. That is only of use when the power fails: what a
 * process has written is there for the next one either way, also after a kill. The writer waits some fifty times for each
 * operation, which is nine tenths of the time that a cell of the matrix takes, and every wait holds up all programs that write to
 * the same disk. Done where Core's own calls go to the system, so that not a line of the engine is another one.
 */
class LazyDisk_T
{
public:
	LazyDisk_T ()
	{
		HMODULE core = nullptr;
		if (GetModuleHandleExW(
			GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			reinterpret_cast<LPCWSTR>(&platform::GetEnvironmentValue), &core))
		{
			Replace(core, "FlushFileBuffers", reinterpret_cast<void*>(&Flush), Places[0]);
			Replace(core, "CreateFileW", reinterpret_cast<void*>(&Create), Places[1]);
			Replace(core, "MoveFileExW", reinterpret_cast<void*>(&Move), Places[2]);
		}
	}

	~LazyDisk_T ()
	{
		for (const Place_D& place : Places)
		{
			if (place.Address != nullptr)
			{
				Write(place.Address, place.Before);
			}
		}
	}

	LazyDisk_T (const LazyDisk_T&) = delete;
	LazyDisk_T& operator= (const LazyDisk_T&) = delete;

private:
	struct Place_D
	{
		void** Address = nullptr;
		void* Before = nullptr;
	};


	// Taken before anything is replaced: where Core is a part of the test program, its calls and these go the same way.
	static inline const decltype(&CreateFileW) kCreateFile = &CreateFileW;
	static inline const decltype(&MoveFileExW) kMoveFile = &MoveFileExW;

	static BOOL WINAPI Flush (HANDLE) { return TRUE; }

	static HANDLE WINAPI Create (
		LPCWSTR Name,
		DWORD Access,
		DWORD Share,
		LPSECURITY_ATTRIBUTES Security,
		DWORD Disposition,
		DWORD Flags,
		HANDLE Template)
	{
		return kCreateFile(Name, Access, Share, Security, Disposition, Flags & ~FILE_FLAG_WRITE_THROUGH, Template);
	}

	static BOOL WINAPI Move (LPCWSTR From, LPCWSTR To, DWORD Flags)
	{
		return kMoveFile(From, To, Flags & ~MOVEFILE_WRITE_THROUGH);
	}

	static void Write (void** Address, void* Value)
	{
		DWORD before = 0u;
		if (VirtualProtect(Address, sizeof(void*), PAGE_READWRITE, &before))
		{
			*Address = Value;
			VirtualProtect(Address, sizeof(void*), before, &before);
		}
	}

	// Where Module has the address of the system's function Name, which it calls through.
	static void Replace (HMODULE Module, FStringView Name, void* By, Place_D& Out)
	{
		auto* const base = reinterpret_cast<uint8*>(Module);
		const auto* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
		const auto* const headers = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
		const IMAGE_DATA_DIRECTORY& imports = headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
		for (const auto* library = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + imports.VirtualAddress);
			imports.VirtualAddress != 0u && library->Name != 0u && library->OriginalFirstThunk != 0u; ++library)
		{
			const auto* name = reinterpret_cast<const IMAGE_THUNK_DATA*>(base + library->OriginalFirstThunk);
			auto* address = reinterpret_cast<IMAGE_THUNK_DATA*>(base + library->FirstThunk);
			for (; name->u1.AddressOfData != 0u; ++name, ++address)
			{
				const auto* const entry = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + name->u1.AddressOfData);
				if (!IMAGE_SNAP_BY_ORDINAL(name->u1.Ordinal)
					&& FStringView(static_cast<const char*>(entry->Name)) == Name)
				{
					Out.Address = reinterpret_cast<void**>(&address->u1.Function);
					Out.Before = *Out.Address;
					Write(Out.Address, By);
					return;
				}
			}
		}
	}

	Place_D Places[3];
};
}
