# QtWbServerLinet

Qt Widgets 客户端工程（Qt 6.5.3 + MinGW 11.2 64-bit），已同时支持 **CMake** 与 **qmake**，并提供 Release 一键打包。

## 目录

| 文件 | 说明 |
|---|---|
| `mainwindow.ui` | Designer 界面文件 |
| `mainwindow.h/.cpp` | 界面逻辑 |
| `main.cpp` | 程序入口 |
| `QtWbServerLinet.pro` | qmake 工程（Qt Creator 可直接打开） |
| `CMakeLists.txt` | CMake 工程（Qt 6.5.3，Release 构建 + windeployqt 自动部署） |
| `CMakePresets.json` | CMake 预设：`qt6.5.3-mingw-release` |
| `package.bat` | 一键 Release 构建 + windeployqt 部署 + zip 打包 |

## 一、CMake（推荐，Release + 打包）

### Qt Creator 里
打开工程时选择 CMake preset **`qt6.5.3-mingw-release`**（Release 配置），构建即可。

### 命令行
```bat
:: 配置（预设已写死 Qt6.5.3 MinGW 路径）
cmake --preset qt6.5.3-mingw-release

:: 编译 Release
cmake --build --preset qt6.5.3-mingw-release

:: 安装 + windeployqt 自动部署到 dist\QtWbServerLinet-win64
cmake --install build\Desktop_Qt_6_5_3_MinGW_64_bit_Release --config Release --prefix dist\QtWbServerLinet-win64
```
> `cmake --install` 会自动调用 windeployqt，把 Qt6 DLL、platforms/qwindows.dll、styles、tls、编译器运行时 DLL 一起拷进 `dist\QtWbServerLinet-win64`，整个目录可直接拷给别的机器双击运行。
>
> 注意：本机 windeployqt 6.5.3 带 `--release` 参数会误报 “Unable to find the platform plugin”，工程里已去掉该参数；另外 `qt_generate_deploy_app_script` 在带空格路径（`C++VS pro`）下会生成未加引号的脚本报错，所以改成显式调用 windeployqt。

### 一键打包脚本
双击或命令行执行：
```bat
package.bat
```
输出：
- 目录：`dist\QtWbServerLinet-win64\`
- 压缩包：`dist\QtWbServerLinet-win64.zip`

## 二、qmake

`QtWbServerLinet.pro` 仍可直接用 Qt Creator 6.5.3 MinGW 套件打开；或在命令行：
```bat
set PATH=D:\Qt\6.5.3\mingw_64\bin;D:\Qt\Tools\mingw1120_64\bin;%PATH%
mkdir build_qmake && cd build_qmake
qmake ..\QtWbServerLinet.pro CONFIG+=release
mingw32-make -j4
windeployqt release\QtWbServerLinet.exe
```
（注意用 `qmake.exe`——之前 0 字节的 `D:\Qt\6.5.3\mingw_64\bin\qmake.exe` 已用 `qmake6.exe` 修复。）

## 三、当前源码状态

- `mainwindow.ui` 是 HTTP 下载测试器的界面（从 qt-client 拷来），`mainwindow.cpp` 目前只实现了 `on_browseBtn_clicked()` 空槽与 `setupUi`，业务逻辑待补。
- 已修复 `mainwindow.h` 缺少 `on_browseBtn_clicked()` 声明导致编译失败的问题。

## Visual Studio 2026（Open Folder + CMake）

工程在 VS 2026 里用 **CMake 预设 `vs2026-qt6.5.3-msvc-release`**（MSVC 19.52 + Qt 6.5.3 msvc2019_64 + 生成器 `Visual Studio 18 2026`）：

1. VS 2026 打开文件夹 `D:\C++VS pro\QtWbServerLinet`（Open Folder，不是 `.sln`）；
2. 顶部 CMake 配置下拉选择 **`Visual Studio 2026 + Qt 6.5.3 MSVC 64-bit Release (VS 选用)`**；
3. 菜单 CMake → 配置 / 全部重新配置；IntelliSense 会读取 CMake 生成的 Qt 6.5.3 MSVC 头文件路径，Qt 语法报错消失。

### 为什么 Qt 6.5.3 MSVC 默认不支持 VS 2026
Qt 6.5.3 的 MSVC 头文件使用了 VS 2026 STL 已移除的 `stdext::make_checked_array_iterator` / `make_unchecked_array_iterator`（STL4043），
会报 `error C3861: “stdext”: 找不到标识符`。已对头文件做兼容补丁（仅 `_MSC_VER >= 1950` 生效，旧 VS 不受影响）：

- 文件：`D:\Qt\6.5.3\msvc2019_64\include\QtCore\qcompilerdetection.h`
- 备份：`qcompilerdetection.h.bak_vs2026`
- 内容：`_MSC_VER >= 1950` 时把 `QT_MAKE_UNCHECKED_ARRAY_ITERATOR(x)` / `QT_MAKE_CHECKED_ARRAY_ITERATOR(x,N)` 退化为 `(x)`
- 重装 Qt 6.5.3 会覆盖此补丁；若换用 Qt 6.8+/6.10+ 原生支持 VS 2026 则不需要该补丁。

已验证：`vs2026-qt6.5.3-msvc-release` 预设配置 + Release 编译成功，`out\build\vs2026-qt6.5.3-msvc-release\Release\QtWbServerLinet.exe` 可启动。
（CMakeLists 里 `MSVC` 分支已设置 `VS_DEBUGGER_ENVIRONMENT`，F5 调试自动带 `D:/Qt/6.5.3/msvc2019_64/bin`。）
