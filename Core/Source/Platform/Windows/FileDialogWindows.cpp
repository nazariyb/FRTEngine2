#include "Platform/FileDialog.h"

#if FRT_WITH_DEV_TOOLS
#include <thread>
#include <utility>

#include "Containers/WideString.h"
#include "Platform/Process.h"
#include "Platform/Windows/WindowsCommon.h"

#include <ShObjIdl.h>
#include <shobjidl_core.h>
#include <wrl/client.h>


namespace frt::platform
{
namespace
{
using Microsoft::WRL::ComPtr;

[[nodiscard]] std::filesystem::path GetPathOf (IShellItem& Item)
{
	std::filesystem::path path;
	PWSTR text = nullptr;
	if (SUCCEEDED(Item.GetDisplayName(SIGDN_FILESYSPATH, &text)))
	{
		path = text;
		CoTaskMemFree(text);
	}
	return path;
}

// On a thread in a single-threaded apartment, which the dialog needs.
[[nodiscard]] std::vector<std::filesystem::path> ShowOnThisThread (const FileDialogDesc_D& Desc)
{
	std::vector<std::filesystem::path> picked;
	ComPtr<IFileOpenDialog> dialog;
	if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog))))
	{
		return picked;
	}
	DWORD options = 0u;
	(void)dialog->GetOptions(&options);
	options |= FOS_FORCEFILESYSTEM | (Desc.bPickFolder ? FOS_PICKFOLDERS : FOS_FILEMUSTEXIST);
	options |= Desc.bPickSeveral ? FOS_ALLOWMULTISELECT : 0u;
	(void)dialog->SetOptions(options);
	(void)dialog->SetTitle(ToWide(Desc.Title).CStr());
	if (!Desc.bPickFolder && !Desc.FilterPatterns.IsEmpty())
	{
		const auto name = ToWide(Desc.FilterName);
		const auto patterns = ToWide(Desc.FilterPatterns);
		const COMDLG_FILTERSPEC filter[] = { { name.CStr(), patterns.CStr() } };
		(void)dialog->SetFileTypes(1u, filter);
	}
	ComPtr<IShellItem> folder;
	if (!Desc.Folder.empty()
		&& SUCCEEDED(SHCreateItemFromParsingName(Desc.Folder.c_str(), nullptr, IID_PPV_ARGS(&folder))))
	{
		(void)dialog->SetFolder(folder.Get());
	}
	ComPtr<IShellItemArray> items;
	if (FAILED(dialog->Show(static_cast<HWND>(Desc.OwnerWindow))) || FAILED(dialog->GetResults(&items)))
	{
		return picked;
	}
	DWORD count = 0u;
	(void)items->GetCount(&count);
	for (DWORD i = 0u; i < count; ++i)
	{
		ComPtr<IShellItem> item;
		if (FAILED(items->GetItemAt(i, &item)))
		{
			continue;
		}
		if (std::filesystem::path path = GetPathOf(*item.Get()); !path.empty())
		{
			picked.push_back(std::move(path));
		}
	}
	return picked;
}
}


bool ShowOpenFileDialog (FileDialogDesc_D Desc)
{
	if (IsUnattended())
	{
		return false;
	}
	std::thread([desc = std::move(Desc)]
	{
		const HRESULT started = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
		std::vector<std::filesystem::path> picked = ShowOnThisThread(desc);
		if (SUCCEEDED(started))
		{
			CoUninitialize();
		}
		if (desc.OnAnswer)
		{
			desc.OnAnswer(std::move(picked));
		}
	}).detach();   // it ends with the dialog, which nobody can end but its user
	return true;
}
}
#endif
