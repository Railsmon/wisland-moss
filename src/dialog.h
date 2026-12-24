#pragma once
#include <windows.h>

#include <string>

// 统一消息对话框：使用 TaskDialogIndirect 呈现现代原生浅色样式，
// 替代旧式 MessageBoxW，按钮与结果码保持 Win32 语义（IDOK/IDYES/IDNO）。
namespace ui {
int messageBox(HWND owner, const std::wstring& text, const std::wstring& title, UINT flags);
}