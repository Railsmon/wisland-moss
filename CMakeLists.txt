cmake_minimum_required(VERSION 3.20)
project(wisland_cpp CXX)
enable_language(RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_executable(wisland WIN32
    src/app.rc
    src/main.cpp
    src/json.cpp
    src/config.cpp
    src/theme.cpp
    src/gfx.cpp
    src/gfx_extra.cpp
    src/styled_menu.cpp
    src/hint_window.cpp
    src/dialog.cpp
    src/pet.cpp
    src/metrics.cpp
    src/audio.cpp
    src/radio.cpp
    src/clash.cpp
src/camera.cpp
    src/notify.cpp
    src/mailcheck.cpp
    src/settings.cpp
    src/onboarding.cpp
    src/defaults_data.cpp
    src/island.cpp
    src/dock.cpp
    src/dock_edit.cpp
    src/weather.cpp
    src/media.cpp
    src/media_feeds.cpp
    src/shape.cpp
    src/wireless.cpp
    src/lyrics.cpp
    src/updater.cpp
    src/ipc.cpp
    src/lifecycle.cpp
    src/live.cpp
    src/live_text.cpp
    src/learn.cpp
    src/overlay.cpp
    src/redact.cpp
    src/proc_util.cpp
    src/urlpolicy.cpp
    src/logcleanup.cpp
    src/lhm.cpp
)

target_compile_definitions(wisland PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
target_compile_options(wisland PRIVATE /utf-8 /W3 /EHsc /O2)

target_link_libraries(wisland PRIVATE
    d2d1 dwrite windowscodecs dwmapi pdh shell32 user32 gdi32 ole32 oleaut32 advapi32 shlwapi comctl32 comdlg32 wininet winhttp windowsapp wbemuuid
    secur32 crypt32 ws2_32 wevtapi propsys iphlpapi wlanapi winmm
    mfplat mfsensorgroup mfuuid version normaliz
)

set_target_properties(wisland PROPERTIES OUTPUT_NAME "WislandCpp")


