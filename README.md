# QtWbServerLinet

WebFileServer 的 Qt 客户端与命令行测试工具：面向 HTTP 文件传输的桌面程序，支持**多线程分段下载**、**断点续传上传**与**登录会话鉴权**。基于 Qt 6 Widgets / Qt Network 与 C++17 编写，同一份源码可构建 Windows 与 Linux 两个平台，仓库同时提供图形界面版 `QtWbServerLinet` 与命令行版 `QtWbServerLinetCLI`。

- **下载**：Range 探测、1～16 线程分段并行、边下边写 `.part`、暂停 / 继续 / 取消、实时速度。
- **上传**：对齐服务端 `/upload/status` + `POST /upload` + `POST /upload/abort` 断点续传协议，支持暂停、续传、失败退避重试与整文件 MD5 合并前校验。
- **登录**：主窗口顶部填写账号密码，客户端自动 `POST /login` 取 `sessionid`，后续所有请求自动携带 Cookie。
- **双构建**：CMake（含 Qt Creator / VS 2026 预设）与 qmake 并存，`package.bat` / `package_linux.sh` 一键出 Release 包。

## 界面预览

| 下载页（含登录栏） | 上传页（断点续传） | QSS 主题 |
| :---: | :---: | :---: |
| ![下载页](screenshot_download.png) | ![上传页](screenshot_upload.png) | ![QSS 主题](screenshot_qss.png) |

## 功能特性

### 下载

| 能力 | 说明 |
| --- | --- |
| 链接与保存路径 | 输入 URL 后按链接自动建议保存到系统“下载”目录；手动修改后不再被自动覆盖 |
| Range 探测 | 先发 `GET Range: bytes=0-0`，在收到响应头的瞬间中止连接，避免服务端忽略 Range 时把整份文件读一遍 |
| 分段策略 | 响应为 `206` 且总大小已知时，把 `[0, total-1]` 均分为 N 段（N 取线程数 1～16，且不超过总字节数与 64 的较小值）；`200` 视为不支持 Range，退回单连接整份下载 |
| 并行写入 | 每个分段由独立的 Worker 发 `Range: bytes=pos-end`，按偏移 `seek` 后写入同一个 `<保存路径>.part`，全部收满后才原子重命名为目标文件 |
| 暂停 / 继续 | 暂停时中止全部连接并保留 `.part` 与各段偏移；继续时只对未完成分段从 `pos` 续传；不支持 Range 时只能从头重新下载 |
| 取消 / 失败 | 中止请求、关闭文件并删除 `.part`，状态栏与日志给出中文原因 |
| 进度与速度 | 每 200ms 刷新一次，显示百分比、已下载 / 总大小、MB/s 与 Mbps；总大小未知时使用不确定进度条 |

### 上传（断点续传）

| 能力 | 说明 |
| --- | --- |
| 文件标识 | 与服务端同款算法计算 16 位十六进制 `hash`：FNV-1a 64 依次混入文件名 UTF-8 字节、`-大小-` 以及首 / 中 / 尾三处各至多 1MB 的抽样内容 |
| 断点查询 | 上传前 `GET /upload/status?hash=xxx`，解析已收区间纯文本（如 `0-1048575,2097152-3145727`），求出 `[0, total-1]` 内尚未覆盖的缺口 |
| 分片上传 | 从当前缺口起点读取一片数据（界面固定 1MB / 片，CLI 默认 4MB），`POST /upload?hash=&name=&total=&start=&md5=`，`Content-Type: application/octet-stream`，请求体为该片原始字节 |
| 失败重试 | 单片失败按 `400ms × 已重试次数` 线性退避后重发同一片，默认重试 3 次（可配置 0～10）；重试用尽才判定失败 |
| 暂停 / 继续 | 暂停中止在途请求并保留服务端已确认的分片；继续时重新查询服务端进度，按实际缺口续传，关闭程序后重开同一文件同样可续 |
| 取消 | 额外调用 `POST /upload/abort?hash=xxx`，让服务端清理该文件的 `.part` / `.meta` / `.ranges` |
| 全文件 MD5 | 上传前用 `QCryptographicHash::Md5` 以 256KB 缓冲区流式读完整个文件，得到 32 位小写 MD5 并随每片提交；服务端在合并前校验，不一致时直接报错不重试 |
| 完成判定 | 每片须返回 `HTTP 200` 且正文以 `OK` 开头；全部字节发完后，最后一片的响应还须包含“上传完成”才判定成功 |
| 进度与速度 | 进度按“服务端已确认字节 + 当前在途分片已发字节”统计，大分片发送途中也能平滑刷新 |

