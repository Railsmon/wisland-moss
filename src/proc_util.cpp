#include "proc_util.h"

#include <algorithm>
#include <cstdint>

namespace {

constexpr size_t kMaxCaptureBytes = 4u * 1024u * 1024u;

}  // namespace

bool runCaptureCommand(const std::wstring& cmdline, DWORD timeoutMs, std::string& out) {
    out.clear();
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rp = nullptr, wp = nullptr;
    if (!CreatePipe(&rp, &wp, &sa, 0)) return false;
    SetHandleInformation(rp, HANDLE_FLAG_INHERIT, 0);

    // 作业对象：命令结束后一并清理孙进程，超时时整棵树终止，避免子进程继续占用管道或残留
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
        jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = wp;
    si.hStdError = wp;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);

    PROCESS_INFORMATION pi{};
    std::wstring mutableCmd = cmdline;
    DWORD flags = CREATE_NO_WINDOW | (job ? CREATE_SUSPENDED : 0);
    BOOL ok = CreateProcessW(nullptr, mutableCmd.data(), nullptr, nullptr, TRUE, flags, nullptr, nullptr, &si, &pi);
    CloseHandle(wp);
    if (!ok) {
        CloseHandle(rp);
        if (job) CloseHandle(job);
        return false;
    }

    bool assigned = false;
    if (job) {
        assigned = AssignProcessToJobObject(job, pi.hProcess) != FALSE;
        ResumeThread(pi.hThread);
    }

    auto drain = [&]() {
        for (;;) {
            DWORD avail = 0;
            if (!PeekNamedPipe(rp, nullptr, 0, nullptr, &avail, nullptr) || avail == 0) break;
            if (out.size() >= kMaxCaptureBytes) break;
            char buf[8192];
            DWORD want = (std::min)(avail, (DWORD)sizeof(buf));
            DWORD n = 0;
            if (!ReadFile(rp, buf, want, &n, nullptr) || n == 0) break;
            size_t take = (std::min)((size_t)n, kMaxCaptureBytes - out.size());
            out.append(buf, take);
        }
    };

    const ULONGLONG deadline = GetTickCount64() + (ULONGLONG)timeoutMs;
    bool timedOut = false;
    for (;;) {
        drain();
        DWORD w = WaitForSingleObject(pi.hProcess, 20);
        if (w == WAIT_OBJECT_0) break;
        if (GetTickCount64() >= deadline) {
            timedOut = true;
            break;
        }
    }

    if (timedOut) {
        if (assigned) TerminateJobObject(job, 1);
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 1000);
    }
    drain();

    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (job) CloseHandle(job);  // KILL_ON_JOB_CLOSE：确保残留孙进程被清理
    CloseHandle(rp);
    return !timedOut;
}