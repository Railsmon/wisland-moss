#include "logcleanup.h"

#include <windows.h>

#include <cwctype>
#include <string>

namespace logcleanup {
namespace {

std::wstring toLower(std::wstring s) {
    for (auto& c : s) c = (wchar_t)towlower(c);
    return s;
}

bool endsWith(const std::wstring& s, const wchar_t* suffix) {
    const size_t n = wcslen(suffix);
    return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}

bool isLogName(const std::wstring& lower) {
    // 只处理日志及其轮转文件，不碰 config / 剪贴板 / 单词本等数据
    return endsWith(lower, L".log") || endsWith(lower, L".log.old");
}

bool isObsoleteDebugLog(const std::wstring& lower) {
    return lower == L"wisland.log" || lower == L"capture_debug.log" || lower == L"hover_debug.log" ||
           lower == L"settings_debug.log";
}

bool isRegularFile(const WIN32_FIND_DATAW& fd) {
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return false;
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) return false;
    return true;
}

std::wstring localAppData() {
    wchar_t b[512]{};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", b, 512);
    if (n == 0 || n >= 512) return std::wstring();
    return std::wstring(b, n);
}

}  // namespace

int cleanupOldLogsInDir(const std::wstring& dir, int maxAgeDays) {
    if (dir.empty() || maxAgeDays <= 0) return 0;

    FILETIME nowFt{};
    GetSystemTimeAsFileTime(&nowFt);
    ULARGE_INTEGER now{};
    now.LowPart = nowFt.dwLowDateTime;
    now.HighPart = nowFt.dwHighDateTime;
    const unsigned long long ageTicks = (unsigned long long)maxAgeDays * 24ULL * 3600ULL * 10000000ULL;
    const unsigned long long threshold = now.QuadPart > ageTicks ? now.QuadPart - ageTicks : 0;

    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;

    int deleted = 0;
    do {
        if (!isRegularFile(fd)) continue;
        if (!isLogName(toLower(fd.cFileName))) continue;
        ULARGE_INTEGER mt{};
        mt.LowPart = fd.ftLastWriteTime.dwLowDateTime;
        mt.HighPart = fd.ftLastWriteTime.dwHighDateTime;
        if (mt.QuadPart >= threshold) continue;
        if (DeleteFileW((dir + L"\\" + fd.cFileName).c_str())) ++deleted;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return deleted;
}

int cleanupObsoleteDebugLogsInDir(const std::wstring& dir) {
    if (dir.empty()) return 0;

    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;

    int deleted = 0;
    do {
        if (!isRegularFile(fd)) continue;
        const std::wstring lower = toLower(fd.cFileName);
        if (!isObsoleteDebugLog(lower)) continue;
        if (DeleteFileW((dir + L"\\" + fd.cFileName).c_str())) ++deleted;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return deleted;
}

int cleanupOldLogs(int maxAgeDays) {
    const std::wstring base = localAppData();
    if (base.empty()) return 0;

    const std::wstring dataDir = base + L"\\Programs\\Wisland\\data";
    const std::wstring lifecycleLogDir = base + L"\\Wisland\\logs";

    int total = 0;
    total += cleanupObsoleteDebugLogsInDir(dataDir);
    total += cleanupOldLogsInDir(dataDir, maxAgeDays);
    total += cleanupOldLogsInDir(lifecycleLogDir, maxAgeDays);
    return total;
}

}  // namespace logcleanup