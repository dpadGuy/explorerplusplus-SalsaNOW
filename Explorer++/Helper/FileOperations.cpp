// Copyright (C) Explorer++ Project
// SPDX-License-Identifier: GPL-3.0-only
// See LICENSE in the top level directory

#include "stdafx.h"
#include "FileOperations.h"
#include "ClipboardStore.h"
#include "DataObjectImpl.h"
#include "DragDropHelper.h"
#include "DriveInfo.h"
#include "Helper.h"
#include "ShellHelper.h"
#include "StringHelper.h"
#include <wil/com.h>
#include <Shlwapi.h>
#include <filesystem>
#include <list>
#include <sstream>

BOOL GetFileClusterSize(const std::wstring &strFilename, PLARGE_INTEGER lpRealFileSize);

namespace
{

std::vector<std::wstring> GetFilesystemPaths(const std::vector<PCIDLIST_ABSOLUTE> &pidls);

}

HRESULT FileOperations::RenameFile(IShellItem *item, const std::wstring &newName)
{
	wil::unique_cotaskmem_string path;
	RETURN_IF_FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path));

	return RunShellFileOperation(nullptr, FO_RENAME, { path.get() }, &newName,
		FOF_ALLOWUNDO | FOF_SILENT | FOF_NOCONFIRMATION);
}

HRESULT FileOperations::DeleteFiles(HWND hwnd, const std::vector<PCIDLIST_ABSOLUTE> &pidls,
	bool permanent, bool silent)
{
	auto paths = GetFilesystemPaths(pidls);

	if (paths.empty())
	{
		return E_FAIL;
	}

	FILEOP_FLAGS flags = 0;

	if (!permanent)
	{
		flags |= FOF_ALLOWUNDO;
	}

	if (silent)
	{
		flags |= FOF_SILENT | FOF_NOCONFIRMATION | FOF_NOERRORUI;
	}

	return RunShellFileOperation(hwnd, FO_DELETE, paths, nullptr, flags);
}

HRESULT FileOperations::CopyFilesToFolder(HWND hOwner, const std::wstring &strTitle,
	std::vector<PCIDLIST_ABSOLUTE> &pidls, TransferAction action)
{
	unique_pidl_absolute pidl;
	BOOL bRes = CreateBrowseDialog(hOwner, strTitle, wil::out_param(pidl));

	if (!bRes)
	{
		return E_FAIL;
	}

	wil::com_ptr_nothrow<IShellItem> destinationFolder;
	HRESULT hr = SHCreateItemFromIDList(pidl.get(), IID_PPV_ARGS(&destinationFolder));

	if (FAILED(hr))
	{
		return E_FAIL;
	}

	hr = CopyFiles(hOwner, destinationFolder.get(), pidls, action);

	return hr;
}

HRESULT FileOperations::CopyFiles(HWND hwnd, IShellItem *destinationFolder,
	std::vector<PCIDLIST_ABSOLUTE> &pidls, TransferAction action)
{
	wil::unique_cotaskmem_string destinationPath;
	RETURN_IF_FAILED(destinationFolder->GetDisplayName(SIGDN_FILESYSPATH, &destinationPath));

	auto paths = GetFilesystemPaths(pidls);

	if (paths.empty())
	{
		return E_FAIL;
	}

	std::wstring destination(destinationPath.get());
	return RunShellFileOperation(hwnd, action == TransferAction::Move ? FO_MOVE : FO_COPY, paths,
		&destination, FOF_ALLOWUNDO);
}

TCHAR *FileOperations::BuildFilenameList(const std::list<std::wstring> &FilenameList)
{
	TCHAR *pszFilenames = nullptr;
	int iTotalSize = 0;

	for (const auto &filename : FilenameList)
	{
		pszFilenames = reinterpret_cast<TCHAR *>(
			realloc(pszFilenames, (iTotalSize + filename.size() + 1) * sizeof(TCHAR)));
		memcpy(pszFilenames + iTotalSize, filename.c_str(), (filename.size() + 1) * sizeof(TCHAR));
		iTotalSize += static_cast<int>(filename.size() + 1);
	}

	/* The list of strings must end with a second
	terminating NULL character, so add it now. */
	pszFilenames =
		reinterpret_cast<TCHAR *>(realloc(pszFilenames, (iTotalSize + 1) * sizeof(TCHAR)));
	pszFilenames[iTotalSize] = '\0';

	/* Note that it is up to the caller to free this. */
	return pszFilenames;
}