### 登录与会话

| 能力 | 说明 |
| --- | --- |
| 登录栏 | 主窗口页签上方提供“登录账号 / 登录密码”输入框；可用环境变量 `HFW_USER` / `HFW_PASS` 预填，便于自动化截图与脚本 |
| 登录流程 | 点击“开始下载 / 开始上传”时若账号非空，先 `POST <origin>/login`（表单 `username`、`password`），使用 `ManualRedirectPolicy` 手动处理 302 并读取 `Set-Cookie: sessionid=...` |
| Cookie 注入 | 登录成功后把 `sessionid=...` 存入 `m_authCookie`，通过 `setAuthCookie()` 交给下载 / 上传任务；探测、分段下载、进度查询、分片上传与取消上传统一使用带 `Cookie` 的 `makeHttpRequest(url, cookie)` |
| 失败处理 | 登录失败只在日志区与状态栏提示（如 `登录失败（HTTP ...）`），不会启动任务；下载公网公开链接时账号留空即可 |
| 会话范围 | 会话仅保存在进程内存中，服务端重启或会话过期后需重新登录 |

### 跨平台

- **Windows**：Qt 6.5.3（MinGW 11.2 64 位或 MSVC 2019 64 位），`package.bat` 一键构建并生成免安装 zip 包。
- **Linux**：Qt 6.5 及以上（Widgets、Network），CMake 直接构建原生 ELF 程序；提供 `start-linux.sh` 启动器（自动探测 Wayland / X11，无桌面时回退 Xvfb）、`.desktop` 桌面入口与 `package_linux.sh` 打包脚本。

## 快速开始

### 使用预编译包

发布页（GitHub Releases / GitLab Releases）提供以下附件：

| 平台 | 文件 | 说明 |
| --- | --- | --- |
| Windows x64 | `QtWbServerLinet-win64.zip` | 免安装包，已内置 Qt 运行库、平台 / TLS 插件与样式表。解压后运行 `QtWbServerLinet.exe`（GUI）或 `QtWbServerLinetCLI.exe`（命令行） |
| Linux x64 | `QtWbServerLinet-linux-x64.tar.gz` | 原生 ELF 程序，解压后运行 `QtWbServerLinet-linux-x64/start-linux.sh`。需要目标系统已安装 Qt 6 运行库（Ubuntu / Debian：`sudo apt install libqt6widgets6 libqt6network6 qt6-qpa-plugins qt6-wayland`） |

首次使用请先在服务端网页端注册账号（例如 `http://<服务器IP>:10086/register`），然后在客户端顶部登录栏填写用户名与密码；下载公网公开链接时可留空。

Linux 下也可将 `QtWbServerLinet.desktop` 复制到 `~/.local/share/applications/`，在应用菜单中搜索 “QtWbServerLinet” 启动。

### 从源码构建（Windows）

环境：Qt 6.5.3（Widgets、Network）、MinGW 11.2 64 位或 MSVC 2019 64 位、CMake 3.16+。

**CMake 预设（推荐）**

