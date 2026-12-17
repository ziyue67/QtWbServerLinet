// 文件：downloadtask.cpp
// 作用：DownloadTask 的实现。下载流程：
//   start() → startProbe()（GET Range:0-0 拿响应头后立刻 abort）
//          → onProbeFinished() 判断 206/200、总大小、是否支持分段
//          → beginDownload() 建 .part、按线程数切闭区间、逐 worker 发 GET Range
//          → onWorkerReadyRead()/writeData() 各自写到对应偏移
//          → onWorkerFinished() 全部收齐 → 原子 rename .part → finished()
//   暂停/取消/失败通过状态机 + abort 请求实现；速度由 onTick() 每 200ms 计算。
#include "downloadtask.h"
#include <QNetworkRequest>    // 网络请求
#include <QNetworkReply>      // 网络响应
#include <QRegularExpression> // 正则表达式
#include <QDir>               // 目录操作
#include <QFileInfo>          // 文件信息
#include <QDebug>             // 调试输出
// 构造函数：建立 200ms 进度/速度定时器
DownloadTask::DownloadTask(QObject *parent) : QObject(parent)
{
    m_tick.setInterval(200);                                         // 200ms 刷新一次进度/速度，界面约每秒更新 5 次
    connect(&m_tick, &QTimer::timeout, this, &DownloadTask::onTick); // 连接定时器信号到槽
}
// 析构：中止所有请求并关闭本地文件
DownloadTask::~DownloadTask()
{
    abortAllReplies(); // 中止所有请求
    if (m_file.isOpen())
        m_file.close(); // 关闭文件
}
// 重置任务级状态：中止旧请求/关旧文件/清空进度、分段、探测头缓存，确保 start() 可反复调用。
void DownloadTask::resetForNewTask()
{
    abortAllReplies(); // 中止所有请求
    if (m_file.isOpen())
        m_file.close();           // 关闭文件
    m_tick.stop();                // 停定时器
    m_workers.clear();            // 清空分段信息
    m_finishedWorkers = 0;        // 已完成的 worker 数
    m_total = -1;                 // 总大小未知
    m_done = 0;                   // 已下载字节数归零
    m_speed.reset(0);             // 速度计归零
    m_rangeSupported = false;     // 是否支持 Range 归零
    m_partPath.clear();           // 临时文件路径清空
    m_probeCaptured = false;      // 探测响应头未捕获
    m_probeStatus = 0;            // 探测响应码归零
    m_probeContentRange.clear();  // 探测响应头 Content-Range 清空
    m_probeContentLength.clear(); // 探测响应头 Content-Length 清空
    m_probeAcceptRanges.clear();  // 探测响应头 Accept-Ranges 清空
    m_probeContentDisp.clear();   // 探测响应头 Content-Disposition 清空
    m_probeFinalUrl = QUrl();     // 探测响应最终 URL 清空
}

// 中止探测请求与所有 worker 连接：先置空成员并 disconnect，再 abort+deleteLater，
// 防止 abort 同步触发 finished 回调造成重入或访问悬空指针。可安全重复调用。
void DownloadTask::abortAllReplies()
{
    if (m_probeReply)
    {                                    // 探测请求
        QNetworkReply *r = m_probeReply; // 先保存指针
        m_probeReply = nullptr;          // 置空成员，防止 finished 回调访问悬空指针
        r->disconnect(this);             // 断开信号槽，防止 abort 同步触发 finished 回调
        r->abort();                      // 中止请求
        r->deleteLater();                // 延迟删除
    }
    for (Worker &w : m_workers)
    { // 遍历所有 worker
        if (w.reply)
        {                               // worker 请求
            QNetworkReply *r = w.reply; // 先保存指针
            w.reply = nullptr;          // 置空成员，防止 finished 回调访问悬空指针
            r->disconnect(this);        // 断开信号槽，防止 abort 同步触发 finished 回调
            r->abort();                 // 中止请求
            r->deleteLater();           // 延迟删除
        }
    }
}

