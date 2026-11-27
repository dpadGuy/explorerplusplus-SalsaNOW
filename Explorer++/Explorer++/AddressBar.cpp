// Copyright (C) Explorer++ Project
// SPDX-License-Identifier: GPL-3.0-only
// See LICENSE in the top level directory

#include "stdafx.h"
#include "AddressBar.h"
#include "BrowserWindow.h"
#include "IconFetcher.h"
#include "NavigationHelper.h"
#include "RuntimeHelper.h"
#include "ShellBrowser/NavigationEvents.h"
#include "ShellBrowser/ShellBrowser.h"
#include "ShellBrowser/ShellBrowserEvents.h"
#include "Tab.h"
#include "TabEvents.h"
#include "TestHelper.h"
#include "../Helper/DragDropHelper.h"
#include "../Helper/Helper.h"
#include "../Helper/ShellHelper.h"
#include <glog/logging.h>
#include <vector>

namespace
{

bool LooksLikePath(const std::wstring &text)
{
	if (text.find(L'\\') != std::wstring::npos || text.find(L'/') != std::wstring::npos)
	{
		return true;
	}

	if (text.size() >= 2 && text[1] == L':' && iswalpha(text[0]))
	{
		return true;
	}

	if (text.starts_with(L"::"))
	{
		return true;
	}

	PARSEDURL parsedUrl = {};
	parsedUrl.cbSize = sizeof(parsedUrl);

	if (SUCCEEDED(ParseURL(text.c_str(), &parsedUrl)))
	{
		return parsedUrl.nScheme == URL_SCHEME_SHELL || parsedUrl.nScheme == URL_SCHEME_FILE
			|| parsedUrl.nScheme == URL_SCHEME_SEARCH_MS || parsedUrl.nScheme == URL_SCHEME_FTP;
	}

	return false;
}

std::wstring TrimSpaces(std::wstring text)
{
	boost::algorithm::trim_if(text,
		[](wchar_t character)
		{
			return character == L' ';
		});
	return text;
}

std::wstring GetExecutableDirectory()
{
	wchar_t modulePath[MAX_PATH];
	DWORD length = GetModuleFileName(nullptr, modulePath, static_cast<DWORD>(std::size(modulePath)));

	if (length == 0 || length >= std::size(modulePath))
	{
		return L".";
	}

	PathRemoveFileSpec(modulePath);
	return modulePath;
}

std::wstring GetCommandWorkingDirectory(const std::wstring &currentDirectory)
{
	if (!currentDirectory.empty() && PathIsDirectory(currentDirectory.c_str()))
	{
		return currentDirectory;
	}

	return GetExecutableDirectory();
}

// cmd.exe inherits hidden per-drive variables such as "=C:=C:\Windows\System32" from this GUI
// process and then switches to that folder, ignoring the working directory passed to
// CreateProcess. Replace the variable for the target drive before starting the command.
std::vector<wchar_t> BuildEnvironmentForDirectory(const std::wstring &workingDirectory)
{
	wchar_t *existing = GetEnvironmentStrings();

	if (existing == nullptr)
	{
		return {};
	}

	std::wstring driveVariable;

	if (workingDirectory.size() >= 2 && workingDirectory[1] == L':')
	{
		driveVariable = L"=" + std::wstring(1, towupper(workingDirectory[0])) + L":";
	}

	std::vector<wchar_t> block;

	for (const wchar_t *entry = existing; *entry != L'\0'; entry += wcslen(entry) + 1)
	{
		std::wstring_view entryView(entry);
		bool replaceDriveDirectory = !driveVariable.empty()
			&& entryView.starts_with(driveVariable)
			&& entryView.size() > driveVariable.size()
			&& entryView[driveVariable.size()] == L'=';

		if (replaceDriveDirectory)
		{
			continue;
		}

		block.insert(block.end(), entry, entry + wcslen(entry) + 1);
	}

	FreeEnvironmentStrings(existing);

	if (!driveVariable.empty())
	{
		std::wstring assignment = driveVariable + L"=" + workingDirectory;
		block.insert(block.end(), assignment.begin(), assignment.end());
		block.push_back(L'\0');
	}

	block.push_back(L'\0');
	return block;
}

bool StartProcess(std::wstring commandLine, const std::wstring &workingDirectory)
{
	std::vector<wchar_t> mutableCommand(commandLine.begin(), commandLine.end());
	mutableCommand.push_back(L'\0');

	auto environment = BuildEnvironmentForDirectory(workingDirectory);

	STARTUPINFO startupInfo = {};
	startupInfo.cb = sizeof(startupInfo);
	PROCESS_INFORMATION processInfo = {};

	DWORD creationFlags = CREATE_NEW_CONSOLE;

	if (!environment.empty())
	{
		creationFlags |= CREATE_UNICODE_ENVIRONMENT;
	}

	BOOL created = CreateProcess(nullptr, mutableCommand.data(), nullptr, nullptr, FALSE,
		creationFlags, environment.empty() ? nullptr : environment.data(), workingDirectory.c_str(),
		&startupInfo, &processInfo);

	if (!created)
	{
		return false;
	}

	CloseHandle(processInfo.hThread);
	CloseHandle(processInfo.hProcess);
	return true;
}

bool IsInteractiveCmd(const std::wstring &command)
{
	return CompareStringOrdinal(command.c_str(), -1, L"cmd", -1, TRUE) == CSTR_EQUAL
		|| CompareStringOrdinal(command.c_str(), -1, L"cmd.exe", -1, TRUE) == CSTR_EQUAL;
}

bool StartInteractiveCmd(const std::wstring &workingDirectory)
{
	// This is how File Explorer opens a command prompt from the address bar: a normal cmd.exe
	// window titled "Command Prompt", with the version banner, started in the current folder.
	SHELLEXECUTEINFO executeInfo = {};
	executeInfo.cbSize = sizeof(executeInfo);
	executeInfo.fMask = SEE_MASK_FLAG_NO_UI | SEE_MASK_NOASYNC;
	executeInfo.lpFile = L"cmd.exe";
	executeInfo.lpDirectory = workingDirectory.c_str();
	executeInfo.nShow = SW_SHOWNORMAL;
	return ShellExecuteEx(&executeInfo);
}

bool ExecuteCommandInDirectory(const std::wstring &command, const std::wstring &workingDirectory)
{
	if (IsInteractiveCmd(command))
	{
		return StartInteractiveCmd(workingDirectory);
	}

	// A normal program (for example "notepad" or "git status") starts directly, so a console
	// window is only created when the program itself is a console program.
	if (StartProcess(command, workingDirectory))
	{
		return true;
	}

	// Built-in commands such as dir and echo are handled by cmd.
	return StartProcess(L"cmd.exe /d /c cd /d \"" + workingDirectory + L"\" && " + command,
		workingDirectory);
}

}

