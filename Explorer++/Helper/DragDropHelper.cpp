// Copyright (C) Explorer++ Project
// SPDX-License-Identifier: GPL-3.0-only
// See LICENSE in the top level directory

#include "stdafx.h"
#include "DragDropHelper.h"
#include "DataObjectImpl.h"
#include "DataObjectWrapper.h"
#include "Helper.h"
#include "WinRTBaseWrapper.h"
#include <wil/com.h>

wil::unique_stg_medium GetStgMediumForGlobal(wil::unique_hglobal global)
{
	wil::unique_stg_medium storage = {};
	storage.tymed = TYMED_HGLOBAL;
	storage.hGlobal = global.release();
	storage.pUnkForRelease = nullptr;
	return storage;
}

wil::unique_stg_medium GetStgMediumForGdiBitmap(wil::unique_hbitmap bitmap)
{
	wil::unique_stg_medium storage = {};
	storage.tymed = TYMED_GDI;
	storage.hBitmap = bitmap.release();
	storage.pUnkForRelease = nullptr;
	return storage;
}

HRESULT SetPreferredDropEffect(IDataObject *dataObject, DWORD effect)
{
	return SetBlobData(dataObject,
		static_cast<CLIPFORMAT>(RegisterClipboardFormat(CFSTR_PREFERREDDROPEFFECT)), effect);
}

HRESULT GetPreferredDropEffect(IDataObject *dataObject, DWORD &effect)
{
	return GetBlobData(dataObject,
		static_cast<CLIPFORMAT>(RegisterClipboardFormat(CFSTR_PREFERREDDROPEFFECT)), effect);
}

HRESULT SetDropDescription(IDataObject *dataObject, DROPIMAGETYPE type, const std::wstring &message,
	const std::wstring &insert)
{
	DROPDESCRIPTION dropDescription;
	dropDescription.type = type;
	StringCchCopy(dropDescription.szMessage, std::size(dropDescription.szMessage), message.c_str());
	StringCchCopy(dropDescription.szInsert, std::size(dropDescription.szInsert), insert.c_str());

	return SetBlobData(dataObject,
		static_cast<CLIPFORMAT>(RegisterClipboardFormat(CFSTR_DROPDESCRIPTION)), dropDescription);
}

HRESULT ClearDropDescription(IDataObject *dataObject)
{
	return SetDropDescription(dataObject, DROPIMAGE_INVALID, L"", L"");
}