```bat
:: 配置（默认指向 Qt 6.5.3 + MinGW 11.2 路径）
cmake --preset qt6.5.3-mingw-release

:: 编译 Release
cmake --build --preset qt6.5.3-mingw-release

:: 安装并自动部署到 dist\QtWbServerLinet-win64
cmake --install build\Desktop_Qt_6_5_3_MinGW_64_bit_Release --config Release --prefix dist\QtWbServerLinet-win64
```

- Qt Creator 打开工程后选择预设 **`qt6.5.3-mingw-release`** 即可。
- Visual Studio 2026 可选择预设 **`vs2026-qt6.5.3-msvc-release`**；F5 调试时通过 `VS_DEBUGGER_ENVIRONMENT` 自动把 Qt 运行库目录加入 `PATH`。

**一键打包**

```bat
package.bat
```

依次执行 CMake 配置、Release 编译、安装（调用 `windeployqt` 部署 Qt DLL、平台插件、TLS 等）并压缩，输出 `dist\QtWbServerLinet-win64\` 与 `dist\QtWbServerLinet-win64.zip`。

**qmake**

`QtWbServerLinet.pro`（GUI）与 `QtWbServerLinetCLI.pro`（命令行）可直接用 Qt Creator（Qt 6.5.3 MinGW 套件）打开，或命令行构建：

```bat
set PATH=D:\Qt\6.5.3\mingw_64\bin;D:\Qt\Tools\mingw1120_64\bin;%PATH%
mkdir build_qmake && cd build_qmake
qmake ..\QtWbServerLinet.pro CONFIG+=release
mingw32-make -j4
windeployqt release\QtWbServerLinet.exe
```

### 从源码构建（Linux）

环境：Qt 6.5+（Widgets、Network）、CMake 3.16+、g++。Ubuntu / Debian 可执行 `sudo apt install qt6-base-dev qt6-wayland cmake g++`。

```bash
# 方式一：手动构建并安装
cmake -S . -B build-linux -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$HOME/.local/opt/QtWbServerLinet"
cmake --build build-linux -j"$(nproc)"
cmake --install build-linux

# 方式二：一键构建并打包到 dist/QtWbServerLinet-linux-x64.tar.gz
./package_linux.sh
```

安装目录包含 `QtWbServerLinet`（GUI）、`QtWbServerLinetCLI`、`start-linux.sh`、`style.qss` 与 `QtWbServerLinet.desktop`：

```bash
# 图形界面：自动探测 Wayland / X11，无桌面环境时回退 Xvfb
"$HOME/.local/opt/QtWbServerLinet/start-linux.sh"

# 命令行版（--cli 后的参数原样转发给 QtWbServerLinetCLI）
"$HOME/.local/opt/QtWbServerLinet/start-linux.sh" --cli --upload http://192.168.137.227:10086 big.bin 4194304 3 myuser mypass
```

## 使用说明

### 图形界面

1. **登录**：在顶部登录栏填写已经注册的账号与密码；下载公网链接时可留空。
2. **下载页**：输入任意 `http/https` 链接，确认自动建议的保存路径（可手动修改），设置线程数（1～16，默认 4），点击“开始下载”。支持暂停、继续与取消；下载本服务端文件需要登录。
3. **上传页**：服务器地址只填 `协议://IP:端口`（不要带 `/download` 等路径），选择本地文件后点击“开始上传”。中途可暂停，之后继续或重选同一文件重新开始都会从服务端断点续传。

### 命令行版（QtWbServerLinetCLI）

```text
下载：QtWbServerLinetCLI <url> <输出文件> [线程数=4] [用户名] [密码]
上传：QtWbServerLinetCLI --upload <服务器地址> <本地文件> [分片字节=4194304] [重试次数=3] [用户名] [密码]
```

