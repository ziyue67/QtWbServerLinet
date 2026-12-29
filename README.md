# QtWbServerLinet

WebFileServer 的 Qt 桌面客户端与命令行测试工具（HTTP 上传 / 下载测试器），基于 Qt 6.5.3 Widgets 与 Qt Network，使用 C++17 实现。仓库同时提供两个可执行程序：GUI 版 `QtWbServerLinet.exe`（“下载”与“上传（断点续传）”两个页签）和命令行版 `QtWbServerLinetCLI.exe`（与 GUI 共用 DownloadTask / UploadTask，用于脚本验证与排错）。主窗口顶部有登录账号/密码栏：点击开始下载或开始上传时先 POST /login 取 sessionid，后续下载、进度查询、分片上传与取消上传请求会自动携带 Cookie（服务端已统一校验登录态）；下载公网公开链接时账号留空即可。上传时客户端会流式计算整份文件的 MD5 并随分片提交，服务端在合并前做全量校验。

## 1. 项目背景

- 服务端 WebFileServer 提供文件列表、下载与上传接口，需要一个桌面程序来验证下载链接的分段能力、断点续传流程以及上传接口的连通性。
- 项目以 Qt Widgets 构建图形界面，将业务逻辑独立为 `DownloadTask` 与 `UploadTask` 两个任务类，界面层 `MainWindow` 只负责输入、状态展示与信号转发。
- 全部网络与文件操作都在 Qt 主线程的事件循环中通过异步信号驱动，不阻塞界面；耗时逻辑被拆分为“探测 → 传输 → 收尾”的显式状态机。
- 技术栈：C++17、Qt 6.5.3（Widgets、Network）、CMake（含 Qt Creator 预设）与 qmake 双构建、MinGW 11.2 64 位；提供 Release 一键打包脚本。

## 2. 主要用途

1. **HTTP 下载测试**：对任意 `http/https` 链接探测是否支持 Range 与文件总大小；支持时用多连接分段并行下载并显示实时速度，可暂停、继续与取消。
2. **断点续传上传**：向实现 `/upload/status`、`/upload`、`/upload/abort` 分片续传协议的服务端上传文件；服务端已收区间会被保留，暂停、重开程序或网络恢复后可继续传剩余缺口；每片携带整文件 MD5，由服务端在合并前校验。
3. **命令行验证**：`QtWbServerLinetCLI.exe` 提供无界面的下载与 `--upload` 上传，支持追加用户名、密码参数完成登录，适合放进脚本做回归测试。
4. **Qt 客户端开发参考**：展示了 `QNetworkAccessManager` 异步请求、任务状态机、失败退避重试、进度与速度统计、QSS 主题加载以及 CMake 预设与 `windeployqt` 自动部署的完整做法。

## 3. 核心功能

### 3.1 下载页签

| 功能       | 说明                                                                                              |
| -------- | ----------------------------------------------------------------------------------------------- |
| 链接与保存路径  | 输入 URL 后自动建议保存到系统“下载”目录；可手动浏览修改，修改后不再被自动覆盖                                                      |
| Range 探测 | 先发 `GET Range: bytes=0-0`，收到响应头即中止连接，避免服务器忽略 Range 时把整份文件读一遍                                    |
| 分段策略     | 支持 Range 且总大小已知时，把 `[0, total-1]` 均分为 N 段（N 为 1～16 的线程数，且不超过总字节数与 64 的较小值）；不支持 Range 时退回单连接整份下载 |
| 并行写入     | 每个分段一个 Worker，各自发 `Range: bytes=pos-end`，按偏移写入同一个 `<保存路径>.part`；全部完成后原子重命名为目标文件                 |
| 暂停 / 继续  | 暂停中止全部连接并保留 `.part` 与各段进度；继续时只对未完成分段从 `pos` 续传；不支持 Range 时只能从头重下                                |
| 取消 / 失败  | 中止请求、关闭文件并删除 `.part`；失败时状态栏给出中文原因                                                               |
| 进度与速度    | 每 200ms 统计一次，显示百分比、已下载 / 总大小、MB/s 与 Mbps；总大小未知时显示不确定进度条                                         |

