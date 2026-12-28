// ============================================================================
// 文件：downloadtask.cpp
// 作用：DownloadTask 的实现。下载流程：
//   start() → startProbe()（GET Range:0-0 拿响应头后立刻 abort）
//          → onProbeFinished() 判断 206/200、总大小、是否支持分段
//          → beginDownload() 建 .part、按线程数切闭区间、逐 worker 发 GET Range
//          → onWorkerReadyRead()/writeData() 各自写到对应偏移
//          → onWorkerFinished() 全部收齐 → 原子 rename .part → finished()
//   暂停/取消/失败通过状态机 + abort 请求实现；速度由 onTick() 每 200ms 计算。
// ============================================================================
#include "downloadtask.h"

#include <QNetworkRequest>
#include <QNetworkReply>
#include <QRegularExpression>
#include <QDir>
#include <QFileInfo>
#include <QDebug>

DownloadTask::DownloadTask(QObject *parent) : QObject(parent)
{
    m_tick.setInterval(200); // 200ms 刷新一次进度/速度，界面约每秒更新 5 次
    connect(&m_tick, &QTimer::timeout, this, &DownloadTask::onTick);
}

DownloadTask::~DownloadTask()
{
    abortAllReplies();
    if (m_file.isOpen())
        m_file.close();
}

// 重置任务级状态：中止旧请求/关旧文件/清空进度、分段、探测头缓存，确保 start() 可反复调用。
void DownloadTask::resetForNewTask()
{
    abortAllReplies();
    if (m_file.isOpen())
        m_file.close();
    m_tick.stop();
    m_workers.clear();
    m_finishedWorkers = 0;
    m_total = -1;
    m_done = 0;
    m_speed.reset(0);
    m_rangeSupported = false;
    m_partPath.clear();
    m_probeCaptured = false;
    m_probeStatus = 0;
    m_probeContentRange.clear();
    m_probeContentLength.clear();
    m_probeAcceptRanges.clear();
    m_probeContentDisp.clear();
    m_probeFinalUrl = QUrl();
}

