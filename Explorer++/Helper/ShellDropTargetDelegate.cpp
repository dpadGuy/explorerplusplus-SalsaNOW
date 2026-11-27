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

	auto paths = ReadHDropPaths(dataObject);
	if (paths && !paths->empty())
	{
		m_draggedFilesystemPaths = std::move(*paths);
	}
	else
	{
		m_draggedFilesystemPaths.reset();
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

		std::wstring destination(destinationPath.get());
		bool sameDrive =
			SourcesAndDestinationAreOnSameDrive(*m_draggedFilesystemPaths, destination);
		DWORD targetEffect = m_dropType == DropType::RightClick
			? ShowRightClickDropMenu(pt)
			: DetermineDragEffect(keyState, allowedEffects, sameDrive);

		if (targetEffect == DROPEFFECT_NONE)
		{
			return DROPEFFECT_NONE;
		}

		if (targetEffect == DROPEFFECT_LINK)
		{
			CreateShortcuts(*m_draggedFilesystemPaths, destination);
			return DROPEFFECT_LINK;
		}

		FILEOP_FLAGS flags = FOF_ALLOWUNDO;

		if (ShouldRenameOnCollision(*m_draggedFilesystemPaths, destination))
		{
			flags |= FOF_RENAMEONCOLLISION;
		}

		HWND owner = WindowFromPoint(pt);
		hr = FileOperations::RunShellFileOperation(owner,
			targetEffect == DROPEFFECT_MOVE ? FO_MOVE : FO_COPY, *m_draggedFilesystemPaths,
			&destination, flags);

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
}

template class ShellDropTargetDelegate<int>;
template class ShellDropTargetDelegate<HTREEITEM>;