### 3.2 上传页签

| 功能      | 说明                                                                                                                                           |
| ------- | -------------------------------------------------------------------------------------------------------------------------------------------- |
| 文件标识    | 按服务端同款算法计算 16 位十六进制 `hash`：FNV-1a 64 依次混入文件名 UTF-8 字节、`-大小-` 以及首 / 中 / 尾各最多 1MB 抽样                                                           |
| 断点查询    | 上传前 `GET /upload/status?hash=xxx`，解析返回的已收区间串（如 `0-1048575,2097152-3145727`），计算 `[0, total-1]` 内的缺失区间                                         |
| 分片上传    | 从缺口起点读取一片数据（界面固定 1MB / 片），携带登录 Cookie，以 `POST /upload?hash=&name=&total=&start=&md5=` 发送，`Content-Type: application/octet-stream`，请求体为该片原始字节 |
| 失败重试    | 单片失败时按 `400ms × 已重试次数` 退避后重发同一片，默认重试 3 次；重试用尽才判定失败                                                                                           |
| 暂停 / 继续 | 暂停中止在途请求并保留服务端已确认分片；继续时重新查询服务端进度，按实际缺口续传                                                                                                     |
| 取消      | 额外调用 `POST /upload/abort?hash=xxx`，让服务端清理该文件的 `.part` / `.meta` / `.ranges`                                                                  |
| 全文件 MD5 | 上传前用 `QCryptographicHash::Md5` 流式读取整份文件，得到 32 位小写十六进制摘要，随每片以 `&md5=` 提交；服务端合并前校验不一致会返回 `ERR ...MD5...`，客户端直接报错不重试                            |
| 完成判定    | 每片需返回 `HTTP 200` 且响应正文以 `OK` 开头；全部字节发完后还需响应包含“上传完成”才判定成功                                                                                     |
| 进度与速度   | 进度按“已确认字节 + 当前在途已发字节”统计，每 200ms 刷新一次，大分片发送途中也能平滑显示                                                                                           |

### 3.3 登录与会话

| 功能        | 说明                                                                                                                                                               |
| --------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| 登录栏       | 主窗口页签上方有“登录账号 / 密码”两个输入框；可用环境变量 `HFW_USER` / `HFW_PASS` 预填，方便自动化截图与脚本                                                                                            |
| 登录流程      | 点击“开始下载 / 开始上传”时若账号非空，先 `POST <origin>/login`（表单 `username`、`password`），请求使用 `ManualRedirectPolicy` 手动处理 302 并读取 `Set-Cookie: sessionid=...`                     |
| Cookie 注入 | 登录成功后把 `sessionid=...` 存入 `m_authCookie`，通过 `setAuthCookie()` 传入 DownloadTask / UploadTask，探测、分段下载、进度查询、分片上传与取消上传统一用带 Cookie 的 `makeHttpRequest(url, cookie)` 重载 |
| 失败处理      | 登录失败只在日志区与状态栏提示（`登录失败（HTTP ...）`），不启动任务；未登录时服务端返回 302/401/ERR，任务也会给出明确错误                                                                                         |

### 3.4 命令行版（QtWbServerLinetCLI）

```text
下载：QtWbServerLinetCLI.exe <url> <输出文件> [线程数=4] [用户名] [密码]
上传：QtWbServerLinetCLI.exe --upload <服务器地址> <本地文件> [分片字节=4194304] [重试次数=3] [用户名] [密码]
```

- 填写用户名密码时先同步登录拿 `sessionid`，再随请求发送 Cookie；下载外部公开链接时可省略账号。
- 上传同样计算 FNV-1a 标识与整文件 MD5，日志输出 `全文件 MD5：...`、进度、完成与失败原因；退出码 0 成功、1 失败、2 参数错误。

### 3.5 公共能力