AddressBar::AddressBar(AddressBarView *view, BrowserWindow *browser, TabEvents *tabEvents,
	ShellBrowserEvents *shellBrowserEvents, NavigationEvents *navigationEvents,
	const Runtime *runtime, IconFetcher *iconFetcher) :
	m_view(view),
	m_browser(browser),
	m_runtime(runtime),
	m_iconFetcher(iconFetcher),
	m_commandTarget(browser->GetCommandTargetManager(), this),
	m_weakPtrFactory(this)
{
	Initialize(tabEvents, shellBrowserEvents, navigationEvents);
}

void AddressBar::Initialize(TabEvents *tabEvents, ShellBrowserEvents *shellBrowserEvents,
	NavigationEvents *navigationEvents)
{
	m_view->SetDelegate(this);
	m_view->EnableDropTarget(this);

	m_connections.push_back(tabEvents->AddSelectedObserver(
		std::bind_front(&AddressBar::OnTabSelected, this), TabEventScope::ForBrowser(*m_browser)));

	m_connections.push_back(shellBrowserEvents->AddDirectoryPropertiesChangedObserver(
		std::bind_front(&AddressBar::OnDirectoryPropertiesChanged, this),
		ShellBrowserEventScope::ForActiveShellBrowser(*m_browser)));

	m_connections.push_back(navigationEvents->AddCommittedObserver(
		std::bind_front(&AddressBar::OnNavigationCommitted, this),
		NavigationEventScope::ForActiveShellBrowser(*m_browser)));
}

AddressBarView *AddressBar::GetView()
{
	return m_view;
}

bool AddressBar::OnKeyPressed(UINT key)
{
	switch (key)
	{
	case VK_RETURN:
		OnEnterPressed();
		return true;

	case VK_ESCAPE:
		OnEscapePressed();
		return true;
	}

	return false;
}