// 下载入口：
//   1) 参数校验（只接受 http/https；保存路径非空并自动创建父目录）；
//   2) 记录绝对保存路径与线程数(1~16)，进入 Probing 状态；
//   3) startProbe() 发探测请求（此时还没建文件、界面先显示“正在探测…”）。
void DownloadTask::start(const QUrl &url, const QString &savePath, int threads)
{
    if (m_state == Probing || m_state == Downloading)
    {                                      // 正在探测或下载中
        emit failed("已有下载任务在进行"); // 发失败信号
        return;
    }
    resetForNewTask(); // 重置任务状态
    m_state = Idle;    // 置空闲状态
    if (!url.isValid() || (url.scheme() != "http" && url.scheme() != "https"))
    {
        emit failed("链接无效：只支持 http:// 或 https:// 开头的地址"); // 发失败信号
        return;
    }
    QString path = savePath.trimmed(); // 去掉首尾空格
    if (path.isEmpty())
    {
        emit failed("保存路径不能为空"); // 发失败信号
        return;
    }
    // 创建保存路径的父目录
    QFileInfo fi(path);
    QDir().mkpath(fi.absolutePath());   // 创建父目录
    m_url = url;                        // 保留原始地址；探测后跟随重定向得到真实地址存 m_finalUrl
    m_savePath = fi.absoluteFilePath(); // 记录绝对保存路径
    m_threads = qBound(1, threads, 16); // 限制线程数在 1~16
    m_state = Probing;                  // 进入探测状态

    emit logMessage(QString("开始探测：%1").arg(m_url.toString())); // 记录开始探测日志
    emit statusChanged("正在探测链接（是否支持分段 / 文件大小）..."); // 更新探测状态文字
    startProbe();                                                    // 发起 Range 探测请求
}

// 探测请求：GET 带 Range: bytes=0-0。
// 关键点：metaDataChanged 一收到响应头就记录状态码/Content-Range/Content-Length/
// Content-Disposition/最终 URL，并立刻 abort 探测连接——否则遇到忽略 Range 的服务器
// 会把整个文件（可能几个 GB）在探测阶段下载一遍。
// 拿不到头或网络失败时在 onProbeFinished 里根据 m_probeCaptured 判断报错。
void DownloadTask::startProbe()
{
    QNetworkRequest req = makeHttpRequest(m_url);                           // 构造请求
    req.setRawHeader("Range", "bytes=0-0");                                 // 探测请求
    m_probeReply = m_manager.get(req);                                      // 发请求
    connect(m_probeReply, &QNetworkReply::metaDataChanged, this, [this]() { // 收到响应头
        if (m_state != Probing || m_probeCaptured || !m_probeReply)
        {
            return; // 状态不对、已捕获过或请求已被替换，直接返回
        }
        int st = m_probeReply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (st <= 0)
        {
            return; // 状态码还没到，等下一次 metaDataChanged
        }
        m_probeStatus = st;                                                                // 捕获状态码
        m_probeContentRange = QString::fromLatin1(m_probeReply->rawHeader("Content-Range"));      // 捕获 Content-Range
        m_probeContentLength = QString::fromLatin1(m_probeReply->rawHeader("Content-Length"));    // 捕获 Content-Length
        m_probeAcceptRanges = QString::fromLatin1(m_probeReply->rawHeader("Accept-Ranges"));      // 捕获 Accept-Ranges
        m_probeContentDisp = QString::fromLatin1(m_probeReply->rawHeader("Content-Disposition")); // 捕获 Content-Disposition
        m_probeFinalUrl = m_probeReply->url();                                             // 捕获最终 URL（可能被重定向）
        if (st == 206 || st == 200 || st == 416)
        {
            m_probeCaptured = true; // 探测响应头已捕获
            // 只想要响应头，拿到就断开，避免服务器忽略 Range 时把整个文件读下来
            m_probeReply->abort(); // 立刻中止探测请求
        }
    });
    connect(m_probeReply, &QNetworkReply::finished, this, &DownloadTask::onProbeFinished); // 探测请求结束
}

