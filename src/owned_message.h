#pragma once
// 受控 WM_APP 堆载荷所有权：
//  - 生产者用 postOwnedMessage 投递：窗口无效 / PostMessageW 失败时立即 delete，返回 false；
//  - 投递成功则所有权转移给目标窗口消息队列，由 WndProc 取出后用 unique_ptr 释放；
//  - 窗口销毁前，在已 join 所有生产者线程后调用 drainOwnedMessages 清空尚未处理的同类消息并释放载荷。
// 前提：drain 必须在 DestroyWindow 之前且所有可能投递该消息的线程都已 join/取消后调用，避免双重释放或漏删。
#include <windows.h>

template <typename T>
bool postOwnedMessage(HWND h, UINT msg, T* payload) {
    if (!payload) return false;
    if (!h || !IsWindow(h) || !PostMessageW(h, msg, 0, (LPARAM)payload)) {
        delete payload;
        return false;
    }
    return true;
}

template <typename T>
void drainOwnedMessages(HWND h, UINT msg) {
    if (!h) return;
    MSG m{};
    while (PeekMessageW(&m, h, msg, msg, PM_REMOVE)) {
        delete reinterpret_cast<T*>(m.lParam);
    }
}