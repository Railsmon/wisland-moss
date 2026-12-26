# 灵动moss (C++) 源码包

Windows 原生 C++20 / Win32 + Direct2D 实现，版本 0.5.10。

## 目录

- `src/`：源码（`.cpp` / `.h` / `.rc` / `.ico`）
- `third_party/`：第三方接口头文件
- `CMakeLists.txt`、`build.bat`：构建配置

## 构建

1. 安装 Visual Studio 2022 生成工具（勾选「使用 C++ 的桌面开发」）、CMake 与 Ninja。
2. 若 Visual Studio 未安装在默认路径，请修改 `build.bat` 中的 `VS` 变量。
3. 运行 `build.bat`，产物位于 `build\WislandCpp.exe`。

## 0.5.10 主要更新

- 启动时自动清理日志：删除 `data` 目录下超过 10 天的 `*.log` / `*.log.old`，清理旧版本遗留且不再写入的调试日志，并清理 `%LOCALAPPDATA%\Wisland\logs` 下超过 10 天的日志
- 实时字幕翻译提速：缩短断句等待（500ms 停顿、最长 3 秒缓冲），定稿译文流式上屏，台词结束后不再立即取消草稿实时翻译
- 文本翻译新增目标语言下拉开关：支持自动（中↔英）、简体中文、繁體中文、English、日本語、한국어、Français、Deutsch、Español、Русский，选择会保存并在翻译与翻译剪贴板时生效

### 0.5.9 更新内容

- 安全加固（11 项审计问题）：更新链路与 LHM 组件强制摘要校验、诊断导出对 `key` 字段脱敏、翻译/额度等自定义地址仅允许 HTTPS 或回环地址并可携带凭据、实时字幕模型下载校验 SHA-256、凭据落盘改用 Windows DPAPI 加密、JSON 解析深度/节点上限、IPC 管道 ACL 与长度限制、DLL 系统目录安全加载、恢复证书吊销检查等
- 新增应用内离线公钥签名机制（ECDSA P-256）：更新安装包与 LibreHardwareMonitor 组件先校验发布清单签名，再按清单校验 SHA-256；签名缺失或失败时不自动下载并回退手动下载/内嵌固定版本
- 旧版本明文保存的 API Key / 邮箱密码在首次加载时自动迁移为当前 Windows 用户加密存储

### 0.5.8 更新内容

- 修复部分设备 Dock 栏无法拖入或点击「添加」无效的问题
- Dock 栏默认关闭，升级旧配置不会自动展开，并保留原有 Dock 设置
- 升级时继承旧版页面显示设置：旧版未启用的页面保持隐藏，不再把全部页面塞进灵动岛
- 统一整体界面样式（卡片圆角、输入框、胶囊按钮、页签与图标按钮），页边距与控件高度保持一致
- 天气、股票、额度刷新按钮统一为圆形浅底 + 开口环形箭头，刷新期间持续旋转直到完成

### 0.5.7 更新内容

- 实时字幕日语模型升级为 **Haas-ja-v1.0 INT8**（sherpa-onnx `nemo_transducer`），首次使用在应用内下载模型
- 实时字幕：改进日语句子断句；修复低采样率重采样越界崩溃；音频设备选择改为下拉列表并默认跟随系统输出
- 性能页新增 **CPU 温度可选组件**：可在设置 → 性能 中下载并启动 LibreHardwareMonitor
- 邮件验证码识别支持邮箱大师本地数据库；新增自动复制 / 手动复制开关
- 修复右键设置菜单被灵动岛毛玻璃截入产生残影的问题
- 天气刷新按钮改为圆形开口环形箭头，刷新期间持续旋转

## 说明

- 应用数据与 `config.json` 位于 exe 同目录，首次运行自动创建；分发时请勿附带含个人配置或密钥的 `config.json`。
- 界面与系统集成使用 Direct2D、DirectWrite、DWM、WASAPI 等系统自带组件。
- 实时字幕与日语词典功能可选依赖 `dlls\sherpa-onnx-c-api.dll`、`dlls\onnxruntime.dll`、`libmecab.dll`、`unidic_lite\`；Haas 模型需 sherpa-onnx 运行库支持 `nemo_transducer`（随 0.5.7 更新）。
- CPU 温度可选组件为 LibreHardwareMonitor v0.9.6，由应用内按需下载，不随安装包分发。