// 推导文件名：优先 Content-Disposition 里的 filename=/filename*=（支持 UTF-8 百分号解码），
// 否则取最终 URL 路径最后一段，仍为空则回退 download.bin。
QString DownloadTask::suggestNameFromHeaders(const QString &disp, const QUrl &url) const
{
    if (!disp.isEmpty())
    {
        QRegularExpression re("filename\\*?\\s*=\\s*(?:UTF-8''|\"|)([^;\"]+)",
                              QRegularExpression::CaseInsensitiveOption); // 匹配 filename= 或 filename*=，支持 UTF-8 百分号解码
        auto m = re.match(disp);                                          // 匹配 Content-Disposition
        if (m.hasMatch())
        {
            QString n = m.captured(1).trimmed(); // 捕获文件名
            n.remove('"');
            if (!n.isEmpty())
            {
                return QUrl::fromPercentEncoding(n.toUtf8()); // 百分号解码
            }
        }
    }
    QString n = url.fileName(); // 取 URL 路径最后一段
    if (n.isEmpty())
    {
        n = "download.bin"; // 回退默认文件名
    }
    return n; // 返回文件名
}

// 探测结束处理：
//   - 若 metaDataChanged 没来得及抓全，这里再补抓一次响应头；
//   - 206：解析 Content-Range: bytes 0-0/总长 → 支持 Range、total=总长；
//   - 200：服务器忽略 Range → 不支持分段，total 取 Content-Length（可能未知=-1）；
//   - 416/其他：直接失败并给出原因；
//   - 成功则 emit metaReady，然后 beginDownload()。
void DownloadTask::onProbeFinished()
{
    QNetworkReply *r = m_probeReply; // 探测请求
    m_probeReply = nullptr;          // 置空成员，防止 finished 回调访问悬空指针
    if (!r)
    {
        return; // 已被 abortAllReplies() 中止
    }
    if (!m_probeCaptured)
    {
        int st = r->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (st > 0)
        {
            m_probeStatus = st;                                                       // 捕获状态码
            m_probeContentRange = QString::fromLatin1(r->rawHeader("Content-Range"));      // 捕获 Content-Range
            m_probeContentLength = QString::fromLatin1(r->rawHeader("Content-Length"));    // 捕获 Content-Length
            m_probeAcceptRanges = QString::fromLatin1(r->rawHeader("Accept-Ranges"));      // 捕获 Accept-Ranges
            m_probeContentDisp = QString::fromLatin1(r->rawHeader("Content-Disposition")); // 捕获 Content-Disposition
            m_probeFinalUrl = r->url();                                               // 捕获最终 URL（可能被重定向）
            m_probeCaptured = true;                                                   // 探测响应头已捕获
        }
    }
    QNetworkReply::NetworkError err = r->error(); // 探测请求错误码
    QString errStr = r->errorString();            // 探测请求错误字符串
    r->readAll();                                 // 读掉残留数据，避免内存泄漏
    r->deleteLater();                             // 延迟删除探测请求
    if (m_state != Probing)
    {
        return; // 已被 abortAllReplies() 中止
    }
    if (!m_probeCaptured)
    {
        fail(QString("探测失败：%1").arg(errStr)); // 发失败信号
        return;
    }
    qint64 total = -1;  // 总大小
    bool range = false; // 是否支持 Range
    if (m_probeStatus == 206)
    {                                     // 支持range
        QString cr = m_probeContentRange; // Content-Range: bytes 0-0/总长  bytes 0-0/3145728
        int slash = cr.lastIndexOf('/');  // 找最后一个斜杠
        if (slash >= 0)
        {
            bool ok = false;                              // 用于判断转换是否成功
            qint64 t = cr.mid(slash + 1).toLongLong(&ok); // 取斜杠后面的总长
            if (ok && t > 0)
            {
                total = t;    // 记录总大小
                range = true; // 支持 Range
            }
        }
        if (!range)
        {
            {
                // 206 但解析不出总长：按不支持分段处理，退回单流（大小未知）
                total = -1;    // 退回单流（大小未知）
                range = false; // 不支持 Range
            }
        }
    }
    else if (m_probeStatus == 200)
    {
        bool ok = false;                                             // 用于判断转换是否成功
        qint64 len = m_probeContentLength.trimmed().toLongLong(&ok); // 取 Content-Length
        total = (ok && len > 0) ? len : -1;                          // 记录总大小（可能未知=-1）
        // 200 但服务器忽略 Range：按不支持分段处理
        range = false; // 不支持 Range
    }
    else if (m_probeStatus == 416)
    {
        fail("服务器返回 416（Range 不被接受或链接文件为空）"); // 发失败信号
        return;
    }
    else
    {
        fail(QString("探测失败：HTTP %1 %2").arg(m_probeStatus).arg(err == QNetworkReply::NoError ? "" : errStr)); // 发失败信号
        return;
    }
    m_total = total;                                                            // 记录总大小
    m_rangeSupported = range;                                                   // 记录是否支持 Range
    m_finalUrl = m_probeFinalUrl.isValid() ? m_probeFinalUrl : m_url;           // 记录最终 URL
    QString suggested = suggestNameFromHeaders(m_probeContentDisp, m_finalUrl); // 推导文件名
    emit logMessage(QString("探测完成：HTTP %1，总大小 %2，Range 分段：%3%4")
                        .arg(m_probeStatus)
                        .arg(m_total >= 0 ? QString::number(m_total) + " 字节" : "未知")
                        .arg(m_rangeSupported ? "支持" : "不支持")
                        .arg(m_finalUrl != m_url ? ("，重定向到 " + m_finalUrl.toString()) : "")); // 发日志信号
    emit metaReady(m_total, m_rangeSupported, m_finalUrl.toString(), suggested);                   // 发元信息信号
    beginDownload();                                                                               // 开始下载
}

