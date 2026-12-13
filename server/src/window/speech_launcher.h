#pragma once
#include <windows.h>
#include <filesystem>
#include <string>

inline void ToggleSpeechInput()
{
    if (auto panel = FindWindowW(L"Yantai.SpeechPanel", nullptr))
    {
        PostMessageW(panel, WM_APP + 1, 0, 0);
        return;
    }
    wchar_t module[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, module, MAX_PATH) >= MAX_PATH)
        return;
    auto exe = std::filesystem::path(module).parent_path() / L"speech/MetasequoiaImeSpeech.exe";
    auto command = L"\"" + exe.wstring() + L"\" " + std::to_wstring(reinterpret_cast<UINT_PTR>(GetForegroundWindow()));
    STARTUPINFOW startup{sizeof(STARTUPINFOW)};
    PROCESS_INFORMATION process{};
    if (CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, exe.parent_path().c_str(),
                       &startup, &process))
    {
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
    }
    else
        MessageBoxW(nullptr, L"请检查语音组件是否安装完整。", L"语音输入", MB_OK | MB_ICONWARNING);
}
