#include "lhm.h"
#include <windows.h>
#include <shellapi.h>
#include <atomic>
#include <thread>

namespace {
std::atomic<bool> gDownloading{false};
std::thread gThread;

std::wstring lhmToolsDir() {
    wchar_t lad[MAX_PATH]{};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", lad, MAX_PATH);
    std::wstring base = n ? std::wstring(lad, n) : L".";
    return base + L"\\Programs\\Wisland\\tools";
}
std::wstring lhmExePath() { return lhmToolsDir() + L"\\LibreHardwareMonitor\\LibreHardwareMonitor.exe"; }

void lhmDownloadWorker() {
    std::wstring tools = lhmToolsDir();
    std::wstring zip = tools + L"\\lhm.zip";
    std::wstring dest = tools + L"\\LibreHardwareMonitor";
    std::wstring ps =
        L"$ErrorActionPreference='Stop';"
        L"$t=Join-Path $env:LOCALAPPDATA 'Programs\\Wisland\\tools';"
        L"New-Item -ItemType Directory -Force -Path $t | Out-Null;"
        L"$z=Join-Path $t 'lhm.zip';"
        L"$d=Join-Path $t 'LibreHardwareMonitor';"
        L"$u='https://github.com/LibreHardwareMonitor/LibreHardwareMonitor/releases/download/v0.9.6/LibreHardwareMonitor.zip';"
        L"try { Invoke-WebRequest -UseBasicParsing -Uri $u -OutFile $z -TimeoutSec 180 } "
        L"catch { & 'C:\\Windows\\System32\\curl.exe' -L --retry 3 -o $z $u };"
        L"if(Test-Path $z){ Expand-Archive -Path $z -DestinationPath $d -Force; Remove-Item $z -Force }";
    std::wstring cmd = L"powershell.exe -NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -Command \""
                       + ps + L"\"";
    std::wstring cwd = tools;
    CreateDirectoryW((tools).c_str(), nullptr);
    CreateDirectoryW((lhmToolsDir() + L"\\..").c_str(), nullptr);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    std::wstring mutableCmd = cmd;
    BOOL ok = CreateProcessW(nullptr, mutableCmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                             nullptr, nullptr, &si, &pi);
    if (ok) {
        WaitForSingleObject(pi.hProcess, 240000);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    }
    gDownloading.store(false);
}
}  // namespace

LhmStatus lhmGetStatus() {
    LhmStatus s;
    s.downloading = gDownloading.load();
    s.installed = GetFileAttributesW(lhmExePath().c_str()) != INVALID_FILE_ATTRIBUTES;
    return s;
}

void lhmStartDownload() {
    if (gDownloading.exchange(true)) return;
    if (gThread.joinable()) gThread.join();
    gThread = std::thread(lhmDownloadWorker);
}

bool lhmLaunch() {
    std::wstring exe = lhmExePath();
    if (GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) return false;
    size_t sl = exe.find_last_of(L"\\/");
    std::wstring dir = sl == std::wstring::npos ? L"" : exe.substr(0, sl);
    HINSTANCE h = ShellExecuteW(nullptr, L"runas", exe.c_str(), nullptr, dir.c_str(), SW_SHOWMINIMIZED);
    return (INT_PTR)h > 32;
}