// 真正开始下载：
//   1) 建临时文件 <savePath>.part（先删旧的）；有总大小则 resize 预占文件长度；
//   2) 支持 Range 且有 total：把 [0,total-1] 尽量均分成 n 段闭区间，每段一个 Worker；
//      否则只建 1 个 Worker 走单流整份下载；
//   3) 进入 Downloading，启动 200ms 定时器，逐 worker 发请求。
void DownloadTask::beginDownload()
{
    m_partPath = m_savePath + ".part"; // 临时文件路径
    QFile::remove(m_partPath);         // 先删旧的临时文件
    m_file.setFileName(m_partPath);    // 设置临时文件名
    if (!m_file.open(QIODevice::WriteOnly))
    { // 判断是否成功打开文件
        fail(QString("无法创建临时文件：%1（%2）").arg(m_partPath, m_file.errorString()));
        return;
    }
    if (m_total > 0)
    {
        m_file.resize(m_total); // 有总大小则预占文件长度
    }
    m_done = 0;            // 已下载字节数归零
    m_finishedWorkers = 0; // 已完成的 worker 数归零
    m_workers.clear();     // 清空分段信息
    if (m_rangeSupported && m_total > 0)
    { // 支持 Range 且有总大小
        // 按线程数把 [0, total-1] 均分为多个闭区间，每段一个 Worker
        int n = qMin(m_threads, int(qMin<qint64>(m_total, 64))); // 限制线程数在 1~16，且不超过总大小的 64 段
        if (n < 1)
            n = 1;                 // 至少 1 段
        qint64 base = m_total / n; // 每段基本长度
        qint64 rem = m_total % n;  // 剩余字节数
        qint64 off = 0;            // 当前偏移
        for (int i = 0; i < n; ++i)
        {
            qint64 len = base + (i < rem ? 1 : 0); // 前 rem 段多 1 字节
            Worker w;                              // 创建新的 Worker
            w.start = off;                         // 起始偏移
            w.end = off + len - 1;                 // 结束偏移
            w.pos = off;                           // 下一个要写的偏移
            m_workers.push_back(w);                // 添加到 workers
            off += len;                            // 更新偏移
        }
    }
    else
    {
        // 不支持 Range 或总大小未知：只建 1 个 Worker 走单流整份下载
        Worker w;                                 // 创建新的 Worker
        w.start = 0;                              // 起始偏移
        w.end = (m_total > 0 ? m_total - 1 : -1); // 结束偏移
        w.pos = 0;                                // 下一个要写的偏移
        m_workers.push_back(w);                   // 添加到 workers
    }
    m_state = Downloading; // 进入下载状态
    m_speed.reset(0);      // 速度计归零
    m_tick.start();        // 启动 200ms 定时器
    if (m_rangeSupported)  // 支持 Range：显示分段下载状态
    {
        emit statusChanged(QString("下载中（%1 个连接分段并行）...").arg(m_workers.size())); // 显示分段下载状态
    }
    else if (m_total > 0)
    {
        emit statusChanged("下载中（服务器不支持分段，单连接整份下载）..."); // 显示单流下载状态
    }
    else
    {
        emit statusChanged("下载中（大小未知，单连接下载）..."); // 显示单流下载状态
    }
    for (int i = 0; i < m_workers.size(); ++i) // 逐 worker 发请求
    {
        startWorker(i); // 逐 worker 发请求
    }
}