- 填写用户名密码时先同步 `POST <origin>/login` 获取 `sessionid`，再随请求携带 Cookie；下载外部公开链接可省略账号。
- 上传同样计算 FNV-1a 文件标识与整文件 MD5，输出 `[log]` / `[meta]` / 进度行 / `[完成]` / `[失败]`，结束时打印平均速度。
- 退出码：`0` 成功，`1` 失败（含登录失败与参数校验失败），`2` 参数不足。

示例：

```bat
set PATH=dist\QtWbServerLinet-win64;%PATH%
QtWbServerLinetCLI.exe --upload http://192.168.137.227:10086 big.bin 4194304 3 myuser mypass
QtWbServerLinetCLI.exe http://192.168.137.227:10086/download/big.bin out.bin 4 myuser mypass
```

### 环境变量

| 变量 | 作用 |
| --- | --- |
| `HFW_USER` | 预填 GUI 登录账号 |
| `HFW_PASS` | 预填 GUI 登录密码 |
| `HFW_SCREENSHOT` | 设为图片绝对路径时，窗口显示 1.5 秒后自动截图并退出 |
| `HFW_SCREENSHOT_TAB` | 设为 `upload` 时截图前先切到上传页签 |

## 系统设计

### 总体架构

```mermaid
flowchart LR
    subgraph UI["界面层（MainWindow）"]
        DT["下载页签<br/>URL、保存路径、线程数、进度、日志"]
        UT["上传页签<br/>服务器地址、本地文件、进度、日志"]
    end
    subgraph TASK["任务层"]
        D["DownloadTask<br/>Range 探测、分段下载、暂停续传"]
        U["UploadTask<br/>文件标识、断点查询、分片上传、重试"]
    end
    H["httputil.h<br/>makeHttpRequest / SpeedMeter"]
    N["Qt Network<br/>QNetworkAccessManager"]
    C["本地文件系统<br/>目标文件与 .part"]
    S[("HTTP 服务端")]
    DT <-->|"信号 / 槽"| D
    UT <-->|"信号 / 槽"| U
    D --> H
    U --> H
    D --> N
    U --> N
    D <--> C
    U --> C
    N <--> S
```

`MainWindow` 只负责界面搭建、输入校验与事件转发，并额外持有一个 `QNetworkAccessManager m_auth` 专门发送登录请求；`DownloadTask` 与 `UploadTask` 各自持有独立的 `QNetworkAccessManager`，通过 `metaReady`、`progress`、`statusChanged`、`logMessage`、`finished`、`failed`、`paused`、`canceled` 信号向界面上报状态。所有网络与文件操作都在 Qt 主线程的事件循环里以异步信号驱动，不存在跨线程竞争，也不阻塞界面。

### 模块职责

| 文件 | 职责 |
| --- | --- |
| `main_gui.cpp` | GUI 入口：创建 `QApplication`，设置 Fusion 风格，加载 QSS（exe 同目录 `style.qss` 优先，资源内嵌 `:/style.qss` 兜底），显示主窗口；支持自截图环境变量 |
| `main_cli.cpp` | 命令行入口：解析下载 / `--upload` 参数与可选用户名密码，同步登录后驱动 `DownloadTask` / `UploadTask`，把信号转为终端输出与退出码 |
| `mainwindow.h/.cpp`、`mainwindow.ui` | 主窗口与登录栏、两个页签的界面搭建、按钮联动、`loginThen()` 登录流程、带时间戳日志、进度与速度展示、保存路径自动建议 |
| `downloadtask.h/.cpp` | 单文件下载任务：探测、分段、写入、暂停 / 继续 / 取消、失败清理、速度统计；请求携带登录 Cookie |
| `uploadtask.h/.cpp` | 断点续传上传任务：标识与整文件 MD5 计算、区间解析与合并、缺口计算、分片发送、重试、暂停 / 继续 / 取消；请求携带登录 Cookie |
| `httputil.h` | 公共请求构造 `makeHttpRequest(url[, cookie])` 与速度统计器 `SpeedMeter`（纯头文件） |
| `style.qss`、`resources.qrc` | 界面样式表及其资源打包 |
| `CMakeLists.txt`、`CMakePresets.json` | CMake 构建：Qt6 Widgets / Network、C++17、AUTOMOC / AUTOUIC / AUTORCC；Windows 安装时调用 `windeployqt`；Linux 安装启动器、样式表与桌面入口 |
| `QtWbServerLinet.pro`、`QtWbServerLinetCLI.pro` | qmake 工程（GUI / CLI，Qt Creator 可直接打开） |
| `package.bat` | Windows 一键 Release 构建、部署并压缩为 `dist\QtWbServerLinet-win64.zip` |
| `package_linux.sh`、`start-linux.sh`、`QtWbServerLinet.desktop.in` | Linux 一键打包、图形界面启动器与桌面入口模板 |

