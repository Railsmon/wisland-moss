#pragma once
#include <windows.h>

#include <functional>
#include <string>

#include "config.h"
#include "gfx.h"

// 「自定义 Dock 图标」对话框（自绘，风格与设置中心一致）
// 字段：名称 / 目标路径 / 图标路径，保存时写回 config.json 的 launcher[idx]
class DockEdit {
public:
    bool open(HWND owner, Config* cfg, int launcherIdx, std::function<void()> onSaved);
    void close();
    bool isOpen() const { return hwnd_ != nullptr; }
    HWND hwnd() const { return hwnd_; }

private:
    static LRESULT CALLBACK wndProc(HWND, UINT, WPARAM, LPARAM);
    LRESULT handle(UINT msg, WPARAM wp, LPARAM lp);
    void paint();
    void save();
    void pickFile();
    void pickFolder();
    void pickIcon();
    void refocus();
    bool hitBtn(int x, int y, int id) const;
    std::wstring fieldText(int i) const;
    int charAtX(int i, float x);
    void deleteSelection(int i);
    void copySelection();
    void insertText(int i, const std::wstring& s);

    HWND hwnd_ = nullptr;
    HWND owner_ = nullptr;
    Gfx gfx_;
    Config* cfg_ = nullptr;
    int idx_ = -1;
    float dpi_ = 1.f;
    std::wstring value_[3];
    int caret_[3] = {0, 0, 0};   // 光标位置（字符索引）
    int sel_[3] = {-1, -1, -1};  // 选区锚点，-1 表示无选区
    int scroll_[3] = {0, 0, 0};  // 输入框可视起点
    bool dragSel_ = false;
    int focus_ = 0;
    int hoverBtn_ = 0;
    std::function<void()> onSaved_;
};