// 给第 index 个 Worker 发请求：支持 Range 时带 `Range: bytes=pos-end`（pos 是当前要续传到的偏移），
// 连接 readyRead 增量写文件、finished 做收尾校验。
void DownloadTask::startWorker(int index)
{
    if (index < 0 || index >= m_workers.size())
        return;                                        // 索引越界，直接返回
    Worker &w = m_workers[index];                      // 获取对应 Worker
    QNetworkRequest req = makeHttpRequest(m_finalUrl); // 构造请求
    if (m_rangeSupported)
    {                                                                                       // 支持 Range 时带 Range 头
        req.setRawHeader("Range", QString("bytes=%1-%2").arg(w.pos).arg(w.end).toLatin1()); // 设置 Range 头
    }
    QNetworkReply *reply = m_manager.get(req); // 发送请求
    w.reply = reply;                           // 保存 reply 指针
    connect(reply, &QNetworkReply::readyRead, this, [this, index]()
            { onWorkerReadyRead(index); }); // 连接 readyRead 信号到槽
    connect(reply, &QNetworkReply::finished, this, [this, index]()
            { onWorkerFinished(index); }); // 连接 finished 信号到槽
}

// 把收到的字节写到 Worker 对应偏移：
//   - 按本段剩余长度（或未知总长时的剩余）截断 data；
//   - QFile::seek(w.pos) 后 write（等价于参考客户端的 pwrite，主线程单线程无需线程锁）；
//   - 成功写入多少就推进 w.pos 与 m_done。
void DownloadTask::writeData(int index, QByteArray &data)
{
    if (data.isEmpty())
        return;                   // 数据为空，直接返回
    Worker &w = m_workers[index]; // 获取对应 Worker
    qint64 remain = -1;           // 本段剩余长度
    if (m_rangeSupported)
    {                               // 支持 Range 时计算本段剩余长度
        remain = w.end - w.pos + 1; // 本段剩余长度
    }
    else if (m_total > 0)
    {                             // 不支持 Range 且总大小已知时计算剩余长度
        remain = m_total - w.pos; // 剩余长度
    }
    if (remain > 0 && data.size() > remain)
    {                          // 数据超过剩余长度时截断
        data.truncate(remain); // 截断数据
    }
    if (data.isEmpty())
        return; // 数据为空，直接返回
    if (m_file.seek(w.pos))
    {
        qint64 written = m_file.write(data); // 写入数据
        if (written > 0)
        {
            w.pos += written;  // 推进 Worker 的 pos
            m_done += written; // 推进总已下载字节数
        }
    }
}

// 某个连接 readyRead：取出可用字节并调用 writeData（暂停/取消后到达的残留直接忽略）。
void DownloadTask::onWorkerReadyRead(int index)
{
    if (m_state != Downloading)
        return; // 非下载状态，直接返回
    if (index < 0 || index >= m_workers.size())
        return;                   // 索引越界，直接返回
    Worker &w = m_workers[index]; // 获取对应 Worker
    if (!w.reply)
        return;                           // reply 已被中止，直接返回
    QByteArray data = w.reply->readAll(); // 读取所有可用字节
    writeData(index, data);               // 写入数据
}

