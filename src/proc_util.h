#pragma once

#include <windows.h>

#include <string>

// 运行命令行并捕获 stdout+stderr（CREATE_NO_WINDOW），超时后结束整个进程树。
// 通过 PeekNamedPipe 轮询读取，避免子进程/孙进程持有管道写端时 ReadFile 永久阻塞。
// 返回 true 表示进程在超时前自行退出（exit code 不限）；false 表示启动失败或超时被杀。
bool runCaptureCommand(const std::wstring& cmdline, DWORD timeoutMs, std::string& out);