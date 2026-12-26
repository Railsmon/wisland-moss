# 灵动moss (C++) 源码包

Windows 原生 C++20 / Win32 + Direct2D 实现，版本 0.5.8。

## 目录

- `src/`：源码（`.cpp` / `.h` / `.rc` / `.ico`）
- `third_party/`：第三方接口头文件
- `CMakeLists.txt`、`build.bat`：构建配置

## 构建

1. 安装 Visual Studio 2022 生成工具（勾选「使用 C++ 的桌面开发」）、CMake 与 Ninja。
2. 若 Visual Studio 未安装在默认路径，请修改 `build.bat` 中的 `VS` 变量。
3. 运行 `build.bat`，产物位于 `build\WislandCpp.exe`。

## 0.5.8 主要更新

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