// 某个连接 finished：
//   - 先把 readAll() 残留读完写掉（防止最后一块在 finished 时才可读）；
//   - 网络错误 → fail；
//   - Range 模式下若 worker 还没写满 [start,end] → “连接提前结束”失败；
//   - 单流模式且已知总长但没收满 → 失败；
//   - 正常则 finishedWorkers++ 并检查是否全部完成。
void DownloadTask::onWorkerFinished(int index)
{
    if (index < 0 || index >= m_workers.size())
    {           // 索引越界
        return; // 索引越界，直接返回
    }
    Worker &w = m_workers[index]; // 获取对应 Worker
    QNetworkReply *r = w.reply;   // 获取对应 reply
    if (!r)
        return; // reply 已被中止，直接返回
    if (m_state == Downloading)
    {
        QByteArray data = r->readAll(); // 读取所有残留字节
        writeData(index, data);         // 写入数据
    }
    w.reply = nullptr;                            // 置空 reply，防止重复处理
    QNetworkReply::NetworkError err = r->error(); // 获取网络错误码
    QString errStr = r->errorString();            // 获取网络错误字符串
    r->deleteLater();                             // 延迟删除 reply
    if (m_state != Downloading)
    {
        return; // 非下载状态，直接返回
    }
    if (err != QNetworkReply::NoError)
    { // 网络错误
        fail(QString("连接出错：%1").arg(errStr));
        return;
    }
    if (m_rangeSupported)
    {
        if (w.pos <= w.end)
        {
            fail(QString("连接提前结束（分段 %1-%2，只收到 %3 字节）").arg(w.start).arg(w.end).arg(w.pos - w.start)); // 连接提前结束
            return;
        }
    }
    else if (m_total > 0 && m_done < m_total)
    {                                                                                // 单流模式且已知总长但没收满
        fail(QString("下载提前结束：只收到 %1 / %2 字节").arg(m_done).arg(m_total)); // 下载提前结束
        return;
    }
    m_finishedWorkers++; // 已完成的 worker 数加 1
    checkAllDone();      // 检查是否全部完成
}
// 所有 Worker 都完成：发最终进度、flush+close 文件；
// 目标文件若已存在先删除，再把 .part 原子改名为目标文件并 emit finished。
void DownloadTask::checkAllDone()
{
    if (m_state != Downloading)
        return; // 非下载状态，直接返回
    if (m_finishedWorkers < m_workers.size())
        return; // 还有未完成的 worker，直接返回
    // 所有 worker 都已完成，发送最终进度并关闭文件
    m_state = Finishing; // 进入完成状态
    m_tick.stop();       // 停止定时器
    // 最后一次进度（速度按整段平均估算）
    emit progress(m_done, m_total, 0.0); // 发最终进度信号
    m_file.flush();                      // flush 文件
    m_file.close();                      // 关闭文件
    if (QFile::exists(m_savePath))
        QFile::remove(m_savePath);              // 目标文件已存在，先删除
    if (!QFile::rename(m_partPath, m_savePath)) // 尝试重命名临时文件为最终文件
    {
        QString why = QString("保存最终文件失败：%1 -> %2").arg(m_partPath, m_savePath); // 构造失败原因
        QFile::remove(m_partPath);                                                       // 删除临时文件
        m_state = Idle;                                                                  // 回到空闲状态
        emit failed(why);                                                                // 发失败信号
        emit statusChanged("失败：" + why);                                              // 发状态改变信号
        return;
    }
    m_state = Idle;                                                                  // 回到空闲状态
    emit logMessage(QString("下载完成：%1（%2 字节）").arg(m_savePath).arg(m_done)); // 发日志信号
    emit statusChanged("下载完成");                                                  // 发状态改变信号
    emit finished(m_savePath);                                                       // 发完成信号
}
// 200ms 速度统计：用本轮与上一轮的字节差 / 时间差算 MB/s（1MB=1024*1024 字节），
// 发出 progress；界面据此刷新已下载 MB / 总 MB、百分比、MB/s 与 Mbps。
void DownloadTask::onTick()
{
    if (m_state != Downloading)
        return;                           // 非下载状态，直接返回
    double mbps = m_speed.update(m_done); // 更新速度计并获取 MB/s
    emit progress(m_done, m_total, mbps); // 发进度信号
}

