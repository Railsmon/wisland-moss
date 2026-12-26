#include <windows.h>
#include <mmsystem.h>

#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <memory>
#include <mutex>
#include <shellapi.h>
#include <thread>
#include <vector>

#include "config.h"
#include "redact.h"
#include "gfx.h"
#include "island.h"
#include "lifecycle.h"
#include "pet.h"
#include "settings.h"
#include "onboarding.h"
#include "dock.h"
#include "theme.h"
#include "updater.h"
#include "ipc.h"
#include "logcleanup.h"

namespace {

void enablePerMonitorDpi() {
    HMODULE u = GetModuleHandleW(L"user32.dll");
    using Fn = BOOL(WINAPI*)(HANDLE);
    auto fn = (Fn)GetProcAddress(u, "SetProcessDpiAwarenessContext");
    if (fn) {
        // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
        fn((HANDLE)-4);
        return;
    }
    SetProcessDPIAware();
}

// 调试：把单个小形象渲染成 BMP（用于和原版离屏参考图逐像素比对）
int faceShot(const wchar_t* path) {
    const char* th = getenv("WISLAND_THEME");
    g_theme.set(th && *th ? th : "dark");
    Gfx g;
    if (!g.init()) return 2;
    int W = 320, H = 260;
    PetFace pet;
    for (int i = 0; i < 220; ++i) {
        g.beginFrame(W, H, 1.0f);
        pet.draw(g, W / 2.0f, H / 2.0f, 2.3f, 1.0f, 0.0f, 0.0f, true);
        g.endFrame();
        Sleep(16);
    }
    g.beginFrame(W, H, 1.0f);
    pet.draw(g, W / 2.0f, H / 2.0f, 2.3f, 1.0f, 0.0f, 0.0f, true);
    g.endFrame();
    std::vector<uint8_t> src;
    int stride = 0;
    if (!g.readPixels(src, stride)) return 3;
    FILE* f = nullptr;
    if (_wfopen_s(&f, path, L"wb") != 0 || !f) return 4;
    BITMAPFILEHEADER fh{};
    BITMAPINFOHEADER ih{};
    ih.biSize = sizeof(BITMAPINFOHEADER);
    ih.biWidth = W;
    ih.biHeight = H;
    ih.biPlanes = 1;
    ih.biBitCount = 32;
    ih.biCompression = BI_RGB;
    ih.biSizeImage = W * H * 4;
    fh.bfType = 0x4D42;
    fh.bfOffBits = sizeof(fh) + sizeof(ih);
    fh.bfSize = fh.bfOffBits + ih.biSizeImage;
    fwrite(&fh, sizeof(fh), 1, f);
    fwrite(&ih, sizeof(ih), 1, f);
    std::vector<uint8_t> row(W * 4);
    for (int y = H - 1; y >= 0; --y) {
        const uint8_t* s = &src[(size_t)y * stride];
        for (int x = 0; x < W; ++x) {
            float a = s[x * 4 + 3] / 255.0f;
            for (int c = 0; c < 3; ++c) {
                float v = (float)s[x * 4 + c] + 40.0f * (1.0f - a);
                row[x * 4 + c] = (uint8_t)(v > 255 ? 255 : v);
            }
            row[x * 4 + 3] = 255;
        }
        // BMP 是 BGRA，D2D 读出来是 RGBA 顺序的 B,G,R,A？统一按 BGRA 写
        fwrite(row.data(), row.size(), 1, f);
    }
    fclose(f);
    return 0;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR, int) {
    // 再次启动要转交给正在运行实例的 IPC 命令（默认 settings：对齐原版再点一次图标 = 打开设置）
    std::string ipcCmd = "settings";
    // 独立升级进程模式：WislandCpp.exe --apply-update <zip|exe> <pid> <src> <dest> <restartExe>
    {
        int argc = 0;
        LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
        if (argv) {
            for (int i = 1; i < argc; ++i) {
                if (wcscmp(argv[i], L"--apply-update") == 0) {
                    std::vector<std::wstring> rest;
                    for (int j = i + 1; j < argc; ++j) rest.push_back(argv[j]);
                    LocalFree(argv);
                    return updater::runApplyUpdate(rest);
                }
                if (wcscmp(argv[i], L"--toggle") == 0 || wcscmp(argv[i], L"toggle") == 0) ipcCmd = "toggle";
                else if (wcscmp(argv[i], L"--quit") == 0 || wcscmp(argv[i], L"quit") == 0) ipcCmd = "quit";
                else if (wcscmp(argv[i], L"--settings") == 0 || wcscmp(argv[i], L"settings") == 0)
                    ipcCmd = "settings";
            }
            LocalFree(argv);
        }
    }
    // 全局单实例（对齐原版 _acquire_instance_mutex）：重复启动只通知已有实例；旧实例无响应时明确提示并退出
    std::wstring mutexName = L"WislandCpp.SingleInstance";
    {
        wchar_t inst[32]{};
        if (DWORD n = GetEnvironmentVariableW(L"WISLAND_INSTANCE", inst, 32); n > 0 && n < 32)
            mutexName += std::wstring(L".") + inst;  // 调试隔离实例
    }
    if (!ipc::acquireMutex(mutexName)) {
        for (int i = 0; i < 4; ++i) {
            ipc::SendOutcome out = ipc::sendCommand(ipcCmd, 900);
            if (out == ipc::SendOutcome::Executed || out == ipc::SendOutcome::AcceptedUnconfirmed) return 0;
            if (out == ipc::SendOutcome::Rejected) break;  // 服务端明确拒绝：不再重复轰炸
            Sleep(350);
        }
        ipc::notifyAlreadyRunning();
        return 2;
    }

    // 启动时清理过期日志：data 下超过 10 天的 *.log / *.log.old，旧版本遗留调试日志，
    // 以及 %LOCALAPPDATA%\Wisland\logs 下超过 10 天的日志。
    logcleanup::cleanupOldLogs(10);

    enablePerMonitorDpi();
    // Windows 默认 15.6ms 定时器粒度会让 60fps 动画掉成 30fps；与原版 Qt 一样启用 1ms 多媒体定时器精度
    timeBeginPeriod(1);
    OleInitialize(nullptr);

    if (wchar_t* fs = _wgetenv(L"WISLAND_FACESHOT")) {
        if (*fs) {
            int rc = faceShot(fs);
            CoUninitialize();
            return rc;
        }
    }

    Config cfg;
    cfg.load();
    redact::clearSecrets();
    redact::registerFromConfig(cfg);

    // 配置版本与快照（对齐原版 Config.version/snapshot + diff_sections）：
    // 设置变化时与“上次实际生效的快照”求差集，只通知真正变了的段对应的服务重读。
    js::Value appliedSnap = cfg.root;
    auto diffSections = [](const js::Value& oldV, const js::Value& newV) {
        std::vector<std::string> changed;
        auto dumpOf = [](const js::Value& v, const std::string& key, std::string& out) {
            if (v.type != js::Value::Type::Obj) return false;
            for (const auto& kv : v.obj)
                if (kv.first == key) {
                    out = kv.second.dump(0);
                    return true;
                }
            return false;
        };
        if (oldV.type == js::Value::Type::Obj) {
            for (const auto& kv : oldV.obj) {
                std::string nb;
                if (!dumpOf(newV, kv.first, nb) || nb != kv.second.dump(0)) changed.push_back(kv.first);
            }
        }
        if (newV.type == js::Value::Type::Obj) {
            for (const auto& kv : newV.obj) {
                std::string ob;
                if (!dumpOf(oldV, kv.first, ob)) changed.push_back(kv.first);
            }
        }
        return changed;
    };

    Island island;
    Settings settings;
    Dock dock;
    if (!island.create(inst, &cfg)) {
        MessageBoxW(nullptr, L"灵动岛窗口创建失败", L"灵动moss (C++)", MB_ICONERROR | MB_OK);
        ipc::releaseMutex();
        CoUninitialize();
        timeEndPeriod(1);
        return 1;
    }
    settings.prepare(inst, &cfg);
    island.attachSettings(&settings);
    auto applyConfigChanges = [&island, &dock, &cfg, &appliedSnap, &diffSections]() {
        auto changed = diffSections(appliedSnap, cfg.root);
        island.reload(changed);
        appliedSnap = cfg.root;
        dock.reload();
    };
    settings.setOnChange(applyConfigChanges);
    settings.setOnOpenLaunch([&island]() { island.openPage("launch"); });
    settings.setOnOpenFocus([&island]() { island.openPage("focus"); });
    settings.setOnOpenPage([&island](const std::string& page) { island.openPage(page.c_str()); });
    settings.setOnNotifyClear([&island]() { island.clearNotifyHistory(); });
    settings.setOnOverlayReset([&island]() { island.overlayResetPosition(); });
    settings.setDiagIsland([&island]() { return island.diagSummary(); });
    settings.setDiagDock([&dock]() { return dock.diagSummary(); });
    settings.setDiagNotify([&island]() { return island.notifySummary(); });
    settings.setPcBatteryHook([&island](int& pct, bool& charging) { return island.pcBatteryInfo(pct, charging); });
    settings.setLiveModelHook(
        [&island]() { return island.liveService().modelInfo(); },
        [&island](bool toggleDownload) {
            auto& live = island.liveService();
            if (!toggleDownload) {
                if (live.downloading()) live.cancelDownload();
                return;
            }
            if (!live.downloading()) live.startDownload();
        });
    settings.setLearnHooks(
        [&island]() {
            auto cards = island.learnService().cards();
            int todo = 0;
            for (const auto& c : cards)
                if (c.exported < 2) ++todo;
            return std::make_pair((int)cards.size(), todo);
        },
        [&island, &cfg]() {
            auto ids = island.learnService().unsyncedIds();
            if (ids.empty()) return;
            island.learnService().syncAsync(ids, cfg.root.strOr("learn.ankiconnect_url", ""),
                                            cfg.root.strOr("learn.deck", "Default"), false);
        });
    settings.setAnkiRuntimeHook([&island]() { return island.learnService().syncing(); },
                                [&island]() { return island.learnService().lastSyncError(); });
    settings.setWirelessHook([&island]() { return island.wirelessDevices(); },
                             [&island]() { island.triggerWirelessScan(); });
    settings.setCameraHook([&island]() { return island.cameraSnapshot(); },
                           [&island]() { island.cameraRefreshNow(); });
    // 设置窗口延迟到首次打开时才创建，空闲时不占内存
    if (GetEnvironmentVariableW(L"WISLAND_SETTINGS", nullptr, 0)) settings.show();
    if (dock.create(&cfg)) {
        dock.setOnSettings([&settings]() { settings.showTab("dock"); });
        dock.setOnOpenLaunch([&island]() { island.openPage("launch"); });
        island.setOnLauncherChanged([&dock]() { dock.reload(); });
        island.setOnExpandedChanged([&dock](bool on) { dock.setIslandExpanded(on); });
        dock.setIslandExpanded(island.isExpanded());
        // 调试：直接弹开某个 launcher 项的编辑对话框
        if (wchar_t eb[16]; GetEnvironmentVariableW(L"WISLAND_EDITIDX", eb, 16))
            dock.openLauncherEdit(_wtoi(eb));
    }

    // 首次启动引导（对齐原版 app.maybe_show_onboarding）：全新安装 / ui.onboarded=False 时弹出，
// 老配置升级在 config.load 里已视为完成引导。WISLAND_ONBOARD 可强制弹出用于调试。
    Onboarding onboarding;
    if (GetEnvironmentVariableW(L"WISLAND_ONBOARD", nullptr, 0) || !cfg.root.boolOr("ui.onboarded", true)) {
        if (onboarding.create(
                inst, &cfg, applyConfigChanges,
                [&island, &dock](const std::string& mode) {
                    g_theme.set(mode);
                    island.previewTheme();
                    dock.reload();
                }))
            onboarding.show();
    }

    // 单实例 IPC 服务端：再次启动 / 命令行 --toggle --quit 通过命名管道把命令转交给本实例
    ipc::Server ipcServer;
    ipcServer.start(island.hwnd());

    // 启动时自动检测更新（对齐原版 app._auto_check_update）：后台检查，发现新版本在灵动岛弹出活动提示
    // 用共享门闩保证退出清理后后台线程不会再触碰已销毁的 Island（避免 detached 线程 UAF）
    struct UpdateGate {
        std::mutex mx;
        std::condition_variable cv;
        bool alive = true;
    };
    auto updateGate = std::make_shared<UpdateGate>();
    std::thread autoUpdateTh;
    {
        bool envOff = GetEnvironmentVariableW(L"WISLAND_NO_AUTO_UPDATE", nullptr, 0) != 0;
        const js::Value* uv = cfg.root.path("updates.auto_check");
        bool autoChk = uv ? cfg.root.boolOr("updates.auto_check", true) : cfg.root.boolOr("app.auto_check_update", true);
        if (!envOff && autoChk) {
            Island* ip = &island;
            updater::resetBackgroundChecks();
            autoUpdateTh = std::thread([ip, updateGate]() {
                {
                    std::unique_lock<std::mutex> lk(updateGate->mx);
                    // 退出时由通知立即唤醒，不必等满 5 秒
                    if (updateGate->cv.wait_for(lk, std::chrono::seconds(5), [&] { return !updateGate->alive; }))
                        return;
                }
                auto r = updater::checkUpdateBackground();
                if (r.ok && r.has_update) {
                    std::lock_guard<std::mutex> lk(updateGate->mx);
                    if (updateGate->alive) ip->postUpdateAvailable(r.latest);
                }
            });
        }
    }

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    // 统一退出协调：阻止新任务 → 停止后台服务 → 释放资源 → 关键持久化 → 释放系统资源。
    // watchdog 由协调器以可取消方式管理，只在真正超时时终止，并记录未完成阶段。
    lifecycle::ExitCoordinator exitCoord(15000, 25000);
    exitCoord.setPlan({"block-new-tasks", "stop-auto-update", "stop-ipc", "destroy-onboarding", "destroy-dock",
                       "destroy-settings", "persist-config-early", "destroy-island", "persist-config",
                       "release-system"});
    exitCoord.beginExit();

    exitCoord.stage("block-new-tasks", [&] {
        ipcServer.stopAccepting();
        {
            std::lock_guard<std::mutex> lk(updateGate->mx);
            updateGate->alive = false;
        }
        updateGate->cv.notify_all();
        updater::cancelBackgroundChecks();
        // 先让岛内歌词/翻译/股票等任务池和设置页后台任务收到停止信号，在途网络超时并行等待
        island.beginShutdown();
        settings.beginShutdown();
    });
    exitCoord.stage("stop-auto-update", [&] {
        if (autoUpdateTh.joinable()) autoUpdateTh.join();
    });
    exitCoord.stage("stop-ipc", [&] { ipcServer.stop(); });
    exitCoord.stage("destroy-onboarding", [&] { onboarding.destroy(); });
    exitCoord.stage("destroy-dock", [&] { dock.destroy(); });
    exitCoord.stage("destroy-settings", [&] { settings.destroy(); });
    // 在销毁岛内可能阻塞的设备/网络服务之前，先落盘一次用户配置，保证即使后续服务超时被 watchdog
    // 终止，用户设置也已安全保存；岛销毁完成后还会再保存一次以覆盖销毁期间的最后变更。
    exitCoord.stage("persist-config-early", [&] {
        exitCoord.beginCriticalPersistence();
        try {
            if (!cfg.save()) exitCoord.markFailed("persist-config-early: save failed");
        } catch (...) {
            exitCoord.markFailed("persist-config-early: exception");
        }
        exitCoord.endCriticalPersistence();
    });
    exitCoord.stage("destroy-island", [&] { island.destroy(); });
    exitCoord.stage("persist-config", [&] {
        // 关键持久化：原子写入 + 备份由 Config::save 负责；watchdog 在此阶段获得有限延长（总上限 20s）
        exitCoord.beginCriticalPersistence();
        try {
            if (!cfg.save()) exitCoord.markFailed("persist-config: save failed");
        } catch (...) {
            exitCoord.markFailed("persist-config: exception");
        }
        exitCoord.endCriticalPersistence();
    });
    exitCoord.stage("release-system", [&] {
        ipc::releaseMutex();
        CoUninitialize();
        timeEndPeriod(1);
    });
    return exitCoord.finish(exitCoord.failed() ? 1 : 0);
}