HRESULT CreateHDropDataObject(const std::vector<std::wstring> &paths, IDataObject **dataObjectOut)
{
	auto global = WriteHDropDataToGlobal(paths);

	if (!global)
	{
		return E_FAIL;
	}

	auto dataObjectImpl = winrt::make_self<DataObjectImpl>();

	FORMATETC format = { CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
	auto storage = GetStgMediumForGlobal(std::move(global));
	RETURN_IF_FAILED(MoveStorageToObject(dataObjectImpl.get(), &format, std::move(storage)));

	// 1.4.0 marked the object as async so a drop target can transfer the files without blocking
	// this process.
	dataObjectImpl->SetAsyncMode(VARIANT_TRUE);

	return dataObjectImpl->QueryInterface(IID_PPV_ARGS(dataObjectOut));
}

HRESULT StartDragForShellItems(const std::vector<PCIDLIST_ABSOLUTE> &items,
	std::optional<DWORD> preferredDropEffect)
{
	std::vector<std::wstring> filesystemPaths;
	bool allItemsAreFilesystem = true;

	for (const auto &item : items)
	{
		wil::unique_cotaskmem_string path;
		HRESULT hr = SHGetNameFromIDList(item, SIGDN_FILESYSPATH, &path);

		if (FAILED(hr))
		{
			allItemsAreFilesystem = false;
			break;
		}

		filesystemPaths.emplace_back(path.get());
	}

	// Asking the shell for item attributes can fail where shell file operations are blocked. File
	// items can still be copied, moved, and linked.
	DWORD allowedEffects = DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK;

	wil::com_ptr_nothrow<IShellItemArray> shellItemArray;
	HRESULT hr = SHCreateShellItemArrayFromIDLists(static_cast<UINT>(items.size()), items.data(),
		&shellItemArray);

	if (SUCCEEDED(hr))
	{
		SFGAOF attributes = SFGAO_CANCOPY | SFGAO_CANMOVE | SFGAO_CANLINK;
		hr = shellItemArray->GetAttributes(SIATTRIBFLAGS_AND, attributes, &attributes);

		if (SUCCEEDED(hr))
		{
			allowedEffects = 0;

			if (WI_IsFlagSet(attributes, SFGAO_CANCOPY))
			{
				WI_SetFlag(allowedEffects, DROPEFFECT_COPY);
			}

			if (WI_IsFlagSet(attributes, SFGAO_CANMOVE))
			{
				WI_SetFlag(allowedEffects, DROPEFFECT_MOVE);
			}

			if (WI_IsFlagSet(attributes, SFGAO_CANLINK))
			{
				WI_SetFlag(allowedEffects, DROPEFFECT_LINK);
			}
		}
	}

	if (WI_AreAllFlagsClear(allowedEffects, DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK))
	{
		// The root desktop folder is at least one item that can't be copied/moved/linked. In a
		// situation like that, it's not possible to start a drag at all.
		return DRAGDROP_S_CANCEL;
	}

	wil::com_ptr_nothrow<IDataObject> dataObject;

	if (allItemsAreFilesystem)
	{
		RETURN_IF_FAILED(CreateHDropDataObject(filesystemPaths, &dataObject));
	}
	else
	{
		RETURN_IF_FAILED(CreateDataObjectForShellTransfer(items, &dataObject));
	}

	if (preferredDropEffect && WI_AreAllFlagsSet(allowedEffects, *preferredDropEffect))
	{
		RETURN_IF_FAILED(SetPreferredDropEffect(dataObject.get(), *preferredDropEffect));
	}

	DWORD effect;
	return SHDoDragDrop(nullptr, dataObject.get(), nullptr, allowedEffects, &effect);
}

HRESULT CreateDataObjectForShellTransfer(const std::vector<PidlAbsolute> &items,
	IDataObject **dataObjectOut)
{
	std::vector<PCIDLIST_ABSOLUTE> rawItems;

	for (const auto &pidl : items)
	{
		rawItems.push_back(pidl.Raw());
	}

	return CreateDataObjectForShellTransfer(rawItems, dataObjectOut);
}

// Returns an IDataObject instance that can be used for clipboard operations and drag and drop.
HRESULT CreateDataObjectForShellTransfer(const std::vector<PCIDLIST_ABSOLUTE> &items,
	IDataObject **dataObjectOut)
{
	wil::com_ptr_nothrow<IShellItemArray> shellItemArray;
	RETURN_IF_FAILED(SHCreateShellItemArrayFromIDLists(static_cast<UINT>(items.size()),
		items.data(), &shellItemArray));

	wil::com_ptr_nothrow<IDataObject> shellDataObject;
	RETURN_IF_FAILED(
		shellItemArray->BindToHandler(nullptr, BHID_DataObject, IID_PPV_ARGS(&shellDataObject)));

	// Although it's possible to retrieve the IDataObjectAsyncCapability interface from the shell
	// IDataObject instance and call SetAsyncMode(), it appears that doesn't actually enable
	// asynchronous transfer. That's the reason the shell IDataObject instance is wrapped here.
	auto dataObject = winrt::make<DataObjectWrapper>(shellDataObject.get());

	// Attempting an asynchronous transfer on Windows PE will fail, so the transfer should be left
	// as synchronous (the default) in that case.
	if (!IsWindowsPE())
	{
		wil::com_ptr_nothrow<IDataObjectAsyncCapability> asyncCapability;
		RETURN_IF_FAILED(dataObject->QueryInterface(IID_PPV_ARGS(&asyncCapability)));
		RETURN_IF_FAILED(asyncCapability->SetAsyncMode(VARIANT_TRUE));
	}

	*dataObjectOut = dataObject.detach();

	return S_OK;
}

HRESULT GetTextFromDataObject(IDataObject *dataObject, std::wstring &outputText)
{
	FORMATETC ftc = { CF_UNICODETEXT, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
	wil::unique_stg_medium stg;
	RETURN_IF_FAILED(dataObject->GetData(&ftc, &stg));

	auto text = ReadStringFromGlobal(stg.hGlobal);

	if (!text)
	{
		return E_FAIL;
	}

	outputText = *text;

	return S_OK;
}

HRESULT SetTextOnDataObject(IDataObject *dataObject, const std::wstring &text)
{
	auto global = WriteStringToGlobal(text);

	if (!global)
	{
		return E_FAIL;
	}

	FORMATETC ftc = { CF_UNICODETEXT, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
	auto stg = GetStgMediumForGlobal(std::move(global));
	return MoveStorageToObject(dataObject, &ftc, std::move(stg));
}

HRESULT SetBlobData(IDataObject *dataObject, CLIPFORMAT format, const void *data, size_t size)
{
	FORMATETC ftc = { format, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
	return SetBlobData(dataObject, &ftc, data, size);
}

HRESULT SetBlobData(IDataObject *dataObject, FORMATETC *ftc, const void *data, size_t size)
{
	auto global = WriteDataToGlobal(data, size);

	if (!global)
	{
		return E_FAIL;
	}

	auto stg = GetStgMediumForGlobal(std::move(global));
	return MoveStorageToObject(dataObject, ftc, std::move(stg));
}

HRESULT GetBlobData(IDataObject *dataObject, CLIPFORMAT format, std::string &outputData)
{
	FORMATETC ftc = { format, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
	return GetBlobData(dataObject, &ftc, outputData);
}

HRESULT GetBlobData(IDataObject *dataObject, FORMATETC *ftc, std::string &outputData)
{
	wil::unique_stg_medium stg;
	RETURN_IF_FAILED(dataObject->GetData(ftc, &stg));

	auto data = ReadBinaryDataFromGlobal(stg.hGlobal);

	if (!data)
	{
		return E_FAIL;
	}

	outputData = *data;

	return S_OK;
}