// Creates a new folder. A numeric suffix is added when that name already exists, which is what
// IFileOperation used to do.
HRESULT FileOperations::CreateNewFolder(IShellItem *destinationFolder,
	const std::wstring &newFolderName, IFileOperationProgressSink *progressSink)
{
	wil::unique_cotaskmem_string destinationPath;
	RETURN_IF_FAILED(destinationFolder->GetDisplayName(SIGDN_FILESYSPATH, &destinationPath));

	std::filesystem::path parent(destinationPath.get());
	std::filesystem::path folderPath = parent / newFolderName;

	if (std::filesystem::exists(folderPath))
	{
		bool foundName = false;

		for (int suffix = 2; suffix < 10000; suffix++)
		{
			folderPath = parent / (newFolderName + L" (" + std::to_wstring(suffix) + L")");

			if (!std::filesystem::exists(folderPath))
			{
				foundName = true;
				break;
			}
		}

		if (!foundName)
		{
			return E_FAIL;
		}
	}

	if (!CreateDirectory(folderPath.c_str(), nullptr))
	{
		return HRESULT_FROM_WIN32(GetLastError());
	}

	if (progressSink != nullptr)
	{
		wil::com_ptr_nothrow<IShellItem> newItem;
		HRESULT hr = SHCreateItemFromParsingName(folderPath.c_str(), nullptr, IID_PPV_ARGS(&newItem));

		if (SUCCEEDED(hr))
		{
			progressSink->PostNewItem(0, destinationFolder, folderPath.filename().c_str(), nullptr,
				FILE_ATTRIBUTE_DIRECTORY, S_OK, newItem.get());
		}
	}

	return S_OK;
}

