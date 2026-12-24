#include "dialog.h"

#include <commctrl.h>

#pragma comment(linker, "/manifestdependency:\"type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace {
PCWSTR iconFor(UINT flags) {
    if (flags & MB_ICONERROR) return TD_ERROR_ICON;
    if (flags & MB_ICONWARNING) return TD_WARNING_ICON;
    if (flags & MB_ICONINFORMATION) return TD_INFORMATION_ICON;
    // TaskDialog 没有独立问号图标：询问类使用信息图标，与 Qt Question 的视觉重量接近
    if (flags & MB_ICONQUESTION) return TD_INFORMATION_ICON;
    return nullptr;
}
}

int ui::messageBox(HWND owner, const std::wstring& text, const std::wstring& title, UINT flags) {
    const bool yesNo = (flags & MB_YESNO) == MB_YESNO;
    TASKDIALOG_BUTTON buttons[2]{};
    buttons[0].nButtonID = yesNo ? IDYES : IDOK;
    buttons[0].pszButtonText = yesNo ? L"是" : L"确定";
    buttons[1].nButtonID = IDNO;
    buttons[1].pszButtonText = L"否";

    TASKDIALOGCONFIG cfg{};
    cfg.cbSize = sizeof(cfg);
    cfg.hwndParent = owner;
    cfg.hInstance = GetModuleHandleW(nullptr);
    cfg.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW;
    cfg.pszWindowTitle = title.c_str();
    cfg.pszContent = text.c_str();
    cfg.pszMainIcon = iconFor(flags);
    cfg.cButtons = yesNo ? 2 : 1;
    cfg.pButtons = buttons;
    cfg.nDefaultButton = (yesNo && (flags & MB_DEFBUTTON2)) ? IDNO : buttons[0].nButtonID;
    cfg.cxWidth = 420;

    int pressed = 0;
    HRESULT hr = TaskDialogIndirect(&cfg, &pressed, nullptr, nullptr);
    if (FAILED(hr)) {
        UINT fallback = 0;
        if (flags & MB_ICONERROR) fallback |= MB_ICONERROR;
        else if (flags & MB_ICONWARNING) fallback |= MB_ICONWARNING;
        else if (flags & MB_ICONINFORMATION) fallback |= MB_ICONINFORMATION;
        else if (flags & MB_ICONQUESTION) fallback |= MB_ICONQUESTION;
        fallback |= yesNo ? MB_YESNO : MB_OK;
        if (flags & MB_DEFBUTTON2) fallback |= MB_DEFBUTTON2;
        return MessageBoxW(owner, text.c_str(), title.c_str(), fallback);
    }
    if (!yesNo && pressed == IDCANCEL) return IDOK;
    if (yesNo && pressed != IDYES) return IDNO;
    return pressed;
}