- **请求头统一**：`makeHttpRequest` 统一设置 User-Agent、`Accept: */*`、`Accept-Encoding: identity`（禁用压缩以保证字节语义一致）与安全重定向跟随策略。
- **速度统计**：`SpeedMeter` 根据两次采样的字节差与时间差计算 MB/s，下载与上传任务共用。
- **界面状态联动**：任务运行、暂停、完成、失败、取消分别对应按钮与输入框的启用 / 禁用；日志区带 `[HH:mm:ss]` 时间戳。
- **样式**：使用 Fusion 风格，优先加载 exe 同目录的 `style.qss`，不存在时使用 `resources.qrc` 内嵌的 `:/style.qss`。

## 4. 系统架构与模块结构

### 4.1 总体架构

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

`MainWindow` 只做界面与事件转发（以及登录请求）；`DownloadTask`、`UploadTask` 各自持有独立的 `QNetworkAccessManager`，通过 `metaReady`、`progress`、`statusChanged`、`logMessage`、`finished`、`failed`、`paused`、`canceled` 等信号向界面上报状态。`MainWindow` 额外持有一个 `QNetworkAccessManager *m_auth` 专门发登录请求，得到的 `sessionid` Cookie 通过 `setAuthCookie()` 注入两个任务。

### 4.2 模块划分

| 文件                                               | 职责                                                                                                                  |
| ------------------------------------------------ | ------------------------------------------------------------------------------------------------------------------- |
| `main_gui.cpp`                                   | GUI 程序入口：创建 `QApplication`（应用名 QtWbServerLinet），设置 Fusion 风格，加载 QSS（exe 同目录优先，资源内嵌兜底），显示主窗口；支持 `HFW_SCREENSHOT` 自截图 |
| `main_cli.cpp`                                   | 命令行入口：解析下载 / `--upload` 参数与可选用户名密码，同步登录后驱动 DownloadTask / UploadTask                                                |
| `mainwindow.h/.cpp`、`mainwindow.ui`              | 主窗口与登录栏、两个页签的界面搭建、控件联动、登录流程 `loginThen()`、日志追加、进度与速度展示、输入校验提示                                                       |
| `downloadtask.h/.cpp`                            | 单文件下载任务：探测、分段、写入、暂停 / 继续 / 取消、失败清理、速度统计；请求携带登录 Cookie                                                               |
| `uploadtask.h/.cpp`                              | 断点续传上传任务：标识与整文件 MD5 计算、区间解析与合并、缺口计算、分片发送、重试、暂停 / 继续 / 取消；请求携带登录 Cookie                                              |
| `httputil.h`                                     | 公共请求构造 `makeHttpRequest(url[, cookie])` 与速度统计器 `SpeedMeter`（纯头文件）                                                   |
| `style.qss`、`resources.qrc`                      | 界面样式表及其资源打包                                                                                                         |
| `CMakeLists.txt`、`CMakePresets.json`             | CMake 构建：Qt6 Widgets / Network、C++17、AUTOMOC / AUTOUIC / AUTORCC、安装时调用 `windeployqt`                                |
| `QtWbServerLinet.pro` / `QtWbServerLinetCLI.pro` | qmake 工程（GUI / CLI，Qt Creator 可直接打开）                                                                                |
| `package.bat`                                    | 一键 Release 构建、部署并压缩为 `dist\QtWbServerLinet-win64.zip`                                                               |

### 4.3 状态机与关键数据

**DownloadTask 状态**：`Idle` → `Probing` → `Downloading` →（`Paused` ↔ `Downloading`）/ `Canceling` → `Finishing` → `Idle`。

- `Worker { start, end, pos, reply }`：一个分段的闭区间 `[start, end]`、下一个写入偏移 `pos` 与当前请求；
- `m_partPath = m_savePath + ".part"`：所有分段共写的临时文件，开始时先删除旧 `.part` 并按总大小预占长度；
- `m_finalUrl`：跟随重定向后的真实地址，后续分段请求均发往该地址。

**UploadTask 状态**：`Idle` → `Probing` → `Uploading` →（`Paused` ↔ `Probing`）/ `Canceling` → `Idle`。