BOOL FileOperations::SaveDirectoryListing(const std::wstring &strDirectory,
	const std::wstring &strFilename)
{
	std::wstring strContents = _T("Directory\r\n---------\r\n") + strDirectory + _T("\r\n\r\n");

	SYSTEMTIME st;
	FILETIME ft;
	FILETIME lft;
	GetLocalTime(&st);
	SystemTimeToFileTime(&st, &ft);
	LocalFileTimeToFileTime(&ft, &lft);

	TCHAR szTime[128];
	CreateFileTimeString(&lft, szTime, std::size(szTime), FALSE);
	strContents += _T("Date\r\n----\r\n") + std::wstring(szTime) + _T("\r\n\r\n");

	std::wstring strSearch = strDirectory + _T("\\*");

	WIN32_FIND_DATA wfd;
	HANDLE hFirstFile = FindFirstFile(strSearch.c_str(), &wfd);

	std::list<std::wstring> folderList;
	std::list<std::wstring> fileList;
	ULARGE_INTEGER ulTotalSize;

	ulTotalSize.QuadPart = 0;

	if (hFirstFile != INVALID_HANDLE_VALUE)
	{
		ULARGE_INTEGER ulFileSize;

		if (lstrcmpi(wfd.cFileName, _T(".")) != 0 && lstrcmpi(wfd.cFileName, _T("..")) != 0)
		{
			if ((wfd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == FILE_ATTRIBUTE_DIRECTORY)
			{
				folderList.emplace_back(wfd.cFileName);
			}
			else
			{
				fileList.emplace_back(wfd.cFileName);

				ulFileSize.LowPart = wfd.nFileSizeLow;
				ulFileSize.HighPart = wfd.nFileSizeHigh;

				ulTotalSize.QuadPart += ulFileSize.QuadPart;
			}
		}

		while (FindNextFile(hFirstFile, &wfd) != 0)
		{
			if (lstrcmpi(wfd.cFileName, _T(".")) != 0 && lstrcmpi(wfd.cFileName, _T("..")) != 0)
			{
				if ((wfd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == FILE_ATTRIBUTE_DIRECTORY)
				{
					folderList.emplace_back(wfd.cFileName);
				}
				else
				{
					fileList.emplace_back(wfd.cFileName);

					ulFileSize.LowPart = wfd.nFileSizeLow;
					ulFileSize.HighPart = wfd.nFileSizeHigh;

					ulTotalSize.QuadPart += ulFileSize.QuadPart;
				}
			}
		}

		FindClose(hFirstFile);
	}

	std::wstringstream ss;
	ss.imbue(std::locale(""));
	ss.precision(0);

	strContents += _T("Statistics\r\n----------\r\n");

	ss << std::fixed << folderList.size();
	strContents += _T("Number of folders: ") + ss.str() + std::wstring(_T("\r\n"));

	ss.str(_T(""));
	ss << std::fixed << fileList.size();
	strContents += _T("Number of files: ") + ss.str() + std::wstring(_T("\r\n"));

	auto totalSizeText = FormatSizeString(ulTotalSize.QuadPart);
	strContents += _T("Total size (not including subfolders): ") + totalSizeText + _T("\r\n");

	strContents += _T("\r\nFolders\r\n-------\r\n");

	for (const auto &folder : folderList)
	{
		strContents += folder + _T("\r\n");
	}

	strContents += _T("\r\nFiles\r\n-----\r\n");

	for (const auto &file : fileList)
	{
		strContents += file + _T("\r\n");
	}

	/* Remove the trailing newline. */
	strContents = strContents.substr(0, strContents.size() - 2);

	HANDLE hFile = CreateFile(strFilename.c_str(), FILE_WRITE_DATA, 0, nullptr, CREATE_ALWAYS,
		FILE_ATTRIBUTE_NORMAL, nullptr);

	if (hFile != INVALID_HANDLE_VALUE)
	{
		DWORD nBytesWritten;

		/* Write out the BOM for UTF-16 LE data.
		See http://en.wikipedia.org/wiki/Byte-order_mark */
		WriteFile(hFile, reinterpret_cast<LPCVOID>("\xFF\xFE"), 2, &nBytesWritten, nullptr);

		WriteFile(hFile, reinterpret_cast<LPCVOID>(strContents.c_str()),
			static_cast<DWORD>(strContents.size() * sizeof(WCHAR)), &nBytesWritten, nullptr);

		if (nBytesWritten == strContents.size())
		{
			return TRUE;
		}

		CloseHandle(hFile);
	}

	return FALSE;
}

HRESULT CopyFiles(ClipboardStore *clipboardStore, const std::vector<PidlAbsolute> &items,
	IDataObject **dataObjectOut)
{
	return CopyFilesToClipboard(clipboardStore, items, ClipboardAction::Copy, dataObjectOut);
}

HRESULT CutFiles(ClipboardStore *clipboardStore, const std::vector<PidlAbsolute> &items,
	IDataObject **dataObjectOut)
{
	return CopyFilesToClipboard(clipboardStore, items, ClipboardAction::Cut, dataObjectOut);
}

namespace
{

// Version 1.4.0 placed a plain CF_HDROP list on the clipboard. The shell data object used by later
// versions is created through a handler that restricted sessions (including GeForce Now) block by
// policy, which makes copy fail before a paste can start.
wil::com_ptr_nothrow<IDataObject> CreateFilesystemClipboardDataObject(
	const std::vector<std::wstring> &paths, DWORD effect)
{
	wil::com_ptr_nothrow<IDataObject> dataObject;
	HRESULT hr = CreateHDropDataObject(paths, &dataObject);

	if (FAILED(hr))
	{
		return nullptr;
	}

	hr = SetPreferredDropEffect(dataObject.get(), effect);

	if (FAILED(hr))
	{
		return nullptr;
	}

	return dataObject;
}

std::vector<std::wstring> GetFilesystemPaths(const std::vector<PCIDLIST_ABSOLUTE> &pidls)
{
	std::vector<std::wstring> paths;

	for (const auto &pidl : pidls)
	{
		wil::unique_cotaskmem_string path;
		HRESULT hr = SHGetNameFromIDList(pidl, SIGDN_FILESYSPATH, &path);

		if (SUCCEEDED(hr))
		{
			paths.emplace_back(path.get());
		}
	}

	return paths;
}

}

// Version 1.4.0 copied, moved, and deleted files with SHFileOperation. Later versions switched
// these actions to IFileOperation, which restricted sessions (including GeForce Now) block.
HRESULT FileOperations::RunShellFileOperation(HWND owner, UINT operation,
	const std::vector<std::wstring> &sources, const std::wstring *destination, FILEOP_FLAGS flags)
{
	if (sources.empty())
	{
		return E_INVALIDARG;
	}

	std::list<std::wstring> sourceList(sources.begin(), sources.end());
	std::unique_ptr<TCHAR, decltype(&free)> sourceBuffer(BuildFilenameList(sourceList), &free);

	if (!sourceBuffer)
	{
		return E_OUTOFMEMORY;
	}

	std::vector<wchar_t> destinationBuffer;

	if (destination != nullptr)
	{
		destinationBuffer.assign(destination->begin(), destination->end());
		destinationBuffer.push_back(L'\0');
		destinationBuffer.push_back(L'\0');
	}

	SHFILEOPSTRUCT fileOp = {};
	fileOp.hwnd = owner;
	fileOp.wFunc = operation;
	fileOp.pFrom = sourceBuffer.get();
	fileOp.pTo = destinationBuffer.empty() ? nullptr : destinationBuffer.data();
	fileOp.fFlags = flags;

	int result = SHFileOperation(&fileOp);

	if (fileOp.hNameMappings != nullptr)
	{
		SHFreeNameMappings(fileOp.hNameMappings);
	}

	if (fileOp.fAnyOperationsAborted)
	{
		return HRESULT_FROM_WIN32(ERROR_CANCELLED);
	}

	if (result != 0)
	{
		return E_FAIL;
	}

	return S_OK;
}

HRESULT CopyFilesToClipboard(ClipboardStore *clipboardStore, const std::vector<PidlAbsolute> &items,
	ClipboardAction action, IDataObject **dataObjectOut)
{
	std::vector<std::wstring> filesystemPaths;
	bool allItemsAreFilesystem = true;

	for (const auto &item : items)
	{
		wil::unique_cotaskmem_string path;
		HRESULT hr = SHGetNameFromIDList(item.Raw(), SIGDN_FILESYSPATH, &path);

		if (FAILED(hr))
		{
			allItemsAreFilesystem = false;
			break;
		}

		filesystemPaths.emplace_back(path.get());
	}

	DWORD effect =
		action == ClipboardAction::Cut ? DROPEFFECT_MOVE : (DROPEFFECT_COPY | DROPEFFECT_LINK);

	wil::com_ptr_nothrow<IDataObject> dataObject;

	if (allItemsAreFilesystem)
	{
		dataObject = CreateFilesystemClipboardDataObject(filesystemPaths, effect);

		if (!dataObject)
		{
			return E_FAIL;
		}
	}
	else
	{
		RETURN_IF_FAILED(CreateDataObjectForShellTransfer(items, &dataObject));
		RETURN_IF_FAILED(SetPreferredDropEffect(dataObject.get(), effect));
	}

	if (!clipboardStore->SetDataObject(dataObject.get()))
	{
		return E_FAIL;
	}

	*dataObjectOut = dataObject.detach();

	return S_OK;
}

HRESULT FileOperations::CreateLinkToFile(const std::wstring &strTargetFilename,
	const std::wstring &strLinkFilename, const std::wstring &strLinkDescription)
{
	IShellLink *pShellLink = nullptr;
	HRESULT hr =
		CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&pShellLink));

	if (SUCCEEDED(hr))
	{
		pShellLink->SetPath(strTargetFilename.c_str());
		pShellLink->SetDescription(strLinkDescription.c_str());

		IPersistFile *pPersistFile = nullptr;
		hr = pShellLink->QueryInterface(IID_PPV_ARGS(&pPersistFile));

		if (SUCCEEDED(hr))
		{
			pPersistFile->Save(strLinkFilename.c_str(), TRUE);
			pPersistFile->Release();
		}

		pShellLink->Release();
	}

	return hr;
}