// 中止探测请求与所有 worker 连接：先置空成员并 disconnect，再 abort+deleteLater，
// 防止 abort 同步触发 finished 回调造成重入或访问悬空指针。可安全重复调用。
void DownloadTask::abortAllReplies()
{
    if (m_probeReply)
    {
        QNetworkReply *r = m_probeReply;
        m_probeReply = nullptr;
        r->disconnect(this);
        r->abort();
        r->deleteLater();
    }
    for (Worker &w : m_workers)
    {
        if (w.reply)
        {
            QNetworkReply *r = w.reply;
            w.reply = nullptr;
            r->disconnect(this);
            r->abort();
            r->deleteLater();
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
    {
        emit failed("已有下载任务在进行");
        return;
    }
    resetForNewTask();
    m_state = Idle;

    if (!url.isValid() || (url.scheme() != "http" && url.scheme() != "https"))
    {
        emit failed("链接无效：只支持 http:// 或 https:// 开头的地址");
        return;
    }
    QString path = savePath.trimmed();
    if (path.isEmpty())
    {
        emit failed("保存路径不能为空");
        return;
    }
    QFileInfo fi(path);
    QDir().mkpath(fi.absolutePath());
    m_url = url; // 保留原始地址；探测后跟随重定向得到真实地址存 m_finalUrl
    m_savePath = fi.absoluteFilePath();
    m_threads = qBound(1, threads, 16);
    m_state = Probing;

    emit logMessage(QString("开始探测：%1").arg(m_url.toString()));
    emit statusChanged("正在探测链接（是否支持分段 / 文件大小）...");
    startProbe();
}

// 探测请求：GET 带 Range: bytes=0-0。
// 关键点：metaDataChanged 一收到响应头就记录状态码/Content-Range/Content-Length/
// Content-Disposition/最终 URL，并立刻 abort 探测连接——否则遇到忽略 Range 的服务器
// 会把整个文件（可能几个 GB）在探测阶段下载一遍。
// 拿不到头或网络失败时在 onProbeFinished 里根据 m_probeCaptured 判断报错。
void DownloadTask::startProbe()
{
    QNetworkRequest req = makeHttpRequest(m_url, m_cookie);
    req.setRawHeader("Range", "bytes=0-0");
    m_probeReply = m_manager.get(req);

    connect(m_probeReply, &QNetworkReply::metaDataChanged, this, [this]() {
        if (m_state != Probing || m_probeCaptured || !m_probeReply)
            return;
        int st = m_probeReply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (st <= 0)
            return;
        m_probeStatus = st;
        m_probeContentRange = QString::fromLatin1(m_probeReply->rawHeader("Content-Range"));
        m_probeContentLength = QString::fromLatin1(m_probeReply->rawHeader("Content-Length"));
        m_probeAcceptRanges = QString::fromLatin1(m_probeReply->rawHeader("Accept-Ranges"));
        m_probeContentDisp = QString::fromLatin1(m_probeReply->rawHeader("Content-Disposition"));
        m_probeFinalUrl = m_probeReply->url();
        if (st == 206 || st == 200 || st == 416)
        {
            m_probeCaptured = true;
            // 只想要响应头，拿到就断开，避免服务器忽略 Range 时把整个文件读下来
            m_probeReply->abort();
        }
    });
    connect(m_probeReply, &QNetworkReply::finished, this, &DownloadTask::onProbeFinished);
}

// 推导文件名：优先 Content-Disposition 里的 filename=/filename*=（支持 UTF-8 百分号解码），
// 否则取最终 URL 路径最后一段，仍为空则回退 download.bin。
QString DownloadTask::suggestNameFromHeaders(const QString &disp, const QUrl &url) const
{
    if (!disp.isEmpty())
    {
        QRegularExpression re("filename\\*?\\s*=\\s*(?:UTF-8''|\"|)([^;\"]+)",
                              QRegularExpression::CaseInsensitiveOption);
        auto m = re.match(disp);
        if (m.hasMatch())
        {
            QString n = m.captured(1).trimmed();
            n.remove('"');
            if (!n.isEmpty())
                return QUrl::fromPercentEncoding(n.toUtf8());
        }
    }
    QString n = url.fileName();
    if (n.isEmpty())
        n = "download.bin";
    return n;
}

// 探测结束处理：
//   - 若 metaDataChanged 没来得及抓全，这里再补抓一次响应头；
//   - 206：解析 Content-Range: bytes 0-0/总长 → 支持 Range、total=总长；
//   - 200：服务器忽略 Range → 不支持分段，total 取 Content-Length（可能未知=-1）；
//   - 416/其他：直接失败并给出原因；
//   - 成功则 emit metaReady，然后 beginDownload()。
void DownloadTask::onProbeFinished()
{
    QNetworkReply *r = m_probeReply;
    m_probeReply = nullptr;
    if (!r)
        return;

    if (!m_probeCaptured)
    {
        int st = r->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (st > 0)
        {
            m_probeStatus = st;
            m_probeContentRange = QString::fromLatin1(r->rawHeader("Content-Range"));
            m_probeContentLength = QString::fromLatin1(r->rawHeader("Content-Length"));
            m_probeAcceptRanges = QString::fromLatin1(r->rawHeader("Accept-Ranges"));
            m_probeContentDisp = QString::fromLatin1(r->rawHeader("Content-Disposition"));
            m_probeFinalUrl = r->url();
            m_probeCaptured = true;
        }
    }
    QNetworkReply::NetworkError err = r->error();
    QString errStr = r->errorString();
    r->readAll();
    r->deleteLater();

    if (m_state != Probing)
        return;
    if (!m_probeCaptured)
    {
        fail(QString("探测失败：%1").arg(errStr));
        return;
    }

    qint64 total = -1;
    bool range = false;
    if (m_probeStatus == 206)
    {
        QString cr = m_probeContentRange; // bytes 0-0/3145728
        int slash = cr.lastIndexOf('/');
        if (slash >= 0)
        {
            bool ok = false;
            qint64 t = cr.mid(slash + 1).trimmed().toLongLong(&ok);
            if (ok && t > 0)
            {
                total = t;
                range = true;
            }
        }
        if (!range)
        {
            // 206 但解析不出总长：按不支持分段处理，退回单流（大小未知）
            total = -1;
            range = false;
        }
    }
    else if (m_probeStatus == 200)
    {
        bool ok = false;
        qint64 len = m_probeContentLength.trimmed().toLongLong(&ok);
        total = (ok && len > 0) ? len : -1;
        range = false; // 请求了 Range 仍回 200，说明服务器不支持分段
    }
    else if (m_probeStatus == 416)
    {
        fail("服务器返回 416（Range 不被接受或链接文件为空）");
        return;
    }
    else
    {
        fail(QString("探测失败：HTTP %1 %2").arg(m_probeStatus).arg(err == QNetworkReply::NoError ? "" : errStr));
        return;
    }

    m_total = total;
    m_rangeSupported = range;
    m_finalUrl = m_probeFinalUrl.isValid() ? m_probeFinalUrl : m_url;
    QString suggested = suggestNameFromHeaders(m_probeContentDisp, m_finalUrl);

    emit logMessage(QString("探测完成：HTTP %1，总大小 %2，Range 分段：%3%4")
                        .arg(m_probeStatus)
                        .arg(m_total >= 0 ? QString::number(m_total) + " 字节" : "未知")
                        .arg(m_rangeSupported ? "支持" : "不支持")
                        .arg(m_finalUrl != m_url ? ("，重定向到 " + m_finalUrl.toString()) : ""));
    emit metaReady(m_total, m_rangeSupported, m_finalUrl.toString(), suggested);
    beginDownload();
}

// 真正开始下载：
//   1) 建临时文件 <savePath>.part（先删旧的）；有总大小则 resize 预占文件长度；
//   2) 支持 Range 且有 total：把 [0,total-1] 尽量均分成 n 段闭区间，每段一个 Worker；
//      否则只建 1 个 Worker 走单流整份下载；
//   3) 进入 Downloading，启动 200ms 定时器，逐 worker 发请求。
void DownloadTask::beginDownload()
{
    m_partPath = m_savePath + ".part";
    QFile::remove(m_partPath);
    m_file.setFileName(m_partPath);
    if (!m_file.open(QIODevice::WriteOnly))
    {
        fail(QString("无法创建临时文件：%1（%2）").arg(m_partPath, m_file.errorString()));
        return;
    }
    if (m_total > 0)
        m_file.resize(m_total);

    m_done = 0;
    m_finishedWorkers = 0;
    m_workers.clear();

    if (m_rangeSupported && m_total > 0)
    {
        int n = qMin(m_threads, int(qMin<qint64>(m_total, 64)));
        if (n < 1)
            n = 1;
        qint64 base = m_total / n;
        qint64 rem = m_total % n;
        qint64 off = 0;
        for (int i = 0; i < n; ++i)
        {
            qint64 len = base + (i < rem ? 1 : 0);
            Worker w;
            w.start = off;
            w.end = off + len - 1;
            w.pos = off;
            m_workers.push_back(w);
            off += len;
        }
    }
    else
    {
        Worker w;
        w.start = 0;
        w.end = (m_total > 0 ? m_total - 1 : -1);
        w.pos = 0;
        m_workers.push_back(w);
    }

    m_state = Downloading;
    m_speed.reset(0);
    m_tick.start();

    if (m_rangeSupported)
        emit statusChanged(QString("下载中（%1 个连接分段并行）...").arg(m_workers.size()));
    else if (m_total >= 0)
        emit statusChanged("下载中（服务器不支持分段，单连接整份下载）...");
    else
        emit statusChanged("下载中（大小未知，单连接下载）...");

    for (int i = 0; i < m_workers.size(); ++i)
        startWorker(i);
}

// 给第 index 个 Worker 发请求：支持 Range 时带 `Range: bytes=pos-end`（pos 是当前要续传到的偏移），
// 连接 readyRead 增量写文件、finished 做收尾校验。
void DownloadTask::startWorker(int index)
{
    if (index < 0 || index >= m_workers.size())
        return;
    Worker &w = m_workers[index];
    QNetworkRequest req = makeHttpRequest(m_finalUrl, m_cookie);
    if (m_rangeSupported)
        req.setRawHeader("Range", QString("bytes=%1-%2").arg(w.pos).arg(w.end).toLatin1());
    QNetworkReply *reply = m_manager.get(req);
    w.reply = reply;
    connect(reply, &QNetworkReply::readyRead, this, [this, index]() { onWorkerReadyRead(index); });
    connect(reply, &QNetworkReply::finished, this, [this, index]() { onWorkerFinished(index); });
}

// 把收到的字节写到 Worker 对应偏移：
//   - 按本段剩余长度（或未知总长时的剩余）截断 data；
//   - QFile::seek(w.pos) 后 write（等价于参考客户端的 pwrite，主线程单线程无需线程锁）；
//   - 成功写入多少就推进 w.pos 与 m_done。
void DownloadTask::writeData(int index, QByteArray &data)
{
    if (data.isEmpty())
        return;
    Worker &w = m_workers[index];
    qint64 remain = -1;
    if (m_rangeSupported)
        remain = w.end - w.pos + 1;
    else if (m_total > 0)
        remain = m_total - w.pos;
    if (remain >= 0 && data.size() > remain)
        data.truncate(int(remain));
    if (data.isEmpty())
        return;
    if (m_file.seek(w.pos))
    {
        qint64 written = m_file.write(data);
        if (written > 0)
        {
            w.pos += written;
            m_done += written;
        }
    }
}

// 某个连接 readyRead：取出可用字节并调用 writeData（暂停/取消后到达的残留直接忽略）。
void DownloadTask::onWorkerReadyRead(int index)
{
    if (m_state != Downloading)
        return;
    if (index < 0 || index >= m_workers.size())
        return;
    Worker &w = m_workers[index];
    if (!w.reply)
        return;
    QByteArray data = w.reply->readAll();
    writeData(index, data);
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
        return;
    Worker &w = m_workers[index];
    QNetworkReply *r = w.reply;
    if (!r)
        return;

    if (m_state == Downloading)
    {
        QByteArray data = r->readAll();
        writeData(index, data);
    }
    w.reply = nullptr;
    QNetworkReply::NetworkError err = r->error();
    QString errStr = r->errorString();
    r->deleteLater();

    if (m_state != Downloading)
        return;

    if (err != QNetworkReply::NoError)
    {
        fail(QString("连接出错：%1").arg(errStr));
        return;
    }
    if (m_rangeSupported)
    {
        if (w.pos <= w.end)
        {
            fail(QString("连接提前结束（分段 %1-%2，只收到 %3 字节）").arg(w.start).arg(w.end).arg(w.pos - w.start));
            return;
        }
    }
    else if (m_total > 0 && m_done < m_total)
    {
        fail(QString("下载提前结束：只收到 %1 / %2 字节").arg(m_done).arg(m_total));
        return;
    }
    m_finishedWorkers++;
    checkAllDone();
}

// 所有 Worker 都完成：发最终进度、flush+close 文件；
// 目标文件若已存在先删除，再把 .part 原子改名为目标文件并 emit finished。
void DownloadTask::checkAllDone()
{
    if (m_state != Downloading)
        return;
    if (m_finishedWorkers < m_workers.size())
        return;

    m_state = Finishing;
    m_tick.stop();
    // 最后一次进度（速度按整段平均估算）
    emit progress(m_done, m_total, 0.0);

    m_file.flush();
    m_file.close();
    if (QFile::exists(m_savePath))
        QFile::remove(m_savePath);
    if (!QFile::rename(m_partPath, m_savePath))
    {
        QString why = QString("保存最终文件失败：%1 -> %2").arg(m_partPath, m_savePath);
        QFile::remove(m_partPath);
        m_state = Idle;
        emit failed(why);
        emit statusChanged("失败：" + why);
        return;
    }
    m_state = Idle;
    emit logMessage(QString("下载完成：%1（%2 字节）").arg(m_savePath).arg(m_done));
    emit statusChanged("下载完成");
    emit finished(m_savePath);
}

// 200ms 速度统计：用本轮与上一轮的字节差 / 时间差算 MB/s（1MB=1024*1024 字节），
// 发出 progress；界面据此刷新已下载 MB / 总 MB、百分比、MB/s 与 Mbps。
void DownloadTask::onTick()
{
    if (m_state != Downloading)
        return;
    double mbps = m_speed.update(m_done);
    emit progress(m_done, m_total, mbps);
}

// 暂停：状态置 Paused、停定时器、flush 文件；断开各连接并 abort。
// Worker.pos 停在已成功写入的位置，resume() 时从该位置继续；.part 保留不删。
void DownloadTask::pause()
{
    if (m_state != Downloading)
        return;
    m_state = Paused;
    m_tick.stop();
    m_file.flush();
    for (Worker &w : m_workers)
    {
        if (w.reply)
        {
            QNetworkReply *r = w.reply;
            w.reply = nullptr;
            r->disconnect(this);
            r->abort();
            r->deleteLater();
        }
    }
    emit logMessage("已暂停下载");
    emit statusChanged("已暂停");
    emit paused();
}

// 继续：
//   - Range 模式：保留各 Worker 的 pos，只重发还没传完的（已完成 worker 只占计数）；
//   - 非 Range 模式：服务器不支持分段，无法从中间续，清空 .part 进度从头下载。
// 重启速度计时器并恢复状态为 Downloading。
void DownloadTask::resume()
{
    if (m_state != Paused)
        return;
    if (!m_rangeSupported)
    {
        // 服务器不支持分段：只能从头再来
        m_done = 0;
        m_finishedWorkers = 0;
        for (Worker &w : m_workers)
            w.pos = w.start;
        if (m_total > 0 && m_file.isOpen())
            m_file.resize(0);
        emit logMessage("该链接不支持分段，继续时从头下载");
    }
    else
    {
        m_finishedWorkers = 0;
        for (const Worker &w : m_workers)
        {
            if (w.pos > w.end)
                m_finishedWorkers++;
        }
    }
    m_state = Downloading;
    m_speed.reset(m_done);
    m_tick.start();
    emit statusChanged(m_rangeSupported ? "继续下载..." : "重新下载中...");
    for (int i = 0; i < m_workers.size(); ++i)
    {
        const Worker &w = m_workers[i];
        if (!m_rangeSupported || w.pos <= w.end)
            startWorker(i);
    }
}

// 取消/失败共用的收尾：停定时器、中止连接、关文件、按需删 .part、清 worker 并复位 Idle。
void DownloadTask::cleanupAndStop(bool removePart)
{
    m_tick.stop();
    abortAllReplies();
    if (m_file.isOpen())
        m_file.close();
    if (removePart && !m_partPath.isEmpty())
        QFile::remove(m_partPath);
    m_workers.clear();
    m_total = -1;
    m_done = 0;
    m_state = Idle;
}

// 取消：停定时器、中止所有连接、关闭并删除 .part，状态回 Idle，emit canceled。
void DownloadTask::cancel()
{
    if (m_state == Idle || m_state == Canceling)
        return;
    m_state = Canceling;
    cleanupAndStop(true);
    emit logMessage("已取消下载，临时文件已删除");
    emit statusChanged("已取消");
    emit canceled();
}

// 统一失败出口：停定时器、中止连接、关闭并删除 .part，状态回 Idle，
// 写失败日志 + 状态 + emit failed（临时文件不保留，避免残留半截文件冒充成品）。
void DownloadTask::fail(const QString &why)
{
    if (m_state == Idle)
        return;
    m_state = Canceling;
    cleanupAndStop(true);
    emit logMessage("下载失败：" + why);
    emit statusChanged("失败：" + why);
    emit failed(why);
}