- `Range { start, end }`：闭区间；`parseRanges` 解析服务端文本，`mergeInto` 合并重叠或相邻区间，`missingGaps` 求 `[0, total-1]` 中未被覆盖的区间；
- `m_reqKind`：区分当前在途请求是 `StatusRequest`（查进度）还是 `ChunkRequest`（发分片），统一在 `onReplyFinished` 中分派；
- `m_done` 为服务端已确认字节，`m_inflightSent` 为当前分片已发出字节，`m_pos` / `m_gapIndex` 记录当前缺口内的位置；
- `m_hash` 为 FNV-1a 抽样标识，`m_md5` 为整文件 MD5，`m_cookie` 为登录会话 Cookie；`MainWindow` 里对应保存 `m_authCookie`。

## 5. 系统流程及分步解析

> 流程图使用 Mermaid 语法，在 Typora、GitHub 或安装了 Mermaid 插件的 VS Code 中可渲染；不渲染时以下分步解析同样完整。

### 5.1 应用启动流程

1. `main_gui.cpp` 的 `main()` 创建 `QApplication`，应用名为 `QtWbServerLinet`，设置 Fusion 风格。
2. 优先读取 `exe 同目录/style.qss`，不存在则读取资源中的 `:/style.qss` 并应用到全局样式。
3. 构造 `MainWindow`：`setupUi` 生成两页签界面；创建 `DownloadTask`、`UploadTask`（父对象为窗口）；把按钮、输入框与任务信号逐一连接；初始化保存路径建议与控件初始可用状态。
4. 进入事件循环，等待用户操作。

### 5.2 下载流程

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
2. **探测**：发送 `Range: bytes=0-0`。在 `metaDataChanged` 中记录状态码、`Content-Range`、`Content-Length`、`Content-Disposition` 与最终 URL，拿到 `200/206/416` 后立即中止探测连接。
3. **判定**：`206` 从 `Content-Range` 末尾解析总大小并标记支持 Range；`200` 视为服务器忽略 Range，总大小取 `Content-Length`（可能未知）；`416` 及其他状态直接失败。成功时发出 `metaReady`，界面据此启用暂停并打印日志。
4. **准备下载**：创建并预占 `.part`；支持 Range 且有总大小时按线程数均分成闭区间（不足则至少 1 段），否则只建 1 个 Worker 走单流；启动 200ms 定时器并逐个 `startWorker`。
5. **接收与写入**：`readyRead` 读取全部可用字节，按本段剩余长度截断后 `seek(pos)` 写入并推进 `pos` 与 `m_done`；`finished` 时先读完残留数据、检查网络错误，再校验本段是否收满，未收满则失败。
6. **完成**：所有 Worker 完成且 `m_done` 覆盖总大小后，刷新并关闭文件，若目标文件已存在先删除，再把 `.part` 重命名为目标文件并发出 `finished`。
7. **暂停 / 继续 / 取消**：暂停中止全部连接但保留 `.part` 与进度；继续时对 `pos <= end` 的分段从当前位置重发 `Range`，不支持 Range 时清空进度从头下载；取消或失败统一关闭文件并删除 `.part`。


### 5.3 上传流程

```mermaid
flowchart TD
    A["点击开始上传<br/>start(server, localFile, 1MB, 3)"] --> B{"地址、文件、大小合法？"}
    B -->|"否"| X["emit failed"]
    B -->|"是"| C["计算文件标识 hash：<br/>FNV-1a 64 + 文件名 + 大小 + 首中尾抽样"]
    C --> D["GET /upload/status?hash=..."]
    D --> E["解析已收区间，求缺失区间 gaps"]
    E --> F{"gaps 为空且已收等于总大小？"}
    F -->|"是"| K["emit finished"]
    F -->|"否"| G["取当前缺口的一片，读取本地文件 len 字节"]
    G --> H["POST /upload?hash=&name=&total=&start=<br/>Content-Type: application/octet-stream"]
    H --> I{"HTTP 200 且响应以 OK 开头？"}
    I -->|"否，重试未用尽"| J["等待 400ms × 次数后退避重发"] --> H
    I -->|"否，重试用尽"| X
    I -->|"是"| L["累加已确认字节，推进到下一缺口"]
    L --> M{"已传满 total？"}
    M -->|"否"| G
    M -->|"是且响应含“上传完成”"| K
    M -->|"是但无“上传完成”确认"| X
    G -.->|"暂停"| P["abort 在途请求，保留服务端已确认分片"]
    P -.->|"继续：重新查询服务端进度"| D
    G -.->|"取消"| Q["POST /upload/abort?hash=... 清理服务端断点"]
```