HRESULT FileOperations::ResolveLink(HWND hwnd, DWORD fFlags, const TCHAR *szLinkFilename,
	TCHAR *szResolvedPath, int nBufferSize)
{
	SHFILEINFO shfi;
	DWORD_PTR dwRet = SHGetFileInfo(szLinkFilename, NULL, &shfi, sizeof(shfi), SHGFI_ATTRIBUTES);

	if (dwRet == 0 || !(shfi.dwAttributes & SFGAO_LINK))
	{
		return E_FAIL;
	}

	IShellLink *pShellLink = nullptr;
	HRESULT hr =
		CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&pShellLink));

	if (hr == S_OK)
	{
		IPersistFile *pPersistFile = nullptr;
		hr = pShellLink->QueryInterface(IID_PPV_ARGS(&pPersistFile));

		if (hr == S_OK)
		{
			hr = pPersistFile->Load(szLinkFilename, STGM_READ);

			if (hr == S_OK)
			{
				pShellLink->Resolve(hwnd, fFlags);

				TCHAR szResolvedPathInternal[MAX_PATH];
				pShellLink->GetPath(szResolvedPathInternal, std::size(szResolvedPathInternal),
					nullptr, SLGP_UNCPRIORITY);

				StringCchCopy(szResolvedPath, nBufferSize, szResolvedPathInternal);
			}

			pPersistFile->Release();
		}

		pShellLink->Release();
	}

	return hr;
}

BOOL FileOperations::CreateBrowseDialog(HWND hOwner, const std::wstring &strTitle,
	PIDLIST_ABSOLUTE *ppidl)
{
	TCHAR szDisplayName[MAX_PATH];

	BROWSEINFO bi;
	bi.hwndOwner = hOwner;
	bi.pidlRoot = nullptr;
	bi.pszDisplayName = szDisplayName;
	bi.lpszTitle = strTitle.c_str();
	bi.ulFlags = BIF_NEWDIALOGSTYLE;
	bi.lpfn = nullptr;
	*ppidl = SHBrowseForFolder(&bi);

	BOOL bSuccessful = (*ppidl != nullptr);

	return bSuccessful;
}

