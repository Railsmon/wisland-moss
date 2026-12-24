# 灵动moss (C++) 源码包

Windows 原生 C++20 / Win32 + Direct2D 实现，版本 0.5.6。

## 目录

- `src/`：源码（`.cpp` / `.h` / `.rc` / `.ico`）
- `third_party/`：第三方接口头文件
- `CMakeLists.txt`、`build.bat`：构建配置

## 构建

1. 安装 Visual Studio 2022 生成工具（勾选「使用 C++ 的桌面开发」）、CMake 与 Ninja。
2. 若 Visual Studio 未安装在默认路径，请修改 `build.bat` 中的 `VS` 变量。
3. 运行 `build.bat`，产物位于 `build\WislandCpp.exe`。

## 说明

- 应用数据与 `config.json` 位于 exe 同目录，首次运行自动创建；分发时请勿附带含个人配置或密钥的 `config.json`。
- 界面与系统集成使用 Direct2D、DirectWrite、DWM、WASAPI 等系统自带组件。
- 实时字幕与日语词典功能可选依赖 `dlls\sherpa-onnx-c-api.dll`、`dlls\onnxruntime.dll`、`libmecab.dll`、`unidic_lite\`。