1. **入口校验**：服务器地址必须为含 host 的 `http/https`，仅保留 `协议://主机:端口` 作为基础地址；本地文件须存在、为普通文件且非空（0 字节文件被拒绝）；分片大小限制在 64KB～16MB，重试次数 0～10（界面传 1MB、3 次）。
2. **计算标识与 MD5**：以只读方式打开文件，`computeHash` 按 FNV-1a 64 混入文件名、`-大小-` 及首 / 中 / 尾三处各至多 1MB 的抽样内容，输出 16 位十六进制字符串；随后 `computeFullMd5` 用 `QCryptographicHash::Md5` 以 256KB 缓冲流式读完整个文件得到 32 位小写 MD5；任一步读取失败直接报错。
3. **查询进度**：携带登录 Cookie 发送 `GET /upload/status?hash=...`。`handleStatus` 解析区间串并求缺口；若服务端已收字节超过本地文件大小，判定为标识冲突并提示清理服务端断点；无缺口且已收等于总大小时直接视为完成。
4. **发送分片**：从当前缺口起点读取 `min(1MB, 缺口剩余)` 字节，`POST /upload?hash=&name=&total=&start=&md5=` 发送（携带 Cookie）；`uploadProgress` 更新在途已发字节供界面显示进度。
5. **处理响应**：成功要求 `HTTP 200` 且正文以 `OK` 开头；成功则累计 `m_done`、前移 `m_pos` 并推进到下一缺口；失败且未超过重试次数时按退避时间重发当前片，超过则失败并提示服务端已保留的进度。若响应含“未登录”或“MD5”，说明服务端已拒绝或清理分片，直接失败不重试。
6. **完成判定**：所有字节发送完毕且最后一次响应包含“上传完成”才调用 `finishSuccess()`；否则报错提示检查服务端日志或文件列表，避免把“发完”误判为“合并完成”。
7. **暂停 / 继续 / 取消**：暂停可发生在查进度或上传阶段，中止在途请求并停止定时器；继续重新查询服务端进度后按实际缺口续传；取消额外发送 `POST /upload/abort?hash=`（带 Cookie）清理服务端断点。失败不会触发 abort，因此重新开始同一文件仍可续传。

### 5.4 登录流程

1. 用户在顶部登录栏填写用户名与密码；点击开始下载/上传时调用 `MainWindow::loginThen(origin, log, status, onOk)`，账号为空则直接 `onOk()`（用于公开链接）。
2. 构造 `POST <scheme://host:port>/login`，`Content-Type: application/x-www-form-urlencoded`，正文为按 URL 编码的 `username`、`password`，并设置 `ManualRedirectPolicy` 防止 302 被自动跟随而读不到 `Set-Cookie`。
3. 响应 `Set-Cookie` 中查找 `sessionid=`，截取到分号前得到 `sessionid=xxxx` 存入 `m_authCookie`，日志打印“登录成功，已获取会话 Cookie”，随后执行 `onOk()` 启动任务并把 Cookie 交给 `setAuthCookie()`。
4. 未找到会话 Cookie 时清空 `m_authCookie`，日志与状态栏提示“登录失败（HTTP …）：请检查用户名/密码，或先到网页端注册账号”，不启动任务。

### 5.5 命令行登录与参数

`main_cli.cpp` 中的 `loginForCookie()` 用 `QNetworkAccessManager` + `QEventLoop` 同步完成同样的登录流程：成功向 stderr 打印 `[登录] 用户名 登录成功` 并返回 Cookie 字符串；失败打印 `[登录失败]` 并以退出码 1 结束；随后 `task.setAuthCookie(cookie)` 再调用 `start()`。

