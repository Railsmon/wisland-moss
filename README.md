# 灵动moss (wsl-moss) · Windows 桌面灵动岛

贴合 Windows 10 / 11 的桌面液态毛玻璃灵动岛与 Nexus 风格 Dock 栏，基于 Python + PySide6 构建。

项目地址：<https://github.com/Railsmon/wisland-moss>

---

## 安装与卸载

### 1. 独立安装包（推荐）

前往 [GitHub Releases](https://github.com/Railsmon/wisland-moss/releases/latest) 下载 `wsl-moss-0.4.3-windows-x64-setup.exe`（自带 Python 运行时与全部依赖，开箱即用）：

- **首次安装**：选择安装目录（默认 `%LOCALAPPDATA%\Programs\Wisland`），支持创建桌面与开始菜单快捷方式。
- **版本检测与覆盖升级**：安装向导会自动检测已安装版本号，支持覆盖升级并保留原有 `config.json` 与 `data` 数据。
- **卸载**：可在 **设置 → 关于与更新 → 卸载软件**（会自动调用安装目录下的 `unins000.exe`）、安装目录下的 `unins000.exe`，或 **Windows 设置 → 应用 → 已安装的应用** 中直接卸载，支持选择保留个人配置与数据。

### 2. 轻量源码 / 自配环境运行

1. 安装 **Python 3.10 或更新版本**：<https://www.python.org/downloads/windows/>（勾选 `Add python.exe to PATH`）。
2. 下载 [GitHub Releases](https://github.com/Railsmon/wisland-moss/releases/latest) 中的 `wsl-moss-0.4.3-no-runtime.zip` 并解压，或克隆仓库：
   ```bash
   git clone https://github.com/Railsmon/wisland-moss.git
   ```
3. 安装依赖（如 `PySide6`、`psutil` 等）后运行：
   ```bash
   python run.pyw
   ```

---

## 核心功能

- **双形态外观与丝滑动画**：
  - **胶囊 (`capsule`)**：悬浮于屏幕边缘，全圆角药丸造型；
  - **刘海 (`notch`)**：紧贴屏幕边缘，方正内嵌顶角造型；
  - 支持悬停缓冲蓄势动画、极简细边、跨屏拖拽吸附、浅色 / 深色 / 胭脂 / 晴空主题。
- **Nexus 风格 Dock 栏**：
  - 支持在设置中开启/关闭、调节图标大小、悬停放大倍率、圆角、背景样式（毛玻璃 / 纯色 / 药丸 / 托盘 / 全透明 `0%`）及窗口层级（默认不强行置顶，支持自动隐藏）；
  - 支持直接拖入软件/文件夹添加、拖出 Dock 栏移除、组内拖拽排序；
  - **右键 Dock 图标** 可自定义名称、目标路径与图标文件（`.ico` / `.png` / `.jpg` / `.exe`）；应用类图标支持「以管理员身份打开」（弹 UAC）。
- **收起态轮换**：时间/天气与小形象按设定间隔自动轮换，也可固定「总是显示表情」或「总是显示信息」；小形象视线始终跟随鼠标。
- **快速启动**：独立快速启动页，支持拖放应用与文件夹，自动提取高清图标。
- **无线设备电量**：支持蓝牙 / BLE 与 2.4G 无线接收器设备电量识别与休眠缓存，常驻展示在灵动岛上；蓝牙耳机优先占位，充电中高亮显示，可设置收起态电量位数量（1–3）。
- **蓝牙设备面板**：点控制中心「蓝牙」磁贴会列出已配对设备与电量，可扫描附近设备并直接发起配对；系统不允许配对时一键跳到 Windows 蓝牙设置。
- **专注与健康提醒**：内置番茄钟计时与喝水、久坐健康提醒。
- **消息提醒与智能唤起**：
  - 监听 Windows Toast 通知（需在 QQ 设置 → 消息通知开启「系统通知」）与任务栏闪烁；
  - 点击 QQ / 微信通知或 Dock 图标时，已运行状态下直接通过热键（QQ 默认 `Ctrl+Alt+Z`、微信默认 `Ctrl+Alt+W`）唤起真实聊天窗口，避免重复打开登录框或白屏。
- **顶部导航栏自定义**：右键导航栏开启「调整栏位顺序」，支持平滑弹簧动画拖拽重排。
- **可视化设置与同步**：
  - 全部设置项采用独立分页与可直接输入数字的调节器；
  - 支持 **导出配置 / 导入配置**（JSON），方便换机同步；
  - **关于与更新** 支持检测 `Railsmon/wsl-moss` 最新版本，并自动通过本地 Clash 代理或国内 GitHub 加速镜像下载更新包。
- **更多效率工具**：音乐控制与滚动歌词、日语实时字幕与翻译、系统性能监控、待办事项、日程月历、剪贴板历史、天气与自选股行情、AI 额度统计。

---

## 许可

MIT License，详见 [LICENSE](LICENSE)。