### 状态机与核心数据

**DownloadTask 状态**：`Idle` → `Probing` → `Downloading` →（`Paused` ↔ `Downloading`）/ `Canceling` → `Finishing` → `Idle`。

- `Worker { start, end, pos, reply }`：一个分段的闭区间 `[start, end]`、下一个写入偏移 `pos` 与当前请求；
- `m_partPath = m_savePath + ".part"`：所有分段共写的临时文件，开始时先删除旧 `.part` 并按总大小预占长度；
- `m_finalUrl`：跟随重定向后的真实地址，后续分段请求均发往该地址。

**UploadTask 状态**：`Idle` → `Probing` → `Uploading` →（`Paused` ↔ `Probing`）/ `Canceling` → `Idle`。

- `Range { start, end }`：闭区间；`parseRanges` 解析服务端文本，`mergeInto` 合并重叠或相邻区间，`missingGaps` 求 `[0, total-1]` 中未被覆盖的区间；
- `m_reqKind`：区分当前在途请求是 `StatusRequest`（查进度）还是 `ChunkRequest`（发分片），统一在 `onReplyFinished` 中分派；
- `m_done` 为服务端已确认字节，`m_inflightSent` 为当前分片已发出字节，`m_pos` / `m_gapIndex` 记录当前缺口内的位置；
- `m_hash` 为 FNV-1a 抽样标识，`m_md5` 为整文件 MD5，`m_cookie` 为登录会话 Cookie；`MainWindow` 中对应保存 `m_authCookie`。

### 服务端接口约定

| 方法与路径 | 用途 | 关键参数 / 响应 |
| --- | --- | --- |
| `POST /login` | 登录获取会话 | 表单 `username`、`password`；`Set-Cookie: sessionid=...` |
| `GET /download/...` | 下载文件 | 支持 `Range: bytes=pos-end`，响应 `206` + `Content-Range` |
| `GET /upload/status?hash=xxx` | 查询已收分片 | 返回已收区间纯文本，如 `0-1048575,2097152-3145727` |
| `POST /upload?hash=&name=&total=&start=&md5=` | 上传一片 | 正文为原始字节（`application/octet-stream`）；成功响应以 `OK` 开头，最后一片含“上传完成” |
| `POST /upload/abort?hash=xxx` | 取消上传并清理断点 | 服务端删除对应 `.part` / `.meta` / `.ranges` |

除 `/login` 外，上述请求均要求服务端校验 `sessionid`；客户端在探测、分段下载、进度查询、分片上传与取消上传时统一携带登录 Cookie。

### 下载流程