## 6. 项目特点

- **界面与逻辑分离**：`MainWindow` 不含网络细节，任务类通过信号对外通知，便于单独复用到其他界面。
- **非阻塞事件驱动**：所有请求基于 `QNetworkAccessManager` 异步回调与状态机推进，不阻塞 GUI 线程。
- **探测即断开**：探测请求只取响应头便中止连接，避免服务器不支持 Range 时在探测阶段下载整个文件。
- **分段并行与原子落盘**：下载按闭区间并发写入同一 `.part`，全部收齐后才重命名为目标文件，不会留下“半截成品”。
- **协议对齐服务端**：上传的标识算法、整文件 MD5、区间语义（升序、不重叠、相邻合并）与缺口计算完全围绕服务端断点续传协议设计；下载与上传均携带登录会话 Cookie。
- **登录与会话**：顶部登录栏统一登录，失败不启动任务；下载公网公开链接时账号可留空。
- **健壮性细节**：每个请求完成后先校验身份再分派；`abort` 前先断开信号防止回调重入；失败重试带线性退避；完成以服务端“上传完成”文本为准。
- **体验细节**：实时速度（MB/s 与 Mbps）、按钮状态随任务阶段切换、带时间戳日志、保存文件名随链接自动建议。
- **GUI + CLI 双程序**：GUI 与命令行版共用同一套任务类；CLI 适合脚本化回归测试，退出码明确。
- **双构建与一键打包**：CMake 与 qmake 并存（GUI 与 CLI 各一个工程文件）；CMake 安装阶段自动执行 `windeployqt`，`package.bat` 可直接产出可拷贝运行目录与 zip 包（含两个 exe）。

## 7. 构建与运行

### 7.1 环境要求

- Windows 10/11 x64：Qt 6.5.3（Widgets、Network 模块），MinGW 11.2 64 位工具链，`windeployqt`（随 Qt 安装，用于打包）
- Linux x64：Qt 6.5 及以上（Widgets、Network 模块；GNOME Wayland 需 `qt6-wayland`，X11 需 `libqxcb`），CMake 3.16+ 与 g++；Ubuntu 可用 `sudo apt install qt6-base-dev qt6-wayland cmake g++`

### 7.2 CMake（推荐）

```bat
:: 配置（预设默认使用 Qt 6.5.3 + MinGW 路径）
cmake --preset qt6.5.3-mingw-release

:: 编译 Release
cmake --build --preset qt6.5.3-mingw-release

:: 安装并自动部署到 dist\QtWbServerLinet-win64
cmake --install build\Desktop_Qt_6_5_3_MinGW_64_bit_Release --config Release --prefix dist\QtWbServerLinet-win64
```

- Qt Creator 打开工程时选择预设 **`qt6.5.3-mingw-release`** 即可。
- Visual Studio 2026 可用预设 **`vs2026-qt6.5.3-msvc-release`**（Qt 6.5.3 MSVC 64 位）；F5 调试时通过 `VS_DEBUGGER_ENVIRONMENT` 自动把 Qt 运行库目录加入 `PATH`。

### 7.3 一键打包

```bat
package.bat
```

脚本会依次执行 CMake 配置、Release 编译、安装（调用 `windeployqt` 部署 Qt DLL、平台插件、TLS 等）并压缩，输出：

- 目录：`dist\QtWbServerLinet-win64\`
- 压缩包：`dist\QtWbServerLinet-win64.zip`

### 7.4 qmake

`QtWbServerLinet.pro`（GUI）与 `QtWbServerLinetCLI.pro`（命令行）可直接用 Qt Creator（Qt 6.5.3 MinGW 套件）打开，或命令行构建：

```bat
set PATH=D:\Qt\6.5.3\mingw_64\bin;D:\Qt\Tools\mingw1120_64\bin;%PATH%
mkdir build_qmake && cd build_qmake
qmake ..\QtWbServerLinet.pro CONFIG+=release
mingw32-make -j4
windeployqt release\QtWbServerLinet.exe
```

### 7.5 运行说明

- 首次使用先在网页端注册账号（如 `http://<服务器IP>:10086/register`）；随后在客户端顶部填写登录账号与密码。
- 下载页：填写任意 `http/https` 下载链接并选择保存路径，设置线程数后点击“开始下载”；下载本服务端文件需要登录，下载公网公开链接时账号留空即可；服务器不支持 Range 时自动退回单连接。
- 上传页：填写服务端基础地址（只填 `协议://IP:端口`，不带 `/download` 等路径），选择本地文件后点击“开始上传”；该功能要求服务端实现 `/upload/status`、`POST /upload`、`POST /upload/abort` 接口并校验登录会话。
- 命令行示例：

