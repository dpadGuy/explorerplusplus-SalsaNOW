// Copyright (C) Explorer++ Project
// SPDX-License-Identifier: GPL-3.0-only
// See LICENSE in the top level directory

#include "stdafx.h"
#include "ClipboardOperations.h"
#include "CommandLine.h"
#include "CustomDropHelper.h"
#include "DirectoryOperationsHelper.h"
#include "MainResource.h"
#include "PasteSymLinksServer.h"
#include "ResourceLoader.h"
#include "RuntimeHelper.h"
#include "ServiceProvider.h"
#include "../Helper/Clipboard.h"
#include "../Helper/ClipboardStore.h"
#include "../Helper/DataExchangeHelper.h"
#include "../Helper/DataObjectImpl.h"
#include "../Helper/DragDropHelper.h"
#include "../Helper/FileOperations.h"
#include "../Helper/ShellHelper.h"
#include "../Helper/WilExtraTypes.h"
#include <list>

using namespace std::chrono_literals;

namespace
{

enum class LinkType
{
	HardLink,
	SymLink
};

void CreateSymLink(const std::filesystem::path &sourceFilePath,
	const std::filesystem::path &destinationFilePath, std::error_code &error)
{
	bool isDirectory = std::filesystem::is_directory(sourceFilePath, error);

	if (error)
	{
		return;
	}

	if (isDirectory)
	{
		std::filesystem::create_directory_symlink(sourceFilePath, destinationFilePath, error);
	}
	else
	{
		std::filesystem::create_symlink(sourceFilePath, destinationFilePath, error);
	}
}

ClipboardOperations::PastedItems PasteLinksOfType(ClipboardStore *clipboardStore,
	const std::wstring &destination, LinkType linkType)
{
	Clipboard clipboard(clipboardStore);
	auto paths = clipboard.ReadHDropData();

	if (!paths)
	{
		return {};
	}

	ClipboardOperations::PastedItems pastedItems;

	for (const auto &path : *paths)
	{
		std::filesystem::path sourcePath(path);

		auto linkPath = destination / sourcePath.filename();

		std::error_code error;

		switch (linkType)
		{
		case LinkType::HardLink:
			std::filesystem::create_hard_link(sourcePath, linkPath, error);
			break;

		case LinkType::SymLink:
			CreateSymLink(sourcePath, linkPath, error);
			break;

		default:
			CHECK(false);
		}

		pastedItems.emplace_back(linkPath, error);
	}

	return pastedItems;
}

ClipboardOperations::PastedItems PasteSymLinksViaElevatedProcess(const std::wstring &destination)
{
	auto clientLauncher = [&destination]
	{
		std::wstring parameters =
			std::format(L"{} \"{}\"", CommandLine::PASTE_SYMLINKS_ARGUMENT, destination);
		return LaunchCurrentProcess(nullptr, parameters, LaunchProcessFlags::Elevated);
	};

	PasteSymLinksServer server;
	return server.LaunchClientAndWaitForResponse(clientLauncher, 10s);
}

std::wstring GenerateTimestampForFilename()
{
	SYSTEMTIME time;
	GetLocalTime(&time);

	return std::format(L"{:04}-{:02}-{:02} {:02}.{:02}.{:02}", time.wYear, time.wMonth, time.wDay,
		time.wHour, time.wMinute, time.wSecond);
}

// SHFileOperation fills this in when FOF_WANTMAPPINGHANDLE is set. The structure is not part of
// the public SDK; version 1.4.0 used it to find files that were renamed during paste.
struct ShellFileOperationMappings
{
	UINT numberOfMappings;
	SHNAMEMAPPING *mappings;
};

void SelectPastedFiles(ServiceProvider *serviceProvider, const PidlAbsolute &destination,
	const std::vector<std::wstring> &sourcePaths, const ShellFileOperationMappings *mappings)
{
	if (!serviceProvider)
	{
		return;
	}

	wil::com_ptr_nothrow<IFolderView> folderView;
	HRESULT hr = serviceProvider->QueryService(IID_IFolderView, IID_PPV_ARGS(&folderView));

	if (FAILED(hr))
	{
		return;
	}

	std::vector<std::wstring> pastedNames;

	for (const auto &path : sourcePaths)
	{
		pastedNames.push_back(std::filesystem::path(path).filename().wstring());
	}

	if (mappings != nullptr && mappings->mappings != nullptr)
	{
		for (UINT i = 0; i < mappings->numberOfMappings; i++)
		{
			if (mappings->mappings[i].pszOldPath == nullptr
				|| mappings->mappings[i].pszNewPath == nullptr)
			{
				continue;
			}

			auto oldName =
				std::filesystem::path(mappings->mappings[i].pszOldPath).filename().wstring();
			auto newName =
				std::filesystem::path(mappings->mappings[i].pszNewPath).filename().wstring();

			for (auto &name : pastedNames)
			{
				if (lstrcmpi(name.c_str(), oldName.c_str()) == 0)
				{
					name = std::move(newName);
					break;
				}
			}
		}
	}

	wil::com_ptr_nothrow<IShellFolder> shellFolder;
	hr = SHBindToObject(nullptr, destination.Raw(), nullptr, IID_PPV_ARGS(&shellFolder));

	if (FAILED(hr))
	{
		return;
	}

	std::vector<unique_pidl_relative> children;
	std::vector<PCUITEMID_CHILD> childPointers;
	children.reserve(pastedNames.size());

	for (const auto &name : pastedNames)
	{
		auto writableName = name;
		unique_pidl_relative child;
		hr = shellFolder->ParseDisplayName(nullptr, nullptr, writableName.data(), nullptr,
			wil::out_param(child), nullptr);

		if (FAILED(hr))
		{
			continue;
		}

		childPointers.push_back(reinterpret_cast<PCUITEMID_CHILD>(child.get()));
		children.push_back(std::move(child));
	}

	if (childPointers.empty())
	{
		return;
	}

	folderView->SelectAndPositionItems(static_cast<UINT>(childPointers.size()),
		childPointers.data(), nullptr, SVSI_SELECT);
}

// Returns true when this function owns the paste, including when the user cancels it. A false
// return leaves the newer shell paste path in place for virtual folders and non-file data.
bool PasteFileSystemItems(ClipboardStore *clipboardStore, IDataObject *clipboardObject,
	const PidlAbsolute &destination, HWND owner, ServiceProvider *serviceProvider)
{
	if (!IsFilesystemFolder(destination.Raw()))
	{
		return false;
	}

	wil::unique_cotaskmem_string destinationPath;
	HRESULT hr = SHGetNameFromIDList(destination.Raw(), SIGDN_FILESYSPATH, &destinationPath);

	if (FAILED(hr))
	{
		return false;
	}

	FORMATETC format = { CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
	wil::unique_stg_medium storage;
	hr = clipboardObject->GetData(&format, &storage);

	if (FAILED(hr))
	{
		return false;
	}

	auto paths = ReadHDropDataFromGlobal(storage.hGlobal);

	if (!paths)
	{
		return false;
	}

	DWORD preferredEffect = DROPEFFECT_NONE;
	bool hasPreferredEffect = SUCCEEDED(GetPreferredDropEffect(clipboardObject, preferredEffect))
		&& preferredEffect != DROPEFFECT_NONE;
	bool move = hasPreferredEffect && WI_IsFlagSet(preferredEffect, DROPEFFECT_MOVE);

	// A link-only clipboard (paste shortcut) is still handled by the shell.
	if (hasPreferredEffect && !move && WI_IsFlagClear(preferredEffect, DROPEFFECT_COPY))
	{
		return false;
	}

	bool renameOnCollision = false;

	for (const auto &path : *paths)
	{
		auto parent = std::filesystem::path(path).parent_path().wstring();

		if (lstrcmpi(parent.c_str(), destinationPath.get()) == 0)
		{
			renameOnCollision = true;
			break;
		}
	}

	std::list<std::wstring> pathList(paths->begin(), paths->end());
	std::unique_ptr<TCHAR, decltype(&free)> sourcePaths(FileOperations::BuildFilenameList(pathList),
		&free);

	if (!sourcePaths)
	{
		return false;
	}

	std::vector<wchar_t> destinationBuffer(destinationPath.get(),
		destinationPath.get() + lstrlen(destinationPath.get()));
	destinationBuffer.push_back(L'\0');
	destinationBuffer.push_back(L'\0');

	// This is the version 1.4.0 paste path. Newer builds invoke the shell "paste" verb, which uses
	// IFileOperation. GeForce Now blocks that class by policy, so the copy never starts.
	SHFILEOPSTRUCT fileOp = {};
	fileOp.hwnd = owner;
	fileOp.wFunc = move ? FO_MOVE : FO_COPY;
	fileOp.pFrom = sourcePaths.get();
	fileOp.pTo = destinationBuffer.data();
	fileOp.fFlags = FOF_ALLOWUNDO | FOF_WANTMAPPINGHANDLE;

	if (renameOnCollision)
	{
		fileOp.fFlags |= FOF_RENAMEONCOLLISION;
	}

	int result = SHFileOperation(&fileOp);
	bool cancelled = fileOp.fAnyOperationsAborted;
	bool succeeded = result == 0 && !cancelled;

	if (succeeded)
	{
		SelectPastedFiles(serviceProvider, destination, *paths,
			reinterpret_cast<ShellFileOperationMappings *>(fileOp.hNameMappings));

		if (move)
		{
			Clipboard clipboard(clipboardStore);
			clipboard.Clear();
		}
	}

	if (fileOp.hNameMappings != nullptr)
	{
		SHFreeNameMappings(fileOp.hNameMappings);
	}

	return succeeded || cancelled;
}

}

namespace ClipboardOperations
{

bool CanPasteLinkInDirectory(const ClipboardStore *clipboardStore, PCIDLIST_ABSOLUTE pidl)
{
	return clipboardStore->IsDataAvailable(CF_HDROP) && IsFilesystemFolder(pidl);
}

void Paste(ClipboardStore *clipboardStore, const PidlAbsolute &destination,
	GetWindowCallback getWindowCallback, ServiceProvider *serviceProvider, Runtime *runtime,
	const ResourceLoader *resourceLoader)
{
	auto clipboardObject = clipboardStore->GetDataObject();

	if (!clipboardObject)
	{
		return;
	}

	if (PasteFileSystemItems(clipboardStore, clipboardObject.get(), destination,
			getWindowCallback(), serviceProvider))
	{
		return;
	}

	if (CanShellPasteDataObject(destination.Raw(), clipboardObject.get(), PasteType::Normal))
	{
		ExecuteActionFromContextMenu(destination.Raw(), {}, getWindowCallback(), L"paste", 0,
			serviceProvider);
	}
	else
	{
		PasteCustomData(clipboardStore, destination, std::move(getWindowCallback), serviceProvider,
			runtime, resourceLoader);
	}
}

concurrencpp::null_result PasteCustomData(ClipboardStore *clipboardStore, PidlAbsolute destination,
	GetWindowCallback getWindowCallback, wil::com_ptr_nothrow<ServiceProvider> serviceProvider,
	Runtime *runtime, const ResourceLoader *resourceLoader)
{
	// The data on the clipboard can be arbitrarily large, so the extraction will be performed on a
	// background thread.
	co_await ResumeOnComStaThread(runtime);

	auto fileContents = CustomDropHelper::MaybeExtractData(clipboardStore);

	if (!fileContents)
	{
		co_return;
	}

	co_await ResumeOnUiThread(runtime);

	auto customDataObject = winrt::make_self<DataObjectImpl>();
	customDataObject->SetAsyncMode(VARIANT_TRUE);

	std::wstring basename;
	std::wstring extension;

	switch (fileContents->type)
	{
	case CustomDropHelper::DataType::Text:
		basename = resourceLoader->LoadString(IDS_CLIPBOARD_TEXT_FILENAME_PREFIX);
		extension = L"txt";
		break;

	case CustomDropHelper::DataType::PngImage:
		basename = resourceLoader->LoadString(IDS_CLIPBOARD_IMAGE_FILENAME_PREFIX);
		extension = L"png";
		break;
	}

	auto filename = std::format(L"{} ({}).{}", basename, GenerateTimestampForFilename(), extension);

	wil::unique_cotaskmem_string destinationPath;
	HRESULT hr = SHGetNameFromIDList(destination.Raw(), SIGDN_FILESYSPATH, &destinationPath);

	if (SUCCEEDED(hr))
	{
		auto outputPath = std::filesystem::path(destinationPath.get()) / filename;
		HANDLE file = CreateFile(outputPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
			FILE_ATTRIBUTE_NORMAL, nullptr);

		if (file != INVALID_HANDLE_VALUE)
		{
			DWORD written = 0;
			WriteFile(file, fileContents->contents.data(),
				static_cast<DWORD>(fileContents->contents.size()), &written, nullptr);
			CloseHandle(file);

			SelectPastedFiles(serviceProvider.get(), destination, { outputPath.wstring() }, nullptr);
			co_return;
		}
	}

	std::vector<VirtualFile> virtualFiles;
	virtualFiles.emplace_back(std::move(filename), std::move(fileContents->contents));
	hr = WriteVirtualFilesToDataObject(customDataObject.get(), virtualFiles);

	if (FAILED(hr))
	{
		co_return;
	}

	// This is registered specifically because the shell will request the IOleWindow interface from
	// the object and then call IOleWindow::GetWindow(). That's important for any dialogs that might
	// be shown during the paste operation. Without this, a dialog that's shown during the paste
	// operation would have no parent.
	serviceProvider->RegisterService(SID_STopLevelBrowser,
		winrt::make<OleWindow>(std::move(getWindowCallback)));

	PasteViaSimulatedDrop(destination.Raw(), customDataObject.get(), serviceProvider.get(),
		DROPEFFECT_COPY);
}

PastedItems PasteHardLinks(ClipboardStore *clipboardStore, PCIDLIST_ABSOLUTE destination)
{
	wil::unique_cotaskmem_string destinationPath;
	HRESULT hr = SHGetNameFromIDList(destination, SIGDN_FILESYSPATH, &destinationPath);

	if (FAILED(hr))
	{
		return {};
	}

	return PasteLinksOfType(clipboardStore, destinationPath.get(), LinkType::HardLink);
}

PastedItems PasteShortcuts(ClipboardStore *clipboardStore, PCIDLIST_ABSOLUTE destination)
{
	wil::unique_cotaskmem_string destinationPath;
	HRESULT hr = SHGetNameFromIDList(destination, SIGDN_FILESYSPATH, &destinationPath);

	if (FAILED(hr))
	{
		return {};
	}

	Clipboard clipboard(clipboardStore);
	auto paths = clipboard.ReadHDropData();

	if (!paths)
	{
		return {};
	}

	PastedItems pastedItems;
	std::filesystem::path destinationDirectory(destinationPath.get());

	for (const auto &path : *paths)
	{
		auto linkPath = destinationDirectory
			/ std::filesystem::path(path).filename().replace_extension(L".lnk");
		int suffix = 2;

		while (std::filesystem::exists(linkPath) && suffix < 10000)
		{
			auto name = std::filesystem::path(path).stem().wstring();
			linkPath = destinationDirectory / (name + L" (" + std::to_wstring(suffix) + L").lnk");
			suffix++;
		}

		hr = FileOperations::CreateLinkToFile(path, linkPath.wstring(), L"");
		std::error_code error;

		if (FAILED(hr))
		{
			error = std::error_code(HRESULT_CODE(hr), std::system_category());
		}

		pastedItems.emplace_back(linkPath.wstring(), error);
	}

	return pastedItems;
}

PastedItems PasteSymLinks(ClipboardStore *clipboardStore, PCIDLIST_ABSOLUTE destination)
{
	wil::unique_cotaskmem_string destinationPath;
	HRESULT hr = SHGetNameFromIDList(destination, SIGDN_FILESYSPATH, &destinationPath);

	if (FAILED(hr))
	{
		return {};
	}

	auto pastedItems = PasteLinksOfType(clipboardStore, destinationPath.get(), LinkType::SymLink);

	auto itr = std::find_if(pastedItems.begin(), pastedItems.end(),
		[](const auto &pastedItem)
		{
			return pastedItem.error
				== std::error_code(ERROR_PRIVILEGE_NOT_HELD, std::system_category());
		});

	if (itr == pastedItems.end())
	{
		// If none of the symlink operations failed because of insufficient privileges, it indicates
		// that either this process is elevated, or developer mode is enabled. In either case,
		// there's no need to retry the operations in an elevated process.
		// Note that this doesn't necessarily indicate that any of the symlink operations actually
		// succeeded, only that they didn't fail because symlink creation is blocked.
		return pastedItems;
	}

	// If at least one symlink operation failed due to insufficient privileges, it's assumed they
	// all failed for that reason. In which case, the operation needs to be retried in an elevated
	// process.
	return PasteSymLinksViaElevatedProcess(destinationPath.get());
}

PastedItems PasteSymLinksToPath(ClipboardStore *clipboardStore, const std::wstring &destination)
{
	return PasteLinksOfType(clipboardStore, destination, LinkType::SymLink);
}

}