void AddressBar::OnEnterPressed()
{
	std::wstring path = TrimSpaces(m_view->GetText());

	if (path.empty())
	{
		return;
	}

	const auto *shellBrowser = m_browser->GetActiveShellBrowser();
	std::wstring currentDirectory = shellBrowser->GetDirectoryPath();

	// When entering a path in the address bar in Windows Explorer, environment variables will be
	// expanded. The behavior here is designed to match that.
	// Note that this does result in potential ambiguity. '%' is a valid character in a filename.
	// That means, for example, it's valid to have a file or folder called %windir%. In cases like
	// that, entering the text %windir% would be ambiguous - the path could refer either to the
	// file/folder or environment variable. Explorer treats it as an environment variable, which is
	// also the behavior here.
	// Additionally, it appears that Explorer doesn't normalize "." in paths (though ".." is
	// normalized). For example, entering "c:\windows\.\" results in an error. Whereas here, the
	// path is normalized before navigation, meaning entering "c:\windows\.\" will result in a
	// navigation to "c:\windows". That also means that entering the relative path ".\" works as
	// expected.
	auto absolutePath = TransformUserEnteredPathToAbsolutePathAndNormalize(path, currentDirectory,
		EnvVarsExpansion::Expand);

	std::wstring expandedPath = path;

	if (auto expanded = ExpandEnvironmentStringsWrapper(path))
	{
		expandedPath = TrimSpaces(*expanded);
	}

	bool enteredTextIsPath = LooksLikePath(expandedPath);
	bool resolvedPathExists = absolutePath && PathFileExists(absolutePath->c_str());

	if (!enteredTextIsPath && !resolvedPathExists)
	{
		std::wstring workingDirectory = GetCommandWorkingDirectory(currentDirectory);

		if (!ExecuteCommandInDirectory(expandedPath, workingDirectory))
		{
			return;
		}

		m_view->RevertText();
		m_browser->FocusActiveTab();
		return;
	}

	if (!absolutePath)
	{
		// TODO: Should possibly display an error here (perhaps in the status bar).
		return;
	}

	/* TODO: Could keep text user has entered and only revert if navigation fails. */
	// Whether a file or folder is being opened, the address bar text should be reverted to the
	// original text. If the item being opened is a folder, the text will be updated once the
	// navigation commits.
	// Note that if the above call to TransformUserEnteredPathToAbsolutePathAndNormalize() fails,
	// the text won't be reverted. That gives the user the chance to update the text and try again.
	m_view->RevertText();

	m_browser->OpenItem(*absolutePath,
		DetermineOpenDisposition(false, IsKeyDown(VK_CONTROL), IsKeyDown(VK_SHIFT)));
	m_browser->FocusActiveTab();
}

void AddressBar::OnEscapePressed()
{
	if (m_view->IsTextModified())
	{
		m_view->RevertText();
		m_view->SelectAllText();
	}
	else
	{
		m_browser->FocusActiveTab();
	}
}

void AddressBar::OnBeginDrag()
{
	const auto *shellBrowser = m_browser->GetActiveShellBrowser();
	const auto &pidl = shellBrowser->GetDirectory();
	StartDragForShellItems({ pidl.Raw() }, DROPEFFECT_LINK);
}

void AddressBar::OnFocused()
{
	m_commandTarget.TargetFocused();
}

void AddressBar::OnTabSelected(const Tab &tab)
{
	UpdateTextAndIcon(tab.GetShellBrowser());
}

void AddressBar::OnNavigationCommitted(const NavigationRequest *request)
{
	UpdateTextAndIcon(request->GetShellBrowser());
}

void AddressBar::OnDirectoryPropertiesChanged(const ShellBrowser *shellBrowser)
{
	// Since the directory properties have changed, it's possible that the icon has changed.
	// Therefore, the updated icon should always be retrieved.
	UpdateTextAndIcon(shellBrowser, IconUpdateType::AlwaysFetch);
}

void AddressBar::UpdateTextAndIcon(const ShellBrowser *shellBrowser, IconUpdateType iconUpdateType)
{
	// Resetting this here ensures that any previous icon requests that are still ongoing will be
	// ignored once they complete.
	m_scopedStopSource = std::make_unique<ScopedStopSource>();

	const auto &pidl = shellBrowser->GetDirectory();

	auto cachedIconIndex = m_iconFetcher->MaybeGetCachedIconIndex(pidl.Raw());
	int iconIndex;

	if (cachedIconIndex)
	{
		iconIndex = *cachedIconIndex;
	}
	else
	{
		iconIndex = m_iconFetcher->GetDefaultIconIndex(pidl.Raw());
	}

	if (iconUpdateType == IconUpdateType::AlwaysFetch || !cachedIconIndex)
	{
		RetrieveUpdatedIcon(m_weakPtrFactory.GetWeakPtr(), pidl);
	}

	auto fullPathForDisplay = GetFolderPathForDisplayWithFallback(pidl.Raw());
	m_view->UpdateTextAndIcon(fullPathForDisplay, iconIndex);
}