```mermaid
flowchart TD
    A["点击开始下载<br/>start(url, savePath, threads)"] --> B{"URL 为 http/https 且保存路径非空？"}
    B -->|"否"| X["emit failed，界面恢复"]
    B -->|"是"| C["发送探测请求 GET Range: bytes=0-0<br/>收到响应头后立即 abort"]
    C --> D{"探测响应"}
    D -->|"206 且 Content-Range 可解析"| E["支持 Range，记录总大小"]
    D -->|"200"| F["不支持 Range，总大小取 Content-Length"]
    D -->|"416 或其他"| X
    E --> G["创建 目标.part，预占总大小并均分 N 段"]
    F --> H["单连接整份下载"]
    G --> I["各 Worker 发 Range: bytes=pos-end"]
    I --> J["readyRead：按本段偏移 seek + write 写入 .part"]
    H --> J
    J --> K{"全部 Worker 收满本段？"}
    K -->|"否"| J
    K -->|"是"| L["flush 关闭文件，.part 重命名为目标文件"]
    L --> M["emit finished，界面显示 100%"]
    I -.->|"暂停"| P["abort 连接，保留 .part 与各段 pos"]
    P -.->|"继续：未完成段从 pos 续传"| I
    I -.->|"取消或失败"| Q["关闭并删除 .part，回到空闲"]
```

1. **入口校验**：`DownloadTask::start()` 拒绝非 `http/https` 链接与空保存路径，线程数限制在 1～16，先重置旧任务状态并自动创建保存目录。
2. **探测**：发送 `Range: bytes=0-0`，在 `metaDataChanged` 中记录状态码、`Content-Range`、`Content-Length`、`Content-Disposition` 与最终 URL，拿到 `200/206/416` 后立即中止探测连接。
3. **判定**：`206` 从 `Content-Range` 末尾解析总大小并标记支持 Range；`200` 视为服务器忽略 Range，总大小取 `Content-Length`（可能未知）；`416` 及其他状态直接失败。成功时发出 `metaReady`，界面据此启用暂停并打印日志。
4. **准备下载**：创建并预占 `.part`；支持 Range 且有总大小时按线程数均分为闭区间（不足则至少 1 段），否则只建 1 个 Worker 走单流；启动 200ms 定时器并逐个 `startWorker`。
5. **接收与写入**：`readyRead` 读取全部可用字节，按本段剩余长度截断后 `seek(pos)` 写入并推进 `pos` 与 `m_done`；`finished` 时先读完残留数据、检查网络错误，再校验本段是否收满，未收满则失败。
6. **完成**：所有 Worker 完成且 `m_done` 覆盖总大小后，刷新并关闭文件；若目标文件已存在先删除，再把 `.part` 重命名为目标文件并发出 `finished`。
7. **暂停 / 继续 / 取消**：暂停中止全部连接但保留 `.part` 与进度；继续时对 `pos <= end` 的分段从当前位置重发 `Range`，不支持 Range 时清空进度从头下载；取消或失败统一关闭文件并删除 `.part`。

### 上传流程

```mermaid
flowchart TD
    A["点击开始上传<br/>start(server, localFile, 1MB, 3)"] --> B{"地址、文件、大小合法？"}
    B -->|"否"| X["emit failed"]
    B -->|"是"| C["计算文件标识 hash：<br/>FNV-1a 64 + 文件名 + 大小 + 首中尾抽样"]
    C --> D["计算整文件 MD5"]
    D --> E["GET /upload/status?hash=..."]
    E --> F["解析已收区间，求缺失区间 gaps"]
    F --> G{"gaps 为空且已收等于总大小？"}
    G -->|"是"| K["emit finished"]
    G -->|"否"| H["取当前缺口的一片，读取本地文件 len 字节"]
    H --> I["POST /upload?hash=&name=&total=&start=&md5=<br/>Content-Type: application/octet-stream"]
    I --> J{"HTTP 200 且响应以 OK 开头？"}
    J -->|"否，重试未用尽"| R["等待 400ms × 次数后退避重发"]
    R --> I
    J -->|"否，重试用尽"| X
    J -->|"是"| L["累加已确认字节，推进到下一缺口"]
    L --> M{"已传满 total？"}
    M -->|"否"| H
    M -->|"是且响应含“上传完成”"| K
    M -->|"是但无“上传完成”确认"| X
    H -.->|"暂停"| P["abort 在途请求，保留服务端已确认分片"]
    P -.->|"继续：重新查询服务端进度"| E
    H -.->|"取消"| Q["POST /upload/abort?hash=... 清理服务端断点"]
```