BOOL GetFileClusterSize(const std::wstring &strFilename, PLARGE_INTEGER lpRealFileSize)
{
	DWORD dwClusterSize;

	LARGE_INTEGER lFileSize;
	BOOL bRet = GetFileSizeEx(strFilename.c_str(), &lFileSize);

	if (!bRet)
	{
		return FALSE;
	}

	TCHAR szRoot[MAX_PATH];
	HRESULT hr = StringCchCopy(szRoot, std::size(szRoot), strFilename.c_str());

	if (FAILED(hr))
	{
		return FALSE;
	}

	bRet = PathStripToRoot(szRoot);

	if (!bRet)
	{
		return FALSE;
	}

	bRet = GetClusterSize(szRoot, &dwClusterSize);

	if (!bRet)
	{
		return FALSE;
	}

	if ((lFileSize.QuadPart % dwClusterSize) != 0)
	{
		/* The real size is the logical file size rounded up to the end of the
		nearest cluster. */
		lFileSize.QuadPart += dwClusterSize - (lFileSize.QuadPart % dwClusterSize);
	}

	*lpRealFileSize = lFileSize;

	return TRUE;
}

void FileOperations::DeleteFileSecurely(const std::wstring &strFilename,
	OverwriteMethod overwriteMethod)
{
	HANDLE hFile;
	WIN32_FIND_DATA wfd;
	HANDLE hFindFile;
	HCRYPTPROV hProv;
	LARGE_INTEGER lRealFileSize;
	BYTE pass1Data;
	BYTE pass2Data;
	BYTE pass3Data;
	DWORD nBytesWritten;
	BOOL bFolder;
	int i = 0;

	hFindFile = FindFirstFile(strFilename.c_str(), &wfd);

	if (hFindFile == INVALID_HANDLE_VALUE)
	{
		return;
	}

	bFolder = (wfd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == FILE_ATTRIBUTE_DIRECTORY;

	FindClose(hFindFile);

	if (bFolder)
	{
		return;
	}

	/* Determine the actual size of the file on disk
	(i.e. how many clusters it is allocated). */
	GetFileClusterSize(strFilename, &lRealFileSize);

	/* Open the file, block any sharing mode, to stop the file
	been opened while it is overwritten. */
	hFile =
		CreateFile(strFilename.c_str(), FILE_WRITE_DATA, 0, nullptr, OPEN_EXISTING, NULL, nullptr);

	if (hFile == INVALID_HANDLE_VALUE)
	{
		return;
	}

	/* Extend the file out to the end of its last sector. */
	SetFilePointerEx(hFile, lRealFileSize, nullptr, FILE_BEGIN);
	SetEndOfFile(hFile);

	/* Start at the beginning of the file, and
	write in the first-pass data, 0x00 over
	the length of the whole file. */
	SetFilePointer(hFile, 0, nullptr, FILE_BEGIN);
	pass1Data = 0x00;

	for (i = 0; i < lRealFileSize.QuadPart; i++)
	{
		WriteFile(hFile, (LPVOID) &pass1Data, 1, &nBytesWritten, nullptr);
	}

	if (overwriteMethod == OverwriteMethod::ThreePass)
	{
		/* Start at the beginning of the file, and
		write in the second-pass data, 0xFF over
		the length of the whole file. */
		SetFilePointer(hFile, 0, nullptr, FILE_BEGIN);
		pass2Data = 0xFF;

		for (i = 0; i < lRealFileSize.QuadPart; i++)
		{
			WriteFile(hFile, (LPVOID) &pass2Data, 1, &nBytesWritten, nullptr);
		}

		SetFilePointer(hFile, 0, nullptr, FILE_BEGIN);

		CryptAcquireContext(&hProv, _T("SecureDelete"), nullptr, PROV_RSA_AES, CRYPT_NEWKEYSET);

		for (i = 0; i < lRealFileSize.QuadPart; i++)
		{
			CryptGenRandom(hProv, 1, (LPBYTE) &pass3Data);
			WriteFile(hFile, (LPVOID) &pass3Data, 1, &nBytesWritten, nullptr);
		}

		CryptAcquireContext(&hProv, _T("SecureDelete"), nullptr, PROV_RSA_AES, CRYPT_DELETEKEYSET);
	}

	FlushFileBuffers(hFile);

	CloseHandle(hFile);

	DeleteFile(strFilename.c_str());
}