concurrencpp::null_result AddressBar::RetrieveUpdatedIcon(WeakPtr<AddressBar> weakSelf,
	PidlAbsolute pidl)
{
	auto *runtime = weakSelf->m_runtime;
	auto iconFetcher = weakSelf->m_iconFetcher;
	auto stopToken = weakSelf->m_scopedStopSource->GetToken();

	auto iconInfo = co_await iconFetcher->GetIconIndexAsync(pidl.Raw(), stopToken);

	if (!iconInfo)
	{
		co_return;
	}

	co_await ResumeOnUiThread(runtime);

	if (stopToken.stop_requested() || !weakSelf)
	{
		co_return;
	}

	weakSelf->m_view->UpdateTextAndIcon(std::nullopt, iconInfo->iconIndex);
}

bool AddressBar::IsCommandEnabled(int command) const
{
	UNREFERENCED_PARAMETER(command);

	return false;
}

void AddressBar::ExecuteCommand(int command)
{
	UNREFERENCED_PARAMETER(command);
}

DWORD AddressBar::DragEnter(IDataObject *dataObject, DWORD keyState, POINT pt, DWORD effect)
{
	UNREFERENCED_PARAMETER(keyState);
	UNREFERENCED_PARAMETER(pt);

	CHECK(std::holds_alternative<std::monostate>(m_droppedData));
	m_droppedData = MaybeExtractDropData(dataObject);
	return GetDropEffect(effect);
}

DWORD AddressBar::DragOver(DWORD keyState, POINT pt, DWORD effect)
{
	UNREFERENCED_PARAMETER(keyState);
	UNREFERENCED_PARAMETER(pt);

	return GetDropEffect(effect);
}

void AddressBar::DragLeave()
{
	m_droppedData = {};
}

DWORD AddressBar::Drop(IDataObject *dataObject, DWORD keyState, POINT pt, DWORD effect)
{
	UNREFERENCED_PARAMETER(dataObject);
	UNREFERENCED_PARAMETER(keyState);
	UNREFERENCED_PARAMETER(pt);

	auto dropEffect = GetDropEffect(effect);
	auto droppedData = std::exchange(m_droppedData, DroppedData{});

	if (dropEffect == DROPEFFECT_NONE)
	{
		return DROPEFFECT_NONE;
	}

	if (const auto *pidl = std::get_if<PidlAbsolute>(&droppedData))
	{
		m_browser->OpenItem(pidl->Raw());
	}
	else if (const auto *text = std::get_if<std::wstring>(&droppedData))
	{
		m_view->SetUserText(*text);
		m_view->Focus();
		m_view->SelectAllText();
	}

	return dropEffect;
}

AddressBar::DroppedData AddressBar::MaybeExtractDropData(IDataObject *dataObject)
{
	PidlAbsolute pidl;
	HRESULT hr = MaybeExtractFirstPidlFromDataObject(dataObject, pidl);

	if (SUCCEEDED(hr))
	{
		return pidl;
	}

	std::wstring text;
	hr = GetTextFromDataObject(dataObject, text);

	if (SUCCEEDED(hr))
	{
		return text;
	}

	return {};
}

HRESULT AddressBar::MaybeExtractFirstPidlFromDataObject(IDataObject *dataObject,
	PidlAbsolute &outputPidl)
{
	wil::com_ptr_nothrow<IShellItemArray> shellItems;
	RETURN_IF_FAILED(SHCreateShellItemArrayFromDataObject(dataObject, IID_PPV_ARGS(&shellItems)));

	wil::com_ptr_nothrow<IShellItem> shellItem;
	RETURN_IF_FAILED(shellItems->GetItemAt(0, &shellItem));

	PidlAbsolute pidl;
	RETURN_IF_FAILED(SHGetIDListFromObject(shellItem.get(), PidlOutParam(pidl)));

	outputPidl = std::move(pidl);

	return S_OK;
}

DWORD AddressBar::GetDropEffect(DWORD allowedEffects) const
{
	if (std::holds_alternative<std::monostate>(m_droppedData))
	{
		return DROPEFFECT_NONE;
	}

	if (WI_IsFlagSet(allowedEffects, DROPEFFECT_COPY))
	{
		return DROPEFFECT_COPY;
	}

	if (WI_IsFlagSet(allowedEffects, DROPEFFECT_LINK))
	{
		return DROPEFFECT_LINK;
	}

	return DROPEFFECT_NONE;
}

DWORD AddressBar::SimulateDropForTest(IDataObject *dataObject, DWORD keyState, POINT pt,
	DWORD effect)
{
	CHECK(IsInTest());

	DragEnter(dataObject, keyState, pt, effect);
	return Drop(dataObject, keyState, pt, effect);
}
