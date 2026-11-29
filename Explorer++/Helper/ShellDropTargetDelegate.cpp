// Copyright (C) Explorer++ Project
// SPDX-License-Identifier: GPL-3.0-only
// See LICENSE in the top level directory

#include "stdafx.h"
#include "ShellDropTargetDelegate.h"
#include "DataExchangeHelper.h"
#include "DragDropHelper.h"
#include "FileOperations.h"
#include "ShellHelper.h"
#include <wil/resource.h>
#include <filesystem>

namespace
{

// OLE drag-and-drop reports the Alt key with the same value as MK_XBUTTON1.
constexpr DWORD DragDropAltKey = 0x0020;

bool IsFilesystemPidl(PCIDLIST_ABSOLUTE pidl)
{
	SFGAOF attributes = SFGAO_FILESYSTEM;
	HRESULT hr = GetItemAttributes(pidl, &attributes);

	if (FAILED(hr))
	{
		return false;
	}

	return WI_IsFlagSet(attributes, SFGAO_FILESYSTEM);
}

bool HasVirtualFileDescriptor(IDataObject *dataObject)
{
	auto descriptorFormat =
		static_cast<CLIPFORMAT>(RegisterClipboardFormat(CFSTR_FILEDESCRIPTORW));
	FORMATETC wideDescriptor = { descriptorFormat, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };

	if (dataObject->QueryGetData(&wideDescriptor) == S_OK)
	{
		return true;
	}

	descriptorFormat = static_cast<CLIPFORMAT>(RegisterClipboardFormat(CFSTR_FILEDESCRIPTORA));
	FORMATETC ansiDescriptor = { descriptorFormat, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
	return dataObject->QueryGetData(&ansiDescriptor) == S_OK;
}

bool IsSafeArchiveRelativePath(const std::wstring &relativeName)
{
	if (relativeName.empty() || relativeName.find(L':') != std::wstring::npos)
	{
		return false;
	}

	if (relativeName.front() == L'\\' || relativeName.front() == L'/')
	{
		return false;
	}

	std::filesystem::path relative(relativeName);

	for (const auto &part : relative)
	{
		if (part == L".." || part.empty())
		{
			return false;
		}
	}

	return true;
}

bool CreateParentDirectories(const std::filesystem::path &filePath)
{
	std::error_code error;
	std::filesystem::create_directories(filePath.parent_path(), error);
	return !error;
}

bool WriteStreamToFile(IStream *stream, const std::filesystem::path &filePath)
{
	if (!CreateParentDirectories(filePath))
	{
		return false;
	}

	HANDLE file = CreateFile(filePath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
		FILE_ATTRIBUTE_NORMAL, nullptr);

	if (file == INVALID_HANDLE_VALUE)
	{
		return false;
	}

	std::vector<BYTE> buffer(64 * 1024);
	bool succeeded = true;

	for (;;)
	{
		ULONG bytesRead = 0;
		HRESULT hr = stream->Read(buffer.data(), static_cast<ULONG>(buffer.size()), &bytesRead);

		if (bytesRead > 0)
		{
			DWORD bytesWritten = 0;

			if (!WriteFile(file, buffer.data(), bytesRead, &bytesWritten, nullptr)
				|| bytesWritten != bytesRead)
			{
				succeeded = false;
				break;
			}
		}

		if (FAILED(hr) || bytesRead == 0 || hr == S_FALSE)
		{
			if (FAILED(hr))
			{
				succeeded = false;
			}

			break;
		}
	}

	CloseHandle(file);
	return succeeded;
}

bool ExtractFileContents(IDataObject *dataObject, LONG index, const std::filesystem::path &filePath)
{
	auto contentsFormat = static_cast<CLIPFORMAT>(RegisterClipboardFormat(CFSTR_FILECONTENTS));
	FORMATETC streamFormat = { contentsFormat, nullptr, DVASPECT_CONTENT, index, TYMED_ISTREAM };
	wil::unique_stg_medium storage;

	if (SUCCEEDED(dataObject->GetData(&streamFormat, &storage)) && storage.tymed == TYMED_ISTREAM
		&& storage.pstm != nullptr)
	{
		return WriteStreamToFile(storage.pstm, filePath);
	}

	FORMATETC globalFormat = { contentsFormat, nullptr, DVASPECT_CONTENT, index, TYMED_HGLOBAL };
	storage.reset();

	if (FAILED(dataObject->GetData(&globalFormat, &storage)) || storage.hGlobal == nullptr)
	{
		return false;
	}

	wil::unique_hglobal_locked memory(storage.hGlobal);

	if (!memory)
	{
		return false;
	}

	if (!CreateParentDirectories(filePath))
	{
		return false;
	}

	HANDLE file = CreateFile(filePath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
		FILE_ATTRIBUTE_NORMAL, nullptr);

	if (file == INVALID_HANDLE_VALUE)
	{
		return false;
	}

	auto size = static_cast<DWORD>(GlobalSize(storage.hGlobal));
	DWORD bytesWritten = 0;
	BOOL written = WriteFile(file, memory.get(), size, &bytesWritten, nullptr);
	CloseHandle(file);
	return written && bytesWritten == size;
}

bool ExtractVirtualFiles(IDataObject *dataObject, const std::wstring &destinationDirectory)
{
	auto descriptorFormat =
		static_cast<CLIPFORMAT>(RegisterClipboardFormat(CFSTR_FILEDESCRIPTORW));
	FORMATETC descriptor = { descriptorFormat, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
	wil::unique_stg_medium storage;
	HRESULT hr = dataObject->GetData(&descriptor, &storage);

	if (FAILED(hr))
	{
		return false;
	}

	wil::unique_hglobal_locked memory(storage.hGlobal);
	auto *group = static_cast<FILEGROUPDESCRIPTORW *>(memory.get());

	if (group == nullptr || group->cItems == 0)
	{
		return false;
	}

	std::filesystem::path root(destinationDirectory);
	bool extractedAny = false;

	for (UINT index = 0; index < group->cItems; index++)
	{
		const FILEDESCRIPTORW &file = group->fgd[index];
		std::wstring relativeName = file.cFileName;

		while (!relativeName.empty()
			&& (relativeName.back() == L'\\' || relativeName.back() == L'/'))
		{
			relativeName.pop_back();
		}

		if (!IsSafeArchiveRelativePath(relativeName))
		{
			continue;
		}

		std::filesystem::path relative(relativeName);
		std::filesystem::path target = root / relative;
		bool isDirectory = WI_IsFlagSet(file.dwFlags, FD_ATTRIBUTES)
			&& WI_IsFlagSet(file.dwFileAttributes, FILE_ATTRIBUTE_DIRECTORY);

		if (isDirectory)
		{
			std::error_code error;
			std::filesystem::create_directories(target, error);
			extractedAny = extractedAny || !error;
			continue;
		}

		if (ExtractFileContents(dataObject, static_cast<LONG>(index), target))
		{
			extractedAny = true;
		}
	}

	return extractedAny;
}

std::optional<std::vector<std::wstring>> ReadHDropPaths(IDataObject *dataObject)
{
	FORMATETC format = { CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
	wil::unique_stg_medium storage;

	if (FAILED(dataObject->GetData(&format, &storage)))
	{
		return std::nullopt;
	}

	return ReadHDropDataFromGlobal(storage.hGlobal);
}

std::wstring TrimTrailingSeparators(std::wstring path)
{
	while (path.size() > 3 && (path.back() == L'\\' || path.back() == L'/'))
	{
		path.pop_back();
	}

	return path;
}

// 7-Zip names its drag temp directory "7zE" plus eight hex digits.
bool Is7ZipTempDirectoryName(const std::wstring &name)
{
	if (name.size() != 11 || name.compare(0, 3, L"7zE") != 0)
	{
		return false;
	}

	for (size_t index = 3; index < name.size(); index++)
	{
		wchar_t character = name[index];
		bool hexDigit = (character >= L'0' && character <= L'9')
			|| (character >= L'A' && character <= L'F')
			|| (character >= L'a' && character <= L'f');

		if (!hexDigit)
		{
			return false;
		}
	}

	return true;
}

std::optional<std::wstring> GetTempDirectory()
{
	wchar_t buffer[MAX_PATH + 1];
	DWORD length = GetTempPath(std::size(buffer), buffer);

	if (length == 0 || length >= std::size(buffer))
	{
		return std::nullopt;
	}

	return TrimTrailingSeparators(std::wstring(buffer, length));
}

// While the mouse button is down, 7-Zip's CF_HDROP contains only its empty temp directory.
// After the button is released it extracts, then returns the archive item paths. A drop that
// still receives the temp directory itself must copy the extracted children, never the temp
// folder (that is the empty "7zE…" folder left in the destination).
std::vector<std::wstring> Replace7ZipTempRoots(const std::vector<std::wstring> &paths)
{
	auto tempDirectory = GetTempDirectory();

	if (!tempDirectory)
	{
		return paths;
	}

	std::vector<std::wstring> resolved;

	for (const auto &source : paths)
	{
		std::wstring path = TrimTrailingSeparators(source);
		std::filesystem::path filePath(path);
		bool isTempRoot = Is7ZipTempDirectoryName(filePath.filename().wstring())
			&& lstrcmpi(filePath.parent_path().c_str(), tempDirectory->c_str()) == 0;

		if (!isTempRoot)
		{
			resolved.push_back(path);
			continue;
		}

		std::error_code error;

		for (const auto &child : std::filesystem::directory_iterator(filePath, error))
		{
			resolved.push_back(child.path().wstring());
		}
	}

	return resolved;
}

std::vector<std::wstring> GetPathsForDrop(IDataObject *dataObject,
	const std::optional<std::vector<std::wstring>> &pathsFromDragEnter)
{
	std::vector<std::wstring> paths;

	// Drop() runs after 7-Zip has switched from the temp-directory list to the extracted names
	// and performed the extract inside this GetData call.
	if (auto freshPaths = ReadHDropPaths(dataObject); freshPaths && !freshPaths->empty())
	{
		paths = std::move(*freshPaths);
	}
	else if (pathsFromDragEnter)
	{
		paths = *pathsFromDragEnter;
	}

	return Replace7ZipTempRoots(paths);
}

// Same rules as Explorer++ 1.4.0: Ctrl copies, Shift moves, Ctrl+Shift or Alt creates a shortcut,
// and a plain drop moves on the same drive and copies across drives.
DWORD DetermineDragEffect(DWORD keyState, DWORD allowedEffects, bool sameDrive)
{
	if ((((keyState & MK_CONTROL) == MK_CONTROL && (keyState & MK_SHIFT) == MK_SHIFT)
			|| (keyState & DragDropAltKey) == DragDropAltKey)
		&& WI_IsFlagSet(allowedEffects, DROPEFFECT_LINK))
	{
		return DROPEFFECT_LINK;
	}

	if ((keyState & MK_SHIFT) == MK_SHIFT && WI_IsFlagSet(allowedEffects, DROPEFFECT_MOVE))
	{
		return DROPEFFECT_MOVE;
	}

	if ((keyState & MK_CONTROL) == MK_CONTROL && WI_IsFlagSet(allowedEffects, DROPEFFECT_COPY))
	{
		return DROPEFFECT_COPY;
	}

	if (sameDrive && WI_IsFlagSet(allowedEffects, DROPEFFECT_MOVE))
	{
		return DROPEFFECT_MOVE;
	}

	if (WI_IsFlagSet(allowedEffects, DROPEFFECT_COPY))
	{
		return DROPEFFECT_COPY;
	}

	if (WI_IsFlagSet(allowedEffects, DROPEFFECT_MOVE))
	{
		return DROPEFFECT_MOVE;
	}

	if (WI_IsFlagSet(allowedEffects, DROPEFFECT_LINK))
	{
		return DROPEFFECT_LINK;
	}

	return DROPEFFECT_NONE;
}

bool SourcesAndDestinationAreOnSameDrive(const std::vector<std::wstring> &sources,
	const std::wstring &destination)
{
	if (sources.empty())
	{
		return false;
	}

	int sourceDrive = PathGetDriveNumber(sources.front().c_str());
	int destinationDrive = PathGetDriveNumber(destination.c_str());
	return sourceDrive != -1 && sourceDrive == destinationDrive;
}

bool ShouldRenameOnCollision(const std::vector<std::wstring> &sources,
	const std::wstring &destination)
{
	for (const auto &source : sources)
	{
		auto parent = std::filesystem::path(source).parent_path().wstring();

		if (lstrcmpi(parent.c_str(), destination.c_str()) == 0)
		{
			return true;
		}
	}

	return false;
}

void CreateShortcuts(const std::vector<std::wstring> &sources, const std::wstring &destination)
{
	for (const auto &source : sources)
	{
		auto linkPath = std::filesystem::path(destination)
			/ std::filesystem::path(source).filename().replace_extension(L".lnk");
		int suffix = 2;

		while (std::filesystem::exists(linkPath) && suffix < 10000)
		{
			auto name = std::filesystem::path(source).stem().wstring();
			linkPath = std::filesystem::path(destination)
				/ (name + L" (" + std::to_wstring(suffix) + L").lnk");
			suffix++;
		}

		FileOperations::CreateLinkToFile(source, linkPath.wstring(), L"");
	}
}

DWORD ShowRightClickDropMenu(const POINT &pt)
{
	wil::unique_hmenu menu(CreatePopupMenu());

	if (!menu)
	{
		return DROPEFFECT_NONE;
	}

	AppendMenu(menu.get(), MF_STRING, 1, L"Copy here");
	AppendMenu(menu.get(), MF_STRING, 2, L"Move here");
	AppendMenu(menu.get(), MF_STRING, 3, L"Create shortcuts here");
	AppendMenu(menu.get(), MF_SEPARATOR, 0, nullptr);
	AppendMenu(menu.get(), MF_STRING, 4, L"Cancel");

	HWND owner = WindowFromPoint(pt);

	if (owner == nullptr)
	{
		owner = GetForegroundWindow();
	}

	int command = TrackPopupMenu(menu.get(), TPM_RETURNCMD | TPM_LEFTALIGN | TPM_RIGHTBUTTON, pt.x,
		pt.y, 0, owner, nullptr);

	switch (command)
	{
	case 1:
		return DROPEFFECT_COPY;

	case 2:
		return DROPEFFECT_MOVE;

	case 3:
		return DROPEFFECT_LINK;

	default:
		return DROPEFFECT_NONE;
	}
}

}

template <typename DropTargetItemIdentifierType>
ShellDropTargetDelegate<DropTargetItemIdentifierType>::ShellDropTargetDelegate() :
	m_currentDropObject(nullptr),
	m_previousKeyState(0)
{
}

template <typename DropTargetItemIdentifierType>
DWORD ShellDropTargetDelegate<DropTargetItemIdentifierType>::DragEnter(IDataObject *dataObject,
	DWORD keyState, POINT pt, DWORD effect)
{
	if (WI_IsFlagSet(keyState, MK_RBUTTON))
	{
		m_dropType = DropType::RightClick;
	}
	else
	{
		m_dropType = DropType::LeftClick;
	}

	m_currentDropObject = dataObject;

	// Archive tools that provide file descriptors are extracted on drop. 7-Zip does not: its
	// CF_HDROP is only the empty temp directory until the mouse button is released, so that list
	// is read again inside Drop().
	m_virtualFileDrop = HasVirtualFileDescriptor(dataObject);
	m_draggedFilesystemPaths.reset();

	if (!m_virtualFileDrop)
	{
		auto paths = ReadHDropPaths(dataObject);

		if (paths && !paths->empty())
		{
			m_draggedFilesystemPaths = std::move(*paths);
		}
	}

	return OnDragInWindow(dataObject, keyState, pt, effect);
}

template <typename DropTargetItemIdentifierType>
DWORD ShellDropTargetDelegate<DropTargetItemIdentifierType>::DragOver(DWORD keyState, POINT pt,
	DWORD effect)
{
	CHECK(m_currentDropObject);
	return OnDragInWindow(m_currentDropObject, keyState, pt, effect);
}

template <typename DropTargetItemIdentifierType>
void ShellDropTargetDelegate<DropTargetItemIdentifierType>::DragLeave()
{
	if (m_previousTargetInfo && m_previousTargetInfo->dropTarget
		&& m_previousTargetInfo->dropTargetInitialised)
	{
		m_previousTargetInfo->dropTarget->DragLeave();
		m_previousTargetInfo.reset();
	}

	ResetDropState();
}

template <typename DropTargetItemIdentifierType>
DWORD ShellDropTargetDelegate<DropTargetItemIdentifierType>::Drop(IDataObject *dataObject,
	DWORD keyState, POINT pt, DWORD effect)
{
	auto targetItem = GetDropTargetItem(pt);
	DWORD targetEffect =
		PerformDrop(targetItem, dataObject, m_previousKeyState, keyState, pt, effect);

	ResetDropState();

	return targetEffect;
}

template <typename DropTargetItemIdentifierType>
DWORD ShellDropTargetDelegate<DropTargetItemIdentifierType>::OnDragInWindow(IDataObject *dataObject,
	DWORD keyState, POINT pt, DWORD effect)
{
	auto targetItem = GetDropTargetItem(pt);
	DWORD targetEffect = GetDropEffect(targetItem, dataObject, keyState, pt, effect);

	UpdateUiForDrop(targetItem, pt);

	m_previousKeyState = keyState;

	return targetEffect;
}

template <typename DropTargetItemIdentifierType>
DWORD ShellDropTargetDelegate<DropTargetItemIdentifierType>::GetDropEffect(
	DropTargetItemIdentifierType targetItem, IDataObject *dataObject, DWORD keyState, POINT pt,
	DWORD allowedEffects)
{
	if (m_previousTargetInfo && m_previousTargetInfo->item != targetItem
		&& m_previousTargetInfo->dropTarget && m_previousTargetInfo->dropTargetInitialised)
	{
		m_previousTargetInfo->dropTarget->DragLeave();
		m_previousTargetInfo.reset();
	}

	auto targetPidl = GetPidlForTargetItem(targetItem);

	if (m_virtualFileDrop && targetPidl && IsFilesystemPidl(targetPidl.get()))
	{
		m_previousTargetInfo = { targetItem, nullptr, false };

		if (WI_IsFlagSet(allowedEffects, DROPEFFECT_COPY))
		{
			return DROPEFFECT_COPY;
		}

		return DROPEFFECT_NONE;
	}

	if (m_draggedFilesystemPaths && targetPidl && IsFilesystemPidl(targetPidl.get()))
	{
		wil::unique_cotaskmem_string destinationPath;
		HRESULT hr = SHGetNameFromIDList(targetPidl.get(), SIGDN_FILESYSPATH, &destinationPath);

		if (SUCCEEDED(hr))
		{
			bool sameDrive = SourcesAndDestinationAreOnSameDrive(*m_draggedFilesystemPaths,
				destinationPath.get());
			DWORD targetEffect = DetermineDragEffect(keyState, allowedEffects, sameDrive);

			if (IsTargetSourceOfDrop(targetItem) && WI_IsFlagClear(keyState, MK_SHIFT)
				&& WI_IsFlagClear(keyState, MK_CONTROL) && WI_IsFlagClear(keyState, DragDropAltKey))
			{
				targetEffect = DROPEFFECT_NONE;
			}

			m_previousTargetInfo = { targetItem, nullptr, false };
			return targetEffect;
		}
	}

	auto dropTargetInfo = GetDropTargetInfoForItem(targetItem);
	m_previousTargetInfo = dropTargetInfo;

	if (!dropTargetInfo.dropTarget)
	{
		return DROPEFFECT_NONE;
	}

	DWORD targetEffect = allowedEffects;
	HRESULT hr;

	if (dropTargetInfo.dropTargetInitialised)
	{
		hr = dropTargetInfo.dropTarget->DragOver(keyState, { pt.x, pt.y }, &targetEffect);
	}
	else
	{
		hr = dropTargetInfo.dropTarget->DragEnter(dataObject, keyState, { pt.x, pt.y },
			&targetEffect);
	}

	if (FAILED(hr))
	{
		return DROPEFFECT_NONE;
	}

	// Note that MK_XBUTTON1 corresponds to the ALT key.
	if (IsTargetSourceOfDrop(targetItem) && WI_IsFlagClear(keyState, MK_SHIFT)
		&& WI_IsFlagClear(keyState, MK_CONTROL) && WI_IsFlagClear(keyState, MK_XBUTTON1))
	{
		SetDropDescription(dataObject, DROPIMAGE_NOIMAGE, L"", L"");
	}

	m_previousTargetInfo->dropTargetInitialised = true;

	return targetEffect;
}

template <typename DropTargetItemIdentifierType>
typename ShellDropTargetDelegate<DropTargetItemIdentifierType>::DropTargetInfo
	ShellDropTargetDelegate<DropTargetItemIdentifierType>::GetDropTargetInfoForItem(
		DropTargetItemIdentifierType targetItem)
{
	if (m_previousTargetInfo && targetItem == m_previousTargetInfo->item)
	{
		return *m_previousTargetInfo;
	}

	auto pidl = GetPidlForTargetItem(targetItem);

	if (!pidl)
	{
		return { targetItem, nullptr, false };
	}

	auto dropTarget = GetDropTargetForPidl(pidl.get());
	return { targetItem, dropTarget, false };
}

template <typename DropTargetItemIdentifierType>
wil::com_ptr_nothrow<IDropTarget> ShellDropTargetDelegate<
	DropTargetItemIdentifierType>::GetDropTargetForPidl(PCIDLIST_ABSOLUTE pidl)
{
	wil::com_ptr_nothrow<IDropTarget> dropTarget;
	HRESULT hr = GetDropTargetWithSite(pidl, GetSiteForTargetItem(pidl), dropTarget);

	if (FAILED(hr))
	{
		return nullptr;
	}

	return dropTarget;
}

template <typename DropTargetItemIdentifierType>
DWORD ShellDropTargetDelegate<DropTargetItemIdentifierType>::PerformDrop(
	DropTargetItemIdentifierType targetItem, IDataObject *dataObject, DWORD previousKeyState,
	DWORD keyState, POINT pt, DWORD allowedEffects)
{
	auto targetPidl = GetPidlForTargetItem(targetItem);

	if (m_virtualFileDrop && targetPidl && IsFilesystemPidl(targetPidl.get()))
	{
		wil::unique_cotaskmem_string destinationPath;
		HRESULT hr = SHGetNameFromIDList(targetPidl.get(), SIGDN_FILESYSPATH, &destinationPath);

		if (FAILED(hr))
		{
			return DROPEFFECT_NONE;
		}

		if (!ExtractVirtualFiles(dataObject, destinationPath.get()))
		{
			return DROPEFFECT_NONE;
		}

		return DROPEFFECT_COPY;
	}

	if (m_draggedFilesystemPaths && targetPidl && IsFilesystemPidl(targetPidl.get()))
	{
		if (m_dropType == DropType::LeftClick && IsTargetSourceOfDrop(targetItem)
			&& WI_IsFlagClear(keyState, MK_SHIFT) && WI_IsFlagClear(keyState, MK_CONTROL)
			&& WI_IsFlagClear(keyState, DragDropAltKey))
		{
			return DROPEFFECT_NONE;
		}

		wil::unique_cotaskmem_string destinationPath;
		HRESULT hr = SHGetNameFromIDList(targetPidl.get(), SIGDN_FILESYSPATH, &destinationPath);

		if (FAILED(hr))
		{
			return DROPEFFECT_NONE;
		}

		std::vector<std::wstring> paths = GetPathsForDrop(dataObject, m_draggedFilesystemPaths);

		if (paths.empty())
		{
			return DROPEFFECT_NONE;
		}

		std::wstring destination(destinationPath.get());
		bool sameDrive = SourcesAndDestinationAreOnSameDrive(paths, destination);
		DWORD targetEffect = m_dropType == DropType::RightClick
			? ShowRightClickDropMenu(pt)
			: DetermineDragEffect(keyState, allowedEffects, sameDrive);

		if (targetEffect == DROPEFFECT_NONE)
		{
			return DROPEFFECT_NONE;
		}

		if (targetEffect == DROPEFFECT_LINK)
		{
			CreateShortcuts(paths, destination);
			return DROPEFFECT_LINK;
		}

		FILEOP_FLAGS flags = FOF_ALLOWUNDO;

		if (ShouldRenameOnCollision(paths, destination))
		{
			flags |= FOF_RENAMEONCOLLISION;
		}

		HWND owner = WindowFromPoint(pt);
		hr = FileOperations::RunShellFileOperation(owner,
			targetEffect == DROPEFFECT_MOVE ? FO_MOVE : FO_COPY, paths, &destination, flags);

		return SUCCEEDED(hr) ? targetEffect : DROPEFFECT_NONE;
	}

	auto dropTargetInfo = GetDropTargetInfoForItem(targetItem);

	if (!dropTargetInfo.dropTarget)
	{
		return DROPEFFECT_NONE;
	}

	if (m_dropType == DropType::LeftClick && IsTargetSourceOfDrop(targetItem)
		&& WI_IsFlagClear(keyState, MK_SHIFT) && WI_IsFlagClear(keyState, MK_CONTROL)
		&& WI_IsFlagClear(keyState, MK_XBUTTON1))
	{
		// The drag was started in the current window and the target is the folder represented by
		// that window.
		return DROPEFFECT_NONE;
	}

	DWORD targetEffect;
	HRESULT hr;

	if (!dropTargetInfo.dropTargetInitialised)
	{
		// Note that the key state provided to this method is used to determine whether this is a
		// left-click or right-click drag. When the Drop() method is called, the mouse button that
		// originally started the drag wouldn't be down, so passing the final key state to this
		// method would mean it wouldn't be able to properly detect a left-click/right-click drag.
		// Therefore, the key state here is the state that was in effect right before the drop. At
		// that point, the mouse button that started the drag will have still been down.
		targetEffect = allowedEffects;
		hr = dropTargetInfo.dropTarget->DragEnter(dataObject, previousKeyState, { pt.x, pt.y },
			&targetEffect);

		if (FAILED(hr) || targetEffect == DROPEFFECT_NONE)
		{
			return DROPEFFECT_NONE;
		}
	}

	targetEffect = allowedEffects;
	hr = dropTargetInfo.dropTarget->Drop(dataObject, keyState, { pt.x, pt.y }, &targetEffect);

	if (FAILED(hr))
	{
		return DROPEFFECT_NONE;
	}

	return targetEffect;
}

template <typename DropTargetItemIdentifierType>
void ShellDropTargetDelegate<DropTargetItemIdentifierType>::ResetDropState()
{
	ResetDropUiState();

	m_currentDropObject = nullptr;
	m_previousKeyState = 0;
	m_previousTargetInfo.reset();
	m_draggedFilesystemPaths.reset();
	m_virtualFileDrop = false;
}

template class ShellDropTargetDelegate<int>;
template class ShellDropTargetDelegate<HTREEITEM>;