```bat
set PATH=dist\QtWbServerLinet-win64;%PATH%
QtWbServerLinetCLI.exe --upload http://192.168.137.227:10086 big.bin 4194304 3 myuser mypass
QtWbServerLinetCLI.exe http://192.168.137.227:10086/download/big.bin out.bin 4 myuser mypass
```

- 仓库内附界面截图：`screenshot_download.png`（下载页与登录栏）、`screenshot_upload.png`（上传页与登录栏）、`screenshot_qss.png`（QSS 主题效果）。

### 7.6 Linux 图形界面版

Windows 的 `.exe` / 单文件封装程序是 PE 格式，Linux 内核不能直接执行；Linux 上需使用同一份源码编译出的原生 ELF 程序 `QtWbServerLinet`（不依赖 Wine）。仓库中的 `CMakeLists.txt` 已同时兼容 Windows Qt 6.5.3 与 Linux Qt 6（6.5 及以上）。

```bash
# 构建（CMake 自动选择 Qt6，不给 GUI 目标加 WIN32 子系统）
cmake -S . -B build-linux -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$HOME/.local/opt/QtWbServerLinet"
cmake --build build-linux -j4
cmake --install build-linux
```

安装目录包含 `QtWbServerLinet`（GUI）、`QtWbServerLinetCLI`、`start-linux.sh`、`style.qss` 与 `QtWbServerLinet.desktop`。启动方式：

```bash
# 图形界面：自动探测 Wayland / X11，无桌面时回退 Xvfb
"$HOME/.local/opt/QtWbServerLinet/start-linux.sh"

# 命令行版
"$HOME/.local/opt/QtWbServerLinet/start-linux.sh" --cli http://192.168.137.227:10086/download/big.bin out.bin 4 myuser mypass
```

也可把安装目录里的 `QtWbServerLinet.desktop` 复制到 `~/.local/share/applications/`，在 GNOME 应用菜单中搜索 “QtWbServerLinet” 直接打开；复制到桌面并赋予可执行权限后可双击启动。已提供打包好的 `dist/QtWbServerLinet-linux-x64.tar.gz`，解压后运行目录内的 `start-linux.sh` 即可，无需重新编译。

## 8. 已知边界

- 上传协议依赖服务端配合：分片响应须以 `OK` 开头，最后一片还须包含“上传完成”，否则客户端会判定失败；服务端返回含“MD5”或“未登录”的拒绝时客户端不再重试。
- 服务端对下载、删除、进度查询、分片上传与取消上传统一校验 `sessionid`；本客户端需先在顶部登录（CLI 通过追加用户名、密码参数登录），登录会话保存在进程内存中，服务端重启后需重新登录。
- 0 字节文件不支持断点续传上传；服务端报告已收字节大于本地文件大小时按标识冲突处理。
- 下载暂停 / 继续仅在服务器支持 `Range` 时可用；不支持 Range 时暂停后继续会从头重新下载。
- 下载失败会删除 `.part`，只有主动暂停才会保留断点进度。
- 仓库内 Qt 开发环境需要 Qt 6.5.3 的 MinGW 或 MSVC 套件；使用 Qt 6.5.3 MSVC 搭配 Visual Studio 2026 时，原 README 记录需要修补 `qcompilerdetection.h` 以兼容新版 STL，若改用原生支持 VS 2026 的更高版本 Qt 则无需该补丁。