1. **入口校验**：服务器地址必须为含 host 的 `http/https`，仅保留 `协议://主机:端口` 作为基础地址；本地文件须存在、为普通文件且非空（0 字节文件被拒绝）；分片大小限制在 64KB～16MB，重试次数 0～10（界面固定 1MB、3 次）。
2. **计算标识与 MD5**：以只读方式打开文件，`computeHash` 按 FNV-1a 64 混入文件名、`-大小-` 及首 / 中 / 尾三处各至多 1MB 的抽样内容，输出 16 位十六进制字符串；随后 `computeFullMd5` 用 `QCryptographicHash::Md5` 以 256KB 缓冲流式读完整个文件得到 32 位小写 MD5；任一步读取失败直接报错。
3. **查询进度**：携带登录 Cookie 发送 `GET /upload/status?hash=...`。`handleStatus` 解析区间串并求缺口；若服务端已收字节超过本地文件大小，判定为标识冲突并提示清理服务端断点；无缺口且已收等于总大小时直接视为完成。
4. **发送分片**：从当前缺口起点读取 `min(分片大小, 缺口剩余)` 字节，`POST /upload?hash=&name=&total=&start=&md5=` 发送（携带 Cookie）；`uploadProgress` 更新在途已发字节供界面显示进度。
5. **处理响应**：成功要求 `HTTP 200` 且正文以 `OK` 开头；成功则累计 `m_done`、前移 `m_pos` 并推进到下一缺口；失败且未超过重试次数时按退避时间重发当前片，超过则失败并提示服务端已保留的进度。若响应含“未登录”或“MD5”，说明服务端已拒绝或清理分片，直接失败不重试。
6. **完成判定**：所有字节发送完毕且最后一次响应包含“上传完成”才调用 `finishSuccess()`；否则报错提示检查服务端日志或文件列表，避免把“发完”误判为“合并完成”。
7. **暂停 / 继续 / 取消**：暂停可发生在查进度或上传阶段，中止在途请求并停止定时器；继续重新查询服务端进度后按实际缺口续传；取消额外发送 `POST /upload/abort?hash=`（带 Cookie）清理服务端断点。失败不会触发 abort，因此重新开始同一文件仍可续传。

### 登录流程

1. 用户在顶部登录栏填写用户名与密码；点击开始下载 / 上传时调用 `MainWindow::loginThen(origin, log, status, onOk)`，账号为空则直接执行 `onOk()`（用于公开链接）。
2. 构造 `POST <scheme://host:port>/login`，`Content-Type: application/x-www-form-urlencoded`，正文为 URL 编码后的 `username`、`password`，并设置 `ManualRedirectPolicy` 防止 302 被自动跟随而读不到 `Set-Cookie`。
3. 在响应 `Set-Cookie` 中查找 `sessionid=`，截取到分号前得到 `sessionid=xxxx` 存入 `m_authCookie`，日志打印“登录成功，已获取会话 Cookie”，随后执行 `onOk()` 启动任务，并通过 `setAuthCookie()` 把 Cookie 交给任务。
4. 未找到会话 Cookie 时清空 `m_authCookie`，日志与状态栏提示“登录失败（HTTP …）：请检查用户名/密码，或先到网页端注册账号”，不启动任务。

### 实现要点