// 暂停：状态置 Paused、停定时器、flush 文件；断开各连接并 abort。
// Worker.pos 停在已成功写入的位置，resume() 时从该位置继续；.part 保留不删。
void DownloadTask::pause()
{
    if (m_state != Downloading)
        return;       // 非下载状态，直接返回
    m_state = Paused; // 置暂停状态
    m_tick.stop();    // 停定时器
    m_file.flush();   // flush 文件
    for (Worker &w : m_workers)
    {
        if (w.reply)
        {
            QNetworkReply *r = w.reply; // 先保存指针
            w.reply = nullptr;          // 置空成员，防止 finished 回调访问
            r->disconnect(this);        // 断开信号槽，防止 abort 同步触发 finished 回调
            r->abort();                 // 中止请求
            r->deleteLater();           // 延迟删除
        }
    }
    emit logMessage("已暂停下载"); // 发日志信号
    emit statusChanged("已暂停");  // 发状态改变信号
    emit paused();                 // 发暂停信号
}

// 继续：
//   - Range 模式：保留各 Worker 的 pos，只重发还没传完的（已完成 worker 只占计数）；
//   - 非 Range 模式：服务器不支持分段，无法从中间续，清空 .part 进度从头下载。
// 重启速度计时器并恢复状态为 Downloading。
void DownloadTask::resume()
{
    if (m_state != Paused)
        return; // 非暂停状态，直接返回
    if (!m_rangeSupported)
    {
        // 服务器不支持分段：只能从头再来
        m_done = 0;            // 已下载字节数归零
        m_finishedWorkers = 0; // 已完成的 worker 数归零
        for (Worker &w : m_workers)
        {
            w.pos = w.start; // 重置每个 worker 的 pos 到 start
        }
        if (m_total > 0 && m_file.isOpen())
        {
            m_file.resize(m_total); // 预占文件长度
        }
        emit logMessage("该链接不支持分段，继续时从头下载");
    }
    else
    {
        m_finishedWorkers = 0; // 已完成的 worker 数归零
        for (const Worker &w : m_workers)
        {
            if (w.pos > w.end)
                m_finishedWorkers++; // 已完成的 worker 数加 1
        }
    }
    m_state = Downloading; // 状态回 Downloading
    m_speed.reset(m_done); // 速度计归零
    m_tick.start();        // 启动定时器
    emit statusChanged(m_rangeSupported ? "继续下载..." : "重新下载中..."); // 发状态改变信号
    for (int i = 0;i<m_workers.size();++i)  // 逐 worker 发请求
    {
        const Worker &w = m_workers[i]; // 获取对应 Worker
        if (!m_rangeSupported || w.pos <= w.end) // 还没传完的 worker 才发请求
            startWorker(i); // 逐 worker 发请求
    }
}

// 取消/失败共用的收尾：停定时器、中止连接、关文件、按需删 .part、清 worker 并复位 Idle。
void DownloadTask::cleanupAndStop(bool removePart)
{
    m_tick.stop(); // 停定时器
    abortAllReplies(); // 中止所有连接
    if(m_file.isOpen())
        m_file.close(); // 关闭文件
    if(removePart && !m_partPath.isEmpty()) // 删除 .part
        QFile::remove(m_partPath); // 删除 .part
    m_workers.clear(); // 清空分段信息
    m_total = -1; // 总大小未知
    m_done = 0; // 已下载字节数归零
    m_state = Idle; // 状态回 Idle
}
// 取消：停定时器、中止所有连接、关闭并删除 .part，状态回 Idle，emit canceled。
void DownloadTask::cancel()
{
    if (m_state == Idle || m_state == Canceling) // 空闲或已在取消中，直接返回
        return;
    m_state = Canceling; // 状态设为取消中
    cleanupAndStop(true); // 删除 .part
    emit logMessage("已取消下载，临时文件已删除"); // 发日志信号
    emit statusChanged("已取消"); // 发状态改变信号
    emit canceled();  // 发取消信号
}
// 统一失败出口：停定时器、中止连接、关闭并删除 .part，状态回 Idle，
// 写失败日志 + 状态 + emit failed（临时文件不保留，避免残留半截文件冒充成品）。
void DownloadTask::fail(const QString &why)
{
    if(m_state ==Idle){
        return; // 空闲状态，直接返回
    }
    m_state = Canceling; // 状态设为取消中
    cleanupAndStop(true); // 删除 .part
    emit logMessage("下载失败：" + why); // 发日志信号
    emit statusChanged("下载失败"); // 发状态改变信号
    emit failed(why);  // 发失败信号
}