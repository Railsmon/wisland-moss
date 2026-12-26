#pragma once

#include <string>

namespace logcleanup {

// 删除目录（不递归）中最后修改时间早于 maxAgeDays 天的 *.log / *.log.old 文件。
// 返回实际删除的文件数；目录不存在或 maxAgeDays <= 0 时返回 0。
int cleanupOldLogsInDir(const std::wstring& dir, int maxAgeDays);

// 删除旧版本遗留、当前版本已不再写入的调试日志（wisland.log / capture_debug.log /
// hover_debug.log / settings_debug.log），不受文件年龄限制。返回实际删除数。
int cleanupObsoleteDebugLogsInDir(const std::wstring& dir);

// 启动时清理：data 目录下过期日志 + 旧版遗留调试日志 + %LOCALAPPDATA%\Wisland\logs 下过期日志。
int cleanupOldLogs(int maxAgeDays = 10);

}  // namespace logcleanup