- **界面与逻辑分离**：`MainWindow` 不包含网络细节，任务类通过信号对外通知，便于复用到其他界面。
- **非阻塞事件驱动**：所有请求基于 `QNetworkAccessManager` 异步回调与状态机推进，不阻塞 GUI 线程。
- **探测即断开**：探测请求只取响应头便中止连接，避免服务器不支持 Range 时在探测阶段下载整个文件。
- **分段并行与原子落盘**：下载按闭区间并发写入同一 `.part`，全部收齐后才重命名为目标文件，不会留下“半截成品”。
- **协议对齐服务端**：上传的标识算法、整文件 MD5、区间语义（升序、不重叠、相邻合并）与缺口计算围绕服务端断点续传协议设计；下载与上传均携带登录会话 Cookie。
- **健壮性细节**：每个请求完成后先校验身份再分派；`abort` 前先断开信号防止回调重入；失败重试带线性退避；完成以服务端“上传完成”文本为准。
- **公共请求头**：`makeHttpRequest` 统一设置 User-Agent、`Accept: */*`、`Accept-Encoding: identity`（禁用压缩以保证字节语义一致）与安全重定向跟随策略。
- **速度统计**：`SpeedMeter` 根据两次采样的字节差与时间差计算 MB/s，下载与上传任务共用；每 200ms 采样一次。
- **体验细节**：实时速度（MB/s 与 Mbps）、按钮状态随任务阶段切换、带 `[HH:mm:ss]` 时间戳的日志、保存文件名随链接自动建议、界面状态联动。

## 项目结构

```text
QtWbServerLinet/
├── main_gui.cpp                 # GUI 入口
├── main_cli.cpp                 # 命令行入口
├── mainwindow.h/.cpp/.ui        # 主窗口、登录栏、两个页签
├── downloadtask.h/.cpp          # 下载任务（探测、分段、续传）
├── uploadtask.h/.cpp            # 上传任务（标识、MD5、分片、重试）
├── httputil.h                   # 公共请求构造与速度统计
├── style.qss / resources.qrc    # 样式表与资源
├── CMakeLists.txt / CMakePresets.json
├── QtWbServerLinet.pro / QtWbServerLinetCLI.pro
├── package.bat                  # Windows 一键打包
├── package_linux.sh             # Linux 一键打包
├── start-linux.sh               # Linux 图形界面启动器
├── QtWbServerLinet.desktop.in   # Linux 桌面入口模板
├── screenshot_*.png             # 界面截图
└── README.md
```

## 已知边界与注意事项

- 上传协议依赖服务端配合：分片响应须以 `OK` 开头，最后一片还须包含“上传完成”，否则客户端会判定失败；服务端返回含“MD5”或“未登录”的拒绝时客户端不再重试。
- 服务端对下载、删除、进度查询、分片上传与取消上传统一校验 `sessionid`；本客户端需先在顶部登录（CLI 通过追加用户名、密码参数登录），登录会话保存在进程内存中，服务端重启后需重新登录。
- 0 字节文件不支持断点续传上传；服务端报告已收字节大于本地文件大小时按标识冲突处理。
- 下载暂停 / 继续仅在服务器支持 `Range` 时可用；不支持 Range 时暂停后继续会从头重新下载。
- 下载失败会删除 `.part`，只有主动暂停才会保留断点进度。
- Qt 6.5.3 MSVC 搭配 Visual Studio 2026 时，可能需要修补 `qcompilerdetection.h` 以兼容新版 STL；改用原生支持 VS 2026 的更高版本 Qt 则无需该补丁。
- 预编译 Linux 包只包含程序本体、启动器与样式表，不内置 Qt 运行库；目标机器需预先安装 Qt 6 运行库与平台插件。

## 版本记录

| 版本 | 日期 | 说明 |
| --- | --- | --- |
| v1.0 | 2026-12-29 | 重写 README；新增 Linux 图形界面支持（`start-linux.sh`、`.desktop` 入口、`package_linux.sh`）；发布 Windows / Linux 双平台 Release 包 |
| v1.0 | 2026-12-28 | 同步登录会话、整文件 MD5 校验与命令行版；补充 Windows 免安装包 |
| v1.0 | 2026-12-26 | 首个版本：多线程分段下载、断点续传上传、图形界面与命令行工具 |
