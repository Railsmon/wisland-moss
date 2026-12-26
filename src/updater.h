#pragma once
#include <windows.h>

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// 更新检测与下载（对齐原版 0.5.2 services/updater.py + apply_update.py）
//  GitHub API → Atom → Releases 页面三级检测；直连优先，失败后尝试国内加速镜像；
//  下载支持取消 / 断点续传 / 大小与 SHA256 校验；安装由独立进程等主程序退出后接管。
namespace updater {

struct UpdateInfo {
    bool ok = false;
    bool has_update = false;
    std::wstring current, latest, url;
    std::wstring asset_name, asset_url, asset_sha256;
    std::wstring notes, error;
    long long asset_size = 0;
};

std::wstring appVersion();
UpdateInfo checkUpdate();
// 启动时后台自动检查：单个请求超时更短，且可被 cancelBackgroundChecks() 在两次请求间取消
UpdateInfo checkUpdateBackground();
void cancelBackgroundChecks();
void resetBackgroundChecks();

std::wstring sha256File(const std::wstring& path);
bool verifySha256(const std::wstring& path, const std::wstring& expected);

// H-01：更新链路 fail-closed 校验（供单测与下载前检查复用）
bool isHexSha256(const std::wstring& s);                // 必须恰好 64 位十六进制
std::wstring normalizeSha256(const std::wstring& raw);  // 去空白/小写/去 "sha256:" 前缀，非法返回空
bool isTrustedAssetUrl(const std::wstring& url);        // 仅官方仓库 releases/download 的 https 地址
std::wstring userDownloadDir();

// 离线公钥签名清单（ECDSA P-256 / SHA-256，公钥内嵌于程序，私钥仅保存在本机离线目录）
struct SignedAsset {
    std::wstring name, url, sha256;
    long long size = 0;
};
// 校验 manifestBytes 上的 ECDSA P-256 签名（sigHex 为 64 字节 r||s 的十六进制文本）
bool verifyManifestSignature(const std::string& manifestBytes, const std::string& sigHex);
// 校验签名并解析更新清单，返回与 tag 匹配的受信资产（名称/哈希/大小均来自已签名清单）
bool resolveSignedUpdateAsset(const std::string& manifestBytes, const std::string& sigHex,
                              const std::wstring& tag, SignedAsset& out);

class Download {
public:
    ~Download();
    void start(const std::wstring& url, const std::wstring& dest, const std::wstring& sha, long long size);
    void cancel() { cancel_.store(true); }
    void join();

    std::atomic<long long> received{0};
    std::atomic<long long> total{0};
    std::atomic<double> speed{0.0};
    std::atomic<int> result{0};  // 0 进行中 / 1 完成 / 2 取消 / 3 失败
    std::mutex mx;
    std::wstring finalPath;
    std::wstring error;

private:
    void run(std::wstring url, std::wstring dest, std::wstring sha, long long size);
    bool fetch(const std::wstring& url, const std::wstring& temp);
    std::thread th_;
    std::atomic<bool> cancel_{false};
};

std::wstring extractZip(const std::wstring& zipPath, std::wstring& err);
std::wstring findInstaller(const std::wstring& folder);
std::wstring findAppRoot(const std::wstring& folder);

// 先让主程序退出，再由独立进程（自身 --apply-update 模式）覆盖安装 / 运行安装器并重新打开
bool launchApplyAfterExit(const std::wstring& mode, const std::wstring& src, const std::wstring& destDir,
                          const std::wstring& restartExe);
int runApplyUpdate(const std::vector<std::wstring>& args);

}  // namespace updater